#include "pch.h"
#include "wrapped_swapchain.h"

#include <Util.h>
#include <Config.h>

#include <nvapi/fakenvapi.h>
#include <hooks/Reflex_Hooks.h>
#include <hooks/D3D12_Hooks.h>
#include <hooks/FG_Hooks.h>
#include <with_dx12/dx11_with_dx12_sync.h>

#include <menu/menu_overlay_base.h>
#include <menu/menu_overlay_dx.h>
#include <wrapped/wrapped_factory.h>
#include <upscalers/UpscalerInstances.h>

#include <misc/FrameLimit.h>
#include <misc/DeferredRelease.h>
#include <misc/FeatureInUse.h>

#include <d3d11.h>
#include <d3d12.h>
#include <misc/IdentifyGpu.h>
#include <low_latency/input/input_common.h>
#include <inputs/FG/XeFG_Inputs_Dx12.h>

#include <magic_enum.hpp>

#include <low_latency/input/input_antilag2.h>
#include <low_latency/low_latency_tech/lfx2_device.h>

#include <map>
#include <vector>

#ifdef DXGI_DEBUG_ENABLED
#include <magic_enum.hpp>
#include <dxgidebug.h>

#pragma comment(lib, "dxguid.lib")

#ifdef ENABLE_DEBUG_LAYER_DX12
#include <d3d12sdklayers.h>
#endif
#endif

#pragma intrinsic(_ReturnAddress)

// Used RenderDoc's wrapped object as referance
// https://github.com/baldurk/renderdoc/blob/v1.x/renderdoc/driver/dxgi/dxgi_wrapped.cpp

static int scCount = 0;

static std::mutex wrappersMutex;
static std::vector<WrappedIDXGISwapChain4*> wrappers;

// QueryInterface counts for its caller, not for itself
static thread_local void* queryCaller = nullptr;

// Stands in for the real swapchain of a retired wrapper
class RetiredSwapChain final : public IDXGISwapChain4
{
    static constexpr HRESULT Gone = DXGI_ERROR_INVALID_CALL;

  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override
    {
        if (object != nullptr)
            *object = nullptr;

        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void** parent) override { return Nothing(parent); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** device) override { return Nothing(device); }

    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void** surface) override { return Nothing(surface); }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return Gone; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override { return Nothing(output); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return Gone; }

    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void** window) override { return Nothing(window); }
    HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS*) override { return Gone; }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override { return Nothing(output); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION*) override { return Gone; }

    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT*, UINT*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT*) override { return Gone; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return nullptr; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return Gone; }

    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return 0; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT*) override { return Gone; }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return Gone; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*,
                                             IUnknown* const*) override
    {
        return Gone;
    }

    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT, void*) override { return Gone; }

  private:
    template <typename T> static HRESULT Nothing(T** object)
    {
        if (object != nullptr)
            *object = nullptr;

        return Gone;
    }
};

static RetiredSwapChain retiredSwapChain;
static double _lastFrameTime = 0;
static bool _dx11Device = false;
static bool _dx12Device = false;

const GUID IID_IUnwrappedDXGISwapChain = {
    0xe8a33b4a, 0x1405, 0x424c, { 0xae, 0x88, 0xd, 0x3e, 0x9d, 0x46, 0xc9, 0x14 }
};

static ID3D12Fence* resizeFence = nullptr;
static ID3D12Device* resizeFenceDevice = nullptr;
static UINT64 resizeFenceValue = 0;
static HANDLE resizeFenceEvent = nullptr;

static void UpdateOutputColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace)
{
    auto& state = State::Instance();

    OutputColorSpace info {};
    info.dxgiColorSpace = colorSpace;

    switch (colorSpace)
    {
        // ------------------------------------------------------------
        // SDR / Rec.709
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
        info.transfer = ColorTransfer::SRGB;
        info.primaries = ColorPrimaries::Rec709;
        info.range = ColorRange::Full;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
        info.transfer = ColorTransfer::SRGB;
        info.primaries = ColorPrimaries::Rec709;
        info.range = ColorRange::Studio;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // scRGB / linear Rec.709
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
        info.transfer = ColorTransfer::Linear;
        info.primaries = ColorPrimaries::Rec709;
        info.range = ColorRange::Full;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // HDR10 / PQ / Rec.2020
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        info.transfer = ColorTransfer::PQ;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Full;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:
        info.transfer = ColorTransfer::PQ;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Studio;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020:
        info.transfer = ColorTransfer::PQ;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Studio;
        info.model = ColorModel::YCbCr;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // HLG / Rec.2020
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
        info.transfer = ColorTransfer::HLG;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Full;
        info.model = ColorModel::YCbCr;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:
        info.transfer = ColorTransfer::HLG;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Studio;
        info.model = ColorModel::YCbCr;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // Unknown / unsupported
        // ------------------------------------------------------------

    default:
        info.transfer = ColorTransfer::Unknown;
        info.primaries = ColorPrimaries::Unknown;
        info.range = ColorRange::Unknown;
        info.model = ColorModel::Unknown;
        info.valid = false;

        break;
    }

    state.outputColorSpace = info;

    LOG_INFO("Output color space updated: DXGI: {}, Transfer: {}, Primaries: {}, Range: {}, Model: {}, Valid: {}",
             magic_enum::enum_name(info.dxgiColorSpace), magic_enum::enum_name(info.transfer),
             magic_enum::enum_name(info.primaries), magic_enum::enum_name(info.range),
             magic_enum::enum_name(info.model), info.valid);
}

// FG and the swapchain state belong to the game's swapchain, not to other windows' swapchains
static bool IsCurrentSwapchain(IDXGISwapChain* swapchain)
{
    auto& state = State::Instance();
    return state.currentSwapchain == swapchain || state.currentWrappedSwapchain == swapchain;
}

// Game's output, the FG library's swapchain on the FG window included
static bool IsGameOutput(IDXGISwapChain* swapchain, HWND hwnd)
{
    return IsCurrentSwapchain(swapchain) ||
           (State::Instance().currentFGSwapchain != nullptr && !FGHooks::IsOtherWindowThanFG(hwnd));
}

// Menu draws on one window, other windows' swapchains must not tear it down.
// Without the overlay menu the cleanup only stops FG, which the game's swapchain still needs
static bool HasMenu(IDXGISwapChain* swapchain, HWND hwnd)
{
    return MenuOverlayBase::Handle() == hwnd ||
           (!Config::Instance()->OverlayMenu.value_or_default() && IsCurrentSwapchain(swapchain));
}

static void WaitForGPUIdle(IUnknown* object)
{
    if (object == nullptr)
        return;

    // Fence state is shared by every caller
    static std::mutex waitMutex;
    std::scoped_lock lock(waitMutex);

    ID3D12CommandQueue* queue = nullptr;

    if (object->QueryInterface(IID_PPV_ARGS(&queue)) != S_OK || queue == nullptr)
        return;

    ID3D12Device* device = nullptr;

    if (queue->GetDevice(IID_PPV_ARGS(&device)) != S_OK || device == nullptr)
    {
        LOG_ERROR("Can't get device of the command queue");
        queue->Release();
        return;
    }

    if (resizeFence == nullptr || resizeFenceDevice != device)
    {
        if (resizeFence != nullptr)
        {
            resizeFence->Release();
            resizeFence = nullptr;
        }

        resizeFenceValue = 0;
        resizeFenceDevice = nullptr;

        auto result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&resizeFence));

        if (result != S_OK)
        {
            LOG_ERROR("CreateFence error: {:X}", (UINT) result);
            resizeFence = nullptr;
        }
        else
        {
            resizeFenceDevice = device;
        }
    }

    device->Release();

    if (resizeFenceEvent == nullptr)
        resizeFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    if (resizeFence == nullptr || resizeFenceEvent == nullptr)
    {
        queue->Release();
        return;
    }

    LOG_DEBUG("Waiting for GPU to finish before resizing buffers");

    resizeFenceValue++;
    auto signalResult = queue->Signal(resizeFence, resizeFenceValue);
    queue->Release();

    if (signalResult != S_OK)
    {
        LOG_ERROR("Signal error: {:X}", (UINT) signalResult);
        return;
    }

    const auto deadline = GetTickCount64() + 5000; // Max 5 sec

    while (resizeFence->GetCompletedValue() < resizeFenceValue)
    {
        auto now = GetTickCount64();

        if (now >= deadline)
        {
            LOG_WARN("GPU idle wait timed out, fence value: {}, completed: {}", resizeFenceValue,
                     resizeFence->GetCompletedValue());
            break;
        }

        auto eventResult = resizeFence->SetEventOnCompletion(resizeFenceValue, resizeFenceEvent);

        if (eventResult != S_OK)
        {
            LOG_ERROR("SetEventOnCompletion error: {:X}", (UINT) eventResult);
            break;
        }

        auto waitResult = WaitForSingleObject(resizeFenceEvent, static_cast<DWORD>(deadline - now));
        LOG_DEBUG("WaitForSingleObject result: {:X}", waitResult);
    }
}

#ifdef DXGI_DEBUG_ENABLED
void ReportDXGILiveObjects()
{
    IDXGIDebug1* dxgiDebug = nullptr;

    if (SUCCEEDED(DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgiDebug))))
    {
        dxgiDebug->ReportLiveObjects(DXGI_DEBUG_ALL, DXGI_DEBUG_RLO_ALL);
        dxgiDebug->Release();
    }
}

void ReadDxgiInfoQueue()
{
    IDXGIInfoQueue* dxgiInfoQueue = nullptr;
    if (DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgiInfoQueue)) == S_OK)
    {
        UINT64 msgCount = dxgiInfoQueue->GetNumStoredMessages(DXGI_DEBUG_ALL);
        for (UINT64 i = 0; i < msgCount; ++i)
        {
            SIZE_T msgLen = 0;
            dxgiInfoQueue->GetMessage(DXGI_DEBUG_ALL, i, nullptr, &msgLen);
            std::vector<char> buf(msgLen);
            auto* msg = reinterpret_cast<DXGI_INFO_QUEUE_MESSAGE*>(buf.data());
            dxgiInfoQueue->GetMessage(DXGI_DEBUG_ALL, i, msg, &msgLen);

            auto description = std::string(msg->pDescription, msg->DescriptionByteLength);
            LOG_DEBUG("DXGI Debug Message: Category: {}, Severity: {}, ID: {}, Description: {}",
                      magic_enum::enum_name(msg->Category), magic_enum::enum_name(msg->Severity), msg->ID, description);
        }
    }
}

#ifdef ENABLE_DEBUG_LAYER_DX12
void ReportD3D12LiveObjects(ID3D12Device* device)
{
    ID3D12DebugDevice* debugDevice = nullptr;

    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&debugDevice))))
    {
        debugDevice->ReportLiveDeviceObjects(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL);
        debugDevice->Release();
    }
}
#endif
#endif

static HRESULT LocalPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                            const DXGI_PRESENT_PARAMETERS* pPresentParameters, IUnknown* pDevice, HWND hWnd, bool isUWP,
                            bool isCurrent)
{
    if (State::Instance().isShuttingDown)
    {
        if (pPresentParameters == nullptr)
            return pSwapChain->Present(SyncInterval, Flags);
        else
            return ((IDXGISwapChain1*) pSwapChain)->Present1(SyncInterval, Flags, pPresentParameters);
    }

    // This lock will delay/prevent release of buffers while present is ongoing
    std::shared_lock<std::shared_mutex> dx11wDx12PresentLock(Dx11wDx12Sync::PresentResizeMutex(), std::defer_lock);
    if (State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 &&
        State::Instance().activeFgOutput == FGOutput::XeFG)
    {
        dx11wDx12PresentLock.lock();
    }

    LOG_DEBUG("{}", State::Instance().frameCount);

    HRESULT presentResult;

    auto willPresent = (Flags & DXGI_PRESENT_TEST) == 0;

    if (willPresent)
    {
        double ftDelta = 0.0;

        // Other windows' presents would shorten the game's frame time
        if (isCurrent)
        {
            auto now = Util::MillisecondsNow();

            if (_lastFrameTime != 0)
                ftDelta = now - _lastFrameTime;

            _lastFrameTime = now;

            State::Instance().presentFrameTime = ftDelta;

            if (State::Instance().currentFG == nullptr)
                State::Instance().lastFGFrameTime = ftDelta;
        }

        LOG_DEBUG("SyncInterval: {}, Flags: {:X}, Frametime: {:0.3f} ms", SyncInterval, Flags, ftDelta);

        // Update swapchain info evey frame
        if (isCurrent && pSwapChain->GetDesc(&State::Instance().currentSwapchainDesc) != S_OK)
            LOG_WARN("Can't get swapchain desc!");
    }

    ID3D11Device* device = nullptr;
    ID3D12Device* device12 = nullptr;
    ID3D12CommandQueue* cq = nullptr;

    bool isD3D11 = false;

    // try to obtain directx objects and find the path
    if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
    {
        isD3D11 = true;
        device->Release();

        if (!_dx11Device)
            LOG_DEBUG("D3D11Device captured");

        _dx11Device = true;

        if (isCurrent)
        {
            State::Instance().swapchainApi = DX11;
            State::Instance().currentD3D11Device = device;
        }
    }
    else if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!_dx12Device)
            LOG_DEBUG("D3D12CommandQueue captured");

        ID3D12CommandQueue* realQueue = nullptr;
        if (Util::CheckForRealObject(__FUNCTION__, cq, (IUnknown**) &realQueue))
            cq = realQueue;

        if (isCurrent)
        {
            State::Instance().swapchainApi = DX12;

            if (State::Instance().currentCommandQueue == nullptr)
                State::Instance().currentCommandQueue = cq;
        }

        if (cq->GetDevice(IID_PPV_ARGS(&device12)) == S_OK)
        {
            device12->Release();

            if (!_dx12Device)
                LOG_DEBUG("D3D12Device captured");

            _dx12Device = true;

            if (isCurrent)
                State::Instance().currentD3D12Device = device12;

            D3D12Hooks::HookDevice(device12);
        }
    }

    auto fg = State::Instance().currentFG;
    if (willPresent && fg != nullptr)
        ReflexHooks::update(fg->IsActive(), false);
    else
        ReflexHooks::update(false, false);

    InputCommon::update();

    // Until the menu is drawn
    std::optional<FeatureInUse> featureInUse;
    if (willPresent)
        featureInUse.emplace();

    // Upscaler GPU time computation, Dx11wDx12SC does it for DX11 with DX12 interop. FG can present from its own thread
    // and the D3D11 context is the game's
    if (willPresent && (fg == nullptr || !fg->IsActive() || fg->IsPaused()) &&
        State::Instance().swapchainInteropApi != SwapchainInteropApi::Dx11wDx12)
    {
        ID3D11Device* dx11Device = nullptr;

        // If DX12
        if (cq != nullptr)
            UpscalerInstances::ReadGpuTimes(cq, nullptr);
        // If DX11
        else
            dx11Device = device;

        if (dx11Device != nullptr)
        {
            ID3D11DeviceContext* context = nullptr;
            dx11Device->GetImmediateContext(&context);

            if (context != nullptr)
            {
                UpscalerInstances::ReadGpuTimes(nullptr, context);
                context->Release();
            }
        }
    }

    // Fallback when FGPresent is not hooked for V-sync
    if (willPresent)
        FGHooks::ApplyForcedVsync(pSwapChain, SyncInterval, Flags);

    ID3D12CommandQueue* fgPresentQueue = nullptr;
    uint32_t fgFrameMultiplier = 1;

    if (willPresent)
    {
        // Tick features to let them know if they're frozen
        auto currentFg = State::Instance().currentFG;
        UpscalerInstances::TickFrozenCheck(currentFg != nullptr ? currentFg->GetInterpolatedFrameCount() : 1);

        // Draw overlay
        MenuOverlayDx::Present(pSwapChain, SyncInterval, Flags, pPresentParameters, pDevice, hWnd, isUWP);
        featureInUse.reset();

        if (State::Instance().activeFgOutput == FGOutput::FSRFG || State::Instance().activeFgOutput == FGOutput::XeFG)
        {
            auto fgIsActive = fg != nullptr && fg->IsActive() && !fg->IsPaused();
            InputAntiLag2::injectAl2Context(pSwapChain, fgIsActive);

            // For the Reflex output (and AntiLag 2 with XeFG), the generated and real frames' presents as DLSSG
            // reports them
            if (fgIsActive && pDevice != nullptr && pDevice->QueryInterface(IID_PPV_ARGS(&fgPresentQueue)) == S_OK)
            {
                fgFrameMultiplier = fg->GetInterpolatedFrameCount() + 1;
                InputCommon::fg_output_present(fgPresentQueue, false, fgFrameMultiplier);
            }
        }
        else
        {
            // The game's DLSSG presents through here
            InputCommon::dlssg_present();
        }

        if (isCurrent)
        {
            State::Instance().frameCount++;
            Lfx2Device::swapchain_present();
        }
    }

    LOG_DEBUG("Calling original present");

    // swapchain present
    if (pPresentParameters == nullptr)
        presentResult = pSwapChain->Present(SyncInterval, Flags);
    else
        presentResult = ((IDXGISwapChain1*) pSwapChain)->Present1(SyncInterval, Flags, pPresentParameters);

    DeferredRelease::Process();

    if (fgPresentQueue != nullptr)
    {
        InputCommon::fg_output_present(fgPresentQueue, true, fgFrameMultiplier);
        fgPresentQueue->Release();
    }

    // DXGI_STATUS_OCCLUDED etc. are not errors
    if (SUCCEEDED(presentResult))
    {
        LOG_DEBUG("Original present result: {:X}", (UINT) presentResult);
    }
    else
    {
        LOG_ERROR("Original present result: {:X}", (UINT) presentResult);

        if (presentResult == DXGI_ERROR_DEVICE_REMOVED)
        {
            if (isD3D11)
            {
                if (State::Instance().currentD3D11Device != nullptr)
                    Util::GetDeviceRemovedReason(State::Instance().currentD3D11Device);
            }
            else if (State::Instance().currentD3D12Device != nullptr)
            {
                Util::GetDeviceRemovedReason(State::Instance().currentD3D12Device);
            }
        }
    }

    return presentResult;
}

static void UpdateSCBuffers(IDXGISwapChain* real, IDXGISwapChain1* real1, UINT bufferCount)
{
    if (bufferCount == 0 && real1 != nullptr)
    {
        DXGI_SWAP_CHAIN_DESC1 desc {};

        if (real1->GetDesc1(&desc) == S_OK)
            bufferCount = desc.BufferCount;
    }

    std::vector<IUnknown*> buffers;

    for (UINT i = 0; i < bufferCount; i++)
    {
        IUnknown* buffer = nullptr;

        // Same pointer the game creates its views with
        if (real->GetBuffer(i, __uuidof(ID3D12Resource), (void**) &buffer) == S_OK)
        {
            buffers.push_back(buffer);
            buffer->Release();
        }
    }

    State::Instance().SetSCBuffers(std::move(buffers));
}

// OptiScaler FG's swapchain wraps this one, the game renders to FG's buffers which keep their format
static bool UseForceHDR()
{
    return Config::Instance()->ForceHDR.value_or_default() && State::Instance().currentFGSwapchain == nullptr;
}

// Only D3D12 views of the buffers are forced to the new format
static void ForceHDRFormat(IUnknown* device, DXGI_FORMAT& format)
{
    if (!UseForceHDR() || device == nullptr)
        return;

    ID3D12CommandQueue* cq = nullptr;
    if (device->QueryInterface(IID_PPV_ARGS(&cq)) != S_OK)
        return;

    cq->Release();
    format = Config::Instance()->UseHDR10.value_or_default() ? DXGI_FORMAT_R10G10B10A2_UNORM
                                                             : DXGI_FORMAT_R16G16B16A16_FLOAT;
}

static void SetForcedHDRColorSpace(IDXGISwapChain3* swapchain)
{
    LOG_INFO("Force HDR on");

    if (swapchain == nullptr || Config::Instance()->SkipColorSpace.value_or_default())
        return;

    DXGI_COLOR_SPACE_TYPE hdrCS = Config::Instance()->UseHDR10.value_or_default()
                                      ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                                      : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;

    UINT css = 0;
    auto result = swapchain->CheckColorSpaceSupport(hdrCS, &css);

    if (result != S_OK)
    {
        LOG_ERROR("CheckColorSpaceSupport error: {:X}", (UINT) result);
        return;
    }

    if (DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT & css)
    {
        result = swapchain->SetColorSpace1(hdrCS);

        if (result != S_OK)
        {
            LOG_ERROR("SetColorSpace1 error: {:X}", (UINT) result);
            return;
        }
    }

    LOG_INFO("HDR color space is set");
}

WrappedIDXGISwapChain4::WrappedIDXGISwapChain4(IDXGISwapChain* real, IUnknown* pDevice, HWND hWnd, UINT flags,
                                               bool isUWP, IUnknown* owner)
    : _real(real), _owner(owner != nullptr ? owner : real), _device(pDevice), _handle(hWnd), _refcount(1), _uwp(isUWP)
{
    _id = ++scCount;
    _lastFlags = flags;

    _real->QueryInterface(IID_PPV_ARGS(&_real1));
    if (_real1 != nullptr)
        _real1->Release();

    _real->QueryInterface(IID_PPV_ARGS(&_real2));
    if (_real2 != nullptr)
        _real2->Release();

    _real->QueryInterface(IID_PPV_ARGS(&_real3));
    if (_real3 != nullptr)
        _real3->Release();

    _real->QueryInterface(IID_PPV_ARGS(&_real4));
    if (_real4 != nullptr)
        _real4->Release();

    _real->AddRef();
    auto refCount = _real->Release();

    CheckForHdrOutput();

    {
        std::scoped_lock lock(wrappersMutex);
        wrappers.push_back(this);
    }

    LOG_INFO("{} created, real: {:X}, refCount: {}", _id, (UINT64) real, refCount);
}

WrappedIDXGISwapChain4::~WrappedIDXGISwapChain4() {}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::QueryInterface(REFIID riid, void** ppvObject)
{
    if (ppvObject == nullptr)
        return E_POINTER;

    *ppvObject = nullptr;

    LOG_TRACE("Caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));

    struct QueryScope
    {
        explicit QueryScope(void* caller) { queryCaller = caller; }
        ~QueryScope() { queryCaller = nullptr; }
    } scope(_ReturnAddress());

    if (riid == __uuidof(IDXGISwapChain))
    {
        AddRef();
        *ppvObject = (IDXGISwapChain*) this;
        return S_OK;
    }
    else if (riid == __uuidof(IDXGISwapChain1))
    {
        if (_real1)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain1*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(IDXGISwapChain2))
    {
        if (_real2)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain2*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(IDXGISwapChain3))
    {
        if (_real3)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain3*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(IDXGISwapChain4))
    {
        if (_real4)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain4*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(WrappedIDXGISwapChain4))
    {
        AddRef();
        *ppvObject = this;
        return S_OK;
    }
    else if (riid == __uuidof(IUnknown))
    {
        AddRef();
        *ppvObject = (IUnknown*) this;
        return S_OK;
    }
    else if (riid == __uuidof(IDXGIObject))
    {
        AddRef();
        *ppvObject = (IDXGIObject*) this;
        return S_OK;
    }
    else if (riid == __uuidof(IDXGIDeviceSubObject))
    {
        AddRef();
        *ppvObject = (IDXGIDeviceSubObject*) this;
        return S_OK;
    }
    else if (XeFGInputs::IsXeFGSwapChainIID(riid))
    {
        // Only checked for, never called
        AddRef();
        *ppvObject = this;
        return S_OK;
    }

    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE WrappedIDXGISwapChain4::AddRef()
{
    ULONG count = InterlockedIncrement(&_refcount);
    CountReference(queryCaller != nullptr ? queryCaller : _ReturnAddress(), 1);
    LOG_TRACE("Count: {}, caller: {}", count, Util::WhoIsTheCaller(_ReturnAddress()));
    return count;
}

ULONG STDMETHODCALLTYPE WrappedIDXGISwapChain4::Release()
{
    // Before the count changes, another thread's release can delete it afterwards
    CountReference(_ReturnAddress(), -1);

    ULONG ret = InterlockedDecrement(&_refcount);

    LOG_TRACE("Count: {}, caller: {}", ret, Util::WhoIsTheCaller(_ReturnAddress()));

    if (ret == 0)
    {
        {
            std::scoped_lock lock(wrappersMutex);
            std::erase(wrappers, this);
        }

        FreeReal();
        delete this;
    }

    return ret;
}

// Once, a retired wrapper's last release comes when the next FG output is starting or running already
void WrappedIDXGISwapChain4::FreeReal()
{
#ifdef USE_LOCAL_MUTEX
    OwnedLockGuard lock(_localMutex, 999);
#endif

    if (_owner == nullptr)
        return;

    const bool isCurrent = IsCurrentSwapchain(this);

    // Menu's last command list can still be running
    if (HasMenu(this, _handle))
    {
        WaitForGPUIdle(_device);
        MenuOverlayDx::CleanupRenderTarget(true, _handle);
    }

    if (State::Instance().currentSwapchain == this)
        State::Instance().currentSwapchain = nullptr;

    if (State::Instance().currentWrappedSwapchain == this)
        State::Instance().currentWrappedSwapchain = nullptr;

    if (State::Instance().currentRealSwapchain == _real)
        State::Instance().currentRealSwapchain = nullptr;

    if (isCurrent && State::Instance().currentCommandQueue == _device)
        State::Instance().currentCommandQueue = nullptr;

    if (isCurrent)
        State::Instance().SetSCBuffers({});

    auto fg = State::Instance().currentFG;
    if (isCurrent && fg != nullptr && fg->Mutex.getOwner() != 1 && fg->SwapchainContext() != nullptr)
    {
        fg->Deactivate();
        fg->ReleaseSwapchain(_handle);

        if (State::Instance().currentFGSwapchain != nullptr)
            State::Instance().currentFGSwapchain = nullptr;
    }

    _real = &retiredSwapChain;
    _real1 = &retiredSwapChain;
    _real2 = &retiredSwapChain;
    _real3 = &retiredSwapChain;
    _real4 = &retiredSwapChain;

    _device = nullptr;

    auto refCount = std::exchange(_owner, nullptr)->Release();

    LOG_DEBUG("Owner released, refCount: {}", refCount);
}

int WrappedIDXGISwapChain4::RetireAll(HWND hwnd)
{
    std::vector<WrappedIDXGISwapChain4*> held;

    {
        std::scoped_lock lock(wrappersMutex);

        for (auto wrapper : wrappers)
        {
            if (wrapper->_handle != hwnd || wrapper->_owner == nullptr)
                continue;

            // From 0 it's on its way out on another thread, that waits for this lock
            if (InterlockedIncrement(&wrapper->_refcount) > 1)
                held.push_back(wrapper);
            else
                InterlockedDecrement(&wrapper->_refcount);
        }
    }

    for (auto wrapper : held)
    {
        LOG_WARN("Swapchain {} is still held, freed without its holder. References: {}, by caller after the first: {}",
                 wrapper->_id, wrapper->_refcount - 1, wrapper->DescribeHolders());

        wrapper->FreeReal();
        wrapper->CountReference(_ReturnAddress(), 1);
        wrapper->Release();
    }

    return (int) held.size();
}

void WrappedIDXGISwapChain4::CountReference(void* caller, LONG change)
{
    for (auto& entry : _callers)
    {
        void* expected = nullptr;

        if (entry.address == caller || entry.address.compare_exchange_strong(expected, caller) || expected == caller)
        {
            entry.references += change;
            return;
        }
    }
}

std::string WrappedIDXGISwapChain4::DescribeHolders() const
{
    std::map<std::string, LONG> modules;

    for (auto& entry : _callers)
    {
        if (entry.address != nullptr)
            modules[Util::WhoIsTheCaller(entry.address)] += entry.references;
    }

    std::string text;

    for (auto& [name, references] : modules)
        text += std::format("{}{} {:+}", text.empty() ? "" : ", ", name, references);

    return text;
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return _real->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return _real->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return _real->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetParent(REFIID riid, void** ppParent)
{
    auto result = _real->GetParent(riid, ppParent);

    if (result == S_OK && Config::Instance()->DxgiFactoryWrapping.value_or_default())
        WrappedIDXGIFactory7::WrapParent(riid, ppParent, _ReturnAddress());

    return result;
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetDevice(REFIID riid, void** ppDevice)
{
    return _real->GetDevice(riid, ppDevice);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::Present(UINT SyncInterval, UINT Flags)
{
    if (_real == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    if (_owner == nullptr)
        return DXGI_ERROR_INVALID_CALL;

#ifdef USE_LOCAL_MUTEX
    OwnedLockGuard lock(_localMutex, 4);
#endif

    HRESULT result;

    if ((Flags & DXGI_PRESENT_TEST) == 0)
    {
        auto isCurrent = IsCurrentSwapchain(this) || State::Instance().currentSwapchain == nullptr;
        result = LocalPresent(_real, SyncInterval, Flags, nullptr, _device, _handle, _uwp, isCurrent);

        // When Reflex can't be used to limit, sleep in present
        // DXVK's DXGI presents through Vulkan where the limiter already sleeps
        if (isCurrent && !State::Instance().reflexLimitsFps && State::Instance().activeFgOutput == FGOutput::NoFG &&
            !IdentifyGpu::getPrimaryGpu().dxgiIsDxvk && !InputCommon::can_limit_fps())
            FrameLimit::sleep(false);
    }
    else
    {
        result = _real->Present(SyncInterval, Flags);
    }

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    auto result = _real->GetBuffer(Buffer, riid, ppSurface);
    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    LOG_DEBUG("Fullscreen: {}, pTarget: {:X}, Caller: {}", Fullscreen, (size_t) pTarget,
              Util::WhoIsTheCaller(_ReturnAddress()));

    HRESULT result = S_OK;

    // Unlock the locked FG, currentFG can change meanwhile
    auto lockedFG = State::Instance().currentFG;
    bool ffxLock = false;

    {
        if (Config::Instance()->FGUseMutexForSwapchain.value_or_default())
        {

            if (lockedFG != nullptr && lockedFG->IsActive() && !lockedFG->IsPaused() &&
                lockedFG->Mutex.getOwner() != 3 && !lockedFG->Mutex.isLockedByThisThread())
            {
                LOG_TRACE("Waiting ffxMutex 7, current: {}", lockedFG->Mutex.getOwner());
                lockedFG->Mutex.lock(7);
                ffxLock = true;
                LOG_TRACE("Accuired ffxMutex: {}", lockedFG->Mutex.getOwner());
            }
            else
            {
                LOG_TRACE("Skipping ffxMutex, owner is already 3");
            }
        }

        result = _real->SetFullscreenState(Fullscreen, pTarget);

        if (result == S_OK && IsCurrentSwapchain(this))
            State::Instance().realExclusiveFullscreen = Fullscreen;

        if (FAILED(result))
            LOG_ERROR("result: {:X}", (UINT) result);
        else
            LOG_DEBUG("result: {:X}", result);
    }

    if (ffxLock)
    {
        LOG_TRACE("Releasing ffxMutex: {}", lockedFG->Mutex.getOwner());
        lockedFG->Mutex.unlockThis(7);
    }

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    return _real->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) { return _real->GetDesc(pDesc); }

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height,
                                                                DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    LOG_DEBUG("");

    if (_owner == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    // Owner 7 is a mode switch waiting for the window to handle this resize
    // Unlock the locked FG, currentFG can change meanwhile
    auto lockedFG = State::Instance().currentFG;
    bool ffxLock = false;
    if (lockedFG != nullptr && Config::Instance()->FGUseMutexForSwapchain.value_or_default() &&
        !(lockedFG->Mutex.getOwner() == 7 && InSendMessage()) && !lockedFG->Mutex.isLockedByThisThread())
    {
        LOG_TRACE("Waiting ffxMutex 3, current: {}", lockedFG->Mutex.getOwner());
        lockedFG->Mutex.lock(3);
        ffxLock = true;
        LOG_TRACE("Accuired ffxMutex: {}", lockedFG->Mutex.getOwner());
    }

    HRESULT result;
    DXGI_SWAP_CHAIN_DESC desc {};
    _real->GetDesc(&desc);

    // Menu's last command list can still be running
    WaitForGPUIdle(_device);

    if (IsCurrentSwapchain(this))
    {
        if (Config::Instance()->IsFGEnabled())
        {
            State::Instance().fgResetCapturedResources = true;
            State::Instance().fgOnlyUseCapturedResources = false;
            State::Instance().fgChanged = true;
        }

        State::Instance().scChanged = true;
    }

    if (HasMenu(this, _handle))
        MenuOverlayDx::CleanupRenderTarget(true, _handle);

    // V-Sync override creates flip model with ALLOW_TEARING, game's resize params must follow it
    if (Config::Instance()->OverrideVsync.value_or_default())
    {
        DXGI_SWAP_CHAIN_DESC scDesc {};
        if (_real->GetDesc(&scDesc) == S_OK)
        {
            LOG_DEBUG("Overriding flags");

            // ALLOW_TEARING can't change on resize
            SwapChainFlags = (SwapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) |
                             (scDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);

            // Flip model needs 2 buffers, 0 keeps the current count
            if (BufferCount == 1 && (scDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                                     scDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL))
            {
                BufferCount = 2;
            }
        }
    }

    if (IsCurrentSwapchain(this))
        State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;

    LOG_DEBUG("BufferCount: {0}, Width: {1}, Height: {2}, NewFormat: {3}, SwapChainFlags: {4:X}", BufferCount, Width,
              Height, (UINT) NewFormat, SwapChainFlags);

#ifdef DXGI_DEBUG_ENABLED
    ReportDXGILiveObjects();

#ifdef ENABLE_DEBUG_LAYER_DX12
    ReportD3D12LiveObjects(State::Instance().currentD3D12Device);
#endif
#endif

    if (IsCurrentSwapchain(this))
        ForceHDRFormat(_device, NewFormat);

    if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
    {
        ScopedSkipHeapCapture skipHeapCapture {};

        _lastFlags = SwapChainFlags;
        result = _real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }
    else
    {
        _lastFlags = SwapChainFlags;
        result = _real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    // Game recreates its views before the next present, resource tracking filters them by swapchain size
    if (SUCCEEDED(result) && IsCurrentSwapchain(this) &&
        _real->GetDesc(&State::Instance().currentSwapchainDesc) != S_OK)
        LOG_WARN("Can't get swapchain desc!");

    if (SUCCEEDED(result) && IsCurrentSwapchain(this))
        Lfx2Device::swapchain_changed();

    if (result == DXGI_ERROR_DEVICE_REMOVED && State::Instance().currentD3D12Device != nullptr)
        Util::GetDeviceRemovedReason(State::Instance().currentD3D12Device);

#ifdef DXGI_DEBUG_ENABLED
    if (result != S_OK)
        ReadDxgiInfoQueue();
#endif

    if (SUCCEEDED(result) && State::Instance().currentFeature == nullptr)
    {
        State::Instance().screenWidth = static_cast<float>(Width);
        State::Instance().screenHeight = static_cast<float>(Height);
        State::Instance().lastMipBias = 100.0f;
        State::Instance().lastMipBiasMax = -100.0f;
    }

    // Crude implementation of EndlesslyFlowering's AutoHDR-ReShade
    // https://github.com/EndlesslyFlowering/AutoHDR-ReShade
    if (SUCCEEDED(result) && UseForceHDR() && IsGameOutput(this, _handle))
        SetForcedHDRColorSpace(_real3);

    if (SUCCEEDED(result) && UseForceHDR() && IsCurrentSwapchain(this))
        UpdateSCBuffers(_real, _real1, BufferCount);

    LOG_DEBUG("result: {0:X}", (UINT) result);

    if (ffxLock)
    {
        LOG_TRACE("Releasing ffxMutex: {}", lockedFG->Mutex.getOwner());
        lockedFG->Mutex.unlockThis(3);
    }

    CheckForHdrOutput();

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    return _real->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return _real->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return _real->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetLastPresentCount(UINT* pLastPresentCount)
{
    return _real->GetLastPresentCount(pLastPresentCount);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    return _real1->GetDesc1(pDesc);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    return _real1->GetFullscreenDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetHwnd(HWND* pHwnd) { return _real1->GetHwnd(pHwnd); }

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return _real1->GetCoreWindow(refiid, ppUnk);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::Present1(UINT SyncInterval, UINT Flags,
                                                           const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    if (_real1 == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    if (_owner == nullptr)
        return DXGI_ERROR_INVALID_CALL;

#ifdef USE_LOCAL_MUTEX
    OwnedLockGuard lock(_localMutex, 5);
#endif

    HRESULT result;

    if ((Flags & DXGI_PRESENT_TEST) == 0)
    {
        auto isCurrent = IsCurrentSwapchain(this) || State::Instance().currentSwapchain == nullptr;
        result = LocalPresent(_real1, SyncInterval, Flags, pPresentParameters, _device, _handle, _uwp, isCurrent);

        // When Reflex can't be used to limit, sleep in present
        // DXVK's DXGI presents through Vulkan where the limiter already sleeps
        if (isCurrent && !State::Instance().reflexLimitsFps && State::Instance().activeFgOutput == FGOutput::NoFG &&
            !IdentifyGpu::getPrimaryGpu().dxgiIsDxvk && !InputCommon::can_limit_fps())
            FrameLimit::sleep(false);
    }
    else
    {
        result = _real1->Present1(SyncInterval, Flags, pPresentParameters);
    }

    return result;
}

BOOL STDMETHODCALLTYPE WrappedIDXGISwapChain4::IsTemporaryMonoSupported(void)
{
    return _real1->IsTemporaryMonoSupported();
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return _real1->GetRestrictToOutput(ppRestrictToOutput);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return _real1->SetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return _real1->GetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return _real1->SetRotation(Rotation);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return _real1->GetRotation(pRotation);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetSourceSize(UINT Width, UINT Height)
{
    return _real2->SetSourceSize(Width, Height);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return _real2->GetSourceSize(pWidth, pHeight);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetMaximumFrameLatency(UINT MaxLatency)
{
    return _real2->SetMaximumFrameLatency(MaxLatency);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    return _real2->GetMaximumFrameLatency(pMaxLatency);
}

HANDLE STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFrameLatencyWaitableObject(void)
{
    return _real2->GetFrameLatencyWaitableObject();
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2->SetMatrixTransform(pMatrix);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2->GetMatrixTransform(pMatrix);
}

UINT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetCurrentBackBufferIndex(void)
{
    auto index = _real3->GetCurrentBackBufferIndex();
    // LOG_TRACE("index: {}", index);
    return index;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                                         UINT* pColorSpaceSupport)
{
    return _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    auto result = _real3->SetColorSpace1(ColorSpace);

    if (SUCCEEDED(result) && IsGameOutput(this, _handle))
    {
        UpdateOutputColorSpace(ColorSpace);

        CheckForHdrOutput();

        LOG_INFO("Output HDR Active: {}", State::Instance().hdrOutputActive);

        MenuOverlayDx::ApplyThemeStyle();
    }

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height,
                                                                 DXGI_FORMAT Format, UINT SwapChainFlags,
                                                                 const UINT* pCreationNodeMask,
                                                                 IUnknown* const* ppPresentQueue)
{
    LOG_DEBUG("");

    if (_owner == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    // Owner 7 is a mode switch waiting for the window to handle this resize
    // Unlock the locked FG, currentFG can change meanwhile
    auto lockedFG = State::Instance().currentFG;
    bool ffxLock = false;
    if (lockedFG != nullptr && Config::Instance()->FGUseMutexForSwapchain.value_or_default() &&
        !(lockedFG->Mutex.getOwner() == 7 && InSendMessage()) && !lockedFG->Mutex.isLockedByThisThread())
    {
        LOG_TRACE("Waiting ffxMutex 3, current: {}", lockedFG->Mutex.getOwner());
        lockedFG->Mutex.lock(3);
        ffxLock = true;
        LOG_TRACE("Accuired ffxMutex: {}", lockedFG->Mutex.getOwner());
    }

    // Menu's last command list can still be running
    WaitForGPUIdle(_device);

    HRESULT result = E_FAIL;
    DXGI_SWAP_CHAIN_DESC desc {};
    _real->GetDesc(&desc);

    if (IsCurrentSwapchain(this))
    {
        if (Config::Instance()->IsFGEnabled())
        {
            State::Instance().fgResetCapturedResources = true;
            State::Instance().fgOnlyUseCapturedResources = false;
            State::Instance().fgChanged = true;
        }

        State::Instance().scChanged = true;
    }

    if (HasMenu(this, _handle))
        MenuOverlayDx::CleanupRenderTarget(true, _handle);

    // V-Sync override creates flip model with ALLOW_TEARING, game's resize params must follow it
    if (Config::Instance()->OverrideVsync.value_or_default())
    {
        DXGI_SWAP_CHAIN_DESC scDesc {};
        if (_real->GetDesc(&scDesc) == S_OK)
        {
            LOG_DEBUG("Overriding flags");

            // ALLOW_TEARING can't change on resize
            SwapChainFlags = (SwapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) |
                             (scDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);

            // Flip model needs 2 buffers, 0 keeps the current count
            if (BufferCount == 1 && (scDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                                     scDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL))
            {
                BufferCount = 2;
            }
        }
    }

    if (IsCurrentSwapchain(this))
        State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;

    LOG_DEBUG("BufferCount: {}, Width: {}, Height: {}, NewFormat: {}, SwapChainFlags: {:X}", BufferCount, Width, Height,
              (UINT) Format, SwapChainFlags);

    if (IsCurrentSwapchain(this))
        ForceHDRFormat(_device, Format);

    bool skResized = false;

    // Release swapchain backbuffers to prevent errors when resizing
    const bool isUsingOptiFgFeature =
        State::Instance().activeFgOutput == FGOutput::FSRFG || State::Instance().activeFgOutput == FGOutput::XeFG;

    if (isUsingOptiFgFeature && State::Instance().currentFG != nullptr)
    {
        IDXGISwapChain* skSC = nullptr;
        if (_real->QueryInterface(IID_IUnwrappedDXGISwapChain, (void**) &skSC) == S_OK && skSC != nullptr)
        {
            skSC->Release();
            skResized = true;
            LOG_DEBUG(
                "Found SK swapchain, skip releasing backbuffersand using ResizeBuffers instead of ResizeBuffers1");

#ifdef DXGI_DEBUG_ENABLED
            ReportDXGILiveObjects();

#ifdef ENABLE_DEBUG_LAYER_DX12
            ReportD3D12LiveObjects(State::Instance().currentD3D12Device);
#endif
#endif

            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
            {
                ScopedSkipHeapCapture skipHeapCapture {};

                _lastFlags = SwapChainFlags;
                result = _real3->ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
            }
            else
            {
                _lastFlags = SwapChainFlags;
                result = _real3->ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

#ifdef DXGI_DEBUG_ENABLED
    ReportDXGILiveObjects();

#ifdef ENABLE_DEBUG_LAYER_DX12
    ReportD3D12LiveObjects(State::Instance().currentD3D12Device);
#endif
#endif

    if (skResized)
    {
        LOG_DEBUG("Resized with ResizeBuffers, result: {:X}", (UINT) result);
    }
    else if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
    {
        ScopedSkipHeapCapture skipHeapCapture {};

        _lastFlags = SwapChainFlags;
        result = _real3->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                        ppPresentQueue);
    }
    else
    {
        _lastFlags = SwapChainFlags;
        result = _real3->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                        ppPresentQueue);
    }

    // Present queue only changes with a successful ResizeBuffers1, SK path resizes without it
    if (SUCCEEDED(result) && !skResized && ppPresentQueue != nullptr && *ppPresentQueue != nullptr)
    {
        // Unwrapped like on creation, Release matches currentCommandQueue with it
        IUnknown* realQueue = nullptr;
        if (!Util::CheckForRealObject(__FUNCTION__, *ppPresentQueue, &realQueue))
            realQueue = *ppPresentQueue;

        _device = realQueue;

        if (IsCurrentSwapchain(this))
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) realQueue;
    }

    // Game recreates its views before the next present, resource tracking filters them by swapchain size
    if (SUCCEEDED(result) && IsCurrentSwapchain(this) &&
        _real->GetDesc(&State::Instance().currentSwapchainDesc) != S_OK)
        LOG_WARN("Can't get swapchain desc!");

    if (SUCCEEDED(result) && IsCurrentSwapchain(this))
        Lfx2Device::swapchain_changed();

    if (result == DXGI_ERROR_DEVICE_REMOVED && State::Instance().currentD3D12Device != nullptr)
        Util::GetDeviceRemovedReason(State::Instance().currentD3D12Device);

#ifdef DXGI_DEBUG_ENABLED
    if (result != S_OK)
        ReadDxgiInfoQueue();
#endif

    if (SUCCEEDED(result) && State::Instance().currentFeature == nullptr)
    {
        State::Instance().screenWidth = static_cast<float>(Width);
        State::Instance().screenHeight = static_cast<float>(Height);
        State::Instance().lastMipBias = 100.0f;
        State::Instance().lastMipBiasMax = -100.0f;
    }

    // Crude implementation of EndlesslyFlowering's AutoHDR-ReShade
    // https://github.com/EndlesslyFlowering/AutoHDR-ReShade
    if (SUCCEEDED(result) && UseForceHDR() && IsGameOutput(this, _handle))
        SetForcedHDRColorSpace(_real3);

    if (SUCCEEDED(result) && UseForceHDR() && IsCurrentSwapchain(this))
        UpdateSCBuffers(_real, _real1, BufferCount);

    LOG_DEBUG("result: {0:X}", (UINT) result);

    if (ffxLock)
    {
        LOG_TRACE("Releasing ffxMutex: {}", lockedFG->Mutex.getOwner());
        lockedFG->Mutex.unlockThis(3);
    }

    CheckForHdrOutput();

    return result;
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size,
                                                                 void* pMetaData)
{
    return _real4->SetHDRMetaData(Type, Size, pMetaData);
}
