# Ray traced dynamic lights (Vulkan)

Status: implemented (see "As built" at the end).

Part A of three ray tracing follow-ups (A: dynamic lights; B: hit data,
reflections and color bleeding; C: see-through blockers and tinted
shadows). B and C get their own specs.

## Goal

Blasts, shields, fuses and other `light` nodes light the scene as real
point lights on the ray-traced Vulkan path: surfaces facing a light get
its light and the far side stays dark, and characters and props cast
shadows from them. Behind a new toggle, off by default. With it off,
and on GL or devices without ray tracing, nothing changes.

## Today

Lights aren't lights to the renderer. `LightNode`, `ShieldNode` and the
fuse glow in `BombNode` call `RenderView::DrawBlotchSoft` (into the
light/shadow pass, terrain) and `DrawBlotchSoftObj` (into the light
pass, objects), which add soft discs to two low-resolution textures
projected from above. The object shader adds those textures to its
color. Height barely matters, there's no facing, and the light is as
blurry as the texture.

## Engine (shared with GL)

- `RenderView::DrawLight(position, radius, color, object_scale, core)`
  replaces the blob calls in `LightNode`, `ShieldNode` and `BombNode`.
  It does two things:
  - Records a `LightDef` (position, radius, color, object_scale, core)
    in a per-frame list on `FrameDef`.
  - Draws the same two blobs as today (same sizes, colors and passes),
    but in their own batches, preceded by a new render command
    `kLightBlobs` and followed by its end.
- `radius` is the blob size the caller used (for a light node,
  `20 * radius * s_scale`). `color` is the light's brightness and color
  without the height fade (`shadow_` density), since real lights fall
  off with distance anyway; the blobs keep the faded values.
- `object_scale` is the object blob's brightness relative to the terrain
  blob: 1 for light nodes and fuses, 0.4 for shields.
- `core` is where shadow rays stop short of the light: a shield's inner
  radius (`0.6 * radius * r_scale`), 0.1 for fuses, 0.3 for light nodes
  (often attached inside a bomb or flag).
- `kLightBlobs` takes one int: 1 opens a run of light blobs, 0 closes
  it. It goes last in the `Command` enum. GL reads and ignores it, so GL
  draws exactly what it draws now.
- Other `DrawBlotchSoft` callers are unchanged and are not lights.

Render commands and frame defs are never sent or saved, so netplay and
replays are unaffected. Python and mods keep using `light` nodes.

## Vulkan renderer

- **Light buffer.** Each frame the renderer copies the list into a
  per-frame storage buffer of up to 64 lights (frame descriptor set,
  next free binding; the set only exists with ray tracing). With more
  than 64 lights the frame falls back to blobs.
- **Blobs.** When lights are on for the frame (setting on, ray tracing
  active, list fits), draws inside a `kLightBlobs` run are skipped.
  Otherwise they draw as before.
- **Which draws.** All object draws, including terrain and transparent
  object draws outside the ray scene, add the lights. The object shader
  is the only one reading the light textures, so sprites and smoke are
  unaffected.
- **Lighting.** For each light in range, in light-texture units, added
  to the sampled light texture before the existing combine step (so
  colorize, add color, vignette and the rest are unchanged):
  - falloff: the blob texture's radial profile over 3D distance divided
    by the light's radius;
  - facing: `max(dot(n, l), 0)`; a surface facing the light head on
    gets what the blob gave at its center;
  - draws using the object light texture multiply by `object_scale`.
- **Shadows.** Opaque ray-traced draws trace one ray to each of the
  pixel's 4 strongest lights (by contribution), ending at
  `distance - core`. Hard shadows to the light's center: no jitter and
  no history, so no grain and no trails. Weaker lights light without a
  shadow.
- **Pipelines.** New feature bit `kObjectRayLights` and spec constant
  `kRayLights`; the pipeline key's feature field grows from 7 to 8 bits.
- **Debug.** `BA_VULKAN_RT_DEBUG=lights` shows only the dynamic
  lighting with its shadows.

## Settings

- Settings > Graphics row "Ray Traced Lights" under the ambient
  occlusion rows, footnote "Blasts, shields and other lights cast
  shadows and light the side facing them." Off by default; greyed out
  with the existing note without ray tracing; works at any quality.
- Config key `Ray Traced Lights` (bool, default false), read with the
  other ray tracing settings. `BA_VULKAN_RT_LIGHTS=1` overrides it.
- Switchable in play: on selects the shader variant; off brings the
  blobs back the next frame.

## Testing

- Menu and a replay with blasts and shields: mean frame brightness
  within about 0.02 of the blob version; captures show facing and
  shadows from blasts. Debug view for the lights alone.
- GL plays the replay unchanged.
- Validation and sync validation clean on the RTX 3050 with lights on,
  off and toggled in play, with MSAA 4x, and on the 1.1/1.2 path. Intel
  (no ray tracing) clean, row greyed out.
- GPU time on the blast replay, lights off and on; expect 10 to 25% over
  sun shadows alone, staying well above 60 fps.
- cpplint, formatcode, pylint, mypy, update_project --check.

## Deferred alternative: subtract what's blocked

Kept to build and compare later, for example if real lights look too
different from the tuned maps. Keep the blobs; per pixel, for the
nearest few lights, the shader works out that light's share using the
same soft falloff texture, traces one ray toward it, and removes the
share that's blocked.

- Where nothing is in the way, lighting looks exactly as today, so maps
  and modes keep their tuned look.
- Rays stop short of a light's center (the same `core`), so a shield or
  fuse glow isn't shadowed by its carrier but is blocked by other
  characters and props.
- Uses the existing smoothing history, with the same rule that drops
  history near moving things.

It would reuse this design's light list and `kLightBlobs` tagging
unchanged.

## As built

- Falloff is over horizontal distance, as the blobs had it, not 3D
  distance: over 3D distance, lights hovering 0.6 to 1 unit up lit the
  ground under them at about a third of the blob (scene mean 0.442
  against 0.456; horizontal gives 0.452). Facing still uses the 3D
  direction.
- Since falloff is horizontal, the light's color keeps the blob's
  height fade (the spec dropped it only because 3D falloff would have
  covered height).
- Facing is relative to flat ground: `min(max(N.L + 0.5, 0) /
  max(L.y + 0.5, 0.05), 1)`. Ground gets just what the blob gave it,
  the side toward a light keeps it and the far side goes dark; facing
  never brightens past the blob.
- Light nodes' core is 1.0, not 0.3: light nodes ride inside
  characters (the Chosen One's), and with 0.3 the character's body
  shadowed its own glow onto the ground. Facing also fades out inside
  the core (smoothstep from half the core to the core), so the carrier
  gets the glow the blob gave it.
- Lights reach every main-view object draw that takes the light
  textures, floor reflections and background passes included (their
  blobs are skipped too); only the beauty pass's ray-traced draws trace
  shadows, and reflections skip facing. Push `params.y` carries flags:
  1 object light texture, 2 no shadow rays, 4 no facing.
- The falloff is a fit of the blob texture,
  `0.94 * exp(-3.4 t) * (1 - t^4)` (within 0.013), rather than a texture
  read.
- `kLightBlobs` is put once after a component's config and ends at the
  next shader command (no closing value).
- Only draws that take the light textures get lights, as with the
  blobs. History is only attached when shadows or occlusion are on.
- Light shadow rays don't mark history as moving (they have none).
