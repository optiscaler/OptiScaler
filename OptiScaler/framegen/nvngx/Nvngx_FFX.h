#pragma once
#include "IFGNvngx.h"
#include <ffx_framegeneration.h>
#include <d3d12.h>
#include <proxies/FfxApi_Proxy.h>
#include <shaders/region_convert/RegionConvert_Dx12.h>
#include <shaders/region_convert/RegionConvert_Vk.h>

struct Nvngx_FFX_Handle;

// DLSSG inputs that can need a converted copy, FFX has no subrects for them
enum class Nvngx_FFX_Input : uint32_t
{
    Depth,
    Velocity,
    Hudless,
    Count
};

// FFX entry points and resource handling of one graphics API
struct Nvngx_FFX_Api
{
    PfnFfxCreateContext CreateContext;
    PfnFfxDestroyContext DestroyContext;
    PfnFfxConfigure Configure;
    PfnFfxQuery Query;
    PfnFfxDispatch Dispatch;
    ffxReturnCode_t (*QueryFgVersions)(void* device, std::vector<uint64_t>& ids, std::vector<const char*>& names);
    FfxApiResource (*GetResource)(NVSDK_NGX_Parameter* InParameters, const char* name, uint32_t state);

    // State the caller's input is in, for the ones that aren't always in the same
    uint32_t (*GetInputState)(void* cmdList, const char* name, const FfxApiResource& resource);

    // The input converted to a texture of that size and FFX_API_SURFACE_FORMAT, without a resource when it failed.
    // field is empty for RegionConvertMode::Copy
    FfxApiResource (*Convert)(Nvngx_FFX_Handle* handle, void* cmdList, NVSDK_NGX_Parameter* InParameters,
                              Nvngx_FFX_Input input, const char* name, const FfxApiResource& source,
                              const char* fieldName, const FfxApiResource& field, const RegionConvertParams& params,
                              FfxApiDimensions2D size, uint32_t format);
    void (*CopyTexture)(void* cmdList, const FfxApiResource* Destination, const FfxApiResource* Source);
};

struct ffxContext_wrap
{
    // Replaced ones count until their delayed destroy ran
    static inline std::atomic_int alive = 0;

    ffxContext ctx = nullptr;
    PfnFfxDestroyContext destroy = nullptr;

    ffxContext_wrap(PfnFfxDestroyContext InDestroy) : destroy(InDestroy) { alive++; }

    ffxContext_wrap(const ffxContext_wrap&) = delete;
    ffxContext_wrap& operator=(const ffxContext_wrap&) = delete;

    ~ffxContext_wrap()
    {
        // Delayed destroys can run while the process exits
        if (ctx && !State::Instance().isShuttingDown)
        {
            auto retCode = destroy(&ctx, nullptr);

            if (retCode != FFX_API_RETURN_OK)
                LOG_WARN("Couldn't destroy FFX context");
        }

        alive--;
    }
};

// What an FFX context is made for, another one needs a new context
struct Nvngx_FFX_Setup
{
    uint32_t flags = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint32_t maxRenderWidth = 0;
    uint32_t maxRenderHeight = 0;
    uint32_t backbufferFormat = 0;
    uint32_t hudlessFormat = 0; // hudless format besides the backbuffer one, 0 for none
    int fgIndex = 0;            // FFX FG version, FfxFGIndex

    bool operator==(const Nvngx_FFX_Setup&) const = default;
};

struct Nvngx_FFX_Handle
{
    unsigned int Id;
    std::unique_ptr<ffxContext_wrap> fgContext {};
    ID3D12Device* device = nullptr; // DX12 only, holds a reference
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkPhysicalDevice vkPhysicalDevice = VK_NULL_HANDLE;

    // Of the graphics API in use, made when first needed
    std::unique_ptr<RegionConvert_Dx12> convertDx12[(size_t) Nvngx_FFX_Input::Count];
    std::unique_ptr<RegionConvert_Vk> convertVk[(size_t) Nvngx_FFX_Input::Count];

    Nvngx_FFX_Setup setup {};
    uint64_t lastFrameId = 0;
    std::optional<double> lastEvaluate {}; // ms
    bool historyLost = false;              // the frame before wasn't given to FFX
    bool createFailed = false;             // with the current setup
    int aliveAtFailure = 0;                // contexts there were then
    std::string lastNote;                  // last logged problem with the inputs

    // for HDR
    bool hdrRangeSet = false;
    float hdrMinLuminance = 0.0001f;
    float hdrMaxLuminance = 1000.0f;

    ~Nvngx_FFX_Handle()
    {
        // Context uses the device, it goes first
        fgContext.reset();

        if (device && !State::Instance().isShuttingDown)
            device->Release();
    }
};

class Nvngx_FFX : public IFGNvngx
{
  private:
    static inline std::atomic_uint32_t lastIdCreated = 0;
    static inline bool inited = false;

    static inline ID3D12Device* initDevice = nullptr;
    static inline VkDevice vkInitDevice = VK_NULL_HANDLE;
    static inline VkPhysicalDevice vkPhysicalDevice = VK_NULL_HANDLE;

    static bool Init();
    static bool InitVk();

    static NVSDK_NGX_Result CreateFeature(NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                          NVSDK_NGX_Handle** OutHandle, ID3D12Device* InDevice, VkDevice InVkDevice);

    NVSDK_NGX_Result Evaluate(const Nvngx_FFX_Api& api, ffxApiHeader* backend, void* device, void* cmdList,
                              Nvngx_FFX_Handle* InOurHandle, NVSDK_NGX_Parameter* InParameters);

  public:
    bool isDx12Available() override final { return Init(); };
    bool isVulkanAvailable() override final { return InitVk(); };

    // DX12
    NVSDK_NGX_Result D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                NVSDK_NGX_Version InSDKVersion) override;

    NVSDK_NGX_Result D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                    ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                    const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo) override;

    NVSDK_NGX_Result D3D12_Shutdown() override;

    NVSDK_NGX_Result D3D12_Shutdown1(ID3D12Device* InDevice) override;

    NVSDK_NGX_Result D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId, const NVSDK_NGX_Parameter* InParameters,
                                                size_t* OutSizeInBytes) override;

    NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                         NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) override;

    NVSDK_NGX_Result D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle) override;

    NVSDK_NGX_Result D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                  const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                  NVSDK_NGX_FeatureRequirement* OutSupported) override;

    NVSDK_NGX_Result D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                           const NVSDK_NGX_Handle* InFeatureHandle, NVSDK_NGX_Parameter* InParameters,
                                           PFN_NVSDK_NGX_ProgressCallback InCallback) override;

    NVSDK_NGX_Result D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters) override;

    // Vulkan
    NVSDK_NGX_Result VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                 VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                 PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                 const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                 NVSDK_NGX_Version InSDKVersion) override;

    NVSDK_NGX_Result VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                     VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                     NVSDK_NGX_Version InSDKVersion,
                                     const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo) override;

    NVSDK_NGX_Result VULKAN_Init_Ext2(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                      VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                      PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                      NVSDK_NGX_Version InSDKVersion,
                                      const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo) override;

    NVSDK_NGX_Result VULKAN_Shutdown() override;

    NVSDK_NGX_Result VULKAN_Shutdown1(VkDevice InDevice) override;

    NVSDK_NGX_Result VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId, const NVSDK_NGX_Parameter* InParameters,
                                                 size_t* OutSizeInBytes) override;

    NVSDK_NGX_Result VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                          NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) override;

    NVSDK_NGX_Result VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList, NVSDK_NGX_Feature InFeatureID,
                                           NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) override;

    NVSDK_NGX_Result VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle) override;

    NVSDK_NGX_Result VULKAN_GetFeatureRequirements(const VkInstance Instance, const VkPhysicalDevice PhysicalDevice,
                                                   const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                   NVSDK_NGX_FeatureRequirement* OutSupported) override;

    NVSDK_NGX_Result VULKAN_EvaluateFeature(VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
                                            NVSDK_NGX_Parameter* InParameters,
                                            PFN_NVSDK_NGX_ProgressCallback InCallback) override;

    NVSDK_NGX_Result VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters) override;

    int getMaxFakeFramesCount() override { return 1; }
    bool readsExtraInputs() override { return false; }
    bool readsDistortionField() override { return true; }
    FGNvngxReplacement getType() override { return FGNvngxReplacement::FFX; }
};
