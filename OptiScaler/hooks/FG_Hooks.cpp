#include "pch.h"
#include "FG_Hooks.h"
#include <Config.h>

#include <framegen/ffx/FSRFG_Dx12.h>
#include <framegen/xefg/XeFG_Dx12.h>
#include <framegen/dlssg/DLSSG_Dx12.h>
#include <framegen/reprojection/Reprojection_Dx12.h>
#include <framegen/flipmeter/FlipMeterFG_Dx12.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <framegen/live/LiveSwitch.h>

#include <hooks/DxgiFactory_Hooks.h>
#include <hooks/DxgiFactory_WrappedCalls.h>

#include <inputs/FG/FSR3_Dx12_FG.h>
#include <inputs/FG/FfxApi_Dx12_FG.h>

#include <hudfix/Hudfix_Dx12.h>
#include <resource_tracking/ResTrack_Dx12.h>

#include <misc/FrameLimit.h>

#include <misc/IdentifyGpu.h>
#include <hooks/Reflex_Hooks.h>
#include <low_latency/input/input_common.h>
#include <low_latency/low_latency_tech/ll_latencyflex2.h>
#include <framegen/overlap/FGOverlapPacer.h>
#include <menu/menu_overlay_dx.h>
#include <imgui/ImGuiNotify.hpp>
#include <wrapped/wrapped_swapchain.h>
#include <upscalers/UpscalerInstances.h>

#include <d3d12.h>
#include <detours/detours.h>
#include <wrl/client.h>

#include <map>

#define XEFG_RESOURCE_REF_LIMIT 1

static ID3D12Fence* resizeFence = nullptr;
static UINT64 resizeFenceValue = 0;
static HANDLE resizeFenceEvent = nullptr;

// Fence state is shared by every caller
static std::mutex resizeFenceMutex;
static IUnknown* oldSwapChain = nullptr;
static ID3D12CommandQueue* currentCommandQueue = nullptr;

// Queue the FG library's real swapchain presents on, RTSS's D3D11On12 device must use it.
// Each queue has its own fence, a late signal of one can't satisfy or undo the other's wait
static ID3D12CommandQueue* fgPresentQueue = nullptr;
static ID3D12Fence* presentFence = nullptr;
static UINT64 presentFenceValue = 0;
static HANDLE presentFenceEvent = nullptr;

static bool _forcedHdrForXeFG = false;
static HANDLE _semaphore = nullptr;

#if (XEFG_RESOURCE_REF_LIMIT == 0)
inline static std::vector<void*> oldBackBuffers;
#endif

// A failed device query counts as another device
static bool IsSameDevice(ID3D12CommandQueue* queue, ID3D12CommandQueue* otherQueue)
{
    if (queue == nullptr || otherQueue == nullptr)
        return true;

    ID3D12Device* device = nullptr;
    ID3D12Device* otherDevice = nullptr;

    const bool result = queue->GetDevice(IID_PPV_ARGS(&device)) == S_OK &&
                        otherQueue->GetDevice(IID_PPV_ARGS(&otherDevice)) == S_OK && device == otherDevice;

    SAFE_RELEASE(device);
    SAFE_RELEASE(otherDevice);

    return result;
}

static void CreateQueueFence(ID3D12CommandQueue* queue, ID3D12Fence** fence, HANDLE* fenceEvent)
{
    SAFE_RELEASE(*fence);
    SAFE_CLOSE_HANDLE(*fenceEvent);

    ID3D12Device* device = nullptr;
    if (queue == nullptr || queue->GetDevice(IID_PPV_ARGS(&device)) != S_OK)
        return;

    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence));
    device->Release();

    *fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
}

// Our wrapper of the FG library's new real swapchain knows the queue it was created with,
// the previous wrapper means the FG library didn't create it through our hooks
static ID3D12CommandQueue* FindFGPresentQueue(HWND hwnd, IDXGISwapChain* previousWrapper)
{
    auto swapchain = State::Instance().currentWrappedSwapchain;
    WrappedIDXGISwapChain4* wrapped = nullptr;

    if (swapchain == nullptr || swapchain == previousWrapper ||
        swapchain->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
    {
        return nullptr;
    }

    ID3D12CommandQueue* queue = nullptr;
    if (wrapped->Handle() == hwnd && wrapped->PresentQueue() != nullptr)
        wrapped->PresentQueue()->QueryInterface(IID_PPV_ARGS(&queue));

    wrapped->Release();

    return queue;
}

// Takes both references, the FG queue, its present queue and their fences change together
static void SetFGQueues(ID3D12CommandQueue* cq, ID3D12CommandQueue* presentQueue)
{
    if (presentQueue != nullptr &&
        (presentQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !IsSameDevice(presentQueue, cq)))
    {
        LOG_WARN("Can't use {:X} as FG present queue", (size_t) presentQueue);
        SAFE_RELEASE(presentQueue);
    }

    // Without our wrapper (unhooked factory) there's no present queue and reuse keeps the incoming one
    LOG_INFO("FG output: {}, FG queue: {:X}, present queue: {:X}, state queue: {:X}",
             (int) State::Instance().activeFgOutput, (size_t) cq, (size_t) presentQueue,
             (size_t) State::Instance().currentCommandQueue);

    // Its work doesn't belong to a game frame
    if (presentQueue != cq)
        LatencyFlex2::notify_out_of_band(presentQueue);

    std::scoped_lock lock(resizeFenceMutex);

    SAFE_RELEASE(currentCommandQueue);
    currentCommandQueue = cq;
    CreateQueueFence(cq, &resizeFence, &resizeFenceEvent);

    SAFE_RELEASE(fgPresentQueue);
    fgPresentQueue = presentQueue;
    CreateQueueFence(presentQueue != cq ? presentQueue : nullptr, &presentFence, &presentFenceEvent);
}

static bool WaitForQueueIdle(ID3D12CommandQueue* queue, ID3D12Fence* fence, HANDLE fenceEvent, UINT64& fenceValue)
{
    if (queue == nullptr || fence == nullptr || fenceEvent == nullptr)
        return true;

    const UINT64 waitValue = ++fenceValue;
    auto result = queue->Signal(fence, waitValue);
    if (FAILED(result))
    {
        LOG_ERROR("FG/present queue idle Signal failed: {:X}", (UINT) result);
        return false;
    }

    const auto deadline = GetTickCount64() + 5000;

    // A timed out earlier wait can still set the event
    while (fence->GetCompletedValue() < waitValue)
    {
        result = fence->SetEventOnCompletion(waitValue, fenceEvent);
        if (FAILED(result))
        {
            LOG_ERROR("FG/present queue idle SetEventOnCompletion failed. fence {}, completed {}, result {:X}",
                      waitValue, fence->GetCompletedValue(), (UINT) result);
            return false;
        }

        const auto now = GetTickCount64();
        const auto waitResult =
            now < deadline ? WaitForSingleObject(fenceEvent, static_cast<DWORD>(deadline - now)) : WAIT_TIMEOUT;

        if (waitResult != WAIT_OBJECT_0)
        {
            LOG_ERROR("FG/present queue idle wait failed. fence {}, completed {}, waitResult {:X}", waitValue,
                      fence->GetCompletedValue(), waitResult);
            return false;
        }
    }

    return true;
}

// The game queue and the FG library's present queue both use the swapchain's buffers
static bool WaitForFGQueuesIdle()
{
    std::scoped_lock lock(resizeFenceMutex);

    if (!WaitForQueueIdle(currentCommandQueue, resizeFence, resizeFenceEvent, resizeFenceValue))
        return false;

    return WaitForQueueIdle(fgPresentQueue, presentFence, presentFenceEvent, presentFenceValue);
}

// Nested FG swapchain resizes would deadlock on the FG mutex
static thread_local int resizeDepth = 0;

struct ResizeScope
{
    std::optional<OwnedLockGuard> lock;

    ResizeScope(IFGFeature_Dx12* fg, uint32_t owner)
    {
        // Owner 7 is a mode switch waiting for the window to handle this resize
        if (resizeDepth++ == 0 && fg != nullptr && Config::Instance()->FGUseMutexForSwapchain.value_or_default() &&
            !fg->Mutex.isLockedByThisThread() && !(fg->Mutex.getOwner() == 7 && InSendMessage()))
        {
            lock.emplace(fg->Mutex, owner);
        }
    }

    ~ResizeScope()
    {
        lock.reset();
        resizeDepth--;
    }
};

static bool CheckForFGStatus()
{
    // Need to check overlay menu parameter, goes to places it shouldn't go
    // if (!Config::Instance()->OverlayMenu.value_or_default())
    //    return false;

    if (State::Instance().activeFgInput == FGInput::NoFG || State::Instance().activeFgInput == FGInput::NvngxFG)
        return false;

    // Disable FG if amd dll is not found
    if (State::Instance().activeFgOutput == FGOutput::FSRFG)
    {
        FfxApiProxy::InitFfxDx12();
        if (!FfxApiProxy::IsFsrFgReady())
        {
            ImGui::InsertNotification(
                { ImGuiToastType::Error, 20000, "Can't init FSR FG\nAre you missing the required DLLs?" });

            LOG_DEBUG("Can't init FfxApiProxy, disabling FGOutput");
            Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
            State::Instance().activeFgOutput = Config::Instance()->FGOutput.value_or_default();
        }
    }
    else if (State::Instance().activeFgOutput == FGOutput::XeFG && !XeFGProxy::InitXeFG())
    {
        ImGui::InsertNotification(
            { ImGuiToastType::Error, 20000, "Can't init XeFG\nAre you missing the required DLLs?" });

        LOG_DEBUG("Can't init XeFGProxy, disabling FGOutput");
        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        State::Instance().activeFgOutput = Config::Instance()->FGOutput.value_or_default();
    }
    else if (State::Instance().activeFgOutput == FGOutput::DLSSG && !StreamlineProxy::LoadStreamline())
    {
        ImGui::InsertNotification(
            { ImGuiToastType::Error, 20000, "Can't init DLSSG Output\nAre you missing the streamline folder?" });

        LOG_DEBUG("Can't init StreamlineProxy, disabling FGOutput");
        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        State::Instance().activeFgOutput = Config::Instance()->FGOutput.value_or_default();

        Config::Instance()->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::None);
        State::Instance().activeFgNvngx = Config::Instance()->FGNvngxReplacement.value_or_default();
    }

    // The flip meter output only presents, its frames come from a Nvngx replacement
    else if (State::Instance().activeFgOutput == FGOutput::FlipMeter &&
             (!Nvngx_FG::isDx12Available() || Nvngx_FG::ActiveType() == FGNvngxReplacement::None))
    {
        ImGui::InsertNotification(
            { ImGuiToastType::Error, 20000, "Can't init Flip Meter Output\nNo usable FG Nvngx Replacement selected" });

        LOG_DEBUG("No Nvngx replacement for the flip meter output, disabling FGOutput");
        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        State::Instance().activeFgOutput = Config::Instance()->FGOutput.value_or_default();
    }

    if (State::Instance().activeFgOutput == FGOutput::NoFG)
    {
        LOG_WARN("FGOutput doesn't have any FG active");
        return false;
    }

    return true;
}

bool FGHooks::IsOtherWindowThanFG(HWND hwnd)
{
    return State::Instance().currentFGSwapchain != nullptr && _hwnd != nullptr && hwnd != _hwnd;
}

static bool IsOtherWindowWhileFGSwapchainExists(HWND fgHwnd, HWND hwnd)
{
    if (!FGHooks::IsOtherWindowThanFG(hwnd))
        return false;

    LOG_WARN("FG swapchain already exists for window {:X}, not using FG for window {:X}", (size_t) fgHwnd,
             (size_t) hwnd);

    return true;
}

void FGHooks::ReleaseUnusableFGSwapchain(HWND hwnd, IUnknown* pDevice)
{
    auto swapchain = State::Instance().currentFGSwapchain;
    if (swapchain == nullptr || _releasedFGSwapchain != swapchain || pDevice == nullptr)
        return;

    ID3D12CommandQueue* cq = nullptr;
    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) != S_OK)
        return;

    cq->Release();

    IUnknown* queue = nullptr;
    if (!Util::CheckForRealObject(__FUNCTION__, cq, &queue))
        queue = cq;

    if (hwnd == _hwnd && queue == currentCommandQueue)
        return;

    LOG_INFO("Releasing kept FG swapchain, window: {:X} -> {:X}, queue: {:X} -> {:X}", (size_t) _hwnd, (size_t) hwnd,
             (size_t) currentCommandQueue, (size_t) queue);

    // Other hooks can still hold its references
    DiscardKeptFGSwapchain(swapchain);
}

void FGHooks::ReleaseKeptFGSwapchain()
{
    LiveSwitch::ReleaseKept();

    if (auto swapchain = State::Instance().currentFGSwapchain;
        swapchain != nullptr && _releasedFGSwapchain == swapchain)
    {
        LOG_INFO("Releasing kept FG swapchain {:X}, the game switches to Vulkan", (size_t) swapchain);
        DiscardKeptFGSwapchain(swapchain);
    }
}

void FGHooks::DiscardKeptFGSwapchain(IUnknown* swapchain)
{
    // Repeating a failed teardown isn't safe, XeFG cleans up even when its context stays
    if (swapchain == _failedDiscardFGSwapchain)
    {
        LOG_WARN("Discarding kept FG swapchain {:X} failed before, not retrying", (size_t) swapchain);
        return;
    }

    auto fg = State::Instance().currentFG;

    if (fg == nullptr || !fg->SwapchainFreedOnLastRelease())
    {
        ReleaseFGSwapchain(swapchain, FGSwapchainRelease::Unusable);

        if (State::Instance().currentFGSwapchain == swapchain)
            _failedDiscardFGSwapchain = swapchain;

        return;
    }

    // Streamline frees it when the reference we kept is released
    FreeOnLastRelease(swapchain, _heldFGSwapchain == swapchain ? 1 : 0);
}

ULONG FGHooks::FreeOnLastRelease(IUnknown* swapchain, ULONG ownRefs)
{
    auto fg = State::Instance().currentFG;

    LOG_INFO("Passing the last release of FG swapchain {:X} to the FG library, own refs: {}", (size_t) swapchain,
             ownRefs);

    // Streamline runs its swapchain destroy callbacks within the release, DLSSG must be off before
    fg->Deactivate();

    ReleaseFGSwapchain(swapchain, FGSwapchainRelease::LastRelease);

    {
        // EvaluateState could activate it while ReleaseFGSwapchain waited, under its mutex it sees no swapchain.
        // Not held for the release, our wrapper's release takes it in ReleaseSwapchain
        std::optional<OwnedLockGuard> lock;
        if (!fg->Mutex.isLockedByThisThread())
            lock.emplace(fg->Mutex, 8);

        fg->ForgetSwapchain(swapchain);
        fg->Deactivate();
    }

    auto wrapper = State::Instance().currentWrappedSwapchain;

    ULONG refCount = 0;
    for (ULONG i = 0; i < ownRefs; i++)
        refCount = o_FGRelease(swapchain);

    if (ownRefs > 0 && refCount != 0)
        LOG_WARN("FG swapchain {:X} is still referenced after our last release: {}", (size_t) swapchain, refCount);

    // Only says whether our wrapper is still tracked, not whether DXGI destroyed the real swapchain
    if (wrapper != nullptr && State::Instance().currentWrappedSwapchain == wrapper)
        LOG_WARN("Real swapchain wrapper {:X} is still tracked after the FG library's release", (size_t) wrapper);
    else
        LOG_INFO("Real swapchain wrapper {:X} is no longer tracked", (size_t) wrapper);

    return refCount;
}

void FGHooks::LogFGSwapchainState(const char* stage, ID3D12CommandQueue* cq)
{
    auto& state = State::Instance();

    LOG_INFO("{}, window: {:X}, FG swapchain: {:X}, held: {:X}, released: {:X}, old: {:X}, wrapper: {:X}", stage,
             (size_t) _hwnd, (size_t) state.currentFGSwapchain, (size_t) _heldFGSwapchain,
             (size_t) _releasedFGSwapchain, (size_t) oldSwapChain, (size_t) state.currentWrappedSwapchain);

    LOG_INFO("{}, queue: {:X}, FG queue: {:X}, present queue: {:X}, state queue: {:X}", stage, (size_t) cq,
             (size_t) currentCommandQueue, (size_t) fgPresentQueue, (size_t) state.currentCommandQueue);
}

// Settles the kept FG swapchain before creating one for its window, false rejects the creation
bool FGHooks::PrepareFGSwapchainCreation(HWND hwnd, ID3D12CommandQueue* cq)
{
    auto& state = State::Instance();

    LogFGSwapchainState("Creating FG swapchain", cq);

    if (state.currentFGSwapchain == nullptr || hwnd != _hwnd)
        return true;

    const bool preserve = Config::Instance()->FGPreserveSwapChain.value_or_default();
    const bool sameDevice = IsSameDevice(cq, currentCommandQueue);

    // Without preserving, the kept swapchain would still own the window.
    // A swapchain can't be reused for another device
    if (_releasedFGSwapchain == state.currentFGSwapchain && (!preserve || !sameDevice))
    {
        DiscardKeptFGSwapchain(state.currentFGSwapchain);

        if (state.currentFGSwapchain != nullptr)
        {
            LOG_ERROR("Kept FG swapchain {:X} couldn't be discarded", (size_t) state.currentFGSwapchain);
            return false;
        }
    }

    if (state.currentFGSwapchain == nullptr || !preserve)
        return true;

    if (!sameDevice)
    {
        LOG_ERROR("FG swapchain {:X} belongs to another device, can't reuse it", (size_t) state.currentFGSwapchain);
        return false;
    }

    // Reusing resizes the swapchain, overlays recreating their objects then need its present queue
    if (fgPresentQueue != nullptr)
        state.currentCommandQueue = fgPresentQueue;

    return true;
}

// XeFG doesn't support exclusive fullscreen, it's emulated with a borderless window
bool FGHooks::UseBorderless()
{
    return State::Instance().activeFgOutput == FGOutput::XeFG &&
           Config::Instance()->FGXeFGForceBorderless.value_or_default();
}

// Sends window messages, call it without holding the FG mutex
void FGHooks::ApplyBorderless(IDXGIOutput* target)
{
    if (_hwnd == nullptr)
        return;

    // Minimized window has no usable rect, done again on a later present
    if (IsIconic(_hwnd))
    {
        _borderlessPending = true;
        return;
    }

    Util::MonitorInfo info;

    if (target != nullptr)
        info = Util::GetMonitorInfoForOutput(target);
    else
        info = Util::GetMonitorInfoForWindow(_hwnd);

    const LONG_PTR style = WS_POPUP | WS_VISIBLE;
    const LONG_PTR exStyle = WS_EX_APPWINDOW;

    RECT rect {};
    GetWindowRect(_hwnd, &rect);

    // Changing it again sends WM_SIZE and games resize again
    if (GetWindowLongPtr(_hwnd, GWL_STYLE) == style && GetWindowLongPtr(_hwnd, GWL_EXSTYLE) == exStyle &&
        rect.left == info.x && rect.top == info.y && rect.right - rect.left == info.width &&
        rect.bottom - rect.top == info.height)
    {
        return;
    }

    if (!_windowSaved)
    {
        _savedStyle = GetWindowLongPtr(_hwnd, GWL_STYLE);
        _savedExStyle = GetWindowLongPtr(_hwnd, GWL_EXSTYLE);
        _savedRect = rect;
        _windowSaved = true;
    }

    LOG_DEBUG("Overriding window size: {}x{}, and pos: {}x{} at monitor: {}", info.width, info.height, info.x, info.y,
              wstring_to_string(info.name));

    SetWindowLongPtr(_hwnd, GWL_STYLE, style);
    SetWindowLongPtr(_hwnd, GWL_EXSTYLE, exStyle);
    SetWindowPos(_hwnd, HWND_TOP, info.x, info.y, info.width, info.height, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
}

void FGHooks::RestoreWindow(UINT width, UINT height)
{
    if (_hwnd == nullptr)
        return;

    if (IsIconic(_hwnd))
    {
        _borderlessPending = true;
        return;
    }

    if (_windowSaved)
    {
        SetWindowLongPtr(_hwnd, GWL_STYLE, _savedStyle);
        SetWindowLongPtr(_hwnd, GWL_EXSTYLE, _savedExStyle);
        SetWindowPos(_hwnd, nullptr, _savedRect.left, _savedRect.top, _savedRect.right - _savedRect.left,
                     _savedRect.bottom - _savedRect.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
        _windowSaved = false;
        return;
    }

    // Client area has the swapchain's size
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    RECT rect { 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
    AdjustWindowRectEx(&rect, style, FALSE, WS_EX_OVERLAPPEDWINDOW);

    SetWindowLongPtr(_hwnd, GWL_STYLE, style);
    SetWindowLongPtr(_hwnd, GWL_EXSTYLE, WS_EX_OVERLAPPEDWINDOW);
    SetWindowPos(_hwnd, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
                 SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
}

// Not live: without a D3D12 queue, or when the live swapchain can't be made (E_NOTIMPL)
static HRESULT CreateLiveSwapChain(IDXGIFactory* pFactory, IUnknown* pDevice, HWND hwnd,
                                   const DXGI_SWAP_CHAIN_DESC1& desc,
                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                   IDXGISwapChain1** ppSwapChain)
{
    ID3D12CommandQueue* cq = nullptr;

    if (!LiveSwitch::Enabled() || pDevice->QueryInterface(IID_PPV_ARGS(&cq)) != S_OK)
        return E_NOTIMPL;

    auto result = LiveSwitch::CreateSwapChain(pFactory, cq, hwnd, desc, pFullscreenDesc, ppSwapChain);
    cq->Release();

    return result;
}

HRESULT FGHooks::CreateSwapChain(IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                 IDXGISwapChain** ppSwapChain)
{
    if (LiveSwitch::Enabled())
    {
        // What DXGI makes of the older description
        DXGI_SWAP_CHAIN_DESC1 desc {};
        desc.Width = pDesc->BufferDesc.Width;
        desc.Height = pDesc->BufferDesc.Height;
        desc.Format = pDesc->BufferDesc.Format;
        desc.SampleDesc = pDesc->SampleDesc;
        desc.BufferUsage = pDesc->BufferUsage;
        desc.BufferCount = pDesc->BufferCount;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = pDesc->SwapEffect;
        desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        desc.Flags = pDesc->Flags;

        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc {};
        fullscreenDesc.RefreshRate = pDesc->BufferDesc.RefreshRate;
        fullscreenDesc.Scaling = pDesc->BufferDesc.Scaling;
        fullscreenDesc.ScanlineOrdering = pDesc->BufferDesc.ScanlineOrdering;
        fullscreenDesc.Windowed = pDesc->Windowed;

        IDXGISwapChain1* swapChain = nullptr;
        auto result = CreateLiveSwapChain(pFactory, pDevice, pDesc->OutputWindow, desc, &fullscreenDesc, &swapChain);

        if (result != E_NOTIMPL)
        {
            *ppSwapChain = swapChain;
            return result;
        }
    }

    if (!CheckForFGStatus())
    {
        LOG_WARN("Can't init FG Feature or invalid FGOutput setting!");
        return E_NOINTERFACE;
    }

    if (IsOtherWindowWhileFGSwapchainExists(_hwnd, pDesc->OutputWindow))
        return E_NOINTERFACE;

    // Check if it's Dx12
    ID3D12CommandQueue* cq = nullptr;
    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) != S_OK)
    {
        LOG_ERROR("FG Feature requires D3D12 Command Queue!");
        return E_INVALIDARG;
    }

    if (State::Instance().currentFG == nullptr)
    {
        // FG Init
        if (State::Instance().activeFgOutput == FGOutput::FSRFG)
        {
            State::Instance().currentFG = new FSRFG_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::XeFG)
        {
            State::Instance().currentFG = new XeFG_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::DLSSG)
        {
            State::Instance().currentFG = new DLSSG_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::Reprojection)
        {
            State::Instance().currentFG = new Reprojection_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::FlipMeter)
        {
            State::Instance().currentFG = new FlipMeterFG_Dx12();
        }
    }

    // Create FG swapchain
    auto incomingQueue = State::Instance().currentCommandQueue;
    auto previousWrapper = State::Instance().currentWrappedSwapchain;
    auto fg = State::Instance().currentFG;
    bool scResult = false;

    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};

        if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
            State::Instance().skipHeapCapture = true;

        if (State::Instance().activeFgOutput == FGOutput::XeFG && !pDesc->Windowed)
            LOG_WARN("Using exclusive fullscreen with XeFG!!!");

        // These effects are not supported in DX12
        if (pDesc->SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL)
        {
            LOG_WARN("DXGI_SWAP_EFFECT_SEQUENTIAL is not supported in DX12, changing to FLIP_SEQUENTIAL");
            pDesc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        }
        else if (pDesc->SwapEffect == DXGI_SWAP_EFFECT_DISCARD)
        {
            LOG_WARN("DXGI_SWAP_EFFECT_DISCARD is not supported in DX12, changing to FLIP_DISCARD");
            pDesc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        }

        const bool canCreate = PrepareFGSwapchainCreation(pDesc->OutputWindow, cq);
        scResult = canCreate && fg->CreateSwapchain(pFactory, cq, pDesc, ppSwapChain, true);

        // Reusing failed, the kept swapchain still owns the window. A rejected creation already tried discarding it
        if (!scResult && canCreate && _releasedFGSwapchain != nullptr &&
            _releasedFGSwapchain == State::Instance().currentFGSwapchain)
        {
            DiscardKeptFGSwapchain(State::Instance().currentFGSwapchain);

            if (State::Instance().currentFGSwapchain == nullptr)
            {
                // The retry creates a new swapchain, not the reused one's present queue
                State::Instance().currentCommandQueue = incomingQueue;
                scResult = fg->CreateSwapchain(pFactory, cq, pDesc, ppSwapChain, true);
            }
        }

        // Looks like game is creating new swapchain,
        // without releasing old one, be sure gpu is in idle state
        if (scResult && !Config::Instance()->FGPreserveSwapChain.value_or_default() &&
            State::Instance().currentFGSwapchain != nullptr)
        {
            LOG_WARN("Looks like game is creating new swapchain, without releasing old one!");

            if (currentCommandQueue != nullptr && resizeFence != nullptr && resizeFenceEvent != nullptr)
            {
                LOG_DEBUG("Waiting for GPU to finish");

                const auto waitResult = WaitForFGQueuesIdle();

                LOG_DEBUG("WaitForSingleObject result: {}", waitResult);
            }

            // Its releases are swallowed from now on, the FG library's swapchain isn't freed
            LOG_WARN("Old FG swapchain {:X} stays alive, FG output: {}", (size_t) State::Instance().currentFGSwapchain,
                     (int) State::Instance().activeFgOutput);

            oldSwapChain = State::Instance().currentFGSwapchain;
        }

        if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
            State::Instance().skipHeapCapture = false;
    }

    if (scResult)
    {
        // A reused swapchain still presents on the queues it was created with
        if (*ppSwapChain == State::Instance().currentFGSwapchain)
        {
            cq->Release();
        }
        else
        {
            SetFGQueues(cq, FindFGPresentQueue(pDesc->OutputWindow, previousWrapper));
        }

        SetFGSwapchain(*ppSwapChain, pDesc->OutputWindow);

        return S_OK;
    }

    LogFGSwapchainState("FG swapchain creation failed", cq);

    // Reuse may have set the FG present queue
    State::Instance().currentCommandQueue = incomingQueue;
    cq->Release();
    return E_INVALIDARG;
}

HRESULT FGHooks::CreateSwapChainForHwnd(IDXGIFactory* pFactory, IUnknown* pDevice, HWND hWnd,
                                        DXGI_SWAP_CHAIN_DESC1* pDesc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                        IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain)
{
    if (auto result = CreateLiveSwapChain(pFactory, pDevice, hWnd, *pDesc, pFullscreenDesc, ppSwapChain);
        result != E_NOTIMPL)
    {
        return result;
    }

    if (!CheckForFGStatus())
    {
        LOG_WARN("Can't init FG Feature or invalid FGOutput setting!");
        return E_NOINTERFACE;
    }

    if (IsOtherWindowWhileFGSwapchainExists(_hwnd, hWnd))
        return E_NOINTERFACE;

    // Check if it's Dx12
    ID3D12CommandQueue* cq = nullptr;
    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) != S_OK)
    {
        LOG_ERROR("FG Feature requires D3D12 Command Queue!");
        return E_INVALIDARG;
    }

    if (State::Instance().currentFG == nullptr)
    {
        // FG Init
        if (State::Instance().activeFgOutput == FGOutput::FSRFG)
        {
            State::Instance().currentFG = new FSRFG_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::XeFG)
        {
            State::Instance().currentFG = new XeFG_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::DLSSG)
        {
            State::Instance().currentFG = new DLSSG_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::Reprojection)
        {
            State::Instance().currentFG = new Reprojection_Dx12();
        }
        else if (State::Instance().activeFgOutput == FGOutput::FlipMeter)
        {
            State::Instance().currentFG = new FlipMeterFG_Dx12();
        }
    }

    // Create FG swapchain
    auto incomingQueue = State::Instance().currentCommandQueue;
    auto previousWrapper = State::Instance().currentWrappedSwapchain;
    auto fg = State::Instance().currentFG;
    bool scResult = false;

    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};

        if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
            State::Instance().skipHeapCapture = true;

        if (State::Instance().activeFgOutput == FGOutput::XeFG && pFullscreenDesc != nullptr &&
            !pFullscreenDesc->Windowed)
            LOG_WARN("Using exclusive fullscreen with XeFG!!!");

        // These effects are not supported in DX12
        if (pDesc->SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL)
        {
            LOG_WARN("DXGI_SWAP_EFFECT_SEQUENTIAL is not supported in DX12, changing to FLIP_SEQUENTIAL");
            pDesc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        }
        else if (pDesc->SwapEffect == DXGI_SWAP_EFFECT_DISCARD)
        {
            LOG_WARN("DXGI_SWAP_EFFECT_DISCARD is not supported in DX12, changing to FLIP_DISCARD");
            pDesc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        }

        const bool canCreate = PrepareFGSwapchainCreation(hWnd, cq);
        scResult = canCreate && fg->CreateSwapchain1(pFactory, cq, hWnd, pDesc, pFullscreenDesc, ppSwapChain, true);

        // Reusing failed, the kept swapchain still owns the window. A rejected creation already tried discarding it
        if (!scResult && canCreate && _releasedFGSwapchain != nullptr &&
            _releasedFGSwapchain == State::Instance().currentFGSwapchain)
        {
            DiscardKeptFGSwapchain(State::Instance().currentFGSwapchain);

            if (State::Instance().currentFGSwapchain == nullptr)
            {
                // The retry creates a new swapchain, not the reused one's present queue
                State::Instance().currentCommandQueue = incomingQueue;
                scResult = fg->CreateSwapchain1(pFactory, cq, hWnd, pDesc, pFullscreenDesc, ppSwapChain, true);
            }
        }

        // Looks like game is creating new swapchain,
        // without releasing old one, be sure gpu is in idle state
        if (scResult && !Config::Instance()->FGPreserveSwapChain.value_or_default() &&
            State::Instance().currentFGSwapchain != nullptr)
        {
            LOG_WARN("Looks like game is creating new swapchain, without releasing old one!");

            if (currentCommandQueue != nullptr && resizeFence != nullptr && resizeFenceEvent != nullptr)
            {
                LOG_DEBUG("Waiting for GPU to finish");

                const auto waitResult = WaitForFGQueuesIdle();

                LOG_DEBUG("WaitForSingleObject result: {}", waitResult);
            }

            // Its releases are swallowed from now on, the FG library's swapchain isn't freed
            LOG_WARN("Old FG swapchain {:X} stays alive, FG output: {}", (size_t) State::Instance().currentFGSwapchain,
                     (int) State::Instance().activeFgOutput);

            oldSwapChain = State::Instance().currentFGSwapchain;
        }

        if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
            State::Instance().skipHeapCapture = false;
    }

    if (scResult)
    {
        // A reused swapchain still presents on the queues it was created with
        if ((IDXGISwapChain*) *ppSwapChain == State::Instance().currentFGSwapchain)
        {
            cq->Release();
        }
        else
        {
            SetFGQueues(cq, FindFGPresentQueue(hWnd, previousWrapper));
        }

        SetFGSwapchain((IDXGISwapChain*) *ppSwapChain, hWnd);

        return S_OK;
    }

    LogFGSwapchainState("FG swapchain creation failed", cq);

    // Reuse may have set the FG present queue
    State::Instance().currentCommandQueue = incomingQueue;
    cq->Release();
    return E_INVALIDARG;
}

void FGHooks::SetFGSwapchain(IDXGISwapChain* pSwapChain, HWND hWnd)
{
    if (pSwapChain == nullptr)
        return;

    // References the FG library keeps, the game's last release leaves only these
    if (pSwapChain != State::Instance().currentFGSwapchain)
    {
        pSwapChain->AddRef();
        _fgSwapchainBaseRefs = pSwapChain->Release() - 1;

        // A kept reference belongs to the swapchain it replaces
        _heldFGSwapchain = nullptr;
    }

    // A failed discard isn't retried until the swapchain is reused, replaced or destroyed
    _failedDiscardFGSwapchain = nullptr;

    if (_hwnd != hWnd)
        _windowSaved = false;

    _hwnd = hWnd;
    _releasedFGSwapchain = nullptr;
    State::Instance().SCExclusiveFullscreen = UseBorderless() && State::Instance().SCExclusiveFullscreenRequested;
    _borderlessPending = UseBorderless();

    if (_dx12InteropPresentSC == pSwapChain)
    {
        _dx12InteropPresentSC = nullptr;
        _dx12InteropPresentHwnd = nullptr;
    }

    State::Instance().currentFGSwapchain = pSwapChain;
    State::Instance().currentSwapchain = pSwapChain;

    if (oldSwapChain == pSwapChain)
        oldSwapChain = nullptr;

    if (LiveSwitch::Enabled())
        BindFGSwapchain(pSwapChain);
    else
        HookFGSwapchain(pSwapChain);
}

void FGHooks::SetDx12InteropPresentSC(IDXGISwapChain* pSwapChain, HWND hWnd)
{
    if (pSwapChain == nullptr)
        return;

    _dx12InteropPresentSC = pSwapChain;
    _dx12InteropPresentHwnd = hWnd;

    LOG_INFO("Set DX12 presenting swapchain: {:X}, hWnd: {:X}", (size_t) pSwapChain, (size_t) hWnd);
}

void FGHooks::ClearDx12InteropPresentSC(IUnknown* pSwapChain)
{
    if (pSwapChain == nullptr || pSwapChain != _dx12InteropPresentSC)
        return;

    LOG_INFO("Clearing DX12 presenting swapchain: {:X}", (size_t) pSwapChain);

    _dx12InteropPresentSC = nullptr;
    _dx12InteropPresentHwnd = nullptr;
}

bool FGHooks::IsDx12InteropPresentSC(IUnknown* pSwapChain)
{
    return pSwapChain != nullptr && pSwapChain == _dx12InteropPresentSC;
}

void FGHooks::BindFGSwapchain(IDXGISwapChain* pSwapChain)
{
    void** vtable = *reinterpret_cast<void***>(pSwapChain);
    _boundLive = true;

    o_FGRelease = (PFN_Release) vtable[2];
    o_FGSCPresent = (PFN_Present) vtable[8];
    o_FGSCSetFullscreenState = (PFN_SetFullscreenState) vtable[10];
    o_FGSCGetFullscreenState = (PFN_GetFullscreenState) vtable[11];
    o_FGSCResizeBuffers = (PFN_ResizeBuffers) vtable[13];
    o_FGSCResizeTarget = (PFN_ResizeTarget) vtable[14];
    o_FGSCGetFullscreenDesc = (PFN_GetFullscreenDesc) vtable[19];
    o_FGSCPresent1 = (PFN_Present1) vtable[22];
    o_FGSCGetFrameLatencyWaitableObject = (PFN_GetFrameLatencyWaitableObject) vtable[33];
    o_FGSCResizeBuffers1 = (PFN_ResizeBuffers1) vtable[39];
}

bool FGHooks::OutputReady(FGOutput output)
{
    switch (output)
    {
    case FGOutput::NoFG:
    case FGOutput::Reprojection:
        return true;

    case FGOutput::FSRFG:
        FfxApiProxy::InitFfxDx12();
        return FfxApiProxy::IsFsrFgReady();

    case FGOutput::XeFG:
        return XeFGProxy::InitXeFG();

    case FGOutput::DLSSG:
    {
        // Without a replacement DLSSG needs the NGX runtime, it's off without DLSS (no nvngx_dlss.dll, no RTX GPU)
        const auto provider =
            Nvngx_FG::Started() ? Nvngx_FG::ActiveType() : Config::Instance()->FGNvngxReplacement.value_or_default();

        if (provider == FGNvngxReplacement::None && !Config::Instance()->DLSSEnabled.value_or_default())
        {
            LOG_ERROR("DLSSG needs DLSS, which is off");
            return false;
        }

        return StreamlineProxy::LoadStreamline();
    }

    default:
        return false;
    }
}

// One per output for the whole session: the game's other threads can still use the one that was switched away from,
// and it's ready for the way back
static IFGFeature_Dx12* LiveFeature(FGOutput output)
{
    static std::map<FGOutput, IFGFeature_Dx12*> features;
    static std::string fsrProvider;

    auto& feature = features[output];

    // Its provider is a part of it from the start, the old one stays for the same reason
    if (output == FGOutput::FSRFG && feature != nullptr &&
        _stricmp(fsrProvider.c_str(), State::Instance().activeFsrFgProvider.c_str()) != 0)
    {
        feature = nullptr;
    }

    if (feature != nullptr)
        return feature;

    switch (output)
    {
    case FGOutput::FSRFG:
        fsrProvider = State::Instance().activeFsrFgProvider;
        feature = new FSRFG_Dx12();
        break;

    case FGOutput::XeFG:
        feature = new XeFG_Dx12();
        break;

    case FGOutput::DLSSG:
        feature = new DLSSG_Dx12();
        break;

    case FGOutput::Reprojection:
        feature = new Reprojection_Dx12();
        break;

    default:
        break;
    }

    return feature;
}

IDXGISwapChain1* FGHooks::CreateLiveInner(FGOutput output, IDXGIFactory* factory, ID3D12CommandQueue* queue, HWND hwnd,
                                          DXGI_SWAP_CHAIN_DESC1 desc,
                                          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc)
{
    auto& state = State::Instance();

    // The swapchains made below are the ones behind the game's
    ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
    DxgiFactoryHooks::ScopedSkipFGSCCreation skipHooked {};
    DxgiFactoryWrappedCalls::ScopedSkipFGSCCreation skipWrapped {};

    // Not supported in DX12
    if (desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL)
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    else if (desc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD)
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFullscreen {};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen = nullptr;

    if (fullscreenDesc != nullptr)
    {
        localFullscreen = *fullscreenDesc;
        fullscreen = &localFullscreen;
    }

    auto previousWrapper = state.currentWrappedSwapchain;
    IDXGISwapChain1* swapchain = nullptr;

    state.currentFGSwapchain = nullptr;

    if (output == FGOutput::NoFG)
    {
        state.currentFG = nullptr;

        IDXGIFactory2* factory2 = nullptr;
        if (factory->QueryInterface(IID_PPV_ARGS(&factory2)) != S_OK)
            return nullptr;

        auto result = factory2->CreateSwapChainForHwnd(queue, hwnd, &desc, fullscreen, nullptr, &swapchain);
        factory2->Release();

        if (FAILED(result) || swapchain == nullptr)
        {
            LOG_ERROR("CreateSwapChainForHwnd error: {:X}", (UINT) result);
            return nullptr;
        }

        // The hooked factory gives a wrapped one, the menu is drawn in its present
        WrappedIDXGISwapChain4* wrapped = nullptr;
        if (swapchain->QueryInterface(IID_PPV_ARGS(&wrapped)) == S_OK)
        {
            wrapped->Release();
        }
        else
        {
            swapchain = new WrappedIDXGISwapChain4(swapchain, queue, hwnd, desc.Flags, false);
            state.currentWrappedSwapchain = swapchain;
        }

        state.currentSwapchain = swapchain;
        return swapchain;
    }

    auto fg = LiveFeature(output);
    state.currentFG = fg;

    if (fg == nullptr)
        return nullptr;

    bool created = false;
    {
        const bool previousHeapCapture = State::skipHeapCapture;

        if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
            State::skipHeapCapture = true;

        created = fg->CreateSwapchain1(factory, queue, hwnd, &desc, fullscreen, &swapchain, true);
        State::skipHeapCapture = previousHeapCapture;
    }

    if (!created || swapchain == nullptr)
    {
        LOG_ERROR("{} couldn't create its swapchain", fg->Name());
        LogFGSwapchainState("Live FG swapchain creation failed", queue);
        return nullptr;
    }

    // Both references are kept
    queue->AddRef();
    SetFGQueues(queue, FindFGPresentQueue(hwnd, previousWrapper));
    SetFGSwapchain(swapchain, hwnd);

    return swapchain;
}

bool FGHooks::ReleaseLiveInner(IDXGISwapChain4* swapchain, HWND hwnd)
{
    auto& state = State::Instance();
    auto fg = state.currentFG;

    // Something else can still hold our wrapper of the real swapchain. Its last release would come while the next
    // output starts, and until then the window isn't free for it.
    auto freeWindow = [&]()
    {
        if (WrappedIDXGISwapChain4::RetireAll(hwnd) > 0 && state.currentSwapchain == (IDXGISwapChain*) swapchain)
            state.currentSwapchain = nullptr;
    };

    if (fg == nullptr || state.currentFGSwapchain != (IDXGISwapChain*) swapchain)
    {
        swapchain->Release();

        if (state.currentSwapchain == (IDXGISwapChain*) swapchain)
            state.currentSwapchain = nullptr;

        freeWindow();
        return true;
    }

    fg->Disable();

    // Streamline frees it with our reference
    if (fg->SwapchainFreedOnLastRelease())
    {
        if (const auto refs = FreeOnLastRelease(swapchain, 1); refs != 0)
            LOG_WARN("{}'s swapchain still has {} references", fg->Name(), refs);

        freeWindow();
        return true;
    }

    fg->WaitForPresents();

    // XeFG doesn't destroy its context while anyone else holds the swapchain, its own references stay
    swapchain->AddRef();
    const bool libraryHolds = swapchain->Release() > 1;

    if (libraryHolds)
    {
        const auto refs = swapchain->Release();
        LOG_DEBUG("{}'s swapchain has {} references besides ours", fg->Name(), refs);
    }

    const bool hasContext = fg->SwapchainContext() != nullptr;
    ReleaseFGSwapchain(swapchain, FGSwapchainRelease::Unusable);

    if (hasContext && fg->SwapchainContext() != nullptr)
    {
        // Still the window's swapchain, the caller has its reference again
        if (libraryHolds)
            swapchain->AddRef();

        state.currentFGSwapchain = (IDXGISwapChain*) swapchain;
        return false;
    }

    // Without references of its own the library took ours with the context, the swapchain can't be touched anymore
    // then. It's up to us where there's no context, and for Flip Meter's.
    if (!libraryHolds && (!hasContext || dynamic_cast<FlipMeterFG_Dx12*>(fg) != nullptr))
        swapchain->Release();

    // The feature stays for the session, its swapchain doesn't
    fg->ForgetSwapchain(swapchain);

    freeWindow();
    return true;
}

HRESULT FGHooks::LivePresent(IDXGISwapChain4* swapchain, UINT SyncInterval, UINT Flags,
                             const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    return FGPresent(swapchain, SyncInterval, Flags, pPresentParameters);
}

HRESULT FGHooks::LiveResizeBuffers(IDXGISwapChain4* swapchain, UINT BufferCount, UINT Width, UINT Height,
                                   DXGI_FORMAT Format, UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                   IUnknown* const* ppPresentQueue)
{
    _skipResize = false;
    _skipResize1 = false;

    HRESULT result;

    if (ppPresentQueue != nullptr)
    {
        result = hkResizeBuffers1(swapchain, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                  ppPresentQueue);
    }
    else
    {
        result = hkResizeBuffers(swapchain, BufferCount, Width, Height, Format, SwapChainFlags);
    }

    // Nothing was detoured that would have taken them
    _skipResize = false;
    _skipResize1 = false;

    return result;
}

HRESULT FGHooks::LiveResizeTarget(IDXGISwapChain4* swapchain, const DXGI_MODE_DESC* pNewTargetParameters)
{
    return hkResizeTarget(swapchain, pNewTargetParameters);
}

HRESULT FGHooks::LiveSetFullscreenState(IDXGISwapChain4* swapchain, BOOL Fullscreen, IDXGIOutput* pTarget)
{
    return hkSetFullscreenState(swapchain, Fullscreen, pTarget);
}

HRESULT FGHooks::LiveGetFullscreenState(IDXGISwapChain4* swapchain, BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    return hkGetFullscreenState(swapchain, pFullscreen, ppTarget);
}

HRESULT FGHooks::LiveGetFullscreenDesc(IDXGISwapChain4* swapchain, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    return hkGetFullscreenDesc(swapchain, pDesc);
}

void FGHooks::HookFGSwapchain(IDXGISwapChain* pSwapChain)
{
    // Live switching gave up, what it bound isn't detoured
    if (std::exchange(_boundLive, false))
        o_FGSCPresent = nullptr;

    if (o_FGSCPresent != nullptr || pSwapChain == nullptr)
        return;

    void** pFactoryVTable = *reinterpret_cast<void***>(pSwapChain);

    o_FGRelease = (PFN_Release) pFactoryVTable[2];
    o_FGSCPresent = (PFN_Present) pFactoryVTable[8];
    o_FGSCSetFullscreenState = (PFN_SetFullscreenState) pFactoryVTable[10];
    o_FGSCGetFullscreenState = (PFN_GetFullscreenState) pFactoryVTable[11];
    o_FGSCResizeBuffers = (PFN_ResizeBuffers) pFactoryVTable[13];
    o_FGSCResizeTarget = (PFN_ResizeTarget) pFactoryVTable[14];
    o_FGSCGetFullscreenDesc = (PFN_GetFullscreenDesc) pFactoryVTable[19];
    o_FGSCPresent1 = (PFN_Present1) pFactoryVTable[22];
    o_FGSCGetFrameLatencyWaitableObject = (PFN_GetFrameLatencyWaitableObject) pFactoryVTable[33];
    o_FGSCResizeBuffers1 = (PFN_ResizeBuffers1) pFactoryVTable[39];

    if (o_FGSCPresent != nullptr)
    {
        LOG_INFO("Hooking FG SwapChain present");
        LOG_TRACE("FGRelease: {:X}", (size_t) o_FGRelease);
        LOG_TRACE("FGSCPresent: {:X}", (size_t) o_FGSCPresent);
        LOG_TRACE("FGSCSetFullscreenState: {:X}", (size_t) o_FGSCSetFullscreenState);
        LOG_TRACE("FGSCGetFullscreenState: {:X}", (size_t) o_FGSCGetFullscreenState);
        LOG_TRACE("FGSCResizeBuffers: {:X}", (size_t) o_FGSCResizeBuffers);
        LOG_TRACE("FGSCResizeTarget: {:X}", (size_t) o_FGSCResizeTarget);
        LOG_TRACE("FGSCGetFullscreenDesc: {:X}", (size_t) o_FGSCGetFullscreenDesc);
        LOG_TRACE("FGSCPresent1: {:X}", (size_t) o_FGSCPresent1);
        LOG_TRACE("FGSCResizeBuffers1: {:X}", (size_t) o_FGSCResizeBuffers1);
        LOG_TRACE("FGSCGetFrameLatencyWaitableObject: {:X}", (size_t) o_FGSCGetFrameLatencyWaitableObject);

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        DetourAttach(&(PVOID&) o_FGRelease, hkFGRelease);
        DetourAttach(&(PVOID&) o_FGSCPresent, hkFGPresent);
        DetourAttach(&(PVOID&) o_FGSCResizeTarget, hkResizeTarget);
        DetourAttach(&(PVOID&) o_FGSCResizeBuffers, hkResizeBuffers);
        DetourAttach(&(PVOID&) o_FGSCSetFullscreenState, hkSetFullscreenState);

        if (o_FGSCPresent1 != nullptr)
            DetourAttach(&(PVOID&) o_FGSCPresent1, hkFGPresent1);

        if (o_FGSCResizeBuffers1 != nullptr)
            DetourAttach(&(PVOID&) o_FGSCResizeBuffers1, hkResizeBuffers1);

        if (State::Instance().activeFgOutput == FGOutput::XeFG)
        {
            if (o_FGSCGetFullscreenState != nullptr)
                DetourAttach(&(PVOID&) o_FGSCGetFullscreenState, hkGetFullscreenState);

            if (o_FGSCGetFullscreenDesc != nullptr)
                DetourAttach(&(PVOID&) o_FGSCGetFullscreenDesc, hkGetFullscreenDesc);

            if ((Config::Instance()->SimulateWaitableObject.value_or_default() ||
                 (State::Instance().gameEngine == GameEngineType::Unity &&
                  State::Instance().activeFgOutput == FGOutput::XeFG)) &&
                o_FGSCGetFrameLatencyWaitableObject != nullptr)
            {
                DetourAttach(&(PVOID&) o_FGSCGetFrameLatencyWaitableObject, hkGetFrameLatencyWaitableObject);
            }
        }

        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to attach detour: {:X}", detourResult);
            o_FGRelease = nullptr;
            o_FGSCPresent = nullptr;
            o_FGSCSetFullscreenState = nullptr;
            o_FGSCGetFullscreenState = nullptr;
            o_FGSCResizeBuffers = nullptr;
            o_FGSCResizeTarget = nullptr;
            o_FGSCGetFullscreenDesc = nullptr;
            o_FGSCPresent1 = nullptr;
            o_FGSCResizeBuffers1 = nullptr;
            o_FGSCGetFrameLatencyWaitableObject = nullptr;
        }
    }
}

HRESULT FGHooks::hkSetFullscreenState(IDXGISwapChain* This, BOOL Fullscreen, IDXGIOutput* pTarget)
{
    IFGFeature* fg = State::Instance().currentFG;

    if (fg != nullptr && fg->IsActive())
    {
        State::Instance().fgChanged = true;
        fg->UpdateTarget();
        fg->Deactivate();
    }

    const bool borderless = UseBorderless();
    bool modeChanged = false;
    if (borderless)
    {
        if (Fullscreen)
        {
            Fullscreen = false;

            // Also when created in emulated fullscreen, the window may not cover the screen yet
            State::Instance().SCExclusiveFullscreen = true;
            modeChanged = true;

            LOG_DEBUG("Prevented exclusive fullscreen");
        }
        else
        {
            if (State::Instance().SCExclusiveFullscreen)
            {
                modeChanged = true;
                State::Instance().SCExclusiveFullscreen = false;
            }
        }
    }

    if (State::Instance().activeFgOutput == FGOutput::XeFG && Fullscreen)
        LOG_WARN("Using exclusive fullscreen with XeFG!!!");

    auto result = S_OK;

    if (!borderless)
    {
        result = o_FGSCSetFullscreenState(This, Fullscreen, pTarget);
        LOG_DEBUG("Fullscreen: {}, pTarget: {:X}, Result: {:X}", Fullscreen, (size_t) pTarget, (UINT) result);
    }

    if (result == S_OK)
        State::Instance().realExclusiveFullscreen = Fullscreen;

    if (result == S_OK && modeChanged)
    {
        LOG_DEBUG("Mode changed");

        _borderlessPending = false;

        if (State::Instance().SCExclusiveFullscreen)
        {
            ApplyBorderless(pTarget);
        }
        else
        {
            DXGI_SWAP_CHAIN_DESC scDesc {};
            This->GetDesc(&scDesc);
            RestoreWindow(scDesc.BufferDesc.Width, scDesc.BufferDesc.Height);
        }
    }

    return result;
}

HANDLE FGHooks::hkGetFrameLatencyWaitableObject(IDXGISwapChain2* This)
{
    if (State::Instance().activeFgOutput != FGOutput::XeFG)
        return o_FGSCGetFrameLatencyWaitableObject(This);

    if (_semaphore == nullptr)
    {
        _semaphore = CreateSemaphore(nullptr, 16, 16, nullptr);

        if (_semaphore == nullptr)
            return nullptr;
    }

    HANDLE duplicatedHandle = nullptr;

    if (!DuplicateHandle(GetCurrentProcess(), _semaphore, GetCurrentProcess(), &duplicatedHandle, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
    {
        return nullptr;
    }

    return duplicatedHandle;
}

HRESULT FGHooks::hkGetFullscreenDesc(IDXGISwapChain1* This, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    auto result = o_FGSCGetFullscreenDesc(This, pDesc);

    if (result == S_OK && State::Instance().SCExclusiveFullscreen && UseBorderless())
        pDesc->Windowed = false;

    return result;
}

HRESULT FGHooks::hkGetFullscreenState(IDXGISwapChain* This, BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    auto result = o_FGSCGetFullscreenState(This, pFullscreen, ppTarget);

    if (result == S_OK && State::Instance().SCExclusiveFullscreen && UseBorderless())
    {
        if (pFullscreen != nullptr)
            *pFullscreen = true;

        // Exclusive fullscreen reports its output, games use it
        if (ppTarget != nullptr && *ppTarget == nullptr)
            This->GetContainingOutput(ppTarget);
    }

    return result;
}

HRESULT FGHooks::hkResizeBuffers(IDXGISwapChain* This, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                 UINT SwapChainFlags)
{
    // Skip XeFG's internal call
    if (_skipResize)
    {
        LOG_DEBUG("XeFG call skipping");
        _skipResize = false;

        IDXGISwapChain* sc = nullptr;

        if (sc != nullptr)
        {
            auto result = sc->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
            LOG_DEBUG("XeFG internal ResizeBuffers result: {:X}", (UINT) result);
            return result;
        }

        return o_FGSCResizeBuffers(This, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    if (currentCommandQueue != nullptr && resizeFence != nullptr && resizeFenceEvent != nullptr)
    {
        LOG_DEBUG("Waiting for GPU to finish before resizing buffers");

        const auto waitResult = WaitForFGQueuesIdle();

        LOG_DEBUG("WaitForSingleObject result: {}", waitResult);
    }

    if (State::Instance().activeFgOutput == FGOutput::XeFG)
    {
        if (Config::Instance()->FGXeFGForceBorderless.value_or_default())
        {
            SwapChainFlags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        }

        if (State::Instance().SCLastFlags != SwapChainFlags)
        {
            LOG_WARN("SwapChainFlags changed from {:X} to {:X}", State::Instance().SCLastFlags, SwapChainFlags);

            if (State::Instance().activeFgOutput == FGOutput::XeFG)
            {
                LOG_WARN("Preventing flag change for XeFG!");
                SwapChainFlags = State::Instance().SCLastFlags;
            }
        }
    }

    // DLSSG creates its swapchain with ALLOW_TEARING and DXGI rejects resizes that add or remove it
    if (State::Instance().activeFgOutput == FGOutput::DLSSG && !(SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
    {
        LOG_DEBUG("Keeping DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING for DLSSG");
        SwapChainFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    LOG_DEBUG("BufferCount: {}, Width: {}, Height: {}, NewFormat:{}, SwapChainFlags: {:X}", BufferCount, Width, Height,
              (UINT) NewFormat, SwapChainFlags);

    auto fgDx12 = State::Instance().currentFG;
    IFGFeature* fg = fgDx12;

    if (!State::Instance().SCExclusiveFullscreen && Config::Instance()->FGSkipResizeBuffers.value_or_default())
    {
        DXGI_SWAP_CHAIN_DESC desc {};
        if (This->GetDesc(&desc) == S_OK)
        {
            LOG_DEBUG("SC BufferCount: {}, Width: {}, Height: {}, NewFormat:{}, SwapChainFlags: {:X}", desc.BufferCount,
                      desc.BufferDesc.Width, desc.BufferDesc.Height, (UINT) desc.BufferDesc.Format,
                      State::Instance().SCLastFlags);

            if (BufferCount == 0)
                BufferCount = desc.BufferCount;

            if ((desc.BufferDesc.Width == Width || Width == 0) && (desc.BufferDesc.Height == Height || Height == 0) &&
                (NewFormat == desc.BufferDesc.Format || NewFormat == 0) &&
                State::Instance().SCLastFlags == SwapChainFlags &&
                (BufferCount == desc.BufferCount || BufferCount == 0))
            {
                LOG_DEBUG("Skipping resize");

                if (Config::Instance()->FGModifyBufferState.value_or_default() ||
                    Config::Instance()->FGModifySCIndex.value_or_default())
                {
                    auto swapchain = ((IDXGISwapChain3*) This);
                    auto swapchainIndex = swapchain->GetCurrentBackBufferIndex();

                    if (fgDx12 != nullptr && Config::Instance()->FGModifyBufferState.value_or_default())
                    {
                        LOG_INFO("Trying to change backbuffer state to COMMON");

                        auto cmdList = fgDx12->GetUICommandList();

                        ID3D12Resource* backBuffer = nullptr;
                        if (cmdList != nullptr &&
                            swapchain->GetBuffer(swapchainIndex, IID_PPV_ARGS(&backBuffer)) == S_OK)
                        {
                            auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(
                                backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);

                            cmdList->ResourceBarrier(1, &barrier);

                            backBuffer->Release();
                        }
                    }

                    if (swapchainIndex != 0 && Config ::Instance()->FGModifySCIndex.value_or_default())
                    {
                        auto presents = desc.BufferCount - swapchainIndex;

                        LOG_DEBUG("Trying to reset backbuffer index: {} with {} present calls", swapchainIndex,
                                  presents);

                        for (size_t i = 0; i < presents; i++)
                        {
                            swapchain->Present(0, 0);
                        }
                    }
                }

                return S_OK;
            }
        }

        // Docs say you cannot do that
        // SwapChainFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;

    State::Instance().SCLastFlags = SwapChainFlags;

    ResizeScope lg(fgDx12, 6677);

    if (fg != nullptr && fg->IsActive())
    {
        State::Instance().fgChanged = true;
        fg->UpdateTarget();
        fg->Deactivate();
    }

    _skipResize1 = true;

    HRESULT result;
    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        result = o_FGSCResizeBuffers(This, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    _skipResize1 = false;

    LOG_DEBUG("Result: {:X}, Caller: {}", (UINT) result, Util::WhoIsTheCaller(_ReturnAddress()));

    if (result == S_OK)
    {
        if (fg != nullptr)
        {
            State::Instance().fgChanged = true;
            fg->Deactivate();
            fg->UpdateTarget();
        }
    }

    // Window is fixed on next present, it sends window messages and would resize again from here
    if (SUCCEEDED(result) && UseBorderless() && State::Instance().SCExclusiveFullscreen)
        _borderlessPending = true;

    return result;
}

HRESULT FGHooks::hkResizeTarget(IDXGISwapChain* This, const DXGI_MODE_DESC* pNewTargetParameters)
{
    // Windowed games resize their window with it
    if (UseBorderless() && State::Instance().SCExclusiveFullscreen)
    {
        LOG_DEBUG("Skipping resize target.");
        return S_OK;
    }

    IFGFeature* fg = State::Instance().currentFG;

    if (fg != nullptr && fg->IsActive())
    {
        State::Instance().fgChanged = true;
        fg->UpdateTarget();
        fg->Deactivate();
    }

    return o_FGSCResizeTarget(This, pNewTargetParameters);
}

HRESULT FGHooks::hkResizeBuffers1(IDXGISwapChain3* This, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                  UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue)
{
    // Skip XeFG's internal call
    if (_skipResize1)
    {
        LOG_DEBUG("XeFG call skipping");
        _skipResize1 = false;

        IDXGISwapChain3* sc = nullptr;

        if (sc != nullptr)
        {
            auto result = sc->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                             ppPresentQueue);

            LOG_DEBUG("XeFG internal ResizeBuffers1 result: {:X}", (UINT) result);
            return result;
        }

        return o_FGSCResizeBuffers1(This, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                    ppPresentQueue);
    }

    // The FG queue doesn't follow a present queue change yet
    if (ppPresentQueue != nullptr && ppPresentQueue[0] != nullptr)
    {
        LOG_INFO("Present queue: {:X}, FG queue: {:X}, FG present queue: {:X}", (size_t) ppPresentQueue[0],
                 (size_t) currentCommandQueue, (size_t) fgPresentQueue);
    }

    if (currentCommandQueue != nullptr && resizeFence != nullptr && resizeFenceEvent != nullptr)
    {
        LOG_DEBUG("Waiting for GPU to finish before resizing buffers");

        const auto waitResult = WaitForFGQueuesIdle();

        LOG_DEBUG("WaitForSingleObject result: {}", waitResult);
    }

    if (State::Instance().activeFgOutput == FGOutput::XeFG)
    {
        if (Config::Instance()->FGXeFGForceBorderless.value_or_default())
        {
            SwapChainFlags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        }

        if (State::Instance().SCLastFlags != SwapChainFlags)
        {
            LOG_WARN("SwapChainFlags changed from {:X} to {:X}", State::Instance().SCLastFlags, SwapChainFlags);

            if (State::Instance().activeFgOutput == FGOutput::XeFG)
            {
                LOG_WARN("Preventing flag change for XeFG!");
                SwapChainFlags = State::Instance().SCLastFlags;
            }
        }
    }

    // DLSSG creates its swapchain with ALLOW_TEARING and DXGI rejects resizes that add or remove it
    if (State::Instance().activeFgOutput == FGOutput::DLSSG && !(SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
    {
        LOG_DEBUG("Keeping DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING for DLSSG");
        SwapChainFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    LOG_DEBUG("BufferCount: {}, Width: {}, Height: {}, NewFormat:{}, SwapChainFlags: {:X}, Caller: {}", BufferCount,
              Width, Height, (UINT) Format, SwapChainFlags, Util::WhoIsTheCaller(_ReturnAddress()));

    auto fgDx12 = State::Instance().currentFG;
    IFGFeature* fg = fgDx12;

    if (!State::Instance().SCExclusiveFullscreen && Config::Instance()->FGSkipResizeBuffers.value_or_default())
    {
        DXGI_SWAP_CHAIN_DESC desc {};
        if (This->GetDesc(&desc) == S_OK)
        {
            LOG_DEBUG("SC BufferCount: {}, Width: {}, Height: {}, NewFormat:{}, SwapChainFlags: {:X}", desc.BufferCount,
                      desc.BufferDesc.Width, desc.BufferDesc.Height, (UINT) desc.BufferDesc.Format,
                      State::Instance().SCLastFlags);

            if (BufferCount == 0)
                BufferCount = desc.BufferCount;

            if ((desc.BufferDesc.Width == Width || Width == 0) && (desc.BufferDesc.Height == Height || Height == 0) &&
                (Format == desc.BufferDesc.Format || Format == 0) && State::Instance().SCLastFlags == SwapChainFlags &&
                (BufferCount == desc.BufferCount || BufferCount == 0))
            {
                LOG_DEBUG("Skipping resize");

                if (Config::Instance()->FGModifyBufferState.value_or_default() ||
                    Config::Instance()->FGModifySCIndex.value_or_default())
                {
                    auto swapchain = ((IDXGISwapChain3*) This);
                    auto swapchainIndex = swapchain->GetCurrentBackBufferIndex();

                    if (fgDx12 != nullptr && Config::Instance()->FGModifyBufferState.value_or_default())
                    {
                        LOG_INFO("Trying to change backbuffer state to COMMON");

                        auto cmdList = fgDx12->GetUICommandList();
                        ID3D12Resource* backBuffer = nullptr;
                        if (cmdList != nullptr &&
                            swapchain->GetBuffer(swapchainIndex, IID_PPV_ARGS(&backBuffer)) == S_OK)
                        {
                            auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(
                                backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);

                            cmdList->ResourceBarrier(1, &barrier);

                            backBuffer->Release();
                        }
                    }

                    if (swapchainIndex != 0 && Config ::Instance()->FGModifySCIndex.value_or_default())
                    {
                        auto presents = desc.BufferCount - swapchainIndex;

                        LOG_DEBUG("Trying to reset backbuffer index: {} with {} present calls", swapchainIndex,
                                  presents);

                        for (size_t i = 0; i < presents; i++)
                        {
                            swapchain->Present(0, 0);
                        }
                    }
                }

                return S_OK;
            }
        }

        // SwapChainFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;

    State::Instance().SCLastFlags = SwapChainFlags;

    // Flip Meter's presenter can be in the overlay's render of a real present. Not under the FG mutex, the game
    // thread is in here so nothing gets queued meanwhile.
    if (auto flipMeter = dynamic_cast<FlipMeterFG_Dx12*>(fgDx12); flipMeter != nullptr)
        flipMeter->FlushPresenter();

    ResizeScope lg(fgDx12, 6678);

    if (fg != nullptr && fg->IsActive())
    {
        State::Instance().fgChanged = true;
        fg->UpdateTarget();
        fg->Deactivate();
    }

    // Release menu render targets
    if (Config::Instance()->OverlayMenu.value_or_default())
        MenuOverlayDx::CleanupRenderTarget(false, NULL);

    HRESULT result;
    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        _skipResize = true;

        // FSR FG proxy doesn't implement ResizeBuffers1, it returns S_OK without resizing.
        // Called through the vtable, _skipResize passes the hooked class to its original
        if (State::Instance().activeFgOutput == FGOutput::FSRFG)
        {
            result = This->ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
        }
        else
        {
            result = o_FGSCResizeBuffers1(This, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                          ppPresentQueue);
        }

        _skipResize = false;
    }

    LOG_DEBUG("Result: {:X}, Caller: {}", (UINT) result, Util::WhoIsTheCaller(_ReturnAddress()));

    if (result == S_OK)
    {
        if (fg != nullptr)
        {
            State::Instance().fgChanged = true;
            fg->Deactivate();
            fg->UpdateTarget();
        }
    }

    // Window is fixed on next present, it sends window messages and would resize again from here
    if (SUCCEEDED(result) && UseBorderless() && State::Instance().SCExclusiveFullscreen)
        _borderlessPending = true;

    return result;
}

void FGHooks::ApplyForcedVsync(IDXGISwapChain* pSwapChain, UINT& SyncInterval, UINT& Flags)
{
    auto config = Config::Instance();
    auto& state = State::Instance();

    if (!config->ForceVsync.has_value() || (state.dxgiOnVulkan && config->VsyncThroughVulkan.value_or_default()))
        return;

    LOG_DEBUG("ForceVsync: {}, VsyncInterval: {}, SCAllowTearing: {}, realExclusiveFullscreen: {}",
              config->ForceVsync.value(), config->VsyncInterval.value_or_default(), state.SCAllowTearing,
              state.realExclusiveFullscreen);

    if (!config->ForceVsync.value())
    {
        SyncInterval = 0;

        // This swapchain's flags and live windowed state, the global ones can be stale or the game's
        DXGI_SWAP_CHAIN_DESC scDesc {};
        const bool allowTearing = pSwapChain->GetDesc(&scDesc) == S_OK &&
                                  (scDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0 && scDesc.Windowed;

        if (allowTearing)
        {
            LOG_DEBUG("Adding DXGI_PRESENT_ALLOW_TEARING");
            Flags |= DXGI_PRESENT_ALLOW_TEARING;
        }
    }
    else
    {
        SyncInterval = config->VsyncInterval.value_or_default();

        if (SyncInterval < 1)
            SyncInterval = 1;

        LOG_DEBUG("Removing DXGI_PRESENT_ALLOW_TEARING");
        Flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    }

    LOG_DEBUG("Final SyncInterval: {}", SyncInterval);
}

HRESULT FGHooks::hkFGPresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
{
    // Skip XeFG's internal call
    if (_skipPresent)
    {
        LOG_DEBUG("XeFG call skipping");

        IDXGISwapChain* sc = nullptr;

        HRESULT result;

        if (sc != nullptr)
        {
            result = sc->Present(SyncInterval, Flags);
            LOG_DEBUG("sc->Present result: {:X}", (UINT) result);
        }
        else
        {
            result = o_FGSCPresent(This, SyncInterval, Flags);
            LOG_DEBUG("o_FGSCPresent result: {:X}", (UINT) result);
        }

        return result;
    }

    LOG_DEBUG("SyncInterval: {}, Flags: {:X}", SyncInterval, Flags);

    _skipPresent1 = true;
    auto result = FGPresent(This, SyncInterval, Flags, nullptr);
    _skipPresent1 = false;

    return result;
}

HRESULT FGHooks::hkFGPresent1(IDXGISwapChain1* This, UINT SyncInterval, UINT Flags,
                              const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    // Skip XeFG's internal call
    if (_skipPresent1)
    {
        LOG_DEBUG("XeFG call skipping");

        IDXGISwapChain3* sc = nullptr;

        HRESULT result;

        if (sc != nullptr)
        {
            result = sc->Present1(SyncInterval, Flags, pPresentParameters);
            LOG_DEBUG("sc->Present result: {:X}", (UINT) result);
        }
        else
        {
            result = o_FGSCPresent1(This, SyncInterval, Flags, pPresentParameters);
            LOG_DEBUG("o_FGSCPresent result: {:X}", (UINT) result);
        }

        return result;
    }

    LOG_DEBUG("SyncInterval: {}, Flags: {:X}", SyncInterval, Flags);
    _skipPresent = true;
    auto result = FGPresent(This, SyncInterval, Flags, pPresentParameters);
    _skipPresent = false;

    return result;
}

HRESULT FGHooks::FGPresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags,
                           const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    _lastPresentFlags = Flags;

    if (_borderlessPending)
    {
        _borderlessPending = false;

        if (State::Instance().SCExclusiveFullscreen)
            ApplyBorderless(nullptr);
        else if (_windowSaved)
            RestoreWindow(0, 0);
    }

    auto& state = State::Instance();
    auto config = Config::Instance();

    if (state.isShuttingDown)
    {
        if (pPresentParameters == nullptr)
            return o_FGSCPresent(This, SyncInterval, Flags);
        else
            return o_FGSCPresent1((IDXGISwapChain1*) This, SyncInterval, Flags, pPresentParameters);
    }

    auto willPresent = (Flags & DXGI_PRESENT_TEST) == 0;

    if (willPresent)
    {
        state.fgLastFrame++;

        double ftDelta = 0.0f;
        auto now = Util::MillisecondsNow();

        // Nvngx input frames are counted at the game's DLSSG evaluate
        if (state.activeFgInput != FGInput::NvngxFG)
            state.gameFrameRate.Present(now);

        if (_lastFGFrameTime > 0.0)
            ftDelta = now - _lastFGFrameTime;

        _lastFGFrameTime = now;
        state.lastFGFrameTime = ftDelta;

        LOG_DEBUG("flags: {:X}, Frametime: {}", Flags, ftDelta);

        IUnknown* device = state.currentD3D12Device ? state.currentD3D12Device : (IUnknown*) state.currentD3D11Device;
        InputCommon::mark_present_start(device);
    }

    IFGFeature* fg = state.currentFG;

    if (fg != nullptr && willPresent && fg->IsActive() && !fg->IsPaused())
    {
        // Dx11wDx12SC reads them for the interop, FG presents from its own thread and the D3D11 context is the game's
        if (state.swapchainInteropApi == SwapchainInteropApi::None && currentCommandQueue != nullptr &&
            state.currentFeature != nullptr)
        {
            std::optional<DetailedGpuTime> fgTime;

            if (auto fgGpuTime = fg->ReadGpuTime(currentCommandQueue))
                fgTime = DetailedGpuTime { fg->Name(), fgGpuTime.value(), false };

            UpscalerInstances::ReadGpuTimes(currentCommandQueue, nullptr, std::move(fgTime));
        }
    }

    const bool useMutex = config->FGUseMutexForSwapchain.value_or_default();
    bool mutexUsed = false;
    if (willPresent && fg != nullptr && fg->IsActive() && !fg->IsPaused() && useMutex && fg->Mutex.getOwner() != 2)
    {
        LOG_TRACE("Waiting FG->Mutex 2, current: {}", fg->Mutex.getOwner());
        fg->Mutex.lock(2);
        mutexUsed = true;
        LOG_TRACE("Accuired FG->Mutex: {}", fg->Mutex.getOwner());
    }

    // FG can become active after the check above, its Present then would race with EvaluateState
    const bool fgFeatureActive =
        fg != nullptr && fg->IsActive() && !fg->IsPaused() && (!useMutex || mutexUsed || fg->Mutex.getOwner() == 2);

    sl::FrameToken* localToken = nullptr;
    sl::Result tokenResult = sl::Result::eErrorReflexAPI;
    if (willPresent && fg != nullptr && !fgFeatureActive)
        state.SetDlssgDetectedInterpolationCount(0);

    if (willPresent && fgFeatureActive && state.activeFgOutput == FGOutput::DLSSG)
    {
        if ((!ReflexHooks::gameIsSendingMarkers() || !config->FGDLSSGUseGamesReflexMarkers.value_or_default()))
        {
            if (StreamlineProxy::PCLSetMarker() != nullptr)
            {
                ((IDXGISwapChain4*) This)->GetCurrentBackBufferIndex();
                const uint32_t frameId = (uint32_t) fg->FrameCount();
                tokenResult = StreamlineProxy::GetNewFrameToken()(localToken, &frameId);

                if (tokenResult == sl::Result::eOk)
                {
                    ScopedOptiScalerReflex optiScalerCall {};
                    StreamlineProxy::PCLSetMarker()(sl::PCLMarker::eRenderSubmitEnd, *localToken);
                    StreamlineProxy::PCLSetMarker()(sl::PCLMarker::ePresentStart, *localToken);
                }
            }
        }
    }

    // The game's FSR FG present callback draws its UI on every present, also while frame generation is off
    // (menus, pause): AMD's swapchain calls it on that path too. Present() submits the UI command list.
    // Only while FG is off, running FG without the mutex above would race with EvaluateState.
    const bool fsrFgUi = (state.activeFgInput == FGInput::FSRFG || state.activeFgInput == FGInput::FSRFG30) &&
                         state.swapchainInteropApi == SwapchainInteropApi::None && fg != nullptr &&
                         (!fg->IsActive() || fg->IsPaused());

    if (willPresent && fg != nullptr && (fgFeatureActive || fsrFgUi))
    {
        if (state.activeFgInput == FGInput::FSRFG)
            ffxPresentCallback();
        else if (state.activeFgInput == FGInput::FSRFG30)
            FSR3FG::ffxPresentCallback();

        fg->Present();
    }
    else if (willPresent && fg != nullptr)
    {
        LOG_TRACE("FGHooks::FGPresent: FG feature exists but is inactive/paused; pass-through present only");
    }

    if (willPresent && state.swapchainInteropApi == SwapchainInteropApi::None)
    {
        ResTrack_Dx12::ClearPossibleHudless();
        Hudfix_Dx12::PresentStart();
    }

    if (willPresent)
        ApplyForcedVsync(This, SyncInterval, Flags);

    // FSR-FG and XeFG with the Reflex output: the game's present as DLSSG reports it
    ID3D12CommandQueue* gameQueue = nullptr;
    uint32_t frameMultiplier = 1;
    void* xefgContext = nullptr;
    uint64_t xefgFrameId = 0;

    if (auto fg = state.currentFG; willPresent && fg != nullptr &&
                                   (state.activeFgOutput == FGOutput::FSRFG || state.activeFgOutput == FGOutput::XeFG))
    {
        gameQueue = fg->GetCommandQueue();
        frameMultiplier = fg->IsActive() && !fg->IsPaused() ? fg->GetInterpolatedFrameCount() + 1 : 1;
        InputCommon::fg_game_present(gameQueue, false, frameMultiplier);

        if (state.activeFgOutput == FGOutput::XeFG)
        {
            xefgContext = fg->SwapchainContext();
            xefgFrameId = InputCommon::xefg_marked_frame_id();
        }
    }

    HRESULT result;
    const auto presentStart = Util::MillisecondsNow();
    if (pPresentParameters == nullptr)
        result = o_FGSCPresent(This, SyncInterval, Flags);
    else
        result = o_FGSCPresent1((IDXGISwapChain1*) This, SyncInterval, Flags, pPresentParameters);

    if (gameQueue != nullptr)
        InputCommon::fg_game_present(gameQueue, true, frameMultiplier);

    // How many frames XeFG sends to its presenter for the batch it marked in this present
    if (xefgContext != nullptr && XeFGProxy::GetLastPresentStatus() != nullptr)
    {
        xefg_swapchain_present_status_t status {};

        if (XeFGProxy::GetLastPresentStatus()((xefg_swapchain_handle_t) xefgContext, &status) ==
            XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            InputCommon::xefg_present_status(xefgFrameId, status.framesPresented);
        }
    }

    if (result == S_OK)
    {
        LOG_DEBUG("Result: {:X}", result);
    }
    else
    {
        if (result == DXGI_ERROR_DEVICE_REMOVED && state.currentD3D12Device != nullptr)
            Util::GetDeviceRemovedReason(state.currentD3D12Device);
    }

    const bool marksOwnFrame =
        tokenResult == sl::Result::eOk && localToken != nullptr && fgFeatureActive &&
        (!ReflexHooks::gameIsSendingMarkers() || !config->FGDLSSGUseGamesReflexMarkers.value_or_default()) &&
        willPresent && state.activeFgOutput == FGOutput::DLSSG;

    if (marksOwnFrame && StreamlineProxy::PCLSetMarker() != nullptr)
    {
        ScopedOptiScalerReflex optiScalerCall {};
        StreamlineProxy::PCLSetMarker()(sl::PCLMarker::ePresentEnd, *localToken);
    }

    // FG Output DLSSG: the FG overlap's pacing. Here Streamline's present (the call above) ran on this thread and
    // queued the frame's wait for the FG set on the game's queue, the wait the overlap moves to its release; the
    // generated frames go out from Streamline's present thread. Before OptiScaler's Reflex sleep and FPS limiter below
    // and the game's own sleep and input sampling for the next frame, so it can't add a frame of latency. FG->Mutex
    // may be held, as it is for that sleep: the GPU's progress doesn't need it and the wait is bounded. Also with FG
    // paused, the pacing lets go of the queue after a few presents without an early release.
    if (auto fgDx12 = state.currentFG; willPresent && state.activeFgOutput == FGOutput::DLSSG && fgDx12 != nullptr)
        FGOverlapPacer::OnPresent(fgDx12->GetCommandQueue());

    if (marksOwnFrame)
    {
        LOG_DEBUG("Calling ReflexSleep");
        ScopedOptiScalerReflex optiScalerCall {};
        StreamlineProxy::ReflexSleep()(*localToken);

        const uint32_t nextFrameId = (uint32_t) *localToken + 1;
        sl::FrameToken* nextToken = nullptr;

        if (StreamlineProxy::PCLSetMarker() != nullptr &&
            StreamlineProxy::GetNewFrameToken()(nextToken, &nextFrameId) == sl::Result::eOk)
        {
            for (auto marker :
                 { sl::PCLMarker::eSimulationStart, sl::PCLMarker::eSimulationEnd, sl::PCLMarker::eRenderSubmitStart })
                StreamlineProxy::PCLSetMarker()(marker, *nextToken);
        }
    }

    if (state.swapchainInteropApi == SwapchainInteropApi::None)
        Hudfix_Dx12::PresentEnd();

    // Also with DXVK's DXGI, the limiter in the Vulkan present leaves the FG outputs to this one
    if (willPresent && !state.reflexLimitsFps && state.activeFgOutput != FGOutput::NoFG &&
        !InputCommon::can_limit_fps())
    {
        FrameLimit::sleep(fg != nullptr ? fg->IsActive() && !fg->IsPaused() : false);
    }

    if (willPresent)
        state.lastFGPresentMs = Util::MillisecondsNow() - presentStart;

    if ((config->SimulateWaitableObject.value_or_default() ||
         (state.gameEngine == GameEngineType::Unity && state.activeFgOutput == FGOutput::XeFG)) &&
        _semaphore != nullptr)
    {
        ReleaseSemaphore(_semaphore, 1, nullptr);
    }

    if (mutexUsed && fg != nullptr)
    {
        LOG_TRACE("Releasing FG->Mutex: {}", fg->Mutex.getOwner());
        fg->Mutex.unlockThis(2);
    }

    LOG_DEBUG("Present finished");

    return result;
}

ULONG FGHooks::hkFGRelease(IUnknown* This)
{
    // We already released this one, prevent crashes
    if (This == oldSwapChain)
    {
        LOG_DEBUG("Release called on old swapchain, skipping release and returning 0");
        return 0;
    }

#if (XEFG_RESOURCE_REF_LIMIT == 0)
    // find if this resource in oldBackBuffers, if it is, skip release and return 0
    if (oldBackBuffers.size() > 0)
    {
        for (auto it = oldBackBuffers.begin(); it != oldBackBuffers.end(); ++it)
        {
            if (*it == This)
            {
                LOG_DEBUG("Release called on old backbuffer, skipping release and returning 0");
                return 0;
            }
        }
    }
#endif // (XEFG_RESOURCE_REF_LIMIT == 0)

    if (_skipReleaseChecks || State::Instance().currentFGSwapchain != This || State::Instance().isShuttingDown)
        return o_FGRelease(This);

    This->AddRef();

    auto fg = State::Instance().currentFG;

    // Streamline frees its buffers and the real swapchain when its proxy gets the final Release
    const bool freedOnLastRelease = fg != nullptr && fg->SwapchainFreedOnLastRelease();

    if (!Config::Instance()->FGPreserveSwapChain.value_or_default())
    {
        if (freedOnLastRelease)
        {
            // The reference kept while preserving was on is ours too
            const ULONG ownRefs = _heldFGSwapchain == This ? 2 : 1;

            if (o_FGRelease(This) == ownRefs)
                return FreeOnLastRelease(This, ownRefs);
        }
        else if (o_FGRelease(This) == 1)
        {
            ReleaseFGSwapchain(This, FGSwapchainRelease::Force);
            return 0;
        }
    }
    else
    {
        auto refCount = o_FGRelease(This);

        // FSR FG and XeFG release the kept swapchain with their swapchain context,
        // Streamline with the reference we keep
        const bool canRelease =
            State::Instance().activeFgOutput == FGOutput::FSRFG || State::Instance().activeFgOutput == FGOutput::XeFG;

        if (refCount == 1)
        {
            LOG_INFO("Preserving FG Swapchain from release");
            _releasedFGSwapchain = canRelease || freedOnLastRelease ? This : nullptr;
            _heldFGSwapchain = This;
            _fgSwapchainBaseRefs = 1;
            return 0;
        }

        // Only the FG library's own references are left
        if ((canRelease || (freedOnLastRelease && _heldFGSwapchain == This)) && refCount - 1 == _fgSwapchainBaseRefs)
        {
            _releasedFGSwapchain = This;
        }
    }

    return o_FGRelease(This);
}

void FGHooks::ReleaseFGSwapchain(IUnknown* swapchain, FGSwapchainRelease mode)
{
    LOG_DEBUG("Mode: {}", (int) mode);

    // Flip Meter's presenter would keep submitting copies and presents after the GPU wait. Only when its
    // ReleaseSwapchain below takes the proxy down too, a stopped presenter with a live proxy blocks the game.
    if (auto flipMeter = dynamic_cast<FlipMeterFG_Dx12*>(State::Instance().currentFG);
        flipMeter != nullptr && _hwnd != NULL && flipMeter->Hwnd() == _hwnd)
    {
        flipMeter->StopPresenter();
    }

    if (currentCommandQueue != nullptr && resizeFence != nullptr && resizeFenceEvent != nullptr)
    {
        LOG_DEBUG("Waiting for GPU to finish");

        const auto waitResult = WaitForFGQueuesIdle();

        LOG_DEBUG("WaitForSingleObject result: {}", waitResult);
    }

    // Release swapchain backbuffers to prevent errors when releasing FG swapchain
    if (mode == FGSwapchainRelease::Force)
    {
        DXGI_SWAP_CHAIN_DESC scDesc {};
        ((IDXGISwapChain*) swapchain)->GetDesc(&scDesc);

        for (UINT i = 0; i < scDesc.BufferCount; i++)
        {
            ID3D12Resource* backBuffer = nullptr;
            auto bbResult = ((IDXGISwapChain*) swapchain)->GetBuffer(i, IID_PPV_ARGS(&backBuffer));

            if (bbResult == S_OK)
            {
                LOG_DEBUG("Backbuffer {}: {:X}", i, (size_t) backBuffer);
                auto refCount = backBuffer->Release();
                while (refCount > XEFG_RESOURCE_REF_LIMIT)
                {
                    LOG_DEBUG("Releasing backbuffer {}: RefCount {}", i, refCount);
                    refCount = backBuffer->Release();
                }

#if (XEFG_RESOURCE_REF_LIMIT == 0)
                oldBackBuffers.push_back(backBuffer);
#endif
            }
            else
            {
                LOG_DEBUG("GetBuffer failed for index {}: {:X}", i, (UINT) bbResult);
                break;
            }
        }
    }

    // To prevent deadlock when FG release the swapchain
    _skipReleaseChecks = true;

    if (State::Instance().currentFG != nullptr)
    {
        LOG_DEBUG("FG Swapchain released, release FG & swapchain context");
        State::Instance().currentFG->ReleaseSwapchain(_hwnd);
    }

    // A kept swapchain stays tracked when the FG library couldn't release it
    if (mode == FGSwapchainRelease::Unusable && State::Instance().currentFG != nullptr &&
        State::Instance().currentFG->SwapchainContext() != nullptr)
    {
        LOG_WARN("Kept FG swapchain couldn't be released");
        _skipReleaseChecks = false;
        return;
    }

    LOG_DEBUG("FG Swapchain released, clearing currentFGSwapchain");
    State::Instance().currentFGSwapchain = nullptr;
    _releasedFGSwapchain = nullptr;
    _heldFGSwapchain = nullptr;
    _failedDiscardFGSwapchain = nullptr;
    _borderlessPending = false;
    State::Instance().SCExclusiveFullscreen = false;

    if (State::Instance().currentSwapchain == swapchain)
        State::Instance().currentSwapchain = nullptr;

    if (mode == FGSwapchainRelease::Force && State::Instance().currentWrappedSwapchain != nullptr &&
        State::Instance().currentSwapchainDesc.OutputWindow == _hwnd)
    {
        auto refCount = State::Instance().currentWrappedSwapchain->Release();

        while (refCount > 0 && refCount < 0xffffff00)
        {
            refCount = State::Instance().currentWrappedSwapchain->Release();
        }

        State::Instance().currentWrappedSwapchain = nullptr;
    }

    _skipReleaseChecks = false;
}
