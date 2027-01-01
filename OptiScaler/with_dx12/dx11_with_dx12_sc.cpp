#include "pch.h"
#include "dx11_with_dx12_sc.h"

#include <with_dx12/with_dx12.h>
#include <with_dx12/dx11_with_dx12_sync.h>

#include <hooks/FG_Hooks.h>
#include <hooks/DxgiFactory_Hooks.h>
#include <menu/menu_overlay_dx.h>
#include <wrapped/wrapped_factory.h>

#include <hudfix/Hudfix_Dx11.h>
#include <inputs/FG/Plugin_Inputs.h>
#include <upscalers/UpscalerInstances.h>
#include <resource_tracking/ResTrack_dx11.h>
#include <shaders/Shader_Common.h>

#include <Util.h>
#include <Config.h>
#include <misc/IdentifyGpu.h>
#include <misc/DeferredRelease.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#pragma intrinsic(_ReturnAddress)

static int scCount = 0;

namespace
{
template <typename T> void SafeRelease(T*& value)
{
    if (value != nullptr)
    {
        value->Release();
        value = nullptr;
    }
}

void SafeCloseHandle(HANDLE& value)
{
    if (value != nullptr)
    {
        CloseHandle(value);
        value = nullptr;
    }
}

// The convert pass, where a plain copy can't take the game's frame to the FG swapchain:
// - the game's scRGB (linear, BT.709 primaries, 1.0 = 80 nits) as HDR10 (BT.2020 primaries, ST.2084 curve over
//   0 to 10000 nits), for the FG swapchain's R10G10B10A2 buffers in DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
// - the game's frame stretched over a FG swapchain that keeps the window's size (OptiFgOption_OutputAtWindow).
// The target's declaration goes first (kUnormTarget or kFloatTarget, by the FG swapchain's format).
constexpr char kUnormTarget[] = "RWTexture2D<unorm float4> target : register(u0);\n";
constexpr char kFloatTarget[] = "RWTexture2D<float4> target : register(u0);\n";
constexpr char kConvertShader[] = R"(
Texture2D<float4> scene : register(t0);
SamplerState linearClamp : register(s0);

cbuffer Convert : register(b0)
{
    float2 invTarget; // one target pixel in the scene's uv
    uint encodeHdr10;
    uint stretch;
};

float3 Hdr10(float3 bt709)
{
    const float3x3 toBt2020 = { 0.6274040, 0.3292820, 0.0433136,
                                0.0690970, 0.9195400, 0.0113612,
                                0.0163916, 0.0880132, 0.8955950 };
    const float3 nits = max(mul(toBt2020, bt709) * 80.0, 0.0);

    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    const float3 y = pow(saturate(nits / 10000.0), m1);

    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    target.GetDimensions(width, height);

    if (id.x >= width || id.y >= height)
        return;

    float4 color = stretch != 0 ? scene.SampleLevel(linearClamp, (float2(id.xy) + 0.5) * invTarget, 0)
                                : scene.Load(int3(id.xy, 0));

    if (encodeHdr10 != 0)
        color = float4(Hdr10(color.rgb), 1.0);

    target[id.xy] = color;
}
)";

struct ConvertConstants
{
    float invTargetX;
    float invTargetY;
    UINT encodeHdr10;
    UINT stretch;
};

// A shader reads an sRGB backbuffer's copy through a UNORM view (the bytes as they are, as the plain copy takes them)
DXGI_FORMAT TypelessOf(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    default:
        return format;
    }
}

DXGI_FORMAT ReadViewOf(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return format;
    }
}

bool WaitForQueueIdle(ID3D12CommandQueue* queue, ID3D12Fence* fence, HANDLE fenceEvent, UINT64& fenceValue)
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

    if (fence->GetCompletedValue() >= waitValue)
        return true;

    result = fence->SetEventOnCompletion(waitValue, fenceEvent);
    if (FAILED(result))
    {
        LOG_ERROR("FG/present queue idle SetEventOnCompletion failed. fence {}, completed {}, result {:X}", waitValue,
                  fence->GetCompletedValue(), (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(fenceEvent, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("FG/present queue idle wait failed. fence {}, completed {}, waitResult {:X}", waitValue,
                  fence->GetCompletedValue(), waitResult);
        return false;
    }

    return true;
}

void TransitionResource(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource,
                        D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
    if (commandList == nullptr || resource == nullptr || beforeState == afterState)
        return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = beforeState;
    barrier.Transition.StateAfter = afterState;

    commandList->ResourceBarrier(1, &barrier);
}

UINT ResolveBufferCount(IDXGISwapChain* swapchain, IDXGISwapChain1* swapchain1)
{
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (swapchain != nullptr && SUCCEEDED(swapchain->GetDesc(&desc)) && desc.BufferCount > 0)
        return desc.BufferCount;

    DXGI_SWAP_CHAIN_DESC1 desc1 = {};
    if (swapchain1 != nullptr && SUCCEEDED(swapchain1->GetDesc1(&desc1)) && desc1.BufferCount > 0)
        return desc1.BufferCount;

    return 2;
}

DXGI_FORMAT ResolveBufferFormat(IDXGISwapChain* swapchain, IDXGISwapChain1* swapchain1)
{
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (swapchain != nullptr && SUCCEEDED(swapchain->GetDesc(&desc)) && desc.BufferDesc.Format != DXGI_FORMAT_UNKNOWN)
        return desc.BufferDesc.Format;

    DXGI_SWAP_CHAIN_DESC1 desc1 = {};
    if (swapchain1 != nullptr && SUCCEEDED(swapchain1->GetDesc1(&desc1)))
        return desc1.Format;

    return DXGI_FORMAT_UNKNOWN;
}

// FG swapchain is flip model, game's resize params can be for blt model
bool PrepareFGResize(IDXGISwapChain* fgSwapChain, UINT& bufferCount, DXGI_FORMAT& format, UINT& flags)
{
    if (format != DXGI_FORMAT_UNKNOWN && !DxgiFactoryHooks::PrepareDx12FlipFormat(format))
        return false;

    // 0 keeps the current count
    if (bufferCount == 1)
        bufferCount = 2;

    flags &= ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;

    // ALLOW_TEARING can't change on resize
    DXGI_SWAP_CHAIN_DESC desc {};
    if (fgSwapChain != nullptr && SUCCEEDED(fgSwapChain->GetDesc(&desc)))
        flags = (flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);

    return true;
}

// Game's flags are for its swapchain, DXGI rejects ALLOW_TEARING on a swapchain without the flag, in fullscreen or
// with a sync interval
UINT ValidPresentFlags(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags)
{
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
        return flags;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (syncInterval != 0 || swapchain == nullptr || FAILED(swapchain->GetDesc(&desc)) ||
        (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0 || !desc.Windowed)
    {
        flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    }

    return flags;
}

bool IsSame(IDXGISwapChain* swapchain, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    if (swapchain == nullptr)
        return false;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(swapchain->GetDesc(&desc)))
        return false;

    const UINT resolvedBufferCount = bufferCount != 0 ? bufferCount : desc.BufferCount;
    const UINT resolvedWidth = width != 0 ? width : desc.BufferDesc.Width;
    const UINT resolvedHeight = height != 0 ? height : desc.BufferDesc.Height;
    const DXGI_FORMAT resolvedFormat = format != DXGI_FORMAT_UNKNOWN ? format : desc.BufferDesc.Format;

    return resolvedBufferCount == desc.BufferCount && resolvedWidth == desc.BufferDesc.Width &&
           resolvedHeight == desc.BufferDesc.Height && resolvedFormat == desc.BufferDesc.Format && flags == desc.Flags;
}
} // namespace

Dx11wDx12SC::Dx11wDx12SC(IDXGISwapChain* real, IDXGISwapChain4* fgSC, ID3D11Device* pDevice, HWND hWnd, UINT flags)
    : _real(real), _fgSwapChain(fgSC), _dx11Device(pDevice), _handle(hWnd), _refcount(1)
{
    _id = ++scCount;
    _lastFlags = flags;

    if (_real != nullptr)
    {
        _real->AddRef();
        _real->QueryInterface(IID_PPV_ARGS(&_real1));
        _real->QueryInterface(IID_PPV_ARGS(&_real2));
        _real->QueryInterface(IID_PPV_ARGS(&_real3));
        _real->QueryInterface(IID_PPV_ARGS(&_real4));
    }

    if (_fgSwapChain != nullptr)
        _fgSwapChain->AddRef();

    if (_dx11Device != nullptr)
    {
        _dx11Device->AddRef();
        auto device5Result = _dx11Device->QueryInterface(IID_PPV_ARGS(&_dx11Device5));
        if (FAILED(device5Result))
            LOG_WARN("ID3D11Device5 unavailable: {:X}", (UINT) device5Result);

        _dx11Device->GetImmediateContext(&_dx11Context);
        if (_dx11Context != nullptr)
        {
            auto context4Result = _dx11Context->QueryInterface(IID_PPV_ARGS(&_dx11Context4));
            if (FAILED(context4Result))
                LOG_WARN("ID3D11DeviceContext4 unavailable: {:X}", (UINT) context4Result);
        }
    }

    if (_dx11Device != nullptr && State::Instance().activeFgInput == FGInput::Upscaler &&
        !Config::Instance()->FGDisableHUDFix.value_or_default())
    {
        ResTrack_Dx11::HookDevice(_dx11Device);
    }

    if (WithDx12::PrepareD3D12ForD3D11(_dx11Device, D3D_FEATURE_LEVEL_11_0))
    {
        _dx12Device = WithDx12::GetD3D12Device();
        _dx12CommandQueue = WithDx12::GetD3D12CommandQueue();
    }
    else
    {
        LOG_ERROR("failed to resolve D3D12 device/queue");
    }

    State::Instance().swapchainInteropApi = SwapchainInteropApi::Dx11wDx12;

    // The DX12 swapchain presenting under this one isn't the current swapchain, its present doesn't set the api
    State::Instance().swapchainApi = DX12;

    _RefreshCachedSwapchainDesc();

    // HDR10 from the first frame, the game sets its colour space later
    if (_ConvertsToHdr10())
        _fgColorSpaceDirty = true;

    LOG_INFO("Dx11wDx12SC {} created, real: {:X}, fg: {:X}, dx11: {:X}, dx12: {:X}, queue: {:X}, formats: {} -> {}",
             _id, (UINT64) _real, (UINT64) _fgSwapChain, (UINT64) _dx11Device, (UINT64) _dx12Device,
             (UINT64) _dx12CommandQueue, (UINT) _bufferFormat, (UINT) _fgBufferFormat);
}

Dx11wDx12SC::~Dx11wDx12SC()
{
    MenuOverlayDx::CleanupRenderTarget(true, _handle);
    _ReleaseInteropObjects();
    SafeRelease(_hdr10Shader);
    SafeRelease(_floatShader);
    SafeRelease(_convertConstants);
    SafeRelease(_convertSampler);

    SafeRelease(_real4);
    SafeRelease(_real3);
    SafeRelease(_real2);
    SafeRelease(_real1);
    SafeRelease(_fgSwapChain);
    SafeRelease(_real);
    SafeRelease(_dx11Context4);
    SafeRelease(_dx11Context);
    SafeRelease(_dx11Device5);
    SafeRelease(_dx11Device);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::QueryInterface(REFIID riid, void** ppvObject)
{
    LOG_TRACE("Caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));

    if (ppvObject == nullptr)
        return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain))
    {
        AddRef();
        *ppvObject = static_cast<IDXGISwapChain*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain1))
    {
        if (_real1 == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain1*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain2))
    {
        if (_real2 == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain2*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain3))
    {
        if (_real3 == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain3*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain4))
    {
        if (_real4 == nullptr && _fgSwapChain == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain4*>(this);
        return S_OK;
    }

    if (riid == __uuidof(Dx11wDx12SC))
    {
        AddRef();
        *ppvObject = this;
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE Dx11wDx12SC::AddRef()
{
    auto count = InterlockedIncrement(&_refcount);
    LOG_TRACE("Count: {}, caller: {}", count, Util::WhoIsTheCaller(_ReturnAddress()));
    return count;
}

ULONG STDMETHODCALLTYPE Dx11wDx12SC::Release()
{
    ULONG ret = InterlockedDecrement(&_refcount);

    LOG_TRACE("Count: {}, caller: {}", ret, Util::WhoIsTheCaller(_ReturnAddress()));

    if (ret == 0)
    {
        if (State::Instance().currentSwapchain == this)
            State::Instance().currentSwapchain = nullptr;

        if (State::Instance().currentWrappedSwapchain == this)
            State::Instance().currentWrappedSwapchain = nullptr;

        if (State::Instance().currentRealSwapchain == _real)
            State::Instance().currentRealSwapchain = nullptr;

        FGHooks::ClearDx12InteropPresentSC(_fgSwapChain);

        if (State::Instance().currentFGSwapchain == _fgSwapChain)
            State::Instance().currentFGSwapchain = nullptr;

        if (State::Instance().currentD3D11Device == _dx11Device)
            State::Instance().currentD3D11Device = nullptr;

        State::Instance().swapchainInteropApi = SwapchainInteropApi::None;

        // XeFG destroys its swapchain context only when no reference to its swapchain is left
        // (XEFG_SWAPCHAIN_RESULT_ERROR_POINTER_STILL_IN_USE otherwise), so the copies into its backbuffers
        // finish and our reference goes before the FG releases its swapchain context
        _WaitForCopyQueueIdle();
        SafeRelease(_fgSwapChain);

        auto fg = State::Instance().currentFG;
        if (fg != nullptr && fg->Mutex.getOwner() != 1 && fg->SwapchainContext() != nullptr)
        {
            fg->Deactivate();
            fg->ReleaseSwapchain(_handle);
        }

        ResTrack_Dx11::OnDeviceReleased(_dx11Device);

        delete this;
    }

    return ret;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return _real != nullptr ? _real->SetPrivateData(Name, DataSize, pData) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return _real != nullptr ? _real->SetPrivateDataInterface(Name, pUnknown) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return _real != nullptr ? _real->GetPrivateData(Name, pDataSize, pData) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetParent(REFIID riid, void** ppParent)
{
    if (_real == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    auto result = _real->GetParent(riid, ppParent);

    if (result == S_OK && Config::Instance()->DxgiFactoryWrapping.value_or_default())
        WrappedIDXGIFactory7::WrapParent(riid, ppParent, _ReturnAddress());

    return result;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetDevice(REFIID riid, void** ppDevice)
{
    return _real != nullptr ? _real->GetDevice(riid, ppDevice) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::Present(UINT SyncInterval, UINT Flags)
{
    if (_real == nullptr || _fgSwapChain == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    if (_fg == nullptr)
        _fg = State::Instance().currentFG;

    // Occlusion test belongs to the game window's swapchain, the real one is on a hidden window
    if ((Flags & DXGI_PRESENT_TEST) != 0)
        return _fgSwapChain->Present(SyncInterval, ValidPresentFlags(_fgSwapChain, SyncInterval, Flags));

    // The plugin FG input finishes its D3D11 work for the frame, before the copy below
    if (State::Instance().currentSwapchain == this)
        PluginInputs::FrameEnd();

    if (_fgColorSpaceDirty)
    {
        _fgColorSpaceDirty = false;

        if (const auto fgColorSpace = _FgColorSpace(); fgColorSpace.has_value())
        {
            auto csResult = _fgSwapChain->SetColorSpace1(fgColorSpace.value());
            LOG_DEBUG("Re-applied {} to FG swapchain: {:X}", (UINT) fgColorSpace.value(), (UINT) csResult);
        }
    }

    // The FG library's swapchain isn't the current one, game's frames are counted here
    if (State::Instance().currentSwapchain == this)
        State::Instance().frameCount++;

    const bool dx11HudfixPresent = Config::Instance()->FGHUDFix.value_or_default() &&
                                   State::Instance().activeFgInput == FGInput::Upscaler &&
                                   State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;
    if (dx11HudfixPresent)
    {
        ResTrack_Dx11::ClearPossibleHudless();
        Hudfix_Dx11::PresentStart();
    }

    if (State::Instance().activeFgInput == FGInput::Upscaler && State::Instance().currentSwapchain == this)
        Hudfix_Dx11::PublishGameHudless(Dx11WithDx12::GetD3D11DeviceContext());

    // The device is fine when the interop copy fails, keep presenting the FG swapchain
    bool frameCopied = _InitInteropObjects();
    UINT dx11Index = 0;

    if (frameCopied)
    {
        dx11Index = _GetDx11BackBufferIndexForPresent();

        frameCopied = _RequestSharedBackBuffer(dx11Index) && _WaitForCopyAllocator(_currentFakeIndex) &&
                      _CopyDx11BackBufferToShared(dx11Index) && _WaitDx11ThenDx12() &&
                      _CopyDx11SharedToDx12FGBackBuffer(dx11Index) && _WaitForInteropCopyOnPresentQueue();
    }

    if (!frameCopied)
        LOG_ERROR("Interop copy failed, presenting without the new frame");

    const bool fgHookedPresenter =
        State::Instance().currentFGSwapchain == _fgSwapChain && !FGHooks::IsDx12InteropPresentSC(_fgSwapChain);

    // Has to be on the game's thread, FG's present thread can't use the immediate context.
    // Native D3D12 upscalers can also run on an interop swapchain, they aren't read with the context.
    // The plugin FG input's is one, it runs on the FG queue
    if (_dx11Context != nullptr)
        UpscalerInstances::ReadGpuTimes(PluginInputs::Queue(), _dx11Context);

    // The game-facing DX11 swapchain is never presented in this wrapper.
    // For a plain external DX12 presenter, draw Opti's overlay here.
    // For a real FG swapchain, FGHooks::FGPresent/LocalPresent owns overlay/present-side work;
    // drawing it here would double-enter the overlay path before the FG present hook.
    if (!fgHookedPresenter)
        MenuOverlayDx::Present(_fgSwapChain, SyncInterval, Flags, nullptr, _dx12CommandQueue, _handle, false);
    else
        LOG_TRACE("real FG presenter detected; skipping wrapper overlay path");

    LOG_DEBUG("frame {}, dx11Index {}, real3Index {}, fakeIndex {}, bufferCount {}", State::Instance().frameCount,
              dx11Index, _real3 != nullptr ? _real3->GetCurrentBackBufferIndex() : 0xFFFFFFFF, _currentFakeIndex,
              _bufferCount);

    // Some memes with Vk swapchains on Lunyx and overlays
    if (_real != nullptr && !State::Instance().isRunningOnLinux)
    {
        UINT realFlags = Flags;

        // Do not wait for it
        auto realPresentResult = _real->Present(0, realFlags);

        if (FAILED(realPresentResult))
            LOG_WARN("hidden real DX11 Present failed: {:X}", (UINT) realPresentResult);
    }

    auto result = _fgSwapChain->Present(SyncInterval, ValidPresentFlags(_fgSwapChain, SyncInterval, Flags));

    // FG presents through a wrapped swapchain, which does this. A plain external DX12 presenter isn't wrapped
    if (!fgHookedPresenter)
        DeferredRelease::Process();

    if (dx11HudfixPresent)
        Hudfix_Dx11::PresentEnd();

    if (FAILED(result))
        LOG_ERROR("fg Present failed: {:X}", (UINT) result);
    else if (frameCopied)
        _AdvanceFakeBackBufferIndex();

    return result;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    return _real != nullptr ? _real->GetBuffer(Buffer, riid, ppSurface) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    LOG_DEBUG("Dx11wDx12SC SetFullscreenState: {}, target: {:X}, caller: {}", Fullscreen, (size_t) pTarget,
              Util::WhoIsTheCaller(_ReturnAddress()));

    State::Instance().realExclusiveFullscreen = Fullscreen;

    if (_fgSwapChain != nullptr)
        return _fgSwapChain->SetFullscreenState(Fullscreen, pTarget);

    return _real != nullptr ? _real->SetFullscreenState(Fullscreen, pTarget) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetFullscreenState(pFullscreen, ppTarget);

    return _real != nullptr ? _real->GetFullscreenState(pFullscreen, ppTarget) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    if (_real == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    auto result = _real->GetDesc(pDesc);
    if (SUCCEEDED(result) && pDesc != nullptr)
    {
        pDesc->OutputWindow = _handle;

        // Real one is always windowed on its hidden window
        BOOL fullscreen = FALSE;
        if (_fgSwapChain != nullptr && SUCCEEDED(_fgSwapChain->GetFullscreenState(&fullscreen, nullptr)))
            pDesc->Windowed = !fullscreen;
    }

    return result;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                                     UINT SwapChainFlags)
{
    LOG_DEBUG("Dx11wDx12SC ResizeBuffers: count {}, size {}x{}, format {}, flags {:X}", BufferCount, Width, Height,
              (UINT) NewFormat, SwapChainFlags);

    DxgiFactoryHooks::ResolveInteropSize(_handle, Width, Height);

    UINT fgBufferCount = BufferCount;
    DXGI_FORMAT fgFormat = NewFormat;
    UINT fgFlags = SwapChainFlags;

    if (!PrepareFGResize(_fgSwapChain, fgBufferCount, fgFormat, fgFlags))
        return DXGI_ERROR_INVALID_CALL;

    // The plugin FG input may keep the FG swapchain at the window's size while the game renders smaller
    UINT fgWidth = Width;
    UINT fgHeight = Height;
    DxgiFactoryHooks::OutputAtWindow(_dx11Device, _handle, fgFormat != DXGI_FORMAT_UNKNOWN ? fgFormat : _fgBufferFormat,
                                     fgWidth, fgHeight);

    // Flip model presents fail after a fullscreen change until the buffers are resized, DXGI can change it on its own
    BOOL fgFullscreen = FALSE;
    if (_fgSwapChain != nullptr)
        _fgSwapChain->GetFullscreenState(&fgFullscreen, nullptr);

    const bool skipFgResize = fgFullscreen == _fgResizedFullscreen &&
                              IsSame(_fgSwapChain, fgBufferCount, fgWidth, fgHeight, fgFormat, fgFlags);
    const bool synchronizeXeFGPresent = skipFgResize && State::Instance().activeFgOutput == FGOutput::XeFG &&
                                        State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;

    std::unique_lock<std::shared_mutex> presentResizeLock(Dx11wDx12Sync::PresentResizeMutex(), std::defer_lock);
    if (synchronizeXeFGPresent)
    {
        auto fg = State::Instance().currentFG;
        if (fg != nullptr && fg->FrameGenerationContext() != nullptr && fg->IsActive())
        {
            State::Instance().fgChanged = true;
            fg->UpdateTarget();
            fg->Deactivate();
        }

        LOG_DEBUG("Waiting for XeFG native presents before equivalent ResizeBuffers");
        presentResizeLock.lock();
        LOG_DEBUG("XeFG native present barrier acquired");
    }

    if (!_WaitForCopyQueueIdle())
        LOG_WARN("continuing ResizeBuffers after copy fence wait failure");

    if (synchronizeXeFGPresent && !WaitForQueueIdle(_dx12CommandQueue, _copyFence, _copyFenceEvent, _copyFenceValue))
    {
        LOG_WARN("continuing ResizeBuffers after FG/present queue wait failure");
    }

    MenuOverlayDx::CleanupRenderTarget(true, _handle);
    _ReleaseInteropBackBuffers();

    HRESULT realResult = _real != nullptr ? _real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags)
                                          : DXGI_ERROR_DEVICE_REMOVED;

    HRESULT fgResult = DXGI_ERROR_DEVICE_REMOVED;
    if (SUCCEEDED(realResult) && _fgSwapChain != nullptr)
    {
        if (skipFgResize)
        {
            LOG_DEBUG("Skipping FG ResizeBuffers");
            fgResult = S_OK;
        }
        else
        {
            fgResult = _fgSwapChain->ResizeBuffers(fgBufferCount, fgWidth, fgHeight, fgFormat, fgFlags);
        }
    }

    LOG_DEBUG("Dx11wDx12SC ResizeBuffers results: real {:X}, fg {:X}", (UINT) realResult, (UINT) fgResult);

    if (SUCCEEDED(realResult) && SUCCEEDED(fgResult))
    {
        _fgResizedFullscreen = fgFullscreen;
        _fgColorSpaceDirty = true;
        _RefreshCachedSwapchainDesc();
        _RefreshGlobalSwapchainDesc();

        if (Config::Instance()->IsFGEnabled())
        {
            State::Instance().fgResetCapturedResources = true;
            State::Instance().fgOnlyUseCapturedResources = false;
            State::Instance().fgChanged = true;
        }

        State::Instance().scChanged = true;
        State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

        if (State::Instance().currentFeature == nullptr)
        {
            State::Instance().screenWidth = static_cast<float>(Width);
            State::Instance().screenHeight = static_cast<float>(Height);
            State::Instance().lastMipBias = 100.0f;
            State::Instance().lastMipBiasMax = -100.0f;
        }
    }

    return FAILED(realResult) ? realResult : fgResult;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    return _fgSwapChain != nullptr
               ? _fgSwapChain->ResizeTarget(pNewTargetParameters)
               : (_real != nullptr ? _real->ResizeTarget(pNewTargetParameters) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return _fgSwapChain != nullptr
               ? _fgSwapChain->GetContainingOutput(ppOutput)
               : (_real != nullptr ? _real->GetContainingOutput(ppOutput) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return _fgSwapChain != nullptr ? _fgSwapChain->GetFrameStatistics(pStats)
                                   : (_real != nullptr ? _real->GetFrameStatistics(pStats) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetLastPresentCount(UINT* pLastPresentCount)
{
    return _fgSwapChain != nullptr
               ? _fgSwapChain->GetLastPresentCount(pLastPresentCount)
               : (_real != nullptr ? _real->GetLastPresentCount(pLastPresentCount) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    return _real1 != nullptr ? _real1->GetDesc1(pDesc) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetFullscreenDesc(pDesc);

    return _real1 != nullptr ? _real1->GetFullscreenDesc(pDesc) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetHwnd(HWND* pHwnd)
{
    if (pHwnd == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    *pHwnd = _handle;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return _real1 != nullptr ? _real1->GetCoreWindow(refiid, ppUnk) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::Present1(UINT SyncInterval, UINT Flags,
                                                const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    UNREFERENCED_PARAMETER(pPresentParameters);
    return Present(SyncInterval, Flags);
}

BOOL STDMETHODCALLTYPE Dx11wDx12SC::IsTemporaryMonoSupported(void)
{
    return _real1 != nullptr ? _real1->IsTemporaryMonoSupported() : FALSE;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return _real1 != nullptr ? _real1->GetRestrictToOutput(ppRestrictToOutput) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return _real1 != nullptr ? _real1->SetBackgroundColor(pColor) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return _real1 != nullptr ? _real1->GetBackgroundColor(pColor) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return _real1 != nullptr ? _real1->SetRotation(Rotation) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return _real1 != nullptr ? _real1->GetRotation(pRotation) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetSourceSize(UINT Width, UINT Height)
{
    return _real2 != nullptr ? _real2->SetSourceSize(Width, Height) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return _real2 != nullptr ? _real2->GetSourceSize(pWidth, pHeight) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetMaximumFrameLatency(UINT MaxLatency)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->SetMaximumFrameLatency(MaxLatency);

    return _real2 != nullptr ? _real2->SetMaximumFrameLatency(MaxLatency) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetMaximumFrameLatency(pMaxLatency);

    return _real2 != nullptr ? _real2->GetMaximumFrameLatency(pMaxLatency) : DXGI_ERROR_DEVICE_REMOVED;
}

HANDLE STDMETHODCALLTYPE Dx11wDx12SC::GetFrameLatencyWaitableObject(void)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetFrameLatencyWaitableObject();

    return _real2 != nullptr ? _real2->GetFrameLatencyWaitableObject() : nullptr;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2 != nullptr ? _real2->SetMatrixTransform(pMatrix) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2 != nullptr ? _real2->GetMatrixTransform(pMatrix) : DXGI_ERROR_DEVICE_REMOVED;
}

UINT STDMETHODCALLTYPE Dx11wDx12SC::GetCurrentBackBufferIndex(void)
{
    if (_real3 != nullptr)
        return _real3->GetCurrentBackBufferIndex();

    return _currentFakeIndex;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                              UINT* pColorSpaceSupport)
{
    // The game asks for its own FP16 buffers, the FG swapchain's are HDR10
    if (_ConvertsToHdr10() && _real3 != nullptr)
        return _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);

    if (_fgSwapChain != nullptr)
        return _fgSwapChain->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);

    return _real3 != nullptr ? _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport)
                             : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    LOG_DEBUG("Dx11wDx12SC SetColorSpace1: {}", (UINT) ColorSpace);

    if (_fgSwapChain != nullptr && _ConvertsToHdr10())
    {
        // Its scRGB frames reach the FG swapchain encoded as HDR10
        auto result = _fgSwapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        LOG_INFO("Dx11wDx12SC {} game colour space {} presented as HDR10: {:X}", _id, (UINT) ColorSpace, (UINT) result);

        if (SUCCEEDED(result))
        {
            _gameColorSpace = ColorSpace;
            _fgColorSpaceDirty = true;
        }

        return result;
    }

    if (_fgSwapChain != nullptr)
    {
        auto result = _fgSwapChain->SetColorSpace1(ColorSpace);

        if (SUCCEEDED(result))
        {
            _gameColorSpace = ColorSpace;
            _fgColorSpaceDirty = true;
        }

        return result;
    }

    return _real3 != nullptr ? _real3->SetColorSpace1(ColorSpace) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                                      UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                                      IUnknown* const* ppPresentQueue)
{
    LOG_DEBUG("Dx11wDx12SC ResizeBuffers1: count {}, size {}x{}, format {}, flags {:X}", BufferCount, Width, Height,
              (UINT) Format, SwapChainFlags);

    if (_real3 == nullptr)
        return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);

    DxgiFactoryHooks::ResolveInteropSize(_handle, Width, Height);

    UINT fgBufferCount = BufferCount;
    DXGI_FORMAT fgFormat = Format;
    UINT fgFlags = SwapChainFlags;

    if (!PrepareFGResize(_fgSwapChain, fgBufferCount, fgFormat, fgFlags))
        return DXGI_ERROR_INVALID_CALL;

    // The plugin FG input may keep the FG swapchain at the window's size while the game renders smaller
    UINT fgWidth = Width;
    UINT fgHeight = Height;
    DxgiFactoryHooks::OutputAtWindow(_dx11Device, _handle, fgFormat != DXGI_FORMAT_UNKNOWN ? fgFormat : _fgBufferFormat,
                                     fgWidth, fgHeight);

    // Flip model presents fail after a fullscreen change until the buffers are resized, DXGI can change it on its own
    BOOL fgFullscreen = FALSE;
    if (_fgSwapChain != nullptr)
        _fgSwapChain->GetFullscreenState(&fgFullscreen, nullptr);

    const bool skipFgResize = fgFullscreen == _fgResizedFullscreen &&
                              IsSame(_fgSwapChain, fgBufferCount, fgWidth, fgHeight, fgFormat, fgFlags);
    const bool synchronizeXeFGPresent = skipFgResize && State::Instance().activeFgOutput == FGOutput::XeFG &&
                                        State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;

    std::unique_lock<std::shared_mutex> presentResizeLock(Dx11wDx12Sync::PresentResizeMutex(), std::defer_lock);
    if (synchronizeXeFGPresent)
    {
        auto fg = State::Instance().currentFG;
        if (fg != nullptr && fg->FrameGenerationContext() != nullptr && fg->IsActive())
        {
            State::Instance().fgChanged = true;
            fg->UpdateTarget();
            fg->Deactivate();
        }

        LOG_DEBUG("Waiting for XeFG native presents before equivalent ResizeBuffers1");
        presentResizeLock.lock();
        LOG_DEBUG("XeFG native present barrier acquired");
    }

    if (!_WaitForCopyQueueIdle())
        LOG_WARN("continuing ResizeBuffers1 after copy fence wait failure");

    if (synchronizeXeFGPresent && !WaitForQueueIdle(_dx12CommandQueue, _copyFence, _copyFenceEvent, _copyFenceValue))
    {
        LOG_WARN("continuing ResizeBuffers1 after FG/present queue wait failure");
    }

    MenuOverlayDx::CleanupRenderTarget(true, _handle);
    _ReleaseInteropBackBuffers();

    HRESULT realResult =
        _real3->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);

    HRESULT fgResult = DXGI_ERROR_DEVICE_REMOVED;
    if (SUCCEEDED(realResult) && _fgSwapChain != nullptr)
    {
        // The game's ppPresentQueue is not valid for the DX12 FG swapchain. Use ResizeBuffers for phase 1.
        if (skipFgResize)
        {
            LOG_DEBUG("Skipping FG ResizeBuffers1");
            fgResult = S_OK;
        }
        else
        {
            fgResult = _fgSwapChain->ResizeBuffers(fgBufferCount, fgWidth, fgHeight, fgFormat, fgFlags);
        }
    }

    LOG_DEBUG("Dx11wDx12SC ResizeBuffers1 results: real {:X}, fg {:X}", (UINT) realResult, (UINT) fgResult);

    if (SUCCEEDED(realResult) && SUCCEEDED(fgResult))
    {
        _fgResizedFullscreen = fgFullscreen;
        _fgColorSpaceDirty = true;
        _RefreshCachedSwapchainDesc();
        _RefreshGlobalSwapchainDesc();

        if (Config::Instance()->IsFGEnabled())
        {
            State::Instance().fgResetCapturedResources = true;
            State::Instance().fgOnlyUseCapturedResources = false;
            State::Instance().fgChanged = true;
        }

        State::Instance().scChanged = true;
        State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

        if (State::Instance().currentFeature == nullptr)
        {
            State::Instance().screenWidth = static_cast<float>(Width);
            State::Instance().screenHeight = static_cast<float>(Height);
            State::Instance().lastMipBias = 100.0f;
            State::Instance().lastMipBiasMax = -100.0f;
        }
    }

    return FAILED(realResult) ? realResult : fgResult;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->SetHDRMetaData(Type, Size, pMetaData);

    return _real4 != nullptr ? _real4->SetHDRMetaData(Type, Size, pMetaData) : DXGI_ERROR_DEVICE_REMOVED;
}

bool Dx11wDx12SC::_InitInteropObjects()
{
    if (_interopInitialized)
    {
        _RefreshCachedSwapchainDesc();

        if (_bufferCount == 0)
        {
            LOG_ERROR("InitInteropObjects resolved zero backbuffers");
            return false;
        }

        if (_sharedDx11BackBufferCopies.size() != _bufferCount)
            _sharedDx11BackBufferCopies.resize(_bufferCount, nullptr);

        if (_openedDx11BackBuffers.size() != _bufferCount)
            _openedDx11BackBuffers.resize(_bufferCount, nullptr);

        if (_sharedBackBufferHandles.size() != _bufferCount)
            _sharedBackBufferHandles.resize(_bufferCount, nullptr);

        if (_openedDx11BackBufferStates.size() != _bufferCount)
            _openedDx11BackBufferStates.resize(_bufferCount, D3D12_RESOURCE_STATE_COMMON);

        if (_hdr10Targets.size() != _bufferCount)
            _hdr10Targets.resize(_bufferCount, nullptr);

        return true;
    }

    if (_dx11Device == nullptr || _dx11Device5 == nullptr || _dx11Context4 == nullptr || _dx12Device == nullptr ||
        _dx12CommandQueue == nullptr)
    {
        LOG_ERROR("interop objects missing: dx11 {}, dx11-5 {}, ctx4 {}, dx12 {}, queue {}", (UINT64) _dx11Device,
                  (UINT64) _dx11Device5, (UINT64) _dx11Context4, (UINT64) _dx12Device, (UINT64) _dx12CommandQueue);
        return false;
    }

    HRESULT result = S_OK;

    // A failed FG resize skips the refresh, the cached count can be stale
    _RefreshCachedSwapchainDesc();

    const UINT copyAllocatorCount = std::max<UINT>(_bufferCount != 0 ? _bufferCount : 3, 3);

    if (_copyAllocators.size() != copyAllocatorCount)
    {
        for (auto& allocator : _copyAllocators)
            SafeRelease(allocator);

        _copyAllocators.assign(copyAllocatorCount, nullptr);
    }

    if (_copyAllocatorFenceValues.size() != copyAllocatorCount)
        _copyAllocatorFenceValues.assign(copyAllocatorCount, 0);

    if (_copyCommandLists.size() != copyAllocatorCount)
    {
        for (auto& commandList : _copyCommandLists)
            SafeRelease(commandList);

        _copyCommandLists.assign(copyAllocatorCount, nullptr);
    }

    for (UINT i = 0; i < copyAllocatorCount; ++i)
    {
        if (_copyAllocators[i] != nullptr)
            continue;

        result = _dx12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_copyAllocators[i]));
        if (FAILED(result))
        {
            LOG_ERROR("CreateCommandAllocator[{}] failed: {:X}", i, (UINT) result);
            return false;
        }
    }

    for (UINT i = 0; i < copyAllocatorCount; ++i)
    {
        if (_copyCommandLists[i] != nullptr)
            continue;

        result = _dx12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _copyAllocators[i], nullptr,
                                                IID_PPV_ARGS(&_copyCommandLists[i]));
        if (FAILED(result))
        {
            LOG_ERROR("CreateCommandList failed: {:X}", (UINT) result);
            return false;
        }

        _copyCommandLists[i]->Close();
    }

    if (_copyFence == nullptr)
    {
        result = _dx12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_copyFence));
        if (FAILED(result))
        {
            LOG_ERROR("Create copy fence failed: {:X}", (UINT) result);
            return false;
        }
    }

    if (_copyFenceEvent == nullptr)
    {
        _copyFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (_copyFenceEvent == nullptr)
        {
            LOG_ERROR("CreateEvent for copy fence failed");
            return false;
        }
    }

    if (_dx11Fence == nullptr)
    {
        result = _dx11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&_dx11Fence));
        if (FAILED(result))
        {
            LOG_ERROR("D3D11 CreateFence failed: {:X}", (UINT) result);
            return false;
        }
    }

    if (_sharedFenceHandle == nullptr)
    {
        result = _dx11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &_sharedFenceHandle);
        if (FAILED(result))
        {
            LOG_ERROR("CreateSharedHandle for D3D11 fence failed: {:X}", (UINT) result);
            return false;
        }
    }

    if (_dx12SharedFence == nullptr)
    {
        result = _dx12Device->OpenSharedHandle(_sharedFenceHandle, IID_PPV_ARGS(&_dx12SharedFence));
        if (FAILED(result))
        {
            LOG_ERROR("OpenSharedHandle for D3D12 fence failed: {:X}", (UINT) result);
            return false;
        }
    }

    _RefreshCachedSwapchainDesc();

    if (_bufferCount == 0)
    {
        LOG_ERROR("InitInteropObjects resolved zero backbuffers");
        return false;
    }

    _sharedDx11BackBufferCopies.assign(_bufferCount, nullptr);
    _openedDx11BackBuffers.assign(_bufferCount, nullptr);
    _sharedBackBufferHandles.assign(_bufferCount, nullptr);
    _openedDx11BackBufferStates.assign(_bufferCount, D3D12_RESOURCE_STATE_COMMON);
    _ReleaseHdr10Targets();
    _hdr10Targets.assign(_bufferCount, nullptr);

    _interopInitialized = true;
    return true;
}

bool Dx11wDx12SC::_RequestSharedBackBuffer(UINT index)
{
    if (_real == nullptr || _dx11Device == nullptr || _dx12Device == nullptr)
        return false;

    if (_bufferCount == 0)
        _RefreshCachedSwapchainDesc();

    if (index >= _bufferCount)
    {
        LOG_ERROR("backbuffer index {} out of range {}", index, _bufferCount);
        return false;
    }

    if (_sharedDx11BackBufferCopies.size() <= index)
        _sharedDx11BackBufferCopies.resize(_bufferCount, nullptr);

    if (_openedDx11BackBuffers.size() <= index)
        _openedDx11BackBuffers.resize(_bufferCount, nullptr);

    if (_sharedBackBufferHandles.size() <= index)
        _sharedBackBufferHandles.resize(_bufferCount, nullptr);

    if (_openedDx11BackBufferStates.size() <= index)
        _openedDx11BackBufferStates.resize(_bufferCount, D3D12_RESOURCE_STATE_COMMON);

    if (_hdr10Targets.size() < _bufferCount)
        _hdr10Targets.resize(_bufferCount, nullptr);

    if (_openedDx11BackBuffers[_currentFakeIndex] != nullptr)
        return true;

    // Read Dx11 sc backbuffer
    ID3D11Texture2D* sourceTexture = nullptr;
    auto result = _real->GetBuffer(index, IID_PPV_ARGS(&sourceTexture));
    if (FAILED(result) || sourceTexture == nullptr)
    {
        LOG_ERROR("GetBuffer({}) failed: {:X}", index, (UINT) result);
        return false;
    }

    // Create shared copy
    IDXGIResource1* dxgiResource = nullptr;
    if (_sharedBackBufferHandles[_currentFakeIndex] == nullptr)
    {
        D3D11_TEXTURE2D_DESC desc = {};
        sourceTexture->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        // Written by the convert pass in the FG swapchain's format and size, the DX12 copy takes it as is
        const bool hdr10 = _Converts();
        if (hdr10)
        {
            desc.Format = _fgBufferFormat;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.SampleDesc = { 1, 0 };

            if (_Scaled())
            {
                desc.Width = _fgWidth;
                desc.Height = _fgHeight;
            }
        }

        result = _dx11Device->CreateTexture2D(&desc, nullptr, &_sharedDx11BackBufferCopies[_currentFakeIndex]);
        if (FAILED(result) || _sharedDx11BackBufferCopies[_currentFakeIndex] == nullptr)
        {
            LOG_ERROR("CreateTexture2D shadow buffer {} failed: {:X}", _currentFakeIndex, (UINT) result);
            sourceTexture->Release();
            return false;
        }

        if (hdr10 && !_CreateHdr10Target(_currentFakeIndex))
        {
            SafeRelease(_sharedDx11BackBufferCopies[_currentFakeIndex]);
            sourceTexture->Release();
            return false;
        }

        result = _sharedDx11BackBufferCopies[_currentFakeIndex]->QueryInterface(IID_PPV_ARGS(&dxgiResource));
        if (FAILED(result) || dxgiResource == nullptr)
        {
            LOG_ERROR("shadow IDXGIResource1 query {} failed: {:X}", _currentFakeIndex, (UINT) result);
            SafeRelease(_hdr10Targets[_currentFakeIndex]);
            SafeRelease(_sharedDx11BackBufferCopies[_currentFakeIndex]);
            sourceTexture->Release();
            return false;
        }

        result = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr,
                                                  &_sharedBackBufferHandles[_currentFakeIndex]);
        dxgiResource->Release();

        if (FAILED(result) || _sharedBackBufferHandles[_currentFakeIndex] == nullptr)
        {
            LOG_ERROR("shadow CreateSharedHandle {} failed: {:X}", _currentFakeIndex, (UINT) result);
            SafeRelease(_hdr10Targets[_currentFakeIndex]);
            SafeRelease(_sharedDx11BackBufferCopies[_currentFakeIndex]);
            _sharedBackBufferHandles[_currentFakeIndex] = nullptr;
            sourceTexture->Release();
            return false;
        }
    }

    // Dx12 handle to Dx11 shared texture
    result = _dx12Device->OpenSharedHandle(_sharedBackBufferHandles[_currentFakeIndex],
                                           IID_PPV_ARGS(&_openedDx11BackBuffers[_currentFakeIndex]));
    sourceTexture->Release();

    if (FAILED(result) || _openedDx11BackBuffers[_currentFakeIndex] == nullptr)
    {
        LOG_ERROR("OpenSharedHandle for backbuffer {} failed: {:X}", _currentFakeIndex, (UINT) result);
        return false;
    }

    _openedDx11BackBufferStates[_currentFakeIndex] = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

bool Dx11wDx12SC::_CopyDx11BackBufferToShared(UINT index)
{
    if (_currentFakeIndex >= _sharedDx11BackBufferCopies.size() ||
        _sharedDx11BackBufferCopies[_currentFakeIndex] == nullptr)
    {
        return false;
    }

    if (_dx11Context == nullptr || _real == nullptr)
        return false;

    ID3D11Texture2D* sourceTexture = nullptr;
    auto result = _real->GetBuffer(index, IID_PPV_ARGS(&sourceTexture));
    if (FAILED(result) || sourceTexture == nullptr)
    {
        LOG_ERROR("GetBuffer for shadow copy {} failed: {:X}", index, (UINT) result);
        return false;
    }

    LOG_DEBUG("Copying DX11 backbuffer {} sourceTexture: {:X} to shadow copy {:X}", index, (size_t) sourceTexture,
              (size_t) _sharedDx11BackBufferCopies[_currentFakeIndex]);

    // A shadow copy is made for one of the two ways, its format follows it
    const bool hdr10Copy = _currentFakeIndex < _hdr10Targets.size() && _hdr10Targets[_currentFakeIndex] != nullptr;
    bool copied = false;

    if (hdr10Copy != _Converts())
    {
        // The DX12 copy needs the FG swapchain's format and size, a frame copied the other way would be invalid
        if (!_hdr10Refused)
            LOG_ERROR("shadow copy {} was made {}", _currentFakeIndex,
                      hdr10Copy ? "for the convert pass" : "for a plain copy");

        _hdr10Refused = true;
    }
    else if (hdr10Copy)
        copied = _ConvertFrame(sourceTexture, _currentFakeIndex);
    else
    {
        _dx11Context->CopyResource(_sharedDx11BackBufferCopies[_currentFakeIndex], sourceTexture);
        copied = true;
    }

    sourceTexture->Release();
    return copied;
}

bool Dx11wDx12SC::_WaitDx11ThenDx12()
{
    if (_dx11Context4 == nullptr || _dx11Fence == nullptr || _dx12CommandQueue == nullptr ||
        _dx12SharedFence == nullptr)
        return false;

    const auto waitValue = _sharedFenceValue++;

    auto result = _dx11Context4->Signal(_dx11Fence, waitValue);
    if (FAILED(result))
    {
        LOG_ERROR("DX11 Signal failed: {:X}", (UINT) result);
        return false;
    }

    _dx11Context4->Flush();

    // Important:
    // Do not block the FG/present queue on the D3D11 shared fence.
    // Isolate the cross-API wait on the interop copy queue.
    result = _dx12CommandQueue->Wait(_dx12SharedFence, waitValue);
    if (FAILED(result))
    {
        LOG_ERROR("interop copy queue Wait on D3D11 fence failed: {:X}", (UINT) result);
        return false;
    }

    return true;
}

bool Dx11wDx12SC::_WaitForCopyAllocator(UINT slot)
{
    if (_copyFence == nullptr || _copyFenceEvent == nullptr)
        return true;

    if (slot >= _copyAllocatorFenceValues.size())
    {
        LOG_ERROR("copy allocator slot {} out of range {}", slot, _copyAllocatorFenceValues.size());
        return false;
    }

    const auto fenceValue = _copyAllocatorFenceValues[slot];

    if (fenceValue == 0)
        return true;

    const auto completedValue = _copyFence->GetCompletedValue();
    if (completedValue >= fenceValue)
        return true;

    auto result = _copyFence->SetEventOnCompletion(fenceValue, _copyFenceEvent);
    if (FAILED(result))
    {
        LOG_ERROR("copy allocator fence SetEventOnCompletion failed. slot {}, fence {}, completed {}, result {:X}",
                  slot, fenceValue, completedValue, (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(_copyFenceEvent, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("copy allocator fence wait failed. slot {}, fence {}, completed {}, waitResult {:X}", slot,
                  fenceValue, _copyFence->GetCompletedValue(), waitResult);
        return false;
    }

    return true;
}

bool Dx11wDx12SC::_CopyDx11SharedToDx12FGBackBuffer(UINT dx11Index)
{
    if (_copyAllocators.empty() || _copyCommandLists.empty() || _dx12CommandQueue == nullptr || _copyFence == nullptr ||
        _fgSwapChain == nullptr || _currentFakeIndex >= _openedDx11BackBuffers.size() ||
        _openedDx11BackBuffers[_currentFakeIndex] == nullptr)
    {
        return false;
    }

    const UINT copySlot = _currentFakeIndex;

    if (copySlot >= _copyAllocators.size() || copySlot >= _copyCommandLists.size())
    {
        LOG_ERROR("copy slot {} out of range {}", copySlot, _copyAllocators.size());
        return false;
    }

    auto allocator = _copyAllocators[copySlot];

    if (allocator == nullptr)
        return false;

    if (!_WaitForCopyAllocator(copySlot))
        return false;

    auto result = allocator->Reset();
    if (FAILED(result))
    {
        LOG_ERROR("copy allocator[{}] reset failed: {:X}", copySlot, (UINT) result);
        return false;
    }

    result = _copyCommandLists[copySlot]->Reset(allocator, nullptr);
    if (FAILED(result))
    {
        LOG_ERROR("copy command list reset failed: {:X}", (UINT) result);
        return false;
    }

    UINT fgIndex = _fgSwapChain->GetCurrentBackBufferIndex();
    LOG_DEBUG("dx11Index {}, fgIndex {}", dx11Index, fgIndex);

    ID3D12Resource* fgBackBuffer = nullptr;
    result = _fgSwapChain->GetBuffer(fgIndex, IID_PPV_ARGS(&fgBackBuffer));
    if (FAILED(result) || fgBackBuffer == nullptr)
    {
        LOG_ERROR("FG GetBuffer({}) failed: {:X}", fgIndex, (UINT) result);
        _copyCommandLists[copySlot]->Close();
        return false;
    }

    auto sourceBefore = _openedDx11BackBufferStates[copySlot];

    TransitionResource(_copyCommandLists[copySlot], _openedDx11BackBuffers[copySlot], sourceBefore,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionResource(_copyCommandLists[copySlot], fgBackBuffer, D3D12_RESOURCE_STATE_PRESENT,
                       D3D12_RESOURCE_STATE_COPY_DEST);

    _copyCommandLists[copySlot]->CopyResource(fgBackBuffer, _openedDx11BackBuffers[copySlot]);

    TransitionResource(_copyCommandLists[copySlot], fgBackBuffer, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_PRESENT);
    TransitionResource(_copyCommandLists[copySlot], _openedDx11BackBuffers[copySlot], D3D12_RESOURCE_STATE_COPY_SOURCE,
                       sourceBefore);

    _openedDx11BackBufferStates[copySlot] = D3D12_RESOURCE_STATE_COMMON;

    fgBackBuffer->Release();

    result = _copyCommandLists[copySlot]->Close();
    if (FAILED(result))
    {
        LOG_ERROR("copy command list close failed: {:X}", (UINT) result);
        return false;
    }

    ID3D12CommandList* lists[] = { _copyCommandLists[copySlot] };
    _dx12CommandQueue->ExecuteCommandLists(1, lists);

    const auto signalValue = ++_copyFenceValue;

    result = _dx12CommandQueue->Signal(_copyFence, signalValue);
    if (FAILED(result))
    {
        LOG_ERROR("interop copy fence signal failed: {:X}", (UINT) result);
        return false;
    }

    _copyAllocatorFenceValues[copySlot] = signalValue;
    _lastInteropCopyFenceValue = signalValue;

    return true;
}

bool Dx11wDx12SC::_WaitForInteropCopyOnPresentQueue()
{
    if (_copyFence == nullptr)
        return false;

    if (_lastInteropCopyFenceValue == 0)
        return true;

    auto presentQueue = _fg != nullptr ? _fg->GetCommandQueue() : nullptr;

    if (presentQueue == nullptr || presentQueue == _dx12CommandQueue)
        return true;

    auto result = presentQueue->Wait(_copyFence, _lastInteropCopyFenceValue);
    if (FAILED(result))
    {
        LOG_ERROR("present queue Wait on interop copy fence failed: {:X}", (UINT) result);
        return false;
    }

    return true;
}

bool Dx11wDx12SC::_WaitForCopyQueueIdle()
{
    if (_copyFence == nullptr || _copyFenceEvent == nullptr)
        return true;

    UINT64 waitValue = _lastInteropCopyFenceValue;

    for (const auto fenceValue : _copyAllocatorFenceValues)
        waitValue = std::max(waitValue, fenceValue);

    if (waitValue == 0)
        return true;

    const auto completedValue = _copyFence->GetCompletedValue();
    if (completedValue >= waitValue)
        return true;

    auto result = _copyFence->SetEventOnCompletion(waitValue, _copyFenceEvent);
    if (FAILED(result))
    {
        LOG_ERROR("copy queue idle SetEventOnCompletion failed. fence {}, completed {}, result {:X}", waitValue,
                  completedValue, (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(_copyFenceEvent, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("copy queue idle wait failed. fence {}, completed {}, waitResult {:X}", waitValue,
                  _copyFence->GetCompletedValue(), waitResult);
        return false;
    }

    for (auto& fenceValue : _copyAllocatorFenceValues)
        fenceValue = 0;

    _lastInteropCopyFenceValue = 0;

    return true;
}

void Dx11wDx12SC::_ReleaseInteropBackBuffers()
{
    _interopInitialized = false;

    for (auto& resource : _openedDx11BackBuffers)
        SafeRelease(resource);

    for (auto& texture : _sharedDx11BackBufferCopies)
        SafeRelease(texture);

    for (auto& handle : _sharedBackBufferHandles)
        SafeCloseHandle(handle);

    _ReleaseHdr10Targets();
    _hdr10Targets.clear();
    SafeRelease(_hdr10SourceView);
    SafeRelease(_hdr10Source);
    _hdr10Refused = false;

    _openedDx11BackBufferStates.clear();
    _openedDx11BackBuffers.clear();
    _sharedDx11BackBufferCopies.clear();
    _sharedBackBufferHandles.clear();
}

void Dx11wDx12SC::_ReleaseInteropObjects()
{
    _WaitForCopyQueueIdle();
    _ReleaseInteropBackBuffers();

    _lastInteropCopyFenceValue = 0;

    SafeRelease(_dx12SharedFence);
    SafeRelease(_dx11Fence);
    SafeCloseHandle(_dx11FenceEvent);
    SafeCloseHandle(_sharedFenceHandle);

    for (auto& cmdList : _copyCommandLists)
        SafeRelease(cmdList);

    _copyCommandLists.clear();

    for (auto& allocator : _copyAllocators)
        SafeRelease(allocator);

    _copyAllocators.clear();
    _copyAllocatorFenceValues.clear();

    SafeRelease(_copyFence);
    SafeCloseHandle(_copyFenceEvent);
    _copyFenceValue = 1;

    _interopInitialized = false;
}

void Dx11wDx12SC::_RefreshCachedSwapchainDesc()
{
    _bufferCount = ResolveBufferCount(_real, _real1);
    _bufferFormat = ResolveBufferFormat(_real, _real1);
    _fgBufferFormat = ResolveBufferFormat(_fgSwapChain, nullptr);
    _currentFakeIndex = _bufferCount > 0 ? _currentFakeIndex % _bufferCount : 0;

    DXGI_SWAP_CHAIN_DESC realDesc {}, fgDesc {};
    const bool known = _real != nullptr && _fgSwapChain != nullptr && SUCCEEDED(_real->GetDesc(&realDesc)) &&
                       SUCCEEDED(_fgSwapChain->GetDesc(&fgDesc));
    _gameWidth = known ? realDesc.BufferDesc.Width : 0;
    _gameHeight = known ? realDesc.BufferDesc.Height : 0;
    _fgWidth = known ? fgDesc.BufferDesc.Width : 0;
    _fgHeight = known ? fgDesc.BufferDesc.Height : 0;

    if (_Scaled())
        LOG_INFO("Dx11wDx12SC {}: the game's {}x{} frames are stretched over the {}x{} FG swapchain", _id, _gameWidth,
                 _gameHeight, _fgWidth, _fgHeight);

    _scaledAnnounced = false;
}

// Game recreates its views before the next present, resource tracking and hudfix filter them by swapchain size.
// Factory seeds the global desc from the FG swapchain, keep doing that so format/count/flags stay FG side.
void Dx11wDx12SC::_RefreshGlobalSwapchainDesc()
{
    auto& state = State::Instance();
    if (state.currentSwapchain != this || _fgSwapChain == nullptr)
        return;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (_fgSwapChain->GetDesc(&desc) != S_OK)
    {
        LOG_WARN("Can't get FG swapchain desc!");
        return;
    }

    desc.OutputWindow = state.currentSwapchainDesc.OutputWindow;
    state.currentSwapchainDesc = desc;
}

// D3D11 always renders to buffer 0, the runtime rotates the buffers
UINT Dx11wDx12SC::_GetDx11BackBufferIndexForPresent() const { return 0; }

void Dx11wDx12SC::_AdvanceFakeBackBufferIndex() { _currentFakeIndex = (_currentFakeIndex + 1) % _bufferCount; }

bool Dx11wDx12SC::_ConvertsToHdr10() const
{
    return _bufferFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && _fgBufferFormat == DXGI_FORMAT_R10G10B10A2_UNORM;
}

bool Dx11wDx12SC::_Scaled() const
{
    return _gameWidth != 0 && _gameHeight != 0 && _fgWidth != 0 && _fgHeight != 0 &&
           (_gameWidth != _fgWidth || _gameHeight != _fgHeight);
}

bool Dx11wDx12SC::_Converts() const { return _ConvertsToHdr10() || _Scaled(); }

std::optional<DXGI_COLOR_SPACE_TYPE> Dx11wDx12SC::_FgColorSpace() const
{
    if (_ConvertsToHdr10())
        return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

    return _gameColorSpace;
}

bool Dx11wDx12SC::_CreateHdr10Target(UINT slot)
{
    if (_dx11Device == nullptr || slot >= _hdr10Targets.size() || slot >= _sharedDx11BackBufferCopies.size() ||
        _sharedDx11BackBufferCopies[slot] == nullptr)
    {
        return false;
    }

    SafeRelease(_hdr10Targets[slot]);

    D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc = {};
    viewDesc.Format = _fgBufferFormat;
    viewDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipSlice = 0;

    auto result =
        _dx11Device->CreateUnorderedAccessView(_sharedDx11BackBufferCopies[slot], &viewDesc, &_hdr10Targets[slot]);

    if (FAILED(result) || _hdr10Targets[slot] == nullptr)
    {
        LOG_ERROR("HDR10 target view {} failed: {:X}", slot, (UINT) result);
        _hdr10Targets[slot] = nullptr;
        return false;
    }

    return true;
}

void Dx11wDx12SC::_ReleaseHdr10Targets()
{
    for (auto& view : _hdr10Targets)
        SafeRelease(view);
}

bool Dx11wDx12SC::_ConvertFrame(ID3D11Texture2D* source, UINT slot)
{
    if (source == nullptr || _dx11Device == nullptr || _dx11Context == nullptr || slot >= _hdr10Targets.size() ||
        _hdr10Targets[slot] == nullptr)
    {
        return false;
    }

    // A float target (FP16 kept and stretched) takes the float variant, every other FG format the unorm one
    const bool floatTarget = _fgBufferFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D11ComputeShader*& shader = floatTarget ? _floatShader : _hdr10Shader;

    if (shader == nullptr || _convertConstants == nullptr || _convertSampler == nullptr)
    {
        // A failed compile would fail every frame the same way
        if (_hdr10ShaderFailed)
            return false;

        const std::string code = std::string(floatTarget ? kFloatTarget : kUnormTarget) + kConvertShader;
        ComPtr<ID3DBlob> blob;
        if (shader == nullptr)
            blob.Attach(CompileShader(code.c_str(), "CSMain", "cs_5_0"));

        auto result = shader != nullptr ? S_OK
                      : blob != nullptr ? _dx11Device->CreateComputeShader(blob->GetBufferPointer(),
                                                                           blob->GetBufferSize(), nullptr, &shader)
                                        : E_FAIL;

        if (SUCCEEDED(result) && _convertConstants == nullptr)
        {
            D3D11_BUFFER_DESC constantsDesc = {};
            constantsDesc.ByteWidth = sizeof(ConvertConstants);
            constantsDesc.Usage = D3D11_USAGE_DEFAULT;
            constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            result = _dx11Device->CreateBuffer(&constantsDesc, nullptr, &_convertConstants);
        }

        if (SUCCEEDED(result) && _convertSampler == nullptr)
        {
            D3D11_SAMPLER_DESC samplerDesc = {};
            samplerDesc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
            samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
            samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
            samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
            result = _dx11Device->CreateSamplerState(&samplerDesc, &_convertSampler);
        }

        if (FAILED(result) || shader == nullptr || _convertConstants == nullptr || _convertSampler == nullptr)
        {
            LOG_ERROR("Convert pass ({} target) failed: {:X}", floatTarget ? "float" : "unorm", (UINT) result);
            _hdr10ShaderFailed = true;
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC sourceDesc = {};
    source->GetDesc(&sourceDesc);

    if (sourceDesc.SampleDesc.Count > 1)
    {
        if (!_hdr10Refused)
            LOG_ERROR("Convert pass: the game's backbuffer is multisampled ({}x), the frame isn't converted",
                      sourceDesc.SampleDesc.Count);

        _hdr10Refused = true;
        return false;
    }

    if (_hdr10Source != nullptr)
    {
        D3D11_TEXTURE2D_DESC copyDesc = {};
        _hdr10Source->GetDesc(&copyDesc);

        if (copyDesc.Width != sourceDesc.Width || copyDesc.Height != sourceDesc.Height ||
            copyDesc.Format != TypelessOf(sourceDesc.Format))
        {
            SafeRelease(_hdr10SourceView);
            SafeRelease(_hdr10Source);
        }
    }

    // Shaders can't read the game's backbuffer, the pass reads a copy of it
    if (_hdr10Source == nullptr)
    {
        D3D11_TEXTURE2D_DESC copyDesc = sourceDesc;
        copyDesc.Format = TypelessOf(sourceDesc.Format);
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        copyDesc.CPUAccessFlags = 0;
        copyDesc.MiscFlags = 0;

        auto result = _dx11Device->CreateTexture2D(&copyDesc, nullptr, &_hdr10Source);

        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
        viewDesc.Format = ReadViewOf(sourceDesc.Format);
        viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipLevels = 1;

        if (SUCCEEDED(result))
            result = _dx11Device->CreateShaderResourceView(_hdr10Source, &viewDesc, &_hdr10SourceView);

        if (FAILED(result) || _hdr10Source == nullptr || _hdr10SourceView == nullptr)
        {
            LOG_ERROR("HDR10 source copy {}x{} format {} failed: {:X}", sourceDesc.Width, sourceDesc.Height,
                      (UINT) sourceDesc.Format, (UINT) result);
            SafeRelease(_hdr10SourceView);
            SafeRelease(_hdr10Source);
            return false;
        }
    }

    _dx11Context->CopyResource(_hdr10Source, source);

    // The target is the slot's shared copy: the FG swapchain's size
    const bool stretch = _Scaled();
    const UINT targetWidth = stretch ? _fgWidth : sourceDesc.Width;
    const UINT targetHeight = stretch ? _fgHeight : sourceDesc.Height;
    const ConvertConstants constants { 1.0f / static_cast<float>(targetWidth), 1.0f / static_cast<float>(targetHeight),
                                       _ConvertsToHdr10() ? 1u : 0u, stretch ? 1u : 0u };
    _dx11Context->UpdateSubresource(_convertConstants, 0, nullptr, &constants, 0, 0);

    // The game's compute bindings are put back after the pass
    ID3D11ComputeShader* previousShader = nullptr;
    ID3D11ClassInstance* previousInstances[D3D11_SHADER_MAX_INTERFACES] = {};
    UINT previousInstanceCount = D3D11_SHADER_MAX_INTERFACES;
    ID3D11ShaderResourceView* previousView = nullptr;
    ID3D11UnorderedAccessView* previousTarget = nullptr;
    ID3D11Buffer* previousConstants = nullptr;
    ID3D11SamplerState* previousSampler = nullptr;

    _dx11Context->CSGetShader(&previousShader, previousInstances, &previousInstanceCount);
    _dx11Context->CSGetShaderResources(0, 1, &previousView);
    _dx11Context->CSGetUnorderedAccessViews(0, 1, &previousTarget);
    _dx11Context->CSGetConstantBuffers(0, 1, &previousConstants);
    _dx11Context->CSGetSamplers(0, 1, &previousSampler);

    _dx11Context->CSSetShader(shader, nullptr, 0);
    _dx11Context->CSSetShaderResources(0, 1, &_hdr10SourceView);
    _dx11Context->CSSetUnorderedAccessViews(0, 1, &_hdr10Targets[slot], nullptr);
    _dx11Context->CSSetConstantBuffers(0, 1, &_convertConstants);
    _dx11Context->CSSetSamplers(0, 1, &_convertSampler);
    _dx11Context->Dispatch((targetWidth + 7) / 8, (targetHeight + 7) / 8, 1);

    const UINT keepCounter = static_cast<UINT>(-1);
    _dx11Context->CSSetSamplers(0, 1, &previousSampler);
    _dx11Context->CSSetConstantBuffers(0, 1, &previousConstants);
    _dx11Context->CSSetUnorderedAccessViews(0, 1, &previousTarget, &keepCounter);
    _dx11Context->CSSetShaderResources(0, 1, &previousView);
    _dx11Context->CSSetShader(previousShader, previousInstances, previousInstanceCount);

    SafeRelease(previousSampler);
    SafeRelease(previousConstants);
    SafeRelease(previousTarget);
    SafeRelease(previousView);
    SafeRelease(previousShader);

    for (UINT i = 0; i < previousInstanceCount && i < D3D11_SHADER_MAX_INTERFACES; ++i)
        SafeRelease(previousInstances[i]);

    if (_ConvertsToHdr10() && !_hdr10Announced)
    {
        _hdr10Announced = true;
        LOG_INFO("Dx11wDx12SC {} encodes the game's scRGB frames as HDR10, {}x{}", _id, sourceDesc.Width,
                 sourceDesc.Height);
    }

    if (stretch && !_scaledAnnounced)
    {
        _scaledAnnounced = true;
        LOG_INFO("Dx11wDx12SC {} stretches the game's {}x{} frames over {}x{}", _id, sourceDesc.Width,
                 sourceDesc.Height, targetWidth, targetHeight);
    }

    return true;
}
