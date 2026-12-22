// Released under the MIT License. See LICENSE for details.
//
// What a ray hit: the ray scene's instance table rows and readers for
// the hit triangle's vertices (see ray_hit_data_vk.cc). Included, not
// compiled by itself; include it before anything but #version and
// #extension lines, with RAY_HIT_SET defined as the set the ray scene is
// bound to. The readers take the hit's row (its instance custom index)
// and load just the fields they use.

#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require

// Keep in step with RendererVK::RayInstanceGPU (160 bytes).
struct Instance {
  // Buffer device addresses (low, high). uvs equals positions for
  // interleaved layouts.
  uvec2 positions;
  uvec2 uvs;
  uvec2 indices;
  // Bytes per vertex; normal_offset and uv_offset are byte offsets
  // within a vertex. Positions (float3) start each vertex.
  uint position_stride;
  uint normal_offset;
  uint uv_stride;
  uint uv_offset;
  // 2 or 4.
  uint index_size;
  // 0 object, 1 simple, 2 other.
  uint program;
  // kInstance* bits below.
  uint flags;
  // Bindless slots (0 is white): 2D color and colorize mask, and cube
  // map.
  uint tex_color;
  uint tex_colorize;
  uint tex_cube;
  // As the object shader's push constants have them: color times the
  // view's tint, reflect with tint and ambient.
  vec4 color;
  vec4 add;
  vec4 colorize_a;
  vec4 colorize_b;
  vec4 colorize_c;
  vec4 reflect;
};

const uint kInstanceMoving = 1u;
const uint kInstancePremultiplied = 2u;
const uint kInstanceLightShadow = 4u;
const uint kInstanceHasNormals = 8u;
const uint kInstanceHasUVs = 16u;
const uint kInstanceObjectLight = 32u;

// The scene's instance table, by instance custom index.
layout(std430, set = RAY_HIT_SET, binding = 1) readonly buffer RayInstances {
  Instance instances[];
};

// Mesh data as 32-bit words. Our vertex fields and buffer sizes are
// whole words, so 16-bit values get read with the word holding them.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer
    RayWords {
  uint w[];
};

// The triangle's vertex `corner` (0-2).
uint HitVertex(uint row, uint prim, uint corner) {
  uint i = prim * 3u + corner;
  RayWords words = RayWords(instances[row].indices);
  if (instances[row].index_size == 4u) {
    return words.w[i];
  }
  uint word = words.w[i >> 1];
  return (i & 1u) != 0u ? word >> 16 : word & 0xFFFFu;
}

// Barycentric weights for the three corners from the hit's two.
vec3 HitWeights(vec2 bary) {
  return vec3(1.0 - bary.x - bary.y, bary.x, bary.y);
}

vec3 HitPosition(uint row, uint vertex) {
  uint at = vertex * instances[row].position_stride / 4u;
  RayWords words = RayWords(instances[row].positions);
  return vec3(uintBitsToFloat(words.w[at]), uintBitsToFloat(words.w[at + 1u]),
              uintBitsToFloat(words.w[at + 2u]));
}

// A vertex's texture coordinates (a normalized uint16 pair, as the
// vertex input reads it); only for meshes with kInstanceHasUVs.
vec2 HitVertexUV(uint row, uint vertex) {
  RayWords words = RayWords(instances[row].uvs);
  uint word = words.w[(vertex * instances[row].uv_stride
                       + instances[row].uv_offset)
                      / 4u];
  return vec2(word & 0xFFFFu, word >> 16) / 65535.0;
}

// The hit's texture coordinates; 0 for meshes without.
vec2 HitUV(uint row, uint prim, vec2 bary) {
  if ((instances[row].flags & kInstanceHasUVs) == 0u) {
    return vec2(0.0);
  }
  vec3 k = HitWeights(bary);
  vec2 uv = vec2(0.0);
  for (uint c = 0u; c < 3u; c++) {
    uv += k[c] * HitVertexUV(row, HitVertex(row, prim, c));
  }
  return uv;
}

// Sign-extends a word's 16-bit halves.
int Low16(uint word) { return int(word << 16) >> 16; }
int High16(uint word) { return int(word) >> 16; }

// The hit's normal in object space (multiply by the instance's
// object-to-world matrix for world space), normalized: interpolated
// from the vertices' normalized int16 normals, or the triangle's own
// normal for meshes without (pointing whichever way its winding says).
vec3 HitNormal(uint row, uint prim, vec2 bary) {
  uint v0 = HitVertex(row, prim, 0u);
  uint v1 = HitVertex(row, prim, 1u);
  uint v2 = HitVertex(row, prim, 2u);
  if ((instances[row].flags & kInstanceHasNormals) == 0u) {
    vec3 p0 = HitPosition(row, v0);
    return normalize(
        cross(HitPosition(row, v1) - p0, HitPosition(row, v2) - p0));
  }
  RayWords words = RayWords(instances[row].positions);
  vec3 k = HitWeights(bary);
  uint verts[3] = uint[3](v0, v1, v2);
  vec3 n = vec3(0.0);
  for (uint c = 0u; c < 3u; c++) {
    uint at = (verts[c] * instances[row].position_stride
               + instances[row].normal_offset)
              / 4u;
    uint xy = words.w[at];
    uint z = words.w[at + 1u];
    vec3 vn = vec3(Low16(xy), High16(xy), Low16(z)) / 32767.0;
    n += k[c] * max(vn, vec3(-1.0));
  }
  return normalize(n);
}
