// Released under the MIT License. See LICENSE for details.
//
// What a reflection ray brings back (see ray_reflections_vk.cc).
// Included by reflect.rgen, reflect.rmiss and reflect.rchit; not
// compiled by itself. Needs GL_EXT_ray_tracing.

// On the way in, it carries the pixel's cone instead, for picking mip
// levels: color.x is its width where the ray starts (world units), dist
// how much it widens per unit along the ray.

struct ReflectPayload {
  // The hit's material color before light and shadow (closest hit);
  // unused on a miss.
  vec3 color;
  // Distance along the ray to the hit, or below 0 for a miss (ray
  // generation then shades the pixel's own cube map).
  float dist;
  // What the material adds on top, whatever the light: its add color and
  // its own cube map reflection.
  vec3 add;
  // The hit's instance custom index (its instance table row).
  uint instance;
  // The hit triangle's normal in world space, on the side the ray came
  // from.
  vec3 normal;
  // kReflectHit* bits below.
  uint flags;
};

// The hit instance, or what shadows the hit, moved since last frame (its
// row's moving flag).
const uint kReflectHitMoving = 1u;
// The hit takes the frame's lights, dimmer as objects do with the
// second (its row's flags).
const uint kReflectHitLightShadow = 2u;
const uint kReflectHitObjectLight = 4u;
