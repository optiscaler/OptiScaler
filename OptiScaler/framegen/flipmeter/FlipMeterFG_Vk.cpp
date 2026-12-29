#include "pch.h"
#include "FlipMeterFG_Vk.h"

#include <Config.h>
#include <State.h>

#include <framegen/CameraProjection.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <hooks/Vulkan_Hooks.h>
#include <low_latency/input/input_common.h>

#include <imgui/ImGuiNotify.hpp>
#include <magic_enum.hpp>

#include <DirectXMath.h>

using namespace DirectX;

// Layouts Streamline hands the DLSSG backbuffer and output over in, the replacements expect the same. Depth, motion
// vectors and hudless go in the layout the replacement reads them in.
constexpr auto BackbufferLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr auto OutputLayout = VK_IMAGE_LAYOUT_GENERAL;

// How often the window is checked for still covering its output, in game presents
constexpr UINT64 MeteringCheckInterval = 30;

// Straight to the driver, the game's call already went through the hooks to get here
template <typename T> static T Original(const char* name) { return (T) VulkanHooks::OriginalSwapchainFunction(name); }

static INT64 QpcNow()
{
    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static bool IsDepthFormat(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return true;

    default:
        return false;
    }
}

static void SetNgxResource(NVSDK_NGX_Resource_VK& target, VkImage image, VkImageView view, VkFormat format,
                           uint32_t width, uint32_t height, bool readWrite)
{
    target = {};
    target.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    target.ReadWrite = readWrite;

    auto& info = target.Resource.ImageViewInfo;
    info.Image = image;
    info.ImageView = view;
    info.Format = format;
    info.Width = width;
    info.Height = height;
    info.SubresourceRange = {
        (VkImageAspectFlags) (IsDepthFormat(format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1
    };
}

static void SetNgxResource(NVSDK_NGX_Resource_VK& target, const VkFGResource& resource)
{
    SetNgxResource(target, resource.image, resource.view, resource.format,
                   resource.imageWidth != 0 ? resource.imageWidth : resource.width,
                   resource.imageHeight != 0 ? resource.imageHeight : resource.height, false);
}

static void SetSubrect(NVNGX_Parameters& parameters, const std::string& name, UINT left, UINT top, UINT width,
                       UINT height)
{
    parameters.Set((name + "SubrectBaseX").c_str(), left);
    parameters.Set((name + "SubrectBaseY").c_str(), top);
    parameters.Set((name + "SubrectWidth").c_str(), width);
    parameters.Set((name + "SubrectHeight").c_str(), height);
}

// DLSSG's HDR flag describes the backbuffer, see FlipMeterFG_Dx12
static bool BackbufferHdr(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return true;

    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        return State::Instance().outputColorSpace.transfer == ColorTransfer::PQ;

    default:
        return false;
    }
}

FlipMeterFG_Vk::FlipMeterFG_Vk() : IFGFeature_Vk(), IFGFeature()
{
    _identity[0][0] = _identity[1][1] = _identity[2][2] = _identity[3][3] = 1.0f;

    // The presenter's own, for its copies into the swapchain's images and their presents
    _extraQueues.resize(1);
    _extraQueues[PresentQueue].flags = VK_QUEUE_TRANSFER_BIT;
    _extraQueues[PresentQueue].present = true;

    LARGE_INTEGER frequency {};
    QueryPerformanceFrequency(&frequency);
    _qpcFrequency = frequency.QuadPart;
}

feature_version FlipMeterFG_Vk::Version() { return Nvngx_FG::version(); }

int FlipMeterFG_Vk::MaxInterpolationCount() const
{
    const int providerMax = std::clamp(Nvngx_FG::getMaxFakeFramesCount(), 1, (int) MaxGenerated);
    const int driverMax = _supported ? (int) _features.maxGeneratedFrames : 1;

    return std::clamp(driverMax, 1, providerMax);
}

UINT FlipMeterFG_Vk::TargetCount() const
{
    if (!_supported)
        return 0;

    const auto config = Config::Instance();
    const int count = config->FGInterpolationCount(config->FGFlipMeterInterpolationCount.value_or_default());

    return (UINT) std::clamp(count, 1, MaxInterpolationCount());
}

bool FlipMeterFG_Vk::SupportsMode(AmdExtFlipMeterMode mode) const
{
    return mode != AmdExtFlipMeterMode_Off && (_features.supportedModes & (1u << (mode - 1))) != 0;
}

bool FlipMeterFG_Vk::CoversOutput() const
{
    MONITORINFO monitorInfo { sizeof(MONITORINFO) };
    RECT client {};
    POINT origin {};

    if (_hwnd == nullptr || !GetClientRect(_hwnd, &client) || !ClientToScreen(_hwnd, &origin) ||
        !GetMonitorInfo(MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST), &monitorInfo))
    {
        return false;
    }

    const auto& monitor = monitorInfo.rcMonitor;

    return origin.x <= monitor.left && origin.y <= monitor.top && origin.x + client.right >= monitor.right &&
           origin.y + client.bottom >= monitor.bottom;
}

void FlipMeterFG_Vk::SetGeneratedPerFrame(UINT count)
{
    if (count == _generatedPerFrame)
        return;

    _generatedPerFrame = count;
    _meteringDirty = true;
}

void FlipMeterFG_Vk::ApplyConfig(bool enable)
{
    VkFramePacingConfigAMD config { VK_STRUCTURE_TYPE_FRAME_PACING_CONFIG_AMD };
    config.mode = enable ? Mode() : AmdExtFlipMeterMode_Off;
    config.generatedFrames = enable ? std::max(_generatedPerFrame, 1u) : 0;

    if (enable)
    {
        if (_features.supportedModes & AmdExtFlipMeterCaps_HwFlipQueue)
            config.flags |= AmdExtFlipMeterConfig_AllowHwFlipQueue;

        if (_features.supportedModes & AmdExtFlipMeterCaps_Bit5)
            config.flags |= AmdExtFlipMeterConfig_Bit1;

        if (_features.supportedModes & AmdExtFlipMeterCaps_Bit6)
            config.flags |= AmdExtFlipMeterConfig_Bit2;
    }

    // Queued frames were made for the config before
    FlushPresenter();

    VkResult result;
    {
        std::scoped_lock lock(_swapchainMutex);
        result = _setConfig(_swapchain, &config);
    }

    // A failing config is retried with every check, only its first failure gets logged
    if (result == VK_SUCCESS || _configResult == VK_SUCCESS)
    {
        LOG_INFO("Frame pacing mode: {}, generated frames: {}, flags: {:X}, pacer: {}, status: {}, result: {}",
                 config.mode, config.generatedFrames, config.flags, config.pacerType, config.status, (int) result);
    }

    _configResult = result;
    _configStatus = config.status;
    _pacerType = config.pacerType;
    _metering = result == VK_SUCCESS && enable;
    _markResult = VK_SUCCESS;
    _discontinuity = true;
}

void FlipMeterFG_Vk::UpdateMetering()
{
    if (!_supported || _swapchain == VK_NULL_HANDLE)
        return;

    if (!_meteringDirty && (_presentCount % MeteringCheckInterval) != 0)
        return;

    _coversOutput = CoversOutput();

    const bool wanted = _generatedPerFrame > 0 && SupportsMode(Mode()) && _coversOutput;

    if (wanted != _metering || (wanted && _meteringDirty))
        ApplyConfig(wanted);

    _meteringDirty = false;
}

bool FlipMeterFG_Vk::CreatePresentResources()
{
    if (_presentPool != VK_NULL_HANDLE)
        return true;

    VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = _extraQueues[PresentQueue].family;

    bool created = vkCreateCommandPool(_device, &poolInfo, nullptr, &_presentPool) == VK_SUCCESS;

    VkCommandBufferAllocateInfo allocInfo { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    allocInfo.commandPool = _presentPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

    for (auto& slot : _presentSlots)
    {
        created = created && vkAllocateCommandBuffers(_device, &allocInfo, &slot.cmdBuffer) == VK_SUCCESS &&
                  vkCreateFence(_device, &fenceInfo, nullptr, &slot.fence) == VK_SUCCESS &&
                  vkCreateSemaphore(_device, &semaphoreInfo, nullptr, &slot.acquired) == VK_SUCCESS &&
                  vkCreateSemaphore(_device, &semaphoreInfo, nullptr, &slot.copied) == VK_SUCCESS;
    }

    for (auto& fence : _directFence)
        created = created && vkCreateFence(_device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;

    if (!created)
    {
        LOG_ERROR("Couldn't create the presenter's Vulkan objects");
        DestroyPresentResources();
    }

    return created;
}

void FlipMeterFG_Vk::DestroyPresentResources()
{
    for (auto& slot : _presentSlots)
    {
        if (slot.fence != VK_NULL_HANDLE)
            vkDestroyFence(_device, slot.fence, nullptr);

        if (slot.acquired != VK_NULL_HANDLE)
            vkDestroySemaphore(_device, slot.acquired, nullptr);

        if (slot.copied != VK_NULL_HANDLE)
            vkDestroySemaphore(_device, slot.copied, nullptr);

        slot = {};
    }

    for (auto& fence : _directFence)
    {
        if (fence != VK_NULL_HANDLE)
            vkDestroyFence(_device, fence, nullptr);

        fence = VK_NULL_HANDLE;
    }

    // Frees its command buffers
    if (_presentPool != VK_NULL_HANDLE)
        vkDestroyCommandPool(_device, _presentPool, nullptr);

    _presentPool = VK_NULL_HANDLE;
}

void FlipMeterFG_Vk::ReleaseProxies(std::vector<Proxy>& proxies)
{
    for (auto& proxy : proxies)
        DestroyCopy(proxy.image);

    proxies.clear();
}

bool FlipMeterFG_Vk::CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                     const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    if (device != _device || _gameQueue == VK_NULL_HANDLE)
    {
        LOG_WARN("Device or queue for the flip meter output is missing");
        return false;
    }

    if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE && !OwnsSwapchain(pCreateInfo->oldSwapchain))
    {
        LOG_WARN("Old swapchain isn't a flip meter one");
        return false;
    }

    auto& state = State::Instance();

    // The user was told already, the driver stays the same while the game runs
    if (!state.amdFlipMeterSupported.value_or(true) && _swapchain == VK_NULL_HANDLE)
        return false;

    _getFeatures =
        (PFN_vkGetFramePacingFeaturesAMD) VulkanHooks::GetDeviceProcAddr(device, "vkGetFramePacingFeaturesAMD");
    _setConfig = (PFN_vkSetFramePacingConfigAMD) VulkanHooks::GetDeviceProcAddr(device, "vkSetFramePacingConfigAMD");
    _markFrameGen = (PFN_vkMarkFrameGenAMD) VulkanHooks::GetDeviceProcAddr(device, "vkMarkFrameGenAMD");

    VkSurfaceCapabilitiesKHR surfaceCaps {};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(_physicalDevice, pCreateInfo->surface, &surfaceCaps);

    const bool hasFunctions = _getFeatures != nullptr && _setConfig != nullptr && _markFrameGen != nullptr;
    const bool hasQueue = _extraQueues[PresentQueue].queue != VK_NULL_HANDLE;

    // The frames are copied into the swapchain's images, a single layer each
    const bool canCopy =
        (surfaceCaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0 && pCreateInfo->imageArrayLayers == 1;

    // The window gets a regular swapchain instead
    if (!hasFunctions || !hasQueue || !canCopy || !CreatePresentResources())
    {
        LOG_WARN("Frame pacing functions: {}, present queue: {}, can copy: {}, disabling FGOutput", hasFunctions,
                 hasQueue, canCopy);

        ImGui::InsertNotification({ ImGuiToastType::Error, 20000,
                                    hasFunctions ? "Flip Meter output isn't supported\nby this GPU or its Vulkan driver"
                                                 : "Flip Meter output needs AMD's Vulkan driver\n2.0.416 or newer" });

        state.amdFlipMeterSupported = false;
        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        state.activeFgOutput = FGOutput::NoFG;

        return false;
    }

    // The old swapchain's frames are presented before it's retired, the game still destroys it
    if (_swapchain != VK_NULL_HANDLE)
    {
        if (_metering)
            ApplyConfig(false);

        FlushPresenter();
        _retired[_swapchain] = std::move(_proxies);
        _proxies.clear();
    }

    auto createInfo = *pCreateInfo;
    createInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    auto result =
        Original<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(device, &createInfo, pAllocator, &swapchain);

    if (result != VK_SUCCESS)
    {
        LOG_ERROR("vkCreateSwapchainKHR error: {}", magic_enum::enum_name(result));
        _swapchain = VK_NULL_HANDLE;
        return false;
    }

    _swapchain = swapchain;
    _swapchainFormat = pCreateInfo->imageFormat;
    _swapchainExtent = pCreateInfo->imageExtent;
    _presentMode = pCreateInfo->presentMode;
    _hwnd = VulkanHooks::SurfaceWindow(pCreateInfo->surface);

    uint32_t imageCount = 0;
    auto getImages = Original<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR");
    getImages(device, _swapchain, &imageCount, nullptr);
    _images.resize(imageCount);
    getImages(device, _swapchain, &imageCount, _images.data());

    // One with the game, one with the presenter and a spare
    // ponytail: no mutable format, a game making sRGB views of a UNORM swapchain needs it mirrored here
    const bool exactCount = static_cast<bool>(state.gameQuirks & GameQuirk::ExactSwapchainImageCount);
    _proxies.resize(std::max(pCreateInfo->minImageCount, 2u) + (exactCount ? 0 : 1));

    bool proxiesCreated = true;

    for (auto& proxy : _proxies)
    {
        proxiesCreated = proxiesCreated && CreateCopy(proxy.image, FG_ResourceType::Color, _swapchainFormat,
                                                      _swapchainExtent.width, _swapchainExtent.height,
                                                      pCreateInfo->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    }

    if (!proxiesCreated)
    {
        LOG_ERROR("Couldn't create the images the game renders into");
        ReleaseProxies(_proxies);
        Original<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")(device, swapchain, pAllocator);
        _swapchain = VK_NULL_HANDLE;
        return false;
    }

    // The replacement generates into storage images of the swapchain's format without sRGB
    VkFormatProperties formatProperties {};
    vkGetPhysicalDeviceFormatProperties(_physicalDevice, WithoutSrgb(_swapchainFormat), &formatProperties);
    _canGenerate = (formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;

    _features = { VK_STRUCTURE_TYPE_FRAME_PACING_FEATURES_AMD };
    const auto featuresResult = _getFeatures(_swapchain, &_features);

    _supported = featuresResult == VK_SUCCESS && _features.maxGeneratedFrames != 0 &&
                 (_features.supportedModes & AmdExtFlipMeterCaps_DoNotEnable) == 0 &&
                 SupportsMode(AmdExtFlipMeterMode_FrameIndex);

    LOG_INFO("Format: {}, extent: {}x{}, images: {}, proxies: {} (game asked for {}), present mode: {}, can "
             "generate: {}",
             (UINT) _swapchainFormat, _swapchainExtent.width, _swapchainExtent.height, imageCount, _proxies.size(),
             pCreateInfo->minImageCount, (int) _presentMode, _canGenerate);

    LOG_INFO("Frame pacing features result: {}, modes: {:X}, max generated frames: {}, supported: {}",
             (int) featuresResult, _features.supportedModes, _features.maxGeneratedFrames, _supported);

    state.amdFlipMeterSupported = _supported;

    if (!_supported)
    {
        // The swapchain stays, it only shows the game's frames
        ImGui::InsertNotification(
            { ImGuiToastType::Error, 20000, "Flip Meter output isn't supported\nby this GPU or its Vulkan driver" });

        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        state.activeFgOutput = FGOutput::NoFG;
    }

    if (!_presenter.joinable())
    {
        _timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        _stopPresenter = false;
        _presenter = std::thread(&FlipMeterFG_Vk::PresenterLoop, this);
    }

    _meteringDirty = true;
    _metering = false;
    _averageFrameQpc = 0;
    _lastGamePresentQpc = 0;
    _lastResult = VK_SUCCESS;

    *pSwapchain = _swapchain;
    return true;
}

bool FlipMeterFG_Vk::DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain,
                                      const VkAllocationCallbacks* pAllocator)
{
    if (auto retired = _retired.find(swapchain); retired != _retired.end())
    {
        ReleaseProxies(retired->second);
        _retired.erase(retired);
    }
    else if (OwnsSwapchain(swapchain))
    {
        if (_metering)
            ApplyConfig(false);

        ReleaseSwapchainResources();
        _swapchain = VK_NULL_HANDLE;
    }
    else
    {
        return false;
    }

    Original<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")(device, swapchain, pAllocator);
    return true;
}

VkResult FlipMeterFG_Vk::GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                            VkImage* pSwapchainImages)
{
    const auto count = (uint32_t) _proxies.size();

    if (pSwapchainImages == nullptr)
    {
        *pSwapchainImageCount = count;
        return VK_SUCCESS;
    }

    const auto written = std::min(*pSwapchainImageCount, count);

    for (uint32_t i = 0; i < written; i++)
        pSwapchainImages[i] = _proxies[i].image.image;

    *pSwapchainImageCount = written;
    return written < count ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult FlipMeterFG_Vk::AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                          VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    {
        auto isFree = [](const Proxy& proxy) { return !proxy.acquired; };
        auto anyFree = [&] { return std::ranges::any_of(_proxies, isFree); };

        // A proxy comes back when the presenter has copied it
        std::unique_lock lock(_presenterMutex);

        if (timeout == UINT64_MAX)
            _presenterCv.wait(lock, anyFree);
        else if (!_presenterCv.wait_for(lock, std::chrono::nanoseconds(timeout), anyFree))
            return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;

        auto proxy = std::ranges::find_if(_proxies, isFree);
        proxy->acquired = true;
        *pImageIndex = (uint32_t) (proxy - _proxies.begin());
    }

    if (semaphore == VK_NULL_HANDLE && fence == VK_NULL_HANDLE)
        return VK_SUCCESS;

    // Nothing to wait for, the image is free already
    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.signalSemaphoreCount = semaphore != VK_NULL_HANDLE ? 1 : 0;
    submitInfo.pSignalSemaphores = &semaphore;

    std::scoped_lock lock(_queueMutex);
    return vkQueueSubmit(_extraQueues[PresentQueue].queue, 1, &submitInfo, fence);
}

void FlipMeterFG_Vk::SetHdrMetadata(VkDevice device, VkSwapchainKHR swapchain, const VkHdrMetadataEXT* pMetadata)
{
    if (auto setHdrMetadata = Original<PFN_vkSetHdrMetadataEXT>("vkSetHdrMetadataEXT"))
        setHdrMetadata(device, 1, &swapchain, pMetadata);
}

VkResult FlipMeterFG_Vk::QueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    const auto now = QpcNow();

    if (_lastGamePresentQpc != 0)
    {
        const auto delta = now - _lastGamePresentQpc;
        _averageFrameQpc = _averageFrameQpc == 0 ? delta : _averageFrameQpc + (delta - _averageFrameQpc) / 8;
    }

    _lastGamePresentQpc = now;

    if (pPresentInfo->swapchainCount != 1 || pPresentInfo->pImageIndices[0] >= _proxies.size())
    {
        LOG_ERROR("Present of {} swapchains, image {}", pPresentInfo->swapchainCount, pPresentInfo->pImageIndices[0]);
        return VK_ERROR_OUT_OF_DATE_KHR;
    }

    QueuedFrame frame;
    frame.proxy = pPresentInfo->pImageIndices[0];
    frame.presentId = _presentCount;

    bool generated = false;

    if (IsGenerating())
    {
        OwnedLockGuard lock(Mutex, 2);

        // Game stopped sending new frames, menus and such
        if ((_fgFramePresentId - _lastFGFramePresentId) > 3)
        {
            LOG_DEBUG("Pausing FG");
            Deactivate();
            _waitingNewFrameData = true;
        }
        else
        {
            _fgFramePresentId++;
            generated = Dispatch(pPresentInfo, frame);
        }
    }

    if (!generated)
    {
        // The game's semaphores are its to reuse after the present, the presenter waits for the fence instead
        auto& fence = _directFence[_directFenceIndex++ % DirectFences];
        vkWaitForFences(_device, 1, &fence, VK_TRUE, 1'000'000'000);
        vkResetFences(_device, 1, &fence);

        std::vector<VkPipelineStageFlags> waitStages(pPresentInfo->waitSemaphoreCount,
                                                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

        VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submitInfo.waitSemaphoreCount = pPresentInfo->waitSemaphoreCount;
        submitInfo.pWaitSemaphores = pPresentInfo->pWaitSemaphores;
        submitInfo.pWaitDstStageMask = waitStages.data();

        if (auto result = vkQueueSubmit(queue, 1, &submitInfo, fence); result != VK_SUCCESS)
        {
            LOG_ERROR("vkQueueSubmit error: {}", magic_enum::enum_name(result));
            return result;
        }

        frame.generated = 0;
        frame.fence = fence;
        frame.metered = _metering;
        frame.frameTimeNs = (uint32_t) (_averageFrameQpc * 1'000'000'000 / _qpcFrequency);
        frame.discontinuity = true;
    }

    _presentCount++;
    _discontinuity = !generated;

    {
        std::unique_lock lock(_presenterMutex);
        _presenterCv.wait(lock, [&] { return _queued.size() < MaxQueued; });
        _queued.push_back(frame);
    }

    _presenterCv.notify_all();

    // What the presenter got for the frames before
    const auto result = _lastResult.exchange(VK_SUCCESS);

    if (pPresentInfo->pResults != nullptr)
        pPresentInfo->pResults[0] = result;

    return result;
}

void FlipMeterFG_Vk::ReleaseFeature()
{
    if (_handle != nullptr)
    {
        // Frames in flight still use it
        FlushPresenter();
        WaitForCommandBuffers();

        auto result = Nvngx_FG::VULKAN_ReleaseFeature(_handle);
        LOG_DEBUG("ReleaseFeature result: {:X}", (UINT) result);
        _handle = nullptr;
    }

    _featureFailed = false;
}

bool FlipMeterFG_Vk::EnsureFeature(VkCommandBuffer cmdBuffer)
{
    const auto format = _backbufferCopy.format;
    const bool changed = _swapchainExtent.width != _featureExtent.width ||
                         _swapchainExtent.height != _featureExtent.height || format != _featureFormat;

    if (changed)
        ReleaseFeature();
    else if (_handle != nullptr)
        return true;
    else if (_featureFailed)
        return false;

    _featureExtent = _swapchainExtent;
    _featureFormat = format;

    // The game's own NGX init already reaches the replacement
    if (!_ngxInited && !State::Instance().nvngxVkInited)
    {
        NVSDK_NGX_FeatureCommonInfo featureInfo {};
        auto result = Nvngx_FG::VULKAN_Init_Ext2(0x1337, L".", State::Instance().VulkanInstance, _physicalDevice,
                                                 _device, vkGetInstanceProcAddr, VulkanHooks::GetDeviceProcAddr,
                                                 NVSDK_NGX_Version_API, &featureInfo);

        if (result != NVSDK_NGX_Result_Success)
        {
            LOG_ERROR("Nvngx replacement init failed: {:X}", (UINT) result);
            _featureFailed = true;
            return false;
        }

        _ngxInited = true;
    }

    _parameters.Reset();
    Nvngx_FG::VULKAN_PopulateParameters_Impl(&_parameters);

    _parameters.Set("Width", (unsigned int) _swapchainExtent.width);
    _parameters.Set("Height", (unsigned int) _swapchainExtent.height);
    _parameters.Set("DLSSG.BackbufferFormat", (unsigned int) format);
    _parameters.Set("CreationNodeMask", 1u);
    _parameters.Set("VisibilityNodeMask", 1u);

    auto result =
        Nvngx_FG::VULKAN_CreateFeature1(_device, cmdBuffer, NVSDK_NGX_Feature_FrameGeneration, &_parameters, &_handle);

    if (result != NVSDK_NGX_Result_Success || _handle == nullptr)
    {
        LOG_ERROR("Nvngx replacement CreateFeature failed: {:X}", (UINT) result);
        _handle = nullptr;
        _featureFailed = true;
        return false;
    }

    LOG_INFO("Nvngx replacement feature created: {}x{}, format: {}", _swapchainExtent.width, _swapchainExtent.height,
             (UINT) format);

    return true;
}

void FlipMeterFG_Vk::SetFrameParameters(int fIndex, const VkFGResource& depth, const VkFGResource& velocity,
                                        const VkFGResource* hudless)
{
    UINT64 rectWidth = 0;
    UINT rectHeight = 0;
    UINT rectLeft = 0;
    UINT rectTop = 0;
    // The upscaler's output size isn't the frame's rect: games can upscale each view of a split screen on its own, and
    // the replacements may leave everything outside the rect unwritten. Without a rect the whole backbuffer is used.
    const bool upscalerInput = State::Instance().activeFgInput == FGInput::Upscaler;
    if (!upscalerInput)
    {
        GetInterpolationRect(rectWidth, rectHeight, fIndex);
        GetInterpolationPos(rectLeft, rectTop, fIndex);
    }

    if (rectWidth == 0 || rectHeight == 0 || rectLeft + rectWidth > _swapchainExtent.width ||
        rectTop + rectHeight > _swapchainExtent.height)
    {
        rectWidth = _swapchainExtent.width;
        rectHeight = _swapchainExtent.height;
        rectLeft = 0;
        rectTop = 0;
    }

    SetNgxResource(_ngxBackbuffer, _backbufferCopy.image, _backbufferCopy.view, _backbufferCopy.format,
                   _backbufferCopy.width, _backbufferCopy.height, false);
    SetNgxResource(_ngxDepth, depth);
    SetNgxResource(_ngxVelocity, velocity);

    // OptiFG uses the whole backbuffer. Check both the used area and the image extent advertised to NGX.
    if (upscalerInput && hudless != nullptr)
    {
        const auto imageWidth = hudless->imageWidth != 0 ? hudless->imageWidth : hudless->width;
        const auto imageHeight = hudless->imageHeight != 0 ? hudless->imageHeight : hudless->height;
        if ((hudless->width != 0 && hudless->width < rectWidth) ||
            (hudless->height != 0 && hudless->height < rectHeight) || imageWidth < rectWidth ||
            imageHeight < rectHeight)
        {
            hudless = nullptr;
        }
    }

    if (hudless != nullptr)
        SetNgxResource(_ngxHudless, *hudless);

    _parameters.Set("DLSSG.Backbuffer", (void*) &_ngxBackbuffer);
    _parameters.Set("DLSSG.Depth", (void*) &_ngxDepth);
    _parameters.Set("DLSSG.MVecs", (void*) &_ngxVelocity);
    _parameters.Set("DLSSG.HUDLess", hudless != nullptr ? (void*) &_ngxHudless : nullptr);
    _parameters.Set("DLSSG.UI", (void*) nullptr);
    _parameters.Set("DLSSG.OutputReal", (void*) nullptr);

    SetSubrect(_parameters, "DLSSG.Backbuffer", rectLeft, rectTop, (UINT) rectWidth, rectHeight);
    SetSubrect(_parameters, "DLSSG.OutputInterpolated", rectLeft, rectTop, (UINT) rectWidth, rectHeight);
    SetSubrect(_parameters, "DLSSG.Depth", 0, 0, depth.width, depth.height);
    SetSubrect(_parameters, "DLSSG.MVecs", 0, 0, velocity.width, velocity.height);
    if (upscalerInput && hudless == nullptr)
        SetSubrect(_parameters, "DLSSG.HUDLess", 0, 0, 0, 0);
    else
        SetSubrect(_parameters, "DLSSG.HUDLess", rectLeft, rectTop, (UINT) rectWidth, rectHeight);
    SetSubrect(_parameters, "DLSSG.UI", 0, 0, 0, 0);

    // DLSSG wants near < far, the upscaler input has them swapped for inverted depth like FFX wants
    float cameraNear = std::min(_cameraNear[fIndex], _cameraFar[fIndex]);
    float cameraFar = std::max(_cameraNear[fIndex], _cameraFar[fIndex]);

    if (IsInfiniteDepth())
        cameraFar = std::numeric_limits<float>::infinity();

    const float vFov = _cameraVFov[fIndex];
    const float aspectRatio = _cameraAspectRatio[fIndex];

    memset(_cameraViewToClip, 0, sizeof(_cameraViewToClip));
    memset(_clipToCameraView, 0, sizeof(_clipToCameraView));

    // Can't be built from invalid values, the replacements fall back to near, far and FOV without it
    if (cameraNear > 0.0f && std::isfinite(cameraNear) && !XMScalarNearEqual(vFov, 0.0f, 0.00001f) &&
        !XMScalarNearEqual(aspectRatio, 0.0f, 0.00001f))
    {
        const float matrixFar = XMScalarNearEqual(cameraNear, cameraFar, 0.00001f) ? cameraFar + 1.0f : cameraFar;

        // A reverse-Z projection for inverted depth, replacements read near and far back out of it
        const auto viewToClip =
            CameraProjection::Perspective(vFov, aspectRatio, IsInvertedDepth() ? matrixFar : cameraNear,
                                          IsInvertedDepth() ? cameraNear : matrixFar, true);

        XMStoreFloat4x4((XMFLOAT4X4*) _cameraViewToClip, viewToClip);
        XMStoreFloat4x4((XMFLOAT4X4*) _clipToCameraView, XMMatrixInverse(nullptr, viewToClip));
    }

    _parameters.Set("DLSSG.CameraViewToClip", (void*) _cameraViewToClip);
    _parameters.Set("DLSSG.ClipToCameraView", (void*) _clipToCameraView);
    _parameters.Set("DLSSG.ClipToLensClip", (void*) _identity);
    _parameters.Set("DLSSG.ClipToPrevClip", (void*) _identity);
    _parameters.Set("DLSSG.PrevClipToClip", (void*) _identity);

    _parameters.Set("DLSSG.CameraNear", cameraNear);
    _parameters.Set("DLSSG.CameraFar", cameraFar);
    _parameters.Set("DLSSG.CameraFOV", vFov);
    _parameters.Set("DLSSG.CameraAspectRatio", aspectRatio);
    _parameters.Set("DLSSG.CameraPinholeOffsetX", 0.0f);
    _parameters.Set("DLSSG.CameraPinholeOffsetY", 0.0f);

    // Inputs without camera vectors leave them at zero
    const bool hasCamera =
        _cameraPosition[fIndex][0] != 0.0f || _cameraPosition[fIndex][1] != 0.0f || _cameraPosition[fIndex][2] != 0.0f;

    const float defaultUp[3] = { 0.0f, 0.0f, 1.0f };
    const float defaultRight[3] = { 0.0f, 1.0f, 0.0f };
    const float defaultForward[3] = { 1.0f, 0.0f, 0.0f };

    auto setVector = [&](const char* name, const float* vector)
    {
        _parameters.Set(std::format("DLSSG.Camera{}X", name).c_str(), vector[0]);
        _parameters.Set(std::format("DLSSG.Camera{}Y", name).c_str(), vector[1]);
        _parameters.Set(std::format("DLSSG.Camera{}Z", name).c_str(), vector[2]);
    };

    setVector("Pos", _cameraPosition[fIndex]);
    setVector("Up", hasCamera ? _cameraUp[fIndex] : defaultUp);
    setVector("Right", hasCamera ? _cameraRight[fIndex] : defaultRight);
    setVector("Fwd", hasCamera ? _cameraForward[fIndex] : defaultForward);

    _parameters.Set("DLSSG.JitterOffsetX", _jitterX[fIndex]);
    _parameters.Set("DLSSG.JitterOffsetY", _jitterY[fIndex]);

    // The scale to pixels, as the inputs give it
    _parameters.Set("DLSSG.MvecScaleX", _mvScaleX[fIndex]);
    _parameters.Set("DLSSG.MvecScaleY", _mvScaleY[fIndex]);

    const bool reset = _reset[fIndex] != 0 && !Config::Instance()->FGSkipReset.value_or_default();

    _parameters.Set("DLSSG.Reset", reset ? 1u : 0u);
    _parameters.Set("DLSSG.BackbufferFrameID", (unsigned int) _frameCount);
    _parameters.Set("DLSSG.ColorBuffersHDR", BackbufferHdr(_backbufferCopy.format) ? 1u : 0u);
    _parameters.Set("DLSSG.DepthInverted", IsInvertedDepth() ? 1u : 0u);
    _parameters.Set("DLSSG.CameraMotionIncluded", 1u);
    _parameters.Set("DLSSG.OrthoProjection", 0u);
    _parameters.Set("DLSSG.MvecJittered", IsJitteredMVs() ? 1u : 0u);
    _parameters.Set("DLSSG.MvecDilated", IsLowResMV() ? 0u : 1u);
    _parameters.Set("DLSSG.NotRenderingGameFrames", 0u);
    _parameters.Set("DLSSG.EnableInterp", 1u);

    // The command buffer is begun and gets submitted here
    _parameters.Set("DLSSG.IsRecording", 1u);
}

bool FlipMeterFG_Vk::Dispatch(const VkPresentInfoKHR* pPresentInfo, QueuedFrame& frame)
{
    UINT64 willDispatchFrame = 0;
    auto fIndex = GetDispatchIndex(willDispatchFrame);

    if (fIndex < 0 || !_supported || !_canGenerate)
        return false;

    auto depth = GetResource(FG_ResourceType::Depth, fIndex);
    auto velocity = GetResource(FG_ResourceType::Velocity, fIndex);

    if (!depth || !velocity)
    {
        // Metering more frames than get presented paces the game's frames to a fraction of the refresh rate
        if (_framesWithoutInputs < IdleAfterFrames && ++_framesWithoutInputs == IdleAfterFrames)
        {
            LOG_INFO("No Depth or Velocity for {} frames, metering off until they come back", IdleAfterFrames);
            _framesToInterpolate = 0;
            SetGeneratedPerFrame(0);
            UpdateMetering();
        }
        else if (_framesWithoutInputs < IdleAfterFrames)
        {
            LOG_WARN("Depth or Velocity is not ready, skipping");
        }

        return false;
    }

    _framesWithoutInputs = 0;

    const UINT count = TargetCount();

    if (count != (UINT) _framesToInterpolate)
    {
        LOG_INFO("Interpolation count changed {} -> {}", _framesToInterpolate, count);
        _framesToInterpolate = (int) count;
    }

    SetGeneratedPerFrame(count);
    UpdateMetering();

    // Generated frames are only shown while the driver paces them
    if (count == 0 || !_metering || _averageFrameQpc == 0)
        return false;

    auto cmdBuffer = BeginCommandBuffer(fIndex);

    if (cmdBuffer == VK_NULL_HANDLE)
        return false;

    const auto unblended = UnblendUi(cmdBuffer, fIndex);

    const auto copyFormat = WithoutSrgb(_swapchainFormat);

    VkFGResource presented { FG_ResourceType::Color, _proxies[frame.proxy].image.image };
    presented.format = _swapchainFormat;
    presented.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    presented.imageWidth = presented.width = _swapchainExtent.width;
    presented.imageHeight = presented.height = _swapchainExtent.height;

    // The begun command buffer is just reset on the next use
    if (!CopyImage(cmdBuffer, presented, _backbufferCopy, copyFormat) || !EnsureFeature(cmdBuffer))
        return false;

    _outputSet ^= 1;
    auto outputs = _outputs[_outputSet];

    for (UINT i = 0; i < count; i++)
    {
        if (!CreateCopy(outputs[i], FG_ResourceType::Color, copyFormat, _swapchainExtent.width, _swapchainExtent.height,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        {
            return false;
        }
    }

    auto hudless = GetResource(FG_ResourceType::HudlessColor, fIndex);

    if (hudless && Config::Instance()->FGDisableHudless.value_or_default())
        hudless.reset();

    // The replacements want it in the backbuffer's format
    if (hudless && hudless->format != copyFormat && !CopyImage(cmdBuffer, *hudless, _hudlessCopy, copyFormat))
        hudless.reset();

    std::vector<VkFGResource*> inputs = { &*depth, &*velocity };

    if (hudless)
        inputs.push_back(&*hudless);

    ImageBarrier(cmdBuffer, _backbufferCopy.image, copyFormat, presented.layout, BackbufferLayout);

    // The provider the feature runs on, a pending switch moves it with the first evaluate below
    const auto inputLayout = Nvngx_FG::vkInputLayout(_handle);
    _parameters.Set(Nvngx_FG::InputLayoutParameter, (unsigned int) inputLayout);

    for (auto input : inputs)
    {
        if (input->layout != inputLayout)
            ImageBarrier(cmdBuffer, input->image, input->format, input->layout, inputLayout);
    }

    for (UINT i = 0; i < count; i++)
        ImageBarrier(cmdBuffer, outputs[i].image, copyFormat, VK_IMAGE_LAYOUT_UNDEFINED, OutputLayout);

    SetFrameParameters(fIndex, *depth, *velocity, hudless ? &*hudless : nullptr);

    // ponytail: all frames in one submission. The DX12 output submits each on its own, the GPU only switches to the
    // presenter's queue between submissions. Split it if 3X and up pace worse under GPU load than there.
    bool evaluated[MaxGenerated] {};

    for (UINT i = 0; i < count; i++)
    {
        SetNgxResource(_ngxOutput, outputs[i].image, outputs[i].view, copyFormat, outputs[i].width, outputs[i].height,
                       true);

        _parameters.Set("DLSSG.MultiFrameCount", count);
        _parameters.Set("DLSSG.MultiFrameIndex", i + 1);
        _parameters.Set("DLSSG.OutputInterpolated", (void*) &_ngxOutput);

        const auto result = Nvngx_FG::VULKAN_EvaluateFeature(cmdBuffer, _handle, &_parameters, nullptr);
        evaluated[i] = result == NVSDK_NGX_Result_Success;

        if (!evaluated[i])
            LOG_ERROR("Nvngx replacement evaluate {} of {} failed: {:X}", i + 1, count, (UINT) result);
    }

    for (auto input : inputs)
    {
        if (input->layout != inputLayout)
            ImageBarrier(cmdBuffer, input->image, input->format, inputLayout, input->layout);
    }

    ImageBarrier(cmdBuffer, _backbufferCopy.image, copyFormat, BackbufferLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    VkImageCopy region {};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstSubresource = region.srcSubresource;
    region.extent = { _swapchainExtent.width, _swapchainExtent.height, 1 };

    // A frame that couldn't be generated shows the game's
    for (UINT i = 0; i < count; i++)
    {
        if (!evaluated[i])
        {
            vkCmdCopyImage(cmdBuffer, _backbufferCopy.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, outputs[i].image,
                           OutputLayout, 1, &region);
        }
    }

    vkEndCommandBuffer(cmdBuffer);

    // The game's present semaphores order its work before the generation
    std::vector<VkPipelineStageFlags> waitStages(pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.waitSemaphoreCount = pPresentInfo->waitSemaphoreCount;
    submitInfo.pWaitSemaphores = pPresentInfo->pWaitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages.data();
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmdBuffer;

    vkResetFences(_device, 1, &_fence[fIndex]);

    if (auto result = vkQueueSubmit(_gameQueue, 1, &submitInfo, _fence[fIndex]); result != VK_SUCCESS)
    {
        LOG_ERROR("vkQueueSubmit error: {}", magic_enum::enum_name(result));
        return false;
    }

    UiUnblendSubmitted(fIndex, unblended);

    const UINT frames = count + 1;

    // Each frame an even share of the game's frame time after the frame before it, minus a margin that keeps the last
    // one from running into the next game frame. frameTimeNs as FSR sets it: that share times the frames.
    const INT64 margin = _qpcFrequency / 10000;

    frame.generated = count;
    frame.outputSet = _outputSet;
    frame.step = std::max<INT64>(_averageFrameQpc / frames - margin, 0);
    frame.frameTimeNs = (uint32_t) (frame.step * 1'000'000'000 / _qpcFrequency * frames);
    frame.metered = _metering;
    frame.discontinuity = _discontinuity;
    frame.fence = _fence[fIndex];

    LOG_DEBUG("_frameCount: {}, fIndex: {}, generated: {}", _frameCount, fIndex, count);

    return true;
}

void FlipMeterFG_Vk::PresenterLoop()
{
    SetThreadDescription(GetCurrentThread(), L"OptiScaler Flip Meter Presenter");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    while (true)
    {
        QueuedFrame frame;
        {
            std::unique_lock lock(_presenterMutex);
            _presenterCv.wait(lock, [&] { return _stopPresenter || !_queued.empty(); });

            // What is queued holds the game's proxies, it gets presented before stopping
            if (_queued.empty())
                return;

            frame = _queued.front();
        }

        const auto result = PresentQueued(frame);

        if (result != VK_SUCCESS)
            _lastResult = result;

        {
            std::scoped_lock lock(_presenterMutex);
            _queued.pop_front();
        }

        _presenterCv.notify_all();
    }
}

VkResult FlipMeterFG_Vk::PresentImage(VkImage source, VkImageLayout layout, VkMarkFrameGenInfoAMD* info,
                                      VkFence* copyFence)
{
    auto& slot = _presentSlots[_presentSlot++ % PresentSlots];
    auto queue = _extraQueues[PresentQueue].queue;

    vkWaitForFences(_device, 1, &slot.fence, VK_TRUE, 1'000'000'000);

    // The driver paces presents of images in the order they were acquired, one at a time
    std::scoped_lock lock(_swapchainMutex);

    uint32_t imageIndex = 0;
    auto result = Original<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")(
        _device, _swapchain, 1'000'000'000, slot.acquired, VK_NULL_HANDLE, &imageIndex);

    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
        return result == VK_TIMEOUT || result == VK_NOT_READY ? VK_ERROR_OUT_OF_DATE_KHR : result;

    auto target = _images[imageIndex];

    VkImageCopy region {};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstSubresource = region.srcSubresource;
    region.extent = { _swapchainExtent.width, _swapchainExtent.height, 1 };

    VkCommandBufferBeginInfo beginInfo { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    vkResetCommandBuffer(slot.cmdBuffer, 0);
    vkBeginCommandBuffer(slot.cmdBuffer, &beginInfo);

    ImageBarrier(slot.cmdBuffer, source, _swapchainFormat, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    ImageBarrier(slot.cmdBuffer, target, _swapchainFormat, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    vkCmdCopyImage(slot.cmdBuffer, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    ImageBarrier(slot.cmdBuffer, target, _swapchainFormat, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    ImageBarrier(slot.cmdBuffer, source, _swapchainFormat, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);

    vkEndCommandBuffer(slot.cmdBuffer);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = &slot.acquired;
    submitInfo.pWaitDstStageMask = &waitStage;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &slot.cmdBuffer;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &slot.copied;

    VkPresentInfoKHR presentInfo { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &slot.copied;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &_swapchain;
    presentInfo.pImageIndices = &imageIndex;

    std::scoped_lock queueLock(_queueMutex);

    vkResetFences(_device, 1, &slot.fence);

    if (auto submitResult = vkQueueSubmit(queue, 1, &submitInfo, slot.fence); submitResult != VK_SUCCESS)
    {
        LOG_ERROR("vkQueueSubmit error: {}, a swapchain image is lost", magic_enum::enum_name(submitResult));
        return submitResult;
    }

    *copyFence = slot.fence;

    if (info != nullptr)
    {
        info->imageIndex = imageIndex;

        const auto markResult = _markFrameGen(_swapchain, info);

        if (_markResult.exchange(markResult) != markResult)
        {
            if (markResult != VK_SUCCESS)
                LOG_WARN("vkMarkFrameGenAMD failed: {}", (int) markResult);
            else
                LOG_INFO("vkMarkFrameGenAMD succeeds again");
        }
    }

    return Original<PFN_vkQueuePresentKHR>("vkQueuePresentKHR")(queue, &presentInfo);
}

VkResult FlipMeterFG_Vk::PresentQueued(const QueuedFrame& frame)
{
    // Paced from when its frames are ready, frame generation takes its time on the GPU
    vkWaitForFences(_device, 1, &frame.fence, VK_TRUE, 1'000'000'000);

    // Chained from the previous game frame's last frame, kept between now and a step ahead
    const INT64 now = QpcNow();
    INT64 targetQpc = std::clamp(_lastTargetQpc + frame.step, now, now + frame.step);

    VkResult result = VK_SUCCESS;
    VkFence copyFence = VK_NULL_HANDLE;

    // Anti-Lag 2 counts a game frame with the first present after a not interpolated type
    InputCommon::fg_frame_type(false);

    for (UINT i = 0; i <= frame.generated; i++)
    {
        const bool isGenerated = i < frame.generated;

        if (i > 0)
            targetQpc += frame.step;

        // The driver's timer holds one flip at a time: the first present goes out at its time and the others after the
        // flip before them, half a step early. Presents the driver doesn't take for pacing all go out at their time.
        const bool held = i > 0 && frame.metered && _markResult == VK_SUCCESS;

        if (frame.generated > 0)
            WaitUntil(held ? targetQpc - frame.step / 2 : targetQpc);

        VkMarkFrameGenInfoAMD info { VK_STRUCTURE_TYPE_MARK_FRAME_GEN_INFO_AMD };
        info.presentId = frame.presentId;
        info.targetQpc = (uint64_t) targetQpc;
        info.frameTimeNs = frame.frameTimeNs;
        info.framesLeft = frame.generated - i;
        info.flags = frame.discontinuity ? AmdExtFlipMeterPresent_Discontinuity : 0;

        InputCommon::fg_frame_type(isGenerated);

        const auto presentResult =
            isGenerated ? PresentImage(_outputs[frame.outputSet][i].image, OutputLayout,
                                       frame.metered ? &info : nullptr, &copyFence)
                        : PresentImage(_proxies[frame.proxy].image.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                       frame.metered ? &info : nullptr, &copyFence);

        if (presentResult != VK_SUCCESS && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR))
            result = presentResult;
    }

    _lastTargetQpc = targetQpc;

    // The game renders into the proxy again once it's copied
    if (copyFence != VK_NULL_HANDLE)
        vkWaitForFences(_device, 1, &copyFence, VK_TRUE, 1'000'000'000);

    {
        std::scoped_lock lock(_presenterMutex);
        _proxies[frame.proxy].acquired = false;
    }

    return result;
}

void FlipMeterFG_Vk::WaitUntil(INT64 qpc) const
{
    // The timer for most of it, it isn't exact
    const INT64 spin = _qpcFrequency / 2000;

    for (INT64 left = qpc - QpcNow(); left > 0; left = qpc - QpcNow())
    {
        LARGE_INTEGER due {};
        due.QuadPart = -((left - spin) * 10'000'000 / _qpcFrequency);

        if (left <= spin || _timer == nullptr || !SetWaitableTimerEx(_timer, &due, 0, nullptr, nullptr, nullptr, 0))
            YieldProcessor();
        else
            WaitForSingleObject(_timer, 100);
    }
}

void FlipMeterFG_Vk::FlushPresenter()
{
    if (!_presenter.joinable() || std::this_thread::get_id() == _presenter.get_id())
        return;

    std::unique_lock lock(_presenterMutex);
    _presenterCv.wait(lock, [&] { return _queued.empty(); });
}

void FlipMeterFG_Vk::StopPresenter()
{
    if (!_presenter.joinable())
        return;

    {
        std::scoped_lock lock(_presenterMutex);
        _stopPresenter = true;
    }

    _presenterCv.notify_all();
    _presenter.join();

    if (_timer != nullptr)
    {
        CloseHandle(_timer);
        _timer = nullptr;
    }
}

void FlipMeterFG_Vk::ReleaseSwapchainResources()
{
    if (_device == VK_NULL_HANDLE)
        return;

    FlushPresenter();

    // The presenter's copies and the game might still use the images
    vkDeviceWaitIdle(_device);

    ReleaseProxies(_proxies);

    _images.clear();
    _canGenerate = false;
    _metering = false;

    DestroyCopy(_backbufferCopy);
    DestroyCopy(_hudlessCopy);

    for (auto& set : _outputs)
    {
        for (auto& output : set)
            DestroyCopy(output);
    }
}

bool FlipMeterFG_Vk::Present()
{
    // Done in QueuePresent, the generation has to wait for the present's semaphores
    return false;
}

void FlipMeterFG_Vk::Activate()
{
    if (_isActive || _swapchain == VK_NULL_HANDLE)
        return;

    LOG_DEBUG("");

    _isActive = true;
    _lastDispatchedFrame = 0;
    _framesWithoutInputs = 0;
    _framesToInterpolate = (int) TargetCount();
}

void FlipMeterFG_Vk::Deactivate()
{
    if (!_isActive)
        return;

    LOG_DEBUG("");

    _isActive = false;

    SetGeneratedPerFrame(0);
    UpdateMetering();
}

void FlipMeterFG_Vk::DestroyFGContext()
{
    Deactivate();

    if (_device != VK_NULL_HANDLE)
        ReleaseFeature();
}

bool FlipMeterFG_Vk::ReleaseSwapchain(HWND hwnd)
{
    ReleaseSwapchainResources();
    return true;
}

void FlipMeterFG_Vk::OnDeviceDestroyed()
{
    Shutdown();
    IFGFeature_Vk::OnDeviceDestroyed();
}

bool FlipMeterFG_Vk::Shutdown()
{
    DestroyFGContext();
    ReleaseSwapchainResources();
    StopPresenter();

    if (_device != VK_NULL_HANDLE)
    {
        for (auto& [swapchain, proxies] : _retired)
            ReleaseProxies(proxies);

        _retired.clear();

        DestroyPresentResources();
        DestroyCommandBuffers();
    }

    return true;
}

void FlipMeterFG_Vk::EvaluateState(FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    auto& state = State::Instance();

    // Without its swapchain there is nothing to generate for
    if (state.isShuttingDown || _swapchain == VK_NULL_HANDLE)
        return;

    _constants = fgConstants;

    if (Config::Instance()->IsFGEnabled())
    {
        if (state.fgChanged)
        {
            LOG_DEBUG("FGChanged");
            Deactivate();

            // Pause for 10 frames
            UpdateTarget();
        }
        else if (!IsActive() && !IsPaused())
        {
            Activate();
        }
    }
    else if (IsActive())
    {
        LOG_DEBUG("!FGEnabled");
        Disable();
    }

    state.fgChanged = false;
    state.scChanged = false;
}
