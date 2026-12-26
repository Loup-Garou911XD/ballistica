// Released under the MIT License. See LICENSE for details.
//
// Rays that hit nothing: tells ray generation so.

#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require
#include "reflect_payload.glsl"

layout(location = 0) rayPayloadInEXT ReflectPayload payload;

void main() {
  payload.dist = -1.0;
  payload.flags = 0u;
}
