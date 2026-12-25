#include "pch.h"
#include "menu_overlay_base.h"
#include "menu_overlay_dx.h"

#include <Util.h>
#include <Logger.h>
#include <Config.h>
#include <misc/DeferredRelease.h>

#include <imgui/imgui_impl_dx11.h>
#include <imgui/imgui_impl_dx12.h>
#include <imgui/imgui_impl_win32.h>

#include "menu_common.h"
#include <shaders/menu_blur/MenuBlur_Dx11.h>
#include <shaders/menu_blur/MenuBlur_Dx12.h>

// menu
// Sized for the largest swapchain DXGI allows, the menu can draw on chains created by other layers
static int const NUM_BACK_BUFFERS = 16; // DXGI_MAX_SWAP_CHAIN_BUFFERS
static int const SRV_HEAP_SIZE = 64;
static bool _dx11Device = false;
static bool _dx12Device = false;

// for dx11
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11Device* g_pd3dBackendDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static ID3D11RenderTargetView* g_pd3dRenderTarget = nullptr;
static std::unique_ptr<MenuBlur_Dx11> g_menuBlurDx11;

// for dx12
static ID3D12Device* g_pd3dDeviceParam = nullptr;
static ID3D12DescriptorHeap* g_pd3dRtvDescHeap = nullptr;
static ID3D12DescriptorHeap* g_pd3dSrvDescHeap = nullptr;
static DescriptorHeapAllocator g_pd3dSrvDescHeapAlloc;
static ID3D12CommandQueue* g_pd3dCommandQueue = nullptr;
static ID3D12GraphicsCommandList* g_pd3dCommandList = nullptr;
static ID3D12CommandAllocator* g_commandAllocators[NUM_BACK_BUFFERS] = {};
static ID3D12Resource* g_mainRenderTargetResource[NUM_BACK_BUFFERS] = {};
static D3D12_CPU_DESCRIPTOR_HANDLE g_mainRenderTargetDescriptor[NUM_BACK_BUFFERS] = {};
static std::unique_ptr<MenuBlur_Dx12> g_menuBlur;

// Tracks GPU completion of menu command lists so an allocator is never reset while still executing
static ID3D12Fence* g_menuFence = nullptr;
static HANDLE g_menuFenceEvent = nullptr;
static UINT64 g_menuFenceValue = 0;
static UINT64 g_allocatorFenceValues[NUM_BACK_BUFFERS] = {};
// Allocators are used in draw order, not per back buffer. Keyed to the back buffer index the CPU would wait for the
// menu draw only BufferCount presents back, behind whatever else is queued on the present queue
static UINT g_menuSlot = 0;

// current command queue for dx12 swapchain
static IUnknown* currentSCCommandQueue = nullptr;

// status
static bool _isInited = false;
static bool _d3d12Captured = false;

// for showing
static bool _showRenderImGuiDebugOnce = true;

// Every swapchain presents on its own thread, the menu and its ImGui context are shared by all of them.
// Recursive, menu actions can end up in CleanupRenderTarget
static std::recursive_mutex _menuMutex;
static std::chrono::steady_clock::time_point _lastMenuPresent {};

// Menu stays on one window while that window's swapchain keeps presenting
static bool MenuOnOtherWindow(HWND hWnd)
{
    auto menuHwnd = MenuOverlayBase::Handle();

    if (!MenuOverlayBase::IsInited() || menuHwnd == nullptr || menuHwnd == hWnd || !IsWindow(menuHwnd))
        return false;

    // A window inside the menu's one (video player, web view) never takes the menu, its parent always does
    if (IsChild(menuHwnd, hWnd))
        return true;

    if (IsChild(hWnd, menuHwnd))
        return false;

    return std::chrono::steady_clock::now() - _lastMenuPresent < std::chrono::seconds(1);
}

static IID streamlineRiid {};
static bool CheckForRealObject(std::string functionName, IUnknown* pObject, IUnknown** ppRealObject)
{
    if (streamlineRiid.Data1 == 0)
    {
        auto iidResult = IIDFromString(L"{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}", &streamlineRiid);

        if (iidResult != S_OK)
            return false;
    }

    auto qResult = pObject->QueryInterface(streamlineRiid, (void**) ppRealObject);

    if (qResult == S_OK && *ppRealObject != nullptr)
    {
        LOG_INFO("{} Streamline proxy found!", functionName);
        (*ppRealObject)->Release();
        return true;
    }

    return false;
}

static int GetCorrectDXGIFormat(int eCurrentFormat)
{
    switch (eCurrentFormat)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    }

    return eCurrentFormat;
}

static void WaitForMenuFence(UINT64 value)
{
    if (g_menuFence == nullptr)
        return;

    // A timed out wait leaves a signal on the event, completion is checked again
    for (int i = 0; i < 2 && g_menuFence->GetCompletedValue() < value; i++)
    {
        if (g_menuFence->SetEventOnCompletion(value, g_menuFenceEvent) != S_OK)
            break;

        WaitForSingleObject(g_menuFenceEvent, 500);
    }
}

static bool IsRendererBackend(const char* name)
{
    auto backend = ImGui::GetCurrentContext() != nullptr ? ImGui::GetIO().BackendRendererName : nullptr;
    return backend != nullptr && strcmp(backend, name) == 0;
}

static void CreateRenderTargetDx12(ID3D12Device* device, IDXGISwapChain* pSwapChain)
{
    LOG_FUNC();

    DXGI_SWAP_CHAIN_DESC sd;
    HRESULT hr = pSwapChain->GetDesc(&sd);

    if (hr != S_OK)
    {
        LOG_ERROR("pSwapChain->GetDesc: {0:X}", (unsigned long) hr);
        return;
    }

    if (sd.BufferCount > NUM_BACK_BUFFERS)
    {
        LOG_ERROR("Swapchain has {} buffers, menu supports {}", sd.BufferCount, NUM_BACK_BUFFERS);
        return;
    }

    for (UINT i = 0; i < sd.BufferCount; ++i)
    {
        ID3D12Resource* pBackBuffer = nullptr;
        auto result = pSwapChain->GetBuffer(i, IID_PPV_ARGS(&pBackBuffer));

        if (result != S_OK)
        {
            LOG_ERROR("pSwapChain->GetBuffer: {:X}", (unsigned long) result);
            return;
        }

        if (pBackBuffer != nullptr)
        {
            D3D12_RENDER_TARGET_VIEW_DESC desc = {};
            desc.Format = static_cast<DXGI_FORMAT>(GetCorrectDXGIFormat(sd.BufferDesc.Format));
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

            device->CreateRenderTargetView(pBackBuffer, &desc, g_mainRenderTargetDescriptor[i]);
            g_mainRenderTargetResource[i] = pBackBuffer;
        }
    }

    LOG_INFO("done!");
}

static void CleanupRenderTargetDx12(bool clearQueue)
{
    if (!_isInited || !_dx12Device || State::Instance().isShuttingDown)
        return;

    // Menu's last command lists can still be running
    WaitForMenuFence(*std::max_element(std::begin(g_allocatorFenceValues), std::end(g_allocatorFenceValues)));

    for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
    {
        SAFE_RELEASE(g_mainRenderTargetResource[i]);
    }

    LOG_TRACE("clearQueue: {}", clearQueue);

    if (clearQueue)
    {
        // Uses a descriptor from the ImGui heap, needs to go before it
        MenuCommon::SetBackgroundBlur(ImTextureID_Invalid);
        g_menuBlur.reset();

        if (MenuOverlayBase::IsInited() && g_pd3dDeviceParam != nullptr && g_pd3dSrvDescHeap != nullptr &&
            IsRendererBackend("imgui_impl_dx12"))
        {
            // std::this_thread::sleep_for(std::chrono::milliseconds(500));
            ImGui_ImplDX12_Shutdown(false);
        }

        // The wait above can time out
        DeferredRelease::Release(g_pd3dRtvDescHeap);
        DeferredRelease::Release(g_pd3dSrvDescHeap);

        for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
        {
            DeferredRelease::Release(g_commandAllocators[i]);
        }

        DeferredRelease::Release(g_pd3dCommandList);

        SAFE_RELEASE(g_menuFence);

        // The fence can still signal it if the wait above timed out
        if (g_menuFenceEvent != nullptr)
        {
            DeferredRelease::Enqueue([event = g_menuFenceEvent]() { CloseHandle(event); });
            g_menuFenceEvent = nullptr;
        }

        g_menuFenceValue = 0;
        memset(g_allocatorFenceValues, 0, sizeof(g_allocatorFenceValues));
        g_menuSlot = 0;

        if (g_pd3dCommandQueue != nullptr)
            g_pd3dCommandQueue = nullptr;

        g_pd3dSrvDescHeapAlloc.Destroy();

        // SAFE_RELEASE(g_pd3dDeviceParam);

        _dx12Device = false;
        _isInited = false;
    }
}

static void CreateRenderTargetDx11(IDXGISwapChain* pSwapChain)
{
    ID3D11Texture2D* pBackBuffer = NULL;
    pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));

    if (pBackBuffer)
    {
        DXGI_SWAP_CHAIN_DESC sd;
        pSwapChain->GetDesc(&sd);

        D3D11_RENDER_TARGET_VIEW_DESC desc = {};
        desc.Format = static_cast<DXGI_FORMAT>(GetCorrectDXGIFormat(sd.BufferDesc.Format));
        desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, &desc, &g_pd3dRenderTarget);
        pBackBuffer->Release();
    }
}

static void CleanupRenderTargetDx11(bool shutDown)
{
    if (!_isInited || !_dx11Device || State::Instance().isShuttingDown)
        return;

    if (!shutDown)
        LOG_FUNC();

    SAFE_RELEASE(g_pd3dRenderTarget);

    MenuCommon::SetBackgroundBlur(ImTextureID_Invalid);
    g_menuBlurDx11.reset();

    if (g_pd3dDevice != nullptr)
        g_pd3dDevice = nullptr;

    _dx11Device = false;
    _isInited = false;
}

// A window can have a DX11 and a DX12 swapchain, but the menu has one renderer. The DX11 one draws with the game's
// immediate context, which FG's present thread can't use, so the menu stays with the API that has it and moves to the
// other one only when those presents stop
static bool TakeMenu(bool dx11, HWND hWnd)
{
    // Another window's menu is released with its window, below in Present
    if (!(dx11 ? _dx12Device : _dx11Device) || MenuOverlayBase::Handle() != hWnd)
        return true;

    if (_isInited && std::chrono::steady_clock::now() - _lastMenuPresent < std::chrono::seconds(1))
        return false;

    LOG_INFO("Menu moves to the {} swapchain of window {:X}", dx11 ? "DX11" : "DX12", (size_t) hWnd);

    if (dx11)
    {
        CleanupRenderTargetDx12(true);
        _dx12Device = false;
    }
    else
    {
        CleanupRenderTargetDx11(false);
        _dx11Device = false;
    }

    return true;
}

static void RenderImGui_DX11(IDXGISwapChain* pSwapChain)
{
    bool drawMenu = false;

    do
    {
        if (!MenuOverlayBase::IsInited())
            break;

        // Draw only when menu activated
        // if (!MenuOverlayBase::IsVisible())
        //    break;

        if (!_dx11Device || g_pd3dDevice == nullptr)
            break;

        drawMenu = true;

    } while (false);

    if (!drawMenu)
    {
        MenuOverlayBase::HideMenu();
        return;
    }

    LOG_FUNC();

    ImGuiIO& io = ImGui::GetIO();
    (void) io;

    // The game can recreate its device on the same window
    if (IsRendererBackend("imgui_impl_dx11") && g_pd3dBackendDevice != g_pd3dDevice)
        ImGui_ImplDX11_Shutdown(false);

    if (io.BackendRendererUserData == nullptr)
    {
        if (pSwapChain->GetDevice(IID_PPV_ARGS(&g_pd3dDevice)) == S_OK)
        {
            g_pd3dDevice->Release();
            g_pd3dDevice->GetImmediateContext(&g_pd3dDeviceContext);
            g_pd3dDeviceContext->Release();

            if (ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext))
                g_pd3dBackendDevice = g_pd3dDevice;
        }
    }

    if (_isInited)
    {
        if (!g_pd3dRenderTarget)
            CreateRenderTargetDx11(pSwapChain);

        if (ImGui::GetCurrentContext() && g_pd3dRenderTarget)
        {
            ImGui_ImplDX11_NewFrame();

            ID3D11Texture2D* backBuffer = nullptr;
            pSwapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));

            // Blur textures are only created once the menu is opened, menu decides if they are used
            bool blurReady = false;
            if (backBuffer != nullptr && (g_menuBlurDx11 || MenuOverlayBase::IsVisible()))
            {
                if (!g_menuBlurDx11)
                    g_menuBlurDx11 = std::make_unique<MenuBlur_Dx11>("MenuBlur", g_pd3dDevice);

                blurReady = g_menuBlurDx11->Prepare(backBuffer);
            }

            if (blurReady)
                MenuCommon::SetBackgroundBlur(g_menuBlurDx11->TextureId(), g_menuBlurDx11->UVScale());
            else
                MenuCommon::SetBackgroundBlur(ImTextureID_Invalid);

            if (MenuOverlayBase::RenderMenu())
            {
                ImGui::Render();

                if (blurReady && MenuCommon::BackgroundBlurUsed())
                    g_menuBlurDx11->Dispatch(g_pd3dDeviceContext, backBuffer);

                ID3D11RenderTargetView* gameRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                ID3D11DepthStencilView* gameDsv = nullptr;
                g_pd3dDeviceContext->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, gameRtvs, &gameDsv);

                g_pd3dDeviceContext->OMSetRenderTargets(1, &g_pd3dRenderTarget, NULL);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

                // Game can rely on its bindings, a bound back buffer also fails its ResizeBuffers.
                // Only the slots it used, UAVs share the output slots
                UINT gameRtvCount = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
                while (gameRtvCount > 1 && gameRtvs[gameRtvCount - 1] == nullptr)
                    gameRtvCount--;

                g_pd3dDeviceContext->OMSetRenderTargets(gameRtvCount, gameRtvs, gameDsv);

                for (auto rtv : gameRtvs)
                {
                    if (rtv != nullptr)
                        rtv->Release();
                }

                if (gameDsv != nullptr)
                    gameDsv->Release();
            }

            if (backBuffer != nullptr)
                backBuffer->Release();
        }
    }
}

static void RenderImGui_DX12(IDXGISwapChain* pSwapChainPlain)
{
    bool drawMenu = false;
    IDXGISwapChain3* pSwapChain = nullptr;

    do
    {
        if (pSwapChainPlain->QueryInterface(IID_PPV_ARGS(&pSwapChain)) != S_OK || pSwapChain == nullptr)
            return;

        if (!MenuOverlayBase::IsInited())
            break;

        // Draw only when menu activated
        // if (!MenuOverlayBase::IsVisible())
        //    break;

        if (!_dx12Device || currentSCCommandQueue == nullptr || g_pd3dDeviceParam == nullptr)
            break;

        drawMenu = true;

    } while (false);

    if (!drawMenu)
    {
        MenuOverlayBase::HideMenu();
        auto releaseResult = pSwapChain->Release();
        return;
    }

    LOG_FUNC();

    // Get device from swapchain
    ID3D12Device* device = g_pd3dDeviceParam;

    ImGuiIO& io = ImGui::GetIO();
    (void) io;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    // Generate ImGui resources
    if (!io.BackendRendererUserData && currentSCCommandQueue != nullptr)
    {
        LOG_DEBUG("ImGui::GetIO().BackendRendererUserData == nullptr");

        HRESULT result;

        {
            D3D12_DESCRIPTOR_HEAP_DESC desc = {};
            desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            desc.NumDescriptors = NUM_BACK_BUFFERS;
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            desc.NodeMask = 1;

            {
                ScopedSkipHeapCapture skipHeapCapture {};
                result = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&g_pd3dRtvDescHeap));
            }

            if (result != S_OK)
            {
                LOG_ERROR("CreateDescriptorHeap(g_pd3dRtvDescHeap): {0:X}", (unsigned long) result);
                MenuOverlayBase::HideMenu();
                CleanupRenderTargetDx12(true);
                pSwapChain->Release();
                return;
            }

            SIZE_T rtvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_pd3dRtvDescHeap->GetCPUDescriptorHandleForHeapStart();

            for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
            {
                g_mainRenderTargetDescriptor[i] = rtvHandle;
                rtvHandle.ptr += rtvDescriptorSize;
            }
        }

        {
            D3D12_DESCRIPTOR_HEAP_DESC desc = {};
            desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            desc.NumDescriptors = SRV_HEAP_SIZE;
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

            {
                ScopedSkipHeapCapture skipHeapCapture {};
                result = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&g_pd3dSrvDescHeap));
            }

            if (result != S_OK)
            {
                LOG_ERROR("CreateDescriptorHeap(g_pd3dSrvDescHeap): {0:X}", (unsigned long) result);
                MenuOverlayBase::HideMenu();
                CleanupRenderTargetDx12(true);
                pSwapChain->Release();
                return;
            }

            g_pd3dSrvDescHeapAlloc.Create(device, g_pd3dSrvDescHeap);
        }

        for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
        {
            result =
                device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_commandAllocators[i]));

            if (result != S_OK)
            {
                LOG_ERROR("CreateCommandAllocator[{0}]: {1:X}", i, (unsigned long) result);
                MenuOverlayBase::HideMenu();
                CleanupRenderTargetDx12(true);
                pSwapChain->Release();
                return;
            }
        }

        result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_commandAllocators[0], NULL,
                                           IID_PPV_ARGS(&g_pd3dCommandList));
        if (result != S_OK)
        {
            LOG_ERROR("CreateCommandList: {0:X}", (unsigned long) result);
            MenuOverlayBase::HideMenu();
            CleanupRenderTargetDx12(true);
            pSwapChain->Release();
            return;
        }

        result = g_pd3dCommandList->Close();
        if (result != S_OK)
        {
            LOG_ERROR("g_pd3dCommandList->Close: {0:X}", (unsigned long) result);
            MenuOverlayBase::HideMenu();
            CleanupRenderTargetDx12(false);
            pSwapChain->Release();
            return;
        }

        result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_menuFence));
        g_menuFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (result != S_OK || g_menuFenceEvent == nullptr)
        {
            LOG_ERROR("CreateFence: {0:X}, event: {1:X}", (unsigned long) result, (size_t) g_menuFenceEvent);
            MenuOverlayBase::HideMenu();
            CleanupRenderTargetDx12(true);
            pSwapChain->Release();
            return;
        }

        g_menuFence->SetName(L"MenuFence");
        g_menuFenceValue = 0;
        memset(g_allocatorFenceValues, 0, sizeof(g_allocatorFenceValues));
        g_menuSlot = 0;

        DXGI_SWAP_CHAIN_DESC scDesc;
        pSwapChain->GetDesc(&scDesc);

        ImGui_ImplDX12_InitInfo initInfo {};
        initInfo.Device = device;
        initInfo.CommandQueue = (ID3D12CommandQueue*) currentSCCommandQueue;
        initInfo.NumFramesInFlight = NUM_BACK_BUFFERS;
        // Same format as the render target views
        initInfo.RTVFormat = static_cast<DXGI_FORMAT>(GetCorrectDXGIFormat(scDesc.BufferDesc.Format));
        initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
        initInfo.SrvDescriptorHeap = g_pd3dSrvDescHeap;
        initInfo.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu_handle,
                                           D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu_handle)
        { return g_pd3dSrvDescHeapAlloc.Alloc(out_cpu_handle, out_gpu_handle); };
        initInfo.SrvDescriptorFreeFn =
            [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle)
        { return g_pd3dSrvDescHeapAlloc.Free(cpu_handle, gpu_handle); };

        ImGui_ImplDX12_Init(&initInfo);

        pSwapChain->Release();
        return;
    }

    if (_isInited && currentSCCommandQueue != nullptr)
    {
        // Generate render targets
        if (!g_mainRenderTargetResource[0])
        {
            CreateRenderTargetDx12(device, pSwapChain);
            pSwapChain->Release();
            return;
        }

        // If everything is ready render the frame
        if (ImGui::GetCurrentContext() && g_mainRenderTargetResource[0])
        {
            _showRenderImGuiDebugOnce = true;

            UINT backBufferIdx = pSwapChain->GetCurrentBackBufferIndex();

            if (backBufferIdx >= NUM_BACK_BUFFERS || !g_mainRenderTargetResource[backBufferIdx])
            {
                pSwapChain->Release();
                return;
            }

            ImGui_ImplDX12_NewFrame();

            // Blur textures are only created once the menu is opened, menu decides if they are used
            bool blurReady = false;
            if (g_menuBlur || MenuOverlayBase::IsVisible())
            {
                if (!g_menuBlur)
                    g_menuBlur = std::make_unique<MenuBlur_Dx12>("MenuBlur", device, &g_pd3dSrvDescHeapAlloc);

                blurReady = g_menuBlur->Prepare(g_mainRenderTargetResource[backBufferIdx]);
            }

            if (blurReady)
                MenuCommon::SetBackgroundBlur(g_menuBlur->TextureId(), g_menuBlur->UVScale());
            else
                MenuCommon::SetBackgroundBlur(ImTextureID_Invalid);

            if (MenuOverlayBase::RenderMenu())
            {
                ImGui::Render();

                const bool blurMenu = blurReady && MenuCommon::BackgroundBlurUsed();
                ID3D12CommandAllocator* commandAllocator = g_commandAllocators[g_menuSlot];

                // Previous command list recorded with this allocator might still be executing
                const UINT64 waitValue = g_allocatorFenceValues[g_menuSlot];
                if (g_menuFence != nullptr && g_menuFence->GetCompletedValue() < waitValue)
                {
                    DWORD waitResult = WAIT_FAILED;

                    if (g_menuFence->SetEventOnCompletion(waitValue, g_menuFenceEvent) == S_OK)
                        waitResult = WaitForSingleObject(g_menuFenceEvent, 2000);

                    if (waitResult != WAIT_OBJECT_0)
                    {
                        LOG_ERROR("Menu fence wait failed: {:X}", waitResult);
                        pSwapChain->Release();
                        return;
                    }
                }

                auto result = commandAllocator->Reset();
                if (result != S_OK)
                {
                    LOG_ERROR("commandAllocator->Reset: {0:X}", (unsigned long) result);
                    CleanupRenderTargetDx12(false);
                    pSwapChain->Release();
                    return;
                }

                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                barrier.Transition.pResource = g_mainRenderTargetResource[backBufferIdx];
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;

                result = g_pd3dCommandList->Reset(commandAllocator, nullptr);
                if (result != S_OK)
                {
                    LOG_ERROR("g_pd3dCommandList->Reset: {0:X}", (unsigned long) result);
                    pSwapChain->Release();
                    return;
                }

                if (blurMenu)
                {
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    g_pd3dCommandList->ResourceBarrier(1, &barrier);

                    // The blur's descriptor slot follows the allocator, it is fenced the same way
                    g_menuBlur->Dispatch(g_pd3dCommandList, g_mainRenderTargetResource[backBufferIdx], g_menuSlot);

                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                }

                g_pd3dCommandList->ResourceBarrier(1, &barrier);
                g_pd3dCommandList->OMSetRenderTargets(1, &g_mainRenderTargetDescriptor[backBufferIdx], FALSE, NULL);
                g_pd3dCommandList->SetDescriptorHeaps(1, &g_pd3dSrvDescHeap);

                ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_pd3dCommandList);

                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                g_pd3dCommandList->ResourceBarrier(1, &barrier);

                result = g_pd3dCommandList->Close();
                if (result != S_OK)
                {
                    LOG_ERROR("g_pd3dCommandList->Close: {0:X}", (unsigned long) result);
                    CleanupRenderTargetDx12(true);
                    pSwapChain->Release();
                    return;
                }

                ID3D12CommandList* ppCommandLists[] = { g_pd3dCommandList };
                ((ID3D12CommandQueue*) currentSCCommandQueue)->ExecuteCommandLists(1, ppCommandLists);

                if (g_menuFence != nullptr)
                {
                    result = ((ID3D12CommandQueue*) currentSCCommandQueue)->Signal(g_menuFence, ++g_menuFenceValue);

                    if (result == S_OK)
                        g_allocatorFenceValues[g_menuSlot] = g_menuFenceValue;
                    else
                        LOG_ERROR("Menu fence Signal: {:X}", (unsigned long) result);
                }

                // The submitted list still uses this allocator, never reset it on the next draw
                g_menuSlot = (g_menuSlot + 1) % NUM_BACK_BUFFERS;
            }
        }
        else
        {
            if (_showRenderImGuiDebugOnce)
                LOG_INFO("!(ImGui::GetCurrentContext() && currentSCCommandQueue && g_mainRenderTargetResource[0])");

            MenuOverlayBase::HideMenu();
            _showRenderImGuiDebugOnce = false;
        }
    }

    pSwapChain->Release();
}

ID3D12GraphicsCommandList* MenuOverlayDx::MenuCommandList() { return g_pd3dCommandList; }

void MenuOverlayDx::CleanupRenderTarget(bool clearQueue, HWND hWnd)
{
    LOG_FUNC();

    std::scoped_lock lock(_menuMutex);

    auto fg = State::Instance().currentFG;
    if (fg != nullptr && fg->FrameGenerationContext() != nullptr && fg->IsActive())
    {
        State::Instance().fgChanged = true;
        fg->UpdateTarget();
        fg->Deactivate();
    }

    if (_dx11Device)
        CleanupRenderTargetDx11(false);
    else
        CleanupRenderTargetDx12(clearQueue);
}

void MenuOverlayDx::ReleaseRenderer()
{
    std::scoped_lock lock(_menuMutex);

    if (IsRendererBackend("imgui_impl_dx11"))
    {
        LOG_DEBUG("Releasing the DX11 renderer");
        ImGui_ImplDX11_Shutdown(false);
        CleanupRenderTargetDx11(false);
    }
    else if (IsRendererBackend("imgui_impl_dx12"))
    {
        LOG_DEBUG("Releasing the DX12 renderer");
        CleanupRenderTargetDx12(true);
    }
}

void MenuOverlayDx::Present(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                            const DXGI_PRESENT_PARAMETERS* pPresentParameters, IUnknown* pDevice, HWND hWnd, bool isUWP)
{
    if (!Config::Instance()->OverlayMenu.value_or_default())
    {
        MenuOverlayBase::Present();
        return;
    }

    LOG_DEBUG("");

    std::scoped_lock lock(_menuMutex);

    if (MenuOnOtherWindow(hWnd))
    {
        LOG_TRACE("Menu is on window {:X}, skipping swapchain of {:X}", (size_t) MenuOverlayBase::Handle(),
                  (size_t) hWnd);
        return;
    }

    ID3D12CommandQueue* cq = nullptr;
    ID3D11Device* device = nullptr;
    ID3D12Device* device12 = nullptr;

    // try to obtain directx objects and find the path
    if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
    {
        if (!TakeMenu(true, hWnd))
        {
            LOG_TRACE("Menu is on the DX12 swapchain of window {:X}, skipping DX11 one", (size_t) hWnd);
            device->Release();
            return;
        }

        if (!_dx11Device)
            LOG_DEBUG("D3D11Device captured");

        _dx11Device = true;
    }
    else if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        if (!TakeMenu(false, hWnd))
        {
            LOG_TRACE("Menu is on the DX11 swapchain of window {:X}, skipping DX12 one", (size_t) hWnd);
            cq->Release();
            return;
        }

        if (!_dx12Device)
            LOG_DEBUG("D3D12CommandQueue captured");

        // pDevice isn't always the queue interface (seen on Optimus), only the queried pointer is
        if (!CheckForRealObject(__FUNCTION__, cq, &currentSCCommandQueue))
            currentSCCommandQueue = cq;

        if (((ID3D12CommandQueue*) currentSCCommandQueue)->GetDevice(IID_PPV_ARGS(&device12)) == S_OK)
        {
            if (!_dx12Device)
                LOG_DEBUG("D3D12Device captured");

            _dx12Device = true;
        }
    }

    _lastMenuPresent = std::chrono::steady_clock::now();

    // Process window handle changed, update base
    if (MenuOverlayBase::Handle() != hWnd)
    {
        LOG_DEBUG("Handle changed {:X} -> {:X}", (size_t) MenuOverlayBase::Handle(), (size_t) hWnd);

        if (MenuOverlayBase::IsInited())
        {
            // Renderer backends belong to the old window's context
            if (IsRendererBackend("imgui_impl_dx11"))
                ImGui_ImplDX11_Shutdown(false);

            // Both cleanups need _isInited and clear it
            auto wasInited = _isInited;
            CleanupRenderTargetDx12(true);
            _isInited = wasInited;
            CleanupRenderTargetDx11(false);

            MenuOverlayBase::Shutdown();
        }

        MenuOverlayBase::Init(hWnd, isUWP);

        _isInited = false;
    }

    // Left from a Vulkan swapchain when the game switches the API, back buffers are drawn to with UNORM views here
    if (std::exchange(State::Instance().menuTargetSrgb, false))
        MenuOverlayBase::ApplyThemeStyle();

    // Init
    if (!_isInited)
    {
        if (_dx11Device)
        {
            CleanupRenderTargetDx11(false);

            g_pd3dDevice = device;

            CreateRenderTargetDx11(pSwapChain);
            MenuOverlayBase::Dx11Ready();
            _isInited = true;
        }
        else if (_dx12Device && (g_pd3dDeviceParam != nullptr || device12 != nullptr))
        {
            if (g_pd3dDeviceParam != nullptr && device12 == nullptr)
            {
                device12 = g_pd3dDeviceParam;
                device12->AddRef();
            }

            CleanupRenderTargetDx12(true);

            // DX11's cleanup keeps its renderer for the next DX11 swapchain
            if (IsRendererBackend("imgui_impl_dx11"))
                ImGui_ImplDX11_Shutdown(false);

            g_pd3dCommandQueue = cq;
            g_pd3dDeviceParam = device12;

            MenuOverlayBase::Dx12Ready();
            _isInited = true;
        }
    }

    {
        ScopedSkipHeapCapture skipHeapCapture {};

        // Render menu
        if (_dx11Device)
            RenderImGui_DX11(pSwapChain);
        else if (_dx12Device)
            RenderImGui_DX12(pSwapChain);
    }

    // release used objects
    if (cq != nullptr)
        cq->Release();

    if (device != nullptr)
        device->Release();

    if (device12 != nullptr)
        device12->Release();
}

void MenuOverlayDx::ApplyThemeStyle() { MenuOverlayBase::ApplyThemeStyle(); }
