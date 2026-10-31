// Metal build override of AnyPS5's prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp.
// SPDX-License-Identifier: GPL-2.0-only
//
// The Metal build puts gfx/metal/device/override FIRST on the include path, so every AnyPS5 file that
// includes "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp" gets this header, whose
// AgcDriver::VulkanDevice is the Metal implementation (MetalDevice.hpp; same public section, checked by
// scripts/gen_metal_device_header.py; same class name, so AnyPS5's `class VulkanDevice;` forward
// declarations match).
// The include guard is AnyPS5's own, so the Vulkan header can never be pulled in beside this one in
// the same translation unit (a second include of either path is a no-op). No Vulkan device code,
// loader or MoltenVK is ever compiled or linked on this build (METAL_DESIGN §1.2a: vulkan.h stays a
// types-only header for Graphics::State's value types).
#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_VULKANDEVICE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_VULKANDEVICE_HPP
#define ANYPS5_METAL_DEVICE_OVERRIDE 1

#include "MetalDevice.hpp"

#endif
