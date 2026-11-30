#pragma once

#include <dxgi1_5.h>
#include <d3d12.h>

namespace SwapchainContinuity
{
// Retains our own balanced reference to a real DXGI swapchain when external owners
// (overlays such as RTSS/Steam, or Streamline proxies) still hold references after
// the game releases its wrapped swapchain. Never releases third-party references.
void Retain(HWND hwnd, IDXGISwapChain* realChain, IUnknown* queueOrDevice);

// Attempts to recover from E_ACCESSDENIED (0x80070005) during CreateSwapChainForHwnd
// by rebinding the retained swapchain to the new D3D12 direct command queue via
// IDXGISwapChain3::ResizeBuffers1.
//
// Returns:
//   S_OK                 - swapchain reused and written to *ppOut
//   DXGI_STATUS_OCCLUDED - external owners already released; cache cleared, caller should retry create once
//   error HRESULT        - cannot safely reuse; caller should keep original E_ACCESSDENIED
HRESULT TryReuseOnAccessDenied(IUnknown* pDevice, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
                               IDXGISwapChain1** ppOut);

void Clear(HWND hwnd = nullptr);
} // namespace SwapchainContinuity
