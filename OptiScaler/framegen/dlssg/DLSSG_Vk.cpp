#include "pch.h"
#include "DLSSG_Vk.h"

#include <State.h>
#include <hooks/Reflex_Hooks.h>
#include <hooks/Vulkan_Hooks.h>
#include <framegen/nvngx/Nvngx_FG.h>

#include <magic_enum.hpp>

DLSSG_Vk::DLSSG_Vk() : IFGFeature_Vk(), DLSSG_Common(), IFGFeature()
{
    // Streamline's own, its vkCreateDevice adds them for any feature
    _requiredExtensions = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
    _requiredFeatures12 = { "timelineSemaphore", "descriptorIndexing" };

    for (auto feature : { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL })
    {
        sl::FeatureRequirements requirements {};
        if (StreamlineProxy::GetFeatureRequirements()(feature, requirements) != sl::Result::eOk)
            continue;

        _graphicsQueueCount += requirements.vkNumGraphicsQueuesRequired;
        _computeQueueCount += requirements.vkNumComputeQueuesRequired;

        auto append = [](std::vector<std::string>& target, const char** names, uint32_t count)
        { target.insert(target.end(), names, names + count); };

        append(_requiredExtensions, requirements.vkDeviceExtensions, requirements.vkNumDeviceExtensions);
        append(_requiredFeatures12, requirements.vkFeatures12, requirements.vkNumFeatures12);
        append(_requiredFeatures13, requirements.vkFeatures13, requirements.vkNumFeatures13);

        // The game's instance already exists
        for (uint32_t i = 0; i < requirements.vkNumInstanceExtensions; i++)
            LOG_WARN("Can't add instance extension: {}", requirements.vkInstanceExtensions[i]);
    }

    LOG_INFO("Streamline wants {} graphics and {} compute queues", _graphicsQueueCount, _computeQueueCount);

    _extraQueues.resize(_graphicsQueueCount + _computeQueueCount);

    for (uint32_t i = 0; i < _extraQueues.size(); i++)
    {
        // DLSSG presents the generated frames from its graphics queue
        if (i < _graphicsQueueCount)
        {
            _extraQueues[i].flags = VK_QUEUE_GRAPHICS_BIT;
            _extraQueues[i].present = true;
        }
        else
        {
            _extraQueues[i].flags = VK_QUEUE_COMPUTE_BIT;
        }
    }
}

DLSSG_Vk::~DLSSG_Vk() { Shutdown(); }

// Graphics families with more queues than the game takes
static bool HasFreeGraphicsQueue(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo& createInfo)
{
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());

    for (uint32_t family = 0; family < familyCount; family++)
    {
        if (!(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;

        uint32_t used = 0;

        for (uint32_t i = 0; i < createInfo.queueCreateInfoCount; i++)
        {
            if (createInfo.pQueueCreateInfos[i].queueFamilyIndex == family)
                used += createInfo.pQueueCreateInfos[i].queueCount;
        }

        if (used < families[family].queueCount)
            return true;
    }

    return false;
}

void DLSSG_Vk::PrepareDevice(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo)
{
    _graphicsQueueComputeFallback = false;
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());

    _gameQueueRequests.clear();
    for (uint32_t i = 0; i < createInfo.queueCreateInfoCount; i++)
    {
        const auto& request = createInfo.pQueueCreateInfos[i];
        if (request.queueFamilyIndex >= familyCount)
            continue;

        GameQueueRequest gameRequest {};
        gameRequest.family = request.queueFamilyIndex;
        gameRequest.queues.resize(request.queueCount, VK_NULL_HANDLE);
        _gameQueueRequests.push_back(std::move(gameRequest));

        LOG_INFO("Vulkan queue family {}: capabilities {:X}, total queues {}, game requested {}",
                 request.queueFamilyIndex, families[request.queueFamilyIndex].queueFlags,
                 families[request.queueFamilyIndex].queueCount, request.queueCount);
    }

    for (uint32_t family = 0; family < familyCount; family++)
    {
        const bool requested = std::ranges::any_of(_gameQueueRequests, [&](const GameQueueRequest& request)
                                                   { return request.family == family; });
        if (!requested)
            LOG_INFO("Vulkan queue family {}: capabilities {:X}, total queues {}, game requested 0", family,
                     families[family].queueFlags, families[family].queueCount);
    }

    // Some drivers have a single graphics queue, which the game takes. A compute queue that can present stands in for
    // it, FFX presents its generated frames from one too.
    if (!HasFreeGraphicsQueue(physicalDevice, createInfo))
    {
        _graphicsQueueComputeFallback = true;
        LOG_INFO("No free graphics queue, Streamline's graphics queues are compute ones");

        for (uint32_t i = 0; i < _graphicsQueueCount; i++)
            _extraQueues[i].flags = VK_QUEUE_COMPUTE_BIT;
    }

    IFGFeature_Vk::PrepareDevice(physicalDevice, createInfo);

    for (size_t i = 0; i < _extraQueues.size(); i++)
    {
        const auto& queue = _extraQueues[i];
        LOG_INFO("Selected reserved Vulkan queue {}: requested capabilities {:X}, family {}, index {}, present {}, "
                 "compute fallback {}",
                 i, queue.flags, queue.family, queue.index, queue.present,
                 _graphicsQueueComputeFallback && i < _graphicsQueueCount);
    }

    AddExtensions(physicalDevice, createInfo);
    EnableFeatures(physicalDevice, createInfo);
}

void DLSSG_Vk::OnDeviceCreated(VkDevice device)
{
    IFGFeature_Vk::OnDeviceCreated(device);

    for (auto& request : _gameQueueRequests)
    {
        for (uint32_t index = 0; index < request.queues.size(); index++)
            vkGetDeviceQueue(device, request.family, index, &request.queues[index]);

        for (uint32_t index = 0; index < request.queues.size(); index++)
            LOG_INFO("Game Vulkan queue family {}, index {}, handle {}", request.family, index,
                     static_cast<void*>(request.queues[index]));
    }

    for (size_t i = 0; i < _extraQueues.size(); i++)
    {
        const auto& queue = _extraQueues[i];
        LOG_INFO("Reserved Vulkan queue {} handle {} (family {}, index {})", i, static_cast<void*>(queue.queue),
                 queue.family, queue.index);
    }
}

void DLSSG_Vk::LogDiagnosticPresentQueue(VkQueue queue)
{
    if (queue == VK_NULL_HANDLE || _reportedPresentQueue)
        return;

    for (const auto& request : _gameQueueRequests)
    {
        for (uint32_t index = 0; index < request.queues.size(); index++)
        {
            if (request.queues[index] == queue)
            {
                LOG_INFO("First Vulkan DLSSG game Present queue {} matches game queue family {}, index {}; "
                         "Streamline registration uses reserved queue families {}/{} and {}/{}",
                         static_cast<void*>(queue), request.family, index,
                         _graphicsQueueCount > 0 ? _extraQueues[0].family : _gameQueueFamily,
                         _graphicsQueueCount > 0 ? _extraQueues[0].index : 0,
                         _computeQueueCount > 0 ? _extraQueues[_graphicsQueueCount].family : _gameQueueFamily,
                         _computeQueueCount > 0 ? _extraQueues[_graphicsQueueCount].index : 0);
                _reportedPresentQueue = true;
                return;
            }
        }
    }

    for (const auto& reserved : _extraQueues)
    {
        if (reserved.queue == queue)
        {
            LOG_INFO("First Vulkan DLSSG Present queue {} matches a reserved Streamline queue family {}, index {}",
                     static_cast<void*>(queue), reserved.family, reserved.index);
            _reportedPresentQueue = true;
            return;
        }
    }

    if (!_reportedUnknownPresentQueue)
    {
        _reportedUnknownPresentQueue = true;
        LOG_WARN("Vulkan DLSSG Present queue {} doesn't match a game-requested or Streamline-reserved queue; "
                 "Streamline registration uses reserved queue families {}/{} and {}/{}",
                 static_cast<void*>(queue), _graphicsQueueCount > 0 ? _extraQueues[0].family : _gameQueueFamily,
                 _graphicsQueueCount > 0 ? _extraQueues[0].index : 0,
                 _computeQueueCount > 0 ? _extraQueues[_graphicsQueueCount].family : _gameQueueFamily,
                 _computeQueueCount > 0 ? _extraQueues[_graphicsQueueCount].index : 0);
        _reportedPresentQueue = true;
    }
}

void DLSSG_Vk::AddExtensions(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo)
{
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, available.data());

    _deviceExtensions.assign(createInfo.ppEnabledExtensionNames,
                             createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount);

    for (const auto& name : _requiredExtensions)
    {
        if (std::ranges::any_of(_deviceExtensions, [&](const char* enabled) { return name == enabled; }))
            continue;

        if (std::ranges::none_of(available,
                                 [&](const VkExtensionProperties& ext) { return name == ext.extensionName; }))
        {
            LOG_WARN("Device extension {} isn't supported", name);
            continue;
        }

        LOG_INFO("Adding device extension: {}", name);
        _deviceExtensions.push_back(name.c_str());
    }

    createInfo.enabledExtensionCount = (uint32_t) _deviceExtensions.size();
    createInfo.ppEnabledExtensionNames = _deviceExtensions.data();
}

void DLSSG_Vk::EnableFeatures(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo)
{
    auto toNames = [](const std::vector<std::string>& features)
    {
        std::vector<const char*> names;

        for (const auto& feature : features)
            names.push_back(feature.c_str());

        return names;
    };

    auto names12 = toNames(_requiredFeatures12);
    auto names13 = toNames(_requiredFeatures13);
    auto required12 = sl::getVkPhysicalDeviceVulkan12Features((uint32_t) names12.size(), names12.data());
    auto required13 = sl::getVkPhysicalDeviceVulkan13Features((uint32_t) names13.size(), names13.data());

    VkPhysicalDeviceVulkan13Features supported13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features supported12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                   &supported13 };
    VkPhysicalDeviceFeatures2 supported { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &supported12 };
    vkGetPhysicalDeviceFeatures2(physicalDevice, &supported);

    bool merged12 = false;
    bool merged13 = false;

    // TODO: only the game's own Vulkan 1.2/1.3 feature structs get Streamline's features, games chaining the per
    // feature structs instead would need them added the way Streamline's vkCreateDevice does
    for (auto next = (VkBaseOutStructure*) createInfo.pNext; next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
        {
            sl::getMergedSupportedVkPhysicalDeviceVulkanFeatures(next, (VkBaseOutStructure*) &required12,
                                                                 (VkBaseOutStructure*) &supported12);
            merged12 = true;
        }
        else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
        {
            sl::getMergedSupportedVkPhysicalDeviceVulkanFeatures(next, (VkBaseOutStructure*) &required13,
                                                                 (VkBaseOutStructure*) &supported13);
            merged13 = true;
        }
    }

    auto join = [](const std::vector<std::string>& names)
    {
        std::string result;

        for (const auto& name : names)
            result += (result.empty() ? "" : ", ") + name;

        return result;
    };

    if (!merged12)
        LOG_WARN("No Vulkan 1.2 features from the game, Streamline's aren't enabled: {}", join(_requiredFeatures12));

    if (!merged13 && !_requiredFeatures13.empty())
        LOG_WARN("No Vulkan 1.3 features from the game, Streamline's aren't enabled: {}", join(_requiredFeatures13));
}

bool DLSSG_Vk::SetupStreamline(VkDevice device)
{
    // Streamline takes one device for the process' lifetime, the last created one has the queues reserved
    if (_slDevice != VK_NULL_HANDLE || device != _device)
        return device == _slDevice;

    auto getProc = StreamlineProxy::VkGetDeviceProcAddr();

    if (getProc == nullptr || State::Instance().VulkanInstance == VK_NULL_HANDLE)
    {
        LOG_ERROR("Missing sl.interposer.dll's vkGetDeviceProcAddr or the game's VkInstance");
        return false;
    }

    // Streamline uses its queues of a kind as consecutive ones of one family. Sharing the game's instead breaks, its
    // DLSSG submits to them from its own threads.
    auto hasQueues = [&](uint32_t first, uint32_t count)
    {
        for (uint32_t i = first; i < first + count; i++)
        {
            auto& queue = _extraQueues[i];

            if (queue.queue == VK_NULL_HANDLE || queue.family != _extraQueues[first].family ||
                queue.index != _extraQueues[first].index + (i - first))
            {
                return false;
            }
        }

        return true;
    };

    if (!hasQueues(0, _graphicsQueueCount) || !hasQueues(_graphicsQueueCount, _computeQueueCount))
    {
        LOG_ERROR(
            "DLSSG needs {} graphics and {} compute queues next to the game's, the GPU driver doesn't have enough "
            "free ones (RADV for example), DLSSG is disabled",
            _graphicsQueueCount, _computeQueueCount);
        return false;
    }

    auto queueStart = [&](uint32_t first, uint32_t count)
    {
        return count > 0 ? std::pair { _extraQueues[first].family, _extraQueues[first].index }
                         : std::pair { _gameQueueFamily, 0u };
    };

    sl::VulkanInfo info {};
    info.device = _device;
    info.instance = State::Instance().VulkanInstance;
    info.physicalDevice = _physicalDevice;
    std::tie(info.graphicsQueueFamily, info.graphicsQueueIndex) = queueStart(0, _graphicsQueueCount);
    std::tie(info.computeQueueFamily, info.computeQueueIndex) = queueStart(_graphicsQueueCount, _computeQueueCount);

    LOG_INFO("Streamline's graphics queue: {}/{}, compute queue: {}/{}", info.graphicsQueueFamily,
             info.graphicsQueueIndex, info.computeQueueFamily, info.computeQueueIndex);

    const auto registeredGraphicsQueue = _graphicsQueueCount > 0 ? _extraQueues[0].queue : _gameQueue;
    const auto registeredComputeQueue = _computeQueueCount > 0 ? _extraQueues[_graphicsQueueCount].queue : _gameQueue;
    LOG_INFO("Streamline queue registration handles: graphics {}, compute {}; graphics compute fallback {}",
             static_cast<void*>(registeredGraphicsQueue), static_cast<void*>(registeredComputeQueue),
             _graphicsQueueComputeFallback);

    if (!StreamlineProxy::SetVulkanInfo(info))
        return false;

    _sl.createSwapchain = (PFN_vkCreateSwapchainKHR) getProc(_device, "vkCreateSwapchainKHR");
    _sl.destroySwapchain = (PFN_vkDestroySwapchainKHR) getProc(_device, "vkDestroySwapchainKHR");
    _sl.getSwapchainImages = (PFN_vkGetSwapchainImagesKHR) getProc(_device, "vkGetSwapchainImagesKHR");
    _sl.acquireNextImage = (PFN_vkAcquireNextImageKHR) getProc(_device, "vkAcquireNextImageKHR");
    _sl.queuePresent = (PFN_vkQueuePresentKHR) getProc(_device, "vkQueuePresentKHR");
    _sl.setHdrMetadata = (PFN_vkSetHdrMetadataEXT) getProc(_device, "vkSetHdrMetadataEXT");

    _slDevice = _device;
    return true;
}

// Streamline's DLSSG finds a swapchain's window through the surfaces it saw being created. The game's are older than
// Streamline's setup, so Streamline gets them again from its vkCreateWin32SurfaceKHR, which the hooks answer with them.
void DLSSG_Vk::ShowSurface(VkSurfaceKHR surface)
{
    auto createSurface = (PFN_vkCreateWin32SurfaceKHR) KernelBaseProxy::GetProcAddress_()(StreamlineProxy::Module(),
                                                                                          "vkCreateWin32SurfaceKHR");

    VkWin32SurfaceCreateInfoKHR info { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    info.hinstance = GetModuleHandleW(nullptr);
    info.hwnd = VulkanHooks::SurfaceWindow(surface);

    if (createSurface == nullptr || info.hwnd == nullptr)
    {
        LOG_WARN("Can't show the swapchain's surface to Streamline");
        return;
    }

    auto instance = State::Instance().VulkanInstance;
    VkSurfaceKHR shown = VK_NULL_HANDLE;

    VulkanHooks::existingSurface = surface;
    createSurface(instance, &info, nullptr, &shown);
    VulkanHooks::existingSurface = VK_NULL_HANDLE;

    // The driver made a new one, Streamline didn't go through the hooks
    if (shown != surface && shown != VK_NULL_HANDLE)
    {
        LOG_WARN("Streamline got a new surface instead of the game's");
        vkDestroySurfaceKHR(instance, shown, nullptr);
    }
}

bool DLSSG_Vk::CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                               const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    if (!SetupStreamline(device))
    {
        LOG_WARN("Streamline isn't set up for this device");
        return false;
    }

    StreamlineProxy::SetFeatureLoaded()(sl::kFeatureDLSS_G, true);

    ShowSurface(pCreateInfo->surface);

    auto result = _sl.createSwapchain(device, pCreateInfo, pAllocator, pSwapchain);

    if (result != VK_SUCCESS)
    {
        LOG_ERROR("Streamline's vkCreateSwapchainKHR error: {}", magic_enum::enum_name(result));
        return false;
    }

    QueryState();

    // Streamline knows only the images it asked for, numFramesToGenerateMax + 1, an acquired one past them crashes
    // its present
    uint32_t imageCount = 0;
    auto getImages = (PFN_vkGetSwapchainImagesKHR) VulkanHooks::OriginalSwapchainFunction("vkGetSwapchainImagesKHR");
    const uint32_t streamlineImageCount = (uint32_t) _streamlineMaxInterpolationCount + 1;

    if (getImages != nullptr && getImages(device, *pSwapchain, &imageCount, nullptr) == VK_SUCCESS &&
        imageCount > streamlineImageCount)
    {
        LOG_ERROR("The driver or a Vulkan layer made {} swapchain images, Streamline expects {}, DLSSG will likely "
                  "crash",
                  imageCount, streamlineImageCount);
    }

    _slSwapchains.insert(*pSwapchain);
    _swapchain = *pSwapchain;
    _swapchainFormat = pCreateInfo->imageFormat;
    _swapchainExtent = pCreateInfo->imageExtent;

    return true;
}

bool DLSSG_Vk::DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    // Streamline keeps data for all the swapchains it created, the replaced ones included
    if (device != _slDevice || _sl.destroySwapchain == nullptr || _slSwapchains.erase(swapchain) == 0)
        return false;

    if (swapchain == _swapchain)
    {
        Deactivate();
        _swapchain = VK_NULL_HANDLE;
    }

    _sl.destroySwapchain(device, swapchain, pAllocator);
    return true;
}

VkResult DLSSG_Vk::GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                      VkImage* pSwapchainImages)
{
    return _sl.getSwapchainImages(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

VkResult DLSSG_Vk::AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore,
                                    VkFence fence, uint32_t* pImageIndex)
{
    return _sl.acquireNextImage(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

VkResult DLSSG_Vk::QueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    _diagnosticPresentCount++;
    LogDiagnosticPresentQueue(queue);

    if (_diagnosticTransitionEndPresent > _diagnosticPresentCount &&
        _diagnosticPresentCount - _diagnosticSamplePresent >= 60)
    {
        LOG_INFO("Vulkan DLSSG multiplier transition interval: {} real game Presents since diagnostic sample "
                 "(present count {}, frame {})",
                 _diagnosticPresentCount - _diagnosticSamplePresent, _diagnosticPresentCount, FrameCount());
        _diagnosticSamplePresent = _diagnosticPresentCount;
    }
    else if (_diagnosticTransitionEndPresent != 0 && _diagnosticPresentCount >= _diagnosticTransitionEndPresent)
    {
        _diagnosticTransitionEndPresent = 0;
    }

    auto& state = State::Instance();
    const bool active = IsActive() && !IsPaused();

    state.SetDlssgDetectedInterpolationCount(active ? GetInterpolatedFrameCount() : 0);

    // The game's Vulkan Reflex markers don't reach this Streamline, DLSSG paces the generated frames with these
    sl::FrameToken* token = nullptr;
    auto frameId = (uint32_t) FrameCount();
    const bool marked = active && StreamlineProxy::GetNewFrameToken()(token, &frameId) == sl::Result::eOk;

    ScopedOptiScalerReflex optiScalerCall {};

    if (marked)
        StreamlineProxy::PCLSetMarker()(sl::PCLMarker::ePresentStart, *token);

    auto result = _sl.queuePresent(queue, pPresentInfo);

    if (marked)
    {
        StreamlineProxy::PCLSetMarker()(sl::PCLMarker::ePresentEnd, *token);
        StreamlineProxy::ReflexSleep()(*token);
    }

    if (result != VK_SUCCESS)
        LOG_ERROR("Streamline vkQueuePresentKHR failed: {}", magic_enum::enum_name(result));

    return result;
}

void DLSSG_Vk::SetHdrMetadata(VkDevice device, VkSwapchainKHR swapchain, const VkHdrMetadataEXT* pMetadata)
{
    if (_sl.setHdrMetadata != nullptr)
        _sl.setHdrMetadata(device, 1, &swapchain, pMetadata);
}

void DLSSG_Vk::EvaluateState(FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    auto& state = State::Instance();
    _constants = fgConstants;

    if (_swapchain == VK_NULL_HANDLE || state.isShuttingDown)
        return;

    if (!Config::Instance()->IsFGEnabled() || state.fgChanged)
        Deactivate();

    if (state.fgChanged)
    {
        LOG_INFO("Vulkan DLSSG consuming FG reset at frame {}, active {}, paused {}", FrameCount(), IsActive(),
                 IsPaused());
        state.fgChanged = false;
        UpdateTarget();

        if (!_liveCountFallbackPending)
            state.vulkanDlssgLiveCountChange = false;
    }

    state.scChanged = false;
}

bool DLSSG_Vk::Present()
{
    OwnedLockGuard lock(Mutex, 2);

    // Game stopped sending new frames, menus and such
    if ((_fgFramePresentId - _lastFGFramePresentId) > 3 && IsActive() && !_waitingNewFrameData)
    {
        LOG_DEBUG("Pausing FG");
        Deactivate();
        _waitingNewFrameData = true;
        return false;
    }

    _fgFramePresentId++;

    return Dispatch();
}

bool DLSSG_Vk::Dispatch()
{
    UINT64 willDispatchFrame = 0;
    auto fIndex = GetDispatchIndex(willDispatchFrame);

    if (fIndex < 0 || !IsActive() || IsPaused())
        return false;

    auto velocity = GetResource(FG_ResourceType::Velocity, fIndex);

    if (!velocity || !HasResource(FG_ResourceType::Depth, fIndex))
    {
        LOG_WARN("Depth or Velocity is not ready, skipping");
        return false;
    }

    const auto previousCount = _framesToInterpolate;
    auto& state = State::Instance();
    const bool liveCountChange = state.vulkanDlssgLiveCountChange;
    const bool fallbackAttempt = _liveCountFallbackPending;
    if (liveCountChange)
        LOG_INFO("Vulkan DLSSG live fixed-count edit requested at frame {}", FrameCount());

    const bool optionsAccepted = SetOptions(false);
    const bool countChanged = _framesToInterpolate != previousCount;
    if (liveCountChange)
        state.vulkanDlssgLiveCountChange = false;

    if (liveCountChange && countChanged && !fallbackAttempt)
    {
        if (optionsAccepted)
        {
            LOG_INFO("Vulkan DLSSG multiplier options accepted {} -> {} at frame {}, active {}, paused {}; "
                     "SL GetState output counters are not sampled because the API is not thread-safe",
                     previousCount, _framesToInterpolate, FrameCount(), IsActive(), IsPaused());
        }
        else
        {
            const auto submittedCount = _framesToInterpolate;
            _framesToInterpolate = previousCount;
            _liveCountFallbackPending = true;
            state.fgChanged = true;
            LOG_ERROR("Vulkan DLSSG multiplier options rejected {} -> {} at frame {}; preserving the requested "
                      "count and scheduling one safe restart fallback",
                      previousCount, submittedCount, FrameCount());

            return false;
        }
    }

    if (fallbackAttempt)
    {
        _liveCountFallbackPending = false;
        if (!optionsAccepted)
        {
            const auto rejectedCount = _framesToInterpolate;
            _framesToInterpolate = previousCount;
            Config::Instance()->FGDLSSGInterpolationCount = previousCount;

            const bool restored = SetOptions(false);
            if (!restored)
            {
                LOG_ERROR("Vulkan DLSSG restart fallback rejected {} and restoration of accepted count {} failed; "
                          "disabling frame generation",
                          rejectedCount, previousCount);
                Config::Instance()->FGEnabled = false;
                Deactivate();
                return false;
            }

            LOG_WARN("Vulkan DLSSG restart fallback rejected {} at frame {}; restored accepted count {} without "
                     "another reset",
                     rejectedCount, FrameCount(), previousCount);
            return false;
        }

        LOG_INFO("Vulkan DLSSG restart fallback accepted requested count {} at frame {}", _framesToInterpolate,
                 FrameCount());
    }

    if (countChanged && optionsAccepted)
    {
        _diagnosticSamplePresent = _diagnosticPresentCount;
        _diagnosticTransitionEndPresent = _diagnosticPresentCount + 600;
    }

    if (!SetConstants(fIndex, (uint32_t) willDispatchFrame, velocity->width, velocity->height))
        return false;

    return TagResources(fIndex);
}

// All tagged as valid until present, the ones only valid at the time the input got them are in our copies
bool DLSSG_Vk::TagResources(int fIndex)
{
    static const std::pair<FG_ResourceType, sl::BufferType> tagTypes[] = {
        { FG_ResourceType::Depth, sl::kBufferTypeDepth },
        { FG_ResourceType::Velocity, sl::kBufferTypeMotionVectors },
        { FG_ResourceType::HudlessColor, sl::kBufferTypeHUDLessColor },
        { FG_ResourceType::UIColor, sl::kBufferTypeUIColorAndAlpha },
    };

    for (auto [type, bufferType] : tagTypes)
    {
        auto resource = GetResource(type, fIndex);

        if (!resource)
            continue;

        if (resource->view == VK_NULL_HANDLE)
        {
            LOG_WARN("{} has no image view, not tagging it", magic_enum::enum_name(type));
            continue;
        }

        sl::Resource slResource { sl::ResourceType::eTex2d, (void*) resource->image, nullptr, (void*) resource->view,
                                  (uint32_t) resource->layout };
        slResource.width = resource->imageWidth;
        slResource.height = resource->imageHeight;
        slResource.nativeFormat = resource->format;
        slResource.mipLevels = 1;
        slResource.arrayLayers = 1;
        slResource.flags = 0;
        slResource.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

        sl::Extent extent {};
        extent.width = resource->width;
        extent.height = resource->height;

        sl::ResourceTag tag { &slResource, bufferType, sl::ResourceLifecycle::eValidUntilPresent, &extent };

        auto result = StreamlineProxy::SetTagForFrame()(*_frameToken, _viewport, &tag, 1, nullptr);

        if (result != sl::Result::eOk)
        {
            LOG_ERROR("SetTagForFrame error for {}: {}", magic_enum::enum_name(type), magic_enum::enum_name(result));
            PauseAfterError();
            return false;
        }
    }

    return true;
}

VkImageLayout DLSSG_Vk::InputCopyLayout() const { return Nvngx_FG::vkInputLayout(); }

void DLSSG_Vk::DestroyFGContext() { Disable(); }

// The swapchain goes with the game's vkDestroySwapchainKHR
bool DLSSG_Vk::ReleaseSwapchain(HWND hwnd)
{
    Disable();
    return true;
}

bool DLSSG_Vk::Shutdown()
{
    Disable();

    if (State::Instance().isShuttingDown && StreamlineProxy::Shutdown() != nullptr)
        StreamlineProxy::Shutdown()();

    return true;
}
