// Ported from AnyPS5 core/libs/prx/libkernel/Time/TimedWait.cpp (GPL-2.0, commit 5507642).
// Native macOS arm64 port: Windows waiter/park machinery removed (AnyPS5 uses it only on Windows; the POSIX
// path is the "coarse" std::condition_variable_any one, kept here). The clock and sleeps come from
// runtime/platform (mach_absolute_time / mach_wait_until on macOS, CLOCK_MONOTONIC on the Linux test host),
// so every guest-visible monotonic clock in libkernel shares one time base.
#include "prx/libkernel/Time/include/TimedWait.hpp"

#include <limits>

#include "platform/time.hpp"

namespace TimedWait {

namespace {

struct ThreadWaitState {
    std::atomic<int> own{0};
    std::atomic<int>* bound = &own;
};
ThreadWaitState& WaitState() {
    static thread_local ThreadWaitState state;
    return state;
}

}  // namespace

void Condition::NotifyOne() {
    coarse.notify_one();
}

void Condition::NotifyAll() {
    coarse.notify_all();
}

void BindThreadWaitState(std::atomic<int>* state) {
    auto& local = WaitState();
    local.bound = state != nullptr ? state : &local.own;
}

bool Coarse() {
    return true;
}

std::uint64_t NowNanos() {
    return rt::platform::MonotonicNanos();
}

std::uint64_t DeadlineNanos(std::uint64_t microseconds) {
    const std::uint64_t now = NowNanos();
    if (microseconds > (std::numeric_limits<std::uint64_t>::max() - now) / 1000ULL) return std::numeric_limits<std::uint64_t>::max();
    return now + microseconds * 1000ULL;
}

std::uint64_t RemainingMicros(std::uint64_t deadlineNanos) {
    const std::uint64_t now = NowNanos();
    return deadlineNanos > now ? (deadlineNanos - now) / 1000ULL : 0;
}

void SleepUntil(std::uint64_t deadlineNanos) {
    const std::uint64_t now = NowNanos();
    if (deadlineNanos > now) SleepNanos(deadlineNanos - now);
}

void SleepNanos(std::uint64_t nanos) {
    if (nanos == 0) return;
    rt::platform::SleepNanos(nanos);  // restarts after signals, saturates huge requests
}

}  // namespace TimedWait
