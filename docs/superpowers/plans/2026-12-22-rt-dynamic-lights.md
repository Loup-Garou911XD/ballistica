# Ray Traced Dynamic Lights Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Light nodes, shields and fuses become real point lights with ray-traced shadows on the Vulkan ray tracing path, behind a "Ray Traced Lights" toggle.

**Architecture:** The engine records a per-view light list next to the blobs it already draws, and tags the blob draws with a new render command. Vulkan uploads the main view's list, skips the tagged blobs, and the ray tracing object shader adds each light (falloff from the blob texture's profile, times facing) into the light texture value, tracing shadow rays to the 4 strongest.

**Tech Stack:** C++20, GLSL (glslangValidator via compile_shaders.sh), Vulkan ray queries, Python UI (bauiv1).

**Spec:** `docs/superpowers/specs/2026-12-22-rt-dynamic-lights-design.md`

## Global Constraints

- No em dashes anywhere; no mention of Claude; commits carry no trailers.
- Never commit `src/ballistica/base/base.cc` (local automation opt-in).
- GL, Vulkan without ray tracing, and Vulkan with the toggle off draw exactly what they draw today.
- New render command `kLightBlobs` goes last in `RenderCommandBuffer::Command`.
- Up to 64 lights a frame (`kMaxLights = 64`); more falls back to blobs for that frame.
- 4 shadow rays a pixel at most (`kShadowedLights = 4`), hard, no history.
- Config key `Ray Traced Lights` (bool, default false); env `BA_VULKAN_RT_LIGHTS=1` overrides; UI field `ray_lights` with IOAttrs `'rtl'`.
- Footnote copy: "Blasts, shields and other lights cast shadows and light the side facing them."
- Debug view `BA_VULKAN_RT_DEBUG=lights` (history_size.z = 3).
- Tests touch `~/.ballisticakit/config.json`: restore it with the scratchpad `restore_config.py` (add `Ray Traced Lights` to its KEYS).

## Review Focus

1. A light whose core reaches the surface (`distance <= core`, a shield's glow on its own carrier): no shadow ray, lit normally. Checked in Task 4 (shield capture shows the carrier lit).
2. Texture views (other scenes drawn to textures) still get their blobs: only the main view's blobs are skipped. Checked in Task 3 (menu has none, so check with a replay that shows a character preview if available, else by log: skipped runs only counted in the main view).
3. More than 64 lights: whole frame falls back to blobs, no flicker of missing lights. Checked in Task 3 with `kMaxLights` temporarily 1.
4. Surface point at the light position (zero distance) and zero-color or zero-radius lights: no NaN, nothing recorded for zero lights. Checked in Task 1 (DrawLight drops them) and Task 3 (guard `d < 1e-4`).
5. Toggling the setting in play: the frame's decision is made once before the light passes, so a frame never has both blobs skipped and no lights. Checked in Task 4 live toggle run under sync validation.

---

### Task 1: Engine light list and tagged blobs

**Files:**
- Modify: `src/ballistica/base/graphics/support/render_view.h`, `render_view.cc`
- Modify: `src/ballistica/base/graphics/support/frame_def_view.h` (`LightDef`, lights vector)
- Modify: `src/ballistica/base/graphics/support/render_command_buffer.h` (`kLightBlobs`)
- Modify: `src/ballistica/base/graphics/component/render_component.h` (`PutLightBlobs(bool)`)
- Modify: `src/ballistica/base/graphics/gl/renderer_gl.cc` (ignore command)
- Modify: `src/ballistica/base/graphics/vulkan/renderer_vk.cc` (consume command; no behavior yet)
- Modify: `src/ballistica/base/graphics/renderer/renderer.h`, `renderer.cc` (`SetViewLights` hook)
- Modify: `src/ballistica/scene_v1/node/light_node.cc`, `shield_node.cc`, `bomb_node.cc`

**Interfaces:**
- Produces: `struct LightDef { Vector3f position; float size; float color[3]; float object_scale; float core; };` in `frame_def_view.h`; `FrameDefView::lights() -> std::vector<LightDef>&`.
- Produces: `void RenderView::DrawLight(const Vector3f& pos, float size, float r, float g, float b, float object_scale, float core, float blob_fade)`. Draws the terrain blob at `(r,g,b) * blob_fade` and the object blob at that times `object_scale`, into new vectors `light_blob_*` / `light_blob_obj_*`; records a LightDef with unfaded color unless `size <= 0` or `max(r,g,b) <= 0`.
- Produces: `RenderView::DrawBlotches` emits the light blob batches in their own `SpriteComponent`s with `c.PutLightBlobs(true)` before the mesh and `c.PutLightBlobs(false)` after, and appends the recorded lights to `frame_def->current_view()->lights()`; `ClearBlotches` clears them.
- Produces: `RenderCommandBuffer::Command::kLightBlobs` with one int (1 open, 0 close).
- Produces: `virtual void Renderer::SetViewLights(const std::vector<LightDef>* lights) {}`, called in `Renderer::RenderLightAndShadowPasses` start: main view passes its list, texture views (`RenderTextureViews` path) pass `nullptr`.

- [x] **Step 1: Baseline captures.** Release build at HEAD; capture the menu and the blast replay (`pre_fxreplay.py`, SHOTS=10, MAXFPS=60) on GL and Vulkan (RT on, lights unset) into `$SP/dl/base_*`.
- [x] **Step 2: Implement the interfaces above.** Call sites:
  - `LightNode::Draw`: `DrawLight(pos, 20*radius_*s_scale, color*0.65*intensity_, 1.0f, 0.3f, s_density)`.
  - `ShieldNode::Draw`: `DrawLight(pos, 3.4f*rs, color*b, 0.4f, rs, s_density)` where `b` is today's `brightness` without its `s_density` factor (so `0.8f * o`, times the flash boost).
  - `BombNode` fuse: `DrawLight(light_translate_, s, r, g, b, 1.0f, 0.1f, 1.0f)`.
  - GL and VK command loops read and drop the int.
- [x] **Step 3: Build both configs** (`make cmake-build`, `make cmake-build CMAKE_BUILD_TYPE=Release`). Expected: no errors.
- [x] **Step 4: Compare against the baseline.** Same captures as Step 1; per-shot mean brightness equal to Step 1 within 0.002 on GL and Vulkan for in-game shots (replay timing jitter aside, compare matching scenes). Debug build: GL replay with no FATAL (command stream in step).
- [x] **Step 5: Lint and commit.** `tools/pcommand formatcode`, `make cpplint`; commit "Engine: per-view light list and tagged light blobs".

### Task 2: Ray Traced Lights setting

**Files:**
- Modify: `src/ballistica/base/support/app_config.h`, `app_config.cc` (`BoolID::kRayTracedLights`, "Ray Traced Lights", false)
- Modify: `src/ballistica/base/app_adapter/app_adapter_sdl.cc` (`RayTracingFromAppConfig` reads it)
- Modify: `src/ballistica/base/graphics/vulkan/renderer_vk.h` (`RayTracingSettings::lights{}`), `ray_tracing_vk.cc` (env `BA_VULKAN_RT_LIGHTS`, ray features wanted when lights on)
- Modify: `src/assets/ba_data/python/bauiv1lib/settings/graphics.py` (field `ray_lights: Annotated[bool, IOAttrs('rtl')] = False`, `_CONFIG_KEYS`, checkbox row after the AO rows with the footnote copy, greyed like the others)

**Interfaces:**
- Produces: `ray_settings_.lights` (bool) readable by Tasks 3 and 4; ray tracing resources set up when shadows, AO or lights are on.

- [x] **Step 1: Implement.** Mirror `kRayTracedSmoothing` plumbing exactly, including the env override pattern used for `BA_VULKAN_RT_SHADOWS`.
- [x] **Step 2: Check.** `tools/pcommand pylint` on graphics.py, `make mypy`, `make cpplint`. Release run on NVIDIA with `PRECFG='{"Ray Traced Lights": true}'`: log shows ray tracing on; screenshot of Settings > Graphics shows the row and footnote; Intel run shows it greyed. Config restored after.
- [x] **Step 3: Commit** "Settings: Ray Traced Lights".

### Task 3: Vulkan light buffer, blob skipping and lighting

**Files:**
- Modify: `src/ballistica/base/graphics/vulkan/renderer_vk.h`, `renderer_vk.cc`, `ray_history_vk.cc` (or a new `ray_lights_vk.cc` if over ~80 lines; run `tools/pcommand update_project`)
- Modify: `src/ballistica/base/graphics/vulkan/shaders/object.frag`, `object.vert` (frame block), regenerate `shaders_spv.h`

**Interfaces:**
- Consumes: `LightDef`, `Renderer::SetViewLights`, `kLightBlobs`, `ray_settings_.lights`.
- Produces: `kObjectRayLights = 128`, `kFeatureBits = 8`; spec constant `kRayLights` (constant_id 7); pipeline key fields after features shift by one (samples at 51, history at 54).
- Produces: `RendererVK::SetViewLights` override sets `lights_active_` (setting on, ray tracing active, `lights != nullptr`, `size() <= kMaxLights`) and writes the per-slot mapped storage buffer `FrameResources::lights` (std430 `vec4 pos_size; vec4 color_core; vec4 extra /* x: object_scale */` per light), count into new `FrameUniforms::lights[4]` (x: count). Frame set binding 3.
- Produces: while `lights_active_` and inside a `kLightBlobs` run in the main view, draw calls are skipped (state commands still consumed).
- Produces: object draws (opaque and transparent) in the beauty pass get `kObjectRayLights` when `lights_active_`; any draw with ray features uses the Rt frag module. `push.extra.object.params[1] = 1` for draws with `LightShadowType::kObject`.

- [x] **Step 1: Shader lighting.** In the `RAY_QUERY` build, when `kRayLights`, before the existing light/shadow combine, add to `ls.rgb` for each light: `color * texture(light_soft_tex, vec2(0.5 + d / size, 0.5)).r * max(dot(n, l), 0) * (params.y ? object_scale : 1)`, skipping `d >= size * 0.5` and `d < 1e-4`. `light_soft_tex` is the base asset `light_soft()` bound at frame set binding 4. When `kLightShadow` is off for the draw, start from neutral 0.5.
- [x] **Step 2: Debug view.** `BA_VULKAN_RT_DEBUG=lights` sets `history_size.z = 3`; output `vec3(sum of light terms)`.
- [x] **Step 3: Build, compile shaders, update_project.**
- [x] **Step 4: Brightness check.** Captures with lights on vs Task 1 baseline (menu, replay): in-game mean within 0.02. Debug view shows discs that brighten faces toward lights.
- [x] **Step 5: Fallback check.** Temporarily `kMaxLights = 1`: replay captures match blob baseline within 0.002; restore 64.
- [x] **Step 6: Validation.** Debug build, sync validation, replay with lights on and MSAA 4: 0 hazards, 0 VUIDs.
- [x] **Step 7: Commit** "Vulkan renderer: ray traced lights (lighting)".

### Task 4: Shadows toward lights

**Files:**
- Modify: `src/ballistica/base/graphics/vulkan/shaders/object.frag`, regenerate `shaders_spv.h`

**Interfaces:**
- Consumes: Task 3 light loop and `kRayLights`.

- [x] **Step 1: Implement.** For opaque draws (`pc.params.z == 0`), keep the 4 largest light terms (by luminance) and trace one ray each from the surface origin used by `ShadowVisibility` toward the light center with `t_max = d - core`; skip the ray when `t_max <= 0.01`. Multiply that light's term by the hit result (0 or 1). Sets `g_hit_moving` like other rays (history logic unchanged).
- [x] **Step 2: Captures.** Replay with blasts: shadows from characters and props visible in blast light; a shielded character is lit by its own shield (Review Focus 1).
- [x] **Step 3: Validation and live toggle.** Sync validation on NVIDIA: replay with lights on, MSAA 4x; live run toggling Ray Traced Lights on, off, on with `pre_hist_live.py` adapted; `BA_VULKAN_CORE13=0` run; Intel run. All 0 hazards, 0 VUIDs, 0 tracebacks.
- [x] **Step 4: Cost.** Release, replay, MAXFPS -1, `BA_RENDER_PROFILE=1`: GPU time with sun shadows only vs plus lights. Record in VULKAN.md.
- [x] **Step 5: Commit** "Vulkan renderer: shadows toward ray traced lights".

### Task 5: Docs

**Files:**
- Modify: `VULKAN.md` (env table row `BA_VULKAN_RT_LIGHTS`, settings table row, debug view value, a "### Ray traced lights" section with results; idea 4 marked done)
- Modify: spec status to "implemented" with an "As built" list of deviations; this plan's boxes checked.

- [x] **Step 1: Write docs; `grep -cP "\x{2014}"` (em dash) on changed files is 0.**
- [x] **Step 2: Final checks:** formatcode, cpplint, pylint, mypy, `tools/pcommand update_project --check`; config restored (`Ray Traced Smoothing` False, `Graphics Quality` Auto).
- [x] **Step 3: Commit** "Docs: ray traced lights".
