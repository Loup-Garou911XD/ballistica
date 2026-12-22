// Released under the MIT License. See LICENSE for details.
//
// Reflection rays' closest hit: the hit surface's material, as
// object.frag has it (see object_material.glsl), its own reflection
// being its cube map's. Ray generation lights it (see
// ray_reflections_vk.cc and ray_hit.glsl).

#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require
#define RAY_HIT_SET 1
#include "ray_hit.glsl"
#include "object_material.glsl"
#include "reflect_payload.glsl"

// The bindless textures (see ray_hit_data_vk.cc).
layout(set = 2, binding = 0) uniform sampler2D textures[];
layout(set = 2, binding = 1) uniform samplerCube cubes[];

layout(location = 0) rayPayloadInEXT ReflectPayload payload;
hitAttributeEXT vec2 bary;

// Where the ray hit the mesh's textures, and how much of them (as a
// share of their width) the ray's cone covers there.
struct HitTexCoord {
  vec2 uv;
  float footprint;
};

// `n` is the triangle's unit normal and `area` twice its area, in world
// space; the ray's cone is `width` wide here (world units).
HitTexCoord HitTextures(uint row, uint vertices[3], vec3 n, float area,
                        float width) {
  if ((instances[row].flags & kInstanceHasUVs) == 0u) {
    // Nowhere in particular: the texture's average (its last level).
    return HitTexCoord(vec2(0.5), 1e9);
  }
  vec2 uv[3];
  for (uint c = 0u; c < 3u; c++) {
    uv[c] = HitVertexUV(row, vertices[c]);
  }
  vec3 k = HitWeights(bary);
  // Texture per world unit from the triangle's area in each (twice it,
  // both times); a slanted hit spreads the cone over more of it.
  vec2 e1 = uv[1] - uv[0];
  vec2 e2 = uv[2] - uv[0];
  float uv_area = abs(e1.x * e2.y - e1.y * e2.x);
  float slant = max(abs(dot(n, gl_WorldRayDirectionEXT)), 0.05);
  return HitTexCoord(k.x * uv[0] + k.y * uv[1] + k.z * uv[2],
                     width / slant * sqrt(uv_area / area));
}

// A texture there, at the mip level that fits the cone.
vec4 HitTexture(uint slot, HitTexCoord at) {
  vec2 size = vec2(textureSize(textures[nonuniformEXT(slot)], 0));
  float texels = at.footprint * sqrt(size.x * size.y);
  return textureLod(textures[nonuniformEXT(slot)], at.uv,
                    log2(max(texels, 1.0)));
}

void main() {
  uint row = uint(gl_InstanceCustomIndexEXT);
  uint prim = uint(gl_PrimitiveID);
  uint row_flags = instances[row].flags;
  // The cone, as ray generation passed it (see reflect_payload.glsl).
  float spread = payload.dist;
  float width = payload.color.x + spread * gl_HitTEXT;

  uint vertices[3];
  vec3 p[3];
  for (uint c = 0u; c < 3u; c++) {
    vertices[c] = HitVertex(row, prim, c);
    p[c] = mat3(gl_ObjectToWorldEXT) * HitPosition(row, vertices[c]);
  }
  vec3 n = cross(p[1] - p[0], p[2] - p[0]);
  float area = max(length(n), 1e-12);
  n /= area;

  HitTexCoord at = HitTextures(row, vertices, n, area, width);
  vec4 texel = HitTexture(instances[row].tex_color, at);
  // object.frag's facing factor (kFacingRatio, a debug shading) is left
  // out: rows don't say which draws have it.
  vec4 c = instances[row].color * texel;
  float add_k =
      ObjectAddScale(c.a, (row_flags & kInstancePremultiplied) != 0u ? 1.0
                                                                     : 0.0);
  uint mask_slot = instances[row].tex_colorize;
  if (mask_slot != 0u) {
    c = ObjectColorize(c, HitTexture(mask_slot, at).rgb,
                       instances[row].colorize_a, instances[row].colorize_b,
                       instances[row].colorize_c);
  }
  vec3 add = instances[row].add.rgb * add_k;
  uint cube_slot = instances[row].tex_cube;
  if (cube_slot != 0u) {
    // Rays don't bounce again; the hit reflects its cube map, as it does
    // with reflections off.
    vec3 dir = reflect(gl_WorldRayDirectionEXT,
                       normalize(mat3(gl_ObjectToWorldEXT)
                                 * HitNormal(row, prim, bary)));
    // A cube map's face spans a quarter turn; the cone widens by about
    // this angle.
    float size = float(textureSize(cubes[nonuniformEXT(cube_slot)], 0).x);
    float level = log2(max(size * spread / 1.5707963, 1.0));
    add += ObjectReflection(
        instances[row].reflect.rgb,
        textureLod(cubes[nonuniformEXT(cube_slot)], dir, level).rgb, add_k);
  }

  payload.color = c.rgb;
  payload.dist = gl_HitTEXT;
  payload.add = add;
  payload.instance = row;
  payload.normal = dot(n, gl_WorldRayDirectionEXT) > 0.0 ? -n : n;
  uint flags = 0u;
  if ((row_flags & kInstanceMoving) != 0u) {
    flags |= kReflectHitMoving;
  }
  if ((row_flags & kInstanceLightShadow) != 0u) {
    flags |= kReflectHitLightShadow;
  }
  if ((row_flags & kInstanceObjectLight) != 0u) {
    flags |= kReflectHitObjectLight;
  }
  payload.flags = flags;
}
