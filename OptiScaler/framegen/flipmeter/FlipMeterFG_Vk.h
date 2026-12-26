#pragma once

#include <framegen/IFGFeature_Vk.h>
#include <hooks/AmdVkFramePacing.h>

#include <NVNGX_Parameter.h>
#include <nvsdk_ngx_vk.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

// Frame generation output presenting through AMD's driver flip metering on Vulkan (AmdVkFramePacing.h).
// The generated frames come from the selected Nvngx replacement, which gets the same evaluate calls Streamline's
// DLSSG plugin makes.
//
// The driver only paces presents that follow their acquires one image at a time.
// So the game gets the driver's swapchain handle but renders into proxy images. At the game's present the
// replacement generates into images of the output on the game's queue. A presenter thread then, for every frame,
// acquires a swapchain image, copies the frame into it from a queue of its own, marks it for the driver and
// presents it in the frame index mode: the first at its time and the others half a frame step early, the driver holds
// their flips.
class FlipMeterFG_Vk : public virtual IFGFeature_Vk
{
  public:
    // Most generated frames per game frame
    static constexpr UINT MaxGenerated = 5;

    // What the menu shows about the driver's pacing
    struct Status
    {
        bool supported = false; // The driver has the frame pacing functions and a mode to use
        bool metering = false;
        AmdExtFlipMeterMode mode = AmdExtFlipMeterMode_Off;
        UINT generatedFrames = 0;
        UINT maxGeneratedFrames = 0; // The driver's
        bool coversOutput = true;
        bool presentModePaced = true;       // The swapchain's present mode leaves the pacing to the driver
        VkResult configResult = VK_SUCCESS; // Of the last vkSetFramePacingConfigAMD
        uint32_t configStatus = 0;
        uint32_t pacerType = AmdExtFlipMeterPacer_HwFlipQueue;
        VkResult markResult = VK_SUCCESS; // Of the last vkMarkFrameGenAMD, it doesn't tell whether flips are paced
    };

  private:
    enum Queues
    {
        PresentQueue,
    };

    // Driver
    PFN_vkGetFramePacingFeaturesAMD _getFeatures = nullptr;
    PFN_vkSetFramePacingConfigAMD _setConfig = nullptr;
    PFN_vkMarkFrameGenAMD _markFrameGen = nullptr;
    VkFramePacingFeaturesAMD _features {};
    bool _supported = false;

    HWND _hwnd = nullptr;
    VkPresentModeKHR _presentMode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> _images; // The swapchain's
    bool _canGenerate = false;    // The replacement can generate into images of the swapchain's format

    // What the game renders into instead of the swapchain's images
    struct Proxy
    {
        ImageCopy image;
        bool acquired = false; // By the game, until the presenter has copied it. Guarded by _presenterMutex
    };

    std::vector<Proxy> _proxies;

    // Proxies of swapchains the game replaced, it destroys those later
    std::unordered_map<VkSwapchainKHR, std::vector<Proxy>> _retired;

    UINT _generatedPerFrame = 0;
    bool _metering = false;
    bool _meteringDirty = true;
    bool _coversOutput = true;
    VkResult _configResult = VK_SUCCESS;
    uint32_t _configStatus = 0;
    uint32_t _pacerType = AmdExtFlipMeterPacer_HwFlipQueue;
    std::atomic<VkResult> _markResult = VK_SUCCESS; // Written by the presenter

    UINT64 _presentCount = 0;      // Game presents
    INT64 _qpcFrequency = 0;       // Ticks per second
    INT64 _lastGamePresentQpc = 0; // Start of the previous game present
    INT64 _averageFrameQpc = 0;    // Smoothed time between game presents
    bool _discontinuity = true;    // The previous game present had no generated frames

    // Nvngx replacement
    NVNGX_Parameters _parameters { API::Vulkan, false };
    NVSDK_NGX_Handle* _handle = nullptr;
    bool _ngxInited = false;
    bool _featureFailed = false;

    // What the feature was created for
    VkExtent2D _featureExtent {};
    VkFormat _featureFormat = VK_FORMAT_UNDEFINED;

    // The parameters only hold pointers to them
    float _cameraViewToClip[4][4] {};
    float _clipToCameraView[4][4] {};
    float _identity[4][4] {};
    NVSDK_NGX_Resource_VK _ngxBackbuffer {};
    NVSDK_NGX_Resource_VK _ngxDepth {};
    NVSDK_NGX_Resource_VK _ngxVelocity {};
    NVSDK_NGX_Resource_VK _ngxHudless {};
    NVSDK_NGX_Resource_VK _ngxOutput {};

    // The game's frame as the replacement reads it, without sRGB
    ImageCopy _backbufferCopy;
    ImageCopy _hudlessCopy;

    // What the replacement generates into. Two sets, the presenter still copies from one while the next game
    // frame's are generated.
    ImageCopy _outputs[2][MaxGenerated];
    UINT _outputSet = 0;

    // Signaled when the GPU is done with a game frame nothing was generated for
    static constexpr UINT DirectFences = 4;
    VkFence _directFence[DirectFences] {};
    UINT _directFenceIndex = 0;

    // The presenter's copy into a swapchain image, one of the ring per present
    struct PresentSlot
    {
        VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;        // Signaled when the copy is done
        VkSemaphore acquired = VK_NULL_HANDLE; // Signaled by the acquire of the swapchain image
        VkSemaphore copied = VK_NULL_HANDLE;   // Signaled by the copy, for the present
    };

    static constexpr UINT PresentSlots = 16;
    VkCommandPool _presentPool = VK_NULL_HANDLE;
    PresentSlot _presentSlots[PresentSlots] {};
    UINT _presentSlot = 0;

    // The present queue is used by the presenter and to signal what the game acquires with
    std::mutex _queueMutex;

    // What a game present hands the presenter
    struct QueuedFrame
    {
        uint32_t proxy = 0; // The game's frame
        UINT generated = 0; // Generated frames before the game's frame
        UINT outputSet = 0; // Where they are
        INT64 step = 0;     // QPC ticks between its frames
        uint32_t frameTimeNs = 0;
        bool metered = false; // The driver paces its flips
        bool discontinuity = false;
        UINT64 presentId = 0;
        VkFence fence = VK_NULL_HANDLE; // Signaled when the GPU is done with its frames
    };

    // The game's frames wait for the presenter when it's this many behind
    static constexpr size_t MaxQueued = 1;

    std::thread _presenter;
    std::mutex _presenterMutex;
    std::condition_variable _presenterCv;
    std::deque<QueuedFrame> _queued; // The front one is being presented
    bool _stopPresenter = false;
    std::atomic<VkResult> _lastResult = VK_SUCCESS;
    HANDLE _timer = nullptr;  // High resolution, for the presenter's waits
    INT64 _lastTargetQpc = 0; // Presenter: time the previous game frame's last frame was paced to

    // The presenter's use of the swapchain against config changes from the game's thread
    std::mutex _swapchainMutex;

    // Menus and loading screens keep presenting without frame generation inputs, after this many frames in a row
    // nothing gets generated or metered until they come back
    static constexpr UINT IdleAfterFrames = 4;
    UINT _framesWithoutInputs = 0;

    AmdExtFlipMeterMode Mode() const { return AmdExtFlipMeterMode_FrameIndex; }

    bool SupportsMode(AmdExtFlipMeterMode mode) const;
    bool CoversOutput() const;
    void SetGeneratedPerFrame(UINT count);
    void UpdateMetering();
    void ApplyConfig(bool enable);

    // Generated frames per game frame the output currently aims for
    UINT TargetCount() const;

    bool EnsureFeature(VkCommandBuffer cmdBuffer);
    void ReleaseFeature();
    void SetFrameParameters(int fIndex, const VkFGResource& depth, const VkFGResource& velocity,
                            const VkFGResource* hudless);

    // Generates the frames of a game present and submits them, fills in the frame for the presenter.
    // False when only the game's frame is to be presented.
    bool Dispatch(const VkPresentInfoKHR* pPresentInfo, QueuedFrame& frame);

    void PresenterLoop();
    VkResult PresentQueued(const QueuedFrame& frame);

    // Copies the image into the next swapchain image and presents that, marked with info when the driver paces it
    VkResult PresentImage(VkImage source, VkImageLayout layout, VkMarkFrameGenInfoAMD* info, VkFence* copyFence);

    bool CreatePresentResources();
    void DestroyPresentResources();
    void ReleaseProxies(std::vector<Proxy>& proxies);
    void WaitUntil(INT64 qpc) const;
    void FlushPresenter();
    void StopPresenter();

    void ReleaseSwapchainResources();

  public:
    // Most generated frames per game frame, limited by the replacement and the driver
    int MaxInterpolationCount() const;

    Status GetStatus() const
    {
        const bool paced = _presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ||
                           _presentMode == VK_PRESENT_MODE_MAILBOX_KHR ||
                           _presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;

        return { _supported,    _metering, Mode(),        _generatedPerFrame, _features.maxGeneratedFrames,
                 _coversOutput, paced,     _configResult, _configStatus,      _pacerType,
                 _markResult };
    }

    // IFGFeature
    const char* Name() override final { return "Flip Meter"; }
    feature_version Version() override final;

    bool Present() override final;
    void Activate() override final;
    void Deactivate() override final;
    void DestroyFGContext() override final;
    bool ReleaseSwapchain(HWND hwnd) override final;
    bool Shutdown() override final;
    bool SetInterpolatedFrameCount(UINT interpolatedFrameCount) override final { return true; }

    // IFGFeature_Vk
    void OnDeviceDestroyed() override final;
    bool CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                         const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain) override final;
    bool DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain,
                          const VkAllocationCallbacks* pAllocator) override final;
    VkResult GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                VkImage* pSwapchainImages) override final;
    VkResult AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore,
                              VkFence fence, uint32_t* pImageIndex) override final;
    VkResult QueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) override final;
    void SetHdrMetadata(VkDevice device, VkSwapchainKHR swapchain, const VkHdrMetadataEXT* pMetadata) override final;

    // The game's handle is the driver's swapchain
    bool HasDriverSwapchain() const override final { return true; }

    void EvaluateState(FG_Constants& fgConstants) override final;

    FlipMeterFG_Vk();
    ~FlipMeterFG_Vk() { Shutdown(); }
};
