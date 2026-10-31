// SPDX-License-Identifier: GPL-2.0-only
#include "EncoderPolicy.hpp"
#include "Common.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace AgcDriver::Metal {

namespace {
bool Overlaps(const ResourceUse& a, const ResourceUse& b) {
    if (a.texture != b.texture || a.host != b.host) return false;
    const bool guest = !a.texture && !a.host;
    return (guest || a.resource == b.resource) && a.begin < b.end && b.begin < a.end;
}
bool Conflicts(const ResourceUse& a, const ResourceUse& b) {
    return (a.write || b.write) && Overlaps(a, b);
}
bool UsesAttachment(const RenderPassKey& pass, const ResourceUse& use) {
    if (!use.texture) return false;
    for (const auto& c : pass.colors)
        if (c.texture != 0 && (c.texture == use.resource || c.resolve == use.resource)) return true;
    return (pass.depth.texture != 0 && pass.depth.texture == use.resource) || (pass.stencil.texture != 0 && pass.stencil.texture == use.resource);
}
bool AnyConflict(const std::vector<ResourceUse>& a, const std::vector<ResourceUse>& b) {
    for (const auto& x : a)
        for (const auto& y : b)
            if (Conflicts(x, y)) return true;
    return false;
}
// perf2: AnyConflict(openUses, uses) || AnyConflict(passWrites, uses) without the read x read pairs. Every
// write of openUses is also in passWrites (record), so a conflict is either a write of `uses` overlapping
// anything the pass touched, or anything in `uses` overlapping one of the pass's writes. The pass's
// openUses grows with every draw (a BDA draw lists every resident window), so the full product was
// quadratic per pass. APS5_ENCODER_POLICY_SLOW=1 restores the full product.
bool PassConflict(const std::vector<ResourceUse>& openUses, const std::vector<ResourceUse>& passWrites, const std::vector<ResourceUse>& uses) {
    static const bool slow = std::getenv("APS5_ENCODER_POLICY_SLOW") != nullptr;
    if (slow) return AnyConflict(openUses, uses) || AnyConflict(passWrites, uses);
    for (const auto& y : uses) {
        if (!y.write) continue;
        for (const auto& x : openUses)
            if (Overlaps(x, y)) return true;
    }
    for (const auto& x : passWrites)
        for (const auto& y : uses)
            if (Overlaps(x, y)) return true;
    return false;
}
}

// perf diag (APS5_TRACE_ENCODER_SPLITS=1): why a draw began a new render pass, and what closed the render
// encoder before it. v1-dump (menu, frame 230): 759 render passes, 740 of them with exactly one draw, 522 at
// 3840x2160: each split reloads and re-stores the 4K attachments. One [encoder-splits] line per 2000 passes.
namespace {
struct SplitCounters {
    std::atomic<std::uint64_t> newPasses{0}, afterNone{0}, afterCompute{0}, afterBlit{0}, keyDiffers{0}, conflict{0}, clearPending{0};
    std::atomic<std::uint64_t> renderClosedByCompute{0}, renderClosedByBlit{0}, renderClosedByClose{0};
};
SplitCounters& Splits() {
    static SplitCounters c;
    return c;
}
bool TraceSplits() {
    static const bool on = std::getenv("APS5_TRACE_ENCODER_SPLITS") != nullptr;
    return on;
}
void ReportSplits() {
    auto& c = Splits();
    const auto n = c.newPasses.fetch_add(1) + 1;
    if (n % 2000 != 0) return;
    const auto v = [](const std::atomic<std::uint64_t>& a) { return static_cast<unsigned long long>(a.load()); };
    std::fprintf(stderr, "[encoder-splits] new render passes %llu: previous encoder none %llu compute %llu blit %llu | same-encoder reasons: key differs %llu, resource conflict %llu, pending clear/discard %llu | render encoder closed by: compute %llu blit %llu close %llu\n",
                 v(c.newPasses), v(c.afterNone), v(c.afterCompute), v(c.afterBlit), v(c.keyDiffers), v(c.conflict), v(c.clearPending), v(c.renderClosedByCompute), v(c.renderClosedByBlit), v(c.renderClosedByClose));
}
}  // namespace

void EncoderPolicy::Retire(std::uint64_t encoder) {
    Require(encoder < nextEncoder, "retiring an encoder that was never begun");
    retired = std::max(retired, encoder);
}

void EncoderPolicy::record(const std::vector<ResourceUse>& uses) {
    for (const auto& u : uses) {
        if (!u.write) continue;
        passWrites.push_back(u);
        openWrote = true;
    }
}

AttachmentActions EncoderPolicy::actionsFor(const AttachmentRef& a, bool msaa) {
    AttachmentActions act{Mtl::LoadActionLoad, Mtl::StoreActionStore, std::nullopt};
    if (const auto c = clears.find(a.texture); c != clears.end()) {
        act.load = Mtl::LoadActionClear;
        act.clear = c->second;
        clears.erase(c);
    } else if (const auto d = discards.find(a.texture); d != discards.end()) {
        act.load = Mtl::LoadActionDontCare;
        discards.erase(d);
    }
    if (msaa && a.resolve != 0) act.store = Mtl::StoreActionStoreAndMultisampleResolve;
    return act;
}

EncodeStep EncoderPolicy::beginEncoder(EncoderKind kind) {
    EncodeStep step;
    if (open != EncoderKind::None) {
        step.endCurrent = true;
        step.endingEncoder = current;
    }
    const auto previous = nextEncoder - 1;  // the encoder begun before this one (0: none yet)
    current = nextEncoder++;
    open = kind;
    openWrote = false;
    passWrites.clear();
    openUses.clear();
    step.begin = kind;
    step.encoder = current;
    if (previous != 0 && previous > retired) step.waitForEncoders.push_back(previous);
    return step;
}

EncodeStep EncoderPolicy::Draw(const RenderPassKey& key, const std::vector<ResourceUse>& uses) {
    for (const auto& u : uses)
        Require(!UsesAttachment(key, u), "a draw samples one of its own attachments (feedback loop); the device layer must copy the attachment first (item GX-FEEDBACK)");
    bool keep = open == EncoderKind::Render && pass && *pass == key;
    const bool wasRenderKeyMatch = keep;
    bool splitByClear = false;
    // A dependency on an earlier draw of the same pass (RAW, WAR or WAW on a storage resource) cannot be
    // a render barrier on Apple GPUs (fragment stage never allowed in `after`): split the pass.
    if (keep && PassConflict(openUses, passWrites, uses)) keep = false;
    if (keep) {
        // A pending clear/discard on one of the attachments starts a new pass.
        for (const auto& c : key.colors)
            if (c.texture && (clears.count(c.texture) || discards.count(c.texture))) keep = false;
        if (key.depth.texture && (clears.count(key.depth.texture) || discards.count(key.depth.texture))) keep = false;
        if (key.stencil.texture && (clears.count(key.stencil.texture) || discards.count(key.stencil.texture))) keep = false;
        splitByClear = !keep;
    }
    if (!keep && TraceSplits()) {
        auto& c = Splits();
        if (wasRenderKeyMatch) {
            if (splitByClear) c.clearPending.fetch_add(1);
            else c.conflict.fetch_add(1);
        } else if (open == EncoderKind::Render) c.keyDiffers.fetch_add(1);
        else if (open == EncoderKind::Compute) c.afterCompute.fetch_add(1);
        else if (open == EncoderKind::Blit) c.afterBlit.fetch_add(1);
        else c.afterNone.fetch_add(1);
        ReportSplits();
    }
    if (keep) {
        openUses.insert(openUses.end(), uses.begin(), uses.end());
        record(uses);
        return {};
    }
    auto step = beginEncoder(EncoderKind::Render);
    const bool msaa = key.samples > 1;
    std::vector<ResourceUse> attachments;
    for (std::size_t i = 0; i < 8; ++i) {
        if (!key.colors[i].texture) continue;
        step.actions[i] = actionsFor(key.colors[i], msaa);
        attachments.push_back({key.colors[i].texture, true, 0, UINT64_MAX, true});
        if (key.colors[i].resolve) attachments.push_back({key.colors[i].resolve, true, 0, UINT64_MAX, true});
    }
    if (key.depth.texture) {
        step.actions[8] = actionsFor(key.depth, false);
        attachments.push_back({key.depth.texture, true, 0, UINT64_MAX, true});
    }
    if (key.stencil.texture) {
        step.actions[9] = key.stencil.texture == key.depth.texture && step.actions[8] ? step.actions[8] : actionsFor(key.stencil, false);
        if (key.stencil.texture != key.depth.texture) attachments.push_back({key.stencil.texture, true, 0, UINT64_MAX, true});
    }
    pass = key;
    record(attachments);
    openUses = uses;
    record(uses);
    return step;
}

EncodeStep EncoderPolicy::Dispatch(const std::vector<ResourceUse>& uses) {
    if (open == EncoderKind::Compute) {
        EncodeStep step;
        for (const auto& prior : openUses)
            for (const auto& u : uses)
                if (Conflicts(prior, u)) {
                    step.memoryBarrier = true;
                    (prior.texture || u.texture ? step.barrierTextures : step.barrierBuffers) = true;
                }
        if (step.memoryBarrier) openUses.clear();
        openUses.insert(openUses.end(), uses.begin(), uses.end());
        record(uses);
        return step;
    }
    if (open == EncoderKind::Render && TraceSplits()) Splits().renderClosedByCompute.fetch_add(1);
    pass.reset();
    auto step = beginEncoder(EncoderKind::Compute);
    openUses = uses;
    record(uses);
    return step;
}

EncodeStep EncoderPolicy::Blit(const std::vector<ResourceUse>& uses) {
    // Blit commands of one encoder have no barrier primitive: a dependent copy starts a new encoder.
    if (open == EncoderKind::Blit && !AnyConflict(openUses, uses)) {
        openUses.insert(openUses.end(), uses.begin(), uses.end());
        record(uses);
        return {};
    }
    if (open == EncoderKind::Render && TraceSplits()) Splits().renderClosedByBlit.fetch_add(1);
    pass.reset();
    auto step = beginEncoder(EncoderKind::Blit);
    openUses = uses;
    record(uses);
    return step;
}

EncodeStep EncoderPolicy::Close() {
    EncodeStep step;
    if (open == EncoderKind::Render && TraceSplits()) Splits().renderClosedByClose.fetch_add(1);
    if (open != EncoderKind::None) {
        step.endCurrent = true;
        step.endingEncoder = current;
    }
    open = EncoderKind::None;
    pass.reset();
    passWrites.clear();
    openUses.clear();
    return step;
}

void EncoderPolicy::NoteClear(std::uint64_t texture, const ClearValue& value) {
    clears[texture] = value;
    discards.erase(texture);
}

void EncoderPolicy::NoteDiscard(std::uint64_t texture) {
    if (!clears.count(texture)) discards[texture] = true;
}

}
