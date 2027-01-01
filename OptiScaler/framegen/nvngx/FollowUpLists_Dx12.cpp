#include "pch.h"
#include "FollowUpLists_Dx12.h"

#include <Util.h>
#include <misc/DeferredRelease.h>

#include <d3dx/d3dx12.h>

#include <array>
#include <atomic>
#include <mutex>

// Frames in flight times the frames of a set, with room to spare. Only reached when the lists aren't executed
constexpr size_t MaxRecordings = 64;

// One for every hook that was put over the previous layer, usually one per provider that has been in use
constexpr size_t MaxExecuteLayers = 8;

enum ListIndex
{
    BarriersBefore,
    Passes,
    BarriersAfter,
    ListCount
};

struct FollowUpLists_Dx12::Recording
{
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    // The lists are recorded one after the other, so they can share it
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* lists[ListCount] = {};

    ID3D12Fence* fence = nullptr;
    uint64_t fenceValue = 0;

    // From Begin until it's submitted or dropped, fenceValue is valid once this is false
    std::atomic<bool> inUse = false;

    Recording() = default;
    Recording(const Recording&) = delete;
    Recording& operator=(const Recording&) = delete;

    // The GPU can still be running them
    ~Recording()
    {
        for (auto& list : lists)
            DeferredRelease::Release(list);

        DeferredRelease::Release(allocator);
        DeferredRelease::Release(fence);
    }

    bool Create(ID3D12Device* device)
    {
        if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        {
            return false;
        }

        for (auto& list : lists)
        {
            // Lists are created open and an allocator only takes one open list
            if (FAILED(device->CreateCommandList(0, type, allocator, nullptr, IID_PPV_ARGS(&list))) ||
                FAILED(list->Close()))
            {
                return false;
            }

            list->SetName(L"NvngxReprojection_FollowUp");
        }

        return true;
    }
};

namespace
{
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_ResourceBarrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);

constexpr size_t ExecuteCommandListsSlot = 10;
constexpr size_t ResourceBarrierSlot = 26;

struct FollowedResource
{
    ID3D12Resource* resource;
    D3D12_RESOURCE_STATES recorded; // the state the follow-up was recorded for
    D3D12_RESOURCE_STATES current;  // the state the followed list leaves it in
};

struct Waiting
{
    ID3D12CommandList* followed;
    const FollowUpLists_Dx12* owner;
    std::shared_ptr<FollowUpLists_Dx12::Recording> recording;
    std::vector<FollowedResource> resources;
};

std::mutex waitingMutex;
std::vector<Waiting> waiting;

// Read without the lock, the hooks run for everything the game records and executes. Lists past the end of the array
// aren't found by the barrier hook, but there are never that many followed ones at once
std::atomic<size_t> waitingCount = 0;
std::array<std::atomic<ID3D12CommandList*>, 16> followedLists {};

// waitingMutex held, after every change of waiting
void PublishWaiting()
{
    size_t count = 0;

    for (const auto& entry : waiting)
    {
        const auto end = followedLists.begin() + count;

        if (count < followedLists.size() && std::find(followedLists.begin(), end, entry.followed) == end)
            followedLists[count++] = entry.followed;
    }

    for (; count < followedLists.size(); count++)
        followedLists[count] = nullptr;

    waitingCount = waiting.size();
}

bool IsFollowed(const ID3D12CommandList* list)
{
    if (waitingCount == 0)
        return false;

    for (const auto& followed : followedLists)
    {
        if (followed == list)
            return true;
    }

    return false;
}

// Takes the entries match picks out of waiting, in order
template <typename Match> std::vector<Waiting> TakeWaiting(Match match)
{
    std::vector<Waiting> taken;
    std::scoped_lock lock(waitingMutex);

    std::erase_if(waiting,
                  [&](Waiting& entry)
                  {
                      if (!match(entry))
                          return false;

                      taken.push_back(std::move(entry));
                      return true;
                  });

    if (!taken.empty())
        PublishWaiting();

    return taken;
}

// Entries of vtables that point to a hook. They are never put back: a provider's hook below, or one of another overlay
// above, can be called at any time
struct VtableHooks
{
    struct Entry
    {
        std::atomic<void**> vtable = nullptr;
        void* original = nullptr;
    };

    std::array<Entry, 8> entries {};
    std::mutex mutex;

    // Once per vtable. A hook put over this one later keeps calling it, patching the entry again would make the two
    // call each other
    bool Install(void** vtable, size_t slot, void* hook, const char* name)
    {
        std::scoped_lock lock(mutex);

        for (auto& entry : entries)
        {
            if (entry.vtable == vtable)
                return true;

            if (entry.vtable != nullptr)
                continue;

            // A copy of a vtable that is hooked already, Original falls back to the first entry for it
            if (vtable[slot] == hook)
                return true;

            DWORD oldProtect = 0;

            if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect))
            {
                LOG_ERROR("Can't hook {}, error {}", name, GetLastError());
                return false;
            }

            // Calls can come in as soon as the hook is in the vtable
            entry.original = vtable[slot];
            entry.vtable = vtable;
            InterlockedExchangePointer(&vtable[slot], hook);

            VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &oldProtect);

            LOG_INFO("Hooked {} of vtable {:X}", name, (size_t) vtable);
            return true;
        }

        LOG_ERROR("Can't hook {}, too many vtables", name);
        return false;
    }

    bool Contains(void** vtable) const
    {
        return std::ranges::any_of(entries, [vtable](const Entry& entry) { return entry.vtable == vtable; });
    }

    void* Original(void* object) const
    {
        const auto vtable = *static_cast<void***>(object);

        for (const auto& entry : entries)
        {
            if (entry.vtable == vtable)
                return entry.original;
        }

        return entries[0].original;
    }
};

// Every layer needs its own function: the hook between two of them calls the lower one, which has to go on to what was
// there before that hook
std::array<VtableHooks, MaxExecuteLayers> executeHooks;
VtableHooks barrierHooks;

void RecordBarriers(ID3D12CommandAllocator* allocator, ID3D12GraphicsCommandList* list,
                    std::span<const FollowedResource> resources, bool before)
{
    std::vector<D3D12_RESOURCE_BARRIER> barriers;

    for (const auto& entry : resources)
    {
        // These are back in COMMON after every ExecuteCommandLists
        const bool simultaneous =
            (entry.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
        const auto outside = simultaneous ? D3D12_RESOURCE_STATE_COMMON : entry.current;

        if (outside == entry.recorded)
            continue;

        barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(entry.resource, before ? outside : entry.recorded,
                                                                before ? entry.recorded : outside));
    }

    list->Reset(allocator, nullptr);

    if (!barriers.empty())
        list->ResourceBarrier((UINT) barriers.size(), barriers.data());

    list->Close();
}

void Submit(ID3D12CommandQueue* queue, PFN_ExecuteCommandLists execute, Waiting& entry)
{
    auto& recording = *entry.recording;

    for (const auto& resource : entry.resources)
    {
        LOG_TRACE("Resource {:X} of list {:X}: left in state {:X}, used in {:X}", (size_t) resource.resource,
                  (size_t) entry.followed, (UINT) resource.current, (UINT) resource.recorded);
    }

    LOG_DEBUG("Running the follow-up of list {:X} on queue {:X}", (size_t) entry.followed, (size_t) queue);

    RecordBarriers(recording.allocator, recording.lists[BarriersBefore], entry.resources, true);
    RecordBarriers(recording.allocator, recording.lists[BarriersAfter], entry.resources, false);

    ID3D12CommandList* lists[ListCount];
    std::ranges::copy(recording.lists, lists);
    execute(queue, ListCount, lists);

    queue->Signal(recording.fence, ++recording.fenceValue);
    recording.inUse = false;
}

thread_local uint32_t executeDepth = 0;

template <size_t Layer>
void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* This, UINT NumCommandLists,
                                             ID3D12CommandList* const* ppCommandLists)
{
    const auto original = (PFN_ExecuteCommandLists) executeHooks[Layer].Original(This);

    executeDepth++;
    original(This, NumCommandLists, ppCommandLists);
    executeDepth--;

    // Below another layer the hooks in between haven't run their lists yet
    if (executeDepth != 0 || waitingCount == 0 || ppCommandLists == nullptr)
        return;

    const std::span executed(ppCommandLists, NumCommandLists);
    auto due = TakeWaiting([&](const Waiting& entry) { return std::ranges::contains(executed, entry.followed); });

    for (auto& entry : due)
        Submit(This, original, entry);
}

void STDMETHODCALLTYPE hkResourceBarrier(ID3D12GraphicsCommandList* This, UINT NumBarriers,
                                         const D3D12_RESOURCE_BARRIER* pBarriers)
{
    ((PFN_ResourceBarrier) barrierHooks.Original(This))(This, NumBarriers, pBarriers);

    if (pBarriers == nullptr || !IsFollowed(This))
        return;

    std::scoped_lock lock(waitingMutex);

    for (const auto& barrier : std::span(pBarriers, NumBarriers))
    {
        if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            (barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) != 0)
        {
            continue;
        }

        const auto& transition = barrier.Transition;

        // The first subresource stands for the resource, that's the one the evaluates are about
        if (transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && transition.Subresource != 0)
            continue;

        for (auto& entry : waiting)
        {
            if (entry.followed != This)
                continue;

            for (auto& resource : entry.resources)
            {
                if (resource.resource == transition.pResource)
                    resource.current = transition.StateAfter;
            }
        }
    }
}

template <size_t... Layers> constexpr auto MakeExecuteLayers(std::index_sequence<Layers...>)
{
    return std::array<void*, sizeof...(Layers)> { (void*) &hkExecuteCommandLists<Layers>... };
}

// Puts a layer on top unless one is there
bool InstallExecuteHook(void** vtable)
{
    static const auto layers = MakeExecuteLayers(std::make_index_sequence<MaxExecuteLayers>());

    if (std::ranges::contains(layers, vtable[ExecuteCommandListsSlot]))
        return true;

    for (size_t i = 0; i < layers.size(); i++)
    {
        if (!executeHooks[i].Contains(vtable))
            return executeHooks[i].Install(vtable, ExecuteCommandListsSlot, layers[i], "ExecuteCommandLists");
    }

    LOG_ERROR("Can't hook ExecuteCommandLists, something keeps hooking it again");
    return false;
}
} // namespace

FollowUpLists_Dx12::~FollowUpLists_Dx12()
{
    TakeWaiting([&](const Waiting& entry) { return entry.owner == this; });
}

bool FollowUpLists_Dx12::InstallHooks(ID3D12GraphicsCommandList* followed, D3D12_COMMAND_LIST_TYPE type)
{
    // The order among the barrier hooks doesn't matter
    if (!barrierHooks.Install(*reinterpret_cast<void***>(followed), ResourceBarrierSlot, (void*) &hkResourceBarrier,
                              "ResourceBarrier"))
    {
        return false;
    }

    // The queues of a device share their vtable per type, there is no need for the one that will execute the list
    if (_queueType != type)
    {
        D3D12_COMMAND_QUEUE_DESC desc {};
        desc.Type = type;
        ID3D12CommandQueue* queue = nullptr;

        if (auto result = _device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)); FAILED(result))
        {
            LOG_ERROR("Can't create a queue to hook: {:X}", (UINT) result);
            return false;
        }

        // Streamline executes its lists on the queue behind its proxy
        ID3D12CommandQueue* realQueue = nullptr;

        if (!Util::CheckForRealObject(__FUNCTION__, queue, (IUnknown**) &realQueue))
            realQueue = queue;

        _queueVtable = *reinterpret_cast<void***>(realQueue);
        _queueType = type;
        queue->Release();
    }

    return InstallExecuteHook(_queueVtable);
}

std::shared_ptr<FollowUpLists_Dx12::Recording> FollowUpLists_Dx12::Acquire(D3D12_COMMAND_LIST_TYPE type)
{
    for (auto& recording : _recordings)
    {
        if (recording->type == type && !recording->inUse &&
            recording->fence->GetCompletedValue() >= recording->fenceValue)
        {
            return recording;
        }
    }

    if (_recordings.size() >= MaxRecordings)
    {
        LOG_ERROR("All {} follow-up lists are in use", MaxRecordings);
        return nullptr;
    }

    auto recording = std::make_shared<Recording>();
    recording->type = type;

    if (!recording->Create(_device))
    {
        LOG_ERROR("Can't create a follow-up list");
        return nullptr;
    }

    _recordings.push_back(recording);
    return recording;
}

ID3D12GraphicsCommandList* FollowUpLists_Dx12::Begin(ID3D12GraphicsCommandList* followed)
{
    const auto type = followed->GetType();
    auto recording = Acquire(type);

    if (recording == nullptr)
        return nullptr;

    if (!InstallHooks(followed, type))
        return nullptr;

    auto list = recording->lists[Passes];

    if (FAILED(recording->allocator->Reset()) || FAILED(list->Reset(recording->allocator, nullptr)))
    {
        LOG_ERROR("Can't reset a follow-up list");
        return nullptr;
    }

    recording->inUse = true;
    _open = std::move(recording);
    _followed = followed;

    return list;
}

bool FollowUpLists_Dx12::End(std::span<const Resource> resources)
{
    if (_open == nullptr)
        return false;

    Waiting entry { .followed = _followed, .owner = this, .recording = std::move(_open) };
    _open = nullptr;
    _followed = nullptr;

    if (auto result = entry.recording->lists[Passes]->Close(); FAILED(result))
    {
        LOG_ERROR("Can't close a follow-up list: {:X}", (UINT) result);
        entry.recording->inUse = false;
        return false;
    }

    for (const auto& [resource, state] : resources)
    {
        if (resource != nullptr && !std::ranges::contains(entry.resources, resource, &FollowedResource::resource))
            entry.resources.push_back({ resource, state, state });
    }

    std::scoped_lock lock(waitingMutex);
    waiting.push_back(std::move(entry));
    PublishWaiting();

    return true;
}

size_t FollowUpLists_Dx12::Drop(ID3D12GraphicsCommandList* followed)
{
    if (waitingCount == 0)
        return 0;

    const auto dropped = TakeWaiting([&](const Waiting& entry) { return entry.followed == followed; });

    for (const auto& entry : dropped)
        entry.recording->inUse = false;

    return dropped.size();
}
