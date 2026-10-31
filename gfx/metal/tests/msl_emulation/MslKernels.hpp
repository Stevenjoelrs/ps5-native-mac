// TEST ONLY: the internal MSL kernels (kernels/TextureDetile.metal, kernels/PresentDecode.metal) compiled
// unchanged as C++ (tests/msl_emulation/metal_stdlib) and run on the CPU, one kernel invocation per grid
// position of the dispatch the backend would encode. Review G-2.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_TEST_MSL_EMULATION_MSLKERNELS_HPP
#define ANYPS5_TEST_MSL_EMULATION_MSLKERNELS_HPP

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace MslKernels {

// Function constants 0..21 (MetalRuntime::InternalPipeline order) and the DetileParams bytes
// (setBytes at buffer(2)), exactly as MetalTextures encodes them.
using Constants = std::array<std::uint32_t, 22>;
using Params = std::array<std::uint32_t, 18>;

// anyps5_texture_detile_buffer over groupsX x groupsY threadgroups of 8x8: `source`/`destination` are the
// word views the encoder binds (buffer offset already applied).
void DetileBuffer(const Constants& constants, const Params& params, std::span<std::uint32_t> source, std::span<std::uint32_t> destination, std::uint32_t groupsX, std::uint32_t groupsY);

// A linear integer texture of 4 x uint per texel.
struct Texture {
    std::uint32_t width = 0, height = 0;
    std::vector<std::array<std::uint32_t, 4>> texels;
};
// anyps5_texture_detile_texture (tiled words -> texture) and anyps5_texture_retile_texture (texture ->
// tiled words).
void DetileTexture(const Constants& constants, const Params& params, std::span<std::uint32_t> tiled, Texture& linear, std::uint32_t groupsX, std::uint32_t groupsY);
void RetileTexture(const Constants& constants, const Params& params, std::span<std::uint32_t> tiled, const Texture& linear, std::uint32_t groupsX, std::uint32_t groupsY);

}

#endif
