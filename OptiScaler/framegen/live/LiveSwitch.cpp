#include "pch.h"
#include "LiveSwitch.h"
#include "LiveSwapChain.h"

#include <Config.h>
#include <Util.h>

#include <framegen/IFGFeature_Dx12.h>
#include <framegen/nvngx/Nvngx_Custom.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <hooks/FG_Hooks.h>
#include <hudfix/Hudfix_Dx11.h>
#include <hudfix/Hudfix_Dx12.h>
#include <imgui/ImGuiNotify.hpp>
#include <inputs/FG/Upscaler_Inputs_Dx12.h>
#include <low_latency/input/input_common.h>

#include <magic_enum.hpp>

#include <mutex>
#include <optional>

namespace
{
// Presents with generation held off before the old swapchain goes. The generated frames on their way are out after a
// few. Streamline frees DLSSG's memory in the presents after it was turned off: without them the next output runs
// next to it, and a full graphics memory costs most of the frame rate.
constexpr int PresentsBeforeSwitch = 4;
constexpr int PresentsBeforeDlssgGoes = 12;
constexpr int PresentsBeforeInput = 2;

// A setting has to stay different this long before the output is made again for it, inputs start with a few odd frames
constexpr int PresentsUntilRebuild = 60;

// DXGI can take a moment to let go of the window
constexpr int CreationTries = 5;
constexpr DWORD CreationRetryMs = 50;

// Presents a newly picked input has to bring the output to life before the user hears that nothing comes from the game
constexpr int PresentsUntilQuiet = 300;

// With nothing to present with the switch back is tried again after this many presents
constexpr int PresentsBetweenRecoveries = 120;

struct Target
{
    FGInput input = FGInput::NoFG;
    FGOutput output = FGOutput::NoFG;
    bool rebuild = false;
    std::string reason;
};

struct Rollback
{
    FGInput input;
    FGOutput output;
    std::string reason;
};

bool enabled = false;
bool tracksHudless = false;
FGInput startInput = FGInput::NoFG;

// The menu asks, the presenting thread does it
std::mutex requestMutex;
std::optional<Target> requested;
std::optional<Rollback> rollback;
std::atomic<bool> pending = false;
std::atomic<bool> holding = false;

// As picked. State's active output differs for an output that isn't there.
std::atomic<FGInput> pickedInput = FGInput::NoFG;
std::atomic<FGOutput> pickedOutput = FGOutput::NoFG;

// The game's swapchain, or the one kept for it. Only changed by the thread that creates, releases or presents it.
std::atomic<LiveSwapChain*> current = nullptr;

// Presenting thread only
Target target;
int presentsLeft = 0;
bool wasGenerating = false;
int differentPresents = 0;
int recoveryPresents = 0;
int quietPresents = -1; // Not counting
std::string rebuiltFor;

thread_local int dx11Scopes = 0;

const char* OutputName(FGOutput output)
{
    switch (output)
    {
    case FGOutput::NoFG:
        return "None";
    case FGOutput::FSRFG:
        return "FSR FG";
    case FGOutput::DLSSG:
        return "DLSSG";
    case FGOutput::XeFG:
        return "XeFG";
    case FGOutput::Reprojection:
        return "Reprojection";
    default:
        return "Flip Meter";
    }
}

std::string Describe(FGInput input, FGOutput output)
{
    return std::format("{} -> {}", magic_enum::enum_name(input), magic_enum::enum_name(output));
}

void Notify(ImGuiToastType type, const std::string& text)
{
    ImGuiToast notification { type, 10000 };
    notification.setTitle("Frame Generation");
    notification.setContent("%s", text.c_str());
    ImGui::InsertNotification(notification);
}

// The output that presents for a pick
FGOutput Resolve(FGInput input, FGOutput output)
{
    return input == FGInput::NoFG || input == FGInput::NvngxFG ? FGOutput::NoFG : output;
}

void SetActive(FGInput input, FGOutput output)
{
    auto& state = State::Instance();
    auto config = Config::Instance();

    state.activeFgInput = input;
    state.activeFgOutput = output;
    state.activeFsrFgProvider = config->FSRFGProvider.value_or("");

    // Its provider is picked when Streamline first asks for one, and stays the active one from then on
    if (!Nvngx_FG::Started())
    {
        const bool managed = output == FGOutput::DLSSG;
        state.activeFgNvngx = managed ? config->FGNvngxReplacement.value_or_default() : FGNvngxReplacement::None;
        state.activeFgNvngxCustom = managed ? state.fgNvngxCustom : std::string();
    }
}

void ResetHudless()
{
    auto& state = State::Instance();
    state.clearCapturedHudlesses = true;
    state.fgResetCapturedResources = true;
    state.fgOnlyUseCapturedResources = false;
    Hudfix_Dx12::ResetCounters();
    Hudfix_Dx11::ResetCounters();
}

void StartInput(FGInput input, bool dx11)
{
    auto& state = State::Instance();
    auto config = Config::Instance();

    if (input == FGInput::Upscaler)
    {
        if (!dx11)
            UpscalerInputsDx12::Init(state.currentD3D12Device);

        // As at startup (dllmain)
        if (state.gameEngine == GameEngineType::Unity && !config->FGResourceFlip.has_value())
            config->FGResourceFlip.set_volatile_value(true);
    }

    ResetHudless();
}

// The new output takes over from a paused state, like after a swapchain change
void StartOutput()
{
    auto& state = State::Instance();

    if (auto fg = state.currentFG; fg != nullptr)
    {
        // Its frame count follows the game's ids on its own, one set here would stay ahead of the latency markers
        fg->UpdateTarget();
    }

    state.fgChanged = true;
    state.scChanged = true;
    InputCommon::fg_output_changed();

    // An input that follows the game's own FG switch turned it on, the others have our own
    if (wasGenerating && !Config::Instance()->IsFGEnabled() && !Config::Instance()->FGFollowsGame())
        Config::Instance()->FGEnabled.set_volatile_value(true);
}

bool CreateBehind(LiveSwapChain& swapChain, FGInput input, FGOutput output)
{
    const auto physical = Resolve(input, output);

    if (!FGHooks::OutputReady(physical))
    {
        LOG_ERROR("FG output {} can't be loaded", OutputName(physical));
        return false;
    }

    SetActive(input, physical);

    for (int i = 0; i < CreationTries; i++)
    {
        if (i > 0)
            Sleep(CreationRetryMs);

        if (swapChain.CreateInner())
            return true;
    }

    return false;
}

void Finish(bool done, std::string reason = {})
{
    std::scoped_lock lock(requestMutex);

    holding = false;

    if (done)
    {
        pickedInput = target.input;
        pickedOutput = target.output;
    }
    else
    {
        rollback = Rollback { pickedInput, pickedOutput, std::move(reason) };
    }

    // The menu can have asked for another one meanwhile
    pending = requested.has_value();
}

void SwitchInput(bool dx11)
{
    auto& state = State::Instance();

    LOG_INFO("FG input {} -> {}", magic_enum::enum_name(state.activeFgInput), magic_enum::enum_name(target.input));

    state.activeFgInput = target.input;
    StartInput(target.input, dx11);
    holding = false;
    StartOutput();
    quietPresents = 0;
    Finish(true);
}

void SwitchOutput(LiveSwapChain& swapChain)
{
    auto& state = State::Instance();
    const auto started = Util::MillisecondsNow();
    const auto oldInput = pickedInput.load();
    const auto oldOutput = pickedOutput.load();
    const auto previous = state.activeFgOutput;

    LiveSwapChain::Lock lock(swapChain);

    if (!lock.Held())
    {
        presentsLeft = 1;
        return;
    }

    LOG_INFO("FG {} -> {}{}{}", Describe(oldInput, oldOutput), Describe(target.input, target.output),
             target.reason.empty() ? "" : ", ", target.reason);

    if (!swapChain.ReleaseInner() && !swapChain.Lost())
    {
        LOG_ERROR("{} doesn't let go of its swapchain, staying on it", OutputName(previous));
        holding = false;
        StartOutput();
        Finish(false, std::format("{} couldn't be stopped", OutputName(previous)));
        return;
    }

    const bool done = CreateBehind(swapChain, target.input, target.output);
    bool usable = done;

    if (!done)
    {
        LOG_ERROR("{} couldn't start, going back to {}", OutputName(target.output), OutputName(oldOutput));
        usable = CreateBehind(swapChain, oldInput, oldOutput) || CreateBehind(swapChain, oldInput, FGOutput::NoFG);

        if (!usable)
            LOG_ERROR("No swapchain could be made for the window, trying again later");
    }

    // The same settings may need it again with another output in between
    if (!target.rebuild)
        rebuiltFor.clear();

    recoveryPresents = 0;
    StartInput(state.activeFgInput, swapChain.Dx11());
    holding = false;

    if (usable)
        StartOutput();

    if (state.activeFgInput != oldInput)
        quietPresents = 0;

    LOG_INFO("FG output is {}, {:.0f} ms", OutputName(state.activeFgOutput), Util::MillisecondsNow() - started);

    Finish(done, done ? std::string() : std::format("{} couldn't start", OutputName(target.output)));
}

// Inputs only bring frames while the game uses what they follow, the menu can't tell what a game has
void WatchInput()
{
    auto& state = State::Instance();
    auto fg = state.currentFG;

    if (quietPresents < 0 || fg == nullptr || !Config::Instance()->IsFGEnabled())
        return;

    if (fg->IsActive())
    {
        quietPresents = -1;
        return;
    }

    if (++quietPresents < PresentsUntilQuiet)
        return;

    quietPresents = -1;
    LOG_WARN("No frames from FG input {}", magic_enum::enum_name(state.activeFgInput));

    switch (state.activeFgInput)
    {
    case FGInput::Upscaler:
        Notify(ImGuiToastType::Warning, "OptiFG gets no frames from the game.\nTurn its DLSS, FSR or XeSS on.");
        break;

    case FGInput::DLSSG:
        Notify(ImGuiToastType::Warning, "The game sends no DLSS Frame Generation.\n"
                                        "Turn it on in the game, or pick another FG input.");
        break;

    case FGInput::FSRFG:
        Notify(ImGuiToastType::Warning, "The game sends no FSR 3.1 Frame Generation.\n"
                                        "Turn it on in the game, or pick another FG input.");
        break;

    default:
        break;
    }
}

// Settings XeFG only takes when its swapchain is made, and the ones of another FFX FG provider
void RebuildWhenNeeded(LiveSwapChain& swapChain)
{
    auto& state = State::Instance();
    auto config = Config::Instance();
    auto fg = state.currentFG;

    const char* reason = nullptr;

    if (state.activeFgOutput == FGOutput::XeFG && fg != nullptr)
    {
        if (config->FGXeFGDepthInverted.value_or_default() != fg->IsInvertedDepth() ||
            config->FGXeFGJitteredMV.value_or_default() != fg->IsJitteredMVs() ||
            config->FGXeFGHighResMV.value_or_default() == fg->IsLowResMV())
        {
            reason = "the input's depth or motion vectors changed";
        }
        else if (InputCommon::xefg_output_change_pending())
        {
            reason = "the low latency output changed";
        }
    }
    else if (state.activeFgOutput == FGOutput::FSRFG &&
             _stricmp(state.activeFsrFgProvider.c_str(), config->FSRFGProvider.value_or("").c_str()) != 0)
    {
        reason = "the FSR FG provider changed";
    }

    if (reason == nullptr)
    {
        differentPresents = 0;
        return;
    }

    if (++differentPresents < PresentsUntilRebuild)
        return;

    differentPresents = 0;

    // Once for the same settings, an output that doesn't take them isn't made again and again
    auto settings =
        std::format("{} {} {} {} {} {}", (int) state.activeFgOutput, config->FGXeFGDepthInverted.value_or_default(),
                    config->FGXeFGJitteredMV.value_or_default(), config->FGXeFGHighResMV.value_or_default(),
                    (int) config->LowLatencyOutput.value_or_default(), config->FSRFGProvider.value_or(""));

    if (settings == rebuiltFor || swapChain.ExclusiveFullscreen())
        return;

    rebuiltFor = std::move(settings);
    LiveSwitch::Rebuild(reason);
}
} // namespace

void LiveSwitch::Init()
{
    auto& state = State::Instance();
    auto config = Config::Instance();

    startInput = state.activeFgInput;
    pickedInput = state.activeFgInput;
    pickedOutput = state.activeFgOutput;

    const bool wanted = config->FGLiveSwitching.value_or_default();

    // These are set up by the game or the driver in a way that can't be left again
    const bool fixed = startInput == FGInput::NvngxFG || state.activeFgOutput == FGOutput::FlipMeter ||
                       (startInput == FGInput::XeFG && state.activeFgOutput == FGOutput::XeFG);

    // Without an FG input the game's own FG stays as it is, unless the user asks for the live swapchain
    const bool used = startInput != FGInput::NoFG || config->FGLiveSwitching.has_value();

    enabled = wanted && !fixed && used;
    tracksHudless =
        startInput == FGInput::Upscaler || (Offers(FGInput::Upscaler) && config->FGHUDFix.value_or_default());

    LOG_INFO("Live switching: {}, input: {}, output: {}, hudless tracking: {}", enabled,
             magic_enum::enum_name(startInput), magic_enum::enum_name(state.activeFgOutput), tracksHudless);
}

bool LiveSwitch::Enabled() { return enabled; }

bool LiveSwitch::Offers(FGInput input)
{
    if (State::Instance().activeFgInput == input || startInput == input)
        return true;

    // Their hooks take the game's calls over from the start and for good
    if (!enabled || startInput == FGInput::XeFG || startInput == FGInput::FSRFG30)
        return false;

    switch (input)
    {
    case FGInput::NoFG:
    case FGInput::Upscaler:
    case FGInput::DLSSG:
    case FGInput::FSRFG:
        return true;

    default:
        return false;
    }
}

LiveSwitch::Dx11Scope::Dx11Scope() { dx11Scopes++; }
LiveSwitch::Dx11Scope::~Dx11Scope() { dx11Scopes--; }

bool LiveSwitch::TracksHudless() { return tracksHudless; }

bool LiveSwitch::WantsInterop() { return enabled && State::Instance().activeFgInput == FGInput::Upscaler; }

bool LiveSwitch::IsActive(FGInput input, FGOutput output) { return input == pickedInput && output == pickedOutput; }

bool LiveSwitch::CanSwitch(FGInput input, FGOutput output)
{
    auto& state = State::Instance();
    auto swapChain = current.load();

    if (!enabled || swapChain == nullptr || swapChain->Kept() || !Offers(input))
        return false;

    if (output == FGOutput::FlipMeter || (input == FGInput::XeFG && output == FGOutput::XeFG))
        return false;

    // dlssg-to-xefg picks XeFG's model for the whole process and leaves it that way, XeFG as the output would use it.
    // The other providers from custom/ may do the same, there's no way to tell.
    if (output == FGOutput::XeFG && Nvngx_Custom::RanFromFolder())
        return false;

    // Streamline 1's hooks are only installed for a session that starts with them
    if (input == FGInput::DLSSG && state.streamlineVersion.major == 1 && startInput != FGInput::DLSSG)
        return false;

    if (swapChain->Dx11())
        return input == FGInput::NoFG || input == FGInput::Upscaler;

    return true;
}

void LiveSwitch::Request(FGInput input, FGOutput output)
{
    std::scoped_lock lock(requestMutex);

    requested = Target { input, output, false, {} };
    rollback.reset();
    pending = true;

    LOG_INFO("FG {} requested", Describe(input, output));
}

void LiveSwitch::Rebuild(const char* reason)
{
    std::scoped_lock lock(requestMutex);

    // A switch makes a new swapchain anyway
    if (requested.has_value() || holding)
        return;

    requested = Target { pickedInput, pickedOutput, true, reason };
    pending = true;

    LOG_INFO("FG output {} is made again: {}", OutputName(pickedOutput), reason);
}

bool LiveSwitch::Pending() { return pending; }

bool LiveSwitch::Holding() { return holding; }

bool LiveSwitch::TakeRollback(FGInput* input, FGOutput* output, std::string* reason)
{
    std::scoped_lock lock(requestMutex);

    if (!rollback.has_value())
        return false;

    *input = rollback->input;
    *output = rollback->output;
    *reason = std::move(rollback->reason);
    rollback.reset();
    return true;
}

HRESULT LiveSwitch::CreateSwapChain(IDXGIFactory* factory, ID3D12CommandQueue* queue, HWND hwnd,
                                    const DXGI_SWAP_CHAIN_DESC1& desc,
                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGISwapChain1** swapChain)
{
    LiveSwapChain::Setup setup {};
    setup.factory = factory;
    setup.queue = queue;
    setup.hwnd = hwnd;
    setup.desc = desc;
    setup.dx11 = dx11Scopes > 0;

    if (fullscreenDesc != nullptr)
        setup.fullscreen = *fullscreenDesc;

    if (auto existing = current.load(); existing != nullptr)
    {
        // Another window's swapchain while the game's is in use
        if (existing->Window() != hwnd && !existing->Kept())
        {
            LOG_WARN("Live swapchain already exists for window {:X}, not using FG for window {:X}",
                     (size_t) existing->Window(), (size_t) hwnd);
            return E_NOINTERFACE;
        }

        if (existing->Window() == hwnd && existing->Kept() && existing->Reuse(setup))
        {
            LOG_INFO("Kept live swapchain {:X} is used again", (size_t) existing);
            State::Instance().fgChanged = true;
            *swapChain = existing;
            return S_OK;
        }

        LOG_INFO("Live swapchain {:X} makes room for a new one, kept: {}", (size_t) existing, existing->Kept());

        current = nullptr;
        existing->Destroy();

        // The game's last release deletes one it still holds
        if (existing->Kept())
            existing->DeleteThis();
    }

    auto& state = State::Instance();
    const auto output = pickedOutput.load();
    auto physical = Resolve(pickedInput, output);
    LiveSwapChain* created = nullptr;

    if (FGHooks::OutputReady(physical))
    {
        SetActive(pickedInput, physical);
        created = LiveSwapChain::Create(setup);
    }

    // The picked output can still be switched to later, once what it misses is there
    if (created == nullptr && physical != FGOutput::NoFG)
    {
        LOG_ERROR("FG output {} can't be used, starting without one", OutputName(physical));
        Notify(ImGuiToastType::Error,
               std::format("Can't start {}.\nAre you missing the required DLLs?", OutputName(physical)));

        SetActive(pickedInput, FGOutput::NoFG);
        pickedOutput = FGOutput::NoFG;
        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        created = LiveSwapChain::Create(setup);
    }

    if (created == nullptr)
    {
        LOG_ERROR("No live swapchain for window {:X}, switching needs restarts", (size_t) hwnd);
        enabled = false;

        // As without live switching from here on
        if (pickedOutput != output)
        {
            pickedOutput = output;
            Config::Instance()->FGOutput.set_volatile_value(output);
        }

        SetActive(pickedInput, Resolve(pickedInput, output));
        return E_NOTIMPL;
    }

    current = created;
    *swapChain = created;
    recoveryPresents = 0;
    InputCommon::fg_output_changed();

    LOG_INFO("Live swapchain {:X} for window {:X}, {}, output {}", (size_t) created, (size_t) hwnd,
             setup.dx11 ? "D3D11" : "D3D12", OutputName(state.activeFgOutput));

    return S_OK;
}

bool LiveSwitch::Owns(HWND hwnd)
{
    auto swapChain = current.load();
    return swapChain != nullptr && (hwnd == nullptr || swapChain->Window() == hwnd);
}

bool LiveSwitch::Owns(IUnknown* swapChain)
{
    return swapChain != nullptr && swapChain == static_cast<IUnknown*>(current.load());
}

IDXGISwapChain4* LiveSwitch::GameSwapChain() { return current.load(); }

bool LiveSwitch::Released(LiveSwapChain* swapChain)
{
    auto& state = State::Instance();

    if (current.load() != swapChain)
        return false;

    LOG_INFO("The game released live swapchain {:X}, output {}", (size_t) swapChain, OutputName(state.activeFgOutput));

    // A switch it was in the middle of starts over with the next swapchain
    if (holding)
    {
        std::scoped_lock lock(requestMutex);

        if (!requested.has_value())
            requested = target;

        holding = false;
        pending = true;
    }

    // Games that make their swapchain again on the same window get this one back, FG libraries take long to start.
    // The interop's goes with it.
    if (!swapChain->Dx11() && !swapChain->Lost() && !state.isShuttingDown && state.activeFgOutput != FGOutput::NoFG &&
        Config::Instance()->FGPreserveSwapChain.value_or_default())
    {
        if (state.currentFG != nullptr)
            state.currentFG->Disable();

        return true;
    }

    current = nullptr;
    return false;
}

void LiveSwitch::ReleaseKept()
{
    auto swapChain = current.load();

    if (swapChain == nullptr || !swapChain->Kept())
        return;

    LOG_INFO("Releasing kept live swapchain {:X}", (size_t) swapChain);
    current = nullptr;
    swapChain->Destroy();
    swapChain->DeleteThis();
}

void LiveSwitch::AfterPresent(LiveSwapChain* swapChain)
{
    if (current.load() != swapChain)
        return;

    auto& state = State::Instance();

    // Nothing is behind the game's swapchain, every way back failed. Its frames are dropped meanwhile.
    if (swapChain->Lost())
    {
        if (++recoveryPresents < PresentsBetweenRecoveries)
            return;

        recoveryPresents = 0;
        LiveSwapChain::Lock lock(*swapChain);

        if (lock.Held() && CreateBehind(*swapChain, pickedInput, FGOutput::NoFG))
        {
            LOG_INFO("The window has a swapchain again");
            pickedOutput = FGOutput::NoFG;
            Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        }

        return;
    }

    if (holding)
    {
        if (--presentsLeft > 0)
            return;

        const auto physical = Resolve(target.input, target.output);

        if (!target.rebuild && physical == state.activeFgOutput)
        {
            SwitchInput(swapChain->Dx11());
        }
        else
        {
            SwitchOutput(*swapChain);
        }

        return;
    }

    RebuildWhenNeeded(*swapChain);
    WatchInput();

    if (!pending)
        return;

    {
        std::scoped_lock lock(requestMutex);

        if (!requested.has_value())
        {
            pending = false;
            return;
        }

        target = std::move(*requested);
        requested.reset();
    }

    const auto physical = Resolve(target.input, target.output);
    const bool sameOutput = !target.rebuild && physical == state.activeFgOutput;

    if (sameOutput && target.input == state.activeFgInput)
    {
        Finish(true);
        return;
    }

    if (!sameOutput && swapChain->ExclusiveFullscreen())
    {
        LOG_WARN("No live switch in exclusive fullscreen");

        if (target.rebuild)
            Finish(true);
        else
            Finish(false, "the game runs in exclusive fullscreen, use borderless");

        return;
    }

    // Before anything is stopped for it
    if (!sameOutput && !FGHooks::OutputReady(physical))
    {
        LOG_ERROR("FG output {} can't be loaded, staying on {}", OutputName(physical),
                  OutputName(state.activeFgOutput));
        Finish(false, std::format("{} can't be loaded, files it needs are missing", OutputName(physical)));
        return;
    }

    wasGenerating = Config::Instance()->IsFGEnabled();
    holding = true;

    if (auto fg = state.currentFG; fg != nullptr)
    {
        // The game's thread evaluates it under the same mutex
        OwnedLockGuard lock(fg->Mutex, 557);
        fg->Disable();
    }

    presentsLeft = sameOutput                                ? PresentsBeforeInput
                   : state.activeFgOutput == FGOutput::DLSSG ? PresentsBeforeDlssgGoes
                                                             : PresentsBeforeSwitch;
}
