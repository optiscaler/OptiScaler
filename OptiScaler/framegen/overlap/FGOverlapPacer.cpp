#include "pch.h"
#include "FGOverlapPacer.h"

#include <misc/DeferredRelease.h>

#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// Where OnPresent is called (the call sites say why there):
// - Game's Streamline (FG Input DLSSG via Nvngx): hooks/Streamline_Hooks.cpp, the game's present end marker. Streamline
//   presents the real and generated frames from its own present thread, so OptiScaler's wrapped swapchain is the wrong
//   thread and sees several presents per game frame; the marker comes once per frame on the thread that called
//   Present, after Streamline queued the frame's fence wait on the game's queue and before the game's sleep and
//   input sampling for the next frame.
// - OptiScaler's Streamline (FG Output DLSSG): hooks/FG_Hooks.cpp FGPresent, right after Streamline's present (and
//   OptiScaler's own present end marker), before OptiScaler's Reflex sleep for the next frame and its FPS limiter.
// - Flip Meter: its own present path (framegen/flipmeter/).
//
// The wait: at the present of frame N the game's queue signals a fence of the pacer after everything the game queued
// so far (frame N, and the hosts' wait for the release of its set), then the thread waits until the value signalled at
// frame N - 1's present completed. So the game can have at most frame N queued while it prepares frame N + 1. Waiting
// for N itself would put a whole GPU frame between input and the start of the next frame (in testing
// about 10 ms more latency with LatencyFleX 2). With Reflex, Anti-Lag 2, XeLL, LatencyFleX or the FPS limiter the
// queue is kept empty already and frame N - 1 is long done: one Signal and one GetCompletedValue per frame, no wait.
//
// The fence is signalled on, and waited for, the queue the host released, whatever queue the present path names: the
// flip meter releases FlipMeterFG's game queue and presents with its swapchain's, which SetCommandQueue can make
// differ. The present's queue only takes releases that came without one. Where the host already waited for frame N - 1
// (the flip meter at a constant frame rate) the fast path finds it done. Locks: only the pacer's own, never one of
// OptiScaler's taken around them (the flip meter calls in with FG->Mutex held, nothing here takes it).
//
// It never waits for more than TimeoutMs, never holds a lock while waiting, and does nothing at all until a host calls
// ReleasedEarly: then the released queue is held (a reference from ReleasedEarly on) and armed (a fence on its device)
// until DisarmAfter presents go by without an early release, or the last frame generation feature is released (Forget).

namespace
{
// Past it the game goes on as without the pacing
constexpr DWORD TimeoutMs = 100;
// Presents without an early release of the queue's sets before the pacing lets go of it
constexpr uint32_t DisarmAfter = 8;
// Timeouts in a row after which a queue only signals until the GPU caught up with it, a stuck GPU costs a frame no
// more than this many times
constexpr uint32_t TimeoutsToPause = 3;
constexpr uint64_t StatsFrames = 600;
constexpr uint32_t InfoStateChanges = 16;

// The queues hosts released early and how often, lock free for ReleasedEarly. A slot holds a reference to its queue,
// taken in ReleasedEarly while the host still uses the queue, so the queue lives until Pace arms it at the next
// present. The slot is emptied, and the reference dropped, under pacedMutex when the queue is disarmed or forgotten.
constexpr size_t MaxQueues = 8;

struct Released
{
    std::atomic<ID3D12CommandQueue*> queue = nullptr; // Referenced
    std::atomic<IUnknown*> device = nullptr;          // The queue's, not referenced, for DeviceDestroyed
    std::atomic_uint64_t count = 0;
};

Released released[MaxQueues];
std::atomic_uint64_t unnamedReleases = 0; // ReleasedEarly without a queue, the next OnPresent's queue takes them
std::atomic_uint64_t totalReleases = 0;
std::atomic_uint64_t totalSeen = 0; // totalReleases at the last present that looked at them
std::atomic_uint32_t armedQueues = 0;
// Releases since the last present that called the pacer: hosts release, but no present path paces
std::atomic_uint64_t releasesSincePresent = 0;
constexpr uint64_t ReleasesWithoutPresent = 240;

std::atomic<ID3D12Fence*> ownFences[MaxQueues] {};

struct Paced
{
    ID3D12CommandQueue* key = nullptr; // released[].queue
    ComPtr<ID3D12CommandQueue> queue;  // Held while armed
    ComPtr<ID3D12Fence> fence;         // While armed
    IUnknown* device = nullptr;        // The queue's, not referenced, for DeviceDestroyed
    uint64_t value = 0;                // Last signalled
    uint64_t seen = 0;                 // released[].count at the last present
    uint32_t presentsWithoutRelease = 0;
    uint32_t timeoutsInRow = 0;
    bool armed = false;
    bool signalledLast = false; // The previous present signalled value
};

// A dropped fence can still have a Signal queued, it lives until that one completed
struct Retired
{
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    IUnknown* device = nullptr;
};

std::mutex pacedMutex;
std::vector<Paced> paced;
std::vector<Retired> retired;
uint32_t stateChanges = 0;
bool unnamedWarned = false;
bool slotsWarned = false;

struct Accumulated
{
    uint64_t frames = 0;
    uint64_t waits = 0;
    uint64_t timeouts = 0;
    double totalMs = 0.0;
    double maxMs = 0.0;
};

std::mutex statsMutex;
Accumulated accumulated;

// queue is alive: its host or present path uses it right now
bool Register(ID3D12CommandQueue* queue)
{
    for (auto& slot : released)
    {
        if (slot.queue.load(std::memory_order_acquire) == queue)
        {
            slot.count.fetch_add(1, std::memory_order_release);
            return true;
        }
    }

    ID3D12Device* device = nullptr;

    if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
        device->Release();

    // The slot's reference, there before the slot shows the queue
    queue->AddRef();

    for (auto& slot : released)
    {
        ID3D12CommandQueue* expected = nullptr;

        if (slot.queue.compare_exchange_strong(expected, queue, std::memory_order_acq_rel))
        {
            slot.device.store(device, std::memory_order_release);
            slot.count.fetch_add(1, std::memory_order_release);
            return true;
        }

        if (expected == queue)
        {
            queue->Release();
            slot.count.fetch_add(1, std::memory_order_release);
            return true;
        }
    }

    queue->Release();
    return false;
}

// Under pacedMutex. Drops the slot's reference; a release counted into it meanwhile is lost, the next one registers
// the queue again. Not under the lock: the last reference of the queue can take the device with it, and its destruction
// calls DeviceDestroyed, which takes the lock.
void ClearSlot(Released& slot)
{
    slot.device.store(nullptr, std::memory_order_release);
    slot.count.store(0, std::memory_order_release);

    if (auto queue = slot.queue.exchange(nullptr, std::memory_order_acq_rel); queue != nullptr)
        DeferredRelease::Enqueue([queue]() { queue->Release(); });
}

void AddOwnFence(ID3D12Fence* fence)
{
    for (auto& own : ownFences)
    {
        ID3D12Fence* expected = nullptr;

        if (own.compare_exchange_strong(expected, fence, std::memory_order_acq_rel))
            return;
    }
}

void RemoveOwnFence(ID3D12Fence* fence)
{
    for (auto& own : ownFences)
    {
        ID3D12Fence* expected = fence;
        own.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }
}

// Under pacedMutex
void LogState(const std::string& text)
{
    if (stateChanges < InfoStateChanges)
    {
        stateChanges++;
        LOG_INFO("FG overlap pacing: {}", text);
    }
    else
    {
        LOG_DEBUG("FG overlap pacing: {}", text);
    }
}

// Under pacedMutex. The queue's slot holds a reference to it.
bool Arm(Paced& p)
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;

    if (FAILED(p.key->GetDevice(IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        LogState(std::format("can't make a fence for queue {:X}, its frames aren't paced", (size_t) p.key));
        return false;
    }

    p.queue = p.key;
    p.fence = fence;
    p.device = device.Get();
    p.value = 0;
    p.signalledLast = false;
    p.timeoutsInRow = 0;
    p.armed = true;
    AddOwnFence(fence.Get());

    LogState(std::format("on for queue {:X}: at each present it waits until the GPU finished the frame before",
                         (size_t) p.key));
    return true;
}

// Under pacedMutex
void Disarm(Paced& p, const char* why)
{
    if (!p.armed)
        return;

    RemoveOwnFence(p.fence.Get());

    if (p.value != 0)
        retired.push_back({ p.fence, p.value, p.device });

    p.fence.Reset();
    p.queue.Reset();
    p.armed = false;
    p.signalledLast = false;

    LogState(std::format("off for queue {:X}, {}", (size_t) p.key, why));
}

struct ThreadEvent
{
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    ~ThreadEvent()
    {
        if (handle != nullptr)
            CloseHandle(handle);
    }
};

// false when it gave up after TimeoutMs
bool WaitFor(ID3D12Fence* fence, uint64_t value, double& waitedMs)
{
    thread_local ThreadEvent event;

    const auto begin = std::chrono::steady_clock::now();
    auto elapsed = [&]
    { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count(); };

    bool reached = true;

    // UINT64_MAX once the device is removed. The event resets itself, a late completion of an earlier wait only takes
    // the loop round once more.
    while (fence->GetCompletedValue() < value)
    {
        const double left = TimeoutMs - elapsed();

        if (left <= 0.0)
        {
            reached = false;
            break;
        }

        if (event.handle == nullptr || FAILED(fence->SetEventOnCompletion(value, event.handle)))
            break;

        WaitForSingleObject(event.handle, (DWORD) left + 1);
    }

    waitedMs = elapsed();
    return reached;
}

void Pace()
{
    if (releasesSincePresent.load(std::memory_order_relaxed) != 0)
        releasesSincePresent.store(0, std::memory_order_relaxed);

    // Nothing released since the last look and nothing armed: what every present costs without the overlap
    if (armedQueues.load(std::memory_order_acquire) == 0 &&
        totalReleases.load(std::memory_order_acquire) == totalSeen.load(std::memory_order_relaxed))
    {
        return;
    }

    struct Wait
    {
        ComPtr<ID3D12Fence> fence;
        uint64_t value = 0;
        ID3D12CommandQueue* key = nullptr;
    };

    Wait waits[MaxQueues];
    size_t waitCount = 0;

    {
        std::scoped_lock lock(pacedMutex);
        totalSeen.store(totalReleases.load(std::memory_order_acquire), std::memory_order_relaxed);

        std::erase_if(retired, [](const Retired& r) { return r.fence->GetCompletedValue() >= r.value; });

        uint32_t armed = 0;

        for (auto& slot : released)
        {
            auto key = slot.queue.load(std::memory_order_acquire);

            if (key == nullptr)
                continue;

            auto count = slot.count.load(std::memory_order_acquire);
            auto it = std::find_if(paced.begin(), paced.end(), [key](const Paced& p) { return p.key == key; });

            if (it == paced.end())
                it = paced.insert(paced.end(), Paced { .key = key });

            auto& p = *it;

            // The queue goes with its slot, a queue at the same address later is a new one
            const auto forget = [&](const char* why)
            {
                Disarm(p, why);
                paced.erase(it);
                ClearSlot(slot);
            };

            if (count != p.seen)
            {
                p.seen = count;
                p.presentsWithoutRelease = 0;

                if (!p.armed && !Arm(p))
                {
                    forget("");
                    continue;
                }
            }
            else if (++p.presentsWithoutRelease > DisarmAfter)
            {
                forget(std::format("no set was released early in its last {} presents", DisarmAfter).c_str());
                continue;
            }

            if (!p.armed)
                continue;

            // After everything the game queued for this frame
            if (FAILED(p.queue->Signal(p.fence.Get(), p.value + 1)))
            {
                forget("the fence couldn't be signalled");
                continue;
            }

            p.value++;
            armed++;

            // The first present after arming only signals
            if (!std::exchange(p.signalledLast, true))
                continue;

            const uint64_t target = p.value - 1;

            // The GPU didn't get there in time several frames in a row: only signal until it caught up
            if (p.timeoutsInRow >= TimeoutsToPause)
            {
                if (p.fence->GetCompletedValue() < target)
                    continue;

                p.timeoutsInRow = 0;
            }

            waits[waitCount++] = { p.fence, target, key };
        }

        armedQueues.store(armed, std::memory_order_release);
    }

    for (size_t i = 0; i < waitCount; i++)
    {
        auto& wait = waits[i];

        // The frame before is done: a limiter keeps the queue empty, nothing to wait for
        bool ahead = wait.fence->GetCompletedValue() < wait.value;
        double waitedMs = 0.0;
        bool reached = !ahead || WaitFor(wait.fence.Get(), wait.value, waitedMs);

        {
            std::scoped_lock lock(pacedMutex);

            if (auto it = std::find_if(paced.begin(), paced.end(), [&](const Paced& p) { return p.key == wait.key; });
                it != paced.end())
            {
                it->timeoutsInRow = reached ? 0 : it->timeoutsInRow + 1;

                if (it->timeoutsInRow == TimeoutsToPause)
                {
                    LogState(std::format("queue {:X} timed out {} times in a row, it waits again once the GPU caught "
                                         "up with it",
                                         (size_t) wait.key, TimeoutsToPause));
                }
            }
        }

        std::scoped_lock lock(statsMutex);
        auto& a = accumulated;
        a.frames++;

        if (ahead)
        {
            a.waits++;
            a.totalMs += waitedMs;
            a.maxMs = std::max(a.maxMs, waitedMs);
        }

        if (!reached)
            a.timeouts++;

        if (a.frames >= StatsFrames)
        {
            LOG_INFO("FG overlap pacing: over {} frames the game was a whole frame ahead of the GPU in {}, it waited "
                     "{:.2f} ms on average when it was (at most {:.2f} ms), {} waits cut at {} ms",
                     a.frames, a.waits, a.waits != 0 ? a.totalMs / a.waits : 0.0, a.maxMs, a.timeouts, TimeoutMs);
            a = {};
        }
    }
}
} // namespace

void FGOverlapPacer::ReleasedEarly(ID3D12CommandQueue* gameQueue)
{
    if (gameQueue == nullptr || !Register(gameQueue))
        unnamedReleases.fetch_add(1, std::memory_order_release);

    totalReleases.fetch_add(1, std::memory_order_release);

    // Once, the game's Streamline paces at its present end marker, which is only hooked when the overlap was on as the
    // game loaded Streamline
    if (releasesSincePresent.fetch_add(1, std::memory_order_relaxed) + 1 == ReleasesWithoutPresent)
    {
        LOG_WARN("FG overlap pacing: {} sets were released early without a present that paces them; with FG Input "
                 "DLSSG via Nvngx turn the overlap on before the game starts",
                 ReleasesWithoutPresent);
    }
}

bool FGOverlapPacer::Unpaced()
{
    return releasesSincePresent.load(std::memory_order_relaxed) >= ReleasesWithoutPresent;
}

void FGOverlapPacer::OnPresent(ID3D12CommandQueue* gameQueue)
{
    if (gameQueue == nullptr)
        return;

    // A release without a queue (or with every slot taken) is the present queue's
    if (unnamedReleases.load(std::memory_order_acquire) != 0 && unnamedReleases.exchange(0) != 0 &&
        !Register(gameQueue))
    {
        std::scoped_lock lock(pacedMutex);

        if (!std::exchange(slotsWarned, true))
            LOG_WARN("FG overlap pacing: more than {} game queues were released, queue {:X} isn't paced", MaxQueues,
                     (size_t) gameQueue);
    }

    Pace();
}

void FGOverlapPacer::OnPresent()
{
    if (unnamedReleases.load(std::memory_order_acquire) != 0)
    {
        std::scoped_lock lock(pacedMutex);

        if (!std::exchange(unnamedWarned, true))
            LOG_WARN("FG overlap pacing: a host released the game's queue without naming it, this present path "
                     "doesn't know it either: those frames aren't paced");
    }

    Pace();
}

bool FGOverlapPacer::OwnsFence(ID3D12Fence* fence)
{
    if (fence == nullptr)
        return false;

    for (auto& own : ownFences)
    {
        if (own.load(std::memory_order_acquire) == fence)
            return true;
    }

    return false;
}

void FGOverlapPacer::Forget()
{
    std::scoped_lock lock(pacedMutex);

    for (auto& p : paced)
        Disarm(p, "the frame generation was released");

    paced.clear();

    for (auto& slot : released)
        ClearSlot(slot);

    // Their last Signal can still be queued, and no present may come to collect them
    for (auto& r : retired)
        DeferredRelease::Enqueue([fence = r.fence]() {});

    retired.clear();
    unnamedReleases.store(0, std::memory_order_release);
    armedQueues.store(0, std::memory_order_release);
}

FGOverlapPacer::Stats FGOverlapPacer::GetStats()
{
    std::scoped_lock lock(statsMutex);
    const auto& a = accumulated;

    Stats stats;
    stats.frames = a.frames;
    stats.waits = a.waits;
    stats.timeouts = a.timeouts;
    stats.averageWaitMs = a.waits != 0 ? a.totalMs / a.waits : 0.0; // Of the frames that waited
    stats.maxWaitMs = a.maxMs;
    return stats;
}

void FGOverlapPacer::DeviceDestroyed(IUnknown* device)
{
    if (device == nullptr)
        return;

    std::scoped_lock lock(pacedMutex);

    // Its queues are gone, an address can come back as another queue. A slot's reference keeps its queue, and the queue
    // its device, alive: none can be of this device unless a reference was dropped elsewhere, none is released here.
    for (auto& slot : released)
    {
        auto key = slot.queue.load(std::memory_order_acquire);

        if (key == nullptr || slot.device.load(std::memory_order_acquire) != device)
            continue;

        if (auto it = std::find_if(paced.begin(), paced.end(), [key](const Paced& p) { return p.key == key; });
            it != paced.end())
        {
            Disarm(*it, "its device was destroyed");
            paced.erase(it);
        }

        slot.device.store(nullptr, std::memory_order_release);
        slot.count.store(0, std::memory_order_release);
        slot.queue.store(nullptr, std::memory_order_release);
    }

    for (auto it = paced.begin(); it != paced.end();)
    {
        if (it->device == device)
        {
            Disarm(*it, "its device was destroyed");
            it = paced.erase(it);
        }
        else
        {
            ++it;
        }
    }

    // Their Signals are as gone as the device
    std::erase_if(retired, [device](const Retired& r) { return r.device == device; });

    uint32_t armed = 0;

    for (const auto& p : paced)
        armed += p.armed ? 1 : 0;

    armedQueues.store(armed, std::memory_order_release);
}
