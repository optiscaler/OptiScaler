#include "pch.h"
#include "ue_camera.h"

#include "safe_reader.h"
#include "ue_camera_core.h"
#include "ue_camera_matcher.h"

#include <shaders/reproject/CameraLatch.h>

#include <magic_enum.hpp>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <filesystem>
#include <format>
#include <mutex>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace
{

// ================================================================================================ modules
struct Module
{
    uintptr_t base = 0;
    uintptr_t end = 0;
    std::string name;
};

std::wstring ModulePath(HMODULE module)
{
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length < path.size() ? length : 0);
    return path;
}

std::wstring Lower(std::wstring text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return (wchar_t) towlower(c); });
    return text;
}

// Modular builds keep the object array, the names and the engine in their own modules, named like
// <Prefix>-CoreUObject.dll or <Prefix>-CoreUObject-Win64-Shipping.dll
bool IsEngineModule(const std::wstring& lowerFileName)
{
    const auto stem = lowerFileName.substr(0, lowerFileName.rfind(L'.'));
    size_t start = 0;

    while (start <= stem.size())
    {
        const auto dash = stem.find(L'-', start);
        const auto token = stem.substr(start, dash == std::wstring::npos ? std::wstring::npos : dash - start);

        if (token == L"core" || token == L"coreuobject" || token == L"engine")
            return true;

        if (dash == std::wstring::npos)
            break;

        start = dash + 1;
    }

    return false;
}

// The headers are read like everything else, a module can go away while it is looked at
bool ReadModule(SafeReader& reader, HMODULE handle, Module& module, std::vector<uecam::Range>& writable)
{
    const auto base = reinterpret_cast<uintptr_t>(handle);
    IMAGE_DOS_HEADER dos {};

    if (!reader.Read(base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
        dos.e_lfanew > 0x1000)
        return false;

    const uintptr_t ntAddress = base + static_cast<uintptr_t>(dos.e_lfanew);
    IMAGE_NT_HEADERS64 nt {};

    if (!reader.Read(ntAddress, &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64)
        return false;

    module.base = base;
    module.end = base + nt.OptionalHeader.SizeOfImage;
    module.name = wstring_to_string(std::filesystem::path(ModulePath(handle)).filename().wstring());

    const uintptr_t sections =
        ntAddress + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const uint32_t count = std::min<uint32_t>(nt.FileHeader.NumberOfSections, 96);

    for (uint32_t i = 0; i < count; i++)
    {
        IMAGE_SECTION_HEADER section {};

        if (!reader.Read(sections + i * sizeof(section), &section, sizeof(section)))
            break;

        // Protectors unpack into sections that are writable and executable, hundreds of MB that hold no engine data
        const DWORD flags = section.Characteristics;

        if ((flags & IMAGE_SCN_MEM_WRITE) == 0 || (flags & IMAGE_SCN_MEM_EXECUTE) != 0)
            continue;

        const uint64_t size = section.Misc.VirtualSize;

        if (size == 0 || size > (256ull << 20) ||
            uint64_t(section.VirtualAddress) + size > uint64_t(nt.OptionalHeader.SizeOfImage))
            continue;

        writable.push_back({ base + section.VirtualAddress, base + section.VirtualAddress + size });
    }

    return true;
}

// The game thread camera runs ahead of the rendered frames, the present path may wait for it
uint32_t PublishToLatch(void*, const float position[3], const float right[3], const float up[3], const float forward[3])
{
    return CameraLatch::getInstance().publish(position, right, up, forward, true);
}

bool Enabled()
{
    const auto& option = Config::Instance()->ReprojectionUeGameThreadCamera;

    if (option.has_value())
        return option.value();

    const auto& state = State::Instance();
    return state.gameEngine == GameEngineType::Unreal || state.NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL;
}

const char* PositionsName(uecam::CameraMatcher::Positions positions)
{
    switch (positions)
    {
    case uecam::CameraMatcher::Positions::Verified:
        return "verified";
    case uecam::CameraMatcher::Positions::Contradicted:
        return "contradicted";
    case uecam::CameraMatcher::Positions::GameThread:
        return "from the game thread, the rendered ones don't follow the camera";
    default:
        return "unknown";
    }
}

// ================================================================================================ reader
class Reader
{
  public:
    using State = UeCamera::State;

    static constexpr ULONGLONG IdleExitMs = 5000;     // without reprojected frames the threads end after this
    static constexpr ULONGLONG FrameTimeoutMs = 1000; // no reprojected frame for this long: not sampling
    static constexpr ULONGLONG ValidateMs = 250;      // camera manager checked against the player chain
    static constexpr ULONGLONG StatsMs = 5000;
    static constexpr uint32_t LostAfterFailures = 200; // failed camera reads in a row, about 0.2 s

    std::atomic<State> state { State::Off };
    std::atomic<bool> enabled { false };
    std::atomic<bool> stop { false };
    std::atomic<ULONGLONG> lastFrameMs { 0 };
    std::atomic<int> threadsAlive { 0 };

    std::mutex lifecycleMutex;
    HANDLE threads[2] {};

    std::mutex statusMutex;
    std::string reason;

    // Matching and publishing: render thread, sampler, and the resolver when the camera manager changes
    std::mutex matchMutex;
    uecam::CameraSource source { &PublishToLatch, nullptr, true };

    // Written by the resolver before cameraManager is set and not changed after, read by the sampler
    uecam::ObjectArrayLayout objectLayout;
    uecam::CameraOffsets offsets;
    std::atomic<uecam::Addr> cameraManager { 0 };
    std::atomic<uint32_t> readFailures { 0 };
    std::atomic<uint32_t> samples { 0 };

    // Resolver thread only
    enum class Step
    {
        WaitEngine,
        Layout,
        Offsets,
        FindManager,
        Sampling,
    };

    SafeReader resolverReader { &stop };
    uecam::Mem resolverMem { &SafeReader::ReadFn, &resolverReader };
    uecam::Resolver resolver { resolverMem };
    std::vector<Module> modules;
    std::vector<uecam::Range> ranges;
    Step step = Step::WaitEngine;
    uecam::Addr engine = 0;
    int attempts = 0;
    int engineAttempts = 0;
    ULONGLONG nextAttemptMs = 0;
    ULONGLONG lastStatsMs = 0;
    uint32_t lastStatsSamples = 0;

    bool Wanted(ULONGLONG now) const
    {
        // Another thread can store a frame time after now was taken
        const ULONGLONG lastFrame = lastFrameMs.load(std::memory_order_relaxed);

        return enabled.load(std::memory_order_relaxed) && !stop.load(std::memory_order_relaxed) &&
               (now < lastFrame || now - lastFrame < FrameTimeoutMs);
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
                LOG_INFO("UE game thread camera: {}", magic_enum::enum_name(next));
            else
                LOG_INFO("UE game thread camera: {}, {}", magic_enum::enum_name(next), why);
        }
    }

    // Stops publishing, with matchMutex held. A present waiting for a newer game thread camera stops waiting
    void StopPublishing()
    {
        source.Deactivate();
        CameraLatch::getInstance().endLive();
    }

    // Gives up for this session; the render-time camera is published again from the next rendered frame
    void Disable(const std::string& why)
    {
        std::lock_guard<std::mutex> lock(matchMutex);
        cameraManager.store(0, std::memory_order_release);
        StopPublishing();
        SetState(State::Disabled, why);
        stop.store(true);
    }

    std::string Describe(uintptr_t address) const
    {
        for (const auto& module : modules)
        {
            if (address >= module.base && address < module.end)
                return std::format("{}+{:#x}", module.name, address - module.base);
        }

        return std::format("{:#x}", address);
    }

    void LogLines(const std::string& log) const
    {
        size_t start = 0;

        while (start < log.size())
        {
            auto end = log.find('\n', start);
            if (end == std::string::npos)
                end = log.size();

            if (end > start)
                LOG_INFO("UE game thread camera: {}", log.substr(start, end - start));

            start = end + 1;
        }
    }

    static std::string LastLine(const std::string& log, const char* fallback)
    {
        const auto end = log.find_last_not_of('\n');

        if (end == std::string::npos)
            return fallback;

        const auto newline = log.rfind('\n', end);
        const size_t start = newline == std::string::npos ? 0 : newline + 1;
        return log.substr(start, end + 1 - start);
    }

    void CollectModules()
    {
        modules.clear();
        ranges.clear();

        const HMODULE exe = GetModuleHandleW(nullptr);
        Module module;

        if (ReadModule(resolverReader, exe, module, ranges))
            modules.push_back(module);

        const auto exeDir = Lower(std::filesystem::path(ModulePath(exe)).parent_path().wstring());

        std::vector<HMODULE> handles(2048);
        DWORD needed = 0;

        if (!EnumProcessModules(GetCurrentProcess(), handles.data(),
                                static_cast<DWORD>(handles.size() * sizeof(HMODULE)), &needed))
            return;

        const size_t count = std::min<size_t>(needed / sizeof(HMODULE), handles.size());

        for (size_t i = 0; i < count; i++)
        {
            if (handles[i] == exe)
                continue;

            const std::filesystem::path path(ModulePath(handles[i]));

            if (Lower(path.parent_path().wstring()) != exeDir || !IsEngineModule(Lower(path.filename().wstring())))
                continue;

            if (ReadModule(resolverReader, handles[i], module, ranges))
                modules.push_back(module);
        }
    }

    // Where the game keeps a pointer to the engine object (GEngine), for comparing with a static analysis
    std::string FindGlobal(uecam::Addr object)
    {
        uint64_t chunk[512];

        for (const auto& range : ranges)
        {
            for (uintptr_t address = range.begin; address < range.end; address += sizeof(chunk))
            {
                const size_t size = std::min<size_t>(sizeof(chunk), (range.end - address) & ~size_t(7));

                if (size == 0 || !resolverReader.Read(address, chunk, size))
                    continue;

                for (size_t i = 0; i < size / 8; i++)
                {
                    if (chunk[i] == object)
                        return Describe(address + i * 8);
                }
            }
        }

        return "not found";
    }

    void ResolverLoop()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        ULONGLONG idleSince = 0;

        while (!stop.load())
        {
            const ULONGLONG now = GetTickCount64();

            if (!Wanted(now))
            {
                if (idleSince == 0)
                    idleSince = now;

                if (!enabled.load() || now - idleSince > IdleExitMs)
                    break;

                Sleep(100);
                continue;
            }

            idleSince = 0;

            if (step != Step::Sampling && now < nextAttemptMs)
            {
                Sleep(50);
                continue;
            }

            switch (step)
            {
            case Step::WaitEngine:
                WaitEngine(now);
                break;
            case Step::Layout:
                Layout();
                break;
            case Step::Offsets:
                Offsets();
                break;
            case Step::FindManager:
                FindManager(now);
                break;
            case Step::Sampling:
                Sampling(now);
                break;
            }
        }

        // Not sampling any more, the render-time camera takes over again. The camera manager is looked up again on
        // the next start, the world may have changed in between
        if (step == Step::Sampling)
            step = Step::FindManager;

        std::lock_guard<std::mutex> lock(matchMutex);
        cameraManager.store(0, std::memory_order_release);
        StopPublishing();

        if (state.load() != State::Disabled)
            SetState(State::Off, "the reprojection isn't running");
    }

    void WaitEngine(ULONGLONG now)
    {
        CollectModules();

        if (ranges.empty())
        {
            Disable("no writable data sections in the game's modules");
            return;
        }

        std::string log;
        const bool found = resolver.FindObjects(ranges, &log);

        if (stop.load())
            return;

        if (!found)
        {
            // The engine may still be starting, a few tries spread over about a minute
            if (++attempts >= 6)
            {
                Disable("the object array (GUObjectArray) was not found");
                return;
            }

            LOG_DEBUG("UE game thread camera: object array not found yet, try {}", attempts);
            nextAttemptMs = now + (1000ull << attempts);
            return;
        }

        for (const auto& module : modules)
            LOG_INFO("UE game thread camera: scanning {} at {:#x}", module.name, module.base);

        LogLines(log);
        LOG_INFO("UE game thread camera: object array (ObjObjects) at {}",
                 Describe(static_cast<uintptr_t>(resolver.objects->Layout().address)));
        attempts = 0;
        step = Step::Layout;
    }

    void Layout()
    {
        std::string log;
        const bool found = resolver.FindLayout(ranges, &log);

        if (stop.load())
            return;

        LogLines(log);

        if (!found)
        {
            Disable(LastLine(log, "the UObject or property layout was not found"));
            return;
        }

        LOG_INFO("UE game thread camera: {} at {}",
                 resolver.names->Layout().kind == uecam::NameLayout::Kind::Pool ? "name pool (FNamePool)"
                                                                                : "name array (TNameEntryArray)",
                 Describe(static_cast<uintptr_t>(resolver.names->Layout().address)));
        step = Step::Offsets;
    }

    void Offsets()
    {
        std::string log;
        const bool found = resolver.ResolveOffsets(&log);

        if (stop.load())
            return;

        LogLines(log);

        const auto& c = resolver.camera;
        const bool chain = c.engineClass != 0 && c.engineGameViewport >= 0 && c.viewportWorld >= 0 &&
                           c.worldGameInstance >= 0 && c.gameInstanceLocalPlayers >= 0 && c.playerController >= 0 &&
                           c.controllerCameraManager >= 0;

        if (!found)
        {
            Disable("the camera cache offsets were not found");
            return;
        }

        if (!chain)
        {
            Disable("the engine to camera manager chain was not found");
            return;
        }

        objectLayout = resolver.objects->Layout();
        offsets = resolver.camera;
        attempts = 0;
        nextAttemptMs = 0;
        step = Step::FindManager;
    }

    void FindManager(ULONGLONG now)
    {
        auto& reflection = *resolver.reflection;

        if (engine == 0 || !resolver.objects->IsLive(engine))
        {
            engine = uecam::FindEngine(reflection, offsets);

            if (stop.load())
                return;

            if (engine == 0)
            {
                if (++engineAttempts >= 5)
                    Disable("no engine object was found");
                else
                    nextAttemptMs = now + 2000;

                return;
            }

            LOG_INFO("UE game thread camera: engine object {:#x} ({}), pointer to it (GEngine) at {}", engine,
                     reflection.NameOf(reflection.ClassOf(engine)), FindGlobal(engine));
        }

        int32_t players = 0;
        const uecam::Addr manager = uecam::FindLocalCameraManager(reflection, offsets, engine, &players);

        if (stop.load())
            return;

        if (players > 1)
        {
            Disable(std::format("split screen, {} local players", players));
            return;
        }

        if (manager == 0)
        {
            // Loading, a main menu without a player, or a world that is being replaced
            attempts++;
            nextAttemptMs = now + std::min<ULONGLONG>(250ull << std::min(attempts, 4), 4000);
            LOG_DEBUG("UE game thread camera: no local camera manager yet, try {}", attempts);
            return;
        }

        LOG_INFO("UE game thread camera: camera manager {:#x} ({}), camera cache at +{:#x}, {} byte reals", manager,
                 reflection.NameOf(reflection.ClassOf(manager)), offsets.cameraCache, offsets.realSize);

        {
            std::lock_guard<std::mutex> lock(matchMutex);
            source.Reset();
            readFailures.store(0);
            cameraManager.store(manager, std::memory_order_release);
            SetState(State::Checking);
        }

        attempts = 0;
        lastStatsMs = now;
        lastStatsSamples = samples.load();
        step = Step::Sampling;
    }

    void Sampling(ULONGLONG now)
    {
        Sleep(static_cast<DWORD>(ValidateMs));

        if (stop.load())
            return;

        const uecam::Addr manager = cameraManager.load(std::memory_order_acquire);
        std::string lost;

        if (readFailures.load() > LostAfterFailures)
        {
            lost = "the camera can't be read any more";
        }
        else
        {
            int32_t players = 0;
            const uecam::Addr current = uecam::FindLocalCameraManager(*resolver.reflection, offsets, engine, &players);

            if (stop.load())
                return;

            if (players > 1)
            {
                Disable(std::format("split screen, {} local players", players));
                return;
            }

            if (current == 0)
                lost = "the camera manager is gone";
            else if (current != manager)
                lost = "the player has another camera manager";
        }

        if (!lost.empty())
        {
            {
                std::lock_guard<std::mutex> lock(matchMutex);
                cameraManager.store(0, std::memory_order_release);
                StopPublishing();
                SetState(State::Searching, lost + ", searching again");
            }

            attempts = 0;
            nextAttemptMs = 0;
            step = Step::FindManager;
            return;
        }

        if (now - lastStatsMs >= StatsMs)
        {
            const uint32_t total = samples.load();
            const float perSecond = float(total - lastStatsSamples) * 1000.0f / float(now - lastStatsMs);
            lastStatsMs = now;
            lastStatsSamples = total;

            const auto wait = CameraLatch::getInstance().waitStats();

            std::lock_guard<std::mutex> lock(matchMutex);
            const auto& matcher = source.Matcher();

            // The present's waits for a camera newer than the rendered one: average time waited per frame that
            // wanted one, how often none came in time, the timeout of the last wait
            LOG_DEBUG("UE game thread camera: {}, match rate {:.1f}%, lag {:.2f} samples, {:.0f} samples/s, positions "
                      "{} (scale {:.3f}); waits {:.2f} ms on average, {:.0f}% timed out, timeout {:.2f} ms of an "
                      "interval of {:.2f} ms{}",
                      magic_enum::enum_name(state.load()), matcher.MatchRate() * 100.0f, matcher.Lag(), perSecond,
                      PositionsName(matcher.PositionState()), matcher.PositionScale(), wait.waitedMs,
                      wait.timeoutShare * 100.0f, wait.timeoutMs, wait.intervalMs,
                      wait.suspended ? std::format(", suspended ({} in a row)", wait.suspensions) : std::string());
        }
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
        uecam::CameraSample last {};
        bool hasLast = false;
        uecam::Addr lastManager = 0;
        ULONGLONG idleSince = 0;

        while (!stop.load())
        {
            const ULONGLONG now = GetTickCount64();
            const uecam::Addr manager = cameraManager.load(std::memory_order_acquire);
            const State current = state.load();

            if (!Wanted(now))
            {
                if (idleSince == 0)
                    idleSince = now;

                if (!enabled.load() || now - idleSince > IdleExitMs)
                    break;

                hasLast = false;
                Sleep(50);
                continue;
            }

            idleSince = 0;

            if (manager == 0 || (current != State::Checking && current != State::Active))
            {
                hasLast = false;
                Sleep(20);
                continue;
            }

            if (manager != lastManager)
            {
                hasLast = false;
                lastManager = manager;
            }

            uecam::Objects objects(mem, objectLayout);
            uecam::CameraSample sample {};

            if (objects.IsLive(manager) && uecam::ReadCamera(mem, manager, offsets, sample))
            {
                readFailures.store(0, std::memory_order_relaxed);

                // Each camera update of the game thread once, a new time stamp or a moved camera
                const bool same = hasLast && sample.timeStamp == last.timeStamp && sample.fov == last.fov &&
                                  std::memcmp(sample.location, last.location, sizeof(sample.location)) == 0 &&
                                  std::memcmp(sample.rotation, last.rotation, sizeof(sample.rotation)) == 0;

                if (!same)
                {
                    std::lock_guard<std::mutex> lock(matchMutex);

                    if (cameraManager.load(std::memory_order_relaxed) == manager)
                    {
                        source.AddSample(sample.location, sample.rotation);
                        samples.fetch_add(1, std::memory_order_relaxed);
                    }

                    last = sample;
                    hasLast = true;
                }
            }
            else
            {
                readFailures.fetch_add(1, std::memory_order_relaxed);
            }

            if (timer != nullptr)
            {
                // 1 ms, relative; a quarter of it while a present waits for the next camera, so the wait isn't
                // rounded up to the polling period
                LARGE_INTEGER due {};
                due.QuadPart = CameraLatch::getInstance().waiters() > 0 ? -2500 : -10000;

                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                    WaitForSingleObject(timer, 50);
                else
                    Sleep(1);
            }
            else
            {
                Sleep(1);
            }
        }

        if (timer != nullptr)
            CloseHandle(timer);
    }

    static DWORD WINAPI ResolverThread(LPVOID parameter)
    {
        auto reader = static_cast<Reader*>(parameter);
        reader->ResolverLoop();
        reader->threadsAlive.fetch_sub(1);
        return 0;
    }

    static DWORD WINAPI SamplerThread(LPVOID parameter)
    {
        auto reader = static_cast<Reader*>(parameter);
        reader->SamplerLoop();
        reader->threadsAlive.fetch_sub(1);
        return 0;
    }

    void Start()
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);

        if (stop.load() || state.load() == State::Disabled || threadsAlive.load() > 0)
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
        threads[0] = CreateThread(nullptr, 0, ResolverThread, this, 0, nullptr);
        threads[1] = CreateThread(nullptr, 0, SamplerThread, this, 0, nullptr);

        for (auto thread : threads)
        {
            if (thread == nullptr)
                threadsAlive.fetch_sub(1);
        }

        if (threads[0] == nullptr || threads[1] == nullptr)
            Disable("its threads could not be started");
    }
};

// Created with the first reprojected frame and never destroyed: a thread that outlives a shutdown wait still finds it
std::atomic<Reader*> g_reader { nullptr };
std::atomic<bool> g_externalCamera { false };
std::mutex g_creationMutex;

} // namespace

void UeCamera::OnReprojectionFrame()
{
    Reader* reader = g_reader.load(std::memory_order_acquire);

    if (!Enabled() || g_externalCamera.load(std::memory_order_relaxed))
    {
        // Ends the threads, the render-time camera is published again from the next rendered frame
        if (reader != nullptr && reader->enabled.exchange(false))
        {
            if (g_externalCamera.load())
            {
                reader->Disable("the UE4SS mod delivers the camera");
            }
            else
            {
                std::lock_guard<std::mutex> lock(reader->matchMutex);
                reader->StopPublishing();
            }
        }

        return;
    }

    if (reader == nullptr)
    {
        std::lock_guard<std::mutex> lock(g_creationMutex);
        reader = g_reader.load();

        if (reader == nullptr)
        {
            reader = new Reader();
            g_reader.store(reader, std::memory_order_release);
        }
    }

    reader->enabled.store(true, std::memory_order_relaxed);
    reader->lastFrameMs.store(GetTickCount64(), std::memory_order_relaxed);

    if (reader->threadsAlive.load(std::memory_order_relaxed) == 0 &&
        reader->state.load(std::memory_order_relaxed) != State::Disabled)
        reader->Start();
}

bool UeCamera::OnRenderedCamera(const float position[3], const float up[3], const float right[3],
                                const float forward[3], uint32_t& seq, float warpPosition[3])
{
    Reader* reader = g_reader.load(std::memory_order_acquire);

    if (reader == nullptr)
        return false;

    const State observed = reader->state.load(std::memory_order_acquire);

    if (observed != State::Checking && observed != State::Active)
        return false;

    std::lock_guard<std::mutex> lock(reader->matchMutex);

    const State current = reader->state.load();
    // Not while the reprojection doesn't run, the sampler is idle then
    const bool allowed = (current == State::Checking || current == State::Active) &&
                         reader->cameraManager.load(std::memory_order_relaxed) != 0 &&
                         reader->Wanted(GetTickCount64()) && !g_externalCamera.load();

    const auto& matcher = reader->source.Matcher();
    const auto previousPositions = matcher.PositionState();
    const auto result = reader->source.OnRendered(position, up, right, forward, allowed);

    if (matcher.PositionState() != previousPositions)
        LOG_INFO("UE game thread camera: positions {}", PositionsName(matcher.PositionState()));

    if (allowed && result.match.hasPosition)
        std::memcpy(warpPosition, result.match.position, sizeof(result.match.position));

    // Stopped publishing: a present waiting for the next game thread camera stops waiting
    if (result.transition < 0)
        CameraLatch::getInstance().endLive();

    if (result.transition > 0)
    {
        reader->SetState(State::Active);
        LOG_INFO("UE game thread camera: publishing, match rate {:.1f}% over {} frames, lag {:.2f} samples, signs "
                 "forward {:+.0f} right {:+.0f} up {:+.0f}, positions {} (scale {:.3f})",
                 matcher.MatchRate() * 100.0f, matcher.WindowFilled(), matcher.Lag(), matcher.ForwardSign(),
                 matcher.RightSign(), matcher.UpSign(), PositionsName(matcher.PositionState()),
                 matcher.PositionScale());
    }
    else if (result.transition < 0 && current == State::Active)
    {
        reader->SetState(State::Checking, std::format("stopped publishing, match rate {:.1f}%, lag {:.2f} samples",
                                                      matcher.MatchRate() * 100.0f, matcher.Lag()));
    }

    if (result.match.matched)
        LOG_TRACE("UE game thread camera: rendered camera is sample {} with lag {} ({}), seq {}", result.match.id,
                  result.match.lag, result.match.lag > 0 ? "a newer sample was there" : "no newer sample yet",
                  result.handled ? result.seq : 0);
    else
        LOG_TRACE("UE game thread camera: rendered camera matches no sample");

    if (!result.handled)
        return false;

    seq = result.seq;
    return true;
}

void UeCamera::ExternalCameraSeen() { g_externalCamera.store(true, std::memory_order_relaxed); }

bool UeCamera::ExternalCamera() { return g_externalCamera.load(std::memory_order_relaxed); }

UeCamera::Status UeCamera::GetStatus()
{
    Status status;

    if (g_externalCamera.load(std::memory_order_relaxed))
    {
        status.state = State::Disabled;
        status.reason = "the UE4SS mod delivers the camera";
        return status;
    }

    if (!Enabled())
    {
        status.reason = Config::Instance()->ReprojectionUeGameThreadCamera.has_value() ? "disabled in the config"
                                                                                       : "not an Unreal Engine game";
        return status;
    }

    Reader* reader = g_reader.load(std::memory_order_acquire);

    if (reader == nullptr)
    {
        status.reason = "the reprojection isn't running";
        return status;
    }

    status.state = reader->state.load();

    {
        std::lock_guard<std::mutex> lock(reader->statusMutex);
        status.reason = reader->reason;
    }

    std::lock_guard<std::mutex> lock(reader->matchMutex);
    status.matchRate = reader->source.Matcher().MatchRate();
    status.lag = reader->source.Matcher().Lag();
    return status;
}

void UeCamera::Shutdown()
{
    Reader* reader = g_reader.load(std::memory_order_acquire);

    if (reader == nullptr)
        return;

    reader->stop.store(true);
    CameraLatch::getInstance().endLive();

    // At process exit the threads are already gone; on an unload they leave their loops within a few ms, then wait
    // for the loader lock held here to finish exiting, which is outside of this module's code
    for (auto thread : reader->threads)
    {
        if (thread != nullptr)
            WaitForSingleObject(thread, 200);
    }
}
