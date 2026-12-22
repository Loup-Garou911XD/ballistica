// Released under the MIT License. See LICENSE for details.
//
// Puts the traced reflections into the camera target's color: adds rgb
// to what's left of it after dimming it by a (the strength of rays that
// hit something, 0 for misses; see ray_reflections_vk.cc). Under MSAA
// every sample of a pixel gets the same value, which the trace scaled by
// the share of them that show the reflecting surface.

#version 450

layout(set = 0, binding = 0) uniform sampler2D add_tex;

layout(location = 0) out vec4 out_color;

void main() {
  out_color = texelFetch(add_tex, ivec2(gl_FragCoord.xy), 0);
}
