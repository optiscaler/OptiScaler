#include "pch.h"
#include "FsrRayRegeneration_Dx12.h"

#include <proxies/FfxApi_Proxy.h>
#include <shaders/fsrd_preprocess/FSRDenoiserApi.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace DirectX;

namespace
{
ID3D12Resource* GetTexture(const NVSDK_NGX_Parameter& parameters, const char* key)
{
    ID3D12Resource* resource = nullptr;
    if (parameters.Get(key, &resource) != NVSDK_NGX_Result_Success)
        parameters.Get(key, reinterpret_cast<void**>(&resource));
    return resource;
}

bool GetMatrix(const NVSDK_NGX_Parameter& parameters, const char* key, XMFLOAT4X4& matrix)
{
    void* data = nullptr;
    if (parameters.Get(key, &data) != NVSDK_NGX_Result_Success || data == nullptr)
        return false;

    // NGX's column-major, column-vector layout matches DirectXMath's row-major, row-vector layout.
    std::memcpy(&matrix, data, sizeof(matrix));
    return std::ranges::all_of(matrix.m, [](const auto& row)
                               { return std::ranges::all_of(row, [](float value) { return std::isfinite(value); }); });
}

bool HasDenoiserInputOffsets(const NVSDK_NGX_Parameter& parameters)
{
    for (const char* key : { "DLSS.Input.DiffuseAlbedo.Subrect.Base.X", "DLSS.Input.DiffuseAlbedo.Subrect.Base.Y",
                             "DLSS.Input.SpecularAlbedo.Subrect.Base.X", "DLSS.Input.SpecularAlbedo.Subrect.Base.Y",
                             "DLSS.Input.Normals.Subrect.Base.X", "DLSS.Input.Normals.Subrect.Base.Y",
                             "DLSS.Input.Roughness.Subrect.Base.X", "DLSS.Input.Roughness.Subrect.Base.Y" })
    {
        unsigned int offset = 0;
        if (parameters.Get(key, &offset) == NVSDK_NGX_Result_Success && offset != 0)
            return true;
    }
    return false;
}

float ViewDepth(const XMMATRIX& inverseProjection, float depth, float fallback)
{
    const auto view = XMVector4Transform(XMVectorSet(0.0f, 0.0f, depth, 1.0f), inverseProjection);
    const auto w = XMVectorGetW(view);
    if (std::abs(w) <= 1e-6f)
        return fallback;

    const auto distance = std::abs(XMVectorGetZ(view) / w);
    return std::isfinite(distance) ? distance : fallback;
}
} // namespace

FsrRayRegenerationDx12::~FsrRayRegenerationDx12()
{
    if (_context != nullptr && !State::Instance().isShuttingDown)
        FfxApiProxy::D3D12_DestroyContext(&_context, nullptr);
}

bool FsrRayRegenerationDx12::Init(ID3D12Device* device, uint32_t maxWidth, uint32_t maxHeight)
{
    if (device == nullptr || maxWidth == 0 || maxHeight == 0 || !FfxApiProxy::IsDenoiserReady(false))
        return false;

    ScopedSkipSpoofingGlobal skipSpoofing {};
    ffxCreateBackendDX12Desc backend {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;

    FsrDenoiserApi::Create desc {};
    desc.header = { FsrDenoiserApi::CreateType, &backend.header };
    desc.version = FsrDenoiserApi::Version;
    desc.maxRenderSize = { maxWidth, maxHeight };
    desc.signalFlags = FsrDenoiserApi::IndirectSignals;

    auto result = FfxApiProxy::D3D12_CreateContext(&_context, &desc.header, nullptr);
    if (result != FFX_API_RETURN_OK)
    {
        LOG_WARN("FSR Ray Regeneration context creation failed: {}", FfxApiProxy::ReturnCodeToString(result));
        return false;
    }

    _converter = std::make_unique<FSRDPreprocessor_Dx12>(device);
    if (!_converter->IsInit() || !_converter->SetMaxRenderSize(maxWidth, maxHeight))
        return false;

    _maxWidth = maxWidth;
    _maxHeight = maxHeight;
    LOG_INFO("FSR Ray Regeneration initialized for {}x{}", maxWidth, maxHeight);
    return true;
}

ID3D12Resource* FsrRayRegenerationDx12::Denoise(ID3D12GraphicsCommandList* commandList,
                                                const NVSDK_NGX_Parameter& parameters,
                                                const ffxDispatchDescUpscale& upscale, bool depthInverted)
{
    const auto [width, height] = upscale.renderSize;
    if (width == 0 || height == 0 || width > _maxWidth || height > _maxHeight)
        return nullptr;

    if (HasDenoiserInputOffsets(parameters))
    {
        LOG_WARN("FSR Ray Regeneration cannot process offset DLSS denoiser inputs");
        return nullptr;
    }

    FSRDPreprocessor_Dx12::ConversionDesc conversion {};
    auto& inputs = conversion.Resources;
    inputs.InColor = static_cast<ID3D12Resource*>(upscale.color.resource);
    inputs.InDepth = static_cast<ID3D12Resource*>(upscale.depth.resource);
    inputs.InMotionVectors = static_cast<ID3D12Resource*>(upscale.motionVectors.resource);
    inputs.InNormals = GetTexture(parameters, NVSDK_NGX_Parameter_GBuffer_Normals);
    inputs.InRoughness = GetTexture(parameters, NVSDK_NGX_Parameter_GBuffer_Roughness);
    inputs.InSpecHitDist = GetTexture(parameters, "DLSSD.SpecularHitDistance");
    inputs.InDiffAlbedo = GetTexture(parameters, "DLSS.Input.DiffuseAlbedo");
    inputs.InSpecAlbedo = GetTexture(parameters, "DLSS.Input.SpecularAlbedo");
    inputs.InBiasMask = GetTexture(parameters, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask);

    if (inputs.InColor == nullptr || inputs.InDepth == nullptr || inputs.InMotionVectors == nullptr ||
        inputs.InNormals == nullptr || inputs.InDiffAlbedo == nullptr || inputs.InSpecAlbedo == nullptr)
    {
        LOG_WARN("FSR Ray Regeneration requires DLSS depth, motion, normal, and albedo textures");
        return nullptr;
    }

    XMFLOAT4X4 view {};
    XMFLOAT4X4 projection {};
    if (!GetMatrix(parameters, "WorldToViewMatrix", view) || !GetMatrix(parameters, "ViewToClipMatrix", projection))
    {
        LOG_WARN("FSR Ray Regeneration requires DLSS view and projection matrices");
        return nullptr;
    }

    XMVECTOR viewDeterminant {};
    XMVECTOR projectionDeterminant {};
    const auto inverseView = XMMatrixInverse(&viewDeterminant, XMLoadFloat4x4(&view));
    const auto inverseProjection = XMMatrixInverse(&projectionDeterminant, XMLoadFloat4x4(&projection));
    const auto invertible = [](XMVECTOR determinant)
    {
        const auto value = XMVectorGetX(determinant);
        return std::isfinite(value) && std::abs(value) > 1e-12f;
    };
    if (!invertible(viewDeterminant) || !invertible(projectionDeterminant))
        return nullptr;

    XMFLOAT3 camera {};
    XMStoreFloat3(&camera, inverseView.r[3]);
    const bool reset = upscale.reset || _frameIndex == 0;
    const auto& cfg = *Config::Instance();
    conversion.NearPlane =
        ViewDepth(inverseProjection, depthInverted ? 1.0f : 0.0f, cfg.FsrCameraNear.value_or_default());
    conversion.FarPlane =
        ViewDepth(inverseProjection, depthInverted ? 0.0f : 1.0f, cfg.FsrCameraFar.value_or_default());
    if (conversion.FarPlane <= conversion.NearPlane)
        conversion.FarPlane = std::max(conversion.NearPlane + 1.0f, cfg.FsrCameraFar.value_or_default());

    XMStoreFloat4x4(&conversion.InvViewMatrix, inverseView);
    XMStoreFloat4x4(&conversion.InvProjMatrix, inverseProjection);
    conversion.PrevViewMatrix = reset ? view : _previousView;
    conversion.RenderSize = { static_cast<float>(width), static_cast<float>(height), 1.0f / width, 1.0f / height };
    conversion.FloorIsolation = 1.0f;
    conversion.Flags = static_cast<uint32_t>(FSRDPreprocessor_Dx12::ConvFlags::NonGammaAlbedo);

    int hardwareDepth = 1;
    parameters.Get("DLSS.Use.HW.Depth", &hardwareDepth);
    if (hardwareDepth == 0)
        conversion.Flags |= static_cast<uint32_t>(FSRDPreprocessor_Dx12::ConvFlags::IsDepthLinear);

    int packedRoughness = inputs.InRoughness == nullptr ? 1 : 0;
    parameters.Get("DLSS.Roughness.Mode", &packedRoughness);
    if (packedRoughness != 0 || inputs.InRoughness == nullptr)
        conversion.Flags |= static_cast<uint32_t>(FSRDPreprocessor_Dx12::ConvFlags::IsRoughnessPacked);

    if (!_converter->DispatchConversion(commandList, conversion))
        return nullptr;

    FsrDenoiserApi::Signal diffuse {};
    FsrDenoiserApi::Signal specular {};
    FsrDenoiserApi::Dispatch denoise {};
    _converter->GetSignals(diffuse, specular, denoise);
    denoise.commandList = commandList;
    denoise.motionVectorScale[0] = upscale.motionVectorScale.x / width;
    denoise.motionVectorScale[1] = upscale.motionVectorScale.y / height;
    denoise.motionVectorScale[2] = 1.0f;
    denoise.jitterOffsets = upscale.jitterOffset;
    if (!reset)
    {
        denoise.cameraPositionDelta[0] = _previousCamera.x - camera.x;
        denoise.cameraPositionDelta[1] = _previousCamera.y - camera.y;
        denoise.cameraPositionDelta[2] = _previousCamera.z - camera.z;
    }
    std::memcpy(denoise.view, &view, sizeof(denoise.view));
    std::memcpy(denoise.projection, &projection, sizeof(denoise.projection));
    denoise.linearDepthBounds[0] = conversion.NearPlane;
    denoise.linearDepthBounds[1] = conversion.FarPlane;
    denoise.renderSize = upscale.renderSize;
    denoise.frameIndex = _frameIndex;
    denoise.flags = FsrDenoiserApi::NonEncodedAlbedo | (reset ? FsrDenoiserApi::ResetHistory : 0u);

    const auto result = FfxApiProxy::D3D12_Dispatch(&_context, &denoise.header);
    if (result != FFX_API_RETURN_OK)
    {
        LOG_WARN("FSR Ray Regeneration dispatch failed: {}", FfxApiProxy::ReturnCodeToString(result));
        return nullptr;
    }

    FSRDPreprocessor_Dx12::CompositionDesc composition {};
    composition.DstTexSize = conversion.RenderSize;
    composition.CorrelationBias = 1.0f;
    composition.InRawColor = inputs.InColor;
    composition.InColorBeforeParticles = GetTexture(parameters, "DLSSD.ColorBeforeParticles");
    if (!_converter->DispatchComposition(commandList, composition))
        return nullptr;

    _previousView = view;
    _previousCamera = camera;
    ++_frameIndex;
    return _converter->GetCompositionOutput();
}
