// Released under the MIT License. See LICENSE for details.
//
// Hit data for the Vulkan renderer's ray scene: what a ray can find out
// about what it hit. Each scene instance gets a row in a per-frame
// instance table (RayInstanceGPU, ray set binding 1, indexed by the
// instance's custom index) with its vertex and index buffer addresses,
// material colors and texture slots. Every texture gets a permanent
// slot in one of two bindless arrays (bindless_set_: 2D textures and
// cube maps), slot 0 white; a slot is freed through the deferred
// delete, so a frame in flight whose rows name it never sees another
// texture there. Shaders read rows and vertices with
// shaders/ray_hit.glsl. See
// docs/superpowers/specs/2026-12-22-rt-reflections-design.md.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"
#include "ballistica/core/logging/logging_macros.h"
#include "ballistica/core/platform/platform.h"

namespace ballistica::base {

namespace {

#if BA_DEBUG_BUILD
/// BA_VULKAN_RT_SLOT_STRESS=1 (debug builds): every 60 frames, every
/// texture moves to a new slot and frees its old one, to exercise slot
/// reuse against frames in flight.
auto SlotStress() -> bool {
  static const bool stress = [] {
    auto env = g_core->platform->GetEnv("BA_VULKAN_RT_SLOT_STRESS");
    return env && *env == "1";
  }();
  return stress;
}
#endif

}  // namespace

auto RendererVK::TextureArraysFit_() const -> bool {
  VkPhysicalDeviceVulkan12Properties p12{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
  VkPhysicalDeviceProperties2 p2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  p2.pNext = &p12;
  vkGetPhysicalDeviceProperties2(physical_device_, &p2);
  // Combined image samplers count as both samplers and sampled images.
  uint32_t total = kMaxTextureSlots + kMaxCubeSlots;
  return p12.maxDescriptorSetUpdateAfterBindSampledImages >= total
         && p12.maxDescriptorSetUpdateAfterBindSamplers >= total
         && p12.maxPerStageDescriptorUpdateAfterBindSampledImages >= total
         && p12.maxPerStageDescriptorUpdateAfterBindSamplers >= total
         && p12.maxPerStageUpdateAfterBindResources >= total;
}

void RendererVK::CreateHitDataResources_() {
  if (!bindless_supported_) {
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kInfo,
                         "Vulkan hit data: no descriptor indexing, so no"
                         " texture slots.");
    return;
  }
  if (!TextureArraysFit_()) {
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kInfo,
                         "Vulkan hit data: texture arrays too big for this"
                         " device, so no texture slots.");
    bindless_supported_ = false;
    return;
  }

  VkDescriptorSetLayoutBinding bindings[2]{};
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  bindings[0].descriptorCount = kMaxTextureSlots;
  // Whichever stages end up shading hits.
  bindings[0].stageFlags = VK_SHADER_STAGE_ALL;
  bindings[1] = bindings[0];
  bindings[1].binding = 1;
  bindings[1].descriptorCount = kMaxCubeSlots;
  // Slots get written while frames in flight read others.
  VkDescriptorBindingFlags flags[2];
  flags[0] = flags[1] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
                        | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                        | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo finfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
  finfo.bindingCount = 2;
  finfo.pBindingFlags = flags;
  VkDescriptorSetLayoutCreateInfo linfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  linfo.pNext = &finfo;
  linfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
  linfo.bindingCount = 2;
  linfo.pBindings = bindings;
  BA_VK_CHECK(
      vkCreateDescriptorSetLayout(device_, &linfo, nullptr, &bindless_layout_));
  VkDescriptorPoolSize psize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                             kMaxTextureSlots + kMaxCubeSlots};
  VkDescriptorPoolCreateInfo poolinfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolinfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
  poolinfo.maxSets = 1;
  poolinfo.poolSizeCount = 1;
  poolinfo.pPoolSizes = &psize;
  BA_VK_CHECK(
      vkCreateDescriptorPool(device_, &poolinfo, nullptr, &bindless_pool_));
  VkDescriptorSetAllocateInfo ainfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ainfo.descriptorPool = bindless_pool_;
  ainfo.descriptorSetCount = 1;
  ainfo.pSetLayouts = &bindless_layout_;
  BA_VK_CHECK(vkAllocateDescriptorSets(device_, &ainfo, &bindless_set_));

  // Every slot starts white (so a stray index reads white, not
  // garbage); slot 0 stays that way.
  VkSampler sampler = GetSampler(TextureWrapping::kRepeat,
                                 TextureWrapping::kRepeat, false, false);
  std::vector<VkDescriptorImageInfo> images(
      kMaxTextureSlots,
      {sampler, white_image_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
  std::vector<VkDescriptorImageInfo> cubes(
      kMaxCubeSlots, {sampler, white_cube_image_.view,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
  VkWriteDescriptorSet writes[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
  writes[0].dstSet = bindless_set_;
  writes[0].dstBinding = 0;
  writes[0].descriptorCount = kMaxTextureSlots;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  writes[0].pImageInfo = images.data();
  writes[1] = writes[0];
  writes[1].dstBinding = 1;
  writes[1].descriptorCount = kMaxCubeSlots;
  writes[1].pImageInfo = cubes.data();
  vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
  texture_slots_.assign(1, TextureSlotVK{});
  cube_slots_.assign(1, TextureSlotVK{});
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                       "Vulkan hit data: texture slots ready.");
}

void RendererVK::DestroyHitDataResources_() {
  if (bindless_pool_ != VK_NULL_HANDLE) {
    vkDestroyDescriptorPool(device_, bindless_pool_, nullptr);
    bindless_pool_ = VK_NULL_HANDLE;
    bindless_set_ = VK_NULL_HANDLE;
  }
  if (bindless_layout_ != VK_NULL_HANDLE) {
    vkDestroyDescriptorSetLayout(device_, bindless_layout_, nullptr);
    bindless_layout_ = VK_NULL_HANDLE;
  }
  texture_slots_.clear();
  cube_slots_.clear();
  free_texture_slots_.clear();
  free_cube_slots_.clear();
}

auto RendererVK::AllocateTextureSlot_(VkImageView view, VkSampler sampler,
                                      bool cube, uint32_t* owner) -> uint32_t {
  if (bindless_set_ == VK_NULL_HANDLE) {
    return 0;
  }
  auto& slots = cube ? cube_slots_ : texture_slots_;
  auto& free_slots = cube ? free_cube_slots_ : free_texture_slots_;
  uint32_t max = cube ? kMaxCubeSlots : kMaxTextureSlots;
  uint32_t slot;
  if (!free_slots.empty()) {
    slot = free_slots.back();
    free_slots.pop_back();
    // Only frames done with it free a slot (ReleaseTextureSlot_).
    uint64_t freed = slots[slot].freed_frame;
    if (freed > completed_frame_number_) {
      BA_LOG_ONCE(LogName::kBaGraphics, LogLevel::kError,
                  "Vulkan hit data: texture slot reused before its frame"
                  " finished.");
    }
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug, [&] {
      return std::string("Vulkan hit data: ") + (cube ? "cube" : "texture")
             + " slot " + std::to_string(slot) + " reused in frame "
             + std::to_string(frame_number_) + " (freed in frame "
             + std::to_string(freed) + ", frames done through "
             + std::to_string(completed_frame_number_) + ").";
    });
  } else if (slots.size() < max) {
    slot = static_cast<uint32_t>(slots.size());
    slots.emplace_back();
  } else {
    BA_LOG_ONCE(LogName::kBaGraphics, LogLevel::kWarning,
                std::string("Vulkan hit data: ") + (cube ? "cube" : "texture")
                    + " slots are full; rays see more textures as white.");
    return 0;
  }
  slots[slot] = {view, sampler, owner, 0};
  VkDescriptorImageInfo image{sampler, view,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = bindless_set_;
  write.dstBinding = cube ? 1 : 0;
  write.dstArrayElement = slot;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  write.pImageInfo = &image;
  vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  return slot;
}

void RendererVK::FreeTextureSlotDeferred_(uint32_t slot, bool cube) {
  if (slot == 0 || bindless_set_ == VK_NULL_HANDLE) {
    return;
  }
  auto& slots = cube ? cube_slots_ : texture_slots_;
  assert(slot < slots.size());
  // No longer anyone's, but not free until this frame is done.
  slots[slot].owner = nullptr;
  DeferredDelete d{frame_number_};
  d.texture_slot = slot;
  d.cube_slot = cube;
  deferred_deletes_.push_back(d);
}

void RendererVK::ReleaseTextureSlot_(uint32_t slot, bool cube,
                                     uint64_t freed_frame) {
  if (bindless_set_ == VK_NULL_HANDLE) {
    return;
  }
  auto& slots = cube ? cube_slots_ : texture_slots_;
  // White again, so a stale index reads white rather than a destroyed
  // view; no frame in flight uses the slot any more.
  VkSampler sampler = GetSampler(TextureWrapping::kRepeat,
                                 TextureWrapping::kRepeat, false, false);
  VkDescriptorImageInfo image{sampler,
                              cube ? white_cube_image_.view : white_image_.view,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = bindless_set_;
  write.dstBinding = cube ? 1 : 0;
  write.dstArrayElement = slot;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  write.pImageInfo = &image;
  vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  slots[slot] = TextureSlotVK{};
  slots[slot].freed_frame = freed_frame;
  (cube ? free_cube_slots_ : free_texture_slots_).push_back(slot);
}

void RendererVK::BeginHitDataFrame_() {
#if BA_DEBUG_BUILD
  if (!SlotStress() || bindless_set_ == VK_NULL_HANDLE
      || frame_number_ % 60 != 0) {
    return;
  }
  // Move every texture to a new slot; the old ones free up once this
  // frame (whose rows may still name them) is done.
  int moved = 0;
  for (bool cube : {false, true}) {
    auto& slots = cube ? cube_slots_ : texture_slots_;
    size_t count = slots.size();
    for (size_t i = 1; i < count; i++) {
      TextureSlotVK entry = slots[i];
      if (entry.owner == nullptr) {
        continue;
      }
      uint32_t slot =
          AllocateTextureSlot_(entry.view, entry.sampler, cube, entry.owner);
      if (slot == 0) {
        continue;
      }
      *entry.owner = slot;
      FreeTextureSlotDeferred_(static_cast<uint32_t>(i), cube);
      moved++;
    }
  }
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug, [&] {
    return "Vulkan hit data: slot stress moved " + std::to_string(moved)
           + " textures in frame " + std::to_string(frame_number_) + ".";
  });
#endif
}

void RendererVK::FillRayInstanceRow_(const RayGeometryVK& geometry, bool moving,
                                     RayInstanceGPU* row) {
  // The std430 layout shaders/ray_hit.glsl reads.
  static_assert(offsetof(RayInstanceGPU, uvs) == 8);
  static_assert(offsetof(RayInstanceGPU, indices) == 16);
  static_assert(offsetof(RayInstanceGPU, position_stride) == 24);
  static_assert(offsetof(RayInstanceGPU, flags) == 48);
  static_assert(offsetof(RayInstanceGPU, tex_cube) == 60);
  static_assert(offsetof(RayInstanceGPU, color) == 64);
  static_assert(offsetof(RayInstanceGPU, colorize_a) == 96);
  static_assert(offsetof(RayInstanceGPU, reflect) == 144);
  static_assert(sizeof(RayInstanceGPU) == 160);
  *row = RayInstanceGPU{};
  row->positions = BufferAddress_(*geometry.positions);
  row->uvs = geometry.has_uvs && geometry.uvs != nullptr
                 ? BufferAddress_(*geometry.uvs)
                 : row->positions;
  row->indices = BufferAddress_(*geometry.indices);
  row->position_stride = static_cast<uint32_t>(geometry.stride);
  row->normal_offset = static_cast<uint32_t>(geometry.normal_offset);
  row->uv_stride = static_cast<uint32_t>(geometry.uv_stride);
  row->uv_offset = static_cast<uint32_t>(geometry.uv_offset);
  row->index_size = geometry.index_type == VK_INDEX_TYPE_UINT32 ? 4 : 2;
  const Material& m = material_;
  switch (m.program) {
    case Program::kObject:
      row->program = kRayProgramObject;
      break;
    case Program::kSimple:
      row->program = kRayProgramSimple;
      break;
    default:
      row->program = kRayProgramOther;
      break;
  }
  const auto& o = m.extra.object;
  uint32_t flags = 0;
  if (moving) {
    flags |= kRayInstanceMoving;
  }
  if (m.program == Program::kObject) {
    if (o.params[0] != 0.0f) {
      flags |= kRayInstancePremultiplied;
    }
    if (m.features & kObjectLightShadow) {
      flags |= kRayInstanceLightShadow;
      if (o.params[1] != 0.0f) {
        flags |= kRayInstanceObjectLight;
      }
    }
  }
  if (geometry.has_normals) {
    flags |= kRayInstanceHasNormals;
  }
  if (geometry.has_uvs && geometry.uvs != nullptr) {
    flags |= kRayInstanceHasUVs;
  }
  row->flags = flags;
  row->tex_color = m.texture_slots[kColorSlot];
  if (m.program == Program::kObject) {
    if (m.features & kObjectColorize) {
      row->tex_colorize = m.texture_slots[kColorizeSlot];
    }
    if (m.features & kObjectReflect) {
      row->tex_cube = m.texture_slots[kReflectionSlot];
    }
  }
  // As DrawMesh_ hands them to the object shader.
  memcpy(row->color, m.color, sizeof(row->color));
  for (int i = 0; i < 3; i++) {
    row->color[i] *= tint().v[i];
  }
  if (m.program == Program::kObject) {
    memcpy(row->add, o.add, sizeof(row->add));
    memcpy(row->colorize_a, o.colorize[0], sizeof(row->colorize_a));
    memcpy(row->colorize_b, o.colorize[1], sizeof(row->colorize_b));
    memcpy(row->colorize_c, o.colorize[2], sizeof(row->colorize_c));
    memcpy(row->reflect, o.reflect, sizeof(row->reflect));
  }
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
