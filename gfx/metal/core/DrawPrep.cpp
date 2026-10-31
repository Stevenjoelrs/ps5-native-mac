// PAR-STEP4: see DrawPrep.hpp.
// SPDX-License-Identifier: GPL-2.0-only
#include "DrawPrep.hpp"

namespace AgcDriver::Metal::DrawPrep {

namespace {

bool SameBlend(const BlendInput& a, const BlendInput& b) {
    return a.enable == b.enable && a.srcColor == b.srcColor && a.dstColor == b.dstColor && a.colorOp == b.colorOp && a.srcAlpha == b.srcAlpha && a.dstAlpha == b.dstAlpha && a.alphaOp == b.alphaOp && a.writeMask == b.writeMask;
}

bool SameBias(const DepthBiasPlan& a, const DepthBiasPlan& b) {
    return a.encoderConstant == b.encoderConstant && a.slopeScale == b.slopeScale && a.clamp == b.clamp && a.needsShaderOffset == b.needsShaderOffset && a.shaderOffset == b.shaderOffset;
}

bool SameFace(const StencilFaceInput& a, const StencilFaceInput& b) {
    return a.failOp == b.failOp && a.passOp == b.passOp && a.depthFailOp == b.depthFailOp && a.compareOp == b.compareOp && a.compareMask == b.compareMask && a.writeMask == b.writeMask;
}

struct Totals {
    std::atomic<std::uint64_t> used{0}, unmatched{0}, verified{0}, verifyMismatches{0};
};

Totals& totals() {
    static Totals& t = *new Totals;
    return t;
}

}

bool SamePlan(const DrawPlan& a, const DrawPlan& b) {
    if (a.passes.size() != b.passes.size()) return false;
    for (std::size_t i = 0; i < a.passes.size(); ++i) {
        const auto& x = a.passes[i];
        const auto& y = b.passes[i];
        if (x.cull != y.cull || !SameBias(x.bias, y.bias)) return false;
        for (std::size_t s = 0; s < x.blends.size(); ++s) {
            if (!SameBlend(x.blends[s], y.blends[s])) return false;
        }
    }
    const auto& d = a.depthFormat;
    const auto& e = b.depthFormat;
    if (a.colorFormats != b.colorFormats || d.depthFormat != e.depthFormat || d.stencilFormat != e.stencilFormat || d.packed != e.packed || d.widened != e.widened || d.guestBiasUnit != e.guestBiasUnit) return false;
    const auto& s = a.depthStencil;
    const auto& t = b.depthStencil;
    if (s.depthTest != t.depthTest || s.depthWrite != t.depthWrite || s.depthCompare != t.depthCompare || s.stencilTest != t.stencilTest || !SameFace(s.front, t.front) || !SameFace(s.back, t.back)) return false;
    if (a.stencilFrontReference != b.stencilFrontReference || a.stencilBackReference != b.stencilBackReference) return false;
    const auto& v = a.viewport;
    const auto& w = b.viewport;
    if (v.originX != w.originX || v.originY != w.originY || v.width != w.width || v.height != w.height || v.znear != w.znear || v.zfar != w.zfar || v.negateY != w.negateY) return false;
    if (a.scissor.x != b.scissor.x || a.scissor.y != b.scissor.y || a.scissor.width != b.scissor.width || a.scissor.height != b.scissor.height) return false;
    if (a.depthClip != b.depthClip || a.depthBounds.minBound != b.depthBounds.minBound || a.depthBounds.maxBound != b.depthBounds.maxBound || a.depthBoundsTest != b.depthBoundsTest || a.winding != b.winding || a.blendColor != b.blendColor) return false;
    if (a.topology.path != b.topology.path || a.topology.primitive != b.topology.primitive || a.topology.topologyClass != b.topology.topologyClass || a.topology.strip != b.topology.strip) return false;
    return a.restart == b.restart && a.skipTriangles == b.skipTriangles && a.rasterizationEnabled == b.rasterizationEnabled && a.alphaToCoverage == b.alphaToCoverage && a.sampleCount == b.sampleCount && a.renderWidth == b.renderWidth && a.renderHeight == b.renderHeight && a.renderLayers == b.renderLayers && a.patchInputControlPoints == b.patchInputControlPoints && a.patchOutputControlPoints == b.patchOutputControlPoints;
}

const Prep*& Current() {
    thread_local const Prep* current = nullptr;
    return current;
}

void Count(std::uint64_t Counts::*which) {
    auto& t = totals();
    if (which == &Counts::used) t.used.fetch_add(1, std::memory_order_relaxed);
    else if (which == &Counts::unmatched) t.unmatched.fetch_add(1, std::memory_order_relaxed);
    else if (which == &Counts::verified) t.verified.fetch_add(1, std::memory_order_relaxed);
    else if (which == &Counts::verifyMismatches) t.verifyMismatches.fetch_add(1, std::memory_order_relaxed);
}

Counts TakeCounts() {
    auto& t = totals();
    Counts c;
    c.used = t.used.exchange(0, std::memory_order_relaxed);
    c.unmatched = t.unmatched.exchange(0, std::memory_order_relaxed);
    c.verified = t.verified.exchange(0, std::memory_order_relaxed);
    c.verifyMismatches = t.verifyMismatches.exchange(0, std::memory_order_relaxed);
    return c;
}

}
