// LatencyFleX 2, ported from Rust to C++ for OptiScaler.
//
// Original: https://github.com/ishitatsuyuki/latencyflex2 (core/), Copyright Tatsuyuki Ishi and the LatencyFleX 2
// contributors, licensed under the Apache License, Version 2.0 (LICENSE in this folder). Changed from the original:
// translated to C++, the C API replaced by these classes and the profiler's JSON output left out. The Vulkan timing
// differs: its queries are reset on the queue and written without synchronization2 on devices that don't enable it, a
// frame's queueing delay is its first submission's wait, and a GPU without idle time between frames counts as
// queueing. Stats collects what the pacing did for a log line. The native D3D11 timing is OptiScaler's.
//
// The pacing, the Reflex translation, the reports and the D3D12 GPU timing work as in the original.

#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <vulkan/vulkan.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

namespace lfx2
{
using SectionId = uint32_t;
using Timestamp = uint64_t; // Nanoseconds
using Interval = uint64_t;

enum class MarkType : uint32_t
{
    Begin,
    End,
};

constexpr SectionId SECTION_SIMULATION = 0;
constexpr SectionId SECTION_RENDER_SUBMIT = 500;
constexpr SectionId SECTION_DRIVER = 800;
constexpr SectionId SECTION_GPU = 1000;

Timestamp timestamp_now();
Timestamp timestamp_from_qpc(uint64_t qpc);
void sleep_until(Timestamp target);

// What the pacing did since the last log line of it (Lfx2Device::log_stats)
struct Stats
{
    std::atomic_uint32_t sleeps = 0;         // Explicit sleeps that prepared a frame
    std::atomic_uint32_t sleeps_skipped = 0; // The frame of the sleep before wasn't started yet
    std::atomic_uint64_t sleep_ns = 0;       // Time those sleeps waited
    std::atomic_uint32_t frames_started = 0; // SIMULATION_START markers
    std::atomic_uint32_t frames_timed = 0;   // Frames the GPU timing ended with submissions
    std::atomic_uint32_t frames_untimed = 0; // Ended without any, or without their begin
    std::atomic_uint32_t submissions = 0;    // Timed submissions, of a frame or not. All of them on D3D12
    std::atomic_uint32_t frame_submissions = 0;
    std::atomic_uint64_t gpu_ns = 0; // The timed frames' GPU duration, GPU active time and queueing delay
    std::atomic_uint64_t gpu_active_ns = 0;
    std::atomic_uint64_t queue_delay_ns = 0;
    std::atomic_uint64_t first_delay_ns = 0; // How long the frames' first and their longest waiting submission waited
    std::atomic_uint64_t max_delay_ns = 0;
    std::atomic_uint64_t gpu_idle_ns = 0; // Time between the timed frames' GPU ends their work didn't fill
    // Retired frames with all their marks: the stages from the simulation's start to the GPU's end
    std::atomic_uint32_t retired = 0;
    std::atomic_uint64_t sim_ns = 0;           // Simulation
    std::atomic_uint64_t sim_to_submit_ns = 0; // Its end to the render submit's start
    std::atomic_uint64_t submit_ns = 0;        // Render submit
    std::atomic_uint64_t submit_to_gpu_ns = 0; // Its start to the GPU's start
    std::atomic_uint64_t gpu_span_ns = 0;      // The GPU's start to its end
    std::atomic_uint64_t total_ns = 0;         // The simulation's start to the GPU's end
    std::atomic_int64_t reference_delay = -1;  // Of the latest prepared frame: the estimates it was paced with
    std::atomic_int64_t error = 0;
    std::atomic_uint64_t predicted_duration = 0;
    std::atomic_uint32_t in_flight = 0;
};

inline Stats stats;
// The CPU time of a CPU/GPU clock calibration, checked against times taken around it: upstream Wine can read it from
// a clock other than QueryPerformanceCounter's
Timestamp checked_calibration(Timestamp reported, Timestamp before, Timestamp after);

// Reflex's GetLatency frame report, times in microseconds
struct FrameReport
{
    uint64_t frame_id;
    uint64_t input_sample_time;
    uint64_t sim_start_time;
    uint64_t sim_end_time;
    uint64_t render_submit_start_time;
    uint64_t render_submit_end_time;
    uint64_t present_start_time;
    uint64_t present_end_time;
    uint64_t driver_start_time;
    uint64_t driver_end_time;
    uint64_t os_render_queue_start_time;
    uint64_t os_render_queue_end_time;
    uint64_t gpu_render_start_time;
    uint64_t gpu_render_end_time;
    uint32_t gpu_active_render_time_us;
    uint32_t gpu_frame_time_us;
};

constexpr size_t REPORT_FRAME_COUNT = 64;

// Timings of a retired frame in nanoseconds, zero where missing
struct RetiredFrame
{
    uint64_t frame_id = 0;
    Timestamp sim_start = 0;
    Timestamp sim_end = 0;
    Timestamp render_submit_start = 0;
    Timestamp render_submit_end = 0;
    Timestamp driver_start = 0;
    Timestamp driver_end = 0;
    Timestamp queue_start = 0;
    Timestamp queue_end = 0;
    Timestamp gpu_start = 0;
    Timestamp gpu_end = 0;
    Interval gpu_active = 0;
};

// Frames as they retire from pacing, joined by the game's frame id with the markers that don't take part in it
class ReportLog
{
  public:
    void record_retired(const RetiredFrame& frame);
    void record_input_sample(uint64_t frame_id, Timestamp ts);
    void record_present_start(uint64_t frame_id, Timestamp ts);
    void record_present_end(uint64_t frame_id, Timestamp ts);
    // The most recent frames, oldest first, returns how many were written
    size_t reports(FrameReport* out, size_t count);

  private:
    struct PresentTimings
    {
        Timestamp input_sample = 0;
        Timestamp present_start = 0;
        Timestamp present_end = 0;
    };

    template <typename F> void update_present(uint64_t frame_id, F update);

    std::mutex mutex;
    // One more than a report holds, for the GPU frame time of the oldest reported one
    std::deque<RetiredFrame> retired;
    std::map<uint64_t, PresentTimings> present;
};

class Context;

class EwmaEstimator
{
  public:
    explicit EwmaEstimator(double alpha) : alpha(alpha) {}

    void update(double v)
    {
        current = (1. - alpha) * current + alpha * v;
        current_weight = (1. - alpha) * current_weight + alpha;
    }

    double get() const { return current_weight == 0. ? 0. : current / current_weight; }

  private:
    double current = 0.;
    double current_weight = 0.;
    double alpha;
};

// A write handle for a frame's marks. The frame retires once every handle is gone.
class Frame
{
  public:
    Frame(std::shared_ptr<Context> context, uint64_t id) : context(std::move(context)), id(id) {}

    void mark(SectionId section, MarkType type, Timestamp timestamp);
    void set_inv_throughput(SectionId section, Interval inv_throughput);
    void set_queueing_delay(SectionId section, Interval queueing_delay);

    // Latency report data, not used for pacing
    void set_app_frame_id(uint64_t frame_id);
    void set_driver_span(Timestamp begin, Timestamp end);
    void set_first_submission(Timestamp ts);
    void set_gpu_active(Interval duration);

  private:
    std::shared_ptr<Context> context;
    uint64_t id;
};

using FramePtr = std::shared_ptr<Frame>;

// Paces frames from the estimates of the retired ones
class Context : public std::enable_shared_from_this<Context>
{
  public:
    explicit Context(std::shared_ptr<ReportLog> report_log = nullptr) : report_log(std::move(report_log)) {}

    // The next frame and the time it should start, not before not_before (the frame rate limit)
    std::pair<FramePtr, Timestamp> prepare_frame(Timestamp not_before);

    // Frames start this much earlier than pacing alone would have them, so they wait that long in the queue. For
    // something that needs a frame's early results (its camera) before the frame ahead of it is presented
    static void set_queue_lead(Interval lead_ns) { queue_lead.store((int64_t) lead_ns, std::memory_order_relaxed); }

  private:
    friend class Frame;

    static inline std::atomic<int64_t> queue_lead = 0;

    struct FrameImpl
    {
        std::weak_ptr<Frame> writer;
        Timestamp predicted_begin = 0;
        int64_t predicted_error_delta = 0;
        std::map<std::pair<SectionId, MarkType>, Timestamp> marks;

        // Overrides
        std::map<SectionId, Interval> inverse_throughput;
        std::map<SectionId, Interval> queueing_delay;

        std::optional<uint64_t> app_frame_id;
        std::optional<std::pair<Timestamp, Timestamp>> driver_span;
        std::optional<Timestamp> first_submission;
        std::optional<Interval> gpu_active;

        std::optional<RetiredFrame> retired() const;
        Timestamp begin_ts() const;
        Timestamp end_ts() const;
        Interval queueing_delay_after(const FrameImpl& reference) const;
        std::map<SectionId, Interval> inverse_throughputs() const;
    };

    std::pair<FramePtr, Timestamp> prepare_frame_locked(Timestamp not_before);
    void update_estimates();
    uint64_t predicted_duration() const;
    template <typename F> void update_frame(uint64_t id, F update);

    std::mutex mutex;
    uint64_t next_frame_id = 0;
    std::map<uint64_t, FrameImpl> frames;
    std::optional<FrameImpl> reference_frame;
    std::optional<int64_t> reference_delay;
    std::map<SectionId, EwmaEstimator> bandwidth_estimator;
    std::shared_ptr<ReportLog> report_log;
};

// Frames of games without markers: made on sleep, taken by the GPU timing as the work is submitted
class ImplicitContext
{
  public:
    std::pair<FramePtr, Timestamp> enqueue(Timestamp not_before);
    // nullptr when there's none, critical: a present needs one, resets if there's none
    FramePtr dequeue(bool critical);
    size_t queued_frames();
    // The swapchain changed
    void reset();
    void clear_queue();

  private:
    std::mutex mutex;
    std::atomic_bool need_reset = false;
    std::shared_ptr<Context> context = std::make_shared<Context>();
    std::deque<FramePtr> frame_queue;
    bool enqueued = false;
};

// Reflex style sleep, sleep mode and markers (VkLatencyMarkerNV values) as LatencyFleX 2 frames.
// Implicit pacing until the first SIMULATION_START marker, LFX2_LATENCY_MARKERS=0 or =1 forces implicit or explicit.
// The frame rate limit counts the presents of a game frame. Frames of games with markers are tracked for the reports
// with low latency off too.
class ReflexContext
{
  public:
    ReflexContext();

    void set_enabled(bool enabled);
    bool is_enabled();
    // The GPU timing takes implicit frames
    bool uses_implicit_frames();
    void set_frame_interval(Interval interval_ns);
    void notify_present();
    void sleep();
    // The frame of RENDERSUBMIT_START or _END, and the other pacing markers, for the GPU timing
    FramePtr set_marker(uint64_t frame_id, uint32_t marker);
    size_t frame_reports(FrameReport* out, size_t count) { return reports->reports(out, count); }

    ImplicitContext& implicit_context() { return implicit; }

  private:
    enum class ModePolicy
    {
        Auto,
        ForceImplicit,
        ForceExplicit,
    };

    struct TrackedFrame
    {
        FramePtr frame;
        uint32_t markers_left;
    };

    Interval update_frame_interval(uint32_t presents);

    ImplicitContext implicit;
    ModePolicy policy;
    std::shared_ptr<ReportLog> reports = std::make_shared<ReportLog>();
    std::atomic_uint32_t presents = 0;

    std::mutex mutex;
    std::shared_ptr<Context> context;
    bool enabled = false;
    FramePtr next_frame;
    std::map<uint64_t, TrackedFrame> frames;
    bool explicit_mode = false;
    Interval min_interval = 0;
    Timestamp limiter_next = 0;
    std::deque<uint32_t> present_counts;
    uint64_t presents_per_frame = 1;
    bool slept = false;
};

// Serializes jobs to a worker thread
template <typename Message> class Worker
{
  public:
    template <typename F> void start(F handler)
    {
        thread = std::thread(
            [this, handler = std::move(handler)]() mutable
            {
                while (true)
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock, [this] { return stopping || !queue.empty(); });

                    if (queue.empty())
                        return;

                    auto message = std::move(queue.front());
                    queue.pop_front();
                    lock.unlock();
                    handler(std::move(message));
                }
            });
    }

    void send(Message message)
    {
        {
            std::scoped_lock lock(mutex);
            queue.push_back(std::move(message));
        }
        cv.notify_one();
    }

    // Handles what's queued, then ends
    void stop()
    {
        {
            std::scoped_lock lock(mutex);
            stopping = true;
        }
        cv.notify_one();

        if (thread.joinable())
            thread.join();
    }

    ~Worker() { stop(); }

  private:
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Message> queue;
    bool stopping = false;
};

// GPU timing of the frames' work on D3D12: a timestamp before the frame's first submission and after each one
struct Dx12SubmitAux
{
    ID3D12GraphicsCommandList* execute_before = nullptr; // Referenced, released by the caller
    ID3D12GraphicsCommandList* execute_after = nullptr;
    ID3D12Fence* signal_fence = nullptr;
    uint64_t signal_fence_value = 0;
};

class Dx12Context
{
  public:
    static std::unique_ptr<Dx12Context> create(ID3D12Device* device);
    ~Dx12Context();

    // Execute [execute_before, the lists, execute_after] and signal the fence after, in the order they were handed out
    Dx12SubmitAux before_submit(ID3D12CommandQueue* queue);
    void begin_frame(const FramePtr& frame);
    void end_frame(const FramePtr& frame);

  private:
    // Queues finish their work in any order. With a shared fence a later value signalled by one queue would free an
    // allocator that another queue still uses.
    struct Queue
    {
        ID3D12GraphicsCommandList* timestamp_command_list[2] {};
        ID3D12QueryHeap* query_heap = nullptr;
        ID3D12Fence* fence = nullptr;
        uint64_t fence_value = 1;

        void release();
    };

    struct Query
    {
        ID3D12Resource* buffer; // Kept mapped, in buffers
        uint32_t index;
    };

    struct FenceWait
    {
        Timestamp submission_ts;
        ID3D12Fence* fence;
        uint64_t value;
        ID3D12CommandQueue* queue;
        ID3D12CommandAllocator* allocator;
        std::optional<Query> begin_ts;
        Query end_ts;
    };

    struct BeginFrame
    {
        std::weak_ptr<Frame> frame;
    };

    struct EndFrame
    {
        FramePtr frame;
    };

    using Message = std::variant<BeginFrame, FenceWait, EndFrame>;

    struct Tracker
    {
        std::weak_ptr<Frame> frame;
        std::optional<Timestamp> end_ts;
        Interval duration = 0;
        std::optional<Interval> queuing_delay;
        std::optional<std::pair<Timestamp, Timestamp>> submissions;
    };

    Dx12Context() = default;
    bool init(ID3D12Device* device);
    Queue* get_queue(ID3D12CommandQueue* queue);
    bool get_query(Query& query);
    ID3D12CommandAllocator* get_allocator();
    bool build_timestamp_list(const Queue& queue, uint32_t index, ID3D12CommandAllocator* allocator,
                              const Query& query);
    void handle(Message& message);
    void process_fence_wait(FenceWait& job);
    void process_end_frame(const FramePtr& frame);

    std::mutex mutex;
    ID3D12Device4* device = nullptr;
    std::unordered_map<ID3D12CommandQueue*, Queue> queues; // Not referenced
    std::vector<ID3D12CommandAllocator*> command_allocators;
    std::vector<ID3D12Resource*> buffers;
    std::vector<Query> query_staging;
    std::weak_ptr<Frame> current_frame;
    bool has_current_frame = false;
    bool current_frame_begun = false;

    // Worker thread only
    HANDLE event = nullptr;
    std::optional<Tracker> tracker;
    Timestamp last_finish = 0;

    Worker<Message> worker; // Last, stops first
};

// GPU timing of the frames' work on native D3D11: a timestamp before the frame's first command and one at its present.
// Everything on the thread that uses the immediate context.
class Dx11Context
{
  public:
    // The kernel's GPU clock is there, D3D11 has no calibration for its timestamps
    static bool supported();
    static std::unique_ptr<Dx11Context> create(ID3D11Device* device);
    ~Dx11Context();

    ID3D11DeviceContext* immediate_context() const { return immediate.Get(); }

    void begin_frame(const FramePtr& frame);
    void end_frame(const FramePtr& frame);
    // The frame's present returned
    void end_present();
    // Takes the times of the frames the GPU finished, never waits
    void poll();

  private:
    struct Timing
    {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        Microsoft::WRL::ComPtr<ID3D11Query> begin;
        Microsoft::WRL::ComPtr<ID3D11Query> end;
        Timestamp submission_ts = 0;
        FramePtr frame;
    };

    Dx11Context() = default;
    bool init(ID3D11Device* device);
    bool complete(const Timing& timing, uint64_t begin, uint64_t end, uint64_t frequency);

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate;
    uint32_t adapter = 0; // D3DKMT_HANDLE
    std::array<Timing, 8> timings;
    uint64_t oldest = 0; // Up to newest wait for the GPU, newest is the open one
    uint64_t newest = 0;
    bool open = false;
    Timestamp last_finish = 0;
    FramePtr presented; // In its present, whose first command was at render_begin
    Timestamp render_begin = 0;
};

// GPU timing of the frames' work on Vulkan: a timestamp around each submission
struct VulkanSubmitAux
{
    VkCommandBuffer submit_before = VK_NULL_HANDLE;
    VkCommandBuffer submit_after = VK_NULL_HANDLE;
    VkSemaphore signal_sem = VK_NULL_HANDLE;
    uint64_t signal_sem_value = 0;
};

class VulkanContext
{
  public:
    // The device needs timeline semaphores and calibrated timestamps enabled, the queue family graphics or compute
    // with timestamps. synchronization2: the feature is enabled, the timestamps are written with it then.
    static std::unique_ptr<VulkanContext> create(PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                                                 VkInstance instance, VkPhysicalDevice physical_device, VkDevice device,
                                                 uint32_t queue_family_index, bool synchronization2);
    ~VulkanContext();

    // Submit submit_before first and submit_after last, signal the semaphore after, in the order they were handed out
    std::optional<VulkanSubmitAux> before_submit();
    void begin_frame(const FramePtr& frame);
    void end_frame(const FramePtr& frame);

  private:
    struct Query
    {
        VkQueryPool pool;
        uint32_t index;
    };

    struct Submission
    {
        Query queries[2];
        VkCommandBuffer command_buffers[2];
        uint64_t seq;
        Timestamp submission_ts;
    };

    struct BeginFrame
    {
        std::weak_ptr<Frame> frame;
    };

    struct EndFrame
    {
        FramePtr frame;
    };

    using Message = std::variant<BeginFrame, Submission, EndFrame>;

    struct Tracker
    {
        std::weak_ptr<Frame> frame;
        std::optional<Timestamp> begin_ts;
        std::optional<Timestamp> end_ts;
        Interval duration = 0;
        std::optional<Interval> queuing_delay;
        std::optional<Timestamp> first_submission;
        Interval gpu_active = 0;
        Interval first_delay = 0;
        Interval max_delay = 0;
    };

    struct Functions
    {
        PFN_vkCreateQueryPool CreateQueryPool;
        PFN_vkDestroyQueryPool DestroyQueryPool;
        PFN_vkCmdResetQueryPool CmdResetQueryPool;
        PFN_vkGetQueryPoolResults GetQueryPoolResults;
        PFN_vkCreateCommandPool CreateCommandPool;
        PFN_vkDestroyCommandPool DestroyCommandPool;
        PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
        PFN_vkFreeCommandBuffers FreeCommandBuffers;
        PFN_vkBeginCommandBuffer BeginCommandBuffer;
        PFN_vkEndCommandBuffer EndCommandBuffer;
        PFN_vkCmdWriteTimestamp2 CmdWriteTimestamp2; // With synchronization2, CmdWriteTimestamp without
        PFN_vkCmdWriteTimestamp CmdWriteTimestamp;
        PFN_vkCreateSemaphore CreateSemaphore;
        PFN_vkDestroySemaphore DestroySemaphore;
        PFN_vkWaitSemaphores WaitSemaphores;
        PFN_vkGetCalibratedTimestampsEXT GetCalibratedTimestamps;
    };

    VulkanContext() = default;
    bool get_query(Query& query);
    bool get_command_buffer(VkCommandBuffer& buffer);
    // The submission's CPU time and its GPU begin and end
    bool complete(Submission& submission, Timestamp& begin_ts, Timestamp& end_ts);
    void handle(Message& message);

    Functions vk {};
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceLimits limits {};
    uint32_t timestamp_valid_bits = 64;

    std::mutex mutex;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> command_buffers;
    std::vector<VkQueryPool> query_pools; // All of them, to destroy
    std::vector<Query> free_queries;
    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t seq = 1;

    // Worker thread only
    std::optional<Tracker> tracker;
    Timestamp last_finish = 0;
    Timestamp last_frame_end = 0; // GPU end of the frame before

    Worker<Message> worker; // Last, stops first
};
} // namespace lfx2
