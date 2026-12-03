#pragma once
#include "SysUtils.h"
#include <framegen/IFGFeature_Vk.h>
#include <framegen/dlssg/DLSSG_Common.h>

#include <array>
#include <mutex>
#include <unordered_set>

// DLSSG_Common overriding IFGFeature next to the API base is intended (C4250)
#pragma warning(push)
#pragma warning(disable : 4250)

// DLSSG through OptiScaler's own Streamline, the game's swapchain calls go through Streamline's versions of them
class DLSSG_Vk : public virtual IFGFeature_Vk, public DLSSG_Common
{
  private:
    struct
    {
        PFN_vkCreateSwapchainKHR createSwapchain = nullptr;
        PFN_vkDestroySwapchainKHR destroySwapchain = nullptr;
        PFN_vkGetSwapchainImagesKHR getSwapchainImages = nullptr;
        PFN_vkAcquireNextImageKHR acquireNextImage = nullptr;
        PFN_vkQueuePresentKHR queuePresent = nullptr;
        PFN_vkSetHdrMetadataEXT setHdrMetadata = nullptr;
    } _sl;

    // Streamline is set up on the first device that creates a swapchain, until that device is destroyed
    VkDevice _slDevice = VK_NULL_HANDLE;
    std::unordered_set<VkSwapchainKHR> _slSwapchains;

    // The current swapchain's window, for Dynamic MFG
    HWND _window = nullptr;

    // What Streamline needs from the game's device, the extra queues are graphics ones first, then compute ones
    uint32_t _graphicsQueueCount = 0;
    uint32_t _computeQueueCount = 0;
    std::vector<std::string> _requiredExtensions;
    std::vector<std::string> _requiredFeatures12;
    std::vector<std::string> _requiredFeatures13;
    std::vector<const char*> _deviceExtensions;

    bool SetupStreamline(VkDevice device);
    void ShowSurface(VkSurfaceKHR surface);
    void AddExtensions(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo);
    void EnableFeatures(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo);

    // The menu changes the count without an FG restart, one that Streamline refuses gets one restart and is
    // dropped when that doesn't help either
    enum class CountRestart
    {
        None,
        Requested,
        Done
    };
    CountRestart _countRestart = CountRestart::None;

    bool Dispatch();
    bool TagResources(int fIndex);

    // DLSSGQueueParallelismMode::eBlockNoClientQueues (Config::FGOverlap not Off): Streamline's queues no longer block
    // the game's, which then can rewrite what DLSSG still reads. What is covered and how is at DLSSG_Vk::Dispatch.

    // Streamline's DLSSGState::inputsProcessingCompletionFence, a timeline semaphore, with the value it had after the
    // present of the frame last tagged from each slot (0: nothing to wait for). Written on the present thread, read on
    // the game's render thread too.
    std::mutex _inputsMutex;
    VkSemaphore _inputsFence = VK_NULL_HANDLE;
    uint64_t _slotInputsValue[BUFFER_COUNT] {};
    uint64_t _lastInputsValue = 0;

    // The fence is used only once it was seen with an advancing value and answered vkGetSemaphoreCounterValue, until
    // then and after a failure the mode stays eBlockPresentingClientQueue
    bool _inputsFenceValid = false;
    uint32_t _probePresents = 0;
    uint32_t _probeAdvances = 0;
    uint64_t _probeValue = 0;
    bool _overlapFailed = false;
    bool _overlapWanted = false;

    PFN_vkWaitSemaphores _waitSemaphores = nullptr;
    PFN_vkGetSemaphoreCounterValue _getSemaphoreCounterValue = nullptr;

    // The game's own images of a frame (tagged valid until present) copied on the game's queue at the present, the
    // game rewrites its images for the next frame while DLSSG still reads them. The present waits for _copied.
    ImageCopy _presentCopies[BUFFER_COUNT][ResourceTypeCOUNT] {};
    VkSemaphore _copied[BUFFER_COUNT] {};
    std::array<std::optional<VkFGResource>, ResourceTypeCOUNT> _copiedInputs {};
    bool _presentCopying = false;

    // From Dispatch to QueuePresent, both on the present thread
    int _copySubmitIndex = -1;
    int _taggedIndex = -1;
    bool _taggedNoClientQueues = false;
    VkQueue _presentQueue = VK_NULL_HANDLE;

    bool NoClientQueues() const { return _queueParallelism == sl::DLSSGQueueParallelismMode::eBlockNoClientQueues; }

    // An image only OptiScaler writes: the input's copy (valid now, a flip or a format change)
    bool IsOwnInput(const VkFGResource& resource, int fIndex) const;

    // Copies the game's own images of the frame on the game's queue, false when one of them can't be
    bool CopyGameInputs(int fIndex);
    // The slot submitted, -1 for none. The present waits for the copies instead of the game's semaphores.
    int SubmitInputCopies(VkQueue queue, VkPresentInfoKHR& presentInfo);

    // After Streamline's present of a tagged frame, on the present thread like Streamline asks
    void RecordInputsFence(int fIndex, bool noClientQueues);

    // Waits until DLSSG read what was last tagged from the slots, a failure turns the overlap off
    void WaitForSlots(std::initializer_list<int> slots);
    bool WaitForInputsValue(uint64_t value);

    // Logs once, the next EvaluateState restarts FG in eBlockPresentingClientQueue. _inputsMutex held.
    void FailOverlapLocked(const char* reason);
    void FailOverlap(const char* reason);

    void DestroyPresentCopies();

  protected:
    // DLSSG_Common
    sl::DLSSGQueueParallelismMode QueueParallelism() override final;
    void WaitForTaggedInputs() override final;

  public:
    // IFGFeature
    bool Present() override final;
    void DestroyFGContext() override final;
    bool ReleaseSwapchain(HWND hwnd) override final;
    bool Shutdown() override final;

    // IFGFeature_Vk
    void PrepareDevice(VkPhysicalDevice physicalDevice, VkDeviceCreateInfo& createInfo) override final;
    void OnDeviceDestroyed() override final;

    // Streamline's sl.reflex sets the sleep mode on it
    bool HasDriverSwapchain() const override final { return true; }

    // Streamline hands the tagged copies to the DLSSG replacement as they are, without a barrier
    VkImageLayout InputCopyLayout() const override final;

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

    void EvaluateState(FG_Constants& fgConstants) override final;

    // Also takes Streamline over from the DX12 output of a game that switched to Vulkan
    static bool InitStreamline();

    // Streamline has to be initialized before, it tells what the device needs
    DLSSG_Vk();
    ~DLSSG_Vk();
};

#pragma warning(pop)
