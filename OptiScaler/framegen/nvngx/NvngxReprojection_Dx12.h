#pragma once

#include <NVNGX_Parameter.h>

#include <d3d12.h>
#include <cstdint>
#include <mutex>

class Reproject;

// Reprojection together with the frame generation of the Nvngx FG providers (Nvngx_FG), DX12 only.
//
// The evaluates of one rendered frame are a set, DLSSG.MultiFrameIndex 1..MultiFrameCount. On the first one the
// rendered frame's warp is set up (FilloutStruct, from the camera and the other DLSSG parameters of the evaluate) and
// the provider gets a copy of HUDLess in place of DLSSG.Backbuffer, so it generates frames without UI. After each
// provider evaluate:
// - index 1: the depth mask, statistics and cache update of the rendered frame, and the latch of its transform
// - a generated frame in DLSSG.OutputInterpolated is warped with the blend of the previous rendered frame's transform
//   and this one's, and gets the UI of the real backbuffer over it
// - the last index: the rendered frame is warped into DLSSG.OutputReal, or into DLSSG.Backbuffer when there is none
// A provider that writes its outputs after the evaluate's command list (IFGNvngx::dx12OutputsWrittenLater) gets its
// passes recorded the same way into a list that runs after its writes, see FollowUpLists_Dx12.
// Without HUDLess or Depth, or while the reprojection pauses, the providers get the parameters as they are and nothing
// they read or write is touched.
class NvngxReprojection_Dx12
{
  public:
    // Around one provider evaluate of Nvngx_FG::D3D12_EvaluateFeature
    class Evaluate
    {
        std::unique_lock<std::mutex> _lock;
        ID3D12GraphicsCommandList* _cmdList = nullptr;
        NVSDK_NGX_Parameter* _parameters = nullptr;
        uint32_t _frameIndex = 0;
        bool _interpolationTime = false;
        bool _outputsWrittenLater = false;

        // DLSSG.Backbuffer and DLSSG.UI as the caller had them, put back after the provider's evaluate
        bool _swapped = false;
        ID3D12Resource* _backbuffer = nullptr;
        ID3D12Resource* _ui = nullptr;

        void Restore();

        // The passes of Done into cmdList, providerGotClean: the provider's evaluate ran on the image without UI
        void Record(ID3D12GraphicsCommandList* cmdList, bool providerGotClean, bool succeeded);

      public:
        // frameIndex: the caller's DLSSG.MultiFrameIndex. historyReset: the provider has no history of the frames
        // before. interpolationTime: the provider follows FrameInterpolation.InterpolationTime. outputsWrittenLater:
        // see IFGNvngx::dx12OutputsWrittenLater. allowed: false while the process exits
        Evaluate(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* parameters, uint32_t frameIndex,
                 bool historyReset, bool interpolationTime, bool outputsWrittenLater, bool allowed);

        // After the provider's evaluate (evaluated), or in place of it when it was skipped. The index and count in the
        // parameters are still the ones the provider got
        void Done(bool evaluated, bool succeeded);

        ~Evaluate();

        Evaluate(const Evaluate&) = delete;
        Evaluate& operator=(const Evaluate&) = delete;
    };

    // Enabled for the Nvngx FG providers, Config::FGReprojectionEnabled
    static bool Enabled();

    // The cameras of the rendered frames have to be published from the game's Streamline constants: FG input NvngxFG
    // has no FG output that would do it
    static bool WantsRenderedCameras();

    static void DeviceDestroyed(IUnknown* device);
    static void FeatureReleased();

    // For the menu
    static bool Available();            // Nvngx FG is managed on DX12, the reprojection can be turned on for it
    static bool IsRunning();            // evaluates come in with the reprojection on
    static bool IsReprojectionActive(); // the frames of the last set were warped
    static const Reproject* GetReproject();
    static uint64_t TimeSinceSimStartNs();
};
