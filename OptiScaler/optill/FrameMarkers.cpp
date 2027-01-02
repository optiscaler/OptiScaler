#include "pch.h"
#include "FrameMarkers.h"

#include "Calibration.h"
#include "OptiLL.h"

#include <low_latency/input/input_optill.h>

// Frames waiting longer than this many Presents past their expected one are dropped
static constexpr uint64_t MaxFrameAge = 6;

void FrameMarkers::Init()
{
    HMODULE module = nullptr;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR) &_frames, &module))
    {
        return;
    }

    auto base = (uintptr_t) module;
    auto dos = (const IMAGE_DOS_HEADER*) base;
    auto nt = (const IMAGE_NT_HEADERS*) (base + dos->e_lfanew);

    if (dos->e_magic == IMAGE_DOS_SIGNATURE && nt->Signature == IMAGE_NT_SIGNATURE)
    {
        _moduleStart = base;
        _moduleEnd = base + nt->OptionalHeader.SizeOfImage;
    }
}

bool FrameMarkers::IsOwnCode(void* caller)
{
    auto pc = (uintptr_t) caller;
    return pc >= _moduleStart && pc < _moduleEnd;
}

// Frame ids only grow, a marker for an older frame than the last one sent is late
static bool Advance(std::atomic<uint64_t>& last, uint64_t id)
{
    auto old = last.load();

    while (old < id)
    {
        if (last.compare_exchange_weak(old, id))
            return true;
    }

    return false;
}

void FrameMarkers::EndSimulation(uint64_t frameId)
{
    if (_pacing && Advance(_simEnded, frameId))
    {
        OptiLL::ReferenceSimEnd(OptiLL::Now());
        InputOptiLL::Marker(MarkerType::SIMULATION_END, frameId);

        // The previous frame's Present came first, rendering waited for this
        auto waited = _presentBlocks || !_commandHooks;

        if (auto pending = frameId; waited && _renderFrame.compare_exchange_strong(pending, 0))
            StartRender(frameId);
    }
}

void FrameMarkers::StartRender(uint64_t frameId)
{
    EndSimulation(frameId);

    if (_pacing && Advance(_renderStarted, frameId))
        InputOptiLL::Marker(MarkerType::RENDERSUBMIT_START, frameId);
}

void FrameMarkers::StartRenderWithoutCommands(uint64_t frameId)
{
    if (_commandHooks || _simEnded < frameId)
        return;

    if (auto pending = frameId; _renderFrame.compare_exchange_strong(pending, 0))
        StartRender(frameId);
}

void FrameMarkers::UpdateInFlight()
{
    uint32_t count = 0;

    for (const auto& frame : _frames)
        count += frame.state != FrameState::Free ? 1 : 0;

    _inFlight = count;
}

void FrameMarkers::ResetFrames()
{
    _count.abandoned += _inFlight.load();

    for (auto& frame : _frames)
        frame = {};

    _lastOrigin = UINT64_MAX;
    _lastAnchor = UINT64_MAX;
    _missedPresent = false;
    _heldBack = false;
    _offset = NoOffset;
    _offPresents = 0;
    _offsetPresents = 0;
    _lastBoundaryQpc = 0;
    _loopQpc = 0;
    _previousRanQpc = 0;
    _simFrame = 0;
    _renderFrame = 0;
    _readRate = {};
    UpdateInFlight();
}

void FrameMarkers::RequestReset()
{
    _resetPending = true;

    if (std::unique_lock lock(_mutex, std::try_to_lock); lock.owns_lock() && _resetPending.exchange(false))
        ResetFrames();
}

void FrameMarkers::Reset() { RequestReset(); }

void FrameMarkers::OnMenuOpen(bool open)
{
    _menuOpen = open;

    // The first Present after the menu must not bind to a frame from before it
    _awaitBoundary = true;
    RequestReset();
}

void FrameMarkers::SetSource(Source source)
{
    if (_source.exchange(source) == source)
        return;

    RequestReset();
}

void FrameMarkers::Configure(uint32_t lag, bool pacing)
{
    lag = std::clamp(lag, 1u, 4u);
    _commandHooks = OptiLL::GameApi() == API::DX12;

    if (_lag.exchange(lag) != lag)
    {
        if (pacing && _pacing)
            LOG_INFO("OptiLL: Present lag changed to +{}", lag);

        RequestReset();
    }

    // The frame's whole CPU work is between its boundary and its own Present
    auto fullMarkers = lag == 1 && _boundaryTid != 0 && _boundaryTid == OptiLL::PresentThread();

    if (_fullMarkers.exchange(fullMarkers) != fullMarkers)
        LOG_INFO("OptiLL: simulation end and render submit start markers {}", fullMarkers ? "on" : "off");

    if (_pacing.exchange(pacing) == pacing)
        return;

    LOG_INFO("OptiLL: pacing {} ({}{}), Present +{}", pacing ? "on" : "off",
             Calibration::StageName(Calibration::CurrentStage()), _menuOpen ? ", menu open" : "", lag);

    // Low latency off while not pacing, the output starts a fresh schedule when it's back on
    if (pacing)
        InputOptiLL::Start();
    else
        InputOptiLL::Stop();

    RequestReset();
}

void FrameMarkers::Expire(uint64_t present)
{
    auto lag = _lag.load();

    for (auto& frame : _frames)
    {
        if (frame.state == FrameState::Free)
            continue;

        // A Present return dropped under contention, or a frame its Present never matched
        auto since = frame.state == FrameState::PresentOpen ? frame.presentId : frame.originPresent + lag;

        if (present > since && present - since > MaxFrameAge)
        {
            _count.abandoned++;
            frame = {};
        }
    }

    UpdateInFlight();
}

void FrameMarkers::OnGamePresent(uint64_t present)
{
    auto now = OptiLL::Now();

    if (auto previous = _gamePresentQpc.exchange(now); previous != 0 && now > previous)
        _presentIntervalQpc = now - previous;

    _gamePresent = present;
}

void FrameMarkers::CountSleep(uint64_t slept)
{
    _sleepTotal += slept;
    _sleeps++;

    for (auto max = _sleepMax.load(); slept > max && !_sleepMax.compare_exchange_weak(max, slept);)
    {
    }
}

void FrameMarkers::OnBoundary(uint64_t present, bool diagnosticSleep)
{
    if (!OptiLL::IsEnabled() || present == 0 || _menuOpen)
        return;

    auto lastError = GetLastError();
    uint64_t frameId = 0;

    if (std::unique_lock lock(_mutex, std::try_to_lock); lock.owns_lock())
    {
        if (_resetPending.exchange(false))
            ResetFrames();

        Expire(present);
        _boundaries++;

        // A new frame once the loop ran half as long as it does without our sleep, counted from the sleep's end: the
        // game's message pump Peeks again right after it, a Present may have come meanwhile. The Present interval
        // only until a loop was timed.
        auto now = OptiLL::Now();
        auto last = _lastBoundaryQpc.load();
        auto ran = now > last ? now - last : 0;
        auto loop = _loopQpc != 0 ? _loopQpc : _presentIntervalQpc.load();
        auto ranHalf = last == 0 || ran * 2 >= loop;

        // In GPU bound scenes our sleep takes most of the loop's waits, what's left is less than half. A game that
        // reads its input once a loop loses no frames to that. An eighth, a slow message can split a loop.
        auto startsLoop =
            WaitPeekDiscovery::StartsLoop(now, std::exchange(_lastReadQpc, now), last, OptiLL::QpcFrequency());

        if (startsLoop)
            _readRate.Count(present);

        // On the Present thread a Present always separates two loops
        if (_fullMarkers ? present != _lastOrigin : ranHalf || (startsLoop && _readRate.single && ran * 8 >= loop))
        {
            // Presents without a frame twice in a row: the loop was timed too long, with the game's own wait our sleep
            // replaces. Once is only a Present that came early, off the Present thread.
            auto missed = _lastOrigin != UINT64_MAX && present > _lastOrigin + 1;
            auto skipped = missed && _missedPresent;
            Frame* free = nullptr;
            uint32_t waiting = 0;

            for (auto& frame : _frames)
            {
                if (frame.state == FrameState::Free)
                    free = &frame;
                else if (frame.state == FrameState::AwaitPresent)
                    waiting++;
            }

            // Already one more than the pipeline holds, more frames than Presents would only queue up
            if (waiting > _lag)
            {
                _heldBack = true;
                _heldBackFrames++;
            }
            else if (free != nullptr)
            {
                // Two loops long after one that was held back
                auto timed = last != 0 && !std::exchange(_heldBack, false);

                if (timed && ran < _shortestLoop)
                    _shortestLoop = ran;

                _lastOrigin = present;
                _missedPresent = missed;
                _lastBoundaryQpc = now;

                // The longer of the last two, a loop split by a late read doesn't shorten it for good. A spike counts
                // as twice the loop at most and a stall over 100 ms not at all, or the loops after it would be skipped
                // until they add up to it.
                if (timed && skipped)
                {
                    _loopQpc = loop / 2;
                    _previousRanQpc = 0;
                }
                else if (timed && ran <= OptiLL::QpcFrequency() / 10)
                {
                    ran = std::min(ran, loop * 2);
                    _loopQpc = std::max(ran, _previousRanQpc);
                    _previousRanQpc = ran;
                }

                free->state = FrameState::AwaitPresent;
                free->id = ++_frameIdCounter;
                free->originPresent = present;
                _boundaryTid = GetCurrentThreadId();
                _awaitBoundary = false;
                _count.started++;
                UpdateInFlight();
                frameId = free->id;
                _sleeping = _pacing ? frameId : 0;
            }
        }
    }
    else
    {
        _count.contention++;
    }

    if (frameId != 0)
    {
        // A treated boundary is shifted by the delay, only untreated ones are compared with the engine's tick
        if (!diagnosticSleep)
            OptiLL::ReferenceBoundary(OptiLL::Now());

        // The previous frame's simulation ended at the latest here, with lag 1 it's the next one to render
        if (auto previous = _simFrame.exchange(frameId); previous != 0 && previous > _simEnded)
        {
            EndSimulation(previous);

            if (!_fullMarkers && _lag == 1)
            {
                _renderFrame = previous;
                StartRenderWithoutCommands(previous);
            }
        }

        if (_pacing)
        {
            // The output sleeps in either, LatencyFlex's Reflex ID mode at the simulation start
            auto pulse = Calibration::BeginLagPulse(present);
            auto begin = OptiLL::Now();
            InputOptiLL::Sleep(frameId);

            if (pulse != nullptr)
                Calibration::EndLagPulse(*pulse);

            // Not when pacing stopped or the frames were dropped while it slept (focus loss, menu, FG): nothing would
            // end this frame. Nor when its Present came already, that ended it.
            if (_pacing && _simFrame == frameId && _simEnded < frameId)
            {
                InputOptiLL::Marker(MarkerType::SIMULATION_START, frameId);
                _simStarted = frameId;

                // Shown at the next Present, without a wait nothing shows its simulation end before that
                if (uint32_t candidate = 0;
                    _lag == 1 && !_fullMarkers && !_commandHooks && !Calibration::IsCurrentWaitPeek(candidate))
                {
                    _renderFrame = frameId;
                }
            }

            auto end = OptiLL::Now();
            _lastBoundaryQpc = end;
            CountSleep(end - begin);
        }

        _sleeping = 0;

        // Full markers: the boundary thread's first command is this frame's
        if (_fullMarkers)
        {
            _renderFrame = frameId;

            // Its whole CPU work counts as rendering then. Not when the frames were dropped while it slept.
            if (!_commandHooks && _simFrame == frameId)
            {
                EndSimulation(frameId);
                StartRenderWithoutCommands(frameId);
            }
        }
    }

    SetLastError(lastError);
}

void FrameMarkers::OnCommandListOp(void* caller)
{
    // Frequent, only the first one once a frame is up to render does anything. With full markers only the boundary
    // thread's count, it records the frame itself. Otherwise the boundary thread is still simulating.
    auto frameId = _renderFrame.load();

    if (frameId == 0 || !_commandHooks || !_pacing || _menuOpen ||
        (GetCurrentThreadId() == _boundaryTid) != _fullMarkers || _presentBlocks)
    {
        return;
    }

    // OptiScaler's own command lists
    if (_moduleStart == 0 || caller == nullptr || IsOwnCode(caller))
        return;

    // Another frame's or an upload, this one still sleeps or hasn't come to its boundary
    if (_simStarted < frameId)
    {
        if (_earlyFrame != frameId)
        {
            _earlyFrame = frameId;
            _earlyCommands++;
        }

        return;
    }

    if (_renderFrame.compare_exchange_strong(frameId, 0))
    {
        auto lastError = GetLastError();
        StartRender(frameId);
        SetLastError(lastError);
    }
}

// A boundary without a wait doesn't show where the simulation ends, the next boundary can come after the frame's
// Present. Its render start would only be sent at the Present then, too late for the GPU timing. The first command is
// the start.
void FrameMarkers::OnImmediateCommand()
{
    auto frameId = _renderFrame.load();

    // Not while it still sleeps, nor inside the Present, an overlay's commands aren't the game's. After one that
    // blocked it's still the start, LatencyFleX 2 counts that time itself.
    if (frameId == 0 || _commandHooks || !_pacing || _menuOpen || _fullMarkers || _simStarted < frameId ||
        _presentBeginQpc != 0 || GetCurrentThreadId() == _boundaryTid)
    {
        return;
    }

    if (uint32_t candidate = 0; Calibration::IsCurrentWaitPeek(candidate))
        return;

    if (_renderFrame.compare_exchange_strong(frameId, 0))
        StartRender(frameId);
}

void FrameMarkers::OnSimulationEnd()
{
    if (!_pacing || _fullMarkers || _menuOpen || GetCurrentThreadId() != _boundaryTid)
        return;

    auto frameId = _simFrame.load();

    if (frameId == 0 || frameId <= _simEnded)
        return;

    auto lastError = GetLastError();
    EndSimulation(frameId);

    // Shown at the next Present, it's the next one to render
    if (_lag == 1)
    {
        _renderFrame = frameId;
        StartRenderWithoutCommands(frameId);
    }

    SetLastError(lastError);
}

uint64_t FrameMarkers::OnPresentBegin(Source source)
{
    if (!OptiLL::IsEnabled() || _menuOpen || _resetPending || _awaitBoundary || source != _source)
        return 0;

    auto lastError = GetLastError();
    uint64_t token = 0, next = 0;
    auto present = _gamePresent.load();
    auto lag = _lag.load();

    if (std::unique_lock lock(_mutex, std::try_to_lock); !lock.owns_lock())
    {
        _count.contention++;
    }
    else if (present != 0 && _lastAnchor != present)
    {
        _lastAnchor = present;
        Expire(present);

        // A fixed offset, set again only when it's off for a while: a boundary close to the Present moves it by one now
        // and then. One too new for good would end frames before their start marker, or before they render. With full
        // markers the Present always shows the newest frame.
        Frame* match = nullptr;
        auto ideal = int64_t(_frameIdCounter.load()) - int64_t(lag - 1);
        auto off = _offset != NoOffset && int64_t(present) - _offset != ideal;
        _offPresents = off ? _offPresents + 1 : 0;

        // The first one is often off, the sleep that starts with it moves the boundaries
        auto resync = ++_offsetPresents <= SettlePresents ? SettleResyncPresents : ResyncPresents;

        if (_fullMarkers || _offset == NoOffset || _offPresents >= resync)
        {
            _offset = int64_t(present) - ideal;
            _offPresents = 0;
        }

        auto target = uint64_t(std::max<int64_t>(0, int64_t(present) - _offset));

        // One too new. It isn't always off when the boundaries come close to the Presents, that would take too long.
        if (uint64_t sleeping = _sleeping; sleeping != 0 && target >= sleeping)
        {
            target = sleeping - 1;
            _offset = int64_t(present) - int64_t(target);
            _offPresents = 0;
            _earlyPresents++;
        }

        next = target + 1;

        for (auto& frame : _frames)
        {
            if (frame.state != FrameState::AwaitPresent)
                continue;

            if (frame.id == target)
                match = &frame;
            else if (frame.id < target)
            {
                // Its Present went by unmatched
                _count.abandoned++;
                frame = {};
            }
        }

        if (match != nullptr)
        {
            match->presentId = present;
            match->source = source;
            match->state = FrameState::PresentOpen;
            token = match->id;
        }
        else
        {
            _count.noFrame++;
        }

        UpdateInFlight();
    }

    // Off the Present thread with lag 2 and more: does the game's Present wait for the display or frame generation
    auto pipelined = _pacing && !_fullMarkers && lag > 1;
    _presentBeginQpc = OptiLL::Now();

    if (token != 0 && _pacing)
    {
        // Whatever wasn't seen, the chain still has to be complete
        auto pending = token;
        _renderFrame.compare_exchange_strong(pending, 0);
        StartRender(token);

        InputOptiLL::Marker(MarkerType::RENDERSUBMIT_END, token);
        InputOptiLL::Marker(MarkerType::PRESENT_START, token);
    }

    // A Present that blocks is part of the next frame's rendering, or the output expects frames faster than they can be
    // shown. Only when it does: our own sleep would count as rendering otherwise and make itself longer.
    _presentBlocks = pipelined && _presentBlockedQpc * 3 > _presentIntervalQpc;

    if (next != 0 && _presentBlocks)
    {
        _renderFrame = next;

        if (auto pending = next; _simEnded >= next && _renderFrame.compare_exchange_strong(pending, 0))
            StartRender(next);
    }

    SetLastError(lastError);
    return token;
}

void FrameMarkers::OnPresentEnd(Source source, uint64_t token)
{
    // Frame generation's own Presents end on its thread while the game's still blocks
    if (source == _source)
    {
        if (auto begin = _presentBeginQpc.exchange(0); begin != 0)
            _presentBlockedQpc = OptiLL::Now() - begin;
    }

    // Lag 2 and more: the frame shown at the next Present is the next one to render
    auto opensNext = _pacing && !_fullMarkers && _lag > 1 && !_presentBlocks && source == _source && !_menuOpen;

    if (token == 0 && !opensNext)
        return;

    auto lastError = GetLastError();
    uint64_t opened = 0;

    if (std::unique_lock lock(_mutex, std::try_to_lock); lock.owns_lock())
    {
        // The next Present's
        auto next = _offset != NoOffset ? uint64_t(std::max<int64_t>(0, int64_t(_gamePresent + 1) - _offset)) : 0;

        for (auto& frame : _frames)
        {
            if (token != 0 && frame.state == FrameState::PresentOpen && frame.id == token && frame.source == source)
            {
                _count.completed++;
                frame = {};
                UpdateInFlight();
            }
            else if (opensNext && frame.state == FrameState::AwaitPresent && frame.id == next)
            {
                _renderFrame = frame.id;
                opened = frame.id;
            }
        }
    }
    else
    {
        // Expire() frees the frame later
        _count.contention++;
    }

    if (_pacing && token != 0)
        InputOptiLL::Marker(MarkerType::PRESENT_END, token);

    if (opened != 0)
        StartRenderWithoutCommands(opened);

    SetLastError(lastError);
}

void FrameMarkers::LogPacing(uint64_t present, uint64_t qpc)
{
    if (!_pacing)
    {
        _pacingFrom = 0;
        return;
    }

    if (_pacingFrom == 0 || qpc <= _pacingQpc)
    {
        _pacingFrom = present;
        _pacingQpc = qpc;
        _sleepTotal = 0;
        _sleeps = 0;
        _sleepMax = 0;
        _boundaries = 0;
        _heldBackFrames = 0;
        _polls = 0;
        _shortestLoop = UINT64_MAX;
        _count.started = 0;
        _count.completed = 0;
        _count.abandoned = 0;
        _count.noFrame = 0;
        _count.contention = 0;
        _earlyPresents = 0;
        _earlyCommands = 0;
        return;
    }

    if (present - _pacingFrom < 240)
        return;

    auto frequency = OptiLL::QpcFrequency();
    auto sleeps = _sleeps.exchange(0);
    auto total = _sleepTotal.exchange(0);
    auto max = _sleepMax.exchange(0);
    auto shortest = _shortestLoop.exchange(UINT64_MAX);

    LOG_INFO("OptiLL: pacing over {} Presents: {} sleeps, average {} us, longest {} us, Present interval {} us, "
             "input checks: {}, polls: {}, frames held back: {}, shortest loop {} us",
             present - _pacingFrom, sleeps, sleeps ? total * 1000000 / frequency / sleeps : 0,
             max * 1000000 / frequency, (qpc - _pacingQpc) * 1000000 / frequency / (present - _pacingFrom),
             _boundaries.exchange(0), _polls.exchange(0), _heldBackFrames.exchange(0),
             shortest != UINT64_MAX ? shortest * 1000000 / frequency : 0);

    LOG_INFO("OptiLL: frames started: {}, shown: {}, dropped: {}, Presents without a frame: {}, contention: {}, "
             "in flight: {}, too early: {} Presents, {} commands, Present +{}, source: {}, markers: {}",
             _count.started.exchange(0), _count.completed.exchange(0), _count.abandoned.exchange(0),
             _count.noFrame.exchange(0), _count.contention.exchange(0), _inFlight.load(), _earlyPresents.exchange(0),
             _earlyCommands.exchange(0), _lag.load(), magic_enum::enum_name(_source.load()),
             _fullMarkers ? "full" : "estimated");

    _pacingFrom = present;
    _pacingQpc = qpc;
}
