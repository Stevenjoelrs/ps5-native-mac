// SPDX-License-Identifier: GPL-2.0-only
#include "MetalSpirvTarget.hpp"
#include "TestMain.hpp"
#include <algorithm>
#include <set>
#include <spirv/unified1/spirv.hpp>

using namespace AgcDriver::Metal;

namespace {
bool advertised(std::uint32_t capability) {
    const auto caps = MetalSpirvCapabilities();
    return std::find(caps.begin(), caps.end(), capability) != caps.end();
}
}

TEST(spirv_target_profile) {
    const auto t = MetalSpirvTarget();
    CHECK_EQ(t.subgroupSize, 32u);
    CHECK_EQ(t.spirvVersion, 0x00010400u);
    CHECK_EQ(t.maxWorkgroupInvocations, 1024u);
    CHECK_EQ(t.maxWorkgroupSharedMemoryBytes, 32768u);
    CHECK(t.registrationModules);
    CHECK(t.fixedPushSlots);
    CHECK(!t.tessellation.has_value());
    CHECK(t.mesh.has_value());
    CHECK_EQ(t.mesh->maxOutputVertices, 256u);
    CHECK_EQ(t.mesh->maxOutputPrimitives, 512u);
    CHECK_EQ(t.srgbDecodeFormats, 0u);
    CHECK(!t.float16DenormPreserve && !t.float64DenormPreserve);
    CHECK_EQ(t.supportedCapabilities.size(), MetalSpirvCapabilities().size());
    CHECK_EQ(t.supportedExtensions.size(), MetalSpirvExtensions().size());
    // Apple SIMD-groups are 32 wide whatever the guest wave size.
    CHECK_EQ(MetalComputeSpirvTarget(64).subgroupSize, 32u);
    CHECK_EQ(MetalComputeSpirvTarget(32).subgroupSize, 32u);
}

TEST(spirv_target_never_advertises_a_shaderc_gap) {
    // gfx/shaderc/src/SpirvScan.cpp capability-level gaps: advertising any of them would let the
    // recompiler emit a module shaderc refuses (a build failure instead of a lowering).
    for (const std::uint32_t gap : {std::uint32_t(spv::CapabilityGeometry), std::uint32_t(spv::CapabilityShaderClockKHR),
                                    std::uint32_t(spv::CapabilityComputeDerivativeGroupQuadsKHR), std::uint32_t(spv::CapabilityComputeDerivativeGroupLinearKHR),
                                    std::uint32_t(spv::CapabilityTessellation), std::uint32_t(spv::CapabilityInt64Atomics), std::uint32_t(spv::CapabilityInt64ImageEXT)}) {
        CHECK(!advertised(gap));
    }
}

TEST(spirv_target_advertises_float64_for_shaderc_lowering) {
    // Metal has no double, but shaderc rewrites every 64-bit float to ulong plus calls into the
    // correctly rounded soft-f64 library before SPIRV-Cross (gfx/shaderc/src/LowerFloat64.hpp).
    // Without the capability AnyPS5's recompiler refuses V_*_F64, v_interp_*_f16, v_fma_mix and
    // v_dot2_f32_f16 shaders ("64-bit float instructions need the Float64 capability").
    CHECK(advertised(spv::CapabilityFloat64));
    CHECK(!MetalSpirvTarget().float64DenormPreserve);  // the soft-float keeps denormals anyway
}

TEST(spirv_target_lists_are_consistent) {
    std::set<std::uint32_t> seen;
    for (const auto c : MetalSpirvCapabilities()) CHECK(seen.insert(c).second);  // no duplicates
    for (const auto& o : MetalOmittedCapabilities()) {
        CHECK(!advertised(o.capability));
        CHECK(o.reason != nullptr && o.reason[0] != '\0');
    }
    // Every extension-gated capability has its extension.
    const auto exts = MetalSpirvExtensions();
    const auto hasExt = [&](std::string_view e) { return std::find(exts.begin(), exts.end(), e) != exts.end(); };
    CHECK(advertised(spv::CapabilityMeshShadingEXT) == hasExt("SPV_EXT_mesh_shader"));
    CHECK(advertised(spv::CapabilityPhysicalStorageBufferAddresses) == hasExt("SPV_KHR_physical_storage_buffer"));
    CHECK(advertised(spv::CapabilityFragmentBarycentricKHR) == hasExt("SPV_KHR_fragment_shader_barycentric"));
    CHECK(advertised(spv::CapabilityStencilExportEXT) == hasExt("SPV_EXT_shader_stencil_export"));
}
