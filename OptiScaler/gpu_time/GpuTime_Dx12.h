#pragma once
#include "SysUtils.h"
#include <d3d12.h>

#include <array>
#include <mutex>
#include <optional>

class GpuTime_Dx12
{
    // More than the frames that can be in flight, a slot has to be done on the GPU before its reuse
    static constexpr int QUERY_BUFFER_COUNT = 8;
    // The pass doesn't run anymore after this many reads without a Start, generated frames read too
    static constexpr int MAX_IDLE_READS = 30;

    struct Slot
    {
        bool pending = false;
        // What the readback buffer had before this use. There is no fence for the game's command lists,
        // the results are there once both of them have changed.
        UINT64 oldStart = 0;
        UINT64 oldEnd = 0;
    };

    ID3D12QueryHeap* _queryHeap = nullptr;
    ID3D12Resource* _readbackBuffer = nullptr;
    const volatile UINT64* _timestamps = nullptr; // Stays mapped
    std::array<Slot, QUERY_BUFFER_COUNT> _slots {};

    // Presents can come from another thread while the pass is being recorded
    std::mutex _mutex;
    std::optional<double> _lastTime;
    int _idleReads = 0;

    int _currentFrameIndex = 0;
    bool _init = false;

  public:
    GpuTime_Dx12(ID3D12Device* device);
    ~GpuTime_Dx12();

    void Start(ID3D12GraphicsCommandList* cmdList);
    void End(ID3D12GraphicsCommandList* cmdList);

    // Time of the newest finished run, the same one until the next finishes. Empty when the pass doesn't run.
    std::optional<double> ReadGpuTime(ID3D12CommandQueue* commandQueue);
};

class ScopedGpuTime_Dx12
{
    GpuTime_Dx12* _gpuTime;
    ID3D12GraphicsCommandList* _cmdList;

  public:
    ScopedGpuTime_Dx12(GpuTime_Dx12* gpuTime, ID3D12GraphicsCommandList* cmdList) : _gpuTime(gpuTime), _cmdList(cmdList)
    {
        if (_gpuTime && _cmdList)
            _gpuTime->Start(_cmdList);
    }

    ~ScopedGpuTime_Dx12()
    {
        if (_gpuTime && _cmdList)
            _gpuTime->End(_cmdList);
    }
};
