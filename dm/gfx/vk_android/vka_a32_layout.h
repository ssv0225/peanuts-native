// ILP32 (AArch32) Vulkan structure layouts used by vka_a32.c. Guest layout is standard
// Vulkan for a 32-bit ABI: pointers and dispatchable handles are uint32_t; VkDeviceSize,
// uint64_t, and non-dispatchable handles are uint64_t with natural 8-byte alignment.
// Keep field order identical to Vulkan headers; only pointer-sized fields change width.
#pragma once
#include <stdint.h>
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_vi.h>

typedef struct vka32_ApplicationInfo {
    uint32_t sType, pNext;
    uint32_t pApplicationName, applicationVersion;
    uint32_t pEngineName, engineVersion, apiVersion;
} vka32_ApplicationInfo;

typedef struct vka32_InstanceCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t pApplicationInfo;
    uint32_t enabledLayerCount, ppEnabledLayerNames;
    uint32_t enabledExtensionCount, ppEnabledExtensionNames;
} vka32_InstanceCreateInfo;

typedef struct vka32_DeviceQueueCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t queueFamilyIndex, queueCount;
    uint32_t pQueuePriorities;
} vka32_DeviceQueueCreateInfo;

typedef struct vka32_DeviceCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t queueCreateInfoCount, pQueueCreateInfos;
    uint32_t enabledLayerCount, ppEnabledLayerNames;
    uint32_t enabledExtensionCount, ppEnabledExtensionNames;
    uint32_t pEnabledFeatures;
} vka32_DeviceCreateInfo;

typedef struct vka32_BufferCreateInfo {
    uint32_t sType, pNext, flags;
    uint64_t size;
    uint32_t usage, sharingMode;
    uint32_t queueFamilyIndexCount, pQueueFamilyIndices;
} vka32_BufferCreateInfo;

typedef struct vka32_ImageCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t imageType, format;
    VkExtent3D extent;
    uint32_t mipLevels, arrayLayers;
    uint32_t samples, tiling, usage, sharingMode;
    uint32_t queueFamilyIndexCount, pQueueFamilyIndices;
    uint32_t initialLayout;
} vka32_ImageCreateInfo;

typedef struct vka32_ImageViewCreateInfo {
    uint32_t sType, pNext, flags;
    uint64_t image;
    uint32_t viewType, format;
    VkComponentMapping components;
    VkImageSubresourceRange subresourceRange;
} vka32_ImageViewCreateInfo;

typedef struct vka32_SamplerCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t magFilter, minFilter, mipmapMode;
    uint32_t addressModeU, addressModeV, addressModeW;
    float mipLodBias;
    uint32_t anisotropyEnable;
    float maxAnisotropy;
    uint32_t compareEnable, compareOp;
    float minLod, maxLod;
    uint32_t borderColor, unnormalizedCoordinates;
} vka32_SamplerCreateInfo;

typedef struct vka32_FenceCreateInfo { uint32_t sType, pNext, flags; } vka32_FenceCreateInfo;
typedef struct vka32_SemaphoreCreateInfo { uint32_t sType, pNext, flags; } vka32_SemaphoreCreateInfo;

typedef struct vka32_QueryPoolCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t queryType, queryCount, pipelineStatistics;
} vka32_QueryPoolCreateInfo;

typedef struct vka32_CommandPoolCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t queueFamilyIndex;
} vka32_CommandPoolCreateInfo;

typedef struct vka32_DescriptorSetLayoutBinding {
    uint32_t binding, descriptorType, descriptorCount, stageFlags;
    uint32_t pImmutableSamplers;
} vka32_DescriptorSetLayoutBinding;

typedef struct vka32_DescriptorSetLayoutCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t bindingCount, pBindings;
} vka32_DescriptorSetLayoutCreateInfo;

typedef struct vka32_DescriptorPoolSize { uint32_t type, descriptorCount; } vka32_DescriptorPoolSize;

typedef struct vka32_DescriptorPoolCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t maxSets, poolSizeCount, pPoolSizes;
} vka32_DescriptorPoolCreateInfo;

typedef struct vka32_PushConstantRange { uint32_t stageFlags, offset, size; } vka32_PushConstantRange;

typedef struct vka32_PipelineLayoutCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t setLayoutCount, pSetLayouts;
    uint32_t pushConstantRangeCount, pPushConstantRanges;
} vka32_PipelineLayoutCreateInfo;

typedef struct vka32_PipelineCacheCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t initialDataSize, pInitialData;
} vka32_PipelineCacheCreateInfo;

typedef struct vka32_ShaderModuleCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t codeSize, pCode;
} vka32_ShaderModuleCreateInfo;

typedef struct vka32_FramebufferCreateInfo {
    uint32_t sType, pNext, flags;
    uint64_t renderPass;
    uint32_t attachmentCount, pAttachments;
    uint32_t width, height, layers;
} vka32_FramebufferCreateInfo;

typedef struct vka32_MemoryAllocateInfo {
    uint32_t sType, pNext;
    uint64_t allocationSize;
    uint32_t memoryTypeIndex;
    uint32_t _pad;
} vka32_MemoryAllocateInfo;

typedef struct vka32_MemoryRequirements2 {
    uint32_t sType, pNext;
    VkMemoryRequirements memoryRequirements;
} vka32_MemoryRequirements2;

typedef struct vka32_ImageMemoryRequirementsInfo2 {
    uint32_t sType, pNext;
    uint64_t image;
} vka32_ImageMemoryRequirementsInfo2;

typedef struct vka32_MemoryDedicatedRequirements {
    uint32_t sType, pNext, prefersDedicatedAllocation, requiresDedicatedAllocation;
} vka32_MemoryDedicatedRequirements;

typedef struct vka32_ImageSubresource { uint32_t aspectMask, mipLevel, arrayLayer; } vka32_ImageSubresource;

typedef struct vka32_MappedMemoryRange {
    uint32_t sType, pNext;
    uint64_t memory;
    uint64_t offset, size;
} vka32_MappedMemoryRange;

typedef struct vka32_CommandBufferAllocateInfo {
    uint32_t sType, pNext;
    uint64_t commandPool;
    uint32_t level, commandBufferCount;
} vka32_CommandBufferAllocateInfo;

typedef struct vka32_CommandBufferInheritanceInfo {
    uint32_t sType, pNext;
    uint64_t renderPass;
    uint32_t subpass;
    uint64_t framebuffer;
    uint32_t occlusionQueryEnable, queryFlags, pipelineStatistics;
    uint32_t _pad;
} vka32_CommandBufferInheritanceInfo;

typedef struct vka32_CommandBufferBeginInfo {
    uint32_t sType, pNext, flags, pInheritanceInfo;
} vka32_CommandBufferBeginInfo;

typedef struct vka32_RenderPassBeginInfo {
    uint32_t sType, pNext;
    uint64_t renderPass, framebuffer;
    VkRect2D renderArea;
    uint32_t clearValueCount, pClearValues;
} vka32_RenderPassBeginInfo;

typedef struct vka32_SubmitInfo {
    uint32_t sType, pNext;
    uint32_t waitSemaphoreCount, pWaitSemaphores;
    uint32_t pWaitDstStageMask;
    uint32_t commandBufferCount, pCommandBuffers;
    uint32_t signalSemaphoreCount, pSignalSemaphores;
} vka32_SubmitInfo;

typedef struct vka32_SwapchainCreateInfoKHR {
    uint32_t sType, pNext, flags;
    uint64_t surface;
    uint32_t minImageCount, imageFormat, imageColorSpace;
    VkExtent2D imageExtent;
    uint32_t imageArrayLayers, imageUsage, imageSharingMode;
    uint32_t queueFamilyIndexCount, pQueueFamilyIndices;
    uint32_t preTransform, compositeAlpha, presentMode, clipped;
    uint64_t oldSwapchain;
} vka32_SwapchainCreateInfoKHR;

typedef struct vka32_PresentInfoKHR {
    uint32_t sType, pNext;
    uint32_t waitSemaphoreCount, pWaitSemaphores;
    uint32_t swapchainCount, pSwapchains;
    uint32_t pImageIndices, pResults;
} vka32_PresentInfoKHR;

typedef struct vka32_ViSurfaceCreateInfoNN {
    uint32_t sType, pNext, flags, window;
} vka32_ViSurfaceCreateInfoNN;

typedef struct vka32_BufferMemoryBarrier {
    uint32_t sType, pNext;
    uint32_t srcAccessMask, dstAccessMask;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    uint64_t buffer;
    uint64_t offset, size;
} vka32_BufferMemoryBarrier;

typedef struct vka32_ImageMemoryBarrier {
    uint32_t sType, pNext;
    uint32_t srcAccessMask, dstAccessMask;
    uint32_t oldLayout, newLayout;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    uint64_t image;
    VkImageSubresourceRange subresourceRange;
} vka32_ImageMemoryBarrier;

typedef struct vka32_DescriptorImageInfo {
    uint64_t sampler, imageView;
    uint32_t imageLayout;
    uint32_t _pad;
} vka32_DescriptorImageInfo;

typedef struct vka32_DescriptorBufferInfo {
    uint64_t buffer;
    uint64_t offset, range;
} vka32_DescriptorBufferInfo;

typedef struct vka32_DescriptorSetAllocateInfo {
    uint32_t sType, pNext;
    uint64_t descriptorPool;
    uint32_t descriptorSetCount, pSetLayouts;
} vka32_DescriptorSetAllocateInfo;

typedef struct vka32_WriteDescriptorSet {
    uint32_t sType, pNext;
    uint64_t dstSet;
    uint32_t dstBinding, dstArrayElement, descriptorCount, descriptorType;
    uint32_t pImageInfo, pBufferInfo, pTexelBufferView;
} vka32_WriteDescriptorSet;

typedef struct vka32_CopyDescriptorSet {
    uint32_t sType, pNext;
    uint64_t srcSet;
    uint32_t srcBinding, srcArrayElement;
    uint64_t dstSet;
    uint32_t dstBinding, dstArrayElement, descriptorCount;
    uint32_t _pad;
} vka32_CopyDescriptorSet;

typedef struct vka32_AllocationCallbacks {
    uint32_t pUserData, pfnAllocation, pfnReallocation, pfnFree;
    uint32_t pfnInternalAllocation, pfnInternalFree;
} vka32_AllocationCallbacks;

typedef struct vka32_AttachmentDescription {
    uint32_t flags, format, samples, loadOp, storeOp;
    uint32_t stencilLoadOp, stencilStoreOp, initialLayout, finalLayout;
} vka32_AttachmentDescription;

typedef struct vka32_AttachmentReference {
    uint32_t attachment, layout;
} vka32_AttachmentReference;

typedef struct vka32_SubpassDependency {
    uint32_t srcSubpass, dstSubpass;
    uint32_t srcStageMask, dstStageMask;
    uint32_t srcAccessMask, dstAccessMask;
    uint32_t dependencyFlags;
} vka32_SubpassDependency;

typedef struct vka32_SubpassDescription {
    uint32_t flags, pipelineBindPoint;
    uint32_t inputAttachmentCount, pInputAttachments;
    uint32_t colorAttachmentCount, pColorAttachments;
    uint32_t pResolveAttachments;
    uint32_t pDepthStencilAttachment;
    uint32_t preserveAttachmentCount, pPreserveAttachments;
} vka32_SubpassDescription;

typedef struct vka32_RenderPassCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t attachmentCount, pAttachments;
    uint32_t subpassCount, pSubpasses;
    uint32_t dependencyCount, pDependencies;
} vka32_RenderPassCreateInfo;

typedef struct vka32_SpecializationMapEntry {
    uint32_t constantID, offset, size;
} vka32_SpecializationMapEntry;

typedef struct vka32_SpecializationInfo {
    uint32_t mapEntryCount, pMapEntries;
    uint32_t dataSize, pData;
} vka32_SpecializationInfo;

typedef struct vka32_PipelineShaderStageCreateInfo {
    uint32_t sType, pNext, flags, stage;
    uint64_t module;
    uint32_t pName, pSpecializationInfo;
} vka32_PipelineShaderStageCreateInfo;

typedef struct vka32_VertexInputBindingDescription {
    uint32_t binding, stride, inputRate;
} vka32_VertexInputBindingDescription;

typedef struct vka32_VertexInputAttributeDescription {
    uint32_t location, binding, format, offset;
} vka32_VertexInputAttributeDescription;

typedef struct vka32_PipelineVertexInputStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t vertexBindingDescriptionCount, pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount, pVertexAttributeDescriptions;
} vka32_PipelineVertexInputStateCreateInfo;

typedef struct vka32_PipelineInputAssemblyStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t topology, primitiveRestartEnable;
} vka32_PipelineInputAssemblyStateCreateInfo;

typedef struct vka32_PipelineTessellationStateCreateInfo {
    uint32_t sType, pNext, flags, patchControlPoints;
} vka32_PipelineTessellationStateCreateInfo;

typedef struct vka32_PipelineViewportStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t viewportCount, pViewports;
    uint32_t scissorCount, pScissors;
} vka32_PipelineViewportStateCreateInfo;

typedef struct vka32_PipelineRasterizationStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t depthClampEnable, rasterizerDiscardEnable;
    uint32_t polygonMode, cullMode, frontFace, depthBiasEnable;
    float depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor, lineWidth;
} vka32_PipelineRasterizationStateCreateInfo;

typedef struct vka32_PipelineMultisampleStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t rasterizationSamples, sampleShadingEnable;
    float minSampleShading;
    uint32_t pSampleMask, alphaToCoverageEnable, alphaToOneEnable;
} vka32_PipelineMultisampleStateCreateInfo;

typedef struct vka32_StencilOpState {
    uint32_t failOp, passOp, depthFailOp, compareOp;
    uint32_t compareMask, writeMask, reference;
} vka32_StencilOpState;

typedef struct vka32_PipelineDepthStencilStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t depthTestEnable, depthWriteEnable, depthCompareOp;
    uint32_t depthBoundsTestEnable, stencilTestEnable;
    vka32_StencilOpState front, back;
    float minDepthBounds, maxDepthBounds;
} vka32_PipelineDepthStencilStateCreateInfo;

typedef struct vka32_PipelineColorBlendAttachmentState {
    uint32_t blendEnable;
    uint32_t srcColorBlendFactor, dstColorBlendFactor, colorBlendOp;
    uint32_t srcAlphaBlendFactor, dstAlphaBlendFactor, alphaBlendOp;
    uint32_t colorWriteMask;
} vka32_PipelineColorBlendAttachmentState;

typedef struct vka32_PipelineColorBlendStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t logicOpEnable, logicOp;
    uint32_t attachmentCount, pAttachments;
    float blendConstants[4];
} vka32_PipelineColorBlendStateCreateInfo;

typedef struct vka32_PipelineDynamicStateCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t dynamicStateCount, pDynamicStates;
} vka32_PipelineDynamicStateCreateInfo;

typedef struct vka32_GraphicsPipelineCreateInfo {
    uint32_t sType, pNext, flags;
    uint32_t stageCount, pStages;
    uint32_t pVertexInputState, pInputAssemblyState, pTessellationState, pViewportState;
    uint32_t pRasterizationState, pMultisampleState, pDepthStencilState;
    uint32_t pColorBlendState, pDynamicState;
    uint64_t layout, renderPass;
    uint32_t subpass;
    uint64_t basePipelineHandle;
    int32_t basePipelineIndex;
} vka32_GraphicsPipelineCreateInfo;

// pNext chain nodes with pointer-free payloads (payload starts at guest+8, host+16).
typedef struct vka32_BaseInStructure {
    uint32_t sType, pNext;
} vka32_BaseInStructure;

// VkPhysicalDeviceProperties is not layout-identical between ILP32 and LP64 because
// VkPhysicalDeviceLimits has size_t minMemoryMapAlignment. Model the guest ILP32 form so the
// converter uses named fields/offsets instead of hard-coded byte offsets.
typedef struct vka32_PhysicalDeviceLimits {
    uint32_t maxImageDimension1D, maxImageDimension2D, maxImageDimension3D, maxImageDimensionCube;
    uint32_t maxImageArrayLayers, maxTexelBufferElements, maxUniformBufferRange, maxStorageBufferRange;
    uint32_t maxPushConstantsSize, maxMemoryAllocationCount, maxSamplerAllocationCount;
    VkDeviceSize bufferImageGranularity, sparseAddressSpaceSize;
    uint32_t maxBoundDescriptorSets;
    uint32_t maxPerStageDescriptorSamplers, maxPerStageDescriptorUniformBuffers;
    uint32_t maxPerStageDescriptorStorageBuffers, maxPerStageDescriptorSampledImages;
    uint32_t maxPerStageDescriptorStorageImages, maxPerStageDescriptorInputAttachments;
    uint32_t maxPerStageResources;
    uint32_t maxDescriptorSetSamplers, maxDescriptorSetUniformBuffers;
    uint32_t maxDescriptorSetUniformBuffersDynamic, maxDescriptorSetStorageBuffers;
    uint32_t maxDescriptorSetStorageBuffersDynamic, maxDescriptorSetSampledImages;
    uint32_t maxDescriptorSetStorageImages, maxDescriptorSetInputAttachments;
    uint32_t maxVertexInputAttributes, maxVertexInputBindings;
    uint32_t maxVertexInputAttributeOffset, maxVertexInputBindingStride;
    uint32_t maxVertexOutputComponents, maxTessellationGenerationLevel, maxTessellationPatchSize;
    uint32_t maxTessellationControlPerVertexInputComponents;
    uint32_t maxTessellationControlPerVertexOutputComponents;
    uint32_t maxTessellationControlPerPatchOutputComponents;
    uint32_t maxTessellationControlTotalOutputComponents;
    uint32_t maxTessellationEvaluationInputComponents;
    uint32_t maxTessellationEvaluationOutputComponents;
    uint32_t maxGeometryShaderInvocations, maxGeometryInputComponents;
    uint32_t maxGeometryOutputComponents, maxGeometryOutputVertices;
    uint32_t maxGeometryTotalOutputComponents;
    uint32_t maxFragmentInputComponents, maxFragmentOutputAttachments;
    uint32_t maxFragmentDualSrcAttachments, maxFragmentCombinedOutputResources;
    uint32_t maxComputeSharedMemorySize;
    uint32_t maxComputeWorkGroupCount[3];
    uint32_t maxComputeWorkGroupInvocations;
    uint32_t maxComputeWorkGroupSize[3];
    uint32_t subPixelPrecisionBits, subTexelPrecisionBits, mipmapPrecisionBits;
    uint32_t maxDrawIndexedIndexValue, maxDrawIndirectCount;
    float maxSamplerLodBias, maxSamplerAnisotropy;
    uint32_t maxViewports;
    uint32_t maxViewportDimensions[2];
    float viewportBoundsRange[2];
    uint32_t viewportSubPixelBits;
    uint32_t minMemoryMapAlignment;   // size_t on ILP32
    VkDeviceSize minTexelBufferOffsetAlignment, minUniformBufferOffsetAlignment;
    VkDeviceSize minStorageBufferOffsetAlignment;
    int32_t minTexelOffset;
    uint32_t maxTexelOffset;
    int32_t minTexelGatherOffset;
    uint32_t maxTexelGatherOffset;
    float minInterpolationOffset, maxInterpolationOffset;
    uint32_t subPixelInterpolationOffsetBits;
    uint32_t maxFramebufferWidth, maxFramebufferHeight, maxFramebufferLayers;
    VkSampleCountFlags framebufferColorSampleCounts, framebufferDepthSampleCounts;
    VkSampleCountFlags framebufferStencilSampleCounts, framebufferNoAttachmentsSampleCounts;
    uint32_t maxColorAttachments;
    VkSampleCountFlags sampledImageColorSampleCounts, sampledImageIntegerSampleCounts;
    VkSampleCountFlags sampledImageDepthSampleCounts, sampledImageStencilSampleCounts;
    VkSampleCountFlags storageImageSampleCounts;
    uint32_t maxSampleMaskWords;
    VkBool32 timestampComputeAndGraphics;
    float timestampPeriod;
    uint32_t maxClipDistances, maxCullDistances, maxCombinedClipAndCullDistances;
    uint32_t discreteQueuePriorities;
    float pointSizeRange[2], lineWidthRange[2];
    float pointSizeGranularity, lineWidthGranularity;
    VkBool32 strictLines, standardSampleLocations;
    VkDeviceSize optimalBufferCopyOffsetAlignment, optimalBufferCopyRowPitchAlignment;
    VkDeviceSize nonCoherentAtomSize;
} vka32_PhysicalDeviceLimits;

typedef struct vka32_PhysicalDeviceSparseProperties {
    VkBool32 residencyStandard2DBlockShape, residencyStandard2DMultisampleBlockShape;
    VkBool32 residencyStandard3DBlockShape, residencyAlignedMipSize;
    VkBool32 residencyNonResidentStrict;
} vka32_PhysicalDeviceSparseProperties;

typedef struct vka32_PhysicalDeviceProperties {
    uint32_t apiVersion, driverVersion, vendorID, deviceID;
    VkPhysicalDeviceType deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint8_t pipelineCacheUUID[VK_UUID_SIZE];
    vka32_PhysicalDeviceLimits limits;
    vka32_PhysicalDeviceSparseProperties sparseProperties;
} vka32_PhysicalDeviceProperties;

// On an ILP32 target the vendored Vulkan headers describe the guest ABI directly, so assert that
// every hand-written vka32 struct matches the header's Vk struct in size and field offsets.
#if UINTPTR_MAX == 0xffffffffU
#define VKA32_SAME_SIZE(S) \
    _Static_assert(sizeof(vka32_##S) == sizeof(Vk##S), "vka32_" #S " size")
#define VKA32_SAME_OFFSET(S, F) \
    _Static_assert(__builtin_offsetof(vka32_##S, F) == __builtin_offsetof(Vk##S, F), \
                   "vka32_" #S "." #F " offset")

VKA32_SAME_SIZE(AttachmentDescription);
VKA32_SAME_OFFSET(AttachmentDescription, flags);
VKA32_SAME_OFFSET(AttachmentDescription, format);
VKA32_SAME_OFFSET(AttachmentDescription, samples);
VKA32_SAME_OFFSET(AttachmentDescription, loadOp);
VKA32_SAME_OFFSET(AttachmentDescription, storeOp);
VKA32_SAME_OFFSET(AttachmentDescription, stencilLoadOp);
VKA32_SAME_OFFSET(AttachmentDescription, stencilStoreOp);
VKA32_SAME_OFFSET(AttachmentDescription, initialLayout);
VKA32_SAME_OFFSET(AttachmentDescription, finalLayout);
VKA32_SAME_SIZE(AttachmentReference);
VKA32_SAME_OFFSET(AttachmentReference, attachment);
VKA32_SAME_OFFSET(AttachmentReference, layout);
VKA32_SAME_SIZE(SubpassDependency);
VKA32_SAME_OFFSET(SubpassDependency, srcSubpass);
VKA32_SAME_OFFSET(SubpassDependency, dstSubpass);
VKA32_SAME_OFFSET(SubpassDependency, srcStageMask);
VKA32_SAME_OFFSET(SubpassDependency, dstStageMask);
VKA32_SAME_OFFSET(SubpassDependency, srcAccessMask);
VKA32_SAME_OFFSET(SubpassDependency, dstAccessMask);
VKA32_SAME_OFFSET(SubpassDependency, dependencyFlags);
VKA32_SAME_SIZE(SubpassDescription);
VKA32_SAME_OFFSET(SubpassDescription, flags);
VKA32_SAME_OFFSET(SubpassDescription, pipelineBindPoint);
VKA32_SAME_OFFSET(SubpassDescription, inputAttachmentCount);
VKA32_SAME_OFFSET(SubpassDescription, pInputAttachments);
VKA32_SAME_OFFSET(SubpassDescription, colorAttachmentCount);
VKA32_SAME_OFFSET(SubpassDescription, pColorAttachments);
VKA32_SAME_OFFSET(SubpassDescription, pResolveAttachments);
VKA32_SAME_OFFSET(SubpassDescription, pDepthStencilAttachment);
VKA32_SAME_OFFSET(SubpassDescription, preserveAttachmentCount);
VKA32_SAME_OFFSET(SubpassDescription, pPreserveAttachments);
VKA32_SAME_SIZE(RenderPassCreateInfo);
VKA32_SAME_OFFSET(RenderPassCreateInfo, sType);
VKA32_SAME_OFFSET(RenderPassCreateInfo, pNext);
VKA32_SAME_OFFSET(RenderPassCreateInfo, flags);
VKA32_SAME_OFFSET(RenderPassCreateInfo, attachmentCount);
VKA32_SAME_OFFSET(RenderPassCreateInfo, pAttachments);
VKA32_SAME_OFFSET(RenderPassCreateInfo, subpassCount);
VKA32_SAME_OFFSET(RenderPassCreateInfo, pSubpasses);
VKA32_SAME_OFFSET(RenderPassCreateInfo, dependencyCount);
VKA32_SAME_OFFSET(RenderPassCreateInfo, pDependencies);
VKA32_SAME_SIZE(SpecializationMapEntry);
VKA32_SAME_OFFSET(SpecializationMapEntry, constantID);
VKA32_SAME_OFFSET(SpecializationMapEntry, offset);
VKA32_SAME_OFFSET(SpecializationMapEntry, size);
VKA32_SAME_SIZE(SpecializationInfo);
VKA32_SAME_OFFSET(SpecializationInfo, mapEntryCount);
VKA32_SAME_OFFSET(SpecializationInfo, pMapEntries);
VKA32_SAME_OFFSET(SpecializationInfo, dataSize);
VKA32_SAME_OFFSET(SpecializationInfo, pData);
VKA32_SAME_SIZE(PipelineShaderStageCreateInfo);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, stage);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, module);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, pName);
VKA32_SAME_OFFSET(PipelineShaderStageCreateInfo, pSpecializationInfo);
VKA32_SAME_SIZE(VertexInputBindingDescription);
VKA32_SAME_OFFSET(VertexInputBindingDescription, binding);
VKA32_SAME_OFFSET(VertexInputBindingDescription, stride);
VKA32_SAME_OFFSET(VertexInputBindingDescription, inputRate);
VKA32_SAME_SIZE(VertexInputAttributeDescription);
VKA32_SAME_OFFSET(VertexInputAttributeDescription, location);
VKA32_SAME_OFFSET(VertexInputAttributeDescription, binding);
VKA32_SAME_OFFSET(VertexInputAttributeDescription, format);
VKA32_SAME_OFFSET(VertexInputAttributeDescription, offset);
VKA32_SAME_SIZE(PipelineVertexInputStateCreateInfo);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, vertexBindingDescriptionCount);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, pVertexBindingDescriptions);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, vertexAttributeDescriptionCount);
VKA32_SAME_OFFSET(PipelineVertexInputStateCreateInfo, pVertexAttributeDescriptions);
VKA32_SAME_SIZE(PipelineInputAssemblyStateCreateInfo);
VKA32_SAME_OFFSET(PipelineInputAssemblyStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineInputAssemblyStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineInputAssemblyStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineInputAssemblyStateCreateInfo, topology);
VKA32_SAME_OFFSET(PipelineInputAssemblyStateCreateInfo, primitiveRestartEnable);
VKA32_SAME_SIZE(PipelineTessellationStateCreateInfo);
VKA32_SAME_OFFSET(PipelineTessellationStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineTessellationStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineTessellationStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineTessellationStateCreateInfo, patchControlPoints);
VKA32_SAME_SIZE(PipelineViewportStateCreateInfo);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, viewportCount);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, pViewports);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, scissorCount);
VKA32_SAME_OFFSET(PipelineViewportStateCreateInfo, pScissors);
VKA32_SAME_SIZE(PipelineRasterizationStateCreateInfo);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, depthClampEnable);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, rasterizerDiscardEnable);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, polygonMode);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, cullMode);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, frontFace);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, depthBiasEnable);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, depthBiasConstantFactor);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, depthBiasClamp);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, depthBiasSlopeFactor);
VKA32_SAME_OFFSET(PipelineRasterizationStateCreateInfo, lineWidth);
VKA32_SAME_SIZE(PipelineMultisampleStateCreateInfo);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, rasterizationSamples);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, sampleShadingEnable);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, minSampleShading);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, pSampleMask);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, alphaToCoverageEnable);
VKA32_SAME_OFFSET(PipelineMultisampleStateCreateInfo, alphaToOneEnable);
VKA32_SAME_SIZE(StencilOpState);
VKA32_SAME_OFFSET(StencilOpState, failOp);
VKA32_SAME_OFFSET(StencilOpState, passOp);
VKA32_SAME_OFFSET(StencilOpState, depthFailOp);
VKA32_SAME_OFFSET(StencilOpState, compareOp);
VKA32_SAME_OFFSET(StencilOpState, compareMask);
VKA32_SAME_OFFSET(StencilOpState, writeMask);
VKA32_SAME_OFFSET(StencilOpState, reference);
VKA32_SAME_SIZE(PipelineDepthStencilStateCreateInfo);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, depthTestEnable);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, depthWriteEnable);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, depthCompareOp);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, depthBoundsTestEnable);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, stencilTestEnable);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, front);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, back);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, minDepthBounds);
VKA32_SAME_OFFSET(PipelineDepthStencilStateCreateInfo, maxDepthBounds);
VKA32_SAME_SIZE(PipelineColorBlendAttachmentState);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, blendEnable);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, srcColorBlendFactor);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, dstColorBlendFactor);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, colorBlendOp);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, srcAlphaBlendFactor);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, dstAlphaBlendFactor);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, alphaBlendOp);
VKA32_SAME_OFFSET(PipelineColorBlendAttachmentState, colorWriteMask);
VKA32_SAME_SIZE(PipelineColorBlendStateCreateInfo);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, logicOpEnable);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, logicOp);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, attachmentCount);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, pAttachments);
VKA32_SAME_OFFSET(PipelineColorBlendStateCreateInfo, blendConstants);
VKA32_SAME_SIZE(PipelineDynamicStateCreateInfo);
VKA32_SAME_OFFSET(PipelineDynamicStateCreateInfo, sType);
VKA32_SAME_OFFSET(PipelineDynamicStateCreateInfo, pNext);
VKA32_SAME_OFFSET(PipelineDynamicStateCreateInfo, flags);
VKA32_SAME_OFFSET(PipelineDynamicStateCreateInfo, dynamicStateCount);
VKA32_SAME_OFFSET(PipelineDynamicStateCreateInfo, pDynamicStates);
VKA32_SAME_SIZE(GraphicsPipelineCreateInfo);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, sType);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pNext);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, flags);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, stageCount);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pStages);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pVertexInputState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pInputAssemblyState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pTessellationState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pViewportState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pRasterizationState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pMultisampleState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pDepthStencilState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pColorBlendState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, pDynamicState);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, layout);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, renderPass);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, subpass);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, basePipelineHandle);
VKA32_SAME_OFFSET(GraphicsPipelineCreateInfo, basePipelineIndex);
VKA32_SAME_SIZE(PhysicalDeviceLimits);
VKA32_SAME_OFFSET(PhysicalDeviceLimits, bufferImageGranularity);
VKA32_SAME_OFFSET(PhysicalDeviceLimits, maxViewports);
VKA32_SAME_OFFSET(PhysicalDeviceLimits, viewportSubPixelBits);
VKA32_SAME_OFFSET(PhysicalDeviceLimits, minMemoryMapAlignment);
VKA32_SAME_OFFSET(PhysicalDeviceLimits, minTexelBufferOffsetAlignment);
VKA32_SAME_OFFSET(PhysicalDeviceLimits, nonCoherentAtomSize);
VKA32_SAME_SIZE(PhysicalDeviceSparseProperties);
VKA32_SAME_OFFSET(PhysicalDeviceSparseProperties, residencyNonResidentStrict);
VKA32_SAME_SIZE(PhysicalDeviceProperties);
VKA32_SAME_OFFSET(PhysicalDeviceProperties, limits);
VKA32_SAME_OFFSET(PhysicalDeviceProperties, sparseProperties);
#undef VKA32_SAME_SIZE
#undef VKA32_SAME_OFFSET
#endif
