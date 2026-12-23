#include "pch.h"
#include "UpscalerInstances.h"

#include "IFeature_Dx11.h"
#include "IFeature_Vk.h"

#include <State.h>

#include <algorithm>
#include <mutex>

namespace UpscalerInstances
{
struct Instance
{
    unsigned int handleId = 0;
    IFeature* feature = nullptr;

    // Kept between the reads, instances aren't always evaluated on every frame and timings can come late
    std::optional<double> gpuTime;
    std::vector<DetailedGpuTime> detailedTimes;
};

// Features are used only while holding the mutex, so they can't be destroyed in the meantime
static std::mutex _mutex;
static std::vector<Instance> _instances;

// Primary one first. Prefers the one matching the swapchain, then the biggest output and then the oldest.
static std::vector<Instance*> ActiveLocked()
{
    std::vector<Instance*> active;

    for (auto& instance : _instances)
    {
        if (instance.feature->IsInited() && !instance.feature->IsFrozen())
            active.push_back(&instance);
    }

    const auto& scDesc = State::Instance().currentSwapchainDesc.BufferDesc;
    const UINT scWidth = scDesc.Width;
    const UINT scHeight = scDesc.Height;

    auto key = [&](const Instance* instance)
    {
        const UINT width = instance->feature->DisplayWidth();
        const UINT height = instance->feature->DisplayHeight();
        const bool matchesSwapchain = width == scWidth && height == scHeight;

        return std::make_tuple(!matchesSwapchain, ~((UINT64) width * height), instance->handleId);
    };

    std::sort(active.begin(), active.end(), [&](const Instance* a, const Instance* b) { return key(a) < key(b); });

    return active;
}

void Evaluated(unsigned int handleId, IFeature* feature)
{
    if (feature == nullptr)
        return;

    std::lock_guard lock(_mutex);

    for (const auto& instance : _instances)
    {
        if (instance.feature == feature)
            return;
    }

    _instances.push_back({ handleId, feature });
    LOG_DEBUG("handle: {}, tracked upscalers: {}", handleId, _instances.size());
}

void Remove(IFeature* feature)
{
    std::lock_guard lock(_mutex);
    std::erase_if(_instances, [feature](const Instance& instance) { return instance.feature == feature; });
}

void Clear()
{
    std::lock_guard lock(_mutex);
    _instances.clear();
}

static void ReadGpuTimesInternal(ID3D12CommandQueue* queue, ID3D11DeviceContext* context, bool vulkan,
                                 std::optional<DetailedGpuTime> frameGenTime = std::nullopt)
{
    auto& state = State::Instance();
    std::lock_guard lock(_mutex);

    const auto active = ActiveLocked();
    bool canRead = false;
    bool anyTime = false;

    for (auto instance : active)
    {
        auto feature = instance->feature;
        void* source = nullptr;

        if (dynamic_cast<IFeature_Vk*>(feature) != nullptr)
        {
            // Doesn't need any object
            if (!vulkan)
                continue;
        }
        else
        {
            const bool isDx11 = dynamic_cast<IFeature_Dx11*>(feature) != nullptr;
            source = isDx11 ? (void*) context : (void*) queue;

            if (source == nullptr)
                continue;
        }

        canRead = true;

        const auto time = feature->ReadUpscalerTime(source);

        // filter out possibly wrong measured high values
        if (!time.has_value() || time.value() >= 100.0)
            continue;

        feature->ReadDetailedGpuTimes(source, instance->detailedTimes);
        instance->gpuTime = time;
        anyTime = true;
    }

    if (!canRead)
        return;

    double combined = 0.0;
    std::vector<DetailedGpuTime> detailedTimes;

    for (size_t i = 0; i < active.size(); i++)
    {
        combined += active[i]->gpuTime.value_or(0.0);

        for (auto time : active[i]->detailedTimes)
        {
            if (active.size() > 1)
                time.instance = (uint32_t) i + 1;

            detailedTimes.push_back(std::move(time));
        }
    }

    if (frameGenTime.has_value())
        detailedTimes.push_back(std::move(frameGenTime.value()));

    // The menu can be rendering on another thread
    std::lock_guard timesLock(state.frameTimeMutex);
    state.detailedGpuTimes = std::move(detailedTimes);

    if (anyTime)
    {
        state.upscaleTimes.push_back(combined);
        state.upscaleTimes.pop_front();
    }
}

void ReadGpuTimes(ID3D12CommandQueue* queue, ID3D11DeviceContext* context, std::optional<DetailedGpuTime> frameGenTime)
{
    ReadGpuTimesInternal(queue, context, false, std::move(frameGenTime));
}

void ReadGpuTimesVk() { ReadGpuTimesInternal(nullptr, nullptr, true); }

void TickFrozenCheck(uint32_t presentPerEval)
{
    presentPerEval = std::max(presentPerEval, 1u);

    std::lock_guard lock(_mutex);
    auto currentFeature = State::Instance().currentFeature;

    for (auto& instance : _instances)
    {
        instance.feature->TickFrozenCheck(presentPerEval);

        if (instance.feature == currentFeature)
            currentFeature = nullptr;
    }

    if (currentFeature != nullptr)
        currentFeature->TickFrozenCheck(presentPerEval);
}

IFeature* Primary()
{
    std::lock_guard lock(_mutex);
    const auto active = ActiveLocked();
    return active.empty() ? State::Instance().currentFeature : active.front()->feature;
}

std::vector<Info> Active()
{
    std::lock_guard lock(_mutex);
    std::vector<Info> infos;

    for (auto instance : ActiveLocked())
    {
        auto feature = instance->feature;
        infos.push_back({ feature->ShortName(), feature->RenderWidth(), feature->RenderHeight(), feature->TargetWidth(),
                          feature->TargetHeight(), instance->gpuTime });
    }

    return infos;
}
} // namespace UpscalerInstances
