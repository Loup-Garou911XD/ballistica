# Ray traced color bleeding (part B2)

Status: implemented. "As built" at the end lists what changed.

Idea 6 in VULKAN.md: light bounces once off nearby surfaces and carries
their color. Builds on the hit data and ray tracing pipeline from
`2026-12-22-rt-reflections-design.md` (part B1).

## Intent

- Goal: shadows and corners pick up color from what's around them. A red
  character tints the floor beside it, a blast's glow reaches into dark
  places.
- Constraints: an opt-in toggle, off by default. GL, devices without
  support and the toggle off draw exactly what they draw today.
- Success: visible in play at the defaults, free of crawling grain,
  trails and leaks over outlines, clean validation, and at most 1 ms of
  added GPU time in the gameplay replay at 1080p on the RTX 3050 Laptop
  with default settings. If the first complete version is well over
  that, stop and ask.

## Decisions made while designing

- Amount: adjustable strength and range, subtle and close by default.
- Look: bounced light mainly fills what ray traced shadows and occlusion
  darkened. Fully lit surfaces get a shift in hue at about the same
  brightness. The game's textures are drawn close to fully lit, so light
  added everywhere would wash bright maps out.
- Architecture: a separate half-resolution pass with smoothing over
  frames and between neighbors. Rejected: tracing in the object shader
  (every pixel traces, and it can't be smoothed with its neighbors) and a
  grid of light probes (too coarse for characters, leaks through walls).
- Lights: shields, blasts, flags and fuses spread bounced color whether
  Ray Traced Lights is on or off. That setting only controls their direct
  light and shadows.
- Shields' own bubbles aren't hit. Their light already stands for them,
  so it would count twice, and characters stand inside them.

## Settings

| Row | Config key | Values | Default |
| --- | --- | --- | --- |
| Ray-Traced Color Bleeding | `Ray Traced Color Bleeding` | on/off | off |
| Color Bleeding Strength | `Ray Traced Color Bleeding Strength` | 0 to 3 | 1.0 |
| Color Bleeding Range | `Ray Traced Color Bleeding Range` | 0.5 to 6 world units | 2.0 |

- In Settings > Graphics and the dev console's Vulkan tab, applied at
  once. The default strength and range are starting points, to be settled
  with pictures.
- `BA_VULKAN_RT_COLOR_BLEEDING=0/1` overrides the toggle for testing, as
  the other effects' variables do.
- Needs what reflections need, five color attachments
  (`maxColorAttachments` and `maxFragmentOutputAttachments`; Vulkan only
  promises four) and High or Higher quality. Greyed out with a note where
  the device can't do it.
- Averages over frames whatever Temporal Smoothing says.

## What is drawn

For a surface with color `c` (light and blob shadows applied, before ray
traced shadow and occlusion), ray light `k` (their combined multiplier, 1
with both off), strength `s` and bounced light `E`:

- `E` is the average over a cosine-weighted hemisphere of what rays hit
  within the range: the hit's lit color, fading to 0 at the range. Misses
  are 0, so open places keep today's look.
- Fill: adds `(1 - k) * c * min(s * E, 1)`. The result
  can't be brighter than `c`, the surface with neither shadow nor
  occlusion.
- Tint: moves the lit part, `k * c`, toward `E`'s hue at the same
  luminance, by `s` times the share of rays that hit something (weighted
  by the same fade), at most 1.
- Both go out in one blend, `ONE, ONE_MINUS_SRC_ALPHA`, as reflections
  combine: alpha takes away what the tint replaces.

Receivers: the main view's opaque object draws. Emitters: what's in the
ray scene (the same draws), lit by the sun with its shadow ray and by the
frame's lights without shadows. Not smoke, sprites, shields or the
background. Surfaces seen in reflections don't show bounced light.

## Passes

Between the camera's opaque and transparent passes
(`Renderer::CameraOpaqueDone`), ahead of the reflection combine:

1. Record. Opaque object draws write two attachments:
   - Surface (RGBA32F), the one reflections use: normal, motion slot,
     distance. While this effect is on every such draw fills it, not only
     reflecting ones; the weight target alone says what reflects.
   - Material (RGBA8): `c`, and `k` in alpha.
   Shared with reflections, so either effect works without the other, and
   both together record surfaces once.
2. Trace, at half the width and height (rounded up). Each pixel stands
   for one of its four full-size ones, taken in turn over the frames.
   One ray a frame, up to four where there's no history. Its own ray
   generation shader, with reflections' closest hit and miss shaders.
   Directions follow the R2 sequence from a random start per pixel
   (`RandomSequenceStart`).
3. Average over frames: found again by the draw's motion and last frame's
   camera, blended from the four pixels around the point, each checked by
   distance (1%) and normal, as reflections do. Up to 16 frames, and
   about 8 near hits that moved lately. How many rays a pixel takes and
   how long its history is go by earlier frames only.
4. Smooth between neighbors: up to three edge-aware blur steps, weighted
   by distance and normal, wider where history is short. The unsmoothed
   average is what's kept as history, so blur doesn't build up.
5. Combine, at full size: each pixel blends the half-size pixels around
   it that have its distance and normal, then applies "What is drawn".
   With MSAA it runs once per pixel, scaled by the share of samples that
   show the surface, as for reflections.

The frame's lights get uploaded whenever this effect or Ray Traced Lights
wants them; only the latter turns off the blobs. Past 64 lights the blobs
stay, as now, and the bounce uses the first 64.

## Cost

Estimated memory at 1080p, freed while the setting is off:

| | Alone | With reflections already on |
| --- | --- | --- |
| No MSAA | 63 MiB | 32 MiB more |
| MSAA 4x | 182 MiB | 55 MiB more |

(Material 4 bytes a sample, surface 16 a sample, half-size images 12
bytes per full-size pixel. Reflections already have the surface.)

If it's over the time target: fewer blur steps first, then fewer extra
rays, then hits taking only the strongest few lights.

## When something fails

| Situation | Result |
| --- | --- |
| Device lacks a feature or enough attachments | Greyed out, nothing is made |
| Below High quality | Nothing runs or is allocated |
| Pipeline creation fails | One warning, stays off, no retry each frame |
| Out of memory for its images | One warning, off until the setting or the target's size or samples change |
| Resize, MSAA change, map change, camera cut | History is dropped and builds up again |
| Values that aren't finite | Count as no light and never enter history |

## Known limits, by design

- One bounce.
- A faint tint can linger for about a tenth of a second behind a running
  character. Judged by eye, shortened if it shows.
- Light from a blast comes and goes over a few frames.

## Testing

No unit tests: gates are captures, validation logs and the profiler, as
for reflections. Tests run on a snapshot of the user's config, restored
after each run.

- Off: pictures match the build before within 0.002 per screen region,
  and GPU time is unchanged.
- Color: a white box by a red one turns red on the facing side only; a
  lit surface keeps its luminance; a filled shadow stays at or below the
  unshadowed surface.
- Still scene: changes between frames measured as for the shadow fix.
- Slow pan, stopped: the bounced color's lag behind its surface.
- Running characters: trails and grain by eye, at 4x size.
- Outlines: no color across them, MSAA off and 4x.
- Shields and blasts, with Ray Traced Lights on and off; 64 lights at
  once.
- Cost: replay, menu, and a heavy scene; with and without reflections,
  MSAA off and 4x.
- Validation with synchronization checks: play, toggling, resizing, map
  changes, MSAA changes, every combination with reflections, Intel
  (greyed out), and both forced failures.
- Windows CI: builds and starts only; it has no ray tracing.

## Build order

1. Settings, support check, recorded surfaces. Nothing visible.
2. Trace, with a `bounce` debug view.
3. Averaging over frames, then smoothing between neighbors.
4. Combine. Stop here with pictures and timings for the user to judge the
   look and the time target.
5. Tuning, dev console rows, VULKAN.md, full validation.

## Not included

More than one bounce, bounced light in reflections, light from smoke or
other transparent things, and using the neighbor smoothing on shadows.

## As built

- Strength goes to 3 and starts at 1. At the first defaults (0 to 1, 0.5)
  the effect was hard to see. Capping the boosted light keeps filled
  shadows no brighter than the unshadowed surface.
- Smoothing is two 3x3 steps, 1 and 3 pixels apart, for every pixel,
  instead of up to three wider ones by length of history. That took 1.5 ms
  off a fight. The bounce view alone changes a little more between frames
  (1.7% of pixels, against a goal of 1%); at half strength the picture
  changed no more than with the effect off.
- Both later passes skip pixels with no bounced light near them.
- Cost: 1.1 to 1.7 ms at 1080p, over the 1 ms target. Accepted for now.
  Timed in staged scenes, not the gameplay replay, which was lost.
- Dark colors get little of the tint. It dims what a draw adds on top
  (shine, glow), which on black surfaces is all there is to see.
- Only the trace's and the smoothing's pipelines fail softly. The
  combine's is made as every other graphics pipeline is.
