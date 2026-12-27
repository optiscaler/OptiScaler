#pragma once

#include <NVNGX_Parameter.h>

#include "proxies/Nvngx_Proxy.h"
#include "proxies/Ntdll_Proxy.h"
#include "IFGNvngx.h"

// Dispatcher between the NGX FrameGeneration entry points and the DLSSG providers: the replacements (Nukem's, DLSS
// Enabler, FFX, custom ones) and NVIDIA's own DLSSG (Nvngx_Native).
//
// Managed mode (Managed()): FG input NvngxFG, or FG output DLSSG or FlipMeter. Every FrameGeneration feature then goes
// through here, real DLSSG included, and callers get proxy handles (Id >= NVNGX_PROVIDER_ID_OFFSET). It stays on after
// the FG output drops to NoFG at runtime while providers are inited or features are alive. Outside of it nothing here
// is active: the functions report no provider and the NGX entry points pass FrameGeneration through to the NGX
// runtime.
//
// Providers: one instance per kind (and per custom name, compared case-insensitively), made on demand and kept until
// the process exits, Streamline and features released later may still point into them. Each is inited at most once
// per device with the arguments of the last NGX init of that API; NGX Shutdown/Shutdown1 shut down every inited one.
// One a switch left unused is shut down after another RetireDelayBaseFrames base frames, that frees the VRAM it still
// holds, and inited again when it's picked again. A destroyed device leaves no recorded init.
//
// Live switching: the target is the provider given to RequestSwitch(). On the first generated frame of a
// set (DLSSG.MultiFrameIndex 1) an evaluate makes a prepared and usable target the active provider, then moves its
// handle onto the active provider: a new feature is created from the handle's creation parameters on the evaluate's
// command list, its first evaluate gets DLSSG.Reset, and the old one is released by its own provider after
// RetireDelayBaseFrames base frames. A switch that can't be done rolls the config back to the provider in use and shows
// a notification. A handle isn't moved while the evaluate's DLSSG.MultiFrameCount is over the active provider's
// getMaxFakeFramesCount(), nor onto a provider while a retired feature of it waits for its release. On Vulkan the
// inputs of the set a handle moves in are laid out for the provider it left, the evaluates of that set put them in the
// new provider's layout and back.
class Nvngx_FG
{
  public:
    // Base frames (evaluates with DLSSG.MultiFrameIndex 1) a replaced feature is kept before its release, commands
    // recorded on earlier frames may still use its resources
    static constexpr uint64_t RetireDelayBaseFrames = 20;

    // Optional unsigned int parameter for VULKAN_EvaluateFeature: the VkImageLayout the caller hands DLSSG.Depth,
    // MVecs and HUDLess over in, when it isn't Streamline's
    static constexpr const char* InputLayoutParameter = "OptiScaler.DLSSG.InputLayout";

    // FG input NvngxFG or FG output DLSSG or FlipMeter, from the active FG input/output in State. Once true, also while
    // providers are inited or features made here are alive.
    static bool Managed();

    // A provider was picked, later ones go through RequestSwitch()
    static bool Started();

    // Loads the provider into the registry if it isn't yet and reports whether it can run on DX12 and Vulkan.
    // Loading can take a while and a custom provider may create D3D12 devices while loading, call it from the menu
    // when an entry is picked, not from rendering. None is NVIDIA's DLSSG, available once its runtime is inited.
    // Returns false if it can't be loaded, or nests in another Prepare on the same thread.
    static bool Prepare(FGNvngxReplacement type, const std::string& customName, bool* OutDx12 = nullptr,
                        bool* OutVulkan = nullptr);

    // Asks for a live switch to the provider, the next base frame's evaluate does it. Prepares the provider first
    // (see Prepare), call it from the menu when the user picks an entry. Returns false when not managed, the
    // provider can't be loaded, or it's NVIDIA's DLSSG for the flip meter output, nothing is requested then. A switch
    // that fails later stays on the provider in use and leaves a rollback for TakeRollback.
    static bool RequestSwitch(FGNvngxReplacement type, const std::string& customName);

    // The provider the config goes back to after a failed switch, once per failure; false when there's none. Fails
    // happen on the rendering thread, the menu polls this every frame and applies it to Config::FGNvngxReplacement and
    // State::fgNvngxCustom on its own thread. A switch requested since drops it.
    static bool TakeRollback(FGNvngxReplacement* OutType, std::string* OutCustomName);

    // A requested switch isn't done: the target isn't active yet, or a handle still runs on another
    // provider than the active one
    static bool SwitchPending();

    // Counts the changes of the active provider, cached provider limits are stale once it changes
    static uint32_t Generation();

    // Active provider, None for NVIDIA's DLSSG and when not managed. The name is the custom one's, empty otherwise.
    static FGNvngxReplacement ActiveType();
    static std::string ActiveCustomName();

    // Whether FrameGeneration CreateFeature of the API goes through here: managed, and the active provider is NVIDIA's
    // DLSSG or a replacement that runs on the API
    static bool RoutesFrameGeneration(API api);

    // Takes NVIDIA DLSSG's callbacks and DLSSG.MultiFrameCountMax from a parameter table the NGX runtime made, before
    // anything in it is changed, and puts the callback wrappers in their place. Managed mode only.
    static void CaptureNativeParameters(NVSDK_NGX_Parameter* InParameters, API api);

    // Releases the replaced features of the API now, before the NGX runtime they may belong to shuts down
    static void ReleaseRetired(API api);

    // Before the device is destroyed: releases the features replaced on it, forgets its init
    static void VkDeviceDestroyed(VkDevice device);

    // After the device is destroyed: forgets its init
    static void D3D12DeviceDestroyed(IUnknown* device);

    // DLSSG_Vk tagged the image (DLSSG.Depth, MVecs or HUDLess) for Streamline in the layout, Streamline hands it to
    // the evaluate in it
    static void vkInputTagged(VkImage image, VkImageLayout layout);

    // Generated frames the providers in use take: the smallest of the active provider's, the pending target's and
    // those of providers handles still run on. NVIDIA's DLSSG reports its runtime's maximum; while that isn't known
    // Nvngx_Native::UnknownMaxFakeFrames when the session started on it, 1 otherwise. 0 when there's no provider.
    static int getMaxFakeFramesCount();

    // Active provider's own maximum, without a pending switch taken into account
    static int activeMaxFakeFramesCount();

    // DLSSG.MultiFrameCountMax reported to Streamline for a replacement: at least 5, so a provider picked later isn't
    // capped by what the first one reported. The count the game sees is limited by limitToProvider.
    static int streamlineMaxFakeFramesCount(API api);

    // count limited by getMaxFakeFramesCount(). Unchanged when there's no provider, and for NVIDIA's DLSSG without a
    // pending switch when the session started on it: Streamline's maximum is its own then.
    static int limitToProvider(int count);

    // Active provider's
    static bool isDx12Available();
    static bool isVulkanAvailable();
    static feature_version version();
    static feature_version extraVersion();
    static bool supportsDispatchFlags();
    static bool supportsInterpolationTime();
    static bool supportsCaptureList();
    static bool dx12OutputsWrittenLater();
    static VkImageLayout vkInputLayout();

    // Whether every provider in use (see getMaxFakeFramesCount) takes FrameInterpolation.InterpolationTime
    static bool supportsInterpolationTimeInUse();

    // Layout of the provider the handle runs on, it differs from the active one's while a switch is pending
    static VkImageLayout vkInputLayout(const NVSDK_NGX_Handle* InHandle);

    // Layout of the provider the Vulkan handles run on, for callers that don't hold the handle (Streamline's): a
    // handle not moved to the active provider yet gives its provider's, otherwise the active one's
    static VkImageLayout vkHandlesInputLayout();

    // TODO: nukem-specific, unify
    static void setDebugView(bool enabled);
    static void setInterpolatedOnly(bool enabled);

    static NVSDK_NGX_Result D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                       ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                       NVSDK_NGX_Version InSDKVersion);

    static NVSDK_NGX_Result D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                           ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                           const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo);

    static NVSDK_NGX_Result D3D12_Shutdown();

    static NVSDK_NGX_Result D3D12_Shutdown1(ID3D12Device* InDevice);

    static NVSDK_NGX_Result D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                       const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes);

    static NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle);

    static NVSDK_NGX_Result D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle);

    static NVSDK_NGX_Result D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                         const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                         NVSDK_NGX_FeatureRequirement* OutSupported);

    static NVSDK_NGX_Result D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                  const NVSDK_NGX_Handle* InFeatureHandle,
                                                  NVSDK_NGX_Parameter* InParameters,
                                                  PFN_NVSDK_NGX_ProgressCallback InCallback);

    static NVSDK_NGX_Result D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters);

    // Vulkan
    static NVSDK_NGX_Result VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                        VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                        PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                        const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                        NVSDK_NGX_Version InSDKVersion);

    static NVSDK_NGX_Result VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                            VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                            NVSDK_NGX_Version InSDKVersion,
                                            const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo);

    static NVSDK_NGX_Result VULKAN_Init_Ext2(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                             VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                             PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                             NVSDK_NGX_Version InSDKVersion,
                                             const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo);

    static NVSDK_NGX_Result VULKAN_Shutdown();

    static NVSDK_NGX_Result VULKAN_Shutdown1(VkDevice InDevice);

    static NVSDK_NGX_Result VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                        const NVSDK_NGX_Parameter* InParameters,
                                                        size_t* OutSizeInBytes);

    static NVSDK_NGX_Result VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                                 NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle);

    static NVSDK_NGX_Result VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList,
                                                  NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                                  NVSDK_NGX_Handle** OutHandle);

    static NVSDK_NGX_Result VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle);

    static NVSDK_NGX_Result VULKAN_GetFeatureRequirements(const VkInstance Instance,
                                                          const VkPhysicalDevice PhysicalDevice,
                                                          const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                          NVSDK_NGX_FeatureRequirement* OutSupported);

    static NVSDK_NGX_Result VULKAN_EvaluateFeature(VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
                                                   NVSDK_NGX_Parameter* InParameters,
                                                   PFN_NVSDK_NGX_ProgressCallback InCallback);

    static NVSDK_NGX_Result VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters);
};
