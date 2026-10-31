// Detile/retile dispatch planning: the API-neutral half of AnyPS5's TextureDetiler (pipeline constant
// selection, window checks, buffer binding ranges, grid size), producing what the Metal encoder needs.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_DETILE_HPP
#define ANYPS5_GFX_METAL_CORE_DETILE_HPP

#include "DetileMath.h"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace AgcDriver::Metal {

using Graphics::TextureTileMode;
using Graphics::TileMipLayout;

// Same fields and meaning as AnyPS5 Graphics::DetileWindow (TextureDetiler.hpp).
struct DetileWindow {
    std::uint32_t rangeBegin = 0;
    std::uint32_t rangeEnd = 0xffffffffu;
    std::uint32_t tiledBase = 0;
    std::uint32_t linearBase = 0;
    std::uint64_t linearBytes = 0;
    std::uint32_t columnBegin = 0;
    std::uint32_t columnEnd = 0;
    std::uint32_t rowBegin = 0;
    std::uint32_t rowEnd = 0;
    std::uint32_t pipeBankXor = 0;
};

enum class DetileTarget : std::uint8_t {
    Buffer,   // linear side is a buffer (TextureDetile.comp without LINEAR_IMAGE)
    Texture,  // linear side is a texture of DetileElementFormat (LINEAR_IMAGE)
};

struct DetileDispatch {
    DetileMath::DetileConstants constants{};
    DetileMath::DetileParams params{};
    DetileTarget target = DetileTarget::Buffer;
    // Pipeline cache key, identical bit layout to TextureDetiler's PipelineKey.
    std::uint32_t pipelineKey = 0;
    // Buffer bindings: setBuffer(offset = *BindOffset) with *Bytes valid bytes from there (whole words).
    // For DetileTarget::Texture only the tiled side (source when detiling, destination when retiling)
    // is a buffer.
    std::uint64_t sourceBindOffset = 0;
    std::uint64_t sourceBytes = 0;
    std::uint64_t destinationBindOffset = 0;
    std::uint64_t destinationBytes = 0;
    // dispatchThreadgroups(groups, {8, 8, 1}).
    std::uint32_t groupsX = 0;
    std::uint32_t groupsY = 0;
};

inline constexpr std::uint32_t DetileThreadgroupWidth = 8;
inline constexpr std::uint32_t DetileThreadgroupHeight = 8;
// Metal device-address-space buffer offsets must be aligned to the element type the function reads
// (uint words here); AnyPS5 used max(minStorageBufferOffsetAlignment, 4).
inline constexpr std::uint64_t DetileBindAlignment = 4;

std::uint32_t DetileBlockBytes(TextureTileMode tileMode);
// The 22 pipeline constants for a (tile mode, element size, direction, thick) combination.
DetileMath::DetileConstants DetileConstantsFor(TextureTileMode tileMode, std::uint32_t elementBytes, bool retile, bool thick);
std::uint32_t DetilePipelineKey(TextureTileMode tileMode, std::uint32_t elementBytes, bool retile, bool thick, bool image);
// MSL function name of the kernel (kernels/TextureDetile.metal): the buffer kernel serves both
// directions (function constant RETILE); textures need write access to detile and read access to retile.
const char* DetileKernelName(DetileTarget target, bool retile);

// TextureDetiler::Dispatch / DispatchImage minus the API calls. `sourceOffset`/`destinationOffset`
// are byte offsets into the respective MTLBuffers (a wrapped guest buffer for the tiled side).
DetileDispatch PlanDetile(TextureTileMode tileMode, std::uint32_t elementBytes, std::uint64_t sourceOffset, std::uint64_t destinationOffset, const TileMipLayout& layout, bool retile, std::uint32_t slice, bool thick, const DetileWindow& window = {});
DetileDispatch PlanDetileTexture(TextureTileMode tileMode, std::uint32_t elementBytes, std::uint64_t tiledOffset, const TileMipLayout& layout, bool retile, std::uint32_t slice, const DetileWindow& window = {});

// CPU execution of a buffer dispatch with exactly the kernel's per-thread semantics (including the
// sub-word read-modify-write for 1- and 2-byte elements). Reference for unit tests; never used to
// upload textures at run time (that is the GPU kernel's job).
void ExecuteDetileOnCpu(const DetileDispatch& dispatch, std::span<const std::byte> sourceBuffer, std::span<std::byte> destinationBuffer);

}

#endif
