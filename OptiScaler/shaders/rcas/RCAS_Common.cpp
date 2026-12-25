#include "pch.h"

#include "RCAS_Common.h"

void RCAS_Common::FillMotionConstants(InternalConstants& OutConstants, const RcasConstants& InConstants)
{
    if (Config::Instance()->ContrastEnabled.value_or_default())
        OutConstants.Contrast = Config::Instance()->Contrast.value_or_default();
    else
        OutConstants.Contrast = 0.0f;

    OutConstants.Sharpness = InConstants.Sharpness;
    OutConstants.MvScaleX = InConstants.MvScaleX;
    OutConstants.MvScaleY = InConstants.MvScaleY;

    OutConstants.DisplaySizeMV =
        (OutConstants.MotionWidth == OutConstants.OutputWidth && OutConstants.MotionHeight == OutConstants.OutputHeight)
            ? 1
            : 0;

    OutConstants.DynamicSharpenEnabled = Config::Instance()->MotionSharpnessEnabled.value_or_default() ? 1 : 0;
    OutConstants.MotionSharpness = Config::Instance()->MotionSharpness.value_or_default();
    OutConstants.Debug = Config::Instance()->MotionSharpnessDebug.value_or_default() ? 1 : 0;
    OutConstants.Threshold = Config::Instance()->MotionThreshold.value_or_default();
    OutConstants.ScaleLimit = Config::Instance()->MotionScaleLimit.value_or_default();
}

int RCAS_Common::OptiModelSetting()
{
    return std::clamp(Config::Instance()->OptiSharpenModel.value_or_default(), 0, (int) OptiVariant::Count - 1);
}

bool RCAS_Common::TextureBoostActive()
{
    auto config = Config::Instance();

    // RcasEnabled false is "Upscaler's default", unset is the shader for XeSS and DLSS
    return config->RcasEnabled.value_or(true) &&
           config->SharpnessShader.value_or_default() == SharpenShader::OptiSharpen &&
           OptiModelSetting() != (int) OptiVariant::Rich && config->OptiSharpenTexture.value_or_default() > 0.0f;
}

#ifdef OPTI_LIMITER_TEST
bool RCAS_Common::LimiterTestActive()
{
    return Config::Instance()->SharpnessShader.value_or_default() == SharpenShader::OptiSharpen &&
           OptiModelSetting() == (int) OptiVariant::B50;
}

float RCAS_Common::LimiterSharpness(float InSharpness)
{
    if (!LimiterTestActive())
        return InSharpness;

    auto config = Config::Instance();
    return config->LimiterSharpness[config->LimiterPreset.value_or_default()].value_or(
        config->Sharpness.value_or_default());
}
#endif

const char* RCAS_Common::OptiVariantName(OptiVariant InVariant)
{
    static const char* names[] = { "Natural", "B50-E1", "Crisp", "GT-16-Rich" };
    static_assert(std::size(names) == (size_t) OptiVariant::Count);
    return names[(size_t) InVariant];
}

void RCAS_Common::SetTimedShader(SharpenShader InShader, OptiVariant InVariant)
{
    // Same names as the Method combo of the menu
    const char* name = "RCAS";

    switch (InShader)
    {
    case SharpenShader::DepthAware:
        name = "Depth Aware (RCAS)";
        break;
    case SharpenShader::DepthAwareDAS:
        name = "Depth Aware (DAS)";
        break;
    case SharpenShader::BabaNeural:
        name = "Neural (BaBa)";
        break;
    case SharpenShader::OptiSharpen:
    {
        // The variant is part of the name, timings are compared between them
        static const char* names[] = { "OptiSharpen (Natural)", "OptiSharpen (B50-E1)", "OptiSharpen (Crisp)",
                                       "OptiSharpen (GT-16-Rich)" };
        static_assert(std::size(names) == (size_t) OptiVariant::Count);
        name = names[(size_t) InVariant];
        break;
    }
    default:
        break;
    }

    _timedShaderName = name;
}

void RCAS_Common::FillMotionConstants(InternalConstantsDA& OutConstants, const RcasConstants& InConstants)
{
    OutConstants.Sharpness = InConstants.Sharpness * 2.0f;
    OutConstants.MvScaleX = InConstants.MvScaleX;
    OutConstants.MvScaleY = InConstants.MvScaleY;

    OutConstants.DynamicSharpenEnabled = Config::Instance()->MotionSharpnessEnabled.value_or_default() ? 1 : 0;
    OutConstants.Debug = Config::Instance()->MotionSharpnessDebug.value_or_default() ? 3 : 0;
    OutConstants.MotionSharpness = Config::Instance()->MotionSharpness.value_or_default();
    OutConstants.MotionThreshold = Config::Instance()->MotionThreshold.value_or_default();
    OutConstants.MotionScaleLimit = Config::Instance()->MotionScaleLimit.value_or_default();

    OutConstants.DepthIsLinear = InConstants.DepthIsLinear ? 1 : 0;
    OutConstants.DepthIsReversed = InConstants.DepthIsReversed ? 1 : 0;
    OutConstants.DepthScale =
        Config::Instance()->DADepthScale.value_or(OutConstants.DepthIsLinear == 0 ? 35.0f : 250.0f);
    OutConstants.DepthBias =
        Config::Instance()->DADepthBias.value_or(OutConstants.DepthIsLinear == 0 ? 0.001f : 0.0015f);

    OutConstants.DepthLinearA = InConstants.CameraNear * InConstants.CameraFar;
    OutConstants.DepthLinearB = InConstants.CameraFar;
    OutConstants.DepthLinearC = InConstants.CameraFar - InConstants.CameraNear;

    OutConstants.DepthTextureScale = (float) OutConstants.DepthWidth / (float) OutConstants.OutputWidth;
    // Off by default, games flagged SDR can still feed pre-tonemap HDR color (Witcher 3)
    OutConstants.ClampOutput = Config::Instance()->DAClampOutput.value_or(false) ? 1 : 0;

    OutConstants.DisplaySizeMV =
        (OutConstants.MotionWidth == OutConstants.OutputWidth && OutConstants.MotionHeight == OutConstants.OutputHeight)
            ? 1
            : 0;
}

void RCAS_Common::FillMotionConstants(InternalConstantsBaba& OutConstants, const RcasConstants& InConstants,
                                      SharpenShader InShader)
{
    // Same mapping as the depth aware shaders, 0.5 strength is the 1.0 Intensity of the ReShade shader
    // and the trained strength of OptiSharpen
    OutConstants.Sharpness = InConstants.Sharpness * 2.0f;

    if (InShader == SharpenShader::OptiSharpen)
    {
        static_assert(OptiModel(OptiVariant::Rich) == 0);
        OutConstants.Model = OptiModel((OptiVariant) _optiModel);
        OutConstants.ViewMode = Config::Instance()->OptiSharpenDebugView.value_or_default();
        OutConstants.TextureStrength = Config::Instance()->OptiSharpenTexture.value_or_default();
#ifdef OPTI_LIMITER_TEST
        // LimiterPreset of the opti_sharpen_*_b50_limiters.hlsl shaders, the other models ignore it
        OutConstants.EdgeResponse = (float) Config::Instance()->LimiterPreset.value_or_default();
#endif
    }
    else
    {
        OutConstants.EdgeResponse = Config::Instance()->BabaNeuralEdgeResponse.value_or_default();
        OutConstants.Model = Config::Instance()->BabaNeuralModel.value_or_default();
        OutConstants.ViewMode = Config::Instance()->BabaNeuralDebugView.value_or_default();
    }

    OutConstants.ClampOutput = Config::Instance()->DAClampOutput.value_or(false) ? 1 : 0;
    OutConstants.IsHdr = InConstants.IsHdr ? 1 : 0;

    OutConstants.MvScaleX = InConstants.MvScaleX;
    OutConstants.MvScaleY = InConstants.MvScaleY;

    OutConstants.DynamicSharpenEnabled = (Config::Instance()->MotionSharpnessEnabled.value_or_default() &&
                                          OutConstants.MotionWidth > 0 && OutConstants.MotionHeight > 0)
                                             ? 1
                                             : 0;
    OutConstants.Debug = Config::Instance()->MotionSharpnessDebug.value_or_default() ? 1 : 0;
    OutConstants.MotionSharpness = Config::Instance()->MotionSharpness.value_or_default();
    OutConstants.MotionThreshold = Config::Instance()->MotionThreshold.value_or_default();
    OutConstants.MotionScaleLimit = Config::Instance()->MotionScaleLimit.value_or_default();

    OutConstants.DisplaySizeMV =
        (OutConstants.MotionWidth == OutConstants.OutputWidth && OutConstants.MotionHeight == OutConstants.OutputHeight)
            ? 1
            : 0;
}
