#pragma once

#include <d3d12.h>
#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>

#include <wrl/client.h>

MIDL_INTERFACE("39da4e09-bd1c-4198-9fae-86bbe3be41fd") ID3D12DXVKInteropDevice;

class Vkd3dSubmitter;

// Submits D3D12 lists between two parts of a split Vulkan submit, needs vkd3d-proton.
//
// vkd3d-proton does ID3D12CommandQueue::Wait for a shared fence on the CPU. The upscale and its signal get to the
// driver only when the GPU is done with everything before them. Until then the game can't wait for or present with a
// binary semaphore of a later submit (VUID-vkQueueSubmit-pWaitSemaphores-03238,
// VUID-vkQueuePresentKHR-pWaitSemaphores-03268), Mesa blocks it there and the game and the GPU end up taking turns.
// Here every signal is submitted before its wait and all of the waiting is done by the GPU.
class Vkd3dQueue : public std::enable_shared_from_this<Vkd3dQueue>
{
  public:
    static constexpr uint32_t MAX_SLOTS = 3;

    // Returns nullptr when D3D12 isn't vkd3d-proton or semaphores can't be shared with it
    static std::shared_ptr<Vkd3dQueue> Create(ID3D12Device* device, ID3D12CommandQueue* queue, VkDevice vkDevice,
                                              PFN_vkGetDeviceProcAddr vkGdpa);
    ~Vkd3dQueue();

    Vkd3dQueue(const Vkd3dQueue&) = delete;
    Vkd3dQueue& operator=(const Vkd3dQueue&) = delete;

    // Semaphores of the game's device
    VkSemaphore CopiedSemaphore() const { return _copied.vk; }
    VkSemaphore UpscaledSemaphore() const { return _upscaled.vk; }

    // The slot's list is recorded and has to get to Execute or Abort. doneSemaphore is signaled by the submit that uses
    // the upscaled image
    void SetRecorded(uint32_t slot, VkSemaphore doneSemaphore, uint64_t doneValue);

    // Value of both semaphores for the next Execute, calls have to be in the submit order
    uint64_t Reserve(VkQueue vkQueue, uint32_t slot);

    // The submit signaling CopiedSemaphore has to be already done, UpscaledSemaphore is signaled even on a failure
    void Execute(ID3D12CommandList* commandList, uint64_t value, uint32_t slot);

    // The game won't submit it. The list still runs, upscalers count on what they recorded there
    void Abort(ID3D12CommandList* commandList, uint32_t slot);

    // Waits for Execute or Abort of the slot's list, false on a timeout
    bool WaitUntilSubmitted(uint32_t slot, uint32_t timeoutMs);

    // Waits until the GPU is done with the slot
    void WaitUntilDone(uint32_t slot);

    // Waits until every list is submitted, false on a timeout
    bool Flush(uint32_t timeoutMs);

    // A submit failed, its semaphores won't be signaled
    void SetFailed();
    bool Failed() const { return _failed; }

  private:
    // The same timeline semaphore on both devices
    struct SharedSemaphore
    {
        VkSemaphore vk = VK_NULL_HANDLE;
        VkSemaphore vkd3d = VK_NULL_HANDLE;
    };

    enum class SlotState : uint8_t
    {
        Free,
        Recorded,
        Executed,
        Aborted
    };

    struct Slot
    {
        SlotState state = SlotState::Free;
        uint64_t fenceValue = 0;
        VkSemaphore doneSemaphore = VK_NULL_HANDLE;
        uint64_t doneValue = 0;
    };

    Microsoft::WRL::ComPtr<ID3D12DXVKInteropDevice> _interop;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
    // vkd3d-proton's own object, _queue can be wrapped
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> _interopQueue;
    Microsoft::WRL::ComPtr<ID3D12Fence> _fence;
    HANDLE _fenceEvent = nullptr;

    VkDevice _vkDevice = VK_NULL_HANDLE;
    VkDevice _vkd3dDevice = VK_NULL_HANDLE;
    VkQueue _vkd3dQueue = VK_NULL_HANDLE;

    SharedSemaphore _copied {};
    SharedSemaphore _upscaled {};

    PFN_vkWaitSemaphores _vkWaitSemaphores = nullptr;
    PFN_vkDestroySemaphore _vkd3dDestroySemaphore = nullptr;
    PFN_vkQueueSubmit _vkd3dQueueSubmit = nullptr;
    PFN_vkSignalSemaphore _vkd3dSignalSemaphore = nullptr;

    std::shared_ptr<Vkd3dSubmitter> _submitter;
    std::atomic<bool> _failed = false;

    // Protects everything below
    std::mutex _mutex;
    std::condition_variable _slotChanged;
    std::array<Slot, MAX_SLOTS> _slots {};
    uint64_t _value = 0;
    uint64_t _fenceValue = 0;

    VkQueue _lastQueue = VK_NULL_HANDLE;
    VkSemaphore _lastDoneSemaphore = VK_NULL_HANDLE;
    uint64_t _lastDoneValue = 0;

    Vkd3dQueue() = default;

    bool Init(ID3D12Device* device, ID3D12CommandQueue* queue, VkDevice vkDevice, PFN_vkGetDeviceProcAddr vkGdpa);
    void ExecuteList(ID3D12CommandList* commandList, uint64_t fenceValue);
    void SubmitOrdered(ID3D12CommandList* commandList, uint64_t value, uint64_t fenceValue);
    bool SubmitSemaphore(VkSemaphore wait, VkSemaphore signal, uint64_t value);
    void WaitForSemaphore(VkSemaphore semaphore, uint64_t value);
};
