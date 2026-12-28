// SPDX-License-Identifier: MIT
// Copyright 2015-2026 The Khronos Group Inc.
// Written by generate_vulkan_features.py from vk.xml of version 1.4.370, don't edit

// Name, sType, first member, number of members
constexpr VulkanFeatureStruct kStructs[] = {
    { "VkPhysicalDevice16BitStorageFeatures", 1000083000, 0, 4 },
    { "VkPhysicalDevice4444FormatsFeaturesEXT", 1000340000, 4, 2 },
    { "VkPhysicalDevice8BitStorageFeatures", 1000177000, 6, 3 },
    { "VkPhysicalDeviceASTCDecodeFeaturesEXT", 1000067001, 9, 1 },
    { "VkPhysicalDeviceAccelerationStructureFeaturesKHR", 1000150013, 10, 5 },
    { "VkPhysicalDeviceAddressBindingReportFeaturesEXT", 1000354000, 15, 1 },
    { "VkPhysicalDeviceAmigoProfilingFeaturesSEC", 1000485000, 16, 1 },
    { "VkPhysicalDeviceAntiLagFeaturesAMD", 1000476000, 17, 1 },
    { "VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT", 1000524000, 18, 1 },
    { "VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT", 1000339000, 19, 1 },
    { "VkPhysicalDeviceBlendOperationAdvancedFeaturesEXT", 1000148000, 20, 1 },
    { "VkPhysicalDeviceBorderColorSwizzleFeaturesEXT", 1000411000, 21, 2 },
    { "VkPhysicalDeviceBufferDeviceAddressAllocationAlignmentFeaturesVALVE", 1000709000, 23, 1 },
    { "VkPhysicalDeviceBufferDeviceAddressFeatures", 1000257000, 24, 3 },
    { "VkPhysicalDeviceBufferDeviceAddressFeaturesEXT", 1000244000, 27, 3 },
    { "VkPhysicalDeviceClusterAccelerationStructureFeaturesNV", 1000569000, 30, 1 },
    { "VkPhysicalDeviceClusterCullingShaderFeaturesHUAWEI", 1000404000, 31, 2 },
    { "VkPhysicalDeviceCoherentMemoryFeaturesAMD", 1000229000, 33, 1 },
    { "VkPhysicalDeviceColorWriteEnableFeaturesEXT", 1000381000, 34, 1 },
    { "VkPhysicalDeviceCommandBufferInheritanceFeaturesNV", 1000559000, 35, 1 },
    { "VkPhysicalDeviceComputeOccupancyPriorityFeaturesNV", 1000645001, 36, 1 },
    { "VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR", 1000201000, 37, 2 },
    { "VkPhysicalDeviceConditionalRenderingFeaturesEXT", 1000081001, 39, 2 },
    { "VkPhysicalDeviceCooperativeMatrix2FeaturesNV", 1000593000, 41, 7 },
    { "VkPhysicalDeviceCooperativeMatrixConversionFeaturesQCOM", 1000172000, 48, 1 },
    { "VkPhysicalDeviceCooperativeMatrixDecodeVectorFeaturesNV", 1000689000, 49, 1 },
    { "VkPhysicalDeviceCooperativeMatrixFeaturesKHR", 1000506000, 50, 2 },
    { "VkPhysicalDeviceCooperativeMatrixFeaturesNV", 1000249000, 52, 2 },
    { "VkPhysicalDeviceCooperativeMatrixLayoutsFeaturesARM", 1000670000, 54, 1 },
    { "VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT", 1000659000, 55, 5 },
    { "VkPhysicalDeviceCooperativeVectorFeaturesEXT", 1000699000, 60, 3 },
    { "VkPhysicalDeviceCooperativeVectorFeaturesNV", 1000491000, 63, 2 },
    { "VkPhysicalDeviceCopyMemoryIndirectFeaturesKHR", 1000549000, 65, 2 },
    { "VkPhysicalDeviceCopyMemoryIndirectFeaturesNV", 1000426000, 67, 1 },
    { "VkPhysicalDeviceCornerSampledImageFeaturesNV", 1000050000, 68, 1 },
    { "VkPhysicalDeviceCoverageReductionModeFeaturesNV", 1000250000, 69, 1 },
    { "VkPhysicalDeviceCubicClampFeaturesQCOM", 1000521000, 70, 1 },
    { "VkPhysicalDeviceCubicWeightsFeaturesQCOM", 1000519001, 71, 1 },
    { "VkPhysicalDeviceCudaKernelLaunchFeaturesNV", 1000307003, 72, 1 },
    { "VkPhysicalDeviceCustomBorderColorFeaturesEXT", 1000287002, 73, 2 },
    { "VkPhysicalDeviceCustomResolveFeaturesEXT", 1000628000, 75, 1 },
    { "VkPhysicalDeviceDataGraphFeaturesARM", 1000507006, 76, 5 },
    { "VkPhysicalDeviceDataGraphModelFeaturesQCOM", 1000629000, 81, 1 },
    { "VkPhysicalDeviceDataGraphNeuralAcceleratorStatisticsFeaturesARM", 1000676002, 82, 1 },
    { "VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM", 1000631000, 83, 1 },
    { "VkPhysicalDeviceDedicatedAllocationImageAliasingFeaturesNV", 1000240000, 84, 1 },
    { "VkPhysicalDeviceDenseGeometryFormatFeaturesAMDX", 1000478000, 85, 1 },
    { "VkPhysicalDeviceDepthBiasControlFeaturesEXT", 1000283000, 86, 4 },
    { "VkPhysicalDeviceDepthClampControlFeaturesEXT", 1000582000, 90, 1 },
    { "VkPhysicalDeviceDepthClampZeroOneFeaturesKHR", 1000421000, 91, 1 },
    { "VkPhysicalDeviceDepthClipControlFeaturesEXT", 1000355000, 92, 1 },
    { "VkPhysicalDeviceDepthClipEnableFeaturesEXT", 1000102000, 93, 1 },
    { "VkPhysicalDeviceDescriptorBufferFeaturesEXT", 1000316002, 94, 4 },
    { "VkPhysicalDeviceDescriptorBufferTensorFeaturesARM", 1000460018, 98, 1 },
    { "VkPhysicalDeviceDescriptorHeapFeaturesEXT", 1000135009, 99, 2 },
    { "VkPhysicalDeviceDescriptorIndexingFeatures", 1000161001, 101, 20 },
    { "VkPhysicalDeviceDescriptorPoolOverallocationFeaturesNV", 1000546000, 121, 1 },
    { "VkPhysicalDeviceDescriptorSetHostMappingFeaturesVALVE", 1000420000, 122, 1 },
    { "VkPhysicalDeviceDeviceAddressCommandsFeaturesKHR", 1000318006, 123, 1 },
    { "VkPhysicalDeviceDeviceGeneratedCommandsComputeFeaturesNV", 1000428000, 124, 3 },
    { "VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT", 1000572000, 127, 2 },
    { "VkPhysicalDeviceDeviceGeneratedCommandsFeaturesNV", 1000277007, 129, 1 },
    { "VkPhysicalDeviceDeviceMemoryReportFeaturesEXT", 1000284000, 130, 1 },
    { "VkPhysicalDeviceDiagnosticsConfigFeaturesNV", 1000300000, 131, 1 },
    { "VkPhysicalDeviceDisplacementMicromapFeaturesNV", 1000397000, 132, 1 },
    { "VkPhysicalDeviceDynamicRenderingFeatures", 1000044003, 133, 1 },
    { "VkPhysicalDeviceDynamicRenderingLocalReadFeatures", 1000232000, 134, 1 },
    { "VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT", 1000499000, 135, 1 },
    { "VkPhysicalDeviceElapsedTimerQueryFeaturesQCOM", 1000173000, 136, 1 },
    { "VkPhysicalDeviceExclusiveScissorFeaturesNV", 1000205002, 137, 1 },
    { "VkPhysicalDeviceExtendedDynamicState2FeaturesEXT", 1000377000, 138, 3 },
    { "VkPhysicalDeviceExtendedDynamicState3FeaturesEXT", 1000455000, 141, 31 },
    { "VkPhysicalDeviceExtendedDynamicStateFeaturesEXT", 1000267000, 172, 1 },
    { "VkPhysicalDeviceExtendedFlagsFeaturesKHR", 1000668004, 173, 1 },
    { "VkPhysicalDeviceExtendedSparseAddressSpaceFeaturesNV", 1000492000, 174, 1 },
    { "VkPhysicalDeviceExternalFormatResolveFeaturesANDROID", 1000468000, 175, 1 },
    { "VkPhysicalDeviceExternalMemoryRDMAFeaturesNV", 1000371001, 176, 1 },
    { "VkPhysicalDeviceExternalMemoryScreenBufferFeaturesQNX", 1000529004, 177, 1 },
    { "VkPhysicalDeviceExternalSemaphoreDrmSyncobjFeaturesEXT", 1000677000, 178, 1 },
    { "VkPhysicalDeviceFaultFeaturesEXT", 1000341000, 179, 2 },
    { "VkPhysicalDeviceFaultFeaturesKHR", 1000573000, 181, 4 },
    { "VkPhysicalDeviceFeatures", 1000059000, 185, 55 },
    { "VkPhysicalDeviceFormatPackFeaturesARM", 1000609000, 240, 1 },
    { "VkPhysicalDeviceFragmentDensityMap2FeaturesEXT", 1000332000, 241, 1 },
    { "VkPhysicalDeviceFragmentDensityMapFeaturesEXT", 1000218000, 242, 3 },
    { "VkPhysicalDeviceFragmentDensityMapLayeredFeaturesVALVE", 1000611000, 245, 1 },
    { "VkPhysicalDeviceFragmentDensityMapOffsetFeaturesEXT", 1000425000, 246, 1 },
    { "VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR", 1000203000, 247, 1 },
    { "VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT", 1000251000, 248, 3 },
    { "VkPhysicalDeviceFragmentShadingRateEnumsFeaturesNV", 1000326001, 251, 3 },
    { "VkPhysicalDeviceFragmentShadingRateFeaturesKHR", 1000226003, 254, 3 },
    { "VkPhysicalDeviceFrameBoundaryFeaturesEXT", 1000375000, 257, 1 },
    { "VkPhysicalDeviceGlobalPriorityQueryFeatures", 1000388000, 258, 1 },
    { "VkPhysicalDeviceGpaFeaturesAMD", 1000133000, 259, 4 },
    { "VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT", 1000320000, 263, 1 },
    { "VkPhysicalDeviceHdrSmpteSt209450FeaturesGOOGLE", 1000718000, 264, 1 },
    { "VkPhysicalDeviceHdrVividFeaturesHUAWEI", 1000590000, 265, 1 },
    { "VkPhysicalDeviceHostImageCopyFeatures", 1000270000, 266, 1 },
    { "VkPhysicalDeviceHostQueryResetFeatures", 1000261000, 267, 1 },
    { "VkPhysicalDeviceImage2DViewOf3DFeaturesEXT", 1000393000, 268, 2 },
    { "VkPhysicalDeviceImageAlignmentControlFeaturesMESA", 1000575000, 270, 1 },
    { "VkPhysicalDeviceImageCompressionControlFeaturesEXT", 1000338000, 271, 1 },
    { "VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT", 1000437000, 272, 1 },
    { "VkPhysicalDeviceImageProcessing2FeaturesQCOM", 1000518000, 273, 1 },
    { "VkPhysicalDeviceImageProcessing3FeaturesQCOM", 1000303000, 274, 3 },
    { "VkPhysicalDeviceImageProcessingFeaturesQCOM", 1000440000, 277, 3 },
    { "VkPhysicalDeviceImageRobustnessFeatures", 1000335000, 280, 1 },
    { "VkPhysicalDeviceImageSlicedViewOf3DFeaturesEXT", 1000418000, 281, 1 },
    { "VkPhysicalDeviceImageTilingControlFeaturesEXT", 1000687000, 282, 1 },
    { "VkPhysicalDeviceImageViewMinLodFeaturesEXT", 1000391000, 283, 1 },
    { "VkPhysicalDeviceImagelessFramebufferFeatures", 1000108000, 284, 1 },
    { "VkPhysicalDeviceIndexTypeUint8Features", 1000265000, 285, 1 },
    { "VkPhysicalDeviceInheritedViewportScissorFeaturesNV", 1000278000, 286, 1 },
    { "VkPhysicalDeviceInlineUniformBlockFeatures", 1000138000, 287, 2 },
    { "VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR", 1000504000, 289, 1 },
    { "VkPhysicalDeviceInvocationMaskFeaturesHUAWEI", 1000370000, 290, 1 },
    { "VkPhysicalDeviceLegacyDitheringFeaturesEXT", 1000465000, 291, 1 },
    { "VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT", 1000495000, 292, 1 },
    { "VkPhysicalDeviceLineRasterizationFeatures", 1000259000, 293, 6 },
    { "VkPhysicalDeviceLinearColorAttachmentFeaturesNV", 1000430000, 299, 1 },
    { "VkPhysicalDeviceMaintenance10FeaturesKHR", 1000630000, 300, 1 },
    { "VkPhysicalDeviceMaintenance11FeaturesKHR", 1000657000, 301, 1 },
    { "VkPhysicalDeviceMaintenance12FeaturesKHR", 1000680000, 302, 1 },
    { "VkPhysicalDeviceMaintenance4Features", 1000413000, 303, 1 },
    { "VkPhysicalDeviceMaintenance5Features", 1000470000, 304, 1 },
    { "VkPhysicalDeviceMaintenance6Features", 1000545000, 305, 1 },
    { "VkPhysicalDeviceMaintenance7FeaturesKHR", 1000562000, 306, 1 },
    { "VkPhysicalDeviceMaintenance8FeaturesKHR", 1000574000, 307, 1 },
    { "VkPhysicalDeviceMaintenance9FeaturesKHR", 1000584000, 308, 1 },
    { "VkPhysicalDeviceMapMemoryPlacedFeaturesEXT", 1000272000, 309, 3 },
    { "VkPhysicalDeviceMemoryDecompressionFeaturesEXT", 1000427000, 312, 1 },
    { "VkPhysicalDeviceMemoryPriorityFeaturesEXT", 1000238000, 313, 1 },
    { "VkPhysicalDeviceMeshShaderFeaturesEXT", 1000328000, 314, 5 },
    { "VkPhysicalDeviceMeshShaderFeaturesNV", 1000202000, 319, 2 },
    { "VkPhysicalDeviceMultiDrawFeaturesEXT", 1000392000, 321, 1 },
    { "VkPhysicalDeviceMultiLevelAccelerationStructureFeaturesAMDX", 1000648000, 322, 1 },
    { "VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT", 1000376000, 323, 1 },
    { "VkPhysicalDeviceMultisampledRenderToSwapchainFeaturesEXT", 1000616000, 324, 1 },
    { "VkPhysicalDeviceMultiviewFeatures", 1000053001, 325, 3 },
    { "VkPhysicalDeviceMultiviewPerViewRenderAreasFeaturesQCOM", 1000510000, 328, 1 },
    { "VkPhysicalDeviceMultiviewPerViewViewportsFeaturesQCOM", 1000488000, 329, 1 },
    { "VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT", 1000351000, 330, 1 },
    { "VkPhysicalDeviceNestedCommandBufferFeaturesEXT", 1000451000, 331, 3 },
    { "VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT", 1000422000, 334, 1 },
    { "VkPhysicalDeviceOpacityMicromapFeaturesEXT", 1000396005, 335, 3 },
    { "VkPhysicalDeviceOpacityMicromapFeaturesKHR", 1000623000, 338, 1 },
    { "VkPhysicalDeviceOpticalFlowFeaturesNV", 1000464000, 339, 1 },
    { "VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT", 1000412000, 340, 1 },
    { "VkPhysicalDevicePartitionedAccelerationStructureFeaturesNV", 1000570000, 341, 1 },
    { "VkPhysicalDevicePerStageDescriptorSetFeaturesNV", 1000516000, 342, 2 },
    { "VkPhysicalDevicePerformanceCountersByRegionFeaturesARM", 1000605000, 344, 1 },
    { "VkPhysicalDevicePerformanceQueryFeaturesKHR", 1000116000, 345, 2 },
    { "VkPhysicalDevicePipelineBinaryFeaturesKHR", 1000483000, 347, 1 },
    { "VkPhysicalDevicePipelineCacheIncrementalModeFeaturesSEC", 1000637000, 348, 1 },
    { "VkPhysicalDevicePipelineCreationCacheControlFeatures", 1000297000, 349, 1 },
    { "VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR", 1000269000, 350, 1 },
    { "VkPhysicalDevicePipelineLibraryGroupHandlesFeaturesKHR", 1000498000, 351, 1 },
    { "VkPhysicalDevicePipelineOpacityMicromapFeaturesARM", 1000596000, 352, 1 },
    { "VkPhysicalDevicePipelinePropertiesFeaturesEXT", 1000372001, 353, 1 },
    { "VkPhysicalDevicePipelineProtectedAccessFeatures", 1000466000, 354, 1 },
    { "VkPhysicalDevicePipelineRobustnessFeatures", 1000068001, 355, 1 },
    { "VkPhysicalDevicePresentBarrierFeaturesNV", 1000292000, 356, 1 },
    { "VkPhysicalDevicePresentId2FeaturesKHR", 1000479002, 357, 1 },
    { "VkPhysicalDevicePresentIdFeaturesKHR", 1000294001, 358, 1 },
    { "VkPhysicalDevicePresentMeteringFeaturesNV", 1000613001, 359, 1 },
    { "VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR", 1000361000, 360, 1 },
    { "VkPhysicalDevicePresentTimingFeaturesEXT", 1000208000, 361, 3 },
    { "VkPhysicalDevicePresentWait2FeaturesKHR", 1000480001, 364, 1 },
    { "VkPhysicalDevicePresentWaitFeaturesKHR", 1000248000, 365, 1 },
    { "VkPhysicalDevicePrimitiveRestartIndexFeaturesEXT", 1000678000, 366, 1 },
    { "VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT", 1000356000, 367, 2 },
    { "VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT", 1000382000, 369, 3 },
    { "VkPhysicalDevicePrivateDataBaseHandleFeaturesNV", 1000707000, 372, 1 },
    { "VkPhysicalDevicePrivateDataFeatures", 1000295000, 373, 1 },
    { "VkPhysicalDeviceProtectedMemoryFeatures", 1000145001, 374, 1 },
    { "VkPhysicalDeviceProvokingVertexFeaturesEXT", 1000254000, 375, 2 },
    { "VkPhysicalDevicePushConstantBankFeaturesNV", 1000580001, 377, 1 },
    { "VkPhysicalDeviceQueuePerfHintFeaturesQCOM", 1000302001, 378, 1 },
    { "VkPhysicalDeviceRGBA10X6FormatsFeaturesEXT", 1000344000, 379, 1 },
    { "VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT", 1000342000, 380, 3 },
    { "VkPhysicalDeviceRawAccessChainsFeaturesNV", 1000555000, 383, 1 },
    { "VkPhysicalDeviceRayQueryFeaturesKHR", 1000348013, 384, 1 },
    { "VkPhysicalDeviceRayTracingInvocationReorderFeaturesEXT", 1000581000, 385, 1 },
    { "VkPhysicalDeviceRayTracingInvocationReorderFeaturesNV", 1000490000, 386, 1 },
    { "VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV", 1000429008, 387, 2 },
    { "VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR", 1000386000, 389, 2 },
    { "VkPhysicalDeviceRayTracingMotionBlurFeaturesNV", 1000327001, 391, 2 },
    { "VkPhysicalDeviceRayTracingPipelineFeaturesKHR", 1000347000, 393, 5 },
    { "VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR", 1000481000, 398, 1 },
    { "VkPhysicalDeviceRayTracingValidationFeaturesNV", 1000568000, 399, 1 },
    { "VkPhysicalDeviceRelaxedLineRasterizationFeaturesIMG", 1000110000, 400, 1 },
    { "VkPhysicalDeviceRenderPassStripedFeaturesARM", 1000424000, 401, 1 },
    { "VkPhysicalDeviceRepresentativeFragmentTestFeaturesNV", 1000166000, 402, 1 },
    { "VkPhysicalDeviceRobustness2FeaturesKHR", 1000286000, 403, 3 },
    { "VkPhysicalDeviceSamplerYcbcrConversionFeatures", 1000156004, 406, 1 },
    { "VkPhysicalDeviceScalarBlockLayoutFeatures", 1000221000, 407, 1 },
    { "VkPhysicalDeviceSchedulingControlsFeaturesARM", 1000417001, 408, 1 },
    { "VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures", 1000241000, 409, 1 },
    { "VkPhysicalDeviceShader64BitIndexingFeaturesEXT", 1000627000, 410, 1 },
    { "VkPhysicalDeviceShaderAbortFeaturesKHR", 1000233000, 411, 1 },
    { "VkPhysicalDeviceShaderAtomicFloat16VectorFeaturesNV", 1000563000, 412, 1 },
    { "VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT", 1000273000, 413, 12 },
    { "VkPhysicalDeviceShaderAtomicFloatFeaturesEXT", 1000260000, 425, 12 },
    { "VkPhysicalDeviceShaderAtomicInt64Features", 1000180000, 437, 2 },
    { "VkPhysicalDeviceShaderBfloat16FeaturesKHR", 1000141000, 439, 3 },
    { "VkPhysicalDeviceShaderClockFeaturesKHR", 1000181000, 442, 2 },
    { "VkPhysicalDeviceShaderConstantDataFeaturesKHR", 1000231000, 444, 1 },
    { "VkPhysicalDeviceShaderCoreBuiltinsFeaturesARM", 1000497000, 445, 1 },
    { "VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures", 1000276000, 446, 1 },
    { "VkPhysicalDeviceShaderDrawParametersFeatures", 1000063000, 447, 1 },
    { "VkPhysicalDeviceShaderEarlyAndLateFragmentTestsFeaturesAMD", 1000321000, 448, 1 },
    { "VkPhysicalDeviceShaderEarlyAndLateFragmentTestsFeaturesEXT", 1000705000, 449, 1 },
    { "VkPhysicalDeviceShaderEnqueueFeaturesAMDX", 1000134000, 450, 2 },
    { "VkPhysicalDeviceShaderExpectAssumeFeatures", 1000544000, 452, 1 },
    { "VkPhysicalDeviceShaderFloat16Int8Features", 1000082000, 453, 2 },
    { "VkPhysicalDeviceShaderFloat8FeaturesEXT", 1000567000, 455, 2 },
    { "VkPhysicalDeviceShaderFloatControls2Features", 1000528000, 457, 1 },
    { "VkPhysicalDeviceShaderFmaFeaturesKHR", 1000579000, 458, 3 },
    { "VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT", 1000234000, 461, 2 },
    { "VkPhysicalDeviceShaderImageFootprintFeaturesNV", 1000204000, 463, 1 },
    { "VkPhysicalDeviceShaderInstrumentationFeaturesARM", 1000607000, 464, 1 },
    { "VkPhysicalDeviceShaderIntegerDotProductFeatures", 1000280000, 465, 1 },
    { "VkPhysicalDeviceShaderIntegerFunctions2FeaturesINTEL", 1000209000, 466, 1 },
    { "VkPhysicalDeviceShaderLongVectorFeaturesEXT", 1000635000, 467, 1 },
    { "VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR", 1000434000, 468, 1 },
    { "VkPhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE", 1000673000, 469, 4 },
    { "VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT", 1000462000, 473, 1 },
    { "VkPhysicalDeviceShaderMultipleWaitQueuesFeaturesQCOM", 1000304000, 474, 1 },
    { "VkPhysicalDeviceShaderOCPMicroscalingTypesFeaturesEXT", 1000672000, 475, 4 },
    { "VkPhysicalDeviceShaderObjectFeaturesEXT", 1000482000, 479, 1 },
    { "VkPhysicalDeviceShaderQuadControlFeaturesKHR", 1000235000, 480, 1 },
    { "VkPhysicalDeviceShaderRelaxedExtendedInstructionFeaturesKHR", 1000558000, 481, 1 },
    { "VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT", 1000564000, 482, 1 },
    { "VkPhysicalDeviceShaderSMBuiltinsFeaturesNV", 1000154000, 483, 1 },
    { "VkPhysicalDeviceShaderSplitBarrierFeaturesEXT", 1000305000, 484, 1 },
    { "VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures", 1000175000, 485, 1 },
    { "VkPhysicalDeviceShaderSubgroupPartitionedFeaturesEXT", 1000662000, 486, 1 },
    { "VkPhysicalDeviceShaderSubgroupRotateFeatures", 1000416000, 487, 2 },
    { "VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR", 1000323000, 489, 1 },
    { "VkPhysicalDeviceShaderTerminateInvocationFeatures", 1000215000, 490, 1 },
    { "VkPhysicalDeviceShaderTileImageFeaturesEXT", 1000395000, 491, 3 },
    { "VkPhysicalDeviceShaderUniformBufferUnsizedArrayFeaturesEXT", 1000642000, 494, 1 },
    { "VkPhysicalDeviceShaderUntypedPointersFeaturesKHR", 1000387000, 495, 1 },
    { "VkPhysicalDeviceShadingRateImageFeaturesNV", 1000164001, 496, 2 },
    { "VkPhysicalDeviceSubgroupSizeControlFeatures", 1000225002, 498, 2 },
    { "VkPhysicalDeviceSubpassMergeFeedbackFeaturesEXT", 1000458000, 500, 1 },
    { "VkPhysicalDeviceSubpassShadingFeaturesHUAWEI", 1000369001, 501, 1 },
    { "VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR", 1000275000, 502, 1 },
    { "VkPhysicalDeviceSynchronization2Features", 1000314007, 503, 1 },
    { "VkPhysicalDeviceTensorFeaturesARM", 1000460009, 504, 6 },
    { "VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT", 1000281000, 510, 1 },
    { "VkPhysicalDeviceTextureCompressionASTC3DFeaturesEXT", 1000288000, 511, 1 },
    { "VkPhysicalDeviceTextureCompressionASTCHDRFeatures", 1000066000, 512, 1 },
    { "VkPhysicalDeviceThrottleHintFeaturesSEC", 1000674000, 513, 1 },
    { "VkPhysicalDeviceTileMemoryHeapFeaturesQCOM", 1000547000, 514, 1 },
    { "VkPhysicalDeviceTilePropertiesFeaturesQCOM", 1000484000, 515, 1 },
    { "VkPhysicalDeviceTileShadingFeaturesQCOM", 1000309000, 516, 14 },
    { "VkPhysicalDeviceTimelineSemaphoreFeatures", 1000207000, 530, 1 },
    { "VkPhysicalDeviceTransformFeedbackFeaturesEXT", 1000028000, 531, 2 },
    { "VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR", 1000527000, 533, 2 },
    { "VkPhysicalDeviceUniformBufferStandardLayoutFeatures", 1000253000, 535, 1 },
    { "VkPhysicalDeviceVariablePointersFeatures", 1000120000, 536, 2 },
    { "VkPhysicalDeviceVertexAddressBindingUnrestrictedFeaturesEXT", 1000679000, 538, 1 },
    { "VkPhysicalDeviceVertexAttributeDivisorFeatures", 1000190002, 539, 2 },
    { "VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT", 1000608000, 541, 1 },
    { "VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT", 1000352000, 542, 1 },
    { "VkPhysicalDeviceVideoDecodeVP9FeaturesKHR", 1000514000, 543, 1 },
    { "VkPhysicalDeviceVideoEncodeAV1FeaturesKHR", 1000513004, 544, 1 },
    { "VkPhysicalDeviceVideoEncodeFeedback2FeaturesKHR", 1000598000, 545, 1 },
    { "VkPhysicalDeviceVideoEncodeIntraRefreshFeaturesKHR", 1000552004, 546, 1 },
    { "VkPhysicalDeviceVideoEncodeQuantizationMapFeaturesKHR", 1000553009, 547, 1 },
    { "VkPhysicalDeviceVideoEncodeRgbConversionFeaturesVALVE", 1000390000, 548, 1 },
    { "VkPhysicalDeviceVideoMaintenance1FeaturesKHR", 1000515000, 549, 1 },
    { "VkPhysicalDeviceVideoMaintenance2FeaturesKHR", 1000586000, 550, 1 },
    { "VkPhysicalDeviceVulkan11Features", 49, 551, 12 },
    { "VkPhysicalDeviceVulkan12Features", 51, 563, 47 },
    { "VkPhysicalDeviceVulkan13Features", 53, 610, 15 },
    { "VkPhysicalDeviceVulkan14Features", 55, 625, 21 },
    { "VkPhysicalDeviceVulkanMemoryModelFeatures", 1000211000, 646, 3 },
    { "VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR", 1000336000, 649, 4 },
    { "VkPhysicalDeviceYcbcr2Plane444FormatsFeaturesEXT", 1000330000, 653, 1 },
    { "VkPhysicalDeviceYcbcrDegammaFeaturesQCOM", 1000520000, 654, 1 },
    { "VkPhysicalDeviceYcbcrImageArraysFeaturesEXT", 1000252000, 655, 1 },
    { "VkPhysicalDeviceYcbcrImageMipmapsFeaturesNV", 1000714000, 656, 1 },
    { "VkPhysicalDeviceZeroInitializeDeviceMemoryFeaturesEXT", 1000620000, 657, 1 },
    { "VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures", 1000325000, 658, 1 },
};

// Name, the combined struct (VkPhysicalDeviceVulkan12Features...) that has it as well or -1, its index in there
constexpr Member kMembers[] = {
    // VkPhysicalDevice16BitStorageFeatures
    { "storageBuffer16BitAccess", 274, 0 },
    { "uniformAndStorageBuffer16BitAccess", 274, 1 },
    { "storagePushConstant16", 274, 2 },
    { "storageInputOutput16", 274, 3 },
    // VkPhysicalDevice4444FormatsFeaturesEXT
    { "formatA4R4G4B4", -1, 0 },
    { "formatA4B4G4R4", -1, 0 },
    // VkPhysicalDevice8BitStorageFeatures
    { "storageBuffer8BitAccess", 275, 2 },
    { "uniformAndStorageBuffer8BitAccess", 275, 3 },
    { "storagePushConstant8", 275, 4 },
    // VkPhysicalDeviceASTCDecodeFeaturesEXT
    { "decodeModeSharedExponent", -1, 0 },
    // VkPhysicalDeviceAccelerationStructureFeaturesKHR
    { "accelerationStructure", -1, 0 },
    { "accelerationStructureCaptureReplay", -1, 0 },
    { "accelerationStructureIndirectBuild", -1, 0 },
    { "accelerationStructureHostCommands", -1, 0 },
    { "descriptorBindingAccelerationStructureUpdateAfterBind", -1, 0 },
    // VkPhysicalDeviceAddressBindingReportFeaturesEXT
    { "reportAddressBinding", -1, 0 },
    // VkPhysicalDeviceAmigoProfilingFeaturesSEC
    { "amigoProfiling", -1, 0 },
    // VkPhysicalDeviceAntiLagFeaturesAMD
    { "antiLag", -1, 0 },
    // VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT
    { "attachmentFeedbackLoopDynamicState", -1, 0 },
    // VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT
    { "attachmentFeedbackLoopLayout", -1, 0 },
    // VkPhysicalDeviceBlendOperationAdvancedFeaturesEXT
    { "advancedBlendCoherentOperations", -1, 0 },
    // VkPhysicalDeviceBorderColorSwizzleFeaturesEXT
    { "borderColorSwizzle", -1, 0 },
    { "borderColorSwizzleFromImage", -1, 0 },
    // VkPhysicalDeviceBufferDeviceAddressAllocationAlignmentFeaturesVALVE
    { "bufferDeviceAddressAllocationAlignment", -1, 0 },
    // VkPhysicalDeviceBufferDeviceAddressFeatures
    { "bufferDeviceAddress", 275, 38 },
    { "bufferDeviceAddressCaptureReplay", 275, 39 },
    { "bufferDeviceAddressMultiDevice", 275, 40 },
    // VkPhysicalDeviceBufferDeviceAddressFeaturesEXT
    { "bufferDeviceAddress", -1, 0 },
    { "bufferDeviceAddressCaptureReplay", -1, 0 },
    { "bufferDeviceAddressMultiDevice", -1, 0 },
    // VkPhysicalDeviceClusterAccelerationStructureFeaturesNV
    { "clusterAccelerationStructure", -1, 0 },
    // VkPhysicalDeviceClusterCullingShaderFeaturesHUAWEI
    { "clustercullingShader", -1, 0 },
    { "multiviewClusterCullingShader", -1, 0 },
    // VkPhysicalDeviceCoherentMemoryFeaturesAMD
    { "deviceCoherentMemory", -1, 0 },
    // VkPhysicalDeviceColorWriteEnableFeaturesEXT
    { "colorWriteEnable", -1, 0 },
    // VkPhysicalDeviceCommandBufferInheritanceFeaturesNV
    { "commandBufferInheritance", -1, 0 },
    // VkPhysicalDeviceComputeOccupancyPriorityFeaturesNV
    { "computeOccupancyPriority", -1, 0 },
    // VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR
    { "computeDerivativeGroupQuads", -1, 0 },
    { "computeDerivativeGroupLinear", -1, 0 },
    // VkPhysicalDeviceConditionalRenderingFeaturesEXT
    { "conditionalRendering", -1, 0 },
    { "inheritedConditionalRendering", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrix2FeaturesNV
    { "cooperativeMatrixWorkgroupScope", -1, 0 },
    { "cooperativeMatrixFlexibleDimensions", -1, 0 },
    { "cooperativeMatrixReductions", -1, 0 },
    { "cooperativeMatrixConversions", -1, 0 },
    { "cooperativeMatrixPerElementOperations", -1, 0 },
    { "cooperativeMatrixTensorAddressing", -1, 0 },
    { "cooperativeMatrixBlockLoads", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrixConversionFeaturesQCOM
    { "cooperativeMatrixConversion", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrixDecodeVectorFeaturesNV
    { "cooperativeMatrixDecodeVector", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrixFeaturesKHR
    { "cooperativeMatrix", -1, 0 },
    { "cooperativeMatrixRobustBufferAccess", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrixFeaturesNV
    { "cooperativeMatrix", -1, 0 },
    { "cooperativeMatrixRobustBufferAccess", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrixLayoutsFeaturesARM
    { "cooperativeMatrixArmLayouts", -1, 0 },
    // VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT
    { "cooperativeMatrixProperties2", -1, 0 },
    { "cooperativeMatrixReductions", -1, 0 },
    { "cooperativeMatrixConversions", -1, 0 },
    { "cooperativeMatrixPerElementOperations", -1, 0 },
    { "cooperativeMatrixGetCoordinate", -1, 0 },
    // VkPhysicalDeviceCooperativeVectorFeaturesEXT
    { "cooperativeVector", -1, 0 },
    { "cooperativeVectorTraining", -1, 0 },
    { "cooperativeVectorRobustBufferAccess", -1, 0 },
    // VkPhysicalDeviceCooperativeVectorFeaturesNV
    { "cooperativeVector", -1, 0 },
    { "cooperativeVectorTraining", -1, 0 },
    // VkPhysicalDeviceCopyMemoryIndirectFeaturesKHR
    { "indirectMemoryCopy", -1, 0 },
    { "indirectMemoryToImageCopy", -1, 0 },
    // VkPhysicalDeviceCopyMemoryIndirectFeaturesNV
    { "indirectCopy", -1, 0 },
    // VkPhysicalDeviceCornerSampledImageFeaturesNV
    { "cornerSampledImage", -1, 0 },
    // VkPhysicalDeviceCoverageReductionModeFeaturesNV
    { "coverageReductionMode", -1, 0 },
    // VkPhysicalDeviceCubicClampFeaturesQCOM
    { "cubicRangeClamp", -1, 0 },
    // VkPhysicalDeviceCubicWeightsFeaturesQCOM
    { "selectableCubicWeights", -1, 0 },
    // VkPhysicalDeviceCudaKernelLaunchFeaturesNV
    { "cudaKernelLaunchFeatures", -1, 0 },
    // VkPhysicalDeviceCustomBorderColorFeaturesEXT
    { "customBorderColors", -1, 0 },
    { "customBorderColorWithoutFormat", -1, 0 },
    // VkPhysicalDeviceCustomResolveFeaturesEXT
    { "customResolve", -1, 0 },
    // VkPhysicalDeviceDataGraphFeaturesARM
    { "dataGraph", -1, 0 },
    { "dataGraphUpdateAfterBind", -1, 0 },
    { "dataGraphSpecializationConstants", -1, 0 },
    { "dataGraphDescriptorBuffer", -1, 0 },
    { "dataGraphShaderModule", -1, 0 },
    // VkPhysicalDeviceDataGraphModelFeaturesQCOM
    { "dataGraphModel", -1, 0 },
    // VkPhysicalDeviceDataGraphNeuralAcceleratorStatisticsFeaturesARM
    { "dataGraphNeuralAcceleratorStatistics", -1, 0 },
    // VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM
    { "dataGraphOpticalFlow", -1, 0 },
    // VkPhysicalDeviceDedicatedAllocationImageAliasingFeaturesNV
    { "dedicatedAllocationImageAliasing", -1, 0 },
    // VkPhysicalDeviceDenseGeometryFormatFeaturesAMDX
    { "denseGeometryFormat", -1, 0 },
    // VkPhysicalDeviceDepthBiasControlFeaturesEXT
    { "depthBiasControl", -1, 0 },
    { "leastRepresentableValueForceUnormRepresentation", -1, 0 },
    { "floatRepresentation", -1, 0 },
    { "depthBiasExact", -1, 0 },
    // VkPhysicalDeviceDepthClampControlFeaturesEXT
    { "depthClampControl", -1, 0 },
    // VkPhysicalDeviceDepthClampZeroOneFeaturesKHR
    { "depthClampZeroOne", -1, 0 },
    // VkPhysicalDeviceDepthClipControlFeaturesEXT
    { "depthClipControl", -1, 0 },
    // VkPhysicalDeviceDepthClipEnableFeaturesEXT
    { "depthClipEnable", -1, 0 },
    // VkPhysicalDeviceDescriptorBufferFeaturesEXT
    { "descriptorBuffer", -1, 0 },
    { "descriptorBufferCaptureReplay", -1, 0 },
    { "descriptorBufferImageLayoutIgnored", -1, 0 },
    { "descriptorBufferPushDescriptors", -1, 0 },
    // VkPhysicalDeviceDescriptorBufferTensorFeaturesARM
    { "descriptorBufferTensorDescriptors", -1, 0 },
    // VkPhysicalDeviceDescriptorHeapFeaturesEXT
    { "descriptorHeap", -1, 0 },
    { "descriptorHeapCaptureReplay", -1, 0 },
    // VkPhysicalDeviceDescriptorIndexingFeatures
    { "shaderInputAttachmentArrayDynamicIndexing", 275, 10 },
    { "shaderUniformTexelBufferArrayDynamicIndexing", 275, 11 },
    { "shaderStorageTexelBufferArrayDynamicIndexing", 275, 12 },
    { "shaderUniformBufferArrayNonUniformIndexing", 275, 13 },
    { "shaderSampledImageArrayNonUniformIndexing", 275, 14 },
    { "shaderStorageBufferArrayNonUniformIndexing", 275, 15 },
    { "shaderStorageImageArrayNonUniformIndexing", 275, 16 },
    { "shaderInputAttachmentArrayNonUniformIndexing", 275, 17 },
    { "shaderUniformTexelBufferArrayNonUniformIndexing", 275, 18 },
    { "shaderStorageTexelBufferArrayNonUniformIndexing", 275, 19 },
    { "descriptorBindingUniformBufferUpdateAfterBind", 275, 20 },
    { "descriptorBindingSampledImageUpdateAfterBind", 275, 21 },
    { "descriptorBindingStorageImageUpdateAfterBind", 275, 22 },
    { "descriptorBindingStorageBufferUpdateAfterBind", 275, 23 },
    { "descriptorBindingUniformTexelBufferUpdateAfterBind", 275, 24 },
    { "descriptorBindingStorageTexelBufferUpdateAfterBind", 275, 25 },
    { "descriptorBindingUpdateUnusedWhilePending", 275, 26 },
    { "descriptorBindingPartiallyBound", 275, 27 },
    { "descriptorBindingVariableDescriptorCount", 275, 28 },
    { "runtimeDescriptorArray", 275, 29 },
    // VkPhysicalDeviceDescriptorPoolOverallocationFeaturesNV
    { "descriptorPoolOverallocation", -1, 0 },
    // VkPhysicalDeviceDescriptorSetHostMappingFeaturesVALVE
    { "descriptorSetHostMapping", -1, 0 },
    // VkPhysicalDeviceDeviceAddressCommandsFeaturesKHR
    { "deviceAddressCommands", -1, 0 },
    // VkPhysicalDeviceDeviceGeneratedCommandsComputeFeaturesNV
    { "deviceGeneratedCompute", -1, 0 },
    { "deviceGeneratedComputePipelines", -1, 0 },
    { "deviceGeneratedComputeCaptureReplay", -1, 0 },
    // VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT
    { "deviceGeneratedCommands", -1, 0 },
    { "dynamicGeneratedPipelineLayout", -1, 0 },
    // VkPhysicalDeviceDeviceGeneratedCommandsFeaturesNV
    { "deviceGeneratedCommands", -1, 0 },
    // VkPhysicalDeviceDeviceMemoryReportFeaturesEXT
    { "deviceMemoryReport", -1, 0 },
    // VkPhysicalDeviceDiagnosticsConfigFeaturesNV
    { "diagnosticsConfig", -1, 0 },
    // VkPhysicalDeviceDisplacementMicromapFeaturesNV
    { "displacementMicromap", -1, 0 },
    // VkPhysicalDeviceDynamicRenderingFeatures
    { "dynamicRendering", 276, 12 },
    // VkPhysicalDeviceDynamicRenderingLocalReadFeatures
    { "dynamicRenderingLocalRead", 277, 14 },
    // VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT
    { "dynamicRenderingUnusedAttachments", -1, 0 },
    // VkPhysicalDeviceElapsedTimerQueryFeaturesQCOM
    { "elapsedTimerQuery", -1, 0 },
    // VkPhysicalDeviceExclusiveScissorFeaturesNV
    { "exclusiveScissor", -1, 0 },
    // VkPhysicalDeviceExtendedDynamicState2FeaturesEXT
    { "extendedDynamicState2", -1, 0 },
    { "extendedDynamicState2LogicOp", -1, 0 },
    { "extendedDynamicState2PatchControlPoints", -1, 0 },
    // VkPhysicalDeviceExtendedDynamicState3FeaturesEXT
    { "extendedDynamicState3TessellationDomainOrigin", -1, 0 },
    { "extendedDynamicState3DepthClampEnable", -1, 0 },
    { "extendedDynamicState3PolygonMode", -1, 0 },
    { "extendedDynamicState3RasterizationSamples", -1, 0 },
    { "extendedDynamicState3SampleMask", -1, 0 },
    { "extendedDynamicState3AlphaToCoverageEnable", -1, 0 },
    { "extendedDynamicState3AlphaToOneEnable", -1, 0 },
    { "extendedDynamicState3LogicOpEnable", -1, 0 },
    { "extendedDynamicState3ColorBlendEnable", -1, 0 },
    { "extendedDynamicState3ColorBlendEquation", -1, 0 },
    { "extendedDynamicState3ColorWriteMask", -1, 0 },
    { "extendedDynamicState3RasterizationStream", -1, 0 },
    { "extendedDynamicState3ConservativeRasterizationMode", -1, 0 },
    { "extendedDynamicState3ExtraPrimitiveOverestimationSize", -1, 0 },
    { "extendedDynamicState3DepthClipEnable", -1, 0 },
    { "extendedDynamicState3SampleLocationsEnable", -1, 0 },
    { "extendedDynamicState3ColorBlendAdvanced", -1, 0 },
    { "extendedDynamicState3ProvokingVertexMode", -1, 0 },
    { "extendedDynamicState3LineRasterizationMode", -1, 0 },
    { "extendedDynamicState3LineStippleEnable", -1, 0 },
    { "extendedDynamicState3DepthClipNegativeOneToOne", -1, 0 },
    { "extendedDynamicState3ViewportWScalingEnable", -1, 0 },
    { "extendedDynamicState3ViewportSwizzle", -1, 0 },
    { "extendedDynamicState3CoverageToColorEnable", -1, 0 },
    { "extendedDynamicState3CoverageToColorLocation", -1, 0 },
    { "extendedDynamicState3CoverageModulationMode", -1, 0 },
    { "extendedDynamicState3CoverageModulationTableEnable", -1, 0 },
    { "extendedDynamicState3CoverageModulationTable", -1, 0 },
    { "extendedDynamicState3CoverageReductionMode", -1, 0 },
    { "extendedDynamicState3RepresentativeFragmentTestEnable", -1, 0 },
    { "extendedDynamicState3ShadingRateImageEnable", -1, 0 },
    // VkPhysicalDeviceExtendedDynamicStateFeaturesEXT
    { "extendedDynamicState", -1, 0 },
    // VkPhysicalDeviceExtendedFlagsFeaturesKHR
    { "extendedFlags", -1, 0 },
    // VkPhysicalDeviceExtendedSparseAddressSpaceFeaturesNV
    { "extendedSparseAddressSpace", -1, 0 },
    // VkPhysicalDeviceExternalFormatResolveFeaturesANDROID
    { "externalFormatResolve", -1, 0 },
    // VkPhysicalDeviceExternalMemoryRDMAFeaturesNV
    { "externalMemoryRDMA", -1, 0 },
    // VkPhysicalDeviceExternalMemoryScreenBufferFeaturesQNX
    { "screenBufferImport", -1, 0 },
    // VkPhysicalDeviceExternalSemaphoreDrmSyncobjFeaturesEXT
    { "externalSemaphoreDrmSyncobj", -1, 0 },
    // VkPhysicalDeviceFaultFeaturesEXT
    { "deviceFault", -1, 0 },
    { "deviceFaultVendorBinary", -1, 0 },
    // VkPhysicalDeviceFaultFeaturesKHR
    { "deviceFault", -1, 0 },
    { "deviceFaultVendorBinary", -1, 0 },
    { "deviceFaultReportMasked", -1, 0 },
    { "deviceFaultDeviceLostOnMasked", -1, 0 },
    // VkPhysicalDeviceFeatures
    { "robustBufferAccess", -1, 0 },
    { "fullDrawIndexUint32", -1, 0 },
    { "imageCubeArray", -1, 0 },
    { "independentBlend", -1, 0 },
    { "geometryShader", -1, 0 },
    { "tessellationShader", -1, 0 },
    { "sampleRateShading", -1, 0 },
    { "dualSrcBlend", -1, 0 },
    { "logicOp", -1, 0 },
    { "multiDrawIndirect", -1, 0 },
    { "drawIndirectFirstInstance", -1, 0 },
    { "depthClamp", -1, 0 },
    { "depthBiasClamp", -1, 0 },
    { "fillModeNonSolid", -1, 0 },
    { "depthBounds", -1, 0 },
    { "wideLines", -1, 0 },
    { "largePoints", -1, 0 },
    { "alphaToOne", -1, 0 },
    { "multiViewport", -1, 0 },
    { "samplerAnisotropy", -1, 0 },
    { "textureCompressionETC2", -1, 0 },
    { "textureCompressionASTC_LDR", -1, 0 },
    { "textureCompressionBC", -1, 0 },
    { "occlusionQueryPrecise", -1, 0 },
    { "pipelineStatisticsQuery", -1, 0 },
    { "vertexPipelineStoresAndAtomics", -1, 0 },
    { "fragmentStoresAndAtomics", -1, 0 },
    { "shaderTessellationAndGeometryPointSize", -1, 0 },
    { "shaderImageGatherExtended", -1, 0 },
    { "shaderStorageImageExtendedFormats", -1, 0 },
    { "shaderStorageImageMultisample", -1, 0 },
    { "shaderStorageImageReadWithoutFormat", -1, 0 },
    { "shaderStorageImageWriteWithoutFormat", -1, 0 },
    { "shaderUniformBufferArrayDynamicIndexing", -1, 0 },
    { "shaderSampledImageArrayDynamicIndexing", -1, 0 },
    { "shaderStorageBufferArrayDynamicIndexing", -1, 0 },
    { "shaderStorageImageArrayDynamicIndexing", -1, 0 },
    { "shaderClipDistance", -1, 0 },
    { "shaderCullDistance", -1, 0 },
    { "shaderFloat64", -1, 0 },
    { "shaderInt64", -1, 0 },
    { "shaderInt16", -1, 0 },
    { "shaderResourceResidency", -1, 0 },
    { "shaderResourceMinLod", -1, 0 },
    { "sparseBinding", -1, 0 },
    { "sparseResidencyBuffer", -1, 0 },
    { "sparseResidencyImage2D", -1, 0 },
    { "sparseResidencyImage3D", -1, 0 },
    { "sparseResidency2Samples", -1, 0 },
    { "sparseResidency4Samples", -1, 0 },
    { "sparseResidency8Samples", -1, 0 },
    { "sparseResidency16Samples", -1, 0 },
    { "sparseResidencyAliased", -1, 0 },
    { "variableMultisampleRate", -1, 0 },
    { "inheritedQueries", -1, 0 },
    // VkPhysicalDeviceFormatPackFeaturesARM
    { "formatPack", -1, 0 },
    // VkPhysicalDeviceFragmentDensityMap2FeaturesEXT
    { "fragmentDensityMapDeferred", -1, 0 },
    // VkPhysicalDeviceFragmentDensityMapFeaturesEXT
    { "fragmentDensityMap", -1, 0 },
    { "fragmentDensityMapDynamic", -1, 0 },
    { "fragmentDensityMapNonSubsampledImages", -1, 0 },
    // VkPhysicalDeviceFragmentDensityMapLayeredFeaturesVALVE
    { "fragmentDensityMapLayered", -1, 0 },
    // VkPhysicalDeviceFragmentDensityMapOffsetFeaturesEXT
    { "fragmentDensityMapOffset", -1, 0 },
    // VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR
    { "fragmentShaderBarycentric", -1, 0 },
    // VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT
    { "fragmentShaderSampleInterlock", -1, 0 },
    { "fragmentShaderPixelInterlock", -1, 0 },
    { "fragmentShaderShadingRateInterlock", -1, 0 },
    // VkPhysicalDeviceFragmentShadingRateEnumsFeaturesNV
    { "fragmentShadingRateEnums", -1, 0 },
    { "supersampleFragmentShadingRates", -1, 0 },
    { "noInvocationFragmentShadingRates", -1, 0 },
    // VkPhysicalDeviceFragmentShadingRateFeaturesKHR
    { "pipelineFragmentShadingRate", -1, 0 },
    { "primitiveFragmentShadingRate", -1, 0 },
    { "attachmentFragmentShadingRate", -1, 0 },
    // VkPhysicalDeviceFrameBoundaryFeaturesEXT
    { "frameBoundary", -1, 0 },
    // VkPhysicalDeviceGlobalPriorityQueryFeatures
    { "globalPriorityQuery", 277, 0 },
    // VkPhysicalDeviceGpaFeaturesAMD
    { "perfCounters", -1, 0 },
    { "streamingPerfCounters", -1, 0 },
    { "sqThreadTracing", -1, 0 },
    { "clockModes", -1, 0 },
    // VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT
    { "graphicsPipelineLibrary", -1, 0 },
    // VkPhysicalDeviceHdrSmpteSt209450FeaturesGOOGLE
    { "hdrSmpteSt209450", -1, 0 },
    // VkPhysicalDeviceHdrVividFeaturesHUAWEI
    { "hdrVivid", -1, 0 },
    // VkPhysicalDeviceHostImageCopyFeatures
    { "hostImageCopy", 277, 19 },
    // VkPhysicalDeviceHostQueryResetFeatures
    { "hostQueryReset", 275, 36 },
    // VkPhysicalDeviceImage2DViewOf3DFeaturesEXT
    { "image2DViewOf3D", -1, 0 },
    { "sampler2DViewOf3D", -1, 0 },
    // VkPhysicalDeviceImageAlignmentControlFeaturesMESA
    { "imageAlignmentControl", -1, 0 },
    // VkPhysicalDeviceImageCompressionControlFeaturesEXT
    { "imageCompressionControl", -1, 0 },
    // VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT
    { "imageCompressionControlSwapchain", -1, 0 },
    // VkPhysicalDeviceImageProcessing2FeaturesQCOM
    { "textureBlockMatch2", -1, 0 },
    // VkPhysicalDeviceImageProcessing3FeaturesQCOM
    { "imageGatherLinear", -1, 0 },
    { "imageGatherExtendedModes", -1, 0 },
    { "blockMatchExtendedClampToEdge", -1, 0 },
    // VkPhysicalDeviceImageProcessingFeaturesQCOM
    { "textureSampleWeighted", -1, 0 },
    { "textureBoxFilter", -1, 0 },
    { "textureBlockMatch", -1, 0 },
    // VkPhysicalDeviceImageRobustnessFeatures
    { "robustImageAccess", 276, 0 },
    // VkPhysicalDeviceImageSlicedViewOf3DFeaturesEXT
    { "imageSlicedViewOf3D", -1, 0 },
    // VkPhysicalDeviceImageTilingControlFeaturesEXT
    { "imageTilingControl", -1, 0 },
    // VkPhysicalDeviceImageViewMinLodFeaturesEXT
    { "minLod", -1, 0 },
    // VkPhysicalDeviceImagelessFramebufferFeatures
    { "imagelessFramebuffer", 275, 32 },
    // VkPhysicalDeviceIndexTypeUint8Features
    { "indexTypeUint8", 277, 13 },
    // VkPhysicalDeviceInheritedViewportScissorFeaturesNV
    { "inheritedViewportScissor2D", -1, 0 },
    // VkPhysicalDeviceInlineUniformBlockFeatures
    { "inlineUniformBlock", 276, 1 },
    { "descriptorBindingInlineUniformBlockUpdateAfterBind", 276, 2 },
    // VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR
    { "internallySynchronizedQueues", -1, 0 },
    // VkPhysicalDeviceInvocationMaskFeaturesHUAWEI
    { "invocationMask", -1, 0 },
    // VkPhysicalDeviceLegacyDitheringFeaturesEXT
    { "legacyDithering", -1, 0 },
    // VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT
    { "legacyVertexAttributes", -1, 0 },
    // VkPhysicalDeviceLineRasterizationFeatures
    { "rectangularLines", 277, 5 },
    { "bresenhamLines", 277, 6 },
    { "smoothLines", 277, 7 },
    { "stippledRectangularLines", 277, 8 },
    { "stippledBresenhamLines", 277, 9 },
    { "stippledSmoothLines", 277, 10 },
    // VkPhysicalDeviceLinearColorAttachmentFeaturesNV
    { "linearColorAttachment", -1, 0 },
    // VkPhysicalDeviceMaintenance10FeaturesKHR
    { "maintenance10", -1, 0 },
    // VkPhysicalDeviceMaintenance11FeaturesKHR
    { "maintenance11", -1, 0 },
    // VkPhysicalDeviceMaintenance12FeaturesKHR
    { "maintenance12", -1, 0 },
    // VkPhysicalDeviceMaintenance4Features
    { "maintenance4", 276, 14 },
    // VkPhysicalDeviceMaintenance5Features
    { "maintenance5", 277, 15 },
    // VkPhysicalDeviceMaintenance6Features
    { "maintenance6", 277, 16 },
    // VkPhysicalDeviceMaintenance7FeaturesKHR
    { "maintenance7", -1, 0 },
    // VkPhysicalDeviceMaintenance8FeaturesKHR
    { "maintenance8", -1, 0 },
    // VkPhysicalDeviceMaintenance9FeaturesKHR
    { "maintenance9", -1, 0 },
    // VkPhysicalDeviceMapMemoryPlacedFeaturesEXT
    { "memoryMapPlaced", -1, 0 },
    { "memoryMapRangePlaced", -1, 0 },
    { "memoryUnmapReserve", -1, 0 },
    // VkPhysicalDeviceMemoryDecompressionFeaturesEXT
    { "memoryDecompression", -1, 0 },
    // VkPhysicalDeviceMemoryPriorityFeaturesEXT
    { "memoryPriority", -1, 0 },
    // VkPhysicalDeviceMeshShaderFeaturesEXT
    { "taskShader", -1, 0 },
    { "meshShader", -1, 0 },
    { "multiviewMeshShader", -1, 0 },
    { "primitiveFragmentShadingRateMeshShader", -1, 0 },
    { "meshShaderQueries", -1, 0 },
    // VkPhysicalDeviceMeshShaderFeaturesNV
    { "taskShader", -1, 0 },
    { "meshShader", -1, 0 },
    // VkPhysicalDeviceMultiDrawFeaturesEXT
    { "multiDraw", -1, 0 },
    // VkPhysicalDeviceMultiLevelAccelerationStructureFeaturesAMDX
    { "multiLevelAccelerationStructure", -1, 0 },
    // VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT
    { "multisampledRenderToSingleSampled", -1, 0 },
    // VkPhysicalDeviceMultisampledRenderToSwapchainFeaturesEXT
    { "multisampledRenderToSwapchain", -1, 0 },
    // VkPhysicalDeviceMultiviewFeatures
    { "multiview", 274, 4 },
    { "multiviewGeometryShader", 274, 5 },
    { "multiviewTessellationShader", 274, 6 },
    // VkPhysicalDeviceMultiviewPerViewRenderAreasFeaturesQCOM
    { "multiviewPerViewRenderAreas", -1, 0 },
    // VkPhysicalDeviceMultiviewPerViewViewportsFeaturesQCOM
    { "multiviewPerViewViewports", -1, 0 },
    // VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT
    { "mutableDescriptorType", -1, 0 },
    // VkPhysicalDeviceNestedCommandBufferFeaturesEXT
    { "nestedCommandBuffer", -1, 0 },
    { "nestedCommandBufferRendering", -1, 0 },
    { "nestedCommandBufferSimultaneousUse", -1, 0 },
    // VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT
    { "nonSeamlessCubeMap", -1, 0 },
    // VkPhysicalDeviceOpacityMicromapFeaturesEXT
    { "micromap", -1, 0 },
    { "micromapCaptureReplay", -1, 0 },
    { "micromapHostCommands", -1, 0 },
    // VkPhysicalDeviceOpacityMicromapFeaturesKHR
    { "micromap", -1, 0 },
    // VkPhysicalDeviceOpticalFlowFeaturesNV
    { "opticalFlow", -1, 0 },
    // VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT
    { "pageableDeviceLocalMemory", -1, 0 },
    // VkPhysicalDevicePartitionedAccelerationStructureFeaturesNV
    { "partitionedAccelerationStructure", -1, 0 },
    // VkPhysicalDevicePerStageDescriptorSetFeaturesNV
    { "perStageDescriptorSet", -1, 0 },
    { "dynamicPipelineLayout", -1, 0 },
    // VkPhysicalDevicePerformanceCountersByRegionFeaturesARM
    { "performanceCountersByRegion", -1, 0 },
    // VkPhysicalDevicePerformanceQueryFeaturesKHR
    { "performanceCounterQueryPools", -1, 0 },
    { "performanceCounterMultipleQueryPools", -1, 0 },
    // VkPhysicalDevicePipelineBinaryFeaturesKHR
    { "pipelineBinaries", -1, 0 },
    // VkPhysicalDevicePipelineCacheIncrementalModeFeaturesSEC
    { "pipelineCacheIncrementalMode", -1, 0 },
    // VkPhysicalDevicePipelineCreationCacheControlFeatures
    { "pipelineCreationCacheControl", 276, 3 },
    // VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR
    { "pipelineExecutableInfo", -1, 0 },
    // VkPhysicalDevicePipelineLibraryGroupHandlesFeaturesKHR
    { "pipelineLibraryGroupHandles", -1, 0 },
    // VkPhysicalDevicePipelineOpacityMicromapFeaturesARM
    { "pipelineOpacityMicromap", -1, 0 },
    // VkPhysicalDevicePipelinePropertiesFeaturesEXT
    { "pipelinePropertiesIdentifier", -1, 0 },
    // VkPhysicalDevicePipelineProtectedAccessFeatures
    { "pipelineProtectedAccess", 277, 17 },
    // VkPhysicalDevicePipelineRobustnessFeatures
    { "pipelineRobustness", 277, 18 },
    // VkPhysicalDevicePresentBarrierFeaturesNV
    { "presentBarrier", -1, 0 },
    // VkPhysicalDevicePresentId2FeaturesKHR
    { "presentId2", -1, 0 },
    // VkPhysicalDevicePresentIdFeaturesKHR
    { "presentId", -1, 0 },
    // VkPhysicalDevicePresentMeteringFeaturesNV
    { "presentMetering", -1, 0 },
    // VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR
    { "presentModeFifoLatestReady", -1, 0 },
    // VkPhysicalDevicePresentTimingFeaturesEXT
    { "presentTiming", -1, 0 },
    { "presentAtAbsoluteTime", -1, 0 },
    { "presentAtRelativeTime", -1, 0 },
    // VkPhysicalDevicePresentWait2FeaturesKHR
    { "presentWait2", -1, 0 },
    // VkPhysicalDevicePresentWaitFeaturesKHR
    { "presentWait", -1, 0 },
    // VkPhysicalDevicePrimitiveRestartIndexFeaturesEXT
    { "primitiveRestartIndex", -1, 0 },
    // VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT
    { "primitiveTopologyListRestart", -1, 0 },
    { "primitiveTopologyPatchListRestart", -1, 0 },
    // VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT
    { "primitivesGeneratedQuery", -1, 0 },
    { "primitivesGeneratedQueryWithRasterizerDiscard", -1, 0 },
    { "primitivesGeneratedQueryWithNonZeroStreams", -1, 0 },
    // VkPhysicalDevicePrivateDataBaseHandleFeaturesNV
    { "privateDataBaseHandle", -1, 0 },
    // VkPhysicalDevicePrivateDataFeatures
    { "privateData", 276, 4 },
    // VkPhysicalDeviceProtectedMemoryFeatures
    { "protectedMemory", 274, 9 },
    // VkPhysicalDeviceProvokingVertexFeaturesEXT
    { "provokingVertexLast", -1, 0 },
    { "transformFeedbackPreservesProvokingVertex", -1, 0 },
    // VkPhysicalDevicePushConstantBankFeaturesNV
    { "pushConstantBank", -1, 0 },
    // VkPhysicalDeviceQueuePerfHintFeaturesQCOM
    { "queuePerfHint", -1, 0 },
    // VkPhysicalDeviceRGBA10X6FormatsFeaturesEXT
    { "formatRgba10x6WithoutYCbCrSampler", -1, 0 },
    // VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT
    { "rasterizationOrderColorAttachmentAccess", -1, 0 },
    { "rasterizationOrderDepthAttachmentAccess", -1, 0 },
    { "rasterizationOrderStencilAttachmentAccess", -1, 0 },
    // VkPhysicalDeviceRawAccessChainsFeaturesNV
    { "shaderRawAccessChains", -1, 0 },
    // VkPhysicalDeviceRayQueryFeaturesKHR
    { "rayQuery", -1, 0 },
    // VkPhysicalDeviceRayTracingInvocationReorderFeaturesEXT
    { "rayTracingInvocationReorder", -1, 0 },
    // VkPhysicalDeviceRayTracingInvocationReorderFeaturesNV
    { "rayTracingInvocationReorder", -1, 0 },
    // VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV
    { "spheres", -1, 0 },
    { "linearSweptSpheres", -1, 0 },
    // VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR
    { "rayTracingMaintenance1", -1, 0 },
    { "rayTracingPipelineTraceRaysIndirect2", -1, 0 },
    // VkPhysicalDeviceRayTracingMotionBlurFeaturesNV
    { "rayTracingMotionBlur", -1, 0 },
    { "rayTracingMotionBlurPipelineTraceRaysIndirect", -1, 0 },
    // VkPhysicalDeviceRayTracingPipelineFeaturesKHR
    { "rayTracingPipeline", -1, 0 },
    { "rayTracingPipelineShaderGroupHandleCaptureReplay", -1, 0 },
    { "rayTracingPipelineShaderGroupHandleCaptureReplayMixed", -1, 0 },
    { "rayTracingPipelineTraceRaysIndirect", -1, 0 },
    { "rayTraversalPrimitiveCulling", -1, 0 },
    // VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR
    { "rayTracingPositionFetch", -1, 0 },
    // VkPhysicalDeviceRayTracingValidationFeaturesNV
    { "rayTracingValidation", -1, 0 },
    // VkPhysicalDeviceRelaxedLineRasterizationFeaturesIMG
    { "relaxedLineRasterization", -1, 0 },
    // VkPhysicalDeviceRenderPassStripedFeaturesARM
    { "renderPassStriped", -1, 0 },
    // VkPhysicalDeviceRepresentativeFragmentTestFeaturesNV
    { "representativeFragmentTest", -1, 0 },
    // VkPhysicalDeviceRobustness2FeaturesKHR
    { "robustBufferAccess2", -1, 0 },
    { "robustImageAccess2", -1, 0 },
    { "nullDescriptor", -1, 0 },
    // VkPhysicalDeviceSamplerYcbcrConversionFeatures
    { "samplerYcbcrConversion", 274, 10 },
    // VkPhysicalDeviceScalarBlockLayoutFeatures
    { "scalarBlockLayout", 275, 31 },
    // VkPhysicalDeviceSchedulingControlsFeaturesARM
    { "schedulingControls", -1, 0 },
    // VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures
    { "separateDepthStencilLayouts", 275, 35 },
    // VkPhysicalDeviceShader64BitIndexingFeaturesEXT
    { "shader64BitIndexing", -1, 0 },
    // VkPhysicalDeviceShaderAbortFeaturesKHR
    { "shaderAbort", -1, 0 },
    // VkPhysicalDeviceShaderAtomicFloat16VectorFeaturesNV
    { "shaderFloat16VectorAtomics", -1, 0 },
    // VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT
    { "shaderBufferFloat16Atomics", -1, 0 },
    { "shaderBufferFloat16AtomicAdd", -1, 0 },
    { "shaderBufferFloat16AtomicMinMax", -1, 0 },
    { "shaderBufferFloat32AtomicMinMax", -1, 0 },
    { "shaderBufferFloat64AtomicMinMax", -1, 0 },
    { "shaderSharedFloat16Atomics", -1, 0 },
    { "shaderSharedFloat16AtomicAdd", -1, 0 },
    { "shaderSharedFloat16AtomicMinMax", -1, 0 },
    { "shaderSharedFloat32AtomicMinMax", -1, 0 },
    { "shaderSharedFloat64AtomicMinMax", -1, 0 },
    { "shaderImageFloat32AtomicMinMax", -1, 0 },
    { "sparseImageFloat32AtomicMinMax", -1, 0 },
    // VkPhysicalDeviceShaderAtomicFloatFeaturesEXT
    { "shaderBufferFloat32Atomics", -1, 0 },
    { "shaderBufferFloat32AtomicAdd", -1, 0 },
    { "shaderBufferFloat64Atomics", -1, 0 },
    { "shaderBufferFloat64AtomicAdd", -1, 0 },
    { "shaderSharedFloat32Atomics", -1, 0 },
    { "shaderSharedFloat32AtomicAdd", -1, 0 },
    { "shaderSharedFloat64Atomics", -1, 0 },
    { "shaderSharedFloat64AtomicAdd", -1, 0 },
    { "shaderImageFloat32Atomics", -1, 0 },
    { "shaderImageFloat32AtomicAdd", -1, 0 },
    { "sparseImageFloat32Atomics", -1, 0 },
    { "sparseImageFloat32AtomicAdd", -1, 0 },
    // VkPhysicalDeviceShaderAtomicInt64Features
    { "shaderBufferInt64Atomics", 275, 5 },
    { "shaderSharedInt64Atomics", 275, 6 },
    // VkPhysicalDeviceShaderBfloat16FeaturesKHR
    { "shaderBFloat16Type", -1, 0 },
    { "shaderBFloat16DotProduct", -1, 0 },
    { "shaderBFloat16CooperativeMatrix", -1, 0 },
    // VkPhysicalDeviceShaderClockFeaturesKHR
    { "shaderSubgroupClock", -1, 0 },
    { "shaderDeviceClock", -1, 0 },
    // VkPhysicalDeviceShaderConstantDataFeaturesKHR
    { "shaderConstantData", -1, 0 },
    // VkPhysicalDeviceShaderCoreBuiltinsFeaturesARM
    { "shaderCoreBuiltins", -1, 0 },
    // VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures
    { "shaderDemoteToHelperInvocation", 276, 5 },
    // VkPhysicalDeviceShaderDrawParametersFeatures
    { "shaderDrawParameters", 274, 11 },
    // VkPhysicalDeviceShaderEarlyAndLateFragmentTestsFeaturesAMD
    { "shaderEarlyAndLateFragmentTests", -1, 0 },
    // VkPhysicalDeviceShaderEarlyAndLateFragmentTestsFeaturesEXT
    { "shaderEarlyAndLateFragmentTests", -1, 0 },
    // VkPhysicalDeviceShaderEnqueueFeaturesAMDX
    { "shaderEnqueue", -1, 0 },
    { "shaderMeshEnqueue", -1, 0 },
    // VkPhysicalDeviceShaderExpectAssumeFeatures
    { "shaderExpectAssume", 277, 4 },
    // VkPhysicalDeviceShaderFloat16Int8Features
    { "shaderFloat16", 275, 7 },
    { "shaderInt8", 275, 8 },
    // VkPhysicalDeviceShaderFloat8FeaturesEXT
    { "shaderFloat8", -1, 0 },
    { "shaderFloat8CooperativeMatrix", -1, 0 },
    // VkPhysicalDeviceShaderFloatControls2Features
    { "shaderFloatControls2", 277, 3 },
    // VkPhysicalDeviceShaderFmaFeaturesKHR
    { "shaderFmaFloat16", -1, 0 },
    { "shaderFmaFloat32", -1, 0 },
    { "shaderFmaFloat64", -1, 0 },
    // VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT
    { "shaderImageInt64Atomics", -1, 0 },
    { "sparseImageInt64Atomics", -1, 0 },
    // VkPhysicalDeviceShaderImageFootprintFeaturesNV
    { "imageFootprint", -1, 0 },
    // VkPhysicalDeviceShaderInstrumentationFeaturesARM
    { "shaderInstrumentation", -1, 0 },
    // VkPhysicalDeviceShaderIntegerDotProductFeatures
    { "shaderIntegerDotProduct", 276, 13 },
    // VkPhysicalDeviceShaderIntegerFunctions2FeaturesINTEL
    { "shaderIntegerFunctions2", -1, 0 },
    // VkPhysicalDeviceShaderLongVectorFeaturesEXT
    { "longVector", -1, 0 },
    // VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR
    { "shaderMaximalReconvergence", -1, 0 },
    // VkPhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE
    { "shaderMixedFloatDotProductFloat16AccFloat32", -1, 0 },
    { "shaderMixedFloatDotProductFloat16AccFloat16", -1, 0 },
    { "shaderMixedFloatDotProductBFloat16Acc", -1, 0 },
    { "shaderMixedFloatDotProductFloat8AccFloat32", -1, 0 },
    // VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT
    { "shaderModuleIdentifier", -1, 0 },
    // VkPhysicalDeviceShaderMultipleWaitQueuesFeaturesQCOM
    { "shaderMultipleWaitQueues", -1, 0 },
    // VkPhysicalDeviceShaderOCPMicroscalingTypesFeaturesEXT
    { "shaderFloat4", -1, 0 },
    { "shaderFloat6", -1, 0 },
    { "shaderFloat8UnsignedE8M0", -1, 0 },
    { "shaderMXInt8", -1, 0 },
    // VkPhysicalDeviceShaderObjectFeaturesEXT
    { "shaderObject", -1, 0 },
    // VkPhysicalDeviceShaderQuadControlFeaturesKHR
    { "shaderQuadControl", -1, 0 },
    // VkPhysicalDeviceShaderRelaxedExtendedInstructionFeaturesKHR
    { "shaderRelaxedExtendedInstruction", -1, 0 },
    // VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT
    { "shaderReplicatedComposites", -1, 0 },
    // VkPhysicalDeviceShaderSMBuiltinsFeaturesNV
    { "shaderSMBuiltins", -1, 0 },
    // VkPhysicalDeviceShaderSplitBarrierFeaturesEXT
    { "shaderSplitBarrier", -1, 0 },
    // VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures
    { "shaderSubgroupExtendedTypes", 275, 34 },
    // VkPhysicalDeviceShaderSubgroupPartitionedFeaturesEXT
    { "shaderSubgroupPartitioned", -1, 0 },
    // VkPhysicalDeviceShaderSubgroupRotateFeatures
    { "shaderSubgroupRotate", 277, 1 },
    { "shaderSubgroupRotateClustered", 277, 2 },
    // VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR
    { "shaderSubgroupUniformControlFlow", -1, 0 },
    // VkPhysicalDeviceShaderTerminateInvocationFeatures
    { "shaderTerminateInvocation", 276, 6 },
    // VkPhysicalDeviceShaderTileImageFeaturesEXT
    { "shaderTileImageColorReadAccess", -1, 0 },
    { "shaderTileImageDepthReadAccess", -1, 0 },
    { "shaderTileImageStencilReadAccess", -1, 0 },
    // VkPhysicalDeviceShaderUniformBufferUnsizedArrayFeaturesEXT
    { "shaderUniformBufferUnsizedArray", -1, 0 },
    // VkPhysicalDeviceShaderUntypedPointersFeaturesKHR
    { "shaderUntypedPointers", -1, 0 },
    // VkPhysicalDeviceShadingRateImageFeaturesNV
    { "shadingRateImage", -1, 0 },
    { "shadingRateCoarseSampleOrder", -1, 0 },
    // VkPhysicalDeviceSubgroupSizeControlFeatures
    { "subgroupSizeControl", 276, 7 },
    { "computeFullSubgroups", 276, 8 },
    // VkPhysicalDeviceSubpassMergeFeedbackFeaturesEXT
    { "subpassMergeFeedback", -1, 0 },
    // VkPhysicalDeviceSubpassShadingFeaturesHUAWEI
    { "subpassShading", -1, 0 },
    // VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR
    { "swapchainMaintenance1", -1, 0 },
    // VkPhysicalDeviceSynchronization2Features
    { "synchronization2", 276, 9 },
    // VkPhysicalDeviceTensorFeaturesARM
    { "tensorNonPacked", -1, 0 },
    { "shaderTensorAccess", -1, 0 },
    { "shaderStorageTensorArrayDynamicIndexing", -1, 0 },
    { "shaderStorageTensorArrayNonUniformIndexing", -1, 0 },
    { "descriptorBindingStorageTensorUpdateAfterBind", -1, 0 },
    { "tensors", -1, 0 },
    // VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT
    { "texelBufferAlignment", -1, 0 },
    // VkPhysicalDeviceTextureCompressionASTC3DFeaturesEXT
    { "textureCompressionASTC_3D", -1, 0 },
    // VkPhysicalDeviceTextureCompressionASTCHDRFeatures
    { "textureCompressionASTC_HDR", 276, 10 },
    // VkPhysicalDeviceThrottleHintFeaturesSEC
    { "throttleHint", -1, 0 },
    // VkPhysicalDeviceTileMemoryHeapFeaturesQCOM
    { "tileMemoryHeap", -1, 0 },
    // VkPhysicalDeviceTilePropertiesFeaturesQCOM
    { "tileProperties", -1, 0 },
    // VkPhysicalDeviceTileShadingFeaturesQCOM
    { "tileShading", -1, 0 },
    { "tileShadingFragmentStage", -1, 0 },
    { "tileShadingColorAttachments", -1, 0 },
    { "tileShadingDepthAttachments", -1, 0 },
    { "tileShadingStencilAttachments", -1, 0 },
    { "tileShadingInputAttachments", -1, 0 },
    { "tileShadingSampledAttachments", -1, 0 },
    { "tileShadingPerTileDraw", -1, 0 },
    { "tileShadingPerTileDispatch", -1, 0 },
    { "tileShadingDispatchTile", -1, 0 },
    { "tileShadingApron", -1, 0 },
    { "tileShadingAnisotropicApron", -1, 0 },
    { "tileShadingAtomicOps", -1, 0 },
    { "tileShadingImageProcessing", -1, 0 },
    // VkPhysicalDeviceTimelineSemaphoreFeatures
    { "timelineSemaphore", 275, 37 },
    // VkPhysicalDeviceTransformFeedbackFeaturesEXT
    { "transformFeedback", -1, 0 },
    { "geometryStreams", -1, 0 },
    // VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR
    { "unifiedImageLayouts", -1, 0 },
    { "unifiedImageLayoutsVideo", -1, 0 },
    // VkPhysicalDeviceUniformBufferStandardLayoutFeatures
    { "uniformBufferStandardLayout", 275, 33 },
    // VkPhysicalDeviceVariablePointersFeatures
    { "variablePointersStorageBuffer", 274, 7 },
    { "variablePointers", 274, 8 },
    // VkPhysicalDeviceVertexAddressBindingUnrestrictedFeaturesEXT
    { "vertexAddressBindingUnrestricted", -1, 0 },
    // VkPhysicalDeviceVertexAttributeDivisorFeatures
    { "vertexAttributeInstanceRateDivisor", 277, 11 },
    { "vertexAttributeInstanceRateZeroDivisor", 277, 12 },
    // VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT
    { "vertexAttributeRobustness", -1, 0 },
    // VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT
    { "vertexInputDynamicState", -1, 0 },
    // VkPhysicalDeviceVideoDecodeVP9FeaturesKHR
    { "videoDecodeVP9", -1, 0 },
    // VkPhysicalDeviceVideoEncodeAV1FeaturesKHR
    { "videoEncodeAV1", -1, 0 },
    // VkPhysicalDeviceVideoEncodeFeedback2FeaturesKHR
    { "videoEncodeFeedback2", -1, 0 },
    // VkPhysicalDeviceVideoEncodeIntraRefreshFeaturesKHR
    { "videoEncodeIntraRefresh", -1, 0 },
    // VkPhysicalDeviceVideoEncodeQuantizationMapFeaturesKHR
    { "videoEncodeQuantizationMap", -1, 0 },
    // VkPhysicalDeviceVideoEncodeRgbConversionFeaturesVALVE
    { "videoEncodeRgbConversion", -1, 0 },
    // VkPhysicalDeviceVideoMaintenance1FeaturesKHR
    { "videoMaintenance1", -1, 0 },
    // VkPhysicalDeviceVideoMaintenance2FeaturesKHR
    { "videoMaintenance2", -1, 0 },
    // VkPhysicalDeviceVulkan11Features
    { "storageBuffer16BitAccess", -1, 0 },
    { "uniformAndStorageBuffer16BitAccess", -1, 0 },
    { "storagePushConstant16", -1, 0 },
    { "storageInputOutput16", -1, 0 },
    { "multiview", -1, 0 },
    { "multiviewGeometryShader", -1, 0 },
    { "multiviewTessellationShader", -1, 0 },
    { "variablePointersStorageBuffer", -1, 0 },
    { "variablePointers", -1, 0 },
    { "protectedMemory", -1, 0 },
    { "samplerYcbcrConversion", -1, 0 },
    { "shaderDrawParameters", -1, 0 },
    // VkPhysicalDeviceVulkan12Features
    { "samplerMirrorClampToEdge", -1, 0 },
    { "drawIndirectCount", -1, 0 },
    { "storageBuffer8BitAccess", -1, 0 },
    { "uniformAndStorageBuffer8BitAccess", -1, 0 },
    { "storagePushConstant8", -1, 0 },
    { "shaderBufferInt64Atomics", -1, 0 },
    { "shaderSharedInt64Atomics", -1, 0 },
    { "shaderFloat16", -1, 0 },
    { "shaderInt8", -1, 0 },
    { "descriptorIndexing", -1, 0 },
    { "shaderInputAttachmentArrayDynamicIndexing", -1, 0 },
    { "shaderUniformTexelBufferArrayDynamicIndexing", -1, 0 },
    { "shaderStorageTexelBufferArrayDynamicIndexing", -1, 0 },
    { "shaderUniformBufferArrayNonUniformIndexing", -1, 0 },
    { "shaderSampledImageArrayNonUniformIndexing", -1, 0 },
    { "shaderStorageBufferArrayNonUniformIndexing", -1, 0 },
    { "shaderStorageImageArrayNonUniformIndexing", -1, 0 },
    { "shaderInputAttachmentArrayNonUniformIndexing", -1, 0 },
    { "shaderUniformTexelBufferArrayNonUniformIndexing", -1, 0 },
    { "shaderStorageTexelBufferArrayNonUniformIndexing", -1, 0 },
    { "descriptorBindingUniformBufferUpdateAfterBind", -1, 0 },
    { "descriptorBindingSampledImageUpdateAfterBind", -1, 0 },
    { "descriptorBindingStorageImageUpdateAfterBind", -1, 0 },
    { "descriptorBindingStorageBufferUpdateAfterBind", -1, 0 },
    { "descriptorBindingUniformTexelBufferUpdateAfterBind", -1, 0 },
    { "descriptorBindingStorageTexelBufferUpdateAfterBind", -1, 0 },
    { "descriptorBindingUpdateUnusedWhilePending", -1, 0 },
    { "descriptorBindingPartiallyBound", -1, 0 },
    { "descriptorBindingVariableDescriptorCount", -1, 0 },
    { "runtimeDescriptorArray", -1, 0 },
    { "samplerFilterMinmax", -1, 0 },
    { "scalarBlockLayout", -1, 0 },
    { "imagelessFramebuffer", -1, 0 },
    { "uniformBufferStandardLayout", -1, 0 },
    { "shaderSubgroupExtendedTypes", -1, 0 },
    { "separateDepthStencilLayouts", -1, 0 },
    { "hostQueryReset", -1, 0 },
    { "timelineSemaphore", -1, 0 },
    { "bufferDeviceAddress", -1, 0 },
    { "bufferDeviceAddressCaptureReplay", -1, 0 },
    { "bufferDeviceAddressMultiDevice", -1, 0 },
    { "vulkanMemoryModel", -1, 0 },
    { "vulkanMemoryModelDeviceScope", -1, 0 },
    { "vulkanMemoryModelAvailabilityVisibilityChains", -1, 0 },
    { "shaderOutputViewportIndex", -1, 0 },
    { "shaderOutputLayer", -1, 0 },
    { "subgroupBroadcastDynamicId", -1, 0 },
    // VkPhysicalDeviceVulkan13Features
    { "robustImageAccess", -1, 0 },
    { "inlineUniformBlock", -1, 0 },
    { "descriptorBindingInlineUniformBlockUpdateAfterBind", -1, 0 },
    { "pipelineCreationCacheControl", -1, 0 },
    { "privateData", -1, 0 },
    { "shaderDemoteToHelperInvocation", -1, 0 },
    { "shaderTerminateInvocation", -1, 0 },
    { "subgroupSizeControl", -1, 0 },
    { "computeFullSubgroups", -1, 0 },
    { "synchronization2", -1, 0 },
    { "textureCompressionASTC_HDR", -1, 0 },
    { "shaderZeroInitializeWorkgroupMemory", -1, 0 },
    { "dynamicRendering", -1, 0 },
    { "shaderIntegerDotProduct", -1, 0 },
    { "maintenance4", -1, 0 },
    // VkPhysicalDeviceVulkan14Features
    { "globalPriorityQuery", -1, 0 },
    { "shaderSubgroupRotate", -1, 0 },
    { "shaderSubgroupRotateClustered", -1, 0 },
    { "shaderFloatControls2", -1, 0 },
    { "shaderExpectAssume", -1, 0 },
    { "rectangularLines", -1, 0 },
    { "bresenhamLines", -1, 0 },
    { "smoothLines", -1, 0 },
    { "stippledRectangularLines", -1, 0 },
    { "stippledBresenhamLines", -1, 0 },
    { "stippledSmoothLines", -1, 0 },
    { "vertexAttributeInstanceRateDivisor", -1, 0 },
    { "vertexAttributeInstanceRateZeroDivisor", -1, 0 },
    { "indexTypeUint8", -1, 0 },
    { "dynamicRenderingLocalRead", -1, 0 },
    { "maintenance5", -1, 0 },
    { "maintenance6", -1, 0 },
    { "pipelineProtectedAccess", -1, 0 },
    { "pipelineRobustness", -1, 0 },
    { "hostImageCopy", -1, 0 },
    { "pushDescriptor", -1, 0 },
    // VkPhysicalDeviceVulkanMemoryModelFeatures
    { "vulkanMemoryModel", 275, 41 },
    { "vulkanMemoryModelDeviceScope", 275, 42 },
    { "vulkanMemoryModelAvailabilityVisibilityChains", 275, 43 },
    // VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR
    { "workgroupMemoryExplicitLayout", -1, 0 },
    { "workgroupMemoryExplicitLayoutScalarBlockLayout", -1, 0 },
    { "workgroupMemoryExplicitLayout8BitAccess", -1, 0 },
    { "workgroupMemoryExplicitLayout16BitAccess", -1, 0 },
    // VkPhysicalDeviceYcbcr2Plane444FormatsFeaturesEXT
    { "ycbcr2plane444Formats", -1, 0 },
    // VkPhysicalDeviceYcbcrDegammaFeaturesQCOM
    { "ycbcrDegamma", -1, 0 },
    // VkPhysicalDeviceYcbcrImageArraysFeaturesEXT
    { "ycbcrImageArrays", -1, 0 },
    // VkPhysicalDeviceYcbcrImageMipmapsFeaturesNV
    { "ycbcrImageMipmaps", -1, 0 },
    // VkPhysicalDeviceZeroInitializeDeviceMemoryFeaturesEXT
    { "zeroInitializeDeviceMemory", -1, 0 },
    // VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures
    { "shaderZeroInitializeWorkgroupMemory", 276, 11 },
};

// Other names of the structs, mostly from before they were promoted
constexpr Alias kAliases[] = {
    { "VkPhysicalDevice16BitStorageFeaturesKHR", 0 },
    { "VkPhysicalDevice8BitStorageFeaturesKHR", 2 },
    { "VkPhysicalDeviceBufferAddressFeaturesEXT", 14 },
    { "VkPhysicalDeviceBufferDeviceAddressFeaturesKHR", 13 },
    { "VkPhysicalDeviceComputeShaderDerivativesFeaturesNV", 21 },
    { "VkPhysicalDeviceDepthClampZeroOneFeaturesEXT", 49 },
    { "VkPhysicalDeviceDescriptorIndexingFeaturesEXT", 55 },
    { "VkPhysicalDeviceDynamicRenderingFeaturesKHR", 65 },
    { "VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR", 66 },
    { "VkPhysicalDeviceFloat16Int8FeaturesKHR", 214 },
    { "VkPhysicalDeviceFragmentDensityMapOffsetFeaturesQCOM", 86 },
    { "VkPhysicalDeviceFragmentShaderBarycentricFeaturesNV", 87 },
    { "VkPhysicalDeviceGlobalPriorityQueryFeaturesEXT", 92 },
    { "VkPhysicalDeviceGlobalPriorityQueryFeaturesKHR", 92 },
    { "VkPhysicalDeviceHostImageCopyFeaturesEXT", 97 },
    { "VkPhysicalDeviceHostQueryResetFeaturesEXT", 98 },
    { "VkPhysicalDeviceImageRobustnessFeaturesEXT", 106 },
    { "VkPhysicalDeviceImagelessFramebufferFeaturesKHR", 110 },
    { "VkPhysicalDeviceIndexTypeUint8FeaturesEXT", 111 },
    { "VkPhysicalDeviceIndexTypeUint8FeaturesKHR", 111 },
    { "VkPhysicalDeviceInlineUniformBlockFeaturesEXT", 113 },
    { "VkPhysicalDeviceLineRasterizationFeaturesEXT", 118 },
    { "VkPhysicalDeviceLineRasterizationFeaturesKHR", 118 },
    { "VkPhysicalDeviceMaintenance4FeaturesKHR", 123 },
    { "VkPhysicalDeviceMaintenance5FeaturesKHR", 124 },
    { "VkPhysicalDeviceMaintenance6FeaturesKHR", 125 },
    { "VkPhysicalDeviceMemoryDecompressionFeaturesNV", 130 },
    { "VkPhysicalDeviceMultiviewFeaturesKHR", 138 },
    { "VkPhysicalDeviceMutableDescriptorTypeFeaturesVALVE", 141 },
    { "VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT", 154 },
    { "VkPhysicalDevicePipelineLibraryGroupHandlesFeaturesEXT", 156 },
    { "VkPhysicalDevicePipelineProtectedAccessFeaturesEXT", 159 },
    { "VkPhysicalDevicePipelineRobustnessFeaturesEXT", 160 },
    { "VkPhysicalDevicePresentModeFifoLatestReadyFeaturesEXT", 165 },
    { "VkPhysicalDevicePrivateDataFeaturesEXT", 173 },
    { "VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesARM", 179 },
    { "VkPhysicalDeviceRobustness2FeaturesEXT", 193 },
    { "VkPhysicalDeviceSamplerYcbcrConversionFeaturesKHR", 194 },
    { "VkPhysicalDeviceScalarBlockLayoutFeaturesEXT", 195 },
    { "VkPhysicalDeviceSeparateDepthStencilLayoutsFeaturesKHR", 197 },
    { "VkPhysicalDeviceShaderAtomicInt64FeaturesKHR", 203 },
    { "VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT", 208 },
    { "VkPhysicalDeviceShaderDrawParameterFeatures", 209 },
    { "VkPhysicalDeviceShaderExpectAssumeFeaturesKHR", 213 },
    { "VkPhysicalDeviceShaderFloat16Int8FeaturesKHR", 214 },
    { "VkPhysicalDeviceShaderFloatControls2FeaturesKHR", 216 },
    { "VkPhysicalDeviceShaderIntegerDotProductFeaturesKHR", 221 },
    { "VkPhysicalDeviceShaderSubgroupExtendedTypesFeaturesKHR", 235 },
    { "VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR", 237 },
    { "VkPhysicalDeviceShaderTerminateInvocationFeaturesKHR", 239 },
    { "VkPhysicalDeviceSubgroupSizeControlFeaturesEXT", 244 },
    { "VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT", 247 },
    { "VkPhysicalDeviceSynchronization2FeaturesKHR", 248 },
    { "VkPhysicalDeviceTextureCompressionASTCHDRFeaturesEXT", 252 },
    { "VkPhysicalDeviceTimelineSemaphoreFeaturesKHR", 257 },
    { "VkPhysicalDeviceUniformBufferStandardLayoutFeaturesKHR", 260 },
    { "VkPhysicalDeviceVariablePointerFeatures", 261 },
    { "VkPhysicalDeviceVariablePointerFeaturesKHR", 261 },
    { "VkPhysicalDeviceVariablePointersFeaturesKHR", 261 },
    { "VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT", 263 },
    { "VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR", 263 },
    { "VkPhysicalDeviceVulkanMemoryModelFeaturesKHR", 278 },
    { "VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeaturesKHR", 285 },
};
