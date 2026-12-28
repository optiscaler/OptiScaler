#pragma once

#include "SysUtils.h"
#include "FlipMeterFollow.h"

#include <hooks/AmdExtFlipMeter.h>

#include <dxgi1_6.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <condition_variable>
#include <deque>
#include <expected>
#include <filesystem>
#include <mutex>
#include <thread>

class OwnedMutex;

// Swapchain proxy that shows generated frames, paced by AMD's driver flip metering where it can.
//
// The game renders to buffers owned by the proxy and frame generation writes to buffers of the proxy. A game present
// copies the game's frame aside and hands the frame over to a presenter thread, which copies the generated frames and
// then the game's frame to the real swapchain and presents them.
//
// The driver paces the flips in exclusive fullscreen and windows covering their whole output. It measures the game's
// frame time itself and ignores the target times it gets. The multipliers use its adaptive mode below the display's
// refresh rate, from there on and at a constant frame rate the frame index mode is used, both with at most as many
// generated frames as its registry setting Gmx_DriverFramePacingMaxGenFrames allows (default 1). It loses the pacing
// when too many presents wait for their flip, so from 3X on the presenter sends the first at its time and the others
// half a frame step early. When the driver keeps refusing the flips the presenter sends every frame at its time
// instead. Without a metering config only the game's frames are shown, except at a constant frame rate, which the
// presenter paces itself.
//
// At a constant frame rate with the driver's pacing the presenter makes the driver's frames itself: groups of the
// most presents the driver paces. A group's first present isn't held, it flips when it gets through the GPU's queue
// behind the game's work, a few ms after it is sent and a different time for every group. The driver times the
// group's held flips from there, so each group lands as a whole that much off the presenter's clock, and sent by
// that clock alone the picture would jump at every group's start. The presenter therefore looks where the driver put
// a group (FlipMeterFollow) and sends the next one that much later or earlier, which continues the group's timeline
// (Follow). The held presents go out most of a step before their time (HeldLead): the driver holds them anyway, and
// one that arrives after its slot's time flips late.
//
// At a constant rate the frames show a latency after their content's time, which the presenter keeps as low as the
// game's frames allow. When it can come down, a group's frames are all the same bit less than a step apart, which
// the group's frame time tells the driver, so the driver goes on pacing them. The game's present returns when the
// GPU is about to be done with the frame it queued (ReleaseGame): the game's next frame then doesn't wait behind it,
// which would be latency as well.
class DECLSPEC_UUID("6d0a3c0e-4c6b-4a5e-9d3f-0c5d1f6f1b77") FlipMeterSwapChain final : public IDXGISwapChain4
{
  public:
    // High priority queue for the real swapchain, its presents and copies then don't wait behind the game's frames
    // when the GPU is the bottleneck.
    static Microsoft::WRL::ComPtr<ID3D12CommandQueue> CreatePresentQueue(ID3D12CommandQueue* gameQueue);

    // Takes over the caller's reference of real, which has to be made on presentQueue. queue is the game's.
    // Null when the driver has no usable flip metering for the swapchain, real is left to the caller then.
    static FlipMeterSwapChain* Create(IDXGISwapChain* real, ID3D12CommandQueue* queue, ID3D12CommandQueue* presentQueue,
                                      HWND hwnd, UINT gameBufferCount);

    // Real swapchains get extra buffers when needed, a game frame queues more than one present
    static constexpr UINT MinRealBuffers = 3;

    // Buffer the game presents next, in PRESENT state
    ID3D12Resource* GameBuffer() const { return _buffers.empty() ? nullptr : _buffers[_index]; }

    // Output for a generated frame of the next present, kept in UNORDERED_ACCESS state. Null when it can't be made.
    // Waits until the presenter is done with the buffers of the game frame before last, and makes writer (the game's
    // queue when null) wait for the presenter's copies of them.
    ID3D12Resource* GeneratedBuffer(UINT index, ID3D12CommandQueue* writer = nullptr);

    // How many generated buffers the next present shows before the game's frame, in buffer order, and whether it shows
    // the game's frame after them
    void SetGeneratedFrames(UINT count, bool showReal = true)
    {
        _pendingGenerated = count;
        _pendingShowReal = showReal;
    }

    // The generated frames of the next present are made on another queue than the game's (the FG overlap of
    // FlipMeterFG_Dx12): they are done once fence reaches value. The presenter waits for that before it copies them,
    // WaitForGpu too. Without a call the game's queue made them, before the game's present.
    void SetGeneratedFence(ID3D12Fence* fence, UINT64 value);

    // Constant frame rate: each game present shows the frames falling into its interval a fixed period apart. The
    // driver's modes spread generatedFrames + 1 presents over the time between its frames' first presents, so with
    // metering the presenter makes its own driver frames of the output (MeteredFrames), otherwise it paces every
    // present itself. fps 0 turns it off.
    void SetTargetFps(float fps);
    bool IsConstantRate() const { return _targetPeriodQpc != 0; }

    // Most frames a game present shows at a constant rate, each needs a generated buffer per set, plus one for frames
    // generated only for the replacement's state
    static constexpr UINT MaxConstantFrames = 8;

    // Positions of the frames the next present shows at a constant rate, in (0, 1] of the time since the previous call,
    // 1 being the game's frame. Called once per game frame, positions holds MaxConstantFrames.
    UINT PlanConstantFrames(float* positions);

    // Generated frames per game frame, at most MaxGeneratedFrames. 0 turns the metering off.
    void SetGeneratedPerFrame(UINT count);

    // Generated frames per game frame the driver paces, its Gmx_DriverFramePacingMaxGenFrames registry setting
    UINT MaxGeneratedFrames() const { return _caps.maxGeneratedFrames; }

    // Writes a .reg file next to the game's exe that sets Gmx_DriverFramePacingMaxGenFrames to generatedFrames in the
    // driver key of this swapchain's GPU. The file's path, or why it couldn't.
    std::expected<std::filesystem::path, std::string> WriteMaxGenFramesRegFile(UINT generatedFrames) const;

    bool IsMetering() const { return _metering; }

    // What the menu shows about the driver's pacing
    struct Status
    {
        bool metering = false;
        AmdExtFlipMeterMode mode = AmdExtFlipMeterMode_Off;
        UINT generatedFrames = 0;
        bool coversOutput = true;
        HRESULT configResult = S_OK; // Of the last SetConfig
        UINT32 configStatus = AmdExtFlipMeterStatus_Ok;
        UINT32 pacerType = AmdExtFlipMeterPacer_HwFlipQueue;
        HRESULT presentResult = S_OK; // Of the last flip meter Present, about the flip before it
        UINT32 presentStatus = AmdExtFlipMeterStatus_Ok;
        double latencyMs = 0; // At a constant rate, from a frame's content time to its present
        // How far the time between two flips is from the usual one on average, 0 when the driver doesn't tell
        double flipErrorMs = 0;
        bool ofVkd3dProton = false; // Instead of AMD's driver
    };

    Status GetStatus() const
    {
        return { _metering,
                 Mode(),
                 MeteredFrames(),
                 _coversOutput,
                 _configResult,
                 _configStatus,
                 _pacerType,
                 _presentResult,
                 _presentStatus,
                 IsConstantRate() ? (double) _latencyQpc * 1000.0 / _qpcFrequency : 0.0,
                 _flipErrorQpc * 1000.0 / _qpcFrequency,
                 _ofVkd3dProton };
    }

    bool SupportsMode(AmdExtFlipMeterMode mode) const;

    // Turns the metering off and frees the buffers, the proxy can't present afterwards.
    // Leaves the reference of the real swapchain to whoever destroys it.
    void Shutdown();

    // The presenter's real presents go through the overlay, it must be idle or stopped before its render targets go
    void FlushPresenter();
    void StopPresenter();

    // The next game present shows its frame on the game's thread, unless that thread holds fgMutex or the presenter
    // isn't idle. Only that one, the presenter takes the frames after it.
    void PresentNextInline(OwnedMutex* fgMutex);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override;

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override;

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                            UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override;

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override;
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags,
                                       const DXGI_PRESENT_PARAMETERS* pPresentParameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported(void) override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override;

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject(void) override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override;

    // IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex(void) override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                     UINT* pColorSpaceSupport) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                             UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                             IUnknown* const* ppPresentQueue) override;

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override;

  private:
    FlipMeterSwapChain() = default;
    ~FlipMeterSwapChain() = default;

    // Copies on _queue from one thread, an allocator is reused once its copies are done
    struct CopyContext
    {
        ID3D12GraphicsCommandList* list = nullptr;
        ID3D12CommandAllocator* allocators[BUFFER_COUNT] {};
        UINT64 allocatorValues[BUFFER_COUNT] {};
        UINT allocator = 0;
        ID3D12Fence* fence = nullptr;
        HANDLE event = nullptr;
        UINT64 value = 0;

        bool Create(ID3D12Device* device, const wchar_t* name);
        void Release();

        // Waits for the next allocator's previous copies and resets it, End has to follow
        bool Begin();

        // Signals the copies since Begin, returns the fence value they're done at
        UINT64 End(ID3D12CommandQueue* queue);
    };

    // What a game present hands the presenter
    struct QueuedFrame
    {
        UINT set = 0;       // of _generated and _realCopies
        UINT generated = 0; // generated frames before the game's frame
        INT64 step = 0;     // QPC ticks between its frames
        UINT32 frameTimeNs = 0;
        bool metered = false;                  // the driver paces its flips
        bool cpuPaced = false;                 // every frame waits for its time, constant frame rate
        bool fixedRate = false;                // the flip meter does that waiting
        bool showReal = true;                  // the game's frame follows the generated ones
        INT64 ticks[MaxConstantFrames + 1] {}; // at a constant rate, the content time of each frame
        bool discontinuity = false;
        UINT64 presentId = 0;
        UINT syncInterval = 0;
        UINT flags = 0;
        UINT64 readyValue = 0; // _gameCopies fence value its frames are ready at
        INT64 queuedQpc = 0;
        // The generated frames are done once this reaches generatedValue as well, see SetGeneratedFence
        Microsoft::WRL::ComPtr<ID3D12Fence> generatedFence;
        UINT64 generatedValue = 0;
    };

    bool CreateObjects();
    bool CreateBuffers();
    void ReleaseBuffers();
    void WaitForGpu();

    HRESULT PresentFrames(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* presentParameters);
    HRESULT Resize(UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* nodeMasks,
                   IUnknown* const* presentQueues);
    bool Copy(CopyContext& context, ID3D12CommandQueue* queue, ID3D12Resource* source,
              D3D12_RESOURCE_STATES sourceState, ID3D12Resource* target, D3D12_RESOURCE_STATES targetState);

    // A copy of the game's frame, kept in COPY_SOURCE state
    ID3D12Resource* RealCopy(UINT set);

    void PresenterLoop();
    HRESULT PresentQueued(const QueuedFrame& frame);
    void WaitUntil(INT64 qpc, HANDLE timer) const;

    // At a constant rate, keeps the game's presents evenly spaced, sets _presentReturnQpc. A present that was held for
    // the GPU returns right away.
    void PaceGame(bool released = false);

    // At a constant rate, holds the game's present after it queued a frame so that its next frame gets to the GPU as
    // the GPU finishes this one. True when it held the present for that.
    bool ReleaseGame(const QueuedFrame& frame);

    // Thread that notes when the GPU is done with each game frame
    void DoneLoop();
    void StopDoneWatcher();
    // When the GPU was done with the game's frames of a _gameCopies fence value, 0 when that wasn't seen (yet)
    INT64 DoneTime(UINT64 value) const;
    // Waits for the presenter to be done with a set and makes queue (the game's when null) wait for its copies of it
    void WaitForSet(UINT set, ID3D12CommandQueue* queue = nullptr);
    // Waits on _presenterCv for done, handling the messages the presenter's real Present can wait for
    template <typename Predicate> void WaitForPresenter(std::unique_lock<std::mutex>& lock, Predicate done);
    void HandleSentMessages();

    // Thread that notes when the GPU is done with the copy of a group's first frame
    void StamperLoop();
    void StopStamper();

    // Every frame of a game present needs a back buffer of its own while the previous frame is still shown
    UINT RealBufferCount() const { return std::max({ _gameBufferCount, MinRealBuffers, MeteredFrames() + 2 }); }

    // Generated frames per driver frame. At a constant rate the driver's frames don't follow the game's: the presenter
    // counts its presents in groups of the most the driver paces plus one. The driver flips the first of a group when
    // it arrives and holds the others for the last time between first presents divided by the group size, the target's
    // period when the first ones come on time.
    UINT MeteredFrames() const { return IsConstantRate() ? _caps.maxGeneratedFrames : _generatedPerFrame; }
    void GrowRealBuffers();

    // The adaptive mode also holds a game frame's first present, which evens out when the game's frames come. From the
    // display's refresh rate on, the held flips get replaced by the next ones and far fewer frames are seen. The
    // groups of a constant rate are timed by the presenter, their first presents have to flip when they're sent.
    AmdExtFlipMeterMode Mode() const
    {
        if (IsConstantRate() && _ofVkd3dProton && SupportsMode(AmdExtFlipMeterMode_FixedRate))
            return AmdExtFlipMeterMode_FixedRate;

        return IsConstantRate() || _aboveRefresh ? AmdExtFlipMeterMode_FrameIndex : AmdExtFlipMeterMode_Adaptive;
    }

    // Whether the game's frame rate times the multiplier reaches the display's refresh rate
    void UpdateAboveRefresh();

    // Presenter: takes the flips the driver recorded since the last call
    void ReadFlips(INT64 step);

    bool CoversOutput() const;
    void UpdateMetering();
    void ApplyConfig(bool enable);

    IDXGISwapChain* _real = nullptr;
    IDXGISwapChain1* _real1 = nullptr;
    IDXGISwapChain2* _real2 = nullptr;
    IDXGISwapChain3* _real3 = nullptr;
    IDXGISwapChain4* _real4 = nullptr;

    ID3D12CommandQueue* _queue = nullptr;        // The game's
    ID3D12CommandQueue* _presentQueue = nullptr; // The real swapchain's and the presenter's copies
    ID3D12Device* _device = nullptr;
    HWND _hwnd = nullptr;
    LONG _refcount = 1;

    // What the game renders to and asks for, the real swapchain can have more buffers
    std::vector<ID3D12Resource*> _buffers;
    UINT _gameBufferCount = 0;
    UINT _realBufferCount = 0;
    UINT _index = 0;

    // Sets of buffers, the game fills one while the presenter shows the others. Two, at a constant rate as many as the
    // presenter holds on to, up to MaxSets: it runs on its own clock and the game shouldn't wait for it
    static constexpr UINT MaxSets = 8;
    static constexpr INT64 SetIdleSeconds = 3; // A set above two unused for this long is freed
    UINT _setCount = 2;
    INT64 _setUsedQpc[MaxSets] {};
    UINT NextSet();
    // The set of the game's present in progress, picked when it's first needed: by then the presenter may be done with
    // one it still showed when the previous present returned
    UINT CurrentSet();
    std::vector<ID3D12Resource*> _generated[MaxSets];
    ID3D12Resource* _realCopies[MaxSets] {};
    UINT _set = 0;
    bool _setChosen = false;
    std::atomic<UINT> _pendingGenerated = 0;
    std::atomic<bool> _pendingShowReal = true;

    // SetGeneratedFence's for the next present, and the newest one any present got for WaitForGpu
    std::mutex _generatedFenceMutex;
    Microsoft::WRL::ComPtr<ID3D12Fence> _pendingGeneratedFence;
    UINT64 _pendingGeneratedValue = 0;
    Microsoft::WRL::ComPtr<ID3D12Fence> _lastGeneratedFence;
    UINT64 _lastGeneratedValue = 0;

    INT64 _targetPeriodQpc = 0; // Constant frame rate, 0 when off
    INT64 _constantPhase = 0;   // PlanConstantRate's
    INT64 _lastPlanQpc = 0;
    INT64 _planTicks[MaxConstantFrames] {}; // Content times of the planned frames
    UINT _planCount = 0;
    bool _planned = false; // The next present was planned

    // Presenter at a constant rate: frames show at their content time plus this. It grows when a game frame comes
    // late, to half a step of slack for that frame. When the least slack of the last LatencyWindow game frames, from
    // when the GPU was done with them, is over LatencySlack plus half a step, it shrinks until that is LatencySlack.
    // Late frames are some ms later than the least of most windows, with less room between growing and shrinking
    // every shrink would be followed by a late frame. After a hitch it starts over from the newest game frame when more
    // than MaxBacklog wait behind, or from this one when it's ready more than MaxSlackMs early, the frames whose time
    // passed are skipped.
    static constexpr UINT LatencyWindow = 128;
    // The slack the latency keeps for the game frame with the least of it, in steps: from when the GPU is done with a
    // game frame to the time of its first frame. A game frame's first present goes out HeldLead before its time when
    // the driver holds it, so with less slack than that some go out late, and one that misses its slot isn't shown.
    static constexpr double LatencySlack = 1.0;
    static constexpr size_t MaxBacklog = 3;
    static constexpr INT64 MaxSlackMs = 100;
    INT64 _latencyQpc = 0;
    INT64 _latencyDrainQpc = 0; // Latency to come off, a bit per frame
    // The most that comes off with one frame is a step divided by these: in a group the driver paces, whose frames
    // then show 3% faster, and otherwise
    static constexpr INT64 GroupDrainSteps = 32;
    static constexpr INT64 DrainSteps = 16;
    // Presenter: what comes off the latency with every frame of the group in progress. The same for all of them, so
    // the group's frames are evenly spaced and the driver can pace them: a step minus this apart.
    INT64 _groupDrainQpc = 0;
    INT64 _minSlackQpc = INT64_MAX;
    UINT _latencyFrames = 0;
    INT64 _presentReturnQpc = 0;    // When the previous game present returned
    UINT64 _previousReadyValue = 0; // _gameCopies fence value of the previous game present's frames
    double _gameAverageQpc = 0;     // PaceGame: smoothed time the game takes between its presents

    // ReleaseGame, game thread
    static constexpr double ReleaseMarginMinMs = 1.0;
    static constexpr double ReleaseMarginStartMs = 2.0;
    static constexpr double ReleaseMarginUpMs = 0.3;    // Added when the GPU ran out of work
    static constexpr double ReleaseMarginDownMs = 0.01; // Taken off per frame when it didn't
    static constexpr double ReleaseEvenMs = 0.75;       // How far a hold's end moves for an even return
    INT64 _previousQueuedQpc = 0;                       // When the previous game present queued its frame
    INT64 _previousDoneQpc = 0;                         // When the GPU was done with the frame before that one
    double _gpuWorkQpc = 0;                             // Smoothed time the GPU works on a game frame
    double _gameCpuQpc = 0; // Smoothed time from a present's return to the next frame being queued
    double _gameCpuDeviationQpc = 0;
    double _releaseMarginQpc = 0; // How long before the GPU runs out of work the next frame should get there
    bool _released = false;       // The previous present was held by ReleaseGame
    HANDLE _releaseEvent = nullptr;

    // Written by the done watcher: when the GPU got to a fence value of _gameCopies, value first set to 0 while the
    // time changes
    struct DoneStamp
    {
        std::atomic<UINT64> value = 0;
        std::atomic<INT64> qpc = 0;
    };
    static constexpr UINT DoneStamps = 64;
    DoneStamp _doneStamps[DoneStamps];
    std::thread _doneWatcher;
    HANDLE _doneWake = nullptr;              // A frame was queued, or the watcher has to stop
    HANDLE _doneEvent = nullptr;             // The GPU got to the value the watcher waits for
    static constexpr DWORD DoneWaitMs = 100; // The watcher looks whether it has to stop this often
    std::atomic<UINT64> _doneQueued = 0;     // Fence value of the newest game frame
    std::atomic<bool> _stopDoneWatcher = false;

    // Presenter: place in its group of driver frames at a constant rate, and the group's presentId
    UINT _groupSlot = 0;
    UINT64 _groupId = 0;
    bool _groupCpuPaced = false; // The driver restarts with this group, its presents wait for their time
    // The next frame shown starts a group the driver has to restart with, kept until a frame carries it
    bool _groupRestart = false;

    CopyContext _gameCopies;      // Game thread: its frames to _realCopies, also waits for the GPU
    CopyContext _presenterCopies; // Presenter thread: frames to the real back buffers

    std::thread _presenter;
    std::mutex _presenterMutex;
    std::condition_variable _presenterCv;
    std::deque<QueuedFrame> _queued; // The front one is being presented
    UINT _setBusy[MaxSets] {};       // Queued frames per set
    UINT64 _setReleased[MaxSets] {}; // _presenterCopies fence value the presenter's copies of a set are done at
    bool _stopPresenter = false;
    bool _presentingInline = false;           // The game's thread presents the queued frame, the presenter leaves it
    OwnedMutex* _inlineFgMutex = nullptr;     // Set for PresentNextInline
    std::atomic<bool> _inRealPresent = false; // The presenter is in a real Present, which can wait for the game
    bool _sentMessageLogged = false;
    std::atomic<HRESULT> _lastResult = S_OK;
    HANDLE _timer = nullptr;      // High resolution, for the presenter's waits
    HANDLE _gameTimer = nullptr;  // The same for the game thread's
    HANDLE _readyEvent = nullptr; // Presenter's wait for a frame's copies
    INT64 _lastTargetQpc = 0;     // Presenter: time the previous game frame's last frame was paced to

    IAmdExtFlipMeter* _flipMeter = nullptr;
    AmdExtFlipMeterCaps _caps {};
    UINT _generatedPerFrame = 0;
    bool _metering = false;
    bool _meteringDirty = true;
    bool _coversOutput = true;
    int _refreshRate = 0; // The display's
    bool _aboveRefresh = false;
    UINT64 _rateCheckPresent = 0; // Game present the frame rate was last looked at, and its time
    INT64 _rateCheckQpc = 0;
    HRESULT _configResult = S_OK;
    UINT32 _configStatus = AmdExtFlipMeterStatus_Ok;
    UINT32 _pacerType = AmdExtFlipMeterPacer_HwFlipQueue;
    std::atomic<HRESULT> _presentResult = S_OK; // Written by the presenter
    std::atomic<UINT32> _presentStatus = AmdExtFlipMeterStatus_Ok;

    // Presenter: presents in a row the driver refused to pace. A few are normal after a config change, from
    // MaxRefusedPresents on the presenter paces the frames itself.
    static constexpr UINT MaxRefusedPresents = 8;
    UINT _refusedPresents = 0;

    // Presenter: the driver's flip history. Each metered present is tagged with a count to find its flip by.
    bool _hasFlipHistory = false;
    // vkd3d-proton's flip meter holds any number of presents, the presenter doesn't have to send them one after the
    // other. At a constant rate it shows them at their target times, which AMD's driver ignores.
    bool _ofVkd3dProton = false;
    // How many steps before their time presents are sent then
    static constexpr INT64 FixedRateLead = 3;
    UINT32 _flipTag = 0;
    UINT64 _lastFlipQpc = 0;
    double _flipIntervalQpc = 0; // Smoothed time between flips
    double _flipErrorQpc = 0;    // Smoothed distance of the times between flips from it

    UINT64 _presentCount = 0;      // Game presents
    INT64 _qpcFrequency = 0;       // Ticks per second
    INT64 _lastGamePresentQpc = 0; // Start of the previous game present
    INT64 _averageFrameQpc = 0;    // Smoothed time between game presents
    bool _discontinuity = true;    // The previous game present had no generated frames

    // Pacing of the groups at a constant rate with the driver's pacing.
    //
    // How much of the previous group's distance from the usual offset a group's presents are sent later by, see
    // FlipMeterFollow. 0 would send every group on the presenter's own clock, 1 continue the previous group's
    // timeline. Below 1 the groups drift back to the presenter's clock, at 1 the measurement's own error adds up.
    static constexpr double Follow = 0.75;
    static constexpr double MaxFollowShiftMs = 3.0;
    // How long before its time a held present of a group is sent, in steps. The driver holds it until its slot's
    // time, which it counts from the group's first flip and not from the presenter's clock, so the earlier it's there
    // the fewer come too late for their slot. It has to arrive after the driver let the flip before it go, a step
    // earlier.
    static constexpr double HeldLead = 0.9;

    // Presenter: where the driver put the groups, and how much later the group in progress is sent for it
    FlipMeterFollow _follow;
    INT64 _groupShift = 0;
    std::atomic<bool> _followReset = false; // The swapchain's presents start over

    // Signaled on the present queue after the copy of a group's first frame, whose time tells _follow where the
    // driver puts the group
    ID3D12Fence* _firstFence = nullptr;
    UINT64 _firstValue = 0;
    std::thread _stamper;
    HANDLE _stampEvent = nullptr;            // Set when the copy the stamper waits for is done, and to stop it
    std::atomic<bool> _stampPending = false; // A copy is being waited for, its group is in the one below
    std::atomic<bool> _stopStamper = false;
    UINT64 _stampGroup = 0;
    // The last copy the stamper saw done, for _follow
    std::atomic<INT64> _stampedQpc = 0;
    std::atomic<UINT64> _stampedGroup = 0;
};
