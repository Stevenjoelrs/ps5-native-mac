// SPDX-License-Identifier: GPL-2.0-only
#include "PresentPacing.hpp"
#include "TestMain.hpp"

using namespace AgcDriver::Metal;

TEST(present_flip_inflight_parsing) {
    CHECK_EQ(ParseFlipInFlight(nullptr, nullptr), std::size_t(1));
    CHECK_EQ(ParseFlipInFlight("2", nullptr), std::size_t(2));
    CHECK_EQ(ParseFlipInFlight("2", "1"), std::size_t(0));
    CHECK_EQ(ParseFlipInFlight("0", "0"), std::size_t(0));
    CHECK_THROWS(ParseFlipInFlight("3", nullptr));
    CHECK_THROWS(ParseFlipInFlight("x", nullptr));
    CHECK_EQ(DrawableCountFor(0), std::size_t(2));
    CHECK_EQ(DrawableCountFor(1), std::size_t(2));
    CHECK_EQ(DrawableCountFor(2), std::size_t(3));
}

TEST(present_slots_retire_and_wait_targets) {
    PresentSlots slots(1);
    CHECK(!slots.WaitTarget(0).has_value());
    slots.Submitted(10);
    CHECK(slots.CanRecord());
    slots.Submitted(14);
    CHECK(!slots.CanRecord());
    CHECK_THROWS(slots.Submitted(15));
    CHECK_EQ(*slots.WaitTarget(1), 10ull);  // keep one in flight: wait for the oldest
    CHECK_EQ(*slots.WaitTarget(0), 14ull);  // FinishPresent: wait for all
    CHECK(!slots.WaitTarget(2).has_value());
    CHECK_EQ(slots.Retire(12), std::size_t(1));
    CHECK_EQ(slots.Busy(), std::size_t(1));
    CHECK_EQ(slots.Retire(20), std::size_t(1));
    CHECK_EQ(slots.Busy(), std::size_t(0));
}
