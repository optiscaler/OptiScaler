#include "pch.h"
#include "ll_latencyflex2.h"

#include <shaders/reproject/CameraLatch.h>

#include <thread>

void LatencyFlex2::notify_out_of_band(ID3D12CommandQueue* queue)
{
    // Remembered for LatencyFleX 2 that may only start later
    if (queue != nullptr)
        Lfx2Device::mark_out_of_band(queue);
}

bool LatencyFlex2::init(IUnknown* pDevice)
{
    // The Vulkan inputs give the VkDevice
    lfx2 = api == API::Vulkan ? Lfx2Device::create((VkDevice) pDevice) : Lfx2Device::create(pDevice);

    if (lfx2 == nullptr)
    {
        LOG_INFO("LatencyFleX 2 can't start: it needs D3D12, D3D11 with the GPU's clock or on DXVK, or timeline "
                 "semaphores and calibrated timestamps on the game's Vulkan device");
        return false;
    }

    Lfx2Device::set_active(lfx2);
    LOG_INFO("LatencyFleX 2 initialized");
    return true;
}

void LatencyFlex2::deinit()
{
    // Leave no low latency and FPS limit for the next output
    if (lfx2 != nullptr)
    {
        lfx2->set_sleep_mode(false, 0);
        Lfx2Device::set_active(nullptr);

        // Its hooks may still hold it, it goes before the game's device does
        while (lfx2.use_count() > 1)
            std::this_thread::yield();

        lfx2.reset();
    }

    LOG_INFO("LatencyFleX 2 deinitialized");
}

uint64_t LatencyFlex2::lfx2_frame_id(uint64_t game_frame_id)
{
    std::scoped_lock lock(frame_id_mutex);

    if (auto it = game_to_lfx2_id.find(game_frame_id); it != game_to_lfx2_id.end())
        return it->second;

    uint64_t id = next_lfx2_frame_id++;
    auto index = (id - 1) % frame_id_window;

    if (id - 1 >= frame_id_window)
        game_to_lfx2_id.erase(game_frame_ids[index]);

    game_to_lfx2_id[game_frame_id] = id;
    game_frame_ids[index] = game_frame_id;

    return id;
}

uint64_t LatencyFlex2::game_frame_id(uint64_t lfx2_frame_id)
{
    std::scoped_lock lock(frame_id_mutex);

    if (lfx2_frame_id == 0 || lfx2_frame_id >= next_lfx2_frame_id ||
        next_lfx2_frame_id - lfx2_frame_id >= frame_id_window)
    {
        return 0;
    }

    return game_frame_ids[(lfx2_frame_id - 1) % frame_id_window];
}

void LatencyFlex2::apply_sleep_mode()
{
    if (lfx2 == nullptr || !sleep_mode_known)
        return;

    bool enabled = is_enabled();
    auto result = lfx2->set_sleep_mode(enabled, sleep_mode.minimum_interval_us);
    applied_enabled = enabled;

    LOG_INFO("LatencyFleX 2 sleep mode, low latency: {}, interval: {} us, result: {:X}", enabled,
             sleep_mode.minimum_interval_us, (UINT) result);
}

void LatencyFlex2::get_sleep_status(SleepParams* sleep_params) { sleep_params->low_latency_enabled = is_enabled(); }

void LatencyFlex2::set_sleep_mode(SleepMode* sleep_mode)
{
    // Some games set the same sleep mode every frame
    if (sleep_mode_known && is_enabled() == applied_enabled && *sleep_mode == this->sleep_mode)
        return;

    // Force State keeps it on when the input turns it off, a frame the input left without its last markers would hold
    // up the later ones. Off and on again starts without it.
    if (lfx2 != nullptr && applied_enabled && low_latency_enabled && !sleep_mode->low_latency_enabled)
        lfx2->set_sleep_mode(false, 0);

    low_latency_enabled = sleep_mode->low_latency_enabled;
    this->sleep_mode = *sleep_mode;
    sleep_mode_known = true;
    apply_sleep_mode();
}

void LatencyFlex2::sleep(std::optional<uint32_t> frame_id)
{
    last_sleep_framecount = simulation_framecount.load();
    lfx2_sleep();
}

void LatencyFlex2::lfx2_sleep()
{
    if (lfx2 == nullptr)
        return;

    // Force State in the menu can change at any time
    if (sleep_mode_known && is_enabled() != applied_enabled)
        apply_sleep_mode();

    // A warp that follows the game camera needs the camera of this frame before the frame ahead of it is presented
    lfx2::Context::set_queue_lead(is_enabled() ? CameraLatch::getInstance().frameLeadNs() : 0);

    lfx2->sleep();
}

void LatencyFlex2::send_marker(uint64_t frame_id, MarkerType type)
{
    if (lfx2 == nullptr)
        return;

    // VkLatencyMarkerNV has no PC_LATENCY_PING, the out of band markers after it are one lower
    uint32_t marker;

    switch (type)
    {
    case MarkerType::SIMULATION_START:
    case MarkerType::SIMULATION_END:
    case MarkerType::RENDERSUBMIT_START:
    case MarkerType::RENDERSUBMIT_END:
    case MarkerType::PRESENT_START:
    case MarkerType::PRESENT_END:
    case MarkerType::INPUT_SAMPLE:
    case MarkerType::TRIGGER_FLASH:
        marker = (uint32_t) type;
        break;
    case MarkerType::OUT_OF_BAND_RENDERSUBMIT_START:
    case MarkerType::OUT_OF_BAND_RENDERSUBMIT_END:
    case MarkerType::OUT_OF_BAND_PRESENT_START:
    case MarkerType::OUT_OF_BAND_PRESENT_END:
        marker = (uint32_t) type - 1;
        break;
    default:
        return;
    }

    lfx2->set_marker(lfx2_frame_id(frame_id), marker);
}

void LatencyFlex2::set_marker(IUnknown* pDevice, const MarkerParams& marker_params)
{
    // The sleep prepares the frame this simulation start begins
    if (marker_params.marker_type == MarkerType::SIMULATION_START &&
        last_sleep_framecount + call_spot_switch_threshold < ++simulation_framecount)
    {
        lfx2_sleep();
    }

    send_marker(marker_params.frame_id, marker_params.marker_type);
}

void LatencyFlex2::set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params)
{
    // AntiLag 2's frame types come without a queue or frame id
    if (pCommandQueue == nullptr || marker_params.frame_id == 0)
        return;

    send_marker(marker_params.frame_id, marker_params.marker_type);
}

NvAPI_Status LatencyFlex2::get_latency(NV_LATENCY_RESULT_PARAMS* latency_params)
{
    if (lfx2 == nullptr || latency_params == nullptr)
        return NVAPI_INVALID_ARGUMENT;

    constexpr size_t count = lfx2::REPORT_FRAME_COUNT;
    static_assert(sizeof(latency_params->frameReport) / sizeof(latency_params->frameReport[0]) == count);

    auto& dsts = latency_params->frameReport;
    std::memset(dsts, 0, sizeof(dsts));

    lfx2::FrameReport reports[count];

    // All of them or none
    if (!lfx2->frame_reports(reports))
        return NVAPI_OK;

    for (size_t i = 0; i < count; i++)
    {
        auto& dst = dsts[i];
        const auto& src = reports[i];

        dst.frameID = game_frame_id(src.frame_id);

        if (dst.frameID == 0)
        {
            std::memset(dsts, 0, sizeof(dsts));
            break;
        }

        dst.inputSampleTime = src.input_sample_time;
        dst.simStartTime = src.sim_start_time;
        dst.simEndTime = src.sim_end_time;
        dst.renderSubmitStartTime = src.render_submit_start_time;
        dst.renderSubmitEndTime = src.render_submit_end_time;
        dst.presentStartTime = src.present_start_time;
        dst.presentEndTime = src.present_end_time;
        dst.driverStartTime = src.driver_start_time;
        dst.driverEndTime = src.driver_end_time;
        dst.osRenderQueueStartTime = src.os_render_queue_start_time;
        dst.osRenderQueueEndTime = src.os_render_queue_end_time;
        dst.gpuRenderStartTime = src.gpu_render_start_time;
        dst.gpuRenderEndTime = src.gpu_render_end_time;
        dst.gpuActiveRenderTimeUs = src.gpu_active_render_time_us;
        dst.gpuFrameTimeUs = src.gpu_frame_time_us;
    }

    return NVAPI_OK;
}
