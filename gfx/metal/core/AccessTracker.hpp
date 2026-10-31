// Guest-memory accesses of unfinished batches (METAL_DESIGN §5.5): which recorded batch writes or reads
// a guest range. Backs MetalDevice's CPU-visibility queries (RecordedWritesSettled, OpenWriteOverlaps,
// ResolveMemory) and CopyBuffer's CPU-path rule, which AnyPS5's Recorder answers from its pending-write
// and in-place-read tracking. Zero copy makes this the only coherence state: a GPU write lands in guest
// memory itself, so the CPU only has to wait for the batch.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_ACCESSTRACKER_HPP
#define ANYPS5_GFX_METAL_CORE_ACCESSTRACKER_HPP

#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace AgcDriver::Metal {

class AccessTracker {
public:
    // Batch `serial` (the open one, serials increase) accesses [begin, end).
    void Note(std::uint64_t serial, std::uint64_t begin, std::uint64_t end, bool write);
    // Batches up to `completedSerial` finished: their accesses are forgotten.
    void Retire(std::uint64_t completedSerial);
    // Newest unfinished batch that writes (or, with `reads`, also reads) any byte of [begin, end).
    std::optional<std::uint64_t> NewestAccess(std::uint64_t begin, std::uint64_t end, bool reads) const;
    // Whether batch `serial` itself writes any byte of the range (the open batch's overlap test).
    bool BatchWrites(std::uint64_t serial, std::uint64_t begin, std::uint64_t end) const;
    std::size_t Ranges() const;
    // perf2 diagnostics: the write range of the newest batch overlapping [begin, end) (0, 0: none).
    std::pair<std::uint64_t, std::uint64_t> NewestWriteRange(std::uint64_t begin, std::uint64_t end) const;

private:
    struct Range {
        std::uint64_t begin, end;
    };
    struct Batch {
        std::uint64_t serial;
        std::vector<Range> writes, reads;  // merged, sorted by begin
    };
    static void add(std::vector<Range>& ranges, std::uint64_t begin, std::uint64_t end);
    static bool overlaps(const std::vector<Range>& ranges, std::uint64_t begin, std::uint64_t end);
    std::deque<Batch> batches;  // oldest first
};

}

#endif
