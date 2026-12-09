#include "pch.h"
#include "FSRDPreprocessor_Dx12.h"
#include "FSRDShaderUtils.h"
#include "FSRDShaderData.h"
#include "precompile/FSRDInputConv_Shader.h"
#include "precompile/FSRDFloorSeed_Shader.h"
#include "precompile/FSRDFloor_Shader.h"
#include "precompile/FSRDOutputComp_Shader.h"

#include "dx12/ffx_api_dx12.h"
#include "FSRDenoiserApi.h"

#include <d3d12.h>
#include <stdexcept>
#include <vector>
#include <array>
#include <algorithm>

using Microsoft::WRL::ComPtr;
using namespace DirectX;
using namespace FSRD;

constexpr UINT kBackBufferCount = 3;

constexpr UINT kThreadGroupSizeX = 8;
constexpr UINT kThreadGroupSizeY = 8;

constexpr D3D12_RESOURCE_STATES kSrvState =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kUavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

namespace FSRDFormats
{
constexpr DXGI_FORMAT SpecRadiance = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT DiffRadiance = DXGI_FORMAT_R16G16B16A16_FLOAT;

// ffxDispatchDescDenoiser
constexpr DXGI_FORMAT Motion = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT Normals = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT SpecAlbedo = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT DiffAlbedo = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT LinearDepth = DXGI_FORMAT_R32_FLOAT;

constexpr DXGI_FORMAT SkipSignal = DXGI_FORMAT_R16G16B16A16_FLOAT;

constexpr DXGI_FORMAT OutputBuffer1 = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT OutputBuffer2 = DXGI_FORMAT_R16G16B16A16_FLOAT;
} // namespace FSRDFormats

struct ComputeState
{
    ID3D12Device* m_pDev = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSig;
    ComPtr<ID3D12PipelineState> m_pso;
    std::vector<FrameDescriptorHeap> m_frameHeaps;

    ComPtr<ID3D12Resource> m_constUploadBuffer;
    byte* m_cbMappedData = nullptr;
    UINT m_cbSlotSize = 0;
    UINT m_cbCurrentFrameIndex = 0;
    UINT backBufferCount = kBackBufferCount;

    ~ComputeState()
    {
        if (m_constUploadBuffer && m_cbMappedData)
        {
            m_constUploadBuffer->Unmap(0, nullptr);
            m_cbMappedData = nullptr;
        }
    }

    void Initialize(ID3D12Device* pDev, std::span<const byte> bytecode, UINT cbDataSize, UINT numSrvs, UINT numUavs,
                    LPCWSTR cbName, UINT backBufferCount = kBackBufferCount)
    {
        m_pDev = pDev;
        this->backBufferCount = backBufferCount;

        // Create Root Signature
        ThrowIfFailed(m_pDev->CreateRootSignature(0, bytecode.data(), bytecode.size(), IID_PPV_ARGS(&m_rootSig)),
                      "Failed to create Root Signature");

        // Create PSO
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
        psoDesc.pRootSignature = m_rootSig.Get();
        psoDesc.CS = { bytecode.data(), bytecode.size() };
        ThrowIfFailed(m_pDev->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&m_pso)), "Failed to create PSO");

        // Create Constant Buffer Upload Heap
        m_cbSlotSize = AlignTo256(cbDataSize);
        const UINT bufferSize = m_cbSlotSize * backBufferCount;

        D3D12_HEAP_PROPERTIES heapProps = { D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC bufferDesc = {};
        bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDesc.Width = bufferSize;
        bufferDesc.Height = 1;
        bufferDesc.DepthOrArraySize = 1;
        bufferDesc.MipLevels = 1;
        bufferDesc.SampleDesc.Count = 1;
        bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bufferDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        ThrowIfFailed(m_pDev->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&m_constUploadBuffer)),
                      "Failed to create Constant Buffer");

        m_constUploadBuffer->SetName(cbName);
        D3D12_RANGE readRange = { 0, 0 };
        ThrowIfFailed(m_constUploadBuffer->Map(0, &readRange, reinterpret_cast<void**>(&m_cbMappedData)),
                      "Failed to map Constant Buffer");

        m_frameHeaps.resize(backBufferCount);

        // Create Descriptor Heaps
        for (auto& heap : m_frameHeaps)
        {
            if (!heap.Initialize(m_pDev, numSrvs, numUavs, 0, 0))
                throw std::runtime_error("Failed to initialize FrameDescriptorHeap");
        }
    }

    void Dispatch(ID3D12GraphicsCommandList* cmdList, std::span<const byte> cbData,
                  std::span<ID3D12Resource* const> inputs, std::span<const MipChainDesc> inputMips,
                  std::span<ID3D12Resource*> output, std::span<const UINT> outputMips, XMFLOAT2 outDim,
                  bool autoBarrierOutput = true)
    {
        if (!cmdList)
            return;

        ScopedSkipHeapCapture skipHeapCapture {};

        // Constant Buffer Updates
        const UINT currentFrame = m_cbCurrentFrameIndex;
        const UINT currentOffset = currentFrame * m_cbSlotSize;
        memcpy(m_cbMappedData + currentOffset, cbData.data(), cbData.size());

        D3D12_GPU_VIRTUAL_ADDRESS cbAddress = m_constUploadBuffer->GetGPUVirtualAddress() + currentOffset;
        m_cbCurrentFrameIndex = (m_cbCurrentFrameIndex + 1) % backBufferCount;

        // Transitions SRV -> UAV
        if (autoBarrierOutput)
            AddBarriers(cmdList, output, outputMips, kSrvState, kUavState);

        // Update descriptors
        FrameDescriptorHeap& currentHeap = m_frameHeaps[currentFrame];
        CreateSRVs(m_pDev, currentHeap, inputs, inputMips);
        CreateUAVs(m_pDev, currentHeap, output, outputMips);

        // Configure pipeline
        cmdList->SetPipelineState(m_pso.Get());
        cmdList->SetComputeRootSignature(m_rootSig.Get());

        ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetComputeRootConstantBufferView(0, cbAddress);

        // SRV table
        cmdList->SetComputeRootDescriptorTable(1, currentHeap.GetTableGPUStart());

        // UAV table
        CD3DX12_GPU_DESCRIPTOR_HANDLE uavTable = currentHeap.GetTableGPUStart();
        uavTable.Offset((UINT) inputs.size(),
                        m_pDev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
        cmdList->SetComputeRootDescriptorTable(2, uavTable);

        // Dispatch
        const UINT dimX = ((UINT) outDim.x + (kThreadGroupSizeX - 1)) / kThreadGroupSizeX;
        const UINT dimY = ((UINT) outDim.y + (kThreadGroupSizeY - 1)) / kThreadGroupSizeY;
        cmdList->Dispatch(dimX, dimY, 1);

        // Transition the UAVs back to SRV
        if (autoBarrierOutput)
            AddBarriers(cmdList, output, outputMips, kUavState, kSrvState);
    }

    void Dispatch(ID3D12GraphicsCommandList* cmdList, std::span<const byte> cbData,
                  std::span<ID3D12Resource* const> inputs, std::span<ID3D12Resource*> output, XMFLOAT2 outDim,
                  bool autoBarrierOutput = true)
    {
        Dispatch(cmdList, cbData, inputs, {}, output, {}, outDim, autoBarrierOutput);
    }
};

// Private implementation
struct FSRDPreprocessor_Dx12::Impl
{
    ID3D12Device* m_pDev = nullptr;

    ComputeState m_floorSeedShader;
    ComputeState m_floorFilterShader;
    ComputeState m_convShader;
    ComputeState m_compShader;

    UINT m_maxWidth = 0;
    UINT m_maxHeight = 0;

    // Output Targets
    // Internal storage
    Conversion::Output m_out;
    ComPtr<ID3D12Resource> m_LinearDepth;
    ComPtr<ID3D12Resource> m_outputBuffer1;
    ComPtr<ID3D12Resource> m_outputBuffer2;
    uint32_t m_floorFrameIndex = 0;

    // Floor filter
    ID3D12Resource* m_smoothFloor = nullptr;

    void Initialize(std::span<const byte> blSeedByteCode, std::span<const byte> blPyramidByteCode,
                    std::span<const byte> convByteCode, std::span<const byte> compByteCode)
    {
        ScopedSkipHeapCapture skipHeapCapture {};

        LOG_DEBUG("Creating FSRD interop shaders...");

        m_floorSeedShader.Initialize(m_pDev, blSeedByteCode, sizeof(FloorSeed::Constants), FloorSeed::Input::kCount,
                                     FloorSeed::Output::kCount, L"FSRD_FloorSeed_Constants",
                                     FloorSeed::kBackBufferCount);
        m_floorFilterShader.Initialize(m_pDev, blPyramidByteCode, sizeof(FloorFilter::Constants),
                                       FloorFilter::Input::kCount, FloorFilter::Output::kCount,
                                       L"FSRD_FloorFilter_Constants", FloorFilter::kBackBufferCount);
        m_convShader.Initialize(m_pDev, convByteCode, sizeof(Conversion::Constants), Conversion::Input::kCount,
                                Conversion::Output::kCount, L"FSRD_Conv_Constants", Conversion::kBackBufferCount);
        m_compShader.Initialize(m_pDev, compByteCode, sizeof(Composition::Constants), Composition::Input::kCount,
                                Composition::kOutputCount, L"FSRD_Comp_Constants", Composition::kBackBufferCount);

        LOG_DEBUG("FSRD interop shaders and resources initialized.");
    }

    void SetMaxRenderSize(UINT width, UINT height)
    {
        if (m_maxWidth == width && m_maxHeight == height)
            return;

        m_maxWidth = width;
        m_maxHeight = height;

        auto CreateTex = [&](DXGI_FORMAT fmt, LPCWSTR name, UINT mipLevels = 1)
        { return CreateTexture2D(m_pDev, width, height, fmt, name, kSrvState, mipLevels); };

        m_out.Motion = CreateTex(FSRDFormats::Motion, L"FSR_Conv_Motion");
        m_out.Normals = CreateTex(FSRDFormats::Normals, L"FSR_Conv_Normals");
        m_out.SpecAlbedo = CreateTex(FSRDFormats::SpecAlbedo, L"FSR_Conv_SpecAlbedo");
        m_out.DiffAlbedo = CreateTex(FSRDFormats::DiffAlbedo, L"FSR_Conv_DiffAlbedo");
        m_out.SkipSignal = CreateTex(FSRDFormats::SkipSignal, L"FSR_Conv_SkipSignal");
        m_out.SpecRadiance = CreateTex(FSRDFormats::SpecRadiance, L"FSR_Conv_SpecRadiance");
        m_out.DiffRadiance = CreateTex(FSRDFormats::DiffRadiance, L"FSR_Conv_DiffRadiance");

        m_LinearDepth = CreateTex(FSRDFormats::LinearDepth, L"FSR_Conv_LinearDepth");
        m_outputBuffer1 = CreateTex(FSRDFormats::OutputBuffer1, L"FSR_Conv_OutputBuffer1");
        m_outputBuffer2 = CreateTex(FSRDFormats::OutputBuffer2, L"FSR_Conv_OutputBuffer2");

        m_smoothFloor = nullptr;
    }

    void DispatchFloorSeed(ID3D12GraphicsCommandList* cmdList, const ConversionDesc& desc)
    {
        const XMFLOAT2 dispatchSize = { desc.RenderSize.x, desc.RenderSize.y };
        const bool isDepthLinear = (desc.Flags & (uint32_t) ConvFlags::IsDepthLinear);
        ID3D12Resource* inColor = desc.Resources.InColor;

        for (int i = 0; i < FloorSeed::kPasses; i++)
        {
            FloorSeed::Constants constants = { .InvProjMatrix = desc.InvProjMatrix,
                                               .RenderSize = desc.RenderSize,
                                               .NearPlane = desc.NearPlane,
                                               .FarPlane = desc.FarPlane,
                                               .Flags = isDepthLinear ? uint32_t(FloorSeed::Flags::LinearDepth) : 0u };
            const auto cbData = GetAsByteSpan(constants);

            // Create median filtered raw color before cross bilateral filtering
            // Write to mip chain at top level
            FloorSeed::Input in = { .Resources = { .InColor = inColor,
                                                   .InNormals = desc.Resources.InNormals,
                                                   .InDepth = desc.Resources.InDepth } };

            FloorSeed::Output out = { .Resources = { .OutColor = m_outputBuffer1.Get(),
                                                     .OutLinearDepth = m_LinearDepth.Get(),
                                                     .OutDepthGradient = m_out.Motion.Get() } };

            m_floorSeedShader.Dispatch(cmdList, cbData, in.AsArray, out.AsArray, dispatchSize);

            std::swap(m_outputBuffer1, m_outputBuffer2);
            inColor = m_outputBuffer2.Get();
        }

        m_smoothFloor = m_outputBuffer2.Get();
    }

    void DispatchFloorFilter(ID3D12GraphicsCommandList* cmdList, const ConversionDesc& desc)
    {
        const XMFLOAT2 dispatchSize = { desc.RenderSize.x, desc.RenderSize.y };

        // Tukey biweight: W = ( 1 - ( (center - tap) * scale )^2 )^2
        // scale = 2^(i + 1) / norm
        float rcpCrossNorm = (1.0f / 0.5f);
        float rcpLumNorm = (1e-2f / 0.3f);

        for (int i = 0; i < FloorFilter::kPasses; i++)
        {
            FloorFilter::Constants constants = { .DstTexSize = desc.RenderSize,
                                                 .RcpCrossBlNorm = rcpCrossNorm,
                                                 .RcpSelfBlNorm = rcpLumNorm,
                                                 .StepSize = 1 << i,
                                                 .FrameIndex = m_floorFrameIndex };
            const auto cbData = GetAsByteSpan(constants);

            FloorFilter::Input in = { .Resources = { .InColor = m_smoothFloor,
                                                     .InLinearDepth = m_LinearDepth.Get(),
                                                     .InDepthGradient = m_out.Motion.Get() } };

            FloorFilter::Output out = { .Resources = { .OutColor = m_outputBuffer2.Get() } };

            m_floorFilterShader.Dispatch(cmdList, cbData, in.AsArray, out.AsArray, dispatchSize);

            std::swap(m_outputBuffer1, m_outputBuffer2);
            m_smoothFloor = m_outputBuffer1.Get();
        }

        ++m_floorFrameIndex;
    }

    void DispatchPackingShader(ID3D12GraphicsCommandList* cmdList, const ConversionDesc& desc)
    {
        const XMFLOAT2 dispatchSize = { desc.RenderSize.x, desc.RenderSize.y };

        // Prepare inputs for packing and format conversion
        Conversion::Input in = {};
        memcpy_s(in.AsArray, sizeof(in.AsArray), desc.Resources.AsArray, sizeof(desc.Resources.AsArray));
        in.Resources.InDepth = m_LinearDepth.Get();

        Conversion::Constants packConstants = { .InvViewMatrix = desc.InvViewMatrix,
                                                .InvProjMatrix = desc.InvProjMatrix,
                                                .PrevViewMatrix = desc.PrevViewMatrix,
                                                .RenderSize = desc.RenderSize,
                                                .NearPlane = desc.NearPlane,
                                                .FarPlane = desc.FarPlane,
                                                .FloorIsolation = desc.FloorIsolation,
                                                .Flags = desc.Flags | UINT(ConvFlags::Mode2Signal) };

        in.Resources.InBlurColor = m_smoothFloor;

        auto outputs = m_out.GetBindings();
        const std::span<const byte> convCBData((const byte*) &packConstants, sizeof(packConstants));
        m_convShader.Dispatch(cmdList, convCBData, in.AsArray, outputs, dispatchSize, true);
    }

    void DispatchConversion(ID3D12GraphicsCommandList* cmdList, const ConversionDesc& desc)
    {
        if (!cmdList || !m_maxWidth)
            return;

        // Filtered raster lighting estimate
        DispatchFloorSeed(cmdList, desc);
        DispatchFloorFilter(cmdList, desc);

        // DLSS-RR to FSR-RR conversion
        DispatchPackingShader(cmdList, desc);

        // Transition output buffers to UAV after last composition pass or first init.
        // The denoiser will be writing to these.
        AddBarrier(cmdList, m_outputBuffer1.Get(), kSrvState, kUavState);
        AddBarrier(cmdList, m_outputBuffer2.Get(), kSrvState, kUavState);
    }

    void DispatchComposition(ID3D12GraphicsCommandList* cmdList, const CompositionDesc& desc)
    {
        if (!cmdList || !m_maxWidth)
            return;

        Composition::Input inputs = {};
        Composition::Constants constants = { .DstTexSize = desc.DstTexSize,
                                             .CorrelationBias = desc.CorrelationBias,
                                             .Flags = UINT(CompFlags::Mode2Signal) };

        // Transition denoiser output buffers to SRV for composition
        std::array<ID3D12Resource*, 2> buffers = { m_outputBuffer1.Get(), m_outputBuffer2.Get() };
        AddBarriers(cmdList, buffers, kUavState, kSrvState);

        inputs.Resources = { .InDenoisedSignal1 = m_outputBuffer1.Get(),
                             .InAlbedo1 = m_out.SpecAlbedo.Get(),
                             .InDenoisedSignal2 = m_outputBuffer2.Get(),
                             .InAlbedo2 = m_out.DiffAlbedo.Get(),
                             .InSkipSignal = m_out.SkipSignal.Get(),
                             .InRawColor = desc.InRawColor,
                             .InColorBeforeParticles = desc.InColorBeforeParticles };
        std::array<ID3D12Resource*, 1> uavs { m_out.Motion.Get() };
        const std::span<const byte> cbData((const byte*) &constants, sizeof(constants));
        const XMFLOAT2 dstDim = { constants.DstTexSize.x, constants.DstTexSize.y };

        m_compShader.Dispatch(cmdList, cbData, inputs.AsArray, uavs, dstDim, true);
    }

    void SetDescResources(ffxDispatchDescHeader& signalHeader, FsrDenoiserApi::Dispatch& dispatchDesc)
    {
        dispatchDesc.header = {
            .type = FsrDenoiserApi::DispatchType,
            .pNext = &signalHeader // Link signal desc to main header
        };

        dispatchDesc.linearDepth =
            ffxApiGetResourceDX12(m_LinearDepth.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatchDesc.motionVectors =
            ffxApiGetResourceDX12(m_out.Motion.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatchDesc.normals = ffxApiGetResourceDX12(m_out.Normals.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatchDesc.specularAlbedo =
            ffxApiGetResourceDX12(m_out.SpecAlbedo.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatchDesc.diffuseAlbedo =
            ffxApiGetResourceDX12(m_out.DiffAlbedo.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    }
};

// Public interface

FSRDPreprocessor_Dx12::FSRDPreprocessor_Dx12(ID3D12Device* device)
    : m_impl(std::make_unique<Impl>()), m_IsInitialized(false)
{
    try
    {
        m_impl->m_pDev = device;
        m_impl->Initialize(GetAsByteSpan(FSRDFloorSeed_cso), GetAsByteSpan(FSRDFloor_cso),
                           GetAsByteSpan(FSRDInputConv_cso), GetAsByteSpan(FSRDOutputComp_cso));
        m_IsInitialized = true;
    }
    catch (const std::exception& err)
    {
        LOG_ERROR("FSRD shaders failed to initialize. Details: {}", err.what());
    }
}

FSRDPreprocessor_Dx12::~FSRDPreprocessor_Dx12() = default;

bool FSRDPreprocessor_Dx12::IsInit() const { return m_IsInitialized; }

bool FSRDPreprocessor_Dx12::SetMaxRenderSize(UINT width, UINT height)
{
    try
    {
        m_impl->SetMaxRenderSize(width, height);
        return true;
    }
    catch (const std::exception& err)
    {
        LOG_ERROR("Failed to resize FSRD buffers. Details: {}", err.what());
    }

    return false;
}

bool FSRDPreprocessor_Dx12::DispatchConversion(ID3D12GraphicsCommandList* cmdList, const ConversionDesc& desc)
{
    try
    {
        m_impl->DispatchConversion(cmdList, desc);
        return true;
    }
    catch (const std::exception& err)
    {
        LOG_ERROR("FSRD input conversion failed. Details: {}", err.what());
    }

    return false;
}

void FSRDPreprocessor_Dx12::GetSignals(FsrDenoiserApi::Signal& diffuse, FsrDenoiserApi::Signal& specular,
                                       FsrDenoiserApi::Dispatch& dispatch) const
{
    const auto& signals = m_impl->m_out;
    specular = {
        .header = { .type = FsrDenoiserApi::IndirectSpecularType },
        .input = ffxApiGetResourceDX12(signals.SpecRadiance.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
        .output = ffxApiGetResourceDX12(m_impl->m_outputBuffer1.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    diffuse = {
        .header = { .type = FsrDenoiserApi::IndirectDiffuseType, .pNext = &specular.header },
        .input = ffxApiGetResourceDX12(signals.DiffRadiance.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
        .output = ffxApiGetResourceDX12(m_impl->m_outputBuffer2.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    m_impl->SetDescResources(diffuse.header, dispatch);
}

bool FSRDPreprocessor_Dx12::DispatchComposition(ID3D12GraphicsCommandList* cmdList, const CompositionDesc& desc)
{
    try
    {
        m_impl->DispatchComposition(cmdList, desc);
        return true;
    }
    catch (const std::exception& err)
    {
        LOG_ERROR("FSRD output composition failed. Details: {}", err.what());
    }

    return false;
}

ID3D12Resource* FSRDPreprocessor_Dx12::GetCompositionOutput() const { return m_impl->m_out.Motion.Get(); }
