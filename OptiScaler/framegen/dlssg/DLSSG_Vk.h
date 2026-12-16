#pragma once
#include "SysUtils.h"
#include <framegen/IFGFeature_Vk.h>
#include <framegen/dlssg/DLSSG_Common.h>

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
