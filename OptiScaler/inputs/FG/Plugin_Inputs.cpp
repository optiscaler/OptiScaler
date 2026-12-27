#include "pch.h"
#include "Plugin_Inputs.h"

#include <menu/menu_common.h>
#include <misc/CustomProviders.h>
#include <with_dx12/with_dx12.h>
#include <framegen/IFGFeature_Dx12.h>

#include <magic_enum.hpp>
#include <wrl/client.h>

namespace
{
struct Functions
{
    std::string name;
    void* userData = nullptr;
    PFN_OptiFgInput_Available available = nullptr;
    PFN_OptiFgInput_Attach attach = nullptr;
    PFN_OptiFgInput_FrameEnd frameEnd = nullptr;
    PFN_OptiFgInput_Frame frame = nullptr;
    PFN_OptiFgInput_Presented presented = nullptr;
    PFN_OptiFgInput_Resize resize = nullptr;
    PFN_OptiFgInput_Detach detach = nullptr;
};

// The plugin's calls are made under it, so a release on another thread waits for a frame in progress
std::recursive_mutex _mutex;
bool _resolved = false;
std::optional<Functions> _functions;
std::string _why;
bool _faulted = false; // The plugin crashed in one of its calls, the input stays off
thread_local int _dx11Scope = 0;

bool _attached = false;
IDXGISwapChain* _swapChain = nullptr;        // The FG swapchain attached to, not owned
IDXGISwapChain* _refusedSwapChain = nullptr; // Attach refused for it, not owned
uint32_t _api = OptiFgApi_Dx12;
ID3D12Device* _device = nullptr;      // Not owned, lives as long as the FG output
ID3D12CommandQueue* _queue = nullptr; // Not owned
UINT _width = 0;
UINT _height = 0;
DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
uint64_t _presentId = 0;
OptiFgPresent _present {}; // Of the present in progress, for Presented
bool _presentOpen = false;

// Plugin code is called through these, a crash in it turns the input off instead of ending the game
bool CallAvailable(PFN_OptiFgInput_Available fn, void* user, uint32_t api, char* why, size_t whySize, bool* result)
{
    __try
    {
        *result = fn(user, api, why, whySize);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CallAttach(PFN_OptiFgInput_Attach fn, void* user, const OptiFgAttach* attach, bool* result)
{
    __try
    {
        *result = fn(user, attach);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CallFrame(PFN_OptiFgInput_Frame fn, void* user, const OptiFgPresent* present, OptiFgFrame* frame, bool* result)
{
    __try
    {
        *result = fn(user, present, frame);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CallPresent(PFN_OptiFgInput_FrameEnd fn, void* user, const OptiFgPresent* present)
{
    __try
    {
        fn(user, present);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CallPresented(PFN_OptiFgInput_Presented fn, void* user, const OptiFgPresent* present, int32_t result)
{
    __try
    {
        fn(user, present, result);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CallResize(PFN_OptiFgInput_Resize fn, void* user, uint32_t width, uint32_t height, uint32_t format, bool done,
                int32_t result)
{
    __try
    {
        fn(user, width, height, format, done, result);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CallDetach(PFN_OptiFgInput_Detach fn, void* user, uint32_t reason)
{
    __try
    {
        fn(user, reason);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool Selected() { return State::Instance().activeFgInput == FGInput::Plugin; }

// The FG output is held off at the next present, outside of _mutex
void Fault(const char* call)
{
    _faulted = true;
    _attached = false;
    _why = std::format("{} crashed in {}, the plugin FG input is off", _functions ? _functions->name : "", call);
    LOG_ERROR("Plugin FG input: {}", _why);
}

// The selected provider's functions, looked up once
const Functions* Resolve()
{
    if (_resolved)
        return _functions && !_faulted ? &*_functions : nullptr;

    _resolved = true;
    auto name = Config::Instance()->CustomFGInput.value_or("");

    if (name.empty())
    {
        auto names = CustomProviders::List(CustomProviders::Kind::FgInput);
        if (!names.empty())
            name = names[0];
    }

    if (name.empty())
    {
        _why = "No plugin FG input is registered";
        LOG_WARN("Plugin FG input: {}", _why);
        return nullptr;
    }

    if (!CustomProviders::Has(name, CustomProviders::Kind::FgInput))
    {
        _why = std::format("No plugin FG input named {}", name);
        LOG_WARN("Plugin FG input: {}", _why);
        return nullptr;
    }

    auto exports = CustomProviders::Load(name, CustomProviders::Kind::FgInput);

    if (!exports)
    {
        _why = std::format("Can't load the plugin FG input {}", name);
        LOG_ERROR("Plugin FG input: {}", _why);
        return nullptr;
    }

    Functions functions {};
    functions.name = name;
    functions.userData = exports.userData;
    functions.available = (PFN_OptiFgInput_Available) exports(OPTI_FGINPUT_AVAILABLE);
    functions.attach = (PFN_OptiFgInput_Attach) exports(OPTI_FGINPUT_ATTACH);
    functions.frameEnd = (PFN_OptiFgInput_FrameEnd) exports(OPTI_FGINPUT_FRAME_END);
    functions.frame = (PFN_OptiFgInput_Frame) exports(OPTI_FGINPUT_FRAME);
    functions.presented = (PFN_OptiFgInput_Presented) exports(OPTI_FGINPUT_PRESENTED);
    functions.resize = (PFN_OptiFgInput_Resize) exports(OPTI_FGINPUT_RESIZE);
    functions.detach = (PFN_OptiFgInput_Detach) exports(OPTI_FGINPUT_DETACH);

    if (functions.attach == nullptr || functions.frame == nullptr || functions.detach == nullptr)
    {
        _why = std::format("The plugin FG input {} lacks Attach, Frame or Detach", name);
        LOG_ERROR("Plugin FG input: {}", _why);
        return nullptr;
    }

    _functions = functions;
    LOG_INFO("Plugin FG input: {}", name);
    return &*_functions;
}

void DetachLocked(uint32_t reason)
{
    if (!_attached)
        return;

    _attached = false;
    _presentOpen = false;
    LOG_INFO("Plugin FG input: detached, reason {}", reason);

    if (_functions && !_faulted && !CallDetach(_functions->detach, _functions->userData, reason))
        Fault("Detach");

    _swapChain = nullptr;
    _device = nullptr;
    _queue = nullptr;
}

bool AttachLocked(IDXGISwapChain* fgSwapChain, IFGFeature_Dx12* fg, const Functions& functions)
{
    auto& state = State::Instance();
    auto queue = fg->GetCommandQueue();

    if (queue == nullptr)
        return false;

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device)
        return false;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(fgSwapChain->GetDesc(&desc)))
        return false;

    OptiFgAttach attach {};
    attach.size = sizeof(attach);
    attach.api = state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 ? OptiFgApi_Dx11 : OptiFgApi_Dx12;
    attach.d3d12Device = device.Get();
    attach.d3d12Queue = queue;
    attach.window = desc.OutputWindow;
    attach.width = desc.BufferDesc.Width;
    attach.height = desc.BufferDesc.Height;
    attach.format = desc.BufferDesc.Format;
    attach.output = (uint32_t) state.activeFgOutput;
    // OptiScaler's wrapper the game presents with (the D3D11 one for a D3D11 game)
    attach.swapChain = state.currentSwapchain != nullptr ? state.currentSwapchain : fgSwapChain;

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;

    if (attach.api == OptiFgApi_Dx11)
    {
        if (state.currentD3D11Device == nullptr)
            return false;

        state.currentD3D11Device->GetImmediateContext(context.GetAddressOf());
        attach.d3d11Device = state.currentD3D11Device;
        attach.d3d11Context = context.Get();
    }

    bool accepted = false;
    if (!CallAttach(functions.attach, functions.userData, &attach, &accepted))
    {
        Fault("Attach");
        return false;
    }

    if (!accepted)
    {
        LOG_WARN("Plugin FG input: {} refused the swapchain ({}x{}, {})", functions.name, attach.width, attach.height,
                 attach.api == OptiFgApi_Dx11 ? "D3D11" : "D3D12");
        return false;
    }

    _attached = true;
    _swapChain = fgSwapChain;
    _api = attach.api;
    _device = device.Get();
    _queue = queue;
    _width = attach.width;
    _height = attach.height;
    _format = desc.BufferDesc.Format;
    _presentId = 0;
    _presentOpen = false;

    LOG_INFO("Plugin FG input: {} attached ({}x{}, {}, output {})", functions.name, attach.width, attach.height,
             attach.api == OptiFgApi_Dx11 ? "D3D11" : "D3D12", magic_enum::enum_name(state.activeFgOutput));
    return true;
}

OptiFgPresent MakePresent(IFGFeature_Dx12* fg, ID3D12Resource* backBuffer, uint64_t presentId)
{
    OptiFgPresent present {};
    present.size = sizeof(present);
    const bool generating = fg != nullptr && fg->IsActive() && !fg->IsPaused();
    present.flags =
        (generating ? OptiFgPresent_Generating : 0u) | (MenuCommon::IsVisible() ? OptiFgPresent_MenuOpen : 0u);
    present.presentId = presentId;
    present.d3d12Queue = _queue;
    present.backBuffer = backBuffer;
    present.backBufferState = D3D12_RESOURCE_STATE_PRESENT;
    present.framesPerPresent = generating ? fg->GetInterpolatedFrameCount() + 1 : 1;
    present.frameTimeMs = State::Instance().lastFGFrameTime;
    return present;
}

bool Hdr(DXGI_FORMAT format) { return format == DXGI_FORMAT_R16G16B16A16_FLOAT || State::Instance().hdrOutputActive; }

// What Apply needs of the attachment, taken under _mutex
struct Target
{
    ID3D12Device* device = nullptr;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// The plugin's frame into the FG output, as the other inputs hand theirs over. Called without _mutex: the FG output
// takes its own mutex here, and a resize holds that one while it calls the plugin.
void Apply(IFGFeature_Dx12* fg, const OptiFgFrame& frame, const Target& target)
{
    const bool given = frame.depth.resource != nullptr && frame.motion.resource != nullptr && target.device != nullptr;
    const bool generate = given && (frame.flags & OptiFgFrame_Generate) != 0;

    if (given)
    {
        FG_Constants constants {};
        constants.displayWidth = target.width;
        constants.displayHeight = target.height;
        constants.flags.set(FG_Flags::InvertedDepth, (frame.flags & OptiFgFrame_InvertedDepth) != 0);
        constants.flags.set(FG_Flags::JitteredMVs, (frame.flags & OptiFgFrame_JitteredMV) != 0);
        constants.flags.set(FG_Flags::Hdr, Hdr(target.format));
        constants.flags.set(FG_Flags::Async, Config::Instance()->FGAsync.value_or_default());
        // Motion vectors at the depth's size are render resolution ones, also when that is the display size

        // XeFG takes these from the config when its swapchain is made, which is before the first frame. As with the
        // DLSSG input, a difference is stored for the next start, and the menu asks for a restart meanwhile.
        auto config = Config::Instance();
        const bool inverted = constants.flags[FG_Flags::InvertedDepth];
        const bool jittered = constants.flags[FG_Flags::JitteredMVs];

        if (config->FGXeFGDepthInverted.value_or_default() != inverted ||
            config->FGXeFGJitteredMV.value_or_default() != jittered || config->FGXeFGHighResMV.value_or_default())
        {
            config->FGXeFGDepthInverted = inverted;
            config->FGXeFGJitteredMV = jittered;
            config->FGXeFGHighResMV = false;
            LOG_INFO(
                "Plugin FG input: XeFG DepthInverted {}, JitteredMV {}, HighResMV false, stored for the next start",
                inverted, jittered);
            config->SaveXeFG();
        }

        fg->EvaluateState(target.device, constants);
    }

    // While the plugin wants frames generated each present is a frame of the FG output, active or not, as with the
    // other inputs: the pause after the FG context is made (UpdateTarget) counts down in frames.
    UINT64 frameNumber = 0;
    if (generate)
        frameNumber = fg->StartNewFrame();

    const int index = fg->GetIndex();

    // Follow the plugin's choice, like the XeFG input follows the game's
    if (generate && Config::Instance()->IsFGEnabled() && !fg->IsActive() && !fg->IsPaused())
    {
        fg->Activate();
        fg->ResetCounters();
        LOG_INFO("Plugin FG input: FG on at frame {}, active: {}", frameNumber, fg->IsActive());
    }
    else if (!generate && fg->IsActive())
    {
        fg->Disable();
        fg->ResetCounters();
        LOG_INFO("Plugin FG input: FG held off, {}", given ? "the plugin asks for no frames" : "no inputs");
    }

    if (!generate || !fg->IsActive() || fg->IsPaused())
        return;

    // Like the upscaler input: near and far swapped for inverted depth
    const bool inverted = (frame.flags & OptiFgFrame_InvertedDepth) != 0;
    fg->SetCameraValues(inverted ? frame.cameraFar : frame.cameraNear, inverted ? frame.cameraNear : frame.cameraFar,
                        frame.cameraVerticalFov, frame.cameraAspect, 0.0f, index);
    fg->SetFrameTimeDelta(State::Instance().lastFGFrameTime, index);
    fg->SetMVScale(frame.motionScaleX, frame.motionScaleY, index);
    fg->SetJitter(frame.jitterX, frame.jitterY, index);
    fg->SetReset((frame.flags & OptiFgFrame_Reset) != 0 ? 1 : 0, index);
    fg->SetInterpolationRect(target.width, target.height, index);

    if (frame.flags & OptiFgFrame_CameraMotion)
        fg->SetCameraMotion(frame.clipToPrevClip, frame.prevClipToClip, index);

    if (frame.flags & OptiFgFrame_Projection)
        fg->SetProjection(frame.viewToClip, frame.clipToView, index);

    // Copied on OptiScaler's list, which runs on the same queue after the plugin's own work
    auto cmdList = fg->GetUICommandList(index);

    if (cmdList == nullptr)
    {
        LOG_ERROR("Plugin FG input: no command list for frame {}", frameNumber);
        return;
    }

    const auto setResource = [&](FG_ResourceType type, const OptiFgTexture& texture)
    {
        Dx12Resource resource {};
        resource.type = type;
        resource.resource = (ID3D12Resource*) texture.resource;
        resource.width = texture.width;
        resource.height = texture.height;
        resource.state = (D3D12_RESOURCE_STATES) texture.state;
        resource.cmdList = cmdList;
        resource.validity = FG_ResourceValidity::ValidNow;
        resource.frameIndex = index;
        fg->SetResource(&resource);
    };

    setResource(FG_ResourceType::Depth, frame.depth);
    setResource(FG_ResourceType::Velocity, frame.motion);

    // This present shows the frame just tagged
    fg->SetPresentFrame(frameNumber);
}
} // namespace

PluginInputs::Dx11Scope::Dx11Scope() { _dx11Scope++; }
PluginInputs::Dx11Scope::~Dx11Scope() { _dx11Scope--; }
bool PluginInputs::CreatingDx11() { return _dx11Scope > 0; }

bool PluginInputs::Available(uint32_t api)
{
    if (!Selected())
        return true;

    std::scoped_lock lock(_mutex);
    auto functions = Resolve();

    if (functions == nullptr)
        return false;

    if (functions->available == nullptr)
        return true;

    char why[256] {};
    bool result = false;

    if (!CallAvailable(functions->available, functions->userData, api, why, sizeof(why), &result))
    {
        Fault("Available");
        return false;
    }

    why[sizeof(why) - 1] = 0;

    if (!result)
    {
        _why = why[0] != 0 ? std::string(why) : std::format("{} can't serve this game", functions->name);
        LOG_WARN("Plugin FG input: {} ({})", _why, api == OptiFgApi_Dx11 ? "D3D11" : "D3D12");
    }
    else
    {
        _why.clear();
    }

    return result;
}

bool PluginInputs::InteropWanted()
{
    return Selected() && State::Instance().activeFgOutput != FGOutput::NoFG && Available(OptiFgApi_Dx11);
}

void PluginInputs::FrameEnd()
{
    if (!Selected())
        return;

    std::scoped_lock lock(_mutex);

    if (!_attached || _api != OptiFgApi_Dx11 || !_functions || _faulted || _functions->frameEnd == nullptr)
        return;

    auto present = MakePresent(State::Instance().currentFG, nullptr, _presentId + 1);
    if (!CallPresent(_functions->frameEnd, _functions->userData, &present))
        Fault("FrameEnd");
}

void PluginInputs::Frame(IDXGISwapChain* fgSwapChain)
{
    auto& state = State::Instance();

    if (!Selected() || state.isShuttingDown || fgSwapChain == nullptr)
        return;

    auto fg = state.currentFG;
    if (fg == nullptr)
        return;

    OptiFgFrame frame {};
    Target target {};
    bool held = false; // Attached or faulted: Apply runs, to tag the frame or hold FG off

    {
        std::scoped_lock lock(_mutex);
        auto functions = Resolve();
        held = _faulted;

        // Another FG swapchain presents: the one attached to is gone
        if (functions != nullptr && _attached && _swapChain != fgSwapChain)
            DetachLocked(OptiFgDetach_SwapchainReleased);

        if (functions != nullptr && !_attached && _refusedSwapChain != fgSwapChain)
        {
            if (AttachLocked(fgSwapChain, fg, *functions))
                _refusedSwapChain = nullptr;
            else if (!_faulted)
                _refusedSwapChain = fgSwapChain;
        }

        if (functions != nullptr && _attached)
        {
            // The FG output's queue can change with a new FG context
            if (auto queue = fg->GetCommandQueue(); queue != nullptr)
                _queue = queue;

            Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain3;
            Microsoft::WRL::ComPtr<ID3D12Resource> backBuffer;

            if (SUCCEEDED(fgSwapChain->QueryInterface(IID_PPV_ARGS(swapChain3.GetAddressOf()))))
                swapChain3->GetBuffer(swapChain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(backBuffer.GetAddressOf()));

            if (backBuffer)
            {
                auto desc = backBuffer->GetDesc();
                _width = (UINT) desc.Width;
                _height = desc.Height;
                _format = desc.Format;
            }

            _present = MakePresent(fg, backBuffer.Get(), ++_presentId);
            _presentOpen = true;

            frame.size = sizeof(frame);
            bool given = false;

            if (!CallFrame(functions->frame, functions->userData, &_present, &frame, &given))
                Fault("Frame");

            if (_faulted)
                frame = OptiFgFrame {};

            target = { _device, _width, _height, _format };
            // False: nothing for this present, the FG output stays as it is
            held = given || _faulted;
        }
    }

    if (held)
        Apply(fg, frame, target);
}

void PluginInputs::Presented(HRESULT result)
{
    if (!Selected())
        return;

    std::scoped_lock lock(_mutex);

    if (!_attached || !_presentOpen || !_functions || _faulted)
        return;

    _presentOpen = false;

    if (_functions->presented != nullptr &&
        !CallPresented(_functions->presented, _functions->userData, &_present, (int32_t) result))
    {
        Fault("Presented");
    }
}

void PluginInputs::Resize(UINT width, UINT height, DXGI_FORMAT format, bool done, HRESULT result)
{
    if (!Selected())
        return;

    std::scoped_lock lock(_mutex);

    if (!_attached || !_functions || _faulted || _functions->resize == nullptr)
        return;

    if (!CallResize(_functions->resize, _functions->userData, width, height, (uint32_t) format, done, (int32_t) result))
        Fault("Resize");
}

void PluginInputs::Detach(uint32_t reason)
{
    if (!Selected())
        return;

    std::scoped_lock lock(_mutex);
    DetachLocked(reason);
    _refusedSwapChain = nullptr;
}

std::string PluginInputs::Why()
{
    std::scoped_lock lock(_mutex);
    return _why;
}
