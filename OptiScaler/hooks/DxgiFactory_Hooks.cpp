#include "pch.h"
#include "DxgiFactory_Hooks.h"

#include "D3D11_Hooks.h"
#include "D3D12_Hooks.h"
#include "Streamline_Hooks.h"

#include <Config.h>

#include <misc/IdentifyGpu.h>
#include <spoofing/Dxgi_Spoofing.h>

#include <misc/HiddenWindow.h>
#include <with_dx12/with_dx12.h>
#include <wrapped/wrapped_swapchain.h>
#include <with_dx12/dx11_with_dx12_sc.h>
#include <inputs/FG/Plugin_Inputs.h>

#include <d3d11.h>
#include <magic_enum.hpp>
#include <detours/detours.h>
#include <wrl/client.h>

// #define DETAILED_SC_LOGS

#ifdef DETAILED_SC_LOGS
#include <magic_enum.hpp>
#endif

namespace
{
enum class SwapchainStackCaller
{
    Other,
    XeFG,
    Streamline,
};

struct ScopedBool
{
    bool& value;
    bool previous;

    explicit ScopedBool(bool& v) : value(v), previous(v) { value = true; }
    ~ScopedBool() { value = previous; }
};

// Overlays hooking DXGI can sit between the real caller and our hook, so inspect the stack
SwapchainStackCaller InspectSwapchainCaller()
{
    void* frames[24];
    const auto count = CaptureStackBackTrace(0, 24, frames, nullptr);

    for (USHORT i = 0; i < count; i++)
    {
        const auto module = Util::GetCallerModule(frames[i]);
        if (module == nullptr)
            continue;

        if (module == StreamlineHooks::hookedInterposerModule)
            return SwapchainStackCaller::Streamline;

        const auto name = Util::WhoIsTheCaller(frames[i]);
        if (_stricmp(name.c_str(), "libxess_fg.dll") == 0)
            return SwapchainStackCaller::XeFG;

        if (_stricmp(name.c_str(), "sl.interposer.dll") == 0 || _stricmp(name.c_str(), "sl.dlss_g.dll") == 0)
            return SwapchainStackCaller::Streamline;
    }

    return SwapchainStackCaller::Other;
}

bool IsD3D12CommandQueue(IUnknown* pDevice)
{
    if (pDevice == nullptr)
        return false;

    ID3D12CommandQueue* cq = nullptr;
    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) != S_OK || cq == nullptr)
        return false;

    cq->Release();
    return true;
}
} // namespace

// When ReShade hooks DXGI before Opti, FG libraries create their swapchain inside ReShade's hook,
// which then passes its proxy queue on to DXGI. ReShade loaded by Opti hooks after, it needs its proxy.
static Microsoft::WRL::ComPtr<ID3D12CommandQueue> ReShadeRealQueue(IUnknown* pDevice)
{
    Microsoft::WRL::ComPtr<IUnknown> original;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;

    // ReShade loaded by Special K sits above Opti too
    if (reshadeModule != nullptr)
        return queue;

    original.Attach(Util::GetReShadeOriginal(pDevice));

    if (original != nullptr && SUCCEEDED(original.As(&queue)))
        LOG_INFO("Using the real queue behind ReShade's proxy");

    return queue;
}

bool DxgiFactoryHooks::IsTearingSupported(IDXGIFactory* factory)
{
    if (factory == nullptr)
        return false;

    IDXGIFactory5* factory5 = nullptr;

    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory5))))
        return false;

    BOOL supported = FALSE;

    const HRESULT hr = factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supported, sizeof(supported));

    factory5->Release();

    return SUCCEEDED(hr) && supported == TRUE;
}

void DxgiFactoryHooks::ResolveInteropSize(HWND hWnd, UINT& width, UINT& height)
{
    if ((width != 0 && height != 0) || hWnd == nullptr)
        return;

    RECT rect {};
    if (!GetClientRect(hWnd, &rect))
        return;

    if (width == 0 && rect.right > rect.left)
        width = static_cast<UINT>(rect.right - rect.left);

    if (height == 0 && rect.bottom > rect.top)
        height = static_cast<UINT>(rect.bottom - rect.top);
}

bool DxgiFactoryHooks::OutputAtWindow(ID3D11Device* device, HWND hWnd, DXGI_FORMAT fgFormat, UINT& width, UINT& height)
{
    // The convert pass writes the FG swapchain's format through a typed UAV: those always allowed at feature level
    // 11_0, B8G8R8A8 where the device says so
    bool writable = fgFormat == DXGI_FORMAT_R8G8B8A8_UNORM || fgFormat == DXGI_FORMAT_R10G10B10A2_UNORM ||
                    fgFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;

    if (!writable && fgFormat == DXGI_FORMAT_B8G8R8A8_UNORM && device != nullptr)
    {
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support { fgFormat, 0 };
        writable = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) &&
                   (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
    }

    UINT wanted = width, wantedHeight = height;

    if (!PluginInputs::OutputAtWindow(hWnd, wanted, wantedHeight))
        return false;

    if (!writable)
    {
        LOG_WARN("Dx11wDx12 FG swapchain stays at the game's {}x{}: its format {} can't be written by the stretch",
                 width, height, (UINT) fgFormat);
        return false;
    }

    width = wanted;
    height = wantedHeight;
    return true;
}

bool DxgiFactoryHooks::PrepareDx12FlipFormat(DXGI_FORMAT& format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        LOG_WARN("Dx11wDx12 converting R8G8B8A8_UNORM_SRGB to "
                 "R8G8B8A8_UNORM for DX12 flip swapchain");
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
        return true;

    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        LOG_WARN("Dx11wDx12 converting B8G8R8A8_UNORM_SRGB to "
                 "B8G8R8A8_UNORM for DX12 flip swapchain");
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        return true;

    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        // XeFG and DLSSG reject FP16 swapchains, the others present scRGB as it is.
        // The game keeps its scRGB buffers, Dx11wDx12SC encodes each frame as HDR10. The plugin FG input can keep FP16.
        if ((State::Instance().activeFgOutput == FGOutput::XeFG ||
             State::Instance().activeFgOutput == FGOutput::DLSSG) &&
            (PluginInputs::Options() & OptiFgOption_KeepFp16) == 0)
        {
            LOG_INFO("Dx11wDx12 presenting the game's R16G16B16A16_FLOAT (scRGB) as R10G10B10A2_UNORM HDR10");
            format = DXGI_FORMAT_R10G10B10A2_UNORM;
        }
        return true;

    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return true;

    default:
        LOG_ERROR("Unsupported texture format for DX12 flip swapchain: {}", (UINT) format);
        return false;
    }
}

bool DxgiFactoryHooks::PrepareDx12InteropDesc(DXGI_SWAP_CHAIN_DESC& desc, bool tearingSupported)
{
    // D3D12 swapchain backbuffers cannot be multisampled.
    if (desc.SampleDesc.Count > 1)
    {
        LOG_WARN("Dx11wDx12 interop does not support MSAA swapchains! SampleCount: {}", desc.SampleDesc.Count);
        return false;
    }

    // Flip-model swapchains support a limited set of formats.
    if (!PrepareDx12FlipFormat(desc.BufferDesc.Format))
    {
        LOG_WARN("Dx11wDx12 interop unsupported flip-model format: {}", (UINT) desc.BufferDesc.Format);
        return false;
    }

    // Flip-model requires 2-16 buffers.
    if (desc.BufferCount < 2)
        desc.BufferCount = 2;

    if (desc.BufferCount > 16)
    {
        LOG_WARN("Dx11wDx12 interop invalid BufferCount: {}", desc.BufferCount);
        return false;
    }

    // D3D12 supports flip-model swap effects only.
    switch (desc.SwapEffect)
    {
    case DXGI_SWAP_EFFECT_DISCARD:
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        break;

    case DXGI_SWAP_EFFECT_SEQUENTIAL:
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        break;

    case DXGI_SWAP_EFFECT_FLIP_DISCARD:
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
        break;

    default:
        LOG_WARN("Dx11wDx12 interop unsupported SwapEffect: {}", (UINT) desc.SwapEffect);
        return false;
    }

    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;

    // D3D12 swapchain backbuffers cannot expose UAV usage.
    if (desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
    {
        LOG_DEBUG("Dx11wDx12 removing DXGI_USAGE_UNORDERED_ACCESS from DX12 swapchain");
        desc.BufferUsage &= ~DXGI_USAGE_UNORDERED_ACCESS;
    }

    // GDI-compatible swapchains are not applicable to the D3D12 interop path.
    if (desc.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE)
    {
        LOG_DEBUG("Dx11wDx12 removing DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE");
        desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
    }

    // Keep the game's tearing intent when the system supports it.
    if (!tearingSupported && (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
    {
        LOG_DEBUG("Dx11wDx12 removing unsupported DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING");
        desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    LOG_DEBUG("Dx11wDx12 DX12 desc: {}x{}, Format: {}, Count: {}, "
              "Sample: {}/{}, Usage: {:X}, SwapEffect: {}, Flags: {:X}, "
              "Windowed: {}, Refresh: {}/{}, Scaling: {}, Scanline: {}",
              desc.BufferDesc.Width, desc.BufferDesc.Height, (UINT) desc.BufferDesc.Format, desc.BufferCount,
              desc.SampleDesc.Count, desc.SampleDesc.Quality, desc.BufferUsage, (UINT) desc.SwapEffect, desc.Flags,
              desc.Windowed, desc.BufferDesc.RefreshRate.Numerator, desc.BufferDesc.RefreshRate.Denominator,
              (UINT) desc.BufferDesc.Scaling, (UINT) desc.BufferDesc.ScanlineOrdering);

    return true;
}

bool DxgiFactoryHooks::PrepareDx12InteropDesc1(DXGI_SWAP_CHAIN_DESC1& desc, bool tearingSupported)
{
    // D3D12 swapchain backbuffers cannot be multisampled.
    if (desc.SampleDesc.Count > 1)
    {
        LOG_WARN("Dx11wDx12 interop does not support MSAA swapchains! SampleCount: {}", desc.SampleDesc.Count);
        return false;
    }

    if (!PrepareDx12FlipFormat(desc.Format))
    {
        LOG_WARN("Dx11wDx12 interop unsupported flip-model format: {}", (UINT) desc.Format);
        return false;
    }

    if (desc.BufferCount < 2)
        desc.BufferCount = 2;

    if (desc.BufferCount > 16)
    {
        LOG_WARN("Dx11wDx12 interop invalid BufferCount: {}", desc.BufferCount);
        return false;
    }

    // Current interop wrapper does not explicitly handle stereo swapchains.
    if (desc.Stereo)
    {
        LOG_WARN("Dx11wDx12 interop does not support stereo swapchains!");
        return false;
    }

    switch (desc.SwapEffect)
    {
    case DXGI_SWAP_EFFECT_DISCARD:
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        break;

    case DXGI_SWAP_EFFECT_SEQUENTIAL:
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        break;

    case DXGI_SWAP_EFFECT_FLIP_DISCARD:
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
        break;

    default:
        LOG_WARN("Dx11wDx12 interop unsupported SwapEffect: {}", (UINT) desc.SwapEffect);
        return false;
    }

    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;

    if (desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
    {
        LOG_DEBUG("Dx11wDx12 removing DXGI_USAGE_UNORDERED_ACCESS from DX12 swapchain");
        desc.BufferUsage &= ~DXGI_USAGE_UNORDERED_ACCESS;
    }

    if (desc.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE)
    {
        LOG_DEBUG("Dx11wDx12 removing DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE");
        desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
    }

    if (!tearingSupported && (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
    {
        LOG_DEBUG("Dx11wDx12 removing unsupported DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING");
        desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    LOG_DEBUG("Dx11wDx12 DX12 desc1: {}x{}, Format: {}, Count: {}, "
              "Sample: {}/{}, Usage: {:X}, SwapEffect: {}, Flags: {:X}, "
              "Scaling: {}, AlphaMode: {}, Stereo: {}",
              desc.Width, desc.Height, (UINT) desc.Format, desc.BufferCount, desc.SampleDesc.Count,
              desc.SampleDesc.Quality, desc.BufferUsage, (UINT) desc.SwapEffect, desc.Flags, (UINT) desc.Scaling,
              (UINT) desc.AlphaMode, desc.Stereo);

    return true;
}

void DxgiFactoryHooks::HookToFactory(IDXGIFactory* pFactory, bool fromSpecialK)
{
    // Factories can be created from several threads
    static std::mutex hookMutex;
    std::lock_guard<std::mutex> lock(hookMutex);

    if (pFactory == nullptr || o_EnumAdapters != nullptr)
        return;

    LOG_FUNC();

    IDXGIFactory* real = nullptr;
    if (!Util::CheckForRealObject(__FUNCTION__, pFactory, (IUnknown**) &real))
        real = pFactory;

    // ReShade 6.6+ returns a proxy factory, hooking the real one keeps ReShade above us in any load order.
    // Special K hooks the real factory too.
    if (auto original = Util::GetReShadeOriginal(real); original != nullptr)
    {
        real = (IDXGIFactory*) original;
        original->Release();
    }

    void** pFactoryVTable = *reinterpret_cast<void***>(real);

    // Special K hooks the factory from its init thread and the game's factories wait for it in its export hooks.
    // Hooking after it puts our swapchain wrapper above Special K's, 15s is Special K's own wait limit.
    if (fromSpecialK)
    {
        static ULONGLONG skWaitStart = GetTickCount64();
        auto code = (const uint8_t*) pFactoryVTable[10];
        bool skHooked = code[0] == 0xE9 || code[0] == 0xEB || (code[0] == 0xFF && code[1] == 0x25);

        if (!skHooked && GetTickCount64() - skWaitStart < 15000)
        {
            LOG_DEBUG("Waiting for Special K to hook the factory");
            return;
        }
    }

    LOG_DEBUG("CreateSwapChain: {}, CreateSwapChainForHwnd: {}", Util::WhoIsTheCaller(pFactoryVTable[10]),
              Util::WhoIsTheCaller(pFactoryVTable[15]));

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_EnumAdapters == nullptr)
    {
        o_EnumAdapters = (PFN_EnumAdapters) pFactoryVTable[7];

        if (o_EnumAdapters != nullptr)
            DetourAttach(&(PVOID&) o_EnumAdapters, DxgiFactoryHooks::EnumAdapters);
    }

    if (o_CreateSwapChain == nullptr)
    {
        o_CreateSwapChain = (PFN_CreateSwapChain) pFactoryVTable[10];

        if (o_CreateSwapChain != nullptr)
            DetourAttach(&(PVOID&) o_CreateSwapChain, DxgiFactoryHooks::CreateSwapChain);
    }

    IDXGIFactory1* factory1 = nullptr;
    if (pFactory->QueryInterface(IID_PPV_ARGS(&factory1)) == S_OK)
    {
        factory1->Release();

        if (o_EnumAdapters1 == nullptr)
        {
            o_EnumAdapters1 = (PFN_EnumAdapters1) pFactoryVTable[12];

            if (o_EnumAdapters1 != nullptr)
                DetourAttach(&(PVOID&) o_EnumAdapters1, DxgiFactoryHooks::EnumAdapters1);
        }
    }

    IDXGIFactory2* factory2 = nullptr;
    if (pFactory->QueryInterface(IID_PPV_ARGS(&factory2)) == S_OK)
    {
        factory2->Release();

        if (o_CreateSwapChainForHwnd == nullptr)
        {
            o_CreateSwapChainForHwnd = (PFN_CreateSwapChainForHwnd) pFactoryVTable[15];

            if (o_CreateSwapChainForHwnd != nullptr)
                DetourAttach(&(PVOID&) o_CreateSwapChainForHwnd, DxgiFactoryHooks::CreateSwapChainForHwnd);
        }

        if (o_CreateSwapChainForCoreWindow == nullptr)
        {
            o_CreateSwapChainForCoreWindow = (PFN_CreateSwapChainForCoreWindow) pFactoryVTable[16];

            if (o_CreateSwapChainForCoreWindow != nullptr)
                DetourAttach(&(PVOID&) o_CreateSwapChainForCoreWindow, DxgiFactoryHooks::CreateSwapChainForCoreWindow);
        }
    }

    IDXGIFactory4* factory4 = nullptr;
    if (pFactory->QueryInterface(IID_PPV_ARGS(&factory4)) == S_OK)
    {
        factory4->Release();

        if (o_EnumAdapterByLuid == nullptr)
        {
            o_EnumAdapterByLuid = (PFN_EnumAdapterByLuid) pFactoryVTable[26];

            if (o_EnumAdapterByLuid != nullptr)
                DetourAttach(&(PVOID&) o_EnumAdapterByLuid, DxgiFactoryHooks::EnumAdapterByLuid);
        }
    }

    IDXGIFactory6* factory6 = nullptr;
    if (pFactory->QueryInterface(IID_PPV_ARGS(&factory6)) == S_OK)
    {
        factory6->Release();

        if (o_EnumAdapterByGpuPreference == nullptr)
        {
            o_EnumAdapterByGpuPreference = (PFN_EnumAdapterByGpuPreference) pFactoryVTable[29];

            if (o_EnumAdapterByGpuPreference != nullptr)
                DetourAttach(&(PVOID&) o_EnumAdapterByGpuPreference, DxgiFactoryHooks::EnumAdapterByGpuPreference);
        }
    }

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to hook IDXGIFactory: {:X}", detourResult);
        o_EnumAdapters = nullptr;
        o_CreateSwapChain = nullptr;
        o_EnumAdapters1 = nullptr;
        o_CreateSwapChainForHwnd = nullptr;
        o_CreateSwapChainForCoreWindow = nullptr;
        o_EnumAdapterByLuid = nullptr;
        o_EnumAdapterByGpuPreference = nullptr;
    }
}

void DxgiFactoryHooks::HookToDLSSGFactory(IDXGIFactory* pFactory)
{
    if (pFactory == nullptr || o_DLSSGCreateSwapChain != nullptr)
        return;

    IDXGIFactory* real = nullptr;
    if (!Util::CheckForRealObject(__FUNCTION__, pFactory, (IUnknown**) &real))
        return;

    real->Release();

    LOG_FUNC();

    void** pFactoryVTable = *reinterpret_cast<void***>(pFactory);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_DLSSGCreateSwapChain == nullptr)
    {
        o_DLSSGCreateSwapChain = (PFN_CreateSwapChain) pFactoryVTable[10];

        if (o_DLSSGCreateSwapChain != nullptr)
            DetourAttach(&(PVOID&) o_DLSSGCreateSwapChain, DxgiFactoryHooks::DLSSGCreateSwapChain);
    }

    IDXGIFactory2* factory2 = nullptr;
    if (pFactory->QueryInterface(IID_PPV_ARGS(&factory2)) == S_OK)
    {
        factory2->Release();

        if (o_DLSSGCreateSwapChainForHwnd == nullptr)
        {
            o_DLSSGCreateSwapChainForHwnd = (PFN_CreateSwapChainForHwnd) pFactoryVTable[15];

            if (o_DLSSGCreateSwapChainForHwnd != nullptr)
                DetourAttach(&(PVOID&) o_DLSSGCreateSwapChainForHwnd, DxgiFactoryHooks::DLSSGCreateSwapChainForHwnd);
        }

        if (o_DLSSGCreateSwapChainForCoreWindow == nullptr)
        {
            o_DLSSGCreateSwapChainForCoreWindow = (PFN_CreateSwapChainForCoreWindow) pFactoryVTable[16];

            if (o_DLSSGCreateSwapChainForCoreWindow != nullptr)
                DetourAttach(&(PVOID&) o_DLSSGCreateSwapChainForCoreWindow,
                             DxgiFactoryHooks::DLSSGCreateSwapChainForCoreWindow);
        }
    }

    DetourTransactionCommit();
}

HRESULT DxgiFactoryHooks::CreateSwapChain(IDXGIFactory* realFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                          IDXGISwapChain** ppSwapChain)
{
    *ppSwapChain = nullptr;

    if (State::Instance().vulkanCreatingSC)
    {
        LOG_WARN("Vulkan is creating swapchain!");

        if (pDesc != nullptr)
            LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, Hwnd: {:X}, Windowed: {}, SkipWrapping: {}",
                      pDesc->BufferDesc.Width, pDesc->BufferDesc.Height, (UINT) pDesc->BufferDesc.Format,
                      pDesc->BufferCount, (SIZE_T) pDesc->OutputWindow, pDesc->Windowed, _skipFGSwapChainCreation);

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        ScopedSkipParentWrapping skipParentWrapping {};

        auto res = o_CreateSwapChain(realFactory, pDevice, pDesc, ppSwapChain);
        return res;
    }

    if (pDevice == nullptr || pDesc == nullptr)
    {
        LOG_WARN("pDevice or pDesc is nullptr!");

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        ScopedSkipParentWrapping skipParentWrapping {};

        auto res = o_CreateSwapChain(realFactory, pDevice, pDesc, ppSwapChain);
        return res;
    }

    if (Util::IsOverlaySwapchain(pDesc->OutputWindow, pDesc->BufferDesc.Width, pDesc->BufferDesc.Height))
    {
        LOG_WARN("Overlay call!");

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        ScopedSkipParentWrapping skipParentWrapping {};

        auto res = o_CreateSwapChain(realFactory, pDevice, pDesc, ppSwapChain);
        return res;
    }

    // FG Input Nvngx: see CreateSwapChainForHwnd. Streamline calls back into this hook for the real creation
    static thread_local bool throughStreamline = false;
    if (!throughStreamline && StreamlineHooks::nvngxUpgrade() && IsD3D12CommandQueue(pDevice))
    {
        const auto stackCaller = InspectSwapchainCaller();
        if (stackCaller == SwapchainStackCaller::XeFG)
            return DXGI_ERROR_UNSUPPORTED;

        if (stackCaller == SwapchainStackCaller::Other)
        {
            if (auto* slFactory = StreamlineHooks::upgradeFactory(realFactory))
            {
                HRESULT result;
                {
                    ScopedBool guard(throughStreamline);
                    result = slFactory->CreateSwapChain(pDevice, pDesc, ppSwapChain);
                }
                slFactory->Release();

                LOG_INFO("Nvngx FG: swapchain created through Streamline: {:X}", (UINT) result);

                if (SUCCEEDED(result))
                    return result;

                *ppSwapChain = nullptr; // Streamline refused, create it the regular way
            }
        }
    }

    DXGI_SWAP_CHAIN_DESC localDesc {};
    memcpy(&localDesc, pDesc, sizeof(DXGI_SWAP_CHAIN_DESC));

    LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, Flags: {:X}, Hwnd: {:X}, Windowed: {}, SkipWrapping: {}",
              localDesc.BufferDesc.Width, localDesc.BufferDesc.Height, (UINT) localDesc.BufferDesc.Format,
              localDesc.BufferCount, localDesc.Flags, (SIZE_T) localDesc.OutputWindow, localDesc.Windowed,
              _skipFGSwapChainCreation);

    if (!_skipFGSwapChainCreation)
        FGHooks::ReleaseUnusableFGSwapchain(localDesc.OutputWindow, pDevice);

    if (State::Instance().activeFgOutput == FGOutput::XeFG &&
        Config::Instance()->FGXeFGForceBorderless.value_or_default())
    {
        // Nested call from the FG library is windowed, keep the outer request
        if (!_skipFGSwapChainCreation && !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
            State::Instance().SCExclusiveFullscreenRequested = !localDesc.Windowed;
        localDesc.Windowed = true;

        localDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        localDesc.BufferDesc.Scaling = DXGI_MODE_SCALING_STRETCHED;
    }

    // For vsync override
    if (!localDesc.Windowed && !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
    {
        LOG_INFO("Game is creating fullscreen swapchain, disabled V-Sync overrides");
        Config::Instance()->OverrideVsync.set_volatile_value(false);
    }

    // Flip model doesn't support MSAA or sRGB buffers
    if (Config::Instance()->OverrideVsync.value_or_default() && localDesc.SampleDesc.Count <= 1 &&
        localDesc.BufferDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        localDesc.BufferDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    {
        localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        if (localDesc.BufferCount < 2)
            localDesc.BufferCount = 2;
    }

    if (!FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
    {
        State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
        State::Instance().SCLastFlags = localDesc.Flags;
        State::Instance().realExclusiveFullscreen = !localDesc.Windowed;
    }

#ifdef DETAILED_SC_LOGS
    LOG_TRACE("localDesc.BufferCount: {}", localDesc.BufferCount);
    LOG_TRACE("localDesc.BufferDesc.Format: {}", magic_enum::enum_name(localDesc.BufferDesc.Format));
    LOG_TRACE("localDesc.BufferDesc.Height: {}", localDesc.BufferDesc.Height);
    LOG_TRACE("localDesc.BufferDesc.RefreshRate.Denominator: {}", localDesc.BufferDesc.RefreshRate.Denominator);
    LOG_TRACE("localDesc.BufferDesc.RefreshRate.Numerator: {}", localDesc.BufferDesc.RefreshRate.Numerator);
    LOG_TRACE("localDesc.BufferDesc.Scaling: {}", magic_enum::enum_name(localDesc.BufferDesc.Scaling));
    LOG_TRACE("localDesc.BufferDesc.ScanlineOrdering: {}",
              magic_enum::enum_name(localDesc.BufferDesc.ScanlineOrdering));
    LOG_TRACE("localDesc.BufferDesc.Width: {}", localDesc.BufferDesc.Width);
    LOG_TRACE("localDesc.BufferUsage: {}", localDesc.BufferUsage);
    LOG_TRACE("localDesc.Flags: {}", localDesc.Flags);
    LOG_TRACE("localDesc.OutputWindow: {}", (UINT64) localDesc.OutputWindow);
    LOG_TRACE("localDesc.SampleDesc.Count: {}", localDesc.SampleDesc.Count);
    LOG_TRACE("localDesc.SampleDesc.Quality: {}", localDesc.SampleDesc.Quality);
    LOG_TRACE("localDesc.SwapEffect: {}", magic_enum::enum_name(localDesc.SwapEffect));
    LOG_TRACE("localDesc.Windowed: {}", localDesc.Windowed);
#endif //

    Util::WarnIfProxy(__FUNCTION__, pDevice);

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> reShadeRealQueue;

    if (_skipFGSwapChainCreation)
        reShadeRealQueue = ReShadeRealQueue(pDevice);

    if (reShadeRealQueue != nullptr)
        pDevice = reShadeRealQueue.Get();

    // Check for SL proxy, get real queue
    auto prevCommandQueue = State::Instance().currentCommandQueue;
    ID3D12CommandQueue* cq = nullptr;
    IUnknown* real = nullptr;
    HRESULT FGSCResult = E_NOTIMPL;

    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!Util::CheckForRealObject(__FUNCTION__, cq, &real))
            real = cq;

        if (!FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
        {
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) real;
            D3D12Hooks::CaptureDevice((ID3D12CommandQueue*) real);
        }

        // The nested call made for the FG swapchain carries the FG library's queue. Keep the D3D12 objects the outer
        // call (or the D3D11 interop) chose: the interop reuses them when the game recreates its swapchain.
        if (!_skipFGSwapChainCreation && State::Instance().currentD3D12Device != nullptr)
        {
            WithDx12::SetD3D12Objects(State::Instance().currentD3D12Device, State::Instance().currentCommandQueue,
                                      D3D12_COMMAND_LIST_TYPE_DIRECT);
        }

        // Create FG SwapChain
        if (!_skipFGSwapChainCreation)
        {
            ScopedSkipFGSCCreation skipFGSCCreation {};
            FGSCResult = FGHooks::CreateSwapChain(realFactory, real, &localDesc, ppSwapChain);

            if (SUCCEEDED(FGSCResult))
            {
                State::Instance().currentSwapchainDesc = localDesc;
                return FGSCResult;
            }
        }
    }
    else
    {
        LOG_INFO("Failed to get ID3D12CommandQueue from pDevice, creating Dx11 swapchain!");

        ID3D11Device* device = nullptr;

        if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
        {
            D3D11Hooks::HookToDevice(device);
            State::Instance().currentD3D11Device = device;

            if (!_skipFGSwapChainCreation &&
                ((State::Instance().activeFgInput == FGInput::Upscaler &&
                  State::Instance().activeFgOutput != FGOutput::NoFG &&
                  State::Instance().activeFgInput != FGInput::NvngxFG) ||
                 PluginInputs::InteropWanted()) &&
                !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
            {
                auto hiddenHwnd = CreateHiddenSwapchainWindow();

                ID3D12Device* dx12Device = nullptr;
                ID3D12CommandQueue* dx12Queue = nullptr;

                if (WithDx12::PrepareD3D12ForD3D11(device, D3D_FEATURE_LEVEL_11_0))
                {
                    dx12Device = WithDx12::GetD3D12Device();
                    dx12Queue = WithDx12::GetD3D12CommandQueue();
                }

                if (hiddenHwnd != nullptr && dx12Device != nullptr && dx12Queue != nullptr)
                {
                    DXGI_SWAP_CHAIN_DESC realDesc = localDesc;
                    realDesc.OutputWindow = hiddenHwnd;
                    realDesc.Windowed = TRUE;
                    ResolveInteropSize(localDesc.OutputWindow, realDesc.BufferDesc.Width, realDesc.BufferDesc.Height);

                    IDXGISwapChain* realDx11SwapChain = nullptr;
                    HRESULT realScResult = E_FAIL;
                    {
                        ScopedSkipParentWrapping skipParentWrapping {};
                        realScResult = o_CreateSwapChain(realFactory, pDevice, &realDesc, &realDx11SwapChain);
                    }

                    DXGI_SWAP_CHAIN_DESC fgDesc = localDesc;
                    HRESULT fgScResult = E_FAIL;
                    IDXGISwapChain* fgSwapChain = nullptr;
                    IDXGISwapChain4* fgSwapChain4 = nullptr;
                    bool fgSwapChainIsRealFG = false;
                    const bool tearingSupported = IsTearingSupported(realFactory);

                    if (SUCCEEDED(realScResult) && PrepareDx12InteropDesc(fgDesc, tearingSupported))
                    {
                        {
                            ScopedSkipFGSCCreation skipFGSCCreation {};
                            PluginInputs::Dx11Scope dx11Scope {};
                            fgScResult = FGHooks::CreateSwapChain(realFactory, dx12Queue, &fgDesc, &fgSwapChain);
                            fgSwapChainIsRealFG = SUCCEEDED(fgScResult) && fgSwapChain != nullptr;
                        }

                        if (FAILED(fgScResult) || fgSwapChain == nullptr)
                        {
                            fgSwapChainIsRealFG = false;

                            LOG_WARN("Dx11wDx12 FG swapchain creation failed: {:X}; creating plain DX12 swapchain",
                                     (UINT) fgScResult);

                            ScopedSkipParentWrapping skipParentWrapping {};
                            fgScResult = o_CreateSwapChain(realFactory, dx12Queue, &fgDesc, &fgSwapChain);
                        }

                        if (SUCCEEDED(fgScResult) && fgSwapChain != nullptr)
                            fgSwapChain->QueryInterface(IID_PPV_ARGS(&fgSwapChain4));
                    }

                    if (SUCCEEDED(realScResult) && realDx11SwapChain != nullptr && fgSwapChain4 != nullptr)
                    {
                        State::Instance().currentSwapchainDesc = fgDesc;
                        State::Instance().currentRealSwapchain = realDx11SwapChain;
                        State::Instance().currentFGSwapchain = fgSwapChain4;
                        State::Instance().currentD3D11Device = device;
                        State::Instance().currentD3D12Device = WithDx12::GetD3D12Device();
                        State::Instance().currentCommandQueue = WithDx12::GetD3D12CommandQueue();
                        State::Instance().swapchainInteropApi = SwapchainInteropApi::Dx11wDx12;

                        if (!fgSwapChainIsRealFG)
                            FGHooks::SetDx12InteropPresentSC(fgSwapChain4, localDesc.OutputWindow);

                        *ppSwapChain = new Dx11wDx12SC(realDx11SwapChain, fgSwapChain4, device, localDesc.OutputWindow,
                                                       localDesc.Flags);

                        State::Instance().currentSwapchain = *ppSwapChain;
                        State::Instance().currentWrappedSwapchain = *ppSwapChain;

                        LOG_INFO("Created Dx11wDx12SC: wrapper {:X}, real11 {:X}, fg12 {:X}", (size_t) *ppSwapChain,
                                 (size_t) realDx11SwapChain, (size_t) fgSwapChain4);

                        realDx11SwapChain->Release();
                        fgSwapChain4->Release();
                        if (fgSwapChain != nullptr)
                            fgSwapChain->Release();
                        device->Release();
                        return S_OK;
                    }

                    LOG_WARN("Dx11wDx12 swapchain creation failed: real {:X}, fg {:X}", (UINT) realScResult,
                             (UINT) fgScResult);

                    if (realDx11SwapChain != nullptr)
                        realDx11SwapChain->Release();
                    if (fgSwapChain4 != nullptr)
                        fgSwapChain4->Release();
                    if (fgSwapChain != nullptr)
                        fgSwapChain->Release();
                }
            }

            device->Release();
        }
    }

    HRESULT result = E_FAIL;

    // If FG is disabled or call is coming from FG library
    // Create the DXGI SwapChain and wrap it
    if (_skipFGSwapChainCreation || FAILED(FGSCResult))
    {
        // !_skipFGSwapChainCreation for preventing early enablement flags
        if (!_skipFGSwapChainCreation)
        {
            State::Instance().skipDxgiLoadChecks = true;

            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = true;
        }

        {
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_CreateSwapChain(realFactory, pDevice, &localDesc, ppSwapChain);

            // DXGI can reject our desc changes, the game's own desc works as without Opti
            if (FAILED(result) && memcmp(&localDesc, pDesc, sizeof(localDesc)) != 0)
            {
                LOG_WARN("Failed with modified desc: {:X}, retrying with game's desc", (UINT) result);

                localDesc = *pDesc;
                result = o_CreateSwapChain(realFactory, pDevice, &localDesc, ppSwapChain);

                if (SUCCEEDED(result) && !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
                {
                    State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
                    State::Instance().SCLastFlags = localDesc.Flags;
                    State::Instance().realExclusiveFullscreen = !localDesc.Windowed;
                }
            }
        }

        if (!_skipFGSwapChainCreation)
        {
            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = false;

            State::Instance().skipDxgiLoadChecks = false;
        }

        if (SUCCEEDED(result) && ppSwapChain != nullptr && *ppSwapChain != nullptr)
        {
            // Another window's swapchain must not replace the FG swapchain's state
            const bool otherWindow = FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow);

            if (!otherWindow)
            {
                State::Instance().currentSwapchainDesc = localDesc;
                State::Instance().swapchainInteropApi = SwapchainInteropApi::None;
            }

            Util::WarnIfProxy(__FUNCTION__, *ppSwapChain);

            // Check for SL proxy
            IDXGISwapChain* realSC = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, *ppSwapChain, (IUnknown**) &realSC))
                realSC = *ppSwapChain;

            if (!otherWindow)
                State::Instance().currentRealSwapchain = realSC;

            IUnknown* realDevice = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, pDevice, (IUnknown**) &realDevice))
                realDevice = pDevice;

            if (Util::GetProcessWindow() == localDesc.OutputWindow)
            {
                State::Instance().screenWidth = static_cast<float>(localDesc.BufferDesc.Width);
                State::Instance().screenHeight = static_cast<float>(localDesc.BufferDesc.Height);
            }

            LOG_DEBUG("Created new swapchain: {0:X}, hWnd: {1:X}", (UINT64) *ppSwapChain,
                      (UINT64) localDesc.OutputWindow);

            WrappedIDXGISwapChain4* wrapped;
            if ((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
            {
                *ppSwapChain = new WrappedIDXGISwapChain4(realSC, realDevice, localDesc.OutputWindow, localDesc.Flags,
                                                          false, *ppSwapChain);

                if (!otherWindow)
                {
                    // Set as currentSwapchain is FG is disabled
                    if (!_skipFGSwapChainCreation)
                        State::Instance().currentSwapchain = *ppSwapChain;

                    State::Instance().currentWrappedSwapchain = *ppSwapChain;
                }

                LOG_DEBUG("Created new WrappedIDXGISwapChain4: {:X}, pDevice: {:X}", (size_t) *ppSwapChain,
                          (size_t) pDevice);
            }
            else
            {
                wrapped->Release();
            }
        }
    }
    else
    {
        LOG_ERROR("CreateSwapChain failed: {:X}", (UINT) result);
    }

    // The game can release a failed swapchain's queue
    if (FAILED(result))
        State::Instance().currentCommandQueue = prevCommandQueue;

    return result;
}

HRESULT DxgiFactoryHooks::CreateSwapChainForHwnd(IDXGIFactory2* realFactory, IUnknown* pDevice, HWND hWnd,
                                                 const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                 const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                 IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain)
{
    *ppSwapChain = nullptr;

    static bool firstCall = static_cast<bool>(State::Instance().gameQuirks & GameQuirk::NoFSRFGFirstSwapchain);
    if (firstCall)
    {
        LOG_DEBUG("Skipping FG swapchain creation");
        _skipFGSwapChainCreation = true;
    }

    if (State::Instance().vulkanCreatingSC)
    {
        LOG_WARN("Vulkan is creating swapchain!");
        HRESULT result;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            ScopedSkipParentWrapping skipParentWrapping {};

            result = o_CreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput,
                                              ppSwapChain);
        }

        if (firstCall)
            _skipFGSwapChainCreation = false;

        return result;
    }

    if (pDevice == nullptr || pDesc == nullptr)
    {
        LOG_WARN("pDevice or pDesc is nullptr!");
        HRESULT result;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_CreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput,
                                              ppSwapChain);
        }

        if (firstCall)
            _skipFGSwapChainCreation = false;

        return result;
    }

    if (Util::IsOverlaySwapchain(hWnd, pDesc->Width, pDesc->Height))
    {
        LOG_WARN("Overlay call!");
        HRESULT result;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_CreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput,
                                              ppSwapChain);
        }

        if (firstCall)
            _skipFGSwapChainCreation = false;

        return result;
    }

    // FG Input Nvngx: DLSS-G only sees swapchains that are created through Streamline; a game that presents on an XeFG
    // or FSR FG swapchain never hands one over. XeFG's own swapchain is refused so the engine falls back to a plain one
    // that goes through Streamline instead. Streamline calls back into this hook for the real creation
    static thread_local bool throughStreamline = false;
    if (!throughStreamline && StreamlineHooks::nvngxUpgrade() && IsD3D12CommandQueue(pDevice))
    {
        const auto stackCaller = InspectSwapchainCaller();
        if (stackCaller == SwapchainStackCaller::XeFG)
        {
            if (firstCall)
                _skipFGSwapChainCreation = false;

            return DXGI_ERROR_UNSUPPORTED;
        }

        if (stackCaller == SwapchainStackCaller::Other)
        {
            if (auto* slFactory = StreamlineHooks::upgradeFactory(realFactory))
            {
                HRESULT result;
                {
                    ScopedBool guard(throughStreamline);
                    result = slFactory->CreateSwapChainForHwnd(pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput,
                                                               ppSwapChain);
                }
                slFactory->Release();

                LOG_INFO("Nvngx FG: swapchain created through Streamline: {:X}", (UINT) result);

                if (SUCCEEDED(result))
                {
                    if (firstCall)
                        _skipFGSwapChainCreation = false;

                    return result;
                }

                *ppSwapChain = nullptr; // Streamline refused, create it the regular way
            }
        }
    }

    DXGI_SWAP_CHAIN_DESC1 localDesc {};
    memcpy(&localDesc, pDesc, sizeof(DXGI_SWAP_CHAIN_DESC1));

    LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, Flags: {:X}, Hwnd: {:X}, SkipWrapping: {}",
              localDesc.Width, localDesc.Height, (UINT) localDesc.Format, localDesc.BufferCount, localDesc.Flags,
              (size_t) hWnd, _skipFGSwapChainCreation);

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFullscreenDesc {};

    if (pFullscreenDesc != nullptr)
        memcpy(&localFullscreenDesc, pFullscreenDesc, sizeof(DXGI_SWAP_CHAIN_FULLSCREEN_DESC));

    if (!_skipFGSwapChainCreation)
        FGHooks::ReleaseUnusableFGSwapchain(hWnd, pDevice);

    if (State::Instance().activeFgOutput == FGOutput::XeFG &&
        Config::Instance()->FGXeFGForceBorderless.value_or_default())
    {
        // Nested call from the FG library is windowed, keep the outer request
        if (!_skipFGSwapChainCreation && !FGHooks::IsOtherWindowThanFG(hWnd))
            State::Instance().SCExclusiveFullscreenRequested =
                pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed;
        localFullscreenDesc.Windowed = true;

        localDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        localDesc.Scaling = DXGI_SCALING_STRETCH;
    }

    // For vsync override
    if (pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed && !FGHooks::IsOtherWindowThanFG(hWnd))
    {
        LOG_INFO("Game is creating fullscreen swapchain, disabled V-Sync overrides");
        Config::Instance()->OverrideVsync.set_volatile_value(false);
    }

    // Flip model doesn't support MSAA or sRGB buffers
    if (Config::Instance()->OverrideVsync.value_or_default() && localDesc.SampleDesc.Count <= 1 &&
        localDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && localDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    {
        localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        if (localDesc.BufferCount < 2)
            localDesc.BufferCount = 2;
    }

    if (!FGHooks::IsOtherWindowThanFG(hWnd))
    {
        State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
        State::Instance().SCLastFlags = localDesc.Flags;
        State::Instance().realExclusiveFullscreen = pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed;
    }

#ifdef VER_PRE_RELEASE
    LOG_TRACE("localDesc.AlphaMode : {}", magic_enum::enum_name(localDesc.AlphaMode));
    LOG_TRACE("localDesc.BufferCount : {}", localDesc.BufferCount);
    LOG_TRACE("localDesc.BufferUsage : {}", localDesc.BufferUsage);
    LOG_TRACE("localDesc.Flags : {}", localDesc.Flags);
    LOG_TRACE("localDesc.Format : {}", magic_enum::enum_name(localDesc.Format));
    LOG_TRACE("localDesc.Height : {}", localDesc.Height);
    LOG_TRACE("localDesc.SampleDesc.Count : {}", localDesc.SampleDesc.Count);
    LOG_TRACE("localDesc.SampleDesc.Quality : {}", localDesc.SampleDesc.Quality);
    LOG_TRACE("localDesc.Scaling : {}", magic_enum::enum_name(localDesc.Scaling));
    LOG_TRACE("localDesc.Stereo : {}", localDesc.Stereo);

    if (pFullscreenDesc != nullptr)
    {
        LOG_TRACE("localFullscreenDesc.RefreshRate.Denominator : {}", localFullscreenDesc.RefreshRate.Denominator);
        LOG_TRACE("localFullscreenDesc.RefreshRate.Numerator : {}", localFullscreenDesc.RefreshRate.Numerator);
        LOG_TRACE("localFullscreenDesc.Scaling : {}", magic_enum::enum_name(localFullscreenDesc.Scaling));
        LOG_TRACE("localFullscreenDesc.ScanlineOrdering : {}",
                  magic_enum::enum_name(localFullscreenDesc.ScanlineOrdering));
        LOG_TRACE("localFullscreenDesc.Windowed : {}", localFullscreenDesc.Windowed);
    }
#endif

    Util::WarnIfProxy(__FUNCTION__, pDevice);

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> reShadeRealQueue;

    if (_skipFGSwapChainCreation)
        reShadeRealQueue = ReShadeRealQueue(pDevice);

    if (reShadeRealQueue != nullptr)
        pDevice = reShadeRealQueue.Get();

    // Check for SL proxy, get real queue
    auto prevCommandQueue = State::Instance().currentCommandQueue;
    ID3D12CommandQueue* cq = nullptr;
    IUnknown* real = nullptr;
    HRESULT FGSCResult = E_NOTIMPL;

    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!Util::CheckForRealObject(__FUNCTION__, cq, &real))
            real = cq;

        if (!FGHooks::IsOtherWindowThanFG(hWnd))
        {
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) real;
            D3D12Hooks::CaptureDevice((ID3D12CommandQueue*) real);
        }

        if (!_skipFGSwapChainCreation && State::Instance().currentD3D12Device != nullptr)
        {
            WithDx12::SetD3D12Objects(State::Instance().currentD3D12Device, State::Instance().currentCommandQueue,
                                      D3D12_COMMAND_LIST_TYPE_DIRECT);
        }

        // Create FG SwapChain
        if (!_skipFGSwapChainCreation)
        {
            ScopedSkipFGSCCreation skipFGSCCreation {};
            FGSCResult = FGHooks::CreateSwapChainForHwnd(realFactory, real, hWnd, &localDesc,
                                                         pFullscreenDesc != nullptr ? &localFullscreenDesc : nullptr,
                                                         pRestrictToOutput, ppSwapChain);

            if (SUCCEEDED(FGSCResult))
            {
                ((IDXGISwapChain*) *ppSwapChain)->GetDesc(&State::Instance().currentSwapchainDesc);
                return FGSCResult;
            }
        }
    }
    else
    {
        LOG_INFO("Failed to get ID3D12CommandQueue from pDevice, creating Dx11 swapchain!");

        ID3D11Device* device = nullptr;

        if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
        {
            D3D11Hooks::HookToDevice(device);
            State::Instance().currentD3D11Device = device;

            if (!_skipFGSwapChainCreation &&
                ((State::Instance().activeFgInput == FGInput::Upscaler &&
                  State::Instance().activeFgOutput != FGOutput::NoFG &&
                  State::Instance().activeFgInput != FGInput::NvngxFG) ||
                 PluginInputs::InteropWanted()) &&
                !FGHooks::IsOtherWindowThanFG(hWnd))
            {
                // For dx11 swapchain
                auto hiddenHwnd = CreateHiddenSwapchainWindow();

                ID3D12Device* dx12Device = nullptr;
                ID3D12CommandQueue* dx12Queue = nullptr;

                if (WithDx12::PrepareD3D12ForD3D11(device, D3D_FEATURE_LEVEL_11_0))
                {
                    dx12Device = WithDx12::GetD3D12Device();
                    dx12Queue = WithDx12::GetD3D12CommandQueue();
                }

                if (hiddenHwnd != nullptr && dx12Device != nullptr && dx12Queue != nullptr)
                {
                    DXGI_SWAP_CHAIN_DESC1 realDesc = localDesc;
                    ResolveInteropSize(hWnd, realDesc.Width, realDesc.Height);
                    IDXGISwapChain1* realDx11SwapChain1 = nullptr;
                    HRESULT realScResult = E_FAIL;
                    {
                        ScopedSkipParentWrapping skipParentWrapping {};
                        realScResult = o_CreateSwapChainForHwnd(realFactory, pDevice, hiddenHwnd, &realDesc, nullptr,
                                                                pRestrictToOutput, &realDx11SwapChain1);
                    }

                    DXGI_SWAP_CHAIN_DESC1 fgDesc = localDesc;
                    HRESULT fgScResult = E_FAIL;
                    IDXGISwapChain1* fgSwapChain1 = nullptr;
                    IDXGISwapChain4* fgSwapChain4 = nullptr;
                    bool fgSwapChainIsRealFG = false;
                    const bool tearingSupported = IsTearingSupported(realFactory);

                    if (SUCCEEDED(realScResult) && PrepareDx12InteropDesc1(fgDesc, tearingSupported))
                    {
                        {
                            ScopedSkipFGSCCreation skipFGSCCreation {};
                            PluginInputs::Dx11Scope dx11Scope {};
                            fgScResult = FGHooks::CreateSwapChainForHwnd(
                                realFactory, dx12Queue, hWnd, &fgDesc,
                                pFullscreenDesc != nullptr ? &localFullscreenDesc : nullptr, pRestrictToOutput,
                                &fgSwapChain1);

                            fgSwapChainIsRealFG = SUCCEEDED(fgScResult) && fgSwapChain1 != nullptr;
                        }

                        if (FAILED(fgScResult) || fgSwapChain1 == nullptr)
                        {
                            fgSwapChainIsRealFG = false;

                            LOG_WARN("Dx11wDx12 FG swapchain creation failed: {:X}; creating plain DX12 swapchain",
                                     (UINT) fgScResult);

                            ScopedSkipParentWrapping skipParentWrapping {};
                            fgScResult =
                                o_CreateSwapChainForHwnd(realFactory, dx12Queue, hWnd, &fgDesc,
                                                         pFullscreenDesc != nullptr ? &localFullscreenDesc : nullptr,
                                                         pRestrictToOutput, &fgSwapChain1);
                        }

                        if (SUCCEEDED(fgScResult) && fgSwapChain1 != nullptr)
                            fgSwapChain1->QueryInterface(IID_PPV_ARGS(&fgSwapChain4));
                    }

                    if (SUCCEEDED(realScResult) && realDx11SwapChain1 != nullptr && fgSwapChain4 != nullptr)
                    {
                        ((IDXGISwapChain*) fgSwapChain4)->GetDesc(&State::Instance().currentSwapchainDesc);
                        State::Instance().currentSwapchainDesc.OutputWindow = hWnd;
                        State::Instance().currentRealSwapchain = realDx11SwapChain1;
                        State::Instance().currentFGSwapchain = fgSwapChain4;
                        State::Instance().currentD3D11Device = device;
                        State::Instance().currentD3D12Device = WithDx12::GetD3D12Device();
                        State::Instance().currentCommandQueue = WithDx12::GetD3D12CommandQueue();
                        State::Instance().swapchainInteropApi = SwapchainInteropApi::Dx11wDx12;

                        if (!fgSwapChainIsRealFG)
                            FGHooks::SetDx12InteropPresentSC((IDXGISwapChain*) fgSwapChain4, hWnd);

                        *ppSwapChain = (IDXGISwapChain1*) new Dx11wDx12SC(realDx11SwapChain1, fgSwapChain4, device,
                                                                          hWnd, localDesc.Flags);

                        State::Instance().currentSwapchain = *ppSwapChain;
                        State::Instance().currentWrappedSwapchain = *ppSwapChain;

                        LOG_INFO("Created Dx11wDx12SC HWND: wrapper {:X}, real11 {:X}, fg12 {:X}",
                                 (size_t) *ppSwapChain, (size_t) realDx11SwapChain1, (size_t) fgSwapChain4);

                        realDx11SwapChain1->Release();
                        fgSwapChain4->Release();

                        if (fgSwapChain1 != nullptr)
                            fgSwapChain1->Release();

                        device->Release();
                        return S_OK;
                    }

                    LOG_WARN("Dx11wDx12 HWND swapchain creation failed: real {:X}, fg {:X}", (UINT) realScResult,
                             (UINT) fgScResult);

                    if (realDx11SwapChain1 != nullptr)
                        realDx11SwapChain1->Release();
                    if (fgSwapChain4 != nullptr)
                        fgSwapChain4->Release();
                    if (fgSwapChain1 != nullptr)
                        fgSwapChain1->Release();
                }
            }

            // Legacy DX11 FG path intentionally removed.
            // DX11 FG must now go through Dx11wDx12SC; if interop creation failed, fall back to the normal wrapper path
            // below.

            device->Release();
        }
    }

    HRESULT result = E_FAIL;

    // If FG is disabled or call is coming from FG library
    // Create the DXGI SwapChain and wrap it
    if (_skipFGSwapChainCreation || FAILED(FGSCResult))
    {

        // !_skipFGSwapChainCreation for preventing early enablement flags
        if (!_skipFGSwapChainCreation)
        {
            State::Instance().skipDxgiLoadChecks = true;

            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = true;
        }

        {
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_CreateSwapChainForHwnd(realFactory, pDevice, hWnd, &localDesc,
                                              pFullscreenDesc != nullptr ? &localFullscreenDesc : nullptr,
                                              pRestrictToOutput, ppSwapChain);

            // DXGI can reject our desc changes, the game's own desc works as without Opti
            if (FAILED(result) && (memcmp(&localDesc, pDesc, sizeof(localDesc)) != 0 ||
                                   (pFullscreenDesc != nullptr &&
                                    memcmp(&localFullscreenDesc, pFullscreenDesc, sizeof(localFullscreenDesc)) != 0)))
            {
                LOG_WARN("Failed with modified desc: {:X}, retrying with game's desc", (UINT) result);

                localDesc = *pDesc;

                if (pFullscreenDesc != nullptr)
                    localFullscreenDesc = *pFullscreenDesc;

                result = o_CreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput,
                                                  ppSwapChain);

                if (SUCCEEDED(result) && !FGHooks::IsOtherWindowThanFG(hWnd))
                {
                    State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
                    State::Instance().SCLastFlags = localDesc.Flags;
                    State::Instance().realExclusiveFullscreen =
                        pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed;
                }
            }
        }

        if (!_skipFGSwapChainCreation)
        {
            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = false;

            State::Instance().skipDxgiLoadChecks = false;
        }

        if (SUCCEEDED(result) && ppSwapChain != nullptr && *ppSwapChain != nullptr)
        {
            // Another window's swapchain must not replace the FG swapchain's state
            const bool otherWindow = FGHooks::IsOtherWindowThanFG(hWnd);

            if (!otherWindow)
                State::Instance().swapchainInteropApi = SwapchainInteropApi::None;

            Util::WarnIfProxy(__FUNCTION__, *ppSwapChain);

            // check for SL proxy
            IDXGISwapChain1* realSC = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, *ppSwapChain, (IUnknown**) &realSC))
                realSC = *ppSwapChain;

            if (!otherWindow)
                State::Instance().currentRealSwapchain = realSC;

            IUnknown* readDevice = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, pDevice, (IUnknown**) &readDevice))
                readDevice = pDevice;

            if (Util::GetProcessWindow() == hWnd)
            {
                State::Instance().screenWidth = static_cast<float>(localDesc.Width);
                State::Instance().screenHeight = static_cast<float>(localDesc.Height);
            }

            if (!otherWindow)
                realSC->GetDesc(&State::Instance().currentSwapchainDesc);

            LOG_DEBUG("Created new swapchain: {0:X}, hWnd: {1:X}", (uintptr_t) *ppSwapChain, (uintptr_t) hWnd);

            WrappedIDXGISwapChain4* wrapped;
            if ((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
            {
                *ppSwapChain =
                    new WrappedIDXGISwapChain4(realSC, readDevice, hWnd, localDesc.Flags, false, *ppSwapChain);

                LOG_DEBUG("Created new WrappedIDXGISwapChain4: {0:X}, pDevice: {1:X}", (uintptr_t) *ppSwapChain,
                          (uintptr_t) pDevice);

                if (!otherWindow)
                {
                    if (!_skipFGSwapChainCreation)
                        State::Instance().currentSwapchain = *ppSwapChain;

                    State::Instance().currentWrappedSwapchain = *ppSwapChain;
                }
            }
            else
            {
                wrapped->Release();
            }
        }
        else
        {
            LOG_ERROR("CreateSwapChainForHwnd failed: {:X}", (UINT) result);
        }
    }

    if (firstCall)
    {
        LOG_DEBUG("Unsetting skip FG swapchain creation");
        _skipFGSwapChainCreation = false;
        firstCall = false;
    }

    // The game can release a failed swapchain's queue
    if (FAILED(result))
        State::Instance().currentCommandQueue = prevCommandQueue;

    return result;
}

HRESULT DxgiFactoryHooks::CreateSwapChainForCoreWindow(IDXGIFactory2* realFactory, IUnknown* pDevice, IUnknown* pWindow,
                                                       const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                       IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain)
{
    if (State::Instance().vulkanCreatingSC)
    {
        LOG_WARN("Vulkan is creating swapchain!");

        if (pDesc != nullptr)
            LOG_DEBUG("Width: {}, Height: {}, Format: {}, Flags: {:X}, Count: {}, SkipWrapping: {}", pDesc->Width,
                      pDesc->Height, (UINT) pDesc->Format, pDesc->Flags, pDesc->BufferCount, _skipFGSwapChainCreation);

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        return o_CreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
    }

    if (pDevice == nullptr || pDesc == nullptr)
    {
        LOG_WARN("pDevice or pDesc is nullptr!");
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        return o_CreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
    }

    if (Util::IsOverlaySwapchain(nullptr, pDesc->Width, pDesc->Height))
    {
        LOG_WARN("Overlay call!");

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        return o_CreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
    }

    DXGI_SWAP_CHAIN_DESC1 localDesc {};
    memcpy(&localDesc, pDesc, sizeof(DXGI_SWAP_CHAIN_DESC1));

    LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, SkipWrapping: {}", localDesc.Width, localDesc.Height,
              (UINT) localDesc.Format, localDesc.BufferCount, _skipFGSwapChainCreation);

    // For vsync override, flip model doesn't support MSAA or sRGB buffers
    if (Config::Instance()->OverrideVsync.value_or_default() && localDesc.SampleDesc.Count <= 1 &&
        localDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && localDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    {
        localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        if (localDesc.BufferCount < 2)
            localDesc.BufferCount = 2;
    }

    // No FG swapchain for CoreWindow, so this is another window if one exists
    if (!_skipFGSwapChainCreation)
        FGHooks::ReleaseUnusableFGSwapchain((HWND) pWindow, pDevice);

    const bool otherWindow = FGHooks::IsOtherWindowThanFG((HWND) pWindow);

    if (!otherWindow)
    {
        State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
        State::Instance().SCLastFlags = localDesc.Flags;
        State::Instance().realExclusiveFullscreen = false;
    }

    Util::WarnIfProxy(__FUNCTION__, pDevice);

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> reShadeRealQueue;

    if (_skipFGSwapChainCreation)
        reShadeRealQueue = ReShadeRealQueue(pDevice);

    if (reShadeRealQueue != nullptr)
        pDevice = reShadeRealQueue.Get();

    auto prevCommandQueue = State::Instance().currentCommandQueue;
    ID3D12CommandQueue* cq = nullptr;
    IUnknown* real = nullptr;
    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!Util::CheckForRealObject(__FUNCTION__, cq, &real))
            real = cq;

        if (!otherWindow)
        {
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) real;
            D3D12Hooks::CaptureDevice((ID3D12CommandQueue*) real);
        }

        if (!_skipFGSwapChainCreation && State::Instance().currentD3D12Device != nullptr)
            WithDx12::SetD3D12Objects(State::Instance().currentD3D12Device, State::Instance().currentCommandQueue,
                                      D3D12_COMMAND_LIST_TYPE_DIRECT);
    }

    HRESULT result = E_FAIL;
    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        result =
            o_CreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, &localDesc, pRestrictToOutput, ppSwapChain);

        // DXGI can reject our desc changes, the game's own desc works as without Opti
        if (FAILED(result) && memcmp(&localDesc, pDesc, sizeof(localDesc)) != 0)
        {
            LOG_WARN("Failed with modified desc: {:X}, retrying with game's desc", (UINT) result);

            localDesc = *pDesc;
            result = o_CreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, &localDesc, pRestrictToOutput,
                                                    ppSwapChain);

            if (SUCCEEDED(result) && !otherWindow)
            {
                State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
                State::Instance().SCLastFlags = localDesc.Flags;
            }
        }
    }

    if (SUCCEEDED(result) && ppSwapChain != nullptr && *ppSwapChain != nullptr)
    {
        Util::WarnIfProxy(__FUNCTION__, *ppSwapChain);

        // check for SL proxy
        IDXGISwapChain* realSC = nullptr;
        if (!Util::CheckForRealObject(__FUNCTION__, *ppSwapChain, (IUnknown**) &realSC))
            realSC = *ppSwapChain;

        if (!otherWindow)
            State::Instance().currentRealSwapchain = realSC;

        IUnknown* readDevice = nullptr;
        if (!Util::CheckForRealObject(__FUNCTION__, pDevice, (IUnknown**) &readDevice))
            readDevice = pDevice;

        if (!otherWindow)
        {
            realSC->GetDesc(&State::Instance().currentSwapchainDesc);

            State::Instance().screenWidth = static_cast<float>(localDesc.Width);
            State::Instance().screenHeight = static_cast<float>(localDesc.Height);
        }

        LOG_DEBUG("Created new swapchain: {0:X}, hWnd: {1:X}", (UINT64) *ppSwapChain, (UINT64) pWindow);

        WrappedIDXGISwapChain4* wrapped;
        if ((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
        {
            *ppSwapChain =
                new WrappedIDXGISwapChain4(realSC, readDevice, (HWND) pWindow, localDesc.Flags, true, *ppSwapChain);

            if (!otherWindow)
            {
                if (!_skipFGSwapChainCreation)
                    State::Instance().currentSwapchain = *ppSwapChain;

                State::Instance().currentWrappedSwapchain = *ppSwapChain;
            }

            LOG_DEBUG("Created new WrappedIDXGISwapChain4: {0:X}, pDevice: {1:X}", (UINT64) *ppSwapChain,
                      (UINT64) pDevice);
        }
        else
        {
            wrapped->Release();
        }
    }

    // The game can release a failed swapchain's queue
    if (FAILED(result))
        State::Instance().currentCommandQueue = prevCommandQueue;

    return result;
}

HRESULT DxgiFactoryHooks::DLSSGCreateSwapChain(IDXGIFactory* realFactory, IUnknown* pDevice,
                                               DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
{
    *ppSwapChain = nullptr;

    if (State::Instance().vulkanCreatingSC)
    {
        LOG_WARN("Vulkan is creating swapchain!");

        if (pDesc != nullptr)
            LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, Hwnd: {:X}, Windowed: {}, SkipWrapping: {}",
                      pDesc->BufferDesc.Width, pDesc->BufferDesc.Height, (UINT) pDesc->BufferDesc.Format,
                      pDesc->BufferCount, (SIZE_T) pDesc->OutputWindow, pDesc->Windowed, _skipFGSwapChainCreation);

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        ScopedSkipParentWrapping skipParentWrapping {};

        auto res = o_DLSSGCreateSwapChain(realFactory, pDevice, pDesc, ppSwapChain);
        return res;
    }

    if (pDevice == nullptr || pDesc == nullptr)
    {
        LOG_WARN("pDevice or pDesc is nullptr!");

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        ScopedSkipParentWrapping skipParentWrapping {};

        auto res = o_DLSSGCreateSwapChain(realFactory, pDevice, pDesc, ppSwapChain);
        return res;
    }

    if (Util::IsOverlaySwapchain(pDesc->OutputWindow, pDesc->BufferDesc.Width, pDesc->BufferDesc.Height))
    {
        LOG_WARN("Overlay call!");

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        ScopedSkipParentWrapping skipParentWrapping {};

        auto res = o_DLSSGCreateSwapChain(realFactory, pDevice, pDesc, ppSwapChain);
        return res;
    }

    DXGI_SWAP_CHAIN_DESC localDesc {};
    memcpy(&localDesc, pDesc, sizeof(DXGI_SWAP_CHAIN_DESC));

    LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, Flags: {:X}, Hwnd: {:X}, Windowed: {}, SkipWrapping: {}",
              localDesc.BufferDesc.Width, localDesc.BufferDesc.Height, (UINT) localDesc.BufferDesc.Format,
              localDesc.BufferCount, localDesc.Flags, (SIZE_T) localDesc.OutputWindow, localDesc.Windowed,
              _skipFGSwapChainCreation);

    if (!_skipFGSwapChainCreation)
        FGHooks::ReleaseUnusableFGSwapchain(localDesc.OutputWindow, pDevice);

    if (State::Instance().activeFgOutput == FGOutput::XeFG &&
        Config::Instance()->FGXeFGForceBorderless.value_or_default())
    {
        // Nested call from the FG library is windowed, keep the outer request
        if (!_skipFGSwapChainCreation && !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
            State::Instance().SCExclusiveFullscreenRequested = !localDesc.Windowed;
        localDesc.Windowed = true;

        localDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        localDesc.BufferDesc.Scaling = DXGI_MODE_SCALING_STRETCHED;
    }

    // For vsync override
    if (!localDesc.Windowed && !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
    {
        LOG_INFO("Game is creating fullscreen swapchain, disabled V-Sync overrides");
        Config::Instance()->OverrideVsync.set_volatile_value(false);
    }

    // Flip model doesn't support MSAA or sRGB buffers
    if (Config::Instance()->OverrideVsync.value_or_default() && localDesc.SampleDesc.Count <= 1 &&
        localDesc.BufferDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        localDesc.BufferDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    {
        localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        if (localDesc.BufferCount < 2)
            localDesc.BufferCount = 2;
    }

    if (!FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
    {
        State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
        State::Instance().SCLastFlags = localDesc.Flags;
        State::Instance().realExclusiveFullscreen = !localDesc.Windowed;
    }

#ifdef DETAILED_SC_LOGS
    LOG_TRACE("localDesc.BufferCount: {}", localDesc.BufferCount);
    LOG_TRACE("localDesc.BufferDesc.Format: {}", magic_enum::enum_name(localDesc.BufferDesc.Format));
    LOG_TRACE("localDesc.BufferDesc.Height: {}", localDesc.BufferDesc.Height);
    LOG_TRACE("localDesc.BufferDesc.RefreshRate.Denominator: {}", localDesc.BufferDesc.RefreshRate.Denominator);
    LOG_TRACE("localDesc.BufferDesc.RefreshRate.Numerator: {}", localDesc.BufferDesc.RefreshRate.Numerator);
    LOG_TRACE("localDesc.BufferDesc.Scaling: {}", magic_enum::enum_name(localDesc.BufferDesc.Scaling));
    LOG_TRACE("localDesc.BufferDesc.ScanlineOrdering: {}",
              magic_enum::enum_name(localDesc.BufferDesc.ScanlineOrdering));
    LOG_TRACE("localDesc.BufferDesc.Width: {}", localDesc.BufferDesc.Width);
    LOG_TRACE("localDesc.BufferUsage: {}", localDesc.BufferUsage);
    LOG_TRACE("localDesc.Flags: {}", localDesc.Flags);
    LOG_TRACE("localDesc.OutputWindow: {}", (UINT64) localDesc.OutputWindow);
    LOG_TRACE("localDesc.SampleDesc.Count: {}", localDesc.SampleDesc.Count);
    LOG_TRACE("localDesc.SampleDesc.Quality: {}", localDesc.SampleDesc.Quality);
    LOG_TRACE("localDesc.SwapEffect: {}", magic_enum::enum_name(localDesc.SwapEffect));
    LOG_TRACE("localDesc.Windowed: {}", localDesc.Windowed);
#endif //

    // Check for SL proxy, get real queue
    auto prevCommandQueue = State::Instance().currentCommandQueue;
    ID3D12CommandQueue* cq = nullptr;
    IUnknown* real = nullptr;
    HRESULT FGSCResult = E_NOTIMPL;

    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!Util::CheckForRealObject(__FUNCTION__, cq, &real))
            real = cq;

        if (!FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
        {
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) real;
            D3D12Hooks::CaptureDevice((ID3D12CommandQueue*) real);
        }

        if (!_skipFGSwapChainCreation && State::Instance().currentD3D12Device != nullptr)
            WithDx12::SetD3D12Objects(State::Instance().currentD3D12Device, State::Instance().currentCommandQueue,
                                      D3D12_COMMAND_LIST_TYPE_DIRECT);

        // Create FG SwapChain
        if (!_skipFGSwapChainCreation)
        {
            ScopedSkipFGSCCreation skipFGSCCreation {};
            FGSCResult = FGHooks::CreateSwapChain(realFactory, real, &localDesc, ppSwapChain);

            if (SUCCEEDED(FGSCResult))
            {
                State::Instance().currentSwapchainDesc = localDesc;
                return FGSCResult;
            }
        }
    }
    else
    {
        LOG_INFO("Failed to get ID3D12CommandQueue from pDevice, creating Dx11 swapchain!");

        ID3D11Device* device = nullptr;

        if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
        {
            D3D11Hooks::HookToDevice(device);
            device->Release();

            // Update current D3D11 device and adapter
            if (State::Instance().currentD3D11Device != device)
            {
                State::Instance().currentD3D11Device = device;

                IDXGIDevice* dxgiDevice = nullptr;
                if (device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)) == S_OK)
                {
                    IDXGIAdapter* adapter = nullptr;
                    if (dxgiDevice->GetAdapter(&adapter) == S_OK)
                        adapter->Release();

                    dxgiDevice->Release();
                }
            }

            // Legacy DX11 FG path intentionally removed.
            // DX11 FG must now go through Dx11wDx12SC; if interop creation failed, fall back to the normal wrapper path
            // below.
        }
    }

    HRESULT result = E_FAIL;

    // If FG is disabled or call is coming from FG library
    // Create the DXGI SwapChain and wrap it
    if (_skipFGSwapChainCreation || FAILED(FGSCResult))
    {
        // !_skipFGSwapChainCreation for preventing early enablement flags
        if (!_skipFGSwapChainCreation)
        {
            State::Instance().skipDxgiLoadChecks = true;

            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = true;
        }

        {
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_DLSSGCreateSwapChain(realFactory, pDevice, &localDesc, ppSwapChain);

            // DXGI can reject our desc changes, the game's own desc works as without Opti
            if (FAILED(result) && memcmp(&localDesc, pDesc, sizeof(localDesc)) != 0)
            {
                LOG_WARN("Failed with modified desc: {:X}, retrying with game's desc", (UINT) result);

                localDesc = *pDesc;
                result = o_DLSSGCreateSwapChain(realFactory, pDevice, &localDesc, ppSwapChain);

                if (SUCCEEDED(result) && !FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow))
                {
                    State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
                    State::Instance().SCLastFlags = localDesc.Flags;
                    State::Instance().realExclusiveFullscreen = !localDesc.Windowed;
                }
            }
        }

        if (!_skipFGSwapChainCreation)
        {
            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = false;

            State::Instance().skipDxgiLoadChecks = false;
        }

        if (SUCCEEDED(result) && ppSwapChain != nullptr && *ppSwapChain != nullptr)
        {
            // Another window's swapchain must not replace the FG swapchain's state
            const bool otherWindow = FGHooks::IsOtherWindowThanFG(localDesc.OutputWindow);

            if (!otherWindow)
                State::Instance().currentSwapchainDesc = localDesc;

            // Check for SL proxy
            IDXGISwapChain* realSC = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, *ppSwapChain, (IUnknown**) &realSC))
                realSC = *ppSwapChain;

            if (!otherWindow)
                State::Instance().currentRealSwapchain = realSC;

            IUnknown* realDevice = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, pDevice, (IUnknown**) &realDevice))
                realDevice = pDevice;

            if (Util::GetProcessWindow() == localDesc.OutputWindow)
            {
                State::Instance().screenWidth = static_cast<float>(localDesc.BufferDesc.Width);
                State::Instance().screenHeight = static_cast<float>(localDesc.BufferDesc.Height);
            }

            LOG_DEBUG("Created new swapchain: {0:X}, hWnd: {1:X}", (UINT64) *ppSwapChain,
                      (UINT64) localDesc.OutputWindow);

            WrappedIDXGISwapChain4* wrapped;
            if ((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
            {
                *ppSwapChain = new WrappedIDXGISwapChain4(realSC, realDevice, localDesc.OutputWindow, localDesc.Flags,
                                                          false, *ppSwapChain);

                if (!otherWindow)
                {
                    // Set as currentSwapchain is FG is disabled
                    if (!_skipFGSwapChainCreation)
                        State::Instance().currentSwapchain = *ppSwapChain;

                    State::Instance().currentWrappedSwapchain = *ppSwapChain;
                }

                LOG_DEBUG("Created new WrappedIDXGISwapChain4: {:X}, pDevice: {:X}", (size_t) *ppSwapChain,
                          (size_t) pDevice);
            }
            else
            {
                wrapped->Release();
            }
        }
    }
    else
    {
        LOG_ERROR("CreateSwapChain failed: {:X}", (UINT) result);
    }

    // The game can release a failed swapchain's queue
    if (FAILED(result))
        State::Instance().currentCommandQueue = prevCommandQueue;

    return result;
}

HRESULT DxgiFactoryHooks::DLSSGCreateSwapChainForHwnd(IDXGIFactory2* realFactory, IUnknown* pDevice, HWND hWnd,
                                                      const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                      IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain)
{
    *ppSwapChain = nullptr;

    static bool firstCall = static_cast<bool>(State::Instance().gameQuirks & GameQuirk::NoFSRFGFirstSwapchain);
    if (firstCall)
    {
        LOG_DEBUG("Skipping FG swapchain creation");
        _skipFGSwapChainCreation = true;
    }

    if (State::Instance().vulkanCreatingSC)
    {
        LOG_WARN("Vulkan is creating swapchain!");
        HRESULT result;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            ScopedSkipParentWrapping skipParentWrapping {};

            result = o_DLSSGCreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc,
                                                   pRestrictToOutput, ppSwapChain);
        }

        if (firstCall)
            _skipFGSwapChainCreation = false;

        return result;
    }

    if (pDevice == nullptr || pDesc == nullptr)
    {
        LOG_WARN("pDevice or pDesc is nullptr!");
        HRESULT result;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_DLSSGCreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc,
                                                   pRestrictToOutput, ppSwapChain);
        }

        if (firstCall)
            _skipFGSwapChainCreation = false;

        return result;
    }

    if (Util::IsOverlaySwapchain(hWnd, pDesc->Width, pDesc->Height))
    {
        LOG_WARN("Overlay call!");
        HRESULT result;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_DLSSGCreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc,
                                                   pRestrictToOutput, ppSwapChain);
        }

        if (firstCall)
            _skipFGSwapChainCreation = false;

        return result;
    }

    DXGI_SWAP_CHAIN_DESC1 localDesc {};
    memcpy(&localDesc, pDesc, sizeof(DXGI_SWAP_CHAIN_DESC1));

    LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, Flags: {:X}, Hwnd: {:X}, SkipWrapping: {}",
              localDesc.Width, localDesc.Height, (UINT) localDesc.Format, localDesc.BufferCount, localDesc.Flags,
              (size_t) hWnd, _skipFGSwapChainCreation);

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFullscreenDesc {};

    if (pFullscreenDesc != nullptr)
        memcpy(&localFullscreenDesc, pFullscreenDesc, sizeof(DXGI_SWAP_CHAIN_FULLSCREEN_DESC));

    if (!_skipFGSwapChainCreation)
        FGHooks::ReleaseUnusableFGSwapchain(hWnd, pDevice);

    if (State::Instance().activeFgOutput == FGOutput::XeFG &&
        Config::Instance()->FGXeFGForceBorderless.value_or_default())
    {
        // Nested call from the FG library is windowed, keep the outer request
        if (!_skipFGSwapChainCreation && !FGHooks::IsOtherWindowThanFG(hWnd))
            State::Instance().SCExclusiveFullscreenRequested =
                pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed;
        localFullscreenDesc.Windowed = true;

        localDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        localDesc.Scaling = DXGI_SCALING_STRETCH;
    }

    // For vsync override
    if (pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed && !FGHooks::IsOtherWindowThanFG(hWnd))
    {
        LOG_INFO("Game is creating fullscreen swapchain, disabled V-Sync overrides");
        Config::Instance()->OverrideVsync.set_volatile_value(false);
    }

    // Flip model doesn't support MSAA or sRGB buffers
    if (Config::Instance()->OverrideVsync.value_or_default() && localDesc.SampleDesc.Count <= 1 &&
        localDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && localDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    {
        localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        if (localDesc.BufferCount < 2)
            localDesc.BufferCount = 2;
    }

    if (!FGHooks::IsOtherWindowThanFG(hWnd))
    {
        State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
        State::Instance().SCLastFlags = localDesc.Flags;
        State::Instance().realExclusiveFullscreen = pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed;
    }

#ifdef VER_PRE_RELEASE
    LOG_TRACE("localDesc.AlphaMode : {}", magic_enum::enum_name(localDesc.AlphaMode));
    LOG_TRACE("localDesc.BufferCount : {}", localDesc.BufferCount);
    LOG_TRACE("localDesc.BufferUsage : {}", localDesc.BufferUsage);
    LOG_TRACE("localDesc.Flags : {}", localDesc.Flags);
    LOG_TRACE("localDesc.Format : {}", magic_enum::enum_name(localDesc.Format));
    LOG_TRACE("localDesc.Height : {}", localDesc.Height);
    LOG_TRACE("localDesc.SampleDesc.Count : {}", localDesc.SampleDesc.Count);
    LOG_TRACE("localDesc.SampleDesc.Quality : {}", localDesc.SampleDesc.Quality);
    LOG_TRACE("localDesc.Scaling : {}", magic_enum::enum_name(localDesc.Scaling));
    LOG_TRACE("localDesc.Stereo : {}", localDesc.Stereo);

    if (pFullscreenDesc != nullptr)
    {
        LOG_TRACE("localFullscreenDesc.RefreshRate.Denominator : {}", localFullscreenDesc.RefreshRate.Denominator);
        LOG_TRACE("localFullscreenDesc.RefreshRate.Numerator : {}", localFullscreenDesc.RefreshRate.Numerator);
        LOG_TRACE("localFullscreenDesc.Scaling : {}", magic_enum::enum_name(localFullscreenDesc.Scaling));
        LOG_TRACE("localFullscreenDesc.ScanlineOrdering : {}",
                  magic_enum::enum_name(localFullscreenDesc.ScanlineOrdering));
        LOG_TRACE("localFullscreenDesc.Windowed : {}", localFullscreenDesc.Windowed);
    }
#endif

    // Check for SL proxy, get real queue
    auto prevCommandQueue = State::Instance().currentCommandQueue;
    ID3D12CommandQueue* cq = nullptr;
    IUnknown* real = nullptr;
    HRESULT FGSCResult = E_NOTIMPL;

    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!Util::CheckForRealObject(__FUNCTION__, cq, &real))
            real = cq;

        if (!FGHooks::IsOtherWindowThanFG(hWnd))
        {
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) real;
            D3D12Hooks::CaptureDevice((ID3D12CommandQueue*) real);
        }

        if (!_skipFGSwapChainCreation && State::Instance().currentD3D12Device != nullptr)
            WithDx12::SetD3D12Objects(State::Instance().currentD3D12Device, State::Instance().currentCommandQueue,
                                      D3D12_COMMAND_LIST_TYPE_DIRECT);

        // Create FG SwapChain
        if (!_skipFGSwapChainCreation)
        {
            ScopedSkipFGSCCreation skipFGSCCreation {};
            FGSCResult = FGHooks::CreateSwapChainForHwnd(realFactory, real, hWnd, &localDesc,
                                                         pFullscreenDesc != nullptr ? &localFullscreenDesc : nullptr,
                                                         pRestrictToOutput, ppSwapChain);

            if (SUCCEEDED(FGSCResult))
            {
                ((IDXGISwapChain*) *ppSwapChain)->GetDesc(&State::Instance().currentSwapchainDesc);
                return FGSCResult;
            }
        }
    }
    else
    {
        LOG_INFO("Failed to get ID3D12CommandQueue from pDevice, creating Dx11 swapchain!");

        ID3D11Device* device = nullptr;

        if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
        {
            D3D11Hooks::HookToDevice(device);

            device->Release();

            // Update current D3D11 device and adapter
            if (State::Instance().currentD3D11Device != device)
            {
                State::Instance().currentD3D11Device = device;

                IDXGIDevice* dxgiDevice = nullptr;
                if (device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)) == S_OK)
                {
                    IDXGIAdapter* adapter = nullptr;
                    if (dxgiDevice->GetAdapter(&adapter) == S_OK)
                        adapter->Release();

                    dxgiDevice->Release();
                }
            }

            // Legacy DX11 FG path intentionally removed.
            // DX11 FG must now go through Dx11wDx12SC; if interop creation failed, fall back to the normal wrapper path
            // below.
        }
    }

    HRESULT result = E_FAIL;

    // If FG is disabled or call is coming from FG library
    // Create the DXGI SwapChain and wrap it
    if (_skipFGSwapChainCreation || FAILED(FGSCResult))
    {

        // !_skipFGSwapChainCreation for preventing early enablement flags
        if (!_skipFGSwapChainCreation)
        {
            State::Instance().skipDxgiLoadChecks = true;

            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = true;
        }

        {
            ScopedSkipParentWrapping skipParentWrapping {};
            result = o_DLSSGCreateSwapChainForHwnd(realFactory, pDevice, hWnd, &localDesc,
                                                   pFullscreenDesc != nullptr ? &localFullscreenDesc : nullptr,
                                                   pRestrictToOutput, ppSwapChain);

            // DXGI can reject our desc changes, the game's own desc works as without Opti
            if (FAILED(result) && (memcmp(&localDesc, pDesc, sizeof(localDesc)) != 0 ||
                                   (pFullscreenDesc != nullptr &&
                                    memcmp(&localFullscreenDesc, pFullscreenDesc, sizeof(localFullscreenDesc)) != 0)))
            {
                LOG_WARN("Failed with modified desc: {:X}, retrying with game's desc", (UINT) result);

                localDesc = *pDesc;

                if (pFullscreenDesc != nullptr)
                    localFullscreenDesc = *pFullscreenDesc;

                result = o_DLSSGCreateSwapChainForHwnd(realFactory, pDevice, hWnd, pDesc, pFullscreenDesc,
                                                       pRestrictToOutput, ppSwapChain);

                if (SUCCEEDED(result) && !FGHooks::IsOtherWindowThanFG(hWnd))
                {
                    State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
                    State::Instance().SCLastFlags = localDesc.Flags;
                    State::Instance().realExclusiveFullscreen =
                        pFullscreenDesc != nullptr && !localFullscreenDesc.Windowed;
                }
            }
        }

        if (!_skipFGSwapChainCreation)
        {
            if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
                State::Instance().skipHeapCapture = false;

            State::Instance().skipDxgiLoadChecks = false;
        }

        if (SUCCEEDED(result) && ppSwapChain != nullptr && *ppSwapChain != nullptr)
        {
            // Another window's swapchain must not replace the FG swapchain's state
            const bool otherWindow = FGHooks::IsOtherWindowThanFG(hWnd);

            // check for SL proxy
            IDXGISwapChain1* realSC = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, *ppSwapChain, (IUnknown**) &realSC))
                realSC = *ppSwapChain;

            if (!otherWindow)
                State::Instance().currentRealSwapchain = realSC;

            IUnknown* readDevice = nullptr;
            if (!Util::CheckForRealObject(__FUNCTION__, pDevice, (IUnknown**) &readDevice))
                readDevice = pDevice;

            if (Util::GetProcessWindow() == hWnd)
            {
                State::Instance().screenWidth = static_cast<float>(localDesc.Width);
                State::Instance().screenHeight = static_cast<float>(localDesc.Height);
            }

            if (!otherWindow)
                realSC->GetDesc(&State::Instance().currentSwapchainDesc);

            LOG_DEBUG("Created new swapchain: {0:X}, hWnd: {1:X}", (uintptr_t) *ppSwapChain, (uintptr_t) hWnd);

            WrappedIDXGISwapChain4* wrapped;
            if ((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
            {
                *ppSwapChain =
                    new WrappedIDXGISwapChain4(realSC, readDevice, hWnd, localDesc.Flags, false, *ppSwapChain);
                LOG_DEBUG("Created new WrappedIDXGISwapChain4: {0:X}, pDevice: {1:X}", (uintptr_t) *ppSwapChain,
                          (uintptr_t) pDevice);

                if (!otherWindow)
                {
                    if (!_skipFGSwapChainCreation)
                        State::Instance().currentSwapchain = *ppSwapChain;

                    State::Instance().currentWrappedSwapchain = *ppSwapChain;
                }
            }
            else
            {
                wrapped->Release();
            }
        }
        else
        {
            LOG_ERROR("CreateSwapChainForHwnd failed: {:X}", (UINT) result);
        }
    }

    if (firstCall)
    {
        LOG_DEBUG("Unsetting skip FG swapchain creation");
        _skipFGSwapChainCreation = false;
        firstCall = false;
    }

    // The game can release a failed swapchain's queue
    if (FAILED(result))
        State::Instance().currentCommandQueue = prevCommandQueue;

    return result;
}

HRESULT DxgiFactoryHooks::DLSSGCreateSwapChainForCoreWindow(IDXGIFactory2* realFactory, IUnknown* pDevice,
                                                            IUnknown* pWindow, const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                            IDXGIOutput* pRestrictToOutput,
                                                            IDXGISwapChain1** ppSwapChain)
{
    if (State::Instance().vulkanCreatingSC)
    {
        LOG_WARN("Vulkan is creating swapchain!");

        if (pDesc != nullptr)
            LOG_DEBUG("Width: {}, Height: {}, Format: {}, Flags: {:X}, Count: {}, SkipWrapping: {}", pDesc->Width,
                      pDesc->Height, (UINT) pDesc->Format, pDesc->Flags, pDesc->BufferCount, _skipFGSwapChainCreation);

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        return o_DLSSGCreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, pDesc, pRestrictToOutput,
                                                   ppSwapChain);
    }

    if (pDevice == nullptr || pDesc == nullptr)
    {
        LOG_WARN("pDevice or pDesc is nullptr!");
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        return o_DLSSGCreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, pDesc, pRestrictToOutput,
                                                   ppSwapChain);
    }

    if (Util::IsOverlaySwapchain(nullptr, pDesc->Width, pDesc->Height))
    {
        LOG_WARN("Overlay call!");

        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        return o_DLSSGCreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, pDesc, pRestrictToOutput,
                                                   ppSwapChain);
    }

    DXGI_SWAP_CHAIN_DESC1 localDesc {};
    memcpy(&localDesc, pDesc, sizeof(DXGI_SWAP_CHAIN_DESC1));

    LOG_DEBUG("Width: {}, Height: {}, Format: {}, Count: {}, SkipWrapping: {}", localDesc.Width, localDesc.Height,
              (UINT) localDesc.Format, localDesc.BufferCount, _skipFGSwapChainCreation);

    // For vsync override, flip model doesn't support MSAA or sRGB buffers
    if (Config::Instance()->OverrideVsync.value_or_default() && localDesc.SampleDesc.Count <= 1 &&
        localDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && localDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    {
        localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        if (localDesc.BufferCount < 2)
            localDesc.BufferCount = 2;
    }

    // No FG swapchain for CoreWindow, so this is another window if one exists
    if (!_skipFGSwapChainCreation)
        FGHooks::ReleaseUnusableFGSwapchain((HWND) pWindow, pDevice);

    const bool otherWindow = FGHooks::IsOtherWindowThanFG((HWND) pWindow);

    if (!otherWindow)
    {
        State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
        State::Instance().SCLastFlags = localDesc.Flags;
        State::Instance().realExclusiveFullscreen = false;
    }

    auto prevCommandQueue = State::Instance().currentCommandQueue;
    ID3D12CommandQueue* cq = nullptr;
    IUnknown* real = nullptr;
    if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!Util::CheckForRealObject(__FUNCTION__, cq, &real))
            real = cq;

        if (!otherWindow)
        {
            State::Instance().currentCommandQueue = (ID3D12CommandQueue*) real;
            D3D12Hooks::CaptureDevice((ID3D12CommandQueue*) real);
        }

        if (!_skipFGSwapChainCreation && State::Instance().currentD3D12Device != nullptr)
            WithDx12::SetD3D12Objects(State::Instance().currentD3D12Device, State::Instance().currentCommandQueue,
                                      D3D12_COMMAND_LIST_TYPE_DIRECT);
    }

    HRESULT result = E_FAIL;
    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        result = o_DLSSGCreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, &localDesc, pRestrictToOutput,
                                                     ppSwapChain);

        // DXGI can reject our desc changes, the game's own desc works as without Opti
        if (FAILED(result) && memcmp(&localDesc, pDesc, sizeof(localDesc)) != 0)
        {
            LOG_WARN("Failed with modified desc: {:X}, retrying with game's desc", (UINT) result);

            localDesc = *pDesc;
            result = o_DLSSGCreateSwapChainForCoreWindow(realFactory, pDevice, pWindow, &localDesc, pRestrictToOutput,
                                                         ppSwapChain);

            if (SUCCEEDED(result) && !otherWindow)
            {
                State::Instance().SCAllowTearing = (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) > 0;
                State::Instance().SCLastFlags = localDesc.Flags;
            }
        }
    }

    if (SUCCEEDED(result) && ppSwapChain != nullptr && *ppSwapChain != nullptr)
    {
        // check for SL proxy
        IDXGISwapChain* realSC = nullptr;
        if (!Util::CheckForRealObject(__FUNCTION__, *ppSwapChain, (IUnknown**) &realSC))
            realSC = *ppSwapChain;

        if (!otherWindow)
            State::Instance().currentRealSwapchain = realSC;

        IUnknown* readDevice = nullptr;
        if (!Util::CheckForRealObject(__FUNCTION__, pDevice, (IUnknown**) &readDevice))
            readDevice = pDevice;

        if (!otherWindow)
        {
            realSC->GetDesc(&State::Instance().currentSwapchainDesc);

            State::Instance().screenWidth = static_cast<float>(localDesc.Width);
            State::Instance().screenHeight = static_cast<float>(localDesc.Height);
        }

        LOG_DEBUG("Created new swapchain: {0:X}, hWnd: {1:X}", (UINT64) *ppSwapChain, (UINT64) pWindow);

        WrappedIDXGISwapChain4* wrapped;
        if ((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&wrapped)) != S_OK)
        {
            *ppSwapChain =
                new WrappedIDXGISwapChain4(realSC, readDevice, (HWND) pWindow, localDesc.Flags, true, *ppSwapChain);

            if (!otherWindow)
            {
                if (!_skipFGSwapChainCreation)
                    State::Instance().currentSwapchain = *ppSwapChain;

                State::Instance().currentWrappedSwapchain = *ppSwapChain;
            }

            LOG_DEBUG("Created new WrappedIDXGISwapChain4: {0:X}, pDevice: {1:X}", (UINT64) *ppSwapChain,
                      (UINT64) pDevice);
        }
        else
        {
            wrapped->Release();
        }
    }

    // The game can release a failed swapchain's queue
    if (FAILED(result))
        State::Instance().currentCommandQueue = prevCommandQueue;

    return result;
}

HRESULT DxgiFactoryHooks::EnumAdapters(IDXGIFactory* realFactory, UINT Adapter, IDXGIAdapter** ppAdapter)
{
    HRESULT result = S_FALSE;

    if (State::Instance().skipDxgiLoadChecks)
        return o_EnumAdapters(realFactory, Adapter, ppAdapter);

    if (Config::Instance()->PreferFirstDedicatedGpu.value_or_default() && Adapter > 0)
    {
        LOG_DEBUG("{}, returning not found", Adapter);
        return DXGI_ERROR_NOT_FOUND;
    }

    IDXGIFactory6* factory6 = nullptr;
    if (realFactory->QueryInterface(IID_PPV_ARGS(&factory6)) == S_OK && factory6 != nullptr)
    {
        auto allGpus = IdentifyGpu::getAllGpus();
        if (Adapter < allGpus.size())
        {
            LOG_DEBUG("Trying to select: {}", allGpus[Adapter].name);

            auto gpuLuid = allGpus[Adapter].luid;

            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            result = o_EnumAdapterByLuid(factory6, gpuLuid, IID_PPV_ARGS(ppAdapter));
        }
        // Empty while GPUs are being detected, other mods can enumerate from inside the detection
        else if (allGpus.empty())
        {
            auto preference = Config::Instance()->PreferDedicatedGpu.value_or_default()
                                  ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
                                  : DXGI_GPU_PREFERENCE_UNSPECIFIED;

            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            result =
                factory6->EnumAdapterByGpuPreference(Adapter, preference, __uuidof(IDXGIAdapter), (void**) ppAdapter);
        }
        else
            result = DXGI_ERROR_NOT_FOUND;

        factory6->Release();
    }

    if (result != S_OK && result != DXGI_ERROR_NOT_FOUND)
    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        result = o_EnumAdapters(realFactory, Adapter, ppAdapter);
    }

    if (result == S_OK)
        DxgiSpoofing::AttachToAdapter(*ppAdapter);

#if _DEBUG
    LOG_TRACE("result: {:X}, Adapter: {}, pAdapter: {:X}", (UINT) result, Adapter, (uintptr_t) *ppAdapter);
#endif

    return result;
}

HRESULT DxgiFactoryHooks::EnumAdapters1(IDXGIFactory1* realFactory, UINT Adapter, IDXGIAdapter1** ppAdapter)
{
    HRESULT result = S_FALSE;

    if (State::Instance().skipDxgiLoadChecks)
        return o_EnumAdapters1(realFactory, Adapter, ppAdapter);

    if (Config::Instance()->PreferFirstDedicatedGpu.value_or_default() && Adapter > 0)
    {
        LOG_DEBUG("{}, returning not found", Adapter);
        return DXGI_ERROR_NOT_FOUND;
    }

    IDXGIFactory6* factory6 = nullptr;
    if (realFactory->QueryInterface(IID_PPV_ARGS(&factory6)) == S_OK && factory6 != nullptr)
    {
        auto allGpus = IdentifyGpu::getAllGpus();
        if (Adapter < allGpus.size())
        {
            LOG_DEBUG("Trying to select: {}", allGpus[Adapter].name);

            auto gpuLuid = allGpus[Adapter].luid;

            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            result = o_EnumAdapterByLuid(factory6, gpuLuid, IID_PPV_ARGS(ppAdapter));
        }
        // Empty while GPUs are being detected, other mods can enumerate from inside the detection
        else if (allGpus.empty())
        {
            auto preference = Config::Instance()->PreferDedicatedGpu.value_or_default()
                                  ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
                                  : DXGI_GPU_PREFERENCE_UNSPECIFIED;

            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
            result =
                factory6->EnumAdapterByGpuPreference(Adapter, preference, __uuidof(IDXGIAdapter1), (void**) ppAdapter);
        }
        else
            result = DXGI_ERROR_NOT_FOUND;

        factory6->Release();
    }

    if (result != S_OK && result != DXGI_ERROR_NOT_FOUND)
    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        result = o_EnumAdapters1(realFactory, Adapter, ppAdapter);
    }

    if (result == S_OK)
        DxgiSpoofing::AttachToAdapter(*ppAdapter);

#if _DEBUG
    LOG_TRACE("result: {:X}, Adapter: {}, pAdapter: {:X}", (UINT) result, Adapter, (uintptr_t) *ppAdapter);
#endif

    return result;
}

HRESULT DxgiFactoryHooks::EnumAdapterByLuid(IDXGIFactory4* realFactory, LUID AdapterLuid, REFIID riid,
                                            void** ppvAdapter)
{
    HRESULT result;
    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        result = o_EnumAdapterByLuid(realFactory, AdapterLuid, riid, ppvAdapter);
    }

    if (result == S_OK)
        DxgiSpoofing::AttachToAdapter((IUnknown*) *ppvAdapter);

#if _DEBUG
    LOG_TRACE("result: {:X}, pAdapter: {:X}", (UINT) result, (uintptr_t) *ppvAdapter);
#endif

    return result;
}

HRESULT DxgiFactoryHooks::EnumAdapterByGpuPreference(IDXGIFactory6* realFactory, UINT Adapter,
                                                     DXGI_GPU_PREFERENCE GpuPreference, REFIID riid, void** ppvAdapter)
{
    HRESULT result;

    {
        ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};
        result = o_EnumAdapterByGpuPreference(realFactory, Adapter, GpuPreference, riid, ppvAdapter);
    }

    // Log because that's not something we usually expect
    if (GpuPreference & DXGI_GPU_PREFERENCE_MINIMUM_POWER)
        LOG_WARN("Game asked for minimum power GPU");

    if (result == S_OK)
        DxgiSpoofing::AttachToAdapter((IUnknown*) *ppvAdapter);

#if _DEBUG
    LOG_TRACE("result: {:X}, Adapter: {}, pAdapter: {:X}", (UINT) result, Adapter, (uintptr_t) *ppvAdapter);
#endif

    return result;
}
