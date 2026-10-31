// SPDX-License-Identifier: GPL-2.0-only
#include "ColorMetadata.hpp"
#include "ApiValues.hpp"
#include "Common.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ColorTargetLayout.hpp"
#include <algorithm>
#include <cstring>

namespace AgcDriver::Metal {

namespace {

// perf (GX-META-UNIFORM-SCAN): every byte of [data, data + size) equals data[0]. ClassifyDccKeys and ReadCmask ran a byte-at-a-time
// std::all_of over the whole key / mask array for every colour target of every draw (ClassifyDccKeys 260 + ReadCmask 88 of 7633
// command-processor samples in the q3-data gameplay sample). memcmp of the array against itself shifted by one byte is true
// exactly when all neighbours are equal, i.e. when all bytes are, and runs at memory speed (NEON in libsystem_platform).
bool AllBytesEqualToFirst(const unsigned char* data, std::size_t size) {
    return size <= 1 || std::memcmp(data, data + 1, size - 1) == 0;
}

DccKeyState ByteKeys(std::uint8_t key) {
    switch (key) {
        case 0x00: return DccKeyState::Clear0000;
        case 0x40: return DccKeyState::Clear0001;
        case 0x80: return DccKeyState::Clear1110;
        case 0xc0: return DccKeyState::Clear1111;
        case 0x20: return DccKeyState::ClearRegister;
        case 0x10: return DccKeyState::ClearSingle;
        case 0xff: return DccKeyState::Uncompressed;
        default: return DccKeyState::Mixed;
    }
}

enum class Kind { Unorm, Snorm, Uint, Sint, Float };
struct Layout {
    std::uint32_t channels;
    std::uint32_t bits[4];
    Kind kind;
};

// DccMetadata.cpp LayoutFor, verbatim table.
bool LayoutFor(std::uint32_t format, Layout& layout) {
    switch (format) {
        case Vk::FORMAT_R8_UNORM: case Vk::FORMAT_R8_SRGB: layout = {1, {8}, Kind::Unorm}; return true;
        case Vk::FORMAT_R8_UINT: layout = {1, {8}, Kind::Uint}; return true;
        case Vk::FORMAT_R16_UNORM: layout = {1, {16}, Kind::Unorm}; return true;
        case Vk::FORMAT_R16_SNORM: layout = {1, {16}, Kind::Snorm}; return true;
        case Vk::FORMAT_R16_UINT: layout = {1, {16}, Kind::Uint}; return true;
        case Vk::FORMAT_R16_SINT: layout = {1, {16}, Kind::Sint}; return true;
        case Vk::FORMAT_R16_SFLOAT: layout = {1, {16}, Kind::Float}; return true;
        case Vk::FORMAT_R8G8_UNORM: case Vk::FORMAT_R8G8_SRGB: layout = {2, {8, 8}, Kind::Unorm}; return true;
        case Vk::FORMAT_R8G8_SNORM: layout = {2, {8, 8}, Kind::Snorm}; return true;
        case Vk::FORMAT_R8G8_UINT: layout = {2, {8, 8}, Kind::Uint}; return true;
        case Vk::FORMAT_R8G8_SINT: layout = {2, {8, 8}, Kind::Sint}; return true;
        case Vk::FORMAT_R32_UINT: layout = {1, {32}, Kind::Uint}; return true;
        case Vk::FORMAT_R32_SINT: layout = {1, {32}, Kind::Sint}; return true;
        case Vk::FORMAT_R32_SFLOAT: layout = {1, {32}, Kind::Float}; return true;
        case Vk::FORMAT_R16G16_UNORM: layout = {2, {16, 16}, Kind::Unorm}; return true;
        case Vk::FORMAT_R16G16_SNORM: layout = {2, {16, 16}, Kind::Snorm}; return true;
        case Vk::FORMAT_R16G16_UINT: layout = {2, {16, 16}, Kind::Uint}; return true;
        case Vk::FORMAT_R16G16_SINT: layout = {2, {16, 16}, Kind::Sint}; return true;
        case Vk::FORMAT_R16G16_SFLOAT: layout = {2, {16, 16}, Kind::Float}; return true;
        case Vk::FORMAT_B10G11R11_UFLOAT_PACK32: layout = {3, {11, 11, 10}, Kind::Float}; return true;
        case Vk::FORMAT_A2B10G10R10_UNORM_PACK32: case Vk::FORMAT_A2R10G10B10_UNORM_PACK32: layout = {4, {10, 10, 10, 2}, Kind::Unorm}; return true;
        case Vk::FORMAT_A2B10G10R10_UINT_PACK32: layout = {4, {10, 10, 10, 2}, Kind::Uint}; return true;
        case Vk::FORMAT_R8G8B8A8_UNORM: case Vk::FORMAT_R8G8B8A8_SRGB: case Vk::FORMAT_B8G8R8A8_UNORM: case Vk::FORMAT_B8G8R8A8_SRGB: layout = {4, {8, 8, 8, 8}, Kind::Unorm}; return true;
        case Vk::FORMAT_R8G8B8A8_SNORM: layout = {4, {8, 8, 8, 8}, Kind::Snorm}; return true;
        case Vk::FORMAT_R8G8B8A8_UINT: layout = {4, {8, 8, 8, 8}, Kind::Uint}; return true;
        case Vk::FORMAT_R8G8B8A8_SINT: layout = {4, {8, 8, 8, 8}, Kind::Sint}; return true;
        case Vk::FORMAT_R32G32_UINT: layout = {2, {32, 32}, Kind::Uint}; return true;
        case Vk::FORMAT_R32G32_SINT: layout = {2, {32, 32}, Kind::Sint}; return true;
        case Vk::FORMAT_R32G32_SFLOAT: layout = {2, {32, 32}, Kind::Float}; return true;
        case Vk::FORMAT_R16G16B16A16_UNORM: layout = {4, {16, 16, 16, 16}, Kind::Unorm}; return true;
        case Vk::FORMAT_R16G16B16A16_SNORM: layout = {4, {16, 16, 16, 16}, Kind::Snorm}; return true;
        case Vk::FORMAT_R16G16B16A16_UINT: layout = {4, {16, 16, 16, 16}, Kind::Uint}; return true;
        case Vk::FORMAT_R16G16B16A16_SINT: layout = {4, {16, 16, 16, 16}, Kind::Sint}; return true;
        case Vk::FORMAT_R16G16B16A16_SFLOAT: layout = {4, {16, 16, 16, 16}, Kind::Float}; return true;
        case Vk::FORMAT_R32G32B32A32_UINT: layout = {4, {32, 32, 32, 32}, Kind::Uint}; return true;
        case Vk::FORMAT_R32G32B32A32_SINT: layout = {4, {32, 32, 32, 32}, Kind::Sint}; return true;
        case Vk::FORMAT_R32G32B32A32_SFLOAT: layout = {4, {32, 32, 32, 32}, Kind::Float}; return true;
        default: return false;
    }
}

// DccMetadata.cpp One: "1" in a channel of this kind and width.
std::uint64_t One(Kind kind, std::uint32_t bits) {
    switch (kind) {
        case Kind::Unorm:
        case Kind::Uint: return bits >= 64 ? ~0ull : (1ull << bits) - 1u;
        case Kind::Snorm:
        case Kind::Sint: return (1ull << (bits - 1u)) - 1u;
        case Kind::Float:
            switch (bits) {
                case 10: return 0x1e0u;
                case 11: return 0x3c0u;
                case 16: return 0x3c00u;
                case 32: return 0x3f800000u;
                default: break;
            }
            break;
    }
    throw MetalBackendError("DCC clear code: no encoding of 1.0 for this channel");
}

}

DccKeyState ClassifyDccKeys(std::span<const std::uint8_t> keys) {
    if (keys.empty()) return DccKeyState::Uncompressed;
    const auto first = keys.front();
    if (!AllBytesEqualToFirst(keys.data(), keys.size())) return DccKeyState::Mixed;
    return ByteKeys(first);
}

bool IsDccClearState(DccKeyState keys) {
    return keys == DccKeyState::Clear0000 || keys == DccKeyState::Clear0001 || keys == DccKeyState::Clear1110 || keys == DccKeyState::Clear1111 || keys == DccKeyState::ClearRegister;
}

std::size_t DccKeyBytes(std::uint64_t surfaceBytes) { return static_cast<std::size_t>(surfaceBytes / DccKeyBlockBytes); }

std::size_t ColorTargetKeyCount(bool r64kbx, std::uint32_t elementBytes, std::uint32_t width, std::uint32_t height, std::uint64_t surfaceBytes, std::uint32_t mipCount, std::uint32_t depth, bool pipeAligned) {
    const auto keys = DccKeyBytes(surfaceBytes);
    if (mipCount != 1 || depth != 1 || !pipeAligned) return keys;  // colorKeyCount
    if (!r64kbx || elementBytes != 4) return keys;                  // DccKeyCount
    constexpr std::uint64_t MetaBlockEdge = 512;
    constexpr std::uint64_t MetaBlockBytes = 4096;
    const auto console = (width + MetaBlockEdge - 1) / MetaBlockEdge * ((height + MetaBlockEdge - 1) / MetaBlockEdge) * MetaBlockBytes;
    return std::max(keys, static_cast<std::size_t>(console));
}

std::optional<std::array<std::byte, 16>> ClearTexel(std::uint32_t format, std::uint32_t elementBytes, DccKeyState keys, bool alphaOnMsb, const std::array<std::uint32_t, 2>& clearWords) {
    Require(elementBytes != 0 && elementBytes <= 16, "unexpected color element size");
    std::array<std::byte, 16> texel{};
    if (keys == DccKeyState::ClearRegister) {
        Require(elementBytes <= sizeof(clearWords), "the DCC register clear of a texel over 64 bits is not modeled");
        std::memcpy(texel.data(), clearWords.data(), elementBytes);
        return texel;
    }
    if (keys == DccKeyState::Clear0000) return texel;
    Layout layout{};
    if (!IsDccClearState(keys) || !LayoutFor(format, layout)) return std::nullopt;
    const bool color = keys == DccKeyState::Clear1110 || keys == DccKeyState::Clear1111;
    const bool alpha = keys == DccKeyState::Clear0001 || keys == DccKeyState::Clear1111;
    const int alphaChannel = layout.channels == 3 ? -1 : alphaOnMsb ? static_cast<int>(layout.channels) - 1 : 0;
    std::uint32_t bit = 0;
    for (std::uint32_t channel = 0; channel < layout.channels; ++channel) {
        const bool set = static_cast<int>(channel) == alphaChannel ? alpha : color;
        const auto value = set ? One(layout.kind, layout.bits[channel]) : 0u;
        for (std::uint32_t i = 0; i < layout.bits[channel]; ++i, ++bit)
            if (((value >> i) & 1u) != 0) texel[bit / 8u] |= static_cast<std::byte>(1u << (bit % 8u));
    }
    Require(bit / 8u == elementBytes, "DCC clear layout disagrees with the target's element size");
    return texel;
}

std::array<std::uint32_t, 4> RepeatTexel(const std::array<std::byte, 16>& texel, std::uint32_t elementBytes) {
    Require(elementBytes != 0 && 16 % elementBytes == 0, "a texel that does not divide 16 bytes cannot be a fill pattern");
    std::array<std::byte, 16> repeated{};
    for (std::size_t offset = 0; offset < repeated.size(); offset += elementBytes) std::memcpy(repeated.data() + offset, texel.data(), elementBytes);
    std::array<std::uint32_t, 4> pattern{};
    std::memcpy(pattern.data(), repeated.data(), repeated.size());
    return pattern;
}

CmaskState ReadCmask(std::span<const std::byte> mask, const Graphics::CmaskLayout& layout) {
    Require(mask.size() == layout.Bytes(), "CMASK bytes differ from the color target's CMASK layout");
    CmaskState state;
    const auto uniform = [&](std::byte value) { return !mask.empty() ? mask[0] == value && AllBytesEqualToFirst(reinterpret_cast<const unsigned char*>(mask.data()), mask.size()) : true; };
    if (uniform(std::byte{0xff})) return state;
    if (uniform(std::byte{0})) {
        state.kind = CmaskState::Kind::Cleared;
        return state;
    }
    for (std::uint32_t tileY = 0; tileY < layout.TilesY(); ++tileY) {
        for (std::uint32_t tileX = 0; tileX < layout.TilesX(); ++tileX) {
            const auto nibble = layout.Nibble(tileX, tileY);
            const auto code = (std::to_integer<std::uint32_t>(mask[nibble / 2u]) >> ((nibble % 2u) * 4u)) & 0xfu;
            if (code == 0u) state.clearedTiles.push_back(tileY * layout.TilesX() + tileX);
        }
    }
    if (state.clearedTiles.empty()) return state;
    state.kind = state.clearedTiles.size() == static_cast<std::size_t>(layout.TilesX()) * layout.TilesY() ? CmaskState::Kind::Cleared : CmaskState::Kind::Partial;
    if (state.kind == CmaskState::Kind::Cleared) state.clearedTiles.clear();
    return state;
}

}
