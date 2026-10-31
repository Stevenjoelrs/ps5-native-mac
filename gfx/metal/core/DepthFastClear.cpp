// SPDX-License-Identifier: GPL-2.0-only
#include "DepthFastClear.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace AgcDriver::Metal {

namespace {

std::string Hex(std::uint64_t v) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(v));
    return text;
}

const char* Name(PlaneClear p) {
    switch (p) {
        case PlaneClear::Data: return "data";
        case PlaneClear::Cleared: return "cleared";
        case PlaneClear::Partial: return "partly cleared";
        case PlaneClear::Unknown: return "unknown";
    }
    return "?";
}

PlaneClear FillState(bool cleared) { return cleared ? PlaneClear::Cleared : PlaneClear::Data; }

bool Overlaps(std::uint64_t a, std::uint64_t aBytes, std::uint64_t b, std::uint64_t bBytes) {
    return a < b + bBytes && b < a + aBytes;
}

}

std::uint32_t HtileFillClears(std::uint32_t pattern, bool stencilInHtile) {
    std::uint32_t cleared = (pattern & 0xfu) == 0 ? HtileAspectDepth : 0u;
    if (stencilInHtile && ((pattern >> 8u) & 0x3u) == 0) cleared |= HtileAspectStencil;
    return cleared;
}

std::uint64_t HtileMetadataBytes(std::uint32_t width, std::uint32_t height) {
    const auto blocks = static_cast<std::uint64_t>((static_cast<std::uint64_t>(width) + 1023u) / 1024u) * ((static_cast<std::uint64_t>(height) + 511u) / 512u);
    return blocks * 32768u;
}

bool HtileFillCovers(std::uint64_t htile, std::uint32_t width, std::uint32_t height, std::uint64_t address, std::uint64_t bytes) {
    if (htile == 0 || htile < address || htile >= address + bytes) return false;
    return address + bytes - htile >= HtileMetadataBytes(width, height);
}

std::uint64_t HtileDepthClearAddress(std::span<const std::uint32_t> code, std::span<const std::uint32_t> userData, const std::array<std::uint32_t, 3>& numThreads) {
    static constexpr std::array<std::uint32_t, 17> htileMaskKernel{0xd7460000u, 0x04010c06u, 0x34000084u, 0xdc388000u, 0x04020000u, 0xbf8c3f70u, 0xd7710008u, 0x00120805u, 0xd7710009u, 0x00120a05u, 0xd771000au, 0x00120c05u, 0xd771000bu, 0x00120e05u, 0xdc788000u, 0x00020800u, 0xbf810000u};
    if (userData.size() < 6 || numThreads[0] != 64 || numThreads[1] != 1 || numThreads[2] != 1) return 0;
    if (code.size() < htileMaskKernel.size() || !std::equal(htileMaskKernel.begin(), htileMaskKernel.end(), code.begin())) return 0;
    if ((userData[5] & 0xfu) != 0 || (userData[4] & 0xfu) != 0) return 0;
    return userData[2] | (static_cast<std::uint64_t>(userData[3]) << 32u);
}

std::optional<HtileValueFill> MatchMemoryValueFill(std::span<const std::uint32_t> code, std::span<const std::uint32_t> userData, const std::array<std::uint32_t, 3>& numThreads, const std::array<std::uint32_t, 3>& groups) {
    static constexpr std::array<std::uint32_t, 9> kernel{0xd7460000u, 0x04010c08u, 0xf4201a82u, 0xfa000000u, 0xbf8cc07fu, 0x7e02026au, 0xe0102000u, 0x80000100u, 0xbf810000u};
    if (userData.size() < 8 || numThreads != std::array<std::uint32_t, 3>{64u, 1u, 1u} || groups[1] != 1u || groups[2] != 1u) return std::nullopt;
    if (code.size() < kernel.size() || !std::equal(kernel.begin(), kernel.end(), code.begin())) return std::nullopt;
    const auto stride = (userData[1] >> 16u) & 0x3fffu;
    const bool swizzled = ((userData[1] >> 31u) & 1u) != 0;
    const bool addTid = ((userData[3] >> 23u) & 1u) != 0;
    const auto type = userData[3] >> 30u;
    const auto format = (userData[3] >> 12u) & 0x7fu;
    const auto valueStride = (userData[5] >> 16u) & 0x3fffu;
    const auto valueBytes = valueStride == 0 ? static_cast<std::uint64_t>(userData[6]) : static_cast<std::uint64_t>(userData[6]) * valueStride;
    if (type != 0 || stride != 4 || swizzled || addTid || format < 20u || format > 22u || valueBytes < 4u) return std::nullopt;
    const auto dwords = std::min<std::uint64_t>(static_cast<std::uint64_t>(groups[0]) * 64u, userData[2]);
    const auto address = userData[0] | (static_cast<std::uint64_t>(userData[1] & 0xffffu) << 32u);
    const auto valueAddress = userData[4] | (static_cast<std::uint64_t>(userData[5] & 0xffffu) << 32u);
    if (dwords == 0 || valueAddress == 0 || (valueAddress & 3u) != 0) return std::nullopt;
    return HtileValueFill{address, dwords * 4u, valueAddress};
}

HtilePlanes ReadHtile(std::span<const std::byte> words, bool stencilInHtile) {
    HtilePlanes out;
    if (words.empty() || words.size() % 4 != 0) return out;
    const std::size_t count = words.size() / 4;
    std::size_t depthCleared = 0, stencilCleared = 0;
    for (std::size_t i = 0; i < count; ++i) {
        std::uint32_t w;
        std::memcpy(&w, words.data() + 4 * i, 4);
        const auto cleared = HtileFillClears(w, stencilInHtile);
        depthCleared += (cleared & HtileAspectDepth) != 0;
        stencilCleared += (cleared & HtileAspectStencil) != 0;
    }
    const auto classify = [&](std::size_t cleared) { return cleared == count ? PlaneClear::Cleared : cleared == 0 ? PlaneClear::Data : PlaneClear::Partial; };
    out.depth = classify(depthCleared);
    out.stencil = stencilInHtile ? classify(stencilCleared) : PlaneClear::Data;
    return out;
}

void DepthClearTracker::NoteFill(std::uint64_t address, std::uint64_t bytes, std::uint32_t pattern) {
    if (bytes == 0) return;
    // Every word of [address, address + bytes) was rewritten: no stale guest bytes remain there.
    const auto fillEnd = address + bytes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
    for (auto it = staleRanges.begin(); it != staleRanges.end();) {
        const auto [begin, end] = *it;
        if (end <= address || begin >= fillEnd) {
            ++it;
            continue;
        }
        if (begin < address) kept.emplace_back(begin, address);
        if (end > fillEnd) kept.emplace_back(fillEnd, end);
        it = staleRanges.erase(it);
    }
    for (const auto& [begin, end] : kept) staleRanges[begin] = end;
    for (auto& [htile, r] : records) {
        const auto size = HtileMetadataBytes(r.width, r.height);
        if (!Overlaps(htile, size, address, bytes)) continue;
        const bool stencilWritten = r.htileStencil;
        if (HtileFillCovers(htile, r.width, r.height, address, bytes)) {
            // AnyPS5: pendingClear = (pendingClear & ~written) | HtileFillClears(pattern, htileStencil).
            const auto cleared = HtileFillClears(pattern, r.htileStencil);
            r.planes.depth = FillState((cleared & HtileAspectDepth) != 0);
            if (stencilWritten) r.planes.stencil = FillState((cleared & HtileAspectStencil) != 0);
            r.bytesCurrent = true;  // every word of the surface's HTILE was rewritten
        } else {
            // Part of the HTILE: AnyPS5 ignores it; the tiles now disagree, so the next pass refuses.
            r.planes.depth = PlaneClear::Partial;
            if (stencilWritten) r.planes.stencil = PlaneClear::Partial;
        }
    }
}

void DepthClearTracker::NoteMaskClear(std::uint64_t htileAddress) {
    if (htileAddress == 0) return;
    const auto found = records.find(htileAddress);
    // No record: the kernel's own stores reach the guest HTILE words, which the first sight reads.
    if (found == records.end()) return;
    auto& r = found->second;
    r.planes.depth = PlaneClear::Cleared;
    // The kernel rewrites the Z bits of every word; the stencil bits it keeps may still be stale.
    if (!r.htileStencil) r.bytesCurrent = true;
}

DepthLoad DepthClearTracker::Plan(const HtileTarget& t, const ReadGuest& read) const {
    DepthLoad load;
    load.clearDepth = t.clearDepth;
    load.clearStencil = t.clearStencil;
    if (t.htileAddress == 0) {
        // No HTILE: nothing can be fast cleared; the planes hold their data.
        load.planes = {PlaneClear::Data, PlaneClear::Data};
        return load;
    }
    Require(t.width != 0 && t.height != 0, "HTILE depth target without an extent");
    const auto size = HtileMetadataBytes(t.width, t.height);
    const auto found = records.find(t.htileAddress);
    const bool known = found != records.end() && found->second.width == t.width && found->second.height == t.height && found->second.htileStencil == t.htileStencil;
    load.firstSight = !known;
    std::string why;
    if (known) {
        load.planes = found->second.planes;
    } else {
        // First sight (or a new geometry over the same HTILE): the guest words, unless a surface whose clear
        // the host consumed overlaps them (its words still say "cleared").
        for (const auto& [htile, r] : records) {
            if (r.bytesCurrent || !Overlaps(htile, HtileMetadataBytes(r.width, r.height), t.htileAddress, size)) continue;
            why = "its HTILE [" + Hex(t.htileAddress) + ", +" + Hex(size) + ") overlaps the HTILE of surface " + Hex(htile) + " (" + std::to_string(r.width) + "x" + std::to_string(r.height) + ") whose clear the host already applied, so the guest words are stale";
            break;
        }
        if (why.empty() && StaleBytes(t.htileAddress, size))
            why = "its HTILE [" + Hex(t.htileAddress) + ", +" + Hex(size) + ") overlaps guest HTILE words of an earlier surface whose clear the host already applied (stale until a full-cover fill)";
        if (why.empty()) {
            const auto bytes = read ? read(t.htileAddress, size) : std::nullopt;
            if (!bytes || bytes->size() != size) why = "its HTILE [" + Hex(t.htileAddress) + ", +" + Hex(size) + ") is not readable guest memory";
            else load.planes = ReadHtile(*bytes, t.htileStencil);
            load.fromGuestBytes = true;
        }
        if (!why.empty()) load.planes = {PlaneClear::Unknown, PlaneClear::Unknown};
    }
    const auto decide = [&](PlaneClear state, const char* aspect) {
        if (state == PlaneClear::Cleared) return true;
        if (state == PlaneClear::Data) return false;
        const std::string what = std::string(aspect) + " plane of the depth target with HTILE " + Hex(t.htileAddress) + " (" + std::to_string(t.width) + "x" + std::to_string(t.height) + ") is " + Name(state);
        if (state == PlaneClear::Partial)
            throw NotImplemented("GX-DRAW-HTILE-PARTIAL", what + ": per-tile HTILE clear state (clear only the cleared tiles, or decompress HTILE into the attachment)");
        throw NotImplemented("GX-DRAW-HTILE-UNKNOWN", what + (why.empty() ? std::string() : ": " + why) + " (needs a full-cover HTILE clear or an HTILE-aware depth upload)");
    };
    if (t.hasDepth) load.depthClear = decide(load.planes.depth, "the depth");
    // A stencil outside HTILE is never fast cleared (AnyPS5 writes the stencil aspect only with htileStencil).
    if (t.hasStencil && t.htileStencil) load.stencilClear = decide(load.planes.stencil, "the stencil");
    return load;
}

void DepthClearTracker::Commit(const HtileTarget& t, const DepthLoad& load) {
    if (t.htileAddress == 0) return;
    const auto size = HtileMetadataBytes(t.width, t.height);
    const auto found = records.find(t.htileAddress);
    const bool known = found != records.end() && found->second.width == t.width && found->second.height == t.height && found->second.htileStencil == t.htileStencil;
    Require(known != load.firstSight, "DepthClearTracker::Commit without the matching Plan");
    Record r = known ? found->second : Record{};
    r.width = t.width;
    r.height = t.height;
    r.htileStencil = t.htileStencil;
    // A known record keeps what was noted since Plan for the aspects this pass does not bind.
    if (!known) r.planes = load.planes;
    if (t.hasDepth) r.planes.depth = PlaneClear::Data;
    if (t.hasStencil || !t.htileStencil) r.planes.stencil = PlaneClear::Data;
    // A first sight read the guest words; they stay current unless they were stale or unreadable (Unknown).
    if (!known) r.bytesCurrent = load.planes.depth != PlaneClear::Unknown && load.planes.stencil != PlaneClear::Unknown;
    if (load.depthClear || load.stencilClear) {
        // The host applied the clear; the guest words keep saying "cleared" (the host never writes HTILE).
        r.bytesCurrent = false;
        r.clearDepth = load.clearDepth;
        r.clearStencil = load.clearStencil;
    }
    // One record per HTILE byte: surfaces over the same words are replaced by this one.
    // A replaced record whose clear the host consumed leaves its guest words stale (forgetRecord), so a later first
    // sight of that surface is refused instead of reading them as "cleared".
    for (auto it = records.begin(); it != records.end();) {
        if (!(known && it->first == t.htileAddress) && Overlaps(it->first, HtileMetadataBytes(it->second.width, it->second.height), t.htileAddress, size)) {
            const auto next = std::next(it);
            forgetRecord(it);
            it = next;
        } else {
            ++it;
        }
    }
    records[t.htileAddress] = r;
}

void DepthClearTracker::forgetRecord(std::map<std::uint64_t, Record>::iterator it) {
    if (!it->second.bytesCurrent) {
        auto begin = it->first;
        auto end = begin + HtileMetadataBytes(it->second.width, it->second.height);
        // Merge with the stale ranges it touches (the map stays disjoint).
        for (auto s = staleRanges.begin(); s != staleRanges.end();) {
            if (s->second < begin || s->first > end) {
                ++s;
                continue;
            }
            begin = std::min(begin, s->first);
            end = std::max(end, s->second);
            s = staleRanges.erase(s);
        }
        staleRanges[begin] = end;
    }
    records.erase(it);
}

bool DepthClearTracker::StaleBytes(std::uint64_t address, std::uint64_t bytes) const {
    for (const auto& [begin, end] : staleRanges)
        if (Overlaps(begin, end - begin, address, bytes)) return true;
    return false;
}

void DepthClearTracker::Invalidate() {
    for (auto it = records.begin(); it != records.end();) {
        if (it->second.bytesCurrent) {
            it = records.erase(it);
            continue;
        }
        it->second.planes = {PlaneClear::Unknown, PlaneClear::Unknown};
        ++it;
    }
}

bool DepthClearTracker::NeedsGuestRead(const HtileTarget& t) const {
    if (t.htileAddress == 0) return false;
    const auto found = records.find(t.htileAddress);
    return !(found != records.end() && found->second.width == t.width && found->second.height == t.height && found->second.htileStencil == t.htileStencil);
}

const DepthClearTracker::Record* DepthClearTracker::Find(std::uint64_t htileAddress) const {
    const auto found = records.find(htileAddress);
    return found == records.end() ? nullptr : &found->second;
}

}
