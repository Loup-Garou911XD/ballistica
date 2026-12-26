// Released under the MIT License. See LICENSE for details.

#version 450

layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
} pc;

layout(set = 0, binding = 0) uniform sampler2D color_tex;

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
  out_color = pc.color * texture(color_tex, v_uv);
}
