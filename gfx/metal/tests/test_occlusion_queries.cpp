// SPDX-License-Identifier: GPL-2.0-only
// GX-OCCLUSION-REAL bookkeeping (core/OcclusionQueries.hpp), headless: dump classification, the query-block image,
// bracket matching, the image ring's reuse rule, fallbacks and statistics.
#include "TestMain.hpp"
#include "OcclusionQueries.hpp"
#include <algorithm>
#include <cstring>
#include <vector>

using namespace AgcDriver::Metal;

namespace {
std::uint64_t at(const std::vector<std::byte>& b, std::uint64_t offset) {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + offset, 8);
    return v;
}
void put(std::vector<std::byte>& b, std::uint64_t offset, std::uint64_t v) { std::memcpy(b.data() + offset, &v, 8); }
}  // namespace

TEST(occlusion_dump_classification) {
    CHECK(ClassifyOcclusionDump(0x1000) == OcclusionDump::Begin);
    CHECK(ClassifyOcclusionDump(0x1008) == OcclusionDump::End);
    CHECK(ClassifyOcclusionDump(0x1004) == OcclusionDump::Unaligned);
}

TEST(occlusion_image_result_is_end_minus_begin_with_ready_bits) {
    std::vector<std::byte> image(OcclusionImageBytes);
    WriteOcclusionImage(image, 0);
    for (std::uint64_t b = 0; b < OcclusionBlocks; ++b) {
        CHECK_EQ(at(image, b * 16), OcclusionReady);
        CHECK_EQ(at(image, b * 16 + 8), OcclusionReady);
    }
    CHECK_EQ(OcclusionResult(image), std::uint64_t{0});
    WriteOcclusionImage(image, 1234);
    CHECK_EQ(at(image, OcclusionCounterSlot), OcclusionReady | 1234);
    CHECK_EQ(OcclusionResult(image), std::uint64_t{1234});
    // Accumulate adds to the preset slot: ready | (a + b).
    put(image, OcclusionCounterSlot, at(image, OcclusionCounterSlot) + 66);
    CHECK_EQ(OcclusionResult(image), std::uint64_t{1300});
}

TEST(occlusion_bracket_counts_into_its_image_and_ends_once) {
    OcclusionQueries q(4);
    std::vector<std::byte> buffer(q.BufferBytes(), std::byte{0x5a});
    CHECK(!q.Counting());
    CHECK(!q.CountingOffset().has_value());
    CHECK(q.Begin(0x8000, 0, 1, buffer));
    q.NoteCountedDraw();
    CHECK(q.Counting());
    CHECK_EQ(*q.CountingOffset(), std::uint64_t{0});  // counter 0
    CHECK_EQ(at(buffer, 0), OcclusionReady);          // preset
    CHECK_EQ(at(buffer, 8), std::uint64_t{0x5a5a5a5a5a5a5a5a});  // other counters untouched
    // An end dump of another block does not close it.
    CHECK(q.End(0x9000, 1).fallback == OcclusionFallback::NoBegin);
    CHECK(q.Counting());
    const auto ended = q.End(0x8000, 1);
    CHECK(ended.fallback == OcclusionFallback::None);
    CHECK_EQ(ended.counterOffset, std::uint64_t{0});
    CHECK(!q.Counting());
    CHECK(q.End(0x8000, 1).fallback == OcclusionFallback::NoBegin);  // a second end: no bracket
}

TEST(occlusion_images_are_reused_only_after_their_batch_completed) {
    OcclusionQueries q(2);
    std::vector<std::byte> buffer(q.BufferBytes());
    CHECK(q.Begin(0x100, 0, 5, buffer));
    q.NoteCountedDraw();
    CHECK(q.End(0x100, 5).fallback == OcclusionFallback::None);  // image 0 busy until batch 5
    CHECK(q.Begin(0x200, 0, 5, buffer));
    q.NoteCountedDraw();
    CHECK_EQ(*q.CountingOffset(), OcclusionCounterBytes);  // counter 1
    CHECK(q.End(0x200, 6).fallback == OcclusionFallback::None);
    // Both images in flight (completed 4): no image, the query is answered "visible".
    CHECK(!q.Begin(0x300, 4, 6, buffer));
    CHECK(!q.Counting());
    CHECK(q.End(0x300, 6).fallback == OcclusionFallback::RingFull);
    // Batch 5 completed: image 0 is free again (image 1 is not).
    CHECK(q.Begin(0x400, 5, 7, buffer));
    q.NoteCountedDraw();
    CHECK_EQ(*q.CountingOffset(), std::uint64_t{0});
    q.Taint();
    CHECK(q.End(0x400, 7).fallback == OcclusionFallback::Tainted);
    CHECK(!q.Begin(0x500, 5, 7, buffer));  // image 1 (batch 6) still busy, image 0 busy until 7
    q.End(0x500, 7);
    CHECK_EQ(q.Totals().fallbacks[static_cast<std::size_t>(OcclusionFallback::RingFull)], std::uint64_t{2});
    CHECK_EQ(q.Totals().fallbacks[static_cast<std::size_t>(OcclusionFallback::Tainted)], std::uint64_t{1});
}

TEST(occlusion_superseded_bracket_keeps_its_image_busy_until_the_open_batch) {
    OcclusionQueries q(2);
    std::vector<std::byte> buffer(q.BufferBytes());
    CHECK(q.Begin(0x100, 0, 3, buffer));  // image 0
    q.NoteCountedDraw();
    CHECK(q.Begin(0x200, 0, 3, buffer));  // supersedes it: image 1; image 0 busy until batch 3
    q.NoteCountedDraw();
    CHECK_EQ(q.Totals().superseded, std::uint64_t{1});
    CHECK(q.End(0x100, 3).fallback == OcclusionFallback::NoBegin);
    CHECK(q.End(0x200, 3).fallback == OcclusionFallback::None);
    CHECK(!q.Begin(0x300, 2, 4, buffer));  // both busy until 3
    q.End(0x300, 4);
    CHECK(q.Begin(0x300, 3, 4, buffer));
    q.NoteCountedDraw();
}

TEST(occlusion_statistics_harvest_completed_results) {
    OcclusionQueries q(4);
    std::vector<std::byte> buffer(q.BufferBytes());
    CHECK(q.Begin(0x100, 0, 1, buffer));
    q.NoteCountedDraw();
    const auto first = q.End(0x100, 1);
    CHECK(q.Begin(0x200, 0, 1, buffer));
    q.NoteCountedDraw();
    const auto second = q.End(0x200, 2);
    put(buffer, first.counterOffset, OcclusionReady | 500);  // what the GPU accumulated
    q.Harvest(0, buffer);
    CHECK_EQ(q.Totals().measured, std::uint64_t{0});  // batches 1 and 2 not complete
    q.Harvest(1, buffer);
    CHECK_EQ(q.Totals().measured, std::uint64_t{1});
    CHECK_EQ(q.Totals().samples, std::uint64_t{500});
    q.Harvest(2, buffer);  // the second stayed at its preset: zero samples
    CHECK_EQ(q.Totals().measured, std::uint64_t{2});
    CHECK_EQ(q.Totals().zero, std::uint64_t{1});
    const auto w = q.TakeWindow();
    CHECK_EQ(w.begun, std::uint64_t{2});
    CHECK_EQ(w.measured, std::uint64_t{2});
    CHECK_EQ(q.TakeWindow().measured, std::uint64_t{0});
    CHECK_EQ(second.counterOffset, OcclusionCounterBytes);
}

TEST(occlusion_bracket_without_a_counted_draw_is_visible_not_zero) {
    OcclusionQueries q(2);
    std::vector<std::byte> buffer(q.BufferBytes());
    CHECK(q.Begin(0x100, 0, 1, buffer));
    const auto ended = q.End(0x100, 1);
    CHECK(ended.fallback == OcclusionFallback::Empty);
    CHECK_EQ(ended.counterOffset, std::uint64_t{0});
    CHECK_EQ(q.Totals().fallbacks[static_cast<std::size_t>(OcclusionFallback::Empty)], std::uint64_t{1});
    q.NoteCountedDraw();  // outside a bracket: ignored
    CHECK_EQ(q.Totals().countedDraws, std::uint64_t{0});
    CHECK(q.Begin(0x200, 0, 1, buffer));
    q.NoteCountedDraw();
    q.NoteCountedDraw();
    const auto counted = q.End(0x200, 1);
    CHECK(counted.fallback == OcclusionFallback::None);
    CHECK_EQ(counted.draws, std::uint64_t{2});
    // A GPU-rewritten zero is counted as a zero and as rewritten, not as samples.
    const std::uint64_t rewritten = OcclusionReady | OcclusionZeroAsVisibleSamples;
    std::memcpy(buffer.data() + counted.counterOffset, &rewritten, 8);
    q.Harvest(1, buffer);
    CHECK_EQ(q.Totals().zero, std::uint64_t{1});
    CHECK_EQ(q.Totals().zeroAsVisible, std::uint64_t{1});
    CHECK_EQ(q.Totals().samples, std::uint64_t{0});
}

TEST(occlusion_counters_stay_below_metals_visibility_offset_limit) {
    // GX-OCCLUSION-OFFSET: Metal wraps visibility offsets at 256 KiB; the ring is clamped so every counter lies below it.
    OcclusionQueries q(1u << 20u);
    CHECK_EQ(q.BufferBytes(), OcclusionVisibilityOffsetLimit);
    std::vector<std::byte> buffer(q.BufferBytes());
    std::uint64_t highest = 0;
    for (std::uint32_t i = 0; i < OcclusionMaxCounters + 3; ++i) {
        CHECK(q.Begin(0x1000 + 0x100ull * i, i, i + 1, buffer));  // every earlier batch complete
        q.NoteCountedDraw();
        highest = std::max(highest, *q.CountingOffset());
        q.End(0x1000 + 0x100ull * i, i + 1);
    }
    CHECK(highest + OcclusionCounterBytes <= OcclusionVisibilityOffsetLimit);
    CHECK_EQ(highest, OcclusionVisibilityOffsetLimit - OcclusionCounterBytes);
}
