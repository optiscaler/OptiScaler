#include "pch.h"
#include "OptiLLHooks.h"

#include "Calibration.h"
#include "OptiLL.h"
#include "PeekSiteDiscovery.h"
#include "FrameMarkers.h"
#include "WakeGraph.h"

#include <detours/detours.h>
#include <menu/input/input_system_internal.h>
#include <intrin.h>

#include <shared_mutex>

// Attaches or detaches every hook of the options in one transaction
template <typename Apply> static long ApplyHooks(const OptiLLHooks::Options& options, Apply&& apply)
{
    // The input hooks can be installed on another thread, a second transaction fails
    std::scoped_lock detourLock(OptiInput::GetDetourTransactionMutex());
    auto error = DetourTransactionBegin();

    if (error != NO_ERROR)
        return error;

    DetourUpdateThread(GetCurrentThread());
    error = apply(options);

    if (error == NO_ERROR)
        error = DetourTransactionCommit();
    else
        DetourTransactionAbort();

    return error;
}

bool OptiLLHooks::Hook(const Options& options, long& error)
{
    if (_hooked)
        return true;

    error = ApplyHooks(options,
                       [](const Options& o)
                       {
                           auto e = DetourAttach(&(PVOID&) o_WaitForSingleObject, hkWaitForSingleObject);

                           if (e == NO_ERROR)
                               e = DetourAttach(&(PVOID&) o_WaitForSingleObjectEx, hkWaitForSingleObjectEx);

                           if (e == NO_ERROR)
                               e = DetourAttach(&(PVOID&) o_WaitForMultipleObjects, hkWaitForMultipleObjects);

                           if (e == NO_ERROR)
                               e = DetourAttach(&(PVOID&) o_WaitForMultipleObjectsEx, hkWaitForMultipleObjectsEx);

                           if (e == NO_ERROR && o.signals)
                               e = DetourAttach(&(PVOID&) o_SetEvent, hkSetEvent);

                           if (e == NO_ERROR && o.signals)
                               e = DetourAttach(&(PVOID&) o_ReleaseSemaphore, hkReleaseSemaphore);

                           if (e == NO_ERROR && o.sleep)
                               e = DetourAttach(&(PVOID&) o_Sleep, hkSleep);

                           if (e == NO_ERROR && o.sleep)
                               e = DetourAttach(&(PVOID&) o_SleepEx, hkSleepEx);

                           return e;
                       });

    _hooked = error == NO_ERROR;

    if (_hooked)
        _options = options;

    return _hooked;
}

void OptiLLHooks::Unhook()
{
    if (!_hooked)
        return;

    // A thread still in a hook finishes in it, the module stays loaded
    auto error = ApplyHooks(_options,
                            [](const Options& o)
                            {
                                DetourDetach(&(PVOID&) o_WaitForSingleObject, hkWaitForSingleObject);
                                DetourDetach(&(PVOID&) o_WaitForSingleObjectEx, hkWaitForSingleObjectEx);
                                DetourDetach(&(PVOID&) o_WaitForMultipleObjects, hkWaitForMultipleObjects);
                                DetourDetach(&(PVOID&) o_WaitForMultipleObjectsEx, hkWaitForMultipleObjectsEx);

                                if (o.signals)
                                {
                                    DetourDetach(&(PVOID&) o_SetEvent, hkSetEvent);
                                    DetourDetach(&(PVOID&) o_ReleaseSemaphore, hkReleaseSemaphore);
                                }

                                if (o.sleep)
                                {
                                    DetourDetach(&(PVOID&) o_Sleep, hkSleep);
                                    DetourDetach(&(PVOID&) o_SleepEx, hkSleepEx);
                                }

                                return long(NO_ERROR);
                            });

    if (error != NO_ERROR)
    {
        LOG_ERROR("OptiLL: removing the hooks failed: {}", error);
        return;
    }

    _hooked = false;
}

bool OptiLLHooks::RecordsWakes()
{
    auto stage = Calibration::CurrentStage();
    return OptiLL::IsEnabled() && (stage == Calibration::Stage::Discovering ||
                                   stage == Calibration::Stage::HealthCheck || stage == Calibration::Stage::Testing);
}

BOOL WINAPI OptiLLHooks::hkSetEvent(HANDLE handle)
{
    if (RecordsWakes())
        WakeGraph::OnSignal(handle);

    return o_SetEvent(handle);
}

BOOL WINAPI OptiLLHooks::hkReleaseSemaphore(HANDLE handle, LONG count, LPLONG previous)
{
    if (RecordsWakes())
        WakeGraph::OnSignal(handle);

    return o_ReleaseSemaphore(handle, count, previous);
}

template <typename Call>
DWORD OptiLLHooks::ObserveWait(WaitApi api, DWORD timeout, uint32_t flags, void* caller, const HANDLE* handles,
                               Call&& call)
{
    if (_inWait || !OptiLL::IsEnabled() || OptiLL::IsMenuOpen())
        return call();

    // While discovering only input threads are timed, once locked only the selected wait
    auto& pairs = OptiLL::Pairs();
    auto stage = pairs.State();
    auto trace = stage == WaitPeekDiscovery::Stage::Locked
                     ? pairs.AcceptWait((uintptr_t) caller, (uint32_t) api, timeout, flags)
                     : _inputThread && (stage == WaitPeekDiscovery::Stage::Calibrating ||
                                        stage == WaitPeekDiscovery::Stage::Recalibrating);

    auto wakes = RecordsWakes();

    // The swapchain's waitable object throttles the frame by definition, its wait is a site
    auto waitable = OptiLL::FrameLatencyWaitable();
    auto frameWait = false;

    if (waitable != nullptr && handles != nullptr)
    {
        for (DWORD i = 0, count = flags >> 8 & 127; i < std::max<DWORD>(count, 1); ++i)
            frameWait |= handles[i] == waitable;
    }

    if (!trace && !wakes && !frameWait)
        return call();

    // The candidate's wait, on its thread it's the frame's simulation end
    if (trace && stage == WaitPeekDiscovery::Stage::Locked)
        FrameMarkers::OnSimulationEnd();

    _inWait = true;
    auto begin = OptiLL::Now();
    auto result = call();
    auto lastError = GetLastError();
    auto end = OptiLL::Now();

    // Only WAIT_OBJECT_0 (+ index) is evidence, not timeouts, abandons, failures or APCs. A sleep that ran out counts,
    // an APC that cut it short doesn't.
    auto count = (flags >> 8) & 127;
    auto single = api == WaitApi::WaitForSingleObject || api == WaitApi::WaitForSingleObjectEx;
    auto signaled = single || api == WaitApi::Sleep || api == WaitApi::SleepEx ? result == 0 : count && result < count;

    // Who signaled the handle that woke it, a wait for all of them has no one
    if (wakes && signaled && handles != nullptr && (flags & 2) == 0)
        WakeGraph::OnWake(handles[single ? 0 : result]);

    if (trace)
        _witness.valid = signaled && pairs.Observing();

    if (trace && _witness.valid)
    {
        _witness.cycle = pairs.Cycle();
        _witness.returnQpc = end;
        _witness.durationQpc = end - begin;
        _witness.result = result;
        _witness.signature = { (uintptr_t) caller, 0, (uint32_t) api, timeout, flags };
    }

    _inWait = false;

    // After the wait, the delay goes where the game's frame starts. A wait for all of them had it too.
    if (frameWait && signaled && ((flags & 2) != 0 || handles[single ? 0 : result] == waitable))
        OnInputApi(InputApi::FrameLatencyWait, caller);

    SetLastError(lastError);
    return result;
}

static uint32_t WaitFlags(DWORD count, BOOL all, BOOL alertable)
{
    return ((count & 127) << 8) | (all ? 2 : 0) | (alertable ? 1 : 0);
}

DWORD WINAPI OptiLLHooks::hkWaitForSingleObject(HANDLE handle, DWORD timeout)
{
    return ObserveWait(WaitApi::WaitForSingleObject, timeout, 0, _ReturnAddress(), &handle,
                       [&]() { return o_WaitForSingleObject(handle, timeout); });
}

DWORD WINAPI OptiLLHooks::hkWaitForSingleObjectEx(HANDLE handle, DWORD timeout, BOOL alertable)
{
    return ObserveWait(WaitApi::WaitForSingleObjectEx, timeout, alertable ? 1 : 0, _ReturnAddress(), &handle,
                       [&]() { return o_WaitForSingleObjectEx(handle, timeout, alertable); });
}

DWORD WINAPI OptiLLHooks::hkWaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout)
{
    return ObserveWait(WaitApi::WaitForMultipleObjects, timeout, WaitFlags(count, all, FALSE), _ReturnAddress(),
                       handles, [&]() { return o_WaitForMultipleObjects(count, handles, all, timeout); });
}

DWORD WINAPI OptiLLHooks::hkWaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout,
                                                     BOOL alertable)
{
    return ObserveWait(WaitApi::WaitForMultipleObjectsEx, timeout, WaitFlags(count, all, alertable), _ReturnAddress(),
                       handles, [&]() { return o_WaitForMultipleObjectsEx(count, handles, all, timeout, alertable); });
}

void WINAPI OptiLLHooks::hkSleep(DWORD milliseconds)
{
    // Sleep(0) yields in spin loops, no frame boundary
    if (milliseconds == 0)
        return o_Sleep(milliseconds);

    ObserveWait(WaitApi::Sleep, milliseconds, 0, _ReturnAddress(), nullptr,
                [&]()
                {
                    o_Sleep(milliseconds);
                    return DWORD(0);
                });
}

DWORD WINAPI OptiLLHooks::hkSleepEx(DWORD milliseconds, BOOL alertable)
{
    if (milliseconds == 0)
        return o_SleepEx(milliseconds, alertable);

    return ObserveWait(WaitApi::SleepEx, milliseconds, alertable ? 1 : 0, _ReturnAddress(), nullptr,
                       [&]() { return o_SleepEx(milliseconds, alertable); });
}

const char* OptiLLHooks::WaitApiName(uint32_t api)
{
    switch ((WaitApi) api)
    {
    case WaitApi::WaitForSingleObject:
        return "WaitForSingleObject";
    case WaitApi::WaitForSingleObjectEx:
        return "WaitForSingleObjectEx";
    case WaitApi::WaitForMultipleObjects:
        return "WaitForMultipleObjects";
    case WaitApi::WaitForMultipleObjectsEx:
        return "WaitForMultipleObjectsEx";
    case WaitApi::Sleep:
        return "Sleep";
    case WaitApi::SleepEx:
        return "SleepEx";
    }

    return "Unknown";
}

void OptiLLHooks::OnInputApi(InputApi api, void* caller)
{
    // ImGui reads the gamepad once a frame for the FPS overlay too, a perfect but wrong boundary
    if (!OptiLL::IsEnabled() || FrameMarkers::IsOwnCode(caller))
        return;

    _inputThread = true;

    // Reads in a Peek's message dispatch belong to that Peek, menu input is never evidence
    if (api == InputApi::None || _inPeek || OptiLL::IsMenuOpen())
        return;

    auto lastError = GetLastError();

    if (std::shared_lock lock(OptiLL::StateMutex(), std::try_to_lock); lock.owns_lock())
    {
        _inPeek = true;

        auto& sites = OptiLL::Sites();
        auto tid = GetCurrentThreadId();
        auto present = OptiLL::LastPresent();
        auto kind = (uint32_t) api;

        if (Calibration::IsActivePeekSite((uintptr_t) caller, tid, kind) &&
            ObserveSite((uintptr_t) caller, kind, OptiLL::Now(), present))
        {
            FrameMarkers::OnBoundary(present, false);
        }

        if (sites.Observing() && Calibration::CurrentStage() == Calibration::Stage::Discovering)
            sites.Observe({ (uintptr_t) caller, tid, kind }, true, present);

        _inPeek = false;
    }

    SetLastError(lastError);
}

const char* OptiLLHooks::SiteKindName(uint32_t kind)
{
    switch (kind)
    {
    case 0:
        return "PeekMessageA";
    case 1:
        return "PeekMessageW";
    case (uint32_t) InputApi::RawInputData:
        return "GetRawInputData";
    case (uint32_t) InputApi::RawInputBuffer:
        return "GetRawInputBuffer";
    case (uint32_t) InputApi::XInput:
        return "XInputGetState";
    case (uint32_t) InputApi::DirectInputState:
        return "DirectInput GetDeviceState";
    case (uint32_t) InputApi::DirectInputData:
        return "DirectInput GetDeviceData";
    case (uint32_t) InputApi::KeyboardState:
        return "GetKeyboardState";
    case (uint32_t) InputApi::AsyncKeyState:
        return "GetAsyncKeyState";
    case (uint32_t) InputApi::KeyState:
        return "GetKeyState";
    case (uint32_t) InputApi::FrameLatencyWait:
        return "frame latency waitable wait";
    }

    return "Unknown";
}

bool OptiLLHooks::ObserveSite(uintptr_t caller, uint32_t kind, uint64_t begin, uint64_t present)
{
    auto stage = Calibration::CurrentStage();

    if (stage == Calibration::Stage::HealthCheck || stage == Calibration::Stage::Revalidating ||
        stage == Calibration::Stage::Monitoring)
    {
        Calibration::ObservePeekSiteHealth(present, begin);
    }

    // A drain loop Peeks from the same site and reads repeat per key or pad, only the frame's first is its boundary
    if (stage == Calibration::Stage::Testing && Calibration::ObserveOrdinal(present) == 1)
    {
        Calibration::LoopBoundary(present, begin);
        Calibration::Opportunity(begin, { 0, caller, 0, 0, kind });
    }

    return stage == Calibration::Stage::Monitoring || stage == Calibration::Stage::Revalidating;
}

void OptiLLHooks::ClearThread()
{
    _witness = {};
    _inputThread = false;
}

BOOL OptiLLHooks::Peek(PFN_PeekMessage original, bool wide, void* caller, LPMSG msg, HWND hwnd, UINT filterMin,
                       UINT filterMax, UINT removeFlags)
{
    if (!OptiLL::IsEnabled() || _inPeek)
        return original(msg, hwnd, filterMin, filterMax, removeFlags);

    auto lastError = GetLastError();

    // The first Peek after a menu open or close drops this thread's older witnesses
    if (auto generation = _menuGeneration.load(); generation != _threadMenuGeneration)
    {
        ClearThread();
        _threadMenuGeneration = generation;
    }

    // Menu input is never evidence
    if (OptiLL::IsMenuOpen())
    {
        ClearThread();
        SetLastError(lastError);
        return original(msg, hwnd, filterMin, filterMax, removeFlags);
    }

    // Held until the observation is done, a rediscovery waits for it
    std::shared_lock lock(OptiLL::StateMutex(), std::try_to_lock);

    if (!lock.owns_lock())
    {
        SetLastError(lastError);
        return original(msg, hwnd, filterMin, filterMax, removeFlags);
    }

    _inPeek = true;
    auto result =
        PeekLocked(original, wide ? 1 : 0, (uintptr_t) caller, msg, hwnd, filterMin, filterMax, removeFlags, lastError);
    _inPeek = false;
    return result;
}

BOOL OptiLLHooks::PeekLocked(PFN_PeekMessage original, uint32_t wide, uintptr_t caller, LPMSG msg, HWND hwnd,
                             UINT filterMin, UINT filterMax, UINT removeFlags, DWORD lastError)
{
    auto& pairs = OptiLL::Pairs();
    auto& sites = OptiLL::Sites();
    auto tid = GetCurrentThreadId();
    auto isSite = Calibration::IsActivePeekSite(caller, tid, wide);
    auto discovering = sites.Observing();

    if (!pairs.AcceptPeek(caller) && !isSite && !discovering)
    {
        SetLastError(lastError);
        return original(msg, hwnd, filterMin, filterMax, removeFlags);
    }

    _inputThread = true;
    auto begin = OptiLL::Now();
    auto present = OptiLL::LastPresent();
    auto stage = Calibration::CurrentStage();
    auto monitoring = stage == Calibration::Stage::Monitoring || stage == Calibration::Stage::Revalidating;
    auto boundary = false;

    // Pulses only on the frame's first boundary, before the game reads its input
    auto testing = stage == Calibration::Stage::Testing;
    auto checking = testing || stage == Calibration::Stage::HealthCheck;

    if (isSite)
        boundary = ObserveSite(caller, wide, begin, present);

    // First Peek after a signaled wait on this thread
    WaitPeekDiscovery::Signature pair {};
    auto havePair = false;
    uint64_t pairWait = 0; // the original Peek can dispatch messages that wait again on this thread

    if (_witness.valid && _witness.cycle == pairs.Cycle())
    {
        if (begin >= _witness.returnQpc &&
            begin - _witness.returnQpc <= OptiLL::QpcFrequency() * WaitPeekDiscovery::MaxGapMs / 1000)
        {
            pair = _witness.signature;
            pair.peekCaller = caller;
            pairWait = _witness.durationQpc;
            havePair = true;

            // Counted before the delay, a Present during it can't look like a missed boundary
            if (pairs.State() == WaitPeekDiscovery::Stage::Locked)
                pairs.Pair(pair, present, begin, false, false, 0);

            uint32_t candidate = Calibration::NoSample;

            if (pairs.IsSelected(pair) && Calibration::IsCurrentWaitPeek(candidate))
            {
                boundary = boundary || monitoring;
                Calibration::PairStartsLoop(present, begin, true);

                // Only the frame's first pair, later ones in the same frame have short waits
                if (checking && Calibration::ObserveOrdinal(present) == 1)
                {
                    Calibration::ObserveSlack(pairWait);

                    if (testing)
                    {
                        Calibration::LoopBoundary(present, begin);
                        Calibration::Opportunity(begin, pair);
                    }
                }
            }
        }

        // Peeks of the same drain loop aren't new pairs
        _witness.valid = false;
    }

    // While pacing the sleep takes the slack the game waited away, it often skips the wait then, as in the uneven
    // frames of frame generation. The Peek of a pair that's known on its thread alone is the boundary, its health
    // counts it too.
    if (!havePair && (monitoring || stage == Calibration::Stage::HealthCheck) &&
        (Calibration::CurrentIsKnown() || (monitoring && FrameMarkers::IsPacing())))
    {
        uint32_t candidate = Calibration::NoSample;
        WaitPeekDiscovery::Signature selected {};

        if (Calibration::IsCurrentWaitPeek(candidate) && pairs.SelectedSignature(selected) &&
            selected.peekCaller == caller && tid == Calibration::CurrentThread())
        {
            if (Calibration::PairStartsLoop(present, begin, false))
            {
                pairs.Pair(selected, present, begin, false, false, 0);
                boundary = monitoring;
            }
        }
    }

    if (boundary)
        FrameMarkers::OnBoundary(present, false);

    SetLastError(lastError);
    auto found = original(msg, hwnd, filterMin, filterMax, removeFlags);
    auto error = GetLastError();

    if (discovering && stage == Calibration::Stage::Discovering)
        sites.Observe({ caller, tid, wide, filterMin, filterMax, removeFlags }, found != 0, present);

    if (havePair && pairs.State() != WaitPeekDiscovery::Stage::Locked)
        pairs.Pair(pair, present, begin, found != 0, (removeFlags & PM_REMOVE) != 0, pairWait);

    SetLastError(error);
    return found;
}

void OptiLLHooks::Delay(uint64_t qpc)
{
    // One high resolution timer per thread, closed with it
    struct Timer
    {
        HANDLE handle =
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer()
        {
            if (handle != nullptr)
                CloseHandle(handle);
        }
    };

    thread_local Timer timer;

    auto frequency = OptiLL::QpcFrequency();
    auto end = OptiLL::Now() + qpc;

    // Timer for all but the last 0.5 ms, then spin, independent of the game's timer resolution. The original wait
    // keeps it out of our own wait hook.
    if (auto spin = frequency / 2000; timer.handle != nullptr && qpc > spin)
    {
        LARGE_INTEGER due {};
        due.QuadPart = -int64_t((qpc - spin) * 10000000 / frequency);

        if (SetWaitableTimerEx(timer.handle, &due, 0, nullptr, nullptr, nullptr, 0))
            o_WaitForSingleObject(timer.handle, INFINITE);
    }

    while (OptiLL::Now() < end)
        YieldProcessor();
}
