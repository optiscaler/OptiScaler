#include "pch.h"
#include "Calibration.h"

#include "OptiLL.h"
#include "OptiLLHooks.h"
#include "FrameMarkers.h"
#include "WakeGraph.h"
#include "ThreadNames.h"

#include <low_latency/input/input_common.h>

#include <thread>
#include <intrin.h>
#include <shared_mutex>
#include <utility>

using Outcome = CandidateQueue::Outcome;
using Source = CandidateQueue::Source;

// Delays that run this late are dropped, too many end the test
static constexpr uint32_t MaxOvershoots = 4;

static uint64_t QpcToUs(uint64_t qpc)
{
    auto frequency = OptiLL::QpcFrequency();
    return frequency ? qpc * 1000000 / frequency : 0;
}

static uint64_t UsToQpc(uint64_t us) { return us * OptiLL::QpcFrequency() / 1000000; }

static int64_t SignedQpcToUs(int64_t qpc)
{
    auto frequency = int64_t(OptiLL::QpcFrequency());
    return frequency ? qpc * 1000000 / frequency : 0;
}

template <size_t N> static int64_t Median(std::array<int64_t, N> values, uint32_t count)
{
    std::sort(values.begin(), values.begin() + count);
    return (values[(count - 1) / 2] + values[count / 2]) / 2;
}

void Calibration::Start()
{
    LoadSaved();
    _ignoreSaved = false;
    _seed = Mix(OptiLL::Seed() ^ GetCurrentProcessId());
    _startTsc = __rdtsc();
    _startQpc = OptiLL::Now();
    _awaitingFirstEligible = true;
    _samplesUsed = 0;
    _inFlight = 0;
    _overshoots = 0;
    _prevPresentQpc = 0;
    _intervalCount = 0;

    _count = 0;
    _current = NoSample;
    _completed = 0;
    _best = NoSample;
    ResetSiteHealth();
    _plan = {};

    for (auto& result : _results)
        result = {};

    _eligible = 0;
    _faultWord = 0;
    _blocked = false;

    for (auto& until : _quarantineUntil)
        until = 0;

    _monitorPresentBase = 0;
    _monitorHitBase = 0;

    ResetTest();
    _discoveryCycles = 1;
    _stage = Stage::Discovering;
}

void Calibration::ResetTest()
{
    StopLagTest();
    _lagTests = 0;
    _open = NoSample;
    _openLoop = NoSample;
    _burst = NoSample;
    _openUpscale = NoSample;
    _loopTid = 0;
    _loopWaitCount = 0;
    _lastLoopPresent = 0;
    _loopFromQpc = 0;
    _level = 0;
    _slots = 0;
    _levelPresents = 0;
    _delayQpc = 0;
    _levelFrameQpc = 0;
    _lastPulseStamp = 0;
    _pulseOffset = Mix(_seed ^ _current) % PulseSpacing;
    _ordinal.Reset();
}

// Median of the last 32 Present intervals, 0 until they're steady (loading screens, scene changes). A game that never
// gets steady is tested anyway after a while, only before the first delay: later the pulses make them uneven.
uint64_t Calibration::FrameTimeQpc()
{
    if (_intervalCount < _intervals.size())
        return 0;

    auto sorted = _intervals;
    std::sort(sorted.begin(), sorted.end());
    auto median = sorted[sorted.size() / 2];
    auto spread = sorted[sorted.size() * 3 / 4] - sorted[sorted.size() / 4];
    auto waited = _delayQpc == 0 && _levelPresents >= SteadyPresents;
    return waited || spread * 4 <= median ? median : 0;
}

uint64_t Calibration::SlackQpc()
{
    auto count = std::min<size_t>(_slackCount, _slack.size());

    if (count < 16)
        return 0;

    std::array<uint64_t, 64> sorted {};

    for (size_t i = 0; i < count; ++i)
        sorted[i] = _slack[i];

    std::sort(sorted.begin(), sorted.begin() + count);
    return sorted[count / 2];
}

void Calibration::ObserveSlack(uint64_t waitQpc)
{
    auto stage = _stage.load();

    if (stage == Stage::HealthCheck || stage == Stage::Testing)
    {
        _candidateTid = GetCurrentThreadId();
        _slack[_slackCount++ % _slack.size()] = waitQpc;
    }
}

// Module + RVA of a caller, Present thread only
static std::string DescribeAddress(uintptr_t address)
{
    HMODULE module = nullptr;

    if (address == 0 ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR) address, &module))
    {
        return std::to_string(address);
    }

    wchar_t path[MAX_PATH] {};
    GetModuleFileNameW(module, path, MAX_PATH);

    char rva[32] {};
    snprintf(rva, sizeof(rva), "+0x%llx", (unsigned long long) (address - (uintptr_t) module));
    return wstring_to_string(std::filesystem::path(path).filename().wstring()) + rva;
}

// How the candidate's thread and the Present thread wake each other
static std::string WakeRelation(uint32_t tid)
{
    auto present = OptiLL::PresentThread();

    if (tid == 0 || tid == present)
        return {};

    auto presentLabel = ", Present thread " + ThreadNames::Label(present);

    auto feeds = WakeGraph::Hops(present, tid);
    auto throttled = WakeGraph::Hops(tid, present);
    std::string text;

    if (feeds <= WakeGraph::MaxHops)
        text += ", feeds it in " + std::to_string(feeds) + " hop(s)";

    if (throttled <= WakeGraph::MaxHops)
        text += ", woken by it in " + std::to_string(throttled) + " hop(s)";

    return presentLabel + (text.empty() ? ", no wake path to it" : text);
}

// Module + RVA based, the same across launches of the same build
std::string Calibration::CandidateKey(const CandidateQueue::Candidate& c)
{
    if (c.source == Source::WaitPeek)
    {
        return "pair " + DescribeAddress(c.pair.waitCaller) + " " + std::to_string(c.pair.waitApi) + " " +
               std::to_string(c.pair.timeoutMs) + " " + std::to_string(c.pair.waitFlags) + " " +
               DescribeAddress(c.pair.peekCaller);
    }

    return "site " + DescribeAddress(c.site.caller) + " " + std::to_string(c.site.wide);
}

bool Calibration::MatchesSaved(const CandidateQueue::Candidate& c)
{
    if (_savedKey.empty())
        return false;

    return CandidateKey(c) == _savedKey ||
           (c.source == Source::PeekSite && CandidateQueue::IsPairsPeek(_savedKey, DescribeAddress(c.site.caller)));
}

// The saved one is known to be the boundary, uneven frames that miss it don't count against it. A pair is worth more
// than its Peek alone, its wait shows where the simulation ends. Before the count is set, hooks don't read the plan.
void Calibration::AddSaved(const WaitPeekDiscovery::Ranking& pairs, const PeekSiteDiscovery::Ranking& sites)
{
    if (_ignoreSaved || _savedKey.empty())
        return;

    auto add = [](const CandidateQueue::Candidate& c)
    {
        if (!MatchesSaved(c))
            return false;

        // Instead of the one that's in already, without it as another candidate or the last one
        uint32_t slot = 0;

        while (slot < _plan.count && !MatchesSaved(_plan.slots[slot]))
            ++slot;

        if (slot == _plan.slots.size())
            --slot;

        _plan.count = std::max(_plan.count, slot + 1);
        _plan.slots[slot] = c;
        return true;
    };

    for (uint32_t i = 0; i < pairs.reported; ++i)
    {
        const auto& r = pairs.ranked[i];

        if (r.gate == WaitPeekDiscovery::Gate::Qualified &&
            add({ Source::WaitPeek, r.signature, {}, i + 1, r.coveragePercent }))
        {
            return;
        }
    }

    for (uint32_t i = 0; i < sites.reported; ++i)
    {
        const auto& r = sites.ranked[i];

        if (r.gate == PeekSiteDiscovery::Gate::Recognized &&
            add({ Source::PeekSite, {}, r.site, i + 1, r.coveragePercent }))
        {
            return;
        }
    }
}

void Calibration::LoadSaved()
{
    if (std::exchange(_savedLoaded, true))
        return;

    auto config = Config::Instance();
    _savedKey = config->GetRawValue("OptiLowLatency", "InputBoundary").value_or("");

    if (_savedKey == "auto")
        _savedKey.clear();

    if (_savedKey.empty())
        return;

    // auto or anything else that's no lag isn't measured yet
    auto lag = std::atoi(config->GetRawValue("OptiLowLatency", "InputBoundaryLag").value_or("").c_str());

    _savedResult = {};
    _savedResult.outcome = Outcome::Confirmed;
    _savedResult.saved = true;
    _savedResult.lagTested = lag >= 1 && lag <= 4;
    _savedResult.lagAssumed = !_savedResult.lagTested;
    _savedResult.lag = _savedResult.lagTested ? lag : 1;
    LOG_INFO("OptiLL: saved candidate {}, Present +{}{}", _savedKey, _savedResult.lag,
             _savedResult.lagAssumed ? " assumed" : "");
}

const char* Calibration::LevelName(uint32_t level)
{
    switch (level)
    {
    case 0:
        return "loop";
    case Levels - 1:
        return "burst";
    case LagLevel:
        return "lag";
    }

    return "pulse";
}

uint32_t Calibration::CandidateThread(uint32_t candidate)
{
    const auto& c = _plan.slots[candidate];
    return c.source == Source::PeekSite ? c.site.tid : _candidateTid.load();
}

void Calibration::Save(uint32_t index, const Result& result)
{
    // A saved pair stays one, also when only its Peek was found this time
    auto key = MatchesSaved(_plan.slots[index]) ? _savedKey : CandidateKey(_plan.slots[index]);

    // File I/O stays off the render and Present threads
    std::thread(
        [key, lag = result.lagTested ? std::to_string(result.lag) : std::string("auto")]()
        {
            if (!Config::Instance()->SaveOptiLLBoundary(key, lag))
                LOG_WARN("OptiLL: saving the candidate to the ini failed");
        })
        .detach();

    _savedKey = key;
    _savedResult = result;
    _savedResult.saved = true;
    LOG_INFO("OptiLL: candidate {} saved", index + 1);
}

void Calibration::LogCandidate(uint32_t index)
{
    const auto& c = _plan.slots[index];
    auto tid = c.source == Source::PeekSite ? c.site.tid : _candidateTid.load();

    if (c.source == Source::WaitPeek)
    {
        LOG_INFO("OptiLL: candidate {} wait: {} ({}, {} ms), Peek: {}, thread: {}{}", index + 1,
                 DescribeAddress(c.pair.waitCaller), OptiLLHooks::WaitApiName(c.pair.waitApi), c.pair.timeoutMs,
                 DescribeAddress(c.pair.peekCaller), ThreadNames::Label(tid),
                 tid == OptiLL::PresentThread() ? " (Present thread)" : WakeRelation(tid));
    }
    else
    {
        LOG_INFO("OptiLL: candidate {} {}: {}, thread: {}{}", index + 1, OptiLLHooks::SiteKindName(c.site.wide),
                 DescribeAddress(c.site.caller), ThreadNames::Label(tid),
                 tid == OptiLL::PresentThread() ? " (Present thread)" : WakeRelation(tid));
    }
}

uint32_t Calibration::LoopThread()
{
    auto current = _current.load();

    if (current >= _count)
        return 0;

    const auto& c = _plan.slots[current];
    return c.source == Source::PeekSite ? c.site.tid : _candidateTid.load();
}

// Median of the thread's waits per frame
bool Calibration::LoopWaitsQpc(uint64_t& waits)
{
    auto count = std::min<size_t>(_loopWaitCount, _loopWaits.size());

    if (count < 16)
        return false;

    std::array<uint64_t, 32> sorted {};

    for (size_t i = 0; i < count; ++i)
        sorted[i] = _loopWaits[i];

    std::sort(sorted.begin(), sorted.begin() + count);
    waits = sorted[count / 2];
    return true;
}

bool Calibration::StartLevel(uint32_t level)
{
    // The first level's pulses make the intervals uneven themselves, later levels keep its frame time
    auto frameTime = FrameTimeQpc();

    if (frameTime == 0 && level > 0)
        frameTime = _levelFrameQpc;

    if (frameTime == 0)
        return false;

    _levelFrameQpc = frameTime;

    // The pair's wait is the slack, Peek sites have none measured
    auto frameUs = QpcToUs(frameTime);
    auto slackUs = QpcToUs(SlackQpc());
    auto loopTid = _loopTid.load();
    uint64_t delayUs = 0, waitsQpc = 0;

    if (level == 0)
    {
        // Waits for the thread's waits, the pulse test without them. Too little waiting leaves no room for a delay.
        auto known = loopTid != 0 && LoopWaitsQpc(waitsQpc);

        if (!known && loopTid != 0 && _levelPresents < LoopWaitPresents)
            return false;

        if (!known || QpcToUs(waitsQpc) < MinDelayUs * 2)
            level = 1;
    }

    if (level == 0)
    {
        // Inside the slack
        delayUs = std::min<uint64_t>(QpcToUs(waitsQpc) / 2, LoopDelayUs);
    }
    else if (level == LagLevel)
    {
        // Past what's still queued while pacing, the sleep took the thread's waits
        delayUs = std::clamp<uint64_t>(frameUs, MinDelayUs, LagMaxDelayUs);
    }
    else
    {
        // Past the slack, the thread's waits are more of it than the pair's wait
        if (uint64_t waits = 0; LoopWaitsQpc(waits))
            slackUs = std::max(slackUs, QpcToUs(waits));

        auto maxUs = std::clamp<uint64_t>(frameUs * 8 / 10, MinDelayUs, MaxDelayUs);
        auto firstUs = slackUs != 0 ? slackUs + SlackMarginUs : frameUs / 2;
        delayUs = std::clamp<uint64_t>(level == 1 ? firstUs : maxUs, MinDelayUs, maxUs);
    }

    _level = level;
    _slots = 0;
    _levelPresents = 0;
    _delayQpc = UsToQpc(delayUs);
    _window = level == Levels - 1 ? MaxWindow : (level == LagLevel ? LagWindow : ResponseWindow);
    _loopTid = level == 0 ? loopTid : 0;

    if (level == 0)
    {
        LOG_INFO("OptiLL: candidate {} loop test, delay: {} us, frame time: {} us, thread {} waits {} us per frame",
                 _current + 1, delayUs, frameUs, loopTid, QpcToUs(waitsQpc));
    }
    else
    {
        LOG_INFO("OptiLL: candidate {} {} test, delay: {} us{}, frame time: {} us, slack: {} us", _current + 1,
                 LevelName(level), delayUs, level == Levels - 1 ? " x" + std::to_string(BurstFrames) : std::string(),
                 frameUs, slackUs);
    }

    return true;
}

void Calibration::CandidateFault(Fault fault, uint32_t candidate)
{
    auto stage = _stage.load();

    if (stage == Stage::Off || stage == Stage::Cancelled)
        return;

    if (candidate == NoSample)
        candidate = _current;

    if (candidate >= _count)
        return;

    // First fault wins, cause and candidate are published together. Pulses stop, a running delay finishes.
    uint64_t expected = 0;

    if (_faultWord.compare_exchange_strong(expected, (uint64_t(fault) << 32) | (candidate + 1)))
        _stage = Stage::Recovering;
}

void Calibration::Cancel()
{
    auto stage = _stage.load();

    if (stage == Stage::Off || stage == Stage::Cancelled)
        return;

    _stage = Stage::Cancelled;
    LOG_WARN("OptiLL: calibration cancelled");
}

void Calibration::OnFGChanged(bool active)
{
    // The game's frame timing changes with FG, a check or test running across it is retried
    auto stage = _stage.load();

    if (stage == Stage::HealthCheck || stage == Stage::Testing)
        CandidateFault(Fault::FGChanged);

    // The tests can't tell a delay from the uneven frames of frame generation, without it they get all tries again
    if (!active)
        _discoveryCycles = 1;

    StopLagTest();
}

bool Calibration::IsActivePeekSite(uintptr_t caller, uint32_t tid, uint32_t wide)
{
    auto index = _current.load();

    if (index >= _count)
        return false;

    auto stage = _stage.load();

    if (stage != Stage::HealthCheck && stage != Stage::Testing && stage != Stage::Revalidating &&
        stage != Stage::Monitoring)
    {
        return false;
    }

    return CandidateQueue::SiteMatches(_plan.slots[index], caller, tid, wide);
}

bool Calibration::IsCurrentWaitPeek(uint32_t& candidate)
{
    candidate = _current;
    return candidate < _count && _plan.slots[candidate].source == Source::WaitPeek;
}

void Calibration::ResetSiteHealth()
{
    _siteHealthPresents = 0;
    _siteHealthHits = 0;
    _siteHealthLastStamp = 0;
    _siteReads = 0;
    _lastReadQpc = 0;
    _waitRate = {};
    _siteReadsUsed = 0;
    _siteKnownHits = 0;
}

// A new site has to be read between every two Presents. One that's known to be the boundary may drift past them, as a
// pair may: uneven frames, most of all with frame generation, have two reads between some Presents and none after.
void Calibration::CountSitePresent(bool known, uint32_t& presents, uint32_t& hits)
{
    presents = ++_siteHealthPresents;

    if (WaitPeekDiscovery::TakeHit(_siteReads, _siteReadsUsed))
        _siteKnownHits++;

    hits = known ? _siteKnownHits : _siteHealthHits.load();
}

bool Calibration::StartsLoop(uint64_t qpc)
{
    return WaitPeekDiscovery::StartsLoop(qpc, _lastReadQpc.exchange(qpc), FrameMarkers::LastBoundary(),
                                         OptiLL::QpcFrequency());
}

bool Calibration::PairStartsLoop(uint64_t present, uint64_t qpc, bool waited)
{
    _waitRate.Count(present, waited);

    // A game that waits in every loop reads without it only to poll its messages each millisecond, until the render
    // thread caught up. One that skips the wait can begin a loop with such a read.
    auto lastRead = _lastReadQpc.exchange(qpc);
    auto sleepEnd = FrameMarkers::LastBoundary();
    auto starts = WaitPeekDiscovery::StartsLoop(qpc, lastRead, sleepEnd, OptiLL::QpcFrequency());

    if (starts && !waited && _waitRate.every &&
        !WaitPeekDiscovery::StartsLoop(qpc, lastRead, sleepEnd, OptiLL::QpcFrequency(), 2000))
    {
        FrameMarkers::OnPoll();
        return false;
    }

    return starts;
}

void Calibration::ObservePeekSiteHealth(uint64_t present, uint64_t qpc)
{
    auto stage = _stage.load();

    if (present == 0 || (stage != Stage::HealthCheck && stage != Stage::Revalidating && stage != Stage::Monitoring))
    {
        return;
    }

    if (StartsLoop(qpc))
        _siteReads++;

    // One hit per Present
    auto old = _siteHealthLastStamp.load();

    while (old < present)
    {
        if (_siteHealthLastStamp.compare_exchange_weak(old, present))
        {
            _siteHealthHits++;
            return;
        }
    }
}

bool Calibration::EnterCandidate(uint32_t index)
{
    if (index >= _count || SamplePending())
        return false;

    _stage = Stage::Off;
    _current = NoSample;
    const auto& candidate = _plan.slots[index];

    if (candidate.source == Source::WaitPeek && !OptiLL::Pairs().Select(candidate.pair))
    {
        _stage = Stage::HealthCheck;
        return false;
    }

    ResetSiteHealth();
    _slackCount = 0;
    _candidateTid = 0;
    _currentKnown = IsSaved(index);
    _current = index;
    ResetTest();
    _stage = Stage::HealthCheck;

    LOG_INFO("OptiLL: checking candidate {}/{} ({}, coverage: {}%)", index + 1, _count.load(),
             CandidateQueue::SourceName(candidate.source), candidate.coverage);
    return true;
}

void Calibration::NoCandidateLeft()
{
    _current = NoSample;
    ResetTest();

    if (_stage.exchange(Stage::NoCandidate) != Stage::NoCandidate)
        LOG_INFO("OptiLL: no usable candidate{}", PresentFallback() ? ", frames start after Present" : "");
}

bool Calibration::BeginRevalidation(uint32_t candidate)
{
    if (candidate >= _completed || _results[candidate].outcome != Outcome::Confirmed ||
        _eligible < _quarantineUntil[candidate] || SamplePending())
    {
        return false;
    }

    const auto& c = _plan.slots[candidate];
    _stage = Stage::NoCandidate;
    _current = NoSample;

    if (c.source == Source::WaitPeek && !OptiLL::Pairs().Select(c.pair))
        return false;

    ResetSiteHealth();
    StopLagTest();
    _currentKnown = true;
    _current = candidate;
    _stage = Stage::Revalidating;

    LOG_INFO("OptiLL: revalidating candidate {}", candidate + 1);
    return true;
}

bool Calibration::TryRevalidate(uint32_t skip)
{
    for (uint32_t i = 0; i < _completed; ++i)
    {
        if (i != skip && BeginRevalidation(i))
            return true;
    }

    NoCandidateLeft();
    return false;
}

void Calibration::AdvanceCandidate()
{
    if (SamplePending())
        return;

    while (_completed < _count)
    {
        auto next = _completed.load();
        // The first confirmed one is used and saved, no more delays after it
        auto canTest = !_blocked && _samplesUsed < MaxSamples && _best == NoSample;

        if (canTest && EnterCandidate(next))
            return;

        _results[next].outcome = canTest ? Outcome::HealthRejected : Outcome::Skipped;
        LOG_INFO("OptiLL: candidate {} {}", next + 1, CandidateQueue::OutcomeName(_results[next].outcome));
        _completed = next + 1;
    }

    _current = NoSample;
    TryRevalidate();
}

void Calibration::CompleteCandidate(Outcome outcome, const Result* test)
{
    auto index = _current.load();

    if (index >= _count)
    {
        Cancel();
        return;
    }

    // A hook taking a pulse finishes first, retried on the next eligible Present
    std::unique_lock lock(_sampleMutex, std::try_to_lock);

    if (!lock.owns_lock() || SamplePending())
        return;

    // Pulses stop before the result is published and candidates rotate
    _stage = Stage::HealthCheck;
    _open = NoSample;
    _openLoop = NoSample;
    _burst = NoSample;
    _loopTid = 0;

    auto& result = _results[index];
    auto healthPresents = result.healthPresents, healthMatches = result.healthMatches;

    if (test != nullptr)
        result = *test;

    // Until it's measured while pacing: an engine that presents from another thread is a frame ahead of it. One
    // measured without the sleep can be a frame too long.
    if (!result.lagTested)
    {
        result.lag = CandidateThread(index) == OptiLL::PresentThread() ? 1 : 2;
        result.lagAssumed = true;
    }

    result.outcome = outcome;
    result.healthPresents = healthPresents;
    result.healthMatches = healthMatches;

    if (result.healthPresents == 0)
    {
        if (_plan.slots[index].source == Source::WaitPeek)
        {
            auto pairs = OptiLL::Pairs().Status();
            result.healthPresents = uint32_t(pairs.lockedPresents);
            result.healthMatches = uint32_t(pairs.lockedPresentsWithMatch);
        }
        else
        {
            result.healthPresents = _siteHealthPresents;
            result.healthMatches = _siteHealthHits;
        }
    }

    if (outcome == Outcome::Confirmed && _best == NoSample)
        _best = index;

    if (outcome == Outcome::Confirmed && test != nullptr && !test->saved)
        Save(index, result);

    if (test != nullptr && result.saved)
    {
        LOG_INFO("OptiLL: candidate {} {} in an earlier launch, Present +{}{}", index + 1,
                 CandidateQueue::OutcomeName(outcome), result.lag, result.lagAssumed ? " assumed" : "");
    }
    else if (test != nullptr && result.loop)
    {
        LOG_INFO("OptiLL: candidate {} {} by the loop test, delay: {} us, its waits {} us, loop period {} us, "
                 "{}/{} pairs, Present +{} assumed",
                 index + 1, CandidateQueue::OutcomeName(outcome), result.delayUs, result.blockedUs, result.periodUs,
                 result.wins, result.pulses, result.lag);
    }
    else if (test != nullptr)
    {
        LOG_INFO("OptiLL: candidate {} {}, delay: {} us x{}, response: {} us{}, Present +{}{}, {}/{} pairs, "
                 "slack about {} us",
                 index + 1, CandidateQueue::OutcomeName(outcome), result.delayUs, result.frames, result.responseUs,
                 result.upscale ? " at the upscaler" : "", result.lag, result.lagAssumed ? " assumed" : "", result.wins,
                 result.pulses, std::max<int64_t>(0, int64_t(result.delayUs) * result.frames - result.responseUs));
    }
    else
    {
        LOG_INFO("OptiLL: candidate {} {} ({}/{})", index + 1, CandidateQueue::OutcomeName(outcome),
                 result.healthMatches, result.healthPresents);

        // The tested ones are logged when their test starts
        if (outcome == Outcome::HealthRejected)
            LogCandidate(index);
    }

    _completed = index + 1;
    AdvanceCandidate();
}

// Under _sampleMutex, nullptr when the budget is used up
Calibration::Sample* Calibration::TakeSample(uint32_t candidate, uint64_t present, uint64_t qpc)
{
    auto index = _samplesUsed.load();

    if (index >= MaxSamples)
        return nullptr;

    // A pair is one delayed and one control pulse in random order, neighbours see the same scene
    auto slot = _slots.load();
    auto treat = slot % 2 == 0 ? (Mix(_seed ^ present) & 1) != 0 : !_pairStartsTreated;

    if (slot % 2 == 0)
        _pairStartsTreated = treat;

    auto& sample = _samples[index];
    sample.present = present;
    sample.beginQpc = qpc;
    sample.endQpc = 0;
    sample.delayQpc = treat ? _delayQpc.load() : 0;
    sample.periodQpc = 0;
    sample.blockedQpc = 0;
    sample.candidate = candidate;
    sample.level = _level;
    sample.window = _window;
    sample.pair = slot / 2;
    sample.treated = treat;
    sample.complete = false;
    sample.invalidated = false;

    for (auto& interval : sample.intervals)
        interval = 0;

    sample.upscaleCount = 0;

    _samplesUsed = index + 1;
    _lastPulseStamp = present;
    _slots++;
    _inFlight++;

    // Open before the delay, a pipelined game presents while it runs
    (_level == 0 ? _openLoop : _open) = index;

    if (_level != 0)
        _openUpscale = index;

    return &sample;
}

void Calibration::Opportunity(uint64_t qpc, const WaitPeekDiscovery::Signature& signature)
{
    if (_stage != Stage::Testing || _blocked || _delayQpc == 0 || !OptiLL::IsSelected() || OptiLL::IsMenuOpen())
    {
        return;
    }

    auto trial = _current.load();

    if (trial >= _count)
        return;

    const auto& candidate = _plan.slots[trial];
    auto& pairs = OptiLL::Pairs();
    auto isCandidate = [&]()
    {
        return candidate.source == Source::PeekSite
                   ? CandidateQueue::SiteMatches(candidate, signature.peekCaller, GetCurrentThreadId(),
                                                 signature.waitFlags)
                   : pairs.State() == WaitPeekDiscovery::Stage::Locked && pairs.IsSelected(signature);
    };

    auto stamp = OptiLL::LastPresent();

    if (auto burst = _burst.load(); burst < MaxSamples)
    {
        ContinueBurst(burst, stamp, trial);
        return;
    }

    if (stamp == 0 || stamp % PulseSpacing != _pulseOffset || _lastPulseStamp == stamp || _open != NoSample ||
        _openLoop != NoSample || _slots >= LevelPairs(_level) * 2 || !isCandidate())
    {
        return;
    }

    std::unique_lock lock(_sampleMutex, std::try_to_lock);

    // No pulse after alt-tab, even before the next Present latches focus
    if (!lock.owns_lock() || _stage != Stage::Testing || _current != trial || OptiLL::LastPresent() != stamp ||
        _lastPulseStamp == stamp || _open != NoSample || _openLoop != NoSample || _slots >= LevelPairs(_level) * 2 ||
        !OptiLL::PollForeground())
    {
        return;
    }

    auto taken = TakeSample(trial, stamp, qpc);
    lock.unlock();

    if (taken == nullptr)
    {
        _blocked = true;
        CandidateFault(Fault::SampleBudget, trial);
        return;
    }

    auto& sample = *taken;
    auto treat = sample.treated;

    if (treat)
    {
        // Recheck right before the delay, a cancellation may have raced the reservation
        if (!_blocked && OptiLL::IsSelected() && _stage == Stage::Testing && !OptiLL::IsMenuOpen() &&
            _current == trial && isCandidate())
        {
            OptiLLHooks::Delay(sample.delayQpc);
        }
        else
        {
            sample.invalidated = true;
            CandidateFault(Fault::SafetyChanged, trial);
        }
    }

    sample.endQpc = OptiLL::Now();

    // The delay isn't the loop's waiting
    if (_loopTid == GetCurrentThreadId())
        MarkLoop(sample.endQpc);

    // More than 2 ms late, the thread was preempted
    if (treat && sample.endQpc - qpc > sample.delayQpc + OptiLL::QpcFrequency() / 500)
    {
        sample.invalidated = true;

        if (++_overshoots >= MaxOvershoots)
        {
            _blocked = true;
            CandidateFault(Fault::DelayOvershoot, trial);
        }
    }

    // The burst goes on with the next frames
    if (treat && !sample.invalidated && _level == Levels - 1)
    {
        _burstDelayed = 1;
        _burstLastPresent = stamp;
        _burst = uint32_t(taken - _samples.data());
    }

    _inFlight--;

    if (_stage == Stage::Testing && !_blocked)
        FrameMarkers::OnBoundary(stamp, treat);
}

void Calibration::ContinueBurst(uint32_t index, uint64_t present, uint32_t trial)
{
    auto& sample = _samples[index];

    // The next boundary, a delayed thread falls behind the Present thread and skips Present ordinals
    if (present <= _burstLastPresent)
        return;

    _burstLastPresent = present;
    _inFlight++;

    if (sample.invalidated || _blocked || _stage != Stage::Testing || _current != trial || !OptiLL::IsSelected() ||
        OptiLL::IsMenuOpen())
    {
        sample.invalidated = true;
        _burst = NoSample;
        _inFlight--;
        return;
    }

    auto begin = OptiLL::Now();
    OptiLLHooks::Delay(sample.delayQpc);

    if (OptiLL::Now() - begin > sample.delayQpc + OptiLL::QpcFrequency() / 500)
    {
        sample.invalidated = true;

        if (++_overshoots >= MaxOvershoots)
        {
            _blocked = true;
            CandidateFault(Fault::DelayOvershoot, trial);
        }
    }

    if (++_burstDelayed >= BurstFrames || sample.invalidated)
        _burst = NoSample;

    _inFlight--;
}

void Calibration::OnUpscale(uint64_t qpc)
{
    auto previous = _lastUpscaleQpc.exchange(qpc);
    auto open = _openUpscale.load();

    if (open >= MaxSamples || previous == 0)
        return;

    auto& sample = _samples[open];

    // From the first evaluate after the pulse began, its interval reaches back to the one before
    if (qpc <= sample.beginQpc)
        return;

    auto n = sample.upscaleCount.load();

    if (n < sample.window)
    {
        sample.upscale[n] = qpc - previous;
        sample.upscaleCount = n + 1;
    }

    if (n + 1 >= sample.window)
        _openUpscale.compare_exchange_strong(open, NoSample);
}

void Calibration::RecordResponse(uint64_t present, uint64_t interval)
{
    auto open = _open.load();

    if (open >= MaxSamples)
        return;

    auto& sample = _samples[open];

    if (present <= sample.present)
        return;

    auto lag = present - sample.present;

    // Every interval of the window is needed, a missed or ineligible Present spoils it
    if (lag > sample.window || interval == 0)
    {
        sample.invalidated = true;
        _open.compare_exchange_strong(open, NoSample);
        return;
    }

    sample.intervals[lag - 1] = interval;

    if (lag == sample.window)
    {
        auto complete = !sample.invalidated;

        for (uint32_t k = 0; k < sample.window; ++k)
            complete &= sample.intervals[k] != 0;

        sample.complete = complete;
        _open.compare_exchange_strong(open, NoSample);
    }
}

uint64_t Calibration::MarkLoop(uint64_t qpc)
{
    ULONG64 cycles = 0;

    if (!QueryThreadCycleTime(GetCurrentThread(), &cycles))
        return 0;

    auto fromQpc = _loopFromQpc.exchange(qpc);
    auto fromCycles = _loopFromCycles.exchange(cycles);
    auto tsc = __rdtsc();
    auto now = OptiLL::Now();

    if (fromQpc == 0 || qpc <= fromQpc || cycles < fromCycles || tsc <= _startTsc || now <= _startQpc)
        return 0;

    // Wall time minus the time it ran
    auto running = uint64_t(double(cycles - fromCycles) * double(now - _startQpc) / double(tsc - _startTsc));
    auto wall = qpc - fromQpc;
    return wall > running ? wall - running : 0;
}

void Calibration::LoopBoundary(uint64_t present, uint64_t qpc)
{
    if (_stage != Stage::Testing || _loopTid != GetCurrentThreadId())
        return;

    // Since the previous frame's boundary or the end of its delay
    auto blocked = MarkLoop(qpc);

    if (_lastLoopPresent.exchange(present) + 1 == present)
        _loopWaits[_loopWaitCount++ % _loopWaits.size()] = blocked;

    if (auto loop = _openLoop.load(); loop < MaxSamples)
        CloseLoop(loop, present, qpc, blocked);
}

void Calibration::CloseLoop(uint32_t index, uint64_t present, uint64_t qpc, uint64_t blocked)
{
    if (!_openLoop.compare_exchange_strong(index, NoSample))
        return;

    auto& sample = _samples[index];
    auto period = qpc - sample.beginQpc;

    // The next frame's boundary, a skipped one isn't comparable
    if (present != sample.present + 1 || sample.endQpc == 0 || period * 2 > _levelFrameQpc * 3)
    {
        sample.invalidated = true;
        return;
    }

    sample.periodQpc = period;
    sample.blockedQpc = blocked;
    sample.complete = !sample.invalidated;
}

// Both samples of every complete pair
uint32_t Calibration::CollectPairs(uint32_t candidate, uint32_t level,
                                   std::array<const Sample*, PairsPerLevel>& treated,
                                   std::array<const Sample*, PairsPerLevel>& control)
{
    std::array<const Sample*, PairsPerLevel> byPairTreated {}, byPairControl {};
    auto used = std::min(MaxSamples, _samplesUsed.load());

    for (uint32_t i = 0; i < used; ++i)
    {
        const auto& sample = _samples[i];

        if (sample.candidate != candidate || sample.level != level || sample.pair >= PairsPerLevel ||
            !sample.complete || sample.invalidated)
        {
            continue;
        }

        (sample.treated ? byPairTreated : byPairControl)[sample.pair] = &sample;
    }

    uint32_t pairs = 0;

    for (uint32_t p = 0; p < PairsPerLevel; ++p)
    {
        if (byPairTreated[p] != nullptr && byPairControl[p] != nullptr)
        {
            treated[pairs] = byPairTreated[p];
            control[pairs] = byPairControl[p];
            pairs++;
        }
    }

    return pairs;
}

namespace
{
// One response channel: each pair's delayed minus control intervals summed over the window
struct Channel
{
    uint32_t pairs = 0, wins = 0, lag = 1;
    int64_t responseUs = 0;
    bool pass = false;
};

template <typename Interval>
Channel EvaluateChannel(const std::array<const Calibration::Sample*, Calibration::PairsPerLevel>& treated,
                        const std::array<const Calibration::Sample*, Calibration::PairsPerLevel>& control,
                        uint32_t pairs, uint32_t window, Interval interval)
{
    Channel channel;

    // Delayed minus control interval per pair and lag, a slow scene change cancels out
    std::array<std::array<int64_t, Calibration::PairsPerLevel>, Calibration::MaxWindow> differences {};

    for (uint32_t i = 0; i < pairs; ++i)
    {
        auto full = true;

        for (uint32_t k = 0; k < window; ++k)
            full &= interval(*treated[i], k) != 0 && interval(*control[i], k) != 0;

        if (!full)
            continue;

        for (uint32_t k = 0; k < window; ++k)
            differences[k][channel.pairs] = int64_t(interval(*treated[i], k)) - int64_t(interval(*control[i], k));

        channel.pairs++;
    }

    // Too many dropped pulses, no verdict
    if (channel.pairs < Calibration::PairsPerLevel * 2 / 3)
        return channel;

    // The delay that isn't absorbed shows up somewhere in the window, so the verdict uses each pair's sum and no
    // lag is picked after the fact
    std::array<int64_t, Calibration::PairsPerLevel> sums {};

    for (uint32_t i = 0; i < channel.pairs; ++i)
    {
        for (uint32_t k = 0; k < window; ++k)
            sums[i] += differences[k][i];

        channel.wins += sums[i] > 0 ? 1 : 0;
    }

    // Where it shows up is the pipeline depth, reported only
    int64_t bestLagResponse = INT64_MIN;

    for (uint32_t k = 0; k < window; ++k)
    {
        if (auto response = Median(differences[k], channel.pairs); response > bestLagResponse)
        {
            bestLagResponse = response;
            channel.lag = k + 1;
        }
    }

    // The response is the delay minus the slack it used up, any fraction of it. 10 of 12 pairs and 0.5 ms.
    channel.responseUs = SignedQpcToUs(Median(sums, channel.pairs));
    channel.pass = channel.responseUs >= 500 && channel.wins * 6 >= channel.pairs * 5;
    return channel;
}
} // namespace

bool Calibration::Evaluate(uint32_t candidate, uint32_t level, Result& result)
{
    std::array<const Sample*, PairsPerLevel> treated {}, control {};
    auto pairs = CollectPairs(candidate, level, treated, control);
    auto window = level == Levels - 1 ? MaxWindow : ResponseWindow;

    auto present = EvaluateChannel(treated, control, pairs, window,
                                   [](const Sample& s, uint32_t k) { return s.intervals[k].load(); });
    auto upscale = EvaluateChannel(treated, control, pairs, window, [](const Sample& s, uint32_t k)
                                   { return k < s.upscaleCount ? s.upscale[k].load() : uint64_t(0); });

    // Present first, it measures the lag
    result.upscale = !present.pass && upscale.pass;
    const auto& used = result.upscale ? upscale : present;

    result.delayUs = uint32_t(QpcToUs(_delayQpc));
    result.frames = level == Levels - 1 ? BurstFrames : 1;
    result.pulses = used.pairs;
    result.wins = used.wins;
    result.responseUs = used.responseUs;

    // A burst's response is where the queue ran dry, the upscaler's isn't counted in Presents
    result.lagAssumed = result.frames > 1 || result.upscale;
    result.lag = result.lagAssumed ? 1 : used.lag;

    LOG_DEBUG("OptiLL: candidate {} level {}, Present: {} us at +{}, {}/{} pairs, upscaler: {} us at +{}, {}/{} "
              "pairs",
              candidate + 1, level, present.responseUs, present.lag, present.wins, present.pairs, upscale.responseUs,
              upscale.lag, upscale.wins, upscale.pairs);

    return used.pass;
}

bool Calibration::EvaluateLoop(uint32_t candidate, Result& result)
{
    std::array<const Sample*, PairsPerLevel> treated {}, control {};
    auto pairs = CollectPairs(candidate, 0, treated, control);
    auto delay = int64_t(_delayQpc.load());

    // A delay inside the slack moves no Present, only the pulse test measures the lag
    result.loop = true;
    result.lagAssumed = true;
    result.lag = 1;
    result.delayUs = uint32_t(QpcToUs(delay));
    result.pulses = pairs;

    if (pairs < PairsPerLevel * 2 / 3)
        return false;

    // Delayed minus control, per pair
    std::array<int64_t, PairsPerLevel> period {}, blocked {};
    uint32_t wins = 0;

    for (uint32_t i = 0; i < pairs; ++i)
    {
        period[i] = int64_t(treated[i]->periodQpc) - int64_t(control[i]->periodQpc);
        blocked[i] = int64_t(treated[i]->blockedQpc) - int64_t(control[i]->blockedQpc);
        wins += period[i] * 2 < delay && blocked[i] * 2 < -delay ? 1 : 0;
    }

    auto periodQpc = Median(period, pairs);
    auto blockedQpc = Median(blocked, pairs);
    result.wins = wins;
    result.periodUs = SignedQpcToUs(periodQpc);
    result.blockedUs = SignedQpcToUs(blockedQpc);
    result.responseUs = result.periodUs;

    LOG_DEBUG("OptiLL: candidate {} loop test, loop period: {} us, its waits: {} us, wins: {}/{}", candidate + 1,
              result.periodUs, result.blockedUs, wins, pairs);

    // The loop kept its period and waited the delay less, it's paced by the frame and not by a clock of its own. A win
    // here isn't a coin flip like a pulse's, 9 of 12 are enough.
    if (periodQpc * 4 > delay || blockedQpc * 2 > -delay || wins * 4 < pairs * 3)
        return false;

    // Paced isn't upstream: a thread woken once a frame by the renderer is paced too. It has to be the Present thread
    // or feed it, otherwise a Present has to move (pulse and burst).
    auto tid = CandidateThread(candidate);
    auto present = OptiLL::PresentThread();

    if (tid != present && WakeGraph::Hops(present, tid) > WakeGraph::MaxHops)
    {
        LOG_INFO("OptiLL: candidate {} is paced by the frame but not seen feeding the Present thread", candidate + 1);
        return false;
    }

    return true;
}

bool Calibration::EvaluateLag(uint32_t candidate, uint32_t& lag)
{
    std::array<const Sample*, PairsPerLevel> treated {}, control {};
    auto pairs = CollectPairs(candidate, LagLevel, treated, control);

    if (pairs < LagPairs * 2 / 3)
        return false;

    // The first Present the delay made late, the frames before it were queued already
    for (uint32_t k = 0; k < LagWindow; ++k)
    {
        std::array<int64_t, PairsPerLevel> differences {};

        for (uint32_t i = 0; i < pairs; ++i)
            differences[i] = int64_t(treated[i]->intervals[k].load()) - int64_t(control[i]->intervals[k].load());

        auto response = Median(differences, pairs);
        LOG_DEBUG("OptiLL: candidate {} lag test, Present +{}: {} us", candidate + 1, k + 1, SignedQpcToUs(response));

        if (response * 4 >= int64_t(_delayQpc.load()))
        {
            lag = std::min(k + 1, 4u);
            return true;
        }
    }

    return false;
}

Calibration::Sample* Calibration::BeginLagPulse(uint64_t present)
{
    auto due = [&]()
    {
        return _lagTesting && _stage == Stage::Monitoring && present % PulseSpacing == _pulseOffset &&
               _lastPulseStamp != present && _open == NoSample && _slots < LevelPairs(LagLevel) * 2;
    };

    if (!due())
        return nullptr;

    std::unique_lock lock(_sampleMutex, std::try_to_lock);

    if (!lock.owns_lock() || !due() || !OptiLL::PollForeground())
        return nullptr;

    return TakeSample(_current, present, OptiLL::Now());
}

void Calibration::EndLagPulse(Sample& sample)
{
    auto begin = OptiLL::Now();

    if (sample.treated)
        OptiLLHooks::Delay(sample.delayQpc);

    sample.endQpc = OptiLL::Now();

    // More than 2 ms late, the thread was preempted
    if (sample.endQpc - begin > sample.delayQpc + OptiLL::QpcFrequency() / 500)
        sample.invalidated = true;

    _inFlight--;
}

void Calibration::StopLagTest()
{
    _lagTesting = false;
    _lagSettled = 0;
}

void Calibration::ServiceLag(uint32_t candidate)
{
    auto& result = _results[candidate];

    // On the Present thread it's 1, one set in the menu needs no test. Force Disable stops the sleep.
    if (result.lagTested || LagOverride() != 0 || !FrameMarkers::IsPacing() || InputCommon::force_disabled() ||
        CandidateThread(candidate) == OptiLL::PresentThread())
    {
        StopLagTest();
        return;
    }

    if (!_lagTesting)
    {
        if (++_lagSettled < LagSettlePresents)
            return;

        // An uneven frame time has to do after a while
        _levelPresents++;

        if (!StartLevel(LagLevel))
            return;

        for (auto& sample : _samples)
        {
            if (sample.level == LagLevel)
                sample.invalidated = true;
        }

        _lagTesting = true;
        return;
    }

    auto timeout = ++_levelPresents >= LagPairs * 2 * PulseSpacing * 2;

    if ((_slots < LagPairs * 2 && !timeout) || _open != NoSample || SamplePending())
        return;

    StopLagTest();

    // The sleep shortens the pipeline and how long it sleeps depends on the lag, a new one is measured again with it
    uint32_t lag = result.lag;
    auto measured = EvaluateLag(candidate, lag);
    auto changed = lag != result.lag;
    // An earlier test that changed it had measured it
    auto known = measured || _lagTests != 0;
    result.lag = lag;
    result.lagAssumed = !known;
    result.lagTested = !changed || ++_lagTests >= MaxLagTests;

    LOG_INFO("OptiLL: candidate {} lag {} while pacing, Present +{}{}", candidate + 1,
             measured ? "measured" : "not measurable", lag, result.lagTested ? "" : ", measured again with it");

    // Not measurable is tried again in the next launch
    if (result.lagTested && known)
        Save(candidate, result);
}

void Calibration::FinishLevel(uint32_t candidate)
{
    Result result;

    if (_level == 0 ? EvaluateLoop(candidate, result) : Evaluate(candidate, _level, result))
    {
        CompleteCandidate(Outcome::Confirmed, &result);
        return;
    }

    // Waits it doesn't see, no slack, or a pulse hidden in the slack: a longer delay
    if (_level + 1 < Levels && StartLevel(_level + 1))
        return;

    CompleteCandidate(Outcome::NoResponse, &result);
}

void Calibration::Recover(uint64_t eligibleOrdinal)
{
    // A running delay finishes first
    if (SamplePending())
        return;

    {
        std::unique_lock lock(_sampleMutex, std::try_to_lock);

        if (!lock.owns_lock())
            return;

        if (auto open = _open.exchange(NoSample); open < MaxSamples)
            _samples[open].invalidated = true;

        if (auto loop = _openLoop.exchange(NoSample); loop < MaxSamples)
            _samples[loop].invalidated = true;

        _burst = NoSample;
    }

    auto word = _faultWord.exchange(0);
    auto candidate = word && uint32_t(word) - 1 < CandidateQueue::MaxCandidates ? uint32_t(word) - 1 : NoSample;

    if (candidate >= _count)
    {
        NoCandidateLeft();
        return;
    }

    auto fault = Fault(word >> 32);
    LOG_INFO("OptiLL: candidate {} fault: {}", candidate + 1, FaultName(fault));

    // Nothing wrong with the candidate, it's checked again
    if (fault == Fault::FGChanged && candidate == _current)
    {
        if (EnterCandidate(candidate))
            return;

        // Its pair couldn't be selected again
        _current = candidate;
    }

    _quarantineUntil[candidate] = eligibleOrdinal + RetryCooldown;
    auto completedBefore = _completed.load();
    CompleteCandidate(fault == Fault::FGChanged ? Outcome::Interrupted : Outcome::UnsafeStopped);

    // Contended, keep the fault for the next eligible Present
    if (_completed == completedBefore)
    {
        _faultWord = word;
        _stage = Stage::Recovering;
    }
}

void Calibration::Supervise(Stage stage, uint64_t eligibleOrdinal)
{
    if (stage == Stage::NoCandidate)
    {
        if (eligibleOrdinal % 30 == 0)
            TryRevalidate();

        return;
    }

    auto candidate = _current.load();

    if (candidate >= _completed)
    {
        NoCandidateLeft();
        return;
    }

    auto& pairs = OptiLL::Pairs();
    auto native = _plan.slots[candidate].source == Source::WaitPeek;

    if (native && pairs.State() != WaitPeekDiscovery::Stage::Locked)
    {
        LOG_INFO("OptiLL: candidate {} lost", candidate + 1);
        _quarantineUntil[candidate] = eligibleOrdinal + RetryCooldown;
        TryRevalidate(candidate);
        return;
    }

    uint32_t presents = 0, hits = 0;

    if (native)
    {
        auto status = pairs.Status();
        presents = uint32_t(status.lockedPresents);
        hits = uint32_t(status.lockedPresentsWithMatch);

        if (stage == Stage::Monitoring)
        {
            presents -= uint32_t(std::min<uint64_t>(presents, _monitorPresentBase));
            hits -= uint32_t(std::min<uint64_t>(hits, _monitorHitBase));
        }
    }
    else
    {
        CountSitePresent(true, presents, hits);
    }

    auto rebase = [&]()
    {
        if (native)
        {
            auto status = pairs.Status();
            _monitorPresentBase = status.lockedPresents;
            _monitorHitBase = status.lockedPresentsWithMatch;
        }
        else
        {
            ResetSiteHealth();
        }
    };

    if (stage == Stage::Revalidating)
    {
        if (CandidateQueue::HealthQualified(hits, presents))
        {
            rebase();
            _stage = Stage::Monitoring;
            LOG_INFO("OptiLL: monitoring candidate {}", candidate + 1);
        }
        else if (presents >= 240 || CandidateQueue::HealthHopeless(hits, presents))
        {
            LOG_INFO("OptiLL: candidate {} failed revalidation ({}/{})", candidate + 1, hits, presents);
            _quarantineUntil[candidate] = eligibleOrdinal + RetryCooldown;
            TryRevalidate(candidate);
        }

        return;
    }

    auto lagTested = _lagTesting.load();
    ServiceLag(candidate);

    // The lag test's delays cost some matches, its Presents don't count
    if (lagTested && !_lagTesting)
        rebase();

    if (presents < MonitorWindow || lagTested || _lagTesting)
        return;

    if (uint64_t(hits) * 100 < uint64_t(presents) * 95)
    {
        LOG_INFO("OptiLL: candidate {} lost health ({}/{})", candidate + 1, hits, presents);
        _quarantineUntil[candidate] = eligibleOrdinal + RetryCooldown;
        TryRevalidate(candidate);
        return;
    }

    rebase();
}

void Calibration::Present(uint64_t qpc, uint64_t stamp, bool eligible)
{
    if (!eligible)
    {
        _prevPresentQpc = 0;

        // A response window crossing the menu or a focus loss is useless
        if (auto open = _open.exchange(NoSample); open < MaxSamples)
            _samples[open].invalidated = true;

        if (auto loop = _openLoop.exchange(NoSample); loop < MaxSamples)
            _samples[loop].invalidated = true;

        if (auto burst = _burst.exchange(NoSample); burst < MaxSamples)
            _samples[burst].invalidated = true;

        return;
    }

    auto eligibleOrdinal = ++_eligible;
    auto interval = _prevPresentQpc != 0 && qpc > _prevPresentQpc ? qpc - _prevPresentQpc : 0;
    _prevPresentQpc = qpc;
    RecordResponse(stamp, interval);

    // A loop test sample whose next frame never came
    if (auto loop = _openLoop.load();
        loop < MaxSamples && stamp > _samples[loop].present + 2 && _openLoop.compare_exchange_strong(loop, NoSample))
    {
        _samples[loop].invalidated = true;
    }

    // A burst whose candidate stopped, its window is over and nothing it still delays is measured
    if (auto burst = _burst.load(); burst < MaxSamples && stamp > _samples[burst].present + _samples[burst].window)
        _burst.compare_exchange_strong(burst, NoSample);

    auto frequency = OptiLL::QpcFrequency();

    if (interval >= frequency / 1000 && interval <= frequency / 10)
        _intervals[_intervalCount++ % _intervals.size()] = interval;

    auto stage = _stage.load();

    if (stage == Stage::Off || stage == Stage::Cancelled)
        return;

    if (stage == Stage::Recovering)
    {
        Recover(eligibleOrdinal);
        return;
    }

    if (stage == Stage::NoCandidate || stage == Stage::Revalidating || stage == Stage::Monitoring)
    {
        Supervise(stage, eligibleOrdinal);
        return;
    }

    auto& pairs = OptiLL::Pairs();
    auto& sites = OptiLL::Sites();

    if (stage == Stage::Discovering)
    {
        auto pairStage = pairs.State();

        if (pairStage != WaitPeekDiscovery::Stage::Locked && pairStage != WaitPeekDiscovery::Stage::Unqualified)
            return;

        // Hooks don't read the plan while the count is 0
        auto pairStatus = pairs.Status();
        auto siteStatus = sites.Status();
        auto ranked = pairs.Ranked();
        auto rankedSites = sites.Ranked();
        _plan = CandidateQueue::Build(ranked, rankedSites, pairStatus.overflows != 0, siteStatus.overflows != 0);
        LoadSaved();

        if (pairStatus.overflows == 0 && siteStatus.overflows == 0)
            AddSaved(ranked, rankedSites);

        _count = _plan.count;

        // The saved candidate goes first
        for (uint32_t i = 0; i < _plan.count; ++i)
        {
            if (MatchesSaved(_plan.slots[i]))
            {
                std::rotate(_plan.slots.begin(), _plan.slots.begin() + i, _plan.slots.begin() + i + 1);
                break;
            }
        }

        LOG_INFO("OptiLL: discovery done, wait->Peek: {} ({}, best coverage: {}%), Peek sites: {}, candidates: {}",
                 WaitPeekDiscovery::StageName(pairStatus.stage), WaitPeekDiscovery::ReasonName(pairStatus.reason),
                 ranked.reported != 0 ? ranked.ranked[0].coveragePercent : 0,
                 PeekSiteDiscovery::StateName(siteStatus.state), _plan.count);

        if (_plan.count == 0)
            NoCandidateLeft();
        else
            AdvanceCandidate();

        return;
    }

    auto candidate = _current.load();

    if (candidate >= _count)
    {
        NoCandidateLeft();
        return;
    }

    auto native = _plan.slots[candidate].source == Source::WaitPeek;

    if (native && pairs.State() != WaitPeekDiscovery::Stage::Locked)
    {
        CandidateFault(Fault::CandidateLost, candidate);
        return;
    }

    if (stage == Stage::HealthCheck)
    {
        uint32_t presents = 0, hits = 0;

        if (native)
        {
            auto status = pairs.Status();
            presents = uint32_t(status.lockedPresents);
            hits = uint32_t(status.lockedPresentsWithMatch);
        }
        else
        {
            CountSitePresent(_currentKnown, presents, hits);
        }

        if (CandidateQueue::HealthQualified(hits, presents))
        {
            _results[candidate].healthPresents = presents;
            _results[candidate].healthMatches = hits;
            ResetTest();

            // Confirmed in an earlier launch, healthy now
            if (_currentKnown)
            {
                LogCandidate(candidate);
                auto saved = _savedResult;
                CompleteCandidate(Outcome::Confirmed, &saved);
                return;
            }

            // The frame time and the thread's waits come from frames seen while testing, the delay waits for them
            _intervalCount = 0;
            _loopTid = LoopThread();
            _stage = Stage::Testing;
            LOG_INFO("OptiLL: candidate {} healthy ({}/{}), pulse test", candidate + 1, hits, presents);
            LogCandidate(candidate);
        }
        else if (presents >= 240 || CandidateQueue::HealthHopeless(hits, presents))
        {
            CompleteCandidate(Outcome::HealthRejected);
        }

        return;
    }

    if (stage != Stage::Testing)
        return;

    // The frame time wasn't known yet
    if (_delayQpc == 0)
    {
        _levelPresents++;
        StartLevel(0);
        return;
    }

    auto seen = ++_levelPresents;
    auto done = _slots >= LevelPairs(_level) * 2;
    auto timeout = seen >= PairsPerLevel * 2 * PulseSpacing * 2;

    if ((done || timeout) && _open == NoSample && _openLoop == NoSample && _burst == NoSample && !SamplePending())
        FinishLevel(candidate);
}

void Calibration::ServiceRelearn(uint64_t qpc, bool eligible)
{
    // A requested one waits for gameplay too, the menu that asked for it is usually still open
    auto manual = _relearnRequested.load();

    if (!eligible || !OptiLL::IsSelected() || (!manual && _discoveryCycles >= MaxDiscoveryCycles))
    {
        return;
    }

    auto stage = _stage.load();
    auto eligibleNow = _eligible.load();

    if (!manual)
    {
        // A lost candidate is revalidated now and then, only one that's monitored again ends the wait
        if (stage != Stage::NoCandidate && stage != Stage::Revalidating)
        {
            _relearnIdleSince = 0;
            return;
        }

        if (_relearnIdleSince == 0)
            _relearnIdleSince = eligibleNow;

        if (stage != Stage::NoCandidate || eligibleNow - _relearnIdleSince < RelearnCooldown)
            return;
    }

    if (SamplePending() || OptiLLHooks::InPeek())
        return;

    std::unique_lock sampleLock(_sampleMutex, std::try_to_lock);

    if (!sampleLock.owns_lock())
        return;

    // Every hook leaves the discovery tables and the plan first, never wait for them on the Present thread
    std::unique_lock stateLock(OptiLL::StateMutex(), std::try_to_lock);

    if (!stateLock.owns_lock() || SamplePending())
        return;

    // Asked for from the menu, a fresh start with all cycles and the saved candidate only in the later ones
    auto cycle = manual ? 1 : _discoveryCycles + 1;

    _relearnRequested = false;
    OptiLL::Pairs().Restart(qpc, OptiLL::QpcFrequency());
    OptiLL::Sites().Begin();
    Start();
    _ignoreSaved = manual;
    _discoveryCycles = cycle;
    _awaitingFirstEligible = false;

    _relearnIdleSince = 0;

    LOG_INFO("OptiLL: rediscovering ({}), cycle {}/{}", manual ? "requested" : "no candidate", _discoveryCycles.load(),
             MaxDiscoveryCycles);
}

const char* Calibration::StageName(Stage stage)
{
    switch (stage)
    {
    case Stage::Off:
        return "Idle";
    case Stage::Discovering:
        return "Discovering input boundary";
    case Stage::HealthCheck:
        return "Checking candidate";
    case Stage::Testing:
        return "Testing candidate";
    case Stage::Cancelled:
        return "Stopped";
    case Stage::Recovering:
        return "Recovering";
    case Stage::Revalidating:
        return "Revalidating";
    case Stage::Monitoring:
        return "Monitoring";
    case Stage::NoCandidate:
        return "No usable candidate";
    }

    return "Unknown";
}

const char* Calibration::FaultName(Fault fault)
{
    switch (fault)
    {
    case Fault::None:
        return "None";
    case Fault::FGChanged:
        return "FG turned on or off";
    case Fault::CandidateLost:
        return "Candidate lost";
    case Fault::DelayOvershoot:
        return "Delays overshoot";
    case Fault::SampleBudget:
        return "Sample budget spent";
    case Fault::SafetyChanged:
        return "Safety condition changed";
    }

    return "Unknown";
}
