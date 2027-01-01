#include "pch.h"

#include "DLSSG_Common.h"

#include <hooks/Reflex_Hooks.h>
#include <framegen/CameraProjection.h>
#include <framegen/IFGFeature_Dx12.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <framegen/overlap/FGOverlapStreamlineHost_Dx12.h>

#include <magic_enum.hpp>

#include <DirectXMath.h>

using namespace DirectX;

feature_version DLSSG_Common::Version()
{
    if (StreamlineProxy::LoadStreamline())
        return StreamlineProxy::Version();

    return { 0, 0, 0 };
}

void DLSSG_Common::Activate()
{
    LOG_DEBUG("");

    if (!_isActive)
    {
        // Present markers sent while Reflex is off are dropped, the first dispatch comes after the present start
        sl::ReflexOptions reflexConst = {};
        reflexConst.mode = sl::ReflexMode::eLowLatency;
        ScopedOptiScalerReflex optiScalerCall {};

        if (StreamlineProxy::ReflexSetOptions() != nullptr)
            StreamlineProxy::Call(StreamlineProxy::ReflexSetOptions(), reflexConst);

        _queueParallelism = QueueParallelism();

        UpdateTarget();
        _isActive = true;
    }
}

void DLSSG_Common::Deactivate()
{
    LOG_DEBUG("");

    if (_isActive)
    {
        WaitForTaggedInputs();

        sl::DLSSGOptions options {};
        options.mode = sl::DLSSGMode::eOff;

        // Same mode as the eOn options before, it changes only between an eOff and the next eOn
        options.queueParallelismMode = _queueParallelism;

        if (StreamlineProxy::DLSSGSetOptions() != nullptr)
            // Potential crash point on exit
            StreamlineProxy::Call(StreamlineProxy::DLSSGSetOptions(), _viewport, options);

        sl::ReflexOptions reflexConst = {};
        reflexConst.mode = sl::ReflexMode::eOff;
        reflexConst.useMarkersToOptimize = false;
        ScopedOptiScalerReflex optiScalerCall {};

        if (StreamlineProxy::ReflexSetOptions() != nullptr)
            StreamlineProxy::Call(StreamlineProxy::ReflexSetOptions(), reflexConst);

        _isActive = false;
    }
}

void DLSSG_Common::PauseAfterError()
{
    State::Instance().fgChanged = true;
    UpdateTarget();
    Deactivate();
}

void DLSSG_Common::QueryState()
{
    sl::DLSSGState dlssgState {};
    sl::DLSSGOptions dlssgOptions {};
    if (StreamlineProxy::Call(StreamlineProxy::DLSSGGetState(), _viewport, dlssgState, &dlssgOptions) ==
        sl::Result::eOk)
    {
        _streamlineMaxInterpolationCount = dlssgState.numFramesToGenerateMax;

        // Streamline's own, the menu limits it to the nvngx providers like the count sent is
        State::Instance().dlssgMfgMax = _streamlineMaxInterpolationCount;

        _streamlineSupportsDMFG = dlssgState.bIsDynamicMFGSupported == sl::Boolean::eTrue;

        LimitToProvider();
        LOG_INFO("Max supported interpolations: {} (Streamline's: {})", _maxInterpolationCount,
                 dlssgState.numFramesToGenerateMax);

        // D3D12: the FG overlap logs whether this is the fence its queue hooks saw the game's queue wait on
        if (dynamic_cast<IFGFeature_Dx12*>(this) != nullptr)
            FGOverlapStreamlineHost_Dx12::ReportInputsFence(dlssgState.inputsProcessingCompletionFence);
    }
}

void DLSSG_Common::LimitToProvider()
{
    // Read first, a change while limiting gets another pass
    _providerState = ((uint64_t) Nvngx_FG::Generation() << 1) | (Nvngx_FG::SwitchPending() ? 1 : 0);
    _maxInterpolationCount = Nvngx_FG::limitToProvider(_streamlineMaxInterpolationCount);

    // Streamline's dynamic mode picks counts up to its own maximum, a lower provider limit doesn't hold with it
    _supportsDMFG = _streamlineSupportsDMFG && _maxInterpolationCount >= _streamlineMaxInterpolationCount;
}

void DLSSG_Common::FollowProvider()
{
    const uint64_t providerState = ((uint64_t) Nvngx_FG::Generation() << 1) | (Nvngx_FG::SwitchPending() ? 1 : 0);

    if (providerState == _providerState)
        return;

    const int previous = _maxInterpolationCount;
    LimitToProvider();

    if (_maxInterpolationCount != previous)
        LOG_INFO("Nvngx FG provider limit changed max interpolations {} -> {}", previous, _maxInterpolationCount);
}

int DLSSG_Common::TargetCount() const
{
    auto config = Config::Instance();
    return std::clamp(config->FGInterpolationCount(config->FGDLSSGInterpolationCount.value_or_default()), 1,
                      std::max(_maxInterpolationCount, 1));
}

bool DLSSG_Common::SetOptions(bool gameMarkersReachStreamline)
{
    auto config = Config::Instance();

    // Sent every frame, a provider limit that changed is in these options
    FollowProvider();

    // Only Streamline's own limit lowers the setting, TargetCount applies the provider's so the setting stays for a
    // provider with more
    if (config->FGDLSSGInterpolationCount.value_or_default() > _streamlineMaxInterpolationCount)
    {
        config->FGDLSSGInterpolationCount = _streamlineMaxInterpolationCount;
        LOG_WARN("Requested interpolation count is higher than max supported, setting to max: {}",
                 _streamlineMaxInterpolationCount);
    }

    const int targetCount = TargetCount();

    sl::DLSSGOptions options {};
    options.mode = sl::DLSSGMode::eOn;
    options.numFramesToGenerate = targetCount;
    options.queueParallelismMode = _queueParallelism;

    // Can change on any frame, the nvngx replacements have no detection
    if (config->FGDLSSGFullscreenMenuDetection.value_or_default() &&
        State::Instance().activeFgNvngx == FGNvngxReplacement::None)
    {
        options.flags |= sl::DLSSGFlags::eEnableFullscreenMenuDetection;
    }

    // Under a provider limit below Streamline's max the limited count goes with eOn
    if (config->FGDLSSGForceDMFG.value_or_default() && (_supportsDMFG || !_streamlineSupportsDMFG))
    {
        options.mode = sl::DLSSGMode::eDynamic;
        options.dynamicTargetFrameRate = config->FGDLSSGFramerateTargetDMFG.value_or_default();
    }

    auto dlssgSetOptionsResult = StreamlineProxy::Call(StreamlineProxy::DLSSGSetOptions(), _viewport, options);

    // Only a warning, Streamline applies the options and returns it on every call while over the VRAM budget
    const bool overVRAMBudget = dlssgSetOptionsResult == sl::Result::eWarnOutOfVRAM;
    const bool optionsApplied = dlssgSetOptionsResult == sl::Result::eOk || overVRAMBudget;

    if (overVRAMBudget && !_overVRAMBudget)
        LOG_WARN("Streamline is over the VRAM budget, expect lower performance");

    _overVRAMBudget = overVRAMBudget;

    if (!optionsApplied)
    {
        LOG_ERROR("Couldn't set DLSSG options, error: {}", magic_enum::enum_name(dlssgSetOptionsResult));
    }
    else
    {
        if (_framesToInterpolate != targetCount)
        {
            LOG_INFO("Interpolation count changed {} -> {}", _framesToInterpolate, targetCount);
            _framesToInterpolate = targetCount;
        }

        if (_appliedQueueParallelism != _queueParallelism)
        {
            LOG_INFO("DLSSG queue parallelism mode: {}", magic_enum::enum_name(_queueParallelism));
            _appliedQueueParallelism = _queueParallelism;
        }
    }

    sl::ReflexOptions reflexConst = {};
    reflexConst.mode = sl::ReflexMode::eLowLatency;
    reflexConst.useMarkersToOptimize = gameMarkersReachStreamline && ReflexHooks::gameIsSendingMarkers();

    ScopedOptiScalerReflex optiScalerCall {};
    auto reflexSetOptionsResult = StreamlineProxy::Call(StreamlineProxy::ReflexSetOptions(), reflexConst);

    if (reflexSetOptionsResult != sl::Result::eOk)
        LOG_ERROR("Couldn't set Reflex options, error: {}", magic_enum::enum_name(reflexSetOptionsResult));

    return optionsApplied;
}

void DLSSG_Common::SetGameConstants(const sl::Constants& constants)
{
    auto& slot = _gameConstants[GetIndex()];
    slot.frame = _frameCount;
    slot.constants = constants;

    // Only valid during the game's call
    slot.constants->next = nullptr;
}

bool DLSSG_Common::SetConstants(int fIndex, uint32_t frameId, uint32_t mvWidth, uint32_t mvHeight)
{
    sl::Constants constData = {};

    const auto& gameSlot = _gameConstants[fIndex];
    const sl::Constants* gameConstants =
        gameSlot.constants.has_value() && gameSlot.frame == frameId ? &*gameSlot.constants : nullptr;

    // Streamline wants near < far, the upscaler input has them swapped for inverted depth like FFX wants
    float cameraNear = std::min(_cameraNear[fIndex], _cameraFar[fIndex]);
    float cameraFar = std::max(_cameraNear[fIndex], _cameraFar[fIndex]);

    if (IsInfiniteDepth())
        cameraFar = std::numeric_limits<float>::infinity();

    if (_cameraPosition[fIndex][0] != 0.0f || _cameraPosition[fIndex][1] != 0.0f || _cameraPosition[fIndex][2] != 0.0f)
    {
        constData.cameraPos.x = _cameraPosition[fIndex][0];
        constData.cameraPos.y = _cameraPosition[fIndex][1];
        constData.cameraPos.z = _cameraPosition[fIndex][2];

        constData.cameraUp.x = _cameraUp[fIndex][0];
        constData.cameraUp.y = _cameraUp[fIndex][1];
        constData.cameraUp.z = _cameraUp[fIndex][2];

        constData.cameraFwd.x = _cameraForward[fIndex][0];
        constData.cameraFwd.y = _cameraForward[fIndex][1];
        constData.cameraFwd.z = _cameraForward[fIndex][2];

        constData.cameraRight.x = _cameraRight[fIndex][0];
        constData.cameraRight.y = _cameraRight[fIndex][1];
        constData.cameraRight.z = _cameraRight[fIndex][2];
    }
    else
    {
        constData.cameraPos = { 0.0f, 0.0f, 0.0f };
        constData.cameraUp = { 0.0f, 0.0f, 1.0f };
        constData.cameraRight = { 0.0f, 1.0f, 0.0f };
        constData.cameraFwd = { 1.0f, 0.0f, 0.0f };
    }

    constData.cameraPinholeOffset = { 0.0f, 0.0f };

    // Never left at Streamline's defaults, those are FLT_MAX
    {
        XMFLOAT4X4 temp;
        XMStoreFloat4x4(&temp, XMMatrixIdentity());
        memcpy(&constData.clipToLensClip, &temp, sizeof(sl::float4x4));
        memcpy(&constData.clipToPrevClip, &temp, sizeof(sl::float4x4));
        memcpy(&constData.prevClipToClip, &temp, sizeof(sl::float4x4));
    }

    if (gameConstants != nullptr)
    {
        constData.clipToPrevClip = gameConstants->clipToPrevClip;
        constData.prevClipToClip = gameConstants->prevClipToClip;
    }

    // The input's camera motion, in place of a camera standing still
    if (_cameraMotionKnown[fIndex])
    {
        memcpy(&constData.clipToPrevClip, _clipToPrevClip[fIndex], sizeof(sl::float4x4));
        memcpy(&constData.prevClipToClip, _prevClipToClip[fIndex], sizeof(sl::float4x4));
    }

    {
        XMMATRIX cameraViewToClip {};
        XMMATRIX clipToCameraView {};

        float vFov = _cameraVFov[fIndex];

        // Can't be built from invalid values
        if (cameraNear > 0.f && std::isfinite(cameraNear) && !XMScalarNearEqual(vFov, 0.0f, 0.00001f) &&
            !XMScalarNearEqual(_cameraAspectRatio[fIndex], 0.0f, 0.00001f))
        {
            if (XMScalarNearEqual(cameraNear, cameraFar, 0.00001f))
                cameraFar++;

            // A reverse-Z projection for inverted depth, like the game's. DLSSG replacements like Nukem's read near
            // and far back out of it, a regular one loses the far plane to float precision.
            auto projectionNear = IsInvertedDepth() ? cameraFar : cameraNear;
            auto projectionFar = IsInvertedDepth() ? cameraNear : cameraFar;

            cameraViewToClip =
                CameraProjection::Perspective(vFov, _cameraAspectRatio[fIndex], projectionNear, projectionFar, true);
            clipToCameraView = XMMatrixInverse(nullptr, cameraViewToClip);
        }
        else
        {
            LOG_WARN("Can't calculate projectionMatrix");
        }

        // Convert to sl::float4x4 for Streamline
        XMFLOAT4X4 temp;
        XMStoreFloat4x4(&temp, cameraViewToClip);
        memcpy(&constData.cameraViewToClip, &temp, sizeof(sl::float4x4));
        XMStoreFloat4x4(&temp, clipToCameraView);
        memcpy(&constData.clipToCameraView, &temp, sizeof(sl::float4x4));
    }

    // The input's own projection. Without a camera position the basis follows its handedness: w = +z looks down +z.
    if (_projectionKnown[fIndex])
    {
        memcpy(&constData.cameraViewToClip, _viewToClip[fIndex], sizeof(sl::float4x4));
        memcpy(&constData.clipToCameraView, _clipToView[fIndex], sizeof(sl::float4x4));

        if (_cameraPosition[fIndex][0] == 0.0f && _cameraPosition[fIndex][1] == 0.0f &&
            _cameraPosition[fIndex][2] == 0.0f)
        {
            const float forward = _viewToClip[fIndex][11] < 0.0f ? -1.0f : 1.0f;
            constData.cameraRight = { 1.0f, 0.0f, 0.0f };
            constData.cameraUp = { 0.0f, 1.0f, 0.0f };
            constData.cameraFwd = { 0.0f, 0.0f, forward };
        }
    }

    constData.cameraAspectRatio = _cameraAspectRatio[fIndex];
    constData.cameraFOV = _cameraVFov[fIndex];
    constData.cameraNear = cameraNear;
    constData.cameraFar = cameraFar;

    constData.jitterOffset.x = _jitterX[fIndex];
    constData.jitterOffset.y = _jitterY[fIndex];

    constData.mvecScale.x = _mvScaleX[fIndex] / (float) mvWidth;
    constData.mvecScale.y = _mvScaleY[fIndex] / (float) mvHeight;

    if (!Config::Instance()->FGSkipReset.value_or_default())
        constData.reset = _reset[fIndex] != 0 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    else
        constData.reset = sl::Boolean::eFalse;

    constData.depthInverted = IsInvertedDepth() ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    constData.cameraMotionIncluded = sl::Boolean::eTrue;
    constData.motionVectors3D = sl::Boolean::eFalse;
    constData.orthographicProjection = sl::Boolean::eFalse;
    constData.motionVectorsDilated = IsLowResMV() ? sl::Boolean::eFalse : sl::Boolean::eTrue;
    constData.motionVectorsJittered = IsJitteredMVs() ? sl::Boolean::eTrue : sl::Boolean::eFalse;

    // Real DLSSG gets what it would get from the game directly. The nvngx replacements keep the rebuilt projection,
    // they read near and far out of it and not all of them can do that with every game's.
    if (gameConstants != nullptr && State::Instance().activeFgNvngx == FGNvngxReplacement::None)
    {
        const auto cameraPos = constData.cameraPos;
        const auto reset = constData.reset;

        constData = *gameConstants;

        // The position that follows prevClipToClip, the reprojection finds the camera by it
        constData.cameraPos = cameraPos;
        constData.reset = reset;
    }

    LOG_TRACE("frameId: {}, game's constants: {}", frameId, gameConstants != nullptr);

    auto tokenResult = StreamlineProxy::Call(StreamlineProxy::GetNewFrameToken(), _frameToken, &frameId);
    if (tokenResult != sl::Result::eOk)
    {
        LOG_ERROR("GetNewFrameToken error: {} ({})", magic_enum::enum_name(tokenResult), (UINT) tokenResult);
        PauseAfterError();
        return false;
    }

    auto result = StreamlineProxy::Call(StreamlineProxy::SetConstants(), constData, *_frameToken, _viewport);
    if (result != sl::Result::eOk)
    {
        LOG_ERROR("SetConstants error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        PauseAfterError();
        return false;
    }

    return true;
}
