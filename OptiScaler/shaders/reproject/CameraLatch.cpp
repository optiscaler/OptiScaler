#include "pch.h"
#include "CameraLatch.h"
#include "Reproject.h"

#include <intrin.h>

void CameraLatch::writeSlot(void* sink, uint32_t slot)
{
    ReprojectionLiveCamera camera {};
    camera.Position = { latest.position[0], latest.position[1], latest.position[2] };
    camera.Seq = latestSeq.load(std::memory_order_relaxed);
    camera.Right = { latest.right[0], latest.right[1], latest.right[2], 0.0f };
    camera.Up = { latest.up[0], latest.up[1], latest.up[2], 0.0f };
    camera.Forward = { latest.forward[0], latest.forward[1], latest.forward[2], 0.0f };

    auto target = reinterpret_cast<volatile uint32_t*>(
        static_cast<char*>(sink) + offsetof(ReprojectionLiveInput, Camera) + slot * sizeof(ReprojectionLiveCamera));
    auto source = reinterpret_cast<const uint32_t*>(&camera);

    for (size_t i = 0; i < sizeof(ReprojectionLiveCamera) / sizeof(uint32_t); i++)
        target[i] = source[i];
}

void CameraLatch::markLive()
{
    const int64_t now = camerawait::NowUs();
    const int64_t previous = liveAtUs.exchange(now);

    // Pauses (a menu, loading) are not the interval
    const float intervalMs = float(now - previous) * 0.001f;

    if (previous != 0 && intervalMs > 0.0f && intervalMs < 250.0f)
    {
        const float average = liveIntervalMs.load();
        liveIntervalMs.store(average > 0.0f ? average + (intervalMs - average) * 0.1f : intervalMs);
    }
}

bool CameraLatch::liveSource() const
{
    const int64_t at = liveAtUs.load();

    if (at == 0)
        return false;

    const float ageMs = float(camerawait::NowUs() - at) * 0.001f;
    return ageMs < std::max(100.0f, 3.0f * liveIntervalMs.load());
}

void CameraLatch::endLive()
{
    liveAtUs.store(0);
    liveIntervalMs.store(0.0f);
    signal.Cancel();
}

void CameraLatch::recordLateness(float latenessMs)
{
    // The camera should be there a little before the present, a few come later than the average
    constexpr float marginMs = 1.0f;
    constexpr float maxLeadMs = 8.0f;

    const float limit = std::min(maxLeadMs, 0.5f * liveIntervalMs.load());
    leadMs.store(std::clamp(leadMs.load() + 0.05f * (latenessMs + marginMs), 0.0f, std::max(limit, 0.0f)));
}

uint64_t CameraLatch::frameLeadNs()
{
    // Not wanted for a while (the warp follows the mouse, or nothing is warped): no reason to queue frames
    if (!liveSource() || camerawait::NowUs() - wantedAtUs.load() > 500'000)
    {
        leadMs.store(0.0f);
        return 0;
    }

    return uint64_t(leadMs.load() * 1e6f);
}

bool CameraLatch::waitForNewer(uint32_t renderedSeq, float timeoutMs)
{
    if (renderedSeq == 0)
        return false;

    if (camerawait::Newer(newestSeq(), renderedSeq))
    {
        if (liveSource())
        {
            const int64_t nowUs = camerawait::NowUs();
            wantedAtUs.store(nowUs);
            pendingAtUs.store(0);
            recordLateness(std::max(-float(nowUs - newestAtUs.load()) * 0.001f, -4.0f));

            std::lock_guard<std::mutex> lock(policyMutex);
            policy.Record(camerawait::Result::Newer, 0.0f, double(camerawait::NowUs()) * 1e-6);

            if (timeoutMs < 0.0f)
                policy.Pace(liveIntervalMs.load());
        }

        return true;
    }

    if (!liveSource())
        return false;

    const auto start = std::chrono::steady_clock::now();
    const int64_t nowUs = camerawait::NowUs();
    const double now = double(nowUs) * 1e-6;
    float timeout;

    // Measured from here by the camera that comes next, whether or not this present waits for it
    wantedAtUs.store(nowUs);
    pendingSeq.store(renderedSeq);
    pendingAtUs.store(nowUs);

    {
        std::lock_guard<std::mutex> lock(policyMutex);
        timeout = policy.Suspended(now) ? 0.0f : policy.TimeoutMs(timeoutMs, liveIntervalMs.load());
    }

    lastTimeoutMs.store(timeout);

    if (!(timeout > 0.0f))
        return false;

    const auto deadline = start + std::chrono::microseconds(int64_t(timeout * 1000.0f));
    const auto result = signal.WaitForNewer(renderedSeq, deadline);
    const float waitedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();

    {
        std::lock_guard<std::mutex> lock(policyMutex);
        policy.Record(result, waitedMs, now);

        if (timeoutMs < 0.0f)
            policy.Pace(liveIntervalMs.load());
    }

    return result == camerawait::Result::Newer;
}

void CameraLatch::setGate(std::function<void(uint64_t)> signal)
{
    std::lock_guard<std::mutex> lock(mutex);
    gateSignal = std::move(signal);

    if (gateSignal)
        gateSignal(publishCount);
}

void CameraLatch::clearGate()
{
    std::lock_guard<std::mutex> lock(mutex);
    gateSignal = nullptr;
}

uint64_t CameraLatch::gateValueAfter(uint32_t renderedSeq)
{
    std::lock_guard<std::mutex> lock(mutex);

    // The count renderedSeq had, sequence numbers and counts go up together
    const int64_t behind = static_cast<int32_t>(latestSeq.load(std::memory_order_relaxed) - renderedSeq);
    return uint64_t(std::max<int64_t>(int64_t(publishCount) - behind, 0)) + 1;
}

void CameraLatch::signalGate(uint64_t atLeast)
{
    std::lock_guard<std::mutex> lock(mutex);

    // A lower value than the last one would hold back a wait that was through already
    if (gateSignal && atLeast > publishCount)
    {
        publishCount = atLeast;
        gateSignal(publishCount);
    }
}

float CameraLatch::gateTimeoutMs(float configuredMs)
{
    std::lock_guard<std::mutex> lock(policyMutex);
    const float timeout = policy.Suspended(double(camerawait::NowUs()) * 1e-6)
                              ? 0.0f
                              : policy.TimeoutMs(configuredMs, liveIntervalMs.load());
    lastTimeoutMs.store(timeout);
    return timeout;
}

camerawait::Result CameraLatch::waitGate(uint32_t renderedSeq, float timeoutMs, float& waitedMs)
{
    const auto start = std::chrono::steady_clock::now();
    const auto result =
        signal.WaitForNewer(renderedSeq, start + std::chrono::microseconds(int64_t(timeoutMs * 1000.0f)));

    waitedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    return result;
}

void CameraLatch::recordGate(camerawait::Result result, float stalledMs, bool automatic, float latenessMs)
{
    if (result == camerawait::Result::Cancelled)
        return;

    {
        std::lock_guard<std::mutex> lock(policyMutex);
        policy.Record(result, stalledMs, double(camerawait::NowUs()) * 1e-6);

        if (automatic)
            policy.Pace(liveIntervalMs.load());
    }

    recordLateness(std::max(latenessMs, -4.0f));
}

void CameraLatch::noteWanted() { wantedAtUs.store(camerawait::NowUs()); }

float CameraLatch::newestAgeMs() const { return float(camerawait::NowUs() - newestAtUs.load()) * 0.001f; }

CameraLatch::WaitStats CameraLatch::waitStats()
{
    WaitStats stats;
    stats.live = liveSource();
    stats.intervalMs = liveIntervalMs.load();
    stats.timeoutMs = lastTimeoutMs.load();

    std::lock_guard<std::mutex> lock(policyMutex);
    stats.suspended = policy.Suspended(double(camerawait::NowUs()) * 1e-6);
    stats.waitedMs = policy.WaitedMs();
    stats.timeoutShare = policy.TimeoutShare();
    stats.suspensions = policy.Suspensions();
    return stats;
}

void CameraLatch::rememberRendered(const float position[3], const float forward[3], const float warpPosition[3],
                                   uint32_t seq)
{
    std::lock_guard<std::mutex> lock(renderedMutex);

    auto& entry = rendered[renderedNext];
    std::memcpy(entry.position, position, sizeof(entry.position));
    std::memcpy(entry.forward, forward, sizeof(entry.forward));
    std::memcpy(entry.warpPosition, warpPosition, sizeof(entry.warpPosition));
    entry.seq = seq;

    renderedNext = (renderedNext + 1) % RenderedCount;
}

uint32_t CameraLatch::renderedSeq(const float position[3], const float forward[3], float warpPosition[3])
{
    std::lock_guard<std::mutex> lock(renderedMutex);

    const RenderedCamera* found = nullptr;

    // Newest first, a camera that stood still has the same values in several frames. One with a number is preferred
    for (uint32_t i = 1; i <= RenderedCount; i++)
    {
        const auto& entry = rendered[(renderedNext + RenderedCount - i) % RenderedCount];

        if (std::memcmp(entry.position, position, sizeof(entry.position)) != 0 ||
            std::memcmp(entry.forward, forward, sizeof(entry.forward)) != 0)
            continue;

        if (found == nullptr || entry.seq != 0)
            found = &entry;

        if (entry.seq != 0)
            break;
    }

    if (found == nullptr)
        return 0;

    std::memcpy(warpPosition, found->warpPosition, sizeof(found->warpPosition));
    return found->seq;
}

uint32_t CameraLatch::publish(const float position[3], const float right[3], const float up[3], const float forward[3],
                              bool live)
{
    Camera camera {};
    std::memcpy(camera.position, position, sizeof(camera.position));
    std::memcpy(camera.right, right, sizeof(camera.right));
    std::memcpy(camera.up, up, sizeof(camera.up));
    std::memcpy(camera.forward, forward, sizeof(camera.forward));

    if (live)
        markLive();

    std::lock_guard<std::mutex> lock(mutex);

    uint32_t seq = latestSeq.load(std::memory_order_relaxed);

    if (seq != 0 && std::memcmp(&camera, &latest, sizeof(Camera)) == 0)
        return seq;

    // Wraps around, the latch pass only looks at the difference of two numbers
    seq = camerawait::Next(seq);

    latest = camera;
    latestSeq.store(seq, std::memory_order_release);
    publishCount++;

    if (live)
    {
        const int64_t nowUs = camerawait::NowUs();
        newestAtUs.store(nowUs);

        if (const int64_t pending = pendingAtUs.load(); pending != 0 && camerawait::Newer(seq, pendingSeq.load()))
        {
            pendingAtUs.store(0);

            // Longer than that is a pause, not a late camera
            if (const float latenessMs = float(nowUs - pending) * 0.001f; latenessMs < 50.0f)
                recordLateness(latenessMs);
        }
    }

    const uint32_t slot = 1 - activeSlot;

    for (auto sink : sinks)
        writeSlot(sink, slot);

    // The camera has to reach memory before the slot index that makes it visible
    _mm_sfence();

    for (auto sink : sinks)
        *reinterpret_cast<volatile uint32_t*>(static_cast<char*>(sink) + offsetof(ReprojectionLiveInput, CameraSlot)) =
            slot;

    _mm_sfence();

    activeSlot = slot;

    // After the sinks, a waiting present records its warp with this camera in place and a waiting GPU reads it
    signal.Published(seq);

    if (gateSignal)
        gateSignal(publishCount);
    return seq;
}

void CameraLatch::registerSink(void* sink)
{
    if (sink == nullptr)
        return;

    std::lock_guard<std::mutex> lock(mutex);

    sinks.push_back(sink);

    if (latestSeq.load(std::memory_order_relaxed) == 0)
        return;

    writeSlot(sink, activeSlot);
    _mm_sfence();

    *reinterpret_cast<volatile uint32_t*>(static_cast<char*>(sink) + offsetof(ReprojectionLiveInput, CameraSlot)) =
        activeSlot;

    _mm_sfence();
}

void CameraLatch::unregisterSink(void* sink)
{
    std::lock_guard<std::mutex> lock(mutex);
    std::erase(sinks, sink);
}
