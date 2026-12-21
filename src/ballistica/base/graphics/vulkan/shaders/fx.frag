// Released under the MIT License. See LICENSE for details.
//
// Textured, modulated fragments with the effects GL's ProgramSimpleGL
// builds separate programs for: flatness, drop shadow, text glow, glow
// and uv2 fade. Modes are uniform branches; flatness 0 and a white uv2
// mask (bound when a draw has none) leave the color untouched.

#version 450

// Keep in step with RendererVK::PushConstants::Fx.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  // x, y: offset (texture space); w: density.
  vec4 shadow_params;
  // rgb: color; a: spread (extra mip bias).
  vec4 shadow_color;
  // x: flatness; y: texture premultiplied; z: text glow strength;
  // w: premultiplied blending (uv2 fade).
  vec4 misc;
  // x: glow amount; y: glow blur (mip bias).
  vec4 glow;
  // 1 or 0 for: shadow, text glow, glow, uv2 fade.
  vec4 mode;
} pc;

// Set per pipeline (RendererVK::kFxMaskUV2).
layout(constant_id = 0) const bool kMaskUV2 = true;

layout(set = 0, binding = 0) uniform sampler2D color_tex;
layout(set = 1, binding = 0) uniform sampler2D mask_uv2_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_uv2;
layout(location = 2) in vec2 v_shadow_uv[3];

layout(location = 0) out vec4 out_color;

void main() {
  float mask_uv2 = kMaskUV2 ? texture(mask_uv2_tex, v_uv2).a : 1.0;

  // Glow: a blurred, premultiplied, additive copy (alpha 0).
  if (pc.mode.z != 0.0) {
    vec4 c = texture(color_tex, v_uv, pc.glow.y);
    out_color = vec4(pc.color.rgb * c.rgb * c.a * pc.glow.x, 0.0) * mask_uv2;
    return;
  }

  // Flatness pushes the texture toward flat white (toward its alpha for
  // premultiplied textures, which is the same thing unpremultiplied).
  vec4 raw = texture(color_tex, v_uv);
  vec3 flat_target = mix(vec3(1.0), vec3(raw.a), pc.misc.y);
  vec4 c = pc.color * vec4(mix(raw.rgb, flat_target, pc.misc.x), raw.a);

  // Fade out toward the quad's edges along uv2; premultiplied blending
  // scales the whole color, straight blending just alpha.
  if (pc.mode.w != 0.0) {
    vec2 amount = smoothstep(0.0, 1.0, v_uv2);
    float fade = 1.0 - amount.x * amount.y;
    c *= mix(vec4(1.0, 1.0, 1.0, fade), vec4(fade), pc.misc.w);
  }

  // Text glow: drawn in place of the glyph, a blur of its alpha from
  // four diagonal samples (see ProgramSimpleGL for the full story).
  if (pc.mode.y != 0.0) {
    float strength = pc.misc.z;
    vec2 offs = 0.25 * strength * pc.shadow_params.xy;
    vec2 offs2 = vec2(offs.x, -offs.y);
    vec2 offs_px = abs(offs) / max(fwidth(v_uv), vec2(0.000001));
    float bias = max(0.0, log2(2.0 * max(offs_px.x, offs_px.y)));
    float blur = 0.25
                 * (texture(color_tex, v_uv + offs, bias).a
                    + texture(color_tex, v_uv - offs, bias).a
                    + texture(color_tex, v_uv + offs2, bias).a
                    + texture(color_tex, v_uv - offs2, bias).a);
    float a = min(blur * (1.0 + strength), 1.0) * mask_uv2;
    float white = min(clamp((blur - 0.7) / 0.2, 0.0, 1.0) * strength, 1.0);
    vec3 rgb = mix(pc.color.rgb,
                   mix(vec3(1.0), vec3(pc.color.a), pc.misc.y), white);
    c = vec4(rgb * mix(1.0, a, pc.misc.y), a * pc.color.a);
  }

  // Drop shadow composited under the glyph; straight-alpha results are
  // composited premultiplied and converted back.
  if (pc.mode.x != 0.0) {
    float spread = pc.shadow_color.a;
    float shadow_a = (texture(color_tex, v_shadow_uv[0], spread).a
                      + texture(color_tex, v_shadow_uv[1], 1.0 + spread).a
                      + texture(color_tex, v_shadow_uv[2], 2.0 + spread).a)
                     * pc.shadow_params.w * mask_uv2;
    vec4 shadow = vec4(pc.shadow_color.rgb * shadow_a, shadow_a);
    vec4 composite = vec4(c.rgb * c.a, c.a) + (1.0 - c.a) * shadow;
    vec4 straight = vec4(composite.rgb / max(0.001, composite.a), composite.a);
    vec4 premult = c + (1.0 - c.a) * shadow;
    c = mix(straight, premult, pc.misc.y);
  }
  out_color = c;
}
