// Released under the MIT License. See LICENSE for details.
//
// Object shader used by the Vulkan renderer; the counterpart of GL's
// ProgramObjectGL without reflections (those need cube maps). One
// program covers every object shading type: features a draw doesn't use
// get neutral inputs (see RendererVK::ReadShading_).

#version 450

// Keep in step with RendererVK::PushConstants.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 light_shadow;
  vec4 add;
  vec4 colorize[3];
  vec4 params;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_screen;
layout(location = 2) out vec4 v_light_shadow_uv;

void main() {
  vec4 position = vec4(in_position, 1.0);
  v_uv = in_uv;
  gl_Position = pc.mvp * position;
  // Projective screen coords in [0, w], for the vignette lookup.
  v_screen = vec4(0.5 * (gl_Position.xy + gl_Position.w), gl_Position.zw);
  v_light_shadow_uv = pc.light_shadow * position;
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
