#pragma once

#include "FGOverlap.h"

// The host of the flip meter output's evaluates (FlipMeterFG_Dx12). The flip meter calls the evaluates itself,
// synchronously, from FlipMeterFG_Dx12::Dispatch on the game's present thread; it puts an FGOverlap::ScopedHost with
// Instance() around them, so the core calls this host for them, also for the sets that run on the game's queue.
//
// FlipMeterFG_Dx12 decides before it records a set whether the set's evaluates go to its FG queue (see
// FlipMeterFG_Dx12::Dispatch for the queues and fences) and tells this host with StartSet. Only then BeginCapture hands
// out a capture list: one of the FG queue's type (COMPUTE), because the capture list has to be of the evaluate list's
// type (the providers refuse another), which FlipMeterFG_Dx12 executes on the FG queue right before evaluate 1's list.
// Afterwards FlipMeterFG_Dx12 reads the plan back (Plan) and picks the release from it.
//
// The ring requirement of IFGOverlapHost::BeginCapture holds by construction: the capture lists and the evaluates of
// every set that has one run on the one FG queue, in order, so the capture of set N + 2 runs after the evaluates of
// set N + 1 and N.
//
// Lives until the process exits (the core keeps a raw pointer per set); one flip meter output exists at a time.
// Everything on the flip meter's dispatch thread.
class FGOverlapFlipMeterHost_Dx12 : public IFGOverlapHost
{
    // The list the set's evaluates are recorded into, the core's sets of other lists aren't this set's
    ID3D12GraphicsCommandList* _evaluateList = nullptr;

    // What BeginCapture hands out, null when the set runs on the game's queue
    ID3D12GraphicsCommandList* _captureList = nullptr;
    ID3D12CommandAllocator* _captureAllocator = nullptr;

    // BeginCapture reset _captureList and handed it out, SetPlanned didn't get it back closed (yet)
    bool _captureOpen = false;

    // StartSet got a capture list: the set's evaluates go to the FG queue, which can release the game's queue early
    bool _onFGQueue = false;

    bool _planned = false;
    FGOverlapPlan _plan {};
    uint32_t _evaluated = 0; // Evaluated calls of the set that reached the provider

  public:
    static FGOverlapFlipMeterHost_Dx12& Instance();

    const char* Name() const override { return "Flip Meter"; }

    ID3D12GraphicsCommandList* BeginCapture(const FGOverlapSet& set) override;
    void SetPlanned(const FGOverlapPlan& plan) override;
    void Evaluated(const FGOverlapEvaluate& evaluate) override;
    const char* WhyNoRelease(const FGOverlapPlan& plan) const override;

    // Before the first evaluate of a set recorded into evaluateList. captureList and captureAllocator (an allocator
    // free for recording, not the evaluate list's): what BeginCapture hands out for the set, both null for a set that
    // runs on the game's queue.
    void StartSet(ID3D12GraphicsCommandList* evaluateList, ID3D12GraphicsCommandList* captureList,
                  ID3D12CommandAllocator* captureAllocator);

    // After the set's evaluates. A capture list the core couldn't close is closed here, so it can be reset again.
    void EndSet();

    // The plan of the set's evaluate 1, null when the core made none for it (FGOverlap Off, evaluate 1 failed before
    // it)
    const FGOverlapPlan* Plan() const { return _planned ? &_plan : nullptr; }

    // Evaluates of the set the provider recorded
    uint32_t EvaluatedCount() const { return _evaluated; }
};
