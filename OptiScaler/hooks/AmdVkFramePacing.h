#pragma once

// AMD driver flip metering ("Driver Frame Pacing") for Vulkan swapchains, the same driver feature as
// IAmdExtFlipMeter on DX12 (AmdExtFlipMeter.h), whose modes, caps bits, config flags and pacing rules apply here too.
// Reverse engineered from amd_fidelityfx_framegeneration_vk.dll (FFX SDK 2.4, ML frame generation 4.0.2).
//
// The functions aren't part of an extension the device lists, vkGetDeviceProcAddr returns them by name from
// amdvlk64 9.2.10.416 on, null before. They take the driver's swapchain instead of the device.
//
// Usage, as done by the FSR ML frame generation swapchain:
//   1. vkGetFramePacingFeaturesAMD after creating the real swapchain, maxGeneratedFrames has to be non zero
//   2. vkSetFramePacingConfigAMD with the mode to use while the window covers its output, with mode Off otherwise
//      and before the swapchain is destroyed
//   3. For every present (generated and real frames) vkMarkFrameGenAMD with the acquired image right before its
//      vkQueuePresentKHR. When it succeeds FSR doesn't CPU-sleep until the target time.
//
// Measured with amdvlk64 9.2.10.416 on an RX 9070 XT, VK_PRESENT_MODE_IMMEDIATE_KHR: Adaptive holds the generated
// frame of 2X sent right before the real one. FrameIndex paces up to maxGeneratedFrames with framesLeft counting
// down, when all but the first present of a game frame are sent about half a frame step before their time. With FIFO
// the display's refresh paces the presents instead, and windows not covering their output aren't held.
//
// Presents have to follow their acquires one image at a time (acquire, mark, present). With two images acquired and
// the later one presented first the driver shows only every other frame, a game then also got
// VK_ERROR_OUT_OF_DATE_KHR. Past its limit of acquired images the driver hands out ones that are still acquired
// instead of VK_NOT_READY. The config can be changed while the swapchain is presenting.

#include "AmdExtFlipMeter.h"

#include <vulkan/vulkan.h>

constexpr auto VK_STRUCTURE_TYPE_FRAME_PACING_FEATURES_AMD = (VkStructureType) 1000477001;
constexpr auto VK_STRUCTURE_TYPE_FRAME_PACING_CONFIG_AMD = (VkStructureType) 1000477002;
constexpr auto VK_STRUCTURE_TYPE_MARK_FRAME_GEN_INFO_AMD = (VkStructureType) 1000477003;

struct VkFramePacingFeaturesAMD
{
    VkStructureType sType;
    void* pNext;
    uint32_t supportedModes;     // AmdExtFlipMeterCapsBits
    uint32_t maxGeneratedFrames; // Registry Gmx_DriverFramePacingMaxGenFrames, default 1
    uint32_t unknown18;          // 0x3F seen
    uint32_t unknown1C;
};
static_assert(sizeof(VkFramePacingFeaturesAMD) == 0x20);

struct VkFramePacingConfigAMD
{
    VkStructureType sType;
    void* pNext;
    uint32_t mode;            // AmdExtFlipMeterMode
    uint32_t targetRate;      // FSR leaves it 0
    uint32_t generatedFrames; // Generated frames per real frame, 1..maxGeneratedFrames. FSR always uses 1
    uint32_t flags;           // AmdExtFlipMeterConfigFlags
    uint32_t pacerType;       // Out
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

// Fails with 1000477009 while the mode is Off
typedef VkResult(VKAPI_PTR* PFN_vkGetFramePacingConfigAMD)(VkSwapchainKHR swapchain, VkFramePacingConfigAMD* pConfig);

typedef VkResult(VKAPI_PTR* PFN_vkMarkFrameGenAMD)(VkSwapchainKHR swapchain, const VkMarkFrameGenInfoAMD* pInfo);
