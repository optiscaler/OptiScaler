#include "pch.h"
#include "OptiLL.h"

#include "Calibration.h"
#include "OptiLLHooks.h"
#include "FrameMarkers.h"
#include "ThreadNames.h"

#include <Config.h>
#include <State.h>
#include <low_latency/input/input_common.h>

static WaitPeekDiscovery _pairs;
static PeekSiteDiscovery _sites;

WaitPeekDiscovery& OptiLL::Pairs() { return _pairs; }
PeekSiteDiscovery& OptiLL::Sites() { return _sites; }

uint64_t OptiLL::Now()
{
    LARGE_INTEGER value {};
    QueryPerformanceCounter(&value);
    return (uint64_t) value.QuadPart;
}

bool OptiLL::PollForeground()
{
    if (_menuOpen)
        return false;

    DWORD pid = 0;
    auto foreground = GetForegroundWindow();
    return foreground != nullptr && GetWindowThreadProcessId(foreground, &pid) && pid == GetCurrentProcessId();
}

API OptiLL::GameApi()
{
    auto& state = State::Instance();

    // Reprojection's swapchain has no present scope for the frames yet
    if (state.activeFgOutput == FGOutput::Reprojection)
        return API::NotSelected;

    // A D3D11 game's frames presented through D3D12 for FG, the swapchain's API is D3D12 then
    if (state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12)
        return API::DX11;

    // The upscaler's API, without one the swapchain's
    return state.api != API::NotSelected ? state.api : state.swapchainApi;
}

void OptiLL::UpdateSelection(bool selected)
{
    _selected = selected;

    if (!selected && _running)
        Stop();

    // Selecting it again retries a failed start
    if (!selected)
        _startAttempted = false;

    // Stop() disables it
    if (!selected || !_running || _enabled.exchange(true))
        return;

    LOG_INFO("OptiLL: enabled");
    FrameMarkers::Reset();
}

void OptiLL::Start()
{
    _startAttempted = true;
    _hookError = 0;

    LARGE_INTEGER frequency {};

    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
        return;

    _qpcFrequency = (uint64_t) frequency.QuadPart;
    _seed = Now() ^ ((uint64_t) GetCurrentProcessId() << 32) ^ GetCurrentThreadId();
    FrameMarkers::Init();

    long error = 0;
    auto config = Config::Instance();
    OptiLLHooks::Options options { .sleep = config->OptiLLSleepHooks.value_or_default(),
                                   .signals = config->OptiLLSignalHooks.value_or_default() };
    auto threadNames = config->OptiLLThreadNames.value_or_default();

    if (!OptiLLHooks::Hook(options, error))
    {
        _hookError = error;
        LOG_ERROR("OptiLL: wait hooks failed: {}", error);
        return;
    }

    if (threadNames)
        ThreadNames::Install();

    _pairs.Begin(Now(), _qpcFrequency);
    _sites.Begin();
    Calibration::Start();
    _running = true;

    LOG_INFO(
        "OptiLL: started on {}, FG output: {}, Present lag: {}, sleep hooks: {}, signal hooks: {}, thread names: {}",
        magic_enum::enum_name(GameApi()), magic_enum::enum_name(State::Instance().activeFgOutput),
        config->OptiLLPresentLag.value_or_default(), options.sleep, options.signals, threadNames);
}

void OptiLL::Stop()
{
    // The output's low latency goes off with pacing
    FrameMarkers::Configure(1, false);
    _enabled = false;
    _running = false;
    OptiLLHooks::Unhook();
    ThreadNames::Uninstall();
    _startAttempted = false;
    LOG_INFO("OptiLL: stopped, hooks removed");
}

void OptiLL::GamePresent(PresentSource source)
{
    auto selected =
        Config::Instance()->LowLatencyInput.value_or_default() == LowLatencyInput::OptiLowLatency && Supported();
    UpdateSelection(selected);

    if (!_running)
    {
        if (!selected || _startAttempted)
            return;

        Start();
        UpdateSelection(selected);
    }

    if (!_enabled)
        return;

    auto lastError = GetLastError();
    auto qpc = Now();
    auto present = _lastPresent + 1;
    _lastPresent = present;
    _presentTid = GetCurrentThreadId();
    FrameMarkers::SetSource((FrameMarkers::Source) source);
    FrameMarkers::OnGamePresent(present);

    // Only a foreground Present is evidence. With FG this is still the game's own frame, only real ones get here.
    auto eligible = PollForeground();

    // Whatever was seen before the first eligible Present (loading screens, menus) is dropped
    if (eligible && Calibration::CurrentStage() == Calibration::Stage::Discovering &&
        Calibration::ConsumeFirstEligible())
    {
        _pairs.Begin(qpc, _qpcFrequency);
        _sites.Begin();
    }

    auto before = _pairs.State();
    _sites.OnPresent(present, eligible);
    _pairs.Present(qpc, present, eligible);
    auto after = _pairs.State();

    if ((before == WaitPeekDiscovery::Stage::Calibrating || before == WaitPeekDiscovery::Stage::Recalibrating) &&
        (after == WaitPeekDiscovery::Stage::Locked || after == WaitPeekDiscovery::Stage::Unqualified))
    {
        _sites.Finalize();
    }

    Calibration::Present(qpc, present, eligible);

    // The confirmed boundary paces through OptiLL's input, only in gameplay
    auto monitoring = eligible && Calibration::CurrentStage() == Calibration::Stage::Monitoring;
    FrameMarkers::Configure(Calibration::SelectedLag(), monitoring || (eligible && Calibration::PresentFallback()));

    Calibration::ServiceRelearn(qpc, eligible);
    LogReference();
    FrameMarkers::LogPacing(present, qpc);

    SetLastError(lastError);
}

OptiLL::PresentScope::PresentScope(UINT flags, PresentSource source)
    : _source(source), _counted((flags & DXGI_PRESENT_TEST) == 0 && (source == PresentSource::FG) == _fgActive.load())
{
    if (_counted && _presentDepth++ == 0)
        GamePresent(_source);
}

OptiLL::PresentScope::~PresentScope()
{
    if (_counted && --_presentDepth == 0)
        GamePresentEnd();
}

void OptiLL::GamePresentEnd()
{
    // No input boundary found, the next frame starts when the game's Present returns
    if (_enabled && FrameMarkers::IsPacing() && Calibration::PresentFallback())
        FrameMarkers::OnBoundary(_lastPresent, true);
}

OptiLL::SwapchainPresentScope::SwapchainPresentScope(PresentSource source, bool willPresent)
    : _source(source), _token(willPresent ? FrameMarkers::OnPresentBegin((FrameMarkers::Source) source) : 0)
{
}

OptiLL::SwapchainPresentScope::~SwapchainPresentScope()
{
    FrameMarkers::OnPresentEnd((FrameMarkers::Source) _source, _token);
}

static int64_t MedianUs(std::array<int64_t, 240> values, uint32_t count)
{
    if (count == 0)
        return 0;

    std::sort(values.begin(), values.begin() + count);
    auto frequency = int64_t(OptiLL::QpcFrequency());
    return frequency ? values[count / 2] * 1000000 / frequency : 0;
}

void OptiLL::OnEngineTick(bool start)
{
    if (!_enabled)
        return;

    auto now = Now();

    if (start)
    {
        _tickStartQpc = now;
        _tickTid = GetCurrentThreadId();
        return;
    }

    // Tick end after our simulation end of the same frame
    if (auto simEnd = _lastSimEndQpc.load(); simEnd != 0 && now > simEnd)
    {
        if (auto n = _refTickEnds.load(); n < RefFrames)
        {
            _refTickEnd[n] = int64_t(now - simEnd);
            _refTickEnds = n + 1;
        }
    }
}

void OptiLL::ReferenceSimEnd(uint64_t qpc) { _lastSimEndQpc = qpc; }

// Hook thread, the Present thread logs and starts over once it's full
void OptiLL::ReferenceBoundary(uint64_t qpc)
{
    auto tickStart = _tickStartQpc.load();
    auto n = _refBoundaries.load();

    if (tickStart == 0 || n >= RefFrames)
        return;

    // Our boundary after the engine's tick start
    _refBoundary[n] = int64_t(qpc) - int64_t(tickStart);
    _refSameThread += _tickTid == GetCurrentThreadId() ? 1 : 0;
    _refBoundaries = n + 1;
}

void OptiLL::LogReference()
{
    auto n = _refBoundaries.load();

    if (n < RefFrames)
        return;

    LOG_INFO("OptiLL: Unreal tick reference over {} frames: boundary {} us after tick start, on its thread {}%, "
             "tick end {} us after simulation end ({} frames)",
             n, MedianUs(_refBoundary, n), _refSameThread * 100 / n, MedianUs(_refTickEnd, _refTickEnds),
             _refTickEnds.load());

    _refTickEnds = 0;
    _refSameThread = 0;
    _refBoundaries = 0;
}

void OptiLL::OnUpscale()
{
    if (_enabled)
        Calibration::OnUpscale(Now());
}

void OptiLL::OnCommandListOp(void* caller)
{
    if (_enabled)
        FrameMarkers::OnCommandListOp(caller);
}

void OptiLL::SetMenuOpen(bool open)
{
    if (_menuOpen == open)
        return;

    // Opening stops evidence first, closing removes the menu time from discovery before evidence resumes
    if (open)
    {
        _menuOpen = true;
        OptiLLHooks::MenuTransition();
        _pairs.MenuPause(true, Now());
    }
    else
    {
        _pairs.MenuPause(false, Now());
        OptiLLHooks::MenuTransition();
        _menuOpen = false;
    }

    FrameMarkers::OnMenuOpen(open);
}

void OptiLL::SetFGActive(bool active)
{
    if (_fgActive.exchange(active) == active)
        return;

    // The game's frame timing changes, frames in flight are dropped
    FrameMarkers::Reset();

    if (!_running)
        return;

    LOG_INFO("OptiLL: FG {}", active ? "on" : "off");
    Calibration::OnFGChanged(active);
}

void OptiLL::Recalibrate()
{
    if (_running)
        Calibration::RequestRelearn();
}

std::string OptiLL::StatusText()
{
    if (!Supported())
        return "Not available with reprojection FG";

    if (!_running)
        return _hookError != 0 ? "Couldn't start, see the log" : "Starts with the next frame";

    if (InputCommon::force_disabled())
        return "Off, Force State is set to Force Disable";

    std::string text;
    auto stage = Calibration::CurrentStage();

    if (stage == Calibration::Stage::Cancelled)
        return "Stopped, Recalibrate starts it again";

    if (stage == Calibration::Stage::Monitoring || Calibration::PresentFallback())
    {
        if (FrameMarkers::IsPacing() && InputCommon::vk_output_stopped_by_fg())
            return "Not pacing, the low latency output doesn't work with this FG";

        if (FrameMarkers::IsPacing())
            return stage == Calibration::Stage::Monitoring ? "Active" : "Active after Present";

        text = "Ready";
    }
    else if (stage == Calibration::Stage::Testing)
    {
        text =
            std::format("Testing input {} of {}", Calibration::CurrentCandidate() + 1, Calibration::CandidateCount());
    }
    else if (stage == Calibration::Stage::Revalidating)
    {
        text = "Checking the game's input";
    }
    else if (stage == Calibration::Stage::NoCandidate && _fgActive && !Calibration::HasConfirmed())
    {
        text = "Can't find the game's input with FG on, turn FG off for a moment";
    }
    else
    {
        text = "Looking for the game's input";
    }

    return _menuOpen ? text + ", paused while the menu is open" : text;
}
