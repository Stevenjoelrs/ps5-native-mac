// TEST ONLY (review G-2): kernels/TextureDetile.metal compiled unchanged as C++ through the
// tests/msl_emulation/metal_stdlib shim, and run one invocation per grid position.
// SPDX-License-Identifier: GPL-2.0-only
#include "MslKernels.hpp"
#include <cstring>
#include <metal_stdlib>  // tests/msl_emulation/metal_stdlib (the include path puts it first)

namespace msl_emu {
#include "../../kernels/TextureDetile.metal"
}

namespace MslKernels {

namespace {

void SetConstants(const Constants& c) {
    using namespace msl_emu;
    ELEMENT_BYTES = c[0];
    BLOCK_BYTES = c[1];
    TILE_FAMILY = c[2];
    RETILE = c[3];
    EQ0 = c[4];
    EQ1 = c[5];
    EQ2 = c[6];
    EQ3 = c[7];
    EQ4 = c[8];
    EQ5 = c[9];
    EQ6 = c[10];
    EQ7 = c[11];
    EQ8 = c[12];
    EQ9 = c[13];
    EQ10 = c[14];
    EQ11 = c[15];
    EQ12 = c[16];
    EQ13 = c[17];
    EQ14 = c[18];
    EQ15 = c[19];
    BLOCK_WIDTH = c[20];
    BLOCK_HEIGHT = c[21];
}

msl_emu::DetileParams ToParams(const Params& p) {
    static_assert(sizeof(msl_emu::DetileParams) == sizeof(Params), "DetileParams is 18 uints in the MSL kernel");
    msl_emu::DetileParams out;
    std::memcpy(&out, p.data(), sizeof(out));
    return out;
}

template <typename F>
void Grid(std::uint32_t groupsX, std::uint32_t groupsY, F&& invoke) {
    for (std::uint32_t y = 0; y < groupsY * 8u; ++y)
        for (std::uint32_t x = 0; x < groupsX * 8u; ++x) invoke(metal::uint2(x, y));
}

}

void DetileBuffer(const Constants& constants, const Params& params, std::span<std::uint32_t> source, std::span<std::uint32_t> destination, std::uint32_t groupsX, std::uint32_t groupsY) {
    SetConstants(constants);
    auto p = ToParams(params);
    Grid(groupsX, groupsY, [&](metal::uint2 gid) { msl_emu::anyps5_texture_detile_buffer(source.data(), destination.data(), p, gid); });
}

void DetileTexture(const Constants& constants, const Params& params, std::span<std::uint32_t> tiled, Texture& linear, std::uint32_t groupsX, std::uint32_t groupsY) {
    SetConstants(constants);
    auto p = ToParams(params);
    metal::TextureStore store{linear.width, linear.height, {}};
    store.texels.resize(linear.texels.size());
    for (std::size_t i = 0; i < linear.texels.size(); ++i) store.texels[i] = metal::uint4(linear.texels[i][0], linear.texels[i][1], linear.texels[i][2], linear.texels[i][3]);
    metal::texture2d<uint, metal::access::write> texture{&store};
    Grid(groupsX, groupsY, [&](metal::uint2 gid) { msl_emu::anyps5_texture_detile_texture(tiled.data(), texture, p, gid); });
    for (std::size_t i = 0; i < linear.texels.size(); ++i) linear.texels[i] = {store.texels[i].x, store.texels[i].y, store.texels[i].z, store.texels[i].w};
}

void RetileTexture(const Constants& constants, const Params& params, std::span<std::uint32_t> tiled, const Texture& linear, std::uint32_t groupsX, std::uint32_t groupsY) {
    SetConstants(constants);
    auto p = ToParams(params);
    metal::TextureStore store{linear.width, linear.height, {}};
    store.texels.resize(linear.texels.size());
    for (std::size_t i = 0; i < linear.texels.size(); ++i) store.texels[i] = metal::uint4(linear.texels[i][0], linear.texels[i][1], linear.texels[i][2], linear.texels[i][3]);
    metal::texture2d<uint, metal::access::read> texture{&store};
    Grid(groupsX, groupsY, [&](metal::uint2 gid) { msl_emu::anyps5_texture_retile_texture(tiled.data(), texture, p, gid); });
}

}
