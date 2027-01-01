#include "pch.h"
#include "IFGFeature.h"
#include <Config.h>
#include <low_latency/input/input_common.h>
#include <low_latency/input/camera_scan.h>
#include <low_latency/input/ue_camera.h>
#include <shaders/reproject/Reproject.h>
#include <shaders/reproject/CameraLatch.h>

int IFGFeature::GetIndex() { return (_frameCount % BUFFER_COUNT); }

int IFGFeature::GetIndexWillBeDispatched() { return (NextDispatchFrame() % BUFFER_COUNT); }

UINT64 IFGFeature::StartNewFrame()
{
    _frameCount++;

    if (_lastDispatchedFrame == 0 || (_frameCount - _lastDispatchedFrame) > 2)
    {
        LOG_WARN("Frame count jumped too much! _frameCount: {}, _lastDispatchedFrame: {}", _frameCount,
                 _lastDispatchedFrame);

        _lastDispatchedFrame = _frameCount - 1;
    }

    auto fIndex = GetIndex();
    LOG_DEBUG("_frameCount: {}, fIndex: {}", _frameCount, fIndex);

    _resourceReady[fIndex].clear();
    _waitingExecute[fIndex] = false;

    _noUi[fIndex] = true;
    _noDistortionField[fIndex] = true;
    _noHudless[fIndex] = true;
    _cameraMotionKnown[fIndex] = false;
    _projectionKnown[fIndex] = false;

    NewFrame();

    return _frameCount;
}

bool IFGFeature::IsResourceReady(FG_ResourceType type, int index)
{
    if (index < 0)
        index = GetIndex();

    return _resourceReady[index].contains(type);
}

bool IFGFeature::WaitingExecution(int index)
{
    if (index < 0)
        index = GetIndex();

    return _waitingExecute[index];
}
void IFGFeature::SetExecuted(int index)
{
    if (index < 0)
        index = GetIndex();

    _waitingExecute[index] = false;
}

bool IFGFeature::IsUsingUI() { return !_noUi[GetIndex()]; }
bool IFGFeature::IsUsingUIAny()
{
    for (const auto& value : _noUi)
        if (value == false)
            return true;

    return false;
}
bool IFGFeature::IsUsingDistortionField() { return !_noDistortionField[GetIndex()]; }
bool IFGFeature::IsUsingHudless(int index)
{
    if (index < 0)
        index = GetIndex();

    return !_noHudless[index];
}

bool IFGFeature::IsUsingHudlessAny()
{
    for (const auto& value : _noHudless)
        if (value == false)
            return true;

    return false;
}

bool IFGFeature::CheckForRealObject(std::string functionName, IUnknown* pObject, IUnknown** ppRealObject)
{
    if (streamlineRiid.Data1 == 0)
    {
        auto iidResult = IIDFromString(L"{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}", &streamlineRiid);

        if (iidResult != S_OK)
            return false;
    }

    auto qResult = pObject->QueryInterface(streamlineRiid, (void**) ppRealObject);

    if (qResult == S_OK && *ppRealObject != nullptr)
    {
        LOG_INFO("{} Streamline proxy found!", functionName);
        (*ppRealObject)->Release();
        return true;
    }

    return false;
}

int IFGFeature::GetDispatchIndex(UINT64& willDispatchFrame)
{
    LOG_DEBUG("_lastDispatchedFrame: {},  _frameCount: {}", _lastDispatchedFrame, _frameCount);

    // We are in same frame
    if (_frameCount == _lastDispatchedFrame)
        return -1;

    willDispatchFrame = NextDispatchFrame();

    _lastDispatchedFrame = willDispatchFrame;
    _lastFGFrame = State::Instance().fgLastFrame;

    return (willDispatchFrame % BUFFER_COUNT);
}

// Shared by GetDispatchIndex and GetIndexWillBeDispatched so they pick the same slot
UINT64 IFGFeature::NextDispatchFrame()
{
    if (_presentFrame > _lastDispatchedFrame && _presentFrame <= _frameCount)
        return _presentFrame;

    // Nothing dispatched since (re)activation: +1 would be frame 1, XeFG needs it to match the tagged frame id
    if (_lastDispatchedFrame == 0)
        return _frameCount;

    auto frame = _lastDispatchedFrame + 1; // By default render next one

    auto hasInputs = [this](int index)
    {
        return HasResource(FG_ResourceType::Depth, index) || HasResource(FG_ResourceType::Velocity, index) ||
               HasResource(FG_ResourceType::UIColor, index) || HasResource(FG_ResourceType::HudlessColor, index);
    };

    // Nothing was tagged for the older frame: inputs placed through this function (Streamline with frameId 0)
    // would otherwise keep landing one frame behind the present
    if (frame < _frameCount && !hasInputs(frame % BUFFER_COUNT))
        return _frameCount;

    auto diff = _frameCount - _lastDispatchedFrame;
    if (diff > Config::Instance()->FGAllowedFrameAhead.value_or_default() && hasInputs(GetIndex()))
        frame = _frameCount; // Set dispatch frame as latest one

    return frame;
}

bool IFGFeature::IsActive() { return _isActive || _waitingNewFrameData; }

bool IFGFeature::IsGenerating() { return _isActive && !_waitingNewFrameData && !IsPaused(); }

void IFGFeature::Disable()
{
    Deactivate();
    _waitingNewFrameData = false;
}

bool IFGFeature::IsPaused() { return _targetFrame != 0 && _targetFrame >= _frameCount; }

bool IFGFeature::IsDispatched() { return _lastDispatchedFrame == _frameCount; }

bool IFGFeature::IsLowResMV() { return !_constants.flags[FG_Flags::DisplayResolutionMVs]; }

bool IFGFeature::IsAsync() { return _constants.flags[FG_Flags::Async]; }

bool IFGFeature::IsHdr() { return _constants.flags[FG_Flags::Hdr]; }

bool IFGFeature::IsJitteredMVs() { return _constants.flags[FG_Flags::JitteredMVs]; }

bool IFGFeature::IsInvertedDepth() { return _constants.flags[FG_Flags::InvertedDepth]; }

bool IFGFeature::IsInfiniteDepth() { return _constants.flags[FG_Flags::InfiniteDepth]; }

void IFGFeature::SetFrameCount(UINT64 frameId)
{
    // XeFG needs increasing frame ids, so it's only moved forward until its context is destroyed
    if (frameId < _frameCount && State::Instance().activeFgOutput == FGOutput::XeFG && !_allowLowerFrameId)
    {
        LOG_TRACE("Prevented setting frame count! Old: {}, New: {}", _frameCount, frameId);
        return;
    }

    _allowLowerFrameId = false;
    _frameCount = frameId;
}

void IFGFeature::SetPresentFrame(UINT64 frame) { _presentFrame = frame; }

void IFGFeature::SetJitter(float x, float y, int index)
{
    if (index < 0)
        index = GetIndex();

    _jitterX[index] = x;
    _jitterY[index] = y;
}

void IFGFeature::SetMVScale(float x, float y, int index)
{
    if (index < 0)
        index = GetIndex();

    _mvScaleX[index] = x;
    _mvScaleY[index] = y;
}

void IFGFeature::SetCameraValues(float nearValue, float farValue, float vFov, float aspectRatio, float meterFactor,
                                 int index)
{
    if (index < 0)
        index = GetIndex();

    _cameraFar[index] = farValue;
    _cameraNear[index] = nearValue;
    _cameraVFov[index] = vFov;
    _cameraAspectRatio[index] = aspectRatio;
    _meterFactor[index] = meterFactor;
}

void IFGFeature::SetCameraData(float cameraPosition[3], float cameraUp[3], float cameraRight[3], float cameraForward[3],
                               int index, bool live)
{
    if (index < 0)
        index = GetIndex();

    std::memcpy(_cameraPosition[index], cameraPosition, 3 * sizeof(float));
    std::memcpy(_cameraUp[index], cameraUp, 3 * sizeof(float));
    std::memcpy(_cameraRight[index], cameraRight, 3 * sizeof(float));
    std::memcpy(_cameraForward[index], cameraForward, 3 * sizeof(float));

    _cameraSeq[index] =
        PublishRenderedCamera(cameraPosition, cameraUp, cameraRight, cameraForward, live, _cameraWarpPosition[index]);
}

uint32_t IFGFeature::PublishRenderedCamera(const float cameraPosition[3], const float cameraUp[3],
                                           const float cameraRight[3], const float cameraForward[3], bool live,
                                           float* warpPosition)
{
    auto& latch = CameraLatch::getInstance();

    // While Unreal's game thread camera is the publisher, the frame only gets the number of its matched sample
    uint32_t seq = 0;
    float position[3];
    std::memcpy(position, cameraPosition, sizeof(position));

    if (!UeCamera::OnRenderedCamera(cameraPosition, cameraUp, cameraRight, cameraForward, seq, position))
    {
        // The same while a camera found in the game's memory is the publisher; it also learns from every rendered
        // camera. It publishes in the space of the render-time positions
        if (CameraScan::OnRenderedCamera(cameraPosition, cameraUp, cameraRight, cameraForward, seq))
        {
            std::memcpy(position, cameraPosition, sizeof(position));
        }
        else
        {
            // Reaches the GPU right away, a frame that is presented later can be warped to it
            seq = latch.publish(position, cameraRight, cameraUp, cameraForward, live);
        }
    }

    latch.rememberRendered(cameraPosition, cameraForward, position, seq);

    if (warpPosition != nullptr)
        std::memcpy(warpPosition, position, sizeof(position));

    return seq;
}

void IFGFeature::SetCameraMotion(const float clipToPrevClip[16], const float prevClipToClip[16], int index)
{
    if (index < 0)
        index = GetIndex();

    std::memcpy(_clipToPrevClip[index], clipToPrevClip, 16 * sizeof(float));
    std::memcpy(_prevClipToClip[index], prevClipToClip, 16 * sizeof(float));
    _cameraMotionKnown[index] = true;
}

void IFGFeature::SetProjection(const float viewToClip[16], const float clipToView[16], int index)
{
    if (index < 0)
        index = GetIndex();

    std::memcpy(_viewToClip[index], viewToClip, 16 * sizeof(float));
    std::memcpy(_clipToView[index], clipToView, 16 * sizeof(float));
    _projectionKnown[index] = true;
}

void IFGFeature::SetFrameTimeDelta(double delta, int index)
{
    if (index < 0)
        index = GetIndex();

    _ftDelta[index] = delta;
}

void IFGFeature::SetReset(UINT reset, int index)
{
    if (index < 0)
        index = GetIndex();

    _reset[index] = reset;
}

void IFGFeature::SetInterpolationRect(UINT64 width, UINT height, int index)
{
    if (index < 0)
        index = GetIndex();

    _interpolationWidth[index] = width;
    _interpolationHeight[index] = height;
}

void IFGFeature::GetInterpolationRect(UINT64& width, UINT& height, int index)
{
    if (index < 0)
        index = GetIndex();

    width = _interpolationWidth[index];
    height = _interpolationHeight[index];
}

void IFGFeature::SetInterpolationPos(UINT left, UINT top, int index)
{
    if (index < 0)
        index = GetIndex();

    _interpolationLeft[index] = left;
    _interpolationTop[index] = top;
}

void IFGFeature::GetInterpolationPos(UINT& left, UINT& top, int index)
{
    if (index < 0)
        index = GetIndex();

    if (_interpolationLeft[index].has_value())
        left = _interpolationLeft[index].value();
    else
        left = 0;

    if (_interpolationTop[index].has_value())
        top = _interpolationTop[index].value();
    else
        top = 0;
}

void IFGFeature::ClearInterpolationPos(int index)
{
    if (index < 0)
        index = GetIndex();

    _interpolationLeft[index].reset();
    _interpolationTop[index].reset();
}

bool IFGFeature::InputHasSubrects()
{
    const auto input = State::Instance().activeFgInput;
    return input == FGInput::DLSSG || input == FGInput::XeFG;
}

void IFGFeature::ResetCounters() { _targetFrame = _frameCount; }

void IFGFeature::UpdateTarget()
{
    _targetFrame = _frameCount + 10;
    //_lastDispatchedFrame = 0;
    LOG_DEBUG("Current frame: {} target frame: {}", _frameCount, _targetFrame);
}

UINT64 IFGFeature::FrameCount() { return _frameCount; }

UINT64 IFGFeature::LastDispatchedFrame() { return _lastDispatchedFrame; }

UINT64 IFGFeature::TargetFrame() { return _targetFrame; }

void IFGFeature::SetResourceReady(FG_ResourceType type, int index)
{
    if (index < 0)
        index = GetIndex();

    _resourceReady[index][type] = true;
    _resourceFrame[type] = _frameCount;
}

UINT IFGFeature::GetInterpolatedFrameCount() const
{
    // Dynamic MFG's 1X: no frames generated while the output keeps its count
    if (_generationOff)
        return 0;

    return _framesToInterpolate < 0 ? 1 : _framesToInterpolate;
}

int IFGFeature::GetMaxInterpolationCount() const { return _maxInterpolationCount; }

bool IFGFeature::GetDMFGSupport() const { return _supportsDMFG; }

void IFGFeature::FilloutReprojectionData(FilloutData& data, int fIndex)
{
    UeCamera::OnReprojectionFrame();

    auto& input = InputCollection::getInstance();
    auto previousIndex = (fIndex + BUFFER_COUNT - 1) % BUFFER_COUNT;

    data.diffThreshold = 0.01f;
    data.mouseDeltaSinceSim = input.readDeltaSinceSim(_frameCount);
    data.mouseDeltaSimToSim = input.readSimsDelta(_frameCount);
    data.lateLatch = Config::Instance()->ReprojectionLateLatch.value_or_default();
    data.simStartMouse = input.readCumulativeAtSim(_frameCount);
    data.screenWidth = (uint32_t) _interpolationWidth[fIndex];
    data.screenHeight = (uint32_t) _interpolationHeight[fIndex];
    data.invertedDepth = _constants.flags[FG_Flags::InvertedDepth];

    data.cameraVFov = _cameraVFov[fIndex];
    data.cameraAspectRatio = _cameraAspectRatio[fIndex];
    std::memcpy(data.cameraUp, _cameraUp[fIndex], 3 * sizeof(float));
    std::memcpy(data.cameraRight, _cameraRight[fIndex], 3 * sizeof(float));
    std::memcpy(data.cameraForward, _cameraForward[fIndex], 3 * sizeof(float));
    std::memcpy(data.cameraPrevForward, _cameraForward[previousIndex], 3 * sizeof(float));
    std::memcpy(data.cameraPosition, _cameraWarpPosition[fIndex], 3 * sizeof(float));
    data.cameraNear = _cameraNear[fIndex];
    data.cameraFar = _cameraFar[fIndex];

    // The far plane next to an infinite depth is only a placeholder
    if (IsInfiniteDepth())
    {
        data.cameraNear = std::min(_cameraNear[fIndex], _cameraFar[fIndex]);
        data.cameraFar = std::numeric_limits<float>::infinity();
    }

    data.hasPrevCamera = _frameCount > 1;
    std::memcpy(data.cameraPrevUp, _cameraUp[previousIndex], 3 * sizeof(float));
    std::memcpy(data.cameraPrevRight, _cameraRight[previousIndex], 3 * sizeof(float));
    std::memcpy(data.cameraPrevPosition, _cameraWarpPosition[previousIndex], 3 * sizeof(float));

    data.frameId = _frameCount;
    data.reset = _reset[fIndex] != 0;

    data.mvScaleX = _mvScaleX[fIndex];
    data.mvScaleY = _mvScaleY[fIndex];

    data.renderedCameraSeq = _cameraSeq[fIndex];
    data.newestCameraSeq = CameraLatch::getInstance().newestSeq();
}
