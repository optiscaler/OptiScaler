#include "pch.h"
#include "input_optill.h"

#include <State.h>
#include <hooks/Vulkan_Hooks.h>
#include <optill/OptiLL.h>

std::pair<IUnknown*, const InputContext&> InputOptiLL::GameDevice()
{
    static std::atomic<API> lastApi = API::NotSelected;
    auto& state = State::Instance();
    auto api = OptiLL::GameApi();

    // Stop() turns low latency off on the API it ran on, also when it stops because that isn't supported any more
    if (api == API::NotSelected)
        api = lastApi;
    else
        lastApi = api;

    if (api == API::Vulkan)
        return { (IUnknown*) VulkanHooks::GameDevice(), vkContext };

    if (api == API::DX11)
        return { state.currentD3D11Device, inputContext };

    return { state.currentD3D12Device, inputContext };
}

void InputOptiLL::Sleep(uint64_t frameId)
{
    auto [device, context] = GameDevice();

    if (device == nullptr)
        return;

    if (!sleepModeSent.exchange(true))
    {
        // No FPS limit of its own, OptiScaler's applies on top
        SleepMode sleepMode {};
        sleepMode.low_latency_enabled = true;
        sleepMode.use_markers_to_optimize = true;

        auto result = InputCommon::set_sleep_mode(context, device, &sleepMode);

        if (InputCommon::force_disabled())
            LOG_WARN("OptiLL: Force State is Force Disable, the output doesn't sleep");
        else
            LOG_INFO("OptiLL: low latency enabled, output: {}, result: {}",
                     magic_enum::enum_name(InputCommon::active_output()), magic_enum::enum_name(result));
    }

    InputCommon::sleep(context, device, (uint32_t) frameId);
}

void InputOptiLL::Stop()
{
    // Only after it was turned on
    if (!sleepModeSent.exchange(false))
        return;

    if (auto [device, context] = GameDevice(); device != nullptr)
    {
        SleepMode sleepMode {};
        InputCommon::set_sleep_mode(context, device, &sleepMode);
    }
}

void InputOptiLL::Marker(MarkerType type, uint64_t frameId)
{
    if (auto [device, context] = GameDevice(); device != nullptr)
        InputCommon::set_marker(context, device, { .frame_id = frameId, .marker_type = type });
}
