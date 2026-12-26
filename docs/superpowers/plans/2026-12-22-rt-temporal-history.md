# Ray Tracing History Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** Soft ray-traced shadows and grain-free ray-traced ambient
occlusion on the Vulkan renderer, by keeping each pixel's ray results
over frames, with per-draw motion so moving characters keep history.

**Architecture:** The engine tags draws with stable keys; the Vulkan
renderer matches them across frames into motion matrices. The object
shader traces with per-frame noise, reprojects into last frame's
history image, blends, and writes this frame's history through a
second color attachment on the main view's camera target.

**Tech Stack:** C++17, Vulkan 1.1+ (dynamic rendering, ray queries),
GLSL compiled by `compile_shaders.sh`, Python (bauiv1 doc-ui).

**Spec:** `docs/superpowers/specs/2026-12-22-rt-temporal-history-design.md`

## Global Constraints

- No em dashes anywhere; no mention of Claude; no attribution trailers.
- `src/ballistica/base/base.cc` is never staged.
- `kMotionKey` goes at the end of `RenderCommandBuffer::Command`.
- GL consumes `kMotionKey` and ignores it.
- Nothing history-related exists while both effects or Temporal
  Smoothing are off, below High quality, or when RGBA16F can't do the
  current MSAA sample count.
- Defaults: `Ray Traced Shadow Softness` 0.3, `Ray Traced Smoothing`
  true; softness 100% is 5 degrees; Occlusion Radius 0.25 to 3.
- History spans about 80 ms (shadows) and 160 ms (occlusion), clamped
  to 2 to 16 frames; depth check 3%.
- Tests restore the user's config (scratchpad `restore_config.py`
  keys, plus the two new keys).

## Review Focus

1. Window resize, quality change and MSAA change while running:
   history images recreated, no stale reads, no validation errors.
   Test: Task 3 step "live changes".
2. Smoothing toggled off and on while running: attachment and
   pipelines switch the same frame, no errors. Test: Task 5.
3. Texture views and the mirrored reflection never write or read
   history. Test: Task 3 runs with the Viewers page.
4. Medium quality (no camera target): effects still render, with the
   fixed noise. Test: Task 4 step "Medium".
5. Spawns and deaths: new keys get no history and don't smear. Test:
   Task 4 debug view on the replay.

---

### Task 1: Draw keys in the engine

**Files:**
- Modify: `src/ballistica/base/graphics/support/render_command_buffer.h`
  (enum end)
- Modify: `src/ballistica/base/graphics/component/render_component.h`
- Modify: `src/ballistica/base/graphics/gl/renderer_gl.cc` (consume)
- Modify: `src/ballistica/base/graphics/vulkan/renderer_vk.cc` (consume,
  for now ignore)
- Modify: `src/ballistica/scene_v1/node/spaz_node.cc`, `prop_node.cc`,
  `flag_node.cc`

**Interfaces:**
- Produces: `void RenderComponent::SetMotionKey(uint64_t key)`, which
  calls `EnsureDrawing()` then writes `kMotionKey` and the key as two
  ints (low 32 bits, then high). Helper
  `static auto RenderComponent::MotionKey(int64_t node_id, int slot)
  -> uint64_t` returning `(node_id << 16 | (slot + 1) << 8)`.

- [x] Add the command, method and helper; GL and Vulkan read the two
  ints and do nothing else.
- [x] Key components: SpazNode (one slot per component: body 0, eyes
  1, eye lids 2, attachments 3, others next), PropNode slot 0,
  FlagNode pole slot 0, cloth slot 1.
- [x] Verify: debug build, GL and Vulkan, gameplay replay 30 s: no
  warnings, no asserts, captures look as before.
- [x] Commit "Engine: motion keys for drawn nodes".

### Task 2: Per-draw motion in the Vulkan renderer

**Files:**
- Create: `src/ballistica/base/graphics/vulkan/ray_history_vk.cc`
- Modify: `renderer_vk.h`, `renderer_vk.cc`, `ray_tracing_vk.cc`

**Interfaces:**
- Consumes: `kMotionKey` (Task 1).
- Produces: `RendererVK::MotionSlot_(const float* model_world) ->
  float` (0 identity, -1 no history, else slot); members
  `motion_key_`, `motion_draws_`, `motion_now_`, `motion_prev_`
  (`std::unordered_map<uint64_t, Matrix44f>`); per-frame
  `FrameResources::motion` buffer of `kMaxMotionSlots = 4096` mat4s,
  frame set binding 2 (storage buffer, vertex+fragment).
- `kShader` resets `motion_key_` to 0 and `motion_draws_` to 0; each
  draw command in a keyed component increments `motion_draws_`;
  identity is `motion_key_ | min(motion_draws_, 255)`.
- Motion matrix, engine row-vector order:
  `model_world.Inverse() * previous_model_world`.

- [x] Implement; debug log once a second at DEBUG:
  "RT motion: N keyed draws, M matched, S new.".
- [x] Verify: replay with RT on: matched close to keyed after spawns;
  validation clean.
- [x] Commit with Task 3 (no visible change alone).

### Task 3: History images and the second attachment

**Files:** `ray_history_vk.cc`, `renderer_vk.h`, `renderer_vk.cc`

**Interfaces:**
- Produces: `RendererVK::HistoryTarget_() -> RenderTargetVK*` (the
  main view's MSAA camera target if any, else its camera target, else
  null); `history_active_` (this frame); `history_[2]` RGBA16F images
  (color attachment, sampled, transfer dst), `history_ms_`
  (multisampled, attachment only); `history_write_` index;
  `history_valid_`; `kObjectRayHistory = 64`, `kFeatureBits = 7`;
  pipeline key: features 7 bits at 43, samples log2 at 50, history
  attachment bit at 53. Frame set binding 1: last frame's history
  (combined image sampler, nearest), a 1x1 zero image when none.
- `FrameUniforms` gains `prev_view_proj[16]`, `prev_cam_pos[4]` (w: 1
  when history valid), `history[4]` (frame index mod 64, cone
  tangent, shadow cap, ao cap), `history_size[4]`.
- Frame begin: swap indices, transition the read image to shader
  read, point the slot's set at it. First begin of the history target
  in a frame clears the write attachment; later begins load it.
  Resolve adds the history attachment pair.
- Recreate on size or sample change (deferred deletes), marking
  history invalid; RGBA16F sample counts recorded in
  `FindMSAASampleCounts_`.

- [x] Implement; the shader writes zeros for now.
- [x] Verify (debug, validation + syncval), NVIDIA: High and Higher,
  MSAA off and 4x, Viewers page, live changes of window size, quality
  and MSAA: 0 hazards, 0 VUIDs.
- [x] Commit "Vulkan renderer: per-draw motion and ray tracing history
  images".

### Task 4: Shader

**Files:** `shaders/object.frag`, `shaders/object.vert`,
`shaders_spv.h` (regenerated)

- [x] Per-frame noise (offset `frame index * 5.588238`) when history is
  on; sun-disc shadow rays; reprojection via motion slot and
  `prev_view_proj`; rejection (slot -1, invalid, off screen, A = 0,
  distance-to-camera mismatch over 3%); blend `mix(h, fresh, 1/n)`;
  doubled rays on rejection; write `(shadow, ao, distance, n)`.
  Distances are to the camera (current camera now, previous camera for
  the expected value), which needs no view matrix.
- [x] `BA_VULKAN_RT_DEBUG=history` shows n / cap as grey.
- [x] Verify: static menu noise metric (frame-to-frame and spatial)
  smoothing on vs off; replay captures and debug view; Medium quality
  renders with fixed noise; validation clean.
- [x] Commit "Vulkan renderer: soft ray-traced shadows and ambient
  occlusion history".

### Task 5: Settings

**Files:** `app_config.{h,cc}`, `app_adapter_sdl.cc`, `renderer_vk.h`
(`RayTracingSettings::shadow_softness` 0.3, `smoothing` true),
`ray_tracing_vk.cc`, `bauiv1lib/settings/graphics.py`,
`_graphicsrenderer.py`

- [x] Config keys `Ray Traced Shadow Softness` (float 0.3) and
  `Ray Traced Smoothing` (bool true); state fields `rtsf`, `rtsm`;
  rows "Shadow Softness" (percent slider) and "Temporal Smoothing"
  (checkbox, note "Needs High or Higher graphics quality."); radius
  max 3.
- [x] Verify: page on NVIDIA and Intel, live toggles with syncval,
  lint (mypy, pylint, cpplint), `update_project --check`.
- [x] Commit "Vulkan renderer: softness and smoothing settings".

### Task 6: Docs and measurements

- [x] VULKAN.md: history section (design summary, results, GPU time
  smoothing on/off on the RTX 3050).
- [x] Commit "VULKAN.md: ray tracing history".
