// LatencyFleX 2 GPU timing for native D3D11, OptiScaler's own addition. See lfx2.h for the license.

#include "pch.h"
#include "lfx2.h"

#include <d3dkmthk.h>

namespace lfx2
{
namespace
{
// Not on every Wine version, so not linked
template <typename T> T gdi32_function(const char* name)
{
    auto gdi32 = GetModuleHandleW(L"gdi32.dll");
    return gdi32 != nullptr ? (T) GetProcAddress(gdi32, name) : nullptr;
}

auto open_adapter() { return gdi32_function<decltype(&D3DKMTOpenAdapterFromLuid)>("D3DKMTOpenAdapterFromLuid"); }
auto close_adapter() { return gdi32_function<decltype(&D3DKMTCloseAdapter)>("D3DKMTCloseAdapter"); }
auto query_clock() { return gdi32_function<decltype(&D3DKMTQueryClockCalibration)>("D3DKMTQueryClockCalibration"); }
} // namespace

bool Dx11Context::supported()
{
    static const bool result = open_adapter() != nullptr && close_adapter() != nullptr && query_clock() != nullptr;
    return result;
}

std::unique_ptr<Dx11Context> Dx11Context::create(ID3D11Device* device)
{
    std::unique_ptr<Dx11Context> context(new Dx11Context());

    if (!supported() || !context->init(device))
        return nullptr;

    return context;
}

bool Dx11Context::init(ID3D11Device* device)
{
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter> dxgi_adapter;
    DXGI_ADAPTER_DESC desc {};

    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) || FAILED(dxgi_device->GetAdapter(&dxgi_adapter)) ||
        FAILED(dxgi_adapter->GetDesc(&desc)))
    {
        return false;
    }

    D3DKMT_OPENADAPTERFROMLUID open {};
    open.AdapterLuid = desc.AdapterLuid;

    if (open_adapter()(&open) != 0)
        return false;

    adapter = open.hAdapter;
    device->GetImmediateContext(&immediate);

    D3D11_QUERY_DESC disjoint { D3D11_QUERY_TIMESTAMP_DISJOINT };
    D3D11_QUERY_DESC timestamp { D3D11_QUERY_TIMESTAMP };

    for (auto& timing : timings)
    {
        if (FAILED(device->CreateQuery(&disjoint, &timing.disjoint)) ||
            FAILED(device->CreateQuery(&timestamp, &timing.begin)) ||
            FAILED(device->CreateQuery(&timestamp, &timing.end)))
        {
            return false;
        }
    }

    return immediate != nullptr;
}

Dx11Context::~Dx11Context()
{
    if (adapter != 0)
    {
        D3DKMT_CLOSEADAPTER close { adapter };
        close_adapter()(&close);
    }
}

void Dx11Context::begin_frame(const FramePtr& frame)
{
    auto now = timestamp_now();
    frame->mark(SECTION_DRIVER, MarkType::Begin, now);
    render_begin = now;
    poll();

    // The GPU is that many frames behind, this one goes without its times
    if (newest - oldest >= timings.size())
        return;

    auto& timing = timings[newest % timings.size()];
    timing.submission_ts = timestamp_now();
    immediate->Begin(timing.disjoint.Get());
    immediate->End(timing.begin.Get());
    // D3D11 doesn't tell when it submits. Submitted now, the time until the GPU gets to it is the queueing delay.
    immediate->Flush();
    open = true;
}

void Dx11Context::end_frame(const FramePtr& frame)
{
    auto now = timestamp_now();
    frame->mark(SECTION_DRIVER, MarkType::End, now);
    presented = frame;

    if (!open)
    {
        stats.frames_untimed++;
        return;
    }

    auto& timing = timings[newest++ % timings.size()];
    immediate->End(timing.end.Get());
    immediate->End(timing.disjoint.Get());
    timing.frame = frame;
    open = false;

    frame->set_driver_span(timing.submission_ts, now);
    frame->set_first_submission(timing.submission_ts);
}

void Dx11Context::end_present()
{
    if (presented == nullptr)
        return;

    // A present that blocks (frame generation's pacing, V-Sync, a full queue) keeps the render thread from the next
    // frame. Without that time the frames would start faster than they can be shown and pile up in front of it.
    presented->set_inv_throughput(SECTION_DRIVER, timestamp_now() - render_begin);
    presented.reset();
    poll();
}

void Dx11Context::poll()
{
    for (; oldest != newest; oldest++)
    {
        auto& timing = timings[oldest % timings.size()];

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint {};
        uint64_t begin = 0;
        uint64_t end = 0;

        auto read = [this](ID3D11Query* query, auto& data)
        { return immediate->GetData(query, &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH); };

        auto result = read(timing.disjoint.Get(), disjoint);

        if (result == S_OK)
            result = read(timing.begin.Get(), begin);

        if (result == S_OK)
            result = read(timing.end.Get(), end);

        // The GPU isn't done with it yet
        if (result == S_FALSE)
            return;

        if (result != S_OK || disjoint.Disjoint || disjoint.Frequency == 0 ||
            !complete(timing, begin, end, disjoint.Frequency))
        {
            stats.frames_untimed++;
        }

        // Retires the frame
        timing.frame.reset();
    }
}

bool Dx11Context::complete(const Timing& timing, uint64_t begin, uint64_t end, uint64_t frequency)
{
    // The clocks drift apart within seconds, calibrated for every frame. All engines of the GPU have the same clock.
    D3DKMT_QUERYCLOCKCALIBRATION clock {};
    clock.hAdapter = adapter;

    auto before = timestamp_now();
    auto status = query_clock()(&clock);
    auto after = timestamp_now();

    if (status != 0)
        return false;

    auto cpu = checked_calibration(timestamp_from_qpc(clock.ClockData.CpuClockCounter), before, after);

    auto to_cpu = [&](uint64_t gpu)
    {
        auto delta = (int64_t) gpu - (int64_t) clock.ClockData.GpuClockCounter;
        return (Timestamp) ((int64_t) cpu + (int64_t) ((double) delta * 1e9 / (double) frequency));
    };

    auto begin_ts = to_cpu(begin);
    auto end_ts = to_cpu(end);

    // D3D11's timestamps don't have to be from the calibrated clock. Work can't start before it's submitted and is done
    // by now, times that say otherwise would pace the game wrong.
    constexpr Timestamp SLACK = 500'000;

    if (begin_ts + SLACK < timing.submission_ts || end_ts > after + SLACK || end_ts < begin_ts)
    {
        static std::once_flag warn;
        std::call_once(warn,
                       [&]
                       {
                           LOG_WARN("LFX2: D3D11 timestamps don't fit the GPU's clock, begin {} us after the "
                                    "submission, end {} us before now, frequency {} (clock {})",
                                    ((int64_t) begin_ts - (int64_t) timing.submission_ts) / 1000,
                                    ((int64_t) after - (int64_t) end_ts) / 1000, frequency,
                                    (uint64_t) clock.ClockData.GpuFrequency);
                       });
        return false;
    }

    auto delay = begin_ts > timing.submission_ts ? begin_ts - timing.submission_ts : 0;
    // From when the GPU could start with it, like the D3D12 timing. Its idle time inside the frame can't be seen.
    auto from = std::max(last_finish, timing.submission_ts);
    auto duration = end_ts > from ? end_ts - from : 0;

    timing.frame->mark(SECTION_GPU, MarkType::Begin, begin_ts);
    timing.frame->mark(SECTION_GPU, MarkType::End, end_ts);
    timing.frame->set_inv_throughput(SECTION_GPU, duration);
    timing.frame->set_queueing_delay(SECTION_DRIVER, delay);

    stats.frames_timed++;
    stats.gpu_ns += duration;
    stats.queue_delay_ns += delay;

    if (last_finish != 0 && begin_ts > last_finish)
        stats.gpu_idle_ns += begin_ts - last_finish;

    last_finish = std::max(last_finish, end_ts);
    return true;
}
} // namespace lfx2
