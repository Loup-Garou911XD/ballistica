// Released under the MIT License. See LICENSE for details.
//
// blur.frag for halving steps, with half the texture reads: there the
// taps of neighboring pixels land on the same spots, so each 2x2 quad
// shares what it reads. A quad needs 16 spots in all: four pixels wide
// centered rows of five, and three above and below those. Used where
// quad operations work in fragment shaders and reads are what the blur
// waits for (RendererVK::blur_quads_).

#version 450
#extension GL_KHR_shader_subgroup_quad : require

// Keep in step with RendererVK::PushConstants::Blur.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  vec4 pixel_size;
} pc;

layout(set = 0, binding = 0) uniform sampler2D color_tex;

// xy is half a tap spacing left of the pixel's center.
layout(location = 0) in vec4 v_uv12;

layout(location = 0) out vec4 out_color;

vec3 Tap(vec2 center, float x, float y) {
  return textureLod(color_tex, center + vec2(x, y) * pc.pixel_size.xy, 0.0).rgb;
}

void main() {
  vec2 center = v_uv12.xy + vec2(0.5, 0.0) * pc.pixel_size.xy;
  // Which corner of the quad this is, as directions out of it.
  bool left = (gl_SubgroupInvocationID & 1u) == 0u;
  float x = left ? -1.0 : 1.0;
  float y = (gl_SubgroupInvocationID & 2u) == 0u ? -1.0 : 1.0;
  // Two taps only this pixel uses, one its row shares, and one from the
  // middle column: of the rows outside the quad for the left pixels, of
  // their own row for the right ones.
  vec3 own = Tap(center, 1.5 * x, 0.0) + Tap(center, 0.5 * x, y);
  vec3 near = Tap(center, 0.5 * x, 0.0);
  vec3 middle = Tap(center, -0.5 * x, left ? y : 0.0);
  vec3 both = near + middle;
  vec3 across = subgroupQuadSwapHorizontal(both);
  vec3 above = subgroupQuadSwapVertical(left ? near : both);
  vec3 diagonal = subgroupQuadSwapDiagonal(middle);
  vec3 sum = own + both + across + above;
  if (left) {
    sum += diagonal;
  }
  out_color = vec4(0.125 * sum, 1.0);
}
