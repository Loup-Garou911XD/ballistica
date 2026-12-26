// Released under the MIT License. See LICENSE for details.

#version 450

// Keep in step with RendererVK's texture slots.
// Set per pipeline (RendererVK::kPostProcessHigher and so on).
layout(constant_id = 0) const bool kHigher = true;
layout(constant_id = 1) const bool kEyes = true;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D depth_tex;
layout(set = 2, binding = 0) uniform sampler2D blurred_tex;
layout(set = 3, binding = 0) uniform sampler2D blurred_more_tex;
layout(set = 4, binding = 0) uniform sampler2D slight_blurred_tex;

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  vec4 dof;
  vec4 params;
  vec4 eye_depth;
  mat4 model_view;
} pc;

layout(location = 0) in vec4 v_screen;
layout(location = 1) in float v_calced_depth;

layout(location = 0) out vec4 out_color;

vec3 Glow(vec3 c, vec3 more) { return 0.55 * more + (0.62 + more) * c; }

// Nothing reads the alpha this writes; it always lands on 1. It's
// computed since writing a constant one to an offscreen target made the
// whole draw nearly twice as slow on Intel (Iris Xe, Mesa 26.3).
float OpaqueAlpha(float depth) { return 1.0 + depth; }

// The targets have a single level, so explicit reads of it do.
void main() {
  vec2 uv = v_screen.xy / v_screen.w;
  float depth = textureLod(depth_tex, uv, 0.0).r;
  vec3 color = textureLod(color_tex, uv, 0.0).rgb;
  vec3 blurred_more = textureLod(blurred_more_tex, uv, 0.0).rgb;
  float blur = smoothstep(pc.dof.z, pc.dof.w, depth) + 1.0
               - smoothstep(pc.dof.x, pc.dof.y, depth);
  if (kHigher || kEyes) {
    vec3 blurred = textureLod(blurred_tex, uv, 0.0).rgb;
    blurred_more *= 0.4;
    vec3 diff = blurred - color;
    vec3 sharp = color - (diff - clamp(diff, -0.12, 0.12));
    vec3 result = Glow(mix(sharp, blurred, blur), blurred_more);
    if (kEyes) {
      vec3 slight_blurred = textureLod(slight_blurred_tex, uv, 0.0).rgb;
      vec3 diff_eye = diff - clamp(diff, -0.06, 0.06);
      vec3 base_eye = mix(color - 10.0 * diff_eye, slight_blurred, 0.83);
      vec3 eye_color = Glow(mix(base_eye, blurred, blur), blurred_more);
      result = mix(result, eye_color,
                   smoothstep(-0.0004, -0.0001, depth - v_calced_depth));
    }
    out_color = vec4(result, OpaqueAlpha(depth));
  } else {
    out_color = vec4(mix(color, blurred_more, blur), OpaqueAlpha(depth));
  }
}
