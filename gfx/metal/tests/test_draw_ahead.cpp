// SPDX-License-Identifier: GPL-2.0-only
// PAR-STEP2..4: the run-ahead slot ring, the draw-entry variant payload (driver/src/Driver/Draw/DrawAheadCore.hpp)
// and the device prep's identity match (core/DrawPrep.hpp). Headless, no driver.
#include "DrawAheadCore.hpp"
#include "DrawPrep.hpp"
#include "TestMain.hpp"
#include <array>
#include <cstring>
#include <thread>
#include <vector>

using namespace AgcDriver::DriverDetail::DrawAhead;
namespace Prep = AgcDriver::Metal::DrawPrep;

namespace {

std::vector<std::byte> Bytes(std::initializer_list<std::uint32_t> words) {
    std::vector<std::byte> bytes(words.size() * 4);
    std::size_t i = 0;
    for (const auto word : words) std::memcpy(bytes.data() + 4 * i++, &word, 4);
    return bytes;
}

}

TEST(DrawAheadRingServesOnlyTheCursorsSlot) {
    SlotRing<int> ring;
    ring.Publish(10, 1);
    ring.Publish(20, 2);
    ring.Publish(30, 3);
    auto taken = ring.Take(5);  // a draw the worker did not translate
    CHECK(!taken.found);
    CHECK_EQ(taken.dropped, std::size_t{0});
    CHECK_EQ(ring.Size(), std::size_t{3});
    taken = ring.Take(20);  // the CP skipped the draw at 10 (predication): dropped, never served
    CHECK(taken.found);
    CHECK_EQ(taken.slot, 2);
    CHECK_EQ(taken.dropped, std::size_t{1});
    taken = ring.Take(20);  // taken once only
    CHECK(!taken.found);
    taken = ring.Take(25);
    CHECK(!taken.found);
    CHECK_EQ(ring.Size(), std::size_t{1});
    CHECK_EQ(ring.Clear(), std::size_t{1});
    CHECK_EQ(ring.Size(), std::size_t{0});
}

TEST(DrawAheadRingConcurrentPublishAndTake) {
    SlotRing<std::size_t> ring;
    constexpr std::size_t draws = 20000;
    std::thread worker([&] {
        for (std::size_t cursor = 1; cursor <= draws; ++cursor) ring.Publish(cursor * 4, cursor);
    });
    std::size_t found = 0, dropped = 0;
    for (std::size_t cursor = 1; cursor <= draws; ++cursor) {
        auto taken = ring.Take(cursor * 4);
        dropped += taken.dropped;
        if (taken.found) {
            CHECK_EQ(taken.slot, cursor);
            ++found;
        }
    }
    worker.join();
    // Every slot is either served to its own cursor, dropped behind the CP, or still queued (published after its take).
    CHECK_EQ(found + dropped + ring.Size(), draws);
}

TEST(DrawAheadRunsAreAddressSortedDwords) {
    const auto high = Bytes({7, 8});
    const auto low = Bytes({1, 2, 3});
    const auto read = Bytes({9});
    std::vector<std::pair<std::uint64_t, std::uint64_t>> runs;
    std::vector<std::uint32_t> words;
    AppendRuns({{0x2000, high}, {0x1000, low}, {0x1800, read}}, runs, words);
    CHECK_EQ(runs.size(), std::size_t{3});
    CHECK(runs[0] == std::make_pair(std::uint64_t{0x1000}, std::uint64_t{0x100c}));
    CHECK(runs[1] == std::make_pair(std::uint64_t{0x1800}, std::uint64_t{0x1804}));
    CHECK(runs[2] == std::make_pair(std::uint64_t{0x2000}, std::uint64_t{0x2008}));
    CHECK(words == (std::vector<std::uint32_t>{1, 2, 3, 9, 7, 8}));
}

TEST(DrawAheadRunsKeepEqualAddressesInOrder) {
    // Driver::cacheDrawStages stable-sorts: a capture region and a decode read at one address keep their order.
    const auto first = Bytes({1});
    const auto second = Bytes({2});
    std::vector<std::pair<std::uint64_t, std::uint64_t>> runs;
    std::vector<std::uint32_t> words;
    AppendRuns({{0x40, first}, {0x40, second}}, runs, words);
    CHECK(words == (std::vector<std::uint32_t>{1, 2}));
    CHECK_EQ(runs.size(), std::size_t{2});
}

TEST(DrawAheadVerifyClasses) {
    CHECK(Classify(true, true) == VerifyClass::ValidatedEqual);
    CHECK(Classify(true, false) == VerifyClass::ValidatedDiffering);
    CHECK(Classify(false, true) == VerifyClass::RejectedEqual);
    CHECK(Classify(false, false) == VerifyClass::RejectedDiffering);
    CHECK_EQ(VerifyLevelValue(nullptr), 0);
    CHECK_EQ(VerifyLevelValue("0"), 0);
    CHECK_EQ(VerifyLevelValue("1"), 1);
    CHECK_EQ(VerifyLevelValue("2"), 2);
    CHECK(!FlagValue(""));
    CHECK(FlagValue("1"));
}

TEST(DrawPrepMatchesOnlyTheSameObjects) {
    int state = 0, other = 0, vs = 0, ps = 0;
    Prep::Prep prep;
    prep.graphics = &state;
    prep.indexed = true;
    prep.stages = {{0, &vs, 0}, {4, &ps, 64}};
    std::array<Prep::Stage, 2> stages{{{0, &vs, 0}, {4, &ps, 64}}};
    CHECK(Prep::Matches(prep, &state, true, AgcDriver::Metal::DrawPath::Vertex, stages));
    CHECK(!Prep::Matches(prep, &other, true, AgcDriver::Metal::DrawPath::Vertex, stages));  // a fresh CP decode
    CHECK(!Prep::Matches(prep, &state, false, AgcDriver::Metal::DrawPath::Vertex, stages));
    CHECK(!Prep::Matches(prep, &state, true, AgcDriver::Metal::DrawPath::Geometry, stages));
    stages[1].pushOffset = 0;
    CHECK(!Prep::Matches(prep, &state, true, AgcDriver::Metal::DrawPath::Vertex, stages));
    stages[1].pushOffset = 64;
    stages[1].program = &other;  // a CP-side translation of the stage
    CHECK(!Prep::Matches(prep, &state, true, AgcDriver::Metal::DrawPath::Vertex, stages));
    std::array<Prep::Stage, 3> generated{{{0, &vs, 0}, {3, &other, 0}, {4, &ps, 64}}};  // barycentric GS added
    CHECK(!Prep::Matches(prep, &state, true, AgcDriver::Metal::DrawPath::Vertex, generated));
}

TEST(DrawPrepSamePlanFieldByField) {
    AgcDriver::Metal::DrawPlan a;
    a.passes.resize(1);
    a.colorFormats[0] = 80;
    a.viewport = {0, 0, 1280, 720, 0, 1, false};
    auto b = a;
    CHECK(Prep::SamePlan(a, b));
    b.viewport.negateY = true;
    CHECK(!Prep::SamePlan(a, b));
    b = a;
    b.passes[0].blends[3].writeMask = 0;
    CHECK(!Prep::SamePlan(a, b));
    b = a;
    b.passes.resize(2);
    CHECK(!Prep::SamePlan(a, b));
    b = a;
    b.renderLayers = 2;
    CHECK(!Prep::SamePlan(a, b));
}

TEST(DrawPrepCurrentIsPerThread) {
    Prep::Prep prep;
    Prep::Current() = &prep;
    const Prep::Prep* seen = &prep;
    std::thread other([&] { seen = Prep::Current(); });
    other.join();
    CHECK(seen == nullptr);
    CHECK(Prep::Current() == &prep);
    Prep::Current() = nullptr;
    Prep::Count(&Prep::Counts::used);
    Prep::Count(&Prep::Counts::used);
    Prep::Count(&Prep::Counts::verifyMismatches);
    const auto counts = Prep::TakeCounts();
    CHECK_EQ(counts.used, std::uint64_t{2});
    CHECK_EQ(counts.verifyMismatches, std::uint64_t{1});
    CHECK_EQ(Prep::TakeCounts().used, std::uint64_t{0});
}
