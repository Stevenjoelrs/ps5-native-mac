#include "minitest.hpp"

#include <cstdint>

struct RtcDateTime { std::uint16_t year, month, day, hour, minute, second; std::uint32_t microsecond; };
struct RtcTick { std::uint64_t tick; };
extern "C" int RtcIsLeapYear_nid_postfix(int);
extern "C" int RtcGetDayOfWeek_nid_postfix(int, int, int);
extern "C" int RtcGetTickResolution_nid_postfix();
extern "C" int RtcGetCurrentTick_nid_postfix(RtcTick*);
extern "C" int RtcSetTick_nid_postfix(RtcDateTime*, const RtcTick*);
extern "C" int RtcGetTick_nid_postfix(const RtcDateTime*, RtcTick*);

TEST(rtc_calendar_and_ticks) {
    CHECK(RtcIsLeapYear_nid_postfix(2024) == 1);
    CHECK(RtcIsLeapYear_nid_postfix(2023) == 0);
    CHECK(RtcGetDayOfWeek_nid_postfix(2024, 2, 29) == 4);
    CHECK(RtcGetTickResolution_nid_postfix() == 1000000);
    RtcTick now{};
    CHECK(RtcGetCurrentTick_nid_postfix(&now) == 0);
    RtcDateTime time{};
    CHECK(RtcSetTick_nid_postfix(&time, &now) == 0);
    RtcTick roundtrip{};
    CHECK(RtcGetTick_nid_postfix(&time, &roundtrip) == 0);
    CHECK(roundtrip.tick / 1000000 == now.tick / 1000000);
}
