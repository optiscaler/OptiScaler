#include "pch.h"
#include "XeFG_DynamicMFG.h"

#include <Config.h>
#include <State.h>
#include <low_latency/input/input_common.h>

XeFG_DynamicMFG::Settings XeFG_DynamicMFG::XeFGSettings()
{
    auto config = Config::Instance();

    Settings settings;
    settings.enabled = config->FGXeFGDynamicMFG.value_or_default();
    settings.targetFps = config->FGXeFGFramerateTargetDMFG.value_or_default();
    settings.rounding = config->FGXeFGRoundingDMFG.value_or_default();
    settings.supports1X = true;
    settings.allow1X = config->FGXeFGDynamicAllow1X.value_or_default();
    settings.targetAsCap = config->FGXeFGTargetAsCapDMFG.value_or_default();
    return settings;
}

XeFG_DynamicMFG::Settings XeFG_DynamicMFG::DLSSGSettings()
{
    auto config = Config::Instance();

    // Streamline's own Dynamic mode (Force Dynamic MFG) picks the count itself
    Settings settings;
    settings.enabled = config->FGDLSSGDynamicMFG.value_or_default() && !config->FGDLSSGForceDMFG.value_or_default();
    // The target is shared with Force Dynamic MFG, whose slider goes down to 0: under the Dynamic MFG slider's
    // lowest target (its Auto step ends at 9.5) it is Auto
    const float target = config->FGDLSSGFramerateTargetDMFG.value_or_default();
    settings.targetFps = target >= 9.5f ? target : 0.0f;
    settings.rounding = config->FGDLSSGRoundingDMFG.value_or_default();
    settings.targetAsCap = config->FGDLSSGTargetAsCapDMFG.value_or_default();
    // This output always runs a low latency sleep: a GPU bound game's waits (that sleep, the present into
    // Streamline's swapchain) are the GPU's time, not spare time
    settings.waitsAreHeadroom = false;
    return settings;
}

XeFG_DynamicMFG::Result XeFG_DynamicMFG::Update(const Settings& settings, int targetCount, int framesToInterpolate,
                                                bool generationOff, double presentWaitMs, HWND window)
{
    auto config = Config::Instance();
    auto& state = State::Instance();

    // Without 1X the lowest count is 1, at 1 there is nothing to choose
    const int lowestCount = settings.supports1X ? 0 : 1;

    Result result;
    result.dynamic = settings.enabled && !config->FGFollowsGame() && targetCount > lowestCount;
    result.ownChange = result.dynamic && _active;
    result.count = targetCount;

    if (result.dynamic)
    {
        const auto now = Util::MillisecondsNow();
        const auto target = TargetFps(now, window, settings.targetFps);
        const int count1 = framesToInterpolate >= 1 ? std::min(framesToInterpolate, targetCount) : targetCount;
        const int current = generationOff ? 0 : count1;
        const auto refresh = DisplayRefreshFps(now, window);

        // What the game waited in OptiScaler: the low latency / FPS limiter sleep and the output's present path
        const double sleepMs = InputCommon::take_sleep_ms();

        // In the background the game is throttled: keep the count, start over once it is back in front
        const int focus = Focused(window);

        if (focus == 0 || (focus < 0 && _unfocused))
        {
            if (!_unfocused)
                LOG_INFO("Dynamic MFG: the game's window lost focus, keeping {}X", current + 1);

            _unfocused = true;
            _active = true;
            result.generationOff = generationOff;
            result.count = count1;
            return result;
        }

        if (_unfocused)
        {
            LOG_INFO("Dynamic MFG: the game's window is back in front, starting over at {}X", current + 1);
            _unfocused = false;
            _count.Reset();
            _cap.Restart();
            _capActive = false;
        }
        const double waitMs = sleepMs + presentWaitMs;
        const int rounding = std::clamp(settings.rounding, 0, 2);
        const int minCount = settings.supports1X && (settings.allow1X || targetCount == 1) ? 0 : 1;

        // Use target as cap: every OptiScaler limiter holds the presented frame rate at the target
        // (FrameLimit::targetFps), the target is at most the FPS limit. Without 1X the cap needs 3X to choose from.
        const bool cap = settings.targetAsCap && target > 0.0f && targetCount > 1;
        state.xefgDynamicCapFps = cap ? target : 0.0f;

        int count = current;

        if (cap)
        {
            // The lowest count that holds the cap: any shortfall steps up, no rounding band and no 1X
            if (!_capActive)
                _cap.Reset();

            count = _cap.Update({ now, state.lastFGFrameTime, sleepMs, target, targetCount, count1 });

            if (count != current || now - _logMs >= 5000.0)
            {
                static constexpr const char* reasons[] = { "", "up", "down", "try down", "undo" };
                const auto reason = _cap.LastReason();
                const auto change = count != current ? std::format(" -> {}X", count + 1) : std::string();
                const auto why = reason != XeFG_DynamicCap::Reason::None ? std::format(" ({})", reasons[(int) reason])
                                                                         : std::string();

                // Changes at info level, the state every 5 s at debug level
                spdlog::log(count != current ? spdlog::level::info : spdlog::level::debug,
                            __FUNCTION__ " Dynamic MFG {}X{}{}: presented {:.1f} fps, target {:.1f} as cap, "
                                         "reachable {:.1f} fps, back-off {:.0f} s",
                            current + 1, change, why, _cap.PresentedFps(), target, _cap.ReachableFps(),
                            _cap.BackoffMs() / 1000.0);

                _logMs = now;
            }
        }
        else
        {
            // Coming back from the cap: start the averages over, keep what was learned
            if (_capActive)
                _count.Restart();

            count = _count.Update({ now, state.lastFGFrameTime, waitMs, target, refresh,
                                    config->FramerateLimit.value_or_default(), targetCount, current, rounding, minCount,
                                    settings.waitsAreHeadroom });
        }

        _capActive = cap;

        if (!cap && (count != current || now - _logMs >= 5000.0))
        {
            static constexpr const char* reasons[] = { "", "up", "down", "try down", "undo", "no gain, back" };
            static constexpr const char* roundings[] = { "at most", "around", "at least" };
            const auto reason = _count.LastReason();
            const auto change = count != current ? std::format(" -> {}X", count + 1) : std::string();
            const auto why =
                reason != XeFG_DynamicCount::Reason::None ? std::format(" ({})", reasons[(int) reason]) : std::string();

            // Changes at info level, the state every 5 s at debug level
            spdlog::log(count != current ? spdlog::level::info : spdlog::level::debug,
                        __FUNCTION__ " Dynamic MFG {}X{}{}: presented {:.1f} fps, target {:.1f} (set {:.1f}, "
                                     "rounding {}, {}, refresh {:.0f}), one step less {:.1f}, waits {:.0f}%, "
                                     "frame cost {:.2f} ms, back-off {:.0f} s",
                        current + 1, change, why, _count.PresentedFps(), _count.TargetFps(), target,
                        roundings[rounding], _count.Uncapped() ? "no cap" : "capped", refresh, _count.LowerFps(),
                        _count.WaitShare() * 100.0, _count.FrameCostMs(), _count.BackoffMs() / 1000.0);

            _logMs = now;
        }

        // 1X: frame generation off, the output keeps its count
        result.generationOff = count == 0;
        result.count = count >= 1 ? count : count1;
    }
    else if (_active)
    {
        _count.Reset();
        _cap.Reset();
        _capActive = false;
    }

    // The cap is set every frame Dynamic runs, also a new FG context mustn't inherit it
    if (!result.dynamic)
        state.xefgDynamicCapFps = 0.0f;

    _active = result.dynamic;
    return result;
}

void XeFG_DynamicMFG::Restart()
{
    _count.Restart();
    _cap.Restart();
}

int XeFG_DynamicMFG::Focused(HWND window)
{
    // Unknown window: nothing to tell, keep deciding
    if (window == nullptr || !IsWindow(window))
        return 1;

    if (IsIconic(GetAncestor(window, GA_ROOT)))
        return 0;

    const auto foreground = GetForegroundWindow();

    if (foreground == nullptr)
        return -1;

    if (GetAncestor(foreground, GA_ROOT) == GetAncestor(window, GA_ROOT))
        return 1;

    // Any window of the game's process counts, a game can present to one window while another has the focus
    DWORD pid = 0;
    GetWindowThreadProcessId(foreground, &pid);
    return pid == GetCurrentProcessId() ? 1 : 0;
}

float XeFG_DynamicMFG::DisplayRefreshFps(double nowMs, HWND window)
{
    // The window can move to another display, look again every 2 seconds
    if (window != nullptr && (_refreshRate <= 0 || nowMs - _refreshCheckedMs >= 2000.0))
    {
        _refreshCheckedMs = nowMs;
        _refreshRate = Util::GetActiveRefreshRate(window);
    }

    return (float) std::max(_refreshRate, 0);
}

float XeFG_DynamicMFG::TargetFps(double nowMs, HWND window, float setTargetFps)
{
    // OptiScaler's FPS limit counts the presented frames, a target above it can't be reached
    const auto limit = Config::Instance()->FramerateLimit.value_or_default();

    if (setTargetFps > 0.0f)
        return limit > 0.0f ? std::min(setTargetFps, limit) : setTargetFps;

    if (limit > 0.0f)
        return limit;

    // Just under the refresh rate (116 at 120 Hz), where a VRR display's frame cap sits
    const auto refresh = DisplayRefreshFps(nowMs, window);
    return refresh > 0.0f ? std::floor(refresh - refresh * refresh / 3600.0f) : 0.0f;
}
