// Released under the MIT License. See LICENSE for details.

#version 460
#ifdef RAY_QUERY
// The ray-traced build (RendererVK::ray_tracing_); see ray_tracing_vk.cc.
#extension GL_EXT_ray_query : require
#endif

// Keep in step with RendererVK::PushConstants.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 model_world;
  vec4 add;
  vec4 colorize[3];
  // x: 1 if color and texture are premultiplied (transparent draws).
  // y: unused (light/shadow is the kLightShadow constant).
  // z: 1 for transparent draws.
  vec4 params;
  // Reflection color (used when kReflect is on).
  vec4 reflect;
} pc;

// Set per pipeline (RendererVK::kObjectReflect and so on), so the parts
// a draw doesn't use compile away, texture reads included.
layout(constant_id = 0) const bool kReflect = true;
layout(constant_id = 1) const bool kLightShadow = true;
layout(constant_id = 2) const bool kColorize = true;
layout(constant_id = 5) const bool kFacingRatio = false;
#ifdef RAY_QUERY
// RendererVK::kObjectRayShadows and kObjectRayAO.
layout(constant_id = 3) const bool kRayShadows = false;
layout(constant_id = 4) const bool kRayAO = false;

// Keep in step with RendererVK::FrameUniforms.
layout(set = 5, binding = 0) uniform FrameUniforms {
  mat4 light_shadow_projection;
  vec4 cam_pos;
  // Toward the light.
  vec4 sun_dir;
} frame;

layout(set = 6, binding = 0) uniform accelerationStructureEXT scene;
layout(location = 4) in vec3 v_world;

// How dark full shadow and full occlusion get (multipliers).
const float kRayShadowDarkness = 0.6;
const float kRayAOStrength = 0.7;
// Ambient occlusion: rays per pixel and how far they look (world units;
// a character is a bit over one).
const int kRayAORays = 6;
const float kRayAORadius = 1.0;

// Distance to the first opaque hit, or -1 for none.
float TraceHit(vec3 origin, vec3 dir, float t_max) {
  rayQueryEXT q;
  rayQueryInitializeEXT(
      q, scene, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
      0xFF, origin, 0.0, dir, t_max);
  while (rayQueryProceedEXT(q)) {
  }
  if (rayQueryGetIntersectionTypeEXT(q, true)
      == gl_RayQueryCommittedIntersectionTriangleEXT) {
    return rayQueryGetIntersectionTEXT(q, true);
  }
  return -1.0;
}

// A fixed per-pixel value in [0, 1) (interleaved gradient noise), so the
// ambient occlusion pattern doesn't crawl from frame to frame.
float PixelNoise(vec2 p) {
  return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

// Shadow and occlusion multiplier for this fragment.
float RayLight() {
  // Face normal from the position's screen derivatives (some layouts
  // have no normals), turned toward the camera.
  vec3 to_cam = frame.cam_pos.xyz - v_world;
  vec3 n = normalize(cross(dFdx(v_world), dFdy(v_world)));
  if (dot(n, to_cam) < 0.0) {
    n = -n;
  }
  // Off the surface a little more with distance, against self-hits.
  vec3 origin = v_world + n * (0.01 + 0.002 * length(to_cam));
  float k = 1.0;
  if (kRayShadows && TraceHit(origin, frame.sun_dir.xyz, 100.0) >= 0.0) {
    k *= kRayShadowDarkness;
  }
  if (kRayAO) {
    // Cosine-weighted directions around the normal, a nearer hit
    // occluding more.
    vec3 t = normalize(abs(n.y) < 0.9 ? cross(n, vec3(0.0, 1.0, 0.0))
                                      : cross(n, vec3(1.0, 0.0, 0.0)));
    vec3 b = cross(n, t);
    float spin = PixelNoise(gl_FragCoord.xy);
    float jitter = PixelNoise(gl_FragCoord.yx + 17.0);
    float occlusion = 0.0;
    for (int i = 0; i < kRayAORays; i++) {
      float u = (float(i) + jitter) / float(kRayAORays);
      float phi = 6.2831853 * fract(float(i) * 0.618034 + spin);
      float r = sqrt(u);
      vec3 dir = normalize(t * (r * cos(phi)) + b * (r * sin(phi))
                           + n * sqrt(1.0 - u));
      float hit = TraceHit(origin, dir, kRayAORadius);
      if (hit >= 0.0) {
        occlusion += 1.0 - hit / kRayAORadius;
      }
    }
    k *= 1.0 - kRayAOStrength * occlusion / float(kRayAORays);
  }
  return k;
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
  vec4 texel = texture(color_tex, v_uv);
  // What terms added after the base color scale by: premultiplied
  // draws have a base color already scaled by alpha, so those terms
  // must be too.
  float add_k = mix(1.0, pc.color.a * texel.a, pc.params.x);

  vec4 c = pc.color * texel;
  if (kFacingRatio) {
    // Darker edge-on, lighter face-on, as in GL.
    c *= vec4(vec3(mix(0.1, 0.425, v_facing)), 1.0);
  }
  if (kColorize) {
    vec3 mask = texture(colorize_tex, v_uv).rgb;
    c *= (vec4(1.0 - mask.r) + pc.colorize[0] * mask.r)
         * (vec4(1.0 - mask.g) + pc.colorize[1] * mask.g)
         * (vec4(1.0 - mask.b) + pc.colorize[2] * mask.b);
  }

  // Lights and shadows: 0.5 in the buffer is neutral.
  if (kLightShadow) {
    vec4 ls = textureProj(light_shadow_tex, v_light_shadow_uv);
    if (pc.params.z != 0.0) {
      c = c * vec4(2.0 * ls.rgb, 1.0) + vec4((ls.rgb - 0.5) * add_k, 0.0);
    } else {
      c = c * (2.0 * ls) + (ls - 0.5);
    }
  }

#ifdef RAY_QUERY
  if (kRayShadows || kRayAO) {
    c.rgb *= RayLight();
  }
#endif

  if (kReflect) {
    c += vec4(pc.reflect.rgb * texture(reflection_tex, v_reflect).rgb * add_k,
              0.0);
  }
  c += vec4(pc.add.rgb * add_k, 0.0);
  c -= vec4(textureProj(vignette_tex, v_screen).rgb * add_k, 0.0);
  out_color = c;
}
