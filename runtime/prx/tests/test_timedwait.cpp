// libkernel Time/TimedWait (port of AnyPS5 TimedWait.cpp).
#include <atomic>
#include <limits>
#include <mutex>
#include <thread>

#include "minitest.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"

TEST(timedwait_deadline_saturates) {
    CHECK(TimedWait::DeadlineNanos(std::numeric_limits<std::uint64_t>::max()) == std::numeric_limits<std::uint64_t>::max());
    const std::uint64_t now = TimedWait::NowNanos();
    const std::uint64_t d = TimedWait::DeadlineNanos(1000);
    CHECK(d >= now + 1000000ULL);
    CHECK(TimedWait::RemainingMicros(now) == 0);
}

TEST(timedwait_condition_times_out_after_deadline) {
    TimedWait::Condition cv;
    std::mutex m;
    std::unique_lock lock(m);
    const std::uint64_t deadline = TimedWait::DeadlineNanos(3000);
    CHECK(!cv.WaitUntil(lock, deadline));
    CHECK(TimedWait::NowNanos() >= deadline);  // never reports a timeout early on the libkernel clock
}

TEST(timedwait_condition_forever_deadline_is_woken) {
    // DeadlineNanos(huge) saturates to UINT64_MAX; AnyPS5 fed that to wait_for (int64 ns overflow, UB).
    TimedWait::Condition cv;
    std::mutex m;
    bool flag = false;
    std::thread t([&] {
        TimedWait::SleepNanos(2000000);
        std::lock_guard g(m);
        flag = true;
        cv.NotifyAll();
    });
    std::unique_lock lock(m);
    CHECK(cv.WaitUntil(lock, std::numeric_limits<std::uint64_t>::max(), [&] { return flag; }));
    lock.unlock();
    t.join();
}

TEST(timedwait_sleep_is_at_least_requested) {
    const std::uint64_t start = TimedWait::NowNanos();
    TimedWait::SleepNanos(2000000);
    CHECK(TimedWait::NowNanos() - start >= 2000000);
    TimedWait::SleepUntil(start);  // in the past: returns at once
}
