#pragma once
#include "SysUtils.h"
#include <State.h>
#include <dxgi1_6.h>
#include <d3d12.h>

#include "Hook_Utils.h"

class FGHooks
{
  public:
    static HRESULT CreateSwapChain(IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                   IDXGISwapChain** ppSwapChain);

    static HRESULT CreateSwapChainForHwnd(IDXGIFactory* This, IUnknown* pDevice, HWND hWnd,
                                          DXGI_SWAP_CHAIN_DESC1* pDesc,
                                          DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                          IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain);

    // Registers a real FG swapchain created through FGHooks::CreateSwapChain*().
    static void SetFGSwapchain(IDXGISwapChain* pSwapChain, HWND hWnd);

    // Registers a plain/external DX12 presenting swapchain used by DX11->DX12 interop fallback.
    // This must not mark State::currentFGSwapchain and must not install FG present hooks.
    static void SetDx12InteropPresentSC(IDXGISwapChain* pSwapChain, HWND hWnd);
    static void ClearDx12InteropPresentSC(IUnknown* pSwapChain);
    static bool IsDx12InteropPresentSC(IUnknown* pSwapChain);

    // True while FG runs on another window, this window gets no FG and leaves the current swapchain state alone
    static bool IsOtherWindowThanFG(HWND hwnd);

    // Releases a kept FG swapchain the game dropped, when a swapchain is created for another window or queue
    static void ReleaseUnusableFGSwapchain(HWND hwnd, IUnknown* pDevice);

    // Releases the swapchain kept after the game's release, for a game that switches to Vulkan and won't reuse it
    static void ReleaseKeptFGSwapchain();

    // Force V-Sync's sync interval and tearing flag for a present. Not on dxvk/vkd3d-proton while V-Sync goes through
    // their Vulkan swapchain's present mode
    static void ApplyForcedVsync(IDXGISwapChain* pSwapChain, UINT& SyncInterval, UINT& Flags);

    // Live switching: LiveSwapChain holds the FG output's swapchain and calls these for it. Its library's class isn't
    // detoured then, the next output's swapchain is of another one.

    // Loads what the output needs. False: it can't run
    static bool OutputReady(FGOutput output);

    // The output's swapchain on the window, a plain one for output None. State's active output has to be this one.
    static IDXGISwapChain1* CreateLiveInner(FGOutput output, IDXGIFactory* factory, ID3D12CommandQueue* queue,
                                            HWND hwnd, DXGI_SWAP_CHAIN_DESC1 desc,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc);

    // Takes the caller's only reference and frees the window. False: the FG library kept the swapchain, it's still
    // State's current one and the caller still has its reference.
    static bool ReleaseLiveInner(IDXGISwapChain4* swapchain, HWND hwnd);

    static HRESULT LivePresent(IDXGISwapChain4* swapchain, UINT SyncInterval, UINT Flags,
                               const DXGI_PRESENT_PARAMETERS* pPresentParameters);
    static HRESULT LiveResizeBuffers(IDXGISwapChain4* swapchain, UINT BufferCount, UINT Width, UINT Height,
                                     DXGI_FORMAT Format, UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                     IUnknown* const* ppPresentQueue);
    static HRESULT LiveResizeTarget(IDXGISwapChain4* swapchain, const DXGI_MODE_DESC* pNewTargetParameters);
    static HRESULT LiveSetFullscreenState(IDXGISwapChain4* swapchain, BOOL Fullscreen, IDXGIOutput* pTarget);
    static HRESULT LiveGetFullscreenState(IDXGISwapChain4* swapchain, BOOL* pFullscreen, IDXGIOutput** ppTarget);
    static HRESULT LiveGetFullscreenDesc(IDXGISwapChain4* swapchain, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc);

  private:
    using PFN_Present = rewrite_signature<decltype(&IDXGISwapChain::Present)>::type;
    using PFN_Present1 = rewrite_signature<decltype(&IDXGISwapChain1::Present1)>::type;
    using PFN_SetFullscreenState = rewrite_signature<decltype(&IDXGISwapChain::SetFullscreenState)>::type;
    using PFN_GetFullscreenState = rewrite_signature<decltype(&IDXGISwapChain::GetFullscreenState)>::type;
    using PFN_GetFullscreenDesc = rewrite_signature<decltype(&IDXGISwapChain1::GetFullscreenDesc)>::type;
    using PFN_ResizeBuffers = rewrite_signature<decltype(&IDXGISwapChain::ResizeBuffers)>::type;
    using PFN_ResizeBuffers1 = rewrite_signature<decltype(&IDXGISwapChain3::ResizeBuffers1)>::type;
    using PFN_ResizeTarget = rewrite_signature<decltype(&IDXGISwapChain::ResizeTarget)>::type;
    using PFN_GetFrameLatencyWaitableObject =
        rewrite_signature<decltype(&IDXGISwapChain2::GetFrameLatencyWaitableObject)>::type;
    using PFN_Release = rewrite_signature<decltype(&IUnknown::Release)>::type;

    inline static PFN_ResizeBuffers o_FGSCResizeBuffers = nullptr;
    inline static PFN_ResizeTarget o_FGSCResizeTarget = nullptr;
    inline static PFN_ResizeBuffers1 o_FGSCResizeBuffers1 = nullptr;
    inline static PFN_SetFullscreenState o_FGSCSetFullscreenState = nullptr;
    inline static PFN_GetFullscreenState o_FGSCGetFullscreenState = nullptr;
    inline static PFN_GetFullscreenDesc o_FGSCGetFullscreenDesc = nullptr;
    inline static PFN_Present o_FGSCPresent = nullptr;
    inline static PFN_Present1 o_FGSCPresent1 = nullptr;
    inline static PFN_Release o_FGRelease = nullptr;
    inline static PFN_GetFrameLatencyWaitableObject o_FGSCGetFrameLatencyWaitableObject = nullptr;
    inline static HWND _hwnd = nullptr;
    inline static IDXGISwapChain* _dx12InteropPresentSC = nullptr;
    inline static HWND _dx12InteropPresentHwnd = nullptr;
    inline static bool _skipResize = false;
    inline static bool _skipResize1 = false;
    inline static bool _skipPresent = false;
    inline static bool _skipPresent1 = false;
    inline static UINT _lastPresentFlags = 0;
    inline static double _lastFGFrameTime = -1.0;
    inline static bool _skipReleaseChecks = false;
    inline static bool _borderlessPending = false;
    inline static bool _windowSaved = false;
    inline static LONG_PTR _savedStyle = 0;
    inline static LONG_PTR _savedExStyle = 0;
    inline static RECT _savedRect {};
    inline static IUnknown* _releasedFGSwapchain = nullptr;
    inline static ULONG _fgSwapchainBaseRefs = 0;

    // FG swapchain we keep a reference to while preserving it
    inline static IUnknown* _heldFGSwapchain = nullptr;

    // Kept FG swapchain the FG library couldn't release, its teardown isn't repeated until reuse, replacement or
    // destruction
    inline static IUnknown* _failedDiscardFGSwapchain = nullptr;

    static void HookFGSwapchain(IDXGISwapChain* pSwapChain);

    // Live switching: the functions of the current output's swapchain class, taken again for each one
    static void BindFGSwapchain(IDXGISwapChain* pSwapChain);
    inline static bool _boundLive = false;
    static bool UseBorderless();
    static void ApplyBorderless(IDXGIOutput* target);
    static void RestoreWindow(UINT width, UINT height);
    enum class FGSwapchainRelease
    {
        Unusable,    // A kept swapchain can't be reused, other hooks can still hold it
        LastRelease, // The FG library frees it with the final Release, the caller passes it on
        Force,       // The FG library frees it with its swapchain context, drop the references it left
    };

    static void ReleaseFGSwapchain(IUnknown* swapchain, FGSwapchainRelease mode);

    // Drops a kept swapchain the game released, it can't be reused
    static void DiscardKeptFGSwapchain(IUnknown* swapchain);

    // Releases our own references last, the FG library frees the swapchain with them
    static ULONG FreeOnLastRelease(IUnknown* swapchain, ULONG ownRefs);

    static bool PrepareFGSwapchainCreation(HWND hwnd, ID3D12CommandQueue* cq);

    // Kept, released and old swapchains with the queues, to find who still owns the window
    static void LogFGSwapchainState(const char* stage, ID3D12CommandQueue* cq);

    static HRESULT hkSetFullscreenState(IDXGISwapChain* This, BOOL Fullscreen, IDXGIOutput* pTarget);
    static HRESULT hkGetFullscreenDesc(IDXGISwapChain1* This, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc);
    static HRESULT hkGetFullscreenState(IDXGISwapChain* This, BOOL* pFullscreen, IDXGIOutput** ppTarget);
    static HRESULT hkResizeBuffers(IDXGISwapChain* This, UINT BufferCount, UINT Width, UINT Height,
                                   DXGI_FORMAT NewFormat, UINT SwapChainFlags);
    static HRESULT hkResizeTarget(IDXGISwapChain* This, const DXGI_MODE_DESC* pNewTargetParameters);
    static HRESULT hkResizeBuffers1(IDXGISwapChain3* This, UINT BufferCount, UINT Width, UINT Height,
                                    DXGI_FORMAT Format, UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                    IUnknown* const* ppPresentQueue);
    static ULONG hkFGRelease(IUnknown* This);

    static HRESULT hkFGPresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags);
    static HRESULT hkFGPresent1(IDXGISwapChain1* This, UINT SyncInterval, UINT Flags,
                                const DXGI_PRESENT_PARAMETERS* pPresentParameters);
    static HRESULT FGPresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags,
                             const DXGI_PRESENT_PARAMETERS* pPresentParameters);

    static HANDLE hkGetFrameLatencyWaitableObject(IDXGISwapChain2* This);

    VALIDATE_MEMBER_HOOK(hkFGPresent, PFN_Present)
    VALIDATE_MEMBER_HOOK(hkFGPresent1, PFN_Present1)
    VALIDATE_MEMBER_HOOK(hkSetFullscreenState, PFN_SetFullscreenState)
    VALIDATE_MEMBER_HOOK(hkGetFullscreenState, PFN_GetFullscreenState)
    VALIDATE_MEMBER_HOOK(hkGetFullscreenDesc, PFN_GetFullscreenDesc)
    VALIDATE_MEMBER_HOOK(hkResizeBuffers, PFN_ResizeBuffers)
    VALIDATE_MEMBER_HOOK(hkResizeBuffers1, PFN_ResizeBuffers1)
    VALIDATE_MEMBER_HOOK(hkResizeTarget, PFN_ResizeTarget)
    VALIDATE_MEMBER_HOOK(hkGetFrameLatencyWaitableObject, PFN_GetFrameLatencyWaitableObject)
    VALIDATE_MEMBER_HOOK(hkFGRelease, PFN_Release)
};
