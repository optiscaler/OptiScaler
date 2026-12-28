#pragma once

#include "SysUtils.h"
#include <d3d11.h>
#include <optional>
#include <array>

class GpuTime_Dx11
{
    static constexpr int QUERY_BUFFER_COUNT = 8;
    // The pass doesn't run anymore after this many reads without a Start, generated frames read too
    static constexpr int MAX_IDLE_READS = 30;

    std::array<ID3D11Query*, QUERY_BUFFER_COUNT> _disjointQueries {};
    std::array<ID3D11Query*, QUERY_BUFFER_COUNT> _startQueries {};
    std::array<ID3D11Query*, QUERY_BUFFER_COUNT> _endQueries {};
    std::array<bool, QUERY_BUFFER_COUNT> _trigger {};

    std::optional<double> _lastTime;
    int _idleReads = 0;

    int _currentFrameIndex = 0;
    bool _init = false;

  public:
    GpuTime_Dx11(ID3D11Device* device);
    ~GpuTime_Dx11();

    void Start(ID3D11DeviceContext* context);
    void End(ID3D11DeviceContext* context);

    // Time of the newest finished run, the same one until the next finishes. Empty when the pass doesn't run.
    std::optional<double> ReadGpuTime(ID3D11DeviceContext* context);
};

class ScopedGpuTime_Dx11
{
    GpuTime_Dx11* _gpuTime;
    ID3D11DeviceContext* _context;

  public:
    ScopedGpuTime_Dx11(GpuTime_Dx11* gpuTime, ID3D11DeviceContext* context) : _gpuTime(gpuTime), _context(context)
    {
        if (_gpuTime && _context)
            _gpuTime->Start(_context);
    }

    ~ScopedGpuTime_Dx11()
    {
        if (_gpuTime && _context)
            _gpuTime->End(_context);
    }
};
