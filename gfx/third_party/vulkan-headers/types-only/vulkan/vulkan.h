// Types-only replacement for <vulkan/vulkan.h> in the native Metal build (METAL_DESIGN §1.2 option a).
// AnyPS5's API-neutral headers (Graphics::State, GuestSamplerResource, Recorder, ...) use Vulkan enums
// and structs as value types. This header provides those definitions from Khronos vulkan_core.h with
// VK_NO_PROTOTYPES, so no Vulkan function is even declared: nothing can call or link Vulkan
// (CHARTER: native Metal only). No platform (WSI) headers are included.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_VULKAN_TYPES_ONLY_H_
#define ANYPS5_VULKAN_TYPES_ONLY_H_
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES 1
#endif
#include "../../include/vulkan/vulkan_core.h"
#endif
