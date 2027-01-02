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
#include <vector>

// OptiScaler's port of LatencyFleX 2 (lfx2/) on the game's device, timing the GPU work from the outside.
// - D3D12: ExecuteCommandLists is hooked to put LatencyFleX 2's timestamp command lists around the frame's work.
// - D3D11 on DXVK: DXVK's Vulkan queue submissions are hooked with LatencyFleX 2's Vulkan timing, and its presents
//   split the GPU work into frames.
// - Native D3D11: timestamp queries around the frame's commands on the immediate context, from its first command after
//   a present to the next one.
// - Native Vulkan: the same timing on the queue the game submits its frames to, its presents come from OptiScaler's
// Vulkan
//   hooks (vk_game_present), the ones that reach the driver with frame generation's too (vk_driver_present).
// Markers, sleep, the FPS limit (with the presents counted) and the reports are LatencyFleX 2's in all of them.
class Lfx2Device
{
  public:
    // For the game's D3D12 or D3D11 device. nullptr when that isn't possible.
    static std::shared_ptr<Lfx2Device> create(IUnknown* device);
    // For a native Vulkan device the game created through OptiScaler's hooks. nullptr when that isn't possible.
    static std::shared_ptr<Lfx2Device> create(VkDevice device);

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
    // A present of the D3D12 swapchain that shows a D3D11 game's frames, frame generation's included
    static void interop_present();
    // The game's swapchain is released, its D3D11 device may go next: gives up every reference to it
    static void dx11_release();

    // Around the game's own present of a native D3D11 device, on its thread: ends the frame's GPU work. The commands
    // in between (overlays) don't start the next one. Nothing for a nullptr or another device.
    class Dx11PresentScope
    {
        bool begun;

      public:
        // Doesn't hold the instance, an output switch inside the present waits for its users
        explicit Dx11PresentScope(IUnknown* device) : begun(dx11_present_begin(device)) {}
        ~Dx11PresentScope()
        {
            if (begun)
                dx11_present_end();
        }
        Dx11PresentScope(const Dx11PresentScope&) = delete;
        Dx11PresentScope& operator=(const Dx11PresentScope&) = delete;
    };

    // A queue the game's frame generation set apart (NvAPI_D3D12_NotifyOutOfBandCommandQueue), or the present queue of
    // OptiScaler's FG output
    static void mark_out_of_band(ID3D12CommandQueue* queue);

    // Native Vulkan, from OptiScaler's Vulkan hooks
    // The game's own vkQueuePresentKHR, before the driver or the FG output gets it: ends the frame's GPU work unless
    // the game marks its presents, and picks the queue to time
    static void vk_game_present(VkQueue queue);
    // Each present of the game's swapchain that reaches the driver, the FG output's real and generated frames included
    static void vk_driver_present();
    // The game's swapchain was created again
    static void vk_swapchain_changed();

    // Runs on that native Vulkan device
    bool uses_vk_device(VkDevice device) const { return api == Api::Vulkan && device == vk_device; }

  private:
    Lfx2Device() = default;

    bool init_d3d12(ID3D12Device* device12);
    bool init_d3d11(ID3D11Device* device11);
    bool init_vulkan(VkDevice device);
    lfx2::FramePtr take_started_frame_locked();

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

    // Native D3D11
    static bool dx11_present_begin(IUnknown* device);
    static void dx11_present_end();
    void dx11_use_device_locked(ID3D11Device* device);
    void dx11_command();
    static void dx11_before_command(ID3D11DeviceContext* context);
    static void STDMETHODCALLTYPE hkOMSetRenderTargets(ID3D11DeviceContext* context, UINT count,
                                                       ID3D11RenderTargetView* const* targets,
                                                       ID3D11DepthStencilView* depth);
    static void STDMETHODCALLTYPE hkOMSetRenderTargetsAndUAVs(ID3D11DeviceContext* context, UINT count,
                                                              ID3D11RenderTargetView* const* targets,
                                                              ID3D11DepthStencilView* depth, UINT uav_start,
                                                              UINT uav_count, ID3D11UnorderedAccessView* const* uavs,
                                                              const UINT* initial_counts);
    static void STDMETHODCALLTYPE hkDispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z);
    static void STDMETHODCALLTYPE hkExecuteCommandList(ID3D11DeviceContext* context, ID3D11CommandList* list,
                                                       BOOL restore_state);

    // D3D11 on DXVK and native Vulkan
    bool vk_tracks_queue(VkQueue queue) const;
    void vk_begin_frame_locked();
    void vk_end_frame();
    void vk_game_present_locked();
    void vk_use_queue_locked(VkQueue queue, bool marked);
    void vk_count_submit(VkQueue queue, uint32_t command_buffers);
    void log_stats();
    VkResult vk_submit(PFN_vkQueueSubmit2 submit, VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                       VkFence fence);
    VkResult vk_submit(PFN_vkQueueSubmit submit, VkQueue queue, uint32_t count, const VkSubmitInfo* submits,
                       VkFence fence);
    static VkResult vk_hooked_submit(PFN_vkQueueSubmit2 submit, VkQueue queue, uint32_t count,
                                     const VkSubmitInfo2* submits, VkFence fence);

    static void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                                        ID3D12CommandList* const* lists);
    static VkResult VKAPI_CALL hkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence);
    static VkResult VKAPI_CALL hkQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                              VkFence fence);
    static VkResult VKAPI_CALL hkQueueSubmit2KHR(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                                 VkFence fence);
    static VkResult VKAPI_CALL hkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info);

    enum class Api
    {
        D3D12,
        D3D11,
        D3D11Vulkan,
        Vulkan,
    } api = Api::D3D12;

    // Held from before a submission's timing commands are taken until it is submitted, so that the fence and
    // semaphore values are signalled in the order they were handed out. Recursive: another hook in the chain could
    // submit from inside the submission.
    std::recursive_mutex lock;

    lfx2::ReflexContext reflex;
    std::atomic_bool tracking = false;
    std::atomic_bool implicit = false;
    std::atomic_bool sleep_active = false;
    std::atomic_bool sleeping = false;
    std::atomic_uint64_t out_of_band_present = 0;
    uint64_t last_present_frame_id = 0;

    // Where presents split the work into frames: D3D11 and Vulkan
    lfx2::FramePtr open_frame; // The frame the work goes to, until the next present
    // Explicit frames past their render submit start with their frame ids, oldest first. With a mutex of their own,
    // taken after lock: OptiLL's render start comes from D3D11 commands, their thread can hold the context's own lock
    // and lock's owner wait for it.
    std::mutex pending_mutex;
    std::deque<std::pair<uint64_t, lfx2::FramePtr>> pending_frames;

    // Native D3D11, comes with the first present
    std::unique_ptr<lfx2::Dx11Context> dx11;
    ID3D11Device* dx11_device = nullptr; // Not referenced, only compared
    bool dx11_presenting = false;
    lfx2::Timestamp dx11_polled = 0;

    // D3D12
    ID3D12Device* device12 = nullptr; // Not referenced, the game's
    std::unique_ptr<lfx2::Dx12Context> dx12;
    lfx2::FramePtr implicit_frame;
    bool dx12_submitting = false; // Under lock
    std::shared_mutex queue_mutex;
    std::unordered_map<ID3D12CommandQueue*, bool> frame_queues;

    // D3D11 on DXVK and native Vulkan
    PFN_vkGetInstanceProcAddr vk_gipa = nullptr;
    PFN_vkGetDeviceProcAddr vk_gdpa = nullptr;
    VkInstance vk_instance = VK_NULL_HANDLE;
    VkPhysicalDevice vk_physical_device = VK_NULL_HANDLE;
    VkDevice vk_device = VK_NULL_HANDLE;
    std::atomic<VkQueue> vk_queue = VK_NULL_HANDLE; // Native: the one with the frames' work, set once known
    uint32_t vk_queue_family = 0;
    bool vk_synchronization2 = true;
    std::unique_ptr<lfx2::VulkanContext> vk;

    // Native Vulkan
    std::vector<std::pair<VkQueue, uint32_t>> vk_queues; // The device's, with their families
    bool vk_wanted = false;                              // Timing started, the context waits for the present queue
    VkQueue vk_other_queue = VK_NULL_HANDLE;             // Had the frame's work for that many presents in a row
    uint32_t vk_other_presents = 0;
    // Command buffers submitted since the last present per queue of vk_queues, all and those on the render submit
    // markers' thread
    std::unique_ptr<std::atomic_uint32_t[]> vk_submits;
    std::unique_ptr<std::atomic_uint32_t[]> vk_marked_submits;
    std::atomic<DWORD> vk_marker_thread = 0; // Between a frame's render submit markers
    bool vk_queue_marked = false; // The tracked queue was picked by those, the submission count can't replace it
    lfx2::Timestamp stats_logged = 0;
    std::vector<VkQueue> vk_untimed_queues;     // Their family has no timestamps or can't reset queries
    std::atomic_bool vk_present_marked = false; // The game sends present start markers, they end its explicit frames
};
