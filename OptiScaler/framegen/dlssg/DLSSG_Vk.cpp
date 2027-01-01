#include "pch.h"
#include "DLSSG_Vk.h"

#include <State.h>
#include <hooks/Reflex_Hooks.h>
#include <hooks/Vulkan_Hooks.h>
#include <hooks/FG_Hooks.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <misc/DeferredRelease.h>

#include <magic_enum.hpp>

DLSSG_Vk::DLSSG_Vk() : IFGFeature_Vk(), DLSSG_Common(), IFGFeature()
{
    // Streamline's own, its vkCreateDevice adds them for any feature
    _requiredExtensions = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
    _requiredFeatures12 = { "timelineSemaphore", "descriptorIndexing" };

    for (auto feature : { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL })
    {
        sl::FeatureRequirements requirements {};
        if (StreamlineProxy::Call(StreamlineProxy::GetFeatureRequirements(), feature, requirements) != sl::Result::eOk)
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

DLSSG_Vk::~DLSSG_Vk()
{
    Shutdown();

    if (_device != VK_NULL_HANDLE)
    {
        WaitForCommandBuffers();
        DestroyPresentCopies();
    }
}

bool DLSSG_Vk::InitStreamline()
{
    FGHooks::ReleaseKeptFGSwapchain();
    return StreamlineProxy::InitWithVulkan();
}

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
    // It's shut down with the previous device
    if (!InitStreamline())
        LOG_ERROR("Can't init Streamline for the new device, DLSSG won't be available");

    // Some drivers have a single graphics queue, which the game takes. A compute queue that can present stands in for
    // it, FFX presents its generated frames from one too.
    if (!HasFreeGraphicsQueue(physicalDevice, createInfo))
    {
        LOG_INFO("No free graphics queue, Streamline's graphics queues are compute ones");

        for (uint32_t i = 0; i < _graphicsQueueCount; i++)
            _extraQueues[i].flags = VK_QUEUE_COMPUTE_BIT;
    }

    IFGFeature_Vk::PrepareDevice(physicalDevice, createInfo);
    AddExtensions(physicalDevice, createInfo);
    EnableFeatures(physicalDevice, createInfo);
}

void DLSSG_Vk::OnDeviceDestroyed()
{
    Disable();

    if (_slDevice == _device)
    {
        StreamlineProxy::Release();

        _sl = {};
        _slDevice = VK_NULL_HANDLE;
        _slSwapchains.clear();
        _frameToken = nullptr;

        // The fence was Streamline's and went with it, Disable waited for what DLSSG still read
        std::scoped_lock lock(_inputsMutex);
        _inputsFence = VK_NULL_HANDLE;
        _inputsFenceValid = false;
        std::ranges::fill(_slotInputsValue, 0);
        _lastInputsValue = 0;
        _probePresents = 0;
        _probeAdvances = 0;
        _probeValue = 0;
    }

    _waitSemaphores = nullptr;
    _getSemaphoreCounterValue = nullptr;
    _presentQueue = VK_NULL_HANDLE;
    _copySubmitIndex = -1;
    _taggedIndex = -1;

    WaitForCommandBuffers();
    DestroyPresentCopies();

    IFGFeature_Vk::OnDeviceDestroyed();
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
    // Streamline takes one device until it's shut down, the last created one has the queues reserved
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

    if (!StreamlineProxy::SetVulkanInfo(info))
        return false;

    _sl.createSwapchain = (PFN_vkCreateSwapchainKHR) StreamlineProxy::Call(getProc, _device, "vkCreateSwapchainKHR");
    _sl.destroySwapchain = (PFN_vkDestroySwapchainKHR) StreamlineProxy::Call(getProc, _device, "vkDestroySwapchainKHR");
    _sl.getSwapchainImages =
        (PFN_vkGetSwapchainImagesKHR) StreamlineProxy::Call(getProc, _device, "vkGetSwapchainImagesKHR");
    _sl.acquireNextImage = (PFN_vkAcquireNextImageKHR) StreamlineProxy::Call(getProc, _device, "vkAcquireNextImageKHR");
    _sl.queuePresent = (PFN_vkQueuePresentKHR) StreamlineProxy::Call(getProc, _device, "vkQueuePresentKHR");
    _sl.setHdrMetadata = (PFN_vkSetHdrMetadataEXT) StreamlineProxy::Call(getProc, _device, "vkSetHdrMetadataEXT");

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
    StreamlineProxy::Call(createSurface, instance, &info, nullptr, &shown);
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

    if (!StreamlineProxy::SetOwnFeatureLoaded(sl::kFeatureDLSS_G, true))
        return false;

    ShowSurface(pCreateInfo->surface);

    auto result = StreamlineProxy::Call(_sl.createSwapchain, device, pCreateInfo, pAllocator, pSwapchain);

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
    _window = VulkanHooks::SurfaceWindow(pCreateInfo->surface);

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

    StreamlineProxy::Call(_sl.destroySwapchain, device, swapchain, pAllocator);
    return true;
}

VkResult DLSSG_Vk::GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                      VkImage* pSwapchainImages)
{
    return StreamlineProxy::Call(_sl.getSwapchainImages, device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

VkResult DLSSG_Vk::AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore,
                                    VkFence fence, uint32_t* pImageIndex)
{
    return StreamlineProxy::Call(_sl.acquireNextImage, device, swapchain, timeout, semaphore, fence, pImageIndex);
}

VkResult DLSSG_Vk::QueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    _presentQueue = queue;

    // The copies of the game's own inputs Dispatch recorded, the present waits for them
    VkPresentInfoKHR presentInfo = *pPresentInfo;
    const int copyIndex = SubmitInputCopies(queue, presentInfo);

    auto& state = State::Instance();
    const bool active = IsActive() && !IsPaused();

    state.SetDlssgDetectedInterpolationCount(active ? GetInterpolatedFrameCount() : 0);

    // The game's Vulkan Reflex markers don't reach this Streamline, DLSSG paces the generated frames with these
    sl::FrameToken* token = nullptr;
    auto frameId = (uint32_t) FrameCount();
    const bool marked =
        active && StreamlineProxy::Call(StreamlineProxy::GetNewFrameToken(), token, &frameId) == sl::Result::eOk;

    ScopedOptiScalerReflex optiScalerCall {};

    if (marked)
        StreamlineProxy::Call(StreamlineProxy::PCLSetMarker(), sl::PCLMarker::ePresentStart, *token);

    auto result = StreamlineProxy::Call(_sl.queuePresent, queue, &presentInfo);

    // Its wait didn't happen when the present wasn't enqueued, signaled it can't be signaled again
    if (copyIndex >= 0 && result < 0 && result != VK_ERROR_OUT_OF_DATE_KHR)
    {
        DeferredRelease::Enqueue([device = _device, semaphore = _copied[copyIndex]]()
                                 { vkDestroySemaphore(device, semaphore, nullptr); }, (uint64_t) _device);
        _copied[copyIndex] = VK_NULL_HANDLE;
    }

    // The value for this frame's inputs, Streamline wants slDLSSGGetState on the present thread for it
    if (_taggedIndex >= 0)
    {
        if (_taggedNoClientQueues || Config::Instance()->FGOverlap.value_or_default() != FGOverlapMode::Off)
            RecordInputsFence(_taggedIndex, _taggedNoClientQueues);

        _taggedIndex = -1;
    }

    if (marked && result >= VK_SUCCESS)
    {
        StreamlineProxy::Call(StreamlineProxy::PCLSetMarker(), sl::PCLMarker::ePresentEnd, *token);
        StreamlineProxy::Call(StreamlineProxy::ReflexSleep(), *token);
    }

    return result;
}

void DLSSG_Vk::SetHdrMetadata(VkDevice device, VkSwapchainKHR swapchain, const VkHdrMetadataEXT* pMetadata)
{
    if (_sl.setHdrMetadata != nullptr)
        StreamlineProxy::Call(_sl.setHdrMetadata, device, 1, &swapchain, pMetadata);
}

void DLSSG_Vk::EvaluateState(FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    auto& state = State::Instance();
    _constants = fgConstants;

    if (_swapchain == VK_NULL_HANDLE || state.isShuttingDown)
        return;

    // A queue parallelism change waits for this restart, Activate picks the new mode
    if (_isActive && !state.fgChanged && Config::Instance()->IsFGEnabled())
    {
        if (const auto wanted = QueueParallelism(); wanted != _queueParallelism)
        {
            LOG_INFO("DLSSG queue parallelism {} -> {}, restarting FG", magic_enum::enum_name(_queueParallelism),
                     magic_enum::enum_name(wanted));
            state.fgChanged = true;
        }
    }

    // The upscaler input copies the coming frame's inputs into its slot right after this
    WaitForSlots({ (int) ((FrameCount() + 1) % BUFFER_COUNT) });

    if (!Config::Instance()->IsFGEnabled() || state.fgChanged)
        Deactivate();

    if (state.fgChanged)
    {
        state.fgChanged = false;
        UpdateTarget();

        // Any other restart starts the fallback over
        _countRestart = _countRestart == CountRestart::Requested ? CountRestart::Done : CountRestart::None;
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

static const std::pair<FG_ResourceType, sl::BufferType> tagTypes[] = {
    { FG_ResourceType::Depth, sl::kBufferTypeDepth },
    { FG_ResourceType::Velocity, sl::kBufferTypeMotionVectors },
    { FG_ResourceType::HudlessColor, sl::kBufferTypeHUDLessColor },
    { FG_ResourceType::UIColor, sl::kBufferTypeUIColorAndAlpha },
    { FG_ResourceType::Distortion, sl::kBufferTypeBidirectionalDistortionField },
};

// Queue parallelism (Config::FGOverlap not Off, DLSSGQueueParallelismMode::eBlockNoClientQueues). By default Streamline
// blocks the game's presenting queue until DLSSG is done with the frame. In this mode nothing blocks the game's queues,
// and Streamline wants a wait on DLSSGState::inputsProcessingCompletionFence, for the value read after a frame's
// present, before anything tagged for that frame is changed or destroyed. The game doesn't know about that. What it can
// change while DLSSG reads, and how each case is covered:
// - The game's own images, tagged valid until present (Streamline input with eValidUntilPresent, or a tag without a
//   command buffer): the game renders its next frame into them. CopyGameInputs copies them on the game's queue at the
//   present, after the present's wait semaphores, the present waits for the copies and they are tagged instead.
// - Our copies of inputs only valid when given (IFGFeature_Vk::SetResource, flipped and converted ones too, Hudfix's
//   hudless and UI): the game's command buffers write them again when their slot comes around, BUFFER_COUNT frames
//   later. Before that the CPU waits for the fence value of the slot's last frame: at every present for its own and the
//   next two slots (inputs recorded up to two frames ahead) and in EvaluateState for the slot the upscaler input fills
//   next. Those frames are presented frames ago, the waits are normally over at once.
// - Our present copies: written again at their slot's next present, after the same waits.
// - Copies recreated for another size or format: DeferredRelease destroys them 8 presents and 500 ms later, after the
//   waits of those presents.
// - Deactivate (menus, FG off, swapchain or context going away): WaitForTaggedInputs waits for the last value before
//   the game may destroy what was tagged.
// - The swapchain images DLSSG reads aren't tagged by us, Streamline's own acquire hands them back to the game.
// Anything that can't be covered (no fence, a fence that doesn't behave like a timeline semaphore, a wait that fails,
// the game presenting from another queue than the one the copies can go to) restarts FG in the blocking mode.
//
// Nvngx replacement providers (Nvngx_FG::VULKAN_EvaluateFeature_Impl): the evaluate's command buffers are Streamline's,
// on its queues beside the game's. They hold the HUD copy fixup writing DLSSG.HUDLess, DropDisabledInputs, the layout
// transitions of DLSSG.Depth, MVecs and HUDLess into the provider's layout and back (VkInputTransitions finds them
// through Nvngx_FG::vkInputTagged from TagResources) and the provider's evaluate. In this mode every tagged image is
// ours, so these writes and transitions touch nothing of the game's. They are part of DLSSG's processing of the inputs,
// which the fence covers, so a slot is only written again after them. Present copies are left in InputCopyLayout() like
// SetResource's copies, a provider switch finds them in the same layout.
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

    auto& state = State::Instance();
    _copiedInputs.fill(std::nullopt);

    if (NoClientQueues())
    {
        // The slot's own copies (present copies) are rewritten now, the next two slots' ones can be by the game while
        // it records the next frames
        WaitForSlots({ fIndex, fIndex + 1, fIndex + 2 });

        // Their own images would be read beside the game's next frame, this frame blocks again until the restart
        if (!CopyGameInputs(fIndex))
        {
            _queueParallelism = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
            state.fgChanged = true;
        }
    }

    // Refused options leave the previous ones in place, the frame still goes out with the count it had. Only the menu's
    // live count changes (custom providers) get the fallback, the game's own count isn't ours to restart for or revert.
    // A count lowered by a provider switch isn't the menu's either, reverting to the applied count would go over the
    // limit.
    // Dynamic MFG's counts aren't the menu's, reverting would put one in the Frame Gen setting.
    FollowProvider();
    const int appliedCount = _framesToInterpolate;
    const int targetCount = TargetCount();
    const bool countChange =
        appliedCount > 0 && targetCount != appliedCount && appliedCount <= _maxInterpolationCount &&
        state.activeFgNvngx == FGNvngxReplacement::Custom && !Nvngx_FG::SwitchPending() &&
        !Config::Instance()->FGFollowsGame() && !XeFG_DynamicMFG::DLSSGSettings(UsesOwnDynamicMode()).enabled;

    // Another fgChanged consumer can have restarted FG before EvaluateState saw the request
    if (_countRestart == CountRestart::Requested && !state.fgChanged)
        _countRestart = CountRestart::Done;

    if (SetOptions(false, _window))
    {
        _countRestart = CountRestart::None;
    }
    else if (countChange && _countRestart == CountRestart::None)
    {
        LOG_WARN("Interpolation count {} refused, restarting FG", targetCount);
        _countRestart = CountRestart::Requested;
        state.fgChanged = true;
    }
    else if (countChange && _countRestart == CountRestart::Done)
    {
        LOG_WARN("Interpolation count {} refused after a restart, back to {}", targetCount, appliedCount);
        Config::Instance()->FGDLSSGInterpolationCount = appliedCount;
        _countRestart = CountRestart::None;
    }

    if (!SetConstants(fIndex, (uint32_t) willDispatchFrame, velocity->width, velocity->height))
        return false;

    return TagResources(fIndex);
}

// All tagged as valid until present, the ones only valid at the time the input got them are in our copies
bool DLSSG_Vk::TagResources(int fIndex)
{
    for (auto [type, bufferType] : tagTypes)
    {
        auto resource = _copiedInputs[type].has_value() ? _copiedInputs[type] : GetResource(type, fIndex);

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
        extent.left = resource->left;
        extent.top = resource->top;
        extent.width = resource->width;
        extent.height = resource->height;

        sl::ResourceTag tag { &slResource, bufferType, sl::ResourceLifecycle::eValidUntilPresent, &extent };
        sl::PrecisionInfo precision(sl::PrecisionInfo::eLinearTransform, 0.0f, 1.0f);

        if (const auto& format = resource->distortion;
            format.has_value() && (format->scale != 1.0f || format->bias != 0.0f))
        {
            precision.scale = format->scale;
            precision.bias = format->bias;
            tag.next = &precision;
        }

        auto result =
            StreamlineProxy::Call(StreamlineProxy::SetTagForFrame(), *_frameToken, _viewport, &tag, 1, nullptr);

        if (result != sl::Result::eOk)
        {
            LOG_ERROR("SetTagForFrame error for {}: {}", magic_enum::enum_name(type), magic_enum::enum_name(result));
            PauseAfterError();
            return false;
        }

        // A provider switch in the evaluate can need them in another layout, it puts them back in this one
        if (type != FG_ResourceType::UIColor)
            Nvngx_FG::vkInputTagged(resource->image, resource->layout);
    }

    _taggedIndex = fIndex;
    _taggedNoClientQueues = NoClientQueues();

    return true;
}

bool DLSSG_Vk::IsOwnInput(const VkFGResource& resource, int fIndex) const
{
    return resource.validity == FG_ResourceValidity::ValidNow || OwnCopy(resource, fIndex) != nullptr;
}

bool DLSSG_Vk::CopyGameInputs(int fIndex)
{
    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
    const auto copyLayout = InputCopyLayout();
    std::string copied;

    auto fail = [&](const char* reason)
    {
        // Dropped unsubmitted, BeginCommandBuffer resets it
        if (cmdBuffer != VK_NULL_HANDLE)
            vkEndCommandBuffer(cmdBuffer);

        _copiedInputs.fill(std::nullopt);
        FailOverlap(reason);
        return false;
    };

    for (auto [type, bufferType] : tagTypes)
    {
        auto resource = GetResource(type, fIndex);

        if (!resource || IsOwnInput(*resource, fIndex))
            continue;

        // The command pool is of the game's queue family, which the queue of another present can't be told to be of
        if (_presentQueue != _gameQueue || _gameQueue == VK_NULL_HANDLE)
            return fail("the game presents from another queue than its first graphics one, its own images can't be "
                        "copied at the present");

        if (cmdBuffer == VK_NULL_HANDLE)
        {
            cmdBuffer = BeginCommandBuffer(fIndex);

            if (cmdBuffer == VK_NULL_HANDLE)
                return fail("no command buffer to copy the game's own images at the present");
        }

        if (!CopyImage(cmdBuffer, *resource, _presentCopies[fIndex][type], resource->format))
            return fail("the game's own images can't be copied at the present");

        const bool hasCopyLayout = type != FG_ResourceType::UIColor;

        if (hasCopyLayout && copyLayout != VK_IMAGE_LAYOUT_UNDEFINED && resource->layout != copyLayout)
        {
            ImageBarrier(cmdBuffer, resource->image, resource->format, resource->layout, copyLayout);
            resource->layout = copyLayout;
        }

        _copiedInputs[type] = resource;
        copied += (copied.empty() ? "" : ", ") + std::string(magic_enum::enum_name(type));
    }

    if (cmdBuffer != VK_NULL_HANDLE)
    {
        if (vkEndCommandBuffer(cmdBuffer) != VK_SUCCESS)
        {
            cmdBuffer = VK_NULL_HANDLE;
            return fail("vkEndCommandBuffer failed for the copies of the game's own images");
        }

        _copySubmitIndex = fIndex;
    }

    if (_presentCopying != !copied.empty())
    {
        _presentCopying = !copied.empty();

        if (_presentCopying)
            LOG_INFO("The game's own {} copied at the present, DLSSG reads the copies beside its next frame", copied);
        else
            LOG_INFO("No more game's own images to copy at the present");
    }

    return true;
}

int DLSSG_Vk::SubmitInputCopies(VkQueue queue, VkPresentInfoKHR& presentInfo)
{
    const int index = _copySubmitIndex;
    _copySubmitIndex = -1;

    if (index < 0)
        return -1;

    // Dispatch only records them for the game's queue, a game switching queues gets one frame of stale copies
    if (queue != _gameQueue)
    {
        FailOverlap("the game presents from another queue than its first graphics one, its own images can't be "
                    "copied at the present");
        return -1;
    }

    if (_copied[index] == VK_NULL_HANDLE)
    {
        VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

        if (vkCreateSemaphore(_device, &semaphoreInfo, nullptr, &_copied[index]) != VK_SUCCESS)
        {
            _copied[index] = VK_NULL_HANDLE;
            FailOverlap("vkCreateSemaphore failed for the copies of the game's own images");
            return -1;
        }
    }

    // After the game's frame like the present itself, which waits for the copies instead
    std::vector<VkPipelineStageFlags> waitStages(presentInfo.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.waitSemaphoreCount = presentInfo.waitSemaphoreCount;
    submitInfo.pWaitSemaphores = presentInfo.pWaitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages.data();
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &_commandBuffer[index];
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &_copied[index];

    vkResetFences(_device, 1, &_fence[index]);

    if (auto result = vkQueueSubmit(queue, 1, &submitInfo, _fence[index]); result != VK_SUCCESS)
    {
        LOG_ERROR("vkQueueSubmit error for the copies of the game's own images: {}", magic_enum::enum_name(result));

        // Never signaled now, BeginCommandBuffer makes a signaled one again
        vkDestroyFence(_device, _fence[index], nullptr);
        _fence[index] = VK_NULL_HANDLE;

        FailOverlap("the copies of the game's own images couldn't be submitted");
        return -1;
    }

    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &_copied[index];
    return index;
}

void DLSSG_Vk::RecordInputsFence(int fIndex, bool noClientQueues)
{
    sl::DLSSGState slState {};
    auto getState = StreamlineProxy::DLSSGGetState();

    if (getState == nullptr || StreamlineProxy::Call(getState, _viewport, slState, nullptr) != sl::Result::eOk)
    {
        if (noClientQueues)
            FailOverlap("slDLSSGGetState failed, the value to wait for is unknown");

        return;
    }

    // A void* in sl_dlss_g.h. Streamline's Vulkan fences are timeline semaphores (sl.common's createFence makes them
    // with vkCreateSemaphore and waits with vkWaitSemaphores), the probe below checks before any wait.
    const auto fence = (VkSemaphore) slState.inputsProcessingCompletionFence;
    const auto value = slState.lastPresentInputsProcessingCompletionFenceValue;

    std::scoped_lock lock(_inputsMutex);

    if (fence != _inputsFence)
    {
        LOG_INFO("Streamline's DLSSG inputs fence: {:X} -> {:X}", (size_t) _inputsFence, (size_t) fence);

        // The values of another fence mean nothing on this one, and the old one may be gone
        const bool pending = std::ranges::any_of(_slotInputsValue, [](uint64_t slotValue) { return slotValue != 0; });

        _inputsFence = fence;
        _inputsFenceValid = false;
        std::ranges::fill(_slotInputsValue, 0);
        _lastInputsValue = 0;
        _probePresents = 0;
        _probeAdvances = 0;
        _probeValue = 0;

        if (noClientQueues || pending)
            FailOverlapLocked("Streamline's inputs fence changed while its queues ran beside the game's");
    }

    if (!_inputsFenceValid)
    {
        _probePresents++;

        // Older sl.dlss_g.dll fills DLSSGState only up to version 2
        if (fence == VK_NULL_HANDLE)
        {
            if (_probePresents >= 60)
                FailOverlapLocked("Streamline gives no DLSSG inputs fence (sl.dlss_g.dll too old?)");

            return;
        }

        if (_probeValue != 0 && value > _probeValue)
            _probeAdvances++;

        _probeValue = value;

        if (_probeAdvances < 3)
        {
            if (_probePresents >= 120)
                FailOverlapLocked("the value of Streamline's DLSSG inputs fence doesn't advance");

            return;
        }

        if (_waitSemaphores == nullptr)
        {
            _waitSemaphores = (PFN_vkWaitSemaphores) VulkanHooks::GetDeviceProcAddr(_device, "vkWaitSemaphores");

            if (_waitSemaphores == nullptr)
                _waitSemaphores = (PFN_vkWaitSemaphores) VulkanHooks::GetDeviceProcAddr(_device, "vkWaitSemaphoresKHR");

            _getSemaphoreCounterValue =
                (PFN_vkGetSemaphoreCounterValue) VulkanHooks::GetDeviceProcAddr(_device, "vkGetSemaphoreCounterValue");

            if (_getSemaphoreCounterValue == nullptr)
                _getSemaphoreCounterValue = (PFN_vkGetSemaphoreCounterValue) VulkanHooks::GetDeviceProcAddr(
                    _device, "vkGetSemaphoreCounterValueKHR");
        }

        uint64_t counter = 0;

        if (_waitSemaphores == nullptr || _getSemaphoreCounterValue == nullptr)
        {
            FailOverlapLocked("no vkWaitSemaphores or vkGetSemaphoreCounterValue on the device");
            return;
        }

        if (auto result = _getSemaphoreCounterValue(_device, fence, &counter); result != VK_SUCCESS)
        {
            LOG_INFO("vkGetSemaphoreCounterValue on Streamline's DLSSG inputs fence: {}",
                     magic_enum::enum_name(result));
            FailOverlapLocked("Streamline's DLSSG inputs fence doesn't answer like a timeline semaphore");
            return;
        }

        _inputsFenceValid = true;
        LOG_INFO("Streamline's DLSSG inputs fence {:X}: last present's value {}, counter {}, the game's queues can run "
                 "beside DLSSG",
                 (size_t) fence, value, counter);

        return;
    }

    // Blocking frames: the presenting queue waited for DLSSG
    _slotInputsValue[fIndex] = noClientQueues ? value : 0;

    if (noClientQueues)
        _lastInputsValue = std::max(_lastInputsValue, value);
}

void DLSSG_Vk::WaitForSlots(std::initializer_list<int> slots)
{
    uint64_t value = 0;

    {
        std::scoped_lock lock(_inputsMutex);

        if (_inputsFence == VK_NULL_HANDLE)
            return;

        for (auto slot : slots)
            value = std::max(value, _slotInputsValue[slot % BUFFER_COUNT]);
    }

    WaitForInputsValue(value);
}

bool DLSSG_Vk::WaitForInputsValue(uint64_t value)
{
    VkSemaphore fence = VK_NULL_HANDLE;

    {
        std::scoped_lock lock(_inputsMutex);

        if (value == 0 || !_inputsFenceValid || _waitSemaphores == nullptr)
            return true;

        fence = _inputsFence;
    }

    VkSemaphoreWaitInfo waitInfo { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    waitInfo.semaphoreCount = 1;
    waitInfo.pSemaphores = &fence;
    waitInfo.pValues = &value;

    // DLSSG got these inputs frames ago, this long means it lost them
    if (auto result = _waitSemaphores(_device, &waitInfo, 500'000'000); result != VK_SUCCESS)
    {
        LOG_INFO("Waiting for Streamline's DLSSG inputs fence value {}: {}", value, magic_enum::enum_name(result));
        FailOverlap("waiting for Streamline's DLSSG inputs fence failed");
        return false;
    }

    return true;
}

void DLSSG_Vk::FailOverlapLocked(const char* reason)
{
    if (_overlapFailed)
        return;

    _overlapFailed = true;
    LOG_INFO("DLSSG back to blocking the game's presenting queue: {}", reason);
}

void DLSSG_Vk::FailOverlap(const char* reason)
{
    std::scoped_lock lock(_inputsMutex);
    FailOverlapLocked(reason);
}

sl::DLSSGQueueParallelismMode DLSSG_Vk::QueueParallelism()
{
    const bool wanted = Config::Instance()->FGOverlap.value_or_default() != FGOverlapMode::Off;

    std::scoped_lock lock(_inputsMutex);

    // Turning it off and on again tries again after a failure
    if (wanted != _overlapWanted)
    {
        _overlapWanted = wanted;

        if (!wanted)
            _overlapFailed = false;
    }

    // Starts blocking until the fence passed the probe in RecordInputsFence
    return wanted && !_overlapFailed && _inputsFenceValid ? sl::DLSSGQueueParallelismMode::eBlockNoClientQueues
                                                          : sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
}

void DLSSG_Vk::WaitForTaggedInputs()
{
    uint64_t value = 0;

    {
        std::scoped_lock lock(_inputsMutex);
        value = _lastInputsValue;
    }

    WaitForInputsValue(value);

    // A present recorded meanwhile keeps its value
    std::scoped_lock lock(_inputsMutex);

    for (auto& slotValue : _slotInputsValue)
    {
        if (slotValue <= value)
            slotValue = 0;
    }

    if (_lastInputsValue <= value)
        _lastInputsValue = 0;
}

void DLSSG_Vk::DestroyPresentCopies()
{
    for (auto& frameCopies : _presentCopies)
    {
        for (auto& copy : frameCopies)
            DestroyCopy(copy);
    }

    for (auto& semaphore : _copied)
    {
        if (semaphore != VK_NULL_HANDLE)
        {
            DeferredRelease::Enqueue([device = _device, semaphore]()
                                     { vkDestroySemaphore(device, semaphore, nullptr); }, (uint64_t) _device);
        }

        semaphore = VK_NULL_HANDLE;
    }

    _copiedInputs.fill(std::nullopt);
    _presentCopying = false;
}

// Streamline's feature can still run on the previous provider while a switch is pending
VkImageLayout DLSSG_Vk::InputCopyLayout() const { return Nvngx_FG::vkHandlesInputLayout(); }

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
        StreamlineProxy::Call(StreamlineProxy::Shutdown());

    return true;
}
