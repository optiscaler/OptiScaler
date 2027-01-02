#include <pch.h>
#include <Config.h>
#include "FSR2Feature_Vk.h"
#include "nvsdk_ngx_vk.h"
#include "MathUtils.h"

using namespace OptiMath;

bool FSR2FeatureVk::InitFSR2(const NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (IsInited())
        return true;

    if (PhysicalDevice == nullptr)
    {
        LOG_ERROR("PhysicalDevice is null!");
        return false;
    }

    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};

        auto scratchBufferSize = ffxFsr2GetScratchMemorySizeVK(PhysicalDevice);
        void* scratchBuffer = calloc(scratchBufferSize, 1);

        auto errorCode = ffxFsr2GetInterfaceVK(&_contextDesc.callbacks, scratchBuffer, scratchBufferSize,
                                               PhysicalDevice, vkGetDeviceProcAddr);

        if (errorCode != FFX_OK)
        {
            LOG_ERROR("ffxGetInterfaceVK error: {0}", ResultToString(errorCode));
            free(scratchBuffer);
            return false;
        }

        _contextDesc.device = ffxGetDeviceVK(Device);

        if (Config::Instance()->OutputScalingEnabled.value_or_default() &&
            (LowResMV() || RenderWidth() == DisplayWidth()))
        {
            float ssMulti = Config::Instance()->OutputScalingMultiplier.value_or_default();

            if (ssMulti < 0.5f)
            {
                ssMulti = 0.5f;
                Config::Instance()->OutputScalingMultiplier.set_volatile_value(ssMulti);
            }
            else if (ssMulti > 3.0f)
            {
                ssMulti = 3.0f;
                Config::Instance()->OutputScalingMultiplier.set_volatile_value(ssMulti);
            }

            _targetWidth = static_cast<unsigned int>(DisplayWidth() * ssMulti);
            _targetHeight = static_cast<unsigned int>(DisplayHeight() * ssMulti);
        }
        else
        {
            _targetWidth = DisplayWidth();
            _targetHeight = DisplayHeight();
        }

        // Handle supersampling/downscaling when render resolution exceeds display resolution
        if (RenderWidth() > DisplayWidth() || RenderHeight() > DisplayHeight())
        {
            _contextDesc.maxRenderSize.width = RenderWidth();
            _contextDesc.maxRenderSize.height = RenderHeight();

            // if output scaling active let it to handle downsampling
            if (Config::Instance()->OutputScalingEnabled.value_or_default() &&
                (LowResMV() || RenderWidth() == DisplayWidth()))
            {
                // update target res
                _targetWidth = std::max(TargetWidth(), _contextDesc.maxRenderSize.width);
                _targetHeight = std::max(TargetHeight(), _contextDesc.maxRenderSize.height);

                _contextDesc.displaySize.width = _targetWidth;
                _contextDesc.displaySize.height = _targetHeight;
            }
            else
            {
                _contextDesc.displaySize.width = DisplayWidth();
                _contextDesc.displaySize.height = DisplayHeight();
            }
        }
        else
        {
            _contextDesc.maxRenderSize.width = TargetWidth() > DisplayWidth() ? TargetWidth() : DisplayWidth();
            _contextDesc.maxRenderSize.height = TargetHeight() > DisplayHeight() ? TargetHeight() : DisplayHeight();
            _contextDesc.displaySize.width = TargetWidth();
            _contextDesc.displaySize.height = TargetHeight();
        }

        _contextDesc.flags = 0;

        if (DepthInverted())
            _contextDesc.flags |= FFX_FSR2_ENABLE_DEPTH_INVERTED;

        if (DepthInfinite())
            _contextDesc.flags |= FFX_FSR2_ENABLE_DEPTH_INFINITE;

        if (AutoExposure())
            _contextDesc.flags |= FFX_FSR2_ENABLE_AUTO_EXPOSURE;

        if (IsHdr())
            _contextDesc.flags |= FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE;

        if (JitteredMV())
            _contextDesc.flags |= FFX_FSR2_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;

        if (!LowResMV())
            _contextDesc.flags |= FFX_FSR2_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;

#if _DEBUG
        _contextDesc.flags |= FFX_FSR2_ENABLE_DEBUG_CHECKING;
        _contextDesc.fpMessage = FfxLogCallback;
#endif

        LOG_DEBUG("ffxFsr2ContextCreate!");

        auto ret = ffxFsr2ContextCreate(&_context, &_contextDesc);

        if (ret != FFX_OK)
        {
            LOG_ERROR("ffxFsr2ContextCreate error: {0}", ResultToString(ret));

            // The destructor frees it only for inited features
            free(_contextDesc.callbacks.scratchBuffer);
            _contextDesc.callbacks.scratchBuffer = nullptr;

            return false;
        }
    }

    SetInit(true);

    return true;
}

bool FSR2FeatureVk::InitInternal(VkCommandBuffer InCmdList, NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (IsInited())
        return true;

    return InitFSR2(InParameters);
}

bool FSR2FeatureVk::EvaluateInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (!IsInited())
        return false;

    auto& cfg = *Config::Instance();
    const auto& ngxParams = *InParameters;

    FfxFsr2DispatchDescription params {};

    InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &params.jitterOffset.x);
    InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &params.jitterOffset.y);

    unsigned int reset = 0;
    InParameters->Get(NVSDK_NGX_Parameter_Reset, &reset);
    params.reset = (reset == 1);

    GetRenderResolution(InParameters, &params.renderSize.width, &params.renderSize.height);

    LOG_DEBUG("Input Resolution: {0}x{1}", params.renderSize.width, params.renderSize.height);

    params.commandList = ffxGetCommandListVK(InCmdBuffer);

    NVSDK_NGX_Resource_VK* paramColor = nullptr;
    InParameters->Get(NVSDK_NGX_Parameter_Color, (void**) &paramColor);
    paramColor = SubrectInput(InCmdBuffer, paramColor, SubrectSlot::Color);

    if (paramColor)
    {
        LOG_DEBUG("Color exist..");

        params.color = ffxGetTextureResourceVK(
            &_context, paramColor->Resource.ImageViewInfo.Image, paramColor->Resource.ImageViewInfo.ImageView,
            paramColor->Resource.ImageViewInfo.Width, paramColor->Resource.ImageViewInfo.Height,
            paramColor->Resource.ImageViewInfo.Format, (wchar_t*) L"FSR2_Color", FFX_RESOURCE_STATE_COMPUTE_READ);
    }
    else
    {
        LOG_ERROR("Color not exist!!");
        return false;
    }

    NVSDK_NGX_Resource_VK* paramVelocity = nullptr;
    InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, (void**) &paramVelocity);
    paramVelocity = SubrectInput(InCmdBuffer, paramVelocity, SubrectSlot::MV);

    if (paramVelocity)
    {
        LOG_DEBUG("MotionVectors exist..");

        params.motionVectors = ffxGetTextureResourceVK(
            &_context, paramVelocity->Resource.ImageViewInfo.Image, paramVelocity->Resource.ImageViewInfo.ImageView,
            paramVelocity->Resource.ImageViewInfo.Width, paramVelocity->Resource.ImageViewInfo.Height,
            paramVelocity->Resource.ImageViewInfo.Format, (wchar_t*) L"FSR2_MotionVectors",
            FFX_RESOURCE_STATE_COMPUTE_READ);
    }
    else
    {
        LOG_ERROR("MotionVectors not exist!!");
        return false;
    }

    NVSDK_NGX_Resource_VK* paramOutput = nullptr;
    InParameters->Get(NVSDK_NGX_Parameter_Output, (void**) &paramOutput);

    if (paramOutput)
    {
        LOG_DEBUG("Output exist..");

        params.output = ffxGetTextureResourceVK(
            &_context, paramOutput->Resource.ImageViewInfo.Image, paramOutput->Resource.ImageViewInfo.ImageView,
            paramOutput->Resource.ImageViewInfo.Width, paramOutput->Resource.ImageViewInfo.Height,
            paramOutput->Resource.ImageViewInfo.Format, (wchar_t*) L"FSR2_Output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    else
    {
        LOG_ERROR("Output not exist!!");
        return false;
    }

    NVSDK_NGX_Resource_VK* paramDepth = nullptr;
    InParameters->Get(NVSDK_NGX_Parameter_Depth, (void**) &paramDepth);
    paramDepth = SubrectInput(InCmdBuffer, paramDepth, SubrectSlot::Depth);

    if (paramDepth)
    {
        LOG_DEBUG("Depth exist..");

        params.depth = ffxGetTextureResourceVK(
            &_context, paramDepth->Resource.ImageViewInfo.Image, paramDepth->Resource.ImageViewInfo.ImageView,
            paramDepth->Resource.ImageViewInfo.Width, paramDepth->Resource.ImageViewInfo.Height,
            paramDepth->Resource.ImageViewInfo.Format, (wchar_t*) L"FSR2_Depth", FFX_RESOURCE_STATE_COMPUTE_READ);
    }
    else
    {
        LOG_ERROR("Depth not exist!!");
        return false;
    }

    NVSDK_NGX_Resource_VK* paramExp = nullptr;
    if (AutoExposure())
    {
        LOG_DEBUG("AutoExposure enabled!");
    }
    else
    {
        InParameters->Get(NVSDK_NGX_Parameter_ExposureTexture, (void**) &paramExp);

        if (paramExp)
        {
            LOG_DEBUG("ExposureTexture exist..");

            params.exposure = ffxGetTextureResourceVK(
                &_context, paramExp->Resource.ImageViewInfo.Image, paramExp->Resource.ImageViewInfo.ImageView,
                paramExp->Resource.ImageViewInfo.Width, paramExp->Resource.ImageViewInfo.Height,
                paramExp->Resource.ImageViewInfo.Format, (wchar_t*) L"FSR2_Exposure", FFX_RESOURCE_STATE_COMPUTE_READ);
        }
        else
        {
            LOG_DEBUG("AutoExposure disabled but ExposureTexture is not exist, it may cause problems!!");
            State::Instance().autoExposure = true;
            State::Instance().changeBackend[Handle()->Id] = true;
            return true;
        }
    }

    NVSDK_NGX_Resource_VK* paramTransparency = nullptr;
    InParameters->Get("FSR.transparencyAndComposition", (void**) &paramTransparency);

    NVSDK_NGX_Resource_VK* paramReactiveMask = nullptr;
    InParameters->Get("FSR.reactive", (void**) &paramReactiveMask);
    // The DLSS subrect base is for the bias mask, not for the FSR mask
    paramReactiveMask = MaskInput(paramReactiveMask);

    NVSDK_NGX_Resource_VK* paramReactiveMask2 = nullptr;
    InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, (void**) &paramReactiveMask2);

    // Used only without the FSR mask
    if (paramReactiveMask == nullptr)
        paramReactiveMask2 = SubrectInput(InCmdBuffer, MaskInput(paramReactiveMask2), SubrectSlot::Mask);

    if (!Config::Instance()->DisableReactiveMask.value_or(paramReactiveMask == nullptr &&
                                                          paramReactiveMask2 == nullptr))
    {
        if (paramTransparency != nullptr)
        {
            LOG_DEBUG("Using FSR transparency mask..");
            params.transparencyAndComposition = ffxGetTextureResourceVK(
                &_context, paramTransparency->Resource.ImageViewInfo.Image,
                paramTransparency->Resource.ImageViewInfo.ImageView, paramTransparency->Resource.ImageViewInfo.Width,
                paramTransparency->Resource.ImageViewInfo.Height, paramTransparency->Resource.ImageViewInfo.Format,
                (wchar_t*) L"FSR2_Reactive", FFX_RESOURCE_STATE_COMPUTE_READ);
        }

        if (paramReactiveMask != nullptr)
        {
            LOG_DEBUG("Using FSR reactive mask..");
            params.reactive = ffxGetTextureResourceVK(
                &_context, paramReactiveMask->Resource.ImageViewInfo.Image,
                paramReactiveMask->Resource.ImageViewInfo.ImageView, paramReactiveMask->Resource.ImageViewInfo.Width,
                paramReactiveMask->Resource.ImageViewInfo.Height, paramReactiveMask->Resource.ImageViewInfo.Format,
                (wchar_t*) L"FSR2_Reactive", FFX_RESOURCE_STATE_COMPUTE_READ);
        }
        else
        {
            if (paramReactiveMask2 != nullptr)
            {
                LOG_DEBUG("Bias mask exist..");
                if (Config::Instance()->FsrUseMaskForTransparency.value_or_default())
                {
                    params.transparencyAndComposition =
                        ffxGetTextureResourceVK(&_context, paramReactiveMask2->Resource.ImageViewInfo.Image,
                                                paramReactiveMask2->Resource.ImageViewInfo.ImageView,
                                                paramReactiveMask2->Resource.ImageViewInfo.Width,
                                                paramReactiveMask2->Resource.ImageViewInfo.Height,
                                                paramReactiveMask2->Resource.ImageViewInfo.Format,
                                                (wchar_t*) L"FSR2_Transparency", FFX_RESOURCE_STATE_COMPUTE_READ);
                }

                if (Config::Instance()->DlssReactiveMaskBias.value_or_default() > 0.0f)
                {
                    params.reactive =
                        ffxGetTextureResourceVK(&_context, paramReactiveMask2->Resource.ImageViewInfo.Image,
                                                paramReactiveMask2->Resource.ImageViewInfo.ImageView,
                                                paramReactiveMask2->Resource.ImageViewInfo.Width,
                                                paramReactiveMask2->Resource.ImageViewInfo.Height,
                                                paramReactiveMask2->Resource.ImageViewInfo.Format,
                                                (wchar_t*) L"FSR2_Reactive", FFX_RESOURCE_STATE_COMPUTE_READ);
                }
            }
            else
            {
                LOG_DEBUG("Bias mask not exist and its enabled in config, it may cause problems!!");
                Config::Instance()->DisableReactiveMask.set_volatile_value(true);
                return true;
            }
        }
    }

    _hasColor = params.color.resource != nullptr;
    _hasDepth = params.depth.resource != nullptr;
    _hasMV = params.motionVectors.resource != nullptr;
    _hasExposure = params.exposure.resource != nullptr;
    _hasTM = params.transparencyAndComposition.resource != nullptr;
    _accessToReactiveMask = paramReactiveMask != nullptr || paramReactiveMask2 != nullptr;
    _hasOutput = params.output.resource != nullptr;

    params.motionVectorScale.x = 1.0f;
    params.motionVectorScale.y = 1.0f;

    if (InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &params.motionVectorScale.x) != NVSDK_NGX_Result_Success ||
        InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &params.motionVectorScale.y) != NVSDK_NGX_Result_Success)
    {
        LOG_WARN("Can't get motion vector scales!");
    }

    params.enableSharpening = _sharpness > 0.0f;
    params.sharpness = _sharpness;

    const bool useFsrInputs = cfg.FsrUseFsrInputValues.value_or_default();

    if (!useFsrInputs || InParameters->Get(OptiKeys::FSR_NearPlane, &params.cameraNear) != NVSDK_NGX_Result_Success)
    {
        if (DepthInverted())
            params.cameraFar = cfg.FsrCameraNear.value_or_default();
        else
            params.cameraNear = cfg.FsrCameraNear.value_or_default();
    }

    if (!useFsrInputs || InParameters->Get(OptiKeys::FSR_FarPlane, &params.cameraFar) != NVSDK_NGX_Result_Success)
    {
        if (DepthInverted())
            params.cameraNear = cfg.FsrCameraFar.value_or_default();
        else
            params.cameraFar = cfg.FsrCameraFar.value_or_default();
    }

    if (!useFsrInputs ||
        InParameters->Get(OptiKeys::FSR_CameraFovVertical, &params.cameraFovAngleVertical) != NVSDK_NGX_Result_Success)
    {
        if (cfg.FsrVerticalFov.has_value())
            params.cameraFovAngleVertical = GetRadiansFromDeg(cfg.FsrVerticalFov.value());
        else if (cfg.FsrHorizontalFov.value_or_default() > 0.0f)
        {
            const float hFovRad = GetRadiansFromDeg(cfg.FsrHorizontalFov.value());
            params.cameraFovAngleVertical =
                GetVerticalFovFromHorizontal(hFovRad, (float) TargetWidth(), (float) TargetHeight());
        }
        else
            params.cameraFovAngleVertical = GetRadiansFromDeg(60);
    }

    if (!useFsrInputs ||
        InParameters->Get(OptiKeys::FSR_FrameTimeDelta, &params.frameTimeDelta) != NVSDK_NGX_Result_Success)
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, &params.frameTimeDelta) !=
                NVSDK_NGX_Result_Success ||
            params.frameTimeDelta < 1.0f)
            params.frameTimeDelta = (float) GetDeltaTime();
    }

    if (!useFsrInputs || InParameters->Get(OptiKeys::FSR_ViewSpaceToMetersFactor, &params.viewSpaceToMetersFactor) !=
                             NVSDK_NGX_Result_Success)
        params.viewSpaceToMetersFactor = 0.0f;

    if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &params.preExposure) != NVSDK_NGX_Result_Success)
        params.preExposure = 1.0f;

    LOG_DEBUG("Dispatch!!");
    auto result = ffxFsr2ContextDispatch(&_context, &params);

    if (result != FFX_OK)
    {
        LOG_ERROR("ffxFsr2ContextDispatch error: {0}", ResultToString(result));
        return false;
    }

    return true;
}
