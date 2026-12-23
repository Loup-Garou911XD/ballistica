# Ray traced reflections and hit data (part B1)

Status: implemented. The sections below are the approved design; "As
built" at the end lists where the result differs. Results, costs and
known limits are in VULKAN.md, "Ray traced reflections".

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
  light/shadow images aren't read at a hit, so blob shadows and blob
  lights don't appear in reflections; the traced sun shadow replaces
  the former. (Corrected: this said the images are screen-space and so
  can't be read there. They are projected from the light's view, so a
  hit could sample them; see "Later".)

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
- Blob lights at hits: with ray traced lights off, sample the light
  textures where a ray hit, so blob lights show in reflections. The blob
  shadows in them would double the traced sun shadow, so those need
  leaving out.

## As built

Where the result differs from the design above, or settles what it left
open:

- Support also needs `descriptorBindingUpdateUnusedWhilePending`,
  `independentBlend` and descriptor limits that fit the two texture
  arrays.
- Reflections need the camera target, so High or Higher quality. Below
  that, and in the first frame after switching on, a resize or an MSAA
  change, frames keep cube maps everywhere.
- The ray scene only has opaque draws of the object program from the
  main world's beauty pass, so the "simple" and "other" programs never
  come up at a hit, and the background isn't reflected. Neither are
  blast flashes, which the intent above names: they're transparent. With
  ray traced lights on, a blast's light does show on what rays hit.
- Targets: the weight is RGBA16F and its alpha also holds the cube map's
  slot. The second target is RGBA32F and holds the normal, the motion
  slot, the cube map's mip level, the camera distance and the color's
  deficit (how far below black the color came out, which the color
  target clamps away). Ray generation works out last frame's position
  itself. Its distance check against the depth buffer backs up the zeros
  that other opaque draws write.
- MSAA: the targets and depth aren't resolved. The trace runs for the
  first sample that reflects, not sample 0, and scales the result by the
  share of samples that show the same surface. That share is an average,
  so outlines aren't quite as smooth as with reflections off (0.109
  against 0.086 pixels off a smooth curve, on one edge).
- Trace and combine run between the camera's opaque and transparent
  passes (`Renderer::CameraOpaqueDone`), so transparent draws land on top
  of reflections.
- Misses: ray generation, not the miss shader, samples the cube map,
  straight along the mirror direction and at the draw's own mip level.
  Only the share of rays that missed is averaged over frames.
- Hits don't use the cube map's weight as it is, which turned surfaces
  white. Their strength is Schlick's Fresnel from a face-on value per
  type (char and soft 0.1, powerup and sharp 0.2, sharper 0.25, sharpest
  0.3) times the draw's reflection color. A reflection scale above 1
  counts as 1, so it never raises the strength above the type's Fresnel;
  one below 1 lowers it (facing the viewer, a TNT box reflects about 2%
  and Spaz about 1%).
- The combine isn't a plain add: hits take away as much of the surface's
  own color as their strength. Misses only add, as the draw would have.
- Lighting at a hit: the ambient is the light textures' neutral value,
  times the tint. With ray traced shadows on, the sun's shadow falls on
  every hit; with them off, only on hits that take the light textures.
  There's no occlusion or vignette.
- Cone half-angles in radians: char and soft 0.35, powerup 0.12, sharp
  0.08, sharper 0.04, sharpest 0.01.
- More than one ray in some pixels: up to 4 (2 for sharper, 1 for
  sharpest) without history, while something moving is in view, and on
  bright cube map highlights that some of the rays miss into.
- Ray count and history length go by earlier frames only, never by what
  this frame's rays hit: that would count hits and misses differently
  and fade out small moving things. So the cap of 2 frames for moving
  hits starts the frame after the hit. It holds for 16 frames, and also
  spreads to pixels 3 to 15 pixels around the hit.
- History also gets shorter the faster a reflection turns, on spinning
  boxes or as the camera moves.
- History keeps what rays hit before strength and weight apply, so only
  that is ever old. It doesn't depend on the Temporal Smoothing setting.
- Cost: 0.61 ms added in the replay at 1080p (0.75 ms with MSAA 4x), so
  half resolution stays a later option.
- More debugging help: the dev console's Vulkan tab switches the
  reflections view in play, and `BA_VULKAN_RT_REFLECT_MISS`,
  `BA_VULKAN_RT_REFLECT_DEBUG_WEIGHT` and (debug builds)
  `BA_VULKAN_RT_SLOT_STRESS` are described in VULKAN.md.
