// Released under the MIT License. See LICENSE for details.
//
// Ray traced color bleeding for the Vulkan renderer: light that bounces
// once off nearby surfaces and carries their color. See
// docs/superpowers/specs/2026-12-24-rt-color-bleeding-design.md.

#if BA_ENABLE_VULKAN

#include "ballistica/base/graphics/vulkan/renderer_vk.h"

namespace ballistica::base {

void RendererVK::BeginBounceFrame_() {
  bounce_scope_ = false;
  // As for reflections (see BeginReflectionFrame_).
  bool want = BounceWanted_() && HistoryTarget_() != nullptr;
  bool msaa = want && main_view_data()->camera_msaa_render_target.exists();
  bounce_active_ = want
                   && ReflectionSamplesSupported_(msaa ? msaa_samples_
                                                       : VK_SAMPLE_COUNT_1_BIT);
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
