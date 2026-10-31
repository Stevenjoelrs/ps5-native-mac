// GPU-side VideoOut scanout decode (item GX-PRESENT-GPU): reads the guest display buffer in place
// (zero copy, through its wrapped guest window), detiles and converts it (8-bit, 10-bit, PQ BT.2100,
// half float) exactly as AnyPS5's DecodeDisplayBuffer, and writes a BGRA8Unorm texture that the SDR
// present pass (Present.metal) scales into the drawable. Replaces the CPU decode + upload + per-frame
// wait of the first version. Arithmetic: core/ScanoutMath.h (shared with the unit tests).
// SPDX-License-Identifier: GPL-2.0-only
//
// Bindings: buffer(0) scanout words (bound at the display buffer's offset in its window), buffer(1)
// lookup tables (SM_LUT_* layout), buffer(2) ScanoutParams (setBytes), texture(0) BGRA8Unorm output.
// Threadgroup 8x8, grid ceil(width/8) x ceil(height/8).
#include <metal_stdlib>
using namespace metal;

#define ANYPS5_SCANOUT_MSL 1
#include "../core/ScanoutMath.h"

kernel void anyps5_present_decode(device const uint* scanout [[buffer(0)]], device const uchar* lut [[buffer(1)]], constant ScanoutParams& params [[buffer(2)]], texture2d<float, access::write> decoded [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= params.width || gid.y >= params.height) {
        return;
    }
    uint offset = smTexelOffset(params, gid.x, gid.y) >> 2;
    uint word0 = scanout[offset];
    uint pixel;
    if (params.mode == SM_MODE_HALF) {
        pixel = smDecodeHalf(word0, scanout[offset + 1u], params.redLow, lut + SM_LUT_HALF_CODES);
    } else if (params.mode == SM_MODE_PQ) {
        pixel = smDecodePq(word0, params.redLow, params.whiteNits, reinterpret_cast<device const float*>(lut + SM_LUT_PQ_NITS), reinterpret_cast<device const float*>(lut + SM_LUT_SRGB_THRESHOLDS));
    } else if (params.mode == SM_MODE_TENBIT) {
        pixel = smDecodeTenBit(word0, params.redLow);
    } else {
        pixel = smDecode8888(word0, params.redLow);
    }
    // pixel bytes are B, G, R, A in memory order (DecodeDisplayBuffer's BGRA8); a BGRA8Unorm texture
    // stores colour (r, g, b, a) as bytes b, g, r, a, and k / 255 converts back to byte k exactly.
    float4 color = float4(float((pixel >> 16u) & 0xffu), float((pixel >> 8u) & 0xffu), float(pixel & 0xffu), float(pixel >> 24u)) / 255.0f;
    decoded.write(color, gid);
}
