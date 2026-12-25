// Released under the MIT License. See LICENSE for details.

#ifndef BALLISTICA_BASE_GRAPHICS_VULKAN_RENDERER_VK_H_
#define BALLISTICA_BASE_GRAPHICS_VULKAN_RENDERER_VK_H_

#if BA_ENABLE_VULKAN

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "ballistica/base/graphics/renderer/renderer.h"
#include "ballistica/base/graphics/vulkan/vulkan_functions_vk.h"
#include "ballistica/shared/foundation/object.h"
#include "ballistica/shared/math/matrix44f.h"
#include "ballistica/shared/math/rect.h"

// Forward-declared so the header doesn't pull in the allocator.
typedef struct VmaAllocator_T* VmaAllocator;
typedef struct VmaAllocation_T* VmaAllocation;
typedef struct VmaVirtualBlock_T* VmaVirtualBlock;
typedef struct VmaVirtualAllocation_T* VmaVirtualAllocation;

namespace ballistica::base {

/// A VkResult's name, for errors.
auto VkResultName(VkResult r) -> const char*;

/// Fatal error naming the call and result unless it returns VK_SUCCESS.
#define BA_VK_CHECK(EXPR)                                                   \
  do {                                                                      \
    VkResult ba_vk_result_ = (EXPR);                                        \
    if (ba_vk_result_ != VK_SUCCESS) {                                      \
      FatalError(std::string("Vulkan call failed: ") + #EXPR + " -> "       \
                 + VkResultName(ba_vk_result_) + " ("                       \
                 + std::to_string(static_cast<int>(ba_vk_result_)) + ")."); \
    }                                                                       \
  } while (0)

/// Renderer backed by Vulkan 1.3.
///
/// Work in progress. Uses dynamic rendering (no render-pass or
/// framebuffer objects) and dynamic state for depth, culling and
/// viewports, so the only thing pipelines are keyed on is vertex
/// layout, blending, topology and attachment formats.
///
/// Image orientation: swapchain images are drawn top-down (negative
/// viewport height, as is usual in Vulkan), while offscreen targets are
/// drawn bottom-up like GL framebuffers so that the texture coordinates
/// the engine computes for sampling them keep working unchanged.
class RendererVK : public Renderer {
 public:
  class TextureDataVK;
  class MeshAssetDataVK;
  class MeshDataVK;
  class RenderTargetVK;
  struct RenderViewDataVK;

  /// How the window system hands us a surface.
  struct SurfaceProvider {
    /// Instance extensions the window system needs.
    std::vector<std::string> instance_extensions;
    /// Make a surface for the window, or return VK_NULL_HANDLE on
    /// failure.
    std::function<VkSurfaceKHR(VkInstance)> create_surface;
    /// The Vulkan loader's entry point (the window system loads it), or
    /// null if there's no loader.
    PFN_vkGetInstanceProcAddr get_instance_proc_addr{};
    /// Name of the GPU to use if it's usable ('Vulkan Device' setting);
    /// empty to pick the best one.
    std::string device_name;
  };

  /// The ray-traced effects and how they look (see the 'Ray Traced ...'
  /// settings in AppConfig).
  struct RayTracingSettings {
    bool shadows{};
    bool ao{};
    /// How much full shadow and full occlusion darken (0-1).
    float shadow_strength{0.4f};
    float ao_strength{0.7f};
    /// How far occlusion rays look, in world units.
    float ao_radius{1.0f};
    int ao_rays{6};
    /// How wide the sun looks to shadow rays (0-1; 1 is 5 degrees).
    float shadow_softness{0.3f};
    /// Average each pixel's ray results over frames (see
    /// ray_history_vk.cc).
    bool smoothing{true};
    /// Light nodes, shields and fuses as point lights with shadows (see
    /// ray_lights_vk.cc).
    bool lights{};
    /// Shiny surfaces reflect the actual scene (needs the device to
    /// support it, see reflections_supported_).
    bool reflections{};
    /// Nearby surfaces color each other (see ray_bounce_vk.cc), this
    /// strongly (0-3) and from this far away at most (world units).
    bool bounce{};
    float bounce_strength{1.0f};
    float bounce_range{2.0f};
  };

  explicit RendererVK(SurfaceProvider surface_provider);

  /// Whether this loader has a device we could probably run on (Vulkan
  /// 1.1 or newer with the features we need), checked with a throwaway
  /// instance before committing to a Vulkan window. Can't tell whether
  /// the device presents to the window, which needs the window. Sets
  /// `why` when not.
  static auto CanRun(PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                     std::string* why) -> bool;

  ~RendererVK() override;

  /// Pick the swapchain present mode for a vsync setting; takes effect
  /// on the next frame. Returns whether vsync is on.
  auto SetVSync(VSync vsync) -> bool;

  /// Takes effect on the next frame. Effects the device can't do stay
  /// off, and BA_VULKAN_RT_SHADOWS and BA_VULKAN_RT_AO override the
  /// toggles.
  void SetRayTracingSettings(const RayTracingSettings& settings);

  void SetDebugView(int view) override;
  void SetLook(const RenderLook& look) override;
  void SetGPUProfile(bool on) override;
  auto TakeGPUPassTimes() -> std::string override;

  void Load() override;
  void Unload() override;
  auto ReadBackFrame(std::vector<uint8_t>* rgba, int* width, int* height,
                     bool* content_only) -> bool override;
  auto GetAutoGraphicsQuality() -> GraphicsQuality override;
  auto GetAutoTextureQuality() -> TextureQuality override;
  auto GetMSAASampleCounts() -> std::vector<int> override;
  auto GetBackendName() -> std::string override { return "Vulkan"; }
  auto GetDeviceNames() -> std::vector<std::string> override {
    return device_names_;
  }
  auto GetDeviceName() -> std::string override {
    return device_props_.deviceName;
  }
  auto SupportsRayTracing() -> bool override { return ray_tracing_; }
  auto SupportsRayTracedColorBleeding() -> bool override {
    return ray_tracing_ && bounce_supported_;
  }
  auto SupportsRayTracedReflections() -> bool override {
    return reflections_supported_;
  }
  auto WantsDepthPrepass() -> bool override;
  void SetDepthPrepass(DepthPrepass stage) override;
  void CameraOpaqueDone(FrameDef* frame_def) override;

  /// Where vertex data for a draw comes from. Each of our mesh types
  /// stores its vertices in one of these arrangements.
  /// Our shader programs.
  enum class Program : uint8_t {
    kSimple,
    kObject,
    kColorize,
    kFx,
    kLayered,
    kSprite,
    kSmoke,
    kBlur,
    kPostProcess,
    kShield
  };

  enum class VertexLayout : uint8_t {
    kObjectFull,
    kSimpleFull,
    kDualTextureFull,
    kSimpleSplit,
    kObjectSplit,
    kSmokeFull,
    kSprite,
  };

  /// A GPU buffer with its allocation. All of ours stay mapped.
  struct BufferVK {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    void* mapped{};
    VkDeviceSize size{};
    /// For buffers made with SHADER_DEVICE_ADDRESS usage; 0 otherwise.
    VkDeviceAddress address{};
    /// For a piece of a block (see CreateMeshBuffer_): where in `buffer`
    /// it starts (`address` and `mapped` are the piece's own), and its
    /// place in the block's bookkeeping. `allocation` stays null.
    VkDeviceSize offset{};
    VmaVirtualBlock block{};
    VmaVirtualAllocation piece{};
  };

  /// A ray tracing pipeline and its shader binding table. Groups: ray
  /// generation 0, miss 1, hit group 2. See CreateRayPipeline_.
  struct RayPipelineVK {
    VkPipeline pipeline{};
    BufferVK sbt;
    VkStridedDeviceAddressRegionKHR regions[4]{};
    bool failed{};
  };

  /// A GPU image with its allocation and the layout we last left it in.
  struct ImageVK {
    VkImage image{};
    VmaAllocation allocation{};
    VkImageView view{};
    /// Reads alpha as 1, for sampling targets made without alpha (GL
    /// gives those an RGB format); null otherwise.
    VkImageView opaque_view{};
    VkFormat format{VK_FORMAT_UNDEFINED};
    VkImageAspectFlags aspect{};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
    uint32_t width{};
    uint32_t height{};
    uint32_t mip_levels{1};
    /// 6 for cube maps.
    uint32_t layers{1};
    /// Above 1 for multisampled (MSAA) attachments, which only get
    /// drawn into and resolved, never sampled.
    VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
  };

 protected:
  void DrawDebug() override;
  void CheckForErrors() override;
  void UpdateVignetteTex_(bool force) override;
  void GenerateCameraBufferBlurPasses() override;
  void UpdateMeshes(
      const std::vector<Object::Ref<MeshDataClientHandle>>& meshes,
      const std::vector<int8_t>& index_sizes,
      const std::vector<uint32_t>& index_draw_counts,
      const std::vector<Object::Ref<MeshBufferBase>>& buffers) override;
  void SetDepthWriting(bool enable) override;
  void SetDepthTesting(bool enable) override;
  void SetDrawAtEqualDepth(bool enable) override;
  void InvalidateFramebuffer(bool color, bool depth,
                             bool target_read_framebuffer) override;
  auto NewScreenRenderTarget() -> RenderTarget* override;
  auto NewFramebufferRenderTarget(int width, int height, bool linear_interp,
                                  bool depth, bool texture, bool depth_texture,
                                  bool high_quality, bool msaa, bool alpha)
      -> Object::Ref<RenderTarget> override;
  void PushGroupMarker(const char* label) override;
  void PopGroupMarker() override;
  void BlitBuffer(RenderTarget* src, RenderTarget* dst, bool depth,
                  bool linear_interpolation, bool force_shader_blit,
                  bool invalidate_source) override;
  auto IsMSAAEnabled() const -> bool override;
  void UpdateMSAAEnabled_() override;
  void VREyeRenderBegin() override;
  void RenderFrameDefEnd() override;
  void CardboardDisableScissor() override;
  void CardboardEnableScissor() override;
#if BA_VR_BUILD
  void VRSyncRenderStates() override;
#endif

  auto NewRenderViewData() -> Object::Ref<RenderViewRendererData> override;
  void LoadCurrentViewData() override;
  auto NewMeshAssetData(const MeshAsset& mesh)
      -> Object::Ref<MeshAssetRendererData> override;
  auto NewTextureData(const TextureAsset& texture)
      -> Object::Ref<TextureAssetRendererData> override;
  auto NewMeshData(MeshDataType t, MeshDrawType draw_type)
      -> MeshRendererData* override;
  void DeleteMeshData(MeshRendererData* data, MeshDataType t) override;
  void ProcessRenderCommandBuffer(RenderCommandBuffer* buffer,
                                  const RenderPass& pass,
                                  RenderTarget* render_target) override;
  void SetDepthRange(float min, float max) override;
  void FlipCullFace() override;

 private:
  enum class BlendMode : uint8_t { kNone, kAlpha, kPremult };

  /// What our shaders take as push constants (see shaders/*.vert). The
  /// simple program uses only the part before light_shadow.
  struct PushConstants {
    /// Object and colorize programs (colorize ignores light_shadow).
    struct Object {
      /// Model space to world space; identity for world-space meshes.
      float model_world[16];
      /// Object: add color. Colorize: mask add multiplier.
      float add[4];
      float colorize[3][4];
      /// Per-program flags; see the shaders.
      float params[4];
      /// Reflection color, with tint and ambient color.
      float reflect[4];
    };
    struct Fx {
      float shadow_params[4];
      float shadow_color[4];
      float misc[4];
      float glow[4];
      float mode[4];
    };
    struct Layered {
      float underlay[4];
      float layer1[4];
      float layer2[4];
      float params[4];
    };
    struct Sprite {
      float cam_orient[16];
      /// Camera-aligned, overlay.
      float params[4];
    };
    struct Smoke {
      /// Overlay.
      float params[4];
    };
    struct Blur {
      /// Tap spacing in uv.
      float pixel_size[4];
    };
    struct PostProcess {
      /// Depth-of-field ranges as depth-buffer values.
      float dof[4];
      /// x: distortion (the vertex shader's); the rest unused.
      float params[4];
      /// The world's depth range: start, span.
      float eye_depth[4];
      /// For distortion; filled in at draw time.
      float model_view[16];
    };
    union Extra {
      Object object;
      Fx fx;
      Layered layered;
      Sprite sprite;
      Smoke smoke;
      Blur blur;
      PostProcess post_process;
    };

    float mvp[16];
    float color[4];
    /// Per program from here on; the simple program uses none of it.
    Extra extra;
  };
  static constexpr uint32_t kSimplePushSize = offsetof(PushConstants, extra);
  /// How much of them a program's shaders take.
  static constexpr auto PushSize_(Program program) -> uint32_t {
    switch (program) {
      case Program::kSimple:
      case Program::kShield:
        return kSimplePushSize;
      case Program::kFx:
        return kSimplePushSize + sizeof(PushConstants::Fx);
      case Program::kLayered:
        return kSimplePushSize + sizeof(PushConstants::Layered);
      case Program::kSprite:
        return kSimplePushSize + sizeof(PushConstants::Sprite);
      case Program::kSmoke:
        return kSimplePushSize + sizeof(PushConstants::Smoke);
      case Program::kBlur:
        return kSimplePushSize + sizeof(PushConstants::Blur);
      case Program::kPostProcess:
        return kSimplePushSize + sizeof(PushConstants::PostProcess);
      default:
        return sizeof(PushConstants);
    }
  }

  /// Texture slots (descriptor set numbers). Programs give some of
  /// them different meanings; the camera buffer's depth is always in
  /// slot 1 and its blurred versions from slot 2 on.
  enum TextureSlot : uint8_t {
    kColorSlot,
    kLightShadowSlot,
    kMaskSlot = kLightShadowSlot,
    kDepthSlot = kLightShadowSlot,
    kColorizeSlot,
    kBlurSlot = kColorizeSlot,
    kVignetteSlot,
    kBlurMoreSlot = kVignetteSlot,
    kSlightBlurSlot,
    kReflectionSlot = kSlightBlurSlot,
    kSlotCount
  };
  /// The descriptor set after the texture slots: per-frame uniforms.
  static constexpr uint32_t kFrameSet = kSlotCount;
  /// After that, with ray tracing on: the scene's acceleration
  /// structure.
  static constexpr uint32_t kRaySet = kSlotCount + 1;

  /// Values that change per pass rather than per draw, in a uniform
  /// buffer (see shaders/object.vert).
  struct FrameUniforms {
    float light_shadow_projection[16];
    float cam_pos[4];
    /// Toward the light (ray-traced shadows).
    float sun_dir[4];
    /// Shadow multiplier, occlusion strength, occlusion radius and
    /// occlusion ray count (see RayTracingSettings).
    float ray_params[4];
    /// Last frame's main view: world to clip (GL-style) and camera
    /// position, whose w is 1 when there's history to use.
    float prev_view_proj[16];
    float prev_cam_pos[4];
    /// Frame index (for noise), the shadow cone's tangent, and the most
    /// frames the history averages for shadows and for occlusion.
    float history[4];
    /// The history images' size in xy, the debug view in z, and the frame
    /// index again in w, with a longer wrap (for settled occlusion rays).
    float history_size[4];
    /// x: how many lights (see ray_lights_vk.cc).
    float lights[4];
  };

  /// Program features, baked into pipelines as fragment-shader
  /// specialization constants (bit i is constant i) so unused texture
  /// reads compile away; GL builds a program per combination.
  static constexpr uint32_t kObjectReflect = 1;
  static constexpr uint32_t kObjectLightShadow = 2;
  static constexpr uint32_t kObjectColorize = 4;
  static constexpr uint32_t kPostProcessHigher = 1;
  static constexpr uint32_t kPostProcessEyes = 2;
  static constexpr uint32_t kColorizeMasked = 1;
  static constexpr uint32_t kFxMaskUV2 = 1;
  /// Picks blur_quad.frag, rather than setting a constant.
  static constexpr uint32_t kBlurQuad = 1;
  /// Ray-traced shadows and ambient occlusion, for object draws in the
  /// beauty pass when turned on (see ray_tracing_vk.cc).
  static constexpr uint32_t kObjectRayShadows = 8;
  static constexpr uint32_t kObjectRayAO = 16;
  /// Debug facing-ratio shading (collision meshes and such): darker
  /// edge-on, flat across each face. Read by the vertex shader too.
  static constexpr uint32_t kObjectFacingRatio = 32;
  /// Ray-traced results get blended with and written into the history
  /// (opaque object draws in a rendering scope with the history
  /// attachment; see ray_history_vk.cc).
  static constexpr uint32_t kObjectRayHistory = 64;
  /// The frame's lights (see ray_lights_vk.cc).
  static constexpr uint32_t kObjectRayLights = 128;
  static constexpr int kFeatureBits = 8;
  /// Most lights a frame lights itself; past this it keeps the blobs.
  static constexpr int kMaxLights = 64;
  /// Motion matrices a frame can hold (see MotionSlot_).
  static constexpr uint32_t kMaxMotionSlots = 4096;
  static constexpr VkFormat kHistoryFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
  /// Ray traced reflections' targets (see ray_reflections_vk.cc).
  static constexpr VkFormat kReflectWeightFormat =
      VK_FORMAT_R16G16B16A16_SFLOAT;
  static constexpr VkFormat kReflectSurfaceFormat =
      VK_FORMAT_R32G32B32A32_SFLOAT;
  static constexpr VkFormat kMaterialFormat = VK_FORMAT_R8G8B8A8_UNORM;
  static constexpr VkFormat kReflectResultFormat =
      VK_FORMAT_R16G16B16A16_SFLOAT;
  static constexpr VkFormat kReflectInfoFormat = VK_FORMAT_R16G16B16A16_UINT;

  struct Material {
    Program program{Program::kSimple};
    BlendMode blend{BlendMode::kNone};
    bool double_sided{};
    /// Draws with this material are dropped (shading types that need
    /// shaders we don't have yet).
    bool skip{};
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f};
    /// Per texture slot; null binds white. The vignette is filled in at
    /// draw time.
    VkDescriptorSet sets[kSlotCount]{};
    /// The same textures' slots in the bindless arrays, for rays that
    /// hit the draw (see ray_hit_data_vk.cc): 2D, except the reflection
    /// slot's, which is a cube map slot. 0 (white) for none and for
    /// render targets.
    uint16_t texture_slots[kSlotCount]{};
    /// Object program: positions are already in world space.
    bool world_space{};
    /// Which optional parts the program uses (kObjectReflect and so on).
    uint32_t features{};
    /// With kObjectReflect: the reflection type (1 char, 2 powerup, 3
    /// soft, 4 sharp, 5 sharper, 6 sharpest; see ReflectionTypeOf_).
    uint8_t reflect_type{};
    /// The program's push constants past color. For the object program
    /// the light/shadow matrix is filled in at draw time.
    PushConstants::Extra extra{};
  };

  struct FrameResources {
    /// Holds `cmd` and `upload_cmd`; reset as a whole, in one call, once
    /// the slot's last frame is done.
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkFence fence{};
    VkSemaphore image_available{};
    uint64_t frame_number{};
    /// FrameUniforms blocks written this frame, one per change.
    BufferVK uniforms;
    VkDescriptorSet uniform_set{};
    VkDeviceSize uniform_used{};
    /// Whether this frame's command buffer writes GPU timestamps.
    bool timed{};
    /// Whether its upload commands did (always their own pair).
    bool upload_timed{};
    /// What starts at each of the frame's timestamps, in order.
    std::vector<const char*> gpu_marks;
    /// Motion matrices for this frame's draws (see MotionSlot_); slot 0
    /// is identity.
    BufferVK motion;
    uint32_t motion_used{};
    /// This frame's lights (see ray_lights_vk.cc).
    BufferVK lights;
    /// One RayInstanceGPU per instance of this frame's ray scene, by
    /// instance custom index; as many as the slot's instance buffer
    /// holds (see BeginRayFrame_).
    BufferVK instance_rows;
    /// What uniform_set's history binding points at.
    VkImageView history_bound{};
    /// Uploads for this frame, submitted just ahead of `cmd`.
    VkCommandBuffer upload_cmd{};
  };

  /// Something the GPU may still be using, to destroy once the frame
  /// that last used it is done. Whichever handles are set get destroyed.
  struct DeferredDelete {
    uint64_t frame_number{};
    VkBuffer buffer{};
    VkImage image{};
    VkImageView view{};
    VkImageView opaque_view{};
    VmaAllocation allocation{};
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    VkAccelerationStructureKHR acceleration_structure{};
    /// A bindless texture slot to make free again (see
    /// ray_hit_data_vk.cc); 0 for none.
    uint32_t texture_slot{};
    bool cube_slot{};
    /// Part of a mesh block to make free again.
    VmaVirtualBlock block{};
    VmaVirtualAllocation piece{};
  };

  // Setup and teardown.
  void CreateInstance_(const SurfaceProvider& provider);
  void PickPhysicalDevice_(const std::string& preferred);
  void CreateDevice_();
  void LoadEntryPoints_();
  void CreateAllocator_();
  void CreateFrameResources_();
  void CreatePipelineObjects_();
  void CreateDefaultTextures_();
  void CreateSwapchain_();
  /// The present mode we use for a vsync setting on this surface.
  auto PresentModeFor_(VSync vsync) const -> VkPresentModeKHR;
  /// For surfaces that can't be blitted into: draws `src` as a quad.
  void BlitByDrawing_(RenderTargetVK* src, RenderTargetVK* dst);
  /// Everything hanging off the swapchain except the handle itself,
  /// which a new swapchain wants to be handed.
  void DestroySwapchainImages_();
  void DestroySwapchain_();
  void ReportTextureCompressionTypes_();

  // Frames.
  void BeginFrameIfNeeded_();
  void EndFrame_();
  void RunDeferredDeletes_(bool all);
  void Destroy_(const DeferredDelete& d);

  // Rendering scopes.
  /// Start drawing into `target`. `fresh` is a new pass the engine asked
  /// for (DrawBegin); otherwise we're resuming one that got interrupted.
  void BeginRendering_(RenderTargetVK* target, bool fresh, bool clear_color,
                       const float* clear_rgba, bool clear_depth);
  void EndRendering_();
  /// Make sure we're drawing into this target; returns false if we
  /// can't (no swapchain image to draw to this frame, say).
  auto EnsureRenderingTo_(RenderTargetVK* target) -> bool;
  void ApplyViewport_();
  void ApplyScissor_();

  // Drawing.
  void DrawMesh_(VertexLayout layout, const BufferVK* vb0, const BufferVK* vb1,
                 const BufferVK* ib, VkIndexType index_type,
                 uint32_t element_count, bool lines);

  // Ray tracing (optional, VK_KHR_ray_query; ray_tracing_vk.cc).
  // BA_VULKAN_RT_SHADOWS=1 and BA_VULKAN_RT_AO=1 turn the two effects
  // on. Opaque object draws in the beauty pass go into a top-level
  // acceleration structure built each frame ahead of the frame's own
  // commands; each mesh gets a bottom-level one, built once and again
  // when its data changes.

  /// A mesh's bottom-level acceleration structure.
  struct RayMeshVK {
    VkAccelerationStructureKHR blas{};
    BufferVK buffer;
    VkDeviceAddress address{};
    /// The mesh data version it was built from.
    uint64_t version{};
    /// Rebuilds so far; meshes that keep changing get left out.
    int rebuilds{};
    bool left_out{};
  };
  /// What a bottom-level build reads: float3 positions at the start of
  /// each vertex, and indices. Also where hit shading finds the
  /// vertices' uvs (normalized uint16 pairs) and normals (normalized
  /// int16 triples): byte offsets within a vertex, uvs in their own
  /// buffer for split layouts and in `positions` otherwise.
  struct RayGeometryVK {
    /// The positions' bounds; left as they are if unknown.
    float lo[3]{};
    float hi[3]{};
    const BufferVK* positions{};
    VkDeviceSize stride{};
    uint32_t vertex_count{};
    const BufferVK* indices{};
    VkIndexType index_type{};
    uint32_t index_count{};
    uint64_t version{};
    const BufferVK* uvs{};
    VkDeviceSize uv_stride{};
    VkDeviceSize uv_offset{};
    VkDeviceSize normal_offset{};
    bool has_normals{};
    bool has_uvs{};
  };
  /// One row of the per-frame instance table (FrameResources::
  /// instance_rows): what a ray hitting the instance needs to shade it.
  /// std430; keep in step with Instance in shaders/ray_hit.glsl. Colors
  /// are as the object shader's push constants get them (color times
  /// the view's tint; reflect with tint and ambient).
  struct RayInstanceGPU {
    /// Buffer device addresses. `uvs` equals `positions` for interleaved
    /// layouts.
    uint64_t positions;
    uint64_t uvs;
    uint64_t indices;
    /// Bytes per vertex; normal_offset and uv_offset are byte offsets
    /// within a vertex.
    uint32_t position_stride;
    uint32_t normal_offset;
    uint32_t uv_stride;
    uint32_t uv_offset;
    /// 2 or 4 bytes.
    uint32_t index_size;
    /// kRayProgramObject and so on.
    uint32_t program;
    /// kRayInstanceMoving and so on.
    uint32_t flags;
    /// Bindless slots: 2D color and colorize mask, and cube map.
    uint32_t tex_color;
    uint32_t tex_colorize;
    uint32_t tex_cube;
    float color[4];
    float add[4];
    float colorize_a[4];
    float colorize_b[4];
    float colorize_c[4];
    float reflect[4];
  };
  static constexpr uint32_t kRayInstanceMoving = 1;
  static constexpr uint32_t kRayInstancePremultiplied = 2;
  static constexpr uint32_t kRayInstanceLightShadow = 4;
  static constexpr uint32_t kRayInstanceHasNormals = 8;
  static constexpr uint32_t kRayInstanceHasUVs = 16;
  /// Takes the object light texture (lights are dimmer on objects).
  static constexpr uint32_t kRayInstanceObjectLight = 32;
  static constexpr uint32_t kRayProgramObject = 0;
  static constexpr uint32_t kRayProgramSimple = 1;
  static constexpr uint32_t kRayProgramOther = 2;
  /// Bindless array sizes (slot 0 of each is white).
  static constexpr uint32_t kMaxTextureSlots = 4096;
  static constexpr uint32_t kMaxCubeSlots = 64;
  /// Per frame slot: the scene's top-level structure and what feeds it.
  struct RayFrameVK {
    BufferVK instances;
    uint32_t capacity{};
    uint32_t count{};
    BufferVK tlas_buffer;
    VkAccelerationStructureKHR tlas{};
    /// How many instances tlas was last built with; none before its first
    /// build.
    std::optional<uint32_t> built_count;
    /// How often it was updated since its last full build, and the
    /// scratch space that takes with as many instances.
    int refits{};
    VkDeviceSize update_scratch_size{};
    BufferVK scratch;
    VkDescriptorSet set{};
  };
  struct RayBuildVK {
    VkAccelerationStructureKHR blas{};
    VkAccelerationStructureGeometryKHR geometry{};
    uint32_t primitive_count{};
    VkDeviceSize scratch_size{};
  };
  /// Whether the device can and the user asked; fills in extensions and
  /// features to enable.
  auto WantRayTracing_(std::vector<const char*>* extensions) -> bool;
  void CreateRayResources_();
  void DestroyRayResources_();
  /// Frame start: grow this slot's top-level structure if last frame
  /// overflowed it, and bind it.
  void BeginRayFrame_(VkCommandBuffer cmd);
  // Ray tracing history (ray_history_vk.cc).
  void CreateHistoryResources_();
  void DestroyHistoryResources_();
  /// Swap the history images and get last frame's ready to read; once
  /// per frame, outside rendering.
  void BeginHistoryFrame_();
  /// (Re)create or drop the history images for what this frame wanted.
  void EndHistoryFrame_();
  /// Whether ray-traced effects should keep history right now.
  auto HistoryWanted_() const -> bool;
  /// The target the main view's world draws into, if it has one.
  auto HistoryTarget_() -> RenderTarget*;
  /// The image a rendering scope on `target` (with this color image and
  /// sample count) should write history to as its second color
  /// attachment, or null for none.
  auto HistoryAttachment_(RenderTarget* target, const ImageVK* color,
                          VkSampleCountFlagBits samples) -> ImageVK*;
  /// The motion-buffer slot for a draw with identity `id` (0 for none):
  /// 0 for static, -1 for no history (new this frame), else a slot
  /// holding world space to last frame's world space. Also records the
  /// main view's camera the first time in a frame.
  auto MotionSlot_(uint64_t id, const Matrix44f& model_world) -> float;
  /// The main view's GL-style world to clip matrix; for its beauty
  /// passes' draws.
  auto MainViewProjection_() const -> const Matrix44f&;
  /// Whether a model-to-world matrix flattens what it places to nothing
  /// (props grow from scale 0 as they spawn). Such a draw shows nothing
  /// and has no inverse, which the ray scene and history need.
  static auto IsDegenerate_(const float* model_world) -> bool;
  void LogMotionStats_();
  /// After DrawMesh_: whether that draw goes into the scene.
  auto RayDrawPending_() const -> bool { return ray_draw_pending_; }
  void AddRayInstance_(RayMeshVK* mesh, const RayGeometryVK& geometry);
  void SetViewLights(const std::vector<LightDef>* lights) override;
  // Hit data (ray_hit_data_vk.cc): bindless texture slots and the
  // instance table's rows.
  void CreateHitDataResources_();
  /// Whether the device's limits allow texture arrays as big as ours.
  auto TextureArraysFit_() const -> bool;
  void DestroyHitDataResources_();
  /// Frame start, once the slot's last frame is done.
  void BeginHitDataFrame_();
  /// A permanent slot for a texture's view and sampler, written into
  /// the bindless set; 0 (white) when there's no room or no bindless
  /// set. `owner` holds the slot and gets rewritten if the slot moves
  /// (BA_VULKAN_RT_SLOT_STRESS).
  auto AllocateTextureSlot_(VkImageView view, VkSampler sampler, bool cube,
                            uint32_t* owner) -> uint32_t;
  /// Free a slot once the current frame is done with it.
  void FreeTextureSlotDeferred_(uint32_t slot, bool cube);
  /// The deferred delete's half: white back into the slot, and free.
  void ReleaseTextureSlot_(uint32_t slot, bool cube, uint64_t freed_frame);
  auto TextureSlot_(TextureDataVK* data) -> uint32_t;
  /// A texture's 2D slot, or its cube map slot; 0 for none.
  auto TextureSlotFor_(const TextureAsset* t) -> uint16_t;
  auto CubeTextureSlotFor_(const TextureAsset* t) -> uint16_t;
  /// A material's texture in a slot: its descriptor set and its
  /// bindless slot.
  void SetMaterialTexture_(Material* m, TextureSlot slot,
                           const TextureAsset* t);
  /// This draw's row for the instance table, from the current material.
  void FillRayInstanceRow_(const RayGeometryVK& geometry, bool moving,
                           RayInstanceGPU* row);
  void CreateLightResources_();
  void DestroyLightResources_();
  void DestroyRayMesh_(RayMeshVK* mesh);
  /// Frame end: build what's queued, into the upload commands.
  void BuildRayStructures_();
  /// Buffer usage for mesh data: with ray tracing on, it can also feed
  /// acceleration structure builds.
  auto MeshUsage_(VkBufferUsageFlags usage) const -> VkBufferUsageFlags {
    return ray_tracing_ ? usage | kRayInputUsage : usage;
  }
  /// What a buffer read by acceleration structure builds needs.
  static constexpr VkBufferUsageFlags kRayInputUsage =
      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
      | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  /// Vertex or index data that never changes, in elements of `stride`
  /// bytes. Meshes share big buffers, so that most draws needn't bind any.
  auto CreateMeshBuffer_(VkDeviceSize size, VkDeviceSize stride,
                         const void* data) -> BufferVK;
  auto CreateDeviceBuffer_(VkDeviceSize size, VkBufferUsageFlags usage)
      -> BufferVK;
  /// The device address for a new buffer with this usage, or 0.
  auto BufferAddress_(VkBuffer buffer, VkBufferUsageFlags usage) const
      -> VkDeviceAddress;
  void ComputeSunDirection_(float* out) const;
  void DestroyAccelerationStructure_(VkAccelerationStructureKHR handle);
  auto GetPipeline_(uint64_t key, Program program, VertexLayout layout,
                    BlendMode blend, bool lines, VkFormat color_format,
                    VkFormat depth_format, VkSampleCountFlagBits samples,
                    bool history, bool reflect, bool bounce, uint32_t features,
                    bool depth_only) -> VkPipeline;
  /// A ray tracing pipeline from this ray generation shader and the hit
  /// and miss shaders all of them share; false if the driver can't, which
  /// sets `failed` and logs a warning starting with `label`.
  auto CreateRayPipeline_(const char* label, const uint32_t* rgen,
                          size_t rgen_size, VkPipelineLayout layout,
                          RayPipelineVK* out) -> bool;
  void DestroyRayPipeline_(RayPipelineVK* pipeline);
  // Recorded surfaces (ray_surfaces_vk.cc).
  void BeginSurfaceFrame_();
  /// The surface image for a rendering scope on the camera target with
  /// this color image, or null if there's none that fits yet.
  auto SurfaceAttachment_(const ImageVK* color, VkSampleCountFlagBits samples)
      -> ImageVK*;
  /// The surface and material images for a rendering scope on `target`
  /// in a frame with color bleeding, or false for none.
  auto BounceAttachments_(RenderTarget* target, const ImageVK* color,
                          VkSampleCountFlagBits samples, ImageVK** surface,
                          ImageVK** material) -> bool;
  /// Frame end: (re)create or drop the images for what this frame wanted.
  void EndSurfaceFrame_();
  /// For a draw recording its surface: note the main view's camera, once
  /// a frame, for the passes to rebuild positions with.
  void NoteSurfaceView_();
  /// How much a pixel widens per unit of distance from that camera.
  auto PixelWidening_(const Rect& viewport) const -> float;
  void DestroySurfaceResources_();
  // Ray traced color bleeding (ray_bounce_vk.cc).
  /// Frame start: decide whether this frame records and traces for it
  /// (bounce_active_).
  void BeginBounceFrame_();
  /// Frame end: (re)create or drop the images for what this frame wanted.
  /// Goes before EndSurfaceFrame_, which forgets that.
  void EndBounceFrame_();
  /// Create one of color bleeding's images. If there's no memory for it,
  /// they all go, and the effect stays off until its setting or the
  /// target's size or samples change.
  auto CreateBounceImage_(ImageVK* image, uint32_t width, uint32_t height,
                          VkFormat format, VkImageUsageFlags usage,
                          VkSampleCountFlagBits samples) -> bool;
  /// Trace, smooth and blend into `color`, reading what draws recorded and
  /// `depth` (the camera target's, drawn through `viewport`), outside
  /// rendering.
  void RunBounce_(ImageVK* color, ImageVK* depth, const Rect& viewport);
  void CreateBounceLayout_();
  /// Make sure of the trace and smoothing pipelines for multisampled
  /// targets or for others; false if the driver can't (which gets logged
  /// once).
  auto BouncePipelines_(bool multisampled) -> bool;
  auto CreateBounceCompute_(const uint32_t* code, size_t size) -> VkPipeline;
  auto BounceCombinePipeline_(VkFormat color_format,
                              VkSampleCountFlagBits samples, bool overwrite)
      -> VkPipeline;
  void DestroyBounceResources_();
  /// A pipeline drawing over the target's color without vertex input (or
  /// with the listed tiles, for the reflections' vertex shader), dimming it
  /// by the output's alpha, or replacing it with `overwrite`.
  auto CreateCombinePipeline_(VkFormat color_format, VkFormat depth_format,
                              VkSampleCountFlagBits samples, bool history,
                              bool overwrite, VkShaderModule vert,
                              VkShaderModule frag,
                              VkPipelineLayout layout) -> VkPipeline;
  // Ray traced reflections (ray_reflections_vk.cc).
  void DestroyReflectionResources_();
  /// Frame start: decide whether this frame traces reflections
  /// (reflections_active_).
  void BeginReflectionFrame_();
  /// Frame end: (re)create or drop the targets for what this frame
  /// wanted.
  void EndReflectionFrame_();
  /// The reflection weight and surface images a rendering scope on
  /// `target` attaches (as its third and fourth color attachments), or
  /// false for none.
  auto ReflectionAttachments_(RenderTarget* target, const ImageVK* color,
                              VkSampleCountFlagBits samples, ImageVK** weight,
                              ImageVK** surface) -> bool;
  /// Trace into reflect_add_, reading the targets and `depth` (the
  /// camera target's, drawn through `viewport`), outside rendering.
  void TraceReflections_(ImageVK* depth, VkSampleCountFlagBits samples,
                         const Rect& viewport);
  /// Blend reflect_add_ into the color of the camera target's rendering
  /// scope, which must be active.
  void CombineReflections_(VkFormat color_format, VkFormat depth_format,
                           VkSampleCountFlagBits samples);
  /// Whether the reflection targets and the camera's depth can have this
  /// many samples and be read by the trace.
  auto ReflectionSamplesSupported_(VkSampleCountFlagBits samples) const -> bool;
  /// The trace's pipeline for multisampled targets or for others, created
  /// when first asked for; null if the driver can't (which gets logged
  /// once).
  auto ReflectionPipeline_(bool multisampled) -> VkPipeline;
  auto CreateTilePipeline_(bool multisampled) -> bool;
  void BufferBarrier_(const BufferVK& buffer, VkPipelineStageFlags2 src_stages,
                      VkAccessFlags2 src_access,
                      VkPipelineStageFlags2 dst_stages,
                      VkAccessFlags2 dst_access);
  /// The descriptor sets and layout both share.
  void CreateReflectionLayout_();
  void DestroyReflectionPipelines_();
  auto ReflectCombinePipeline_(VkFormat color_format, VkFormat depth_format,
                               VkSampleCountFlagBits samples, bool history,
                               bool overwrite) -> VkPipeline;
  /// Which built-in reflection a cube map is (1-6; 4, sharp, for any
  /// other cube map).
  auto ReflectionTypeOf_(const TextureAsset* cube) -> uint8_t;
  /// The same from a cube map's asset name, which never changes, so it
  /// can be asked from any thread.
  static auto ReflectionTypeForName_(const std::string& name) -> uint8_t;
  static constexpr uint8_t kDefaultReflectionType = 4;
  /// Resolve a multisampled target into a same-size single-sample one,
  /// color averaged and (optionally) depth from sample 0, in an empty
  /// rendering scope (a transfer can't resolve depth).
  void ResolveMultisampled_(RenderTargetVK* src, RenderTargetVK* dst,
                            bool depth, bool invalidate_source);
  /// Order a new rendering scope's use of an attachment that stays in
  /// its layout (multisampled ones) after the previous scope's.
  void AttachmentBarrier_(ImageVK* image);
  /// While gather_barriers_ is on, the frame's Transition and
  /// AttachmentBarrier_ calls collect here, to be recorded in one go. An
  /// image can be in there only once.
  void GatherBarrier_(const VkImageMemoryBarrier2& barrier);
  void RecordGatheredBarriers_();
  /// Fill in msaa_sample_counts_.
  void FindMSAASampleCounts_();
  auto TextureSet_(const TextureAsset* t) -> VkDescriptorSet;
  /// The light/shadow buffer objects sample; null for none.
  auto LightShadowSet_(LightShadowType type) -> VkDescriptorSet;
  auto RenderTargetSet_(RenderTarget* t) -> VkDescriptorSet;
  void ScissorPush_(const Rect& r);
  void ScissorPop_();
  void ReadShading_(RenderCommandBuffer* buffer);
  /// Fill in a material for the shading types of the programs besides
  /// simple, object and colorize.
  void ReadExtraArgs_(ShadingType shading, const int* ints, const float* floats,
                      const TextureAsset* const* textures, Material* m);
  /// Fill in a material for a post-process shading type; `distort` is
  /// its distortion amount.
  void ReadPostProcessArgs_(ShadingType shading, float distort, Material* m);
  /// The camera buffer's depth, or null if there's no camera buffer.
  auto CameraDepthSet_() -> VkDescriptorSet;
  /// A cube map's set, or a white cube if it has none.
  auto CubeTextureSet_(const TextureAsset* t) -> VkDescriptorSet;
  /// Make sure the per-frame uniforms bound match the graphics server's.
  void BindFrameUniforms_();
  /// Leave an offscreen target's images where samplers can read them.
  void MakeReadable_(RenderTargetVK* target);

 public:
  // Lower level helpers; public so our nested types can use them.
  auto device() const -> VkDevice { return device_; }
  auto allocator() const -> VmaAllocator { return allocator_; }
  auto stats_counts() -> Stats* { return stats(); }
  /// A mapped buffer, filled from `data` if given. `readback` makes it
  /// one the CPU reads from rather than writes to.
  auto CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                    const void* data, bool readback = false) -> BufferVK;
  void DestroyBufferDeferred(BufferVK* buffer);
  void DestroyBufferNow(BufferVK* buffer);
  /// CreateImage(), for images we can do without: returns what went wrong
  /// instead of failing hard, and leaves `out` empty then.
  auto TryCreateImage(ImageVK* out, uint32_t width, uint32_t height,
                      uint32_t mips, VkFormat format, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect, uint32_t layers = 1,
                      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT)
      -> VkResult;
  /// Six layers make a cube map.
  auto CreateImage(uint32_t width, uint32_t height, uint32_t mips,
                   VkFormat format, VkImageUsageFlags usage,
                   VkImageAspectFlags aspect, uint32_t layers = 1,
                   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT)
      -> ImageVK;
  auto CreateView(VkImage image, VkFormat format, VkImageAspectFlags aspect,
                  uint32_t mips, uint32_t layers = 1, bool opaque_alpha = false)
      -> VkImageView;
  void DestroyImageDeferred(ImageVK* image);
  void DestroyImageNow(ImageVK* image);
  /// Record a layout change for an image into a command buffer.
  /// more_stages adds to the stages that use it in the new layout.
  void Transition(VkCommandBuffer cmd, ImageVK* image, VkImageLayout layout,
                  VkPipelineStageFlags2 more_stages = 0);
  /// Stages besides fragment shaders that read textures: ray tracing,
  /// for the reflection trace's hits and misses.
  auto TextureReadStages_() const -> VkPipelineStageFlags2 {
    return reflections_supported_
               ? VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR
               : VK_PIPELINE_STAGE_2_NONE;
  }
  /// Run some commands on the GPU right away and wait for them. This
  /// stalls the GPU; only screenshot readback needs it (setup goes
  /// through UploadCommands).
  void RunOneShot(const std::function<void(VkCommandBuffer)>& fn);
  /// A command buffer for setting up newly created images: it runs
  /// ahead of the next frame's commands, in the same submit, so nothing
  /// waits on it. Only for resources no recorded frame has touched yet,
  /// since it runs before everything that frame records.
  auto UploadCommands() -> VkCommandBuffer;
  auto AllocateTextureSet(VkImageView view, VkSampler sampler)
      -> VkDescriptorSet;
  void FreeTextureSetDeferred(VkDescriptorSet set);
  /// Make a sampled RGBA8 image from pixels (rows bottom-up, as GL).
  /// Every layer gets the same pixels.
  auto CreateRGBA8Image(uint32_t width, uint32_t height, const uint8_t* rgba,
                        uint32_t layers = 1) -> ImageVK;
  auto GetSampler(TextureWrapping wrap_u, TextureWrapping wrap_v, bool mipmaps,
                  bool linear) -> VkSampler;
  /// Whether this device can sample a compressed texture format.
  auto SupportsCompressed(TextureFormat format) const -> bool;

 private:
  VkInstance instance_{};
  VkDebugUtilsMessengerEXT debug_messenger_{};
  VkSurfaceKHR surface_{};
  VkPhysicalDevice physical_device_{};
  VkPhysicalDeviceProperties device_props_{};
  VkDevice device_{};
  VkQueue queue_{};
  uint32_t queue_family_{};
  VmaAllocator allocator_{};
  bool validation_enabled_{};
  bool debug_utils_enabled_{};
  /// Dynamic rendering, synchronization2 and extended dynamic state
  /// come from Vulkan 1.3 core; otherwise from their extensions (1.1
  /// and 1.2 devices: many Android drivers, older MoltenVK).
  bool core13_{};
  /// The device is a portability implementation (MoltenVK).
  bool portability_subset_{};
  /// For VMA: the device's version, capped at what we're built for.
  uint32_t device_api_version_{};
  bool supports_anisotropy_{};
  bool supports_independent_blend_{};
  /// Whether halving blur steps share texture reads between pixels.
  bool blur_quads_{};
  bool supports_bc_{};
  bool supports_etc2_{};
  bool supports_astc_{};
  float max_anisotropy_{1.0f};

  // Swapchain.
  VkSwapchainKHR swapchain_{};
  VkExtent2D swapchain_extent_{};
  /// The window size (in pixels) the swapchain was last built for. The
  /// OS picks the actual extent, which can briefly disagree.
  uint32_t swapchain_built_for_w_{};
  uint32_t swapchain_built_for_h_{};
  std::vector<ImageVK> swapchain_images_;
  std::vector<VkSemaphore> render_finished_;
  ImageVK depth_image_;
  VkFormat depth_format_{VK_FORMAT_UNDEFINED};
  VSync vsync_{VSync::kAlways};
  bool swapchain_dirty_{true};
  /// Whether swapchain images can be blitted and cleared into.
  bool swapchain_transfer_dst_{true};
  /// Sample counts our color and depth formats both support (above 1),
  /// ascending; filled in by CreateDevice_.
  std::vector<int> msaa_sample_counts_;
  /// Sample counts kHistoryFormat attachments allow.
  VkSampleCountFlags history_sample_counts_{};
  /// Sample counts the reflection targets allow (attached and sampled),
  /// and that the depth format allows sampled.
  VkSampleCountFlags reflect_sample_counts_{};
  VkSampleCountFlags reflect_depth_sample_counts_{};
  /// What the camera's MSAA target uses; 1 for none (see
  /// UpdateMSAAEnabled_).
  VkSampleCountFlagBits msaa_samples_{VK_SAMPLE_COUNT_1_BIT};

  // Frames. Three in flight lets the CPU record a frame while the GPU
  // works through the two before it. With two, the CPU often sat waiting
  // on a slot fence and Iris Xe ran about 5% slower. Vsynced latency is
  // still bounded by the swapchain, much as with GL drivers that queue up
  // to three frames.
  static constexpr int kFramesInFlight = 3;

  /// A buffer the CPU rewrites from time to time (dynamic mesh data).
  /// Keeps up to one copy more than there are frames in flight, so an
  /// update never touches a copy the GPU may still be reading, and
  /// reuses those copies rather than allocating per update.
  struct DynamicBufferVK {
    static constexpr int kMaxCopies = kFramesInFlight + 1;
    BufferVK copies[kMaxCopies];
    /// Frame number each copy was last drawn from; 0 for never.
    uint64_t last_used[kMaxCopies]{};
    int count{};
    /// The copy holding the latest data, or -1 for none (empty data).
    int current{-1};
    auto buffer() -> BufferVK* {
      return current < 0 ? nullptr : &copies[current];
    }
  };
  void UpdateDynamicBuffer_(DynamicBufferVK* buffer, const void* data,
                            VkDeviceSize size, VkBufferUsageFlags usage);
  void DestroyDynamicBuffer_(DynamicBufferVK* buffer);
  /// Note that the current frame draws from the current copy.
  void MarkDynamicBufferUsed_(DynamicBufferVK* buffer) {
    if (buffer->current >= 0) {
      buffer->last_used[buffer->current] = frame_number_;
    }
  }
  /// Room for a few hundred FrameUniforms changes a frame; they change
  /// per pass, not per draw.
  static constexpr VkDeviceSize kFrameUniformBytes = 64 * 1024;
  FrameResources frames_[kFramesInFlight]{};
  int frame_slot_{};
  uint64_t frame_number_{1};
  uint64_t completed_frame_number_{};

  // GPU timing under BA_RENDER_PROFILE: timestamps where each pass starts
  // and at the frame's end, plus a pair around the upload commands. Whole
  // frames go to stats() for the graphics server to log, passes to
  // TakeGPUPassTimes. Passes can overlap on the GPU, so a pass's time is
  // what it added, not all it did.
  static constexpr uint32_t kMaxGPUMarks = 62;
  static constexpr uint32_t kGPUQueriesPerSlot = kMaxGPUMarks + 2;
  void ReadGPUTimestamps_(FrameResources* frame);
  /// Note that the pass called `name` (a literal) starts here.
  void GPUMark_(const char* name);
  auto GPUPassName_(const RenderTargetVK* target) const -> const char*;
  void AddGPUPassTime_(const char* name, uint64_t begin, uint64_t end);
  std::vector<std::pair<std::string, int64_t>> gpu_pass_ns_;
  int gpu_pass_frames_{};
  VkQueryPool timestamp_pool_{};
  uint64_t timestamp_mask_{};
  uint32_t timestamp_valid_bits_{};
  bool gpu_profile_{};
  /// What the shaders show (see Renderer::SetDebugView). Starts from the
  /// BA_VULKAN_RT_DEBUG env var.
  int debug_view_{DebugViewFromEnv_()};
  static auto DebugViewFromEnv_() -> int;
  RenderLook look_;
  bool have_swapchain_image_{};
  uint32_t swapchain_image_index_{};
  /// For one-off commands; frames use their own pools.
  VkCommandPool command_pool_{};
  /// This frame's command buffer; null between frames.
  VkCommandBuffer cmd_{};
  /// This frame's upload commands, while recording.
  VkCommandBuffer upload_cmd_{};
  /// Whether we've waited on the current frame slot's previous use.
  bool slot_ready_{};
  void WaitForFrameSlot_();
  /// In frame order, so the finished ones are always at the front.
  std::deque<DeferredDelete> deferred_deletes_;

  // Pipelines.
  VkDescriptorSetLayout texture_set_layout_{};
  VkDescriptorSetLayout frame_set_layout_{};
  VkDescriptorPool frame_pool_{};
  /// Spacing of FrameUniforms blocks (the device's offset alignment).
  VkDeviceSize uniform_stride_{};
  /// What's bound at kFrameSet in this frame's command buffer.
  FrameUniforms bound_uniforms_{};
  bool uniforms_bound_{};
  /// The states (see GraphicsServer) of the matrices those came from.
  int uniforms_light_shadow_state_{};
  int uniforms_cam_pos_state_{};
  std::vector<VkDescriptorPool> descriptor_pools_;
  std::unordered_map<VkDescriptorSet, VkDescriptorPool> set_pools_;
  VkPipelineLayout pipeline_layout_{};
  VkShaderModule simple_vert_{};
  VkShaderModule simple_frag_{};
  VkShaderModule object_vert_{};
  VkShaderModule object_frag_{};
  /// The ray tracing build with history (kObjectRayHistory).
  VkShaderModule object_history_frag_{};
  /// Ray tracing builds writing the reflection targets, without and
  /// with history (see ray_reflections_vk.cc).
  VkShaderModule object_reflect_frag_{};
  VkShaderModule object_history_reflect_frag_{};
  /// The other opaque world programs, writing zeros there.
  VkShaderModule simple_reflect_frag_{};
  VkShaderModule colorize_reflect_frag_{};
  /// The same with the material target, by whether there's a reflection
  /// weight target (and for objects, history first).
  VkShaderModule object_bounce_frags_[2][2]{};
  VkShaderModule simple_bounce_frags_[2]{};
  VkShaderModule colorize_bounce_frags_[2]{};
  VkShaderModule reflect_combine_vert_{};
  VkShaderModule reflect_combine_frag_{};
  VkShaderModule colorize_frag_{};
  VkShaderModule fx_vert_{};
  VkShaderModule fx_frag_{};
  VkShaderModule layered_frag_{};
  VkShaderModule sprite_vert_{};
  VkShaderModule sprite_frag_{};
  VkShaderModule smoke_vert_{};
  VkShaderModule smoke_frag_{};
  VkShaderModule blur_vert_{};
  VkShaderModule blur_frag_{};
  VkShaderModule blur_quad_frag_{};
  VkShaderModule post_process_vert_{};
  VkShaderModule post_process_frag_{};
  VkShaderModule shield_vert_{};
  VkShaderModule shield_frag_{};

  /// Whether the device does ray queries (and we set them up); the
  /// effects in use are ray_features_.
  bool ray_tracing_{};
  /// Whether the device also has all that reflections need (and we
  /// enabled it): ray tracing pipelines, descriptor indexing, room for
  /// our texture arrays, and independent blending.
  bool reflections_supported_{};
  /// Reflections supported, asked for and ray tracing on.
  auto ReflectionsWanted_() const -> bool {
    return reflections_supported_ && ray_settings_.reflections && ray_tracing_;
  }
  bool reflections_on_{};
  /// The same for color bleeding.
  bool bounce_supported_{};
  auto BounceWanted_() const -> bool {
    return bounce_supported_ && ray_settings_.bounce && ray_tracing_;
  }
  bool bounce_on_{};
  // Recorded surfaces; see ray_surfaces_vk.cc.
  /// Per pixel: normal, deficit, motion slot and cube map mip level, and
  /// camera distance (see shaders/reflect_surface.glsl). Multisampled like
  /// the camera target.
  ImageVK surface_image_;
  uint32_t surface_need_w_{};
  uint32_t surface_need_h_{};
  VkSampleCountFlagBits surface_need_samples_{VK_SAMPLE_COUNT_1_BIT};
  /// Per pixel: color before ray traced shadow and occlusion (rgb), and
  /// what those multiply it by (a). Only color bleeding uses it.
  ImageVK material_image_;
  bool material_needed_{};
  /// These images have been cleared this frame.
  bool surfaces_cleared_{};
  bool materials_cleared_{};
  /// This frame's passes that read them have run (later scopes don't
  /// attach them).
  bool surfaces_used_{};
  /// A draw recorded its surface this frame, and the camera it noted.
  bool surface_view_set_{};
  Matrix44f surface_view_proj_;
  Vector3f surface_cam_{};
  float surface_depth_min_{};
  float surface_depth_max_{1.0f};
  // Ray traced color bleeding; see ray_bounce_vk.cc.
  /// This frame records materials and traces.
  bool bounce_active_{};
  /// The current rendering scope has the material target.
  bool bounce_scope_{};
  /// All at half the camera target's size, rounded up. Bounced light
  /// averaged over frames (rgb) and the share of rays that hit anything
  /// (a), what it was seen from and how old it is (see
  /// PackBounceGeometry in shaders/bounce_common.glsl): the trace writes
  /// [bounce_history_write_] and reads the other, last frame's.
  ImageVK bounce_history_[2];
  ImageVK bounce_geometry_[2];
  ImageVK bounce_age_[2];
  int bounce_history_write_{};
  /// Smoothed between neighbors; [0] has the end result.
  ImageVK bounce_blur_[2];
  /// One pixel per compute group: which got any light, and which of them or
  /// their neighbors did (so only those get smoothed).
  ImageVK bounce_tiles_[2];
  /// This frame's trace wrote history, and last frame's did.
  bool bounce_wrote_{};
  bool bounce_history_valid_{};
  /// There was no memory for the images at this size and sample count.
  bool bounce_no_memory_{};
  uint32_t bounce_no_memory_w_{};
  uint32_t bounce_no_memory_h_{};
  VkSampleCountFlagBits bounce_no_memory_samples_{};
  /// The viewport the last trace ran with.
  Rect bounce_viewport_;
  /// One set per frame slot, for all the passes.
  VkDescriptorSetLayout bounce_set_layout_{};
  VkDescriptorPool bounce_pool_{};
  VkDescriptorSet bounce_sets_[kFramesInFlight]{};
  VkPipelineLayout bounce_layout_{};
  /// The second of each reads multisampled targets.
  struct BouncePipelinesVK {
    VkPipeline trace{};
    VkPipeline smooth{};
    bool failed{};
  };
  BouncePipelinesVK bounce_pipelines_[2];
  VkShaderModule bounce_combine_vert_{};
  VkShaderModule bounce_combine_frag_{};
  VkShaderModule bounce_combine_ms_frag_{};
  // Ray traced reflections; see ray_reflections_vk.cc.
  /// This frame writes the reflection targets and traces.
  bool reflections_active_{};
  /// The weight target has been cleared this frame.
  bool reflect_cleared_{};
  /// The current rendering scope has the reflection targets.
  bool reflect_scope_{};
  /// Something drew into the weight target this frame.
  bool reflect_drawn_{};
  /// Per pixel: weight (rgb) and reflection type and cube map slot (a);
  /// see shaders/reflect_surface.glsl. Multisampled like the camera target.
  ImageVK reflect_weight_;
  /// What rays hit, averaged over frames (rgb, scaled by a: the share of
  /// them that hit anything), and what it was seen from (distance, frames
  /// and so on; see HistoryInfo in reflect.rgen): the trace writes
  /// [reflect_history_write_] and reads the other, last frame's.
  ImageVK reflect_history_[2];
  ImageVK reflect_info_[2];
  int reflect_history_write_{};
  /// This frame's trace wrote history, and last frame's did.
  bool reflect_wrote_{};
  bool reflect_history_valid_{};
  /// The viewport the last trace ran with.
  Rect reflect_viewport_;
  /// What the traced reflections add to the color (rgb), and how much of
  /// the color itself they take away (a; 0 where rays missed), for the
  /// combine.
  ImageVK reflect_add_;
  /// reflect_add_ in a texture set, for the combine.
  VkDescriptorSet reflect_add_set_{};
  uint32_t reflect_need_w_{};
  uint32_t reflect_need_h_{};
  VkSampleCountFlagBits reflect_need_samples_{VK_SAMPLE_COUNT_1_BIT};
  /// The trace's own descriptor set (targets, depth, result, history and
  /// so on), one per frame slot.
  VkDescriptorSetLayout reflect_set_layout_{};
  VkDescriptorPool reflect_pool_{};
  VkDescriptorSet reflect_sets_[kFramesInFlight]{};
  VkPipelineLayout reflect_layout_{};
  /// The second reads multisampled targets. See ReflectionPipeline_.
  RayPipelineVK reflect_pipelines_[2];
  /// Finds the tiles to trace; same.
  VkPipeline reflect_tile_pipelines_[2]{};
  /// The tiles to trace and combine, with the indirect commands for both,
  /// and where each info image holds something (see
  /// shaders/reflect_tiles.glsl). New ones hold nothing yet.
  BufferVK reflect_tiles_;
  bool reflect_tiles_new_{};
  /// kObjectRayShadows and/or kObjectRayAO.
  uint32_t ray_features_{};
  RayTracingSettings ray_settings_;
  /// Devices PickPhysicalDevice_ found usable, by name.
  std::vector<std::string> device_names_;
  bool ray_draw_pending_{};
  /// The pending draw moved since last frame (or is new), so rays that
  /// hit it shouldn't lean on history (see MotionSlot_).
  bool ray_draw_moving_{};
  /// Whether it moved at all, however little.
  bool ray_draw_moved_{};
  /// Boxes around everything in the scene that moved since last frame, for
  /// object.frag's MovedNear (motion slots 1 on). Empty ones have lo above
  /// hi. The first one's lo[3] is the top of them all.
  struct MovedBoxVK {
    float lo[4]{1e6f, 1e6f, 1e6f, -1e6f};
    float hi[4]{-1e6f, -1e6f, -1e6f, 0.0f};
  };
  static constexpr int kMovedBoxes = 8;
  static_assert(sizeof(MovedBoxVK[2]) == sizeof(Matrix44f));
  /// Slot 0 is for what doesn't move, and the boxes come next.
  static constexpr uint32_t kFirstMotionSlot = 1 + kMovedBoxes / 2;
  MovedBoxVK moved_boxes_[kMovedBoxes]{};
  void AddMovedBox_(const RayGeometryVK& geometry);
  /// Scene instance masks: rays that take all of them hit either kind.
  static constexpr uint32_t kRayMaskStill = 0x01;
  static constexpr uint32_t kRayMaskMoved = 0x02;
  /// The last frame with something moving in the scene.
  uint64_t ray_moving_frame_{};
  /// This view's lights are in the frame's light buffer, and the shader
  /// lights with them in place of their blobs.
  bool lights_active_{};
  int light_count_{};
  /// How many lights are in this frame's buffer, for draws or not.
  int lights_uploaded_{};
  /// In a run of light blobs being left out (see kLightBlobs).
  bool skip_light_blobs_{};
  float ray_model_world_[16]{};
  VkDescriptorSetLayout ray_set_layout_{};
  VkDescriptorPool ray_pool_{};
  /// Every texture with a slot, by slot (2D binding 0, cube binding 1);
  /// see ray_hit_data_vk.cc. Not bound by drawing pipelines, and only
  /// there where the device supports reflections.
  VkDescriptorSetLayout bindless_layout_{};
  VkDescriptorPool bindless_pool_{};
  VkDescriptorSet bindless_set_{};
  struct TextureSlotVK {
    VkImageView view{};
    VkSampler sampler{};
    /// Where the owner keeps the slot number; null when free.
    uint32_t* owner{};
    /// The frame that freed it, while free.
    uint64_t freed_frame{};
  };
  std::vector<TextureSlotVK> texture_slots_;
  std::vector<TextureSlotVK> cube_slots_;
  std::vector<uint32_t> free_texture_slots_;
  std::vector<uint32_t> free_cube_slots_;
  RayFrameVK ray_frames_[kFramesInFlight]{};
  std::vector<RayBuildVK> ray_builds_;
  // Ray tracing history; see ray_history_vk.cc.
  /// This frame writes history_[history_write_] and reads the other.
  ImageVK history_[2];
  int history_write_{};
  /// Drawn into in place of history_[history_write_] with MSAA, then
  /// resolved into it.
  ImageVK history_ms_;
  /// All zeros; what the history binding holds while there's none.
  ImageVK history_empty_;
  /// The read image holds last frame's history.
  bool history_valid_{};
  /// This frame's write image got history (cleared, drawn or resolved).
  bool history_wrote_{};
  /// The history attachment has been cleared this frame.
  bool history_cleared_{};
  /// The current rendering scope has the history attachment.
  bool history_scope_{};
  /// What the history target needed this frame (0 width for nothing).
  uint32_t history_need_w_{};
  uint32_t history_need_h_{};
  VkSampleCountFlagBits history_need_samples_{VK_SAMPLE_COUNT_1_BIT};
  /// Smoothed time between frames, which sets how many frames history
  /// spans.
  double history_frame_seconds_{1.0 / 60.0};
  double history_last_frame_time_{};
  /// The motion key and draw count from the commands being processed
  /// (see RenderComponent::SetMotionKey), and the draw about to happen.
  uint64_t motion_base_{};
  uint32_t motion_count_{};
  uint64_t motion_id_{};
  /// Keyed draws' ids and model-to-world matrices, in drawing order.
  struct MotionDrawsVK {
    std::vector<uint64_t> ids;
    std::vector<Matrix44f> model_worlds;
  };
  /// This frame's and last frame's, and where in last frame's the next
  /// draw should be (frames mostly draw the same things in the same
  /// order).
  MotionDrawsVK motion_now_;
  MotionDrawsVK motion_prev_;
  size_t motion_prev_next_{};
  /// The main view's world to clip and camera position, this frame and
  /// last (once a ray-traced draw has recorded them).
  Matrix44f view_proj_now_;
  Matrix44f view_proj_prev_;
  Vector3f cam_now_{};
  Vector3f cam_prev_{};
  bool view_now_set_{};
  bool view_prev_set_{};
  /// For LogMotionStats_.
  int motion_keyed_{};
  int motion_matched_{};
  int motion_new_{};
  double motion_log_time_{};
  /// Instances last frame wanted; slots grow to this.
  uint32_t ray_instances_wanted_{};
  VkDeviceSize ray_scratch_alignment_{1};
  std::unordered_map<uint64_t, VkPipeline> pipelines_;
  /// Recently bound ones, by a hash of their keys: a frame switches
  /// between a few dozen, over and over.
  struct RecentPipelineVK {
    uint64_t key{UINT64_MAX};
    VkPipeline pipeline{};
  };
  static constexpr int kRecentPipelineBits = 7;
  RecentPipelineVK recent_pipelines_[1 << kRecentPipelineBits];
  std::unordered_map<uint32_t, VkSampler> samplers_;
  ImageVK white_image_;
  VkDescriptorSet white_set_{};
  /// Opaque red: a mask that changes nothing.
  ImageVK neutral_mask_image_;
  VkDescriptorSet neutral_mask_set_{};
  /// For objects without reflections.
  ImageVK white_cube_image_;
  VkDescriptorSet white_cube_set_{};

  // Current drawing state.
  /// The target we're drawing into right now.
  RenderTargetVK* current_target_{};
  /// The target the commands being processed want to draw into.
  RenderTargetVK* draw_target_{};
  /// The pass whose commands are being processed.
  const RenderPass* pass_{};
  bool rendering_active_{};
  /// See CreateMeshBuffer_.
  struct MeshBlockVK {
    BufferVK buffer;
    VmaVirtualBlock block{};
  };
  std::vector<MeshBlockVK> mesh_blocks_;
  /// See GatherBarrier_.
  bool gather_barriers_{};
  VkImageMemoryBarrier2 gathered_barriers_[8]{};
  uint32_t gathered_barrier_count_{};
  // What's bound in this frame's command buffer, to skip rebinding.
  static constexpr uint64_t kNoPipeline = UINT64_MAX;
  uint64_t bound_pipeline_key_{kNoPipeline};
  VkDescriptorSet bound_sets_[kSlotCount]{};
  /// Push constants as last pushed, up to bound_push_size_ bytes.
  PushConstants bound_push_{};
  uint32_t bound_push_size_{};
  VkBuffer bound_vertex_buffers_[2]{};
  VkBuffer bound_index_buffer_{};
  VkIndexType bound_index_type_{};
  bool dynamic_state_dirty_{true};
  bool depth_writing_{true};
  bool depth_testing_{};
  bool draw_at_equal_depth_{};
  DepthPrepass depth_prepass_{DepthPrepass::kOff};
  /// Dynamic state as last set (see DrawMesh_).
  struct DynamicStateVK {
    VkCullModeFlags cull{};
    VkFrontFace front_face{};
    bool depth_test{};
    bool depth_write{};
    bool equal_depth{};
  };
  DynamicStateVK bound_dynamic_state_;
  VkViewport bound_viewport_{};
  VkRect2D bound_scissor_{};
  bool draw_front_{true};
  float depth_range_min_{0.0f};
  float depth_range_max_{1.0f};
  Rect viewport_rect_{};
  bool viewport_dirty_{true};
  std::vector<Rect> scissor_rects_;
  Material material_;
  bool data_loaded_{};

  std::unique_ptr<MeshDataVK> screen_mesh_;
};

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN

#endif  // BALLISTICA_BASE_GRAPHICS_VULKAN_RENDERER_VK_H_
