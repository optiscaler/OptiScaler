#include "pch.h"
#include "ll_xell.h"

#include <State.h>
#include <Util.h>
#include <magic_enum.hpp>
#include <proxies/XeLL_Proxy.h>
#include <nvapi/fakenvapi/log.h>
#include <wrl/client.h>

void XeLL::xell_sleep(uint32_t frame_id)
{
    // Don't call XeLL when trying to disable XeLL with XeFG active, or when another output does the sleeping
    if (!markers_only && (!forced_mode || is_enabled()))
    {
        LOG_TRACE_LOWLATENCY("Sleeping with frame_id: {}", frame_id);
        o_xellSleep(xell_context, frame_id);
    }
}

void XeLL::add_marker(uint32_t frame_id, xell_latency_marker_type_t marker)
{
    if (markers_only || !forced_mode || is_enabled())
        o_xellAddMarkerData(xell_context, frame_id, marker);
}

void XeLL::note_sleep_in_rendersubmit()
{
    if (markers_only || !(State::Instance().gameQuirks & GameQuirk::XeLLSleepInRenderSubmit))
        return;

    bool enabled_defer = false;

    {
        std::scoped_lock lock(rendersubmit_defer_mutex);

        if (active_rendersubmit_frame_id.has_value() && active_rendersubmit_thread == std::this_thread::get_id())
        {
            active_rendersubmit_frame_id.reset();
            flush_without_sleep_streak = 0;

            if (!defer_rendersubmit_until_sleep && ++sleep_inside_rendersubmit_streak >= defer_switch_threshold)
            {
                defer_rendersubmit_until_sleep = true;
                enabled_defer = true;
            }
        }
    }

    if (enabled_defer)
    {
        LOG_INFO("XeLL: sleep called on the render submit thread between RENDERSUBMIT_START and RENDERSUBMIT_END, "
                 "deferring XELL_RENDERSUBMIT_START until after sleep");
    }
}

void XeLL::flush_deferred_rendersubmit_same_thread()
{
    std::optional<uint32_t> pending;

    {
        std::scoped_lock lock(rendersubmit_defer_mutex);

        if (deferred_rendersubmit_frame_id.has_value() && active_rendersubmit_thread == std::this_thread::get_id())
        {
            pending = deferred_rendersubmit_frame_id;
            deferred_rendersubmit_frame_id.reset();
            active_rendersubmit_frame_id.reset();
            flush_without_sleep_streak = 0;
        }
    }

    if (pending.has_value())
        add_marker(*pending, XELL_RENDERSUBMIT_START);
}

void XeLL::finish_rendersubmit(uint32_t frame_id)
{
    std::optional<uint32_t> pending;
    bool disabled_defer = false;

    {
        std::scoped_lock lock(rendersubmit_defer_mutex);

        if (active_rendersubmit_frame_id.has_value() &&
            static_cast<int32_t>(frame_id - *active_rendersubmit_frame_id) >= 0)
        {
            if (!defer_rendersubmit_until_sleep)
                sleep_inside_rendersubmit_streak = 0;

            active_rendersubmit_frame_id.reset();
        }

        if (deferred_rendersubmit_frame_id.has_value() &&
            static_cast<int32_t>(frame_id - *deferred_rendersubmit_frame_id) >= 0)
        {
            pending = deferred_rendersubmit_frame_id;
            deferred_rendersubmit_frame_id.reset();

            if (defer_rendersubmit_until_sleep && ++flush_without_sleep_streak >= defer_switch_threshold)
            {
                defer_rendersubmit_until_sleep = false;
                flush_without_sleep_streak = 0;
                sleep_inside_rendersubmit_streak = 0;
                disabled_defer = true;
            }
        }
    }

    if (pending.has_value())
        add_marker(*pending, XELL_RENDERSUBMIT_START);

    if (disabled_defer)
        LOG_INFO("XeLL: sleep no longer called inside render submit, restoring immediate XELL_RENDERSUBMIT_START");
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
    o_xellDestroyContext(xell_context);

    // Held while the context lives
    if (dx12_device != nullptr)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    LOG_INFO("XeLL deinitialized");
}

void* XeLL::get_tech_context() { return xell_context; }

void XeLL::get_sleep_status(SleepParams* sleep_params)
{
    xell_sleep_params_t xell_sleep_params {};
    auto result = o_xellGetSleepMode(xell_context, &xell_sleep_params) == XELL_RESULT_SUCCESS;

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

    xell_sleep_params.minimumIntervalUs = sleep_mode->minimum_interval_us;
    xell_sleep_params.bLowLatencyBoost = sleep_mode->low_latency_boost;

    if (xell_sleep_params.bLowLatencyMode != last_low_latency_mode ||
        xell_sleep_params.minimumIntervalUs != last_minimum_interval_us ||
        xell_sleep_params.bLowLatencyBoost != last_low_latency_boost)
    {
        auto result = o_xellSetSleepMode(xell_context, &xell_sleep_params) == XELL_RESULT_SUCCESS;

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
        simulation_start_last_id = marker_params.frame_id;

        // Call sleep just before simulation start if sleep isn't getting called
        if (sleep_last_id + 10 < simulation_start_last_id)
        {
            note_sleep_in_rendersubmit();
            xell_sleep(frame_id);
        }

        // If sleep was skipped on this frame (or ran via the fallback above), flush any deferred RENDERSUBMIT_START
        // right after the sleep point
        flush_deferred_rendersubmit_same_thread();

        add_marker(frame_id, XELL_SIMULATION_START);
        break;
    case MarkerType::SIMULATION_END:
        add_marker(frame_id, XELL_SIMULATION_END);
        break;
    case MarkerType::RENDERSUBMIT_START:
    {
        std::optional<uint32_t> stale_deferred;
        bool should_defer = false;

        {
            std::scoped_lock lock(rendersubmit_defer_mutex);
            stale_deferred = deferred_rendersubmit_frame_id;
            deferred_rendersubmit_frame_id.reset();

            active_rendersubmit_frame_id = frame_id;
            active_rendersubmit_thread = std::this_thread::get_id();

            if (!markers_only && defer_rendersubmit_until_sleep)
            {
                deferred_rendersubmit_frame_id = frame_id;
                should_defer = true;
            }
        }

        if (stale_deferred.has_value())
            add_marker(*stale_deferred, XELL_RENDERSUBMIT_START);

        if (!should_defer)
            add_marker(frame_id, XELL_RENDERSUBMIT_START);

        break;
    }
    case MarkerType::RENDERSUBMIT_END:
        finish_rendersubmit(frame_id);
        add_marker(frame_id, XELL_RENDERSUBMIT_END);
        break;
    case MarkerType::PRESENT_START:
        finish_rendersubmit(frame_id);
        add_marker(frame_id, XELL_PRESENT_START);
        break;
    case MarkerType::PRESENT_END:
        finish_rendersubmit(frame_id);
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
    note_sleep_in_rendersubmit();

    if (frame_id.has_value())
    {
        sleep_last_id = frame_id.value();
    }
    else
    {
        // This can either be better than sleeping in XELL_SIMULATION_START
        // or be a total mess if +1 is not correct
        sleep_last_id = simulation_start_last_id + 1;
    }

    xell_sleep((uint32_t) sleep_last_id);

    // Emit the deferred RENDERSUBMIT_START right after sleep so XeLL's GPU timestamp query and CPU submission timings
    // don't include the sleep duration
    flush_deferred_rendersubmit_same_thread();
}

xell_result_t XeLL::xellGetFramesReports(xell_frame_report_t* outdata) const
{
    if (!o_xellGetFramesReports)
        return XELL_RESULT_ERROR_UNKNOWN;

    return o_xellGetFramesReports(xell_context, outdata);
}
