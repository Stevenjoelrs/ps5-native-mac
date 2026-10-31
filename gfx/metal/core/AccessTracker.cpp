// SPDX-License-Identifier: GPL-2.0-only
#include "AccessTracker.hpp"
#include "Common.hpp"
#include <algorithm>

namespace AgcDriver::Metal {

void AccessTracker::add(std::vector<Range>& ranges, std::uint64_t begin, std::uint64_t end) {
    // Insert and merge with every range it touches (adjacent ranges merge too).
    auto it = std::lower_bound(ranges.begin(), ranges.end(), begin, [](const Range& r, std::uint64_t b) { return r.end < b; });
    auto last = it;
    while (last != ranges.end() && last->begin <= end) {
        begin = std::min(begin, last->begin);
        end = std::max(end, last->end);
        ++last;
    }
    it = ranges.erase(it, last);
    ranges.insert(it, Range{begin, end});
}

bool AccessTracker::overlaps(const std::vector<Range>& ranges, std::uint64_t begin, std::uint64_t end) {
    // First range ending after `begin`; it overlaps when it starts before `end`.
    const auto it = std::upper_bound(ranges.begin(), ranges.end(), begin, [](std::uint64_t b, const Range& r) { return b < r.end; });
    return it != ranges.end() && it->begin < end;
}

void AccessTracker::Note(std::uint64_t serial, std::uint64_t begin, std::uint64_t end, bool write) {
    Require(begin < end, "AccessTracker: empty range");
    Require(batches.empty() || serial >= batches.back().serial, "AccessTracker: accesses must be noted in batch order");
    if (batches.empty() || batches.back().serial != serial) batches.push_back(Batch{serial, {}, {}});
    add(write ? batches.back().writes : batches.back().reads, begin, end);
}

void AccessTracker::Retire(std::uint64_t completedSerial) {
    while (!batches.empty() && batches.front().serial <= completedSerial) batches.pop_front();
}

std::optional<std::uint64_t> AccessTracker::NewestAccess(std::uint64_t begin, std::uint64_t end, bool reads) const {
    if (begin >= end) return std::nullopt;
    for (auto it = batches.rbegin(); it != batches.rend(); ++it) {
        if (overlaps(it->writes, begin, end) || (reads && overlaps(it->reads, begin, end))) return it->serial;
    }
    return std::nullopt;
}

bool AccessTracker::BatchWrites(std::uint64_t serial, std::uint64_t begin, std::uint64_t end) const {
    if (begin >= end) return false;
    for (auto it = batches.rbegin(); it != batches.rend(); ++it) {
        if (it->serial == serial) return overlaps(it->writes, begin, end);
        if (it->serial < serial) break;
    }
    return false;
}

std::pair<std::uint64_t, std::uint64_t> AccessTracker::NewestWriteRange(std::uint64_t begin, std::uint64_t end) const {
    for (auto it = batches.rbegin(); it != batches.rend(); ++it)
        for (const auto& r : it->writes)
            if (r.begin < end && begin < r.end) return {r.begin, r.end};
    return {0, 0};
}

std::size_t AccessTracker::Ranges() const {
    std::size_t n = 0;
    for (const auto& b : batches) n += b.writes.size() + b.reads.size();
    return n;
}

}
