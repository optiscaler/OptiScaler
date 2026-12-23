#include "pch.h"
#include "Nvngx_Native.h"

#include <NVNGX_Parameter.h>
#include <proxies/Nvngx_Proxy.h>

// Vulkan objects of the game's NGX init, NVNGX_DLSS_Vk.cpp uses them to start the runtime when it isn't yet
extern VkInstance vkInstance;
extern VkPhysicalDevice vkPD;
extern VkDevice vkDevice;
extern PFN_vkGetInstanceProcAddr vkGIPA;
extern PFN_vkGetDeviceProcAddr vkGDPA;

// Scratch buffer size the NGX entry points report for features the runtime doesn't size
constexpr size_t DefaultScratchBufferSize = 52428800;

bool Nvngx_Native::SetReportedMaxFakeFrames(int count)
{
    int expected = 0;
    return count > 0 && _reportedMaxFakeFrames.compare_exchange_strong(expected, count);
}

bool Nvngx_Native::IsMaxFakeFramesKnown() const { return _reportedMaxFakeFrames.load() > 0; }

int Nvngx_Native::getMaxFakeFramesCount()
{
    const int reported = _reportedMaxFakeFrames.load();
    return reported > 0 ? reported : UnknownMaxFakeFrames;
}

bool Nvngx_Native::isDx12Available()
{
    return Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::NVNGXModule() != nullptr &&
           NVNGXProxy::IsDx12Inited();
}

bool Nvngx_Native::isVulkanAvailable()
{
    return Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::NVNGXModule() != nullptr &&
           NVNGXProxy::IsVulkanInited();
}

NVSDK_NGX_Result Nvngx_Native::CreateFromParameters(API api, void* cmdList, VkDevice vkDevice_,
                                                    NVSDK_NGX_Feature InFeatureID, NVNGX_Parameters* InParameters,
                                                    NVSDK_NGX_Handle** OutHandle)
{
    if (InParameters == nullptr || OutHandle == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    const bool dx12 = api == API::DX12;

    auto allocate = dx12 ? NVNGXProxy::D3D12_AllocateParameters() : NVNGXProxy::VULKAN_AllocateParameters();
    auto destroy = dx12 ? NVNGXProxy::D3D12_DestroyParameters() : NVNGXProxy::VULKAN_DestroyParameters();

    NVSDK_NGX_Parameter* nativeParameters = nullptr;

    if ((dx12 ? !isDx12Available() : !isVulkanAvailable()) || allocate == nullptr || destroy == nullptr ||
        allocate(&nativeParameters) != NVSDK_NGX_Result_Success || nativeParameters == nullptr)
    {
        LOG_ERROR("Can't get a parameter table from the NGX runtime");
        return NVSDK_NGX_Result_Fail;
    }

    InParameters->CopyTo(nativeParameters);

    NVSDK_NGX_Result result;

    if (dx12)
    {
        result = D3D12_CreateFeature((ID3D12GraphicsCommandList*) cmdList, InFeatureID, nativeParameters, OutHandle);
    }
    else if (vkDevice_ != VK_NULL_HANDLE)
    {
        result = VULKAN_CreateFeature1(vkDevice_, (VkCommandBuffer) cmdList, InFeatureID, nativeParameters, OutHandle);
    }
    else
    {
        result = VULKAN_CreateFeature((VkCommandBuffer) cmdList, InFeatureID, nativeParameters, OutHandle);
    }

    destroy(nativeParameters);

    return result;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                          ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                          NVSDK_NGX_Version InSDKVersion)
{
    return isDx12Available() ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                              ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                              const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    return isDx12Available() ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_Shutdown() { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_Native::D3D12_Shutdown1(ID3D12Device* InDevice) { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_Native::D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                          const NVSDK_NGX_Parameter* InParameters,
                                                          size_t* OutSizeInBytes)
{
    if (OutSizeInBytes == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    *OutSizeInBytes = DefaultScratchBufferSize;
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                   NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (InCmdList == nullptr || OutHandle == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // The runtime starts here with OptiScaler's own app id when the game's init didn't start it
    ID3D12Device* device = nullptr;
    if (!NVNGXProxy::IsDx12Inited() && SUCCEEDED(InCmdList->GetDevice(IID_PPV_ARGS(&device))) && device != nullptr)
        device->Release();

    if (Config::Instance()->DLSSEnabled.value_or_default() && (NVNGXProxy::IsDx12Inited() || device != nullptr) &&
        NVNGXProxy::InitDx12(device) && NVNGXProxy::D3D12_CreateFeature() != nullptr)
    {
        LOG_INFO("Native NGX CreateFeature for feature {}", (int) InFeatureID);
        return Util::RunWithStackHeadroom(
            [&] { return NVNGXProxy::D3D12_CreateFeature()(InCmdList, InFeatureID, InParameters, OutHandle); });
    }

    LOG_WARN("Native NGX CreateFeature not available for feature {}", (int) InFeatureID);
    return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::D3D12_ReleaseFeature() != nullptr)
        return NVNGXProxy::D3D12_ReleaseFeature()(InHandle);

    return NVSDK_NGX_Result_FAIL_FeatureNotFound;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                            const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                            NVSDK_NGX_FeatureRequirement* OutSupported)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::D3D12_GetFeatureRequirements() != nullptr)
        return NVNGXProxy::D3D12_GetFeatureRequirements()(Adapter, FeatureDiscoveryInfo, OutSupported);

    return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

NVSDK_NGX_Result Nvngx_Native::D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                     const NVSDK_NGX_Handle* InFeatureHandle,
                                                     NVSDK_NGX_Parameter* InParameters,
                                                     PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::D3D12_EvaluateFeature() != nullptr)
        return NVNGXProxy::D3D12_EvaluateFeature()(InCmdList, InFeatureHandle, InParameters, InCallback);

    return NVSDK_NGX_Result_FAIL_FeatureNotFound;
}

// The runtime fills its own tables, Nvngx_FG takes its callbacks from those
NVSDK_NGX_Result Nvngx_Native::D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                           VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                           PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                           const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                           NVSDK_NGX_Version InSDKVersion)
{
    return isVulkanAvailable() ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                               VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                               NVSDK_NGX_Version InSDKVersion,
                                               const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    return isVulkanAvailable() ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_Init_Ext2(unsigned long long InApplicationId,
                                                const wchar_t* InApplicationDataPath, VkInstance InInstance,
                                                VkPhysicalDevice InPD, VkDevice InDevice,
                                                PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                                NVSDK_NGX_Version InSDKVersion,
                                                const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    return isVulkanAvailable() ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_Shutdown() { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_Native::VULKAN_Shutdown1(VkDevice InDevice) { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_Native::VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                           const NVSDK_NGX_Parameter* InParameters,
                                                           size_t* OutSizeInBytes)
{
    return D3D12_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                                    NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() &&
        NVNGXProxy::InitVulkan(vkInstance, vkPD, vkDevice, vkGIPA, vkGDPA) &&
        NVNGXProxy::VULKAN_CreateFeature() != nullptr)
    {
        auto result = Util::RunWithStackHeadroom(
            [&] { return NVNGXProxy::VULKAN_CreateFeature()(InCmdBuffer, InFeatureID, InParameters, OutHandle); });
        LOG_INFO("Native VULKAN_CreateFeature result for ({0}): {1:X}", (int) InFeatureID, (UINT) result);
        return result;
    }

    LOG_ERROR("Native VULKAN_CreateFeature not available for feature {}", (int) InFeatureID);
    return NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList,
                                                     NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                                     NVSDK_NGX_Handle** OutHandle)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() &&
        NVNGXProxy::InitVulkan(vkInstance, vkPD, vkDevice, vkGIPA, vkGDPA) &&
        NVNGXProxy::VULKAN_CreateFeature1() != nullptr)
    {
        auto result = Util::RunWithStackHeadroom(
            [&]
            { return NVNGXProxy::VULKAN_CreateFeature1()(InDevice, InCmdList, InFeatureID, InParameters, OutHandle); });
        LOG_INFO("Native VULKAN_CreateFeature1 result for ({0}): {1:X}", (int) InFeatureID, (UINT) result);
        return result;
    }

    LOG_ERROR("Native VULKAN_CreateFeature1 not available for feature {}", (int) InFeatureID);
    return NVSDK_NGX_Result_Fail;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::VULKAN_ReleaseFeature() != nullptr)
        return NVNGXProxy::VULKAN_ReleaseFeature()(InHandle);

    return NVSDK_NGX_Result_FAIL_FeatureNotFound;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_GetFeatureRequirements(const VkInstance Instance,
                                                             const VkPhysicalDevice PhysicalDevice,
                                                             const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                             NVSDK_NGX_FeatureRequirement* OutSupported)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::VULKAN_GetFeatureRequirements() != nullptr)
        return NVNGXProxy::VULKAN_GetFeatureRequirements()(Instance, PhysicalDevice, FeatureDiscoveryInfo,
                                                           OutSupported);

    return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_EvaluateFeature(VkCommandBuffer InCmdList,
                                                      const NVSDK_NGX_Handle* InFeatureHandle,
                                                      NVSDK_NGX_Parameter* InParameters,
                                                      PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::VULKAN_EvaluateFeature() != nullptr)
        return NVNGXProxy::VULKAN_EvaluateFeature()(InCmdList, InFeatureHandle, InParameters, InCallback);

    return NVSDK_NGX_Result_FAIL_FeatureNotFound;
}

NVSDK_NGX_Result Nvngx_Native::VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    return NVSDK_NGX_Result_Success;
}
