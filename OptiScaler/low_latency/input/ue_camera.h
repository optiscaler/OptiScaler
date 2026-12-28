#pragma once

#include <cstdint>
#include <string>

// Unreal Engine's game thread camera (PlayerCameraManager.CameraCachePrivate), read from the game's memory for
// warping the presented frame to a camera newer than the rendered one. Nothing in the game is hooked, patched or
// called: a low priority thread finds the object array and the reflection data by their structure (ue_camera_core.h),
// a second one copies the camera cache about every millisecond. The game thread camera replaces the render-time one as
// the CameraLatch publisher only while nearly every rendered frame finds its game thread sample, see
// ue_camera_matcher.h.
//
// Nothing runs unless it is enabled and the reprojection is in use: the threads start with the first reprojected frame
// and end a few seconds after the last one.
class UeCamera
{
  public:
    enum class State : uint32_t
    {
        Off,       // not enabled, or the reprojection isn't running
        Searching, // looking for the engine's globals, layouts or the local camera manager
        Checking,  // reading the camera, not matching the rendered frames well enough yet
        Active,    // the CameraLatch publisher
        Disabled,  // gave up, see reason
    };

    struct Status
    {
        State state = State::Off;
        std::string reason;     // why it is off or disabled
        float matchRate = 0.0f; // share of the recent rendered frames that found their game thread sample
        float lag = -1.0f;      // game thread samples between the newest and the rendered one, -1 = unknown
    };

    // Every frame the reprojection runs for, starts the reader when it is enabled and keeps it sampling
    static void OnReprojectionFrame();

    // The render-time camera of a rendered frame. True while the game thread camera is the CameraLatch publisher: the
    // render-time camera must not be published then and seq labels the frame (0 = its sample is not known).
    // warpPosition: overwritten when the game's render-time positions don't follow the camera, with the position of the
    // matched sample in the same space as the published ones. Also when it returns false
    static bool OnRenderedCamera(const float position[3], const float up[3], const float right[3],
                                 const float forward[3], uint32_t& seq, float warpPosition[3]);

    // The UE4SS mod delivers the game thread camera, the reader stays out of its way
    static void ExternalCameraSeen();
    static bool ExternalCamera();

    static Status GetStatus();

    // Stops the threads, for unloading
    static void Shutdown();
};
