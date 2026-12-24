// Released under the MIT License. See LICENSE for details.
//
// What the main view's opaque object draws record about their surfaces
// for the ray traced passes that follow them: the surface target
// (shaders/reflect_surface.glsl), the material target, on the camera
// target's rendering scopes, and the camera they were drawn with. The
// passes share the surface, so it lives as long as any of them asks for
// it; only color bleeding (ray_bounce_vk.cc) uses the material.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <cmath>
#include <string>

#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"

namespace ballistica::base {

void RendererVK::BeginSurfaceFrame_() {
  surface_view_set_ = surfaces_used_ = false;
  surfaces_cleared_ = materials_cleared_ = false;
}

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

auto RendererVK::BounceAttachments_(RenderTarget* target, const ImageVK* color,
                                    VkSampleCountFlagBits samples,
                                    ImageVK** surface, ImageVK** material)
    -> bool {
  if (target != HistoryTarget_() || !ReflectionSamplesSupported_(samples)) {
    return false;
  }
  *surface = SurfaceAttachment_(color, samples);
  *material = &material_image_;
  material_needed_ = true;
  // (With the right images there's a pipeline too, unless the target
  // changed since the frame began.)
  return *surface != nullptr
         && bounce_pipelines_[samples != VK_SAMPLE_COUNT_1_BIT].pipeline
                != VK_NULL_HANDLE
         && material_image_.image != VK_NULL_HANDLE
         && material_image_.width == color->width
         && material_image_.height == color->height
         && material_image_.samples == samples;
}

void RendererVK::EndSurfaceFrame_() {
  uint32_t w = surface_need_w_;
  uint32_t h = surface_need_h_;
  VkSampleCountFlagBits samples = surface_need_samples_;
  auto fit = [&](ImageVK* image, bool want, VkFormat format) {
    bool have = image->image != VK_NULL_HANDLE;
    if (have == want
        && (!want
            || (image->width == w && image->height == h
                && image->samples == samples))) {
      return;
    }
    // Frames in flight may still use the old one.
    DestroyImageDeferred(image);
    if (want) {
      // It starts out undefined; the first rendering scope sets its layout.
      constexpr VkImageUsageFlags kUsage =
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      if (!material_needed_) {
        *image = CreateImage(w, h, 1, format, kUsage, VK_IMAGE_ASPECT_COLOR_BIT,
                             1, samples);
      } else if (!CreateBounceImage_(image, w, h, format, kUsage, samples)) {
        // (If reflections need this too, they ask again next frame.)
        return;
      }
    }
    g_core->logging->Log(
        LogName::kBaGraphics, LogLevel::kDebug,
        std::string("Recorded ")
            + (image == &surface_image_ ? "surfaces" : "materials")
            + (want ? ": " + std::to_string(w) + "x" + std::to_string(h) + ", "
                          + std::to_string(samples) + " sample(s)."
                    : " freed."));
  };
  fit(&surface_image_, w != 0, kReflectSurfaceFormat);
  fit(&material_image_, w != 0 && material_needed_ && !bounce_no_memory_,
      kMaterialFormat);
  surface_need_w_ = surface_need_h_ = 0;
  material_needed_ = false;
}

auto RendererVK::PixelWidening_(const Rect& viewport) const -> float {
  // One pixel's height at distance 1: the projection's y scale is the
  // length of clip y's row.
  const float* vp = surface_view_proj_.m;
  float y_scale = std::sqrt(vp[1] * vp[1] + vp[5] * vp[5] + vp[9] * vp[9]);
  return 2.0f / std::max(1.0f, y_scale * viewport.height());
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
  DestroyImageNow(&material_image_);
  DestroyImageNow(&surface_image_);
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
