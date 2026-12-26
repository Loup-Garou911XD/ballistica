# Vulkan renderer

Work-in-progress Vulkan backend for Ballistica, developed on the
`vulkan-backend` branch. OpenGL stays the default renderer; Vulkan is
opt-in at build time and at run time.

## Status

Milestone 1 is done: the Vulkan backend boots on Linux under SDL,
presents through a swapchain, and draws the UI and gameplay.

Milestone 2 (real shaders) is done: the object program, with lights
and shadows, colorize, add color, reflections and vignette, for every
object shading type, and every simple shading type: colorize and
masks, text shadows, flatness, text glow, glow, uv2 fade and layered
masks. Sprites (including the
light and shadow blobs in the light buffers) and smoke draw too. High
and Higher quality work: the camera buffer, its blur chain,
post-processing (depth of field, distortion, eyes), shields, and
overlay sprites and smoke.

Milestone 3 (performance) is done: GPU frame timing, precise image
barriers, reusable dynamic mesh buffers, uploads batched into each
frame's submit, specialization constants in place of run-time feature
switches, and attachment load and store ops that skip needless memory
traffic. See "Performance" below for numbers.

Milestone 4 (platforms) is done as far as this Linux machine can take
it. The renderer runs on Vulkan 1.1 and 1.2 devices that offer the 1.3
features as extensions (most current Android drivers, MoltenVK), opts
into portability implementations (MoltenVK) and turns on their subset
extension, and the Windows Visual Studio build has an opt-in switch.
Tested here: the extension path on both GPUs and on lavapipe
(software). Not built or run here: Windows, macOS, Android; see
"Platforms" below for what each still needs.

Milestone 5 (ray tracing) is done: optional ray-traced shadows and
ambient occlusion with `VK_KHR_ray_query`, each behind its own
environment variable. See "Ray tracing" below. Smoothing over frames,
ray-traced lights, ray-traced reflections and ray-traced color bleeding
came after it.

Verified on Linux (NVIDIA RTX 3050 Laptop, Mesa Intel Iris Xe also
present), Vulkan 1.4 drivers, validation layers on, no validation
errors:

- Main menu, UI, text and 3D gameplay (stress test with bots), at
  Medium and Higher quality, including shields, explosions, smoke and
  reflections (the menu stage matches GL's brightness to within 0.01).
- Fullscreen toggle and window resizes (swapchain recreation).
- Automation screenshots (PNG, JPG, sequences), window size get/set.
- Synchronization validation (see "Testing" below) on both GPUs, menu
  and gameplay: no hazards.

## Using it

Build: CMake option `BALLISTICA_VULKAN` (`AUTO` by default, also `ON`
or `OFF`). `AUTO` builds the backend when `find_package(Vulkan)`
succeeds; `ON` makes a missing SDK a configure error. Skipped for
`PORTABLE` builds. When enabled it defines `BA_ENABLE_VULKAN=1`. The
Windows Visual Studio build takes `/p:BallisticaVulkan=true` instead
(see "Platforms").

Players choose these in Settings > Graphics (see "Graphics settings"
below). Environment variables override the settings, for testing:

| Variable | Meaning |
| --- | --- |
| `BA_RENDERER=vulkan` | Use the Vulkan renderer; any other value means GL. Overrides the Renderer setting. |
| `BA_VULKAN_VALIDATION=0/1` | Validation layer; defaults on in debug builds when installed. |
| `BA_VULKAN_DEVICE=<index>` | Pick a physical device instead of the automatic choice or the GPU setting. |
| `BA_VULKAN_RT_SHADOWS=0/1` | Ray-traced shadows on or off, over the setting (needs ray query support; RTX and similar). |
| `BA_VULKAN_RT_AO=0/1` | Ray-traced ambient occlusion on or off, over the setting. |
| `BA_VULKAN_RT_LIGHTS=0/1` | Ray-traced lights (light nodes, shields and fuses as point lights with shadows) on or off, over the setting. |
| `BA_VULKAN_RT_REFLECTIONS=0/1` | Ray-traced reflections on or off, over the setting (needs ray tracing pipelines and descriptor indexing on top of ray queries). |
| `BA_VULKAN_RAY_TRACING=0` | Don't set up ray tracing at all, even on capable devices. |
| `BA_VULKAN_RT_DEBUG=history/light/lights/reflections` | Show each ray-traced pixel's history length (white at the cap), the ray-traced light alone, the ray-traced lights alone (with their shadows), or what reflecting pixels reflect, at full strength, instead of shading. |
| `BA_VULKAN_RT_REFLECT_MISS=1` | Treat every reflection ray as a miss; the picture should match reflections off. |
| `BA_VULKAN_RT_REFLECT_DEBUG_WEIGHT=1` | Show reflecting pixels' weights alone. |
| `BA_VULKAN_RT_SLOT_STRESS=1` | Debug builds: move every texture to a new slot each 60 frames, to test slot reuse. |
| `BA_VULKAN_PREPASS=0/1` | Debug builds: the depth prepass never or always, instead of only when it pays off (see "Depth prepass"). |
| `BA_VULKAN_CORE13=0` | Use the extensions for the 1.3 features even on a 1.3 device, to test the path older devices take. |
| `BA_AUTOMATION_LOCAL=1` | Local only, see below. Turns on the automation capture subsystem. |
| `BA_RENDER_PROFILE=1` | The engine's CPU render profile, every 5 seconds; Vulkan adds GPU time per frame from timestamp queries (without uploads and acceleration structure builds), and by pass (those included, as "uploads"). Needs `ba.gfx` at INFO. |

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

- GL stays the default ('Auto' means GL for now). Vulkan needs the
  build flag and either the Renderer setting or `BA_RENDERER=vulkan`,
  so nothing changes for anyone who doesn't ask for it.
- When the setting (not the variable) asks for Vulkan, the adapter
  first checks with a throwaway instance (`RendererVK::CanRun`) that
  the loader loads and some device has Vulkan 1.1 and our features,
  and uses GL with a warning saying why if not. A setting therefore
  can't leave the game unable to start; the variable still fails
  loudly, as a test should.
- The SDL adapter creates the window with `SDL_WINDOW_VULKAN` instead
  of `SDL_WINDOW_OPENGL`, skips GL context creation, and hands the
  renderer a `SurfaceProvider` (instance extensions plus a
  create-surface callback). The renderer owns the instance, device and
  swapchain, so it doesn't depend on SDL directly.
- The renderer presents at the end of each frame itself;
  `SwapBuffers_` is a no-op for Vulkan, and vsync goes to
  `RendererVK::SetVSync`, which picks the swapchain present mode (FIFO,
  IMMEDIATE/MAILBOX, FIFO_RELAXED) and reports vsync as on whenever the
  surface only allows FIFO, so the frame pacer knows.
- Swapchain images are only guaranteed to be color attachments. Where
  the surface doesn't allow transfers into them, the final copy to the
  screen draws a textured quad instead of blitting.
- Depth uses a depth-only format (D32_SFLOAT, X8_D24 or D16), since all
  views and barriers cover the depth aspect alone. Samplers blend
  between mip levels only when there are levels and linear filtering is
  wanted, so depth formats needn't be linearly filterable.

### Vulkan feature baseline

- Vulkan 1.1 or newer, with dynamic rendering (no `VkRenderPass` or
  `VkFramebuffer` objects), synchronization2 barriers, and extended
  dynamic state for cull mode, front face, depth test, depth write,
  depth compare, viewport and scissor. This keeps the pipeline count
  small and matches how the GL renderer flips state. On 1.3 devices
  these are core; on 1.1 and 1.2 devices they come from
  `VK_KHR_dynamic_rendering`, `VK_KHR_synchronization2` and
  `VK_EXT_extended_dynamic_state` (plus `VK_KHR_depth_stencil_resolve`
  and `VK_KHR_create_renderpass2` on 1.1). The renderer calls these
  through function pointers loaded for whichever the device uses,
  since the loader's core symbols aren't valid on older devices.
- No linked Vulkan loader. Builds use only the SDK's headers, with
  `VK_NO_PROTOTYPES`; SDL loads the loader when it makes a Vulkan
  window and hands over `vkGetInstanceProcAddr`, and every call goes
  through pointers in `vulkan_functions_vk.h` (VMA gets the two
  `GetProcAddr`s and fetches its own). So a Vulkan-enabled build still
  starts on GL where there's no loader or only an old one; asking for
  Vulkan there stops with an error naming what's missing. A direct
  call that skips the table fails to compile.
  Shaders are compiled for Vulkan 1.1 (SPIR-V 1.3) for the same reason.
- Discrete GPUs are preferred. Anisotropic filtering and BC, ETC2 and
  ASTC texture compression are enabled when available, and the
  supported set is reported to the graphics server so the asset
  system picks matching variants (BC gives S3TC+BPTC, the
  `desktop_v1` variant).
- Memory goes through VMA. All meshes use host-visible mapped buffers
  for now; staging to device-local memory can come later.

### Frame structure

- Three frames in flight, each with its own fence, command pool (its
  frame and upload command buffers, reset together in one call) and
  image-available semaphore. Render-finished semaphores are per
  swapchain image. Resources freed mid-frame go on a deferred-delete
  queue: plain records of the handles to destroy, kept in frame order
  so finished ones pop off the front (no per-delete allocations).
- Within a frame, the bound pipeline, descriptor sets, vertex and index
  buffers, dynamic state and push constants are tracked, so draws only
  record what changed. Anything that records its own state in between
  resets the tracking.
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
  once for cube maps). RGBA8 textures that bring their own mip chain
  (asset-package textures, whose mips are built gamma-correct and
  halo-free) upload every level instead, as GL does.
- Render targets are RGBA8, where GL's are RGB unless a view asks for
  transparency. Translucent draws leave alpha below 1, so targets made
  without alpha are sampled through a second image view that reads
  alpha as 1 (except on portability devices, which may not have view
  swizzles), and captures set alpha to 255.
- Facing-ratio shading (debug collision meshes) is feature bit 5 of the
  object program, read by both shader stages; the pipeline key keeps
  16 bits per format to make room.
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
- On discrete GPUs with quad operations in fragment shaders, the
  halving steps use `blur_quad.frag`: taps of neighboring pixels land on
  the same spots there, so each 2x2 quad shares its reads, four a pixel
  instead of eight, for the same sum. Integrated GPUs keep `blur.frag`:
  on Iris Xe the first step took 108us that way against 98us, as it
  waits for memory traffic, which stays the same.
- Depth-of-field ranges are computed as in
  `RendererGL::StandardPostProcessSetup_`, including the
  `BA_DISABLE_DOF` switch.

### Performance

Measured with release builds (`make cmake-build
CMAKE_BUILD_TYPE=Release`), vsync off and no fps cap, on the menu and
in the bot stress test with shields and blasts, at Higher quality.
Things to know before comparing numbers:

- Debug builds turn the validation layer on by default, which halves
  the frame rate. Set `BA_VULKAN_VALIDATION=0` for any timing.
- On hybrid laptops GL and Vulkan may not be on the same GPU. Here GL
  defaults to the Intel iGPU (Mesa) while Vulkan picks the NVIDIA dGPU;
  `__NV_PRIME_RENDER_OFFLOAD=1 __GLX_VENDOR_LIBRARY_NAME=nvidia` moves GL
  to NVIDIA and `BA_VULKAN_DEVICE` moves Vulkan.
- On a Wayland desktop, Mesa's Intel Vulkan driver presenting through
  XWayland (`SDL_VIDEO_DRIVER=x11`) caps at about 512 fps with drops to
  10. `vkcube` behaves the same (about 280 fps under xcb on the Intel
  GPU, 2300 on NVIDIA), so it's the driver's X11 path, not this
  renderer. Use native Wayland for Intel numbers.
- On Intel, the engine's "preprocess" CPU figure includes the start of
  the frame (the light and shadow passes begin it), and so the wait for
  the GPU; the kernel spins briefly in that wait, which counts as CPU
  time. It's GPU-bound waiting, not CPU work.

Changes, with what they bought (GPU time per frame from
`BA_RENDER_PROFILE`; gameplay varies a lot between runs, so those
figures are averages of alternating runs):

- Image barriers name the stages and accesses of the old and new
  layouts instead of waiting on all commands. Gameplay GPU time: Intel
  622 to 540us, NVIDIA 283 to 239us; menu on NVIDIA 210 to 142us.
  Checked with synchronization validation.
- Dynamic mesh data (text, sprites, particles, UI) used to get a new
  buffer per update, 17,000 to 34,000 allocations a second in gameplay.
  Each dynamic buffer now keeps up to one copy more than the frames in
  flight and writes the next update into a copy the GPU has finished
  with, growing it only when the data outgrows it. Gameplay now
  allocates a few dozen buffers a second, mostly while loading.
- Texture uploads, mip generation and render-target setup used to run
  as one-shot submits that waited on the GPU: about 175 at startup
  (about 100ms) and 6 to 9 when a game starts (a hitch of 1 to 6ms). They
  now record into a per-frame upload command buffer that goes first in
  that frame's submit, so nothing waits. Only screenshots still use a
  one-shot, since they need the pixels back. The upload buffer is only
  for resources the frame hasn't touched yet, because it runs before
  everything the frame records.

- Specialization constants (below) also cover the colorize program's
  mask and the fx program's uv2 mask: unmasked draws skip the read.
- The object program used to be one shader for every feature
  combination: it always sampled the colorize mask and the reflection
  cube map, and branched on light/shadow at run time, on the theory
  that a few extra texture reads were cheaper than more pipelines.
  On Intel that theory failed badly: per-draw GPU timing showed the
  sky taking 101us against GL's 42us. Reflection, light/shadow and
  colorize are now specialization constants (`Material::features`,
  part of the pipeline key), so each pipeline compiles only what it
  uses, the way GL builds a program per combination. The post-process
  program does the same for its Higher-quality and eyes paths. Intel
  menu: camera pass 160 to 87us, 2,180 to 2,630 fps. This adds only a
  handful of pipelines.
- A pass the engine starts without a clear will cover the whole
  target, so its color load is `DONT_CARE` rather than `LOAD`, and
  depth nothing samples is not stored (`DONT_CARE`). A resumed pass
  still loads, and if a target whose depth was dropped gets resumed,
  its depth restarts from a clear. This measured as a wash on both
  desktop GPUs here but saves real bandwidth on tiled mobile GPUs.

- Blur steps no longer load what their targets held; each draw covers
  its whole target.
- The post-process shader works on colors without alpha and divides its
  screen coordinates once: its full-screen draw on Iris Xe went from
  272 to 237us into the window and from 340 to 320us into a backing
  buffer (1080p, per-draw times). No change on NVIDIA. Writing a
  constant alpha of 1 made that 222us into the window but 620us into a
  backing buffer, for reasons unknown, so alpha is computed.
- Sharing blur reads in quads (see "High quality") took the chain from
  65 to 55us on NVIDIA at 1080p.

Looked at and left alone:

- Device-local mesh buffers with staging: VMA already places the
  static mesh buffers in device-local, host-visible memory on both
  GPUs here (NVIDIA through its BAR window), so staging would only add
  copies. Revisit on platforms where that memory is missing or small.
- Skipping the sharp color read where depth of field blurs a pixel
  fully (a branch): about 6% slower than always reading on Iris Xe. Not
  tried on NVIDIA.
- A pipeline cache: about ten pipelines get created in all, about 1ms
  together, and the NVIDIA driver keeps its own disk cache.

Where things stand, release builds, fps, same GPU for both renderers.
The replays are recorded games played back, which repeat exactly: one
plain match, and one with shields and blasts set off. A live stress test
is too random to compare (draws per frame ranged from 77 to 286 between
runs). Automation-enabled builds cap the pixel scale at 0.999, which
adds a backing buffer and a full-screen copy to every frame for both
renderers; players at the default scale draw straight to the window.
These numbers were taken with that cap disabled locally so they match
what players get:

| Scene | GPU | GL | Vulkan | |
| --- | --- | --- | --- | --- |
| Menu | NVIDIA RTX 3050 Laptop (X11) | 3,172 | 4,473 | +41% |
| Replay | NVIDIA | 3,327 | 4,371 | +31% |
| Menu | Intel Iris Xe (Wayland) | 3,184 | 3,272 | +3% |
| Replay | Intel | 3,691 | 3,949 | +7% |
| Replay with effects | Intel | 3,289 | 3,387 | +3% |

What put Intel ahead:

- Three frames in flight instead of two. With two, the CPU waited on a
  slot fence while the GPU sat idle about 50us between frames; the
  replay went from 3,740 to 3,950 fps. Vsynced latency is still set by
  the swapchain, as with GL drivers that queue up to three frames.
- With vsync off, frames only run free when there is a swapchain image
  to draw into. Where that means mailbox mode, the swapchain asks for
  three images past the minimum (five on NVIDIA under GNOME Wayland).
  With four, the GPU idled most of each frame waiting for the compositor
  to hand one back: 665 to 815 fps, against 905 to 980 with five and 930
  to 1,000 with six.
- Also, one command pool per frame slot, reset in one call, instead of
  resetting each command buffer. This is the usual pattern, but the CPU
  saving was within noise: Mesa still frees and remaps some command
  memory on every reset.

Vulkan's render thread on Intel still spends more CPU than GL's (about
100us against 64us a frame). Most of the gap is `vkCmdPushConstants`:
Mesa's Vulkan driver redoes its push constant state on every push,
whatever the size (pushing 64 bytes instead of 240 changed nothing), and
skipping the pushes in a test saved about 23us a frame. Moving the
per-draw data into a buffer indexed by `firstInstance` would remove the
pushes but adds a memory load to every shader on a GPU that is already
the bottleneck there, so it's left for later. With the backing copy
(automation builds), Vulkan on Intel is about level with GL.

Later work on the render thread's CPU time (six characters, 212 draws,
342 with ray tracing) recorded less per draw: only changed push
constants, dynamic state and texture sets, cached buffer addresses,
draws matched to last frame's by order, and one barrier call per change
of target. Model vertices and indices also moved into shared 4 MB
buffers, so most model draws bind neither. Instructions per frame on the
render thread, which vary far less between runs than time does:

| Setup | Before | After |
|---|---|---|
| NVIDIA, all ray tracing | 1,573k | 1,367k |
| Intel, ray tracing off | 1,145k | 1,034k |

On Intel all of that came from the shared buffers. With all ray tracing
the time went from 364 to 329us (one run each). With it off, NVIDIA's
figures didn't change beyond the spread between runs. Present, submit, acquire and the fence
wait, all inside the driver, are over a third of what's left there.

Profiling tools that worked:

- `BA_RENDER_PROFILE=1` for CPU and whole-frame GPU time.
- Mesa's `INTEL_MEASURE=renderpass,file=out.csv,start=20000,count=200`
  gives per-draw GPU times from both the Vulkan (anv) and GL (iris)
  drivers on Intel, which makes draw-by-draw comparisons with GL
  possible. That's how the object shader cost turned up.
- `gdb` stack sampling (`thread apply all bt` on a timer) for CPU when
  `perf` isn't installed, or gperftools: `LD_PRELOAD=libprofiler.so
  CPUPROFILE=out.prof`, read with a short script that symbolizes with
  `llvm-symbolizer` (subtract each library's load base; `go tool
  pprof` couldn't find the binaries).
- Counting begins: Vulkan's "target begins" also counts the blur steps
  and resumed passes, which GL's count leaves out; both do the same
  passes.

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
  rows (offscreen targets are stored bottom-up). The renderer starts
  at that capped scale too, since `GraphicsServer` first applies
  settings before the renderer exists.
- Like GL, anything over 1024 pixels on its long side gets scaled down
  on the GPU first (a 1920x1080 window gives 1024x575), which keeps
  lossless captures under the automation payload limit.
- Captures match GL in size and sidecar metadata (content-only
  images, 1022x575 for a 1024x576 window).
- An earlier version grabbed the swapchain image in `EndFrame_` while
  captures were pending. It needed the renderer to poll automation, a
  stash for the grabbed frame and a re-queue for requests that arrived
  mid-frame (the cause of early `bad_viewport` failures). Reading the
  backing target removed all of that.

### Testing

- Validation runs in debug builds by default. For synchronization
  validation set `VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true`, and
  `VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=true` so
  that reads through descriptors (sampled render targets) are checked
  too. `VK_LAYER_ENABLES` did nothing with layer 1.4.370. Its messages
  say "hazard detected" and carry no `SYNC-HAZARD` tag, so search for
  that. Prove it's on by breaking one barrier on purpose first.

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

## Platforms

The renderer only needs a `VkSurfaceKHR` and the instance extensions
for it, which the app adapter hands over (`RendererVK::SurfaceProvider`).
SDL provides both on Linux, Windows and macOS.

### Windows

The Visual Studio projects already list the Vulkan sources, which
compile to nothing without `BA_ENABLE_VULKAN`.
`ballisticakit-windows/Directory.Build.targets` adds the defines
(`BA_ENABLE_VULKAN` and `VK_NO_PROTOTYPES`) and the Vulkan SDK include
path when building with
`/p:BallisticaVulkan=true` (it stops with an error if `VULKAN_SDK` isn't
set). It is a `.targets` file rather than part of
`Directory.Build.props` because the projects set include directories
without inheriting, so the additions have to come after them. Off by
default, so ordinary Windows builds don't change.

Not built here: there is no MSVC or Windows SDK on the development
machine. Things checked by reading instead: `NOMINMAX` is defined for
Windows builds, the code has no POSIX-only calls, and SDL3's Windows
build has Vulkan support and loads `vulkan-1.dll` itself. Nothing links
it, so the game still starts on GL where it's missing (VMs, servers,
old drivers).

### macOS (MoltenVK)

The CMake build covers macOS: with the LunarG SDK installed,
`find_package(Vulkan)` finds its headers, and MoltenVK is the driver.
The renderer enables `VK_KHR_portability_enumeration` (with the
matching instance flag) when the loader offers it, since MoltenVK is
hidden from apps that don't, and turns on `VK_KHR_portability_subset`
on devices that have it, as the spec requires. Nothing we draw uses
what the subset leaves out (triangle fans, image view swizzles, point
polygons, events; the opaque sampling views use a swizzle, so they're
left out on these devices). MoltenVK reports 1.2 or 1.3 depending on its
version; both paths work.

Still to do: a packaged app has to carry the loader,
`libMoltenVK.dylib` and its ICD JSON in the bundle (or link MoltenVK
directly). The Xcode builds use `app_adapter_apple.cc` rather than
SDL and aren't in this repository, so they'd need their own
`SurfaceProvider` (`VK_EXT_metal_surface` on a `CAMetalLayer`).

### Android

This repository has the Android platform code but no Android app
adapter, so there is nothing to build here. The renderer side is
ready: 1.1 and 1.2 devices work through the extension path (Android
drivers often report 1.1 with these extensions), ETC2 and ASTC are
picked up when the device has them, and the swapchain falls back to
inherited alpha where opaque isn't offered. An adapter needs a
`SurfaceProvider` built on `VK_KHR_android_surface` and
`vkCreateAndroidSurfaceKHR` with the activity's `ANativeWindow`, and
should drop the surface and swapchain when the window goes away
(pause) and make new ones on resume.

Open item, not testable here: rotation. The swapchain takes the
surface's current transform, which is right on desktop (always
identity) but on a rotated phone tells the compositor the image is
already rotated. Either rotate the projection for 90 and 270 degree
transforms and use the surface extent as-is (the fast path Android
recommends), or ask for the identity transform and treat
`VK_SUBOPTIMAL_KHR` from present as harmless in that case; today
suboptimal recreates the swapchain, which would then happen every
frame. Which extent to use depends on how the device reports it, so
this wants a device to test on.

## MSAA

The existing MSAA setting works on Vulkan as on GL: the shared
`Renderer` draws the world into a multisampled camera target and
copies it into the normal camera target with `BlitBuffer`, so it
applies in High and Higher graphics quality (the ones with a camera
target), and Auto means off on desktop, as with GL.

- `GetMSAASampleCounts` offers the counts the device allows for both
  our color format (RGBA8) and depth format, from the framebuffer
  limits and each format's own sample counts (2, 4 and 8 on both GPUs
  here).
- Multisampled targets are attachment-only images (never sampled), so
  they stay in attachment layouts; resuming one gets an explicit
  barrier, since there's no layout change to carry one. They keep
  their depth between rendering scopes, since it gets resolved.
- Pipelines carry the target's sample count (3 bits of the key, as a
  power of two).
- `BlitBuffer` from a multisampled source resolves inside an empty
  rendering scope: load the MSAA attachments, draw nothing, resolve
  color by averaging and depth from sample 0 (which every device
  supports) into the camera target. A transfer can't resolve depth,
  and depth of field and blur sample the camera target's depth.
  Depth resolves count as color-output writes, so the destination
  depth's barriers say so. `invalidate_source` drops the MSAA contents
  instead of storing them.

GPU time per frame (timestamp queries, release, the replay in a
1024x576 window; whole-run fps was too noisy to use while the machine
was busy):

| MSAA | RTX 3050 Laptop | Iris Xe |
| --- | --- | --- |
| Off | 331us | 284us |
| 2x | 408us | 534us |
| 4x | 456us | 685us |
| 8x | 545us | 1257us |

The resolve reloads the whole MSAA target once more after the world
is drawn. Resolving at the end of the world's last rendering scope
instead (and not storing the samples) would save that, worth trying
if Intel's cost matters.

Verified: validation and synchronization validation clean at 4x and
8x and switching between 4x, 8x and off while running, on both GPUs,
with ray tracing on (NVIDIA) and with 3D viewers (texture views) on
screen; with depth of field off, edges that step at 1x come out
blended at 4x.

## Graphics settings

Settings > Graphics has rows for the renderer and its features, stored
in the app config like the other graphics settings:

| Row | Config key | Values | Takes effect |
| --- | --- | --- | --- |
| Renderer | `Renderer` | Auto, OpenGL, Vulkan | next launch |
| GPU | `Vulkan Device` | Auto or a device name | next launch |
| Ray-Traced Shadows | `Ray Traced Shadows` | on/off | at once |
| Shadow Strength | `Ray Traced Shadow Strength` | 0 to 1 | at once |
| Shadow Softness | `Ray Traced Shadow Softness` | 0 to 1 (1 is 5 degrees) | at once |
| Ray-Traced Ambient Occlusion | `Ray Traced AO` | on/off | at once |
| Occlusion Strength | `Ray Traced AO Strength` | 0 to 1 | at once |
| Occlusion Radius | `Ray Traced AO Radius` | 0.25 to 3 | at once |
| Occlusion Quality | `Ray Traced AO Quality` | Low, Medium, High | at once |
| Ray-Traced Lights | `Ray Traced Lights` | on/off (off) | at once |
| Ray-Traced Reflections | `Ray Traced Reflections` | on/off (off) | at once |
| Ray-Traced Color Bleeding | `Ray Traced Color Bleeding` | on/off (off) | at once |
| Color Bleeding Strength | `Ray Traced Color Bleeding Strength` | 0 to 3 (1) | at once |
| Color Bleeding Range | `Ray Traced Color Bleeding Range` | 0.5 to 6 (2) | at once |
| Temporal Smoothing | `Ray Traced Smoothing` | on/off (on) | at once |

- The Renderer row shows in builds with Vulkan support; the rest only
  while running on Vulkan, the GPU row only with more than one usable
  device, and the ray tracing rows greyed out (with a note) on devices
  without ray queries. The reflections and color bleeding rows are also
  greyed out on devices that have ray queries but not what those need. MSAA,
  vsync and max fps are the existing rows, shared with GL (see "MSAA"
  for Vulkan's).
- The page learns what to show from `get_renderer_info()` (backend,
  usable device names, the device in use, ray tracing, reflection and
  color bleeding support), which reads the `GraphicsClientContext` the renderer fills
  in through new `Renderer` virtuals (`GetBackendName`,
  `GetDeviceNames`, `GetDeviceName`, `SupportsRayTracing`,
  `SupportsRayTracedReflections`, `SupportsRayTracedColorBleeding`).
- GPUs are stored by name rather than index, so a reordered device
  list doesn't switch them; a name that's no longer usable falls back
  to the automatic choice.
- The SDL adapter's `GraphicsSettings_` carries the values; it applies
  the ray tracing ones to `RendererVK::SetRayTracingSettings` on every
  settings change, and reads the renderer and GPU only when making
  the window.
- Labels are plain English: the game's strings come from a generated
  asset package, which would need new entries for translations.
- The renderer enums and label helpers live in
  `bauiv1lib/settings/_graphicsrenderer.py`, keeping `graphics.py`
  under the module length limit.

The dev console has a Vulkan tab (`babase/_devconsolevulkan.py`) with
the same ray tracing settings, plus MSAA, vsync and max fps, as rows of
value buttons that apply at once and are saved to the config. Its Debug
section switches the `BA_VULKAN_RT_DEBUG` views and the
`BA_RENDER_PROFILE` profiler while the game runs; those two aren't
saved. On GL the tab shows, with everything greyed out.

The tab's Look section changes how ray tracing looks while the game
runs. Nothing in it is saved: the next launch starts from the defaults.
In Python it's `_babase.get_renderer_look()` and `set_renderer_look()`.

- Sun Height: the map's own sun, or 25 to 90 degrees above the horizon.
- Sun Direction: eight compass points, N being away from the usual
  camera. Only counts once a height is picked.
- Shininess: 0 to 2 times the strength of ray traced reflections, cube
  map part included.
- Powerup Shine: how much of its color a powerup box facing the viewer
  reflects, 0.1 to 0.5 (0.2 by default).
- Blur: 0 to 2 times how far reflection rays spread. The cube map part
  keeps its own softness.
- Reset puts all five back.

The sun rows need ray traced shadows or reflections on, the other three
reflections. The sun override moves only ray traced shadows, those seen
in reflections included: the engine's own shadow maps, which soft blob
shadows come from, stay where the map puts them.

## Ray tracing

Two optional effects for object draws in the beauty pass (the world;
not the background, overlays or UI), traced from the object fragment
shader with ray queries:

- Shadows: a ray toward a point on the sun's disc. The direction is
  the light/shadow pass's own light (pitched 80 degrees, nearly
  overhead, or the view's light pitch and heading), so the new shadows
  fall the same way as the engine's soft blob shadows rather than
  fighting them. The disc's size is the shadow softness (30% of 5
  degrees by default; 0 is a single hard ray). Full shadow darkens by
  the shadow strength (40% by default).
- Ambient occlusion: cosine-weighted rays (3, 6 or 12 for Low, Medium
  or High quality; Medium by default) within the occlusion radius
  (one world unit by default; a character is a bit over one), nearer
  hits occluding more, darkening by at most the occlusion strength
  (70% by default).
- With Temporal Smoothing (see "Ray tracing history"), results get
  averaged over frames, so soft shadows and occlusion come out smooth.
  Without it, or below High quality, the ray pattern is fixed per
  pixel (interleaved gradient noise), so its grain doesn't crawl.

How it works:

- Needs a Vulkan 1.3 device with `VK_KHR_acceleration_structure`,
  `VK_KHR_ray_query` and buffer device addresses (Intel Iris Xe here
  has none). On such devices it's always set up, so the effects can be
  switched while playing: the toggles only change which feature bits
  object pipelines get and whether draws go into the scene. With all
  of them off the scene is empty, and an empty top-level structure is
  built once per frame slot and then left alone.
- Strengths, radius and ray count go to the shader in the per-pass
  uniform block (`ray_params`), so changing them needs no new
  pipelines either.
- Only the main view's beauty pass goes into the scene: texture views
  (character previews in the UI) have their own worlds around the
  origin, and the mirrored copy drawn for reflective floors would
  shadow the real objects. Neither gets the ray features either.
- Each mesh drawn opaque in the beauty pass gets a bottom-level
  acceleration structure, built the first time it's drawn and again
  when its data changes; meshes that change more than 8 times get left
  out rather than rebuilt every frame. Models never change.
- Every such draw adds an instance (the mesh's structure and its
  model-to-world matrix) to the frame's top-level structure, one per
  frame slot, which grows when a frame overflows it.
- While a slot's instance count stays the same its top-level structure
  is updated in place rather than built (about 17 against 60us of GPU
  time in the replay), with a full build after 63 updates. An update may
  change the instances' transforms and meshes, just not their number.
  The GPU profiler doesn't see any of this: its first timestamp is in
  the frame's command buffer, and the builds are in the upload command
  buffer ahead of it. These two figures came from a temporary patch, and
  the costs below leave the builds out.
- Both builds go into the upload command buffer, which runs ahead of
  the frame's commands in the same submit, so shading sees this
  frame's positions: no frame of lag. A barrier makes the result
  visible to fragment shaders, and to the reflection trace on devices
  that support it.
- The object shaders get a second build with `-DRAY_QUERY` (SPIR-V
  1.5, since ray queries need 1.4); the normal builds don't change.
  The two effects are specialization constants 3 and 4, so pipelines
  without them trace nothing. The ray-query fragment shader takes a
  face normal from screen-space derivatives of the world position,
  since some object layouts have no normals, and offsets ray origins
  along it (more with distance) to avoid self-hits.
- The scene's top-level structure is descriptor set 6, bound once per
  frame.

Cost on the RTX 3050 Laptop, release build, default strengths, Medium
occlusion quality and smoothing on, in a 1024x576 window (fps, GPU time
per frame):

| | Menu | Replay |
| --- | --- | --- |
| Off | 4,308 (122us) | 4,416 (123us) |
| Shadows | 3,781 (224us) | 3,199 (262us) |
| Ambient occlusion | 2,082 (445us) | 1,712 (532us) |
| Both | 1,720 (548us) | 1,440 (644us) |

Verified: validation and synchronization validation clean with both
on, in the menu and gameplay; shadows land under walkways and bridges
and characters cast them; occlusion darkens wall corners and crevices.

Possible later work: compacting bottom-level structures.

### Depth prepass

Shadow and occlusion rays make the object fragment shader expensive,
and much of what it shades ends up behind something else. So the world's
opaque draws first go in for their depth alone, and shading them after
that runs about once per pixel.

- It runs for the main view's world in frames with ray-traced shadows
  or occlusion on, at every quality level. Without them, or with only
  reflections (traced after the opaque world), it gains nothing and
  stays off. Texture views never get it.
- `Renderer::DrawWorldOpaque_` draws the beauty pass twice if the
  renderer wants a prepass. Both go into the same rendering scope, so
  attachments, their load and store ops and MSAA are the same. The
  prepass pipelines have no fragment shader and write no color.
- The second time, draws the prepass laid down compare with
  `LESS_OR_EQUAL`, so they pass at their own depth. They still write
  depth, so the prepass is free to leave draws out: lines, transparent
  draws, the mirrored copies for reflective floors and the background
  aren't in it and keep the usual `LESS`.
- All prepass draws use the simple program. That keeps them out of the
  ray scene, the motion slots and the reflection view, which only object
  draws enter.
- Both times must give the same depth to the bit, or surfaces would
  show holes or flicker. The compiler may otherwise order the same math
  differently in two shaders, so `simple.vert` and `object.vert` declare
  `gl_Position` `invariant` and compute it with the same expression. Any
  new vertex shader for the world's opaque draws has to as well. This
  was only checked on NVIDIA.
- Where two opaque surfaces have exactly the same depth, the last one
  drawn wins instead of the first. In fixed views of the main menu and
  every map (ray tracing off, so pictures repeat to the bit) that
  changes overlapping planks and stones on some maps by a few steps of
  255 (10 at most), and a few pixels where models meet by up to 70. None
  of it was visible at normal size.

GPU time per frame on the RTX 3050 Laptop at 1080p, the gameplay replay
and the main menu, Medium occlusion quality, radius 0.75, smoothing on:

| | Without | With |
| --- | --- | --- |
| Replay, shadows and occlusion | 2.21 ms | 1.75 ms |
| The same, High occlusion quality | 3.09 ms | 2.54 ms |
| Replay, shadows and occlusion, Medium graphics quality | 3.14 ms | 2.96 ms |
| Replay, with reflections too | 2.81 ms | 2.36 ms |
| The same, MSAA 4x | 3.50 ms | 3.15 ms |
| Menu, shadows and occlusion | 1.78 ms | 1.44 ms |
| Menu, with reflections too | 2.81 ms | 2.23 ms |
| Replay, reflections only (forced on) | 1.62 ms | 1.58 ms |
| Replay, no ray tracing (forced on) | 333us | 337us |

Only the shadows and occlusion rows at Medium occlusion quality were
timed again on the finished code; the rest come from the experiment
before it, which did the same work.

It adds about 30 draws a frame in the replay, with no CPU cost that
stood out from the noise. The costs given elsewhere under "Ray tracing"
are from before the prepass.

### Ray tracing history

Temporal Smoothing averages each pixel's shadow and occlusion over
frames, so each frame can trace differently (other points on the
sun's disc, other occlusion directions) and the average converges
without grain. Design and reasoning in
`docs/superpowers/specs/2026-12-22-rt-temporal-history-design.md`;
code in `ray_history_vk.cc`.

- Two RGBA16F images the size of the main view's world target hold
  (shadow, occlusion, distance to the camera, frames averaged); each
  frame reads one and writes the other. The world target's rendering
  scopes get the write image as a second color attachment, cleared to
  zeros the first time in a frame. With MSAA it's a multisampled
  image, averaged into the write image by the same empty-scope resolve
  as color and depth.
- Only the main view's camera target gets it, so High and Higher
  quality (below that the world draws straight into the backing, with
  the UI). Texture views and the mirrored reflection never take part.
  Nothing is allocated while smoothing or both effects are off, when
  RGBA16F can't do the current MSAA sample count, or without the
  `independentBlend` feature (only history-making draws write the
  second attachment, so its write mask differs).
- Images are made at the end of a frame that wanted different ones
  (size, MSAA), so the frame descriptor set is only ever changed at a
  frame's start, before anything binds it; that frame goes without
  history.
- Opaque ray-traced draws in such a scope use a pipeline with the
  `kObjectRayHistory` feature and a build of the object fragment shader
  with the second output: `-DRAY_HISTORY`, or that plus `-DRAY_REFLECT`
  while the scope also has the reflection targets.
- Reprojection: the draw's motion matrix (world space to last frame's
  world space) and last frame's camera give the pixel last frame and
  the distance it should hold. History is dropped where the draw is
  new, the point was off screen, nothing was there, or the stored
  distance differs by over 1% (3% at first, which let ground just
  uncovered by a limb take the limb's history: ghosting). Distance to
  the camera, rather than view depth, needs no view matrix in the
  shader. What's left of the four pixels around the point gets blended.
  Taking the nearest pixel left shadows stuck to the screen under a slow
  camera, trailing the ground by about 2 pixels.
- Shadow rays: one a frame, or four on a soft edge (where history is
  neither fully lit nor fully dark) and where there's no history. They
  follow the R2 sequence from a random start per pixel. The usual noise
  gave a ray's two numbers together, so rays only ever sampled a curve
  on the sun's disc (soft edges came out too narrow), and its pattern
  slid across them.
- Moving casters: a static receiver keeps valid history while what
  shadows or occludes it moves, which left trails behind running
  characters. Ray tracing instances that moved since last frame (a
  draw's motion beyond idle sway, a new draw, or rebuilt geometry) have
  the moving flag set in their row of the instance table (an instance's
  custom index is its row). A fragment whose rays hit one blends at most
  two frames and marks its history (0.5 added to the frame count); the
  next frame drops marked history instead of blending it, so a shadow
  that moved off clears at once. Static scenery keeps full smoothing.
- Blending: `mix(history, fresh, 1 / n)`, with `n` capped so history
  spans about 160ms (2 to 16 frames, from the measured frame time), except near moving things
  (above). Pixels without history trace twice the occlusion rays (up
  to 16), and at least two shadow rays.
- Settled pixels: where history is at the occlusion cap, a third of the
  quality setting's occlusion rays, but at least two (2, 2 and 4 for
  Low, Medium and High), do for a frame, unless a shadow ray or one of
  those hits something moving (such a frame counts for half of the
  result, so it needs them all). This needs a cap of at least 7.5
  frames (about 47 fps): slower frames average too few to make up for
  missing rays and keep the full count. The settled rays' directions
  follow a low-discrepancy (R2) sequence across frames: with the usual
  noise, few rays a frame keep missing the same directions, which left
  wrong, hard-edged occlusion on walls. One ray showed a faint dot
  pattern at full strength and the largest radius. In the replay at
  1080p this takes GPU time from about 3.4 to 2.2 ms (Medium quality).

- Still surfaces: most of a map is still, and has been fully lit and
  fully open for many frames. Only something that moved can change
  that, so there three frames in four skip the shadow or occlusion rays,
  unless something that moved (by more than rounding, not just enough
  for the moving flag) is near enough to matter: then they trace, against just what
  moved. Scene instances that moved have a second mask bit for it, and
  up to eight boxes around them sit in the motion buffer's slots 1 to 4.
  Every fourth frame, in turns by 8x8 pixels, traces as usual, or the
  faint outer rim of a soft shadow, where few rays find any, would get
  lost. "Fully" means above 0.9955, since averaging in half floats never
  gets back to 1. Every eighth frame saved only about 25us more.
- Helper pixels (shaded only for their neighbors' texture derivatives)
  trace nothing.
- Together with cheaper light selection, on the RTX 3050 Laptop at 1080p
  with shadows, occlusion and lights on, six idle characters on Doom
  Shroom: the world pass went from 1,732 to 1,529us with the helper
  pixels, and to 1,352us with the rest (variants taking turns within one
  run). With only boxes at rest on the map, 997 to 549us.

Draw keys. Characters move every frame, so history needs per-draw
motion, and the engine had no way to tell a draw from one frame to the
next. `RenderComponent::SetMotionKey` adds one: a new render command
(`kMotionKey`, last in the enum) with a key from the node id and a
component slot. Draws after it are numbered from it; the component
puts the key and its draw count back after every config change (each
writes a new shader command, after whose config values the key must
come). GL reads it and ignores it; render commands are never sent or
saved, so replays and netplay don't change. `SpazNode` (body, eyes,
wings, gloves), `PropNode` and `FlagNode`'s pole set keys; the flag
cloth is drawn in world space, where a key adds nothing. The renderer
keeps each keyed draw's model matrix from last frame and computes
`inverse(this frame's) * last frame's` on the CPU into a per-frame
storage buffer; the draw's slot goes in the object push constants'
spare `params.w`. In the gameplay replay about 97 to 98% of keyed
draws find themselves in last frame's list; the rest are spawns and
draws whose count shifted.

Results (RTX 3050 Laptop, release):

- Grain: in the ray-traced light alone (`BA_VULKAN_RT_DEBUG=light`,
  occlusion Low), the menu's bushes are smooth with history and
  stippled without; high-pass energy 3.05 against 4.57 (texture edges
  included in both).
- Motion: with the history debug view, the map and characters keep
  full history; fast limbs and silhouettes lose it for a frame.
- Softness: at 100%, shadows stay sharp at contact and blur with
  distance from the caster, without grain.
- Cost: GPU time per frame in the gameplay replay at Higher quality, in
  a 1024x576 window: 123us with ray tracing off, 645us with shadows and
  occlusion on, and 954us with those but smoothing off, since only
  settled pixels get by with fewer occlusion rays. At 1080p, with
  smoothing: 0.32 ms with ray tracing off, 2.14 ms with shadows and
  occlusion (radius 0.75).
- Validation and synchronization validation clean on both GPUs, with
  MSAA off, 4x and 8x, at High, Higher and Medium, through
  `BA_VULKAN_CORE13=0`, and while changing MSAA, resolution scale,
  smoothing and quality in play with texture views on screen.

### Ray traced lights

With "Ray Traced Lights" on, light nodes (blasts, flags, bases, spawn
points and so on), shields and bomb fuses light the scene as point
lights with shadows instead of soft blobs. Off by default. Design:
`docs/superpowers/specs/2026-12-22-rt-dynamic-lights-design.md`.

- Engine (shared with GL): those nodes draw through
  `RenderView::DrawLight`, which draws the same blobs as before, in
  their own batches tagged with a new `kLightBlobs` render command, and
  records a `LightDef` (position, blob size, color faded with height as
  the blob is, brightness on objects, core) on the frame's view.
  `Renderer::SetViewLights` hands
  the renderer the main view's list before its light passes (null for
  views drawn to textures). GL ignores both, so its frames are
  unchanged (captures match within run-to-run noise).
- Vulkan: the main view's lights go into a per-frame storage buffer
  (frame set binding 3, up to 64; more falls back to the blobs for the
  frame) and the tagged blobs are skipped. Every main-view object draw
  that takes the light textures (floor reflections and background
  passes too) adds each light to the light texture value before the
  usual combine: the blob texture's falloff (a fit within 0.013) over
  horizontal distance, as the blobs had it, times facing relative to
  flat ground (wrapped `N.L + 0.5` over flat ground's, capped at 1):
  ground gets just what the blob gave it, the side toward a light keeps
  it and the far side goes dark. Over 3D distance, lights hovering a
  little off the ground lost about two thirds of their light under
  them. Reflections skip facing (they're mirrored). Facing fades out
  inside a light's core, so a light inside its carrier (the Chosen
  One's, a shield's) glows on it as the blob did.
- Shadows: opaque ray-traced draws (not reflections or background
  passes) trace one ray to each of their 4 strongest
  lights, stopping the light's core short of its center (a shield's
  inner radius, 1.0 for light nodes, about a character's reach, 0.1
  for fuses), so a light never shadows its own carrier. Hard shadows, no history, so no grain or trails.
- New feature bit `kObjectRayLights` (spec constant 7); the pipeline
  key's feature field is 8 bits. History is only attached when shadows
  or occlusion are on.

Results (RTX 3050 Laptop, release):

- Brightness: in a still test scene (two light nodes, TNT boxes, a
  shielded character on Doom Shroom) the pools get 95 to 111% of the
  blobs' light; the frame's mean is 0.450 against 0.456, the
  difference being box faces turned away and the boxes' shadows. On
  Hockey Stadium (floor reflection) 0.565 against 0.570; with the
  lights raised 4 units, 0.439 against 0.442.
- Cost: about 3% more GPU time per frame in that scene (4.29 to
  4.43ms, measured with the GPU in a slow power state, so only the
  ratio means anything); within noise in the gameplay replay.
- Validation and synchronization validation clean: lights switched on
  and off in play with MSAA 4x, the gameplay replay, the 1.1/1.2 path,
  and Intel (ray tracing unavailable, row greyed out).

### Ray traced reflections

With "Ray Traced Reflections" on, everything that has a cube map
reflection today (powerup boxes, bombs, TNT, characters, the menu's
stage) reflects the actual scene where its rays hit something, and its
cube map where they don't. Off by default. Design, and where the result
differs from it:
`docs/superpowers/specs/2026-12-22-rt-reflections-design.md`; code in
`ray_reflections_vk.cc` and `ray_hit_data_vk.cc`.

- Needs: ray tracing as above, `VK_KHR_ray_tracing_pipeline`, descriptor
  indexing (runtime arrays, non-uniform indexing, partially bound and
  update-after-bind sampled images, updates to unused slots while frames
  are in flight, and limits that fit the texture arrays below) and
  `independentBlend`. It also needs the camera target, so High or Higher
  quality; below that, everything keeps its cube map and nothing gets
  set up for reflections. It works with the other ray-traced effects
  off, and averages over frames whatever Temporal Smoothing says.
- Hit data: each scene instance has a 160-byte row (vertex and index
  buffer addresses, colors, texture slots, flags) in a per-frame buffer,
  found by the instance's custom index. Textures and cube maps get
  permanent slots in two bindless arrays (4096 and 64). A slot is freed
  through the deferred delete, so a frame in flight never finds another
  texture in it.
- Targets: until the frame's trace, the camera target has two more color
  attachments. Opaque reflecting object draws skip their cube map sample
  and write a weight (RGBA16F: what the sample would have been
  multiplied by, the reflection type, the cube map's slot) and a surface
  (RGBA32F: normal, motion slot, mip level, distance to the camera, and
  how far below black the draw's color came out). Other opaque draws
  write zeros, and the trace also compares the distance with the depth
  buffer, so nothing reflects through what covers it.
- Trace: `Renderer::CameraOpaqueDone`, a new hook between the camera's
  opaque and transparent passes, first runs `reflect_tiles.comp`, which
  lists the 8x8 pixel tiles where something reflects. `reflect.comp` then
  covers just those (an indirect dispatch) with ray queries. It gets the
  hit's full material (`hit_material.glsl`: texture, colorize, add color,
  its own cube map) and lights it with the sun's shadow (one more ray) and
  the ray traced lights, if on. The combine draws the same tiles over the
  opaque scene, so smoke, sprites and shields still cover reflections.
  Frames that draw nothing reflecting skip all of it.
- Strength: misses add just what the cube map sample would have. Hits
  replace part of the surface's color instead, by Schlick's Fresnel from
  a face-on strength per type (char and soft 0.1, sharp 0.2, sharper
  0.25, sharpest 0.3, from `kFaceOnStrength` in `reflect.comp`; powerup
  0.2, from `RenderLook::powerup_shine`), times the draw's reflection
  color, which can only lower it. The cube maps are mostly black, and
  adding a whole lit scene by weights made for them turned surfaces
  white.
- Blur: rays spread over a cone by type (half its angle is 0.35 radians
  for char and soft, 0.12 powerup, 0.08 sharp, 0.04 sharper, 0.01
  sharpest) and get averaged over up to 16, 16, 8, 8, 4 and 2 frames,
  found again by the draw's motion and last frame's camera as the shadow
  history is, and blended from four pixels like it. The nearest one alone
  left sharper reflections about 2 pixels behind under a slow camera, and
  very blurry ones about 6 (now under half a pixel, and 2). Rays start at
  a random place per pixel, as a patterned start showed on flat sides.
  History gets shorter the faster a reflection turns, and is capped at 2
  frames where rays hit something moving in the last 15 frames. A pixel also asks 8 others around it whether theirs did in the
  last three; surfaces that stay put skip that while nothing in the scene
  has moved for as long (0.1 ms less in the menu and with the still boxes;
  the table below is from before that).
- Ray count: one per pixel, and up to 4 (2 for sharper, always 1 for
  sharpest) where there's no history, where something moving was hit
  lately, and on bright cube map highlights that some rays miss into.
  Ray count and history length go by earlier frames only. Going by what
  this frame's rays hit counts hits and misses differently, and small
  moving things came out far too weak.
- MSAA: the trace runs once per pixel, for the first sample that
  reflects, and scales the result by the share of samples that show that
  surface. That share is an average, so outlines aren't quite as smooth
  as with reflections off (one edge strayed 0.109 pixels from a smooth
  curve, against 0.086).
- The trace has one pipeline for MSAA and one without, each created by
  the first frame that needs it. If the driver can't create one, that mode
  keeps its cube maps.
- Each frame either traces or samples cube maps everywhere. The first
  frame after switching it on, a resize or an MSAA change still samples
  cube maps, while the targets get made.
- Memory: 64 bytes per pixel (weight 8, surface 16, two frames of
  history at 16, half of that its info, result 8), 127 MiB at 1080p. At
  MSAA 4x the first two are multisampled: 136 bytes, 269 MiB. These
  images are freed when the setting goes off. Some things don't depend
  on it: the instance table and, on devices that support reflections,
  texture slots and a sampled usage flag on the multisampled camera
  depth. What that flag costs wasn't measured.

Results (RTX 3050 Laptop, release, fullscreen 1080p, Higher quality,
shadows, occlusion and smoothing on), GPU time per frame:

| | Off | On | Added |
| --- | --- | --- | --- |
| Replay | 2.14 ms | 2.75 ms | 0.61 ms |
| Replay, MSAA 4x | 2.71 ms | 3.47 ms | 0.75 ms |
| Main menu | 1.82 ms | 2.80 ms | 0.98 ms |
| 28 powerup boxes filling the screen | 2.70 ms | 4.82 ms | 2.12 ms |
| The same, all spinning | 6.00 ms | 12.16 ms | 6.2 ms |

- That table is from before the tiles. The trace used to run a ray tracing
  pipeline over every pixel, and most of the cost was where nothing
  reflects. Benchmark scene at 1080p with every effect on, six characters:
  trace 462us and full-screen combine about 110us before; now 37us to list
  the tiles, 150us to trace and 7us to combine. Of the trace's drop, the
  tiles alone got it to 240us, and ray queries in a compute shader instead
  of the pipeline to 160us in the same conditions. Only four still boxes:
  289us plus 92us before, 36us, 32us and 3us now.
- Under MSAA 4x, listing the tiles takes 170us, as every sample gets read
  (550us with one shader invocation reading a whole tile's).
- The replay has only a few reflecting things on screen; the menu's
  stage reflects as a whole. The boxes are the worst case we know of.
  The 2 ms we allow for tracing at full resolution goes by the replay,
  which is well under it.
- Not measured: the boxes with MSAA 4x, and reflections together with
  ray traced lights.
- With every ray forced to miss, the picture matches the setting off
  (worst screen region 0.0015 of full brightness, with MSAA 4x).
- Validation and synchronization validation clean: a still scene,
  toggling in play, window resizes and the replay, each with MSAA 4x;
  Hockey Stadium, a map change, Medium quality, reflections as the only
  ray-traced effect, the 1.1/1.2 path (no ray tracing there, so cube
  maps) and Intel (no ray tracing, row greyed out).

Known limits:

- Only what has a cube map reflection today gets a traced one. The game
  maps' own ground has none; the menu's stage does.
- Only opaque object draws of the main world are in the ray scene, so
  transparent things (shields, smoke, sprites, blasts' flashes) and the
  background don't show in reflections. Neither do meshes left out of
  the scene for changing too often.
- Transparent things that reflect, texture views and the mirrored copy
  of the world under Hockey Stadium's floor keep their cube maps. That
  floor itself has no cube map reflection and stays as it was.
- One bounce: a hit shows its own cube map, not another traced
  reflection.
- Hits get no occlusion or vignette, and no blob shadows or blob lights
  (with ray traced lights on, those light hits, without shadows).
- Small or fast-moving things are grainy in reflections, since they get
  little history.
- Moving or changing lights, and things that vanish, fade out of
  reflections gradually; changes to the shadow, light and Look settings
  don't. With the longest history (16 frames), about a third is left
  after 16 frames and a tenth after 36.
- Under MSAA, a pixel where two reflecting surfaces meet only gets the
  first one's reflection.
- Tested on one NVIDIA GPU only.

### Ray traced color bleeding

With "Ray Traced Color Bleeding" on, light bounces once off nearby
surfaces and carries their color: shadows and corners fill with it, and
lit surfaces turn slightly toward its hue. Off by default. Design, and
where the result differs from it:
`docs/superpowers/specs/2026-12-24-rt-color-bleeding-design.md`; code in
`ray_bounce_vk.cc`, with the recorded images in `ray_surfaces_vk.cc`.

- Needs what reflections need, plus five color attachments, and High or
  Higher quality. Works with every other ray-traced effect off.
- Record: opaque object draws write their surface (the target reflections
  use) and a material (RGBA8: the color before ray traced shadow and
  occlusion, and what those multiply it by).
- Trace, at half the width and height: one ray per pixel (four without
  history), cosine-weighted, no farther than the range. Hits are lit as
  in reflections (`lit_hit.glsl`) and fade out toward the range. The
  frame's lights (shields, blasts, flags, fuses) shine on hits whether
  Ray Traced Lights is on or off, the first 64 of them.
  A compute shader with ray queries, which took a third less time than the
  same as a ray tracing pipeline.
- Averaged over up to 16 frames (8 near hits that moved lately), then
  smoothed between neighbors on the same surface by two compute passes.
  The smoothed result never goes into the history. The trace notes which 8x8
  tiles got any light, and only those and their neighbors get smoothed; the
  combine skips the rest too.
- Geometry for telling surfaces apart is 32 bits a pixel (distance and
  normal), so one gather reads four. On flat surfaces, filtering reads the
  light.
- Combine: a full-screen draw scales that up along edges (going by depth
  where it's nearly flat, else by the recorded surface) and blends it
  into the scene ahead of reflections. Shadows get back part of what was
  taken away, never more: at any strength they stay no brighter than the
  surface without a shadow. The rest keeps its brightness and only shifts
  in hue.
- If there's no memory for the images, one warning gets logged and it
  stays off until its setting, the resolution or MSAA changes. If the
  driver can't create the trace's or the smoothing's pipeline, it stays
  off.
  `BA_VULKAN_RT_BOUNCE_FAIL=memory` or `=pipeline` forces either.
- `BA_VULKAN_RT_COLOR_BLEEDING=0/1` overrides the setting, and the
  `bounce` debug view shows the bounced light alone.
- Memory at 1080p (computed, not measured): 61 MiB, or 30 on top of
  reflections; with MSAA 4x 180 and 53. Freed when the setting goes off.

GPU time per frame before the passes got faster (RTX 3050 Laptop, release,
1080p window, Higher quality, shadows, occlusion at High and lights on):

| | Off | On | Added |
| --- | --- | --- | --- |
| Quiet scene | 3.76 ms | 4.85 ms | 1.1 ms |
| Quiet scene, reflections on | 4.59 ms | 5.79 ms | 1.2 ms |
| Six characters fighting, reflections on | 8.26 ms | 9.95 ms | 1.7 ms |
| The same with MSAA 4x | 9.47 ms | 10.83 ms | 1.4 ms |

Since then, with everything on, six characters and frames capped at 150
fps, the passes went from 984 to 715 us: trace 480 to 362, smoothing 224 to
168, combine 280 to 185. Smoothing with groupshared memory instead of
sampling was slower (310 us against 234), and cheaper math alone didn't help
the combine: reading the recorded surface and running its edge code did
cost.

Known limits: one bounce; no bounced light in reflections; smoke,
sprites, shields' bubbles and the background neither give nor take it
(shields' light does count); a blast's color comes and goes over a few
frames; tested on one NVIDIA GPU only.

### Ideas for more ray-traced effects

Shadow and occlusion rays only answer "is something in the way", which
is what makes them cheap; reflection rays also look up what they hit.
Roughly in order of payoff for the effort; each would get its own switch
like the ones above.

Cheap, building on what's there:

1. Soft shadows (done; see "Ray tracing history"): aim each shadow ray at a slightly different point on
   the sun's disc and average over frames, so shadows are sharp at the
   contact and blur with distance. Probably the biggest visual gain for
   this art style. The averaging needs care so moving objects don't
   smear (reproject with the previous frame's matrices, and drop history
   where depth disagrees).
2. Cleaner, wider ambient occlusion (done, with a radius up to 3): the same averaging over frames
   removes the grain, which then pays for a longer radius, so objects
   darken the ground around them and not only their own creases.
3. More things that block light: shields, flashes and partly
   transparent objects, possibly casting tinted shadows. Today only
   opaque object draws go into the scene.

Medium, new light sources:

4. Shadows from explosions and other dynamic lights (done; see "Ray
   traced lights"). Deferred alternative, to build and compare later:
   keep the blobs and subtract each nearby light's blocked share per
   pixel, which keeps today's tuned look where nothing is in the way.

Bigger, needs to know what a ray hit. Both use the same per-instance
data, which reflections brought: a table of buffer addresses, colors and
texture slots that a shader looks up at a hit.

5. Ray-traced reflections (done; see "Ray traced reflections"): shiny
   surfaces show the actual scene (characters, bombs, props) instead of
   a fixed cube map.
6. One-bounce global illumination (done; see "Ray traced color
   bleeding"): light picks up color from nearby
   surfaces (a red character tints the floor under it, wood glows warm
   near a blast). The most expensive and needs real denoising, but
   changes the look the most.

Next steps:

- A smaller surface target (16 bytes a pixel now). The distance, normal,
  motion slot and mip level fit in 8; the deficit would have to move to
  the weight target.
- Half-resolution reflection tracing with an edge-aware upscale in the
  combine. The replay doesn't need it, but views full of reflecting
  boxes would gain (see the costs above).
- Idea 3 with any-hit shaders, which ray tracing pipelines allow.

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
3. Performance: done. GPU timing, precise barriers, reusable dynamic
   buffers, batched uploads, specialization constants, attachment
   load and store ops. Vulkan leads GL by half or more on NVIDIA and is
   level with it on Intel.
4. Platforms: done here (see "Platforms"). Left: building and running
   on Windows and macOS, an Android app adapter and pre-rotation.
5. Optional ray tracing: done (see "Ray tracing"), reflections
   and color bleeding included. Next: half-resolution reflections if
   their cost matters.
