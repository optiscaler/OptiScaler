#include "pch.h"
#include "lfx2_device.h"

#include <State.h>
#include <detours/detours.h>

#include <unordered_set>
#include <vector>

namespace
{
constexpr uint32_t MARKER_RENDERSUBMIT_START = 2;
constexpr uint32_t MARKER_RENDERSUBMIT_END = 3;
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

using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_ExecuteCommandLists o_ExecuteCommandLists = nullptr;
PFN_vkQueueSubmit2 o_QueueSubmit2 = nullptr;
PFN_vkQueuePresentKHR o_QueuePresentKHR = nullptr;
std::mutex hook_mutex;

template <typename T> void detour(T& original, void* hook, const char* name)
{
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) original, hook);

    if (DetourTransactionCommit() == NO_ERROR)
        LOG_INFO("LatencyFleX 2: hooked {}", name);
    else
        LOG_ERROR("LatencyFleX 2: can't hook {}", name);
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
        LOG_INFO("LatencyFleX 2 needs DXVK for D3D11");
        return false;
    }

    interop->GetVulkanHandles(&vk_instance, &vk_physical_device, &vk_device);
    interop->GetSubmissionQueue(&vk_queue, &vk_queue_family);
    interop->Release();

    // DXVK loads winevulkan directly under Wine
    HMODULE loader = GetModuleHandleW(L"winevulkan.dll");

    if (loader == nullptr)
        loader = GetModuleHandleW(L"vulkan-1.dll");

    if (loader != nullptr)
        vk_gipa = (PFN_vkGetInstanceProcAddr) GetProcAddress(loader, "vkGetInstanceProcAddr");

    if (vk_gipa == nullptr || vk_device == VK_NULL_HANDLE || vk_queue == VK_NULL_HANDLE)
    {
        LOG_ERROR("LatencyFleX 2: can't get DXVK's Vulkan device");
        return false;
    }

    auto gdpa = (PFN_vkGetDeviceProcAddr) vk_gipa(vk_instance, "vkGetDeviceProcAddr");

    std::scoped_lock guard(hook_mutex);

    if (o_QueueSubmit2 == nullptr && gdpa != nullptr)
    {
        o_QueueSubmit2 = (PFN_vkQueueSubmit2) gdpa(vk_device, "vkQueueSubmit2");

        if (o_QueueSubmit2 == nullptr)
            o_QueueSubmit2 = (PFN_vkQueueSubmit2) gdpa(vk_device, "vkQueueSubmit2KHR");

        if (o_QueueSubmit2 != nullptr)
            detour(o_QueueSubmit2, (void*) &hkQueueSubmit2, "vkQueueSubmit2");
    }

    if (o_QueuePresentKHR == nullptr && gdpa != nullptr)
    {
        o_QueuePresentKHR = (PFN_vkQueuePresentKHR) gdpa(vk_device, "vkQueuePresentKHR");

        if (o_QueuePresentKHR != nullptr)
            detour(o_QueuePresentKHR, (void*) &hkQueuePresentKHR, "vkQueuePresentKHR");
    }

    if (o_QueueSubmit2 == nullptr || o_QueuePresentKHR == nullptr)
        return false;

    LOG_INFO("LatencyFleX 2: timing DXVK's Vulkan submissions");
    return true;
}

void Lfx2Device::set_active(std::shared_ptr<Lfx2Device> instance) { active_instance.store(std::move(instance)); }

Lfx2Device::~Lfx2Device() = default;

// GPU timing stays on once started, latency reports of games with markers need it without pacing too
bool Lfx2Device::start_tracking_locked()
{
    if (is_tracking())
        return true;

    if (api == Api::D3D12 && dx12 == nullptr && (dx12 = lfx2::Dx12Context::create(device12)) == nullptr)
    {
        LOG_ERROR("LatencyFleX 2: can't create the D3D12 context");
        return false;
    }

    if (api == Api::D3D11Vulkan && vk == nullptr &&
        (vk = lfx2::VulkanContext::create(vk_gipa, vk_instance, vk_physical_device, vk_device, vk_queue_family)) ==
            nullptr)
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
        reflex.sleep();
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

    // DXVK submits the frame's work later from its own thread, the first submission after its previous present
    // starts it (vk_begin_frame_locked)
    if (marker == MARKER_RENDERSUBMIT_START)
    {
        std::scoped_lock guard(lock);
        vk_pending_frames.push_back(std::move(frame));

        // Frames that never reach a present (loading screens) don't hold up the later ones
        while (vk_pending_frames.size() > 4)
            vk_pending_frames.pop_front();
    }
}

// From OptiScaler's swapchain

void Lfx2Device::swapchain_present()
{
    auto self = active_instance.load();

    if (self == nullptr)
        return;

    if (self->api == Api::D3D12)
    {
        self->dx12_end_implicit_frame();
    }
    else if (State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 && self->uses_implicit_frames())
    {
        // DXVK doesn't present when OptiScaler presents the D3D11 frames through D3D12, the frames are paced
        // without their GPU time then
        self->reflex.implicit_context().dequeue(true);
    }

    self->notify_present();
}

void Lfx2Device::swapchain_changed()
{
    auto self = active_instance.load();

    if (self == nullptr || !self->uses_implicit_frames())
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

    if (uses_implicit_frames())
        dx12_begin_implicit_frame_locked(false);

    auto aux = dx12->before_submit(queue);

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

// D3D11 on DXVK

bool Lfx2Device::vk_tracks_queue(VkQueue queue) const
{
    return api == Api::D3D11Vulkan && queue == vk_queue && is_tracking() &&
           State::Instance().swapchainInteropApi != SwapchainInteropApi::Dx11wDx12;
}

void Lfx2Device::vk_begin_frame_locked()
{
    if (vk_frame != nullptr)
        return;

    if (uses_implicit_frames())
    {
        vk_frame = reflex.implicit_context().dequeue(false);
    }
    else if (!vk_pending_frames.empty())
    {
        vk_frame = std::move(vk_pending_frames.front());
        vk_pending_frames.pop_front();
    }

    if (vk_frame != nullptr)
        vk->begin_frame(vk_frame);
}

void Lfx2Device::vk_end_frame()
{
    std::scoped_lock guard(lock);

    if (vk_frame == nullptr && uses_implicit_frames())
    {
        if ((vk_frame = reflex.implicit_context().dequeue(true)))
            vk->begin_frame(vk_frame);
    }

    if (vk_frame != nullptr)
    {
        vk->end_frame(vk_frame);
        vk_frame.reset();
    }
}

VkResult Lfx2Device::vk_submit(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
    std::scoped_lock guard(lock);

    vk_begin_frame_locked();

    auto aux = vk->before_submit();

    if (!aux)
        return o_QueueSubmit2(queue, count, submits, fence);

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

    return o_QueueSubmit2(queue, (uint32_t) infos.size(), infos.data(), fence);
}

VkResult VKAPI_CALL Lfx2Device::hkQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                               VkFence fence)
{
    auto self = active_instance.load();

    if (self == nullptr || count == 0 || submits == nullptr || !self->vk_tracks_queue(queue))
        return o_QueueSubmit2(queue, count, submits, fence);

    return self->vk_submit(queue, count, submits, fence);
}

VkResult VKAPI_CALL Lfx2Device::hkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
{
    // DXVK presents on its submission thread after the frame's submissions
    if (auto self = active_instance.load(); self != nullptr && self->vk_tracks_queue(queue))
        self->vk_end_frame();

    return o_QueuePresentKHR(queue, info);
}
