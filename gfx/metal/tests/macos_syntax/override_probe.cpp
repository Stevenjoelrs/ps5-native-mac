// SPDX-License-Identifier: GPL-2.0-only
// Probe: an AnyPS5-style include of VulkanDevice.hpp resolves to MetalDevice on the Metal build.
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"  // forward-declares class VulkanDevice
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include <type_traits>
static_assert(ANYPS5_METAL_DEVICE_OVERRIDE == 1, "override header not first on the include path");
static_assert(std::is_same_v<AgcDriver::VulkanDevice, AgcDriver::MetalDevice>);
int probe(AgcDriver::VulkanDevice& d) { return static_cast<int>(d.Serial()); }
