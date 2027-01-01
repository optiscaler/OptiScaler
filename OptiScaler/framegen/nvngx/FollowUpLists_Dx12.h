#pragma once

#include <d3d12.h>

#include <memory>
#include <optional>
#include <span>
#include <vector>

// Command lists that run right after someone else's command list, which is executed by code that can't be changed
// (Streamline executes the list of an evaluate).
//
// A provider can hook ExecuteCommandLists to run lists of its own after the one it was evaluated on. The hook here is
// put over that one, so the follow-up runs after the provider's lists and before the caller's next call on the queue,
// which signals that its list is done. Every provider brings a hook of its own, so Begin checks that the one here is
// still on top.
//
// The caller records more barriers after the evaluate. They are followed, so that the follow-up gets its resources in
// the states it was recorded for and leaves them in the ones the caller expects.
class FollowUpLists_Dx12
{
  public:
    struct Resource
    {
        ID3D12Resource* resource = nullptr;
        // At this point of the followed list, and at the begin and the end of the follow-up
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };

    explicit FollowUpLists_Dx12(ID3D12Device* device) : _device(device) {}

    // What still waits for its list never runs
    ~FollowUpLists_Dx12();

    FollowUpLists_Dx12(const FollowUpLists_Dx12&) = delete;
    FollowUpLists_Dx12& operator=(const FollowUpLists_Dx12&) = delete;

    // An open list of the same type to record the follow-up of followed into, null when there can't be one
    ID3D12GraphicsCommandList* Begin(ID3D12GraphicsCommandList* followed);

    // Closes the list from Begin, it runs once followed is executed. Several follow-ups of one list run in order.
    // resources: the ones of the caller the follow-up uses, null and repeated ones are skipped
    bool End(std::span<const Resource> resources);

    // Drops the follow-ups that still wait for followed and returns how many there were. Called when followed is known
    // to be recorded anew: its last execution wasn't seen
    static size_t Drop(ID3D12GraphicsCommandList* followed);

    struct Recording;

  private:
    ID3D12Device* _device = nullptr; // not owned

    // Of the queues for the lists of that type
    std::optional<D3D12_COMMAND_LIST_TYPE> _queueType;
    void** _queueVtable = nullptr;
    std::vector<std::shared_ptr<Recording>> _recordings;

    // Between Begin and End
    std::shared_ptr<Recording> _open;
    ID3D12GraphicsCommandList* _followed = nullptr;

    bool InstallHooks(ID3D12GraphicsCommandList* followed, D3D12_COMMAND_LIST_TYPE type);
    std::shared_ptr<Recording> Acquire(D3D12_COMMAND_LIST_TYPE type);
};
