#pragma once

#include "SysUtils.h"

#include <DirectXMath.h>
#include <atomic>
#include <chrono>

#include "mouseInputs/InputCollection.h"
#include "PersonDetector.h"

struct alignas(16) ReprojectionParams
{
    uint32_t ScreenWidth;
    uint32_t ScreenHeight;
    float InvScreenWidth;
    float InvScreenHeight;

    uint32_t DepthWidth;
    uint32_t DepthHeight;
    float BlendTime;    // LatchSource 2: how far the generated frame is from the previous rendered frame, 0..1
    uint32_t BlendPrev; // LatchSource 2: first latched row of the previous rendered frame's transform, 0 = none

    float UiDiffThreshold;
    float DepthCutoff;
    float DitherWidthPx;
    uint32_t CutoffExpandPx;

    uint32_t EdgeMode;
    uint32_t ShowStaticElements;
    uint32_t InvertedDepth;
    uint32_t FakeFrame; // ReprojectionFrame, the fake ones need fakePresent

    float TanHalfFovX;
    float TanHalfFovY;
    float InvTanHalfFovX;
    float InvTanHalfFovY;

    // Inputs for the latch pass which builds the reprojection transform on the GPU
    // Rendered camera, with the flips found by the motion vector statistics applied
    DirectX::XMFLOAT4 CameraRight;   // xyz, normalized
    DirectX::XMFLOAT4 CameraUp;      // xyz, normalized
    DirectX::XMFLOAT4 CameraForward; // xyz, normalized
    DirectX::XMFLOAT4 Calibration;   // yawFromX, yawFromY, pitchFromX, pitchFromY

    float PixelAngle;
    float YawSign;
    float PitchSign;
    uint32_t LateLatch; // 1 = read mouse from the live buffer when the GPU executes, 0 = use MouseDelta

    DirectX::XMINT2 MouseDelta;    // mouse delta since sim start, captured on the CPU
    DirectX::XMINT2 SimStartMouse; // running mouse total at sim start, for late latching

    // Direction cache, see reproject_cache.hlsl
    DirectX::XMFLOAT4 CameraDelta; // xyz = camera position - cache origin, zero when parallax correction is off

    float CameraNear;
    float CameraFar; // 0 = infinite
    uint32_t CacheSize;
    float InvCacheSize;

    uint32_t CacheEnabled;
    uint32_t CacheReset;
    float CacheDecay;       // confidence lost per rendered frame by texels that aren't visible
    float CacheMaxDistance; // limited by the fp16 storage

    // Motion vector statistics, see reproject_stats.hlsl
    DirectX::XMFLOAT4 PrevViewX; // rows of the rotation from the current view to the previous rendered view
    DirectX::XMFLOAT4 PrevViewY;
    DirectX::XMFLOAT4 PrevViewZ;
    DirectX::XMFLOAT4 PrevViewMove; // xyz = camera movement since the previous rendered frame, in its view space
                                    // w = world units -> depth units (1 / parallax scale), 0 when not known

    DirectX::XMFLOAT2 MvToUv; // motion vector -> uv offset to the previous frame
    uint32_t MvWidth;
    uint32_t MvHeight;

    uint32_t InfillRow;         // LatchSource 2: first latched row of the rotation to the rendered frame, 0 = none
    uint32_t LatchSource;       // ReprojectionLatchSource
    uint32_t CameraTranslation; // ReprojectionTranslation, None unless DepthWarp
    uint32_t DepthWarp;         // 1 = forward splat of the depth and gather with infill, 0 = rotation only homography

    // Rendered camera position, world units, flips applied, w = world units -> depth units (1 / parallax scale), 0
    // when not known
    DirectX::XMFLOAT4 CameraPosition;
    // Camera position relative to the orbit pivot in (right, up, forward), w = xyz units -> depth units, 0 when not
    // known
    DirectX::XMFLOAT4 OrbitOffset;

    // The cameras in ReprojectionLiveInput are raw, these turn them around like the rendered one
    float LiveRightSign;
    float LiveUpSign;
    float LivePositionSign;
    uint32_t RenderedCameraSeq; // CameraLatch sequence number of the rendered camera

    float MaxCameraMove;      // world units, a newer camera further away than this is ignored, 0 = no limit
    uint32_t TargetCameraSeq; // the camera after the rendered one, 0 = it was not there when the frame was presented
    uint32_t BlendCur;        // LatchSource 2: first latched row of the rendered frame's transform
    uint32_t EdgeBlend;       // ReprojectionBlend

    // Pivot the 3rd person detection checks, current view space, depth units, w = 1 when there is one
    DirectX::XMFLOAT4 PivotView;
};

static_assert(sizeof(ReprojectionParams) == 400, "Has to match cbuffer Params of the shaders");
static_assert(offsetof(ReprojectionParams, BlendTime) == 24);
static_assert(offsetof(ReprojectionParams, CameraRight) == 80);
static_assert(offsetof(ReprojectionParams, CameraDelta) == 176);
static_assert(offsetof(ReprojectionParams, PrevViewX) == 224);
static_assert(offsetof(ReprojectionParams, LatchSource) == 308);
static_assert(offsetof(ReprojectionParams, CameraPosition) == 320);
static_assert(offsetof(ReprojectionParams, LiveRightSign) == 352);
static_assert(offsetof(ReprojectionParams, MaxCameraMove) == 368);
static_assert(offsetof(ReprojectionParams, BlendCur) == 376);
static_assert(offsetof(ReprojectionParams, PivotView) == 384);

enum ReprojectionFrame : uint32_t
{
    FrameRendered = 0,
    FrameFake = 1,      // a generated frame on its own
    FrameGenerated = 2, // a generated frame of a set, its rendered frame is there as hudless
};

enum ReprojectionLatchSource : uint32_t
{
    LatchMouse = 0,  // rotation from the mouse movement since the simulation start
    LatchCamera = 1, // the newest camera the game has given, see CameraLatch
    LatchBlend = 2,  // a generated frame's, between the transforms of the rendered frames around it
};

enum ReprojectionTranslation : uint32_t
{
    TranslationNone = 0,
    TranslationFull = 1,
    TranslationOrbit = 2, // only the movement the rotation around the orbit pivot causes
};

struct ReprojectionLiveCamera
{
    DirectX::XMFLOAT3 Position;
    uint32_t Seq; // CameraLatch sequence number, 0 = none
    DirectX::XMFLOAT4 Right;
    DirectX::XMFLOAT4 Up;
    DirectX::XMFLOAT4 Forward;
};

// Written by the CPU on every mouse event and every camera the game gives, read by the latch pass
struct alignas(16) ReprojectionLiveInput
{
    DirectX::XMINT2 Mouse; // running mouse total, see InputCollection
    uint32_t CameraSlot;   // the one of Camera with the newest camera, see CameraLatch
    uint32_t _Pad0;
    ReprojectionLiveCamera Camera[2];
};

static_assert(sizeof(ReprojectionLiveInput) == 144, "Has to match cbuffer LiveInput of reproject_latch.hlsl");

// What the reprojection does with the presented frames, for showing it
enum class ReprojectionMode : uint32_t
{
    Mouse,             // rotation from the mouse
    CameraRotation,    // rotation to the newest game camera
    CameraTranslation, // rotation and movement to the newest game camera, with depth
    Bypassed,          // the frame is passed through
};

struct FilloutData
{
    float diffThreshold;
    uint32_t screenWidth;
    uint32_t screenHeight;
    uint32_t depthWidth;
    uint32_t depthHeight;
    bool invertedDepth;
    bool fakeFrame;

    float cameraVFov;
    float cameraAspectRatio;
    float cameraUp[3];
    float cameraRight[3];
    float cameraForward[3];
    float cameraPrevForward[3];
    float cameraPosition[3];

    // Previous rendered frame, for the motion vector statistics
    bool hasPrevCamera = false;
    float cameraPrevUp[3];
    float cameraPrevRight[3];
    float cameraPrevPosition[3];
    float cameraNear;
    float cameraFar;

    uint64_t frameId; // direction cache is updated once per frameId
    bool reset;

    // Optional, without them there is no parallax scale estimate and the 3rd person detection has only the camera
    bool hasMotionVectors = false;
    float mvScaleX; // motion vector -> pixels of the motion vector texture
    float mvScaleY;
    uint32_t mvWidth;
    uint32_t mvHeight;

    DirectX::XMINT2 mouseDeltaSinceSim; // for reprojection
    DirectX::XMINT2 mouseDeltaSimToSim; // for calibration

    // Late latching, mouseDeltaSinceSim gets replaced by (live mouse - simStartMouse) when the GPU executes
    bool lateLatch = false;
    DirectX::XMINT2 simStartMouse {};

    // CameraLatch sequence numbers, 0 when the input gives no camera
    uint32_t renderedCameraSeq = 0; // the camera of the frame being reprojected
    uint32_t newestCameraSeq = 0;   // the newest one when the data was filled out

    // Whether a newer camera was there for the frame, when the caller saw that later than the data was filled out:
    // 1 or 0 for the frame before this one, -1 = judged from newestCameraSeq
    int newerCameraSeen = -1;
};

struct CalibrationState
{
    float Sxx = 0.0f, Sxy = 0.0f, Syy = 0.0f;
    float BxYaw = 0.0f, ByYaw = 0.0f;
    float BxPitch = 0.0f, ByPitch = 0.0f;
    float Syaw = 0.0f, Spitch = 0.0f;

    float yawFromX = 1.0f, yawFromY = 0.0f;
    float pitchFromX = 0.0f, pitchFromY = 1.0f;
    int sampleCount = 0;

    void Reset() { *this = CalibrationState {}; }

    // Share of the camera rotation the mouse explains, 0 until there are enough samples
    float Fit() const
    {
        const float total = Syaw + Spitch;

        if (sampleCount < 20 || !(total > 0.0f))
            return 0.0f;

        return (yawFromX * BxYaw + yawFromY * ByYaw + pitchFromX * BxPitch + pitchFromY * ByPitch) / total;
    }

    void Update(float mx, float my, float camYawDelta, float camPitchDelta)
    {
        if (mx * mx + my * my < 1e-12f)
            return;

        constexpr float DECAY = 0.99f;

        Sxx = Sxx * DECAY + mx * mx;
        Sxy = Sxy * DECAY + mx * my;
        Syy = Syy * DECAY + my * my;

        BxYaw = BxYaw * DECAY + mx * camYawDelta;
        ByYaw = ByYaw * DECAY + my * camYawDelta;
        BxPitch = BxPitch * DECAY + mx * camPitchDelta;
        ByPitch = ByPitch * DECAY + my * camPitchDelta;
        Syaw = Syaw * DECAY + camYawDelta * camYawDelta;
        Spitch = Spitch * DECAY + camPitchDelta * camPitchDelta;

        sampleCount++;

        const float det = Sxx * Syy - Sxy * Sxy;
        if (std::abs(det) >= 1e-10f && sampleCount >= 20)
        {
            const float invDet = 1.0f / det;
            yawFromX = std::clamp((BxYaw * Syy - ByYaw * Sxy) * invDet, -1.5f, 1.5f);
            yawFromY = std::clamp((ByYaw * Sxx - BxYaw * Sxy) * invDet, -1.5f, 1.5f);
            pitchFromX = std::clamp((BxPitch * Syy - ByPitch * Sxy) * invDet, -1.5f, 1.5f);
            pitchFromY = std::clamp((ByPitch * Sxx - BxPitch * Sxy) * invDet, -1.5f, 1.5f);
        }
    }
};

// The API independent part of the reprojection: the shader constants, the mouse calibration, the motion vector
// statistics, the 3rd person detection and the bookkeeping of the direction cache.
// Reproject_Dx12 and Reproject_Vk own the GPU resources and record the passes.
class Reproject
{
  protected:
    // Motion vector statistics, once per rendered frame, see reproject_stats.hlsl
    // The results are read back StatsLatency rendered frames later, by then the GPU is long done with them
    static constexpr uint32_t StatsBins = 128;
    static constexpr uint32_t StatsCounters = 12;
    static constexpr uint32_t StatsCount = StatsBins + StatsCounters + persondetect::stats::Count;
    static constexpr float StatsLogScaleMin = -3.0f;
    static constexpr float StatsLogScaleMax = 6.0f;
    static constexpr uint32_t StatsLatency = 8;

    // float4s written by the latch pass, see reproject_latch.hlsl
    static constexpr uint32_t LatchedCount = 7;

    // Persistently mapped readback of each slot, set up by the API side
    const uint32_t* _statsMapped[StatsLatency] = {};

    bool _cacheValid = false;

    // The API side can record the splat pass, without it the game camera is followed by rotation only
    bool _depthWarpSupported = false;

    // What the next dispatch records
    struct DispatchPlan
    {
        bool cacheUpdate = false;
        uint32_t prevCache = 0;   // read by the cache update
        uint32_t newestCache = 0; // written by the cache update, read by the reprojection
        bool statsUpdate = false;
        uint32_t statsSlot = 0; // readback slot the stats are copied to
    };

    // cacheReady: the cache resources of params.CacheSize exist
    // Adjusts params to what can be done this time
    DispatchPlan PlanDispatch(ReprojectionParams& params, bool cacheReady, bool hasVelocity);

    // After the passes of the plan were recorded
    void PlanRecorded(const DispatchPlan& plan);

  private:
    uint32_t _statsSlot = 0;
    bool _statsWritten[StatsLatency] = {};
    uint64_t _statsFrameId = UINT64_MAX;
    bool _statsPending = false; // set by FilloutStruct, applied by the dispatch
    uint32_t _framesWithoutMvs = 0;

    // The rendered frame and the near plane of the stats in a slot, the detector matches them with its camera data
    uint64_t _statsFrame[StatsLatency] = {};
    float _statsNear[StatsLatency] = {};
    float _pendingStatsNear = 0.0f;
    // The stats pass took the camera movement out of the motion with a known parallax scale
    bool _statsKnownScale[StatsLatency] = {};
    bool _pendingStatsKnownScale = false;

    // 1st / 3rd person detection, fed once per rendered frame and with every stats readback
    persondetect::Detector _detector;
    std::chrono::steady_clock::time_point _renderedFrameTime {};
    bool _hasRenderedFrameTime = false;
    bool _detectorReset = false; // the camera axes were turned around, everything measured so far is wrong
    DirectX::XMFLOAT4 _pivotView {};
    persondetect::Person _loggedPerson = persondetect::Person::Unknown;
    uint32_t _loggedCuts = 0;

    // Only camera positions that follow the world are used: the camera movement for the stats pass, the parallax
    // scale, the direction cache movement, teleports and the warp's camera movement
    bool _positionsCredible = false;
    persondetect::Positions _loggedPositions = persondetect::Positions::Unproven;

    // The last 1st / 3rd person decision, held while the detector starts over after a camera cut
    persondetect::Person _heldPerson = persondetect::Person::Unknown;

    // For the menu
    std::atomic<persondetect::Person> _person = persondetect::Person::Unknown;
    std::atomic<float> _personEvidence = 0.0f;
    std::atomic<float> _personConfidence = 0.0f;
    std::atomic<bool> _pivotKnown = false;
    std::atomic<persondetect::Positions> _positions = persondetect::Positions::Unproven;

    // Some games' camera right or up point the other way on the screen, they get turned around for everything
    struct CameraFlip
    {
        bool right = false;
        bool up = false;
        // The camera position goes the other way than the axes say, the rotation alone can't tell
        // right and up both turned around from forward turned around, only the parallax of the movement can
        bool move = false;

        bool operator==(const CameraFlip&) const = default;
    };

    CameraFlip _cameraFlip;
    CameraFlip _statsFlip[StatsLatency]; // _cameraFlip when the stats in a slot were taken

    float _parallaxHistogram[StatsBins] = {};
    std::atomic<float> _parallaxEstimate = 0.0f; // 0 = not known yet
    uint32_t _parallaxFrames = 0;                // frames in the histogram since it was last cleared

    float _mvTrust = 0.0f;     // how well the motion vectors follow the camera rotation, 0..1
    float _mvOppositeX = 0.0f; // how often they move sideways the other way than the camera rotation, 0..1
    float _mvOppositeY = 0.0f;
    float _moveOpposite = 0.0f;       // how often the parallax goes the other way than the camera movement, 0..1
    uint32_t _moveOppositeFrames = 0; // stats readbacks in a row with _moveOpposite above MoveOppositeOn
    // The parallax votes alone flip the movement only after MoveOppositeFrames readbacks clearly against it
    static constexpr float MoveOppositeRate = 0.03f;
    static constexpr float MoveOppositeOn = 0.8f;
    static constexpr uint32_t MoveOppositeFrames = 60;
    // The detector's movementSignWrong: flips the movement at or above SignWrongFlip, keeps the parallax votes from
    // flipping it at or below -SignRightHold
    static constexpr float SignWrongFlip = 0.6f;
    static constexpr float SignRightHold = 0.3f;
    std::atomic<bool> _hasStats = false;
    bool _bypass = false;                // reprojection paused, the frame is passed through
    bool _renderedFollowsCamera = false; // the last rendered frame followed the game camera or was passed through

    std::atomic<ReprojectionMode> _mode = ReprojectionMode::Mouse;
    std::atomic<float> _newerCameraShare = 0.0f;
    // The game camera is only followed when a newer one is there for most frames: an occasional one would warp
    // single frames a whole frame ahead between unwarped ones. Hysteresis on _newerCameraShare, and the share has to
    // stay past a threshold for a while before the state changes, so the mode doesn't go back and forth
    std::atomic<bool> _newerCameraReliable = false;
    static constexpr float NewerCameraOn = 0.8f;
    static constexpr float NewerCameraOff = 0.5f;
    static constexpr float NewerCameraOnSeconds = 0.5f;
    static constexpr float NewerCameraOffSeconds = 1.5f;
    std::chrono::steady_clock::time_point _newerCameraPastSince {}; // the share is past the threshold since
    bool _newerCameraPast = false;

    // The warp of the next rendered frame follows the game camera if a newer one is there, see WaitForNewerCamera
    bool _wantsGameCamera = false;

    // The camera turned by more than StillTurnCos within StillTurnSeconds while the mouse stood still
    static constexpr float StillTurnCos = 0.99863f; // 3 degrees
    static constexpr float StillTurnSeconds = 0.3f;
    bool _turnsWithoutMouse = false;
    float _stillForward[3] = { 0.0f, 0.0f, 0.0f };
    std::chrono::steady_clock::time_point _stillSince {};

    // Direction cache, ping-ponged cubemaps
    uint32_t _cacheIndex = 0; // the one with the newest data
    DirectX::XMFLOAT3 _cacheOrigin {};
    uint64_t _cacheFrameId = UINT64_MAX;
    float _cacheMoveAverage = 0.0f; // camera movement per frame, for detecting teleports

    // Set by FilloutStruct, applied by the dispatch
    bool _cacheUpdatePending = false;
    DirectX::XMFLOAT3 _pendingCacheOrigin {};
    uint64_t _pendingCacheFrameId = 0;

    // Where an orbit camera is around its pivot, depth units, for moving the cache when the positions say nothing
    // w = 1 when known. The offset it was made from tells when the two can't be compared
    DirectX::XMFLOAT4 _cacheOrbitPosition {};
    DirectX::XMFLOAT4 _pendingCacheOrbitPosition {};
    DirectX::XMFLOAT4 _cacheOrbitOffset {};
    DirectX::XMFLOAT4 _pendingCacheOrbitOffset {};

    // Some games build the camera from the mouse input of an earlier simulation than the frame's own
    // There is a calibration for each lag, the one that fits best is used
    static constexpr uint32_t InputLags = 3;
    CalibrationState _calibration[InputLags];
    uint32_t _inputLag = 0;
    DirectX::XMINT2 _simDeltas[InputLags] {}; // mouse movement between the last simulation starts, newest first
    uint64_t _calibrationFrameId = UINT64_MAX;
    bool _isFirstFrame = true;

    void ProcessStats(const uint32_t* stats, const CameraFlip& flip, uint64_t frameId, float cameraNear,
                      bool knownScale);
    void UpdatePersonDetector(const FilloutData& data);
    void PublishPerson();
    void FilloutStats(const FilloutData& data, ReprojectionParams& params);

    // Picks the latch source and whether the depth warp runs, sets _bypass and _mode
    void FilloutWarp(const FilloutData& data, ReprojectionParams& params, bool parallaxValid);

  public:
    // Present path, before the frame's data is filled out: when the warp follows the game camera and a source that
    // runs ahead of the rendered frames (a game thread camera) publishes it, waits briefly for a camera newer than
    // the rendered one (CameraLatch::waitForNewer), so the newer camera share and the latch pass both have it
    void WaitForNewerCamera(uint32_t renderedCameraSeq);

    // The next rendered frame's warp follows the game camera, so it wants the camera of the frame after it
    bool WantsGameCamera() const { return _wantsGameCamera; }
    // [Reprojection] CameraWaitMs: < 0 automatic, 0 no waiting, > 0 the longest wait
    static float CameraWaitConfigMs();

    void FilloutStruct(FilloutData data, ReprojectionParams& params);

    // Depth to camera position units, estimated from the motion vectors, 0 when not known
    float ParallaxScaleEstimate() const { return _parallaxEstimate; }

    // The one in use, estimated or set by the user, 0 when not known
    float ParallaxScale() const;

    // For converting camera positions, 0 while the positions haven't proven that they follow the world
    float PositionScale() const { return _positionsCredible ? ParallaxScale() : 0.0f; }

    // 1st / 3rd person detection, Unknown until there is evidence either way (and after camera cuts)
    persondetect::Person PersonState() const { return _person; }
    float PersonEvidence() const { return _personEvidence; } // -1 1st person .. 1 3rd person
    float PersonConfidence() const { return _personConfidence; }
    bool PivotOffsetKnown() const { return _pivotKnown; }

    // Whether the game's camera positions follow the world, only then they are used
    persondetect::Positions PositionsState() const { return _positions; }

    // Motion vectors have been provided and look usable
    bool HasMotionStats() const { return _hasStats; }

    // Reprojection paused: the game camera is needed (3rd person) and no newer one comes in time, valid after
    // FilloutStruct
    bool IsBypassed() const { return _bypass; }

    // What the last FilloutStruct set up
    ReprojectionMode ActiveMode() const { return _mode; }

    // Share of the recent rendered frames that had a newer game camera than their own by the time they were
    // reprojected, as seen by the CPU, the latch pass on the GPU can only find more
    float NewerCameraShare() const { return _newerCameraShare; }

    // The share is high enough for the game camera modes, see _newerCameraReliable
    bool NewerCameraReliable() const { return _newerCameraReliable; }

    // The mouse calibration outlives the object: games recreate the frame generation, and the reprojection with it,
    // whenever a menu turns it off and on. Starting over means seconds of a wrong sensitivity
    Reproject();
    virtual ~Reproject();

  private:
    struct Learned
    {
        bool valid = false;
        CalibrationState calibration[InputLags];
        uint32_t inputLag = 0;
        std::mutex mutex;
    };

    // Never destroyed, a Reproject can be destroyed while the process exits
    static Learned& LearnedState();
};
