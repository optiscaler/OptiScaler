#include "pch.h"
#include "FGOverlapStreamlineHost_Dx12.h"
#include "FGOverlapPacer.h"

#include <Util.h>
#include <misc/DeferredRelease.h>

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Why the game never waits longer than without the hooks, nor for a value nobody signals.
//
// Fence semantics relied on (D3D12 on Windows; vkd3d-proton's libs/vkd3d/command.c follows it):
// - A queue's Wait(F, v) is satisfied for good once F's value is at least v at or after the Wait call, a lower value
//   later doesn't undo it (vkd3d: d3d12_fence_register_pending_gpu_wait, d3d12_fence_update_wait_tickets_locked).
//   SetEventOnCompletion(F, v) fires once F is at least v at or after the call, whether a queue or the CPU set it and
//   also after a rewind (vkd3d checks the events on every value change, never deduplicates them).
// - ID3D12Fence::Signal from the CPU sets the value at once, a lower one too (a rewind).
// - vkd3d blocks the submission thread of a queue that waits for a value no signal was submitted for yet, until one is
//   (CPU or GPU). Once a GPU signal is, the wait is tied to that signal's place in its queue
//   (d3d12_fence_block_until_pending_value_reaches_locked): a CPU Signal after that doesn't free it. So no GPU signal
//   of R may sit where it depends on the game's queue getting past the Wait that waits for it.
//
// R gets value v (set v, the value sl waited A for before the set and signals B with after it):
// (1) on sl's queue at the set's release point: after Wait(A, v), within the set's lists, before the Signal(B, v) sl
//     puts after them (the pattern is checked on every set, see SlSignalled);
// (2) right before any Signal(B, y >= v) on the queue that issues it;
// (3) from the CPU, by the watcher, once B reached v: SetEventOnCompletion(B, v) is registered in the Wait hook right
//     before the substituted Wait goes on, so it fires exactly when the game's Wait(B, v) would have been satisfied. It
//     signals only while R is below v.
// (1) and (2) come before a Signal(B) of at least v in their queue, so they depend on a part of what B(v) depends on,
// which the game's own Wait(B, v) waits for anyway: they can't wait for the game's queue to get past that Wait,
// and they're done no later than B(v). (3) covers B signalled from the CPU or where the hooks don't see it, at the cost
// of the watcher's wake-up. So R reaches v no later than B (plus that wake-up), whenever B does.
// One exception to (3): a wait vkd3d tied to a GPU signal of R (above) gets free only through that signal, a CPU
// Signal of R doesn't help it. (2) sits right before B(v) on its queue, it's done when B(v) is. (1) sits earlier on
// sl's queue: should sl's queue wait there for a fence other than A and sl then signal B from the CPU, (1) and the
// game would still be stuck behind that wait. So (1) is issued only for a set whose lists sl's queue executes with no
// Wait since its Wait(A, v) but on A (Execute, SlWaits); A(v) is the game's, signalled before its Wait. Other sets get
// only (2). A fence sl's queue waits for again and again and that reached every value so far (sl's own pacing fence,
// signalled from the CPU) doesn't count as such a wait, see SlWaits.
// A wait is substituted only when the game's queue signalled A(v) last (pattern, so sl's Wait(A, v) is satisfiable
// without the game) and either (1) was issued for v already, or sl hasn't signalled B(v) yet (then (2) or (3) follow).
//
// Order of values: R is a ring of ReleaseFences fences, set v uses R[v % ReleaseFences], one fence gets values a ring
// apart. A GPU signal of w goes on a fence only above every value issued on it and while no substituted wait on it for
// a lower value is unresolved; a wait for v is substituted only while nothing above v was issued on its fence. So while
// the game may wait for v on a fence, every GPU signal pending on it is of v: vkd3d can't tie the wait to set
// v + ReleaseFences's, which waits for the game. The watcher checks and signals under the lock and before it resolves
// the entry; the only rewind left is a GPU signal of the same fence completing between its check and its Signal, which
// takes a ring of sets in microseconds, and even that delays one wait until its own entry resolves, nothing deadlocks:
// every substituted wait has an entry, entries resolve in the order of B.
//
// Numbering restarts (sl recreated, B reset): a wait for a value at or below the last substituted one, or a set value
// at or below the last released one, starts a fresh ring; waits on the old ring's fences resolve through their entries.
//
// Substitution stops with FGOverlap Off, no recent set planned with a release, the pattern or B lost, too many
// unresolved entries, the frame generation released (Forget). Waits substituted already resolve through (1), (2) or (3)
// whatever happens to FG, the provider, the swapchain or the device: their entries hold B and R until then. A B that
// never reaches v would have left the game's Wait(B, v) hanging too; after WatchTimeoutMs the watcher signals R anyway
// and logs it, which frees a wait vkd3d didn't tie to a GPU signal of R (see the exception above).

using Microsoft::WRL::ComPtr;

namespace
{
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_QueueFenceOp = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);

// ID3D12CommandQueue: IUnknown 0-2, ID3D12Object 3-6, ID3D12DeviceChild 7, UpdateTileMappings 8, CopyTileMappings 9
constexpr size_t ExecuteCommandListsSlot = 10;
constexpr size_t SignalSlot = 14;
constexpr size_t WaitSlot = 15;

// Release fences, see the ring above. More than the frames a game can queue ahead
constexpr uint32_t ReleaseFences = 8;

// Capture lists: sets in flight on sl's queue, with room to spare
constexpr uint32_t CaptureSlots = 6;

// Sets remembered for their lists, older ones were broken off
constexpr size_t SetsKept = 4;

// Lists announced and not executed yet. More are stale ones of broken off sets
constexpr size_t MaxAnnounced = 16;

// Sets the A and B pattern has to repeat in before it's used, sets planned before it's reported not found, B signals
// with another value than the set's before it's dropped
constexpr uint32_t ConfirmSets = 3;
constexpr uint32_t GiveUpSets = 60;
constexpr uint32_t LostAfter = 3;

// A wait is substituted while the last set released is at most this many values behind it: the game's wait for a set
// can come before sl executed it, and the CPU can be a few frames ahead
constexpr uint64_t ReleaseWindow = 4;

// Substituted waits whose B hasn't reached their value, more stops substituting
constexpr size_t MaxWatched = 32;
constexpr ULONGLONG WatchTimeoutMs = 10000;

// State changes logged at info level, later ones at debug, should something flip back and forth
constexpr uint32_t InfoLogs = 48;
std::atomic<uint32_t> infoLogs = 0;

bool InfoAllowed() { return infoLogs.fetch_add(1) < InfoLogs; }

#define HOST_LOG(msg, ...)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        if (InfoAllowed())                                                                                             \
            LOG_INFO("FG overlap, Streamline: " msg, ##__VA_ARGS__);                                                   \
        else                                                                                                           \
            LOG_DEBUG("FG overlap, Streamline: " msg, ##__VA_ARGS__);                                                  \
    } while (false)

// Set while a hook calls an original for itself, should that come back through a vtable
thread_local bool inside = false;

// {ADEC44E2-61F0-45C3-AD9F-1B37379284FF}, Streamline's proxies hand out what they wrap for it (Util::CheckForRealObject
// does the same, but logs every time)
constexpr IID StreamlineProxyIid = { 0xADEC44E2, 0x61F0, 0x45C3, { 0xAD, 0x9F, 0x1B, 0x37, 0x37, 0x92, 0x84, 0xFF } };

// The object the queues see: behind ReShade's and Streamline's proxies. No reference added, the proxies keep it alive
template <typename T> T* Unwrap(T* object)
{
    if (object == nullptr)
        return nullptr;

    object = Util::WithoutReShade(object);

    IUnknown* real = nullptr;

    if (object->QueryInterface(StreamlineProxyIid, (void**) &real) == S_OK && real != nullptr)
    {
        real->Release();
        return (T*) real;
    }

    return object;
}

// Entries of vtables that point to one hook, never put back: hooks of others above or below can be called at any time.
// Once per vtable, like FollowUpLists_Dx12's: a hook put over this one later keeps calling it, patching the entry again
// would make the two call each other. FollowUpLists_Dx12 checks whether one of its own layers is on top and puts
// another one over this hook when not, which calls this one in turn.
struct VtableHook
{
    struct Entry
    {
        std::atomic<void**> vtable = nullptr;
        void* original = nullptr;
    };

    std::array<Entry, 8> entries {};

    // Under the host's install mutex
    bool Install(void** vtable, size_t slot, void* hook, const char* name)
    {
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
                LOG_ERROR("FG overlap, Streamline: can't hook {}, error {}", name, GetLastError());
                return false;
            }

            // Calls can come in as soon as the hook is in the vtable
            entry.original = vtable[slot];
            entry.vtable = vtable;
            InterlockedExchangePointer(&vtable[slot], hook);

            VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &oldProtect);

            LOG_INFO("FG overlap, Streamline: hooked {} of vtable {:X}", name, (size_t) vtable);
            return true;
        }

        LOG_ERROR("FG overlap, Streamline: can't hook {}, too many vtables", name);
        return false;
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

VtableHook executeHook;
VtableHook signalHook;
VtableHook waitHook;

void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* This, UINT NumCommandLists,
                                             ID3D12CommandList* const* ppCommandLists);
HRESULT STDMETHODCALLTYPE hkSignal(ID3D12CommandQueue* This, ID3D12Fence* pFence, UINT64 Value);
HRESULT STDMETHODCALLTYPE hkWait(ID3D12CommandQueue* This, ID3D12Fence* pFence, UINT64 Value);

struct CaptureSlot
{
    enum class Use
    {
        Free,    // reusable once the pool's fence reached done
        Handed,  // open, the core records into it
        Planned, // closed, runs right before evaluateList, whenever that is executed
    };

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list; // what the core gets
    ID3D12CommandList* executed = nullptr;  // what the queue gets
    Use use = Use::Free;
    uint64_t setId = 0;
    uint64_t done = 0; // the pool's fence after its last run

    // Handed: the thread the set's calls come on. Planned: evaluate 1's list as the queue gets it. A Planned slot is
    // freed only once it ran, or once evaluateList is recorded for another set (Supersede): then the recording it was
    // made for was executed with it or dropped by the list's Reset. Never because the set is old, its list would then
    // run without the capture, and the provider make the frames, the real one too, from copies nobody wrote.
    DWORD thread = 0;
    ID3D12CommandList* evaluateList = nullptr;
};

// Capture lists of one device and list type. Released through DeferredRelease, the GPU can still run them
struct CapturePool
{
    ID3D12Device* device = nullptr; // compared only, the lists keep it alive
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12Fence> fence;
    uint64_t serial = 0;
    std::array<CaptureSlot, CaptureSlots> slots;
};

struct SetRecord
{
    uint64_t id = 0;
    ID3D12CommandList* evaluateList = nullptr; // evaluate 1's, as the queue gets it
    uint32_t count = 1;
    std::optional<uint32_t> releaseAfter;
    int slot = -1; // capture slot, -1 for none
    bool captureRun = false;
    uint64_t value = 0; // A's value sl's queue waited for before the set, 0 while unknown
    bool released = false;
    std::vector<ID3D12CommandList*> lists; // [k]: the list holding evaluate k, as the queue gets it
};

struct Announced
{
    ID3D12CommandList* list = nullptr;
    uint64_t setId = 0;
};

// A substituted wait: R is signalled from the CPU once B reached value, should nothing else have done it
struct Watched
{
    ComPtr<ID3D12Fence> b;
    ComPtr<ID3D12Fence> release;
    uint64_t value = 0;
    HANDLE event = nullptr;
    ULONGLONG since = 0;
};

struct FenceOp
{
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
};

// Published for the hooks' checks without the lock: the announced lists and the lists Planned captures run before
std::atomic<size_t> announcedCount = 0;
std::array<std::atomic<ID3D12CommandList*>, MaxAnnounced + CaptureSlots> announcedLists {};
std::atomic<ID3D12CommandQueue*> slQueueFast = nullptr;
std::atomic<ID3D12Fence*> fenceAFast = nullptr;
std::atomic<ID3D12Fence*> fenceBFast = nullptr;
std::atomic<void*> reportedFenceFast = nullptr; // compared only

// Tagged images, see SourceState. The evaluates come some frames after the tags, on another thread: the last few per
// input are kept
struct TaggedImage
{
    const void* image = nullptr; // compared only, it may be gone
    uint32_t state = 0;
};

struct TaggedInput
{
    std::string_view parameter;
    sl::BufferType type;
    std::array<TaggedImage, 8> images {};
    size_t next = 0;
};

std::mutex taggedMutex;
TaggedInput taggedInputs[] = {
    { "DLSSG.Depth", sl::kBufferTypeDepth },
    { "DLSSG.MVecs", sl::kBufferTypeMotionVectors },
    { "DLSSG.HUDLess", sl::kBufferTypeHUDLessColor },
    { "DLSSG.UI", sl::kBufferTypeUIColorAndAlpha },
    { "DLSSG.UIAlpha", sl::kBufferTypeUIAlpha },
    { "DLSSG.NoWarp", sl::kBufferTypeNoWarpMask },
    { "DLSSG.BidirectionalDistortionField", sl::kBufferTypeBidirectionalDistortionField },
};

// State of the newest tag of the image as that input, nullopt when it isn't a tagged one: it's a clone of Streamline's
std::optional<D3D12_RESOURCE_STATES> TaggedState(std::string_view parameter, const void* image)
{
    std::scoped_lock lock(taggedMutex);

    const auto input = std::ranges::find(taggedInputs, parameter, &TaggedInput::parameter);

    if (input == std::end(taggedInputs))
        return std::nullopt;

    for (size_t i = 1; i <= input->images.size(); i++)
    {
        const auto& entry = input->images[(input->next + input->images.size() - i) % input->images.size()];

        if (entry.image == image)
            return (D3D12_RESOURCE_STATES) entry.state;
    }

    return std::nullopt;
}

// HostState() was called once: Forget has something to do
std::atomic_bool hostMade = false;

bool AnyAnnounced(UINT count, ID3D12CommandList* const* lists)
{
    for (UINT i = 0; i < count; i++)
    {
        for (const auto& announced : announcedLists)
        {
            if (announced.load(std::memory_order_relaxed) == lists[i] && lists[i] != nullptr)
                return true;
        }
    }

    return false;
}

class Host
{
    std::mutex _mutex;
    std::mutex _installMutex;
    std::vector<ID3D12Device*> _installedDevices; // compared only
    std::atomic<ID3D12GraphicsCommandList*> _lastInstallList = nullptr;

    // Capture lists
    std::shared_ptr<CapturePool> _pool;
    bool _poolFailed = false;
    int _captureState = -1; // last logged: 0 none free, 1 handed out, 2 pool kept for outstanding captures

    // Sets and their lists
    std::vector<SetRecord> _sets;
    std::vector<Announced> _announced;

    // What the hooks learned. Raw queue pointers are only compared; the fences are held, so that their addresses can't
    // come back as other fences
    ID3D12CommandQueue* _slQueue = nullptr;
    ID3D12CommandQueue* _gameQueue = nullptr;
    ComPtr<ID3D12Fence> _fenceA;
    ComPtr<ID3D12Fence> _fenceB;
    ID3D12Fence* _candidateA = nullptr;
    ID3D12Fence* _candidateB = nullptr;
    uint32_t _confirmations = 0;
    uint32_t _mismatches = 0;
    uint64_t _slLastAValue = 0;  // the last value sl's queue waited A for
    bool _slWaitedOther = false; // sl's queue waited for another fence since, see the exception at the top
    bool _otherWaitLogged = false;
    // That fence, for the log only (compared, never called): which wait it was and who signals it
    ID3D12Fence* _otherFence = nullptr;
    uint64_t _otherValue = 0;
    uint64_t _otherCompleted = 0;
    bool _otherSignalLogged = false;
    uint32_t _otherWaitLines = 0;
    // The fence sl's queue keeps waiting for besides A (compared only), where it stood at the last such wait, how
    // often it had moved on since the wait before and how often in a row it hadn't
    static constexpr uint32_t SteadyWaits = 3;
    static constexpr uint32_t StalledWaits = 16;
    ID3D12Fence* _steadyFence = nullptr;
    uint64_t _steadyCompleted = 0;
    uint32_t _steadyMoved = 0;
    uint32_t _steadyStalled = 0;
    bool _steadyLogged = false;
    // For the log: sets with a release planned, those released early and those the wait above held
    uint32_t _statSets = 0;
    uint32_t _statEarly = 0;
    uint32_t _statHeld = 0;
    uint32_t _otherSignalLines = 0;
    std::array<FenceOp, 4> _slSignals {}; // sl's queue's signals since its last wait, newest last
    size_t _slSignalCount = 0;
    std::vector<std::pair<ID3D12CommandQueue*, uint64_t>> _aSignals; // other queues' last Signal(A) value
    uint32_t _setsUnlearned = 0;
    bool _notFoundLogged = false;
    // DLSSGState::inputsProcessingCompletionFence as reported and behind its proxies, compared only: it may be gone
    void* _reported = nullptr;
    void* _reportedReal = nullptr;
    void* _comparedReport = nullptr;
    ID3D12Fence* _comparedB = nullptr;

    // Release fences, see the ring at the top
    std::array<ComPtr<ID3D12Fence>, ReleaseFences> _ring;
    std::array<uint64_t, ReleaseFences> _issued {}; // the highest GPU signal issued on each
    bool _ringFailed = false;
    uint64_t _lastSubstituted = 0;
    uint64_t _lastReleased = 0;
    uint64_t _lastBSignalled = 0;
    bool _plannedRelease = false; // the last set planned had a release
    int _releaseAt = -2;          // last logged: -1 after the call, 0 after the capture, k after evaluate k
    bool _substituting = false;   // last logged

    // Watcher
    std::vector<Watched> _watched;
    std::vector<HANDLE> _freeEvents;
    HANDLE _wake = nullptr;
    bool _watcherStarted = false;
    bool _cpuSignalLogged = false;
    bool _timeoutLogged = false;
    bool _watchedFullLogged = false;

  public:
    // Hooks on the vtables of the queues of the list's device, once per device (vtables are shared, per type on
    // Windows, by every queue of vkd3d-proton)
    void Install(ID3D12GraphicsCommandList* list)
    {
        // Streamline reuses its lists, a list's device doesn't change
        if (list == nullptr || _lastInstallList.exchange(list) == list)
            return;

        ComPtr<ID3D12Device> device;

        if (FAILED(Unwrap(list)->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
            return;

        std::scoped_lock lock(_installMutex);

        if (std::ranges::contains(_installedDevices, device.Get()))
            return;

        _installedDevices.push_back(device.Get());

        for (const auto type : { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE })
        {
            D3D12_COMMAND_QUEUE_DESC desc {};
            desc.Type = type;
            ComPtr<ID3D12CommandQueue> queue;

            if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) || queue == nullptr)
            {
                LOG_ERROR("FG overlap, Streamline: can't create a queue to hook");
                continue;
            }

            auto vtable = *reinterpret_cast<void***>(Unwrap(queue.Get()));

            executeHook.Install(vtable, ExecuteCommandListsSlot, (void*) &hkExecuteCommandLists,
                                "ID3D12CommandQueue::ExecuteCommandLists");
            signalHook.Install(vtable, SignalSlot, (void*) &hkSignal, "ID3D12CommandQueue::Signal");
            waitHook.Install(vtable, WaitSlot, (void*) &hkWait, "ID3D12CommandQueue::Wait");
        }
    }

    ID3D12GraphicsCommandList* BeginCapture(const FGOverlapSet& set)
    {
        if (set.evaluateList == nullptr)
            return nullptr;

        Install(set.evaluateList);

        const auto evaluateList = Unwrap((ID3D12CommandList*) set.evaluateList);

        std::scoped_lock lock(_mutex);

        Supersede(evaluateList, set.id);

        // No use before the release can be moved, and the capture has to run on a queue the hooks see
        if (_slQueue == nullptr || _fenceB == nullptr || _poolFailed)
            return nullptr;

        ComPtr<ID3D12Device> device;

        if (FAILED(set.evaluateList->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
            return nullptr;

        const auto type = set.evaluateList->GetType();

        if (_pool == nullptr || _pool->device != device.Get() || _pool->type != type)
        {
            // Lists of the pool still to run, or still being recorded on another thread: the pool stays, this set gets
            // no capture list. Forget lets go of it once the frame generation is released.
            if (_pool != nullptr && Outstanding())
            {
                if (std::exchange(_captureState, 2) != 2)
                    HOST_LOG("the evaluates' lists changed device or type while captures of the old ones are still to "
                             "run, the capture goes into the first evaluate's list");

                return nullptr;
            }

            if (!MakePool(device.Get(), type))
                return nullptr;
        }

        auto& pool = *_pool;
        const auto completed = pool.fence->GetCompletedValue();
        const auto thread = GetCurrentThreadId();
        CaptureSlot* free = nullptr;

        for (auto& slot : pool.slots)
        {
            // The calls of a set come on one thread, in order, and the core always plans a set it began: a slot still
            // handed out to an earlier set of this thread belongs to one that broke off. Another thread's is a set of
            // another feature being recorded now.
            if (slot.use == CaptureSlot::Use::Handed && slot.setId != set.id && slot.thread == thread)
            {
                slot.list->Close();
                slot.use = CaptureSlot::Use::Free;
                DropCapture(slot.setId);
            }

            if (free == nullptr && slot.use == CaptureSlot::Use::Free && completed >= slot.done)
                free = &slot;
        }

        if (free == nullptr || FAILED(free->allocator->Reset()) ||
            FAILED(free->list->Reset(free->allocator.Get(), nullptr)))
        {
            if (std::exchange(_captureState, 0) != 0)
                HOST_LOG("no capture list free, the capture goes into the first evaluate's list");

            return nullptr;
        }

        if (std::exchange(_captureState, 1) != 1)
            HOST_LOG("the capture runs in a command list of its own, right before the first evaluate's");

        free->use = CaptureSlot::Use::Handed;
        free->setId = set.id;
        free->thread = thread;
        free->evaluateList = nullptr;
        return free->list.Get();
    }

    void SetPlanned(const FGOverlapPlan& plan)
    {
        Install(plan.evaluateList);

        std::scoped_lock lock(_mutex);

        SetRecord record { .id = plan.setId,
                           .evaluateList = Unwrap((ID3D12CommandList*) plan.evaluateList),
                           .count = std::max(plan.count, 1u),
                           .releaseAfter = plan.releaseAfter };
        record.lists.resize(record.count + 1);

        if (_pool != nullptr)
        {
            for (int i = 0; i < (int) _pool->slots.size(); i++)
            {
                auto& slot = _pool->slots[i];

                if (slot.use != CaptureSlot::Use::Handed || slot.setId != plan.setId)
                    continue;

                if (plan.captureList == slot.list.Get())
                {
                    slot.use = CaptureSlot::Use::Planned;
                    slot.evaluateList = record.evaluateList;
                    record.slot = i;
                }
                else
                {
                    // The core couldn't close it, nothing of it runs
                    slot.list->Close();
                    slot.use = CaptureSlot::Use::Free;
                }
            }
        }

        _plannedRelease = plan.releaseAfter.has_value();

        if (_sets.size() >= SetsKept)
        {
            DropSet(_sets.front());
            _sets.erase(_sets.begin());
        }

        _sets.push_back(std::move(record));
        PublishAnnounced();

        if (_fenceB == nullptr || _gameQueue == nullptr)
        {
            if (++_setsUnlearned >= GiveUpSets && !std::exchange(_notFoundLogged, true))
            {
                LOG_INFO("FG overlap, Streamline: Streamline's fences weren't found in {} sets ({}), the game's next "
                         "frame waits for every generated frame as before",
                         GiveUpSets,
                         _slQueue == nullptr ? "no queue executed the evaluates' lists"
                         : _fenceB == nullptr
                             ? "sl's queue doesn't signal a fence after each set and then wait for another one"
                             : "no queue signals fence A and then waits for fence B");
            }
        }
    }

    void Evaluated(const FGOverlapEvaluate& evaluate)
    {
        if (evaluate.list == nullptr)
            return;

        const auto list = Unwrap((ID3D12CommandList*) evaluate.list);

        std::scoped_lock lock(_mutex);

        // Evaluates of no set are recorded into the list too
        Supersede(list, evaluate.setId);

        if (evaluate.setId == 0)
            return;

        auto record = FindSet(evaluate.setId);

        if (record == nullptr)
            return;

        if (evaluate.evaluated && evaluate.index < record->lists.size())
            record->lists[evaluate.index] = list;

        // Index 1's list is announced also when skipped: the capture list still runs before it. A list announced for
        // a set that broke off before it was executed is this set's now
        if (auto it = std::ranges::find(_announced, list, &Announced::list); it != _announced.end())
        {
            it->setId = evaluate.setId;
            return;
        }

        if (_announced.size() >= MaxAnnounced)
            _announced.erase(_announced.begin());

        _announced.push_back({ list, evaluate.setId });
        PublishAnnounced();
    }

    void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists,
                 PFN_ExecuteCommandLists original)
    {
        const auto originalSignal = (PFN_QueueFenceOp) signalHook.Original(queue);
        const auto signal = [&](ID3D12Fence* fence, uint64_t value)
        {
            // inside is set: through the vtable it passes this host's hook
            if (originalSignal != nullptr)
                originalSignal(queue, fence, value);
            else
                queue->Signal(fence, value);
        };

        enum class Where
        {
            None,
            AfterCapture,
            AfterList,
            AfterCall,
        };

        // Capture lists to run right before lists[at], in the order of at
        struct Capture
        {
            UINT at = 0;
            ID3D12CommandList* list = nullptr;
            uint64_t setId = 0;
        };

        std::vector<Capture> captures;
        ComPtr<ID3D12Fence> captureFence;
        uint64_t captureDone = 0;
        Where where = Where::None;
        UINT releaseList = 0;
        uint64_t releaseSet = 0;
        ComPtr<ID3D12Fence> release;
        uint64_t releaseValue = 0;
        ID3D12CommandQueue* paceQueue = nullptr;

        {
            std::scoped_lock lock(_mutex);

            // The sets this call holds lists of; foreign: lists of none
            std::vector<uint64_t> setIds;
            bool foreign = false;

            for (UINT i = 0; i < count; i++)
            {
                auto it = std::ranges::find(_announced, lists[i], &Announced::list);

                if (it == _announced.end())
                {
                    foreign |= std::ranges::none_of(_sets, [&](const SetRecord& record)
                                                    { return std::ranges::contains(record.lists, lists[i]); });
                    continue;
                }

                if (!std::ranges::contains(setIds, it->setId))
                    setIds.push_back(it->setId);

                _announced.erase(it);
            }

            if (!setIds.empty())
                LearnSlQueue(queue);

            // Every capture planned before a list of the call, also of a set forgotten meanwhile (CaptureSlot)
            if (_pool != nullptr)
            {
                for (UINT i = 0; i < count; i++)
                {
                    for (auto& slot : _pool->slots)
                    {
                        if (slot.use != CaptureSlot::Use::Planned || slot.evaluateList != lists[i] ||
                            lists[i] == nullptr)
                        {
                            continue;
                        }

                        if (captureDone == 0)
                        {
                            captureFence = _pool->fence;
                            captureDone = ++_pool->serial;
                        }

                        captures.push_back({ .at = i, .list = slot.executed, .setId = slot.setId });
                        slot.done = captureDone;
                        slot.use = CaptureSlot::Use::Free;
                        slot.evaluateList = nullptr;

                        if (auto record = FindSet(slot.setId); record != nullptr)
                        {
                            record->captureRun = true;
                            record->slot = -1;
                        }
                    }
                }
            }

            PublishAnnounced();

            for (const auto setId : setIds)
            {
                auto record = FindSet(setId);

                if (record == nullptr)
                    continue;

                const auto capture = std::ranges::find(captures, setId, &Capture::setId);

                if (record->value == 0 && queue == _slQueue && _fenceA != nullptr)
                    record->value = _slLastAValue;

                if (record->released || !record->releaseAfter.has_value() || record->value == 0 || _fenceB == nullptr ||
                    where != Where::None)
                {
                    continue;
                }

                if (++_statSets >= 2000)
                {
                    HOST_LOG("of the last {} sets with a release planned {} were released early, {} were held by a "
                             "wait of sl's queue for another fence",
                             _statSets, _statEarly, _statHeld);
                    _statSets = _statEarly = _statHeld = 0;
                }

                // The exception at the top: the release could sit behind a wait the game's queue can't get past
                if (_slWaitedOther)
                {
                    record->released = true;
                    _statHeld++;

                    if (!std::exchange(_otherWaitLogged, true))
                        HOST_LOG(
                            "sl's queue waits for another fence than A before the evaluates' lists (fence {:X} for "
                            "{}, at {} then), such sets are released right before fence B only",
                            (size_t) _otherFence, _otherValue, _otherCompleted);

                    continue;
                }

                const auto after = record->releaseAfter.value();
                std::optional<UINT> at;

                if (after == 0)
                {
                    if (capture != captures.end())
                        at = capture->at;
                }
                else if (after < record->lists.size() && record->lists[after] != nullptr)
                {
                    for (UINT i = 0; i < count; i++)
                    {
                        if (lists[i] == record->lists[after])
                            at = i;
                    }
                }

                if (!at.has_value())
                    continue;

                record->released = true;

                if (record->value <= _lastReleased)
                    ResetRing("the set values went back");

                if (!EnsureRing())
                    continue;

                const auto k = (uint32_t) (record->value % ReleaseFences);

                if (!CanIssue(k, record->value))
                    continue;

                _issued[k] = record->value;
                _lastReleased = record->value;
                _statEarly++;
                release = _ring[k];
                releaseValue = record->value;
                releaseSet = setId;

                // Lists of others in the call can read the game's images: after all of them. So can a capture that
                // runs after the release list.
                if (foreign || setIds.size() > 1)
                    where = Where::AfterCall;
                else if (after == 0)
                    where = Where::AfterCapture;
                else
                    where = std::ranges::any_of(captures, [&](const Capture& c) { return c.at > at.value(); })
                                ? Where::AfterCall
                                : Where::AfterList;

                releaseList = at.value();

                const int releaseAt = where == Where::AfterCall ? -1 : (int) after;

                if (std::exchange(_releaseAt, releaseAt) != releaseAt)
                {
                    if (releaseAt == 0)
                        HOST_LOG("the game's next frame starts after the capture list (set of {})", record->count);
                    else if (releaseAt > 0)
                        HOST_LOG("the game's next frame starts after generated frame {} of {}", after, record->count);
                    else
                        HOST_LOG("the game's next frame starts after the command lists executed with generated frame "
                                 "{} of {}, other lists came with it",
                                 after, record->count);
                }

                // The game waits for it already
                if (std::ranges::any_of(_watched, [&](const Watched& entry)
                                        { return entry.release == release && entry.value == releaseValue; }))
                {
                    paceQueue = _gameQueue;
                }
            }
        }

        // One call, each capture right before its evaluate list: after the lists before it in the call, which may move
        // the inputs into the states the capture was recorded for, and sharing the call's implicit state promotions.
        // Split once, only for the release: at it, implicitly promoted resources decay between the two calls, as they
        // do between Streamline's own calls.
        std::vector<ID3D12CommandList*> merged;
        merged.reserve(count + captures.size());
        size_t split = SIZE_MAX;
        size_t next = 0;

        for (UINT i = 0; i < count; i++)
        {
            for (; next < captures.size() && captures[next].at == i; next++)
            {
                merged.push_back(captures[next].list);

                if (where == Where::AfterCapture && captures[next].setId == releaseSet)
                    split = merged.size();
            }

            merged.push_back(lists[i]);

            if (where == Where::AfterList && i == releaseList)
                split = merged.size();
        }

        inside = true;

        if (where != Where::None && split < merged.size())
        {
            original(queue, (UINT) split, merged.data());
            signal(release.Get(), releaseValue);
            original(queue, (UINT) (merged.size() - split), merged.data() + split);
        }
        else
        {
            original(queue, (UINT) merged.size(), merged.data());

            if (where != Where::None)
                signal(release.Get(), releaseValue);
        }

        // The capture slots are free again once the whole call ran
        if (captureDone != 0)
            signal(captureFence.Get(), captureDone);

        inside = false;

        if (paceQueue != nullptr)
            FGOverlapPacer::ReleasedEarly(paceQueue);
    }

    HRESULT Signal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, PFN_QueueFenceOp original)
    {
        std::vector<std::pair<ComPtr<ID3D12Fence>, uint64_t>> mirrors;

        {
            std::scoped_lock lock(_mutex);

            if (queue == _slQueue)
            {
                if (_slSignalCount == _slSignals.size())
                {
                    std::shift_left(_slSignals.begin(), _slSignals.end(), 1);
                    _slSignalCount--;
                }

                _slSignals[_slSignalCount++] = { fence, value };
            }

            if (_otherFence != nullptr && fence == _otherFence && _otherSignalLines < 6 &&
                !std::exchange(_otherSignalLogged, true) && ++_otherSignalLines > 0)
            {
                HOST_LOG("that other fence {:X} is signalled by {} queue {:X} (value {})", (size_t) fence,
                         queue == _slQueue     ? "sl's own"
                         : queue == _gameQueue ? "the game's"
                                               : "another",
                         (size_t) queue, (uint64_t) value);
            }

            if (_fenceA != nullptr && fence == _fenceA.Get() && queue != _slQueue)
            {
                auto it = std::ranges::find(_aSignals, queue, &std::pair<ID3D12CommandQueue*, uint64_t>::first);

                if (it != _aSignals.end())
                    it->second = value;
                else if (_aSignals.size() < 8)
                    _aSignals.emplace_back(queue, value);
            }

            if (_fenceB != nullptr && fence == _fenceB.Get())
            {
                _lastBSignalled = std::max(_lastBSignalled, (uint64_t) value);

                if (queue == _slQueue)
                    SlSignalled(value);

                // (2): right before B, so no later than it and depending on nothing it doesn't
                for (auto& entry : _watched)
                {
                    if (entry.b.Get() != fence || entry.value > value)
                        continue;

                    const auto k = (uint32_t) (entry.value % ReleaseFences);

                    if (_ring[k] != entry.release || !CanIssue(k, entry.value))
                        continue;

                    _issued[k] = entry.value;
                    mirrors.emplace_back(entry.release, entry.value);
                }
            }
        }

        inside = true;

        for (const auto& [mirror, mirrorValue] : mirrors)
            original(queue, mirror.Get(), mirrorValue);

        const auto result = original(queue, fence, value);
        inside = false;

        return result;
    }

    HRESULT Wait(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, PFN_QueueFenceOp original)
    {
        ComPtr<ID3D12Fence> instead;
        bool paced = false;

        {
            std::scoped_lock lock(_mutex);

            if (queue == _slQueue)
                SlWaits(fence, value);
            else if (_fenceB != nullptr && fence == _fenceB.Get())
                instead = Substitute(queue, value, paced);
        }

        inside = true;
        const auto result = original(queue, instead != nullptr ? instead.Get() : fence, value);
        inside = false;

        if (paced)
            FGOverlapPacer::ReleasedEarly(queue);

        return result;
    }

    // Fresh from slDLSSGGetState: unwrapped now, while it surely exists
    void ReportInputsFence(void* fence)
    {
        const auto real = Unwrap((ID3D12Fence*) fence);

        std::scoped_lock lock(_mutex);
        reportedFenceFast = fence;
        _reported = fence;
        _reportedReal = real;
        CompareReported();
    }

    // See IFGOverlapHost::WhyNoRelease. Learned or not, sl's waits can still hold the release of a set (Execute).
    const char* WhyNoRelease(const FGOverlapPlan&)
    {
        std::scoped_lock lock(_mutex);

        if (_fenceB == nullptr || _gameQueue == nullptr)
            return "Streamline's fences and the game's queue aren't found (yet)";

        return nullptr;
    }

    // The frame generation was released (FGOverlapCore_Dx12::FeatureReleased, the last feature): let go of everything
    // of the game's device, so it can be destroyed. The game's queue waits on no fence released here: the substituted
    // waits keep their entries, which hold their B and R until they resolve as usual (the reasoning at the top).
    void Forget()
    {
        std::scoped_lock lock(_mutex);

        Forget(_fenceB != nullptr ? "the frame generation was released" : nullptr);

        // Captures still to run are of the released feature: its lists don't run anymore, or not with its provider
        if (_pool != nullptr)
        {
            DeferredRelease::Enqueue([old = std::move(_pool)]() {});
            _pool = nullptr;
        }

        _poolFailed = false;
        _captureState = -1;
        _sets.clear();
        _announced.clear();
        PublishAnnounced();

        _slQueue = nullptr;
        slQueueFast = nullptr;
        _slSignalCount = 0;
        _slLastAValue = 0;
        _slWaitedOther = false;
        _setsUnlearned = 0;
        _notFoundLogged = false;
    }

  private:
    SetRecord* FindSet(uint64_t setId)
    {
        auto it = std::ranges::find(_sets, setId, &SetRecord::id);
        return it != _sets.end() ? &*it : nullptr;
    }

    void PublishAnnounced()
    {
        size_t published = 0;

        for (const auto& entry : _announced)
        {
            if (published < announcedLists.size())
                announcedLists[published++] = entry.list;
        }

        // The hook has to see them also once their set is forgotten
        if (_pool != nullptr)
        {
            for (const auto& slot : _pool->slots)
            {
                if (slot.use == CaptureSlot::Use::Planned && published < announcedLists.size())
                    announcedLists[published++] = slot.evaluateList;
            }
        }

        for (size_t i = published; i < announcedLists.size(); i++)
            announcedLists[i] = nullptr;

        announcedCount = published;
    }

    // A set broken off or forgotten: no release for it. A capture it has still runs before its list (CaptureSlot).
    void DropSet(const SetRecord& record)
    {
        std::erase_if(_announced, [&](const Announced& entry) { return entry.setId == record.id; });
        PublishAnnounced();
    }

    // list (as the queue gets it) is recorded for setId: a capture planned before it for another set isn't needed
    // anymore, the recording it was made for was executed (and the capture with it) or dropped by the list's Reset
    void Supersede(ID3D12CommandList* list, uint64_t setId)
    {
        if (_pool == nullptr || list == nullptr)
            return;

        bool freed = false;

        for (auto& slot : _pool->slots)
        {
            if (slot.use != CaptureSlot::Use::Planned || slot.evaluateList != list || slot.setId == setId)
                continue;

            slot.use = CaptureSlot::Use::Free;
            slot.evaluateList = nullptr;
            DropCapture(slot.setId);
            freed = true;
        }

        if (freed)
            PublishAnnounced();
    }

    // Capture lists handed out or still to run
    bool Outstanding() const
    {
        return _pool != nullptr && std::ranges::any_of(_pool->slots, [](const CaptureSlot& slot)
                                                       { return slot.use != CaptureSlot::Use::Free; });
    }

    void DropCapture(uint64_t setId)
    {
        if (auto record = FindSet(setId); record != nullptr)
            record->slot = -1;
    }

    bool MakePool(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type)
    {
        // Only without outstanding lists (BeginCapture), no set has a slot of it
        if (_pool != nullptr)
        {
            for (auto& record : _sets)
                record.slot = -1;

            // The GPU can still run its lists
            DeferredRelease::Enqueue([old = _pool]() {});
            _pool.reset();
        }

        auto pool = std::make_shared<CapturePool>();
        pool->device = device;
        pool->type = type;

        bool created = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&pool->fence)));

        for (auto& slot : pool->slots)
        {
            // Lists are created open
            created = created && SUCCEEDED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&slot.allocator))) &&
                      SUCCEEDED(device->CreateCommandList(0, type, slot.allocator.Get(), nullptr,
                                                          IID_PPV_ARGS(&slot.list))) &&
                      SUCCEEDED(slot.list->Close());

            if (!created)
                break;

            slot.list->SetName(L"FGOverlap_CaptureList");
            slot.executed = Unwrap((ID3D12CommandList*) slot.list.Get());
        }

        if (!created)
        {
            _poolFailed = true;
            LOG_ERROR("FG overlap, Streamline: can't create the capture lists, the capture goes into the first "
                      "evaluate's list");
            return false;
        }

        _pool = std::move(pool);
        return true;
    }

    void LearnSlQueue(ID3D12CommandQueue* queue)
    {
        if (queue == _slQueue)
            return;

        const bool had = _slQueue != nullptr;
        _slQueue = queue;
        slQueueFast = queue;
        _slSignalCount = 0;
        _slLastAValue = 0;
        _slWaitedOther = false;
        Forget(had ? "the evaluates' lists moved to another queue" : nullptr);

        D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
        HOST_LOG("queue {:X} ({}) executes the evaluates' command lists", (size_t) queue,
                 desc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE  ? "compute"
                 : desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? "direct"
                                                               : "other");
    }

    // sl's queue: Signal(B, N) then Wait(A, N + 1) gives B and A
    void SlWaits(ID3D12Fence* fence, uint64_t value)
    {
        for (size_t i = _slSignalCount; i-- > 0;)
        {
            const auto& signalled = _slSignals[i];

            if (signalled.fence == nullptr || signalled.fence == fence || signalled.value + 1 != value)
                continue;

            if (_candidateA == fence && _candidateB == signalled.fence)
            {
                _confirmations++;
            }
            else
            {
                _candidateA = fence;
                _candidateB = signalled.fence;
                _confirmations = 1;
            }

            if (_confirmations >= ConfirmSets && (_fenceA.Get() != fence || _fenceB.Get() != signalled.fence))
                Learn(fence, signalled.fence);

            break;
        }

        _slSignalCount = 0;

        // A set's lists come after its Wait(A, v): any other Wait between them holds its release (1)
        if (_fenceA != nullptr && fence == _fenceA.Get())
        {
            _slLastAValue = value;
            _slWaitedOther = false;
        }
        else if (const uint64_t completed = fence->GetCompletedValue(); completed < value)
        {
            // A wait for a value the fence already has is over before it starts and holds nothing.
            // sl paces its queue with a fence of its own that it signals from the CPU (Cyberpunk 2077: a wait for the
            // next value before most sets once the GPU is the limit). A fence that keeps moving on between these
            // waits is taken for that one: the release (1) behind such a wait comes as surely as B does. sl's thread
            // can be a set or more ahead of the GPU (Borderlands 4, Cyberpunk 2077 in the game itself), so the fence
            // not being at the value of the wait before says nothing; one that stood still over StalledWaits waits
            // holds (1) like any other wait
            if (fence != _steadyFence)
            {
                _steadyFence = fence;
                _steadyMoved = 0;
                _steadyStalled = 0;
            }
            else if (completed > _steadyCompleted)
            {
                _steadyMoved++;
                _steadyStalled = 0;
            }
            else
            {
                _steadyStalled++;
            }

            _steadyCompleted = completed;

            if (_steadyMoved < SteadyWaits || _steadyStalled >= StalledWaits)
                _slWaitedOther = true;
            else if (!std::exchange(_steadyLogged, true))
                HOST_LOG("sl's queue waits for its own pacing fence {:X} before the evaluates' lists, it keeps moving "
                         "on: sets are released early behind it",
                         (size_t) fence);

            // Before A is known every wait comes here, A's own included: nothing to tell yet
            if (_fenceA != nullptr)
            {
                if (_otherFence != fence)
                    _otherSignalLogged = false;

                _otherFence = fence;
                _otherValue = value;
                _otherCompleted = completed;

                if (_otherWaitLines < 12)
                {
                    _otherWaitLines++;
                    HOST_LOG("sl's queue waits for fence {:X} at {} (now at {}) after its Wait(A, {}), B was last "
                             "signalled at {}",
                             (size_t) fence, value, completed, _slLastAValue, _lastBSignalled);
                }
            }
        }
    }

    // sl's queue signals B: after a set, with the value it waited A for before it
    void SlSignalled(uint64_t value)
    {
        if (_slLastAValue == 0 || value == _slLastAValue)
        {
            _mismatches = 0;
            return;
        }

        if (++_mismatches >= LostAfter)
        {
            HOST_LOG("sl's queue signals fence B at {} after waiting for fence A at {}, the pattern is lost", value,
                     _slLastAValue);
            Forget(nullptr);
        }
    }

    void Learn(ID3D12Fence* a, ID3D12Fence* b)
    {
        Forget(nullptr);

        _fenceA = a;
        _fenceB = b;
        fenceAFast = a;
        fenceBFast = b;
        _setsUnlearned = 0;

        HOST_LOG("sl's queue {:X} waits for fence A {:X} before each set and signals fence B {:X} after it",
                 (size_t) _slQueue, (size_t) a, (size_t) b);

        CompareReported();
    }

    // The pattern is gone, or changes: no more substitution, waits substituted already resolve through their entries
    void Forget(const char* why)
    {
        if (why != nullptr && _fenceB != nullptr)
            HOST_LOG("{}, the game's next frame waits for every generated frame again", why);

        // Not under the lock: the last reference of a fence can take the device with it, into OptiScaler's callbacks
        if (_fenceA != nullptr || _fenceB != nullptr)
            DeferredRelease::Enqueue([a = std::move(_fenceA), b = std::move(_fenceB)]() {});

        _fenceA = nullptr;
        _fenceB = nullptr;
        fenceAFast = nullptr;
        fenceBFast = nullptr;
        _candidateA = nullptr;
        _candidateB = nullptr;
        _confirmations = 0;
        _mismatches = 0;
        _gameQueue = nullptr;
        _aSignals.clear();
        ResetRing(nullptr);
    }

    void ResetRing(const char* why)
    {
        if (why != nullptr && _ring[0] != nullptr)
            LOG_DEBUG("FG overlap, Streamline: new release fences, {}", why);

        // A GPU signal of them can still be queued, and see Forget
        for (auto& fence : _ring)
        {
            if (fence != nullptr)
                DeferredRelease::Enqueue([old = std::move(fence)]() {});

            fence = nullptr;
        }

        _issued.fill(0);
        _ringFailed = false;
        _lastSubstituted = 0;
        _lastReleased = 0;
        _lastBSignalled = 0;
    }

    // On B's device, where the game's queue waits
    bool EnsureRing()
    {
        if (_ring[0] != nullptr)
            return true;

        if (_ringFailed || _fenceB == nullptr)
            return false;

        ComPtr<ID3D12Device> device;
        bool created = SUCCEEDED(_fenceB->GetDevice(IID_PPV_ARGS(&device))) && device != nullptr;

        for (auto& fence : _ring)
        {
            created = created && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

            if (created)
                fence->SetName(L"FGOverlap_Release");
        }

        if (!created)
        {
            for (auto& fence : _ring)
                fence = nullptr;

            _ringFailed = true;
            LOG_ERROR("FG overlap, Streamline: can't create the release fences");
            return false;
        }

        return true;
    }

    // A GPU signal of value on release fence k keeps its values rising and never satisfies a substituted wait for a
    // lower value with a signal that may wait for the game
    bool CanIssue(uint32_t k, uint64_t value) const
    {
        if (_ring[k] == nullptr || _issued[k] >= value)
            return false;

        return std::ranges::none_of(_watched, [&](const Watched& entry)
                                    { return entry.release == _ring[k] && entry.value < value; });
    }

    uint64_t LastASignal(ID3D12CommandQueue* queue) const
    {
        auto it = std::ranges::find(_aSignals, queue, &std::pair<ID3D12CommandQueue*, uint64_t>::first);
        return it != _aSignals.end() ? it->second : 0;
    }

    // The game's queue waits for B at value: R's fence for it instead, or null
    ComPtr<ID3D12Fence> Substitute(ID3D12CommandQueue* queue, uint64_t value, bool& paced)
    {
        // The pattern on this frame: the queue signalled A at value last, so sl's Wait(A, value) needs nothing after
        const bool pattern = value != 0 && LastASignal(queue) == value;

        if (pattern && _gameQueue != queue)
        {
            _gameQueue = queue;
            HOST_LOG("the game's queue {:X} signals fence A and then waits for fence B", (size_t) queue);
        }

        bool substitute = pattern && FGOverlap::Mode() != FGOverlapMode::Off && _plannedRelease;

        if (substitute && value <= _lastSubstituted)
        {
            ResetRing("the game waits for a value at or below the last one");
            substitute = false;
        }

        const auto k = (uint32_t) (value % ReleaseFences);
        bool released = false;

        if (substitute && !EnsureRing())
            substitute = false;

        if (substitute)
        {
            released = _issued[k] == value;

            // Something above value was issued on its fence (the ring would be a lap behind), or nothing will release
            // it before B: no gain
            if (_issued[k] > value || (!released && (_lastBSignalled >= value || _lastReleased == 0 ||
                                                     value > _lastReleased + ReleaseWindow)))
            {
                substitute = false;
            }
        }

        if (substitute && _watched.size() >= MaxWatched)
        {
            if (!std::exchange(_watchedFullLogged, true))
                LOG_WARN("FG overlap, Streamline: {} substituted waits whose fence B didn't come, no more until they "
                         "do",
                         _watched.size());

            substitute = false;
        }

        HANDLE event = nullptr;

        if (substitute)
        {
            event = TakeEvent();

            // Registered now, so it fires exactly when the game's Wait(B, value) would have been satisfied
            if (event == nullptr || FAILED(_fenceB->SetEventOnCompletion(value, event)))
            {
                if (event != nullptr)
                    _freeEvents.push_back(event);

                substitute = false;
            }
        }

        if (std::exchange(_substituting, substitute) != substitute)
        {
            if (substitute)
                HOST_LOG("the game's queue {:X} waits for the release of each set instead of fence B", (size_t) queue);
            else
                HOST_LOG("the game's queue {:X} waits for fence B again", (size_t) queue);
        }

        if (!substitute)
            return nullptr;

        _watched.push_back(
            { .b = _fenceB, .release = _ring[k], .value = value, .event = event, .since = GetTickCount64() });
        _lastSubstituted = value;
        paced = released;
        StartWatcher();

        return _ring[k];
    }

    HANDLE TakeEvent()
    {
        if (!_freeEvents.empty())
        {
            auto event = _freeEvents.back();
            _freeEvents.pop_back();
            return event;
        }

        // Manual reset: the watcher tests each entry's after the wait
        return CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    void StartWatcher()
    {
        if (_wake == nullptr)
            _wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        if (_wake == nullptr)
            return;

        SetEvent(_wake);

        if (std::exchange(_watcherStarted, true))
            return;

        // Lives as long as the process, like the instance
        std::thread([this]() { Watch(); }).detach();
    }

    // (3) of the reasoning at the top
    void Watch()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::vector<HANDLE> handles;

        while (true)
        {
            handles.clear();
            handles.push_back(_wake);

            {
                std::scoped_lock lock(_mutex);

                for (const auto& entry : _watched)
                {
                    if (handles.size() < MAXIMUM_WAIT_OBJECTS)
                        handles.push_back(entry.event);
                }
            }

            WaitForMultipleObjects((DWORD) handles.size(), handles.data(), FALSE, 1000);

            std::scoped_lock lock(_mutex);
            const auto now = GetTickCount64();

            for (auto it = _watched.begin(); it != _watched.end();)
            {
                const bool reached = WaitForSingleObject(it->event, 0) == WAIT_OBJECT_0;
                const bool timedOut = !reached && now - it->since > WatchTimeoutMs;

                if (!reached && !timedOut)
                {
                    ++it;
                    continue;
                }

                // Under the lock and before the entry goes: no GPU signal of a higher value on this fence can be
                // issued in between (CanIssue)
                if (it->release->GetCompletedValue() < it->value)
                {
                    it->release->Signal(it->value);

                    if (reached && !std::exchange(_cpuSignalLogged, true))
                        HOST_LOG("fence B reached {} without a Signal on a queue the hooks see, the watcher released "
                                 "the game's queue from the CPU",
                                 it->value);
                }

                if (timedOut)
                {
                    if (!std::exchange(_timeoutLogged, true))
                        LOG_WARN("FG overlap, Streamline: fence B didn't reach {} in {} ms, the game's queue was "
                                 "released anyway",
                                 it->value, WatchTimeoutMs);

                    // Its registration on B can still fire: the event is never reused
                }
                else
                {
                    ResetEvent(it->event);
                    _freeEvents.push_back(it->event);
                }

                it = _watched.erase(it);
            }

            if (_watched.empty())
                _watchedFullLogged = false;
        }
    }

    // Pointers only, the reported fence may be gone by now
    void CompareReported()
    {
        if (_reported == nullptr || _fenceB == nullptr || (_comparedReport == _reported && _comparedB == _fenceB.Get()))
            return;

        _comparedReport = _reported;
        _comparedB = _fenceB.Get();

        const bool same = _reported == _fenceB.Get() || _reportedReal == _fenceB.Get();

        HOST_LOG("fence B {:X} {} DLSSGState::inputsProcessingCompletionFence {:X}", (size_t) _fenceB.Get(),
                 same ? "is" : "isn't", (size_t) _reported);
    }
};

Host& HostState()
{
    // Never destroyed: the hooks and the watcher can run until the process ends
    static auto* host = new Host();
    hostMade.store(true, std::memory_order_relaxed);
    return *host;
}

void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* This, UINT NumCommandLists,
                                             ID3D12CommandList* const* ppCommandLists)
{
    const auto original = (PFN_ExecuteCommandLists) executeHook.Original(This);

    // No lock here: every submission of the game comes through
    if (inside || announcedCount.load(std::memory_order_acquire) == 0 || ppCommandLists == nullptr ||
        !AnyAnnounced(NumCommandLists, ppCommandLists))
    {
        original(This, NumCommandLists, ppCommandLists);
        return;
    }

    HostState().Execute(This, NumCommandLists, ppCommandLists, original);
}

HRESULT STDMETHODCALLTYPE hkSignal(ID3D12CommandQueue* This, ID3D12Fence* pFence, UINT64 Value)
{
    const auto original = (PFN_QueueFenceOp) signalHook.Original(This);

    // The pacer's fences (it signals them on the game's queue, holding its mutex) are neither A, B nor part of the
    // pattern on sl's queue
    if (inside || pFence == nullptr ||
        (This != slQueueFast.load(std::memory_order_relaxed) && pFence != fenceAFast.load(std::memory_order_relaxed) &&
         pFence != fenceBFast.load(std::memory_order_relaxed)) ||
        FGOverlapPacer::OwnsFence(pFence))
    {
        return original(This, pFence, Value);
    }

    return HostState().Signal(This, pFence, Value, original);
}

HRESULT STDMETHODCALLTYPE hkWait(ID3D12CommandQueue* This, ID3D12Fence* pFence, UINT64 Value)
{
    const auto original = (PFN_QueueFenceOp) waitHook.Original(This);

    if (inside || pFence == nullptr ||
        (This != slQueueFast.load(std::memory_order_relaxed) && pFence != fenceBFast.load(std::memory_order_relaxed)) ||
        FGOverlapPacer::OwnsFence(pFence))
    {
        return original(This, pFence, Value);
    }

    return HostState().Wait(This, pFence, Value, original);
}
} // namespace

FGOverlapStreamlineHost_Dx12& FGOverlapStreamlineHost_Dx12::Instance()
{
    static auto* instance = new FGOverlapStreamlineHost_Dx12();
    return *instance;
}

ID3D12GraphicsCommandList* FGOverlapStreamlineHost_Dx12::BeginCapture(const FGOverlapSet& set)
{
    return HostState().BeginCapture(set);
}

void FGOverlapStreamlineHost_Dx12::SetPlanned(const FGOverlapPlan& plan) { HostState().SetPlanned(plan); }

void FGOverlapStreamlineHost_Dx12::Evaluated(const FGOverlapEvaluate& evaluate) { HostState().Evaluated(evaluate); }

D3D12_RESOURCE_STATES FGOverlapStreamlineHost_Dx12::SourceState(std::string_view parameter, ID3D12Resource* resource,
                                                                D3D12_COMMAND_LIST_TYPE listType,
                                                                bool onCaptureList) const
{
    if (parameter == "DLSSG.Backbuffer")
        return onCaptureList ? D3D12_RESOURCE_STATE_COMMON : InputState(parameter);

    const auto tagged = TaggedState(parameter, resource);

    if (!tagged.has_value())
        return InputState(parameter);

    const auto state = tagged.value();

    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT)
        return state;

    // Streamline's lists are compute ones, their barriers can't name the graphics states
    constexpr auto computeStates =
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
        D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE;

    if ((state & ~computeStates) == 0)
        return state;

    // Read by pixel shaders: the same to the GPU as read by others
    if ((state & D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE) != 0)
        return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // A render or depth target: nothing right can be named, the state the providers themselves take it to be in
    return InputState(parameter);
}

void FGOverlapStreamlineHost_Dx12::ReportTag(const sl::ResourceTag& tag)
{
    std::scoped_lock lock(taggedMutex);

    const auto input = std::ranges::find(taggedInputs, tag.type, &TaggedInput::type);

    if (input == std::end(taggedInputs))
        return;

    TaggedImage entry {};

    // The state is UINT_MAX when the game didn't set it
    if (tag.resource != nullptr && tag.resource->state != UINT_MAX)
        entry = { tag.resource->native, tag.resource->state };

    input->images[input->next] = entry;
    input->next = (input->next + 1) % input->images.size();
}

void FGOverlapStreamlineHost_Dx12::ReportInputsFence(void* fence)
{
    // Games poll slDLSSGGetState, often every frame. With the overlap off there's no fence B to compare it with.
    if (fence == nullptr || reportedFenceFast.load(std::memory_order_relaxed) == fence ||
        FGOverlap::Mode() == FGOverlapMode::Off)
    {
        return;
    }

    HostState().ReportInputsFence(fence);
}

void FGOverlapStreamlineHost_Dx12::Forget()
{
    if (hostMade.load(std::memory_order_relaxed))
        HostState().Forget();
}

const char* FGOverlapStreamlineHost_Dx12::WhyNoRelease(const FGOverlapPlan& plan) const
{
    return HostState().WhyNoRelease(plan);
}
