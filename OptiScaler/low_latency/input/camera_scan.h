#pragma once

#include <cstdint>
#include <string>

// A game's simulation camera found in its memory by value, for games whose camera isn't read any other way (not Unreal
// Engine, no UE4SS mod): the render-time camera of every rendered frame is known, and the game's simulation side holds
// the same camera a frame or more earlier (camera_scan_core.h). Nothing in the game is hooked, patched or called: a low
// priority thread scans the game's memory while the camera moves, a second one checks what it found against the
// following rendered frames and, once the camera's layout is known, copies it about every millisecond. It replaces the
// render-time camera as the CameraLatch publisher only while nearly every rendered frame finds its sample, with the
// same matching as the Unreal Engine reader (ue_camera_matcher.h).
//
// Runs only while the reprojection follows the game camera and the render-time camera doesn't come early enough on its
// own ([Reprojection] CameraScan = auto), or always while the reprojection runs (true).
class CameraScan
{
  public:
    enum class State : uint32_t
    {
        Off,       // not wanted now, see reason
        Searching, // scanning memory or checking what it found
        Checking,  // found, not matching the rendered frames well enough yet
        Active,    // the CameraLatch publisher
        Disabled,  // gave up, see reason
    };

    struct Status
    {
        State state = State::Off;
        std::string reason; // why it is off, or why it gave up
        std::string detail; // what the search is doing
        float matchRate = 0.0f;
        float lag = -1.0f;
    };

    // Every reprojected frame, once its warp is set up. wantsGameCamera: the warp follows the game camera (or waits for
    // it); newerCameraReliable: a camera newer than the rendered one is there in time for most frames
    static void OnReprojectionFrame(bool wantsGameCamera, bool newerCameraReliable);

    // The render-time camera of a rendered frame. True while the found camera is the CameraLatch publisher: the
    // render-time camera must not be published then and seq labels the frame (0 = its sample is not known).
    static bool OnRenderedCamera(const float position[3], const float up[3], const float right[3],
                                 const float forward[3], uint32_t& seq);

    static Status GetStatus();

    // Stops the threads, for unloading
    static void Shutdown();
};
