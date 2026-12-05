#include "pch.h"

#include <NVNGX_Parameter.h>
#include "Nvngx_FG.h"

#include "proxies/Nvngx_Proxy.h"
#include "proxies/Ntdll_Proxy.h"

#include "IFGNvngx.h"
#include "Nvngx_Nukems.h"
#include "Nvngx_Arturs.h"
#include "Nvngx_FFX.h"
#include "Nvngx_Combo.h"
#include "Nvngx_Custom.h"
#include "NvngxVkLayouts.h"
#include <imgui/ImGuiNotify.hpp>
#include <nvsdk_ngx_vk.h>

// During process exit, Streamline's DLL_PROCESS_DETACH releases its features and shuts NGX down.
// Replacement DLLs are loaded after sl.dlss_g, so the loader has already detached them by then
// and their globals are freed. Calling into them at that point crashes.
static bool IsProcessExiting()
{
    using PFN_RtlDllShutdownInProgress = BOOLEAN(NTAPI*)();
    static auto rtlDllShutdownInProgress = (PFN_RtlDllShutdownInProgress) KernelBaseProxy::GetProcAddress_()(
        KernelBaseProxy::GetModuleHandleW_()(L"ntdll.dll"), "RtlDllShutdownInProgress");

    return State::Instance().isShuttingDown ||
           (rtlDllShutdownInProgress != nullptr && rtlDllShutdownInProgress() != FALSE);
}

IFGNvngx* Nvngx_FG::getProvider()
{
    if (_provider)
        return _provider.get();

    const auto selectedProvider = State::Instance().activeFgNvngx;

    switch (selectedProvider)
    {
    case FGNvngxReplacement::FFX:
        _provider = std::make_unique<Nvngx_FFX>();
        break;

    case FGNvngxReplacement::Nukems:
        _provider = std::make_unique<Nvngx_Nukems>();
        break;

    case FGNvngxReplacement::Arturs:
        _provider = std::make_unique<Nvngx_Arturs>();
        break;

    case FGNvngxReplacement::Combo:
        _provider = std::make_unique<Nvngx_Combo>();
        break;

    case FGNvngxReplacement::Custom:
        _provider = std::make_unique<Nvngx_Custom>(State::Instance().activeFgNvngxCustom);
        break;

    case FGNvngxReplacement::None:
    default:
        return nullptr;
    }

    if (!_provider->isDx12Available() && !_provider->isVulkanAvailable())
    {
        // The selected provider cannot be used, try the remaining providers as fallback, try in order
        // FGNvngxReplacement::Combo doesn't make sense to try as it's Arturs + FFX
        const FGNvngxReplacement fallbacks[] = {
            FGNvngxReplacement::Arturs,
            FGNvngxReplacement::FFX,
            FGNvngxReplacement::Nukems,
        };

        auto formatProvider = [](FGNvngxReplacement provider)
        {
            switch (provider)
            {
            case FGNvngxReplacement::Arturs:
                return "Enabler";
            case FGNvngxReplacement::FFX:
                return "Nvngx FFX";
            case FGNvngxReplacement::Nukems:
                return "Nukems";
            case FGNvngxReplacement::Combo:
                return "Combo";
            case FGNvngxReplacement::Custom:
                return "Custom DLSSG";
            case FGNvngxReplacement::None:
            default:
                return "???";
            }
        };

        for (const auto fallback : fallbacks)
        {
            if (fallback == selectedProvider)
                continue;

            std::unique_ptr<IFGNvngx> candidate;

            switch (fallback)
            {
            case FGNvngxReplacement::Arturs:
                candidate = std::make_unique<Nvngx_Arturs>();
                break;

            case FGNvngxReplacement::FFX:
                candidate = std::make_unique<Nvngx_FFX>();
                break;

            case FGNvngxReplacement::Nukems:
                candidate = std::make_unique<Nvngx_Nukems>();
                break;

            case FGNvngxReplacement::None:
            default:
                continue;
            }

            if (!candidate->isDx12Available() && !candidate->isVulkanAvailable())
                continue;

            _provider = std::move(candidate);

            Config::Instance()->FGNvngxReplacement.set_volatile_value(fallback);
            State::Instance().activeFgNvngx = fallback;

            LOG_WARN("Nvngx FG provider {} is not available, falling back to {}", formatProvider(selectedProvider),
                     formatProvider(fallback));

            ImGui::InsertNotification({ ImGuiToastType::Warning, 20000,
                                        std::format("{} is not available.\nFalling back to {}.",
                                                    formatProvider(selectedProvider), formatProvider(fallback))
                                            .c_str() });

            return _provider.get();
        }

        LOG_ERROR("Nvngx FG provider {} is not available and can't fallback", formatProvider(selectedProvider));
        ImGui::InsertNotification(
            { ImGuiToastType::Error, 20000,
              std::format("{} is not available and can't fallback", formatProvider(selectedProvider)).c_str() });

        Config::Instance()->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::None);
        State::Instance().activeFgNvngx = FGNvngxReplacement::None;

        _provider.reset();
        return nullptr;
    }

    return _provider.get();
}

int Nvngx_FG::getMaxFakeFramesCount()
{
    auto* provider = getProvider();

    if (!provider)
        return false;

    return provider->getMaxFakeFramesCount();
}

// Streamline's DLSSG on Vulkan makes its swapchain with MultiFrameCountMax + 1 images and assumes the driver made
// exactly that many, it never asks. A driver or layer can make more (an RX 6900 XT with the GamePP layer made 3 for
// 2), its present crashes on an acquired image past Streamline's count. Its maximum of 6 images stays at or over the
// minimum counts they enforce, the provider's own max still limits the generated frames.
int Nvngx_FG::streamlineMaxFakeFramesCount(API api)
{
    constexpr int streamlineVkMax = 5;

    const int providerMax = std::max(1, getMaxFakeFramesCount());

    if (api == API::Vulkan)
        return std::max(providerMax, streamlineVkMax);

    return providerMax;
}

int Nvngx_FG::limitToProvider(int count)
{
    if (State::Instance().activeFgNvngx == FGNvngxReplacement::None)
        return count;

    const int providerMax = getMaxFakeFramesCount();

    return providerMax > 0 ? std::min(count, providerMax) : count;
}

bool Nvngx_FG::isDx12Available()
{
    auto* provider = getProvider();

    if (!provider)
        return false;

    return provider->isDx12Available();
}

bool Nvngx_FG::isVulkanAvailable()
{
    auto* provider = getProvider();

    if (!provider)
        return false;

    return provider->isVulkanAvailable();
}

feature_version Nvngx_FG::version()
{
    auto* provider = getProvider();

    if (!provider)
        return {};

    return provider->version();
}

feature_version Nvngx_FG::extraVersion()
{
    auto* provider = getProvider();

    if (!provider)
        return {};

    return provider->extraVersion();
}

bool Nvngx_FG::supportsDispatchFlags()
{
    auto* provider = getProvider();

    if (!provider)
        return false;

    return provider->supportsDispatchFlags();
}

bool Nvngx_FG::supportsInterpolationTime()
{
    auto* provider = getProvider();
    return provider != nullptr && provider->supportsInterpolationTime();
}

VkImageLayout Nvngx_FG::vkInputLayout()
{
    auto* provider = getProvider();
    return provider != nullptr ? provider->vkInputLayout() : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
}

void Nvngx_FG::setDebugView(bool enabled)
{
    auto* provider = getProvider();

    if (!provider)
        return;

    if (provider->getType() == FGNvngxReplacement::Nukems)
    {
        auto* nukemsProvider = static_cast<Nvngx_Nukems*>(provider);
        nukemsProvider->setDebugView(enabled);
    }
}

void Nvngx_FG::setInterpolatedOnly(bool enabled)
{
    auto* provider = getProvider();

    if (!provider)
        return;

    if (provider->getType() == FGNvngxReplacement::Nukems)
    {
        auto* nukemsProvider = static_cast<Nvngx_Nukems*>(provider);
        nukemsProvider->setInterpolatedOnly(enabled);
    }
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                      ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                      NVSDK_NGX_Version InSDKVersion)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    return provider->D3D12_Init(InApplicationId, InApplicationDataPath, InDevice, InFeatureInfo, InSDKVersion);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                          ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                          const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    return provider->D3D12_Init_Ext(InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Shutdown()
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    return provider->D3D12_Shutdown();
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Shutdown1(ID3D12Device* InDevice)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    return provider->D3D12_Shutdown1(InDevice);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                      const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    return provider->D3D12_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                               NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (!OutHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // A failed create leaves no handle, its callers can check it
    *OutHandle = nullptr;

    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    auto proxyHandle = new Nvngx_FG_Handle(lastIdCreated++ + NVNGX_PROVIDER_ID_OFFSET);

    NVSDK_NGX_Result result;

    {
        std::scoped_lock lock(proxyHandle->handleMutex);
        result = provider->D3D12_CreateFeature(InCmdList, InFeatureID, InParameters, &proxyHandle->nativeHandle);
    }

    // The game gets no handle to release
    if (result != NVSDK_NGX_Result_Success)
    {
        delete proxyHandle;
        return result;
    }

    *OutHandle = (NVSDK_NGX_Handle*) proxyHandle;

    // LOG_TRACE("Handle given to the game: {:X}", (uint64_t) *OutHandle);

    return result;
}

NVSDK_NGX_Result Nvngx_FG::D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (!InHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InHandle->Id < NVNGX_PROVIDER_ID_OFFSET)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InHandle);

    Nvngx_FG_Handle* ourHandle = (Nvngx_FG_Handle*) InHandle;
    NVSDK_NGX_Result result;

    // The provider's state may already be gone, leave the native feature to process teardown
    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    // Lock must end before the handle (and its mutex) is deleted
    {
        std::scoped_lock lock(ourHandle->handleMutex);
        result = provider->D3D12_ReleaseFeature(ourHandle->nativeHandle);
    }

    if (result == NVSDK_NGX_Result_Success)
        delete ourHandle;

    return result;
}

NVSDK_NGX_Result Nvngx_FG::D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                        const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                        NVSDK_NGX_FeatureRequirement* OutSupported)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    return provider->D3D12_GetFeatureRequirements(Adapter, FeatureDiscoveryInfo, OutSupported);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                 const NVSDK_NGX_Handle* InFeatureHandle,
                                                 NVSDK_NGX_Parameter* InParameters,
                                                 PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (!InFeatureHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InFeatureHandle->Id < NVNGX_PROVIDER_ID_OFFSET)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    std::shared_lock lock(((Nvngx_FG_Handle*) InFeatureHandle)->handleMutex);

    bool applyHudCutoff = Config::Instance()->FGHudCutoff.value_or_default() > 0.0f ||
                          State::Instance().gameQuirks & GameQuirk::FSRFGHudlessMismatchFixup;

    uint32_t frameIndex = 1;
    InParameters->Get("DLSSG.MultiFrameIndex", &frameIndex);

    if (applyHudCutoff && frameIndex == 1)
    {
        ID3D12Resource* presentWithHud = nullptr;
        InParameters->Get("DLSSG.Backbuffer", &presentWithHud);
        auto presentWithHudState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        ID3D12Resource* hudlessResource = nullptr;
        InParameters->Get("DLSSG.HUDLess", &hudlessResource);
        auto hudlessState = D3D12_RESOURCE_STATE_COPY_DEST;

        // The copy runs on this list, its objects must be from the same device
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (InCmdList != nullptr)
            InCmdList->GetDevice(IID_PPV_ARGS(&device));

        if (presentWithHud && hudlessResource && device)
        {
            // Its objects keep the old device alive, so it can go here
            if (_hudCopyDx12.get() == nullptr || _hudCopyDx12Device != device.Get())
            {
                _hudCopyDx12 = std::make_unique<HudCopy_Dx12>("HudCopy", device.Get());
                _hudCopyDx12Device = device.Get();
            }

            if (auto hudCopy = _hudCopyDx12.get(); hudCopy && hudCopy->IsInit())
            {
                // In Cyberprank - DLSSG has noise issues, FSR FG has noise + vignetting
                // In Death Stranding 2 - DLSSG has wrong colormapping it seems, FSR FG is fine
                const bool isCyberpunk = State::Instance().gameQuirks[GameQuirk::CyberpunkHudlessState];
                float hudDetectionThreshold = 0.03f;

                if (isCyberpunk && State::Instance().activeFgInput != FGInput::FSRFG)
                    hudDetectionThreshold = 0.01f;

                if (Config::Instance()->FGHudCutoff.value_or_default() > 0.0f)
                    hudDetectionThreshold = Config::Instance()->FGHudCutoff.value_or_default() / 10.0f;

                hudCopy->Dispatch(InCmdList, hudlessResource, presentWithHud, hudlessState, presentWithHudState,
                                  hudDetectionThreshold);
            }
        }
        else
        {
            LOG_WARN("Couldn't run hudless fixup");
        }
    }

    if (Config::Instance()->FGDisableHudless.value_or_default())
        InParameters->Set("DLSSG.HUDLess", (void*) nullptr);

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InFeatureHandle);

    return provider->D3D12_EvaluateFeature(InCmdList, ((Nvngx_FG_Handle*) InFeatureHandle)->nativeHandle, InParameters,
                                           InCallback);
}

void Nvngx_FG::WrapProviderCallbacks(NVSDK_NGX_Parameter* InParameters)
{
    using PFN_GetCurrentSettings = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*);

    static PFN_GetCurrentSettings wrapper = [](NVSDK_NGX_Handle* InHandle,
                                               NVSDK_NGX_Parameter* InParams) -> NVSDK_NGX_Result
    {
        auto original = (PFN_GetCurrentSettings) _providerGetCurrentSettings;

        if (original == nullptr)
            return NVSDK_NGX_Result_Fail;

        if (InHandle != nullptr && InHandle->Id >= NVNGX_PROVIDER_ID_OFFSET)
            InHandle = ((Nvngx_FG_Handle*) InHandle)->nativeHandle;

        return original(InHandle, InParams);
    };

    void* callback = nullptr;

    if (InParameters->Get("DLSSG.GetCurrentSettingsCallback", &callback) != NVSDK_NGX_Result_Success ||
        callback == nullptr || callback == (void*) wrapper)
    {
        return;
    }

    _providerGetCurrentSettings = callback;
    InParameters->Set("DLSSG.GetCurrentSettingsCallback", (void*) wrapper);
}

void Nvngx_FG::PrepareHudCopyVk(VkDevice InDevice, VkPhysicalDevice InPD)
{
    // The old device is still alive, VkDeviceDestroyed resets it otherwise
    if (!_hudCopyVk || _hudCopyVkDevice != InDevice)
    {
        _hudCopyVk = std::make_unique<HudCopy_Vk>("HudCopy", InDevice, InPD);
        _hudCopyVkDevice = InDevice;
    }
}

void Nvngx_FG::VkDeviceDestroyed(VkDevice device)
{
    if (device == _hudCopyVkDevice)
    {
        _hudCopyVk.reset();
        _hudCopyVkDevice = VK_NULL_HANDLE;
    }
}

NVSDK_NGX_Result Nvngx_FG::D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    auto result = provider->D3D12_PopulateParameters_Impl(InParameters);
    WrapProviderCallbacks(InParameters);

    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                       VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                       PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                       const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo, NVSDK_NGX_Version InSDKVersion)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    PrepareHudCopyVk(InDevice, InPD);

    return provider->VULKAN_Init(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, InGIPA, InGDPA,
                                 InFeatureInfo, InSDKVersion);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                           VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                           NVSDK_NGX_Version InSDKVersion,
                                           const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    PrepareHudCopyVk(InDevice, InPD);

    return provider->VULKAN_Init_Ext(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, InSDKVersion,
                                     InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Init_Ext2(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                            VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                            PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                            NVSDK_NGX_Version InSDKVersion,
                                            const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    PrepareHudCopyVk(InDevice, InPD);

    return provider->VULKAN_Init_Ext2(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, InGIPA,
                                      InGDPA, InSDKVersion, InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Shutdown()
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    return provider->VULKAN_Shutdown();
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Shutdown1(VkDevice InDevice)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    return provider->VULKAN_Shutdown1(InDevice);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                       const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    return provider->VULKAN_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                                NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (!OutHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // A failed create leaves no handle, its callers can check it
    *OutHandle = nullptr;

    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    auto proxyHandle = new Nvngx_FG_Handle(lastIdCreated++ + NVNGX_PROVIDER_ID_OFFSET);
    auto result = provider->VULKAN_CreateFeature(InCmdBuffer, InFeatureID, InParameters, &proxyHandle->nativeHandle);

    // The game gets no handle to release
    if (result != NVSDK_NGX_Result_Success)
    {
        delete proxyHandle;
        return result;
    }

    *OutHandle = (NVSDK_NGX_Handle*) proxyHandle;

    // LOG_TRACE("Handle given to the game: {:X}", (uint64_t) *OutHandle);

    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList,
                                                 NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                                 NVSDK_NGX_Handle** OutHandle)
{
    if (!OutHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // A failed create leaves no handle, its callers can check it
    *OutHandle = nullptr;

    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    auto proxyHandle = new Nvngx_FG_Handle(lastIdCreated++ + NVNGX_PROVIDER_ID_OFFSET);
    auto result =
        provider->VULKAN_CreateFeature1(InDevice, InCmdList, InFeatureID, InParameters, &proxyHandle->nativeHandle);

    // The game gets no handle to release
    if (result != NVSDK_NGX_Result_Success)
    {
        delete proxyHandle;
        return result;
    }

    *OutHandle = (NVSDK_NGX_Handle*) proxyHandle;

    // LOG_TRACE("Handle given to the game: {:X}", (uint64_t) *OutHandle);

    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (!InHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InHandle->Id < NVNGX_PROVIDER_ID_OFFSET)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InHandle);

    Nvngx_FG_Handle* ourHandle = (Nvngx_FG_Handle*) InHandle;
    NVSDK_NGX_Result result;

    // The provider's state may already be gone, leave the native feature to process teardown
    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    // Lock must end before the handle (and its mutex) is deleted
    {
        std::scoped_lock lock(ourHandle->handleMutex);
        result = provider->VULKAN_ReleaseFeature(ourHandle->nativeHandle);
    }

    if (result == NVSDK_NGX_Result_Success)
        delete ourHandle;

    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_GetFeatureRequirements(const VkInstance Instance,
                                                         const VkPhysicalDevice PhysicalDevice,
                                                         const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                         NVSDK_NGX_FeatureRequirement* OutSupported)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    return provider->VULKAN_GetFeatureRequirements(Instance, PhysicalDevice, FeatureDiscoveryInfo, OutSupported);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_EvaluateFeature(VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
                                                  NVSDK_NGX_Parameter* InParameters,
                                                  PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    if (!InFeatureHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InFeatureHandle->Id < NVNGX_PROVIDER_ID_OFFSET)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    Nvngx_FG_Handle* ourHandle = (Nvngx_FG_Handle*) InFeatureHandle;
    std::shared_lock lock(ourHandle->handleMutex);

    bool applyHudCutoff = Config::Instance()->FGHudCutoff.value_or_default() > 0.0f ||
                          State::Instance().gameQuirks & GameQuirk::FSRFGHudlessMismatchFixup;

    uint32_t frameIndex = 1;
    InParameters->Get("DLSSG.MultiFrameIndex", &frameIndex);

    if (applyHudCutoff && frameIndex == 1)
    {
        NVSDK_NGX_Resource_VK* presentWithHud = nullptr;
        InParameters->Get("DLSSG.Backbuffer", (void**) &presentWithHud);
        VkImageLayout presentWithHudLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        NVSDK_NGX_Resource_VK* hudlessResource = nullptr;
        InParameters->Get("DLSSG.HUDLess", (void**) &hudlessResource);
        VkImageLayout hudlessLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

        if (unsigned int inputLayout = 0;
            InParameters->Get(InputLayoutParameter, &inputLayout) == NVSDK_NGX_Result_Success)
        {
            hudlessLayout = (VkImageLayout) inputLayout;
        }

        if (presentWithHud && hudlessResource)
        {
            if (auto hudCopy = _hudCopyVk.get(); hudCopy && hudCopy->IsInit())
            {
                float hudDetectionThreshold = 0.03f;

                if (Config::Instance()->FGHudCutoff.value_or_default() > 0.0f)
                    hudDetectionThreshold = Config::Instance()->FGHudCutoff.value_or_default() / 10.0f;

                VkImageInfo presentWithHudInfo = *(VkImageInfo*) &presentWithHud->Resource.ImageViewInfo;
                VkImageInfo hudlessResourceInfo = *(VkImageInfo*) &hudlessResource->Resource.ImageViewInfo;

                hudCopy->Dispatch(InCmdList, hudlessResourceInfo, hudlessLayout, presentWithHudInfo,
                                  presentWithHudLayout, hudDetectionThreshold);
            }
        }
        else
        {
            LOG_WARN("Couldn't run hudless fixup");
        }
    }

    if (Config::Instance()->FGDisableHudless.value_or_default())
        InParameters->Set("DLSSG.HUDLess", (void*) nullptr);

    static constexpr const char* trackedImages[] = {
        "DLSSG.Backbuffer",
        "DLSSG.MVecs",
        "DLSSG.Depth",
        "DLSSG.HUDLess",
        "DLSSG.UI",
        "DLSSG.UIAlpha",
        "DLSSG.NoWarp",
        "DLSSG.BidirectionalDistortionField",
        "DLSSG.OutputInterpolated",
        "DLSSG.OutputReal",
        "DLSSG.OutputDisableInterpolation",
    };

    for (auto name : trackedImages)
    {
        NVSDK_NGX_Resource_VK* resource = nullptr;

        if (InParameters->Get(name, (void**) &resource) == NVSDK_NGX_Result_Success && resource != nullptr &&
            resource->Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW)
        {
            NvngxVkLayouts::Track(resource->Resource.ImageViewInfo.Image);
        }
    }

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InFeatureHandle);

    NvngxVkLayouts::inEvaluate = true;
    auto result = provider->VULKAN_EvaluateFeature(InCmdList, ourHandle->nativeHandle, InParameters, InCallback);
    NvngxVkLayouts::inEvaluate = false;
    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    auto* provider = getProvider();

    if (!provider)
        return NVSDK_NGX_Result_Fail;

    auto result = provider->VULKAN_PopulateParameters_Impl(InParameters);
    WrapProviderCallbacks(InParameters);

    // Providers report their own max, Streamline sizes its swapchain with this one
    InParameters->Set("DLSSG.MultiFrameCountMax", streamlineMaxFakeFramesCount(API::Vulkan));

    return result;
}
