#include "pch.h"
#include "FGOverlapCore_Dx12.h"

#include "FGOverlapPacer.h"
#include "FGOverlapStreamlineHost_Dx12.h"

#include <framegen/nvngx/IFGNvngx.h>
#include <misc/DeferredRelease.h>

#include <d3dx/d3dx12.h>
#include <magic_enum.hpp>

#include <atomic>
#include <unordered_map>

namespace
{
// Images an evaluate reads, the generic capture copies these: every one sl.dlss_g gives (2.7.32 to 2.14.16). The
// outputs (DLSSG.OutputInterpolated, OutputReal, OutputDisableInterpolation) are written, they stay the caller's
constexpr const char* GenericInputs[] = {
    "DLSSG.Backbuffer", "DLSSG.Depth",   "DLSSG.MVecs",  "DLSSG.HUDLess",
    "DLSSG.UI",         "DLSSG.UIAlpha", "DLSSG.NoWarp", "DLSSG.BidirectionalDistortionField",
};

// The inputs from here on are only copied for providers that read them (IFGNvngx::readsExtraInputs)
constexpr size_t FirstExtraInput = 4;

// Copied for providers that read it, whether they read the other extra ones or not (IFGNvngx::readsDistortionField)
constexpr size_t DistortionInput = 7;
static_assert(std::string_view(GenericInputs[DistortionInput]) == "DLSSG.BidirectionalDistortionField");

constexpr size_t InputCount = std::size(GenericInputs);
constexpr uint32_t Slots = FGOverlapCore_Dx12::GenericSlots;

// Status changes logged at info level, later ones at debug: a host that gives a capture list only now and then would
// change the release with every set
constexpr uint32_t InfoStatusChanges = 32;

struct FeatureState
{
    std::mutex mutex;

    // The set in progress, setId 0 when there is none
    uint64_t setId = 0;
    uint32_t count = 0;
    uint32_t lastIndex = 0;
    IFGOverlapHost* host = nullptr;

    // Generic copies, a ring of Slots per input. Kept in the state the host hands the input over in.
    ID3D12Device* device = nullptr; // not owned, the copies keep it alive
    ID3D12Resource* copies[InputCount][Slots] {};
    uint32_t slot = 0;

    // The set in progress has generic copies: the ones its evaluates get, null for inputs it didn't have
    bool genericSet = false;
    ID3D12Resource* substitutes[InputCount] {};

    // The set before this one had generic copies, a provider's history points at them
    bool previousGeneric = false;

    void ReleaseCopies()
    {
        for (auto& input : copies)
        {
            for (auto& copy : input)
                DeferredRelease::Release(copy);
        }

        device = nullptr;
        genericSet = false;
        previousGeneric = false;
        std::ranges::fill(substitutes, nullptr);
    }

    // The set in progress ends, whatever came of it
    void EndSet()
    {
        if (setId != 0)
            previousGeneric = genericSet;

        setId = 0;
        count = 0;
        lastIndex = 0;
        host = nullptr;
        genericSet = false;
        std::ranges::fill(substitutes, nullptr);
    }
};

// Feature states are made on the first set planned for a feature and live until it's released
std::mutex statesMutex;
std::unordered_map<const void*, std::unique_ptr<FeatureState>> states;

// A set was planned once: from then on evaluates look for a set in progress even with FGOverlap Off
std::atomic_bool engaged = false;
std::atomic_uint64_t lastSetId = 0;

std::mutex statusMutex;
std::string status;
std::string menuStatus;
uint32_t statusChanges = 0;

// text for the log, menuText what the menu shows of it
void SetStatus(std::string text, std::string menuText)
{
    std::scoped_lock lock(statusMutex);

    menuStatus = std::move(menuText);

    if (text == status)
        return;

    if (statusChanges < InfoStatusChanges)
    {
        statusChanges++;
        LOG_INFO("FG overlap: {}", text);
    }
    else
    {
        LOG_DEBUG("FG overlap: {}", text);
    }

    status = std::move(text);
}

FeatureState* FindState(const void* feature, bool create)
{
    std::scoped_lock lock(statesMutex);

    if (auto it = states.find(feature); it != states.end())
        return it->second.get();

    if (!create)
        return nullptr;

    auto& state = states[feature];
    state = std::make_unique<FeatureState>();
    return state.get();
}

// Tier of a set, reason says why there is none
FGOverlapTier PickTier(const FGOverlapCore_Dx12::Conditions& conditions, std::string& reason)
{
    const std::string provider(conditions.providerName);

    if (conditions.exiting)
    {
        reason = "the process exits";
        return FGOverlapTier::None;
    }

    if (conditions.native)
    {
        reason = "NVIDIA's DLSSG gets the parameters as they are";
        return FGOverlapTier::None;
    }

    if (conditions.handleMoved)
    {
        reason = std::format("the frame generation moved to {} on this frame, its feature is made on the evaluate's "
                             "command list",
                             provider);
        return FGOverlapTier::None;
    }

    if (conditions.countLimited)
    {
        reason = std::format("the game asks for more generated frames than {} makes", provider);
        return FGOverlapTier::None;
    }

    if (conditions.reprojection)
    {
        reason = "the reprojection over Nvngx FG reads the game's images on every evaluate";
        return FGOverlapTier::None;
    }

    // Whoever doesn't capture its inputs gets OptiScaler's copies, where they can be used
    const bool generic = !conditions.outputsWrittenLater;
    const bool depthCopy = Config::Instance()->NvngxFGMakeDepthCopy.value_or_default();

    if (conditions.supportsCaptureList && !depthCopy)
        return FGOverlapTier::Cooperative;

    if (generic)
        return FGOverlapTier::Generic;

    reason = std::format("{} writes its frames after the evaluate's command list, the generic copies could be reused "
                         "while it reads them",
                         provider);

    return FGOverlapTier::None;
}

bool SameCopy(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    // Alignment is what the runtime picked for the copy
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}

// A resource like source in state, made again when source's description changed
bool EnsureCopy(ID3D12Device* device, ID3D12Resource* source, D3D12_RESOURCE_STATES state, ID3D12Resource*& copy)
{
    auto desc = source->GetDesc();
    desc.Alignment = 0;

    // The copy is read like the input, through views of its own state tracking
    desc.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);

    // Tiled layouts are for reserved resources, a committed copy takes the driver's
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    if (copy != nullptr)
    {
        if (SameCopy(copy->GetDesc(), desc))
            return true;

        // Earlier sets on the GPU can still read it
        DeferredRelease::Release(copy);
    }

    const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);

    if (auto result =
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&copy));
        FAILED(result))
    {
        LOG_ERROR("FG overlap: can't make a copy of a {}x{} {}: {:X}", desc.Width, desc.Height,
                  magic_enum::enum_name(desc.Format), (UINT) result);
        copy = nullptr;
        return false;
    }

    copy->SetName(L"FGOverlap_GenericCopy");
    return true;
}

// The generic capture of the set into list, the host's capture list or evaluate 1's own: every input of the parameters
// into the next slot's copies
bool Snapshot(FeatureState& state, ID3D12GraphicsCommandList* list, bool onCaptureList, bool extraInputs,
              bool distortionField, NVSDK_NGX_Parameter* parameters, const IFGOverlapHost* host, std::string& error)
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;

    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
    {
        error = "the command list has no device";
        return false;
    }

    if (device.Get() != state.device)
    {
        state.ReleaseCopies();
        state.device = device.Get();
    }

    struct Copied
    {
        ID3D12Resource* copy = nullptr;
        ID3D12Resource* source = nullptr;
        D3D12_RESOURCE_STATES copyState {};
    };

    state.slot = (state.slot + 1) % Slots;

    std::vector<D3D12_RESOURCE_BARRIER> before;
    std::vector<D3D12_RESOURCE_BARRIER> after;
    std::vector<Copied> copied;
    ID3D12Resource* substitutes[InputCount] {};

    // DropDisabledInputs ran already, what's left is read
    for (size_t i = 0; i < InputCount; i++)
    {
        if (i == DistortionInput ? !distortionField : (i >= FirstExtraInput && !extraInputs))
            continue;

        ID3D12Resource* source = nullptr;

        if (parameters->Get(GenericInputs[i], &source) != NVSDK_NGX_Result_Success || source == nullptr)
            continue;

        // The provider gets the copy in the state it expects the input in, whatever state the caller's image is in
        const auto copyState = host->InputState(GenericInputs[i]);

        // Two names for one image (HUDLess given as the backbuffer): one copy per state it's expected in, and one
        // transition of the image each way in the batches
        const bool sourceSeen = std::ranges::contains(copied, source, &Copied::source);

        if (auto same = std::ranges::find_if(copied, [&](const Copied& other)
                                             { return other.source == source && other.copyState == copyState; });
            same != copied.end())
        {
            substitutes[i] = same->copy;
            continue;
        }

        // The DLSSG inputs are textures
        if (source->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            error = std::format("{} is a buffer", GenericInputs[i]);
            return false;
        }

        auto& copy = state.copies[i][state.slot];

        if (!EnsureCopy(state.device, source, copyState, copy))
        {
            error = std::format("no copy of {} could be made", GenericInputs[i]);
            return false;
        }

        const auto sourceState = host->SourceState(GenericInputs[i], source, list->GetType(), onCaptureList);

        if (!sourceSeen && (sourceState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0)
        {
            before.push_back(
                CD3DX12_RESOURCE_BARRIER::Transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE));
            after.push_back(
                CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState));
        }

        if (copyState != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            before.push_back(CD3DX12_RESOURCE_BARRIER::Transition(copy, copyState, D3D12_RESOURCE_STATE_COPY_DEST));
            after.push_back(CD3DX12_RESOURCE_BARRIER::Transition(copy, D3D12_RESOURCE_STATE_COPY_DEST, copyState));
        }

        copied.push_back({ .copy = copy, .source = source, .copyState = copyState });
        substitutes[i] = copy;
    }

    if (copied.empty())
    {
        error = "the evaluate has no input images";
        return false;
    }

    if (!before.empty())
        list->ResourceBarrier((UINT) before.size(), before.data());

    for (const auto& entry : copied)
        list->CopyResource(entry.copy, entry.source);

    if (!after.empty())
        list->ResourceBarrier((UINT) after.size(), after.data());

    std::ranges::copy(substitutes, state.substitutes);
    state.genericSet = true;

    return true;
}

std::string ReleaseText(const FGOverlapPlan& plan, FGOverlapMode mode)
{
    if (!plan.releaseAfter.has_value())
    {
        if (plan.count <= 1 && (mode != FGOverlapMode::AfterCapture || !plan.capturedOnCaptureList))
            return "at 2X only a capture list lets the game's next frame start before the generated frame is done";

        return std::format("the game's next frame waits for the whole set of {}, FGOverlapMaxFrames is {}", plan.count,
                           FGOverlap::MaxFrames());
    }

    if (plan.releaseAfter.value() == 0)
        return std::format("the game's next frame starts after the capture list, beside {} generated frames",
                           plan.count);

    return std::format("the game's next frame starts after generated frame {} of {}", plan.releaseAfter.value(),
                       plan.count);
}

std::string MenuReleaseText(const FGOverlapPlan& plan)
{
    if (!plan.releaseAfter.has_value())
        return plan.count <= 1 ? "Not active: at 2X only Aggressive overlaps" : "Not active with this many frames";

    if (plan.releaseAfter.value() == 0)
        return "Active: the game goes on once its inputs are copied";

    return std::format("Active: the game goes on after generated frame {} of {}", plan.releaseAfter.value(),
                       plan.count);
}
} // namespace

struct FGOverlapCore_Dx12::Evaluate::Impl
{
    ID3D12GraphicsCommandList* cmdList = nullptr;
    NVSDK_NGX_Parameter* parameters = nullptr;
    uint32_t index = 1;
    uint32_t count = 1;

    FeatureState* state = nullptr;
    std::unique_lock<std::mutex> lock;

    // Index 1 of a set planned here
    bool first = false;
    // Belongs to the set in progress (first included)
    bool inSet = false;

    IFGOverlapHost* host = nullptr;
    FGOverlapMode mode = FGOverlapMode::Off;
    FGOverlapTier tier = FGOverlapTier::None;
    std::string reason;
    std::string providerName;

    ID3D12GraphicsCommandList* captureList = nullptr;
    bool extraInputs = true;
    bool distortionField = true;
    bool wantsReset = false;

    // The caller's parameters while the provider has the copies
    bool substituted[InputCount] {};
    ID3D12Resource* saved[InputCount] {};
    bool cooperativeParameters = false;

    bool done = false;

    void Restore()
    {
        for (size_t i = 0; i < InputCount; i++)
        {
            if (substituted[i])
                parameters->Set(GenericInputs[i], saved[i]);

            substituted[i] = false;
        }
    }
};

FGOverlapCore_Dx12::Evaluate::Evaluate(ID3D12GraphicsCommandList* cmdList, const void* feature,
                                       NVSDK_NGX_Parameter* parameters, uint32_t frameIndex,
                                       const Conditions& conditions)
    : _cmdList(cmdList)
{
    const auto mode = FGOverlap::Mode();

    // Off and never on: nothing at all
    if (mode == FGOverlapMode::Off && !engaged.load())
        return;

    if (cmdList == nullptr || parameters == nullptr || feature == nullptr)
        return;

    auto state = FindState(feature, mode != FGOverlapMode::Off);

    if (state == nullptr)
        return;

    auto impl = std::make_unique<Impl>();
    impl->cmdList = cmdList;
    impl->parameters = parameters;
    impl->index = frameIndex;
    impl->state = state;
    impl->mode = mode;
    impl->lock = std::unique_lock(state->mutex);

    uint32_t count = 1;
    parameters->Get("DLSSG.MultiFrameCount", &count);
    impl->count = std::max(count, 1u);

    if (frameIndex <= 1)
    {
        state->EndSet();

        if (mode == FGOverlapMode::Off)
        {
            // Copies made now would be the provider's first history again
            state->previousGeneric = false;
            return;
        }

        engaged = true;

        impl->first = true;
        impl->inSet = true;
        impl->host = FGOverlap::CurrentHost();
        impl->tier = PickTier(conditions, impl->reason);
        impl->providerName = conditions.providerName;
        impl->extraInputs = conditions.readsExtraInputs;
        impl->distortionField = conditions.readsDistortionField;

        state->setId = ++lastSetId;
        state->count = impl->count;
        state->lastIndex = 1;
        state->host = impl->host;

        if (impl->tier != FGOverlapTier::None)
        {
            impl->captureList = impl->host->BeginCapture({ .id = state->setId,
                                                           .evaluateList = cmdList,
                                                           .count = impl->count,
                                                           .tier = impl->tier,
                                                           .mode = mode });
        }

        impl->wantsReset = impl->tier == FGOverlapTier::Generic && !state->previousGeneric;

        // The provider reads CaptureList only at index 1 and can't tell a stale pointer from a live one, and once the
        // keys are in the table it takes the caller as cooperative: they're set for every set of such a provider,
        // with no list where the set has no cooperative capture
        impl->cooperativeParameters = conditions.supportsCaptureList;
    }
    else if (state->setId != 0 && impl->count == state->count && frameIndex <= state->count &&
             frameIndex > state->lastIndex)
    {
        // The rest of a set goes on as it began, also after FGOverlap was turned off: it may be released already
        impl->inSet = true;
        impl->host = state->host;
        state->lastIndex = frameIndex;
    }
    else
    {
        if (state->setId != 0)
        {
            LOG_DEBUG("FG overlap: evaluate {} of {} doesn't follow {} of {}, the set ends", frameIndex, impl->count,
                      state->lastIndex, state->count);
        }

        state->EndSet();

        if (mode == FGOverlapMode::Off)
            return;

        impl->host = FGOverlap::CurrentHost();
    }

    _impl = std::move(impl);
}

ID3D12GraphicsCommandList* FGOverlapCore_Dx12::Evaluate::InputsList() const
{
    return _impl != nullptr && _impl->captureList != nullptr ? _impl->captureList : _cmdList;
}

bool FGOverlapCore_Dx12::Evaluate::WantsHistoryReset() const { return _impl != nullptr && _impl->wantsReset; }

void FGOverlapCore_Dx12::Evaluate::BeforeProvider()
{
    if (_impl == nullptr || _impl->done)
        return;

    auto& impl = *_impl;
    auto& state = *impl.state;

    if (impl.first && impl.tier == FGOverlapTier::Generic)
    {
        std::string error;

        if (!Snapshot(state, InputsList(), impl.captureList != nullptr, impl.extraInputs, impl.distortionField,
                      impl.parameters, impl.host, error))
        {
            impl.tier = FGOverlapTier::None;
            impl.reason = std::format("the generic capture failed: {}", error);
        }
    }

    // DropDisabledInputs nulls an input for each evaluate, it stays dropped
    if (impl.inSet && state.genericSet)
    {
        for (size_t i = 0; i < InputCount; i++)
        {
            ID3D12Resource* current = nullptr;

            if (state.substitutes[i] == nullptr ||
                impl.parameters->Get(GenericInputs[i], &current) != NVSDK_NGX_Result_Success || current == nullptr)
            {
                continue;
            }

            impl.saved[i] = current;
            impl.substituted[i] = true;
            impl.parameters->Set(GenericInputs[i], state.substitutes[i]);
        }
    }

    if (impl.first && impl.cooperativeParameters)
    {
        const bool cooperative = impl.tier == FGOverlapTier::Cooperative;

        impl.parameters->Set(IFGNvngx::InputsCapturedParameter, 0u);
        impl.parameters->Set(IFGNvngx::CaptureListUsedParameter, 0u);
        impl.parameters->Set(IFGNvngx::CaptureListParameter, cooperative ? (void*) impl.captureList : nullptr);
    }
}

void FGOverlapCore_Dx12::Evaluate::Done(bool evaluated, bool succeeded)
{
    if (_impl == nullptr || _impl->done)
        return;

    auto& impl = *_impl;
    auto& state = *impl.state;
    impl.done = true;

    impl.Restore();

    unsigned int inputsCaptured = 0;
    unsigned int captureListUsed = 0;

    if (impl.first && impl.cooperativeParameters)
    {
        impl.parameters->Get(IFGNvngx::InputsCapturedParameter, &inputsCaptured);
        impl.parameters->Get(IFGNvngx::CaptureListUsedParameter, &captureListUsed);
        impl.parameters->Set(IFGNvngx::CaptureListParameter, (void*) nullptr);
    }

    if (impl.first)
    {
        FGOverlapPlan plan {
            .setId = state.setId, .evaluateList = impl.cmdList, .count = impl.count, .tier = impl.tier
        };

        if (impl.captureList != nullptr)
        {
            if (SUCCEEDED(impl.captureList->Close()))
            {
                plan.captureList = impl.captureList;
            }
            else
            {
                // What the provider and the HUD copy recorded into it is lost, this set's copies stay as they were
                LOG_ERROR("FG overlap: the capture list of {} couldn't be closed", impl.host->Name());
            }
        }

        const bool listOk = impl.captureList == nullptr || plan.captureList != nullptr;

        // Where the capture went. A provider that refuses the list (another type or device than the evaluate's) still
        // reports InputsCaptured 1 for a capture in the evaluate's own list, CaptureListUsed tells the two apart.
        // The generic copies go to the capture list whenever there is one.
        bool onCaptureList = false;

        if (impl.tier == FGOverlapTier::Cooperative)
        {
            plan.inputsCaptured = evaluated && succeeded && listOk && inputsCaptured == 1;
            onCaptureList = plan.captureList != nullptr && captureListUsed == 1;
        }
        else if (impl.tier == FGOverlapTier::Generic)
        {
            plan.inputsCaptured = evaluated && succeeded && listOk && state.genericSet;
            onCaptureList = plan.captureList != nullptr;
        }

        plan.capturedOnCaptureList = plan.inputsCaptured && onCaptureList;
        plan.releaseAfter = FGOverlap::ReleaseAfter(impl.mode, plan.inputsCaptured, plan.capturedOnCaptureList,
                                                    impl.count, FGOverlap::MaxFrames());

        impl.host->SetPlanned(plan);

        const char* noRelease = plan.releaseAfter.has_value() ? impl.host->WhyNoRelease(plan) : nullptr;

        if (impl.tier == FGOverlapTier::None)
            SetStatus(std::format("no capture: {}", impl.reason), std::format("Not active: {}", impl.reason));
        else if (!evaluated || !succeeded)
            SetStatus(std::format("{} capture: the first evaluate of the set {}", FGOverlap::TierName(impl.tier),
                                  evaluated ? "failed" : "was skipped"),
                      "Not active: no frame was generated");
        else if (!plan.inputsCaptured)
            SetStatus(std::format("{} capture: {} didn't capture its inputs ({} 0)", FGOverlap::TierName(impl.tier),
                                  impl.providerName, IFGNvngx::InputsCapturedParameter),
                      "Not active: the FG replacement didn't copy its inputs");
        else if (noRelease != nullptr)
            SetStatus(std::format("{} capture {}, host {}: {}, the game's next frame waits for the whole set",
                                  FGOverlap::TierName(impl.tier),
                                  plan.capturedOnCaptureList ? "on a capture list" : "on the first evaluate's list",
                                  impl.host->Name(), noRelease),
                      std::format("Not active: {}", noRelease));
        else
            SetStatus(std::format("{} capture {}, host {}: {}", FGOverlap::TierName(impl.tier),
                                  plan.capturedOnCaptureList ? "on a capture list" : "on the first evaluate's list",
                                  impl.host->Name(), ReleaseText(plan, impl.mode)),
                      MenuReleaseText(plan));
    }

    if (impl.host != nullptr)
    {
        impl.host->Evaluated({ .setId = impl.inSet ? state.setId : 0,
                               .list = impl.cmdList,
                               .index = impl.index,
                               .count = impl.count,
                               .evaluated = evaluated });
    }

    if (impl.inSet && impl.index >= state.count)
        state.EndSet();
}

FGOverlapCore_Dx12::Evaluate::~Evaluate() { Done(false, false); }

void FGOverlapCore_Dx12::FeatureReleased(const void* feature)
{
    std::unique_ptr<FeatureState> state;
    bool last = false;

    {
        std::scoped_lock lock(statesMutex);

        if (auto it = states.find(feature); it != states.end())
        {
            state = std::move(it->second);
            states.erase(it);
            last = states.empty();
        }
    }

    if (state != nullptr)
    {
        std::scoped_lock lock(state->mutex);
        state->ReleaseCopies();
    }

    // No feature left that the hosts or the pacer work for: what they hold of the game's device would keep it alive,
    // and with it OptiScaler's D3D12DeviceDestroyed cleanup from ever running for it. The flip meter's FG queue goes
    // with its own objects.
    if (last)
    {
        FGOverlapStreamlineHost_Dx12::Forget();
        FGOverlapPacer::Forget();
    }
}

void FGOverlapCore_Dx12::DeviceDestroyed(IUnknown* device)
{
    if (device == nullptr)
        return;

    std::scoped_lock lock(statesMutex);

    for (auto& [feature, state] : states)
    {
        std::scoped_lock stateLock(state->mutex);

        if (state->device == device)
            state->ReleaseCopies();
    }
}

std::string FGOverlapCore_Dx12::Status()
{
    std::scoped_lock lock(statusMutex);
    return menuStatus;
}
