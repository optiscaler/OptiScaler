#include "pch.h"
#include "menu_overlay_base.h"
#include "menu_overlay_vk.h"
#include "menu_overlay_dx.h"

#include <Util.h>
#include <Config.h>
#include <SysUtils.h>

#include <imgui/imgui_impl_vulkan.h>
#include <imgui/imgui_impl_win32.h>

#include "menu_common.h"
#include <shaders/menu_blur/MenuBlur_Vk.h>
#include <misc/DeferredRelease.h>
#include <misc/VkQueueLock.h>
#include <framegen/IFGFeature_Vk.h>
#include <State.h>

#include <magic_enum.hpp>

// Vulkan overlay code adopted from here:
// https://gist.github.com/mem99/0ec31ca302927457f86b1d6756aaa8c4
// Need to check resize & recreate fixes

static std::atomic<bool> _vulkanObjectsCreated { false };
static std::mutex _vkCleanMutex;
static bool _menuDeviceLost = false; // Protected by _vkCleanMutex.

// Family of every queue, games can present from queues the menu can't submit to
struct MenuQueueOwner
{
    VkDevice device;
    uint32_t family;
};
static std::unordered_map<VkQueue, MenuQueueOwner> _queueOwners;
static std::mutex _queueFamiliesMutex;

// imgui stuff
struct ImGui_ImplVulkan_InitInfo _ImVulkan_Info = {};
struct ImGui_ImplVulkanH_Frame* _ImVulkan_Frames = VK_NULL_HANDLE;
static VkSemaphore* _ImVulkan_Semaphores = VK_NULL_HANDLE;
static VkRenderPass _vkRenderPass = VK_NULL_HANDLE;
static uint32_t _scImageCount;

// Swapchain the menu's frames were made for, other swapchains are presented without the menu
static VkSwapchainKHR _menuSwapchain = VK_NULL_HANDLE;
static VkSwapchainKHR _menuOldSwapchain = VK_NULL_HANDLE;
static ULONG64 _frameCount;

// Window of a destroyed menu swapchain, probe windows can stay alive
static std::atomic<HWND> _releasedHwnd { nullptr };

// menu background blur
// Raw pointer, static destruction at exit would use an already destroyed device
static MenuBlur_Vk* _menuBlur = nullptr;
static VkFormat _menuFormat = VK_FORMAT_UNDEFINED;
static VkExtent2D _scExtent {};
static VkImageUsageFlags _scUsage = 0;

// sRGB swapchains blend in linear space, which makes the text bolder than on D3D where the menu uses UNORM views.
// Those need a mutable swapchain here, so the menu is drawn on a UNORM copy of the part it covers instead
static VkImage _unormTarget = VK_NULL_HANDLE;
static VkDeviceMemory _unormTargetMemory = VK_NULL_HANDLE;

static void DestroyUnormTarget(VkDevice device)
{
    if (_unormTarget != VK_NULL_HANDLE)
        vkDestroyImage(device, _unormTarget, nullptr);

    if (_unormTargetMemory != VK_NULL_HANDLE)
        vkFreeMemory(device, _unormTargetMemory, nullptr);

    _unormTarget = VK_NULL_HANDLE;
    _unormTargetMemory = VK_NULL_HANDLE;
}

static bool CreateUnormTarget(VkDevice device, VkPhysicalDevice pd, const VkSwapchainCreateInfoKHR* pCreateInfo)
{
    constexpr VkImageUsageFlags copyUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    if ((pCreateInfo->imageUsage & copyUsage) != copyUsage)
        return false;

    VkImageCreateInfo imageInfo { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = IFGFeature_Vk::WithoutSrgb(pCreateInfo->imageFormat);
    imageInfo.extent = { pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height, 1 };
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | copyUsage;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    auto result = vkCreateImage(device, &imageInfo, nullptr, &_unormTarget);
    if (result != VK_SUCCESS)
    {
        LOG_ERROR("vkCreateImage error: {}", magic_enum::enum_name(result));
        _unormTarget = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryRequirements requirements {};
    vkGetImageMemoryRequirements(device, _unormTarget, &requirements);

    VkMemoryAllocateInfo allocInfo { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex =
        Shader_Vk::FindMemoryType(pd, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (allocInfo.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(device, &allocInfo, nullptr, &_unormTargetMemory) != VK_SUCCESS ||
        vkBindImageMemory(device, _unormTarget, _unormTargetMemory, 0) != VK_SUCCESS)
    {
        LOG_ERROR("Can't allocate the memory of the UNORM menu target");
        DestroyUnormTarget(device);
        return false;
    }

    return true;
}

// Part of the swapchain image the menu can draw to, never empty
static VkRect2D DrawDataRect(const ImDrawData* drawData)
{
    const ImVec2 size((float) _scExtent.width, (float) _scExtent.height);
    ImVec2 min = size;
    ImVec2 max(0.0f, 0.0f);

    for (const auto* list : drawData->CmdLists)
    {
        for (const auto& cmd : list->CmdBuffer)
        {
            min.x = std::min(min.x, cmd.ClipRect.x - drawData->DisplayPos.x);
            min.y = std::min(min.y, cmd.ClipRect.y - drawData->DisplayPos.y);
            max.x = std::max(max.x, cmd.ClipRect.z - drawData->DisplayPos.x);
            max.y = std::max(max.y, cmd.ClipRect.w - drawData->DisplayPos.y);
        }
    }

    const auto left = (int32_t) std::clamp(std::floor(min.x), 0.0f, size.x - 1.0f);
    const auto top = (int32_t) std::clamp(std::floor(min.y), 0.0f, size.y - 1.0f);
    const auto right = (int32_t) std::clamp(std::ceil(max.x), left + 1.0f, size.x);
    const auto bottom = (int32_t) std::clamp(std::ceil(max.y), top + 1.0f, size.y);

    return { { left, top }, { (uint32_t) (right - left), (uint32_t) (bottom - top) } };
}

// Raw copy, sRGB and UNORM values are the same bits
static void CopyRect(VkCommandBuffer cmdBuffer, VkImage source, VkImage target, const VkRect2D& rect)
{
    VkImageCopy region {};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.srcOffset = { rect.offset.x, rect.offset.y, 0 };
    region.dstSubresource = region.srcSubresource;
    region.dstOffset = region.srcOffset;
    region.extent = { rect.extent.width, rect.extent.height, 1 };

    vkCmdCopyImage(cmdBuffer, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

// Uses a descriptor from the ImGui pool, needs to go before ImGui_ImplVulkan_Shutdown
static void DestroyMenuBlur()
{
    MenuCommon::SetBackgroundBlur(ImTextureID_Invalid);

    delete _menuBlur;
    _menuBlur = nullptr;
}

static void SetVkObjectName(VkDevice device, VkInstance instance, VkObjectType objectType, uint64_t objectHandle,
                            const char* name)
{
    static PFN_vkSetDebugUtilsObjectNameEXT vkSetDebugUtilsObjectNameEXT = nullptr;

    if (vkSetDebugUtilsObjectNameEXT == nullptr)
        vkSetDebugUtilsObjectNameEXT = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
            vkGetInstanceProcAddr(instance, "vkSetDebugUtilsObjectNameEXT"));

    VkDebugUtilsObjectNameInfoEXT info {};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    info.objectType = objectType;
    info.objectHandle = objectHandle;
    info.pObjectName = name;

    vkSetDebugUtilsObjectNameEXT(device, &info);
}

static void CreateVulkanObjects(VkDevice device, VkPhysicalDevice pd, VkInstance instance, HWND hwnd,
                                const VkSwapchainCreateInfoKHR* pCreateInfo, VkSwapchainKHR* pSwapchain)
{
    LOG_FUNC();

    if (device == VK_NULL_HANDLE || pCreateInfo == nullptr || *pSwapchain == VK_NULL_HANDLE)
    {
        LOG_WARN(
            "device({0:X}) == VK_NULL_HANDLE || pCreateInfo({1:X}) == nullptr || *pSwapchain({2:X}) == VK_NULL_HANDLE",
            (UINT64) device, (UINT64) pCreateInfo, (UINT64) *pSwapchain);
        return;
    }

    // Also objects of a half finished creation
    MenuOverlayVk::DestroyVulkanObjects(false);

    LOG_DEBUG("Swapchain format: {}", magic_enum::enum_name(pCreateInfo->imageFormat));

    // Destroy can free a half finished creation
    _ImVulkan_Info.Device = device;

    const bool srgbSwapchain = IFGFeature_Vk::WithoutSrgb(pCreateInfo->imageFormat) != pCreateInfo->imageFormat;
    const bool unormTarget = srgbSwapchain && CreateUnormTarget(device, pd, pCreateInfo);

    if (srgbSwapchain && !unormTarget)
        LOG_WARN("Drawing on the sRGB swapchain directly, usage: {:X}", pCreateInfo->imageUsage);

    const bool srgbTarget = srgbSwapchain && !unormTarget;
    const bool srgbChanged = std::exchange(State::Instance().menuTargetSrgb, srgbTarget) != srgbTarget;

    // Initialize ImGui
    if (!MenuOverlayBase::IsInited() || MenuOverlayBase::Handle() != hwnd)
    {
        if (MenuOverlayBase::IsInited())
            MenuOverlayBase::Shutdown();

        LOG_DEBUG("MenuOverlayBase::Init");
        MenuOverlayBase::Init(hwnd, false);
    }
    else if (srgbChanged)
    {
        MenuOverlayBase::ApplyThemeStyle();
    }

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize.x = static_cast<float>(pCreateInfo->imageExtent.width);
    io.DisplaySize.y = static_cast<float>(pCreateInfo->imageExtent.height);

    _menuFormat = unormTarget ? IFGFeature_Vk::WithoutSrgb(pCreateInfo->imageFormat) : pCreateInfo->imageFormat;
    _scExtent = pCreateInfo->imageExtent;
    _scUsage = pCreateInfo->imageUsage;

    VkResult result;

    // Get swapchain image count.
    _scImageCount = 0;
    result = vkGetSwapchainImagesKHR(device, *pSwapchain, &_scImageCount, NULL);
    if (result != VK_SUCCESS)
    {
        LOG_ERROR("vkGetSwapchainImagesKHR error: {0:X}", (UINT) result);
        return;
    }

    LOG_DEBUG("Swapchain image count: {}, game minImageCount: {}", _scImageCount, pCreateInfo->minImageCount);

    // ImGui needs at least 2 images, don't crash the game if the swapchain reports less
    if (_scImageCount < 2)
    {
        LOG_ERROR("Swapchain reports only {} images, skipping menu init for this swapchain", _scImageCount);
        return;
    }

    std::vector<VkImage> images(_scImageCount);
    result = vkGetSwapchainImagesKHR(device, *pSwapchain, &_scImageCount, images.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE)
    {
        LOG_ERROR("vkGetSwapchainImagesKHR error: {0:X}", (UINT) result);
        return;
    }

    // Alloc ImGui frame structure/semaphores for every image.
    // For convenience, I am using ImGui_ImplVulkanH_Frame in imgui_impl_vulkan.h
    if (!_vulkanObjectsCreated)
    {
        _ImVulkan_Frames = (ImGui_ImplVulkanH_Frame*) IM_ALLOC(sizeof(ImGui_ImplVulkanH_Frame) * _scImageCount);
        _ImVulkan_Semaphores = (VkSemaphore*) IM_ALLOC(sizeof(VkSemaphore) * _scImageCount);
        memset(_ImVulkan_Frames, 0, sizeof(ImGui_ImplVulkanH_Frame) * _scImageCount);
        memset(_ImVulkan_Semaphores, 0, sizeof(VkSemaphore) * _scImageCount);
    }

    _ImVulkan_Info.ImageCount = _scImageCount;

    // Select queue family.
    uint32_t queueFamily = 0;
    {
        // get count
        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, NULL);

        // get queues
        if (count > 0)
        {
            std::vector<VkQueueFamilyProperties> queues(count);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, queues.data());

            // find graphic queue
            for (uint32_t i = 0; i < count; i++)
            {
                if (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
                {
                    queueFamily = i;
                    break;
                }
            }
        }
        else
        {
            LOG_WARN("PD Queue property count is 0!");
            return;
        }
    }

    // Get device queue
    VkQueue queue;
    vkGetDeviceQueue(device, queueFamily, 0, &queue);

    // Create the render pool
    VkDescriptorPool pool = VK_NULL_HANDLE;
    {
        VkDescriptorPoolSize sampler_pool_size = {};
        sampler_pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sampler_pool_size.descriptorCount = 8; // required by ImGui 1.92

        VkDescriptorPoolCreateInfo desc_pool_info = {};
        desc_pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        desc_pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        desc_pool_info.maxSets = 8;
        desc_pool_info.poolSizeCount = 1;
        desc_pool_info.pPoolSizes = &sampler_pool_size;

        result = vkCreateDescriptorPool(device, &desc_pool_info, NULL, &pool);
        if (result != VK_SUCCESS)
        {
            LOG_ERROR("vkCreateDescriptorPool error: {0:X}", (UINT) result);
            return;
        }

        _ImVulkan_Info.DescriptorPool = pool;
    }

    // Create the render pass
    {
        VkAttachmentDescription attachment_desc = {};
        const auto layout = unormTarget ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        attachment_desc.format = _menuFormat;
        attachment_desc.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment_desc.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment_desc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment_desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment_desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment_desc.initialLayout = layout;
        attachment_desc.finalLayout = layout;

        VkAttachmentReference color_attachment = {};
        color_attachment.attachment = 0;
        color_attachment.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &color_attachment;

        VkSubpassDependency dependency = {};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.srcAccessMask = 0;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        VkRenderPassCreateInfo render_pass_info = {};
        render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        render_pass_info.attachmentCount = 1;
        render_pass_info.pAttachments = &attachment_desc;
        render_pass_info.subpassCount = 1;
        render_pass_info.pSubpasses = &subpass;
        render_pass_info.dependencyCount = 1;
        render_pass_info.pDependencies = &dependency;

        result = vkCreateRenderPass(device, &render_pass_info, NULL, &_vkRenderPass);
        if (result != VK_SUCCESS)
        {
            LOG_ERROR("vkCreateRenderPass error: {0:X}", (UINT) result);
            return;
        }
    }

    // Create The Image Views
    {
        VkImageViewCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;

        info.format = _menuFormat;
        info.components.r = VK_COMPONENT_SWIZZLE_R;
        info.components.g = VK_COMPONENT_SWIZZLE_G;
        info.components.b = VK_COMPONENT_SWIZZLE_B;
        info.components.a = VK_COMPONENT_SWIZZLE_A;

        VkImageSubresourceRange image_range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        info.subresourceRange = image_range;

        for (uint32_t i = 0; i < _scImageCount; i++)
        {
            ImGui_ImplVulkanH_Frame* fd = &_ImVulkan_Frames[i];
            fd->Backbuffer = images[i];
            info.image = unormTarget ? _unormTarget : fd->Backbuffer;

            result = vkCreateImageView(device, &info, NULL, &fd->BackbufferView);
            if (result != VK_SUCCESS)
            {
                LOG_ERROR("vkCreateImageView error: {0:X}", (UINT) result);
                return;
            }

#ifdef VULKAN_DEBUG_LAYER
            SetVkObjectName(device, instance, VK_OBJECT_TYPE_IMAGE_VIEW, (UINT64) fd->BackbufferView,
                            "ImGui Backbuffer View");
#endif
        }
    }

    // Create frame Buffer
    {
        VkImageView attachment[1];
        VkFramebufferCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = _vkRenderPass;
        info.attachmentCount = 1;
        info.pAttachments = attachment;

        info.width = pCreateInfo->imageExtent.width;
        info.height = pCreateInfo->imageExtent.height;

        info.layers = 1;

        for (uint32_t i = 0; i < _scImageCount; i++)
        {
            ImGui_ImplVulkanH_Frame* fd = &_ImVulkan_Frames[i];
            attachment[0] = fd->BackbufferView;
            result = vkCreateFramebuffer(device, &info, NULL, &fd->Framebuffer);
            if (result != VK_SUCCESS)
            {
                LOG_ERROR("vkCreateFramebuffer error: {0:X}", (UINT) result);
                return;
            }

#ifdef VULKAN_DEBUG_LAYER
            SetVkObjectName(device, instance, VK_OBJECT_TYPE_FRAMEBUFFER, (UINT64) fd->Framebuffer,
                            "ImGui Backbuffer Framebuffer");
#endif
        }
    }

    // Create command pools, command buffers, fences, and semaphores for every image
    for (uint32_t i = 0; i < _scImageCount; i++)
    {
        ImGui_ImplVulkanH_Frame* fd = &_ImVulkan_Frames[i];
        VkSemaphore* fsd = &_ImVulkan_Semaphores[i];
        {
            VkCommandPoolCreateInfo info = {};
            info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            info.queueFamilyIndex = queueFamily;
            result = vkCreateCommandPool(device, &info, NULL, &fd->CommandPool);
            if (result != VK_SUCCESS)
            {
                LOG_ERROR("vkCreateCommandPool error: {0:X}", (UINT) result);
                return;
            }

#ifdef VULKAN_DEBUG_LAYER
            SetVkObjectName(device, instance, VK_OBJECT_TYPE_COMMAND_POOL, (UINT64) fd->CommandPool,
                            "ImGui Backbuffer Command Pool");
#endif
        }

        {
            VkCommandBufferAllocateInfo info = {};
            info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            info.commandPool = fd->CommandPool;
            info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            info.commandBufferCount = 1;
            result = vkAllocateCommandBuffers(device, &info, &fd->CommandBuffer);
            if (result != VK_SUCCESS)
            {
                LOG_ERROR("vkAllocateCommandBuffers error: {0:X}", (UINT) result);
                return;
            }

#ifdef VULKAN_DEBUG_LAYER
            SetVkObjectName(device, instance, VK_OBJECT_TYPE_COMMAND_BUFFER, (UINT64) fd->CommandBuffer,
                            "ImGui Backbuffer Command Buffer");
#endif
        }

        {
            VkFenceCreateInfo info = {};
            info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            result = vkCreateFence(device, &info, NULL, &fd->Fence);
            if (result != VK_SUCCESS)
            {
                LOG_ERROR("vkCreateFence error: {0:X}", (UINT) result);
                return;
            }

#ifdef VULKAN_DEBUG_LAYER
            SetVkObjectName(device, instance, VK_OBJECT_TYPE_FENCE, (UINT64) fd->Fence, "ImGui Backbuffer Fence");
#endif
        }

        {
            VkSemaphoreCreateInfo info = {};
            info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            result = vkCreateSemaphore(device, &info, NULL, fsd);
            if (result != VK_SUCCESS)
            {
                LOG_ERROR("vkCreateSemaphore error: {0:X}", (UINT) result);
                return;
            }

#ifdef VULKAN_DEBUG_LAYER
            SetVkObjectName(device, instance, VK_OBJECT_TYPE_SEMAPHORE, (UINT64) *fsd, "ImGui Backbuffer Semaphore");
#endif
        }
    }

    // Initialize ImGui, textures are uploaded while rendering
    {
        _ImVulkan_Info.Instance = instance;
        _ImVulkan_Info.PhysicalDevice = pd;
        _ImVulkan_Info.Device = device;
        _ImVulkan_Info.QueueFamily = queueFamily;
        _ImVulkan_Info.Queue = queue;
        _ImVulkan_Info.DescriptorPool = pool;
        _ImVulkan_Info.Subpass = 0;
        _ImVulkan_Info.MinImageCount = std::clamp(pCreateInfo->minImageCount, 2u, _scImageCount);
        _ImVulkan_Info.ImageCount = _scImageCount;
        _ImVulkan_Info.Allocator = NULL;
        _ImVulkan_Info.RenderPass = _vkRenderPass;

        bool initResult = ImGui_ImplVulkan_Init(&_ImVulkan_Info);
        LOG_DEBUG("ImGui_ImplVulkan_Init result: {}", initResult);

        if (!initResult)
            return;
    }

    // Present reads both under the lock
    {
        std::lock_guard lock(_vkCleanMutex);
        _menuSwapchain = *pSwapchain;
        _vulkanObjectsCreated = true;
    }

    LOG_FUNC_RESULT(true);
}

void MenuOverlayVk::DestroyVulkanObjects(bool shutdown, VkDevice device, VkSwapchainKHR swapchain)
{
    if (_ImVulkan_Info.Device == VK_NULL_HANDLE)
        return;

    if (!shutdown)
        LOG_FUNC();

    _vkCleanMutex.lock();

    // Another thread can be done with it meanwhile, or have made the objects of a new swapchain
    if (_ImVulkan_Info.Device == VK_NULL_HANDLE ||
        (swapchain != VK_NULL_HANDLE && (swapchain != _menuSwapchain || device != _ImVulkan_Info.Device)))
    {
        _vkCleanMutex.unlock();
        return;
    }

    // Only the menu's own submits use these, waiting the whole device would touch the game's queues
    std::vector<VkFence> fences;
    for (uint32_t i = 0; i < _ImVulkan_Info.ImageCount; i++)
    {
        if (_ImVulkan_Frames != nullptr && _ImVulkan_Frames[i].Fence != VK_NULL_HANDLE)
            fences.push_back(_ImVulkan_Frames[i].Fence);
    }

    if (!_menuDeviceLost && !fences.empty())
    {
        auto result = vkWaitForFences(_ImVulkan_Info.Device, static_cast<uint32_t>(fences.size()), fences.data(),
                                      VK_TRUE, UINT64_MAX);
        if (result != VK_SUCCESS && !shutdown)
            LOG_WARN("vkWaitForFences error: {0:X}", (UINT) result);
    }

    if (!shutdown)
        DestroyMenuBlur();

    // ImGui's pipeline and descriptor sets come from the render pass and pool below
    if (ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().BackendRendererUserData != nullptr &&
        ImGui::GetIO().BackendRendererName != nullptr &&
        strcmp(ImGui::GetIO().BackendRendererName, "imgui_impl_vulkan") == 0)
        ImGui_ImplVulkan_Shutdown(false);

    if (_vkRenderPass != VK_NULL_HANDLE)
    {
        vkDestroyRenderPass(_ImVulkan_Info.Device, _vkRenderPass, VK_NULL_HANDLE);
        _vkRenderPass = VK_NULL_HANDLE;
    }

    if (_ImVulkan_Info.DescriptorPool != VK_NULL_HANDLE)
        vkDestroyDescriptorPool(_ImVulkan_Info.Device, _ImVulkan_Info.DescriptorPool, VK_NULL_HANDLE);

    for (uint32_t i = 0; i < _ImVulkan_Info.ImageCount; i++)
    {
        ImGui_ImplVulkanH_Frame* fd = &_ImVulkan_Frames[i];

        if (fd->Fence != VK_NULL_HANDLE)
        {
            vkDestroyFence(_ImVulkan_Info.Device, fd->Fence, VK_NULL_HANDLE);
            fd->Fence = VK_NULL_HANDLE;
        }

        if (fd->CommandBuffer != VK_NULL_HANDLE)
        {
            vkFreeCommandBuffers(_ImVulkan_Info.Device, fd->CommandPool, 1, &fd->CommandBuffer);
            fd->CommandBuffer = VK_NULL_HANDLE;
        }

        if (fd->CommandPool != VK_NULL_HANDLE)
        {
            vkDestroyCommandPool(_ImVulkan_Info.Device, fd->CommandPool, VK_NULL_HANDLE);
            fd->CommandPool = VK_NULL_HANDLE;
        }

        if (fd->BackbufferView != VK_NULL_HANDLE)
        {
            vkDestroyImageView(_ImVulkan_Info.Device, fd->BackbufferView, VK_NULL_HANDLE);
            fd->BackbufferView = VK_NULL_HANDLE;
        }

        if (fd->Framebuffer != VK_NULL_HANDLE)
        {
            vkDestroyFramebuffer(_ImVulkan_Info.Device, fd->Framebuffer, VK_NULL_HANDLE);
            fd->Framebuffer = VK_NULL_HANDLE;
        }

        // A present can still be waiting on it
        if (_ImVulkan_Semaphores[i] != VK_NULL_HANDLE)
        {
            DeferredRelease::Enqueue([vkDevice = _ImVulkan_Info.Device, semaphore = _ImVulkan_Semaphores[i]]()
                                     { vkDestroySemaphore(vkDevice, semaphore, VK_NULL_HANDLE); },
                                     (uint64_t) _ImVulkan_Info.Device);
            _ImVulkan_Semaphores[i] = VK_NULL_HANDLE;
        }
    }

    DestroyUnormTarget(_ImVulkan_Info.Device);

    // Allocated again with the next swapchain's image count
    IM_FREE(_ImVulkan_Frames);
    IM_FREE(_ImVulkan_Semaphores);
    _ImVulkan_Frames = nullptr;
    _ImVulkan_Semaphores = nullptr;

    _ImVulkan_Info = {};
    _vulkanObjectsCreated = false;
    _menuDeviceLost = false;
    _menuSwapchain = VK_NULL_HANDLE;

    if (swapchain != VK_NULL_HANDLE)
        _releasedHwnd = MenuOverlayBase::Handle();

    _vkCleanMutex.unlock();
}

void MenuOverlayVk::ReleaseDevice(VkDevice device)
{
    if (device != VK_NULL_HANDLE && device == _ImVulkan_Info.Device)
        DestroyVulkanObjects(false);

    std::lock_guard lock(_queueFamiliesMutex);
    std::erase_if(_queueOwners, [device](const auto& entry) { return entry.second.device == device; });
}

void MenuOverlayVk::DeviceCreated(VkDevice device, const VkDeviceCreateInfo* pCreateInfo)
{
    std::lock_guard lock(_queueFamiliesMutex);

    for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++)
    {
        auto& info = pCreateInfo->pQueueCreateInfos[i];

        // Queues with flags need vkGetDeviceQueue2, not presented from in practice
        if (info.flags != 0)
            continue;

        for (uint32_t index = 0; index < info.queueCount; index++)
        {
            VkQueue queue = VK_NULL_HANDLE;
            vkGetDeviceQueue(device, info.queueFamilyIndex, index, &queue);
            if (queue != VK_NULL_HANDLE)
                _queueOwners.insert_or_assign(queue, MenuQueueOwner { device, info.queueFamilyIndex });
        }
    }
}

VkResult MenuOverlayVk::QueuePresent(VkQueue queue, VkPresentInfoKHR* pPresentInfo)
{
    LOG_FUNC();

    if (!_vulkanObjectsCreated)
        return VK_SUCCESS;

    if (!MenuOverlayBase::IsInited())
        return VK_SUCCESS;

    if (pPresentInfo->swapchainCount == 0)
        return VK_ERROR_OUT_OF_DATE_KHR;

    // Cleanup on another thread can be waiting on this present's queue, skip the menu instead of blocking
    std::unique_lock cleanLock(_vkCleanMutex, std::try_to_lock);
    if (!cleanLock.owns_lock() || !_vulkanObjectsCreated || pPresentInfo->pSwapchains[0] != _menuSwapchain)
        return VK_SUCCESS;

    if (_menuDeviceLost)
        return VK_ERROR_DEVICE_LOST;

    if (pPresentInfo->pImageIndices == nullptr || pPresentInfo->pImageIndices[0] >= _ImVulkan_Info.ImageCount)
        return VK_SUCCESS;

    const auto menuError = [](const char* operation, VkResult result, VkResult fallback)
    {
        LOG_ERROR("{} failed: {}", operation, (int32_t) result);
        if (result == VK_ERROR_DEVICE_LOST)
            _menuDeviceLost = true;
        return _menuDeviceLost ? VK_ERROR_DEVICE_LOST : fallback;
    };

    LOG_DEBUG("rendering menu, swapchain count: {0}", pPresentInfo->swapchainCount);

    ImGuiIO& io = ImGui::GetIO();
    (void) io;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    _frameCount++;

    {
        auto semaphoreIndex = _frameCount % _scImageCount;

        // With DLSSG the present comes from Streamline's thread, while the game's queue
        // can be waiting on that thread. Using the presenting queue avoids a deadlock.
        VkQueue menuQueue = _ImVulkan_Info.Queue;
        {
            std::lock_guard lock(_queueFamiliesMutex);
            if (auto it = _queueOwners.find(queue); it != _queueOwners.end())
            {
                if (it->second.device != _ImVulkan_Info.Device)
                    return VK_SUCCESS;
                if (it->second.family == _ImVulkan_Info.QueueFamily)
                    menuQueue = queue;
            }
        }

        ImGui_ImplVulkan_SetQueue(menuQueue);
        ImGui_ImplVulkan_NewFrame();

        // Blur images are only created once the menu is opened, menu decides if they are used
        bool blurReady = false;
        if (_menuBlur || MenuOverlayBase::IsVisible())
        {
            if (!_menuBlur)
                _menuBlur = new MenuBlur_Vk("MenuBlur", _ImVulkan_Info.Device, _ImVulkan_Info.PhysicalDevice);

            blurReady = _menuBlur->Prepare(_menuFormat, _scExtent, _scUsage);
        }

        if (blurReady)
            MenuCommon::SetBackgroundBlur(_menuBlur->TextureId(), _menuBlur->UVScale());
        else
            MenuCommon::SetBackgroundBlur(ImTextureID_Invalid);

        if (MenuOverlayBase::RenderMenu())
        {
            ImGui::Render();

            uint32_t idx = pPresentInfo->pImageIndices[0];
            ImGui_ImplVulkanH_Frame* fd = &_ImVulkan_Frames[idx];
            const bool blurMenu = blurReady && MenuCommon::BackgroundBlurUsed();

            if (fd->Fence == VK_NULL_HANDLE)
                return VK_SUCCESS;

            if (auto wResult = vkWaitForFences(_ImVulkan_Info.Device, 1, &fd->Fence, VK_TRUE, UINT64_MAX);
                wResult != VK_SUCCESS)
                return menuError("vkWaitForFences", wResult, VK_SUCCESS);

            {
                if (auto result = vkResetCommandPool(_ImVulkan_Info.Device, fd->CommandPool, 0); result != VK_SUCCESS)
                    return menuError("vkResetCommandPool", result, VK_ERROR_OUT_OF_DATE_KHR);
                VkCommandBufferBeginInfo info = {};
                info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                info.flags |= VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (auto result = vkBeginCommandBuffer(fd->CommandBuffer, &info); result != VK_SUCCESS)
                    return menuError("vkBeginCommandBuffer", result, VK_ERROR_OUT_OF_DATE_KHR);
            }

            // Needs to be outside of the render pass
            if (blurMenu)
                _menuBlur->Dispatch(fd->CommandBuffer, fd->Backbuffer);

            const bool unormTarget = _unormTarget != VK_NULL_HANDLE;
            const auto menuRect = DrawDataRect(ImGui::GetDrawData());

            auto barrier = [&](VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout)
            { IFGFeature_Vk::ImageBarrier(fd->CommandBuffer, image, _menuFormat, oldLayout, newLayout); };

            if (unormTarget)
            {
                barrier(fd->Backbuffer, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                barrier(_unormTarget, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

                CopyRect(fd->CommandBuffer, fd->Backbuffer, _unormTarget, menuRect);

                barrier(_unormTarget, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            }

            {
                VkRenderPassBeginInfo info = {};
                info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                info.renderPass = _vkRenderPass;
                info.framebuffer = fd->Framebuffer;
                info.renderArea.extent = _scExtent;
                vkCmdBeginRenderPass(fd->CommandBuffer, &info, VK_SUBPASS_CONTENTS_INLINE);
            }

            // The game can be submitting to this queue from its render thread, texture uploads submit and wait on it
            VkQueueLock queueLock(menuQueue);

            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), fd->CommandBuffer);

            // Submit command buffer
            vkCmdEndRenderPass(fd->CommandBuffer);

            if (unormTarget)
            {
                barrier(_unormTarget, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                barrier(fd->Backbuffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

                CopyRect(fd->CommandBuffer, _unormTarget, fd->Backbuffer, menuRect);

                barrier(fd->Backbuffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            }

            auto ecbResult = vkEndCommandBuffer(fd->CommandBuffer);
            if (ecbResult != VK_SUCCESS)
                return menuError("vkEndCommandBuffer", ecbResult, VK_ERROR_OUT_OF_DATE_KHR);

            // Submit queue and semaphores
            LOG_DEBUG("waitSemaphoreCount: {0}", pPresentInfo->waitSemaphoreCount);
            // Blur and the UNORM target copy the image with a transfer, so everything has to wait for the game
            std::vector<VkPipelineStageFlags> waitStages(
                pPresentInfo->waitSemaphoreCount,
                blurMenu || unormTarget ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

            VkSubmitInfo submit_info = {};
            submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit_info.commandBufferCount = 1;
            submit_info.pCommandBuffers = &fd->CommandBuffer;
            submit_info.pWaitDstStageMask = waitStages.data();
            submit_info.waitSemaphoreCount = pPresentInfo->waitSemaphoreCount;
            submit_info.pWaitSemaphores = pPresentInfo->pWaitSemaphores;
            submit_info.signalSemaphoreCount = 1;
            submit_info.pSignalSemaphores = &_ImVulkan_Semaphores[semaphoreIndex];

            // Reset only when a submit follows, destroy waits on it
            const auto resetResult = vkResetFences(_ImVulkan_Info.Device, 1, &fd->Fence);
            if (resetResult != VK_SUCCESS)
                return menuError("vkResetFences", resetResult, VK_ERROR_OUT_OF_DATE_KHR);
            auto qResult = vkQueueSubmit(menuQueue, 1, &submit_info, fd->Fence);
            if (qResult != VK_SUCCESS)
            {
                const auto result = menuError("vkQueueSubmit", qResult, VK_ERROR_OUT_OF_DATE_KHR);
                if (result == VK_ERROR_DEVICE_LOST)
                    return result;

                // Failed submit leaves the fence unsignaled, waits on it would never return
                VkFenceCreateInfo fenceInfo {};
                fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

                vkDestroyFence(_ImVulkan_Info.Device, fd->Fence, VK_NULL_HANDLE);
                if (vkCreateFence(_ImVulkan_Info.Device, &fenceInfo, VK_NULL_HANDLE, &fd->Fence) != VK_SUCCESS)
                    fd->Fence = VK_NULL_HANDLE;

                return result;
            }

            pPresentInfo->waitSemaphoreCount = 1;
            pPresentInfo->pWaitSemaphores = &_ImVulkan_Semaphores[semaphoreIndex];
        }
    }

    return VK_SUCCESS;
}

void MenuOverlayVk::CreateSwapchain(VkDevice device, VkPhysicalDevice pd, VkInstance instance, HWND hwnd,
                                    const VkSwapchainCreateInfoKHR* pCreateInfo,
                                    const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    LOG_FUNC();

    if (!Config::Instance()->OverlayMenu.value_or_default())
        return;

    if (OnOtherWindow(hwnd))
    {
        LOG_DEBUG("Menu is on window {:X}, skipping swapchain of {:X}", (UINT64) MenuOverlayBase::Handle(),
                  (UINT64) hwnd);
        return;
    }

    // The textures of a DX renderer would be used, and later destroyed, as Vulkan ones
    MenuOverlayDx::ReleaseRenderer();

    if (MenuOverlayBase::Handle() != hwnd)
    {
        LOG_DEBUG("MenuOverlayBase::Handle() != _hwnd");

        if (MenuOverlayBase::IsInited())
        {
            DestroyVulkanObjects(false);
            LOG_DEBUG("MenuOverlayBase::Shutdown();");
            MenuOverlayBase::Shutdown();
        }

        LOG_DEBUG("MenuOverlayBase::Init({0:X})", (UINT64) hwnd);
        MenuOverlayBase::Init(hwnd, false);
    }

    CreateVulkanObjects(device, pd, instance, hwnd, pCreateInfo, pSwapchain);

    if (_vulkanObjectsCreated)
    {
        _menuOldSwapchain = pCreateInfo->oldSwapchain;
        _releasedHwnd = nullptr;
        MenuOverlayBase::VulkanReady();
        LOG_DEBUG("Vulkan ready");
    }
}

void MenuOverlayVk::DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain)
{
    // Swapchain handles are only unique per device
    if (swapchain == VK_NULL_HANDLE || swapchain != _menuSwapchain || device != _ImVulkan_Info.Device)
        return;

    // FG can give the new swapchain the retired one's handle, that destroy is the old one
    if (swapchain == _menuOldSwapchain)
    {
        _menuOldSwapchain = VK_NULL_HANDLE;
        return;
    }

    LOG_DEBUG("Menu swapchain {:X} destroyed", (UINT64) swapchain);

    // Image views and framebuffers of its images go before it
    DestroyVulkanObjects(false, device, swapchain);
}

bool MenuOverlayVk::OnOtherWindow(HWND hwnd)
{
    auto menuHwnd = MenuOverlayBase::Handle();
    return MenuOverlayBase::IsInited() && menuHwnd != hwnd && menuHwnd != _releasedHwnd && IsWindow(menuHwnd);
}
