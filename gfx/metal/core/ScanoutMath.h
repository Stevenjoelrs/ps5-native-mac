// VideoOut scanout decode, shared verbatim by the GPU present kernel (kernels/PresentDecode.metal) and
// the C++ unit tests, which compare it with AnyPS5's own DecodeDisplayBuffer arithmetic. Port of AnyPS5
// Execution/src/DisplayBuffer.cpp (tileOffset, tileOffset64, texelOffset, decodeTexel,
// decodeHalfFloatTexel) and Execution/include/PqToSdr.hpp (PqToSdrLinear, PqToneMap), rev 7181fe9.
// SPDX-License-Identifier: GPL-2.0-only
//
// Exactness: the 8-bit, 10-bit and half-float paths are integer/table lookups and match AnyPS5 bit for
// bit (the half-float codes and the PQ EOTF come from AnyPS5's own tables, uploaded once; sRGB encoding
// is a threshold count over a table derived from AnyPS5's SrgbEncode8). The PQ path's float arithmetic
// (BT.2020 -> BT.709 matrix, tone map) may differ from the CPU in the last bit, i.e. by at most one
// 8-bit code at a rounding boundary (unit test: max |delta| <= 1).
//
// Language subset: valid MSL 3.1 and C++17; ANYPS5_SCANOUT_MSL selects the MSL spelling.
#ifndef ANYPS5_GFX_METAL_CORE_SCANOUTMATH_H
#define ANYPS5_GFX_METAL_CORE_SCANOUTMATH_H

#ifdef ANYPS5_SCANOUT_MSL
#define SM_FN inline
#define SM_LUT(T) device const T*
#define SM_MAX(a, b) max(a, b)
#define SM_MIN(a, b) min(a, b)
#define SM_NS_BEGIN
#define SM_NS_END
#else
#include <algorithm>
#include <cstdint>
#define SM_FN inline
#define SM_LUT(T) const T*
#define SM_MAX(a, b) std::max(a, b)
#define SM_MIN(a, b) std::min(a, b)
#define SM_NS_BEGIN namespace AgcDriver { namespace Metal { namespace ScanoutMath {
#define SM_NS_END } } }
#endif

SM_NS_BEGIN

#ifndef ANYPS5_SCANOUT_MSL
typedef std::uint32_t uint;
typedef std::uint8_t uchar;
#endif

#define SM_MODE_8888 0u
#define SM_MODE_TENBIT 1u
#define SM_MODE_PQ 2u
#define SM_MODE_HALF 3u

// Lookup buffer layout (bytes): half-float scanout codes [kind][65536] (kind 0 colour, 1 alpha), the PQ
// EOTF in nits (1024 floats), the sRGB encode thresholds (255 floats: the smallest linear value whose
// SrgbEncode8 is >= code, codes 1..255).
#define SM_LUT_HALF_CODES 0u
#define SM_LUT_PQ_NITS 131072u
#define SM_LUT_SRGB_THRESHOLDS (131072u + 4096u)
#define SM_LUT_BYTES (131072u + 4096u + 1020u)

// Kernel parameters (setBytes at buffer(2), 36 bytes).
struct ScanoutParams {
    uint width;
    uint height;
    uint pitch;        // linear: pixels per row (pitchInPixel or width)
    uint tiled;        // 1: 64 KiB tiled (VideoOut tilingMode 0), 0: linear (tilingMode 1)
    uint texelBytes;   // 4, or 8 for half-float scanouts
    uint blocksPerRow; // (width + 127) / 128
    uint mode;         // SM_MODE_*
    uint redLow;       // DisplayRedLow (R8G8B8A8 / R16G16B16A16F / R10G10B10A2 PQ layouts)
    float whiteNits;   // SdrToneMapLuminanceNits
};

SM_FN uint smTileOffset(uint x, uint y) {
    return ((y << 4u) & 0x0070u) ^ ((y << 5u) & 0x0f00u) ^ ((y << 9u) & 0x1000u) ^ ((y << 8u) & 0x4000u) ^ ((x << 2u) & 0x000cu) ^ ((x << 5u) & 0x0380u) ^ ((x << 4u) & 0x0400u) ^ ((x << 6u) & 0x0800u) ^ ((x << 9u) & 0xa000u);
}

SM_FN uint smTileOffset64(uint x, uint y) {
    return ((x << 3u) & 0x0008u) ^ ((x << 4u) & 0x0460u) ^ ((x << 5u) & 0x0300u) ^ ((x << 6u) & 0x0800u) ^ ((x << 9u) & 0x8000u) ^ ((x << 10u) & 0x2000u) ^ ((y << 4u) & 0x0010u) ^ ((y << 6u) & 0x0080u) ^ ((y << 5u) & 0x0f00u) ^ ((y << 10u) & 0x5000u);
}

// Byte offset of texel (x, y) in the scanout (DisplayBuffer.cpp texelOffset).
SM_FN uint smTexelOffset(ScanoutParams p, uint x, uint y) {
    if (p.tiled == 0u) return (y * p.pitch + x) * p.texelBytes;
    uint blockHeight = 65536u / 128u / p.texelBytes;
    uint block = (y / blockHeight) * p.blocksPerRow + x / 128u;
    return block * 65536u + (p.texelBytes == 8u ? smTileOffset64(x, y) : smTileOffset(x, y));
}

// The decoded pixel as DecodeDisplayBuffer stores it (bytes B, G, R, A in memory order), packed
// little-endian into a uint: byte 0 = pixel[0].
SM_FN uint smPack(uint b0, uint b1, uint b2, uint b3) { return (b0 & 0xffu) | ((b1 & 0xffu) << 8u) | ((b2 & 0xffu) << 16u) | ((b3 & 0xffu) << 24u); }

SM_FN uint smDecode8888(uint word, uint redLow) {
    uint t0 = word & 0xffu, t1 = (word >> 8u) & 0xffu, t2 = (word >> 16u) & 0xffu, t3 = word >> 24u;
    return redLow != 0u ? smPack(t2, t1, t0, t3) : smPack(t0, t1, t2, t3);
}

SM_FN uint smDecodeTenBit(uint word, uint redLow) {
    uint red = (word >> 2u) & 0xffu;
    uint green = (word >> 12u) & 0xffu;
    uint blue = (word >> 22u) & 0xffu;
    return redLow != 0u ? smPack(blue, green, red, 0xffu) : smPack(red, green, blue, 0xffu);
}

// Half-float scanout: four halves (lo/hi of two words) through AnyPS5's code table.
SM_FN uint smDecodeHalf(uint word0, uint word1, uint redLow, SM_LUT(uchar) codes) {
    uint h0 = word0 & 0xffffu, h1 = word0 >> 16u, h2 = word1 & 0xffffu, h3 = word1 >> 16u;
    uint first = redLow != 0u ? h2 : h0;
    uint third = redLow != 0u ? h0 : h2;
    return smPack(codes[first], codes[h1], codes[third], codes[65536u + h3]);
}

SM_FN float smPqToneMap(float luminance, float relativeWhite) {
    const float knee = 0.75f;
    if (luminance <= knee) return luminance;
    float t = (luminance - knee) / (1.0f - knee);
    float w = (relativeWhite - knee) / (1.0f - knee);
    return knee + (1.0f - knee) * t * (1.0f + t / (w * w)) / (1.0f + t);
}

// SrgbEncode8 as a threshold count (exact for every float, given AnyPS5's encoder is monotone).
SM_FN uint smSrgbCode(float linear, SM_LUT(float) thresholds) {
    uint low = 0u, high = 255u;  // code = number of thresholds <= linear
    while (low < high) {
        uint middle = (low + high) / 2u;
        if (thresholds[middle] <= linear) low = middle + 1u;
        else high = middle;
    }
    return low;
}

// PqToSdrPixel: 10-bit PQ BT.2100 word -> 8-bit sRGB BT.709 (B, G, R, 0xff).
SM_FN uint smDecodePq(uint word, uint redLow, float whiteNits, SM_LUT(float) nits, SM_LUT(float) thresholds) {
    float low = nits[word & 0x3ffu];
    float green = nits[(word >> 10u) & 0x3ffu];
    float high = nits[(word >> 20u) & 0x3ffu];
    float red = redLow != 0u ? low : high;
    float blue = redLow != 0u ? high : low;
    float referenceWhite = SM_MIN(203.0f, whiteNits);
    float r2020 = red / referenceWhite;
    float g2020 = green / referenceWhite;
    float b2020 = blue / referenceWhite;
    float r = SM_MAX(1.6604910f * r2020 - 0.5876411f * g2020 - 0.0728499f * b2020, 0.0f);
    float g = SM_MAX(-0.1245505f * r2020 + 1.1328999f * g2020 - 0.0083494f * b2020, 0.0f);
    float b = SM_MAX(-0.0181508f * r2020 - 0.1005789f * g2020 + 1.1187297f * b2020, 0.0f);
    float luminance = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (luminance > 0.0f) {
        float scale = smPqToneMap(luminance, whiteNits / referenceWhite) / luminance;
        r = SM_MIN(r * scale, 1.0f);
        g = SM_MIN(g * scale, 1.0f);
        b = SM_MIN(b * scale, 1.0f);
    }
    return smPack(smSrgbCode(b, thresholds), smSrgbCode(g, thresholds), smSrgbCode(r, thresholds), 0xffu);
}

SM_NS_END

#endif
