// LatencyFleX 2 D3D12 GPU timing, ported from Rust (core/src/dx12/). See lfx2.h for the license.

#include "pch.h"
#include "lfx2.h"

namespace lfx2
{
namespace
{
template <typename T> void release(T*& object)
{
    if (object != nullptr)
        object->Release();

    object = nullptr;
}

bool same_frame(const std::weak_ptr<Frame>& a, const FramePtr& b) { return !a.owner_before(b) && !b.owner_before(a); }
} // namespace

std::unique_ptr<Dx12Context> Dx12Context::create(ID3D12Device* device)
{
    std::unique_ptr<Dx12Context> context(new Dx12Context());

    if (!context->init(device))
        return nullptr;

    return context;
}

bool Dx12Context::init(ID3D12Device* base_device)
{
    if (FAILED(base_device->QueryInterface(IID_PPV_ARGS(&device))))
    {
        LOG_ERROR("LFX2: Needs ID3D12Device4");
        return false;
    }

    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (event == nullptr)
        return false;

    worker.start([this](Message message) { handle(message); });
    return true;
}

Dx12Context::~Dx12Context()
{
    // Waits for the submissions handed out, their lists and allocators are done with then
    worker.stop();

    for (auto& [_, queue] : queues)
        queue.release();

    for (auto allocator : command_allocators)
        allocator->Release();

    for (auto buffer : buffers)
        buffer->Release();

    release(device);

    if (event != nullptr)
        CloseHandle(event);
}

void Dx12Context::Queue::release()
{
    for (auto& list : timestamp_command_list)
        lfx2::release(list);

    lfx2::release(query_heap);
    lfx2::release(fence);
}

Dx12Context::Queue* Dx12Context::get_queue(ID3D12CommandQueue* queue)
{
    if (auto it = queues.find(queue); it != queues.end())
        return &it->second;

    Queue created;
    D3D12_QUERY_HEAP_DESC heap_desc { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };

    bool success = SUCCEEDED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&created.query_heap))) &&
                   SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&created.fence)));

    for (auto& list : created.timestamp_command_list)
    {
        success = success && SUCCEEDED(device->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                  D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&list)));
    }

    if (!success)
    {
        created.release();
        return nullptr;
    }

    return &queues.emplace(queue, created).first->second;
}

bool Dx12Context::get_query(Query& query)
{
    if (query_staging.empty())
    {
        constexpr uint32_t count = 16;

        D3D12_RESOURCE_DESC desc {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = count * sizeof(uint64_t);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_READBACK;

        ID3D12Resource* buffer = nullptr;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&buffer))))
            return false;

        // Kept mapped, reads map it again
        void* mapped = nullptr;
        buffer->Map(0, nullptr, &mapped);

        buffers.push_back(buffer);

        for (uint32_t i = 0; i < count; i++)
            query_staging.push_back({ buffer, i });
    }

    query = query_staging.back();
    query_staging.pop_back();
    return true;
}

ID3D12CommandAllocator* Dx12Context::get_allocator()
{
    if (!command_allocators.empty())
    {
        auto allocator = command_allocators.back();
        command_allocators.pop_back();
        return allocator;
    }

    ID3D12CommandAllocator* allocator = nullptr;

    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
        return nullptr;

    return allocator;
}

bool Dx12Context::build_timestamp_list(const Queue& queue, uint32_t index, ID3D12CommandAllocator* allocator,
                                       const Query& query)
{
    auto list = queue.timestamp_command_list[index];

    if (FAILED(list->Reset(allocator, nullptr)))
        return false;

    list->EndQuery(queue.query_heap, D3D12_QUERY_TYPE_TIMESTAMP, index);
    list->ResolveQueryData(queue.query_heap, D3D12_QUERY_TYPE_TIMESTAMP, index, 1, query.buffer,
                           query.index * sizeof(uint64_t));
    return SUCCEEDED(list->Close());
}

Dx12SubmitAux Dx12Context::before_submit(ID3D12CommandQueue* queue)
{
    std::scoped_lock lock(mutex);
    stats.submissions++;

    if (!has_current_frame)
        return {};

    stats.frame_submissions++;

    auto timing = get_queue(queue);

    if (timing == nullptr)
        return {};

    auto allocator = get_allocator();

    if (allocator == nullptr)
        return {};

    std::optional<Query> begin_query;
    Query end_query;

    if (!current_frame_begun)
    {
        Query query;

        if (!get_query(query) || !build_timestamp_list(*timing, 0, allocator, query))
        {
            command_allocators.push_back(allocator);
            return {};
        }

        begin_query = query;
        current_frame_begun = true;
    }

    if (!get_query(end_query) || !build_timestamp_list(*timing, 1, allocator, end_query))
    {
        // The frame's begin timestamp is lost then, as its end would be
        if (begin_query)
            query_staging.push_back(*begin_query);

        command_allocators.push_back(allocator);
        return {};
    }

    auto value = timing->fence_value++;

    queue->AddRef();
    worker.send(FenceWait { timestamp_now(), timing->fence, value, queue, allocator, begin_query, end_query });

    Dx12SubmitAux aux;

    if (begin_query)
    {
        aux.execute_before = timing->timestamp_command_list[0];
        aux.execute_before->AddRef();
    }

    aux.execute_after = timing->timestamp_command_list[1];
    aux.execute_after->AddRef();
    aux.signal_fence = timing->fence;
    aux.signal_fence->AddRef();
    aux.signal_fence_value = value;
    return aux;
}

void Dx12Context::begin_frame(const FramePtr& frame)
{
    frame->mark(SECTION_DRIVER, MarkType::Begin, timestamp_now());

    std::scoped_lock lock(mutex);
    current_frame = frame;
    has_current_frame = true;
    current_frame_begun = false;
    worker.send(BeginFrame { frame });
}

void Dx12Context::end_frame(const FramePtr& frame)
{
    {
        std::scoped_lock lock(mutex);
        current_frame.reset();
        has_current_frame = false;
        worker.send(EndFrame { frame });
    }

    frame->mark(SECTION_DRIVER, MarkType::End, timestamp_now());
}

void Dx12Context::handle(Message& message)
{
    if (auto begin = std::get_if<BeginFrame>(&message))
    {
        tracker = Tracker { begin->frame };
    }
    else if (auto wait = std::get_if<FenceWait>(&message))
    {
        process_fence_wait(*wait);
        wait->queue->Release();
    }
    else if (auto end = std::get_if<EndFrame>(&message))
    {
        process_end_frame(end->frame);
    }
}

void Dx12Context::process_fence_wait(FenceWait& job)
{
    auto give_back = [&]
    {
        std::scoped_lock lock(mutex);
        command_allocators.push_back(job.allocator);

        if (job.begin_ts)
            query_staging.push_back(*job.begin_ts);

        query_staging.push_back(job.end_ts);
    };

    if (FAILED(job.fence->SetEventOnCompletion(job.value, event)) ||
        WaitForSingleObject(event, INFINITE) != WAIT_OBJECT_0)
    {
        give_back();
        return;
    }

    job.allocator->Reset();

    uint64_t gpu_calibration = 0;
    uint64_t cpu_qpc = 0;
    uint64_t frequency = 0;
    auto before = timestamp_now();
    auto calibrated = SUCCEEDED(job.queue->GetClockCalibration(&gpu_calibration, &cpu_qpc));
    auto after = timestamp_now();

    if (!calibrated || FAILED(job.queue->GetTimestampFrequency(&frequency)) || frequency == 0)
    {
        give_back();
        return;
    }

    auto cpu_calibration = checked_calibration(timestamp_from_qpc(cpu_qpc), before, after);

    auto read = [&](const Query& query) -> Timestamp
    {
        void* base = nullptr;
        uint64_t gpu_ts = 0;
        D3D12_RANGE range { query.index * sizeof(uint64_t), (query.index + 1) * sizeof(uint64_t) };

        if (SUCCEEDED(query.buffer->Map(0, &range, &base)))
        {
            gpu_ts = static_cast<const uint64_t*>(base)[query.index];
            D3D12_RANGE written {};
            query.buffer->Unmap(0, &written);
        }

        auto gpu_delta = (int64_t) gpu_ts - (int64_t) gpu_calibration;
        return (Timestamp) ((int64_t) cpu_calibration + gpu_delta * 1'000'000'000 / (int64_t) frequency);
    };

    // The game may mismatch its calls, that's skipped
    if (job.begin_ts)
    {
        auto begin = read(*job.begin_ts);

        if (tracker)
        {
            tracker->queuing_delay = begin > job.submission_ts ? begin - job.submission_ts : 0;

            if (auto frame = tracker->frame.lock())
                frame->mark(SECTION_GPU, MarkType::Begin, begin);
        }
    }

    auto end_ts = read(job.end_ts);

    if (tracker)
    {
        if (tracker->submissions)
            tracker->submissions->second = job.submission_ts;
        else
            tracker->submissions = std::pair { job.submission_ts, job.submission_ts };

        tracker->end_ts = end_ts;
        auto from = std::max(last_finish, job.submission_ts);
        // GPU time the submissions took from when they could start, with the GPU's work of other queues (frame
        // generation) in between: the frame rate the GPU can actually sustain
        tracker->duration += end_ts > from ? end_ts - from : 0;
    }

    last_finish = std::max(last_finish, end_ts);
    give_back();
}

void Dx12Context::process_end_frame(const FramePtr& frame)
{
    if (!tracker || !same_frame(tracker->frame, frame))
    {
        tracker.reset();
        stats.frames_untimed++;
        LOG_DEBUG("LFX2: Frame ended without a matching begin");
        return;
    }

    if (tracker->end_ts)
    {
        frame->mark(SECTION_GPU, MarkType::End, *tracker->end_ts);
        frame->set_inv_throughput(SECTION_GPU, tracker->duration);

        stats.frames_timed++;
        stats.gpu_ns += tracker->duration;
        stats.queue_delay_ns += tracker->queuing_delay.value_or(0);
    }
    else
    {
        stats.frames_untimed++;
    }

    if (tracker->queuing_delay)
        frame->set_queueing_delay(SECTION_DRIVER, *tracker->queuing_delay);

    // D3D12 submissions are the closest to the time spent in the driver
    if (tracker->submissions)
    {
        frame->set_driver_span(tracker->submissions->first, tracker->submissions->second);
        frame->set_first_submission(tracker->submissions->first);
    }

    tracker.reset();
}
} // namespace lfx2
