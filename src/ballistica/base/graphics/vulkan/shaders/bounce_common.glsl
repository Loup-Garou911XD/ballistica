// Released under the MIT License. See LICENSE for details.
//
// What color bleeding's passes share (see ray_bounce_vk.cc): their
// constants, images, and how half-size pixels relate to the camera
// target's. Included after reflect_surface.glsl; not compiled by itself.
// Under MSAA, built with MULTISAMPLE.

// Keep in step with BouncePush in ray_bounce_vk.cc.
layout(push_constant) uniform Push {
  // World to GL-style clip space last frame.
  mat4 prev_view_proj;
  // w: frame index, wrapping at 1024.
  vec4 cam_pos;
  // w: 1 if there's history.
  vec4 prev_cam_pos;
  // The camera target's viewport in pixels: x, y, width, height.
  vec4 viewport;
  // x, y: the depth range (min, max - min) the world was drawn with.
  // z: how much a pixel widens per unit of distance. w: strength.
  vec4 params;
  // Toward the sun; w: what its shadow multiplies colors by.
  vec4 sun;
  // x: range. y: how many lights. z: flags (kBounce* below). w: which
  // smoothing step this is.
  vec4 reach;
  // Toward the target's first pixel, and what one pixel right and one down
  // add to that (see PixelDirection). The last two's w: a GL-style depth
  // in ndc times the one plus the other is how many times farther than
  // that something is, inverted.
  vec4 ray_corner;
  vec4 ray_dx;
  vec4 ray_dy;
} pc;

// The sun's shadow falls on every hit, not just those that take the light
// textures.
const int kBounceShadowAll = 1;
const int kBounceDebug = 2;

#ifdef MULTISAMPLE
layout(set = 0, binding = 0) uniform sampler2DMS surface_tex;
layout(set = 0, binding = 1) uniform sampler2DMS depth_tex;
layout(set = 0, binding = 2) uniform sampler2DMS material_tex;
#define FETCH(tex, p, s) texelFetch(tex, p, s)
#define SAMPLES textureSamples(surface_tex)
#define TARGET_SIZE textureSize(surface_tex)
#else
layout(set = 0, binding = 0) uniform sampler2D surface_tex;
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D material_tex;
#define FETCH(tex, p, s) texelFetch(tex, p, 0)
#define SAMPLES 1
#define TARGET_SIZE textureSize(surface_tex, 0)
#endif
// (Fragment shaders may only read storage images, and say so.)
#ifndef BOUNCE_ACCESS
#define BOUNCE_ACCESS
#endif
// 3 and 4 are the trace's lights and motion matrices.
// Last frame's average and this frame's: bounced light (rgb) and the
// share of rays that hit anything (a), and what that was seen from (see
// PackBounceInfo).
layout(set = 0, binding = 5, rgba16f) uniform readonly image2D history_in;
layout(set = 0, binding = 6, rgba16ui) uniform readonly uimage2D info_in;
layout(set = 0, binding = 7, rgba16f) uniform BOUNCE_ACCESS image2D history_out;
layout(set = 0, binding = 8, rgba16ui) uniform BOUNCE_ACCESS uimage2D info_out;
// What smoothing between neighbors makes of it, going back and forth.
layout(set = 0, binding = 9, rgba16f) uniform BOUNCE_ACCESS image2D blur_a;
layout(set = 0, binding = 10, rgba16f) uniform BOUNCE_ACCESS image2D blur_b;

// Which of its four pixels of the target a half-size one stands for this
// frame, each in turn.
ivec2 BounceOffset() {
  int turn = int(pc.cam_pos.w) & 3;
  return ivec2(turn & 1, (turn & 1) ^ (turn >> 1));
}

ivec2 BouncePixel(ivec2 p, ivec2 size) {
  return min(2 * p + BounceOffset(), size - 1);
}

// The direction from the camera through the middle of a target pixel.
// (Unnormalized, they go up evenly across the target.)
vec3 PixelRay(ivec2 p) {
  return pc.ray_corner.xyz + float(p.x) * pc.ray_dx.xyz
         + float(p.y) * pc.ray_dy.xyz;
}

vec3 PixelDirection(ivec2 p) { return normalize(PixelRay(p)); }

// What a half-size pixel's average was seen from.
struct BounceInfo {
  // Distance from the camera (0 for nothing here).
  float dist;
  // How many frames it averages.
  float frames;
  // Counts down the frames since a ray hit something moving.
  uint moving;
  vec3 normal;
};

uvec4 PackBounceInfo(BounceInfo info) {
  uint n = packUnorm4x8(vec4(0.5 * OctEncode(info.normal) + 0.5, 0.0, 0.0));
  // Up to 16 frames in 64ths.
  uint frames = uint(64.0 * info.frames + 0.5);
  return uvec4(packHalf2x16(vec2(info.dist, 0.0)) & 0xFFFFu,
               (frames << 5) | info.moving, 0u, n & 0xFFFFu);
}

BounceInfo UnpackBounceInfo(uvec4 v) {
  return BounceInfo(unpackHalf2x16(v.x).x, float(v.y >> 5) / 64.0, v.y & 31u,
                    OctDecode(2.0 * unpackUnorm4x8(v.w).xy - 1.0));
}

// How much a point `to` from the camera facing `to_n` has to do with one
// at `at` facing `n`: 1 on the same flat surface, less the farther off
// its plane or the more it's turned.
float SameSurface(vec3 at, vec3 n, vec3 to, vec3 to_n) {
  float off = abs(dot(to - at, n)) / (0.02 * length(at));
  float turn = max(dot(n, to_n), 0.0);
  turn *= turn;
  turn *= turn;
  turn *= turn;
  turn *= turn;
  return exp(-off) * turn * turn;
}

// The first of a target pixel's samples that recorded a surface, and is
// still what's there (nothing that doesn't record was drawn over it);
// false for none. As in reflect.rgen, the
// surface holds the fragment's center and the depth sample may sit half a
// pixel off it.
bool FindSurface(ivec2 p, out int s, out vec4 surface) {
  float reach = length(PixelRay(p));
  for (s = 0; s < SAMPLES; s++) {
    surface = FETCH(surface_tex, p, s);
    if (!(surface.w > 0.0)) {
      continue;
    }
    float z = 2.0 * (FETCH(depth_tex, p, s).r - pc.params.x) / pc.params.y - 1.0;
    float dist = reach / (z * pc.ray_dx.w + pc.ray_dy.w);
#ifdef MULTISAMPLE
    float tolerance = 0.04 * surface.w + 0.02;
#else
    float tolerance = 0.01 * surface.w + 0.02;
#endif
    // (Written so NaNs fail.)
    if (abs(dist - surface.w) <= tolerance) {
      return true;
    }
  }
  return false;
}
