#pragma once

#include "SysUtils.h"
#include "RegionConvert_Common.h"

#include <shaders/Shader_Vk.h>

// Copies a region of an image into its own image of another size or format, see GetImage
class RegionConvert_Vk : public Shader_Vk
{
    uint32_t InNumThreadsX = 16;
    uint32_t InNumThreadsY = 16;

  public:
    RegionConvert_Vk(std::string InName, VkDevice InDevice, VkPhysicalDevice InPhysicalDevice);
    ~RegionConvert_Vk() = default;

    // InView and InField (null when the mode doesn't need it) are read in SHADER_READ_ONLY_OPTIMAL, the result is left
    // in it too
    bool Dispatch(VkCommandBuffer InCmdList, VkImageView InView, VkImageView InField,
                  const RegionConvertParams& InParams, uint32_t InWidth, uint32_t InHeight, VkFormat InFormat);
};
