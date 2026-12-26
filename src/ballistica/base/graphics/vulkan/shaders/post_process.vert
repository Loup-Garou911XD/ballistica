// Released under the MIT License. See LICENSE for details.
//
// GL's ProgramPostProcessGL: the blit shapes that carry the camera
// buffer to its destination, applying depth of field and, for the
// distort and eyes variants, lens distortion and sharper eyes.

#version 450

// Keep in step with RendererVK::PushConstants::PostProcess.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  // Depth-buffer values: blur below x, sharp from y to z, blur above w.
  vec4 dof;
  // x: distortion amount, y: higher quality, z: eyes.
  vec4 params;
  // x: depth at the near end of the world's depth range, y: its span.
  vec4 eye_depth;
  mat4 model_view;
} pc;

layout(location = 0) in vec3 in_position;
// Normals (for distortion); layouts without them feed position here.
layout(location = 2) in vec3 in_normal;

layout(location = 0) out vec4 v_screen;
layout(location = 1) out float v_calced_depth;

// Screen-space coordinates for textureProj from a clip-space position.
vec4 ScreenCoord(vec4 p) {
  return vec4((p.xy / p.w + vec2(1.0)) * (0.5 * p.w), p.zw);
}

void main() {
  vec4 position = vec4(in_position, 1.0);
  gl_Position = pc.mvp * position;
  if (pc.params.x != 0.0) {
    float eye_dot =
        abs(normalize(pc.model_view * vec4(in_normal, 0.0))).z;
    v_screen = ScreenCoord(
        pc.mvp * (position - eye_dot * pc.params.x * vec4(in_normal, 0.0)));
  } else {
    v_screen = ScreenCoord(gl_Position);
  }
  v_calced_depth =
      pc.eye_depth.x
      + pc.eye_depth.y * (0.5 * (gl_Position.z / gl_Position.w) + 0.5);
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
