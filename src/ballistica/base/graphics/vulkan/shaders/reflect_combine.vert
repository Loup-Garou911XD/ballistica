// Released under the MIT License. See LICENSE for details.
//
// The tiles the reflection trace covered, for its combine: two triangles
// per instance (see ray_reflections_vk.cc).

#version 450

// The tile (see reflect_tiles.glsl).
layout(location = 0) in uvec2 in_tile;

layout(push_constant) uniform Push {
  // Tiles to clip space: scale and offset.
  vec4 to_clip;
} pc;

void main() {
  const uvec2 kCorners[6] = uvec2[6](uvec2(0, 0), uvec2(1, 0), uvec2(0, 1),
                                     uvec2(0, 1), uvec2(1, 0), uvec2(1, 1));
  vec2 p = vec2(in_tile + kCorners[gl_VertexIndex]);
  gl_Position = vec4(p * pc.to_clip.xy + pc.to_clip.zw, 0.0, 1.0);
}
