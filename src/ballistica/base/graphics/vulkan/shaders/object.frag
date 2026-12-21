// Released under the MIT License. See LICENSE for details.

#version 450

// Keep in step with RendererVK::PushConstants.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 model_world;
  vec4 add;
  vec4 colorize[3];
  // x: 1 if color and texture are premultiplied (transparent draws).
  // y: unused (light/shadow is the kLightShadow constant).
  // z: 1 for transparent draws.
  vec4 params;
  // Reflection color (used when kReflect is on).
  vec4 reflect;
} pc;

// Set per pipeline (RendererVK::kObjectReflect and so on), so the parts
// a draw doesn't use compile away, texture reads included.
layout(constant_id = 0) const bool kReflect = true;
layout(constant_id = 1) const bool kLightShadow = true;
layout(constant_id = 2) const bool kColorize = true;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D light_shadow_tex;
layout(set = 2, binding = 0) uniform sampler2D colorize_tex;
layout(set = 3, binding = 0) uniform sampler2D vignette_tex;
layout(set = 4, binding = 0) uniform samplerCube reflection_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_screen;
layout(location = 2) in vec4 v_light_shadow_uv;
layout(location = 3) in vec3 v_reflect;

layout(location = 0) out vec4 out_color;

void main() {
  vec4 texel = texture(color_tex, v_uv);
  // What terms added after the base color scale by: premultiplied
  // draws have a base color already scaled by alpha, so those terms
  // must be too.
  float add_k = mix(1.0, pc.color.a * texel.a, pc.params.x);

  vec4 c = pc.color * texel;
  if (kColorize) {
    vec3 mask = texture(colorize_tex, v_uv).rgb;
    c *= (vec4(1.0 - mask.r) + pc.colorize[0] * mask.r)
         * (vec4(1.0 - mask.g) + pc.colorize[1] * mask.g)
         * (vec4(1.0 - mask.b) + pc.colorize[2] * mask.b);
  }

  // Lights and shadows: 0.5 in the buffer is neutral.
  if (kLightShadow) {
    vec4 ls = textureProj(light_shadow_tex, v_light_shadow_uv);
    if (pc.params.z != 0.0) {
      c = c * vec4(2.0 * ls.rgb, 1.0) + vec4((ls.rgb - 0.5) * add_k, 0.0);
    } else {
      c = c * (2.0 * ls) + (ls - 0.5);
    }
  }

  if (kReflect) {
    c += vec4(pc.reflect.rgb * texture(reflection_tex, v_reflect).rgb * add_k,
              0.0);
  }
  c += vec4(pc.add.rgb * add_k, 0.0);
  c -= vec4(textureProj(vignette_tex, v_screen).rgb * add_k, 0.0);
  out_color = c;
}
