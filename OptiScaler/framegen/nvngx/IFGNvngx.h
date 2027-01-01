#pragma once
#include <NVNGX_Parameter.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>
#include <OptiTypes.h>
#include <nvsdk_ngx_defs.h>
#include <State.h>

constexpr unsigned int NVNGX_PROVIDER_ID_OFFSET = 2000000;

class IFGNvngx
{
  protected:
    feature_version _version { 0, 0, 0 };

  public:
    // FG overlap (framegen/overlap/FGOverlapCore_Dx12.h). Reported by the provider among its PopulateParameters
    // parameters, unsigned int 1: it takes the three below at MultiFrameIndex 1 of a set
    static constexpr const char* SupportsCaptureListParameter = "OptiScaler.DLSSG.SupportsCaptureList";
    // void*, an open ID3D12GraphicsCommandList of the type and device of the evaluate's, executed right before it, null
    // when there's none. The provider records every read of the caller inputs of the whole set into it.
    static constexpr const char* CaptureListParameter = "OptiScaler.DLSSG.CaptureList";
    // unsigned int, OptiScaler sets 0 before the evaluate, the provider 1 when evaluates 2..n of the set read no caller
    // input: they're captured in the capture list or in the evaluate's own list
    static constexpr const char* InputsCapturedParameter = "OptiScaler.DLSSG.InputsCaptured";
    // unsigned int, OptiScaler sets 0 before the evaluate, the provider 1 when the capture is in the capture list (not
    // when it refused the list and captured in the evaluate's list)
    static constexpr const char* CaptureListUsedParameter = "OptiScaler.DLSSG.CaptureListUsed";
    // unsigned int, OptiScaler sets 0 before a D3D12 evaluate, the provider 1 when it writes this evaluate's outputs
    // with a command list of its own that runs after the one it got (dx12OutputsWrittenLater)
    static constexpr const char* OutputsWrittenLaterParameter = "OptiScaler.DLSSG.OutputsWrittenLater";

    virtual feature_version version() { return _version; };

    virtual ~IFGNvngx() = default;

    virtual int getMaxFakeFramesCount() = 0;
    virtual FGNvngxReplacement getType() = 0;
    virtual bool isDx12Available() = 0;
    virtual bool isVulkanAvailable() = 0;
    virtual feature_version extraVersion() { return {}; }; // extra version the provider may want to report

    // Whether the provider takes the DLSSG.DispatchFlags of DLSS Enabler's frame generation: antighosting, HUD handling
    // and debug views
    virtual bool supportsDispatchFlags() { return false; }

    // Whether the provider reports FrameInterpolation.SupportsInterpolationTime: FrameInterpolation.InterpolationTime
    // in (0, 1) then places a generated frame instead of MultiFrameIndex / (MultiFrameCount + 1)
    virtual bool supportsInterpolationTime() { return false; }

    // Whether the provider reports SupportsCaptureListParameter: it captures the caller inputs of a set for the FG
    // overlap itself (FGOverlapCore_Dx12's cooperative tier)
    virtual bool supportsCaptureList() { return false; }

    // Whether the provider reads DLSSG.UI, UIAlpha, NoWarp or BidirectionalDistortionField. The FG overlap doesn't have
    // to copy them for one that doesn't
    virtual bool readsExtraInputs() { return true; }

    // The same for BidirectionalDistortionField alone, for a provider that reads only that one of them
    virtual bool readsDistortionField() { return readsExtraInputs(); }

    // Whether the provider fills the DLSSG outputs on D3D12 with a command list of its own, which runs after the one
    // the evaluate got. What is recorded into that one after the evaluate can't read or change the outputs then
    virtual bool dx12OutputsWrittenLater() { return false; }

    // Layout the provider reads DLSSG.Depth, MVecs and HUDLess in on Vulkan. Streamline hands them over as copy
    // destinations.
    virtual VkImageLayout vkInputLayout() { return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; }

    // D3D12
    virtual NVSDK_NGX_Result D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                        ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                        NVSDK_NGX_Version InSDKVersion) = 0;
    virtual NVSDK_NGX_Result D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                            ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                            const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo) = 0;
    virtual NVSDK_NGX_Result D3D12_Shutdown() = 0;
    virtual NVSDK_NGX_Result D3D12_Shutdown1(ID3D12Device* InDevice) = 0;
    virtual NVSDK_NGX_Result D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                        const NVSDK_NGX_Parameter* InParameters,
                                                        size_t* OutSizeInBytes) = 0;
    virtual NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                 NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) = 0;
    virtual NVSDK_NGX_Result D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle) = 0;
    virtual NVSDK_NGX_Result D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                          const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                          NVSDK_NGX_FeatureRequirement* OutSupported) = 0;
    virtual NVSDK_NGX_Result D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                   const NVSDK_NGX_Handle* InFeatureHandle,
                                                   NVSDK_NGX_Parameter* InParameters,
                                                   PFN_NVSDK_NGX_ProgressCallback InCallback) = 0;
    virtual NVSDK_NGX_Result D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters) = 0;

    // Vulkan
    virtual NVSDK_NGX_Result VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                         VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                         PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                         const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                         NVSDK_NGX_Version InSDKVersion)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                             VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                             NVSDK_NGX_Version InSDKVersion,
                                             const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_Init_Ext2(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                              VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                              PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                              NVSDK_NGX_Version InSDKVersion,
                                              const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_Shutdown() { return NVSDK_NGX_Result_FAIL_FeatureNotSupported; };
    virtual NVSDK_NGX_Result VULKAN_Shutdown1(VkDevice InDevice) { return NVSDK_NGX_Result_FAIL_FeatureNotSupported; };
    virtual NVSDK_NGX_Result VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                         const NVSDK_NGX_Parameter* InParameters,
                                                         size_t* OutSizeInBytes)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                                  NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList,
                                                   NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                                   NVSDK_NGX_Handle** OutHandle)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_GetFeatureRequirements(const VkInstance Instance,
                                                           const VkPhysicalDevice PhysicalDevice,
                                                           const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                           NVSDK_NGX_FeatureRequirement* OutSupported)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_EvaluateFeature(VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
                                                    NVSDK_NGX_Parameter* InParameters,
                                                    PFN_NVSDK_NGX_ProgressCallback InCallback)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
    virtual NVSDK_NGX_Result VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
    {
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    };
};
