// GX-EARLY-RETIRE: see EarlyRetire.hpp.
// SPDX-License-Identifier: GPL-2.0-only
#include "EarlyRetire.hpp"

#include <algorithm>

namespace AgcDriver::Metal::EarlyRetire {

const char* Name(RegisterVerdict verdict) {
    switch (verdict) {
        case RegisterVerdict::Candidate: return "candidate";
        case RegisterVerdict::Unknown: return "unknown_register";
        case RegisterVerdict::ColorWrites: return "colour_writes";
        case RegisterVerdict::ColorMetadataPass: return "colour_metadata_pass";
        case RegisterVerdict::DepthMaintenance: return "depth_maintenance";
        case RegisterVerdict::DepthWrites: return "depth_writes";
        case RegisterVerdict::StencilWrites: return "stencil_writes";
        case RegisterVerdict::Streamout: return "streamout";
        case RegisterVerdict::StagePath: return "stage_path";
        case RegisterVerdict::Count: break;
    }
    return "?";
}

RegisterVerdict ClassifyRegisters(const DrawRegisters& r) {
    // DecodeState reads these unconditionally (Graphics/src/State.cpp read(): absent throws), so an absent one is a
    // draw the full path refuses anyway; it is not retired here.
    if (!r.shaderStages || !r.primitiveType || !r.colorControl || !r.depthControl) return RegisterVerdict::Unknown;

    // Only the classic vertex path, as GX-NOEFFECT-DRAW (mesh draws are never retired there): no GS_EN (NGG geometry
    // routing) or HS_EN, no rect list (7, 17) or patch (9) primitive. A vertex program that needs a workgroup also
    // takes the geometry path (VertexWorkgroupRequired); the decode the caller runs next reports that path.
    if ((*r.shaderStages & 0x24u) != 0) return RegisterVerdict::StagePath;
    const auto primitive = *r.primitiveType;
    if (primitive == 7u || primitive == 17u || primitive == 9u) return RegisterVerdict::StagePath;

    if (r.streamoutConfig.value_or(0u) != 0 || r.streamoutBufferConfig.value_or(0u) != 0) return RegisterVerdict::Streamout;

    // CB_COLOR_CONTROL.MODE: 0 disables colour writes, 1 is normal; anything else is (or may be) a CB metadata pass
    // (Graphics::DecodeColorMetadataPass: fast-clear eliminate 2, resolve 3, DCC decompress 6), which writes memory.
    const auto mode = (*r.colorControl >> 4u) & 7u;
    if (mode > 1u) return RegisterVerdict::ColorMetadataPass;
    if (mode == 1u) {
        if (!r.targetMask || !r.shaderMask) return RegisterVerdict::Unknown;
        // Graphics::ColorWriteMask: CB_TARGET_MASK & CB_SHADER_MASK, minus the slots whose CB_COLOR_INFO format is
        // INVALID. DecodeState binds a colour target exactly for the slots left.
        auto mask = *r.targetMask & *r.shaderMask;
        for (std::uint32_t slot = 0; slot < 8; ++slot) {
            const auto channels = 0xfu << (slot * 4u);
            if ((mask & channels) == 0) continue;
            const auto& info = r.colorInfo[slot];
            if (info && ((*info >> 2u) & 0x1fu) == 0) mask &= ~channels;
        }
        if (mask != 0) return RegisterVerdict::ColorWrites;
    }

    // DB_RENDER_CONTROL: depth/stencil clear (bits 0, 1), copy, resummarize or decompress (decodeDepth refuses
    // 0x1f9c): all of them write the depth/stencil planes or their metadata.
    if (r.renderControl && (*r.renderControl & 0x1f9fu) != 0) return RegisterVerdict::DepthMaintenance;

    const auto depthControl = *r.depthControl;
    const auto view = r.depthView.value_or(0u);
    const bool depthPlane = (r.zInfo.value_or(0u) & 3u) != 0;
    const bool depthReadOnly = (view & 0x01000000u) != 0;
    // decodeDepth: depthWrite = Z_ENABLE && Z_WRITE_ENABLE && !DB_DEPTH_VIEW.Z_READ_ONLY, on a depth plane.
    if (depthPlane && (depthControl & 6u) == 6u && !depthReadOnly) return RegisterVerdict::DepthWrites;
    const bool stencilPlane = (r.stencilInfo.value_or(0u) & 1u) != 0;
    const bool stencilReadOnly = (view & 0x02000000u) != 0;
    if (stencilPlane && (depthControl & 1u) != 0 && !stencilReadOnly) {
        // stencilFace: write mask DB_STENCILREFMASK[_BF] bits 16-23 (the back face only with BACKFACE_ENABLE). An
        // absent mask register counts as writing.
        std::uint32_t writeMask = r.stencilRefMask ? (*r.stencilRefMask >> 16u) & 0xffu : 0xffu;
        if ((depthControl & 0x80u) != 0) writeMask |= r.stencilRefMaskBack ? (*r.stencilRefMaskBack >> 16u) & 0xffu : 0xffu;
        if (writeMask != 0) return RegisterVerdict::StencilWrites;
    }
    return RegisterVerdict::Candidate;
}

std::uint64_t CodeHash(std::span<const std::uint32_t> code) {
    std::uint64_t h = 0xcbf29ce484222325ull ^ (static_cast<std::uint64_t>(code.size()) * 0x9e3779b97f4a7c15ull);
    const auto mix = [&](std::uint32_t word) {
        h = (h ^ word) * 0x100000001b3ull;
        h ^= h >> 29u;
    };
    const auto head = std::min<std::size_t>(code.size(), 64);
    for (std::size_t i = 0; i < head; ++i) mix(code[i]);
    const auto tail = std::max<std::size_t>(head, code.size() >= 64 ? code.size() - 64 : 0);
    for (std::size_t i = tail; i < code.size(); ++i) mix(code[i]);
    return h;
}

StoreKnowledge ProgramStoreCache::Lookup(const ProgramKey& key) const {
    const std::lock_guard lock(mutex);
    const auto found = known.find(key);
    return found == known.end() ? StoreKnowledge::Unknown : found->second;
}

void ProgramStoreCache::Learn(const ProgramKey& key, bool writes) {
    const std::lock_guard lock(mutex);
    if (known.size() >= capacity && !known.contains(key)) known.clear();  // forget: everything is Unknown again
    auto& entry = known[key];
    if (writes) entry = StoreKnowledge::MayStore;
    else if (entry == StoreKnowledge::Unknown) entry = StoreKnowledge::NoStores;
}

std::size_t ProgramStoreCache::Size() const {
    const std::lock_guard lock(mutex);
    return known.size();
}

void ProgramStoreCache::Clear() {
    const std::lock_guard lock(mutex);
    known.clear();
}

VerifyOutcome Verify(const LateObservation& observation) {
    if (observation.evaluations == 0) return VerifyOutcome::Unreached;
    if (observation.evaluations > 1) return VerifyOutcome::Ambiguous;
    return observation.retired ? VerifyOutcome::Agree : VerifyOutcome::Disagree;
}

}
