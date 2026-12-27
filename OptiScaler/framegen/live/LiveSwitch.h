#pragma once
#include "SysUtils.h"
#include <State.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <string>

class LiveSwapChain;

// Changes the FG input and output of a running D3D12 or D3D11 game, no restart.
//
// The game gets a swapchain of our own (LiveSwapChain) with back buffers of its own. The FG output's swapchain, or a
// plain one for output None, sits behind it and only we hold it, so it can be replaced after any present:
//   1. the menu asks (Request, Rebuild), generation is held off (Holding) and the presents already on their way go out
//   2. the old swapchain is released with the FG library's context
//   3. the new output makes its swapchain on the same window. If it can't, the old one is made again.
//
// What a game decides once at startup has to be ready before: Offers() says which inputs get their hooks then.
// Not live: DLSSG via Nvngx, FSR 3.0 FG and XeFG as inputs, the flip meter output, and Vulkan games.
namespace LiveSwitch
{
// Once at startup, after the FG input and output were read from the config
void Init();

// D3D11 and D3D12 games get the live swapchain
bool Enabled();

// The input is in use or can be picked while the game runs
bool Offers(FGInput input);

// OptiFG's hudless search follows the game's descriptor heaps from their creation, it can't be added later
bool TracksHudless();

// A D3D11 game's swapchain goes through D3D12 also while no FG output is picked
bool WantsInterop();

// While a D3D11 game's swapchain is being made on this thread, CreateSwapChain gets the interop's queue for it
struct Dx11Scope
{
    Dx11Scope();
    ~Dx11Scope();
};

// For the menu. False: the pick needs a restart.
bool CanSwitch(FGInput input, FGOutput output);

// The input and output the session runs with, as picked
bool IsActive(FGInput input, FGOutput output);

void Request(FGInput input, FGOutput output);

// Makes the current output's swapchain again, for settings it only takes at creation
void Rebuild(const char* reason);

bool Pending();

// Generation is held off for a switch, no input may start it
bool Holding();

// After a switch that failed, once: what the config goes back to
bool TakeRollback(FGInput* input, FGOutput* output, std::string* reason);

// From the swapchain creation hooks. A failure falls back to the game's own swapchain.
HRESULT CreateSwapChain(IDXGIFactory* factory, ID3D12CommandQueue* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& desc,
                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGISwapChain1** swapChain);

// The game's swapchain on this window is a live one. Without a window: any.
bool Owns(HWND hwnd);
bool Owns(IUnknown* swapChain);
IDXGISwapChain4* GameSwapChain();

// The swapchain kept after the game released it goes too, for a game that switches to Vulkan
void ReleaseKept();

// From the live swapchain
void AfterPresent(LiveSwapChain* swapChain);
bool Released(LiveSwapChain* swapChain); // The game's last reference is gone. True: it's kept for the next creation
} // namespace LiveSwitch
