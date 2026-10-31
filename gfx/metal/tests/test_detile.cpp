// SPDX-License-Identifier: GPL-2.0-only
// Detile/retile: the shared DetileMath (exactly what the MSL kernels execute) against structural
// properties of the RDNA2 address equations, plus round trips over AnyPS5's own mip layouts.
#include "Detile.hpp"
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureSwizzleEquations.hpp"
#include <cstring>
#include <random>
#include <vector>

using namespace AgcDriver::Metal;
using AgcDriver::Graphics::TextureTileMode;

namespace {

constexpr TextureTileMode kThinTiled[] = {TextureTileMode::kStandard256B, TextureTileMode::kStandard4KB, TextureTileMode::kStandard64KB, TextureTileMode::kZ64KBX, TextureTileMode::kS64KBX, TextureTileMode::kD64KBX, TextureTileMode::kR64KBX, TextureTileMode::kD256B, TextureTileMode::kD4KB, TextureTileMode::kD64KB, TextureTileMode::kS64KBT, TextureTileMode::kD64KBT, TextureTileMode::kS4KBX, TextureTileMode::kD4KBX};
constexpr std::uint32_t kElementSizes[] = {1, 2, 4, 8, 16};

DetileMath::DetileParams BlockParams(std::uint32_t slice, std::uint32_t xorBits) {
    DetileMath::DetileParams p{};
    p.slice = slice;
    p.pipeBankXor = xorBits;
    return p;
}

std::vector<std::byte> RandomBytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<std::byte> v(n);
    for (auto& b : v) b = static_cast<std::byte>(rng() & 0xff);
    return v;
}

}

// Inside one block, every element maps to a distinct, element-aligned byte offset and together they
// cover the block exactly: the equation is a bijection (also with a pipe/bank XOR applied).
TEST(detile_thin_block_equations_are_bijections) {
    for (const auto mode : kThinTiled) {
        for (const auto bytes : kElementSizes) {
            const auto c = DetileConstantsFor(mode, bytes, false, false);
            const auto layout = AgcDriver::Graphics::ThinBlockLayout(mode, bytes);
            CHECK_EQ(layout[0], c.blockBytes);
            CHECK_EQ(DetileMath::adtBlockWidth(c), layout[1]);
            CHECK_EQ(DetileMath::adtBlockHeight(c), layout[2]);
            for (const std::uint32_t xorBits : {0u, c.family == ADT_FAMILY_EQUATION ? 0x1a00u & (c.blockBytes - 1u) & ~(bytes - 1u) : 0u}) {
                std::vector<std::uint8_t> seen(c.blockBytes / bytes, 0);
                const auto p = BlockParams(0, xorBits);
                for (std::uint32_t y = 0; y < layout[2]; ++y) {
                    for (std::uint32_t x = 0; x < layout[1]; ++x) {
                        const auto offset = DetileMath::adtBlockOffset(c, p, x, y);
                        CHECK(offset < c.blockBytes);
                        CHECK_EQ(offset % bytes, 0u);
                        CHECK_EQ(seen[offset / bytes], 0);
                        seen[offset / bytes] = 1;
                    }
                }
            }
        }
    }
}

TEST(detile_thick_block_equations_are_bijections) {
    for (const auto mode : {TextureTileMode::kStandard4KB, TextureTileMode::kStandard64KB, TextureTileMode::kS64KBX, TextureTileMode::kD64KBX}) {
        for (const auto bytes : kElementSizes) {
            const auto c = DetileConstantsFor(mode, bytes, false, true);
            CHECK_EQ(c.family, ADT_FAMILY_EQUATION);
            const auto extent = AgcDriver::Graphics::ThickBlockExtent(mode, bytes);
            CHECK_EQ(extent[0] * extent[1] * extent[2] * bytes, c.blockBytes);
            std::vector<std::uint8_t> seen(c.blockBytes / bytes, 0);
            for (std::uint32_t z = 0; z < extent[2]; ++z) {
                const auto p = BlockParams(z, 0);
                for (std::uint32_t y = 0; y < extent[1]; ++y) {
                    for (std::uint32_t x = 0; x < extent[0]; ++x) {
                        const auto offset = DetileMath::adtBlockOffset(c, p, x, y);
                        CHECK(offset < c.blockBytes);
                        CHECK_EQ(seen[offset / bytes], 0);
                        seen[offset / bytes] = 1;
                    }
                }
            }
        }
    }
    CHECK_THROWS(DetileConstantsFor(TextureTileMode::kZ64KBX, 4, false, true));
}

TEST(detile_constants_match_anyps5_pipeline_selection) {
    // Equation family takes AnyPS5's table entry verbatim.
    const auto c = DetileConstantsFor(TextureTileMode::kR64KBX, 4, true, false);
    const auto* eq = AgcDriver::Graphics::FindTextureSwizzleEquation(27, 4);
    CHECK(eq != nullptr);
    CHECK_EQ(c.family, ADT_FAMILY_EQUATION);
    CHECK_EQ(c.retile, 1u);
    CHECK_EQ(c.eq0, eq->bits[0]);
    CHECK_EQ(c.eq8, eq->bits[8]);
    CHECK_EQ(c.eq15, eq->bits[15]);
    CHECK_EQ(c.blockBytes, 65536u);
    CHECK_EQ(c.blockWidth, 0u);
    const auto s = DetileConstantsFor(TextureTileMode::kStandard4KB, 8, false, false);
    CHECK_EQ(s.family, ADT_FAMILY_STANDARD);
    CHECK_EQ(s.blockBytes, 4096u);
    const auto l = DetileConstantsFor(TextureTileMode::kLinear, 2, false, false);
    CHECK_EQ(l.family, ADT_FAMILY_LINEAR);
    CHECK_EQ(DetilePipelineKey(TextureTileMode::kR64KBX, 4, true, false, true), (1u << 18) | (1u << 16) | (7u << 8) | 4u);
    CHECK_THROWS(DetileConstantsFor(TextureTileMode::kR64KBX, 3, false, false));
    CHECK_THROWS(DetileConstantsFor(TextureTileMode::kR64KBX, 32, false, false));
}

// Detile every level of a mip chain from random guest bytes, retile into a zeroed buffer, and compare
// every byte AnyPS5's CoveredMipBytes says a retile writes; tail levels compare element by element.
TEST(detile_round_trip_mip_chains) {
    struct Shape {
        std::uint32_t width, height, mips;
    };
    const Shape shapes[] = {{300, 200, 9}, {64, 64, 7}, {1, 1, 1}, {257, 3, 2}, {1024, 16, 5}};
    std::uint32_t seed = 1;
    for (const auto mode : kThinTiled) {
        for (const auto bytes : kElementSizes) {
            for (const auto& shape : shapes) {
                const auto mips = AgcDriver::Graphics::ComputeElementMipLayout(mode, bytes, shape.width, shape.height, shape.mips);
                std::uint64_t tiledTotal = 0, linearTotal = 0;
                for (const auto& m : mips) {
                    tiledTotal = std::max(tiledTotal, m.tiledOffset + m.tiledSize);
                    linearTotal = std::max(linearTotal, m.linearOffset + m.linearSize);
                }
                const auto guest = RandomBytes(tiledTotal, seed++);
                std::vector<std::byte> linear(linearTotal + 16);
                std::vector<std::byte> back(tiledTotal);
                for (const auto& m : mips) {
                    const auto down = PlanDetile(mode, bytes, m.tiledOffset, m.linearOffset, m, false, 0, false);
                    ExecuteDetileOnCpu(down, guest, linear);
                    const auto up = PlanDetile(mode, bytes, m.linearOffset, m.tiledOffset, m, true, 0, false);
                    ExecuteDetileOnCpu(up, linear, back);
                }
                for (const auto& m : mips) {
                    if (m.tail) {
                        const auto c = DetileConstantsFor(mode, bytes, false, false);
                        const auto plan = PlanDetile(mode, bytes, 0, 0, m, false, 0, false);
                        for (std::uint32_t y = 0; y < m.height; ++y)
                            for (std::uint32_t x = 0; x < m.width; ++x) {
                                const auto a = DetileMath::adtElementAddress(c, plan.params, x, y);
                                CHECK(a.valid);
                                CHECK(std::memcmp(guest.data() + m.tiledOffset + a.tiled, back.data() + m.tiledOffset + a.tiled, bytes) == 0);
                                CHECK(std::memcmp(guest.data() + m.tiledOffset + a.tiled, linear.data() + m.linearOffset + a.linear, bytes) == 0);
                            }
                        continue;
                    }
                    for (const auto& [b, e] : AgcDriver::Graphics::CoveredMipBytes(mode, bytes, m))
                        CHECK(std::memcmp(guest.data() + m.tiledOffset + b, back.data() + m.tiledOffset + b, e - b) == 0);
                }
            }
        }
    }
}

TEST(detile_linear_round_trip_and_pitch) {
    for (const auto bytes : kElementSizes) {
        const auto mips = AgcDriver::Graphics::ComputeElementMipLayout(TextureTileMode::kLinear, bytes, 100, 37, 4);
        std::uint64_t total = 0;
        for (const auto& m : mips) total = std::max(total, m.tiledOffset + m.tiledSize);
        const auto guest = RandomBytes(total, 99 + bytes);
        std::vector<std::byte> linear(total), back(total);
        for (const auto& m : mips) {
            ExecuteDetileOnCpu(PlanDetile(TextureTileMode::kLinear, bytes, m.tiledOffset, m.linearOffset, m, false, 0, false), guest, linear);
            ExecuteDetileOnCpu(PlanDetile(TextureTileMode::kLinear, bytes, m.linearOffset, m.tiledOffset, m, true, 0, false), linear, back);
            for (const auto& [b, e] : AgcDriver::Graphics::CoveredMipBytes(TextureTileMode::kLinear, bytes, m))
                CHECK(std::memcmp(guest.data() + m.tiledOffset + b, back.data() + m.tiledOffset + b, e - b) == 0);
        }
    }
}

// A window moves exactly the elements whose tiled offset lies in its range, at offsets relative to its
// bases, and leaves everything else alone.
TEST(detile_window_moves_only_its_range) {
    const auto mode = TextureTileMode::kS64KBX;
    const std::uint32_t bytes = 4;
    const auto mips = AgcDriver::Graphics::ComputeElementMipLayout(mode, bytes, 512, 300, 1);
    const auto& m = mips[0];
    const auto guest = RandomBytes(m.tiledSize, 7);
    std::vector<std::byte> full(m.linearSize);
    ExecuteDetileOnCpu(PlanDetile(mode, bytes, 0, 0, m, false, 0, false), guest, full);
    DetileWindow w;
    w.rangeBegin = 65536;
    w.rangeEnd = 3 * 65536;
    w.tiledBase = 65536;
    const auto plan = PlanDetile(mode, bytes, 0, 0, m, false, 0, false, w);
    CHECK_EQ(plan.sourceBytes, 2ull * 65536);
    std::vector<std::byte> windowed(m.linearSize, std::byte{0xEE});
    ExecuteDetileOnCpu(plan, std::span<const std::byte>(guest).subspan(65536), windowed);
    const auto c = plan.constants;
    std::size_t moved = 0;
    for (std::uint32_t y = 0; y < m.height; ++y)
        for (std::uint32_t x = 0; x < m.width; ++x) {
            const auto a = DetileMath::adtElementAddress(c, PlanDetile(mode, bytes, 0, 0, m, false, 0, false).params, x, y);
            const auto lin = a.linear;
            if (a.tiled >= w.rangeBegin && a.tiled < w.rangeEnd) {
                ++moved;
                CHECK(std::memcmp(windowed.data() + lin, full.data() + lin, bytes) == 0);
            } else {
                CHECK_EQ(static_cast<int>(windowed[lin]), 0xEE);
            }
        }
    CHECK_EQ(moved, std::size_t(2 * 65536 / bytes));
}

TEST(detile_plan_bindings_and_errors) {
    const auto mips = AgcDriver::Graphics::ComputeElementMipLayout(TextureTileMode::kZ64KBX, 4, 1920, 1080, 1);
    const auto plan = PlanDetile(TextureTileMode::kZ64KBX, 4, 0x10007, 0x203, mips[0], false, 0, false);
    CHECK_EQ(plan.sourceBindOffset, 0x10004ull);
    CHECK_EQ(plan.params.srcBase, 3u);
    CHECK_EQ(plan.destinationBindOffset, 0x200ull);
    CHECK_EQ(plan.params.dstBase, 3u);
    CHECK_EQ(plan.groupsX, (1920u + 7) / 8);
    CHECK_EQ(plan.groupsY, (1080u + 7) / 8);
    CHECK_EQ(plan.sourceBytes % 4, 0ull);
    CHECK(plan.sourceBytes >= mips[0].tiledSize + 3);
    CHECK_EQ(std::string(DetileKernelName(DetileTarget::Texture, true)), std::string("anyps5_texture_retile_texture"));
    const auto tex = PlanDetileTexture(TextureTileMode::kZ64KBX, 4, 0x1001, mips[0], true, 0);
    CHECK_EQ(tex.destinationBindOffset, 0x1000ull);
    CHECK_EQ(tex.params.dstBase, 1u);
    CHECK_EQ(tex.target, DetileTarget::Texture);
    DetileWindow bad;
    bad.columnBegin = 4000;
    CHECK_THROWS(PlanDetile(TextureTileMode::kZ64KBX, 4, 0, 0, mips[0], false, 0, false, bad));
    DetileWindow empty;
    empty.rangeBegin = 10;
    empty.rangeEnd = 10;
    CHECK_THROWS(PlanDetile(TextureTileMode::kZ64KBX, 4, 0, 0, mips[0], false, 0, false, empty));
}
