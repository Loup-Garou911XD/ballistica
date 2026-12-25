// Released under the MIT License. See LICENSE for details.

#if BA_ENABLE_VULKAN

#include "ballistica/base/graphics/vulkan/renderer_vk.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "ballistica/base/app_adapter/app_adapter.h"
#include "ballistica/base/assets/mesh_asset.h"
#include "ballistica/base/assets/mesh_asset_renderer_data.h"
#include "ballistica/base/assets/texture_asset.h"
#include "ballistica/base/assets/texture_asset_preload_data.h"
#include "ballistica/base/assets/texture_asset_renderer_data.h"
#include "ballistica/base/graphics/component/special_component.h"
#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/mesh/mesh_buffer.h"
#include "ballistica/base/graphics/mesh/mesh_data.h"
#include "ballistica/base/graphics/mesh/mesh_index_buffer_16.h"
#include "ballistica/base/graphics/mesh/mesh_index_buffer_32.h"
#include "ballistica/base/graphics/mesh/mesh_renderer_data.h"
#include "ballistica/base/graphics/renderer/render_pass.h"
#include "ballistica/base/graphics/support/render_command_buffer.h"
#include "ballistica/base/graphics/vulkan/shaders_spv.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"
#include "ballistica/core/logging/logging_macros.h"
#include "ballistica/core/platform/platform.h"
#include "external/vulkan_memory_allocator/vk_mem_alloc.h"

namespace ballistica::base {

// Entry points that are core in Vulkan 1.3 but extensions before it.
// Calling the loader's exported core symbols on a 1.1 or 1.2 device
// isn't allowed, so everything goes through these, loaded once the
// device exists (RendererVK::LoadEntryPoints_). One renderer exists at
// a time.
namespace {
struct VkEntryPoints {
  PFN_vkCmdBeginRendering cmd_begin_rendering{};
  PFN_vkCmdEndRendering cmd_end_rendering{};
  PFN_vkCmdPipelineBarrier2 cmd_pipeline_barrier2{};
  PFN_vkCmdWriteTimestamp2 cmd_write_timestamp2{};
  PFN_vkQueueSubmit2 queue_submit2{};
  PFN_vkCmdSetCullMode cmd_set_cull_mode{};
  PFN_vkCmdSetFrontFace cmd_set_front_face{};
  PFN_vkCmdSetDepthTestEnable cmd_set_depth_test_enable{};
  PFN_vkCmdSetDepthWriteEnable cmd_set_depth_write_enable{};
  PFN_vkCmdSetDepthCompareOp cmd_set_depth_compare_op{};
};
VkEntryPoints g_vk;

auto HasExtension(const std::vector<VkExtensionProperties>& exts,
                  const char* name) -> bool {
  for (auto& e : exts) {
    if (strcmp(e.extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

auto DeviceExtensions(VkPhysicalDevice device)
    -> std::vector<VkExtensionProperties> {
  uint32_t count{};
  vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
  std::vector<VkExtensionProperties> exts(count);
  vkEnumerateDeviceExtensionProperties(device, nullptr, &count, exts.data());
  return exts;
}

/// Device extensions that stand in for 1.3 core features on older
/// devices; dynamic rendering needs the last two before 1.2.
const char* const kPre13Extensions[] = {
    VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
    VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
    VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
    VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
    VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME};

/// Whether a device has the features we need, either way. Fills in
/// whether it should use 1.3 core for them.
auto DeviceHasFeatures(VkPhysicalDevice device, uint32_t api_version,
                       bool allow_core13, bool* core13) -> bool {
  *core13 = allow_core13 && api_version >= VK_API_VERSION_1_3;
  if (*core13) {
    VkPhysicalDeviceVulkan13Features f13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f13;
    vkGetPhysicalDeviceFeatures2(device, &f2);
    return f13.dynamicRendering && f13.synchronization2;
  }
  auto exts = DeviceExtensions(device);
  int needed = api_version >= VK_API_VERSION_1_2 ? 3 : 5;
  for (int i = 0; i < needed; i++) {
    if (!HasExtension(exts, kPre13Extensions[i])) {
      return false;
    }
  }
  VkPhysicalDeviceDynamicRenderingFeaturesKHR dr{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
  VkPhysicalDeviceSynchronization2FeaturesKHR s2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
  VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
  dr.pNext = &s2;
  s2.pNext = &eds;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = &dr;
  vkGetPhysicalDeviceFeatures2(device, &f2);
  return dr.dynamicRendering && s2.synchronization2 && eds.extendedDynamicState;
}
}  // namespace

// ---------------------------------------------------------------------------
// Helpers.

auto VkResultName(VkResult r) -> const char* {
  switch (r) {
    case VK_SUCCESS:
      return "VK_SUCCESS";
    case VK_NOT_READY:
      return "VK_NOT_READY";
    case VK_TIMEOUT:
      return "VK_TIMEOUT";
    case VK_INCOMPLETE:
      return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR:
      return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
      return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
      return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED:
      return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST:
      return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_LAYER_NOT_PRESENT:
      return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT:
      return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT:
      return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER:
      return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_OUT_OF_DATE_KHR:
      return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_SURFACE_LOST_KHR:
      return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_OUT_OF_POOL_MEMORY:
      return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_FRAGMENTED_POOL:
      return "VK_ERROR_FRAGMENTED_POOL";
    default:
      return "VK_ERROR_(other)";
  }
}

static VKAPI_ATTR VkBool32 VKAPI_CALL
DebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
              VkDebugUtilsMessageTypeFlagsEXT types,
              const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
  LogLevel level = LogLevel::kInfo;
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    level = LogLevel::kError;
  } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    level = LogLevel::kWarning;
  }
  g_core->logging->Log(LogName::kBaGraphics, level,
                       std::string("Vulkan: ") + data->pMessage);
  return VK_FALSE;
}

/// The stages and accesses that use an image in a given layout, for
/// barriers. Only fragment shaders sample images, but for textures the
/// reflection trace reads too (see TextureReadStages_).
static void LayoutUse(VkImageLayout layout, VkPipelineStageFlags2* stages,
                      VkAccessFlags2* access) {
  switch (layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
      *stages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
      *access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
                | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
      return;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
      *stages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
      *access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      return;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
      *stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
      *access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
      return;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
      *stages = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
      *access = VK_ACCESS_2_TRANSFER_READ_BIT;
      return;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
      *stages = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
      *access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
      return;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
      // Presentation waits on a semaphore, not on this barrier.
      *stages = VK_PIPELINE_STAGE_2_NONE;
      *access = VK_ACCESS_2_NONE;
      return;
    default:
      *stages = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
      *access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
      return;
  }
}

/// A layout change for part of an image, waiting only on the work that
/// used it in the old layout. The new layout's use can take in more
/// stages (with the same accesses).
static auto LayoutBarrier(VkImage image, const VkImageSubresourceRange& range,
                          VkImageLayout from, VkImageLayout to,
                          VkPipelineStageFlags2 more_stages = 0)
    -> VkImageMemoryBarrier2 {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  LayoutUse(to, &b.dstStageMask, &b.dstAccessMask);
  b.dstStageMask |= more_stages;
  if (from == VK_IMAGE_LAYOUT_UNDEFINED) {
    // Nothing to wait for or flush, but chain through the stages that
    // come next so the transition still follows any semaphore wait
    // (an acquired swapchain image) on those stages.
    b.srcStageMask = b.dstStageMask;
    b.srcAccessMask = VK_ACCESS_2_NONE;
  } else {
    LayoutUse(from, &b.srcStageMask, &b.srcAccessMask);
  }
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = range;
  return b;
}

static void RecordBarriers(VkCommandBuffer cmd, const VkImageMemoryBarrier2* b,
                           uint32_t count) {
  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.imageMemoryBarrierCount = count;
  dep.pImageMemoryBarriers = b;
  g_vk.cmd_pipeline_barrier2(cmd, &dep);
}

static void ImageBarrier(VkCommandBuffer cmd, VkImage image,
                         const VkImageSubresourceRange& range,
                         VkImageLayout from, VkImageLayout to,
                         VkPipelineStageFlags2 more_stages = 0) {
  VkImageMemoryBarrier2 b = LayoutBarrier(image, range, from, to, more_stages);
  RecordBarriers(cmd, &b, 1);
}

/// The Vulkan format for a compressed texture format, or UNDEFINED.
static auto CompressedFormatVK(TextureFormat f) -> VkFormat {
  switch (f) {
    case TextureFormat::kDXT1:
      return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case TextureFormat::kDXT5:
      return VK_FORMAT_BC3_UNORM_BLOCK;
    case TextureFormat::kBC7:
      return VK_FORMAT_BC7_UNORM_BLOCK;
    case TextureFormat::kETC1:
    case TextureFormat::kETC2_RGB:
      return VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
    case TextureFormat::kETC2_RGBA:
      return VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
    case TextureFormat::kASTC_4x4:
      return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    case TextureFormat::kASTC_5x4:
      return VK_FORMAT_ASTC_5x4_UNORM_BLOCK;
    case TextureFormat::kASTC_5x5:
      return VK_FORMAT_ASTC_5x5_UNORM_BLOCK;
    case TextureFormat::kASTC_6x5:
      return VK_FORMAT_ASTC_6x5_UNORM_BLOCK;
    case TextureFormat::kASTC_6x6:
      return VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
    case TextureFormat::kASTC_8x5:
      return VK_FORMAT_ASTC_8x5_UNORM_BLOCK;
    case TextureFormat::kASTC_8x6:
      return VK_FORMAT_ASTC_8x6_UNORM_BLOCK;
    case TextureFormat::kASTC_8x8:
      return VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
    case TextureFormat::kASTC_10x5:
      return VK_FORMAT_ASTC_10x5_UNORM_BLOCK;
    case TextureFormat::kASTC_10x6:
      return VK_FORMAT_ASTC_10x6_UNORM_BLOCK;
    case TextureFormat::kASTC_10x8:
      return VK_FORMAT_ASTC_10x8_UNORM_BLOCK;
    case TextureFormat::kASTC_10x10:
      return VK_FORMAT_ASTC_10x10_UNORM_BLOCK;
    case TextureFormat::kASTC_12x10:
      return VK_FORMAT_ASTC_12x10_UNORM_BLOCK;
    case TextureFormat::kASTC_12x12:
      return VK_FORMAT_ASTC_12x12_UNORM_BLOCK;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

/// Expand one of our uncompressed formats to RGBA8. Returns empty if
/// the format isn't one of those.
static auto ExpandToRGBA8(TextureFormat f, const uint8_t* src, int w, int h)
    -> std::vector<uint8_t> {
  size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
  std::vector<uint8_t> out;
  switch (f) {
    case TextureFormat::kRGBA_8888:
      out.assign(src, src + count * 4);
      break;
    case TextureFormat::kRGB_888:
      out.resize(count * 4);
      for (size_t i = 0; i < count; i++) {
        out[i * 4] = src[i * 3];
        out[i * 4 + 1] = src[i * 3 + 1];
        out[i * 4 + 2] = src[i * 3 + 2];
        out[i * 4 + 3] = 255;
      }
      break;
    case TextureFormat::kRGBA_4444: {
      // Same packing as GL_UNSIGNED_SHORT_4_4_4_4: R in the top bits.
      out.resize(count * 4);
      auto* s = reinterpret_cast<const uint16_t*>(src);
      for (size_t i = 0; i < count; i++) {
        uint16_t v = s[i];
        out[i * 4] = static_cast<uint8_t>(((v >> 12) & 0xF) * 17);
        out[i * 4 + 1] = static_cast<uint8_t>(((v >> 8) & 0xF) * 17);
        out[i * 4 + 2] = static_cast<uint8_t>(((v >> 4) & 0xF) * 17);
        out[i * 4 + 3] = static_cast<uint8_t>((v & 0xF) * 17);
      }
      break;
    }
    case TextureFormat::kRGB_565: {
      out.resize(count * 4);
      auto* s = reinterpret_cast<const uint16_t*>(src);
      for (size_t i = 0; i < count; i++) {
        uint16_t v = s[i];
        out[i * 4] = static_cast<uint8_t>(((v >> 11) & 0x1F) * 255 / 31);
        out[i * 4 + 1] = static_cast<uint8_t>(((v >> 5) & 0x3F) * 255 / 63);
        out[i * 4 + 2] = static_cast<uint8_t>((v & 0x1F) * 255 / 31);
        out[i * 4 + 3] = 255;
      }
      break;
    }
    default:
      break;
  }
  return out;
}

// ---------------------------------------------------------------------------
// Nested types.

struct RendererVK::RenderViewDataVK : public RenderViewRendererData {
  explicit RenderViewDataVK(RendererVK* renderer) : renderer(renderer) {}
  ~RenderViewDataVK() override {
    renderer->FreeTextureSetDeferred(vignette_set);
    renderer->DestroyImageDeferred(&vignette);
  }
  RendererVK* renderer;
  /// Subtracted from objects' color, by screen position.
  ImageVK vignette;
  VkDescriptorSet vignette_set{};
  /// The colors it was made for.
  Vector3f vignette_outer{-1.0f, -1.0f, -1.0f};
  Vector3f vignette_inner{-1.0f, -1.0f, -1.0f};
  /// Progressively blurrier copies of the camera buffer (High quality
  /// and up), and what they were made for.
  std::vector<Object::Ref<RenderTarget>> blur_buffers;
  float blur_for_width{};
  float blur_for_height{};
  int blur_for_count{};
};

class RendererVK::RenderTargetVK : public RenderTarget {
 public:
  // Screen target.
  explicit RenderTargetVK(RendererVK* renderer)
      : RenderTarget(Type::kScreen), renderer_(renderer) {
    depth_ = true;
    OnScreenSizeChange();
  }

  // Offscreen target.
  RenderTargetVK(RendererVK* renderer, int width, int height,
                 bool linear_interp, bool depth, bool depth_texture, bool alpha,
                 VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT)
      : RenderTarget(Type::kFramebuffer), renderer_(renderer) {
    physical_width_ = static_cast<float>(width);
    physical_height_ = static_cast<float>(height);
    depth_ = depth;
    if (samples != VK_SAMPLE_COUNT_1_BIT) {
      InitMultisampled_(width, height, samples);
      return;
    }
    color_ = renderer->CreateImage(
        static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1,
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT);
    // Portability devices (MoltenVK) may lack view swizzles; there,
    // sampled alpha can stay below 1 (captures force it either way).
    if (!alpha && !renderer->portability_subset_) {
      // Translucent draws leave alpha below 1 in an RGBA image, where
      // GL's RGB targets always read 1; sample through a view that does
      // the same.
      color_.opaque_view = renderer->CreateView(
          color_.image, color_.format, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, true);
    }
    if (depth) {
      depth_image_ = renderer->CreateImage(
          static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1,
          renderer->depth_format_,
          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
              | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
              | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    if (depth && depth_texture) {
      depth_set_ = renderer->AllocateTextureSet(
          depth_image_.view,
          renderer->GetSampler(TextureWrapping::kClamp, TextureWrapping::kClamp,
                               false, false));
    }
    // Keep offscreen color (and depth that gets sampled) readable
    // whenever we're not drawing to it (see RendererVK::MakeReadable_),
    // starting now.
    VkCommandBuffer cmd = renderer->UploadCommands();
    renderer->Transition(cmd, &color_,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (depth_) {
      renderer->Transition(
          cmd, &depth_image_,
          depth_set_ != VK_NULL_HANDLE
              ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
              : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    set_ = renderer->AllocateTextureSet(
        color_.opaque_view != VK_NULL_HANDLE ? color_.opaque_view : color_.view,
        renderer->GetSampler(TextureWrapping::kClamp, TextureWrapping::kClamp,
                             false, linear_interp));
    renderer->stats_counts()->target_pixels +=
        static_cast<int64_t>(width) * height;
  }

  ~RenderTargetVK() override {
    if (type_ == Type::kFramebuffer) {
      renderer_->stats_counts()->target_pixels -=
          static_cast<int64_t>(physical_width_) * physical_height_;
      if (set_ != VK_NULL_HANDLE) {
        renderer_->FreeTextureSetDeferred(set_);
      }
      if (depth_set_ != VK_NULL_HANDLE) {
        renderer_->FreeTextureSetDeferred(depth_set_);
      }
      renderer_->DestroyImageDeferred(&color_);
      if (depth_) {
        renderer_->DestroyImageDeferred(&depth_image_);
      }
    }
  }

  void DrawBegin(bool clear, float clear_r, float clear_g, float clear_b,
                 float clear_a, bool clear_depth) override {
    assert(g_base->app_adapter->InGraphicsContext());
    float rgba[4]{clear_r, clear_g, clear_b, clear_a};
    if (!content_rect_is_full()) {
      // Areas outside the content region get kept black.
      clear = true;
      rgba[0] = rgba[1] = rgba[2] = 0.0f;
      rgba[3] = 1.0f;
    }
    renderer_->BeginRendering_(this, true, clear, rgba, depth_ && clear_depth);
  }

  auto is_screen() const -> bool { return type_ == Type::kScreen; }

  /// The color image we draw into right now, or nullptr if there is
  /// none (a screen target with no swapchain image this frame).
  auto color_image() -> ImageVK* {
    if (is_screen()) {
      if (!renderer_->have_swapchain_image_) {
        return nullptr;
      }
      return &renderer_->swapchain_images_[renderer_->swapchain_image_index_];
    }
    return &color_;
  }

  auto depth_image() -> ImageVK* {
    if (!depth_) {
      return nullptr;
    }
    if (is_screen()) {
      return &renderer_->depth_image_;
    }
    return &depth_image_;
  }

  /// For sampling color; null for multisampled targets.
  auto set() const -> VkDescriptorSet { return set_; }
  auto samples() const -> VkSampleCountFlagBits {
    return is_screen() ? VK_SAMPLE_COUNT_1_BIT : color_.samples;
  }
  /// For sampling depth; null unless asked for.
  auto depth_set() const -> VkDescriptorSet { return depth_set_; }
  /// Whether the last pass on this target dropped its depth instead of
  /// storing it (nothing samples it).
  bool depth_discarded{};

 private:
  /// Multisampled color (and depth): drawn into, then resolved into a
  /// single-sample target (see RendererVK::ResolveMultisampled_), so
  /// attachment use only, staying in attachment layouts.
  void InitMultisampled_(int width, int height, VkSampleCountFlagBits samples) {
    auto w = static_cast<uint32_t>(width);
    auto h = static_cast<uint32_t>(height);
    color_ = renderer_->CreateImage(w, h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT, 1, samples);
    VkCommandBuffer cmd = renderer_->UploadCommands();
    renderer_->Transition(cmd, &color_,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (depth_) {
      // Ray traced reflections read single samples of the camera's depth.
      VkImageUsageFlags usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      if (renderer_->reflections_supported_
          && (renderer_->reflect_depth_sample_counts_ & samples)) {
        usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
      }
      depth_image_ =
          renderer_->CreateImage(w, h, 1, renderer_->depth_format_, usage,
                                 VK_IMAGE_ASPECT_DEPTH_BIT, 1, samples);
      renderer_->Transition(cmd, &depth_image_,
                            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    renderer_->stats_counts()->target_pixels +=
        static_cast<int64_t>(width) * height;
  }

  RendererVK* renderer_{};
  ImageVK color_;
  ImageVK depth_image_;
  VkDescriptorSet set_{};
  VkDescriptorSet depth_set_{};
};

class RendererVK::TextureDataVK : public TextureAssetRendererData {
 public:
  TextureDataVK(const TextureAsset& texture, RendererVK* renderer)
      : texture_(&texture),
        renderer_(renderer),
        render_view_id_(texture.render_view_id()),
        reflect_type_(ReflectionTypeForName_(texture.file_name())) {}

  ~TextureDataVK() override {
    if (slot_ != 0) {
      renderer_->FreeTextureSlotDeferred_(slot_, cube_);
    }
    if (set_ != VK_NULL_HANDLE) {
      renderer_->FreeTextureSetDeferred(set_);
    }
    if (image_.image != VK_NULL_HANDLE) {
      renderer_->DestroyImageDeferred(&image_);
    }
  }

  void Load() override {
    assert(g_base->app_adapter->InGraphicsContext());
    if (render_view_id_ != 0) {
      return;
    }
    // Cube maps have six faces (layers), in Vulkan's layer order, which
    // is also GL's face order.
    bool cube = texture_->texture_type() == TextureType::kCubeMap;
    uint32_t layers = cube ? 6 : 1;
    const TextureAssetPreloadData& pd = texture_->preload_datas()[0];
    int base = pd.base_level;
    if (pd.buffers[base] == nullptr) {
      return;
    }
    auto width = static_cast<uint32_t>(pd.widths[base]);
    auto height = static_cast<uint32_t>(pd.heights[base]);
    TextureFormat format = pd.formats[base];
    uint32_t full_chain =
        static_cast<uint32_t>(std::floor(std::log2(std::max(width, height))))
        + 1;

    // Gather what we're uploading for each layer: either an uncompressed
    // base level we generate mips from, or the compressed levels we were
    // handed.
    VkFormat vk_format = CompressedFormatVK(format);
    bool generate_mips = vk_format == VK_FORMAT_UNDEFINED;
    // RGBA8 sources that carry their own chain (asset-package textures,
    // whose mips get built gamma-correct and halo-free on the recipe
    // side) upload every level, as GL does.
    bool rgba8_chain = generate_mips && format == TextureFormat::kRGBA_8888
                       && base + 1 < kMaxTextureLevels
                       && pd.buffers[base + 1] != nullptr;
    if (rgba8_chain) {
      generate_mips = false;
      vk_format = VK_FORMAT_R8G8B8A8_UNORM;
    }
    if (!generate_mips && !rgba8_chain
        && !renderer_->SupportsCompressed(format)) {
      BA_LOG_ONCE(LogName::kBaGraphics, LogLevel::kWarning,
                  "RendererVK: got a compressed texture format this device"
                  " can't sample ("
                      + std::to_string(static_cast<int>(format)) + ").");
      return;
    }
    std::vector<std::vector<std::pair<const uint8_t*, size_t>>> levels(layers);
    std::vector<std::vector<uint8_t>> expanded(layers);
    uint32_t mips = generate_mips ? full_chain : UINT32_MAX;
    for (uint32_t layer = 0; layer < layers; layer++) {
      const TextureAssetPreloadData& lpd = texture_->preload_datas()[layer];
      int lbase = lpd.base_level;
      if (lpd.buffers[lbase] == nullptr || lpd.formats[lbase] != format
          || lpd.widths[lbase] != pd.widths[base]
          || lpd.heights[lbase] != pd.heights[base]) {
        BA_LOG_ONCE(LogName::kBaGraphics, LogLevel::kWarning,
                    "RendererVK: cube map faces don't match ("
                        + texture_->GetName() + ").");
        return;
      }
      if (generate_mips) {
        expanded[layer] = ExpandToRGBA8(format, lpd.buffers[lbase],
                                        lpd.widths[lbase], lpd.heights[lbase]);
        if (expanded[layer].empty()) {
          BA_LOG_ONCE(LogName::kBaGraphics, LogLevel::kWarning,
                      "RendererVK: unhandled texture format "
                          + std::to_string(static_cast<int>(format)) + ".");
          return;
        }
        levels[layer].emplace_back(expanded[layer].data(),
                                   expanded[layer].size());
      } else {
        for (int src = lbase;
             src < kMaxTextureLevels && lpd.buffers[src] != nullptr
             && lpd.formats[src] == format && levels[layer].size() < full_chain;
             src++) {
          // Stop at a level that isn't the next size down.
          auto level = static_cast<uint32_t>(levels[layer].size());
          if (static_cast<uint32_t>(lpd.widths[src])
                  != std::max(1u, width >> level)
              || static_cast<uint32_t>(lpd.heights[src])
                     != std::max(1u, height >> level)) {
            break;
          }
          size_t size = rgba8_chain
                            ? static_cast<size_t>(lpd.widths[src])
                                  * static_cast<size_t>(lpd.heights[src]) * 4
                            : lpd.sizes[src];
          levels[layer].emplace_back(lpd.buffers[src], size);
        }
        mips = std::min(mips, static_cast<uint32_t>(levels[layer].size()));
      }
    }
    if (generate_mips) {
      vk_format = VK_FORMAT_R8G8B8A8_UNORM;
    }

    VkImageUsageFlags usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (generate_mips) {
      usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    image_ = renderer_->CreateImage(width, height, mips, vk_format, usage,
                                    VK_IMAGE_ASPECT_COLOR_BIT, layers);

    // Stage all levels of all layers in one buffer, each 16-byte aligned.
    uint32_t upload_mips = generate_mips ? 1 : mips;
    std::vector<VkBufferImageCopy> copies;
    std::vector<std::pair<const uint8_t*, size_t>> sources;
    VkDeviceSize total{};
    for (uint32_t layer = 0; layer < layers; layer++) {
      for (uint32_t i = 0; i < upload_mips; i++) {
        total = (total + 15) & ~static_cast<VkDeviceSize>(15);
        VkBufferImageCopy c{};
        c.bufferOffset = total;
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, layer, 1};
        c.imageExtent = {std::max(1u, width >> i), std::max(1u, height >> i),
                         1};
        copies.push_back(c);
        sources.push_back(levels[layer][i]);
        total += levels[layer][i].second;
      }
    }
    BufferVK staging = renderer_->CreateBuffer(
        total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, nullptr);
    for (size_t i = 0; i < copies.size(); i++) {
      memcpy(static_cast<uint8_t*>(staging.mapped) + copies[i].bufferOffset,
             sources[i].first, sources[i].second);
    }
    vmaFlushAllocation(renderer_->allocator(), staging.allocation, 0,
                       VK_WHOLE_SIZE);

    VkCommandBuffer cmd = renderer_->UploadCommands();
    renderer_->Transition(cmd, &image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, staging.buffer, image_.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<uint32_t>(copies.size()), copies.data());
    if (generate_mips && mips > 1) {
      GenerateMips_(cmd, width, height, mips);
    } else {
      renderer_->Transition(cmd, &image_,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            renderer_->TextureReadStages_());
    }
    // Freed once the frame these uploads go out with is done.
    renderer_->DestroyBufferDeferred(&staging);

    bool quality_mips =
        g_base->graphics_server->quality() >= GraphicsQuality::kMedium;
    // Cube maps clamp at face edges, as GL's do.
    VkSampler sampler =
        renderer_->GetSampler(cube ? TextureWrapping::kClamp : pd.wrap_h,
                              cube ? TextureWrapping::kClamp : pd.wrap_v,
                              mips > 1, quality_mips || mips > 1);
    set_ = renderer_->AllocateTextureSet(image_.view, sampler);
    // And a slot for rays that hit it (see ray_hit_data_vk.cc).
    cube_ = cube;
    if (slot_ == 0) {
      slot_ =
          renderer_->AllocateTextureSlot_(image_.view, sampler, cube, &slot_);
    }
  }

  auto render_view_id() const -> int { return render_view_id_; }
  auto set() const -> VkDescriptorSet { return set_; }
  /// The bindless slot (cube map slot for cube maps); 0 for none.
  auto slot() const -> uint32_t { return slot_; }
  auto cube() const -> bool { return cube_; }
  /// See ReflectionTypeOf_.
  auto reflect_type() const -> uint8_t { return reflect_type_; }

 private:
  // Downsample level 0 into the rest of the chain. Leaves the whole
  // image readable by shaders.
  void GenerateMips_(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                     uint32_t mips) {
    auto barrier = [&](uint32_t level, VkImageLayout from, VkImageLayout to) {
      ImageBarrier(cmd, image_.image,
                   {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, image_.layers},
                   from, to,
                   to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                       ? renderer_->TextureReadStages_()
                       : 0);
    };
    for (uint32_t i = 1; i < mips; i++) {
      barrier(i - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      VkImageBlit blit{};
      // All layers (cube faces) at once.
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0,
                             image_.layers};
      blit.srcOffsets[1] = {
          static_cast<int32_t>(std::max(1u, width >> (i - 1))),
          static_cast<int32_t>(std::max(1u, height >> (i - 1))), 1};
      blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, image_.layers};
      blit.dstOffsets[1] = {static_cast<int32_t>(std::max(1u, width >> i)),
                            static_cast<int32_t>(std::max(1u, height >> i)), 1};
      vkCmdBlitImage(cmd, image_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     image_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                     &blit, VK_FILTER_LINEAR);
      barrier(i - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    barrier(mips - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

  const TextureAsset* texture_{};
  RendererVK* renderer_{};
  int render_view_id_{};
  ImageVK image_;
  VkDescriptorSet set_{};
  uint32_t slot_{};
  bool cube_{};
  uint8_t reflect_type_{};
};

class RendererVK::MeshAssetDataVK : public MeshAssetRendererData {
 public:
  MeshAssetDataVK(const MeshAsset& mesh, RendererVK* renderer)
      : renderer_(renderer) {
    const auto& verts = mesh.vertices();
    if (verts.empty()) {
      return;
    }
    vertex_count_ = static_cast<uint32_t>(verts.size());
    std::copy_n(verts[0].position, 3, lo_);
    std::copy_n(verts[0].position, 3, hi_);
    for (const auto& v : verts) {
      for (int a = 0; a < 3; a++) {
        lo_[a] = std::min(lo_[a], v.position[a]);
        hi_[a] = std::max(hi_[a], v.position[a]);
      }
    }
    vertices_ = renderer->CreateMeshBuffer_(verts.size() * sizeof(verts[0]),
                                            sizeof(verts[0]), verts.data());
    switch (mesh.GetIndexSize()) {
      case 1:
        // Vulkan wants an extension for 8 bit indices; widen them.
        SetIndices_(std::vector<uint16_t>(mesh.indices8().begin(),
                                          mesh.indices8().end()));
        break;
      case 2:
        SetIndices_(mesh.indices16());
        break;
      case 4:
        SetIndices_(mesh.indices32());
        break;
      default:
        throw Exception();
    }
  }

  ~MeshAssetDataVK() override {
    renderer_->DestroyRayMesh_(&ray_);
    renderer_->DestroyBufferDeferred(&vertices_);
    renderer_->DestroyBufferDeferred(&indices_);
  }

  void Draw() {
    if (count_ > 0) {
      renderer_->DrawMesh_(VertexLayout::kObjectFull, &vertices_, nullptr,
                           &indices_, index_type_, count_, false);
      if (renderer_->RayDrawPending_()) {
        RayGeometryVK geometry;
        geometry.positions = &vertices_;
        geometry.stride = sizeof(VertexObjectFull);
        geometry.vertex_count = vertex_count_;
        geometry.indices = &indices_;
        geometry.index_type = index_type_;
        geometry.index_count = count_;
        std::copy_n(lo_, 3, geometry.lo);
        std::copy_n(hi_, 3, geometry.hi);
        // Model data never changes.
        geometry.version = 1;
        geometry.uvs = &vertices_;
        geometry.uv_stride = sizeof(VertexObjectFull);
        geometry.uv_offset = offsetof(VertexObjectFull, uv);
        geometry.normal_offset = offsetof(VertexObjectFull, normal);
        geometry.has_uvs = true;
        geometry.has_normals = true;
        renderer_->AddRayInstance_(&ray_, geometry);
      }
    }
  }

 private:
  template <typename T>
  void SetIndices_(const std::vector<T>& indices) {
    count_ = static_cast<uint32_t>(indices.size());
    index_type_ = sizeof(T) == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    // (Shaders read 16-bit ones a word at a time, so those start on a
    // whole word too.)
    indices_ = renderer_->CreateMeshBuffer_(indices.size() * sizeof(T), 4,
                                            indices.data());
  }

  RendererVK* renderer_{};
  BufferVK vertices_;
  BufferVK indices_;
  float lo_[3]{};
  float hi_[3]{};
  uint32_t count_{};
  uint32_t vertex_count_{};
  VkIndexType index_type_{VK_INDEX_TYPE_UINT16};
  RayMeshVK ray_;
};

class RendererVK::MeshDataVK : public MeshRendererData {
 public:
  MeshDataVK(RendererVK* renderer, VertexLayout layout)
      : renderer_(renderer), layout_(layout) {}

  ~MeshDataVK() override {
    renderer_->DestroyRayMesh_(&ray_);
    renderer_->DestroyDynamicBuffer_(&vertex_buffers_[0]);
    renderer_->DestroyDynamicBuffer_(&vertex_buffers_[1]);
    renderer_->DestroyDynamicBuffer_(&index_buffer_);
  }

  template <typename T>
  void SetVertexData(int slot, MeshBuffer<T>* data) {
    assert(slot == 0 || slot == 1);
    if (data->state == vertex_states_[slot]) {
      return;
    }
    vertex_states_[slot] = data->state;
    vertex_counts_[slot] = static_cast<uint32_t>(data->elements.size());
    data_version_++;
    renderer_->UpdateDynamicBuffer_(
        &vertex_buffers_[slot], data->elements.data(),
        data->elements.size() * sizeof(T), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
  }

  template <typename T>
  void SetIndexData(MeshBuffer<T>* data) {
    if (data->state == index_state_) {
      return;
    }
    index_state_ = data->state;
    index_count_ = static_cast<uint32_t>(data->elements.size());
    data_version_++;
    index_type_ = sizeof(T) == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    renderer_->UpdateDynamicBuffer_(&index_buffer_, data->elements.data(),
                                    data->elements.size() * sizeof(T),
                                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
  }

  void SetIndexDrawCount(uint32_t count) { draw_count_ = count; }

  void Draw(bool lines) {
    if (index_buffer_.buffer() == nullptr
        || vertex_buffers_[0].buffer() == nullptr) {
      return;
    }
    bool split = layout_ == VertexLayout::kSimpleSplit
                 || layout_ == VertexLayout::kObjectSplit;
    if (split && vertex_buffers_[1].buffer() == nullptr) {
      return;
    }
    renderer_->MarkDynamicBufferUsed_(&vertex_buffers_[0]);
    renderer_->MarkDynamicBufferUsed_(&index_buffer_);
    if (split) {
      renderer_->MarkDynamicBufferUsed_(&vertex_buffers_[1]);
    }
    uint32_t count = draw_count_ != 0 ? draw_count_ : index_count_;
    renderer_->DrawMesh_(layout_, vertex_buffers_[0].buffer(),
                         split ? vertex_buffers_[1].buffer() : nullptr,
                         index_buffer_.buffer(), index_type_, count, lines);
    if (renderer_->RayDrawPending_()) {
      int slot = split ? 1 : 0;
      RayGeometryVK geometry;
      geometry.positions = vertex_buffers_[slot].buffer();
      geometry.stride = PositionStride_();
      geometry.vertex_count = vertex_counts_[slot];
      geometry.indices = index_buffer_.buffer();
      geometry.index_type = index_type_;
      geometry.index_count = count;
      geometry.version = (data_version_ << 32) | count;
      FillAttributes_(&geometry);
      renderer_->AddRayInstance_(&ray_, geometry);
    }
  }

 private:
  RendererVK* renderer_{};
  VertexLayout layout_{};
  DynamicBufferVK vertex_buffers_[2];
  DynamicBufferVK index_buffer_;
  uint32_t vertex_states_[2]{};
  uint32_t index_state_{};
  uint32_t index_count_{};
  uint32_t draw_count_{};
  VkIndexType index_type_{VK_INDEX_TYPE_UINT16};
  uint32_t vertex_counts_[2]{};
  /// Bumped whenever vertex or index data changes.
  uint64_t data_version_{};
  RayMeshVK ray_;

  /// Where hit shading finds this layout's uvs and normals.
  void FillAttributes_(RayGeometryVK* g) {
    switch (layout_) {
      case VertexLayout::kObjectFull:
        g->uvs = g->positions;
        g->uv_stride = sizeof(VertexObjectFull);
        g->uv_offset = offsetof(VertexObjectFull, uv);
        g->normal_offset = offsetof(VertexObjectFull, normal);
        g->has_uvs = g->has_normals = true;
        break;
      case VertexLayout::kSimpleFull:
        g->uvs = g->positions;
        g->uv_stride = sizeof(VertexSimpleFull);
        g->uv_offset = offsetof(VertexSimpleFull, uv);
        g->has_uvs = true;
        break;
      case VertexLayout::kDualTextureFull:
        g->uvs = g->positions;
        g->uv_stride = sizeof(VertexDualTextureFull);
        g->uv_offset = offsetof(VertexDualTextureFull, uv);
        g->has_uvs = true;
        break;
      case VertexLayout::kSimpleSplit:
        g->uvs = vertex_buffers_[0].buffer();
        g->uv_stride = sizeof(VertexSimpleSplitStatic);
        g->uv_offset = offsetof(VertexSimpleSplitStatic, uv);
        g->has_uvs = true;
        break;
      case VertexLayout::kObjectSplit:
        // Static uvs in buffer 0, dynamic positions and normals in 1.
        g->uvs = vertex_buffers_[0].buffer();
        g->uv_stride = sizeof(VertexObjectSplitStatic);
        g->uv_offset = offsetof(VertexObjectSplitStatic, uv);
        g->normal_offset = offsetof(VertexObjectSplitDynamic, normal);
        g->has_uvs = g->has_normals = true;
        break;
      default:
        break;
    }
  }

  /// Bytes between positions (float3 at the start of each vertex) in
  /// the buffer that has them; 0 for layouts objects never use.
  auto PositionStride_() const -> VkDeviceSize {
    switch (layout_) {
      case VertexLayout::kObjectFull:
        return sizeof(VertexObjectFull);
      case VertexLayout::kSimpleFull:
        return sizeof(VertexSimpleFull);
      case VertexLayout::kDualTextureFull:
        return sizeof(VertexDualTextureFull);
      case VertexLayout::kSimpleSplit:
        return sizeof(VertexSimpleSplitDynamic);
      case VertexLayout::kObjectSplit:
        return sizeof(VertexObjectSplitDynamic);
      default:
        return 0;
    }
  }
};

// ---------------------------------------------------------------------------
// Setup and teardown.

RendererVK::RendererVK(SurfaceProvider surface_provider) {
  assert(g_base->app_adapter->InGraphicsContext());
  CreateInstance_(surface_provider);
  surface_ = surface_provider.create_surface(instance_);
  if (surface_ == VK_NULL_HANDLE) {
    FatalError("Unable to create a Vulkan surface for the window.");
  }
  PickPhysicalDevice_(surface_provider.device_name);
  CreateDevice_();
#if BA_ENABLE_AUTOMATION
  // Captures read the backing target, which GraphicsServer::ApplySettings
  // guarantees by capping the pixel scale a hair under 1. Its first call
  // comes before we exist, so start capped too.
  if (g_base->automation != nullptr) {
    set_pixel_scale(0.999f);
  }
#endif
  CreateAllocator_();
  CreateFrameResources_();
  CreatePipelineObjects_();
  CreateDefaultTextures_();
  if (ray_tracing_) {
    CreateHitDataResources_();
  }
  ReportTextureCompressionTypes_();
  CreateMainViewData();
}

RendererVK::~RendererVK() {
  assert(g_base->app_adapter->InGraphicsContext());
  if (device_ != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(device_);
  }
  ReleaseViewData();
  screen_mesh_.reset();
  RunDeferredDeletes_(true);
  if (ray_tracing_) {
    DestroyReflectionResources_();
    DestroySurfaceResources_();
    DestroyBounceResources_();
    DestroyRayResources_();
    DestroyHistoryResources_();
    DestroyLightResources_();
    DestroyHitDataResources_();
  }
  for (auto& i : pipelines_) {
    vkDestroyPipeline(device_, i.second, nullptr);
  }
  for (auto& i : samplers_) {
    vkDestroySampler(device_, i.second, nullptr);
  }
  DestroyImageNow(&white_image_);
  DestroyImageNow(&neutral_mask_image_);
  DestroyImageNow(&white_cube_image_);
  DestroySwapchain_();
  for (auto pool : descriptor_pools_) {
    vkDestroyDescriptorPool(device_, pool, nullptr);
  }
  vkDestroyShaderModule(device_, simple_vert_, nullptr);
  vkDestroyShaderModule(device_, simple_frag_, nullptr);
  vkDestroyShaderModule(device_, object_vert_, nullptr);
  vkDestroyShaderModule(device_, object_frag_, nullptr);
  vkDestroyShaderModule(device_, object_history_frag_, nullptr);
  vkDestroyShaderModule(device_, object_reflect_frag_, nullptr);
  vkDestroyShaderModule(device_, object_history_reflect_frag_, nullptr);
  vkDestroyShaderModule(device_, simple_reflect_frag_, nullptr);
  vkDestroyShaderModule(device_, colorize_reflect_frag_, nullptr);
  for (int i = 0; i < 2; i++) {
    vkDestroyShaderModule(device_, object_bounce_frags_[0][i], nullptr);
    vkDestroyShaderModule(device_, object_bounce_frags_[1][i], nullptr);
    vkDestroyShaderModule(device_, simple_bounce_frags_[i], nullptr);
    vkDestroyShaderModule(device_, colorize_bounce_frags_[i], nullptr);
  }
  vkDestroyShaderModule(device_, reflect_combine_vert_, nullptr);
  vkDestroyShaderModule(device_, bounce_combine_vert_, nullptr);
  vkDestroyShaderModule(device_, bounce_combine_frag_, nullptr);
  vkDestroyShaderModule(device_, bounce_combine_ms_frag_, nullptr);
  vkDestroyShaderModule(device_, reflect_combine_frag_, nullptr);
  vkDestroyShaderModule(device_, colorize_frag_, nullptr);
  vkDestroyShaderModule(device_, fx_vert_, nullptr);
  vkDestroyShaderModule(device_, fx_frag_, nullptr);
  vkDestroyShaderModule(device_, layered_frag_, nullptr);
  vkDestroyShaderModule(device_, sprite_vert_, nullptr);
  vkDestroyShaderModule(device_, sprite_frag_, nullptr);
  vkDestroyShaderModule(device_, smoke_vert_, nullptr);
  vkDestroyShaderModule(device_, smoke_frag_, nullptr);
  vkDestroyShaderModule(device_, blur_vert_, nullptr);
  vkDestroyShaderModule(device_, blur_frag_, nullptr);
  vkDestroyShaderModule(device_, blur_quad_frag_, nullptr);
  vkDestroyShaderModule(device_, post_process_vert_, nullptr);
  vkDestroyShaderModule(device_, post_process_frag_, nullptr);
  vkDestroyShaderModule(device_, shield_vert_, nullptr);
  vkDestroyShaderModule(device_, shield_frag_, nullptr);
  vkDestroyPipelineLayout(device_, pipeline_layout_, nullptr);
  vkDestroyDescriptorSetLayout(device_, texture_set_layout_, nullptr);
  vkDestroyDescriptorSetLayout(device_, frame_set_layout_, nullptr);
  vkDestroyDescriptorPool(device_, frame_pool_, nullptr);
  if (timestamp_pool_ != VK_NULL_HANDLE) {
    vkDestroyQueryPool(device_, timestamp_pool_, nullptr);
  }
  for (auto& f : frames_) {
    DestroyBufferNow(&f.uniforms);
    vkDestroyFence(device_, f.fence, nullptr);
    vkDestroySemaphore(device_, f.image_available, nullptr);
    vkDestroyCommandPool(device_, f.pool, nullptr);
  }
  vkDestroyCommandPool(device_, command_pool_, nullptr);
  for (auto& b : mesh_blocks_) {
    vmaClearVirtualBlock(b.block);
    vmaDestroyVirtualBlock(b.block);
    DestroyBufferNow(&b.buffer);
  }
  vmaDestroyAllocator(allocator_);
  vkDestroyDevice(device_, nullptr);
  vkDestroySurfaceKHR(instance_, surface_, nullptr);
  if (debug_messenger_ != VK_NULL_HANDLE) {
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroy) {
      destroy(instance_, debug_messenger_, nullptr);
    }
  }
  vkDestroyInstance(instance_, nullptr);
}

auto RendererVK::CanRun(PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                        std::string* why) -> bool {
  std::string missing;
  if (!LoadVulkanLoaderFunctions(get_instance_proc_addr, &missing)) {
    *why = "no usable loader (missing " + missing + ")";
    return false;
  }
  uint32_t count{};
  vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
  std::vector<VkExtensionProperties> props(count);
  vkEnumerateInstanceExtensionProperties(nullptr, &count, props.data());
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  info.pApplicationInfo = &app;
  // (See CreateInstance_.)
  const char* portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
  if (HasExtension(props, portability)) {
    info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = &portability;
  }
  VkInstance instance{};
  VkResult result = vkCreateInstance(&info, nullptr, &instance);
  if (result != VK_SUCCESS) {
    *why = "vkCreateInstance failed (" + std::to_string(result) + ")";
    return false;
  }
  bool usable{};
  // Without surface extensions their functions are missing; only the
  // device queries matter here.
  LoadVulkanInstanceFunctions(instance, &missing);
  if (vkDestroyInstance == nullptr || vkEnumeratePhysicalDevices == nullptr
      || vkGetPhysicalDeviceProperties == nullptr
      || vkEnumerateDeviceExtensionProperties == nullptr) {
    *why = "the loader lacks device queries";
  } else if (vkGetPhysicalDeviceFeatures2 == nullptr) {
    *why = "the loader is older than Vulkan 1.1";
  } else {
    *why = "no device with Vulkan 1.1 and the features we need";
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());
    for (auto device : devices) {
      VkPhysicalDeviceProperties dprops;
      vkGetPhysicalDeviceProperties(device, &dprops);
      bool core13{};
      if (dprops.apiVersion >= VK_API_VERSION_1_1
          && HasExtension(DeviceExtensions(device),
                          VK_KHR_SWAPCHAIN_EXTENSION_NAME)
          && DeviceHasFeatures(device, dprops.apiVersion, true, &core13)) {
        usable = true;
      }
    }
  }
  if (vkDestroyInstance != nullptr) {
    vkDestroyInstance(instance, nullptr);
  }
  return usable;
}

void RendererVK::CreateInstance_(const SurfaceProvider& provider) {
  std::string missing;
  if (!LoadVulkanLoaderFunctions(provider.get_instance_proc_addr, &missing)) {
    FatalError("No usable Vulkan loader (missing " + missing
               + "). Install your GPU's Vulkan driver, or run without"
                 " BA_RENDERER=vulkan to use OpenGL.");
  }
  // Validation defaults to on in debug builds (if the layer is
  // installed); BA_VULKAN_VALIDATION=0/1 overrides.
  validation_enabled_ = g_buildconfig.debug_build();
  if (auto env = g_core->platform->GetEnv("BA_VULKAN_VALIDATION")) {
    validation_enabled_ = (*env == "1");
  }
  const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";
  if (validation_enabled_) {
    uint32_t count{};
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    bool found{};
    for (auto& l : layers) {
      if (strcmp(l.layerName, kValidationLayer) == 0) {
        found = true;
      }
    }
    if (!found) {
      g_core->logging->Log(
          LogName::kBaGraphics, LogLevel::kWarning,
          "Vulkan validation requested but the layer isn't installed.");
      validation_enabled_ = false;
    }
  }

  // A 1.0 loader (very old Android) lacks vkEnumerateInstanceVersion;
  // we need 1.1 for features2 and friends.
  uint32_t instance_version = VK_API_VERSION_1_0;
  auto enumerate_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
      vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
  if (enumerate_version) {
    enumerate_version(&instance_version);
  }
  if (instance_version < VK_API_VERSION_1_1) {
    FatalError("The Vulkan renderer needs Vulkan 1.1 or newer.");
  }

  std::vector<const char*> extensions;
  for (auto& e : provider.instance_extensions) {
    extensions.push_back(e.c_str());
  }
  auto add_extension = [&extensions](const char* name) {
    for (auto* e : extensions) {
      if (strcmp(e, name) == 0) {
        return;
      }
    }
    extensions.push_back(name);
  };
  uint32_t count{};
  vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
  std::vector<VkExtensionProperties> props(count);
  vkEnumerateInstanceExtensionProperties(nullptr, &count, props.data());
  debug_utils_enabled_ = HasExtension(props, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  if (debug_utils_enabled_) {
    add_extension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  }
  // MoltenVK only shows up to apps that say they can handle a
  // portability (not fully conformant) implementation.
  bool portability =
      HasExtension(props, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
  if (portability) {
    add_extension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
  }

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "BallisticaKit";
  app.pEngineName = "Ballistica";
  // The newest version we use; devices may be older (1.1 loaders and
  // up accept this).
  app.apiVersion = VK_API_VERSION_1_3;

  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  if (portability) {
    info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
  }
  info.pApplicationInfo = &app;
  info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
  info.ppEnabledExtensionNames = extensions.data();
  if (validation_enabled_) {
    info.enabledLayerCount = 1;
    info.ppEnabledLayerNames = &kValidationLayer;
  }
  VkResult r = vkCreateInstance(&info, nullptr, &instance_);
  if (r != VK_SUCCESS) {
    FatalError(std::string("Unable to create a Vulkan instance: ")
               + VkResultName(r) + ".");
  }
  if (!LoadVulkanInstanceFunctions(instance_, &missing)) {
    FatalError("The Vulkan loader lacks " + missing + ".");
  }

  if (debug_utils_enabled_ && validation_enabled_) {
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
    if (create) {
      VkDebugUtilsMessengerCreateInfoEXT d{
          VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
      d.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
                          | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
      d.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
                      | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
                      | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
      d.pfnUserCallback = DebugCallback;
      create(instance_, &d, nullptr, &debug_messenger_);
    }
  }
}

void RendererVK::PickPhysicalDevice_(const std::string& preferred) {
  uint32_t count{};
  vkEnumeratePhysicalDevices(instance_, &count, nullptr);
  std::vector<VkPhysicalDevice> devices(count);
  vkEnumeratePhysicalDevices(instance_, &count, devices.data());

  // BA_VULKAN_DEVICE=<index> picks a device outright; otherwise the
  // preferred one wins if usable.
  int forced = -1;
  if (auto env = g_core->platform->GetEnv("BA_VULKAN_DEVICE")) {
    forced = static_cast<int>(strtol(env->c_str(), nullptr, 10));
  }
  // BA_VULKAN_CORE13=0 uses the extensions even on 1.3 devices, to test
  // the path 1.1 and 1.2 devices take.
  bool allow_core13 = true;
  if (auto env = g_core->platform->GetEnv("BA_VULKAN_CORE13")) {
    allow_core13 = (*env != "0");
  }

  int best_score = -1;
  for (uint32_t i = 0; i < count; i++) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(devices[i], &props);
    if (props.apiVersion < VK_API_VERSION_1_1
        || !HasExtension(DeviceExtensions(devices[i]),
                         VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
      continue;
    }
    // Need a queue that does graphics and presents to our surface.
    uint32_t qcount{};
    vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qcount, nullptr);
    std::vector<VkQueueFamilyProperties> qprops(qcount);
    vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qcount,
                                             qprops.data());
    int family = -1;
    for (uint32_t q = 0; q < qcount; q++) {
      VkBool32 present{};
      vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], q, surface_, &present);
      if ((qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
        family = static_cast<int>(q);
        break;
      }
    }
    if (family < 0) {
      continue;
    }
    bool core13{};
    if (!DeviceHasFeatures(devices[i], props.apiVersion, allow_core13,
                           &core13)) {
      continue;
    }
    // Our push constants and texture sets. Every desktop GPU has these;
    // the spec minimums are 128 bytes and 4 sets.
    if (props.limits.maxPushConstantsSize < sizeof(PushConstants)
        || props.limits.maxBoundDescriptorSets < kSlotCount + 1) {
      continue;
    }
    device_names_.emplace_back(props.deviceName);
    int score = 1;
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
      score = 3;
    } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
      score = 2;
    }
    if (!preferred.empty() && preferred == props.deviceName) {
      score = 50;
    }
    if (static_cast<int>(i) == forced) {
      score = 100;
    }
    if (score > best_score) {
      best_score = score;
      physical_device_ = devices[i];
      queue_family_ = static_cast<uint32_t>(family);
      core13_ = core13;
    }
  }
  if (physical_device_ == VK_NULL_HANDLE) {
    FatalError(
        "No Vulkan device found that supports dynamic rendering and "
        "synchronization2 (Vulkan 1.3 or extensions) and can present to the "
        "window.");
  }
  vkGetPhysicalDeviceProperties(physical_device_, &device_props_);
  g_core->logging->Log(
      LogName::kBaGraphics, LogLevel::kInfo,
      std::string("Vulkan renderer using ") + device_props_.deviceName
          + " (Vulkan "
          + std::to_string(VK_API_VERSION_MAJOR(device_props_.apiVersion)) + "."
          + std::to_string(VK_API_VERSION_MINOR(device_props_.apiVersion))
          + (core13_ ? "" : ", with 1.3 features as extensions") + ").");
}

void RendererVK::CreateDevice_() {
  VkPhysicalDeviceFeatures supported;
  vkGetPhysicalDeviceFeatures(physical_device_, &supported);
  supports_anisotropy_ = supported.samplerAnisotropy;
  supports_bc_ = supported.textureCompressionBC;
  supports_etc2_ = supported.textureCompressionETC2;
  supports_astc_ = supported.textureCompressionASTC_LDR;
  max_anisotropy_ = device_props_.limits.maxSamplerAnisotropy;

  VkPhysicalDeviceFeatures enabled{};
  enabled.samplerAnisotropy = supported.samplerAnisotropy;
  // Ray tracing history needs its attachment's own write mask.
  supports_independent_blend_ = supported.independentBlend;
  enabled.independentBlend = supported.independentBlend;
  // Sharing the blur's texture reads between pixels takes quad operations
  // in fragment shaders. Only for GPUs with memory of their own: on an
  // integrated one, where memory traffic (which stays the same) is what
  // the blur waits for, it measured 10% slower.
  VkPhysicalDeviceSubgroupProperties subgroup{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
  VkPhysicalDeviceProperties2 props2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props2.pNext = &subgroup;
  vkGetPhysicalDeviceProperties2(physical_device_, &props2);
  blur_quads_ =
      device_props_.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
      && (subgroup.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT)
      && (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT);
  // For color bleeding (see WantRayTracing_).
  enabled.shaderStorageImageExtendedFormats =
      supported.shaderStorageImageExtendedFormats;
  enabled.textureCompressionBC = supported.textureCompressionBC;
  enabled.textureCompressionETC2 = supported.textureCompressionETC2;
  enabled.textureCompressionASTC_LDR = supported.textureCompressionASTC_LDR;

  std::vector<const char*> extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkPhysicalDeviceVulkan13Features f13{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  f13.dynamicRendering = VK_TRUE;
  f13.synchronization2 = VK_TRUE;
  VkPhysicalDeviceDynamicRenderingFeaturesKHR dr{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
  VkPhysicalDeviceSynchronization2FeaturesKHR s2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
  VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
  void* features = &f13;
  uint32_t api = device_props_.apiVersion;
  if (!core13_) {
    dr.dynamicRendering = VK_TRUE;
    s2.synchronization2 = VK_TRUE;
    eds.extendedDynamicState = VK_TRUE;
    dr.pNext = &s2;
    s2.pNext = &eds;
    features = &dr;
    int count = api >= VK_API_VERSION_1_2 ? 3 : 5;
    extensions.insert(extensions.end(), kPre13Extensions,
                      kPre13Extensions + count);
  }
  // A portability implementation must have its subset extension turned
  // on. Nothing we draw needs what it leaves out (triangle fans, image
  // view swizzles, and so on).
  auto device_exts = DeviceExtensions(physical_device_);
  portability_subset_ = HasExtension(device_exts, "VK_KHR_portability_subset");
  if (portability_subset_) {
    extensions.push_back("VK_KHR_portability_subset");
  }
  // Optional ray tracing: its features hang off the 1.3 chain.
  VkPhysicalDeviceRayQueryFeaturesKHR rq{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR as{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceVulkan12Features f12{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtp{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
  ray_tracing_ = WantRayTracing_(&extensions);
  if (ray_tracing_) {
    rq.rayQuery = VK_TRUE;
    as.accelerationStructure = VK_TRUE;
    f12.bufferDeviceAddress = VK_TRUE;
    f13.pNext = &f12;
    f12.pNext = &as;
    as.pNext = &rq;
    // Reflections (WantRayTracing_ checked for all of these): ray tracing
    // pipelines, and hit data's bindless texture arrays
    // (ray_hit_data_vk.cc), indexed per ray, mostly empty, and written
    // while frames in flight read other slots.
    if (reflections_supported_) {
      f12.runtimeDescriptorArray = VK_TRUE;
      f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
      f12.descriptorBindingPartiallyBound = VK_TRUE;
      f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
      f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
      rtp.rayTracingPipeline = VK_TRUE;
      rtp.rayTracingPipelineTraceRaysIndirect = VK_TRUE;
      rq.pNext = &rtp;
    }
  }
  device_api_version_ = VK_MAKE_API_VERSION(
      0, 1, std::min(VK_API_VERSION_MINOR(api), core13_ ? 3u : 2u), 0);

  float priority = 1.0f;
  VkDeviceQueueCreateInfo qinfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qinfo.queueFamilyIndex = queue_family_;
  qinfo.queueCount = 1;
  qinfo.pQueuePriorities = &priority;

  VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  info.pNext = features;
  info.queueCreateInfoCount = 1;
  info.pQueueCreateInfos = &qinfo;
  info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
  info.ppEnabledExtensionNames = extensions.data();
  info.pEnabledFeatures = &enabled;
  BA_VK_CHECK(vkCreateDevice(physical_device_, &info, nullptr, &device_));
  LoadVulkanDeviceFunctions(device_);
  vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
  LoadEntryPoints_();

  // Pick a depth format. Depth-only ones, since all our views and
  // barriers cover the depth aspect alone.
  for (VkFormat f : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32,
                     VK_FORMAT_D16_UNORM}) {
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(physical_device_, f, &props);
    // The camera buffer's depth gets sampled at High quality and up.
    VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
                                  | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((props.optimalTilingFeatures & needed) == needed) {
      depth_format_ = f;
      break;
    }
  }
  if (depth_format_ == VK_FORMAT_UNDEFINED) {
    FatalError("No usable Vulkan depth format.");
  }
  FindMSAASampleCounts_();
}

void RendererVK::FindMSAASampleCounts_() {
  // Counts the device allows for both of the camera MSAA target's
  // attachments, in our formats.
  VkSampleCountFlags counts =
      device_props_.limits.framebufferColorSampleCounts
      & device_props_.limits.framebufferDepthSampleCounts;
  auto format_counts = [this](VkFormat format, VkImageUsageFlags usage) {
    VkImageFormatProperties props{};
    if (vkGetPhysicalDeviceImageFormatProperties(
            physical_device_, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            usage, 0, &props)
        != VK_SUCCESS) {
      return VkSampleCountFlags{VK_SAMPLE_COUNT_1_BIT};
    }
    return props.sampleCounts;
  };
  counts &= format_counts(VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
  counts &=
      format_counts(depth_format_, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
  // Ray tracing history goes alongside when it can (else it's off).
  history_sample_counts_ =
      device_props_.limits.framebufferColorSampleCounts
      & format_counts(kHistoryFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
  // Ray traced reflections' targets get drawn and then sampled, as does
  // the camera target's depth (see ray_reflections_vk.cc).
  VkImageUsageFlags reflect_usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  reflect_sample_counts_ =
      device_props_.limits.framebufferColorSampleCounts
      & device_props_.limits.sampledImageColorSampleCounts
      & format_counts(kReflectWeightFormat, reflect_usage)
      & format_counts(kReflectSurfaceFormat, reflect_usage);
  reflect_depth_sample_counts_ =
      device_props_.limits.sampledImageDepthSampleCounts
      & format_counts(depth_format_, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                         | VK_IMAGE_USAGE_SAMPLED_BIT);
  msaa_sample_counts_.clear();
  for (int s = 2; s <= 64; s *= 2) {
    if (counts & static_cast<VkSampleCountFlags>(s)) {
      msaa_sample_counts_.push_back(s);
    }
  }
}

void RendererVK::LoadEntryPoints_() {
  auto load = [this](auto* fn, const char* core, const char* ext) {
    auto p = vkGetDeviceProcAddr(device_, core13_ ? core : ext);
    if (p == nullptr) {
      FatalError(std::string("Vulkan entry point missing: ")
                 + (core13_ ? core : ext));
    }
    *fn = reinterpret_cast<std::remove_pointer_t<decltype(fn)>>(p);
  };
  load(&g_vk.cmd_begin_rendering, "vkCmdBeginRendering",
       "vkCmdBeginRenderingKHR");
  load(&g_vk.cmd_end_rendering, "vkCmdEndRendering", "vkCmdEndRenderingKHR");
  load(&g_vk.cmd_pipeline_barrier2, "vkCmdPipelineBarrier2",
       "vkCmdPipelineBarrier2KHR");
  load(&g_vk.cmd_write_timestamp2, "vkCmdWriteTimestamp2",
       "vkCmdWriteTimestamp2KHR");
  load(&g_vk.queue_submit2, "vkQueueSubmit2", "vkQueueSubmit2KHR");
  load(&g_vk.cmd_set_cull_mode, "vkCmdSetCullMode", "vkCmdSetCullModeEXT");
  load(&g_vk.cmd_set_front_face, "vkCmdSetFrontFace", "vkCmdSetFrontFaceEXT");
  load(&g_vk.cmd_set_depth_test_enable, "vkCmdSetDepthTestEnable",
       "vkCmdSetDepthTestEnableEXT");
  load(&g_vk.cmd_set_depth_write_enable, "vkCmdSetDepthWriteEnable",
       "vkCmdSetDepthWriteEnableEXT");
  load(&g_vk.cmd_set_depth_compare_op, "vkCmdSetDepthCompareOp",
       "vkCmdSetDepthCompareOpEXT");
}

void RendererVK::CreateAllocator_() {
  VmaAllocatorCreateInfo info{};
  info.physicalDevice = physical_device_;
  info.device = device_;
  info.instance = instance_;
  info.vulkanApiVersion = device_api_version_;
  VmaVulkanFunctions functions{};
  functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
  functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
  info.pVulkanFunctions = &functions;
  if (ray_tracing_) {
    info.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
  }
  BA_VK_CHECK(vmaCreateAllocator(&info, &allocator_));
}

void RendererVK::CreateFrameResources_() {
  VkCommandPoolCreateInfo pinfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pinfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
  pinfo.queueFamilyIndex = queue_family_;
  BA_VK_CHECK(vkCreateCommandPool(device_, &pinfo, nullptr, &command_pool_));

  for (auto& f : frames_) {
    VkCommandPoolCreateInfo fpinfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    fpinfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    fpinfo.queueFamilyIndex = queue_family_;
    BA_VK_CHECK(vkCreateCommandPool(device_, &fpinfo, nullptr, &f.pool));
    VkCommandBufferAllocateInfo ainfo{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ainfo.commandPool = f.pool;
    ainfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ainfo.commandBufferCount = 1;
    BA_VK_CHECK(vkAllocateCommandBuffers(device_, &ainfo, &f.cmd));
    BA_VK_CHECK(vkAllocateCommandBuffers(device_, &ainfo, &f.upload_cmd));
    VkFenceCreateInfo finfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    finfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    BA_VK_CHECK(vkCreateFence(device_, &finfo, nullptr, &f.fence));
    VkSemaphoreCreateInfo sinfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    BA_VK_CHECK(
        vkCreateSemaphore(device_, &sinfo, nullptr, &f.image_available));
  }

  // GPU frame timing for BA_RENDER_PROFILE, if the queue can do it.
  uint32_t family_count{};
  vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &family_count,
                                           nullptr);
  std::vector<VkQueueFamilyProperties> families(family_count);
  vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &family_count,
                                           families.data());
  timestamp_valid_bits_ = families[queue_family_].timestampValidBits;
  if (g_core->platform->GetEnv("BA_RENDER_PROFILE")) {
    SetGPUProfile(true);
  }
}

void RendererVK::SetGPUProfile(bool on) {
  gpu_profile_ = on;
  // Frames still in flight were timed for an earlier window.
  for (auto& frame : frames_) {
    frame.timed = frame.upload_timed = false;
  }
  gpu_pass_ns_.clear();
  gpu_pass_frames_ = 0;
  // The pool is made the first time it's wanted and kept after that.
  if (on && timestamp_pool_ == VK_NULL_HANDLE && timestamp_valid_bits_ > 0
      && device_props_.limits.timestampPeriod > 0.0f) {
    timestamp_mask_ = timestamp_valid_bits_ >= 64
                          ? ~uint64_t{0}
                          : (uint64_t{1} << timestamp_valid_bits_) - 1;
    VkQueryPoolCreateInfo qinfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qinfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qinfo.queryCount = kGPUQueriesPerSlot * kFramesInFlight;
    BA_VK_CHECK(vkCreateQueryPool(device_, &qinfo, nullptr, &timestamp_pool_));
  }
}

auto RendererVK::DebugViewFromEnv_() -> int {
  auto env = g_core->platform->GetEnv("BA_VULKAN_RT_DEBUG");
  if (!env) {
    return 0;
  }
  return *env == "history"       ? 1
         : *env == "light"       ? 2
         : *env == "lights"      ? 3
         : *env == "reflections" ? kDebugViewReflections
         : *env == "bounce"      ? kDebugViewBounce
                                 : 0;
}

void RendererVK::SetDebugView(int view) { debug_view_ = view; }

void RendererVK::SetLook(const RenderLook& look) {
  assert(g_base->app_adapter->InGraphicsContext());
  bool sun = look.sun_height != look_.sun_height
             || (look.sun_height && look.sun_direction != look_.sun_direction);
  bool blur = look.blur != look_.blur;
  look_ = look;
  // Drop history that holds the old look, or it would fade out over the
  // next frames. (Both flags: this frame may have begun already.) The
  // reflections' has what rays hit, sun shadows included, but not how
  // strongly it shows, so shininess leaves it alone. The other has shadows
  // and occlusion, whose one frame count per pixel means they go together.
  if (sun || blur) {
    reflect_wrote_ = reflect_history_valid_ = false;
  }
  if (sun) {
    bounce_wrote_ = bounce_history_valid_ = false;
  }
  if (sun && (ray_features_ & kObjectRayShadows) != 0) {
    history_wrote_ = history_valid_ = false;
  }
}

void RendererVK::ReadGPUTimestamps_(FrameResources* frame) {
  auto base = static_cast<uint32_t>(frame - frames_) * kGPUQueriesPerSlot;
  uint64_t stamps[kMaxGPUMarks]{};
  // The frame's fence has signaled, so the results are there.
  auto read = [&](uint32_t first, uint32_t count) {
    return vkGetQueryPoolResults(device_, timestamp_pool_, first, count,
                                 count * sizeof(stamps[0]), stamps,
                                 sizeof(stamps[0]), VK_QUERY_RESULT_64_BIT)
           == VK_SUCCESS;
  };
  if (frame->upload_timed) {
    frame->upload_timed = false;
    if (read(base + kMaxGPUMarks, 2)) {
      AddGPUPassTime_("uploads", stamps[0], stamps[1]);
    }
  }
  if (!frame->timed) {
    return;
  }
  frame->timed = false;
  auto count = static_cast<uint32_t>(frame->gpu_marks.size());
  if (count < 2 || !read(base, count)) {
    return;
  }
  for (uint32_t i = 0; i + 1 < count; i++) {
    AddGPUPassTime_(frame->gpu_marks[i], stamps[i], stamps[i + 1]);
  }
  gpu_pass_frames_++;
  uint64_t ticks = (stamps[count - 1] - stamps[0]) & timestamp_mask_;
  stats()->gpu_ns += static_cast<int64_t>(
      static_cast<double>(ticks) * device_props_.limits.timestampPeriod);
  stats()->gpu_frames++;
}

void RendererVK::GPUMark_(const char* name) {
  FrameResources& frame = frames_[frame_slot_];
  // (The last one is kept for the frame's end.)
  if (cmd_ == VK_NULL_HANDLE || !frame.timed
      || frame.gpu_marks.size() + 1 >= kMaxGPUMarks) {
    return;
  }
  // Another piece of the same pass.
  if (!frame.gpu_marks.empty() && strcmp(frame.gpu_marks.back(), name) == 0) {
    return;
  }
  g_vk.cmd_write_timestamp2(
      cmd_, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, timestamp_pool_,
      static_cast<uint32_t>(frame_slot_) * kGPUQueriesPerSlot
          + static_cast<uint32_t>(frame.gpu_marks.size()));
  frame.gpu_marks.push_back(name);
}

auto RendererVK::GPUPassName_(const RenderTargetVK* target) const -> const
    char* {
  auto* view = static_cast<const RenderViewDataVK*>(view_data());
  if (view->light_render_target.get() == target) {
    return "light";
  }
  if (view->light_shadow_render_target.get() == target) {
    return "shadow";
  }
  if (view->camera_render_target.get() == target
      || view->camera_msaa_render_target.get() == target) {
    return "world";
  }
  for (auto& buffer : view->blur_buffers) {
    if (buffer.get() == target) {
      return "blur";
    }
  }
  return view == main_view_data() ? "screen" : "texture view";
}

void RendererVK::AddGPUPassTime_(const char* name, uint64_t begin,
                                 uint64_t end) {
  auto ns = static_cast<int64_t>(
      static_cast<double>((end - begin) & timestamp_mask_)
      * device_props_.limits.timestampPeriod);
  for (auto& entry : gpu_pass_ns_) {
    if (entry.first == name) {
      entry.second += ns;
      return;
    }
  }
  gpu_pass_ns_.emplace_back(name, ns);
}

auto RendererVK::TakeGPUPassTimes() -> std::string {
  std::string out;
  for (auto& entry : gpu_pass_ns_) {
    char text[96];
    snprintf(text, sizeof(text), "%s%s %.1f", out.empty() ? "" : ", ",
             entry.first.c_str(),
             1.0e-3 * static_cast<double>(entry.second)
                 / std::max(1, gpu_pass_frames_));
    out += text;
  }
  gpu_pass_ns_.clear();
  gpu_pass_frames_ = 0;
  return out;
}

void RendererVK::CreatePipelineObjects_() {
  VkDescriptorSetLayoutBinding binding{};
  binding.binding = 0;
  binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  binding.descriptorCount = 1;
  binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  VkDescriptorSetLayoutCreateInfo linfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  linfo.bindingCount = 1;
  linfo.pBindings = &binding;
  BA_VK_CHECK(vkCreateDescriptorSetLayout(device_, &linfo, nullptr,
                                          &texture_set_layout_));

  // Per-frame uniforms: one buffer per frame in flight, with a block
  // written each time the values change, picked by dynamic offset.
  // With ray tracing, also last frame's history and this frame's motion
  // matrices (see ray_history_vk.cc), and its lights (ray_lights_vk.cc).
  VkDescriptorSetLayoutBinding ubindings[4]{};
  ubindings[0].binding = 0;
  ubindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  ubindings[0].descriptorCount = 1;
  ubindings[0].stageFlags =
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  ubindings[1].binding = 1;
  ubindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  ubindings[1].descriptorCount = 1;
  ubindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  ubindings[2].binding = 2;
  ubindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  ubindings[2].descriptorCount = 1;
  ubindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  ubindings[3] = ubindings[2];
  ubindings[3].binding = 3;
  linfo.bindingCount = ray_tracing_ ? 4 : 1;
  linfo.pBindings = ubindings;
  BA_VK_CHECK(vkCreateDescriptorSetLayout(device_, &linfo, nullptr,
                                          &frame_set_layout_));
  VkDescriptorPoolSize psizes[3] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kFramesInFlight},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFramesInFlight},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * kFramesInFlight}};
  VkDescriptorPoolCreateInfo poolinfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolinfo.maxSets = kFramesInFlight;
  poolinfo.poolSizeCount = std::min(linfo.bindingCount, 3u);
  poolinfo.pPoolSizes = psizes;
  BA_VK_CHECK(
      vkCreateDescriptorPool(device_, &poolinfo, nullptr, &frame_pool_));
  VkDeviceSize align = std::max<VkDeviceSize>(
      1, device_props_.limits.minUniformBufferOffsetAlignment);
  uniform_stride_ = (sizeof(FrameUniforms) + align - 1) / align * align;
  for (auto& f : frames_) {
    f.uniforms = CreateBuffer(kFrameUniformBytes,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, nullptr);
    VkDescriptorSetAllocateInfo ainfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ainfo.descriptorPool = frame_pool_;
    ainfo.descriptorSetCount = 1;
    ainfo.pSetLayouts = &frame_set_layout_;
    BA_VK_CHECK(vkAllocateDescriptorSets(device_, &ainfo, &f.uniform_set));
    VkDescriptorBufferInfo binfo{f.uniforms.buffer, 0, sizeof(FrameUniforms)};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = f.uniform_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    write.pBufferInfo = &binfo;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  }

  VkPushConstantRange range{};
  range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  range.size = sizeof(PushConstants);
  // One single-texture set per texture slot, so any texture's own set
  // can go in any slot, then the per-frame uniforms.
  // With ray tracing on, the scene's acceleration structure after those.
  VkDescriptorSetLayout set_layouts[kRaySet + 1];
  std::fill(std::begin(set_layouts), std::end(set_layouts),
            texture_set_layout_);
  set_layouts[kFrameSet] = frame_set_layout_;
  if (ray_tracing_) {
    CreateRayResources_();
    CreateHistoryResources_();
    CreateLightResources_();
    set_layouts[kRaySet] = ray_set_layout_;
  }
  VkPipelineLayoutCreateInfo pinfo{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pinfo.setLayoutCount = ray_tracing_ ? kRaySet + 1 : kFrameSet + 1;
  pinfo.pSetLayouts = set_layouts;
  pinfo.pushConstantRangeCount = 1;
  pinfo.pPushConstantRanges = &range;
  BA_VK_CHECK(
      vkCreatePipelineLayout(device_, &pinfo, nullptr, &pipeline_layout_));

  auto make_module = [this](const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = size;
    info.pCode = code;
    VkShaderModule m{};
    BA_VK_CHECK(vkCreateShaderModule(device_, &info, nullptr, &m));
    return m;
  };
  simple_vert_ = make_module(kVkShaderSimpleVert, sizeof(kVkShaderSimpleVert));
  simple_frag_ = make_module(kVkShaderSimpleFrag, sizeof(kVkShaderSimpleFrag));
  if (ray_tracing_) {
    // Builds with ray queries (SPIR-V 1.4 and up), for 1.3 devices only.
    object_vert_ =
        make_module(kVkShaderObjectRtVert, sizeof(kVkShaderObjectRtVert));
    object_frag_ =
        make_module(kVkShaderObjectRtFrag, sizeof(kVkShaderObjectRtFrag));
    object_history_frag_ = make_module(kVkShaderObjectRtHistoryFrag,
                                       sizeof(kVkShaderObjectRtHistoryFrag));
    if (reflections_supported_) {
      // Ray traced reflections (see ray_reflections_vk.cc).
      object_reflect_frag_ = make_module(kVkShaderObjectRtReflectFrag,
                                         sizeof(kVkShaderObjectRtReflectFrag));
      object_history_reflect_frag_ =
          make_module(kVkShaderObjectRtHistoryReflectFrag,
                      sizeof(kVkShaderObjectRtHistoryReflectFrag));
      simple_reflect_frag_ = make_module(kVkShaderSimpleReflectFrag,
                                         sizeof(kVkShaderSimpleReflectFrag));
      colorize_reflect_frag_ = make_module(
          kVkShaderColorizeReflectFrag, sizeof(kVkShaderColorizeReflectFrag));
      if (bounce_supported_) {
        bounce_combine_vert_ = make_module(kVkShaderBounceCombineVert,
                                           sizeof(kVkShaderBounceCombineVert));
        bounce_combine_frag_ = make_module(kVkShaderBounceCombineFrag,
                                           sizeof(kVkShaderBounceCombineFrag));
        bounce_combine_ms_frag_ = make_module(
            kVkShaderBounceMsCombineFrag, sizeof(kVkShaderBounceMsCombineFrag));
        object_bounce_frags_[0][0] = make_module(
            kVkShaderObjectRtBounceFrag, sizeof(kVkShaderObjectRtBounceFrag));
        object_bounce_frags_[0][1] =
            make_module(kVkShaderObjectRtReflectBounceFrag,
                        sizeof(kVkShaderObjectRtReflectBounceFrag));
        object_bounce_frags_[1][0] =
            make_module(kVkShaderObjectRtHistoryBounceFrag,
                        sizeof(kVkShaderObjectRtHistoryBounceFrag));
        object_bounce_frags_[1][1] =
            make_module(kVkShaderObjectRtHistoryReflectBounceFrag,
                        sizeof(kVkShaderObjectRtHistoryReflectBounceFrag));
        simple_bounce_frags_[0] = make_module(
            kVkShaderSimpleBounceFrag, sizeof(kVkShaderSimpleBounceFrag));
        simple_bounce_frags_[1] =
            make_module(kVkShaderSimpleReflectBounceFrag,
                        sizeof(kVkShaderSimpleReflectBounceFrag));
        colorize_bounce_frags_[0] = make_module(
            kVkShaderColorizeBounceFrag, sizeof(kVkShaderColorizeBounceFrag));
        colorize_bounce_frags_[1] =
            make_module(kVkShaderColorizeReflectBounceFrag,
                        sizeof(kVkShaderColorizeReflectBounceFrag));
      }
      reflect_combine_vert_ = make_module(kVkShaderReflectCombineVert,
                                          sizeof(kVkShaderReflectCombineVert));
      reflect_combine_frag_ = make_module(kVkShaderReflectCombineFrag,
                                          sizeof(kVkShaderReflectCombineFrag));
    }
  } else {
    object_vert_ =
        make_module(kVkShaderObjectVert, sizeof(kVkShaderObjectVert));
    object_frag_ =
        make_module(kVkShaderObjectFrag, sizeof(kVkShaderObjectFrag));
  }
  colorize_frag_ =
      make_module(kVkShaderColorizeFrag, sizeof(kVkShaderColorizeFrag));
  fx_vert_ = make_module(kVkShaderFxVert, sizeof(kVkShaderFxVert));
  fx_frag_ = make_module(kVkShaderFxFrag, sizeof(kVkShaderFxFrag));
  layered_frag_ =
      make_module(kVkShaderLayeredFrag, sizeof(kVkShaderLayeredFrag));
  sprite_vert_ = make_module(kVkShaderSpriteVert, sizeof(kVkShaderSpriteVert));
  sprite_frag_ = make_module(kVkShaderSpriteFrag, sizeof(kVkShaderSpriteFrag));
  smoke_vert_ = make_module(kVkShaderSmokeVert, sizeof(kVkShaderSmokeVert));
  smoke_frag_ = make_module(kVkShaderSmokeFrag, sizeof(kVkShaderSmokeFrag));
  blur_vert_ = make_module(kVkShaderBlurVert, sizeof(kVkShaderBlurVert));
  blur_frag_ = make_module(kVkShaderBlurFrag, sizeof(kVkShaderBlurFrag));
  if (blur_quads_) {
    blur_quad_frag_ =
        make_module(kVkShaderBlurQuadFrag, sizeof(kVkShaderBlurQuadFrag));
  }
  post_process_vert_ =
      make_module(kVkShaderPostProcessVert, sizeof(kVkShaderPostProcessVert));
  post_process_frag_ =
      make_module(kVkShaderPostProcessFrag, sizeof(kVkShaderPostProcessFrag));
  shield_vert_ = make_module(kVkShaderShieldVert, sizeof(kVkShaderShieldVert));
  shield_frag_ = make_module(kVkShaderShieldFrag, sizeof(kVkShaderShieldFrag));
}

auto RendererVK::CreateRGBA8Image(uint32_t width, uint32_t height,
                                  const uint8_t* rgba, uint32_t layers)
    -> ImageVK {
  ImageVK image =
      CreateImage(width, height, 1, VK_FORMAT_R8G8B8A8_UNORM,
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  VK_IMAGE_ASPECT_COLOR_BIT, layers);
  // A multi-layer copy reads the layers one after another.
  size_t layer_bytes = static_cast<size_t>(width) * height * 4;
  std::vector<uint8_t> pixels(layer_bytes * layers);
  for (uint32_t i = 0; i < layers; i++) {
    memcpy(pixels.data() + i * layer_bytes, rgba, layer_bytes);
  }
  BufferVK staging = CreateBuffer(
      pixels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, pixels.data());
  VkCommandBuffer cmd = UploadCommands();
  Transition(cmd, &image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  VkBufferImageCopy c{};
  c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  c.imageSubresource.layerCount = layers;
  c.imageExtent = {width, height, 1};
  vkCmdCopyBufferToImage(cmd, staging.buffer, image.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
  Transition(cmd, &image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             TextureReadStages_());
  DestroyBufferDeferred(&staging);
  return image;
}

void RendererVK::CreateDefaultTextures_() {
  uint8_t white[4]{255, 255, 255, 255};
  white_image_ = CreateRGBA8Image(1, 1, white);
  VkSampler sampler = GetSampler(TextureWrapping::kRepeat,
                                 TextureWrapping::kRepeat, false, false);
  white_set_ = AllocateTextureSet(white_image_.view, sampler);
  uint8_t red[4]{255, 0, 0, 255};
  neutral_mask_image_ = CreateRGBA8Image(1, 1, red);
  neutral_mask_set_ = AllocateTextureSet(neutral_mask_image_.view, sampler);
  white_cube_image_ = CreateRGBA8Image(1, 1, white, 6);
  white_cube_set_ = AllocateTextureSet(white_cube_image_.view, sampler);
}

void RendererVK::ReportTextureCompressionTypes_() {
  std::list<TextureCompressionType> types;
  std::string names;
  if (supports_bc_) {
    types.push_back(TextureCompressionType::kS3TC);
    types.push_back(TextureCompressionType::kBPTC);
    names += " s3tc bptc";
  }
  if (supports_etc2_) {
    types.push_back(TextureCompressionType::kETC1);
    types.push_back(TextureCompressionType::kETC2);
    names += " etc1 etc2";
  }
  if (supports_astc_) {
    types.push_back(TextureCompressionType::kASTC);
    names += " astc";
  }
  g_base->graphics_server->SetTextureCompressionTypes(types);
  g_core->logging->Log(
      LogName::kBaGraphics, LogLevel::kDebug,
      "Vulkan texture compression:" + (names.empty() ? " none" : names));
}

auto RendererVK::SupportsCompressed(TextureFormat format) const -> bool {
  switch (format) {
    case TextureFormat::kDXT1:
    case TextureFormat::kDXT5:
    case TextureFormat::kBC7:
      return supports_bc_;
    case TextureFormat::kETC1:
    case TextureFormat::kETC2_RGB:
    case TextureFormat::kETC2_RGBA:
      return supports_etc2_;
    default:
      return supports_astc_;
  }
}

// ---------------------------------------------------------------------------
// Resources.

void RendererVK::RunDeferredDeletes_(bool all) {
  while (!deferred_deletes_.empty()
         && (all
             || deferred_deletes_.front().frame_number
                    <= completed_frame_number_)) {
    Destroy_(deferred_deletes_.front());
    deferred_deletes_.pop_front();
  }
}

void RendererVK::Destroy_(const DeferredDelete& d) {
  if (d.acceleration_structure != VK_NULL_HANDLE) {
    DestroyAccelerationStructure_(d.acceleration_structure);
  }
  if (d.view != VK_NULL_HANDLE) {
    vkDestroyImageView(device_, d.view, nullptr);
  }
  if (d.opaque_view != VK_NULL_HANDLE) {
    vkDestroyImageView(device_, d.opaque_view, nullptr);
  }
  if (d.image != VK_NULL_HANDLE) {
    vmaDestroyImage(allocator_, d.image, d.allocation);
  }
  if (d.buffer != VK_NULL_HANDLE) {
    vmaDestroyBuffer(allocator_, d.buffer, d.allocation);
  }
  if (d.piece != nullptr) {
    vmaVirtualFree(d.block, d.piece);
  }
  if (d.set != VK_NULL_HANDLE) {
    vkFreeDescriptorSets(device_, d.pool, 1, &d.set);
  }
  if (d.texture_slot != 0) {
    ReleaseTextureSlot_(d.texture_slot, d.cube_slot, d.frame_number);
  }
}

auto RendererVK::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                              const void* data, bool readback) -> BufferVK {
  BufferVK out;
  VkBufferCreateInfo binfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  // Whole 4-byte words, so shaders reading 16-bit indices or vertex
  // fields a word at a time (shaders/ray_hit.glsl) stay inside.
  binfo.size = (std::max<VkDeviceSize>(size, 4) + 3) & ~VkDeviceSize{3};
  out.size = binfo.size;
  binfo.usage = usage;
  VmaAllocationCreateInfo ainfo{};
  ainfo.usage = VMA_MEMORY_USAGE_AUTO;
  ainfo.flags =
      (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)
      | VMA_ALLOCATION_CREATE_MAPPED_BIT;
  VmaAllocationInfo info{};
  BA_VK_CHECK(vmaCreateBuffer(allocator_, &binfo, &ainfo, &out.buffer,
                              &out.allocation, &info));
  out.mapped = info.pMappedData;
  out.address = BufferAddress_(out.buffer, usage);
  if (data != nullptr && size > 0) {
    memcpy(out.mapped, data, size);
    vmaFlushAllocation(allocator_, out.allocation, 0, size);
  }
  return out;
}

auto RendererVK::CreateMeshBuffer_(VkDeviceSize size, VkDeviceSize stride,
                                   const void* data) -> BufferVK {
  constexpr VkDeviceSize kBlockSize = 4 * 1024 * 1024;
  VkBufferUsageFlags usage = MeshUsage_(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
                                        | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
  if (size == 0 || size > kBlockSize / 4) {
    return CreateBuffer(size, usage, data);
  }
  // Pieces start at a whole number of elements, for draws to count from
  // the buffer's start, and take whole 4-byte words (see CreateBuffer).
  VmaVirtualAllocationCreateInfo ainfo{};
  ainfo.size = ((size + 3) & ~VkDeviceSize{3}) + stride;
  ainfo.alignment = 4;
  VmaVirtualAllocation piece{};
  VkDeviceSize start{};
  MeshBlockVK* block{};
  for (auto& b : mesh_blocks_) {
    if (vmaVirtualAllocate(b.block, &ainfo, &piece, &start) == VK_SUCCESS) {
      block = &b;
      break;
    }
  }
  if (block == nullptr) {
    MeshBlockVK b;
    VmaVirtualBlockCreateInfo binfo{};
    binfo.size = kBlockSize;
    BA_VK_CHECK(vmaCreateVirtualBlock(&binfo, &b.block));
    b.buffer = CreateBuffer(kBlockSize, usage, nullptr);
    mesh_blocks_.push_back(b);
    block = &mesh_blocks_.back();
    BA_VK_CHECK(vmaVirtualAllocate(block->block, &ainfo, &piece, &start));
  }
  BufferVK out;
  out.buffer = block->buffer.buffer;
  out.offset = (start + stride - 1) / stride * stride;
  out.mapped = static_cast<uint8_t*>(block->buffer.mapped) + out.offset;
  out.size = size;
  if (block->buffer.address != 0) {
    out.address = block->buffer.address + out.offset;
  }
  out.block = block->block;
  out.piece = piece;
  memcpy(out.mapped, data, size);
  vmaFlushAllocation(allocator_, block->buffer.allocation, out.offset, size);
  return out;
}

void RendererVK::UpdateDynamicBuffer_(DynamicBufferVK* buffer, const void* data,
                                      VkDeviceSize size,
                                      VkBufferUsageFlags usage) {
  usage = MeshUsage_(usage);
  if (size == 0) {
    buffer->current = -1;
    return;
  }
  // Write into a copy the GPU is done with, preferring the current one.
  auto done = [this, buffer](int i) {
    return buffer->last_used[i] <= completed_frame_number_;
  };
  int pick = -1;
  if (buffer->current >= 0 && done(buffer->current)) {
    pick = buffer->current;
  }
  for (int i = 0; pick < 0 && i < buffer->count; i++) {
    if (done(i)) {
      pick = i;
    }
  }
  if (pick < 0) {
    if (buffer->count < DynamicBufferVK::kMaxCopies) {
      pick = buffer->count++;
    } else {
      // Every copy in flight; shouldn't happen with one more copy than
      // frames in flight, but if it does, retire one rather than wait.
      pick = (buffer->current + 1) % DynamicBufferVK::kMaxCopies;
      DestroyBufferDeferred(&buffer->copies[pick]);
      buffer->last_used[pick] = 0;
    }
  }
  if (buffer->copies[pick].size < size) {
    // Data set once (most meshes) gets exactly its size; data that
    // changes gets headroom so slowly growing meshes settle quickly.
    bool first = buffer->current < 0 && buffer->count == 1;
    DestroyBufferDeferred(&buffer->copies[pick]);
    VkDeviceSize capacity =
        first ? size : std::max<VkDeviceSize>(size + size / 2, 256);
    buffer->copies[pick] = CreateBuffer(capacity, usage, nullptr);
  }
  memcpy(buffer->copies[pick].mapped, data, size);
  vmaFlushAllocation(allocator_, buffer->copies[pick].allocation, 0, size);
  buffer->current = pick;
}

void RendererVK::DestroyDynamicBuffer_(DynamicBufferVK* buffer) {
  for (auto& copy : buffer->copies) {
    DestroyBufferDeferred(&copy);
  }
  *buffer = DynamicBufferVK{};
}

void RendererVK::DestroyBufferDeferred(BufferVK* buffer) {
  if (buffer->buffer != VK_NULL_HANDLE) {
    DeferredDelete d{frame_number_};
    if (buffer->piece != nullptr) {
      d.block = buffer->block;
      d.piece = buffer->piece;
    } else {
      d.buffer = buffer->buffer;
      d.allocation = buffer->allocation;
    }
    deferred_deletes_.push_back(d);
  }
  *buffer = BufferVK{};
}

void RendererVK::DestroyBufferNow(BufferVK* buffer) {
  if (buffer->buffer != VK_NULL_HANDLE) {
    vmaDestroyBuffer(allocator_, buffer->buffer, buffer->allocation);
  }
  *buffer = BufferVK{};
}

auto RendererVK::TryCreateImage(ImageVK* result, uint32_t width,
                                uint32_t height, uint32_t mips, VkFormat format,
                                VkImageUsageFlags usage,
                                VkImageAspectFlags aspect, uint32_t layers,
                                VkSampleCountFlagBits samples) -> VkResult {
  ImageVK out;
  out.samples = samples;
  out.width = width;
  out.height = height;
  out.mip_levels = mips;
  out.layers = layers;
  out.format = format;
  out.aspect = aspect;
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = format;
  info.extent = {width, height, 1};
  info.mipLevels = mips;
  info.arrayLayers = layers;
  if (layers == 6) {
    info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
  }
  info.samples = samples;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = usage;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VmaAllocationCreateInfo ainfo{};
  ainfo.usage = VMA_MEMORY_USAGE_AUTO;
  VkResult r = vmaCreateImage(allocator_, &info, &ainfo, &out.image,
                              &out.allocation, nullptr);
  if (r != VK_SUCCESS) {
    *result = ImageVK{};
    return r;
  }
  out.view = CreateView(out.image, format, aspect, mips, layers);
  *result = out;
  return VK_SUCCESS;
}

auto RendererVK::CreateImage(uint32_t width, uint32_t height, uint32_t mips,
                             VkFormat format, VkImageUsageFlags usage,
                             VkImageAspectFlags aspect, uint32_t layers,
                             VkSampleCountFlagBits samples) -> ImageVK {
  ImageVK out;
  BA_VK_CHECK(TryCreateImage(&out, width, height, mips, format, usage, aspect,
                             layers, samples));
  return out;
}

auto RendererVK::CreateView(VkImage image, VkFormat format,
                            VkImageAspectFlags aspect, uint32_t mips,
                            uint32_t layers, bool opaque_alpha) -> VkImageView {
  VkImageViewCreateInfo vinfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vinfo.image = image;
  if (opaque_alpha) {
    vinfo.components.a = VK_COMPONENT_SWIZZLE_ONE;
  }
  vinfo.viewType =
      layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
  vinfo.format = format;
  vinfo.subresourceRange = {aspect, 0, mips, 0, layers};
  VkImageView view{};
  BA_VK_CHECK(vkCreateImageView(device_, &vinfo, nullptr, &view));
  return view;
}

void RendererVK::DestroyImageDeferred(ImageVK* image) {
  if (image->image != VK_NULL_HANDLE) {
    DeferredDelete d{frame_number_};
    d.image = image->image;
    d.view = image->view;
    d.opaque_view = image->opaque_view;
    d.allocation = image->allocation;
    deferred_deletes_.push_back(d);
  }
  *image = ImageVK{};
}

void RendererVK::DestroyImageNow(ImageVK* image) {
  if (image->image != VK_NULL_HANDLE) {
    vkDestroyImageView(device_, image->view, nullptr);
    if (image->opaque_view != VK_NULL_HANDLE) {
      vkDestroyImageView(device_, image->opaque_view, nullptr);
    }
    vmaDestroyImage(allocator_, image->image, image->allocation);
  }
  *image = ImageVK{};
}

void RendererVK::Transition(VkCommandBuffer cmd, ImageVK* image,
                            VkImageLayout layout,
                            VkPipelineStageFlags2 more_stages) {
  if (image->layout == layout) {
    return;
  }
  VkImageMemoryBarrier2 b = LayoutBarrier(
      image->image, {image->aspect, 0, image->mip_levels, 0, image->layers},
      image->layout, layout, more_stages);
  image->layout = layout;
  if (gather_barriers_ && cmd == cmd_) {
    GatherBarrier_(b);
  } else {
    RecordBarriers(cmd, &b, 1);
  }
}

void RendererVK::GatherBarrier_(const VkImageMemoryBarrier2& barrier) {
  if (gathered_barrier_count_ == std::size(gathered_barriers_)) {
    RecordGatheredBarriers_();
  }
  gathered_barriers_[gathered_barrier_count_++] = barrier;
}

void RendererVK::RecordGatheredBarriers_() {
  if (gathered_barrier_count_ > 0) {
    RecordBarriers(cmd_, gathered_barriers_, gathered_barrier_count_);
    gathered_barrier_count_ = 0;
  }
}

void RendererVK::RunOneShot(const std::function<void(VkCommandBuffer)>& fn) {
  VkCommandBufferAllocateInfo ainfo{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ainfo.commandPool = command_pool_;
  ainfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ainfo.commandBufferCount = 1;
  VkCommandBuffer cmd{};
  BA_VK_CHECK(vkAllocateCommandBuffers(device_, &ainfo, &cmd));
  VkCommandBufferBeginInfo binfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  binfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  BA_VK_CHECK(vkBeginCommandBuffer(cmd, &binfo));
  fn(cmd);
  BA_VK_CHECK(vkEndCommandBuffer(cmd));
  VkFenceCreateInfo finfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence{};
  BA_VK_CHECK(vkCreateFence(device_, &finfo, nullptr, &fence));
  VkSubmitInfo sinfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  sinfo.commandBufferCount = 1;
  sinfo.pCommandBuffers = &cmd;
  BA_VK_CHECK(vkQueueSubmit(queue_, 1, &sinfo, fence));
  BA_VK_CHECK(vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX));
  vkDestroyFence(device_, fence, nullptr);
  vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
}

auto RendererVK::AllocateTextureSet(VkImageView view, VkSampler sampler)
    -> VkDescriptorSet {
  VkDescriptorSet set{};
  for (int attempt = 0; attempt < 2 && set == VK_NULL_HANDLE; attempt++) {
    if (attempt == 1 || descriptor_pools_.empty()) {
      VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                1024};
      VkDescriptorPoolCreateInfo pinfo{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pinfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
      pinfo.maxSets = 1024;
      pinfo.poolSizeCount = 1;
      pinfo.pPoolSizes = &size;
      VkDescriptorPool pool{};
      BA_VK_CHECK(vkCreateDescriptorPool(device_, &pinfo, nullptr, &pool));
      descriptor_pools_.push_back(pool);
    }
    // Try the pools newest-first.
    for (auto it = descriptor_pools_.rbegin(); it != descriptor_pools_.rend();
         ++it) {
      VkDescriptorSetAllocateInfo ainfo{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ainfo.descriptorPool = *it;
      ainfo.descriptorSetCount = 1;
      ainfo.pSetLayouts = &texture_set_layout_;
      if (vkAllocateDescriptorSets(device_, &ainfo, &set) == VK_SUCCESS) {
        set_pools_[set] = *it;
        break;
      }
      set = VK_NULL_HANDLE;
    }
  }
  if (set == VK_NULL_HANDLE) {
    FatalError("Unable to allocate a Vulkan descriptor set.");
  }
  VkDescriptorImageInfo image_info{sampler, view,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = set;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  write.pImageInfo = &image_info;
  vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  return set;
}

void RendererVK::FreeTextureSetDeferred(VkDescriptorSet set) {
  if (set == VK_NULL_HANDLE) {
    return;
  }
  auto i = set_pools_.find(set);
  if (i == set_pools_.end()) {
    return;
  }
  DeferredDelete d{frame_number_};
  d.pool = i->second;
  d.set = set;
  deferred_deletes_.push_back(d);
  set_pools_.erase(i);
}

auto RendererVK::GetSampler(TextureWrapping wrap_u, TextureWrapping wrap_v,
                            bool mipmaps, bool linear) -> VkSampler {
  bool aniso = mipmaps && supports_anisotropy_
               && g_base->graphics_server->quality() >= GraphicsQuality::kHigh;
  uint32_t key = static_cast<uint32_t>(wrap_u)
                 | (static_cast<uint32_t>(wrap_v) << 2) | (mipmaps << 4)
                 | (linear << 5) | (aniso << 6);
  auto i = samplers_.find(key);
  if (i != samplers_.end()) {
    return i->second;
  }
  auto address = [](TextureWrapping w) {
    switch (w) {
      case TextureWrapping::kRepeat:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
      case TextureWrapping::kMirroredRepeat:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
      default:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
  };
  VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  info.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  // Linear between levels only where there are levels to blend and
  // linear filtering is wanted (depth formats needn't support it).
  info.mipmapMode = mipmaps && linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                      : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  info.addressModeU = address(wrap_u);
  info.addressModeV = address(wrap_v);
  info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.maxLod = mipmaps ? VK_LOD_CLAMP_NONE : 0.0f;
  info.anisotropyEnable = aniso;
  info.maxAnisotropy = aniso ? std::min(16.0f, max_anisotropy_) : 1.0f;
  VkSampler sampler{};
  BA_VK_CHECK(vkCreateSampler(device_, &info, nullptr, &sampler));
  samplers_[key] = sampler;
  return sampler;
}

// ---------------------------------------------------------------------------
// Swapchain.

auto RendererVK::SetVSync(VSync vsync) -> bool {
  if (vsync != vsync_) {
    vsync_ = vsync;
    swapchain_dirty_ = true;
  }
  // Report what we'll really get: surfaces with nothing but FIFO stay
  // vsynced whatever was asked for, and the frame pacer needs to know.
  VkPresentModeKHR mode = PresentModeFor_(vsync);
  return mode == VK_PRESENT_MODE_FIFO_KHR
         || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
}

auto RendererVK::PresentModeFor_(VSync vsync) const -> VkPresentModeKHR {
  uint32_t mode_count{};
  vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_,
                                            &mode_count, nullptr);
  std::vector<VkPresentModeKHR> modes(mode_count);
  vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_,
                                            &mode_count, modes.data());
  auto have_mode = [&modes](VkPresentModeKHR m) {
    return std::find(modes.begin(), modes.end(), m) != modes.end();
  };
  if (vsync == VSync::kNever || vsync == VSync::kUnset) {
    if (have_mode(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
      return VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    if (have_mode(VK_PRESENT_MODE_MAILBOX_KHR)) {
      return VK_PRESENT_MODE_MAILBOX_KHR;
    }
  } else if (vsync == VSync::kAdaptive
             && have_mode(VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
    return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
  }
  // FIFO is always there.
  return VK_PRESENT_MODE_FIFO_KHR;
}

void RendererVK::CreateSwapchain_() {
  VkSurfaceCapabilitiesKHR caps;
  BA_VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_,
                                                        surface_, &caps));
  VkExtent2D extent = caps.currentExtent;
  if (extent.width == UINT32_MAX) {
    // The window system lets us choose; go with the window's pixel size.
    extent.width =
        static_cast<uint32_t>(g_base->graphics_server->screen_pixel_width());
    extent.height =
        static_cast<uint32_t>(g_base->graphics_server->screen_pixel_height());
    extent.width = std::clamp(extent.width, caps.minImageExtent.width,
                              caps.maxImageExtent.width);
    extent.height = std::clamp(extent.height, caps.minImageExtent.height,
                               caps.maxImageExtent.height);
  }
  if (extent.width == 0 || extent.height == 0) {
    // Minimized; try again later.
    if (swapchain_ != VK_NULL_HANDLE) {
      vkDestroySwapchainKHR(device_, swapchain_, nullptr);
      swapchain_ = VK_NULL_HANDLE;
    }
    return;
  }

  uint32_t format_count{};
  vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_,
                                       &format_count, nullptr);
  std::vector<VkSurfaceFormatKHR> formats(format_count);
  vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_,
                                       &format_count, formats.data());
  // We do no sRGB conversion anywhere (just like our GL renderer), so
  // want a plain UNORM format.
  VkSurfaceFormatKHR format = formats[0];
  for (auto& f : formats) {
    if ((f.format == VK_FORMAT_B8G8R8A8_UNORM
         || f.format == VK_FORMAT_R8G8B8A8_UNORM)
        && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
      format = f;
      break;
    }
  }

  VkPresentModeKHR mode = PresentModeFor_(vsync_);

  // Mailbox only runs ahead of the display with images to spare: a
  // compositor can hold two (one shown, one queued for the next
  // refresh) and hand others back late, more so when frames cross to
  // another GPU. With one extra image frames waited on the refresh as if
  // vsynced, and with two the GPU still sat idle between frames (both
  // seen on GNOME Wayland); past three there was little left to gain.
  uint32_t image_count =
      caps.minImageCount + (mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3 : 1);
  if (caps.maxImageCount > 0) {
    image_count = std::min(image_count, caps.maxImageCount);
  }
  if (g_core->logging->LogLevelEnabled(LogName::kBaGraphics,
                                       LogLevel::kDebug)) {
    uint32_t mode_count{};
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_,
                                              &mode_count, nullptr);
    std::vector<VkPresentModeKHR> modes(mode_count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_,
                                              &mode_count, modes.data());
    auto name = [](VkPresentModeKHR m) -> std::string {
      switch (m) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR:
          return "immediate";
        case VK_PRESENT_MODE_MAILBOX_KHR:
          return "mailbox";
        case VK_PRESENT_MODE_FIFO_KHR:
          return "fifo";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
          return "fifo relaxed";
        default:
          return std::to_string(static_cast<int>(m));
      }
    };
    std::string offered;
    for (auto m : modes) {
      offered += (offered.empty() ? "" : ", ") + name(m);
    }
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                         "Swapchain: " + std::to_string(extent.width) + "x"
                             + std::to_string(extent.height) + ", " + name(mode)
                             + ", " + std::to_string(image_count)
                             + " images (offered: " + offered + ").");
  }

  VkSwapchainKHR old = swapchain_;
  VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  info.surface = surface_;
  info.minImageCount = image_count;
  info.imageFormat = format.format;
  info.imageColorSpace = format.colorSpace;
  info.imageExtent = extent;
  info.imageArrayLayers = 1;
  // Only color attachment use is guaranteed; blits into the screen fall
  // back to drawing a quad where transfers aren't supported.
  swapchain_transfer_dst_ =
      (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
  info.imageUsage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
      | (caps.supportedUsageFlags
         & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
  info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  // Desktop surfaces are never rotated. Android in a rotated orientation
  // needs pre-rotation handled (see VULKAN.md, platforms).
  info.preTransform = caps.currentTransform;
  info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
    info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
  }
  info.presentMode = mode;
  info.clipped = VK_TRUE;
  info.oldSwapchain = old;
  BA_VK_CHECK(vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_));
  if (old != VK_NULL_HANDLE) {
    vkDestroySwapchainKHR(device_, old, nullptr);
  }

  swapchain_extent_ = extent;
  uint32_t count{};
  vkGetSwapchainImagesKHR(device_, swapchain_, &count, nullptr);
  std::vector<VkImage> images(count);
  vkGetSwapchainImagesKHR(device_, swapchain_, &count, images.data());
  for (VkImage image : images) {
    ImageVK img;
    img.image = image;
    img.format = format.format;
    img.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    img.width = extent.width;
    img.height = extent.height;
    img.view = CreateView(image, format.format, VK_IMAGE_ASPECT_COLOR_BIT, 1);
    swapchain_images_.push_back(img);
    VkSemaphoreCreateInfo sinfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s{};
    BA_VK_CHECK(vkCreateSemaphore(device_, &sinfo, nullptr, &s));
    render_finished_.push_back(s);
  }
  depth_image_ = CreateImage(extent.width, extent.height, 1, depth_format_,
                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                 | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                 | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             VK_IMAGE_ASPECT_DEPTH_BIT);
  swapchain_dirty_ = false;
}

void RendererVK::DestroySwapchainImages_() {
  for (auto& img : swapchain_images_) {
    vkDestroyImageView(device_, img.view, nullptr);
  }
  swapchain_images_.clear();
  for (auto s : render_finished_) {
    vkDestroySemaphore(device_, s, nullptr);
  }
  render_finished_.clear();
  DestroyImageNow(&depth_image_);
}

void RendererVK::DestroySwapchain_() {
  DestroySwapchainImages_();
  if (swapchain_ != VK_NULL_HANDLE) {
    vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
  }
}

// ---------------------------------------------------------------------------
// Frames.

void RendererVK::WaitForFrameSlot_() {
  if (slot_ready_) {
    return;
  }
  FrameResources& frame = frames_[frame_slot_];
  BA_VK_CHECK(vkWaitForFences(device_, 1, &frame.fence, VK_TRUE, UINT64_MAX));
  completed_frame_number_ =
      std::max(completed_frame_number_, frame.frame_number);
  ReadGPUTimestamps_(&frame);
  RunDeferredDeletes_(false);
  BA_VK_CHECK(vkResetCommandPool(device_, frame.pool, 0));
  slot_ready_ = true;
}

auto RendererVK::UploadCommands() -> VkCommandBuffer {
  if (upload_cmd_ == VK_NULL_HANDLE) {
    // The slot's upload buffer was last submitted kFramesInFlight frames
    // ago; make sure that's done before reusing it.
    WaitForFrameSlot_();
    FrameResources& frame = frames_[frame_slot_];
    VkCommandBufferBeginInfo binfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    binfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BA_VK_CHECK(vkBeginCommandBuffer(frame.upload_cmd, &binfo));
    upload_cmd_ = frame.upload_cmd;
    if (gpu_profile_ && timestamp_pool_ != VK_NULL_HANDLE) {
      uint32_t first = static_cast<uint32_t>(frame_slot_) * kGPUQueriesPerSlot
                       + kMaxGPUMarks;
      vkCmdResetQueryPool(upload_cmd_, timestamp_pool_, first, 2);
      g_vk.cmd_write_timestamp2(upload_cmd_,
                                VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                                timestamp_pool_, first);
      frame.upload_timed = true;
    }
  }
  return upload_cmd_;
}

void RendererVK::BeginFrameIfNeeded_() {
  if (cmd_ != VK_NULL_HANDLE) {
    return;
  }
  FrameResources& frame = frames_[frame_slot_];
  WaitForFrameSlot_();

  // Rebuild the swapchain if it's out of date or the window changed
  // size on us. Compare against the size we last built for rather than
  // the extent the OS gave us, which can lag behind during a resize.
  auto want_w =
      static_cast<uint32_t>(g_base->graphics_server->screen_pixel_width());
  auto want_h =
      static_cast<uint32_t>(g_base->graphics_server->screen_pixel_height());
  if (want_w != swapchain_built_for_w_ || want_h != swapchain_built_for_h_) {
    swapchain_dirty_ = true;
  }
  if (swapchain_dirty_ || swapchain_ == VK_NULL_HANDLE) {
    vkDeviceWaitIdle(device_);
    // The old handle stays for CreateSwapchain_ to hand on and destroy.
    DestroySwapchainImages_();
    CreateSwapchain_();
    swapchain_built_for_w_ = want_w;
    swapchain_built_for_h_ = want_h;
  }

  have_swapchain_image_ = false;
  if (swapchain_ != VK_NULL_HANDLE) {
    VkResult r = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX,
                                       frame.image_available, VK_NULL_HANDLE,
                                       &swapchain_image_index_);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
      have_swapchain_image_ = true;
      // Whatever was there before is of no interest.
      swapchain_images_[swapchain_image_index_].layout =
          VK_IMAGE_LAYOUT_UNDEFINED;
      if (r == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty_ = true;
      }
    } else if (r == VK_ERROR_OUT_OF_DATE_KHR) {
      swapchain_dirty_ = true;
    } else {
      BA_VK_CHECK(r);
    }
  }

  BA_VK_CHECK(vkResetFences(device_, 1, &frame.fence));
  VkCommandBufferBeginInfo binfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  binfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  BA_VK_CHECK(vkBeginCommandBuffer(frame.cmd, &binfo));
  if (gpu_profile_ && timestamp_pool_ != VK_NULL_HANDLE) {
    auto first = static_cast<uint32_t>(frame_slot_) * kGPUQueriesPerSlot;
    vkCmdResetQueryPool(frame.cmd, timestamp_pool_, first, kMaxGPUMarks);
    g_vk.cmd_write_timestamp2(frame.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                              timestamp_pool_, first);
    frame.gpu_marks.assign(1, "begin");
    frame.timed = true;
  }
  if (ray_tracing_) {
    BeginHitDataFrame_();
    BeginRayFrame_(frame.cmd);
  }
  frame.frame_number = frame_number_;
  cmd_ = frame.cmd;
  bound_pipeline_key_ = kNoPipeline;
  std::fill(std::begin(bound_sets_), std::end(bound_sets_), VK_NULL_HANDLE);
  frame.uniform_used = 0;
  uniforms_bound_ = false;
  bound_vertex_buffers_[0] = bound_vertex_buffers_[1] = VK_NULL_HANDLE;
  bound_index_buffer_ = VK_NULL_HANDLE;
  dynamic_state_dirty_ = true;
  depth_prepass_ = DepthPrepass::kOff;
  if (ray_tracing_) {
    BeginHistoryFrame_();
    BeginSurfaceFrame_();
    BeginReflectionFrame_();
    BeginBounceFrame_();
  }
}

void RendererVK::EndFrame_() {
  if (cmd_ == VK_NULL_HANDLE) {
    return;
  }

  EndRendering_();
  FrameResources& frame = frames_[frame_slot_];
  if (ray_tracing_) {
    EndHistoryFrame_();
    EndReflectionFrame_();
    EndBounceFrame_();
    EndSurfaceFrame_();
  }
  // Each frame's main view says again (see SetViewLights).
  lights_active_ = false;
  lights_uploaded_ = 0;

  if (have_swapchain_image_) {
    Transition(cmd_, &swapchain_images_[swapchain_image_index_],
               VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
  }
  if (frame.timed) {
    g_vk.cmd_write_timestamp2(
        cmd_, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, timestamp_pool_,
        static_cast<uint32_t>(frame_slot_) * kGPUQueriesPerSlot
            + static_cast<uint32_t>(frame.gpu_marks.size()));
    frame.gpu_marks.push_back("end");
  }
  BA_VK_CHECK(vkEndCommandBuffer(cmd_));

  if (ray_tracing_) {
    // Acceleration structures for what this frame drew, built ahead of
    // the frame's commands in the same submit.
    BuildRayStructures_();
  }

  // Uploads go first, in the same submit.
  VkCommandBufferSubmitInfo cinfos[2]{
      {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO},
      {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
  uint32_t cmd_count = 0;
  if (upload_cmd_ != VK_NULL_HANDLE) {
    if (frame.upload_timed) {
      g_vk.cmd_write_timestamp2(
          upload_cmd_, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, timestamp_pool_,
          static_cast<uint32_t>(frame_slot_) * kGPUQueriesPerSlot
              + kMaxGPUMarks + 1);
    }
    BA_VK_CHECK(vkEndCommandBuffer(upload_cmd_));
    cinfos[cmd_count++].commandBuffer = upload_cmd_;
    upload_cmd_ = VK_NULL_HANDLE;
  }
  cinfos[cmd_count++].commandBuffer = cmd_;
  VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
  wait.semaphore = frame.image_available;
  wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
  if (have_swapchain_image_) {
    signal.semaphore = render_finished_[swapchain_image_index_];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  }
  VkSubmitInfo2 sinfo{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  sinfo.commandBufferInfoCount = cmd_count;
  sinfo.pCommandBufferInfos = cinfos;
  if (have_swapchain_image_) {
    sinfo.waitSemaphoreInfoCount = 1;
    sinfo.pWaitSemaphoreInfos = &wait;
    sinfo.signalSemaphoreInfoCount = 1;
    sinfo.pSignalSemaphoreInfos = &signal;
  }
  BA_VK_CHECK(g_vk.queue_submit2(queue_, 1, &sinfo, frame.fence));

  if (have_swapchain_image_) {
    VkPresentInfoKHR pinfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pinfo.waitSemaphoreCount = 1;
    pinfo.pWaitSemaphores = &render_finished_[swapchain_image_index_];
    pinfo.swapchainCount = 1;
    pinfo.pSwapchains = &swapchain_;
    pinfo.pImageIndices = &swapchain_image_index_;
    VkResult r = vkQueuePresentKHR(queue_, &pinfo);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
      swapchain_dirty_ = true;
    } else {
      BA_VK_CHECK(r);
    }
  }

  have_swapchain_image_ = false;
  current_target_ = nullptr;
  draw_target_ = nullptr;
  cmd_ = VK_NULL_HANDLE;
  frame_number_++;
  frame_slot_ = (frame_slot_ + 1) % kFramesInFlight;
  slot_ready_ = false;
}

void RendererVK::RenderFrameDefEnd() { EndFrame_(); }

auto RendererVK::ReadBackFrame(std::vector<uint8_t>* rgba, int* width,
                               int* height, bool* content_only) -> bool {
  // The frame's already been presented, so read the backing target the
  // engine composites into (always there in automation builds, which
  // render at a pixel scale a hair under 1 for exactly this reason).
  *width = *height = 0;
  *content_only = true;
  if (!has_backing_render_target()) {
    return true;
  }
  ImageVK* src =
      static_cast<RenderTargetVK*>(backing_render_target())->color_image();

  // Like GL, hand back at most kScreenshotMaxReadDim on the long side,
  // scaled down on the GPU with the aspect kept.
  constexpr int kScreenshotMaxReadDim = 1024;
  auto w = static_cast<int>(src->width);
  auto h = static_cast<int>(src->height);
  ImageVK scaled;
  ImageVK* img = src;
  if (w > kScreenshotMaxReadDim || h > kScreenshotMaxReadDim) {
    float scale = static_cast<float>(kScreenshotMaxReadDim)
                  / static_cast<float>(std::max(w, h));
    w = std::max(1, static_cast<int>(static_cast<float>(w) * scale));
    h = std::max(1, static_cast<int>(static_cast<float>(h) * scale));
    scaled = CreateImage(
        static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1, src->format,
        // Sampled only because CreateImage makes a view, which needs it.
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT);
    img = &scaled;
  }
  size_t row_bytes = static_cast<size_t>(w) * 4;
  BufferVK buffer =
      CreateBuffer(row_bytes * h, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr,
                   /*readback=*/true);
  RunOneShot([&](VkCommandBuffer cmd) {
    Transition(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (img != src) {
      Transition(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkImageBlit b{};
      b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      b.srcOffsets[1] = {static_cast<int32_t>(src->width),
                         static_cast<int32_t>(src->height), 1};
      b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      b.dstOffsets[1] = {w, h, 1};
      vkCmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                     VK_FILTER_LINEAR);
      Transition(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {img->width, img->height, 1};
    vkCmdCopyImageToBuffer(cmd, img->image,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.buffer,
                           1, &c);
    Transition(cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // A fence wait alone doesn't make device writes visible to the host.
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
    g_vk.cmd_pipeline_barrier2(cmd, &dep);
  });
  if (img != src) {
    DestroyImageNow(&scaled);
  }
  vmaInvalidateAllocation(allocator_, buffer.allocation, 0, VK_WHOLE_SIZE);
  // Offscreen targets are stored bottom-up; hand rows back top-down. The
  // backing has no alpha (GL's is RGB), so whatever translucent draws
  // left there doesn't count.
  rgba->resize(row_bytes * h);
  auto* src_bytes = static_cast<const uint8_t*>(buffer.mapped);
  for (int y = 0; y < h; y++) {
    uint8_t* row = rgba->data() + row_bytes * y;
    memcpy(row, src_bytes + row_bytes * (h - 1 - y), row_bytes);
    for (size_t x = 3; x < row_bytes; x += 4) {
      row[x] = 255;
    }
  }
  DestroyBufferNow(&buffer);
  *width = w;
  *height = h;
  return true;
}

// ---------------------------------------------------------------------------
// Rendering scopes.

void RendererVK::BeginRendering_(RenderTargetVK* target, bool fresh,
                                 bool clear_color, const float* clear_rgba,
                                 bool clear_depth) {
  BeginFrameIfNeeded_();
  // The last scope's barriers and this one's go in one call, unless both
  // are for the same images.
  gather_barriers_ = true;
  bool resuming = target == current_target_;
  EndRendering_();
  if (resuming) {
    RecordGatheredBarriers_();
  }
  current_target_ = target;
  ImageVK* color = target->color_image();
  if (color == nullptr) {
    RecordGatheredBarriers_();
    gather_barriers_ = false;
    return;
  }
  ImageVK* depth = target->depth_image();
  stats()->target_begins++;
  GPUMark_(GPUPassName_(target));

  if (target->samples() != VK_SAMPLE_COUNT_1_BIT) {
    // These stay in attachment layouts, so nothing else orders this
    // pass after the last one on them.
    AttachmentBarrier_(color);
    if (depth != nullptr) {
      AttachmentBarrier_(depth);
    }
  }
  Transition(cmd_, color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  VkRenderingAttachmentInfo color_att{
      VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  color_att.imageView = color->view;
  color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  // A new pass without a clear means the engine will cover the whole
  // target, so the old contents don't matter; not loading them saves
  // a full read of the image (a big deal on integrated GPUs).
  if (clear_color) {
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  } else if (fresh) {
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  } else {
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  }
  color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  if (clear_color) {
    memcpy(color_att.clearValue.color.float32, clear_rgba, sizeof(float) * 4);
  }

  VkRenderingAttachmentInfo depth_att{
      VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  if (depth != nullptr) {
    Transition(cmd_, depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    depth_att.imageView = depth->view;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    // Depth nobody samples doesn't need writing back to memory. If such
    // a target gets resumed later, start its depth over rather than
    // load whatever was left.
    bool reload_depth = !clear_depth && !target->depth_discarded;
    depth_att.loadOp =
        reload_depth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    // Multisampled depth gets resolved later, so it's kept too.
    bool keep_depth = target->depth_set() != VK_NULL_HANDLE
                      || target->samples() != VK_SAMPLE_COUNT_1_BIT;
    depth_att.storeOp = keep_depth ? VK_ATTACHMENT_STORE_OP_STORE
                                   : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    target->depth_discarded = !keep_depth;
    depth_att.clearValue.depthStencil = {1.0f, 0};
  }
  if (clear_color || clear_depth) {
    stats()->clears++;
  }

  // Ray tracing history, on the main view's world target: cleared to
  // "nothing here" the first time in a frame, then kept.
  VkRenderingAttachmentInfo atts[5] = {
      color_att,
      {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO},
      {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO},
      {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO},
      {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
  ImageVK* history = ray_tracing_
                         ? HistoryAttachment_(target, color, target->samples())
                         : nullptr;
  if (history != nullptr) {
    if (history->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
      AttachmentBarrier_(history);
    } else {
      Transition(cmd_, history, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    atts[1].imageView = history->view;
    atts[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    atts[1].loadOp = history_cleared_ ? VK_ATTACHMENT_LOAD_OP_LOAD
                                      : VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    history_cleared_ = true;
    if (history->samples == VK_SAMPLE_COUNT_1_BIT) {
      history_wrote_ = true;
    }
  }
  history_scope_ = history != nullptr;

  // What draws record for the ray traced passes, on the same target until
  // those have run: reflections' weight, then the surface and material
  // (see ray_surfaces_vk.cc). Slots nothing uses stay empty.
  ImageVK* records[3]{};
  reflect_scope_ = bounce_scope_ = false;
  if (!surfaces_used_) {
    // (Both ask, so that the images each needs get made.)
    reflect_scope_ = reflections_active_
                     && ReflectionAttachments_(target, color, target->samples(),
                                               &records[0], &records[1]);
    ImageVK* surface{};
    ImageVK* material{};
    bounce_scope_ = bounce_active_
                    && BounceAttachments_(target, color, target->samples(),
                                          &surface, &material);
    if (!reflect_scope_) {
      records[0] = nullptr;
      records[1] = bounce_scope_ ? surface : nullptr;
    }
    records[2] = bounce_scope_ ? material : nullptr;
  }
  for (int i = 0; i < 3; i++) {
    ImageVK* image = records[i];
    if (image == nullptr) {
      continue;
    }
    if (image->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
      AttachmentBarrier_(image);
    } else {
      Transition(cmd_, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    VkRenderingAttachmentInfo& att = atts[2 + i];
    att.imageView = image->view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = (i == 0 ? reflect_cleared_ : surfaces_cleared_)
                     ? VK_ATTACHMENT_LOAD_OP_LOAD
                     : VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  }
  reflect_cleared_ |= reflect_scope_;
  surfaces_cleared_ |= reflect_scope_ || bounce_scope_;
  materials_cleared_ |= bounce_scope_;

  VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
  info.renderArea = {{0, 0}, {color->width, color->height}};
  info.layerCount = 1;
  info.colorAttachmentCount = bounce_scope_    ? 5
                              : reflect_scope_ ? 4
                              : history_scope_ ? 2
                                               : 1;
  info.pColorAttachments = atts;
  if (depth != nullptr) {
    info.pDepthAttachment = &depth_att;
  }
  RecordGatheredBarriers_();
  gather_barriers_ = false;
  g_vk.cmd_begin_rendering(cmd_, &info);
  rendering_active_ = true;
  dynamic_state_dirty_ = true;
  viewport_rect_ = target->content_rect();
  viewport_dirty_ = true;
  ApplyScissor_();
}

void RendererVK::EndRendering_() {
  if (!rendering_active_) {
    return;
  }
  g_vk.cmd_end_rendering(cmd_);
  rendering_active_ = false;
  history_scope_ = false;
  reflect_scope_ = false;
  bounce_scope_ = false;
  if (current_target_ != nullptr && !current_target_->is_screen()
      && current_target_->samples() == VK_SAMPLE_COUNT_1_BIT) {
    MakeReadable_(current_target_);
  }
}

void RendererVK::MakeReadable_(RenderTargetVK* target) {
  // Offscreen targets stay readable whenever we're not drawing into
  // them, since they can get sampled from within other targets'
  // rendering where we can't change layouts.
  assert(!target->is_screen());
  bool gathering = gather_barriers_;
  gather_barriers_ = true;
  Transition(cmd_, target->color_image(),
             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  if (target->depth_set() != VK_NULL_HANDLE) {
    Transition(cmd_, target->depth_image(),
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  gather_barriers_ = gathering;
  if (!gathering) {
    RecordGatheredBarriers_();
  }
}

auto RendererVK::EnsureRenderingTo_(RenderTargetVK* target) -> bool {
  if (target == nullptr) {
    return false;
  }
  if (rendering_active_ && current_target_ == target) {
    return true;
  }
  // Pick back up where we left off on this target.
  BeginRendering_(target, false, false, nullptr, false);
  return rendering_active_;
}

void RendererVK::ApplyViewport_() {
  if (!viewport_dirty_ || !rendering_active_ || current_target_ == nullptr) {
    return;
  }
  viewport_dirty_ = false;
  VkViewport vp{};
  vp.x = viewport_rect_.l;
  vp.width = viewport_rect_.width();
  if (current_target_->is_screen()) {
    vp.y = static_cast<float>(current_target_->color_image()->height)
           - viewport_rect_.b;
    vp.height = -viewport_rect_.height();
  } else {
    vp.y = viewport_rect_.b;
    vp.height = viewport_rect_.height();
  }
  vp.minDepth = depth_range_min_;
  vp.maxDepth = depth_range_max_;
  // (Before the first draw, or after something else drew, we don't know
  // what's set.)
  if (bound_pipeline_key_ != kNoPipeline
      && memcmp(&vp, &bound_viewport_, sizeof(vp)) == 0) {
    return;
  }
  bound_viewport_ = vp;
  vkCmdSetViewport(cmd_, 0, 1, &vp);
}

void RendererVK::ApplyScissor_() {
  if (!rendering_active_ || current_target_ == nullptr) {
    return;
  }
  ImageVK* color = current_target_->color_image();
  auto target_h = static_cast<float>(color->height);
  VkRect2D sc{{0, 0}, {color->width, color->height}};
  if (!scissor_rects_.empty()) {
    Rect clip = scissor_rects_.back();
    clip.l = std::min(clip.l, clip.r);
    clip.b = std::min(clip.b, clip.t);
    float x = current_target_->GetScissorX(clip.l);
    float y = current_target_->GetScissorY(clip.b);
    float w = current_target_->GetScissorScaleX() * (clip.r - clip.l);
    float h = current_target_->GetScissorScaleY() * (clip.t - clip.b);
    if (current_target_->is_screen()) {
      y = target_h - (y + h);
    }
    float x0 = std::clamp(x, 0.0f, static_cast<float>(color->width));
    float y0 = std::clamp(y, 0.0f, target_h);
    float x1 = std::clamp(x + w, x0, static_cast<float>(color->width));
    float y1 = std::clamp(y + h, y0, target_h);
    sc.offset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0)};
    sc.extent = {static_cast<uint32_t>(x1 - x0),
                 static_cast<uint32_t>(y1 - y0)};
  }
  if (bound_pipeline_key_ != kNoPipeline
      && memcmp(&sc, &bound_scissor_, sizeof(sc)) == 0) {
    return;
  }
  bound_scissor_ = sc;
  vkCmdSetScissor(cmd_, 0, 1, &sc);
}

void RendererVK::ScissorPush_(const Rect& r_in) {
  if (scissor_rects_.empty()) {
    scissor_rects_.push_back(r_in);
  } else {
    Rect r;
    const Rect& rp = scissor_rects_.back();
    r.l = std::max(r_in.l, rp.l);
    r.r = std::min(r_in.r, rp.r);
    r.b = std::max(r_in.b, rp.b);
    r.t = std::min(r_in.t, rp.t);
    scissor_rects_.push_back(r);
  }
  ApplyScissor_();
}

void RendererVK::ScissorPop_() {
  BA_PRECONDITION(!scissor_rects_.empty());
  scissor_rects_.pop_back();
  ApplyScissor_();
}

// ---------------------------------------------------------------------------
// Pipelines and drawing.

// Pipeline cache key: layout (4 bits), blend (2), lines (1), program
// (4), the color and depth formats (16 each), the feature bits (8), the
// sample count's log2 (3), whether there's a history attachment (1) and
// whether there are reflection targets (1). Bit 62 marks the depth
// prepass's pipelines and bit 63 is left for ReflectCombinePipeline_'s.
static auto PipelineKey(int program, RendererVK::VertexLayout layout, int blend,
                        bool lines, VkFormat color_format,
                        VkFormat depth_format, VkSampleCountFlagBits samples,
                        bool history, bool reflect, bool bounce,
                        uint32_t features) -> uint64_t {
  uint64_t samples_log2 = 0;
  while ((1u << samples_log2) < static_cast<uint32_t>(samples)) {
    samples_log2++;
  }
  // Core format values; ours are all far below 2^16.
  assert(color_format < 0x10000 && depth_format < 0x10000);
  return static_cast<uint64_t>(layout) | (static_cast<uint64_t>(blend) << 4)
         | (static_cast<uint64_t>(lines) << 6)
         | (static_cast<uint64_t>(program) << 7)
         | (static_cast<uint64_t>(color_format) << 11)
         | (static_cast<uint64_t>(depth_format) << 27)
         | (static_cast<uint64_t>(features) << 43) | (samples_log2 << 51)
         | (static_cast<uint64_t>(history) << 54)
         | (static_cast<uint64_t>(reflect) << 55)
         | (static_cast<uint64_t>(bounce) << 56);
}

// Vertex input for a layout with position and uv interleaved in one
// buffer: position at location 0, uv at location 1.
template <typename T>
static void SingleBinding(
    std::vector<VkVertexInputBindingDescription>* bindings,
    VkVertexInputAttributeDescription* attrs) {
  bindings->push_back({0, sizeof(T), VK_VERTEX_INPUT_RATE_VERTEX});
  attrs[0].binding = attrs[1].binding = 0;
  attrs[0].offset = offsetof(T, position);
  attrs[1].offset = offsetof(T, uv);
}

auto RendererVK::GetPipeline_(uint64_t key, Program program,
                              VertexLayout layout, BlendMode blend, bool lines,
                              VkFormat color_format, VkFormat depth_format,
                              VkSampleCountFlagBits samples, bool history,
                              bool reflect, bool bounce, uint32_t features,
                              bool depth_only) -> VkPipeline {
  auto i = pipelines_.find(key);
  if (i != pipelines_.end()) {
    return i->second;
  }

  std::vector<VkVertexInputBindingDescription> bindings;
  VkVertexInputAttributeDescription attrs[5]{};
  attrs[0].location = 0;
  attrs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
  attrs[1].location = 1;
  attrs[1].format = VK_FORMAT_R16G16_UNORM;
  switch (layout) {
    case VertexLayout::kObjectFull:
      SingleBinding<VertexObjectFull>(&bindings, attrs);
      break;
    case VertexLayout::kSimpleFull:
      SingleBinding<VertexSimpleFull>(&bindings, attrs);
      break;
    case VertexLayout::kDualTextureFull:
      SingleBinding<VertexDualTextureFull>(&bindings, attrs);
      break;
    case VertexLayout::kSmokeFull:
      SingleBinding<VertexSmokeFull>(&bindings, attrs);
      attrs[1].format = VK_FORMAT_R32G32_SFLOAT;
      break;
    case VertexLayout::kSprite:
      SingleBinding<VertexSprite>(&bindings, attrs);
      break;
    case VertexLayout::kSimpleSplit:
    case VertexLayout::kObjectSplit: {
      // Static uvs in binding 0, dynamic positions in binding 1.
      uint32_t dyn_stride = layout == VertexLayout::kSimpleSplit
                                ? sizeof(VertexSimpleSplitDynamic)
                                : sizeof(VertexObjectSplitDynamic);
      bindings.push_back(
          {0, sizeof(VertexSimpleSplitStatic), VK_VERTEX_INPUT_RATE_VERTEX});
      bindings.push_back({1, dyn_stride, VK_VERTEX_INPUT_RATE_VERTEX});
      attrs[0].binding = 1;
      attrs[0].offset = 0;
      attrs[1].binding = 0;
      attrs[1].offset = 0;
      break;
    }
    default:
      FatalError("Unhandled vertex layout.");
  }
  VkPipelineVertexInputStateCreateInfo vinput{
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vinput.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size());
  vinput.pVertexBindingDescriptions = bindings.data();
  uint32_t attr_count = 2;
  // Extra attributes from location 2 on, for the programs that read
  // them. Unread attributes are harmless.
  auto add_attr = [&](uint32_t offset, VkFormat format, uint32_t binding = 0) {
    attrs[attr_count] = {attr_count, binding, format, offset};
    attr_count++;
  };
  if (layout == VertexLayout::kSprite) {
    add_attr(offsetof(VertexSprite, size), VK_FORMAT_R32_SFLOAT);
    add_attr(offsetof(VertexSprite, color), VK_FORMAT_R32G32B32A32_SFLOAT);
  } else if (layout == VertexLayout::kSmokeFull) {
    add_attr(offsetof(VertexSmokeFull, erode), VK_FORMAT_R8_UNORM);
    add_attr(offsetof(VertexSmokeFull, diffuse), VK_FORMAT_R8_UNORM);
    add_attr(offsetof(VertexSmokeFull, color), VK_FORMAT_R8G8B8A8_UNORM);
  } else if (program == Program::kPostProcess || program == Program::kObject) {
    // Normals, for distortion and reflections. Layouts without them
    // feed position (draws with them don't read it). The fourth
    // component is padding.
    if (layout == VertexLayout::kObjectFull) {
      add_attr(offsetof(VertexObjectFull, normal),
               VK_FORMAT_R16G16B16A16_SNORM);
    } else if (layout == VertexLayout::kObjectSplit) {
      add_attr(offsetof(VertexObjectSplitDynamic, normal),
               VK_FORMAT_R16G16B16A16_SNORM, 1);
    } else {
      add_attr(attrs[0].offset, attrs[0].format, attrs[0].binding);
    }
  } else if (program == Program::kFx) {
    // The fx program also takes uv2. Layouts without one feed it uv
    // (GL would feed a constant; nothing draws that way).
    attrs[2] = attrs[1];
    attrs[2].location = 2;
    if (layout == VertexLayout::kDualTextureFull) {
      attrs[2].offset = offsetof(VertexDualTextureFull, uv2);
    }
    attr_count = 3;
  }
  if (program == Program::kShield || program == Program::kPostProcess) {
    // These don't read uv; drop it (keeping a normal at location 2).
    attrs[1] = attrs[2];
    attr_count--;
  }
  vinput.vertexAttributeDescriptionCount = attr_count;
  vinput.pVertexAttributeDescriptions = attrs;

  VkPipelineInputAssemblyStateCreateInfo assembly{
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  assembly.topology = lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                            : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkPipelineViewportStateCreateInfo viewport{
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  viewport.viewportCount = 1;
  viewport.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo raster{
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo ms{
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = samples;

  VkPipelineDepthStencilStateCreateInfo ds{
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

  VkPipelineColorBlendAttachmentState blend_att{};
  blend_att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                             | VK_COLOR_COMPONENT_B_BIT
                             | VK_COLOR_COMPONENT_A_BIT;
  if (blend != BlendMode::kNone) {
    blend_att.blendEnable = VK_TRUE;
    VkBlendFactor src = blend == BlendMode::kPremult
                            ? VK_BLEND_FACTOR_ONE
                            : VK_BLEND_FACTOR_SRC_ALPHA;
    blend_att.srcColorBlendFactor = src;
    blend_att.srcAlphaBlendFactor = src;
    blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend_att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend_att.colorBlendOp = VK_BLEND_OP_ADD;
    blend_att.alphaBlendOp = VK_BLEND_OP_ADD;
  }
  // The history attachment (see ray_history_vk.cc) only takes writes
  // from draws that make history.
  VkPipelineColorBlendAttachmentState blend_atts[5] = {
      blend_att, {}, {}, {}, {}};
  constexpr VkColorComponentFlags kRGBA =
      VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
      | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  if (features & kObjectRayHistory) {
    blend_atts[1].colorWriteMask = kRGBA;
  }
  // The recording targets (see ray_surfaces_vk.cc) take writes from
  // opaque draws with the programs the world's opaque passes use, whose
  // builds for this write zeros where a draw doesn't reflect. Any other
  // opaque program would leave them be, which the trace mostly notices
  // by depth.
  bool record_writes =
      (reflect || bounce) && blend == BlendMode::kNone
      && (program == Program::kObject || program == Program::kSimple
          || program == Program::kColorize);
  if (record_writes) {
    blend_atts[2].colorWriteMask = reflect ? kRGBA : 0;
    blend_atts[3].colorWriteMask = kRGBA;
    blend_atts[4].colorWriteMask = bounce ? kRGBA : 0;
  }
  if (depth_only) {
    std::fill(std::begin(blend_atts), std::end(blend_atts),
              VkPipelineColorBlendAttachmentState{});
  }
  VkPipelineColorBlendStateCreateInfo cb{
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = bounce ? 5 : reflect ? 4 : history ? 2 : 1;
  cb.pAttachments = blend_atts;

  VkDynamicState dynamic_states[] = {
      VK_DYNAMIC_STATE_VIEWPORT,          VK_DYNAMIC_STATE_SCISSOR,
      VK_DYNAMIC_STATE_CULL_MODE,         VK_DYNAMIC_STATE_FRONT_FACE,
      VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
  VkPipelineDynamicStateCreateInfo dyn{
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dyn.dynamicStateCount = static_cast<uint32_t>(std::size(dynamic_states));
  dyn.pDynamicStates = dynamic_states;

  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  VkShaderModule vert = simple_vert_;
  VkShaderModule frag = simple_frag_;
  switch (program) {
    case Program::kSimple:
      if (record_writes) {
        frag = bounce ? simple_bounce_frags_[reflect ? 1 : 0]
                      : simple_reflect_frag_;
      }
      break;
    case Program::kObject:
      vert = object_vert_;
      if (bounce) {
        frag = object_bounce_frags_[(features & kObjectRayHistory) ? 1 : 0]
                                   [reflect ? 1 : 0];
      } else if (reflect) {
        frag = (features & kObjectRayHistory) ? object_history_reflect_frag_
                                              : object_reflect_frag_;
      } else {
        frag = (features & kObjectRayHistory) ? object_history_frag_
                                              : object_frag_;
      }
      break;
    case Program::kColorize:
      if (record_writes) {
        frag = bounce ? colorize_bounce_frags_[reflect ? 1 : 0]
                      : colorize_reflect_frag_;
      } else {
        frag = colorize_frag_;
      }
      break;
    case Program::kFx:
      vert = fx_vert_;
      frag = fx_frag_;
      break;
    case Program::kLayered:
      frag = layered_frag_;
      break;
    case Program::kSprite:
      vert = sprite_vert_;
      frag = sprite_frag_;
      break;
    case Program::kSmoke:
      vert = smoke_vert_;
      frag = smoke_frag_;
      break;
    case Program::kBlur:
      vert = blur_vert_;
      frag = (features & kBlurQuad) ? blur_quad_frag_ : blur_frag_;
      break;
    case Program::kPostProcess:
      vert = post_process_vert_;
      frag = post_process_frag_;
      break;
    case Program::kShield:
      vert = shield_vert_;
      frag = shield_frag_;
      break;
  }
  stages[0].module = vert;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  // Feature bits as specialization constants, bit i as constant i
  // (booleans are 32-bit), for both stages.
  // PipelineKey gives features 8 bits.
  static_assert(kFeatureBits <= 8);
  assert(features < (1u << kFeatureBits));
  VkBool32 spec_values[kFeatureBits]{};
  VkSpecializationMapEntry spec_entries[kFeatureBits]{};
  for (uint32_t i = 0; i < kFeatureBits; i++) {
    spec_values[i] = (features >> i) & 1u;
    spec_entries[i] = {i, i * static_cast<uint32_t>(sizeof(VkBool32)),
                       sizeof(VkBool32)};
  }
  // Shaders without these constants ignore them.
  VkSpecializationInfo spec{kFeatureBits, spec_entries, sizeof(spec_values),
                            spec_values};
  stages[0].pSpecializationInfo = &spec;
  stages[1].pSpecializationInfo = &spec;
  stages[1].module = frag;
  stages[1].pName = "main";

  VkPipelineRenderingCreateInfo rendering{
      VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  // A scope leaves the slots it has no use for empty.
  VkFormat color_formats[5] = {
      color_format, history ? kHistoryFormat : VK_FORMAT_UNDEFINED,
      reflect ? kReflectWeightFormat : VK_FORMAT_UNDEFINED,
      kReflectSurfaceFormat, kMaterialFormat};
  rendering.colorAttachmentCount = cb.attachmentCount;
  rendering.pColorAttachmentFormats = color_formats;
  rendering.depthAttachmentFormat = depth_format;

  VkGraphicsPipelineCreateInfo info{
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  info.pNext = &rendering;
  info.stageCount = depth_only ? 1 : 2;
  info.pStages = stages;
  info.pVertexInputState = &vinput;
  info.pInputAssemblyState = &assembly;
  info.pViewportState = &viewport;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &ms;
  info.pDepthStencilState = &ds;
  info.pColorBlendState = &cb;
  info.pDynamicState = &dyn;
  info.layout = pipeline_layout_;
  VkPipeline pipeline{};
  BA_VK_CHECK(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info,
                                        nullptr, &pipeline));
  pipelines_[key] = pipeline;
  return pipeline;
}

void RendererVK::DrawMesh_(VertexLayout layout, const BufferVK* vb0,
                           const BufferVK* vb1, const BufferVK* ib,
                           VkIndexType index_type, uint32_t element_count,
                           bool lines) {
  ray_draw_pending_ = false;
  ray_draw_moving_ = false;
  ray_draw_moved_ = false;
  // This draw's identity across frames, if its component has one.
  uint64_t motion_id = motion_id_;
  motion_id_ = 0;
  if (material_.skip || element_count == 0) {
    return;
  }
  // The depth prepass is for what writes depth. It can leave draws out,
  // as those after it still test and write depth themselves; mirrored
  // copies trace no rays, so they aren't worth it.
  bool in_prepass = depth_prepass_ != DepthPrepass::kOff
                    && material_.blend == BlendMode::kNone && !lines
                    && !drawing_reflection() && depth_testing_
                    && depth_writing_;
  bool depth_only = depth_prepass_ == DepthPrepass::kDrawing;
  if (depth_only && !in_prepass) {
    return;
  }
  if (!EnsureRenderingTo_(draw_target_)) {
    return;
  }
  VkFormat color_format = current_target_->color_image()->format;
  ImageVK* depth = current_target_->depth_image();
  VkFormat depth_format = depth ? depth->format : VK_FORMAT_UNDEFINED;
  VkSampleCountFlagBits samples = current_target_->samples();
  // The simple program does for depth alone: gl_Position is invariant in
  // the vertex shaders of the world's opaque draws, so they all come out
  // at the same depths. It also keeps these draws out of the ray scene,
  // the motion slots and the reflection view, which are for objects.
  Program program = depth_only ? Program::kSimple : material_.program;
  uint32_t features = depth_only ? 0 : material_.features;
  float motion_slot = 0.0f;
  // Only the main view's world goes into the scene (texture views have
  // their own worlds around the origin), and not its mirrored copy.
  // Reflection rays trace it too.
  bool record = false;
  if ((ray_features_ != 0 || reflections_active_ || bounce_active_)
      && program == Program::kObject && pass_ != nullptr
      && pass_->type() == RenderPass::Type::kBeautyPass
      && view_data() == main_view_data() && !drawing_reflection()) {
    features |= ray_features_;
    // Opaque triangles go into the scene too (see MeshDataVK::Draw).
    if (!lines && material_.blend == BlendMode::kNone) {
      ray_draw_pending_ = true;
      const Matrix44f& model_world =
          material_.world_space
              ? kMatrix44fIdentity
              : g_base->graphics_server->GetModelWorldMatrix();
      memcpy(ray_model_world_, model_world.m, sizeof(ray_model_world_));
      // Only these get reprojected, for the history they keep or for
      // the reflection targets.
      if (history_scope_) {
        features |= kObjectRayHistory;
      }
      if (bounce_scope_) {
        record = true;
        NoteSurfaceView_();
      }
      if (history_scope_ || reflect_scope_ || bounce_scope_) {
        motion_slot = MotionSlot_(motion_id, model_world);
      }
    }
  }
  // The frame's lights replace their blobs for every main-view object
  // draw that takes the light textures (reflections and background
  // passes included); only the ray-traced draws above trace shadows
  // toward them, and mirrored reflections skip facing.
  float light_flags = 0.0f;
  if (lights_active_ && program == Program::kObject
      && (features & kObjectLightShadow) && view_data() == main_view_data()) {
    features |= kObjectRayLights;
    if (!(features & (kObjectRayShadows | kObjectRayAO))
        || drawing_reflection()) {
      light_flags += 2.0f;
    }
    if (drawing_reflection()) {
      light_flags += 4.0f;
    }
  } else {
    features &= ~kObjectRayLights;
  }
  // Opaque reflecting object draws of the main view's world, in a scope
  // with the reflection targets, leave their cube map to the trace (see
  // ray_reflections_vk.cc); not its mirrored copy. Cube maps without a
  // bindless slot (none left) keep theirs.
  bool reflect_trace =
      reflect_scope_ && program == Program::kObject
      && (features & kObjectReflect) && material_.blend == BlendMode::kNone
      && !lines && view_data() == main_view_data() && !drawing_reflection()
      && (material_.texture_slots[kReflectionSlot] != 0
          || material_.sets[kReflectionSlot] == white_cube_set_);
  if (reflect_trace) {
    reflect_drawn_ = true;
    NoteSurfaceView_();
  }
  uint64_t key = PipelineKey(
      static_cast<int>(program), layout, static_cast<int>(material_.blend),
      lines, color_format, depth_format, samples, history_scope_,
      reflect_scope_, bounce_scope_, features);
  if (depth_only) {
    key |= uint64_t{1} << 62;
  }
  ApplyViewport_();
  // Nothing drawn yet, or something else drew in between.
  bool fresh = bound_pipeline_key_ == kNoPipeline;
  if (key != bound_pipeline_key_) {
    RecentPipelineVK& recent = recent_pipelines_[(key * 0x9E3779B97F4A7C15u)
                                                 >> (64 - kRecentPipelineBits)];
    if (recent.key != key) {
      recent = {key, GetPipeline_(key, program, layout, material_.blend, lines,
                                  color_format, depth_format, samples,
                                  history_scope_, reflect_scope_, bounce_scope_,
                                  features, depth_only)};
    }
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, recent.pipeline);
    bound_pipeline_key_ = key;
  }
  // Draws the prepass laid down have to pass at their own depth. Others
  // keep the usual compare.
  bool equal_depth = draw_at_equal_depth_ || (in_prepass && !depth_only);
  DynamicStateVK& bound = bound_dynamic_state_;
  if (fresh || dynamic_state_dirty_ || equal_depth != bound.equal_depth) {
    DynamicStateVK now;
    now.cull = VK_CULL_MODE_NONE;
    if (!material_.double_sided) {
      now.cull = draw_front_ ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
    }
    // See the class notes on orientation: offscreen targets are drawn
    // unflipped, which mirrors what counts as clockwise.
    now.front_face = current_target_->is_screen()
                         ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                         : VK_FRONT_FACE_CLOCKWISE;
    now.depth_test = depth_testing_;
    now.depth_write = depth_writing_;
    now.equal_depth = equal_depth;
    if (fresh || now.cull != bound.cull) {
      g_vk.cmd_set_cull_mode(cmd_, now.cull);
    }
    if (fresh || now.front_face != bound.front_face) {
      g_vk.cmd_set_front_face(cmd_, now.front_face);
    }
    if (fresh || now.depth_test != bound.depth_test) {
      g_vk.cmd_set_depth_test_enable(cmd_, now.depth_test);
    }
    if (fresh || now.depth_write != bound.depth_write) {
      g_vk.cmd_set_depth_write_enable(cmd_, now.depth_write);
    }
    if (fresh || now.equal_depth != bound.equal_depth) {
      g_vk.cmd_set_depth_compare_op(cmd_, now.equal_depth
                                              ? VK_COMPARE_OP_LESS_OR_EQUAL
                                              : VK_COMPARE_OP_LESS);
    }
    bound = now;
    dynamic_state_dirty_ = false;
  }
  bool object = program == Program::kObject;
  VkDescriptorSet sets[kSlotCount];
  std::copy_n(material_.sets, kSlotCount, sets);
  if (object) {
    sets[kVignetteSlot] =
        static_cast<RenderViewDataVK*>(view_data())->vignette_set;
  }
  for (auto& set : sets) {
    if (set == VK_NULL_HANDLE) {
      set = white_set_;
    }
  }
  uint32_t set_count = depth_only ? 0 : 1;
  switch (program) {
    case Program::kSimple:
      break;
    case Program::kObject:
      set_count = kReflectionSlot + 1;
      break;
    case Program::kColorize:
      set_count = kColorizeSlot + 1;
      break;
    case Program::kFx:
    case Program::kLayered:
      set_count = kMaskSlot + 1;
      break;
    case Program::kSprite:
    case Program::kShield:
      set_count = kDepthSlot + 1;
      break;
    case Program::kSmoke:
      set_count = kBlurSlot + 1;
      break;
    case Program::kBlur:
      break;
    case Program::kPostProcess:
      set_count = kSlotCount;
      break;
  }
  // Rebind from the first to the last changed one. (With one layout for
  // everything, that leaves the others bound.)
  uint32_t set_begin = 0;
  while (set_begin < set_count && sets[set_begin] == bound_sets_[set_begin]) {
    set_begin++;
  }
  while (set_count > set_begin
         && sets[set_count - 1] == bound_sets_[set_count - 1]) {
    set_count--;
  }
  if (set_begin < set_count) {
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipeline_layout_, set_begin, set_count - set_begin,
                            sets + set_begin, 0, nullptr);
    std::copy(sets + set_begin, sets + set_count, bound_sets_ + set_begin);
  }

  // GL-style matrices; the vertex shader remaps depth for Vulkan.
  auto* gs = g_base->graphics_server;
  PushConstants push{};
  memcpy(push.mvp, gs->GetModelViewProjectionMatrix().m, sizeof(push.mvp));
  memcpy(push.color, material_.color, sizeof(push.color));
  push.extra = material_.extra;
  if (object) {
    // Objects take on the view's tint (as in GL).
    for (int i = 0; i < 3; i++) {
      push.color[i] *= tint().v[i];
    }
    memcpy(push.extra.object.model_world,
           material_.world_space ? kMatrix44fIdentity.m
                                 : gs->GetModelWorldMatrix().m,
           sizeof(push.extra.object.model_world));
    // Where the shader finds this draw's motion (see MotionSlot_).
    push.extra.object.params[3] = motion_slot;
    push.extra.object.params[1] += light_flags;
    if (record) {
      push.extra.object.params[1] += 16.0f;
    }
    if (reflect_trace) {
      // See shaders/reflect_surface.glsl (PackReflectKind).
      push.extra.object.params[1] += 8.0f;
      push.extra.object.reflect[3] =
          static_cast<float>(material_.reflect_type)
          + 8.0f * static_cast<float>(material_.texture_slots[kReflectionSlot]);
    }
    BindFrameUniforms_();
  } else if (program == Program::kSprite) {
    memcpy(push.extra.sprite.cam_orient, gs->GetCamOrientMatrix().m,
           sizeof(push.extra.sprite.cam_orient));
  } else if (program == Program::kPostProcess) {
    memcpy(push.extra.post_process.model_view, gs->model_view_matrix().m,
           sizeof(push.extra.post_process.model_view));
  }
  // Push from the first to the last vec4 that changed.
  if (fresh) {
    bound_push_size_ = 0;
  }
  auto* push_bytes = reinterpret_cast<const uint8_t*>(&push);
  auto* bound_bytes = reinterpret_cast<uint8_t*>(&bound_push_);
  auto same = [push_bytes, bound_bytes](uint32_t at) {
    return memcmp(push_bytes + at, bound_bytes + at, 16) == 0;
  };
  uint32_t push_begin = 0;
  uint32_t push_end = PushSize_(program);
  while (push_begin < std::min(push_end, bound_push_size_)
         && same(push_begin)) {
    push_begin += 16;
  }
  while (push_end > push_begin && push_end <= bound_push_size_
         && same(push_end - 16)) {
    push_end -= 16;
  }
  if (push_begin < push_end) {
    vkCmdPushConstants(
        cmd_, pipeline_layout_,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, push_begin,
        push_end - push_begin, push_bytes + push_begin);
    memcpy(bound_bytes + push_begin, push_bytes + push_begin,
           push_end - push_begin);
    bound_push_size_ = std::max(bound_push_size_, push_end);
  }

  VkBuffer vbs[2]{vb0->buffer, vb1 ? vb1->buffer : VK_NULL_HANDLE};
  if (vbs[0] != bound_vertex_buffers_[0]
      || (vb1 && vbs[1] != bound_vertex_buffers_[1])) {
    VkDeviceSize offsets[2]{0, 0};
    vkCmdBindVertexBuffers(cmd_, 0, vb1 ? 2 : 1, vbs, offsets);
    bound_vertex_buffers_[0] = vbs[0];
    if (vb1) {
      bound_vertex_buffers_[1] = vbs[1];
    }
  }
  if (ib->buffer != bound_index_buffer_ || index_type != bound_index_type_) {
    vkCmdBindIndexBuffer(cmd_, ib->buffer, 0, index_type);
    bound_index_buffer_ = ib->buffer;
    bound_index_type_ = index_type;
  }
  // Only model data shares buffers, and it's all in this one layout.
  assert((vb0->offset == 0 || layout == VertexLayout::kObjectFull)
         && (vb1 == nullptr || vb1->offset == 0));
  auto first_index = static_cast<uint32_t>(
      ib->offset / (index_type == VK_INDEX_TYPE_UINT32 ? 4 : 2));
  auto first_vertex =
      static_cast<int32_t>(vb0->offset / sizeof(VertexObjectFull));
  vkCmdDrawIndexed(cmd_, element_count, 1, first_index, first_vertex, 0);
  stats()->draw_calls++;
}

auto RendererVK::TextureSet_(const TextureAsset* t) -> VkDescriptorSet {
  if (t == nullptr) {
    return white_set_;
  }
  auto* data = static_cast<TextureDataVK*>(t->renderer_data());
  assert(data == dynamic_cast<TextureDataVK*>(t->renderer_data()));
  if (data->render_view_id() != 0) {
    RenderViewRendererData* view = GetTextureViewData(data->render_view_id());
    if (view == nullptr || !view->output_render_target.exists()) {
      return white_set_;
    }
    return RenderTargetSet_(view->output_render_target.get());
  }
  return data->set() != VK_NULL_HANDLE ? data->set() : white_set_;
}

auto RendererVK::RenderTargetSet_(RenderTarget* t) -> VkDescriptorSet {
  auto* vt = static_cast<RenderTargetVK*>(t);
  assert(vt == dynamic_cast<RenderTargetVK*>(t));
  if (vt == nullptr || vt->is_screen()) {
    return white_set_;
  }
  return vt->set();
}

// How each shading type's arguments come out of a command buffer, and
// which of them our one pipeline family pays attention to. The command
// buffer keeps ints, floats and textures in separate streams, so all
// that matters for staying in step is how many of each get consumed.
namespace {
enum class TexSource : uint8_t { kNone, kFirst, kCamera, kSpecial };
struct ShadingInfo {
  uint8_t ints;
  uint8_t floats;
  uint8_t textures;
  /// Color floats to use (3 = opaque rgb, 4 = rgba), from the start.
  uint8_t color_floats;
  /// Whether int 0 says if blending is premultiplied.
  bool premult_from_int;
  /// Blending when not set by int 0: 0 none, 1 alpha, 2 premult.
  uint8_t blend;
  bool double_sided;
  bool skip;
  TexSource tex;
};
// clang-format off
constexpr ShadingInfo kShadingInfo[] = {
  // Per type: ints, floats, textures, color floats, premult from int,
  // blend, double-sided, skip, texture source.
  // SimpleColor
  {0, 3, 0, 3, false, 0, false, false, TexSource::kNone},
  // SimpleColorTransparent
  {1, 4, 0, 4, true, 1, false, false, TexSource::kNone},
  // SimpleColorTransparentDoubleSided
  {1, 4, 0, 4, true, 1, true, false, TexSource::kNone},
  // SimpleTexture
  {0, 0, 1, 0, false, 0, false, false, TexSource::kFirst},
  // SimpleTextureModulated
  {0, 3, 1, 3, false, 0, false, false, TexSource::kFirst},
  // SimpleTextureModulatedColorized
  {0, 12, 2, 3, false, 0, false, false, TexSource::kFirst},
  // SimpleTextureModulatedColorizedMasked
  {0, 16, 3, 4, false, 0, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparent
  {1, 4, 1, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransFlatness
  {1, 5, 1, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentDoubleSided
  {1, 4, 1, 4, true, 1, true, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentColorized
  {1, 13, 2, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentColorizedMasked
  {1, 16, 3, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentShadow
  {1, 13, 2, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTexModulatedTransShadowFlatness
  {1, 14, 2, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentGlow
  {1, 6, 1, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentGlowMaskUV2
  {1, 6, 2, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentUV2Fade
  {1, 4, 1, 4, true, 1, false, false, TexSource::kFirst},
  // SimpleTextureModulatedTransparentLayeredMask
  {0, 17, 2, 4, false, 2, false, false, TexSource::kFirst},
  // Object
  {0, 3, 1, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectTransparent
  {2, 4, 1, 4, true, 1, false, false, TexSource::kFirst},
  // ObjectLightShadowTransparent
  {3, 4, 1, 4, true, 1, false, false, TexSource::kFirst},
  // Special
  {1, 0, 0, 0, false, 2, false, false, TexSource::kSpecial},
  // Shield
  {0, 0, 0, 0, false, 2, true, false, TexSource::kNone},
  // ObjectReflect
  {1, 6, 2, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectReflectTransparent
  {2, 7, 2, 4, true, 1, false, false, TexSource::kFirst},
  // ObjectReflectAddTransparent
  {2, 10, 2, 4, true, 1, false, false, TexSource::kFirst},
  // ObjectLightShadow
  {2, 3, 1, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectLightShadowFacingRatio
  {1, 3, 1, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectLightShadowFacingRatioTransparent
  {3, 4, 1, 4, true, 1, false, false, TexSource::kFirst},
  // ObjectReflectLightShadow
  {2, 6, 2, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectReflectLightShadowTransparent
  {3, 7, 2, 4, true, 1, false, false, TexSource::kFirst},
  // ObjectReflectLightShadowDoubleSided
  {2, 6, 2, 3, false, 0, true, false, TexSource::kFirst},
  // ObjectReflectLightShadowColorized
  {1, 15, 3, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectReflectLightShadowAdd
  {1, 9, 2, 3, false, 0, false, false, TexSource::kFirst},
  // ObjectReflectLightShadowAddColorized
  {1, 18, 3, 3, false, 0, false, false, TexSource::kFirst},
  // Smoke
  {0, 4, 1, 4, false, 2, true, false, TexSource::kFirst},
  // SmokeOverlay
  {0, 4, 1, 4, false, 2, true, false, TexSource::kFirst},
  // PostProcess
  {0, 0, 0, 0, false, 0, false, false, TexSource::kCamera},
  // PostProcessEyes
  {0, 0, 0, 0, false, 0, false, false, TexSource::kCamera},
  // PostProcessNormalDistort
  {0, 1, 0, 0, false, 0, false, false, TexSource::kCamera},
  // Sprite
  {2, 4, 1, 4, false, 2, false, false, TexSource::kFirst},
};
// clang-format on
static_assert(std::size(kShadingInfo)
              == static_cast<size_t>(ShadingType::kCount));

// Shading types drawn with the object or colorize program, and where
// they keep the arguments those programs use, as indices into the ints
// and floats read for them (-1 for none): light/shadow type, world
// space, premultiplied add, add color, colorize colors, reflection
// color; then whether there's a colorize mask. A colorize mask, when there
// is one, is always texture 1, and a mask (colorize program) texture 2.
struct ProgramArgs {
  RendererVK::Program program;
  int8_t light_shadow_int;
  int8_t world_space_int;
  int8_t add_premult_int;
  /// Object: add color. Colorize: mask add multiplier.
  int8_t add_float;
  int8_t colorize_float;
  /// Object: reflection color. The cube map is the last texture.
  int8_t reflect_float;
  bool mask;
};
constexpr auto GetProgramArgs(ShadingType t) -> std::optional<ProgramArgs> {
  using P = RendererVK::Program;
  switch (t) {
    case ShadingType::kSimpleTextureModulatedColorized:
      return {{P::kColorize, -1, -1, -1, -1, 3, -1, false}};
    case ShadingType::kSimpleTextureModulatedColorizedMasked:
      return {{P::kColorize, -1, -1, -1, 13, 4, -1, true}};
    case ShadingType::kSimpleTextureModulatedTransparentColorized:
      return {{P::kColorize, -1, -1, -1, -1, 4, -1, false}};
    case ShadingType::kSimpleTextureModulatedTransparentColorizedMasked:
      return {{P::kColorize, -1, -1, -1, 13, 4, -1, true}};
    case ShadingType::kObject:
      return {{P::kObject, -1, -1, -1, -1, -1, -1, false}};
    case ShadingType::kObjectTransparent:
      return {{P::kObject, -1, -1, 1, -1, -1, -1, false}};
    case ShadingType::kObjectLightShadow:
      return {{P::kObject, 0, 1, -1, -1, -1, -1, false}};
    case ShadingType::kObjectLightShadowFacingRatio:
      return {{P::kObject, 0, -1, -1, -1, -1, -1, false}};
    case ShadingType::kObjectLightShadowTransparent:
    case ShadingType::kObjectLightShadowFacingRatioTransparent:
      return {{P::kObject, 2, -1, 1, -1, -1, -1, false}};
    case ShadingType::kObjectReflect:
      return {{P::kObject, -1, 0, -1, -1, -1, 3, false}};
    case ShadingType::kObjectReflectTransparent:
      return {{P::kObject, -1, -1, 1, -1, -1, 4, false}};
    case ShadingType::kObjectReflectAddTransparent:
      return {{P::kObject, -1, -1, 1, 4, -1, 7, false}};
    case ShadingType::kObjectReflectLightShadow:
    case ShadingType::kObjectReflectLightShadowDoubleSided:
      return {{P::kObject, 0, 1, -1, -1, -1, 3, false}};
    case ShadingType::kObjectReflectLightShadowTransparent:
      return {{P::kObject, 2, -1, 1, -1, -1, 4, false}};
    case ShadingType::kObjectReflectLightShadowColorized:
      return {{P::kObject, 0, -1, -1, -1, 6, 3, false}};
    case ShadingType::kObjectReflectLightShadowAdd:
      return {{P::kObject, 0, -1, -1, 3, -1, 6, false}};
    case ShadingType::kObjectReflectLightShadowAddColorized:
      return {{P::kObject, 0, -1, -1, 3, 9, 6, false}};
    default:
      return std::nullopt;
  }
}
}  // namespace

auto RendererVK::LightShadowSet_(LightShadowType type) -> VkDescriptorSet {
  switch (type) {
    case LightShadowType::kTerrain:
      return RenderTargetSet_(light_shadow_render_target());
    case LightShadowType::kObject:
      return RenderTargetSet_(light_render_target());
    default:
      return VK_NULL_HANDLE;
  }
}

void RendererVK::ReadExtraArgs_(ShadingType shading, const int* ints,
                                const float* floats,
                                const TextureAsset* const* textures,
                                Material* m) {
  // Float layouts are as RendererGL reads them: rgba color first.
  bool premult = m->blend == BlendMode::kPremult;
  auto& fx = m->extra.fx;
  // Shadow (offset x, y, blur, opacity), then shadow color and spread
  // and text glow; the shadow-flatness type has flatness in between.
  auto read_shadow = [&](int at, bool flatness) {
    fx.shadow_params[0] = floats[at];
    fx.shadow_params[1] = floats[at + 1];
    fx.shadow_params[2] = std::max(0.0f, floats[at + 2]);
    fx.shadow_params[3] = floats[at + 3] * 0.4f;
    int color_at = at + (flatness ? 5 : 4);
    std::copy_n(floats + color_at, 4, fx.shadow_color);
    float text_glow = floats[color_at + 4];
    if (text_glow > 0.0f) {
      // GL's text-glow program; it has no flatness.
      fx.misc[2] = text_glow;
      fx.mode[1] = 1.0f;
    } else if (flatness) {
      fx.misc[0] = floats[at + 4];
    }
    fx.mode[0] = 1.0f;
    SetMaterialTexture_(m, kMaskSlot, textures[1]);
    m->features |= kFxMaskUV2;
  };
  switch (shading) {
    case ShadingType::kSimpleTextureModulatedTransFlatness:
      m->program = Program::kFx;
      fx.misc[0] = floats[4];
      break;
    case ShadingType::kSimpleTextureModulatedTransparentShadow:
      m->program = Program::kFx;
      read_shadow(4, false);
      break;
    case ShadingType::kSimpleTexModulatedTransShadowFlatness:
      m->program = Program::kFx;
      read_shadow(4, true);
      break;
    case ShadingType::kSimpleTextureModulatedTransparentGlowMaskUV2:
      SetMaterialTexture_(m, kMaskSlot, textures[1]);
      m->features |= kFxMaskUV2;
      [[fallthrough]];
    case ShadingType::kSimpleTextureModulatedTransparentGlow:
      m->program = Program::kFx;
      fx.glow[0] = floats[4];
      fx.glow[1] = std::max(0.0f, floats[5]);
      fx.mode[2] = 1.0f;
      break;
    case ShadingType::kSimpleTextureModulatedTransparentUV2Fade:
      m->program = Program::kFx;
      fx.misc[3] = premult;
      fx.mode[3] = 1.0f;
      break;
    case ShadingType::kSprite:
      // ints: overlay, camera-aligned.
      m->program = Program::kSprite;
      m->extra.sprite.params[0] = ints[1] != 0;
      m->sets[kDepthSlot] = CameraDepthSet_();
      m->extra.sprite.params[1] =
          ints[0] != 0 && m->sets[kDepthSlot] != VK_NULL_HANDLE;
      return;
    case ShadingType::kSmoke:
      m->program = Program::kSmoke;
      return;
    case ShadingType::kSmokeOverlay: {
      m->program = Program::kSmoke;
      auto* view = static_cast<RenderViewDataVK*>(view_data());
      m->sets[kDepthSlot] = CameraDepthSet_();
      if (m->sets[kDepthSlot] == VK_NULL_HANDLE || view->blur_buffers.empty()) {
        m->skip = true;
        return;
      }
      m->sets[kBlurSlot] = RenderTargetSet_(view->blur_buffers.back().get());
      m->extra.smoke.params[0] = 1.0f;
      return;
    }
    case ShadingType::kShield:
      // Only drawn when there's a camera buffer depth to compare with.
      m->program = Program::kShield;
      m->sets[kDepthSlot] = CameraDepthSet_();
      m->skip = m->sets[kDepthSlot] == VK_NULL_HANDLE;
      return;
    case ShadingType::kPostProcess:
    case ShadingType::kPostProcessEyes:
      ReadPostProcessArgs_(shading, 0.0f, m);
      return;
    case ShadingType::kPostProcessNormalDistort:
      ReadPostProcessArgs_(shading, floats[0], m);
      return;
    case ShadingType::kSimpleTextureModulatedTransparentLayeredMask: {
      m->program = Program::kLayered;
      auto& l = m->extra.layered;
      std::copy_n(floats + 5, 4, l.underlay);
      std::copy_n(floats + 9, 4, l.layer1);
      std::copy_n(floats + 13, 4, l.layer2);
      l.params[0] = floats[4];
      l.params[1] = textures[0] && textures[0]->premultiplied();
      l.params[2] = textures[1] && textures[1]->premultiplied();
      SetMaterialTexture_(m, kMaskSlot, textures[1]);
      return;
    }
    default:
      return;
  }
  fx.misc[1] = premult;
}

auto RendererVK::CubeTextureSet_(const TextureAsset* t) -> VkDescriptorSet {
  if (t == nullptr || t->texture_type() != TextureType::kCubeMap) {
    return white_cube_set_;
  }
  auto* data = static_cast<TextureDataVK*>(t->renderer_data());
  assert(data == dynamic_cast<TextureDataVK*>(t->renderer_data()));
  return data->set() != VK_NULL_HANDLE ? data->set() : white_cube_set_;
}

auto RendererVK::TextureSlot_(TextureDataVK* data) -> uint32_t {
  return data == nullptr ? 0 : data->slot();
}

auto RendererVK::TextureSlotFor_(const TextureAsset* t) -> uint16_t {
  if (t == nullptr) {
    return 0;
  }
  auto* data = static_cast<TextureDataVK*>(t->renderer_data());
  assert(data == dynamic_cast<TextureDataVK*>(t->renderer_data()));
  // Texture views and cube maps have no 2D slot.
  if (data->render_view_id() != 0 || data->cube()) {
    return 0;
  }
  return static_cast<uint16_t>(TextureSlot_(data));
}

auto RendererVK::CubeTextureSlotFor_(const TextureAsset* t) -> uint16_t {
  if (t == nullptr || t->texture_type() != TextureType::kCubeMap) {
    return 0;
  }
  auto* data = static_cast<TextureDataVK*>(t->renderer_data());
  assert(data == dynamic_cast<TextureDataVK*>(t->renderer_data()));
  return data->cube() ? static_cast<uint16_t>(TextureSlot_(data)) : 0;
}

auto RendererVK::ReflectionTypeOf_(const TextureAsset* cube) -> uint8_t {
  if (cube == nullptr) {
    return kDefaultReflectionType;
  }
  auto* data = static_cast<TextureDataVK*>(cube->renderer_data());
  assert(data == dynamic_cast<TextureDataVK*>(cube->renderer_data()));
  return data->reflect_type();
}

void RendererVK::SetMaterialTexture_(Material* m, TextureSlot slot,
                                     const TextureAsset* t) {
  m->sets[slot] = TextureSet_(t);
  m->texture_slots[slot] = TextureSlotFor_(t);
}

void RendererVK::BindFrameUniforms_() {
  auto* gs = g_base->graphics_server;
  // The rest holds for the whole frame, but for the lights (see
  // SetViewLights).
  int light_shadow_state = gs->light_shadow_projection_matrix_state();
  int cam_pos_state = gs->cam_pos_state();
  if (uniforms_bound_ && light_shadow_state == uniforms_light_shadow_state_
      && cam_pos_state == uniforms_cam_pos_state_) {
    return;
  }
  uniforms_light_shadow_state_ = light_shadow_state;
  uniforms_cam_pos_state_ = cam_pos_state;
  FrameUniforms u{};
  memcpy(u.light_shadow_projection, gs->light_shadow_projection_matrix().m,
         sizeof(u.light_shadow_projection));
  const Vector3f& p = gs->cam_pos();
  u.cam_pos[0] = p.x;
  u.cam_pos[1] = p.y;
  u.cam_pos[2] = p.z;
  u.cam_pos[3] = 1.0f;
  if (ray_features_ != 0) {
    ComputeSunDirection_(u.sun_dir);
    u.ray_params[0] = 1.0f - ray_settings_.shadow_strength;
    u.ray_params[1] = ray_settings_.ao_strength;
    u.ray_params[2] = ray_settings_.ao_radius;
    u.ray_params[3] = static_cast<float>(ray_settings_.ao_rays);
    memcpy(u.prev_view_proj, view_proj_prev_.m, sizeof(u.prev_view_proj));
    u.prev_cam_pos[0] = cam_prev_.x;
    u.prev_cam_pos[1] = cam_prev_.y;
    u.prev_cam_pos[2] = cam_prev_.z;
    u.prev_cam_pos[3] = history_valid_ ? 1.0f : 0.0f;
    // History spans about 160ms.
    auto cap = [this](double seconds) {
      return static_cast<float>(
          std::clamp(seconds / history_frame_seconds_, 2.0, 16.0));
    };
    u.history[0] = static_cast<float>(frame_number_ % 64);
    u.history[1] = std::tan(ray_settings_.shadow_softness * 5.0f * 0.01745329f);
    u.history[2] = cap(0.16);
    u.history[3] = cap(0.16);
    u.history_size[0] = static_cast<float>(history_[0].width);
    u.history_size[1] = static_cast<float>(history_[0].height);
    // See SetDebugView. The later views are the traces' (see
    // ray_reflections_vk.cc); draws shade as usual under it.
    u.history_size[2] = static_cast<float>(
        debug_view_ >= kDebugViewReflections ? 0 : debug_view_);
    // The settled occlusion rays' place in their sequence, whose steps are
    // 1024ths.
    u.history_size[3] = static_cast<float>(frame_number_ % 1024);
    u.lights[0] = lights_active_ ? static_cast<float>(light_count_) : 0.0f;
  }
  if (uniforms_bound_ && memcmp(&u, &bound_uniforms_, sizeof(u)) == 0) {
    return;
  }
  FrameResources& frame = frames_[frame_slot_];
  if (frame.uniform_used + uniform_stride_ > kFrameUniformBytes) {
    // Hundreds of passes in a frame; keep the last values rather than
    // overwrite ones earlier draws still use.
    BA_LOG_ONCE(LogName::kBaGraphics, LogLevel::kWarning,
                "RendererVK: out of per-frame uniform space.");
    return;
  }
  memcpy(static_cast<uint8_t*>(frame.uniforms.mapped) + frame.uniform_used, &u,
         sizeof(u));
  vmaFlushAllocation(allocator_, frame.uniforms.allocation, frame.uniform_used,
                     sizeof(u));
  auto offset = static_cast<uint32_t>(frame.uniform_used);
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          pipeline_layout_, kFrameSet, 1, &frame.uniform_set, 1,
                          &offset);
  frame.uniform_used += uniform_stride_;
  bound_uniforms_ = u;
  uniforms_bound_ = true;
}

auto RendererVK::CameraDepthSet_() -> VkDescriptorSet {
  if (!has_camera_render_target()) {
    return VK_NULL_HANDLE;
  }
  return static_cast<RenderTargetVK*>(camera_render_target())->depth_set();
}

void RendererVK::ReadPostProcessArgs_(ShadingType shading, float distort,
                                      Material* m) {
  // As RendererGL::StandardPostProcessSetup_.
  auto* view = static_cast<RenderViewDataVK*>(view_data());
  m->sets[kDepthSlot] = CameraDepthSet_();
  const auto& blur = view->blur_buffers;
  if (m->sets[kDepthSlot] == VK_NULL_HANDLE || blur.empty()) {
    m->skip = true;
    return;
  }
  m->program = Program::kPostProcess;
  m->sets[kSlightBlurSlot] = RenderTargetSet_(blur[0].get());
  m->sets[kBlurSlot] = RenderTargetSet_(blur[blur.size() > 1 ? 1 : 0].get());
  m->sets[kBlurMoreSlot] = RenderTargetSet_(blur.back().get());
  auto& p = m->extra.post_process;
  p.params[0] = distort;
  if (g_base->graphics_server->quality() >= GraphicsQuality::kHigher) {
    m->features |= kPostProcessHigher;
  }
  if (shading == ShadingType::kPostProcessEyes) {
    m->features |= kPostProcessEyes;
  }
  p.eye_depth[0] = kBackingDepth3;
  p.eye_depth[1] = kBackingDepth4 - kBackingDepth3;

  // Depths inside the middle two values are sharp, so ranges
  // bracketing the whole depth buffer blur nothing. BA_DISABLE_DOF=1
  // is re-read each frame so automation can toggle it mid-run.
  RenderPass* beauty = pass_->frame_def()->beauty_pass();
  auto set_dof = [&p](float a, float b, float c, float d) {
    p.dof[0] = a;
    p.dof[1] = b;
    p.dof[2] = c;
    p.dof[3] = d;
  };
  auto dof_disable = g_core->platform->GetEnv("BA_DISABLE_DOF");
  const DepthOfField& dof =
      pass_->frame_def()->current_view()->depth_of_field();
  float near = dof_near_smoothed();
  float far = dof_far_smoothed();
  if ((dof_disable.has_value() && *dof_disable == "1")
      || dof.mode == DepthOfField::Mode::kOff) {
    set_dof(-2.0f, -1.0f, 2.0f, 3.0f);
  } else if (dof.mode == DepthOfField::Mode::kRange) {
    set_dof(GetZBufferValueForDistance(beauty, dof.blur_near),
            GetZBufferValueForDistance(beauty, dof.focus_near),
            GetZBufferValueForDistance(beauty, dof.focus_far),
            GetZBufferValueForDistance(beauty, dof.blur_far));
  } else if (pass_->frame_def()->orbiting()) {
    set_dof(GetZBufferValue(beauty, 0.80f * near),
            GetZBufferValue(beauty, 0.91f * near),
            GetZBufferValue(beauty, 1.01f * far),
            GetZBufferValue(beauty, 1.10f * far));
  } else {
    set_dof(GetZBufferValue(beauty, 0.93f * near),
            GetZBufferValue(beauty, 0.99f * near),
            GetZBufferValue(beauty, 1.03f * far),
            GetZBufferValue(beauty, 1.09f * far));
  }
}

void RendererVK::ReadShading_(RenderCommandBuffer* buffer) {
  auto shading = static_cast<ShadingType>(buffer->GetInt());
  BA_PRECONDITION(shading < ShadingType::kCount);
  const ShadingInfo& info = kShadingInfo[static_cast<int>(shading)];

  int ints[3]{};
  float floats[18]{};
  const TextureAsset* textures[3]{};
  for (int i = 0; i < info.ints; i++) {
    ints[i] = buffer->GetInt();
  }
  for (int i = 0; i < info.floats; i++) {
    floats[i] = buffer->GetFloat();
  }
  for (int i = 0; i < info.textures; i++) {
    textures[i] = buffer->GetTexture();
  }

  Material m;
  if (info.premult_from_int) {
    m.blend = ints[0] ? BlendMode::kPremult : BlendMode::kAlpha;
  } else {
    m.blend = static_cast<BlendMode>(info.blend);
  }
  m.double_sided = info.double_sided;
  m.skip = info.skip;
  if (info.color_floats >= 3) {
    m.color[0] = floats[0];
    m.color[1] = floats[1];
    m.color[2] = floats[2];
    m.color[3] = info.color_floats == 4 ? floats[3] : 1.0f;
  }
  switch (info.tex) {
    case TexSource::kNone:
      m.sets[kColorSlot] = white_set_;
      break;
    case TexSource::kFirst:
      SetMaterialTexture_(&m, kColorSlot, textures[0]);
      break;
    case TexSource::kCamera:
      m.sets[kColorSlot] = has_camera_render_target()
                               ? RenderTargetSet_(camera_render_target())
                               : white_set_;
      break;
    case TexSource::kSpecial: {
      auto source = static_cast<SpecialComponent::Source>(ints[0]);
      switch (source) {
        case SpecialComponent::Source::kLightBuffer:
          m.sets[kColorSlot] = RenderTargetSet_(light_render_target());
          break;
        case SpecialComponent::Source::kLightShadowBuffer:
          m.sets[kColorSlot] = RenderTargetSet_(light_shadow_render_target());
          break;
        default:
          m.skip = true;
          break;
      }
      break;
    }
  }
  if (auto args = GetProgramArgs(shading)) {
    m.program = args->program;
    auto& o = m.extra.object;
    // White colorize colors (and the white mask they get without a
    // colorize texture) change nothing.
    for (auto& c : o.colorize) {
      std::fill(std::begin(c), std::end(c), 1.0f);
    }
    if (args->add_float >= 0) {
      std::copy_n(floats + args->add_float, 3, o.add);
    }
    if (args->colorize_float >= 0) {
      for (int i = 0; i < 3; i++) {
        std::copy_n(floats + args->colorize_float + 3 * i, 3, o.colorize[i]);
      }
      SetMaterialTexture_(&m, kColorizeSlot, textures[1]);
    }
    if (args->program == Program::kObject) {
      if (args->light_shadow_int >= 0) {
        auto type = static_cast<LightShadowType>(ints[args->light_shadow_int]);
        m.sets[kLightShadowSlot] = LightShadowSet_(type);
        m.features |= kObjectLightShadow;
        // Lights are dimmer on objects (see LightDef::object_scale).
        o.params[1] = type == LightShadowType::kObject;
      }
      m.world_space =
          args->world_space_int >= 0 && ints[args->world_space_int] != 0;
      // Premultiplied add terms, transparent.
      o.params[0] = args->add_premult_int >= 0 && ints[args->add_premult_int];
      o.params[2] = m.blend != BlendMode::kNone;
      if (args->colorize_float >= 0) {
        m.features |= kObjectColorize;
      }
      if (shading == ShadingType::kObjectLightShadowFacingRatio
          || shading == ShadingType::kObjectLightShadowFacingRatioTransparent) {
        m.features |= kObjectFacingRatio;
      }
      // Reflections take on the tint and ambient color now, as GL's
      // SetReflectionMult does.
      m.sets[kReflectionSlot] = white_cube_set_;
      if (args->reflect_float >= 0) {
        for (int i = 0; i < 3; i++) {
          o.reflect[i] = floats[args->reflect_float + i] * tint().v[i]
                         * ambient_color().v[i];
        }
        const TextureAsset* cube = textures[info.textures - 1];
        m.sets[kReflectionSlot] = CubeTextureSet_(cube);
        m.texture_slots[kReflectionSlot] = CubeTextureSlotFor_(cube);
        m.reflect_type = ReflectionTypeOf_(cube);
        m.features |= kObjectReflect;
      }
    } else {
      // Colorize. GL's masked programs fade the mask's additive terms and
      // scale a straight mask by hand only under premultiplied blending.
      bool premult = m.blend == BlendMode::kPremult;
      if (args->mask) {
        SetMaterialTexture_(&m, kMaskSlot, textures[2]);
        m.features |= kColorizeMasked;
        o.params[0] = premult;
        o.params[1] = premult && textures[2] && !textures[2]->premultiplied();
      } else {
        m.sets[kMaskSlot] = neutral_mask_set_;
      }
    }
  } else {
    ReadExtraArgs_(shading, ints, floats, textures, &m);
  }
  bool cull_changed = m.double_sided != material_.double_sided;
  material_ = m;
  if (cull_changed) {
    dynamic_state_dirty_ = true;
  }
}

void RendererVK::ProcessRenderCommandBuffer(RenderCommandBuffer* buffer,
                                            const RenderPass& pass,
                                            RenderTarget* render_target) {
  auto* target = static_cast<RenderTargetVK*>(render_target);
  assert(target == dynamic_cast<RenderTargetVK*>(render_target));
  BeginFrameIfNeeded_();
  // Draws go here; we switch to it lazily on the first one.
  draw_target_ = target;
  pass_ = &pass;
  auto* gs = g_base->graphics_server;
  // Draws of a component with a motion key are numbered from it (see
  // RenderComponent::SetMotionKey); others get 0.
  motion_base_ = 0;
  motion_count_ = 0;
  auto next_motion_id = [this]() -> uint64_t {
    uint64_t id = 0;
    if (motion_base_ != 0 && (motion_base_ & 0xFF) + motion_count_ <= 0xFF) {
      id = motion_base_ + motion_count_;
    }
    motion_count_++;
    return id;
  };

  buffer->ReadBegin();
  RenderCommandBuffer::Command cmd;
  while ((cmd = buffer->GetCommand()) != RenderCommandBuffer::Command::kEnd) {
    switch (cmd) {
      case RenderCommandBuffer::Command::kEnd:
        break;
      case RenderCommandBuffer::Command::kShader:
        // A new component, or the same one after a config change (which
        // puts its key back after this).
        motion_base_ = 0;
        skip_light_blobs_ = false;
        ReadShading_(buffer);
        break;
      case RenderCommandBuffer::Command::kMotionKey: {
        auto low = static_cast<uint32_t>(buffer->GetInt());
        auto high = static_cast<uint32_t>(buffer->GetInt());
        motion_base_ = (static_cast<uint64_t>(high) << 32) | low;
        motion_count_ = 0;
        break;
      }
      case RenderCommandBuffer::Command::kLightBlobs:
        buffer->GetInt();
        // The shader lights with these instead (main view only; see
        // SetViewLights).
        skip_light_blobs_ = lights_active_ && view_data() == main_view_data();
        break;
      case RenderCommandBuffer::Command::kSimpleComponentInlineColor:
      case RenderCommandBuffer::Command::kObjectComponentInlineColor: {
        buffer->GetFloats(&material_.color[0], &material_.color[1],
                          &material_.color[2], &material_.color[3]);
        break;
      }
      case RenderCommandBuffer::Command::kObjectComponentInlineAddColor: {
        float r, g, b;
        buffer->GetFloats(&r, &g, &b);
        material_.extra.object.add[0] = r;
        material_.extra.object.add[1] = g;
        material_.extra.object.add[2] = b;
        break;
      }
      case RenderCommandBuffer::Command::kDrawMeshAsset: {
        int flags = buffer->GetInt();
        const MeshAsset* m = buffer->GetMesh();
        uint64_t motion_id = next_motion_id();
        if ((flags & kMeshDrawFlagNoReflection) && drawing_reflection()) {
          break;
        }
        motion_id_ = motion_id;
        static_cast<MeshAssetDataVK*>(m->renderer_data())->Draw();
        motion_id_ = 0;
        break;
      }
      case RenderCommandBuffer::Command::kDrawMeshAssetInstanced: {
        int flags = buffer->GetInt();
        const MeshAsset* m = buffer->GetMesh();
        int count;
        Matrix44f* mats = buffer->GetMatrices(&count);
        // Instances aren't told apart; they count as static.
        next_motion_id();
        if ((flags & kMeshDrawFlagNoReflection) && drawing_reflection()) {
          break;
        }
        auto* mesh = static_cast<MeshAssetDataVK*>(m->renderer_data());
        for (int i = 0; i < count; i++) {
          gs->PushTransform();
          gs->MultMatrix(mats[i]);
          mesh->Draw();
          gs->PopTransform();
        }
        break;
      }
      case RenderCommandBuffer::Command::kDrawMesh: {
        int flags = buffer->GetInt();
        auto* mesh = buffer->GetMeshRendererData<MeshDataVK>();
        uint64_t motion_id = next_motion_id();
        if (((flags & kMeshDrawFlagNoReflection) && drawing_reflection())
            || skip_light_blobs_) {
          break;
        }
        motion_id_ = motion_id;
        mesh->Draw((flags & kMeshDrawFlagLines) != 0);
        motion_id_ = 0;
        break;
      }
      case RenderCommandBuffer::Command::kDrawScreenQuad: {
        Matrix44f old_mv = gs->model_view_matrix();
        Matrix44f old_proj = gs->projection_matrix();
        gs->SetModelViewMatrix(kMatrix44fIdentity);
        gs->SetOrthoProjection(-1, 1, -1, 1, -1, 0.01f);
        if (pass.draws_flipped()) {
          FlipCullFace();
        }
        screen_mesh_->Draw(false);
        if (pass.draws_flipped()) {
          FlipCullFace();
        }
        gs->SetModelViewMatrix(old_mv);
        gs->SetProjectionMatrix(old_proj);
        break;
      }
      case RenderCommandBuffer::Command::kBeginDebugDrawTriangles:
      case RenderCommandBuffer::Command::kBeginDebugDrawLines:
      case RenderCommandBuffer::Command::kEndDebugDraw:
        // Debug drawing isn't supported here yet.
        break;
      case RenderCommandBuffer::Command::kDebugDrawVertex3: {
        float x, y, z;
        buffer->GetFloats(&x, &y, &z);
        break;
      }
      case RenderCommandBuffer::Command::kScissorPush: {
        Rect r;
        buffer->GetFloats(&r.l, &r.b, &r.r, &r.t);
        Vector3f bl = gs->model_view_matrix() * Vector3f(r.l, r.b, 0);
        Vector3f tr = gs->model_view_matrix() * Vector3f(r.r, r.t, 0);
        r.l = bl.x;
        r.b = bl.y;
        r.r = tr.x;
        r.t = tr.y;
        ScissorPush_(r);
        break;
      }
      case RenderCommandBuffer::Command::kScissorPop:
        ScissorPop_();
        break;
      case RenderCommandBuffer::Command::kPushTransform:
        gs->PushTransform();
        break;
      case RenderCommandBuffer::Command::kTranslate2: {
        float x, y;
        buffer->GetFloats(&x, &y);
        gs->Translate(Vector3f(x, y, 0));
        break;
      }
      case RenderCommandBuffer::Command::kTranslate3: {
        float x, y, z;
        buffer->GetFloats(&x, &y, &z);
        gs->Translate(Vector3f(x, y, z));
        break;
      }
      case RenderCommandBuffer::Command::kCursorTranslate: {
        float x, y;
        g_base->app_adapter->CursorPositionForDraw(&x, &y);
        gs->Translate(Vector3f(x, y, 0));
        break;
      }
      case RenderCommandBuffer::Command::kScale2: {
        float x, y;
        buffer->GetFloats(&x, &y);
        gs->scale(Vector3f(x, y, 1.0f));
        break;
      }
      case RenderCommandBuffer::Command::kScale3: {
        float x, y, z;
        buffer->GetFloats(&x, &y, &z);
        gs->scale(Vector3f(x, y, z));
        break;
      }
      case RenderCommandBuffer::Command::kScaleUniform: {
        float s = buffer->GetFloat();
        gs->scale(Vector3f(s, s, s));
        break;
      }
#if BA_VR_BUILD
      case RenderCommandBuffer::Command::kTransformToRightHand:
        VRTransformToRightHand();
        break;
      case RenderCommandBuffer::Command::kTransformToLeftHand:
        VRTransformToLeftHand();
        break;
      case RenderCommandBuffer::Command::kTransformToHead:
        VRTransformToHead();
        break;
#endif
      case RenderCommandBuffer::Command::kTranslateToProjectedPoint: {
        float x, y, z;
        buffer->GetFloats(&x, &y, &z);
        Vector3f t = pass.frame_def()->beauty_pass()->tex_project_matrix()
                     * Vector3f(x, y, z);
        gs->Translate(Vector3f(t.x * gs->screen_virtual_width(),
                               t.y * gs->screen_virtual_height(), 0));
        break;
      }
      case RenderCommandBuffer::Command::kRotate: {
        float angle, x, y, z;
        buffer->GetFloats(&angle, &x, &y, &z);
        gs->Rotate(angle, Vector3f(x, y, z));
        break;
      }
      case RenderCommandBuffer::Command::kMultMatrix:
        gs->MultMatrix(*(buffer->GetMatrix()));
        break;
      case RenderCommandBuffer::Command::kPopTransform:
        gs->PopTransform();
        break;
      case RenderCommandBuffer::Command::kFlipCullFace:
        FlipCullFace();
        break;
      default:
        throw Exception("Invalid command in render-command-buffer");
    }
  }
  assert(buffer->IsEmpty());
}

void RendererVK::BlitBuffer(RenderTarget* src_in, RenderTarget* dst_in,
                            bool depth, bool linear_interpolation,
                            bool force_shader_blit, bool invalidate_source) {
  auto* src = static_cast<RenderTargetVK*>(src_in);
  auto* dst = static_cast<RenderTargetVK*>(dst_in);
  BeginFrameIfNeeded_();
  EndRendering_();
  current_target_ = dst;
  ImageVK* src_img = src->color_image();
  ImageVK* dst_img = dst->color_image();
  if (src_img == nullptr || dst_img == nullptr) {
    return;
  }
  stats()->blits++;
  GPUMark_(src->samples() != VK_SAMPLE_COUNT_1_BIT ? "resolve" : "blit");
  if (src->samples() != VK_SAMPLE_COUNT_1_BIT) {
    ResolveMultisampled_(src, dst, depth, invalidate_source);
    return;
  }
  if (dst->is_screen() && !src->is_screen() && !swapchain_transfer_dst_) {
    BlitByDrawing_(src, dst);
    return;
  }

  Transition(cmd_, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  Transition(cmd_, dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  if (!dst->content_rect_is_full()) {
    VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd_, dst_img->image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                         &range);
    // The blit writes over part of what that cleared.
    ImageBarrier(cmd_, dst_img->image, range,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  }

  // Source rows run bottom-up unless it's the screen; flip as needed
  // so content lands upright in the destination.
  auto rows = [](RenderTargetVK* t, ImageVK* img, float b, float top,
                 int32_t* y0, int32_t* y1) {
    if (t->is_screen()) {
      *y0 = static_cast<int32_t>(static_cast<float>(img->height) - b);
      *y1 = static_cast<int32_t>(static_cast<float>(img->height) - top);
    } else {
      *y0 = static_cast<int32_t>(b);
      *y1 = static_cast<int32_t>(top);
    }
  };
  Rect dst_rect = dst->content_rect();
  VkImageBlit blit{};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.srcOffsets[0].x = 0;
  blit.srcOffsets[1].x = static_cast<int32_t>(src_img->width);
  rows(src, src_img, 0.0f, static_cast<float>(src_img->height),
       &blit.srcOffsets[0].y, &blit.srcOffsets[1].y);
  blit.dstOffsets[0].x = static_cast<int32_t>(dst_rect.l);
  blit.dstOffsets[1].x = static_cast<int32_t>(dst_rect.r);
  rows(dst, dst_img, dst_rect.b, dst_rect.t, &blit.dstOffsets[0].y,
       &blit.dstOffsets[1].y);
  blit.srcOffsets[1].z = blit.dstOffsets[1].z = 1;

  // Right after a window resize the frame was laid out for the old size
  // while the swapchain already has the new one; keep regions inside the
  // images (that one frame comes out a little squashed or stretched).
  auto clamp = [](VkOffset3D* o, const ImageVK* img) {
    o->x = std::clamp(o->x, 0, static_cast<int32_t>(img->width));
    o->y = std::clamp(o->y, 0, static_cast<int32_t>(img->height));
  };
  for (int i = 0; i < 2; i++) {
    clamp(&blit.srcOffsets[i], src_img);
    clamp(&blit.dstOffsets[i], dst_img);
  }
  bool empty = blit.dstOffsets[0].x == blit.dstOffsets[1].x
               || blit.dstOffsets[0].y == blit.dstOffsets[1].y
               || blit.srcOffsets[0].x == blit.srcOffsets[1].x
               || blit.srcOffsets[0].y == blit.srcOffsets[1].y;
  if (!empty) {
    vkCmdBlitImage(cmd_, src_img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &blit,
                   linear_interpolation ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
  }

  ImageVK* src_depth = src->depth_image();
  ImageVK* dst_depth = dst->depth_image();
  if (depth && src_depth && dst_depth && src->is_screen() == dst->is_screen()
      && src_depth->width == dst_depth->width
      && src_depth->height == dst_depth->height) {
    Transition(cmd_, src_depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    Transition(cmd_, dst_depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    copy.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    copy.extent = {src_depth->width, src_depth->height, 1};
    vkCmdCopyImage(cmd_, src_depth->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_depth->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &copy);
  }

  if (!src->is_screen()) {
    MakeReadable_(src);
  }
  if (!dst->is_screen()) {
    MakeReadable_(dst);
  }
}

// ---------------------------------------------------------------------------
// Simple state.

void RendererVK::SetDepthWriting(bool enable) {
  if (enable != depth_writing_) {
    depth_writing_ = enable;
    dynamic_state_dirty_ = true;
  }
}

void RendererVK::SetDepthTesting(bool enable) {
  if (enable != depth_testing_) {
    depth_testing_ = enable;
    dynamic_state_dirty_ = true;
  }
}

void RendererVK::SetDrawAtEqualDepth(bool enable) {
  if (enable != draw_at_equal_depth_) {
    draw_at_equal_depth_ = enable;
    dynamic_state_dirty_ = true;
  }
}

void RendererVK::SetDepthRange(float min, float max) {
  if (min != depth_range_min_ || max != depth_range_max_) {
    depth_range_min_ = min;
    depth_range_max_ = max;
    viewport_dirty_ = true;
  }
}

auto RendererVK::WantsDepthPrepass() -> bool {
  if (view_data() != main_view_data()) {
    return false;
  }
#if BA_DEBUG_BUILD
  // BA_VULKAN_PREPASS=0/1 (debug builds): never or always, for
  // comparing. Read each time, so tests can switch it while running.
  if (auto env = g_core->platform->GetEnv("BA_VULKAN_PREPASS")) {
    return *env != "0";
  }
#endif
  // Worth it only where hidden surfaces would trace rays from the object
  // shader. Reflections alone don't: they get traced after all this.
  return (ray_features_ & (kObjectRayShadows | kObjectRayAO)) != 0;
}

void RendererVK::SetDepthPrepass(DepthPrepass stage) {
  depth_prepass_ = stage;
  GPUMark_(stage == DepthPrepass::kDrawing ? "prepass" : "world");
}

void RendererVK::CameraOpaqueDone(FrameDef* frame_def) {
  // The main view's opaque world is in the camera target, and what its
  // draws recorded for the ray traced passes, if this frame has those (see
  // ray_surfaces_vk.cc).
  GPUMark_("world late");
  if (!surfaces_cleared_ || surfaces_used_) {
    return;
  }
  // Debug views show one thing alone: the later two are the traces' own,
  // and the others come from the draws.
  bool bounce = materials_cleared_
                && (debug_view_ == 0 || debug_view_ == kDebugViewBounce);
  bool reflect = reflect_cleared_
                 && (reflect_drawn_ || debug_view_ == kDebugViewReflections)
                 && debug_view_ != kDebugViewBounce;
  // Later scopes on the target go without the targets.
  surfaces_used_ = true;
  auto* target = static_cast<RenderTargetVK*>(HistoryTarget_());
  ImageVK* depth = target ? target->depth_image() : nullptr;
  // Nothing recorded, nothing to add.
  if (depth == nullptr || !surface_view_set_ || cmd_ == VK_NULL_HANDLE
      || !(bounce || reflect)) {
    return;
  }
  EndRendering_();
  if (bounce) {
    RunBounce_(target->color_image(), depth, target->content_rect());
  }
  if (reflect) {
    TraceReflections_(depth, target->samples(), target->content_rect());
  }
  // Those push constants in layouts of their own.
  bound_push_size_ = 0;
  // Back to drawing into the camera target, where the transparent
  // passes carry on, starting with the traced reflections.
  BeginRendering_(target, false, false, nullptr, false);
  if (reflect) {
    GPUMark_("reflect combine");
    CombineReflections_(target->color_image()->format, depth->format,
                        target->samples());
  }
  GPUMark_("world late");
}

void RendererVK::FlipCullFace() {
  draw_front_ = !draw_front_;
  dynamic_state_dirty_ = true;
}

void RendererVK::InvalidateFramebuffer(bool color, bool depth,
                                       bool target_read_framebuffer) {}

void RendererVK::PushGroupMarker(const char* label) {}
void RendererVK::PopGroupMarker() {}
void RendererVK::DrawDebug() {}
void RendererVK::CheckForErrors() {}
void RendererVK::UpdateVignetteTex_(bool force) {
  auto* view = static_cast<RenderViewDataVK*>(view_data());
  assert(view == dynamic_cast<RenderViewDataVK*>(view_data()));
  if (!force && view->vignette_set != VK_NULL_HANDLE
      && view->vignette_outer == vignette_outer()
      && view->vignette_inner == vignette_inner()) {
    return;
  }
  view->vignette_outer = vignette_outer();
  view->vignette_inner = vignette_inner();

  // Same falloff as RendererGL::UpdateVignetteTex_.
  constexpr int kSize = 64;
  auto channel = [](float v) {
    return std::clamp(255.0f * (1.0f - v), 0.0f, 255.0f);
  };
  float outer[3], inner[3];
  for (int i = 0; i < 3; i++) {
    outer[i] = channel(view->vignette_outer.v[i]);
    inner[i] = channel(view->vignette_inner.v[i]);
  }
  std::vector<uint8_t> pixels(kSize * kSize * 4);
  uint8_t* b = pixels.data();
  constexpr float kMaxC = 0.5f * 0.5f * 0.5f * 0.5f;
  for (int y = 0; y < kSize; y++) {
    float d3 = static_cast<float>(y) / (kSize - 1);
    float d4 = 1.0f - d3;
    for (int x = 0; x < kSize; x++) {
      float d1 = static_cast<float>(x) / (kSize - 1);
      float d2 = 1.0f - d1;
      float c = 1.0f - (d1 * d2 * d3 * d4) / kMaxC;
      c = std::clamp(0.5f * (c * c) + 0.5f * c, 0.0f, 1.0f);
      for (int i = 0; i < 3; i++) {
        b[i] = static_cast<uint8_t>(c * outer[i] + (1.0f - c) * inner[i]);
      }
      b[3] = 255;
      b += 4;
    }
  }

  // Frames in flight may still read the old one.
  FreeTextureSetDeferred(view->vignette_set);
  DestroyImageDeferred(&view->vignette);
  view->vignette = CreateRGBA8Image(kSize, kSize, pixels.data());
  view->vignette_set = AllocateTextureSet(
      view->vignette.view, GetSampler(TextureWrapping::kClamp,
                                      TextureWrapping::kClamp, false, true));
}
void RendererVK::GenerateCameraBufferBlurPasses() {
  // As RendererGL::GenerateCameraBufferBlurPasses: a chain of half-size
  // blurs of the camera buffer (plus a same-size extra at Higher).
  auto* view = static_cast<RenderViewDataVK*>(view_data());
  auto* cam = static_cast<RenderTargetVK*>(camera_render_target());
  assert(cam != nullptr);
  bool higher = g_base->graphics_server->quality() >= GraphicsQuality::kHigher;
  if (cam->physical_width() != view->blur_for_width
      || cam->physical_height() != view->blur_for_height
      || blur_res_count() != view->blur_for_count
      || view->blur_buffers.empty()) {
    view->blur_buffers.clear();
    view->blur_for_width = cam->physical_width();
    view->blur_for_height = cam->physical_height();
    view->blur_for_count = blur_res_count();
    auto w = static_cast<int>(view->blur_for_width);
    auto h = static_cast<int>(view->blur_for_height);
    for (int i = 0; i < blur_res_count() + (higher ? 1 : 0); i++) {
      if (i < blur_res_count()) {
        assert(w % 2 == 0 && h % 2 == 0);
        w /= 2;
        h /= 2;
      }
      view->blur_buffers.push_back(Object::New<RenderTarget, RenderTargetVK>(
          this, w, h, true, false, false, false));
    }
  }

  SetDepthWriting(false);
  SetDepthTesting(false);
  auto* gs = g_base->graphics_server;
  gs->ModelViewReset();
  gs->SetOrthoProjection(-1, 1, -1, 1, -1, 1);
  Material m;
  m.program = Program::kBlur;
  m.double_sided = true;
  RenderTargetVK* src = cam;
  for (auto& buffer : view->blur_buffers) {
    auto* dst = static_cast<RenderTargetVK*>(buffer.get());
    // The same-size extra spreads its taps wider.
    bool same_size = dst->physical_width() == src->physical_width();
    float scale = same_size ? 2.0f : 1.0f;
    m.features = blur_quads_ && !same_size ? kBlurQuad : 0;
    m.extra.blur.pixel_size[0] = scale / dst->physical_width();
    m.extra.blur.pixel_size[1] = scale / dst->physical_height();
    m.sets[kColorSlot] = src->set();
    material_ = m;
    dynamic_state_dirty_ = true;
    draw_target_ = dst;
    // The draw covers all of it, so last frame's isn't loaded.
    BeginRendering_(dst, true, false, nullptr, false);
    screen_mesh_->Draw(false);
    src = dst;
  }
}
void RendererVK::AttachmentBarrier_(ImageVK* image) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  LayoutUse(image->layout, &b.srcStageMask, &b.srcAccessMask);
  // Resolves read and write in the color output stage, even for depth.
  b.srcStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  b.srcAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
                     | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
  b.dstStageMask = b.srcStageMask;
  b.dstAccessMask = b.srcAccessMask;
  b.oldLayout = b.newLayout = image->layout;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image->image;
  b.subresourceRange = {image->aspect, 0, 1, 0, 1};
  if (gather_barriers_) {
    GatherBarrier_(b);
  } else {
    RecordBarriers(cmd_, &b, 1);
  }
}

void RendererVK::ResolveMultisampled_(RenderTargetVK* src, RenderTargetVK* dst,
                                      bool depth, bool invalidate_source) {
  ImageVK* src_color = src->color_image();
  ImageVK* dst_color = dst->color_image();
  // Only the camera's MSAA target gets here, into its same-size twin.
  BA_PRECONDITION(!dst->is_screen() && dst->samples() == VK_SAMPLE_COUNT_1_BIT
                  && src_color->width == dst_color->width
                  && src_color->height == dst_color->height);
  ImageVK* src_depth = depth ? src->depth_image() : nullptr;
  ImageVK* dst_depth = depth ? dst->depth_image() : nullptr;
  if (src_depth == nullptr || dst_depth == nullptr) {
    src_depth = dst_depth = nullptr;
  }

  AttachmentBarrier_(src_color);
  Transition(cmd_, dst_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  VkRenderingAttachmentInfo color_att{
      VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  color_att.imageView = src_color->view;
  color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  color_att.storeOp = invalidate_source ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                        : VK_ATTACHMENT_STORE_OP_STORE;
  color_att.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
  color_att.resolveImageView = dst_color->view;
  color_att.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

  VkRenderingAttachmentInfo depth_att{
      VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  if (src_depth != nullptr) {
    AttachmentBarrier_(src_depth);
    // The resolve writes depth in the color output stage, so the usual
    // depth-layout barrier doesn't cover it.
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    LayoutUse(dst_depth->layout, &b.srcStageMask, &b.srcAccessMask);
    b.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    b.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = dst_depth->layout;
    b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst_depth->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    g_vk.cmd_pipeline_barrier2(cmd_, &dep);
    dst_depth->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    depth_att.imageView = src_depth->view;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    depth_att.storeOp = color_att.storeOp;
    // Every device can resolve depth from sample 0.
    depth_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    depth_att.resolveImageView = dst_depth->view;
    depth_att.resolveImageLayout =
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  }

  // Ray tracing history drawn alongside gets averaged into this frame's
  // history image the same way.
  VkRenderingAttachmentInfo atts[2] = {
      color_att, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
  bool history = history_cleared_ && history_ms_.image != VK_NULL_HANDLE
                 && src == HistoryTarget_();
  if (history) {
    ImageVK* write = &history_[history_write_];
    AttachmentBarrier_(&history_ms_);
    Transition(cmd_, write, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    atts[1].imageView = history_ms_.view;
    atts[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[1].storeOp = color_att.storeOp;
    atts[1].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
    atts[1].resolveImageView = write->view;
    atts[1].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    history_wrote_ = true;
  }

  VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
  info.renderArea = {{0, 0}, {src_color->width, src_color->height}};
  info.layerCount = 1;
  info.colorAttachmentCount = history ? 2 : 1;
  info.pColorAttachments = atts;
  if (src_depth != nullptr) {
    info.pDepthAttachment = &depth_att;
  }
  g_vk.cmd_begin_rendering(cmd_, &info);
  g_vk.cmd_end_rendering(cmd_);
  if (invalidate_source) {
    src->depth_discarded = true;
  }

  if (dst_depth != nullptr) {
    // Back to readable, waiting on the resolve's writes.
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    b.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    VkImageLayout to = dst->depth_set() != VK_NULL_HANDLE
                           ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                           : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    LayoutUse(to, &b.dstStageMask, &b.dstAccessMask);
    b.oldLayout = dst_depth->layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst_depth->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    g_vk.cmd_pipeline_barrier2(cmd_, &dep);
    dst_depth->layout = to;
    // It now holds depth worth keeping.
    dst->depth_discarded = false;
  }
  Transition(cmd_, dst_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void RendererVK::BlitByDrawing_(RenderTargetVK* src, RenderTargetVK* dst) {
  Material saved_material = material_;
  bool saved_depth_testing = depth_testing_;
  bool saved_depth_writing = depth_writing_;
  RenderTargetVK* saved_draw_target = draw_target_;
  auto* gs = g_base->graphics_server;
  Matrix44f saved_mv = gs->model_view_matrix();
  Matrix44f saved_proj = gs->projection_matrix();

  draw_target_ = dst;
  dst->DrawBegin(true, 0.0f, 0.0f, 0.0f, 1.0f, false);
  SetDepthWriting(false);
  SetDepthTesting(false);
  gs->SetModelViewMatrix(kMatrix44fIdentity);
  gs->SetOrthoProjection(-1, 1, -1, 1, -1, 1);
  Material m;
  m.program = Program::kSimple;
  m.double_sided = true;
  m.sets[kColorSlot] = src->set();
  material_ = m;
  dynamic_state_dirty_ = true;
  screen_mesh_->Draw(false);
  EndRendering_();
  MakeReadable_(src);

  material_ = saved_material;
  dynamic_state_dirty_ = true;
  SetDepthTesting(saved_depth_testing);
  SetDepthWriting(saved_depth_writing);
  draw_target_ = saved_draw_target;
  gs->SetModelViewMatrix(saved_mv);
  gs->SetProjectionMatrix(saved_proj);
}

auto RendererVK::IsMSAAEnabled() const -> bool {
  return msaa_samples_ != VK_SAMPLE_COUNT_1_BIT;
}

void RendererVK::UpdateMSAAEnabled_() {
  // As RendererGL: an explicit request gets the most samples we can do
  // without exceeding it; auto means off on desktop.
  int requested = msaa_samples_requested();
  int samples = 1;
  if (requested != Graphics::kMSAASamplesAuto) {
    for (int s : msaa_sample_counts_) {
      if (s <= requested) {
        samples = s;
      }
    }
  }
  msaa_samples_ = static_cast<VkSampleCountFlagBits>(samples);
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                       "MSAA: " + std::to_string(requested)
                           + " sample(s) requested; using "
                           + std::to_string(samples) + ".");
}

auto RendererVK::GetMSAASampleCounts() -> std::vector<int> {
  return msaa_sample_counts_;
}
void RendererVK::VREyeRenderBegin() {}
void RendererVK::CardboardDisableScissor() {}
void RendererVK::CardboardEnableScissor() {}
#if BA_VR_BUILD
void RendererVK::VRSyncRenderStates() {}
#endif

auto RendererVK::GetAutoGraphicsQuality() -> GraphicsQuality {
  // As RendererGL on desktop: assume something speedy.
  return GraphicsQuality::kHigher;
}

auto RendererVK::GetAutoTextureQuality() -> TextureQuality {
  return TextureQuality::kHigh;
}

// ---------------------------------------------------------------------------
// Object creation.

auto RendererVK::NewRenderViewData() -> Object::Ref<RenderViewRendererData> {
  return Object::New<RenderViewRendererData, RenderViewDataVK>(this);
}

void RendererVK::LoadCurrentViewData() {}

auto RendererVK::NewScreenRenderTarget() -> RenderTarget* {
  return Object::NewDeferred<RenderTargetVK>(this);
}

auto RendererVK::NewFramebufferRenderTarget(int width, int height,
                                            bool linear_interp, bool depth,
                                            bool texture, bool depth_texture,
                                            bool high_quality, bool msaa,
                                            bool alpha)
    -> Object::Ref<RenderTarget> {
  return Object::New<RenderTarget, RenderTargetVK>(
      this, width, height, linear_interp, depth, depth_texture, alpha,
      msaa ? msaa_samples_ : VK_SAMPLE_COUNT_1_BIT);
}

auto RendererVK::NewMeshAssetData(const MeshAsset& mesh)
    -> Object::Ref<MeshAssetRendererData> {
  return Object::New<MeshAssetRendererData, MeshAssetDataVK>(mesh, this);
}

auto RendererVK::NewTextureData(const TextureAsset& texture)
    -> Object::Ref<TextureAssetRendererData> {
  return Object::New<TextureAssetRendererData, TextureDataVK>(texture, this);
}

static auto LayoutForMeshType(MeshDataType t) -> RendererVK::VertexLayout {
  switch (t) {
    case MeshDataType::kIndexedSimpleSplit:
      return RendererVK::VertexLayout::kSimpleSplit;
    case MeshDataType::kIndexedObjectSplit:
      return RendererVK::VertexLayout::kObjectSplit;
    case MeshDataType::kIndexedSimpleFull:
      return RendererVK::VertexLayout::kSimpleFull;
    case MeshDataType::kIndexedDualTextureFull:
      return RendererVK::VertexLayout::kDualTextureFull;
    case MeshDataType::kIndexedSmokeFull:
      return RendererVK::VertexLayout::kSmokeFull;
    case MeshDataType::kSprite:
      return RendererVK::VertexLayout::kSprite;
    default:
      throw Exception("Invalid meshdata type.");
  }
}

auto RendererVK::NewMeshData(MeshDataType t, MeshDrawType draw_type)
    -> MeshRendererData* {
  return new MeshDataVK(this, LayoutForMeshType(t));
}

void RendererVK::DeleteMeshData(MeshRendererData* data, MeshDataType t) {
  auto* m = static_cast<MeshDataVK*>(data);
  assert(m == dynamic_cast<MeshDataVK*>(data));
  delete m;
}

void RendererVK::UpdateMeshes(
    const std::vector<Object::Ref<MeshDataClientHandle>>& meshes,
    const std::vector<int8_t>& index_sizes,
    const std::vector<uint32_t>& index_draw_counts,
    const std::vector<Object::Ref<MeshBufferBase>>& buffers) {
  auto index_size = index_sizes.begin();
  auto index_draw_count = index_draw_counts.begin();
  auto buffer = buffers.begin();
  for (auto&& mesh : meshes) {
    MeshData* mesh_data = mesh->mesh_data;
    auto* m = static_cast<MeshDataVK*>(mesh_data->renderer_data());
    assert(m == dynamic_cast<MeshDataVK*>(mesh_data->renderer_data()));

    // Every mesh type starts with its index buffer.
    assert(buffer != buffers.end());
    if (*index_size == 4) {
      m->SetIndexData(static_cast<MeshIndexBuffer32*>(buffer->get()));
    } else {
      m->SetIndexData(static_cast<MeshIndexBuffer16*>(buffer->get()));
    }
    m->SetIndexDrawCount(*index_draw_count);
    index_size++;
    index_draw_count++;
    buffer++;

    switch (mesh_data->type()) {
      case MeshDataType::kIndexedSimpleSplit:
        m->SetVertexData(0, static_cast<MeshBuffer<VertexSimpleSplitStatic>*>(
                                (buffer++)->get()));
        m->SetVertexData(1, static_cast<MeshBuffer<VertexSimpleSplitDynamic>*>(
                                (buffer++)->get()));
        break;
      case MeshDataType::kIndexedObjectSplit:
        m->SetVertexData(0, static_cast<MeshBuffer<VertexObjectSplitStatic>*>(
                                (buffer++)->get()));
        m->SetVertexData(1, static_cast<MeshBuffer<VertexObjectSplitDynamic>*>(
                                (buffer++)->get()));
        break;
      case MeshDataType::kIndexedSimpleFull:
        m->SetVertexData(
            0, static_cast<MeshBuffer<VertexSimpleFull>*>((buffer++)->get()));
        break;
      case MeshDataType::kIndexedDualTextureFull:
        m->SetVertexData(0, static_cast<MeshBuffer<VertexDualTextureFull>*>(
                                (buffer++)->get()));
        break;
      case MeshDataType::kIndexedSmokeFull:
        m->SetVertexData(
            0, static_cast<MeshBuffer<VertexSmokeFull>*>((buffer++)->get()));
        break;
      case MeshDataType::kSprite:
        m->SetVertexData(
            0, static_cast<MeshBuffer<VertexSprite>*>((buffer++)->get()));
        break;
      default:
        throw Exception("Invalid meshdata type.");
    }
  }
  assert(buffer == buffers.end());
}

// ---------------------------------------------------------------------------
// Loading.

void RendererVK::Load() {
  assert(g_base->app_adapter->InGraphicsContext());
  assert(!data_loaded_);
  Renderer::Load();
  screen_mesh_ = std::make_unique<MeshDataVK>(this, VertexLayout::kSimpleFull);
  VertexSimpleFull v[] = {{{-1, -1, 0}, {0, 0}},
                          {{1, -1, 0}, {65535, 0}},
                          {{1, 1, 0}, {65535, 65535}},
                          {{-1, 1, 0}, {0, 65535}}};
  const uint16_t indices[] = {0, 1, 2, 0, 2, 3};
  MeshBuffer<VertexSimpleFull> vbuffer(4, v);
  vbuffer.state = 1;
  MeshIndexBuffer16 ibuffer(6, indices);
  ibuffer.state = 1;
  screen_mesh_->SetVertexData(0, &vbuffer);
  screen_mesh_->SetIndexData(&ibuffer);
  // Samplers depend on graphics quality, which may have changed.
  vkDeviceWaitIdle(device_);
  data_loaded_ = true;
}

void RendererVK::Unload() {
  assert(g_base->app_adapter->InGraphicsContext());
  assert(data_loaded_);
  EndFrame_();
  vkDeviceWaitIdle(device_);
  Renderer::Unload();
  screen_mesh_.reset();
  current_target_ = nullptr;
  draw_target_ = nullptr;
  data_loaded_ = false;
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
