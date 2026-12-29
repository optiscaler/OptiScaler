#pragma once

#include "FGOverlap.h"

#include <NVNGX_Parameter.h>

#include <d3d12.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// The capture of the FG overlap (FGOverlap.h), around one provider evaluate of Nvngx_FG::D3D12_EvaluateFeature.
//
// On index 1 of a set it picks the tier:
// - Cooperative: the provider reports OptiScaler.DLSSG.SupportsCaptureList (IFGNvngx::supportsCaptureList). Its
//   evaluate 1 gets OptiScaler.DLSSG.CaptureList, the host's capture list (null when the host gives none), and
//   OptiScaler.DLSSG.InputsCaptured = 0 and OptiScaler.DLSSG.CaptureListUsed = 0. The provider records every read of
//   the caller inputs of the whole set into the capture list and sets InputsCaptured = 1 and CaptureListUsed = 1.
//   InputsCaptured = 1 with CaptureListUsed 0 (no list, or a list it refused) says evaluates 2..n read no caller input:
//   the capture is in evaluate 1's own list. The table gets CaptureList null again after the call. A provider that
//   supports capture lists gets these three at index 1 of every set while FGOverlap is on, CaptureList null when the
//   set has no cooperative capture: it reads CaptureList only there and can't tell a stale pointer from a live one.
// - Generic (every other provider it can be used with): the caller inputs are copied into textures of OptiScaler's, on
// the capture list
//   or at the start of evaluate 1's list, and every evaluate of the set gets the copies in their parameters, the
//   caller's are put back after each call. The copies are in the state providers expect the input in
//   (IFGOverlapHost::InputState), the caller's image is copied from the state it's really in (SourceState). DLSSG.UI,
//   UIAlpha, NoWarp and BidirectionalDistortionField only for providers that read them
//   (IFGNvngx::readsExtraInputs); one image under two names is copied once.
// Then the host learns the plan (IFGOverlapHost::SetPlanned) and, for every evaluate, which list holds it.
//
// A set gets no capture, logged once per change of the reason, when:
// - the provider is NVIDIA's DLSSG: it gets the parameters as they are
// - its handle moved to another provider at index 1: the new feature is created on the evaluate's list, which runs
//   after the capture list, so a cooperative provider would record into resources not set up yet; the generic copies
//   would be the new feature's first history anyway
// - the game asks for more generated frames than the provider makes: LimitFrameCount skips evaluates, index 1 can be
//   one of them, and the provider's indices aren't the caller's
// - the reprojection over Nvngx FG is on: it reads the backbuffer, HUDLess, depth and motion vectors on every evaluate
//   of the set and writes the rendered frame into DLSSG.Backbuffer on the last one
// - the provider isn't cooperative and the generic capture is off
// - cooperative, but Fix broken visuals (NvngxFG MakeDepthCopy) is on: Nvngx_DllProxy copies DLSSG.Depth on every
//   evaluate's own list. The generic capture still works with it (the copy reads the generic copy).
// - generic, but the provider writes its outputs after the evaluate's list (IFGNvngx::dx12OutputsWrittenLater): it
//   reads its inputs on a device or list of its own at a time nothing here knows, so the copies could be reused under
//   it. A cooperative provider of that kind captures under its own responsibility and is supported.
// - the process exits
// What the wrapper records at index 1 that reads or changes caller inputs goes onto the capture list (InputsList):
// the HUD copy fixes HUDLess before anything captures it. DropDisabledInputs only changes parameters and runs before
// the capture. DLSSG.Reset from the game needs nothing: the capture copies what the provider reads, reset or not.
class FGOverlapCore_Dx12
{
  public:
    // Sets the generic copies are kept for: the set being generated and the one before it, which a provider may keep
    // as history by pointer, plus the next one being captured
    static constexpr uint32_t GenericSlots = 3;

    // What Nvngx_FG knows of the evaluate's provider and set, for index 1
    struct Conditions
    {
        std::string_view providerName;
        bool native = false;
        bool supportsCaptureList = false;
        bool outputsWrittenLater = false;
        bool readsExtraInputs = true;
        bool readsDistortionField = true;
        bool handleMoved = false;  // BeginEvaluate moved the handle to another provider in this evaluate
        bool countLimited = false; // LimitFrameCount gives the provider fewer frames than the caller asks for
        bool reprojection = false; // NvngxReprojection_Dx12::Enabled()
        bool exiting = false;
    };

    // Around one evaluate, on the evaluate's thread, with Nvngx_FG's shared lock of the handle held. Holds the core's
    // lock of the feature for its lifetime. With FGOverlap Off and no set in progress it does nothing at all.
    class Evaluate
    {
        struct Impl;
        std::unique_ptr<Impl> _impl; // null while nothing is done for the evaluate
        ID3D12GraphicsCommandList* _cmdList = nullptr;

      public:
        // feature: Nvngx_FG's handle, the key of the per feature state (FeatureReleased). frameIndex: the caller's
        // DLSSG.MultiFrameIndex
        Evaluate(ID3D12GraphicsCommandList* cmdList, const void* feature, NVSDK_NGX_Parameter* parameters,
                 uint32_t frameIndex, const Conditions& conditions);

        // The list for what the wrapper records at index 1 that reads or changes caller inputs (the HUD copy): the
        // capture list when the host gave one, cmdList otherwise (also when nothing is done). Recorded before the
        // provider's evaluate: after it, the capture list's pipeline state, root signature and descriptor heaps are the
        // provider's, so nothing is recorded into it then
        ID3D12GraphicsCommandList* InputsList() const;

        // The provider's evaluate should get DLSSG.Reset: the generic copies start with this set, a provider keeping
        // the previous set's inputs by pointer would still point at the caller's
        bool WantsHistoryReset() const;

        // Right before the provider's evaluate, after everything that changes the input parameters (the HUD copy,
        // DropDisabledInputs, the reprojection): the generic copies and their parameters, the cooperative parameters
        void BeforeProvider();

        // After the provider's evaluate (evaluated), or in place of it when it was skipped. Puts the caller's
        // parameters back, closes the capture list and tells the host. The destructor calls it when nobody did.
        void Done(bool evaluated, bool succeeded);

        ~Evaluate();

        Evaluate(const Evaluate&) = delete;
        Evaluate& operator=(const Evaluate&) = delete;
    };

    // The handle is released (Nvngx_FG's ReleaseFeature, its handle lock held exclusively): drops its state, the
    // copies go to DeferredRelease. With that the last feature's, the Streamline host and the pacer let go of the
    // game's device (FGOverlapStreamlineHost_Dx12::Forget, FGOverlapPacer::Forget).
    static void FeatureReleased(const void* feature);

    // Drops the copies made on the device
    static void DeviceDestroyed(IUnknown* device);

    // For the menu: what the last set got in a few words, empty before the first one with FGOverlap on. The log has
    // the long form
    static std::string Status();
};
