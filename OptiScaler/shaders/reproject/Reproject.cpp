#include "pch.h"
#include <Config.h>

#include "Reproject.h"
#include "CameraLatch.h"

#include <magic_enum.hpp>
#include <numbers>

using namespace DirectX;

Reproject::Learned& Reproject::LearnedState()
{
    static Learned* learned = new Learned();
    return *learned;
}

Reproject::Reproject()
{
    auto& learned = LearnedState();
    std::lock_guard<std::mutex> lock(learned.mutex);

    if (learned.valid)
    {
        std::copy(std::begin(learned.calibration), std::end(learned.calibration), std::begin(_calibration));
        _inputLag = learned.inputLag;
    }
}

Reproject::~Reproject()
{
    auto& learned = LearnedState();
    std::lock_guard<std::mutex> lock(learned.mutex);

    // Only what has been learned from enough mouse movement
    if (_calibration[_inputLag].sampleCount >= 20)
    {
        std::copy(std::begin(_calibration), std::end(_calibration), std::begin(learned.calibration));
        learned.inputLag = _inputLag;
        learned.valid = true;
    }
}

void Reproject::WaitForNewerCamera(uint32_t renderedCameraSeq)
{
    if (!_wantsGameCamera)
        return;

    // Runs with the frame generation mutex held, an upscaler evaluate on another thread waits as long. Unreal's game
    // thread updates the next frame's camera in its tick, before its end of frame sync with the render thread, so it
    // doesn't wait for this present; the timeout bounds the wait either way. Not set: automatic, 0: no waiting
    CameraLatch::getInstance().waitForNewer(renderedCameraSeq, CameraWaitConfigMs());
}

float Reproject::CameraWaitConfigMs()
{
    const auto& configured = Config::Instance()->ReprojectionCameraWaitMs;
    return configured.has_value() ? std::max(configured.value(), 0.0f) : -1.0f;
}

void Reproject::FilloutStruct(FilloutData data, ReprojectionParams& params)
{
    // Written StatsLatency stats dispatches ago, the next one reuses the slot
    // Before the camera is used, the stats can turn it around
    if (_statsWritten[_statsSlot])
    {
        ProcessStats(_statsMapped[_statsSlot], _statsFlip[_statsSlot], _statsFrame[_statsSlot], _statsNear[_statsSlot],
                     _statsKnownScale[_statsSlot]);
        _statsWritten[_statsSlot] = false;
    }

    auto negate = [](float* axis)
    {
        for (int i = 0; i < 3; i++)
            axis[i] = -axis[i];
    };

    if (_cameraFlip.right)
    {
        negate(data.cameraRight);
        negate(data.cameraPrevRight);
    }

    if (_cameraFlip.up)
    {
        negate(data.cameraUp);
        negate(data.cameraPrevUp);
    }

    // Every movement is a difference of two positions, turning them around turns it around too
    if (_cameraFlip.move)
    {
        negate(data.cameraPosition);
        negate(data.cameraPrevPosition);
    }

    params.ScreenWidth = data.screenWidth;
    params.ScreenHeight = data.screenHeight;
    params.InvScreenWidth = 1.0f / data.screenWidth;
    params.InvScreenHeight = 1.0f / data.screenHeight;

    params.DepthWidth = data.depthWidth;
    params.DepthHeight = data.depthHeight;

    params.UiDiffThreshold = data.diffThreshold;
    params.DepthCutoff = Config::Instance()->ReprojectionDepthCutoff.value_or_default();
    params.DitherWidthPx = data.screenHeight / 16.0f; // TODO: configurable
    params.CutoffExpandPx = Config::Instance()->ReprojectionCutoffExpand.value_or_default();

    params.InvertedDepth = data.invertedDepth;
    params.ShowStaticElements = State::Instance().fgHudlessCompare;
    params.FakeFrame = data.fakeFrame ? FrameFake : FrameRendered;

    params.EdgeMode = static_cast<uint32_t>(Config::Instance()->ReprojectionFillMode.value_or_default());
    params.EdgeBlend = static_cast<uint32_t>(Config::Instance()->ReprojectionEdgeBlend.value_or_default());

    const float tanHalfFovY = std::tan(data.cameraVFov * 0.5f);
    const float pixelAngle = 2.0f * std::atan(tanHalfFovY / data.screenHeight);

    params.TanHalfFovY = tanHalfFovY;
    params.TanHalfFovX = tanHalfFovY * data.cameraAspectRatio;
    params.InvTanHalfFovY = 1.0f / tanHalfFovY;
    params.InvTanHalfFovX = 1.0f / params.TanHalfFovX;

    // Compute actual camera rotation deltas between frames
    if (!_isFirstFrame && !data.fakeFrame)
    {
        XMVECTOR prevFwd = XMVector3Normalize(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraPrevForward)));
        XMVECTOR currFwd = XMVector3Normalize(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraForward)));

        XMFLOAT3 p, c;
        XMStoreFloat3(&p, prevFwd);
        XMStoreFloat3(&c, currFwd);

        // Yaw delta (wrapped to [-pi, pi])
        float camYawDelta = std::atan2(c.y, c.x) - std::atan2(p.y, p.x);

        if (camYawDelta > std::numbers::pi_v<float>)
            camYawDelta -= 2.0f * std::numbers::pi_v<float>;

        if (camYawDelta < -std::numbers::pi_v<float>)
            camYawDelta += 2.0f * std::numbers::pi_v<float>;

        // Pitch delta
        const float camPitchDelta = std::asin(std::clamp(c.z, -1.0f, 1.0f)) - std::asin(std::clamp(p.z, -1.0f, 1.0f));

        if (data.frameId != _calibrationFrameId)
        {
            _calibrationFrameId = data.frameId;

            std::shift_right(std::begin(_simDeltas), std::end(_simDeltas), 1);
            _simDeltas[0] = data.mouseDeltaSimToSim;

            for (uint32_t lag = 0; lag < InputLags; lag++)
            {
                _calibration[lag].Update(_simDeltas[lag].x * pixelAngle, _simDeltas[lag].y * pixelAngle, camYawDelta,
                                         camPitchDelta);
            }

            // Only to a clearly better one, the neighbouring lags fit about as well during steady movement
            uint32_t bestLag = _inputLag;

            for (uint32_t lag = 0; lag < InputLags; lag++)
            {
                if (_calibration[lag].Fit() > _calibration[bestLag].Fit() + 0.1f)
                    bestLag = lag;
            }

            if (bestLag != _inputLag)
            {
                LOG_INFO("Camera input lag: {} simulations, fit: {:.2f}", bestLag, _calibration[bestLag].Fit());
                _inputLag = bestLag;
            }
        }
    }
    else
    {
        _isFirstFrame = false;
    }

    // Compute camera basis
    XMVECTOR camRight = XMVector3Normalize(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraRight)));
    XMVECTOR camUp = XMVector3Normalize(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraUp)));
    XMVECTOR camForward = XMVector3Normalize(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraForward)));

    constexpr float TEST_ANGLE = 0.001f;

    // Find which matrix rotation direction corresponds to positive camera motion.
    XMVECTOR testPitchForward =
        XMVector3Normalize(XMVector3TransformNormal(camForward, XMMatrixRotationAxis(camRight, TEST_ANGLE)));

    float pitchTest = std::asin(std::clamp(XMVectorGetZ(testPitchForward), -1.0f, 1.0f)) -
                      std::asin(std::clamp(XMVectorGetZ(camForward), -1.0f, 1.0f));

    int pitchSign = (pitchTest >= 0.0f) ? 1 : -1;

    XMVECTOR testYawForward = XMVector3Normalize(
        XMVector3TransformNormal(camForward, XMMatrixRotationAxis(XMVectorSet(0, 0, 1, 0), TEST_ANGLE)));

    float yawTest = std::atan2(XMVectorGetY(testYawForward), XMVectorGetX(testYawForward)) -
                    std::atan2(XMVectorGetY(camForward), XMVectorGetX(camForward));

    if (yawTest > std::numbers::pi_v<float>)
        yawTest -= 2.0f * std::numbers::pi_v<float>;

    if (yawTest < -std::numbers::pi_v<float>)
        yawTest += 2.0f * std::numbers::pi_v<float>;

    int yawSign = (std::abs(yawTest) >= 1e-8f && yawTest >= 0.0f) ? 1 : -1;

    // The rotation itself is built by the latch pass on the GPU, see reproject_latch.hlsl
    XMStoreFloat4(&params.CameraRight, camRight);
    XMStoreFloat4(&params.CameraUp, camUp);
    XMStoreFloat4(&params.CameraForward, camForward);
    const auto& calibration = _calibration[_inputLag];
    params.Calibration = { calibration.yawFromX, calibration.yawFromY, calibration.pitchFromX, calibration.pitchFromY };

    params.PixelAngle = pixelAngle;
    params.YawSign = (float) yawSign;
    params.PitchSign = (float) pitchSign;

    // Some games swap near and far with inverted depth
    const float camNear = std::min(data.cameraNear, data.cameraFar);
    const float camFar = std::max(data.cameraNear, data.cameraFar);
    const bool parallaxValid = std::isfinite(camNear) && camNear > 0.0f;

    params.CameraNear = parallaxValid ? camNear : 0.0f;
    params.CameraFar = (parallaxValid && std::isfinite(camFar) && camFar < 1e30f) ? camFar : 0.0f;

    FilloutStats(data, params);
    FilloutWarp(data, params, parallaxValid);

    // The camera has the input up to the simulation start _inputLag frames before the frame's own
    XMINT2 mouseDeltaSinceSim = data.mouseDeltaSinceSim;
    XMINT2 simStartMouse = data.simStartMouse;

    for (uint32_t lag = 0; lag < _inputLag; lag++)
    {
        mouseDeltaSinceSim.x += _simDeltas[lag].x;
        mouseDeltaSinceSim.y += _simDeltas[lag].y;
        simStartMouse.x -= _simDeltas[lag].x;
        simStartMouse.y -= _simDeltas[lag].y;
    }

    // Without any mouse delta the latch pass builds an identity rotation, a bypassed frame is passed through as is
    const bool mouseSource = params.LatchSource == LatchMouse && !_bypass;
    params.LateLatch = (data.lateLatch && mouseSource) ? 1 : 0;
    params.MouseDelta = mouseSource ? mouseDeltaSinceSim : XMINT2 { 0, 0 };
    params.SimStartMouse = simStartMouse;

    // Direction cache, starts over after a bypass as it would only hold the 3rd person character
    params.CacheEnabled = (Config::Instance()->ReprojectionDirectionCache.value_or_default() && !_bypass) ? 1 : 0;

    // About half of the screen pixel density at usual FOVs, not tied to the FOV so that zooming doesn't reset it
    params.CacheSize = std::clamp((static_cast<uint32_t>(data.screenHeight * 0.7f) + 15u) & ~15u, 256u, 1024u);
    params.InvCacheSize = 1.0f / params.CacheSize;
    params.CacheDecay = 1.0f / 60.0f; // TODO: configurable
    params.CacheMaxDistance = 60000.0f;

    _cacheUpdatePending = params.CacheEnabled && !data.fakeFrame && data.frameId != _cacheFrameId;

    if (!params.CacheEnabled)
        _cacheValid = false;

    if (_cacheUpdatePending)
    {
        _pendingCacheOrigin = { data.cameraPosition[0], data.cameraPosition[1], data.cameraPosition[2] };
        _pendingCacheFrameId = data.frameId;

        XMFLOAT3 move = { _pendingCacheOrigin.x - _cacheOrigin.x, _pendingCacheOrigin.y - _cacheOrigin.y,
                          _pendingCacheOrigin.z - _cacheOrigin.z };
        const float moveLength = XMVectorGetX(XMVector3Length(XMLoadFloat3(&move)));

        // Camera cut or teleport, much further than the camera usually moves in a frame
        // Only frames with movement count, so walking after standing still doesn't trigger it
        // Positions that don't follow the world say nothing about how far the camera went
        bool teleport = false;

        if (_positionsCredible)
        {
            teleport = _cacheValid && _cacheMoveAverage > 0.0f && moveLength > 500.0f * _cacheMoveAverage;

            if (teleport)
                LOG_DEBUG("Cache reset, camera moved {} with an average of {}", moveLength, _cacheMoveAverage);
            else if (moveLength > 0.0f)
                _cacheMoveAverage =
                    _cacheMoveAverage > 0.0f ? std::lerp(_cacheMoveAverage, moveLength, 0.1f) : moveLength;
        }
        else
        {
            _cacheMoveAverage = 0.0f;
        }

        // Depth gives distances in units of the near plane, which don't always match the camera position units
        // (UE reports near as 0.01 with positions in cm), dividing the delta is the same as scaling every distance
        // Without a usable depth or scale the cache still works, just without moving the old data with the camera
        const float parallaxScale = PositionScale();
        params.CameraDelta = {};

        if (parallaxValid && parallaxScale > 0.0f)
            params.CameraDelta = { move.x / parallaxScale, move.y / parallaxScale, move.z / parallaxScale, 0.0f };

        // An orbit camera moves with its rotation, C = pivot + offset in the camera's axes. The cache follows that when
        // the camera positions can't tell it
        _pendingCacheOrbitPosition = {};
        _pendingCacheOrbitOffset = params.OrbitOffset;

        if (params.CameraTranslation == TranslationOrbit)
        {
            const auto& offset = params.OrbitOffset;
            const float scale = offset.w;

            _pendingCacheOrbitPosition = {
                (offset.x * params.CameraRight.x + offset.y * params.CameraUp.x + offset.z * params.CameraForward.x) *
                    scale,
                (offset.x * params.CameraRight.y + offset.y * params.CameraUp.y + offset.z * params.CameraForward.y) *
                    scale,
                (offset.x * params.CameraRight.z + offset.y * params.CameraUp.z + offset.z * params.CameraForward.z) *
                    scale,
                1.0f
            };

            const bool sameOffset = std::memcmp(&_cacheOrbitOffset, &params.OrbitOffset, sizeof(XMFLOAT4)) == 0;

            if (_cacheValid && _cacheOrbitPosition.w > 0.0f && sameOffset)
            {
                params.CameraDelta = { _pendingCacheOrbitPosition.x - _cacheOrbitPosition.x,
                                       _pendingCacheOrbitPosition.y - _cacheOrbitPosition.y,
                                       _pendingCacheOrbitPosition.z - _cacheOrbitPosition.z, 0.0f };
            }
        }

        params.CacheReset = (data.reset || !_cacheValid || teleport) ? 1 : 0;

        LOG_TRACE("Cache update frame: {}, reset: {} (fg reset: {}), delta: {:.3f} {:.3f} {:.3f}, near: {}, far: {}",
                  data.frameId, params.CacheReset, data.reset, params.CameraDelta.x, params.CameraDelta.y,
                  params.CameraDelta.z, data.cameraNear, data.cameraFar);
    }
}

// Finite and roughly orthonormal, some inputs never give a camera and leave it all zeros
static bool CameraBasisValid(const float* right, const float* up, const float* forward)
{
    XMVECTOR axes[3] = { XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(right)),
                         XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(up)),
                         XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(forward)) };

    for (auto& axis : axes)
    {
        const float length = XMVectorGetX(XMVector3Length(axis));

        if (!std::isfinite(length) || length < 1e-3f)
            return false;

        axis = XMVectorScale(axis, 1.0f / length);
    }

    auto dot = [](XMVECTOR a, XMVECTOR b) { return std::abs(XMVectorGetX(XMVector3Dot(a, b))); };

    return dot(axes[0], axes[1]) < 0.1f && dot(axes[0], axes[2]) < 0.1f && dot(axes[1], axes[2]) < 0.1f;
}

void Reproject::FilloutWarp(const FilloutData& data, ReprojectionParams& params, bool parallaxValid)
{
    using persondetect::Person;

    const auto config = Config::Instance();
    const bool detection = config->ReprojectionThirdPersonDetection.value_or_default();
    const auto& person = _detector.Result();

    const bool cameraValid = data.renderedCameraSeq != 0 &&
                             CameraBasisValid(data.cameraRight, data.cameraUp, data.cameraForward) &&
                             std::isfinite(data.cameraPosition[0]) && std::isfinite(data.cameraPosition[1]) &&
                             std::isfinite(data.cameraPosition[2]);

    // Measured on every rendered frame, whatever the warp follows, so that it is known before the camera is needed.
    // A camera that came while the present waited for it counts, it is the newest one by now
    if (!data.fakeFrame && data.renderedCameraSeq != 0)
    {
        // Wraps around like the sequence numbers
        const bool newer = data.newerCameraSeen >= 0
                               ? data.newerCameraSeen != 0
                               : static_cast<int32_t>(data.newestCameraSeq - data.renderedCameraSeq) > 0;
        const float share = std::lerp(_newerCameraShare.load(), newer ? 1.0f : 0.0f, 0.05f);
        _newerCameraShare = share;

        const bool past = _newerCameraReliable ? share < NewerCameraOff : share >= NewerCameraOn;
        const auto now = std::chrono::steady_clock::now();

        if (past && !_newerCameraPast)
            _newerCameraPastSince = now;

        _newerCameraPast = past;

        const float lasting = _newerCameraReliable ? NewerCameraOffSeconds : NewerCameraOnSeconds;

        if (past && std::chrono::duration<float>(now - _newerCameraPastSince).count() >= lasting)
        {
            _newerCameraReliable = !_newerCameraReliable;
            _newerCameraPast = false;

            const auto wait = CameraLatch::getInstance().waitStats();
            LOG_INFO("Newer game camera {}, available for {:.0f}% of the frames; waits for it: {:.2f} ms on average, "
                     "{:.0f}% timed out{}",
                     _newerCameraReliable ? "available in time" : "not available in time", share * 100.0f,
                     wait.waitedMs, wait.timeoutShare * 100.0f, wait.suspended ? ", suspended" : "");
        }
    }

    // A frame warped to a newer camera between frames that had none looks like a jump, the game camera is only
    // followed while a newer one is there for most frames
    const bool cameraReliable = cameraValid && _newerCameraReliable;

    // The detector starts over after a camera cut, the warp keeps the last decision until it decides again
    if (person.person != Person::Unknown)
        _heldPerson = person.person;

    const Person held = detection ? _heldPerson : Person::Unknown;

    // Fixed or cinematic cameras turn around themselves like a 1st person one, but the mouse doesn't drive them:
    // the mouse calibration explains next to nothing of the rotation while the mouse moves. The same goes for a
    // top-down view, where the mouse moves a cursor
    const auto& calibration = _calibration[_inputLag];
    const bool mouseDrivesCamera = calibration.sampleCount < 20 || calibration.Fit() >= 0.3f;

    // A controller (or anything else that isn't the mouse) turns the camera: it turns a good bit while the mouse
    // stands still. Head bob and weapon sway come back to where they started, a turn doesn't. Holds until the mouse
    // moves again, which the mouse path has to follow right away
    if (!data.fakeFrame)
    {
        const bool mouseMoved = std::abs(data.mouseDeltaSimToSim.x) + std::abs(data.mouseDeltaSimToSim.y) >= 2;
        const auto now = std::chrono::steady_clock::now();
        const float along = data.cameraForward[0] * _stillForward[0] + data.cameraForward[1] * _stillForward[1] +
                            data.cameraForward[2] * _stillForward[2];

        if (mouseMoved || !cameraValid)
            _turnsWithoutMouse = false;
        else if (_stillSince != std::chrono::steady_clock::time_point {} && along < StillTurnCos)
            _turnsWithoutMouse = true;

        // The turn is measured over a short while, from where the camera looked when the mouse last moved
        if (mouseMoved || !cameraValid || _turnsWithoutMouse ||
            std::chrono::duration<float>(now - _stillSince).count() > StillTurnSeconds)
        {
            _stillSince = now;
            std::copy_n(data.cameraForward, 3, _stillForward);
        }
    }

    // Generated frames have no camera of their own: they follow the mouse when the rendered ones do, and are passed
    // through when those follow the camera
    bool useCamera = false;

    if (data.fakeFrame)
    {
        _bypass = _renderedFollowsCamera;
    }
    else
    {
        bool cameraNeeded = false;

        switch (config->ReprojectionSourceMode.value_or_default())
        {
        case ReprojectionSource::Mouse:
            _bypass = held == Person::Third;
            break;

        case ReprojectionSource::Camera:
            cameraNeeded = true;
            useCamera = cameraReliable;
            _bypass = !cameraReliable;
            break;

        default:
            // The mouse can't tell how an orbit camera moves, following it in 3rd person swings the character around
            // with the view. Without a newer game camera in time the frame is passed through as rendered.
            // Until the detector has decided anything the mouse is followed. In 1st person the game camera is also what
            // follows a controller
            cameraNeeded = detection && (held == Person::Third || !mouseDrivesCamera || _turnsWithoutMouse);
            useCamera = cameraNeeded && cameraReliable;
            _bypass = cameraNeeded && !cameraReliable;
            break;
        }

        _renderedFollowsCamera = useCamera || _bypass;

        // The next rendered frame waits for a newer camera when it would follow one, also while the frames are passed
        // through for the lack of one: the waits are what makes it reliable
        _wantsGameCamera = cameraNeeded && cameraValid;
    }

    const float positionScale = PositionScale();
    const float worldToDepth = positionScale > 0.0f ? 1.0f / positionScale : 0.0f;
    auto translation = config->ReprojectionTranslationMode.value_or_default();

    // Positions that don't follow the world can't move the warp, the orbit around the pivot the motion vectors
    // found can
    if (translation == ReprojectionCameraTranslation::Full && !_positionsCredible)
        translation = ReprojectionCameraTranslation::OrbitOnly;

    // Orbit only: in 1st person the pivot is the camera itself, so turning doesn't move it. Otherwise the offset the
    // detector found, in world units when the parallax scale converts them, else in the depth units it measured
    params.OrbitOffset = {};

    if (person.person == Person::First)
        params.OrbitOffset = { 0.0f, 0.0f, 0.0f, 1.0f };
    else if (person.offsetConfidence > 0.5f && person.offsetValid && worldToDepth > 0.0f)
        params.OrbitOffset = { person.offset[0], person.offset[1], person.offset[2], worldToDepth };
    else if (person.offsetConfidence > 0.5f && person.offsetDepthValid)
        params.OrbitOffset = { person.offsetDepth[0], person.offsetDepth[1], person.offsetDepth[2], 1.0f };

    // What the camera orbits (the character, a car) travels with it, a warp that follows the camera's travel would
    // move it across the screen with the world. In 3rd person only the orbit is followed
    if (translation == ReprojectionCameraTranslation::Full && held == Person::Third && params.OrbitOffset.w > 0.0f)
        translation = ReprojectionCameraTranslation::OrbitOnly;

    const bool orbitOnly = translation == ReprojectionCameraTranslation::OrbitOnly && params.OrbitOffset.w > 0.0f;

    // The splat needs depth in units of the camera movement, otherwise the camera is followed by rotation only
    const bool depthWarp = useCamera && _depthWarpSupported && translation != ReprojectionCameraTranslation::None &&
                           (positionScale > 0.0f || orbitOnly) && parallaxValid;

    params.LatchSource = useCamera ? LatchCamera : LatchMouse;
    params.DepthWarp = depthWarp ? 1 : 0;

    if (!depthWarp)
        params.CameraTranslation = TranslationNone;
    else if (translation == ReprojectionCameraTranslation::OrbitOnly)
        params.CameraTranslation = TranslationOrbit;
    else
        params.CameraTranslation = TranslationFull;

    params.CameraPosition = { data.cameraPosition[0], data.cameraPosition[1], data.cameraPosition[2], worldToDepth };

    params.LiveRightSign = _cameraFlip.right ? -1.0f : 1.0f;
    params.LiveUpSign = _cameraFlip.up ? -1.0f : 1.0f;
    params.LivePositionSign = _cameraFlip.move ? -1.0f : 1.0f;
    params.RenderedCameraSeq = data.renderedCameraSeq;
    // The camera of the next frame, also when a later one is there already: every frame is warped one frame ahead
    params.TargetCameraSeq = static_cast<int32_t>(data.newestCameraSeq - data.renderedCameraSeq) > 0
                                 ? camerawait::Next(data.renderedCameraSeq)
                                 : 0;

    // A cut or teleport between the two cameras would warp the frame somewhere it has nothing to do with
    // _cacheMoveAverage is only kept for credible positions, rotation only doesn't need a limit
    params.MaxCameraMove = _cacheMoveAverage > 0.0f ? 50.0f * _cacheMoveAverage : 0.0f;

    ReprojectionMode mode = ReprojectionMode::Mouse;

    if (_bypass)
        mode = ReprojectionMode::Bypassed;
    else if (useCamera)
        mode = depthWarp ? ReprojectionMode::CameraTranslation : ReprojectionMode::CameraRotation;

    if (mode != _mode)
    {
        LOG_INFO("Reprojection mode: {}, camera valid: {}, newer camera in time: {} ({:.2f}), person: {} ({:.2f}, "
                 "held {}), camera positions: {}, mouse calibration fit: {:.2f}",
                 magic_enum::enum_name(mode), cameraValid, _newerCameraReliable.load(), _newerCameraShare.load(),
                 magic_enum::enum_name(person.person), person.evidence, magic_enum::enum_name(held),
                 magic_enum::enum_name(person.positions), calibration.Fit());
        _mode = mode;
    }

    // One line per rendered frame for checking a game's inputs: the camera as the game gives it, which camera the
    // frame has and the newest one, the camera translation the motion vectors of the last stats readback give
    // (depth units, inliers of the samples, RMS error in pixels), the position credibility and what the warp does
    if (!data.fakeFrame)
    {
        const float positionSign = _cameraFlip.move ? -1.0f : 1.0f;

        LOG_TRACE(
            "Frame {}: pos {:.4f} {:.4f} {:.4f} fwd {:.4f} {:.4f} {:.4f} vfov {:.2f} aspect {:.3f}, camera {} newest "
            "{}, mv frame {} t {:.4g} {:.4g} {:.4g} inliers {}/{} err {:.2f}px{}, turning inliers {:.2f}, "
            "positions {} score {:.2f} coherence {:.2f} cross {:.2f}, mode {}",
            data.frameId, data.cameraPosition[0] * positionSign, data.cameraPosition[1] * positionSign,
            data.cameraPosition[2] * positionSign, data.cameraForward[0], data.cameraForward[1], data.cameraForward[2],
            data.cameraVFov * 180.0f / std::numbers::pi_v<float>, data.cameraAspectRatio, data.renderedCameraSeq,
            data.newestCameraSeq, person.mvFrame, person.mvTranslation[0], person.mvTranslation[1],
            person.mvTranslation[2], person.mvInliers, person.mvSamples, person.mvResidual * 0.5f * data.screenHeight,
            person.mvUsed ? "" : " (unused)", person.turnInlierShare, magic_enum::enum_name(person.positions),
            person.positionScore, person.positionCoherence, person.positionCross, magic_enum::enum_name(mode));
    }
}

void Reproject::FilloutStats(const FilloutData& data, ReprojectionParams& params)
{
    _statsPending = false;
    params.PivotView = _pivotView;

    if (data.fakeFrame || data.frameId == _statsFrameId)
        return;

    _statsFrameId = data.frameId;

    // Works from the camera alone, the motion vector statistics only add to it
    UpdatePersonDetector(data);
    params.PivotView = _pivotView;

    if (!data.hasMotionVectors || data.mvWidth == 0 || data.mvHeight == 0)
    {
        // Don't keep acting on old results when the motion vectors are gone
        if (++_framesWithoutMvs > 60)
            _hasStats = false;

        return;
    }

    _framesWithoutMvs = 0;

    if (!data.hasPrevCamera || data.reset)
        return;

    auto load = [](const float* v) { return XMVector3Normalize(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v))); };

    const XMVECTOR right = load(data.cameraRight);
    const XMVECTOR up = load(data.cameraUp);
    const XMVECTOR forward = load(data.cameraForward);

    const XMVECTOR prevAxes[3] = { load(data.cameraPrevRight), load(data.cameraPrevUp), load(data.cameraPrevForward) };
    XMFLOAT4* rows[3] = { &params.PrevViewX, &params.PrevViewY, &params.PrevViewZ };

    const XMVECTOR move = XMVectorSubtract(XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraPosition)),
                                           XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(data.cameraPrevPosition)));
    float moveInView[3];

    for (int i = 0; i < 3; i++)
    {
        *rows[i] = { XMVectorGetX(XMVector3Dot(prevAxes[i], right)), XMVectorGetX(XMVector3Dot(prevAxes[i], up)),
                     XMVectorGetX(XMVector3Dot(prevAxes[i], forward)), 0.0f };

        moveInView[i] = XMVectorGetX(XMVector3Dot(prevAxes[i], move));
    }

    // Positions that haven't proven to follow the world would give the parallax scale estimate, the direction of
    // the movement and the expected motion of the outer samples whatever their noise says
    const bool moveValid = _positionsCredible && std::isfinite(moveInView[0]) && std::isfinite(moveInView[1]) &&
                           std::isfinite(moveInView[2]);
    const float parallaxScale = PositionScale();
    const float worldToDepth = (moveValid && parallaxScale > 0.0f) ? 1.0f / parallaxScale : 0.0f;

    params.PrevViewMove =
        moveValid ? XMFLOAT4 { moveInView[0], moveInView[1], moveInView[2], worldToDepth } : XMFLOAT4 {};
    _pendingStatsKnownScale = params.PrevViewMove.w > 0.0f;

    params.MvToUv = { data.mvScaleX / data.mvWidth, data.mvScaleY / data.mvHeight };
    params.MvWidth = data.mvWidth;
    params.MvHeight = data.mvHeight;

    // The detector reads the depth histogram in units of this near plane
    _pendingStatsNear = params.CameraNear;
    _statsPending = true;
}

void Reproject::UpdatePersonDetector(const FilloutData& data)
{
    // Time between rendered frames, the generated ones in between don't count
    const auto now = std::chrono::steady_clock::now();
    const float dt = _hasRenderedFrameTime ? std::chrono::duration<float>(now - _renderedFrameTime).count() : 0.0f;
    _renderedFrameTime = now;
    _hasRenderedFrameTime = true;

    const float parallaxScale = PositionScale();

    // The axes and the position with the flips applied, the same the stats pass sees
    persondetect::CameraInput input {};
    input.dt = dt;
    input.frameId = data.frameId;
    input.reset = data.reset || _detectorReset;
    input.valid = CameraBasisValid(data.cameraRight, data.cameraUp, data.cameraForward);
    std::memcpy(input.right, data.cameraRight, sizeof(input.right));
    std::memcpy(input.up, data.cameraUp, sizeof(input.up));
    std::memcpy(input.forward, data.cameraForward, sizeof(input.forward));
    std::memcpy(input.position, data.cameraPosition, sizeof(input.position));
    input.tanHalfFovY = std::tan(data.cameraVFov * 0.5f);
    input.worldToDepth = parallaxScale > 0.0f ? 1.0f / parallaxScale : 0.0f;

    _detectorReset = false;

    const auto constants = _detector.BeginFrame(input);
    _pivotView = { constants.pivotView[0], constants.pivotView[1], constants.pivotView[2], constants.pivotView[3] };

    PublishPerson();

    const auto& out = _detector.Result();
    // mirrored: an orbit in front of the camera; movement sign: -1 as given .. 1 turned around, from it and from the
    // correlation of the position movement with the motion vector translation
    LOG_TRACE("Person: {} ({:.2f}), camera info {:.2f} 3rd {:.2f} 1st {:.2f} mirrored {:.2f} offset {:.2f} {:.2f} "
              "{:.2f} fit {:.2f}, motion vectors info {:.2f} 3rd {:.2f} 1st {:.2f} offset {:.2f} {:.2f} {:.2f} fit "
              "{:.2f}, movement sign {:.2f} correlation {:.2f}, dt {:.4f}",
              magic_enum::enum_name(out.person), out.evidence, out.worldInfo, out.worldThird, out.worldFirst,
              out.worldMirrored, out.worldO[0], out.worldO[1], out.worldO[2], out.worldRho, out.depthInfo,
              out.depthThird, out.depthFirst, out.depthO[0], out.depthO[1], out.depthO[2], out.depthRho,
              out.movementSignWrong, out.movementCorrelation, dt);
}

void Reproject::PublishPerson()
{
    const auto& out = _detector.Result();

    _person = out.person;
    _personEvidence = out.evidence;
    _personConfidence = out.confidence;
    _pivotKnown = out.offsetConfidence > 0.5f && (out.offsetValid || out.offsetDepthValid);
    _positions = out.positions;
    _positionsCredible = out.positions == persondetect::Positions::Credible;

    if (out.positions != _loggedPositions)
    {
        LOG_INFO("Camera positions: {}, coherence of the movement {:.2f}, score {:.2f}, explained share of the motion "
                 "vector translation {:.2f}",
                 out.positions == persondetect::Positions::Credible      ? "credible"
                 : out.positions == persondetect::Positions::NotCredible ? "not credible, not used"
                                                                         : "unproven, not used",
                 out.positionCoherence, out.positionScore, out.positionCross);

        // The parallax scale only ever came from credible positions, with them gone it is unknown again
        if (_loggedPositions == persondetect::Positions::Credible)
        {
            std::fill(std::begin(_parallaxHistogram), std::end(_parallaxHistogram), 0.0f);
            _parallaxFrames = 0;
            _parallaxEstimate = 0.0f;
            _moveOpposite = 0.0f;
        }

        _loggedPositions = out.positions;
    }

    if (out.cuts != _loggedCuts)
    {
        LOG_DEBUG("Person detection starts over after a camera cut");
        _loggedCuts = out.cuts;
    }

    if (out.person == _loggedPerson)
        return;

    _loggedPerson = out.person;

    // The signals that decide: the regression on the camera positions and the one on the motion vector translation
    // (info = how much the rotation varied, 3rd / 1st = their verdicts), what is at the pivot and what stays in place
    LOG_INFO(
        "Person detection: {}, evidence {:.2f}; camera fit: info {:.2f} 3rd {:.2f} 1st {:.2f} offset {:.2f} {:.2f} "
        "{:.2f}; motion vector fit: info {:.2f} 3rd {:.2f} 1st {:.2f} offset {:.2f} {:.2f} {:.2f}; something at "
        "the pivot {:.2f}, locked middle {:.2f} outer {:.2f}; camera positions {} ({:.2f}); motion vector inliers "
        "while turning {:.2f}; movement sign {:.2f} (1 = turned around), correlation {:.2f}; newer camera in time {} "
        "({:.2f})",
        out.person == persondetect::Person::Third   ? "3rd person"
        : out.person == persondetect::Person::First ? "1st person"
                                                    : "unknown",
        out.evidence, out.worldInfo, out.worldThird, out.worldFirst, out.worldO[0], out.worldO[1], out.worldO[2],
        out.depthInfo, out.depthThird, out.depthFirst, out.depthO[0], out.depthO[1], out.depthO[2], out.probeAt,
        out.lockedCenter, out.lockedOuter, magic_enum::enum_name(out.positions), out.positionScore, out.turnInlierShare,
        out.movementSignWrong, out.movementCorrelation, _newerCameraReliable.load(), _newerCameraShare.load());
}

float Reproject::ParallaxScale() const
{
    if (Config::Instance()->ReprojectionParallaxAuto.value_or_default())
        return _parallaxEstimate;

    return Config::Instance()->ReprojectionParallaxScale.value_or_default();
}

void Reproject::ProcessStats(const uint32_t* stats, const CameraFlip& flip, uint64_t frameId, float cameraNear,
                             bool knownScale)
{
    // Same order as the counters in reproject_stats.hlsl
    const uint32_t* counters = stats + StatsBins;
    const uint32_t centerSamples = counters[0];
    const uint32_t centerValid = counters[1];
    const uint32_t centerLocked = counters[2];
    const uint32_t outerValid = counters[3];
    const uint32_t outerConsistent = counters[4];
    const uint32_t centerAtPivot = counters[5];
    const uint32_t outerXValid = counters[6];
    const uint32_t outerXOpposite = counters[7];
    const uint32_t outerYValid = counters[8];
    const uint32_t outerYOpposite = counters[9];
    const uint32_t moveAlong = counters[10];
    const uint32_t moveAgainst = counters[11];

    // Taken with the camera turned around differently, they say nothing about the current one
    if (flip != _cameraFlip)
        return;

    // Only frames with enough camera motion say anything
    if (outerValid >= 64)
        _mvTrust = std::lerp(_mvTrust, (float) outerConsistent / outerValid, 0.1f);

    // Without the parallax scale the stats pass can't take the camera movement out of the motion, and its parallax
    // goes either way against the rotation. Frames whose motion beyond the rotation the camera translation explains
    // leave the axes alone; a turned around axis leaves a rotation error that no translation explains
    const uint32_t* personStats = stats + StatsBins + StatsCounters;
    const auto translation = persondetect::SolveTranslation(personStats);
    const uint32_t translationInliers = personStats[persondetect::stats::TInliers];
    // Motion vectors that don't match the rotation (a wrong field of view) lose most translation inliers while
    // turning, what is left beyond the rotation is then the rotation error and its parallax goes either way
    const bool cleanTranslation =
        translation.solved && 2 * translationInliers >= personStats[persondetect::stats::TSamples];
    const bool translating =
        !knownScale && cleanTranslation && translation.residualSolved < 0.25 * translation.residualFree;

    if (outerXValid >= 64 && !translating)
        _mvOppositeX = std::lerp(_mvOppositeX, (float) outerXOpposite / outerXValid, 0.1f);

    if (outerYValid >= 64 && !translating)
        _mvOppositeY = std::lerp(_mvOppositeY, (float) outerYOpposite / outerYValid, 0.1f);

    // Only means something once the rotation matches, idle frames have just a few votes from animated objects
    // The movement direction comes from the positions, only those that follow the world can be turned around
    if (_positionsCredible && _mvTrust >= 0.35f && moveAlong + moveAgainst >= 100 && cleanTranslation)
        _moveOpposite = std::lerp(_moveOpposite, (float) moveAgainst / (moveAlong + moveAgainst), MoveOppositeRate);

    // Motion vectors keep going the other way than the camera rotation along an axis, so does the reprojection
    // Each axis keeps its own progress, one often has far fewer samples than the other (little pitching)
    const bool flipRight = _mvOppositeX > 0.6f;
    const bool flipUp = _mvOppositeY > 0.6f;

    // The movement sign: the detector decides whenever it has an opinion (the side of the camera a clear orbit is on,
    // the motion vector translation against the position movement), the parallax votes can't overrule it. Alone
    // they need to say "the other way" clearly for a while, a few frames of them flip the sign back and forth
    const float signWrong = _detector.Result().movementSignWrong;
    bool flipMove = false;
    const char* moveReason = "";

    if (signWrong >= SignWrongFlip)
    {
        flipMove = true;
        moveReason = "the camera translation of the motion vectors or the orbit says so";
    }
    else if (signWrong <= -SignRightHold)
    {
        _moveOppositeFrames = 0;
    }
    else
    {
        _moveOppositeFrames = _moveOpposite > MoveOppositeOn ? _moveOppositeFrames + 1 : 0;
        flipMove = _moveOppositeFrames >= MoveOppositeFrames;
        moveReason = "the parallax of the motion vectors goes against it";
    }

    if (flipRight || flipUp || flipMove)
    {
        if (flipRight)
        {
            _cameraFlip.right = !_cameraFlip.right;
            _mvOppositeX = 0.0f;
        }

        if (flipUp)
        {
            _cameraFlip.up = !_cameraFlip.up;
            _mvOppositeY = 0.0f;
        }

        if (flipMove)
            _cameraFlip.move = !_cameraFlip.move;

        const float moveOpposite = _moveOpposite;

        // Everything measured so far was against the old axes
        // The estimate stays in use until enough new frames agree on one, the parallax keeps its size with the axes
        // turned around and dropping it would leave whatever the next frame says
        _mvTrust = 0.0f;
        _moveOpposite = 0.0f;
        _moveOppositeFrames = 0;
        std::fill(std::begin(_parallaxHistogram), std::end(_parallaxHistogram), 0.0f);
        _parallaxFrames = 0;
        _cacheValid = false;

        // Turned around axes change every rotation, the detector starts over. A turned around movement only turns
        // every movement it measured around, the detection carries on
        if (flipRight || flipUp)
            _detectorReset = true;
        else
            _detector.NegatePositions();

        const auto& person = _detector.Result();
        LOG_INFO("Camera right is {}, up is {} on the screen, movement is {}{}{}; movement sign evidence {:.2f}, "
                 "correlation with the motion vector translation {:.2f}, parallax against it {:.2f}",
                 _cameraFlip.right ? "turned around" : "as given", _cameraFlip.up ? "turned around" : "as given",
                 _cameraFlip.move ? "turned around" : "as given", flipMove ? ", " : "", flipMove ? moveReason : "",
                 signWrong, person.movementCorrelation, moveOpposite);

        return;
    }

    // Motion vectors that don't follow the camera (wrong scale, no camera motion in them) would make
    // the whole screen look like it follows the camera and give random parallax scales
    if (_mvTrust < 0.35f)
    {
        _hasStats = false;
        return;
    }

    _hasStats = true;

    static constexpr int window = 2;
    static constexpr int lastBin = (int) StatsBins - 1;

    auto findPeak = [](const auto& bins, float& peakMass)
    {
        int peak = -1;
        peakMass = 0.0f;

        for (int i = 0; i <= lastBin; i++)
        {
            float mass = 0.0f;
            for (int j = std::max(i - window, 0); j <= std::min(i + window, lastBin); j++)
                mass += (float) bins[j];

            if (mass > peakMass)
            {
                peakMass = mass;
                peak = i;
            }
        }

        return peak;
    };

    // Parallax scale, the most common one over the last frames with enough camera movement
    // With the camera nearly still (idle sway) only a few samples vote, mostly animated objects, and any stray
    // motion against such a tiny movement looks like a huge parallax. Those frames would slowly take over the
    // histogram, so only frames where a good part of the scene agrees on one value count, and only those age it
    float frameVotes = 0.0f;
    for (uint32_t i = 0; i < StatsBins; i++)
        frameVotes += stats[i];

    float framePeakMass = 0.0f;
    findPeak(stats, framePeakMass);

    if (frameVotes >= 100.0f && framePeakMass >= 0.3f * frameVotes)
    {
        for (uint32_t i = 0; i < StatsBins; i++)
            _parallaxHistogram[i] = _parallaxHistogram[i] * 0.98f + stats[i];

        _parallaxFrames++;
    }

    float total = 0.0f;
    for (uint32_t i = 0; i < StatsBins; i++)
        total += _parallaxHistogram[i];

    float peakMass = 0.0f;
    const int peak = findPeak(_parallaxHistogram, peakMass);

    // Moving objects spread their votes all over, the static scene agrees on one value
    // A single frame has thousands of votes, a few of them make sure it wasn't a moment of something else
    if (peak >= 0 && _parallaxFrames >= 10 && peakMass >= 0.3f * total)
    {
        float weighted = 0.0f;
        for (int j = std::max(peak - window, 0); j <= std::min(peak + window, lastBin); j++)
            weighted += _parallaxHistogram[j] * j;

        const float bin = weighted / peakMass + 0.5f;
        const float logScale = StatsLogScaleMin + bin * (StatsLogScaleMax - StatsLogScaleMin) / StatsBins;
        const float estimate = std::pow(10.0f, logScale);

        if (_parallaxEstimate == 0.0f)
            LOG_INFO("Parallax scale estimate: {}", estimate);

        _parallaxEstimate = estimate;
    }

    // The camera translation the motion vectors give, what stays in place and what is in front, for the person
    // detection, matched by frame with the camera data it already has
    persondetect::StatsInput personInput {};
    personInput.frameId = frameId;
    personInput.block = personStats;
    personInput.mvTrust = _mvTrust;
    personInput.cameraNear = cameraNear;
    _detector.AddStats(personInput);
    PublishPerson();

    const uint32_t* person = personStats;

    LOG_TRACE("Stats center: {}/{}/{}, at pivot: {}, outer: {}/{}, mv trust: {:.2f}, translation inliers: {}/{}, "
              "pivot box: {}/{}, locked: pivot {}/{} middle {}/{} outer {}/{}, parallax votes: {:.0f} (frame {:.0f}), "
              "move against: {}/{} ({:.2f}), opposite x: {}/{} y: {}/{} ({:.2f} {:.2f}), scale: {}",
              centerLocked, centerValid, centerSamples, centerAtPivot, outerConsistent, outerValid, _mvTrust,
              person[persondetect::stats::TInliers], person[persondetect::stats::TSamples],
              person[persondetect::stats::PAt], person[persondetect::stats::PSamples],
              person[persondetect::stats::PLocked], person[persondetect::stats::PLockValid],
              person[persondetect::stats::CLocked], person[persondetect::stats::CLockValid],
              person[persondetect::stats::OLocked], person[persondetect::stats::OLockValid], total, frameVotes,
              moveAgainst, moveAlong + moveAgainst, _moveOpposite, outerXOpposite, outerXValid, outerYOpposite,
              outerYValid, _mvOppositeX, _mvOppositeY, _parallaxEstimate.load());
}

Reproject::DispatchPlan Reproject::PlanDispatch(ReprojectionParams& params, bool cacheReady, bool hasVelocity)
{
    DispatchPlan plan {};
    plan.cacheUpdate = cacheReady && _cacheUpdatePending;

    // Can't sample a cache that was never written
    params.CacheEnabled = (cacheReady && (_cacheValid || plan.cacheUpdate)) ? 1 : 0;

    if (plan.cacheUpdate && !_cacheValid)
        params.CacheReset = 1;

    // Update reads prevCache and writes into the other one, the reprojection reads the newest
    plan.prevCache = _cacheIndex;
    plan.newestCache = plan.cacheUpdate ? 1 - _cacheIndex : _cacheIndex;

    plan.statsUpdate = _statsPending && hasVelocity;
    plan.statsSlot = _statsSlot;
    _statsPending = false;

    return plan;
}

void Reproject::PlanRecorded(const DispatchPlan& plan)
{
    if (plan.statsUpdate)
    {
        _statsWritten[_statsSlot] = true;
        _statsFlip[_statsSlot] = _cameraFlip;
        _statsFrame[_statsSlot] = _statsFrameId;
        _statsNear[_statsSlot] = _pendingStatsNear;
        _statsKnownScale[_statsSlot] = _pendingStatsKnownScale;
        _statsSlot = (_statsSlot + 1) % StatsLatency;
    }

    if (plan.cacheUpdate)
    {
        _cacheIndex = plan.newestCache;
        _cacheValid = true;
        _cacheOrigin = _pendingCacheOrigin;
        _cacheOrbitPosition = _pendingCacheOrbitPosition;
        _cacheOrbitOffset = _pendingCacheOrbitOffset;
        _cacheFrameId = _pendingCacheFrameId;
        _cacheUpdatePending = false;
    }
}
