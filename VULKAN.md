# Vulkan renderer

Work-in-progress Vulkan backend for Ballistica, developed on the
`vulkan-backend` branch. OpenGL stays the default renderer; Vulkan is
opt-in at build time and at run time.

## Status

Milestone 1 is done: the Vulkan backend boots on Linux under SDL,
presents through a swapchain, and draws the UI and gameplay.

Milestone 2 (real shaders) is done: the object program, with lights
and shadows, colorize, add color, reflections and vignette, for every
object shading type, and every simple shading type: colorize and masks, text shadows, flatness,
text glow, glow, uv2 fade and layered masks. Sprites (including the
light and shadow blobs in the light buffers) and smoke draw too. High
and Higher quality work: the camera buffer, its blur chain,
post-processing (depth of field, distortion, eyes), shields, and
overlay sprites and smoke.

Verified on Linux (NVIDIA RTX 3050 Laptop, Mesa Intel Iris Xe also
present), Vulkan 1.4 drivers, validation layers on, no validation
errors:

- Main menu, UI, text and 3D gameplay (stress test with bots), at
  Medium and Higher quality, including shields, explosions, smoke and
  reflections (the menu stage matches GL's brightness to within 0.01).
- Fullscreen toggle and window resizes (swapchain recreation).
- Automation screenshots (PNG, JPG, sequences), window size get/set.

## Using it

Build: CMake option `BALLISTICA_VULKAN` (`AUTO` by default, also `ON`
or `OFF`). `AUTO` builds the backend when `find_package(Vulkan)`
succeeds; `ON` makes a missing SDK a configure error. Skipped for
`PORTABLE` builds. When enabled it defines `BA_ENABLE_VULKAN=1`.

Run-time environment variables:

| Variable | Meaning |
| --- | --- |
| `BA_RENDERER=vulkan` | Use the Vulkan renderer (otherwise GL). |
| `BA_VULKAN_VALIDATION=0/1` | Validation layer; defaults on in debug builds when installed. |
| `BA_VULKAN_DEVICE=<index>` | Pick a physical device instead of the automatic choice. |
| `BA_AUTOMATION_LOCAL=1` | Local only, see below. Turns on the automation capture subsystem. |

Graphics log output (device choice, texture compression, validation
messages) goes to the `ba.gfx` logger; `BA_LOG_LEVELS="ba.gfx=DEBUG"`
shows all of it.

## Layout

- `src/ballistica/base/graphics/vulkan/renderer_vk.{h,cc}`: the
  renderer (`RendererVK`, a `Renderer` subclass) with its texture,
  mesh, render-target and render-view data classes nested inside.
- `src/ballistica/base/graphics/vulkan/vma_impl.cc`: the one
  translation unit that compiles VulkanMemoryAllocator.
- `src/ballistica/base/graphics/vulkan/shaders/`: GLSL sources and
  `compile_shaders.sh`, which runs `glslc` and regenerates
  `../shaders_spv.h` (laid out for cpplint and clang-format, so
  `make check` and format passes leave it alone). The SPIR-V is
  checked in so builds don't need shaderc.
- `src/external/vulkan_memory_allocator/vk_mem_alloc.h`: VMA 3.3.0
  (MIT), vendored, and included as `external/...` like the other
  vendored headers.
- SDL glue in `app_adapter_sdl.{h,cc}`; a `Renderer::ReadBackFrame`
  virtual in `renderer/renderer.h` that automation screenshots use.

## Decisions

### Renderer selection

- GL stays the default. Vulkan needs both the build flag and
  `BA_RENDERER=vulkan`, so nothing changes for anyone who doesn't ask
  for it.
- The SDL adapter creates the window with `SDL_WINDOW_VULKAN` instead
  of `SDL_WINDOW_OPENGL`, skips GL context creation, and hands the
  renderer a `SurfaceProvider` (instance extensions plus a
  create-surface callback). The renderer owns the instance, device and
  swapchain, so it doesn't depend on SDL directly.
- The renderer presents at the end of each frame itself;
  `SwapBuffers_` is a no-op for Vulkan, and vsync goes to
  `RendererVK::SetVSync`, which picks the swapchain present mode (FIFO,
  IMMEDIATE/MAILBOX, FIFO_RELAXED).

### Vulkan feature baseline

- Vulkan 1.3 is required, with dynamic rendering (no `VkRenderPass` or
  `VkFramebuffer` objects), synchronization2 barriers, and core
  extended dynamic state for cull mode, front face, depth test, depth
  write, depth compare, viewport and scissor. This keeps the pipeline
  count small and matches how the GL renderer flips state.
- Discrete GPUs are preferred. Anisotropic filtering and BC, ETC2 and
  ASTC texture compression are enabled when available, and the
  supported set is reported to the graphics server so the asset
  system picks matching variants (BC gives S3TC+BPTC, the
  `desktop_v1` variant).
- Memory goes through VMA. All meshes use host-visible mapped buffers
  for now; staging to device-local memory can come later.

### Frame structure

- Two frames in flight, each with its own fence, command buffer and
  image-available semaphore. Render-finished semaphores are per
  swapchain image. Resources freed mid-frame go on a deferred-delete
  queue: plain records of the handles to destroy, kept in frame order
  so finished ones pop off the front (no per-delete allocations, which
  matters since dynamic meshes re-upload every frame).
- Within a frame, the bound pipeline, descriptor set and vertex and
  index buffers are tracked so repeated draws skip rebinding.
- The swapchain is rebuilt when it is out of date or the window size
  differs from the size it was last built for. Comparing against the
  built-for size rather than the extent the OS handed back avoids
  rebuilding every frame while the two briefly disagree.
- Right after a resize the frame may still be laid out for the old
  size; blits clamp their regions to the real image bounds, so that one
  frame comes out slightly squashed or stretched instead of writing out
  of bounds (which caused a device-lost before the fix). The OS resizes
  asynchronously, so this can't be avoided by syncing; the GL default
  framebuffer clips the same way silently.

### Matching GL behavior

- The engine builds GL-style matrices. Clip-space depth is remapped
  from GL's [-1, 1] to Vulkan's [0, 1] in the vertex shader
  (`z' = 0.5z + 0.5w`), so the matrix is uploaded unchanged.
- Orientation: the swapchain is drawn with a negative-height viewport
  (y flipped) and counter-clockwise front faces; offscreen targets are
  stored bottom-up like GL FBOs, with a positive viewport and
  clockwise front faces. Scissor y is flipped only for the screen, and
  blits flip rows when going from offscreen to the screen.
- Offscreen color images stay in `SHADER_READ_ONLY_OPTIMAL` whenever
  they aren't being rendered into, so any target can be sampled
  without extra bookkeeping.
- Blend, cull and depth rules follow the GL renderer: premultiplied
  blending is ONE / ONE_MINUS_SRC_ALPHA, otherwise SRC_ALPHA /
  ONE_MINUS_SRC_ALPHA; depth compare is LESS, or LEQUAL when drawing at
  equal depth; double-sided means no culling; flip-cull-face swaps back
  and front culling.
- Pipelines are keyed on shader program, vertex layout, blend mode,
  primitive type and the color and depth formats.

### Milestone 1 scope cuts

- Shading types without a ported program draw with the simple "color
  times texture" one. Special VR shading is skipped; debug drawing is
  parsed but not drawn.
- Command-buffer parsing is table-driven: each shading type only has
  to consume the right number of ints, floats, textures, meshes and
  mesh-datas from the render command buffer's separate streams.
- Uncompressed textures (RGB888, 4444, 565) are expanded to RGBA8 on
  the CPU, with mips generated by `vkCmdBlitImage` (all six faces at
  once for cube maps).
- 8-bit mesh indices are widened to 16-bit.
- Auto graphics quality reports Higher, as GL does on desktop; auto
  texture quality reports High.

### Shader programs

- Ten programs so far, in `shaders/`:
  - `simple`: color times texture.
  - `object`: GL's `ProgramObjectGL`.
  - `colorize`: GL's simple program with colorize and an optional mask.
  - `fx`: GL's simple program with flatness, drop shadow, text glow,
    glow and uv2 fade, picked by mode flags (uniform branches). It's
    the only program that reads uv2; layouts without one feed it uv.
  - `layered`: GL's layered-mask program.
  - `sprite`: GL's sprite program; expands each vertex from the
    sprite's center to its corner, camera-aligned when asked.
  - `smoke`: GL's smoke program; its overlay mode lights puffs from
    the blurred camera buffer and fades them behind scene depth.
  - `blur`: one step of the camera buffer's blur chain.
  - `post_process`: GL's post-process program (depth of field, plus
    the distortion and eyes variants, picked by flags).
  - `shield`: GL's shield program, glowing where shields cut through
    the world.
  `colorize` and `layered` share `simple.vert`. Overlay sprites use
  the sprite program with a depth-fade flag.
- The colorize program always applies a mask; colorized types without
  one get an opaque red 1x1 mask, which leaves the color untouched.
- GL builds a separate program for each feature combination. The
  Vulkan object program is a single program instead: a feature a draw
  doesn't use gets a neutral input. Colorize gets a white mask with
  white colors, add gets zero, and a flag turns off the light/shadow
  lookup (a texture can't hold exactly the neutral 0.5). This keeps
  the pipeline count down for the cost of a couple of extra texture
  reads per object draw.
- Textures go in one descriptor set per slot, all with the same
  one-sampler layout. Every texture and render target already owns
  such a set, so any of them can be bound in any slot with no per-draw
  descriptor writes. There are five slots: color; light/shadow, mask
  or camera depth; colorize or blur; vignette or more blur; reflection
  cube map or slightly blurred (the eyes post-process reads color,
  depth and three blur levels). A sixth set holds the per-frame
  uniforms. Six sets is over the spec minimum of four but within what
  every desktop GPU offers; devices with fewer are skipped.

- Per-draw values go in push constants: MVP and color, then a part
  each program lays out for itself (a union in
  `RendererVK::PushConstants`). The object program's is largest: the
  model-world matrix (identity for world-space meshes), add color,
  three colorize colors, flags and the reflection color, for 240 bytes
  in all. That is over the spec minimum of 128 but within the 256
  every desktop GPU offers; devices with less are skipped at startup.
- Values that change per pass rather than per draw (the light/shadow
  projection and camera position) go in a uniform buffer instead: one
  64 KB buffer per frame in flight, with a block appended each time the
  values change, bound by dynamic offset. Packing them into push
  constants too would have taken bit-packed flags to fit.
- Reflections follow GL: the reflection color takes on the tint and
  ambient color when the shading is read, objects without reflections
  get a zero color and a white 1x1 cube map, and meshes without
  normals feed their positions to the normal input, which those draws
  never use.
- Object color is multiplied by the view's tint, as GL does. The
  vignette is a 64x64 texture per view, built with GL's falloff and
  rebuilt only when its colors change.

### High quality

- The camera render target gets a second descriptor set for its depth
  (nearest sampling). Offscreen targets already stayed in
  `SHADER_READ_ONLY` layout whenever they weren't being drawn into;
  that now covers sampled depth too, so overlay passes can read the
  camera's depth while drawing elsewhere. The depth format must
  support sampling (D32_SFLOAT everywhere we've looked).
- Overlay shaders compare `gl_FragCoord.z` with sampled depth, as GL
  does. Both hold the same values: the vertex shaders remap GL clip z
  to Vulkan's range and the viewport applies the engine's depth range,
  so stored depth matches what GL writes.
- Screen-space lookups use GL's projective coordinates unchanged:
  offscreen targets are stored bottom-up, so clip-space y maps to the
  same texture v as in GL.
- The blur chain is GL's: half-size steps down from the camera buffer
  (one at High, at least four at Higher, plus a same-size extra), each
  an eight-tap blur drawn with the screen quad. Its output matched
  GL's to three decimals of mean brightness.
- Depth-of-field ranges are computed as in
  `RendererGL::StandardPostProcessSetup_`, including the
  `BA_DISABLE_DOF` switch.

### Automation screenshots

- Renderers get a `ReadBackFrame` virtual on `Renderer`, called by
  `Automation::RunPendingCaptures` after the frame is drawn. The base
  version returns false and Automation reads GL itself as before (the
  GL code just moved into a helper), so GL behavior is unchanged and
  Automation has no Vulkan-specific code.
- A presented swapchain image can't be read back, so `RendererVK`
  reads the backing render target instead. Automation builds always
  have one: `GraphicsServer` forces the pixel scale a hair under 1 when
  automation is active, for the same reason on ANGLE/Metal. It copies
  the target to a host-visible buffer with a one-shot submit and flips
  rows (offscreen targets are stored bottom-up).
- Captures therefore match GL exactly in size and sidecar metadata
  (content-only images, 1022x575 for a 1024x576 window).
- An earlier version grabbed the swapchain image in `EndFrame_` while
  captures were pending. It needed the renderer to poll automation, a
  stash for the grabbed frame and a re-queue for requests that arrived
  mid-frame (the cause of early `bad_viewport` failures). Reading the
  backing target removed all of that.

### Automation opt-in: local only, keep out of PRs

Upstream removed the code that created the automation subsystem from
`BaseFeatureSet`'s constructor in `base.cc` (it used to be gated on
`BA_AUTOMATION_FIFO`); the subsystem is now switched on outside the
public sources. Without it, automation builds report "Automation
subsystem not active", which blocks screenshot testing of the Vulkan
renderer.

Decision: keep a small local opt-in in `base.cc`
(`BA_AUTOMATION_LOCAL=1` creates `Automation`) for testing on this
branch, but **leave it out of any pull request**. Upstream removed
this on purpose, and it isn't part of the Vulkan work. The block is
marked `LOCAL ONLY, keep out of PRs` in the source. Exclude
`src/ballistica/base/base.cc` (or that block) when raising a PR.

The capture support (`Renderer::ReadBackFrame` and its call in
`Automation::RunPendingCaptures`) is part of the backend and does go in
the PR.

## Known issues not specific to Vulkan

Seen on GL too while testing, so not treated as renderer bugs:

- Changing graphics quality shows a long "Downloading assets" bar as
  the game fetches a different asset variant.
- Shutdown sometimes ends with "Timed out waiting for shutdown".
- Switching between GL and Vulkan runs can trigger an asset reload on
  the next launch, since they can advertise different texture formats.
- With the desktop session locked or the display asleep, presents
  stall and window captures come back black, on both renderers.
- After switching renderers, the reload can take over 20 seconds, and
  quitting before it finishes restarts it on the next launch. Wait
  about 45 seconds before taking comparison screenshots.

## Next milestones

2. Port the real shaders: done. Every shading type GL draws on desktop
   now has a Vulkan program (special VR shading aside). Left over:
   consider moving the backend-independent transform and scissor
   command handling (now duplicated in `RendererGL` and `RendererVK`)
   into `Renderer`.
3. Performance: device-local mesh buffers with staging, fewer
   one-shot submits for texture uploads, pipeline cache.
4. Platforms: Windows, Android, and MoltenVK on Apple.
5. Optional ray tracing (`VK_KHR_ray_query` and acceleration
   structures) once parity is reached.
