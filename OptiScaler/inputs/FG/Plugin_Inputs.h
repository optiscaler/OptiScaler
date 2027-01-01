#pragma once
#include "SysUtils.h"
#include "../../../plugin_sdk/optiscaler_plugin.h"

#include <dxgi1_6.h>
#include <d3d12.h>

// Plugin FG input (FGInput=Plugin, CustomFGInput): a plugin that finds the game's depth and motion vectors itself
// feeds the FG output, for games without an upscaler or FG of their own. The contract is plugin_sdk's "FG input".
// Every call below is made by OptiScaler's own hooks on the thread that presents.
class PluginInputs
{
  public:
    // Whether the selected plugin input can serve a swapchain of the game's api (OptiFgApi), asked before the FG
    // swapchain is made. Always true while another FG input is selected.
    static bool Available(uint32_t api);

    // The D3D11 with D3D12 swapchain is wanted for a D3D11 game (the plugin input is selected and can serve it)
    static bool InteropWanted();

    // While a D3D11 game's FG swapchain is being made on this thread, Available answers for D3D11
    struct Dx11Scope
    {
        Dx11Scope();
        ~Dx11Scope();
    };
    static bool CreatingDx11();

    // D3D11 games: start of the game's present, before the back buffer is copied to D3D12
    static void FrameEnd();

    // In the FG swapchain's present, before the FG output dispatches. Attaches on the first one.
    static void Frame(IDXGISwapChain* fgSwapChain);

    // After the FG swapchain's present
    static void Presented(HRESULT result);

    // Around the FG swapchain's ResizeBuffers
    static void Resize(UINT width, UINT height, DXGI_FORMAT format, bool done, HRESULT result);

    // The FG swapchain goes, nothing of it may be used afterwards
    static void Detach(uint32_t reason);

    // The D3D12 queue the plugin runs its upscaler on (OptiFgAttach::d3d12Queue), null while not attached. Not owned,
    // it lives as long as the FG output.
    static ID3D12CommandQueue* Queue();

    // Why the plugin input doesn't run, for the menu. Empty when it runs or wasn't asked yet.
    static std::string Why();

    // The selected plugin's OptiFgOption_* bits (OptiFgInput_Options), 0 while another input is selected or the
    // plugin has no such entry
    static uint32_t Options();
    // A D3D11 game's FG swapchain keeps the window's client size when the game asks for a smaller one
    // (OptiFgOption_OutputAtWindow): width and height are raised to it then. False: they stay as asked.
    static bool OutputAtWindow(HWND hwnd, UINT& width, UINT& height);

    // An upscaler input of the game's evaluated through OptiScaler's NGX, called by the NGX evaluate entry points. The
    // plugin's own upscaler calls (inside UpscaleCall) don't count.
    static void NoteGameUpscale();
};
