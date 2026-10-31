// RDNA2 (PS5) surface addressing, shared verbatim by the MSL detile/retile kernels
// (gfx/metal/kernels/TextureDetile.metal) and the C++ reference / unit tests, so the CPU tests prove
// the exact arithmetic the GPU runs. Port of AnyPS5 Graphics/shaders/TextureDetile.comp
// (rev 7181fe9): equationBit/equationOffset/standardOffset/standard64Extra/blockOffset/blockExtent
// and the element address computation of main().
// SPDX-License-Identifier: GPL-2.0-only
//
// Language subset: plain uint arithmetic, structs passed by value, no pointers, no templates, so the
// same text is valid MSL 3.1 and C++17. ANYPS5_DETILE_MSL selects the MSL spelling.
#ifndef ANYPS5_GFX_METAL_CORE_DETILEMATH_H
#define ANYPS5_GFX_METAL_CORE_DETILEMATH_H

#ifdef ANYPS5_DETILE_MSL
#define ADT_FN inline
#define ADT_POPCOUNT(x) popcount(x)
#define ADT_NS_BEGIN
#define ADT_NS_END
#else
#include <cstdint>
#define ADT_FN inline
#define ADT_POPCOUNT(x) static_cast<uint>(__builtin_popcount(x))
#define ADT_NS_BEGIN namespace AgcDriver { namespace Metal { namespace DetileMath {
#define ADT_NS_END } } }
#endif

ADT_NS_BEGIN

#ifndef ANYPS5_DETILE_MSL
typedef std::uint32_t uint;
#endif

// Tile families (function constant TILE_FAMILY): 0 linear copy, 1 standard (256B/4KB/64KB S and D
// without equation table), 2 XOR equation.
#define ADT_FAMILY_LINEAR 0u
#define ADT_FAMILY_STANDARD 1u
#define ADT_FAMILY_EQUATION 2u

// Kernel parameters: byte-for-byte AnyPS5's TextureDetiler Push block (18 x uint, 72 bytes), bound with
// setBytes at buffer index 2 of the internal kernels.
struct DetileParams {
    uint srcBase;
    uint dstBase;
    uint width;
    uint height;
    uint pitchBytes;
    uint blocksPerRow;
    uint tail;
    uint tailX;
    uint tailY;
    uint elementBytes;
    uint slice;
    uint rangeBegin;
    uint rangeEnd;
    uint tiledBase;
    uint linearBase;
    uint columnBegin;
    uint rowBegin;
    uint pipeBankXor;
};

// The pipeline-constant part (AnyPS5 specialisation constants 0..21, same ids as MSL function
// constants): element size, block bytes, family, direction, 16 equation words, block extent override.
struct DetileConstants {
    uint elementBytes;
    uint blockBytes;
    uint family;
    uint retile;
    uint eq0, eq1, eq2, eq3, eq4, eq5, eq6, eq7, eq8, eq9, eq10, eq11, eq12, eq13, eq14, eq15;
    uint blockWidth;
    uint blockHeight;
};

ADT_FN uint adtEquationWord(DetileConstants c, uint bit) {
    switch (bit) {
        case 0u: return c.eq0;
        case 1u: return c.eq1;
        case 2u: return c.eq2;
        case 3u: return c.eq3;
        case 4u: return c.eq4;
        case 5u: return c.eq5;
        case 6u: return c.eq6;
        case 7u: return c.eq7;
        case 8u: return c.eq8;
        case 9u: return c.eq9;
        case 10u: return c.eq10;
        case 11u: return c.eq11;
        case 12u: return c.eq12;
        case 13u: return c.eq13;
        case 14u: return c.eq14;
        default: return c.eq15;
    }
}

// One address bit: parity of the coordinate bits the mask selects (x bits 0-11, y 12-23, slice 24-31).
ADT_FN uint adtEquationBit(uint mask, uint x, uint y, uint slice) {
    uint selected = (x & (mask & 0xfffu)) ^ ((y << 12) & (mask & 0xfff000u)) ^ ((slice << 24) & (mask & 0xff000000u));
    return ADT_POPCOUNT(selected) & 1u;
}

ADT_FN uint adtEquationOffset(DetileConstants c, uint x, uint y, uint slice) {
    uint offset = 0u;
    for (uint bit = 0u; bit < 16u; ++bit) {
        offset |= adtEquationBit(adtEquationWord(c, bit), x, y, slice) << bit;
    }
    return offset;
}

ADT_FN uint adtStandardOffset(uint elementBytes, uint x, uint y) {
    switch (elementBytes) {
        case 1u:
            return ((y << 4) & 0x1f0u) ^ ((y << 5) & 0x400u) ^ (x & 0x00fu) ^ ((x << 5) & 0x200u) ^ ((x << 6) & 0x800u);
        case 2u:
            return ((y << 4) & 0x070u) ^ ((y << 5) & 0x100u) ^ ((y << 6) & 0x400u) ^ ((x << 1) & 0x00eu) ^ ((x << 4) & 0x080u) ^ ((x << 5) & 0x200u) ^ ((x << 6) & 0x800u);
        case 4u:
            return ((y << 4) & 0x070u) ^ ((y << 5) & 0x100u) ^ ((y << 6) & 0x400u) ^ ((x << 2) & 0x00cu) ^ ((x << 5) & 0x080u) ^ ((x << 6) & 0x200u) ^ ((x << 7) & 0x800u);
        case 8u:
            return ((y << 4) & 0x030u) ^ ((y << 6) & 0x100u) ^ ((y << 7) & 0x400u) ^ ((x << 3) & 0x008u) ^ ((x << 5) & 0x0c0u) ^ ((x << 6) & 0x200u) ^ ((x << 7) & 0x800u);
        default:
            return ((y << 4) & 0x030u) ^ ((y << 6) & 0x100u) ^ ((y << 7) & 0x400u) ^ ((x << 6) & 0x0c0u) ^ ((x << 7) & 0x200u) ^ ((x << 8) & 0x800u);
    }
}

ADT_FN uint adtStandard64Extra(uint elementBytes, uint x, uint y) {
    switch (elementBytes) {
        case 1u: return ((x << 7) & 0x2000u) ^ ((x << 8) & 0x8000u) ^ ((y << 6) & 0x1000u) ^ ((y << 7) & 0x4000u);
        case 2u: return ((x << 7) & 0x2000u) ^ ((x << 8) & 0x8000u) ^ ((y << 7) & 0x1000u) ^ ((y << 8) & 0x4000u);
        case 4u: return ((x << 8) & 0x2000u) ^ ((x << 9) & 0x8000u) ^ ((y << 7) & 0x1000u) ^ ((y << 8) & 0x4000u);
        case 8u: return ((x << 8) & 0x2000u) ^ ((x << 9) & 0x8000u) ^ ((y << 8) & 0x1000u) ^ ((y << 9) & 0x4000u);
        default: return ((x << 9) & 0x2000u) ^ ((x << 10) & 0x8000u) ^ ((y << 8) & 0x1000u) ^ ((y << 9) & 0x4000u);
    }
}

ADT_FN uint adtBlockOffset(DetileConstants c, DetileParams p, uint x, uint y) {
    if (c.family == ADT_FAMILY_EQUATION) {
        return adtEquationOffset(c, x, y, p.slice) ^ p.pipeBankXor;
    }
    uint offset = adtStandardOffset(c.elementBytes, x, y);
    if (c.blockBytes > 4096u) {
        offset ^= adtStandard64Extra(c.elementBytes, x, y);
    }
    return offset & (c.blockBytes - 1u);
}

ADT_FN uint adtBlockWidth(DetileConstants c) {
    if (c.blockWidth != 0u) return c.blockWidth;
    if (c.blockBytes <= 256u) return c.elementBytes <= 2u ? 16u : (c.elementBytes <= 8u ? 8u : 4u);
    if (c.blockBytes <= 4096u) return c.elementBytes <= 2u ? 64u : (c.elementBytes <= 8u ? 32u : 16u);
    return c.elementBytes <= 2u ? 256u : (c.elementBytes <= 8u ? 128u : 64u);
}

ADT_FN uint adtBlockHeight(DetileConstants c) {
    if (c.blockWidth != 0u) return c.blockHeight;
    return c.blockBytes / (adtBlockWidth(c) * c.elementBytes);
}

// Where element (x, y) of the dispatched grid moves. `valid` is 0 when the element is outside the mip or
// the window's range (the kernel then does nothing for it). For the linear family `tiled` is the
// guest byte offset relative to the tiled buffer, as for the swizzled families.
struct DetileAddress {
    uint valid;
    uint tiled;   // byte offset into the tiled (guest) buffer, srcBase/dstBase not yet added
    uint linear;  // byte offset into the linear buffer, srcBase/dstBase not yet added
};

ADT_FN DetileAddress adtElementAddress(DetileConstants c, DetileParams p, uint gx, uint gy) {
    DetileAddress a;
    a.valid = 0u;
    a.tiled = 0u;
    a.linear = 0u;
    uint x = gx + p.columnBegin;
    uint y = gy + p.rowBegin;
    if (x >= p.width || y >= p.height) return a;
    uint linearOffset = y * p.pitchBytes + x * c.elementBytes;
    if (c.family == ADT_FAMILY_LINEAR) {
        if (linearOffset < p.rangeBegin || linearOffset >= p.rangeEnd) return a;
        a.valid = 1u;
        a.tiled = linearOffset - p.tiledBase;
        a.linear = linearOffset - p.linearBase;
        return a;
    }
    uint sx = x;
    uint sy = y;
    uint bx = 0u;
    uint by = 0u;
    if (p.tail != 0u) {
        sx += p.tailX;
        sy += p.tailY;
    } else {
        bx = x / adtBlockWidth(c);
        by = y / adtBlockHeight(c);
    }
    uint blockIndex = by * p.blocksPerRow + bx;
    uint tiledOffset = blockIndex * c.blockBytes + adtBlockOffset(c, p, sx, sy);
    if (tiledOffset < p.rangeBegin || tiledOffset >= p.rangeEnd) return a;
    a.valid = 1u;
    a.tiled = tiledOffset - p.tiledBase;
    a.linear = linearOffset - p.linearBase;
    return a;
}

ADT_NS_END

#endif
