#include "pch.h"
#include "Streamline_Inputs_Sl1_Dx12.h"

#include <Config.h>
#include <framegen/CameraProjection.h>
#include <magic_enum.hpp>
#include <resource_tracking/ResTrack_dx12.h>
#include <sl1_reflex.h>

uint64_t Sl1_Inputs_Dx12::TagKey(uint32_t id, sl1::BufferType type)
{
    return (static_cast<uint64_t>(id) << 32) | static_cast<uint32_t>(type);
}

void Sl1_Inputs_Dx12::CheckForFrame(IFGFeature_Dx12* fg, uint32_t frameIndex)
{
    std::scoped_lock lock(_frameBoundaryMutex);

    if (frameIndex != 0)
    {
        LOG_DEBUG("SL1 CheckForFrame: frameIndex:{}, lastPresentFrameId:{}, isFrameFinished:{}", frameIndex,
                  _lastPresentFrameId, _isFrameFinished);

        _isFrameFinished = false;

        fg->SetFrameCount(frameIndex - 1);
        fg->StartNewFrame();
        _currentIndex = fg->GetIndex();
        _frameIdIndex[_currentIndex] = frameIndex;
    }
}

int Sl1_Inputs_Dx12::IndexForFrameId(uint32_t frameIndex) const
{
    for (int i = 0; i < BUFFER_COUNT; i++)
    {
        if (_frameIdIndex[i] == frameIndex)
            return i;
    }

    return -1;
}

bool Sl1_Inputs_Dx12::setTag(const sl1::Resource* resource, sl1::BufferType type, uint32_t id,
                             const sl1::Extent* extent)
{
    std::scoped_lock lock(_mutex);

    const auto key = TagKey(id, type);

    if (resource == nullptr || resource->native == nullptr)
    {
        LOG_TRACE("SL1 removing/nulling tag type: {}, id: {}", magic_enum::enum_name(type), id);
        _tags.erase(key);
        return false;
    }

    CachedTag tag {};
    tag.resource = *resource;
    tag.type = type;
    tag.id = id;

    if (extent != nullptr && *extent)
    {
        tag.extent = *extent;
        tag.hasExtent = true;
    }

    _tags[key] = tag;

    LOG_TRACE("SL1 cached tag type: {}, id: {}, native: {:X}, state: {:X}, hasExtent: {}", magic_enum::enum_name(type),
              id, reinterpret_cast<size_t>(resource->native), resource->state, tag.hasExtent);

    return true;
}

// Everything up to depthInverted is the same in both versions
static_assert(offsetof(sl1::Constants, depthInverted) ==
              offsetof(sl::Constants, depthInverted) - offsetof(sl::Constants, cameraViewToClip));

static sl::Constants ToSl2(const sl1::Constants& constants)
{
    auto convert = [](sl1::Boolean value) { return static_cast<sl::Boolean>(value); };

    sl::Constants result {};
    memcpy(&result.cameraViewToClip, &constants, offsetof(sl1::Constants, depthInverted));
    result.depthInverted = convert(constants.depthInverted);
    result.cameraMotionIncluded = convert(constants.cameraMotionIncluded);
    result.motionVectors3D = convert(constants.motionVectors3D);
    result.reset = convert(constants.reset);
    result.orthographicProjection = convert(constants.orthographicProjection);
    result.motionVectorsDilated = convert(constants.motionVectorsDilated);
    result.motionVectorsJittered = convert(constants.motionVectorsJittered);

    return result;
}

bool Sl1_Inputs_Dx12::setConstants(const sl1::Constants& constants, uint32_t frameIndex, uint32_t id)
{
    {
        std::scoped_lock lock(_mutex);
        lastConstants = constants;
        hasLastConstants = true;
    }

    return applyConstants(constants, frameIndex, id);
}

bool Sl1_Inputs_Dx12::applyConstants(const sl1::Constants& values, uint32_t frameIndex, uint32_t id)
{
    auto fgOutput = State::Instance().currentFG;

    if (fgOutput == nullptr)
        return false;

    auto data = values;
    auto config = Config::Instance();

    // Known before the flags are set, the FG outputs take an infinite far plane as one of those
    // The projection is what the game renders with, the separate values don't have to match it: Unreal's near and
    // far are settings of its Streamline plugin (0.01 and 75000), and its FOV can be the horizontal one
    CameraFrustum frustum { data.cameraNear, data.cameraFar, data.cameraFOV };
    const bool fromProjection =
        !IsTrue(data.orthographicProjection) && CameraProjection::GetFrustum(&data.cameraViewToClip, frustum);

    // A CameraFar value of zero indicates an infinite far plane
    if (frustum.nearPlane != 0.0f && frustum.farPlane == 0.0f)
        frustum.farPlane = std::numeric_limits<float>::infinity();

    if (!fromProjection)
        CameraProjection::FixSeparateValues(frustum);

    LOG_TRACE("SL1 Camera near: {}, far: {}, vertical FOV: {}, from the projection: {}, game sent: {}, {}, {}, "
              "frameIndex: {}, id: {}",
              frustum.nearPlane, frustum.farPlane, frustum.verticalFov, fromProjection, data.cameraNear, data.cameraFar,
              data.cameraFOV, frameIndex, id);

    FG_Constants fgConstants {};
    fgConstants.displayWidth = 0;
    fgConstants.displayHeight = 0;
    fgConstants.flags.reset();

    if (IsTrue(data.depthInverted))
        fgConstants.flags |= FG_Flags::InvertedDepth;

    if (IsTrue(data.motionVectorsJittered))
        fgConstants.flags |= FG_Flags::JitteredMVs;

    if (IsTrue(data.motionVectorsDilated))
        fgConstants.flags |= FG_Flags::DisplayResolutionMVs;

    if (config->FGAsync.value_or_default())
        fgConstants.flags |= FG_Flags::Async;

    if (frustum.IsInfinite())
        fgConstants.flags |= FG_Flags::InfiniteDepth;

    if (config->FGXeFGDepthInverted.value_or_default() != IsTrue(data.depthInverted) ||
        config->FGXeFGJitteredMV.value_or_default() != IsTrue(data.motionVectorsJittered) ||
        config->FGXeFGHighResMV.value_or_default() != IsTrue(data.motionVectorsDilated))
    {
        config->FGXeFGDepthInverted = IsTrue(data.depthInverted);
        config->FGXeFGJitteredMV = IsTrue(data.motionVectorsJittered);
        config->FGXeFGHighResMV = IsTrue(data.motionVectorsDilated);
        LOG_DEBUG("SL1 XeFG DepthInverted: {}", config->FGXeFGDepthInverted.value_or_default());
        LOG_DEBUG("SL1 XeFG JitteredMV: {}", config->FGXeFGJitteredMV.value_or_default());
        LOG_DEBUG("SL1 XeFG HighResMV: {}", config->FGXeFGHighResMV.value_or_default());
        config->SaveXeFG();
    }

    fgOutput->EvaluateState(State::Instance().currentD3D12Device, fgConstants);

    if (!config->IsFGEnabled())
    {
        LOG_TRACE("SL1 FG not enabled");
        return true;
    }

    if (fgOutput->IsActive() && IsTrue(lastConstants.notRenderingGameFrames))
    {
        fgOutput->Disable();
        fgOutput->UpdateTarget();
        return true;
    }
    else if (!fgOutput->IsActive() && !fgOutput->IsPaused() && !IsTrue(lastConstants.notRenderingGameFrames))
    {
        fgOutput->Activate();
    }
    else if (!fgOutput->IsActive() || fgOutput->IsPaused())
    {
        LOG_TRACE("SL1 FG not active or paused (A:{}, P:{})", fgOutput->IsActive(), fgOutput->IsPaused());
        return true;
    }

    fgOutput->SetGameConstants(ToSl2(data));

    // Due to a bug in FSR's setupDeviceDepthToViewSpaceDepthParams function, CameraFar must always be greater than
    // CameraNear, even when it isn't used
    const float cameraFar = frustum.IsInfinite() ? frustum.nearPlane + 1.0f : frustum.farPlane;

    fgOutput->SetCameraValues(frustum.nearPlane, cameraFar, frustum.verticalFov, data.cameraAspectRatio, 0.0f);
    fgOutput->SetJitter(data.jitterOffset.x, data.jitterOffset.y);

    const bool multiplyByResolution = true;
    if (multiplyByResolution)
        fgOutput->SetMVScale(data.mvecScale.x * mvsWidth, data.mvecScale.y * mvsHeight);
    else
        fgOutput->SetMVScale(data.mvecScale.x, data.mvecScale.y);

    fgOutput->SetCameraData(reinterpret_cast<float*>(&data.cameraPos), reinterpret_cast<float*>(&data.cameraUp),
                            reinterpret_cast<float*>(&data.cameraRight), reinterpret_cast<float*>(&data.cameraFwd));

    fgOutput->SetReset(IsTrue(data.reset));
    fgOutput->SetFrameTimeDelta(static_cast<float>(State::Instance().lastFGFrameTime));

    return true;
}

bool Sl1_Inputs_Dx12::reportCachedResource(const CachedTag& tag, ID3D12GraphicsCommandList* cmdBuffer,
                                           uint32_t frameIndex)
{
    auto& state = State::Instance();
    state.dlssgLastFrame = state.fgLastFrame;

    auto fgOutput = reinterpret_cast<IFGFeature_Dx12*>(state.currentFG);

    if (fgOutput == nullptr || !Config::Instance()->IsFGEnabled())
        return false;

    if (tag.resource.native == nullptr)
        return false;

    if (tag.resource.type != sl1::eResourceTypeTex2d)
    {
        LOG_TRACE("SL1 ignoring non-texture tag type: {}, id: {}", magic_enum::enum_name(tag.type), tag.id);
        return false;
    }

    auto d3dRes = static_cast<ID3D12Resource*>(tag.resource.native);
    auto desc = d3dRes->GetDesc();

    Dx12Resource res {};
    res.resource = d3dRes;
    res.cmdList = cmdBuffer;
    res.left = tag.hasExtent ? tag.extent.left : 0;
    res.top = tag.hasExtent ? tag.extent.top : 0;
    res.width = tag.hasExtent ? tag.extent.width : desc.Width;
    res.height = tag.hasExtent ? tag.extent.height : desc.Height;
    res.state = static_cast<D3D12_RESOURCE_STATES>(tag.resource.state);
    res.validity = FG_ResourceValidity::UntilPresent;

    if (frameIndex > 0)
    {
        int index = IndexForFrameId(frameIndex);

        if (index >= 0)
        {
            res.frameIndex = index;
        }
        else
        {
            LOG_WARN("SL1 frame ID {} not found in tracking, using current index {}", frameIndex, _currentIndex);
            res.frameIndex = _currentIndex;
        }
    }
    else
    {
        res.frameIndex = -1;
    }

    bool handled = true;

    if (tag.type == sl1::eBufferTypeDepth)
    {
        if (res.frameIndex < 0)
        {
            res.frameIndex = fgOutput->GetIndexWillBeDispatched();

            if (fgOutput->HasResource(FG_ResourceType::Depth, res.frameIndex))
                res.frameIndex = fgOutput->GetIndex();
        }

        if (Config::Instance()->FGDepthValidNow.value_or_default())
            res.validity = FG_ResourceValidity::ValidNow;

        res.type = FG_ResourceType::Depth;
        fgOutput->SetResource(&res);
    }
    else if (tag.type == sl1::eBufferTypeMVec)
    {
        if (res.frameIndex < 0)
        {
            res.frameIndex = fgOutput->GetIndexWillBeDispatched();

            if (fgOutput->HasResource(FG_ResourceType::Velocity, res.frameIndex))
                res.frameIndex = fgOutput->GetIndex();
        }

        if (Config::Instance()->FGVelocityValidNow.value_or_default())
            res.validity = FG_ResourceValidity::ValidNow;

        res.type = FG_ResourceType::Velocity;
        mvsWidth = res.width;
        mvsHeight = res.height;
        fgOutput->SetResource(&res);
    }
    else if (tag.type == sl1::eBufferTypeHUDLessColor)
    {
        if (res.frameIndex < 0)
        {
            res.frameIndex = fgOutput->GetIndexWillBeDispatched();

            if (fgOutput->HasResource(FG_ResourceType::HudlessColor, res.frameIndex))
                res.frameIndex = fgOutput->GetIndex();
        }

        if (Config::Instance()->FGHudlessValidNow.value_or_default())
            res.validity = FG_ResourceValidity::ValidNow;

        res.type = FG_ResourceType::HudlessColor;
        fgOutput->SetInterpolationRect(res.width, res.height, res.frameIndex);

        // A texture like the backbuffer has the image at the same place, otherwise it's not known
        const auto& backbuffer = state.currentSwapchainDesc.BufferDesc;

        if (desc.Width == backbuffer.Width && desc.Height == backbuffer.Height)
            fgOutput->SetInterpolationPos(res.left, res.top, res.frameIndex);
        else
            fgOutput->ClearInterpolationPos(res.frameIndex);

        fgOutput->SetResource(&res);
    }
    else
    {
        handled = false;
    }

    if (handled)
    {
        LOG_DEBUG("SL1 reported resource type: {}, frameIndex: {}, id: {}, fgIndex: {}, validity: {}",
                  magic_enum::enum_name(tag.type), frameIndex, tag.id, res.frameIndex,
                  magic_enum::enum_name(res.validity));
    }

    return handled;
}

bool Sl1_Inputs_Dx12::evaluateFeature(sl1::CommandBuffer* cmdBuffer, sl1::Feature feature, uint32_t frameIndex,
                                      uint32_t id)
{
    auto fgOutput = reinterpret_cast<IFGFeature_Dx12*>(State::Instance().currentFG);

    if (fgOutput == nullptr)
        return false;

    CheckForFrame(fgOutput, frameIndex);

    auto dxCmd = reinterpret_cast<ID3D12GraphicsCommandList*>(cmdBuffer);

    sl1::Constants constants {};

    bool handled = false;
    bool applyLastConstants = false;

    if (feature == sl1::Feature::eFeatureReflex)
    {
        // Do not use this as an id for resources
        auto reflexMarker = (sl1::ReflexMarker) id;

        std::scoped_lock lock(_mutex);

        for (const auto& tag : _tags)
            handled |= reportCachedResource(tag.second, dxCmd, frameIndex);

        if (hasLastConstants)
        {
            constants = lastConstants;
            applyLastConstants = true;
        }

        LOG_TRACE("SL1 evaluateFeature feature: {}, frameIndex: {}, id: {}, cmd: {:X}, cachedTags {}",
                  magic_enum::enum_name(feature), frameIndex, id, reinterpret_cast<size_t>(cmdBuffer), _tags.size());
    }

    // Re-apply constants after resources, because MV scale depends on the tagged MV resource resolution.
    if (applyLastConstants)
        applyConstants(constants, frameIndex, id);

    return handled;
}

bool Sl1_Inputs_Dx12::evaluateState()
{
    auto fgOutput = State::Instance().currentFG;

    if (fgOutput == nullptr)
        return false;

    LOG_FUNC();

    static UINT64 lastFrameCount = 0;
    static UINT64 repeatsInRow = 0;
    if (lastFrameCount == fgOutput->FrameCount())
    {
        repeatsInRow++;
    }
    else
    {
        lastFrameCount = fgOutput->FrameCount();
        repeatsInRow = 0;
    }

    if (repeatsInRow > 10 && fgOutput->IsActive())
    {
        LOG_WARN("SL1 many frame count repeats in a row, stopping FG");
        State::Instance().fgChanged = true;
        repeatsInRow = 0;
        return false;
    }

    return true;
}

void Sl1_Inputs_Dx12::markPresent(uint64_t frameIndex)
{
    std::scoped_lock lock(_frameBoundaryMutex);
    LOG_TRACE("SL1 frameIndex: {}", frameIndex);
    _isFrameFinished = true;
    _lastPresentFrameId = static_cast<uint32_t>(frameIndex);

    if (State::Instance().currentFG != nullptr)
        State::Instance().currentFG->SetFrameCount(frameIndex);
}
