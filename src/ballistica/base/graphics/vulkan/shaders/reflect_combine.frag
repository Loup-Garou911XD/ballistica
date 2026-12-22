// Released under the MIT License. See LICENSE for details.
//
// Adds the traced reflections (weight times result, per pixel) to the
// camera target's color, blending one to one (see
// ray_reflections_vk.cc). Under MSAA every sample of a pixel gets the
// same value.

#version 450

layout(set = 0, binding = 0) uniform sampler2D add_tex;

layout(location = 0) out vec4 out_color;

void main() {
  out_color = vec4(texelFetch(add_tex, ivec2(gl_FragCoord.xy), 0).rgb, 0.0);
}
