#pragma once

#include "CameraWait.h"

#include <functional>
#include <atomic>
#include <mutex>
#include <vector>

// The newest camera the game has given, for warping a frame to a camera newer than the one it was rendered with.
// Every camera gets a sequence number, the reprojection compares the one of the rendered frame with the newest.
//
// Like InputCollection's live sinks, every camera is written into GPU visible memory right away, so the latch pass
// picks up whatever is newest when the GPU executes it. A sink is a ReprojectionLiveInput, it has two camera slots and
// the index of the active one: a camera goes into the inactive slot first and then the index flips with one 32-bit
// write, so the GPU never reads half of one camera and half of another.
//
// A source that runs ahead of the rendered frames (a game thread camera) marks its cameras live. Only then the present
// path waits a little for a camera newer than the rendered one, see CameraWait.h: a render-time camera's next one
// comes with the next rendered frame, a whole frame later.
class CameraLatch
{
    struct Camera
    {
        float position[3];
        float right[3];
        float up[3];
        float forward[3];
    };

    std::mutex mutex;

    Camera latest {};
    uint32_t activeSlot = 0;
    std::atomic<uint32_t> latestSeq = 0; // 0 = nothing published yet

    std::vector<void*> sinks;

    // Live source: steady clock microseconds of its newest camera (0 = none) and the average interval between them
    std::atomic<int64_t> liveAtUs = 0;
    std::atomic<float> liveIntervalMs = 0.0f;

    // How late the live source's cameras come for the presents that want them, and the head start that makes up for
    // it: steady clock microseconds of the newest camera, of the last present that wanted a newer one and of a
    // present still without one (0 = none) with the camera it had
    std::atomic<int64_t> newestAtUs = 0;
    std::atomic<int64_t> wantedAtUs = 0;
    std::atomic<int64_t> pendingAtUs = 0;
    std::atomic<uint32_t> pendingSeq = 0;
    std::atomic<float> leadMs = 0.0f;

    void recordLateness(float latenessMs);

    // Cameras published so far, and what gets told about every new one (CameraGate_Dx12's fence), both under mutex
    uint64_t publishCount = 0;
    std::function<void(uint64_t)> gateSignal;

    camerawait::Signal signal;
    std::mutex policyMutex;
    camerawait::Policy policy;
    std::atomic<float> lastTimeoutMs = 0.0f;

    // The cameras of the last rendered frames with the sequence numbers they got, under renderedMutex
    struct RenderedCamera
    {
        float position[3];
        float forward[3];
        float warpPosition[3];
        uint32_t seq;
    };

    static constexpr uint32_t RenderedCount = 16;
    std::mutex renderedMutex;
    RenderedCamera rendered[RenderedCount] {};
    uint32_t renderedNext = 0;

    void writeSlot(void* sink, uint32_t slot);
    void markLive();

  public:
    static CameraLatch& getInstance()
    {
        // Never destroyed: it is used from destructors that run while the process exits, in no known order
        static CameraLatch* instance = new CameraLatch();
        return *instance;
    }

    // Raw values as the game gives them, returns the sequence number of the camera, never 0
    // The same camera again keeps its number, some inputs report a frame's camera more than once
    // live: the camera comes from a source that runs ahead of the rendered frames
    uint32_t publish(const float position[3], const float right[3], const float up[3], const float forward[3],
                     bool live = false);

    // A rendered frame's camera got seq, whoever published it (UeCamera, CameraScan or publish)
    // warpPosition: where it is among the published cameras, position when the game's positions are usable
    void rememberRendered(const float position[3], const float forward[3], const float warpPosition[3], uint32_t seq);

    // The sequence number a rendered frame's camera got, for a present path that has only the camera, like an Nvngx
    // FG evaluate. 0 when it isn't one of the last ones remembered or got no number
    // warpPosition is overwritten when the camera is found, it may be position itself
    uint32_t renderedSeq(const float position[3], const float forward[3], float warpPosition[3]);

    // Sequence number of the newest camera, 0 when there is none
    uint32_t newestSeq() const { return latestSeq.load(std::memory_order_acquire); }

    // sink has to point to a persistently mapped ReprojectionLiveInput, only the camera part of it is written
    void registerSink(void* sink);
    void unregisterSink(void* sink);

    // A live source is publishing: its newest camera is at most a few of its intervals old
    bool liveSource() const;

    // The live source stopped: no waits for it any more, the ones in progress end right away
    void endLive();

    // Ends the waits in progress right away (shutdown, swapchain changes)
    void cancelWaits() { signal.Cancel(); }

    // Threads blocked in waitForNewer, a live source can sample faster meanwhile
    int waiters() { return signal.Waiters(); }

    // Present path of a frame whose warp follows the newest camera: true when there is a camera newer than
    // renderedSeq, waiting for it up to a timeout while a live source publishes. timeoutMs: < 0 automatic (a share of
    // the live source's interval, capped), 0 no waiting, > 0 fixed. Never waits for a frame without a camera, nor
    // while the waits are suspended because they kept timing out
    bool waitForNewer(uint32_t renderedSeq, float timeoutMs);

    struct WaitStats
    {
        bool live = false;         // a live source is publishing
        bool suspended = false;    // waits kept timing out, none for a while
        float timeoutMs = 0.0f;    // of the last wait
        float intervalMs = 0.0f;   // between the live source's cameras
        float waitedMs = 0.0f;     // average time waited per frame that wanted a newer camera
        float timeoutShare = 0.0f; // of those frames
        uint32_t suspensions = 0;  // in a row
    };

    WaitStats waitStats();

    // For a GPU side wait (CameraGate_Dx12) in place of waitForNewer, with the same timeouts and statistics.
    // signal is called with the count of the cameras so far, now and with every new camera, never with a lower one
    void setGate(std::function<void(uint64_t)> signal);
    void clearGate();
    // The count the camera after renderedSeq has or will have
    uint64_t gateValueAfter(uint32_t renderedSeq);
    // Lets everything go that waits for a count up to this one
    void signalGate(uint64_t atLeast);
    // 0 = no waiting now. configuredMs as for waitForNewer
    float gateTimeoutMs(float configuredMs);
    // Blocks the calling thread (not a present) until there is a camera newer than renderedSeq
    camerawait::Result waitGate(uint32_t renderedSeq, float timeoutMs, float& waitedMs);
    // How a frame that wanted a newer camera went: the time the GPU stood still for it, and how late the camera was
    // for the GPU (negative: early)
    void recordGate(camerawait::Result result, float stalledMs, bool automatic, float latenessMs);
    void noteWanted();
    // Since the newest camera came
    float newestAgeMs() const;

    // How much earlier the game should start its frames so that the camera of the next frame is there when a frame is
    // presented, for a frame pacer that can do that (LatencyFleX 2). Follows how late the cameras came for the
    // presents that wanted them, 0 while no present wants one
    uint64_t frameLeadNs();
    float frameLeadMs() const { return leadMs.load(); }
};
