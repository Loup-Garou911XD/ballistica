// Released under the MIT License. See LICENSE for details.
//
// GL's ProgramShieldGL: shields glow where they cut through the world,
// by comparing their depth with the camera buffer's.

#version 450

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
} pc;

layout(location = 0) in vec3 in_position;

layout(location = 0) out vec4 v_screen;

void main() {
  gl_Position = pc.mvp * vec4(in_position, 1.0);
  v_screen = vec4((gl_Position.xy / gl_Position.w + vec2(1.0))
                      * (0.5 * gl_Position.w),
                  gl_Position.zw);
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
