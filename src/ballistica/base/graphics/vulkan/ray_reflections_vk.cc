// Released under the MIT License. See LICENSE for details.
//
// Ray traced reflections for the Vulkan renderer: shiny surfaces show
// the actual scene instead of a fixed cube map.
//
// With "Ray Traced Reflections" on, the main view's camera target gets
// two more color attachments until the frame's trace: a weight target
// and a surface target (see shaders/reflect_surface.glsl). Opaque
// reflecting object draws there skip their cube map sample and write
// both instead (push params.y flag 8); other opaque world draws write
// zeros. As a backstop, the trace also compares the surface's distance
// with the depth buffer. Once the camera's opaque passes are done
// (CameraOpaqueDone), a ray tracing pipeline (shaders/reflect.rgen,
// .rmiss, .rchit) traces reflecting pixels and writes what that adds to
// the color into reflect_add_, less how far below black the draw's own
// color came out (the color target clamped that away). A full-screen draw
// puts that into the color, before the transparent passes. Under MSAA the
// trace reads the targets and depth of each pixel's first sample that
// reflects.
//
// Rays stray from the mirror direction as far as the reflection type is
// blurry, a different way each frame, and what they hit is averaged over
// frames (reflect_history_ and reflect_info_, last frame's and this
// one's). As in ray_history_vk.cc, pixels find their history by their
// draw's motion and last frame's camera, and drop it where that saw
// another surface. It gets shorter while something moving is in view, and
// the faster the reflection turns, as with a spinning box.
//
// Rays that miss show the pixel's own cube map, times the weight, just as
// the draw would have added it. Rays that hit something show it as the
// scene does: its full material (shaders/object_material.glsl, shared
// with object draws), the ray traced lights, and the sun's shadow, from
// one more ray. Those replace part of the surface's color instead of
// adding to it: reflect_add_'s alpha holds how much (0 for misses), from
// the reflection type and the viewing angle (HitStrength in
// reflect.rgen). The weights were made for mostly black cube maps, and
// adding a whole lit scene by them turned surfaces white.
//
// Each frame either traces or samples cube maps everywhere: draws skip
// their cube map only in a scope that has the targets, and every such
// scope is traced. See
// docs/superpowers/specs/2026-12-22-rt-reflections-design.md.
//
// Debug: BA_VULKAN_RT_REFLECT_MISS=1 shades every ray as a miss (the
// frame should match the cube map frame), BA_VULKAN_RT_REFLECT_DEBUG_
// WEIGHT=1 shows the weight alone, BA_VULKAN_RT_DEBUG=reflections (or
// the dev console's Vulkan tab) the traced result alone.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/vulkan/ray_pass_vk.h"
#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "ballistica/base/graphics/vulkan/shaders_spv.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"
#include "ballistica/core/platform/platform.h"
#include "external/vulkan_memory_allocator/vk_mem_alloc.h"

namespace ballistica::base {

namespace {

/// Ray generation's push constants (keep in step with reflect.rgen).
struct ReflectTracePush {
  float inv_view_proj[16];
  float cam_pos[4];
  float viewport[4];
  float params[4];
  float sun[4];
  float tint[4];
  float prev_view_proj[16];
  float prev_cam_pos[4];
  float look[4];
};

/// reflect.rgen's flags (params.z).
constexpr int kTraceMiss = 1;
constexpr int kTraceDebugWeight = 2;
constexpr int kTraceDebugResult = 4;
constexpr int kTraceShadowAll = 8;
constexpr int kTraceAllStill = 16;

/// How many frames before this one reflect.rgen's ReadHistory still looks
/// for hits on moving things in.
constexpr uint32_t kMovingHeardFrames = 3;

/// The debug flags the environment and the debug view ask for.
auto TraceDebugFlags(int debug_view) -> int {
  static const int flags = [] {
    int out = 0;
    auto is_on = [](const char* name) {
      auto env = g_core->platform->GetEnv(name);
      return env && *env != "0";
    };
    if (is_on("BA_VULKAN_RT_REFLECT_MISS")) {
      out |= kTraceMiss;
    }
    if (is_on("BA_VULKAN_RT_REFLECT_DEBUG_WEIGHT")) {
      out |= kTraceDebugWeight;
    }
    return out;
  }();
  return flags
         | (debug_view == Renderer::kDebugViewReflections ? kTraceDebugResult
                                                          : 0);
}

/// The trace's own set (reflect.rgen's set 0): 0 to 2 the weight, surface
/// and depth to read, 3 the result to write, 4 the frame's lights, 5 its
/// motion matrices, 6 and 7 last frame's history and its info, 8 and 9
/// this frame's, 10 the tiles to cover.
/// 10 the tiles to trace.
constexpr uint32_t kTraceBindings = 11;

auto TraceBindingType(uint32_t binding) -> VkDescriptorType {
  return binding < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
         : binding == 4 || binding == 5 || binding == 10
             ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
             : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
}

/// Ray generation's, and what lists the tiles for it.
constexpr VkShaderStageFlags kTraceShaders =
    VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_COMPUTE_BIT;
constexpr VkPipelineStageFlags2 kTraceStages =
    kRayStage | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

/// Pixels a tile spans each way (see shaders/reflect_tiles.glsl).
constexpr uint32_t kTileSize = 8;

/// The start of the tile buffer: what the trace and the combine's draw
/// take from it. The listed tiles come right after.
struct ReflectTilesHeader {
  VkTraceRaysIndirectCommandKHR trace{kTileSize, 0, 1};
  uint32_t unused{};
  VkDrawIndirectCommand draw{6, 0, 0, 0};
};
static_assert(offsetof(ReflectTilesHeader, draw) == 16);
static_assert(sizeof(ReflectTilesHeader) == 32);

/// reflect_tiles.comp's flags, besides which info image gets written.
constexpr int kTilesReset = 2;
constexpr int kTilesAll = 4;

}  // namespace

auto RendererVK::ReflectionTypeForName_(const std::string& name) -> uint8_t {
  // Asset names look like "<package>:<path>/reflection_soft".
  constexpr const char* kNames[] = {
      "reflection_char",  "reflection_powerup", "reflection_soft",
      "reflection_sharp", "reflection_sharper", "reflection_sharpest"};
  auto pos = name.find_last_of(":/");
  std::string leaf = pos == std::string::npos ? name : name.substr(pos + 1);
  for (int i = 0; i < 6; i++) {
    if (leaf == kNames[i]) {
      return static_cast<uint8_t>(i + 1);
    }
  }
  return kDefaultReflectionType;
}

void RendererVK::BeginReflectionFrame_() {
  reflect_cleared_ = reflect_scope_ = reflect_drawn_ = false;
  // Only last frame's results are history, not older ones.
  reflect_history_valid_ = reflect_wrote_ && view_prev_set_;
  reflect_wrote_ = false;
  // They go on the camera target, which lower qualities don't have. A
  // frame that starts before it's there keeps its cube maps.
  // (Misses need the bindless cube maps; WantRayTracing_ checked for
  // what they and the targets take.)
  bool want = ReflectionsWanted_() && HistoryTarget_() != nullptr;
  assert(!want || bindless_set_ != VK_NULL_HANDLE);
  bool msaa = want && main_view_data()->camera_msaa_render_target.exists();
  reflections_active_ = want
                        && ReflectionSamplesSupported_(
                            msaa ? msaa_samples_ : VK_SAMPLE_COUNT_1_BIT)
                        && ReflectionPipeline_(msaa) != VK_NULL_HANDLE;
}

auto RendererVK::ReflectionSamplesSupported_(
    VkSampleCountFlagBits samples) const -> bool {
  // The trace reads single samples of the targets and of depth.
  return samples == VK_SAMPLE_COUNT_1_BIT
         || (reflect_sample_counts_ & reflect_depth_sample_counts_ & samples)
                != 0;
}

auto RendererVK::ReflectionAttachments_(RenderTarget* target,
                                        const ImageVK* color,
                                        VkSampleCountFlagBits samples,
                                        ImageVK** weight, ImageVK** surface)
    -> bool {
  if (target != HistoryTarget_() || !ReflectionSamplesSupported_(samples)) {
    return false;
  }
  reflect_need_w_ = color->width;
  reflect_need_h_ = color->height;
  reflect_need_samples_ = samples;
  *surface = SurfaceAttachment_(color, samples);
  // Images for a different size get replaced at the end of the frame. (With
  // the right images there's a pipeline too, unless the target changed
  // since the frame began.)
  if (*surface == nullptr
      || reflect_pipelines_[samples != VK_SAMPLE_COUNT_1_BIT].pipeline
             == VK_NULL_HANDLE
      || reflect_weight_.image == VK_NULL_HANDLE
      || reflect_weight_.width != color->width
      || reflect_weight_.height != color->height
      || reflect_weight_.samples != samples) {
    return false;
  }
  *weight = &reflect_weight_;
  return true;
}

void RendererVK::EndReflectionFrame_() {
  uint32_t w = reflect_need_w_;
  uint32_t h = reflect_need_h_;
  VkSampleCountFlagBits samples = reflect_need_samples_;
  reflect_need_w_ = reflect_need_h_ = 0;
  reflections_active_ = false;
  bool have = reflect_weight_.image != VK_NULL_HANDLE;
  bool match = have && w != 0 && reflect_weight_.width == w
               && reflect_weight_.height == h
               && reflect_weight_.samples == samples;
  if (match || (!have && w == 0)) {
    return;
  }
  // Frames in flight may still use the old ones.
  DestroyImageDeferred(&reflect_weight_);
  for (int i = 0; i < 2; i++) {
    DestroyImageDeferred(&reflect_history_[i]);
    DestroyImageDeferred(&reflect_info_[i]);
  }
  reflect_wrote_ = false;
  DestroyImageDeferred(&reflect_add_);
  DestroyBufferDeferred(&reflect_tiles_);
  FreeTextureSetDeferred(reflect_add_set_);
  reflect_add_set_ = VK_NULL_HANDLE;
  if (w == 0) {
    return;
  }
  // They start out undefined; the first rendering scope (targets) or
  // trace (the rest) sets their layouts.
  VkImageUsageFlags target_usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  reflect_weight_ = CreateImage(w, h, 1, kReflectWeightFormat, target_usage,
                                VK_IMAGE_ASPECT_COLOR_BIT, 1, samples);
  VkImageUsageFlags storage_usage =
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  for (int i = 0; i < 2; i++) {
    reflect_history_[i] =
        CreateImage(w, h, 1, kReflectResultFormat, VK_IMAGE_USAGE_STORAGE_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT);
    reflect_info_[i] =
        CreateImage(w, h, 1, kReflectInfoFormat, VK_IMAGE_USAGE_STORAGE_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT);
  }
  reflect_add_ = CreateImage(w, h, 1, kReflectResultFormat, storage_usage,
                             VK_IMAGE_ASPECT_COLOR_BIT);
  reflect_tiles_ = CreateDeviceBuffer_(
      sizeof(ReflectTilesHeader)
          + 2 * sizeof(uint32_t) * ((w + kTileSize - 1) / kTileSize)
                * ((h + kTileSize - 1) / kTileSize),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
          | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
          | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
  reflect_tiles_new_ = true;
  reflect_add_set_ = AllocateTextureSet(
      reflect_add_.view, GetSampler(TextureWrapping::kClamp,
                                    TextureWrapping::kClamp, false, false));
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                       "Ray traced reflections: " + std::to_string(w) + "x"
                           + std::to_string(h)
                           + (samples != VK_SAMPLE_COUNT_1_BIT
                                  ? ", " + std::to_string(samples) + " samples"
                                  : "")
                           + ".");
}

void RendererVK::TraceReflections_(ImageVK* depth,
                                   VkSampleCountFlagBits samples,
                                   const Rect& viewport) {
  bool multisampled = samples != VK_SAMPLE_COUNT_1_BIT;
  if (reflect_add_.image == VK_NULL_HANDLE) {
    return;
  }
  VkDescriptorSet set = reflect_sets_[frame_slot_];

  // This slot's set: nothing in flight uses it now. Written each time
  // rather than when the views change, since a new image (the engine can
  // replace the camera's depth whenever it likes) could reuse an old
  // view's handle.
  const ImageVK& history_in = reflect_history_[reflect_history_write_ ^ 1];
  const ImageVK& info_in = reflect_info_[reflect_history_write_ ^ 1];
  const ImageVK& history_out = reflect_history_[reflect_history_write_];
  const ImageVK& info_out = reflect_info_[reflect_history_write_];
  VkImageView views[kTraceBindings]{
      reflect_weight_.view, surface_image_.view, depth->view,
      reflect_add_.view,    VK_NULL_HANDLE,      VK_NULL_HANDLE,
      history_in.view,      info_in.view,        history_out.view,
      info_out.view,        VK_NULL_HANDLE};
  VkSampler sampler = GetSampler(TextureWrapping::kClamp,
                                 TextureWrapping::kClamp, false, false);
  const FrameResources& frame = frames_[frame_slot_];
  VkDescriptorImageInfo infos[kTraceBindings];
  VkDescriptorBufferInfo buffers[kTraceBindings];
  VkWriteDescriptorSet writes[kTraceBindings];
  for (uint32_t i = 0; i < kTraceBindings; i++) {
    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[i].dstSet = set;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = TraceBindingType(i);
    switch (writes[i].descriptorType) {
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        buffers[i] = {i == 4   ? frame.lights.buffer
                      : i == 5 ? frame.motion.buffer
                               : reflect_tiles_.buffer,
                      0, VK_WHOLE_SIZE};
        writes[i].pBufferInfo = &buffers[i];
        break;
      case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        infos[i] = {VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL};
        writes[i].pImageInfo = &infos[i];
        break;
      default:
        infos[i] = {sampler, views[i],
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[i].pImageInfo = &infos[i];
        break;
    }
  }
  vkUpdateDescriptorSets(device_, kTraceBindings, writes, 0, nullptr);

  // The targets and depth, from what drew them to the trace; the result
  // image, from last frame's combine to the trace. (Single-sample depth
  // already went readable as the scope ended, for fragment shaders.)
  constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr VkAccessFlags2 kSampled = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  std::vector<VkImageMemoryBarrier2> before;
  for (ImageVK* image : {&reflect_weight_, &surface_image_}) {
    before.push_back(Barrier(image->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             image->layout, kRead,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                             kColorAccess, kTraceStages, kSampled));
    image->layout = kRead;
  }
  before.push_back(
      Barrier(depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, depth->layout, kRead,
              kDepthStages | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
              kDepthAccess, kRayStage, kSampled));
  before.push_back(Barrier(reflect_add_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                           reflect_add_.layout, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kSampled,
                           kRayStage, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT));
  reflect_add_.layout = VK_IMAGE_LAYOUT_GENERAL;
  // Last frame's trace wrote what this one reads, and read what this one
  // writes. (New ones hold nothing yet, and aren't read.)
  for (int i = 0; i < 2; i++) {
    bool write = i == reflect_history_write_;
    for (ImageVK* image : {&reflect_history_[i], &reflect_info_[i]}) {
      before.push_back(Barrier(
          image->image, VK_IMAGE_ASPECT_COLOR_BIT, image->layout,
          VK_IMAGE_LAYOUT_GENERAL, kRayStage,
          write ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
          kRayStage,
          write ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                : VK_ACCESS_2_SHADER_STORAGE_READ_BIT));
      image->layout = VK_IMAGE_LAYOUT_GENERAL;
    }
  }
  GPUMark_("reflect tiles");
  // The tile list starts over, once last frame is done with it.
  constexpr VkPipelineStageFlags2 kTileUsers =
      kTraceStages | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT
      | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT;
  BufferBarrier_(reflect_tiles_, kTileUsers, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
  ReflectTilesHeader header;
  vkCmdUpdateBuffer(cmd_, reflect_tiles_.buffer, 0, sizeof(header), &header);
  BufferBarrier_(
      reflect_tiles_, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | kTraceStages,
      VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_SHADER_STORAGE_READ_BIT
          | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  Barriers(cmd_, before);

  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                    reflect_pipelines_[multisampled ? 1 : 0].pipeline);
  VkDescriptorSet sets[3]{set, ray_frames_[frame_slot_].set, bindless_set_};
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          reflect_layout_, 0, 3, sets, 0, nullptr);
  ReflectTracePush push{};
  Matrix44f inv = surface_view_proj_.Inverse();
  memcpy(push.inv_view_proj, inv.m, sizeof(push.inv_view_proj));
  push.cam_pos[0] = surface_cam_.x;
  push.cam_pos[1] = surface_cam_.y;
  push.cam_pos[2] = surface_cam_.z;
  // Where this frame's rays are in their sequence, whose steps are 1024ths.
  push.cam_pos[3] = static_cast<float>(frame_number_ % 1024);
  push.viewport[0] = viewport.l;
  push.viewport[1] = viewport.b;
  push.viewport[2] = viewport.width();
  push.viewport[3] = viewport.height();
  push.params[0] = surface_depth_min_;
  push.params[1] = surface_depth_max_ - surface_depth_min_;
  push.params[2] = static_cast<float>(
      TraceDebugFlags(debug_view_)
      | ((ray_features_ & kObjectRayShadows) != 0 ? kTraceShadowAll : 0)
      | (frame_number_ > ray_moving_frame_ + kMovingHeardFrames ? kTraceAllStill
                                                                : 0));
  push.params[3] = PixelWidening_(viewport);
  // Not from the frame uniforms, which only have the sun while object
  // draws trace rays too.
  ComputeSunDirection_(push.sun);
  push.sun[3] = 1.0f - ray_settings_.shadow_strength;
  for (int i = 0; i < 3; i++) {
    push.tint[i] = tint().v[i] * ambient_color().v[i];
  }
  push.tint[3] = lights_active_ ? static_cast<float>(light_count_) : 0.0f;
  // Nor last frame's camera. History is laid out by the viewport.
  bool same_viewport =
      viewport.l == reflect_viewport_.l && viewport.r == reflect_viewport_.r
      && viewport.b == reflect_viewport_.b && viewport.t == reflect_viewport_.t;
  memcpy(push.prev_view_proj, view_proj_prev_.m, sizeof(push.prev_view_proj));
  push.prev_cam_pos[0] = cam_prev_.x;
  push.prev_cam_pos[1] = cam_prev_.y;
  push.prev_cam_pos[2] = cam_prev_.z;
  push.prev_cam_pos[3] = reflect_history_valid_ && same_viewport ? 1.0f : 0.0f;
  reflect_viewport_ = viewport;
  push.look[0] = look_.shininess;
  push.look[1] = look_.powerup_shine;
  push.look[2] = look_.blur;
  bool all_tiles =
      (TraceDebugFlags(debug_view_) & (kTraceDebugWeight | kTraceDebugResult))
      != 0;
  push.look[3] = static_cast<float>(reflect_history_write_
                                    | (reflect_tiles_new_ ? kTilesReset : 0)
                                    | (all_tiles ? kTilesAll : 0));
  reflect_tiles_new_ = false;
  vkCmdPushConstants(cmd_, reflect_layout_, kTraceShaders, 0, sizeof(push),
                     &push);

  // Find the tiles with something to do.
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE,
                    reflect_tile_pipelines_[multisampled ? 1 : 0]);
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, reflect_layout_,
                          0, 1, sets, 0, nullptr);
  constexpr uint32_t kGroup = 8 * kTileSize;
  vkCmdDispatch(cmd_, (reflect_add_.width + kGroup - 1) / kGroup,
                (reflect_add_.height + kGroup - 1) / kGroup, 1);
  BufferBarrier_(reflect_tiles_, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                 VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kTileUsers,
                 VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT
                     | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT
                     | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
  GPUMark_("reflect trace");

  const VkStridedDeviceAddressRegionKHR* regions =
      reflect_pipelines_[multisampled ? 1 : 0].regions;
  vkCmdTraceRaysIndirectKHR(cmd_, &regions[0], &regions[1], &regions[2],
                            &regions[3], BufferAddress_(reflect_tiles_));
  reflect_wrote_ = true;
  reflect_history_write_ ^= 1;

  // Back where drawing expects them, after the trace's reads; the
  // result to the combine.
  std::vector<VkImageMemoryBarrier2> after;
  for (ImageVK* image : {&reflect_weight_, &surface_image_}) {
    after.push_back(Barrier(
        image->image, VK_IMAGE_ASPECT_COLOR_BIT, kRead,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRayStage, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kColorAccess));
    image->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  }
  after.push_back(Barrier(depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead,
                          VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                          kRayStage, VK_ACCESS_2_NONE, kDepthStages,
                          kDepthAccess));
  depth->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  after.push_back(Barrier(reflect_add_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_GENERAL, kRead, kRayStage,
                          VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kSampled));
  reflect_add_.layout = kRead;
  Barriers(cmd_, after);
}

void RendererVK::CombineReflections_(VkFormat color_format,
                                     VkFormat depth_format,
                                     VkSampleCountFlagBits samples) {
  if (reflect_add_set_ == VK_NULL_HANDLE || !rendering_active_) {
    return;
  }
  ApplyViewport_();
  int debug = TraceDebugFlags(debug_view_);
  bool overwrite = (debug & (kTraceDebugWeight | kTraceDebugResult)) != 0;
  VkPipeline pipeline = ReflectCombinePipeline_(
      color_format, depth_format, samples, history_scope_, overwrite);
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  // Its static state (no depth test, no culling) replaces the dynamic
  // state drawing sets; the next draw sets that again.
  bound_pipeline_key_ = kNoPipeline;
  dynamic_state_dirty_ = true;
  if (bound_sets_[kColorSlot] != reflect_add_set_) {
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipeline_layout_, kColorSlot, 1, &reflect_add_set_,
                            0, nullptr);
    bound_sets_[kColorSlot] = reflect_add_set_;
  }
  // From tiles to clip space, across the viewport.
  float w = viewport_rect_.width();
  float h = viewport_rect_.height();
  float to_clip[4]{2.0f * kTileSize / w, 2.0f * kTileSize / h,
                   -2.0f * viewport_rect_.l / w - 1.0f,
                   -2.0f * viewport_rect_.b / h - 1.0f};
  vkCmdPushConstants(cmd_, pipeline_layout_,
                     VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                     0, sizeof(to_clip), to_clip);
  VkDeviceSize list = sizeof(ReflectTilesHeader);
  vkCmdBindVertexBuffers(cmd_, 0, 1, &reflect_tiles_.buffer, &list);
  bound_vertex_buffers_[0] = VK_NULL_HANDLE;
  vkCmdDrawIndirect(cmd_, reflect_tiles_.buffer,
                    offsetof(ReflectTilesHeader, draw), 1, 0);
  stats()->draw_calls++;
}

auto RendererVK::ReflectCombinePipeline_(VkFormat color_format,
                                         VkFormat depth_format,
                                         VkSampleCountFlagBits samples,
                                         bool history, bool overwrite)
    -> VkPipeline {
  // Bit 63 keeps these apart from PipelineKey's keys.
  uint64_t key = (uint64_t{1} << 63) | static_cast<uint64_t>(color_format)
                 | (static_cast<uint64_t>(depth_format) << 16)
                 | (static_cast<uint64_t>(samples) << 32)
                 | (static_cast<uint64_t>(history) << 40)
                 | (static_cast<uint64_t>(overwrite) << 41);
  auto i = pipelines_.find(key);
  if (i != pipelines_.end()) {
    return i->second;
  }
  VkPipeline pipeline = CreateCombinePipeline_(
      color_format, depth_format, samples, history, overwrite,
      reflect_combine_vert_, reflect_combine_frag_, pipeline_layout_);
  pipelines_[key] = pipeline;
  return pipeline;
}

auto RendererVK::CreateCombinePipeline_(
    VkFormat color_format, VkFormat depth_format, VkSampleCountFlagBits samples,
    bool history, bool overwrite, VkShaderModule vert, VkShaderModule frag,
    VkPipelineLayout layout) -> VkPipeline {
  VkPipelineVertexInputStateCreateInfo vinput{
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  // Reflections' only draws the tiles in a list, one per instance.
  VkVertexInputBindingDescription tile_binding{0, sizeof(uint32_t),
                                               VK_VERTEX_INPUT_RATE_INSTANCE};
  VkVertexInputAttributeDescription tile_attribute{0, 0, VK_FORMAT_R16G16_UINT,
                                                   0};
  if (vert == reflect_combine_vert_) {
    vinput.vertexBindingDescriptionCount = 1;
    vinput.pVertexBindingDescriptions = &tile_binding;
    vinput.vertexAttributeDescriptionCount = 1;
    vinput.pVertexAttributeDescriptions = &tile_attribute;
  }
  VkPipelineInputAssemblyStateCreateInfo assembly{
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipelineViewportStateCreateInfo viewport{
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  viewport.viewportCount = 1;
  viewport.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo raster{
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo ms{
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = samples;
  VkPipelineDepthStencilStateCreateInfo ds{
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  // Over color only (alpha and history stay as they are), dimming it by
  // the source's alpha.
  VkPipelineColorBlendAttachmentState atts[2]{};
  atts[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                           | VK_COLOR_COMPONENT_B_BIT;
  if (!overwrite) {
    atts[0].blendEnable = VK_TRUE;
    atts[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    atts[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    atts[0].colorBlendOp = VK_BLEND_OP_ADD;
    atts[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    atts[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    atts[0].alphaBlendOp = VK_BLEND_OP_ADD;
  }
  VkPipelineColorBlendStateCreateInfo cb{
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = history ? 2 : 1;
  cb.pAttachments = atts;
  VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                     VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dyn{
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dyn.dynamicStateCount = static_cast<uint32_t>(std::size(dynamic_states));
  dyn.pDynamicStates = dynamic_states;
  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0].sType = stages[1].sType =
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vert;
  stages[0].pName = "main";
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = frag;
  stages[1].pName = "main";
  VkFormat color_formats[2] = {color_format, kHistoryFormat};
  VkPipelineRenderingCreateInfo rendering{
      VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  rendering.colorAttachmentCount = cb.attachmentCount;
  rendering.pColorAttachmentFormats = color_formats;
  rendering.depthAttachmentFormat = depth_format;
  VkGraphicsPipelineCreateInfo info{
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  info.pNext = &rendering;
  info.stageCount = 2;
  info.pStages = stages;
  info.pVertexInputState = &vinput;
  info.pInputAssemblyState = &assembly;
  info.pViewportState = &viewport;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &ms;
  info.pDepthStencilState = &ds;
  info.pColorBlendState = &cb;
  info.pDynamicState = &dyn;
  info.layout = layout;
  VkPipeline pipeline{};
  BA_VK_CHECK(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info,
                                        nullptr, &pipeline));
  return pipeline;
}

void RendererVK::CreateReflectionLayout_() {
  // Set 0: see TraceBindingType; set 1: the scene (the ray set); set 2:
  // the bindless textures.
  VkDescriptorSetLayoutBinding bindings[kTraceBindings]{};
  VkDescriptorPoolSize psizes[3]{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 0},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}};
  for (uint32_t b = 0; b < kTraceBindings; b++) {
    bindings[b].binding = b;
    bindings[b].descriptorType = TraceBindingType(b);
    bindings[b].descriptorCount = 1;
    bindings[b].stageFlags = kTraceShaders;
    for (auto& size : psizes) {
      if (size.type == bindings[b].descriptorType) {
        size.descriptorCount += kFramesInFlight;
      }
    }
  }
  VkDescriptorSetLayoutCreateInfo linfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  linfo.bindingCount = kTraceBindings;
  linfo.pBindings = bindings;
  BA_VK_CHECK(vkCreateDescriptorSetLayout(device_, &linfo, nullptr,
                                          &reflect_set_layout_));
  VkDescriptorPoolCreateInfo poolinfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolinfo.maxSets = kFramesInFlight;
  poolinfo.poolSizeCount = 3;
  poolinfo.pPoolSizes = psizes;
  BA_VK_CHECK(
      vkCreateDescriptorPool(device_, &poolinfo, nullptr, &reflect_pool_));
  for (auto& set : reflect_sets_) {
    VkDescriptorSetAllocateInfo ainfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ainfo.descriptorPool = reflect_pool_;
    ainfo.descriptorSetCount = 1;
    ainfo.pSetLayouts = &reflect_set_layout_;
    BA_VK_CHECK(vkAllocateDescriptorSets(device_, &ainfo, &set));
  }
  VkDescriptorSetLayout layouts[3]{reflect_set_layout_, ray_set_layout_,
                                   bindless_layout_};
  // What the device was checked for (see PickPhysicalDevice_).
  static_assert(sizeof(ReflectTracePush) <= sizeof(PushConstants));
  static_assert(offsetof(ReflectTracePush, look) + 3 * sizeof(float) == 236);
  VkPushConstantRange range{kTraceShaders, 0, sizeof(ReflectTracePush)};
  VkPipelineLayoutCreateInfo plinfo{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plinfo.setLayoutCount = 3;
  plinfo.pSetLayouts = layouts;
  plinfo.pushConstantRangeCount = 1;
  plinfo.pPushConstantRanges = &range;
  BA_VK_CHECK(
      vkCreatePipelineLayout(device_, &plinfo, nullptr, &reflect_layout_));
}

auto RendererVK::ReflectionPipeline_(bool multisampled) -> VkPipeline {
  // Only the one in use, as creating them can take half a second each
  // where the driver hasn't cached them.
  RayPipelineVK& pipeline = reflect_pipelines_[multisampled ? 1 : 0];
  if (pipeline.pipeline != VK_NULL_HANDLE || pipeline.failed) {
    return pipeline.pipeline;
  }
  if (reflect_layout_ == VK_NULL_HANDLE) {
    CreateReflectionLayout_();
  }
  // Where it fails, this mode keeps its cube maps (see
  // BeginReflectionFrame_).
  if (multisampled) {
    CreateRayPipeline_("Ray traced reflections (MSAA)", kVkShaderReflectMsRgen,
                       sizeof(kVkShaderReflectMsRgen), reflect_layout_,
                       &pipeline);
  } else {
    CreateRayPipeline_("Ray traced reflections", kVkShaderReflectRgen,
                       sizeof(kVkShaderReflectRgen), reflect_layout_,
                       &pipeline);
  }
  if (pipeline.pipeline != VK_NULL_HANDLE
      && !CreateTilePipeline_(multisampled)) {
    DestroyRayPipeline_(&pipeline);
    pipeline.failed = true;
  }
  return pipeline.pipeline;
}

auto RendererVK::CreateTilePipeline_(bool multisampled) -> bool {
  VkShaderModuleCreateInfo minfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  minfo.codeSize = multisampled ? sizeof(kVkShaderReflectMsTilesComp)
                                : sizeof(kVkShaderReflectTilesComp);
  minfo.pCode =
      multisampled ? kVkShaderReflectMsTilesComp : kVkShaderReflectTilesComp;
  VkShaderModule module{};
  BA_VK_CHECK(vkCreateShaderModule(device_, &minfo, nullptr, &module));
  VkComputePipelineCreateInfo cinfo{
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cinfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
  cinfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cinfo.stage.module = module;
  cinfo.stage.pName = "main";
  cinfo.layout = reflect_layout_;
  VkPipeline* out = &reflect_tile_pipelines_[multisampled ? 1 : 0];
  VkResult result = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &cinfo,
                                             nullptr, out);
  vkDestroyShaderModule(device_, module, nullptr);
  if (result != VK_SUCCESS) {
    *out = VK_NULL_HANDLE;
    g_core->logging->Log(
        LogName::kBaGraphics, LogLevel::kWarning,
        std::string(
            "Ray traced reflections: can't create their tile pipeline (")
            + VkResultName(result) + "); leaving them off in this mode.");
    return false;
  }
  return true;
}

void RendererVK::BufferBarrier_(const BufferVK& buffer,
                                VkPipelineStageFlags2 src_stages,
                                VkAccessFlags2 src_access,
                                VkPipelineStageFlags2 dst_stages,
                                VkAccessFlags2 dst_access) {
  VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
  b.srcStageMask = src_stages;
  b.srcAccessMask = src_access;
  b.dstStageMask = dst_stages;
  b.dstAccessMask = dst_access;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.buffer = buffer.buffer;
  b.size = VK_WHOLE_SIZE;
  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.bufferMemoryBarrierCount = 1;
  dep.pBufferMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd_, &dep);
}

void RendererVK::DestroyReflectionResources_() {
  DestroyImageNow(&reflect_weight_);
  for (int i = 0; i < 2; i++) {
    DestroyImageNow(&reflect_history_[i]);
    DestroyImageNow(&reflect_info_[i]);
  }
  DestroyImageNow(&reflect_add_);
  DestroyBufferNow(&reflect_tiles_);
  DestroyReflectionPipelines_();
}

void RendererVK::DestroyReflectionPipelines_() {
  for (auto& pipeline : reflect_pipelines_) {
    DestroyRayPipeline_(&pipeline);
  }
  // (Destroying null handles does nothing.)
  for (auto& pipeline : reflect_tile_pipelines_) {
    vkDestroyPipeline(device_, pipeline, nullptr);
    pipeline = VK_NULL_HANDLE;
  }
  vkDestroyPipelineLayout(device_, reflect_layout_, nullptr);
  vkDestroyDescriptorPool(device_, reflect_pool_, nullptr);
  vkDestroyDescriptorSetLayout(device_, reflect_set_layout_, nullptr);
  reflect_layout_ = VK_NULL_HANDLE;
  reflect_pool_ = VK_NULL_HANDLE;
  reflect_set_layout_ = VK_NULL_HANDLE;
  for (auto& set : reflect_sets_) {
    set = VK_NULL_HANDLE;
  }
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
