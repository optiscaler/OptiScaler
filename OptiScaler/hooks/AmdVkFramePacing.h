#pragma once

// AMD driver flip metering ("Driver Frame Pacing") for Vulkan swapchains, the same driver feature as
// IAmdExtFlipMeter on DX12 (AmdExtFlipMeter.h), whose modes, caps bits, config flags and pacing rules apply here too.
//
// The functions aren't part of an extension the device lists, vkGetDeviceProcAddr returns them by name, null when the
// driver doesn't have them. They take the driver's swapchain instead of the device. Their errors are positive
// (AmdVkFramePacingResult), so compare with VK_SUCCESS.
//
// Usage:
//   1. vkGetFramePacingFeaturesAMD after creating the real swapchain, maxGeneratedFrames has to be non zero
//   2. vkSetFramePacingConfigAMD with the mode to use while the window covers its output, with mode Off otherwise
//      and before the swapchain is destroyed
//   3. For every present (generated and real frames) vkMarkFrameGenAMD with the acquired image right before its
//      vkQueuePresentKHR. It doesn't report when the driver finds the flips not eligible for pacing.
//
// With FIFO the display's refresh paces the presents instead, and windows not covering their output aren't paced.
//
// Presents have to follow their acquires one image at a time (acquire, mark, present), with two images acquired and
// the later one presented first the driver shows only every other frame. The config can be changed while the swapchain
// is presenting.

#include "AmdExtFlipMeter.h"

#include <vulkan/vulkan.h>

enum AmdVkFramePacingResult : int32_t
{
    AmdVkFramePacingResult_UnsupportedAsic = 1000477000,
    AmdVkFramePacingResult_FeatureDisabled = 1000477001,
    AmdVkFramePacingResult_UnsupportedFeature = 1000477002,
    AmdVkFramePacingResult_InvalidConfig = 1000477003,
    AmdVkFramePacingResult_UnsupportedMaxGenFrames = 1000477004,
    AmdVkFramePacingResult_InvalidPacingMode = 1000477005,
    AmdVkFramePacingResult_CompositionActive = 1000477006,
    AmdVkFramePacingResult_InvalidPrivateData = 1000477007,
    AmdVkFramePacingResult_NoSessionsAvailable = 1000477008,
    AmdVkFramePacingResult_InvalidSession = 1000477009, // Also while the mode is Off
};

constexpr auto VK_STRUCTURE_TYPE_FRAME_PACING_FEATURES_AMD = (VkStructureType) 1000477001;
constexpr auto VK_STRUCTURE_TYPE_FRAME_PACING_CONFIG_AMD = (VkStructureType) 1000477002;
constexpr auto VK_STRUCTURE_TYPE_MARK_FRAME_GEN_INFO_AMD = (VkStructureType) 1000477003;

struct VkFramePacingFeaturesAMD
{
    VkStructureType sType;
    void* pNext;
    uint32_t supportedModes;     // AmdExtFlipMeterCapsBits
    uint32_t maxGeneratedFrames; // Registry Gmx_DriverFramePacingMaxGenFrames, default 1
    uint32_t flipHistorySize;
    uint32_t unknown1C;
};
static_assert(sizeof(VkFramePacingFeaturesAMD) == 0x20);

struct VkFramePacingConfigAMD
{
    VkStructureType sType;
    void* pNext;
    uint32_t mode;            // AmdExtFlipMeterMode
    uint32_t targetRate;      // Leave it 0
    uint32_t generatedFrames; // Generated frames per real frame, 1..maxGeneratedFrames
    uint32_t flags;           // AmdExtFlipMeterConfigFlags
    uint32_t pacerType;       // Out: AmdExtFlipMeterPacer
    uint32_t status;          // Out
};
static_assert(sizeof(VkFramePacingConfigAMD) == 0x28);

struct VkMarkFrameGenInfoAMD
{
    VkStructureType sType;
    void* pNext;
    uint32_t imageIndex; // The swapchain image about to be presented
    uint32_t reserved14;

    // The fields of AmdExtFlipMeterPresentInfo
    uint64_t presentId;
    uint64_t targetQpc;
    uint32_t frameTimeNs;
    uint32_t framesLeft;
    uint32_t flags; // AmdExtFlipMeterPresentFlags
    uint32_t reserved34;
};
static_assert(sizeof(VkMarkFrameGenInfoAMD) == 0x38);

typedef VkResult(VKAPI_PTR* PFN_vkGetFramePacingFeaturesAMD)(VkSwapchainKHR swapchain,
                                                             VkFramePacingFeaturesAMD* pFeatures);

// Writes back pacerType and status
typedef VkResult(VKAPI_PTR* PFN_vkSetFramePacingConfigAMD)(VkSwapchainKHR swapchain, VkFramePacingConfigAMD* pConfig);

typedef VkResult(VKAPI_PTR* PFN_vkGetFramePacingConfigAMD)(VkSwapchainKHR swapchain, VkFramePacingConfigAMD* pConfig);

typedef VkResult(VKAPI_PTR* PFN_vkMarkFrameGenAMD)(VkSwapchainKHR swapchain, const VkMarkFrameGenInfoAMD* pInfo);
