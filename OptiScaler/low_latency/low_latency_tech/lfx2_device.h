#pragma once

#include "lfx2/lfx2.h"

#include <d3d11.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

// OptiScaler's port of LatencyFleX 2 (lfx2/) on the game's device, timing the GPU work from the outside.
// - D3D12: ExecuteCommandLists is hooked to put LatencyFleX 2's timestamp command lists around the frame's work.
// - D3D11 on DXVK: DXVK's Vulkan queue submissions are hooked with LatencyFleX 2's Vulkan timing, and its presents
//   split the GPU work into frames.
// Markers, sleep, the FPS limit (with the presents counted) and the reports are LatencyFleX 2's in both.
class Lfx2Device
{
  public:
    // For the game's D3D12 device, or its D3D11 device on DXVK. nullptr when that isn't possible.
    static std::shared_ptr<Lfx2Device> create(IUnknown* device);

    // The instance OptiScaler's hooks feed, nullptr to stop
    static void set_active(std::shared_ptr<Lfx2Device> instance);

    ~Lfx2Device();

    // Marker types are VkLatencyMarkerNV's
    HRESULT set_sleep_mode(bool enabled, uint32_t minimum_interval_us);
    void sleep();
    void set_marker(uint64_t frame_id, uint32_t marker);

    // The REPORT_FRAME_COUNT latest frames, oldest first. false until there are that many.
    bool frame_reports(lfx2::FrameReport* reports);

    // From OptiScaler's swapchain: a present of the game's DXGI swapchain (not DXGI_PRESENT_TEST), and its resize
    static void swapchain_present();
    static void swapchain_changed();

    // A queue the game's frame generation set apart (NvAPI_D3D12_NotifyOutOfBandCommandQueue)
    static void mark_out_of_band(ID3D12CommandQueue* queue);

  private:
    Lfx2Device() = default;

    bool init_d3d12(ID3D12Device* device12);
    bool init_d3d11(ID3D11Device* device11);

    bool start_tracking_locked();
    bool is_tracking() const { return tracking.load(std::memory_order_acquire); }
    bool uses_implicit_frames() const { return implicit.load(std::memory_order_acquire); }
    void update_mode();
    void notify_present();

    // D3D12
    bool is_frame_queue(ID3D12CommandQueue* queue);
    void dx12_begin_implicit_frame_locked(bool critical);
    void dx12_end_implicit_frame();
    void dx12_execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);

    // D3D11 on DXVK
    bool vk_tracks_queue(VkQueue queue) const;
    void vk_begin_frame_locked();
    void vk_end_frame();
    VkResult vk_submit(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence);

    static void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                                        ID3D12CommandList* const* lists);
    static VkResult VKAPI_CALL hkQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                              VkFence fence);
    static VkResult VKAPI_CALL hkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info);

    enum class Api
    {
        D3D12,
        D3D11Vulkan,
    } api = Api::D3D12;

    // Held from before a submission's timing commands are taken until it is submitted, so that the fence and
    // semaphore values are signalled in the order they were handed out. Recursive: another hook in the chain could
    // submit from inside the submission.
    std::recursive_mutex lock;

    lfx2::ReflexContext reflex;
    std::atomic_bool tracking = false;
    std::atomic_bool implicit = false;
    std::atomic_bool sleep_active = false;
    std::atomic_uint64_t out_of_band_present = 0;
    uint64_t last_present_frame_id = 0;

    // D3D12
    ID3D12Device* device12 = nullptr; // Not referenced, the game's
    std::unique_ptr<lfx2::Dx12Context> dx12;
    lfx2::FramePtr implicit_frame;
    std::shared_mutex queue_mutex;
    std::unordered_map<ID3D12CommandQueue*, bool> frame_queues;

    // D3D11 on DXVK
    PFN_vkGetInstanceProcAddr vk_gipa = nullptr;
    VkInstance vk_instance = VK_NULL_HANDLE;
    VkPhysicalDevice vk_physical_device = VK_NULL_HANDLE;
    VkDevice vk_device = VK_NULL_HANDLE;
    VkQueue vk_queue = VK_NULL_HANDLE;
    uint32_t vk_queue_family = 0;
    std::unique_ptr<lfx2::VulkanContext> vk;
    lfx2::FramePtr vk_frame;                      // The frame DXVK's submissions go to, until its next present
    std::deque<lfx2::FramePtr> vk_pending_frames; // Explicit frames past their render submit start, oldest first
};
