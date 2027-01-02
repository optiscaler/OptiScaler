#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

// Frames of the monitored boundary. A frame id starts at a boundary once the loop ran half of its frame without our
// sleep since the previous one (a drain loop Peeks many times a frame, again right after the sleep), ids count
// boundaries. Boundaries and Presents come at the same rate, Present p shows frame p - offset: the offset is set so
// the frame is lag - 1 boundaries before the newest, then kept. A boundary thread that isn't the Present thread drifts
// in phase and sometimes has two boundaries between two Presents, counting at each Present would move a frame's end by
// a whole frame back and forth. Off for a while (a rate change, dropped frames) it's set again, soon after a reset.
// With full markers (below) there's no drift: the first boundary after a Present starts a frame, the next Present shows
// it. While pacing, OptiLL's input gets per frame:
//   boundary:              sleep, SIMULATION_START
//   simulation end:        SIMULATION_END
//   first game command:    RENDERSUBMIT_START
//   its Present:           RENDERSUBMIT_END, PRESENT_START
//   that Present's end:    PRESENT_END
// Full markers, the boundary on the Present thread and lag 1: the frame's whole CPU work is between its boundary and
// its Present, the boundary thread's first command recorded there is its own and ends its simulation.
// A pipelined engine (Unreal's game thread, presented by its RHI thread) gets them estimated: the simulation ends when
// the boundary thread enters the candidate's wait (its frame end sync), polls its messages before it or at its next
// boundary, render submit starts at the first game command on another thread once the frame is the next one to render
// (the previous frame's Present returned, with lag 1 its simulation ended). D3D11 and Vulkan have no command hook,
// there it starts as soon as the frame is the next one and its simulation ended, with full markers at the boundary.
// When the Present itself blocks, it starts with that Present or at the simulation end, whichever is later. Whatever is
// still missing at the frame's Present is sent right before.
class FrameMarkers
{
  public:
    enum class Source : uint32_t
    {
        Local = 1,
        FG = 2
    };

    static constexpr uint32_t MaxInFlight = 8;

    // Whether the game reads its input once a loop. Then every read starts a frame, however short our sleep made the
    // loop before it.
    struct ReadRate
    {
        static constexpr uint32_t Window = 60; // Presents
        uint64_t from = 0;
        uint32_t reads = 0;
        bool single = false;
        bool every = false; // One for every Present

        void Count(uint64_t present, bool read = true)
        {
            if (from == 0 || present < from)
            {
                from = present;
                reads = 0;
            }

            if (auto presents = present - from; presents >= Window)
            {
                single = reads * 10 <= presents * 11;
                every = reads * 100 >= presents * 98;
                from = present;
                reads = 0;
            }
            else if (reads + 2 < presents)
            {
                every = false;
            }

            reads += read;
        }
    };

    // OptiScaler's own module range, its command lists and input reads aren't the game's
    static void Init();
    static bool IsOwnCode(void* caller);
    static bool IsPacing() { return _pacing; }
    // Where the last frame's boundary ended, after its sleep
    static uint64_t LastBoundary() { return _lastBoundaryQpc; }

    // A read that only polled the messages. The game waits for its render thread with these, often before the wait that
    // ends the simulation otherwise. Counted as simulation the output sees no queue and doesn't sleep.
    static void OnPoll()
    {
        _polls++;
        OnSimulationEnd();
    }

    // Drops every frame in flight
    static void Reset();
    static void OnMenuOpen(bool open);
    static void SetSource(Source source);
    // Present thread, the calibration's lag and whether the input paces
    static void Configure(uint32_t lag, bool pacing);
    static void OnGamePresent(uint64_t present);
    // Hook thread, at the boundary before the game reads its input
    static void OnBoundary(uint64_t present, bool diagnosticSleep);
    // Any thread recording a D3D12 command list
    static void OnCommandListOp(void* caller);
    // LatencyFleX 2's D3D11 hooks, before a command on the immediate context
    static void OnImmediateCommand();
    // The candidate's wait on any thread, the boundary thread's ends the frame's simulation
    static void OnSimulationEnd();
    // Returns a token owned by the Present call, 0 when no frame matched
    static uint64_t OnPresentBegin(Source source);
    static void OnPresentEnd(Source source, uint64_t token);
    // Present thread, the output's sleeps and the frames' markers while pacing, logged every 240 Presents
    static void LogPacing(uint64_t present, uint64_t qpc);

  private:
    enum class FrameState : uint32_t
    {
        Free,
        AwaitPresent,
        PresentOpen
    };

    struct Frame
    {
        FrameState state = FrameState::Free;
        uint64_t id = 0, originPresent = 0, presentId = 0;
        Source source = Source::Local;
    };

    struct Counters
    {
        std::atomic<uint64_t> started { 0 }, completed { 0 }, abandoned { 0 }, noFrame { 0 }, contention { 0 };
    };

    // Contested observations are dropped, never waited for
    inline static std::mutex _mutex;
    inline static std::array<Frame, MaxInFlight> _frames {};
    inline static uint64_t _lastOrigin = UINT64_MAX, _lastAnchor = UINT64_MAX;
    // The last frame started after a Present without one, under the lock
    inline static bool _missedPresent = false;
    // The last boundary started no frame, too many were waiting for their Present, under the lock
    inline static bool _heldBack = false;
    // Present ordinal minus the frame id it shows, under the lock
    static constexpr int64_t NoOffset = INT64_MIN;
    static constexpr uint32_t ResyncPresents = 30;
    static constexpr uint32_t SettlePresents = 120, SettleResyncPresents = 4; // after a reset
    inline static int64_t _offset = NoOffset;
    inline static uint32_t _offPresents = 0;
    inline static uint64_t _offsetPresents = 0;
    // Where the last frame's boundary ended (after its sleep), its thread and the lock write it
    inline static std::atomic<uint64_t> _lastBoundaryQpc { 0 };
    // How long the loop runs without our sleep, 0 until it's timed, under the lock
    inline static uint64_t _loopQpc = 0, _previousRanQpc = 0;
    // Under the lock too
    inline static ReadRate _readRate {};
    inline static uint64_t _lastReadQpc = 0;

    inline static Counters _count {};
    inline static std::atomic<uint64_t> _frameIdCounter { 0 };
    inline static std::atomic<uint64_t> _gamePresent { 0 }, _gamePresentQpc { 0 }, _presentIntervalQpc { 0 };
    inline static std::atomic<uint32_t> _lag { 1 }, _inFlight { 0 };
    inline static std::atomic<Source> _source { Source::Local };
    inline static std::atomic<bool> _pacing { false }, _resetPending { false }, _awaitBoundary { false };
    inline static std::atomic<bool> _menuOpen { false };
    inline static std::atomic<bool> _fullMarkers { false };
    // The game's commands reach OnCommandListOp, only D3D12's command lists are hooked. A D3D11 game's FG has some too.
    inline static std::atomic<bool> _commandHooks { true };
    // The frame still simulating and the one waiting for its first command, the last ones sent each marker for
    inline static std::atomic<uint64_t> _simFrame { 0 }, _renderFrame { 0 };
    inline static std::atomic<uint64_t> _simStarted { 0 }, _simEnded { 0 }, _renderStarted { 0 };
    // The frame that sleeps at its boundary, until its simulation start is sent. It can't be shown yet.
    inline static std::atomic<uint64_t> _sleeping { 0 };
    // Presents that would have shown a sleeping frame, frames a command would have started before their simulation
    inline static std::atomic<uint64_t> _earlyPresents { 0 }, _earlyCommands { 0 }, _earlyFrame { 0 };
    // How long the last Present took, more than a third of the frame is part of the next one's rendering
    inline static std::atomic<uint64_t> _presentBeginQpc { 0 }, _presentBlockedQpc { 0 };
    inline static std::atomic<bool> _presentBlocks { false };
    inline static std::atomic<uint64_t> _sleepTotal { 0 }, _sleepMax { 0 }, _sleeps { 0 };
    inline static std::atomic<uint64_t> _boundaries { 0 }, _heldBackFrames { 0 }, _polls { 0 },
        _shortestLoop { UINT64_MAX };
    inline static uint64_t _pacingFrom = 0, _pacingQpc = 0;
    inline static std::atomic<uint32_t> _boundaryTid { 0 };
    inline static uintptr_t _moduleStart = 0, _moduleEnd = 0;

    static void RequestReset();
    static void CountSleep(uint64_t slept);
    // Each once and in order, outside the lock
    static void EndSimulation(uint64_t frameId);
    static void StartRender(uint64_t frameId);
    // Without command hooks, after _renderFrame is set: rendering starts once the frame's simulation ended
    static void StartRenderWithoutCommands(uint64_t frameId);
    static void ResetFrames();
    static void UpdateInFlight();
    static void Expire(uint64_t present);
};
