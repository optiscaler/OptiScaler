#include "pch.h"
#include "Plugin_Inputs.h"

#include <menu/menu_common.h>
#include <misc/CustomProviders.h>
#include <with_dx12/with_dx12.h>
#include <framegen/IFGFeature_Dx12.h>
#include <inputs/NVNGX_DLSS.h>
#include "NVNGX_Parameter.h"
#include "resource.h"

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
    PFN_OptiFgInput_Options options = nullptr;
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

bool CallOptions(PFN_OptiFgInput_Options fn, void* user, uint32_t* result)
{
    __try
    {
        *result = fn(user);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// The game's own upscaler input last evaluated through OptiScaler's NGX (GetTickCount64), for
// OptiFgPresent_GameUpscales. The plugin's upscaler goes through the same entry points: its calls are marked on their
// thread.
constexpr uint64_t GameUpscaleRecentMs = 1000;
std::atomic<uint64_t> _gameUpscaleMs { 0 };
thread_local bool _pluginUpscaling = false;
std::atomic<bool> _gameUpscaleLogged { false };

bool Selected() { return State::Instance().activeFgInput == FGInput::Plugin; }

// The input's upscaler (OptiFgAttach::upscale), below Apply
uint32_t UpscaleCall(void*, const OptiUpscale* upscale, OptiUpscaleInfo* info);
void UpscaleRelease(void*);
float UpscaleRatio(void*, uint32_t quality);
void ReleaseUpscalersLocked();

// Held only around the upscaler's NGX calls, never while the plugin is called. The plugin calls upscale from its Frame
// (under _mutex) and from the game's render thread (under its own lock, which its Frame takes too): it's taken last.
std::mutex _upscaleMutex;
std::atomic<ID3D12Device*> _upscaleDevice { nullptr }; // the FG device of the attachment, null outside Attach..Detach

// The FG output is held off at the next present, outside of _mutex
void Fault(const char* call)
{
    _faulted = true;
    _attached = false;
    // The plugin's upscaler isn't released, the GPU may still run its work
    _upscaleDevice = nullptr;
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
    functions.options = (PFN_OptiFgInput_Options) exports(OPTI_FGINPUT_OPTIONS);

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
    // An upscale from the game's render thread meanwhile is refused
    _upscaleDevice = nullptr;
    LOG_INFO("Plugin FG input: detached, reason {}", reason);

    const bool faulted = _faulted;

    if (_functions && !_faulted && !CallDetach(_functions->detach, _functions->userData, reason))
        Fault("Detach");

    // The plugin's Detach let go of everything on the GPU (the contract), its upscaler can go too
    if (!faulted)
    {
        std::scoped_lock lock(_upscaleMutex);
        ReleaseUpscalersLocked();
    }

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
    attach.upscaleContext = nullptr;
    attach.upscale = &UpscaleCall;
    attach.upscaleRelease = &UpscaleRelease;
    attach.upscaleRatio = &UpscaleRatio;
    attach.features =
        OptiFgFeature_GameUpscales | OptiFgFeature_OutputAtWindow | OptiFgFeature_WithoutFg | OptiFgFeature_Options;
    // Before the call: the plugin may upscale from its Attach on
    _upscaleDevice = device.Get();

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
        _upscaleDevice = nullptr;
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

    // The game's own upscaler runs through OptiScaler: the plugin leaves upscaling to it
    const uint64_t gameUpscaled = _gameUpscaleMs.load(std::memory_order_relaxed);
    if (gameUpscaled != 0 && GetTickCount64() - gameUpscaled < GameUpscaleRecentMs)
        present.flags |= OptiFgPresent_GameUpscales;

    if (State::Instance().pluginWithoutFg)
        present.flags |= OptiFgPresent_WithoutFg;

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
    // FGOutput none: XeFG's swapchain only presents the plugin's frames (dllmain), generation stays off
    const bool generate = given && (frame.flags & OptiFgFrame_Generate) != 0 && !State::Instance().pluginWithoutFg;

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

// The input's upscaler (OptiFgAttach::upscale) ----------------------------------------------------------------------
// The plugin's textures go through Opti's own NGX path, as the FFX input hands a game's FSR calls to the upscaler
// picked for D3D12. _upscaleMutex and _upscaleDevice are above Fault.

struct UpscaleKey
{
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    uint32_t createFlags = 0;
    uint32_t quality = 0;

    bool operator==(const UpscaleKey&) const = default;
};

struct RetiredUpscaler
{
    NVSDK_NGX_Handle* handle = nullptr;
    uint64_t freeAt = 0; // _upscaleCalls after which the GPU no longer runs its work
};

// An upscaler replaced by one of other sizes stays this many calls, fewer frames than that are in flight
constexpr uint64_t RetireCalls = 8;

ID3D12Device* _ngxDevice = nullptr; // NGX inited for it by this input
NVSDK_NGX_Parameter* _upscaleParams = nullptr;
NVSDK_NGX_Handle* _upscaleHandle = nullptr;
UpscaleKey _upscaleKey {};
std::vector<RetiredUpscaler> _retiredUpscalers;
uint64_t _upscaleCalls = 0;
std::string _upscaleLogged; // the upscaler last logged as running
std::string _upscaleWhy;    // the last reason logged for not running

void ReleaseHandle(NVSDK_NGX_Handle* handle)
{
    if (handle == nullptr)
        return;

    NVSDK_NGX_D3D12_ReleaseFeature(handle);
    delete handle;
}

// Under _upscaleMutex, once the GPU is through with every list the upscalers were recorded on
void ReleaseUpscalersLocked()
{
    for (auto& retired : _retiredUpscalers)
        ReleaseHandle(retired.handle);

    _retiredUpscalers.clear();
    ReleaseHandle(_upscaleHandle);
    _upscaleHandle = nullptr;
    _upscaleKey = {};
    _upscaleLogged.clear();
}

void CopyText(char* to, size_t count, const std::string& text)
{
    if (to == nullptr || count == 0)
        return;

    const size_t length = std::min(count - 1, text.size());
    std::memcpy(to, text.data(), length);
    to[length] = 0;
}

bool InfoCovers(const OptiUpscaleInfo* info) { return info != nullptr && info->size >= sizeof(OptiUpscaleInfo); }

uint32_t UpscaleRefused(OptiUpscaleInfo* info, uint32_t result, const std::string& why)
{
    if (InfoCovers(info))
        CopyText(info->why, sizeof(info->why), why);

    if (why != _upscaleWhy)
    {
        if (result == OptiUpscaleResult_Failed)
            LOG_WARN("Plugin upscaler: {}", why);
        else
            LOG_INFO("Plugin upscaler: {}", why);

        _upscaleWhy = why;
    }

    return result;
}

NVSDK_NGX_PerfQuality_Value PerfQuality(uint32_t quality)
{
    switch (quality)
    {
    case OptiUpscaleQuality_UltraQuality:
        return NVSDK_NGX_PerfQuality_Value_UltraQuality;
    case OptiUpscaleQuality_Quality:
        return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case OptiUpscaleQuality_Balanced:
        return NVSDK_NGX_PerfQuality_Value_Balanced;
    case OptiUpscaleQuality_Performance:
        return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case OptiUpscaleQuality_UltraPerformance:
        return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    default:
        return NVSDK_NGX_PerfQuality_Value_DLAA;
    }
}

uint32_t CreateFlags(uint32_t flags)
{
    // The motion vectors are always at render size
    uint32_t create = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;

    if (flags & OptiUpscale_InvertedDepth)
        create |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;

    if (flags & OptiUpscale_JitteredMV)
        create |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;

    if (flags & OptiUpscale_Hdr)
        create |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;

    if (flags & OptiUpscale_AutoExposure)
        create |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;

    return create;
}

// The upscaler that runs now, with its version
std::string RunningUpscaler()
{
    auto feature = State::Instance().currentFeature;

    if (feature == nullptr)
        return {};

    const auto version = feature->Version();
    return std::format("{} {}.{}.{}", feature->Name(), version.major, version.minor, version.patch);
}

// The plugin's textures go to the states NGX upscalers read and write them in, and back afterwards
struct UpscaleBarriers
{
    D3D12_RESOURCE_BARRIER barriers[5] {};
    UINT count = 0;

    void Add(const OptiFgTexture& texture, D3D12_RESOURCE_STATES wanted)
    {
        const auto state = (D3D12_RESOURCE_STATES) texture.state;

        if (texture.resource == nullptr || state == wanted || count >= std::size(barriers))
            return;

        auto& barrier = barriers[count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = (ID3D12Resource*) texture.resource;
        barrier.Transition.StateBefore = state;
        barrier.Transition.StateAfter = wanted;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }

    void Record(ID3D12GraphicsCommandList* cmdList, bool back)
    {
        if (count == 0)
            return;

        if (back)
        {
            for (UINT i = 0; i < count; i++)
                std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
        }

        cmdList->ResourceBarrier(count, barriers);
    }
};

uint32_t UpscaleCall(void*, const OptiUpscale* upscale, OptiUpscaleInfo* info)
{
    if (InfoCovers(info))
    {
        info->upscaler[0] = 0;
        info->why[0] = 0;
    }

    if (upscale == nullptr || upscale->size < sizeof(OptiUpscale))
        return UpscaleRefused(info, OptiUpscaleResult_Failed, "the plugin's OptiUpscale is too small");

    auto device = _upscaleDevice.load();

    if (device == nullptr || State::Instance().isShuttingDown)
        return UpscaleRefused(info, OptiUpscaleResult_Failed, "no FG swapchain attached");

    auto cmdList = (ID3D12GraphicsCommandList*) upscale->commandList;
    const auto& u = *upscale;

    if (cmdList == nullptr || u.color.resource == nullptr || u.depth.resource == nullptr ||
        u.motion.resource == nullptr || u.output.resource == nullptr)
    {
        return UpscaleRefused(info, OptiUpscaleResult_Failed, "a texture is missing");
    }

    if (u.renderWidth == 0 || u.renderHeight == 0 || u.renderWidth > u.output.width ||
        u.renderHeight > u.output.height || u.depth.width < u.renderWidth || u.depth.height < u.renderHeight ||
        u.motion.width < u.renderWidth || u.motion.height < u.renderHeight)
    {
        return UpscaleRefused(info, OptiUpscaleResult_Failed,
                              std::format("render {}x{} doesn't fit depth {}x{}, motion {}x{} or output {}x{}",
                                          u.renderWidth, u.renderHeight, u.depth.width, u.depth.height, u.motion.width,
                                          u.motion.height, u.output.width, u.output.height));
    }

    std::scoped_lock lock(_upscaleMutex);
    auto& state = State::Instance();
    _upscaleCalls++;

    std::erase_if(_retiredUpscalers,
                  [](const RetiredUpscaler& retired)
                  {
                      if (retired.freeAt > _upscaleCalls)
                          return false;

                      ReleaseHandle(retired.handle);
                      return true;
                  });

    // On the FG device, OptiScaler's own for a D3D11 game
    if (!state.nvngxDx12Inited || _ngxDevice != device)
    {
        NVSDK_NGX_FeatureCommonInfo fcInfo {};
        auto exePath = Util::ExePath().remove_filename();
        auto result =
            NVNGXDx12InputInit(OPTI_GUID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, OPTI_VERSION, exePath.c_str(), device, &fcInfo,
                               state.NVNGX_Version == 0 ? NVSDK_NGX_Version_API : state.NVNGX_Version);

        if (result != NVSDK_NGX_Result_Success)
            return UpscaleRefused(info, OptiUpscaleResult_Failed, std::format("NGX init failed: {:X}", (UINT) result));

        _ngxDevice = device;
    }

    if (_upscaleParams == nullptr &&
        NVSDK_NGX_D3D12_GetCapabilityParameters(&_upscaleParams) != NVSDK_NGX_Result_Success)
    {
        _upscaleParams = nullptr;
        return UpscaleRefused(info, OptiUpscaleResult_Failed, "no NGX parameters");
    }

    auto params = _upscaleParams;
    const UpscaleKey key { u.renderWidth,   u.renderHeight,       u.output.width,
                           u.output.height, CreateFlags(u.flags), u.quality };

    if (_upscaleHandle != nullptr && !(key == _upscaleKey))
    {
        LOG_INFO("Plugin upscaler: render {}x{} -> {}x{}, quality {}, flags {:X} now, making a new upscaler",
                 key.renderWidth, key.renderHeight, key.outputWidth, key.outputHeight, key.quality, key.createFlags);
        _retiredUpscalers.push_back({ _upscaleHandle, _upscaleCalls + RetireCalls });
        _upscaleHandle = nullptr;
    }

    if (_upscaleHandle == nullptr)
    {
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, key.createFlags);
        params->Set(NVSDK_NGX_Parameter_Width, key.renderWidth);
        params->Set(NVSDK_NGX_Parameter_Height, key.renderHeight);
        params->Set(NVSDK_NGX_Parameter_OutWidth, key.outputWidth);
        params->Set(NVSDK_NGX_Parameter_OutHeight, key.outputHeight);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue, PerfQuality(key.quality));
        params->Set("FSR.upscaleSize.width", key.outputWidth);
        params->Set("FSR.upscaleSize.height", key.outputHeight);
        params->Set("FSR.maxRenderSize.width", key.renderWidth);
        params->Set("FSR.maxRenderSize.height", key.renderHeight);
        params->Set("FSR.maxUpscaleSize.width", key.outputWidth);
        params->Set("FSR.maxUpscaleSize.height", key.outputHeight);
        params->Set("OptiScaler.PadToMaxUpscaleSize", 0);
        params->Set("OptiScaler.PadExactUpscaleSize", 0);

        NVSDK_NGX_Handle* handle = nullptr;
        auto result = NVSDK_NGX_D3D12_CreateFeature(cmdList, NVSDK_NGX_Feature_SuperSampling, params, &handle);

        if (result != NVSDK_NGX_Result_Success || handle == nullptr)
        {
            return UpscaleRefused(info, OptiUpscaleResult_Failed,
                                  std::format("can't make the upscaler: {:X}", (UINT) result));
        }

        _upscaleHandle = handle;
        _upscaleKey = key;
        LOG_INFO("Plugin upscaler made: render {}x{} -> {}x{}, quality {}, flags {:X}", key.renderWidth,
                 key.renderHeight, key.outputWidth, key.outputHeight, key.quality, key.createFlags);
    }

    // As the FFX input sets a dispatch's
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, u.jitterX);
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, u.jitterY);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_X, u.motionScaleX);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, u.motionScaleY);
    params->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, u.preExposure > 0.0f ? u.preExposure : 1.0f);
    params->Set(NVSDK_NGX_Parameter_Reset, (u.flags & OptiUpscale_Reset) != 0 ? 1 : 0);
    params->Set(NVSDK_NGX_Parameter_Width, u.renderWidth);
    params->Set(NVSDK_NGX_Parameter_Height, u.renderHeight);
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, u.renderWidth);
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, u.renderHeight);
    params->Set(NVSDK_NGX_Parameter_Color, (ID3D12Resource*) u.color.resource);
    params->Set(NVSDK_NGX_Parameter_Depth, (ID3D12Resource*) u.depth.resource);
    params->Set(NVSDK_NGX_Parameter_MotionVectors, (ID3D12Resource*) u.motion.resource);
    params->Set(NVSDK_NGX_Parameter_Output, (ID3D12Resource*) u.output.resource);
    params->Set(NVSDK_NGX_Parameter_ExposureTexture, (ID3D12Resource*) u.exposure.resource);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, (ID3D12Resource*) nullptr);
    params->Set("FSR.transparencyAndComposition", (ID3D12Resource*) nullptr);
    params->Set("FSR.reactive", (ID3D12Resource*) nullptr);
    params->Set("FSR.cameraNear", u.cameraNear);
    params->Set("FSR.cameraFar", u.cameraFar);
    params->Set("FSR.cameraFovAngleVertical", u.cameraVerticalFov);
    params->Set("FSR.frameTimeDelta", u.frameTimeMs);
    params->Set("FSR.upscaleSize.width", u.output.width);
    params->Set("FSR.upscaleSize.height", u.output.height);
    // The menu's sharpness applies, as for a game that sends none
    params->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);

    state.setInputApiName = ApiUpscalerInput::Plugin_DX12;

    // Evaluate returns success without running while a backend is made or changed: the feature's frame count says
    const auto before = state.currentFeature;
    const long beforeCount = before != nullptr ? before->FrameCount() : 0;

    UpscaleBarriers barriers;
    barriers.Add(u.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barriers.Add(u.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barriers.Add(u.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barriers.Add(u.exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barriers.Add(u.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barriers.Record(cmdList, false);

    // Not the game's upscaler (NoteGameUpscale)
    _pluginUpscaling = true;
    auto result = NVSDK_NGX_D3D12_EvaluateFeature(cmdList, _upscaleHandle, params, nullptr);
    _pluginUpscaling = false;

    barriers.Record(cmdList, true);

    const auto after = state.currentFeature;
    const bool evaluated = result == NVSDK_NGX_Result_Success && after != nullptr &&
                           (after != before ? after->FrameCount() > 0 : after->FrameCount() > beforeCount);
    const auto name = RunningUpscaler();

    if (InfoCovers(info))
        CopyText(info->upscaler, sizeof(info->upscaler), name);

    if (result != NVSDK_NGX_Result_Success)
        return UpscaleRefused(info, OptiUpscaleResult_Failed, std::format("{} failed: {:X}", name, (UINT) result));

    if (!evaluated)
        return UpscaleRefused(info, OptiUpscaleResult_Skipped, "not this frame, the upscaler is being made or changed");

    if (name != _upscaleLogged)
    {
        LOG_INFO("Plugin upscaler: {} upscales {}x{} -> {}x{}", name, u.renderWidth, u.renderHeight, u.output.width,
                 u.output.height);
        _upscaleLogged = name;
    }

    _upscaleWhy.clear();
    return OptiUpscaleResult_Evaluated;
}

void UpscaleRelease(void*)
{
    std::scoped_lock lock(_upscaleMutex);

    if (_upscaleHandle != nullptr || !_retiredUpscalers.empty())
        LOG_INFO("Plugin upscaler released after {} calls", _upscaleCalls);

    ReleaseUpscalersLocked();
}

// The ratio the menu asks for, as the FFX inputs answer a game's render size query: the upscale ratio override first,
// then the quality ratio overrides, else the quality's own ratio. Settings only, no lock.
float UpscaleRatio(void*, uint32_t quality)
{
    auto config = Config::Instance();
    const float limit = config->ExtendedLimits.value_or_default() ? 0.1f : 1.0f;

    if (config->UpscaleRatioOverrideEnabled.value_or_default() &&
        config->UpscaleRatioOverrideValue.value_or_default() >= limit)
        return config->UpscaleRatioOverrideValue.value_or_default();

    float usual = 0.0f;
    std::optional<float> overridden;

    switch (quality)
    {
    case OptiUpscaleQuality_Native:
        usual = 1.0f;
        overridden = config->QualityRatio_DLAA.value_or_default();
        break;
    case OptiUpscaleQuality_UltraQuality:
        usual = 1.3f;
        overridden = config->QualityRatio_UltraQuality.value_or_default();
        break;
    case OptiUpscaleQuality_Quality:
        usual = 1.5f;
        overridden = config->QualityRatio_Quality.value_or_default();
        break;
    case OptiUpscaleQuality_Balanced:
        usual = 1.7f;
        overridden = config->QualityRatio_Balanced.value_or_default();
        break;
    case OptiUpscaleQuality_Performance:
        usual = 2.0f;
        overridden = config->QualityRatio_Performance.value_or_default();
        break;
    case OptiUpscaleQuality_UltraPerformance:
        usual = 3.0f;
        overridden = config->QualityRatio_UltraPerformance.value_or_default();
        break;
    default:
        return 0.0f;
    }

    if (config->QualityRatioOverrideEnabled.value_or_default() && overridden.has_value() && *overridden >= limit)
        return *overridden;

    return usual;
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

ID3D12CommandQueue* PluginInputs::Queue()
{
    std::scoped_lock lock(_mutex);
    return _attached && !_faulted ? _queue : nullptr;
}

uint32_t PluginInputs::Options()
{
    if (!Selected())
        return 0;

    std::scoped_lock lock(_mutex);
    auto functions = Resolve();

    if (functions == nullptr || functions->options == nullptr)
        return 0;

    uint32_t options = 0;

    if (!CallOptions(functions->options, functions->userData, &options))
    {
        Fault("Options");
        return 0;
    }

    return options;
}

bool PluginInputs::OutputAtWindow(HWND hwnd, UINT& width, UINT& height)
{
    if (hwnd == nullptr || width == 0 || height == 0 || (Options() & OptiFgOption_OutputAtWindow) == 0)
        return false;

    RECT client {};
    if (!GetClientRect(hwnd, &client) || client.right <= client.left || client.bottom <= client.top)
        return false;

    const UINT clientWidth = static_cast<UINT>(client.right - client.left);
    const UINT clientHeight = static_cast<UINT>(client.bottom - client.top);

    // Larger in both, and not the same size: the game renders below its window
    if (clientWidth < width || clientHeight < height || (clientWidth == width && clientHeight == height))
        return false;

    LOG_INFO("Plugin FG input: the game asks for {}x{} in a {}x{} window, the FG swapchain keeps the window's size",
             width, height, clientWidth, clientHeight);
    width = clientWidth;
    height = clientHeight;
    return true;
}

void PluginInputs::NoteGameUpscale()
{
    if (_pluginUpscaling)
        return;

    _gameUpscaleMs.store(GetTickCount64(), std::memory_order_relaxed);

    if (Selected() && !_gameUpscaleLogged.exchange(true))
        LOG_INFO("Plugin FG input: the game's own upscaler input runs through OptiScaler, the plugin is told to leave "
                 "upscaling to it");
}
