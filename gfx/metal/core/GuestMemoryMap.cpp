// SPDX-License-Identifier: GPL-2.0-only
#include "GuestMemoryMap.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <set>
#include <tuple>

namespace AgcDriver::Metal {

namespace BdaAbi = ShaderRecompiler::BdaAbi;

namespace {
// Walks the pieces of `pieces` (mappings by address) that cover [begin, end) back to back with equal
// permissions, calling `visit` on each in address order. False when a gap, a permission change or the end
// of the set comes first, or the range is empty or wraps.
template <class Pieces, class Visit>
bool WalkCover(const Pieces& pieces, std::uint64_t begin, std::uint64_t end, Visit&& visit) {
    if (end <= begin) return false;
    auto it = pieces.upper_bound(begin);
    if (it == pieces.begin()) return false;
    --it;
    if (begin >= it->second.address + it->second.bytes) return false;
    const auto permissions = it->second.permissions;
    for (;;) {
        visit(it->second);
        const auto pieceEnd = it->second.address + it->second.bytes;
        if (end <= pieceEnd) return true;
        ++it;
        if (it == pieces.end() || it->second.address != pieceEnd || it->second.permissions != permissions) return false;
    }
}
}  // namespace

GuestMemoryMap::GuestMemoryMap(const GuestWindowConfig& c) : config(c) {
    Require(config.pageBytes != 0 && (config.pageBytes & (config.pageBytes - 1)) == 0, "host page size must be a power of two");
    Require(config.stride != 0 && config.stride % config.pageBytes == 0, "window stride must be a multiple of the host page");
    Require(2 * config.stride <= config.maxBufferLength, "canonical windows (2 * stride) exceed maxBufferLength");
}

MappingDiff GuestMemoryMap::Update(std::span<const GuestRange> ranges, std::uint64_t newGeneration) {
    MappingDiff diff;
    std::vector<const GuestRange*> accepted;
    for (const auto& range : ranges) {
        if (!range.gpu) continue;
        if (range.bytes == 0) {
            diff.refused.push_back("empty GPU range at 0x" + HexDigits(range.address));
            continue;
        }
        if (range.address % config.pageBytes != 0 || range.bytes % config.pageBytes != 0) {
            diff.refused.push_back("GPU range [" + std::to_string(range.address) + ", +" + std::to_string(range.bytes) + ") is not aligned to the " + std::to_string(config.pageBytes) + "-byte host page; the runtime must place GPU mappings on host-page boundaries (METAL_DESIGN §3.1)");
            continue;
        }
        accepted.push_back(&range);
    }
    std::sort(accepted.begin(), accepted.end(), [](const GuestRange* a, const GuestRange* b) { return a->address < b->address; });
    for (std::size_t i = 1; i < accepted.size(); ++i)
        if (accepted[i]->address < accepted[i - 1]->address + accepted[i - 1]->bytes)
            throw MetalBackendError("GPU guest mappings overlap at 0x" + HexDigits(accepted[i]->address) + "; each guest byte must belong to exactly one mapping");

    // perf (GX-MAP-UPDATE-UNCHANGED): the registry generation moves with every guest mapping change, GPU-visible or not (CPU-only
    // pools, thread stacks, file mappings), and SyncGuestMappings then re-read the whole registry (reap(), once per draw) and
    // rebuilt this map and walked every window: 202 of 7633 command-processor samples in the q3-data gameplay sample, 91 of them
    // here. When the accepted GPU ranges are exactly the current mappings nothing a window depends on changed: take the
    // generation and return (only the refusals, reported above, remain). APS5_NO_MAP_UPDATE_SHORTCUT=1 rebuilds as before.
    static const bool noShortcut = std::getenv("APS5_NO_MAP_UPDATE_SHORTCUT") != nullptr;
    if (!noShortcut && accepted.size() == mappings.size()) {
        auto current = mappings.begin();
        bool same = true;
        for (const auto* r : accepted) {
            const auto permissions = (r->readable ? BdaAbi::Read : 0u) | (r->writable ? BdaAbi::Write : 0u);
            const auto& m = current->second;
            if (m.address != r->address || m.bytes != r->bytes || m.permissions != permissions || m.identity != r->identity) {
                same = false;
                break;
            }
            ++current;
        }
        if (same) {
            generation = newGeneration;
            return diff;
        }
    }
    std::map<std::uint64_t, Mapping> next;
    for (const auto* r : accepted) next.emplace(r->address, Mapping{r->address, r->bytes, (r->readable ? BdaAbi::Read : 0u) | (r->writable ? BdaAbi::Write : 0u), r->identity});
    // Windows survive only if their mapping is unchanged (same base, length and identity: a remap at the
    // same place is new memory the old NoCopy wrap does not see); permissions follow.
    // A window may span several back-to-back mappings (spanOf): it survives only if every mapping under it
    // is unchanged and they still cover it with one permission set.
    for (auto it = windows.begin(); it != windows.end();) {
        auto& w = it->second;
        bool unchanged = true;
        std::uint32_t permissions = 0;
        bool keep = WalkCover(next, w.guestBase, w.guestBase + w.bytes, [&](const Mapping& m) {
            const auto old = mappings.find(m.address);
            unchanged = unchanged && old != mappings.end() && old->second.bytes == m.bytes && old->second.identity == m.identity;
            permissions = m.permissions;
        });
        keep = keep && unchanged;
        if (keep && w.permissions != permissions) {
            w.permissions = permissions;
            diff.permissionsChanged.push_back(w.id);
        }
        if (keep) {
            ++it;
            continue;
        }
        diff.dropped.push_back(w);
        if (w.resident) residentBytes -= w.bytes;
        for (auto b = byBase.lower_bound(w.guestBase); b != byBase.end() && b->first == w.guestBase; ++b)
            if (b->second == &w) {
                byBase.erase(b);
                break;
            }
        it = windows.erase(it);
    }
    mappings = std::move(next);
    ++mappingsVersion;
    indexRuns();
    generation = newGeneration;
    ++bdaEpoch;
    if (!diff.permissionsChanged.empty()) ++bdaPropsEpoch;  // dropped windows leave the listed-id signature
    return diff;
}

void GuestMemoryMap::indexRuns() {
    // Forward: the start of each run; backward: its end. A run breaks at a gap or a permission change (WalkCover's rule).
    std::uint64_t begin = 0, prevEnd = 0;
    std::uint32_t prevPermissions = 0;
    bool first = true;
    for (auto& [address, m] : mappings) {
        if (first || m.address != prevEnd || m.permissions != prevPermissions) begin = m.address;
        m.runBegin = begin;
        prevEnd = m.address + m.bytes;
        prevPermissions = m.permissions;
        first = false;
    }
    std::uint64_t end = 0, nextRunBegin = 0;
    for (auto it = mappings.rbegin(); it != mappings.rend(); ++it) {
        auto& m = it->second;
        if (it == mappings.rbegin() || m.runBegin != nextRunBegin) end = m.address + m.bytes;  // the last mapping of its run
        m.runEnd = end;
        nextRunBegin = m.runBegin;
    }
}

std::optional<GuestMemoryMap::Span> GuestMemoryMap::spanOf(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0 || address + bytes < address) return std::nullopt;
    Span span{0, 0, 0, 0};
    std::size_t pieces = 0;
    std::uint64_t hash = 14695981039346656037ull;  // over (address, bytes, identity) of each piece
    // GX-MAP-RUN-INDEX: a word-wise mix (FNV-1a byte by byte was ~40 ns per piece; a 1 MiB texture over 64 KiB
    // mappings is 17 pieces, hashed on every Prepare). The value only has to change when a piece does.
    const auto mix = [&](std::uint64_t v) {
        hash = (hash ^ v) * 0x9e3779b97f4a7c15ull;
        hash ^= hash >> 29;
    };
    const bool covered = WalkCover(mappings, address, address + bytes, [&](const Mapping& m) {
        if (pieces++ == 0) {
            span.begin = m.address;
            span.permissions = m.permissions;
            span.identity = m.identity;
        }
        span.end = m.address + m.bytes;
        mix(m.address);
        mix(m.bytes);
        mix(m.identity);
    });
    if (!covered) return std::nullopt;
    // One mapping keeps its own identity; a run of several gets one derived from all of them (bit 63 set,
    // so it never equals a runtime identity token), so remapping any piece changes it.
    if (pieces > 1) span.identity = hash | (1ull << 63);
    return span;
}

std::uint64_t GuestMemoryMap::MappingEnd(std::uint64_t address) const {
    // End of the run of back-to-back, equal-permission mappings starting at the one holding `address` (GX-MAP-RUN-INDEX:
    // O(log n), the run is indexed when the mappings change).
    auto it = mappings.upper_bound(address);
    if (it == mappings.begin()) return 0;
    --it;
    if (address >= it->second.address + it->second.bytes) return 0;
    return it->second.runEnd;
}

std::optional<GuestMemoryMap::Run> GuestMemoryMap::MappingRun(std::uint64_t address) const {
    auto it = mappings.upper_bound(address);
    if (it == mappings.begin()) return std::nullopt;
    --it;
    if (address >= it->second.address + it->second.bytes) return std::nullopt;
    return Run{it->second.runBegin, it->second.runEnd, it->second.permissions};
}

std::pair<std::uint64_t, std::uint64_t> GuestMemoryMap::GpuBounds() const {
    if (mappings.empty()) return {0, 0};
    const auto& last = std::prev(mappings.end())->second;
    return {mappings.begin()->second.address, last.address + last.bytes};  // mappings never overlap: the last starts latest
}

std::uint64_t GuestMemoryMap::MappingIdentity(std::uint64_t address, std::uint64_t bytes) const {
    const auto span = spanOf(address, bytes);
    return span ? span->identity : 0;
}

bool GuestMemoryMap::IsGpuMapped(std::uint64_t address, std::uint64_t bytes) const { return spanOf(address, bytes).has_value(); }

std::pair<std::uint64_t, std::uint64_t> GuestMemoryMap::runAround(std::uint64_t address, std::uint64_t lo, std::uint64_t hi) const {
    // The run of back-to-back, equal-permission mappings holding `address`, clipped to [lo, hi).
    const auto it = std::prev(mappings.upper_bound(address));
    return {std::max(it->second.runBegin, lo), std::min(it->second.runEnd, hi)};
}

const GuestWindow* GuestMemoryMap::findWindow(std::uint64_t address, std::uint64_t bytes) const {
    // A window holding the range starts at or below `address` and is at most maxWindowBytes long (itself at most
    // maxBufferLength), so only bases within that distance can hold it. Same visiting order and tie-break as before.
    const auto reach = std::min(maxWindowBytes, config.maxBufferLength);
    const auto lowest = address > reach ? address - reach : 0;
    const GuestWindow* best = nullptr;
    for (auto it = byBase.upper_bound(address); it != byBase.begin();) {
        --it;
        if (it->first < lowest) break;
        const auto& w = *it->second;
        if (address + bytes <= w.guestBase + w.bytes && (best == nullptr || w.bytes < best->bytes)) best = &w;
    }
    return best;
}

std::optional<GuestReference> GuestMemoryMap::Reference(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial) {
    const auto span = spanOf(address, bytes);
    if (!span) return std::nullopt;
    bool created = false;
    const GuestWindow* found = findWindow(address, bytes);
    if (found == nullptr) {
        std::uint64_t begin, end;
        if (bytes <= config.stride) {
            const auto canonical = AlignDown(address, config.stride);
            std::tie(begin, end) = runAround(address, canonical, canonical + 2 * config.stride);
        } else {
            begin = std::max(AlignDown(address, config.pageBytes), span->begin);
            end = std::min(AlignUp(address + bytes, config.pageBytes), span->end);
            Require(end - begin <= config.maxBufferLength, "a single GPU access of " + std::to_string(bytes) + " bytes exceeds maxBufferLength; it cannot be wrapped without a copy");
        }
        GuestWindow w;
        w.id = nextId++;
        w.guestBase = begin;
        w.bytes = end - begin;
        w.permissions = span->permissions;
        const auto slot = windows.emplace(w.id, w).first;
        byBase.emplace(begin, &slot->second);
        found = &slot->second;
        maxWindowBytes = std::max(maxWindowBytes, w.bytes);
        created = true;
    }
    auto& w = windows.at(found->id);
    if (created || w.lastUse < serial) ++bdaEpoch;  // a new or newly referenced window may join a BDA table
    w.lastUse = std::max(w.lastUse, serial);
    const auto offset = address - w.guestBase;
    return GuestReference{w.id, offset, w.gpuAddress != 0 ? w.gpuAddress + offset : 0, created};
}

std::optional<GuestReference> GuestMemoryMap::Translate(std::uint64_t address, std::uint64_t bytes) const {
    if (!spanOf(address, bytes)) return std::nullopt;
    const auto* w = findWindow(address, bytes);
    if (w == nullptr) return std::nullopt;
    const auto offset = address - w->guestBase;
    return GuestReference{w->id, offset, w->gpuAddress != 0 ? w->gpuAddress + offset : 0, false};
}

void GuestMemoryMap::SetGpuAddress(std::uint64_t id, std::uint64_t gpuAddress) {
    const auto found = windows.find(id);
    Require(found != windows.end(), "SetGpuAddress for an unknown window");
    Require(gpuAddress != 0, "a wrapped buffer must have a non-zero gpuAddress");
    found->second.gpuAddress = gpuAddress;
    ++bdaEpoch;
    ++bdaPropsEpoch;
}

bool GuestMemoryMap::ForgetUnwrapped(std::uint64_t id) {
    const auto found = windows.find(id);
    if (found == windows.end() || found->second.gpuAddress != 0) return false;
    for (auto b = byBase.lower_bound(found->second.guestBase); b != byBase.end() && b->first == found->second.guestBase; ++b)
        if (b->second == &found->second) {
            byBase.erase(b);
            break;
        }
    windows.erase(found);
    ++bdaEpoch;
    return true;
}

ResidencyPlan GuestMemoryMap::PlanResidency(std::uint64_t serial, std::uint64_t completedSerial, std::uint64_t idleBefore, std::uint64_t budget) {
    ResidencyPlan plan;
    // 1. Everything the batch references must be resident: correctness before budget.
    for (auto& [id, w] : windows) {
        if (w.lastUse == serial && !w.resident) {
            w.resident = true;
            residentBytes += w.bytes;
            plan.add.push_back(id);
        }
    }
    const auto evictable = [&](const GuestWindow& w) { return w.resident && w.lastUse <= completedSerial && w.lastUse != serial; };
    std::vector<std::uint64_t> removed;
    const auto evict = [&](GuestWindow& w) {
        w.resident = false;
        residentBytes -= w.bytes;
        removed.push_back(w.id);
    };
    // 2. Idle windows leave.
    for (auto& [id, w] : windows)
        if (evictable(w) && w.lastUse < idleBefore) evict(w);
    // 3. Budget: least recently used first.
    // GX-GUEST-BUDGET-FLEX: when the windows that cannot leave (this batch's and those of batches still in flight) already
    // exceed the budget, evicting every other window cannot bring the set under it; it only churned: each gameplay batch
    // (~6.4 GiB pinned against 6 GiB) dropped every idle window, and the next batch re-wrapped (and in resident mode
    // re-aliased) them. The budget then stretches to the pinned set plus a quarter. APS5_GUEST_BUDGET_STRICT=1 restores it.
    static const bool strict = std::getenv("APS5_GUEST_BUDGET_STRICT") != nullptr;
    if (!strict && residentBytes > budget) {
        std::uint64_t pinned = 0;
        for (const auto& [id, w] : windows)
            if (w.resident && !evictable(w)) pinned += w.bytes;
        if (pinned >= budget) {
            budget = pinned + pinned / 4;
            ++budgetFlexes;
        }
    }
    if (residentBytes > budget) {
        std::vector<GuestWindow*> lru;
        for (auto& [id, w] : windows)
            if (evictable(w)) lru.push_back(&w);
        std::sort(lru.begin(), lru.end(), [](const GuestWindow* a, const GuestWindow* b) { return a->lastUse != b->lastUse ? a->lastUse < b->lastUse : a->id < b->id; });
        for (auto* w : lru) {
            if (residentBytes <= budget) break;
            evict(*w);
        }
    }
    // Evicted windows are released too (the wrap is only a view; re-wrapping on the next reference is
    // cheap and keeps the number of live NoCopy buffers bounded).
    for (const auto id : removed) {
        const auto& w = windows.at(id);
        for (auto b = byBase.lower_bound(w.guestBase); b != byBase.end() && b->first == w.guestBase; ++b)
            if (b->second == &w) {
                byBase.erase(b);
                break;
            }
        windows.erase(id);
    }
    plan.remove = std::move(removed);
    ++bdaEpoch;  // resident flags changed, windows left
    plan.residentBytes = residentBytes;
    plan.overBudget = residentBytes > budget;
    return plan;
}

std::vector<BdaAbi::Range> GuestMemoryMap::BdaTable(std::uint64_t serial) {
    static const bool noCache = std::getenv("APS5_NO_BDA_TABLE_CACHE") != nullptr;
    // The first build of this (serial, epoch) already stamped every listed window with `serial`; an identical
    // second call lists the same windows, so the stamps need no repeat.
    if (!noCache && bdaCache.valid && bdaCache.serial == serial && bdaCache.epoch == bdaEpoch) return bdaCache.table;
    // perf (GX-BDA-TABLE-SIG): a new batch serial used to rebuild the table (O(windows^2)) about 50 times a frame.
    // The table depends only on which windows are listed (and their fixed base / size / address / permissions
    // while the epoch holds), so the listed set's signature decides; the per-batch stamps still run (O(windows)).
    std::vector<const GuestWindow*> resident;
    resident.reserve(windows.size());
    std::uint64_t listed = 0x9e3779b97f4a7c15ull;
    for (auto& [id, w] : windows) {
        if (!w.resident && w.lastUse != serial) continue;
        Require(w.gpuAddress != 0, "BDA table requested before every listed window has a GPU address");
        w.lastUse = std::max(w.lastUse, serial);
        resident.push_back(&w);
        listed = (listed ^ id) * 0x100000001b3ull;
        listed ^= listed >> 31;
    }
    if (!noCache && bdaCache.valid && bdaCache.propsEpoch == bdaPropsEpoch && bdaCache.listed == listed) {
        bdaCache.serial = serial;
        bdaCache.epoch = bdaEpoch;
        return bdaCache.table;
    }
    bdaCache.valid = false;
    std::vector<std::uint64_t> cuts;
    cuts.reserve(resident.size() * 2);
    for (const auto* w : resident) {
        cuts.push_back(w->guestBase);
        cuts.push_back(w->guestBase + w->bytes);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    // Elementary intervals between consecutive cuts; each is served by the covering window that starts
    // latest (most room ahead of the address), and runs of one window merge into one entry.
    std::vector<BdaAbi::Range> table;
    for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
        const auto begin = cuts[i], end = cuts[i + 1];
        const GuestWindow* best = nullptr;
        for (const auto* w : resident)
            if (w->guestBase <= begin && end <= w->guestBase + w->bytes && (best == nullptr || w->guestBase > best->guestBase)) best = w;
        if (best == nullptr) continue;
        const auto device = best->gpuAddress + (begin - best->guestBase);
        if (!table.empty() && table.back().end == begin && table.back().deviceAddress + (begin - table.back().begin) == device && table.back().permissions == best->permissions) {
            table.back().end = end;
            continue;
        }
        table.push_back({begin, end, device, best->permissions, 0});
    }
    // Stamping above only touches windows that were already listed: it does not change what the next call lists.
    if (!noCache) bdaCache = BdaCache{true, serial, bdaEpoch, listed, bdaPropsEpoch, table};
    return table;
}

const GuestWindow* GuestMemoryMap::Window(std::uint64_t id) const {
    const auto found = windows.find(id);
    return found != windows.end() ? &found->second : nullptr;
}

std::vector<GuestWindow> GuestMemoryMap::Windows() const {
    std::vector<GuestWindow> out;
    for (const auto& [id, w] : windows) out.push_back(w);
    return out;
}

std::vector<GuestRange> GuestRangeIdentities::Collect(const GuestAllocations::Lease& lease) {
    std::vector<GuestRange> out;
    std::map<std::uint64_t, Known> current;
    for (const auto& range : lease) {
        if (range == nullptr || !range->gpu || !range->readable || range->bytes == 0) continue;
        std::uint64_t identity = 0;
        if (const auto found = known.find(range->address); found != known.end()) {
            const auto previous = found->second.range.lock();
            if (previous == range) identity = found->second.identity;
        }
        if (identity == 0) identity = next++;
        current[range->address] = Known{range, identity};
        out.push_back(GuestRange{range->address, range->bytes, range->readable, range->writable, true, identity});
    }
    known = std::move(current);
    return out;
}

DroppedWindowPlan PlanDroppedWindow(const GuestWindow& w, std::uint64_t openSerial, std::uint64_t completedSerial) {
    DroppedWindowPlan plan;
    const bool open = w.lastUse == openSerial;
    plan.addNow = open && !w.resident;
    plan.removeAtOpenCompletion = open || w.lastUse > completedSerial;
    return plan;
}

}
