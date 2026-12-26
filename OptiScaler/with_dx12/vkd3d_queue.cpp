#include <pch.h>
#include "vkd3d_queue.h"

#include <State.h>
#include <Util.h>
#include <misc/DeferredRelease.h>
#include <misc/IdentifyGpu.h>

#include <deque>
#include <functional>
#include <thread>
#include <unordered_map>

// Runs submits to one of vkd3d-proton's Vulkan queues, in the order they were added.
//
// They can block until the game's submit before them can run. When that one waits for something the game signals later
// from the same thread, only a different thread can be blocked.
// D3D12 queues of several upscalers are the same Vulkan queue on RADV, a wait of one of them must not get in front of
// a signal of another, so they share it.
class Vkd3dSubmitter
{
    // Out of the object, the thread can outlive it
    struct Shared
    {
        std::mutex mutex;
        std::condition_variable added;
        std::condition_variable done;
        std::deque<std::function<void()>> works;
        bool working = false;
        bool stopped = false;

        bool Idle() const { return works.empty() && !working; }
    };

    static constexpr uint32_t MAX_TIMEOUTS = 3;
    static constexpr uint32_t PROBE_INTERVAL = 64;

    std::shared_ptr<Shared> _shared = std::make_shared<Shared>();
    uint32_t _timeouts = 0;
    uint32_t _skippedWaits = 0;

    static void Worker(std::shared_ptr<Shared> shared)
    {
        std::unique_lock lock(shared->mutex);

        while (true)
        {
            shared->added.wait(lock, [&] { return shared->stopped || !shared->works.empty(); });

            if (shared->works.empty())
                break;

            auto work = std::move(shared->works.front());
            shared->works.pop_front();
            shared->working = true;
            lock.unlock();

            work();
            // Can hold the last reference to the submitter
            work = nullptr;

            lock.lock();
            shared->working = false;
            shared->done.notify_all();
        }
    }

  public:
    Vkd3dSubmitter() { std::thread(Worker, _shared).detach(); }

    ~Vkd3dSubmitter()
    {
        std::scoped_lock lock(_shared->mutex);
        _shared->stopped = true;
        _shared->added.notify_one();
    }

    static std::shared_ptr<Vkd3dSubmitter> Get(VkQueue queue)
    {
        static std::mutex mutex;
        static std::unordered_map<VkQueue, std::weak_ptr<Vkd3dSubmitter>> submitters;

        std::scoped_lock lock(mutex);
        auto submitter = submitters[queue].lock();
        if (submitter == nullptr)
        {
            submitter = std::make_shared<Vkd3dSubmitter>();
            submitters[queue] = submitter;
        }

        return submitter;
    }

    void Add(std::function<void()> work)
    {
        std::scoped_lock lock(_shared->mutex);
        _shared->works.push_back(std::move(work));
        _shared->added.notify_one();
    }

    bool Flush(uint32_t timeoutMs)
    {
        std::unique_lock lock(_shared->mutex);
        return _shared->done.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return _shared->Idle(); });
    }

    // Lets the driver see signals of the added works before the game's next submit waits for them.
    // Games that submit a wait before its signal block it every time, then it's only checked from time to time
    void WaitForWorks()
    {
        std::unique_lock lock(_shared->mutex);

        const bool probe = _timeouts >= MAX_TIMEOUTS;
        if (probe && ++_skippedWaits < PROBE_INTERVAL)
            return;

        _skippedWaits = 0;

        if (_shared->done.wait_for(lock, std::chrono::milliseconds(probe ? 2 : 50), [&] { return _shared->Idle(); }))
        {
            _timeouts = probe ? MAX_TIMEOUTS - 1 : 0;
            return;
        }

        if (!probe && ++_timeouts == MAX_TIMEOUTS)
            LOG_WARN("Submits to vkd3d-proton's queue are blocked, not waiting for them anymore");
    }
};

std::shared_ptr<Vkd3dQueue> Vkd3dQueue::Create(ID3D12Device* device, ID3D12CommandQueue* queue, VkDevice vkDevice,
                                               PFN_vkGetDeviceProcAddr vkGdpa)
{
    if (device == nullptr || queue == nullptr || vkDevice == VK_NULL_HANDLE || vkGdpa == nullptr)
        return nullptr;

    std::shared_ptr<Vkd3dQueue> result(new Vkd3dQueue());
    if (!result->Init(device, queue, vkDevice, vkGdpa))
        return nullptr;

    LOG_INFO("D3D12 work is ordered with vkd3d-proton's Vulkan queue");
    return result;
}

bool Vkd3dQueue::Init(ID3D12Device* device, ID3D12CommandQueue* queue, VkDevice vkDevice,
                      PFN_vkGetDeviceProcAddr vkGdpa)
{
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&_interop))))
        return false;

    _queue = queue;
    _vkDevice = vkDevice;

    // Older vkd3d-proton versions take the queue as their own object without checking
    ID3D12CommandQueue* interopQueue = Util::WithoutReShade(queue);
    if (Util::IsReShadeQueue(interopQueue))
    {
        LOG_WARN("D3D12 queue is wrapped by an old ReShade version");
        return false;
    }

    _interopQueue = interopQueue;

    VkInstance vkd3dInstance = VK_NULL_HANDLE;
    VkPhysicalDevice vkd3dPhysicalDevice = VK_NULL_HANDLE;
    UINT32 vkd3dQueueFamily = 0;
    if (FAILED(_interop->GetVulkanHandles(&vkd3dInstance, &vkd3dPhysicalDevice, &_vkd3dDevice)) ||
        FAILED(_interop->GetVulkanQueueInfo(_interopQueue.Get(), &_vkd3dQueue, &vkd3dQueueFamily)) ||
        _vkd3dDevice == VK_NULL_HANDLE || _vkd3dQueue == VK_NULL_HANDLE)
    {
        LOG_WARN("Can't get Vulkan objects of vkd3d-proton");
        return false;
    }

    // vkd3d-proton takes Vulkan straight from winevulkan, a loader next to the game doesn't know its device
    auto winevulkan = GetModuleHandleW(L"winevulkan.dll");
    auto vkd3dGdpa =
        winevulkan != nullptr ? (PFN_vkGetDeviceProcAddr) GetProcAddress(winevulkan, "vkGetDeviceProcAddr") : nullptr;
    if (vkd3dGdpa == nullptr)
    {
        LOG_WARN("winevulkan.dll isn't loaded");
        return false;
    }

    auto createSemaphore = (PFN_vkCreateSemaphore) vkGdpa(_vkDevice, "vkCreateSemaphore");
    auto getSemaphoreHandle = (PFN_vkGetSemaphoreWin32HandleKHR) vkGdpa(_vkDevice, "vkGetSemaphoreWin32HandleKHR");
    _vkWaitSemaphores = (PFN_vkWaitSemaphores) vkGdpa(_vkDevice, "vkWaitSemaphores");
    if (_vkWaitSemaphores == nullptr)
        _vkWaitSemaphores = (PFN_vkWaitSemaphores) vkGdpa(_vkDevice, "vkWaitSemaphoresKHR");

    auto vkd3dCreateSemaphore = (PFN_vkCreateSemaphore) vkd3dGdpa(_vkd3dDevice, "vkCreateSemaphore");
    auto vkd3dImportSemaphore =
        (PFN_vkImportSemaphoreWin32HandleKHR) vkd3dGdpa(_vkd3dDevice, "vkImportSemaphoreWin32HandleKHR");
    _vkd3dDestroySemaphore = (PFN_vkDestroySemaphore) vkd3dGdpa(_vkd3dDevice, "vkDestroySemaphore");
    _vkd3dQueueSubmit = (PFN_vkQueueSubmit) vkd3dGdpa(_vkd3dDevice, "vkQueueSubmit");
    _vkd3dSignalSemaphore = (PFN_vkSignalSemaphore) vkd3dGdpa(_vkd3dDevice, "vkSignalSemaphore");

    if (createSemaphore == nullptr || getSemaphoreHandle == nullptr || _vkWaitSemaphores == nullptr ||
        vkd3dCreateSemaphore == nullptr || vkd3dImportSemaphore == nullptr || _vkd3dDestroySemaphore == nullptr ||
        _vkd3dQueueSubmit == nullptr || _vkd3dSignalSemaphore == nullptr)
    {
        LOG_WARN("Vulkan functions for sharing semaphores are missing");
        return false;
    }

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence))))
        return false;

    _fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (_fenceEvent == nullptr)
        return false;

    for (auto* semaphore : { &_copied, &_upscaled })
    {
        // Not a D3D12 fence, Proton signals those from the CPU
        VkExportSemaphoreCreateInfo exportInfo { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
        exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;

        VkSemaphoreTypeCreateInfo typeInfo { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
        typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;

        VkSemaphoreCreateInfo createInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &typeInfo };

        auto result = vkd3dCreateSemaphore(_vkd3dDevice, &createInfo, nullptr, &semaphore->vkd3d);
        if (result == VK_SUCCESS)
        {
            typeInfo.pNext = &exportInfo;
            result = createSemaphore(_vkDevice, &createInfo, nullptr, &semaphore->vk);
        }

        HANDLE handle = nullptr;
        if (result == VK_SUCCESS)
        {
            VkSemaphoreGetWin32HandleInfoKHR handleInfo { VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR };
            handleInfo.semaphore = semaphore->vk;
            handleInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            result = getSemaphoreHandle(_vkDevice, &handleInfo, &handle);
        }

        if (result == VK_SUCCESS)
        {
            VkImportSemaphoreWin32HandleInfoKHR importInfo { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
            importInfo.semaphore = semaphore->vkd3d;
            importInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            importInfo.handle = handle;
            result = vkd3dImportSemaphore(_vkd3dDevice, &importInfo);
        }

        if (handle != nullptr)
            CloseHandle(handle);

        if (result != VK_SUCCESS)
        {
            LOG_WARN("Can't share a semaphore with vkd3d-proton: {}", (int) result);
            return false;
        }
    }

    _submitter = Vkd3dSubmitter::Get(_vkd3dQueue);

    return true;
}

Vkd3dQueue::~Vkd3dQueue()
{
    if (State::Instance().isShuttingDown)
        return;

    // Submits of the last frames can still be using them
    if (_copied.vk != VK_NULL_HANDLE || _upscaled.vk != VK_NULL_HANDLE)
    {
        DeferredRelease::Enqueue(
            [device = _vkDevice, copied = _copied.vk, upscaled = _upscaled.vk]()
            {
                vkDestroySemaphore(device, copied, nullptr);
                vkDestroySemaphore(device, upscaled, nullptr);
            },
            (uint64_t) _vkDevice);
    }

    DeferredRelease::Enqueue(
        [interop = _interop, queue = _queue, interopQueue = _interopQueue, fence = _fence, event = _fenceEvent,
         device = _vkd3dDevice, destroy = _vkd3dDestroySemaphore, copied = _copied.vkd3d, upscaled = _upscaled.vkd3d]()
        {
            if (destroy != nullptr)
            {
                destroy(device, copied, nullptr);
                destroy(device, upscaled, nullptr);
            }

            if (event != nullptr)
                CloseHandle(event);
        });
}

void Vkd3dQueue::SetRecorded(uint32_t slot, VkSemaphore doneSemaphore, uint64_t doneValue)
{
    std::scoped_lock lock(_mutex);
    _slots[slot] = { SlotState::Recorded, 0, doneSemaphore, doneValue };
}

uint64_t Vkd3dQueue::Reserve(VkQueue vkQueue, uint32_t slot)
{
    uint64_t value = 0;
    VkSemaphore previousSemaphore = VK_NULL_HANDLE;
    uint64_t previousValue = 0;
    {
        std::scoped_lock lock(_mutex);

        // Shared images are used again every frame, only submits of the same queue are ordered with each other
        if (_lastQueue != vkQueue)
        {
            previousSemaphore = _lastDoneSemaphore;
            previousValue = _lastDoneValue;
        }

        _lastQueue = vkQueue;
        _lastDoneSemaphore = _slots[slot].doneSemaphore;
        _lastDoneValue = _slots[slot].doneValue;
        value = ++_value;
    }

    if (previousSemaphore != VK_NULL_HANDLE)
        WaitForSemaphore(previousSemaphore, previousValue);

    return value;
}

bool Vkd3dQueue::SubmitSemaphore(VkSemaphore wait, VkSemaphore signal, uint64_t value)
{
    constexpr VkPipelineStageFlags allCommands = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    VkTimelineSemaphoreSubmitInfo timelineInfo { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    VkSubmitInfo submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO, &timelineInfo };

    if (wait != VK_NULL_HANDLE)
    {
        timelineInfo.waitSemaphoreValueCount = 1;
        timelineInfo.pWaitSemaphoreValues = &value;
        submitInfo.waitSemaphoreCount = 1;
        submitInfo.pWaitSemaphores = &wait;
        submitInfo.pWaitDstStageMask = &allCommands;
    }

    if (signal != VK_NULL_HANDLE)
    {
        timelineInfo.signalSemaphoreValueCount = 1;
        timelineInfo.pSignalSemaphoreValues = &value;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &signal;
    }

    // Returns after everything given to the D3D12 queue is submitted. D3D12 queue can't be used until the unlock
    if (FAILED(_interop->LockCommandQueue(_interopQueue.Get())))
    {
        LOG_ERROR("LockCommandQueue failed");
        return false;
    }

    const auto result = _vkd3dQueueSubmit(_vkd3dQueue, 1, &submitInfo, VK_NULL_HANDLE);
    _interop->UnlockCommandQueue(_queue.Get());

    if (result != VK_SUCCESS)
        LOG_ERROR("vkQueueSubmit on vkd3d-proton's queue failed: {}", (int) result);

    return result == VK_SUCCESS;
}

void Vkd3dQueue::ExecuteList(ID3D12CommandList* commandList, uint64_t fenceValue)
{
    _queue->ExecuteCommandLists(1, &commandList);

    if (_queue->Signal(_fence.Get(), fenceValue) != S_OK)
        LOG_ERROR("Can't signal the D3D12 fence");
}

void Vkd3dQueue::SubmitOrdered(ID3D12CommandList* commandList, uint64_t value, uint64_t fenceValue)
{
    if (!_failed && SubmitSemaphore(_copied.vkd3d, VK_NULL_HANDLE, value))
    {
        ExecuteList(commandList, fenceValue);

        if (SubmitSemaphore(VK_NULL_HANDLE, _upscaled.vkd3d, value))
            return;
    }

    LOG_ERROR("Upscale wasn't submitted to D3D12");
    SetFailed();

    // Rest of the game's frame waits for it
    VkSemaphoreSignalInfo signalInfo { VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO };
    signalInfo.semaphore = _upscaled.vkd3d;
    signalInfo.value = value;
    _vkd3dSignalSemaphore(_vkd3dDevice, &signalInfo);
}

void Vkd3dQueue::Execute(ID3D12CommandList* commandList, uint64_t value, uint32_t slot)
{
    {
        // Works have to be added in the order of fence values
        std::scoped_lock lock(_mutex);

        _slots[slot].state = SlotState::Executed;
        _slots[slot].fenceValue = ++_fenceValue;

        _submitter->Add([self = shared_from_this(), list = Microsoft::WRL::ComPtr<ID3D12CommandList>(commandList),
                         value, fenceValue = _fenceValue]() { self->SubmitOrdered(list.Get(), value, fenceValue); });
    }

    _slotChanged.notify_all();
    _submitter->WaitForWorks();
}

void Vkd3dQueue::Abort(ID3D12CommandList* commandList, uint32_t slot)
{
    {
        std::scoped_lock lock(_mutex);

        if (_slots[slot].state != SlotState::Recorded)
            return;

        _slots[slot].state = SlotState::Aborted;
        _slots[slot].fenceValue = ++_fenceValue;

        _submitter->Add([self = shared_from_this(), list = Microsoft::WRL::ComPtr<ID3D12CommandList>(commandList),
                         fenceValue = _fenceValue]() { self->ExecuteList(list.Get(), fenceValue); });
    }

    _slotChanged.notify_all();
}

bool Vkd3dQueue::WaitUntilSubmitted(uint32_t slot, uint32_t timeoutMs)
{
    std::unique_lock lock(_mutex);
    return _slotChanged.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                 [&] { return _failed || _slots[slot].state != SlotState::Recorded; });
}

void Vkd3dQueue::WaitUntilDone(uint32_t slot)
{
    Slot previous {};
    {
        std::scoped_lock lock(_mutex);
        std::swap(previous, _slots[slot]);
    }

    if (previous.state == SlotState::Executed)
        WaitForSemaphore(previous.doneSemaphore, previous.doneValue);

    if (previous.state != SlotState::Executed && previous.state != SlotState::Aborted)
        return;

    // With an executed one it was signaled before the semaphore above or it's about to be
    while (!_failed && _fence->GetCompletedValue() < previous.fenceValue)
    {
        if (_fence->SetEventOnCompletion(previous.fenceValue, _fenceEvent) != S_OK ||
            WaitForSingleObject(_fenceEvent, 1000) == WAIT_FAILED)
            break;
    }
}

bool Vkd3dQueue::Flush(uint32_t timeoutMs) { return _submitter->Flush(timeoutMs); }

void Vkd3dQueue::SetFailed()
{
    {
        std::scoped_lock lock(_mutex);
        _failed = true;
    }

    _slotChanged.notify_all();
}

void Vkd3dQueue::WaitForSemaphore(VkSemaphore semaphore, uint64_t value)
{
    VkSemaphoreWaitInfo waitInfo { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    waitInfo.semaphoreCount = 1;
    waitInfo.pSemaphores = &semaphore;
    waitInfo.pValues = &value;

    // GPU can be just slow (shader compiles etc.)
    while (!_failed)
    {
        const auto result = _vkWaitSemaphores(_vkDevice, &waitInfo, 1'000'000'000);
        if (result == VK_SUCCESS)
            return;

        if (result == VK_TIMEOUT)
        {
            LOG_WARN("Still waiting for a previous upscale");
            continue;
        }

        LOG_ERROR("vkWaitSemaphores error: {}", (int) result);
        SetFailed();
    }
}
