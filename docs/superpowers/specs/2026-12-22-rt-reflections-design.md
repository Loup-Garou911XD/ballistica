# Ray traced reflections and hit data (part B1)

Status: approved design, not started.

Part B of the ray tracing follow-ups (VULKAN.md ideas 5 and 6) is split
in two specs. This one (B1) builds hit data, so a ray can tell what it
hit, and the first feature that uses it: reflections that show the
actual scene. One-bounce color bleeding (B2) gets its own spec after
this one ships and reuses the hit data and pipeline built here.

## Intent

- Goal: more realism on GPUs that can afford it. Shiny things reflect
  the actual scene (characters, bombs and blasts in floors, props and
  each other) instead of a fixed cube map.
- Constraints: an opt-in toggle, off by default. GL, devices without
  support, and the toggle off draw exactly what they draw today.
- Success: visibly real reflections on the RTX 3050, clean validation
  (sync validation included), and a measured cost that keeps high frame
  rates.

## Decisions made while designing

- Scope: every draw that reflects today (has a cube map reflection)
  gets traced reflections, not only strong reflectors or floors.
- Blur: each reflection type maps to a roughness; rays jitter within
  that cone and the result is smoothed over frames. Crisp types barely
  jitter and keep little history.
- Hit look: the full material (texture, color and tint, colorize masks,
  add color, the hit's own cube map reflection), lit by the frame's
  ambient, a traced sun shadow and the ray traced lights.
- Architecture: a separate trace pass using the ray tracing pipeline
  (VK_KHR_ray_tracing_pipeline: ray generation, closest hit and miss
  shaders), not ray queries inside the object shader. Per-ray cost is
  about the same either way; the pass makes a later switch to half
  resolution a contained change, and the pipeline's any-hit shaders
  serve part C (see-through blockers) and B2.

## Architecture and data flow

1. Toggle: "Ray Traced Reflections" config key (default false), env
   `BA_VULKAN_RT_REFLECTIONS`, settings row "Ray-Traced Reflections" in
   Settings > Graphics after "Ray-Traced Lights". It needs ray tracing
   (as today), the ray tracing pipeline extension, and descriptor
   indexing (runtime arrays, non-uniform sampled image indexing,
   partially bound and update-after-bind sampled images). Without them
   the row is greyed out and the feature stays off.
2. Beauty pass: main-view object draws with a reflection (not texture
   views, not the mirrored floor sub-pass) skip their cube map sample
   and write two extra color attachments:
   - Reflection target (RGBA8): rgb is what the cube map sample would
     have been multiplied by (reflection color times strength times
     the shader's add factor); a is the reflection type.
   - Normal and motion target (RGBA16F): the world normal (octahedral,
     rg) and the pixel's previous-frame screen position (ba, as the
     ray history already computes it).
   Draws that don't reflect write zero to both. With MSAA both are
   multisampled and resolved like the color. Position comes from the
   depth buffer (resolved with sample zero under MSAA).
3. Trace pass, after the beauty pass resolve: a ray generation shader,
   one ray per pixel to start. For each pixel with a nonzero
   reflection weight it rebuilds the world position, jitters a ray
   around the mirror direction by the type's roughness and traces it.
   Closest hit shades the hit (below); miss samples that pixel's cube
   map (the type's cube texture). The sun shadow ray for a hit is cast
   from the ray generation shader after the hit returns, so shaders
   never nest (max recursion depth 1).
4. Smoothing: the result blends with a reflection history image at the
   pixel's previous screen position. History length by type: up to 16
   frames for soft and char, 8 for powerup and sharp, 4 for sharper, 2
   for sharpest. A hit on an instance flagged moving caps the pixel at
   2 frames. Depth or normal changes reset it, as in the shadow
   history.
5. Combine: a full-screen step after the trace pass and before blur and
   other post effects adds reflection weight times the smoothed result
   to the color.

## Hit data

- Instance table: one row per scene instance, std430, about 160 bytes,
  in a per-frame storage buffer with the same capacity and growth as
  the instance buffer. `AddRayInstance_` writes it from the material of
  the draw being recorded:
  - buffer addresses: positions and normals, UVs (split meshes keep UVs
    in their static buffer), indices, with strides and offsets, the
    vertex layout and the index size;
  - program kind: object, simple, other;
  - texture slots: color, colorize mask, cube map;
  - colors: draw color, add color, colorize colors, reflection color
    and strength;
  - flags: moving, premultiplied, takes light/shadow.
  The instance's custom index (24 bits) becomes its row; the moving
  flag moves from the custom index into the row.
- Texture slots: every 2D texture gets a permanent slot in one array
  (up to 4096) when uploaded, cube maps in a second small array. Slots
  are freed through the deferred delete, so a frame in flight never
  reads a replaced texture. Slot 0 is white. When the array is full,
  new textures get slot 0 (reflections only; logged once).
- Hit shading (closest hit): interpolate UV and normal from the
  triangle's vertices, normal to world space with the instance
  transform, read the row, sample textures at a mip chosen from ray
  length and pixel footprint. The object material math (color,
  colorize, add color, the hit's own cube map reflection) moves into
  one shared GLSL include used by `object.frag` and the hit shader.
  Simple-program hits get texture times color; others get the row's
  color.
- Lighting at a hit: the frame's ambient and tint, times the sun shadow
  (one ray toward the sun: lit, or the game's shadow darkness), plus
  the ray traced lights when that toggle is on (no shadow rays). The
  main view's screen-space light/shadow images can't be read at a hit,
  so terrain blob shadows don't appear in reflections; the traced sun
  shadow replaces them.

## Fallbacks and edge cases

- Decided once per frame, before the beauty pass, like the ray traced
  lights: a frame either samples cube maps everywhere or writes the
  reflection targets and traces. Toggling in play never leaves a frame
  with neither.
- Texture views and the mirrored floor sub-pass keep cube maps.
- Hockey Stadium's mirrored floor pass stays as it is (out of scope:
  replacing it needs the floor's see-through blending reworked).
- Transparent draws aren't in the ray scene; they don't appear in
  reflections, as they don't cast traced shadows today.
- Meshes left out of the scene (rebuilt too often) don't appear in
  reflections; the ray continues past them.

## Debug

- `BA_VULKAN_RT_DEBUG=reflections` shows the smoothed traced result
  alone.

## Testing

No unit test harness for the renderer; gates are captures, validation
logs and the GPU profiler, as for earlier parts.

- Off: still-scene and replay captures match today on GL and Vulkan.
- On: a still scene with a shiny powerup box, TNT and a character next
  to it. The character shows in the box; areas whose rays miss match
  the cube map within a tolerance; the debug view shows the scene.
- Sync validation: 4x MSAA, toggled in play, the replay, Vulkan 1.1/1.2
  path, Intel (row greyed out, feature off).
- Cost: replay at 1080p with BA_RENDER_PROFILE. Above 2 ms of added GPU
  time per frame, half-resolution tracing becomes the next task; below,
  it stays a later option.

## Later

- Half-resolution tracing with an edge-aware upscale in the combine.
- B2: one-bounce color bleeding on the same hit data and pipeline.
- Part C: any-hit shaders for see-through blockers and tinted shadows.
