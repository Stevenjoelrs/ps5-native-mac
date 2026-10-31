// SPDX-License-Identifier: GPL-2.0-only
#include "Formats.hpp"
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include <cmath>
#include <set>

using namespace AgcDriver::Metal;

namespace {
// Every guest format in AnyPS5's kFormatLookup (TextureFormat.cpp rev 7181fe9).
constexpr std::uint32_t kGuestFormats[] = {1, 2, 5, 6, 7, 8, 11, 12, 13, 14, 15, 18, 19, 20, 21, 22, 23, 24, 27, 28, 29, 36, 50, 51, 54, 55, 56, 57, 60, 61, 62, 63, 64, 65, 66, 69, 70, 71, 72, 73, 74, 75, 76, 77, 128, 129, 130, 132, 133, 134, 136, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179, 180, 181, 182};
}

TEST(formats_every_guest_format_maps_or_is_a_tracked_gap) {
    std::set<std::uint32_t> gaps;
    for (const auto guest : kGuestFormats) {
        const auto vk = AgcDriver::Graphics::ResolveTextureFormatValue(guest);
        const auto info = MapFormat(vk);
        if (!info) {
            gaps.insert(guest);
            const auto reason = FormatGapReason(vk);
            CHECK(reason.find("[GX-FMT-") != std::string::npos);
            continue;
        }
        CHECK(info->format != Mtl::PixelFormatInvalid);
        CHECK_EQ(info->bytesPerElement, AgcDriver::Graphics::BytesPerElement(guest));
        CHECK_EQ(info->compressed, AgcDriver::Graphics::IsBlockCompressed(guest));
        CHECK_EQ(info->blockWidth, AgcDriver::Graphics::BlockWidth(guest));
        CHECK(!info->depth && !info->stencil);
    }
    // Exactly the formats Metal has no layout for: RGB32 (72-74) and signed RGB10A2 (51, 55).
    CHECK(gaps == (std::set<std::uint32_t>{51, 55, 72, 73, 74}));
}

TEST(formats_packed_bit_orders) {
    CHECK_EQ(MapFormat(Vk::FORMAT_A2B10G10R10_UNORM_PACK32)->format, Mtl::PixelFormatRGB10A2Unorm);
    CHECK_EQ(MapFormat(Vk::FORMAT_A2R10G10B10_UNORM_PACK32)->format, Mtl::PixelFormatBGR10A2Unorm);
    CHECK_EQ(MapFormat(Vk::FORMAT_B10G11R11_UFLOAT_PACK32)->format, Mtl::PixelFormatRG11B10Float);
    CHECK_EQ(MapFormat(Vk::FORMAT_E5B9G9R9_UFLOAT_PACK32)->format, Mtl::PixelFormatRGB9E5Float);
    CHECK_EQ(MapFormat(Vk::FORMAT_R5G6B5_UNORM_PACK16)->format, Mtl::PixelFormatB5G6R5Unorm);
    CHECK_EQ(MapFormat(Vk::FORMAT_A1R5G5B5_UNORM_PACK16)->format, Mtl::PixelFormatBGR5A1Unorm);
    const auto bgra4 = *MapFormat(Vk::FORMAT_B4G4R4A4_UNORM_PACK16);
    CHECK_EQ(bgra4.format, Mtl::PixelFormatABGR4Unorm);
    CHECK_EQ(bgra4.swizzle[0], Mtl::TextureSwizzleBlue);
    CHECK_EQ(bgra4.swizzle[2], Mtl::TextureSwizzleRed);
    CHECK_EQ(MapFormat(Vk::FORMAT_BC1_RGB_UNORM_BLOCK)->swizzle[3], Mtl::TextureSwizzleOne);
    CHECK(!MapFormat(Vk::FORMAT_E5B9G9R9_UFLOAT_PACK32)->colorRenderable);
    CHECK(!MapFormat(Vk::FORMAT_R8G8B8A8_SRGB)->shaderWritable);
    CHECK(MapFormat(Vk::FORMAT_R8G8B8A8_SRGB)->srgb);
}

TEST(formats_depth_mapping_and_bias) {
    // Default M5 plan (review G-0): exact guest formats, stencil as its own Stencil8 attachment.
    auto d16 = MapDepthFormat(Vk::FORMAT_D16_UNORM, false);
    CHECK_EQ(d16.depthFormat, Mtl::PixelFormatDepth16Unorm);
    CHECK_EQ(d16.stencilFormat, Mtl::PixelFormatInvalid);
    CHECK(!d16.widened && !d16.packed);
    auto d16s8 = MapDepthFormat(Vk::FORMAT_D16_UNORM, true);
    CHECK_EQ(d16s8.depthFormat, Mtl::PixelFormatDepth16Unorm);
    CHECK_EQ(d16s8.stencilFormat, Mtl::PixelFormatStencil8);
    CHECK(!d16s8.widened && !d16s8.packed);
    CHECK_EQ(MapDepthFormat(Vk::FORMAT_D16_UNORM_S8_UINT, false).stencilFormat, Mtl::PixelFormatStencil8);
    auto d32s8 = MapDepthFormat(Vk::FORMAT_D32_SFLOAT, true);
    CHECK_EQ(d32s8.depthFormat, Mtl::PixelFormatDepth32Float);
    CHECK_EQ(d32s8.stencilFormat, Mtl::PixelFormatStencil8);
    CHECK(!d32s8.widened);
    auto s8 = MapDepthFormat(Vk::FORMAT_S8_UINT, true);
    CHECK_EQ(s8.depthFormat, Mtl::PixelFormatInvalid);
    CHECK_EQ(s8.stencilFormat, Mtl::PixelFormatStencil8);
    auto d24 = MapDepthFormat(Vk::FORMAT_D24_UNORM_S8_UINT, true);
    CHECK_EQ(d24.depthFormat, Mtl::PixelFormatDepth32Float);
    CHECK(d24.widened);
    CHECK_THROWS(MapDepthFormat(Vk::FORMAT_R8_UNORM, false));
    // Packed fallback (only if separate stencil fails on the Mac): widened D32F+S8.
    auto packed = MapDepthFormat(Vk::FORMAT_D16_UNORM, true, false);
    CHECK(packed.packed && packed.widened);
    CHECK_EQ(packed.depthFormat, Mtl::PixelFormatDepth32Float_Stencil8);
    CHECK_EQ(packed.stencilFormat, Mtl::PixelFormatDepth32Float_Stencil8);
    CHECK(!MapDepthFormat(Vk::FORMAT_D32_SFLOAT, true, false).widened);

    // Exact formats: the constant bias goes to the encoder unchanged (also for D16+S8 now).
    auto same = PlanDepthBias(d16s8, 4.0f, 1.5f, 0.25f);
    CHECK(!same.needsShaderOffset);
    CHECK_EQ(same.encoderConstant, 4.0f);
    CHECK_EQ(same.slopeScale, 1.5f);
    // Widened (fallback / 24-bit guest): constant becomes an exact clip-space offset of c * unit.
    auto widened = PlanDepthBias(packed, 4.0f, 1.5f, 0.25f);
    CHECK(widened.needsShaderOffset);
    CHECK_EQ(widened.encoderConstant, 0.0f);
    CHECK(std::fabs(widened.shaderOffset - 4.0 / 65536.0) < 1e-15);
    CHECK_EQ(widened.clamp, 0.25f);
    CHECK(!PlanDepthBias(packed, 0.0f, 2.0f, 0.0f).needsShaderOffset);
}

TEST(formats_swizzle_mapping_and_composition) {
    CHECK_EQ(MapSwizzle(Vk::COMPONENT_SWIZZLE_IDENTITY, Mtl::TextureSwizzleGreen), Mtl::TextureSwizzleGreen);
    CHECK_EQ(MapSwizzle(Vk::COMPONENT_SWIZZLE_ONE, Mtl::TextureSwizzleRed), Mtl::TextureSwizzleOne);
    CHECK_EQ(MapSwizzle(Vk::COMPONENT_SWIZZLE_A, Mtl::TextureSwizzleRed), Mtl::TextureSwizzleAlpha);
    CHECK_THROWS(MapSwizzle(9, Mtl::TextureSwizzleRed));
    const std::array<Mtl::TextureSwizzle, 4> bgra{Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleRed, Mtl::TextureSwizzleAlpha};
    const std::array<Mtl::TextureSwizzle, 4> view{Mtl::TextureSwizzleRed, Mtl::TextureSwizzleRed, Mtl::TextureSwizzleZero, Mtl::TextureSwizzleAlpha};
    const auto composed = ComposeSwizzle(bgra, view);
    CHECK_EQ(composed[0], Mtl::TextureSwizzleBlue);
    CHECK_EQ(composed[1], Mtl::TextureSwizzleBlue);
    CHECK_EQ(composed[2], Mtl::TextureSwizzleZero);
    CHECK_EQ(composed[3], Mtl::TextureSwizzleAlpha);
    CHECK_EQ(DetileElementFormat(8), Mtl::PixelFormatRG32Uint);
    CHECK_THROWS(DetileElementFormat(3));
}
