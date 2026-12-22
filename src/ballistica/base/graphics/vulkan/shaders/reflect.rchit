// Released under the MIT License. See LICENSE for details.
//
// Reflection rays' closest hit: the hit surface's texture times its
// color (see ray_reflections_vk.cc and ray_hit.glsl).

#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require
#define RAY_HIT_SET 1
#include "ray_hit.glsl"
#include "reflect_payload.glsl"

// The bindless textures (see ray_hit_data_vk.cc).
layout(set = 2, binding = 0) uniform sampler2D textures[];

layout(location = 0) rayPayloadInEXT ReflectPayload payload;
hitAttributeEXT vec2 bary;

// The hit surface's color texture where the ray hit, at the mip level
// that fits the ray's cone, which is `width` wide here (world units).
vec4 HitTexture(uint row, float width) {
  uint slot = instances[row].tex_color;
  if ((instances[row].flags & kInstanceHasUVs) == 0u) {
    // Nowhere in particular: the texture's average (its last level).
    return textureLod(textures[nonuniformEXT(slot)], vec2(0.5), 100.0);
  }
  uint prim = uint(gl_PrimitiveID);
  vec2 uv[3];
  vec3 p[3];
  for (uint c = 0u; c < 3u; c++) {
    uint vertex = HitVertex(row, prim, c);
    uv[c] = HitVertexUV(row, vertex);
    p[c] = mat3(gl_ObjectToWorldEXT) * HitPosition(row, vertex);
  }
  vec3 k = HitWeights(bary);

  // Texels per world unit from the triangle's area in each (twice it,
  // both times); a slanted hit spreads the cone over more of them.
  vec2 size = vec2(textureSize(textures[nonuniformEXT(slot)], 0));
  vec2 t1 = (uv[1] - uv[0]) * size;
  vec2 t2 = (uv[2] - uv[0]) * size;
  vec3 n = cross(p[1] - p[0], p[2] - p[0]);
  float area = max(length(n), 1e-12);
  float texel_area = abs(t1.x * t2.y - t1.y * t2.x);
  float slant = max(abs(dot(n / area, gl_WorldRayDirectionEXT)), 0.05);
  float texels = width / slant * sqrt(texel_area / area);
  return textureLod(textures[nonuniformEXT(slot)],
                    k.x * uv[0] + k.y * uv[1] + k.z * uv[2],
                    log2(max(texels, 1.0)));
}

void main() {
  uint row = uint(gl_InstanceCustomIndexEXT);
  // The cone, as ray generation passed it (see reflect_payload.glsl).
  float width = payload.color.x + payload.dist * gl_HitTEXT;
  payload.color = instances[row].color.rgb * HitTexture(row, width).rgb;
  payload.dist = gl_HitTEXT;
  payload.instance = row;
  payload.flags = (instances[row].flags & kInstanceMoving) != 0u
                      ? kReflectHitMoving
                      : 0u;
}
