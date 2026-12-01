#include "pch.h"

#include <misc/IdentifyGpu.h>

#include "input_common.h"
#include "input_xell.h"
#include <low_latency/low_latency_tech/ll_xell.h>
#include <low_latency/low_latency_tech/ll_antilag2.h>
#include <low_latency/low_latency_tech/ll_latencyflex.h>
#include <low_latency/low_latency_tech/ll_reflex.h>
#include <low_latency/low_latency_tech/ll_reflex_vk.h>
#include <low_latency/low_latency_tech/ll_antilag_vk.h>
#include <low_latency/low_latency_tech/ll_fps_limiter.h>
#include <hooks/Vulkan_Hooks.h>
#include <misc/FrameLimit.h>
#include <inputs/FG/XeFG_Inputs_Dx12.h>
#include <framegen/IFGFeature_Dx12.h>
#include <nvapi/fakenvapi.h>

#include <condition_variable>
#include <deque>

std::atomic<std::shared_ptr<LowLatencyTech>> InputCommon::currently_active_tech;
std::atomic<std::shared_ptr<LowLatencyTech>> InputCommon::xefg_xell;

static bool marker_supported(InputMarkerMode mode, MarkerType type)
{
    switch (mode)
    {
    case InputMarkerMode::NoMarkers:
        return false;
    case InputMarkerMode::SimStartOnly:
        return type == MarkerType::SIMULATION_START;
    case InputMarkerMode::SimStartAndPresentStart:
        return type == MarkerType::SIMULATION_START || type == MarkerType::PRESENT_START ||
               type == MarkerType::OUT_OF_BAND_PRESENT_START;
    case InputMarkerMode::SimOnly:
        return type == MarkerType::SIMULATION_START || type == MarkerType::SIMULATION_END;
    default:
        return true;
    }
}

namespace
{
std::atomic<int> own_dlssg_interp_count { 0 };
std::atomic<uint32_t> al2_mfg_multiplier { 0 };
std::mutex al2_mfg_gate_mutex;
std::condition_variable al2_mfg_gate_cv;
uint64_t sleep_count = 0;
uint64_t present_count_completed = 0;
uint64_t resume_after_present = 0;
uint64_t gate_generation = 0;
DWORD present_thread_id = 0;
std::chrono::steady_clock::time_point last_present_time {};
constexpr auto present_lifetime = std::chrono::milliseconds(250);

// Frame id and thread of the game's latest DLSSG OUT_OF_BAND_PRESENT_START marker, see dlssg_present()
std::atomic_uint64_t dlssg_oob_frame_id { 0 };
std::atomic<DWORD> dlssg_oob_present_tid { 0 };
std::atomic_bool g_seenStreamlineActive { false };

void reset_counts_locked()
{
    sleep_count = 0;
    present_count_completed = 0;
    resume_after_present = 0;
    present_thread_id = 0;
    last_present_time = {};
    ++gate_generation;
}

void reset_al2_mfg_gate()
{
    {
        std::scoped_lock lock(al2_mfg_gate_mutex);
        reset_counts_locked();
    }
    dlssg_oob_present_tid.store(0, std::memory_order_relaxed);
    dlssg_oob_frame_id.store(0, std::memory_order_release);
    al2_mfg_gate_cv.notify_all();
}

void set_al2_mfg_multiplier(uint32_t multiplier)
{
    if (al2_mfg_multiplier.load() == multiplier)
        return;

    {
        std::scoped_lock lock(al2_mfg_gate_mutex);
        if (al2_mfg_multiplier.load() == multiplier)
            return;

        reset_counts_locked();
        al2_mfg_multiplier.store(multiplier);
    }
    al2_mfg_gate_cv.notify_all();
}

void wait_for_previous_present()
{
    if (al2_mfg_multiplier.load() == 0)
        return;

    std::unique_lock lock(al2_mfg_gate_mutex);
    const uint32_t multiplier = al2_mfg_multiplier.load();
    if (multiplier == 0 || present_count_completed == 0)
        return;

    const auto now = std::chrono::steady_clock::now();
    const auto completedBatches = present_count_completed / multiplier;
    if (now - last_present_time >= present_lifetime || present_thread_id == GetCurrentThreadId() ||
        present_count_completed < resume_after_present)
    {
        sleep_count = completedBatches;
        return;
    }

    sleep_count = std::max(sleep_count, completedBatches) + 1;
    const uint64_t allowedLead = uint64_t { 2 } * multiplier;
    if (sleep_count * multiplier <= present_count_completed + allowedLead)
        return;

    const auto needed = sleep_count * multiplier - allowedLead;
    const auto generation = gate_generation;
    if (!al2_mfg_gate_cv.wait_for(lock, std::chrono::milliseconds(12),
                                  [&] { return gate_generation != generation || present_count_completed >= needed; }))
    {
        resume_after_present = needed;
        sleep_count = present_count_completed / multiplier;
    }
}
} // namespace

// private
bool InputCommon::deinit_current_tech()
{
    set_al2_mfg_multiplier(0);
    g_seenStreamlineActive.store(false, std::memory_order_relaxed);
    // currently_active_tech becomes nullptr
    // but we need to wait for all users of the old one to release
    auto old_tech = currently_active_tech.exchange(nullptr);

    if (old_tech)
    {
        LOG_TRACE("Deiniting current tech");
        while (old_tech.use_count() > 1)
            std::this_thread::yield();

        old_tech->deinit();

        std::memset(frame_reports, 0, sizeof(frame_reports));

        return true;
    }

    return false;
}

bool InputCommon::init_tech(IUnknown* pDevice, API api, LowLatencyMode desiredMode)
{
    if (!currently_active_tech.load() && delay_deinit == 0)
    {
        auto try_init = [&](auto low_latency_tech, const char* name) -> bool
        {
            if (low_latency_tech->init(pDevice))
            {
                LOG_INFO("LowLatency algo: {}", name);
                currently_active_tech.store(std::move(low_latency_tech));
                return true;
            }
            return false;
        };

        bool isInitialized = false;
        switch (desiredMode)
        {
        case LowLatencyMode::XeLL:
            isInitialized = try_init(std::make_shared<XeLL>(), "XeLL");
            break;
        case LowLatencyMode::AntiLag2:
            isInitialized = try_init(std::make_shared<AntiLag2>(), "AntiLag2");
            break;
        case LowLatencyMode::Reflex:
            if (api == API::Vulkan)
                isInitialized = try_init(std::make_shared<ReflexVk>(), "Reflex Vulkan");
            else
                isInitialized = try_init(std::make_shared<Reflex>(), "Reflex");
            break;
        case LowLatencyMode::AntiLagVk:
            isInitialized = try_init(std::make_shared<AntiLagVk>(), "AntiLag Vulkan");
            break;
        case LowLatencyMode::LatencyFlex:
            isInitialized = try_init(std::make_shared<LatencyFlex>(), "LatencyFlex");
            break;
        case LowLatencyMode::FpsLimiter:
            isInitialized = try_init(std::make_shared<FpsLimiter>(), "FPS Limiter");
            break;
        default:
            break;
        }

        if (!isInitialized && desiredMode != LowLatencyMode::LatencyFlex)
        {
            failed_output = desiredMode;
            failed_time = std::chrono::steady_clock::now();
            isInitialized = try_init(std::make_shared<LatencyFlex>(), "LatencyFlex (Fallback)");
            if (isInitialized)
            {
                Config::Instance()->LowLatencyOutput.set_volatile_value(LowLatencyMode::LatencyFlex);
            }
        }

        if (auto current_tech = currently_active_tech.load(); current_tech && isInitialized)
        {
            activeOutput = current_tech->get_mode();
            output_api = api;

            // XeFG needs XeLL in low latency mode, disabling it only stops sending the sleep and marker calls
            current_tech->set_forced_mode(xefg_paced());
            current_tech->set_low_latency_override(Config::Instance()->FN_ForceReflex.value_or_default());

            apply_sleep_mode(current_tech.get()); // Restore any potential sleep mode
            return true;
        }
    }

    return false;
}

LowLatencyMode InputCommon::default_output(API api)
{
    // TODO: add avaliableOutput, somehow ?
    auto vendorId = IdentifyGpu::getPrimaryGpu().vendorId;

    // Only the device's extensions, there's no XeLL for Vulkan
    if (api == API::Vulkan)
    {
        if (vendorId == VendorId::AMD && VulkanHooks::o_vkAntiLagUpdateAMD != nullptr)
            return LowLatencyMode::AntiLagVk;

        if (driver_reflex_available(api))
            return LowLatencyMode::Reflex;

        return LowLatencyMode::LatencyFlex;
    }

    // XeLL is D3D12 only
    if (vendorId == VendorId::Intel && api != API::DX11)
        return LowLatencyMode::XeLL;

    if (vendorId == VendorId::AMD)
        return LowLatencyMode::AntiLag2;

    if (driver_reflex_available(api))
        return LowLatencyMode::Reflex;

    return LowLatencyMode::LatencyFlex;
}

const char* InputCommon::output_unavailable(LowLatencyMode output, API api)
{
    if (output == LowLatencyMode::Reflex && !driver_reflex_available(api))
        return api == API::Vulkan ? "Needs an Nvidia GPU with VK_NV_low_latency2" : "Needs an Nvidia GPU";

    if (output == LowLatencyMode::AntiLagVk && VulkanHooks::o_vkAntiLagUpdateAMD == nullptr)
        return "Needs an AMD GPU with VK_AMD_anti_lag";

    if (output == LowLatencyMode::AntiLag2 && IdentifyGpu::getPrimaryGpu().vendorId != VendorId::AMD)
        return "Needs an AMD GPU";

    return nullptr;
}

bool InputCommon::driver_reflex_available(API api)
{
    if (IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia)
        return false;

    if (api == API::Vulkan)
        return VulkanHooks::o_vkSetLatencySleepModeNV != nullptr;

    return !fakenvapi::isUsingAsMainNvapi();
}

LowLatencyMode InputCommon::for_api(LowLatencyMode mode, API api)
{
    if (api == API::Vulkan && mode == LowLatencyMode::AntiLag2)
        return LowLatencyMode::AntiLagVk;

    if (api != API::Vulkan && mode == LowLatencyMode::AntiLagVk)
        return LowLatencyMode::AntiLag2;

    if (api != API::DX12 && mode == LowLatencyMode::XeLL)
        return default_output(api);

    return mode;
}

API InputCommon::device_api(const InputContext& inputContext, IUnknown* pDevice)
{
    if (inputContext.api != API::NotSelected)
        return inputContext.api;

    // Reflex and UE take either D3D device
    thread_local IUnknown* lastDevice = nullptr;
    thread_local API lastApi = API::NotSelected;

    if (pDevice == nullptr)
        return lastApi;

    if (pDevice != lastDevice)
    {
        ID3D11Device* device11 = nullptr;

        if (pDevice->QueryInterface(IID_PPV_ARGS(&device11)) == S_OK)
        {
            device11->Release();
            lastApi = API::DX11;
        }
        else
        {
            lastApi = API::DX12;
        }

        lastDevice = pDevice;
    }

    return lastApi;
}

API InputCommon::register_call(const InputContext& inputContext, IUnknown* pDevice)
{
    auto api = device_api(inputContext, pDevice);

    // Ignore context that Opti creates
    if (!inputContext.localContext)
    {
        if (api != API::NotSelected)
            input_api[static_cast<size_t>(inputContext.caller)] = api;

        avaliableInputs.set(inputContext.caller);
    }

    return api;
}

API InputCommon::uses_api()
{
    if (activeInput != LowLatencyInput::None)
    {
        if (auto api = input_api[static_cast<size_t>(activeInput)].load(); api != API::NotSelected)
            return api;
    }

    return State::Instance().swapchainApi;
}

std::optional<LowLatencyMode> InputCommon::forced_output()
{
    // The game's XeFG paces through its own XeLL (no output). OptiScaler's XeFG takes XeLL, Reflex or AntiLag 2
    // (xefg_output), its DLSSG and FSR-FG any output, the game's own FSR-FG and DLSSG default to their own
    // (default_input, default_output).
    if (InputXeLL::IsNative())
        return LowLatencyMode::XeLL;

    return std::nullopt;
}

// OptiScaler's XeFG paces with XeLL, the default. The GPU's Reflex or AntiLag 2 output can do the sleeping instead,
// XeFG then keeps an XeLL context of its own (acquire_xefg_xell).
LowLatencyMode InputCommon::xefg_output(LowLatencyMode configured)
{
    if ((configured == LowLatencyMode::Reflex || configured == LowLatencyMode::AntiLag2) &&
        output_unavailable(configured, API::DX12) == nullptr)
    {
        return configured;
    }

    return LowLatencyMode::XeLL;
}

bool InputCommon::xefg_paced()
{
    // OptiScaler's XeFG needs XeLL in low latency mode and knows its generated frames
    return activeOutput == LowLatencyMode::XeLL && State::Instance().activeFgOutput == FGOutput::XeFG;
}

LowLatencyInput InputCommon::default_input()
{
    // With the XeFG input the game's own low latency for its frame generation is XeLL, Reflex markers it also sends
    // belong to its other paths. A game that turns XeLL off uses another frame generation, The Witcher 3 its DLSSG
    // with Reflex.
    if (State::Instance().activeFgInput == FGInput::XeFG && avaliableInputs[LowLatencyInput::XeLL] &&
        get_sleep_copy(LowLatencyInput::XeLL).low_latency_enabled)
    {
        return LowLatencyInput::XeLL;
    }

    // The game's FSR-FG only reports its generated frames through AntiLag 2
    if (avaliableInputs[LowLatencyInput::AntiLag2] && reports_frame_generation(LowLatencyInput::AntiLag2))
        return LowLatencyInput::AntiLag2;

    if (avaliableInputs[LowLatencyInput::Reflex])
        return LowLatencyInput::Reflex;

    // A game can have XeLL without it being enabled in its settings, it does nothing until it is
    if (avaliableInputs[LowLatencyInput::XeLL] && get_sleep_copy(LowLatencyInput::XeLL).low_latency_enabled)
        return LowLatencyInput::XeLL;

    if (avaliableInputs[LowLatencyInput::AntiLag2])
        return LowLatencyInput::AntiLag2;

    if (avaliableInputs[LowLatencyInput::UeLowLatency])
        return LowLatencyInput::UeLowLatency;

    if (avaliableInputs[LowLatencyInput::XeLL])
        return LowLatencyInput::XeLL;

    // OptiScaler's own Streamline (DLSSG output) when the game has nothing
    if (avaliableInputs[LowLatencyInput::OptiScaler])
        return LowLatencyInput::OptiScaler;

    return LowLatencyInput::None;
}

const char* InputCommon::incompatibility(LowLatencyInput input, LowLatencyMode output)
{
    // Reflex and XeLL send everything, with frame ids. OptiScaler sends its sleep and present markers, with ids.
    if (input != LowLatencyInput::AntiLag2 && input != LowLatencyInput::UeLowLatency &&
        input != LowLatencyInput::OptiScaler)
    {
        return nullptr;
    }

    if (output == LowLatencyMode::XeLL && input != LowLatencyInput::OptiScaler)
    {
        return input == LowLatencyInput::AntiLag2
                   ? "XeLL needs frame ids and frame markers, AntiLag 2 has neither"
                   : "XeLL needs render submit and present markers, UE only sends simulation markers";
    }

    // The other modes end frames on render submit markers, Reflex ID also sleeps on simulation start markers
    if (output == LowLatencyMode::LatencyFlex &&
        (LFXMode) Config::Instance()->FN_LatencyFlexMode.value_or_default() != LFXMode::Conservative)
    {
        return "LatencyFlex only works in the Conservative mode with this input";
    }

    return nullptr;
}

std::optional<LowLatencyInput> InputCommon::forced_input()
{
    // The game's XeFG (also with the XeFG passthrough) runs on the game's XeLL
    if (XeFGInputs::Passthrough() || InputXeLL::IsNative())
        return LowLatencyInput::XeLL;

    return std::nullopt;
}

bool InputCommon::update_low_latency_tech(IUnknown* pDevice, API api, std::optional<LowLatencyMode> mode)
{
    // The game's XeFG runs on its own XeLL, nothing else may drive an output next to it (update() removes it)
    if (InputXeLL::IsNative())
    {
        activeInput = LowLatencyInput::XeLL;
        return true;
    }

    // An output asked for (OptiScaler's XeFG) starts without one
    if (avaliableInputs.count() == 0 && !mode.has_value())
    {
        LOG_TRACE("No avaliable inputs");

        // To reflect it in the menu in some way
        // Config::Instance()->LowLatencyInput.set_volatile_value(LowLatencyInput::Auto);

        return true;
    }

    LowLatencyMode desiredMode = LowLatencyMode::None;
    LowLatencyInput desiredInput = Config::Instance()->LowLatencyInput.value_or_default();

    if (!pDevice)
    {
        // Some outputs might call sleep with nullptr
        if (activeOutput != LowLatencyMode::None && !mode.has_value())
            return true; // Allow it if we already have an output and not trying to set manually
        else
            return false;
    }

    if (mode.has_value())
        desiredMode = mode.value();

    if (desiredMode != LowLatencyMode::None && desiredMode == activeOutput && api == output_api)
    {
        // No need to do anything
        return true;
    }

    // TODO: add option for totally disabling specific inputs on boot

    if (auto forced = forced_input())
        desiredInput = *forced;

    // None was the earlier name of the default
    if (desiredInput == LowLatencyInput::None)
        desiredInput = LowLatencyInput::Auto;

    // The selection stays, the input is used once the game starts using it
    if (!avaliableInputs[desiredInput] && desiredInput != LowLatencyInput::Auto)
    {
        static std::atomic<LowLatencyInput> unavailable = LowLatencyInput::_;

        if (unavailable.exchange(desiredInput) != desiredInput)
            LOG_WARN("Selected Low Latency Input is not avaliable yet: {}", magic_enum::enum_name(desiredInput));

        desiredInput = LowLatencyInput::Auto;
    }

    if (desiredInput == LowLatencyInput::Auto)
        desiredInput = default_input();

    // We can just change the activeInput because it only controls what calls get through
    if (activeInput != desiredInput)
    {
        activeInput = desiredInput;
        LOG_INFO("Low latency input: {}", magic_enum::enum_name(activeInput));

        // The previous input's frame reports would stay in the overlay, its frame ids don't continue
        std::memset(frame_reports, 0, sizeof(frame_reports));

        for (auto& id : last_marker_frame_ids)
            id = 0;

        reset_al2_mfg_gate();

        if (auto current_tech = currently_active_tech.load())
            apply_sleep_mode(current_tech.get()); // Restore any potential sleep mode
    }

    // The output runs on the active input's device, another API's device can't start it. OptiScaler's frame
    // generation asks for its output with its own device.
    if (auto inputApi = input_api[static_cast<size_t>(activeInput)].load();
        !mode.has_value() && inputApi != API::NotSelected && api != inputApi)
    {
        return true;
    }

    // The frame generation output decides the low latency output it works with: the game's XeFG its own XeLL,
    // OptiScaler's XeFG XeLL (also for Auto) or the GPU's Reflex or AntiLag 2
    auto forced = forced_output();

    if (!forced.has_value() && State::Instance().activeFgOutput == FGOutput::XeFG)
        forced = xefg_output(Config::Instance()->LowLatencyOutput.value_or_default());

    // The frame generation that decides the output runs it on its own device, OptiScaler's XeFG its XeLL on D3D12
    // also for D3D11 games through interop. Calls from an API without that output only drive it, the frame
    // generation starts it (set_low_latency_tech). Reflex and AntiLag 2 run on the game's device.
    if (forced.has_value() && !mode.has_value() && for_api(*forced, api) != *forced)
        return true;

    if (desiredMode == LowLatencyMode::None)
        desiredMode = Config::Instance()->LowLatencyOutput.value_or_default();

    // An output the GPU can't run is Auto
    if (desiredMode == LowLatencyMode::Auto || desiredMode == LowLatencyMode::None ||
        output_unavailable(desiredMode, api) != nullptr)
    {
        desiredMode = default_output(api);
    }

    if (forced.has_value())
        desiredMode = *forced;

    desiredMode = for_api(desiredMode, api);

    // XeFG paces with the XeLL output's own context, which stays the output until XeFG lets go of it
    if (xefg_uses_output_xell && activeOutput == LowLatencyMode::XeLL && desiredMode != LowLatencyMode::XeLL)
    {
        static std::atomic<LowLatencyMode> waiting = LowLatencyMode::None;

        if (waiting.exchange(desiredMode) != desiredMode)
            LOG_INFO("Low latency output {} waits for XeFG to restart, it paces with the XeLL output's context",
                     magic_enum::enum_name(desiredMode));

        return true;
    }

    // An output that couldn't start keeps its fallback instead of being retried every call
    if (desiredMode == failed_output && currently_active_tech.load() != nullptr &&
        std::chrono::steady_clock::now() - failed_time < std::chrono::seconds(10))
    {
        desiredMode = activeOutput;
    }

    if (activeOutput == desiredMode && api == output_api)
    {
        delay_deinit = 0;
        return true;
    }

    // Beyond this point activeOutput needs changing

    std::scoped_lock lock(create_tech_mutex);

    // Another thread can have switched the output while this one waited
    if (activeOutput == desiredMode && api == output_api && currently_active_tech.load() != nullptr)
    {
        delay_deinit = 0;
        return true;
    }

    if (init_tech(pDevice, api, desiredMode))
        return true;

    auto try_reinit = [&]() -> bool
    {
        if (!deinit_current_tech())
        {
            LOG_ERROR("Couldn't deinitialize low latency tech");
            return false;
        }

        return init_tech(pDevice, api, desiredMode);
    };

    // WAR: FSR FG might still be using AntiLag 2, give Opti time to set AL2 context to null
    if (delay_deinit > 0)
    {
        if (--delay_deinit == 0)
            return try_reinit();
    }
    else
    {
        bool al2 = false;
        {
            auto current_tech = currently_active_tech.load();
            if (current_tech && current_tech->get_mode() == LowLatencyMode::AntiLag2)
                al2 = true;
        }

        if (al2)
        {
            delay_deinit = 50;
        }
        else
        {
            return try_reinit();
        }
    }

    return true;
}

void InputCommon::add_marker_to_report(const MarkerParams& marker_params)
{
    auto current_timestamp = Util::GetTimestamp() / 1000;
    static auto last_sim_start = current_timestamp;
    static auto _2nd_last_sim_start = current_timestamp;
    auto current_report = &frame_reports[marker_params.frame_id % FRAME_REPORTS_BUFFER_SIZE];

    if (current_report->frameID != marker_params.frame_id)
    {
        *current_report = FrameReport {};
    }

    current_report->frameID = marker_params.frame_id;
    current_report->gpuFrameTimeUs = (uint32_t) (last_sim_start - _2nd_last_sim_start);
    current_report->gpuActiveRenderTimeUs = 100;
    current_report->driverStartTime = current_timestamp;
    current_report->driverEndTime = current_timestamp + 100;
    current_report->gpuRenderStartTime = current_timestamp;
    current_report->gpuRenderEndTime = current_timestamp + 100;
    current_report->osRenderQueueStartTime = current_timestamp;
    current_report->osRenderQueueEndTime = current_timestamp + 100;
    switch (marker_params.marker_type)
    {
    case MarkerType::SIMULATION_START:
        _2nd_last_sim_start = last_sim_start;
        last_sim_start = Util::GetTimestamp() / 1000;
        current_report->simStartTime = last_sim_start;
        break;
    case MarkerType::SIMULATION_END:
        current_report->simEndTime = Util::GetTimestamp() / 1000;
        break;
    case MarkerType::RENDERSUBMIT_START:
        current_report->renderSubmitStartTime = Util::GetTimestamp() / 1000;
        break;
    case MarkerType::RENDERSUBMIT_END:
        current_report->renderSubmitEndTime = Util::GetTimestamp() / 1000;
        break;
    case MarkerType::PRESENT_START:
        current_report->presentStartTime = Util::GetTimestamp() / 1000;
        break;
    case MarkerType::PRESENT_END:
        current_report->presentEndTime = Util::GetTimestamp() / 1000;
        break;
    case MarkerType::INPUT_SAMPLE:
        current_report->inputSampleTime = Util::GetTimestamp() / 1000;
        break;
    default:
        break;
    }
}

// public
InputResult InputCommon::set_low_latency_tech(IUnknown* pDevice, LowLatencyMode mode)
{
    if (!update_low_latency_tech(pDevice, API::DX12, mode))
        return InputResult::LowLatencyUpdateFail;

    return InputResult::Ok;
}

InputResult InputCommon::sleep(const InputContext& inputContext, IUnknown* pDevice, std::optional<uint32_t> frame_id)
{
    if (!update_low_latency_tech(pDevice, register_call(inputContext, pDevice)))
        return InputResult::LowLatencyUpdateFail;

    if (inputContext.caller != activeInput)
        return InputResult::UsingDifferentInput;

    presents_without_input = 0;

    if (auto current_tech = currently_active_tech.load())
    {
        const auto start = std::chrono::steady_clock::now();
        const auto mode = current_tech->get_mode();
        const bool useMfgGate = mode == LowLatencyMode::AntiLag2 || (mode == LowLatencyMode::XeLL && !xefg_paced());
        if (useMfgGate && current_tech->is_enabled())
            wait_for_previous_present();

        current_tech->sleep(frame_id);

        last_sleep_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    else
    {
        return InputResult::NoReadyOutput;
    }

    return InputResult::Ok;
}

InputResult InputCommon::set_marker(const InputContext& inputContext, IUnknown* pDevice,
                                    const MarkerParams& marker_params, bool toOutput)
{
    if (!update_low_latency_tech(pDevice, register_call(inputContext, pDevice)))
        return InputResult::LowLatencyUpdateFail;

    if (inputContext.caller != activeInput)
        return InputResult::UsingDifferentInput;

    if (!marker_supported(inputContext.markerMode, marker_params.marker_type))
        return InputResult::InputNotSupported;

    // Some games send a frame's marker twice (The Witcher 3 ends its render submit again after present), the first
    // one is the right one. Frame id 0 is what inputs without frame ids send.
    if (auto type = (size_t) marker_params.marker_type;
        type < last_marker_frame_ids.size() && marker_params.frame_id != 0)
    {
        if (last_marker_frame_ids[type].exchange(marker_params.frame_id) == marker_params.frame_id)
            return InputResult::Ok;
    }

    presents_without_input = 0;

    if (marker_params.marker_type == MarkerType::PRESENT_START)
        last_present_start_frame_id = marker_params.frame_id;

    // Without frame ids there's nothing to report, the overlay's timings need them
    if (!inputContext.noFrameId)
    {
        if (marker_params.marker_type == MarkerType::SIMULATION_START)
            State::Instance().reflexFrameId = marker_params.frame_id;

        add_marker_to_report(marker_params);
    }

    if (!toOutput)
        return InputResult::Ok;

    // XeFG's own XeLL context follows the game's frames while a Reflex or AntiLag 2 output sleeps
    if (marker_params.frame_id != 0)
    {
        if (auto own = xefg_xell.load())
            own->set_marker(pDevice, marker_params);
    }

    // Markers without a frame id only let AntiLag 2 and LatencyFlex follow the sleep calls, Reflex and XeLL use ids
    if (marker_params.frame_id == 0 && (activeOutput == LowLatencyMode::Reflex || activeOutput == LowLatencyMode::XeLL))
    {
        return InputResult::Ok;
    }

    if (auto current_tech = currently_active_tech.load())
        current_tech->set_marker(pDevice, marker_params);
    else
        return InputResult::NoReadyOutput;

    LOG_TRACE_LOWLATENCY("{}: {}", magic_enum::enum_name(marker_params.marker_type), marker_params.frame_id);

    return InputResult::Ok;
}

InputResult InputCommon::set_async_marker(const InputContext& inputContext, ID3D12CommandQueue* pCommandQueue,
                                          const MarkerParams& marker_params)
{
    auto fgOutput = State::Instance().activeFgOutput;

    // Async markers only come with frame generation, the game's own when it's the game's input
    if (!inputContext.localContext)
        mark_frame_generation(inputContext.caller);

    // The game's describe presents that don't happen. With the Reflex output OptiScaler's FSR-FG sends the async
    // markers of its own presents (fg_output_present), its XeFG does for every output (also xefg_marker, XeFG itself
    // for the XeLL output).
    if (fgOutput == FGOutput::XeFG || (activeOutput == LowLatencyMode::Reflex && fgOutput == FGOutput::FSRFG))
        return InputResult::UsingDifferentInput;

    // The presents give AntiLag 2 the frame types of the game's DLSSG (dlssg_present).
    // Capture the batch's frame_id and calling thread so dlssg_present() can resync phase immediately if
    // Streamline emits a short batch (e.g. 3 presents instead of 4 after closing an in-game menu).
    if (marker_params.marker_type == MarkerType::OUT_OF_BAND_PRESENT_START && !marker_params.interpolated.has_value() &&
        dlssg_types_presents())
    {
        if (marker_params.frame_id != 0)
        {
            dlssg_oob_present_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
            dlssg_oob_frame_id.store(marker_params.frame_id, std::memory_order_release);
        }
        return InputResult::Ok;
    }

    // Always allow Opti's local contexts through, like XeLL, AL2 or the async markers of its DLSSG output's
    // Streamline (with the Reflex output those go to the driver directly)
    if (inputContext.caller != activeInput && !inputContext.localContext)
        return InputResult::UsingDifferentInput;

    // Can't init using ID3D12CommandQueue, can only check if available. Opti's own contexts mark frames whether or not
    // the game runs a low latency tech, without an output their markers have nowhere to go.
    if (!currently_active_tech.load())
        return inputContext.localContext ? InputResult::Ok : InputResult::NoReadyOutput;

    if (!marker_supported(inputContext.markerMode, marker_params.marker_type))
        return InputResult::InputNotSupported;

    // TODO: could consider adding async markers to the report but would require some rewriting
    // add_marker_to_report(marker_params);

    if (auto current_tech = currently_active_tech.load())
        current_tech->set_async_marker(pCommandQueue, marker_params);
    else
        return InputResult::NoReadyOutput;

    LOG_TRACE_LOWLATENCY("{}: {}", magic_enum::enum_name(marker_params.marker_type), marker_params.frame_id);

    return InputResult::Ok;
}

InputResult InputCommon::set_sleep_mode(const InputContext& inputContext, IUnknown* pDevice, SleepMode* sleep_mode)
{
    // Ignore context that Opti creates. Its contexts (XeFG's XeLL) don't stand for the game's setting either, which
    // is kept even without an output yet: AntiLag 2 and XeLL only send it when it changes.
    if (!inputContext.localContext)
        get_sleep_copy(inputContext.caller) = *sleep_mode;

    if (!update_low_latency_tech(pDevice, register_call(inputContext, pDevice)))
        return InputResult::LowLatencyUpdateFail;

    if (inputContext.caller != activeInput)
        return InputResult::UsingDifferentInput;

    if (auto current_tech = currently_active_tech.load())
        apply_sleep_mode(current_tech.get());
    else
        return InputResult::NoReadyOutput;

    return InputResult::Ok;
}

InputResult InputCommon::get_sleep_status(const InputContext& inputContext, IUnknown* pDevice,
                                          SleepParams* sleep_params)
{
    if (!update_low_latency_tech(pDevice, register_call(inputContext, pDevice)))
        return InputResult::LowLatencyUpdateFail;

    // Get functions don't really need to worry about this check
    // if (inputContext.caller != activeInput)
    //     return InputResult::UsingDifferentInput;

    if (auto current_tech = currently_active_tech.load())
        current_tech->get_sleep_status(sleep_params);
    else
        return InputResult::NoReadyOutput;

    return InputResult::Ok;
}

InputResult InputCommon::get_latency(const InputContext& inputContext, IUnknown* pDev, void* latency_params)
{
    // if (inputContext.caller != activeInput)
    //     return InputResult::UsingDifferentInput;

    if (!update_low_latency_tech(pDev, register_call(inputContext, pDev)))
        return InputResult::LowLatencyUpdateFail;

    if (!latency_params)
        return InputResult::InvalidParameter;

    // OptiScaler's own Streamline uses Reflex too
    if (inputContext.caller == LowLatencyInput::Reflex || inputContext.caller == LowLatencyInput::OptiScaler)
    {
        if (activeOutput == LowLatencyMode::Reflex)
        {
            if (auto reflex_tech = std::dynamic_pointer_cast<Reflex>(currently_active_tech.load()))
            {
                if (reflex_tech->get_latency((NV_LATENCY_RESULT_PARAMS*) latency_params) == NVAPI_OK)
                    return InputResult::Ok;
            }
        }

        NV_LATENCY_RESULT_PARAMS* reports = (NV_LATENCY_RESULT_PARAMS*) latency_params;

        if (reports->version != NV_LATENCY_RESULT_PARAMS_VER1)
        {
            LOG_ERROR("Unsupported version {}", reports->version);
            return InputResult::InvalidParameter;
        }

        static_assert(sizeof(reports->frameReport) == NVAPI_BUFFER_SIZE * sizeof(FrameReport));

        if (!copy_frame_reports((FrameReport*) reports->frameReport))
            return InputResult::NotEnoughReports;

        return InputResult::Ok;
    }
    else if (inputContext.caller == LowLatencyInput::XeLL)
    {
        xell_frame_report_t* reports = (xell_frame_report_t*) latency_params;
        constexpr size_t reportCount = 64; // 64 reports, if the app allocated less then it's on them

        if (auto current_tech = currently_active_tech.load();
            current_tech != nullptr && current_tech->get_mode() == LowLatencyMode::XeLL)
        {
            auto xell_tech = std::static_pointer_cast<XeLL>(current_tech);

            if (xell_tech->xellGetFramesReports(reports) == XELL_RESULT_SUCCESS)
                return InputResult::Ok;
        }

        // Hopefully not too slow
        // XeLL doesn't seem to make any guarantees about ordering so no sort needed
        for (auto i = 0; i < reportCount; i++)
        {
            auto& reportOut = reports[i];
            auto& reportIn = frame_reports[i];

            reportOut.m_frame_id = reportIn.frameID & 0xFFFFFFFF;
            reportOut.m_sim_start_ts = reportIn.simStartTime;
            reportOut.m_sim_end_ts = reportIn.simEndTime;
            reportOut.m_render_submit_start_ts = reportIn.renderSubmitStartTime;
            reportOut.m_render_submit_end_ts = reportIn.renderSubmitEndTime;
            reportOut.m_present_start_ts = reportIn.presentStartTime;
            reportOut.m_present_end_ts = reportIn.presentEndTime;
        }

        return InputResult::Ok;
    }
    else
    {
        return InputResult::InputNotSupported;
    }
}

bool InputCommon::copy_frame_reports(FrameReport* reports)
{
    // Assume no frame reports collected yet, report all zeros
    if (frame_reports[FRAME_REPORTS_BUFFER_SIZE - 1].frameID == 0)
    {
        std::memset(reports, 0, NVAPI_BUFFER_SIZE * sizeof(FrameReport));
        // spdlog::warn("GetLatency: Not enough data to report");
        return false;
    }

    // Sort frame reports, find the oldest
    size_t minIdx = 0;
    uint64_t minID = frame_reports[0].frameID;
    for (size_t i = 1; i < FRAME_REPORTS_BUFFER_SIZE; i++)
    {
        if (frame_reports[i].frameID < minID)
        {
            minID = frame_reports[i].frameID;
            minIdx = i;
        }
    }

    // Copy starting from older before wrapping around
    size_t firstChunk = std::min<uint64_t>(NVAPI_BUFFER_SIZE, FRAME_REPORTS_BUFFER_SIZE - minIdx);
    std::memcpy(reports, frame_reports + minIdx, firstChunk * sizeof(FrameReport));

    // Copy the rest after wrapping around
    if (firstChunk < NVAPI_BUFFER_SIZE)
        std::memcpy(reports + firstChunk, frame_reports, (NVAPI_BUFFER_SIZE - firstChunk) * sizeof(FrameReport));

    return true;
}

InputResult InputCommon::get_frame_reports(const InputContext& inputContext, IUnknown* pDev, FrameReport* reports)
{
    if (!update_low_latency_tech(pDev, register_call(inputContext, pDev)))
        return InputResult::LowLatencyUpdateFail;

    if (reports == nullptr)
        return InputResult::InvalidParameter;

    return copy_frame_reports(reports) ? InputResult::Ok : InputResult::NotEnoughReports;
}

#define UPDATE_TIMING_ENTRY(name, type)                                                                                \
    if (frameReport.name##EndTime >= frameReport.name##StartTime)                                                      \
    {                                                                                                                  \
        double name##Pos = (double) (frameReport.name##StartTime - start) / rangeNs;                                   \
        double name##Length = (double) (frameReport.name##EndTime - frameReport.name##StartTime) / rangeNs;            \
        timingDataOut.type = TimingEntry { .position = name##Pos, .length = name##Length };                            \
    }                                                                                                                  \
    else                                                                                                               \
    {                                                                                                                  \
        timingDataOut.type.reset();                                                                                    \
    }

bool InputCommon::get_timing_data(TimingData& timingDataOut)
{
    InputContext tempContext {};

    if (activeOutput == LowLatencyMode::Reflex)
    {
        // TODO: allocate struct and get everything from reflex
        timingDataOut = {};
        return false;
    }

    // auto processFrameReport = [&](const auto& frameReport) -> bool
    //{
    //     uint64_t start = UINT64_MAX;
    //     uint64_t end = 0;

    //    // Please don't look, just thought it would be least work
    //    auto pTimes = (const uint64_t*) &frameReport.simStartTime;
    //    for (auto i = 0; i < 11; i++)
    //    {
    //        auto& time = pTimes[i];
    //        if (time == 0)
    //            continue;

    //        if (time < start)
    //            start = time;

    //        if (time > end)
    //            end = time;
    //    }

    //    if (end < start)
    //        return false;

    //    double rangeNs = static_cast<double>(end - start);

    //    timingData[TimingType::TimeRange] = TimingEntry { .position = 0, .length = rangeNs };
    //    UPDATE_TIMING_ENTRY(sim, Simulation)
    //    UPDATE_TIMING_ENTRY(renderSubmit, RenderSubmit)
    //    UPDATE_TIMING_ENTRY(present, Present)
    //    UPDATE_TIMING_ENTRY(driver, Driver)
    //    UPDATE_TIMING_ENTRY(osRenderQueue, OsRenderQueue)
    //    UPDATE_TIMING_ENTRY(gpuRender, GpuRender)

    //    if (frameReport.frameID != 0)
    //        State::Instance().reflexFrameId = frameReport.frameID;

    //    return true;
    //};

    // if (_lastSleepDev && o_NvAPI_D3D_GetLatency)
    //{
    //     // Not calling free on this but it's static so hopefully fine
    //     static NV_LATENCY_RESULT_PARAMS* results = new NV_LATENCY_RESULT_PARAMS();
    //     results->version = NV_LATENCY_RESULT_PARAMS_VER;

    //    if (auto result = hkNvAPI_D3D_GetLatency(_lastSleepDev, results); result != NVAPI_OK)
    //    {
    //        LOG_WARN("NvAPI_D3D_GetLatency failed: {}", magic_enum::enum_name(result));
    //        return false;
    //    }

    //    // 64th element has the latest data
    //    return processFrameReport(results->frameReport[63]);
    //}

    // if (_lastVkSleepDev && o_NvAPI_Vulkan_GetLatency)
    //{
    //     // Not calling free on this but it's static so hopefully fine
    //     static NV_VULKAN_LATENCY_RESULT_PARAMS* results = new NV_VULKAN_LATENCY_RESULT_PARAMS();
    //     results->version = NV_VULKAN_LATENCY_RESULT_PARAMS_VER;

    //    if (auto result = hkNvAPI_Vulkan_GetLatency(_lastVkSleepDev, results); result != NVAPI_OK)
    //    {
    //        LOG_WARN("NvAPI_Vulkan_GetLatency failed: {}", magic_enum::enum_name(result));
    //        return false;
    //    }

    //    // 64th element has the latest data
    //    return processFrameReport(results->frameReport[63]);
    //}

    {
        size_t maxIdx = 0;
        uint64_t maxID = frame_reports[0].frameID;
        for (size_t i = 1; i < FRAME_REPORTS_BUFFER_SIZE; i++)
        {
            if (frame_reports[i].frameID > maxID)
            {
                maxID = frame_reports[i].frameID;
                maxIdx = i;
            }
        }

        auto highestValidId = (NVAPI_BUFFER_SIZE + maxIdx) % FRAME_REPORTS_BUFFER_SIZE;
        auto& frameReport = frame_reports[highestValidId]; // grab last one

        uint64_t start = UINT64_MAX;
        uint64_t end = 0;

        // Please don't look, just thought it would be least work
        auto pTimes = (const uint64_t*) &frameReport.simStartTime;
        const auto timeCount = (const uint64_t*) &frameReport.gpuRenderEndTime - pTimes + 1;
        for (auto i = 0; i < timeCount; i++)
        {
            auto& time = pTimes[i];
            if (time == 0)
                continue;

            if (time < start)
                start = time;

            if (time > end)
                end = time;
        }

        // No reports (an input without frame ids, or one that just changed) or just one marker
        if (end <= start)
        {
            timingDataOut = {};
            return false;
        }

        double rangeNs = static_cast<double>(end - start);

        timingDataOut.timeRange = TimingEntry { .position = 0, .length = rangeNs };
        UPDATE_TIMING_ENTRY(sim, simulation)
        UPDATE_TIMING_ENTRY(renderSubmit, renderSubmit)
        UPDATE_TIMING_ENTRY(present, present)
        UPDATE_TIMING_ENTRY(driver, driver)
        UPDATE_TIMING_ENTRY(osRenderQueue, osRenderQueue)
        UPDATE_TIMING_ENTRY(gpuRender, gpuRender)

        return true;
    };

    return false;
}

// As DLSSG: async present markers on the game's queue around the game's present, with the frame multiplier for
// Reflex Sync in between. Every marker uses the game's frame id.
void InputCommon::fg_game_present(ID3D12CommandQueue* gameQueue, bool presented, uint32_t frameMultiplier)
{
    auto reflex_tech = std::dynamic_pointer_cast<Reflex>(currently_active_tech.load());

    if (reflex_tech == nullptr || gameQueue == nullptr)
        return;

    uint64_t frame_id = last_present_start_frame_id;
    reflex_tech->set_async_marker(gameQueue,
                                  { frame_id, presented ? MarkerType::PRESENT_END : MarkerType::PRESENT_START });

    if (!presented)
    {
        reflex_tech->set_reflex_sync(frameMultiplier);
        fg_frame_id = frame_id;
        fg_new_batch = true;
    }
}

bool InputCommon::output_reports_fg_multiplier()
{
    auto reflex_tech = std::dynamic_pointer_cast<Reflex>(currently_active_tech.load());
    return reflex_tech != nullptr && reflex_tech->has_reflex_sync();
}

// XeFG presents each batch on its own thread, paced over the game's frame, while the game already submits the next
// one. Each batch keeps the frame id XeFG marked it with and the number of frames XeFG sends for it.
namespace
{
struct XeFGBatch
{
    uint64_t frame_id = 0;
    uint32_t frames = 0; // The multiplier until XeFG reports its own count after the game's present
    uint32_t presented = 0;
};

std::mutex xefg_batch_mutex;
std::deque<XeFGBatch> xefg_batches; // Marked, not presented yet
XeFGBatch xefg_batch;               // Presenting
constexpr size_t xefg_max_batches = 8;
uint32_t xefg_types_logged = 0; // AntiLag 2 frame types logged since FG started
constexpr uint32_t xefg_types_log_limit = 16;

void reset_xefg_batches()
{
    std::scoped_lock lock(xefg_batch_mutex);
    xefg_batches.clear();
    xefg_batch = {};
    xefg_types_logged = 0;
}
} // namespace

// As DLSSG on its present thread: out of band render submit markers around each batch of generated and real
// frames, out of band present markers around each of their presents, all with the game's frame id
void InputCommon::fg_output_present(ID3D12CommandQueue* presentQueue, bool presented, uint32_t frameMultiplier)
{
    // Only the FG presenter thread calls this
    static uint64_t batchFrameId = 0;
    static uint32_t batchPresents = 0;
    static bool batchOpen = false;

    // XeFG marks its batches itself (xefg_marker), each of its presents carries the frame id of its batch. The out of
    // band presents also give AntiLag 2 the frame type, FSR-FG tells AntiLag 2 itself
    // (InputAntiLag2::injectAl2Context).
    if (State::Instance().activeFgOutput == FGOutput::XeFG)
    {
        if (presentQueue == nullptr)
            return;

        if (xefg_present_queue.load() != presentQueue)
        {
            presentQueue->AddRef();

            if (auto old = xefg_present_queue.exchange(presentQueue))
                old->Release();
        }

        auto tech = currently_active_tech.load();

        if (xefg_xell.load() == nullptr || tech == nullptr)
            return;

        uint64_t frame_id = 0;
        std::optional<bool> interpolated;
        uint32_t position = 0;
        uint32_t frames = 0;
        bool logType = false;

        {
            std::scoped_lock lock(xefg_batch_mutex);

            // The next batch once this one has all its frames, without a next one it's still this one's
            if (!presented && xefg_batch.presented >= xefg_batch.frames && !xefg_batches.empty())
            {
                xefg_batch = xefg_batches.front();
                xefg_batches.pop_front();
            }
            else if (presented && xefg_batch.frame_id != 0)
            {
                xefg_batch.presented++;
            }

            frame_id = xefg_batch.frame_id;

            // XeFG presents a batch's generated frames first and its real frame last
            if (!presented && frame_id != 0 && activeOutput == LowLatencyMode::AntiLag2)
            {
                position = xefg_batch.presented;
                frames = xefg_batch.frames;

                if (position < frames)
                    interpolated = position + 1 < frames;

                if (xefg_types_logged < xefg_types_log_limit)
                {
                    xefg_types_logged++;
                    logType = true;
                }
            }
        }

        if (frame_id != 0)
        {
            MarkerParams params { frame_id, presented ? MarkerType::OUT_OF_BAND_PRESENT_END
                                                      : MarkerType::OUT_OF_BAND_PRESENT_START };
            params.interpolated = interpolated;

            if (logType)
            {
                LOG_INFO("XeFG AntiLag 2 frame type: frame id {}, position {} of {} frames, interpolated {}", frame_id,
                         position, frames, interpolated.has_value() ? (*interpolated ? "true" : "false") : "inferred");
            }

            tech->set_async_marker(presentQueue, params);
        }

        return;
    }

    auto reflex_tech = std::dynamic_pointer_cast<Reflex>(currently_active_tech.load());

    if (reflex_tech == nullptr || presentQueue == nullptr)
        return;

    auto send = [&](MarkerType type) { reflex_tech->set_async_marker(presentQueue, { batchFrameId, type }); };

    if (!presented && fg_new_batch.exchange(false))
    {
        // A batch cut short still gets its end
        if (batchOpen)
            send(MarkerType::OUT_OF_BAND_RENDERSUBMIT_END);

        batchFrameId = fg_frame_id;
        batchPresents = 0;
        batchOpen = true;
        send(MarkerType::OUT_OF_BAND_RENDERSUBMIT_START);
    }

    if (batchFrameId == 0)
        return;

    send(presented ? MarkerType::OUT_OF_BAND_PRESENT_END : MarkerType::OUT_OF_BAND_PRESENT_START);

    if (presented && batchOpen && ++batchPresents >= frameMultiplier)
    {
        send(MarkerType::OUT_OF_BAND_RENDERSUBMIT_END);
        batchOpen = false;
    }
}

// AntiLag 2 only knows the generated frames from the frame type set right before each present. DLSSG's out of band
// present markers don't give a usable one with more than 1 generated frame, the presents themselves do: the first of
// each batch as the real frame. OptiScaler's XeFG sets it in fg_output_present, its real frame is the last of a batch.
static int effective_dlssg_interp_count()
{
    const auto& state = State::Instance();
    const auto slMode = state.dlssgLastSetMode.load(std::memory_order_relaxed);

    if (slMode != sl::DLSSGMode::eOff)
        g_seenStreamlineActive.store(true, std::memory_order_relaxed);

    // When OptiScaler's own DLSSG output is active (FGInput: Upscaler), CurrentFG() tracks the live multiplier.
    if (state.activeFgOutput == FGOutput::DLSSG)
    {
        if (const int count = own_dlssg_interp_count.load(); count > 0)
            return count;
    }

    // Streamline sets eOff immediately when entering in-game menus, whereas DlssgDetectedInterpolationCount()
    // stays non-zero for 6 non-FG frames (evalWithoutFG == 6). Clear immediately so AntiLag 2 never receives
    // interpolated frame types on real menu presents.
    if (g_seenStreamlineActive.load(std::memory_order_relaxed) && slMode == sl::DLSSGMode::eOff)
        return 0;

    return state.DlssgDetectedInterpolationCount();
}

bool InputCommon::dlssg_types_presents()
{
    auto fgOutput = State::Instance().activeFgOutput;

    return activeOutput == LowLatencyMode::AntiLag2 && fgOutput != FGOutput::FSRFG && fgOutput != FGOutput::XeFG &&
           fgOutput != FGOutput::FlipMeter && effective_dlssg_interp_count() > 0;
}

// As FSR-FG's swapchain: the frame type right before each present of a game frame with generated frames
void InputCommon::fg_frame_type(bool interpolated)
{
    if (activeOutput != LowLatencyMode::AntiLag2)
        return;

    if (auto tech = currently_active_tech.load())
        tech->set_async_marker(nullptr, { 0, MarkerType::OUT_OF_BAND_PRESENT_START, interpolated });
}

static std::atomic_bool g_dlssgResetPhase { false };
static std::atomic_bool g_dlssgPostEntryStabilize { false };
static std::atomic_bool g_dlssgResetResyncLogs { false };

InputCommon::ScopedPresentGuard::ScopedPresentGuard() : tech(currently_active_tech.load())
{
    if (tech != nullptr)
        tech->on_present_begin();
}

InputCommon::ScopedPresentGuard::~ScopedPresentGuard()
{
    if (tech != nullptr)
        tech->on_present_end();
}

void InputCommon::on_swapchain_present(HWND hWnd, bool fgActive, bool menuVisible)
{
    // Only the present path calls this; covers NvngxFG, DLSSG (Streamline), Upscaler, XeFG, FSRFG, and FlipMeter.
    static bool wasFgActive = false;
    static int lastInterpCount = 0;
    static bool wasTyping = false;
    static bool wasFocused = true;
    static bool wasMenuVisible = false;
    static DWORD lastDlssgPresentTid = 0;
    static bool pendingExitReset = false;
    static std::chrono::steady_clock::time_point pendingExitResetSince {};
    constexpr auto exitDrainTimeout = std::chrono::milliseconds(100);

    const DWORD currentTid = GetCurrentThreadId();
    const bool focused = (hWnd == nullptr) || (GetForegroundWindow() == hWnd && !IsIconic(hWnd));
    const bool regainedFocus = !wasFocused && focused;
    wasFocused = focused;

    const int interpCount = effective_dlssg_interp_count();
    const int prevInterpCount = std::exchange(lastInterpCount, interpCount);
    const bool dlssgEntered = prevInterpCount == 0 && interpCount > 0;
    const bool dlssgExited = prevInterpCount > 0 && interpCount == 0;
    const bool dlssgMultiplierChanged = prevInterpCount > 0 && interpCount > 0 && prevInterpCount != interpCount;
    const bool fgExited = std::exchange(wasFgActive, fgActive) && !fgActive;
    const bool menuToggled = std::exchange(wasMenuVisible, menuVisible) != menuVisible;
    const bool typing = dlssg_types_presents();
    const bool startedTyping = !wasTyping && typing;
    const bool stoppedTyping = std::exchange(wasTyping, typing) && !typing;

    if (interpCount > 0 && typing)
        lastDlssgPresentTid = currentTid;

    if (dlssgEntered || startedTyping)
    {
        pendingExitReset = false;
        g_dlssgPostEntryStabilize.store(true, std::memory_order_release);
        g_dlssgResetResyncLogs.store(true, std::memory_order_release);
    }

    // hard: also re-create the AntiLag 2 driver context. Opening/closing the OptiScaler menu or changing the MFG
    // multiplier while DLSSG/FG is active can stall or drop a present mid-batch; a soft reset clears
    // previous_interpolated without resetting the driver context and desyncs SetFrameGenFrameType/Update pairing.
    auto triggerReset = [](bool hard)
    {
        g_dlssgResetPhase.store(true, std::memory_order_release);
        reset_al2_mfg_gate();

        if (State::Instance().activeFgOutput == FGOutput::XeFG)
            reset_xefg_batches();

        if (auto tech = currently_active_tech.load(); tech != nullptr)
        {
            tech->reset_fg_state(hard);
            apply_sleep_mode(tech.get());
        }
    };

    // XeLL doesn't type DLSSG's presents, so dlssg_present never resets it at a batch boundary once DLSSG is steady
    // again like AntiLag 2. Hard reset it after a few batches: the context is re-created and drops what queued up
    // across the eOff -> eOn transition (in-game menu), latency otherwise stays high.
    static uint32_t untypedPostEntryPresents = 0;
    if (dlssgEntered && !typing && activeOutput == LowLatencyMode::XeLL && !xefg_paced())
        untypedPostEntryPresents = 8 * static_cast<uint32_t>(interpCount + 1);
    else if (interpCount == 0 || typing)
        untypedPostEntryPresents = 0;

    if (untypedPostEntryPresents > 0 && --untypedPostEntryPresents == 0)
    {
        LOG_INFO("DLSSG post-entry stabilized, hard resetting {}", magic_enum::enum_name(activeOutput));
        triggerReset(true);
        return;
    }

    if (dlssgExited || stoppedTyping)
    {
        g_dlssgResetResyncLogs.store(true, std::memory_order_release);

        // When Streamline disables DLSSG (e.g. opening an in-game menu), its async present thread may still
        // have queued frames to drain before returning to synchronous presenting on the game thread. Defer
        // the AntiLag 2 context reset until presenting leaves that async thread (or the short drain timeout
        // elapses) so leftover async presents never hit a freshly initialized context.
        if (lastDlssgPresentTid != 0 && currentTid == lastDlssgPresentTid)
        {
            pendingExitReset = true;
            pendingExitResetSince = std::chrono::steady_clock::now();
            return;
        }

        pendingExitReset = false;
        triggerReset(true);
        return;
    }

    const bool dlssgActiveOrTyping = interpCount > 0 || typing;
    const bool immediateReset = regainedFocus || dlssgMultiplierChanged || fgExited || menuToggled;

    if (immediateReset)
    {
        // Don't cancel a pending async-drain hard exit reset with a menu toggle.
        if (pendingExitReset && menuToggled && !regainedFocus && !fgExited && !dlssgMultiplierChanged)
        {
            const auto now = std::chrono::steady_clock::now();
            if (currentTid != lastDlssgPresentTid || now - pendingExitResetSince >= exitDrainTimeout)
            {
                pendingExitReset = false;
                LOG_INFO("AntiLag2 FG exit reset triggered after async present drain");
                triggerReset(true);
            }
            return;
        }

        pendingExitReset = false;
        const bool hardReset =
            regainedFocus || fgExited || dlssgMultiplierChanged || (menuToggled && (dlssgActiveOrTyping || fgActive));
        if (hardReset && interpCount > 0 && typing)
        {
            g_dlssgPostEntryStabilize.store(true, std::memory_order_release);
            g_dlssgResetResyncLogs.store(true, std::memory_order_release);
        }
        triggerReset(hardReset);
        return;
    }

    if (pendingExitReset)
    {
        const auto now = std::chrono::steady_clock::now();
        if (currentTid != lastDlssgPresentTid || now - pendingExitResetSince >= exitDrainTimeout)
        {
            pendingExitReset = false;
            LOG_INFO("AntiLag2 FG exit reset triggered after async present drain");
            triggerReset(true);
        }
    }
}

void InputCommon::on_swapchain_present_complete()
{
    if (al2_mfg_multiplier.load() == 0)
        return;

    {
        std::scoped_lock lock(al2_mfg_gate_mutex);
        if (al2_mfg_multiplier.load() == 0)
            return;

        const auto now = std::chrono::steady_clock::now();
        if (now - last_present_time >= present_lifetime)
            reset_counts_locked();
        ++present_count_completed;
        last_present_time = now;
        present_thread_id = GetCurrentThreadId();
    }
    al2_mfg_gate_cv.notify_all();
}

void InputCommon::dlssg_present()
{
    // Only the present thread calls this
    static uint32_t presents = 0;
    static uint64_t lastPresentedOobFrameId = 0;
    static uint32_t resyncLogsRemaining = 8;
    static bool postEntryResetArmed = false;
    static uint32_t postEntryStableBatches = 0;
    static uint64_t skipOobFrameIdAfterReset = 0;
    static bool seenOobOnThisThread = false;
    static bool waitForNextOobBatch = false;
    static uint32_t waitFallbackPresents = 0;
    constexpr uint32_t requiredStableBatches = 4;

    if (g_dlssgResetResyncLogs.exchange(false, std::memory_order_acq_rel))
        resyncLogsRemaining = 8;

    if (g_dlssgPostEntryStabilize.exchange(false, std::memory_order_acq_rel))
    {
        postEntryResetArmed = true;
        postEntryStableBatches = 0;
    }

    if (g_dlssgResetPhase.exchange(false, std::memory_order_acq_rel))
    {
        presents = 0;
        lastPresentedOobFrameId = 0;
        postEntryStableBatches = 0;
    }

    if (!dlssg_types_presents())
    {
        presents = 0;
        lastPresentedOobFrameId = 0;
        postEntryResetArmed = false;
        postEntryStableBatches = 0;
        skipOobFrameIdAfterReset = 0;
        waitForNextOobBatch = false;
        waitFallbackPresents = 0;
        return;
    }

    auto tech = currently_active_tech.load();

    if (tech == nullptr)
        return;

    auto frames = static_cast<uint32_t>(effective_dlssg_interp_count()) + 1;

    // Lock phase to Streamline's OUT_OF_BAND_PRESENT_START frame_id when it arrives on the present thread,
    // preventing permanent phase drift after short/skipped batches (e.g. menu open/close transitions).
    const uint64_t oobFrameId = dlssg_oob_frame_id.load(std::memory_order_acquire);
    const DWORD oobTid = dlssg_oob_present_tid.load(std::memory_order_relaxed);
    const bool hasOobOnThisThread = oobFrameId != 0 && oobTid == GetCurrentThreadId();
    if (hasOobOnThisThread)
        seenOobOnThisThread = true;

    // Keep phase pinned at 0 while an AntiLag 2 driver context reset is pending on the simulation thread, and
    // wait for a fresh OOB batch boundary afterward so the new context never starts mid-batch.
    if (tech->is_reset_pending())
    {
        presents = 0;
        lastPresentedOobFrameId = 0;
        if (hasOobOnThisThread)
            skipOobFrameIdAfterReset = oobFrameId;
        if (seenOobOnThisThread)
        {
            waitForNextOobBatch = true;
            waitFallbackPresents = frames;
        }
        return;
    }

    // If a driver reset completed mid-batch, wait for the next batch's frame_id before resuming
    // frame type markers so the new AntiLag 2 context starts cleanly on Present 0.
    if (waitForNextOobBatch)
    {
        if (!hasOobOnThisThread || (skipOobFrameIdAfterReset != 0 && oobFrameId == skipOobFrameIdAfterReset))
        {
            if (waitFallbackPresents > 0)
            {
                --waitFallbackPresents;
                return;
            }
        }

        waitForNextOobBatch = false;
        skipOobFrameIdAfterReset = 0;
        waitFallbackPresents = 0;
    }
    else if (skipOobFrameIdAfterReset != 0)
    {
        if (hasOobOnThisThread && oobFrameId == skipOobFrameIdAfterReset)
            return;

        skipOobFrameIdAfterReset = 0;
    }

    if (hasOobOnThisThread && oobFrameId != lastPresentedOobFrameId)
    {
        if (lastPresentedOobFrameId != 0)
        {
            if (presents == frames)
            {
                if (postEntryResetArmed)
                    ++postEntryStableBatches;
            }
            else
            {
                postEntryStableBatches = 0;
                if ((presents % frames) != 0 && resyncLogsRemaining > 0)
                {
                    --resyncLogsRemaining;
                    LOG_INFO("DLSSG present phase resynced on frame {} (previous batch had {} of {} presents)",
                             oobFrameId, presents % frames, frames);
                }
            }

            // Streamline can drop/merge a transition frame immediately after eOff -> eOn (e.g. closing an
            // in-game menu), leaving AntiLag 2's internal Update/Present pairing out of sync. Once several
            // consecutive full batches confirm steady-state pacing, reset AntiLag 2 cleanly at a batch boundary.
            if (postEntryResetArmed && postEntryStableBatches >= requiredStableBatches)
            {
                postEntryResetArmed = false;
                postEntryStableBatches = 0;
                skipOobFrameIdAfterReset = oobFrameId;
                presents = 0;
                lastPresentedOobFrameId = 0;

                LOG_INFO("DLSSG post-entry stabilized ({} batches of {} presents), resetting AntiLag2 on frame {}",
                         requiredStableBatches, frames, oobFrameId);
                reset_al2_mfg_gate();
                tech->reset_fg_state();
                apply_sleep_mode(tech.get());
                return;
            }
        }
        presents = 0;
        lastPresentedOobFrameId = oobFrameId;
    }

    bool interpolated = presents++ % frames != 0;

    tech->set_async_marker(nullptr, { 0, MarkerType::OUT_OF_BAND_PRESENT_START, interpolated });
}

void InputCommon::xefg_marker(void* xellContext, uint32_t frame_id, uint32_t marker)
{
    static std::atomic_bool seen[2] {};

    MarkerType type;

    if (marker == 80860000)
        type = MarkerType::OUT_OF_BAND_RENDERSUBMIT_START;
    else if (marker == 80860001)
        type = MarkerType::OUT_OF_BAND_RENDERSUBMIT_END;
    else
    {
        LOG_WARN("Unknown XeFG XeLL marker {} for frame id {}", marker, frame_id);
        return;
    }

    auto index = marker - 80860000;
    xefg_marker_present = present_count + 1;

    if (!seen[index].exchange(true))
        LOG_INFO("XeFG sends XeLL marker {} ({}), frame id {}", marker, magic_enum::enum_name(type), frame_id);

    LOG_TRACE_LOWLATENCY("XeFG {}: {}", magic_enum::enum_name(type), frame_id);

    // Only XeFG's own context next to a Reflex or AntiLag 2 output, the XeLL output's context has them already
    auto own = xefg_xell.load();

    if (own == nullptr || own->get_tech_context() != xellContext)
        return;

    // Without generated frames XeFG sends both right away, DLSSG doesn't send them
    auto fg = State::Instance().currentFG;

    if (fg == nullptr || !fg->IsActive() || fg->IsPaused())
    {
        reset_xefg_batches();
        return;
    }

    if (type == MarkerType::OUT_OF_BAND_RENDERSUBMIT_START)
    {
        xefg_frame_id = frame_id;

        std::scoped_lock lock(xefg_batch_mutex);

        // Nothing takes them while XeFG's presents don't reach the wrapped swapchain, only the latest few are kept
        if (xefg_batches.size() >= xefg_max_batches)
            xefg_batches.pop_front();

        xefg_batches.push_back({ frame_id, fg->GetInterpolatedFrameCount() + 1 });
    }

    // Known after XeFG's first present
    auto queue = xefg_present_queue.load();

    if (auto tech = currently_active_tech.load(); tech != nullptr && queue != nullptr)
        tech->set_async_marker(queue, { frame_id, type });
}

// After the game's present: XeFG's own count for the batch it marked during it. The multiplier can be off, for a
// frame it couldn't generate or a changed frame count.
void InputCommon::xefg_present_status(uint64_t frameIdBefore, uint32_t framesPresented)
{
    auto frame_id = xefg_frame_id.load();

    if (frame_id == 0 || frame_id == frameIdBefore || framesPresented == 0)
        return;

    std::scoped_lock lock(xefg_batch_mutex);

    XeFGBatch* batch = xefg_batch.frame_id == frame_id ? &xefg_batch : nullptr;

    for (auto it = xefg_batches.rbegin(); batch == nullptr && it != xefg_batches.rend(); ++it)
    {
        if (it->frame_id == frame_id)
            batch = &*it;
    }

    if (batch != nullptr)
        batch->frames = framesPresented;
}

void InputCommon::apply_sleep_mode(LowLatencyTech* tech)
{
    auto sleepMode = get_sleep_copy(activeInput);

    if (auto interval = fps_limit_interval_us.load(); interval != 0)
        sleepMode.minimum_interval_us = interval;

    tech->set_sleep_mode(&sleepMode);
}

void InputCommon::update()
{
    auto& state = State::Instance();
    auto current_tech = currently_active_tech.load();
    // Sample the live output on the present path; input and marker threads only need the count.
    if (state.activeFgOutput == FGOutput::DLSSG)
    {
        auto* fg = state.CurrentFG();
        own_dlssg_interp_count.store(fg && fg->IsGenerating() ? static_cast<int>(fg->GetInterpolatedFrameCount()) : 0);
    }
    else if (own_dlssg_interp_count.load() != 0)
        own_dlssg_interp_count.store(0);

    uint32_t gateMultiplier = 0;
    const bool useMfgGate = current_tech && (current_tech->get_mode() == LowLatencyMode::AntiLag2 ||
                                             (current_tech->get_mode() == LowLatencyMode::XeLL && !xefg_paced()));
    if (useMfgGate && !InputXeLL::IsNative() && current_tech->is_enabled())
    {
        const int generated = effective_dlssg_interp_count();
        if (generated > 1)
            gateMultiplier = static_cast<uint32_t>(generated) + 1;
    }
    set_al2_mfg_multiplier(gateMultiplier);

    bool active = false;
    ++present_count;

    // The FPS limit, or XeFG's Dynamic MFG target while it runs as a cap
    auto fpsLimit = FrameLimit::targetFps();

    // The game's XeFG with its own XeLL, only OptiScaler's FPS limit goes to it. XeLL knows the generated frames.
    if (InputXeLL::IsNative())
    {
        if (current_tech != nullptr)
        {
            current_tech.reset();
            std::scoped_lock lock(create_tech_mutex);
            deinit_current_tech();
            activeOutput = LowLatencyMode::None;
        }

        limits_fps = InputXeLL::LimitFps(fpsLimit > 0.0f ? static_cast<uint32_t>(std::round(1'000'000 / fpsLimit)) : 0);
        return;
    }

    // Force State can change at any time, XeLL takes a changed state through its sleep mode
    if (current_tech != nullptr)
    {
        bool xefgPaced = xefg_paced();

        // LatencyFlex falls apart with more than 1 generated DLSSG frame; AntiLag 2 and XeLL (with MFG present gate
        // and microsecond sleep pacing) only need disabling on Dynamic MFG. Only when it starts, Force State can be
        // changed back afterwards. The FPS Limiter doesn't care.
        static bool lastMultiFrame = false;
        bool multiFrame = state.dlssgLastSetMode.load(std::memory_order_relaxed) == sl::DLSSGMode::eDynamic ||
                          (state.DlssgDetectedInterpolationCount() > 1 && activeOutput != LowLatencyMode::AntiLag2 &&
                           activeOutput != LowLatencyMode::XeLL);

        // Another XeFG behind DLSSG (DLSS Enabler's) knows its frames too, turning XeLL off under it hangs the GPU
        auto lastMarker = xefg_marker_present.load();
        bool otherXefg = lastMarker != 0 && present_count + 1 - lastMarker < 20;

        if (!std::exchange(lastMultiFrame, multiFrame) && multiFrame && activeOutput != LowLatencyMode::Reflex &&
            activeOutput != LowLatencyMode::FpsLimiter && !xefgPaced && !otherXefg &&
            Config::Instance()->FN_ForceReflex.value_or_default() != ForceReflex::ForceEnable)
        {
            LOG_INFO("Multi frame generation, disabling {}", magic_enum::enum_name(activeOutput));
            Config::Instance()->FN_ForceReflex.set_volatile_value(ForceReflex::ForceDisable);
        }

        // OptiScaler's XeFG can start and stop at any time
        static bool lastXefgPaced = false;
        static ForceReflex lastOverride = ForceReflex::InGame;
        auto lowLatencyOverride = Config::Instance()->FN_ForceReflex.value_or_default();
        current_tech->set_low_latency_override(lowLatencyOverride);
        current_tech->set_forced_mode(xefgPaced);

        bool overrideChanged = std::exchange(lastOverride, lowLatencyOverride) != lowLatencyOverride;

        // The double cap's driver lock goes to the output with its sleep mode
        static bool lastDriverLock = Config::Instance()->FramerateDriverLock.value_or_default();
        const bool driverLock = Config::Instance()->FramerateDriverLock.value_or_default();
        if (std::exchange(lastDriverLock, driverLock) != driverLock)
        {
            LOG_INFO("FPS limit driver lock: {}", driverLock);
            overrideChanged = true;
        }

        if (overrideChanged)
            LOG_INFO("Low latency Force State: {}", magic_enum::enum_name(lowLatencyOverride));

        if (std::exchange(lastXefgPaced, xefgPaced) != xefgPaced || overrideChanged)
            apply_sleep_mode(current_tech.get());
    }

    // The output only sleeps while the game's low latency calls drive it
    if (current_tech != nullptr && !state.reflexLimitsFps && activeInput != LowLatencyInput::None &&
        ++presents_without_input <= 20)
    {
        auto mode = current_tech->get_mode();

        // Their limiters only work with low latency enabled, for XeLL with XeFG it only skips the sleep calls.
        // Vulkan's Reflex has no hooks to limit through, its sleep mode limits without low latency too. It needs the
        // swapchain though, with FSR-FG's swapchain OptiScaler's own limiter takes over in present.
        // The FPS Limiter is only a limiter, it ignores the game's state but can be force disabled.
        if (mode == LowLatencyMode::AntiLag2 || (mode == LowLatencyMode::XeLL && !xefg_paced()))
        {
            // Microsecond pacer in AntiLag2 / non-XeFG XeLL honors the FPS limit even when low-latency is disabled
            active = true;
        }
        else if (mode == LowLatencyMode::XeLL || mode == LowLatencyMode::LatencyFlex ||
                 mode == LowLatencyMode::AntiLagVk)
        {
            active = current_tech->is_enabled();
        }
        else if (mode == LowLatencyMode::Reflex && output_api == API::Vulkan)
        {
            auto reflex = std::dynamic_pointer_cast<ReflexVk>(current_tech);
            active = reflex != nullptr && reflex->has_swapchain();
        }
        else if (mode == LowLatencyMode::FpsLimiter)
        {
            active = static_cast<FpsLimiter*>(current_tech.get())->is_limiting();
        }
    }

    uint32_t interval = 0;

    if (active && fpsLimit > 0.0f)
    {
        interval = static_cast<uint32_t>(std::round(1'000'000 / fpsLimit));

        // The limit is for the presented frames, the output limits the game's. XeFG paces through XeLL, which knows
        // about its generated frames. The game's own DLSSG reports its count through the NGX evaluate.
        auto fg = state.CurrentFG();
        // Not while the output waits for frame data, like in menus
        bool fgActive = fg != nullptr && fg->IsGenerating();

        // VK_NV_low_latency2 enforces the interval between all presents to the swapchain, DLSSG's generated ones too
        auto vkFg = state.currentVkFG;
        bool driverCountsFg = fgActive && activeOutput == LowLatencyMode::Reflex && output_api == API::Vulkan &&
                              vkFg != nullptr && vkFg->OwnsSwapchain(VulkanHooks::LowLatencySwapchain());

        const int dlssgInterpCount = effective_dlssg_interp_count();

        // The game's own DLSSG (NvngxFG input) presents its generated frames to the same swapchain, so the driver
        // counts those too. Counted again here, a 72 FPS limit at 4x became 18 presents per second (Endfield).
        bool driverCountsGameDlssg = !fgActive && dlssgInterpCount > 0 && activeOutput == LowLatencyMode::Reflex &&
                                     output_api == API::Vulkan && VulkanHooks::LowLatencySwapchain() != VK_NULL_HANDLE;

        if (xefg_paced() || driverCountsFg || driverCountsGameDlssg)
        {
            // XeLL already counts XeFG's generated frames, the driver DLSSG's
        }
        else if (fgActive)
        {
            interval =
                static_cast<uint32_t>(std::round(1'000'000.0 * (fg->GetInterpolatedFrameCount() + 1) / fpsLimit));
        }
        else if (dlssgInterpCount > 0)
        {
            interval = static_cast<uint32_t>(std::round(1'000'000.0 * (dlssgInterpCount + 1) / fpsLimit));
        }
        else if (activeInput == LowLatencyInput::AntiLag2 && reports_frame_generation(LowLatencyInput::AntiLag2))
        {
            // TODO: The game's FSR-FG as one generated frame, count AntiLag 2's interpolated presents for more
            interval = static_cast<uint32_t>(std::round(2'000'000.0 / fpsLimit));
        }
    }

    limits_fps = active;

    if (fps_limit_interval_us.exchange(interval) != interval)
    {
        LOG_INFO("FPS limit through {}: {} us", magic_enum::enum_name(activeOutput), interval);

        if (current_tech != nullptr)
            apply_sleep_mode(current_tech.get());
    }
}

InputResult InputCommon::mark_present_start(IUnknown* pDevice)
{
    auto fg = State::Instance().CurrentFG();
    // Outputs that give AntiLag 2 the frame types, it then also needs the end of the game's frame
    auto fgOutput = State::Instance().activeFgOutput;
    bool fsrfgTypesFrames =
        (fgOutput == FGOutput::FSRFG || fgOutput == FGOutput::FlipMeter) && fg != nullptr && fg->IsGenerating();

    // UE only sends simulation markers
    bool marksEnds =
        activeInput == LowLatencyInput::UeLowLatency || (activeInput == LowLatencyInput::AntiLag2 && fsrfgTypesFrames &&
                                                         !reports_frame_generation(LowLatencyInput::AntiLag2));

    if (!marksEnds)
        return InputResult::InputNotSupported;

    // TODO: this is missing the frame id required by other outputs
    if (activeOutput != LowLatencyMode::AntiLag2)
        return InputResult::GenericError;

    if (auto current_tech = currently_active_tech.load())
    {
        MarkerParams marker_params {};
        marker_params.frame_id = 0; // TODO: will be needed if used with non-AL2
        marker_params.marker_type = MarkerType::PRESENT_START;

        // AL2 doesn't actually use pDevice but whatever
        current_tech->set_marker(pDevice, marker_params);
    }
    else
    {
        return InputResult::NoReadyOutput;
    }

    return InputResult::Ok;
}

std::shared_ptr<ReflexVk> InputCommon::reflex_vk_output()
{
    return std::dynamic_pointer_cast<ReflexVk>(currently_active_tech.load());
}

xell_context_handle_t InputCommon::xell_output_context()
{
    auto current_tech = currently_active_tech.load();

    if (current_tech == nullptr || current_tech->get_mode() != LowLatencyMode::XeLL)
        return nullptr;

    return (xell_context_handle_t) current_tech->get_tech_context();
}

xell_context_handle_t InputCommon::acquire_xefg_xell(IUnknown* pDevice)
{
    auto output = xefg_output(Config::Instance()->LowLatencyOutput.value_or_default());

    if (output == LowLatencyMode::XeLL)
    {
        // XeFG reads the frames of the XeLL context the low latency input feeds, the output keeps it in low latency
        // mode while XeFG runs
        if (set_low_latency_tech(pDevice, LowLatencyMode::XeLL) != InputResult::Ok)
            return nullptr;

        auto context = xell_output_context();
        xefg_uses_output_xell = context != nullptr;

        if (context != nullptr)
            xefg_started_output = output;

        return context;
    }

    // A Reflex or AntiLag 2 output sleeps, XeFG gets an XeLL context of its own that follows the game's markers.
    // XeFG needs it in low latency mode.
    std::scoped_lock lock(create_tech_mutex);
    xefg_uses_output_xell = false;

    auto own = xefg_xell.load();

    if (own == nullptr)
    {
        auto xell = std::make_shared<XeLL>();

        if (!xell->init(pDevice))
        {
            LOG_ERROR("Couldn't create XeFG's own XeLL context");
            return nullptr;
        }

        xell->set_markers_only(true);
        xell->set_forced_mode(true);

        SleepMode sleepMode {};
        sleepMode.low_latency_enabled = true;
        xell->set_sleep_mode(&sleepMode);

        xefg_xell.store(xell);
        own = xell;

        LOG_INFO("XeFG paces with its own XeLL context, the low latency output is {}", magic_enum::enum_name(output));
    }

    xefg_started_output = output;

    return (xell_context_handle_t) own->get_tech_context();
}

void InputCommon::vk_device_destroyed(void* device)
{
    if (device == nullptr || output_api != API::Vulkan)
        return;

    auto usesDevice = [device]()
    {
        auto tech = currently_active_tech.load();

        return tech != nullptr && tech->get_tech_context() == device &&
               (tech->get_mode() == LowLatencyMode::Reflex || tech->get_mode() == LowLatencyMode::AntiLagVk);
    };

    // Checked before the lock too, AntiLag 2 on dxvk can destroy a device while an output switch holds it
    if (!usesDevice())
        return;

    std::scoped_lock lock(create_tech_mutex);

    if (!usesDevice())
        return;

    LOG_INFO("Low latency output's Vulkan device is destroyed, the output restarts on the next device");

    deinit_current_tech();
    activeOutput = LowLatencyMode::None;
}

void InputCommon::release_xefg_xell()
{
    xefg_uses_output_xell = false;
    xefg_started_output = LowLatencyMode::None;

    std::scoped_lock lock(create_tech_mutex);

    // The markers may still be on their way to it
    if (auto own = xefg_xell.exchange(nullptr))
    {
        while (own.use_count() > 1)
            std::this_thread::yield();

        own->deinit();
    }

    xefg_frame_id = 0;
    reset_xefg_batches();

    if (auto queue = xefg_present_queue.exchange(nullptr))
        queue->Release();
}

bool InputCommon::xefg_output_change_pending()
{
    // XeFG keeps the XeLL context it got when it started, switching between the XeLL output's and its own needs a
    // restart
    auto started = xefg_started_output.load();

    return started != LowLatencyMode::None &&
           xefg_output(Config::Instance()->LowLatencyOutput.value_or_default()) != started;
}
