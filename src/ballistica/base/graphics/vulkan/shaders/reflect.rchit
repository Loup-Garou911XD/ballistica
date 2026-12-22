// Released under the MIT License. See LICENSE for details.
//
// Reflection rays' closest hit. For now a stub that reports a miss, so
// every pixel shows its cube map; hit shading comes later (see
// ray_reflections_vk.cc).

#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require
#include "reflect_payload.glsl"

layout(location = 0) rayPayloadInEXT ReflectPayload payload;

void main() {
  payload.color = vec3(0.0);
  payload.dist = -1.0;
  payload.instance = uint(gl_InstanceCustomIndexEXT);
  payload.flags = 0u;
}
