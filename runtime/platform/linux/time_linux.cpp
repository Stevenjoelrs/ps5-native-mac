// Linux implementation of platform/time.hpp (test host).
#include <cerrno>
#include <cstdint>
#include <ctime>

#include "platform/time.hpp"

namespace rt::platform {

namespace {

std::uint64_t Read(clockid_t id) {
    timespec ts{};
    clock_gettime(id, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

}  // namespace

std::uint64_t MonotonicNanos() { return Read(CLOCK_MONOTONIC); }
std::uint64_t RealtimeNanos() { return Read(CLOCK_REALTIME); }
std::uint64_t ThreadCpuNanos() { return Read(CLOCK_THREAD_CPUTIME_ID); }

#if defined(__aarch64__)
std::uint64_t ReadCycleCounter() {
    std::uint64_t v;
    // isb: do not let the read be speculated ahead of earlier instructions (same as rdtscp intent).
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
}

std::uint64_t CycleCounterFrequency() {
    std::uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}
#else
// Other Linux hosts (only used to build the tests elsewhere): nanosecond counter.
std::uint64_t ReadCycleCounter() { return MonotonicNanos(); }
std::uint64_t CycleCounterFrequency() { return 1000000000ull; }
#endif

void SleepNanos(std::uint64_t ns) {
    const std::uint64_t now = MonotonicNanos();
    const std::uint64_t deadline = ns > ~0ull - now ? ~0ull : now + ns;  // saturate, never wrap
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(deadline / 1000000000ull);
    ts.tv_nsec = static_cast<long>(deadline % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

}  // namespace rt::platform
