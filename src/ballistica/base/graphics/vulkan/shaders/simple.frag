// Released under the MIT License. See LICENSE for details.

#version 450

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
} pc;

layout(set = 0, binding = 0) uniform sampler2D color_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

void main() { out_color = pc.color * texture(color_tex, v_uv); }
