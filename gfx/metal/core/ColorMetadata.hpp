// Colour-target metadata (CMASK fast clears, DCC keys) as the Metal backend evaluates it: the API-neutral
// halves of AnyPS5's Graphics/src/DccMetadata.cpp (ByteKeys, LayoutFor, One, FillDccClear, DccKeyCount) and
// Draw.cpp (clearTexel, colorKeyCount, readCmask), rev 7181fe9.
// SPDX-License-Identifier: GPL-2.0-only
//
// Host textures are never DCC compressed and never carry CMASK state, so the Metal backend only needs to
// know, per colour target, whether the guest metadata says "the surface reads as one texel" (a fast clear)
// and which texel. The device then materialises the clear (fill of the guest surface, AnyPS5's
// storeClearTexels, or a pass load action) and marks the metadata expanded/uncompressed.
#ifndef ANYPS5_GFX_METAL_CORE_COLORMETADATA_HPP
#define ANYPS5_GFX_METAL_CORE_COLORMETADATA_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Graphics {
class CmaskLayout;
}

namespace AgcDriver::Metal {

// Mirrors Graphics::DccKeys.
enum class DccKeyState : std::uint8_t { Uncompressed, Clear0000, Clear0001, Clear1110, Clear1111, ClearRegister, ClearSingle, Mixed };
inline constexpr std::size_t DccKeyBlockBytes = 256;  // one key byte per 256 surface bytes
inline constexpr std::uint8_t DccUncompressedKey = 0xff;

// The keys covering a surface when they all agree (AnyPS5 ByteKeys over a uniform range), else Mixed.
DccKeyState ClassifyDccKeys(std::span<const std::uint8_t> keys);
bool IsDccClearState(DccKeyState keys);
// AnyPS5 DccKeyBytes / DccKeyCount(tileMode, ...) / Draw.cpp colorKeyCount: the key bytes a colour target's
// metadata spans. `r64kbx` = TextureTileMode::kR64KBX.
std::size_t DccKeyBytes(std::uint64_t surfaceBytes);
std::size_t ColorTargetKeyCount(bool r64kbx, std::uint32_t elementBytes, std::uint32_t width, std::uint32_t height, std::uint64_t surfaceBytes, std::uint32_t mipCount, std::uint32_t depth, bool pipeAligned);
// Draw.cpp clearTexel: the element a fast clear stands for (ClearRegister: CB_COLOR_CLEAR_WORD0/1; the four
// constant codes through FillDccClear). nullopt when the format has no encoding of the code (AnyPS5 throws
// there; the caller decides).
std::optional<std::array<std::byte, 16>> ClearTexel(std::uint32_t vkFormat, std::uint32_t elementBytes, DccKeyState keys, bool alphaOnMsb, const std::array<std::uint32_t, 2>& clearWords);
// The 16-byte fill pattern of a texel repeated (elementBytes divides 16): a uniform surface is the same bytes
// in every tiling, so the guest surface can be filled linearly (AnyPS5 writeTexels).
std::array<std::uint32_t, 4> RepeatTexel(const std::array<std::byte, 16>& texel, std::uint32_t elementBytes);

// CMASK (readCmask): all 0xff = expanded; all 0 or every 8x8 tile code 0 = cleared; else the cleared tiles.
struct CmaskState {
    enum class Kind : std::uint8_t { Expanded, Cleared, Partial } kind = Kind::Expanded;
    std::vector<std::uint32_t> clearedTiles;
};
CmaskState ReadCmask(std::span<const std::byte> mask, const Graphics::CmaskLayout& layout);

}

#endif
