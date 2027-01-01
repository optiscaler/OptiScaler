#pragma once
#include "SysUtils.h"
#include <OwnedMutex.h>
#include <dxgi1_6.h>
#include <flag-set-cpp/flag_set.hpp>

class Reproject;
struct FilloutData;

namespace sl
{
struct Constants;
}

enum class FG_Flags : uint64_t
{
    Async,
    DisplayResolutionMVs,
    JitteredMVs,
    InvertedDepth,
    InfiniteDepth,
    Hdr,
    _
};

struct FG_Constants
{
    flag_set<FG_Flags> flags;
    uint32_t displayWidth;
    uint32_t displayHeight;
};

enum FG_ResourceType : uint32_t
{
    Depth = 0,
    Velocity,
    HudlessColor,
    UIColor,
    Distortion,
    Color, // Hudless + UI

    ResourceTypeCOUNT
};

// Set for distortion fields from Streamline: value * scale + bias is an offset in the units of the game's motion
// vectors, RG from distorted to undistorted and BA back. The ones from FFX don't have it, those are RG only and in UVs
struct FG_DistortionFormat
{
    float scale = 1.0f;
    float bias = 0.0f;
};

enum class FG_ResourceValidity : uint32_t
{
    ValidNow = 0,
    UntilPresent,
    ValidButMakeCopy,
    UntilPresentFromDispatch,

    ValidityCOUNT
};

class IFGFeature
{
  protected:
    float _jitterX[BUFFER_COUNT] = {};
    float _jitterY[BUFFER_COUNT] = {};
    float _mvScaleX[BUFFER_COUNT] = {};
    float _mvScaleY[BUFFER_COUNT] = {};
    float _cameraNear[BUFFER_COUNT] = {};
    float _cameraFar[BUFFER_COUNT] = {};
    float _cameraVFov[BUFFER_COUNT] = {};
    float _cameraAspectRatio[BUFFER_COUNT] = {};
    float _cameraPosition[BUFFER_COUNT][3] {};     ///< The camera position in world space
    float _cameraUp[BUFFER_COUNT][3] {};           ///< The camera up normalized vector in world space.
    float _cameraRight[BUFFER_COUNT][3] {};        ///< The camera right normalized vector in world space.
    float _cameraForward[BUFFER_COUNT][3] {};      ///< The camera forward normalized vector in world space.
    float _cameraWarpPosition[BUFFER_COUNT][3] {}; ///< For the reprojection, see PublishRenderedCamera
    uint32_t _cameraSeq[BUFFER_COUNT] = {};        ///< CameraLatch sequence number of the camera, 0 = none
    float _meterFactor[BUFFER_COUNT] = {};
    double _ftDelta[BUFFER_COUNT] = {};
    UINT64 _interpolationWidth[BUFFER_COUNT] = {};
    UINT _interpolationHeight[BUFFER_COUNT] = {};
    std::optional<UINT> _interpolationLeft[BUFFER_COUNT];
    std::optional<UINT> _interpolationTop[BUFFER_COUNT];
    UINT _reset[BUFFER_COUNT] = {};

    // Camera motion and projection from inputs that have them, row major for row vectors, cleared each new frame.
    // Outputs without them derive what they need from the camera values above.
    float _clipToPrevClip[BUFFER_COUNT][16] {};
    float _prevClipToClip[BUFFER_COUNT][16] {};
    bool _cameraMotionKnown[BUFFER_COUNT] {};
    float _viewToClip[BUFFER_COUNT][16] {};
    float _clipToView[BUFFER_COUNT][16] {};
    bool _projectionKnown[BUFFER_COUNT] {};

    UINT64 _frameCount = 0;
    bool _allowLowerFrameId = false;
    UINT64 _lastDispatchedFrame = 0;
    UINT64 _presentFrame = 0; // The frame the next present shows, from inputs that know it, 0 = unknown
    UINT64 _lastFGFrame = 0;
    bool _waitingNewFrameData = false;
    int _framesToInterpolate = -1;
    bool _generationOff = false; // Dynamic MFG 1X: frame generation switched off, the count above kept
    int _maxInterpolationCount = 1;
    bool _supportsDMFG = false;

    bool _isActive = false;
    UINT64 _targetFrame = 0;
    FG_Constants _constants {};

    std::unordered_map<FG_ResourceType, bool> _resourceReady[BUFFER_COUNT] {};
    std::unordered_map<FG_ResourceType, UINT64> _resourceFrame {};

    bool _noHudless[BUFFER_COUNT] = { true, true, true, true };
    bool _noUi[BUFFER_COUNT] = { true, true, true, true };
    bool _noDistortionField[BUFFER_COUNT] = { true, true, true, true };
    bool _waitingExecute[BUFFER_COUNT] {};

    IID streamlineRiid {};

    uint64_t _timeSinceSimStart = 0;
    bool _reprojectionActive = false;

    bool CheckForRealObject(std::string functionName, IUnknown* pObject, IUnknown** ppRealObject);

    // Swaps an owned Streamline proxy for an owned reference to its real object, the proxy is released
    template <typename T> void ReplaceWithRealObject(std::string functionName, T*& pObject)
    {
        IUnknown* real = nullptr;
        if (!CheckForRealObject(functionName, pObject, &real))
            return;

        // CheckForRealObject's pointer is borrowed from the proxy
        real->AddRef();
        pObject->Release();
        pObject = (T*) real;
    }

    // Resources come with the part of their texture the game uses, the other inputs only give a size
    static bool InputHasSubrects();

    int GetDispatchIndex(UINT64& willDispatchFrame);
    UINT64 NextDispatchFrame();

    // The frame's camera and the mouse input since its simulation start, for the reprojection of the presented frame
    // Depth and motion vector sizes are left to the caller
    void FilloutReprojectionData(FilloutData& data, int fIndex);

    virtual void NewFrame() = 0;

  public:
    OwnedMutex Mutex;

    virtual feature_version Version() = 0;
    virtual const char* Name() = 0;

    virtual bool Present() = 0;
    virtual void Activate() = 0;
    virtual void Deactivate() = 0;
    // Deactivate and drop a pending resume, for when the game turns FG off
    void Disable();
    virtual void DestroyFGContext() = 0;
    virtual bool ReleaseSwapchain(HWND hwnd) = 0;
    virtual bool Shutdown() = 0;
    virtual bool HasResource(FG_ResourceType type, int index = -1) = 0;
    virtual bool SetInterpolatedFrameCount(UINT interpolatedFrameCount) = 0;
    virtual std::optional<double> ReadGpuTime(void* commandQueue) { return std::nullopt; }

    int GetIndex();
    int GetIndexWillBeDispatched();
    UINT64 StartNewFrame();

    bool IsResourceReady(FG_ResourceType type, int index = -1);

    bool IsUsingUI();
    bool IsUsingUIAny(); // Same as IsUsingUI but checks if at least once buffer has UI
    bool IsUsingDistortionField();
    bool IsUsingHudless(int index = -1);
    bool IsUsingHudlessAny();

    void SetExecuted(int index = -1);
    bool WaitingExecution(int index = -1);

    // Also true while it waits for the game to send frame data again, like in menus
    bool IsActive();
    bool IsPaused();
    // Generating frames right now, for showing the FG state
    bool IsGenerating();
    bool IsDispatched();
    bool IsLowResMV();
    bool IsAsync();
    bool IsHdr();
    bool IsJitteredMVs();
    bool IsInvertedDepth();
    bool IsInfiniteDepth();

    void SetFrameCount(UINT64 frameId);
    void SetPresentFrame(UINT64 frame);
    void SetJitter(float x, float y, int index = -1);
    void SetMVScale(float x, float y, int index = -1);
    void SetCameraValues(float nearValue, float farValue, float vFov, float aspectRatio, float meterFactor = 0.0f,
                         int index = -1);
    // live: the game thread's camera of a frame that is still being simulated, it runs ahead of the rendered frames
    void SetCameraData(float cameraPosition[3], float cameraUp[3], float cameraRight[3], float cameraForward[3],
                       int index = -1, bool live = false);

    // A rendered frame's camera for the reprojection: the sequence number of the matching game thread camera (UeCamera,
    // CameraScan) or of the camera published to CameraLatch. CameraLatch::renderedSeq finds it again by the camera
    // warpPosition: gets the position to compare with the published cameras, cameraPosition unless the game's
    // positions don't follow the camera
    static uint32_t PublishRenderedCamera(const float cameraPosition[3], const float cameraUp[3],
                                          const float cameraRight[3], const float cameraForward[3], bool live = false,
                                          float* warpPosition = nullptr);

    // A Streamline game's own constants of the current frame, for the output that goes to Streamline again
    virtual void SetGameConstants(const sl::Constants& constants) {}

    // Clip space of this frame to the previous one's and back, row major for row vectors
    void SetCameraMotion(const float clipToPrevClip[16], const float prevClipToClip[16], int index = -1);
    // The input's own projection and its inverse, row major for row vectors
    void SetProjection(const float viewToClip[16], const float clipToView[16], int index = -1);
    void SetFrameTimeDelta(double delta, int index = -1);
    void SetReset(UINT reset, int index = -1);
    void SetInterpolationRect(UINT64 width, UINT height, int index = -1);
    void GetInterpolationRect(UINT64& width, UINT& height, int index = -1);
    void SetInterpolationPos(UINT left, UINT top, int index = -1);
    void GetInterpolationPos(UINT& left, UINT& top, int index = -1);
    // Back to not knowing it, outputs center the rect then
    void ClearInterpolationPos(int index = -1);
    void SetResourceReady(FG_ResourceType type, int index = -1);
    UINT GetInterpolatedFrameCount() const;
    int GetMaxInterpolationCount() const;
    bool GetDMFGSupport() const;

    void ResetCounters();
    void UpdateTarget();

    UINT64 FrameCount();
    UINT64 TargetFrame();
    UINT64 LastDispatchedFrame();

    virtual bool HasReprojection() { return false; };
    bool IsReprojectionActive() const { return _reprojectionActive; };
    virtual const Reproject* GetReproject() const { return nullptr; };
    uint64_t GetLastTimeSinceSimStartNs() const { return _timeSinceSimStart; };

    IFGFeature() {}
};
