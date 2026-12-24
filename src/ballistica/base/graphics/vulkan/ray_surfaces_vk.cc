// Released under the MIT License. See LICENSE for details.
//
// What the main view's opaque object draws record about their surfaces
// for the ray traced passes that follow them: the surface target
// (shaders/reflect_surface.glsl), on the camera target's rendering
// scopes, and the camera it was drawn with. The passes share it, so it
// lives as long as any of them asks for it.

#if BA_ENABLE_VULKAN

#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/vulkan/renderer_vk.h"

namespace ballistica::base {

void RendererVK::BeginSurfaceFrame_() { surface_view_set_ = false; }

auto RendererVK::SurfaceAttachment_(const ImageVK* color,
                                    VkSampleCountFlagBits samples) -> ImageVK* {
  surface_need_w_ = color->width;
  surface_need_h_ = color->height;
  surface_need_samples_ = samples;
  // One for a different size gets replaced at the end of the frame.
  if (surface_image_.image == VK_NULL_HANDLE
      || surface_image_.width != color->width
      || surface_image_.height != color->height
      || surface_image_.samples != samples) {
    return nullptr;
  }
  return &surface_image_;
}

void RendererVK::EndSurfaceFrame_() {
  uint32_t w = surface_need_w_;
  uint32_t h = surface_need_h_;
  VkSampleCountFlagBits samples = surface_need_samples_;
  surface_need_w_ = surface_need_h_ = 0;
  bool have = surface_image_.image != VK_NULL_HANDLE;
  bool match = have && w != 0 && surface_image_.width == w
               && surface_image_.height == h
               && surface_image_.samples == samples;
  if (match || (!have && w == 0)) {
    return;
  }
  // Frames in flight may still use the old one.
  DestroyImageDeferred(&surface_image_);
  if (w == 0) {
    return;
  }
  // It starts out undefined; the first rendering scope sets its layout.
  surface_image_ = CreateImage(
      w, h, 1, kReflectSurfaceFormat,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
      VK_IMAGE_ASPECT_COLOR_BIT, 1, samples);
}

void RendererVK::NoteSurfaceView_() {
  if (surface_view_set_) {
    return;
  }
  surface_view_proj_ = MainViewProjection_();
  surface_cam_ = g_base->graphics_server->cam_pos();
  surface_depth_min_ = depth_range_min_;
  surface_depth_max_ = depth_range_max_;
  surface_view_set_ = true;
}

void RendererVK::DestroySurfaceResources_() {
  DestroyImageNow(&surface_image_);
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
