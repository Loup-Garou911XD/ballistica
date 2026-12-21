// Released under the MIT License. See LICENSE for details.

#version 450

layout(set = 0, binding = 0) uniform sampler2D color_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;

layout(location = 0) out vec4 out_color;

// Sprite textures are single-channel shapes.
void main() { out_color = v_color * vec4(texture(color_tex, v_uv).r); }
