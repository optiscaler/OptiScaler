#pragma once

#include <d3d12.h>

#include <cstdint>
#include <optional>
#include <string_view>

enum class FGOverlapMode : uint32_t;

// Overlap of the frame generation with the game's next frame, D3D12 only. The game's next frame may start on the GPU
// while the provider still generates the frames of the current pair of real frames.
//
// Terms:
// - Set: the evaluates between two real frames, DLSSG.MultiFrameIndex 1..DLSSG.MultiFrameCount.
// - Caller inputs: resources an evaluate reads that the game (or the host) may change for its next frame:
//   DLSSG.Backbuffer, Depth, MVecs, HUDLess, UI and the other input images.
// - Capture: commands that copy or consume the caller inputs of a set. Once they ran on the GPU, the rest of the set
//   reads only copies and writes only the FG outputs (DLSSG.OutputInterpolated, OutputReal).
// - Release: the point from which the game's queue may run its next frame.
// - Host: whoever executes the command lists of the evaluates: the game's Streamline (FG Input DLSSG via Nvngx),
//   OptiScaler's Streamline (FG Output DLSSG), both FGOverlapStreamlineHost_Dx12, or the flip meter
//   (FGOverlapFlipMeterHost_Dx12).
//
// FGOverlapCore_Dx12, inside Nvngx_FG::D3D12_EvaluateFeature, decides per set whether there is a capture and where the
// release is, and tells the host (IFGOverlapHost) of the thread the evaluates come on. The host moves the release on
// the GPU. FGOverlapPacer keeps the game's CPU from running ahead once the GPU lets its next frame start early.
//
// With FGOverlap Off (the default) the core calls no host and nothing here is active.

// How the caller inputs of a set are captured
enum class FGOverlapTier : uint32_t
{
    None,
    // The provider reports OptiScaler.DLSSG.SupportsCaptureList and captures them itself (IFGNvngx)
    Cooperative,
    // OptiScaler copies them, for providers that don't, and the provider gets the copies for every evaluate of the set
    Generic,
};

// Index 1 of a set, before anything of the set is recorded, see IFGOverlapHost::BeginCapture
struct FGOverlapSet
{
    // Grows with every set the core plans, across features. Never 0.
    uint64_t id = 0;

    // The command list the caller gave evaluate 1, as given: it can be a wrapper (ReShade's), the queues see the list
    // behind it
    ID3D12GraphicsCommandList* evaluateList = nullptr;

    // DLSSG.MultiFrameCount of the set, at least 1
    uint32_t count = 1;

    // Cooperative or Generic, BeginCapture isn't called for None
    FGOverlapTier tier = FGOverlapTier::None;

    // FGOverlap when the set began, never Off
    FGOverlapMode mode {};
};

// Index 1 of a set, once its capture is done, see IFGOverlapHost::SetPlanned
struct FGOverlapPlan
{
    // Same as FGOverlapSet::id when BeginCapture was called for the set
    uint64_t setId = 0;
    ID3D12GraphicsCommandList* evaluateList = nullptr;
    uint32_t count = 1;
    FGOverlapTier tier = FGOverlapTier::None;

    // The list BeginCapture handed out, closed by the core; null when it handed out none or closing it failed. The host
    // executes it right before evaluateList, whatever else the plan says: what the core records at index 1 (the HUD
    // copy) goes into it.
    ID3D12GraphicsCommandList* captureList = nullptr;

    // Every read of a caller input of the whole set is in captureList (capturedOnCaptureList) or in the list of
    // evaluate 1 (a cooperative provider that got no list or refused it)
    bool inputsCaptured = false;
    bool capturedOnCaptureList = false;

    // Where the release is: 0 right after captureList, k (1..count-1) right after the list that holds evaluate k.
    // nullopt: no early release, the game waits for the whole set as it does without the overlap.
    // From FGOverlap and FGOverlapMaxFrames, see FGOverlap::ReleaseAfter.
    std::optional<uint32_t> releaseAfter;
};

// Every evaluate while FGOverlap isn't Off (and the rest of a set begun before it was turned Off), after the provider
// recorded it, see IFGOverlapHost::Evaluated
struct FGOverlapEvaluate
{
    // The set the evaluate belongs to, 0 when it belongs to none the core planned (an index 1 never came, the set
    // broke off): such an evaluate never releases anything
    uint64_t setId = 0;

    // As the caller gave it, see FGOverlapSet::evaluateList. Several evaluates of a set can share a list: a release
    // after evaluate k then comes after the list, after the later evaluates recorded into it too.
    ID3D12GraphicsCommandList* list = nullptr;

    // DLSSG.MultiFrameIndex and DLSSG.MultiFrameCount as the caller gave them
    uint32_t index = 1;
    uint32_t count = 1;

    // The provider recorded into list. False when the evaluate was skipped or failed before the provider.
    bool evaluated = false;
};

// The thing that executes the evaluates' command lists. The core calls it from Nvngx_FG::D3D12_EvaluateFeature, on the
// thread of the evaluate, with the core's lock of the feature held: a host must not call back into Nvngx_FG or the
// core from these, nor block on the GPU for long. Calls for one set always come in this order and on one thread:
//   [BeginCapture] -> SetPlanned -> Evaluated(index 1) -> Evaluated(index 2) ... -> Evaluated(count)
// BeginCapture only when the set can have a capture (tier isn't None). SetPlanned and Evaluated come for every set
// while FGOverlap isn't Off, so the host sees every set's boundaries; a set can break off (no evaluate up to count),
// the next set's SetPlanned starts over. Nothing at all is called while FGOverlap is Off: a host that installed hooks
// must, from then on, make the game wait no longer than it does without them.
//
// Hosts live until the process exits (the core keeps a raw pointer per set).
class IFGOverlapHost
{
  public:
    virtual ~IFGOverlapHost() = default;

    // For the log
    virtual const char* Name() const = 0;

    // Index 1, before the core records anything of the set. An open command list of the type and device of
    // set.evaluateList, which the host guarantees to execute right before the list of evaluate 1 (on the same queue or
    // on a queue ordered before it), with the caller inputs in the states SourceState tells. The core and the provider
    // record into it, then the core closes it and hands it back in SetPlanned. The host owns it, it stays valid until
    // the GPU executed it. Required of every host: the capture of set N + 1 may run on the GPU beside the evaluates of
    // set N, but the capture of set N + 2 must not run before the evaluates of set N are done. The generic capture's
    // copies are a ring of FGOverlapCore_Dx12::GenericSlots sets and a provider may still read the previous set's ones
    // for its history; dlssg-to-xefg keeps three frame slots the same way. The Streamline hosts get it from running the
    // capture list on sl's queue right before evaluate 1; the flip meter runs it on its own compute FG queue right
    // before evaluate 1, with the game's queue waiting for that queue, and a set it runs on the game's queue (no
    // capture list) waits for the FG queue first. After the provider's evaluate the list's pipeline state, root
    // signature and descriptor heaps are the provider's (it may run a compute pass on it): the host records nothing
    // into it, and the core closes it. nullptr: no capture list for this set. The capture then goes into the list of
    // evaluate 1, and the release can't come before it ends.
    virtual ID3D12GraphicsCommandList* BeginCapture(const FGOverlapSet& set) = 0;

    // Index 1, after the provider's evaluate 1 returned (or was skipped, or failed: inputsCaptured is false then),
    // before Evaluated for it
    virtual void SetPlanned(const FGOverlapPlan& plan) = 0;

    // Every evaluate, after the provider's evaluate returned or in its place
    virtual void Evaluated(const FGOverlapEvaluate& evaluate) = 0;

    // Index 1, right after SetPlanned: why the host releases the set no earlier than without the overlap whatever the
    // plan says, nullptr when it may release it where plan.releaseAfter says. For the status and its log.
    virtual const char* WhyNoRelease(const FGOverlapPlan& /* plan */) const { return nullptr; }

    // State providers expect the caller input in for the evaluate, parameter is its name ("DLSSG.Depth"). The generic
    // capture keeps its copies in it. The backbuffer in NON_PIXEL_SHADER_RESOURCE, the others in COPY_DEST.
    virtual D3D12_RESOURCE_STATES InputState(std::string_view parameter) const
    {
        return parameter == "DLSSG.Backbuffer" ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                               : D3D12_RESOURCE_STATE_COPY_DEST;
    }

    // State resource, the caller input of that name, is really in where the generic capture copies it: on the capture
    // list, or on evaluate 1's list right before the provider's evaluate. Only states a list of listType can name. The
    // flip meter transitions everything to InputState itself, before either list.
    virtual D3D12_RESOURCE_STATES SourceState(std::string_view parameter, ID3D12Resource* /* resource */,
                                              D3D12_COMMAND_LIST_TYPE /* listType */, bool /* onCaptureList */) const
    {
        return InputState(parameter);
    }
};

class FGOverlap
{
  public:
    // Config::FGOverlap and FGOverlapMaxFrames (0 = no limit). Any thread.
    static FGOverlapMode Mode();
    static uint32_t MaxFrames();

    // The host of evaluates that come on this thread: the one a ScopedHost made current, otherwise the Streamline
    // host (FGOverlapStreamlineHost_Dx12::Instance()), which the evaluates from sl.dlss_g go to. Never null.
    static IFGOverlapHost* CurrentHost();

    // Makes host the current one of this thread for its lifetime. The flip meter calls the evaluates itself, on its own
    // thread (FlipMeterFG_Dx12::Dispatch), and puts one around them. Nests; null keeps the current one.
    class ScopedHost
    {
        IFGOverlapHost* _previous = nullptr;
        bool _set = false;

      public:
        explicit ScopedHost(IFGOverlapHost* host);
        ~ScopedHost();

        ScopedHost(const ScopedHost&) = delete;
        ScopedHost& operator=(const ScopedHost&) = delete;
    };

    // Where a set of count generated frames is released, see FGOverlapPlan::releaseAfter. captured: its caller inputs
    // are captured. onCaptureList: into a capture list (FGOverlapPlan::capturedOnCaptureList, else into evaluate 1's
    // list). AfterCapture releases after the
    // capture list, AfterFirstFrame (or AfterCapture without a capture list) after evaluate 1. maxFrames > 0: the
    // game's next frame runs beside at most that many generated frames, the release moves to after evaluate count -
    // maxFrames at least. A release at or after count is no early release.
    static std::optional<uint32_t> ReleaseAfter(FGOverlapMode mode, bool captured, bool onCaptureList, uint32_t count,
                                                uint32_t maxFrames);

    static const char* TierName(FGOverlapTier tier);
};
