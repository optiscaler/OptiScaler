#pragma once

#include "CandidateQueue.h"
#include "FrameMarkers.h"

#include <Config.h>

#include <mutex>
#include <string>

// Tests the candidate queue one by one: a live health check, then delay tests on the first Peek of the frame, then
// monitors the first confirmed candidate, the rest isn't tested.
//
// Loop test, first: a delay inside the frame's slack moves no Present, it has to come out of the candidate thread's
// waits instead. A loop paced by the frame keeps its period from boundary to boundary and waits that much less, a loop
// running on its own clock gets longer by the delay. Waiting is the time the thread doesn't run (its cycle time), any
// wait, sleep or lock. The delay is half of what the thread waits per frame, at most 3 ms, nothing to see on screen. A
// candidate that fails it gets the pulse test.
//
// Pulse test: on sparse frames the boundary is delayed or not, in pairs of one each in random order so a changing
// scene cancels out. A delay at the real frame boundary that's longer than the frame's slack has to show up in one of
// the next Present intervals, its lag is the pipeline depth. A loop that isn't the frame's never moves a Present.
// Smaller delays hide in the slack: a wait -> Peek pair's wait is that slack, so the first delay is the measured wait
// + 2 ms (T/2 without a wait), the second 0.8 T. The verdict sums each pair's difference over the whole window, the
// delay has to show up somewhere in it, so no lag is picked after the fact.
//
// Burst, the last pulse level: a pipelined engine queues frames ahead of the GPU, one late frame is absorbed by the
// queue and moves no Present even at a real boundary. The burst delays BurstFrames frames in a row so the queue runs
// dry, a loop that doesn't feed the frames still moves nothing.
//
// Lag test, after a confirmation that didn't measure the lag on a thread other than the Present thread: a few single
// pulses longer than the thread's waits plus the frames the GPU has queued. Frames before the delayed one are queued
// already, the first late Present is the delayed frame's, its position is the lag. Visible hitches, once per game.
//
// Both pulse levels also watch the upscaler's evaluate, recorded on the render thread before the frame's GPU work: a
// delay shows up there before the GPU queue can hide it. Present is used first, only it measures the lag.
//
// A confirmed candidate is saved (OptiScaler.ini, by module + RVA, not by thread). Next launch it
// goes first and only needs the health check. Recalibrate tests from scratch.
//
// Frame stamps are observed Present ordinals, not game frame ids. The Present thread owns transitions, hooks only take
// pulses (Opportunity).
class Calibration
{
  public:
    enum class Stage : uint32_t
    {
        Off,
        Discovering,
        HealthCheck,
        Testing,
        Cancelled,
        Recovering,
        Revalidating,
        Monitoring,
        NoCandidate
    };

    enum class Fault : uint32_t
    {
        None,
        FGChanged,
        CandidateLost,
        DelayOvershoot,
        SampleBudget,
        SafetyChanged
    };

    static constexpr uint32_t PulseSpacing = 12;  // Presents between pulse slots
    static constexpr uint32_t ResponseWindow = 4; // Present intervals recorded after a pulse
    static constexpr uint32_t BurstFrames = 6;    // frames the burst delays in a row
    static constexpr uint32_t MaxWindow = ResponseWindow + BurstFrames - 1;
    static constexpr uint32_t PairsPerLevel = 12; // one delayed and one control pulse each
    static constexpr uint32_t Levels = 3;         // the loop test, a pulse, a burst
    static constexpr uint32_t LagLevel = Levels;  // while pacing, only to measure the lag
    static constexpr uint32_t LagPairs = 6;
    static constexpr uint32_t MaxLagTests = 3;
    static constexpr uint32_t LagSettlePresents = 240; // of pacing before the lag test
    static constexpr uint32_t LagWindow = 5;
    static constexpr uint32_t LagMaxDelayUs = 60000;
    static constexpr uint32_t LoopDelayUs = 3000;
    static constexpr uint32_t LoopWaitPresents = 240; // for the thread's waits to be known, then the pulse test
    static constexpr uint32_t SlackMarginUs = 2000;
    static constexpr uint32_t MinDelayUs = 1000;
    static constexpr uint32_t MaxDelayUs = 20000;
    static constexpr uint32_t SteadyPresents = 480; // for a steady frame time, then an uneven one has to do
    // Per discovery cycle, enough for every candidate to fail every level
    static constexpr uint32_t MaxSamples =
        CandidateQueue::MaxCandidates * Levels * PairsPerLevel * 2 + LagPairs * 2 * MaxLagTests;
    static constexpr uint32_t MonitorWindow = 120;
    static constexpr uint32_t RetryCooldown = 240;    // eligible Presents a faulted candidate waits
    static constexpr uint32_t RelearnCooldown = 480;  // eligible Presents before rediscovery
    static constexpr uint32_t MaxDiscoveryCycles = 4; // then passive for the session
    static constexpr uint32_t NoSample = UINT32_MAX;

    struct Sample
    {
        uint64_t present = 0, beginQpc = 0, endQpc = 0, delayQpc = 0;
        uint64_t periodQpc = 0;  // loop test: to the candidate's next boundary
        uint64_t blockedQpc = 0; // loop test: the thread's waits until then
        uint32_t candidate = 0, level = 0, pair = 0;
        uint32_t window = ResponseWindow; // intervals this level records
        bool treated = false;
        std::array<std::atomic<uint64_t>, MaxWindow> intervals {};
        std::array<std::atomic<uint64_t>, MaxWindow> upscale {}; // upscaler evaluate intervals after the pulse
        std::atomic<uint32_t> upscaleCount { 0 };
        std::atomic<bool> complete { false }, invalidated { false };
    };

    struct Result
    {
        CandidateQueue::Outcome outcome = CandidateQueue::Outcome::Pending;
        uint32_t healthPresents = 0, healthMatches = 0;
        uint32_t delayUs = 0, lag = 0, wins = 0, pulses = 0;
        int64_t responseUs = 0;
        bool loop = false;       // confirmed by the loop test
        bool lagAssumed = false; // the loop test and a burst don't measure it
        bool lagTested = false;  // the lag test ran while pacing, it's assumed still when it couldn't be measured
        uint32_t frames = 1;     // frames delayed in a row
        bool upscale = false;    // the response was seen at the upscaler, not at Present
        bool saved = false;      // confirmed in an earlier launch
        int64_t periodUs = 0, blockedUs = 0;
    };

    // Ordinal of the boundary within one observed Present, at most one winner per Present and ordinal
    class Occurrence
    {
      public:
        void Reset() { _packed = 0; }

        uint32_t Observe(uint64_t present)
        {
            if (present == 0 || present > (UINT64_MAX >> 8))
                return 0;

            auto old = _packed.load();

            for (int attempt = 0; attempt < 64; ++attempt)
            {
                auto seen = old >> 8;
                auto ordinal = uint32_t(old & 255);

                if (seen > present || (seen == present && ordinal == 255))
                    return 0;

                ordinal = seen == present ? ordinal + 1 : 1;

                if (_packed.compare_exchange_weak(old, (present << 8) | ordinal))
                    return ordinal;
            }

            return 0;
        }

      private:
        std::atomic<uint64_t> _packed { 0 };
    };

    // Present thread
    static void Start();
    // True once per discovery cycle, on its first eligible Present
    static bool ConsumeFirstEligible() { return _awaitingFirstEligible.exchange(false); }
    static void Present(uint64_t qpc, uint64_t present, bool eligible);
    static void ServiceRelearn(uint64_t qpc, bool eligible);
    static void OnFGChanged(bool active);

    // From the menu, starts over on the next eligible Present even past the cycle limit
    static void RequestRelearn() { _relearnRequested = true; }

    // Hooks, called while holding OptiLL::StateMutex() shared
    static bool IsActivePeekSite(uintptr_t caller, uint32_t tid, uint32_t wide);
    static bool IsCurrentWaitPeek(uint32_t& candidate);
    // The current candidate's thread, 0 when unknown
    static uint32_t CurrentThread() { return _current < _count ? CandidateThread(_current) : 0; }
    static void ObservePeekSiteHealth(uint64_t present, uint64_t qpc);
    // Once for every read at the current candidate's call site, on its thread
    static bool StartsLoop(uint64_t qpc);
    // The same for a wait -> Peek candidate, whether its wait came right before
    static bool PairStartsLoop(uint64_t present, uint64_t qpc, bool waited);
    // The current wait -> Peek candidate's wait, its slack
    static void ObserveSlack(uint64_t waitQpc);
    // First Peek of the frame at the candidate boundary
    static void Opportunity(uint64_t qpc, const WaitPeekDiscovery::Signature& signature);
    static uint32_t ObserveOrdinal(uint64_t present) { return _ordinal.Observe(present); }
    // The lag test's next pulse, taken before the boundary's sleep and delayed after it. nullptr when none is due.
    static Sample* BeginLagPulse(uint64_t present);
    static void EndLagPulse(Sample& sample);
    // The candidate's frame boundary while testing, before Opportunity
    static void LoopBoundary(uint64_t present, uint64_t qpc);

    // The upscaler's evaluate, once per game frame on the thread recording it
    static void OnUpscale(uint64_t qpc);

    // Any thread
    static Stage CurrentStage() { return _stage; }
    static uint32_t CurrentCandidate() { return _current; }
    static uint32_t CandidateCount() { return _count; }

    // Every discovery cycle found nothing: frames start when the game's Present returns, less gained on a pipelined
    // engine than at its input boundary but paced. Recalibrate starts over.
    static bool HasConfirmed() { return _best != NoSample; }
    // Any thread, the current candidate was confirmed before
    static bool CurrentIsKnown() { return _currentKnown; }
    static bool PresentFallback() { return _stage == Stage::NoCandidate && _discoveryCycles >= MaxDiscoveryCycles; }

    // Present thread, how many Presents after its boundary the current confirmed candidate's frame is shown
    static uint32_t SelectedLag()
    {
        if (auto lag = LagOverride())
            return lag;

        auto current = _current.load();
        return current < _completed ? std::max(1u, _results[current].lag) : 1;
    }

    // The user's, 0 is the measured or assumed one
    static uint32_t LagOverride() { return Config::Instance()->OptiLLPresentLag.value_or_default(); }
    static const char* LevelName(uint32_t level);
    static uint32_t LevelPairs(uint32_t level) { return level == LagLevel ? LagPairs : PairsPerLevel; }
    static void CandidateFault(Fault fault, uint32_t candidate = NoSample);
    static bool SamplePending() { return _inFlight != 0; }

    static const char* StageName(Stage stage);
    static const char* FaultName(Fault fault);

  private:
    // Test
    inline static std::array<Sample, MaxSamples> _samples {};
    inline static std::atomic<Stage> _stage { Stage::Off };
    inline static std::atomic<bool> _awaitingFirstEligible { false };
    inline static uint64_t _seed = 0;
    inline static std::atomic<uint32_t> _samplesUsed { 0 }, _inFlight { 0 }, _overshoots { 0 };
    inline static std::atomic<uint32_t> _open { NoSample };     // sample still collecting its response
    inline static std::atomic<uint32_t> _openLoop { NoSample }; // loop test sample waiting for the next boundary
    inline static std::atomic<uint32_t> _burst { NoSample };    // treated sample still delaying frames
    inline static std::atomic<uint32_t> _burstDelayed { 0 }, _window { ResponseWindow };
    inline static std::atomic<uint64_t> _burstLastPresent { 0 };
    inline static std::atomic<uint32_t> _openUpscale { NoSample };
    inline static std::atomic<uint64_t> _lastUpscaleQpc { 0 };
    inline static std::atomic<uint32_t> _loopTid { 0 };
    // The candidate thread's QPC and cycle time where its waits are counted from, written by it
    inline static std::atomic<uint64_t> _loopFromQpc { 0 }, _loopFromCycles { 0 }, _lastLoopPresent { 0 };
    // Converts cycle time, the TSC against QPC since Start()
    inline static uint64_t _startTsc = 0, _startQpc = 0;
    // The thread's waits per frame, written by its thread
    inline static std::array<std::atomic<uint64_t>, 32> _loopWaits {};
    inline static std::atomic<uint32_t> _loopWaitCount { 0 };
    inline static std::atomic<uint32_t> _level { 0 }, _slots { 0 }, _levelPresents { 0 };
    inline static std::atomic<bool> _pairStartsTreated { false };
    inline static std::atomic<uint64_t> _delayQpc { 0 }, _pulseOffset { 0 }, _lastPulseStamp { 0 };
    inline static uint64_t _levelFrameQpc = 0; // frame time the current level was sized with

    // Waits of the current wait -> Peek candidate, written by its thread
    inline static std::array<std::atomic<uint64_t>, 64> _slack {};
    inline static std::atomic<uint32_t> _slackCount { 0 };
    inline static std::atomic<uint32_t> _candidateTid { 0 };
    inline static Occurrence _ordinal {};
    // Taking a pulse and the Present thread's transitions never overlap
    inline static std::mutex _sampleMutex;

    // Present intervals for the frame time, Present thread
    inline static uint64_t _prevPresentQpc = 0;
    inline static std::array<uint64_t, 32> _intervals {};
    inline static uint32_t _intervalCount = 0;

    // Candidates, the plan only changes under OptiLL::StateMutex()
    inline static CandidateQueue::Plan _plan {};
    inline static std::array<Result, CandidateQueue::MaxCandidates> _results {};
    inline static std::atomic<uint32_t> _count { 0 }, _current { NoSample }, _completed { 0 }, _best { NoSample };
    inline static std::atomic<uint32_t> _siteHealthPresents { 0 }, _siteHealthHits { 0 };
    inline static std::atomic<uint64_t> _siteHealthLastStamp { 0 };
    inline static std::atomic<uint64_t> _siteReads { 0 }, _lastReadQpc { 0 };
    inline static FrameMarkers::ReadRate _waitRate {};
    inline static uint64_t _siteReadsUsed = 0; // Present thread
    inline static uint32_t _siteKnownHits = 0; // Present thread

    // Supervisor
    inline static std::atomic<uint64_t> _eligible { 0 }, _faultWord { 0 };
    inline static std::atomic<bool> _blocked { false };
    inline static std::array<std::atomic<uint64_t>, CandidateQueue::MaxCandidates> _quarantineUntil {};
    inline static std::atomic<uint64_t> _monitorPresentBase { 0 }, _monitorHitBase { 0 };

    // Relearn, Present thread
    inline static std::atomic<uint32_t> _discoveryCycles { 0 };
    inline static std::atomic<bool> _relearnRequested { false };
    inline static uint64_t _relearnIdleSince = 0;

    // The saved candidate, Present thread
    inline static bool _savedLoaded = false;
    // The lag test, the counts on the Present thread
    inline static std::atomic<bool> _lagTesting { false };
    inline static uint32_t _lagSettled = 0, _lagTests = 0;
    inline static std::string _savedKey;
    // Asked for from the menu: the saved one is tested like the others, it's back when none of them passes
    inline static bool _ignoreSaved = false;
    inline static std::atomic<bool> _currentKnown { false };
    inline static Result _savedResult {};

    static void Cancel();
    static void ResetTest();
    static bool StartLevel(uint32_t level);
    static bool EnterCandidate(uint32_t index);
    static void NoCandidateLeft();
    static bool BeginRevalidation(uint32_t candidate);
    static bool TryRevalidate(uint32_t skip = NoSample);
    static void AdvanceCandidate();
    static void CompleteCandidate(CandidateQueue::Outcome outcome, const Result* test = nullptr);
    static void RecordResponse(uint64_t present, uint64_t interval);
    static void CloseLoop(uint32_t index, uint64_t present, uint64_t qpc, uint64_t blocked);
    static bool LoopWaitsQpc(uint64_t& waits);
    // The burst's next frame, on the candidate's thread
    static void ContinueBurst(uint32_t index, uint64_t present, uint32_t trial);
    // From here the candidate thread's waits are counted, returns what it waited since the last mark
    static uint64_t MarkLoop(uint64_t qpc);
    static Sample* TakeSample(uint32_t candidate, uint64_t present, uint64_t qpc);
    static void StopLagTest();
    static void ServiceLag(uint32_t candidate);
    static void FinishLevel(uint32_t candidate);
    static uint32_t CollectPairs(uint32_t candidate, uint32_t level, std::array<const Sample*, PairsPerLevel>& treated,
                                 std::array<const Sample*, PairsPerLevel>& control);
    static bool Evaluate(uint32_t candidate, uint32_t level, Result& result);
    static bool EvaluateLoop(uint32_t candidate, Result& result);
    static bool EvaluateLag(uint32_t candidate, uint32_t& lag);
    static uint32_t CandidateThread(uint32_t candidate);
    static uint32_t LoopThread();
    static void Recover(uint64_t eligibleOrdinal);
    static void Supervise(Stage stage, uint64_t eligibleOrdinal);
    static uint64_t FrameTimeQpc();
    static uint64_t SlackQpc();
    static void LogCandidate(uint32_t index);
    static std::string CandidateKey(const CandidateQueue::Candidate& c);
    static bool MatchesSaved(const CandidateQueue::Candidate& c);
    // Also usable without a test
    static bool IsSaved(uint32_t index) { return !_ignoreSaved && MatchesSaved(_plan.slots[index]); }
    static void AddSaved(const WaitPeekDiscovery::Ranking& pairs, const PeekSiteDiscovery::Ranking& sites);
    static void ResetSiteHealth();
    static void CountSitePresent(bool known, uint32_t& presents, uint32_t& hits);
    static void LoadSaved();
    static void Save(uint32_t index, const Result& result);

    static uint64_t Mix(uint64_t x)
    {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ull;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebull;
        return x ^ (x >> 31);
    }
};
