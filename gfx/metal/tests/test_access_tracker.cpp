// SPDX-License-Identifier: GPL-2.0-only
#include "AccessTracker.hpp"
#include "TestMain.hpp"
#include <random>
#include <vector>

using namespace AgcDriver::Metal;

TEST(access_tracker_newest_writer_and_reader) {
    AccessTracker t;
    t.Note(3, 0x1000, 0x2000, true);
    t.Note(4, 0x1800, 0x1900, false);
    t.Note(5, 0x3000, 0x3100, true);
    CHECK_EQ(*t.NewestAccess(0x1f00, 0x1f04, false), 3ull);
    CHECK_EQ(*t.NewestAccess(0x1880, 0x1884, true), 4ull);
    CHECK_EQ(*t.NewestAccess(0x1880, 0x1884, false), 3ull);
    CHECK(!t.NewestAccess(0x2000, 0x3000, true).has_value());  // half-open ranges: touching is not overlapping
    CHECK(t.BatchWrites(5, 0x30ff, 0x3100));
    CHECK(!t.BatchWrites(4, 0x1800, 0x1900));
    t.Retire(3);
    CHECK(!t.NewestAccess(0x1f00, 0x1f04, false).has_value());
    CHECK_EQ(*t.NewestAccess(0x1880, 0x1884, true), 4ull);
    t.Retire(5);
    CHECK_EQ(t.Ranges(), std::size_t(0));
    CHECK_THROWS(t.Note(6, 5, 5, true));
    t.Note(7, 0, 1, true);
    CHECK_THROWS(t.Note(6, 0, 1, true));
}

TEST(access_tracker_merging_matches_a_byte_model) {
    std::mt19937_64 rng(42);
    for (int round = 0; round < 50; ++round) {
        AccessTracker t;
        std::vector<int> model(512, 0);  // newest serial writing each byte, 0 none
        std::uint64_t serial = 1;
        for (int i = 0; i < 200; ++i) {
            if (rng() % 8 == 0) ++serial;
            const auto b = rng() % 500;
            const auto e = b + 1 + rng() % 12;
            t.Note(serial, b, e, true);
            for (auto x = b; x < e; ++x) model[x] = static_cast<int>(serial);
        }
        for (int q = 0; q < 300; ++q) {
            const auto b = rng() % 510;
            const auto e = b + 1 + rng() % 2;
            int want = 0;
            for (auto x = b; x < e && x < model.size(); ++x) want = std::max(want, model[x]);
            const auto got = t.NewestAccess(b, e, false);
            CHECK_EQ(got ? static_cast<int>(*got) : 0, want);
        }
    }
}
