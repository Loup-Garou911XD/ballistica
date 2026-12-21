// Released under the MIT License. See LICENSE for details.

#version 450

layout(set = 1, binding = 0) uniform sampler2D depth_tex;

layout(location = 0) in vec4 v_screen;

layout(location = 0) out vec4 out_color;

void main() {
  float depth = textureProj(depth_tex, v_screen).r;
  float d = abs(depth - gl_FragCoord.z);
  d = 1.0 - smoothstep(0.0, 0.0006, d);
  d = 0.2 * smoothstep(0.96, 1.0, d) + 0.2 * d + 0.4 * d * d * d;
  out_color = vec4(d * 0.5, d * 0.4, d, 0.0);
}
