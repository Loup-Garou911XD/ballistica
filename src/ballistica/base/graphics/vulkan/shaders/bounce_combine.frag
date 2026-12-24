// Released under the MIT License. See LICENSE for details.
//
// Scales bounced light up to the camera target, along its surfaces, and
// puts it into the target's color (see ray_bounce_vk.cc): adds rgb to
// what's left of it after dimming it by a. What ray traced shadow and
// occlusion took away gets part of it back; what's lit turns toward the
// bounced light's hue.

#version 460
#extension GL_GOOGLE_include_directive : require
#define BOUNCE_ACCESS readonly
#include "reflect_surface.glsl"
#include "bounce_common.glsl"

layout(location = 0) out vec4 out_color;

float Luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// The bounced light at a point `at` from the camera facing `n`, from the
// half-size pixels around it that show the same surface.
vec4 BounceAt(ivec2 p, vec3 at, vec3 n) {
  ivec2 size = TARGET_SIZE;
  ivec2 last = imageSize(info_out) - 1;
  vec2 pixel = 0.5 * vec2(p - BounceOffset());
  ivec2 corner = ivec2(floor(pixel));
  vec2 f = pixel - vec2(corner);
  vec4 sum = vec4(0.0);
  float total = 0.0;
  for (int i = 0; i < 4; i++) {
    ivec2 d = ivec2(i & 1, i >> 1);
    ivec2 q = clamp(corner + d, ivec2(0), last);
    BounceInfo tap = UnpackBounceInfo(imageLoad(info_out, q));
    if (tap.dist == 0.0) {
      continue;
    }
    // (A little of each, or a pixel right on one couldn't use the others.)
    vec2 w2 = mix(1.0 - f, f, vec2(d)) + 0.05;
    vec3 to = tap.dist * PixelDirection(BouncePixel(q, size));
    float w = w2.x * w2.y * SameSurface(at, n, to, tap.normal);
    sum += w * imageLoad(blur_a, q);
    total += w;
  }
  if (total > 0.01) {
    return sum / total;
  }
  // Something small, or an edge: the nearest one that's much the same.
  float best = 0.05 * length(at);
  vec4 result = vec4(0.0);
  ivec2 middle = ivec2(round(pixel));
  for (int y = -1; y <= 1; y++) {
    for (int x = -1; x <= 1; x++) {
      ivec2 q = clamp(middle + ivec2(x, y), ivec2(0), last);
      BounceInfo tap = UnpackBounceInfo(imageLoad(info_out, q));
      float off = abs(tap.dist - length(at));
      if (off < best && dot(tap.normal, n) >= 0.5) {
        best = off;
        result = imageLoad(blur_a, q);
      }
    }
  }
  return result;
}

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  bool debug = (int(pc.reach.z) & kBounceDebug) != 0;
  // Open ground has no bounced light anywhere near: done early.
  ivec2 corner = (p - BounceOffset()) >> 1;
  ivec2 last = imageSize(info_out) - 1;
  float any_light = 0.0;
  for (int i = 0; i < 4; i++) {
    any_light +=
        imageLoad(blur_a, clamp(corner + ivec2(i & 1, i >> 1), ivec2(0), last))
            .a;
  }
  if (any_light == 0.0 && !debug) {
    discard;
  }
  vec3 dir = PixelDirection(p);
  int s;
  vec4 surface;
  if (!FindSurface(p, s, surface)) {
    if (!debug) {
      discard;
    }
    out_color = vec4(0.0, 0.0, 0.0, 1.0);
    return;
  }
  vec3 n = SurfaceNormal(surface);
  vec4 bounce = BounceAt(p, dir * surface.w, n);
  if (debug) {
    out_color = vec4(bounce.rgb, 1.0);
    return;
  }

  // The color before ray traced shadow and occlusion, and what they
  // multiplied it by.
  vec4 material = FETCH(material_tex, p, s);
  vec3 c = material.rgb;
  float k = material.a;
  float strength = pc.params.w;
  // (However strong, a filled shadow stays no brighter than the surface
  // without one.)
  vec3 fill = (1.0 - k) * c * min(strength * bounce.rgb, vec3(1.0));
  vec3 lit = k * c;
  // The bounced light's hue, held off pure colors so dark channels don't
  // blow up, at the luminance the color has.
  float most = max(bounce.r, max(bounce.g, bounce.b));
  vec3 hue = mix(vec3(1.0), bounce.rgb / max(most, 1e-3), 0.75);
  vec3 turned = hue * (Luminance(lit) / max(Luminance(lit * hue), 1e-4));
  // Little of it on dark colors: a hue hardly shows there, and tinting dims
  // the shine that may be all there is to see.
  float tint =
      min(strength * bounce.a, 1.0) * smoothstep(0.0, 0.1, Luminance(lit));
  vec3 m = mix(vec3(1.0), min(turned, vec3(2.0)), tint);
  // Blended this way, the lit color gets multiplied by m. (What the draw
  // added on top isn't recorded, and dims by `keep`.)
  float keep = min(1.0, min(m.r, min(m.g, m.b)));
  float share = 1.0;
#ifdef MULTISAMPLE
  // Every sample of the pixel gets the same, so on outlines it's the share
  // of them that show this surface (see reflect.rgen).
  int same = 1;
  for (int i = s + 1; i < SAMPLES; i++) {
    vec4 other = FETCH(surface_tex, p, i);
    if (abs(other.w - surface.w) <= 0.04 * surface.w + 0.02
        && dot(SurfaceNormal(other), n) >= 0.9) {
      same++;
    }
  }
  share = float(same) / float(SAMPLES);
#endif
  out_color = share * vec4(fill + lit * (m - keep), 1.0 - keep);
}
