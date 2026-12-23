# Ray Traced Reflections (B1) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Shiny surfaces on the Vulkan renderer reflect the actual scene through a ray tracing pipeline pass that reads per-instance hit data, behind an opt-in "Ray Traced Reflections" setting.

**Architecture:** Object draws in the main view's camera target write a reflection weight target and a surface target instead of sampling their cube map. Between the camera's opaque and transparent passes, a ray generation shader traces one jittered ray per reflecting pixel; a closest-hit shader shades the hit from an instance table (buffer addresses, material) and a bindless texture array, a miss shader samples the pixel's cube map. The result is smoothed with a reflection history and added to the color by a full-screen combine draw.

**Tech Stack:** C++17, Vulkan 1.3 (dynamic rendering, VK_KHR_ray_tracing_pipeline, ray queries, descriptor indexing, buffer device address), GLSL compiled by glslc into `shaders_spv.h`, Python UI (bauiv1).

**Spec:** `docs/superpowers/specs/2026-12-22-rt-reflections-design.md`

## Global Constraints

- No em dashes in prose, code comments or commit messages. No mention of Claude anywhere, no co-author trailers.
- Never commit `src/ballistica/base/base.cc` (local-only automation opt-in).
- Config key "Ray Traced Reflections", default false; env `BA_VULKAN_RT_REFLECTIONS`; settings row "Ray-Traced Reflections" after "Ray-Traced Lights"; debug `BA_VULKAN_RT_DEBUG=reflections`.
- GL, devices without support, and the setting off draw exactly what they draw today.
- Needs ray tracing (as today), VK_KHR_ray_tracing_pipeline, and descriptor indexing: runtimeDescriptorArray, shaderSampledImageArrayNonUniformIndexing, descriptorBindingPartiallyBound, descriptorBindingSampledImageUpdateAfterBind.
- Texture array: up to 4096 2D textures, slot 0 white; cube maps in a second array (up to 64).
- History length by reflection type: soft and char 16 frames, powerup and sharp 8, sharper 4, sharpest 2; a hit on an instance flagged moving caps the pixel at 2.
- Ray generation casts the hit's sun shadow ray (ray query); max recursion depth 1.
- Cost rule: above 2 ms added GPU time per frame in the replay at 1080p, half-resolution tracing becomes the next task.
- Tests touch the real `~/.ballisticakit/config.json`: test scripts restore their keys on exit (scratchpad `common.sh` trap); add "Ray Traced Reflections" to `restore_config.py` KEYS before the first run.
- Run `src/ballistica/base/graphics/vulkan/shaders/compile_shaders.sh` after any shader edit; run `tools/pcommand update_project` after adding source files.

## Plan decisions beyond the spec

- Reflections need the camera target (High quality and up, as the ray history does); below it the frame keeps cube maps.
- The combine runs between the camera's opaque and transparent passes (engine hook `Renderer::CameraOpaqueDone`), so smoke, sprites and shields drawn later aren't overlaid by reflections of the surface behind them.
- Under MSAA the trace pass reads sample 0 of the multisampled targets and depth (no resolves).
- The surface target holds (octahedral normal xy, motion slot, camera distance) instead of a previous screen position; ray generation reprojects with the motion buffer and last frame's camera, and rejects pixels whose depth no longer matches the stored distance (an opaque draw without reflection outputs covered it).

## Review Focus

1. Hockey Stadium's mirrored floor sub-pass and texture views: they keep their cube maps and add no traced reflection (drawing_reflection() and non-main views never write weight).
2. An opaque draw that doesn't write the reflection targets (simple program, or any pipeline in the scope with write mask 0) drawn over a reflecting surface: no stray reflection on top of it (distance check).
3. A texture deleted while an instance row of a frame in flight still names its slot: the slot isn't reused until that frame is done; no stale or wrong texture.
4. MSAA 4x and window resize: targets match the camera target's size and sample count; reflection history resets cleanly on resize.
5. Toggling the setting in play, and Graphics Quality below High: every frame either samples cube maps everywhere or traces; never neither, never both.

---

All tasks are done, but not every check as written:

- Task 1's failing check wasn't run: the code before it had no
  reflection setting, row or log text to find.
- Task 3 compared setting on and off within one paused run, as the
  camera drifts between runs.
- Task 4's "shifting toward blue" was checked in Task 5, whose colorize
  masks are what makes the character blue.
- Task 7's cost was measured with shadows, occlusion and smoothing
  forced on, not with the user's switches.

The settings row's text quoted in Task 1 has changed since: it no longer
promises blasts, whose flashes aren't reflected. Where the result
differs from the steps below, see "As built" in the spec.

### Task 1: Setting, capability and device support

**Files:**
- Modify: `src/ballistica/base/support/app_config.h`, `app_config.cc` (BoolID `kRayTracedReflections`, "Ray Traced Reflections", false)
- Modify: `src/ballistica/base/app_adapter/app_adapter_sdl.cc` (read into `out.reflections`)
- Modify: `src/ballistica/base/graphics/vulkan/renderer_vk.h` (`RayTracingSettings::reflections`, `bool reflections_supported_`)
- Modify: `src/ballistica/base/graphics/vulkan/ray_tracing_vk.cc` and `renderer_vk.cc` device creation (query and enable the pipeline extension and descriptor indexing features; EnvToggle `BA_VULKAN_RT_REFLECTIONS`; log " reflections")
- Modify: `src/ballistica/base/graphics/vulkan/vulkan_functions_vk.h/.cc` (load vkCreateRayTracingPipelinesKHR, vkGetRayTracingShaderGroupHandlesKHR, vkCmdTraceRaysKHR)
- Modify: `src/ballistica/base/graphics/renderer/renderer.h` (`virtual auto SupportsRayTracedReflections() -> bool { return false; }`, `virtual void CameraOpaqueDone(FrameDef* frame_def) {}`), `renderer.cc` (call `CameraOpaqueDone(frame_def)` in `DrawWorldToCameraBuffer` after the opaque `beauty_pass_bg()->Render`)
- Modify: `src/ballistica/base/graphics/support/graphics_client_context.h/.cc` (`ray_reflections_supported`), `src/ballistica/base/python/methods/python_methods_base_2.cc` (`get_renderer_info()` key `"ray_reflections"`), and its type stub if any
- Modify: `src/assets/ba_data/python/bauiv1lib/settings/graphics.py` (field `ray_reflections: Annotated[bool, IOAttrs('rtr')] = False`, config key, resolve, row)

**Interfaces:**
- Produces: `ray_settings_.reflections` (bool, user setting), `reflections_supported_` (device can do it), `RendererVK::CameraOpaqueDone(FrameDef*)` override point, `ReflectionsWanted_() -> bool` (supported, setting on, ray tracing on).

- [x] **Step 1: Failing check.** `python3 -c "import json;print(json.load(open('/home/loup/.ballisticakit/config.json')).get('Ray Traced Reflections','<absent>'))"` and launch the game with `BA_LOG_LEVELS=ba.gfx=DEBUG`; grep the log for the ray tracing line.
  Expected: no " reflections" in the ray tracing log line; the settings window has no "Ray-Traced Reflections" row.
- [x] **Step 2: Implement** the files above. Row: `gstate.checkbox_row(lambda s: s.ray_reflections, label=lit('Ray-Traced Reflections'), footnote=lit('Shiny surfaces show the actual scene: characters, bombs and blasts.'), on_change=apply, disabled=unsupported or not info['ray_reflections'])`, placed after the lights row. Support: ray tracing on, `rayTracingPipeline` feature true, the four descriptor indexing features true, `maxRayRecursionDepth >= 1`.
- [x] **Step 3: Verify.** Build release; on the NVIDIA device with the setting on, the log line includes " reflections"; UI screenshot shows the row enabled on NVIDIA and greyed on Intel; `make pylint mypy cpplint` pass; `tools/pcommand update_project --check` passes. Still-scene captures (`lscap.sh t1r_gl gl`, `lscap.sh t1r_vk vulkan`) match the pre-change captures within 0.002 (`cmp_means.py`).
- [x] **Step 4: Commit** `Settings: Ray Traced Reflections` (all files above; not base.cc).

### Task 2: Hit data (texture slots and instance table)

**Files:**
- Create: `src/ballistica/base/graphics/vulkan/ray_hit_data_vk.cc` (texture slot allocator, bindless set, instance table)
- Modify: `renderer_vk.h` (members below), `renderer_vk.cc` (`TextureDataVK` takes and frees a slot; `Material` gains `uint16_t texture_slots[kSlotCount]`, filled wherever `sets[]` is filled; MeshData classes fill the new `RayGeometryVK` fields), `ray_tracing_vk.cc` (`AddRayInstance_` writes the row; custom index becomes the row; moving moves into the row), `shaders/object.frag` (moving now read from the row via `rayQueryGetIntersectionInstanceCustomIndexEXT` index into the table), CMake/vcxproj via update_project

**Interfaces:**
- Produces:
  - `struct RayInstanceGPU` (std430, matches GLSL `Instance` in `shaders/ray_hit.glsl`): `uint64_t positions, uvs, indices;` `uint32_t position_stride, normal_offset, uv_stride, uv_offset, index_size, program, flags, pad;` `uint32_t tex_color, tex_colorize, tex_cube, pad2;` `float color[4], add[4], colorize_a[4], colorize_b[4], reflect[4];` Flags bits: 1 moving, 2 premultiplied, 4 takes light/shadow, 8 has normals, 16 has uvs. `normal_offset`/`uv_offset` are byte offsets within the vertex; `uvs` equals `positions` for interleaved layouts.
  - `RayGeometryVK` gains `const BufferVK* uvs; VkDeviceSize uv_stride, uv_offset, normal_offset; bool has_normals, has_uvs;`
  - `auto TextureSlot_(TextureDataVK*) -> uint32_t` (0 when none), `VkDescriptorSet bindless_set_` (set layout: binding 0 `sampler2D[4096]`, binding 1 `samplerCube[64]`, partially bound, update-after-bind), `FrameResources::instance_rows` (BufferVK, same capacity as the instance buffer).
  - GLSL `shaders/ray_hit.glsl`: `Instance` struct, `layout(buffer_reference)` vertex/index readers, `HitUV(Instance, uint prim, vec2 bary)`, `HitNormal(...)`.

- [x] **Step 1: Failing check (moving flag parity).** Capture the replay with RT shadows, smoothing and `BA_VULKAN_RT_DEBUG=history` before the change (`dlcap.sh t2_hist_pre vulkan`). This is the baseline the moved flag must reproduce.
- [x] **Step 2: Implement** slots, table and row writes. Slot reuse goes through the deferred delete (`DeferredDelete` with `frame_number_`), never immediately. Array full: return 0 and log once at warning.
- [x] **Step 3: Verify.** `dlcap.sh t2_hist vulkan` matches `t2_hist_pre` frame by frame within the replay's run-to-run spread (history lengths read the moving flag from the row now). Still-scene RT-on captures match pre-change within 0.002. Debug build with sync validation on the replay: 0 hazards, 0 VUIDs. Review Focus 3 test: run the replay with a debug env `BA_VULKAN_RT_SLOT_STRESS=1` that frees and re-creates every texture's slot each 60 frames (debug builds only); validation stays clean and the log shows slots reused only after their frame number passed.
- [x] **Step 4: Commit** `Vulkan renderer: hit data for the ray scene`.

### Task 3: Reflection targets, trace pass (miss only) and combine

**Files:**
- Create: `src/ballistica/base/graphics/vulkan/ray_reflections_vk.cc` (targets, RT pipeline, SBT, trace, combine), `shaders/reflect.rgen`, `shaders/reflect.rmiss`, `shaders/reflect.rchit` (stub: reports a miss), `shaders/reflect_combine.frag` (uses `post_process.vert` style full-screen triangle)
- Modify: `shaders/object.frag` (RAY_REFLECT variant: outputs at locations 2 and 3; when push `params.y` flag 8 is set, skip the cube sample and write weight and surface instead), `shaders/compile_shaders.sh` (variants `kVkShaderObjectRtReflectFrag`, `kVkShaderObjectRtHistoryReflectFrag`; ray shaders with `--target-env=vulkan1.2 -fshader-stage=...`), `renderer_vk.h/.cc` (pipeline key bit 55 `reflect_targets`, 4 color attachments in the scope, write mask 0 on locations 2 and 3 for pipelines that don't write them; `BeginRendering_` attaches the targets on the reflection target; `DrawMesh_` sets flag 8 when `reflections_active_`, the draw is an object draw with kObjectReflect, the target is the camera target, the view is the main view and `!drawing_reflection()`), `ray_history_vk.cc` if attachment indices move

**Interfaces:**
- Consumes: Task 1 `ReflectionsWanted_()`, `CameraOpaqueDone`; Task 2 nothing yet.
- Produces: `reflections_active_` (decided in `SetViewLights`-like per-frame hook before the camera pass: `BeginReflectionFrame_()`), images `reflect_weight_` (RGBA16F: weight rgb, type a with 1 char, 2 powerup, 3 soft, 4 sharp, 5 sharper, 6 sharpest), `reflect_surface_` (RGBA32F: octahedral normal xy, motion slot, camera distance), `reflect_history_[2]` (RGBA16F storage: rgb result, a frames), `reflect_add_` (RGBA16F storage: weight times result), RT pipeline `reflect_pipeline_` with groups raygen 0, miss 1, hit group 2; `TraceReflections_()`, `CombineReflections_()`.

- [x] **Step 1: Failing test (miss parity).** With `BA_VULKAN_RT_REFLECTIONS=1` and a debug env `BA_VULKAN_RT_REFLECT_MISS=1` (every ray reports a miss), a frame must look exactly like the cube-map frame. Write `lscap.sh` variant `LS_SHINY=1` (adds a powerup box at the Spaz's side, `PowerupBox(position=..., poweruptype='punch')`). Capture `t3_off` (setting off). Run the same with the setting on before implementing: identical (feature does nothing yet), which proves the harness; then implement.
- [x] **Step 2: Implement** targets, the object variant, the trace pass with real miss shading and the stub hit, and the combine draw (additive ONE/ONE onto color only).
- [x] **Step 3: Verify.** `t3_miss` (setting on, MISS=1) matches `t3_off` within 0.003 mean and per-region (`grid.py`) within 0.006. Review Focus 1: `LS_MAP=HockeyStadium` on vs off with MISS=1 within 0.003. Review Focus 2: a debug env `BA_VULKAN_RT_REFLECT_DEBUG_WEIGHT=1` shows weight alone; a simple-program opaque draw over reflecting terrain (the scene's flag pole, or a `bs.newnode('prop')` with a simple-shaded mesh in front of the box) shows zero weight after the distance check. Review Focus 5: `pre_reflect_toggle.py` (toggle at 3 to 7.5 s, as `pre_lights_toggle.py`) with sync validation and 4x MSAA: 0 hazards, 0 VUIDs; also `"Graphics Quality": "Medium"` with the setting on matches off within 0.002. Review Focus 4: resize the window mid-run (automation `set_window_size` or toggling fullscreen in the pre script) under validation: clean.
- [x] **Step 4: Commit** `Vulkan renderer: reflection pass with cube map misses`.

### Task 4: Hit shading with texture and color

**Files:**
- Modify: `shaders/reflect.rchit` (read the row via `gl_InstanceCustomIndexEXT`, `HitUV`, sample `tex_color` at a mip from `gl_HitTEXT` and the pixel's cone, output texture times color), `shaders/reflect.rgen` (pass the cone spread in the payload), `ray_reflections_vk.cc` (bind the bindless set and this frame's instance rows)

**Interfaces:**
- Consumes: Task 2 `RayInstanceGPU`, `ray_hit.glsl`, `bindless_set_`; Task 3 pipeline and payload.
- Produces: payload `struct ReflectPayload { vec3 color; float dist; uint instance; uint flags; }` (flags bit 1 hit moving).

- [x] **Step 1: Failing test.** `t4_shiny` with `BA_VULKAN_RT_DEBUG=reflections`: before this task the debug view shows only cube map colors where the box faces the Spaz (stub hit). Record the box region's mean.
- [x] **Step 2: Implement.**
- [x] **Step 3: Verify.** The debug view shows the Spaz's blue in the box face toward it and TNT's texture in faces toward the TNT (visual check plus the box region's hue shifting toward blue against step 1). Miss-only regions still match `t3_off` within 0.003. Validation clean (debug build, sync validation).
- [x] **Step 4: Commit** `Vulkan renderer: reflections show what rays hit`.

### Task 5: Full material and lighting at hits

**Files:**
- Create: `shaders/object_material.glsl` (the object material math: color, colorize with mask, add color, cube map reflection term, taking textures and colors as arguments)
- Modify: `shaders/object.frag` (use the include; output identical), `shaders/reflect.rchit` (full material with the hit's own cube reflection), `shaders/reflect.rgen` (sun shadow ray query from the hit point; ray traced lights without shadow rays when `lights[0] > 0`; ambient and tint from frame uniforms)

**Interfaces:**
- Consumes: Task 4 payload and row reads; `FrameLights`-style light loop from `object.frag` (move it into `object_material.glsl` too, without the shadow ray part).

- [x] **Step 1: Failing test (shared include parity).** Capture RT off still scene and replay (`t5_pre`) before moving the material math.
- [x] **Step 2: Implement** the include, switch `object.frag` to it, then the hit material and lighting.
- [x] **Step 3: Verify.** RT-off and RT-on (reflections off) captures match `t5_pre` within 0.002 (the include changed nothing). With reflections on: a shadowed region of the floor reflected in the box is darker than its lit neighbor (debug view, two sample points); a blast light near the box shows in its reflection (`LS_INT=2`, lights on). Validation clean.
- [x] **Step 4: Commit** `Vulkan renderer: reflected surfaces shaded like the scene`.

### Task 6: Glossy rays and reflection history

**Files:**
- Modify: `shaders/reflect.rgen` (roughness by type, jitter with the frame index, reprojection through the motion buffer and `prev_view_proj`, history blend with the Global Constraints lengths, moving-hit cap 2, reset on distance or normal change), `ray_reflections_vk.cc` (history ping-pong and resize handling like `ray_history_vk.cc`)

- [x] **Step 1: Failing test.** Replay with reflections on, `BA_VULKAN_RT_DEBUG=reflections`: before this task soft terrain shows a mirror-sharp reflection (record a crop of terrain under the Spaz).
- [x] **Step 2: Implement.** Roughness (cone half-angle in radians): char 0.35, soft 0.35, powerup 0.12, sharp 0.08, sharper 0.04, sharpest 0.01.
- [x] **Step 3: Verify.** Still scene: terrain reflection blurred (crop's high-frequency energy, `magick ... -morphology Edge Disk:1 -format %[fx:mean]`, drops by at least half against step 1); shots 1 to 3 of the still scene agree within 0.002 (history converges, no shimmer). Replay: no trails behind moving characters in reflections (visual check of 3 frames, as for the shadow history). Validation clean with 4x MSAA.
- [x] **Step 4: Commit** `Vulkan renderer: glossy reflections smoothed over frames`.

### Task 7: Cost, docs and final validation

**Files:**
- Modify: `VULKAN.md` (env and settings rows, "### Ray traced reflections" section with results and cost, idea 5 marked done, B2 and half resolution as next steps), spec "Status: implemented" plus an "As built" list, plan boxes

- [x] **Step 1: Measure.** `perf.sh` replay at 1080p with `BA_RENDER_PROFILE=1`, reflections off and on (other RT settings as the user has them). Record the GPU time per frame both ways; apply the cost rule.
- [x] **Step 2: Final sweep.** Debug build, sync validation: still scene 4x MSAA, toggle in play, replay, Hockey Stadium, Intel (row greyed, feature off). All 0 hazards, 0 VUIDs, 0 Traceback, 0 FATAL.
- [x] **Step 3: Docs.** As listed; no em dashes (`grep -cP '\x{2014}'` is 0 on changed docs).
- [x] **Step 4: Checks and commit.** `make cpplint pylint mypy`, `tools/pcommand formatcode`, `tools/pcommand update_project --check`; commit `Docs: ray traced reflections`.
