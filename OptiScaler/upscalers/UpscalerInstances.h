#pragma once

#include "IFeature.h"

#include <optional>
#include <string>
#include <vector>

struct ID3D11DeviceContext;
struct ID3D12CommandQueue;

// Games can run more than one upscaler at the same time, e.g. one per eye or a separate one for the minimap.
// State's currentFeature is only one of them, this keeps track of all the evaluated ones.
namespace UpscalerInstances
{
struct Info
{
    std::string name;
    unsigned int renderWidth = 0;
    unsigned int renderHeight = 0;
    unsigned int targetWidth = 0;
    unsigned int targetHeight = 0;
    std::optional<double> gpuTime;
};

// Called after each successful evaluate
void Evaluated(unsigned int handleId, IFeature* feature);

// Has to be called before the feature gets destroyed
void Remove(IFeature* feature);
void Clear();

// Once per present. Reads the features the given object fits, the queue is for native D3D12 ones and the context for
// D3D11 ones (w/Dx12 included). Combined time of the active ones goes to State's upscaleTimes.
// frameGenTime is listed after the upscalers.
void ReadGpuTimes(ID3D12CommandQueue* queue, ID3D11DeviceContext* context,
                  std::optional<DetailedGpuTime> frameGenTime = std::nullopt);
void ReadGpuTimesVk();

// Once per present, also ticks currentFeature when it wasn't evaluated yet
void TickFrozenCheck(uint32_t presentPerEval);

// The active feature that most likely makes the game image, currentFeature when there are no active ones
IFeature* Primary();

// Active features, the primary one is the first
std::vector<Info> Active();
} // namespace UpscalerInstances
