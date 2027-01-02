#include "pch.h"
#include "IFGFeature_Dx12.h"
#include <State.h>
#include <Config.h>

#include <hudfix/Hudfix_Dx12.h>
#include <misc/DeferredRelease.h>

#include <magic_enum.hpp>

ID3D12CommandQueue* IFGFeature_Dx12::GetCommandQueue() { return _gameCommandQueue; }

bool IFGFeature_Dx12::HasResource(FG_ResourceType type, int index)
{
    if (index < 0)
        index = GetIndex();

    return _frameResources[index].contains(type);
}

bool IFGFeature_Dx12::WaitForUIAllocator(UINT index)
{
    return WaitForFenceValue(_uiFence, _uiFenceEvent, _uiAllocatorFenceValues[index]);
}

bool IFGFeature_Dx12::WaitForFenceValue(ID3D12Fence* fence, HANDLE event, UINT64 value)
{
    if (fence == nullptr || event == nullptr || value == 0)
        return true;

    const auto completedValue = fence->GetCompletedValue();
    if (completedValue >= value)
        return true;

    auto result = fence->SetEventOnCompletion(value, event);
    if (FAILED(result))
    {
        LOG_ERROR("Fence SetEventOnCompletion failed. fence {}, completed {}, result {:X}", value, completedValue,
                  (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(event, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("Fence wait failed. fence {}, completed {}, waitResult {:X}", value, fence->GetCompletedValue(),
                  waitResult);
        return false;
    }

    return true;
}

UINT64 IFGFeature_Dx12::SignalSCFence()
{
    std::scoped_lock lock(_scFenceMutex);

    if (_scFence == nullptr || _gameCommandQueue == nullptr)
        return 0;

    // Values must reach the queue in order
    const auto value = ++_scFenceValue;
    auto result = _gameCommandQueue->Signal(_scFence, value);

    if (FAILED(result))
    {
        LOG_ERROR("SC fence signal failed. fence {}, result {:X}", value, (UINT) result);
        return 0;
    }

    return value;
}

void IFGFeature_Dx12::SubmitSCCommandList(UINT index)
{
    if (index >= BUFFER_COUNT || !_scCommandListResetted[index])
        return;

    LOG_DEBUG("Executing _scCommandList[{}]: {:X}", index, (size_t) _scCommandList[index]);
    auto closeResult = _scCommandList[index]->Close();

    if (closeResult == S_OK)
    {
        _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_scCommandList[index]);
        _scAllocatorFenceValues[index] = SignalSCFence();
    }
    else
    {
        LOG_ERROR("_scCommandList[{}]->Close() error: {:X}", index, (UINT) closeResult);
    }

    _scCommandListResetted[index] = false;
}

bool IFGFeature_Dx12::SubmitUICommandList(UINT index)
{
    if (index >= BUFFER_COUNT || !_uiCommandListResetted[index])
        return true;

    if (_gameCommandQueue == nullptr || _uiFence == nullptr)
    {
        LOG_ERROR("Can't submit UI command list. slot {}, queue {:X}, fence {:X}", index, (size_t) _gameCommandQueue,
                  (size_t) _uiFence);
        return false;
    }

    LOG_DEBUG("Executing _uiCommandList[{}]: {:X}, fence {}", index, (size_t) _uiCommandList[index],
              _uiAllocatorFenceValues[index]);

    auto closeResult = _uiCommandList[index]->Close();
    if (FAILED(closeResult))
    {
        LOG_ERROR("_uiCommandList[{}]->Close() error: {:X}", index, (UINT) closeResult);
        return false;
    }

    _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[index]);
    _uiCommandListResetted[index] = false;

    auto signalResult = _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[index]);
    if (FAILED(signalResult))
    {
        LOG_ERROR("UI allocator fence signal failed. slot {}, fence {}, result {:X}", index,
                  _uiAllocatorFenceValues[index], (UINT) signalResult);
        return false;
    }

    return true;
}

ID3D12GraphicsCommandList* IFGFeature_Dx12::GetUICommandList(int index)
{
    if (index < 0 || index >= BUFFER_COUNT)
        index = GetIndex();

    LOG_DEBUG("index: {}", index);

    if (_uiCommandAllocator[0] == nullptr)
    {
        if (_device != nullptr)
            CreateObjects(_device);
        else if (State::Instance().currentD3D12Device != nullptr)
            CreateObjects(State::Instance().currentD3D12Device);
        else
            return nullptr;
    }

    for (size_t j = 0; j < 2; j++)
    {
        auto i = (index + j) % BUFFER_COUNT;

        if (i != index && _uiCommandListResetted[i])
        {
            if (!SubmitUICommandList((UINT) i))
                return nullptr;
        }
    }

    if (!_uiCommandListResetted[index])
    {
        if (!WaitForUIAllocator((UINT) index))
            return nullptr;

        auto result = _uiCommandAllocator[index]->Reset();

        if (result == S_OK)
        {
            result = _uiCommandList[index]->Reset(_uiCommandAllocator[index], nullptr);

            if (result == S_OK)
            {
                _uiCommandListResetted[index] = true;
                _uiAllocatorFenceValues[index] = ++_uiFenceValue;
            }
            else
            {
                LOG_ERROR("_uiCommandList[{}]->Reset() error: {:X}", index, (UINT) result);
                return nullptr;
            }
        }
        else
        {
            LOG_ERROR("_uiCommandAllocator[{}]->Reset() error: {:X}", index, (UINT) result);
            return nullptr;
        }
    }

    return _uiCommandList[index];
}

void IFGFeature_Dx12::ReleaseFences()
{
    std::scoped_lock lock(_scFenceMutex);

    // Recreated with the objects, so they are never signaled from another device's queue
    DeferredRelease::Release(_uiFence);
    DeferredRelease::Release(_scFence);

    for (auto event : { &_uiFenceEvent, &_scFenceEvent })
    {
        if (*event != nullptr)
        {
            DeferredRelease::Enqueue([handle = *event]() { CloseHandle(handle); });
            *event = nullptr;
        }
    }

    _uiFenceValue = 0;
    _scFenceValue = 0;
    memset(_uiAllocatorFenceValues, 0, sizeof(_uiAllocatorFenceValues));
    memset(_scAllocatorFenceValues, 0, sizeof(_scAllocatorFenceValues));
}

ID3D12GraphicsCommandList* IFGFeature_Dx12::GetSCCommandList(int index)
{
    if (index < 0)
        index = GetIndex();

    LOG_DEBUG("index: {}", index);

    if (_scCommandAllocator[0] == nullptr)
    {
        if (_device != nullptr)
            CreateObjects(_device);
        else if (State::Instance().currentD3D12Device != nullptr)
            CreateObjects(State::Instance().currentD3D12Device);
        else
            return nullptr;
    }

    for (size_t j = 0; j < 2; j++)
    {
        auto i = (index + j) % BUFFER_COUNT;

        if (i != index && _scCommandListResetted[i])
        {
            LOG_DEBUG("Executing _scCommandList[{}]: {:X}", i, (size_t) _scCommandList[i]);
            auto closeResult = _scCommandList[i]->Close();

            if (closeResult != S_OK)
                LOG_ERROR("_scCommandList[{}]->Close() error: {:X}", i, (UINT) closeResult);

            _scCommandListResetted[i] = false;
        }
    }

    if (!_scCommandListResetted[index])
    {
        // Keeps the old behavior when the wait fails, callers can't handle a null list
        WaitForFenceValue(_scFence, _scFenceEvent, _scAllocatorFenceValues[index]);

        auto result = _scCommandAllocator[index]->Reset();

        if (result == S_OK)
        {
            result = _scCommandList[index]->Reset(_scCommandAllocator[index], nullptr);

            if (result == S_OK)
                _scCommandListResetted[index] = true;
            else
                LOG_ERROR("_scCommandList[{}]->Reset() error: {:X}", index, (UINT) result);
        }
        else
        {
            LOG_ERROR("_scCommandAllocator[{}]->Reset() error: {:X}", index, (UINT) result);
        }
    }

    return _scCommandList[index];
}

LockedDx12Resource IFGFeature_Dx12::GetResource(FG_ResourceType type, int index)
{
    if (index < 0)
        index = GetIndex();

    std::shared_lock lock(_resourceMutex[index]);

    auto& resources = _frameResources[index];

    auto it = resources.find(type);
    if (it != resources.end())
        return { &it->second, std::move(lock) };

    return { nullptr, std::move(lock) };
}

std::optional<Dx12Resource> IFGFeature_Dx12::ReadyResource(FG_ResourceType type, int index)
{
    if (auto resource = GetResource(type, index); resource && IsResourceReady(type, index))
        return *resource;

    return std::nullopt;
}

InputRect IFGFeature_Dx12::UsedRect(const Dx12Resource& resource)
{
    // The game can have released its own by now if there is a copy
    const auto desc = resource.GetResource()->GetDesc();
    return InputRect::Within(resource.left, resource.top, resource.width, resource.height, desc.Width, desc.Height);
}

DistortionInput IFGFeature_Dx12::GetDistortionInput(const Dx12Resource& field)
{
    if (field.distortion.has_value())
        return { UsedRect(field), field.distortion->scale, field.distortion->bias, false };

    // Its size is the interpolated area's, FFX samples the whole texture
    const auto desc = field.GetResource()->GetDesc();
    return { { 0, 0, (uint32_t) desc.Width, desc.Height }, 1.0f, 0.0f, true };
}

ID3D12Resource* IFGFeature_Dx12::ConvertInput(std::unique_ptr<RegionConvert_Dx12>& convert, const char* name,
                                              ID3D12GraphicsCommandList* cmdList, const Dx12Resource& input,
                                              const Dx12Resource* distortion, const RegionConvertParams& params,
                                              FfxApiDimensions2D size, DXGI_FORMAT format)
{
    constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    std::lock_guard<std::mutex> lock(_inputConvertMutex);

    if (convert == nullptr)
        convert = std::make_unique<RegionConvert_Dx12>(name, _device);

    if (!convert->IsInit())
        return nullptr;

    auto barrier = [&](const Dx12Resource& resource, bool toRead)
    {
        if ((resource.state & readState) != 0)
            return;

        ResourceBarrier(cmdList, resource.GetResource(), toRead ? resource.state : readState,
                        toRead ? readState : resource.state);
    };

    barrier(input, true);

    if (distortion != nullptr)
        barrier(*distortion, true);

    auto result =
        convert->Dispatch(cmdList, input.GetResource(), distortion != nullptr ? distortion->GetResource() : nullptr,
                          params, size.width, size.height, format);

    barrier(input, false);

    if (distortion != nullptr)
        barrier(*distortion, false);

    return result;
}

bool IFGFeature_Dx12::ConvertDepthVelocity(InputConverts& converts, ID3D12GraphicsCommandList* cmdList,
                                           Dx12Resource& depth, Dx12Resource& velocity, const Dx12Resource* distortion,
                                           const std::optional<FfxApiDimensions2D>& displaySize, bool depthLikeVelocity,
                                           float (&velocityScale)[2])
{
    std::optional<DistortionInput> field;

    if (distortion != nullptr)
    {
        field = GetDistortionInput(*distortion);

        LOG_TRACE("Distortion field: {:X}, used: {}x{} at {},{}, scale: {}, bias: {}, UVs: {}",
                  (size_t) distortion->GetResource(), field->rect.width, field->rect.height, field->rect.x,
                  field->rect.y, field->scale, field->bias, field->uvs);
    }

    auto inputs = FfxInputs::GetPrepareInputs(UsedRect(depth), UsedRect(velocity), velocityScale, displaySize, field);
    auto depthSize = inputs.renderSize;

    if (depthLikeVelocity &&
        (depthSize.width != inputs.velocitySize.width || depthSize.height != inputs.velocitySize.height))
    {
        if (!inputs.depth.has_value())
            inputs.depth = FfxInputs::GetRegion(UsedRect(depth), {});

        depthSize = inputs.velocitySize;
        inputs.depth->targetSize[0] = (int32_t) depthSize.width;
        inputs.depth->targetSize[1] = (int32_t) depthSize.height;
    }

    auto convert = [&](std::unique_ptr<RegionConvert_Dx12>& shader, const char* name, const Dx12Resource& input,
                       const std::optional<RegionConvertParams>& params, FfxApiDimensions2D size, DXGI_FORMAT format)
    {
        auto result = input;

        if (!params.has_value())
            return result;

        result.copy = ConvertInput(shader, name, cmdList, input, distortion, params.value(), size, format);
        result.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        result.validity = FG_ResourceValidity::UntilPresent;
        result.left = 0;
        result.top = 0;
        result.width = size.width;
        result.height = size.height;

        // Not to be used without a conversion that was needed
        if (result.copy == nullptr)
        {
            LOG_ERROR("Couldn't convert {}", name);
            result.resource = nullptr;
        }

        return result;
    };

    const auto newDepth =
        convert(converts.depth, "Convert_Depth", depth, inputs.depth, depthSize, DXGI_FORMAT_R32_FLOAT);
    const auto newVelocity = convert(converts.velocity, "Convert_Velocity", velocity, inputs.velocity,
                                     inputs.velocitySize, DXGI_FORMAT_R16G16_FLOAT);

    if (newDepth.resource == nullptr || newVelocity.resource == nullptr)
        return false;

    depth = newDepth;
    velocity = newVelocity;
    velocityScale[0] = inputs.velocityScale[0];
    velocityScale[1] = inputs.velocityScale[1];

    return true;
}

void IFGFeature_Dx12::NewFrame()
{
    if (_waitingNewFrameData)
    {
        LOG_DEBUG("Re-activating FG");
        UpdateTarget();
        Activate();
        _waitingNewFrameData = false;
    }

    auto fIndex = GetIndex();

    // Submit fence value before the slot can be reused
    if (_uiCommandListResetted[fIndex] && !SubmitUICommandList((UINT) fIndex))
        LOG_ERROR("Failed to submit pending UI command list for recycled slot {}", fIndex);

    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);

    LOG_DEBUG("_frameCount: {}, fIndex: {}", _frameCount, fIndex);

    _frameResources[fIndex].clear();
    _lastFGFramePresentId = _fgFramePresentId;
}

void IFGFeature_Dx12::ReleaseResourceCopies()
{
    bool converted[BUFFER_COUNT] {};

    {
        // Destructors defer the release of their buffers
        std::lock_guard<std::mutex> lock(_inputConvertMutex);

        for (size_t i = 0; i < BUFFER_COUNT; i++)
        {
            auto& converts = _inputConverts[i];
            converted[i] = converts.depth || converts.velocity || converts.hudless || converts.distortion;
            converts = {};
        }
    }

    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        std::unique_lock<std::shared_mutex> lock(_resourceMutex[i]);

        bool released = converted[i];

        // Entries are kept, callbacks without the lock index the map
        for (auto& [type, copy] : _resourceCopy[i])
        {
            if (copy == nullptr)
                continue;

            DeferredRelease::Release(copy);
            released = true;
        }

        // Frame resources can point at the released copies
        if (released)
            _frameResources[i].clear();
    }

    _mvFlip.reset();
    _depthFlip.reset();
    _hudlessFlip.reset();

    Hudfix_Dx12::ReleaseBuffers();
}

void IFGFeature_Dx12::ForgetDevice()
{
    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        std::unique_lock<std::shared_mutex> lock(_resourceMutex[i]);
        _frameResources[i].clear();
    }

    _device = nullptr;
}

bool IFGFeature_Dx12::WillFlip(const Dx12Resource* resource) const
{
    if (State::Instance().activeFgInput != FGInput::Upscaler)
        return false;

    if (resource->type == FG_ResourceType::HudlessColor)
        return resource->flip || Config::Instance()->FGHudlessFlip.value_or_default();

    return Config::Instance()->FGResourceFlip.value_or_default() &&
           (resource->type == FG_ResourceType::Velocity || resource->type == FG_ResourceType::Depth);
}

// UAV format keeping the hudless values, the shader encodes sRGB inputs
static DXGI_FORMAT HudlessFlipFormat(ID3D12Device* device, DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
        break;

    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        break;

    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        format = DXGI_FORMAT_R10G10B10A2_UNORM;
        break;

    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        break;

    default:
        break;
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT support { format };
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
        (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0)
    {
        return format;
    }

    // Typed UAV stores always work with it
    return DXGI_FORMAT_R8G8B8A8_UNORM;
}

void IFGFeature_Dx12::FlipResource(Dx12Resource* resource, int fIndex)
{
    auto type = resource->type;
    const bool color = type == FG_ResourceType::HudlessColor;

    if (type != FG_ResourceType::Depth && type != FG_ResourceType::Velocity && !color)
        return;

    ID3D12Resource* flipOutput = nullptr;
    std::unique_ptr<RF_Dx12>* flip = nullptr;

    flipOutput = _resourceCopy[fIndex][type];

    const auto format = color ? HudlessFlipFormat(_device, resource->resource->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;

    if (!CreateBufferResource(_device, resource->resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &flipOutput, true,
                              resource->type == FG_ResourceType::Depth, format))
    {
        LOG_ERROR("{}, CreateBufferResource for flip is failed!", magic_enum::enum_name(type));
        return;
    }

    _resourceCopy[fIndex][type] = flipOutput;

    if (type == FG_ResourceType::Depth)
    {
        if (_depthFlip.get() == nullptr)
        {
            _depthFlip = std::make_unique<RF_Dx12>("DepthFlip", _device);
            return;
        }

        flip = &_depthFlip;
    }
    else if (color)
    {
        if (_hudlessFlip.get() == nullptr)
        {
            _hudlessFlip = std::make_unique<RF_Dx12>("HudlessFlip", _device);
            return;
        }

        flip = &_hudlessFlip;
    }
    else
    {
        if (_mvFlip.get() == nullptr)
        {
            _mvFlip = std::make_unique<RF_Dx12>("VelocityFlip", _device);
            return;
        }

        flip = &_mvFlip;
    }

    if (flip->get()->IsInit())
    {
        // Hudless captures come from the game's list mid recording, the shader's state can't be set there
        auto cmdList = (resource->cmdList != nullptr && !color) ? resource->cmdList : GetUICommandList(fIndex);
        if (cmdList == nullptr)
        {
            LOG_ERROR("Can't flip {}: GetUICommandList({}) failed", magic_enum::enum_name(type), fIndex);
            return;
        }

        // Hudless can come in any state
        const auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const bool transition = color && (resource->state & readState) == 0;

        if (transition)
            ResourceBarrier((ID3D12GraphicsCommandList*) cmdList, resource->resource, resource->state, readState);

        auto result = flip->get()->Dispatch((ID3D12GraphicsCommandList*) cmdList, resource->resource, flipOutput,
                                            resource->width, resource->height, true, color);

        if (transition)
            ResourceBarrier((ID3D12GraphicsCommandList*) cmdList, resource->resource, readState, resource->state);

        if (result)
        {
            LOG_TRACE("Setting {} from flip, index: {}", magic_enum::enum_name(type), fIndex);
            resource->validity = FG_ResourceValidity::UntilPresent;
            resource->copy = flipOutput;
            resource->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

            // Later work on it has to follow the flip on the UI list
            if (color)
                resource->cmdList = nullptr;
        }
    }
}

bool IFGFeature_Dx12::CreateBufferResourceWithSize(ID3D12Device* device, ID3D12Resource* source,
                                                   D3D12_RESOURCE_STATES state, ID3D12Resource** target, UINT width,
                                                   UINT height, bool UAV, bool depth)
{
    if (device == nullptr || source == nullptr)
        return false;

    auto inDesc = source->GetDesc();

    if (UAV)
        inDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (depth)
        inDesc.Format = DXGI_FORMAT_R32_FLOAT;

    if (*target != nullptr)
    {
        auto bufDesc = (*target)->GetDesc();

        if (bufDesc.Width != width || bufDesc.Height != height || bufDesc.Format != inDesc.Format ||
            bufDesc.Flags != inDesc.Flags)
        {
            // Previous frames can still be using it
            DeferredRelease::Release(*target);
        }
        else
        {
            return true;
        }
    }

    D3D12_HEAP_PROPERTIES heapProperties;
    D3D12_HEAP_FLAGS heapFlags;
    HRESULT hr = source->GetHeapProperties(&heapProperties, &heapFlags);

    if (hr != S_OK)
    {
        LOG_ERROR("GetHeapProperties result: {:X}", (UINT64) hr);
        return false;
    }

    inDesc.Width = width;
    inDesc.Height = height;

    hr = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &inDesc, state, nullptr,
                                         IID_PPV_ARGS(target));

    if (hr != S_OK)
    {
        LOG_ERROR("CreateCommittedResource result: {:X}", (UINT64) hr);
        return false;
    }

    LOG_DEBUG("Created new one: {}x{}", inDesc.Width, inDesc.Height);

    return true;
}

bool IFGFeature_Dx12::CreateBufferResource(ID3D12Device* device, ID3D12Resource* source,
                                           D3D12_RESOURCE_STATES initialState, ID3D12Resource** target, bool UAV,
                                           bool depth, DXGI_FORMAT format)
{
    if (device == nullptr || source == nullptr)
        return false;

    auto inDesc = source->GetDesc();

    if (UAV)
        inDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (depth)
        inDesc.Format = DXGI_FORMAT_R32_FLOAT;
    else if (format != DXGI_FORMAT_UNKNOWN)
        inDesc.Format = format;

    if (*target != nullptr)
    {
        auto bufDesc = (*target)->GetDesc();

        if (bufDesc.Width != inDesc.Width || bufDesc.Height != inDesc.Height || bufDesc.Format != inDesc.Format ||
            bufDesc.Flags != inDesc.Flags)
        {
            // Previous frames can still be using it
            DeferredRelease::Release(*target);
        }
        else
        {
            return true;
        }
    }

    D3D12_HEAP_PROPERTIES heapProperties;
    D3D12_HEAP_FLAGS heapFlags;
    auto hr = source->GetHeapProperties(&heapProperties, &heapFlags);

    hr = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &inDesc, initialState, nullptr,
                                         IID_PPV_ARGS(target));

    if (hr != S_OK)
    {
        LOG_ERROR("CreateCommittedResource result: {:X}", (UINT64) hr);
        return false;
    }

    LOG_DEBUG("Created new one: {}x{}", inDesc.Width, inDesc.Height);

    return true;
}

void IFGFeature_Dx12::ResourceBarrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* resource,
                                      D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
    if (beforeState == afterState)
        return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = beforeState;
    barrier.Transition.StateAfter = afterState;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &barrier);
}

bool IFGFeature_Dx12::CopyResource(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* source, ID3D12Resource** target,
                                   D3D12_RESOURCE_STATES sourceState)
{
    auto result = true;

    ResourceBarrier(cmdList, source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);

    if (CreateBufferResource(_device, source, D3D12_RESOURCE_STATE_COPY_DEST, target))
        cmdList->CopyResource(*target, source);
    else
        result = false;

    ResourceBarrier(cmdList, source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);

    return result;
}

// DXGI rejects (E_INVALIDARG) a resize that adds or removes these, they stay as the swapchain was created. Only for
// Flip Meter, the other outputs recover from a failed reuse by discarding the kept swapchain and creating a new one
// with the game's flags.
static UINT FlagsForSwapchainReuse(IDXGISwapChain* swapchain, UINT flags)
{
    if (State::Instance().activeFgOutput != FGOutput::FlipMeter)
        return flags;
    constexpr UINT immutable = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    DXGI_SWAP_CHAIN_DESC kept {};
    if (swapchain == nullptr || FAILED(swapchain->GetDesc(&kept)))
        return flags;
    if ((flags & immutable) == (kept.Flags & immutable))
        return flags;
    LOG_WARN("Reusing swapchain with flags {:X}, it was created with {:X}, keeping its creation flags", flags,
             kept.Flags);
    return (flags & ~immutable) | (kept.Flags & immutable);
}

bool IFGFeature_Dx12::CreateSwapchain(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                      IDXGISwapChain** swapChain, bool readyToRelease)
{
    if (State::Instance().currentFGSwapchain != nullptr && _hwnd == desc->OutputWindow)
    {
        if (Config::Instance()->FGPreserveSwapChain.value_or_default())
        {
            LOG_WARN("FG swapchain already created for the same output window!");
            auto result =
                State::Instance().currentFGSwapchain->ResizeBuffers(
                    desc->BufferCount, desc->BufferDesc.Width, desc->BufferDesc.Height, desc->BufferDesc.Format,
                    FlagsForSwapchainReuse(State::Instance().currentFGSwapchain, desc->Flags)) == S_OK;

            if (!result)
                return false;

            *swapChain = State::Instance().currentFGSwapchain;
            (*swapChain)->AddRef();
            SwapchainReused();

            return true;
        }
        // Game is creating new swapchain without releasing old one,
        // we need to release it to avoid errors
        else if (readyToRelease)
        {
            LOG_INFO("Releasing old swapchain");
            ReleaseSwapchain(_hwnd);
        }
        else
        {
            LOG_WARN("FG swapchain already exists for the same output window and is not ready to release!");
            return false;
        }
    }

    return CreateSwapchainInternal(factory, cmdQueue, desc, swapChain);
}

bool IFGFeature_Dx12::CreateSwapchain1(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                       DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                       IDXGISwapChain1** swapChain, bool readyToRelease)
{
    if (State::Instance().currentFGSwapchain != nullptr && _hwnd == hwnd)
    {
        if (Config::Instance()->FGPreserveSwapChain.value_or_default())
        {
            LOG_WARN("FG swapchain already created for the same output window!");
            auto result = State::Instance().currentFGSwapchain->ResizeBuffers(
                              desc->BufferCount, desc->Width, desc->Height, desc->Format,
                              FlagsForSwapchainReuse(State::Instance().currentFGSwapchain, desc->Flags)) == S_OK;

            if (!result)
                return false;

            *swapChain = (IDXGISwapChain1*) State::Instance().currentFGSwapchain;
            (*swapChain)->AddRef();
            SwapchainReused();

            return true;
        }
        // Game is creating new swapchain without releasing old one,
        // we need to release it to avoid errors
        else if (readyToRelease)
        {
            LOG_INFO("Releasing old swapchain");
            ReleaseSwapchain(_hwnd);
        }
        else
        {
            LOG_WARN("FG swapchain already exists for the same output window and is not ready to release!");
            return false;
        }
    }

    return CreateSwapchain1Internal(factory, cmdQueue, hwnd, desc, pFullscreenDesc, swapChain);
}
