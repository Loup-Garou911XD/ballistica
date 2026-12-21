// Released under the MIT License. See LICENSE for details.

#version 450

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D depth_tex;

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 cam_orient;
  vec4 params;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 2) in vec4 v_screen;

layout(location = 0) out vec4 out_color;

// Sprite textures are single-channel shapes.
void main() {
  out_color = v_color * vec4(texture(color_tex, v_uv).r);
  if (pc.params.y != 0.0) {
    float depth = textureProj(depth_tex, v_screen).r;
    out_color *= 1.0 - smoothstep(0.0, 0.001, gl_FragCoord.z - depth);
  }
}
