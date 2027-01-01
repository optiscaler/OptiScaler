#pragma once

#include "SysUtils.h"

#include <flag-set-cpp/flag_set.hpp>

// Game specific hacks that are checked deeper in code
// Per-game config defaults and the exe -> quirk table live in GameConfigs.cpp
enum class GameQuirk : uint64_t
{
    CyberpunkHudlessState,
    FSRFGHudlessMismatchFixup, // Shader extracts UI from swapchain, alpha cut off and apply to hudless
    SkipFsr3Method,
    LoadD3D12Manually,
    LoadVulkanManually,
    KernelBaseHooks,
    VulkanDLSSBarrierFixup,
    ForceUnrealEngine,
    NoFSRFGFirstSwapchain,
    FixSlSimulationMarkers,
    HitmanReflexHacks,
    SkipD3D11FeatureLevelElevation,
    CreateD3D12DeviceForLuma,
    ForceCreateD3D12Device,
    ForceDepthD32S8,
    PregmataFixDLSSModes,
    IgnoreValidUntilEvaluateForFG,
    IgnoreTagsWithoutHudlessForFG,
    ForceFGRenderSizeMVs,
    CreateSLOnThe2ndDevice,
    XeFGCameraMotionFill,      // XeFG inputs: velocity has alpha 0 where only the camera moved (The Witcher 3)
    DLSSGFrameLatencyWaitable, // Game waits on the frame latency waitable, SL must not consume it too
    HideFsr4,            // FFX inputs: game's options menu breaks when every upscaler it knows is available (BeamNG)
    ExtendedSearch,      // Extend the search when normal lookup fails (Phantom Blade Zero)
    PadToMaxUpscaleSize, // FFX inputs: DLSS/XeSS stay at the max upscale size, padded inputs instead of a recreation
                         // for every upscaleSize change (Split Fiction)
    DeferStreamlineUntilRenderApi, // RDR2 creates D3D12 probe devices even when rendering with Vulkan
    ExactSwapchainImageCount, // Vulkan: game breaks with more swapchain images than it asked for, like Mailbox has them
    NvngxSwapchainUpgrade,    // FG Input Nvngx: DLSS-G only sees swapchains that are created through Streamline
    ReleaseDlssMemoryWithFeature, // Ask DLSS to free its cached resources with the feature (Dead Space)
    XeLLSleepInRenderSubmit,      // Game sleeps inside its render submit, XeLL gets the start after the sleep (FF XVI)
    // Don't forget to add the new entry to printQuirks
    _
};
