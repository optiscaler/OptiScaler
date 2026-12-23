#include "pch.h"
#include "OS_Vk.h"
#include "OS_Common.h"
#include <Config.h>

#define A_CPU
#include "precompile/BCDS_catmull_Shader_Vk.h"
#include "precompile/bcds_lanczos3_Shader_Vk.h"
#include "precompile/BCDS_magc_Shader_Vk.h"
#include "precompile/BCUS_Shader_Vk.h"
#include "fsr1/ffx_fsr1.h"
#include "fsr1/FSR_EASU_Shader_Vk.h"

static Constants constants {};
static UpscaleShaderConstants fsr1Constants {};

#pragma warning(disable : 4244)

OS_Vk::OS_Vk(std::string InName, VkDevice InDevice, VkPhysicalDevice InPhysicalDevice, float InRatio)
    : Shader_Vk(InName, InDevice, InPhysicalDevice), _upsample(InRatio < 1.0f)
{
    if (InDevice == VK_NULL_HANDLE)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_FUNC();

    // 1. Create Base Resources
    CreateSampler(VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    const auto scaler = GetScalerForRatio(InRatio);
    _useFsr1 = scaler == Scaler::FSR1;

    uint32_t constantSize = _useFsr1 ? sizeof(UpscaleShaderConstants) : sizeof(Constants);
    CreateConstantBuffer(constantSize);

    // 2. Setup Layouts & Pools
    std::vector<VkDescriptorSetLayoutBinding> bindings = { CreateBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                                                           CreateBinding(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
                                                           CreateBinding(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                                                           CreateBinding(3, VK_DESCRIPTOR_TYPE_SAMPLER) };
    CreateLayouts(bindings);

    std::vector<VkDescriptorPoolSize> poolSizes = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, _maxFramesInFlight },
                                                    { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, _maxFramesInFlight },
                                                    { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, _maxFramesInFlight },
                                                    { VK_DESCRIPTOR_TYPE_SAMPLER, _maxFramesInFlight } };

    CreateDescriptorPool(poolSizes, _maxFramesInFlight);
    CreateDescriptorSets(_descriptorSetLayout, _descriptorPool, _descriptorSets);

    // 3. Load Pipeline
    std::vector<char> shaderCode;
    if (_useFsr1)
    {
        shaderCode = std::vector<char>(FSR_EASU_spv, FSR_EASU_spv + sizeof(FSR_EASU_spv));
    }
    else
    {
        if (_upsample)
        {
            shaderCode = std::vector<char>(bcus_spv, bcus_spv + sizeof(bcus_spv));
        }
        else
        {
            switch (scaler)
            {
            case Scaler::Lanczos3:
                shaderCode = std::vector<char>(bcds_lanczos3_spv, bcds_lanczos3_spv + sizeof(bcds_lanczos3_spv));
                break;
            case Scaler::Magic:
                shaderCode = std::vector<char>(bcds_magc_spv, bcds_magc_spv + sizeof(bcds_magc_spv));
                break;
            case Scaler::Bicubic:
            default:
                shaderCode = std::vector<char>(bcds_catmull_spv, bcds_catmull_spv + sizeof(bcds_catmull_spv));
                break;
            }
        }
    }

    if (!CreateComputePipeline(_device, _pipelineLayout, &_pipeline, shaderCode))
    {
        LOG_ERROR("Failed to create pipeline for OS_Vk");
        _init = false;
        return;
    }

    _init = true;
}

bool OS_Vk::Dispatch(VkCommandBuffer InCmdList, const VkImageInfo& InResourceView, const VkImageInfo& OutResourceView)
{
    if (!_init || InCmdList == VK_NULL_HANDLE)
        return false;

    ScopedGpuTime_Vk scopedGpuTime(GpuTime.get(), InCmdList);

    // Update Constants
    FsrEasuCon(fsr1Constants.const0, fsr1Constants.const1, fsr1Constants.const2, fsr1Constants.const3,
               State::Instance().currentFeature->TargetWidth(), State::Instance().currentFeature->TargetHeight(),
               State::Instance().currentFeature->TargetWidth(), State::Instance().currentFeature->TargetHeight(),
               State::Instance().currentFeature->DisplayWidth(), State::Instance().currentFeature->DisplayHeight());

    // EASU only upscales, downscaling stays on the shader's bilinear path
    fsr1Constants.squaredRadius =
        State::Instance().currentFeature->TargetWidth() < State::Instance().currentFeature->DisplayWidth() ? UINT32_MAX
                                                                                                           : 0;

    constants.srcWidth = State::Instance().currentFeature->TargetWidth();
    constants.srcHeight = State::Instance().currentFeature->TargetHeight();
    constants.destWidth = State::Instance().currentFeature->DisplayWidth();
    constants.destHeight = State::Instance().currentFeature->DisplayHeight();

    // Advance Frame Index
    _currentSetIndex = (_currentSetIndex + 1) % _maxFramesInFlight;
    VkDescriptorSet currentSet = _descriptorSets[_currentSetIndex];

    const auto bufferInfo = _useFsr1 ? WriteConstants(&fsr1Constants, sizeof(UpscaleShaderConstants))
                                     : WriteConstants(&constants, sizeof(Constants));

    // Build Descriptor Writes
    VkDescriptorImageInfo sourceInfo { VK_NULL_HANDLE, InResourceView.ImageView,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo destInfo { VK_NULL_HANDLE, OutResourceView.ImageView, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo samplerInfo { _textureSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };

    std::vector<VkWriteDescriptorSet> writes = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 0, 0, 1,
                                                   VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bufferInfo, nullptr },
                                                 { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 1, 0, 1,
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &sourceInfo, nullptr, nullptr },
                                                 { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 2, 0, 1,
                                                   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &destInfo, nullptr, nullptr },
                                                 { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, currentSet, 3, 0, 1,
                                                   VK_DESCRIPTOR_TYPE_SAMPLER, &samplerInfo, nullptr, nullptr } };

    vkUpdateDescriptorSets(_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    vkCmdBindPipeline(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);
    vkCmdBindDescriptorSets(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayout, 0, 1, &currentSet, 0, nullptr);

    // Dispatch
    if (_useFsr1 || _upsample)
    {
        uint32_t groupX = (OutResourceView.Width + 15) / 16;
        uint32_t groupY = (OutResourceView.Height + 15) / 16;
        vkCmdDispatch(InCmdList, groupX, groupY, 1);
    }
    else
    {
        uint32_t groupX = (OutResourceView.Width + 7) / 8;
        uint32_t groupY = (OutResourceView.Height + 7) / 8;
        vkCmdDispatch(InCmdList, groupX, groupY, 1);
    }

    return true;
}
