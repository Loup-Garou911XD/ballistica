// Released under the MIT License. See LICENSE for details.

#ifndef BALLISTICA_BASE_GRAPHICS_VULKAN_RAY_PASS_VK_H_
#define BALLISTICA_BASE_GRAPHICS_VULKAN_RAY_PASS_VK_H_

#if BA_ENABLE_VULKAN

#include <vector>

#include "ballistica/base/graphics/vulkan/renderer_vk.h"

// Helpers for passes that run between rendering scopes, such as the
// reflection trace (see ray_reflections_vk.cc).

namespace ballistica::base {

inline auto AlignUp(VkDeviceSize value, VkDeviceSize alignment)
    -> VkDeviceSize {
  return (value + alignment - 1) / alignment * alignment;
}

/// An image barrier between explicit stages and accesses.
inline auto Barrier(VkImage image, VkImageAspectFlags aspect,
                    VkImageLayout from, VkImageLayout to,
                    VkPipelineStageFlags2 src_stages, VkAccessFlags2 src_access,
                    VkPipelineStageFlags2 dst_stages, VkAccessFlags2 dst_access)
    -> VkImageMemoryBarrier2 {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = src_stages;
  b.srcAccessMask = src_access;
  b.dstStageMask = dst_stages;
  b.dstAccessMask = dst_access;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {aspect, 0, 1, 0, 1};
  return b;
}

inline void Barriers(VkCommandBuffer cmd,
                     const std::vector<VkImageMemoryBarrier2>& barriers) {
  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
  dep.pImageMemoryBarriers = barriers.data();
  vkCmdPipelineBarrier2(cmd, &dep);
}

inline constexpr VkPipelineStageFlags2 kRayStage =
    VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
inline constexpr VkPipelineStageFlags2 kDepthStages =
    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
    | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
inline constexpr VkAccessFlags2 kDepthAccess =
    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
    | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
inline constexpr VkAccessFlags2 kColorAccess =
    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
    | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN

#endif  // BALLISTICA_BASE_GRAPHICS_VULKAN_RAY_PASS_VK_H_
