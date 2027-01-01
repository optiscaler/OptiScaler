#pragma once

#include "low_latency_tech.h"
#include "lfx2_device.h"

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

// LatencyFleX 2 as an output, OptiScaler's port of it (Lfx2Device) for D3D12, D3D11 on DXVK and Vulkan. It takes the
// game's Reflex calls, so the game doesn't need an Nvidia GPU spoofed for it. LatencyFleX 2 times the frames on the GPU
// and reports them like the driver's Reflex does. It also counts the presents of each game frame, so the FPS limit is
// for the presented frames with any frame generation.
class LatencyFlex2 : public LowLatencyTech
{
    API api; // The device's, a VkDevice comes in as the IUnknown*
    std::shared_ptr<Lfx2Device> lfx2;
    SleepMode sleep_mode {};
    bool sleep_mode_known = false;
    bool applied_enabled = false;

    // Games that don't enable Reflex themselves (Force State on) send markers but no sleep calls, without one the
    // simulation start sleeps
    static constexpr uint64_t call_spot_switch_threshold = 20;
    std::atomic_uint64_t simulation_framecount = 0;
    std::atomic_uint64_t last_sleep_framecount = 0;

    // LatencyFleX 2's frame ids go up by one with each new game frame id. Games reuse or reset theirs, the reports map
    // them back.
    static constexpr size_t frame_id_window = 1000;
    std::mutex frame_id_mutex;
    uint64_t next_lfx2_frame_id = 1;
    std::unordered_map<uint64_t, uint64_t> game_to_lfx2_id;
    std::array<uint64_t, frame_id_window> game_frame_ids {};

    uint64_t lfx2_frame_id(uint64_t game_frame_id);
    uint64_t game_frame_id(uint64_t lfx2_frame_id);

    void apply_sleep_mode();
    void lfx2_sleep();
    void send_marker(uint64_t frame_id, MarkerType type);

  public:
    explicit LatencyFlex2(API api) : LowLatencyTech(), api(api) {}

    // A queue the game's frame generation set apart (NvAPI_D3D12_NotifyOutOfBandCommandQueue), its work is left out
    // of the frame's GPU time
    static void notify_out_of_band(ID3D12CommandQueue* queue);

    // From LowLatencyTech
    bool init(IUnknown* pDevice) override;
    void deinit() override;

    LowLatencyMode get_mode() override { return LowLatencyMode::LatencyFlex2; };
    void* get_tech_context() override { return lfx2.get(); };
    void set_fg_type(bool interpolated, uint64_t frame_id) override {}; // Async markers carry this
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

    // For the FPS limit: the presents of a game frame when they're known, 0 to count them
    void set_known_presents(uint32_t presents)
    {
        if (lfx2 != nullptr)
            lfx2->set_known_presents(presents);
    }

    // The 64 latest frame reports in NV_LATENCY_RESULT_PARAMS, oldest first with the game's frame ids. All zero until
    // there are 64 frames with markers, as with the driver.
    NvAPI_Status get_latency(NV_LATENCY_RESULT_PARAMS* latency_params);
};
