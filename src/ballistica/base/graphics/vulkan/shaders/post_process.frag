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

void main() {
  float depth = textureProj(depth_tex, v_screen).r;
  vec4 color = textureProj(color_tex, v_screen);
  float blur = smoothstep(pc.dof.z, pc.dof.w, depth) + 1.0
               - smoothstep(pc.dof.x, pc.dof.y, depth);
  if (kHigher || kEyes) {
    vec4 blurred = textureProj(blurred_tex, v_screen);
    vec4 blurred_more = 0.4 * textureProj(blurred_more_tex, v_screen);
    vec4 diff = blurred - color;
    diff = sign(diff) * max(vec4(0.0), abs(diff) - 0.12);
    out_color = 0.55 * blurred_more
                + (0.62 + blurred_more) * mix(color - diff, blurred, blur);
    if (kEyes) {
      vec4 slight_blurred = textureProj(slight_blurred_tex, v_screen);
      vec4 diff_eye = blurred - color;
      diff_eye = sign(diff_eye) * max(vec4(0.0), abs(diff_eye) - 0.06);
      vec4 base_eye = mix(color - 10.0 * diff_eye, slight_blurred, 0.83);
      vec4 eye_color = 0.55 * blurred_more
                       + (0.62 + blurred_more) * mix(base_eye, blurred, blur);
      float d_blend =
          smoothstep(-0.0004, -0.0001, depth - v_calced_depth);
      out_color = mix(out_color, eye_color, d_blend);
    }
  } else {
    out_color = mix(color, textureProj(blurred_more_tex, v_screen), blur);
  }
}
