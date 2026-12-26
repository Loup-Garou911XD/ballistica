// Released under the MIT License. See LICENSE for details.
//
// How object draws describe a reflecting pixel to the reflection trace
// (see ray_reflections_vk.cc). Included by object.frag (RAY_REFLECT)
// and reflect.comp; not compiled by itself.
//
// Weight target (RGBA16F): rgb is what the cube map sample would have
// been multiplied by (reflection color times the shader's add factor);
// a is the reflection type plus 8 times the pixel's cube map slot in
// the bindless cube array (exact in half floats: slots stay below 64).
// Types: 1 char, 2 powerup, 3 soft, 4 sharp, 5 sharper, 6 sharpest.
//
// Surface target (RGBA32F): x the normal (octahedral, two 12-bit
// values), y the deficit (three 8-bit values), z the draw's motion slot
// (see RendererVK::MotionSlot_) plus the cube map's mip level over 16,
// w the distance from the camera. x and y are whole numbers below 2^24,
// which floats hold exactly.
//
// The deficit is how far below black the draw's color came out without
// its reflection (the vignette subtracts). The color target clamps that
// away, so the trace takes it off the reflection instead.

vec2 OctWrap(vec2 v) {
  return (1.0 - abs(v.yx)) * vec2(v.x >= 0.0 ? 1.0 : -1.0,
                                  v.y >= 0.0 ? 1.0 : -1.0);
}

// A unit vector as two values in [-1, 1].
vec2 OctEncode(vec3 n) {
  n /= abs(n.x) + abs(n.y) + abs(n.z);
  return n.z >= 0.0 ? n.xy : OctWrap(n.xy);
}

vec3 OctDecode(vec2 e) {
  vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
  if (n.z < 0.0) {
    n.xy = OctWrap(n.xy);
  }
  return normalize(n);
}

// 2047 steps each way, so axis-aligned normals stay exact.
float PackSurfaceNormal(vec3 n) {
  vec2 q = floor(clamp(OctEncode(n), -1.0, 1.0) * 2047.0 + 0.5) + 2047.0;
  return q.x * 4096.0 + q.y;
}

vec3 SurfaceNormal(vec4 surface) {
  float x = floor(surface.x / 4096.0);
  return OctDecode(vec2(x, surface.x - x * 4096.0) / 2047.0 - 1.0);
}

// Clamped to [0, 1], in the color target's own steps.
float PackSurfaceDeficit(vec3 deficit) {
  vec3 q = floor(clamp(deficit, 0.0, 1.0) * 255.0 + 0.5);
  return dot(q, vec3(65536.0, 256.0, 1.0));
}

vec3 SurfaceDeficit(vec4 surface) {
  float r = floor(surface.y / 65536.0);
  float gb = surface.y - r * 65536.0;
  float g = floor(gb / 256.0);
  return vec3(r, g, gb - g * 256.0) / 255.0;
}

float PackReflectKind(float type, float cube_slot) {
  return type + 8.0 * cube_slot;
}

// Reflection type (1-6; 0 for none).
uint ReflectType(vec4 weight) { return uint(weight.a + 0.5) & 7u; }

uint ReflectCubeSlot(vec4 weight) { return uint(weight.a + 0.5) >> 3; }

// Mip level clamped to [0, 15.9]. One that's not a number counts as 0, or
// it would take the slot, which picks a matrix, with it.
float PackSurfaceSlot(float motion_slot, float lod) {
  return floor(motion_slot + 0.5) + (lod > 0.0 ? min(lod, 15.9) : 0.0) / 16.0;
}

// The draw's motion slot (-1 new, 0 static, else a slot).
float SurfaceMotionSlot(vec4 surface) { return floor(surface.z); }

float SurfaceCubeLod(vec4 surface) {
  return 16.0 * (surface.z - floor(surface.z));
}
