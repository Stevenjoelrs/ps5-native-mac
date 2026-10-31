// SPDX-License-Identifier: GPL-2.0-only
#include "ApiValues.hpp"
#include "ColorMetadata.hpp"
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ColorTargetLayout.hpp"
#include <cstring>

using namespace AgcDriver::Metal;

namespace {
std::uint32_t Word(const std::array<std::byte, 16>& t, std::size_t i) {
    std::uint32_t w;
    std::memcpy(&w, t.data() + 4 * i, 4);
    return w;
}
}

TEST(color_metadata_dcc_keys) {
    const std::vector<std::uint8_t> clear(64, 0x20), unc(64, 0xff), mixed{0xff, 0x20};
    CHECK(ClassifyDccKeys(clear) == DccKeyState::ClearRegister);
    CHECK(ClassifyDccKeys(unc) == DccKeyState::Uncompressed);
    CHECK(ClassifyDccKeys(mixed) == DccKeyState::Mixed);
    CHECK(ClassifyDccKeys(std::vector<std::uint8_t>(4, 0x10)) == DccKeyState::ClearSingle);
    CHECK(ClassifyDccKeys(std::vector<std::uint8_t>(4, 0x33)) == DccKeyState::Mixed);
    CHECK(IsDccClearState(DccKeyState::Clear1111) && !IsDccClearState(DccKeyState::ClearSingle));
    CHECK_EQ(DccKeyBytes(1 << 20), 4096u);
    // R64KBX 4-byte pipe-aligned 1920x1080: the console metadata block rule (4x3 blocks of 4 KiB).
    CHECK_EQ(ColorTargetKeyCount(true, 4, 1920, 1080, 1920ull * 1088 * 4, 1, 1, true), 4ull * 3 * 4096);
    CHECK_EQ(ColorTargetKeyCount(true, 4, 1920, 1080, 1920ull * 1088 * 4, 2, 1, true), DccKeyBytes(1920ull * 1088 * 4));
}

TEST(color_metadata_clear_texels_match_fill_dcc_clear) {
    const std::array<std::uint32_t, 2> words{0x11223344u, 0x55667788u};
    auto t = ClearTexel(Vk::FORMAT_R8G8B8A8_UNORM, 4, DccKeyState::Clear1111, true, words);
    CHECK(t && Word(*t, 0) == 0xffffffffu);
    t = ClearTexel(Vk::FORMAT_R8G8B8A8_UNORM, 4, DccKeyState::Clear0001, true, words);  // alpha = last channel
    CHECK(t && Word(*t, 0) == 0xff000000u);
    t = ClearTexel(Vk::FORMAT_R8G8B8A8_UNORM, 4, DccKeyState::Clear0001, false, words);  // alpha = first channel
    CHECK(t && Word(*t, 0) == 0x000000ffu);
    t = ClearTexel(Vk::FORMAT_R16G16B16A16_SFLOAT, 8, DccKeyState::Clear1110, true, words);
    CHECK(t && Word(*t, 0) == 0x3c003c00u && Word(*t, 1) == 0x00003c00u);
    t = ClearTexel(Vk::FORMAT_B10G11R11_UFLOAT_PACK32, 4, DccKeyState::Clear1111, true, words);  // 3 channels: no alpha
    CHECK(t && Word(*t, 0) == (0x3c0u | (0x3c0u << 11) | (0x1e0u << 22)));
    t = ClearTexel(Vk::FORMAT_R16G16_SNORM, 4, DccKeyState::Clear1110, true, words);
    CHECK(t && Word(*t, 0) == 0x00007fffu);
    t = ClearTexel(Vk::FORMAT_R32G32_SFLOAT, 8, DccKeyState::ClearRegister, true, words);
    CHECK(t && Word(*t, 0) == 0x11223344u && Word(*t, 1) == 0x55667788u);
    CHECK(!ClearTexel(Vk::FORMAT_BC1_RGBA_UNORM_BLOCK, 8, DccKeyState::Clear1111, true, words));
    CHECK(!ClearTexel(Vk::FORMAT_R8G8B8A8_UNORM, 4, DccKeyState::Mixed, true, words));
    std::array<std::byte, 16> texel{};
    texel[0] = std::byte{0xab};
    texel[1] = std::byte{0xcd};
    const auto p = RepeatTexel(texel, 2);
    CHECK(p[0] == 0xcdabcdabu && p[3] == 0xcdabcdabu);
    CHECK_THROWS(RepeatTexel(texel, 3));
}

TEST(color_metadata_cmask_states) {
    const AgcDriver::Graphics::CmaskLayout layout(64, 64);
    std::vector<std::byte> mask(layout.Bytes(), std::byte{0xff});
    CHECK(ReadCmask(mask, layout).kind == CmaskState::Kind::Expanded);
    std::fill(mask.begin(), mask.end(), std::byte{0});
    CHECK(ReadCmask(mask, layout).kind == CmaskState::Kind::Cleared);
    std::fill(mask.begin(), mask.end(), std::byte{0xff});
    const auto nibble = layout.Nibble(1, 2);
    mask[nibble / 2] &= static_cast<std::byte>(nibble % 2 ? 0x0f : 0xf0);
    const auto partial = ReadCmask(mask, layout);
    CHECK(partial.kind == CmaskState::Kind::Partial);
    CHECK_EQ(partial.clearedTiles.size(), 1u);
    CHECK_EQ(partial.clearedTiles[0], 2u * layout.TilesX() + 1u);
    CHECK_THROWS(ReadCmask(std::span<const std::byte>(mask).first(16), layout));
}
