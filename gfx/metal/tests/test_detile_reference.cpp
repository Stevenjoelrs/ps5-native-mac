// SPDX-License-Identifier: GPL-2.0-only
// Review G-2: the detile/retile kernels as MSL source (kernels/TextureDetile.metal compiled unchanged as
// C++ through tests/msl_emulation) against AnyPS5's CPU tiling code, on random data, for every tile mode
// and element size:
//   * AnyPS5's production CPU detiler ColorTargetLayout::Detile (Graphics/src/ColorTargetLayout.cpp) for
//     the colour-target modes it supports (linear, SW_4KB_S, SW_64KB_S, S_X/D_X 4 KiB, Z_X/D_X/R_X 64 KiB;
//     see the 4 KiB X note in the test);
//   * AnyPS5's CPU address reference of its own GPU tests (tests/execution/ImagePipeBankXor.cpp and
//     ImageXorSwizzleVolume.cpp EquationOffset, block/tail composition) for every equation mode, and the
//     standard-swizzle formulas of ColorTargetLayout.cpp for the S modes, over AnyPS5's mip layouts
//     (DescribeSurface: mip chains with tails, array layers, thin and thick volumes, pipe/bank XOR).
// The dispatches are the ones the backend encodes (PlanGuestImage upload detiles and write-back
// retiles, PlanDetileTexture), each kernel binding an exactly sized copy of the range the planner
// declares, so a kernel access outside its declared binding is an ASan error.
#include "Detile.hpp"
#include "GuestImage.hpp"
#include "TestMain.hpp"
#include "msl_emulation/MslKernels.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ColorTargetLayout.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureSwizzleEquations.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include <bit>
#include <cstring>
#include <random>
#include <vector>

using namespace AgcDriver::Metal;
using AgcDriver::Graphics::GuestTextureResource;
using AgcDriver::Graphics::TextureDimension;
using AgcDriver::Graphics::TextureTileMode;
using Shape = ShaderRecompiler::DescriptorImageShape;

namespace {

constexpr TextureTileMode kAllModes[] = {TextureTileMode::kLinear, TextureTileMode::kStandard256B, TextureTileMode::kStandard4KB, TextureTileMode::kStandard64KB, TextureTileMode::kZ64KBX,
                                         TextureTileMode::kS64KBX, TextureTileMode::kD64KBX, TextureTileMode::kR64KBX, TextureTileMode::kD256B, TextureTileMode::kD4KB,
                                         TextureTileMode::kD64KB, TextureTileMode::kS64KBT, TextureTileMode::kD64KBT, TextureTileMode::kS4KBX, TextureTileMode::kD4KBX};
// Guest formats of each element size whose Metal format is a shader-writable integer format.
constexpr std::pair<std::uint32_t, std::uint32_t> kFormats[] = {{1, 5}, {2, 11}, {4, 20}, {8, 62}, {16, 75}};

// ---- AnyPS5 CPU reference -------------------------------------------------------------------------
// ColorTargetLayout.cpp standardOffset / standard64Extra (anonymous namespace there), verbatim.
std::uint32_t RefStandardOffset(std::uint32_t x, std::uint32_t y, std::uint32_t elementBytes) {
    switch (elementBytes) {
        case 1u: return ((y << 4) & 0x1f0u) ^ ((y << 5) & 0x400u) ^ (x & 0x00fu) ^ ((x << 5) & 0x200u) ^ ((x << 6) & 0x800u);
        case 2u: return ((y << 4) & 0x070u) ^ ((y << 5) & 0x100u) ^ ((y << 6) & 0x400u) ^ ((x << 1) & 0x00eu) ^ ((x << 4) & 0x080u) ^ ((x << 5) & 0x200u) ^ ((x << 6) & 0x800u);
        case 4u: return ((y << 4) & 0x070u) ^ ((y << 5) & 0x100u) ^ ((y << 6) & 0x400u) ^ ((x << 2) & 0x00cu) ^ ((x << 5) & 0x080u) ^ ((x << 6) & 0x200u) ^ ((x << 7) & 0x800u);
        case 8u: return ((y << 4) & 0x030u) ^ ((y << 6) & 0x100u) ^ ((y << 7) & 0x400u) ^ ((x << 3) & 0x008u) ^ ((x << 5) & 0x0c0u) ^ ((x << 6) & 0x200u) ^ ((x << 7) & 0x800u);
        default: return ((y << 4) & 0x030u) ^ ((y << 6) & 0x100u) ^ ((y << 7) & 0x400u) ^ ((x << 6) & 0x0c0u) ^ ((x << 7) & 0x200u) ^ ((x << 8) & 0x800u);
    }
}
std::uint32_t RefStandard64Extra(std::uint32_t x, std::uint32_t y, std::uint32_t elementBytes) {
    switch (elementBytes) {
        case 1u: return ((x << 7) & 0x2000u) ^ ((x << 8) & 0x8000u) ^ ((y << 6) & 0x1000u) ^ ((y << 7) & 0x4000u);
        case 2u: return ((x << 7) & 0x2000u) ^ ((x << 8) & 0x8000u) ^ ((y << 7) & 0x1000u) ^ ((y << 8) & 0x4000u);
        case 4u: return ((x << 8) & 0x2000u) ^ ((x << 9) & 0x8000u) ^ ((y << 7) & 0x1000u) ^ ((y << 8) & 0x4000u);
        case 8u: return ((x << 8) & 0x2000u) ^ ((x << 9) & 0x8000u) ^ ((y << 8) & 0x1000u) ^ ((y << 9) & 0x4000u);
        default: return ((x << 9) & 0x2000u) ^ ((x << 10) & 0x8000u) ^ ((y << 8) & 0x1000u) ^ ((y << 9) & 0x4000u);
    }
}
// tests/execution/ImageXorSwizzleVolume.cpp EquationOffset, verbatim (z = the swizzle's slice input).
std::uint64_t RefEquationOffset(const AgcDriver::Graphics::TextureSwizzleEquation& equation, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    std::uint64_t offset = 0;
    for (std::uint32_t bit = 0; bit < 16; ++bit) {
        const auto mask = equation.bits[bit];
        const auto selected = (x & (mask & 0xfffu)) ^ ((y << 12) & (mask & 0xfff000u)) ^ ((z << 24) & (mask & 0xff000000u));
        offset |= static_cast<std::uint64_t>(std::popcount(selected) & 1u) << bit;
    }
    return offset;
}
std::uint32_t HardwareSwizzleMode(TextureTileMode m) {
    switch (m) {
        case TextureTileMode::kStandard4KB: return 5;
        case TextureTileMode::kStandard64KB: return 9;
        default: return AgcDriver::Graphics::EquationSwizzleMode(m);
    }
}
// Guest byte offset of element (x, y) of `level`, array layer or depth slice `layer` (the ImagePipeBankXor /
// ImageXorSwizzleVolume composition: tail mips at (x + tailX, y + tailY) of their shared block, other
// mips block-row-major, pipe/bank XOR on the in-block offset).
std::uint64_t RefElementOffset(const GuestTextureResource& r, const AgcDriver::Graphics::SurfaceGeometry& g, std::uint32_t bpe, std::uint32_t level, std::uint32_t layer, std::uint32_t x, std::uint32_t y) {
    const auto& mip = g.mips[level];
    const auto base = g.GuestLayerOffset(layer) + mip.tiledOffset;
    if (r.tileMode == TextureTileMode::kLinear) return base + static_cast<std::uint64_t>(y) * mip.pitchBytes + static_cast<std::uint64_t>(x) * bpe;
    std::uint32_t blockBytes, bw, bh;
    if (g.thick) {
        const auto e = AgcDriver::Graphics::ThickBlockExtent(r.tileMode, bpe);
        blockBytes = r.tileMode == TextureTileMode::kStandard4KB ? 4096u : 65536u;
        bw = e[0];
        bh = e[1];
    } else {
        const auto l = AgcDriver::Graphics::ThinBlockLayout(r.tileMode, bpe);
        blockBytes = l[0];
        bw = l[1];
        bh = l[2];
    }
    const auto sx = mip.tail ? x + mip.tailX : x;
    const auto sy = mip.tail ? y + mip.tailY : y;
    const std::uint64_t block = mip.tail ? 0 : static_cast<std::uint64_t>(y / bh) * mip.blocksPerRow + x / bw;
    std::uint64_t inBlock;
    const auto equationMode = g.thick ? 0x100u | HardwareSwizzleMode(r.tileMode) : AgcDriver::Graphics::EquationSwizzleMode(r.tileMode);
    if (equationMode != 0) {
        const auto* eq = AgcDriver::Graphics::FindTextureSwizzleEquation(equationMode, bpe);
        CHECK(eq != nullptr);
        inBlock = RefEquationOffset(*eq, sx, sy, layer) ^ r.pipeBankXor;
    } else {
        inBlock = (RefStandardOffset(sx, sy, bpe) ^ (blockBytes > 4096u ? RefStandard64Extra(sx, sy, bpe) : 0u)) & (blockBytes - 1u);
    }
    return base + block * blockBytes + inBlock;
}

// ---- helpers -------------------------------------------------------------------------------------
std::vector<std::byte> RandomBytes(std::size_t n, std::mt19937& rng) {
    std::vector<std::byte> v(n);
    for (auto& b : v) b = static_cast<std::byte>(rng() & 0xff);
    return v;
}

MslKernels::Constants ConstantsOf(const DetileDispatch& d) {
    MslKernels::Constants c{};
    static_assert(sizeof(c) == sizeof(d.constants));
    std::memcpy(c.data(), &d.constants, sizeof(c));
    return c;
}
MslKernels::Params ParamsOf(const DetileDispatch& d) {
    MslKernels::Params p{};
    static_assert(sizeof(p) == sizeof(d.params));
    std::memcpy(p.data(), &d.params, sizeof(p));
    return p;
}

// Copy [offset, offset + bytes) of `buffer` into an exactly sized word vector (the kernel's binding).
std::vector<std::uint32_t> Bind(const std::vector<std::byte>& buffer, std::uint64_t offset, std::uint64_t bytes) {
    CHECK(bytes % 4 == 0);
    std::vector<std::uint32_t> words(bytes / 4, 0xdeadbeefu);
    const auto available = offset < buffer.size() ? std::min<std::uint64_t>(bytes, buffer.size() - offset) : 0;
    if (available != 0) std::memcpy(words.data(), buffer.data() + offset, available);
    return words;
}
void Unbind(std::vector<std::byte>& buffer, std::uint64_t offset, const std::vector<std::uint32_t>& words) {
    const auto bytes = std::min<std::uint64_t>(words.size() * 4ull, buffer.size() - offset);
    std::memcpy(buffer.data() + offset, words.data(), bytes);
}

// One buffer-kernel dispatch with its source/destination bindings exactly as declared by the planner.
void RunBuffer(const DetileDispatch& d, const std::vector<std::byte>& source, std::vector<std::byte>& destination) {
    auto src = Bind(source, d.sourceBindOffset, d.sourceBytes);
    auto dst = Bind(destination, d.destinationBindOffset, d.destinationBytes);
    MslKernels::DetileBuffer(ConstantsOf(d), ParamsOf(d), src, dst, d.groupsX, d.groupsY);
    Unbind(destination, d.destinationBindOffset, dst);
}

GuestTextureResource Resource(std::uint32_t format, std::uint32_t w, std::uint32_t h, TextureDimension dim, TextureTileMode tile, std::uint32_t mips, std::uint32_t lastArray, std::uint32_t pipeBankXor) {
    GuestTextureResource r{};
    r.baseAddress = 0x10000000;
    r.width = w;
    r.height = h;
    r.depthOrLastArray = lastArray;
    r.mipCount = mips;
    r.allocatedMipCount = mips;
    r.lastLevel = mips - 1;
    r.tileMode = tile;
    r.dimension = dim;
    r.format = format;
    r.pipeBankXor = pipeBankXor;
    r.dstSelX = 4;
    r.dstSelY = 5;
    r.dstSelZ = 6;
    r.dstSelW = 7;
    return r;
}

const char* SampledMsl(TextureDimension d) { return d == TextureDimension::k3D ? "texture3d<uint>" : d == TextureDimension::k2DArray ? "texture2d_array<uint>" : "texture2d<uint>"; }
const char* StorageMsl(TextureDimension d) { return d == TextureDimension::k3D ? "texture3d<uint, access::read_write>" : d == TextureDimension::k2DArray ? "texture2d_array<uint, access::read_write>" : "texture2d<uint, access::read_write>"; }
Shape ShapeOf(TextureDimension d) { return d == TextureDimension::k3D ? Shape::Image3D : d == TextureDimension::k2DArray ? Shape::Image2DArray : Shape::Image2D; }

GuestImageRequest Request(const GuestTextureResource& r, bool storage, std::uint32_t mipOffset) {
    GuestImageRequest q;
    q.resource = r;
    q.vkFormat = AgcDriver::Graphics::ResolveTextureFormatValue(r.format);
    q.components = ViewComponents(r, false);
    q.tileMode = r.tileMode;
    q.shape = ShapeOf(r.dimension);
    q.shaderClass = ClassifyTextureType(storage ? StorageMsl(r.dimension) : SampledMsl(r.dimension));
    q.storage = storage;
    q.written = storage;
    q.storageMipOffset = mipOffset;
    return q;
}

std::uint32_t LayerOf(const BufferTextureCopy& c, const AgcDriver::Graphics::SurfaceGeometry& g) { return g.imageDepth > 1 ? c.originZ : c.slice; }

struct Totals {
    std::uint64_t surfaces = 0, elements = 0, retiled = 0;
};

// Upload: every detile of the plan through the MSL buffer kernel; every element of every (layer, level)
// must equal the guest bytes at AnyPS5's address, and no linear byte outside an element may change.
// Write-back: for each level, a random storage result retiled into the guest bytes must land at AnyPS5's
// address of each element, leaving every other guest byte (padding, other levels sharing a tail block,
// other layers) as it was. The texture-target kernels must agree with the buffer kernel.
void CheckSurface(const GuestTextureResource& r, std::uint32_t bpe, std::mt19937& rng, Totals& totals) {
    const auto plan = PlanGuestImage(Request(r, false, 0));
    const auto g = AgcDriver::Graphics::DescribeSurface(r);
    CHECK_EQ(plan.elementBytes, bpe);
    const auto guest = RandomBytes(plan.guestBytes, rng);
    constexpr std::byte Sentinel{0xa5};
    std::vector<std::byte> linear(plan.uploadLinearBytes, Sentinel);
    for (const auto& d : plan.uploadDetiles) RunBuffer(d, guest, linear);
    std::vector<bool> isElement(linear.size(), false);
    for (const auto& c : plan.uploadCopies) {
        const auto layer = LayerOf(c, g);
        const auto& mip = g.mips[c.level];
        for (std::uint32_t y = 0; y < mip.height; ++y) {
            for (std::uint32_t x = 0; x < mip.width; ++x) {
                const auto at = c.linearOffset + static_cast<std::uint64_t>(y) * c.bytesPerRow + static_cast<std::uint64_t>(x) * bpe;
                const auto ref = RefElementOffset(r, g, bpe, c.level, layer, x, y);
                CHECK(at + bpe <= linear.size() && ref + bpe <= guest.size());
                if (std::memcmp(linear.data() + at, guest.data() + ref, bpe) != 0) {
                    std::ostringstream s;
                    s << "detile mismatch: mode " << static_cast<int>(r.tileMode) << " bpe " << bpe << " " << r.width << "x" << r.height << " level " << c.level << " layer " << layer << " element (" << x << "," << y << ") pbx 0x" << std::hex << r.pipeBankXor;
                    throw MetalTests::Failure{s.str()};
                }
                for (std::uint32_t b = 0; b < bpe; ++b) isElement[at + b] = true;
                ++totals.elements;
            }
        }
    }
    for (std::size_t i = 0; i < linear.size(); ++i)
        if (!isElement[i]) CHECK_EQ(static_cast<int>(linear[i]), static_cast<int>(Sentinel));

    // Texture-target detile (PlanDetileTexture, thin surfaces): texel words = the element's words.
    if (!g.thick) {
        for (std::uint32_t layer = 0; layer < g.layers; ++layer) {
            for (std::uint32_t level = 0; level < g.mips.size(); ++level) {
                if (!g.HasLayer(level, layer)) continue;
                const auto& mip = g.mips[level];
                DetileWindow window;
                window.pipeBankXor = r.pipeBankXor;
                const auto d = PlanDetileTexture(r.tileMode, bpe, g.GuestLayerOffset(layer) + mip.tiledOffset, mip, false, layer, window);
                auto tiled = Bind(guest, d.sourceBindOffset, d.sourceBytes);
                MslKernels::Texture t{mip.width, mip.height, std::vector<std::array<std::uint32_t, 4>>(static_cast<std::size_t>(mip.width) * mip.height, {7, 7, 7, 7})};
                MslKernels::DetileTexture(ConstantsOf(d), ParamsOf(d), tiled, t, d.groupsX, d.groupsY);
                for (std::uint32_t y = 0; y < mip.height; ++y) {
                    for (std::uint32_t x = 0; x < mip.width; ++x) {
                        std::uint32_t words[4] = {0, 0, 0, 0};
                        std::memcpy(words, guest.data() + RefElementOffset(r, g, bpe, level, layer, x, y), bpe);
                        const auto& texel = t.texels[static_cast<std::size_t>(y) * mip.width + x];
                        CHECK_EQ(texel[0], words[0]);
                        CHECK_EQ(texel[1], words[1]);
                        CHECK_EQ(texel[2], words[2]);
                        CHECK_EQ(texel[3], words[3]);
                    }
                }
            }
        }
    }

    // Write-back of each level.
    for (std::uint32_t level = 0; level < r.mipCount; ++level) {
        const auto storage = PlanGuestImage(Request(r, true, level));
        CHECK_EQ(storage.storageLevel, level);
        const auto compact = RandomBytes(storage.writeBackLinearBytes, rng);
        const auto before = RandomBytes(plan.guestBytes, rng);
        auto after = before;
        for (const auto& d : storage.writeBackRetiles) RunBuffer(d, compact, after);
        auto expected = before;
        CHECK_EQ(storage.writeBackCopies.size(), storage.writeBackRetiles.size());
        for (const auto& c : storage.writeBackCopies) {
            const auto layer = LayerOf(c, g);
            const auto& mip = g.mips[level];
            for (std::uint32_t y = 0; y < mip.height; ++y)
                for (std::uint32_t x = 0; x < mip.width; ++x) {
                    std::memcpy(expected.data() + RefElementOffset(r, g, bpe, level, layer, x, y), compact.data() + c.linearOffset + static_cast<std::uint64_t>(y) * c.bytesPerRow + static_cast<std::uint64_t>(x) * bpe, bpe);
                    ++totals.retiled;
                }
        }
        if (after != expected) {
            std::size_t first = 0;
            while (after[first] == expected[first]) ++first;
            std::ostringstream s;
            s << "retile mismatch: mode " << static_cast<int>(r.tileMode) << " bpe " << bpe << " " << r.width << "x" << r.height << " level " << level << " first differing guest byte " << first;
            throw MetalTests::Failure{s.str()};
        }
        // Texture-source retile: same guest bytes as the buffer kernel.
        if (!g.thick) {
            auto viaTexture = before;
            for (std::size_t i = 0; i < storage.writeBackCopies.size(); ++i) {
                const auto& c = storage.writeBackCopies[i];
                const auto layer = LayerOf(c, g);
                const auto& mip = g.mips[level];
                MslKernels::Texture t{mip.width, mip.height, std::vector<std::array<std::uint32_t, 4>>(static_cast<std::size_t>(mip.width) * mip.height)};
                for (std::uint32_t y = 0; y < mip.height; ++y)
                    for (std::uint32_t x = 0; x < mip.width; ++x) {
                        std::uint32_t words[4] = {0, 0, 0, 0};
                        std::memcpy(words, compact.data() + c.linearOffset + static_cast<std::uint64_t>(y) * c.bytesPerRow + static_cast<std::uint64_t>(x) * bpe, bpe);
                        t.texels[static_cast<std::size_t>(y) * mip.width + x] = {words[0], words[1], words[2], words[3]};
                    }
                DetileWindow window;
                window.pipeBankXor = r.pipeBankXor;
                const auto d = PlanDetileTexture(r.tileMode, bpe, g.GuestLayerOffset(layer) + mip.tiledOffset, mip, true, layer, window);
                auto tiled = Bind(viaTexture, d.destinationBindOffset, d.destinationBytes);
                MslKernels::RetileTexture(ConstantsOf(d), ParamsOf(d), tiled, t, d.groupsX, d.groupsY);
                Unbind(viaTexture, d.destinationBindOffset, tiled);
            }
            CHECK(viaTexture == expected);
        }
    }
    ++totals.surfaces;
}

std::uint32_t PipeBankXorFor(TextureTileMode mode, std::mt19937& rng) {
    if (AgcDriver::Graphics::XorSwizzleMode(mode) == 0 || mode == TextureTileMode::kS64KBT || mode == TextureTileMode::kD64KBT) return 0;
    const auto blockBytes = DetileBlockBytes(mode);
    auto x = (rng() % (blockBytes / 256u)) * 256u;
    if (mode == TextureTileMode::kD64KBX) x &= 0xcf00u;  // ColorTargetLayout's display XOR rule
    return x;
}

}

TEST(detile_msl_kernels_match_anyps5_cpu_reference_all_modes) {
    std::mt19937 rng(0x6b2u);
    Totals totals;
    for (const auto mode : kAllModes) {
        for (const auto& [bpe, format] : kFormats) {
            // A mip chain into the tail with odd extents, a power-of-two chain, and a single large-ish
            // level wider than several blocks (block-row composition, high coordinate bits).
            const std::uint32_t sizes[][3] = {{75, 41, 6}, {64, 64, 7}, {300, 18, 1}};
            for (const auto& s : sizes) {
                const auto mips = std::min<std::uint32_t>(s[2], static_cast<std::uint32_t>(std::bit_width(std::max(s[0], s[1]))));
                CheckSurface(Resource(format, s[0], s[1], TextureDimension::k2D, mode, mips, 0, 0), bpe, rng, totals);
                if (const auto pbx = PipeBankXorFor(mode, rng); pbx != 0) CheckSurface(Resource(format, s[0], s[1], TextureDimension::k2D, mode, mips, 0, pbx), bpe, rng, totals);
            }
            // Array layers (the swizzle's slice input is the layer).
            CheckSurface(Resource(format, 40, 24, TextureDimension::k2DArray, mode, 3, 4, PipeBankXorFor(mode, rng)), bpe, rng, totals);
        }
    }
    // Volumes: thin (Z_X / R_X: per-slice 2D layouts, slice bits in the equation) and thick (S, S_X, D_X).
    for (const auto mode : {TextureTileMode::kZ64KBX, TextureTileMode::kR64KBX, TextureTileMode::kLinear, TextureTileMode::kStandard4KB, TextureTileMode::kStandard64KB, TextureTileMode::kS64KBX, TextureTileMode::kD64KBX}) {
        for (const auto& [bpe, format] : kFormats) {
            CheckSurface(Resource(format, 36, 20, TextureDimension::k3D, mode, 3, 10, 0), bpe, rng, totals);
            CheckSurface(Resource(format, 8, 8, TextureDimension::k3D, mode, 4, 5, 0), bpe, rng, totals);
        }
    }
    std::printf("  [detile-ref] %llu surfaces, %llu elements detiled, %llu retiled through the MSL kernels\n", static_cast<unsigned long long>(totals.surfaces), static_cast<unsigned long long>(totals.elements), static_cast<unsigned long long>(totals.retiled));
    CHECK(totals.surfaces > 400);
}

// AnyPS5's production CPU detiler (ColorTargetLayout::Detile) against the MSL buffer kernel on its own
// colour-target mip layout (ComputeColorTargetMipLayout: tight pitch).
TEST(detile_msl_kernel_matches_anyps5_color_target_layout) {
    using AgcDriver::Graphics::ColorTileMode;
    std::mt19937 rng(0x6b3u);
    const ColorTileMode modes[] = {ColorTileMode::Linear, ColorTileMode::Standard4KB, ColorTileMode::Standard64KB, ColorTileMode::S4KBX, ColorTileMode::D4KBX, ColorTileMode::Z64KBX, ColorTileMode::D64KBX, ColorTileMode::RenderTarget};
    std::uint64_t compared = 0;
    for (const auto mode : modes) {
        for (const std::uint32_t bpe : {1u, 2u, 4u, 8u, 16u}) {
            for (const auto& [w, h] : {std::pair{37u, 19u}, std::pair{256u, 64u}, std::pair{513u, 130u}}) {
                for (int variant = 0; variant < 2; ++variant) {
                    std::uint32_t pbx = 0;
                    if (variant == 1) {
                        if (!AgcDriver::Graphics::ColorTileModeIsXor(mode)) continue;
                        pbx = (rng() % (AgcDriver::Graphics::ColorTileModeBlockBytes(mode) / 256u)) * 256u;
                        if (mode == ColorTileMode::D64KBX) pbx &= 0xcf00u;
                    }
                    const auto tileMode = AgcDriver::Graphics::ColorTextureTileMode(mode);
                    // ComputeColorTargetMipLayout's tight pitch is the tiled modes' (AnyPS5 calls it for mip-tail
                    // targets only); a linear target keeps its 256-byte aligned guest pitch on both sides.
                    const auto mip = mode == ColorTileMode::Linear ? AgcDriver::Graphics::ComputeElementMipLayout(tileMode, bpe, w, h, 1)[0] : AgcDriver::Graphics::ComputeColorTargetMipLayout(mode, bpe, w, h, 1, 0);
                    const AgcDriver::Graphics::ColorTargetLayout target(w, h, mode, bpe, pbx);
                    const auto guest = RandomBytes(target.Bytes(), rng);
                    std::vector<std::byte> expected(target.LinearBytes());
                    target.Detile(guest, expected);
                    DetileWindow window;
                    window.pipeBankXor = pbx;
                    const auto d = PlanDetile(tileMode, bpe, 0, 0, mip, false, 0, false, window);
                    std::vector<std::byte> linear(mip.linearSize, std::byte{0});
                    RunBuffer(d, guest, linear);
                    std::vector<std::byte> tight(expected.size());
                    for (std::uint32_t y = 0; y < h; ++y) std::memcpy(tight.data() + static_cast<std::size_t>(y) * w * bpe, linear.data() + static_cast<std::size_t>(y) * mip.pitchBytes, static_cast<std::size_t>(w) * bpe);
                    linear = std::move(tight);
                    // ColorTargetLayout adds the XOR terms of the coordinate bits above the block only for R_X and
                    // Z_X (its `equation` member); for the 4 KiB X modes it uses the in-block tables alone, while
                    // AnyPS5's GPU detiler (TextureDetile.comp, which the MSL kernel ports) and its GPU tests'
                    // reference evaluate the whole equation. Those modes are compared with ColorTargetLayout's
                    // own high-bit rule applied (item GX-ANYPS5-CTL-4KX), every other mode byte for byte.
                    if (mode == ColorTileMode::S4KBX || mode == ColorTileMode::D4KBX) {
                        const auto* eq = AgcDriver::Graphics::FindTextureSwizzleEquation(static_cast<std::uint32_t>(mode), bpe);
                        CHECK(eq != nullptr);
                        const auto block = AgcDriver::Graphics::ThinBlockLayout(tileMode, bpe);
                        for (std::uint32_t y = 0; y < h; ++y)
                            for (std::uint32_t x = 0; x < w; ++x) {
                                const auto high = RefEquationOffset(*eq, x & ~(block[1] - 1u), y & ~(block[2] - 1u), 0);
                                std::memcpy(expected.data() + (static_cast<std::size_t>(y) * w + x) * bpe, guest.data() + (target.Offset(x, y) ^ high), bpe);
                            }
                    }
                    if (linear != expected) {
                        std::size_t first = 0;
                        while (linear[first] == expected[first]) ++first;
                        const auto e = first / bpe;
                        std::ostringstream s;
                        s << "ColorTargetLayout mismatch: colour mode 0x" << std::hex << static_cast<unsigned>(mode) << std::dec << " bpe " << bpe << " " << w << "x" << h << " pbx 0x" << std::hex << pbx << std::dec << " first element (" << e % w << "," << e / w << ")";
                        throw MetalTests::Failure{s.str()};
                    }
                    ++compared;
                }
            }
        }
    }
    std::printf("  [detile-ref] %llu colour-target surfaces identical to ColorTargetLayout::Detile\n", static_cast<unsigned long long>(compared));
}
