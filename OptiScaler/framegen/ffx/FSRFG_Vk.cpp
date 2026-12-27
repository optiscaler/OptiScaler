#include "pch.h"
#include "FSRFG_Vk.h"

#include <State.h>
#include <hooks/Vulkan_Hooks.h>
#include <fsr4/FSR4DriverProviderVk.h>
#include <misc/CustomVulkan.h>

#include <magic_enum.hpp>

#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>

static void fgLogCallback(uint32_t type, const wchar_t* message)
{
    auto message_str = wstring_to_string(std::wstring(message));

    if (type == FFX_API_MESSAGE_TYPE_ERROR)
        spdlog::error("FFX FG Callback: {}", message_str);
    else if (type == FFX_API_MESSAGE_TYPE_WARNING)
        spdlog::warn("FFX FG Callback: {}", message_str);
    else
        spdlog::debug("FFX FG Callback: {}", message_str);
}

static FfxApiResource GetFfxResource(const VkFGResource& resource, uint32_t state)
{
    FfxApiResourceDescription desc {};
    desc.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    desc.format = ffxApiGetSurfaceFormatVK(resource.format);
    desc.width = resource.imageWidth;
    desc.height = resource.imageHeight;
    desc.depth = 1;
    desc.mipCount = 1;
    desc.usage = FFX_API_RESOURCE_USAGE_READ_ONLY;

    if (ffxApiIsDepthFormat(resource.format))
        desc.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;

    return ffxApiGetResourceVK(resource.image, desc, state);
}

// Layouts that FFX can transition from, see getVKImageLayoutFromResourceState
static std::optional<uint32_t> GetFfxState(VkImageLayout layout)
{
    switch (layout)
    {
    case VK_IMAGE_LAYOUT_GENERAL:
        return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return FFX_API_RESOURCE_STATE_COMPUTE_READ;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return FFX_API_RESOURCE_STATE_RENDER_TARGET;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        return FFX_API_RESOURCE_STATE_COPY_SRC;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        return FFX_API_RESOURCE_STATE_COPY_DEST;
    default:
        return std::nullopt;
    }
}

// Reverse of GetFfxState, as FFX's getVKImageLayoutFromResourceState does it
VkImageLayout FSRFG_Vk::GetLayout(uint32_t state)
{
    switch (state)
    {
    case FFX_API_RESOURCE_STATE_COMPUTE_READ:
    case FFX_API_RESOURCE_STATE_PIXEL_READ:
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case FFX_API_RESOURCE_STATE_COPY_SRC:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case FFX_API_RESOURCE_STATE_COPY_DEST:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case FFX_API_RESOURCE_STATE_RENDER_TARGET:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case FFX_API_RESOURCE_STATE_PRESENT:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    default:
        return VK_IMAGE_LAYOUT_GENERAL;
    }
}

// Same as the DX12 FSR FG and Nvngx FG
static std::optional<float> HudCutoffThreshold()
{
    if (auto cutoff = Config::Instance()->FGHudCutoff.value_or_default(); cutoff > 0.0f)
        return cutoff / 10.0f;

    if (State::Instance().gameQuirks & GameQuirk::FSRFGHudlessMismatchFixup)
        return 0.03f;

    return std::nullopt;
}

static VkImageInfo GetImageInfo(VkImage image, VkImageView view, VkFormat format, uint32_t width, uint32_t height)
{
    return { view, image, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }, format, width, height };
}

static PFN_vkCreateImage o_FfxCreateImage = nullptr;

// HACK: Part of FSRFG_Vk::FfxFormat, the UNORM views it leads to need mutable images and FFX doesn't create them so.
// Applies to the storage images with an sRGB format that the FFX dll creates through its vkCreateImage import, which
// are the swapchain's replacement images and interpolation outputs. Everything else is passed through
static VkResult VKAPI_CALL FfxCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo,
                                          const VkAllocationCallbacks* pAllocator, VkImage* pImage)
{
    if (pCreateInfo == nullptr || !(pCreateInfo->usage & VK_IMAGE_USAGE_STORAGE_BIT) ||
        IFGFeature_Vk::WithoutSrgb(pCreateInfo->format) == pCreateInfo->format)
    {
        return o_FfxCreateImage(device, pCreateInfo, pAllocator, pImage);
    }

    // Drivers can keep the compression when they know the formats
    const VkFormat formats[] = { pCreateInfo->format, IFGFeature_Vk::WithoutSrgb(pCreateInfo->format) };

    VkImageFormatListCreateInfo formatList { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
    formatList.pNext = pCreateInfo->pNext;
    formatList.viewFormatCount = 2;
    formatList.pViewFormats = formats;

    auto createInfo = *pCreateInfo;
    createInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    createInfo.pNext = &formatList;

    return o_FfxCreateImage(device, &createInfo, pAllocator, pImage);
}

// HACK: FFX keeps the Vulkan objects of its UI composition, which is a part of every present even with FG off, and of
// its debug pacing lines in static variables. On another device it first destroys them using the old device, that
// crashes when the game has destroyed it already (e.g. Path of Exile 2 switching Vulkan -> DX12 -> Vulkan). It also
// never remembers the new device, so it would do that again on every present.
// Objects that the FFX dll creates straight into its static data are tracked through its imports. They are destroyed
// and cleared before their device is, together with the static device handles, so FFX starts over on the next one.
namespace FfxStaticObjects
{
struct Object
{
    VkDevice device = VK_NULL_HANDLE;
    const VkAllocationCallbacks* allocator = nullptr;
    void (*destroy)(VkDevice device, void* address, const VkAllocationCallbacks* allocator) = nullptr;
};

static std::mutex _mutex;
static std::unordered_set<HMODULE> _modules;
static std::unordered_map<void*, Object> _objects;

static void Track(void* address, const Object& object)
{
    MEMORY_BASIC_INFORMATION info {};
    if (VirtualQuery(address, &info, sizeof(info)) == 0)
        return;

    std::scoped_lock lock(_mutex);

    // Locals and heap objects are cleaned up by FFX
    if (_modules.contains((HMODULE) info.AllocationBase))
        _objects[address] = object;
}

// All of the tracked vkCreate* and vkAllocateMemory have the same parameters
template <typename CreateInfo, typename Handle, auto Destroy> struct Create
{
    inline static VkResult(VKAPI_PTR* original)(VkDevice, const CreateInfo*, const VkAllocationCallbacks*,
                                                Handle*) = nullptr;

    static void DestroyObject(VkDevice device, void* address, const VkAllocationCallbacks* allocator)
    {
        Destroy(device, *(Handle*) address, allocator);
    }

    static VkResult VKAPI_CALL Hook(VkDevice device, const CreateInfo* pCreateInfo,
                                    const VkAllocationCallbacks* pAllocator, Handle* pHandle)
    {
        auto result = original(device, pCreateInfo, pAllocator, pHandle);

        if (result == VK_SUCCESS)
        {
            Track(pHandle, { device, pAllocator, &DestroyObject });
        }

        return result;
    }
};

static PFN_vkCreateGraphicsPipelines o_CreateGraphicsPipelines = nullptr;
static PFN_vkAllocateDescriptorSets o_AllocateDescriptorSets = nullptr;

static VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice device, VkPipelineCache pipelineCache,
                                                   uint32_t createInfoCount,
                                                   const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                                   const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines)
{
    auto result =
        o_CreateGraphicsPipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);

    for (uint32_t i = 0; result == VK_SUCCESS && i < createInfoCount; i++)
    {
        Track(&pPipelines[i],
              { device, pAllocator, [](VkDevice device, void* address, const VkAllocationCallbacks* allocator)
                { vkDestroyPipeline(device, *(VkPipeline*) address, allocator); } });
    }

    return result;
}

static VkResult VKAPI_CALL AllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo,
                                                  VkDescriptorSet* pDescriptorSets)
{
    auto result = o_AllocateDescriptorSets(device, pAllocateInfo, pDescriptorSets);

    // Freed with their pool
    for (uint32_t i = 0; result == VK_SUCCESS && i < pAllocateInfo->descriptorSetCount; i++)
        Track(&pDescriptorSets[i], { device });

    return result;
}

struct Import
{
    const char* name;
    PVOID hook;
    PVOID* original;
};

template <typename T> static Import MakeImport(const char* name)
{
    return { name, (PVOID) &T::Hook, (PVOID*) &T::original };
}

static const Import _imports[] = {
    MakeImport<Create<VkDescriptorPoolCreateInfo, VkDescriptorPool, &vkDestroyDescriptorPool>>(
        "vkCreateDescriptorPool"),
    MakeImport<Create<VkDescriptorSetLayoutCreateInfo, VkDescriptorSetLayout, &vkDestroyDescriptorSetLayout>>(
        "vkCreateDescriptorSetLayout"),
    MakeImport<Create<VkPipelineLayoutCreateInfo, VkPipelineLayout, &vkDestroyPipelineLayout>>(
        "vkCreatePipelineLayout"),
    MakeImport<Create<VkRenderPassCreateInfo, VkRenderPass, &vkDestroyRenderPass>>("vkCreateRenderPass"),
    MakeImport<Create<VkImageViewCreateInfo, VkImageView, &vkDestroyImageView>>("vkCreateImageView"),
    MakeImport<Create<VkFramebufferCreateInfo, VkFramebuffer, &vkDestroyFramebuffer>>("vkCreateFramebuffer"),
    MakeImport<Create<VkBufferCreateInfo, VkBuffer, &vkDestroyBuffer>>("vkCreateBuffer"),
    MakeImport<Create<VkMemoryAllocateInfo, VkDeviceMemory, &vkFreeMemory>>("vkAllocateMemory"),
    { "vkCreateGraphicsPipelines", (PVOID) &CreateGraphicsPipelines, (PVOID*) &o_CreateGraphicsPipelines },
    { "vkAllocateDescriptorSets", (PVOID) &AllocateDescriptorSets, (PVOID*) &o_AllocateDescriptorSets },
};

// The device handles FFX compares against, it only takes a new one when they are null
static void ClearDeviceHandles(HMODULE module, VkDevice device)
{
    auto base = (std::byte*) module;
    auto ntHeaders = (PIMAGE_NT_HEADERS) (base + ((PIMAGE_DOS_HEADER) base)->e_lfanew);
    auto section = IMAGE_FIRST_SECTION(ntHeaders);

    for (WORD i = 0; i < ntHeaders->FileHeader.NumberOfSections; i++, section++)
    {
        if (!(section->Characteristics & IMAGE_SCN_MEM_WRITE))
            continue;

        std::span data((VkDevice*) (base + section->VirtualAddress), section->Misc.VirtualSize / sizeof(VkDevice));
        std::ranges::replace(data, device, (VkDevice) VK_NULL_HANDLE);
    }
}

// The swapchain has to be destroyed before, its threads use the objects
static void Release(VkDevice device)
{
    std::scoped_lock lock(_mutex);

    auto released = std::erase_if(_objects,
                                  [device](const auto& entry)
                                  {
                                      auto& [address, object] = entry;

                                      if (object.device != device)
                                          return false;

                                      // Null when FFX destroyed it itself
                                      if (object.destroy != nullptr && *(void**) address != nullptr)
                                          object.destroy(device, address, object.allocator);

                                      *(void**) address = nullptr;
                                      return true;
                                  });

    for (auto module : _modules)
        ClearDeviceHandles(module, device);

    LOG_DEBUG("Released {} static objects of FFX", released);
}
} // namespace FfxStaticObjects

// Redirects FFX's imports from vulkan-1.dll.
// Overlays like RTSS hook its swapchain functions and the driver's functions behind them, and don't expect the real
// swapchain created inside the game's swapchain call, or presents from FFX's threads on queues they never saw. The
// SDK's FFX calls the driver directly, the game's swapchain still goes through them.
static void RedirectVulkanImports(HMODULE ffxModule, bool driver)
{
    struct Context
    {
        bool driver = false;
        bool vulkanImports = false;
    };

    Context context { driver };

    {
        std::scoped_lock lock(FfxStaticObjects::_mutex);
        FfxStaticObjects::_modules.insert(ffxModule);
    }

    auto file = [](PVOID pContext, HMODULE, LPCSTR pszFile) -> BOOL
    {
        ((Context*) pContext)->vulkanImports = pszFile != nullptr && _stricmp(pszFile, "vulkan-1.dll") == 0;
        return TRUE;
    };

    auto func = [](PVOID pContext, DWORD, LPCSTR pszFunc, PVOID* ppvFunc) -> BOOL
    {
        auto context = (Context*) pContext;

        if (!context->vulkanImports || pszFunc == nullptr || ppvFunc == nullptr)
            return TRUE;

        PVOID hook = nullptr;
        PVOID* original = nullptr;

        if (auto tracked = std::ranges::find_if(FfxStaticObjects::_imports, [&](const FfxStaticObjects::Import& entry)
                                                { return std::strcmp(pszFunc, entry.name) == 0; });
            tracked != std::end(FfxStaticObjects::_imports))
        {
            hook = tracked->hook;
            original = tracked->original;
        }
        else if (!context->driver && std::strcmp(pszFunc, "vkCreateImage") == 0)
        {
            hook = (PVOID) &FfxCreateImage;
            original = (PVOID*) &o_FfxCreateImage;
        }
        else if (!context->driver)
        {
            hook = (PVOID) VulkanHooks::OriginalSwapchainFunction(pszFunc);
        }

        if (hook == nullptr || *ppvFunc == hook)
            return TRUE;

        DWORD oldProtect = 0;
        if (!VirtualProtect(ppvFunc, sizeof(PVOID), PAGE_READWRITE, &oldProtect))
        {
            LOG_WARN("Can't redirect FFX's {}", pszFunc);
            return TRUE;
        }

        if (original != nullptr)
            *original = *ppvFunc;

        *ppvFunc = hook;
        VirtualProtect(ppvFunc, sizeof(PVOID), oldProtect, &oldProtect);
        LOG_DEBUG("FFX's {} goes to {}", pszFunc, original != nullptr ? "Opti" : "the driver");

        return TRUE;
    };

    DetourEnumerateImportsEx(ffxModule, &context, file, func);
}

// The ones FFX's getRealSwapchainCreateInfo accepts
static size_t SwapchainExtensionSize(VkStructureType type)
{
    switch (type)
    {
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
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT:
        return sizeof(VkSwapchainPresentModesCreateInfoEXT);
    default:
        return 0;
    }
}

FSRFG_Vk::FSRFG_Vk() : IFGFeature_Vk(), IFGFeature()
{
    _extraQueues.resize(3);
    _extraQueues[PresentQueue].present = true;
    _extraQueues[AsyncComputeQueue].flags = VK_QUEUE_COMPUTE_BIT;
}

FSRFG_Vk::~FSRFG_Vk() { Shutdown(); }

bool FSRFG_Vk::CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                               const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    auto& presentQueue = _extraQueues[PresentQueue];
    auto& acquireQueue = _extraQueues[ImageAcquireQueue];
    auto& asyncQueue = _extraQueues[AsyncComputeQueue];

    if (device != _device || _gameQueue == VK_NULL_HANDLE || presentQueue.queue == VK_NULL_HANDLE ||
        acquireQueue.queue == VK_NULL_HANDLE)
    {
        LOG_WARN("Queues for the FG swapchain are missing");
        return false;
    }

    if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE && !OwnsSwapchain(pCreateInfo->oldSwapchain))
    {
        LOG_WARN("Old swapchain isn't an FG one");
        return false;
    }

    // FFX handles a single swapchain, taking another window's would destroy the one the game still renders to
    if (_swapchain != VK_NULL_HANDLE && pCreateInfo->surface != _surface)
    {
        LOG_INFO("Swapchain is for another surface, leaving it to the game");
        return false;
    }

    // Only one swapchain can exist for a window
    if (_swapchain != VK_NULL_HANDLE)
    {
        _retiredSwapchain = _swapchain;
        ReleaseSwapchainContext();
    }

    LOG_INFO("Format: {}, color space: {}, extent: {}x{}, images: {}, usage: {:X}, flags: {:X}, present mode: {}",
             (UINT) pCreateInfo->imageFormat, (UINT) pCreateInfo->imageColorSpace, pCreateInfo->imageExtent.width,
             pCreateInfo->imageExtent.height, pCreateInfo->minImageCount, (UINT) pCreateInfo->imageUsage,
             (UINT) pCreateInfo->flags, (UINT) pCreateInfo->presentMode);

    VkSwapchainCreateInfoKHR createInfo = *pCreateInfo;
    createInfo.oldSwapchain = VK_NULL_HANDLE;
    createInfo.pNext = nullptr;

    // FFX fails on extension structs its real swapchain doesn't take, like the low latency one
    std::vector<std::vector<std::byte>> extensions;

    for (auto next = (const VkBaseInStructure*) pCreateInfo->pNext; next != nullptr; next = next->pNext)
    {
        auto size = SwapchainExtensionSize(next->sType);

        if (size == 0)
        {
            LOG_DEBUG("Dropping swapchain extension struct: {}", (UINT) next->sType);
            continue;
        }

        auto& copy = extensions.emplace_back(size);
        std::memcpy(copy.data(), next, size);

        auto copyHeader = (VkBaseOutStructure*) copy.data();
        copyHeader->pNext = (VkBaseOutStructure*) createInfo.pNext;
        createInfo.pNext = copyHeader;
    }

    auto queueInfo = [&](const ExtraQueue& queue)
    {
        // FFX validates the family of an unused queue too
        return VkQueueInfoFFXAPI { queue.queue, queue.queue != VK_NULL_HANDLE ? queue.family : _gameQueueFamily,
                                   nullptr };
    };

    QueryVersions();
    _swapchainOutdated = false;
    _driverFgRejected = false;

    // ML FG only works with the swapchain of the same module, the version can't be switched without recreating it
    _ffxSwapchain = _custom != nullptr ? &_custom->module : FfxApiProxy::VkFfxModule_FG();

    if (_custom == nullptr && IsDriverVersionSelected())
    {
        if (FSR4DriverProviderVk::IsFgSupported(device, _physicalDevice, &VulkanHooks::GetDeviceProcAddr))
        {
            _ffxSwapchain = FSR4DriverProviderVk::FgSwapchainModule();
        }
        else
        {
            LOG_WARN("Driver provided FG is not supported on this device, using the SDK one");
            _driverFgRejected = true;
        }
    }

    if (_ffxSwapchain->CreateContext == nullptr)
    {
        LOG_WARN("No FFX swapchain provider");
        return false;
    }

    LOG_INFO("Using {} FG swapchain from {}", UsesDriver() ? "driver" : "SDK",
             Util::ModulePath(_ffxSwapchain->dll).filename().string());

    ffxCreateContextDescFrameGenerationSwapChainVersionVKV2 swapchainVersion {};
    swapchainVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VERSION_VK_V2;
    swapchainVersion.version = FFX_FGSWAPCHAIN_VERSION_VK_V2;

    ffxCreateContextDescFrameGenerationSwapChainVK desc {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;

    if (_ffxSwapchain->vkBackendV2)
        desc.header.pNext = &swapchainVersion.header;

    desc.physicalDevice = _physicalDevice;
    desc.device = device;
    desc.swapchain = &_swapchain;
    desc.allocator = const_cast<VkAllocationCallbacks*>(pAllocator);
    desc.createInfo = createInfo;
    desc.gameQueue = { _gameQueue, _gameQueueFamily, nullptr };
    desc.asyncComputeQueue = queueInfo(asyncQueue);
    desc.presentQueue = queueInfo(presentQueue);
    desc.imageAcquireQueue = queueInfo(acquireQueue);

    // A plugin's FG has no dll of its own to patch
    if (_ffxSwapchain->dll != nullptr)
        RedirectVulkanImports(_ffxSwapchain->dll, UsesDriver());

    if (!UsesDriver())
    {
        // Logs why the swapchain can't be created, SDK 2.x takes it without a context
        if (_ffxSwapchain->vkBackendV2)
        {
            ffxConfigureDescGlobalDebug1 fgLogging {};
            fgLogging.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
            fgLogging.fpMessage = &fgLogCallback;
            fgLogging.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
            _ffxSwapchain->Configure(nullptr, &fgLogging.header);
        }
    }

    auto result = _ffxSwapchain->CreateContext(&_swapChainContext, &desc.header, nullptr);
    LOG_INFO("Swapchain context creation result: {}", FfxApiProxy::ReturnCodeToString(result));

    if (result != FFX_API_RETURN_OK)
    {
        _swapChainContext = nullptr;
        _swapchain = VK_NULL_HANDLE;
        return false;
    }

    _functions = {};
    _functions.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
    _ffxSwapchain->Query(&_swapChainContext, &_functions.header);

    _surface = pCreateInfo->surface;
    _swapchainAllocator = pAllocator;
    _swapchainFormat = pCreateInfo->imageFormat;
    _swapchainExtent = pCreateInfo->imageExtent;
    _inputRenderSize = {};
    *pSwapchain = _swapchain;

    return true;
}

bool FSRFG_Vk::DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    if (swapchain == VK_NULL_HANDLE)
        return false;

    // The new FFX swapchain can get the old one's address, so check this first
    if (swapchain == _retiredSwapchain)
    {
        _retiredSwapchain = VK_NULL_HANDLE;
        return true;
    }

    if (!OwnsSwapchain(swapchain))
        return false;

    ReleaseSwapchainContext();
    return true;
}

VkResult FSRFG_Vk::GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                      VkImage* pSwapchainImages)
{
    return _functions.pOutGetSwapchainImagesKHR(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

VkResult FSRFG_Vk::AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore,
                                    VkFence fence, uint32_t* pImageIndex)
{
    return _functions.pOutAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

VkResult FSRFG_Vk::QueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    static bool warned = false;
    if (queue != _gameQueue && !warned)
    {
        warned = true;
        LOG_WARN("Game presents from a different queue than the one given to FFX");
    }

    VkSemaphore prepared = VK_NULL_HANDLE;

    if (IsActive() && !IsPaused())
    {
        OwnedLockGuard lock(Mutex, 2);

        // Game stopped sending new frames, menus and such
        if ((_fgFramePresentId - _lastFGFramePresentId) > 3 && IsActive() && !_waitingNewFrameData)
        {
            LOG_DEBUG("Pausing FG");
            Deactivate();
            _waitingNewFrameData = true;
        }
        else
        {
            _fgFramePresentId++;
            prepared = Dispatch(pPresentInfo);
        }
    }

    VkResult result;

    if (prepared == VK_NULL_HANDLE)
    {
        result = _functions.pOutQueuePresentKHR(queue, pPresentInfo);
    }
    else
    {
        // The prepare waited for the game's semaphores, the present only for the prepare
        auto presentInfo = *pPresentInfo;
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &prepared;

        result = _functions.pOutQueuePresentKHR(queue, &presentInfo);
    }

    // Enshrouded treats VK_ERROR_OUT_OF_DATE_KHR from acquire as fatal, suboptimal asks for a new swapchain
    if (_swapchainOutdated && result == VK_SUCCESS)
        return VK_SUBOPTIMAL_KHR;

    return result;
}

void FSRFG_Vk::SetHdrMetadata(VkDevice device, VkSwapchainKHR swapchain, const VkHdrMetadataEXT* pMetadata)
{
    if (_functions.pOutSetHdrMetadataEXT != nullptr)
        _functions.pOutSetHdrMetadataEXT(device, 1, &swapchain, pMetadata);
}

void FSRFG_Vk::ReleaseSwapchainContext()
{
    OwnedLockGuard lock(Mutex, 1);

    DestroyFGContext();

    if (_swapChainContext != nullptr)
    {
        // Presents still in flight would use the swapchain after it's destroyed
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK waitDesc {};
        waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
        auto waitResult = _ffxSwapchain->Dispatch(&_swapChainContext, &waitDesc.header);
        LOG_DEBUG("Wait for presents result: {}", FfxApiProxy::ReturnCodeToString(waitResult));

        auto result = _ffxSwapchain->DestroyContext(&_swapChainContext, nullptr);
        LOG_INFO("Destroy swapchain context result: {}", FfxApiProxy::ReturnCodeToString(result));
        _swapChainContext = nullptr;

        // SDK 2.x leaves the swapchain alive after its context, with it the window it presents to.
        // SDK 1.x and the driver destroy it with the context
        if (!UsesDriver() && _ffxSwapchain->vkBackendV2 && _swapchain != VK_NULL_HANDLE &&
            _functions.pOutDestroySwapchainFFXAPI != nullptr)
        {
            _functions.pOutDestroySwapchainFFXAPI(_device, _swapchain, _swapchainAllocator, _swapchain);
            LOG_INFO("Destroyed the FG swapchain");
        }

        // It holds the DXGI swapchain under the Vulkan one
        if (State::Instance().amdFlipMeterCreated)
            LOG_WARN("The swapchain's IAmdExtFlipMeter is still alive, its window may stay in use");
    }

    for (auto& [image, view] : _presentViews)
        vkDestroyImageView(_device, view, nullptr);

    _presentViews.clear();
    _swapchain = VK_NULL_HANDLE;
    _surface = VK_NULL_HANDLE;
    _functions = {};
}

bool FSRFG_Vk::ReleaseSwapchain(HWND hwnd)
{
    ReleaseSwapchainContext();
    return true;
}

bool FSRFG_Vk::Shutdown()
{
    ReleaseSwapchainContext();
    DestroyCommandBuffers();

    // The presents waiting for these are done after ReleaseSwapchainContext
    for (auto& semaphore : _preparedSemaphore)
    {
        if (semaphore != VK_NULL_HANDLE)
            vkDestroySemaphore(_device, semaphore, nullptr);

        semaphore = VK_NULL_HANDLE;
    }

    for (int i = 0; i < BUFFER_COUNT; i++)
    {
        DestroyCopy(_hudlessCopies[i]);
        DestroyCopy(_hudlessStored[i]);

        for (auto& copy : _viewCopies[i])
            DestroyCopy(copy);
    }

    _depthConvert.reset();
    _velocityConvert.reset();
    _hudCopy.reset();
    _hudlessCompare.reset();

    return true;
}

void FSRFG_Vk::OnDeviceCreated(VkDevice device)
{
    IFGFeature_Vk::OnDeviceCreated(device);

    // The previous device may not have been able to run it
    _custom = FfxApiProxy::ActiveCustomFgVk();

    if (_custom == nullptr)
        return;

    if (const auto missing = CustomVulkan::Missing(_custom->name, CustomProviders::Kind::FfxFgVk); !missing.empty())
    {
        LOG_ERROR("This device can't run custom FG {}, missing: {}", _custom->name, missing);
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "This device can't run %s, missing: %s",
                                    _custom->name.c_str(), missing.c_str() });
        _custom = nullptr;
    }
}

void FSRFG_Vk::OnDeviceDestroyed()
{
    Shutdown();
    _retiredSwapchain = VK_NULL_HANDLE;

    FfxStaticObjects::Release(_device);

    IFGFeature_Vk::OnDeviceDestroyed();
}

void FSRFG_Vk::CreateContext()
{
    auto& state = State::Instance();
    auto config = Config::Instance();

    QueryVersions();

    const bool driver = UsesDriver();

    // A rejected driver FG would need the same swapchain again
    if (driver != IsDriverVersionSelected() && !_driverFgRejected && !_swapchainOutdated)
    {
        LOG_INFO("Selected FG version needs a {} swapchain, making the game recreate it", driver ? "SDK" : "driver");
        _swapchainOutdated = true;
    }

    _ffx = driver               ? FSR4DriverProviderVk::FgModule()
           : _custom != nullptr ? &_custom->module
                                : FfxApiProxy::VkFfxModule_FG();

    ffxCreateBackendVKDesc backendDesc {};
    backendDesc.header.type = FfxApiProxy::VkBackendType(_ffx);
    backendDesc.vkDevice = _device;
    backendDesc.vkPhysicalDevice = _physicalDevice;
    backendDesc.vkDeviceProcAddr = &VulkanHooks::GetFfxDeviceProcAddr;

    ffxCreateContextDescFrameGeneration createFg {};
    createFg.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    createFg.header.pNext = &backendDesc.header;
    createFg.displaySize = { _swapchainExtent.width, _swapchainExtent.height };
    createFg.backBufferFormat = ffxApiGetSurfaceFormatVK(FfxFormat());

    if (_constants.displayWidth != 0 && _constants.displayHeight != 0)
        createFg.maxRenderSize = { _constants.displayWidth, _constants.displayHeight };
    else
        createFg.maxRenderSize = createFg.displaySize;

    createFg.maxRenderSize.width = std::max(createFg.maxRenderSize.width, _inputRenderSize.width);
    createFg.maxRenderSize.height = std::max(createFg.maxRenderSize.height, _inputRenderSize.height);
    _maxRenderSize = createFg.maxRenderSize;

    auto flags = _constants.flags;
    _contextFlags = flags;

    if (flags & FG_Flags::Hdr)
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;

    if (flags & FG_Flags::InvertedDepth)
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;

    if (flags & FG_Flags::JitteredMVs)
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;

    if (TakesDisplayResVelocity())
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;

    if (flags & FG_Flags::Async)
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;

    if (flags & FG_Flags::InfiniteDepth)
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;

    if (spdlog::default_logger()->level() == SPDLOG_LEVEL_TRACE)
        createFg.flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;

    ffxOverrideVersion override {};
    override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;

    ffxCreateContextDescFrameGenerationVersionV2 fgVersion {};
    fgVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION_V2;
    fgVersion.version = FFX_FRAMEGENERATION_VERSION_V2;

    if (driver)
    {
        LOG_INFO("Using driver provided FG {}", FSR4DriverProviderVk::FgVersionName());

        // Version override is not needed
        backendDesc.header.pNext = &fgVersion.header;
        _version.parse_version(FSR4DriverProviderVk::FgVersionName());
    }
    else if (!state.ffxFGVersionIds.empty())
    {
        auto index = config->FfxFGIndex.value_or_default();

        // Driver entry is last, the SDK's default is the first one
        if (IsDriverVersionSelected())
            index = 0;

        override.versionId = state.ffxFGVersionIds[index];
        _version.parse_version(state.ffxFGVersionNames[index]);

        override.header.pNext = createFg.header.pNext;
        createFg.header.pNext = &override.header;
    }

    if (_ffx->CreateContext == nullptr)
    {
        LOG_ERROR("No FFX FG provider");
        _fgContext = nullptr;
        _isActive = false;
        return;
    }

    ffxReturnCode_t result;
    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        result = _ffx->CreateContext(&_fgContext, &createFg.header, nullptr);
    }

    LOG_INFO("FG context creation result: {}", FfxApiProxy::ReturnCodeToString(result));

    _isActive = result == FFX_API_RETURN_OK;
    _lastDispatchedFrame = 0;

    if (!_isActive)
    {
        _fgContext = nullptr;
        return;
    }

    ffxConfigureDescGlobalDebug1 fgLogging {};
    fgLogging.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
    fgLogging.fpMessage = &fgLogCallback;
    fgLogging.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
    _ffx->Configure(&_fgContext, &fgLogging.header);

    ConfigureFramePaceTuning();
}

void FSRFG_Vk::ConfigureFramePaceTuning()
{
    const bool changed = std::exchange(State::Instance().fsrfgFramePaceTuningChanged, false);

    auto config = Config::Instance();

    // Versions are FFX SDK ones here, 1.1.3 shipped FSR 3.1.3 which added the tuning
    if (_swapChainContext == nullptr || _version < feature_version { 1, 1, 3 })
        return;

    // A new swapchain keeps the SDK's own pacing until tuning is used
    if (!config->FGFramePacingTuning.value_or_default() && !changed)
        return;

    // The Vulkan swapchain only reads safetyMarginInMs and varianceFactor, SDK defaults restore it when turned off
    FfxApiSwapchainFramePacingTuning fpt {};
    fpt.safetyMarginInMs = 0.1f;
    fpt.varianceFactor = 0.1f;

    if (config->FGFramePacingTuning.value_or_default())
    {
        fpt.safetyMarginInMs = config->FGFPTSafetyMarginInMs.value_or_default();
        fpt.varianceFactor = config->FGFPTVarianceFactor.value_or_default();
    }

    ffxConfigureDescFrameGenerationSwapChainKeyValueVK cfgDesc {};
    cfgDesc.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_VK;
    cfgDesc.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING_VK;
    cfgDesc.ptr = &fpt;

    auto result = _ffxSwapchain->Configure(&_swapChainContext, &cfgDesc.header);
    LOG_DEBUG("Frame pacing tuning configure result: {}", FfxApiProxy::ReturnCodeToString(result));
}

// SDK versions followed by the driver's ML FG
void FSRFG_Vk::QueryVersions()
{
    auto& state = State::Instance();

    ffxCreateBackendVKDesc backendDesc {};
    backendDesc.vkDevice = _device;
    backendDesc.vkPhysicalDevice = _physicalDevice;
    backendDesc.vkDeviceProcAddr = &VulkanHooks::GetDeviceProcAddr;

    void* deviceContext = _device != VK_NULL_HANDLE ? &backendDesc.vkDevice : nullptr;

    FfxApiProxy::VULKAN_QueryFgVersions(deviceContext, state.ffxFGVersionIds, state.ffxFGVersionNames,
                                        _custom != nullptr ? &_custom->module : nullptr);

    auto config = Config::Instance();

    if (config->FfxFGIndex.value_or_default() < 0 ||
        config->FfxFGIndex.value_or_default() >= state.ffxFGVersionIds.size())
    {
        config->FfxFGIndex.set_volatile_value(0);
    }
}

bool FSRFG_Vk::IsDriverVersionSelected()
{
    auto& ids = State::Instance().ffxFGVersionIds;
    auto index = Config::Instance()->FfxFGIndex.value_or_default();

    return FSR4DriverProviderVk::IsFgAvailable() && index >= 0 && index < ids.size() &&
           ids[index] == FSR4DriverProviderVk::FgVersionId();
}

bool FSRFG_Vk::UsesDriver() const { return _ffxSwapchain == FSR4DriverProviderVk::FgSwapchainModule(); }

VkFormat FSRFG_Vk::FfxFormat() const { return UsesDriver() ? _swapchainFormat : WithoutSrgb(_swapchainFormat); }

void FSRFG_Vk::DestroyFGContext()
{
    Disable();

    if (_fgContext == nullptr)
        return;

    // Our prepare commands use the context's resources
    WaitForCommandBuffers();

    auto result = _ffx->DestroyContext(&_fgContext, nullptr);
    LOG_INFO("Destroy FG context result: {}", FfxApiProxy::ReturnCodeToString(result));
    _fgContext = nullptr;
}

ffxReturnCode_t FSRFG_Vk::ConfigureEnabled(bool enabled)
{
    ffxConfigureDescFrameGeneration fgConfig {};
    fgConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    fgConfig.frameGenerationEnabled = enabled;
    fgConfig.swapChain = _swapchain;

    auto result = _ffx->Configure(&_fgContext, &fgConfig.header);
    LOG_INFO("Enabled: {}, result: {}", enabled, FfxApiProxy::ReturnCodeToString(result));

    return result;
}

void FSRFG_Vk::Activate()
{
    if (_fgContext == nullptr || _swapchain == VK_NULL_HANDLE || _isActive)
        return;

    if (ConfigureEnabled(true) == FFX_API_RETURN_OK)
    {
        _isActive = true;
        _lastDispatchedFrame = 0;
    }
}

void FSRFG_Vk::Deactivate()
{
    if (!_isActive)
        return;

    if (_fgContext == nullptr || ConfigureEnabled(false) == FFX_API_RETURN_OK)
        _isActive = false;
}

void FSRFG_Vk::EvaluateState(FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    auto& state = State::Instance();
    _constants = fgConstants;

    if (_swapchain == VK_NULL_HANDLE)
        return;

    if (state.isShuttingDown)
    {
        DestroyFGContext();
        return;
    }

    if (_fgContext != nullptr && fgConstants.flags != _contextFlags)
    {
        LOG_DEBUG("FG flags changed, recreating the context");
        state.fgChanged = true;
        state.scChanged = true;
    }

    if (Config::Instance()->IsFGEnabled())
    {
        if (_fgContext == nullptr)
        {
            CreateContext();
            UpdateTarget();

            // Each failed creation leaks in FFX
            if (_fgContext == nullptr)
            {
                LOG_ERROR("Can't create the FG context, disabling FG");
                Config::Instance()->FGEnabled.set_volatile_value(false);
            }
        }
        else if (state.fgChanged)
        {
            Deactivate();
            UpdateTarget();

            if (state.scChanged)
                DestroyFGContext();
        }
    }
    else
    {
        if (IsActive())
            Disable();

        // The change flags are cleared below, so a pending recreation (e.g. FFX FG version) must happen now
        if (state.scChanged)
            DestroyFGContext();
    }

    if (state.fgChanged)
    {
        state.fgChanged = false;
        UpdateTarget();
    }

    state.scChanged = false;
}

bool FSRFG_Vk::Present()
{
    // Done in QueuePresent, the prepare has to wait for the present's semaphores
    return false;
}

bool FSRFG_Vk::TakesDisplayResVelocity() const
{
    return (_contextFlags & FG_Flags::DisplayResolutionMVs) &&
           !(State::Instance().gameQuirks & GameQuirk::ForceFGRenderSizeMVs);
}

InputRect FSRFG_Vk::UsedRect(const VkFGResource& resource)
{
    return InputRect::Within(resource.left, resource.top, resource.width, resource.height, resource.imageWidth,
                             resource.imageHeight);
}

bool FSRFG_Vk::PrepareInputs(VkCommandBuffer cmdBuffer, int fIndex, VkFGResource& depth, VkFGResource& velocity,
                             float (&velocityScale)[2])
{
    // The other inputs give them as FFX takes them
    if (!InputHasSubrects())
        return true;

    auto distortion = GetResource(FG_ResourceType::Distortion, fIndex);
    std::optional<DistortionInput> field;

    if (distortion.has_value() && distortion->distortion.has_value())
    {
        field = DistortionInput { UsedRect(distortion.value()), distortion->distortion->scale,
                                  distortion->distortion->bias };

        LOG_TRACE("Distortion field: {:X}, used: {}x{} at {},{}, scale: {}, bias: {}", (size_t) distortion->image,
                  field->rect.width, field->rect.height, field->rect.x, field->rect.y, field->scale, field->bias);
    }

    const auto inputs = FfxInputs::GetPrepareInputs(
        UsedRect(depth), UsedRect(velocity), velocityScale,
        TakesDisplayResVelocity()
            ? std::optional(FfxApiDimensions2D { _swapchainExtent.width, _swapchainExtent.height })
            : std::nullopt,
        field);

    velocityScale[0] = inputs.velocityScale[0];
    velocityScale[1] = inputs.velocityScale[1];

    if (!inputs.depth.has_value() && !inputs.velocity.has_value())
        return true;

    constexpr auto readLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // The shader can only read images with a view
    auto addView = [&](VkFGResource& resource)
    {
        return resource.view != VK_NULL_HANDLE ||
               CopyImage(cmdBuffer, resource, _viewCopies[fIndex][resource.type], resource.format);
    };

    auto convert = [&](std::unique_ptr<RegionConvert_Vk>& shader, const char* name, VkFGResource& input,
                       const std::optional<RegionConvertParams>& params, FfxApiDimensions2D size, VkFormat format)
    {
        if (!params.has_value())
            return true;

        if (shader == nullptr)
            shader = std::make_unique<RegionConvert_Vk>(name, _device, _physicalDevice);

        if (!shader->IsInit() || !addView(input))
        {
            LOG_ERROR("Couldn't convert {}", name);
            return false;
        }

        ImageBarrier(cmdBuffer, input.image, input.format, input.layout, readLayout);

        const bool converted =
            shader->Dispatch(cmdBuffer, input.view, field.has_value() ? distortion->view : VK_NULL_HANDLE,
                             params.value(), size.width, size.height, format);

        ImageBarrier(cmdBuffer, input.image, input.format, readLayout, input.layout);

        if (!converted)
        {
            LOG_ERROR("Couldn't convert {}", name);
            return false;
        }

        input.image = shader->GetImage();
        input.view = shader->GetImageView();
        input.format = format;
        input.layout = readLayout;
        input.imageWidth = size.width;
        input.imageHeight = size.height;
        input.left = 0;
        input.top = 0;
        input.width = size.width;
        input.height = size.height;

        return true;
    };

    if (field.has_value())
    {
        if (!addView(distortion.value()))
            return false;

        ImageBarrier(cmdBuffer, distortion->image, distortion->format, distortion->layout, readLayout);
    }

    const bool result =
        convert(_depthConvert, "FSRFG_Depth", depth, inputs.depth, inputs.renderSize, VK_FORMAT_R32_SFLOAT) &&
        convert(_velocityConvert, "FSRFG_Velocity", velocity, inputs.velocity, inputs.velocitySize,
                VK_FORMAT_R16G16_SFLOAT);

    if (field.has_value())
        ImageBarrier(cmdBuffer, distortion->image, distortion->format, readLayout, distortion->layout);

    return result;
}

VkSemaphore FSRFG_Vk::Dispatch(const VkPresentInfoKHR* pPresentInfo)
{
    if (_fgContext == nullptr)
        return VK_NULL_HANDLE;

    UINT64 willDispatchFrame = 0;
    auto fIndex = GetDispatchIndex(willDispatchFrame);

    if (fIndex < 0 || !IsActive() || IsPaused())
        return VK_NULL_HANDLE;

    if (State::Instance().fsrfgFramePaceTuningChanged)
        ConfigureFramePaceTuning();

    auto depth = GetResource(FG_ResourceType::Depth, fIndex);
    auto velocity = GetResource(FG_ResourceType::Velocity, fIndex);

    if (!depth || !velocity)
    {
        LOG_WARN("Depth or Velocity is not ready, skipping");
        return VK_NULL_HANDLE;
    }

    auto& state = State::Instance();
    auto config = Config::Instance();
    const bool subrects = InputHasSubrects();

    if (subrects)
    {
        const auto rect = UsedRect(depth.value());

        if (rect.width > _maxRenderSize.width || rect.height > _maxRenderSize.height)
        {
            LOG_INFO("Render size {}x{} is over the context's {}x{}, recreating it", rect.width, rect.height,
                     _maxRenderSize.width, _maxRenderSize.height);

            _inputRenderSize.width = std::max(_inputRenderSize.width, rect.width);
            _inputRenderSize.height = std::max(_inputRenderSize.height, rect.height);
            state.fgChanged = true;
            state.scChanged = true;
            return VK_NULL_HANDLE;
        }
    }

    if (_preparedSemaphore[fIndex] == VK_NULL_HANDLE)
    {
        VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

        if (vkCreateSemaphore(_device, &semaphoreInfo, nullptr, &_preparedSemaphore[fIndex]) != VK_SUCCESS)
        {
            LOG_ERROR("vkCreateSemaphore failed for {}", fIndex);
            _preparedSemaphore[fIndex] = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
    }

    auto cmdBuffer = BeginCommandBuffer(fIndex);

    if (cmdBuffer == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    const auto unblended = UnblendUi(cmdBuffer, fIndex);

    ffxConfigureDescFrameGeneration fgConfig {};
    fgConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    fgConfig.swapChain = _swapchain;
    fgConfig.frameGenerationEnabled = _isActive;
    fgConfig.allowAsyncWorkloads =
        config->FGAsync.value_or_default() && _extraQueues[AsyncComputeQueue].queue != VK_NULL_HANDLE;
    fgConfig.onlyPresentGenerated = state.fgOnlyGenerated;
    fgConfig.frameID = willDispatchFrame;

    if (config->FGDebugView.value_or_default())
        fgConfig.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;

    if (config->FGDebugTearLines.value_or_default())
        fgConfig.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES;

    if (config->FGDebugResetLines.value_or_default())
        fgConfig.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS;

    if (config->FGDebugPacingLines.value_or_default())
        fgConfig.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES;

    // Zero size means the whole swapchain
    auto rectWidth = (uint32_t) _interpolationWidth[fIndex];
    auto rectHeight = _interpolationHeight[fIndex];

    // Bigger than the swapchain, like a window smaller than the game's render size. The game scales the image down
    // afterwards so neither the rect nor the hudless match what gets presented.
    const bool fitsSwapchain = rectWidth <= _swapchainExtent.width && rectHeight <= _swapchainExtent.height;

    if (!fitsSwapchain)
    {
        LOG_TRACE("Interpolation rect {}x{} is bigger than the swapchain, ignoring it and hudless", rectWidth,
                  rectHeight);
        rectWidth = 0;
        rectHeight = 0;
    }

    const auto rectLeft = _interpolationLeft[fIndex].value_or((_swapchainExtent.width - rectWidth) / 2);
    const auto rectTop = _interpolationTop[fIndex].value_or((_swapchainExtent.height - rectHeight) / 2);

    _hudlessInCopy[fIndex] = false;

    if (auto hudless = GetResource(FG_ResourceType::HudlessColor, fIndex); hudless && fitsSwapchain)
    {
        // FFX compares it with the backbuffer pixel by pixel, a smaller one has to be put where the image is
        const bool aligned = !subrects || (hudless->imageWidth == _swapchainExtent.width &&
                                           hudless->imageHeight == _swapchainExtent.height);
        const auto used = UsedRect(*hudless);
        const CopyRegion region {
            { used.x, used.y }, { (int32_t) rectLeft, (int32_t) rectTop }, { used.width, used.height }, _swapchainExtent
        };

        if (!aligned &&
            (used.width != rectWidth || used.height != rectHeight || rectLeft + rectWidth > _swapchainExtent.width ||
             rectTop + rectHeight > _swapchainExtent.height))
        {
            static bool warned = false;
            if (!std::exchange(warned, true))
            {
                LOG_WARN("Skipping a hudless of {}x{}, it doesn't fit the {}x{} at {},{} image", used.width,
                         used.height, rectWidth, rectHeight, rectLeft, rectTop);
            }

            hudless.reset();
        }

        // A blit decodes sRGB but the stored values are needed
        if (hudless && WithoutSrgb(hudless->format) != hudless->format &&
            WithoutSrgb(hudless->format) != WithoutSrgb(FfxFormat()) && FfxFormat() == WithoutSrgb(FfxFormat()) &&
            !CopyImage(cmdBuffer, *hudless, _hudlessStored[fIndex], WithoutSrgb(hudless->format)))
        {
            hudless.reset();
        }

        // FFX only accepts a few formats close to the swapchain's, converting avoids that.
        // The HUD shaders change and read our copy.
        if (hudless &&
            (!aligned || hudless->format != FfxFormat() || HudCutoffThreshold().has_value() || state.fgHudlessCompare))
        {
            // Already copied by SetResource in the right format, no need for another one
            if (auto own = OwnCopy(*hudless, (int) fIndex); own != nullptr && aligned && hudless->format == FfxFormat())
            {
                DestroyCopy(_hudlessCopies[fIndex]);
                _hudlessTarget[fIndex] = *own;
                _hudlessInCopy[fIndex] = true;
            }
            else
            {
                _hudlessInCopy[fIndex] =
                    CopyImage(cmdBuffer, *hudless, _hudlessCopies[fIndex], FfxFormat(), aligned ? nullptr : &region);
                _hudlessTarget[fIndex] = _hudlessCopies[fIndex];
            }

            if (!_hudlessInCopy[fIndex])
                hudless.reset();
        }

        if (auto hudlessState = hudless ? GetFfxState(hudless->layout) : std::nullopt; hudlessState.has_value())
            fgConfig.HUDLessColor = GetFfxResource(*hudless, hudlessState.value());
        else if (hudless)
            LOG_WARN("Hudless layout {} isn't supported", magic_enum::enum_name(hudless->layout));
    }

    fgConfig.generationRect.left = config->FGRectLeft.value_or(rectLeft);
    fgConfig.generationRect.top = config->FGRectTop.value_or(rectTop);
    fgConfig.generationRect.width = config->FGRectWidth.value_or(rectWidth);
    fgConfig.generationRect.height = config->FGRectHeight.value_or(rectHeight);

    fgConfig.frameGenerationCallbackUserContext = this;
    fgConfig.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* params, void* pUserCtx) -> ffxReturnCode_t
    { return reinterpret_cast<FSRFG_Vk*>(pUserCtx)->DispatchCallback(params); };

    auto result = _ffx->Configure(&_fgContext, &fgConfig.header);
    LOG_DEBUG("Configure result: {}, frame: {}, fIndex: {}", FfxApiProxy::ReturnCodeToString(result), willDispatchFrame,
              fIndex);

    // The begun command buffer is just reset on the next use
    if (result != FFX_API_RETURN_OK || !_isActive)
        return VK_NULL_HANDLE;

    ffxDispatchDescFrameGenerationPrepareCameraInfo dfgCameraData {};
    dfgCameraData.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;

    std::memcpy(dfgCameraData.cameraPosition, _cameraPosition[fIndex], 3 * sizeof(float));
    std::memcpy(dfgCameraData.cameraUp, _cameraUp[fIndex], 3 * sizeof(float));
    std::memcpy(dfgCameraData.cameraRight, _cameraRight[fIndex], 3 * sizeof(float));
    std::memcpy(dfgCameraData.cameraForward, _cameraForward[fIndex], 3 * sizeof(float));

    ffxDispatchDescFrameGenerationPrepare dfgPrepare {};
    dfgPrepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;

    // Don't link the camera struct without a usable camera
    // Specifically the driver upgrade dll is looking at this and falling back to FSR 3 FG
    if (FfxInputs::NormalizeCamera(dfgCameraData))
        dfgPrepare.header.pNext = &dfgCameraData.header;

    dfgPrepare.commandList = cmdBuffer;
    dfgPrepare.frameID = willDispatchFrame;
    dfgPrepare.flags = fgConfig.flags;
    dfgPrepare.renderSize = { depth->width, depth->height };

    if (subrects)
    {
        const auto rect = UsedRect(depth.value());
        dfgPrepare.renderSize = { rect.width, rect.height };
    }

    float velocityScale[2] = { _mvScaleX[fIndex], _mvScaleY[fIndex] };

    // The begun command buffer is just reset on the next use
    if (!PrepareInputs(cmdBuffer, fIndex, depth.value(), velocity.value(), velocityScale))
        return VK_NULL_HANDLE;

    dfgPrepare.jitterOffset = { _jitterX[fIndex], _jitterY[fIndex] };
    dfgPrepare.motionVectorScale = { velocityScale[0], velocityScale[1] };
    dfgPrepare.cameraFar = _cameraFar[fIndex];
    dfgPrepare.cameraNear = _cameraNear[fIndex];
    dfgPrepare.cameraFovAngleVertical = _cameraVFov[fIndex];
    dfgPrepare.viewSpaceToMetersFactor = _meterFactor[fIndex];
    dfgPrepare.frameTimeDelta = config->FTInput.value_or_default() == FrameTimeSource::Input
                                    ? (float) _ftDelta[fIndex]
                                    : (float) state.lastFGFrameTime;

    // Read as shader resources, the game gets back its layouts after
    const auto readLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    dfgPrepare.depth = GetFfxResource(*depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dfgPrepare.motionVectors = GetFfxResource(*velocity, FFX_API_RESOURCE_STATE_COMPUTE_READ);

    ImageBarrier(cmdBuffer, depth->image, depth->format, depth->layout, readLayout);
    ImageBarrier(cmdBuffer, velocity->image, velocity->format, velocity->layout, readLayout);

    result = _ffx->Dispatch(&_fgContext, &dfgPrepare.header);
    LOG_DEBUG("Prepare result: {}, frame: {}, fIndex: {}", FfxApiProxy::ReturnCodeToString(result), willDispatchFrame,
              fIndex);

    ImageBarrier(cmdBuffer, depth->image, depth->format, readLayout, depth->layout);
    ImageBarrier(cmdBuffer, velocity->image, velocity->format, readLayout, velocity->layout);

    vkEndCommandBuffer(cmdBuffer);

    // The game's copies can be on another queue, its present semaphores order them before the prepare.
    // FFX dispatches the interpolation on the game queue too, which keeps it after the prepare.
    std::vector<VkPipelineStageFlags> waitStages(pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submitInfo.waitSemaphoreCount = pPresentInfo->waitSemaphoreCount;
    submitInfo.pWaitSemaphores = pPresentInfo->pWaitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages.data();
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmdBuffer;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &_preparedSemaphore[fIndex];

    vkResetFences(_device, 1, &_fence[fIndex]);

    if (auto submitResult = vkQueueSubmit(_gameQueue, 1, &submitInfo, _fence[fIndex]); submitResult != VK_SUCCESS)
    {
        LOG_ERROR("vkQueueSubmit error: {}", magic_enum::enum_name(submitResult));
        return VK_NULL_HANDLE;
    }

    UiUnblendSubmitted(fIndex, unblended);

    return _preparedSemaphore[fIndex];
}

ffxReturnCode_t FSRFG_Vk::DispatchCallback(ffxDispatchDescFrameGeneration* params)
{
    auto fIndex = params->frameID % BUFFER_COUNT;
    auto& state = State::Instance();
    auto config = Config::Instance();

    params->reset = !config->FGSkipReset.value_or_default() && _reset[fIndex] != 0;

    // Async needs consecutive frame ids unless resetting, they skip after pauses
    if (params->frameID != _lastDispatchedFrameId + 1 && !params->reset)
    {
        LOG_DEBUG("Frame id {} after {}, resetting", params->frameID, _lastDispatchedFrameId);
        params->reset = true;
    }

    if (params->frameID == _lastDispatchedFrameId)
    {
        LOG_WARN("Dispatched with the same frame id! frameID: {}", params->frameID);
        params->numGeneratedFrames = 0;
        return FFX_API_RETURN_OK;
    }

    _lastDispatchedFrameId = params->frameID;

    if (!config->IsFGEnabled() || _fgContext == nullptr || state.fgChanged || state.scChanged || !IsActive())
    {
        LOG_WARN("Cancel dispatch, frameID: {}", params->frameID);
        params->numGeneratedFrames = 0;
    }

    DispatchHudShaders(params);

    // HACK: The swapchain describes its images as sRGB, see FfxFormat
    params->presentColor.description.format = ffxApiGetSurfaceFormatVK(FfxFormat());

    for (auto& output : params->outputs)
    {
        if (output.resource != nullptr)
            output.description.format = params->presentColor.description.format;
    }

    return _ffx->Dispatch(&_fgContext, &params->header);
}

void FSRFG_Vk::DispatchHudShaders(ffxDispatchDescFrameGeneration* params)
{
    auto fIndex = params->frameID % BUFFER_COUNT;
    auto cmdBuffer = (VkCommandBuffer) params->commandList;
    auto threshold = HudCutoffThreshold();
    auto& state = State::Instance();

    if (cmdBuffer == VK_NULL_HANDLE || params->presentColor.resource == nullptr || !_hudlessInCopy[fIndex] ||
        (!threshold.has_value() && !state.fgHudlessCompare))
    {
        return;
    }

    auto& copy = _hudlessTarget[fIndex];
    auto hudlessInfo = GetImageInfo(copy.image, copy.view, copy.format, copy.width, copy.height);
    const auto hudlessLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    auto presentImage = (VkImage) params->presentColor.resource;
    auto presentInfo = GetImageInfo(presentImage, PresentView(presentImage), FfxFormat(),
                                    params->presentColor.description.width, params->presentColor.description.height);
    auto presentLayout = GetLayout(params->presentColor.state);

    if (presentInfo.ImageView == VK_NULL_HANDLE)
        return;

    if (threshold.has_value())
    {
        if (_hudCopy == nullptr)
            _hudCopy = std::make_unique<HudCopy_Vk>("HudCopy", _device, _physicalDevice);

        // Hudless takes the present's colors where the two barely differ, so a slightly off hudless doesn't show
        // up as UI. Unlike changing the present, the real frames stay as the game made them.
        if (_hudCopy->IsInit())
            _hudCopy->Dispatch(cmdBuffer, presentInfo, presentLayout, hudlessInfo, hudlessLayout, threshold.value());
    }

    if (state.fgHudlessCompare)
    {
        if (_hudlessCompare == nullptr)
            _hudlessCompare = std::make_unique<HCC_Vk>("HudlessCompare", _device, _physicalDevice);

        if (_hudlessCompare->IsInit())
            _hudlessCompare->Dispatch(cmdBuffer, hudlessInfo, hudlessLayout, presentInfo, presentLayout);
    }
}

VkImageView FSRFG_Vk::PresentView(VkImage image)
{
    if (auto it = _presentViews.find(image); it != _presentViews.end())
        return it->second;

    VkImageViewCreateInfo viewInfo { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = FfxFormat();
    viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

    VkImageView view = VK_NULL_HANDLE;

    if (vkCreateImageView(_device, &viewInfo, nullptr, &view) != VK_SUCCESS)
    {
        LOG_ERROR("vkCreateImageView failed for the present image");
        return VK_NULL_HANDLE;
    }

    _presentViews[image] = view;
    return view;
}
