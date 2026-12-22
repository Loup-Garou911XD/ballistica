// Released under the MIT License. See LICENSE for details.
//
// Ray traced lights for the Vulkan renderer: light nodes, shields and
// fuses light the scene as point lights instead of soft blobs in the
// light textures. The engine records each light next to its blobs (see
// RenderView::DrawLight); with "Ray Traced Lights" on, the main view's
// lights go into a per-frame storage buffer (frame set binding 3), the
// blobs are left out (kLightBlobs), and object draws add each light's
// share to the light texture value in the shader, facing included. See
// docs/superpowers/specs/2026-12-22-rt-dynamic-lights-design.md.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <vector>

#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "external/vulkan_memory_allocator/vk_mem_alloc.h"

namespace ballistica::base {

namespace {

/// One light as the shader reads it (std430; keep in step with
/// object_material.glsl's Light).
struct LightGPU {
  float pos_size[4];
  float color_core[4];
  float extra[4];
};

}  // namespace

void RendererVK::CreateLightResources_() {
  for (auto& f : frames_) {
    f.lights = CreateBuffer(kMaxLights * sizeof(LightGPU),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, nullptr);
    VkDescriptorBufferInfo binfo{f.lights.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = f.uniform_set;
    write.dstBinding = 3;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &binfo;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  }
}

void RendererVK::DestroyLightResources_() {
  for (auto& f : frames_) {
    DestroyBufferNow(&f.lights);
  }
}

void RendererVK::SetViewLights(const std::vector<LightDef>* lights) {
  lights_active_ = false;
  if (!ray_tracing_ || !(ray_features_ & kObjectRayLights) || !lights
      || lights->size() > kMaxLights) {
    return;
  }
  // The buffer belongs to this frame's slot, which is only ours once
  // the frame has started.
  BeginFrameIfNeeded_();
  if (cmd_ == VK_NULL_HANDLE) {
    return;
  }
  FrameResources& frame = frames_[frame_slot_];
  auto* out = static_cast<LightGPU*>(frame.lights.mapped);
  for (const LightDef& l : *lights) {
    *out++ = LightGPU{
        {l.position.x, l.position.y, l.position.z, l.size},
        {l.color[0], l.color[1], l.color[2], l.core},
        {l.object_scale, 0.0f, 0.0f, 0.0f},
    };
  }
  if (!lights->empty()) {
    vmaFlushAllocation(allocator_, frame.lights.allocation, 0,
                       lights->size() * sizeof(LightGPU));
  }
  light_count_ = static_cast<int>(lights->size());
  lights_active_ = true;
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
