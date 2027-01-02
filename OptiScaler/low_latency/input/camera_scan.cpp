#include "pch.h"
#include "camera_scan.h"

#include "camera_scan_core.h"
#include "safe_reader.h"
#include "ue_camera.h"
#include "ue_camera_matcher.h"

#include <shaders/reproject/CameraLatch.h>

#include <magic_enum.hpp>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <mutex>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace
{

double NowMs()
{
    static const double frequency = []
    {
        LARGE_INTEGER value {};
        QueryPerformanceFrequency(&value);
        return double(value.QuadPart);
    }();

    LARGE_INTEGER counter {};
    QueryPerformanceCounter(&counter);
    return double(counter.QuadPart) * 1000.0 / frequency;
}

double Gb(uint64_t bytes) { return double(bytes) / 1073741824.0; }

// The found camera runs ahead of the rendered frames, the present path may wait for it
uint32_t PublishToLatch(void*, const float position[3], const float right[3], const float up[3], const float forward[3])
{
    return CameraLatch::getInstance().publish(position, right, up, forward, true);
}

// An address for the log: module + offset for the game's images, the region's allocation for the rest
std::string Describe(camscan::Addr value)
{
    const auto address = static_cast<uintptr_t>(value);
    MEMORY_BASIC_INFORMATION info {};

    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) != sizeof(info))
        return std::format("{:#x}", address);

    const auto allocation = reinterpret_cast<uintptr_t>(info.AllocationBase);

    if (info.Type == MEM_IMAGE)
    {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH] {};

        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(address), &module) &&
            module != nullptr)
        {
            const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);

            if (length > 0 && length < MAX_PATH)
            {
                const auto name =
                    wstring_to_string(std::filesystem::path(std::wstring(path, length)).filename().wstring());
                return std::format("{:#x} ({}+{:#x})", address, name, address - reinterpret_cast<uintptr_t>(module));
            }
        }
    }

    const char* type = info.Type == MEM_IMAGE ? "image" : info.Type == MEM_MAPPED ? "mapped" : "heap";
    return std::format("{:#x} ({} allocation {:#x}+{:#x})", address, type, allocation, address - allocation);
}

struct RegionWalk
{
    std::vector<camscan::Region> regions;
    uint64_t privateBytes = 0;
    uint64_t imageBytes = 0;
    uint64_t mappedBytes = 0;
    uint64_t stackBytes = 0;
    size_t stacks = 0;
};

// The committed, readable and writable memory of the process that can hold game data: private memory (heaps) and the
// data sections of the modules. Left out: mapped files and shared memory, guard pages, memory that isn't normal memory
// (write combined, uncached), executable memory, thread stacks (their allocation has a guard page) and the excluded
// ranges
RegionWalk WalkRegions(const std::vector<camscan::Region>& excluded)
{
    struct Entry
    {
        camscan::Region region;
        uintptr_t allocation;
        bool image;
    };

    RegionWalk walk;
    std::vector<Entry> entries;
    std::vector<uintptr_t> guarded;
    uintptr_t address = 0x10000;
    MEMORY_BASIC_INFORMATION info {};

    while (address < 0x7FFFFFFF0000ull &&
           VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == sizeof(info))
    {
        const auto base = reinterpret_cast<uintptr_t>(info.BaseAddress);
        const uintptr_t next = base + info.RegionSize;

        if (next <= address)
            break;

        address = next;

        if (info.State != MEM_COMMIT)
            continue;

        const auto allocation = reinterpret_cast<uintptr_t>(info.AllocationBase);

        if ((info.Protect & PAGE_GUARD) != 0)
        {
            guarded.push_back(allocation);
            continue;
        }

        const bool writable = (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) != 0 &&
                              (info.Protect & SafeReader::AvoidedProtection) == 0;

        if (!writable)
            continue;

        if (info.Type == MEM_MAPPED)
        {
            walk.mappedBytes += info.RegionSize;
            continue;
        }

        entries.push_back({ { base, next }, allocation, info.Type == MEM_IMAGE });
    }

    std::sort(guarded.begin(), guarded.end());
    guarded.erase(std::unique(guarded.begin(), guarded.end()), guarded.end());
    walk.stacks = guarded.size();

    std::vector<camscan::Region> regions;
    regions.reserve(entries.size());

    for (const auto& entry : entries)
    {
        const uint64_t size = entry.region.end - entry.region.begin;

        if (std::binary_search(guarded.begin(), guarded.end(), entry.allocation))
        {
            walk.stackBytes += size;
            continue;
        }

        (entry.image ? walk.imageBytes : walk.privateBytes) += size;
        regions.push_back(entry.region);
    }

    walk.regions = camscan::Subtract(std::move(regions), excluded);
    return walk;
}

void LogFinder(const std::vector<camscan::LogLine>& lines)
{
    for (const auto& line : lines)
    {
        switch (line.level)
        {
        case 0:
            LOG_TRACE("{}", line.text);
            break;
        case 1:
            LOG_DEBUG("{}", line.text);
            break;
        case 3:
            LOG_WARN("{}", line.text);
            break;
        default:
            LOG_INFO("{}", line.text);
            break;
        }
    }
}

const char* PositionsName(uecam::CameraMatcher::Positions positions)
{
    switch (positions)
    {
    case uecam::CameraMatcher::Positions::Verified:
        return "verified";
    case uecam::CameraMatcher::Positions::Contradicted:
        return "contradicted";
    default:
        return "unknown";
    }
}

// ================================================================================================ scanner
class Scanner
{
  public:
    using State = CameraScan::State;

    static constexpr ULONGLONG IdleExitMs = 10000;    // without wanted frames the threads end after this
    static constexpr ULONGLONG FrameTimeoutMs = 1000; // no wanted frame for this long: not running
    static constexpr ULONGLONG StatsMs = 5000;
    static constexpr double MaxScanMs = 60000.0; // reading time of one scan
    static constexpr size_t StepBytes = 8 << 20; // read between two pauses of the scan
    static constexpr size_t QueueLimit = 256;

    struct Item
    {
        double timeMs = 0.0;
        camscan::RenderCamera camera {};
        bool sourceActive = false;
    };

    std::atomic<State> state { State::Off };
    std::atomic<bool> enabled { false };
    std::atomic<bool> stop { false };
    std::atomic<bool> gaveUp { false };
    std::atomic<ULONGLONG> lastFrameMs { 0 };
    std::atomic<int> threadsAlive { 0 };

    std::mutex lifecycleMutex;
    HANDLE threads[2] {};
    HANDLE wake = nullptr;

    std::mutex statusMutex;
    std::string reason;    // of the state
    std::string offReason; // why it isn't wanted now
    std::string detail;

    // Render-time cameras for the sampler, in the order they arrived
    std::mutex queueMutex;
    std::vector<Item> queue;

    // The search: sampler and scan thread, never the render path
    std::mutex finderMutex;
    camscan::Finder finder;

    // Matching and publishing: render thread and sampler
    std::mutex matchMutex;
    uecam::CameraSource source { &PublishToLatch, nullptr };
    std::atomic<bool> layoutReady { false }; // the sampler reads a found camera
    camscan::Layout layout;                  // the found camera, for the render thread's own read
    SafeReader renderReader { &stop };
    uint64_t recentHashes[8] {}; // of the cameras added last, by either thread
    int recentPos = 0;
    std::atomic<bool> fastTicks { false };
    std::atomic<uint32_t> samples { 0 };

    // Allocated outside of the heaps, so that the scan doesn't find what it copied there itself
    uint8_t* scanBuffer = nullptr;
    std::vector<camscan::Region> excluded;

    Scanner()
    {
        wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        finder.describe = &Describe;

        const size_t size = (camscan::RegionScanner::kChunk + 64 + 4095) & ~size_t(4095);
        scanBuffer = static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

        if (scanBuffer != nullptr)
            excluded.push_back(
                { reinterpret_cast<uintptr_t>(scanBuffer), reinterpret_cast<uintptr_t>(scanBuffer) + size });

        // OptiScaler's own module holds render-time cameras only, but there's no reason to look
        HMODULE self = nullptr;
        MODULEINFO module {};

        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&NowMs), &self) &&
            GetModuleInformation(GetCurrentProcess(), self, &module, sizeof(module)))
        {
            const auto base = reinterpret_cast<uintptr_t>(module.lpBaseOfDll);
            excluded.push_back({ base, base + module.SizeOfImage });
        }
    }

    bool Wanted(ULONGLONG now) const
    {
        // Another thread can store a frame time after now was taken
        const ULONGLONG lastFrame = lastFrameMs.load(std::memory_order_relaxed);

        return enabled.load(std::memory_order_relaxed) && !stop.load(std::memory_order_relaxed) &&
               !gaveUp.load(std::memory_order_relaxed) && (now < lastFrame || now - lastFrame < FrameTimeoutMs);
    }

    void SetState(State next, const std::string& why = {})
    {
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            reason = why;
        }

        const State previous = state.exchange(next);

        if (previous != next)
        {
            if (why.empty())
                LOG_INFO("Game camera search: {}", magic_enum::enum_name(next));
            else
                LOG_INFO("Game camera search: {}, {}", magic_enum::enum_name(next), why);
        }
    }

    // With matchMutex held. A present waiting for a newer camera stops waiting
    void StopPublishing()
    {
        source.Deactivate();
        CameraLatch::getInstance().endLive();
    }

    void Push(const Item& item)
    {
        {
            std::lock_guard<std::mutex> lock(queueMutex);

            if (queue.size() >= QueueLimit)
                queue.erase(queue.begin());

            queue.push_back(item);
        }

        SetEvent(wake);
    }

    // Not wanted now: the threads idle and end after a while, the render-time camera is published again
    void Pause(const std::string& why)
    {
        bool changed = false;

        {
            std::lock_guard<std::mutex> lock(statusMutex);
            changed = offReason != why;
            offReason = why;
        }

        if (changed)
            LOG_INFO("Game camera search: not running, {}", why);

        if (enabled.exchange(false))
        {
            {
                std::lock_guard<std::mutex> lock(matchMutex);
                StopPublishing();
            }

            // The found camera has to match a whole window of frames again before it is used
            if (state.load() == State::Active)
                SetState(State::Checking, "paused, " + why);
        }
    }

    void Run(ULONGLONG now)
    {
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            offReason.clear();
        }

        enabled.store(true, std::memory_order_relaxed);
        lastFrameMs.store(now, std::memory_order_relaxed);

        if (threadsAlive.load(std::memory_order_relaxed) == 0)
        {
            Start();
            return;
        }

        SetEvent(wake);
    }

    // With matchMutex held. The render thread and the sampler both read the found camera, each camera is added once.
    // An older one that a slower read delivers after a newer one is among the recent ones too
    void AddLocked(const camscan::Sample& sample)
    {
        for (const uint64_t hash : recentHashes)
            if (hash == sample.hash)
                return;

        recentHashes[recentPos] = sample.hash;
        recentPos = (recentPos + 1) % 8;
        source.AddBasisSample(sample.position, sample.forward, sample.right, sample.up);
        samples.fetch_add(1, std::memory_order_relaxed);
    }

    // The search moved on: a found camera is matched from now on, anything else stops it
    void OnPhase(camscan::Phase phase, const camscan::Status& status, const camscan::Layout& found)
    {
        if (phase == camscan::Phase::Found)
        {
            {
                std::lock_guard<std::mutex> lock(matchMutex);
                source.Reset();
                layout = found;
                std::fill(std::begin(recentHashes), std::end(recentHashes), 0);
                layoutReady.store(true);
            }

            SetState(State::Checking, "found, checking it against the rendered frames");
            return;
        }

        if (layoutReady.load())
        {
            std::lock_guard<std::mutex> lock(matchMutex);
            layoutReady.store(false);
            StopPublishing();
        }

        if (phase == camscan::Phase::GaveUp)
        {
            gaveUp.store(true);
            SetState(State::Disabled, status.reason);
            return;
        }

        SetState(State::Searching, phase == camscan::Phase::Retry ? status.reason : std::string());
    }

    void Stats(ULONGLONG now, ULONGLONG& lastStatsMs, uint32_t& lastStatsSamples)
    {
        if (now - lastStatsMs < StatsMs || !layoutReady.load())
            return;

        const uint32_t total = samples.load();
        const float perSecond = float(total - lastStatsSamples) * 1000.0f / float(now - lastStatsMs);
        lastStatsMs = now;
        lastStatsSamples = total;

        const auto wait = CameraLatch::getInstance().waitStats();

        std::lock_guard<std::mutex> lock(matchMutex);
        const auto& matcher = source.Matcher();

        LOG_DEBUG("Game camera search: {}, match rate {:.1f}%, lag {:.2f} samples, {:.0f} samples/s, positions {} "
                  "(scale {:.3f}); waits {:.2f} ms on average, {:.0f}% timed out, timeout {:.2f} ms of an interval of "
                  "{:.2f} ms{}",
                  magic_enum::enum_name(state.load()), matcher.MatchRate() * 100.0f, matcher.Lag(), perSecond,
                  PositionsName(matcher.PositionState()), matcher.PositionScale(), wait.waitedMs,
                  wait.timeoutShare * 100.0f, wait.timeoutMs, wait.intervalMs,
                  wait.suspended ? std::format(", suspended ({} in a row)", wait.suspensions) : std::string());
    }

    void SamplerLoop()
    {
        // 1 ms waits need the high resolution timer, without it the system timer resolution decides
        HANDLE timer =
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

        if (timer == nullptr)
            timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);

        SafeReader reader { &stop };
        uecam::Mem mem(&SafeReader::ReadFn, &reader);
        std::vector<Item> items;
        std::vector<camscan::Sample> found;
        ULONGLONG idleSince = 0;
        ULONGLONG lastStatsMs = GetTickCount64();
        uint32_t lastStatsSamples = samples.load();
        bool first = true;
        camscan::Phase lastPhase = camscan::Phase::Idle;

        while (!stop.load())
        {
            const ULONGLONG now = GetTickCount64();

            if (!Wanted(now))
            {
                if (idleSince == 0)
                    idleSince = now;

                // A short pause keeps what has been found so far
                if (gaveUp.load() || now - idleSince > IdleExitMs)
                    break;

                Sleep(50);
                continue;
            }

            idleSince = 0;

            if (fastTicks.load(std::memory_order_relaxed) && timer != nullptr)
            {
                // 1 ms, relative; a quarter of it while a present waits for the next camera, so the wait isn't rounded
                // up to the polling period. New frames wake it up right away
                LARGE_INTEGER due {};
                due.QuadPart = CameraLatch::getInstance().waiters() > 0 ? -2500 : -10000;
                HANDLE handles[2] = { timer, wake };

                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                    WaitForMultipleObjects(2, handles, FALSE, 50);
                else
                    Sleep(1);
            }
            else
            {
                WaitForSingleObject(wake, 20);
            }

            items.clear();

            {
                std::lock_guard<std::mutex> lock(queueMutex);
                std::swap(items, queue);
            }

            found.clear();
            std::vector<camscan::LogLine> lines;
            camscan::Status status;
            camscan::Phase phase;
            camscan::Layout foundLayout;

            {
                std::lock_guard<std::mutex> lock(finderMutex);

                // Only the newest event of a batch reads the candidates, the older ones are gone by now
                for (size_t i = 0; i < items.size(); i++)
                {
                    const bool newest = i + 1 == items.size();
                    const Item& item = items[i];

                    finder.OnRendered(mem, item.camera, item.timeMs, newest, item.sourceActive);
                }

                finder.Tick(mem, NowMs(), found);
                phase = finder.CurrentPhase();

                if (const camscan::Layout* current = finder.Found())
                    foundLayout = *current;
                lines = finder.TakeLog();
                status = finder.GetStatus();
                fastTicks.store(finder.FastTicks(), std::memory_order_relaxed);
            }

            LogFinder(lines);

            {
                std::lock_guard<std::mutex> lock(statusMutex);
                detail = status.detail;
            }

            if (first || phase != lastPhase)
            {
                OnPhase(phase, status, foundLayout);
                lastPhase = phase;
                first = false;
            }

            if (!found.empty() && layoutReady.load())
            {
                std::lock_guard<std::mutex> lock(matchMutex);

                if (layoutReady.load())
                {
                    for (const auto& sample : found)
                        AddLocked(sample);
                }
            }

            Stats(now, lastStatsMs, lastStatsSamples);
        }

        if (timer != nullptr)
            CloseHandle(timer);

        // Not running any more: what is being searched starts over next time, a found camera is checked again
        std::vector<camscan::LogLine> lines;

        {
            std::lock_guard<std::mutex> lock(finderMutex);
            finder.Suspend();
            lines = finder.TakeLog();
        }

        LogFinder(lines);

        {
            std::lock_guard<std::mutex> lock(matchMutex);
            layoutReady.store(false);
            StopPublishing();
        }

        if (!gaveUp.load())
        {
            std::string why;

            {
                std::lock_guard<std::mutex> lock(statusMutex);
                why = offReason.empty() ? "the reprojection isn't running" : offReason;
            }

            SetState(State::Off, why);
        }
    }

    void RunScan(const camscan::ScanJob& job, const uecam::Mem& mem, camscan::RegionScanner& scanner,
                 std::vector<camscan::Hit>& hits)
    {
        const double started = NowMs();
        RegionWalk walk = WalkRegions(excluded);
        const uint32_t regionCount = uint32_t(walk.regions.size());

        LOG_INFO("Game camera search: {} scan of {} regions: {:.2f} GB of heaps, {:.2f} GB of module data; left out "
                 "{:.2f} GB of mapped memory and {:.2f} GB of {} thread stacks",
                 job.stream == camscan::Stream::Position ? "position" : "forward vector", regionCount,
                 Gb(walk.privateBytes), Gb(walk.imageBytes), Gb(walk.mappedBytes), Gb(walk.stackBytes), walk.stacks);

        scanner.Begin(std::move(walk.regions), job.patterns, scanBuffer, &NowMs);
        double activeMs = 0.0;
        bool complete = true;
        ULONGLONG idleSince = 0;

        while (true)
        {
            if (stop.load())
                return;

            // The sampler suspends the search when the threads end, the scan just waits for that
            const ULONGLONG now = GetTickCount64();

            if (!Wanted(now))
            {
                if (idleSince == 0)
                    idleSince = now;

                if (now - idleSince > IdleExitMs)
                    return;

                Sleep(100);
                continue;
            }

            idleSince = 0;
            camscan::Target target;
            size_t room = 0;

            {
                std::lock_guard<std::mutex> lock(finderMutex);

                if (!finder.ScanActive(job.id))
                    return;

                target = finder.ScanTarget(job.id);
                room = finder.ScanRoom(job.id);
            }

            // A still camera, or no room for more places until the checks drop some
            if (!target.valid || room == 0)
            {
                Sleep(20);
                continue;
            }

            if (activeMs > MaxScanMs)
            {
                complete = false;
                break;
            }

            hits.clear();
            const double stepStarted = NowMs();
            const bool more = scanner.Step(mem, target, StepBytes, std::min<size_t>(room, 4096), hits);
            const double spent = NowMs() - stepStarted;
            activeMs += spent;

            {
                std::lock_guard<std::mutex> lock(finderMutex);
                finder.ScanHits(job.id, hits);
                finder.ScanProgress(job.id, scanner.Scanned(), scanner.Total());
            }

            if (!more)
                break;

            // At most about half of the time reading: the game keeps its memory bandwidth and most of the cache
            Sleep(DWORD(std::clamp(spent, 1.0, 20.0)));
        }

        camscan::ScanReport report;
        report.total = scanner.Total();
        report.scanned = scanner.Scanned();
        report.skipped = scanner.Skipped();
        report.dropped = scanner.Dropped();
        report.slowRegions = scanner.SlowRegions();
        report.regions = regionCount;
        report.wallMs = NowMs() - started;
        report.activeMs = activeMs;
        report.complete = complete;

        for (const auto& region : scanner.SlowList())
            LOG_DEBUG("Game camera search: skipped memory that reads slowly, {} ({:.1f} MB)", Describe(region.begin),
                      double(region.end - region.begin) / 1048576.0);

        std::vector<camscan::LogLine> lines;

        {
            std::lock_guard<std::mutex> lock(finderMutex);
            finder.ScanDone(job.id, report);
            lines = finder.TakeLog();
        }

        LogFinder(lines);
    }

    void ScanLoop()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);

        SafeReader reader { &stop };
        uecam::Mem mem(&SafeReader::ReadFn, &reader);
        camscan::RegionScanner scanner;
        std::vector<camscan::Hit> hits;
        ULONGLONG idleSince = 0;

        while (!stop.load())
        {
            const ULONGLONG now = GetTickCount64();

            if (!Wanted(now))
            {
                if (idleSince == 0)
                    idleSince = now;

                // A short pause keeps what has been found so far
                if (gaveUp.load() || now - idleSince > IdleExitMs)
                    break;

                Sleep(100);
                continue;
            }

            idleSince = 0;
            camscan::ScanJob job;
            bool taken = false;

            {
                std::lock_guard<std::mutex> lock(finderMutex);
                taken = scanBuffer != nullptr && finder.TakeScanJob(job);
            }

            if (!taken)
            {
                Sleep(50);
                continue;
            }

            RunScan(job, mem, scanner, hits);
        }
    }

    static DWORD WINAPI SamplerThread(LPVOID parameter)
    {
        auto scanner = static_cast<Scanner*>(parameter);
        scanner->SamplerLoop();
        scanner->threadsAlive.fetch_sub(1);
        return 0;
    }

    static DWORD WINAPI ScanThread(LPVOID parameter)
    {
        auto scanner = static_cast<Scanner*>(parameter);
        scanner->ScanLoop();
        scanner->threadsAlive.fetch_sub(1);
        return 0;
    }

    void Start()
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);

        if (stop.load() || gaveUp.load() || threadsAlive.load() > 0)
            return;

        for (auto& thread : threads)
        {
            if (thread != nullptr)
            {
                CloseHandle(thread);
                thread = nullptr;
            }
        }

        SetState(State::Searching);

        threadsAlive.store(2);
        threads[0] = CreateThread(nullptr, 0, SamplerThread, this, 0, nullptr);
        threads[1] = CreateThread(nullptr, 0, ScanThread, this, 0, nullptr);

        for (auto thread : threads)
        {
            if (thread == nullptr)
                threadsAlive.fetch_sub(1);
        }

        if (threads[0] == nullptr || threads[1] == nullptr)
        {
            stop.store(true);
            gaveUp.store(true);
            SetState(State::Disabled, "its threads could not be started");
        }
    }
};

// Created with the first frame that wants it and never destroyed: a thread that outlives a shutdown wait still finds it
std::atomic<Scanner*> g_scanner { nullptr };
std::mutex g_creationMutex;

// When it runs, decided on the present path
struct Gate
{
    std::mutex mutex;
    ULONGLONG checkedUeAt = 0;
    UeCamera::State ueState = UeCamera::State::Off;
    ULONGLONG ueCheckingSince = 0;
    ULONGLONG wantedAt = 0;
    ULONGLONG reliableSince = 0;
    ULONGLONG publishedAt = 0; // the found camera was in use
    std::string offReason = "the reprojection isn't running";
} g_gate;

std::string GateReason(bool wantsGameCamera, bool newerCameraReliable, ULONGLONG now, Scanner* scanner)
{
    const auto& option = Config::Instance()->ReprojectionCameraScan;

    if (option.has_value() && !option.value())
        return "disabled in the config";

    if (UeCamera::ExternalCamera())
        return "the UE4SS mod delivers the camera";

    std::lock_guard<std::mutex> lock(g_gate.mutex);

    if (now - g_gate.checkedUeAt >= 250)
    {
        g_gate.checkedUeAt = now;
        const auto state = UeCamera::GetStatus().state;

        if (state == UeCamera::State::Checking && g_gate.ueState != UeCamera::State::Checking)
            g_gate.ueCheckingSince = now;

        g_gate.ueState = state;
    }

    // The Unreal Engine reader goes first; one that found a camera manager but never gets to use it is given 30 s
    if (g_gate.ueState == UeCamera::State::Active)
        return "the Unreal Engine camera is in use";

    if (g_gate.ueState == UeCamera::State::Searching ||
        (g_gate.ueState == UeCamera::State::Checking && now - g_gate.ueCheckingSince < 30000))
        return "waiting for the Unreal Engine camera";

    if (option.has_value() && option.value())
        return {};

    if (wantsGameCamera)
        g_gate.wantedAt = now;

    if (g_gate.wantedAt == 0 || now - g_gate.wantedAt > 1000)
        return "the reprojection doesn't follow the game camera now";

    // Only the game's own camera counts. With the found camera in use the GPU waits for it and the frames have a newer
    // camera because of that; after it stops, the reprojection takes a while to notice that they don't any more
    if (scanner != nullptr && scanner->state.load() == CameraScan::State::Active)
        g_gate.publishedAt = now;

    const bool published = g_gate.publishedAt != 0 && now - g_gate.publishedAt < 10000;

    if (newerCameraReliable && !published)
    {
        if (g_gate.reliableSince == 0)
            g_gate.reliableSince = now;

        if (now - g_gate.reliableSince >= 5000)
            return "the game's own camera comes in time";
    }
    else
    {
        g_gate.reliableSince = 0;
    }

    return {};
}

} // namespace

void CameraScan::OnReprojectionFrame(bool wantsGameCamera, bool newerCameraReliable)
{
    const ULONGLONG now = GetTickCount64();
    Scanner* scanner = g_scanner.load(std::memory_order_acquire);
    const std::string why = GateReason(wantsGameCamera, newerCameraReliable, now, scanner);

    if (!why.empty())
    {
        if (scanner != nullptr)
        {
            scanner->Pause(why);
        }
        else
        {
            std::lock_guard<std::mutex> lock(g_gate.mutex);
            g_gate.offReason = why;
        }

        return;
    }

    if (scanner == nullptr)
    {
        std::lock_guard<std::mutex> lock(g_creationMutex);
        scanner = g_scanner.load();

        if (scanner == nullptr)
        {
            scanner = new Scanner();
            g_scanner.store(scanner, std::memory_order_release);
        }
    }

    if (scanner->gaveUp.load(std::memory_order_relaxed) || scanner->stop.load(std::memory_order_relaxed))
        return;

    scanner->Run(now);
}

bool CameraScan::OnRenderedCamera(const float position[3], const float up[3], const float right[3],
                                  const float forward[3], uint32_t& seq)
{
    Scanner* scanner = g_scanner.load(std::memory_order_acquire);

    if (scanner == nullptr || scanner->threadsAlive.load(std::memory_order_relaxed) == 0)
        return false;

    const ULONGLONG now = GetTickCount64();

    if (!scanner->Wanted(now))
        return false;

    Scanner::Item item;
    item.timeMs = NowMs();
    std::memcpy(item.camera.position, position, sizeof(item.camera.position));
    std::memcpy(item.camera.forward, forward, sizeof(item.camera.forward));
    std::memcpy(item.camera.right, right, sizeof(item.camera.right));
    std::memcpy(item.camera.up, up, sizeof(item.camera.up));

    bool handled = false;
    const auto observed = scanner->state.load(std::memory_order_acquire);

    if (observed == State::Checking || observed == State::Active)
    {
        std::lock_guard<std::mutex> lock(scanner->matchMutex);

        const State current = scanner->state.load();
        const bool allowed = (current == State::Checking || current == State::Active) && scanner->layoutReady.load() &&
                             !UeCamera::ExternalCamera();

        // The found camera can take the rendered camera's value shortly before it arrives, after the sampler's last
        // read: read once more here, so that the rendered camera finds its sample
        if (scanner->layoutReady.load())
        {
            uecam::Mem mem(&SafeReader::ReadFn, &scanner->renderReader);
            camscan::Sample sample;
            uint64_t hash = 0;
            bool torn = false;

            if (camscan::ReadLayout(mem, scanner->layout, sample, hash, torn))
            {
                sample.hash = hash;
                scanner->AddLocked(sample);
            }
        }

        const auto result = scanner->source.OnRendered(position, up, right, forward, allowed);
        const auto& matcher = scanner->source.Matcher();

        // Stopped publishing: a present waiting for the next found camera stops waiting
        if (result.transition < 0)
            CameraLatch::getInstance().endLive();

        if (result.transition > 0)
        {
            scanner->SetState(State::Active);
            LOG_INFO("Game camera search: the found camera is in use, there {:.1f} ms before the render-time camera "
                     "(median), match rate {:.1f}% over {} frames, lag {:.2f} samples, signs forward {:+.0f} right "
                     "{:+.0f} up {:+.0f}, positions {} (scale {:.3f})",
                     scanner->layout.leadMs, matcher.MatchRate() * 100.0f, matcher.WindowFilled(), matcher.Lag(),
                     matcher.ForwardSign(), matcher.RightSign(), matcher.UpSign(),
                     PositionsName(matcher.PositionState()), matcher.PositionScale());
        }
        else if (result.transition < 0 && current == State::Active)
        {
            scanner->SetState(State::Checking,
                              std::format("stopped using the found camera, match rate {:.1f}%, lag {:.2f} samples",
                                          matcher.MatchRate() * 100.0f, matcher.Lag()));
        }

        if (result.match.matched)
            LOG_TRACE("Game camera search: rendered camera is sample {} with lag {}, seq {}", result.match.id,
                      result.match.lag, result.handled ? result.seq : 0);
        else
            LOG_TRACE("Game camera search: rendered camera matches no sample");

        item.sourceActive = scanner->source.Active();

        if (result.handled)
        {
            handled = true;
            seq = result.seq;
        }
    }

    scanner->Push(item);
    return handled;
}

CameraScan::Status CameraScan::GetStatus()
{
    Status status;
    const auto& option = Config::Instance()->ReprojectionCameraScan;

    if (option.has_value() && !option.value())
    {
        status.reason = "disabled in the config";
        return status;
    }

    Scanner* scanner = g_scanner.load(std::memory_order_acquire);

    if (scanner == nullptr)
    {
        std::lock_guard<std::mutex> lock(g_gate.mutex);
        status.reason = g_gate.offReason;
        return status;
    }

    status.state = scanner->state.load();

    {
        std::lock_guard<std::mutex> lock(scanner->statusMutex);
        status.detail = scanner->detail;

        // Paused while the threads still wind down
        if (!scanner->offReason.empty() && status.state != State::Disabled)
        {
            status.state = State::Off;
            status.reason = scanner->offReason;
        }
        else
        {
            status.reason = scanner->reason;
        }
    }

    std::lock_guard<std::mutex> lock(scanner->matchMutex);
    status.matchRate = scanner->source.Matcher().MatchRate();
    status.lag = scanner->source.Matcher().Lag();
    return status;
}

void CameraScan::Shutdown()
{
    Scanner* scanner = g_scanner.load(std::memory_order_acquire);

    if (scanner == nullptr)
        return;

    scanner->stop.store(true);
    SetEvent(scanner->wake);
    CameraLatch::getInstance().endLive();

    // At process exit the threads are already gone; on an unload they leave their loops within a few ms, then wait
    // for the loader lock held here to finish exiting, which is outside of this module's code
    for (auto thread : scanner->threads)
    {
        if (thread != nullptr)
            WaitForSingleObject(thread, 200);
    }
}
