#include "pch.h"
#include "CameraGate_Dx12.h"
#include "CameraLatch.h"

#include <misc/DeferredRelease.h>

CameraGate_Dx12::CameraGate_Dx12(ID3D12Device* device)
{
    auto& latch = CameraLatch::getInstance();

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_reached))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_gate))))
    {
        LOG_ERROR("Can't create the camera gate fences");
        return;
    }

    _reachedEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    // Signals the count the latch has by now and every one after it
    latch.setGate([gate = _gate](uint64_t count) { gate->Signal(count); });

    _thread = std::thread([this] { Run(); });
}

CameraGate_Dx12::~CameraGate_Dx12()
{
    if (_processExiting.load())
    {
        if (_thread.joinable())
            _thread.detach();

        return;
    }

    {
        std::lock_guard<std::mutex> lock(_mutex);
        _stop = true;
    }

    _cv.notify_all();
    CameraLatch::getInstance().cancelWaits();

    if (_thread.joinable())
        _thread.join();

    // Nothing may be left waiting for a camera
    CameraLatch::getInstance().clearGate();

    if (_gate != nullptr)
        _gate->Signal(UINT64_MAX);

    DeferredRelease::Release(_gate);
    DeferredRelease::Release(_reached);

    if (_reachedEvent != nullptr)
        CloseHandle(_reachedEvent);
}

bool CameraGate_Dx12::Hold(ID3D12CommandQueue* queue, uint32_t renderedSeq, float configuredMs)
{
    auto& latch = CameraLatch::getInstance();

    if (!IsInit() || queue == nullptr || renderedSeq == 0 || !latch.liveSource())
        return false;

    latch.noteWanted();

    if (camerawait::Newer(latch.newestSeq(), renderedSeq))
    {
        latch.recordGate(camerawait::Result::Newer, 0.0f, configuredMs < 0.0f, -latch.newestAgeMs());
        return false;
    }

    const float timeoutMs = latch.gateTimeoutMs(configuredMs);

    if (!(timeoutMs > 0.0f))
        return false;

    Job job {};
    job.reached = ++_reachedValue;
    job.target = latch.gateValueAfter(renderedSeq);
    job.renderedSeq = renderedSeq;
    job.timeoutMs = timeoutMs;
    job.automatic = configuredMs < 0.0f;

    queue->Signal(_reached, job.reached);
    queue->Wait(_gate, job.target);

    {
        std::lock_guard<std::mutex> lock(_mutex);
        _jobs.push_back(job);
    }

    _cv.notify_one();
    return true;
}

void CameraGate_Dx12::Finish(const Job& job)
{
    auto& latch = CameraLatch::getInstance();

    // The timeout counts from when the GPU has nothing left to do but wait. A GPU that takes this long to get here has
    // other problems, the queue is let go
    _reached->SetEventOnCompletion(job.reached, _reachedEvent);
    const bool reached = WaitForSingleObject(_reachedEvent, 100) == WAIT_OBJECT_0;

    const float earlyMs = latch.newestAgeMs();
    const bool wasThere = camerawait::Newer(latch.newestSeq(), job.renderedSeq);

    float stalledMs = 0.0f;
    auto result = camerawait::Result::Timeout;

    if (wasThere)
        result = camerawait::Result::Newer;
    else if (reached)
        result = latch.waitGate(job.renderedSeq, job.timeoutMs, stalledMs);

    // Also after the camera has come, in case the queue waits for a count that never comes (a camera that was left
    // out between the rendered one and the newest)
    latch.signalGate(job.target);

    latch.recordGate(result, stalledMs, job.automatic, wasThere ? -earlyMs : stalledMs);
}

void CameraGate_Dx12::Run()
{
    for (;;)
    {
        Job job;

        {
            std::unique_lock<std::mutex> lock(_mutex);
            _cv.wait(lock, [this] { return _stop || !_jobs.empty(); });

            if (_jobs.empty())
                return;

            job = _jobs.front();
            _jobs.pop_front();

            // Shutting down: the queue is let go right away
            if (_stop)
            {
                CameraLatch::getInstance().signalGate(job.target);
                continue;
            }
        }

        Finish(job);
    }
}
