// Released under the MIT License. See LICENSE for details.
//
// Ray traced color bleeding for the Vulkan renderer: light that bounces
// once off nearby surfaces and carries their color. Opaque object draws
// record their surface and material (ray_surfaces_vk.cc). Once they're
// all in (CameraOpaqueDone), rays go out from every other pixel each way
// and get averaged over frames (shaders/bounce_trace.comp), more compute passes
// smooth that between neighbors (bounce_blur.comp), and a full-screen
// draw scales it up along edges and blends it in (bounce_combine.frag),
// ahead of reflections. See
// docs/superpowers/specs/2026-12-24-rt-color-bleeding-design.md.
//
// Debug: BA_VULKAN_RT_DEBUG=bounce (or the dev console's Vulkan tab)
// shows the bounced light alone.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/vulkan/ray_pass_vk.h"
#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "ballistica/base/graphics/vulkan/shaders_spv.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"
#include "ballistica/core/platform/platform.h"

namespace ballistica::base {

namespace {

/// The passes' push constants (keep in step with bounce_common.glsl).
struct BouncePush {
  float prev_view_proj[16];
  float cam_pos[4];
  float prev_cam_pos[4];
  float viewport[4];
  float params[4];
  float sun[4];
  float reach[4];
  float ray_corner[4];
  float ray_dx[4];
  float ray_dy[4];
};

/// bounce_common.glsl's flags (reach.z).
constexpr int kBounceShadowAll = 1;
constexpr int kBounceDebug = 2;

/// The passes' set (bounce_common.glsl): 0 to 2 the surface, depth and
/// material to read, 3 the frame's lights, 4 its motion matrices, 5 to 7
/// last frame's average, its geometry and its age, 8 to 10 this frame's, 11
/// to 14 the average, its geometry and the smoothing's two images to sample,
/// 15 and 16 those two to write, 17 and 18 the lit and the active tiles to
/// write, 19 and 20 those to sample.
constexpr uint32_t kBounceBindings = 21;

/// The compute passes' group size (kTile in bounce_common.glsl).
constexpr uint32_t kBounceTile = 8;

/// See PackBounceGeometry and PackBounceAge (bounce_common.glsl).
constexpr VkFormat kBounceGeometryFormat = VK_FORMAT_R32_UINT;
constexpr VkFormat kBounceAgeFormat = VK_FORMAT_R16_UINT;

auto BounceBindingType(uint32_t binding) -> VkDescriptorType {
  bool sampled =
      binding < 3 || (binding >= 11 && binding < 15) || binding >= 19;
  return sampled       ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
         : binding < 5 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                       : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
}

constexpr VkShaderStageFlags kBounceShaders =
    VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr VkPipelineStageFlags2 kBounceStages =
    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
    | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;

/// What BA_VULKAN_RT_BOUNCE_FAIL makes fail, to test that: "memory" or
/// "pipeline".
auto ForcedFailure() -> const std::string& {
  static const std::string fail =
      g_core->platform->GetEnv("BA_VULKAN_RT_BOUNCE_FAIL").value_or("");
  return fail;
}

}  // namespace

void RendererVK::BeginBounceFrame_() {
  bounce_scope_ = false;
  // Only last frame's results are history, not older ones.
  bounce_history_valid_ = bounce_wrote_ && view_prev_set_;
  bounce_wrote_ = false;
  // As for reflections (see BeginReflectionFrame_).
  bool want = BounceWanted_() && HistoryTarget_() != nullptr;
  bool msaa = want && main_view_data()->camera_msaa_render_target.exists();
  if (want && bounce_no_memory_) {
    auto* target = HistoryTarget_();
    VkSampleCountFlagBits samples =
        msaa ? msaa_samples_ : VK_SAMPLE_COUNT_1_BIT;
    if (static_cast<uint32_t>(target->physical_width()) == bounce_no_memory_w_
        && static_cast<uint32_t>(target->physical_height())
               == bounce_no_memory_h_
        && samples == bounce_no_memory_samples_) {
      want = false;
    } else {
      bounce_no_memory_ = false;
    }
  }
  bounce_active_ = want
                   && ReflectionSamplesSupported_(msaa ? msaa_samples_
                                                       : VK_SAMPLE_COUNT_1_BIT)
                   && BouncePipelines_(msaa);
}

void RendererVK::EndBounceFrame_() {
  // Half the recorded surface's size, for a frame that asked for those.
  uint32_t w = material_needed_ ? (surface_need_w_ + 1) / 2 : 0;
  uint32_t h = material_needed_ ? (surface_need_h_ + 1) / 2 : 0;
  bounce_active_ = false;
  bool have = bounce_blur_[0].image != VK_NULL_HANDLE;
  if (have ? bounce_blur_[0].width == w && bounce_blur_[0].height == h
           : w == 0) {
    return;
  }
  // Frames in flight may still use the old ones.
  for (int i = 0; i < 2; i++) {
    DestroyImageDeferred(&bounce_history_[i]);
    DestroyImageDeferred(&bounce_geometry_[i]);
    DestroyImageDeferred(&bounce_age_[i]);
    DestroyImageDeferred(&bounce_blur_[i]);
    DestroyImageDeferred(&bounce_tiles_[i]);
  }
  bounce_wrote_ = false;
  if (w == 0) {
    return;
  }
  // They start out undefined; the first trace sets their layouts.
  for (int i = 0; i < 2; i++) {
    for (auto [image, format] :
         {std::pair{&bounce_history_[i], kReflectResultFormat},
          std::pair{&bounce_geometry_[i], kBounceGeometryFormat},
          std::pair{&bounce_age_[i], kBounceAgeFormat},
          std::pair{&bounce_blur_[i], kReflectResultFormat},
          std::pair{&bounce_tiles_[i], kBounceAgeFormat}}) {
      uint32_t size = image == &bounce_tiles_[i] ? kBounceTile : 1;
      if (!CreateBounceImage_(
              image, (w + size - 1) / size, (h + size - 1) / size, format,
              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
              VK_SAMPLE_COUNT_1_BIT)) {
        return;
      }
    }
  }
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                       "Ray traced color bleeding: " + std::to_string(w) + "x"
                           + std::to_string(h) + ".");
}

auto RendererVK::CreateBounceImage_(ImageVK* image, uint32_t width,
                                    uint32_t height, VkFormat format,
                                    VkImageUsageFlags usage,
                                    VkSampleCountFlagBits samples) -> bool {
  // One failing is enough.
  if (bounce_no_memory_) {
    return false;
  }
  VkResult result = ForcedFailure() == "memory"
                        ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                        : TryCreateImage(image, width, height, 1, format, usage,
                                         VK_IMAGE_ASPECT_COLOR_BIT, 1, samples);
  if (result == VK_SUCCESS) {
    return true;
  }
  // Frames in flight may still use the ones there are.
  for (int i = 0; i < 2; i++) {
    DestroyImageDeferred(&bounce_history_[i]);
    DestroyImageDeferred(&bounce_geometry_[i]);
    DestroyImageDeferred(&bounce_age_[i]);
    DestroyImageDeferred(&bounce_blur_[i]);
    DestroyImageDeferred(&bounce_tiles_[i]);
  }
  DestroyImageDeferred(&material_image_);
  bounce_wrote_ = false;
  bounce_no_memory_ = true;
  bounce_no_memory_w_ = surface_need_w_;
  bounce_no_memory_h_ = surface_need_h_;
  bounce_no_memory_samples_ = surface_need_samples_;
  g_core->logging->Log(
      LogName::kBaGraphics, LogLevel::kWarning,
      "Not enough memory for ray traced color bleeding at "
          + std::to_string(surface_need_w_) + "x"
          + std::to_string(surface_need_h_) + " (VkResult "
          + std::to_string(result)
          + "); it stays off until its setting, the resolution or MSAA"
            " changes.");
  return false;
}

void RendererVK::RunBounce_(ImageVK* color, ImageVK* depth,
                            const Rect& viewport) {
  if (bounce_blur_[0].image == VK_NULL_HANDLE
      || bounce_blur_[0].width != (surface_image_.width + 1) / 2
      || bounce_blur_[0].height != (surface_image_.height + 1) / 2) {
    return;
  }
  int variant = color->samples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0;
  int now = bounce_history_write_;
  int last = now ^ 1;

  // This slot's set: nothing in flight uses it now. (Written each time, as
  // in TraceReflections_.)
  const FrameResources& frame = frames_[frame_slot_];
  VkDescriptorSet set = bounce_sets_[frame_slot_];
  VkSampler nearest = GetSampler(TextureWrapping::kClamp,
                                 TextureWrapping::kClamp, false, false);
  VkSampler linear =
      GetSampler(TextureWrapping::kClamp, TextureWrapping::kClamp, false, true);
  VkImageView views[kBounceBindings]{
      surface_image_.view,
      depth->view,
      material_image_.view,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      bounce_history_[last].view,
      bounce_geometry_[last].view,
      bounce_age_[last].view,
      bounce_history_[now].view,
      bounce_geometry_[now].view,
      bounce_age_[now].view,
      bounce_history_[now].view,
      bounce_geometry_[now].view,
      bounce_blur_[0].view,
      bounce_blur_[1].view,
      bounce_blur_[0].view,
      bounce_blur_[1].view,
      bounce_tiles_[0].view,
      bounce_tiles_[1].view,
      bounce_tiles_[0].view,
      bounce_tiles_[1].view,
  };
  VkDescriptorImageInfo infos[kBounceBindings];
  VkDescriptorBufferInfo buffers[kBounceBindings];
  VkWriteDescriptorSet writes[kBounceBindings];
  for (uint32_t i = 0; i < kBounceBindings; i++) {
    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[i].dstSet = set;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = BounceBindingType(i);
    if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
      buffers[i] = {i == 3 ? frame.lights.buffer : frame.motion.buffer, 0,
                    VK_WHOLE_SIZE};
      writes[i].pBufferInfo = &buffers[i];
    } else if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
      infos[i] = {VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL};
      writes[i].pImageInfo = &infos[i];
    } else {
      // (Only bounced light gets filtered: whole numbers can't be.)
      bool light = i == 11 || i == 13 || i == 14;
      infos[i] = {light ? linear : nearest, views[i],
                  i < 3 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                        : VK_IMAGE_LAYOUT_GENERAL};
      writes[i].pImageInfo = &infos[i];
    }
  }
  vkUpdateDescriptorSets(device_, kBounceBindings, writes, 0, nullptr);

  // What draws recorded, and depth, from them to these passes.
  constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr VkImageLayout kGeneral = VK_IMAGE_LAYOUT_GENERAL;
  constexpr VkAccessFlags2 kSampled = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  constexpr VkAccessFlags2 kLoad =
      VK_ACCESS_2_SHADER_STORAGE_READ_BIT | kSampled;
  constexpr VkAccessFlags2 kStore = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
  std::vector<VkImageMemoryBarrier2> barriers;
  for (ImageVK* image : {&surface_image_, &material_image_}) {
    barriers.push_back(Barrier(image->image, VK_IMAGE_ASPECT_COLOR_BIT,
                               image->layout, kRead,
                               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                               kColorAccess, kBounceStages, kSampled));
    image->layout = kRead;
  }
  barriers.push_back(
      Barrier(depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, depth->layout, kRead,
              kDepthStages | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
              kDepthAccess, kBounceStages, kSampled));
  depth->layout = kRead;
  // The rest, from last frame's passes.
  for (int i = 0; i < 2; i++) {
    for (ImageVK* image :
         {&bounce_history_[i], &bounce_geometry_[i], &bounce_age_[i],
          &bounce_blur_[i], &bounce_tiles_[i]}) {
      barriers.push_back(Barrier(image->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 image->layout, kGeneral, kBounceStages, kStore,
                                 kBounceStages, kLoad | kStore));
      image->layout = kGeneral;
    }
  }
  Barriers(cmd_, barriers);

  BouncePush push{};
  Matrix44f inv = surface_view_proj_.Inverse();
  memcpy(push.prev_view_proj, view_proj_prev_.m, sizeof(push.prev_view_proj));
  bool same_viewport =
      viewport.l == bounce_viewport_.l && viewport.r == bounce_viewport_.r
      && viewport.b == bounce_viewport_.b && viewport.t == bounce_viewport_.t;
  bounce_viewport_ = viewport;
  for (int i = 0; i < 3; i++) {
    push.cam_pos[i] = surface_cam_.v[i];
    push.prev_cam_pos[i] = cam_prev_.v[i];
  }
  // Where this frame's rays are in their sequence, whose steps are 1024ths.
  push.cam_pos[3] = static_cast<float>(frame_number_ % 1024);
  push.prev_cam_pos[3] = bounce_history_valid_ && same_viewport ? 1.0f : 0.0f;
  push.viewport[0] = viewport.l;
  push.viewport[1] = viewport.b;
  push.viewport[2] = viewport.width();
  push.viewport[3] = viewport.height();
  push.params[0] = surface_depth_min_;
  push.params[1] = surface_depth_max_ - surface_depth_min_;
  push.params[2] = PixelWidening_(viewport);
  push.params[3] = ray_settings_.bounce_strength;
  ComputeSunDirection_(push.sun);
  push.sun[3] = 1.0f - ray_settings_.shadow_strength;
  push.reach[0] = ray_settings_.bounce_range;
  push.reach[1] = static_cast<float>(lights_uploaded_);
  bool debug = debug_view_ == kDebugViewBounce;
  push.reach[2] = static_cast<float>(
      ((ray_features_ & kObjectRayShadows) != 0 ? kBounceShadowAll : 0)
      | (debug ? kBounceDebug : 0));

  // Unnormalized directions through the target's corners, from which those
  // through its pixels go up evenly. (Steps of a whole target, for
  // precision.)
  auto ray_through = [&](float x, float y) {
    float cx = 2.0f * (x - viewport.l) / viewport.width() - 1.0f;
    float cy = 2.0f * (y - viewport.b) / viewport.height() - 1.0f;
    const float* m = inv.m;
    float v[4];
    for (int i = 0; i < 4; i++) {
      v[i] = m[i] * cx + m[4 + i] * cy + m[8 + i] * 0.5f + m[12 + i];
    }
    return Vector3f(v[0] / v[3], v[1] / v[3], v[2] / v[3]) - surface_cam_;
  };
  auto tw = static_cast<float>(color->width);
  auto th = static_cast<float>(color->height);
  Vector3f corner = ray_through(0.5f, 0.5f);
  Vector3f dx = (ray_through(tw + 0.5f, 0.5f) - corner) / tw;
  Vector3f dy = (ray_through(0.5f, th + 0.5f) - corner) / th;
  for (int i = 0; i < 3; i++) {
    push.ray_corner[i] = corner.v[i];
    push.ray_dx[i] = dx.v[i];
    push.ray_dy[i] = dy.v[i];
  }
  // What unprojecting divides by goes up evenly with depth, and is the same
  // all over the target.
  push.ray_dx[3] = inv.m[11] / (0.5f * inv.m[11] + inv.m[15]);
  push.ray_dy[3] = inv.m[15] / (0.5f * inv.m[11] + inv.m[15]);

  // Trace.
  GPUMark_("bounce trace");
  uint32_t w = bounce_blur_[0].width;
  uint32_t h = bounce_blur_[0].height;
  uint32_t groups_x = (w + kBounceTile - 1) / kBounceTile;
  uint32_t groups_y = (h + kBounceTile - 1) / kBounceTile;
  VkDescriptorSet sets[3]{set, ray_frames_[frame_slot_].set, bindless_set_};
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE,
                    bounce_pipelines_[variant].trace);
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, bounce_layout_,
                          0, 3, sets, 0, nullptr);
  vkCmdPushConstants(cmd_, bounce_layout_, kBounceShaders, 0, sizeof(push),
                     &push);
  vkCmdDispatch(cmd_, groups_x, groups_y, 1);
  bounce_wrote_ = true;

  GPUMark_("bounce smooth");
  // Smooth, each step from what the one before wrote.
  auto written = [&](const ImageVK& image) {
    return Barrier(image.image, VK_IMAGE_ASPECT_COLOR_BIT, kGeneral, kGeneral,
                   kBounceStages, kStore, kBounceStages, kLoad | kStore);
  };
  Barriers(cmd_, {written(bounce_history_[now]), written(bounce_geometry_[now]),
                  written(bounce_tiles_[0])});
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE,
                    bounce_pipelines_[variant].smooth);
  for (int step = 0; step < 2; step++) {
    push.reach[3] = static_cast<float>(step);
    vkCmdPushConstants(cmd_, bounce_layout_, kBounceShaders, 0, sizeof(push),
                       &push);
    vkCmdDispatch(cmd_, groups_x, groups_y, 1);
    if (step == 0) {
      // (Both images: the steps are one shader, so as far as Vulkan can tell
      // each writes both.)
      Barriers(cmd_, {written(bounce_blur_[0]), written(bounce_blur_[1]),
                      written(bounce_tiles_[1])});
    } else {
      Barriers(cmd_, {written(bounce_blur_[0])});
    }
  }
  bounce_history_write_ ^= 1;

  GPUMark_("bounce combine");
  // Combine, in a scope of its own without depth, which it reads.
  if (color->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
    AttachmentBarrier_(color);
  } else {
    Transition(cmd_, color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  }
  VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  att.imageView = color->view;
  att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
  info.renderArea = {{0, 0}, {color->width, color->height}};
  info.layerCount = 1;
  info.colorAttachmentCount = 1;
  info.pColorAttachments = &att;
  VkPipeline combine =
      BounceCombinePipeline_(color->format, color->samples, debug);
  vkCmdBeginRendering(cmd_, &info);
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, combine);
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, bounce_layout_,
                          0, 1, sets, 0, nullptr);
  vkCmdPushConstants(cmd_, bounce_layout_, kBounceShaders, 0, sizeof(push),
                     &push);
  VkViewport vp{viewport.l,        viewport.b, viewport.width(),
                viewport.height(), 0.0f,       1.0f};
  VkRect2D scissor{
      {static_cast<int32_t>(viewport.l), static_cast<int32_t>(viewport.b)},
      {static_cast<uint32_t>(viewport.width()),
       static_cast<uint32_t>(viewport.height())}};
  vkCmdSetViewport(cmd_, 0, 1, &vp);
  vkCmdSetScissor(cmd_, 0, 1, &scissor);
  vkCmdDraw(cmd_, 3, 1, 0, 0);
  vkCmdEndRendering(cmd_);
  stats()->draw_calls++;
  // Its layout isn't the draws', so what they had bound is gone.
  bound_pipeline_key_ = kNoPipeline;
  std::fill(std::begin(bound_sets_), std::end(bound_sets_), VK_NULL_HANDLE);
  uniforms_bound_ = false;
  dynamic_state_dirty_ = true;
  // (Draws count on this one from the frame's start.)
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          pipeline_layout_, kRaySet, 1,
                          &ray_frames_[frame_slot_].set, 0, nullptr);

  // Back where drawing and the reflection trace expect them.
  barriers.clear();
  for (ImageVK* image : {&surface_image_, &material_image_}) {
    barriers.push_back(Barrier(image->image, VK_IMAGE_ASPECT_COLOR_BIT, kRead,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               kBounceStages, VK_ACCESS_2_NONE,
                               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                               kColorAccess));
    image->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  }
  barriers.push_back(Barrier(depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead,
                             VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                             kBounceStages, VK_ACCESS_2_NONE, kDepthStages,
                             kDepthAccess));
  depth->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  Barriers(cmd_, barriers);
}

void RendererVK::CreateBounceLayout_() {
  VkDescriptorSetLayoutBinding bindings[kBounceBindings]{};
  VkDescriptorPoolSize psizes[3]{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 0},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}};
  for (uint32_t b = 0; b < kBounceBindings; b++) {
    bindings[b].binding = b;
    bindings[b].descriptorType = BounceBindingType(b);
    bindings[b].descriptorCount = 1;
    bindings[b].stageFlags = kBounceShaders;
    for (auto& size : psizes) {
      if (size.type == bindings[b].descriptorType) {
        size.descriptorCount += kFramesInFlight;
      }
    }
  }
  VkDescriptorSetLayoutCreateInfo linfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  linfo.bindingCount = kBounceBindings;
  linfo.pBindings = bindings;
  BA_VK_CHECK(vkCreateDescriptorSetLayout(device_, &linfo, nullptr,
                                          &bounce_set_layout_));
  VkDescriptorPoolCreateInfo poolinfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolinfo.maxSets = kFramesInFlight;
  poolinfo.poolSizeCount = 3;
  poolinfo.pPoolSizes = psizes;
  BA_VK_CHECK(
      vkCreateDescriptorPool(device_, &poolinfo, nullptr, &bounce_pool_));
  for (auto& set : bounce_sets_) {
    VkDescriptorSetAllocateInfo ainfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ainfo.descriptorPool = bounce_pool_;
    ainfo.descriptorSetCount = 1;
    ainfo.pSetLayouts = &bounce_set_layout_;
    BA_VK_CHECK(vkAllocateDescriptorSets(device_, &ainfo, &set));
  }
  // The other two are the trace's: the scene, and the bindless textures.
  VkDescriptorSetLayout layouts[3]{bounce_set_layout_, ray_set_layout_,
                                   bindless_layout_};
  // What the device was checked for (see PickPhysicalDevice_).
  static_assert(sizeof(BouncePush) <= sizeof(PushConstants));
  VkPushConstantRange range{kBounceShaders, 0, sizeof(BouncePush)};
  VkPipelineLayoutCreateInfo plinfo{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plinfo.setLayoutCount = 3;
  plinfo.pSetLayouts = layouts;
  plinfo.pushConstantRangeCount = 1;
  plinfo.pPushConstantRanges = &range;
  BA_VK_CHECK(
      vkCreatePipelineLayout(device_, &plinfo, nullptr, &bounce_layout_));
}

auto RendererVK::BouncePipelines_(bool multisampled) -> bool {
  auto& pipelines = bounce_pipelines_[multisampled ? 1 : 0];
  if (pipelines.smooth != VK_NULL_HANDLE || pipelines.failed) {
    return !pipelines.failed;
  }
  if (bounce_layout_ == VK_NULL_HANDLE) {
    CreateBounceLayout_();
  }
  if (ForcedFailure() != "pipeline") {
    pipelines.trace =
        multisampled ? CreateBounceCompute_(kVkShaderBounceMsTraceComp,
                                            sizeof(kVkShaderBounceMsTraceComp))
                     : CreateBounceCompute_(kVkShaderBounceTraceComp,
                                            sizeof(kVkShaderBounceTraceComp));
    pipelines.smooth =
        multisampled ? CreateBounceCompute_(kVkShaderBounceMsBlurComp,
                                            sizeof(kVkShaderBounceMsBlurComp))
                     : CreateBounceCompute_(kVkShaderBounceBlurComp,
                                            sizeof(kVkShaderBounceBlurComp));
  }
  if (pipelines.trace == VK_NULL_HANDLE || pipelines.smooth == VK_NULL_HANDLE) {
    pipelines.failed = true;
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kWarning,
                         "Can't create a pipeline for ray traced color"
                         " bleeding; it stays off.");
    return false;
  }
  return true;
}

auto RendererVK::CreateBounceCompute_(const uint32_t* code, size_t size)
    -> VkPipeline {
  VkShaderModuleCreateInfo minfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  minfo.codeSize = size;
  minfo.pCode = code;
  VkShaderModule module{};
  BA_VK_CHECK(vkCreateShaderModule(device_, &minfo, nullptr, &module));
  VkComputePipelineCreateInfo cinfo{
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cinfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
  cinfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cinfo.stage.module = module;
  cinfo.stage.pName = "main";
  cinfo.layout = bounce_layout_;
  VkPipeline pipeline{};
  VkResult result = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &cinfo,
                                             nullptr, &pipeline);
  vkDestroyShaderModule(device_, module, nullptr);
  return result == VK_SUCCESS ? pipeline : VK_NULL_HANDLE;
}

auto RendererVK::BounceCombinePipeline_(VkFormat color_format,
                                        VkSampleCountFlagBits samples,
                                        bool overwrite) -> VkPipeline {
  // Bits 63 and 61 keep these apart from PipelineKey's keys and the
  // reflection combine's.
  uint64_t key = (uint64_t{1} << 63) | (uint64_t{1} << 61)
                 | static_cast<uint64_t>(color_format)
                 | (static_cast<uint64_t>(samples) << 32)
                 | (static_cast<uint64_t>(overwrite) << 41);
  auto i = pipelines_.find(key);
  if (i != pipelines_.end()) {
    return i->second;
  }
  // Drawn as the reflection combine is, but for the layout and depth.
  VkPipeline pipeline = CreateCombinePipeline_(
      color_format, VK_FORMAT_UNDEFINED, samples, false, overwrite,
      bounce_combine_vert_,
      samples != VK_SAMPLE_COUNT_1_BIT ? bounce_combine_ms_frag_
                                       : bounce_combine_frag_,
      bounce_layout_);
  pipelines_[key] = pipeline;
  return pipeline;
}

void RendererVK::DestroyBounceResources_() {
  for (int i = 0; i < 2; i++) {
    DestroyImageNow(&bounce_history_[i]);
    DestroyImageNow(&bounce_geometry_[i]);
    DestroyImageNow(&bounce_age_[i]);
    DestroyImageNow(&bounce_blur_[i]);
    DestroyImageNow(&bounce_tiles_[i]);
    // (Destroying null handles does nothing.)
    vkDestroyPipeline(device_, bounce_pipelines_[i].trace, nullptr);
    vkDestroyPipeline(device_, bounce_pipelines_[i].smooth, nullptr);
    bounce_pipelines_[i] = {};
  }
  vkDestroyPipelineLayout(device_, bounce_layout_, nullptr);
  vkDestroyDescriptorPool(device_, bounce_pool_, nullptr);
  vkDestroyDescriptorSetLayout(device_, bounce_set_layout_, nullptr);
  bounce_layout_ = VK_NULL_HANDLE;
  bounce_pool_ = VK_NULL_HANDLE;
  bounce_set_layout_ = VK_NULL_HANDLE;
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
