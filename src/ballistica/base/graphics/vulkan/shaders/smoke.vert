// Released under the MIT License. See LICENSE for details.
//
// Smoke (GL's ProgramSmokeGL without its overlay mode): per-vertex
// color lit by a per-vertex diffuse term, premultiplied.

#version 450

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in float in_erode;
layout(location = 3) in float in_diffuse;
layout(location = 4) in vec4 in_color;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out float v_erode;
layout(location = 2) out vec4 v_color;

void main() {
  v_uv = in_uv;
  v_erode = in_erode;
  v_color = (vec4(vec3(7.0), 1.0) * in_color + vec4(vec3(0.4), 0.0))
            * vec4(vec3(in_diffuse), 0.4) * pc.color;
  v_color *= vec4(vec3(v_color.a), 1.0);
  gl_Position = pc.mvp * vec4(in_position, 1.0);
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
