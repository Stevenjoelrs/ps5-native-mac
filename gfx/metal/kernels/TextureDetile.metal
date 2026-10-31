// Internal compute kernels: RDNA2 surface detile (guest tiled -> host linear) and retile (host linear ->
// guest tiled). MSL port of AnyPS5 Graphics/shaders/TextureDetile.comp (rev 7181fe9), both its
// buffer form and its LINEAR_IMAGE form. Address arithmetic lives in core/DetileMath.h, shared with
// the C++ reference that the unit tests run.
// SPDX-License-Identifier: GPL-2.0-only
//
// Bindings (all kernels): buffer(2) = DetileParams (setBytes, 72 bytes).
//   anyps5_texture_detile_buffer:  buffer(0) source words, buffer(1) destination words.
//   anyps5_texture_detile_texture: buffer(0) tiled words (read), texture(0) linear, access::write.
//   anyps5_texture_retile_texture: buffer(0) tiled words (written), texture(0) linear, access::read.
// Entry points are written on one line each: the sandbox syntax check's de-dup pre-pass works per
// line and would take a repeated parameter line for a redeclared overload (item GX-SHIM-DEDUP).
// Threadgroup 8x8; grid from core/Detile.cpp (groupsX/groupsY). Function constants 0-21 have AnyPS5's
// specialisation-constant ids and meaning; RETILE (3) selects the direction of the buffer kernel.
#include <metal_stdlib>
using namespace metal;

#define ANYPS5_DETILE_MSL 1
#include "../core/DetileMath.h"

constant uint ELEMENT_BYTES [[function_constant(0)]];
constant uint BLOCK_BYTES [[function_constant(1)]];
constant uint TILE_FAMILY [[function_constant(2)]];
constant uint RETILE [[function_constant(3)]];
constant uint EQ0 [[function_constant(4)]];
constant uint EQ1 [[function_constant(5)]];
constant uint EQ2 [[function_constant(6)]];
constant uint EQ3 [[function_constant(7)]];
constant uint EQ4 [[function_constant(8)]];
constant uint EQ5 [[function_constant(9)]];
constant uint EQ6 [[function_constant(10)]];
constant uint EQ7 [[function_constant(11)]];
constant uint EQ8 [[function_constant(12)]];
constant uint EQ9 [[function_constant(13)]];
constant uint EQ10 [[function_constant(14)]];
constant uint EQ11 [[function_constant(15)]];
constant uint EQ12 [[function_constant(16)]];
constant uint EQ13 [[function_constant(17)]];
constant uint EQ14 [[function_constant(18)]];
constant uint EQ15 [[function_constant(19)]];
constant uint BLOCK_WIDTH [[function_constant(20)]];
constant uint BLOCK_HEIGHT [[function_constant(21)]];

static DetileConstants detileConstants() {
    DetileConstants c;
    c.elementBytes = ELEMENT_BYTES;
    c.blockBytes = BLOCK_BYTES;
    c.family = TILE_FAMILY;
    c.retile = RETILE;
    c.eq0 = EQ0;
    c.eq1 = EQ1;
    c.eq2 = EQ2;
    c.eq3 = EQ3;
    c.eq4 = EQ4;
    c.eq5 = EQ5;
    c.eq6 = EQ6;
    c.eq7 = EQ7;
    c.eq8 = EQ8;
    c.eq9 = EQ9;
    c.eq10 = EQ10;
    c.eq11 = EQ11;
    c.eq12 = EQ12;
    c.eq13 = EQ13;
    c.eq14 = EQ14;
    c.eq15 = EQ15;
    c.blockWidth = BLOCK_WIDTH;
    c.blockHeight = BLOCK_HEIGHT;
    return c;
}

// Sub-word stores race with neighbouring elements of the same word written by other threads, so they
// go through atomic and/or exactly as the GLSL original (atomicAnd/atomicOr).
static void storeSubword(device atomic_uint* words, uint byteOffset, uint value, uint mask) {
    uint shift = (byteOffset & 3u) * 8u;
    atomic_fetch_and_explicit(&words[byteOffset >> 2], ~(mask << shift), memory_order_relaxed);
    atomic_fetch_or_explicit(&words[byteOffset >> 2], (value & mask) << shift, memory_order_relaxed);
}

kernel void anyps5_texture_detile_buffer(device const uint* source [[buffer(0)]], device uint* destination [[buffer(1)]], constant DetileParams& params [[buffer(2)]], uint2 gid [[thread_position_in_grid]]) {
    DetileConstants c = detileConstants();
    DetileAddress a = adtElementAddress(c, params, gid.x, gid.y);
    if (a.valid == 0u) {
        return;
    }
    uint src = RETILE != 0u ? params.srcBase + a.linear : params.srcBase + a.tiled;
    uint dst = RETILE != 0u ? params.dstBase + a.tiled : params.dstBase + a.linear;
    if (ELEMENT_BYTES >= 4u) {
        for (uint i = 0u; i < ELEMENT_BYTES; i += 4u) {
            destination[(dst + i) >> 2] = source[(src + i) >> 2];
        }
    } else {
        uint mask = ELEMENT_BYTES == 1u ? 0xffu : 0xffffu;
        uint value = (source[src >> 2] >> ((src & 3u) * 8u)) & mask;
        storeSubword(reinterpret_cast<device atomic_uint*>(destination), dst, value, mask);
    }
}

kernel void anyps5_texture_detile_texture(device const uint* tiled [[buffer(0)]], texture2d<uint, access::write> linear [[texture(0)]], constant DetileParams& params [[buffer(2)]], uint2 gid [[thread_position_in_grid]]) {
    DetileConstants c = detileConstants();
    DetileAddress a = adtElementAddress(c, params, gid.x, gid.y);
    if (a.valid == 0u) {
        return;
    }
    uint src = params.srcBase + a.tiled;
    uint word = src >> 2;
    uint4 value = uint4(0u);
    if (ELEMENT_BYTES == 1u) {
        value.x = (tiled[word] >> ((src & 3u) * 8u)) & 0xffu;
    } else if (ELEMENT_BYTES == 2u) {
        value.x = (tiled[word] >> ((src & 3u) * 8u)) & 0xffffu;
    } else {
        value.x = tiled[word];
        if (ELEMENT_BYTES >= 8u) {
            value.y = tiled[word + 1u];
        }
        if (ELEMENT_BYTES >= 16u) {
            value.z = tiled[word + 2u];
            value.w = tiled[word + 3u];
        }
    }
    linear.write(value, uint2(gid.x + params.columnBegin, gid.y + params.rowBegin));
}

kernel void anyps5_texture_retile_texture(device uint* tiled [[buffer(0)]], texture2d<uint, access::read> linear [[texture(0)]], constant DetileParams& params [[buffer(2)]], uint2 gid [[thread_position_in_grid]]) {
    DetileConstants c = detileConstants();
    DetileAddress a = adtElementAddress(c, params, gid.x, gid.y);
    if (a.valid == 0u) {
        return;
    }
    uint4 value = linear.read(uint2(gid.x + params.columnBegin, gid.y + params.rowBegin));
    uint dst = params.dstBase + a.tiled;
    uint word = dst >> 2;
    if (ELEMENT_BYTES >= 4u) {
        tiled[word] = value.x;
        if (ELEMENT_BYTES >= 8u) {
            tiled[word + 1u] = value.y;
        }
        if (ELEMENT_BYTES >= 16u) {
            tiled[word + 2u] = value.z;
            tiled[word + 3u] = value.w;
        }
    } else {
        uint mask = ELEMENT_BYTES == 1u ? 0xffu : 0xffffu;
        storeSubword(reinterpret_cast<device atomic_uint*>(tiled), dst, value.x, mask);
    }
}

// vkCmdFillBuffer replacement (METAL_DESIGN §2: fill_u32): repeats a 16-byte pattern over a word range.
struct FillParams {
    uint firstWord;
    uint wordCount;
    uint pattern0;
    uint pattern1;
    uint pattern2;
    uint pattern3;
};

kernel void anyps5_fill_pattern16(device uint* words [[buffer(0)]], constant FillParams& params [[buffer(2)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= params.wordCount) {
        return;
    }
    uint index = params.firstWord + gid;
    // The pattern starts at the fill's first byte (AnyPS5 FillBuffer), not at a 16-byte boundary.
    uint lane = gid & 3u;
    uint value = lane == 0u ? params.pattern0 : (lane == 1u ? params.pattern1 : (lane == 2u ? params.pattern2 : params.pattern3));
    words[index] = value;
}
