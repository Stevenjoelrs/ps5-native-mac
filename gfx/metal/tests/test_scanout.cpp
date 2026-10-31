// SPDX-License-Identifier: GPL-2.0-only
// GPU scanout decode (core/ScanoutMath.h, run by kernels/PresentDecode.metal) against AnyPS5's
// DecodeDisplayBuffer arithmetic: the reference below is a verbatim transcription of AnyPS5
// Execution/src/DisplayBuffer.cpp (rev 7181fe9) tileOffset/tileOffset64/texelOffset/decodeTexel/
// decodeHalfFloatTexel, calling AnyPS5's own header-only HalfFloatScanoutCode and PqToSdrPixel.
#include "Scanout.hpp"
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Execution/include/PqToSdr.hpp"
#include "prx/libSceAgcDriver/Graphics/include/HalfFloatScanout.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <random>
#include <vector>

using namespace AgcDriver::Metal;
namespace SM = AgcDriver::Metal::ScanoutMath;

namespace {

// --- reference: AnyPS5 DisplayBuffer.cpp, verbatim apart from the DisplayBuffer struct fields ---
std::uint32_t tileOffset(std::uint32_t x, std::uint32_t y) {
    return ((y << 4u) & 0x0070u) ^ ((y << 5u) & 0x0f00u) ^ ((y << 9u) & 0x1000u) ^ ((y << 8u) & 0x4000u) ^ ((x << 2u) & 0x000cu) ^ ((x << 5u) & 0x0380u) ^ ((x << 4u) & 0x0400u) ^ ((x << 6u) & 0x0800u) ^ ((x << 9u) & 0xa000u);
}
std::uint32_t tileOffset64(std::uint32_t x, std::uint32_t y) {
    return ((x << 3u) & 0x0008u) ^ ((x << 4u) & 0x0460u) ^ ((x << 5u) & 0x0300u) ^ ((x << 6u) & 0x0800u) ^ ((x << 9u) & 0x8000u) ^ ((x << 10u) & 0x2000u) ^ ((y << 4u) & 0x0010u) ^ ((y << 6u) & 0x0080u) ^ ((y << 5u) & 0x0f00u) ^ ((y << 10u) & 0x5000u);
}
std::size_t texelOffset(std::uint32_t width, std::uint32_t tilingMode, std::uint32_t pitchInPixel, std::uint32_t x, std::uint32_t y, std::uint32_t texelBytes) {
    if (tilingMode == 1) {
        const auto pitch = pitchInPixel == 0 ? width : pitchInPixel;
        return (static_cast<std::size_t>(y) * pitch + x) * texelBytes;
    }
    const auto blocksPerRow = (width + 127u) / 128u;
    const auto blockHeight = 65536u / 128u / texelBytes;
    const auto block = static_cast<std::size_t>(y / blockHeight) * blocksPerRow + x / 128u;
    return block * 65536u + (texelBytes == 8u ? tileOffset64(x, y) : tileOffset(x, y));
}
void decodeHalfFloatTexel(const std::byte* texel, std::byte* pixel, bool redLow) {
    std::array<std::uint16_t, 4> halves{};
    std::memcpy(halves.data(), texel, sizeof(halves));
    pixel[0] = static_cast<std::byte>(AgcDriver::Graphics::HalfFloatScanoutCode(halves[redLow ? 2 : 0], false));
    pixel[1] = static_cast<std::byte>(AgcDriver::Graphics::HalfFloatScanoutCode(halves[1], false));
    pixel[2] = static_cast<std::byte>(AgcDriver::Graphics::HalfFloatScanoutCode(halves[redLow ? 0 : 2], false));
    pixel[3] = static_cast<std::byte>(AgcDriver::Graphics::HalfFloatScanoutCode(halves[3], true));
}
void decodeTexel(const std::byte* texel, std::byte* pixel, bool rgba, bool tenBit, bool pq) {
    if (pq) {
        std::uint32_t word = 0;
        std::memcpy(&word, texel, 4);
        const auto converted = AgcDriver::PqToSdrPixel(word, rgba, AgcDriver::SdrToneMapLuminanceNits);
        for (std::size_t i = 0; i < converted.size(); ++i) pixel[i] = static_cast<std::byte>(converted[i]);
        return;
    }
    if (tenBit) {
        std::uint32_t word = 0;
        std::memcpy(&word, texel, 4);
        const auto red = static_cast<std::byte>((word >> 2u) & 0xffu);
        const auto green = static_cast<std::byte>((word >> 12u) & 0xffu);
        const auto blue = static_cast<std::byte>((word >> 22u) & 0xffu);
        pixel[0] = rgba ? blue : red;
        pixel[1] = green;
        pixel[2] = rgba ? red : blue;
        pixel[3] = std::byte{0xff};
        return;
    }
    pixel[0] = texel[rgba ? 2 : 0];
    pixel[1] = texel[1];
    pixel[2] = texel[rgba ? 0 : 2];
    pixel[3] = texel[3];
}
// --- end of reference ---

std::uint32_t Packed(const std::byte* p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// One pixel through the kernel's code path (what anyps5_present_decode computes per thread).
std::uint32_t KernelPixel(const SM::ScanoutParams& p, const std::vector<std::byte>& surface, const std::vector<std::byte>& lut, std::uint32_t x, std::uint32_t y) {
    const auto offset = SM::smTexelOffset(p, x, y);
    std::uint32_t w0, w1 = 0;
    std::memcpy(&w0, surface.data() + offset, 4);
    if (p.texelBytes == 8) std::memcpy(&w1, surface.data() + offset + 4, 4);
    const auto* codes = reinterpret_cast<const std::uint8_t*>(lut.data() + SM_LUT_HALF_CODES);
    const auto* nits = reinterpret_cast<const float*>(lut.data() + SM_LUT_PQ_NITS);
    const auto* thresholds = reinterpret_cast<const float*>(lut.data() + SM_LUT_SRGB_THRESHOLDS);
    switch (p.mode) {
        case SM_MODE_HALF: return SM::smDecodeHalf(w0, w1, p.redLow, codes);
        case SM_MODE_PQ: return SM::smDecodePq(w0, p.redLow, p.whiteNits, nits, thresholds);
        case SM_MODE_TENBIT: return SM::smDecodeTenBit(w0, p.redLow);
        default: return SM::smDecode8888(w0, p.redLow);
    }
}

std::vector<std::byte> Lut() {
    std::vector<std::byte> lut(SM_LUT_BYTES);
    BuildScanoutLut(lut);
    return lut;
}

}

TEST(scanout_tables_match_anyps5) {
    const auto lut = Lut();
    const auto* codes = reinterpret_cast<const std::uint8_t*>(lut.data());
    for (std::uint32_t h = 0; h < 65536; ++h) {
        CHECK_EQ(codes[h], AgcDriver::Graphics::HalfFloatScanoutCode(static_cast<std::uint16_t>(h), false));
        CHECK_EQ(codes[65536 + h], AgcDriver::Graphics::HalfFloatScanoutCode(static_cast<std::uint16_t>(h), true));
    }
    // sRGB thresholds reproduce SrgbEncode8 exactly: dense sweep of [0, 1] plus every threshold's
    // neighbours and out-of-range values.
    const auto* thresholds = reinterpret_cast<const float*>(lut.data() + SM_LUT_SRGB_THRESHOLDS);
    for (std::uint32_t i = 0; i <= 1u << 20; ++i) {
        const float v = static_cast<float>(i) / static_cast<float>(1u << 20);
        CHECK_EQ(SM::smSrgbCode(v, thresholds), static_cast<std::uint32_t>(AgcDriver::SrgbEncode8(v)));
    }
    for (std::uint32_t k = 0; k < 255; ++k) {
        for (const float v : {thresholds[k], std::nextafter(thresholds[k], 0.0f), std::nextafter(thresholds[k], 2.0f)})
            CHECK_EQ(SM::smSrgbCode(v, thresholds), static_cast<std::uint32_t>(AgcDriver::SrgbEncode8(v)));
    }
    CHECK_EQ(SM::smSrgbCode(-1.0f, thresholds), 0u);
    CHECK_EQ(SM::smSrgbCode(7.0f, thresholds), 255u);
}

TEST(scanout_decode_matches_anyps5_decode_display_buffer) {
    const auto lut = Lut();
    std::mt19937 rng(7);
    struct Case {
        std::uint32_t width, height, tiling, pitch;
        ScanoutFormat format;
    };
    const Case cases[] = {
        {300, 140, 0, 0, {false, false, false, false}},  // B8G8R8A8, tiled, partial blocks
        {300, 140, 0, 0, {false, false, false, true}},   // R8G8B8A8
        {256, 130, 1, 320, {false, false, false, true}}, // linear with pitch
        {200, 130, 0, 0, {false, false, true, false}},   // 10-bit B
        {200, 130, 0, 0, {false, false, true, true}},    // 10-bit R
        {260, 70, 0, 0, {true, false, false, true}},     // R16G16B16A16F (64 KiB blocks of 128x64)
        {260, 70, 0, 0, {true, false, false, false}},    // B16G16R16A16F
        {200, 130, 0, 0, {false, true, true, true}},     // PQ R10G10B10A2
        {200, 130, 1, 0, {false, true, true, false}},    // PQ B, linear
    };
    std::uint32_t pqMaxDelta = 0;
    std::uint64_t pqDiffering = 0, pqPixels = 0;
    for (const auto& c : cases) {
        const auto p = MakeScanoutParams(c.width, c.height, c.tiling, c.pitch, c.format);
        // Surface bytes as AnyPS5 sizes them (DisplayBufferSize).
        const auto texel = p.texelBytes;
        const auto blockHeight = 65536u / 128u / texel;
        const std::size_t bytes = c.tiling == 1 ? static_cast<std::size_t>(p.pitch) * c.height * texel : static_cast<std::size_t>((c.width + 127) / 128) * ((c.height + blockHeight - 1) / blockHeight) * 65536u;
        std::vector<std::byte> surface(bytes);
        for (auto& b : surface) b = static_cast<std::byte>(rng() & 0xff);
        for (std::uint32_t y = 0; y < c.height; ++y) {
            for (std::uint32_t x = 0; x < c.width; ++x) {
                const auto ref = texelOffset(c.width, c.tiling, c.pitch, x, y, texel);
                CHECK_EQ(static_cast<std::size_t>(SM::smTexelOffset(p, x, y)), ref);
                std::byte pixel[4];
                // DecodeDisplayBuffer: half floats via texelOffset(8); the 4-byte formats via the
                // 128-row block formula, which equals texelOffset(4) (checked above).
                if (c.format.halfFloat) decodeHalfFloatTexel(surface.data() + ref, pixel, c.format.redLow);
                else decodeTexel(surface.data() + ref, pixel, c.format.redLow, c.format.tenBit, c.format.pq);
                const auto expected = Packed(pixel);
                const auto got = KernelPixel(p, surface, lut, x, y);
                if (c.format.pq) {
                    ++pqPixels;
                    if (got != expected) ++pqDiffering;
                    for (int i = 0; i < 4; ++i) {
                        const int d = static_cast<int>((got >> (8 * i)) & 0xff) - static_cast<int>((expected >> (8 * i)) & 0xff);
                        pqMaxDelta = std::max<std::uint32_t>(pqMaxDelta, static_cast<std::uint32_t>(d < 0 ? -d : d));
                    }
                } else {
                    CHECK_EQ(got, expected);
                }
            }
        }
    }
    CHECK(pqPixels > 0);
    CHECK(pqMaxDelta <= 1u);  // documented float tolerance of the PQ path (ScanoutMath.h)
    std::printf("  [scanout] PQ: %llu of %llu pixels differ from the CPU path, max delta %u\n", static_cast<unsigned long long>(pqDiffering), static_cast<unsigned long long>(pqPixels), pqMaxDelta);
}
