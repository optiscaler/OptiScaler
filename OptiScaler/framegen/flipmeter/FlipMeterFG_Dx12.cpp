#include "pch.h"
#include "FlipMeterFG_Dx12.h"
#include "FlipMeterSwapChain.h"

#include <framegen/CameraProjection.h>
#include <framegen/nvngx/Nvngx_FG.h>
#include <framegen/nvngx/NvngxReprojection_Dx12.h>
#include <framegen/overlap/FGOverlapFlipMeterHost_Dx12.h>
#include <framegen/overlap/FGOverlapPacer.h>

#include <hudfix/Hudfix_Dx11.h>
#include <hudfix/Hudfix_Dx12.h>

#include <low_latency/input/input_common.h>
#include <menu/menu_overlay_dx.h>
#include <misc/DeferredRelease.h>

#include <imgui/ImGuiNotify.hpp>
#include <magic_enum.hpp>

#include <DirectXMath.h>

using namespace DirectX;

// States Streamline hands the DLSSG resources over in, the replacements expect the same
constexpr auto BackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto InputState = D3D12_RESOURCE_STATE_COPY_DEST;

FlipMeterFG_Dx12::FlipMeterFG_Dx12() : IFGFeature_Dx12(), IFGFeature()
{
    _identity[0][0] = _identity[1][1] = _identity[2][2] = _identity[3][3] = 1.0f;
}

feature_version FlipMeterFG_Dx12::Version() { return Nvngx_FG::version(); }

void FlipMeterFG_Dx12::ReleaseObjects()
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
    ReleaseFGQueue();

    _renderUI.reset();
    _hudlessCompare.reset();
    _depthTransfer.reset();

    ReleaseResourceCopies();
}

void FlipMeterFG_Dx12::CreateObjects(ID3D12Device* InDevice)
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

        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_uiCommandAllocator[i]));
        _uiCommandAllocator[i]->SetName(std::format(L"_uiCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _uiCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_uiCommandList[i]));
        _uiCommandList[i]->SetName(std::format(L"_uiCommandList[{}]", i).c_str());
        _uiCommandList[i]->Close();

        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_scCommandAllocator[i]));
        _scCommandAllocator[i]->SetName(std::format(L"_scCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _scCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_scCommandList[i]));
        _scCommandList[i]->SetName(std::format(L"_scCommandList[{}]", i).c_str());
        _scCommandList[i]->Close();
    }

    if (_uiFence == nullptr)
    {
        InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_uiFence));
        _uiFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    }

    if (_scFence == nullptr)
    {
        InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_scFence));
        _scFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    }
}

bool FlipMeterFG_Dx12::CreateProxy(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd, UINT gameBufferCount,
                                   IDXGISwapChain** swapChain, const CreateRealFn& createReal)
{
    if (swapChain == nullptr)
        return false;

    IDXGIFactory* realFactory = nullptr;
    ID3D12CommandQueue* queue = nullptr;

    if (!CheckForRealObject(__FUNCTION__, factory, (IUnknown**) &realFactory))
        realFactory = factory;

    if (!CheckForRealObject(__FUNCTION__, cmdQueue, (IUnknown**) &queue))
        queue = cmdQueue;

    auto presentQueue = FlipMeterSwapChain::CreatePresentQueue(queue);
    if (presentQueue == nullptr)
        return false;

    IDXGISwapChain* real = nullptr;
    auto result = createReal(realFactory, presentQueue.Get(),
                             std::max(gameBufferCount, FlipMeterSwapChain::MinRealBuffers), &real);

    if (FAILED(result) || real == nullptr)
    {
        LOG_ERROR("Real swapchain creation failed: {:X}", (UINT) result);
        return false;
    }

    auto proxy = FlipMeterSwapChain::Create(real, queue, presentQueue.Get(), hwnd, gameBufferCount);

    State::Instance().amdFlipMeterSupported = proxy != nullptr;

    if (proxy == nullptr)
    {
        // The window gets a regular swapchain instead
        real->Release();

        LOG_WARN("Flip metering isn't supported, disabling FGOutput");

        ImGui::InsertNotification(
            { ImGuiToastType::Error, 20000, "Flip Meter output isn't supported\nby this GPU or its driver" });

        Config::Instance()->FGOutput.set_volatile_value(FGOutput::NoFG);
        State::Instance().activeFgOutput = FGOutput::NoFG;

        return false;
    }

    *swapChain = proxy;

    _proxy = proxy;
    _gameCommandQueue = queue;
    _swapChain = proxy;
    _hwnd = hwnd;

    return true;
}

bool FlipMeterFG_Dx12::CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue,
                                               DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain)
{
    return CreateProxy(
        factory, cmdQueue, desc->OutputWindow, desc->BufferCount, swapChain,
        [&](IDXGIFactory* realFactory, ID3D12CommandQueue* queue, UINT bufferCount, IDXGISwapChain** real)
        {
            auto realDesc = *desc;
            realDesc.BufferCount = bufferCount;
            return realFactory->CreateSwapChain(queue, &realDesc, real);
        });
}

bool FlipMeterFG_Dx12::CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                                DXGI_SWAP_CHAIN_DESC1* desc,
                                                DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                IDXGISwapChain1** swapChain)
{
    return CreateProxy(
        factory, cmdQueue, hwnd, desc->BufferCount, (IDXGISwapChain**) swapChain,
        [&](IDXGIFactory* realFactory, ID3D12CommandQueue* queue, UINT bufferCount, IDXGISwapChain** real)
        {
            Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
            auto result = realFactory->QueryInterface(IID_PPV_ARGS(&factory2));
            if (FAILED(result))
                return result;

            auto realDesc = *desc;
            realDesc.BufferCount = bufferCount;
            return factory2->CreateSwapChainForHwnd(queue, hwnd, &realDesc, pFullscreenDesc, nullptr,
                                                    (IDXGISwapChain1**) real);
        });
}

bool FlipMeterFG_Dx12::ReleaseSwapchain(HWND hwnd)
{
    if (hwnd != _hwnd || _hwnd == NULL)
        return false;

    LOG_DEBUG("");

    // Before the overlay cleanup, the presenter can be in the overlay's render of a real present
    StopPresenter();

    MenuOverlayDx::CleanupRenderTarget(true, NULL);

    DestroyFGContext();

    // The real swapchain goes with the references FG hooks release
    if (_proxy != nullptr)
    {
        _proxy->Shutdown();
        _proxy = nullptr;
    }

    return true;
}

void FlipMeterFG_Dx12::CreateContext(ID3D12Device* device, FG_Constants& fgConstants)
{
    _constants = fgConstants;

    CreateObjects(device);
}

int FlipMeterFG_Dx12::ProviderMaxInterpolationCount() { return std::max(Nvngx_FG::getMaxFakeFramesCount(), 1); }

int FlipMeterFG_Dx12::MaxInterpolationCount() const
{
    const int driverMax = _proxy != nullptr ? (int) _proxy->MaxGeneratedFrames() : 1;
    return std::clamp(driverMax, 1, ProviderMaxInterpolationCount());
}

float FlipMeterFG_Dx12::TargetFps()
{
    // The Vulkan output only has the multiplier. While a switch is pending the feature can still run on a provider
    // without InterpolationTime, every provider in use has to take it.
    if (State::Instance().swapchainApi == API::Vulkan || !Nvngx_FG::supportsInterpolationTimeInUse())
        return 0.0f;

    return Config::Instance()->FGFlipMeterTargetFps.value_or_default();
}

UINT FlipMeterFG_Dx12::TargetCount() const
{
    if (_proxy == nullptr)
        return 0;

    const auto config = Config::Instance();

    // At a constant frame rate the frames per game frame change, the swapchain counts the driver's frames itself
    if (TargetFps() > 0.0f)
        return 0;

    const int count = config->FGInterpolationCount(config->FGFlipMeterInterpolationCount.value_or_default());

    return (UINT) std::clamp(count, 1, MaxInterpolationCount());
}

void FlipMeterFG_Dx12::Activate()
{
    if (_isActive || _proxy == nullptr)
        return;

    LOG_DEBUG("");

    _isActive = true;
    _lastDispatchedFrame = 0;
    _framesWithoutInputs = 0;
    _framesToInterpolate = (int) TargetCount();

    if (!IsPaused())
        _proxy->SetGeneratedPerFrame(_framesToInterpolate);
}

void FlipMeterFG_Dx12::Deactivate()
{
    if (!_isActive)
        return;

    LOG_DEBUG("");

    _isActive = false;

    if (_proxy != nullptr)
    {
        _proxy->SetGeneratedFrames(0);
        _proxy->SetGeneratedPerFrame(0);
        _proxy->SetTargetFps(0.0f);
    }
}

void FlipMeterFG_Dx12::DestroyFGContext()
{
    Deactivate();
    ReleaseFeature();
    ReleaseObjects();
}

void FlipMeterFG_Dx12::FlushPresenter()
{
    if (_proxy != nullptr)
        _proxy->FlushPresenter();
}

void FlipMeterFG_Dx12::StopPresenter()
{
    if (_proxy != nullptr)
        _proxy->StopPresenter();
}

// Overlays that hook Present (REFramework) rebuild their renderer in the first Present after the game's swapchain
// creation and expect it on the game's thread, next to their game side frame
void FlipMeterFG_Dx12::SwapchainReused()
{
    if (_proxy == nullptr)
        return;

    LOG_DEBUG("Next present inline");
    _proxy->PresentNextInline(&Mutex);
}

bool FlipMeterFG_Dx12::Shutdown()
{
    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    DestroyFGContext();
    return true;
}

void FlipMeterFG_Dx12::EvaluateState(ID3D12Device* device, FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    auto& state = State::Instance();

    // Without its swapchain there is nothing to generate for
    if (state.isShuttingDown || _proxy == nullptr)
        return;

    _constants = fgConstants;

    if (Config::Instance()->IsFGEnabled())
    {
        if (_uiCommandAllocator[0] == nullptr)
        {
            CreateContext(device, fgConstants);

            // Pause for 10 frames
            UpdateTarget();
        }
        else if (state.fgChanged)
        {
            LOG_DEBUG("FGChanged");
            Deactivate();

            // Pause for 10 frames
            UpdateTarget();
        }
        else if (!IsActive() && !IsPaused())
        {
            Activate();
        }
    }
    else if (IsActive())
    {
        LOG_DEBUG("!FGEnabled");
        Disable();
        ReleaseResourceCopies();

        state.clearCapturedHudlesses = true;
        Hudfix_Dx12::ResetCounters();
        Hudfix_Dx11::ResetCounters();
    }

    if (state.fgChanged)
    {
        state.fgChanged = false;

        Hudfix_Dx12::ResetCounters();
        Hudfix_Dx11::ResetCounters();

        // Release FG mutex
        if (Mutex.getOwner() == 2)
            Mutex.unlockThis(2);
    }

    state.scChanged = false;
}

void FlipMeterFG_Dx12::ReleaseFeature()
{
    if (_handle != nullptr)
    {
        // The FG queue can still run the feature's evaluates, which the game's queue doesn't wait for
        WaitForFGQueue();

        auto result = Nvngx_FG::D3D12_ReleaseFeature(_handle);
        LOG_DEBUG("ReleaseFeature result: {:X}", (UINT) result);
        _handle = nullptr;
    }

    _featureFailed = false;
}

bool FlipMeterFG_Dx12::EnsureFeature(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* backbuffer)
{
    const auto desc = backbuffer->GetDesc();
    const bool changed = desc.Width != _featureWidth || desc.Height != _featureHeight || desc.Format != _featureFormat;

    if (changed)
        ReleaseFeature();
    else if (_handle != nullptr)
        return true;
    else if (_featureFailed)
        return false;

    _featureWidth = desc.Width;
    _featureHeight = desc.Height;
    _featureFormat = desc.Format;

    // The game's own NGX init already reaches the replacement
    if (!_ngxInited && !State::Instance().nvngxDx12Inited)
    {
        NVSDK_NGX_FeatureCommonInfo featureInfo {};
        auto result = Nvngx_FG::D3D12_Init_Ext(0x1337, L".", _device, NVSDK_NGX_Version_API, &featureInfo);

        if (result != NVSDK_NGX_Result_Success)
        {
            LOG_ERROR("Nvngx replacement init failed: {:X}", (UINT) result);
            _featureFailed = true;
            return false;
        }

        _ngxInited = true;
    }

    _parameters.Reset();
    Nvngx_FG::D3D12_PopulateParameters_Impl(&_parameters);

    _parameters.Set("Width", (unsigned int) desc.Width);
    _parameters.Set("Height", (unsigned int) desc.Height);
    _parameters.Set("DLSSG.BackbufferFormat", (unsigned int) desc.Format);
    _parameters.Set("CreationNodeMask", 1u);
    _parameters.Set("VisibilityNodeMask", 1u);

    auto result = Nvngx_FG::D3D12_CreateFeature(cmdList, NVSDK_NGX_Feature_FrameGeneration, &_parameters, &_handle);

    if (result != NVSDK_NGX_Result_Success || _handle == nullptr)
    {
        LOG_ERROR("Nvngx replacement CreateFeature failed: {:X}", (UINT) result);
        _handle = nullptr;
        _featureFailed = true;
        return false;
    }

    LOG_INFO("Nvngx replacement feature created: {}x{}, format: {}", desc.Width, desc.Height, (UINT) desc.Format);

    return true;
}

static void SetSubrect(NVNGX_Parameters& parameters, const std::string& name, UINT left, UINT top, UINT width,
                       UINT height)
{
    parameters.Set((name + "SubrectBaseX").c_str(), left);
    parameters.Set((name + "SubrectBaseY").c_str(), top);
    parameters.Set((name + "SubrectWidth").c_str(), width);
    parameters.Set((name + "SubrectHeight").c_str(), height);
}

// Inputs don't always give the size of what they tag
static void ResourceSize(Dx12Resource* resource, UINT& width, UINT& height)
{
    width = (UINT) resource->width;
    height = resource->height;

    if (width == 0 || height == 0)
    {
        const auto desc = resource->GetResource()->GetDesc();
        width = (UINT) desc.Width;
        height = desc.Height;
    }
}

// DLSSG's HDR flag describes the backbuffer, the input's describes the upscaler's colors, HDR before tone mapping
// even with an 8 bit backbuffer. Apex picks its program by the pair: scRGB for float, PQ for 10 bit and sRGB for 8
// bit, and has none for 8 bit with HDR.
static bool BackbufferHdr(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;

    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return State::Instance().outputColorSpace.transfer == ColorTransfer::PQ;

    default:
        return false;
    }
}

void FlipMeterFG_Dx12::SetFrameParameters(int fIndex, ID3D12Resource* backbuffer, Dx12Resource* depth,
                                          Dx12Resource* velocity, Dx12Resource* hudless)
{
    const auto backbufferDesc = backbuffer->GetDesc();

    UINT64 rectWidth = 0;
    UINT rectHeight = 0;
    UINT rectLeft = 0;
    UINT rectTop = 0;
    // The upscaler's output size isn't the frame's rect: games can upscale each view of a split screen on its own, and
    // the replacements may leave everything outside the rect unwritten. Without a rect the whole backbuffer is used.
    const bool upscalerInput = State::Instance().activeFgInput == FGInput::Upscaler;
    if (!upscalerInput)
    {
        GetInterpolationRect(rectWidth, rectHeight, fIndex);
        GetInterpolationPos(rectLeft, rectTop, fIndex);
    }

    if (rectWidth == 0 || rectHeight == 0 || rectLeft + rectWidth > backbufferDesc.Width ||
        rectTop + rectHeight > backbufferDesc.Height)
    {
        rectWidth = backbufferDesc.Width;
        rectHeight = backbufferDesc.Height;
        rectLeft = 0;
        rectTop = 0;
    }

    UINT depthWidth = 0;
    UINT depthHeight = 0;
    UINT mvWidth = 0;
    UINT mvHeight = 0;
    ResourceSize(depth, depthWidth, depthHeight);
    ResourceSize(velocity, mvWidth, mvHeight);

    // OptiFG uses the whole backbuffer. A HUDLess from an individual view may not cover it.
    auto* hudlessResource = hudless != nullptr ? hudless->GetResource() : nullptr;
    if (upscalerInput && hudlessResource != nullptr)
    {
        const auto hudlessDesc = hudlessResource->GetDesc();
        if (hudless->left != 0 || hudless->top != 0 || (hudless->width != 0 && hudless->width < rectWidth) ||
            (hudless->height != 0 && hudless->height < rectHeight) || hudlessDesc.Width < rectWidth ||
            hudlessDesc.Height < rectHeight)
        {
            hudlessResource = nullptr;
        }
    }

    _parameters.Set("DLSSG.Backbuffer", backbuffer);
    _parameters.Set("DLSSG.Depth", depth->GetResource());
    _parameters.Set("DLSSG.MVecs", velocity->GetResource());
    _parameters.Set("DLSSG.HUDLess", hudlessResource);
    _parameters.Set("DLSSG.UI", (ID3D12Resource*) nullptr);
    _parameters.Set("DLSSG.OutputReal", (ID3D12Resource*) nullptr);

    SetSubrect(_parameters, "DLSSG.Backbuffer", rectLeft, rectTop, (UINT) rectWidth, rectHeight);
    SetSubrect(_parameters, "DLSSG.OutputInterpolated", rectLeft, rectTop, (UINT) rectWidth, rectHeight);
    SetSubrect(_parameters, "DLSSG.Depth", 0, 0, depthWidth, depthHeight);
    SetSubrect(_parameters, "DLSSG.MVecs", 0, 0, mvWidth, mvHeight);
    if (upscalerInput && hudlessResource == nullptr)
        SetSubrect(_parameters, "DLSSG.HUDLess", 0, 0, 0, 0);
    else
        SetSubrect(_parameters, "DLSSG.HUDLess", rectLeft, rectTop, (UINT) rectWidth, rectHeight);
    SetSubrect(_parameters, "DLSSG.UI", 0, 0, 0, 0);

    // DLSSG wants near < far, the upscaler input has them swapped for inverted depth like FFX wants
    float cameraNear = std::min(_cameraNear[fIndex], _cameraFar[fIndex]);
    float cameraFar = std::max(_cameraNear[fIndex], _cameraFar[fIndex]);

    if (IsInfiniteDepth())
        cameraFar = std::numeric_limits<float>::infinity();

    const float vFov = _cameraVFov[fIndex];
    const float aspectRatio = _cameraAspectRatio[fIndex];

    memset(_cameraViewToClip, 0, sizeof(_cameraViewToClip));
    memset(_clipToCameraView, 0, sizeof(_clipToCameraView));

    // Can't be built from invalid values, the replacements fall back to near, far and FOV without it
    if (cameraNear > 0.0f && std::isfinite(cameraNear) && !XMScalarNearEqual(vFov, 0.0f, 0.00001f) &&
        !XMScalarNearEqual(aspectRatio, 0.0f, 0.00001f))
    {
        const float matrixFar = XMScalarNearEqual(cameraNear, cameraFar, 0.00001f) ? cameraFar + 1.0f : cameraFar;

        // A reverse-Z projection for inverted depth, replacements read near and far back out of it
        const auto viewToClip =
            CameraProjection::Perspective(vFov, aspectRatio, IsInvertedDepth() ? matrixFar : cameraNear,
                                          IsInvertedDepth() ? cameraNear : matrixFar, true);

        XMStoreFloat4x4((XMFLOAT4X4*) _cameraViewToClip, viewToClip);
        XMStoreFloat4x4((XMFLOAT4X4*) _clipToCameraView, XMMatrixInverse(nullptr, viewToClip));
    }

    // The input's own projection, which its depth and camera motion were made with
    if (_projectionKnown[fIndex])
    {
        memcpy(_cameraViewToClip, _viewToClip[fIndex], sizeof(_cameraViewToClip));
        memcpy(_clipToCameraView, _clipToView[fIndex], sizeof(_clipToCameraView));
    }

    _parameters.Set("DLSSG.CameraViewToClip", (void*) _cameraViewToClip);
    _parameters.Set("DLSSG.ClipToCameraView", (void*) _clipToCameraView);
    _parameters.Set("DLSSG.ClipToLensClip", (void*) _identity);

    // The input's camera motion, in place of a camera standing still
    if (_cameraMotionKnown[fIndex])
    {
        memcpy(_inputClipToPrevClip, _clipToPrevClip[fIndex], sizeof(_inputClipToPrevClip));
        memcpy(_inputPrevClipToClip, _prevClipToClip[fIndex], sizeof(_inputPrevClipToClip));
        _parameters.Set("DLSSG.ClipToPrevClip", (void*) _inputClipToPrevClip);
        _parameters.Set("DLSSG.PrevClipToClip", (void*) _inputPrevClipToClip);
    }
    else
    {
        _parameters.Set("DLSSG.ClipToPrevClip", (void*) _identity);
        _parameters.Set("DLSSG.PrevClipToClip", (void*) _identity);
    }

    _parameters.Set("DLSSG.CameraNear", cameraNear);
    _parameters.Set("DLSSG.CameraFar", cameraFar);
    _parameters.Set("DLSSG.CameraFOV", vFov);
    _parameters.Set("DLSSG.CameraAspectRatio", aspectRatio);
    _parameters.Set("DLSSG.CameraPinholeOffsetX", 0.0f);
    _parameters.Set("DLSSG.CameraPinholeOffsetY", 0.0f);

    // Inputs without camera vectors leave them at zero
    const bool hasCamera =
        _cameraPosition[fIndex][0] != 0.0f || _cameraPosition[fIndex][1] != 0.0f || _cameraPosition[fIndex][2] != 0.0f;

    const float defaultUp[3] = { 0.0f, 0.0f, 1.0f };
    const float defaultRight[3] = { 0.0f, 1.0f, 0.0f };
    const float defaultForward[3] = { 1.0f, 0.0f, 0.0f };

    auto setVector = [&](const char* name, const float* vector)
    {
        _parameters.Set(std::format("DLSSG.Camera{}X", name).c_str(), vector[0]);
        _parameters.Set(std::format("DLSSG.Camera{}Y", name).c_str(), vector[1]);
        _parameters.Set(std::format("DLSSG.Camera{}Z", name).c_str(), vector[2]);
    };

    // With the input's own projection and no camera position the basis follows its handedness, as for the DLSSG
    // output: w = +z looks down +z
    const bool inputBasis = !hasCamera && _projectionKnown[fIndex];
    const float inputUp[3] = { 0.0f, 1.0f, 0.0f };
    const float inputRight[3] = { 1.0f, 0.0f, 0.0f };
    const float inputForward[3] = { 0.0f, 0.0f, _viewToClip[fIndex][11] < 0.0f ? -1.0f : 1.0f };

    setVector("Pos", _cameraPosition[fIndex]);
    setVector("Up", hasCamera ? _cameraUp[fIndex] : inputBasis ? inputUp : defaultUp);
    setVector("Right", hasCamera ? _cameraRight[fIndex] : inputBasis ? inputRight : defaultRight);
    setVector("Fwd", hasCamera ? _cameraForward[fIndex] : inputBasis ? inputForward : defaultForward);

    _parameters.Set("DLSSG.JitterOffsetX", _jitterX[fIndex]);
    _parameters.Set("DLSSG.JitterOffsetY", _jitterY[fIndex]);

    // Streamline normalizes its mvecScale to the buffer size, but the NGX parameter it hands DLSSG is the scale to
    // pixels, which the replacements pass to FFX as is. The inputs already give the scale to pixels.
    _parameters.Set("DLSSG.MvecScaleX", _mvScaleX[fIndex]);
    _parameters.Set("DLSSG.MvecScaleY", _mvScaleY[fIndex]);

    const bool reset = _reset[fIndex] != 0 && !Config::Instance()->FGSkipReset.value_or_default();

    _parameters.Set("DLSSG.Reset", reset ? 1u : 0u);
    _parameters.Set("DLSSG.BackbufferFrameID", (unsigned int) _frameCount);
    _parameters.Set("DLSSG.ColorBuffersHDR", BackbufferHdr(backbufferDesc.Format) ? 1u : 0u);
    _parameters.Set("DLSSG.DepthInverted", IsInvertedDepth() ? 1u : 0u);
    _parameters.Set("DLSSG.CameraMotionIncluded", 1u);
    _parameters.Set("DLSSG.OrthoProjection", 0u);
    _parameters.Set("DLSSG.MvecJittered", IsJitteredMVs() ? 1u : 0u);
    _parameters.Set("DLSSG.MvecDilated", IsLowResMV() ? 0u : 1u);
    _parameters.Set("DLSSG.NotRenderingGameFrames", 0u);
    _parameters.Set("DLSSG.EnableInterp", 1u);

    // The list is open and gets submitted here. Without IsRecording, replacements like Nukem's reset the list with
    // CmdAlloc, close it and submit it on CmdQueue themselves, leaving the rest of the list closed.
    _parameters.Set("DLSSG.IsRecording", 1u);
    _parameters.Set("DLSSG.CmdAlloc", (void*) _scCommandAllocator[fIndex]);
    _parameters.Set("DLSSG.CmdQueue", (void*) _gameCommandQueue);
}

bool FlipMeterFG_Dx12::EvaluateFrame(ID3D12GraphicsCommandList* cmdList, UINT multiFrameCount, UINT multiFrameIndex,
                                     ID3D12Resource* output)
{
    _parameters.Set("DLSSG.MultiFrameCount", multiFrameCount);
    _parameters.Set("DLSSG.MultiFrameIndex", multiFrameIndex);
    _parameters.Set("DLSSG.OutputInterpolated", output);

    auto result = Nvngx_FG::D3D12_EvaluateFeature(cmdList, _handle, &_parameters, nullptr);

    if (result != NVSDK_NGX_Result_Success)
    {
        LOG_ERROR("Nvngx replacement evaluate {} of {} failed: {:X}", multiFrameIndex, multiFrameCount, (UINT) result);
        return false;
    }

    return true;
}

// Apex only copies a 24 bit depth plane when its copy rows are exactly 4 bytes a texel, 256 byte aligned. AMD pads
// them more (9728 bytes for 2305 texels), Apex then generates nothing. Float depth has no planes to copy.
Dx12Resource FlipMeterFG_Dx12::FloatDepth(ID3D12GraphicsCommandList* cmdList, Dx12Resource& depth)
{
    auto source = depth.GetResource();
    const auto format = source->GetDesc().Format;

    if (format != DXGI_FORMAT_R24G8_TYPELESS && format != DXGI_FORMAT_D24_UNORM_S8_UINT)
        return depth;

    if (_depthTransfer == nullptr)
        _depthTransfer = std::make_unique<FT_Dx12>("FlipMeterDepth", _device, DXGI_FORMAT_R32_FLOAT);

    if (!_depthTransfer->IsInit() ||
        !_depthTransfer->CreateBufferResource(_device, source, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
    {
        return depth;
    }

    constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    _depthTransfer->SetBufferState(cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ResourceBarrier(cmdList, source, depth.state, readState);
    const bool converted = _depthTransfer->Dispatch(cmdList, source, _depthTransfer->Buffer());
    ResourceBarrier(cmdList, source, readState, depth.state);

    if (!converted)
        return depth;

    _depthTransfer->SetBufferState(cmdList, InputState);

    auto result = depth;
    result.resource = _depthTransfer->Buffer();
    result.copy = nullptr;
    result.state = InputState;

    return result;
}

bool FlipMeterFG_Dx12::Dispatch(int fIndex)
{
    if (_proxy == nullptr || !IsGenerating())
        return false;

    if (!IsResourceReady(FG_ResourceType::Depth, fIndex) || !IsResourceReady(FG_ResourceType::Velocity, fIndex))
    {
        // Metering more frames than get presented paces the game's frames to a fraction of the refresh rate, and the
        // FPS limit scales with the generated frame count
        if (_framesWithoutInputs < IdleAfterFrames && ++_framesWithoutInputs == IdleAfterFrames)
        {
            LOG_INFO("No Depth or Velocity for {} frames, metering off until they come back", IdleAfterFrames);
            _framesToInterpolate = 0;
            _proxy->SetGeneratedPerFrame(0);
            _proxy->SetTargetFps(0.0f);
        }
        else if (_framesWithoutInputs < IdleAfterFrames)
        {
            LOG_WARN("Depth or Velocity is not ready, skipping");
        }

        return false;
    }

    _framesWithoutInputs = 0;

    _proxy->SetTargetFps(TargetFps());
    const bool constant = _proxy->IsConstantRate();
    const UINT count = TargetCount();

    if (count != (UINT) _framesToInterpolate && !constant)
    {
        LOG_INFO("Interpolation count changed {} -> {}", _framesToInterpolate, count);
        _framesToInterpolate = (int) count;
    }

    _proxy->SetGeneratedPerFrame(count);

    // The swapchain only shows generated frames while the driver paces them or at a constant rate, it applies a new
    // count with its next present
    if (!constant && (count == 0 || !_proxy->IsMetering()))
        return false;

    auto depth = GetResource(FG_ResourceType::Depth, fIndex);
    auto velocity = GetResource(FG_ResourceType::Velocity, fIndex);
    auto hudless = GetResource(FG_ResourceType::HudlessColor, fIndex);
    auto backbuffer = _proxy->GameBuffer();

    if (!depth || !velocity || backbuffer == nullptr)
        return false;

    const bool useHudless = hudless && IsResourceReady(FG_ResourceType::HudlessColor, fIndex) &&
                            !Config::Instance()->FGDisableHudless.value_or_default();

    // At a constant rate the planned positions before the game's frame, as many as the replacement generates
    float times[FlipMeterSwapChain::MaxConstantFrames] {};
    UINT frames = count;
    bool showReal = true;

    if (constant)
    {
        float positions[FlipMeterSwapChain::MaxConstantFrames] {};
        const UINT planned = _proxy->PlanConstantFrames(positions);
        const UINT maxFrames = (UINT) ProviderMaxInterpolationCount();

        frames = 0;

        for (UINT i = 0; i < planned && frames < maxFrames && positions[i] < 1.0f; i++)
            times[frames++] = positions[i];

        // Without frames the game's frame alone, or nothing when the game is faster than the target
        showReal = frames < planned;
        _framesToInterpolate = std::max((int) frames - (showReal ? 0 : 1), 0);
    }

    auto cmdList = GetSCCommandList(fIndex);

    if (cmdList == nullptr || !EnsureFeature(cmdList, backbuffer))
        return false;

    // DLSS Enabler advances to the game's frame and runs its optical flow with MultiFrameIndex 1, and only moves the
    // game's frame into its history with MultiFrameIndex == MultiFrameCount. At a constant rate each frame gets its
    // FrameInterpolation.InterpolationTime, and a game frame without any still gets one call, into a buffer that isn't
    // shown.
    const UINT calls = constant ? std::max(frames, 1u) : frames;

    // Before anything of the set is recorded: the list the evaluates go into has to be of the type of the queue that
    // executes it, and the provider records into it before the plan says whether the set has a capture
    const bool onFGQueue = PrepareFGQueue(fIndex, calls);

    auto depthInput = FloatDepth(cmdList, *depth);
    Dx12Resource* inputs[] = { &depthInput, &*velocity, useHudless ? &*hudless : nullptr };

    ResourceBarrier(cmdList, backbuffer, D3D12_RESOURCE_STATE_PRESENT, BackbufferState);

    for (auto input : inputs)
    {
        if (input != nullptr)
            ResourceBarrier(cmdList, input->GetResource(), input->state, InputState);
    }

    SetFrameParameters(fIndex, backbuffer, &depthInput, &*velocity, useHudless ? &*hudless : nullptr);

    UINT generated = 0;

    // The FG overlap's core calls this host for the flip meter's evaluates, also for the sets that run on the game's
    // queue
    auto& host = FGOverlapFlipMeterHost_Dx12::Instance();
    FGOverlap::ScopedHost scopedHost(&host);

    if (onFGQueue)
    {
        const bool split = EvaluateOnFGQueue(fIndex, cmdList, calls, frames, constant ? times : nullptr, generated);
        host.EndSet();

        if (!split)
            return false;
    }
    else
    {
        host.StartSet(cmdList, nullptr, nullptr);

        // A set before ran on the FG queue: this one's evaluates use the provider's resources after it
        if (_fgFence != nullptr && _fgFenceValue != 0)
            _gameCommandQueue->Wait(_fgFence, _fgFenceValue);

        for (UINT i = 0; i < calls; i++)
        {
            auto output = _proxy->GeneratedBuffer(i);

            if (constant)
                _parameters.Set("FrameInterpolation.InterpolationTime", frames > 0 ? times[i] : 0.5f);

            if (output == nullptr || !EvaluateFrame(cmdList, calls, i + 1, output))
                break;

            if (i < frames)
                generated++;

            // The GPU only switches to the presenter's queue between submissions, and the driver releases its held
            // flips through it, so each frame goes in a submission of its own. The allocator stays in use until the
            // last one.
            if (i + 1 < calls)
            {
                const bool closed = cmdList->Close() == S_OK;

                if (closed)
                    _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &cmdList);

                if (!closed || cmdList->Reset(_scCommandAllocator[fIndex], nullptr) != S_OK)
                {
                    LOG_ERROR("Splitting the FG command list failed");
                    _scCommandListResetted[fIndex] = false;
                    host.EndSet();
                    return false;
                }
            }
        }

        host.EndSet();
    }

    if (constant)
        _parameters.Set("FrameInterpolation.InterpolationTime", 0.0f);

    // On the FG queue path, cmdList is the game's list after the release
    for (auto input : inputs)
    {
        if (input != nullptr)
            ResourceBarrier(cmdList, input->GetResource(), InputState, input->state);
    }

    ResourceBarrier(cmdList, backbuffer, BackbufferState, D3D12_RESOURCE_STATE_PRESENT);

    // A frame that couldn't be generated leaves a gap the game's frame fills
    _proxy->SetGeneratedFrames(generated, showReal || generated < frames);

    LOG_DEBUG("_frameCount: {}, fIndex: {}, generated: {} of {}, real: {}, FG queue: {}", _frameCount, fIndex,
              generated, frames, showReal, onFGQueue);

    return generated > 0;
}

// The FG overlap of the flip meter (framegen/overlap/FGOverlap.h). For a set whose inputs get
// captured, one present of the game:
//   game's queue: [its list so far: UI, FloatDepth, input barriers] Signal(_fgInputsFence, g)
//   FG queue:     Wait(the presenter's copies of the buffer set) Wait(_fgInputsFence, g)
//                 [capture list] Signal(_fgFence, c) [evaluate 1] Signal(_fgFence, e1) ... [evaluate n] Signal(en)
//   game's queue: Wait(_fgFence, release) [barriers back, the rest of its list] [the swapchain's copy of the game's
//                 frame] ... the game's next frame
//   presenter:    waits for en on the CPU and on its queue before it copies the generated frames
// release is c (AfterCapture with a capture list), e1 (AfterFirstFrame, or a capture in evaluate 1's list), the
// evaluate FGOverlapMaxFrames moves it to, or en when the set got no capture after all.
//
// The FG queue is COMPUTE like Streamline's: on AMD's GPUs, the only ones the flip meter runs on, a second DIRECT queue
// shares the graphics pipe with the game's and couldn't run beside its frame. Nothing on it needs DIRECT: the providers
// record the same evaluates into Streamline's compute lists, the capture lists only copy and run compute shaders (the
// HUD copy), and the states the inputs are handed over in (NON_PIXEL_SHADER_RESOURCE, COPY_DEST) and the outputs'
// UNORDERED_ACCESS are compute states. The transitions from and to the game's states (depth, render target, present)
// need DIRECT and stay on the game's list, with FloatDepth. The providers take only a capture list of the evaluate
// list's type, so the capture runs on the FG queue right before evaluate 1 and the game's queue waits for it, like
// Streamline's game queue waits for its compute queue.
//
// Order between sets: everything of the provider's after the first set on the FG queue is ordered by it, a set that
// runs on the game's queue waits for the FG queue first. That also keeps the ring requirement of IFGOverlapHost:
// captures and evaluates run on the one queue in order.
void FlipMeterFG_Dx12::LogOverlapState(std::string state)
{
    if (state == _overlapState)
        return;

    // Sets can alternate, at a constant rate with a frame count that changes
    if (_overlapStateChanges < OverlapInfoChanges)
    {
        _overlapStateChanges++;
        LOG_INFO("Flip Meter FG overlap: {}", state);
    }
    else
    {
        LOG_DEBUG("Flip Meter FG overlap: {}", state);
    }

    _overlapState = std::move(state);
}

bool FlipMeterFG_Dx12::EnsureFGQueue()
{
    if (_fgQueue != nullptr)
        return true;

    if (_fgQueueFailed || _device == nullptr || _gameCommandQueue == nullptr)
        return false;

    D3D12_COMMAND_QUEUE_DESC desc {};
    desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    desc.NodeMask = _gameCommandQueue->GetDesc().NodeMask;

    bool created = SUCCEEDED(_device->CreateCommandQueue(&desc, IID_PPV_ARGS(&_fgQueue))) &&
                   SUCCEEDED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fgFence))) &&
                   SUCCEEDED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fgInputsFence)));

    for (size_t i = 0; created && i < BUFFER_COUNT; i++)
    {
        created = SUCCEEDED(_device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&_fgAllocator[i]))) &&
                  SUCCEEDED(_device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&_fgCaptureAllocator[i])));

        if (created)
        {
            _fgAllocator[i]->SetName(std::format(L"_fgAllocator[{}]", i).c_str());
            _fgCaptureAllocator[i]->SetName(std::format(L"_fgCaptureAllocator[{}]", i).c_str());
        }
    }

    created =
        created &&
        SUCCEEDED(_device->CreateCommandList(0, desc.Type, _fgAllocator[0], nullptr, IID_PPV_ARGS(&_fgCommandList))) &&
        SUCCEEDED(_fgCommandList->Close()) &&
        SUCCEEDED(
            _device->CreateCommandList(0, desc.Type, _fgCaptureAllocator[0], nullptr, IID_PPV_ARGS(&_fgCaptureList))) &&
        SUCCEEDED(_fgCaptureList->Close());

    if (created)
    {
        _fgFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        created = _fgFenceEvent != nullptr;
    }

    if (!created)
    {
        LOG_ERROR("Flip Meter FG overlap: the FG queue couldn't be created, sets run on the game's queue");
        ReleaseFGQueue();
        _fgQueueFailed = true;
        return false;
    }

    _fgQueue->SetName(L"Flip Meter FG queue");
    _fgCommandList->SetName(L"_fgCommandList");
    _fgCaptureList->SetName(L"_fgCaptureList");

    LOG_INFO("Flip Meter FG overlap: FG queue created, type COMPUTE, normal priority");

    // Outside the game's frames for LatencyFleX 2 and the driver's Reflex, like Streamline's queue
    InputCommon::fg_queue_created(_fgQueue);

    return true;
}

void FlipMeterFG_Dx12::WaitForFGQueue()
{
    if (_fgFence != nullptr && _fgFenceValue != 0)
        WaitForFenceValue(_fgFence, _fgFenceEvent, _fgFenceValue);
}

void FlipMeterFG_Dx12::ReleaseFGQueue()
{
    // What it still runs uses the allocators, and the provider's resources until it's done
    WaitForFGQueue();

    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        DeferredRelease::Release(_fgAllocator[i]);
        DeferredRelease::Release(_fgCaptureAllocator[i]);
        _fgAllocatorValues[i] = 0;
    }

    DeferredRelease::Release(_fgCommandList);
    DeferredRelease::Release(_fgCaptureList);
    DeferredRelease::Release(_fgQueue);

    // Queued frames of the swapchain keep a reference of their fence
    DeferredRelease::Release(_fgFence);
    DeferredRelease::Release(_fgInputsFence);

    if (_fgFenceEvent != nullptr)
    {
        CloseHandle(_fgFenceEvent);
        _fgFenceEvent = nullptr;
    }

    _fgFenceValue = 0;
    _fgInputsValue = 0;
    _fgQueueFailed = false;
    _overlapRetrySets = 0;
}

bool FlipMeterFG_Dx12::PrepareFGQueue(int fIndex, UINT calls)
{
    const auto mode = FGOverlap::Mode();

    if (mode == FGOverlapMode::Off)
    {
        if (!_overlapState.empty())
            LogOverlapState("off");

        return false;
    }

    // What makes the core give the set no capture, known before the set. The rest (a switch requested meanwhile, a
    // failed evaluate, a provider that doesn't capture after all) shows in the plan: such a set runs on the FG queue
    // with the game waiting for all of it, and the sets after it run on the game's queue for a while.
    const bool cooperative =
        Nvngx_FG::supportsCaptureList() && !Config::Instance()->NvngxFGMakeDepthCopy.value_or_default();
    const bool generic = !Nvngx_FG::dx12OutputsWrittenLater();
    const int providerMax = Nvngx_FG::getMaxFakeFramesCount();

    std::string blocked;

    if (calls == 0)
        blocked = "no frames to generate";
    else if (Nvngx_FG::SwitchPending())
        blocked = "a provider switch is pending, its feature is made on the evaluate's command list";
    else if (NvngxReprojection_Dx12::Enabled())
        blocked = "the reprojection over Nvngx FG reads the game's images on every evaluate";
    else if (!cooperative && !generic)
        blocked =
            "the provider doesn't capture its inputs (or Fix broken visuals is on) and the generic capture can't be "
            "used with it";
    else if (providerMax > 0 && calls > (UINT) providerMax)
        blocked = "more generated frames than the provider makes";
    else if (!FGOverlap::ReleaseAfter(mode, true, mode == FGOverlapMode::AfterCapture, calls, FGOverlap::MaxFrames()))
        blocked = std::format("{} generated frame(s) can't be released early with FGOverlap {}", calls,
                              magic_enum::enum_name(mode));
    else if (_overlapRetrySets > 0)
        blocked = "a set before got no capture, the FG queue is tried again later";

    if (!blocked.empty())
    {
        if (_overlapRetrySets > 0)
            _overlapRetrySets--;

        LogOverlapState(std::format("today's path on the game's queue, {}", blocked));
        return false;
    }

    if (!EnsureFGQueue())
        return false;

    // The slot's lists of BUFFER_COUNT sets ago are done
    if (!WaitForFenceValue(_fgFence, _fgFenceEvent, _fgAllocatorValues[fIndex]))
    {
        LogOverlapState("today's path on the game's queue, the FG queue didn't get done with a set");
        return false;
    }

    if (FAILED(_fgAllocator[fIndex]->Reset()) || FAILED(_fgCaptureAllocator[fIndex]->Reset()) ||
        FAILED(_fgCommandList->Reset(_fgAllocator[fIndex], nullptr)))
    {
        LogOverlapState("today's path on the game's queue, the FG queue's command lists couldn't be reset");
        return false;
    }

    return true;
}

bool FlipMeterFG_Dx12::EvaluateOnFGQueue(int fIndex, ID3D12GraphicsCommandList* cmdList, UINT calls, UINT frames,
                                         const float* times, UINT& generated)
{
    auto& host = FGOverlapFlipMeterHost_Dx12::Instance();

    // GeneratedBuffer's reuse rule: the FG queue, which writes them, waits for the presenter's copies of their set
    std::vector<ID3D12Resource*> outputs;
    outputs.reserve(calls);

    for (UINT i = 0; i < calls; i++)
    {
        auto output = _proxy->GeneratedBuffer(i, _fgQueue);

        if (output == nullptr)
            break;

        outputs.push_back(output);
    }

    // What reads the game's resources before the capture runs on the game's queue, the FG queue starts after it. The
    // game's allocator stays in use until the list's last part, as with the split per frame.
    const bool closed = cmdList->Close() == S_OK;

    if (closed)
        _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &cmdList);

    if (!closed || FAILED(_gameCommandQueue->Signal(_fgInputsFence, _fgInputsValue + 1)) ||
        cmdList->Reset(_scCommandAllocator[fIndex], nullptr) != S_OK)
    {
        LOG_ERROR("Splitting the FG command list for the FG queue failed");
        _scCommandListResetted[fIndex] = false;
        _fgCommandList->Close();
        return false;
    }

    _fgInputsValue++;
    _fgQueue->Wait(_fgInputsFence, _fgInputsValue);

    // With DLSSG.IsRecording the providers submit nothing themselves, these only have to match the list
    _parameters.Set("DLSSG.CmdAlloc", (void*) _fgAllocator[fIndex]);
    _parameters.Set("DLSSG.CmdQueue", (void*) _fgQueue);

    host.StartSet(_fgCommandList, _fgCaptureList, _fgCaptureAllocator[fIndex]);

    const UINT64 before = _fgFenceValue;
    UINT64 captureValue = 0;
    std::vector<UINT64> values;
    values.reserve(outputs.size());
    bool open = true;

    auto submit = [this](ID3D12GraphicsCommandList* list)
    {
        _fgQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &list);
        _fgQueue->Signal(_fgFence, ++_fgFenceValue);
        return _fgFenceValue;
    };

    for (UINT i = 0; i < (UINT) outputs.size(); i++)
    {
        if (times != nullptr)
            _parameters.Set("FrameInterpolation.InterpolationTime", frames > 0 ? times[i] : 0.5f);

        const bool evaluated = EvaluateFrame(_fgCommandList, calls, i + 1, outputs[i]);

        // The core recorded the capture of the set into it, it runs right before evaluate 1
        if (i == 0)
        {
            if (auto plan = host.Plan(); plan != nullptr && plan->captureList != nullptr)
                captureValue = submit(plan->captureList);
        }

        // Each frame in a submission of its own as on the game's queue, the presenter can show one while the next is
        // generated. A failed evaluate's list runs too, as it does there.
        open = false;

        if (_fgCommandList->Close() != S_OK)
        {
            LOG_ERROR("Closing the FG queue's command list failed");
            break;
        }

        values.push_back(submit(_fgCommandList));

        if (!evaluated)
            break;

        if (i < frames)
            generated++;

        if (i + 1 < (UINT) outputs.size())
        {
            if (_fgCommandList->Reset(_fgAllocator[fIndex], nullptr) != S_OK)
            {
                LOG_ERROR("Resetting the FG queue's command list failed");
                break;
            }

            open = true;
        }
    }

    // Nothing was recorded into it
    if (open)
        _fgCommandList->Close();

    _fgAllocatorValues[fIndex] = _fgFenceValue;

    const auto plan = host.Plan();
    const bool captured = plan != nullptr && plan->inputsCaptured;
    const UINT64 last = _fgFenceValue;
    UINT64 release = last;

    if (captured && plan->releaseAfter.has_value())
    {
        const UINT after = plan->releaseAfter.value();

        if (after == 0 && captureValue != 0)
            release = captureValue;
        else if (after >= 1 && after <= (UINT) values.size())
            release = values[after - 1];
    }

    // The barriers back on the rest of the game's list and the game's next frame come after the release: from there
    // on the FG queue reads no caller input
    if (last != 0)
        _gameCommandQueue->Wait(_fgFence, release);

    // The generated frames are done on the FG queue, which the presenter waits for
    if (last != before)
        _proxy->SetGeneratedFence(_fgFence, last);

    if (release < last)
        FGOverlapPacer::ReleasedEarly(_gameCommandQueue);

    // Nothing was evaluated, the set says nothing about the capture
    if (values.empty())
        return true;

    if (captured)
    {
        _overlapRetrySets = 0;

        LogOverlapState(release < last ? "on, the evaluates run on the FG queue beside the game's next frame"
                                       : "on the FG queue, but the game's next frame waits for the whole set");
    }
    else
    {
        _overlapRetrySets = OverlapRetrySets;

        const char* reason = plan == nullptr ? "its first evaluate failed before the core planned it"
                             : plan->tier == FGOverlapTier::None
                                 ? "the core gave it no capture, see the FG overlap line"
                                 : "its inputs weren't captured, see the FG overlap line";

        LogOverlapState(std::format("a set on the FG queue fell back to the game waiting for all of it, {}; the next "
                                    "{} sets run today's way",
                                    reason, OverlapRetrySets));
    }

    return true;
}

bool FlipMeterFG_Dx12::Present()
{
    UINT64 willDispatchFrame = 0;
    auto dispatchIndex = GetDispatchIndex(willDispatchFrame);
    auto fIndex = dispatchIndex < 0 ? GetIndex() : dispatchIndex;

    LOG_DEBUG("fIndex: {}, dispatchIndex: {}", fIndex, dispatchIndex);

    // What gets drawn on the game's buffer here is also in the generated frames
    if (Config::Instance()->FGDrawUIOverFG.value_or_default())
    {
        auto ui = GetResource(FG_ResourceType::UIColor, fIndex);

        if (ui && ui->validity != FG_ResourceValidity::ValidNow)
        {
            if (_renderUI.get() == nullptr ||
                Config::Instance()->FGUIPremultipliedAlpha.value_or_default() != _renderUI->IsPreMultipliedAlpha())
            {
                _renderUI = std::make_unique<RUI_Dx12>("RenderUI", _device,
                                                       Config::Instance()->FGUIPremultipliedAlpha.value_or_default());
            }
            else if (_renderUI->IsInit())
            {
                _renderUI->Dispatch((IDXGISwapChain3*) _swapChain, GetSCCommandList(fIndex), ui->GetResource(),
                                    ui->state);
            }
        }
    }

    if (State::Instance().fgHudlessCompare && IsGenerating())
    {
        auto hudless = GetResource(FG_ResourceType::HudlessColor, fIndex);

        if (hudless && hudless->validity != FG_ResourceValidity::ValidNow)
        {
            if (_hudlessCompare.get() == nullptr)
            {
                _hudlessCompare = std::make_unique<HC_Dx12>("HudlessCompare", _device);
            }
            else if (_hudlessCompare->IsInit())
            {
                _hudlessCompare->Dispatch((IDXGISwapChain3*) _swapChain, GetSCCommandList(fIndex),
                                          hudless->GetResource(), hudless->state);
            }
        }
    }

    if (_uiCommandListResetted[fIndex])
    {
        if (_uiCommandList[fIndex]->Close() == S_OK)
            _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[fIndex]);

        _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[fIndex]);
        _uiCommandListResetted[fIndex] = false;
    }

    // The game keeps presenting without new frame data, like in menus
    if ((_fgFramePresentId - _lastFGFramePresentId) > 3 && IsActive() && !_waitingNewFrameData)
    {
        LOG_DEBUG("Pausing FG");
        SubmitSCCommandList(fIndex);
        Deactivate();
        _waitingNewFrameData = true;
        return false;
    }

    _fgFramePresentId++;

    // Recorded on the list of the draws above, so it's submitted once and in order
    const bool generated = dispatchIndex >= 0 && Dispatch(fIndex);

    SubmitSCCommandList(fIndex);

    return generated;
}

bool FlipMeterFG_Dx12::SetResource(Dx12Resource* inputResource)
{
    if (inputResource == nullptr || inputResource->resource == nullptr || _proxy == nullptr ||
        (inputResource->type != FG_ResourceType::UIColor && !IsGenerating()))
    {
        return false;
    }

    // Late Streamline resources come with their frame's index
    auto fIndex = inputResource->frameIndex < 0 ? GetIndex() : inputResource->frameIndex;
    auto& type = inputResource->type;

    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);

    if (_frameResources[fIndex].contains(type) &&
        _frameResources[fIndex][type].validity == FG_ResourceValidity::ValidNow)
    {
        return false;
    }

    if (type == FG_ResourceType::HudlessColor)
    {
        if (Config::Instance()->FGDisableHudless.value_or_default())
            return false;

        if (!_noHudless[fIndex] && Config::Instance()->FGOnlyAcceptFirstHudless.value_or_default() &&
            inputResource->validity != FG_ResourceValidity::UntilPresentFromDispatch)
        {
            return false;
        }
    }

    if (type == FG_ResourceType::UIColor && Config::Instance()->FGDisableUI.value_or_default())
        return false;

    if (inputResource->cmdList == nullptr && inputResource->validity == FG_ResourceValidity::ValidNow)
    {
        LOG_ERROR("{}, validity == ValidNow but cmdList is nullptr!", magic_enum::enum_name(type));
        return false;
    }

    _frameResources[fIndex][type] = {};
    auto fResource = &_frameResources[fIndex][type];
    fResource->type = type;
    fResource->state = inputResource->state;
    fResource->validity = inputResource->validity;
    fResource->resource = inputResource->resource;
    fResource->top = inputResource->top;
    fResource->left = inputResource->left;
    fResource->width = inputResource->width;
    fResource->height = inputResource->height;
    fResource->cmdList = inputResource->cmdList;
    fResource->flip = inputResource->flip;

    const bool willFlip = WillFlip(fResource);

    if (willFlip && _device != nullptr)
        FlipResource(fResource, fIndex);

    if (type == FG_ResourceType::UIColor)
        _noUi[fIndex] = false;
    else if (type == FG_ResourceType::Distortion)
        _noDistortionField[fIndex] = false;
    else if (type == FG_ResourceType::HudlessColor)
        _noHudless[fIndex] = false;

    // Everything is used at present, what's only valid now gets copied
    if (fResource->validity == FG_ResourceValidity::ValidButMakeCopy)
        fResource->validity = FG_ResourceValidity::ValidNow;

    if (fResource->validity == FG_ResourceValidity::ValidNow && !(willFlip && fResource->copy != nullptr))
    {
        ID3D12Resource* copyOutput = nullptr;

        if (_resourceCopy[fIndex].contains(type))
            copyOutput = _resourceCopy[fIndex].at(type);

        if (!CopyResource(inputResource->cmdList, inputResource->resource, &copyOutput, inputResource->state))
        {
            LOG_ERROR("{}, CopyResource error!", magic_enum::enum_name(type));
            _frameResources[fIndex].erase(type);
            return false;
        }

        copyOutput->SetName(std::format(L"_resourceCopy[{}][{}]", fIndex, (UINT) type).c_str());

        _resourceCopy[fIndex][type] = copyOutput;
        fResource->copy = copyOutput;
        fResource->state = D3D12_RESOURCE_STATE_COPY_DEST;
    }

    fResource->validity = FG_ResourceValidity::UntilPresent;

    SetResourceReady(type, fIndex);

    LOG_TRACE("_frameResources[{}][{}]: {:X}", fIndex, magic_enum::enum_name(type), (size_t) fResource->GetResource());

    return true;
}

void FlipMeterFG_Dx12::SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) { _gameCommandQueue = queue; }
