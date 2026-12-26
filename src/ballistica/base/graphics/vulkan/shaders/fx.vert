// Released under the MIT License. See LICENSE for details.
//
// Vertex stage of the fx program (see fx.frag).

#version 450

// Keep in step with RendererVK::PushConstants::Fx.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  vec4 shadow_params;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec2 in_uv2;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec2 v_uv2;
layout(location = 2) out vec2 v_shadow_uv[3];

void main() {
  v_uv = in_uv;
  v_uv2 = in_uv2;
  // Three samples further and further out along the shadow offset.
  v_shadow_uv[0] = in_uv + 0.4 * pc.shadow_params.xy;
  v_shadow_uv[1] = in_uv + 0.8 * pc.shadow_params.xy;
  v_shadow_uv[2] = in_uv + 1.3 * pc.shadow_params.xy;
  gl_Position = pc.mvp * vec4(in_position, 1.0);
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
