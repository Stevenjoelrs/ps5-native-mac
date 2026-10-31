// PAR-STEP2..4 (internal design notes (not included)): the driver-independent pieces of the draw run-ahead,
// header-only so tests/test_draw_ahead.cpp checks them without the driver.
//
//  - SlotRing: the worker publishes one slot per translated draw in stream order; the command processor (CP) takes
//    the slot of the draw it is about to execute. A slot behind the CP's cursor (a draw the CP skipped: predication,
//    COND_EXEC, a branch) is dropped, never served. The CP never waits for a slot.
//  - AppendRuns: the (runs, words) of a draw-entry variant from a stage's captured regions, as Driver::cacheDrawStages
//    builds them (address-sorted, stable, dword payloads), so Driver::validateVariant consumes a worker's variant
//    exactly as it consumes one the CP inserted.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::DriverDetail::DrawAhead {

// One captured region: a guest address and the bytes read there (a multiple of 4).
struct RegionBytes {
    std::uint64_t address = 0;
    std::span<const std::byte> bytes;
};

// Driver::cacheDrawStages' variant payload: regions stable-sorted by address, one run per region, the dwords in run
// order. `runs` / `words` are appended to (a variant is built once per stage).
inline void AppendRuns(std::vector<RegionBytes> regions, std::vector<std::pair<std::uint64_t, std::uint64_t>>& runs, std::vector<std::uint32_t>& words) {
    std::stable_sort(regions.begin(), regions.end(), [](const RegionBytes& a, const RegionBytes& b) { return a.address < b.address; });
    for (const auto& region : regions) {
        runs.emplace_back(region.address, region.address + region.bytes.size());
        const auto count = region.bytes.size() / sizeof(std::uint32_t);
        const auto offset = words.size();
        words.resize(offset + count);
        if (count != 0) std::memcpy(words.data() + offset, region.bytes.data(), count * sizeof(std::uint32_t));
    }
}

// The slots of one submission, in the worker's (linear) stream order. Thread-safe; the lock is held only around the
// deque operations (never while translating or drawing).
template <typename Slot>
class SlotRing {
public:
    struct Taken {
        Slot slot{};
        bool found = false;
        std::size_t dropped = 0;  // slots behind the cursor discarded by this take
    };

    void Publish(std::size_t cursor, Slot slot) {
        std::lock_guard lock(mutex);
        entries.push_back({cursor, std::move(slot)});
    }

    // The slot of the draw at `cursor`, if the worker published one; every slot before it is dropped. A slot after
    // the cursor stays (the CP reaches it later).
    Taken Take(std::size_t cursor) {
        Taken taken;
        std::lock_guard lock(mutex);
        while (!entries.empty() && entries.front().cursor < cursor) {
            entries.pop_front();
            ++taken.dropped;
        }
        if (!entries.empty() && entries.front().cursor == cursor) {
            taken.slot = std::move(entries.front().slot);
            taken.found = true;
            entries.pop_front();
        }
        return taken;
    }

    // Slots not yet taken or dropped.
    std::size_t Size() {
        std::lock_guard lock(mutex);
        return entries.size();
    }

    // Submission end (or start): every slot is discarded. Returns how many were never taken.
    std::size_t Clear() {
        std::lock_guard lock(mutex);
        const auto left = entries.size();
        entries.clear();
        return left;
    }

private:
    struct Entry {
        std::size_t cursor;
        Slot slot;
    };
    std::mutex mutex;
    std::deque<Entry> entries;
};

// What a verify-mode comparison of one stage found (APS5_VERIFY_DRAW_AHEAD): the consume-time validation verdict
// against whether the worker's result equals a fresh CP translation of the same draw.
enum class VerifyClass : std::uint8_t {
    ValidatedEqual,     // validation accepted and the results are equal: a correct hit
    ValidatedDiffering, // validation accepted a result that differs from the CP's: a correctness bug
    RejectedEqual,      // validation refused an equal result: a lost hit (stale-looking but equal bytes)
    RejectedDiffering,  // validation refused a differing result: a correct miss
};

inline VerifyClass Classify(bool validated, bool equal) {
    if (validated) return equal ? VerifyClass::ValidatedEqual : VerifyClass::ValidatedDiffering;
    return equal ? VerifyClass::RejectedEqual : VerifyClass::RejectedDiffering;
}

// An environment switch's value: set and neither empty nor "0".
inline bool FlagValue(const char* value) { return value != nullptr && value[0] != '\0' && value[0] != '0'; }
// APS5_VERIFY_DRAW_AHEAD: 0 off, 1 compare and draw through the CP's own translation, 2 compare and draw through
// the worker's (validated) result.
inline int VerifyLevelValue(const char* text) {
    if (!FlagValue(text)) return 0;
    return text[0] == '2' ? 2 : 1;
}

}
