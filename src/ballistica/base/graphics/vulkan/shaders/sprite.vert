// Released under the MIT License. See LICENSE for details.
//
// Sprites (GL's ProgramSpriteGL): each vertex sits at its sprite's
// center and is pushed out to its corner by uv and size, in the
// camera's plane for camera-aligned sprites. Overlay sprites (drawn
// over the finished world at High quality and up) fade out behind
// what the camera buffer holds.

#version 450

// Keep in step with RendererVK::PushConstants::Sprite.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  mat4 cam_orient;
  // x: camera-aligned, y: overlay.
  vec4 params;
} pc;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in float in_size;
layout(location = 3) in vec4 in_color;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
layout(location = 2) out vec4 v_screen;

void main() {
  vec4 corner =
      vec4((in_uv.x - 0.5) * in_size, 0.0, (in_uv.y - 0.5) * in_size, 0.0);
  if (pc.params.x != 0.0) {
    corner = pc.cam_orient * corner;
  }
  gl_Position = pc.mvp * (vec4(in_position, 1.0) + corner);
  v_uv = in_uv;
  v_color = in_color * pc.color;
  v_screen = vec4((gl_Position.xy / gl_Position.w + vec2(1.0))
                      * (0.5 * gl_Position.w),
                  gl_Position.zw);
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
