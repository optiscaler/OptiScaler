#include "pch.h"
#include "ll_xell.h"

#include <Util.h>
#include <magic_enum.hpp>
#include <proxies/XeLL_Proxy.h>
#include <nvapi/fakenvapi/log.h>
#include <wrl/client.h>

void XeLL::pace_frame_limit()
{
    const uint64_t interval_ns = 1000ULL * pacer_interval_us.load(std::memory_order_relaxed);
    if (interval_ns == 0)
    {
        next_frame_timestamp.store(0, std::memory_order_relaxed);
        return;
    }

    const uint64_t now = Util::GetTimestamp();
    const uint64_t target = next_frame_timestamp.load(std::memory_order_relaxed);

    // Behind schedule (or way ahead after a cap/FG/menu change), re-anchor from now instead of catching up
    if (target <= now || target - now > interval_ns)
    {
        next_frame_timestamp.store(now + interval_ns, std::memory_order_relaxed);
        return;
    }

    if (auto res = eepy(static_cast<int64_t>(target - now)); res)
        LOG_ERROR("Sleep command failed: {}", res);

    next_frame_timestamp.store(target + interval_ns, std::memory_order_relaxed);
}

void XeLL::recreate_context()
{
    std::scoped_lock paramsLock(sleep_mode_mutex);
    std::unique_lock contextLock(context_mutex);

    if (xell_context != nullptr)
        o_xellDestroyContext(xell_context);

    xell_context = nullptr;

    if (dx12_device == nullptr ||
        InputXeLL::D3D12CreateLocalContext(dx12_device, (InputXeLL::xell_input_handle_t*) &xell_context) !=
            XELL_RESULT_SUCCESS)
    {
        xell_context = nullptr;
        LOG_ERROR("XeLL context reset: couldn't re-create the context");
        return;
    }

    if (has_sent_params)
        o_xellSetSleepMode(xell_context, &last_sent_params);

    next_frame_timestamp.store(0, std::memory_order_relaxed);
    LOG_INFO("XeLL context reset");
}

void XeLL::xell_sleep(uint32_t frame_id)
{
    if (markers_only)
        return;

    // On the sleep thread, between frames
    if (pending_context_reset.exchange(false, std::memory_order_acq_rel))
        recreate_context();

    if (!forced_mode)
        pace_frame_limit();

    // Don't call XeLL when trying to disable XeLL with XeFG active, or when another output does the sleeping
    if (!forced_mode || is_enabled())
    {
        LOG_TRACE_LOWLATENCY("Sleeping with frame_id: {}", frame_id);
        std::shared_lock lock(context_mutex);
        if (xell_context != nullptr)
            o_xellSleep(xell_context, frame_id);
    }
}

void XeLL::add_marker(uint32_t frame_id, xell_latency_marker_type_t marker)
{
    if (markers_only || !forced_mode || is_enabled())
    {
        std::shared_lock lock(context_mutex);

        // Dropped while a hard reset is pending, the old context is about to go
        if (xell_context != nullptr && !pending_context_reset.load(std::memory_order_acquire))
            o_xellAddMarkerData(xell_context, frame_id, marker);
    }
}

bool XeLL::init(IUnknown* pDevice)
{
    if (!pDevice)
    {
        LOG_ERROR("Invalid pointer");
        return false;
    }

    if (!o_xellD3D12CreateContext)
    {
        return false;
    }

    // Match the ReShade layer used by Streamline and the frame-generation queues.
    Microsoft::WRL::ComPtr<IUnknown> originalDevice;
    if (reshadeModule == nullptr)
        originalDevice.Attach(Util::GetReShadeOriginal(pDevice));

    auto device = originalDevice != nullptr ? originalDevice.Get() : pDevice;
    HRESULT hr = device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dx12_device));
    if (hr != S_OK)
        return false;

    if (originalDevice != nullptr)
        LOG_DEBUG("Unwrapped ReShade device: {:X} -> {:X}", (size_t) pDevice, (size_t) dx12_device);

    // Created as OptiScaler's own, it goes straight to the real XeLL. Opti's XeFG gets it too.
    auto result = InputXeLL::D3D12CreateLocalContext(dx12_device, (InputXeLL::xell_input_handle_t*) &xell_context) ==
                  XELL_RESULT_SUCCESS;

    if (!result)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    return result;
}

void XeLL::deinit()
{
    pacer_interval_us.store(0, std::memory_order_relaxed);
    next_frame_timestamp.store(0, std::memory_order_relaxed);
    pending_context_reset.store(false, std::memory_order_release);
    {
        std::unique_lock lock(context_mutex);
        if (xell_context != nullptr)
            o_xellDestroyContext(xell_context);
        xell_context = nullptr;
    }

    // Held while the context lives
    if (dx12_device != nullptr)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    LOG_INFO("XeLL deinitialized");
}

void* XeLL::get_tech_context() { return xell_context; }

void XeLL::reset_fg_state(bool hard_reset)
{
    next_frame_timestamp.store(0, std::memory_order_relaxed);

    // Not the context OptiScaler's XeFG paces with, nor XeFG's own markers-only one
    if (hard_reset && !forced_mode && !markers_only)
        pending_context_reset.store(true, std::memory_order_release);

    std::scoped_lock lock(sleep_mode_mutex);
    last_low_latency_mode = UINT32_MAX;
    last_minimum_interval_us = UINT32_MAX;
    last_low_latency_boost = UINT32_MAX;
}

void XeLL::get_sleep_status(SleepParams* sleep_params)
{
    xell_sleep_params_t xell_sleep_params {};
    {
        std::shared_lock lock(context_mutex);
        if (xell_context != nullptr)
            o_xellGetSleepMode(xell_context, &xell_sleep_params);
    }

    sleep_params->low_latency_enabled = xell_sleep_params.bLowLatencyMode;
    sleep_params->fullscreen_vrr = true;
    sleep_params->control_panel_vsync_override = false;
}

void XeLL::set_sleep_mode(SleepMode* sleep_mode)
{
    xell_sleep_params_t xell_sleep_params {};

    low_latency_enabled = sleep_mode->low_latency_enabled;

    // Always report XeLL as enabled when XeFG is enabled
    if (forced_mode)
        xell_sleep_params.bLowLatencyMode = true;
    else
        xell_sleep_params.bLowLatencyMode = is_enabled();

    xell_sleep_params.bLowLatencyBoost = sleep_mode->low_latency_boost;

    uint32_t effective_interval_us = sleep_mode->minimum_interval_us;
    // With ForceXeLL we have FG enabled but not actually working
    // but their FPS limit thinks that the FG is working
    if (Config::Instance()->ForceXeLL.value_or_default())
        effective_interval_us /= 2;

    if (!forced_mode && !markers_only)
    {
        // Double cap (DriverLock), like AntiLag 2's driver lock: the limit in whole real FPS, which rounds the
        // interval up a bit (185 FPS at 4x: 46 instead of 46.25 real FPS). Capped exactly at what the GPU does,
        // frames queued across an FG off -> on transition (in-game menu) never drain and latency stays ~60 ms;
        // the slack drains them. XeLL's own limiter and the pacer both get it.
        uint32_t pacer_us = effective_interval_us;

        if (Config::Instance()->FramerateDriverLock.value_or_default() && effective_interval_us > 0)
        {
            // Rounded down so there is always slack (the 0.01 keeps an exact 185 at 185)
            const auto wholeFps = std::max(1.0, std::floor(1'000'000.0 / effective_interval_us + 0.01));
            pacer_us = static_cast<uint32_t>(std::round(1'000'000.0 / wholeFps));
            xell_sleep_params.minimumIntervalUs = pacer_us;
        }

        if (pacer_interval_us.exchange(pacer_us, std::memory_order_relaxed) != pacer_us)
        {
            next_frame_timestamp.store(0, std::memory_order_relaxed);

            if (pacer_us != effective_interval_us)
                LOG_INFO("XeLL driver lock: {} us ({} us limit in whole FPS)", pacer_us, effective_interval_us);
        }
    }
    else
    {
        pacer_interval_us.store(0, std::memory_order_relaxed);
        next_frame_timestamp.store(0, std::memory_order_relaxed);
        xell_sleep_params.minimumIntervalUs = effective_interval_us;
    }

    std::scoped_lock lock(sleep_mode_mutex);
    if (xell_sleep_params.bLowLatencyMode != last_low_latency_mode ||
        xell_sleep_params.minimumIntervalUs != last_minimum_interval_us ||
        xell_sleep_params.bLowLatencyBoost != last_low_latency_boost)
    {
        {
            std::shared_lock contextLock(context_mutex);
            if (xell_context != nullptr)
                o_xellSetSleepMode(xell_context, &xell_sleep_params);
        }

        last_sent_params = xell_sleep_params;
        has_sent_params = true;

        last_low_latency_mode = xell_sleep_params.bLowLatencyMode;
        last_minimum_interval_us = xell_sleep_params.minimumIntervalUs;
        last_low_latency_boost = xell_sleep_params.bLowLatencyBoost;
    }
}

void XeLL::set_marker(IUnknown* pDevice, const MarkerParams& marker_params)
{
    if (!pDevice)
    {
        LOG_ERROR("Invalid pointer");
        return;
    }

    // XeLL frame ids are uint64_t
    auto frame_id = (uint32_t) marker_params.frame_id;

    switch (marker_params.marker_type)
    {
    case MarkerType::SIMULATION_START:
    {
        simulation_start_last_id.store(marker_params.frame_id, std::memory_order_relaxed);

        // Call sleep just before simulation start if sleep isn't getting called
        if (sleep_last_id.load(std::memory_order_relaxed) + 10 < marker_params.frame_id)
            xell_sleep(frame_id);

        add_marker(frame_id, XELL_SIMULATION_START);
        break;
    }
    case MarkerType::SIMULATION_END:
        add_marker(frame_id, XELL_SIMULATION_END);
        break;
    case MarkerType::RENDERSUBMIT_START:
        add_marker(frame_id, XELL_RENDERSUBMIT_START);
        break;
    case MarkerType::RENDERSUBMIT_END:
        add_marker(frame_id, XELL_RENDERSUBMIT_END);
        break;
    case MarkerType::PRESENT_START:
        add_marker(frame_id, XELL_PRESENT_START);
        break;
    case MarkerType::PRESENT_END:
        add_marker(frame_id, XELL_PRESENT_END);
        break;
    // case MarkerType::INPUT_SAMPLE:
    //     add_marker(marker_params.frame_id, XELL_INPUT_SAMPLE);
    // break;
    default:
        break;
    }
}

void XeLL::set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params)
{
    // The command queue isn't needed, XeLL inputs without an app queue send these too

    // XeLL frame ids are uint64_t
    auto frame_id = (uint32_t) marker_params.frame_id;

    switch (marker_params.marker_type)
    {
    case MarkerType::OUT_OF_BAND_RENDERSUBMIT_START:
        add_marker(frame_id, (xell_latency_marker_type_t) 80860000);
        break;
    case MarkerType::OUT_OF_BAND_RENDERSUBMIT_END:
        add_marker(frame_id, (xell_latency_marker_type_t) 80860001);
        break;
    default:
        break;
    }
}

void XeLL::sleep(std::optional<uint32_t> frame_id)
{
    uint64_t target_id = 0;
    const uint64_t prev_sleep_id = sleep_last_id.load(std::memory_order_relaxed);
    if (frame_id.has_value())
    {
        target_id = frame_id.value();
    }
    else
    {
        // This can either be better than sleeping in XELL_SIMULATION_START
        // or be a total mess if +1 is not correct
        target_id = simulation_start_last_id.load(std::memory_order_relaxed) + 1;
        // Keep frame_id monotonic when Reflex/RTSS injects Sleep without SIMULATION_START advancing first
        if (prev_sleep_id != 0 && target_id <= prev_sleep_id)
            target_id = prev_sleep_id + 1;
    }

    sleep_last_id.store(target_id, std::memory_order_relaxed);
    xell_sleep((uint32_t) target_id);
}

xell_result_t XeLL::xellGetFramesReports(xell_frame_report_t* outdata) const
{
    if (!o_xellGetFramesReports)
        return XELL_RESULT_ERROR_UNKNOWN;

    std::shared_lock lock(context_mutex);
    if (xell_context == nullptr)
        return XELL_RESULT_ERROR_INVALID_CONTEXT;

    return o_xellGetFramesReports(xell_context, outdata);
}
