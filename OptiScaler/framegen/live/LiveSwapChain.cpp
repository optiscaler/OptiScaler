#include "pch.h"
#include "LiveSwapChain.h"
#include "LiveSwitch.h"

#include <Config.h>
#include <Util.h>

#include <hooks/FG_Hooks.h>
#include <inputs/FG/XeFG_Inputs_Dx12.h>
#include <low_latency/input/input_common.h>
#include <misc/FrameLimit.h>

using Microsoft::WRL::ComPtr;

namespace
{
// A copy waits this long for its slot's previous one, the GPU hangs when it takes longer
constexpr DWORD CopyWaitMs = 2000;
constexpr DWORD IdleWaitMs = 5000;

// A switch takes up to a few seconds. The calls that can come meanwhile from the window's thread don't wait for it,
// the switch may be waiting for that thread.
constexpr auto GetterWait = std::chrono::milliseconds(250);
constexpr auto LockWait = std::chrono::seconds(10);

constexpr LONG WaitableMaximum = DXGI_MAX_SWAP_CHAIN_BUFFERS;

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// DXGI lets games view these buffers as sRGB, a resource of the plain format only with fully typed casting
// Neither can change after the creation
constexpr UINT CreationFlags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

bool NeedsSrgbCasting(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM;
}

// What the D3D11 interop put into State for its own swapchain, creating one behind it must not change it
class InteropState
{
  public:
    explicit InteropState(bool dx11)
        : _keep(dx11 && State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12)
    {
        auto& state = State::Instance();
        _swapchain = state.currentSwapchain;
        _wrapped = state.currentWrappedSwapchain;
        _real = state.currentRealSwapchain;
        _queue = state.currentCommandQueue;
    }

    ~InteropState()
    {
        if (!_keep)
            return;

        auto& state = State::Instance();
        state.currentSwapchain = _swapchain;
        state.currentWrappedSwapchain = _wrapped;
        state.currentRealSwapchain = _real;
        state.currentCommandQueue = _queue;
        state.swapchainInteropApi = SwapchainInteropApi::Dx11wDx12;
    }

  private:
    bool _keep;
    IDXGISwapChain* _swapchain;
    IDXGISwapChain* _wrapped;
    IDXGISwapChain* _real;
    ID3D12CommandQueue* _queue;
};
} // namespace

LiveSwapChain::Lock::Lock(LiveSwapChain& owner) : _owner(owner)
{
    if (_owner._innerOwner.load() == GetCurrentThreadId())
    {
        _held = true;
        return;
    }

    _locked = _held = _owner._innerMutex.try_lock_for(LockWait);

    if (_locked)
        _owner._innerOwner = GetCurrentThreadId();
    else
        LOG_ERROR("The live swapchain is still in use by thread {}", _owner._innerOwner.load());
}

LiveSwapChain::Lock::~Lock()
{
    if (!_locked)
        return;

    _owner._innerOwner = 0;
    _owner._innerMutex.unlock();
}

// Without a swapchain behind us, or while another thread switches it, the call reports a busy swapchain
template <typename F> HRESULT LiveSwapChain::WithInner(F&& call)
{
    std::shared_lock lock(_innerMutex, std::defer_lock);

    if (_innerOwner.load() != GetCurrentThreadId() && !lock.try_lock_for(GetterWait))
        return DXGI_ERROR_WAS_STILL_DRAWING;

    return _inner != nullptr ? call(_inner) : DXGI_ERROR_WAS_STILL_DRAWING;
}

LiveSwapChain::LiveSwapChain(const Setup& setup)
    : _hwnd(setup.hwnd), _dx11(setup.dx11), _factory(setup.factory), _queue(setup.queue), _desc(setup.desc),
      _fullscreen(setup.fullscreen)
{
}

LiveSwapChain::~LiveSwapChain()
{
    if (_fenceEvent != nullptr)
        CloseHandle(_fenceEvent);

    if (_waitable != nullptr)
        CloseHandle(_waitable);

    if (_waitableStop != nullptr)
        CloseHandle(_waitableStop);
}

LiveSwapChain* LiveSwapChain::Create(const Setup& setup)
{
    auto swapChain = new LiveSwapChain(setup);

    if (swapChain->CreateObjects())
    {
        Lock lock(*swapChain);

        if (swapChain->CreateInner())
            return swapChain;
    }

    delete swapChain;
    return nullptr;
}

bool LiveSwapChain::CreateObjects()
{
    if (FAILED(_queue->GetDevice(IID_PPV_ARGS(&_device))))
    {
        LOG_ERROR("Can't get the device of the swapchain's queue");
        return false;
    }

    for (auto& slot : _slots)
    {
        auto result = _device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));

        if (FAILED(result))
        {
            LOG_ERROR("CreateCommandAllocator error: {:X}", (UINT) result);
            return false;
        }
    }

    auto result = _device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _slots[0].allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&_commandList));

    if (SUCCEEDED(result))
        result = _commandList->Close();

    if (SUCCEEDED(result))
        result = _device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence));

    _fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    if (FAILED(result) || _fenceEvent == nullptr)
    {
        LOG_ERROR("Can't create the copy's objects: {:X}", (UINT) result);
        return false;
    }

    if ((_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0)
    {
        _waitable = CreateSemaphore(nullptr, 0, WaitableMaximum, nullptr);
        _waitableStop = CreateEvent(nullptr, TRUE, FALSE, nullptr);

        if (_waitable == nullptr || _waitableStop == nullptr)
        {
            LOG_ERROR("Can't create the frame latency waitable object");
            return false;
        }
    }

    return true;
}

bool LiveSwapChain::CreateBuffers(const DXGI_SWAP_CHAIN_DESC1& desc)
{
    if (NeedsSrgbCasting(desc.Format))
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options {};

        if (FAILED(_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) ||
            !options.CastingFullyTypedFormatSupported)
        {
            LOG_ERROR("The GPU can't view format {} as sRGB, no live switching", (UINT) desc.Format);
            return false;
        }
    }

    const D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

    D3D12_RESOURCE_DESC resource {};
    resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource.Width = desc.Width;
    resource.Height = desc.Height;
    resource.DepthOrArraySize = 1;
    resource.MipLevels = 1;
    resource.Format = desc.Format;
    resource.SampleDesc.Count = 1;
    resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    if ((desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) != 0)
        resource.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    std::vector<ComPtr<ID3D12Resource>> buffers(std::clamp(desc.BufferCount, 2u, (UINT) DXGI_MAX_SWAP_CHAIN_BUFFERS));

    for (size_t i = 0; i < buffers.size(); i++)
    {
        auto result = _device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &resource, D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&buffers[i]));

        if (FAILED(result))
        {
            LOG_ERROR("Can't create back buffer {}, {}x{} format {}: {:X}", i, desc.Width, desc.Height,
                      (UINT) desc.Format, (UINT) result);
            return false;
        }

        buffers[i]->SetName(std::format(L"LiveSwapChain buffer {}", i).c_str());
    }

    _buffers = std::move(buffers);
    _bufferDesc = desc;
    _index = 0;

    LOG_INFO("{} back buffers, {}x{} format {}", _buffers.size(), desc.Width, desc.Height, (UINT) desc.Format);
    return true;
}

bool LiveSwapChain::MatchBuffers()
{
    DXGI_SWAP_CHAIN_DESC1 desc {};

    if (_inner == nullptr || FAILED(_inner->GetDesc1(&desc)))
        return false;

    _desc.Width = desc.Width;
    _desc.Height = desc.Height;
    _desc.Format = desc.Format;

    // The FG library can use another count behind us
    if (_desc.BufferCount == 0)
        _desc.BufferCount = desc.BufferCount;

    if (!_buffers.empty() && _bufferDesc.Width == _desc.Width && _bufferDesc.Height == _desc.Height &&
        _bufferDesc.Format == _desc.Format && _bufferDesc.BufferCount == _desc.BufferCount)
    {
        return true;
    }

    return CreateBuffers(_desc);
}

bool LiveSwapChain::TakeInnerBuffers()
{
    if (!_innerBuffers.empty())
        return true;

    DXGI_SWAP_CHAIN_DESC1 desc {};

    if (FAILED(_inner->GetDesc1(&desc)) || desc.BufferCount == 0)
        return false;

    std::vector<ComPtr<ID3D12Resource>> buffers(desc.BufferCount);

    for (UINT i = 0; i < desc.BufferCount; i++)
    {
        if (FAILED(_inner->GetBuffer(i, IID_PPV_ARGS(&buffers[i]))))
            return false;

        const auto resource = buffers[i]->GetDesc();

        if (resource.Width != _bufferDesc.Width || resource.Height != _bufferDesc.Height ||
            resource.Format != _bufferDesc.Format)
        {
            LOG_ERROR("Buffer {} is {}x{} format {}, ours are {}x{} format {}", i, resource.Width, resource.Height,
                      (UINT) resource.Format, _bufferDesc.Width, _bufferDesc.Height, (UINT) _bufferDesc.Format);
            return false;
        }
    }

    _innerBuffers = std::move(buffers);
    return true;
}

// The game's frame into the swapchain's current buffer, on the game's queue ahead of the present
bool LiveSwapChain::CopyFrame()
{
    if (!TakeInnerBuffers())
        return false;

    const UINT source = _index;
    const UINT target = _inner->GetCurrentBackBufferIndex();

    if (source >= _buffers.size() || target >= _innerBuffers.size())
        return false;

    auto& slot = _slots[_copies % _slots.size()];

    if (_fence->GetCompletedValue() < slot.fenceValue)
    {
        if (FAILED(_fence->SetEventOnCompletion(slot.fenceValue, _fenceEvent)) ||
            WaitForSingleObject(_fenceEvent, CopyWaitMs) != WAIT_OBJECT_0)
        {
            return false;
        }
    }

    if (FAILED(slot.allocator->Reset()) || FAILED(_commandList->Reset(slot.allocator.Get(), nullptr)))
        return false;

    auto from = _buffers[source].Get();
    auto to = _innerBuffers[target].Get();

    const D3D12_RESOURCE_BARRIER before[] = {
        Transition(from, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(to, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    const D3D12_RESOURCE_BARRIER after[] = {
        Transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT),
        Transition(to, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
    };

    _commandList->ResourceBarrier((UINT) std::size(before), before);
    _commandList->CopyResource(to, from);
    _commandList->ResourceBarrier((UINT) std::size(after), after);

    if (FAILED(_commandList->Close()))
        return false;

    ID3D12CommandList* lists[] = { _commandList.Get() };
    _queue->ExecuteCommandLists(1, lists);

    slot.fenceValue = ++_fenceValue;
    _copies++;

    return SUCCEEDED(_queue->Signal(_fence.Get(), slot.fenceValue));
}

bool LiveSwapChain::WaitForCopies()
{
    if (_fence == nullptr)
        return true;

    const auto value = ++_fenceValue;

    if (FAILED(_queue->Signal(_fence.Get(), value)))
        return false;

    if (_fence->GetCompletedValue() >= value)
        return true;

    // An earlier wait that timed out can still set the event
    ResetEvent(_fenceEvent);

    return SUCCEEDED(_fence->SetEventOnCompletion(value, _fenceEvent)) &&
           WaitForSingleObject(_fenceEvent, IdleWaitMs) == WAIT_OBJECT_0;
}

bool LiveSwapChain::CreateInner()
{
    auto& state = State::Instance();
    InteropState interop(_dx11);

    auto created = FGHooks::CreateLiveInner(state.activeFgOutput, _factory.Get(), _queue.Get(), _hwnd, _desc,
                                            _fullscreen.has_value() ? &*_fullscreen : nullptr);

    if (created == nullptr)
        return false;

    auto result = created->QueryInterface(IID_PPV_ARGS(&_inner));
    created->Release();

    if (FAILED(result))
    {
        LOG_ERROR("The swapchain of FG output {} has no IDXGISwapChain4", (int) state.activeFgOutput);
        _inner = nullptr;
        return false;
    }

    // The game renders into the buffers it already has, they can't change under it
    DXGI_SWAP_CHAIN_DESC1 desc {};
    const bool fits = _buffers.empty() ? MatchBuffers()
                                       : SUCCEEDED(_inner->GetDesc1(&desc)) && desc.Width == _bufferDesc.Width &&
                                             desc.Height == _bufferDesc.Height && desc.Format == _bufferDesc.Format;

    if (!fits)
    {
        LOG_ERROR("The swapchain of FG output {} doesn't fit the game's buffers", (int) state.activeFgOutput);
        ReleaseInner();
        return false;
    }

    if (!_dx11)
        _inner->GetDesc(&state.currentSwapchainDesc);

    _copyErrorLogged = false;

    ReapplyState();
    StartWaitable();

    return true;
}

bool LiveSwapChain::ReleaseInner()
{
    if (_inner == nullptr)
        return true;

    StopWaitable();

    if (!WaitForCopies())
        LOG_WARN("The GPU still works on the last frames");

    _innerBuffers.clear();

    auto inner = _inner;
    _inner = nullptr;

    if (FGHooks::ReleaseLiveInner(inner, _hwnd))
        return true;

    // The FG library kept it, it's still the window's swapchain
    if (State::Instance().currentFGSwapchain == (IDXGISwapChain*) inner)
    {
        _inner = inner;
        StartWaitable();
    }

    return false;
}

void LiveSwapChain::ReapplyState()
{
    if (_colorSpace.has_value())
    {
        UINT support = 0;

        if (SUCCEEDED(_inner->CheckColorSpaceSupport(_colorSpace.value(), &support)) &&
            (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0)
        {
            auto result = _inner->SetColorSpace1(_colorSpace.value());
            LOG_DEBUG("Color space {} set again: {:X}", (UINT) _colorSpace.value(), (UINT) result);
        }
    }

    if (_hdrType != DXGI_HDR_METADATA_TYPE_NONE)
        _inner->SetHDRMetaData(_hdrType, (UINT) _hdrMetadata.size(), _hdrMetadata.data());

    if (_maxLatency.has_value())
        _inner->SetMaximumFrameLatency(_maxLatency.value());
}

void LiveSwapChain::StartWaitable()
{
    if (_waitable == nullptr || _waitableThread.joinable())
        return;

    // XeFG's doesn't work for Unity, see FGHooks::hkGetFrameLatencyWaitableObject
    const bool simulated =
        Config::Instance()->SimulateWaitableObject.value_or_default() ||
        (State::Instance().gameEngine == GameEngineType::Unity && State::Instance().activeFgOutput == FGOutput::XeFG);

    _innerWaitable = simulated ? nullptr : _inner->GetFrameLatencyWaitableObject();

    // Presents release ours then
    if (_innerWaitable == nullptr)
    {
        LOG_INFO("No frame latency waitable object behind the game's, it follows the presents");
        ReleaseSemaphore(_waitable, 1, nullptr);
        return;
    }

    ResetEvent(_waitableStop);

    _waitableThread = std::thread(
        [stop = _waitableStop, source = _innerWaitable, target = _waitable]()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

            const HANDLE handles[] = { stop, source };

            while (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
                ReleaseSemaphore(target, 1, nullptr);
        });
}

void LiveSwapChain::StopWaitable()
{
    if (_waitableThread.joinable())
    {
        SetEvent(_waitableStop);
        _waitableThread.join();
    }

    if (_innerWaitable != nullptr)
    {
        CloseHandle(_innerWaitable);
        _innerWaitable = nullptr;
    }

    // The game can be waiting for a frame the next swapchain doesn't know of
    if (_waitable != nullptr)
        ReleaseSemaphore(_waitable, 1, nullptr);
}

bool LiveSwapChain::ExclusiveFullscreen()
{
    BOOL fullscreen = FALSE;
    return SUCCEEDED(WithInner([&](auto inner) { return inner->GetFullscreenState(&fullscreen, nullptr); })) &&
           fullscreen;
}

bool LiveSwapChain::SameDevice(ID3D12CommandQueue* queue) const
{
    ComPtr<ID3D12Device> device;
    return queue != nullptr && SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))) && device == _device;
}

bool LiveSwapChain::Reuse(const Setup& setup)
{
    Lock lock(*this);

    if (!lock.Held())
        return false;

    if (_inner == nullptr || _queue.Get() != setup.queue ||
        (setup.desc.Flags & CreationFlags) != (_desc.Flags & CreationFlags) ||
        setup.desc.BufferUsage != _desc.BufferUsage)
    {
        return false;
    }

    if (FAILED(Resize(setup.desc.BufferCount, setup.desc.Width, setup.desc.Height, setup.desc.Format, setup.desc.Flags,
                      nullptr, nullptr)))
    {
        return false;
    }

    // A new swapchain starts with its format's color space
    if (_colorSpace.has_value())
    {
        _colorSpace.reset();
        _inner->SetColorSpace1(_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
                                   ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                   : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }

    _hdrType = DXGI_HDR_METADATA_TYPE_NONE;
    _hdrMetadata.clear();
    _fullscreen = setup.fullscreen;
    _refcount = 1;

    return true;
}

void LiveSwapChain::Destroy()
{
    Lock lock(*this);

    if (!ReleaseInner())
        LOG_ERROR("The swapchain behind {:X} couldn't be released", (size_t) this);

    _buffers.clear();
}

HRESULT LiveSwapChain::PresentFrame(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    const bool shows = (flags & DXGI_PRESENT_TEST) == 0;

    // A failed switch left nothing to present with, it's tried again
    if (_inner == nullptr)
    {
        if (shows)
            LiveSwitch::AfterPresent(this);

        return _buffers.empty() ? DXGI_ERROR_INVALID_CALL : S_OK;
    }

    UINT before = 0;

    if (shows)
    {
        if (!CopyFrame() && !std::exchange(_copyErrorLogged, true))
            LOG_ERROR("The frame couldn't be copied into the swapchain, presenting without it");

        before = _inner->GetCurrentBackBufferIndex();
    }

    HRESULT result;

    if (!Plain())
        result = FGHooks::LivePresent(_inner, syncInterval, flags, params);
    else if (params != nullptr)
        result = _inner->Present1(syncInterval, flags, params);
    else
        result = _inner->Present(syncInterval, flags);

    if (!shows)
        return result;

    // A present that didn't take the frame leaves the index alone
    if (SUCCEEDED(result) && _inner->GetCurrentBackBufferIndex() != before)
        _index = (_index + 1) % (UINT) _buffers.size();

    if (_waitable != nullptr && _innerWaitable == nullptr)
        ReleaseSemaphore(_waitable, 1, nullptr);

    // The plain swapchain only limits the game's own presents, the interop's is the current one here
    if (_dx11 && Plain() && !State::Instance().reflexLimitsFps && !InputCommon::can_limit_fps())
        FrameLimit::sleep(false);

    LiveSwitch::AfterPresent(this);

    return result;
}

HRESULT LiveSwapChain::Resize(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* nodeMask,
                              IUnknown* const* queues)
{
    Lock lock(*this);

    if (!lock.Held())
        return DXGI_ERROR_WAS_STILL_DRAWING;

    if (_inner == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    // Games can leave out one that was added to their swapchain at creation. DXGI refuses that, and later swapchains
    // are made with these flags too.
    flags = (flags & ~CreationFlags) | (_desc.Flags & CreationFlags);

    if (!WaitForCopies())
        LOG_WARN("The GPU still works on the last frames");

    _innerBuffers.clear();

    HRESULT result;

    if (!Plain())
        result = FGHooks::LiveResizeBuffers(_inner, count, width, height, format, flags, nodeMask, queues);
    else if (queues != nullptr)
        result = _inner->ResizeBuffers1(count, width, height, format, flags, nodeMask, queues);
    else
        result = _inner->ResizeBuffers(count, width, height, format, flags);

    if (FAILED(result))
    {
        LOG_ERROR("Resize to {}x{} format {}, {} buffers, flags {:X} failed: {:X}", width, height, (UINT) format, count,
                  flags, (UINT) result);
        return result;
    }

    if (count != 0)
        _desc.BufferCount = count;

    _desc.Flags = flags;

    // The game let go of its buffers. If it didn't, it only keeps the old ones alive.
    if (!MatchBuffers())
        return E_OUTOFMEMORY;

    _index = 0;
    return result;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::QueryInterface(REFIID riid, void** ppvObject)
{
    if (ppvObject == nullptr)
        return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4) || riid == __uuidof(LiveSwapChain) ||
        XeFGInputs::IsXeFGSwapChainIID(riid))
    {
        AddRef();
        *ppvObject = static_cast<IDXGISwapChain4*>(this);
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE LiveSwapChain::AddRef() { return InterlockedIncrement(&_refcount); }

ULONG STDMETHODCALLTYPE LiveSwapChain::Release()
{
    const auto count = InterlockedDecrement(&_refcount);

    if (count == 0 && !LiveSwitch::Released(this))
    {
        Destroy();
        delete this;
    }

    return count > 0 ? (ULONG) count : 0;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return WithInner([&](auto inner) { return inner->SetPrivateData(Name, DataSize, pData); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return WithInner([&](auto inner) { return inner->SetPrivateDataInterface(Name, pUnknown); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return WithInner([&](auto inner) { return inner->GetPrivateData(Name, pDataSize, pData); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetParent(REFIID riid, void** ppParent)
{
    return WithInner([&](auto inner) { return inner->GetParent(riid, ppParent); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetDevice(REFIID riid, void** ppDevice)
{
    return WithInner([&](auto inner) { return inner->GetDevice(riid, ppDevice); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::Present(UINT SyncInterval, UINT Flags)
{
    return PresentFrame(SyncInterval, Flags, nullptr);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::Present1(UINT SyncInterval, UINT PresentFlags,
                                                  const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    // The whole frame is copied, what the game says it left alone is right too
    static constexpr DXGI_PRESENT_PARAMETERS none {};
    return PresentFrame(SyncInterval, PresentFlags, pPresentParameters != nullptr ? pPresentParameters : &none);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    if (ppSurface == nullptr)
        return E_POINTER;

    *ppSurface = nullptr;

    if (Buffer >= _buffers.size())
        return DXGI_ERROR_INVALID_CALL;

    return _buffers[Buffer]->QueryInterface(riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    // No lock, it sends messages to the window
    if (_inner == nullptr)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;

    return Plain() ? _inner->SetFullscreenState(Fullscreen, pTarget)
                   : FGHooks::LiveSetFullscreenState(_inner, Fullscreen, pTarget);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    auto result = WithInner(
        [&](auto inner)
        {
            return Plain() ? inner->GetFullscreenState(pFullscreen, ppTarget)
                           : FGHooks::LiveGetFullscreenState(inner, pFullscreen, ppTarget);
        });

    // Only windowed swapchains are switched
    if (result == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        if (pFullscreen != nullptr)
            *pFullscreen = FALSE;

        if (ppTarget != nullptr)
            *ppTarget = nullptr;

        return S_OK;
    }

    return result;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    if (pDesc == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    auto result = WithInner([&](auto inner) { return inner->GetDesc(pDesc); });

    if (result == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        *pDesc = {};
        pDesc->BufferDesc.Width = _desc.Width;
        pDesc->BufferDesc.Height = _desc.Height;
        pDesc->BufferDesc.Format = _desc.Format;
        pDesc->SampleDesc = _desc.SampleDesc;
        pDesc->BufferUsage = _desc.BufferUsage;
        pDesc->OutputWindow = _hwnd;
        pDesc->Windowed = TRUE;
        pDesc->SwapEffect = _desc.SwapEffect;
        pDesc->Flags = _desc.Flags;
        result = S_OK;
    }

    if (SUCCEEDED(result))
        pDesc->BufferCount = _desc.BufferCount;

    return result;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                                       UINT SwapChainFlags)
{
    return Resize(BufferCount, Width, Height, NewFormat, SwapChainFlags, nullptr, nullptr);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                                        UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                                        IUnknown* const* ppPresentQueue)
{
    return Resize(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    // No lock, it sends messages to the window
    if (_inner == nullptr)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;

    return Plain() ? _inner->ResizeTarget(pNewTargetParameters)
                   : FGHooks::LiveResizeTarget(_inner, pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return WithInner([&](auto inner) { return inner->GetContainingOutput(ppOutput); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return WithInner([&](auto inner) { return inner->GetFrameStatistics(pStats); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetLastPresentCount(UINT* pLastPresentCount)
{
    return WithInner([&](auto inner) { return inner->GetLastPresentCount(pLastPresentCount); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    if (pDesc == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    auto result = WithInner([&](auto inner) { return inner->GetDesc1(pDesc); });

    if (result == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        *pDesc = _desc;
        result = S_OK;
    }

    if (SUCCEEDED(result))
        pDesc->BufferCount = _desc.BufferCount;

    return result;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    return WithInner(
        [&](auto inner)
        { return Plain() ? inner->GetFullscreenDesc(pDesc) : FGHooks::LiveGetFullscreenDesc(inner, pDesc); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetHwnd(HWND* pHwnd)
{
    if (pHwnd == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    *pHwnd = _hwnd;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return WithInner([&](auto inner) { return inner->GetCoreWindow(refiid, ppUnk); });
}

BOOL STDMETHODCALLTYPE LiveSwapChain::IsTemporaryMonoSupported(void) { return FALSE; }

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return WithInner([&](auto inner) { return inner->GetRestrictToOutput(ppRestrictToOutput); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return WithInner([&](auto inner) { return inner->SetBackgroundColor(pColor); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return WithInner([&](auto inner) { return inner->GetBackgroundColor(pColor); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return WithInner([&](auto inner) { return inner->SetRotation(Rotation); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return WithInner([&](auto inner) { return inner->GetRotation(pRotation); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetSourceSize(UINT Width, UINT Height)
{
    return WithInner([&](auto inner) { return inner->SetSourceSize(Width, Height); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return WithInner([&](auto inner) { return inner->GetSourceSize(pWidth, pHeight); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetMaximumFrameLatency(UINT MaxLatency)
{
    auto result = WithInner([&](auto inner) { return inner->SetMaximumFrameLatency(MaxLatency); });

    if (SUCCEEDED(result))
        _maxLatency = MaxLatency;

    return result;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    return WithInner([&](auto inner) { return inner->GetMaximumFrameLatency(pMaxLatency); });
}

HANDLE STDMETHODCALLTYPE LiveSwapChain::GetFrameLatencyWaitableObject(void)
{
    HANDLE handle = nullptr;

    // The game closes what it gets
    if (_waitable != nullptr)
    {
        DuplicateHandle(GetCurrentProcess(), _waitable, GetCurrentProcess(), &handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    }

    return handle;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return WithInner([&](auto inner) { return inner->SetMatrixTransform(pMatrix); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return WithInner([&](auto inner) { return inner->GetMatrixTransform(pMatrix); });
}

UINT STDMETHODCALLTYPE LiveSwapChain::GetCurrentBackBufferIndex(void) { return _index; }

HRESULT STDMETHODCALLTYPE LiveSwapChain::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                                UINT* pColorSpaceSupport)
{
    return WithInner([&](auto inner) { return inner->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport); });
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    auto result = WithInner([&](auto inner) { return inner->SetColorSpace1(ColorSpace); });

    if (SUCCEEDED(result) || result == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        _colorSpace = ColorSpace;
        return S_OK;
    }

    return result;
}

HRESULT STDMETHODCALLTYPE LiveSwapChain::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
    auto result = WithInner([&](auto inner) { return inner->SetHDRMetaData(Type, Size, pMetaData); });

    if (SUCCEEDED(result))
    {
        _hdrType = Type;

        if (Type != DXGI_HDR_METADATA_TYPE_NONE && pMetaData != nullptr)
            _hdrMetadata.assign((const BYTE*) pMetaData, (const BYTE*) pMetaData + Size);
        else
            _hdrMetadata.clear();
    }

    return result;
}
