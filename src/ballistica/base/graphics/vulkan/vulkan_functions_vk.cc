// Released under the MIT License. See LICENSE for details.

#if BA_ENABLE_VULKAN

#include "ballistica/base/graphics/vulkan/vulkan_functions_vk.h"

#include <cstring>
#include <string>

namespace ballistica::base {

#define BA_VK_DEFINE_FUNCTION(name) PFN_##name name{};
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr{};
BA_VK_LOADER_FUNCTIONS(BA_VK_DEFINE_FUNCTION)
BA_VK_INSTANCE_FUNCTIONS(BA_VK_DEFINE_FUNCTION)
BA_VK_DEVICE_FUNCTIONS(BA_VK_DEFINE_FUNCTION)
BA_VK_RAY_PIPELINE_FUNCTIONS(BA_VK_DEFINE_FUNCTION)
#undef BA_VK_DEFINE_FUNCTION

namespace {

// Instance functions newer than Vulkan 1.0; the instance version check
// turns away loaders without them.
auto OptionalInstanceFunction(const char* name) -> bool {
  return strcmp(name, "vkGetPhysicalDeviceFeatures2") == 0
         || strcmp(name, "vkGetPhysicalDeviceProperties2") == 0;
}

void NoteMissing(const char* name, std::string* missing) {
  if (!missing->empty()) {
    *missing += ", ";
  }
  *missing += name;
}

}  // namespace

auto LoadVulkanLoaderFunctions(PFN_vkGetInstanceProcAddr get_proc,
                               std::string* missing) -> bool {
  vkGetInstanceProcAddr = get_proc;
  if (get_proc == nullptr) {
    NoteMissing("vkGetInstanceProcAddr", missing);
    return false;
  }
#define BA_VK_LOAD(name)                                         \
  name = reinterpret_cast<PFN_##name>(get_proc(nullptr, #name)); \
  if (name == nullptr) {                                         \
    NoteMissing(#name, missing);                                 \
  }
  BA_VK_LOADER_FUNCTIONS(BA_VK_LOAD)
#undef BA_VK_LOAD
  return missing->empty();
}

auto LoadVulkanInstanceFunctions(VkInstance instance, std::string* missing)
    -> bool {
#define BA_VK_LOAD(name)                                                       \
  name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name)); \
  if (name == nullptr && !OptionalInstanceFunction(#name)) {                   \
    NoteMissing(#name, missing);                                               \
  }
  BA_VK_INSTANCE_FUNCTIONS(BA_VK_LOAD)
#undef BA_VK_LOAD
  return missing->empty();
}

void LoadVulkanDeviceFunctions(VkDevice device) {
#define BA_VK_LOAD(name) \
  name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));
  BA_VK_DEVICE_FUNCTIONS(BA_VK_LOAD)
#undef BA_VK_LOAD
}

auto LoadVulkanRayTracingPipelineFunctions(VkDevice device,
                                           std::string* missing) -> bool {
#define BA_VK_LOAD(name)                                                   \
  name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name)); \
  if (name == nullptr) {                                                   \
    NoteMissing(#name, missing);                                           \
  }
  BA_VK_RAY_PIPELINE_FUNCTIONS(BA_VK_LOAD)
#undef BA_VK_LOAD
  return missing->empty();
}

}  // namespace ballistica::base

#endif  // BA_ENABLE_VULKAN
