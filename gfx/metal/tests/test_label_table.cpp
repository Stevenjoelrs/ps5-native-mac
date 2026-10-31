// SPDX-License-Identifier: GPL-2.0-only
#include "LabelTable.hpp"
#include "TestMain.hpp"
#include <cstring>
#include <vector>

using namespace AgcDriver::Metal;

namespace {
std::vector<std::byte> U32(std::uint32_t v) {
    std::vector<std::byte> b(4);
    std::memcpy(b.data(), &v, 4);
    return b;
}
std::vector<std::byte> U64(std::uint64_t v) {
    std::vector<std::byte> b(8);
    std::memcpy(b.data(), &v, 8);
    return b;
}
}

TEST(labels_lookup_newer_than_wait) {
    LabelTable t;
    t.NoteLabel(0x1000, U64(0x1122334455667788ull), 10, 0, 1);
    // Wait submitted at stamp 5, label recorded at 10: the value is the one memory will hold.
    auto hit = t.Lookup(0x1000, 8, 5, 0);
    CHECK(hit.has_value());
    CHECK_EQ(hit->value, 0x1122334455667788ull);
    CHECK_EQ(hit->stamp, 10ull);
    CHECK(!hit->late);
    hit = t.Lookup(0x1004, 4, 5, 0);
    CHECK_EQ(hit->value, 0x11223344ull);
    CHECK(!t.Lookup(0x1002, 4, 5, 0));  // unaligned
    CHECK(!t.Lookup(0x1000, 2, 5, 0));  // size
    CHECK(!t.Lookup(0x2000, 4, 5, 0));  // absent
    CHECK(t.PendingLabelIn(0x0f00, 0x104));
    CHECK(!t.PendingLabelIn(0x2000, 0x100));
}

TEST(labels_late_rule) {
    LabelTable strict(false);
    strict.NoteLabel(0x1000, U32(7), 3, 0, 1);
    LabelRefusal why;
    CHECK(!strict.Lookup(0x1000, 4, 5, 0, &why));
    CHECK(why == LabelRefusal::TrustOff);

    LabelTable late(true);
    late.NoteLabel(0x1000, U32(7), 3, 0, 1);
    CHECK(!late.Lookup(0x1000, 4, 5, 0, &why));
    CHECK(why == LabelRefusal::Unclosed);
    const auto group = LabelTable::GroupDwords(0x1000, 4, 3);
    late.CloseLabelGroup(group, 42);
    auto hit = late.Lookup(0x1000, 4, 5, 0, &why);
    CHECK(hit && hit->late && hit->generation == 42 && hit->value == 7);
    late.NoteWrite(0x1002, 1);  // a recorded non-label GPU write touching the dword
    CHECK(!late.Lookup(0x1000, 4, 5, 0, &why));
    CHECK(why == LabelRefusal::Overwritten);
    // A batch submitted before the close leaves its entries unclosed.
    late.NoteLabel(0x3000, U32(9), 4, 0, 2);
    late.MarkSubmitted(2);
    late.CloseLabelGroup(LabelTable::GroupDwords(0x3000, 4, 4), 43);
    CHECK(!late.Lookup(0x3000, 4, 5, 0, &why));
    CHECK(why == LabelRefusal::Unclosed);
    // Completion labels report BehindCompletion instead.
    late.NoteCompletionLabel(0x4000, U32(1), 2, 0, 3);
    CHECK(!late.Lookup(0x4000, 4, 5, 0, &why));
    CHECK(why == LabelRefusal::BehindCompletion);
}

TEST(labels_queued_only_for_own_queue_and_retire) {
    LabelTable t(true);
    t.NoteQueuedLabel(0x5000, U32(11), 20, 3);
    CHECK(t.Lookup(0x5000, 4, 10, 3).has_value());
    CHECK(!t.Lookup(0x5000, 4, 10, 4).has_value());
    LabelRefusal why;
    CHECK(!t.Lookup(0x5000, 4, 25, 3, &why));
    CHECK(why == LabelRefusal::Queued);
    t.ForgetQueuedLabels(3);
    CHECK(!t.Lookup(0x5000, 4, 10, 3));
    t.NoteLabel(0x6000, U32(1), 30, 0, 9);
    t.NoteLabel(0x6004, U32(2), 31, 0, 10);
    t.RetireBatch(9);
    CHECK(!t.Lookup(0x6000, 4, 0, 0));
    CHECK(t.Lookup(0x6004, 4, 0, 0));
    // Wide labels are not tabled and drop older entries in their range.
    std::vector<std::byte> wide(128, std::byte{0});
    t.NoteLabel(0x6000, wide, 40, 0, 11);
    CHECK(!t.Lookup(0x6004, 4, 0, 0));
}

TEST(labels_write_decision_codes_match_vulkan_device) {
    LabelWriteFacts f{true, 8, 0x1000, false, true, false, false};
    CHECK_EQ(DecideLabelWrite(f), 0);
    f.copiedWriterOverlaps = true;
    CHECK_EQ(DecideLabelWrite(f), 5);
    f.drainCompletionLabels = true;
    CHECK_EQ(DecideLabelWrite(f), 2);
    f = {true, 8, 0x1000, false, false, false, false};
    CHECK_EQ(DecideLabelWrite(f), 3);
    f = {true, 8, 0x1000, true, true, false, false};
    CHECK_EQ(DecideLabelWrite(f), 1);
    f = {true, 6, 0x1000, false, true, false, false};
    CHECK_EQ(DecideLabelWrite(f), 4);
    f = {true, 8, 0x1002, false, true, false, false};
    CHECK_EQ(DecideLabelWrite(f), 4);
    f = {false, 8, 0x1000, false, true, false, false};
    CHECK_EQ(DecideLabelWrite(f), 4);
    f = {true, 65540, 0x1000, false, true, false, false};
    CHECK_EQ(DecideLabelWrite(f), 4);
}
