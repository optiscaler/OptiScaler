// Waiting in the present path for a camera newer than the rendered frame's, see CameraLatch::waitForNewer.
//
// A game thread camera (Unreal's camera cache, read by UeCamera) runs about one frame ahead of the rendered frames:
// the game thread updates the camera of frame N+1 at about the time the render / RHI thread presents frame N, so
// whether it is there when the warp of frame N is recorded is a race. Waiting a fraction of a frame for it turns the
// race into "nearly always". The wait is bounded by a timeout, and it is given up for a while when it keeps timing
// out (the game thread is far behind, e.g. CPU bound), so frames aren't held back for nothing.
//
// Only the standard library.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace camerawait
{

// Sequence numbers wrap around, 0 is "none"
inline bool Newer(uint32_t seq, uint32_t than) { return seq != 0 && static_cast<int32_t>(seq - than) > 0; }

// The number after seq, 0 is skipped when they wrap around
inline uint32_t Next(uint32_t seq) { return seq + 1 != 0 ? seq + 1 : 1; }

// Monotonic clock in microseconds
inline int64_t NowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

enum class Result : uint8_t
{
    Newer,     // a newer camera is there, it was already or came in time
    Timeout,   // none came in time
    Cancelled, // shutdown, a swapchain change or the source stopped
};

// Wakes the threads that wait for a newer camera. Every published camera and every cancel notifies them
class Signal
{
    std::mutex _mutex;
    std::condition_variable _cv;
    uint32_t _newest = 0;
    uint32_t _cancels = 0;
    int _waiters = 0;

  public:
    void Published(uint32_t seq)
    {
        bool notify;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _newest = seq;
            notify = _waiters > 0;
        }

        if (notify)
            _cv.notify_all();
    }

    // Ends the waits that are in progress right away, later waits are not affected
    void Cancel()
    {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _cancels++;
        }

        _cv.notify_all();
    }

    int Waiters()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _waiters;
    }

    Result WaitForNewer(uint32_t rendered, std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(_mutex);

        if (Newer(_newest, rendered))
            return Result::Newer;

        const uint32_t cancels = _cancels;
        _waiters++;

        // The predicate is checked again after every wake up, spurious ones included
        const bool woken =
            _cv.wait_until(lock, deadline, [&] { return Newer(_newest, rendered) || _cancels != cancels; });
        _waiters--;

        if (Newer(_newest, rendered))
            return Result::Newer;

        return woken ? Result::Cancelled : Result::Timeout;
    }
};

// When the present path waits and for how long, from how the earlier waits went
class Policy
{
  public:
    float maxMs = 6.0f;          // longest automatic timeout
    float intervalShare = 0.35f; // automatic timeout as a share of the interval between the source's cameras
    float rate = 0.05f;          // of the averages below, per frame that wanted a newer camera
    float suspendShare = 0.7f;   // timing out this often suspends the waits
    float budgetShare = 0.2f;    // average wait the automatic timeout may cost, as a share of the interval
    float paceShare = 0.1f;      // timing out more often than this, the automatic timeout grows again
    double suspendSeconds = 2.0, suspendMaxSeconds = 32.0; // doubles with every suspension in a row

    // configMs: < 0 automatic, 0 off, > 0 fixed. intervalMs: between the source's cameras, 0 = not known
    float TimeoutMs(float configMs, float intervalMs) const
    {
        if (configMs >= 0.0f)
            return configMs;

        if (!(intervalMs > 0.0f))
            return 0.0f;

        // A present that waits makes the interval longer, the shortest one seen lately is the frame time without waits
        const float base = _baseIntervalMs > 0.0f ? std::min(_baseIntervalMs, intervalMs) : intervalMs;

        return std::min(intervalShare * base, maxMs) * _scale;
    }

    // With the automatic timeout, after every recorded frame: waiting costs frame rate when the game thread starts
    // its frames just in time (low latency pacing), so the timeout shrinks while the average wait is over the budget.
    // Only while the waits still get their camera: a timeout shorter than the camera takes gives every frame the wait
    // and none the camera, so it grows back as soon as they start timing out
    void Pace(float intervalMs)
    {
        if (!(intervalMs > 0.0f))
            return;

        _baseIntervalMs = _baseIntervalMs > 0.0f ? std::min(intervalMs, _baseIntervalMs * 1.001f) : intervalMs;

        if (_timeoutShare > paceShare)
            _scale = std::min(_scale * 1.05f, 1.0f);
        else if (_waitedMs > budgetShare * _baseIntervalMs)
            _scale = std::max(_scale * 0.97f, 0.05f);
        else
            _scale = std::min(_scale * 1.01f, 1.0f);
    }

    bool Suspended(double now) const { return now < _suspendedUntil; }

    // A frame that wanted a newer camera: whether it got one and how long it waited
    void Record(Result result, float waitedMs, double now)
    {
        if (result == Result::Cancelled)
            return;

        const float timedOut = result == Result::Timeout ? 1.0f : 0.0f;
        _timeoutShare += (timedOut - _timeoutShare) * rate;
        _waitedMs += (waitedMs - _waitedMs) * rate;
        _frames++;

        // Enough frames since the last decision for the average to mean something. A shortened timeout says nothing
        // about how far behind the game thread is
        if (_frames < static_cast<uint32_t>(1.0f / rate) || _timeoutShare < suspendShare || _scale < 0.99f)
        {
            if (_timeoutShare < 0.5f * suspendShare)
                _suspensions = 0;

            return;
        }

        // The game thread is far behind: no waiting for a while, then the next try starts from a neutral average
        _suspendedUntil = now + std::min(suspendSeconds * double(1u << std::min(_suspensions, 8u)), suspendMaxSeconds);
        _suspensions++;
        _timeoutShare = 0.5f * suspendShare;
        _frames = 0;
    }

    float TimeoutShare() const { return _timeoutShare; } // of the frames that wanted a newer camera
    float WaitedMs() const { return _waitedMs; }         // average time waited, 0 for frames that had one right away
    uint32_t Suspensions() const { return _suspensions; }

  private:
    float _timeoutShare = 0.0f;
    float _waitedMs = 0.0f;
    float _baseIntervalMs = 0.0f;
    float _scale = 1.0f; // of the automatic timeout
    uint32_t _frames = 0;
    uint32_t _suspensions = 0;
    double _suspendedUntil = 0.0;
};

} // namespace camerawait
