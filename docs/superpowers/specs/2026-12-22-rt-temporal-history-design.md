# Ray tracing history: soft shadows and clean ambient occlusion

Status: implemented (see "As built" at the end). Vulkan renderer only.

## Goal

Make the Vulkan renderer's ray-traced shadows soft and its ambient
occlusion free of grain, including on moving characters, by averaging
each pixel's ray results over frames.

Today each pixel traces one shadow ray and 3 to 12 occlusion rays with
fixed per-pixel noise. Shadows are hard and occlusion is visibly
dithered. Averaging over frames lets each frame trace a little
differently (a different point on the sun's disc, different occlusion
directions) and converge to a clean result.

## Decisions already made

- Approach: history is kept and blended inside the object fragment
  shader (one pass, no change to draw order), rather than a separate
  visibility buffer and composite pass, or noise improvements alone.
- MSAA landed first (commit `b397ba0ed`), so history is designed to
  work with it.
- TAA is not part of this work. The draw keys below are the hardest
  engine piece TAA would need, so they keep that option open.

## Scope

In:

1. Draw keys and per-draw motion (engine and renderer).
2. History images on the main view's camera target.
3. Shader changes: per-frame noise, soft shadows, reprojection,
   rejection, blending, extra rays where history is missing.
4. Two new settings and a wider occlusion radius range.
5. A debug view of history length.

Out:

- TAA, motion vectors for the whole image, and object motion for
  meshes whose vertices move (flag cloth, debris).
- History below High graphics quality.
- GL changes beyond ignoring the new render command.

## 1. Draw keys and per-draw motion

### Engine

- New render command `RenderCommandBuffer::Command::kMotionKey`
  carrying a 64-bit key as two ints, added at the end of the enum so
  existing command values never shift (nothing serializes them today,
  but it costs nothing).
- `RenderComponent::SetMotionKey(uint64_t key)` writes it. Every draw
  after it in the same component gets the identity `(key, n)`, where
  `n` counts draws since the key was set. A node calls it once per
  component; its individual draw calls don't change.
- Keys are `node id << 16 | component slot << 8`. Node ids
  (`Node::id()`) are stable for a node's lifetime.
- Keyed:
  - `SpazNode`: one call per component (body parts, eyes, eye lids,
    attachments), each with its own slot.
  - `PropNode`: bombs, boxes, powerups.
  - `FlagNode`: the pole. The cloth gets the pole's motion only.
- Not keyed:
  - Terrain: static, so identity motion is correct.
  - `bg_dynamics_world` debris: instanced and constantly spawning;
    gets identity (camera-only) motion and relies on rejection.
  - Shields, explosions, flashes, smoke: transparent, never written to
    history.
- `RendererGL` consumes the command and ignores it.

### Renderer

- `RendererVK` keeps a map from draw identity to model-to-world matrix
  for the current frame and the previous frame's map, swapped each
  frame. Only draws in the main view's beauty pass with ray features
  take part.
- For a keyed draw found in last frame's map, the motion matrix is
  `M = previous model * inverse(current model)` (world space to last
  frame's world space), computed on the CPU.
- A keyed draw missing from last frame's map (a new spawn) gets "no
  history". Unkeyed draws get identity motion.
- Motion matrices go into a per-frame storage buffer (one `mat4` per
  slot), bound beside the frame uniforms. Slot 0 is identity.
- The push constants are already 240 bytes, so the slot goes in the
  unused `params.w` lane of the object push constants: `0` for
  identity, `-1` for no history, otherwise the slot index (exact as a
  float well past any draw count).

Known weak spot: when a component sometimes skips a draw (a spaz's
optional hair, a blink), the draw counts after it in that component
shift for a frame and those draws get wrong motion. That fails the
depth check below and costs a frame of grain on those parts, not a
smear.

## 2. History images

### Where

- Only the main view's camera target, which exists at High and Higher
  graphics quality. Below High, the world draws straight to the
  backing in the same pass as the UI, so every UI pipeline would need
  the extra attachment; there the effects run as today, without
  history.
- Texture views and the mirrored reflection pass never get history,
  as they already get no ray features.
- Nothing exists while both ray-traced effects are off or Temporal
  Smoothing is off: no attachment, no images, no key bit.

### Images

- Two RGBA16F images the size of the camera target, alternating each
  frame between "read" (last frame's) and "write" (this frame's):
  - R: shadow visibility (0 to 1).
  - G: occlusion visibility (0 to 1).
  - B: linear view depth.
  - A: frames accumulated (0 means no data).
- About 16 MB each at 1080p.
- Recreated whenever the camera target is (size, quality, MSAA
  changes); new images start empty.

### Writing

- When history is active, beginning rendering on the camera target
  (or its MSAA twin) adds a second color attachment: the write image,
  cleared to all zeros.
- The pipeline key gets a "history attachment" bit; pipelines with it
  have two color attachments. Only opaque object draws with ray
  features write the second one; all others (blended object draws,
  background, transparent passes) have color write mask 0 on it.
- With MSAA, the second attachment is a multisampled RGBA16F image
  with the target's sample count, resolved (averaged) into the write
  image by the existing empty-scope resolve in `ResolveMultisampled_`,
  which gains a second color attachment. Averaging blurs the depth
  channel at silhouettes, which only makes the depth check stricter
  there.
- A device may allow a sample count for our RGBA8 color format but not
  for RGBA16F. `FindMSAASampleCounts_` also records the counts RGBA16F
  color attachments allow; when the current MSAA level isn't among
  them, history is off (the effects run without it, as below High
  quality). The MSAA setting itself never loses a level because of
  ray tracing.

### Reading

- The read image is bound as a second binding in the frame descriptor
  set (set 5), sampled with nearest filtering, along with the motion
  buffer as a third binding.
- `FrameUniforms` gains last frame's view-projection for the main view
  (recorded when its beauty pass begins) and a `vec4` of history
  parameters: frame index, whether history is valid, shadow cone
  tangent, and the history caps for shadows and occlusion.
- On the first frame and after the camera target is recreated,
  history is marked invalid.

## 3. Shader

All in the ray-query build of `object.frag` (and the matching uniform
block in `object.vert`).

### Noise

- With history: interleaved gradient noise offset by
  `frame index * 5.588238` in both axes, so each frame traces
  differently.
- Without history: the fixed per-pixel noise used today.

### Soft shadows

- The shadow ray aims at a uniformly sampled point on a disc
  perpendicular to the light direction, scaled by the cone tangent:
  `dir = normalize(sun + tan(angle) * (r cos(phi) t + r sin(phi) b))`,
  `r = sqrt(u)`.
- The angle comes from Shadow Softness: 0 gives today's hard shadow;
  100% is about 5 degrees.

### Reprojection and rejection

1. `prev_world = M * world` (M from the motion buffer by slot).
2. `prev_clip = prev_view_proj * prev_world`; history pixel from
   `prev_clip.xy / prev_clip.w`, matching the camera target's row
   order; expected depth `prev_clip.w`.
3. History is rejected if the slot is `-1`, history is marked invalid,
   the pixel is off screen, its A is 0, or
   `abs(stored depth - expected) > 0.03 * expected`.

### Blending

- `n = min(A + 1, cap)`, `value = mix(history, fresh, 1 / n)`.
- Caps are set from frame time each frame so history spans about
  80 ms for shadows and 160 ms for occlusion, clamped to 2 to 16
  frames. A moving shadow therefore trails by at most about 80 ms
  (the one artifact history can't avoid: the ground under a moving
  character keeps valid history while its shadow moves on).
- Written to the write image: blended shadow and occlusion, this
  frame's linear view depth, and `n`. The fragment is shaded with the
  blended values.

### Missing history

- Where history was rejected, the fragment traces twice the occlusion
  rays (at most 16) and, when softness is above 0, two shadow rays.

## 4. Settings

In the ray tracing section of Settings > Graphics:

| Row | Config key | Values | Default |
| --- | --- | --- | --- |
| Shadow Softness | `Ray Traced Shadow Softness` | 0 to 1 | 0.3 |
| Temporal Smoothing | `Ray Traced Smoothing` | on/off | on |

- Temporal Smoothing's footnote says it needs High or Higher graphics
  quality.
- Occlusion Radius's range grows to 0.25 to 3.
- Both take effect immediately, through `RayTracingSettings`, like the
  existing ray tracing settings.

## 5. Debug view

`BA_VULKAN_RT_DEBUG=history` replaces the shading of ray-traced
fragments with a color showing the history length (black for none,
up to white at the cap). Used to check that keyed draws keep their
history while moving.

## Testing

- Validation and synchronization validation on both GPUs: MSAA off and
  4x, High and Medium quality, and with `BA_VULKAN_CORE13=0`.
- Noise on the static menu: frame-to-frame variation and spatial grain
  of the shaded image, smoothing on and off.
- Motion: gameplay replay captures and the debug view; keyed
  characters keep long history and don't smear.
- Moving shadows: trailing stays short.
- GL with keyed nodes: the command is consumed and ignored, no
  warnings.
- GPU time per frame with smoothing on and off, on the RTX 3050.
- The user's config is restored after each test session.

## Compatibility

- Online play and replays: render commands are built locally each
  frame and never sent or recorded, so `kMotionKey` changes neither
  protocol.
- Configs: the new keys are additive; older builds ignore them.
- Python and mods: no API changes; Python can't issue render commands.
- C++: `SetMotionKey` is additive; headless builds never draw.
- GL: consumes and ignores the command.
- Vulkan with both effects off: unchanged.
- Visible change for current users of the effects: shadows become soft
  by default (softness 0 restores today's look) and moving shadows
  trail by up to about 80 ms with smoothing on.
- Upstream: the draw keys touch shared engine files (`spaz_node.cc`,
  `prop_node.cc`, `flag_node.cc`, the render command buffer,
  `renderer_gl.cc`), a line or two each.

## Risks

- Wrong draw counts after skipped draws (above): a frame of grain on
  some parts.
- Shadow trailing behind fast movers, bounded by the 80 ms cap.
- Memory: two RGBA16F images plus a multisampled one with MSAA (about
  66 MB at 1080p and 4x).

## As built

Differences from the design above, found while implementing:

- History stores distance to the camera, not linear view depth; the
  expected value is the distance from last frame's camera. Same check,
  no view matrix needed.
- The flag cloth isn't keyed: it's drawn in world space, so its model
  matrix is identity and a key would add nothing.
- `SetMotionKey` doesn't start drawing; the component re-emits the key
  (with its draw count in the low 8 bits) after each config it writes,
  since each config change writes a new shader command and renderers
  drop the key there. The key must follow the config values the
  shader command reads.
- History-making draws use a third build of the object fragment
  shader (`-DRAY_HISTORY`), the only one with the second output, so
  ray-traced draws in scopes without the attachment (texture views)
  write nothing to a missing attachment.
- Needs the `independentBlend` device feature (enabled when present);
  without it there's no history.
- History images are made or replaced at the end of the frame that
  needed them, so descriptor sets only change at a frame's start; that
  frame runs without history.
- A second debug view, `BA_VULKAN_RT_DEBUG=light`, shows the
  ray-traced light alone.
- Trails and ghosting at 60 fps (reported in use): the 3% distance
  check let uncovered ground take a limb's history, and receivers kept
  history while their casters moved, trailing up to the cap. Fixed
  with a 1% check, and by flagging moving ray tracing instances (custom
  index) so fragments whose rays hit them blend at most two frames and
  the next frame drops their history.
