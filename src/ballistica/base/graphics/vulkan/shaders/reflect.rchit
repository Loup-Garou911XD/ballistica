// Released under the MIT License. See LICENSE for details.
//
// Closest hit: the hit surface's material (see hit_material.glsl). Ray
// generation lights it (see lit_hit.glsl).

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

#include "hit_material.glsl"

void main() {
  HitMaterial(uint(gl_InstanceCustomIndexEXT), uint(gl_PrimitiveID), bary,
              mat3(gl_ObjectToWorldEXT), gl_WorldRayDirectionEXT, gl_HitTEXT,
              payload);
}
