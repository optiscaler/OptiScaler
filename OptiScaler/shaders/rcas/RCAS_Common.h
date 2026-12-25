#pragma once

#include "SysUtils.h"

#include "shaders/BABA_NEURAL_Shader.h"
#include "shaders/DA_DAS_Shader.h"
#include "shaders/DA_RCAS_Shader.h"
#include "shaders/RCAS_Shader.h"

#include <atomic>

struct RcasConstants
{
    float Sharpness;

    float MvScaleX;
    float MvScaleY;

    float CameraNear;
    float CameraFar;

    bool DepthIsLinear;
    bool DepthIsReversed;

    bool IsHdr;
};

// OptiSharpen variants in OptiSharpenModel order, each its own shader and pipeline with the preset compiled in
// (OPTI_MODEL). Dx11 runs the fp32 shaders: fxc compiles half precision to hints the drivers convert on every read.
// Dx12 and Vulkan run the fp16 packed ones (DXIL / SPIR-V from dxc).
enum class OptiVariant : uint32_t
{
    Natural,
    B50,
    Crisp,
    Rich,
    Count
};

class RCAS_Common
{
  public:
    // The sharpening shader that ran last, its GPU time is shown under this name
    const char* TimedShaderName() const { return _timedShaderName; }

    // The OptiSharpenModel setting, 0 - 3
    static int OptiModelSetting();

    // OptiSharpen's texture boost is on (GT-16-Rich has none), it works without sharpness too
    static bool TextureBoostActive();

    static const char* OptiVariantName(OptiVariant InVariant);
    // The preset of the variant's shader (OPTI_MODEL): Crisp (D10 export) and B50-E1 (nv4p2_e1 export) are Model 1
    static constexpr int OptiModel(OptiVariant InVariant)
    {
        return InVariant == OptiVariant::B50 || InVariant == OptiVariant::Crisp ? 1 : 0;
    }

#ifdef OPTI_LIMITER_TEST
    static constexpr const char* LimiterPresetNames[3] = { "PRODUCTION", "LOW-P OFF", "ALL OFF" };

    // OptiSharpen B50-E1 is selected, the only model with limiter presets
    static bool LimiterTestActive();
    // The active preset's own sharpness, or InSharpness when B50-E1 isn't selected
    static float LimiterSharpness(float InSharpness);
#endif

  protected:
    // Called by Dispatch with the shader it runs, after the fallbacks
    void SetTimedShader(SharpenShader InShader, OptiVariant InVariant = OptiVariant::Natural);

    struct alignas(256) InternalConstants
    {
        float Sharpness;
        float Contrast;

        // Motion Vector Stuff
        int DynamicSharpenEnabled;
        int DisplaySizeMV;
        int Debug;
        int MotionWidth;
        int MotionHeight;

        float MotionSharpness;
        float MvScaleX;
        float MvScaleY;
        float Threshold;
        float ScaleLimit;

        int OutputWidth;
        int OutputHeight;
    };

    struct alignas(256) InternalConstantsDA
    {
        float Sharpness;

        int DepthIsLinear;
        int DepthIsReversed;

        float DepthScale;
        float DepthBias;

        float DepthLinearA;
        float DepthLinearB;
        float DepthLinearC;

        int DynamicSharpenEnabled;
        int DisplaySizeMV;
        int Debug;

        float MotionSharpness;
        float MvScaleX;
        float MvScaleY;
        float MotionThreshold;
        float MotionScaleLimit;

        float DepthTextureScale;

        int ClampOutput;

        int OutputWidth;
        int OutputHeight;
        int MotionWidth;
        int MotionHeight;
        int DepthWidth;
        int DepthHeight;
    };

    // Same order as the cbuffer of baba_neural_sharpen.hlsl and the opti_sharpen_*.hlsl variants
    struct alignas(256) InternalConstantsBaba
    {
        float Sharpness;
        float EdgeResponse;
        int Model;
        int ViewMode;

        int ClampOutput;
        int DynamicSharpenEnabled;
        int DisplaySizeMV;
        int Debug;

        float MotionSharpness;
        float MvScaleX;
        float MvScaleY;

        float MotionThreshold;
        float MotionScaleLimit;
        int OutputWidth;
        int OutputHeight;

        int MotionWidth;
        int MotionHeight;
        int IsHdr;

        float TextureStrength; // OptiSharpen only, the GT-16-Rich shaders don't have it
    };

    // Dx11 and Vulkan reuse the constant buffers of the other shaders
    static_assert(sizeof(InternalConstantsBaba) <= sizeof(InternalConstants));
    static_assert(sizeof(InternalConstantsBaba) <= sizeof(InternalConstantsDA));

    void FillMotionConstants(InternalConstants& OutConstants, const RcasConstants& InConstants);
    void FillMotionConstants(InternalConstantsDA& OutConstants, const RcasConstants& InConstants);
    // InShader is BabaNeural or OptiSharpen, they share the constants layout
    void FillMotionConstants(InternalConstantsBaba& OutConstants, const RcasConstants& InConstants,
                             SharpenShader InShader);

    // This dispatch's OptiSharpenModel, set by Dispatch. The pipeline and the shader's Model come from this one read.
    int _optiModel = 0;

  private:
    // Written by Dispatch, read by the present hooks
    std::atomic<const char*> _timedShaderName { "RCAS" };
};
