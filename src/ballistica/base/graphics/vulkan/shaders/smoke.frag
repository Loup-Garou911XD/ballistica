// Released under the MIT License. See LICENSE for details.

#version 450

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D depth_tex;
layout(set = 2, binding = 0) uniform sampler2D blur_tex;

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  vec4 params;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in float v_erode;
layout(location = 2) in vec4 v_color;
layout(location = 3) in vec4 v_diffuse;
layout(location = 4) in vec4 v_screen;

layout(location = 0) out vec4 out_color;

// Puffs erode away from their thin parts as they age.
void main() {
  out_color = v_color * smoothstep(v_erode, 1.0, texture(color_tex, v_uv).r);
  if (pc.params.x != 0.0) {
    out_color += vec4(vec3(out_color.a), 0.0) * v_diffuse
                 * (0.11 + 0.8 * textureProj(blur_tex, v_screen));
    float depth = textureProj(depth_tex, v_screen).r;
    out_color *= 1.0 - smoothstep(0.0, 0.002, gl_FragCoord.z - depth);
  }
}
