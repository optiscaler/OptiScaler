#pragma once
#include "SysUtils.h"

#include <shared_mutex>
#include <utility>
#include <vector>

class VulkanHooks
{
    inline static std::atomic<VkSwapchainKHR> lowLatencySwapchain = VK_NULL_HANDLE;
    inline static std::shared_mutex lowLatencySwapchainMutex;

  public:
    static PFN_vkCreateSemaphore o_vkCreateSemaphore;
    static PFN_vkAntiLagUpdateAMD o_vkAntiLagUpdateAMD;

    // The device's vkSignalSemaphore, or vkSignalSemaphoreKHR on devices with only VK_KHR_timeline_semaphore.
    // VK_ERROR_FEATURE_NOT_PRESENT when the device has neither.
    static VkResult SignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* pSignalInfo);

    // The driver's VK_NV_low_latency2
    inline static PFN_vkSetLatencySleepModeNV o_vkSetLatencySleepModeNV = nullptr;
    inline static PFN_vkLatencySleepNV o_vkLatencySleepNV = nullptr;
    inline static PFN_vkSetLatencyMarkerNV o_vkSetLatencyMarkerNV = nullptr;
    inline static PFN_vkGetLatencyTimingsNV o_vkGetLatencyTimingsNV = nullptr;
    inline static PFN_vkQueueNotifyOutOfBandNV o_vkQueueNotifyOutOfBandNV = nullptr;

    // The swapchain with VK_NV_low_latency2's low latency mode, for the Reflex output
    static VkSwapchainKHR LowLatencySwapchain() { return lowLatencySwapchain; }
    static void SetLowLatencySwapchain(VkSwapchainKHR swapchain);
    // Held while the driver works with it, the game can destroy it from another thread
    static std::shared_lock<std::shared_mutex> HoldLowLatencySwapchain()
    {
        return std::shared_lock(lowLatencySwapchainMutex);
    }
    // Before it's destroyed
    static void ForgetLowLatencySwapchain(VkSwapchainKHR swapchain)
    {
        std::scoped_lock lock(lowLatencySwapchainMutex);
        lowLatencySwapchain.compare_exchange_strong(swapchain, VK_NULL_HANDLE);
    }

    // Set while the FG output shows a surface the game created to its Streamline, whose vkCreateWin32SurfaceKHR gets
    // this one instead of a new one
    inline static thread_local VkSurfaceKHR existingSurface = VK_NULL_HANDLE;

    // Present modes the override offers, bit i of State::vkPresentModeMask is entry i.
    // The shared presentable image modes only work with a single image, they're left out.
    struct PresentModeEntry
    {
        VkPresentModeKHR mode;
        const char* name;
    };

    static constexpr PresentModeEntry PresentModes[] = {
        { VK_PRESENT_MODE_IMMEDIATE_KHR, "Immediate (V-Sync Off)" },
        { VK_PRESENT_MODE_MAILBOX_KHR, "Mailbox" },
        { VK_PRESENT_MODE_FIFO_KHR, "FIFO (V-Sync On)" },
        { VK_PRESENT_MODE_FIFO_RELAXED_KHR, "FIFO Relaxed (Adaptive)" },
        { VK_PRESENT_MODE_FIFO_LATEST_READY_KHR, "FIFO Latest Ready" },
    };

    static const char* PresentModeName(int mode)
    {
        for (const auto& entry : PresentModes)
        {
            if (entry.mode == mode)
                return entry.name;
        }

        return "Unknown";
    }

    // The window a surface was created for
    static HWND SurfaceWindow(VkSurfaceKHR surface);

    // vkGetDeviceProcAddr without OptiScaler's hooks
    static PFN_vkVoidFunction GetDeviceProcAddr(VkDevice device, const char* pName);

    // The same for FFX contexts, with smaller descriptor pools
    static PFN_vkVoidFunction GetFfxDeviceProcAddr(VkDevice device, const char* pName);

    // A device the game created through the hooks (not dxvk/vkd3d-proton's), with what LatencyFleX 2 needs to know
    struct GameDevice
    {
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        bool timelineSemaphores = false;                  // The feature is enabled
        bool calibratedTimestamps = false;                // VK_KHR/EXT_calibrated_timestamps is enabled
        bool synchronization2 = false;                    // The feature is enabled
        std::vector<std::pair<VkQueue, uint32_t>> queues; // Every queue of the device with its family
    };

    // false for devices the hooks didn't see created, dxvk/vkd3d-proton's and destroyed ones.
    // GameDevice() below hides the struct's name, it's struct VulkanHooks::GameDevice outside the class.
    static bool GetGameDevice(VkDevice device, struct GameDevice& info);

    // A live game device has timeline semaphores and calibrated timestamps enabled
    static bool Lfx2Capable();

    // The calling thread is inside the FG output's swapchain call (ScopedFGCall)
    static bool InFGCall();

    // The result that asked the game to recreate its swapchain in the calling thread's last present, once. VK_SUCCESS
    // when there was none. For Streamline, which loses the result of the present.
    static VkResult TakeRecreateRequest();

    // The game's device and its physical device, VK_NULL_HANDLE before the device is created or after it's destroyed
    static VkDevice GameDevice();
    static VkPhysicalDevice GamePhysicalDevice();

    // vkGetInstanceProcAddr without OptiScaler's hooks
    static PFN_vkVoidFunction GetInstanceProcAddr(VkInstance instance, const char* pName);

    // The driver's swapchain function behind OptiScaler's hook, below hooks others put on the same function.
    // vkQueuePresentKHR's also times the presented frames for the menu. nullptr when it isn't hooked.
    static PFN_vkVoidFunction OriginalSwapchainFunction(const char* pName);

    static void Hook(HMODULE vulkan1);
};
