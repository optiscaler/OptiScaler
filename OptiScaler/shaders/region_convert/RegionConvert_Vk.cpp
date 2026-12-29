#include "pch.h"
#include "RegionConvert_Vk.h"

#include "precompile/region_convert_Shader_Vk.h"

RegionConvert_Vk::RegionConvert_Vk(std::string InName, VkDevice InDevice, VkPhysicalDevice InPhysicalDevice)
    : Shader_Vk(InName, InDevice, InPhysicalDevice)
{
    if (InDevice == VK_NULL_HANDLE)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_DEBUG("{0} start!", _name);

    VkDescriptorSetLayoutBinding bindings[3] = { CreateBinding(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
                                                 CreateBinding(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
                                                 CreateBinding(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) };

    VkDescriptorSetLayoutCreateInfo layoutInfo { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    layoutInfo.bindingCount = _countof(bindings);
    layoutInfo.pBindings = bindings;

    if (vkCreateDescriptorSetLayout(_device, &layoutInfo, nullptr, &_descriptorSetLayout) != VK_SUCCESS)
    {
        LOG_ERROR("[{0}] vkCreateDescriptorSetLayout failed", _name);
        return;
    }

    VkPushConstantRange pushConstantRange { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(RegionConvertParams) };

    VkPipelineLayoutCreateInfo pipelineLayoutInfo { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &_descriptorSetLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushConstantRange;

    if (vkCreatePipelineLayout(_device, &pipelineLayoutInfo, nullptr, &_pipelineLayout) != VK_SUCCESS)
    {
        LOG_ERROR("[{0}] vkCreatePipelineLayout failed", _name);
        return;
    }

    CreateDescriptorPool({ { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, _maxFramesInFlight * 2 },
                           { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, _maxFramesInFlight } },
                         _maxFramesInFlight);
    CreateDescriptorSets(_descriptorSetLayout, _descriptorPool, _descriptorSets);

    std::vector<char> shaderCode(region_convert_spv, region_convert_spv + sizeof(region_convert_spv));

    if (!CreateComputePipeline(_device, _pipelineLayout, &_pipeline, shaderCode))
    {
        LOG_ERROR("[{0}] Failed to create pipeline!", _name);
        return;
    }

    _init = _descriptorSets.size() == _maxFramesInFlight;
}

bool RegionConvert_Vk::Dispatch(VkCommandBuffer InCmdList, VkImageView InView, VkImageView InField,
                                const RegionConvertParams& InParams, uint32_t InWidth, uint32_t InHeight,
                                VkFormat InFormat)
{
    if (!_init || InCmdList == VK_NULL_HANDLE || InView == VK_NULL_HANDLE || InWidth == 0 || InHeight == 0)
        return false;

    if (InField == VK_NULL_HANDLE && InParams.mode != RegionConvertMode::Copy)
        return false;

    // FFX copies the hudless for the next frame
    if (!CreateImageResource(InWidth, InHeight, InFormat, VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
    {
        LOG_ERROR("[{0}] Failed to create the image", _name);
        return false;
    }

    _currentSetIndex = (_currentSetIndex + 1) % _maxFramesInFlight;
    VkDescriptorSet currentSet = _descriptorSets[_currentSetIndex];

    VkDescriptorImageInfo sourceInfo { VK_NULL_HANDLE, InView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    // A copy doesn't read the field, but its descriptor has to be valid
    VkDescriptorImageInfo fieldInfo { VK_NULL_HANDLE, InField != VK_NULL_HANDLE ? InField : InView,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo destInfo { VK_NULL_HANDLE, _intermediateImageView, VK_IMAGE_LAYOUT_GENERAL };

    VkWriteDescriptorSet writes[3] = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 0, 0, 1,
                                         VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &sourceInfo, nullptr, nullptr },
                                       { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 1, 0, 1,
                                         VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &fieldInfo, nullptr, nullptr },
                                       { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 2, 0, 1,
                                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &destInfo, nullptr, nullptr } };

    vkUpdateDescriptorSets(_device, _countof(writes), writes, 0, nullptr);

    const VkImageSubresourceRange range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    SetImageLayout(InCmdList, _intermediateImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, range);

    vkCmdBindPipeline(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);
    vkCmdBindDescriptorSets(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayout, 0, 1, &currentSet, 0, nullptr);
    vkCmdPushConstants(InCmdList, _pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(InParams), &InParams);

    vkCmdDispatch(InCmdList, (InWidth + InNumThreadsX - 1) / InNumThreadsX,
                  (InHeight + InNumThreadsY - 1) / InNumThreadsY, 1);

    SetImageLayout(InCmdList, _intermediateImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   range);

    return true;
}
