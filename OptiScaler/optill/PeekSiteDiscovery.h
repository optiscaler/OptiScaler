#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

// Discovers PeekMessage and input read call sites that recur every game frame, whether or not they return anything.
// The site's kind (OptiLLHooks::InputApi, 0 and 1 for PeekMessageA/W) is part of its identity.
// Hooks call Observe concurrently, the Present thread owns everything else.
class PeekSiteDiscovery
{
  public:
    enum class State : uint32_t
    {
        Off,
        Observing,
        Stable,
        InsufficientEvidence,
        Ambiguous,
        TableFull
    };

    enum class Gate : uint32_t
    {
        Recognized,
        TooFewCalls,
        TooFewPresents,
        LowCoverage,
        TooFewEpochs
    };

    // Same process and launch only
    struct Site
    {
        uintptr_t caller = 0;
        uint32_t tid = 0;
        uint32_t wide = 0;
        uint32_t filterMin = 0, filterMax = 0, removeFlags = 0; // first seen, not part of the identity

        bool operator==(const Site& o) const { return caller == o.caller && tid == o.tid && wide == o.wide; }
    };

    struct Report
    {
        Site site {};
        uint64_t calls = 0, empty = 0, retrieved = 0, distinctPresents = 0;
        uint32_t epochs = 0, coveragePercent = 0, score = 0;
        Gate gate = Gate::TooFewCalls;
    };

    struct Ranking
    {
        static constexpr size_t MaxReported = 8;
        uint32_t observed = 0, reported = 0;
        std::array<Report, MaxReported> ranked {};
    };

    struct Metrics
    {
        State state = State::Off;
        uint64_t presents = 0, calls = 0, ineligible = 0, overflows = 0;
        uint32_t sites = 0;
    };

    static constexpr uint32_t MaxSites = 128;
    static constexpr uint32_t EpochPresents = 30; // 8 epochs over 240 Presents
    static constexpr uint32_t MinCalls = 60, MinPresents = 40, MinCoverage = 75, MinEpochs = 3;

    bool Observing() const { return _state == State::Observing; }

    // Also used to restart, needs every hook out of the table (OptiLL::_stateMutex)
    void Begin()
    {
        _state = State::Off;

        for (auto& slot : _slots)
        {
            slot.key = 0;
            slot.site = {};
            slot.calls = 0;
            slot.empty = 0;
            slot.retrieved = 0;
            slot.distinct = 0;
            slot.lastStamp = 0;
            slot.epochs = 0;
        }

        _presents = 0;
        _calls = 0;
        _ineligible = 0;
        _overflows = 0;
        _lastPresent = 0;
        _currentStamp = 0;
        _eligible = false;
        _state = State::Observing;
    }

    // Present thread
    void OnPresent(uint64_t present, bool eligible)
    {
        if (!Observing())
            return;

        // Never count a reordered Present twice
        if (eligible)
        {
            if (present <= _lastPresent)
                return;

            _lastPresent = present;
            _presents++;
        }

        _currentStamp = present;
        _eligible = eligible;
    }

    void Observe(const Site& site, bool found, uint64_t present)
    {
        if (!Observing())
            return;

        // Focus is latched per Present, no syscalls here
        if (!_eligible || present == 0 || _currentStamp != present)
        {
            _ineligible++;
            return;
        }

        _calls++;
        auto* slot = FindOrAdd(site);

        if (slot == nullptr)
            return;

        slot->calls++;
        (found ? slot->retrieved : slot->empty)++;

        // Older Presents can't overwrite a newer stamp
        auto previous = slot->lastStamp.load();

        while (previous < present)
        {
            if (slot->lastStamp.compare_exchange_weak(previous, present))
            {
                slot->distinct++;
                break;
            }
        }

        if (auto presents = _presents.load())
            slot->epochs |= 1u << std::min<uint64_t>(7, (presents - 1) / EpochPresents);
    }

    // Present thread
    void Finalize()
    {
        if (!Observing())
            return;

        if (_overflows != 0)
        {
            _state = State::TableFull;
            return;
        }

        if (_presents < 50)
        {
            _state = State::InsufficientEvidence;
            return;
        }

        auto ranking = Ranked();

        if (ranking.reported == 0 || ranking.ranked[0].gate != Gate::Recognized)
        {
            _state = State::InsufficientEvidence;
            return;
        }

        // Equivalent sites are alternatives, not one boundary
        if (ranking.reported > 1 && ranking.ranked[1].gate == Gate::Recognized &&
            ranking.ranked[1].score * 20 >= ranking.ranked[0].score * 17)
        {
            _state = State::Ambiguous;
            return;
        }

        _state = State::Stable;
    }

    Metrics Status() const
    {
        Metrics m;
        m.state = _state;
        m.presents = _presents;
        m.calls = _calls;
        m.ineligible = _ineligible;
        m.overflows = _overflows;

        for (const auto& slot : _slots)
        {
            auto key = slot.key.load();

            if (key != 0 && key != UINT64_MAX)
                m.sites++;
        }

        return m;
    }

    Ranking Ranked() const
    {
        Ranking out;

        for (const auto& slot : _slots)
        {
            auto key = slot.key.load();

            if (key == 0 || key == UINT64_MAX)
                continue;

            auto report = Evaluate(slot);

            if (report.calls == 0)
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

    static const char* StateName(State state)
    {
        switch (state)
        {
        case State::Off:
            return "Off";
        case State::Observing:
            return "Discovering";
        case State::Stable:
            return "Stable";
        case State::InsufficientEvidence:
            return "Insufficient evidence";
        case State::Ambiguous:
            return "Ambiguous";
        case State::TableFull:
            return "Table full";
        }

        return "Unknown";
    }

  private:
    struct Slot
    {
        std::atomic<uint64_t> key { 0 }; // 0 free, UINT64_MAX under construction
        Site site {};                    // immutable once the key is published
        std::atomic<uint64_t> calls { 0 }, empty { 0 }, retrieved { 0 }, distinct { 0 }, lastStamp { 0 };
        std::atomic<uint32_t> epochs { 0 };
    };

    std::array<Slot, MaxSites> _slots {};
    std::atomic<State> _state { State::Off };
    std::atomic<uint64_t> _presents { 0 }, _calls { 0 }, _ineligible { 0 }, _overflows { 0 };
    std::atomic<uint64_t> _lastPresent { 0 }, _currentStamp { 0 };
    std::atomic<bool> _eligible { false };

    static uint64_t Hash(const Site& s)
    {
        uint64_t h = 14695981039346656037ull;

        for (uint64_t v : { uint64_t(s.caller), uint64_t(s.tid), uint64_t(s.wide) })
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

    // Open addressing, the Peek path is hot
    Slot* FindOrAdd(const Site& site)
    {
        auto hash = Hash(site);

        for (size_t n = 0; n < MaxSites; ++n)
        {
            auto& slot = _slots[(size_t(hash) + n) & (MaxSites - 1)];
            auto key = slot.key.load();

            // Might be this site, never register it twice
            if (key == UINT64_MAX)
                return nullptr;

            if (key == hash && slot.site == site)
                return &slot;

            if (key == 0 && slot.key.compare_exchange_strong(key, UINT64_MAX))
            {
                slot.site = site;
                slot.key = hash;
                return &slot;
            }
        }

        _overflows++;
        return nullptr;
    }

    Report Evaluate(const Slot& slot) const
    {
        Report r;
        r.site = slot.site;
        r.calls = slot.calls;
        r.empty = slot.empty;
        r.retrieved = slot.retrieved;
        r.distinctPresents = slot.distinct;
        r.epochs = std::popcount(slot.epochs.load());

        auto presents = _presents.load();
        r.coveragePercent = presents ? uint32_t(std::min<uint64_t>(100, r.distinctPresents * 100 / presents)) : 0;
        r.score = (r.coveragePercent * 80 + 50) / 100 + std::min(20u, r.epochs * 20 / 8);

        // Message arrival never affects the gate
        if (r.calls < MinCalls)
            r.gate = Gate::TooFewCalls;
        else if (r.distinctPresents < MinPresents)
            r.gate = Gate::TooFewPresents;
        else if (r.coveragePercent < MinCoverage)
            r.gate = Gate::LowCoverage;
        else if (r.epochs < MinEpochs)
            r.gate = Gate::TooFewEpochs;
        else
            r.gate = Gate::Recognized;

        return r;
    }

    static bool Precedes(const Report& a, const Report& b)
    {
        if (a.gate != b.gate)
            return a.gate == Gate::Recognized;

        if (a.score != b.score)
            return a.score > b.score;

        if (a.coveragePercent != b.coveragePercent)
            return a.coveragePercent > b.coveragePercent;

        if (a.calls != b.calls)
            return a.calls > b.calls;

        if (a.site.caller != b.site.caller)
            return a.site.caller < b.site.caller;

        return a.site.tid < b.site.tid;
    }
};
