#pragma once

#include "input_common.h"

// OptiLL's frames as a low latency input: a sleep at the game's input boundary and the frame's markers, with
// OptiLL's own frame ids. Simulation end and render submit start are estimated for pipelined games.
class InputOptiLL
{
    const static inline InputContext inputContext { .caller = LowLatencyInput::OptiLowLatency,
                                                    .localContext = false,
                                                    .noFrameId = false,
                                                    .markerMode = InputMarkerMode::FullMarkers };
    // A VkDevice isn't a COM object, its API can't be asked
    const static inline InputContext vkContext { .caller = LowLatencyInput::OptiLowLatency,
                                                 .localContext = false,
                                                 .noFrameId = false,
                                                 .markerMode = InputMarkerMode::FullMarkers,
                                                 .api = API::Vulkan };

    // The game's device with the context for its API, nullptr without one
    static std::pair<IUnknown*, const InputContext&> GameDevice();

    // Low latency is turned on with the first sleep after pacing starts
    static inline std::atomic_bool sleepModeSent = false;

  public:
    static void Start() { sleepModeSent = false; }
    // Low latency off until the next Start's first sleep
    static void Stop();
    static void Sleep(uint64_t frameId);
    static void Marker(MarkerType type, uint64_t frameId);
};
