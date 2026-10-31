// SPDX-License-Identifier: GPL-2.0-only
#include "TextureCache.hpp"
#include "Common.hpp"
#include <algorithm>

namespace AgcDriver::Metal {

std::size_t TextureKeyHash::operator()(const TextureKey& k) const {
    Fnv1a64 h;
    h.U64(k.address);
    for (const auto v : {k.vkFormat, k.width, k.height, k.depth, k.layers, k.mips, k.tileMode, k.pipeBankXor, k.dimension, k.samples}) h.U32(v);
    h.U64(k.contents);
    return static_cast<std::size_t>(h.value);
}

template <typename F> void TextureCache::forEachOverlap(std::uint64_t begin, std::uint64_t end, F&& f) const {
    if (begin >= end) return;
    const auto from = begin > maxSpan ? begin - maxSpan : 0;
    for (auto it = byBegin.lower_bound(from); it != byBegin.end() && it->first < end; ++it) {
        const auto& entry = *it->second;
        if (entry.guestEnd <= begin) continue;
        f(it->second);
    }
}

TextureCache::Lru::iterator TextureCache::at(std::uint64_t handle) {
    const auto found = byHandle.find(handle);
    Require(found != byHandle.end(), [&] { return "texture cache: unknown handle " + std::to_string(handle); });
    return found->second;
}

const TextureEntry* TextureCache::Entry(std::uint64_t handle) const {
    const auto found = byHandle.find(handle);
    return found != byHandle.end() ? &*found->second : nullptr;
}

TextureLookup TextureCache::Find(const TextureKey& key, std::uint64_t collected, const UnchangedSince& unchangedSince) {
    const auto found = byKey.find(key);
    if (found == byKey.end()) return {};
    auto it = found->second;
    lru.splice(lru.begin(), lru, it);
    TextureLookup lookup;
    lookup.entry = &*it;
    // An authoritative texture is newer than guest memory by definition (its write-back is pending);
    // the guest generation moving under it means a CPU write raced the GPU result, which
    // InvalidateRange reports. Otherwise the host copy is current only while its guest range has no
    // store stamped after the upload's generation (AnyPS5: CollectWrites, then UnchangedSince). Comparing
    // the upload generation with `collected` would treat every collect or store anywhere in guest memory
    // as a change of this surface and re-detile it on every use.
    const bool current = !it->stale && collected != 0 && it->validGeneration != 0 && unchangedSince && unchangedSince(it->validGeneration);
    lookup.needsUpload = !it->authoritative && !current;
    return lookup;
}

TextureEntry& TextureCache::Insert(const TextureKey& key, std::uint64_t handle, std::uint64_t bytes, std::uint64_t guestBegin, std::uint64_t guestEnd, std::uint64_t generation, bool authoritative) {
    Require(byKey.count(key) == 0, "texture cache: key inserted twice");
    Require(byHandle.count(handle) == 0, "texture cache: handle inserted twice");
    Require(guestBegin < guestEnd, "texture cache: empty guest range");
    TextureEntry entry;
    entry.key = key;
    entry.handle = handle;
    entry.bytes = bytes;
    entry.guestBegin = guestBegin;
    entry.guestEnd = guestEnd;
    entry.validGeneration = generation;
    entry.authoritative = authoritative;
    ++mutations;
    lru.push_front(entry);
    byKey.emplace(key, lru.begin());
    byHandle.emplace(handle, lru.begin());
    byBegin.emplace(guestBegin, lru.begin());
    maxSpan = std::max(maxSpan, guestEnd - guestBegin);
    if (authoritative) authoritativeHandles.insert(handle);
    resident += bytes;
    sampledBytes += bytes;  // everTarget starts false (MarkAuthoritative moves it)
    return lru.front();
}

void TextureCache::MarkUploaded(std::uint64_t handle, std::uint64_t generation) {
    auto it = at(handle);
    Require(!it->authoritative, "texture cache: an upload over an authoritative texture would discard GPU results");
    if (it->validGeneration != generation || it->stale) ++mutations;
    it->validGeneration = generation;
    it->stale = false;
}

void TextureCache::Touch(std::uint64_t handle, std::uint64_t frame, std::uint64_t serial) {
    auto it = at(handle);
    it->lastUseFrame = std::max(it->lastUseFrame, frame);
    it->busyUntilSerial = std::max(it->busyUntilSerial, serial);
    lru.splice(lru.begin(), lru, it);
}

void TextureCache::MarkAuthoritative(std::uint64_t handle) {
    auto it = at(handle);
    if (!it->authoritative || it->stale || !it->everTarget) ++mutations;  // (re-marking a rendered target is the common case)
    it->authoritative = true;
    authoritativeHandles.insert(handle);
    if (!it->everTarget) {
        sampledBytes -= it->bytes;
        targetPoolResident += it->bytes;
    }
    it->everTarget = true;
    it->stale = false;
}

void TextureCache::MarkWrittenBack(std::uint64_t handle, std::uint64_t generation) {
    auto it = at(handle);
    ++mutations;
    it->authoritative = false;
    authoritativeHandles.erase(handle);
    it->stale = false;
    it->validGeneration = generation;
}

void TextureCache::Discard(std::uint64_t handle, bool markStale) {
    auto it = at(handle);
    Require(it->authoritative, "texture cache: discard of a texture that holds no pending GPU results");
    ++mutations;
    it->authoritative = false;
    authoritativeHandles.erase(handle);
    it->stale = markStale;
    if (markStale) it->validGeneration = 0;
}

std::vector<std::uint64_t> TextureCache::InvalidateRange(std::uint64_t begin, std::uint64_t end, bool keepHostOnly) {
    std::vector<std::uint64_t> conflicts;
    forEachOverlap(begin, end, [&](Lru::iterator it) {
        if (it->authoritative) {
            conflicts.push_back(it->handle);
            ++mutations;
        } else if (!(keepHostOnly && it->hostOnly) && !it->stale) {
            it->stale = true;
            ++mutations;
        }
    });
    return conflicts;
}

std::vector<std::uint64_t> TextureCache::Overlapping(std::uint64_t begin, std::uint64_t end) const {
    std::vector<std::uint64_t> out;
    forEachOverlap(begin, end, [&](Lru::iterator it) { out.push_back(it->handle); });
    return out;
}

EvictionPlan TextureCache::PlanEviction(std::uint64_t targetBytes, std::uint64_t completedSerial) const {
    EvictionPlan plan;
    const auto target = std::min(targetBytes, budget);
    auto bytes = resident;
    for (auto it = lru.rbegin(); it != lru.rend() && bytes > target; ++it) {
        if (it->busyUntilSerial > completedSerial) continue;
        // A rendered depth/stencil plane holds the only copy of its texels (no write-back path): pinned.
        if (it->authoritative && it->hostOnly) continue;
        if (it->authoritative) {
            plan.writeBack.push_back(it->handle);
            continue;
        }
        plan.drop.push_back(it->handle);
        bytes -= it->bytes;
    }
    plan.bytesAfter = bytes;
    return plan;
}

EvictionPlan TextureCache::PlanEvictionSplit(std::uint64_t targetBytes, std::uint64_t targetPoolLimit, std::uint64_t completedSerial, bool countWriteBacks) const {
    EvictionPlan plan;
    const auto sampledLimit = std::min(targetBytes, budget);
    const auto targetLimit = std::min(targetBytes, targetPoolLimit);
    std::uint64_t sampled = sampledBytes, targets = targetPoolResident;
    // Both pools within their limits: nothing to evict (the common case), no LRU walk.
    if (sampled <= sampledLimit && targets <= targetLimit) {
        plan.bytesAfter = sampled + targets;
        return plan;
    }
    for (auto it = lru.rbegin(); it != lru.rend(); ++it) {
        auto& pool = it->everTarget ? targets : sampled;
        if (pool <= (it->everTarget ? targetLimit : sampledLimit)) continue;
        if (it->busyUntilSerial > completedSerial) continue;
        if (it->authoritative && it->hostOnly) continue;
        if (it->authoritative) {
            plan.writeBack.push_back(it->handle);
            if (countWriteBacks) pool -= it->bytes;
            continue;
        }
        plan.drop.push_back(it->handle);
        pool -= it->bytes;
    }
    plan.bytesAfter = sampled + targets;
    return plan;
}

void TextureCache::Remove(std::uint64_t handle) {
    auto it = at(handle);
    Require(!it->authoritative, "texture cache: removing an authoritative texture would lose GPU results; write it back first");
    ++mutations;
    resident -= it->bytes;
    (it->everTarget ? targetPoolResident : sampledBytes) -= it->bytes;
    for (auto [b, e] = byBegin.equal_range(it->guestBegin); b != e; ++b)
        if (b->second == it) { byBegin.erase(b); break; }
    authoritativeHandles.erase(handle);
    byKey.erase(it->key);
    byHandle.erase(handle);
    lru.erase(it);
}

void TextureCache::MarkHostOnly(std::uint64_t handle) {
    auto it = at(handle);
    if (!it->hostOnly) ++mutations;
    it->hostOnly = true;
}

std::vector<std::uint64_t> TextureCache::AuthoritativeOverlapping(std::uint64_t begin, std::uint64_t end, const TextureKey* except) const {
    std::vector<std::uint64_t> out;
    for (const auto handle : authoritativeHandles) {
        const auto& entry = *byHandle.at(handle);
        if (entry.guestEnd <= begin || entry.guestBegin >= end) continue;
        if (except != nullptr && entry.key == *except) continue;
        out.push_back(entry.handle);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::uint64_t> TextureCache::PendingWriteBacks() const {
    std::vector<std::uint64_t> out;
    for (const auto handle : authoritativeHandles)
        if (!byHandle.at(handle)->hostOnly) out.push_back(handle);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::uint64_t> TextureCache::NoteWriteBack(std::uint64_t handle, std::uint64_t generation) {
    auto it = at(handle);
    Require(it->authoritative && !it->hostOnly, "texture cache: write-back of a texture that holds no pending GPU results");
    ++mutations;
    it->authoritative = false;
    authoritativeHandles.erase(handle);
    // Every other copy of these bytes is older than the write-back (AnyPS5: the store stamps the range, so
    // their UnchangedSince fails too; marking them stale keeps an untracked range correct as well).
    const auto conflicts = InvalidateRange(it->guestBegin, it->guestEnd);
    // The written-back texture itself is the source of the new guest bytes: current at their stamp.
    it->stale = false;
    it->validGeneration = generation;
    return conflicts;
}

}
