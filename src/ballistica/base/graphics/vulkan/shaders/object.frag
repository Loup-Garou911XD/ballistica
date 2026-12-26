// Released under the MIT License. See LICENSE for details.

#version 460
#extension GL_GOOGLE_include_directive : require
#ifdef RAY_QUERY
// The ray-traced build (RendererVK::ray_tracing_); see ray_tracing_vk.cc.
#extension GL_EXT_ray_query : require
// RendererVK::kRaySet.
#define RAY_HIT_SET 6
#include "ray_hit.glsl"
#include "ray_sampling.glsl"
#endif
#if defined(RAY_REFLECT) || defined(RAY_BOUNCE)
// With the reflection targets (see ray_reflections_vk.cc).
#include "reflect_surface.glsl"
#endif
#include "object_material.glsl"

// Keep in step with RendererVK::PushConstants.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 model_world;
  vec4 add;
  vec4 colorize[3];
  // x: 1 if color and texture are premultiplied (transparent draws).
  // y: with kRayLights, flags: 1 for the object light texture (lights
  // dimmer), 2 for no shadow rays, 4 for no facing (reflections); with
  // RAY_REFLECT, 8 to leave the cube map to the reflection trace and
  // write the reflection targets instead.
  // z: 1 for transparent draws.
  // w: with kRayHistory or RAY_REFLECT, the draw's motion slot (0
  // static, -1 new; see RendererVK::MotionSlot_).
  vec4 params;
  // Reflection color (used when kReflect is on). With params.y flag 8,
  // w is the reflection type and cube map slot (PackReflectKind).
  vec4 reflect;
} pc;

// Set per pipeline (RendererVK::kObjectReflect and so on), so the parts
// a draw doesn't use compile away, texture reads included.
layout(constant_id = 0) const bool kReflect = true;
layout(constant_id = 1) const bool kLightShadow = true;
layout(constant_id = 2) const bool kColorize = true;
layout(constant_id = 5) const bool kFacingRatio = false;
#ifdef RAY_QUERY
// RendererVK::kObjectRayShadows, kObjectRayAO and kObjectRayHistory.
layout(constant_id = 3) const bool kRayShadows = false;
layout(constant_id = 4) const bool kRayAO = false;
// The frame's lights instead of their blobs (see ray_lights_vk.cc).
layout(constant_id = 7) const bool kRayLights = false;
// RendererVK::kObjectRayHistory picks the build with this on.
#ifdef RAY_HISTORY
const bool kRayHistory = true;
#else
const bool kRayHistory = false;
#endif

// Keep in step with RendererVK::FrameUniforms.
layout(set = 5, binding = 0) uniform FrameUniforms {
  mat4 light_shadow_projection;
  vec4 cam_pos;
  // Toward the light.
  vec4 sun_dir;
  // Shadow multiplier, occlusion strength, occlusion radius (world
  // units; a character is a bit over one), occlusion rays per pixel.
  vec4 ray_params;
  // Last frame's world to clip and camera (w: 1 if there's history).
  mat4 prev_view_proj;
  vec4 prev_cam_pos;
  // Frame index, shadow cone tangent, most frames averaged for shadows
  // and for occlusion.
  vec4 history;
  // History image size; z picks a debug view (1: history length, 2:
  // the ray-traced light alone; see RendererVK::BindFrameUniforms_). w:
  // frame index, wrapping at 1024 (history.x wraps at 64).
  vec4 history_size;
  // x: how many lights (see RendererVK::SetViewLights).
  vec4 lights;
} frame;

// Last frame's (shadow, occlusion, distance to camera, frames). Frames
// has 0.5 added where a ray hit something moving (see RayLight).
layout(set = 5, binding = 1) uniform sampler2D history_tex;
// World space to last frame's world space, by motion slot. Slots 1 to 4
// hold boxes instead (see MovedNear).
layout(std430, set = 5, binding = 2) readonly buffer Motion {
  mat4 motion[];
};

layout(set = 6, binding = 0) uniform accelerationStructureEXT scene;
layout(location = 4) in vec3 v_world;

#ifdef RAY_HISTORY
// This frame's history.
layout(location = 1) out vec4 out_history;
#endif
#ifdef RAY_REFLECT
// The reflection weight and surface targets (reflect_surface.glsl);
// zeros for no reflection.
layout(location = 2) out vec4 out_reflect_weight;
#endif
#if defined(RAY_REFLECT) || defined(RAY_BOUNCE)
layout(location = 3) out vec4 out_reflect_surface;
#endif
#ifdef RAY_BOUNCE
// The material target (see ray_surfaces_vk.cc).
layout(location = 4) out vec4 out_material;
#endif

// Whether a ray this fragment traced hit something that moved since
// last frame (its row's moving flag; see RendererVK::AddRayInstance_).
bool g_hit_moving = false;

// Distance to the first opaque hit on instances `mask` takes in, or -1 for
// none.
float TraceHit(vec3 origin, vec3 dir, float t_max, uint mask) {
  rayQueryEXT q;
  rayQueryInitializeEXT(
      q, scene, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, mask,
      origin, 0.0, dir, t_max);
  while (rayQueryProceedEXT(q)) {
  }
  if (rayQueryGetIntersectionTypeEXT(q, true)
      == gl_RayQueryCommittedIntersectionTriangleEXT) {
    uint row = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(q, true));
    if ((instances[row].flags & kInstanceMoving) != 0u) {
      g_hit_moving = true;
    }
    return rayQueryGetIntersectionTEXT(q, true);
  }
  return -1.0;
}

// Keep in step with RendererVK::kRayMaskMoved: only what moved at all since
// last frame.
const uint kMaskAll = 0xFFu;
const uint kMaskMoved = 0x02u;

// RendererVK::kMovedBoxes.
const int kMovedBoxes = 8;

// Whether anything that moved since last frame may be within `reach` of the
// box with corners a and b, going by the boxes around all of it (motion
// slots 1 on, two each; see RendererVK::AddMovedBox_).
bool MovedNear(vec3 a, vec3 b, float reach) {
  vec3 lo = min(a, b) - reach;
  vec3 hi = max(a, b) + reach;
  for (int i = 0; i < kMovedBoxes; i++) {
    int slot = 1 + (i >> 1);
    int column = 2 * (i & 1);
    if (all(lessThanEqual(lo, motion[slot][column + 1].xyz))
        && all(greaterThanEqual(hi, motion[slot][column].xyz))) {
      return true;
    }
  }
  return false;
}

// A per-pixel value in [0, 1). Fixed without history, so the pattern
// doesn't crawl; with history, it moves each frame so frames trace
// differently and average out.
float PixelNoise(vec2 offset) {
  vec2 p = gl_FragCoord.xy + offset;
  if (kRayHistory) {
    p += 5.588238 * frame.history.x;
  }
  return GradientNoise(p);
}

// How much of the sun this point sees (0-1), from `rays` rays at points
// on its disc. mask: which instances count.
float ShadowVisibility(vec3 origin, int rays, uint mask) {
  vec3 sun = frame.sun_dir.xyz;
  float cone = frame.history.y;
  vec3 t, b;
  Basis(sun, t, b);
  float spin = PixelNoise(vec2(31.0, 7.0));
  float jitter = PixelNoise(vec2(3.0, 53.0));
  vec2 start = RandomSequenceStart(uvec2(gl_FragCoord.xy));
  float lit = 0.0;
  for (int i = 0; i < rays; i++) {
    vec3 dir = sun;
    if (cone > 0.0) {
      vec2 s = vec2((float(i) + jitter) / float(rays),
                    fract(float(i) * 0.618034 + spin));
      if (kRayHistory) {
        // Frames go on through the pixel's sequence. PixelNoise doesn't do
        // for this: its two values move together, so they'd only ever
        // sample a curve on the disc, and its pattern slides across the
        // screen. (Five places a frame, whatever the count: that spreads
        // one ray a frame well too.)
        s = SequenceSample(start, 5.0 * frame.history_size.w + float(i));
      }
      float r = cone * sqrt(s.x);
      float phi = 6.2831853 * s.y;
      dir = normalize(sun + t * (r * cos(phi)) + b * (r * sin(phi)));
    }
    if (TraceHit(origin, dir, 100.0, mask) < 0.0) {
      lit += 1.0;
    }
  }
  return lit / float(rays);
}

// How much one ray finds this point occluded (0-1), a nearer hit
// occluding more. s (each 0-1) picks its direction, cosine-weighted
// around the normal n: how far it tilts from n (x) and which way (y); t
// and b are n's Basis.
float Occlusion(vec3 origin, vec3 n, vec3 t, vec3 b, vec2 s, uint mask) {
  float radius = frame.ray_params.z;
  float phi = 6.2831853 * s.y;
  float r = sqrt(s.x);
  vec3 dir = normalize(t * (r * cos(phi)) + b * (r * sin(phi))
                       + n * sqrt(1.0 - s.x));
  float hit = TraceHit(origin, dir, radius, mask);
  return hit >= 0.0 ? 1.0 - hit / radius : 0.0;
}

// How open this point is (0-1), from `rays` rays spread over the
// hemisphere.
float OcclusionVisibility(vec3 origin, vec3 n, int rays) {
  vec3 t, b;
  Basis(n, t, b);
  float spin = PixelNoise(vec2(0.0));
  float jitter = PixelNoise(vec2(17.0));
  float occlusion = 0.0;
  for (int i = 0; i < rays; i++) {
    occlusion += Occlusion(origin, n, t, b,
                           vec2((float(i) + jitter) / float(rays),
                                fract(float(i) * 0.618034 + spin)),
                           kMaskAll);
  }
  return 1.0 - occlusion / float(rays);
}

// The same where history already averages enough frames: a few rays,
// which spread over the hemisphere across frames instead (the R2
// sequence, from a different start per pixel). PixelNoise doesn't do for
// this: its values at two offsets move together, so few rays would miss
// most directions and get the occlusion wrong.
float SettledOcclusionVisibility(vec3 origin, vec3 n, int rays, uint mask) {
  vec3 t, b;
  Basis(n, t, b);
  vec2 start = SequenceStart(gl_FragCoord.xy);
  float first = frame.history_size.w * float(rays);
  float occlusion = 0.0;
  for (int i = 0; i < rays; i++) {
    occlusion += Occlusion(origin, n, t, b,
                           SequenceSample(start, first + float(i)), mask);
  }
  return 1.0 - occlusion / float(rays);
}

// The least history (in frames) that can make up for fewer rays. The
// cap shrinks with the frame rate; this is about 47 fps, clear of a
// steady 50 or 60.
const float kSettledMinFrames = 7.5;

// How close to 1 history has to be to count as fully lit or fully open.
// (Averaging 16 frames in half floats stops short of 1 by up to 0.004.)
// After one ray found otherwise, it takes a shadow about 40 frames to get
// back here.
const float kFullyLit = 0.9955;

// Last frame's history for this surface, or a = 0 for none: the draw
// is new, there's no history this frame, the point was off screen, or
// what was there wasn't this surface (same surfaces match far closer
// than 1%; a limb and the ground behind it differ by a few). Blended from
// the pixels around the point: taking the nearest one would leave shadows
// stuck to the screen, trailing the ground, while the camera moves by less
// than half a pixel a frame.
vec4 ReadHistory() {
  if (frame.prev_cam_pos.w < 0.5 || pc.params.w < 0.0) {
    return vec4(0.0);
  }
  vec3 prev_world = v_world;
  if (pc.params.w > 0.0) {
    prev_world = (motion[int(pc.params.w)] * vec4(v_world, 1.0)).xyz;
  }
  vec4 clip = frame.prev_view_proj * vec4(prev_world, 1.0);
  if (clip.w <= 0.0) {
    return vec4(0.0);
  }
  // Offscreen targets are drawn bottom-up, as are their texels.
  vec2 pixel = (0.5 * clip.xy / clip.w + 0.5) * frame.history_size.xy;
  if (any(lessThan(pixel, vec2(0.0)))
      || any(greaterThanEqual(pixel, frame.history_size.xy))) {
    return vec4(0.0);
  }
  float expected = length(frame.prev_cam_pos.xyz - prev_world);
  ivec2 corner = ivec2(floor(pixel - 0.5));
  vec2 f = pixel - 0.5 - vec2(corner);
  vec4 sum = vec4(0.0);
  float total = 0.0;
  // Used only if all of them hit something moving (see RayLight).
  vec4 marked = vec4(0.0);
  for (int i = 0; i < 4; i++) {
    ivec2 d = ivec2(i & 1, i >> 1);
    vec2 w2 = mix(1.0 - f, f, vec2(d));
    float w = w2.x * w2.y;
    ivec2 p = corner + d;
    // (A still camera lands on one pixel, give or take rounding.)
    if (w < 0.01 || any(lessThan(p, ivec2(0)))
        || any(greaterThanEqual(p, ivec2(frame.history_size.xy)))) {
      continue;
    }
    vec4 h = texelFetch(history_tex, p, 0);
    // (Written so NaNs fail: one taken in would stay, and spread.)
    if (!(h.a > 0.0) || !(abs(h.b - expected) <= 0.01 * expected)
        || any(isnan(h.rg))) {
      continue;
    }
    if (fract(h.a) > 0.25) {
      marked = h;
      continue;
    }
    sum += w * h;
    total += w;
  }
  if (total == 0.0) {
    return marked;
  }
  sum /= total;
  // A whole number of frames, as the fraction is the mark.
  sum.a = max(floor(sum.a + 0.5), 1.0);
  return sum;
}

// For the history-length debug view.
float g_history_frames = 0.0;

// The frame's lights (see LightTerm).
layout(std430, set = 5, binding = 3) readonly buffer Lights {
  Light lights[];
};

// What the frame's lights add to the light/shadow texture value here
// (see LightTerm). Opaque draws trace a ray toward each of their
// strongest lights, stopping its core short of the center, and lose the
// light of those blocked: hard shadows, no history.
// (At most 4: the components of a vector.)
const int kShadowedLights = 4;
vec3 FrameLights(vec3 n) {
  vec3 sum = vec3(0.0);
  // (See RayLight.)
  if (gl_HelperInvocation) {
    return sum;
  }
  int count = int(frame.lights.x);
  int flags = int(pc.params.y);
  bool face = (flags & 4) == 0;
  bool on_object = (flags & 1) != 0;
  // The strongest few so far by luminance, strongest first. (Vectors, as
  // arrays indexed in a loop go to slow memory.)
  vec4 top_lum = vec4(0.0);
  ivec4 top_light = ivec4(-1);
  for (int i = 0; i < count; i++) {
    // Most lights don't reach most places; LightTerm's own test comes
    // after more math.
    vec2 across = lights[i].pos_size.xz - v_world.xz;
    float size = lights[i].pos_size.w;
    if (4.0 * dot(across, across) >= size * size) {
      continue;
    }
    vec3 term;
    if (!LightTerm(lights[i], v_world, n, face, on_object, term)) {
      continue;
    }
    sum += term;
    float lum = dot(term, vec3(0.299, 0.587, 0.114));
    if (lum > top_lum.x) {
      top_lum = vec4(lum, top_lum.xyz);
      top_light = ivec4(i, top_light.xyz);
    } else if (lum > top_lum.y) {
      top_lum = vec4(top_lum.x, lum, top_lum.yz);
      top_light = ivec4(top_light.x, i, top_light.yz);
    } else if (lum > top_lum.z) {
      top_lum = vec4(top_lum.xy, lum, top_lum.z);
      top_light = ivec4(top_light.xy, i, top_light.z);
    } else if (lum > top_lum.w) {
      top_lum.w = lum;
      top_light.w = i;
    }
  }
  // Transparent draws aren't in the scene and get no shadows, nor do
  // reflections and background passes.
  if (pc.params.z == 0.0 && (flags & 2) == 0 && top_light.x >= 0) {
    vec3 origin =
        v_world + n * (0.01 + 0.002 * length(frame.cam_pos.xyz - v_world));
    // These rays have no history, so what they hit moving doesn't
    // matter to it.
    bool hit_moving = g_hit_moving;
    for (int k = 0; k < kShadowedLights && top_light[k] >= 0; k++) {
      Light light = lights[top_light[k]];
      vec3 to_light = light.pos_size.xyz - origin;
      float d = length(to_light);
      // Inside the core (a shield's carrier): lit.
      float t_max = d - light.color_core.w;
      if (t_max > 0.01
          && TraceHit(origin, to_light / d, t_max, kMaskAll) >= 0.0) {
        vec3 term;
        LightTerm(light, v_world, n, face, on_object, term);
        sum -= term;
      }
    }
    g_hit_moving = hit_moving;
  }
  return sum;
}

// Face normal from the position's screen derivatives (some layouts
// have no normals), turned toward the camera.
vec3 FaceNormal() {
  vec3 n = normalize(cross(dFdx(v_world), dFdy(v_world)));
  if (dot(n, frame.cam_pos.xyz - v_world) < 0.0) {
    n = -n;
  }
  return n;
}

// Shadow and occlusion multiplier for this fragment.
float RayLight() {
  vec3 to_cam = frame.cam_pos.xyz - v_world;
  vec3 n = FaceNormal();
  // Pixels only shaded for their neighbors' derivatives need no rays:
  // nothing after this takes a derivative of the result.
  if (gl_HelperInvocation) {
    return 1.0;
  }
  // Off the surface a little more with distance, against self-hits.
  vec3 origin = v_world + n * (0.01 + 0.002 * length(to_cam));

  vec4 h = vec4(0.0);
  if (kRayHistory) {
    h = ReadHistory();
  }
  // Where last frame's rays hit something moving, what's here may have
  // just changed (a shadow moved off), so history is dropped rather than
  // left to trail behind.
  // More rays go to a shadow's soft edge, where they disagree. That goes by
  // earlier frames, dropped or not.
  bool soft_edge = h.a == 0.0 || (h.r > 0.02 && h.r < 0.98);
  if (fract(h.a) > 0.25) {
    h = vec4(0.0);
  }
  // Without history to lean on, trace more.
  bool fresh = kRayHistory && h.a == 0.0;
  int shadow_rays = 1;
  if (kRayHistory && frame.history.y > 0.0) {
    shadow_rays = soft_edge ? 4 : (fresh ? 2 : 1);
  }
  int ao_rays = int(frame.ray_params.w);
  if (fresh) {
    ao_rays = min(2 * ao_rays, 16);
  }
  // Where a still surface has been fully lit or open for long, only what
  // moved can change that, so rays go for just that, and only where it's
  // near. Every fourth frame (taking turns by 8x8 pixels, so whole groups
  // of pixels skip together) traces as usual, against missing the rare ray
  // that finds a little shadow.
  bool still = false;
  if (kRayHistory && pc.params.w == 0.0 && h.a > 15.5) {
    uvec2 tile = uvec2(gl_FragCoord.xy) >> 3;
    still = ((tile.x + 2u * tile.y + uint(frame.history_size.w)) & 3u) != 0u;
  }
  vec2 vis = vec2(1.0);
  if (kRayShadows) {
    if (still && h.r > kFullyLit) {
      // As far up as anything that moved goes.
      vec3 sun = frame.sun_dir.xyz;
      float up = sun.y > 0.05
                     ? max(motion[1][0].w - origin.y, 0.0) / sun.y
                     : 100.0;
      if (MovedNear(origin, origin + sun * up, frame.history.y * up)) {
        vis.x = ShadowVisibility(origin, shadow_rays, kMaskMoved);
      }
    } else {
      vis.x = ShadowVisibility(origin, shadow_rays, kMaskAll);
    }
  }
  if (kRayAO) {
    // With something moving in reach, this frame counts for half of the
    // result (below), so it takes all its rays.
    int settled_rays = max(ao_rays / 3, 2);
    bool settled = kRayHistory && frame.history.w >= kSettledMinFrames
                   && h.a >= frame.history.w - 1.0
                   && ao_rays > settled_rays && !g_hit_moving;
    if (settled) {
      bool open = still && h.g > kFullyLit;
      if (!open || MovedNear(origin, origin, frame.ray_params.z)) {
        vis.y = SettledOcclusionVisibility(origin, n, settled_rays,
                                           open ? kMaskMoved : kMaskAll);
      }
    }
    if (!settled || g_hit_moving) {
      vis.y = OcclusionVisibility(origin, n, ao_rays);
    }
  }
  if (kRayHistory) {
    float frames = h.a + 1.0;
    // While rays hit something moving, history only evens out noise
    // between two frames, so it can't trail.
    vec2 cap = g_hit_moving ? vec2(2.0) : frame.history.zw;
    if (h.a > 0.0) {
      vis = mix(h.rg, vis, 1.0 / min(vec2(frames), cap));
    }
    frames = min(frames, g_hit_moving ? 2.0 : 16.0);
#ifdef RAY_HISTORY
    out_history = vec4(vis, length(to_cam),
                       frames + (g_hit_moving ? 0.5 : 0.0));
#endif
    g_history_frames = frames;
  }
  return mix(frame.ray_params.x, 1.0, vis.x)
         * (1.0 - frame.ray_params.y * (1.0 - vis.y));
}
#endif

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D light_shadow_tex;
layout(set = 2, binding = 0) uniform sampler2D colorize_tex;
layout(set = 3, binding = 0) uniform sampler2D vignette_tex;
layout(set = 4, binding = 0) uniform samplerCube reflection_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_screen;
layout(location = 2) in vec4 v_light_shadow_uv;
layout(location = 3) in vec3 v_reflect;
layout(location = 5) flat in float v_facing;

layout(location = 0) out vec4 out_color;

void main() {
#ifdef RAY_HISTORY
  // None, where nothing below writes it (the lights debug view).
  out_history = vec4(0.0);
#endif
#ifdef RAY_REFLECT
  out_reflect_weight = vec4(0.0);
#endif
#if defined(RAY_REFLECT) || defined(RAY_BOUNCE)
  out_reflect_surface = vec4(0.0);
#endif
#ifdef RAY_BOUNCE
  // With params.y flag 16, this draw records its surface and material
  // for color bleeding. Reflecting draws write the surface below.
  out_material = vec4(0.0);
  bool record = (int(pc.params.y) & 16) != 0;
  if (record) {
    out_reflect_surface =
        vec4(PackSurfaceNormal(FaceNormal()), 0.0,
             PackSurfaceSlot(pc.params.w, 0.0), distance(v_world,
                                                         frame.cam_pos.xyz));
  }
#endif
  vec4 texel = texture(color_tex, v_uv);
  float add_k = ObjectAddScale(pc.color.a * texel.a, pc.params.x);

  vec4 c = pc.color * texel;
  if (kFacingRatio) {
    // Darker edge-on, lighter face-on, as in GL.
    c *= vec4(vec3(mix(0.1, 0.425, v_facing)), 1.0);
  }
  if (kColorize) {
    vec3 mask = texture(colorize_tex, v_uv).rgb;
    c = ObjectColorize(c, mask, pc.colorize[0], pc.colorize[1],
                       pc.colorize[2]);
  }

  // Lights and shadows: 0.5 in the buffer is neutral.
  if (kLightShadow) {
    vec4 ls = textureProj(light_shadow_tex, v_light_shadow_uv);
#ifdef RAY_QUERY
    if (kRayLights) {
      vec3 lit = FrameLights(FaceNormal());
      if (frame.history_size.z > 2.5) {
        // Debug view: the frame's lights alone.
        out_color = vec4(lit, 1.0);
        return;
      }
      ls.rgb += lit;
    }
#endif
    if (pc.params.z != 0.0) {
      c = c * vec4(2.0 * ls.rgb, 1.0) + vec4((ls.rgb - 0.5) * add_k, 0.0);
    } else {
      c = ObjectLit(c, ls);
    }
  }

#ifdef RAY_BOUNCE
  if (record) {
    out_material = vec4(clamp(c.rgb, 0.0, 1.0), 1.0);
  }
#endif
#ifdef RAY_QUERY
  if (kRayShadows || kRayAO) {
    float k = RayLight();
#ifdef RAY_BOUNCE
    out_material.a *= k;
#endif
    if (frame.history_size.z > 0.5) {
      // Debug views: history length (white at the cap), or the light.
      if (frame.history_size.z > 2.5) {
        // The lights view shows only lit draws.
        out_color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
      }
      float v = frame.history_size.z < 1.5
                    ? min(g_history_frames, frame.history.z) / frame.history.z
                    : k;
      out_color = vec4(vec3(v), 1.0);
      return;
    }
    c.rgb *= k;
  }
#endif

  if (kReflect) {
#ifdef RAY_REFLECT
    if ((int(pc.params.y) & 8) != 0) {
      // The trace adds this later: what the cube map sample gets
      // multiplied by, and where to look. The normal is the one that
      // mirrors the view ray into the interpolated v_reflect, so rays
      // that miss sample the cube map just as below, at the mip level
      // this fragment would have used.
      vec3 to_frag = v_world - frame.cam_pos.xyz;
      vec3 n = normalize(v_reflect) - normalize(to_frag);
      float n_len = length(n);
      n = n_len > 1e-6 ? n / n_len : -normalize(to_frag);
      out_reflect_weight = vec4(pc.reflect.rgb * add_k, pc.reflect.w);
      out_reflect_surface =
          vec4(PackSurfaceNormal(n), 0.0,
               PackSurfaceSlot(pc.params.w,
                               textureQueryLod(reflection_tex, v_reflect).y),
               length(to_frag));
    } else {
      c += vec4(ObjectReflection(pc.reflect.rgb,
                                 texture(reflection_tex, v_reflect).rgb, add_k),
                0.0);
    }
#else
    c += vec4(ObjectReflection(pc.reflect.rgb,
                               texture(reflection_tex, v_reflect).rgb, add_k),
              0.0);
#endif
  }
  c += vec4(pc.add.rgb * add_k, 0.0);
  vec3 vignette = textureProj(vignette_tex, v_screen).rgb * add_k;
  c -= vec4(vignette, 0.0);
#ifdef RAY_BOUNCE
  if (record) {
    // As the picture has them: what the vignette leaves of the color, and
    // the share of that which shadow and occlusion leave.
    vec3 lit = max(out_material.rgb * out_material.a - vignette, vec3(0.0));
    out_material.rgb = max(out_material.rgb - vignette, vec3(0.0));
    out_material.a =
        min(dot(lit, vec3(1.0)) / max(dot(out_material.rgb, vec3(1.0)), 1e-3),
            1.0);
  }
#endif
#ifdef RAY_REFLECT
  // The color target clamps what's below black before the trace's result
  // gets added, so the trace makes up for it. (What's above white needs
  // nothing: adding to it stays white either way.)
  if (kReflect && (int(pc.params.y) & 8) != 0) {
    out_reflect_surface.y = PackSurfaceDeficit(-c.rgb);
  }
#endif
  out_color = c;
}
