// Released under the MIT License. See LICENSE for details.

#ifndef BALLISTICA_BASE_GRAPHICS_SUPPORT_GRAPHICS_SETTINGS_H_
#define BALLISTICA_BASE_GRAPHICS_SUPPORT_GRAPHICS_SETTINGS_H_

#include <optional>

#include "ballistica/base/base.h"
#include "ballistica/shared/math/rect.h"
#include "ballistica/shared/math/vector2f.h"

namespace ballistica::base {

/// A set of settings for graphics, covering things like screen
/// resolution, texture quality, etc. These are filled out by the
/// AppAdapter in the logic thread and passed up to the GraphicsServer
/// either through standalone calls or attached to a FrameDef. Generally
/// AppAdapters define their own subclass of this containing additional
/// settings specific to themselves or the renderer(s) they use.
struct GraphicsSettings {
  GraphicsSettings();
  // Each new settings instance will be assigned a unique incrementing index.
  int index{-1};

  // Some standard settings used by most renderers.
  Vector2f resolution;
  Vector2f resolution_virtual;
  // Sub-rect of the window that game content occupies (pixels,
  // bottom-left origin); anything outside it is kept cleared to black.
  // See Graphics::CalcActiveRenderRect.
  Rect active_render_rect;
  // Sub-rect of the active render rect that the virtual coordinate
  // system maps onto (pixels, bottom-left origin). Does NOT clip;
  // drawing continues out to the render rect edge. See
  // Graphics::virtual_bounds_rect.
  Rect virtual_bounds_rect;
  float pixel_scale;
  GraphicsQualityRequest graphics_quality;
  TextureQualityRequest texture_quality;
  // See Graphics::MSAAFromAppConfig().
  int msaa_samples_requested;
};

/// Overrides for how ray tracing looks, for comparing looks while the
/// game runs (the dev console's Vulkan tab). Not saved. The defaults
/// change nothing.
struct RenderLook {
  /// The sun's height in degrees above the horizon; without one, the map
  /// says where the sun is and sun_direction does nothing.
  std::optional<float> sun_height;
  /// Which way the sun is, in degrees clockwise from above: 0 is away
  /// from the usual camera (-z), 90 to its right (+x).
  float sun_direction{180.0f};
  /// Multiplies the strength of reflections.
  float shininess{1.0f};
  /// How much of its color a powerup box facing the viewer reflects (0-1).
  float powerup_shine{0.2f};
  /// Multiplies how far reflection rays stray from the mirror direction.
  float blur{1.0f};
};

}  // namespace ballistica::base

#endif  // BALLISTICA_BASE_GRAPHICS_SUPPORT_GRAPHICS_SETTINGS_H_
