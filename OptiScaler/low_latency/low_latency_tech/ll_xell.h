#pragma once

#include "low_latency_tech.h"

#include <atomic>
#include <mutex>
#include <shared_mutex>

#include <xell_d3d12.h>
#include "low_latency/input/input_xell.h"
#include <proxies/XeLL_Proxy.h>

class XeLL : public LowLatencyTech
{
    std::atomic_uint64_t simulation_start_last_id { 0 };
    std::atomic_uint64_t sleep_last_id { 0 };

    xell_context_handle_t xell_context {};
    ID3D12Device* dx12_device = nullptr;

    // The sleep mode last sent to this context, the first one always goes out
    std::mutex sleep_mode_mutex;
    uint32_t last_low_latency_mode = UINT32_MAX;
    uint32_t last_minimum_interval_us = UINT32_MAX;
    uint32_t last_low_latency_boost = UINT32_MAX;
    // Sent again to a re-created context
    xell_sleep_params_t last_sent_params {};
    bool has_sent_params = false;

    // Hard reset: the context is re-created on the sleep thread, like AntiLag 2's driver context, so frames queued
    // across an FG off -> on transition (in-game menu) don't stay in XeLL's latency model. Shared by every call on
    // xell_context, unique while it's re-created.
    mutable std::shared_mutex context_mutex;
    std::atomic_bool pending_context_reset { false };
    void recreate_context();

    // XeFG's own context next to a Reflex or AntiLag 2 output: it gets the game's markers and never sleeps
    bool markers_only = false;

    // Microsecond-precise frame pacer used when XeLL is NOT natively pacing OptiScaler's XeFG (e.g. DLSSG/MFG)
    std::atomic_uint32_t pacer_interval_us { 0 };
    std::atomic_uint64_t next_frame_timestamp { 0 };

    decltype(&xellDestroyContext) o_xellDestroyContext = nullptr;
    decltype(&xellSetSleepMode) o_xellSetSleepMode = nullptr;
    decltype(&xellGetSleepMode) o_xellGetSleepMode = nullptr;
    decltype(&xellSleep) o_xellSleep = nullptr;
    decltype(&xellAddMarkerData) o_xellAddMarkerData = nullptr;
    decltype(&xellGetVersion) o_xellGetVersion = nullptr;
    decltype(&xellSetLoggingCallback) o_xellSetLoggingCallback = nullptr;
    decltype(&xellGetFramesReports) o_xellGetFramesReports = nullptr;
    decltype(&xellD3D12CreateContext) o_xellD3D12CreateContext = nullptr;

    void pace_frame_limit();
    void xell_sleep(uint32_t frame_id);
    void add_marker(uint32_t frame_id, xell_latency_marker_type_t marker);

  public:
    XeLL() : LowLatencyTech()
    {
        if (XeLLProxy::InitXeLL())
        {
            // OptiScaler's XeLL exports, its own contexts reach the real XeLL
            o_xellDestroyContext = XeLLProxy::DestroyContext();
            o_xellSetSleepMode = XeLLProxy::SetSleepMode();
            o_xellGetSleepMode = XeLLProxy::GetSleepMode();
            o_xellSleep = XeLLProxy::Sleep();
            o_xellAddMarkerData = XeLLProxy::AddMarkerData();
            o_xellGetVersion = XeLLProxy::GetVersion();
            o_xellSetLoggingCallback = XeLLProxy::SetLoggingCallback();
            o_xellGetFramesReports = XeLLProxy::GetFramesReports();
            o_xellD3D12CreateContext = XeLLProxy::D3D12CreateContext();
        }
    }

    // From LowLatencyTech
    bool init(IUnknown* pDevice) override;
    void deinit() override;

    LowLatencyMode get_mode() override { return LowLatencyMode::XeLL; };
    void* get_tech_context() override;
    void set_fg_type(bool interpolated, uint64_t frame_id) override {}; // Not used by XeLL
    void reset_fg_state(bool hard_reset = true) override;
    bool is_reset_pending() const override { return pending_context_reset.load(std::memory_order_acquire); };
    void set_low_latency_override(ForceReflex low_latency_override) override
    {
        this->low_latency_override = low_latency_override;
    };
    void set_effective_fg_state(bool effective_fg_state) override { this->effective_fg_state = effective_fg_state; };

    bool is_enabled() override
    {
        return low_latency_override != ForceReflex::InGame ? low_latency_override == ForceReflex::ForceEnable
                                                           : low_latency_enabled;
    };

    void get_sleep_status(SleepParams* sleep_params) override;
    void set_sleep_mode(SleepMode* sleep_mode) override;
    void sleep(std::optional<uint32_t> frame_id) override;
    void set_marker(IUnknown* pDevice, const MarkerParams& marker_params) override;
    void set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params) override;

    xell_result_t xellGetFramesReports(xell_frame_report_t* outdata) const;

    void set_markers_only(bool value) { markers_only = value; }
};
