// Released under the MIT License. See LICENSE for details.
//
// One step of the camera-buffer blur chain (GL's ProgramBlurGL): eight
// taps around each pixel of the source.

#version 450

// Keep in step with RendererVK::PushConstants::Blur.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  // xy: tap spacing in uv.
  vec4 pixel_size;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;

layout(location = 0) out vec4 v_uv12;
layout(location = 1) out vec4 v_uv34;
layout(location = 2) out vec4 v_uv56;
layout(location = 3) out vec4 v_uv78;

void main() {
  vec2 p = pc.pixel_size.xy;
  v_uv12 = vec4(in_uv + vec2(-0.5, 0.0) * p, in_uv + vec2(-1.5, 0.0) * p);
  v_uv34 = vec4(in_uv + vec2(0.5, 0.0) * p, in_uv + vec2(1.5, 0.0) * p);
  v_uv56 = vec4(in_uv + vec2(-0.5, 1.0) * p, in_uv + vec2(0.5, 1.0) * p);
  v_uv78 = vec4(in_uv + vec2(-0.5, -1.0) * p, in_uv + vec2(0.5, -1.0) * p);
  gl_Position = pc.mvp * vec4(in_position, 1.0);
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
