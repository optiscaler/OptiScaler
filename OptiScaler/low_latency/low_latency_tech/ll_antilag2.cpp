#include "pch.h"
#include "ll_antilag2.h"
#include <nvapi/fakenvapi/log.h>
#include <hooks/Amdxc64_Hooks.h>

namespace
{
// Track per-thread shared_lock nesting so nested set_fg_type()/PRESENT_START inside IDXGISwapChain::Present
// never re-acquire Windows SRWLOCK while another thread waits on unique_lock (prevents SRW deadlock).
thread_local uint32_t t_al2PresentLockDepth = 0;
} // namespace

void AntiLag2::on_present_begin()
{
    if (t_al2PresentLockDepth++ == 0)
        dx12_ctx_mutex.lock_shared();
}

void AntiLag2::on_present_end()
{
    if (t_al2PresentLockDepth > 0 && --t_al2PresentLockDepth == 0)
        dx12_ctx_mutex.unlock_shared();
}

void AntiLag2::pace_frame_limit()
{
    const uint64_t interval_ns = 1000ULL * minimum_interval_us.load(std::memory_order_relaxed);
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

inline HRESULT AntiLag2::al2_sleep()
{
    HRESULT result = {};

    if (pending_driver_reset.load(std::memory_order_acquire) && t_al2PresentLockDepth == 0)
    {
        std::unique_lock lock(dx12_ctx_mutex);
        if (pending_driver_reset.load(std::memory_order_acquire))
        {
            if (dx12_ctx.m_pAntiLagAPI && dx12_device != nullptr)
            {
                AMD::AntiLag2DX12::Update(&dx12_ctx, false, 0);
                AMD::AntiLag2DX12::DeInitialize(&dx12_ctx);
                dx12_ctx = {};

                Amdxc64Hooks::giveGameAl2Proxy = false;
                ScopedSkipVulkanHooks skipVulkanHooks {};
                HRESULT reinitHr = AMD::AntiLag2DX12::Initialize(&dx12_ctx, dx12_device);
                Amdxc64Hooks::giveGameAl2Proxy = true;

                if (reinitHr == S_OK)
                    LOG_INFO("FSR Anti-Lag 2.0 DX12 context reset");
                else
                    LOG_WARN("FSR Anti-Lag 2.0 DX12 context reset failed: 0x{:X}", (UINT) reinitHr);
            }

            next_frame_timestamp.store(0, std::memory_order_relaxed);
            // Clear only after Initialize() finishes so dlssg_present() holds phase at 0 until the new context is
            // ready.
            pending_driver_reset.store(false, std::memory_order_release);
        }
    }

    // Pace to exact microsecond interval BEFORE AntiLag2::Update so AL2 anchors CPU-frame-start right at wake-up
    pace_frame_limit();

    // Double cap (DriverLock): the driver's own limiter too, like RTSS's NVIDIA Reflex mode handing the limit to the
    // driver. It knows the GPU queue and drains frames left over from an FG off -> on transition, which the CPU
    // pacer alone (same rate as the GPU) never does. AntiLag 2 only takes whole FPS (v10 behavior: round).
    const int max_fps = driver_max_fps.load(std::memory_order_relaxed);

    {
        std::shared_lock lock(dx12_ctx_mutex, std::defer_lock);
        if (t_al2PresentLockDepth == 0)
            lock.lock();
        if (dx12_ctx.m_pAntiLagAPI)
            result = AMD::AntiLag2DX12::Update(&dx12_ctx, is_enabled(), max_fps);
        else if (dx11_ctx.m_pAntiLagAPI)
            result = AMD::AntiLag2DX11::Update(&dx11_ctx, is_enabled(), max_fps);
    }

    // log_event("al2_sleep", "{}", Util::GetTimestamp() - pre_sleep);

    LOG_TRACE_LOWLATENCY("FSR Anti-Lag 2.0 Call Spot: {}",
                         current_call_spot == CallSpot::SimulationStart ? "SimulationStart" : "SleepCall");

    return result;
}

// HACK: To make AL2 somewhat work with MFG
// Keep upstream alternating behavior (leaving extra generated frames at false) so AMD's AntiLag 2
// driver never receives consecutive Present(interpolated=true) calls, which breaks latency from frame 1.
void AntiLag2::set_fg_type(bool interpolated, uint64_t frame_id)
{
    if (pending_driver_reset.load(std::memory_order_acquire))
        return;

    std::shared_lock lock(dx12_ctx_mutex, std::defer_lock);
    if (t_al2PresentLockDepth == 0)
        lock.lock();
    if (!dx12_ctx.m_pAntiLagAPI)
        return;

    const bool afterGenerated = std::exchange(previous_interpolated, interpolated);

    if (afterGenerated || interpolated)
        AMD::AntiLag2DX12::SetFrameGenFrameType(&dx12_ctx, true);

    if (afterGenerated || !interpolated)
        AMD::AntiLag2DX12::SetFrameGenFrameType(&dx12_ctx, false);
}

void AntiLag2::reset_fg_state(bool hard_reset)
{
    previous_interpolated = false;
    previous_oob_frame_id = INVALID_ID;
    next_frame_timestamp.store(0, std::memory_order_relaxed);

    if (!hard_reset)
        return;

    std::shared_lock lock(dx12_ctx_mutex, std::defer_lock);
    if (t_al2PresentLockDepth == 0)
        lock.lock();
    if (dx12_ctx.m_pAntiLagAPI && dx12_device != nullptr)
        pending_driver_reset.store(true, std::memory_order_release);
}

bool AntiLag2::init(IUnknown* pDevice)
{
    if (!dx12_ctx.m_pAntiLagAPI && !dx11_ctx.m_pAntiLagAPI && pDevice)
    {
        // Specifically for Linux where the amdxc64.dll may not be loaded yet
        {
            std::scoped_lock lock(amdxc64_load_mutex);
            LoadLibraryA("amdxc64.dll");
            amdxc64_load_times++;
        }

        HRESULT hr = pDevice->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dx12_device));
        if (hr == S_OK)
        {
            Amdxc64Hooks::giveGameAl2Proxy = false;
            ScopedSkipVulkanHooks skipVulkanHooks {};
            HRESULT init_return = AMD::AntiLag2DX12::Initialize(&dx12_ctx, dx12_device);
            Amdxc64Hooks::giveGameAl2Proxy = true;
            if (init_return == S_OK)
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX12 initialized");
                return true;
            }
            else
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX12 initialization failed");
                dx12_device->Release();
                dx12_device = nullptr;
            }
        }
        else
        {
            // dxvk + windows, antilag2 dx11 calls vkCreateDevice late and kills the overlay
            ScopedSkipVulkanHooks skipVulkanHooks {};
            HRESULT init_return = AMD::AntiLag2DX11::Initialize(&dx11_ctx);
            if (init_return == S_OK)
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX11 initialized");
                return true;
            }
            else
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX11 initialization failed");
            }
        }
    }
    else
    {
        LOG_WARN("Initialization of FSR Anti-Lag 2.0 was attempted while the context is not null");
    }

    return false;
}

void AntiLag2::deinit()
{
    pending_driver_reset.store(false, std::memory_order_release);
    minimum_interval_us.store(0, std::memory_order_relaxed);
    driver_max_fps.store(0, std::memory_order_relaxed);
    next_frame_timestamp.store(0, std::memory_order_relaxed);

    {
        std::unique_lock lock(dx12_ctx_mutex);
        if (dx12_ctx.m_pAntiLagAPI)
        {
            // WAR for AL2 not deiniting properly when it's enabled
            AMD::AntiLag2DX12::Update(&dx12_ctx, false, 0);

            if (!AMD::AntiLag2DX12::DeInitialize(&dx12_ctx))
                LOG_INFO("FSR Anti-Lag 2.0 DX12 deinitialized");

            dx12_ctx = {};
        }

        // Held while the context lives
        if (dx12_device != nullptr)
        {
            dx12_device->Release();
            dx12_device = nullptr;
        }
    }

    if (dx11_ctx.m_pAntiLagAPI && !AMD::AntiLag2DX11::DeInitialize(&dx11_ctx))
        LOG_INFO("FSR Anti-Lag 2.0 DX11 deinitialized");

    // AntiLag 2 calls run in amdxc64, unloaded only after them
    {
        std::scoped_lock lock(amdxc64_load_mutex);

        const auto module = GetModuleHandleA("amdxc64.dll");
        for (uint64_t i = 0; i < amdxc64_load_times; i++)
            FreeLibrary(module);

        amdxc64_load_times = 0;
    }
}

void* AntiLag2::get_tech_context()
{
    if (dx12_ctx.m_pAntiLagAPI)
        return &dx12_ctx;
    else if (dx11_ctx.m_pAntiLagAPI)
        return &dx11_ctx;

    return nullptr;
}

void AntiLag2::get_sleep_status(SleepParams* sleep_params)
{
    sleep_params->low_latency_enabled = is_enabled();
    sleep_params->fullscreen_vrr = true;
    sleep_params->control_panel_vsync_override = false;
}

void AntiLag2::set_sleep_mode(SleepMode* sleep_mode)
{
    // UNUSED:
    // low_latency_boost
    // use_markers_to_optimize

    low_latency_enabled = sleep_mode->low_latency_enabled;
    if (minimum_interval_us.exchange(sleep_mode->minimum_interval_us, std::memory_order_relaxed) !=
        sleep_mode->minimum_interval_us)
    {
        next_frame_timestamp.store(0, std::memory_order_relaxed);
    }

    const bool driverLock = Config::Instance()->FramerateDriverLock.value_or_default();
    const int maxFps = driverLock && sleep_mode->minimum_interval_us > 0
                           ? static_cast<int>(std::round(1'000'000.0 / sleep_mode->minimum_interval_us))
                           : 0;

    if (driver_max_fps.exchange(maxFps, std::memory_order_relaxed) != maxFps)
        LOG_INFO("FSR Anti-Lag 2.0 driver FPS lock: {}", maxFps);
}

void AntiLag2::sleep(std::optional<uint32_t> frame_id)
{
    last_sleep_framecount = simulation_framecount;

    // Inputs that only sleep (OptiScaler's present markers) never send a simulation start to switch with
    if (simulation_framecount == 0)
        current_call_spot = CallSpot::SleepCall;

    if (current_call_spot == CallSpot::SleepCall)
        al2_sleep();
}

void AntiLag2::set_marker(IUnknown* pDevice, const MarkerParams& marker_params)
{
    switch (marker_params.marker_type)
    {
    case MarkerType::SIMULATION_START:
        simulation_framecount++;

        if (last_sleep_framecount + call_spot_switch_threshold < simulation_framecount)
            current_call_spot = CallSpot::SimulationStart;
        else
            current_call_spot = CallSpot::SleepCall;

        if (current_call_spot == CallSpot::SimulationStart)
            al2_sleep();
        break;

    case MarkerType::PRESENT_START:
        if (!pending_driver_reset.load(std::memory_order_acquire))
        {
            std::shared_lock lock(dx12_ctx_mutex, std::defer_lock);
            if (t_al2PresentLockDepth == 0)
                lock.lock();
            if (dx12_ctx.m_pAntiLagAPI)
                AMD::AntiLag2DX12::MarkEndOfFrameRendering(&dx12_ctx);
        }
        break;
    }
}

void AntiLag2::set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params)
{
    if (marker_params.marker_type == MarkerType::OUT_OF_BAND_PRESENT_START)
    {
        // A present with the previous one's frame id is a generated frame
        set_fg_type(marker_params.interpolated.value_or(previous_oob_frame_id == marker_params.frame_id),
                    marker_params.frame_id);
        previous_oob_frame_id = marker_params.frame_id;
    }
}
