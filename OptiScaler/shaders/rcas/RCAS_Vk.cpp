#include "pch.h"
#include "RCAS_Vk.h"
#include "precompile/RCAS_Shader_Vk.h"
#include "precompile/da_das_sharpen_Shader_Vk.h"
#include "precompile/da_rcas_sharpen_Shader_Vk.h"
#include <Config.h>
#include <misc/DeferredRelease.h>

#include "precompile/baba_neural_sharpen_Shader_Vk.h"
#include "precompile/opti_sharpen_fp16p_crisp_Shader_Vk.h"
#include "precompile/opti_sharpen_fp16p_crisp_Shader_Vk_Fp16.h"
#include "precompile/opti_sharpen_fp16p_natural_Shader_Vk.h"
#include "precompile/opti_sharpen_fp16p_natural_Shader_Vk_Fp16.h"
#include "precompile/opti_sharpen_fp16p_b50_Shader_Vk.h"
#include "precompile/opti_sharpen_fp16p_b50_Shader_Vk_Fp16.h"
#ifdef OPTI_LIMITER_TEST
#include "precompile/opti_sharpen_fp16p_b50_limiters_Shader_Vk.h"
#endif

static bool SupportsVulkanShaderFloat16(VkPhysicalDevice physicalDevice)
{
    if (physicalDevice == VK_NULL_HANDLE)
        return false;

    VkPhysicalDeviceProperties props {};
    vkGetPhysicalDeviceProperties(physicalDevice, &props);
    if (props.apiVersion < VK_API_VERSION_1_1)
        return false;

    auto vulkanModule = GetModuleHandleA("vulkan-1.dll");
    if (vulkanModule == nullptr)
        return false;

    auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        GetProcAddress(vulkanModule, "vkGetPhysicalDeviceFeatures2"));
    if (getFeatures2 == nullptr)
        return false;

    VkPhysicalDeviceShaderFloat16Int8Features f16Features {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES
    };
    VkPhysicalDeviceFeatures2 features2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f16Features };
    getFeatures2(physicalDevice, &features2);
    return f16Features.shaderFloat16 == VK_TRUE;
}

RCAS_Vk::RCAS_Vk(std::string InName, VkDevice InDevice, VkPhysicalDevice InPhysicalDevice)
    : Shader_Vk(InName, InDevice, InPhysicalDevice)
{
    if (InDevice == VK_NULL_HANDLE)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_FUNC();

    // 1. Setup Standard RCAS (Using Base Resources)
    CreateSampler(VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    CreateConstantBuffer(sizeof(InternalConstants));

    std::vector<VkDescriptorSetLayoutBinding> bindings = { CreateBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                                                           CreateBinding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
                                                           CreateBinding(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
                                                           CreateBinding(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) };
    CreateLayouts(bindings);

    std::vector<VkDescriptorPoolSize> poolSizes = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, _maxFramesInFlight },
                                                    { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                      2 * _maxFramesInFlight },
                                                    { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, _maxFramesInFlight } };
    CreateDescriptorPool(poolSizes, _maxFramesInFlight);
    CreateDescriptorSets(_descriptorSetLayout, _descriptorPool, _descriptorSets);

    // 2. Setup DA & DASDA Shared Resources
    std::vector<VkDescriptorSetLayoutBinding> bindingsDA = {
        CreateBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        CreateBinding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        CreateBinding(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        CreateBinding(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), CreateBinding(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
    };

    VkDescriptorSetLayoutCreateInfo layoutInfoDA {};
    layoutInfoDA.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfoDA.bindingCount = static_cast<uint32_t>(bindingsDA.size());
    layoutInfoDA.pBindings = bindingsDA.data();
    vkCreateDescriptorSetLayout(_device, &layoutInfoDA, nullptr, &_descriptorSetLayoutDA);

    VkPipelineLayoutCreateInfo pipelineLayoutInfoDA {};
    pipelineLayoutInfoDA.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfoDA.setLayoutCount = 1;
    pipelineLayoutInfoDA.pSetLayouts = &_descriptorSetLayoutDA;
    vkCreatePipelineLayout(_device, &pipelineLayoutInfoDA, nullptr, &_pipelineLayoutDA);

    std::vector<VkDescriptorPoolSize> poolSizesDA = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, _maxFramesInFlight },
                                                      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                        3 * _maxFramesInFlight },
                                                      { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, _maxFramesInFlight } };

    VkDescriptorPoolCreateInfo poolInfoDA {};
    poolInfoDA.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfoDA.poolSizeCount = static_cast<uint32_t>(poolSizesDA.size());
    poolInfoDA.pPoolSizes = poolSizesDA.data();
    poolInfoDA.maxSets = _maxFramesInFlight;
    vkCreateDescriptorPool(_device, &poolInfoDA, nullptr, &_descriptorPoolDA);

    // Reuse base class definition to safely allocate descriptor sets
    Shader_Vk::CreateDescriptorSets(_descriptorSetLayoutDA, _descriptorPoolDA, _descriptorSetsDA);

    _constantStrideDA = UniformStride(_physicalDevice, sizeof(InternalConstantsDA));
    const auto bufferSizeDA = _constantStrideDA * _maxFramesInFlight;

    if (Shader_Vk::CreateBufferResource(_device, _physicalDevice, &_constantBufferDA, &_constantBufferMemoryDA,
                                        bufferSizeDA, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
    {
        vkMapMemory(_device, _constantBufferMemoryDA, 0, bufferSizeDA, 0, &_mappedConstantBufferDA);
    }

    // 3. Compile Pipelines
    std::vector<char> shaderCode(rcas_spv, rcas_spv + sizeof(rcas_spv));
    if (!CreateComputePipeline(_device, _pipelineLayout, &_pipeline, shaderCode))
    {
        LOG_ERROR("Failed to create pipeline for RCAS");
        _init = false;
        return;
    }

    std::vector<char> shaderCodeDA(da_rcas_sharpen_spv, da_rcas_sharpen_spv + sizeof(da_rcas_sharpen_spv));
    if (!CreateComputePipeline(_device, _pipelineLayoutDA, &_pipelineDA, shaderCodeDA))
    {
        LOG_ERROR("Failed to create pipeline for DA RCAS");
        _init = false;
        return;
    }

    std::vector<char> shaderCodeDASDA(da_das_sharpen_spv, da_das_sharpen_spv + sizeof(da_das_sharpen_spv));
    if (!CreateComputePipeline(_device, _pipelineLayoutDA, &_pipelineDASDA, shaderCodeDASDA))
    {
        LOG_ERROR("Failed to create pipeline for DASDA RCAS");
        _init = false;
        return;
    }

    // Not fatal, RCAS is used when it fails
    std::vector<char> shaderCodeBaba(baba_neural_sharpen_spv,
                                     baba_neural_sharpen_spv + sizeof(baba_neural_sharpen_spv));
    if (!CreateComputePipeline(_device, _pipelineLayout, &_pipelineBaba, shaderCodeBaba))
    {
        LOG_ERROR("Failed to create pipeline for BaBa Neural, RCAS will be used instead");
        _pipelineBaba = VK_NULL_HANDLE;
    }

    _init = true;
}

RCAS_Vk::~RCAS_Vk()
{
    // Command buffers in flight can still reference these, like the base ones
    DeferredRelease::Enqueue(
        [device = _device, pipelineDA = _pipelineDA, pipelineDASDA = _pipelineDASDA, pipelineBaba = _pipelineBaba,
         pipelinesOpti = _pipelineOpti, descriptorPoolDA = _descriptorPoolDA,
         descriptorSetLayoutDA = _descriptorSetLayoutDA, pipelineLayoutDA = _pipelineLayoutDA,
         constantBufferDA = _constantBufferDA, constantBufferMemoryDA = _constantBufferMemoryDA]()
        {
            if (pipelineDA != VK_NULL_HANDLE)
                vkDestroyPipeline(device, pipelineDA, nullptr);
            if (pipelineDASDA != VK_NULL_HANDLE)
                vkDestroyPipeline(device, pipelineDASDA, nullptr);
            if (pipelineBaba != VK_NULL_HANDLE)
                vkDestroyPipeline(device, pipelineBaba, nullptr);
            for (auto pipelineOpti : pipelinesOpti)
            {
                if (pipelineOpti != VK_NULL_HANDLE)
                    vkDestroyPipeline(device, pipelineOpti, nullptr);
            }
            if (descriptorPoolDA != VK_NULL_HANDLE)
                vkDestroyDescriptorPool(device, descriptorPoolDA, nullptr);
            if (descriptorSetLayoutDA != VK_NULL_HANDLE)
                vkDestroyDescriptorSetLayout(device, descriptorSetLayoutDA, nullptr);
            if (pipelineLayoutDA != VK_NULL_HANDLE)
                vkDestroyPipelineLayout(device, pipelineLayoutDA, nullptr);
            if (constantBufferDA != VK_NULL_HANDLE)
                vkDestroyBuffer(device, constantBufferDA, nullptr);
            if (constantBufferMemoryDA != VK_NULL_HANDLE)
                vkFreeMemory(device, constantBufferMemoryDA, nullptr);
        },
        (uint64_t) _device);
}

void RCAS_Vk::UpdateDescriptorSet(VkDescriptorBufferInfo bufferInfo, int setIndex, VkImageView inputView,
                                  VkImageView motionView, VkImageView outputView)
{
    if (motionView == VK_NULL_HANDLE)
        motionView = inputView;

    VkDescriptorSet descriptorSet = _descriptorSets[setIndex];
    VkDescriptorImageInfo sourceInfo { _textureSampler, inputView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo motionInfo { _textureSampler, motionView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo destInfo { VK_NULL_HANDLE, outputView, VK_IMAGE_LAYOUT_GENERAL };

    std::vector<VkWriteDescriptorSet> writes = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
          nullptr, &bufferInfo, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 1, 0, 1,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sourceInfo, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 2, 0, 1,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &motionInfo, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          &destInfo, nullptr, nullptr }
    };

    vkUpdateDescriptorSets(_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
}

void RCAS_Vk::UpdateDescriptorSetDA(VkDescriptorSet descriptorSet, VkDescriptorBufferInfo bufferInfo,
                                    VkImageView inputView, VkImageView motionView, VkImageView depthView,
                                    VkImageView outputView)
{
    if (motionView == VK_NULL_HANDLE)
        motionView = inputView;

    VkDescriptorImageInfo sourceInfo { _textureSampler, inputView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo motionInfo { _textureSampler, motionView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo depthInfo { _textureSampler, depthView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo destInfo { VK_NULL_HANDLE, outputView, VK_IMAGE_LAYOUT_GENERAL };

    std::vector<VkWriteDescriptorSet> writes = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
          nullptr, &bufferInfo, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 1, 0, 1,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sourceInfo, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 2, 0, 1,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &motionInfo, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 3, 0, 1,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthInfo, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptorSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          &destInfo, nullptr, nullptr }
    };
    vkUpdateDescriptorSets(_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
}

bool RCAS_Vk::DispatchRCAS(VkCommandBuffer InCmdList, RcasConstants InConstants, const VkImageInfo& InResourceInfo,
                           const VkImageInfo& InMotionVectorsInfo, const VkImageInfo& OutResourceInfo)
{
    InternalConstants constants {};
    constants.OutputWidth = OutResourceInfo.Width;
    constants.OutputHeight = OutResourceInfo.Height;
    constants.MotionWidth = InMotionVectorsInfo.Width;
    constants.MotionHeight = InMotionVectorsInfo.Height;
    FillMotionConstants(constants, InConstants);

    _currentSetIndex = (_currentSetIndex + 1) % _maxFramesInFlight;
    UpdateDescriptorSet(WriteConstants(&constants, sizeof(InternalConstants)), _currentSetIndex,
                        InResourceInfo.ImageView, InMotionVectorsInfo.ImageView, OutResourceInfo.ImageView);

    vkCmdBindPipeline(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);
    vkCmdBindDescriptorSets(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayout, 0, 1,
                            &_descriptorSets[_currentSetIndex], 0, nullptr);

    uint32_t groupX = (constants.OutputWidth + 15) / 16;
    uint32_t groupY = (constants.OutputHeight + 15) / 16;
    vkCmdDispatch(InCmdList, groupX, groupY, 1);
    return true;
}

bool RCAS_Vk::EnsureOptiPipeline(OptiVariant InVariant)
{
    auto& pipeline = _pipelineOpti[(size_t) InVariant];

    if (pipeline != VK_NULL_HANDLE)
        return true;

    // Don't try to create it again every frame
    if (_optiPipelineFailed[(size_t) InVariant] || _device == VK_NULL_HANDLE)
        return false;

    std::vector<char> code;
    std::vector<char> codeFp16;

    auto assign = [](std::vector<char>& dst, const auto& spv) { dst.assign(spv, spv + sizeof(spv)); };

    // Vulkan runs the fp16 packed shaders (native OpTypeFloat 16 when supported, cs_6_0 RelaxedPrecision fallback)
    switch (InVariant)
    {
    case OptiVariant::Natural:
        assign(code, opti_sharpen_fp16p_natural_spv);
        assign(codeFp16, opti_sharpen_fp16p_natural_fp16_spv);
        break;
    case OptiVariant::B50:
#ifdef OPTI_LIMITER_TEST
        assign(code, opti_sharpen_fp16p_b50_limiters_spv);
#else
        assign(code, opti_sharpen_fp16p_b50_spv);
        assign(codeFp16, opti_sharpen_fp16p_b50_fp16_spv);
#endif
        break;
    default:
        assign(code, opti_sharpen_fp16p_crisp_spv);
        assign(codeFp16, opti_sharpen_fp16p_crisp_fp16_spv);
        break;
    }

    if (!codeFp16.empty() && SupportsVulkanShaderFloat16(_physicalDevice))
    {
        LOG_INFO("[{0}] Creating OptiSharpen ({1}) pipeline (native FP16)", _name, OptiVariantName(InVariant));

        if (CreateComputePipeline(_device, _pipelineLayout, &pipeline, codeFp16))
            return true;

        LOG_WARN("[{0}] Failed to create native FP16 pipeline for OptiSharpen ({1}), falling back to RelaxedPrecision",
                 _name, OptiVariantName(InVariant));
        pipeline = VK_NULL_HANDLE;
    }

    LOG_INFO("[{0}] Creating OptiSharpen ({1}) pipeline", _name, OptiVariantName(InVariant));

    if (!CreateComputePipeline(_device, _pipelineLayout, &pipeline, code))
    {
        LOG_ERROR("[{0}] Failed to create pipeline for OptiSharpen ({1}), RCAS will be used instead", _name,
                  OptiVariantName(InVariant));
        pipeline = VK_NULL_HANDLE;
        _optiPipelineFailed[(size_t) InVariant] = true;
        return false;
    }

    return true;
}

bool RCAS_Vk::DispatchNeural(SharpenShader InShader, OptiVariant InVariant, VkCommandBuffer InCmdList,
                             RcasConstants InConstants, const VkImageInfo& InResourceInfo,
                             const VkImageInfo& InMotionVectorsInfo, const VkImageInfo& OutResourceInfo)
{
    auto pipeline = InShader == SharpenShader::OptiSharpen ? _pipelineOpti[(size_t) InVariant] : _pipelineBaba;

    InternalConstantsBaba constants {};
    constants.OutputWidth = OutResourceInfo.Width;
    constants.OutputHeight = OutResourceInfo.Height;
    constants.MotionWidth = InMotionVectorsInfo.Width;
    constants.MotionHeight = InMotionVectorsInfo.Height;
    FillMotionConstants(constants, InConstants, InShader);

    _currentSetIndex = (_currentSetIndex + 1) % _maxFramesInFlight;
    UpdateDescriptorSet(WriteConstants(&constants, sizeof(InternalConstantsBaba)), _currentSetIndex,
                        InResourceInfo.ImageView, InMotionVectorsInfo.ImageView, OutResourceInfo.ImageView);

    vkCmdBindPipeline(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayout, 0, 1,
                            &_descriptorSets[_currentSetIndex], 0, nullptr);

    uint32_t groupX = (constants.OutputWidth + 15) / 16;
    uint32_t groupY = (constants.OutputHeight + 15) / 16;
    vkCmdDispatch(InCmdList, groupX, groupY, 1);
    return true;
}

bool RCAS_Vk::DispatchDepthAdaptive(VkCommandBuffer InCmdList, RcasConstants InConstants,
                                    const VkImageInfo& InResourceInfo, const VkImageInfo& InMotionVectorsInfo,
                                    const VkImageInfo& OutResourceInfo, VkImageInfo* InDepthInfo, bool isDAS)
{
    VkPipeline targetPipeline = isDAS ? _pipelineDASDA : _pipelineDA;
    if (InDepthInfo == VK_NULL_HANDLE || targetPipeline == VK_NULL_HANDLE)
        return false;

    InternalConstantsDA constants {};
    constants.OutputWidth = OutResourceInfo.Width;
    constants.OutputHeight = OutResourceInfo.Height;
    constants.MotionWidth = InMotionVectorsInfo.Width;
    constants.MotionHeight = InMotionVectorsInfo.Height;
    constants.DepthWidth = InDepthInfo->Width;
    constants.DepthHeight = InDepthInfo->Height;
    FillMotionConstants(constants, InConstants);

    _currentSetIndex = (_currentSetIndex + 1) % _maxFramesInFlight;

    const VkDescriptorBufferInfo bufferInfo { _constantBufferDA, _constantStrideDA * _currentSetIndex,
                                              sizeof(InternalConstantsDA) };

    if (_mappedConstantBufferDA)
        memcpy((uint8_t*) _mappedConstantBufferDA + bufferInfo.offset, &constants, sizeof(InternalConstantsDA));

    UpdateDescriptorSetDA(_descriptorSetsDA[_currentSetIndex], bufferInfo, InResourceInfo.ImageView,
                          InMotionVectorsInfo.ImageView, InDepthInfo->ImageView, OutResourceInfo.ImageView);

    vkCmdBindPipeline(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, targetPipeline);
    vkCmdBindDescriptorSets(InCmdList, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayoutDA, 0, 1,
                            &_descriptorSetsDA[_currentSetIndex], 0, nullptr);

    uint32_t groupX = (constants.OutputWidth + 15) / 16;
    uint32_t groupY = (constants.OutputHeight + 15) / 16;
    vkCmdDispatch(InCmdList, groupX, groupY, 1);
    return true;
}

bool RCAS_Vk::Dispatch(VkDevice InDevice, VkCommandBuffer InCmdList, RcasConstants InConstants,
                       const VkImageInfo& InResourceInfo, const VkImageInfo& InMotionVectorsInfo,
                       const VkImageInfo& OutResourceInfo, VkImageInfo* InDepthInfo)
{
    if (!_init || InDevice == VK_NULL_HANDLE || InCmdList == VK_NULL_HANDLE ||
        State::Instance().currentFeature == nullptr)
        return false;

    ScopedGpuTime_Vk scopedGpuTime(GpuTime.get(), InCmdList);

    auto sharpnessShader = Config::Instance()->SharpnessShader.value_or_default();

    // Depth aware shaders fall back to plain RCAS without depth
    if (InDepthInfo == nullptr &&
        (sharpnessShader == SharpenShader::DepthAwareDAS || sharpnessShader == SharpenShader::DepthAware))
        sharpnessShader = SharpenShader::RCAS;

    // Read once, the menu can change it meanwhile. FillMotionConstants takes the shader's Model from it.
    _optiModel = OptiModelSetting();
    const auto optiVariant = (OptiVariant) _optiModel;

    // No pipeline for the neural shader, plain RCAS instead
    if ((sharpnessShader == SharpenShader::BabaNeural && _pipelineBaba == VK_NULL_HANDLE) ||
        (sharpnessShader == SharpenShader::OptiSharpen && !EnsureOptiPipeline(optiVariant)))
    {
        if (!_neuralFallbackLogged)
        {
            LOG_WARN("Selected neural sharpening isn't available for Vulkan, using RCAS");
            _neuralFallbackLogged = true;
        }

        sharpnessShader = SharpenShader::RCAS;
    }

    SetTimedShader(sharpnessShader, optiVariant);

    if (sharpnessShader == SharpenShader::DepthAwareDAS)
    {
        return DispatchDepthAdaptive(InCmdList, InConstants, InResourceInfo, InMotionVectorsInfo, OutResourceInfo,
                                     InDepthInfo, true);
    }
    else if (sharpnessShader == SharpenShader::DepthAware)
    {
        return DispatchDepthAdaptive(InCmdList, InConstants, InResourceInfo, InMotionVectorsInfo, OutResourceInfo,
                                     InDepthInfo, false);
    }
    else if (sharpnessShader == SharpenShader::BabaNeural || sharpnessShader == SharpenShader::OptiSharpen)
    {
        return DispatchNeural(sharpnessShader, optiVariant, InCmdList, InConstants, InResourceInfo, InMotionVectorsInfo,
                              OutResourceInfo);
    }
    else if (sharpnessShader == SharpenShader::RCAS)
    {
        return DispatchRCAS(InCmdList, InConstants, InResourceInfo, InMotionVectorsInfo, OutResourceInfo);
    }

    return false;
}
