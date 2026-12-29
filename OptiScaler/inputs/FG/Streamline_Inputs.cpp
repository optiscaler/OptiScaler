#include "pch.h"
#include "Streamline_Inputs.h"
#include <Config.h>
#include <framegen/CameraProjection.h>
#include <hooks/Streamline_Hooks.h>
#include <resource_tracking/ResTrack_dx12.h>
#include <magic_enum.hpp>

// Both outputs stay around when the game switches between DX12 and Vulkan
static IFGFeature* CurrentOutput()
{
    auto& state = State::Instance();
    const auto renderApi = StreamlineHooks::RenderApi();

    if (renderApi == sl::RenderAPI::eVulkan)
        return state.currentVkFG;

    // Also the default of games that don't set it
    if (renderApi != sl::RenderAPI::eCount && state.currentFG != nullptr)
        return state.currentFG;

    return state.CurrentFG();
}

static VkExtent2D BackbufferSize(const IFGFeature* fg)
{
    auto& state = State::Instance();

    if (fg == state.currentVkFG)
        return state.currentVkFG->SwapchainExtent();

    return { state.currentSwapchainDesc.BufferDesc.Width, state.currentSwapchainDesc.BufferDesc.Height };
}

// The whole backbuffer until something tells where the image is, not what a frame before had
static void ResetInterpolationArea(IFGFeature* fg, int frameIndex)
{
    const auto size = BackbufferSize(fg);
    fg->SetInterpolationRect(size.width, size.height, frameIndex);
    fg->SetInterpolationPos(0, 0, frameIndex);
}

void Sl_Inputs::CheckForFrame(IFGFeature* fg, uint32_t frameId)
{
    std::scoped_lock lock(_frameBoundaryMutex);

    const bool presentMarked = _isFrameFinished && _lastPresentFrameId == _currentFrameId;
    const bool fgDispatched =
        fg->IsActive() && !fg->IsPaused() && fg->IsDispatched() && fg->FrameCount() == _currentFrameId;

    if ((presentMarked || fgDispatched) && frameId == 0 && _currentFrameId != 0)
    {
        LOG_DEBUG("1> CheckForFrame: frameId={}, currentFrameId={}, lastPresentFrameId={}, isFrameFinished={}", frameId,
                  _currentFrameId, _lastPresentFrameId, _isFrameFinished);

        _isFrameFinished = false;

        fg->StartNewFrame();
        _currentIndex = fg->GetIndex();
        ResetInterpolationArea(fg, _currentIndex);
        _currentFrameId++;
        _frameIdIndex[_currentIndex] = _currentFrameId;
    }
    else if (frameId != 0 && frameId > _currentFrameId)
    {
        LOG_DEBUG("2> CheckForFrame: frameId={}, currentFrameId={}, lastPresentFrameId={}, isFrameFinished={}", frameId,
                  _currentFrameId, _lastPresentFrameId, _isFrameFinished);

        _isFrameFinished = false;
        //_lastPresentFrameId = frameId - 1;

        fg->StartNewFrame();
        _currentIndex = fg->GetIndex();
        ResetInterpolationArea(fg, _currentIndex);
        _currentFrameId = frameId;
        _frameIdIndex[_currentIndex] = _currentFrameId;
    }
}

int Sl_Inputs::IndexForFrameId(uint32_t frameId) const
{
    for (int i = 0; i < BUFFER_COUNT; i++)
    {
        if (_frameIdIndex[i] == frameId)
            return i;
    }

    return -1;
}

bool Sl_Inputs::setConstants(const sl::Constants& values, uint32_t frameId)
{
    auto& state = State::Instance();
    auto fgOutput = CurrentOutput();

    if (fgOutput == nullptr)
        return false;

    CheckForFrame(fgOutput, frameId);

    auto data = sl::Constants {};
    bool dataFound = false;

    if (values.structVersion == data.structVersion)
    {
        data = values;

        dataFound = true;
    }
    else if ((data.structVersion == sl::kStructVersion2 && values.structVersion == sl::kStructVersion1) ||
             values.structVersion == 0)
    // Spider-Man Remastered does this funny thing of sending an invalid struct version
    {
        auto* pNext = data.next;
        memcpy(&data, &values, sizeof(values) - sizeof(sl::Constants::minRelativeLinearDepthObjectSeparation));
        data.structVersion = sl::kStructVersion2;
        data.next = pNext;

        dataFound = true;
    }

    if (dataFound)
    {
        auto config = Config::Instance();

        // Known before the flags are set, the FG outputs take an infinite far plane as one of those
        // The projection is what the game renders with, the separate values don't have to match it: Unreal's near and
        // far are settings of its Streamline plugin (0.01 and 75000), and its FOV can be the horizontal one
        CameraFrustum frustum { data.cameraNear, data.cameraFar, data.cameraFOV };
        const bool fromProjection = data.orthographicProjection != sl::Boolean::eTrue &&
                                    CameraProjection::GetFrustum(&data.cameraViewToClip, frustum);

        // A CameraFar value of zero indicates an infinite far plane
        if (frustum.nearPlane != 0.0f && frustum.farPlane == 0.0f)
            frustum.farPlane = std::numeric_limits<float>::infinity();

        if (!fromProjection)
            CameraProjection::FixSeparateValues(frustum);

        LOG_TRACE("Camera near: {}, far: {}, vertical FOV: {}, from the projection: {}, game sent: {}, {}, {}",
                  frustum.nearPlane, frustum.farPlane, frustum.verticalFov, fromProjection, data.cameraNear,
                  data.cameraFar, data.cameraFOV);

        // FG Evaluate part
        FG_Constants fgConstants {};

        // TODO
        fgConstants.displayWidth = 0;
        fgConstants.displayHeight = 0;

        fgConstants.flags.reset();

        // if ()
        //     fgConstants.flags |= FG_Flags::Hdr;

        if (data.depthInverted)
            fgConstants.flags |= FG_Flags::InvertedDepth;

        if (data.motionVectorsJittered)
            fgConstants.flags |= FG_Flags::JitteredMVs;

        if (data.motionVectorsDilated)
            fgConstants.flags |= FG_Flags::DisplayResolutionMVs;

        if (config->FGAsync.value_or_default())
            fgConstants.flags |= FG_Flags::Async;

        if (frustum.IsInfinite())
            fgConstants.flags |= FG_Flags::InfiniteDepth;

        if (config->FGXeFGDepthInverted.value_or_default() != (data.depthInverted == sl::Boolean::eTrue) ||
            config->FGXeFGJitteredMV.value_or_default() != (data.motionVectorsJittered == sl::Boolean::eTrue) ||
            config->FGXeFGHighResMV.value_or_default() != (data.motionVectorsDilated == sl::Boolean::eTrue))
        {
            config->FGXeFGDepthInverted = (data.depthInverted == sl::Boolean::eTrue);
            config->FGXeFGJitteredMV = (data.motionVectorsJittered == sl::Boolean::eTrue);
            config->FGXeFGHighResMV = (data.motionVectorsDilated == sl::Boolean::eTrue);
            LOG_DEBUG("XeFG DepthInverted: {}", config->FGXeFGDepthInverted.value_or_default());
            LOG_DEBUG("XeFG JitteredMV: {}", config->FGXeFGJitteredMV.value_or_default());
            LOG_DEBUG("XeFG HighResMV: {}", config->FGXeFGHighResMV.value_or_default());
            config->SaveXeFG();
        }

        if (fgOutput == state.currentVkFG)
            state.currentVkFG->EvaluateState(fgConstants);
        else
            state.currentFG->EvaluateState(state.currentD3D12Device, fgConstants);

        if (!config->IsFGEnabled())
        {
            LOG_TRACE("FG not enabled");
            return true;
        }
        else if (state.activeFgInput == FGInput::DLSSG && _gameFGOff && _inputsUntagged)
        {
            // Some games keep tagging with DLSSG off, only stop when the inputs are untagged too
            if (fgOutput->IsActive())
            {
                fgOutput->Disable();
                fgOutput->ResetCounters();
            }

            LOG_TRACE("Game's DLSSG is off");
            return true;
        }
        else
        {
            if (!fgOutput->IsActive() && !fgOutput->IsPaused())
            {
                fgOutput->Activate();
            }
            else if (!fgOutput->IsActive() || fgOutput->IsPaused())
            {
                LOG_TRACE("FG not active or paused (A:{}, P:{})", fgOutput->IsActive(), fgOutput->IsPaused());
                return true;
            }
        }

        // Frame data part
        fgOutput->SetGameConstants(data);

        // Due to a bug in FSR's setupDeviceDepthToViewSpaceDepthParams function, CameraFar must always be greater than
        // CameraNear, even when it isn't used
        const float cameraFar = frustum.IsInfinite() ? frustum.nearPlane + 1.0f : frustum.farPlane;

        fgOutput->SetCameraValues(frustum.nearPlane, cameraFar, frustum.verticalFov, data.cameraAspectRatio, 0.0f);

        fgOutput->SetJitter(data.jitterOffset.x, data.jitterOffset.y);

        // Streamline is not 100% clear on if we should multiply by resolution or not.
        // But UE games and Dead Rising expect that multiplication to be done, even if the scale is 1.0.
        // bool multiplyByResolution = dataCopy.mvecScale.x != 1.f || dataCopy.mvecScale.y != 1.f;
        bool multiplyByResolution = true;
        if (multiplyByResolution)
            fgOutput->SetMVScale(data.mvecScale.x * mvsWidth, data.mvecScale.y * mvsHeight);
        else
            fgOutput->SetMVScale(data.mvecScale.x, data.mvecScale.y);

        float cameraPos[3] = { data.cameraPos.x, data.cameraPos.y, data.cameraPos.z };

        // UE 5.4+ sends only the float rounding remainder of its double camera position, which doesn't follow the
        // world. Its prevClipToClip has the real movement, so the position is rebuilt by adding that up. Only the
        // differences mean anything, the origin is wherever the first frame was.
        // UE's projection is (a 0 0 0) (0 b 0 0) (jx jy 0 1) (0 0 near 0): the previous camera origin in clip space
        // is near * row 2 of prevClipToClip, taken back to the current view without the jitter
        const auto& proj = data.cameraViewToClip;
        const auto& prevRow = data.prevClipToClip[2];

        const bool unrealProjection = !data.orthographicProjection && proj[2].z == 0.0f && proj[2].w == 1.0f &&
                                      proj[3].z > 0.0f && proj[3].w == 0.0f && proj[0].x != 0.0f && proj[1].y != 0.0f;

        if (unrealProjection)
        {
            const double nearPlane = proj[3].z;
            const double scale = prevRow.z != 0.0f ? nearPlane / prevRow.z : 0.0;

            // Previous camera origin in the current view space
            const double prevInView[3] = { scale * prevRow.x / proj[0].x, scale * prevRow.y / proj[1].y,
                                           scale * prevRow.w };

            const bool usable = scale != 0.0 && std::isfinite(prevInView[0]) && std::isfinite(prevInView[1]) &&
                                std::isfinite(prevInView[2]);

            // A camera cut has no movement to speak of, the position stays where it was
            if (usable && data.reset != sl::Boolean::eTrue)
            {
                const float* right = reinterpret_cast<const float*>(&data.cameraRight);
                const float* up = reinterpret_cast<const float*>(&data.cameraUp);
                const float* forward = reinterpret_cast<const float*>(&data.cameraFwd);

                for (int i = 0; i < 3; i++)
                    _cameraOrigin[i] -= prevInView[0] * right[i] + prevInView[1] * up[i] + prevInView[2] * forward[i];
            }

            for (int i = 0; i < 3; i++)
                cameraPos[i] = static_cast<float>(_cameraOrigin[i]);

            LOG_TRACE("Camera position from prevClipToClip: {:.3f} {:.3f} {:.3f}, game sent: {:.3f} {:.3f} {:.3f}",
                      cameraPos[0], cameraPos[1], cameraPos[2], data.cameraPos.x, data.cameraPos.y, data.cameraPos.z);
        }

        fgOutput->SetCameraData(cameraPos, reinterpret_cast<float*>(&data.cameraUp),
                                reinterpret_cast<float*>(&data.cameraRight), reinterpret_cast<float*>(&data.cameraFwd));

        fgOutput->SetReset(data.reset == sl::Boolean::eTrue);

        fgOutput->SetFrameTimeDelta(static_cast<float>(State::Instance().lastFGFrameTime));
    }
    else
    {
        LOG_ERROR("Wrong constant struct version");
    }

    return dataFound;
}

bool Sl_Inputs::evaluateState()
{
    auto fgOutput = CurrentOutput();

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
        LOG_WARN("Many frame count repeats in a row, stopping FG");
        State::Instance().fgChanged = true;
        repeatsInRow = 0;
        return false;
    }

    return true;
}

static std::optional<FG_ResourceType> GetResourceType(sl::BufferType type)
{
    if (type == sl::kBufferTypeDepth || type == sl::kBufferTypeHiResDepth || type == sl::kBufferTypeLinearDepth)
        return FG_ResourceType::Depth;

    if (type == sl::kBufferTypeMotionVectors)
        return FG_ResourceType::Velocity;

    if (type == sl::kBufferTypeHUDLessColor)
        return FG_ResourceType::HudlessColor;

    if (type == sl::kBufferTypeUIColorAndAlpha)
        return FG_ResourceType::UIColor;

    // The other outputs would copy it for nothing
    if (type == sl::kBufferTypeBidirectionalDistortionField)
    {
        const auto output = State::Instance().activeFgOutput;

        if (output == FGOutput::FSRFG || output == FGOutput::DLSSG || output == FGOutput::XeFG)
            return FG_ResourceType::Distortion;
    }

    return std::nullopt;
}

// Low precision fields come with a formula to convert them
static FG_DistortionFormat GetDistortionFormat(const sl::ResourceTag& tag)
{
    for (auto next = tag.next; next != nullptr; next = next->next)
    {
        if (next->structType != sl::PrecisionInfo::s_structType)
            continue;

        auto info = (const sl::PrecisionInfo*) next;

        if (info->conversionFormula == sl::PrecisionInfo::eLinearTransform)
            return { info->scale, info->bias };

        break;
    }

    return {};
}

void Sl_Inputs::reportTagState(const sl::ResourceTag& tag)
{
    auto type = GetResourceType(tag.type);

    if (type == FG_ResourceType::Depth || type == FG_ResourceType::Velocity)
        _inputsUntagged = tag.resource == nullptr || tag.resource->native == nullptr;

    // Only the extent is of use, games can leave the resource empty
    if (tag.type == sl::kBufferTypeBackbuffer)
    {
        std::scoped_lock lock(_backbufferMutex);
        _backbufferExtent = tag.extent;
    }
}

// False when the game doesn't tag a usable part
bool Sl_Inputs::SetBackbufferArea(IFGFeature* fg, int frameIndex)
{
    const auto size = BackbufferSize(fg);
    sl::Extent area {};

    {
        std::scoped_lock lock(_backbufferMutex);
        area = _backbufferExtent;
    }

    if (!area || (uint64_t) area.left + area.width > size.width || (uint64_t) area.top + area.height > size.height)
        return false;

    fg->SetInterpolationRect(area.width, area.height, frameIndex);
    fg->SetInterpolationPos(area.left, area.top, frameIndex);

    return true;
}

// Where the image is in the backbuffer, the bars of a letterboxed one aren't interpolated
void Sl_Inputs::SetInterpolationArea(IFGFeature* fg, const sl::ResourceTag& tag, uint64_t textureWidth,
                                     uint32_t textureHeight, int frameIndex)
{
    if (SetBackbufferArea(fg, frameIndex))
        return;

    fg->SetInterpolationRect(tag.extent ? tag.extent.width : textureWidth,
                             tag.extent ? tag.extent.height : textureHeight, frameIndex);

    // A texture like the backbuffer has the image at the same place, otherwise it's not known
    if (const auto size = BackbufferSize(fg); textureWidth == size.width && textureHeight == size.height)
        fg->SetInterpolationPos(tag.extent.left, tag.extent.top, frameIndex);
    else
        fg->ClearInterpolationPos(frameIndex);
}

bool Sl_Inputs::reportResource(const sl::ResourceTag& tag, void* cmdBuffer, uint32_t frameId)
{
    auto& state = State::Instance();
    state.dlssgLastFrame = state.fgLastFrame;

    auto fgOutput = CurrentOutput();
    auto config = Config::Instance();

    // It's possible for only some resources to be marked ready if FGEnabled is enabled during resource tagging
    if (fgOutput == nullptr || !config->IsFGEnabled())
        return false;

    static const bool ignoreValidUntilEvaluateForFG =
        State::Instance().gameQuirks[GameQuirk::IgnoreValidUntilEvaluateForFG];

    // eValidUntilEvaluate is usually used for upscaling, not FG
    // we could track multiple versions of the same resource for the same frame id
    // to be able to compare validity but that seems pointless
    if (tag.lifecycle == sl::eValidUntilEvaluate && ignoreValidUntilEvaluateForFG)
        return false;

    LOG_DEBUG("Reporting SL resource type: {} lifecycle: {} frameId: {}", tag.type,
              magic_enum::enum_name(tag.lifecycle), frameId);

    CheckForFrame(fgOutput, frameId);

    if (tag.resource == nullptr || tag.resource->native == nullptr)
    {
        LOG_TRACE("tag.resource->native is null");
        return false;
    }

    if (!cmdBuffer && tag.lifecycle == sl::eOnlyValidNow)
        LOG_TRACE("cmdBuffer is null");

    auto type = GetResourceType(tag.type);

    if (!type.has_value())
        return false;

    auto validity =
        (tag.lifecycle == sl::eValidUntilPresent) ? FG_ResourceValidity::UntilPresent : FG_ResourceValidity::ValidNow;

    // If eValidUntilEvaluate is provided without cmdList when there's not much we can do
    if (!cmdBuffer && validity != FG_ResourceValidity::UntilPresent)
    {
        LOG_WARN("YOLOing resource validity due to missing cmdList");
        validity = FG_ResourceValidity::UntilPresent;
    }

    if ((type == FG_ResourceType::Depth && config->FGDepthValidNow.value_or_default()) ||
        (type == FG_ResourceType::Velocity && config->FGVelocityValidNow.value_or_default()) ||
        (type == FG_ResourceType::HudlessColor && config->FGHudlessValidNow.value_or_default()))
    {
        validity = FG_ResourceValidity::ValidNow;
    }

    int frameIndex = -1;

    if (frameId > 0)
    {
        frameIndex = IndexForFrameId(frameId);

        if (frameIndex < 0)
        {
            LOG_WARN("Frame ID {} not found in tracking, using current index {}", frameId, _currentIndex);
            frameIndex = _currentIndex;
        }
    }
    else
    {
        frameIndex = fgOutput->GetIndexWillBeDispatched();

        if (fgOutput->HasResource(type.value(), frameIndex))
            frameIndex = fgOutput->GetIndex();
    }

    // Vulkan resources come with their size
    const bool isVulkan = fgOutput == state.currentVkFG;
    auto d3dRes = (ID3D12Resource*) tag.resource->native;
    D3D12_RESOURCE_DESC desc {};

    if (!isVulkan)
        desc = d3dRes->GetDesc();

    const uint64_t textureWidth = isVulkan ? tag.resource->width : desc.Width;
    const uint32_t textureHeight = isVulkan ? tag.resource->height : desc.Height;
    const uint64_t width = tag.extent ? tag.extent.width : textureWidth;
    const uint32_t height = tag.extent ? tag.extent.height : textureHeight;
    const uint32_t left = tag.extent ? tag.extent.left : 0;
    const uint32_t top = tag.extent ? tag.extent.top : 0;

    if (type == FG_ResourceType::Velocity)
    {
        // Track locally for dispatch logic
        mvsWidth = width;
        mvsHeight = height;
    }
    else if (type == FG_ResourceType::Depth)
    {
        // For games that tag no hudless or UI
        SetBackbufferArea(fgOutput, frameIndex);
    }
    else if (type == FG_ResourceType::HudlessColor)
    {
        SetInterpolationArea(fgOutput, tag, textureWidth, textureHeight, frameIndex);
    }
    else if (type == FG_ResourceType::UIColor)
    {
        // Fallback size logic
        if (!fgOutput->IsUsingHudless(frameIndex))
            SetInterpolationArea(fgOutput, tag, textureWidth, textureHeight, frameIndex);
    }

    if (isVulkan)
    {
        VkFGResource res {};
        res.type = type.value();
        res.image = (VkImage) tag.resource->native;
        res.view = (VkImageView) tag.resource->view;
        res.format = (VkFormat) tag.resource->nativeFormat;
        res.layout = (VkImageLayout) tag.resource->state;
        res.imageWidth = tag.resource->width;
        res.imageHeight = tag.resource->height;
        res.left = left;
        res.top = top;
        res.width = (uint32_t) width;
        res.height = height;
        res.cmdBuffer = (VkCommandBuffer) cmdBuffer;
        res.validity = validity;
        res.frameIndex = frameIndex;

        if (type == FG_ResourceType::Distortion)
            res.distortion = GetDistortionFormat(tag);

        state.currentVkFG->SetResource(&res);
    }
    else
    {
        Dx12Resource res {};
        res.type = type.value();
        res.resource = d3dRes;
        res.cmdList = (ID3D12GraphicsCommandList*) cmdBuffer; // Critical for eOnlyValidNow
        res.left = left;
        res.top = top;
        res.width = width;
        res.height = height;
        res.state = (D3D12_RESOURCE_STATES) tag.resource->state;
        res.validity = validity;
        res.frameIndex = frameIndex;

        if (type == FG_ResourceType::Distortion)
            res.distortion = GetDistortionFormat(tag);

        state.currentFG->SetResource(&res);
    }

    return true;
}

void Sl_Inputs::markPresent(uint64_t frameId)
{
    std::scoped_lock lock(_frameBoundaryMutex);
    LOG_TRACE("frameId: {}", frameId);
    _isFrameFinished = true;
    _lastPresentFrameId = static_cast<uint32_t>(frameId);

    if (auto fg = CurrentOutput(); fg != nullptr)
        fg->SetFrameCount(frameId);
}
