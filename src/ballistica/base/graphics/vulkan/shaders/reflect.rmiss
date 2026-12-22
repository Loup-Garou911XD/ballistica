// Released under the MIT License. See LICENSE for details.
//
// Reflection rays that hit nothing: ray generation shades them with
// the pixel's cube map (see reflect.rgen).

#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require
#include "reflect_payload.glsl"

layout(location = 0) rayPayloadInEXT ReflectPayload payload;

void main() {
  payload.dist = -1.0;
  payload.flags = 0u;
}
