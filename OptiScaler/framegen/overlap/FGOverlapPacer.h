#pragma once

#include <d3d12.h>

#include <cstdint>

// Pacing for the FG overlap, independent of the low latency tech. Once a host releases the game's next frame early,
// the game's CPU can queue a whole frame ahead of the GPU. Rule: before the game starts submitting frame N + 1, the
// GPU must be done with the game's frame N - 1 (not N: waiting for N, after input was read, added about 10 ms of
// latency in testing). The wait is on the CPU, bounded, in the present path (before the next frame's sleep and input
// sampling), common to the three hosts, never inside a lock, never able to deadlock. With a limiter that keeps the
// queue empty already (Reflex, Anti-Lag 2, XeLL, LatencyFleX, the fps limiter) it costs nothing: frame N - 1 is done
// by then.
//
// Not armed, it does nothing at all: no fence, no Signal, no wait. Hosts arm it with ReleasedEarly; it disarms itself
// after frames without an early release.
//
// Stats (how often it waited, average, longest) are logged about every 600 frames while armed.
class FGOverlapPacer
{
  public:
    // A host let the game's queue run its next frame before the set's last generated frame was done. Any thread,
    // lock free. gameQueue: the game's queue that was released, alive during the call (the pacer takes a reference),
    // may be null when the host doesn't know it.
    static void ReleasedEarly(ID3D12CommandQueue* gameQueue);

    // Present path of the game's frame N, on the thread that presents it, once the frame's work and its present are
    // submitted to gameQueue (the queue the swapchain presents on), before the game can sample input for frame N + 1.
    // Holding no lock of OptiScaler's that the GPU or another thread's present needs. While armed: waits, with a
    // bounded timeout, until the GPU finished frame N - 1 of gameQueue. Null gameQueue: nothing.
    static void OnPresent(ID3D12CommandQueue* gameQueue);

    // The same for a present path that doesn't know the swapchain's queue: the game's
    // Streamline (FG Input DLSSG via Nvngx) at the game's present end marker. Paces the queues hosts named in
    // ReleasedEarly; a release without a queue waits for the next OnPresent that names one.
    static void OnPresent();

    // The fences the pacer signals on the game's queue, for queue hooks that watch the
    // game's Signal calls (FGOverlapStreamlineHost_Dx12): they aren't the game's or Streamline's. Any thread, lock
    // free.
    static bool OwnsFence(ID3D12Fence* fence);

    struct Stats
    {
        uint64_t frames = 0;   // presents while armed
        uint64_t waits = 0;    // of them, the ones that waited
        uint64_t timeouts = 0; // waits that hit the timeout
        double averageWaitMs = 0.0;
        double maxWaitMs = 0.0;
    };

    // Since the last time they were logged, for the menu. Any thread.
    static Stats GetStats();

    // Drops the fences made on the device
    static void DeviceDestroyed(IUnknown* device);

    // For the menu: sets are being released early but no present paces them. The game's Streamline (FG Input DLSSG
    // via Nvngx) paces at its present end marker, which is only hooked when the overlap was on as the game loaded
    // Streamline: the game has to be restarted. Any thread.
    static bool Unpaced();

    // The last D3D12 frame generation feature was released (FGOverlapCore_Dx12::FeatureReleased): disarms every queue
    // and drops the references to the game's queues and their fences, which would keep the game's device alive. A host
    // that releases a queue early again arms it again.
    static void Forget();
};
