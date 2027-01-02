#include "pch.h"
#include "GpuTime_Dx11.h"
#include <State.h>

GpuTime_Dx11::GpuTime_Dx11(ID3D11Device* device)
{
    if (!device)
        return;

    D3D11_QUERY_DESC disjointDesc = {};
    disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;

    D3D11_QUERY_DESC timestampDesc = {};
    timestampDesc.Query = D3D11_QUERY_TIMESTAMP;

    for (int i = 0; i < QUERY_BUFFER_COUNT; i++)
    {
        if (FAILED(device->CreateQuery(&disjointDesc, &_disjointQueries[i])))
            LOG_ERROR("CreateQuery DISJOINT error at index {}", i);

        if (FAILED(device->CreateQuery(&timestampDesc, &_startQueries[i])))
            LOG_ERROR("CreateQuery START timestamp error at index {}", i);

        if (FAILED(device->CreateQuery(&timestampDesc, &_endQueries[i])))
            LOG_ERROR("CreateQuery END timestamp error at index {}", i);

        _trigger[i] = false;
    }

    _init = true;
}

GpuTime_Dx11::~GpuTime_Dx11()
{
    for (int i = 0; i < QUERY_BUFFER_COUNT; i++)
    {
        SAFE_RELEASE(_disjointQueries[i]);
        SAFE_RELEASE(_startQueries[i]);
        SAFE_RELEASE(_endQueries[i]);
    }
}

void GpuTime_Dx11::Start(ID3D11DeviceContext* context)
{
    if (_init && context)
    {
        _currentFrameIndex = (_currentFrameIndex + 1) % QUERY_BUFFER_COUNT;
        _trigger[_currentFrameIndex] = false;
        _idleReads = 0;

        context->Begin(_disjointQueries[_currentFrameIndex]);
        context->End(_startQueries[_currentFrameIndex]);
    }
}

void GpuTime_Dx11::End(ID3D11DeviceContext* context)
{
    if (_init && context)
    {
        context->End(_endQueries[_currentFrameIndex]);
        context->End(_disjointQueries[_currentFrameIndex]);

        _trigger[_currentFrameIndex] = true;
    }
}

std::optional<double> GpuTime_Dx11::ReadGpuTime(ID3D11DeviceContext* context)
{
    if (!_init || !context)
        return std::nullopt;

    if (_idleReads >= MAX_IDLE_READS)
        _lastTime.reset();
    else
        _idleReads++;

    // Newest first, the ones older than a finished one aren't needed anymore
    bool found = false;

    for (int age = 0; age < QUERY_BUFFER_COUNT; age++)
    {
        const int index = (_currentFrameIndex + QUERY_BUFFER_COUNT - age) % QUERY_BUFFER_COUNT;

        if (!_trigger[index])
            continue;

        if (found)
        {
            _trigger[index] = false;
            continue;
        }

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData {};
        UINT64 startTime = 0;
        UINT64 endTime = 0;
        constexpr UINT flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;

        if (context->GetData(_disjointQueries[index], &disjointData, sizeof(disjointData), flags) != S_OK ||
            context->GetData(_startQueries[index], &startTime, sizeof(startTime), flags) != S_OK ||
            context->GetData(_endQueries[index], &endTime, sizeof(endTime), flags) != S_OK)
        {
            continue;
        }

        _trigger[index] = false;
        found = true;

        if (!disjointData.Disjoint && disjointData.Frequency > 0 && endTime >= startTime)
            _lastTime = (endTime - startTime) / static_cast<double>(disjointData.Frequency) * 1000.0;
    }

    return _lastTime;
}
