// LatencyFleX 2 core, ported from Rust (core/src/lib.rs, reflex.rs, report.rs, time/). See lfx2.h for the license.

#include "pch.h"
#include "lfx2.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

namespace lfx2
{
// Time

Timestamp timestamp_from_qpc(uint64_t qpc)
{
    static const uint64_t qpf = []
    {
        LARGE_INTEGER frequency {};
        QueryPerformanceFrequency(&frequency);
        return (uint64_t) frequency.QuadPart;
    }();

    constexpr uint64_t denom = 1'000'000'000;
    return qpc / qpf * denom + qpc % qpf * denom / qpf;
}

Timestamp timestamp_now()
{
    LARGE_INTEGER counter {};
    QueryPerformanceCounter(&counter);
    return timestamp_from_qpc((uint64_t) counter.QuadPart);
}

namespace
{
using PFN_NtDelayExecution = LONG(NTAPI*)(BOOLEAN, const LARGE_INTEGER*);

// Wine's waitable timers are coarser than its NtDelayExecution
PFN_NtDelayExecution nt_delay_execution()
{
    static const PFN_NtDelayExecution delay = []() -> PFN_NtDelayExecution
    {
        auto ntdll = GetModuleHandleW(L"ntdll.dll");

        if (ntdll == nullptr || GetProcAddress(ntdll, "wine_get_version") == nullptr)
            return nullptr;

        return (PFN_NtDelayExecution) GetProcAddress(ntdll, "NtDelayExecution");
    }();

    return delay;
}

struct WaitableTimer
{
    HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ~WaitableTimer()
    {
        if (handle != nullptr)
            CloseHandle(handle);
    }
};
} // namespace

void sleep_until(Timestamp target)
{
    constexpr uint64_t MIN_SPIN_PERIOD = 500'000;
    auto now = timestamp_now();

    while (now + MIN_SPIN_PERIOD < target)
    {
        // Relative, in 100ns units
        LARGE_INTEGER duration {};
        duration.QuadPart = -(((int64_t) (target - now - MIN_SPIN_PERIOD) + 99) / 100);

        if (auto delay = nt_delay_execution())
        {
            delay(FALSE, &duration);
        }
        else
        {
            thread_local WaitableTimer timer;

            if (timer.handle == nullptr || !SetWaitableTimer(timer.handle, &duration, 0, nullptr, nullptr, FALSE))
                break;

            WaitForSingleObject(timer.handle, INFINITE);
        }

        now = timestamp_now();
    }

    while (now < target)
    {
        YieldProcessor();
        now = timestamp_now();
    }
}

Timestamp checked_calibration(Timestamp reported, Timestamp before, Timestamp after)
{
    constexpr Timestamp SLACK = 1'000'000;

    if (reported + SLACK >= before && reported <= after + SLACK)
        return reported;

    static std::once_flag warn;
    std::call_once(warn,
                   [&]
                   {
                       auto off = reported > before ? reported - before : before - reported;
                       LOG_WARN("LFX2: Clock calibration is off by {}us, using local timestamps instead", off / 1000);
                   });

    return before + (after - before) / 2;
}

// Reports

namespace
{
constexpr size_t MAX_PENDING_PRESENTS = 256;

uint64_t us(Timestamp ns) { return ns / 1000; }

uint32_t us32(Timestamp ns) { return (uint32_t) std::min<uint64_t>(us(ns), std::numeric_limits<uint32_t>::max()); }
} // namespace

void ReportLog::record_retired(const RetiredFrame& frame)
{
    std::scoped_lock lock(mutex);

    if (!retired.empty() && retired.back().frame_id >= frame.frame_id)
    {
        // One frame that retires late isn't worth the history, it takes REPORT_FRAME_COUNT frames to come back
        if (retired.back().frame_id - frame.frame_id < REPORT_FRAME_COUNT)
            return;

        // A restarted frame id sequence starts a new one
        retired.clear();
        present.clear();
    }

    if (retired.size() > REPORT_FRAME_COUNT)
        retired.pop_front();

    retired.push_back(frame);

    if (frame.sim_start != 0 && frame.sim_end >= frame.sim_start && frame.render_submit_start >= frame.sim_end &&
        frame.render_submit_end >= frame.render_submit_start && frame.gpu_start >= frame.render_submit_start &&
        frame.gpu_end >= frame.gpu_start)
    {
        stats.retired++;
        stats.sim_ns += frame.sim_end - frame.sim_start;
        stats.sim_to_submit_ns += frame.render_submit_start - frame.sim_end;
        stats.submit_ns += frame.render_submit_end - frame.render_submit_start;
        stats.submit_to_gpu_ns += frame.gpu_start - frame.render_submit_start;
        stats.gpu_span_ns += frame.gpu_end - frame.gpu_start;
        stats.total_ns += frame.gpu_end - frame.sim_start;
    }
}

template <typename F> void ReportLog::update_present(uint64_t frame_id, F update)
{
    std::scoped_lock lock(mutex);
    update(present[frame_id]);

    while (present.size() > MAX_PENDING_PRESENTS)
        present.erase(present.begin());
}

void ReportLog::record_input_sample(uint64_t frame_id, Timestamp ts)
{
    update_present(frame_id, [ts](PresentTimings& p) { p.input_sample = ts; });
}

// Frame generation's own markers repeat a frame's id later, its first times are the game's present
void ReportLog::record_present_start(uint64_t frame_id, Timestamp ts)
{
    update_present(frame_id,
                   [ts](PresentTimings& p) { p.present_start = p.present_start == 0 ? ts : p.present_start; });
}

void ReportLog::record_present_end(uint64_t frame_id, Timestamp ts)
{
    update_present(frame_id, [ts](PresentTimings& p) { p.present_end = p.present_end == 0 ? ts : p.present_end; });
}

size_t ReportLog::reports(FrameReport* out, size_t count)
{
    std::scoped_lock lock(mutex);

    size_t written = std::min(count, retired.empty() ? 0 : retired.size() - 1);
    size_t first = retired.size() - written;

    for (size_t i = 0; i < written; i++)
    {
        const auto& prev = retired[first + i - 1];
        const auto& frame = retired[first + i];

        PresentTimings timings {};
        if (auto it = present.find(frame.frame_id); it != present.end())
            timings = it->second;

        Timestamp gpu_frame_time = 0;
        if (frame.gpu_end != 0 && prev.gpu_end != 0 && frame.gpu_end > prev.gpu_end)
            gpu_frame_time = frame.gpu_end - prev.gpu_end;

        out[i] = FrameReport {
            .frame_id = frame.frame_id,
            .input_sample_time = us(timings.input_sample),
            .sim_start_time = us(frame.sim_start),
            .sim_end_time = us(frame.sim_end),
            .render_submit_start_time = us(frame.render_submit_start),
            .render_submit_end_time = us(frame.render_submit_end),
            .present_start_time = us(timings.present_start),
            .present_end_time = us(timings.present_end),
            .driver_start_time = us(frame.driver_start),
            .driver_end_time = us(frame.driver_end),
            .os_render_queue_start_time = us(frame.queue_start),
            .os_render_queue_end_time = us(frame.queue_end),
            .gpu_render_start_time = us(frame.gpu_start),
            .gpu_render_end_time = us(frame.gpu_end),
            .gpu_active_render_time_us = us32(frame.gpu_active),
            .gpu_frame_time_us = us32(gpu_frame_time),
        };
    }

    return written;
}

// Frames

template <typename F> void Context::update_frame(uint64_t id, F update)
{
    std::scoped_lock lock(mutex);

    // A frame retires only once its handles are gone
    if (auto it = frames.find(id); it != frames.end())
        update(it->second);
}

void Frame::mark(SectionId section, MarkType type, Timestamp timestamp)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.marks[{ section, type }] = timestamp; });
}

void Frame::set_inv_throughput(SectionId section, Interval inv_throughput)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.inverse_throughput[section] = inv_throughput; });
}

void Frame::set_queueing_delay(SectionId section, Interval queueing_delay)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.queueing_delay[section] = queueing_delay; });
}

void Frame::set_app_frame_id(uint64_t frame_id)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.app_frame_id = frame_id; });
}

void Frame::set_driver_span(Timestamp begin, Timestamp end)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.driver_span = std::pair { begin, end }; });
}

void Frame::set_first_submission(Timestamp ts)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.first_submission = ts; });
}

void Frame::set_gpu_active(Interval duration)
{
    context->update_frame(id, [&](Context::FrameImpl& f) { f.gpu_active = duration; });
}

std::optional<RetiredFrame> Context::FrameImpl::retired() const
{
    if (!app_frame_id)
        return std::nullopt;

    auto mark = [this](SectionId section, MarkType type) -> Timestamp
    {
        auto it = marks.find({ section, type });
        return it != marks.end() ? it->second : 0;
    };

    auto gpu_start = mark(SECTION_GPU, MarkType::Begin);
    auto gpu_end = mark(SECTION_GPU, MarkType::End);
    auto driver =
        driver_span.value_or(std::pair { mark(SECTION_DRIVER, MarkType::Begin), mark(SECTION_DRIVER, MarkType::End) });
    auto queue_start = first_submission.value_or(0);

    RetiredFrame frame;
    frame.frame_id = *app_frame_id;
    frame.sim_start = mark(SECTION_SIMULATION, MarkType::Begin);
    frame.sim_end = mark(SECTION_SIMULATION, MarkType::End);
    frame.render_submit_start = mark(SECTION_RENDER_SUBMIT, MarkType::Begin);
    frame.render_submit_end = mark(SECTION_RENDER_SUBMIT, MarkType::End);
    frame.driver_start = driver.first;
    frame.driver_end = driver.second;
    frame.queue_start = queue_start;
    frame.queue_end = queue_start != 0 ? std::max(gpu_start, queue_start) : 0;
    frame.gpu_start = gpu_start;
    frame.gpu_end = gpu_end;
    frame.gpu_active = gpu_active.value_or(gpu_end > gpu_start ? gpu_end - gpu_start : 0);
    return frame;
}

namespace
{
template <typename Marks> std::vector<std::pair<SectionId, Timestamp>> marks_of_type(const Marks& marks, MarkType type)
{
    std::vector<std::pair<SectionId, Timestamp>> result;

    for (const auto& [key, timestamp] : marks)
    {
        if (key.second == type)
            result.emplace_back(key.first, timestamp);
    }

    return result;
}

uint64_t saturating_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }
} // namespace

Interval Context::FrameImpl::queueing_delay_after(const FrameImpl& reference) const
{
    auto ends = marks_of_type(marks, MarkType::End);
    auto last_ends = marks_of_type(reference.marks, MarkType::End);
    Interval total = 0;

    for (auto [section, handoff_time] : ends)
    {
        if (auto it = queueing_delay.find(section); it != queueing_delay.end())
        {
            total += it->second;
            continue;
        }

        // The reference frame's next stage, when it was free to take this frame
        auto stage_after = std::partition_point(last_ends.begin(), last_ends.end(),
                                                [section](const auto& end) { return end.first <= section; });

        if (stage_after != last_ends.end())
            total += saturating_sub(stage_after->second, handoff_time);
    }

    return total;
}

std::map<SectionId, Interval> Context::FrameImpl::inverse_throughputs() const
{
    auto begins = marks_of_type(marks, MarkType::Begin);
    std::map<SectionId, Interval> result;

    for (auto [section, timestamp] : marks_of_type(marks, MarkType::End))
    {
        if (auto it = inverse_throughput.find(section); it != inverse_throughput.end())
        {
            result[section] = it->second;
            continue;
        }

        auto begin = std::lower_bound(begins.begin(), begins.end(), section,
                                      [](const auto& b, SectionId id) { return b.first < id; });

        if (begin != begins.end() && begin->first == section)
            result[section] = saturating_sub(timestamp, begin->second);
    }

    return result;
}

uint64_t Context::predicted_duration() const
{
    uint64_t duration = 0;

    for (const auto& [section, estimator] : bandwidth_estimator)
        duration = std::max(duration, (uint64_t) std::max(estimator.get(), 0.));

    return duration;
}

void Context::update_estimates()
{
    constexpr uint64_t MIN_FRAME_TIME_CAP = 5'000'000;
    constexpr uint64_t MAX_FRAME_TIME = 50'000'000;
    constexpr double BETA = 0.3;

    while (!frames.empty() && frames.begin()->second.writer.expired())
    {
        auto frame = std::move(frames.begin()->second);
        frames.erase(frames.begin());

        if (report_log != nullptr)
        {
            if (auto retired = frame.retired())
                report_log->record_retired(*retired);
        }

        if (reference_frame)
            reference_delay = (int64_t) frame.queueing_delay_after(*reference_frame);

        // One stalled frame would hold back the frames after it, a game that really got slower is followed in a few
        auto predicted = predicted_duration();
        auto cap = predicted != 0 ? std::clamp(predicted * 2, MIN_FRAME_TIME_CAP, MAX_FRAME_TIME) : MAX_FRAME_TIME;

        for (auto [section, duration] : frame.inverse_throughputs())
        {
            bandwidth_estimator.try_emplace(section, BETA).first->second.update((double) std::min(duration, cap));
        }

        reference_frame = std::move(frame);
    }
}

std::pair<FramePtr, Timestamp> Context::prepare_frame(Timestamp not_before)
{
    std::scoped_lock lock(mutex);
    return prepare_frame_locked(not_before);
}

std::pair<FramePtr, Timestamp> Context::prepare_frame_locked(Timestamp not_before)
{
    constexpr double ALPHA = 0.15;
    constexpr int64_t BIAS = 2'000'000;
    constexpr int64_t MAX_ERROR = 25'000'000;

    update_estimates();

    int64_t error = 0;

    if (reference_delay)
    {
        int64_t acc = *reference_delay;

        for (const auto& [id, frame] : frames)
            acc = std::max<int64_t>(acc + frame.predicted_error_delta, 0);

        error = acc - BIAS - queue_lead.load(std::memory_order_relaxed);
    }

    auto clamped_error = std::clamp(error, -MAX_ERROR, MAX_ERROR);
    auto now = timestamp_now();

    auto predicted = predicted_duration();

    stats.reference_delay = reference_delay.value_or(-1);
    stats.error = error;
    stats.predicted_duration = predicted;
    stats.in_flight = (uint32_t) frames.size();

    auto predicted_error_delta = -(int64_t) (ALPHA * (double) clamped_error);
    // Negative when the correction outweighs the predicted frame time
    auto target_frame_time = (int64_t) predicted - predicted_error_delta;

    const FrameImpl* last_frame = !frames.empty()   ? &frames.rbegin()->second
                                  : reference_frame ? &*reference_frame
                                                    : nullptr;
    Timestamp target;

    if (last_frame != nullptr)
    {
        auto top = last_frame->predicted_begin;

        if (target_frame_time >= 0)
            target = top > std::numeric_limits<uint64_t>::max() - (uint64_t) target_frame_time
                         ? std::numeric_limits<uint64_t>::max()
                         : top + (uint64_t) target_frame_time;
        else
            target = saturating_sub(top, (uint64_t) -target_frame_time);

        if (now >= target)
        {
            predicted_error_delta -= (int64_t) (now - target);
            target = now;
        }
    }
    else
    {
        target = now;
    }

    // Starting later than pacing asks for shortens queues just like a late CPU does
    if (not_before >= target)
    {
        predicted_error_delta -= (int64_t) (not_before - target);
        target = not_before;
    }

    auto id = next_frame_id++;
    auto handle = std::make_shared<Frame>(shared_from_this(), id);

    FrameImpl frame;
    frame.writer = handle;
    frame.predicted_begin = target;
    frame.predicted_error_delta = predicted_error_delta;
    frames.emplace(id, std::move(frame));

    if (frames.size() > 16)
    {
        static std::once_flag warn;
        std::call_once(warn, [] { LOG_WARN("LFX2: More than 16 frames in flight"); });
    }

    return { handle, target };
}

// Implicit frames

std::pair<FramePtr, Timestamp> ImplicitContext::enqueue(Timestamp not_before)
{
    constexpr size_t RENDER_DESYNC_THRESHOLD = 16;

    std::unique_lock<std::mutex> lock;

    if (need_reset.load())
    {
        // Lets the GPU work of the dropped frames finish
        Sleep(200);
        lock = std::unique_lock(mutex);
        need_reset.store(false);
        frame_queue.clear();
        LOG_INFO("LFX2: Reset implicit context done");
    }
    else
    {
        lock = std::unique_lock(mutex);
    }

    auto result = context->prepare_frame(not_before);
    frame_queue.push_back(result.first);
    enqueued = true;

    if (frame_queue.size() > RENDER_DESYNC_THRESHOLD)
    {
        LOG_INFO("LFX2: Resetting implicit context: too many inflight frames");
        need_reset.store(true);
    }

    return result;
}

FramePtr ImplicitContext::dequeue(bool critical)
{
    if (need_reset.load())
        return nullptr;

    std::scoped_lock lock(mutex);

    if (frame_queue.empty())
    {
        if (critical && enqueued)
        {
            LOG_INFO("LFX2: Resetting implicit context: too many inflight frames");
            need_reset.store(true);
        }

        return nullptr;
    }

    auto frame = std::move(frame_queue.front());
    frame_queue.pop_front();
    return frame;
}

size_t ImplicitContext::queued_frames()
{
    std::scoped_lock lock(mutex);
    return frame_queue.size();
}

void ImplicitContext::reset()
{
    std::scoped_lock lock(mutex);
    LOG_INFO("LFX2: Resetting implicit context: swapchain recreated");
    need_reset.store(true);
}

void ImplicitContext::clear_queue()
{
    std::scoped_lock lock(mutex);
    frame_queue.clear();
}

// Reflex

namespace
{
// VkLatencyMarkerNV values
constexpr uint32_t MARKER_SIMULATION_START = 0;
constexpr uint32_t MARKER_SIMULATION_END = 1;
constexpr uint32_t MARKER_RENDERSUBMIT_START = 2;
constexpr uint32_t MARKER_RENDERSUBMIT_END = 3;
constexpr uint32_t MARKER_PRESENT_START = 4;
constexpr uint32_t MARKER_PRESENT_END = 5;
constexpr uint32_t MARKER_INPUT_SAMPLE = 6;

// Game frames the presents per game frame are averaged over
constexpr size_t PRESENT_HISTORY = 32;
constexpr uint64_t MAX_PRESENTS_PER_FRAME = 8;

// Frames whose markers haven't all arrived are dropped once this many newer ones started
constexpr uint64_t MAX_INFLIGHT_FRAMES = 64;
// SIMULATION_START, SIMULATION_END, RENDERSUBMIT_START and RENDERSUBMIT_END
constexpr uint32_t MARKERS_PER_FRAME = 4;
} // namespace

ReflexContext::ReflexContext()
{
    policy = ModePolicy::Auto;

    if (auto env = std::getenv("LFX2_LATENCY_MARKERS"))
    {
        if (std::string_view(env) == "0")
            policy = ModePolicy::ForceImplicit;
        else if (std::string_view(env) == "1")
            policy = ModePolicy::ForceExplicit;
    }

    explicit_mode = policy == ModePolicy::ForceExplicit;
}

Interval ReflexContext::update_frame_interval(uint32_t presents_since)
{
    present_counts.push_back(presents_since);

    if (present_counts.size() > PRESENT_HISTORY)
        present_counts.pop_front();

    uint64_t total = 0;
    for (auto count : present_counts)
        total += count;

    uint64_t frame_count = present_counts.size();
    // Rounded to whole presents, 1 without present reports
    auto per_frame = std::clamp<uint64_t>((total + frame_count / 2) / frame_count, 1, MAX_PRESENTS_PER_FRAME);

    if (min_interval != 0 && per_frame != presents_per_frame)
        LOG_INFO("LFX2: Frame rate limit counts {} presented frames per game frame", per_frame);

    presents_per_frame = per_frame;
    return min_interval * per_frame;
}

void ReflexContext::set_enabled(bool enable)
{
    std::scoped_lock lock(mutex);

    if (enable == enabled)
        return;

    enabled = enable;

    if (enable)
    {
        // Pacing starts from a fresh context, the estimates of the report-only one are from unpaced frames
        context = std::make_shared<Context>(reports);
        next_frame.reset();
        frames.clear();
    }

    // Disabled: frames in flight, and the one the last sleep prepared, continue as report-only frames
}

bool ReflexContext::is_enabled()
{
    std::scoped_lock lock(mutex);
    return enabled;
}

bool ReflexContext::uses_implicit_frames()
{
    std::scoped_lock lock(mutex);
    return enabled && !explicit_mode;
}

void ReflexContext::set_frame_interval(Interval interval_ns)
{
    std::scoped_lock lock(mutex);
    min_interval = interval_ns;
}

void ReflexContext::notify_present() { presents.fetch_add(1, std::memory_order_relaxed); }

void ReflexContext::sleep()
{
    std::unique_lock lock(mutex);

    auto presents_since = presents.exchange(0, std::memory_order_relaxed);
    auto interval = update_frame_interval(std::exchange(slept, true) ? presents_since : 1);
    Timestamp not_before = interval != 0 ? limiter_next : 0;

    if (!enabled)
    {
        // Frame rate limit without low latency mode
        if (interval != 0)
        {
            auto target = std::max(not_before, timestamp_now());
            limiter_next = target + interval;
            lock.unlock();
            sleep_until(target);
        }

        return;
    }

    if (explicit_mode)
    {
        // One frame at a time waits for its SIMULATION_START marker
        if (next_frame != nullptr)
        {
            stats.sleeps_skipped++;
            return;
        }

        auto [frame, target] = context->prepare_frame(not_before);
        next_frame = std::move(frame);
        limiter_next = target + interval;
        lock.unlock();

        auto now = timestamp_now();
        stats.sleeps++;
        stats.sleep_ns += target > now ? target - now : 0;

        sleep_until(target);
        return;
    }

    lock.unlock();
    auto [frame, target] = implicit.enqueue(not_before);

    {
        std::scoped_lock relock(mutex);
        limiter_next = target + interval;
    }

    sleep_until(target);
    auto now = timestamp_now();
    frame->mark(SECTION_SIMULATION, MarkType::Begin, now);
    frame->mark(SECTION_SIMULATION, MarkType::End, now);
}

FramePtr ReflexContext::set_marker(uint64_t frame_id, uint32_t marker)
{
    SectionId section;
    MarkType type;

    switch (marker)
    {
    case MARKER_SIMULATION_START:
        section = SECTION_SIMULATION, type = MarkType::Begin;
        break;
    case MARKER_SIMULATION_END:
        section = SECTION_SIMULATION, type = MarkType::End;
        break;
    case MARKER_RENDERSUBMIT_START:
        section = SECTION_RENDER_SUBMIT, type = MarkType::Begin;
        break;
    case MARKER_RENDERSUBMIT_END:
        section = SECTION_RENDER_SUBMIT, type = MarkType::End;
        break;
    case MARKER_PRESENT_START:
        reports->record_present_start(frame_id, timestamp_now());
        return nullptr;
    case MARKER_PRESENT_END:
        reports->record_present_end(frame_id, timestamp_now());
        return nullptr;
    case MARKER_INPUT_SAMPLE:
        reports->record_input_sample(frame_id, timestamp_now());
        return nullptr;
    default:
        return nullptr;
    }

    std::unique_lock lock(mutex);

    if (marker == MARKER_SIMULATION_START && !explicit_mode)
    {
        if (policy == ModePolicy::ForceImplicit)
            return nullptr;

        LOG_INFO("LFX2: Latency markers detected, switching to explicit pacing");
        explicit_mode = true;
        // Implicit frames queued before the switch would never be dequeued
        implicit.clear_queue();
    }

    if (!explicit_mode)
        return nullptr;

    // Low latency mode was never enabled: frames are tracked for the reports only
    if (context == nullptr)
        context = std::make_shared<Context>(reports);

    FramePtr frame;

    if (marker == MARKER_SIMULATION_START)
    {
        stats.frames_started++;
        frame = std::move(next_frame);

        // The game didn't sleep before this frame: tracked without pacing
        if (frame == nullptr)
            frame = context->prepare_frame(0).first;

        frame->set_app_frame_id(frame_id);
        frames[frame_id] = TrackedFrame { frame, MARKERS_PER_FRAME };

        auto oldest_kept = frame_id > MAX_INFLIGHT_FRAMES ? frame_id - MAX_INFLIGHT_FRAMES : 0;
        frames.erase(frames.begin(), frames.lower_bound(oldest_kept));
    }
    else
    {
        auto it = frames.find(frame_id);

        if (it == frames.end())
            return nullptr;

        frame = it->second.frame;

        // Frames end in order, an older one still without its last markers would hold up the later ones
        if (marker == MARKER_RENDERSUBMIT_END)
            frames.erase(frames.begin(), it);
    }

    if (auto it = frames.find(frame_id); it != frames.end() && --it->second.markers_left == 0)
        frames.erase(it);

    lock.unlock();

    frame->mark(section, type, timestamp_now());
    return frame;
}
} // namespace lfx2
