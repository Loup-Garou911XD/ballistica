// Released under the MIT License. See LICENSE for details.
//
// What a reflection ray brings back (see ray_reflections_vk.cc).
// Included by reflect.rgen, reflect.rmiss and reflect.rchit; not
// compiled by itself. Needs GL_EXT_ray_tracing.

// On the way in, it carries the pixel's cone instead, for picking mip
// levels: color.x is its width where the ray starts (world units), dist
// how much it widens per unit along the ray.

struct ReflectPayload {
  // The hit's shaded color (closest hit); unused on a miss.
  vec3 color;
  // Distance along the ray to the hit, or below 0 for a miss (ray
  // generation then shades the pixel's own cube map).
  float dist;
  // The hit's instance custom index (its instance table row).
  uint instance;
  // kReflectHit* bits below.
  uint flags;
};

// The hit instance moved since last frame (its row's moving flag).
const uint kReflectHitMoving = 1u;
