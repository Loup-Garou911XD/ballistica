// Released under the MIT License. See LICENSE for details.
//
// Optional ray tracing for the Vulkan renderer: shadows and ambient
// occlusion for object draws, traced with VK_KHR_ray_query from the
// object fragment shader (see RendererVK's ray tracing notes and
// VULKAN.md). Needs a Vulkan 1.3 device with acceleration structures
// and ray queries; core 1.2 and 1.3 entry points get called directly.

#if BA_ENABLE_VULKAN

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "ballistica/base/app_adapter/app_adapter.h"
#include "ballistica/base/graphics/graphics_server.h"
#include "ballistica/base/graphics/vulkan/ray_pass_vk.h"
#include "ballistica/base/graphics/vulkan/renderer_vk.h"
#include "ballistica/base/graphics/vulkan/shaders_spv.h"
#include "ballistica/core/core.h"
#include "ballistica/core/logging/logging.h"
#include "ballistica/core/platform/platform.h"
#include "external/vulkan_memory_allocator/vk_mem_alloc.h"

namespace ballistica::base {

namespace {

// Extension entry points, loaded with the ray tracing resources.
struct RayEntryPoints {
  PFN_vkCreateAccelerationStructureKHR create{};
  PFN_vkDestroyAccelerationStructureKHR destroy{};
  PFN_vkGetAccelerationStructureBuildSizesKHR build_sizes{};
  PFN_vkCmdBuildAccelerationStructuresKHR cmd_build{};
  PFN_vkGetAccelerationStructureDeviceAddressKHR address{};
};
RayEntryPoints g_rt;

const char* const kRayExtensions[] = {
    VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
    VK_KHR_RAY_QUERY_EXTENSION_NAME,
    VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};

/// What reflections add: ray tracing pipelines (with descriptor
/// indexing, which is core in 1.2).
const char* const kReflectionExtension =
    VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME;

/// Meshes whose data changes more often than this get left out of the
/// scene rather than rebuilt every frame.
constexpr int kMaxRayRebuilds = 8;

/// The scene is built to trace fast and gets updated in place while its
/// instance count stays the same, which is far cheaper than building it.
/// Its boxes fit worse as things move about, so it's built in full again
/// after this many updates.
constexpr VkBuildAccelerationStructureFlagsKHR kSceneBuildFlags =
    VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR
    | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
constexpr int kMaxSceneRefits = 63;

/// An environment variable's on/off override, if it's set.
auto EnvToggle(const char* name) -> std::optional<bool> {
  auto env = g_core->platform->GetEnv(name);
  if (!env) {
    return std::nullopt;
  }
  return *env != "0";
}

void MemoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 dst_stage,
                   VkAccessFlags2 dst_access) {
  VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  barrier.srcStageMask =
      VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
  barrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  barrier.dstStageMask = dst_stage;
  barrier.dstAccessMask = dst_access;
  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.memoryBarrierCount = 1;
  dep.pMemoryBarriers = &barrier;
  vkCmdPipelineBarrier2(cmd, &dep);
}

/// The determinant of a GL-style matrix's upper 3x3: how much it scales
/// volumes, negative where it mirrors.
auto Determinant3x3(const float* m) -> float {
  return m[0] * (m[5] * m[10] - m[6] * m[9])
         - m[4] * (m[1] * m[10] - m[2] * m[9])
         + m[8] * (m[1] * m[6] - m[2] * m[5]);
}

}  // namespace

auto RendererVK::WantRayTracing_(std::vector<const char*>* extensions) -> bool {
  auto fail = [](const char* why) {
    g_core->logging->Log(LogName::kBaGraphics, LogLevel::kInfo,
                         std::string("Vulkan ray tracing unavailable: ") + why);
    return false;
  };
  // BA_VULKAN_RAY_TRACING=0 skips it all (against driver trouble).
  if (EnvToggle("BA_VULKAN_RAY_TRACING") == false) {
    return fail("turned off by BA_VULKAN_RAY_TRACING=0.");
  }
  if (!core13_) {
    return fail("needs a Vulkan 1.3 device.");
  }
  if (device_props_.limits.maxBoundDescriptorSets < kRaySet + 1) {
    return fail("too few descriptor sets.");
  }
  uint32_t count{};
  vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &count,
                                       nullptr);
  std::vector<VkExtensionProperties> exts(count);
  vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &count,
                                       exts.data());
  for (const char* name : kRayExtensions) {
    bool found = std::any_of(exts.begin(), exts.end(), [name](auto& e) {
      return strcmp(e.extensionName, name) == 0;
    });
    if (!found) {
      return fail("the device has no ray queries.");
    }
  }
  VkPhysicalDeviceRayQueryFeaturesKHR rq{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR as{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceVulkan12Features f12{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtp{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
  rtp.pNext = &rq;
  as.pNext = &rtp;
  f12.pNext = &as;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = &f12;
  vkGetPhysicalDeviceFeatures2(physical_device_, &f2);
  if (!rq.rayQuery || !as.accelerationStructure || !f12.bufferDeviceAddress) {
    return fail("the device has no ray queries.");
  }

  VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtp_props{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
  as_props.pNext = &rtp_props;
  VkPhysicalDeviceProperties2 p2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  p2.pNext = &as_props;
  vkGetPhysicalDeviceProperties2(physical_device_, &p2);
  ray_scratch_alignment_ = std::max<VkDeviceSize>(
      1, as_props.minAccelerationStructureScratchOffsetAlignment);

  extensions->insert(extensions->end(), std::begin(kRayExtensions),
                     std::end(kRayExtensions));
  // Reflections need more: pipelines, unbounded sampled image arrays
  // big enough for our textures, and write masks of their own for their
  // targets, in whatever the device offers.
  bool has_pipeline_ext = std::any_of(exts.begin(), exts.end(), [](auto& e) {
    return strcmp(e.extensionName, kReflectionExtension) == 0;
  });
  reflections_supported_ =
      has_pipeline_ext && rtp.rayTracingPipeline
      && rtp.rayTracingPipelineTraceRaysIndirect && f12.runtimeDescriptorArray
      && f12.shaderSampledImageArrayNonUniformIndexing
      && f12.descriptorBindingPartiallyBound
      && f12.descriptorBindingSampledImageUpdateAfterBind
      && f12.descriptorBindingUpdateUnusedWhilePending
      && rtp_props.maxRayRecursionDepth >= 1 && supports_independent_blend_
      && TextureArraysFit_();
  // Color bleeding draws to one target more than the four every device
  // has (see BeginRendering_), and keeps history in 16 bit integers.
  bounce_supported_ = reflections_supported_
                      && f2.features.shaderStorageImageExtendedFormats
                      && p2.properties.limits.maxColorAttachments >= 5
                      && p2.properties.limits.maxFragmentOutputAttachments >= 5;
  if (reflections_supported_) {
    extensions->push_back(kReflectionExtension);
  }
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kInfo,
                       std::string("Vulkan ray tracing available")
                           + (reflections_supported_ ? " with reflections" : "")
                           + ".");
  return true;
}

void RendererVK::SetRayTracingSettings(const RayTracingSettings& settings) {
  assert(g_base->app_adapter->InGraphicsContext());
  const RayTracingSettings old = ray_settings_;
  ray_settings_ = settings;
  static const auto shadows_env = EnvToggle("BA_VULKAN_RT_SHADOWS");
  static const auto ao_env = EnvToggle("BA_VULKAN_RT_AO");
  static const auto lights_env = EnvToggle("BA_VULKAN_RT_LIGHTS");
  ray_settings_.shadows = shadows_env.value_or(settings.shadows);
  ray_settings_.ao = ao_env.value_or(settings.ao);
  ray_settings_.lights = lights_env.value_or(settings.lights);
  static const auto reflections_env = EnvToggle("BA_VULKAN_RT_REFLECTIONS");
  ray_settings_.reflections = reflections_env.value_or(settings.reflections);
  static const auto bounce_env = EnvToggle("BA_VULKAN_RT_COLOR_BLEEDING");
  ray_settings_.bounce = bounce_env.value_or(settings.bounce);
  ray_settings_.bounce_strength =
      std::clamp(settings.bounce_strength, 0.0f, 3.0f);
  ray_settings_.bounce_range = std::clamp(settings.bounce_range, 0.5f, 6.0f);
  ray_settings_.shadow_strength =
      std::clamp(settings.shadow_strength, 0.0f, 1.0f);
  ray_settings_.ao_strength = std::clamp(settings.ao_strength, 0.0f, 1.0f);
  ray_settings_.ao_radius = std::clamp(settings.ao_radius, 0.1f, 4.0f);
  ray_settings_.ao_rays = std::clamp(settings.ao_rays, 1, 16);
  ray_settings_.shadow_softness =
      std::clamp(settings.shadow_softness, 0.0f, 1.0f);
  uint32_t features = 0;
  if (ray_tracing_) {
    features = (ray_settings_.shadows ? kObjectRayShadows : 0)
               | (ray_settings_.ao ? kObjectRayAO : 0)
               | (ray_settings_.lights ? kObjectRayLights : 0);
  }
  // Reflections' history has what rays hit as it was lit then, by the
  // sun's shadow and the ray traced lights. Drop it when that changes, or
  // the old light would fade out over the next frames (see SetLook, also
  // for why both flags). Nothing else here is in it: hits get no
  // occlusion, their shadow is always sharp, and it doesn't go by the
  // smoothing setting.
  if (ray_settings_.shadows != old.shadows
      || ray_settings_.shadow_strength != old.shadow_strength
      || ray_settings_.lights != old.lights) {
    reflect_wrote_ = reflect_history_valid_ = false;
    bounce_wrote_ = bounce_history_valid_ = false;
  }
  if (ray_settings_.bounce != old.bounce) {
    // Try again if there was no memory for it.
    bounce_no_memory_ = false;
  }
  if (ray_settings_.bounce_range != old.bounce_range) {
    bounce_wrote_ = bounce_history_valid_ = false;
  }
  bool reflections = ReflectionsWanted_();
  bool bounce = BounceWanted_();
  if (features != ray_features_ || reflections != reflections_on_
      || bounce != bounce_on_) {
    ray_features_ = features;
    reflections_on_ = reflections;
    bounce_on_ = bounce;
    g_core->logging->Log(
        LogName::kBaGraphics, LogLevel::kInfo,
        std::string("Vulkan ray-traced effects:")
            + (features & kObjectRayShadows ? " shadows" : "")
            + (features & kObjectRayAO ? " ambient-occlusion" : "")
            + (features & kObjectRayLights ? " lights" : "")
            + (reflections ? " reflections" : "")
            + (bounce ? " color-bleeding" : "")
            + (features == 0 && !reflections && !bounce ? " none" : "") + ".");
  }
}

auto RendererVK::CreateDeviceBuffer_(VkDeviceSize size,
                                     VkBufferUsageFlags usage) -> BufferVK {
  BufferVK out;
  VkBufferCreateInfo binfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  binfo.size = std::max<VkDeviceSize>(size, 4);
  binfo.usage = usage;
  VmaAllocationCreateInfo ainfo{};
  ainfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  BA_VK_CHECK(vmaCreateBuffer(allocator_, &binfo, &ainfo, &out.buffer,
                              &out.allocation, nullptr));
  out.size = binfo.size;
  out.address = BufferAddress_(out.buffer, usage);
  return out;
}

auto RendererVK::BufferAddress_(VkBuffer buffer, VkBufferUsageFlags usage) const
    -> VkDeviceAddress {
  if (!(usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)) {
    return 0;
  }
  VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
  info.buffer = buffer;
  return vkGetBufferDeviceAddress(device_, &info);
}

void RendererVK::ComputeSunDirection_(float* out) const {
  if (look_.sun_height) {
    float height = *look_.sun_height * kPi / 180.0f;
    float direction = look_.sun_direction * kPi / 180.0f;
    out[0] = cosf(height) * sinf(direction);
    out[1] = sinf(height);
    out[2] = -cosf(height) * cosf(direction);
    out[3] = 0.0f;
    return;
  }
  // The light/shadow pass's light, so ray-traced shadows fall the way
  // the engine's own do (see RenderPass::Render): its view is a pitch
  // about x then a heading about y, and the light is down its +z.
  float pitch = 80.0f;
  float heading = 0.0f;
  if (!shadow_ortho()) {
    pitch = light_pitch();
    heading = light_heading();
  }
  float p = pitch * kPi / 180.0f;
  float h = heading * kPi / 180.0f;
  out[0] = -cosf(p) * sinf(h);
  out[1] = sinf(p);
  out[2] = cosf(p) * cosf(h);
  out[3] = 0.0f;
}

void RendererVK::CreateRayResources_() {
  auto load = [this](auto* fn, const char* name) {
    auto p = vkGetDeviceProcAddr(device_, name);
    if (p == nullptr) {
      FatalError(std::string("Vulkan entry point missing: ") + name);
    }
    *fn = reinterpret_cast<std::remove_pointer_t<decltype(fn)>>(p);
  };
  load(&g_rt.create, "vkCreateAccelerationStructureKHR");
  load(&g_rt.destroy, "vkDestroyAccelerationStructureKHR");
  load(&g_rt.build_sizes, "vkGetAccelerationStructureBuildSizesKHR");
  load(&g_rt.cmd_build, "vkCmdBuildAccelerationStructuresKHR");
  load(&g_rt.address, "vkGetAccelerationStructureDeviceAddressKHR");
  if (reflections_supported_) {
    std::string missing;
    if (!LoadVulkanRayTracingPipelineFunctions(device_, &missing)) {
      FatalError("Vulkan entry points missing: " + missing);
    }
  }

  // The scene, and its instance table's rows (see ray_hit_data_vk.cc),
  // for object draws and the reflection trace (ray_reflections_vk.cc).
  VkDescriptorSetLayoutBinding bindings[2]{};
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  if (reflections_supported_) {
    bindings[0].stageFlags |= VK_SHADER_STAGE_RAYGEN_BIT_KHR
                              | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR
                              | VK_SHADER_STAGE_MISS_BIT_KHR
                              | VK_SHADER_STAGE_COMPUTE_BIT;
  }
  bindings[1] = bindings[0];
  bindings[1].binding = 1;
  bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  VkDescriptorSetLayoutCreateInfo linfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  linfo.bindingCount = 2;
  linfo.pBindings = bindings;
  BA_VK_CHECK(
      vkCreateDescriptorSetLayout(device_, &linfo, nullptr, &ray_set_layout_));
  VkDescriptorPoolSize psizes[2]{
      {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kFramesInFlight},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFramesInFlight}};
  VkDescriptorPoolCreateInfo poolinfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolinfo.maxSets = kFramesInFlight;
  poolinfo.poolSizeCount = 2;
  poolinfo.pPoolSizes = psizes;
  BA_VK_CHECK(vkCreateDescriptorPool(device_, &poolinfo, nullptr, &ray_pool_));
  for (auto& rf : ray_frames_) {
    VkDescriptorSetAllocateInfo ainfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ainfo.descriptorPool = ray_pool_;
    ainfo.descriptorSetCount = 1;
    ainfo.pSetLayouts = &ray_set_layout_;
    BA_VK_CHECK(vkAllocateDescriptorSets(device_, &ainfo, &rf.set));
  }
  // A typical game frame has a few hundred opaque object draws.
  ray_instances_wanted_ = 512;
}

void RendererVK::DestroyRayResources_() {
  for (auto& rf : ray_frames_) {
    if (rf.tlas != VK_NULL_HANDLE) {
      g_rt.destroy(device_, rf.tlas, nullptr);
    }
    DestroyBufferNow(&rf.tlas_buffer);
    DestroyBufferNow(&rf.instances);
    DestroyBufferNow(&rf.scratch);
    rf = RayFrameVK{};
  }
  for (auto& f : frames_) {
    DestroyBufferNow(&f.instance_rows);
  }
  vkDestroyDescriptorPool(device_, ray_pool_, nullptr);
  vkDestroyDescriptorSetLayout(device_, ray_set_layout_, nullptr);
}

void RendererVK::DestroyAccelerationStructure_(
    VkAccelerationStructureKHR handle) {
  g_rt.destroy(device_, handle, nullptr);
}

void RendererVK::BeginRayFrame_(VkCommandBuffer cmd) {
  RayFrameVK& rf = ray_frames_[frame_slot_];
  FrameResources& frame = frames_[frame_slot_];
  if (rf.capacity < ray_instances_wanted_) {
    // This slot's last frame is done, so nothing uses these any more.
    if (rf.tlas != VK_NULL_HANDLE) {
      g_rt.destroy(device_, rf.tlas, nullptr);
    }
    DestroyBufferNow(&rf.tlas_buffer);
    DestroyBufferNow(&rf.instances);
    DestroyBufferNow(&frame.instance_rows);
    rf.capacity = ray_instances_wanted_ + ray_instances_wanted_ / 2;
    rf.instances =
        CreateBuffer(rf.capacity * sizeof(VkAccelerationStructureInstanceKHR),
                     kRayInputUsage, nullptr);
    frame.instance_rows =
        CreateBuffer(rf.capacity * sizeof(RayInstanceGPU),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, nullptr);

    VkAccelerationStructureGeometryKHR geometry{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geometry.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    VkAccelerationStructureBuildGeometryInfoKHR info{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    info.flags = kSceneBuildFlags;
    info.geometryCount = 1;
    info.pGeometries = &geometry;
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    g_rt.build_sizes(device_, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                     &info, &rf.capacity, &sizes);
    rf.tlas_buffer = CreateDeviceBuffer_(
        sizes.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR
            | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    VkAccelerationStructureCreateInfoKHR cinfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    cinfo.buffer = rf.tlas_buffer.buffer;
    cinfo.size = sizes.accelerationStructureSize;
    cinfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    BA_VK_CHECK(g_rt.create(device_, &cinfo, nullptr, &rf.tlas));
    rf.built_count.reset();

    VkWriteDescriptorSetAccelerationStructureKHR as_write{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    as_write.accelerationStructureCount = 1;
    as_write.pAccelerationStructures = &rf.tlas;
    VkDescriptorBufferInfo rows{frame.instance_rows.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                   {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    writes[0].pNext = &as_write;
    writes[0].dstSet = rf.set;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[1].dstSet = rf.set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &rows;
    vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
  }
  rf.count = 0;
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          pipeline_layout_, kRaySet, 1, &rf.set, 0, nullptr);
}

void RendererVK::DestroyRayMesh_(RayMeshVK* mesh) {
  if (mesh->blas != VK_NULL_HANDLE) {
    // The buffer goes after the structure in the same deferred batch.
    DeferredDelete d{frame_number_};
    d.acceleration_structure = mesh->blas;
    deferred_deletes_.push_back(d);
    mesh->blas = VK_NULL_HANDLE;
  }
  DestroyBufferDeferred(&mesh->buffer);
  mesh->address = 0;
}

auto RendererVK::IsDegenerate_(const float* model_world) -> bool {
  // A uniform scale of a ten thousandth, far too small to see. Well above
  // where inverting it runs out of float range. (NaNs count too.)
  return !(std::abs(Determinant3x3(model_world)) > 1e-12f);
}

void RendererVK::AddRayInstance_(RayMeshVK* mesh,
                                 const RayGeometryVK& geometry) {
  if (mesh->left_out || geometry.positions == nullptr
      || geometry.indices == nullptr || geometry.stride == 0
      || geometry.index_count < 3 || geometry.vertex_count == 0) {
    return;
  }
  // Vulkan wants instance transforms to have an inverse, and there's
  // nothing to hit. Rows and instances are only numbered below, so nothing
  // misses this one.
  if (IsDegenerate_(ray_model_world_)) {
    return;
  }
  // Rays hitting things that moved since last frame get less history
  // (see ray_history_vk.cc): moved draws, and meshes whose data changed.
  // The instance's row says so.
  bool moving = ray_draw_moving_;
  if (mesh->blas == VK_NULL_HANDLE || mesh->version != geometry.version) {
    moving = moving || mesh->blas != VK_NULL_HANDLE;
    if (mesh->blas != VK_NULL_HANDLE) {
      DestroyRayMesh_(mesh);
      if (++mesh->rebuilds > kMaxRayRebuilds) {
        mesh->left_out = true;
        return;
      }
    }
    RayBuildVK build;
    VkAccelerationStructureGeometryKHR& g = build.geometry;
    g.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    auto& tri = g.geometry.triangles;
    tri.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    tri.vertexData.deviceAddress = geometry.positions->address;
    tri.vertexStride = geometry.stride;
    tri.maxVertex = geometry.vertex_count - 1;
    tri.indexType = geometry.index_type;
    tri.indexData.deviceAddress = geometry.indices->address;
    build.primitive_count = geometry.index_count / 3;

    VkAccelerationStructureBuildGeometryInfoKHR info{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    info.geometryCount = 1;
    info.pGeometries = &g;
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    g_rt.build_sizes(device_, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                     &info, &build.primitive_count, &sizes);
    build.scratch_size = sizes.buildScratchSize;
    mesh->buffer = CreateDeviceBuffer_(
        sizes.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR
            | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    VkAccelerationStructureCreateInfoKHR cinfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    cinfo.buffer = mesh->buffer.buffer;
    cinfo.size = sizes.accelerationStructureSize;
    cinfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    BA_VK_CHECK(g_rt.create(device_, &cinfo, nullptr, &mesh->blas));
    VkAccelerationStructureDeviceAddressInfoKHR ainfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ainfo.accelerationStructure = mesh->blas;
    mesh->address = g_rt.address(device_, &ainfo);
    mesh->version = geometry.version;
    build.blas = mesh->blas;
    ray_builds_.push_back(build);
  }

  if (moving) {
    ray_moving_frame_ = frame_number_;
  }

  RayFrameVK& rf = ray_frames_[frame_slot_];
  if (rf.count < rf.capacity) {
    VkAccelerationStructureInstanceKHR instance{};
    // GL's column-major 4x4 to Vulkan's row-major 3x4.
    for (int row = 0; row < 3; row++) {
      for (int col = 0; col < 4; col++) {
        instance.transform.matrix[row][col] = ray_model_world_[col * 4 + row];
      }
    }
    // Shaders find the instance's row (what the ray hit) by this.
    instance.instanceCustomIndex = rf.count;
    // Shadow and occlusion rays can go for just what moved.
    instance.mask = kRayMaskStill;
    if (moving || ray_draw_moved_) {
      instance.mask |= kRayMaskMoved;
      AddMovedBox_(geometry);
    }
    // Reflection rays cull what drawing culls (shadow and occlusion rays
    // hit both sides). Facing goes by the mesh's own winding, whatever
    // the transform; mirroring ones come with flipped culling. (What GL
    // calls counterclockwise is Vulkan rays' clockwise, their default.)
    bool mirrored = Determinant3x3(ray_model_world_) < 0.0f;
    if (material_.double_sided) {
      instance.flags =
          VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    } else if (draw_front_ == mirrored) {
      instance.flags =
          VK_GEOMETRY_INSTANCE_TRIANGLE_FRONT_COUNTERCLOCKWISE_BIT_KHR;
    }
    instance.accelerationStructureReference = mesh->address;
    memcpy(static_cast<VkAccelerationStructureInstanceKHR*>(rf.instances.mapped)
               + rf.count,
           &instance, sizeof(instance));
    RayInstanceGPU row;
    FillRayInstanceRow_(geometry, moving, &row);
    memcpy(
        static_cast<RayInstanceGPU*>(frames_[frame_slot_].instance_rows.mapped)
            + rf.count,
        &row, sizeof(row));
  }
  // Past capacity, count on: the next frame in this slot grows to fit.
  rf.count++;
}

void RendererVK::AddMovedBox_(const RayGeometryVK& geometry) {
  const float* m = ray_model_world_;
  float lo[3];
  float hi[3];
  for (int a = 0; a < 3; a++) {
    lo[a] = hi[a] = m[12 + a];
    for (int c = 0; c < 3; c++) {
      float p = m[c * 4 + a] * geometry.lo[c];
      float q = m[c * 4 + a] * geometry.hi[c];
      lo[a] += std::min(p, q);
      hi[a] += std::max(p, q);
    }
  }
  if (std::equal(geometry.lo, geometry.lo + 3, geometry.hi)) {
    // No bounds, so it could be anywhere.
    std::fill_n(lo, 3, -1e6f);
    std::fill_n(hi, 3, 1e6f);
  }
  // Into the box whose area from above grows least, or a new one where
  // that's by more than about a character's.
  MovedBoxVK* best = nullptr;
  float best_growth = 1.0f;
  for (auto& b : moved_boxes_) {
    if (b.lo[0] > b.hi[0]) {
      if (best == nullptr || best_growth > 1.0f) {
        best = &b;
      }
      break;
    }
    float growth = (std::max(b.hi[0], hi[0]) - std::min(b.lo[0], lo[0]))
                       * (std::max(b.hi[2], hi[2]) - std::min(b.lo[2], lo[2]))
                   - (b.hi[0] - b.lo[0]) * (b.hi[2] - b.lo[2]);
    if (best == nullptr || growth < best_growth) {
      best_growth = growth;
      best = &b;
    }
  }
  for (int a = 0; a < 3; a++) {
    best->lo[a] = std::min(best->lo[a], lo[a]);
    best->hi[a] = std::max(best->hi[a], hi[a]);
  }
  moved_boxes_[0].lo[3] = std::max(moved_boxes_[0].lo[3], hi[1]);
}

void RendererVK::BuildRayStructures_() {
  RayFrameVK& rf = ray_frames_[frame_slot_];
  ray_instances_wanted_ = std::max(ray_instances_wanted_, rf.count);
  uint32_t count = std::min(rf.count, rf.capacity);
  // With no effects on, scenes stay empty; an empty one needs no
  // rebuilding.
  if (count == 0 && rf.built_count == 0u) {
    assert(ray_builds_.empty());
    return;
  }
  // (Asked for only now, so idle frames submit no upload commands.)
  VkCommandBuffer cmd = UploadCommands();
  // An update may change everything about the instances (which meshes
  // they use included) except how many there are.
  bool refit =
      count > 0 && rf.built_count == count && rf.refits < kMaxSceneRefits;
  rf.refits = refit ? rf.refits + 1 : 0;
  rf.built_count = count;

  // Each build gets its own scratch region, so they can run together.
  std::vector<VkDeviceSize> offsets(ray_builds_.size());
  VkDeviceSize total{};
  for (size_t i = 0; i < ray_builds_.size(); i++) {
    offsets[i] = total;
    total =
        AlignUp(total + ray_builds_[i].scratch_size, ray_scratch_alignment_);
  }
  VkAccelerationStructureGeometryKHR tlas_geometry{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
  tlas_geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
  tlas_geometry.geometry.instances.sType =
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
  tlas_geometry.geometry.instances.data.deviceAddress = rf.instances.address;
  VkAccelerationStructureBuildGeometryInfoKHR tlas_info{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
  tlas_info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
  tlas_info.flags = kSceneBuildFlags;
  tlas_info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  tlas_info.dstAccelerationStructure = rf.tlas;
  if (refit) {
    tlas_info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    tlas_info.srcAccelerationStructure = rf.tlas;
  }
  tlas_info.geometryCount = 1;
  tlas_info.pGeometries = &tlas_geometry;
  VkDeviceSize tlas_scratch = rf.update_scratch_size;
  if (!refit) {
    // (Asking the driver takes several microseconds.)
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    g_rt.build_sizes(device_, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                     &tlas_info, &count, &sizes);
    tlas_scratch = sizes.buildScratchSize;
    rf.update_scratch_size = sizes.updateScratchSize;
  }
  VkDeviceSize tlas_offset = total;
  total += tlas_scratch + ray_scratch_alignment_;
  if (rf.scratch.size < total) {
    DestroyBufferDeferred(&rf.scratch);
    rf.scratch = CreateDeviceBuffer_(
        total + total / 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                               | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
  }
  VkDeviceAddress scratch = AlignUp(rf.scratch.address, ray_scratch_alignment_);

  if (!ray_builds_.empty()) {
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos(
        ray_builds_.size());
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges(
        ray_builds_.size());
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> range_ptrs(
        ray_builds_.size());
    for (size_t i = 0; i < ray_builds_.size(); i++) {
      auto& info = infos[i];
      info.sType =
          VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
      info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
      info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      info.dstAccelerationStructure = ray_builds_[i].blas;
      info.geometryCount = 1;
      info.pGeometries = &ray_builds_[i].geometry;
      info.scratchData.deviceAddress = scratch + offsets[i];
      ranges[i] = {ray_builds_[i].primitive_count, 0, 0, 0};
      range_ptrs[i] = &ranges[i];
    }
    g_rt.cmd_build(cmd, static_cast<uint32_t>(infos.size()), infos.data(),
                   range_ptrs.data());
  }
  if (!ray_builds_.empty() || refit) {
    // The top level reads what the bottom levels wrote, and an update
    // what this slot's last build did.
    MemoryBarrier(cmd, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                  VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR
                      | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    ray_builds_.clear();
  }

  vmaFlushAllocation(allocator_, rf.instances.allocation, 0,
                     count * sizeof(VkAccelerationStructureInstanceKHR));
  vmaFlushAllocation(allocator_, frames_[frame_slot_].instance_rows.allocation,
                     0, count * sizeof(RayInstanceGPU));
  tlas_info.scratchData.deviceAddress = scratch + tlas_offset;
  VkAccelerationStructureBuildRangeInfoKHR range{count, 0, 0, 0};
  const VkAccelerationStructureBuildRangeInfoKHR* range_ptr = &range;
  g_rt.cmd_build(cmd, 1, &tlas_info, &range_ptr);
  // The frame's fragment shaders trace against it, as does the
  // reflection trace.
  MemoryBarrier(cmd,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                    | (reflections_supported_
                           ? VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR
                                 | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                           : VK_PIPELINE_STAGE_2_NONE),
                VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
}

auto RendererVK::CreateRayPipeline_(const char* label, const uint32_t* rgen,
                                    size_t rgen_size, VkPipelineLayout layout,
                                    RayPipelineVK* out) -> bool {
  auto fail = [label, out](const std::string& why) {
    out->failed = true;
    g_core->logging->Log(
        LogName::kBaGraphics, LogLevel::kWarning,
        std::string(label) + ": " + why + "; leaving them off in this mode.");
    return false;
  };
  VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtp{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 p2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  p2.pNext = &rtp;
  vkGetPhysicalDeviceProperties2(physical_device_, &p2);
  if (rtp.maxRayRecursionDepth < 1 || rtp.shaderGroupHandleSize == 0) {
    return fail("no usable ray tracing pipelines");
  }

  auto make_module = [this](const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = size;
    info.pCode = code;
    VkShaderModule m{};
    BA_VK_CHECK(vkCreateShaderModule(device_, &info, nullptr, &m));
    return m;
  };
  VkShaderModule modules[3]{
      make_module(rgen, rgen_size),
      make_module(kVkShaderReflectRmiss, sizeof(kVkShaderReflectRmiss)),
      make_module(kVkShaderReflectRchit, sizeof(kVkShaderReflectRchit))};
  VkShaderStageFlagBits stage_bits[3]{VK_SHADER_STAGE_RAYGEN_BIT_KHR,
                                      VK_SHADER_STAGE_MISS_BIT_KHR,
                                      VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
  VkPipelineShaderStageCreateInfo stages[3]{};
  for (int s = 0; s < 3; s++) {
    stages[s].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[s].stage = stage_bits[s];
    stages[s].module = modules[s];
    stages[s].pName = "main";
  }
  // Groups: ray generation 0, miss 1, hit group 2 (closest hit).
  constexpr uint32_t kGroups = 3;
  VkRayTracingShaderGroupCreateInfoKHR groups[kGroups]{};
  for (uint32_t g = 0; g < kGroups; g++) {
    groups[g].sType =
        VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    groups[g].generalShader = VK_SHADER_UNUSED_KHR;
    groups[g].closestHitShader = VK_SHADER_UNUSED_KHR;
    groups[g].anyHitShader = VK_SHADER_UNUSED_KHR;
    groups[g].intersectionShader = VK_SHADER_UNUSED_KHR;
  }
  groups[0].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
  groups[0].generalShader = 0;
  groups[1].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
  groups[1].generalShader = 1;
  groups[2].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
  groups[2].closestHitShader = 2;
  VkRayTracingPipelineCreateInfoKHR info{
      VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
  info.stageCount = 3;
  info.pStages = stages;
  info.groupCount = kGroups;
  info.pGroups = groups;
  // The sun shadow ray for a hit is a ray query in ray generation, so
  // shaders never trace from a hit.
  info.maxPipelineRayRecursionDepth = 1;
  info.layout = layout;
  VkResult result =
      vkCreateRayTracingPipelinesKHR(device_, VK_NULL_HANDLE, VK_NULL_HANDLE, 1,
                                     &info, nullptr, &out->pipeline);
  for (VkShaderModule m : modules) {
    vkDestroyShaderModule(device_, m, nullptr);
  }

  VkDeviceSize handle_size = rtp.shaderGroupHandleSize;
  std::vector<uint8_t> handles(kGroups * handle_size);
  if (result == VK_SUCCESS) {
    result = vkGetRayTracingShaderGroupHandlesKHR(
        device_, out->pipeline, 0, kGroups, handles.size(), handles.data());
  }
  if (result != VK_SUCCESS) {
    vkDestroyPipeline(device_, out->pipeline, nullptr);
    out->pipeline = VK_NULL_HANDLE;
    return fail(std::string("can't create their pipeline (")
                + VkResultName(result) + ")");
  }

  // Each group's handle at the start of its own aligned region.
  VkDeviceSize base_align = std::max<VkDeviceSize>(
      1,
      std::max(rtp.shaderGroupBaseAlignment, rtp.shaderGroupHandleAlignment));
  VkDeviceSize region = AlignUp(handle_size, base_align);
  BufferVK& sbt = out->sbt;
  sbt = CreateBuffer(kGroups * region + base_align,
                     VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR
                         | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     nullptr);
  VkDeviceAddress address = sbt.address;
  VkDeviceAddress start = AlignUp(address, base_align);
  for (uint32_t g = 0; g < kGroups; g++) {
    memcpy(static_cast<uint8_t*>(sbt.mapped) + (start - address) + g * region,
           handles.data() + g * handle_size, handle_size);
  }
  vmaFlushAllocation(allocator_, sbt.allocation, 0, VK_WHOLE_SIZE);
  VkStridedDeviceAddressRegionKHR* regions = out->regions;
  // Ray generation's size must equal its stride.
  regions[0] = {start, region, region};
  regions[1] = {start + region, region, region};
  regions[2] = {start + 2 * region, region, region};
  regions[3] = {};
  g_core->logging->Log(LogName::kBaGraphics, LogLevel::kDebug,
                       std::string(label) + ": pipeline ready.");
  return true;
}

void RendererVK::DestroyRayPipeline_(RayPipelineVK* pipeline) {
  DestroyBufferNow(&pipeline->sbt);
  vkDestroyPipeline(device_, pipeline->pipeline, nullptr);
  pipeline->pipeline = VK_NULL_HANDLE;
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
