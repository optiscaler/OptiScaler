#pragma once

#include <framegen/IFGFeature.h>
#include <framegen/xefg/XeFG_DynamicMFG.h>

#include <proxies/Streamline_Proxy.h>

// The Streamline side of the DLSSG output, shared by the D3D12 and Vulkan ones
class DLSSG_Common : public virtual IFGFeature
{
  protected:
    sl::ViewportHandle _viewport { 0 };
    sl::FrameToken* _frameToken = nullptr;

    // Streamline's own max, over _maxInterpolationCount when an nvngx provider generates fewer frames
    int _streamlineMaxInterpolationCount = 1;

    // Streamline's own DMFG support, _supportsDMFG is it without a provider limit under Streamline's max
    bool _streamlineSupportsDMFG = false;

    // Nvngx_FG::Generation() and SwitchPending() _maxInterpolationCount was limited at
    uint64_t _providerState = UINT64_MAX;

    // Sent with every DLSSG options call. Picked at Activate, so a change goes through an FG restart: Deactivate's eOff
    // and the next eOn bracket it. One value for the whole Streamline, the mode must be the same for all viewports and
    // there's only _viewport.
    sl::DLSSGQueueParallelismMode _queueParallelism = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
    sl::DLSSGQueueParallelismMode _appliedQueueParallelism = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;

    // The last DLSSG options call returned eWarnOutOfVRAM, logged once until it's back under
    bool _overVRAMBudget = false;

    // What a Streamline game sent for the frame in each slot
    struct GameConstants
    {
        UINT64 frame = 0;
        std::optional<sl::Constants> constants;
    };
    GameConstants _gameConstants[BUFFER_COUNT];

    // The mode the next Activate uses. Only Vulkan can run eBlockNoClientQueues, D3D12 keeps blocking the game's
    // presenting queue.
    virtual sl::DLSSGQueueParallelismMode QueueParallelism()
    {
        return sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
    }

    // Before DLSSG is turned off: the game may change or destroy what was tagged right after, Streamline may still read
    // it when its queues don't block the game's
    virtual void WaitForTaggedInputs() {}

    // Dynamic MFG ([DLSSG] DynamicMFG): numFramesToGenerate follows the target, up to the Frame Gen setting
    XeFG_DynamicMFG _dynamic;

    // Max interpolation count and DMFG support, once the swapchain exists
    void QueryState();

    // _maxInterpolationCount is Streamline's limited to the nvngx providers in use
    void LimitToProvider();

    // Limits it again when the providers changed since, a switch can lower or raise it
    void FollowProvider();

    // The interpolation count the config asks for, clamped to what the output can generate
    int TargetCount() const;

    // DLSSG and Reflex options for the next present, Reflex optimizes with the game's markers when it has them.
    // False when Streamline refuses the DLSSG options, it keeps the previous ones and _framesToInterpolate stays.
    // window: the swapchain's, for Dynamic MFG's refresh rate and focus
    bool SetOptions(bool gameMarkersReachStreamline, HWND window);

    // Fills _frameToken and sends the frame's constants, pauses FG when Streamline refuses them
    bool SetConstants(int fIndex, uint32_t frameId, uint32_t mvWidth, uint32_t mvHeight);

    void PauseAfterError();

  public:
    // IFGFeature
    const char* Name() override final { return "DLSSG"; }
    feature_version Version() override final;
    void Activate() override final;
    void Deactivate() override final;
    bool SetInterpolatedFrameCount(UINT interpolatedFrameCount) override final { return true; }
    void SetGameConstants(const sl::Constants& constants) override final;
    bool UsesOwnDynamicMode() const override final;
};
