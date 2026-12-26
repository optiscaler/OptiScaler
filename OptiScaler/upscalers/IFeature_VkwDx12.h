#pragma once
#include "IFeature_Vk.h"

#include <menu/menu_overlay_vk.h>

#include <shaders/rcas/RCAS_Dx12.h>
#include <shaders/bias/Bias_Dx12.h>
#include <shaders/output_scaling/OS_Dx12.h>
#include <shaders/depth_transfer/DT_Vk.h>
#include <shaders/resource_copy/RC_Vk.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <vulkan/vulkan.h>

#ifdef VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan_win32.h>
#endif

#include <nvsdk_ngx_vk.h>
#include "IFeature_Dx12.h"

#include <with_dx12/vkd3d_queue.h>

#define VKDX12_BUFFER_COUNT 3

class IFeature_VkwDx12 : public virtual IFeature_Vk
{
    // Vulkan with D3D12 interop structures
    using QUERY_INDEX_BUFFERS = struct QUERY_INDEX_BUFFERS
    {
        VkCommandBuffer VulkanCopyCommandBuffer[VKDX12_BUFFER_COUNT] {};
        VkCommandPool VulkanCopyCommandPool[VKDX12_BUFFER_COUNT] {};
        VkCommandBuffer VulkanBarrierCommandBuffer[VKDX12_BUFFER_COUNT] {};
        VkCommandPool VulkanBarrierCommandPool[VKDX12_BUFFER_COUNT] {};
    };

    using VK_TEXTURE2D_RESOURCE_C = struct VK_TEXTURE2D_RESOURCE_C
    {
        VkFormat Format = VK_FORMAT_UNDEFINED;
        uint32_t Width = 0;
        uint32_t Height = 0;
        VkImage VkSourceImage = VK_NULL_HANDLE;
        VkImageView VkSourceImageView = VK_NULL_HANDLE;
        VkImageLayout VkSourceImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkAccessFlags VkSourceImageAccess = VK_ACCESS_NONE;
        VkImage VkSharedImage = VK_NULL_HANDLE;
        VkImageView VkSharedImageView = VK_NULL_HANDLE;
        VkImageLayout VkSharedImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkAccessFlags VkSharedImageAccess = VK_ACCESS_NONE;
        VkDeviceMemory VkSharedMemory = VK_NULL_HANDLE;
        ID3D12Resource* Dx12Resource = nullptr;
        HANDLE SharedHandle = NULL;
    };

    // Vulkan context - renamed to avoid conflicts
    VkDevice VulkanDevice = VK_NULL_HANDLE;
    VkPhysicalDevice VulkanPhysicalDevice = VK_NULL_HANDLE;
    VkInstance VulkanInstance = VK_NULL_HANDLE;
    VkQueue VulkanGraphicsQueue = VK_NULL_HANDLE;
    std::map<uint32_t, QUERY_INDEX_BUFFERS> VulkanQueueCommandBuffers;
    uint32_t ActiveQueueFamilyIndex = UINT32_MAX;

    PFN_vkGetInstanceProcAddr VulkanGIPA = nullptr;
    PFN_vkGetDeviceProcAddr VulkanGDPA = nullptr;

    // D3D12 context
    ID3D12CommandQueue* Dx12CommandQueue = nullptr;
    ID3D12CommandAllocator* Dx12CommandAllocator[VKDX12_BUFFER_COUNT] {};
    ID3D12GraphicsCommandList* Dx12CommandList[VKDX12_BUFFER_COUNT] {};
    ID3D12Fence* Dx12Fence = nullptr;
    HANDLE Dx12FenceEvent = nullptr;
    D3D12_COMMAND_LIST_TYPE Dx12CommandListType = D3D12_COMMAND_LIST_TYPE_DIRECT;

    // Shared resources
    VK_TEXTURE2D_RESOURCE_C vkColor = {};
    VK_TEXTURE2D_RESOURCE_C vkMv = {};
    VK_TEXTURE2D_RESOURCE_C vkDepth = {};
    VK_TEXTURE2D_RESOURCE_C vkReactive = {};
    VK_TEXTURE2D_RESOURCE_C vkExp = {};
    VK_TEXTURE2D_RESOURCE_C vkOut = {};

    // Vulkan synchronization for texture copies - using shared fence pattern like Dx11wDx12
    VkSemaphore vkSemaphoreTextureCopy[VKDX12_BUFFER_COUNT] {};
    VkSemaphore vkSemaphoreCopyBack[VKDX12_BUFFER_COUNT] {};
    ID3D12Fence* dx12FenceTextureCopy[VKDX12_BUFFER_COUNT] {};
    HANDLE vkSHForTextureCopy[VKDX12_BUFFER_COUNT] {};
    uint64_t _fenceValue = 0;
    uint64_t pendingResourceCopyValue = 0;

    // Used instead of dx12FenceTextureCopy and Dx12Fence when D3D12 is vkd3d-proton
    std::shared_ptr<Vkd3dQueue> vkd3dQueue;
    bool vkd3dQueueChecked = false;
    VkCommandBuffer registeredVirtualCommandBuffer = VK_NULL_HANDLE;
    bool commandListOpen = false;
    uint32_t _abortedWaits = 0;
    std::mutex EvaluateMutex;

    std::vector<DetailedGpuTime> detailedGpuTimes;

    // Copy shaders
    std::unique_ptr<ResourceCopy_Vk> ColorCopy = nullptr;
    std::unique_ptr<ResourceCopy_Vk> VelocityCopy = nullptr;
    std::unique_ptr<DepthTransfer_Vk> DT = nullptr;
    std::unique_ptr<ResourceCopy_Vk> DepthCopy = nullptr;
    std::unique_ptr<ResourceCopy_Vk> ReactiveCopy = nullptr;
    std::unique_ptr<ResourceCopy_Vk> ExpCopy = nullptr;
    std::unique_ptr<ResourceCopy_Vk> OutCopy = nullptr;
    std::unique_ptr<ResourceCopy_Vk> OutCopy2 = nullptr;

    // Vulkan function pointers for external memory
    PFN_vkGetMemoryWin32HandlePropertiesKHR vkGetMemoryWin32HandlePropertiesKHR = nullptr;
    PFN_vkImportSemaphoreWin32HandleKHR vkImportSemaphoreWin32HandleKHR = nullptr;

    // Helper methods
    std::optional<LUID> VulkanDeviceLuid();
    HRESULT CreateDx12Device();

    bool CreateSharedTexture(const VkImageCreateInfo& ImageInfo, VkImage& VulkanResource, VkDeviceMemory& VulkanMemory,
                             ID3D12Resource*& D3D12Resource, bool InOutput);
    bool CopyTextureFromVkToDx12(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Resource_VK* InParam,
                                 VK_TEXTURE2D_RESOURCE_C* OutResource, ResourceCopy_Vk* InCopyShader, bool InCopy,
                                 bool InDepth);
    bool ProcessVulkanTextures(VkCommandBuffer InCmdList, const NVSDK_NGX_Parameter* InParameters);
    // InView: only this rectangle is copied back, at the same place, nullptr copies the whole image
    bool CopyBackOutput(VkCommandBuffer InCmdBuffer, const Subrect* InView);
    void AbortPendingInterop(VkCommandBuffer InCmdBuffer, uint32_t InFrame);

    void ResourceBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                         D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState);
    void SetVkObjectName(VkDevice device, VkObjectType objectType, uint64_t objectHandle, const char* name);
    uint32_t FindVulkanMemoryTypeIndex(uint32_t MemoryTypeBits, VkMemoryPropertyFlags PropertyFlags);

    bool LoadVulkanExternalMemoryFunctions();
    bool CreateVulkanCommandBuffers(uint32_t queueFamilyIndex);
    bool CreateSharedFenceSemaphore();
    bool WaitForPreviousUpscale(uint32_t InFrame);

    void ReleaseSharedResources();
    // Lets the last upscale finish on D3D12
    void FinishPendingWork();
    void ReleaseSyncResources();
    void ReleaseSharedResource(VK_TEXTURE2D_RESOURCE_C& resource);

    template <typename F, typename Default> auto CallFeature(F&& f, Default&& def)
    {
        if (auto feature = dx12Feature.get(); feature)
            return f(feature);
        return def;
    }

  protected:
    std::unique_ptr<IFeature_Dx12> dx12Feature = nullptr;

    // vk w/dx12 can't be wrapped by the IFeature_Vk, needs its own Init and Evaluate
    bool InitInternal(VkCommandBuffer InCmdList, NVSDK_NGX_Parameter* InParameters) final { return false; };
    bool EvaluateInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters) final { return false; };

  public:
    bool Init(VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice, VkCommandBuffer InCmdList,
              PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA, NVSDK_NGX_Parameter* InParameters);

    bool Evaluate(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters);

    API Api() const override { return API::DX12; }
    bool IsWithDx12() override { return true; }
    VkDevice GetDevice() const override { return VulkanDevice; }

    std::optional<double> ReadUpscalerTime(void* unused) override
    {
        if (auto feature = dx12Feature.get(); feature && Dx12CommandQueue && UpscalerTime)
        {
            auto dx12UpscalerTime = feature->ReadUpscalerTime(Dx12CommandQueue);

            feature->ReadDetailedGpuTimes(Dx12CommandQueue, detailedGpuTimes);

            // Count up shader times that are included in upscalerWithInterop but not in dx12UpscalerTime
            double deductedUpscalerTime = 0.0;
            for (const auto& time : detailedGpuTimes)
            {
                if (!time.includedInUpscalerTime)
                    deductedUpscalerTime += time.time;
            }

            auto upscalerWithInterop = UpscalerTime->ReadInteropGpuTime();

            if (dx12UpscalerTime)
            {
                if (upscalerWithInterop)
                {
                    const double interopTime = *upscalerWithInterop - *dx12UpscalerTime - deductedUpscalerTime;

                    if (std::isfinite(interopTime) && interopTime > 0.0)
                    {
                        detailedGpuTimes.push_back({ "Interop", interopTime, true });
                        return *dx12UpscalerTime + interopTime;
                    }
                }

                // Vulkan timing has issue use Dx12 timing.
                return dx12UpscalerTime;
            }

            return upscalerWithInterop;
        }

        return std::nullopt;
    };

    void ReadDetailedGpuTimes(void* unused, std::vector<DetailedGpuTime>& detailedGpuTimes) override
    {
        // We already queried and prepared detailedGpuTimes in ReadUpscalerTime
        detailedGpuTimes = this->detailedGpuTimes;
    };

    feature_version Version() final
    {
        return CallFeature([](auto f) { return f->Version(); }, feature_version {});
    }

    size_t JitterCount() override
    {
        return CallFeature([](auto f) { return f->JitterCount(); }, size_t {});
    }

    void TickFrozenCheck(uint32_t presentPerEval = 1) override
    {
        if (auto feature = dx12Feature.get(); feature)
            return feature->TickFrozenCheck(presentPerEval);
    };

    bool IsFrozen() override
    {
        return CallFeature([](auto f) { return f->IsFrozen(); }, bool {});
    };
    bool UpdateOutputResolution(const NVSDK_NGX_Parameter* InParameters) override
    {
        return CallFeature([&](auto f) { return f->UpdateOutputResolution(InParameters); }, bool {});
    };
    uint32_t DisplayWidth() override
    {
        return CallFeature([](auto f) { return f->DisplayWidth(); }, uint32_t {});
    };
    uint32_t DisplayHeight() override
    {
        return CallFeature([](auto f) { return f->DisplayHeight(); }, uint32_t {});
    };
    uint32_t TargetWidth() override
    {
        return CallFeature([](auto f) { return f->TargetWidth(); }, uint32_t {});
    };
    uint32_t TargetHeight() override
    {
        return CallFeature([](auto f) { return f->TargetHeight(); }, uint32_t {});
    };
    uint32_t RenderWidth() override
    {
        return CallFeature([](auto f) { return f->RenderWidth(); }, uint32_t {});
    };
    uint32_t RenderHeight() override
    {
        return CallFeature([](auto f) { return f->RenderHeight(); }, uint32_t {});
    };
    NVSDK_NGX_PerfQuality_Value PerfQualityValue() override
    {
        return CallFeature([](auto f) { return f->PerfQualityValue(); }, NVSDK_NGX_PerfQuality_Value {});
    }
    bool IsInitParameters() override
    {
        return CallFeature([](auto f) { return f->IsInitParameters(); }, bool {});
    };
    bool IsInited() override
    {
        return CallFeature([](auto f) { return f->IsInited(); }, bool {});
    }
    float Sharpness() override
    {
        return CallFeature([](auto f) { return f->Sharpness(); }, float {});
    }
    bool HasColor() override
    {
        return CallFeature([](auto f) { return f->HasColor(); }, bool {});
    }
    bool HasDepth() override
    {
        return CallFeature([](auto f) { return f->HasDepth(); }, bool {});
    }
    bool HasMV() override
    {
        return CallFeature([](auto f) { return f->HasMV(); }, bool {});
    }
    bool HasTM() override
    {
        return CallFeature([](auto f) { return f->HasTM(); }, bool {});
    }
    bool AccessToReactiveMask() override
    {
        return CallFeature([](auto f) { return f->AccessToReactiveMask(); }, bool {});
    }
    bool HasExposure() override
    {
        return CallFeature([](auto f) { return f->HasExposure(); }, bool {});
    }
    bool HasOutput() override
    {
        return CallFeature([](auto f) { return f->HasOutput(); }, bool {});
    }
    bool ModuleLoaded() override
    {
        return CallFeature([](auto f) { return f->ModuleLoaded(); }, bool {});
    }
    long FrameCount() override
    {
        return CallFeature([](auto f) { return f->FrameCount(); }, long {});
    }
    bool DepthLinear() override
    {
        return CallFeature([](auto f) { return f->DepthLinear(); }, bool {});
    }
    bool AutoExposure() override
    {
        return CallFeature([](auto f) { return f->AutoExposure(); }, bool {});
    }
    bool DepthInverted() override
    {
        return CallFeature([](auto f) { return f->DepthInverted(); }, bool {});
    }
    bool DepthInfinite() override
    {
        return CallFeature([](auto f) { return f->DepthInfinite(); }, bool {});
    }
    bool IsHdr() override
    {
        return CallFeature([](auto f) { return f->IsHdr(); }, bool {});
    }
    bool JitteredMV() override
    {
        return CallFeature([](auto f) { return f->JitteredMV(); }, bool {});
    }
    bool LowResMV() override
    {
        return CallFeature([](auto f) { return f->LowResMV(); }, bool {});
    }
    bool SharpenEnabled() override
    {
        return CallFeature([](auto f) { return f->SharpenEnabled(); }, bool {});
    }

    IFeature_VkwDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~IFeature_VkwDx12();
};
