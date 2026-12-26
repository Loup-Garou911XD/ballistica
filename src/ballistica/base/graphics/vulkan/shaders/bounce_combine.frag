// Released under the MIT License. See LICENSE for details.
//
// Scales bounced light up to the camera target, along its surfaces, and
// puts it into the target's color (see ray_bounce_vk.cc): adds rgb to
// what's left of it after dimming it by a. What ray traced shadow and
// occlusion took away gets part of it back; what's lit turns toward the
// bounced light's hue.

#version 460
#extension GL_GOOGLE_include_directive : require
#include "reflect_surface.glsl"
#include "bounce_common.glsl"

layout(location = 0) out vec4 out_color;

float Luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// The same from the nearest of the half-size pixels around `pixel` that's
// much the same: for something small, or an edge.
vec4 NearestBounce(vec2 pixel, float dist, vec3 n, ivec2 last) {
  float best = 0.05 * dist;
  vec4 result = vec4(0.0);
  ivec2 middle = ivec2(round(pixel));
  for (int y = -1; y <= 1; y++) {
    for (int x = -1; x <= 1; x++) {
      ivec2 q = clamp(middle + ivec2(x, y), ivec2(0), last);
      // (A tile that didn't get smoothed has old pixels, and no light.)
      if (texelFetch(active_tex, q / kTile, 0).x == 0u) {
        continue;
      }
      uint tap = texelFetch(geometry_tex, q, 0).x;
      float off = abs(BounceDistance(tap) - dist);
      if (off < best && dot(BounceNormal(tap), n) >= 0.5) {
        best = off;
        result = texelFetch(blur_a_tex, q, 0);
      }
    }
  }
  return result;
}

// Whether the pixel and the half-size ones around it (`q`, with geometry
// `around`) are on one surface that's flat or nearly: then filtering them
// gives as good as the same light as weighing each. Goes by the depth
// buffer, and spares reading the recorded surface. Kept cheap, as it runs
// for nearly every pixel with light.
bool OnePlane(ivec2 p, ivec2 q[4], uvec4 around, ivec2 size) {
  vec4 dist;
  vec4 nx;
  vec4 ny;
  for (int i = 0; i < 4; i++) {
    dist[i] = BounceDistance(around[i]);
    vec4 n = unpackUnorm4x8(around[i]);
    nx[i] = n.z;
    ny[i] = n.w;
  }
  vec4 turn = max(abs(nx - nx.x), abs(ny - ny.x));
  // (About 10 degrees. Normals either side of where the encoding wraps come
  // out far apart, which is safe.)
  if (any(equal(dist, vec4(0.0))) || any(greaterThan(turn, vec4(0.08)))) {
    return false;
  }
  vec3 normal = BounceNormal(around.x);
  // How far along the normal PixelRay gets (see BouncePlane).
  vec3 ray = vec3(dot(pc.ray_corner.xyz, normal), dot(pc.ray_dx.xyz, normal),
                  dot(pc.ray_dy.xyz, normal));
  vec4 at;
  for (int i = 0; i < 4; i++) {
    ivec2 t = BouncePixel(q[i], size);
    vec3 r = PixelRay(t);
    at[i] = dist[i] * dot(ray, vec3(1.0, t)) * inversesqrt(dot(r, r));
  }
  float along = dot(ray, vec3(1.0, p));
  float most = 0.3 * 0.02 * dist.x;
  for (int i = 0; i < SAMPLES; i++) {
    float z = 2.0 * (FETCH(depth_tex, p, i).r - pc.params.x) / pc.params.y - 1.0;
    vec4 off = abs(at - along / (z * pc.ray_dx.w + pc.ray_dy.w));
    // (Written so NaNs fail.)
    if (!all(lessThan(off, vec4(most)))) {
      return false;
    }
  }
  return true;
}

// The bounced light from the pixel's recorded surface: for edges and small
// things. `s` is the sample that shows it. False if there's none.
bool BounceBySurface(ivec2 p, vec2 pixel, ivec2 last, ivec2 q[4],
                     uvec4 around, float near[4], out vec4 bounce,
                     out float share, out int s) {
  vec4 surface;
  if (!FindSurface(p, s, surface)) {
    return false;
  }
  vec3 n = SurfaceNormal(surface);
  BouncePlane plane = PlaneThrough(p, surface.w, n);
  vec4 sum = vec4(0.0);
  float total = 0.0;
  for (int i = 0; i < 4; i++) {
    float w = near[i] * SameSurface(plane, q[i], around[i], TARGET_SIZE);
    sum += w * texelFetch(blur_a_tex, q[i], 0);
    total += w;
  }
  bounce = total > 0.01 ? sum / total
                        : NearestBounce(pixel, surface.w, n, last);
  share = 1.0;
#ifdef MULTISAMPLE
  // Every sample of the pixel gets the same, so on outlines it's the share
  // of them that show this surface (see reflect.comp).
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
  return true;
}

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  bool debug = (int(pc.reach.z) & kBounceDebug) != 0;
  // The half-size pixels around this one, weighed by how near they are.
  ivec2 half_size = textureSize(geometry_tex, 0);
  ivec2 size = TARGET_SIZE;
  vec2 pixel = 0.5 * vec2(p - BounceOffset());
  ivec2 corner = ivec2(floor(pixel));
  // (A little of each, or a pixel right on one couldn't use the others.)
  vec2 f = (pixel - vec2(corner) + 0.05) / 1.1;
  // Open ground has no bounced light anywhere near: done early. (Nothing
  // next to a tile that didn't get smoothed has any.)
  ivec2 last = half_size - 1;
  ivec2 low = clamp(corner, ivec2(0), last) / kTile;
  ivec2 high = clamp(corner + 1, ivec2(0), last) / kTile;
  uint smoothed = texelFetch(active_tex, low, 0).x
                  & texelFetch(active_tex, high, 0).x
                  & texelFetch(active_tex, ivec2(high.x, low.y), 0).x
                  & texelFetch(active_tex, ivec2(low.x, high.y), 0).x;
  vec4 bounce = vec4(0.0);
  if (smoothed != 0u) {
    bounce =
        textureLod(blur_a_tex, (vec2(corner) + 0.5 + f) / vec2(half_size), 0.0);
  }
  if (bounce.a == 0.0) {
    if (!debug) {
      discard;
    }
    out_color = vec4(0.0, 0.0, 0.0, 1.0);
    return;
  }
  // (Texel order in a gather: 01, 11, 10, 00.)
  uvec4 around =
      textureGather(geometry_tex, (vec2(corner) + 1.0) / vec2(half_size)).wzxy;
  ivec2 q[4];
  for (int i = 0; i < 4; i++) {
    q[i] = clamp(corner + ivec2(i & 1, i >> 1), ivec2(0), last);
  }
  float share = 1.0;
  int s = 0;
  if (!OnePlane(p, q, around, size)) {
    float near[4];
    for (int i = 0; i < 4; i++) {
      vec2 w2 = mix(1.0 - f, f, vec2(i & 1, i >> 1));
      near[i] = w2.x * w2.y;
    }
    if (!BounceBySurface(p, pixel, last, q, around, near, bounce, share, s)) {
      if (!debug) {
        discard;
      }
      bounce = vec4(0.0);
    }
  }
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
  out_color = share * vec4(fill + lit * (m - keep), 1.0 - keep);
}
