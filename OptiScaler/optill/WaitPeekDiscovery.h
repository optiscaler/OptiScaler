#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

// Discovers the signaled wait -> first PeekMessage pairs that recur once per game frame, then tracks the selected
// pair per Present. Hooks call AcceptWait/AcceptPeek/Pair concurrently, the Present thread owns everything else.
// Restart() needs every hook out of the table (OptiLL::_stateMutex).
class WaitPeekDiscovery
{
  public:
    enum class Stage : uint32_t
    {
        Idle,
        Calibrating,
        Locked,
        Recalibrating,
        Unqualified
    };

    enum class Reason : uint32_t
    {
        None,
        Selected,
        MultipleCandidates,
        InsufficientEvidence,
        TableFull,
        MissedPresents,
        Restarted
    };

    // Repeated availability per Present, not frame ownership
    enum class Cadence : uint32_t
    {
        Unknown,
        FrameCadence,
        MultiHit,
        Incomplete
    };

    enum class Gate : uint32_t
    {
        Qualified,
        TooFewPairs,
        TooFewPresents,
        LowCoverage,
        TooFewEpochs
    };

    struct Signature
    {
        uintptr_t waitCaller = 0;
        uintptr_t peekCaller = 0;
        uint32_t waitApi = 0;
        uint32_t timeoutMs = 0;
        uint32_t waitFlags = 0;

        bool operator==(const Signature& o) const
        {
            return waitCaller == o.waitCaller && peekCaller == o.peekCaller && waitApi == o.waitApi &&
                   timeoutMs == o.timeoutMs && waitFlags == o.waitFlags;
        }
    };

    struct Report
    {
        Signature signature {};
        uint64_t hits = 0;
        uint64_t distinctPresents = 0;
        uint64_t retrieved = 0;
        uint64_t removeRequested = 0;
        uint64_t blocked100us = 0;
        uint32_t epochs = 0;
        uint32_t coveragePercent = 0;
        uint32_t uniquePercent = 0; // distinct Presents / hits
        uint32_t score = 0;         // 0..100, ranking only
        Cadence cadence = Cadence::Unknown;
        Gate gate = Gate::TooFewPairs;
    };

    struct Ranking
    {
        static constexpr size_t MaxReported = 8;
        uint32_t observed = 0;
        uint32_t reported = 0;
        std::array<Report, MaxReported> ranked {};
    };

    struct Metrics
    {
        Stage stage = Stage::Idle;
        Reason reason = Reason::None;
        uint32_t cycle = 0;
        uint32_t slotsUsed = 0;
        uint64_t overflows = 0;
        uint64_t pairs = 0;
        uint64_t discoveryPresents = 0; // frozen at lock
        uint64_t lockedPresents = 0;
        uint64_t lockedPresentsWithMatch = 0;
        Cadence cadence = Cadence::Unknown;
        Signature selected {};
    };

    static constexpr uint32_t MaxCandidates = 128;
    static constexpr uint32_t DiscoverySeconds = 25; // hard limit
    static constexpr uint32_t TargetPresents = 240;
    static constexpr uint32_t MinDiscoveryMs = 1500;
    static constexpr uint32_t EpochMs = 500;
    static constexpr uint32_t MinPresents = 50;
    static constexpr uint32_t MinPairs = 60;
    static constexpr uint32_t MinDistinctPresents = 40;
    static constexpr uint32_t MinEpochs = 3;
    static constexpr uint32_t MaxGapMs = 5;        // wait return -> Peek
    static constexpr uint32_t MissThreshold = 120; // eligible Presents without the locked pair

    Stage State() const { return _stage; }
    uint32_t Cycle() const { return _cycle; }

    bool Observing() const
    {
        auto stage = State();
        return stage == Stage::Calibrating || stage == Stage::Locked || stage == Stage::Recalibrating;
    }

    void Begin(uint64_t qpc, uint64_t frequency)
    {
        _frequency = frequency ? frequency : 1;
        BeginCycle(qpc, Stage::Calibrating, Reason::None);
    }

    // Forgets every signature so a changed workload retries all of them
    void Restart(uint64_t qpc, uint64_t frequency)
    {
        _stage = Stage::Idle;
        _selected = nullptr;

        for (auto& slot : _slots)
        {
            slot.key = 0;
            slot.signature = {};
            slot.hits = 0;
            slot.frames = 0;
            slot.retrieved = 0;
            slot.removeRequested = 0;
            slot.blocked100us = 0;
            slot.lastFrameKey = 0;
            slot.epochTagAndMask = 0;
        }

        _frequency = frequency ? frequency : 1;
        BeginCycle(qpc, Stage::Calibrating, Reason::Restarted);
    }

    // Menu time is neither evidence nor part of the discovery time limit
    void MenuPause(bool open, uint64_t qpc)
    {
        if (open)
        {
            uint64_t none = 0;
            _menuPauseQpc.compare_exchange_strong(none, qpc);
            return;
        }

        auto start = _menuPauseQpc.exchange(0);
        auto stage = State();

        if (start && qpc > start && (stage == Stage::Calibrating || stage == Stage::Recalibrating))
        {
            auto excludedSince = std::max(start, _startQpc.load());

            if (qpc > excludedSince)
                _startQpc += qpc - excludedSince;
        }
    }

    // Alternate qualified signatures are tested one after another, each with a fresh health check
    bool Select(const Signature& signature)
    {
        if (State() != Stage::Locked)
            return false;

        for (auto& slot : _slots)
        {
            auto key = slot.key.load();

            if (!key || key == UINT64_MAX || !(slot.signature == signature))
                continue;

            if (Evaluate(slot, _cycle, _discoveryPresents).gate != Gate::Qualified)
                return false;

            _selected = &slot;
            _selectedHits = 0;
            _lastCheckedHits = 0;
            _lockedPresents = 0;
            _lockedWithMatch = 0;
            _missed = 0;
            return true;
        }

        return false;
    }

    bool IsSelected(const Signature& signature) const
    {
        auto* selected = _selected.load();
        return State() == Stage::Locked && selected != nullptr && selected->signature == signature;
    }

    bool SelectedSignature(Signature& signature) const
    {
        auto* selected = _selected.load();

        if (State() != Stage::Locked || selected == nullptr)
            return false;

        signature = selected->signature;
        return true;
    }

    bool AcceptWait(uintptr_t caller, uint32_t api, uint32_t timeout, uint32_t flags) const
    {
        auto stage = State();

        if (stage == Stage::Calibrating || stage == Stage::Recalibrating)
            return true;

        if (stage != Stage::Locked)
            return false;

        auto* selected = _selected.load();
        return selected != nullptr && selected->signature.waitCaller == caller && selected->signature.waitApi == api &&
               selected->signature.timeoutMs == timeout && selected->signature.waitFlags == flags;
    }

    bool AcceptPeek(uintptr_t caller) const
    {
        auto stage = State();

        if (stage == Stage::Calibrating || stage == Stage::Recalibrating)
            return true;

        if (stage != Stage::Locked)
            return false;

        auto* selected = _selected.load();
        return selected != nullptr && selected->signature.peekCaller == caller;
    }

    // A boundary landing just past a Present still counts for it, a boundary thread that isn't the Present thread
    // drifts in phase. At most two in reserve, a slower loop still runs dry.
    static bool TakeHit(uint64_t hits, uint64_t& consumed)
    {
        consumed = std::max(consumed, hits > 2 ? hits - 2 : 0);

        if (hits <= consumed)
            return false;

        consumed++;
        return true;
    }

    // Whether a read at the boundary's call site begins a loop. The others follow the last one, or our sleep in it, at
    // once: a drain loop Peeks until there's no message, keys are read one by one. Counted too they'd hide a slow loop.
    static bool StartsLoop(uint64_t qpc, uint64_t lastRead, uint64_t sleepEnd, uint64_t frequency, uint32_t gapUs = 100)
    {
        return qpc >= std::max(lastRead, sleepEnd) + frequency * gapUs / 1000000;
    }

    // A signaled wait and the first following Peek on the same thread
    void Pair(const Signature& signature, uint64_t present, uint64_t qpc, bool retrieved, bool removeRequested,
              uint64_t waitDurationQpc)
    {
        if (_menuPauseQpc.load() != 0)
            return;

        auto stage = State();

        if (stage == Stage::Locked)
        {
            auto* selected = _selected.load();

            if (selected != nullptr && signature == selected->signature)
                _selectedHits++;

            return;
        }

        if (stage != Stage::Calibrating && stage != Stage::Recalibrating)
            return;

        auto cycle = Cycle();
        auto start = _startQpc.load();

        // Nothing after the time limit, tabbing out can't inflate support
        if (qpc < start || qpc - start >= _frequency * DiscoverySeconds)
            return;

        auto* slot = FindOrAdd(signature);

        if (slot == nullptr || State() != stage || Cycle() != cycle)
            return;

        slot->hits++;

        if (retrieved)
            slot->retrieved++;

        if (removeRequested)
            slot->removeRequested++;

        // Includes hook overhead, a weak hint of real blocking
        if (waitDurationQpc >= std::max<uint64_t>(1, _frequency / 10000))
            slot->blocked100us++;

        auto frameKey = (uint64_t(cycle) << 48) ^ (present & 0x0000ffffffffffffull);

        if (slot->lastFrameKey.exchange(frameKey) != frameKey)
            slot->frames++;

        auto bucket = ((qpc - start) * 1000 / _frequency) / EpochMs;

        if (bucket < 8)
        {
            auto old = slot->epochTagAndMask.load();

            for (int retry = 0; retry < 8; ++retry)
            {
                auto oldCycle = uint32_t(old >> 32);

                if (oldCycle > cycle)
                    break;

                auto bit = 1ull << bucket;
                auto next = (uint64_t(cycle) << 32) | (oldCycle == cycle ? ((old & 0xffffffffull) | bit) : bit);

                if (slot->epochTagAndMask.compare_exchange_weak(old, next))
                    break;
            }
        }
    }

    // Present thread
    void Present(uint64_t qpc, uint64_t present, bool eligible)
    {
        auto stage = State();

        if (!Observing())
            return;

        if (eligible && _lastPresent.exchange(present) != present)
        {
            _eligible++;

            if (stage == Stage::Locked)
            {
                auto consumed = _lastCheckedHits.load();
                auto matched = TakeHit(_selectedHits, consumed);
                _lastCheckedHits = consumed;
                _lockedPresents++;

                if (matched)
                {
                    _lockedWithMatch++;
                    _missed = 0;
                }
                else if (++_missed >= MissThreshold)
                {
                    BeginCycle(qpc, Stage::Recalibrating, Reason::MissedPresents);
                    return;
                }
            }
        }

        if (eligible && _menuPauseQpc.load() == 0 && (stage == Stage::Calibrating || stage == Stage::Recalibrating))
        {
            auto start = _startQpc.load();

            if (qpc >= start + _frequency * DiscoverySeconds ||
                (_eligible >= TargetPresents && qpc >= start + _frequency * MinDiscoveryMs / 1000))
            {
                Finalize();
            }
        }
    }

    Metrics Status() const
    {
        Metrics m;
        m.stage = State();
        m.reason = _reason;
        m.cycle = Cycle();
        m.overflows = _overflows;
        m.discoveryPresents = _discoveryPresents;
        m.lockedPresents = _lockedPresents;
        m.lockedPresentsWithMatch = _lockedWithMatch;
        m.cadence = _cadence;

        for (size_t i = 0; i < MaxCandidates; ++i)
        {
            if (_slots[i].key == 0)
                continue;

            m.slotsUsed++;
            auto hits = _slots[i].hits.load();
            auto baseline = _baselines[i].hits.load();
            m.pairs += hits > baseline ? hits - baseline : 0;
        }

        if (auto* selected = _selected.load())
            m.selected = selected->signature;

        return m;
    }

    Ranking Ranked() const
    {
        Ranking out;
        auto provisional = State() == Stage::Calibrating || State() == Stage::Recalibrating;
        auto presents = provisional || _discoveryPresents == 0 ? _eligible.load() : _discoveryPresents.load();

        for (const auto& slot : _slots)
        {
            auto key = slot.key.load();

            if (key == 0 || key == UINT64_MAX)
                continue;

            auto report = Evaluate(slot, _cycle, presents);

            if (report.hits == 0)
                continue;

            out.observed++;
            size_t where = 0;

            while (where < out.reported && !Precedes(report, out.ranked[where]))
                ++where;

            if (where >= Ranking::MaxReported)
                continue;

            if (out.reported < Ranking::MaxReported)
                out.reported++;

            for (size_t j = out.reported - 1; j > where; --j)
                out.ranked[j] = out.ranked[j - 1];

            out.ranked[where] = report;
        }

        return out;
    }

    static const char* StageName(Stage stage)
    {
        switch (stage)
        {
        case Stage::Idle:
            return "Idle";
        case Stage::Calibrating:
            return "Discovering";
        case Stage::Locked:
            return "Locked";
        case Stage::Recalibrating:
            return "Rediscovering";
        case Stage::Unqualified:
            return "Unqualified";
        }

        return "Unknown";
    }

    static const char* ReasonName(Reason reason)
    {
        switch (reason)
        {
        case Reason::None:
            return "None";
        case Reason::Selected:
            return "Selected";
        case Reason::MultipleCandidates:
            return "Multiple candidates";
        case Reason::InsufficientEvidence:
            return "Insufficient evidence";
        case Reason::TableFull:
            return "Table full";
        case Reason::MissedPresents:
            return "Missed Presents";
        case Reason::Restarted:
            return "Restarted";
        }

        return "Unknown";
    }

  private:
    struct Slot
    {
        std::atomic<uint64_t> key { 0 }; // 0 free, UINT64_MAX under construction
        Signature signature {};          // immutable once the key is published
        std::atomic<uint64_t> hits { 0 }, frames { 0 }, retrieved { 0 }, removeRequested { 0 }, blocked100us { 0 };
        std::atomic<uint64_t> lastFrameKey { 0 };
        std::atomic<uint64_t> epochTagAndMask { 0 }; // high 32: cycle, low 8: 500 ms buckets
    };

    // Slot totals at the start of the current cycle
    struct Baseline
    {
        std::atomic<uint64_t> hits { 0 }, frames { 0 }, retrieved { 0 }, removeRequested { 0 }, blocked100us { 0 };
    };

    std::array<Slot, MaxCandidates> _slots {};
    std::array<Baseline, MaxCandidates> _baselines {};
    std::atomic<Stage> _stage { Stage::Idle };
    std::atomic<Reason> _reason { Reason::None };
    std::atomic<uint32_t> _cycle { 0 };
    std::atomic<Slot*> _selected { nullptr };
    std::atomic<Cadence> _cadence { Cadence::Unknown };
    std::atomic<uint64_t> _startQpc { 0 };
    std::atomic<uint64_t> _menuPauseQpc { 0 };
    uint64_t _frequency = 1;
    std::atomic<uint64_t> _eligible { 0 };
    std::atomic<uint64_t> _lastPresent { UINT64_MAX };
    std::atomic<uint64_t> _discoveryPresents { 0 };
    std::atomic<uint64_t> _lockedPresents { 0 }, _lockedWithMatch { 0 };
    std::atomic<uint64_t> _selectedHits { 0 }, _lastCheckedHits { 0 };
    std::atomic<uint32_t> _missed { 0 };
    std::atomic<uint64_t> _overflows { 0 };

    static uint64_t Hash(const Signature& s)
    {
        uint64_t h = 14695981039346656037ull;

        for (uint64_t v : { uint64_t(s.waitCaller), uint64_t(s.peekCaller), uint64_t(s.waitApi), uint64_t(s.timeoutMs),
                            uint64_t(s.waitFlags) })
        {
            for (int i = 0; i < 8; ++i)
            {
                h ^= uint8_t(v);
                h *= 1099511628211ull;
                v >>= 8;
            }
        }

        return h && h != UINT64_MAX ? h : 1;
    }

    static uint32_t Percent(uint64_t part, uint64_t all)
    {
        return all ? uint32_t(std::min<uint64_t>(100, part * 100 / all)) : 0;
    }

    static uint64_t Delta(const std::atomic<uint64_t>& total, const std::atomic<uint64_t>& baseline)
    {
        auto t = total.load();
        auto b = baseline.load();
        return t >= b ? t - b : 0;
    }

    Slot* FindOrAdd(const Signature& signature)
    {
        auto hash = Hash(signature);

        for (auto& slot : _slots)
        {
            auto key = slot.key.load();

            // Might be this signature, never register it twice
            if (key == UINT64_MAX)
                return nullptr;

            if (key == hash && slot.signature == signature)
                return &slot;

            if (key == 0 && slot.key.compare_exchange_strong(key, UINT64_MAX))
            {
                slot.signature = signature;
                slot.key = hash;
                return &slot;
            }
        }

        _overflows++;
        return nullptr;
    }

    Report Evaluate(const Slot& slot, uint32_t cycle, uint64_t presents) const
    {
        const auto& base = _baselines[&slot - &_slots[0]];
        Report r;
        r.signature = slot.signature;
        r.hits = Delta(slot.hits, base.hits);
        r.distinctPresents = Delta(slot.frames, base.frames);
        r.retrieved = Delta(slot.retrieved, base.retrieved);
        r.removeRequested = Delta(slot.removeRequested, base.removeRequested);
        r.blocked100us = Delta(slot.blocked100us, base.blocked100us);

        auto tag = slot.epochTagAndMask.load();
        r.epochs = uint32_t(tag >> 32) == cycle ? std::popcount(uint32_t(tag)) : 0;
        r.coveragePercent = Percent(r.distinctPresents, presents);
        r.uniquePercent = Percent(r.distinctPresents, r.hits);

        if (r.hits < MinPairs)
            r.gate = Gate::TooFewPairs;
        else if (r.distinctPresents < MinDistinctPresents)
            r.gate = Gate::TooFewPresents;
        else if (r.distinctPresents < presents / 5)
            r.gate = Gate::LowCoverage;
        else if (r.epochs < MinEpochs)
            r.gate = Gate::TooFewEpochs;
        else
            r.gate = Gate::Qualified;

        // Coverage outranks one-hit uniqueness; message retrieval is not scored
        auto removePercent = Percent(r.removeRequested, r.hits);
        auto blockedPercent = Percent(r.blocked100us, r.hits);
        r.score = std::min<uint32_t>(100, (r.coveragePercent * 65 + 50) / 100 + (r.uniquePercent * 5 + 50) / 100 +
                                              std::min(r.epochs, 5u) * 2 + (removePercent * 8 + 50) / 100 +
                                              std::min(5u, blockedPercent * 5 / 30));

        if (r.gate == Gate::Qualified)
        {
            if (r.uniquePercent < 70)
                r.cadence = Cadence::MultiHit;
            else if (r.coveragePercent >= 90 && r.uniquePercent >= 85 && r.epochs >= 4)
                r.cadence = Cadence::FrameCadence;
            else
                r.cadence = Cadence::Incomplete;
        }

        return r;
    }

    static bool Precedes(const Report& a, const Report& b)
    {
        if ((a.gate == Gate::Qualified) != (b.gate == Gate::Qualified))
            return a.gate == Gate::Qualified;

        if (a.score != b.score)
            return a.score > b.score;

        if (a.distinctPresents != b.distinctPresents)
            return a.distinctPresents > b.distinctPresents;

        if (a.hits != b.hits)
            return a.hits > b.hits;

        if (a.signature.waitCaller != b.signature.waitCaller)
            return a.signature.waitCaller < b.signature.waitCaller;

        return a.signature.peekCaller < b.signature.peekCaller;
    }

    void BeginCycle(uint64_t qpc, Stage stage, Reason reason)
    {
        _stage = Stage::Idle;
        _selected = nullptr;

        if (++_cycle == 0)
        {
            _stage = Stage::Unqualified;
            return;
        }

        for (size_t i = 0; i < MaxCandidates; ++i)
        {
            _baselines[i].hits = _slots[i].hits.load();
            _baselines[i].frames = _slots[i].frames.load();
            _baselines[i].retrieved = _slots[i].retrieved.load();
            _baselines[i].removeRequested = _slots[i].removeRequested.load();
            _baselines[i].blocked100us = _slots[i].blocked100us.load();
        }

        _startQpc = qpc;
        _eligible = 0;
        _discoveryPresents = 0;
        _cadence = Cadence::Unknown;
        _lockedPresents = 0;
        _lockedWithMatch = 0;
        _missed = 0;
        _lastPresent = UINT64_MAX;
        _selectedHits = 0;
        _lastCheckedHits = 0;
        _overflows = 0;
        _reason = reason;
        _stage = stage;
    }

    void Finalize()
    {
        auto presents = _eligible.load();
        _discoveryPresents = presents;

        if (_overflows != 0 || presents < MinPresents)
        {
            _reason = _overflows != 0 ? Reason::TableFull : Reason::InsufficientEvidence;
            _stage = Stage::Unqualified;
            return;
        }

        Slot* best = nullptr;
        Report bestReport {};
        bool runnerUp = false;

        for (auto& slot : _slots)
        {
            auto key = slot.key.load();

            if (key == 0 || key == UINT64_MAX)
                continue;

            auto report = Evaluate(slot, _cycle, presents);

            if (report.gate != Gate::Qualified)
                continue;

            if (best != nullptr)
                runnerUp = true;

            if (best == nullptr || Precedes(report, bestReport))
            {
                best = &slot;
                bestReport = report;
            }
        }

        if (best == nullptr)
        {
            _reason = Reason::InsufficientEvidence;
            _stage = Stage::Unqualified;
            return;
        }

        _cadence = bestReport.cadence;
        _selected = best;
        _lastCheckedHits = _selectedHits.load();
        _missed = 0;
        _reason = runnerUp ? Reason::MultipleCandidates : Reason::Selected;
        _stage = Stage::Locked;
    }
};
