// Released under the MIT License. See LICENSE for details.
//
// Object shader used by the Vulkan renderer; the counterpart of GL's
// ProgramObjectGL. One program covers every object shading type:
// features a draw doesn't use get neutral inputs (see
// RendererVK::ReadShading_).

#version 450

// Keep in step with RendererVK::PushConstants.
layout(push_constant) uniform PushConstants {
  mat4 mvp;
  vec4 color;
  // Identity for meshes already in world space.
  mat4 model_world;
  vec4 add;
  vec4 colorize[3];
  vec4 params;
  vec4 reflect;
} pc;

// Keep in step with RendererVK::FrameUniforms.
layout(set = 5, binding = 0) uniform FrameUniforms {
  mat4 light_shadow_projection;
  vec4 cam_pos;
  vec4 sun_dir;
  vec4 ray_params;
  mat4 prev_view_proj;
  vec4 prev_cam_pos;
  vec4 history;
  vec4 history_size;
  vec4 lights;
} frame;

// See RendererVK::kObjectFacingRatio.
layout(constant_id = 5) const bool kFacingRatio = false;

layout(location = 0) in vec3 in_position;
layout(location = 1) in vec2 in_uv;
// Layouts without normals feed position here; only reflections read it.
layout(location = 2) in vec3 in_normal;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_screen;
layout(location = 2) out vec4 v_light_shadow_uv;
layout(location = 3) out vec3 v_reflect;
// How squarely the face points at the camera, flat across each face.
layout(location = 5) flat out float v_facing;
#ifdef RAY_QUERY
// World position, where rays start.
layout(location = 4) out vec3 v_world;
#endif

// The depth prepass draws objects with simple.vert, and the draws after it
// have to land on exactly the same depths.
invariant gl_Position;

void main() {
  vec4 position = vec4(in_position, 1.0);
  v_uv = in_uv;
  gl_Position = pc.mvp * position;
  // Projective screen coords in [0, w], for the vignette lookup.
  v_screen = vec4(0.5 * (gl_Position.xy + gl_Position.w), gl_Position.zw);
  vec4 world = pc.model_world * position;
#ifdef RAY_QUERY
  v_world = world.xyz;
#endif
  v_light_shadow_uv = frame.light_shadow_projection * world;
  v_reflect = reflect(world.xyz - frame.cam_pos.xyz,
                      normalize(mat3(pc.model_world) * in_normal));
  v_facing = 1.0;
  if (kFacingRatio) {
    v_facing = abs(dot(normalize(mat3(pc.model_world) * in_normal),
                       normalize(frame.cam_pos.xyz - world.xyz)));
  }
  // The engine's matrices are GL-style; squash clip-space z from
  // [-w, w] into the [0, w] Vulkan wants.
  gl_Position.z = 0.5 * (gl_Position.z + gl_Position.w);
}
