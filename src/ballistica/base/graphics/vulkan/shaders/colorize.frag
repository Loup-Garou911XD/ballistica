// Released under the MIT License. See LICENSE for details.
//
// Colorized, optionally masked, textured fragments: GL's ProgramSimpleGL
// with SHD_TEXTURE | SHD_MODULATE | SHD_COLORIZE (and SHD_MASKED).
// Draws go through simple.vert. Without a mask, RendererVK binds an
// opaque red one, which leaves the color untouched.

#version 450

// Keep in step with RendererVK::PushConstants (model_world is the
// object program's and unused here).
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 model_world;
  // Multiplies the mask's additive (green and blue) terms.
  vec4 mask_add_mult;
  vec4 colorize[3];
  // x: 1 if the color texture is premultiplied and blended that way.
  // y: 1 if the mask is straight-alpha in a premultiplied draw.
  vec4 params;
} pc;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D mask_tex;
layout(set = 2, binding = 0) uniform sampler2D colorize_tex;

// Set per pipeline (RendererVK::kColorizeMasked).
layout(constant_id = 0) const bool kMasked = true;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;
#ifdef REFLECT_TARGETS
// Opaque draws that don't reflect clear the reflection targets where
// they cover something that does (see ray_reflections_vk.cc).
layout(location = 2) out vec4 out_reflect_weight;
#endif
#if defined(REFLECT_TARGETS) || defined(BOUNCE_TARGETS)
layout(location = 3) out vec4 out_reflect_surface;
#endif
#ifdef BOUNCE_TARGETS
layout(location = 4) out vec4 out_material;
#endif

void main() {
#ifdef REFLECT_TARGETS
  out_reflect_weight = vec4(0.0);
#endif
#if defined(REFLECT_TARGETS) || defined(BOUNCE_TARGETS)
  out_reflect_surface = vec4(0.0);
#endif
#ifdef BOUNCE_TARGETS
  out_material = vec4(0.0);
#endif
  vec3 cz = texture(colorize_tex, v_uv).rgb;
  // No mask is the neutral one: all red, opaque.
  vec4 mask = kMasked ? texture(mask_tex, v_uv) : vec4(1.0, 0.0, 0.0, 1.0);
  // A straight mask in a premultiplied draw scales its own color
  // contribution by its alpha (straight blending used to do that).
  float mask_mult = mix(1.0, mask.a, pc.params.y);
  vec4 c = pc.color * texture(color_tex, v_uv)
           * (vec4(1.0 - cz.r) + pc.colorize[0] * cz.r)
           * (vec4(1.0 - cz.g) + pc.colorize[1] * cz.g)
           * (vec4(1.0 - cz.b) + pc.colorize[2] * cz.b);
  // The mask's green and blue add frame tint and highlight with no
  // alpha; under premultiplied blending they must fade with the color's
  // alpha by hand.
  out_color = c * vec4(vec3(mask.r) * mask_mult, mask.a)
              + vec4((vec3(mask.g) * pc.colorize[0].rgb + vec3(mask.b))
                         * mask_mult * mix(1.0, pc.color.a, pc.params.x)
                         * pc.mask_add_mult.rgb,
                     0.0);
}
