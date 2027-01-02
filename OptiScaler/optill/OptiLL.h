#pragma once

#include "SysUtils.h"
#include "OptiTypes.h"

#include <atomic>
#include <shared_mutex>
#include <string>

class WaitPeekDiscovery;
class PeekSiteDiscovery;

// Experimental low latency input that finds the game's per-frame input boundary without engine specific addresses:
// signaled wait -> PeekMessage pairs and recurring PeekMessage sites are discovered, health checked, A/B tested and
// monitored. The monitored boundary paces through OptiScaler's low latency outputs (FrameMarkers).
// Runs only while it's the selected low latency input on a supported game.
class OptiLL
{
  public:
    enum class PresentSource : uint32_t
    {
        Local = 1,
        FG = 2
    };

    // The game's Present on OptiScaler's swapchain wrappers, only the outermost one counts. While FG is active it's the
    // FG swapchain's, FG's presenter shows every frame, generated ones too, through the local one.
    class PresentScope
    {
      public:
        explicit PresentScope(UINT flags, PresentSource source = PresentSource::Local);
        ~PresentScope();

      private:
        PresentSource _source;
        bool _counted;
    };

    // The real Present OptiScaler issues on the local or FG swapchain
    class SwapchainPresentScope
    {
      public:
        SwapchainPresentScope(PresentSource source, bool willPresent);
        ~SwapchainPresentScope();

      private:
        PresentSource _source;
        uint64_t _token;
    };

    // The API the game renders with, NotSelected when it isn't supported (reprojection FG) or known yet
    static API GameApi();
    static bool Supported() { return GameApi() != API::NotSelected; }

    // The game recording a D3D12 command list, the frame's render submit start
    static void OnCommandListOp(void* caller);
    // Once per game frame, where the upscaler is evaluated
    static void OnUpscale();

    // An Unreal UE4SS mod's tick start and end (UeLowLatency), a reference for the boundary and the simulation end
    static void OnEngineTick(bool start);
    // FrameMarkers, a frame's boundary and simulation end on the boundary thread
    static void ReferenceBoundary(uint64_t qpc);
    static void ReferenceSimEnd(uint64_t qpc);
    static void LogReference();

    static void SetMenuOpen(bool open);
    static void SetFGActive(bool active);

    // One line for the menu and the FPS overlay
    static std::string StatusText();

    // Forgets every candidate and discovers again once the game is back in gameplay
    static void Recalibrate();

    // Shared with the rest of OptiLL
    static bool IsEnabled() { return _enabled; }
    static bool IsSelected() { return _selected; }
    static bool IsMenuOpen() { return _menuOpen; }
    static uint64_t LastPresent() { return _lastPresent; }
    static uint32_t PresentThread() { return _presentTid; }

    // The swapchain's frame latency waitable object as given to the game, a wait on it starts the frame
    static void SetFrameLatencyWaitable(HANDLE handle) { _frameLatencyWaitable = handle; }
    static HANDLE FrameLatencyWaitable() { return _frameLatencyWaitable; }
    static uint64_t QpcFrequency() { return _qpcFrequency; }
    static uint64_t Seed() { return _seed; }
    static uint64_t Now();
    // Foreground and menu closed, a syscall
    static bool PollForeground();
    static WaitPeekDiscovery& Pairs();
    static PeekSiteDiscovery& Sites();
    // Hooks hold it shared while they use the candidate plan or the discovery tables, a restart takes it exclusive
    static std::shared_mutex& StateMutex() { return _stateMutex; }

  private:
    inline static std::atomic<bool> _running { false };
    inline static std::atomic<bool> _selected { false };
    inline static std::atomic<bool> _enabled { false }; // running and selected
    inline static std::atomic<bool> _menuOpen { false };
    inline static std::atomic<bool> _fgActive { false };
    inline static std::atomic<uint64_t> _lastPresent { 0 }; // observed game Presents, not frame ids
    inline static std::atomic<long> _hookError { 0 };
    inline static std::atomic<uint32_t> _presentTid { 0 };
    inline static std::atomic<HANDLE> _frameLatencyWaitable { nullptr };

    // Unreal tick reference, logged every RefFrames boundaries
    static constexpr uint32_t RefFrames = 240;
    inline static std::atomic<uint64_t> _tickStartQpc { 0 }, _lastSimEndQpc { 0 };
    inline static std::atomic<uint32_t> _tickTid { 0 };
    inline static std::array<int64_t, RefFrames> _refBoundary {}, _refTickEnd {};
    inline static std::atomic<uint32_t> _refBoundaries { 0 }, _refTickEnds { 0 }, _refSameThread { 0 };
    inline static uint64_t _qpcFrequency = 0;
    inline static uint64_t _seed = 0;
    inline static bool _startAttempted = false;
    inline static std::shared_mutex _stateMutex;
    inline static thread_local uint32_t _presentDepth = 0;

    static void Start();
    // Deselected: hooks and the exception handler out, selecting it again starts over
    static void Stop();
    static void UpdateSelection(bool selected);
    static void GamePresent(PresentSource source);
    static void GamePresentEnd();
};
