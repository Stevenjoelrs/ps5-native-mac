// SPDX-License-Identifier: GPL-2.0-only
#include "MetalSpirvTarget.hpp"
#include "BdaAbi.hpp"
#include <spirv/unified1/spirv.hpp>

namespace AgcDriver::Metal {

namespace {

// Each entry: what AnyPS5's VulkanDevice would advertise on a capable device, kept when Metal runs it
// natively. Order follows VulkanDevice.cpp (7181fe9) so a reviewer can walk both lists side by side.
constexpr std::uint32_t Capabilities[] = {
    spv::CapabilityGroupNonUniform,            // simd_* (Apple7+)
    spv::CapabilityGroupNonUniformBallot,      // simd_ballot / simd_active_threads_mask
    spv::CapabilityGroupNonUniformShuffle,     // simd_shuffle / simd_shuffle_xor
    spv::CapabilityGroupNonUniformArithmetic,  // simd_sum / simd_prefix_* / simd_min/max/and/or/xor
    spv::CapabilityFragmentBarycentricKHR,     // [[barycentric_coord]] (MSL 2.2+, Apple7+)
    spv::CapabilityFragmentShaderPixelInterlockEXT,  // raster order groups
    spv::CapabilityStencilExportEXT,           // [[stencil]] fragment output
    spv::CapabilityShaderViewportIndexLayerEXT,  // [[render_target_array_index]] / [[viewport_array_index]] from vertex
    spv::CapabilitySignedZeroInfNanPreserve,   // backed by -fmetal-math-mode=safe (build_metallib.sh)
    spv::CapabilityFloat16,                    // half
    spv::CapabilityRoundingModeRTE,            // Metal's only float rounding mode
    spv::CapabilityStorageBuffer8BitAccess,    // uchar in device buffers
    spv::CapabilityInt64,                      // ulong / long
    spv::CapabilityFloat64,                    // no double on Apple GPUs: shaderc lowers f64 to ulong + soft-f64 calls (LowerFloat64)
    spv::CapabilityPhysicalStorageBufferAddresses,  // device pointers (BDA table over resident windows)
    spv::CapabilityMeshShadingEXT,             // object/mesh functions (Apple7+)
    spv::CapabilityTessellation,               // generated rect-list stages are prepared then skipped at execution
    spv::CapabilityImageMSArray,               // texture2d_ms_array
    spv::CapabilityImageGatherExtended,        // gather with offsets (checked by xcrun at GFX-MAC-XCRUN)
    spv::CapabilityMinLod,                     // min_lod_clamp
    spv::CapabilityClipDistance,               // [[clip_distance]]
    spv::CapabilityStorageImageWriteWithoutFormat,  // textures are typed by component only
    spv::CapabilityStorageImageReadWithoutFormat,
    spv::CapabilitySampledImageArrayDynamicIndexing,  // argument buffers tier 2
    spv::CapabilityStorageImageArrayDynamicIndexing,
};

constexpr std::string_view Extensions[] = {
    "SPV_KHR_fragment_shader_barycentric",
    "SPV_EXT_fragment_shader_interlock",
    "SPV_EXT_shader_stencil_export",
    "SPV_EXT_shader_viewport_index_layer",
    "SPV_KHR_float_controls",
    "SPV_KHR_8bit_storage",
    "SPV_KHR_physical_storage_buffer",
    "SPV_EXT_mesh_shader",
};

constexpr OmittedCapability Omitted[] = {
    {spv::CapabilityShaderClockKHR, "Metal has no shader clock read (shaderc gap shader-clock)"},
    {spv::CapabilityInt64Atomics, "SPIRV-Cross emits no 64-bit atomic for MSL; stage 2 (GFX-ATOMIC64)"},
    {spv::CapabilityInt64ImageEXT, "64-bit image atomics: only void ulong min/max on Apple8+, stage 2 (GFX-ATOMIC64)"},
    {spv::CapabilityDenormPreserve, "Metal does not guarantee half/float denormal preservation"},
    {spv::CapabilityGeometry, "Metal has no geometry stage (shaderc gap geometry-stage)"},
    {spv::CapabilityCullDistance, "Metal has no cull distance output"},
    {spv::CapabilityStorageImageMultisample, "Metal cannot write multisampled textures from shaders"},
    {spv::CapabilityComputeDerivativeGroupQuadsKHR, "Metal kernels have no implicit derivatives (shaderc gap compute-derivatives)"},
    {spv::CapabilityComputeDerivativeGroupLinearKHR, "Metal kernels have no implicit derivatives (shaderc gap compute-derivatives)"},
};

}

std::span<const std::uint32_t> MetalSpirvCapabilities() { return Capabilities; }
std::span<const std::string_view> MetalSpirvExtensions() { return Extensions; }
std::span<const OmittedCapability> MetalOmittedCapabilities() { return Omitted; }

ShaderRecompiler::SpirvTarget MetalSpirvTarget() {
    using L = MetalShaderLimits;
    ShaderRecompiler::SpirvTarget target{};
    target.vulkanVersion = 0x00401000u;  // VK_API_VERSION_1_1, as VulkanDevice::buildTarget
    target.spirvVersion = 0x00010400u;   // SPIR-V 1.4: mesh shading (SPV_EXT_mesh_shader)
    target.subgroupSize = L::SimdWidth;
    target.bdaAbiVersion = ShaderRecompiler::BdaAbi::Version;
    target.supportedCapabilities = MetalSpirvCapabilities();
    target.supportedExtensions = MetalSpirvExtensions();
    target.fragmentShaderBarycentricEnabled = true;
    target.maxWorkgroupSize = {L::MaxThreadsPerThreadgroup, L::MaxThreadsPerThreadgroup, L::MaxThreadsPerThreadgroup};
    target.maxWorkgroupInvocations = L::MaxThreadsPerThreadgroup;
    target.maxWorkgroupSharedMemoryBytes = L::MaxThreadgroupMemoryBytes;
    target.mesh = ShaderRecompiler::MeshTargetLimits{{L::MaxMeshThreads, L::MaxMeshThreads, L::MaxMeshThreads}, L::MaxMeshThreads, L::MaxThreadgroupMemoryBytes,
        L::MaxMeshOutputVertices, L::MaxMeshOutputPrimitives, L::MaxMeshOutputComponents, L::MaxMeshOutputBytes, 1u, 1u};
    // Rect-list shaders are lowered by AnyPS5 into a generated tessellation pair.  Metal
    // execution still skips those draws in MetalDevice, but keeping a bounded profile here
    // lets shader preparation complete so the rest of the game can continue booting.
    target.tessellation = ShaderRecompiler::TessellationTargetLimits{32u, 128u, 128u, 128u, 512u, 128u, 128u};
    target.nonConstantImageOffsets = false;  // Metal sample/read offsets must be constant expressions
    target.srgbDecodeFormats = 0;            // R8Unorm_sRGB and RG8Unorm_sRGB are sampleable on Apple GPUs
    target.narrowSubgroupClock = false;
    target.fixedPushSlots = true;            // push block at [[buffer(4)]], pixel stage at byte 128
    target.float64DenormPreserve = false;
    target.registrationModules = true;       // state read from ShaderData at run time: far fewer AOT variants
    target.vertexSubgroups = false;          // simd_* is not guaranteed in vertex functions: recompiler lowers
    target.float16DenormPreserve = false;
    return target;
}

ShaderRecompiler::SpirvTarget MetalComputeSpirvTarget(std::uint32_t) {
    return MetalSpirvTarget();
}

}
