#pragma once

#include "FGOverlap.h"

#include <sl.h>

// The host of the evaluates that come from a sl.dlss_g: the game's Streamline (FG Input DLSSG via Nvngx) and
// OptiScaler's own (FG Output DLSSG). It's FGOverlap::CurrentHost() unless the flip meter made itself current.
//
// Streamline runs the evaluates' command lists on a queue of its own and keeps the game's next frame behind all of
// them with two fences. Seen in a game (one game, 3X; version dependent, found at runtime, never assumed):
//   game queue: Signal(A, N); Wait(B, N).   sl's queue: Wait(A, N); Execute(evaluate lists); Signal(B, N);
//   Wait(A, N + 1).
// vtable hooks on ID3D12CommandQueue ExecuteCommandLists, Signal and Wait (put in on the first set planned with
// FGOverlap on, never removed) learn sl's queue (the one that executes lists Evaluated named), A, B and the game's
// queue from that pattern. Then:
// - The capture list BeginCapture handed out runs right before the list of evaluate 1, on the queue that executes it
//   and in the same ExecuteCommandLists call, whatever the plan says: the HUD copy is in it. It's kept until that list
//   runs or is recorded again, never dropped for its age.
// - A fence of the host, R, is signalled at the plan's release point on sl's queue (after the capture list, after the
//   list holding evaluate k, after the whole Execute call when other lists come in it), and right before every
//   Signal(B, v) on any queue, and from the CPU by a watcher thread once B reached v however sl signalled it.
// - The game queue's Wait(B, v) becomes Wait(R, v) while sets are being released. The reasoning why the game never
//   waits longer than without the hooks, nor for a value nobody signals, is in the .cpp.
// Nothing here is active before the hooks learned the pattern; with it not found after about 60 sets it logs that once
// and changes nothing. LOG_INFO once per state change, never per frame.
//
// Threads: BeginCapture, SetPlanned and Evaluated come on the evaluate's thread (Streamline's present thread) with the
// core's lock of the feature held, the queue hooks on any thread, the watcher on its own.
class FGOverlapStreamlineHost_Dx12 : public IFGOverlapHost
{
  public:
    // The one instance, never destroyed: hooks and Streamline may call into it until the process exits
    static FGOverlapStreamlineHost_Dx12& Instance();

    const char* Name() const override { return "Streamline"; }

    ID3D12GraphicsCommandList* BeginCapture(const FGOverlapSet& set) override;
    void SetPlanned(const FGOverlapPlan& plan) override;
    void Evaluated(const FGOverlapEvaluate& evaluate) override;
    const char* WhyNoRelease(const FGOverlapPlan& plan) const override;

    // Streamline hands images over in one of two ways (seen with 2.7.32, 2.14.1 and 2.14.16):
    // - tagged eValidUntilPresent: the tagged image itself, still in the state of the tag (ReportTag)
    // - any other lifecycle: a clone it made when the image was tagged, in COPY_DEST. The first set can still get the
    //   tagged image, so it's told by the image and not by the lifecycle
    // DLSSG.Backbuffer is its own copy, in COMMON until evaluate 1's list transitions it, after the capture list ran.
    D3D12_RESOURCE_STATES SourceState(std::string_view parameter, ID3D12Resource* resource,
                                      D3D12_COMMAND_LIST_TYPE listType, bool onCaptureList) const override;

    // An image tagged for D3D12, by the game (FG Input DLSSG via Nvngx) or by OptiScaler (FG Output DLSSG). Any thread,
    // also while FGOverlap is Off: a tag can stay in use for as long as the game doesn't replace it.
    static void ReportTag(const sl::ResourceTag& tag);

    // DLSSGState::inputsProcessingCompletionFence as slDLSSGGetState gave it, any thread, right after the call. Only
    // compared with the fence B the hooks learned and logged, for the user: nothing depends on it. Unwrapped at once,
    // only its pointers are kept, it may be destroyed afterwards. Nothing while FGOverlap is Off.
    static void ReportInputsFence(void* fence);

    // The last D3D12 frame generation feature was released (FGOverlapCore_Dx12::FeatureReleased): drops the fences,
    // capture lists and sets of the game's device, which would keep it alive, and learns the pattern again with the
    // next feature. Waits it substituted still resolve. Nothing when the host was never used.
    static void Forget();
};
