#include "pch.h"

#include <misc/IdentifyGpu.h>

#include "input_common.h"
#include "input_xell.h"
#include <low_latency/low_latency_tech/ll_xell.h>
#include <low_latency/low_latency_tech/ll_antilag2.h>
#include <low_latency/low_latency_tech/ll_latencyflex1.h>
#include <low_latency/low_latency_tech/ll_latencyflex2.h>
#include <low_latency/low_latency_tech/ll_reflex.h>
#include <low_latency/low_latency_tech/ll_reflex_vk.h>
#include <low_latency/low_latency_tech/ll_antilag_vk.h>
#include <low_latency/low_latency_tech/ll_fps_limiter.h>
#include <hooks/Vulkan_Hooks.h>
#include <misc/FrameLimit.h>
#include <inputs/FG/XeFG_Inputs_Dx12.h>
#include <framegen/IFGFeature_Dx12.h>
#include <framegen/flipmeter/FlipMeterFG_Dx12.h>
#include <nvapi/fakenvapi.h>
#include <nvapi/NvApiHooks.h>

#include <deque>

std::atomic<std::shared_ptr<LowLatencyTech>> InputCommon::currently_active_tech;
std::atomic<std::shared_ptr<LowLatencyTech>> InputCommon::xefg_xell;

// The D3D outputs that take the async markers DLSSG would send, OptiScaler's FSR-FG sends them for its presents
static bool sends_fg_presents(LowLatencyTech* tech)
{
    return dynamic_cast<Reflex*>(tech) != nullptr || dynamic_cast<LatencyFlex2*>(tech) != nullptr;
}

static bool translated_to_vulkan(API api)
{
    auto gpu = IdentifyGpu::getPrimaryGpu();
    return (api == API::DX11 && gpu.dxgiIsDxvk) || (api == API::DX12 && gpu.d3d12IsVkd3dProton);
}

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

// XeLL times the GPU with direct command lists on its app queue. Streamline's DLSSG can mark the game's presents on a
// queue of its own that isn't a direct one (Crimson Desert), XeLL then never learned about the generated frames and its
// FPS limit held the game's frames instead of the presented ones. The swapchain's queue is always a direct one.
static ID3D12CommandQueue* xell_app_queue(ID3D12CommandQueue* markerQueue)
{
    if (markerQueue == nullptr || markerQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
        return markerQueue;

    // Only read while the game presents to that swapchain, which keeps its queue alive. XeLL references it.
    auto swapchainQueue = State::Instance().currentCommandQueue;

    if (swapchainQueue == nullptr || swapchainQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return markerQueue;

    static std::atomic_bool logged = false;

    if (!logged.exchange(true))
    {
        LOG_INFO("XeLL follows the frame generation on the swapchain's queue, the game's present markers come on a {} "
                 "queue",
                 magic_enum::enum_name(markerQueue->GetDesc().Type));
    }

    return swapchainQueue;
}

// private
bool InputCommon::deinit_current_tech()
{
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
        case LowLatencyMode::LatencyFlex1:
            isInitialized = try_init(std::make_shared<LatencyFlex1>(), "LatencyFleX 1");
            break;
        case LowLatencyMode::LatencyFlex2:
            isInitialized = try_init(std::make_shared<LatencyFlex2>(api), "LatencyFleX 2");
            break;
        case LowLatencyMode::FpsLimiter:
            isInitialized = try_init(std::make_shared<FpsLimiter>(), "FPS Limiter");
            break;
        default:
            break;
        }

        if (!isInitialized && desiredMode != LowLatencyMode::LatencyFlex1)
        {
            failed_output = desiredMode;
            failed_time = std::chrono::steady_clock::now();
            isInitialized = try_init(std::make_shared<LatencyFlex1>(), "LatencyFleX 1 (Fallback)");
            if (isInitialized)
            {
                Config::Instance()->LowLatencyOutput.set_volatile_value(LowLatencyMode::LatencyFlex1);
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

    // Only the device's extensions, there's no XeLL for Vulkan. LatencyFleX 2 needs the device's features.
    if (api == API::Vulkan)
    {
        if (vendorId == VendorId::AMD && VulkanHooks::o_vkAntiLagUpdateAMD != nullptr)
            return LowLatencyMode::AntiLagVk;

        if (driver_reflex_available(api))
            return LowLatencyMode::Reflex;

        if (output_unavailable(LowLatencyMode::LatencyFlex2, api) == nullptr)
            return LowLatencyMode::LatencyFlex2;

        return LowLatencyMode::LatencyFlex1;
    }

    // On DXVK and vkd3d-proton without the driver's Reflex
    if (output_unavailable(LowLatencyMode::LatencyFlex2, api) == nullptr && translated_to_vulkan(api) &&
        !driver_reflex_available(api))
        return LowLatencyMode::LatencyFlex2;

    // XeLL is D3D12 only
    if (vendorId == VendorId::Intel && api != API::DX11)
        return LowLatencyMode::XeLL;

    if (vendorId == VendorId::AMD)
        return LowLatencyMode::AntiLag2;

    if (driver_reflex_available(api))
        return LowLatencyMode::Reflex;

    return LowLatencyMode::LatencyFlex1;
}

const char* InputCommon::output_unavailable(LowLatencyMode output, API api)
{
    if (output == LowLatencyMode::Reflex && !driver_reflex_available(api))
        return api == API::Vulkan ? "Needs an Nvidia GPU with VK_NV_low_latency2" : "Needs an Nvidia GPU";

    if (output == LowLatencyMode::AntiLagVk && VulkanHooks::o_vkAntiLagUpdateAMD == nullptr)
        return "Needs an AMD GPU with VK_AMD_anti_lag";

    if (output == LowLatencyMode::AntiLag2 && IdentifyGpu::getPrimaryGpu().vendorId != VendorId::AMD)
        return "Needs an AMD GPU";

    if (output == LowLatencyMode::LatencyFlex2)
    {
        if (api == API::Vulkan)
        {
            return VulkanHooks::Lfx2Capable()
                       ? nullptr
                       : "Needs timeline semaphores and calibrated timestamps on the game's device";
        }

        // D3D11 is timed through DXVK's Vulkan device, D3D12 on any D3D12
        if (api == API::DX11 && !IdentifyGpu::getPrimaryGpu().dxgiIsDxvk)
            return "D3D11 needs DXVK";
    }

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
    if ((configured == LowLatencyMode::Reflex || configured == LowLatencyMode::AntiLag2 ||
         configured == LowLatencyMode::LatencyFlex2) &&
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

bool InputCommon::xell_follows_dlssg()
{
    auto& state = State::Instance();

    return activeOutput == LowLatencyMode::XeLL &&
           (state.activeFgOutput == FGOutput::DLSSG || state.activeFgInput == FGInput::NvngxFG);
}

bool InputCommon::other_xefg_marks()
{
    auto lastMarker = xefg_marker_present.load();

    return lastMarker != 0 && present_count + 1 - lastMarker < 20;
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
    if (output == LowLatencyMode::LatencyFlex1 &&
        (LFX1Mode) Config::Instance()->FN_LatencyFlex1Mode.value_or_default() != LFX1Mode::Conservative)
    {
        return "LatencyFleX 1 only works in the Conservative mode with this input";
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

    // LatencyFleX 2 paces explicitly from the first simulation start on and then needs every marker of each frame.
    // Inputs that don't send them all leave it on implicit pacing from their sleep calls.
    if (activeOutput == LowLatencyMode::LatencyFlex2 && inputContext.markerMode != InputMarkerMode::FullMarkers)
        return InputResult::Ok;

    // Markers without a frame id only let AntiLag 2 and LatencyFleX 1 follow the sleep calls, Reflex and XeLL use ids
    if (marker_params.frame_id == 0 &&
        (activeOutput == LowLatencyMode::Reflex || activeOutput == LowLatencyMode::XeLL ||
         activeOutput == LowLatencyMode::LatencyFlex2))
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

    // The game's own DLSSG marks its present on the game's queue
    if ((marker_params.marker_type == MarkerType::PRESENT_START ||
         marker_params.marker_type == MarkerType::PRESENT_END) &&
        State::Instance().activeFgInput == FGInput::NvngxFG && inputContext.caller == activeInput &&
        !inputContext.localContext && pCommandQueue != nullptr)
    {
        auto frames = static_cast<uint32_t>(std::max(State::Instance().DlssgDetectedInterpolationCount(), 0));
        dlssg_game_present(pCommandQueue, frames > 0, frames, marker_params.marker_type == MarkerType::PRESENT_END);
    }

    // The game's describe presents that don't happen. With the Reflex and LatencyFleX 2 outputs OptiScaler's FSR-FG
    // sends the async markers of its own presents (fg_output_present), its XeFG does for every output (also
    // xefg_marker, XeFG itself for the XeLL output).
    if (fgOutput == FGOutput::XeFG ||
        ((activeOutput == LowLatencyMode::Reflex || activeOutput == LowLatencyMode::LatencyFlex2) &&
         fgOutput == FGOutput::FSRFG))
        return InputResult::UsingDifferentInput;

    // XeLL takes the first marker of a frame. Streamline's come after the batch's presents, too late to time the
    // GPU: dlssg_game_present sends the ones XeLL needs.
    if (xell_follows_dlssg())
        return InputResult::Ok;

    // The presents give AntiLag 2 the frame types of the game's DLSSG (dlssg_present)
    if (marker_params.marker_type == MarkerType::OUT_OF_BAND_PRESENT_START && !marker_params.interpolated.has_value() &&
        dlssg_types_presents())
    {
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
        // The output's own reports, with the GPU's times
        if (output_latency((NV_LATENCY_RESULT_PARAMS*) latency_params))
            return InputResult::Ok;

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
    if (frameReport.name##StartTime != 0 && frameReport.name##EndTime >= frameReport.name##StartTime)                  \
    {                                                                                                                  \
        double name##Pos = (double) (frameReport.name##StartTime - start) / rangeNs;                                   \
        double name##Length = (double) (frameReport.name##EndTime - frameReport.name##StartTime) / rangeNs;            \
        timingDataOut.type = TimingEntry { .position = name##Pos, .length = name##Length };                            \
    }                                                                                                                  \
    else                                                                                                               \
    {                                                                                                                  \
        timingDataOut.type.reset();                                                                                    \
    }

bool InputCommon::output_latency(NV_LATENCY_RESULT_PARAMS* latency_params)
{
    auto tech = currently_active_tech.load();

    if (auto reflex_tech = std::dynamic_pointer_cast<Reflex>(tech))
        return reflex_tech->get_latency(latency_params) == NVAPI_OK;

    if (auto lfx2_tech = std::dynamic_pointer_cast<LatencyFlex2>(tech))
        return lfx2_tech->get_latency(latency_params) == NVAPI_OK;

    // Here Opti's own reports are used
    return false;
}

bool InputCommon::get_timing_data(TimingData& timingDataOut)
{
    auto processFrameReport = [&](const FrameReport& frameReport) -> bool
    {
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

    // The driver's own reports with the Reflex output, they have the real driver and GPU times
    if (activeOutput == LowLatencyMode::Reflex)
    {
        if (auto reflex = std::dynamic_pointer_cast<Reflex>(currently_active_tech.load()))
        {
            NV_LATENCY_RESULT_PARAMS results {};
            results.version = NV_LATENCY_RESULT_PARAMS_VER;

            // Newest last
            static_assert(sizeof(results.frameReport[0]) == sizeof(FrameReport));
            if (reflex->get_latency(&results) == NVAPI_OK &&
                processFrameReport(*(const FrameReport*) &results.frameReport[NVAPI_BUFFER_SIZE - 1]))
            {
                return true;
            }
        }
        else if (auto reflexVk = reflex_vk_output())
        {
            std::array<VkLatencyTimingsFrameReportNV, NVAPI_BUFFER_SIZE> timings {};

            for (auto& timing : timings)
                timing.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;

            VkGetLatencyMarkerInfoNV info {};
            info.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV;
            info.timingCount = (uint32_t) timings.size();
            info.pTimings = timings.data();

            // Oldest first, timingCount is set to the number written
            if (reflexVk->get_latency(&info) == VK_SUCCESS && info.timingCount > 0)
            {
                const auto& in = timings[std::min<uint32_t>(info.timingCount, (uint32_t) timings.size()) - 1];

                FrameReport report {};
                report.frameID = in.presentID;
                report.inputSampleTime = in.inputSampleTimeUs;
                report.simStartTime = in.simStartTimeUs;
                report.simEndTime = in.simEndTimeUs;
                report.renderSubmitStartTime = in.renderSubmitStartTimeUs;
                report.renderSubmitEndTime = in.renderSubmitEndTimeUs;
                report.presentStartTime = in.presentStartTimeUs;
                report.presentEndTime = in.presentEndTimeUs;
                report.driverStartTime = in.driverStartTimeUs;
                report.driverEndTime = in.driverEndTimeUs;
                report.osRenderQueueStartTime = in.osRenderQueueStartTimeUs;
                report.osRenderQueueEndTime = in.osRenderQueueEndTimeUs;
                report.gpuRenderStartTime = in.gpuRenderStartTimeUs;
                report.gpuRenderEndTime = in.gpuRenderEndTimeUs;

                if (processFrameReport(report))
                    return true;
            }
        }

        // Without the driver's reports OptiScaler's own ones below
    }
    else if (activeOutput == LowLatencyMode::LatencyFlex2)
    {
        NV_LATENCY_RESULT_PARAMS results {};
        results.version = NV_LATENCY_RESULT_PARAMS_VER;

        // Newest last, all zero until the output has enough frames
        if (output_latency(&results) && results.frameReport[NVAPI_BUFFER_SIZE - 1].frameID != 0 &&
            processFrameReport(*(const FrameReport*) &results.frameReport[NVAPI_BUFFER_SIZE - 1]))
        {
            return true;
        }
    }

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
    return processFrameReport(frame_reports[highestValidId]); // grab last one
}

// Frame ids OptiScaler gives game frames whose input gave none, far from any game's own
constexpr uint64_t OwnFrameIdBase = 1ull << 62;

// As DLSSG: async present markers on the game's queue around the game's present, with the frame multiplier for
// Reflex Sync in between. Every marker uses the game's frame id (or OptiScaler's, see below).
void InputCommon::fg_game_present(ID3D12CommandQueue* gameQueue, bool presented, uint32_t frameMultiplier)
{
    auto tech = currently_active_tech.load();

    if (tech == nullptr || !sends_fg_presents(tech.get()) || gameQueue == nullptr)
        return;

    // Only the game's present thread calls this
    static uint64_t frame_id = 0;
    static uint64_t last_input_id = 0;
    static uint64_t own_ids = 0;

    // LatencyFleX 2 ends an implicit frame at the first present of a new frame id, with the same one it ends none and
    // queues a frame for every sleep. AntiLag 2 has no frame ids, its pseudo ids only move when the game's own frame
    // generation sets frame types. A game frame whose id didn't move gets one of OptiScaler's, in a range of its own.
    // Reflex keeps the game's: its ids have to go up.
    if (!presented)
    {
        uint64_t input_id = last_present_start_frame_id;

        if (input_id == 0 || input_id != last_input_id || activeOutput != LowLatencyMode::LatencyFlex2)
        {
            frame_id = input_id;
        }
        else
        {
            if (own_ids++ == 0)
                LOG_INFO("Frame id {} of the game's present repeats, frame generation's presents use own ids",
                         input_id);

            frame_id = OwnFrameIdBase | own_ids;
        }

        last_input_id = input_id;
    }

    tech->set_async_marker(gameQueue, { frame_id, presented ? MarkerType::PRESENT_END : MarkerType::PRESENT_START });

    if (!presented)
    {
        // LatencyFleX 2 counts the presents itself
        if (auto reflex_tech = std::dynamic_pointer_cast<Reflex>(tech))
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

    auto output_tech = currently_active_tech.load();

    if (output_tech == nullptr || !sends_fg_presents(output_tech.get()) || presentQueue == nullptr)
        return;

    auto send = [&](MarkerType type) { output_tech->set_async_marker(presentQueue, { batchFrameId, type }); };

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
bool InputCommon::dlssg_types_presents()
{
    auto fgOutput = State::Instance().activeFgOutput;

    return activeOutput == LowLatencyMode::AntiLag2 && fgOutput != FGOutput::FSRFG && fgOutput != FGOutput::XeFG &&
           fgOutput != FGOutput::FlipMeter && State::Instance().DlssgDetectedInterpolationCount() > 0;
}

// As FSR-FG's swapchain: the frame type right before each present of a game frame with generated frames
void InputCommon::fg_frame_type(bool interpolated)
{
    if (activeOutput != LowLatencyMode::AntiLag2)
        return;

    if (auto tech = currently_active_tech.load())
        tech->set_async_marker(nullptr, { 0, MarkerType::OUT_OF_BAND_PRESENT_START, interpolated });
}

void InputCommon::fg_queue_created(ID3D12CommandQueue* queue)
{
    if (queue == nullptr)
        return;

    // LatencyFleX 2 keeps it for when it starts. It times only DIRECT queues, this one can be either.
    LatencyFlex2::notify_out_of_band(queue);

    // The driver would count its submissions to the game's frame they come in. Harmless without the Reflex output.
    if (driver_reflex_available(API::DX12) && NvApiHooks::o_NvAPI_QueryInterface != nullptr)
    {
        if (auto notify = GET_INTERFACE(NvAPI_D3D12_NotifyOutOfBandCommandQueue, NvApiHooks::o_NvAPI_QueryInterface))
        {
            auto result = notify(queue, OUT_OF_BAND_RENDER);
            LOG_INFO("FG queue {:X} marked out of band for Reflex, result: {}", (size_t) queue, (int) result);
        }
    }
}

void InputCommon::dlssg_present()
{
    // Only the present thread calls this
    static uint32_t presents = 0;

    if (!dlssg_types_presents())
    {
        presents = 0;
        return;
    }

    auto tech = currently_active_tech.load();

    if (tech == nullptr)
        return;

    auto frames = static_cast<uint32_t>(State::Instance().DlssgDetectedInterpolationCount()) + 1;
    bool interpolated = presents++ % frames != 0;

    tech->set_async_marker(nullptr, { 0, MarkerType::OUT_OF_BAND_PRESENT_START, interpolated });
}

void InputCommon::dlssg_game_present(ID3D12CommandQueue* gameQueue, bool fgActive, uint32_t generatedFrames,
                                     bool presented)
{
    if (!xell_follows_dlssg())
        return;

    auto xell = std::dynamic_pointer_cast<XeLL>(currently_active_tech.load());

    if (xell == nullptr)
        return;

    // It tells XeLL about its frames itself
    if (other_xefg_marks())
    {
        xell->forget_frame_generation();
        return;
    }

    if (!presented)
        xell->report_frame_generation(xell_app_queue(gameQueue), fgActive, generatedFrames);

    if (fgActive)
        xell->report_present(last_present_start_frame_id, generatedFrames, presented);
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

        auto xell = std::dynamic_pointer_cast<XeLL>(current_tech);
        const auto dlssgFrames = static_cast<uint32_t>(std::max(state.DlssgDetectedInterpolationCount(), 0));

        if (xell != nullptr)
        {
            if (xefgPaced)
                xell->forget_frame_generation();
            else if (!xell_follows_dlssg() || (state.activeFgInput == FGInput::NvngxFG && dlssgFrames == 0))
                xell->stop_frame_generation();
        }

        // LatencyFleX 1 and XeLL without XeFG fall apart with more than 1 generated DLSSG frame, AntiLag 2 only with
        // Dynamic MFG (its frame types come from the presents, dlssg_present). XeLL is fine with the counts it can be
        // told about (dlssg_game_present). Only when it starts, Force State can be changed back afterwards. The FPS
        // Limiter doesn't care.
        static bool lastMultiFrame = false;
        bool xellFollows = xell != nullptr && xell_follows_dlssg() && xell->can_follow_frame_generation(dlssgFrames);
        bool multiFrame = !xellFollows && (state.dlssgLastSetMode == sl::DLSSGMode::eDynamic ||
                                           (dlssgFrames > 1 && activeOutput != LowLatencyMode::AntiLag2));

        // Another XeFG behind DLSSG (DLSS Enabler's) knows its frames too, turning XeLL off under it hangs the GPU
        bool otherXefg = other_xefg_marks();

        if (!std::exchange(lastMultiFrame, multiFrame) && multiFrame && activeOutput != LowLatencyMode::Reflex &&
            activeOutput != LowLatencyMode::LatencyFlex2 && activeOutput != LowLatencyMode::FpsLimiter && !xefgPaced &&
            !otherXefg && Config::Instance()->FN_ForceReflex.value_or_default() != ForceReflex::ForceEnable)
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
        if (mode == LowLatencyMode::AntiLag2 || mode == LowLatencyMode::XeLL || mode == LowLatencyMode::LatencyFlex1 ||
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
        else if (mode == LowLatencyMode::LatencyFlex2)
        {
            // Limits in its sleep with low latency off too
            active = true;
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

        // The game's own DLSSG (NvngxFG input) presents its generated frames to the same swapchain, so the driver
        // counts those too. Counted again here, a 72 FPS limit at 4x became 18 presents per second (Endfield).
        bool driverCountsGameDlssg = !fgActive && state.DlssgDetectedInterpolationCount() > 0 &&
                                     activeOutput == LowLatencyMode::Reflex && output_api == API::Vulkan &&
                                     VulkanHooks::LowLatencySwapchain() != VK_NULL_HANDLE;

        // Only while XeLL took the generated frames (dlssg_game_present), its limit holds the game's frames otherwise
        auto xell = std::dynamic_pointer_cast<XeLL>(current_tech);
        bool xellCountsFg = (fgActive || state.DlssgDetectedInterpolationCount() > 0) && xell_follows_dlssg() &&
                            xell != nullptr && xell->follows_frame_generation();

        // LatencyFleX 2 counts the presents of each game frame and limits the presented frames
        bool lfx2CountsFg = activeOutput == LowLatencyMode::LatencyFlex2;

        if (xefg_paced() || xellCountsFg || driverCountsFg || driverCountsGameDlssg || lfx2CountsFg)
        {
            // XeLL already counts the generated frames it's told about, the driver DLSSG's
        }
        else if (fgActive)
        {
            // At the Flip Meter's constant frame rate the presented frames are fixed, the limit is the game's frames'
            if (state.activeFgOutput != FGOutput::FlipMeter || FlipMeterFG_Dx12::TargetFps() <= 0.0f)
                interval *= fg->GetInterpolatedFrameCount() + 1;
        }
        else if (state.DlssgDetectedInterpolationCount() > 0)
        {
            interval *= state.DlssgDetectedInterpolationCount() + 1;
        }
        else if (activeInput == LowLatencyInput::AntiLag2 && reports_frame_generation(LowLatencyInput::AntiLag2))
        {
            // TODO: The game's FSR-FG as one generated frame, count AntiLag 2's interpolated presents for more
            interval *= 2;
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

        if (tech == nullptr)
            return false;

        // LatencyFleX 2's context is its Lfx2Device
        if (tech->get_mode() == LowLatencyMode::LatencyFlex2)
        {
            auto lfx2 = static_cast<Lfx2Device*>(tech->get_tech_context());
            return lfx2 != nullptr && lfx2->uses_vk_device((VkDevice) device);
        }

        return tech->get_tech_context() == device &&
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
