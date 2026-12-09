#pragma once
#include "FSRDShaderUtils.h"
#include <array>

namespace FSRD
{
namespace FloorSeed
{
constexpr UINT kPasses = 1;
constexpr UINT kBackBufferCount = std::max(3 * (kPasses + 1), 1u);

enum class Flags : uint32_t
{
    None = 0,
    LinearDepth = (1 << 0)
};

struct alignas(16) Constants
{
    XMFLOAT4X4 InvProjMatrix;
    XMFLOAT4 RenderSize;

    float NearPlane;
    float FarPlane;

    uint32_t Flags;
    float _Padding[1];
};

union Input
{
    struct Data
    {
        ID3D12Resource* InColor;
        ID3D12Resource* InNormals;
        ID3D12Resource* InDepth;
    };

    // The number of D3D12 resources in the struct
    static constexpr uint32_t kCount = sizeof(Data) / sizeof(ID3D12Resource*);

    Data Resources;

    ID3D12Resource* AsArray[kCount];
};

union Output
{
    struct Data
    {
        ID3D12Resource* OutColor;
        ID3D12Resource* OutLinearDepth;
        ID3D12Resource* OutDepthGradient;
    };

    // The number of D3D12 resources in the struct
    static constexpr uint32_t kCount = sizeof(Data) / sizeof(ID3D12Resource*);

    Data Resources;

    ID3D12Resource* AsArray[kCount];
};
} // namespace FloorSeed

namespace FloorFilter
{
constexpr UINT kPasses = 5;
constexpr UINT kBackBufferCount = std::max(3 * (kPasses + 1), 1u);

enum class Flags : uint32_t
{
    None = 0,
};

struct alignas(16) Constants
{
    XMFLOAT4 DstTexSize;

    float RcpCrossBlNorm;
    float RcpSelfBlNorm;

    int32_t StepSize;
    uint32_t FrameIndex;

    uint32_t Flags;
    float _Padding[3];
};

union Input
{
    struct Data
    {
        ID3D12Resource* InColor;
        ID3D12Resource* InLinearDepth;
        ID3D12Resource* InDepthGradient;
    };

    // The number of D3D12 resources in the struct
    static constexpr uint32_t kCount = sizeof(Data) / sizeof(ID3D12Resource*);

    Data Resources;

    ID3D12Resource* AsArray[kCount];
};

union Output
{
    struct Data
    {
        ID3D12Resource* OutColor;
    };

    // The number of D3D12 resources in the struct
    static constexpr uint32_t kCount = sizeof(Data) / sizeof(ID3D12Resource*);

    Data Resources;

    ID3D12Resource* AsArray[kCount];
};
} // namespace FloorFilter

namespace Conversion
{
constexpr UINT kBackBufferCount = 3;

/**
 * @brief Constant buffer data passed to the conversion shader.
 */
struct alignas(16) Constants
{
    XMFLOAT4X4 InvViewMatrix;  // DLSSD WorldToView^1 - Camera matrix
    XMFLOAT4X4 InvProjMatrix;  // DLSSD ViewToClip^-1 - Projection
    XMFLOAT4X4 PrevViewMatrix; // DLSSD WorldToView from last frame

    XMFLOAT4 RenderSize;

    float NearPlane; // Near < Far - IsInverted flag accounts for inversion
    float FarPlane;  // Near < Far - IsInverted flag accounts for inversion

    float FloorIsolation;
    uint32_t Flags; // Dynamic configuration flags. See: ConfigFlags
};

union Input
{
    struct Data
    {
        ID3D12Resource* InColor;         // RGB - NVSDK_NGX_Parameter_Color - HDR or SDR
        ID3D12Resource* InDepth;         // R - NVSDK_NGX_Parameter_Depth - 24/32bits
        ID3D12Resource* InMotionVectors; // RG - NVSDK_NGX_Parameter_MotionVectors - RG16/RG32
        ID3D12Resource* InNormals;     // RGB: Normals, A: Roughness (Optional) - NVSDK_NGX_Parameter_GBuffer_Normals -
                                       // RGB16_FLOAT/RG32_FLOAT
        ID3D12Resource* InRoughness;   // R - May be packed in normals. NVSDK_NGX_Parameter_GBuffer_Roughness
        ID3D12Resource* InSpecHitDist; // R - NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance - FP16/FP32
        ID3D12Resource* InDiffAlbedo;  // RGB - NVSDK_NGX_Parameter_GBuffer_DiffuseAlbedo - RGBA32
        ID3D12Resource* InSpecAlbedo;  // RGB - NVSDK_NGX_Parameter_GBuffer_SpecularAlbedo - RGBA32
        ID3D12Resource* InBiasMask;    // R8 - NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask

        ID3D12Resource* InBlurColor;
        ID3D12Resource* InEdgeGuide;
    };

    // The number of D3D12 resources in the struct
    static constexpr uint32_t kCount = sizeof(Data) / sizeof(ID3D12Resource*);

    Data Resources;

    ID3D12Resource* AsArray[kCount];
};

/**
 * @brief Output resources formatted for direct consumption by FSR Ray Regeneration.
 * All resources are automatically transitioned to SRV state after dispatch.
 */
struct Output
{
    static constexpr uint32_t kCount = 7;
    ComPtr<ID3D12Resource> SpecRadiance;
    ComPtr<ID3D12Resource> DiffRadiance;
    ComPtr<ID3D12Resource> Motion;
    ComPtr<ID3D12Resource> Normals;
    ComPtr<ID3D12Resource> SpecAlbedo;
    ComPtr<ID3D12Resource> DiffAlbedo;
    ComPtr<ID3D12Resource> SkipSignal;

    std::array<ID3D12Resource*, kCount> GetBindings() const
    {
        return { SpecRadiance.Get(), DiffRadiance.Get(), Motion.Get(),    Normals.Get(),
                 SpecAlbedo.Get(),   DiffAlbedo.Get(),   SkipSignal.Get() };
    }
};
} // namespace Conversion

namespace Composition
{
constexpr UINT kBackBufferCount = 7;
constexpr UINT kOutputCount = 1;

struct alignas(16) Constants
{
    XMFLOAT4 DstTexSize; // XY = Tex Size - ZW = 1 / XY

    float CorrelationBias; // Controls the contribution of stable elements to the final image
    uint32_t Flags;

    float _Padding[2];
};

/**
 * @brief Resources used for composition after denoising
 */
union Input
{
    struct Data
    {
        ID3D12Resource* InDenoisedSignal1;
        ID3D12Resource* InAlbedo1;

        ID3D12Resource* InDenoisedSignal2;
        ID3D12Resource* InAlbedo2;

        ID3D12Resource* InSkipSignal;
        ID3D12Resource* InRawColor;
        ID3D12Resource* InColorBeforeParticles; // NVSDK_NGX_Parameter_DLSSD_ColorBeforeParticles
    };

    // The number of D3D12 resources in the struct
    static constexpr uint32_t kCount = sizeof(Data) / sizeof(ID3D12Resource*);

    Data Resources;

    ID3D12Resource* AsArray[kCount];
};
} // namespace Composition
} // namespace FSRD
