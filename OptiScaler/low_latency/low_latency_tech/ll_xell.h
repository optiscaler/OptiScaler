#pragma once

#include "low_latency_tech.h"

#include <atomic>
#include <xell_d3d12.h>
#include "low_latency/input/input_xell.h"
#include <proxies/XeLL_Proxy.h>

#include <mutex>
#include <optional>
#include <thread>

class XeLL : public LowLatencyTech
{
    uint64_t simulation_start_last_id {};
    uint64_t sleep_last_id {};

    xell_context_handle_t xell_context {};
    ID3D12Device* dx12_device = nullptr;

    // The sleep mode last sent to this context, the first one always goes out
    uint32_t last_low_latency_mode = UINT32_MAX;
    uint32_t last_minimum_interval_us = UINT32_MAX;
    uint32_t last_low_latency_boost = UINT32_MAX;

    // XeFG's own context next to a Reflex or AntiLag 2 output: it gets the game's markers and never sleeps
    bool markers_only = false;

    // Some games (e.g. Final Fantasy XVI) send RENDERSUBMIT_START(N) and then call Sleep(N+1) on the same thread before
    // submitting frame N's draw calls. With XeFG on cross-vendor GPUs, XeLL submits its frame-start GPU timestamp query
    // on XELL_RENDERSUBMIT_START, so sleeping after RENDERSUBMIT_START inflates the measured GPU frame time by the
    // sleep duration and causes a runaway positive-feedback oscillation.
    static constexpr uint32_t defer_switch_threshold = 3;
    std::mutex rendersubmit_defer_mutex;
    std::optional<uint32_t> active_rendersubmit_frame_id;
    std::thread::id active_rendersubmit_thread {};
    std::optional<uint32_t> deferred_rendersubmit_frame_id;
    uint32_t sleep_inside_rendersubmit_streak = 0;
    uint32_t flush_without_sleep_streak = 0;
    bool defer_rendersubmit_until_sleep = false;

    // libxell takes 0 to 3 generated frames
    static constexpr uint32_t max_fg_frames = 3;

    // What report_frame_generation last told XeLL. The present and the game's marker threads both get there. XeLL keeps
    // using the queue, it stays referenced until XeLL lets go.
    std::mutex fg_report_mutex;
    ID3D12CommandQueue* app_queue = nullptr;
    bool app_queue_sent = false;          // XeLL still uses app_queue, as far as known
    std::atomic_bool fg_reported = false; // XeLL took it and counts the generated frames
    std::atomic_bool fg_refused = false;  // It didn't, until the next queue
    uint32_t fg_reported_frames = 0;
    uint32_t fg_count_failures = 0;
    bool queue_refused_logged = false;

    // How much it slept for the reported frame generation, for the log
    double reported_sleep_ms = 0.0;
    uint32_t reported_sleeps = 0;
    uint32_t reported_slept = 0;
    uint32_t reported_sleep_logs = 0;

    decltype(&xellDestroyContext) o_xellDestroyContext = nullptr;
    decltype(&xellSetSleepMode) o_xellSetSleepMode = nullptr;
    decltype(&xellGetSleepMode) o_xellGetSleepMode = nullptr;
    decltype(&xellSleep) o_xellSleep = nullptr;
    decltype(&xellAddMarkerData) o_xellAddMarkerData = nullptr;
    decltype(&xellGetVersion) o_xellGetVersion = nullptr;
    decltype(&xellSetLoggingCallback) o_xellSetLoggingCallback = nullptr;
    decltype(&xellGetFramesReports) o_xellGetFramesReports = nullptr;
    decltype(&xellD3D12CreateContext) o_xellD3D12CreateContext = nullptr;

    void xell_sleep(uint32_t frame_id);
    void add_marker(uint32_t frame_id, xell_latency_marker_type_t marker);
    void note_sleep_in_rendersubmit();
    void flush_deferred_rendersubmit_same_thread();
    void finish_rendersubmit(uint32_t frame_id);

    // With fg_report_mutex held
    void tell_frame_generation(ID3D12CommandQueue* gameQueue, bool enabled, uint32_t generatedFrames);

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

    // XeLL on every GPU but Intel's only sleeps for XeFG: it times the GPU on XeFG's queue, its algorithm needs the
    // present mode and that frame generation runs. Frame generation other than XeFG tells it the same here, before the
    // game's present.
    void report_frame_generation(ID3D12CommandQueue* gameQueue, bool enabled, uint32_t generatedFrames);

    // Whether XeLL took the frame generation, its FPS limit then counts the generated frames itself
    bool follows_frame_generation() const { return fg_reported; }

    // Whether it can take that many generated frames, it's told frame generation is off with more
    bool can_follow_frame_generation(uint32_t generatedFrames) const
    {
        return !fg_refused && generatedFrames <= max_fg_frames;
    }

    // DLSSG is gone: nothing says so when the game's own stops or the FG output changes, XeLL would keep counting its
    // generated frames in the FPS limit
    void stop_frame_generation();

    // A XeFG tells this context about its own frames now, only forget what was sent
    void forget_frame_generation();

    // Around the game's present, as XeFG's proxy swapchain: the frame's generated frame count and the markers XeFG
    // sends around its work. The last one is what XeLL times the end of the frame's GPU work with.
    void report_present(uint64_t frame_id, uint32_t generatedFrames, bool presented);
};
