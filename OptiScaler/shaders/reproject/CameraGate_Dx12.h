#pragma once

#include "SysUtils.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include <d3d12.h>

// Holds the GPU queue back until the camera of the next frame is there, in place of holding the present back on the
// CPU (CameraLatch::waitForNewer). The latch pass reads the camera when the GPU runs it, so the camera only has to
// come before the GPU gets to the warp: while the GPU is still busy with the frame the wait costs nothing.
//
// Every camera the latch gets signals a fence with its count. A present that wants the next camera makes the queue
// wait for that count, a thread lets the queue go on when the camera doesn't come within the timeout, counted from
// when the GPU got to the wait.
class CameraGate_Dx12
{
    struct Job
    {
        uint64_t reached = 0; // value of _reached the queue signals right before it waits
        uint64_t target = 0;  // value of _gate the queue waits for
        uint32_t renderedSeq = 0;
        float timeoutMs = 0.0f;
        bool automatic = false; // the timeout wasn't configured
    };

    ID3D12Fence* _gate = nullptr;
    ID3D12Fence* _reached = nullptr;
    HANDLE _reachedEvent = nullptr;
    uint64_t _reachedValue = 0;

    std::mutex _mutex;
    std::condition_variable _cv;
    std::deque<Job> _jobs;
    bool _stop = false;
    std::thread _thread;

    static inline std::atomic<bool> _processExiting = false;

    void Run();
    void Finish(const Job& job);

  public:
    // The process is exiting: the other threads are gone, maybe in the middle of holding a lock, and so may the
    // device be. A gate that is destroyed after this leaves everything as it is
    static void OnProcessExit() { _processExiting.store(true); }

    explicit CameraGate_Dx12(ID3D12Device* device);
    ~CameraGate_Dx12();

    bool IsInit() const { return _gate != nullptr && _reached != nullptr && _reachedEvent != nullptr; }

    // Before the warp of a frame is executed on queue. True when the queue waits for the camera after renderedSeq,
    // false when that one is there already or isn't waited for. configuredMs: < 0 automatic, 0 off, > 0 fixed
    bool Hold(ID3D12CommandQueue* queue, uint32_t renderedSeq, float configuredMs);
};
