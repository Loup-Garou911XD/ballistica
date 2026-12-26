# Ray Traced Color Bleeding (B2) Implementation Plan

**Goal:** Light bounces once off nearby surfaces and carries their color into shadows and corners, behind an opt-in "Ray Traced Color Bleeding" setting on the Vulkan renderer.

**Architecture:** Opaque object draws record their surface (shared with reflections) and material. Between the camera's opaque and transparent passes, a half-resolution ray tracing pass gathers bounced light with a history over frames, compute passes smooth it between neighbors, and a full-screen draw scales it up along edges and blends it in, ahead of reflections.

**Tech Stack:** C++23, Vulkan 1.3 (dynamic rendering, synchronization2, ray tracing pipelines, compute), GLSL compiled by glslc into `shaders_spv.h`, Python UI (bauiv1).

**Spec:** `docs/superpowers/specs/2026-12-24-rt-color-bleeding-design.md`

## Global Constraints

- No em dashes in prose, code comments or commit messages. No mention of AI tools, no co-author trailers.
- Never commit `src/ballistica/base/base.cc`. Stage files by name and check `git show --stat` after each commit.
- Work on branch `vulkan-color-bleeding` in `/home/loup/github_fork/ballistica.worktrees/vulkan-color-bleeding`, with the main checkout's `base.cc` change applied there uncommitted. Never switch the main checkout's branch. No push or merge without the user's yes.
- Config keys and defaults: `Ray Traced Color Bleeding` false, `Ray Traced Color Bleeding Strength` 0.5 (0 to 1), `Ray Traced Color Bleeding Range` 2.0 (0.5 to 6). Environment: `BA_VULKAN_RT_COLOR_BLEEDING=0/1`.
- GL, devices without support, qualities below High and the setting off draw exactly what they draw today, with no added passes or images.
- Support: what reflections need, plus `maxColorAttachments >= 5` and `maxFragmentOutputAttachments >= 5`.
- Ray counts and history length go by earlier frames only, never by what this frame's rays hit.
- At most 1 ms of added GPU time in the replay at 1080p with default settings on the RTX 3050. Well over that at Task 5: stop and ask.
- Task 5 ends with pictures and timings for the user. Task 6 waits for their answer.
- Tests snapshot the user's `~/.ballisticakit/config.json` and restore it on exit, never touch their mods, and stop only processes they started. Pictures showing the account name are never sent.

## Review Focus

- Color bleeding on with every other ray traced effect off: the ray scene, instance rows, motion slots and last frame's camera must still be kept up. (Task 3)
- Reflections on without color bleeding, and the reverse, toggled in play: the shared surface image must survive one owner leaving. (Task 2)
- More than 64 lights: the blobs must stay as they are now while the bounce uses the first 64. (Task 3)
- Reflections with Ray Traced Lights off must not start picking up lights because color bleeding uploaded them. (Task 3)
- Something drawn over a recorded surface by a program that doesn't record: no bounce may land on it. (Task 5)

## Files

All under `src/ballistica/base/graphics/vulkan/` unless noted.

| File | Responsibility |
| --- | --- |
| Create `ray_pass_vk.h` | Helpers for passes between scopes, moved out of `ray_reflections_vk.cc`: `Barrier`, `Barriers`, `AlignUp`, the stage and access constants |
| Create `ray_surfaces_vk.cc` | The recorded surface and material images, their attachments, and the view they were drawn with |
| Create `ray_bounce_vk.cc` | Color bleeding: images, sets, pipelines, trace, smoothing, combine |
| Create `shaders/lit_hit.glsl` | `SunBlocked` and `LitHit`, moved out of `reflect.rgen` |
| Create `shaders/bounce.rgen`, `bounce_blur.comp`, `bounce_combine.frag`, `bounce_info.glsl` | Trace with history, smoothing, combine, and the packed history info they share |
| Modify `ray_reflections_vk.cc`, `ray_tracing_vk.cc`, `ray_lights_vk.cc`, `renderer_vk.cc/.h`, `shaders/object.frag`, `simple.frag`, `colorize.frag`, `reflect.rgen`, `compile_shaders.sh` | Hooks |
| Modify `base/support/app_config.cc/.h`, `base/app_adapter/app_adapter_sdl.cc`, `base/graphics/renderer/renderer.h`, `base/graphics/support/graphics_client_context.cc/.h`, `base/graphics/graphics.cc`, `base/python/methods/python_methods_base_2.cc`, `_3.cc` | Setting, support flag, debug view |
| Modify `src/assets/ba_data/python/bauiv1lib/settings/graphics.py`, `babase/_devconsolevulkan.py`, `VULKAN.md` | Rows and docs |

## How each task is tested

There are no unit tests for the renderer. Each task's test is a scripted run (`sh/run.sh` and `sh/scene.py` in the session scratchpad) with a stated number to meet. Run it before the change where it can fail, then after. "Pictures match" means at most 0.002 mean difference in any 64x64 block, in a still scene without characters. "Validation clean" means 0 errors and 0 warnings with synchronization checks on. Every task also builds release, passes cpplint and clang-format, and leaves the user's config byte for byte as it was.

---

### Task 1: Share what reflections already have

No change in what's drawn. Makes the surface image, pipeline creation and hit lighting usable by a second effect.

**Produces:**
- `ray_pass_vk.h`: the helpers named above, in `namespace ballistica::base`, inline.
- `struct RayPipelineVK { VkPipeline pipeline{}; BufferVK sbt; VkStridedDeviceAddressRegionKHR regions[4]{}; bool failed{}; };`
- `auto CreateRayPipeline_(const char* label, const uint32_t* rgen, size_t rgen_size, VkPipelineLayout layout, RayPipelineVK* out) -> bool;` with the shared miss and closest hit shaders. False sets `failed` and logs one warning starting with `label`.
- `surface_` (was `reflect_surface_`), `surface_view_proj_`, `surface_cam_`, `surface_depth_min_`, `surface_depth_max_`, `surface_view_set_` (were `reflect_*`), and `NoteSurfaceView_()` (was `NoteReflectionView_`), owned by `ray_surfaces_vk.cc`.
- `lit_hit.glsl`: `struct HitLight { vec3 to_sun; float sun_shade; int lights; bool shadow_all; };`, `bool SunBlocked(vec3 origin, vec3 to_sun)`, `vec3 LitHit(vec3 at, float far, HitLight light)`. Includers declare `scene`, `lights` and `payload` first.

- [ ] Create the branch and worktree, apply the `base.cc` change, build release. Capture reference pictures: still scene with reflections on, MSAA off and 4x.
- [ ] Move the helpers, pipeline creation, surface ownership and hit lighting as listed. Reflections call the new names.
- [ ] In `reflect.rgen`, make `NormalStep` skip neighbors by `!Reflects(weight)` instead of `surface.w == 0.0`, since Task 2 fills the surface for other draws too.
- [ ] Recompile shaders, build, capture again. Expected: pictures match in all cases, validation clean at MSAA off and 4x, reflection GPU time within 0.05 ms.
- [ ] Commit: "Vulkan ray tracing: share the surface target and hit lighting".

### Task 2: The setting, and recording materials

**Consumes:** Task 1's surface ownership.

**Produces:**
- `RayTracingSettings`: `bool bounce{}; float bounce_strength{0.5f}; float bounce_range{2.0f};`, clamped in `SetRayTracingSettings`.
- `bounce_supported_`, `BounceWanted_()`, `bounce_active_` (this frame records and traces), `SupportsRayTracedColorBleeding()` on `Renderer`, `ray_color_bleeding_supported` on the client context, `'ray_color_bleeding'` in `get_renderer_info()`.
- `material_image_` (`VK_FORMAT_R8G8B8A8_UNORM`, camera target's samples): `c` in rgb, `k` in alpha.
- Attachment slots: 0 color, 1 history, 2 weight, 3 surface, 4 material. An unused slot has a null view and `VK_FORMAT_UNDEFINED`. Attachment count: 5 with bounce, else 4 with reflections, else as now.
- `bounce_scope_`, next to `reflect_scope_`. Its `PipelineKey` bit is 56.
- Shader builds with `-DRAY_REFLECT -DRAY_BOUNCE` for object.frag (with and without history), and `-DREFLECT_TARGETS -DBOUNCE_TARGETS` for simple.frag and colorize.frag. Bounce scopes use these whether reflections are on or not. The weight is discarded where slot 2 is empty.
- Object draw flag `params.y` 16: this draw records.

- [ ] Add the config entries, `RayTracingFromAppConfig` lines, environment override, support check and client context flag. Log the effect as " color-bleeding" in the effects line.
- [ ] Add the three rows to `graphics.py` after "Ray-Traced Reflections", following `ray_reflections` and `ray_ao_radius`: labels "Ray-Traced Color Bleeding", "Color Bleeding Strength" (increment 0.05), "Color Bleeding Range" (0.5 to 6, increment 0.25). Footnote: "Nearby surfaces tint each other, mostly in shadows and corners. Needs High or Higher graphics quality." Disabled when `not info['ray_color_bleeding']`.
- [ ] Make the surface image live while either effect wants it, and the material image while color bleeding does. Clear both to 0 at the frame's first scope.
- [ ] In `Draw`, set flag 16 on the draws that go in the ray scene while `bounce_scope_`, give them motion slots, and call `NoteSurfaceView_()`.
- [ ] In object.frag's bounce build, write for flagged draws: `out_material = vec4(clamp(c.rgb, 0, 1), k)`, with `c` taken after light textures and before ray light, and `k` 1 where neither shadows nor occlusion are on. Where the draw doesn't reflect, also write the surface: `FaceNormal()`, deficit 0, motion slot with mip 0, camera distance. All other opaque builds write zeros.
- [ ] Verify with the setting off: pictures match and GPU time is within 0.05 ms of Task 1.
- [ ] Verify with it on: pictures still match, since nothing reads the targets yet. A RenderDoc-free check: temporarily output the material from object.frag in one run and look at it, then remove that.
- [ ] Verify toggling color bleeding and reflections in all four combinations in play, at MSAA off and 4x, with a resize: validation clean, and images are freed (debug log lines) when neither wants them.
- [ ] Verify the menu on the Intel chip: the three rows are greyed out.
- [ ] Commit: "Vulkan: setting and recorded materials for ray traced color bleeding".

### Task 3: Trace bounced light, with a debug view

**Consumes:** `CreateRayPipeline_`, `lit_hit.glsl`, recorded targets.

**Produces:**
- `bounce_size_`: half the camera target, rounded up.
- `bounce_history_[2]` (RGBA16F: `E` in rgb, hit share in a), `bounce_info_[2]` (RGBA16UI), `bounce_blur_[2]` (RGBA16F). This task writes history without reading it.
- `TraceBounce_(ImageVK* depth, VkSampleCountFlagBits samples, const Rect& viewport)`, called first in `CameraOpaqueDone` after `EndRendering_`.
- `ivec2 BouncePixel(ivec2 p, int frame, ivec2 size)` in `bounce_info.glsl`: the full-size pixel that half-size pixel `p` stands for, `min(2 * p + offset, size - 1)`, offsets (0,0), (1,1), (1,0), (0,1) in turn.
- Debug view `bounce`, index 5 (`kDebugViewBounce`), also `BA_VULKAN_RT_DEBUG=bounce`.
- `lights_uploaded_`: how many lights the frame's buffer holds.

- [ ] Write the scene first: white box, red box 0.3 units to its left, blue shield 1 unit to its right, on a plain map, camera still. Run it with `BA_VULKAN_RT_DEBUG=bounce` and see it fail (unknown view).
- [ ] Make everything that serves the ray scene, instance rows, motion slots and last frame's camera run while `BounceWanted_()`, not just for `ray_features_ != 0` or reflections. Grep `ray_features_`, `reflections_active_` and `HistoryWanted_` for the places.
- [ ] `SetViewLights`: upload `min(size, kMaxLights)` lights when `lights` is set and either Ray Traced Lights or color bleeding wants them. `lights_active_` keeps its present meaning (setting on, at most 64), so blobs and reflections don't change.
- [ ] `bounce.rgen`: take `BouncePixel`'s pixel, and the first sample whose surface distance isn't 0. Reject it by depth as `reflect.rgen` does. Then trace one ray, four without history: cosine-weighted around the normal, from `SequenceSample(RandomSequenceStart(p), 5 * frame + i)`, starting on the surface with the reflection rays' minimum distance and cull flags, at most `range` long.
- [ ] Each hit adds `vec4(clamp(LitHit(...), 0, 1), 1) * fade`, with `fade = (1 - (d / range)^2)^2`. Divide by the number of rays. A result that isn't finite counts as 0.
- [ ] Lights for hits: `lights_uploaded_`, whatever Ray Traced Lights says. Shadow on hits: as for reflections.
- [ ] Verify in the debug view: the white box is red on its left side only, blue on its right, with Ray Traced Lights on and again off. Nothing shows beyond the range. Every other ray traced effect off: the same picture.
- [ ] Verify 70 lights: blobs still show, no validation messages. Reflections on with Ray Traced Lights off: reflections match Task 2's.
- [ ] Record the trace's GPU time in the replay.
- [ ] Commit: "Vulkan: trace bounced light at half resolution".

### Task 4: Steady it

**Consumes:** Task 3's images and view.

**Produces:** `SmoothBounce_()`; the smoothed result in `bounce_blur_[bounce_result_]`; history that is never the smoothed one.

- [ ] Measure first, in the debug view: share of pixels changing by more than 2/255 between frames in the still scene, and lag after a slow pan (`crawl.py`, `rlag.py`). Keep the numbers.
- [ ] Info per half-size pixel: camera distance, frames (up to 16), countdown since a ray hit something moving, normal. Same packing as `PackHistoryInfo`, nearness 0.
- [ ] Read history at `p + 0.5 * (previous full-size position - current one)`, so a still camera lands on exactly one pixel. Blend the four around it, each needing `dot(normals) >= 0.9` and a distance within 1% plus what the surface's slope changes over two full-size pixels.
- [ ] Average up to 16 frames, 8 while the countdown from earlier frames runs. First-frame rays count as frames.
- [ ] Drop history when range, shadows, shadow strength, lights, the look, the viewport or the images change, and when last frame didn't trace.
- [ ] `bounce_blur.comp`, 5x5 edge-aware, up to three steps with strides 1, 2, 4. Weights: `exp(-|distance along the normal| / (0.02 * camera distance))` times `pow(max(dot(normals), 0), 32)`. Pixels with 8 or more frames skip the stride 4 step; those with 16 also skip stride 2.
- [ ] Verify: still scene at most 1% of pixels changing (shadows reached 0.94%), lag at most 0.3 px, no color past outlines at 4x size.
- [ ] Verify characters running past the red box: look for trails and grain at 4x size, and note how long tint lingers. Over about 0.1 s: lower 8 frames until it isn't.
- [ ] Validation clean at MSAA off and 4x, with a resize and a map change. Commit: "Vulkan: average and smooth bounced light".

### Task 5: Put it in the picture, then stop

**Consumes:** the smoothed result, material and surface.

**Produces:** `CombineBounce_(RenderTargetVK* target, ImageVK* depth)`, run after smoothing and before `TraceReflections_`, in its own color-only scope so it can read depth. `bounce_strength` isn't in history, so the slider acts at once.

Per full-size pixel, with `c` and `k` recorded, `E` and share `h` scaled up, strength `s`, and `lum` the usual 0.2126, 0.7152, 0.0722:

```glsl
vec3 fill = s * (1.0 - k) * c * min(E, vec3(1.0));
vec3 lit = k * c;
// The bounce's hue, held off pure colors so dark channels don't blow up.
vec3 hue = mix(vec3(1.0), E / max(max3(E), 1e-3), 0.75);
vec3 m = hue * lum(lit) / max(lum(lit * hue), 1e-4);
m = mix(vec3(1.0), min(m, vec3(2.0)), s * h);
float keep = min(1.0, min3(m));
out_color = vec4(fill + lit * (m - keep), 1.0 - keep) * sample_share;
```

(Blended with `ONE, ONE_MINUS_SRC_ALPHA`, this multiplies the lit color by `m` per channel. Add color and vignette, which aren't recorded, dim by `keep`.)

- [ ] Write the checks first and see them fail with the effect absent: the white box's left side is redder by at least 5/255 in shadow; its lit top keeps its luminance within 2/255; no pixel is brighter in luminance than in the same scene with ray traced shadows and occlusion off, by more than 2/255.
- [ ] Implement the scale-up: the four half-size pixels around, weighted bilinearly times the blur's edge weights, against the pixel each stands for. If none fits, the nearest in distance of the nine around, at weight 1 only if its normal's dot is at least 0.5, else nothing.
- [ ] Discard pixels whose depth doesn't match the recorded surface (tolerances as in `reflect.rgen`). `sample_share` is the share of samples with the same distance and normal.
- [ ] In the `bounce` debug view, write the scaled-up `E` instead, without blending.
- [ ] Verify: the three checks pass. A sprite and a shield over a recorded surface look as without the effect apart from what's behind them. Outlines are clean at MSAA off and 4x. Strength 0 matches the effect being off.
- [ ] Time it in the replay, the menu, and a heavy scene: on and off, with and without reflections, MSAA off and 4x, runs interleaved. Over 1 ms in the replay: fewer blur steps, then fewer first-frame rays, then only the strongest 8 lights per hit, measuring after each.
- [ ] Validation clean. Commit: "Vulkan: blend bounced light into the scene".
- [ ] **Stop.** Send the user before and after pictures (a character by a shadowed wall, a blast, a shield, a bright map at defaults and at full strength) and the timings, and ask about look, defaults and the time target.

### Task 6: Finish

**Consumes:** the user's answer to Task 5.

- [ ] Apply the chosen defaults in `app_config.cc`, `RayTracingSettings`, `graphics.py` and the spec.
- [ ] Failure handling. Add `TryCreateImage(...) -> bool`, which `CreateImage` wraps. If any color bleeding image fails, free them all, log one warning, and stay off until the setting, size or samples change. A failed pipeline stays off for good. `BA_VULKAN_RT_BOUNCE_FAIL=memory` and `=pipeline` force each.
- [ ] Verify both: one warning over 300 frames, the game draws as with the effect off, and after `memory` a resize tries again.
- [ ] Dev console Vulkan tab: a "Color Bleeding" section with rows for on/off, strength (0.25, 0.5, 0.75, 1) and range (1, 2, 4, 6), so any setting takes at most two clicks. Add "Bounce" to the debug views. Check it fits on a small console.
- [ ] VULKAN.md: a "Ray traced color bleeding" section (what it does, settings, cost, limits, debug switches), idea 6 marked done, Next steps updated. Spec: status and an "As built" section.
- [ ] Full validation run from the spec's Testing section, including every combination with reflections.
- [ ] One review of the whole branch, then fixes. Commit, then ask the user about merging into `vulkan-backend` and pushing. The Windows CI run comes after that push, if they want it.
