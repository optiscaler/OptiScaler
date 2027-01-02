#pragma once

#include "SysUtils.h"

#include "WaitPeekDiscovery.h"

// Wait hooks and PeekMessage observation for OptiLL. Every hook calls the original exactly once and keeps its
// result and LastError. Only atomics and thread locals on these paths, no allocation, I/O or blocking locks.
class OptiLLHooks
{
  public:
    using PFN_PeekMessage = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);

    // Sites are told apart by kind: PeekMessageA 0, PeekMessageW 1, the input reads from 2
    enum class InputApi : uint32_t
    {
        None = 0,
        RawInputData = 2,
        RawInputBuffer,
        XInput,
        DirectInputState,
        DirectInputData,
        KeyboardState,
        AsyncKeyState,
        KeyState,
        FrameLatencyWait // a wait on the swapchain's waitable object returned
    };

    // Which hooks to install, [OptiLowLatency] in the ini turns groups off to find one that hurts a game
    struct Options
    {
        bool sleep = true;   // Sleep and SleepEx as pair openers
        bool signals = true; // SetEvent and ReleaseSemaphore for the wake graph
    };

    static bool Hook(const Options& options, long& error);
    // Every hook out, a deselected OptiLL costs nothing
    static void Unhook();

    // OptiScaler's PeekMessageA/W hooks call this in place of the original, caller is their _ReturnAddress()
    static BOOL Peek(PFN_PeekMessage original, bool wide, void* caller, LPMSG msg, HWND hwnd, UINT filterMin,
                     UINT filterMax, UINT removeFlags);

    // Raw input, XInput, DirectInput, key state and GetMessage mark the calling thread as an input thread. Reads with
    // an api are also input sites, observed like Peek sites, caller is the hook's _ReturnAddress().
    static void OnInputApi(InputApi api = InputApi::None, void* caller = nullptr);
    static const char* SiteKindName(uint32_t kind);
    static const char* WaitApiName(uint32_t api);

    // Drops every thread's wait witness on its next Peek
    static void MenuTransition() { _menuGeneration++; }

    // This thread holds OptiLL::StateMutex() shared, e.g. a game presenting from its WndProc during Peek
    static bool InPeek() { return _inPeek; }

    // Precise delay on the calling thread, QPC ticks
    static void Delay(uint64_t qpc);

  private:
    enum class WaitApi : uint32_t
    {
        WaitForSingleObject = 1,
        WaitForSingleObjectEx = 2,
        WaitForMultipleObjects = 3,
        WaitForMultipleObjectsEx = 4,
        // A frame limiter's sleep is a wait too, Unreal's game thread throttles with it
        Sleep = 5,
        SleepEx = 6
    };

    // The last signaled wait on this thread, used by the first Peek after it
    struct WaitWitness
    {
        bool valid = false;
        uint32_t cycle = 0;
        WaitPeekDiscovery::Signature signature {};
        uint64_t returnQpc = 0;
        uint64_t durationQpc = 0;
        uint32_t result = 0;
    };

    inline static decltype(&WaitForSingleObject) o_WaitForSingleObject = &WaitForSingleObject;
    inline static decltype(&WaitForSingleObjectEx) o_WaitForSingleObjectEx = &WaitForSingleObjectEx;
    inline static decltype(&WaitForMultipleObjects) o_WaitForMultipleObjects = &WaitForMultipleObjects;
    inline static decltype(&WaitForMultipleObjectsEx) o_WaitForMultipleObjectsEx = &WaitForMultipleObjectsEx;
    inline static bool _hooked = false;
    inline static Options _options {};
    inline static decltype(&SetEvent) o_SetEvent = &SetEvent;
    inline static decltype(&::Sleep) o_Sleep = &::Sleep;
    inline static decltype(&::SleepEx) o_SleepEx = &::SleepEx;
    inline static decltype(&ReleaseSemaphore) o_ReleaseSemaphore = &ReleaseSemaphore;

    inline static std::atomic<uint64_t> _menuGeneration { 0 };
    inline static thread_local uint64_t _threadMenuGeneration = 0;
    inline static thread_local bool _inputThread = false;
    inline static thread_local bool _inWait = false;
    inline static thread_local bool _inPeek = false;
    inline static thread_local WaitWitness _witness {};

    static DWORD WINAPI hkWaitForSingleObject(HANDLE handle, DWORD timeout);
    static DWORD WINAPI hkWaitForSingleObjectEx(HANDLE handle, DWORD timeout, BOOL alertable);
    static DWORD WINAPI hkWaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout);
    static DWORD WINAPI hkWaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout,
                                                   BOOL alertable);
    static BOOL WINAPI hkSetEvent(HANDLE handle);
    static BOOL WINAPI hkReleaseSemaphore(HANDLE handle, LONG count, LPLONG previous);
    static void WINAPI hkSleep(DWORD milliseconds);
    static DWORD WINAPI hkSleepEx(DWORD milliseconds, BOOL alertable);

    // While a candidate is found and tested, not while monitoring
    static bool RecordsWakes();

    template <typename Call>
    static DWORD ObserveWait(WaitApi api, DWORD timeout, uint32_t flags, void* caller, const HANDLE* handles,
                             Call&& call);
    static void ClearThread();
    // The current candidate's site was hit, returns whether it's the monitored boundary
    static bool ObserveSite(uintptr_t caller, uint32_t kind, uint64_t begin, uint64_t present);
    static BOOL PeekLocked(PFN_PeekMessage original, uint32_t wide, uintptr_t caller, LPMSG msg, HWND hwnd,
                           UINT filterMin, UINT filterMax, UINT removeFlags, DWORD lastError);
};
