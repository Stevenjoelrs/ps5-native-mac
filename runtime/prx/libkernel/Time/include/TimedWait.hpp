// Ported from AnyPS5 core/libs/prx/libkernel/Time/include/TimedWait.hpp (GPL-2.0, commit 5507642).
// Port changes: Windows park/waiter declarations removed; Condition::WaitUntil waits in slices of at most
// 2^40 us and re-checks the libkernel clock on timeout, because std::condition_variable_any::wait_for(now + d) overflows its nanosecond time_point for
// the saturated "forever" deadlines DeadlineNanos() produces (UB in AnyPS5 for deadlines > 292 years).
#ifndef CORE_LIBS_PRX_LIBKERNEL_TIME_INCLUDE_TIMEDWAIT_HPP
#define CORE_LIBS_PRX_LIBKERNEL_TIME_INCLUDE_TIMEDWAIT_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace TimedWait {

bool Coarse();
void BindThreadWaitState(std::atomic<int>* state);
std::uint64_t NowNanos();
std::uint64_t DeadlineNanos(std::uint64_t microseconds);
std::uint64_t RemainingMicros(std::uint64_t deadlineNanos);
void SleepNanos(std::uint64_t nanos);
void SleepUntil(std::uint64_t deadlineNanos);

struct Waiter;

template <class TTryLock, class TTryLockFor>
bool AcquireUntil(const void* key, std::uint64_t deadlineNanos, TTryLock tryLock, TTryLockFor tryLockFor) {
    static_cast<void>(key);
    static_cast<void>(tryLock);
    return tryLockFor(RemainingMicros(deadlineNanos));
}

class Condition {
public:
    Condition() = default;
    ~Condition() = default;
    Condition(const Condition&) = delete;
    Condition& operator=(const Condition&) = delete;

    void NotifyOne();
    void NotifyAll();

    template <class TLock>
    void Wait(TLock& lock) {
        coarse.wait(lock);
    }

    template <class TLock>
    bool WaitUntil(TLock& lock, std::uint64_t deadlineNanos) {
        constexpr std::uint64_t MAX_SLICE_MICROS = 1ULL << 40;  // ~12.7 days, far below the int64 ns range
        // wait_for measures with std::chrono::steady_clock; the deadline is on NowNanos(). Re-check against
        // NowNanos() so a timeout is only reported once the libkernel clock has really passed the deadline.
        for (;;) {
            const std::uint64_t remaining = RemainingMicros(deadlineNanos);
            if (remaining == 0 && NowNanos() >= deadlineNanos) return false;
            const std::uint64_t slice = remaining == 0 ? 1 : remaining > MAX_SLICE_MICROS ? MAX_SLICE_MICROS : remaining;
            if (coarse.wait_for(lock, std::chrono::microseconds(static_cast<std::int64_t>(slice))) == std::cv_status::no_timeout)
                return true;
        }
    }

    template <class TLock, class TPredicate>
    void Wait(TLock& lock, TPredicate predicate) {
        while (!predicate()) Wait(lock);
    }

    template <class TLock, class TPredicate>
    bool WaitUntil(TLock& lock, std::uint64_t deadlineNanos, TPredicate predicate) {
        while (!predicate()) {
            if (!WaitUntil(lock, deadlineNanos)) return predicate();
        }
        return true;
    }

private:
    std::condition_variable_any coarse;
};

}  // namespace TimedWait

#endif
