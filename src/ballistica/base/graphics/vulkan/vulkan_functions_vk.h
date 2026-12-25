// Released under the MIT License. See LICENSE for details.

#ifndef BALLISTICA_BASE_GRAPHICS_VULKAN_VULKAN_FUNCTIONS_VK_H_
#define BALLISTICA_BASE_GRAPHICS_VULKAN_VULKAN_FUNCTIONS_VK_H_

#if BA_ENABLE_VULKAN

// We never link the Vulkan loader: SDL loads it when a Vulkan window
// gets made, and every call goes through the pointers below. So a
// Vulkan-enabled build still starts (on GL) without a loader, or with
// one older than the newest calls here. The build defines
// VK_NO_PROTOTYPES too, so a direct call that skips these is an error.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <string>

namespace ballistica::base {

// Loaded from the loader with no instance.
#define BA_VK_LOADER_FUNCTIONS(X)           \
  X(vkCreateInstance)                       \
  X(vkEnumerateInstanceExtensionProperties) \
  X(vkEnumerateInstanceLayerProperties)

// Loaded for our instance.
#define BA_VK_INSTANCE_FUNCTIONS(X)            \
  X(vkCreateDevice)                            \
  X(vkDestroyInstance)                         \
  X(vkDestroySurfaceKHR)                       \
  X(vkEnumerateDeviceExtensionProperties)      \
  X(vkEnumeratePhysicalDevices)                \
  X(vkGetDeviceProcAddr)                       \
  X(vkGetPhysicalDeviceFeatures)               \
  X(vkGetPhysicalDeviceFeatures2)              \
  X(vkGetPhysicalDeviceFormatProperties)       \
  X(vkGetPhysicalDeviceImageFormatProperties)  \
  X(vkGetPhysicalDeviceMemoryProperties)       \
  X(vkGetPhysicalDeviceProperties)             \
  X(vkGetPhysicalDeviceProperties2)            \
  X(vkGetPhysicalDeviceQueueFamilyProperties)  \
  X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
  X(vkGetPhysicalDeviceSurfaceFormatsKHR)      \
  X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
  X(vkGetPhysicalDeviceSurfaceSupportKHR)

// Loaded for our device. Ones the device's version lacks stay null;
// we only call those where we've checked for them.
#define BA_VK_DEVICE_FUNCTIONS(X) \
  X(vkAcquireNextImageKHR)        \
  X(vkAllocateCommandBuffers)     \
  X(vkAllocateDescriptorSets)     \
  X(vkBeginCommandBuffer)         \
  X(vkCmdBeginRendering)          \
  X(vkCmdBindDescriptorSets)      \
  X(vkCmdBindIndexBuffer)         \
  X(vkCmdBindPipeline)            \
  X(vkCmdBindVertexBuffers)       \
  X(vkCmdBlitImage)               \
  X(vkCmdClearColorImage)         \
  X(vkCmdCopyBuffer)              \
  X(vkCmdCopyBufferToImage)       \
  X(vkCmdCopyImage)               \
  X(vkCmdCopyImageToBuffer)       \
  X(vkCmdDispatch)                \
  X(vkCmdDraw)                    \
  X(vkCmdDrawIndexed)             \
  X(vkCmdDrawIndirect)            \
  X(vkCmdEndRendering)            \
  X(vkCmdPipelineBarrier2)        \
  X(vkCmdPushConstants)           \
  X(vkCmdResetQueryPool)          \
  X(vkCmdSetScissor)              \
  X(vkCmdSetViewport)             \
  X(vkCmdUpdateBuffer)            \
  X(vkCreateBuffer)               \
  X(vkCreateCommandPool)          \
  X(vkCreateComputePipelines)     \
  X(vkCreateDescriptorPool)       \
  X(vkCreateDescriptorSetLayout)  \
  X(vkCreateFence)                \
  X(vkCreateGraphicsPipelines)    \
  X(vkCreateImage)                \
  X(vkCreateImageView)            \
  X(vkCreatePipelineLayout)       \
  X(vkCreateQueryPool)            \
  X(vkCreateSampler)              \
  X(vkCreateSemaphore)            \
  X(vkCreateShaderModule)         \
  X(vkCreateSwapchainKHR)         \
  X(vkDestroyBuffer)              \
  X(vkDestroyCommandPool)         \
  X(vkDestroyDescriptorPool)      \
  X(vkDestroyDescriptorSetLayout) \
  X(vkDestroyDevice)              \
  X(vkDestroyFence)               \
  X(vkDestroyImage)               \
  X(vkDestroyImageView)           \
  X(vkDestroyPipeline)            \
  X(vkDestroyPipelineLayout)      \
  X(vkDestroyQueryPool)           \
  X(vkDestroySampler)             \
  X(vkDestroySemaphore)           \
  X(vkDestroyShaderModule)        \
  X(vkDestroySwapchainKHR)        \
  X(vkDeviceWaitIdle)             \
  X(vkEndCommandBuffer)           \
  X(vkFreeCommandBuffers)         \
  X(vkFreeDescriptorSets)         \
  X(vkGetBufferDeviceAddress)     \
  X(vkGetDeviceQueue)             \
  X(vkGetQueryPoolResults)        \
  X(vkGetSwapchainImagesKHR)      \
  X(vkQueuePresentKHR)            \
  X(vkQueueSubmit)                \
  X(vkResetCommandPool)           \
  X(vkResetFences)                \
  X(vkUpdateDescriptorSets)       \
  X(vkWaitForFences)

// Loaded for our device only when VK_KHR_ray_tracing_pipeline is enabled
// on it (see LoadVulkanRayTracingPipelineFunctions); null otherwise.
#define BA_VK_RAY_PIPELINE_FUNCTIONS(X) \
  X(vkCmdTraceRaysIndirectKHR)          \
  X(vkCmdTraceRaysKHR)                  \
  X(vkCreateRayTracingPipelinesKHR)     \
  X(vkGetRayTracingShaderGroupHandlesKHR)

#define BA_VK_DECLARE_FUNCTION(name) extern PFN_##name name;
extern PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
BA_VK_LOADER_FUNCTIONS(BA_VK_DECLARE_FUNCTION)
BA_VK_INSTANCE_FUNCTIONS(BA_VK_DECLARE_FUNCTION)
BA_VK_DEVICE_FUNCTIONS(BA_VK_DECLARE_FUNCTION)
BA_VK_RAY_PIPELINE_FUNCTIONS(BA_VK_DECLARE_FUNCTION)
#undef BA_VK_DECLARE_FUNCTION

/// Each returns false, naming what's missing in `missing`, if a function
/// every Vulkan version has couldn't be found.
auto LoadVulkanLoaderFunctions(PFN_vkGetInstanceProcAddr get_proc,
                               std::string* missing) -> bool;
auto LoadVulkanInstanceFunctions(VkInstance instance, std::string* missing)
    -> bool;
void LoadVulkanDeviceFunctions(VkDevice device);

/// Call only if the device was made with VK_KHR_ray_tracing_pipeline.
/// Returns false, naming what's missing in `missing`, if any is absent.
auto LoadVulkanRayTracingPipelineFunctions(VkDevice device,
                                           std::string* missing) -> bool;

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN

#endif  // BALLISTICA_BASE_GRAPHICS_VULKAN_VULKAN_FUNCTIONS_VK_H_
