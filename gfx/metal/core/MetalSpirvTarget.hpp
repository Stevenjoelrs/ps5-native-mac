// The Metal SpirvTarget (METAL_DESIGN §7.1): the shader profile AnyPS5's recompiler compiles for when
// its SPIR-V goes through gfx/shaderc to MSL. It replaces VulkanDevice::buildTarget on the Metal build
// (MetalDevice::Target/ComputeTarget) and is the target the offline harvester writes into every
// RecompileRequest, so the variant keys of run time and build time agree.
// SPDX-License-Identifier: GPL-2.0-only
//
// Rule: a capability is advertised only when SPIRV-Cross (pinned 300681bb) emits it for MSL 3.1 AND
// Metal on Apple10 (M5) executes it natively. Everything else is left out so the recompiler lowers it
// or refuses the shader at build time (the no-run-time-translation rule: never a runtime fallback). The refuse-list in
// gfx/shaderc/src/SpirvScan.cpp is the second line of defence and must agree with this list (tested).
#ifndef ANYPS5_GFX_METAL_CORE_METALSPIRVTARGET_HPP
#define ANYPS5_GFX_METAL_CORE_METALSPIRVTARGET_HPP

#include "Recompiler.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace AgcDriver::Metal {

// Metal limits the target is built from (Metal Feature Set Tables 2026-05-21, Apple7..Apple10 column).
struct MetalShaderLimits {
    static constexpr std::uint32_t SimdWidth = 32;                    // Apple GPUs: 32-wide SIMD-groups
    static constexpr std::uint32_t MaxThreadsPerThreadgroup = 1024;
    static constexpr std::uint32_t MaxThreadgroupMemoryBytes = 32768;  // RDNA LDS above this: WorkgroupMemoryDescriptorSet
    static constexpr std::uint32_t MaxMeshThreads = 1024;
    static constexpr std::uint32_t MaxMeshOutputVertices = 256;
    static constexpr std::uint32_t MaxMeshOutputPrimitives = 512;
    static constexpr std::uint32_t MaxMeshOutputComponents = 128;      // 32 user varyings x 4
    static constexpr std::uint32_t MaxMeshOutputBytes = 16384;
    static constexpr std::uint32_t MaxMeshPayloadBytes = 16384;
    // Threadgroups per grid dimension accepted by dispatchThreadgroups (the Vulkan-style limit AnyPS5's
    // driver checks guest dispatches against; larger guest grids are split by the driver).
    static constexpr std::array<std::uint32_t, 3> MaxThreadgroupsPerGrid{0x7fffffffu, 0xffffu, 0xffffu};
};

// SPIR-V capabilities the Metal target advertises, and the ones it deliberately leaves out with why.
std::span<const std::uint32_t> MetalSpirvCapabilities();
std::span<const std::string_view> MetalSpirvExtensions();
struct OmittedCapability {
    std::uint32_t capability;
    const char* reason;
};
std::span<const OmittedCapability> MetalOmittedCapabilities();

// The target for every stage (subgroup 32, registration modules, fixed push slots, mesh limits, bounded
// tessellation preparation, no geometry). `waveSize` of ComputeTarget does not change it: Apple SIMD-groups are
// always 32 wide, so wave64 programs use the recompiler's wave64-on-32 path.
ShaderRecompiler::SpirvTarget MetalSpirvTarget();
ShaderRecompiler::SpirvTarget MetalComputeSpirvTarget(std::uint32_t waveSize);

}

#endif
