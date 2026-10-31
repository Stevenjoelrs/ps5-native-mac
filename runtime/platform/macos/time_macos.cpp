// macOS implementation of platform/time.hpp.
//
// MonotonicNanos uses CLOCK_UPTIME_RAW (== mach_absolute_time converted to ns), the same time base
// as ReadCycleCounter and as the ulock timeouts, so deadlines and TSC readings agree. On Apple Silicon
// mach_absolute_time ticks at 24 MHz (timebase 125/3).
#include <cerrno>
#include <cstdint>
#include <ctime>

#include <mach/mach_time.h>

#include "platform/time.hpp"

namespace rt::platform {

namespace {

mach_timebase_info_data_t Timebase() {
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    return tb;
}

}  // namespace

std::uint64_t MonotonicNanos() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
std::uint64_t RealtimeNanos() { return clock_gettime_nsec_np(CLOCK_REALTIME); }
std::uint64_t ThreadCpuNanos() { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

std::uint64_t ReadCycleCounter() { return mach_absolute_time(); }

std::uint64_t CycleCounterFrequency() {
    // ticks * numer / denom = ns  ->  frequency = 1e9 * denom / numer (exact: 24,000,000 on M-series).
    const mach_timebase_info_data_t tb = Timebase();
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(1000000000u) * tb.denom) / tb.numer);
}

void SleepNanos(std::uint64_t ns) {
    timespec req{};
    req.tv_sec = static_cast<time_t>(ns / 1000000000ull);
    req.tv_nsec = static_cast<long>(ns % 1000000000ull);
    timespec rem{};
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) req = rem;
}

}  // namespace rt::platform
