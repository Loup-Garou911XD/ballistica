// Released under the MIT License. See LICENSE for details.
//
// A layered mask (GL's ProgramSimpleGL with SHD_LAYERED_MASK): a
// picture (color_tex x color) over an underlay color, then two flat
// colors painted over that, all within a silhouette. Mask channels are
// coverages: red shows the content, green paints layer1, blue paints
// layer2, alpha is how much of the whole is drawn. Output is
// premultiplied. Draws go through simple.vert.

#version 450

// Keep in step with RendererVK::PushConstants::Layered.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  vec4 underlay;  // Premultiplied.
  vec4 layer1;    // Straight.
  vec4 layer2;    // Straight.
  // x: opacity; y: color_tex premultiplied; z: mask_tex premultiplied.
  vec4 params;
} pc;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D mask_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

void main() {
  vec4 tex = texture(color_tex, v_uv);
  tex.rgb *= mix(tex.a, 1.0, pc.params.y);
  vec4 content = pc.color * tex;
  content += pc.underlay * (1.0 - content.a);
  vec4 mask = texture(mask_tex, v_uv);
  // A premultiplied mask has its coverages scaled by alpha; undo that.
  vec3 m = mix(mask.rgb, mask.rgb / max(mask.a, 0.001), pc.params.z);
  vec4 l = content * m.r;
  float c1 = m.g * pc.layer1.a;
  l = vec4(pc.layer1.rgb * c1, c1) + l * (1.0 - c1);
  float c2 = m.b * pc.layer2.a;
  l = vec4(pc.layer2.rgb * c2, c2) + l * (1.0 - c2);
  out_color = l * (mask.a * pc.params.x);
}
