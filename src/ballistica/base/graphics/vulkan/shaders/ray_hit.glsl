// Released under the MIT License. See LICENSE for details.
//
// What a ray hit: the ray scene's instance table rows and readers for
// the hit triangle's vertices (see ray_hit_data_vk.cc). Included, not
// compiled by itself; include it before anything but #version and
// #extension lines. The including shader declares the table itself,
// e.g. `layout(std430, set = 6, binding = 1) readonly buffer
// RayInstances { Instance instances[]; };`, indexed by the hit's
// instance custom index.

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

// Mesh data as 32-bit words. Our vertex fields and buffer sizes are
// whole words, so 16-bit values get read with the word holding them.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer
    RayWords {
  uint w[];
};

// The triangle's vertex `corner` (0-2).
uint HitVertex(Instance inst, uint prim, uint corner) {
  uint i = prim * 3u + corner;
  RayWords words = RayWords(inst.indices);
  if (inst.index_size == 4u) {
    return words.w[i];
  }
  uint word = words.w[i >> 1];
  return (i & 1u) != 0u ? word >> 16 : word & 0xFFFFu;
}

// Barycentric weights for the three corners from the hit's two.
vec3 HitWeights(vec2 bary) {
  return vec3(1.0 - bary.x - bary.y, bary.x, bary.y);
}

vec3 HitPosition(Instance inst, uint vertex) {
  uint at = vertex * inst.position_stride / 4u;
  RayWords words = RayWords(inst.positions);
  return vec3(uintBitsToFloat(words.w[at]), uintBitsToFloat(words.w[at + 1u]),
              uintBitsToFloat(words.w[at + 2u]));
}

// The hit's texture coordinates (normalized uint16 pairs, as the
// vertex input reads them); 0 for meshes without.
vec2 HitUV(Instance inst, uint prim, vec2 bary) {
  if ((inst.flags & kInstanceHasUVs) == 0u) {
    return vec2(0.0);
  }
  RayWords words = RayWords(inst.uvs);
  vec3 k = HitWeights(bary);
  vec2 uv = vec2(0.0);
  for (uint c = 0u; c < 3u; c++) {
    uint v = HitVertex(inst, prim, c);
    uint word = words.w[(v * inst.uv_stride + inst.uv_offset) / 4u];
    uv += k[c] * (vec2(word & 0xFFFFu, word >> 16) / 65535.0);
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
vec3 HitNormal(Instance inst, uint prim, vec2 bary) {
  uint v0 = HitVertex(inst, prim, 0u);
  uint v1 = HitVertex(inst, prim, 1u);
  uint v2 = HitVertex(inst, prim, 2u);
  if ((inst.flags & kInstanceHasNormals) == 0u) {
    vec3 p0 = HitPosition(inst, v0);
    return normalize(
        cross(HitPosition(inst, v1) - p0, HitPosition(inst, v2) - p0));
  }
  RayWords words = RayWords(inst.positions);
  vec3 k = HitWeights(bary);
  uint verts[3] = uint[3](v0, v1, v2);
  vec3 n = vec3(0.0);
  for (uint c = 0u; c < 3u; c++) {
    uint at = (verts[c] * inst.position_stride + inst.normal_offset) / 4u;
    uint xy = words.w[at];
    uint z = words.w[at + 1u];
    vec3 vn = vec3(Low16(xy), High16(xy), Low16(z)) / 32767.0;
    n += k[c] * max(vn, vec3(-1.0));
  }
  return normalize(n);
}
