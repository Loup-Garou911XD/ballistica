// Released under the MIT License. See LICENSE for details.
//
// Simple shader used by the Vulkan renderer: positions go through one
// model-view-projection matrix and the fragment is color times texture.

#version 450

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;

layout(location = 0) out vec2 v_uv;

// The depth prepass draws objects with simple.vert, and the draws after it
// have to land on exactly the same depths.
invariant gl_Position;

void main() {
  v_uv = in_uv;
  gl_Position = pc.mvp * vec4(in_position, 1.0);
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
