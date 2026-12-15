#include "pch.h"
#include "ExactSwapchain_Vk.h"

#include "Vulkan_Hooks.h"

#include <framegen/IFGFeature_Vk.h>
#include <misc/DeferredRelease.h>
#include <shaders/Shader_Vk.h>

#include <magic_enum.hpp>

#include <algorithm>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace
{
// What the game renders into instead of the swapchain's images
struct GameImage
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;

    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE; // Signaled when the last copy is done
    bool copying = false;           // The fence has a submitted copy nobody waited for yet

    bool acquired = false;
    uint32_t target = 0; // The swapchain's image acquired with it
    uint64_t lastPresent = 0;
};

// The game synchronizes the calls with its swapchain, only the map below is used from several threads
struct Swapchain
{
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent {};
    uint32_t layers = 1;

    std::vector<VkImage> targets;    // The swapchain's images
    std::vector<VkSemaphore> copied; // One per target, reusable once the target is acquired again
    std::vector<GameImage> images;

    std::vector<std::pair<VkQueue, uint32_t>> queues; // The device's with their families
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t poolFamily = UINT32_MAX;

    uint64_t presents = 0;

    // FG outputs can reuse the old swapchain's handle, the next destroy is the old one's
    bool oldHandle = false;
};

std::mutex _mutex;
std::unordered_map<VkSwapchainKHR, std::shared_ptr<Swapchain>> _swapchains;

// A present has no device, the handle is matched on its own there
std::shared_ptr<Swapchain> Find(VkSwapchainKHR swapchain, VkDevice device = VK_NULL_HANDLE)
{
    std::scoped_lock lock(_mutex);

    auto it = _swapchains.find(swapchain);

    if (it == _swapchains.end() || (device != VK_NULL_HANDLE && it->second->device != device))
        return nullptr;

    return it->second;
}

// Copies and the present waiting for them can still be running
void Release(const std::shared_ptr<Swapchain>& swapchain)
{
    DeferredRelease::Enqueue(
        [swapchain]()
        {
            const auto device = swapchain->device;

            // Frees the command buffers
            if (swapchain->pool != VK_NULL_HANDLE)
                vkDestroyCommandPool(device, swapchain->pool, nullptr);

            for (auto& image : swapchain->images)
            {
                if (image.fence != VK_NULL_HANDLE)
                    vkDestroyFence(device, image.fence, nullptr);

                if (image.image != VK_NULL_HANDLE)
                    vkDestroyImage(device, image.image, nullptr);

                if (image.memory != VK_NULL_HANDLE)
                    vkFreeMemory(device, image.memory, nullptr);
            }

            for (auto semaphore : swapchain->copied)
            {
                if (semaphore != VK_NULL_HANDLE)
                    vkDestroySemaphore(device, semaphore, nullptr);
            }
        },
        (uint64_t) swapchain->device);
}

bool CreateImage(VkPhysicalDevice physicalDevice, VkDevice device, const VkSwapchainCreateInfoKHR& createInfo,
                 GameImage& image)
{
    VkImageCreateInfo imageInfo { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = createInfo.imageFormat;
    imageInfo.extent = { createInfo.imageExtent.width, createInfo.imageExtent.height, 1 };
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = createInfo.imageArrayLayers;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = createInfo.imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imageInfo.sharingMode = createInfo.imageSharingMode;
    imageInfo.queueFamilyIndexCount = createInfo.queueFamilyIndexCount;
    imageInfo.pQueueFamilyIndices = createInfo.pQueueFamilyIndices;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    // Same as the swapchain's images have it, with the formats of their views
    VkImageFormatListCreateInfo formatList {};

    if ((createInfo.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0)
    {
        imageInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

        for (auto next = (const VkBaseInStructure*) createInfo.pNext; next != nullptr; next = next->pNext)
        {
            if (next->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
                continue;

            formatList = *(const VkImageFormatListCreateInfo*) next;
            formatList.pNext = nullptr;
            imageInfo.pNext = &formatList;
            break;
        }
    }

    if (auto result = vkCreateImage(device, &imageInfo, nullptr, &image.image); result != VK_SUCCESS)
    {
        LOG_ERROR("vkCreateImage error: {}", magic_enum::enum_name(result));
        return false;
    }

    VkMemoryRequirements requirements {};
    vkGetImageMemoryRequirements(device, image.image, &requirements);

    VkMemoryAllocateInfo allocInfo { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex =
        Shader_Vk::FindMemoryType(physicalDevice, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (allocInfo.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(device, &allocInfo, nullptr, &image.memory) != VK_SUCCESS ||
        vkBindImageMemory(device, image.image, image.memory, 0) != VK_SUCCESS)
    {
        LOG_ERROR("Can't allocate the memory of an image");
        return false;
    }

    VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

    if (auto result = vkCreateFence(device, &fenceInfo, nullptr, &image.fence); result != VK_SUCCESS)
    {
        LOG_ERROR("vkCreateFence error: {}", magic_enum::enum_name(result));
        return false;
    }

    return true;
}

// Command buffers for the family of the presenting queue, games only present from one
bool PrepareCommandBuffers(Swapchain& swapchain, VkQueue queue)
{
    auto it = std::ranges::find(swapchain.queues, queue, &std::pair<VkQueue, uint32_t>::first);

    if (it == swapchain.queues.end())
    {
        LOG_ERROR("Present from an unknown queue {:X}", (size_t) queue);
        return false;
    }

    const auto family = it->second;

    if (swapchain.poolFamily == family)
        return true;

    if (swapchain.pool != VK_NULL_HANDLE)
    {
        for (auto& image : swapchain.images)
        {
            if (image.copying)
                vkWaitForFences(swapchain.device, 1, &image.fence, VK_TRUE, UINT64_MAX);

            image.copying = false;
        }

        vkDestroyCommandPool(swapchain.device, swapchain.pool, nullptr);
        swapchain.poolFamily = UINT32_MAX;
    }

    VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = family;

    if (auto result = vkCreateCommandPool(swapchain.device, &poolInfo, nullptr, &swapchain.pool); result != VK_SUCCESS)
    {
        LOG_ERROR("vkCreateCommandPool error: {}", magic_enum::enum_name(result));
        swapchain.pool = VK_NULL_HANDLE;
        return false;
    }

    for (auto& image : swapchain.images)
    {
        VkCommandBufferAllocateInfo allocInfo { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        allocInfo.commandPool = swapchain.pool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;

        if (auto result = vkAllocateCommandBuffers(swapchain.device, &allocInfo, &image.cmdBuffer);
            result != VK_SUCCESS)
        {
            LOG_ERROR("vkAllocateCommandBuffers error: {}", magic_enum::enum_name(result));
            return false;
        }
    }

    swapchain.poolFamily = family;
    return true;
}

VkResult RecordCopy(const Swapchain& swapchain, const GameImage& image)
{
    const auto cmdBuffer = image.cmdBuffer;
    const auto target = swapchain.targets[image.target];

    VkCommandBufferBeginInfo beginInfo { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (auto result = vkBeginCommandBuffer(cmdBuffer, &beginInfo); result != VK_SUCCESS)
        return result;

    IFGFeature_Vk::ImageBarrier(cmdBuffer, image.image, swapchain.format, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    IFGFeature_Vk::ImageBarrier(cmdBuffer, target, swapchain.format, VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    VkImageCopy region {};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, swapchain.layers };
    region.dstSubresource = region.srcSubresource;
    region.extent = { swapchain.extent.width, swapchain.extent.height, 1 };

    vkCmdCopyImage(cmdBuffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    IFGFeature_Vk::ImageBarrier(cmdBuffer, target, swapchain.format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    // The game can keep using the presented contents after the next acquire
    IFGFeature_Vk::ImageBarrier(cmdBuffer, image.image, swapchain.format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    return vkEndCommandBuffer(cmdBuffer);
}
} // namespace

void ExactSwapchain_Vk::Created(VkDevice device, const VkSwapchainCreateInfoKHR& createInfo, VkSwapchainKHR swapchain,
                                const std::vector<VkImage>& swapchainImages)
{
    {
        // A retired one whose handle got reused
        std::scoped_lock lock(_mutex);

        if (auto it = _swapchains.find(swapchain); it != _swapchains.end())
        {
            Release(it->second);
            _swapchains.erase(it);
        }
    }

    const auto wanted = createInfo.minImageCount;

    if (swapchainImages.size() <= wanted)
        return;

    struct VulkanHooks::GameDevice gameDevice;

    if ((createInfo.imageUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0 ||
        (createInfo.flags & ~VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0 ||
        !VulkanHooks::GetGameDevice(device, gameDevice))
    {
        LOG_WARN("Swapchain has {} images, the game asked for {} and might crash. Can't limit them, usage: {:X}, "
                 "flags: {:X}",
                 swapchainImages.size(), wanted, createInfo.imageUsage, createInfo.flags);
        return;
    }

    auto created = std::make_shared<Swapchain>();
    created->device = device;
    created->format = createInfo.imageFormat;
    created->extent = createInfo.imageExtent;
    created->layers = createInfo.imageArrayLayers;
    created->targets = swapchainImages;
    created->copied.resize(swapchainImages.size(), VK_NULL_HANDLE);
    created->images.resize(wanted);
    created->queues = std::move(gameDevice.queues);
    created->oldHandle = createInfo.oldSwapchain == swapchain;

    bool succeeded = true;

    for (auto& image : created->images)
        succeeded = succeeded && CreateImage(gameDevice.physicalDevice, device, createInfo, image);

    for (auto& semaphore : created->copied)
    {
        VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        succeeded = succeeded && vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore) == VK_SUCCESS;
    }

    if (!succeeded)
    {
        LOG_ERROR("Can't create the {} images for the game, it gets the swapchain's {} and might crash", wanted,
                  swapchainImages.size());
        Release(created);
        return;
    }

    LOG_INFO("Swapchain has {} images, the game asked for {}. It gets its own ones, copied at the present",
             swapchainImages.size(), wanted);

    std::scoped_lock lock(_mutex);
    _swapchains[swapchain] = std::move(created);
}

void ExactSwapchain_Vk::Destroyed(VkDevice device, VkSwapchainKHR swapchain)
{
    std::scoped_lock lock(_mutex);

    auto it = _swapchains.find(swapchain);

    if (it == _swapchains.end() || it->second->device != device)
        return;

    if (std::exchange(it->second->oldHandle, false))
        return;

    Release(it->second);
    _swapchains.erase(it);
}

void ExactSwapchain_Vk::ReleaseDevice(VkDevice device)
{
    std::scoped_lock lock(_mutex);

    std::erase_if(_swapchains,
                  [device](const auto& entry)
                  {
                      if (entry.second->device != device)
                          return false;

                      Release(entry.second);
                      return true;
                  });
}

std::optional<ExactSwapchain_Vk::Status> ExactSwapchain_Vk::GetStatus()
{
    std::scoped_lock lock(_mutex);

    if (_swapchains.empty())
        return std::nullopt;

    const auto& swapchain = *_swapchains.begin()->second;
    return Status { (uint32_t) swapchain.images.size(), (uint32_t) swapchain.targets.size() };
}

std::optional<VkResult> ExactSwapchain_Vk::GetImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pCount,
                                                     VkImage* pImages)
{
    auto found = Find(swapchain, device);

    if (found == nullptr)
        return std::nullopt;

    const auto count = (uint32_t) found->images.size();

    if (pImages == nullptr)
    {
        *pCount = count;
        return VK_SUCCESS;
    }

    *pCount = std::min(*pCount, count);

    for (uint32_t i = 0; i < *pCount; i++)
        pImages[i] = found->images[i].image;

    return *pCount < count ? VK_INCOMPLETE : VK_SUCCESS;
}

std::optional<VkResult> ExactSwapchain_Vk::Acquire(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                                   uint32_t* pImageIndex, const AcquireFunction& acquire)
{
    auto found = Find(swapchain, device);

    if (found == nullptr)
        return std::nullopt;

    const auto timeoutResult = timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;

    // The one presented the longest ago, its copy is the most likely to be done
    GameImage* next = nullptr;

    for (auto& image : found->images)
    {
        if (!image.acquired && (next == nullptr || image.lastPresent < next->lastPresent))
            next = &image;
    }

    if (next == nullptr)
    {
        LOG_WARN("The game has all {} images acquired", found->images.size());
        return timeoutResult;
    }

    // The game must not render into it while it's still read
    if (next->copying)
    {
        const auto result = vkWaitForFences(device, 1, &next->fence, VK_TRUE, timeout);

        if (result != VK_SUCCESS)
            return result == VK_TIMEOUT ? timeoutResult : result;

        next->copying = false;
    }

    const auto result = acquire();

    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
        return result;

    next->acquired = true;
    next->target = *pImageIndex;
    *pImageIndex = (uint32_t) (next - found->images.data());

    return result;
}

VkResult ExactSwapchain_Vk::Present(VkQueue queue, VkPresentInfoKHR& presentInfo)
{
    std::shared_ptr<Swapchain> found;

    for (uint32_t i = 0; i < presentInfo.swapchainCount && found == nullptr; i++)
        found = Find(presentInfo.pSwapchains[i]);

    if (found == nullptr)
        return VK_SUCCESS;

    const auto index = presentInfo.pImageIndices[0];

    if (presentInfo.swapchainCount != 1 || index >= found->images.size() || !found->images[index].acquired)
    {
        LOG_ERROR("Can't present {} swapchains, image {}", presentInfo.swapchainCount, index);
        return VK_ERROR_OUT_OF_DATE_KHR;
    }

    if (!PrepareCommandBuffers(*found, queue))
        return VK_ERROR_OUT_OF_DATE_KHR;

    auto& image = found->images[index];

    if (auto result = RecordCopy(*found, image); result != VK_SUCCESS)
    {
        LOG_ERROR("Can't record the copy: {}", magic_enum::enum_name(result));
        return result;
    }

    // The game's rendering waited for the swapchain's image, these semaphores wait for the rendering
    const std::vector<VkPipelineStageFlags> waitStages(presentInfo.waitSemaphoreCount,
                                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.waitSemaphoreCount = presentInfo.waitSemaphoreCount;
    submitInfo.pWaitSemaphores = presentInfo.pWaitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages.data();
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &image.cmdBuffer;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &found->copied[image.target];

    vkResetFences(found->device, 1, &image.fence);

    if (auto result = vkQueueSubmit(queue, 1, &submitInfo, image.fence); result != VK_SUCCESS)
    {
        LOG_ERROR("vkQueueSubmit error: {}", magic_enum::enum_name(result));
        return result;
    }

    image.copying = true;
    image.acquired = false;
    image.lastPresent = ++found->presents;

    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = submitInfo.pSignalSemaphores;
    presentInfo.pImageIndices = &image.target;

    return VK_SUCCESS;
}
