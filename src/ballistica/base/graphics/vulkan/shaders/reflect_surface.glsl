// Released under the MIT License. See LICENSE for details.
//
// How object draws describe a reflecting pixel to the reflection trace
// (see ray_reflections_vk.cc). Included by object.frag (RAY_REFLECT)
// and reflect.rgen; not compiled by itself.
//
// Weight target (RGBA16F): rgb is what the cube map sample would have
// been multiplied by (reflection color times the shader's add factor);
// a is the reflection type plus 8 times the pixel's cube map slot in
// the bindless cube array (exact in half floats: slots stay below 64).
// Types: 1 char, 2 powerup, 3 soft, 4 sharp, 5 sharper, 6 sharpest.
//
// Surface target (RGBA32F): xy the normal (octahedral), z the draw's
// motion slot (see RendererVK::MotionSlot_) plus the cube map's mip
// level over 16, w the distance from the camera.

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

float PackReflectKind(float type, float cube_slot) {
  return type + 8.0 * cube_slot;
}

// Reflection type (1-6; 0 for none).
uint ReflectType(vec4 weight) { return uint(weight.a + 0.5) & 7u; }

uint ReflectCubeSlot(vec4 weight) { return uint(weight.a + 0.5) >> 3; }

// Mip level clamped to [0, 15.9].
float PackSurfaceSlot(float motion_slot, float lod) {
  return floor(motion_slot + 0.5) + clamp(lod, 0.0, 15.9) / 16.0;
}

// The draw's motion slot (-1 new, 0 static, else a slot).
float SurfaceMotionSlot(vec4 surface) { return floor(surface.z); }

float SurfaceCubeLod(vec4 surface) {
  return 16.0 * (surface.z - floor(surface.z));
}
