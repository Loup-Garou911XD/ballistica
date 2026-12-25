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

// Points that weigh more than this next to each other (see SameSurface)
// are as good as on one flat surface, where they all weigh the same.
const float kFlat = 0.97;

// The size of the compute passes' groups.
const int kTile = 8;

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
#ifdef BOUNCE_TRACE
// 3 and 4 are the trace's lights and motion matrices.
// Last frame's average and this frame's: bounced light (rgb) and the
// share of rays that hit anything (a), what that was seen from (see
// PackBounceGeometry), and how old it is (see PackBounceAge).
layout(set = 0, binding = 5, rgba16f) uniform readonly image2D history_in;
layout(set = 0, binding = 6, r32ui) uniform readonly uimage2D geometry_in;
layout(set = 0, binding = 7, r16ui) uniform readonly uimage2D age_in;
layout(set = 0, binding = 8, rgba16f) uniform writeonly image2D history_out;
layout(set = 0, binding = 9, r32ui) uniform writeonly uimage2D geometry_out;
layout(set = 0, binding = 10, r16ui) uniform writeonly uimage2D age_out;
// Which tiles (kTile half-size pixels wide) got any bounced light.
layout(set = 0, binding = 17, r16ui) uniform writeonly uimage2D lit_out;
#else
// This frame's average, its geometry, and what smoothing between
// neighbors makes of it: the first step reads the average and writes b, the
// second reads that and writes a. (Sampled, as gathers and filtering read
// four at once.)
layout(set = 0, binding = 11) uniform sampler2D history_tex;
layout(set = 0, binding = 12) uniform usampler2D geometry_tex;
layout(set = 0, binding = 13) uniform sampler2D blur_a_tex;
layout(set = 0, binding = 14) uniform sampler2D blur_b_tex;
layout(set = 0, binding = 15, rgba16f) uniform writeonly image2D blur_a;
layout(set = 0, binding = 16, rgba16f) uniform writeonly image2D blur_b;
// Which tiles have a lit one next to them, or are lit. Only those get
// smoothed; the others' pixels in blur_a and blur_b are left over from
// earlier frames.
layout(set = 0, binding = 18, r16ui) uniform writeonly uimage2D active_out;
layout(set = 0, binding = 19) uniform usampler2D lit_tex;
layout(set = 0, binding = 20) uniform usampler2D active_tex;
#endif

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

// What a half-size pixel's average was seen from: the distance from the
// camera (0 for nothing here) and the surface's normal.
uint PackBounceGeometry(float dist, vec3 normal) {
  uint n = packUnorm4x8(vec4(0.5 * OctEncode(normal) + 0.5, 0.0, 0.0));
  return (packHalf2x16(vec2(dist, 0.0)) & 0xFFFFu) | (n << 16);
}

float BounceDistance(uint v) { return unpackHalf2x16(v).x; }

vec3 BounceNormal(uint v) {
  return OctDecode(2.0 * unpackUnorm4x8(v >> 16).xy - 1.0);
}

// How many frames it averages (up to 16, in 64ths), and what counts down
// the frames since a ray hit something moving.
uint PackBounceAge(float frames, uint moving) {
  return (uint(64.0 * frames + 0.5) << 5) | moving;
}

float BounceFrames(uint v) { return float(v >> 5) / 64.0; }

uint BounceMoving(uint v) { return v & 31u; }

// A flat surface through a point the camera sees, for telling how much
// other points have to do with it. (Directions go up evenly across the
// target, and so does how far along the normal they get.)
struct BouncePlane {
  vec3 normal;
  // How far along the normal the point is, and what differences in that
  // count as one off.
  float at;
  float scale;
  // How far along the normal PixelRay gets: in the target's first pixel,
  // and what one pixel right and one down add.
  vec3 ray;
};

BouncePlane PlaneThrough(ivec2 p, float dist, vec3 normal) {
  vec3 ray = vec3(dot(pc.ray_corner.xyz, normal), dot(pc.ray_dx.xyz, normal),
                  dot(pc.ray_dy.xyz, normal));
  return BouncePlane(normal,
                     dist * dot(ray, vec3(1.0, p)) / length(PixelRay(p)),
                     1.0 / (0.02 * dist), ray);
}

// How much half-size pixel `q` with geometry `v` has to do with the
// plane's point: 1 on the same flat surface, less the farther off its
// plane or the more it's turned; 0 for nothing there.
float SameSurface(BouncePlane plane, ivec2 q, uint v, ivec2 size) {
  float dist = BounceDistance(v);
  if (dist == 0.0) {
    return 0.0;
  }
  ivec2 p = BouncePixel(q, size);
  float at = dist * dot(plane.ray, vec3(1.0, p)) * inversesqrt(dot(PixelRay(p), PixelRay(p)));
  float turn = max(dot(plane.normal, BounceNormal(v)), 0.0);
  turn *= turn;
  turn *= turn;
  turn *= turn;
  turn *= turn;
  return exp(-abs(at - plane.at) * plane.scale) * turn * turn;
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
