#include "pch.h"

#include "Vulkan_Hooks.h"

#include <Util.h>
#include <Config.h>
#include <SysUtils.h>

#include <menu/menu_overlay_vk.h>
#include <menu/menu_common.h>
#include <imgui/ImGuiNotify.hpp>
#include <proxies/KernelBase_Proxy.h>
#include <upscalers/IFeature_Vk.h>
#include <upscalers/UpscalerInstances.h>
#include <framegen/ffx/FSRFG_Vk.h>
#include <framegen/dlssg/DLSSG_Vk.h>
#include <framegen/reprojection/Reprojection_Vk.h>
#include <framegen/flipmeter/FlipMeterFG_Vk.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <fsr4/FSR4DriverProviderVk.h>

#include <misc/FrameLimit.h>
#include <misc/DeferredRelease.h>
#include <optill/OptiLL.h>
#include "Reflex_Hooks.h"
#include "ExactSwapchain_Vk.h"

#include <spoofing/Vulkan_Spoofing.h>
#include <hudfix/Hudfix_Vk.h>
#include <inputs/NVNGX_DLSS.h>
#include <inputs/FfxApi_Vk.h>
#include <inputs/FSR2_Vk.h>
#include <inputs/XeSS_Vulkan.h>

#include <vulkan/vulkan.h>

#include <algorithm>
#include <span>
#include <unordered_map>
#include <unordered_set>

#include <detours/detours.h>
#include <misc/IdentifyGpu.h>
#include <misc/CustomVulkan.h>

#include "Hook_Utils.h"

#include <low_latency/input/input_common.h>
#include <low_latency/input/input_reflex_vk.h>
#include <low_latency/input/input_antilag_vk.h>
#include <low_latency/low_latency_tech/lfx2_device.h>

#pragma intrinsic(_ReturnAddress)

// for menu rendering
static VkDevice _device = VK_NULL_HANDLE;
static VkInstance _instance = VK_NULL_HANDLE;
static VkPhysicalDevice _PD = VK_NULL_HANDLE;
static HWND _hwnd = nullptr;

// Devices created while hooked, their destroy goes through the hook too
static std::mutex _hookedDevicesMutex;
static std::unordered_set<uint64_t> _hookedDevices;

// The game's own devices, for LatencyFleX 2
static std::mutex _gameDevicesMutex;
static std::unordered_map<VkDevice, struct VulkanHooks::GameDevice> _gameDevices;

static std::mutex _vkApiVersionMutex;
static std::unordered_map<VkInstance, uint32_t> _instanceApiVersions; // What the game asked for
static std::unordered_map<VkInstance, CustomVulkan::Instance> _createdInstances;
static std::unordered_map<VkPhysicalDevice, VkInstance> _physicalDeviceInstances;

static std::mutex _surfaceWindowsMutex;
static std::unordered_map<VkSurfaceKHR, HWND> _surfaceWindows;

// Overlay and probe swapchains passed to the driver, swapchain handles are only unique per device
static std::mutex _passThroughSwapchainsMutex;
static std::vector<std::pair<VkDevice, VkSwapchainKHR>> _passThroughSwapchains;

PFN_vkCreateDevice o_vkCreateDevice = nullptr;
PFN_vkCreateInstance o_vkCreateInstance = nullptr;
PFN_vkCreateWin32SurfaceKHR o_vkCreateWin32SurfaceKHR = nullptr;
static PFN_vkDestroyInstance o_vkDestroyInstance = nullptr;
static PFN_vkDestroyDevice o_vkDestroyDevice = nullptr;
PFN_vkQueuePresentKHR o_QueuePresentKHR = nullptr;
PFN_vkCreateSwapchainKHR o_CreateSwapchainKHR = nullptr;
static PFN_vkDestroySwapchainKHR o_DestroySwapchainKHR = nullptr;
static PFN_vkGetSwapchainImagesKHR o_GetSwapchainImagesKHR = nullptr;
static PFN_vkAcquireNextImageKHR o_AcquireNextImageKHR = nullptr;
static PFN_vkAcquireNextImage2KHR o_AcquireNextImage2KHR = nullptr;
static PFN_vkSetHdrMetadataEXT o_SetHdrMetadataEXT = nullptr;
static PFN_vkWaitForPresentKHR o_WaitForPresentKHR = nullptr;
static PFN_vkWaitForPresent2KHR o_WaitForPresent2KHR = nullptr;
static PFN_vkGetInstanceProcAddr o_vkGetInstanceProcAddr = nullptr;
static PFN_vkGetDeviceProcAddr o_vkGetDeviceProcAddr = nullptr;
static PFN_vkEnumeratePhysicalDevices o_vkEnumeratePhysicalDevices = nullptr;
static PFN_vkEnumeratePhysicalDeviceGroups o_vkEnumeratePhysicalDeviceGroups = nullptr;
static PFN_vkEnumeratePhysicalDeviceGroupsKHR o_vkEnumeratePhysicalDeviceGroupsKHR = nullptr;

// Those aren't hooked, just grabbed for use
static PFN_vkGetPhysicalDeviceFeatures2 o_vkGetPhysicalDeviceFeatures2 = nullptr;
PFN_vkCreateSemaphore VulkanHooks::o_vkCreateSemaphore = nullptr;
PFN_vkAntiLagUpdateAMD VulkanHooks::o_vkAntiLagUpdateAMD = nullptr;

// The device with VK_NV_low_latency2 enabled
static VkDevice _lowLatency2Device = VK_NULL_HANDLE;

// Device with VK_KHR/EXT_present_mode_fifo_latest_ready, the override can only use the mode on it
static VkDevice _fifoLatestReadyDevice = VK_NULL_HANDLE;

// The game's swapchain, its presents ask the game to recreate it when the present mode override changes
static VkSwapchainKHR _gameSwapchain = VK_NULL_HANDLE;

// Presents that asked for it since the swapchain was created
static std::atomic<uint32_t> _recreateRequests = 0;

// The result that asked for it in the thread's last game present, see TakeRecreateRequest
static thread_local VkResult _recreateResult = VK_SUCCESS;

// Suboptimal presents of the FG output's swapchain in a row, and how many times the game was asked to recreate it
static uint32_t _suboptimalPresents = 0;
static uint32_t _goodPresents = 0;
static uint32_t _suboptimalRecreates = 0;

// The frames of a suboptimal swapchain can stay off the screen until it's recreated (Wine, after window changes like
// the ones at launch). True when the game should be asked for it, but not forever when a new one doesn't help
static bool NeedsSuboptimalRecreate(VkResult result)
{
    constexpr uint32_t PresentsToRecreate = 30;
    constexpr uint32_t PresentsToForget = 300;
    constexpr uint32_t MaxRecreates = 3;

    if (result != VK_SUBOPTIMAL_KHR)
    {
        _suboptimalPresents = 0;

        // The first presents of a new swapchain are fine even when it turns suboptimal after
        if (result == VK_SUCCESS && ++_goodPresents >= PresentsToForget)
            _suboptimalRecreates = 0;

        return false;
    }

    _goodPresents = 0;

    if (++_suboptimalPresents < PresentsToRecreate || _suboptimalRecreates >= MaxRecreates)
        return false;

    _suboptimalPresents = 0;
    _suboptimalRecreates++;
    return true;
}

// Games that didn't recreate it after this many suboptimal presents ignore those
static constexpr uint32_t SuboptimalRequests = 30;

// dxvk/vkd3d-proton's devices with their physical device, for the present modes of their swapchains' surfaces
static std::mutex _dxgiMutex;
static std::unordered_map<VkDevice, VkPhysicalDevice> _dxgiDevices;

// dxvk/vkd3d-proton's swapchains: the present mode forced at creation, and the override they were created for. A
// different override asks them to recreate the swapchain.
struct DxgiSwapchain
{
    VkPresentModeKHR forcedMode = VK_PRESENT_MODE_MAX_ENUM_KHR;
    std::optional<int> modeOverride;
};

static std::unordered_map<VkSwapchainKHR, DxgiSwapchain> _dxgiSwapchains;

// The present mode override of dxvk/vkd3d-proton's swapchains, none while V-Sync goes through DXGI
static std::optional<int> DxgiPresentModeOverride()
{
    auto config = Config::Instance();

    if (!config->VsyncThroughVulkan.value_or_default() || !config->VulkanPresentMode.has_value())
        return std::nullopt;

    return config->VulkanPresentMode.value();
}

// Size of the structs dxvk/vkd3d-proton's swapchain create and present chains can have, 0 for unknown ones
static size_t ChainStructSize(VkStructureType sType)
{
    switch (sType)
    {
    // VkSwapchainCreateInfoKHR
    case VK_STRUCTURE_TYPE_DEVICE_GROUP_SWAPCHAIN_CREATE_INFO_KHR:
        return sizeof(VkDeviceGroupSwapchainCreateInfoKHR);
    case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT:
        return sizeof(VkImageCompressionControlEXT);
    case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO:
        return sizeof(VkImageFormatListCreateInfo);
    case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT:
        return sizeof(VkSurfaceFullScreenExclusiveInfoEXT);
    case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT:
        return sizeof(VkSurfaceFullScreenExclusiveWin32InfoEXT);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_COUNTER_CREATE_INFO_EXT:
        return sizeof(VkSwapchainCounterCreateInfoEXT);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_DISPLAY_NATIVE_HDR_CREATE_INFO_AMD:
        return sizeof(VkSwapchainDisplayNativeHdrCreateInfoAMD);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV:
        return sizeof(VkSwapchainLatencyCreateInfoNV);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_BARRIER_CREATE_INFO_NV:
        return sizeof(VkSwapchainPresentBarrierCreateInfoNV);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR:
        return sizeof(VkSwapchainPresentModesCreateInfoKHR);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_KHR:
        return sizeof(VkSwapchainPresentScalingCreateInfoKHR);

    // VkPresentInfoKHR
    case VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_INFO_KHR:
        return sizeof(VkDeviceGroupPresentInfoKHR);
    case VK_STRUCTURE_TYPE_DISPLAY_PRESENT_INFO_KHR:
        return sizeof(VkDisplayPresentInfoKHR);
    case VK_STRUCTURE_TYPE_FRAME_BOUNDARY_EXT:
        return sizeof(VkFrameBoundaryEXT);
    case VK_STRUCTURE_TYPE_PRESENT_ID_KHR:
        return sizeof(VkPresentIdKHR);
    case VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR:
        return sizeof(VkPresentId2KHR);
    case VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR:
        return sizeof(VkPresentRegionsKHR);
    case VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE:
        return sizeof(VkPresentTimesInfoGOOGLE);
    case VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT:
        return sizeof(VkPresentTimingsInfoEXT);
    case VK_STRUCTURE_TYPE_SET_PRESENT_CONFIG_NV:
        return sizeof(VkSetPresentConfigNV);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR:
        return sizeof(VkSwapchainPresentFenceInfoKHR);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR:
        return sizeof(VkSwapchainPresentModeInfoKHR);

    default:
        return 0;
    }
}

static bool ChainHas(const void* chain, VkStructureType sType)
{
    for (auto next = (const VkBaseInStructure*) chain; next != nullptr; next = next->pNext)
    {
        if (next->sType == sType)
            return true;
    }

    return false;
}

// Changes a struct of a pNext chain that belongs to the caller: its structs up to that one are copied here, the
// copies link to the rest of the caller's chain, which stays untouched
class ChainCopy
{
  public:
    // The copy of the struct, nullptr when the chain doesn't have it or a struct before it has an unknown size
    template <typename T> T* CopyUpTo(const void* chain, VkStructureType sType)
    {
        _head = chain;
        size_t used = 0;
        VkBaseInStructure* last = nullptr;

        for (auto next = (const VkBaseInStructure*) chain; next != nullptr; next = next->pNext)
        {
            const size_t size = next->sType == sType ? sizeof(T) : ChainStructSize(next->sType);
            const size_t slot = (size + alignof(std::max_align_t) - 1) & ~(alignof(std::max_align_t) - 1);

            if (size == 0 || used + slot > sizeof(_storage))
            {
                LOG_DEBUG("Can't copy the pNext chain, struct {} before {}", (int) next->sType, (int) sType);
                break;
            }

            auto copy = reinterpret_cast<VkBaseInStructure*>(_storage + used);
            used += slot;
            std::memcpy(copy, next, size);

            if (last == nullptr)
                _head = copy;
            else
                last->pNext = copy;

            last = copy;

            if (next->sType == sType)
                return reinterpret_cast<T*>(copy);
        }

        _head = chain;
        return nullptr;
    }

    const void* Head() const { return _head; }

  private:
    alignas(std::max_align_t) std::byte _storage[1024];
    const void* _head = nullptr;
};

// Set while the FG output handles a swapchain call
static thread_local bool _inFGCall = false;

struct ScopedFGCall
{
    ScopedFGCall() : previous(_inFGCall) { _inFGCall = true; }
    ~ScopedFGCall() { _inFGCall = previous; }

  private:
    bool previous;
};

// FFX's and Streamline's swapchains call the driver through these hooks, those go straight to it.
// Streamline's DLSSG also presents the generated frames from its own thread.
static bool FromFGOutput(void* returnAddress)
{
    if (_inFGCall || StreamlineProxy::IsOwnCallOnCurrentThread())
        return true;

    return State::Instance().IsExclusiveOptiStreamlineModule(Util::GetCallerModule(returnAddress));
}

// FG outputs present the real and the generated frames through this
static VkResult FGOutputQueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    MenuCommon::FGOutputPresent();
    Lfx2Device::vk_driver_present();
    ScopedVulkanCreatingSC scopedVulkanCreatingSC {};
    return o_QueuePresentKHR(queue, pPresentInfo);
}

// The FG output's or the driver's images of the game's swapchain, the ones below ExactSwapchain_Vk
static VkResult GetOutputImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                VkImage* pSwapchainImages)
{
    auto fg = State::Instance().currentVkFG;

    if (fg == nullptr || !fg->OwnsSwapchain(swapchain))
        return o_GetSwapchainImagesKHR(device, swapchain, pSwapchainImageCount, pSwapchainImages);

    ScopedFGCall fgCall {};

    // A count above the swapchain's is legal, Streamline's proxy swapchain then
    // leaves null images in the array and the game's vkCreateImageView crashes the driver
    if (pSwapchainImages != nullptr && pSwapchainImageCount != nullptr)
    {
        uint32_t available = 0;

        if (fg->GetSwapchainImages(device, swapchain, &available, nullptr) == VK_SUCCESS &&
            *pSwapchainImageCount > available)
        {
            LOG_DEBUG("Clamping the requested swapchain image count {} to {}", *pSwapchainImageCount, available);
            *pSwapchainImageCount = available;
        }
    }

    return fg->GetSwapchainImages(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

static std::vector<VkImage> GetOutputImages(VkDevice device, VkSwapchainKHR swapchain)
{
    uint32_t count = 0;
    std::vector<VkImage> images;
    auto result = GetOutputImages(device, swapchain, &count, nullptr);

    if (result == VK_SUCCESS)
    {
        images.resize(count);
        result = GetOutputImages(device, swapchain, &count, images.data());
    }

    if (result != VK_SUCCESS)
    {
        LOG_ERROR("vkGetSwapchainImagesKHR error: {}", (int) result);
        return {};
    }

    return images;
}

// The present has no device, the handles are matched on their own like the menu's
static bool IsPassThroughPresent(const VkPresentInfoKHR* pPresentInfo)
{
    if (pPresentInfo == nullptr || pPresentInfo->swapchainCount == 0)
        return false;

    std::scoped_lock lock(_passThroughSwapchainsMutex);

    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++)
    {
        if (std::ranges::find(_passThroughSwapchains, pPresentInfo->pSwapchains[i],
                              &std::pair<VkDevice, VkSwapchainKHR>::second) == _passThroughSwapchains.end())
        {
            return false;
        }
    }

    return true;
}

static bool IsPassThroughSwapchain(VkDevice device, VkSwapchainKHR swapchain)
{
    std::scoped_lock lock(_passThroughSwapchainsMutex);
    return std::ranges::find(_passThroughSwapchains, std::pair(device, swapchain)) != _passThroughSwapchains.end();
}

static bool ForgetPassThroughSwapchain(VkDevice device, VkSwapchainKHR swapchain)
{
    std::scoped_lock lock(_passThroughSwapchainsMutex);
    return std::erase(_passThroughSwapchains, std::pair(device, swapchain)) > 0;
}

// VK_NV_low_latency2's sleep signals a timeline semaphore
static bool TimelineSemaphoresEnabled(const VkDeviceCreateInfo* pCreateInfo)
{
    for (auto next = (const VkBaseInStructure*) pCreateInfo->pNext; next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES &&
            ((const VkPhysicalDeviceVulkan12Features*) next)->timelineSemaphore)
        {
            return true;
        }

        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES &&
            ((const VkPhysicalDeviceTimelineSemaphoreFeatures*) next)->timelineSemaphore)
        {
            return true;
        }
    }

    return false;
}

static bool Synchronization2Enabled(const VkDeviceCreateInfo* pCreateInfo)
{
    for (auto next = (const VkBaseInStructure*) pCreateInfo->pNext; next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES &&
            ((const VkPhysicalDeviceVulkan13Features*) next)->synchronization2)
        {
            return true;
        }

        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES &&
            ((const VkPhysicalDeviceSynchronization2Features*) next)->synchronization2)
        {
            return true;
        }
    }

    return false;
}

static bool HasExtension(const VkInstanceCreateInfo* pCreateInfo, const char* extension)
{
    if (pCreateInfo == nullptr || pCreateInfo->ppEnabledExtensionNames == nullptr)
        return false;

    return std::ranges::any_of(std::span(pCreateInfo->ppEnabledExtensionNames, pCreateInfo->enabledExtensionCount),
                               [extension](const char* ext) { return std::strcmp(ext, extension) == 0; });
}

static bool HasExtension(const VkDeviceCreateInfo* pCreateInfo, const char* extension)
{
    if (pCreateInfo == nullptr || pCreateInfo->ppEnabledExtensionNames == nullptr)
        return false;

    return std::ranges::any_of(std::span(pCreateInfo->ppEnabledExtensionNames, pCreateInfo->enabledExtensionCount),
                               [extension](const char* ext) { return std::strcmp(ext, extension) == 0; });
}

// LatencyFleX 2 reads its GPU timestamps back with calibrated timestamps. The extension goes after spoofing's list
// into extensions, which has to outlive the create. false when nothing is added.
static bool AddCalibratedTimestamps(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo,
                                    std::vector<const char*>& extensions)
{
    if (HasExtension(&createInfo, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) ||
        HasExtension(&createInfo, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
    {
        return false;
    }

    std::vector<VkExtensionProperties> supported;
    {
        // The driver's, not the spoofed ones
        ScopedSkipSpoofingThread skipSpoofingThread {};
        uint32_t count = 0;

        if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr) != VK_SUCCESS)
            return false;

        supported.resize(count);

        if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, supported.data()) != VK_SUCCESS)
            return false;

        supported.resize(count);
    }

    const char* extension = nullptr;

    for (auto name : { VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME })
    {
        if (std::ranges::any_of(supported, [name](const VkExtensionProperties& ext)
                                { return std::strcmp(ext.extensionName, name) == 0; }))
        {
            extension = name;
            break;
        }
    }

    if (extension == nullptr)
        return false;

    LOG_INFO("Adding {} for LatencyFleX 2", extension);

    extensions.assign(createInfo.ppEnabledExtensionNames,
                      createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount);
    extensions.push_back(extension);

    createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    createInfo.ppEnabledExtensionNames = extensions.data();
    return true;
}

// From the create info passed to the driver, while the features spoofing enabled are still set
static void TrackGameDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
                            const VkDeviceCreateInfo* pCreateInfo)
{
    struct VulkanHooks::GameDevice info {};
    info.instance = instance;
    info.physicalDevice = physicalDevice;
    info.device = device;
    info.timelineSemaphores = TimelineSemaphoresEnabled(pCreateInfo);
    info.calibratedTimestamps = HasExtension(pCreateInfo, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) ||
                                HasExtension(pCreateInfo, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    info.synchronization2 = Synchronization2Enabled(pCreateInfo);

    // Queues with flags need vkGetDeviceQueue2
    for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++)
    {
        const auto& queueInfo = pCreateInfo->pQueueCreateInfos[i];

        if (queueInfo.flags != 0)
            continue;

        for (uint32_t index = 0; index < queueInfo.queueCount; index++)
        {
            VkQueue queue = VK_NULL_HANDLE;
            vkGetDeviceQueue(device, queueInfo.queueFamilyIndex, index, &queue);

            if (queue != VK_NULL_HANDLE)
                info.queues.emplace_back(queue, queueInfo.queueFamilyIndex);
        }
    }

    LOG_INFO("Game device {:X}, timeline semaphores: {}, calibrated timestamps: {}, synchronization2: {}, queues: {}",
             (size_t) device, info.timelineSemaphores, info.calibratedTimestamps, info.synchronization2,
             info.queues.size());

    std::scoped_lock lock(_gameDevicesMutex);
    _gameDevices[device] = std::move(info);
}

// Forward declaration
static VkResult hkvkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo);
static VkResult hkvkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                       const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain);
static void hkvkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator);
static VkResult hkvkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                          VkImage* pSwapchainImages);
static VkResult hkvkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                        VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex);
static VkResult hkvkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo,
                                         uint32_t* pImageIndex);
static void hkvkSetHdrMetadataEXT(VkDevice device, uint32_t swapchainCount, const VkSwapchainKHR* pSwapchains,
                                  const VkHdrMetadataEXT* pMetadata);
static VkResult hkvkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId, uint64_t timeout);
static VkResult hkvkWaitForPresent2KHR(VkDevice device, VkSwapchainKHR swapchain,
                                       const VkPresentWait2InfoKHR* pPresentWait2Info);

// Streamline may cache these pointers before its plugin becomes shared with the game.
// Bypass overlay detours but decide ownership at invocation, not at proc-address lookup.
static PFN_vkVoidFunction StreamlineSwapchainFunction(const char* pName, void* returnAddress)
{
    if (VulkanHooks::OriginalSwapchainFunction(pName) == nullptr ||
        (!StreamlineProxy::IsOwnCallOnCurrentThread() &&
         !State::Instance().IsOptiStreamlineModule(Util::GetCallerModule(returnAddress))))
    {
        return nullptr;
    }

    if (std::strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return (PFN_vkVoidFunction) hkvkCreateSwapchainKHR;

    if (std::strcmp(pName, "vkDestroySwapchainKHR") == 0)
        return (PFN_vkVoidFunction) hkvkDestroySwapchainKHR;

    if (std::strcmp(pName, "vkGetSwapchainImagesKHR") == 0)
        return (PFN_vkVoidFunction) hkvkGetSwapchainImagesKHR;

    if (std::strcmp(pName, "vkAcquireNextImageKHR") == 0)
        return (PFN_vkVoidFunction) hkvkAcquireNextImageKHR;

    if (std::strcmp(pName, "vkQueuePresentKHR") == 0)
        return (PFN_vkVoidFunction) hkvkQueuePresentKHR;

    if (std::strcmp(pName, "vkSetHdrMetadataEXT") == 0)
        return (PFN_vkVoidFunction) hkvkSetHdrMetadataEXT;

    return nullptr;
}

// Swapchain calls coming from dxvk/vkd3d-proton's DXGI based modules
// For those the menu is drawn on the DXGI swapchain instead
static bool IsDxgiBackedCaller(void* returnAddress)
{
    // dxvk and vkd3d-proton present from their own threads
    thread_local HMODULE lastModule = nullptr;
    thread_local bool lastResult = false;

    auto module = Util::GetCallerModule(returnAddress);

    if (module == nullptr || module == dllModule)
        return false;

    if (module == lastModule)
        return lastResult;

    auto name = Util::WhoIsTheCaller(returnAddress);
    to_lower_in_place(name);

    lastModule = module;
    lastResult = name == "dxgi.dll" || name == "d3d11.dll" || name == "d3d10core.dll" || name == "d3d12.dll" ||
                 name == "d3d12core.dll";

    LOG_DEBUG("Swapchain caller: {}, DXGI backed: {}", name, lastResult);

    return lastResult;
}

static bool IsVkd3dCaller(void* returnAddress)
{
    if (!IsDxgiBackedCaller(returnAddress))
        return false;

    auto name = Util::WhoIsTheCaller(returnAddress);
    to_lower_in_place(name);

    return name == "d3d12.dll" || name == "d3d12core.dll";
}

// The game's low latency calls go to the low latency inputs, nullptr for the other functions. dxvk and vkd3d-proton
// use them for the D3D games' own, those are the D3D inputs.
// fromDevice: orgFunc is from vkGetDeviceProcAddr, which only returns what the device has enabled
static PFN_vkVoidFunction LowLatencyInputHook(const char* pName, PFN_vkVoidFunction orgFunc, void* returnAddress,
                                              bool fromDevice)
{
    if (pName == nullptr || State::Instance().vulkanSkipHooks)
        return nullptr;

    // Also captured here in case the device was created before OptiScaler's hooks
    auto hook = [&]<typename PFN>(PFN& original, auto input) -> PFN_vkVoidFunction
    {
        if (IsDxgiBackedCaller(returnAddress))
            return nullptr;

        if (original == nullptr)
            original = (PFN) orgFunc;

        return (PFN_vkVoidFunction) input;
    };

    if (std::strcmp(pName, "vkSetLatencySleepModeNV") == 0)
        return hook(VulkanHooks::o_vkSetLatencySleepModeNV, &InputReflexVk::SetLatencySleepMode);

    if (std::strcmp(pName, "vkLatencySleepNV") == 0)
        return hook(VulkanHooks::o_vkLatencySleepNV, &InputReflexVk::LatencySleep);

    if (std::strcmp(pName, "vkSetLatencyMarkerNV") == 0)
        return hook(VulkanHooks::o_vkSetLatencyMarkerNV, &InputReflexVk::SetLatencyMarker);

    if (std::strcmp(pName, "vkGetLatencyTimingsNV") == 0)
        return hook(VulkanHooks::o_vkGetLatencyTimingsNV, &InputReflexVk::GetLatencyTimings);

    if (std::strcmp(pName, "vkQueueNotifyOutOfBandNV") == 0)
        return hook(VulkanHooks::o_vkQueueNotifyOutOfBandNV, &InputReflexVk::QueueNotifyOutOfBand);

    if (std::strcmp(pName, "vkAntiLagUpdateAMD") == 0)
    {
        // Wine's vkGetInstanceProcAddr returns it even when the device doesn't have VK_AMD_anti_lag, calling it crashes
        PFN_vkAntiLagUpdateAMD notCaptured = nullptr;
        return hook(fromDevice ? VulkanHooks::o_vkAntiLagUpdateAMD : notCaptured, &InputAntiLagVk::AntiLagUpdate);
    }

    return nullptr;
}

static bool EnableRadvCooperativeMatrix2()
{
    using PFN_wine_set_unix_env = LONG(WINAPI*)(const char*, const char*);

    const auto getModuleHandleW = KernelBaseProxy::GetModuleHandleW_();
    const auto getProcAddress = KernelBaseProxy::GetProcAddress_();
    if (!getModuleHandleW || !getProcAddress)
        return false;

    const auto ntdll = getModuleHandleW(L"ntdll.dll");
    if (!ntdll)
        return false;

    const auto setUnixEnv = reinterpret_cast<PFN_wine_set_unix_env>(getProcAddress(ntdll, "__wine_set_unix_env"));
    return setUnixEnv && setUnixEnv("radv_cooperative_matrix2_nv", "true") >= 0;
}

static void HookDevice(VkDevice InDevice)
{
    if (o_CreateSwapchainKHR != nullptr || State::Instance().vulkanSkipHooks)
        return;

    LOG_FUNC();

    o_QueuePresentKHR = (PFN_vkQueuePresentKHR) (vkGetDeviceProcAddr(InDevice, "vkQueuePresentKHR"));
    o_CreateSwapchainKHR = (PFN_vkCreateSwapchainKHR) (vkGetDeviceProcAddr(InDevice, "vkCreateSwapchainKHR"));
    o_DestroySwapchainKHR = (PFN_vkDestroySwapchainKHR) (vkGetDeviceProcAddr(InDevice, "vkDestroySwapchainKHR"));
    o_GetSwapchainImagesKHR = (PFN_vkGetSwapchainImagesKHR) (vkGetDeviceProcAddr(InDevice, "vkGetSwapchainImagesKHR"));
    o_AcquireNextImageKHR = (PFN_vkAcquireNextImageKHR) (vkGetDeviceProcAddr(InDevice, "vkAcquireNextImageKHR"));
    o_AcquireNextImage2KHR = (PFN_vkAcquireNextImage2KHR) (vkGetDeviceProcAddr(InDevice, "vkAcquireNextImage2KHR"));
    o_SetHdrMetadataEXT = (PFN_vkSetHdrMetadataEXT) (vkGetDeviceProcAddr(InDevice, "vkSetHdrMetadataEXT"));
    o_WaitForPresentKHR = (PFN_vkWaitForPresentKHR) (vkGetDeviceProcAddr(InDevice, "vkWaitForPresentKHR"));
    o_WaitForPresent2KHR = (PFN_vkWaitForPresent2KHR) (vkGetDeviceProcAddr(InDevice, "vkWaitForPresent2KHR"));

    if (o_CreateSwapchainKHR)
    {
        LOG_DEBUG("Hooking VkDevice");

        // Hook
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        if (o_QueuePresentKHR != nullptr)
            DetourAttach(&(PVOID&) o_QueuePresentKHR, hkvkQueuePresentKHR);

        if (o_CreateSwapchainKHR != nullptr)
            DetourAttach(&(PVOID&) o_CreateSwapchainKHR, hkvkCreateSwapchainKHR);

        if (o_DestroySwapchainKHR != nullptr)
            DetourAttach(&(PVOID&) o_DestroySwapchainKHR, hkvkDestroySwapchainKHR);

        if (o_GetSwapchainImagesKHR != nullptr)
            DetourAttach(&(PVOID&) o_GetSwapchainImagesKHR, hkvkGetSwapchainImagesKHR);

        if (o_AcquireNextImageKHR != nullptr)
            DetourAttach(&(PVOID&) o_AcquireNextImageKHR, hkvkAcquireNextImageKHR);

        if (o_AcquireNextImage2KHR != nullptr)
            DetourAttach(&(PVOID&) o_AcquireNextImage2KHR, hkvkAcquireNextImage2KHR);

        if (o_SetHdrMetadataEXT != nullptr)
            DetourAttach(&(PVOID&) o_SetHdrMetadataEXT, hkvkSetHdrMetadataEXT);

        if (o_WaitForPresentKHR != nullptr)
            DetourAttach(&(PVOID&) o_WaitForPresentKHR, hkvkWaitForPresentKHR);

        if (o_WaitForPresent2KHR != nullptr)
            DetourAttach(&(PVOID&) o_WaitForPresent2KHR, hkvkWaitForPresent2KHR);

        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to hook VkDevice, error code: {:X}", detourResult);
            o_QueuePresentKHR = nullptr;
            o_CreateSwapchainKHR = nullptr;
            o_DestroySwapchainKHR = nullptr;
            o_GetSwapchainImagesKHR = nullptr;
            o_AcquireNextImageKHR = nullptr;
            o_AcquireNextImage2KHR = nullptr;
            o_SetHdrMetadataEXT = nullptr;
            o_WaitForPresentKHR = nullptr;
            o_WaitForPresent2KHR = nullptr;
        }
    }
}

// Created with the device as the output's queues have to be added to it
static IFGFeature_Vk* CreateFGFeature()
{
    auto& state = State::Instance();

    const bool supportedInput = state.activeFgInput == FGInput::DLSSG || state.activeFgInput == FGInput::Upscaler;

    if (state.currentVkFG != nullptr || !supportedInput)
        return state.currentVkFG;

    if (state.activeFgOutput == FGOutput::FSRFG)
    {
        // Driver provided ML FG works without the FFX SDK
        FfxApiProxy::InitFfxVk();
        bool sdkLoaded = FfxApiProxy::IsFGReadyVk();
        bool driverLoaded = FSR4DriverProviderVk::InitFg();

        if (sdkLoaded || driverLoaded || FfxApiProxy::ActiveCustomFgVk() != nullptr)
            state.currentVkFG = new FSRFG_Vk();
        else
            LOG_ERROR("Can't load FFX Vulkan frame generation, FSR FG won't be available");
    }
    else if (state.activeFgOutput == FGOutput::DLSSG)
    {
        if (!StreamlineProxy::LoadStreamline())
        {
            if (state.currentFG == nullptr)
            {
                ImGui::InsertNotification({ ImGuiToastType::Error, 20000,
                                            "Can't init DLSSG Output\nAre you missing the streamline folder?" });

                LOG_ERROR("Can't load Streamline, disabling FGOutput");
                Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
                state.activeFgOutput = Config::Instance()->FGOutput.value_or_default();

                Config::Instance()->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::None);
                state.activeFgNvngx = Config::Instance()->FGNvngxReplacement.value_or_default();
            }
            else
            {
                LOG_WARN("Can't load Streamline for Vulkan, keeping existing D3D12 FGOutput");
            }
        }
        else if (DLSSG_Vk::InitStreamline())
            state.currentVkFG = new DLSSG_Vk();
        else
            LOG_ERROR("Can't init Streamline, DLSSG won't be available");
    }
    else if (state.activeFgOutput == FGOutput::Reprojection)
    {
        state.currentVkFG = new Reprojection_Vk();
    }
    else if (state.activeFgOutput == FGOutput::FlipMeter)
    {
        // Its frames come from a Nvngx replacement, not NVIDIA's DLSSG. Availability first, it picks the provider and
        // can fall back to NVIDIA's.
        if (Nvngx_FG::isVulkanAvailable() && Nvngx_FG::ActiveType() != FGNvngxReplacement::None)
        {
            state.currentVkFG = new FlipMeterFG_Vk();
        }
        else if (state.currentFG == nullptr)
        {
            ImGui::InsertNotification({ ImGuiToastType::Error, 20000,
                                        "Flip Meter output needs a FG Nvngx Replacement that supports Vulkan" });

            LOG_ERROR("No Nvngx replacement for Vulkan, disabling FGOutput");
            Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
            state.activeFgOutput = Config::Instance()->FGOutput.value_or_default();
        }
        else
        {
            LOG_WARN("No Nvngx replacement for Vulkan, keeping existing D3D12 FGOutput");
        }
    }

    return state.currentVkFG;
}

VALIDATE_HOOK(hkvkCreateWin32SurfaceKHR, PFN_vkCreateWin32SurfaceKHR)
static VkResult hkvkCreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                          const VkAllocationCallbacks* pAllocator, VkSurfaceKHR* pSurface)
{
    if (VulkanHooks::existingSurface != VK_NULL_HANDLE)
    {
        *pSurface = VulkanHooks::existingSurface;
        return VK_SUCCESS;
    }

    LOG_FUNC();

    auto result = o_vkCreateWin32SurfaceKHR(instance, pCreateInfo, pAllocator, pSurface);

    auto procHwnd = Util::GetProcessWindow();
    LOG_DEBUG("procHwnd: {0:X}, swapchain hwnd: {1:X}", (UINT64) procHwnd, (UINT64) pCreateInfo->hwnd);

    if (result == VK_SUCCESS)
    {
        std::scoped_lock lock(_surfaceWindowsMutex);
        _surfaceWindows[*pSurface] = pCreateInfo->hwnd;
    }

    if (result == VK_SUCCESS && !State::Instance().vulkanSkipHooks)
    {
        _instance = instance;
        State::Instance().VulkanInstance = instance;
        LOG_DEBUG("_instance captured: {0:X}", (UINT64) _instance);

        if (!MenuOverlayVk::OnOtherWindow(pCreateInfo->hwnd))
        {
            _hwnd = pCreateInfo->hwnd;
            LOG_DEBUG("_hwnd captured: {0:X}", (UINT64) _hwnd);
        }
    }

    LOG_FUNC_RESULT(result);

    return result;
}

static void TrackPhysicalDevice(VkInstance instance, VkPhysicalDevice physicalDevice)
{
    if (physicalDevice == VK_NULL_HANDLE)
        return;

    std::scoped_lock lock(_vkApiVersionMutex);
    _physicalDeviceInstances[physicalDevice] = instance;
}

static uint32_t GetPhysicalDeviceApiVersion(VkPhysicalDevice physicalDevice, VkInstance* instance = nullptr)
{
    if (instance != nullptr)
        *instance = VK_NULL_HANDLE;

    std::scoped_lock lock(_vkApiVersionMutex);

    const auto physicalDeviceIt = _physicalDeviceInstances.find(physicalDevice);
    if (physicalDeviceIt != _physicalDeviceInstances.end())
    {
        if (instance != nullptr)
            *instance = physicalDeviceIt->second;

        const auto instanceIt = _instanceApiVersions.find(physicalDeviceIt->second);
        if (instanceIt != _instanceApiVersions.end())
            return instanceIt->second;
    }

    LOG_WARN("No Vulkan instance API version tracked for VkPhysicalDevice {0:X}; API version is unknown",
             (UINT64) physicalDevice);

    return 0;
}

static CustomVulkan::Instance GetCreatedInstance(VkInstance instance)
{
    std::scoped_lock lock(_vkApiVersionMutex);

    const auto it = _createdInstances.find(instance);
    return it != _createdInstances.end() ? it->second : CustomVulkan::Instance {};
}

static void UntrackInstance(VkInstance instance)
{
    std::scoped_lock lock(_vkApiVersionMutex);
    _instanceApiVersions.erase(instance);
    _createdInstances.erase(instance);

    for (auto it = _physicalDeviceInstances.begin(); it != _physicalDeviceInstances.end();)
    {
        if (it->second == instance)
            it = _physicalDeviceInstances.erase(it);
        else
            ++it;
    }
}

VALIDATE_HOOK(hkvkEnumeratePhysicalDevices, PFN_vkEnumeratePhysicalDevices)
static VkResult hkvkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount,
                                             VkPhysicalDevice* pPhysicalDevices)
{
    const auto result = o_vkEnumeratePhysicalDevices(instance, pPhysicalDeviceCount, pPhysicalDevices);

    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceCount != nullptr &&
        pPhysicalDevices != nullptr)
    {
        for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i)
            TrackPhysicalDevice(instance, pPhysicalDevices[i]);
    }

    return result;
}

static void TrackPhysicalDeviceGroups(VkInstance instance, uint32_t groupCount,
                                      const VkPhysicalDeviceGroupProperties* groups)
{
    for (uint32_t groupIndex = 0; groupIndex < groupCount; ++groupIndex)
    {
        const auto& group = groups[groupIndex];
        for (uint32_t deviceIndex = 0; deviceIndex < group.physicalDeviceCount; ++deviceIndex)
            TrackPhysicalDevice(instance, group.physicalDevices[deviceIndex]);
    }
}

VALIDATE_HOOK(hkvkEnumeratePhysicalDeviceGroups, PFN_vkEnumeratePhysicalDeviceGroups)
static VkResult hkvkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                                  VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties)
{
    const auto result =
        o_vkEnumeratePhysicalDeviceGroups(instance, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceGroupCount != nullptr &&
        pPhysicalDeviceGroupProperties != nullptr)
        TrackPhysicalDeviceGroups(instance, *pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    return result;
}

VALIDATE_HOOK(hkvkEnumeratePhysicalDeviceGroupsKHR, PFN_vkEnumeratePhysicalDeviceGroupsKHR)
static VkResult hkvkEnumeratePhysicalDeviceGroupsKHR(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                                     VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties)
{
    const auto result =
        o_vkEnumeratePhysicalDeviceGroupsKHR(instance, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceGroupCount != nullptr &&
        pPhysicalDeviceGroupProperties != nullptr)
        TrackPhysicalDeviceGroups(instance, *pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    return result;
}

// Raises the version and adds the extensions for custom providers. The other parameters are what createInfo points to
// then. false when nothing is added.
static bool AddCustomRequirements(const std::vector<CustomVulkan::Provider>& customs, VkInstanceCreateInfo& createInfo,
                                  VkApplicationInfo& appInfo, std::vector<std::string>& extensions,
                                  std::vector<const char*>& extensionNames)
{
    bool added = false;

    if (createInfo.pApplicationInfo != nullptr)
        appInfo = *createInfo.pApplicationInfo;

    if (const auto version = CustomVulkan::ApiVersion(customs);
        std::max(appInfo.apiVersion, VK_API_VERSION_1_0) < version)
    {
        LOG_INFO("Raising the API version from {}.{} to {}.{} for custom providers",
                 VK_API_VERSION_MAJOR(appInfo.apiVersion), VK_API_VERSION_MINOR(appInfo.apiVersion),
                 VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version));

        appInfo.apiVersion = version;
        createInfo.pApplicationInfo = &appInfo;
        added = true;
    }

    std::vector<VkExtensionProperties> available;
    {
        ScopedSkipSpoofingThread skipSpoofingThread {};
        uint32_t count = 0;

        if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) == VK_SUCCESS)
        {
            available.resize(count);

            if (vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data()) != VK_SUCCESS)
                count = 0;

            available.resize(count);
        }
    }

    extensions = CustomVulkan::InstanceExtensions(customs, createInfo, available);

    if (extensions.empty())
        return added;

    extensionNames.assign(createInfo.ppEnabledExtensionNames,
                          createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount);

    for (const auto& name : extensions)
    {
        LOG_INFO("Adding {} for custom providers", name);
        extensionNames.push_back(name.c_str());
    }

    createInfo.enabledExtensionCount = static_cast<uint32_t>(extensionNames.size());
    createInfo.ppEnabledExtensionNames = extensionNames.data();
    return true;
}

VALIDATE_HOOK(hkvkCreateInstance, PFN_vkCreateInstance)
static VkResult hkvkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
                                   VkInstance* pInstance)
{
    LOG_FUNC();

    VkInstanceCreateInfo localCreateInfo {};
    memcpy(&localCreateInfo, pCreateInfo, sizeof(VkInstanceCreateInfo));

    const uint32_t requestedApiVersion =
        pCreateInfo->pApplicationInfo != nullptr && pCreateInfo->pApplicationInfo->apiVersion != 0
            ? pCreateInfo->pApplicationInfo->apiVersion
            : VK_API_VERSION_1_0;

    // Headless instances without VK_KHR_surface can't create surfaces or swapchains (e.g. plugin/compute probes)
    const bool hasSurface = HasExtension(&localCreateInfo, VK_KHR_SURFACE_EXTENSION_NAME);
    const bool dxgiBacked = IsDxgiBackedCaller(_ReturnAddress());
    const bool skipInstanceHooks =
        State::Instance().vulkanSkipHooks || State::Instance().creatingD3DDevice || !hasSurface;

    if (State::Instance().isRunningOnLinux && !skipInstanceHooks)
    {
        static const bool radvCooperativeMatrix2Enabled = EnableRadvCooperativeMatrix2();
        if (radvCooperativeMatrix2Enabled)
        {
            LOG_INFO("Enabled RADV cooperative matrix 2 support");
        }
    }

    if (!skipInstanceHooks)
        VulkanSpoofing::hkvkCreateInstance(&localCreateInfo, pAllocator, pInstance);

    // FFX and Streamline use Vulkan 1.2 core functions like vkWaitSemaphores. Wine only provides those to 1.2 apps,
    // older ones crash calling them. Streamline's own vkCreateInstance raises the version to 1.3
    VkApplicationInfo appInfo { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    const auto fgOutput = State::Instance().activeFgOutput;

    if ((fgOutput == FGOutput::FSRFG || fgOutput == FGOutput::DLSSG) && !skipInstanceHooks && !dxgiBacked)
    {
        if (localCreateInfo.pApplicationInfo != nullptr)
            appInfo = *localCreateInfo.pApplicationInfo;

        const uint32_t fgApiVersion = fgOutput == FGOutput::DLSSG ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;

        if (appInfo.apiVersion < fgApiVersion)
        {
            LOG_INFO("Raising the API version from {}.{} to 1.{} for FG", VK_API_VERSION_MAJOR(appInfo.apiVersion),
                     VK_API_VERSION_MINOR(appInfo.apiVersion), VK_API_VERSION_MINOR(fgApiVersion));

            appInfo.apiVersion = fgApiVersion;
            localCreateInfo.pApplicationInfo = &appInfo;
        }
    }

    // What custom providers need. The device is limited to the version of its instance
    const VkInstanceCreateInfo createInfoWithoutCustoms = localCreateInfo;
    VkApplicationInfo customAppInfo { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    std::vector<std::string> customExtensions;
    std::vector<const char*> customExtensionNames;
    bool customsAdded = false;

    if (!skipInstanceHooks && !StreamlineProxy::IsInitializing() && !dxgiBacked)
    {
        if (const auto customs = CustomVulkan::Providers(API::Vulkan); !customs.empty())
            customsAdded =
                AddCustomRequirements(customs, localCreateInfo, customAppInfo, customExtensions, customExtensionNames);
    }

    VkResult result;
    {
        ScopedSkipSpoofingThread skipSpoofingThread {};
        const bool previousCreatingInstance = State::Instance().creatingVulkanInstance;
        State::Instance().creatingVulkanInstance = true;
        result = o_vkCreateInstance(&localCreateInfo, pAllocator, pInstance);

        if (result != VK_SUCCESS && customsAdded)
        {
            LOG_WARN("vkCreateInstance failed with what custom providers need: {}, retrying without it", (int) result);

            localCreateInfo = createInfoWithoutCustoms;
            result = o_vkCreateInstance(&localCreateInfo, pAllocator, pInstance);
        }

        State::Instance().creatingVulkanInstance = previousCreatingInstance;
    }

    // OptiScaler's own Streamline only makes short lived ones
    if (result == VK_SUCCESS && !StreamlineProxy::IsInitializing())
    {
        {
            std::scoped_lock lock(_vkApiVersionMutex);
            _instanceApiVersions[*pInstance] = requestedApiVersion;

            auto& created = _createdInstances[*pInstance];
            created.apiVersion =
                localCreateInfo.pApplicationInfo != nullptr && localCreateInfo.pApplicationInfo->apiVersion != 0
                    ? localCreateInfo.pApplicationInfo->apiVersion
                    : VK_API_VERSION_1_0;
            created.extensions.assign(localCreateInfo.ppEnabledExtensionNames,
                                      localCreateInfo.ppEnabledExtensionNames + localCreateInfo.enabledExtensionCount);
        }

        if (!skipInstanceHooks && !dxgiBacked)
        {
            State::Instance().VulkanInstance = *pInstance;
            LOG_DEBUG("State::Instance().VulkanInstance captured: {0:X}", (UINT64) State::Instance().VulkanInstance);
        }

#ifdef VULKAN_DEBUG_LAYER
        auto address = vkGetInstanceProcAddr(State::Instance().VulkanInstance, "vkCreateDebugUtilsMessengerEXT");
        auto vkCreateDebugUtilsMessengerEXT = (PFN_vkCreateDebugUtilsMessengerEXT) address;
        VkDebugUtilsMessengerEXT debugMessenger;
        vkCreateDebugUtilsMessengerEXT(State::Instance().VulkanInstance, &VulkanSpoofing::debugCreateInfo, nullptr,
                                       &debugMessenger);
#endif
    }

    LOG_FUNC_RESULT(result);

    return result;
}

VALIDATE_HOOK(hkvkDestroyInstance, PFN_vkDestroyInstance)
static void hkvkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator)
{
    UntrackInstance(instance);

    if (instance != VK_NULL_HANDLE && State::Instance().VulkanInstance == instance)
    {
        LOG_DEBUG("Clearing destroyed State::Instance().VulkanInstance: {0:X}", (UINT64) instance);
        State::Instance().VulkanInstance = VK_NULL_HANDLE;
    }
    if (instance != VK_NULL_HANDLE && _instance == instance)
        _instance = VK_NULL_HANDLE;

    o_vkDestroyInstance(instance, pAllocator);
}

VALIDATE_HOOK(hkvkDestroyDevice, PFN_vkDestroyDevice)
static void hkvkDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator)
{
    LOG_FUNC();

    // Objects created on the device have to go before it
    if (device != VK_NULL_HANDLE)
    {
        MenuOverlayVk::ReleaseDevice(device);
        ExactSwapchain_Vk::ReleaseDevice(device);

        if (auto fg = State::Instance().currentVkFG; fg != nullptr && fg->Device() == device)
            fg->OnDeviceDestroyed();

        {
            std::scoped_lock lock(_hookedDevicesMutex);
            _hookedDevices.erase((uint64_t) device);
        }
        // Its swapchains are already destroyed, the low latency output must not use one
        if (device == _lowLatency2Device)
            VulkanHooks::ForgetLowLatencySwapchain(VulkanHooks::LowLatencySwapchain());

        if (device == _fifoLatestReadyDevice)
            _fifoLatestReadyDevice = VK_NULL_HANDLE;

        if (device == _device)
            _device = VK_NULL_HANDLE;

        ReflexHooks::deviceDestroyed(device);
        InputCommon::vk_device_destroyed(device);

        // After the low latency output released its objects on the device
        {
            std::scoped_lock lock(_gameDevicesMutex);
            _gameDevices.erase(device);
        }

        CustomVulkan::DeviceDestroyed(device);

        NVNGXVkDeviceDestroyed(device);
        FfxApiVkDeviceDestroyed(device);
        FSR2VkDeviceDestroyed(device);
        XeSSVkDeviceDestroyed(device);

        // After everything that can still enqueue its objects, they would be destroyed on a later device with the same
        // address
        DeferredRelease::ReleaseOwner((uint64_t) device);

        {
            std::scoped_lock lock(_dxgiMutex);
            _dxgiDevices.erase(device);
        }

        std::scoped_lock lock(_passThroughSwapchainsMutex);
        std::erase_if(_passThroughSwapchains, [device](const auto& entry) { return entry.first == device; });
    }

    o_vkDestroyDevice(device, pAllocator);
}

VALIDATE_HOOK(hkvkCreateDevice, PFN_vkCreateDevice)
static VkResult hkvkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                                 const VkAllocationCallbacks* pAllocator, VkDevice* pDevice)
{
    LOG_FUNC();

    VkDeviceCreateInfo localCreateInfo {};
    memcpy(&localCreateInfo, pCreateInfo, sizeof(VkDeviceCreateInfo));

    VkInstance physicalDeviceInstance = VK_NULL_HANDLE;
    const uint32_t requestedApiVersion = GetPhysicalDeviceApiVersion(physicalDevice, &physicalDeviceInstance);

    PFN_vkGetPhysicalDeviceFeatures2 getPhysicalDeviceFeatures2 = o_vkGetPhysicalDeviceFeatures2;

    if (requestedApiVersion < VK_API_VERSION_1_1)
    {
        getPhysicalDeviceFeatures2 = nullptr;

        if (physicalDeviceInstance != VK_NULL_HANDLE && o_vkGetInstanceProcAddr != nullptr)
        {
            getPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                o_vkGetInstanceProcAddr(physicalDeviceInstance, "vkGetPhysicalDeviceFeatures2KHR"));
        }
    }

    const bool hasSwapchain = HasExtension(&localCreateInfo, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    const bool dxgiBacked = IsDxgiBackedCaller(_ReturnAddress());
    // Devices without VK_KHR_swapchain can't present (e.g. compute/probe devices from plugins or D3D12 backends)
    const bool swapchainGameDevice =
        !State::Instance().vulkanSkipHooks && !State::Instance().creatingD3DDevice && hasSwapchain && !dxgiBacked;

    // The game's own device, FG and LatencyFleX 2 need its timeline semaphores. Spoofing adds VK_KHR_timeline_semaphore
    // for the feature struct below Vulkan 1.2.
    const bool gameDevice = swapchainGameDevice && getPhysicalDeviceFeatures2 != nullptr;
    // Custom D3D12 providers can run on it through vkd3d-proton's interop
    const bool vkd3dDevice =
        !State::Instance().vulkanSkipHooks && getPhysicalDeviceFeatures2 != nullptr && IsVkd3dCaller(_ReturnAddress());

    // Check support for AntiLag before spoof
    if (gameDevice)
    {
        VkPhysicalDeviceFeatures2 features2 = {};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

        VkPhysicalDeviceAntiLagFeaturesAMD antiLagFeatures = {};
        antiLagFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;

        features2.pNext = &antiLagFeatures;

        getPhysicalDeviceFeatures2(physicalDevice, &features2);
        State::Instance().vkAntiLagSupported = antiLagFeatures.antiLag != 0;
    }

    IFGFeature_Vk* fg = nullptr;
    VulkanDeviceFeatureState fgFeatures(&localCreateInfo, getPhysicalDeviceFeatures2);

    const bool timelineSemaphoresSupported = gameDevice && fgFeatures.EnableTimelineSemaphores(physicalDevice);

    // Before spoofing, which drops the extensions it only pretends to have
    if (gameDevice && (fg = CreateFGFeature()) != nullptr)
    {
        if (timelineSemaphoresSupported)
        {
            fg->PrepareDevice(physicalDevice, localCreateInfo);
        }
        else
        {
            LOG_WARN("Timeline semaphores aren't supported, can't use FG with this device");
            fg = nullptr;
        }
    }

    VkResult result;
    bool timelineSemaphoresEnabled = false;
    bool antiLagFeatureEnabled = false;
    std::vector<const char*> lfx2Extensions;
    {
        VulkanDeviceFeatureState deviceFeatures(&localCreateInfo, getPhysicalDeviceFeatures2);
        VulkanDeviceFeatureState* featureState = nullptr;
        if (gameDevice)
            featureState = &deviceFeatures;

        if (!State::Instance().vulkanSkipHooks || State::Instance().creatingD3DDevice)
        {
            VulkanSpoofing::hkvkCreateDevice(physicalDevice, &localCreateInfo, pAllocator, pDevice, featureState,
                                             requestedApiVersion);
        }

        timelineSemaphoresEnabled = TimelineSemaphoresEnabled(&localCreateInfo);

        // Checked before deviceFeatures restores the values it modified
        for (auto* next = static_cast<const VkBaseInStructure*>(localCreateInfo.pNext); next != nullptr;
             next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD)
            {
                antiLagFeatureEnabled =
                    reinterpret_cast<const VkPhysicalDeviceAntiLagFeaturesAMD*>(next)->antiLag == VK_TRUE;
                break;
            }
        }

        const uint32_t extensionCount = localCreateInfo.enabledExtensionCount;
        const auto extensionNames = localCreateInfo.ppEnabledExtensionNames;
        const bool lfx2Added = gameDevice && timelineSemaphoresEnabled &&
                               AddCalibratedTimestamps(physicalDevice, localCreateInfo, lfx2Extensions);

        // First with what every custom provider needs, then only the selected ones, then without
        const auto customs = gameDevice    ? CustomVulkan::Providers(API::Vulkan)
                             : vkd3dDevice ? CustomVulkan::Providers(API::DX12)
                                           : std::vector<CustomVulkan::Provider> {};
        const auto createdInstance = GetCreatedInstance(physicalDeviceInstance);
        bool created = false;

        // customInfo is null when the device was created without it
        const auto trackDevice = [&](const VkDeviceCreateInfo& createInfo,
                                     const std::shared_ptr<const CustomVulkan::DeviceCreateInfo>& customInfo)
        {
            auto sets = customInfo != nullptr ? customInfo->Sets() : std::vector<CustomVulkan::SetState> {};

            // Those that were left out can still find what they need on the device
            for (const auto& custom : customs)
            {
                if (std::ranges::any_of(sets, [&custom](const auto& set) { return set.owner == custom.owner; }))
                    continue;

                const CustomVulkan::DeviceCreateInfo check(physicalDevice, createInfo, createdInstance,
                                                           getPhysicalDeviceFeatures2, { custom });
                sets.append_range(check.RefusedSets());
            }

            if (vkd3dDevice)
            {
                CustomVulkan::InteropDeviceCreated(*pDevice, std::move(sets), customInfo);
                return;
            }

            TrackGameDevice(physicalDeviceInstance, physicalDevice, *pDevice, &createInfo);
            CustomVulkan::DeviceCreated(*pDevice, std::move(sets));
        };

        for (const bool onlySelected : { false, true })
        {
            auto wanted = customs;

            if (onlySelected)
                std::erase_if(wanted, [](const auto& custom) { return !custom.selected; });

            if (wanted.empty() || (onlySelected && wanted.size() == customs.size()))
                break;

            const auto customInfo = std::make_shared<const CustomVulkan::DeviceCreateInfo>(
                physicalDevice, localCreateInfo, createdInstance, getPhysicalDeviceFeatures2, wanted);

            if (!customInfo->Changes())
                break;

            result = o_vkCreateDevice(physicalDevice, &customInfo->Info(), pAllocator, pDevice);

            if (result == VK_SUCCESS)
            {
                trackDevice(customInfo->Info(), customInfo);
                created = true;
                break;
            }

            LOG_WARN("vkCreateDevice failed with what {} custom providers need: {}, retrying with less", wanted.size(),
                     (int) result);
        }

        if (!created)
            result = o_vkCreateDevice(physicalDevice, &localCreateInfo, pAllocator, pDevice);

        if (result != VK_SUCCESS && lfx2Added)
        {
            LOG_WARN("vkCreateDevice failed with the calibrated timestamps extension: {}, retrying without it",
                     (int) result);

            localCreateInfo.enabledExtensionCount = extensionCount;
            localCreateInfo.ppEnabledExtensionNames = extensionNames;
            result = o_vkCreateDevice(physicalDevice, &localCreateInfo, pAllocator, pDevice);
        }

        if (result == VK_SUCCESS && (gameDevice || vkd3dDevice) && !created)
            trackDevice(localCreateInfo, nullptr);
    }

    if (result == VK_SUCCESS && !State::Instance().creatingD3DDevice && !State::Instance().vulkanSkipHooks &&
        hasSwapchain &&
        std::ranges::any_of(std::span(localCreateInfo.ppEnabledExtensionNames, localCreateInfo.enabledExtensionCount),
                            [](const char* ext)
                            {
                                return std::strcmp(ext, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME) == 0 ||
                                       std::strcmp(ext, VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME) == 0;
                            }))
    {
        _fifoLatestReadyDevice = *pDevice;
    }

    if (result == VK_SUCCESS)
    {
        std::scoped_lock lock(_hookedDevicesMutex);
        DeferredRelease::DropOwnersExcept(_hookedDevices);
        _hookedDevices.insert((uint64_t) *pDevice);
    }

    // The FG output should use the instance that owns the device from here on
    if (result == VK_SUCCESS && swapchainGameDevice && physicalDeviceInstance != VK_NULL_HANDLE &&
        State::Instance().VulkanInstance != physicalDeviceInstance)
    {
        LOG_DEBUG("State::Instance().VulkanInstance {0:X} -> {1:X} (device owner)",
                  (UINT64) State::Instance().VulkanInstance, (UINT64) physicalDeviceInstance);
        State::Instance().VulkanInstance = physicalDeviceInstance;
    }

    if (result == VK_SUCCESS && fg != nullptr)
    {
        fg->OnDeviceCreated(*pDevice);
        HookDevice(*pDevice);
        Hudfix_Vk::HookDevice(*pDevice);
    }

    if (result == VK_SUCCESS && Config::Instance()->OverlayMenu.value_or_default())
    {
        if (!State::Instance().vulkanSkipHooks && (hasSwapchain || dxgiBacked))
        {
            // Disabled to prevent unnecessary object release
            // MenuOverlayVk::DestroyVulkanObjects(false);

            HookDevice(*pDevice);

            if (swapchainGameDevice)
            {
                _PD = physicalDevice;
                LOG_DEBUG("_PD captured: {0:X}", (UINT64) _PD);
                _device = *pDevice;
                LOG_DEBUG("_device captured: {0:X}", (UINT64) _device);
                MenuOverlayVk::DeviceCreated(_device, &localCreateInfo);
            }
        }

        if (swapchainGameDevice)
        {
            ScopedSkipSpoofingThread skipSpoofingThread {};

            VkPhysicalDeviceIDProperties idProps {};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

            VkPhysicalDeviceProperties2 props2 {};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idProps;

            vkGetPhysicalDeviceProperties2(physicalDevice, &props2);

            if (idProps.deviceLUIDValid == VK_TRUE)
            {
                auto primaryGpu = IdentifyGpu::getPrimaryGpu();
                auto luid = (PLUID) idProps.deviceLUID;
                if (!IsEqualLUID(*luid, primaryGpu.luid))
                    LOG_WARN("VkDevice created with non-primary GPU");
            }
        }
    }

    if (gameDevice && State::Instance().vkAntiLagSupported)
    {
        if (result == VK_SUCCESS && o_vkGetDeviceProcAddr && antiLagFeatureEnabled)
        {
            VulkanHooks::o_vkAntiLagUpdateAMD =
                (PFN_vkAntiLagUpdateAMD) o_vkGetDeviceProcAddr(*pDevice, "vkAntiLagUpdateAMD");
        }
        else
        {
            State::Instance().vkAntiLagSupported = false;
            LOG_WARN("Vulkan AntiLag can't be enabled");
        }
    }

    // The previous device's, the AntiLag output would call it with this one
    if (result == VK_SUCCESS && gameDevice && !antiLagFeatureEnabled)
        VulkanHooks::o_vkAntiLagUpdateAMD = nullptr;

    // The driver's VK_NV_low_latency2, only there when the device has it enabled
    if (result == VK_SUCCESS && o_vkGetDeviceProcAddr && gameDevice && timelineSemaphoresEnabled)
    {
        auto getProc = [&](const char* name) { return o_vkGetDeviceProcAddr(*pDevice, name); };

        if (auto setSleepMode = (PFN_vkSetLatencySleepModeNV) getProc("vkSetLatencySleepModeNV"))
        {
            VulkanHooks::o_vkSetLatencySleepModeNV = setSleepMode;
            VulkanHooks::o_vkLatencySleepNV = (PFN_vkLatencySleepNV) getProc("vkLatencySleepNV");
            VulkanHooks::o_vkSetLatencyMarkerNV = (PFN_vkSetLatencyMarkerNV) getProc("vkSetLatencyMarkerNV");
            VulkanHooks::o_vkGetLatencyTimingsNV = (PFN_vkGetLatencyTimingsNV) getProc("vkGetLatencyTimingsNV");
            VulkanHooks::o_vkQueueNotifyOutOfBandNV =
                (PFN_vkQueueNotifyOutOfBandNV) getProc("vkQueueNotifyOutOfBandNV");

            _lowLatency2Device = *pDevice;
            LOG_INFO("VK_NV_low_latency2 enabled");
        }
    }

#ifdef USE_QUEUE_SUBMIT_2_KHR
    if (result == VK_SUCCESS)
        hkvkGetDeviceProcAddr(*pDevice, "vkQueueSubmit2KHR");
#endif

    if (result == VK_SUCCESS && dxgiBacked)
    {
        LOG_INFO("dxvk/vkd3d-proton device: {:X}", (size_t) *pDevice);
        State::Instance().dxgiOnVulkan = true;

        std::scoped_lock lock(_dxgiMutex);
        _dxgiDevices[*pDevice] = physicalDevice;
    }

    LOG_FUNC_RESULT(result);

    return result;
}

VALIDATE_HOOK(hkvkQueuePresentKHR, PFN_vkQueuePresentKHR)
static VkResult hkvkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    auto fg = State::Instance().currentVkFG;

    // FFX presents the real swapchain from its own queue
    if (FromFGOutput(_ReturnAddress()) || (fg != nullptr && fg->OwnsQueue(queue)))
        return FGOutputQueuePresent(queue, pPresentInfo);

    // Overlays' presents aren't frames of the game
    if (IsPassThroughPresent(pPresentInfo))
    {
        ScopedVulkanCreatingSC scopedVulkanCreatingSC {};
        return o_QueuePresentKHR(queue, pPresentInfo);
    }

    LOG_FUNC();

    _recreateResult = VK_SUCCESS;

    // Upscaler GPU time computation
    UpscalerInstances::ReadGpuTimesVk();

    // dxvk/vkd3d-proton presents are handled by the DXGI swapchain
    const bool dxgiBacked = IsDxgiBackedCaller(_ReturnAddress());

    if (!dxgiBacked)
    {
        State::Instance().swapchainApi = Vulkan;

        // Tick features to let them know if they're frozen
        auto currentFg = State::Instance().CurrentFG();
        UpscalerInstances::TickFrozenCheck(currentFg != nullptr ? currentFg->GetInterpolatedFrameCount() : 1);
    }

    // Ends the hudless search before the menu renders to the swapchain
    if (!dxgiBacked)
        Hudfix_Vk::PresentStart();

    VkPresentInfoKHR localPresentInfo {};
    memcpy(&localPresentInfo, pPresentInfo, sizeof(VkPresentInfoKHR));

    // render menu if needed
    if (!dxgiBacked)
    {
        const auto menuResult = MenuOverlayVk::QueuePresent(queue, &localPresentInfo);
        if (menuResult != VK_SUCCESS)
        {
            if (pPresentInfo->pResults != nullptr)
                std::fill_n(pPresentInfo->pResults, pPresentInfo->swapchainCount, menuResult);
            if (menuResult != VK_ERROR_DEVICE_LOST)
                LOG_ERROR("Menu overlay did not submit: {}", (int32_t) menuResult);
            return menuResult;
        }
    }

    // After the menu, which renders to the image the game has. The FG output gets the swapchain's.
    if (!dxgiBacked)
    {
        if (auto copyResult = ExactSwapchain_Vk::Present(queue, localPresentInfo); copyResult != VK_SUCCESS)
            return copyResult;
    }

    ReflexHooks::update(false, true);

    // dxvk/vkd3d-proton's go through the DXGI swapchain
    if (!dxgiBacked)
        InputCommon::update();

    const bool fgPresent = !dxgiBacked && fg != nullptr && localPresentInfo.swapchainCount == 1 &&
                           fg->OwnsSwapchain(localPresentInfo.pSwapchains[0]);

    const bool fgActive = fgPresent && fg->IsActive() && !fg->IsPaused();
    MenuCommon::FGOutputPresents(fgActive);

    // The game's present, also with FG. The FG output's own ones and dxvk/vkd3d-proton's don't count, those go through
    // the DXGI swapchain.
    const auto latencySource = fgActive ? OptiLL::PresentSource::FG : OptiLL::PresentSource::Local;
    std::optional<OptiLL::PresentScope> latencyGamePresent;

    if (!dxgiBacked)
    {
        OptiLL::SetFGActive(fgActive);
        latencyGamePresent.emplace(0, latencySource);
    }

    if (fgPresent)
    {
        auto& state = State::Instance();
        state.fgLastFrame++;

        // Nvngx input frames are counted at the game's DLSSG evaluate
        if (state.activeFgInput != FGInput::NvngxFG)
            state.gameFrameRate.Present(Util::MillisecondsNow());

        static double lastPresentTime = 0.0;
        auto now = Util::MillisecondsNow();
        state.lastFGFrameTime = lastPresentTime > 0.0 ? now - lastPresentTime : 0.0;
        lastPresentTime = now;

        if (fg->IsActive() && !fg->IsPaused())
            fg->Present();
    }

    // dxvk/vkd3d-proton pick the present mode per present (VK_KHR/EXT_swapchain_maintenance1), a swapchain with a
    // forced mode only has that one
    ChainCopy presentChain {};
    std::array<VkPresentModeKHR, 8> presentModes {};
    bool dxgiRecreate = false;

    if (dxgiBacked)
    {
        std::array<VkPresentModeKHR, presentModes.size()> forcedModes {};
        forcedModes.fill(VK_PRESENT_MODE_MAX_ENUM_KHR);
        const auto modeOverride = DxgiPresentModeOverride();
        bool anyForced = false;

        {
            std::scoped_lock lock(_dxgiMutex);

            for (uint32_t i = 0; i < localPresentInfo.swapchainCount; i++)
            {
                const auto it = _dxgiSwapchains.find(localPresentInfo.pSwapchains[i]);
                if (it == _dxgiSwapchains.end())
                    continue;

                dxgiRecreate |= it->second.modeOverride != modeOverride;

                if (i < forcedModes.size())
                {
                    forcedModes[i] = it->second.forcedMode;
                    anyForced |= forcedModes[i] != VK_PRESENT_MODE_MAX_ENUM_KHR;
                }
            }
        }

        if (anyForced && ChainHas(localPresentInfo.pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR))
        {
            auto modeInfo = presentChain.CopyUpTo<VkSwapchainPresentModeInfoKHR>(
                localPresentInfo.pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR);

            if (modeInfo != nullptr && modeInfo->pPresentModes != nullptr &&
                modeInfo->swapchainCount <= presentModes.size())
            {
                for (uint32_t i = 0; i < modeInfo->swapchainCount; i++)
                {
                    presentModes[i] =
                        forcedModes[i] != VK_PRESENT_MODE_MAX_ENUM_KHR ? forcedModes[i] : modeInfo->pPresentModes[i];
                }

                modeInfo->pPresentModes = presentModes.data();
                localPresentInfo.pNext = presentChain.Head();
            }
            else
            {
                static bool warned = false;

                if (!warned)
                    LOG_WARN("Can't change the per present mode of a swapchain with a forced present mode");

                warned = true;
            }
        }
    }

    // Its present marker comes before LatencyFleX 2 ends the frame
    std::optional<OptiLL::SwapchainPresentScope> latencyPresent;

    if (!dxgiBacked)
        latencyPresent.emplace(latencySource, true);

    // The frame's GPU work ends here, before the FG output's. dxvk/vkd3d-proton's frames are LatencyFleX 2's D3D ones.
    if (!dxgiBacked)
        Lfx2Device::vk_game_present(queue);

    // original call
    ScopedVulkanCreatingSC scopedVulkanCreatingSC {};
    VkResult result;

    if (fgPresent)
    {
        // The FG output's presents are counted in FGOutputQueuePresent
        ScopedFGCall fgCall {};
        result = fg->QueuePresent(queue, &localPresentInfo);
    }
    else
    {
        if (!dxgiBacked)
            Lfx2Device::vk_driver_present();

        result = o_QueuePresentKHR(queue, &localPresentInfo);
    }

    latencyPresent.reset();

    // dxvk/vkd3d-proton's are counted by the DXGI swapchain
    if (!dxgiBacked)
        DeferredRelease::Process();

    // The limit counts presented frames, the FG output presents its generated frames from the game's present.
    // With a DXGI FG output its present limits, here every generated frame would be delayed.
    // A failed present has nothing to limit.
    if (result >= VK_SUCCESS && !(dxgiBacked && State::Instance().activeFgOutput != FGOutput::NoFG) &&
        !State::Instance().reflexLimitsFps && !InputCommon::can_limit_fps())
        FrameLimit::sleep(fgPresent && fg->IsActive() && !fg->IsPaused());

    // A changed present mode override needs a new swapchain. Out of date from acquire crashes Enshrouded,
    // suboptimal after the present doesn't. Path of Exile 2 ignores suboptimal, out of date from the present makes it
    // recreate the swapchain. Streamline loses both, StreamlineHooks passes them on.
    if (State::Instance().vkPresentModeChanged && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) &&
        !dxgiBacked &&
        std::find(localPresentInfo.pSwapchains, localPresentInfo.pSwapchains + localPresentInfo.swapchainCount,
                  _gameSwapchain) != localPresentInfo.pSwapchains + localPresentInfo.swapchainCount)
    {
        if (++_recreateRequests % SuboptimalRequests == 0)
        {
            LOG_INFO("The game ignores suboptimal presents, returning out of date to get its swapchain recreated");
            result = VK_ERROR_OUT_OF_DATE_KHR;
        }
        else
        {
            LOG_TRACE("Present mode override changed, asking the game to recreate its swapchain");
            result = VK_SUBOPTIMAL_KHR;
        }

        _recreateResult = result;
    }
    else if (fgPresent && NeedsSuboptimalRecreate(result))
    {
        LOG_INFO("The FG swapchain stays suboptimal, returning out of date to get it recreated, request {}",
                 _suboptimalRecreates);
        result = VK_ERROR_OUT_OF_DATE_KHR;
        _recreateResult = result;
    }

    // Same for dxvk/vkd3d-proton, they recreate their swapchain on suboptimal
    if (dxgiRecreate && result == VK_SUCCESS)
    {
        LOG_TRACE("Present mode override changed, asking dxvk/vkd3d-proton to recreate their swapchain");
        result = VK_SUBOPTIMAL_KHR;
    }

    LOG_FUNC_RESULT(result);
    return result;
}

VALIDATE_HOOK(hkvkCreateSwapchainKHR, PFN_vkCreateSwapchainKHR)
static VkResult hkvkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                       const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    ScopedVulkanCreatingSC scopedVulkanCreatingSC {};

    if (FromFGOutput(_ReturnAddress()))
        return o_CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);

    LOG_FUNC();

    // Overlays and probes use tiny swapchains, they get no menu, FG or tracking like on DXGI
    // A recreate keeps its chain, oldSwapchain can be an FG handle
    if (pCreateInfo != nullptr &&
        (pCreateInfo->oldSwapchain == VK_NULL_HANDLE || IsPassThroughSwapchain(device, pCreateInfo->oldSwapchain)) &&
        Util::IsOverlaySwapchain(VulkanHooks::SurfaceWindow(pCreateInfo->surface), pCreateInfo->imageExtent.width,
                                 pCreateInfo->imageExtent.height))
    {
        LOG_WARN("Overlay swapchain {}x{}", pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height);

        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        auto result = o_CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);

        if (result == VK_SUCCESS)
        {
            std::scoped_lock lock(_passThroughSwapchainsMutex);
            _passThroughSwapchains.emplace_back(device, *pSwapchain);
        }

        return result;
    }

    // dxvk/vkd3d-proton swapchains get the menu on the DXGI swapchain
    const bool dxgiBacked = IsDxgiBackedCaller(_ReturnAddress());

    const bool gameSwapchain = pCreateInfo != nullptr && !State::Instance().vulkanSkipHooks && !dxgiBacked;
    const bool exactImageCount = gameSwapchain && (State::Instance().gameQuirks & GameQuirk::ExactSwapchainImageCount);

    VkSwapchainCreateInfoKHR localCreateInfo {};

    if (gameSwapchain && _PD != VK_NULL_HANDLE)
    {
        VkImageUsageFlags usage = 0;

        // Menu blur copies the swapchain image
        if (Config::Instance()->OverlayMenu.value_or_default())
            usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        // Menu is drawn on a UNORM copy of sRGB images and copied back
        if (Config::Instance()->OverlayMenu.value_or_default() &&
            IFGFeature_Vk::WithoutSrgb(pCreateInfo->imageFormat) != pCreateInfo->imageFormat)
        {
            usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        }

        // ExactSwapchain_Vk copies to the swapchain's images when there are too many of them
        if (exactImageCount)
            usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;

        usage &= ~pCreateInfo->imageUsage;

        VkSurfaceCapabilitiesKHR surfaceCaps {};
        if (usage != 0 &&
            vkGetPhysicalDeviceSurfaceCapabilitiesKHR(_PD, pCreateInfo->surface, &surfaceCaps) == VK_SUCCESS &&
            (usage & surfaceCaps.supportedUsageFlags) != 0)
        {
            localCreateInfo = *pCreateInfo;
            localCreateInfo.imageUsage |= usage & surfaceCaps.supportedUsageFlags;
            pCreateInfo = &localCreateInfo;
        }
    }

    // Present mode override, the FG outputs create their swapchains from this create info too. dxvk/vkd3d-proton's
    // swapchains (D3D games) get it while V-Sync goes through Vulkan.
    VkPhysicalDevice modePD = _PD;
    std::optional<int> modeOverride;
    VkPresentModeKHR dxgiForcedMode = VK_PRESENT_MODE_MAX_ENUM_KHR;
    ChainCopy createChain {};
    VkPresentModeKHR modeListEntry = VK_PRESENT_MODE_FIFO_KHR;

    if (dxgiBacked)
    {
        modeOverride = DxgiPresentModeOverride();

        std::scoped_lock lock(_dxgiMutex);
        const auto it = _dxgiDevices.find(device);
        modePD = it != _dxgiDevices.end() ? it->second : VK_NULL_HANDLE;
    }
    else if (Config::Instance()->VulkanPresentMode.has_value())
    {
        modeOverride = Config::Instance()->VulkanPresentMode.value();
    }

    if (pCreateInfo != nullptr && !State::Instance().vulkanSkipHooks && modePD != VK_NULL_HANDLE)
    {
        auto& state = State::Instance();
        state.vkGamePresentMode = pCreateInfo->presentMode;

        uint32_t count = 0;
        std::vector<VkPresentModeKHR> supported;

        if (vkGetPhysicalDeviceSurfacePresentModesKHR(modePD, pCreateInfo->surface, &count, nullptr) == VK_SUCCESS)
        {
            supported.resize(count);
            vkGetPhysicalDeviceSurfacePresentModesKHR(modePD, pCreateInfo->surface, &count, supported.data());
            supported.resize(count);
        }

        uint32_t mask = 0;
        for (uint32_t i = 0; i < std::size(VulkanHooks::PresentModes); i++)
        {
            const auto mode = VulkanHooks::PresentModes[i].mode;

            if (std::ranges::find(supported, mode) != supported.end() &&
                (mode != VK_PRESENT_MODE_FIFO_LATEST_READY_KHR || device == _fifoLatestReadyDevice))
            {
                mask |= 1u << i;
            }
        }

        state.vkPresentModeMask = mask;

        // ponytail: Vulkan games with VK_KHR/EXT_swapchain_maintenance1's present mode list keep their mode, the
        // override would have to rewrite the list and the per present mode as it does for dxvk/vkd3d-proton
        const bool modeList = ChainHas(pCreateInfo->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR);

        if (modeOverride.has_value() && (!modeList || dxgiBacked))
        {
            const auto entry = std::ranges::find(VulkanHooks::PresentModes, (VkPresentModeKHR) modeOverride.value(),
                                                 &VulkanHooks::PresentModeEntry::mode);
            const auto index = entry - std::begin(VulkanHooks::PresentModes);

            // dxvk/vkd3d-proton's present mode list becomes the forced mode only
            VkSwapchainPresentModesCreateInfoKHR* list = nullptr;
            if (modeList && entry != std::end(VulkanHooks::PresentModes))
            {
                list = createChain.CopyUpTo<VkSwapchainPresentModesCreateInfoKHR>(
                    pCreateInfo->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR);
            }

            if (entry == std::end(VulkanHooks::PresentModes) || (mask & (1u << index)) == 0)
            {
                LOG_WARN("Present mode override {} isn't supported, keeping the game's", modeOverride.value());
            }
            else if (modeList && list == nullptr)
            {
                LOG_WARN("Can't change the present mode list, keeping the game's present mode");
            }
            else
            {
                LOG_INFO("Present mode {} -> {}", VulkanHooks::PresentModeName(pCreateInfo->presentMode), entry->name);

                if (pCreateInfo != &localCreateInfo)
                {
                    localCreateInfo = *pCreateInfo;
                    pCreateInfo = &localCreateInfo;
                }

                localCreateInfo.presentMode = entry->mode;

                if (list != nullptr)
                {
                    modeListEntry = entry->mode;
                    list->presentModeCount = 1;
                    list->pPresentModes = &modeListEntry;
                    localCreateInfo.pNext = createChain.Head();
                }

                if (dxgiBacked)
                    dxgiForcedMode = entry->mode;
            }
        }
        else if (modeList && modeOverride.has_value())
        {
            LOG_WARN("Game uses a present mode list, keeping its present mode");
        }
    }

    // The Reflex output needs the swapchain's low latency mode, games with VK_NV_low_latency2 enable it themselves
    VkSwapchainLatencyCreateInfoNV latencyCreateInfo {};
    bool lowLatencySwapchain = false;

    if (pCreateInfo != nullptr && device == _lowLatency2Device && !State::Instance().vulkanSkipHooks && !dxgiBacked)
    {
        auto next = (const VkBaseInStructure*) pCreateInfo->pNext;

        while (next != nullptr && next->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV)
            next = next->pNext;

        if (next != nullptr)
        {
            lowLatencySwapchain = ((const VkSwapchainLatencyCreateInfoNV*) next)->latencyModeEnable;
        }
        else
        {
            if (pCreateInfo != &localCreateInfo)
            {
                localCreateInfo = *pCreateInfo;
                pCreateInfo = &localCreateInfo;
            }

            latencyCreateInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
            latencyCreateInfo.pNext = localCreateInfo.pNext;
            latencyCreateInfo.latencyModeEnable = VK_TRUE;
            localCreateInfo.pNext = &latencyCreateInfo;
            lowLatencySwapchain = true;
        }
    }

    VkResult result = VK_SUCCESS;
    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        bool fgSwapchain = false;
        auto fg = State::Instance().currentVkFG;

        if (fg != nullptr && pCreateInfo != nullptr && !dxgiBacked && !State::Instance().vulkanSkipHooks)
        {
            ScopedFGCall fgCall {};
            fgSwapchain = fg->CreateSwapchain(device, pCreateInfo, pAllocator, pSwapchain);
        }

        if (!fgSwapchain)
        {
            // FG destroyed the old swapchain before failing
            if (fg != nullptr && pCreateInfo != nullptr && fg->IsRetiredSwapchain(pCreateInfo->oldSwapchain))
            {
                if (pCreateInfo != &localCreateInfo)
                {
                    localCreateInfo = *pCreateInfo;
                    pCreateInfo = &localCreateInfo;
                }

                localCreateInfo.oldSwapchain = VK_NULL_HANDLE;
            }

            result = o_CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);
        }
    }

    // Before the menu asks for the images
    if (result == VK_SUCCESS && exactImageCount && *pSwapchain != VK_NULL_HANDLE)
        ExactSwapchain_Vk::Created(device, *pCreateInfo, *pSwapchain, GetOutputImages(device, *pSwapchain));

    if (result == VK_SUCCESS && lowLatencySwapchain)
        VulkanHooks::SetLowLatencySwapchain(*pSwapchain);

    if (result == VK_SUCCESS && dxgiBacked && pSwapchain != nullptr && *pSwapchain != VK_NULL_HANDLE)
    {
        std::scoped_lock lock(_dxgiMutex);
        _dxgiSwapchains[*pSwapchain] = { dxgiForcedMode, modeOverride };
    }

    if (result == VK_SUCCESS && device != VK_NULL_HANDLE && pCreateInfo != nullptr && *pSwapchain != VK_NULL_HANDLE &&
        !State::Instance().vulkanSkipHooks && !dxgiBacked)
    {
        State::Instance().screenWidth = static_cast<float>(pCreateInfo->imageExtent.width);
        State::Instance().screenHeight = static_cast<float>(pCreateInfo->imageExtent.height);

        LOG_DEBUG("if (result == VK_SUCCESS && device != VK_NULL_HANDLE && pCreateInfo != nullptr && pSwapchain != "
                  "VK_NULL_HANDLE)");

        _device = device;
        LOG_DEBUG("_device captured: {0:X}", (UINT64) _device);

        _gameSwapchain = *pSwapchain;
        State::Instance().vkPresentModeChanged = false;
        _recreateRequests = 0;
        Lfx2Device::vk_swapchain_changed();

        auto hwnd = VulkanHooks::SurfaceWindow(pCreateInfo->surface);
        MenuOverlayVk::CreateSwapchain(device, _PD, _instance, hwnd != nullptr ? hwnd : _hwnd, pCreateInfo, pAllocator,
                                       pSwapchain);
    }

    LOG_FUNC_RESULT(result);
    return result;
}

VALIDATE_HOOK(hkvkDestroySwapchainKHR, PFN_vkDestroySwapchainKHR)
static void hkvkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    // Forgotten first on every path, the game's swapchain can reuse the handle
    if ((swapchain != VK_NULL_HANDLE && ForgetPassThroughSwapchain(device, swapchain)) ||
        FromFGOutput(_ReturnAddress()))
    {
        o_DestroySwapchainKHR(device, swapchain, pAllocator);
        return;
    }

    if (swapchain != VK_NULL_HANDLE)
    {
        VulkanHooks::ForgetLowLatencySwapchain(swapchain);
        MenuOverlayVk::DestroySwapchain(device, swapchain);
        ExactSwapchain_Vk::Destroyed(device, swapchain);

        std::scoped_lock lock(_dxgiMutex);
        _dxgiSwapchains.erase(swapchain);
    }

    if (auto fg = State::Instance().currentVkFG; fg != nullptr)
    {
        ScopedFGCall fgCall {};

        if (fg->DestroySwapchain(device, swapchain, pAllocator))
            return;
    }

    o_DestroySwapchainKHR(device, swapchain, pAllocator);
}

VALIDATE_HOOK(hkvkGetSwapchainImagesKHR, PFN_vkGetSwapchainImagesKHR)
static VkResult hkvkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                          VkImage* pSwapchainImages)
{
    if (FromFGOutput(_ReturnAddress()))
        return o_GetSwapchainImagesKHR(device, swapchain, pSwapchainImageCount, pSwapchainImages);

    auto exactResult = ExactSwapchain_Vk::GetImages(device, swapchain, pSwapchainImageCount, pSwapchainImages);
    const auto result = exactResult.has_value()
                            ? exactResult.value()
                            : GetOutputImages(device, swapchain, pSwapchainImageCount, pSwapchainImages);

    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && result == VK_SUCCESS && pSwapchainImages != nullptr)
    {
        Hudfix_Vk::AddSwapchainImages(pSwapchainImages, *pSwapchainImageCount);
    }

    return result;
}

VALIDATE_HOOK(hkvkAcquireNextImageKHR, PFN_vkAcquireNextImageKHR)
static VkResult hkvkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                        VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    if (FromFGOutput(_ReturnAddress()))
        return o_AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);

    auto acquire = [&]()
    {
        if (auto fg = State::Instance().currentVkFG; fg != nullptr && fg->OwnsSwapchain(swapchain))
        {
            ScopedFGCall fgCall {};
            return fg->AcquireNextImage(device, swapchain, timeout, semaphore, fence, pImageIndex);
        }

        return o_AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
    };

    if (auto result = ExactSwapchain_Vk::Acquire(device, swapchain, timeout, pImageIndex, acquire))
        return *result;

    return acquire();
}

// RDR2 acquires with this one, the FG output's swapchain only has the plain acquire. The device mask is for device
// groups, the FG output runs on one GPU.
VALIDATE_HOOK(hkvkAcquireNextImage2KHR, PFN_vkAcquireNextImage2KHR)
static VkResult hkvkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo,
                                         uint32_t* pImageIndex)
{
    if (pAcquireInfo == nullptr || FromFGOutput(_ReturnAddress()))
        return o_AcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);

    auto acquire = [&]()
    {
        if (auto fg = State::Instance().currentVkFG; fg != nullptr && fg->OwnsSwapchain(pAcquireInfo->swapchain))
        {
            ScopedFGCall fgCall {};
            return fg->AcquireNextImage(device, pAcquireInfo->swapchain, pAcquireInfo->timeout, pAcquireInfo->semaphore,
                                        pAcquireInfo->fence, pImageIndex);
        }

        return o_AcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);
    };

    if (auto result =
            ExactSwapchain_Vk::Acquire(device, pAcquireInfo->swapchain, pAcquireInfo->timeout, pImageIndex, acquire))
    {
        return *result;
    }

    return acquire();
}

VALIDATE_HOOK(hkvkSetHdrMetadataEXT, PFN_vkSetHdrMetadataEXT)
static void hkvkSetHdrMetadataEXT(VkDevice device, uint32_t swapchainCount, const VkSwapchainKHR* pSwapchains,
                                  const VkHdrMetadataEXT* pMetadata)
{
    if (FromFGOutput(_ReturnAddress()))
    {
        o_SetHdrMetadataEXT(device, swapchainCount, pSwapchains, pMetadata);
        return;
    }

    auto fg = State::Instance().currentVkFG;

    for (uint32_t i = 0; i < swapchainCount; i++)
    {
        if (fg != nullptr && fg->OwnsSwapchain(pSwapchains[i]))
        {
            ScopedFGCall fgCall {};
            fg->SetHdrMetadata(device, pSwapchains[i], &pMetadata[i]);
        }
        else
            o_SetHdrMetadataEXT(device, 1, &pSwapchains[i], &pMetadata[i]);
    }
}

// The FG output's swapchain isn't a driver one and the game's present ids don't reach the real presents,
// the output paces the presents itself
VALIDATE_HOOK(hkvkWaitForPresentKHR, PFN_vkWaitForPresentKHR)
static VkResult hkvkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId, uint64_t timeout)
{
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !FromFGOutput(_ReturnAddress()))
    {
        return VK_SUCCESS;
    }

    return o_WaitForPresentKHR(device, swapchain, presentId, timeout);
}

VALIDATE_HOOK(hkvkWaitForPresent2KHR, PFN_vkWaitForPresent2KHR)
static VkResult hkvkWaitForPresent2KHR(VkDevice device, VkSwapchainKHR swapchain,
                                       const VkPresentWait2InfoKHR* pPresentWait2Info)
{
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !FromFGOutput(_ReturnAddress()))
    {
        return VK_SUCCESS;
    }

    return o_WaitForPresent2KHR(device, swapchain, pPresentWait2Info);
}

VALIDATE_HOOK(hkvkGetInstanceProcAddr, PFN_vkGetInstanceProcAddr)
PFN_vkVoidFunction hkvkGetInstanceProcAddr(VkInstance instance, const char* pName)
{
    auto orgFunc = o_vkGetInstanceProcAddr(instance, pName);

    if (orgFunc == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    auto procName = std::string(pName);

    if (procName == std::string("vkCreateInstance"))
    {
        if (o_vkCreateInstance == nullptr)
            o_vkCreateInstance = (PFN_vkCreateInstance) orgFunc;

        LOG_DEBUG("vkCreateInstance");
        return (PFN_vkVoidFunction) hkvkCreateInstance;
    }
    else if (procName == std::string("vkDestroyInstance"))
    {
        if (o_vkDestroyInstance == nullptr)
            o_vkDestroyInstance = (PFN_vkDestroyInstance) orgFunc;

        return (PFN_vkVoidFunction) hkvkDestroyInstance;
    }
    else if (procName == std::string("vkEnumeratePhysicalDevices"))
    {
        if (o_vkEnumeratePhysicalDevices == nullptr)
            o_vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices) orgFunc;

        return (PFN_vkVoidFunction) hkvkEnumeratePhysicalDevices;
    }
    else if (procName == std::string("vkEnumeratePhysicalDeviceGroups"))
    {
        if (o_vkEnumeratePhysicalDeviceGroups == nullptr)
            o_vkEnumeratePhysicalDeviceGroups = (PFN_vkEnumeratePhysicalDeviceGroups) orgFunc;

        return (PFN_vkVoidFunction) hkvkEnumeratePhysicalDeviceGroups;
    }
    else if (procName == std::string("vkEnumeratePhysicalDeviceGroupsKHR"))
    {
        if (o_vkEnumeratePhysicalDeviceGroupsKHR == nullptr)
            o_vkEnumeratePhysicalDeviceGroupsKHR = (PFN_vkEnumeratePhysicalDeviceGroupsKHR) orgFunc;

        return (PFN_vkVoidFunction) hkvkEnumeratePhysicalDeviceGroupsKHR;
    }
    else if (procName == std::string("vkCreateDevice"))
    {
        if (o_vkCreateDevice == nullptr)
            o_vkCreateDevice = (PFN_vkCreateDevice) orgFunc;

        LOG_DEBUG("vkCreateDevice");
        return (PFN_vkVoidFunction) hkvkCreateDevice;
    }
    else if (procName == std::string("vkDestroyDevice") && o_vkDestroyDevice != nullptr)
    {
        return (PFN_vkVoidFunction) hkvkDestroyDevice;
    }

    if (auto direct = StreamlineSwapchainFunction(pName, _ReturnAddress()))
        return direct;

    if (auto lowLatencyInput = LowLatencyInputHook(pName, orgFunc, _ReturnAddress(), false))
        return lowLatencyInput;

    auto result = VulkanSpoofing::hkvkGetInstanceProcAddr(orgFunc, pName);
    if (result != VK_NULL_HANDLE)
        return result;

    return orgFunc;
}

// FFX's Vulkan dlls get the provider of the driver through it
typedef VkResult(VKAPI_PTR* PFN_vkUpdateFfxApiProviderAMD)(VkDevice device, void* pData, uint32_t dataSizeInBytes);
static PFN_vkUpdateFfxApiProviderAMD o_vkUpdateFfxApiProviderAMD = nullptr;

// Some versions of amdvlk64 answer with the DX12 providers of amdxcffx64, those crash by using FFX's Vulkan device
// context as an ID3D12Device
VALIDATE_HOOK(hkvkUpdateFfxApiProviderAMD, PFN_vkUpdateFfxApiProviderAMD)
VkResult hkvkUpdateFfxApiProviderAMD(VkDevice device, void* pData, uint32_t dataSizeInBytes)
{
    auto result = o_vkUpdateFfxApiProviderAMD(device, pData, dataSizeInBytes);

    if (result != VK_SUCCESS || pData == nullptr)
        return result;

    auto createContext = static_cast<ExternalProviderData*>(pData)->provider.createContext;

    if (createContext != nullptr && Util::WhoIsTheCaller((void*) createContext).starts_with("amdxcffx64"))
    {
        LOG_DEBUG("Not giving the DX12 driver providers to a Vulkan FFX module");
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    return result;
}

VALIDATE_HOOK(hkvkGetDeviceProcAddr, PFN_vkGetDeviceProcAddr)
PFN_vkVoidFunction hkvkGetDeviceProcAddr(VkDevice device, const char* pName)
{
    auto orgFunc = o_vkGetDeviceProcAddr(device, pName);

    if (orgFunc == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    auto procName = std::string(pName);

    if (procName == std::string("vkCreateInstance"))
    {
        if (o_vkCreateInstance == nullptr)
            o_vkCreateInstance = (PFN_vkCreateInstance) orgFunc;

        LOG_DEBUG("vkCreateInstance");
        return (PFN_vkVoidFunction) hkvkCreateInstance;
    }
    else if (procName == std::string("vkCreateDevice"))
    {
        if (o_vkCreateDevice == nullptr)
            o_vkCreateDevice = (PFN_vkCreateDevice) orgFunc;

        LOG_DEBUG("vkCreateDevice");
        return (PFN_vkVoidFunction) hkvkCreateDevice;
    }
    else if (procName == std::string("vkDestroyDevice") && o_vkDestroyDevice != nullptr)
    {
        return (PFN_vkVoidFunction) hkvkDestroyDevice;
    }
    else if (procName == std::string("vkUpdateFfxApiProviderAMD"))
    {
        o_vkUpdateFfxApiProviderAMD = (PFN_vkUpdateFfxApiProviderAMD) orgFunc;
        return (PFN_vkVoidFunction) hkvkUpdateFfxApiProviderAMD;
    }

    if (auto direct = StreamlineSwapchainFunction(pName, _ReturnAddress()))
        return direct;

    if (auto lowLatencyInput = LowLatencyInputHook(pName, orgFunc, _ReturnAddress(), true))
        return lowLatencyInput;

    auto result = VulkanSpoofing::hkvkGetDeviceProcAddr(orgFunc, pName);
    if (result != VK_NULL_HANDLE)
        return result;

    return orgFunc;
}

void VulkanHooks::SetLowLatencySwapchain(VkSwapchainKHR swapchain)
{
    // FFX's handle of the FG swapchain isn't a driver one, and its real one has no low latency mode
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !fg->HasDriverSwapchain())
    {
        swapchain = VK_NULL_HANDLE;
    }

    lowLatencySwapchain = swapchain;
}

HWND VulkanHooks::SurfaceWindow(VkSurfaceKHR surface)
{
    std::scoped_lock lock(_surfaceWindowsMutex);

    auto it = _surfaceWindows.find(surface);
    return it != _surfaceWindows.end() ? it->second : nullptr;
}

// A promoted core function is missing on a device that only has its extension (RDR2's vkGetSemaphoreCounterValue and
// vkCmdPushDescriptorSetWithTemplate are null), the extension's name then gives the same function. FFX and OptiScaler
// ask for the core names.
VkDevice VulkanHooks::GameDevice() { return _device; }

VkPhysicalDevice VulkanHooks::GamePhysicalDevice() { return _device != VK_NULL_HANDLE ? _PD : VK_NULL_HANDLE; }

bool VulkanHooks::GetGameDevice(VkDevice device, struct GameDevice& info)
{
    std::scoped_lock lock(_gameDevicesMutex);

    auto it = _gameDevices.find(device);
    if (it == _gameDevices.end())
        return false;

    info = it->second;
    return true;
}

bool VulkanHooks::Lfx2Capable()
{
    std::scoped_lock lock(_gameDevicesMutex);

    return std::ranges::any_of(_gameDevices, [](const auto& entry)
                               { return entry.second.timelineSemaphores && entry.second.calibratedTimestamps; });
}

bool VulkanHooks::InFGCall() { return _inFGCall; }

VkResult VulkanHooks::TakeRecreateRequest() { return std::exchange(_recreateResult, VK_SUCCESS); }

PFN_vkVoidFunction VulkanHooks::GetDeviceProcAddr(VkDevice device, const char* pName)
{
    auto getProc = o_vkGetDeviceProcAddr != nullptr ? o_vkGetDeviceProcAddr : vkGetDeviceProcAddr;

    if (auto function = getProc(device, pName))
        return function;

    if (pName == nullptr)
        return nullptr;

    for (auto suffix : { "KHR", "EXT" })
    {
        auto name = std::string(pName) + suffix;

        if (auto function = getProc(device, name.c_str()))
        {
            LOG_DEBUG("{} is missing, using {}", pName, name);
            return function;
        }
    }

    return nullptr;
}

// FFX asks for 512 descriptors of each type per set. Intel's driver allocates 3 GB for SDK 2.x's pool and fails to
// create FSR-FG's second one, which is twice as large. Its shaders use 17 of a type at most and nearly all of them
// under 10.
static VkResult VKAPI_CALL FfxCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* pCreateInfo,
                                                   const VkAllocationCallbacks* pAllocator,
                                                   VkDescriptorPool* pDescriptorPool)
{
    auto createPool = (PFN_vkCreateDescriptorPool) VulkanHooks::GetDeviceProcAddr(device, "vkCreateDescriptorPool");

    // The bindless pools don't have the flag, their few sets are large
    if ((pCreateInfo->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT) == 0)
        return createPool(device, pCreateInfo, pAllocator, pDescriptorPool);

    std::vector<VkDescriptorPoolSize> sizes(pCreateInfo->pPoolSizes,
                                            pCreateInfo->pPoolSizes + pCreateInfo->poolSizeCount);

    for (auto& size : sizes)
        size.descriptorCount = std::min(size.descriptorCount, pCreateInfo->maxSets * 16);

    auto createInfo = *pCreateInfo;
    createInfo.pPoolSizes = sizes.data();

    auto result = createPool(device, &createInfo, pAllocator, pDescriptorPool);
    LOG_DEBUG("FFX descriptor pool, sets: {}, result: {}", createInfo.maxSets, (int) result);
    return result;
}

PFN_vkVoidFunction VulkanHooks::GetFfxDeviceProcAddr(VkDevice device, const char* pName)
{
    auto function = GetDeviceProcAddr(device, pName);

    if (function != nullptr && pName != nullptr && std::strcmp(pName, "vkCreateDescriptorPool") == 0)
        return (PFN_vkVoidFunction) &FfxCreateDescriptorPool;

    return function;
}

// vulkan-1's exported vkSignalSemaphore dispatches through the device's core 1.2 entry, which a device with only
// VK_KHR_timeline_semaphore (RDR2) doesn't have
VkResult VulkanHooks::SignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* pSignalInfo)
{
    static std::mutex mutex;
    static VkDevice lastDevice = VK_NULL_HANDLE;
    static PFN_vkSignalSemaphore signalSemaphore = nullptr;

    {
        std::scoped_lock lock(mutex);

        if (device != lastDevice)
        {
            signalSemaphore = (PFN_vkSignalSemaphore) GetDeviceProcAddr(device, "vkSignalSemaphore");

            if (signalSemaphore == nullptr)
                LOG_ERROR("Device {:X} has neither vkSignalSemaphore nor vkSignalSemaphoreKHR", (size_t) device);

            lastDevice = device;
        }
    }

    if (signalSemaphore == nullptr)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    return signalSemaphore(device, pSignalInfo);
}

PFN_vkVoidFunction VulkanHooks::GetInstanceProcAddr(VkInstance instance, const char* pName)
{
    if (o_vkGetInstanceProcAddr != nullptr)
        return o_vkGetInstanceProcAddr(instance, pName);

    return vkGetInstanceProcAddr(instance, pName);
}

PFN_vkVoidFunction VulkanHooks::OriginalSwapchainFunction(const char* pName)
{
    if (std::strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return (PFN_vkVoidFunction) o_CreateSwapchainKHR;

    if (std::strcmp(pName, "vkDestroySwapchainKHR") == 0)
        return (PFN_vkVoidFunction) o_DestroySwapchainKHR;

    if (std::strcmp(pName, "vkGetSwapchainImagesKHR") == 0)
        return (PFN_vkVoidFunction) o_GetSwapchainImagesKHR;

    if (std::strcmp(pName, "vkAcquireNextImageKHR") == 0)
        return (PFN_vkVoidFunction) o_AcquireNextImageKHR;

    if (std::strcmp(pName, "vkQueuePresentKHR") == 0)
        return o_QueuePresentKHR != nullptr ? (PFN_vkVoidFunction) FGOutputQueuePresent : nullptr;

    if (std::strcmp(pName, "vkSetHdrMetadataEXT") == 0)
        return (PFN_vkVoidFunction) o_SetHdrMetadataEXT;

    return nullptr;
}

void VulkanHooks::Hook(HMODULE vulkan1)
{
    if (vulkanModule == nullptr)
        vulkanModule = vulkan1;

    VulkanSpoofing::HookForVulkanSpoofing(vulkan1);
    VulkanSpoofing::HookForVulkanExtensionSpoofing(vulkan1);
    VulkanSpoofing::HookForVulkanVRAMSpoofing(vulkan1);

    if (o_vkCreateDevice != nullptr)
        return;

    FARPROC address = nullptr;

    o_vkCreateDevice = (PFN_vkCreateDevice) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateDevice");
    o_vkCreateInstance = (PFN_vkCreateInstance) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateInstance");
    o_vkDestroyInstance = (PFN_vkDestroyInstance) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkDestroyInstance");
    o_vkDestroyDevice = (PFN_vkDestroyDevice) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkDestroyDevice");

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkGetInstanceProcAddr");
    o_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkGetDeviceProcAddr");
    o_vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkEnumeratePhysicalDevices");
    o_vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkEnumeratePhysicalDeviceGroups");
    o_vkEnumeratePhysicalDeviceGroups = (PFN_vkEnumeratePhysicalDeviceGroups) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkEnumeratePhysicalDeviceGroupsKHR");
    o_vkEnumeratePhysicalDeviceGroupsKHR = (PFN_vkEnumeratePhysicalDeviceGroupsKHR) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateWin32SurfaceKHR");
    o_vkCreateWin32SurfaceKHR = (PFN_vkCreateWin32SurfaceKHR) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkGetPhysicalDeviceFeatures2");
    o_vkGetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateSemaphore");
    o_vkCreateSemaphore = (PFN_vkCreateSemaphore) address;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_vkCreateDevice != nullptr)
        DetourAttach(&(PVOID&) o_vkCreateDevice, hkvkCreateDevice);

    if (o_vkDestroyDevice != nullptr)
        DetourAttach(&(PVOID&) o_vkDestroyDevice, hkvkDestroyDevice);

    if (o_vkGetInstanceProcAddr != nullptr)
        DetourAttach(&(PVOID&) o_vkGetInstanceProcAddr, hkvkGetInstanceProcAddr);

    if (o_vkGetDeviceProcAddr != nullptr)
        DetourAttach(&(PVOID&) o_vkGetDeviceProcAddr, hkvkGetDeviceProcAddr);

    if (o_vkEnumeratePhysicalDevices != nullptr)
        DetourAttach(&(PVOID&) o_vkEnumeratePhysicalDevices, hkvkEnumeratePhysicalDevices);

    if (o_vkEnumeratePhysicalDeviceGroups != nullptr)
        DetourAttach(&(PVOID&) o_vkEnumeratePhysicalDeviceGroups, hkvkEnumeratePhysicalDeviceGroups);

    if (o_vkEnumeratePhysicalDeviceGroupsKHR != nullptr)
        DetourAttach(&(PVOID&) o_vkEnumeratePhysicalDeviceGroupsKHR, hkvkEnumeratePhysicalDeviceGroupsKHR);

    if (o_vkCreateInstance != nullptr)
        DetourAttach(&(PVOID&) o_vkCreateInstance, hkvkCreateInstance);

    if (o_vkDestroyInstance != nullptr)
        DetourAttach(&(PVOID&) o_vkDestroyInstance, hkvkDestroyInstance);

    if (o_vkCreateWin32SurfaceKHR != nullptr)
        DetourAttach(&(PVOID&) o_vkCreateWin32SurfaceKHR, hkvkCreateWin32SurfaceKHR);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to hook Vulkan, error code: {:X}", detourResult);
        o_vkCreateDevice = nullptr;
        o_vkDestroyDevice = nullptr;
        o_vkCreateInstance = nullptr;
        o_vkDestroyInstance = nullptr;
        o_vkGetInstanceProcAddr = nullptr;
        o_vkGetDeviceProcAddr = nullptr;
        o_vkEnumeratePhysicalDevices = nullptr;
        o_vkEnumeratePhysicalDeviceGroups = nullptr;
        o_vkEnumeratePhysicalDeviceGroupsKHR = nullptr;
        o_vkCreateWin32SurfaceKHR = nullptr;

        std::scoped_lock lock(_vkApiVersionMutex);
        _instanceApiVersions.clear();
        _createdInstances.clear();
        _physicalDeviceInstances.clear();
    }
}
