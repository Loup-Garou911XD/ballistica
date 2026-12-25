// Released under the MIT License. See LICENSE for details.
//
// The material of what a ray hit, as object.frag has it (see
// object_material.glsl), its own reflection being its cube map's. Included,
// not compiled by itself, after ray_hit.glsl, object_material.glsl and
// reflect_payload.glsl and the includer's bindless textures and cubes (see
// ray_hit_data_vk.cc). lit_hit.glsl lights it.

// Where the ray hit the mesh's textures, and how much of them (as a
// share of their width) the ray's cone covers there.
struct HitTexCoord {
  vec2 uv;
  float footprint;
};

// `n` is the triangle's unit normal and `area` twice its area, in world
// space; the ray's cone is `width` wide here (world units).
HitTexCoord HitTextures(uint row, uint vertices[3], vec2 bary, vec3 n,
                        float area, float width, vec3 ray_dir) {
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
  float slant = max(abs(dot(n, ray_dir)), 0.05);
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

// Fills in `hit` (which has the ray's cone on the way in) for the hit `dist`
// along the ray in direction `ray_dir`, at `bary` on triangle `prim` of the
// instance with that row.
void HitMaterial(uint row, uint prim, vec2 bary, mat3 to_world, vec3 ray_dir,
                 float dist, inout ReflectPayload hit) {
  uint row_flags = instances[row].flags;
  // The cone, as the tracing shader passed it (see reflect_payload.glsl).
  float spread = hit.dist;
  float width = hit.color.x + spread * dist;

  uint vertices[3];
  vec3 p[3];
  for (uint c = 0u; c < 3u; c++) {
    vertices[c] = HitVertex(row, prim, c);
    p[c] = to_world * HitPosition(row, vertices[c]);
  }
  vec3 n = cross(p[1] - p[0], p[2] - p[0]);
  float area = max(length(n), 1e-12);
  n /= area;

  HitTexCoord at = HitTextures(row, vertices, bary, n, area, width, ray_dir);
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
    vec3 dir = reflect(ray_dir,
                       normalize(to_world
                                 * HitNormal(row, vertices, bary)));
    // A cube map's face spans a quarter turn; the cone widens by about
    // this angle.
    float size = float(textureSize(cubes[nonuniformEXT(cube_slot)], 0).x);
    float level = log2(max(size * spread / 1.5707963, 1.0));
    add += ObjectReflection(
        instances[row].reflect.rgb,
        textureLod(cubes[nonuniformEXT(cube_slot)], dir, level).rgb, add_k);
  }

  hit.color = c.rgb;
  hit.dist = dist;
  hit.add = add;
  hit.normal = dot(n, ray_dir) > 0.0 ? -n : n;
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
  hit.flags = flags;
}
