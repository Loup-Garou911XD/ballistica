// Released under the MIT License. See LICENSE for details.
//
// The one place the Vulkan Memory Allocator's implementation gets
// compiled.

#if BA_ENABLE_VULKAN

#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpragmas"
#pragma GCC diagnostic ignored "-Wunknown-warning-option"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wnullability-completeness"
#include "external/vulkan_memory_allocator/vk_mem_alloc.h"
#pragma GCC diagnostic pop

#endif  // BA_ENABLE_VULKAN
