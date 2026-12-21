// Released under the MIT License. See LICENSE for details.
//
// Smoke (GL's ProgramSmokeGL): per-vertex color lit by a per-vertex
// diffuse term, premultiplied. The overlay mode (High quality and up,
// drawn over the finished world) instead lights puffs from the blurred
// camera buffer behind them, and fades them behind what it holds.

#version 450

// Keep in step with RendererVK::PushConstants::Smoke.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  // x: overlay.
  vec4 params;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in float in_erode;
layout(location = 3) in float in_diffuse;
layout(location = 4) in vec4 in_color;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out float v_erode;
layout(location = 2) out vec4 v_color;
layout(location = 3) out vec4 v_diffuse;
layout(location = 4) out vec4 v_screen;

void main() {
  v_uv = in_uv;
  v_erode = in_erode;
  gl_Position = pc.mvp * vec4(in_position, 1.0);
  if (pc.params.x != 0.0) {
    v_color = vec4(vec3(7.0 * in_diffuse), 0.7) * in_color * pc.color;
    v_diffuse = pc.color * (0.3 + 0.8 * in_diffuse);
  } else {
    v_color = (vec4(vec3(7.0), 1.0) * in_color + vec4(vec3(0.4), 0.0))
              * vec4(vec3(in_diffuse), 0.4) * pc.color;
    v_diffuse = vec4(0.0);
  }
  v_color *= vec4(vec3(v_color.a), 1.0);
  v_screen = vec4((gl_Position.xy / gl_Position.w + vec2(1.0))
                      * (0.5 * gl_Position.w),
                  gl_Position.zw);
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
