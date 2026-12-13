// LatencyFleX 2 Vulkan GPU timing, ported from Rust (core/src/vulkan/, fence_worker.rs). See lfx2.h for the license.

#include "pch.h"
#include "lfx2.h"

namespace lfx2
{
namespace
{
bool same_frame(const std::weak_ptr<Frame>& a, const FramePtr& b) { return !a.owner_before(b) && !b.owner_before(a); }

// A GPU that idles less than this between two frames' work is saturated
constexpr Interval GPU_IDLE_TARGET_NS = 2'000'000;
// The wait reported per missing idle time. The pacing lengthens a frame by 15% of the wait it sees beyond its 2 ms
// bias, and a frame has to get longer than the GPU's work by the idle time asked for: 1 ms of idle takes about 10 ms.
constexpr Interval GPU_IDLE_GAIN = 10;
// Frames further apart aren't consecutive work (loading, a paused game)
constexpr Interval MAX_FRAME_CYCLE_NS = 100'000'000;

// A semaphore value handed out but never signalled (a failed submission) doesn't hold up the rest for long
constexpr uint64_t WAIT_TIMEOUT_NS = 5'000'000'000;
} // namespace

std::unique_ptr<VulkanContext> VulkanContext::create(PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                                                     VkInstance instance, VkPhysicalDevice physical_device,
                                                     VkDevice device, uint32_t queue_family_index,
                                                     bool synchronization2)
{
    auto getProperties = (PFN_vkGetPhysicalDeviceProperties) gipa(instance, "vkGetPhysicalDeviceProperties");
    auto getQueueFamilies =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties) gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");

    if (gdpa == nullptr || getProperties == nullptr || getQueueFamilies == nullptr)
        return nullptr;

    std::unique_ptr<VulkanContext> context(new VulkanContext());
    context->device = device;
    auto& vk = context->vk;

    // Core or extension, whichever the device has
    auto load = [&](auto& pfn, const char* name, const char* alternative = nullptr)
    {
        pfn = reinterpret_cast<std::remove_reference_t<decltype(pfn)>>(gdpa(device, name));

        if (pfn == nullptr && alternative != nullptr)
            pfn = reinterpret_cast<std::remove_reference_t<decltype(pfn)>>(gdpa(device, alternative));

        return pfn != nullptr;
    };

    bool loaded = true;
    loaded &= load(vk.CreateQueryPool, "vkCreateQueryPool");
    loaded &= load(vk.DestroyQueryPool, "vkDestroyQueryPool");
    loaded &= load(vk.CmdResetQueryPool, "vkCmdResetQueryPool");
    loaded &= load(vk.GetQueryPoolResults, "vkGetQueryPoolResults");
    loaded &= load(vk.CreateCommandPool, "vkCreateCommandPool");
    loaded &= load(vk.DestroyCommandPool, "vkDestroyCommandPool");
    loaded &= load(vk.AllocateCommandBuffers, "vkAllocateCommandBuffers");
    loaded &= load(vk.FreeCommandBuffers, "vkFreeCommandBuffers");
    loaded &= load(vk.BeginCommandBuffer, "vkBeginCommandBuffer");
    loaded &= load(vk.EndCommandBuffer, "vkEndCommandBuffer");

    if (synchronization2)
        loaded &= load(vk.CmdWriteTimestamp2, "vkCmdWriteTimestamp2", "vkCmdWriteTimestamp2KHR");
    else
        loaded &= load(vk.CmdWriteTimestamp, "vkCmdWriteTimestamp");

    loaded &= load(vk.CreateSemaphore, "vkCreateSemaphore");
    loaded &= load(vk.DestroySemaphore, "vkDestroySemaphore");
    loaded &= load(vk.WaitSemaphores, "vkWaitSemaphores", "vkWaitSemaphoresKHR");

    if (!loaded)
    {
        LOG_ERROR("LFX2: The Vulkan device lacks functions LatencyFleX 2 needs");
        return nullptr;
    }

    // The function of an extension that wasn't enabled resolves to null
    if (!load(vk.GetCalibratedTimestamps, "vkGetCalibratedTimestampsKHR", "vkGetCalibratedTimestampsEXT"))
    {
        LOG_ERROR("LFX2: Calibrated timestamps are not enabled on the Vulkan device");
        return nullptr;
    }

    VkPhysicalDeviceProperties properties {};
    getProperties(physical_device, &properties);
    context->limits = properties.limits;

    uint32_t family_count = 0;
    getQueueFamilies(physical_device, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    getQueueFamilies(physical_device, &family_count, families.data());

    if (queue_family_index >= family_count || families[queue_family_index].timestampValidBits == 0)
    {
        LOG_ERROR("LFX2: The Vulkan queue has no timestamps");
        return nullptr;
    }

    // vkCmdResetQueryPool needs one of them
    if ((families[queue_family_index].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0)
    {
        LOG_ERROR("LFX2: The Vulkan queue is neither graphics nor compute");
        return nullptr;
    }

    context->timestamp_valid_bits = families[queue_family_index].timestampValidBits;

    VkCommandPoolCreateInfo pool_info { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = queue_family_index;

    if (vk.CreateCommandPool(device, &pool_info, nullptr, &context->command_pool) != VK_SUCCESS)
        return nullptr;

    VkSemaphoreTypeCreateInfo type_info { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sem_info { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type_info };

    if (vk.CreateSemaphore(device, &sem_info, nullptr, &context->sem) != VK_SUCCESS)
        return nullptr;

    auto raw = context.get();
    context->worker.start([raw](Message message) { raw->handle(message); });
    return context;
}

VulkanContext::~VulkanContext()
{
    // Waits for the submissions handed out, their command buffers are done with then
    worker.stop();

    // The pool's command buffers go with it
    if (command_pool != VK_NULL_HANDLE)
        vk.DestroyCommandPool(device, command_pool, nullptr);

    for (auto pool : query_pools)
        vk.DestroyQueryPool(device, pool, nullptr);

    if (sem != VK_NULL_HANDLE)
        vk.DestroySemaphore(device, sem, nullptr);
}

bool VulkanContext::get_query(Query& query)
{
    if (free_queries.empty())
    {
        constexpr uint32_t count = 16;

        VkQueryPoolCreateInfo info { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = count;

        VkQueryPool pool = VK_NULL_HANDLE;

        if (vk.CreateQueryPool(device, &info, nullptr, &pool) != VK_SUCCESS)
            return false;

        query_pools.push_back(pool);

        for (uint32_t i = 0; i < count; i++)
            free_queries.push_back({ pool, i });
    }

    query = free_queries.back();
    free_queries.pop_back();
    return true;
}

bool VulkanContext::get_command_buffer(VkCommandBuffer& buffer)
{
    if (!command_buffers.empty())
    {
        buffer = command_buffers.back();
        command_buffers.pop_back();
        return true;
    }

    VkCommandBufferAllocateInfo info { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    info.commandPool = command_pool;
    info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    info.commandBufferCount = 1;
    return vk.AllocateCommandBuffers(device, &info, &buffer) == VK_SUCCESS;
}

std::optional<VulkanSubmitAux> VulkanContext::before_submit()
{
    std::scoped_lock lock(mutex);

    Submission submission {};

    for (int i = 0; i < 2; i++)
    {
        if (!get_query(submission.queries[i]) || !get_command_buffer(submission.command_buffers[i]))
            return std::nullopt;

        auto cmd = submission.command_buffers[i];
        VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        if (vk.BeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
            return std::nullopt;

        auto& query = submission.queries[i];

        // Reset on the queue, host query reset isn't enabled on every device
        vk.CmdResetQueryPool(cmd, query.pool, query.index, 1);

        if (vk.CmdWriteTimestamp2 != nullptr)
            vk.CmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, query.pool, query.index);
        else
            vk.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query.pool, query.index);

        if (vk.EndCommandBuffer(cmd) != VK_SUCCESS)
            return std::nullopt;
    }

    submission.seq = seq++;
    submission.submission_ts = timestamp_now();

    VulkanSubmitAux aux { submission.command_buffers[0], submission.command_buffers[1], sem, submission.seq };
    worker.send(submission);
    return aux;
}

void VulkanContext::begin_frame(const FramePtr& frame)
{
    frame->mark(SECTION_DRIVER, MarkType::Begin, timestamp_now());
    worker.send(BeginFrame { frame });
}

void VulkanContext::end_frame(const FramePtr& frame)
{
    worker.send(EndFrame { frame });
    frame->mark(SECTION_DRIVER, MarkType::End, timestamp_now());
}

bool VulkanContext::complete(Submission& submission, Timestamp& begin_ts, Timestamp& end_ts)
{
    VkSemaphoreWaitInfo wait { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    wait.semaphoreCount = 1;
    wait.pSemaphores = &sem;
    wait.pValues = &submission.seq;

    // Not given back on a timeout, the GPU may still use them
    if (vk.WaitSemaphores(device, &wait, WAIT_TIMEOUT_NS) != VK_SUCCESS)
        return false;

    VkCalibratedTimestampInfoEXT infos[2] {};
    infos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
    infos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
    infos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
    infos[1].timeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT;

    uint64_t calibration[2] {};
    uint64_t deviation = 0;
    auto before = timestamp_now();
    auto result = vk.GetCalibratedTimestamps(device, 2, infos, calibration, &deviation);
    auto after = timestamp_now();

    bool success = result == VK_SUCCESS;

    if (success)
    {
        auto cpu_calibration = checked_calibration(timestamp_from_qpc(calibration[1]), before, after);
        auto valid_shift = 64 - timestamp_valid_bits;

        auto read = [&](const Query& query, Timestamp& out)
        {
            uint64_t gpu_ts = 0;

            if (vk.GetQueryPoolResults(device, query.pool, query.index, 1, sizeof(gpu_ts), &gpu_ts, sizeof(gpu_ts),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
                return false;

            // Wraps within the valid bits
            auto gpu_delta = (int64_t) ((gpu_ts - calibration[0]) << valid_shift) >> valid_shift;
            out = (Timestamp) ((int64_t) cpu_calibration +
                               (int64_t) ((double) gpu_delta * (double) limits.timestampPeriod));
            return true;
        };

        success = read(submission.queries[0], begin_ts) && read(submission.queries[1], end_ts);
    }

    std::scoped_lock lock(mutex);

    for (auto& query : submission.queries)
        free_queries.push_back(query);

    // Beginning them again resets them, in before_submit on the submitting thread. A reset from this thread would
    // use the command pool while that thread's submission is in the driver with other buffers of the pool.
    for (auto buffer : submission.command_buffers)
        command_buffers.push_back(buffer);

    return success;
}

void VulkanContext::handle(Message& message)
{
    if (auto begin = std::get_if<BeginFrame>(&message))
    {
        tracker = Tracker { begin->frame };
        return;
    }

    if (auto submission = std::get_if<Submission>(&message))
    {
        Timestamp begin_ts = 0;
        Timestamp end_ts = 0;

        bool completed = complete(*submission, begin_ts, end_ts);
        stats.submissions += completed ? 1 : 0;

        if (!completed || !tracker)
            return;

        stats.frame_submissions++;
        auto& tr = *tracker;
        auto submission_ts = submission->submission_ts;

        if (!tr.first_submission)
            tr.first_submission = submission_ts;

        auto active_from = std::max(begin_ts, last_finish);
        tr.gpu_active += end_ts > active_from ? end_ts - active_from : 0;
        tr.begin_ts = tr.begin_ts ? std::min(*tr.begin_ts, begin_ts) : begin_ts;
        tr.end_ts = tr.end_ts ? std::max(*tr.end_ts, end_ts) : end_ts;

        Interval queueing_delay = last_finish > submission_ts ? last_finish - submission_ts : 0;

        // How long the frame's first submission waited for the work ahead of it. The shortest wait of all its
        // submissions is 0 as soon as one of them finds the queue idle, which a submission after a wait on the CPU
        // (the upscaler's D3D12 interop) always does.
        if (!tr.queuing_delay)
        {
            tr.first_delay = queueing_delay;
            tr.queuing_delay = queueing_delay;
        }

        tr.max_delay = std::max(tr.max_delay, queueing_delay);

        auto from = std::max(last_finish, submission_ts);
        tr.duration += end_ts > from ? end_ts - from : 0;

        last_finish = end_ts;
        return;
    }

    auto& frame = std::get<EndFrame>(message).frame;

    if (!tracker || !same_frame(tracker->frame, frame))
    {
        tracker.reset();
        stats.frames_untimed++;
        LOG_DEBUG("LFX2: Frame ended without a matching begin");
        return;
    }

    // A saturated GPU has frames waiting for it, but games often hold them where no submission waits: the threads
    // ahead block inside their own stages until the stage after takes the frame, and the stages' times then look
    // like work. Without a wait to measure the pacing would start frames faster than the GPU finishes them forever.
    // The GPU's missing idle time between frames stands in for the wait, so the pacing backs off until the GPU
    // just idles.
    if (tracker->end_ts)
    {
        auto end = *tracker->end_ts;

        if (last_frame_end != 0 && end > last_frame_end && end - last_frame_end < MAX_FRAME_CYCLE_NS)
        {
            auto cycle = end - last_frame_end;
            auto idle = cycle > tracker->duration ? cycle - tracker->duration : 0;
            stats.gpu_idle_ns += idle;

            if (idle < GPU_IDLE_TARGET_NS)
            {
                auto saturated = GPU_IDLE_GAIN * (GPU_IDLE_TARGET_NS - idle);
                tracker->queuing_delay = std::max(tracker->queuing_delay.value_or(0), saturated);
            }
        }

        last_frame_end = end;
    }

    if (tracker->begin_ts)
    {
        stats.frames_timed++;
        stats.gpu_ns += tracker->duration;
        stats.gpu_active_ns += tracker->gpu_active;
        stats.queue_delay_ns += tracker->queuing_delay.value_or(0);
        stats.first_delay_ns += tracker->first_delay;
        stats.max_delay_ns += tracker->max_delay;
    }
    else
    {
        stats.frames_untimed++;
    }

    if (tracker->begin_ts)
        frame->mark(SECTION_GPU, MarkType::Begin, *tracker->begin_ts);

    if (tracker->end_ts)
        frame->mark(SECTION_GPU, MarkType::End, *tracker->end_ts);

    frame->set_inv_throughput(SECTION_GPU, tracker->duration);
    frame->set_gpu_active(tracker->gpu_active);

    if (tracker->first_submission)
        frame->set_first_submission(*tracker->first_submission);

    if (tracker->queuing_delay)
        frame->set_queueing_delay(SECTION_DRIVER, *tracker->queuing_delay);

    tracker.reset();
}
} // namespace lfx2
