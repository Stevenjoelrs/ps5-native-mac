// Fixed Metal binding ABI shared by gfx/shaderc (offline) and gfx/metal (runtime).
// Changing any value here changes every compiled shader: bump AbiVersion.
#ifndef ANYPS5_GFX_SHADERC_MSLABI_HPP
#define ANYPS5_GFX_SHADERC_MSLABI_HPP

#include <cstdint>

namespace shaderc::MslAbi {

inline constexpr std::uint32_t AbiVersion = 1;

// MSL language version written as MMmmpp (SPIRV-Cross convention): 3.1.0.
inline constexpr std::uint32_t MslVersion = 30100;

// Descriptor set N of the SPIR-V module is argument buffer N, passed at [[buffer(N)]].
// AnyPS5's runtime ABI uses set 0 (all stages) and set 1 (pixel stage in registration form).
inline constexpr std::uint32_t MaxDescriptorSets = 4;
inline constexpr std::uint32_t ArgumentBufferIndex(std::uint32_t set) { return set; }

// Every argument-buffer element is 8 bytes with argument buffers tier 2: a buffer's gpuAddress,
// or a texture's / sampler's MTLResourceID.
inline constexpr std::uint32_t ArgumentElementBytes = 8;

// Buffer indices outside the argument buffers. Vertex-descriptor buffers (stage_in) use
// FirstVertexBufferIndex and up; Metal allows indices 0..30.
inline constexpr std::uint32_t PushConstantBufferIndex = 4;
inline constexpr std::uint32_t BufferSizeBufferIndex = 5;
inline constexpr std::uint32_t SwizzleBufferIndex = 6;
inline constexpr std::uint32_t IndirectParamsBufferIndex = 7;
inline constexpr std::uint32_t ShaderOutputBufferIndex = 8;
inline constexpr std::uint32_t PatchOutputBufferIndex = 9;
inline constexpr std::uint32_t TessFactorBufferIndex = 10;
inline constexpr std::uint32_t DynamicOffsetsBufferIndex = 11;
inline constexpr std::uint32_t ViewMaskBufferIndex = 12;
inline constexpr std::uint32_t ShaderInputBufferIndex = 13;
inline constexpr std::uint32_t ShaderIndexBufferIndex = 14;
inline constexpr std::uint32_t PatchInputBufferIndex = 15;
inline constexpr std::uint32_t FirstVertexBufferIndex = 16;

// Raw pre-tessellation records: position, 32 float4 parameter locations, then
// up to eight clip distances. Unused fields occupy the same slots in each stage.
inline constexpr std::uint32_t TessellationRecordBytes = 560;
inline constexpr std::uint32_t TessellationAbiVersion = 1;

// Apple GPUs execute 32-wide SIMD-groups.
inline constexpr std::uint32_t SubgroupSize = 32;

}

#endif
