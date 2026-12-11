#include "pch.h"
#include "Reprojection_Dx12.h"
#include "swapchain/reprojectionSwapchain.h"

#include <hudfix/Hudfix_Dx12.h>
#include <shaders/reproject/CameraLatch.h>
#include <low_latency/input/camera_scan.h>
#include <hudfix/Hudfix_Dx11.h>
#include <menu/menu_overlay_dx.h>

#include <misc/DeferredRelease.h>
#include <magic_enum.hpp>

void Reprojection_Dx12::ReleaseObjects()
{
    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        DeferredRelease::Release(_uiCommandAllocator[i]);
        DeferredRelease::Release(_uiCommandList[i]);
        DeferredRelease::Release(_scCommandAllocator[i]);
        DeferredRelease::Release(_scCommandList[i]);

        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;

        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;
    }

    ReleaseFences();

    _cameraGate.reset();
    _renderUI.reset();
    _hudlessCompare.reset();
    _mvFlip.reset();
    _depthFlip.reset();

    ReleaseResourceCopies();
}

void Reprojection_Dx12::CreateObjects(ID3D12Device* InDevice)
{
    _device = InDevice;

    if (_uiCommandAllocator[0] != nullptr)
        return;

    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;
        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;

        // UI Command List setup
        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_uiCommandAllocator[i]));
        _uiCommandAllocator[i]->SetName(std::format(L"_uiCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _uiCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_uiCommandList[i]));
        _uiCommandList[i]->SetName(std::format(L"_uiCommandList[{}]", i).c_str());
        _uiCommandList[i]->Close();

        if (_uiFence == nullptr)
        {
            InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_uiFence));
            _uiFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        }

        // Swapchain Command List setup
        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_scCommandAllocator[i]));
        _scCommandAllocator[i]->SetName(std::format(L"_scCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _scCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_scCommandList[i]));
        _scCommandList[i]->SetName(std::format(L"_scCommandList[{}]", i).c_str());
        _scCommandList[i]->Close();

        if (_scFence == nullptr)
        {
            InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_scFence));
            _scFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        }
    }
}

bool Reprojection_Dx12::CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue,
                                                DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain)
{
    IDXGISwapChain* realSwapchain {};
    auto result = factory->CreateSwapChain(cmdQueue, desc, &realSwapchain);

    if (SUCCEEDED(result) && swapChain)
    {
        auto reprojectionSwapchain =
            new ReprojectionDXGISwapChain(realSwapchain, cmdQueue, desc->OutputWindow, 0, false);

        *swapChain = reprojectionSwapchain;

        _gameCommandQueue = cmdQueue;
        _swapChain = *swapChain;
        _hwnd = desc->OutputWindow;
        return true;
    }
    return false;
}

bool Reprojection_Dx12::CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                                 DXGI_SWAP_CHAIN_DESC1* desc,
                                                 DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                 IDXGISwapChain1** swapChain)
{
    IDXGIFactory2* factory2 = nullptr;
    if (factory->QueryInterface(IID_PPV_ARGS(&factory2)) != S_OK)
        return false;

    IDXGISwapChain1* realSwapchain1 {};

    auto result = factory2->CreateSwapChainForHwnd(cmdQueue, hwnd, desc, pFullscreenDesc, nullptr, &realSwapchain1);
    factory2->Release();

    if (SUCCEEDED(result) && swapChain)
    {
        auto reprojectionSwapchain1 = new ReprojectionDXGISwapChain(realSwapchain1, cmdQueue, hwnd, 0, false);

        *swapChain = reprojectionSwapchain1;

        _gameCommandQueue = cmdQueue;
        _swapChain = *swapChain;
        _hwnd = hwnd;
        return true;
    }
    return false;
}

bool Reprojection_Dx12::ReleaseSwapchain(HWND hwnd)
{
    if (hwnd != _hwnd || _hwnd == NULL)
        return false;

    CameraLatch::getInstance().cancelWaits();
    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    ReleaseObjects();
    return true;
}

void Reprojection_Dx12::CreateContext(ID3D12Device* device, FG_Constants& fgConstants)
{
    if (_device != nullptr)
        return;

    _device = device;
    CreateObjects(device);
}

void Reprojection_Dx12::Activate()
{
    if (!_isActive)
    {
        UpdateTarget();
        _isActive = true;
    }
}

void Reprojection_Dx12::Deactivate()
{
    if (_isActive)
        _isActive = false;
}

void Reprojection_Dx12::DestroyFGContext()
{
    Deactivate();
    ReleaseObjects();
}

bool Reprojection_Dx12::Shutdown()
{
    CameraLatch::getInstance().cancelWaits();
    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    DestroyFGContext();
    return true;
}

void Reprojection_Dx12::EvaluateState(ID3D12Device* device, FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    if (State::Instance().isShuttingDown)
        return;

    _constants = fgConstants;

    if (Config::Instance()->IsFGEnabled())
    {
        if (_device == nullptr)
            CreateContext(device, fgConstants);

        if (!IsPaused() && !IsActive())
            Activate();
    }
    else
    {
        Deactivate();
        ReleaseResourceCopies();
        _cameraGate.reset();
        _reproject.reset();
    }

    if (State::Instance().fgChanged)
    {
        LOG_DEBUG("FGchanged");

        State::Instance().fgChanged = false;

        Hudfix_Dx12::ResetCounters();
        Hudfix_Dx11::ResetCounters();

        // Pause for 10 frames
        UpdateTarget();

        // Release FG mutex
        if (Mutex.getOwner() == 2)
            Mutex.unlockThis(2);
    }
}

std::optional<double> Reprojection_Dx12::ReadGpuTime(void* commandQueue)
{
    // In the future we might not be able to use this provided commandQueue
    if (_reproject && _reproject->IsInit() && commandQueue)
    {
        return _reproject->ReadGpuTime((ID3D12CommandQueue*) commandQueue);
    }

    return std::nullopt;
}

bool Reprojection_Dx12::Present()
{
    auto fIndex = GetIndex();

    auto mouseDeltaSinceSim = InputCollection::getInstance().readDeltaSinceSim(_frameCount);
    LOG_TRACE("mouseDeltaSinceSim: x:{}, y:{}", mouseDeltaSinceSim.x, mouseDeltaSinceSim.y);

    _timeSinceSimStart = Util::GetTimestamp() - mouseDeltaSinceSim.startTimestampNs;

    _reprojectionActive = IsActive();

    // 1. Dispatch custom UI and Hudless shaders
    if (Config::Instance()->FGDrawUIOverFG.value_or_default())
    {
        auto ui = GetResource(FG_ResourceType::UIColor, fIndex);
        if (ui && (ui->validity != FG_ResourceValidity::ValidNow))
        {
            if (_renderUI.get() == nullptr ||
                Config::Instance()->FGUIPremultipliedAlpha.value_or_default() != _renderUI->IsPreMultipliedAlpha())
            {
                _renderUI = std::make_unique<RUI_Dx12>("RenderUI", _device,
                                                       Config::Instance()->FGUIPremultipliedAlpha.value_or_default());
            }
            else if (_renderUI->IsInit())
            {
                auto commandList = GetSCCommandList(fIndex);
                _renderUI->Dispatch((IDXGISwapChain3*) _swapChain, commandList, ui->GetResource(), ui->state);
            }
        }
    }

    // if (_reproject && _reproject->IsInit() && _gameCommandQueue)
    //{
    //     if (auto result = _reproject->ReadGpuTime(_gameCommandQueue))
    //     {
    //         LOG_DEBUG("Reprojection GPU time: {} ms", result.value());
    //     }
    // }

    if (IsActive() && !IsPaused())
    {
        auto hudless = GetResource(FG_ResourceType::HudlessColor, fIndex);
        auto depth = GetResource(FG_ResourceType::Depth, fIndex);
        auto velocity = GetResource(FG_ResourceType::Velocity, fIndex);
        if (hudless && (hudless->validity != FG_ResourceValidity::ValidNow) && depth &&
            (depth->validity != FG_ResourceValidity::ValidNow))
        {
            if (_reproject.get() == nullptr)
            {
                _reproject = std::make_unique<Reproject_Dx12>("Reproject", _device);
            }
            else if (_reproject->IsInit())
            {
                auto commandList = GetSCCommandList(fIndex);

                ReprojectionParams params {};

                // The GPU waits for the camera of the next frame, not this present
                bool cameraHeld = false;

                if (_reproject->WantsGameCamera())
                {
                    if (_cameraGate == nullptr)
                        _cameraGate = std::make_unique<CameraGate_Dx12>(_device);

                    cameraHeld =
                        _cameraGate->Hold(_gameCommandQueue, _cameraSeq[fIndex], Reproject::CameraWaitConfigMs());
                }

                FilloutData data {};
                FilloutReprojectionData(data, fIndex);

                // The warp is set up for the camera the GPU waits for, without it the latch pass leaves the frame as
                // it is. Sequence numbers skip 0
                if (cameraHeld && !camerawait::Newer(data.newestCameraSeq, data.renderedCameraSeq))
                    data.newestCameraSeq = data.renderedCameraSeq + 1 != 0 ? data.renderedCameraSeq + 1 : 1;
                data.depthWidth = (uint32_t) depth->width;
                data.depthHeight = (uint32_t) depth->height;

                ID3D12Resource* velocityResource = nullptr;
                D3D12_RESOURCE_STATES velocityState = D3D12_RESOURCE_STATE_COMMON;

                if (velocity && velocity->validity != FG_ResourceValidity::ValidNow)
                {
                    velocityResource = velocity->GetResource();
                    velocityState = velocity->state;

                    data.hasMotionVectors = velocityResource != nullptr;
                    data.mvWidth = (uint32_t) velocity->width;
                    data.mvHeight = velocity->height;

                    // Not every input provides the size
                    if (velocityResource && (data.mvWidth == 0 || data.mvHeight == 0))
                    {
                        auto mvDesc = velocityResource->GetDesc();
                        data.mvWidth = (uint32_t) mvDesc.Width;
                        data.mvHeight = mvDesc.Height;
                    }
                }

                _reproject->FilloutStruct(data, params);
                CameraScan::OnReprojectionFrame(_reproject->WantsGameCamera(), _reproject->NewerCameraReliable());
                _reproject->Dispatch((IDXGISwapChain3*) _swapChain, commandList, params, hudless->GetResource(),
                                     hudless->state, depth->GetResource(), depth->state, velocityResource,
                                     velocityState);

                _reprojectionActive = !_reproject->IsBypassed();
            }
        }
    }

    // 2. Execute the populated command lists
    if (_uiCommandListResetted[fIndex])
    {
        if (_uiCommandList[fIndex]->Close() == S_OK)
            _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[fIndex]);

        _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[fIndex]);
        _uiCommandListResetted[fIndex] = false;
    }

    SubmitSCCommandList(fIndex);

    // Returning false usually means "I didn't present, the caller still needs to call original Present",
    // which aligns with standard pass-through logic if you are purely injecting shaders before Present.
    return false;
}

bool Reprojection_Dx12::SetResource(Dx12Resource* inputResource)
{
    if (inputResource == nullptr || inputResource->resource == nullptr)
        return false;

    auto fIndex = inputResource->frameIndex < 0 ? GetIndex() : inputResource->frameIndex;
    auto& type = inputResource->type;

    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);

    if (type == FG_ResourceType::HudlessColor)
    {
        if (Config::Instance()->FGDisableHudless.value_or_default())
            return false;

        // Making a copy if it's just valid now to be able to use it later
        if (IsActive() && inputResource->validity == FG_ResourceValidity::ValidNow)
            inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;

        if (!_noHudless[fIndex] && (_frameResources[fIndex][type].validity == FG_ResourceValidity::ValidNow))
        {
            return false;
        }

        if (!_noHudless[fIndex] && Config::Instance()->FGOnlyAcceptFirstHudless.value_or_default() &&
            inputResource->validity != FG_ResourceValidity::UntilPresentFromDispatch)
        {
            return false;
        }
    }
    else if (type == FG_ResourceType::Depth || type == FG_ResourceType::Velocity)
    {
        // Making a copy if it's just valid now to be able to use it later
        if (IsActive() && inputResource->validity == FG_ResourceValidity::ValidNow)
            inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;
    }

    auto fResource = &_frameResources[fIndex][type];
    fResource->type = type;
    fResource->state = inputResource->state;
    fResource->validity = inputResource->validity;
    fResource->resource = inputResource->resource;
    fResource->cmdList = inputResource->cmdList;

    fResource->top = inputResource->top;
    fResource->left = inputResource->left;
    fResource->width = inputResource->width;
    fResource->height = inputResource->height;

    // A new resource for the slot, its old copy is stale. A re-tag passes the slot itself
    if (inputResource != fResource)
        fResource->copy = nullptr;

    if (inputResource->cmdList != nullptr && fResource->validity == FG_ResourceValidity::ValidButMakeCopy)
    {
        LOG_DEBUG("Making a resource copy of: {}", magic_enum::enum_name(type));

        ID3D12Resource* copyOutput = nullptr;

        if (_resourceCopy[fIndex].contains(type))
            copyOutput = _resourceCopy[fIndex][type];

        if (!CopyResource(inputResource->cmdList, inputResource->resource, &copyOutput, inputResource->state))
        {
            LOG_ERROR("{}, CopyResource error!", magic_enum::enum_name(type));
            return false;
        }

        _resourceCopy[fIndex][type] = copyOutput;
        _resourceCopy[fIndex][type]->SetName(std::format(L"_resourceCopy[{}][{}]", fIndex, (UINT) type).c_str());
        fResource->copy = copyOutput;
        fResource->state = D3D12_RESOURCE_STATE_COPY_DEST;

        fResource->validity = FG_ResourceValidity::UntilPresent;
    }

    SetResourceReady(type, fIndex);
    return true;
}

void Reprojection_Dx12::SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) { _gameCommandQueue = queue; }

void* Reprojection_Dx12::FrameGenerationContext() { return nullptr; }

void* Reprojection_Dx12::SwapchainContext() { return nullptr; }
