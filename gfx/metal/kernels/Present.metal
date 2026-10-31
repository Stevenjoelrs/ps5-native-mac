// VideoOut flip presentation (METAL_DESIGN §6.9): scale the guest scanout texture into the
// CAMetalLayer drawable with one full-screen triangle. Port of AnyPS5 Presentation.vert/frag
// (Graphics/shaders) for the SDR path; PQ/HDR scanout conversion is item GX-PRESENT-HDR.
//
// Invariance (review G-0, build_metallib.sh -fpreserve-invariance): every vertex position the backend
// emits is declared [[position, invariant]], matching AnyPS5's Invariant positions, so internal and
// guest pipelines compute bit-identical clip positions (scripts/check_kernels.py enforces it).
// SPDX-License-Identifier: GPL-2.0-only
#include <metal_stdlib>
using namespace metal;

struct PresentVertexOut { float4 position [[position, invariant]]; float2 uv; };

struct PresentParams { float2 uvScale; float2 uvOffset; };

vertex PresentVertexOut anyps5_present_vertex(uint vid [[vertex_id]], constant PresentParams& params [[buffer(0)]]) {
    // Full-screen triangle: (-1,-1), (3,-1), (-1,3); uv (0,1), (2,1), (0,-1) with Metal's y-up NDC.
    const float2 corner = float2(float((vid << 1u) & 2u), float(vid & 2u));
    PresentVertexOut out;
    out.position = float4(corner * 2.0f - 1.0f, 0.0f, 1.0f);
    out.uv = float2(corner.x, 1.0f - corner.y) * params.uvScale + params.uvOffset;
    return out;
}

fragment float4 anyps5_present_fragment(PresentVertexOut in [[stage_in]], texture2d<float> scanout [[texture(0)]], sampler linearClamp [[sampler(0)]]) {
    return scanout.sample(linearClamp, in.uv);
}
