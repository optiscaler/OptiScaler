#include "pch.h"
#include "FlipMeterSwapChain.h"
#include "ConstantRatePlan.h"

#include <Util.h>
#include <OwnedMutex.h>
#include <low_latency/input/input_common.h>
#include <hooks/Amdxc64_Hooks.h>
#include <misc/IdentifyGpu.h>
#include <misc/DeferredRelease.h>
#include <framegen/overlap/FGOverlapPacer.h>

#include <SetupAPI.h>
#include <devguid.h>

#include <cmath>
#include <fstream>

#pragma comment(lib, "setupapi.lib")

using Microsoft::WRL::ComPtr;

// The window's position is only looked at again every so many presents, it can change without a resize
constexpr UINT64 MeteringCheckInterval = 30;

static INT64 QpcNow()
{
    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

struct DriverKey
{
    std::wstring key;  // Under the display class, like {4d36e968-e325-11ce-bfc1-08002be10318}\0000
    std::wstring name; // The device's description
};

// The adapter's display class key, found by matching its PCI location with the display devices'
static std::expected<DriverKey, std::string> FindDriverKey(LUID luid)
{
    D3DKMT_ADAPTERADDRESS address {};
    const auto status = IdentifyGpu::queryAdapterInfo(luid, KMTQAITYPE_ADAPTERADDRESS, &address, sizeof(address));

    if (status != 0)
        return std::unexpected(std::format("Couldn't get the GPU's PCI location: {:X}", (UINT) status));

    auto devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE)
        return std::unexpected("Couldn't list the display devices");

    std::expected<DriverKey, std::string> result =
        std::unexpected(std::format("No display device at PCI bus {}, device {}, function {}", address.BusNumber,
                                    address.DeviceNumber, address.FunctionNumber));

    SP_DEVINFO_DATA device { sizeof(SP_DEVINFO_DATA) };

    for (DWORD i = 0; SetupDiEnumDeviceInfo(devices, i, &device); i++)
    {
        DWORD bus = 0;
        DWORD pciAddress = 0;

        if (!SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_BUSNUMBER, nullptr, (BYTE*) &bus, sizeof(bus),
                                               nullptr) ||
            !SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_ADDRESS, nullptr, (BYTE*) &pciAddress,
                                               sizeof(pciAddress), nullptr))
        {
            continue;
        }

        // A PCI device's address has its device number in the high word and its function in the low one
        if (bus != address.BusNumber || (pciAddress >> 16) != address.DeviceNumber ||
            (pciAddress & 0xFFFF) != address.FunctionNumber)
        {
            continue;
        }

        wchar_t key[256] {};
        wchar_t name[256] {};

        if (!SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_DRIVER, nullptr, (BYTE*) key, sizeof(key) - 2,
                                               nullptr))
        {
            result = std::unexpected("The GPU has no driver key");
            break;
        }

        SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_DEVICEDESC, nullptr, (BYTE*) name, sizeof(name) - 2,
                                          nullptr);

        result = DriverKey { key, name };
        break;
    }

    SetupDiDestroyDeviceInfoList(devices);

    return result;
}

std::expected<std::filesystem::path, std::string>
FlipMeterSwapChain::WriteMaxGenFramesRegFile(UINT generatedFrames) const
{
    auto driverKey = FindDriverKey(_device->GetAdapterLuid());

    if (!driverKey)
        return std::unexpected(driverKey.error());

    const auto path = Util::ExePath().parent_path() / L"OptiScaler_FlipMeterMaxGenFrames.reg";
    std::ofstream file(path, std::ios::trunc);

    if (!file)
        return std::unexpected(std::format("Couldn't write {}", wstring_to_string(path.wstring())));

    file << "Windows Registry Editor Version 5.00\n\n"
         << "; Made by OptiScaler for " << wstring_to_string(driverKey->name) << ".\n"
         << "; Lets AMD's driver flip metering pace up to " << generatedFrames << " generated frames per game frame ("
         << generatedFrames + 1 << "X)\n"
         << "; for OptiScaler's Flip Meter output, the driver's default is 1 (2X). Restart Windows after adding it.\n"
         << "; To undo, change the value line to: \"Gmx_DriverFramePacingMaxGenFrames\"=-\n\n"
         << "[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Class\\" << wstring_to_string(driverKey->key)
         << "]\n"
         << std::format("\"Gmx_DriverFramePacingMaxGenFrames\"=dword:{:08x}\n", generatedFrames);

    if (!file)
        return std::unexpected(std::format("Couldn't write {}", wstring_to_string(path.wstring())));

    LOG_INFO("Wrote {} for {}, key {}", wstring_to_string(path.wstring()), wstring_to_string(driverKey->name),
             wstring_to_string(driverKey->key));

    return path;
}

ComPtr<ID3D12CommandQueue> FlipMeterSwapChain::CreatePresentQueue(ID3D12CommandQueue* gameQueue)
{
    ComPtr<ID3D12Device> device;
    if (gameQueue == nullptr || FAILED(gameQueue->GetDevice(IID_PPV_ARGS(&device))))
        return nullptr;

    D3D12_COMMAND_QUEUE_DESC desc {};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    desc.NodeMask = gameQueue->GetDesc().NodeMask;

    ComPtr<ID3D12CommandQueue> queue;
    auto result = device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue));

    if (FAILED(result))
    {
        LOG_ERROR("Present queue creation failed: {:X}", (UINT) result);
        return nullptr;
    }

    queue->SetName(L"FlipMeterSwapChain present queue");

    return queue;
}

FlipMeterSwapChain* FlipMeterSwapChain::Create(IDXGISwapChain* real, ID3D12CommandQueue* queue,
                                               ID3D12CommandQueue* presentQueue, HWND hwnd, UINT gameBufferCount)
{
    if (real == nullptr || queue == nullptr || presentQueue == nullptr)
        return nullptr;

    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
        return nullptr;

    IAmdExtFlipMeter* flipMeter = nullptr;
    bool ofVkd3dProton = false;
    auto result = Amdxc64Hooks::CreateFlipMeter(device.Get(), real, &flipMeter, &ofVkd3dProton);

    if (FAILED(result) || flipMeter == nullptr)
    {
        LOG_WARN("No flip meter for the swapchain: {:X}", (UINT) result);
        return nullptr;
    }

    AmdExtFlipMeterCaps caps {};
    caps.status = AmdExtFlipMeterStatus_NotAvailable;
    result = flipMeter->GetCaps(0, &caps, sizeof(caps));

    LOG_INFO("Flip meter caps: modes {:X}, max generated frames {}, flip history {}, status {}, result {:X}",
             caps.supportedModes, caps.maxGeneratedFrames, caps.flipHistorySize, caps.status, (UINT) result);

    const bool supported = SUCCEEDED(result) && (caps.supportedModes & AmdExtFlipMeterCaps_Adaptive) != 0 &&
                           (caps.supportedModes & AmdExtFlipMeterCaps_DoNotEnable) == 0 && caps.maxGeneratedFrames > 0;

    if (!supported)
    {
        flipMeter->Release();
        return nullptr;
    }

    auto swapChain = new FlipMeterSwapChain();
    swapChain->_real = real;
    swapChain->_queue = queue;
    swapChain->_presentQueue = presentQueue;
    swapChain->_device = device.Get();
    swapChain->_hwnd = hwnd;
    swapChain->_gameBufferCount = gameBufferCount;
    swapChain->_flipMeter = flipMeter;
    swapChain->_caps = caps;
    swapChain->_hasFlipHistory = caps.flipHistorySize != 0;
    swapChain->_ofVkd3dProton = ofVkd3dProton;

    queue->AddRef();
    presentQueue->AddRef();
    device->AddRef();

    // Same object, they need no references of their own
    if (SUCCEEDED(real->QueryInterface(IID_PPV_ARGS(&swapChain->_real1))))
        swapChain->_real1->Release();

    if (SUCCEEDED(real->QueryInterface(IID_PPV_ARGS(&swapChain->_real2))))
        swapChain->_real2->Release();

    if (SUCCEEDED(real->QueryInterface(IID_PPV_ARGS(&swapChain->_real3))))
        swapChain->_real3->Release();

    if (SUCCEEDED(real->QueryInterface(IID_PPV_ARGS(&swapChain->_real4))))
        swapChain->_real4->Release();

    LARGE_INTEGER frequency {};
    QueryPerformanceFrequency(&frequency);
    swapChain->_qpcFrequency = frequency.QuadPart;

    DXGI_SWAP_CHAIN_DESC realDesc {};
    if (SUCCEEDED(real->GetDesc(&realDesc)))
        swapChain->_realBufferCount = realDesc.BufferCount;

    if (swapChain->_real3 == nullptr || !swapChain->CreateObjects() || !swapChain->CreateBuffers())
    {
        LOG_ERROR("Couldn't create the flip meter swapchain's objects");

        // The caller keeps its swapchain
        swapChain->Shutdown();
        swapChain->Release();
        return nullptr;
    }

    swapChain->_presenter = std::thread(&FlipMeterSwapChain::PresenterLoop, swapChain);
    swapChain->_stamper = std::thread(&FlipMeterSwapChain::StamperLoop, swapChain);
    swapChain->_doneWatcher = std::thread(&FlipMeterSwapChain::DoneLoop, swapChain);

    LOG_INFO("Flip meter swapchain created, real: {:X}, game buffers: {}", (size_t) real, gameBufferCount);

    return swapChain;
}

static void WaitForFence(ID3D12Fence* fence, UINT64 value, HANDLE event)
{
    if (fence->GetCompletedValue() < value && SUCCEEDED(fence->SetEventOnCompletion(value, event)))
        WaitForSingleObject(event, 5000);
}

bool FlipMeterSwapChain::CopyContext::Create(ID3D12Device* device, const wchar_t* name)
{
    for (auto& commandAllocator : allocators)
    {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocator))))
            return false;

        commandAllocator->SetName(name);
    }

    if (FAILED(
            device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], nullptr, IID_PPV_ARGS(&list))))
    {
        return false;
    }

    list->SetName(name);
    list->Close();

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;

    event = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    return event != nullptr;
}

void FlipMeterSwapChain::CopyContext::Release()
{
    if (list != nullptr)
        list->Release();

    for (auto& commandAllocator : allocators)
    {
        if (commandAllocator != nullptr)
            commandAllocator->Release();
    }

    if (fence != nullptr)
        fence->Release();

    if (event != nullptr)
        CloseHandle(event);

    *this = {};
}

bool FlipMeterSwapChain::CopyContext::Begin()
{
    WaitForFence(fence, allocatorValues[allocator], event);
    return SUCCEEDED(allocators[allocator]->Reset());
}

UINT64 FlipMeterSwapChain::CopyContext::End(ID3D12CommandQueue* queue)
{
    allocatorValues[allocator] = ++value;
    queue->Signal(fence, value);
    allocator = (allocator + 1) % BUFFER_COUNT;

    return value;
}

bool FlipMeterSwapChain::CreateObjects()
{
    _timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    _gameTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    _readyEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    _stampEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    _releaseEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    _doneWake = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    _doneEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    if (_stampEvent == nullptr || _releaseEvent == nullptr || _doneWake == nullptr || _doneEvent == nullptr ||
        FAILED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_firstFence))))
    {
        return false;
    }

    return _readyEvent != nullptr && _gameCopies.Create(_device, L"FlipMeterSwapChain game copies") &&
           _presenterCopies.Create(_device, L"FlipMeterSwapChain presenter copies");
}

bool FlipMeterSwapChain::CreateBuffers()
{
    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(_real->GetDesc(&desc)))
        return false;

    D3D12_RESOURCE_DESC bufferDesc {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    bufferDesc.Width = desc.BufferDesc.Width;
    bufferDesc.Height = desc.BufferDesc.Height;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.Format = desc.BufferDesc.Format;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    _buffers.assign(_gameBufferCount, nullptr);
    _index = 0;

    for (UINT i = 0; i < _gameBufferCount; i++)
    {
        auto result =
            _device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_PRESENT,
                                             nullptr, IID_PPV_ARGS(&_buffers[i]));

        if (FAILED(result))
        {
            LOG_ERROR("Game buffer {} creation failed: {:X}", i, (UINT) result);
            ReleaseBuffers();
            return false;
        }

        _buffers[i]->SetName(std::format(L"FlipMeterSwapChain buffer {}", i).c_str());
    }

    return true;
}

// Callers wait for the GPU first
void FlipMeterSwapChain::ReleaseBuffers()
{
    for (auto& buffer : _buffers)
    {
        if (buffer != nullptr)
            buffer->Release();
    }

    for (UINT set = 0; set < MaxSets; set++)
    {
        for (auto& buffer : _generated[set])
        {
            if (buffer != nullptr)
                buffer->Release();
        }

        _generated[set].clear();

        if (_realCopies[set] != nullptr)
        {
            _realCopies[set]->Release();
            _realCopies[set] = nullptr;
        }
    }

    _buffers.clear();
    _pendingGenerated = 0;
    _pendingShowReal = true;
    _setCount = 2;
    _set = 0;
    _setChosen = false;
}

void FlipMeterSwapChain::WaitForGpu()
{
    FlushPresenter();

    if (_queue == nullptr || _gameCopies.fence == nullptr)
        return;

    const auto value = ++_gameCopies.value;

    if (SUCCEEDED(_queue->Signal(_gameCopies.fence, value)))
        WaitForFence(_gameCopies.fence, value, _gameCopies.event);

    // The idle presenter signaled all its copies
    if (_presenterCopies.fence != nullptr)
        WaitForFence(_presenterCopies.fence, _presenterCopies.value, _gameCopies.event);

    // Generated frames of the FG queue, also the ones no present showed, write the buffers that can go next
    ComPtr<ID3D12Fence> generatedFence;
    UINT64 generatedValue = 0;

    {
        std::scoped_lock lock(_generatedFenceMutex);
        generatedFence = _lastGeneratedFence;
        generatedValue = _lastGeneratedValue;
    }

    if (generatedFence != nullptr && _gameCopies.event != nullptr)
        WaitForFence(generatedFence.Get(), generatedValue, _gameCopies.event);
}

static ID3D12Resource* CreateLike(ID3D12Resource* model, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                  const std::wstring& name)
{
    ComPtr<ID3D12Device> device;
    if (FAILED(model->GetDevice(IID_PPV_ARGS(&device))))
        return nullptr;

    auto desc = model->GetDesc();
    desc.Flags = flags;

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    ID3D12Resource* resource = nullptr;
    auto result =
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource));

    if (FAILED(result))
    {
        LOG_ERROR("{} creation failed: {:X}", wstring_to_string(name), (UINT) result);
        return nullptr;
    }

    resource->SetName(name.c_str());

    return resource;
}

ID3D12Resource* FlipMeterSwapChain::GeneratedBuffer(UINT index, ID3D12CommandQueue* writer)
{
    if (_buffers.empty() || _buffers[0] == nullptr)
        return nullptr;

    const UINT set = CurrentSet();
    WaitForSet(set, writer);

    auto& generated = _generated[set];

    if (index >= generated.size())
        generated.resize(index + 1, nullptr);

    // Frame generation writes it from compute
    if (generated[index] == nullptr)
    {
        generated[index] =
            CreateLike(_buffers[0], D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       std::format(L"FlipMeterSwapChain generated {}.{}", set, index));
    }

    return generated[index];
}

ID3D12Resource* FlipMeterSwapChain::RealCopy(UINT set)
{
    if (_realCopies[set] == nullptr)
    {
        _realCopies[set] = CreateLike(_buffers[0], D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                      std::format(L"FlipMeterSwapChain real copy {}", set));
    }

    return _realCopies[set];
}

void FlipMeterSwapChain::SetGeneratedFence(ID3D12Fence* fence, UINT64 value)
{
    std::scoped_lock lock(_generatedFenceMutex);

    _pendingGeneratedFence = fence;
    _pendingGeneratedValue = value;

    if (fence != nullptr)
    {
        _lastGeneratedFence = fence;
        _lastGeneratedValue = value;
    }
}

void FlipMeterSwapChain::SetGeneratedPerFrame(UINT count)
{
    count = std::min(count, _caps.maxGeneratedFrames);

    if (count == _generatedPerFrame)
        return;

    _generatedPerFrame = count;
    _meteringDirty = true;
}

void FlipMeterSwapChain::SetTargetFps(float fps)
{
    const INT64 period = fps > 0.0f ? (INT64) ((double) _qpcFrequency / fps) : 0;

    // The metering config differs between both
    if ((period != 0) != (_targetPeriodQpc != 0))
        _meteringDirty = true;

    _targetPeriodQpc = period;
}

UINT FlipMeterSwapChain::PlanConstantFrames(float* positions)
{
    // A game frame's content is from when the game started it, when its previous present returned. The game can wait
    // for the presenter in its present, so the times of the presents themselves are off by however long that took.
    const INT64 content = _presentReturnQpc;
    const INT64 start = _lastPlanQpc != 0 && content != 0 ? _lastPlanQpc : content;
    _lastPlanQpc = content;

    INT64 offsets[MaxConstantFrames] {};
    _planCount =
        PlanConstantRate(_constantPhase, content - start, _targetPeriodQpc, positions, MaxConstantFrames, offsets);

    for (UINT i = 0; i < _planCount; i++)
        _planTicks[i] = start + offsets[i];

    _planned = true;

    return _planCount;
}

bool FlipMeterSwapChain::SupportsMode(AmdExtFlipMeterMode mode) const
{
    return mode != AmdExtFlipMeterMode_Off && (_caps.supportedModes & (1u << (mode - 1))) != 0;
}

bool FlipMeterSwapChain::CoversOutput() const
{
    BOOL fullscreen = FALSE;
    if (SUCCEEDED(_real->GetFullscreenState(&fullscreen, nullptr)) && fullscreen)
        return true;

    MONITORINFO monitorInfo { sizeof(MONITORINFO) };
    RECT client {};
    POINT origin {};

    if (_hwnd == nullptr || !GetClientRect(_hwnd, &client) || !ClientToScreen(_hwnd, &origin) ||
        !GetMonitorInfo(MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST), &monitorInfo))
    {
        return false;
    }

    const auto& monitor = monitorInfo.rcMonitor;

    return origin.x <= monitor.left && origin.y <= monitor.top && origin.x + client.right >= monitor.right &&
           origin.y + client.bottom >= monitor.bottom;
}

void FlipMeterSwapChain::ApplyConfig(bool enable)
{
    AmdExtFlipMeterConfig config {};
    config.mode = enable ? Mode() : AmdExtFlipMeterMode_Off;
    config.generatedFrames = std::max(MeteredFrames(), 1u);

    if (config.mode == AmdExtFlipMeterMode_FixedRate)
        config.targetRate = std::max((UINT) std::lround((double) _qpcFrequency / (double) _targetPeriodQpc), 1u);

    config.status = AmdExtFlipMeterStatus_NotAvailable;

    if (_caps.supportedModes & AmdExtFlipMeterCaps_HwFlipQueue)
        config.flags |= AmdExtFlipMeterConfig_AllowHwFlipQueue;

    if (_caps.supportedModes & AmdExtFlipMeterCaps_Bit5)
        config.flags |= AmdExtFlipMeterConfig_Bit1;

    if (_caps.supportedModes & AmdExtFlipMeterCaps_Bit6)
        config.flags |= AmdExtFlipMeterConfig_Bit2;

    if (_hasFlipHistory)
        config.flags |= AmdExtFlipMeterConfig_FlipHistory;

    // Queued frames were made for the config before
    FlushPresenter();
    _followReset = true;

    // The adaptive mode keeps the generated frames its session started with and paces nothing when they differ, only
    // Off ends the session
    if (enable && _metering)
    {
        AmdExtFlipMeterConfig off {};
        off.mode = AmdExtFlipMeterMode_Off;
        off.status = AmdExtFlipMeterStatus_NotAvailable;

        const auto offResult = _flipMeter->SetConfig(&off);

        if (FAILED(offResult))
            LOG_WARN("Couldn't turn the flip meter off for a new config: {:X}, status: {}", (UINT) offResult,
                     off.status);
    }

    auto result = _flipMeter->SetConfig(&config);

    // A failing config is retried with every check, only its first failure gets logged
    if (SUCCEEDED(result) || SUCCEEDED(_configResult))
    {
        LOG_INFO("Flip meter mode: {}, generated frames: {}, flags: {:X}, pacer: {}, status: {}, result: {:X}",
                 config.mode, config.generatedFrames, config.flags, config.pacerType, config.status, (UINT) result);
    }

    _configResult = result;
    _configStatus = config.status;
    _pacerType = config.pacerType;
    _metering = SUCCEEDED(result) && enable;

    // The presenter is flushed, the next metered present reports for the new config
    _presentResult = S_OK;
    _presentStatus = AmdExtFlipMeterStatus_Ok;
    _refusedPresents = 0;
    _lastFlipQpc = 0;
    _flipIntervalQpc = 0;
    _flipErrorQpc = 0;
    _discontinuity = true;
}

void FlipMeterSwapChain::UpdateAboveRefresh()
{
    // The new mode's first presents aren't paced, a rate near the limit mustn't keep switching
    const UINT64 interval = _aboveRefresh ? 60 : 10;
    const UINT64 presents = _presentCount - _rateCheckPresent;

    if (_rateCheckQpc != 0 && presents < interval)
        return;

    const INT64 time = _lastGamePresentQpc - _rateCheckQpc;
    const bool measured = _rateCheckQpc != 0 && time > 0;
    _rateCheckPresent = _presentCount;
    _rateCheckQpc = _lastGamePresentQpc;

    if (!measured || _refreshRate <= 1 || _generatedPerFrame == 0 || IsConstantRate() ||
        !SupportsMode(AmdExtFlipMeterMode_FrameIndex))
    {
        return;
    }

    const double rate = (double) presents * (_generatedPerFrame + 1) * (double) _qpcFrequency / (double) time;
    const bool above = rate > _refreshRate * (_aboveRefresh ? 0.96 : 0.99);

    if (above != _aboveRefresh)
    {
        _aboveRefresh = above;
        _meteringDirty = true;
    }
}

void FlipMeterSwapChain::UpdateMetering()
{
    if (_flipMeter == nullptr)
        return;

    UpdateAboveRefresh();

    if (!_meteringDirty && (_presentCount % MeteringCheckInterval) != 0)
        return;

    _coversOutput = CoversOutput();
    _refreshRate = Util::GetActiveRefreshRate(_hwnd);

    const bool wanted = MeteredFrames() > 0 && SupportsMode(Mode()) && _coversOutput;

    if (wanted != _metering || (wanted && _meteringDirty))
        ApplyConfig(wanted);

    _meteringDirty = false;
}

bool FlipMeterSwapChain::Copy(CopyContext& context, ID3D12CommandQueue* queue, ID3D12Resource* source,
                              D3D12_RESOURCE_STATES sourceState, ID3D12Resource* target,
                              D3D12_RESOURCE_STATES targetState)
{
    auto list = context.list;

    if (FAILED(list->Reset(context.allocators[context.allocator], nullptr)))
        return false;

    D3D12_RESOURCE_BARRIER barriers[2] {};
    UINT count = 0;

    auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        if (before == after)
            return;

        auto& barrier = barriers[count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
    };

    transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(target, targetState, D3D12_RESOURCE_STATE_COPY_DEST);

    if (count > 0)
        list->ResourceBarrier(count, barriers);

    list->CopyResource(target, source);

    for (UINT i = 0; i < count; i++)
        std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);

    if (count > 0)
        list->ResourceBarrier(count, barriers);

    if (FAILED(list->Close()))
        return false;

    queue->ExecuteCommandLists(1, (ID3D12CommandList**) &list);

    return true;
}

HRESULT FlipMeterSwapChain::PresentFrames(UINT syncInterval, UINT flags,
                                          const DXGI_PRESENT_PARAMETERS* presentParameters)
{
    if (_real == nullptr || _buffers.empty())
        return DXGI_ERROR_INVALID_CALL;

    if (flags & DXGI_PRESENT_TEST)
    {
        return presentParameters == nullptr ? _real->Present(syncInterval, flags)
                                            : _real1->Present1(syncInterval, flags, presentParameters);
    }

    // Before anything of this present changes, the game's thread doesn't always wait for the presenter
    HandleSentMessages();

    const auto now = QpcNow();

    if (_lastGamePresentQpc != 0)
    {
        const auto delta = now - _lastGamePresentQpc;
        _averageFrameQpc = _averageFrameQpc == 0 ? delta : _averageFrameQpc + (delta - _averageFrameQpc) / 8;
    }

    _lastGamePresentQpc = now;

    UpdateMetering();

    if (RealBufferCount() > _realBufferCount)
        GrowRealBuffers();

    UINT generated = std::min(_pendingGenerated.exchange(0), (UINT) _generated[CurrentSet()].size());
    bool showReal = _pendingShowReal.exchange(true);
    const bool constant = IsConstantRate();

    // Taken by every present, also one that shows no generated frame
    ComPtr<ID3D12Fence> generatedFence;
    UINT64 generatedValue = 0;

    {
        std::scoped_lock lock(_generatedFenceMutex);
        generatedFence = std::move(_pendingGeneratedFence);
        generatedValue = _pendingGeneratedValue;
        _pendingGeneratedValue = 0;
    }

    // Generated frames are only shown while the driver or, at a constant rate, the presenter paces them
    if (!constant && (!_metering || _averageFrameQpc == 0))
        generated = 0;

    if (generated == 0 && !constant)
        showReal = true;

    // At a constant rate a game frame faster than it can have no frame of its own
    if (generated == 0 && !showReal)
    {
        _index = (_index + 1) % (UINT) _buffers.size();
        _presentCount++;
        _planned = false;

        PaceGame();
        FGOverlapPacer::OnPresent(_queue);
        return _lastResult;
    }

    const UINT frames = generated + (showReal ? 1 : 0);

    // Each frame an even share of the game's frame time after the frame before it, minus a margin that keeps the last
    // one from running into the next game frame. frameTimeNs is that share times the frames.
    // At a constant rate every frame is the target's period after the one before it.
    const INT64 margin = _qpcFrequency / 10000;
    INT64 step = generated > 0 ? std::max<INT64>(_averageFrameQpc / frames - margin, 0) : 0;

    if (constant)
        step = _targetPeriodQpc;

    // The game reuses its buffer, the presenter shows it up to a game frame later
    WaitForSet(_set);
    auto realCopy = RealCopy(_set);

    if (realCopy == nullptr || !_gameCopies.Begin())
        return DXGI_ERROR_INVALID_CALL;

    const bool copied = Copy(_gameCopies, _queue, _buffers[_index], D3D12_RESOURCE_STATE_PRESENT, realCopy,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);

    // Also after a failed copy, Begin needs its End
    const auto readyValue = _gameCopies.End(_queue);

    if (!copied)
    {
        LOG_ERROR("Copy of the game's frame failed");
        return DXGI_ERROR_INVALID_CALL;
    }

    // ponytail: Present1's dirty rects and scroll aren't passed on, they don't apply to the generated frames
    QueuedFrame frame;
    frame.set = _set;
    frame.generated = generated;
    frame.step = step;
    // At a constant rate the driver's frames are groups of MeteredFrames() + 1 presents, see PresentQueued
    frame.frameTimeNs = (UINT32) (step * 1'000'000'000 / _qpcFrequency * (constant ? MeteredFrames() + 1 : frames));
    frame.metered = _metering;
    frame.fixedRate = _metering && Mode() == AmdExtFlipMeterMode_FixedRate;
    frame.cpuPaced = constant;
    frame.showReal = showReal;

    // The planned frames in order, a game's frame that isn't planned shows at its own time
    if (constant)
    {
        const bool planned = _planned;
        _planned = false;

        for (UINT i = 0; i < frames; i++)
            frame.ticks[i] = planned && i < _planCount ? _planTicks[i] : _presentReturnQpc;
    }

    frame.discontinuity = _discontinuity && generated > 0;
    frame.presentId = _presentCount;
    frame.syncInterval = syncInterval;
    frame.flags = flags;
    frame.readyValue = readyValue;
    frame.queuedQpc = QpcNow();
    frame.generatedFence = std::move(generatedFence);
    frame.generatedValue = generatedValue;

    bool presentInline;

    {
        std::scoped_lock lock(_presenterMutex);

        // Only a plain frame, the paced ones would hold the game. Its real present can take the FG mutex.
        presentInline = _inlineFgMutex != nullptr && frame.generated == 0 && !frame.metered && !frame.cpuPaced &&
                        !_inlineFgMutex->isLockedByThisThread() && _queued.empty() && !_stopPresenter;

        if (_inlineFgMutex != nullptr && !presentInline)
            LOG_INFO("Not presenting inline, the presenter takes it");

        _inlineFgMutex = nullptr;
        _presentingInline = presentInline;
        _queued.push_back(frame);
        _setBusy[_set]++;
    }

    // Queued like the others, PresentQueued reads the queue
    if (presentInline)
    {
        _lastResult = PresentQueued(frame);

        {
            std::scoped_lock lock(_presenterMutex);
            _queued.pop_front();
            _setBusy[frame.set]--;
            _setReleased[frame.set] = _presenterCopies.value;
            _presentingInline = false;
        }

        LOG_INFO("Presented inline: {:X}", (UINT) _lastResult.load());
    }

    _presenterCv.notify_all();

    _discontinuity = generated == 0;
    _setChosen = false;
    _index = (_index + 1) % (UINT) _buffers.size();
    _presentCount++;

    _doneQueued = readyValue;
    SetEvent(_doneWake);

    // Frame latency like a real swapchain's: at a constant rate the game doesn't wait for the presenter, so it waits
    // for the GPU instead, or it queues up GPU work and its frames come late
    const bool released = constant && ReleaseGame(frame);

    _previousReadyValue = readyValue;

    PaceGame(released);

    // The FG overlap's pacing, once the game's frame and its present are on its queue and before the game samples input
    // for its next frame. At a constant rate ReleaseGame waited for the GPU to be done with the frame before already,
    // which is what the pacer waits for, so the two don't add up.
    FGOverlapPacer::OnPresent(_queue);

    // What the presenter got for the frames before
    return _lastResult;
}

void FlipMeterSwapChain::PresenterLoop()
{
    SetThreadDescription(GetCurrentThread(), L"OptiScaler Flip Meter Presenter");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    for (;;)
    {
        QueuedFrame frame;

        {
            std::unique_lock lock(_presenterMutex);
            _presenterCv.wait(lock, [this] { return _stopPresenter || (!_queued.empty() && !_presentingInline); });

            if (_stopPresenter)
                return;

            frame = _queued.front();
        }

        _lastResult = PresentQueued(frame);

        {
            std::scoped_lock lock(_presenterMutex);
            _queued.pop_front();
            _setBusy[frame.set]--;
            _setReleased[frame.set] = _presenterCopies.value;
        }

        _presenterCv.notify_all();
    }
}

HRESULT FlipMeterSwapChain::PresentQueued(const QueuedFrame& frame)
{
    // Paced from when its frames are ready, frame generation takes its time on the GPU. They can have been ready
    // before the presenter got to them.
    bool wasReady = _gameCopies.fence->GetCompletedValue() >= frame.readyValue;
    WaitForFence(_gameCopies.fence, frame.readyValue, _readyEvent);
    const INT64 gpuDoneQpc = DoneTime(frame.readyValue);

    // Generated beside the game's next frame on the FG queue: the game's copy can be done before them
    const bool generatedElsewhere = frame.generated > 0 && frame.generatedFence != nullptr;

    if (generatedElsewhere && frame.generatedFence->GetCompletedValue() < frame.generatedValue)
    {
        wasReady = false;
        WaitForFence(frame.generatedFence.Get(), frame.generatedValue, _readyEvent);
    }

    // Chained from the previous game frame's last frame, kept between now and a step ahead. At a constant rate the
    // presents the driver holds go out ahead of their time, so the next game frame can come before the last one's
    // time, and one that comes late restarts half a step from now, a slack for the next late one.
    const INT64 now = QpcNow();
    const INT64 chained = _lastTargetQpc + frame.step;

    size_t backlog;
    INT64 newest;
    {
        std::scoped_lock lock(_presenterMutex);
        backlog = _queued.size() - 1;
        newest = _queued.back().ticks[0];
    }
    INT64 targetQpc = std::clamp(chained, now, now + frame.step);

    // At a constant rate the frames show at their content time plus a latency, so the presenter keeps its own clock
    // whenever the game's frames come. A late one adds to the latency with half a step to spare. The least slack of
    // the last game frames, from when they were there, comes off it again a bit per frame, the frames show a little
    // faster meanwhile: all at once the frames whose time then passed would come out in a burst. A hitch grows it by
    // the hitch, the game then runs ahead of what's shown and waits for buffer sets, which stretches its frames: then
    // it starts over and skips what passed.
    if (frame.cpuPaced)
    {
        const INT64 margin = frame.step / 2;
        const INT64 first = frame.ticks[0];

        if (backlog > MaxBacklog)
        {
            _latencyQpc = now + margin - newest;
            _latencyDrainQpc = 0;
        }
        else if (_latencyQpc == 0 || first + _latencyQpc < now ||
                 first + _latencyQpc > now + MaxSlackMs * _qpcFrequency / 1000)
        {
            _latencyQpc = now + margin - first;
            _latencyDrainQpc = 0;
        }
        else
        {
            // From when the GPU was done with the frame, the presenter can get to it later than that. What is still
            // to come off the latency isn't slack.
            const INT64 ready = wasReady && gpuDoneQpc != 0 ? gpuDoneQpc : now;
            _minSlackQpc = std::min(_minSlackQpc, first + _latencyQpc - _latencyDrainQpc - ready);
        }

        if (++_latencyFrames == LatencyWindow)
        {
            const INT64 keep = (INT64) ((double) frame.step * LatencySlack);

            if (_minSlackQpc != INT64_MAX && _minSlackQpc > keep + margin)
                _latencyDrainQpc += _minSlackQpc - keep;

            _minSlackQpc = INT64_MAX;
            _latencyFrames = 0;
        }

        targetQpc = first + _latencyQpc;
    }

    // The driver steps by the time between its frames' first presents. A moved chain starts a new driver frame without
    // that history, which the presenter paces itself. Latency that comes off doesn't move the chain: this frame's
    // first target and the chain have the same latency in them.
    const bool grouped = frame.cpuPaced && frame.metered && !frame.fixedRate;
    const UINT groupSize = MeteredFrames() + 1;
    const bool restart = grouped && targetQpc != chained;

    if (restart)
    {
        _groupSlot = 0;
        _groupId++;
        _groupRestart = true;
    }

    if (!_presenterCopies.Begin())
        return DXGI_ERROR_INVALID_CALL;

    // Also when the wait above timed out: the copies mustn't read the generated frames before they're done
    if (generatedElsewhere)
        _presentQueue->Wait(frame.generatedFence.Get(), frame.generatedValue);

    HRESULT result = S_OK;

    const UINT frames = frame.generated + (frame.showReal ? 1 : 0);

    // Held presents of a group go out HeldLead of a step early, the others half a step
    const INT64 heldLead = grouped ? (INT64) ((double) frame.step * HeldLead) : frame.step / 2;

    // The driver refuses to pace the flips, so every frame waits for its time here until it takes them again
    const bool refused = frame.metered && _refusedPresents >= MaxRefusedPresents;

    // Groups that start off the chain have nothing to follow, nor do the first ones of a swapchain that started over
    // or the ones the driver doesn't pace
    if (!grouped || restart || refused || _followReset.exchange(false))
    {
        _follow.Reset();
        _groupShift = 0;
    }

    // AntiLag 2 counts a game frame at the first generated frame after a real one. At a constant rate the game's own
    // frame is mostly not shown, so each game frame starts with a real frame type of its own.
    if (frame.generated > 0)
        InputCommon::fg_frame_type(false);

    for (UINT i = 0; i < frames; i++)
    {
        const bool isGenerated = i < frame.generated;

        // Latency comes off a bit per frame, the frames are that much less than a step apart meanwhile. The driver
        // spaces a group's flips evenly, by the frame time the group's first present has, so a group's frames all
        // take the same off, set at its first. Frames the presenter paces alone take what is left.
        INT64 drain = 0;

        if (grouped)
        {
            if (_groupSlot == 0)
            {
                _groupDrainQpc = std::min(_latencyDrainQpc / (INT64) groupSize, frame.step / GroupDrainSteps);

                // Less than a tick per frame is left
                if (_groupDrainQpc == 0)
                    _latencyDrainQpc = 0;
            }

            drain = std::min(_groupDrainQpc, _latencyDrainQpc);
        }
        else if (frame.cpuPaced)
        {
            drain = std::min(_latencyDrainQpc, frame.step / DrainSteps);
        }

        _latencyQpc -= drain;
        _latencyDrainQpc -= drain;

        if (i > 0 || frame.cpuPaced)
            targetQpc = frame.cpuPaced ? frame.ticks[i] + _latencyQpc : targetQpc + frame.step;

        // A new group: what is known of the one before decides how much later this one is sent
        if (grouped && _groupSlot == 0 && _follow.Group() != _groupId)
        {
            if (_stampedGroup == _follow.Group())
                _follow.CopyDone(_stampedQpc);

            const INT64 maxShift = (INT64) (MaxFollowShiftMs * (double) _qpcFrequency / 1000.0);
            const auto ended = _follow.StartGroup(_groupId, targetQpc);
            _groupShift =
                ended.valid ? std::clamp((INT64) (Follow * (double) (ended.offset - ended.usual)), -maxShift, maxShift)
                            : 0;
            _follow.SetShift(_groupShift);
        }

        // When the frame goes out: its target on the presenter's clock, moved with its group
        const INT64 sendQpc = targetQpc + (grouped ? _groupShift : 0);

        if (frame.cpuPaced && sendQpc + frame.step < QpcNow())
        {
            // The driver counts a group's slots by the presents it gets, the frames after a skipped one would sit in
            // slots a step before their time. They start a group of their own instead, which the driver has to
            // restart with as it comes early.
            if (grouped && _groupSlot != 0)
            {
                _groupSlot = 0;
                _groupId++;
                _groupRestart = true;
                _follow.Reset();
                _groupShift = 0;
            }

            continue;
        }

        // The driver paces a frame's presents that come in one after the other's flip. With one generated frame they
        // can all come at once, more presents waiting for their flips lose the pacing. A constant rate without
        // metering, or a driver that refuses, presents every frame at its time.
        const bool first = grouped ? _groupSlot == 0 : i == 0;

        const bool groupFirst = grouped && first;
        const bool groupRestart = groupFirst && _groupRestart;

        if (groupFirst)
        {
            _groupCpuPaced = groupRestart;
            _groupRestart = false;
        }

        INT64 waitQpc = 0;

        if (!refused && frame.fixedRate)
            waitQpc = sendQpc - FixedRateLead * frame.step;
        else if (refused || (frame.cpuPaced && (!grouped || _groupCpuPaced)))
            waitQpc = sendQpc;
        else if ((frame.generated > 1 && !_ofVkd3dProton) || grouped)
            waitQpc = first ? sendQpc : sendQpc - heldLead;

        if (waitQpc != 0)
            WaitUntil(waitQpc, _timer);

        auto source = isGenerated ? _generated[frame.set][i] : _realCopies[frame.set];
        const auto sourceState = isGenerated ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_SOURCE;

        ComPtr<ID3D12Resource> target;
        result = _real3->GetBuffer(_real3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&target));

        if (FAILED(result))
            break;

        if (!Copy(_presenterCopies, _presentQueue, source, sourceState, target.Get(), D3D12_RESOURCE_STATE_PRESENT))
        {
            LOG_ERROR("Copy to the real back buffer failed");
            result = DXGI_ERROR_INVALID_CALL;
            break;
        }

        // When the GPU is done with a group's first copy, noted by the stamper: it tells where the driver puts the
        // group when the frame statistics don't
        if (groupFirst)
        {
            _presentQueue->Signal(_firstFence, ++_firstValue);

            if (!_stampPending.exchange(true))
            {
                _stampGroup = _groupId;

                if (FAILED(_firstFence->SetEventOnCompletion(_firstValue, _stampEvent)))
                    _stampPending = false;
            }
        }

        if (frame.metered)
        {
            AmdExtFlipMeterPresentInfo info {};
            info.presentId = grouped ? _groupId : frame.presentId;
            info.targetQpc = (UINT64) sendQpc;
            // A group's frames are a step minus what comes off the latency apart
            info.frameTimeNs =
                grouped ? (UINT32) ((frame.step - _groupDrainQpc) * 1'000'000'000 / _qpcFrequency * groupSize)
                        : frame.frameTimeNs;
            // At a fixed rate every present has its own time, there can be more than the config's generated frames
            info.framesLeft = grouped ? groupSize - 1 - _groupSlot : frame.fixedRate ? 0 : frame.generated - i;
            info.flags = (grouped ? groupRestart : frame.discontinuity) ? AmdExtFlipMeterPresent_Discontinuity : 0;
            info.tag = ++_flipTag;

            UINT32 status = AmdExtFlipMeterStatus_NotAvailable;
            _inRealPresent = true;
            const auto meterResult = _flipMeter->Present(target.Get(), &info, &status);
            _inRealPresent = false;

            if (SUCCEEDED(meterResult))
                _refusedPresents = 0;
            else if (_refusedPresents < MaxRefusedPresents && ++_refusedPresents == MaxRefusedPresents)
                LOG_WARN("The driver keeps refusing to pace the flips, the presenter paces them");

            // Every flip reports one, a changed status is enough for the log
            const bool resultChanged = _presentResult.exchange(meterResult) != meterResult;
            const bool statusChanged = _presentStatus.exchange(status) != status;

            if (resultChanged || statusChanged)
            {
                if (FAILED(meterResult))
                    LOG_WARN("Flip meter present failed: {:X}, status: {}", (UINT) meterResult, status);
                else
                    LOG_INFO("Flip meter present succeeds again");
            }
        }

        // The real swapchain can release its buffers from within its present
        target.Reset();

        if (frame.generated > 0)
            InputCommon::fg_frame_type(isGenerated);

        _inRealPresent = true;
        result = _real->Present(frame.syncInterval, frame.flags);
        _inRealPresent = false;

        // Where the driver put the group's frames. Groups the presenter times itself aren't the driver's.
        const bool follows = grouped && !_groupCpuPaced && !refused && SUCCEEDED(result);

        if (_hasFlipHistory)
        {
            if (follows)
                _follow.Sent(_flipTag, _groupSlot, targetQpc);

            if (frame.metered)
                ReadFlips(frame.step);
        }
        else if (follows)
        {
            // The frame statistics are of a present one or two back, its count is what GetLastPresentCount gave after
            // it
            DXGI_FRAME_STATISTICS statistics {};
            const auto statisticsResult = _real->GetFrameStatistics(&statistics);
            UINT presentCount = 0;

            if (SUCCEEDED(_real->GetLastPresentCount(&presentCount)))
            {
                _follow.Sent(presentCount, _groupSlot, targetQpc);

                if (SUCCEEDED(statisticsResult))
                    _follow.Displayed(statistics.PresentCount, statistics.SyncQPCTime.QuadPart, frame.step);
            }
        }

        if (grouped && ++_groupSlot == groupSize)
        {
            _groupSlot = 0;
            _groupId++;
        }

        if (FAILED(result))
            break;
    }

    _lastTargetQpc = targetQpc;
    _presenterCopies.End(_presentQueue);

    return result;
}

void FlipMeterSwapChain::ReadFlips(INT64 step)
{
    // Called after every present, there are only a few each time
    AmdExtFlipHistoryEntry flips[16] {};
    AmdExtFlipHistory history { (UINT32) std::size(flips), 0, 0, flips };

    if (FAILED(_flipMeter->GetFlipHistory(&history)))
        return;

    for (UINT i = std::min(history.count, history.capacity); i-- > 0;)
    {
        const auto& flip = flips[i];

        if (flip.flipQpc == 0 || (flip.superseded & 1) != 0)
            continue;

        _follow.Displayed(flip.tag, (INT64) flip.flipQpc, step);

        const double interval = _lastFlipQpc != 0 ? (double) (INT64) (flip.flipQpc - _lastFlipQpc) : 0.0;
        _lastFlipQpc = flip.flipQpc;

        if (interval <= 0)
            continue;

        // Hitches and pauses say nothing about the pacing, after a changed frame rate it starts over
        if (_flipIntervalQpc == 0 || interval > 4 * _flipIntervalQpc)
        {
            _flipIntervalQpc = interval;
            continue;
        }

        _flipErrorQpc = _flipErrorQpc + (std::abs(interval - _flipIntervalQpc) - _flipErrorQpc) / 128;
        _flipIntervalQpc += (interval - _flipIntervalQpc) / 16;
    }
}

// The timer wakes up to about half a millisecond late, the rest is spun
void FlipMeterSwapChain::WaitUntil(INT64 qpc, HANDLE timer) const
{
    const INT64 spin = _qpcFrequency / 2000;

    for (INT64 left = qpc - QpcNow(); left > 0; left = qpc - QpcNow())
    {
        LARGE_INTEGER due {};
        due.QuadPart = -((left - spin) * 10'000'000 / _qpcFrequency);

        if (left <= spin || timer == nullptr || !SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
            YieldProcessor();
        else
            WaitForSingleObject(timer, 100);
    }
}

void FlipMeterSwapChain::StamperLoop()
{
    SetThreadDescription(GetCurrentThread(), L"OptiScaler Flip Meter Copy Stamper");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    for (;;)
    {
        WaitForSingleObject(_stampEvent, INFINITE);
        const INT64 now = QpcNow();

        if (_stopStamper)
            return;

        if (_stampPending)
        {
            _stampedQpc = now;
            _stampedGroup = _stampGroup;
            _stampPending = false;
        }
    }
}

void FlipMeterSwapChain::StopStamper()
{
    if (!_stamper.joinable())
        return;

    _stopStamper = true;
    SetEvent(_stampEvent);
    _stamper.join();
}

// A game that waits for the presenter is let go when the presenter is done with its frame before last, which at a
// constant rate shows for that frame's own time. Uneven frames then stay uneven: a short one is shown briefly, so the
// game gets going early and its next frame is long again. Its present returns no sooner than a bit over its smoothed
// time between presents after the previous one, which evens them out, the game mostly stops waiting for the presenter.
void FlipMeterSwapChain::PaceGame(bool released)
{
    const INT64 now = QpcNow();

    if (!IsConstantRate() || _presentReturnQpc == 0)
    {
        _gameAverageQpc = 0;
        _presentReturnQpc = now;
        return;
    }

    // ponytail: 3% over the average, a game that could go faster only gets there 3% a few frames at a time
    const double time = (double) (now - _presentReturnQpc);

    // Hitches and pauses aren't the game's pace
    if (_gameAverageQpc == 0)
        _gameAverageQpc = time;
    else if (time < 4 * _gameAverageQpc)
        _gameAverageQpc += (time - _gameAverageQpc) / 16;

    // A present held for the GPU already returns at the pace the GPU allows, later the GPU would run out of work
    if (!released)
        WaitUntil(_presentReturnQpc + (INT64) (_gameAverageQpc * 1.03), _gameTimer);

    _presentReturnQpc = QpcNow();
}

// The GPU works on one game frame after the other. A present that returned when the GPU was done with the frame before
// the one it queued would have the game's next frame in the queue while the GPU still works on this one, for most of
// a frame time: the game's content is that much older when it's shown. So the present returns later, when the GPU is
// about to be done with the frame just queued, minus the time the game takes to queue its next frame and a margin.
// The GPU's time for a frame and the game's time are estimated from the frames before. The margin grows when the GPU
// ran out of work, which costs frame rate, and shrinks slowly otherwise. The present never returns later than the
// GPU is done with its frame, and right away when the GPU isn't what limits the game.
bool FlipMeterSwapChain::ReleaseGame(const QueuedFrame& frame)
{
    const UINT64 previousValue = _previousReadyValue;
    const INT64 previousQueuedQpc = _previousQueuedQpc;
    const INT64 doneBeforeQpc = _previousDoneQpc;
    const bool wasReleased = _released;

    _previousQueuedQpc = frame.queuedQpc;
    _released = false;

    if (previousValue == 0)
    {
        _previousDoneQpc = 0;
        return false;
    }

    // The frame before is done first, also without the rest: more than two frames never wait for the GPU
    const bool wasDone = _gameCopies.fence->GetCompletedValue() >= previousValue;
    WaitForFence(_gameCopies.fence, previousValue, _gameCopies.event);

    // The watcher's time is the better one, without it a wait that just ended tells as well
    INT64 previousDoneQpc = DoneTime(previousValue);

    if (previousDoneQpc == 0)
        previousDoneQpc = wasDone ? frame.queuedQpc : QpcNow();

    _previousDoneQpc = previousDoneQpc;

    // What the GPU took for the frame before: from when it had both the frame and nothing else to do
    const double workStart = (double) std::max(doneBeforeQpc, previousQueuedQpc);
    const double work = (double) previousDoneQpc - workStart;
    const double cpu = (double) (frame.queuedQpc - _presentReturnQpc);

    // Hitches and pauses aren't the usual times
    if (doneBeforeQpc != 0 && previousQueuedQpc != 0 && work > 0)
    {
        if (_gpuWorkQpc == 0)
            _gpuWorkQpc = work;
        else if (work < 4 * _gpuWorkQpc)
            _gpuWorkQpc += (work - _gpuWorkQpc) / 8;
    }

    if (_presentReturnQpc != 0 && cpu > 0)
    {
        if (_gameCpuQpc == 0)
        {
            _gameCpuQpc = cpu;
        }
        else if (cpu < 4 * _gameCpuQpc)
        {
            _gameCpuDeviationQpc += (std::abs(cpu - _gameCpuQpc) - _gameCpuDeviationQpc) / 8;
            _gameCpuQpc += (cpu - _gameCpuQpc) / 8;
        }
    }

    const double millisecond = (double) _qpcFrequency / 1000.0;
    const INT64 idle = std::max<INT64>(frame.queuedQpc - previousDoneQpc, 0);

    if (_releaseMarginQpc == 0)
        _releaseMarginQpc = ReleaseMarginStartMs * millisecond;

    // Only a present that was held can have come too late for the GPU
    if (wasReleased)
    {
        _releaseMarginQpc += idle > 0 ? ReleaseMarginUpMs * millisecond : -ReleaseMarginDownMs * millisecond;
        const double least = ReleaseMarginMinMs * millisecond;
        _releaseMarginQpc = std::clamp(_releaseMarginQpc, least, std::max(least, _gpuWorkQpc / 2));
    }

    const double gameCpu = _gameCpuQpc + _gameCpuDeviationQpc;
    const INT64 predictedDoneQpc = std::max(previousDoneQpc, frame.queuedQpc) + (INT64) _gpuWorkQpc;
    INT64 releaseQpc = predictedDoneQpc - (INT64) (gameCpu + _releaseMarginQpc);

    // The GPU doesn't take the same time for every frame, and the game's frames would be as uneven. Close to its
    // time the present returns the smoothed time between returns after the previous one instead.
    if (_gameAverageQpc > 0)
    {
        const INT64 even = (INT64) (ReleaseEvenMs * millisecond);
        releaseQpc = std::clamp(_presentReturnQpc + (INT64) _gameAverageQpc, releaseQpc - even, releaseQpc + even);
    }

    if (_gpuWorkQpc == 0 || _gameCpuQpc == 0 || releaseQpc <= QpcNow())
        return false;

    // Until its time, or until the GPU is done with the frame. The event can still be set for an earlier frame.
    bool done = _gameCopies.fence->GetCompletedValue() >= frame.readyValue;
    const INT64 spin = _qpcFrequency / 2000;

    ResetEvent(_releaseEvent);

    if (!done && FAILED(_gameCopies.fence->SetEventOnCompletion(frame.readyValue, _releaseEvent)))
        done = true;

    for (INT64 left = releaseQpc - QpcNow(); left > 0 && !done; left = releaseQpc - QpcNow())
    {
        LARGE_INTEGER due {};
        due.QuadPart = -((left - spin) * 10'000'000 / _qpcFrequency);

        if (left <= spin || _gameTimer == nullptr ||
            !SetWaitableTimerEx(_gameTimer, &due, 0, nullptr, nullptr, nullptr, 0))
        {
            YieldProcessor();
        }
        else
        {
            const HANDLE handles[] = { _releaseEvent, _gameTimer };
            WaitForMultipleObjects(2, handles, FALSE, 100);
        }

        done = _gameCopies.fence->GetCompletedValue() >= frame.readyValue;
    }

    _released = true;

    return true;
}

void FlipMeterSwapChain::DoneLoop()
{
    SetThreadDescription(GetCurrentThread(), L"OptiScaler Flip Meter Done Watcher");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    UINT64 next = 1;

    for (;;)
    {
        while (!_stopDoneWatcher && _doneQueued < next)
            WaitForSingleObject(_doneWake, INFINITE);

        if (_stopDoneWatcher)
            return;

        // Every value up to a queued frame's gets signaled. Waited for in pieces, a GPU that never gets there
        // mustn't keep the thread from stopping.
        if (_gameCopies.fence->GetCompletedValue() < next)
        {
            if (FAILED(_gameCopies.fence->SetEventOnCompletion(next, _doneEvent)))
                return;

            while (!_stopDoneWatcher && _gameCopies.fence->GetCompletedValue() < next)
                WaitForSingleObject(_doneEvent, DoneWaitMs);

            if (_stopDoneWatcher)
                return;
        }

        const INT64 now = QpcNow();
        const UINT64 completed = std::min(_gameCopies.fence->GetCompletedValue(), _doneQueued.load());

        for (; next <= completed; next++)
        {
            auto& stamp = _doneStamps[next % DoneStamps];
            stamp.value = 0;
            stamp.qpc = now;
            stamp.value = next;
        }
    }
}

void FlipMeterSwapChain::StopDoneWatcher()
{
    if (!_doneWatcher.joinable())
        return;

    _stopDoneWatcher = true;
    SetEvent(_doneWake);
    SetEvent(_doneEvent);
    _doneWatcher.join();
}

INT64 FlipMeterSwapChain::DoneTime(UINT64 value) const
{
    const auto& stamp = _doneStamps[value % DoneStamps];

    if (stamp.value != value)
        return 0;

    const INT64 qpc = stamp.qpc;

    return stamp.value == value ? qpc : 0;
}

// The lowest set the presenter is done with. At a constant rate one more while all are in use: the game would wait for
// the presenter there, and its GPU too, for the presenter's copies of the set's frame, which only come when it's shown.
// Taking the lowest leaves the sets above unused once the presenter needs fewer, those go after SetIdleSeconds.
UINT FlipMeterSwapChain::NextSet()
{
    std::scoped_lock lock(_presenterMutex);

    const INT64 now = QpcNow();

    while (_setCount > 2 && _setBusy[_setCount - 1] == 0 &&
           now - _setUsedQpc[_setCount - 1] > SetIdleSeconds * _qpcFrequency)
    {
        const UINT set = --_setCount;

        for (auto& buffer : _generated[set])
            DeferredRelease::Release(buffer);

        _generated[set].clear();
        DeferredRelease::Release(_realCopies[set]);
        _setReleased[set] = 0;

        LOG_DEBUG("Buffer sets: {}", _setCount);
    }

    UINT set = 0;

    while (set < _setCount && _setBusy[set] != 0)
        set++;

    if (set == _setCount)
    {
        if (IsConstantRate() && _setCount < MaxSets)
        {
            _setCount++;
            LOG_DEBUG("Buffer sets: {}", _setCount);
        }
        else
        {
            set = (_set + 1) % _setCount;
        }
    }

    _setUsedQpc[set] = now;
    return set;
}

UINT FlipMeterSwapChain::CurrentSet()
{
    if (!_setChosen)
    {
        _set = NextSet();
        _setChosen = true;
    }

    return _set;
}

// The presenter's real Present can send a message to a window of the game's thread and wait for it, the game's thread
// can be waiting for the presenter or blocked elsewhere by the time the Present is stuck. Only while the presenter is
// in a real Present: the window procedure runs within the game's present.
void FlipMeterSwapChain::HandleSentMessages()
{
    if (!_inRealPresent || (HIWORD(GetQueueStatus(QS_SENDMESSAGE)) & QS_SENDMESSAGE) == 0)
        return;

    // Once at info level, it tells whether a real Present waited for one
    if (!_sentMessageLogged)
        LOG_INFO("Handling a message sent to this thread while the presenter is in a real Present");
    else
        LOG_DEBUG("Handling a message sent to this thread while the presenter is in a real Present");

    _sentMessageLogged = true;

    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
}

template <typename Predicate>
void FlipMeterSwapChain::WaitForPresenter(std::unique_lock<std::mutex>& lock, Predicate done)
{
    while (!_presenterCv.wait_for(lock, std::chrono::milliseconds(1), done))
    {
        lock.unlock();
        HandleSentMessages();
        lock.lock();
    }
}

void FlipMeterSwapChain::WaitForSet(UINT set, ID3D12CommandQueue* queue)
{
    std::unique_lock lock(_presenterMutex);

    // A stopped presenter doesn't free sets anymore
    WaitForPresenter(lock, [&] { return _setBusy[set] == 0 || _stopPresenter; });

    // The presenter's copies run on its own queue
    if (_setReleased[set] != 0)
        (queue != nullptr ? queue : _queue)->Wait(_presenterCopies.fence, _setReleased[set]);
}

void FlipMeterSwapChain::PresentNextInline(OwnedMutex* fgMutex)
{
    std::scoped_lock lock(_presenterMutex);
    _inlineFgMutex = fgMutex;
}

void FlipMeterSwapChain::FlushPresenter()
{
    std::unique_lock lock(_presenterMutex);
    WaitForPresenter(lock, [this] { return _queued.empty() || !_presenter.joinable() || _stopPresenter; });
}

// What's still queued doesn't get shown
void FlipMeterSwapChain::StopPresenter()
{
    if (!_presenter.joinable())
        return;

    {
        std::scoped_lock lock(_presenterMutex);
        _stopPresenter = true;
    }

    _presenterCv.notify_all();

    // A window procedure run from here can stop and join it too
    while (_presenter.joinable() && WaitForSingleObject(_presenter.native_handle(), 1) == WAIT_TIMEOUT)
        HandleSentMessages();

    if (_presenter.joinable())
        _presenter.join();

    // The game's thread can be presenting a frame inline, it uses what the caller frees next
    std::unique_lock lock(_presenterMutex);
    _presenterCv.wait(lock, [this] { return !_presentingInline; });
    _inlineFgMutex = nullptr;
    _queued.clear();
    for (auto& busy : _setBusy)
        busy = 0;
    _presenterCv.notify_all();
}

// The game only has references to its own buffers, the real ones can change any time
void FlipMeterSwapChain::GrowRealBuffers()
{
    DXGI_SWAP_CHAIN_DESC1 desc {};
    if (FAILED(_real1->GetDesc1(&desc)))
        return;

    const UINT count = RealBufferCount();

    WaitForGpu();

    auto result = _real->ResizeBuffers(count, desc.Width, desc.Height, desc.Format, desc.Flags);

    LOG_INFO("Real swapchain buffers {} -> {}, result: {:X}", _realBufferCount, count, (UINT) result);

    // Not retried, the copies to the real back buffers just wait for free ones then
    _realBufferCount = count;
}

HRESULT FlipMeterSwapChain::Resize(UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                                   const UINT* nodeMasks, IUnknown* const* presentQueues)
{
    if (_real == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    WaitForGpu();

    if (_metering)
        ApplyConfig(false);

    ReleaseBuffers();
    _followReset = true;

    const UINT previousCount = _gameBufferCount;

    if (bufferCount != 0)
        _gameBufferCount = bufferCount;

    const UINT realCount = RealBufferCount();
    HRESULT result;

    if (nodeMasks != nullptr && presentQueues != nullptr)
    {
        // One entry per buffer, the game's arrays only cover its own count. The real swapchain keeps presenting on
        // the present queue, the game's queue gets the game's copies.
        std::vector<UINT> masks(realCount);
        std::vector<IUnknown*> queues(realCount, _presentQueue);
        const UINT gameEntries = bufferCount != 0 ? bufferCount : previousCount;

        for (UINT i = 0; i < realCount; i++)
            masks[i] = nodeMasks[std::min(i, gameEntries - 1)];

        result = _real3->ResizeBuffers1(realCount, width, height, format, flags, masks.data(), queues.data());

        ComPtr<ID3D12CommandQueue> queue;
        if (SUCCEEDED(result) && presentQueues[0] != nullptr &&
            SUCCEEDED(presentQueues[0]->QueryInterface(IID_PPV_ARGS(&queue))) && queue.Get() != _queue)
        {
            _queue->Release();
            _queue = queue.Detach();
        }
    }
    else
    {
        result = _real->ResizeBuffers(realCount, width, height, format, flags);
    }

    if (FAILED(result))
    {
        LOG_ERROR("Real swapchain resize failed: {:X}", (UINT) result);
        _gameBufferCount = previousCount;
    }
    else
    {
        _realBufferCount = realCount;
    }

    // Also after a failed resize, the real swapchain keeps its old buffers then
    if (!CreateBuffers() && SUCCEEDED(result))
        result = E_OUTOFMEMORY;

    _meteringDirty = true;
    _discontinuity = true;
    _averageFrameQpc = 0;
    _lastGamePresentQpc = 0;
    _rateCheckQpc = 0;
    _lastPlanQpc = 0;
    _presentReturnQpc = 0;
    _planned = false;
    _latencyQpc = 0;
    _latencyDrainQpc = 0;

    // The presenter is idle until the next present
    _lastTargetQpc = 0;

    return result;
}

void FlipMeterSwapChain::Shutdown()
{
    StopPresenter();
    StopStamper();
    StopDoneWatcher();
    WaitForGpu();

    if (_flipMeter != nullptr)
    {
        if (_metering)
            ApplyConfig(false);

        _flipMeter->Release();
        _flipMeter = nullptr;
        _metering = false;
    }

    ReleaseBuffers();

    {
        std::scoped_lock lock(_generatedFenceMutex);
        _pendingGeneratedFence.Reset();
        _pendingGeneratedValue = 0;
        _lastGeneratedFence.Reset();
        _lastGeneratedValue = 0;
    }

    _gameCopies.Release();
    _presenterCopies.Release();

    if (_firstFence != nullptr)
    {
        _firstFence->Release();
        _firstFence = nullptr;
    }

    for (auto handle : { &_timer, &_gameTimer, &_readyEvent, &_stampEvent, &_releaseEvent, &_doneWake, &_doneEvent })
    {
        if (*handle != nullptr)
        {
            CloseHandle(*handle);
            *handle = nullptr;
        }
    }

    _real = nullptr;
    _real1 = nullptr;
    _real2 = nullptr;
    _real3 = nullptr;
    _real4 = nullptr;
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::QueryInterface(REFIID riid, void** ppvObject)
{
    if (ppvObject == nullptr)
        return E_POINTER;

    const bool supported =
        riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) || (riid == __uuidof(IDXGISwapChain1) && _real1 != nullptr) ||
        (riid == __uuidof(IDXGISwapChain2) && _real2 != nullptr) ||
        (riid == __uuidof(IDXGISwapChain3) && _real3 != nullptr) ||
        (riid == __uuidof(IDXGISwapChain4) && _real4 != nullptr) || riid == __uuidof(FlipMeterSwapChain);

    if (!supported)
    {
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    AddRef();
    *ppvObject = this;
    return S_OK;
}

ULONG STDMETHODCALLTYPE FlipMeterSwapChain::AddRef() { return InterlockedIncrement(&_refcount); }

ULONG STDMETHODCALLTYPE FlipMeterSwapChain::Release()
{
    const ULONG count = InterlockedDecrement(&_refcount);

    if (count == 0)
    {
        auto real = _real;
        Shutdown();

        if (real != nullptr)
        {
            const auto realCount = real->Release();
            LOG_DEBUG("Real swapchain released, refCount: {}", realCount);
        }

        if (_queue != nullptr)
            _queue->Release();

        if (_presentQueue != nullptr)
            _presentQueue->Release();

        if (_device != nullptr)
            _device->Release();

        delete this;
    }

    return count;
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return _real->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return _real->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return _real->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetParent(REFIID riid, void** ppParent)
{
    return _real->GetParent(riid, ppParent);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetDevice(REFIID riid, void** ppDevice)
{
    return _real->GetDevice(riid, ppDevice);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::Present(UINT SyncInterval, UINT Flags)
{
    return PresentFrames(SyncInterval, Flags, nullptr);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    if (ppSurface == nullptr)
        return E_POINTER;

    if (Buffer >= _buffers.size() || _buffers[Buffer] == nullptr)
    {
        *ppSurface = nullptr;
        return DXGI_ERROR_INVALID_CALL;
    }

    return _buffers[Buffer]->QueryInterface(riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    FlushPresenter();

    auto result = _real->SetFullscreenState(Fullscreen, pTarget);

    LOG_DEBUG("Fullscreen: {}, result: {:X}", Fullscreen, (UINT) result);

    _meteringDirty = true;

    return result;
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    return _real->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    auto result = _real->GetDesc(pDesc);

    if (SUCCEEDED(result) && pDesc != nullptr)
        pDesc->BufferCount = _gameBufferCount;

    return result;
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height,
                                                            DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    return Resize(BufferCount, Width, Height, NewFormat, SwapChainFlags, nullptr, nullptr);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    _meteringDirty = true;
    return _real->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return _real->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return _real->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetLastPresentCount(UINT* pLastPresentCount)
{
    return _real->GetLastPresentCount(pLastPresentCount);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    auto result = _real1->GetDesc1(pDesc);

    if (SUCCEEDED(result) && pDesc != nullptr)
        pDesc->BufferCount = _gameBufferCount;

    return result;
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    return _real1->GetFullscreenDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetHwnd(HWND* pHwnd) { return _real1->GetHwnd(pHwnd); }

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return _real1->GetCoreWindow(refiid, ppUnk);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::Present1(UINT SyncInterval, UINT PresentFlags,
                                                       const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    return PresentFrames(SyncInterval, PresentFlags, pPresentParameters);
}

BOOL STDMETHODCALLTYPE FlipMeterSwapChain::IsTemporaryMonoSupported(void) { return _real1->IsTemporaryMonoSupported(); }

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return _real1->GetRestrictToOutput(ppRestrictToOutput);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return _real1->SetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return _real1->GetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return _real1->SetRotation(Rotation);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return _real1->GetRotation(pRotation);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetSourceSize(UINT Width, UINT Height)
{
    return _real2->SetSourceSize(Width, Height);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return _real2->GetSourceSize(pWidth, pHeight);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetMaximumFrameLatency(UINT MaxLatency)
{
    return _real2->SetMaximumFrameLatency(MaxLatency);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    return _real2->GetMaximumFrameLatency(pMaxLatency);
}

HANDLE STDMETHODCALLTYPE FlipMeterSwapChain::GetFrameLatencyWaitableObject(void)
{
    return _real2->GetFrameLatencyWaitableObject();
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2->SetMatrixTransform(pMatrix);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2->GetMatrixTransform(pMatrix);
}

UINT STDMETHODCALLTYPE FlipMeterSwapChain::GetCurrentBackBufferIndex(void) { return _index; }

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                                     UINT* pColorSpaceSupport)
{
    return _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    return _real3->SetColorSpace1(ColorSpace);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height,
                                                             DXGI_FORMAT Format, UINT SwapChainFlags,
                                                             const UINT* pCreationNodeMask,
                                                             IUnknown* const* ppPresentQueue)
{
    // DXGI needs both arrays, the real swapchain rejects the call without them
    if (pCreationNodeMask == nullptr || ppPresentQueue == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    return Resize(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
}

HRESULT STDMETHODCALLTYPE FlipMeterSwapChain::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
    return _real4->SetHDRMetaData(Type, Size, pMetaData);
}
