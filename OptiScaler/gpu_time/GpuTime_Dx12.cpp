#include "pch.h"
#include "GpuTime_Dx12.h"

#include <State.h>
#include <misc/DeferredRelease.h>

#include <include/d3dx/d3dx12.h>

GpuTime_Dx12::GpuTime_Dx12(ID3D12Device* device)
{
    if (device == nullptr)
    {
        LOG_ERROR("GpuTime_Dx12 created with nullptr device");
        return;
    }

    // Create query heap for Start and End timestamps per buffer
    D3D12_QUERY_HEAP_DESC queryHeapDesc = {};
    queryHeapDesc.Count = QUERY_BUFFER_COUNT * 2;
    queryHeapDesc.NodeMask = 0;
    queryHeapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;

    auto result = device->CreateQueryHeap(&queryHeapDesc, IID_PPV_ARGS(&_queryHeap));

    if (result != S_OK)
    {
        LOG_ERROR("CreateQueryHeap error: {:X}", (UINT) result);
        return;
    }

    // Create a readback buffer large enough for all frames
    D3D12_RESOURCE_DESC bufferDesc = CD3DX12_RESOURCE_DESC::Buffer(QUERY_BUFFER_COUNT * 2 * sizeof(UINT64));
    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = D3D12_HEAP_TYPE_READBACK;

    result = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&_readbackBuffer));

    if (result != S_OK)
    {
        LOG_ERROR("CreateCommittedResource error: {:X}", (UINT) result);
        return;
    }

    void* mapped = nullptr;
    result = _readbackBuffer->Map(0, nullptr, &mapped);

    if (result != S_OK || mapped == nullptr)
    {
        LOG_ERROR("Map error: {:X}", (UINT) result);
        return;
    }

    _timestamps = static_cast<const volatile UINT64*>(mapped);

    _init = true;
}

GpuTime_Dx12::~GpuTime_Dx12()
{
    DeferredRelease::Release(_queryHeap);
    DeferredRelease::Release(_readbackBuffer);
}

void GpuTime_Dx12::Start(ID3D12GraphicsCommandList* cmdList)
{
    if (!_init)
        return;

    std::lock_guard lock(_mutex);

    _currentFrameIndex = (_currentFrameIndex + 1) % QUERY_BUFFER_COUNT;
    _idleReads = 0;

    auto& slot = _slots[_currentFrameIndex];
    slot.pending = false;
    slot.oldStart = _timestamps[_currentFrameIndex * 2];
    slot.oldEnd = _timestamps[_currentFrameIndex * 2 + 1];

    cmdList->EndQuery(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, _currentFrameIndex * 2);
}

void GpuTime_Dx12::End(ID3D12GraphicsCommandList* cmdList)
{
    if (!_init)
        return;

    std::lock_guard lock(_mutex);

    cmdList->EndQuery(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, _currentFrameIndex * 2 + 1);

    cmdList->ResolveQueryData(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, _currentFrameIndex * 2, 2, _readbackBuffer,
                              _currentFrameIndex * 2 * sizeof(UINT64));

    _slots[_currentFrameIndex].pending = true;
}

std::optional<double> GpuTime_Dx12::ReadGpuTime(ID3D12CommandQueue* commandQueue)
{
    if (!_init || commandQueue == nullptr)
        return std::nullopt;

    std::lock_guard lock(_mutex);

    if (_idleReads >= MAX_IDLE_READS)
        _lastTime.reset();
    else
        _idleReads++;

    // Newest first, the ones older than a finished one aren't needed anymore
    bool found = false;

    for (int age = 0; age < QUERY_BUFFER_COUNT; age++)
    {
        const int index = (_currentFrameIndex + QUERY_BUFFER_COUNT - age) % QUERY_BUFFER_COUNT;
        auto& slot = _slots[index];

        if (!slot.pending)
            continue;

        if (found)
        {
            slot.pending = false;
            continue;
        }

        const UINT64 startTime = _timestamps[index * 2];
        const UINT64 endTime = _timestamps[index * 2 + 1];

        if (startTime == slot.oldStart || endTime == slot.oldEnd)
            continue;

        slot.pending = false;
        found = true;

        // Ticks per second
        UINT64 gpuFrequency = 0;

        if (endTime >= startTime && commandQueue->GetTimestampFrequency(&gpuFrequency) == S_OK && gpuFrequency > 0)
            _lastTime = (endTime - startTime) / static_cast<double>(gpuFrequency) * 1000.0;
    }

    return _lastTime;
}
