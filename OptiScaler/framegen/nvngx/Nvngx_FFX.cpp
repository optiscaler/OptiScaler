#include "pch.h"
#include "Nvngx_FFX.h"

#include <NVNGX_Parameter.h>
#include <nvsdk_ngx_vk.h>

#include "proxies/Nvngx_Proxy.h"
#include "proxies/Ntdll_Proxy.h"
#include <proxies/FfxApi_Proxy.h>
#include <numbers>
#include <misc/IdentifyGpu.h>
#include <hooks/Vulkan_Hooks.h>
#include <framegen/ffx/FSRFG_Vk.h>
#include <fsr4/FSR4DriverProviderVk.h>
#include <framegen/overlap/FGOverlap.h>
#include "NvngxReprojection_Dx12.h"

using Microsoft::WRL::ComPtr;

bool Nvngx_FFX::Init()
{
    if (inited)
        return true;

    constexpr bool sendNotification = false;
    if (!FfxApiProxy::IsFGReady(sendNotification))
        FfxApiProxy::InitFfxDx12();

    if (!FfxApiProxy::IsFGReady())
    {
        LOG_ERROR("Couldn't get FG ready");
        return false;
    }

    inited = true;

    LOG_INFO("Nvngx FFX initialized");

    return inited;
}

bool Nvngx_FFX::InitVk()
{
    if (!FfxApiProxy::IsFGReadyVk())
        FfxApiProxy::InitFfxVk();

    // Driver provided ML FG works without the FFX SDK
    const bool driverFg = FSR4DriverProviderVk::InitFg();

    if (!FfxApiProxy::IsFGReadyVk() && !driverFg)
    {
        LOG_ERROR("Couldn't get Vulkan FG ready");
        return false;
    }

    return true;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                       ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                       NVSDK_NGX_Version InSDKVersion)
{
    return D3D12_Init_Ext(InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                           ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                           const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    if (!Init())
        return NVSDK_NGX_Result_Fail;

    initDevice = InDevice;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_Shutdown() { return D3D12_Shutdown1(nullptr); }

NVSDK_NGX_Result Nvngx_FFX::D3D12_Shutdown1(ID3D12Device* InDevice) { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_FFX::D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                       const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes)
{
    if (!OutSizeInBytes)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    *OutSizeInBytes = 0;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::CreateFeature(NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                          NVSDK_NGX_Handle** OutHandle, ID3D12Device* InDevice, VkDevice InVkDevice)
{
    if (!OutHandle || !InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InFeatureID != NVSDK_NGX_Feature_FrameGeneration)
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;

    // Can't create FFX context yet, missing data
    auto handle = new Nvngx_FFX_Handle {
        .Id = lastIdCreated++,
        .device = InDevice,
        .vkDevice = InVkDevice,
        .vkPhysicalDevice = InVkDevice != VK_NULL_HANDLE ? vkPhysicalDevice : VK_NULL_HANDLE,
    };

    *OutHandle = (NVSDK_NGX_Handle*) handle;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (!Init())
        return NVSDK_NGX_Result_Fail;

    if (!InCmdList)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    ID3D12Device* pDevice = nullptr;

    if (InCmdList->GetDevice(IID_PPV_ARGS(&pDevice)) != S_OK)
        return NVSDK_NGX_Result_FAIL_PlatformError;

    auto result = CreateFeature(InFeatureID, InParameters, OutHandle, pDevice, VK_NULL_HANDLE);

    if (result != NVSDK_NGX_Result_Success)
        pDevice->Release();

    return result;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    Nvngx_FFX_Handle* InOurHandle = (Nvngx_FFX_Handle*) InHandle;

    if (!InOurHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // These defer their own release, and know when the device goes away before it
    for (auto& convert : InOurHandle->convertDx12)
        convert.reset();

    for (auto& convert : InOurHandle->convertVk)
        convert.reset();

    // FFX can still have work in flight, the destructor releases the context and then the device
    Util::DelayedDestroy(std::unique_ptr<Nvngx_FFX_Handle>(InOurHandle));

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                         const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                         NVSDK_NGX_FeatureRequirement* OutSupported)
{
    if (!OutSupported)
        return NVSDK_NGX_Result_Fail;

    OutSupported->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
    OutSupported->MinHWArchitecture = 0x0;
    strcpy_s(OutSupported->MinOSVersion, "10.0.0");

    return NVSDK_NGX_Result_Success;
}

// FFX only interpolates a hudless of the backbuffer's precision group, as its GetFormatPrecisionGroup says
static int FormatPrecisionGroup(uint32_t format)
{
    switch (format)
    {
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_TYPELESS:
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT:
    case FFX_API_SURFACE_FORMAT_R32G32B32_FLOAT:
        return 0;
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_TYPELESS:
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT:
        return 1;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_TYPELESS:
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM:
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_TYPELESS:
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM:
        return 2;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_SNORM:
        return 3;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB:
    case FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB:
        return 4;
    case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT:
        return 5;
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS:
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM:
        return 6;
    case FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP:
        return 7;
    default:
        return -1;
    }
}

static void fgLogCallback(uint32_t type, const wchar_t* message)
{
    auto message_str = wstring_to_string(std::wstring(message));

    if (type == FFX_API_MESSAGE_TYPE_ERROR)
        spdlog::error("FFX FG Callback: {}", message_str);
    else if (type == FFX_API_MESSAGE_TYPE_WARNING)
        spdlog::warn("FFX FG Callback: {}", message_str);
}

static D3D12_RESOURCE_STATES GetD3D12State(FfxApiResourceState state)
{
    switch (state)
    {
    case FFX_API_RESOURCE_STATE_COMMON:
        return D3D12_RESOURCE_STATE_COMMON;
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS:
        return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case FFX_API_RESOURCE_STATE_COMPUTE_READ:
        return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_READ:
        return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        return (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    case FFX_API_RESOURCE_STATE_COPY_SRC:
        return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case FFX_API_RESOURCE_STATE_COPY_DEST:
        return D3D12_RESOURCE_STATE_COPY_DEST;
    case FFX_API_RESOURCE_STATE_GENERIC_READ:
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    case FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT:
        return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    case FFX_API_RESOURCE_STATE_RENDER_TARGET:
        return D3D12_RESOURCE_STATE_RENDER_TARGET;
    default:
        return D3D12_RESOURCE_STATE_COMMON;
    }
}

static void CopyTextureDx12(void* CommandList, const FfxApiResource* Destination, const FfxApiResource* Source)
{
    const auto cmdList12 = static_cast<ID3D12GraphicsCommandList*>(CommandList);

    D3D12_RESOURCE_BARRIER barriers[2] = {};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barriers[0].Transition.pResource = static_cast<ID3D12Resource*>(Destination->resource); // Destination
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = GetD3D12State((FfxApiResourceState) Destination->state);
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;

    barriers[1] = barriers[0];
    barriers[1].Transition.pResource = static_cast<ID3D12Resource*>(Source->resource); // Source
    barriers[1].Transition.StateBefore = GetD3D12State((FfxApiResourceState) Source->state);
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;

    cmdList12->ResourceBarrier(2, barriers);
    cmdList12->CopyResource(barriers[0].Transition.pResource, barriers[1].Transition.pResource);
    std::swap(barriers[0].Transition.StateBefore, barriers[0].Transition.StateAfter);
    std::swap(barriers[1].Transition.StateBefore, barriers[1].Transition.StateAfter);
    cmdList12->ResourceBarrier(2, barriers);
}

static void CopyTextureVk(void* CommandList, const FfxApiResource* Destination, const FfxApiResource* Source)
{
    const auto cmdBuffer = static_cast<VkCommandBuffer>(CommandList);
    const auto dst = static_cast<VkImage>(Destination->resource);
    const auto src = static_cast<VkImage>(Source->resource);
    const auto dstLayout = FSRFG_Vk::GetLayout(Destination->state);
    const auto srcLayout = FSRFG_Vk::GetLayout(Source->state);

    // Only color images get copied, VK_FORMAT_UNDEFINED barriers the color aspect
    IFGFeature_Vk::ImageBarrier(cmdBuffer, dst, VK_FORMAT_UNDEFINED, dstLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    IFGFeature_Vk::ImageBarrier(cmdBuffer, src, VK_FORMAT_UNDEFINED, srcLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    VkImageCopy region {};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstSubresource = region.srcSubresource;
    region.extent = { Source->description.width, Source->description.height, 1 };
    vkCmdCopyImage(cmdBuffer, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &region);

    IFGFeature_Vk::ImageBarrier(cmdBuffer, dst, VK_FORMAT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dstLayout);
    IFGFeature_Vk::ImageBarrier(cmdBuffer, src, VK_FORMAT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcLayout);
}

static FfxApiResource GetResourceDx12(NVSDK_NGX_Parameter* InParameters, const char* name, uint32_t state)
{
    ID3D12Resource* resource = nullptr;
    InParameters->Get(name, &resource);
    return ffxApiGetResourceDX12(resource, state);
}

static FfxApiResource GetResourceVk(NVSDK_NGX_Parameter* InParameters, const char* name, uint32_t state)
{
    NVSDK_NGX_Resource_VK* resource = nullptr;
    InParameters->Get(name, (void**) &resource);

    if (!resource)
        return {};

    const auto& info = resource->Resource.ImageViewInfo;

    FfxApiResourceDescription desc {};
    desc.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    desc.format = ffxApiGetSurfaceFormatVK(info.Format);
    desc.width = info.Width;
    desc.height = info.Height;
    desc.depth = 1;
    desc.mipCount = 1;
    desc.usage = (resource->ReadWrite || state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS)
                     ? FFX_API_RESOURCE_USAGE_UAV
                     : FFX_API_RESOURCE_USAGE_READ_ONLY;

    if (ffxApiIsDepthFormat(info.Format))
        desc.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;

    return ffxApiGetResourceVK(info.Image, desc, state);
}

static uint32_t GetFfxState(D3D12_RESOURCE_STATES state)
{
    if (state == D3D12_RESOURCE_STATE_COMMON)
        return FFX_API_RESOURCE_STATE_COMMON;

    // FFX reads the inputs in it, one that is readable already needs no barrier whatever else it can be used for
    if (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        return FFX_API_RESOURCE_STATE_COMPUTE_READ;

    switch (state)
    {
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS:
        return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE:
        return FFX_API_RESOURCE_STATE_PIXEL_READ;
    case D3D12_RESOURCE_STATE_COPY_SOURCE:
        return FFX_API_RESOURCE_STATE_COPY_SRC;
    case D3D12_RESOURCE_STATE_RENDER_TARGET:
        return FFX_API_RESOURCE_STATE_RENDER_TARGET;
    default:
        return FFX_API_RESOURCE_STATE_COPY_DEST;
    }
}

static uint32_t GetInputStateDx12(void* cmdList, const char* name, const FfxApiResource& resource)
{
    // The reprojection ran before and left them in COPY_DEST
    if (resource.resource == nullptr || NvngxReprojection_Dx12::Enabled())
        return FFX_API_RESOURCE_STATE_COPY_DEST;

    // Streamline's copies are in COPY_DEST, but images tagged as valid until present come in the game's state
    const auto listType = static_cast<ID3D12GraphicsCommandList*>(cmdList)->GetType();
    return GetFfxState(
        FGOverlap::CurrentHost()->SourceState(name, static_cast<ID3D12Resource*>(resource.resource), listType, false));
}

static uint32_t GetInputStateVk(void* cmdList, const char* name, const FfxApiResource& resource)
{
    return FFX_API_RESOURCE_STATE_COPY_DEST;
}

// Formats the inputs get converted to
static DXGI_FORMAT GetConvertFormatDx12(uint32_t format)
{
    switch (format)
    {
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case FFX_API_SURFACE_FORMAT_R16G16_FLOAT:
        return DXGI_FORMAT_R16G16_FLOAT;
    case FFX_API_SURFACE_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

static VkFormat GetConvertFormatVk(uint32_t format)
{
    switch (format)
    {
    case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT:
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT:
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case FFX_API_SURFACE_FORMAT_R16G16_FLOAT:
        return VK_FORMAT_R16G16_SFLOAT;
    case FFX_API_SURFACE_FORMAT_R32_FLOAT:
        return VK_FORMAT_R32_SFLOAT;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

static const char* ConvertNames[] = { "NvngxFFX_Depth", "NvngxFFX_Velocity", "NvngxFFX_Hudless" };

// Moves the inputs a conversion reads into the state for it, and back
static void BarrierForConvertDx12(ID3D12GraphicsCommandList* cmdList, const FfxApiResource& source,
                                  const FfxApiResource& field, bool toRead)
{
    constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER barriers[2] {};
    UINT count = 0;

    for (const auto* input : { &source, &field })
    {
        const auto state = GetD3D12State((FfxApiResourceState) input->state);

        if (input->resource == nullptr || state == readState)
            continue;

        barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(
            static_cast<ID3D12Resource*>(input->resource), toRead ? state : readState, toRead ? readState : state);
    }

    if (count > 0)
        cmdList->ResourceBarrier(count, barriers);
}

static FfxApiResource ConvertDx12(Nvngx_FFX_Handle* handle, void* cmdList, NVSDK_NGX_Parameter* InParameters,
                                  Nvngx_FFX_Input input, const char* name, const FfxApiResource& source,
                                  const char* fieldName, const FfxApiResource& field, const RegionConvertParams& params,
                                  FfxApiDimensions2D size, uint32_t format)
{
    const auto cmdList12 = static_cast<ID3D12GraphicsCommandList*>(cmdList);
    const auto targetFormat = GetConvertFormatDx12(format);
    auto& convert = handle->convertDx12[(size_t) input];

    if (convert == nullptr)
        convert = std::make_unique<RegionConvert_Dx12>(ConvertNames[(size_t) input], handle->device);

    if (!convert->IsInit() || targetFormat == DXGI_FORMAT_UNKNOWN)
        return {};

    BarrierForConvertDx12(cmdList12, source, field, true);
    auto result =
        convert->Dispatch(cmdList12, static_cast<ID3D12Resource*>(source.resource),
                          static_cast<ID3D12Resource*>(field.resource), params, size.width, size.height, targetFormat);
    BarrierForConvertDx12(cmdList12, source, field, false);

    return result != nullptr ? ffxApiGetResourceDX12(result, FFX_API_RESOURCE_STATE_COMPUTE_READ) : FfxApiResource {};
}

static FfxApiResource ConvertVk(Nvngx_FFX_Handle* handle, void* cmdList, NVSDK_NGX_Parameter* InParameters,
                                Nvngx_FFX_Input input, const char* name, const FfxApiResource& source,
                                const char* fieldName, const FfxApiResource& field, const RegionConvertParams& params,
                                FfxApiDimensions2D size, uint32_t format)
{
    const auto cmdBuffer = static_cast<VkCommandBuffer>(cmdList);
    const auto targetFormat = GetConvertFormatVk(format);
    auto& convert = handle->convertVk[(size_t) input];

    NVSDK_NGX_Resource_VK* sourceVk = nullptr;
    NVSDK_NGX_Resource_VK* fieldVk = nullptr;
    InParameters->Get(name, (void**) &sourceVk);

    if (field.resource != nullptr)
        InParameters->Get(fieldName, (void**) &fieldVk);

    if (convert == nullptr)
    {
        convert = std::make_unique<RegionConvert_Vk>(ConvertNames[(size_t) input], handle->vkDevice,
                                                     handle->vkPhysicalDevice);
    }

    if (!convert->IsInit() || sourceVk == nullptr || targetFormat == VK_FORMAT_UNDEFINED)
        return {};

    auto barrier = [&](const NVSDK_NGX_Resource_VK* resource, uint32_t state, bool toRead)
    {
        if (resource == nullptr)
            return;

        const auto& info = resource->Resource.ImageViewInfo;
        const auto layout = FSRFG_Vk::GetLayout(state);
        constexpr auto readLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        IFGFeature_Vk::ImageBarrier(cmdBuffer, info.Image, info.Format, toRead ? layout : readLayout,
                                    toRead ? readLayout : layout);
    };

    barrier(sourceVk, source.state, true);
    barrier(fieldVk, field.state, true);

    const bool converted =
        convert->Dispatch(cmdBuffer, sourceVk->Resource.ImageViewInfo.ImageView,
                          fieldVk != nullptr ? fieldVk->Resource.ImageViewInfo.ImageView : VK_NULL_HANDLE, params,
                          size.width, size.height, targetFormat);

    barrier(sourceVk, source.state, false);
    barrier(fieldVk, field.state, false);

    if (!converted)
        return {};

    FfxApiResourceDescription desc {};
    desc.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    desc.format = format;
    desc.width = size.width;
    desc.height = size.height;
    desc.depth = 1;
    desc.mipCount = 1;
    desc.usage = FFX_API_RESOURCE_USAGE_READ_ONLY;

    return ffxApiGetResourceVK(convert->GetImage(), desc, FFX_API_RESOURCE_STATE_COMPUTE_READ);
}

static constexpr Nvngx_FFX_Api ApiDx12 {
    FfxApiProxy::D3D12_CreateContext,
    FfxApiProxy::D3D12_DestroyContext,
    FfxApiProxy::D3D12_Configure,
    FfxApiProxy::D3D12_Query,
    FfxApiProxy::D3D12_Dispatch,
    [](void* device, std::vector<uint64_t>& ids, std::vector<const char*>& names)
    { return FfxApiProxy::D3D12_QueryFgVersions(device, ids, names); },
    GetResourceDx12,
    GetInputStateDx12,
    ConvertDx12,
    CopyTextureDx12,
};

static constexpr Nvngx_FFX_Api ApiVk {
    FfxApiProxy::VULKAN_CreateContext,
    FfxApiProxy::VULKAN_DestroyContext,
    FfxApiProxy::VULKAN_Configure,
    FfxApiProxy::VULKAN_Query,
    FfxApiProxy::VULKAN_Dispatch,
    [](void* device, std::vector<uint64_t>& ids, std::vector<const char*>& names)
    { return FfxApiProxy::VULKAN_QueryFgVersions(device, ids, names); },
    GetResourceVk,
    GetInputStateVk,
    ConvertVk,
    CopyTextureVk,
};

// Implementation used as baseline
// https://github.com/Nukem9/dlssg-to-fsr3/blob/0e253f63c3c66ee7582406bfa3dec698df7ab2c1/source/maindll/FFFrameInterpolator.cpp
bool QueryHDRLuminanceRange(NVSDK_NGX_Parameter* InParameters, Nvngx_FFX_Handle* handle)
{
    if (handle->hdrRangeSet)
        return true;

    // Microsoft DirectX 12 HDR sample
    // https://github.com/microsoft/DirectX-Graphics-Samples/blob/b5f92e2251ee83db4d4c795b3cba5d470c52eaf8/Samples/Desktop/D3D12HDR/src/D3D12HDR.cpp#L1064
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIOutput> output = nullptr;

    if (CreateDXGIFactory1(IID_PPV_ARGS(&factory)) == S_OK)
    {
        ComPtr<IDXGIAdapter> adapter;
        IdentifyGpu::getHardwareAdapter(factory.Get(), adapter.GetAddressOf(), D3D_FEATURE_LEVEL_12_0);

        // Then check the first HDR-capable output
        for (uint32_t j = 0; adapter != nullptr && adapter->EnumOutputs(j, &output) == S_OK; j++)
        {
            if (IDXGIOutput6* output6; output->QueryInterface(IID_PPV_ARGS(&output6)) == S_OK)
            {
                DXGI_OUTPUT_DESC1 outputDesc = {};
                output6->GetDesc1(&outputDesc);
                output6->Release();

                if (outputDesc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && !handle->hdrRangeSet)
                {
                    handle->hdrMinLuminance = outputDesc.MinLuminance;
                    handle->hdrMaxLuminance = outputDesc.MaxLuminance;
                    handle->hdrRangeSet = true;
                }
            }
        }
    }

    // Keep using hardcoded defaults even if we didn't find a valid output
    handle->hdrRangeSet = true;

    LOG_INFO("Using assumed HDR luminance range: {} to {} nits", handle->hdrMinLuminance, handle->hdrMaxLuminance);

    return true;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                  const NVSDK_NGX_Handle* InFeatureHandle,
                                                  NVSDK_NGX_Parameter* InParameters,
                                                  PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    // This is our handle so can cast away const
    Nvngx_FFX_Handle* InOurHandle = (Nvngx_FFX_Handle*) InFeatureHandle;

    if (!InParameters || !InOurHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (!Init())
        return NVSDK_NGX_Result_Fail;

    ffxCreateBackendDX12Desc backendDesc {};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backendDesc.device = InOurHandle->device;

    return Evaluate(ApiDx12, &backendDesc.header, InOurHandle->device, InCmdList, InOurHandle, InParameters);
}

// Part of a DLSSG input the game wants used
struct InputRect
{
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;

    bool SameSize(const InputRect& other) const { return width == other.width && height == other.height; }
};

// The subrect of the first prefix that has a usable one, otherwise the whole resource
static InputRect GetSubrect(NVSDK_NGX_Parameter* InParameters, std::initializer_list<std::string> prefixes,
                            const FfxApiResource& resource)
{
    for (const auto& prefix : prefixes)
    {
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t width = 0;
        uint32_t height = 0;

        InParameters->Get((prefix + "SubrectBaseX").c_str(), &x);
        InParameters->Get((prefix + "SubrectBaseY").c_str(), &y);
        InParameters->Get((prefix + "SubrectWidth").c_str(), &width);
        InParameters->Get((prefix + "SubrectHeight").c_str(), &height);

        if (width != 0 && height != 0 && (uint64_t) x + width <= resource.description.width &&
            (uint64_t) y + height <= resource.description.height)
        {
            return { (int32_t) x, (int32_t) y, width, height };
        }
    }

    return { 0, 0, resource.description.width, resource.description.height };
}

static RegionConvertParams GetRegion(const InputRect& source, const InputRect& target)
{
    RegionConvertParams params {};
    params.sourceOffset[0] = source.x;
    params.sourceOffset[1] = source.y;
    params.sourceSize[0] = (int32_t) source.width;
    params.sourceSize[1] = (int32_t) source.height;
    params.targetOffset[0] = target.x;
    params.targetOffset[1] = target.y;
    params.targetSize[0] = (int32_t) target.width;
    params.targetSize[1] = (int32_t) target.height;

    return params;
}

// Format a hudless is converted to when FFX can't take it with the backbuffer, 0 when it can't be stored
static uint32_t GetHudlessTargetFormat(int precisionGroup)
{
    switch (precisionGroup)
    {
    case 0:
        return FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT;
    case 1:
        return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case 2:
        return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case 5:
        return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
    case 6:
        return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    default:
        return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

struct CameraFrustum
{
    float nearPlane = 0.0f;
    float farPlane = 0.0f;
    float verticalFov = 0.0f;
    bool infinite = false;
};

// Values the game left unset come as 0 or FLT_MAX
static bool IsSet(float value) { return std::isfinite(value) && value > 0.0f && value < 1.0e30f; }

// Past this the depth has no precision left to tell the far plane from an infinite one
static constexpr float InfiniteFarRatio = 1.0e6f;

static bool GetFrustumFromProjection(NVSDK_NGX_Parameter* InParameters, bool depthInverted, CameraFrustum& frustum)
{
    uint32_t orthographic = 0;
    InParameters->Get("DLSSG.OrthoProjection", &orthographic);

    void* viewToClip = nullptr;

    if (orthographic != 0 || InParameters->Get("DLSSG.CameraViewToClip", &viewToClip) != NVSDK_NGX_Result_Success ||
        viewToClip == nullptr)
    {
        return false;
    }

    // a 0 0 0
    // 0 b 0 0
    // 0 0 c e
    // 0 0 d 0
    float m[4][4];
    memcpy(m, viewToClip, sizeof(m));

    const double b = m[1][1];
    const double c = m[2][2];
    const double d = m[3][2];
    const double e = m[2][3];

    // Also turns down the empty and identity matrices of RTX Remix games
    if (std::abs(e) != 1.0 || m[3][3] != 0.0f || !std::isfinite(b) || b == 0.0 || !std::isfinite(c) ||
        !std::isfinite(d) || d == 0.0)
    {
        return false;
    }

    // Distances at which the depth is 0 and 1, an infinite plane is where the division fails
    const double atZero = c != 0.0 ? -d / (c * e) : INFINITY;
    const double atOne = (1.0 - c * e) != 0.0 ? d / (1.0 - c * e) : INFINITY;

    const double nearPlane = depthInverted ? atOne : atZero;
    const double farPlane = depthInverted ? atZero : atOne;

    // Not the case when the matrix doesn't match the depth
    if (!IsSet((float) nearPlane))
        return false;

    frustum.nearPlane = (float) nearPlane;
    frustum.infinite = !std::isfinite(farPlane) || farPlane <= 0.0 || farPlane > nearPlane * InfiniteFarRatio;
    frustum.farPlane = frustum.infinite ? 0.0f : (float) farPlane;
    frustum.verticalFov = (float) (2.0 * std::atan(1.0 / std::abs(b)));

    return frustum.infinite || farPlane > nearPlane;
}

static CameraFrustum GetFrustum(NVSDK_NGX_Parameter* InParameters, bool depthInverted)
{
    CameraFrustum frustum {};

    // The projection is what the game renders with. The separate values are of no use to DLSSG and often wrong:
    // Unreal's near and far aren't the ones of its projection, and its FOV is the horizontal one
    if (!GetFrustumFromProjection(InParameters, depthInverted, frustum))
    {
        InParameters->Get("DLSSG.CameraNear", &frustum.nearPlane);
        InParameters->Get("DLSSG.CameraFar", &frustum.farPlane);
        InParameters->Get("DLSSG.CameraFOV", &frustum.verticalFov);

        // Some games give them swapped for inverted depth
        if (IsSet(frustum.farPlane) && frustum.nearPlane > frustum.farPlane)
            std::swap(frustum.nearPlane, frustum.farPlane);

        // RTX Remix games give a FOV of 0
        if (!IsSet(frustum.verticalFov))
            frustum.verticalFov = 90.0f;

        // Some games give degrees, some radians
        if (frustum.verticalFov > 10.0f)
            frustum.verticalFov *= std::numbers::pi_v<float> / 180.0f;

        if (!IsSet(frustum.nearPlane))
            frustum.nearPlane = 0.1f;

        frustum.infinite =
            !IsSet(frustum.farPlane) || (double) frustum.farPlane > (double) frustum.nearPlane * InfiniteFarRatio;
    }

    // FFX's setupDeviceDepthToViewSpaceDepthParams needs a far plane behind the near one even if it isn't used
    if (frustum.infinite || frustum.farPlane <= frustum.nearPlane)
        frustum.farPlane = frustum.nearPlane + 1.0f;

    return frustum;
}

static bool GetVector(NVSDK_NGX_Parameter* InParameters, const std::string& name, float (&out)[3])
{
    static const char* axes[] = { "X", "Y", "Z" };

    for (int i = 0; i < 3; i++)
    {
        if (InParameters->Get((name + axes[i]).c_str(), &out[i]) != NVSDK_NGX_Result_Success ||
            !std::isfinite(out[i]) || std::abs(out[i]) >= 1.0e30f)
        {
            return false;
        }
    }

    return true;
}

// False when the vector has no direction
static bool Normalize(float (&vector)[3])
{
    const float length = std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);

    if (!std::isfinite(length) || length < 1.0e-6f)
        return false;

    for (auto& value : vector)
        value /= length;

    return true;
}

NVSDK_NGX_Result Nvngx_FFX::Evaluate(const Nvngx_FFX_Api& api, ffxApiHeader* backend, void* device, void* cmdList,
                                     Nvngx_FFX_Handle* InOurHandle, NVSDK_NGX_Parameter* InParameters)
{
    auto getInput = [&](const char* name)
    {
        auto resource = api.GetResource(InParameters, name, FFX_API_RESOURCE_STATE_COPY_DEST);
        resource.state = api.GetInputState(cmdList, name, resource);
        return resource;
    };

    // Logged once per change
    auto note = [&](const std::string& text)
    {
        if (!text.empty() && text != InOurHandle->lastNote)
            LOG_WARN("{}", text);

        InOurHandle->lastNote = text;
    };

    const auto backbuffer = api.GetResource(InParameters, "DLSSG.Backbuffer", FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const auto outputFfx =
        api.GetResource(InParameters, "DLSSG.OutputInterpolated", FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto outputReal = api.GetResource(InParameters, "DLSSG.OutputReal", FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

    const bool debugView = Config::Instance()->FGDebugView.value_or_default();

    // Both outputs always get a frame, whatever was in them would flicker
    auto finish = [&](bool generated)
    {
        // Only fake frames get the debug view, show it for the real one too to prevent flickering
        if (outputReal.resource && generated && debugView)
            api.CopyTexture(cmdList, &outputReal, &outputFfx);
        else if (outputReal.resource && backbuffer.resource)
            api.CopyTexture(cmdList, &outputReal, &backbuffer);

        if (!generated && outputFfx.resource && backbuffer.resource)
            api.CopyTexture(cmdList, &outputFfx, &backbuffer);

        InOurHandle->historyLost = !generated;
    };

    if (!backbuffer.resource || !outputFfx.resource)
    {
        note("No backbuffer or output, can't generate");
        InOurHandle->historyLost = true;
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }

    uint32_t enableInterpolation = 1;
    InParameters->Get("DLSSG.EnableInterp", &enableInterpolation);

    if (enableInterpolation == 0)
    {
        finish(false);
        return NVSDK_NGX_Result_Success;
    }

    auto depth = getInput("DLSSG.Depth");
    auto motionVectors = getInput("DLSSG.MVecs");

    // Games stop tagging these in menus and videos. Reported as a success, a failed frame can make Streamline stop.
    if (!depth.resource || !motionVectors.resource)
    {
        note("No depth or motion vectors, repeating the frame");
        finish(false);
        return NVSDK_NGX_Result_Success;
    }

    std::string problem;

    uint32_t depthInverted = 0;
    InParameters->Get("DLSSG.DepthInverted", &depthInverted);

    uint32_t hdr = 0;
    InParameters->Get("DLSSG.ColorBuffersHDR", &hdr);

    const InputRect displayRect { 0, 0, outputFfx.description.width, outputFfx.description.height };
    const auto backbufferRect = GetSubrect(InParameters, { "DLSSG.InputBackbuffer", "DLSSG.Backbuffer" }, backbuffer);

    // FFX takes no subrects of these. The depth's size is the render resolution.
    const auto depthRect = GetSubrect(InParameters, { "DLSSG.Depth" }, depth);
    const auto velocityRect = GetSubrect(InParameters, { "DLSSG.MVecs" }, motionVectors);
    const InputRect renderRect { 0, 0, depthRect.width, depthRect.height };

    // Turns motion vectors into pixels of their own resolution
    float velocityScale[2] = { 1.0f, 1.0f };
    InParameters->Get("DLSSG.MvecScaleX", &velocityScale[0]);
    InParameters->Get("DLSSG.MvecScaleY", &velocityScale[1]);

    const float velocityToUv[2] = { velocityScale[0] / velocityRect.width, velocityScale[1] / velocityRect.height };

    constexpr const char* fieldName = "DLSSG.BidirectionalDistortionField";
    const auto field = getInput(fieldName);
    const auto fieldRect = GetSubrect(InParameters, { fieldName }, field);
    bool displayResVelocity = false;

    if (field.resource)
    {
        // The image is distorted, depth and motion vectors aren't. FFX has an input for the field, but only finds the
        // motion vectors with it and uses them undistorted. Both get distorted here instead, to fit the image like
        // without the effect. RG leads from a distorted pixel to its undistorted one, in the units of the motion
        // vectors and possibly in a low precision format. BA, the way back, isn't needed.
        uint32_t lowPrecision = 0;
        float precisionScale = 1.0f;
        float precisionBias = 0.0f;
        InParameters->Get("DLSSG.BidirectionalDistortionFieldLowPrecision.IsLowPrecision", &lowPrecision);

        if (lowPrecision != 0)
        {
            InParameters->Get("DLSSG.BidirectionalDistortionFieldLowPrecision.Scale", &precisionScale);
            InParameters->Get("DLSSG.BidirectionalDistortionFieldLowPrecision.Bias", &precisionBias);
        }

        auto depthParams = GetRegion(depthRect, renderRect);
        depthParams.mode = RegionConvertMode::Distort;
        depthParams.fieldOffset[0] = fieldRect.x;
        depthParams.fieldOffset[1] = fieldRect.y;
        depthParams.fieldSize[0] = (int32_t) fieldRect.width;
        depthParams.fieldSize[1] = (int32_t) fieldRect.height;

        auto velocityParams = GetRegion(velocityRect, renderRect);

        for (int i = 0; i < 2; i++)
        {
            depthParams.fieldScale[i] = precisionScale * velocityToUv[i];
            depthParams.fieldBias[i] = precisionBias * velocityToUv[i];
            velocityParams.fieldOffset[i] = depthParams.fieldOffset[i];
            velocityParams.fieldSize[i] = depthParams.fieldSize[i];
            velocityParams.fieldScale[i] = depthParams.fieldScale[i];
            velocityParams.fieldBias[i] = depthParams.fieldBias[i];
            velocityParams.scale[i] = velocityToUv[i];
            velocityScale[i] = 1.0f;
        }

        velocityParams.mode = RegionConvertMode::DistortVelocity;

        depth =
            api.Convert(InOurHandle, cmdList, InParameters, Nvngx_FFX_Input::Depth, "DLSSG.Depth", depth, fieldName,
                        field, depthParams, { renderRect.width, renderRect.height }, FFX_API_SURFACE_FORMAT_R32_FLOAT);
        motionVectors = api.Convert(InOurHandle, cmdList, InParameters, Nvngx_FFX_Input::Velocity, "DLSSG.MVecs",
                                    motionVectors, fieldName, field, velocityParams,
                                    { renderRect.width, renderRect.height }, FFX_API_SURFACE_FORMAT_R16G16_FLOAT);
    }
    else
    {
        if (depthRect.x != 0 || depthRect.y != 0)
        {
            depth = api.Convert(InOurHandle, cmdList, InParameters, Nvngx_FFX_Input::Depth, "DLSSG.Depth", depth,
                                nullptr, {}, GetRegion(depthRect, renderRect), { renderRect.width, renderRect.height },
                                FFX_API_SURFACE_FORMAT_R32_FLOAT);
        }

        // FFX takes them at render or display resolution. When those are the same both ways are too, then it doesn't
        // need a new context for a change of the render resolution.
        displayResVelocity = velocityRect.SameSize(displayRect) && !velocityRect.SameSize(renderRect);

        if (velocityRect.x != 0 || velocityRect.y != 0 || (!displayResVelocity && !velocityRect.SameSize(renderRect)))
        {
            const auto& target = displayResVelocity ? displayRect : renderRect;

            motionVectors = api.Convert(InOurHandle, cmdList, InParameters, Nvngx_FFX_Input::Velocity, "DLSSG.MVecs",
                                        motionVectors, nullptr, {}, GetRegion(velocityRect, target),
                                        { target.width, target.height }, FFX_API_SURFACE_FORMAT_R16G16_FLOAT);

            velocityScale[0] = velocityToUv[0] * target.width;
            velocityScale[1] = velocityToUv[1] * target.height;
        }
    }

    if (!depth.resource || !motionVectors.resource)
    {
        note("Couldn't convert the depth or motion vectors");
        finish(false);
        return NVSDK_NGX_Result_Fail;
    }

    // Hudless, FFX compares it with the backbuffer pixel by pixel
    auto hudless = getInput("DLSSG.HUDLess");

    if (hudless.resource)
    {
        const auto hudlessRect = GetSubrect(InParameters, { "DLSSG.HUDLess" }, hudless);
        const auto backbufferGroup = FormatPrecisionGroup(backbuffer.description.format);
        const auto hudlessGroup = FormatPrecisionGroup(hudless.description.format);

        const bool wholeSize =
            hudless.description.width == displayRect.width && hudless.description.height == displayRect.height;
        const bool sameArea = hudlessRect.SameSize(backbufferRect);
        const bool aligned =
            wholeSize && (!sameArea || (hudlessRect.x == backbufferRect.x && hudlessRect.y == backbufferRect.y));

        if (!aligned || backbufferGroup == -1 || hudlessGroup != backbufferGroup)
        {
            const auto targetFormat = GetHudlessTargetFormat(backbufferGroup);

            if ((aligned || sameArea) && targetFormat != FFX_API_SURFACE_FORMAT_UNKNOWN)
            {
                auto params = aligned ? GetRegion(displayRect, displayRect) : GetRegion(hudlessRect, backbufferRect);
                params.encodeSrgb = hudless.description.format == FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB ||
                                    hudless.description.format == FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB;

                hudless =
                    api.Convert(InOurHandle, cmdList, InParameters, Nvngx_FFX_Input::Hudless, "DLSSG.HUDLess", hudless,
                                nullptr, {}, params, { displayRect.width, displayRect.height }, targetFormat);
            }
            else
            {
                problem = std::format("Ignoring a hudless of {}x{}, format {}, it doesn't fit the {}x{} backbuffer of "
                                      "format {}",
                                      hudlessRect.width, hudlessRect.height, hudless.description.format,
                                      backbufferRect.width, backbufferRect.height, backbuffer.description.format);
                hudless = {};
            }
        }
    }

    note(problem);

    const auto frustum = GetFrustum(InParameters, depthInverted != 0);

    Nvngx_FFX_Setup setup {};
    setup.displayWidth = displayRect.width;
    setup.displayHeight = displayRect.height;
    setup.backbufferFormat = backbuffer.description.format;

    // Usually the display size is the most, but games can render at more. Stays at the most seen.
    const bool sameDisplay = InOurHandle->setup.displayWidth == setup.displayWidth &&
                             InOurHandle->setup.displayHeight == setup.displayHeight;
    setup.maxRenderWidth =
        std::max({ displayRect.width, renderRect.width, sameDisplay ? InOurHandle->setup.maxRenderWidth : 0u });
    setup.maxRenderHeight =
        std::max({ displayRect.height, renderRect.height, sameDisplay ? InOurHandle->setup.maxRenderHeight : 0u });

    if (hudless.resource && hudless.description.format != setup.backbufferFormat)
    {
        setup.hudlessFormat = hudless.description.format;
    }
    else if (InOurHandle->setup.hudlessFormat != setup.backbufferFormat &&
             FormatPrecisionGroup(InOurHandle->setup.hudlessFormat) == FormatPrecisionGroup(setup.backbufferFormat))
    {
        // Keeps the previous hudless format while it still fits the backbuffer
        setup.hudlessFormat = InOurHandle->setup.hudlessFormat;
    }

    if (hdr)
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;

    if (depthInverted)
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;

    if (frustum.infinite)
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;

    if (uint32_t mvsJittered = 0;
        InParameters->Get("DLSSG.MvecJittered", &mvsJittered) == NVSDK_NGX_Result_Success && mvsJittered)
    {
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    }

    if (displayResVelocity)
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;

    if (Config::Instance()->FGAsync.value_or_default())
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;

    if (spdlog::default_logger()->level() == SPDLOG_LEVEL_TRACE)
        setup.flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;

    // FFX can have a limit of contexts, 3.1 on Vulkan takes two. One that didn't fit gets its chance when a replaced
    // one is gone.
    const bool retry = InOurHandle->createFailed && ffxContext_wrap::alive < InOurHandle->aliveAtFailure;
    const bool recreate = State::Instance().fgChanged || setup != InOurHandle->setup || retry;

    // A failed frame can make Streamline stop, it doesn't have to when the context is only late
    auto failCreate = [&]()
    {
        finish(false);
        return InOurHandle->aliveAtFailure > 1 ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
    };

    if (recreate)
    {
        InOurHandle->createFailed = false;

        if (InOurHandle->fgContext && InOurHandle->fgContext->ctx)
        {
            LOG_DEBUG("Recreating the context, flags: {:X} -> {:X}, size: {}x{} -> {}x{}, format: {} -> {}, hudless "
                      "format: {} -> {}",
                      InOurHandle->setup.flags, setup.flags, InOurHandle->setup.displayWidth,
                      InOurHandle->setup.displayHeight, setup.displayWidth, setup.displayHeight,
                      InOurHandle->setup.backbufferFormat, setup.backbufferFormat, InOurHandle->setup.hudlessFormat,
                      setup.hudlessFormat);

            Util::DelayedDestroy(std::move(InOurHandle->fgContext));
        }

        InOurHandle->setup = setup;
    }
    else if (InOurHandle->createFailed)
    {
        return failCreate();
    }

    State::Instance().fgChanged = false;

    if (!InOurHandle->fgContext)
        InOurHandle->fgContext = std::make_unique<ffxContext_wrap>(api.DestroyContext);

    if (InOurHandle->fgContext->ctx == nullptr)
    {
        api.QueryFgVersions(device, State::Instance().ffxFGVersionIds, State::Instance().ffxFGVersionNames);

        if (State::Instance().ffxFGVersionIds.empty())
        {
            LOG_ERROR("No FFX FG version found");
            InOurHandle->createFailed = true;
            InOurHandle->aliveAtFailure = 0;
            return failCreate();
        }

        ffxCreateContextDescFrameGeneration createFg {};
        createFg.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        createFg.displaySize = { setup.displayWidth, setup.displayHeight };
        createFg.maxRenderSize = { setup.maxRenderWidth, setup.maxRenderHeight };
        createFg.flags = setup.flags;
        createFg.backBufferFormat = setup.backbufferFormat;
        createFg.header.pNext = backend;

        ffxCreateContextDescFrameGenerationHudless hudlessDesc {};

        if (setup.hudlessFormat != 0)
        {
            hudlessDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
            hudlessDesc.hudlessBackBufferFormat = setup.hudlessFormat;

            hudlessDesc.header.pNext = createFg.header.pNext;
            createFg.header.pNext = &hudlessDesc.header;
        }

        {
            if (Config::Instance()->FfxFGIndex.value_or_default() < 0 ||
                Config::Instance()->FfxFGIndex.value_or_default() >= State::Instance().ffxFGVersionIds.size())
                Config::Instance()->FfxFGIndex.set_volatile_value(0);

            ffxOverrideVersion override = { 0 };
            override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            override.versionId = State::Instance().ffxFGVersionIds[Config::Instance()->FfxFGIndex.value_or_default()];

            backend->pNext = &override.header;

            const auto versionName =
                State::Instance().ffxFGVersionNames[Config::Instance()->FfxFGIndex.value_or_default()];
            _version.parse_version(versionName);
            LOG_INFO("Creating FFX FG {}, display: {}x{}, max render: {}x{}, flags: {:X}", versionName,
                     setup.displayWidth, setup.displayHeight, setup.maxRenderWidth, setup.maxRenderHeight, setup.flags);

            ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
            ScopedSkipHeapCapture skipHeapCapture {};
            ffxReturnCode_t retCode = api.CreateContext(&InOurHandle->fgContext->ctx, &createFg.header, nullptr);

            // The override is only valid during creation
            backend->pNext = nullptr;

            if (retCode != FFX_API_RETURN_OK)
            {
                LOG_ERROR("Failed to create FFX context: {:X}", retCode);

                // Only retry on change, failed create context seems to leak memory
                InOurHandle->createFailed = true;
                InOurHandle->aliveAtFailure = ffxContext_wrap::alive;
                return failCreate();
            }
        }
    }

    uint32_t reset = 0;
    InParameters->Get("DLSSG.Reset", &reset);

    // Frames can go by without an evaluate, like when FG is turned off for a while
    const double now = Util::MillisecondsNow();
    double frameTime = InOurHandle->lastEvaluate.has_value() ? now - InOurHandle->lastEvaluate.value() : 0.0;
    InOurHandle->lastEvaluate = now;

    if (InOurHandle->historyLost || frameTime > 500.0)
        reset = 1;

    if (frameTime <= 0.0 || frameTime > 500.0)
        frameTime = 1000.0 / 60.0;

    InOurHandle->lastFrameId++; // TODO: somehow grab the proper one

    ffxConfigureDescFrameGeneration configureDesc {};
    configureDesc.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configureDesc.frameGenerationEnabled = true;
    configureDesc.allowAsyncWorkloads = Config::Instance()->FGAsync.value_or_default();
    configureDesc.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;

    if (debugView)
        configureDesc.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;

    configureDesc.frameID = InOurHandle->lastFrameId;
    configureDesc.generationRect = { backbufferRect.x, backbufferRect.y, (int32_t) backbufferRect.width,
                                     (int32_t) backbufferRect.height };

    if (hudless.resource)
        configureDesc.HUDLessColor = hudless;

    auto retCode = api.Configure(&InOurHandle->fgContext->ctx, &configureDesc.header);

    if (retCode != FFX_API_RETURN_OK)
    {
        LOG_ERROR("Failed to configure FFX");
        finish(false);
        return NVSDK_NGX_Result_Fail;
    }

    ffxConfigureDescGlobalDebug1 fgLogging = {};
    fgLogging.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
    fgLogging.fpMessage = &fgLogCallback;
    fgLogging.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
    ffxReturnCode_t loggingRetCode = api.Configure(&InOurHandle->fgContext->ctx, &fgLogging.header);

    ffxDispatchDescFrameGenerationPrepareCameraInfo dfgCameraData {};
    dfgCameraData.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
    dfgCameraData.header.pNext = backend;

    // Without usable vectors the struct isn't linked, the driver's FSR 4 FG falls back to FSR 3 for an empty one
    const bool cameraSuccess = GetVector(InParameters, "DLSSG.CameraPos", dfgCameraData.cameraPosition) &&
                               GetVector(InParameters, "DLSSG.CameraUp", dfgCameraData.cameraUp) &&
                               GetVector(InParameters, "DLSSG.CameraRight", dfgCameraData.cameraRight) &&
                               GetVector(InParameters, "DLSSG.CameraFwd", dfgCameraData.cameraForward) &&
                               Normalize(dfgCameraData.cameraUp) && Normalize(dfgCameraData.cameraRight) &&
                               Normalize(dfgCameraData.cameraForward);

    ffxDispatchDescFrameGenerationPrepare dispatchPrepareDesc {};
    dispatchPrepareDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;

    if (cameraSuccess)
        dispatchPrepareDesc.header.pNext = &dfgCameraData.header;
    else
        dispatchPrepareDesc.header.pNext = backend;

    dispatchPrepareDesc.commandList = cmdList;
    dispatchPrepareDesc.frameID = InOurHandle->lastFrameId;
    dispatchPrepareDesc.flags = 0;
    dispatchPrepareDesc.renderSize = { renderRect.width, renderRect.height };

    InParameters->Get("DLSSG.JitterOffsetX", &dispatchPrepareDesc.jitterOffset.x);
    InParameters->Get("DLSSG.JitterOffsetY", &dispatchPrepareDesc.jitterOffset.y);

    dispatchPrepareDesc.motionVectorScale = { velocityScale[0], velocityScale[1] };

    dispatchPrepareDesc.viewSpaceToMetersFactor = 1.0f; // TODO: try query
    dispatchPrepareDesc.frameTimeDelta = (float) frameTime;

    dispatchPrepareDesc.cameraNear = frustum.nearPlane;
    dispatchPrepareDesc.cameraFar = frustum.farPlane;
    dispatchPrepareDesc.cameraFovAngleVertical = frustum.verticalFov;

    dispatchPrepareDesc.motionVectors = motionVectors;
    dispatchPrepareDesc.depth = depth;

    LOG_TRACE("render: {}x{}, velocity: {}x{}, scale: {} {}, near: {}, far: {}{}, fov: {}, hudless: {}, camera: {}, "
              "reset: {}",
              renderRect.width, renderRect.height, velocityRect.width, velocityRect.height, velocityScale[0],
              velocityScale[1], frustum.nearPlane, frustum.farPlane, frustum.infinite ? " (infinite)" : "",
              frustum.verticalFov, hudless.resource != nullptr, cameraSuccess, reset);
    LOG_TRACE("backbuffer: {}x{}, used: {}x{} at {},{}, distortion field: {}x{}, used: {}x{} at {},{}",
              backbuffer.description.width, backbuffer.description.height, backbufferRect.width, backbufferRect.height,
              backbufferRect.x, backbufferRect.y, field.description.width, field.description.height, fieldRect.width,
              fieldRect.height, fieldRect.x, fieldRect.y);

    retCode = api.Dispatch(&InOurHandle->fgContext->ctx, &dispatchPrepareDesc.header);

    if (retCode != FFX_API_RETURN_OK)
    {
        LOG_ERROR("Failed to dispatch[1] FFX");
        finish(false);
        return NVSDK_NGX_Result_Fail;
    }

    ffxDispatchDescFrameGeneration dispatchDesc {};
    dispatchDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    // dispatchDesc.header.pNext = &dispatchPrepareDesc.header;

    dispatchDesc.commandList = cmdList;
    dispatchDesc.frameID = InOurHandle->lastFrameId;

    // A 16-bit float HDR backbuffer is scRGB
    if (!hdr)
        dispatchDesc.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    else if (FormatPrecisionGroup(backbuffer.description.format) == 1)
        dispatchDesc.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
    else
        dispatchDesc.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ;

    if (hdr && QueryHDRLuminanceRange(InParameters, InOurHandle))
    {

        dispatchDesc.minMaxLuminance[0] = InOurHandle->hdrMinLuminance;
        dispatchDesc.minMaxLuminance[1] = InOurHandle->hdrMaxLuminance;
    }
    else
    {
        dispatchDesc.minMaxLuminance[0] = 0.0001f;
        dispatchDesc.minMaxLuminance[1] = 1000.0f;
    }

    dispatchDesc.numGeneratedFrames = 1;
    dispatchDesc.outputs[0] = outputFfx;
    dispatchDesc.presentColor = backbuffer;
    dispatchDesc.reset = reset != 0;

    dispatchDesc.generationRect = configureDesc.generationRect;

    retCode = api.Dispatch(&InOurHandle->fgContext->ctx, &dispatchDesc.header);

    if (retCode != FFX_API_RETURN_OK)
    {
        LOG_ERROR("Failed to dispatch[2] FFX");
        finish(false);
        return NVSDK_NGX_Result_Fail;
    }

    finish(true);
    return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result GetCurrentSettingsCallback(Nvngx_FFX_Handle* InHandle, NVSDK_NGX_Parameter* InParameters)
{
    if (!InHandle || !InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    InParameters->Set("DLSSG.MustCallEval", 1);
    InParameters->Set("DLSSG.BurstCaptureRunning", 0);

    return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result EstimateVRAMCallback(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                             uint32_t, uint32_t, size_t* EstimatedSize)
{
    // Assume 300MB
    if (EstimatedSize)
        *EstimatedSize = 300 * 1024 * 1024;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    if (!InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    InParameters->Set("DLSSG.GetCurrentSettingsCallback", &GetCurrentSettingsCallback);
    InParameters->Set("DLSSG.EstimateVRAMCallback", &EstimateVRAMCallback);

    // if (inited) // Query FFX
    InParameters->Set("DLSSG.MultiFrameCountMax", 1);

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                        VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                        PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                        const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                        NVSDK_NGX_Version InSDKVersion)
{
    return VULKAN_Init_Ext(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, InSDKVersion,
                           InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                            VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                            NVSDK_NGX_Version InSDKVersion,
                                            const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    if (!InitVk())
        return NVSDK_NGX_Result_Fail;

    vkInitDevice = InDevice;
    vkPhysicalDevice = InPD;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_Init_Ext2(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                             VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                             PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                             NVSDK_NGX_Version InSDKVersion,
                                             const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    return VULKAN_Init_Ext(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, InSDKVersion,
                           InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_Shutdown() { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_FFX::VULKAN_Shutdown1(VkDevice InDevice) { return NVSDK_NGX_Result_Success; }

NVSDK_NGX_Result Nvngx_FFX::VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                        const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes)
{
    return D3D12_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                                 NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    return VULKAN_CreateFeature1(vkInitDevice, InCmdBuffer, InFeatureID, InParameters, OutHandle);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList,
                                                  NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                                  NVSDK_NGX_Handle** OutHandle)
{
    if (!InitVk())
        return NVSDK_NGX_Result_Fail;

    if (InDevice == VK_NULL_HANDLE || vkPhysicalDevice == VK_NULL_HANDLE)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    return CreateFeature(InFeatureID, InParameters, OutHandle, nullptr, InDevice);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle) { return D3D12_ReleaseFeature(InHandle); }

NVSDK_NGX_Result Nvngx_FFX::VULKAN_GetFeatureRequirements(const VkInstance Instance,
                                                          const VkPhysicalDevice PhysicalDevice,
                                                          const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                          NVSDK_NGX_FeatureRequirement* OutSupported)
{
    return D3D12_GetFeatureRequirements(nullptr, FeatureDiscoveryInfo, OutSupported);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_EvaluateFeature(VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
                                                   NVSDK_NGX_Parameter* InParameters,
                                                   PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    // This is our handle so can cast away const
    Nvngx_FFX_Handle* InOurHandle = (Nvngx_FFX_Handle*) InFeatureHandle;

    if (!InParameters || !InOurHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (!InitVk())
        return NVSDK_NGX_Result_Fail;

    // The proxy swaps in the backend type of the FFX module creating the context
    ffxCreateBackendVKDesc backendDesc {};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backendDesc.vkDevice = InOurHandle->vkDevice;
    backendDesc.vkPhysicalDevice = vkPhysicalDevice;
    backendDesc.vkDeviceProcAddr = &VulkanHooks::GetDeviceProcAddr;

    // Version queries take a VkDeviceContext, which is what follows the header
    return Evaluate(ApiVk, &backendDesc.header, &backendDesc.vkDevice, InCmdList, InOurHandle, InParameters);
}

NVSDK_NGX_Result Nvngx_FFX::VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    return D3D12_PopulateParameters_Impl(InParameters);
}
