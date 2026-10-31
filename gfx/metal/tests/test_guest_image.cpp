// SPDX-License-Identifier: GPL-2.0-only
// GuestImage planning: T# decode (AnyPS5's own DecodeTextureResource) -> host texture/view, and an
// end-to-end CPU model of the upload (detile -> linear buffer -> per-subresource blit) and of the storage
// write-back (blit -> linear -> retile) over AnyPS5's mip layouts, checking that every guest element
// lands at its texel and comes back to the same guest bytes.
#include "Common.hpp"
#include "GuestImage.hpp"
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include <cstring>
#include <map>
#include <set>
#include <random>
#include <tuple>
#include <vector>

using namespace AgcDriver::Metal;
using AgcDriver::Graphics::GuestTextureResource;
using AgcDriver::Graphics::TextureDimension;
using AgcDriver::Graphics::TextureTileMode;
using Shape = ShaderRecompiler::DescriptorImageShape;

namespace {

GuestTextureResource Resource(std::uint32_t format, std::uint32_t w, std::uint32_t h, TextureDimension dim, TextureTileMode tile, std::uint32_t mips = 1, std::uint32_t lastArray = 0) {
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
    r.dstSelX = 4;
    r.dstSelY = 5;
    r.dstSelZ = 6;
    r.dstSelW = 7;
    return r;
}

GuestImageRequest Request(const GuestTextureResource& r, Shape shape, const char* msl, bool storage = false) {
    GuestImageRequest q;
    q.resource = r;
    q.vkFormat = AgcDriver::Graphics::ResolveTextureFormatValue(r.format);
    q.components = ViewComponents(r, false);
    q.tileMode = r.tileMode;
    q.shape = shape;
    q.shaderClass = ClassifyTextureType(msl);
    q.storage = storage;
    q.written = storage;
    return q;
}

std::vector<std::byte> RandomBytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<std::byte> v(n);
    for (auto& b : v) b = static_cast<std::byte>(rng() & 0xff);
    return v;
}

// A texture modelled as tightly packed rows per (level, slice, z), element = block for compressed formats.
struct ModelTexture {
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, std::vector<std::byte>> images;
};

std::uint32_t Rows(const BufferTextureCopy& c, std::uint32_t blockHeight) { return (c.height + blockHeight - 1) / blockHeight; }
std::uint32_t RowBytes(const BufferTextureCopy& c, std::uint32_t elementBytes, std::uint32_t blockWidth) { return (c.width + blockWidth - 1) / blockWidth * elementBytes; }

void BlitIn(ModelTexture& t, const std::vector<std::byte>& linear, const BufferTextureCopy& c, std::uint32_t eb, std::uint32_t bw, std::uint32_t bh) {
    auto& img = t.images[{c.level, c.slice, c.originZ}];
    const auto rowBytes = RowBytes(c, eb, bw);
    img.assign(static_cast<std::size_t>(rowBytes) * Rows(c, bh), std::byte{0});
    CHECK(rowBytes <= c.bytesPerRow);
    for (std::uint32_t y = 0; y < Rows(c, bh); ++y) {
        const auto src = c.linearOffset + static_cast<std::uint64_t>(y) * c.bytesPerRow;
        CHECK(src + rowBytes <= linear.size());
        std::memcpy(img.data() + static_cast<std::size_t>(y) * rowBytes, linear.data() + src, rowBytes);
    }
}

void BlitOut(const ModelTexture& t, std::vector<std::byte>& linear, const BufferTextureCopy& c, std::uint32_t eb, std::uint32_t bw, std::uint32_t bh) {
    const auto& img = t.images.at({c.level, c.slice, c.originZ});
    const auto rowBytes = RowBytes(c, eb, bw);
    for (std::uint32_t y = 0; y < Rows(c, bh); ++y) {
        const auto dst = c.linearOffset + static_cast<std::uint64_t>(y) * c.bytesPerRow;
        CHECK(dst + rowBytes <= linear.size());
        std::memcpy(linear.data() + dst, img.data() + static_cast<std::size_t>(y) * rowBytes, rowBytes);
    }
}

// Upload then write back every level (as if the shader stored to each level in turn) and require the
// guest bytes that hold elements to round-trip; a second texture built from the written-back bytes must
// equal the first (the elements went to the same texels).
void RoundTrip(GuestTextureResource r, Shape shape, const char* sampledMsl, const char* storageMsl, std::uint32_t seed) {
    const auto plan = PlanGuestImage(Request(r, shape, sampledMsl));
    const auto eb = plan.elementBytes;
    const auto bw = AgcDriver::Graphics::BlockWidth(r.format), bh = AgcDriver::Graphics::BlockHeight(r.format);
    const auto guest = RandomBytes(plan.guestBytes, seed);
    std::vector<std::byte> linear(plan.uploadLinearBytes, std::byte{0});
    CHECK_EQ(plan.uploadDetiles.size(), plan.uploadCopies.size());
    for (const auto& d : plan.uploadDetiles) ExecuteDetileOnCpu(d, guest, linear);
    ModelTexture texture;
    for (const auto& c : plan.uploadCopies) BlitIn(texture, linear, c, eb, bw, bh);

    if (storageMsl == nullptr) return;
    std::vector<std::byte> back(plan.guestBytes, std::byte{0});
    for (std::uint32_t level = 0; level < r.mipCount; ++level) {
        auto rq = Request(r, shape, storageMsl, true);
        rq.storageMipOffset = level;
        const auto storage = PlanGuestImage(rq);
        CHECK_EQ(storage.storageLevel, level);
        CHECK(storage.texture.shaderWrite);
        std::vector<std::byte> compact(storage.writeBackLinearBytes, std::byte{0});
        for (const auto& c : storage.writeBackCopies) {
            CHECK_EQ(c.level, level);
            BlitOut(texture, compact, c, eb, bw, bh);
        }
        for (const auto& d : storage.writeBackRetiles) ExecuteDetileOnCpu(d, compact, back);
    }
    // Re-upload from the written-back bytes: same texels.
    std::vector<std::byte> linear2(plan.uploadLinearBytes, std::byte{0});
    for (const auto& d : plan.uploadDetiles) ExecuteDetileOnCpu(d, back, linear2);
    ModelTexture texture2;
    for (const auto& c : plan.uploadCopies) BlitIn(texture2, linear2, c, eb, bw, bh);
    CHECK(texture.images == texture2.images);
    // And every byte the retile wrote equals the original guest byte.
    std::size_t written = 0, mismatched = 0;
    for (std::size_t i = 0; i < back.size(); ++i) {
        if (back[i] == std::byte{0}) continue;
        ++written;
        if (back[i] != guest[i]) ++mismatched;
    }
    CHECK(written > 0);
    CHECK_EQ(mismatched, std::size_t(0));
}

}

TEST(guest_image_decode_and_plan_2d_rgba8) {
    // T#: base 0x10000000 >> 8, format 56 (RGBA8 UNORM), 256x128, dstSel xyzw, SW_64KB_R_X (0x1b), 2D (9).
    std::uint32_t w[8]{};
    const std::uint64_t base = 0x10000000ull >> 8;
    w[0] = static_cast<std::uint32_t>(base);
    w[1] = static_cast<std::uint32_t>(base >> 32) | (56u << 20) | (((256u - 1) & 3u) << 30);
    w[2] = ((256u - 1) >> 2) | ((128u - 1) << 14);
    w[3] = 4u | (5u << 3) | (6u << 6) | (7u << 9) | (0x1bu << 20) | (9u << 28);
    const auto r = AgcDriver::Graphics::DecodeTextureResource(w);
    CHECK_EQ(r.width, 256u);
    CHECK_EQ(r.height, 128u);
    CHECK(r.tileMode == TextureTileMode::kR64KBX);
    const auto plan = PlanGuestImage(Request(r, Shape::Image2D, "texture2d<float>"));
    CHECK_EQ(plan.texture.type, Mtl::TextureType2DArray);
    CHECK_EQ(plan.texture.format, Mtl::PixelFormatRGBA8Unorm);
    CHECK_EQ(plan.texture.width, 256u);
    CHECK_EQ(plan.texture.arrayLength, 1u);
    CHECK(!plan.texture.shaderWrite && !plan.texture.pixelFormatView);
    CHECK_EQ(plan.view.type, Mtl::TextureType2D);
    CHECK_EQ(plan.view.levelCount, 1u);
    CHECK(plan.view.swizzle == (std::array<Mtl::TextureSwizzle, 4>{Mtl::TextureSwizzleRed, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleAlpha}));
    CHECK_EQ(plan.uploadDetiles.size(), std::size_t(1));
    CHECK_EQ(plan.uploadCopies[0].bytesPerRow, 256u * 4u);
    CHECK_EQ(plan.uploadCopies[0].bytesPerImage, 256u * 4u * 128u);  // 2D-array texture: Metal wants the image stride
    CHECK_EQ(plan.key.address, 0x10000000ull);
    CHECK_EQ(plan.guestBytes, 65536ull * 2);  // two 64 KiB blocks (128x128 RGBA8 each)
    CHECK(plan.writeBackCopies.empty());
}

TEST(guest_image_round_trips_over_anyps5_layouts) {
    std::uint32_t seed = 1;
    // Thin tiled and linear 2D with mip chains (tail mips included), several element sizes.
    for (const auto tile : {TextureTileMode::kLinear, TextureTileMode::kStandard4KB, TextureTileMode::kStandard64KB, TextureTileMode::kR64KBX, TextureTileMode::kS64KBX, TextureTileMode::kD4KBX}) {
        for (const auto& [format, msl, smsl] : {std::tuple{1u, "texture2d<float>", "texture2d<float, access::write>"}, std::tuple{7u, "texture2d<float>", "texture2d<float, access::write>"},
                                              std::tuple{56u, "texture2d<float>", "texture2d<float, access::write>"}, std::tuple{71u, "texture2d<float>", "texture2d<float, access::read_write>"},
                                              std::tuple{77u, "texture2d<float>", "texture2d<float, access::write>"}}) {
            RoundTrip(Resource(format, 200, 72, TextureDimension::k2D, tile, 6), Shape::Image2D, msl, smsl, seed++);
        }
    }
    // Arrays: every layer, plus a 2D view of the first layer.
    RoundTrip(Resource(56, 64, 64, TextureDimension::k2DArray, TextureTileMode::kR64KBX, 3, 3), Shape::Image2DArray, "texture2d_array<float>", "texture2d_array<float, access::write>", seed++);
    // Block-compressed: sampled only.
    RoundTrip(Resource(169, 256, 128, TextureDimension::k2D, TextureTileMode::kStandard64KB, 4), Shape::Image2D, "texture2d<float>", nullptr, seed++);
    RoundTrip(Resource(181, 64, 64, TextureDimension::k2D, TextureTileMode::kS64KBX, 2), Shape::Image2D, "texture2d<float>", nullptr, seed++);
    // Volumes: thin (Z) and thick (S) 3D layouts.
    RoundTrip(Resource(56, 32, 32, TextureDimension::k3D, TextureTileMode::kZ64KBX, 1, 7), Shape::Image3D, "texture3d<float>", "texture3d<float, access::write>", seed++);
    RoundTrip(Resource(56, 32, 32, TextureDimension::k3D, TextureTileMode::kStandard64KB, 2, 15), Shape::Image3D, "texture3d<float>", "texture3d<float, access::write>", seed++);
}

TEST(guest_image_views_layers_and_cubes) {
    auto r = Resource(56, 64, 64, TextureDimension::k2DArray, TextureTileMode::kR64KBX, 1, 3);
    r.baseArray = 2;
    auto first = PlanGuestImage(Request(r, Shape::Image2D, "texture2d<float>"));
    CHECK_EQ(first.view.type, Mtl::TextureType2D);
    CHECK_EQ(first.view.baseSlice, 2u);
    CHECK_EQ(first.view.sliceCount, 1u);
    auto all = PlanGuestImage(Request(r, Shape::Image2DArray, "texture2d_array<float>"));
    CHECK_EQ(all.view.sliceCount, 2u);
    CHECK(all.key == first.key);  // one host texture serves both views
    CHECK(!(all.view == first.view));
    // A 2D-array MSL type over a 2D image (shape mismatch) is refused like AnyPS5.
    CHECK_THROWS(PlanGuestImage(Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX), Shape::Image2DArray, "texture2d_array<float>")));
    // Cube: 6 faces as a 2D array view; a cube MSL type is a tracked gap.
    auto cube = Resource(56, 32, 32, TextureDimension::kCube, TextureTileMode::kR64KBX, 1, 5);
    auto c = PlanGuestImage(Request(cube, Shape::Image2DArray, "texture2d_array<float>"));
    CHECK_EQ(c.texture.arrayLength, 6u);
    CHECK_EQ(c.view.sliceCount, 6u);
    CHECK_EQ(c.key.dimension, static_cast<std::uint32_t>(TextureDimension::k2DArray));
    CHECK_THROWS(PlanGuestImage(Request(cube, Shape::ImageCube, "texturecube<float>")));
    // A single-layer MSL type cannot take a multi-layer view.
    CHECK_THROWS(PlanGuestImage(Request(Resource(56, 32, 32, TextureDimension::k2DArray, TextureTileMode::kR64KBX, 1, 3), Shape::Image2DArray, "texture2d<float>")));
}

TEST(guest_image_swizzles) {
    // dstSel ZYX1 over RGBA8.
    auto r = Resource(56, 16, 16, TextureDimension::k2D, TextureTileMode::kLinear);
    r.dstSelX = 6;
    r.dstSelY = 5;
    r.dstSelZ = 4;
    r.dstSelW = 1;
    auto p = PlanGuestImage(Request(r, Shape::Image2D, "texture2d<float>"));
    CHECK(p.view.swizzle == (std::array<Mtl::TextureSwizzle, 4>{Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleRed, Mtl::TextureSwizzleOne}));
    // Guest B4G4R4A4 (136): AnyPS5's ARGB channel table, then Metal's ABGR4 fix-up.
    auto q = PlanGuestImage(Request(Resource(136, 16, 16, TextureDimension::k2D, TextureTileMode::kLinear), Shape::Image2D, "texture2d<float>"));
    CHECK_EQ(q.texture.format, Mtl::PixelFormatABGR4Unorm);
    CHECK(q.view.swizzle == (std::array<Mtl::TextureSwizzle, 4>{Mtl::TextureSwizzleAlpha, Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleRed}));
    // Converted formats read identity.
    const auto ident = ViewComponents(r, true);
    CHECK_EQ(ident[3], static_cast<std::uint32_t>(Vk::COMPONENT_SWIZZLE_A));
    CHECK_THROWS(ComponentSwizzleForDstSel(2));
}

TEST(guest_image_depth_compare_storage_and_srgb) {
    auto depth = Resource(22, 64, 64, TextureDimension::k2D, TextureTileMode::kZ64KBX);  // R32F
    auto rq = Request(depth, Shape::Image2D, "depth2d<float>");
    rq.depthCompare = true;
    const auto d = PlanGuestImage(rq);
    CHECK_EQ(d.texture.format, Mtl::PixelFormatDepth32Float);
    CHECK_EQ(d.key.vkFormat, static_cast<std::uint32_t>(Vk::FORMAT_D32_SFLOAT));
    // The MSL type decides: a depth type without depth compare (plain sample of a Depth=1 image) gets the
    // same depth view; an element flagged as compared but bound to a float type gets the plain view.
    const auto plain = PlanGuestImage(Request(depth, Shape::Image2D, "depth2d<float>"));
    CHECK_EQ(plain.texture.format, Mtl::PixelFormatDepth32Float);
    CHECK_EQ(plain.key.vkFormat, static_cast<std::uint32_t>(Vk::FORMAT_D32_SFLOAT));
    auto flagged = Request(depth, Shape::Image2D, "texture2d<float>");
    flagged.depthCompare = true;
    const auto flaggedPlan = PlanGuestImage(flagged);
    CHECK_EQ(flaggedPlan.texture.format, Mtl::PixelFormatR32Float);

    // sRGB storage stores through the UNORM twin; written images get a write-back plan.
    auto srgb = Resource(130, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 3);
    auto st = Request(srgb, Shape::Image2D, "texture2d<float, access::write>", true);
    st.storageMipOffset = 1;
    const auto s = PlanGuestImage(st);
    CHECK_EQ(s.texture.format, Mtl::PixelFormatRGBA8Unorm_sRGB);
    CHECK_EQ(s.view.format, Mtl::PixelFormatRGBA8Unorm);
    CHECK(s.texture.pixelFormatView && s.texture.shaderWrite);
    CHECK_EQ(s.view.baseLevel, 1u);
    CHECK_EQ(s.view.levelCount, 1u);
    CHECK_EQ(s.writeBackRetiles.size(), std::size_t(1));
    st.written = false;
    CHECK(PlanGuestImage(st).writeBackRetiles.empty());
    // Storage access must match the MSL access qualifier.
    CHECK_THROWS(PlanGuestImage(Request(srgb, Shape::Image2D, "texture2d<float>", true)));
    // Atomics need R32 integer formats; 64-bit image atomics are a tracked gap.
    auto at = Request(Resource(20, 64, 64, TextureDimension::k2D, TextureTileMode::kLinear), Shape::Image2D, "texture2d<uint, access::read_write>", true);
    at.atomic = true;
    CHECK(PlanGuestImage(at).texture.shaderAtomic);
    auto at2 = Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kLinear), Shape::Image2D, "texture2d<float, access::read_write>", true);
    at2.atomic = true;
    CHECK_THROWS(PlanGuestImage(at2));
    at.atomic64 = true;
    CHECK_THROWS(PlanGuestImage(at));
    // BC cannot be stored.
    CHECK_THROWS(PlanGuestImage(Request(Resource(169, 64, 64, TextureDimension::k2D, TextureTileMode::kStandard64KB), Shape::Image2D, "texture2d<float, access::write>", true)));

    // Forced degamma reads the sRGB twin through a format view.
    auto fd = Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kLinear), Shape::Image2D, "texture2d<float>");
    fd.forcedSrgb = true;
    const auto f = PlanGuestImage(fd);
    CHECK_EQ(f.view.format, Mtl::PixelFormatRGBA8Unorm_sRGB);
    CHECK(f.texture.pixelFormatView);
    auto fd2 = Request(Resource(71, 64, 64, TextureDimension::k2D, TextureTileMode::kLinear), Shape::Image2D, "texture2d<float>");
    fd2.forcedSrgb = true;
    CHECK_THROWS(PlanGuestImage(fd2));  // RGBA16F has no sRGB form (AnyPS5 refuses too)
}

TEST(guest_image_tracked_gaps_throw_not_implemented) {
    auto dcc = Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX);
    dcc.dccAddress = 0x20000000;
    bool caught = false;
    try {
        PlanGuestImage(Request(dcc, Shape::Image2D, "texture2d<float>"));  // DCC surface, keys not read: unreadable
    } catch (const NotImplemented& e) {
        caught = std::string(e.item) == "GX-TEX-DCC";
    }
    CHECK(caught);
    // 96-bit RGB32 has no Metal format: refused naming the gap.
    CHECK_THROWS(PlanGuestImage(Request(Resource(74, 16, 16, TextureDimension::k2D, TextureTileMode::kLinear), Shape::Image2D, "texture2d<float>")));
    // Unnormalized coordinates on a mipmapped view need the base-level proof.
    auto un = Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kLinear, 3), Shape::Image2D, "texture2d<float>");
    un.unnormalized = true;
    CHECK_THROWS(PlanGuestImage(un));
    un.unnormalizedBaseLevel = true;
    CHECK_EQ(PlanGuestImage(un).view.levelCount, 1u);
}

namespace {
// The NotImplemented item a plan throws, or "" when it plans (other errors propagate).
std::string RefusalOf(const GuestImageRequest& q) {
    try {
        (void)PlanGuestImage(q);
    } catch (const NotImplemented& e) {
        return e.item;
    }
    return {};
}
}

TEST(guest_image_dcc_keys_uncompressed_reads_plain_texels) {
    const auto plain = PlanGuestImage(Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 3), Shape::Image2D, "texture2d<float>"));
    auto r = Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 3);
    r.dccAddress = 0x20000000;
    CHECK_EQ(GuestImageDccKeyBytes(r), std::size_t(plain.guestBytes / 256));
    auto q = Request(r, Shape::Image2D, "texture2d<float>");
    q.dccKeys = DccKeyState::Uncompressed;
    const auto plan = PlanGuestImage(q);
    CHECK(!plan.uploadFill.has_value());
    CHECK(plan.key == plain.key);  // shares the host texture with a non-DCC view (and a render target) of the surface
    CHECK_EQ(plan.key.contents, 0ull);
    CHECK_EQ(plan.uploadDetiles.size(), plain.uploadDetiles.size());
    CHECK(plan.dccKeys == DccKeyState::Uncompressed);
    // A storage image over uncompressed keys stores and writes back as usual.
    auto s = Request(r, Shape::Image2D, "texture2d<float, access::read_write>", true);
    s.dccKeys = DccKeyState::Uncompressed;
    CHECK(!PlanGuestImage(s).writeBackRetiles.empty());
}

TEST(guest_image_dcc_uniform_clears_fill_the_texture) {
    auto r = Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 3);  // RGBA8 UNORM
    r.dccAddress = 0x20000000;
    r.dccAlphaOnMsb = true;
    const auto texelsAfterUpload = [&](DccKeyState keys) {
        auto q = Request(r, Shape::Image2D, "texture2d<float>");
        q.dccKeys = keys;
        const auto plan = PlanGuestImage(q);
        CHECK(plan.uploadFill.has_value());
        CHECK(plan.uploadDetiles.empty());  // no guest texel is read
        CHECK_EQ(plan.uploadCopies.size(), std::size_t(3));
        CHECK(plan.dccKeys == keys);
        CHECK(plan.key.contents != 0ull);
        // CPU model of the device: anyps5_fill_pattern16 over the linear buffer from byte 0, then the blits.
        std::vector<std::byte> linear(plan.uploadLinearBytes);
        for (std::size_t i = 0; i < linear.size(); i += 4) {
            const auto word = (*plan.uploadFill)[(i / 4) % 4];
            std::memcpy(linear.data() + i, &word, std::min<std::size_t>(4, linear.size() - i));
        }
        ModelTexture texture;
        for (const auto& c : plan.uploadCopies) BlitIn(texture, linear, c, plan.elementBytes, 1, 1);
        std::set<std::uint32_t> texels;
        for (const auto& [where, image] : texture.images) {
            for (std::size_t i = 0; i < image.size(); i += 4) {
                std::uint32_t t;
                std::memcpy(&t, image.data() + i, 4);
                texels.insert(t);
            }
        }
        CHECK_EQ(texels.size(), std::size_t(1));
        return std::pair{*texels.begin(), plan.key};
    };
    const auto [c0000, k0000] = texelsAfterUpload(DccKeyState::Clear0000);
    const auto [c0001, k0001] = texelsAfterUpload(DccKeyState::Clear0001);
    const auto [c1110, k1110] = texelsAfterUpload(DccKeyState::Clear1110);
    const auto [c1111, k1111] = texelsAfterUpload(DccKeyState::Clear1111);
    CHECK_EQ(c0000, 0x00000000u);
    CHECK_EQ(c0001, 0xff000000u);  // alpha only, alpha the last channel in memory (dccAlphaOnMsb)
    CHECK_EQ(c1110, 0x00ffffffu);
    CHECK_EQ(c1111, 0xffffffffu);
    // Each clear has its own texture; none shares the stored-texel texture.
    CHECK(!(k0000 == k1111) && !(k0001 == k1110) && !(k0000 == k0001));
    r.dccAlphaOnMsb = false;
    auto q = Request(r, Shape::Image2D, "texture2d<float>");
    q.dccKeys = DccKeyState::Clear0001;
    CHECK((PlanGuestImage(q).uploadFill == std::array<std::uint32_t, 4>{0xffu, 0xffu, 0xffu, 0xffu}));  // alpha first in memory
    // A 16-bit float format: 1111 = 1.0h in every channel.
    auto h = Resource(71, 32, 32, TextureDimension::k2D, TextureTileMode::kR64KBX);  // RGBA16F
    h.dccAddress = 0x20000000;
    auto hq = Request(h, Shape::Image2D, "texture2d<float>");
    hq.dccKeys = DccKeyState::Clear1111;
    const auto hp = PlanGuestImage(hq);
    CHECK_EQ(hp.elementBytes, 8u);
    CHECK((hp.uploadFill == std::array<std::uint32_t, 4>{0x3c003c00u, 0x3c003c00u, 0x3c003c00u, 0x3c003c00u}));
}

TEST(guest_image_dcc_other_keys_refuse_by_name) {
    auto r = Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX);
    r.dccAddress = 0x20000000;
    auto q = Request(r, Shape::Image2D, "texture2d<float>");
    q.dccKeys = std::nullopt;  // unreadable
    CHECK_EQ(RefusalOf(q), std::string("GX-TEX-DCC"));
    for (const auto keys : {DccKeyState::ClearRegister, DccKeyState::ClearSingle, DccKeyState::Mixed}) {
        q.dccKeys = keys;
        CHECK_EQ(RefusalOf(q), std::string("GX-TEX-DCC"));
    }
    // AnyPS5 refuses 0001/1110 of a converted format too.
    q.convertedFormat = true;
    q.dccKeys = DccKeyState::Clear1110;
    CHECK_EQ(RefusalOf(q), std::string("GX-TEX-DCC"));
    q.dccKeys = DccKeyState::Clear1111;
    CHECK_EQ(RefusalOf(q), std::string());
    // A clear code the format cannot encode (R5G6B5 is not in FillDccClear's table); 0000 always encodes.
    auto p = Resource(133, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX);
    p.dccAddress = 0x20000000;
    auto pq = Request(p, Shape::Image2D, "texture2d<float>");
    pq.dccKeys = DccKeyState::Clear1111;
    CHECK_EQ(RefusalOf(pq), std::string("GX-TEX-DCC"));
    pq.dccKeys = DccKeyState::Clear0000;
    CHECK_EQ(RefusalOf(pq), std::string());
    // A store to a fast-cleared image would need its keys marked uncompressed after the write-back.
    auto s = Request(r, Shape::Image2D, "texture2d<float, access::read_write>", true);
    s.dccKeys = DccKeyState::Clear0000;
    CHECK_EQ(RefusalOf(s), std::string("GX-TEX-DCC-STORE"));
    s.written = false;  // read-only storage binding of a cleared image reads the clear
    CHECK(PlanGuestImage(s).uploadFill.has_value());
    // Keys for a surface without DCC metadata are a caller bug.
    auto n = Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX), Shape::Image2D, "texture2d<float>");
    n.dccKeys = DccKeyState::Uncompressed;
    CHECK_THROWS(PlanGuestImage(n));
}

TEST(guest_image_min_lod_clamp_goes_to_the_sampler) {
    // AnyPS5 EffectiveMinLod: MIN_LOD 1.5 over levels 0..3 -> 1.5; the view keeps all levels, the samplers get 1.5.
    auto r = Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 4);
    r.minLod = 256 + 128;
    CHECK_EQ(ViewMinLod(r), 1.5f);
    const auto plan = PlanGuestImage(Request(r, Shape::Image2D, "texture2d<float>"));
    CHECK_EQ(plan.viewMinLod, 1.5f);
    CHECK_EQ(plan.view.baseLevel, 0u);
    CHECK_EQ(plan.view.levelCount, 4u);
    // Relative to the view's base level: BASE_LEVEL 1, MIN_LOD 2.5 -> 1.5 above the base.
    auto b = Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 4);
    b.baseLevel = 1;
    b.minLod = 2 * 256 + 128;
    CHECK_EQ(ViewMinLod(b), 1.5f);
    CHECK_EQ(PlanGuestImage(Request(b, Shape::Image2D, "texture2d<float>")).viewMinLod, 1.5f);
    // At or below BASE_LEVEL: no clamp (AnyPS5 cannot bind it either); past LAST_LEVEL: bounded by it.
    b.minLod = 256;
    CHECK_EQ(ViewMinLod(b), 0.0f);
    b.minLod = 15 * 256;
    CHECK_EQ(ViewMinLod(b), 2.0f);  // LAST_LEVEL 3 - BASE_LEVEL 1
    // No clamp: unchanged plans.
    CHECK_EQ(PlanGuestImage(Request(Resource(56, 64, 64, TextureDimension::k2D, TextureTileMode::kR64KBX, 4), Shape::Image2D, "texture2d<float>")).viewMinLod, 0.0f);
    // Unnormalized coordinates with a clamp are refused (AnyPS5 resolveImageBinding).
    auto un = Request(r, Shape::Image2D, "texture2d<float>");
    un.unnormalized = true;
    un.unnormalizedBaseLevel = true;
    CHECK_THROWS(PlanGuestImage(un));
}

TEST(guest_image_1d_textures_are_height1_2d_arrays) {
    // GX-TEX-1DMIP: shaderc declares 1D images as texture2d / texture2d_array (SPIRV-Cross texture_1D_as_2D); 1D
    // guest surfaces become height-1 2D-array host textures, so their mip chain survives (Metal 1D textures have none).
    const auto oneD = Resource(56, 256, 1, TextureDimension::k1D, TextureTileMode::kLinear, 5);
    const auto plan = PlanGuestImage(Request(oneD, Shape::Image1D, "texture2d<float>"));
    CHECK_EQ(plan.texture.type, Mtl::TextureType2DArray);
    CHECK_EQ(plan.texture.height, 1u);
    CHECK_EQ(plan.texture.mipCount, 5u);
    CHECK_EQ(plan.texture.arrayLength, 1u);
    CHECK_EQ(plan.view.type, Mtl::TextureType2D);
    CHECK_EQ(plan.view.levelCount, 5u);
    CHECK_EQ(plan.uploadCopies.size(), std::size_t(5));
    for (const auto& c : plan.uploadCopies) CHECK_EQ(c.height, 1u);
    CHECK_EQ(plan.uploadCopies[4].width, 16u);
    // Detile -> upload -> storage write-back round trip over the 1D mip layout (tiled and linear).
    RoundTrip(oneD, Shape::Image1D, "texture2d<float>", "texture2d<float, access::write>", 901);
    RoundTrip(Resource(56, 300, 1, TextureDimension::k1D, TextureTileMode::kStandard64KB, 4), Shape::Image1D, "texture2d<float>", "texture2d<float, access::write>", 902);
    // 1D array: every layer through a texture2d_array view.
    const auto array = Resource(56, 128, 1, TextureDimension::k1DArray, TextureTileMode::kLinear, 3, 3);
    const auto arrayPlan = PlanGuestImage(Request(array, Shape::Image1DArray, "texture2d_array<float>"));
    CHECK_EQ(arrayPlan.texture.type, Mtl::TextureType2DArray);
    CHECK_EQ(arrayPlan.texture.arrayLength, 4u);
    CHECK_EQ(arrayPlan.view.type, Mtl::TextureType2DArray);
    CHECK_EQ(arrayPlan.view.sliceCount, 4u);
    RoundTrip(array, Shape::Image1DArray, "texture2d_array<float>", "texture2d_array<float, access::write>", 903);
    // A texture1d binding comes from a variant built without the lowering: refused, not bound to a 2D array.
    CHECK_THROWS(PlanGuestImage(Request(oneD, Shape::Image1D, "texture1d<float>")));
    CHECK_EQ(RefusalOf(Request(oneD, Shape::Image1D, "texture2d<float>")), std::string());  // no longer GX-TEX-1DMIP
}
