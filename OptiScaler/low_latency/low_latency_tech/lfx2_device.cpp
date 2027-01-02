#include "pch.h"
#include "lfx2_device.h"

#include <State.h>
#include <detours/detours.h>
#include <hooks/Vulkan_Hooks.h>
#include <low_latency/input/input_common.h>
#include <optill/FrameMarkers.h>

#include <algorithm>
#include <unordered_set>
#include <vector>

namespace
{
constexpr uint32_t MARKER_RENDERSUBMIT_START = 2;
constexpr uint32_t MARKER_RENDERSUBMIT_END = 3;
constexpr uint32_t MARKER_PRESENT_START = 4;
constexpr uint32_t MARKER_OUT_OF_BAND_PRESENT_START = 10;
constexpr uint32_t MARKER_OUT_OF_BAND_PRESENT_END = 11;

// DXVK's
MIDL_INTERFACE("e2ef5fa5-dc21-4af7-90c4-f67ef6a09323")
IDXGIVkInteropDevice : public IUnknown
{
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance * pInstance, VkPhysicalDevice * pPhysDev,
                                                    VkDevice * pDevice) = 0;
    virtual void STDMETHODCALLTYPE GetSubmissionQueue(VkQueue * pQueue, uint32_t* pQueueFamilyIndex) = 0;
};

std::atomic<std::shared_ptr<Lfx2Device>> active_instance;

// Out of band queues are set apart before any output runs
std::mutex out_of_band_mutex;
std::unordered_set<ID3D12CommandQueue*> out_of_band_queues;

// Presents in a row with most of the frame's submissions on another queue that make it the tracked one
constexpr uint32_t QUEUE_SWITCH_PRESENTS = 8;

using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_ExecuteCommandLists o_ExecuteCommandLists = nullptr;
std::mutex hook_mutex;

// The immediate context whose commands start frames, the only thing most calls check
std::atomic<ID3D11DeviceContext*> dx11_immediate = nullptr;

using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                        ID3D11DepthStencilView*);
using PFN_OMSetRenderTargetsAndUAVs = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
                                                               ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
                                                               UINT, UINT, ID3D11UnorderedAccessView* const*,
                                                               const UINT*);
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
PFN_OMSetRenderTargets o_OMSetRenderTargets = nullptr;
PFN_OMSetRenderTargetsAndUAVs o_OMSetRenderTargetsAndUAVs = nullptr;
using PFN_ExecuteCommandList = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
PFN_Dispatch o_Dispatch = nullptr;
PFN_ExecuteCommandList o_ExecuteCommandList = nullptr;
void* hooked_OMSetRenderTargets = nullptr;

// A Vulkan device function, detoured once for the process at the address the device gave
template <typename T> struct DeviceHook
{
    PFN_vkVoidFunction target = nullptr;
    T original = nullptr;
};

DeviceHook<PFN_vkQueueSubmit> submit_hook;
DeviceHook<PFN_vkQueueSubmit2> submit2_hook;
DeviceHook<PFN_vkQueueSubmit2> submit2_khr_hook; // Where a device's vkQueueSubmit2KHR isn't its vkQueueSubmit2
DeviceHook<PFN_vkQueuePresentKHR> present_hook;

template <typename T> bool detour(T& original, void* hook, const char* name)
{
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) original, hook);

    if (DetourTransactionCommit() == NO_ERROR)
    {
        LOG_INFO("LatencyFleX 2: hooked {}", name);
        return true;
    }

    LOG_ERROR("LatencyFleX 2: can't hook {}", name);
    return false;
}

// true when the function at that address is detoured, by this call or an earlier one (DXVK and a native device in
// one process, an output switch)
template <typename T>
bool hook_device_function(DeviceHook<T>& hook, PFN_vkVoidFunction target, void* detour_function, const char* name)
{
    if (target == nullptr)
        return false;

    if (hook.target != nullptr)
    {
        if (hook.target != target)
            LOG_ERROR("LatencyFleX 2: {} of another driver is hooked already", name);

        return hook.target == target;
    }

    hook.original = (T) target;

    if (!detour(hook.original, detour_function, name))
    {
        hook.original = nullptr;
        return false;
    }

    hook.target = target;
    return true;
}

bool hook_submit2(PFN_vkVoidFunction target, void* detour_function, void* detour_function_khr)
{
    if (target != nullptr && (target == submit2_hook.target || target == submit2_khr_hook.target))
        return true;

    if (submit2_hook.target == nullptr)
        return hook_device_function(submit2_hook, target, detour_function, "vkQueueSubmit2");

    return hook_device_function(submit2_khr_hook, target, detour_function_khr, "vkQueueSubmit2KHR");
}

// The first batch takes the timestamp command buffer in front of its own. Not one with per command buffer device
// masks or a protected one.
bool can_extend(const VkSubmitInfo& info)
{
    for (auto next = (const VkBaseInStructure*) info.pNext; next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO)
            return false;

        if (next->sType == VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO &&
            ((const VkProtectedSubmitInfo*) next)->protectedSubmit)
        {
            return false;
        }
    }

    return true;
}
} // namespace

std::shared_ptr<Lfx2Device> Lfx2Device::create(IUnknown* device)
{
    if (device == nullptr)
        return nullptr;

    std::shared_ptr<Lfx2Device> instance(new Lfx2Device());
    bool initialized = false;

    ID3D12Device* device12 = nullptr;
    ID3D11Device* device11 = nullptr;

    if (device->QueryInterface(IID_PPV_ARGS(&device12)) == S_OK)
    {
        initialized = instance->init_d3d12(device12);
        device12->Release();
    }
    else if (device->QueryInterface(IID_PPV_ARGS(&device11)) == S_OK)
    {
        initialized = instance->init_d3d11(device11);
        device11->Release();
    }

    return initialized ? instance : nullptr;
}

std::shared_ptr<Lfx2Device> Lfx2Device::create(VkDevice device)
{
    if (device == VK_NULL_HANDLE)
        return nullptr;

    std::shared_ptr<Lfx2Device> instance(new Lfx2Device());
    return instance->init_vulkan(device) ? instance : nullptr;
}

bool Lfx2Device::init_d3d12(ID3D12Device* device)
{
    api = Api::D3D12;
    device12 = device;

    std::scoped_lock guard(hook_mutex);

    if (o_ExecuteCommandLists == nullptr)
    {
        // Every queue of the device has the same ExecuteCommandLists
        D3D12_COMMAND_QUEUE_DESC desc {};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;

        if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))))
        {
            LOG_ERROR("LatencyFleX 2: can't create a queue to hook");
            return false;
        }

        o_ExecuteCommandLists = (PFN_ExecuteCommandLists) (*(void***) queue)[10];
        queue->Release();

        detour(o_ExecuteCommandLists, (void*) &hkExecuteCommandLists, "ExecuteCommandLists");
    }

    LOG_INFO("LatencyFleX 2: timing D3D12 submissions");
    return true;
}

bool Lfx2Device::init_d3d11(ID3D11Device* device)
{
    api = Api::D3D11Vulkan;

    IDXGIVkInteropDevice* interop = nullptr;

    if (device->QueryInterface(__uuidof(IDXGIVkInteropDevice), (void**) &interop) != S_OK || interop == nullptr)
    {
        // Its context and hooks come with the next present, on the game's thread
        api = Api::D3D11;
        return lfx2::Dx11Context::supported();
    }

    VkQueue queue = VK_NULL_HANDLE;
    interop->GetVulkanHandles(&vk_instance, &vk_physical_device, &vk_device);
    interop->GetSubmissionQueue(&queue, &vk_queue_family);
    interop->Release();
    vk_queue.store(queue, std::memory_order_release);

    // DXVK loads winevulkan directly under Wine
    HMODULE loader = GetModuleHandleW(L"winevulkan.dll");

    if (loader == nullptr)
        loader = GetModuleHandleW(L"vulkan-1.dll");

    if (loader != nullptr)
        vk_gipa = (PFN_vkGetInstanceProcAddr) GetProcAddress(loader, "vkGetInstanceProcAddr");

    if (vk_gipa == nullptr || vk_device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE)
    {
        LOG_ERROR("LatencyFleX 2: can't get DXVK's Vulkan device");
        return false;
    }

    vk_gdpa = (PFN_vkGetDeviceProcAddr) vk_gipa(vk_instance, "vkGetDeviceProcAddr");

    if (vk_gdpa == nullptr)
        return false;

    std::scoped_lock guard(hook_mutex);

    bool submitHooked =
        hook_submit2(vk_gdpa(vk_device, "vkQueueSubmit2"), (void*) &hkQueueSubmit2, (void*) &hkQueueSubmit2KHR);

    if (!submitHooked)
    {
        submitHooked =
            hook_submit2(vk_gdpa(vk_device, "vkQueueSubmit2KHR"), (void*) &hkQueueSubmit2, (void*) &hkQueueSubmit2KHR);
    }

    bool presentHooked = hook_device_function(present_hook, vk_gdpa(vk_device, "vkQueuePresentKHR"),
                                              (void*) &hkQueuePresentKHR, "vkQueuePresentKHR");

    if (!submitHooked || !presentHooked)
        return false;

    LOG_INFO("LatencyFleX 2: timing DXVK's Vulkan submissions");
    return true;
}

bool Lfx2Device::init_vulkan(VkDevice device)
{
    api = Api::Vulkan;

    struct VulkanHooks::GameDevice info;

    if (!VulkanHooks::GetGameDevice(device, info))
    {
        LOG_INFO("LatencyFleX 2 needs a Vulkan device the game created through OptiScaler's hooks");
        return false;
    }

    if (!info.timelineSemaphores || !info.calibratedTimestamps)
    {
        LOG_INFO("LatencyFleX 2 needs timeline semaphores and calibrated timestamps on the game's Vulkan device, "
                 "timeline semaphores: {}, calibrated timestamps: {}",
                 info.timelineSemaphores, info.calibratedTimestamps);
        return false;
    }

    // Without OptiScaler's hooks
    vk_gipa = &VulkanHooks::GetInstanceProcAddr;
    vk_gdpa = &VulkanHooks::GetDeviceProcAddr;
    vk_instance = info.instance;
    vk_physical_device = info.physicalDevice;
    vk_device = device;
    vk_synchronization2 = info.synchronization2;
    vk_queues = std::move(info.queues);
    vk_submits = std::make_unique<std::atomic_uint32_t[]>(vk_queues.size());
    vk_marked_submits = std::make_unique<std::atomic_uint32_t[]>(vk_queues.size());

    std::scoped_lock guard(hook_mutex);

    // The presents come from OptiScaler's Vulkan hooks. Only a device with synchronization2 has vkQueueSubmit2.
    if (!hook_device_function(submit_hook, vk_gdpa(device, "vkQueueSubmit"), (void*) &hkQueueSubmit, "vkQueueSubmit"))
        return false;

    hook_submit2(vk_gdpa(device, "vkQueueSubmit2"), (void*) &hkQueueSubmit2, (void*) &hkQueueSubmit2KHR);
    hook_submit2(vk_gdpa(device, "vkQueueSubmit2KHR"), (void*) &hkQueueSubmit2, (void*) &hkQueueSubmit2KHR);

    LOG_INFO("LatencyFleX 2: timing the game's Vulkan submissions, synchronization2: {}", vk_synchronization2);
    return true;
}

void Lfx2Device::set_active(std::shared_ptr<Lfx2Device> instance)
{
    if (instance == nullptr)
        dx11_immediate.store(nullptr, std::memory_order_release);

    active_instance.store(std::move(instance));
}

Lfx2Device::~Lfx2Device() = default;

// GPU timing stays on once started, latency reports of games with markers need it without pacing too
bool Lfx2Device::start_tracking_locked()
{
    if (is_tracking())
        return true;

    // Native Vulkan times the queue the game submits its frames to, its context comes with the next present
    // (vk_game_present_locked)
    if (api == Api::Vulkan)
    {
        vk_wanted = true;
        return true;
    }

    if (api == Api::D3D12 && dx12 == nullptr && (dx12 = lfx2::Dx12Context::create(device12)) == nullptr)
    {
        LOG_ERROR("LatencyFleX 2: can't create the D3D12 context");
        return false;
    }

    if (api == Api::D3D11Vulkan && vk == nullptr &&
        (vk = lfx2::VulkanContext::create(vk_gipa, vk_gdpa, vk_instance, vk_physical_device, vk_device, vk_queue_family,
                                          true)) == nullptr)
    {
        LOG_ERROR("LatencyFleX 2: can't create the Vulkan context");
        return false;
    }

    tracking.store(true, std::memory_order_release);
    return true;
}

void Lfx2Device::update_mode() { implicit.store(reflex.uses_implicit_frames(), std::memory_order_release); }

HRESULT Lfx2Device::set_sleep_mode(bool enabled, uint32_t minimum_interval_us)
{
    std::scoped_lock guard(lock);

    if (enabled && !start_tracking_locked())
        return E_FAIL;

    reflex.set_enabled(enabled);
    reflex.set_frame_interval((uint64_t) minimum_interval_us * 1000);
    update_mode();

    sleep_active.store(enabled || minimum_interval_us != 0, std::memory_order_release);
    return S_OK;
}

void Lfx2Device::sleep()
{
    if (sleep_active.load(std::memory_order_acquire))
    {
        sleeping.store(true, std::memory_order_release);
        reflex.sleep();
        sleeping.store(false, std::memory_order_release);
    }
}

void Lfx2Device::notify_present()
{
    if (sleep_active.load(std::memory_order_acquire))
        reflex.notify_present();
}

bool Lfx2Device::frame_reports(lfx2::FrameReport* reports)
{
    return reflex.frame_reports(reports, lfx2::REPORT_FRAME_COUNT) == lfx2::REPORT_FRAME_COUNT;
}

void Lfx2Device::set_marker(uint64_t frame_id, uint32_t marker)
{
    // Frame generation surrounds each of its presents with these, with the game frame's id
    if (marker == MARKER_OUT_OF_BAND_PRESENT_START || marker == MARKER_OUT_OF_BAND_PRESENT_END)
    {
        out_of_band_present.store(marker == MARKER_OUT_OF_BAND_PRESENT_START ? frame_id : 0, std::memory_order_release);
        return;
    }

    // The game marks its present right before it calls it, the frame's GPU work ends there. The presents themselves
    // can come later and more than once: the game's own DLSSG paces them from its thread, into the next frame's
    // submissions.
    if ((api == Api::Vulkan || api == Api::D3D11) && marker == MARKER_PRESENT_START)
    {
        std::unique_lock guard(lock, std::defer_lock);

        // D3D11's ends in the present, the marker can come from another thread
        if (api == Api::Vulkan)
        {
            guard.lock();

            if (open_frame != nullptr)
            {
                vk->end_frame(open_frame);
                open_frame.reset();
            }
        }

        std::scoped_lock pending_guard(pending_mutex);
        vk_present_marked = true;

        // The next submission starts the frame after this one. Frames up to it that no submission took would have
        // every later frame take the GPU work of a newer one.
        while (!pending_frames.empty() && pending_frames.front().first <= frame_id)
            pending_frames.pop_front();
    }

    // The thread that submits the frame's work between its render submit markers shows which queue is the game's. Not
    // with OptiLL, its estimated start can come from the game thread, which only submits uploads.
    if (api == Api::Vulkan && (marker == MARKER_RENDERSUBMIT_START || marker == MARKER_RENDERSUBMIT_END))
    {
        LowLatencyInput input {};
        LowLatencyMode output {};
        InputCommon::get_currently_active(input, output);

        auto shows = marker == MARKER_RENDERSUBMIT_START && input != LowLatencyInput::OptiLowLatency;
        vk_marker_thread.store(shows ? GetCurrentThreadId() : 0, std::memory_order_release);
    }

    // Markers are tracked with low latency off too, for the reports
    auto frame = reflex.set_marker(frame_id, marker);

    // Markers may switch to explicit pacing
    if (uses_implicit_frames())
        update_mode();

    if (frame == nullptr)
        return;

    if (!is_tracking())
    {
        std::scoped_lock guard(lock);

        if (!start_tracking_locked())
            return;
    }

    if (api == Api::D3D12)
    {
        if (marker == MARKER_RENDERSUBMIT_START)
            dx12->begin_frame(frame);
        else if (marker == MARKER_RENDERSUBMIT_END)
            dx12->end_frame(frame);

        return;
    }

    // On Vulkan the first submission after the previous present starts the frame (vk_begin_frame_locked), DXVK
    // submits the frame's work later from its own thread
    if (marker == MARKER_RENDERSUBMIT_START)
    {
        std::scoped_lock pending_guard(pending_mutex);
        pending_frames.emplace_back(frame_id, std::move(frame));

        // Frames that never reach a present (loading screens) don't hold up the later ones
        while (pending_frames.size() > 4)
            pending_frames.pop_front();
    }
}

// From OptiScaler's swapchain

void Lfx2Device::swapchain_present()
{
    auto self = active_instance.load();

    // Native Vulkan presents come from the Vulkan hooks
    if (self == nullptr || self->api == Api::Vulkan)
        return;

    if (self->api == Api::D3D12)
    {
        self->dx12_end_implicit_frame();

        std::scoped_lock guard(self->lock);
        self->log_stats();
    }
    else if (self->api == Api::D3D11Vulkan && State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 &&
             self->uses_implicit_frames())
    {
        // DXVK doesn't present when OptiScaler presents the D3D11 frames through D3D12, the frames are paced
        // without their GPU time then
        self->reflex.implicit_context().dequeue(true);
    }

    self->notify_present();
}

void Lfx2Device::interop_present()
{
    if (auto self = active_instance.load();
        self != nullptr && (self->api == Api::D3D11 || self->api == Api::D3D11Vulkan))
    {
        self->notify_present();
    }
}

void Lfx2Device::swapchain_changed()
{
    auto self = active_instance.load();

    if (self == nullptr || self->api == Api::Vulkan || !self->uses_implicit_frames())
        return;

    self->reflex.implicit_context().reset();
}

// From OptiScaler's Vulkan hooks

void Lfx2Device::vk_game_present(VkQueue queue)
{
    auto self = active_instance.load();

    if (self == nullptr || self->api != Api::Vulkan || queue == VK_NULL_HANDLE)
        return;

    std::scoped_lock guard(self->lock);
    self->vk_game_present_locked();
    // self->log_stats();
}

// Once a second: what the pacing was given and what it did with it
void Lfx2Device::log_stats()
{
    auto now = lfx2::timestamp_now();

    if (now - stats_logged < 1'000'000'000)
        return;

    stats_logged = now;

    auto& s = lfx2::stats;
    auto take = [](auto& value) { return value.exchange(0, std::memory_order_relaxed); };
    auto ms = [](uint64_t ns, uint32_t count) { return count != 0 ? (double) ns / count / 1e6 : 0.0; };

    auto sleeps = take(s.sleeps);
    auto timed = take(s.frames_timed);
    auto sleepNs = take(s.sleep_ns);
    auto gpuNs = take(s.gpu_ns);
    auto activeNs = take(s.gpu_active_ns);
    auto delayNs = take(s.queue_delay_ns);
    auto firstDelayNs = take(s.first_delay_ns);
    auto maxDelayNs = take(s.max_delay_ns);
    auto idleNs = take(s.gpu_idle_ns);
    auto retired = take(s.retired);
    auto simNs = take(s.sim_ns);
    auto simToSubmitNs = take(s.sim_to_submit_ns);
    auto submitNs = take(s.submit_ns);
    auto submitToGpuNs = take(s.submit_to_gpu_ns);
    auto gpuSpanNs = take(s.gpu_span_ns);
    auto totalNs = take(s.total_ns);

    std::unique_lock pending_guard(pending_mutex);
    auto pending = pending_frames.size();
    pending_guard.unlock();

    LOG_DEBUG("LatencyFleX 2 stats: enabled {}, explicit {}, frames {}, sleeps {} (skipped {}) avg {:.2f} ms, "
              "timed frames {} (untimed {}), submissions {} (in frames {}), avg GPU {:.2f} ms, active {:.2f} ms, "
              "queue delay {:.2f} ms, predicted {:.2f} ms, reference delay {:.2f} ms, error {:.2f} ms, in flight {}, "
              "pending {}",
              reflex.is_enabled(), !uses_implicit_frames(), take(s.frames_started), sleeps, take(s.sleeps_skipped),
              ms(sleepNs, sleeps), timed, take(s.frames_untimed), take(s.submissions), take(s.frame_submissions),
              ms(gpuNs, timed), ms(activeNs, timed), ms(delayNs, timed), s.predicted_duration.load() / 1e6,
              s.reference_delay.load() / 1e6, s.error.load() / 1e6, s.in_flight.load(), pending);

    LOG_DEBUG("LatencyFleX 2 stages: GPU idle {:.2f} ms, submission delay first {:.2f} ms, longest {:.2f} ms, retired "
              "frames {}, "
              "simulation {:.2f} ms, to render submit {:.2f} ms, render submit {:.2f} ms, its start to GPU start "
              "{:.2f} ms, GPU start to end {:.2f} ms, simulation start to GPU end {:.2f} ms",
              ms(idleNs, timed), ms(firstDelayNs, timed), ms(maxDelayNs, timed), retired, ms(simNs, retired),
              ms(simToSubmitNs, retired), ms(submitNs, retired), ms(submitToGpuNs, retired), ms(gpuSpanNs, retired),
              ms(totalNs, retired));
}

void Lfx2Device::vk_driver_present()
{
    if (auto self = active_instance.load(); self != nullptr && self->api == Api::Vulkan)
        self->notify_present();
}

void Lfx2Device::vk_swapchain_changed()
{
    auto self = active_instance.load();

    if (self == nullptr || self->api != Api::Vulkan || !self->uses_implicit_frames())
        return;

    self->reflex.implicit_context().reset();
}

void Lfx2Device::mark_out_of_band(ID3D12CommandQueue* queue)
{
    {
        std::scoped_lock guard(out_of_band_mutex);
        out_of_band_queues.insert(queue);
    }

    if (auto self = active_instance.load())
    {
        std::unique_lock guard(self->queue_mutex);
        self->frame_queues.erase(queue);
    }
}

// The oldest frame whose work can start, nullptr without one
lfx2::FramePtr Lfx2Device::take_started_frame_locked()
{
    if (uses_implicit_frames())
        return reflex.implicit_context().dequeue(false);

    std::scoped_lock pending_guard(pending_mutex);

    if (pending_frames.empty())
        return nullptr;

    auto frame = std::move(pending_frames.front().second);
    pending_frames.pop_front();
    return frame;
}

// Native D3D11

void Lfx2Device::dx11_use_device_locked(ID3D11Device* device)
{
    // Also when it fails, not again every present
    dx11_device = device;
    dx11_immediate.store(nullptr, std::memory_order_release);
    dx11 = lfx2::Dx11Context::create(device);

    if (dx11 == nullptr)
    {
        LOG_ERROR("LatencyFleX 2: can't time the D3D11 device, pacing without GPU times");
        return;
    }

    auto immediate = dx11->immediate_context();
    auto vtable = *(void***) immediate;
    std::scoped_lock guard(hook_mutex);

    if (hooked_OMSetRenderTargets == nullptr)
    {
        o_OMSetRenderTargets = (PFN_OMSetRenderTargets) vtable[33];
        o_OMSetRenderTargetsAndUAVs = (PFN_OMSetRenderTargetsAndUAVs) vtable[34];
        o_Dispatch = (PFN_Dispatch) vtable[41];
        o_ExecuteCommandList = (PFN_ExecuteCommandList) vtable[58];

        if (!detour(o_OMSetRenderTargets, (void*) &hkOMSetRenderTargets, "OMSetRenderTargets"))
            return;

        detour(o_OMSetRenderTargetsAndUAVs, (void*) &hkOMSetRenderTargetsAndUAVs,
               "OMSetRenderTargetsAndUnorderedAccessViews");
        detour(o_Dispatch, (void*) &hkDispatch, "Dispatch");
        detour(o_ExecuteCommandList, (void*) &hkExecuteCommandList, "ExecuteCommandList");
        hooked_OMSetRenderTargets = vtable[33];
    }
    else if (hooked_OMSetRenderTargets != vtable[33])
    {
        LOG_WARN("LatencyFleX 2: another D3D11 context implementation is hooked, pacing without GPU times");
        return;
    }

    dx11_immediate.store(immediate, std::memory_order_release);
    LOG_INFO("LatencyFleX 2: timing D3D11 commands");
}

bool Lfx2Device::dx11_present_begin(IUnknown* device)
{
    auto self = active_instance.load();

    if (self == nullptr || self->api != Api::D3D11 || !self->is_tracking() || device == nullptr)
        return false;

    Microsoft::WRL::ComPtr<ID3D11Device> device11;

    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device11))))
        return false;

    std::scoped_lock guard(self->lock);
    self->dx11_presenting = true;

    if (self->dx11_device != device11.Get())
    {
        self->open_frame.reset();
        self->dx11_use_device_locked(device11.Get());
    }

    // Without a command seen since the last present its frame is paced without GPU times
    if (self->open_frame == nullptr)
    {
        if (self->uses_implicit_frames())
            self->reflex.implicit_context().dequeue(true);
        else if (!self->vk_present_marked)
            self->take_started_frame_locked();
    }

    if (self->open_frame != nullptr)
    {
        self->dx11->end_frame(self->open_frame);
        self->open_frame.reset();
    }

    if (self->dx11 != nullptr)
        self->dx11->poll();

    self->log_stats();
    return true;
}

void Lfx2Device::dx11_release()
{
    // Goes last, the device can go with it
    std::unique_ptr<lfx2::Dx11Context> released;

    if (auto self = active_instance.load(); self != nullptr && self->api == Api::D3D11)
    {
        std::scoped_lock guard(self->lock);
        dx11_immediate.store(nullptr, std::memory_order_release);
        self->open_frame.reset();
        self->dx11_device = nullptr;
        released = std::move(self->dx11);
    }
}

void Lfx2Device::dx11_present_end()
{
    auto self = active_instance.load();

    if (self == nullptr || self->api != Api::D3D11)
        return;

    std::scoped_lock guard(self->lock);
    self->dx11_presenting = false;

    if (self->dx11 != nullptr)
        self->dx11->end_present();
}

void Lfx2Device::dx11_command()
{
    constexpr lfx2::Timestamp POLL_INTERVAL = 250'000;

    // Never waits: this thread can hold the context's own lock, which the lock's owner may need. The next command does.
    std::unique_lock guard(lock, std::try_to_lock);

    if (!guard.owns_lock() || dx11 == nullptr || dx11_presenting || !is_tracking())
        return;

    // An implicit frame is queued before its sleep, the sleep would count as its work
    bool asleep = uses_implicit_frames() && sleeping.load(std::memory_order_acquire) &&
                  reflex.implicit_context().queued_frames() <= 1;

    if (open_frame == nullptr && !asleep && (open_frame = take_started_frame_locked()) != nullptr)
        dx11->begin_frame(open_frame);

    // The sooner a frame's times are known, the closer the next ones follow them
    if (auto now = lfx2::timestamp_now(); now - dx11_polled > POLL_INTERVAL)
    {
        dx11_polled = now;
        dx11->poll();
    }
}

void STDMETHODCALLTYPE Lfx2Device::hkOMSetRenderTargets(ID3D11DeviceContext* context, UINT count,
                                                        ID3D11RenderTargetView* const* targets,
                                                        ID3D11DepthStencilView* depth)
{
    dx11_before_command(context);
    o_OMSetRenderTargets(context, count, targets, depth);
}

void STDMETHODCALLTYPE Lfx2Device::hkOMSetRenderTargetsAndUAVs(ID3D11DeviceContext* context, UINT count,
                                                               ID3D11RenderTargetView* const* targets,
                                                               ID3D11DepthStencilView* depth, UINT uav_start,
                                                               UINT uav_count, ID3D11UnorderedAccessView* const* uavs,
                                                               const UINT* initial_counts)
{
    dx11_before_command(context);
    o_OMSetRenderTargetsAndUAVs(context, count, targets, depth, uav_start, uav_count, uavs, initial_counts);
}

void STDMETHODCALLTYPE Lfx2Device::hkDispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z)
{
    dx11_before_command(context);
    o_Dispatch(context, x, y, z);
}

void STDMETHODCALLTYPE Lfx2Device::hkExecuteCommandList(ID3D11DeviceContext* context, ID3D11CommandList* list,
                                                        BOOL restore_state)
{
    dx11_before_command(context);
    o_ExecuteCommandList(context, list, restore_state);
}

void Lfx2Device::dx11_before_command(ID3D11DeviceContext* context)
{
    if (context != dx11_immediate.load(std::memory_order_acquire))
        return;

    // Can send the frame's render start, which dx11_command takes. Not under the lock, the marker takes it.
    FrameMarkers::OnImmediateCommand();

    if (auto self = active_instance.load(); self != nullptr && self->api == Api::D3D11)
        self->dx11_command();
}

// D3D12

bool Lfx2Device::is_frame_queue(ID3D12CommandQueue* queue)
{
    {
        std::shared_lock guard(queue_mutex);

        if (auto it = frame_queues.find(queue); it != frame_queues.end())
            return it->second;
    }

    // Out of band work, frame generation, doesn't belong to any game frame
    bool frameQueue = queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT;

    if (frameQueue)
    {
        std::scoped_lock guard(out_of_band_mutex);
        frameQueue = !out_of_band_queues.contains(queue);
    }

    // OptiScaler's own devices aren't the game's
    if (frameQueue)
    {
        ID3D12Device* device = nullptr;

        if (queue->GetDevice(IID_PPV_ARGS(&device)) == S_OK)
        {
            frameQueue = device == device12;
            device->Release();
        }
        else
        {
            frameQueue = false;
        }
    }

    std::unique_lock guard(queue_mutex);
    frame_queues[queue] = frameQueue;
    return frameQueue;
}

void Lfx2Device::dx12_begin_implicit_frame_locked(bool critical)
{
    if (implicit_frame != nullptr)
        return;

    if ((implicit_frame = reflex.implicit_context().dequeue(critical)))
        dx12->begin_frame(implicit_frame);
}

void Lfx2Device::dx12_end_implicit_frame()
{
    if (!uses_implicit_frames() || !is_tracking())
        return;

    auto present_frame_id = out_of_band_present.load(std::memory_order_acquire);

    std::scoped_lock guard(lock);

    // With frame generation a game frame is presented more than once, its first present ends it
    if (present_frame_id != 0)
    {
        if (present_frame_id == last_present_frame_id)
            return;

        last_present_frame_id = present_frame_id;

        // Frame generation presents from its own thread, the sleep of the next game frame can already have queued it.
        // Ending that one here leaves every later frame without its GPU work, and the pacing with a stale frame time.
        if (implicit_frame == nullptr && reflex.implicit_context().queued_frames() <= 1)
            return;
    }

    dx12_begin_implicit_frame_locked(true);

    if (implicit_frame != nullptr)
    {
        dx12->end_frame(implicit_frame);
        implicit_frame.reset();
    }
}

void Lfx2Device::dx12_execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    std::scoped_lock guard(lock);

    // Another hook submits from inside this submission, the timestamp lists are still in use
    if (dx12_submitting)
    {
        o_ExecuteCommandLists(queue, count, lists);
        return;
    }

    if (uses_implicit_frames())
        dx12_begin_implicit_frame_locked(false);

    auto aux = dx12->before_submit(queue);
    dx12_submitting = true;

    if (aux.execute_before == nullptr && aux.execute_after == nullptr)
    {
        o_ExecuteCommandLists(queue, count, lists);
    }
    else
    {
        std::vector<ID3D12CommandList*> all;
        all.reserve(count + 2);

        if (aux.execute_before)
            all.push_back(aux.execute_before);

        all.insert(all.end(), lists, lists + count);

        if (aux.execute_after)
            all.push_back(aux.execute_after);

        o_ExecuteCommandLists(queue, (UINT) all.size(), all.data());
    }

    dx12_submitting = false;

    if (aux.execute_before)
        aux.execute_before->Release();
    if (aux.execute_after)
        aux.execute_after->Release();

    if (aux.signal_fence)
    {
        queue->Signal(aux.signal_fence, aux.signal_fence_value);
        aux.signal_fence->Release();
    }
}

void STDMETHODCALLTYPE Lfx2Device::hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                                         ID3D12CommandList* const* lists)
{
    auto self = active_instance.load();

    if (self == nullptr || self->api != Api::D3D12 || !self->is_tracking() || queue == nullptr ||
        !self->is_frame_queue(queue))
    {
        o_ExecuteCommandLists(queue, count, lists);
        return;
    }

    self->dx12_execute(queue, count, lists);
}

// D3D11 on DXVK and native Vulkan

bool Lfx2Device::vk_tracks_queue(VkQueue queue) const
{
    if (queue != vk_queue.load(std::memory_order_acquire) || !is_tracking())
        return false;

    // The FG output's own work in its present call doesn't belong to the game's frame
    if (api == Api::Vulkan)
        return !VulkanHooks::InFGCall();

    return api == Api::D3D11Vulkan && State::Instance().swapchainInteropApi != SwapchainInteropApi::Dx11wDx12;
}

// Which of the device's queues the game's frames are submitted to, for vk_game_present_locked
void Lfx2Device::vk_count_submit(VkQueue queue, uint32_t command_buffers)
{
    if (api != Api::Vulkan || VulkanHooks::InFGCall())
        return;

    for (size_t i = 0; i < vk_queues.size(); i++)
    {
        if (vk_queues[i].first != queue)
            continue;

        vk_submits[i].fetch_add(command_buffers, std::memory_order_relaxed);

        if (vk_marker_thread.load(std::memory_order_acquire) == GetCurrentThreadId())
            vk_marked_submits[i].fetch_add(command_buffers, std::memory_order_relaxed);

        return;
    }
}

void Lfx2Device::vk_begin_frame_locked()
{
    if (open_frame != nullptr)
        return;

    if ((open_frame = take_started_frame_locked()) != nullptr)
        vk->begin_frame(open_frame);
}

void Lfx2Device::vk_end_frame()
{
    std::scoped_lock guard(lock);

    if (open_frame == nullptr && uses_implicit_frames())
    {
        if ((open_frame = reflex.implicit_context().dequeue(true)))
            vk->begin_frame(open_frame);
    }

    if (open_frame != nullptr)
    {
        vk->end_frame(open_frame);
        open_frame.reset();
    }
}

void Lfx2Device::vk_game_present_locked()
{
    if (!vk_wanted)
        return;

    // The queue with the frame's work isn't always the one that presents: the game's own DLSSG presents from
    // Streamline's queue, which also gets about as many submissions. The command buffers submitted between the
    // render submit markers on their thread decide, without those the queue with the most command buffers since the
    // last present: the frame's work is many, the frame generation's and the overlay's a few.
    size_t candidate = vk_queues.size();
    uint32_t most = 0;
    bool marked = false;

    for (size_t i = 0; i < vk_queues.size(); i++)
    {
        auto markedCount = vk_marked_submits[i].exchange(0, std::memory_order_relaxed);
        auto count = vk_submits[i].exchange(0, std::memory_order_relaxed);

        // A transfer queue gets the marker thread's uploads while a level loads
        if (std::find(vk_untimed_queues.begin(), vk_untimed_queues.end(), vk_queues[i].first) !=
            vk_untimed_queues.end())
        {
            continue;
        }

        if (markedCount != 0 && (!marked || markedCount > most))
        {
            candidate = i;
            most = markedCount;
            marked = true;
        }
        else if (!marked && count > most)
        {
            candidate = i;
            most = count;
        }
    }

    auto tracked = vk_queue.load(std::memory_order_acquire);

    if (candidate == vk_queues.size())
    {
        // No submissions since the last present, the game's own DLSSG presents twice per frame
    }
    else if (vk_queues[candidate].first == tracked)
    {
        vk_other_presents = 0;
    }
    else if (tracked == VK_NULL_HANDLE)
    {
        vk_use_queue_locked(vk_queues[candidate].first, marked);
    }
    else if (vk_queue_marked && !marked)
    {
        // The count also has OptiScaler's and Streamline's on the queue that presents
    }
    else if (vk_queues[candidate].first != vk_other_queue)
    {
        vk_other_queue = vk_queues[candidate].first;
        vk_other_presents = 1;
    }
    else if (++vk_other_presents >= QUEUE_SWITCH_PRESENTS)
    {
        vk_use_queue_locked(vk_queues[candidate].first, marked);
    }

    // Without the context the frames are paced without their GPU times, nothing takes them at a submission
    if (vk == nullptr)
    {
        take_started_frame_locked();
        return;
    }

    // Frames with a present marker ended at it
    if (vk_present_marked && !uses_implicit_frames())
        return;

    // A present without a frame started since the last one ends nothing: the game's own DLSSG presents more than
    // once per game frame. Implicit frames don't pile up without the critical dequeue: the game submits work for
    // each of its frames, and the first submission after a present takes the oldest queued one. One without any
    // work leaves the queue a frame behind, the next one's submissions take it. More than 16 queued reset it.
    if (open_frame != nullptr)
    {
        vk->end_frame(open_frame);
        open_frame.reset();
    }
}

// The context signals a single timeline semaphore in the order its values are handed out, so it times a single
// queue
void Lfx2Device::vk_use_queue_locked(VkQueue queue, bool marked)
{
    auto it = std::find_if(vk_queues.begin(), vk_queues.end(), [queue](const auto& q) { return q.first == queue; });

    if (it == vk_queues.end())
        return;

    // The current queue stays when the other one can't be timed
    auto context = lfx2::VulkanContext::create(vk_gipa, vk_gdpa, vk_instance, vk_physical_device, vk_device, it->second,
                                               vk_synchronization2);

    if (context == nullptr)
    {
        LOG_INFO("LatencyFleX 2: can't time the Vulkan queue {:X} of family {}", (size_t) queue, it->second);
        vk_untimed_queues.push_back(queue);
        return;
    }

    if (vk_queue.load(std::memory_order_acquire) != VK_NULL_HANDLE)
        LOG_INFO("LatencyFleX 2: the frame's work is on another Vulkan queue, timing that one");

    // The old context waits for the submissions it handed out
    tracking.store(false, std::memory_order_release);

    if (open_frame != nullptr)
    {
        vk->end_frame(open_frame);
        open_frame.reset();
    }

    vk = std::move(context);

    vk_queue.store(queue, std::memory_order_release);
    vk_queue_marked = marked;
    vk_queue_family = it->second;
    vk_other_queue = VK_NULL_HANDLE;
    vk_other_presents = 0;

    tracking.store(true, std::memory_order_release);
    LOG_INFO("LatencyFleX 2: timing the game's Vulkan queue {:X}, family {}, picked by its {}", (size_t) queue,
             vk_queue_family, marked ? "submissions between the render submit markers" : "command buffer count");
}

VkResult Lfx2Device::vk_submit(PFN_vkQueueSubmit2 submit, VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                               VkFence fence)
{
    std::scoped_lock guard(lock);

    // The tracked queue can have changed while this waited
    if (!vk_tracks_queue(queue))
        return submit(queue, count, submits, fence);

    vk_begin_frame_locked();

    auto aux = vk->before_submit();

    if (!aux)
        return submit(queue, count, submits, fence);

    // The timestamps go after the first submission's waits and with the last one's command buffers, the semaphore
    // signals the end of the last one
    std::vector<VkSubmitInfo2> infos(submits, submits + count);
    std::vector<VkCommandBufferSubmitInfo> firstCommands;
    std::vector<VkCommandBufferSubmitInfo> lastCommands;
    std::vector<VkSemaphoreSubmitInfo> lastSignals;

    auto& first = infos.front();
    firstCommands.push_back({ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, aux->submit_before, 0 });
    firstCommands.insert(firstCommands.end(), first.pCommandBufferInfos,
                         first.pCommandBufferInfos + first.commandBufferInfoCount);
    first.commandBufferInfoCount = (uint32_t) firstCommands.size();
    first.pCommandBufferInfos = firstCommands.data();

    auto& last = infos.back();

    lastCommands.assign(last.pCommandBufferInfos, last.pCommandBufferInfos + last.commandBufferInfoCount);
    lastCommands.push_back({ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, aux->submit_after, 0 });
    last.commandBufferInfoCount = (uint32_t) lastCommands.size();
    last.pCommandBufferInfos = lastCommands.data();

    lastSignals.assign(last.pSignalSemaphoreInfos, last.pSignalSemaphoreInfos + last.signalSemaphoreInfoCount);
    lastSignals.push_back({ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, aux->signal_sem, aux->signal_sem_value,
                            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 });
    last.signalSemaphoreInfoCount = (uint32_t) lastSignals.size();
    last.pSignalSemaphoreInfos = lastSignals.data();

    return submit(queue, (uint32_t) infos.size(), infos.data(), fence);
}

VkResult Lfx2Device::vk_submit(PFN_vkQueueSubmit submit, VkQueue queue, uint32_t count, const VkSubmitInfo* submits,
                               VkFence fence)
{
    std::scoped_lock guard(lock);

    if (!vk_tracks_queue(queue))
        return submit(queue, count, submits, fence);

    vk_begin_frame_locked();

    auto aux = vk->before_submit();

    if (!aux)
        return submit(queue, count, submits, fence);

    // The begin timestamp goes after the first batch's waits, a batch of its own after the last one has the end
    // timestamp and the semaphore signal. The game's batches keep their semaphores and pNext chains.
    std::vector<VkSubmitInfo> infos(submits, submits + count);
    std::vector<VkCommandBuffer> firstCommands;

    auto& first = infos.front();
    firstCommands.reserve(first.commandBufferCount + 1);
    firstCommands.push_back(aux->submit_before);
    firstCommands.insert(firstCommands.end(), first.pCommandBuffers, first.pCommandBuffers + first.commandBufferCount);
    first.commandBufferCount = (uint32_t) firstCommands.size();
    first.pCommandBuffers = firstCommands.data();

    VkTimelineSemaphoreSubmitInfo timeline { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    timeline.signalSemaphoreValueCount = 1;
    timeline.pSignalSemaphoreValues = &aux->signal_sem_value;

    VkSubmitInfo after { VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline };
    after.commandBufferCount = 1;
    after.pCommandBuffers = &aux->submit_after;
    after.signalSemaphoreCount = 1;
    after.pSignalSemaphores = &aux->signal_sem;
    infos.push_back(after);

    return submit(queue, (uint32_t) infos.size(), infos.data(), fence);
}

VkResult VKAPI_CALL Lfx2Device::hkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
    auto self = active_instance.load();

    if (self != nullptr && submits != nullptr)
    {
        uint32_t buffers = 0;

        for (uint32_t i = 0; i < count; i++)
            buffers += submits[i].commandBufferCount;

        self->vk_count_submit(queue, buffers);
    }

    if (self == nullptr || count == 0 || submits == nullptr || !can_extend(submits[0]) || !self->vk_tracks_queue(queue))
        return submit_hook.original(queue, count, submits, fence);

    return self->vk_submit(submit_hook.original, queue, count, submits, fence);
}

VkResult Lfx2Device::vk_hooked_submit(PFN_vkQueueSubmit2 submit, VkQueue queue, uint32_t count,
                                      const VkSubmitInfo2* submits, VkFence fence)
{
    auto self = active_instance.load();

    if (self != nullptr && submits != nullptr)
    {
        uint32_t buffers = 0;

        for (uint32_t i = 0; i < count; i++)
            buffers += submits[i].commandBufferInfoCount;

        self->vk_count_submit(queue, buffers);
    }

    // The timestamps' command buffers aren't protected
    if (self == nullptr || count == 0 || submits == nullptr ||
        ((submits[0].flags | submits[count - 1].flags) & VK_SUBMIT_PROTECTED_BIT) != 0 || !self->vk_tracks_queue(queue))
    {
        return submit(queue, count, submits, fence);
    }

    return self->vk_submit(submit, queue, count, submits, fence);
}

VkResult VKAPI_CALL Lfx2Device::hkQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                               VkFence fence)
{
    return vk_hooked_submit(submit2_hook.original, queue, count, submits, fence);
}

VkResult VKAPI_CALL Lfx2Device::hkQueueSubmit2KHR(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                                  VkFence fence)
{
    return vk_hooked_submit(submit2_khr_hook.original, queue, count, submits, fence);
}

VkResult VKAPI_CALL Lfx2Device::hkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
{
    // DXVK presents on its submission thread after the frame's submissions, native presents come from the Vulkan
    // hooks
    if (auto self = active_instance.load();
        self != nullptr && self->api == Api::D3D11Vulkan && self->vk_tracks_queue(queue))
    {
        self->vk_end_frame();
    }

    return present_hook.original(queue, info);
}
