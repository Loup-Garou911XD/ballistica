// Released under the MIT License. See LICENSE for details.
//
// Ray tracing history for the Vulkan renderer: each pixel's ray-traced
// shadow and occlusion get averaged over frames, so rays can vary from
// frame to frame (soft shadows, clean occlusion) without grain.
//
// The main view's world target gets a second color attachment, this
// frame's history image: (shadow, occlusion, distance to the camera,
// frames averaged), cleared to zeros each frame. Opaque ray-traced
// object draws find their pixel in last frame's image (bound in the
// frame set), using their motion (a matrix taking world space to last
// frame's world space, matched across frames by the engine's motion
// keys; see RenderComponent::SetMotionKey) and last frame's camera,
// check that it saw the same surface, blend and write. Nothing here
// exists while smoothing or both effects are off, and there's no
// history below High quality (no camera target). See
// docs/superpowers/specs/2026-12-22-rt-temporal-history-design.md.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"
#include "external/vulkan_memory_allocator/vk_mem_alloc.h"

namespace ballistica::base {

namespace {

auto NowSeconds() -> double {
  return std::chrono::duration<double>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

/// Whether a matrix differs from identity by more than `turn` in its first
/// three rows (rotation and scale) or `shift` in its last (translation).
auto IsMotion(const Matrix44f& m, float turn, float shift) -> bool {
  for (int e = 0; e < 16; e++) {
    if (std::abs(m.m[e] - kMatrix44fIdentity.m[e]) > (e >= 12 ? shift : turn)) {
      return true;
    }
  }
  return false;
}

/// Rounding: model to world matrices go through the camera's, so they
/// differ a little from frame to frame while the camera moves.
constexpr float kRoundingTurn = 0.0001f;
constexpr float kRoundingShift = 0.0005f;

}  // namespace

void RendererVK::CreateHistoryResources_() {
  const uint8_t zero[4]{};
  history_empty_ = CreateRGBA8Image(1, 1, zero);
  VkSampler sampler = GetSampler(TextureWrapping::kClamp,
                                 TextureWrapping::kClamp, false, false);
  for (auto& f : frames_) {
    f.motion = CreateBuffer(kMaxMotionSlots * sizeof(Matrix44f),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, nullptr);
    // Slot 0: things that don't move.
    memcpy(f.motion.mapped, kMatrix44fIdentity.m, sizeof(Matrix44f));
    vmaFlushAllocation(allocator_, f.motion.allocation, 0, sizeof(Matrix44f));
    VkDescriptorImageInfo iinfo{sampler, history_empty_.view,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo binfo{f.motion.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                   {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    writes[0].dstSet = writes[1].dstSet = f.uniform_set;
    writes[0].dstBinding = 1;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &iinfo;
    writes[1].dstBinding = 2;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &binfo;
    vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
    f.history_bound = history_empty_.view;
  }
}

void RendererVK::DestroyHistoryResources_() {
  DestroyImageNow(&history_[0]);
  DestroyImageNow(&history_[1]);
  DestroyImageNow(&history_ms_);
  DestroyImageNow(&history_empty_);
  for (auto& f : frames_) {
    DestroyBufferNow(&f.motion);
  }
}

auto RendererVK::HistoryWanted_() const -> bool {
  // Only shadows and occlusion keep history.
  return (ray_features_ & (kObjectRayShadows | kObjectRayAO)) != 0
         && ray_settings_.smoothing && supports_independent_blend_;
}

auto RendererVK::HistoryTarget_() -> RenderTarget* {
  RenderViewRendererData* view = main_view_data();
  if (view == nullptr) {
    return nullptr;
  }
  if (view->camera_msaa_render_target.exists()) {
    return view->camera_msaa_render_target.get();
  }
  if (view->camera_render_target.exists()) {
    return view->camera_render_target.get();
  }
  return nullptr;
}

auto RendererVK::HistoryAttachment_(RenderTarget* target, const ImageVK* color,
                                    VkSampleCountFlagBits samples) -> ImageVK* {
  if (!HistoryWanted_() || target != HistoryTarget_()) {
    return nullptr;
  }
  // Where history can't match the target's MSAA, there's none.
  if (samples != VK_SAMPLE_COUNT_1_BIT
      && (history_sample_counts_ & samples) == 0) {
    return nullptr;
  }
  history_need_w_ = color->width;
  history_need_h_ = color->height;
  history_need_samples_ = samples;
  // Images for a different size get replaced at the end of the frame.
  bool multisampled = samples != VK_SAMPLE_COUNT_1_BIT;
  if (history_[0].image == VK_NULL_HANDLE || history_[0].width != color->width
      || history_[0].height != color->height
      || (history_ms_.image != VK_NULL_HANDLE) != multisampled
      || (multisampled && history_ms_.samples != samples)) {
    return nullptr;
  }
  return multisampled ? &history_ms_ : &history_[history_write_];
}

void RendererVK::BeginHistoryFrame_() {
  FrameResources& frame = frames_[frame_slot_];
  frame.motion_used = kFirstMotionSlot;
  std::fill(std::begin(moved_boxes_), std::end(moved_boxes_), MovedBoxVK{});
  std::swap(motion_prev_, motion_now_);
  motion_now_.ids.clear();
  motion_now_.model_worlds.clear();
  motion_prev_next_ = 0;
  view_proj_prev_ = view_proj_now_;
  cam_prev_ = cam_now_;
  view_prev_set_ = view_now_set_;
  view_now_set_ = false;

  double now = NowSeconds();
  if (history_last_frame_time_ > 0.0) {
    double dt = std::clamp(now - history_last_frame_time_, 0.0001, 0.25);
    history_frame_seconds_ += 0.1 * (dt - history_frame_seconds_);
  }
  history_last_frame_time_ = now;

  bool have = history_[0].image != VK_NULL_HANDLE;
  history_valid_ = have && history_wrote_ && view_prev_set_;
  history_wrote_ = history_cleared_ = history_scope_ = false;
  VkImageView view = history_empty_.view;
  if (have) {
    history_write_ ^= 1;
    ImageVK* read = &history_[history_write_ ^ 1];
    Transition(cmd_, read, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    view = read->view;
  }
  // Nothing has bound this slot's set yet this frame, so it can change.
  if (frame.history_bound != view) {
    VkDescriptorImageInfo iinfo{
        GetSampler(TextureWrapping::kClamp, TextureWrapping::kClamp, false,
                   false),
        view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = frame.uniform_set;
    write.dstBinding = 1;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &iinfo;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
    frame.history_bound = view;
  }
  LogMotionStats_();
}

void RendererVK::EndHistoryFrame_() {
  FrameResources& frame = frames_[frame_slot_];
  memcpy(static_cast<uint8_t*>(frame.motion.mapped) + sizeof(Matrix44f),
         moved_boxes_, sizeof(moved_boxes_));
  vmaFlushAllocation(allocator_, frame.motion.allocation, 0,
                     frame.motion_used * sizeof(Matrix44f));

  uint32_t w = history_need_w_;
  uint32_t h = history_need_h_;
  VkSampleCountFlagBits samples = history_need_samples_;
  history_need_w_ = history_need_h_ = 0;
  bool multisampled = samples != VK_SAMPLE_COUNT_1_BIT;
  bool have = history_[0].image != VK_NULL_HANDLE;
  bool match = have && w != 0 && history_[0].width == w
               && history_[0].height == h
               && (history_ms_.image != VK_NULL_HANDLE) == multisampled
               && (!multisampled || history_ms_.samples == samples);
  if (match || (!have && w == 0)) {
    return;
  }
  // Frames in flight may still use the old ones.
  DestroyImageDeferred(&history_[0]);
  DestroyImageDeferred(&history_[1]);
  DestroyImageDeferred(&history_ms_);
  history_wrote_ = false;
  for (auto& f : frames_) {
    // A new image could reuse an old view's handle.
    f.history_bound = VK_NULL_HANDLE;
  }
  if (w == 0) {
    return;
  }
  // They start out undefined; frame begins and the first rendering
  // scope set their layouts, and nothing reads them before they're
  // written (history_valid_).
  for (auto& image : history_) {
    image = CreateImage(
        w, h, 1, kHistoryFormat,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT);
  }
  if (multisampled) {
    history_ms_ = CreateImage(w, h, 1, kHistoryFormat,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT, 1, samples);
  }
  g_core->logging->Log(
      LogName::kBaGraphics, LogLevel::kDebug,
      "Ray tracing history: " + std::to_string(w) + "x" + std::to_string(h)
          + (multisampled ? ", " + std::to_string(samples) + " samples" : "")
          + ".");
}

auto RendererVK::MainViewProjection_() const -> const Matrix44f& {
  assert(pass_ != nullptr && view_data() == main_view_data());
  // From the pass, which works it out before its first draw (and before
  // the background's pass, which has the same camera). Taking it from a
  // draw would mean undoing the draw's placement, which not every one
  // allows (see IsDegenerate_).
  return pass_->frame_def()->beauty_pass()->model_view_projection_matrix();
}

auto RendererVK::MotionSlot_(uint64_t id, const Matrix44f& model_world)
    -> float {
  // The camera this frame, for next frame to reproject with.
  if (!view_now_set_) {
    view_proj_now_ = MainViewProjection_();
    cam_now_ = g_base->graphics_server->cam_pos();
    view_now_set_ = true;
  }
  if (id == 0) {
    // Nothing says whether it moved. What's placed by its vertices alone
    // didn't.
    ray_draw_moved_ = IsMotion(model_world, kRoundingTurn, kRoundingShift);
    return 0.0f;
  }
  // Shows nothing now, and counts as new once it does.
  if (IsDegenerate_(model_world.m)) {
    return -1.0f;
  }
  motion_keyed_++;
  motion_now_.ids.push_back(id);
  motion_now_.model_worlds.push_back(model_world);
  const auto& prev_ids = motion_prev_.ids;
  size_t prev = motion_prev_next_;
  if (prev >= prev_ids.size() || prev_ids[prev] != id) {
    prev = static_cast<size_t>(std::find(prev_ids.begin(), prev_ids.end(), id)
                               - prev_ids.begin());
    if (prev == prev_ids.size()) {
      motion_new_++;
      ray_draw_moving_ = true;
      return -1.0f;
    }
  }
  motion_prev_next_ = prev + 1;
  motion_matched_++;
  const Matrix44f& prev_model_world = motion_prev_.model_worlds[prev];
  if (prev_model_world == model_world) {
    return 0.0f;
  }
  FrameResources& frame = frames_[frame_slot_];
  if (frame.motion_used >= kMaxMotionSlots) {
    ray_draw_moved_ = true;
    return -1.0f;
  }
  // Undo this frame's placement, then redo last frame's (row-vector
  // order, as the engine composes).
  Matrix44f motion = model_world.Inverse() * prev_model_world;
  // Moved enough to matter for what it shadows and occludes: more than
  // a few thousandths of a unit, or of a radian or so (idle sway
  // doesn't count).
  if (IsMotion(motion, 0.002f, 0.005f)) {
    ray_draw_moving_ = true;
  }
  ray_draw_moved_ = IsMotion(motion, kRoundingTurn, kRoundingShift);
  memcpy(static_cast<uint8_t*>(frame.motion.mapped)
             + frame.motion_used * sizeof(Matrix44f),
         motion.m, sizeof(Matrix44f));
  return static_cast<float>(frame.motion_used++);
}

void RendererVK::LogMotionStats_() {
  double now = NowSeconds();
  if (now - motion_log_time_ < 1.0) {
    return;
  }
  motion_log_time_ = now;
  if (motion_keyed_ > 0
      && g_core->logging->LogLevelEnabled(LogName::kBaGraphics,
                                          LogLevel::kDebug)) {
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                         "Ray tracing motion: " + std::to_string(motion_keyed_)
                             + " keyed draws, "
                             + std::to_string(motion_matched_) + " matched, "
                             + std::to_string(motion_new_) + " new.");
  }
  motion_keyed_ = motion_matched_ = motion_new_ = 0;
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
