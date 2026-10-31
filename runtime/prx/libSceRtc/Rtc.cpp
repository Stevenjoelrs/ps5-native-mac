#include "prx/libc/include/General.hpp"

#include <chrono>
#include <cstdint>
#include <ctime>

namespace {
constexpr int kInvalidPointer = -2135621630;
constexpr int kInvalidYear = -2135621624;
constexpr int kInvalidMonth = -2135621623;
constexpr int kInvalidDay = -2135621622;
constexpr std::uint64_t kUnixEpochTicks = 0xdcbffeff2bc000ull;

struct RtcDateTime {
    std::uint16_t year, month, day, hour, minute, second;
    std::uint32_t microsecond;
};
struct RtcTick { std::uint64_t tick; };
static_assert(sizeof(RtcDateTime) == 16);
static_assert(sizeof(RtcTick) == 8);

bool Leap(int year) { return year > 0 && year <= 9999 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0); }
int DaysInMonth(int year, int month) {
    if (year <= 0 || year > 9999) return kInvalidYear;
    if (month < 1 || month > 12) return kInvalidMonth;
    static constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return days[month - 1] + (month == 2 && Leap(year) ? 1 : 0);
}
bool Valid(const RtcDateTime& t) {
    const int days = DaysInMonth(t.year, t.month);
    return days > 0 && t.day >= 1 && t.day <= days && t.hour < 24 && t.minute < 60 && t.second < 60 && t.microsecond < 1000000;
}
}  // namespace

extern "C" {

int APS5_VABI RtcSetTick_nid_postfix(RtcDateTime* time, const RtcTick* tick);

int APS5_VABI RtcIsLeapYear_nid_postfix(int year) { return year > 0 && year <= 9999 ? (Leap(year) ? 1 : 0) : kInvalidYear; }
int APS5_VABI RtcGetDayOfWeek_nid_postfix(int year, int month, int day) {
    const int days = DaysInMonth(year, month);
    if (days < 0) return days;
    if (day < 1 || day > days) return kInvalidDay;
    std::tm tm{}; tm.tm_year = year - 1900; tm.tm_mon = month - 1; tm.tm_mday = day;
    std::mktime(&tm);
    return tm.tm_wday;
}
int APS5_VABI RtcGetTickResolution_nid_postfix() { return 1000000; }
int APS5_VABI RtcGetCurrentTick_nid_postfix(RtcTick* tick) {
    if (!tick) return kInvalidPointer;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    tick->tick = kUnixEpochTicks + static_cast<std::uint64_t>(us);
    return 0;
}
int APS5_VABI RtcGetCurrentClockLocalTime_nid_postfix(RtcDateTime* time) {
    if (!time) return kInvalidPointer;
    RtcTick tick{};
    if (RtcGetCurrentTick_nid_postfix(&tick) != 0) return kInvalidPointer;
    return RtcSetTick_nid_postfix(time, &tick);
}
int APS5_VABI RtcSetTick_nid_postfix(RtcDateTime* time, const RtcTick* tick) {
    if (!time || !tick || tick->tick < kUnixEpochTicks) return kInvalidPointer;
    const auto us = tick->tick - kUnixEpochTicks;
    const std::time_t seconds = static_cast<std::time_t>(us / 1000000);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &seconds);
#else
    gmtime_r(&seconds, &tm);
#endif
    time->year = static_cast<std::uint16_t>(tm.tm_year + 1900);
    time->month = static_cast<std::uint16_t>(tm.tm_mon + 1);
    time->day = static_cast<std::uint16_t>(tm.tm_mday);
    time->hour = static_cast<std::uint16_t>(tm.tm_hour);
    time->minute = static_cast<std::uint16_t>(tm.tm_min);
    time->second = static_cast<std::uint16_t>(tm.tm_sec);
    time->microsecond = static_cast<std::uint32_t>(us % 1000000);
    return 0;
}
int APS5_VABI RtcGetTick_nid_postfix(const RtcDateTime* time, RtcTick* tick) {
    if (!time || !tick) return kInvalidPointer;
    if (!Valid(*time)) return kInvalidDay;
    std::tm tm{}; tm.tm_year = time->year - 1900; tm.tm_mon = time->month - 1; tm.tm_mday = time->day;
    tm.tm_hour = time->hour; tm.tm_min = time->minute; tm.tm_sec = time->second;
#if defined(_WIN32)
    const std::time_t seconds = _mkgmtime(&tm);
#else
    const std::time_t seconds = timegm(&tm);
#endif
    if (seconds < 0) return kInvalidDay;
    tick->tick = kUnixEpochTicks + static_cast<std::uint64_t>(seconds) * 1000000ull + time->microsecond;
    return 0;
}
}  // extern "C"

APS5_EXPORT("ZPD1YOKI+Kw", RtcGetCurrentClockLocalTime_nid_postfix);
APS5_EXPORT("18B2NS1y9UU", RtcGetCurrentTick_nid_postfix);
APS5_EXPORT("ueega6v3GUw", RtcSetTick_nid_postfix);
APS5_EXPORT("jMNwqYr4R-k", RtcGetTickResolution_nid_postfix);
APS5_EXPORT("Ug8pCwQvh0c", RtcIsLeapYear_nid_postfix);
APS5_EXPORT("CyIK-i4XdgQ", RtcGetDayOfWeek_nid_postfix);
APS5_EXPORT("8w-H19ip48I", RtcGetTick_nid_postfix);
