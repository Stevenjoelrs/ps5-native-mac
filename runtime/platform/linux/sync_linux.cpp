// Linux implementation of the wait-on-address primitives and UnfairLock (test host).
#include <atomic>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <mutex>

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "platform/sync.hpp"
#include "platform/time.hpp"

namespace rt::platform {

namespace {

long Futex(const void* address, int op, std::uint32_t value, const timespec* timeout, std::uint32_t value3) {
    return ::syscall(SYS_futex, address, op, value, timeout, nullptr, value3);
}

timespec ToTimespec(std::uint64_t ns) {
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(ns % 1000000000ull);
    return ts;
}

std::uint32_t Load32(const std::uint32_t* a) {
    return __atomic_load_n(a, __ATOMIC_SEQ_CST);
}
std::uint64_t Load64(const std::uint64_t* a) {
    return __atomic_load_n(a, __ATOMIC_SEQ_CST);
}

// ---- 64-bit waits: parking lot ----------------------------------------------------------------------
// Linux futex compares only 32 bits. A waiter registers itself under the bucket lock after checking
// the full 64-bit value; a waker takes the same lock, so a value change followed by Wake can never
// slip between the check and the sleep.

struct Waiter {
    const void* address;
    bool notified = false;
    std::condition_variable cv;
    Waiter* next = nullptr;
};

struct Bucket {
    std::mutex lock;
    Waiter* head = nullptr;
};

constexpr std::size_t kBuckets = 256;
constexpr std::uint64_t kMaxRelativeWaitNs = 1ull << 62;
Bucket g_buckets[kBuckets];

Bucket& BucketFor(const void* address) {
    auto v = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(address));
    v = (v >> 3) * 0x9E3779B97F4A7C15ull;
    return g_buckets[v >> 56];
}

void Unlink(Bucket& b, Waiter* w) {
    for (Waiter** p = &b.head; *p != nullptr; p = &(*p)->next) {
        if (*p == w) {
            *p = w->next;
            return;
        }
    }
}

}  // namespace

WaitResult FutexWait32(const std::uint32_t* address, std::uint32_t expected, std::uint64_t deadline_ns) {
    timespec abs{};
    const timespec* timeout = nullptr;
    if (deadline_ns != kNoDeadline) {
        abs = ToTimespec(deadline_ns);  // MonotonicNanos() is CLOCK_MONOTONIC, the bitset op's clock
        timeout = &abs;
    }
    const long r = Futex(address, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, expected, timeout, FUTEX_BITSET_MATCH_ANY);
    if (r == 0) return WaitResult::Woken;
    switch (errno) {
        case EAGAIN: return WaitResult::ValueChanged;
        case ETIMEDOUT: return WaitResult::TimedOut;
        case EINTR: return WaitResult::Interrupted;
        default: return Load32(address) != expected ? WaitResult::ValueChanged : WaitResult::Woken;
    }
}

void FutexWake32(const std::uint32_t* address, std::uint32_t count) {
    const std::uint32_t n = count > static_cast<std::uint32_t>(INT_MAX) ? static_cast<std::uint32_t>(INT_MAX) : count;
    (void)Futex(address, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, n, nullptr, 0);
}

WaitResult FutexWait64(const std::uint64_t* address, std::uint64_t expected, std::uint64_t deadline_ns) {
    Bucket& b = BucketFor(address);
    std::unique_lock<std::mutex> guard(b.lock);
    if (Load64(address) != expected) return WaitResult::ValueChanged;
    Waiter self;
    self.address = address;
    self.next = b.head;
    b.head = &self;
    WaitResult result = WaitResult::Woken;
    // A deadline more than ~146 years away is "forever": (deadline - now) would not fit the signed
    // std::chrono duration, wait_for would return at once, and the waiter would spin holding the
    // bucket lock so tightly that the waker could never take it (livelock; review R-0).
    if (deadline_ns != kNoDeadline) {
        const std::uint64_t now = MonotonicNanos();
        if (deadline_ns > now && deadline_ns - now > kMaxRelativeWaitNs) deadline_ns = kNoDeadline;
    }
    while (!self.notified) {
        if (deadline_ns == kNoDeadline) {
            self.cv.wait(guard);
            continue;
        }
        const std::uint64_t now = MonotonicNanos();
        if (now >= deadline_ns) {
            result = WaitResult::TimedOut;
            break;
        }
        // steady_clock is CLOCK_MONOTONIC on Linux, the same clock as MonotonicNanos().
        self.cv.wait_for(guard, std::chrono::nanoseconds(deadline_ns - now));
    }
    if (!self.notified) Unlink(b, &self);
    return self.notified ? WaitResult::Woken : result;
}

void FutexWake64(const std::uint64_t* address, std::uint32_t count) {
    Bucket& b = BucketFor(address);
    std::lock_guard<std::mutex> guard(b.lock);
    for (Waiter** p = &b.head; *p != nullptr && count != 0;) {
        Waiter* w = *p;
        if (w->address != address) {
            p = &w->next;
            continue;
        }
        *p = w->next;  // unlink before notifying: the waiter's frame may vanish once it runs
        w->notified = true;
        w->cv.notify_one();
        if (count != kWakeAll) --count;
    }
}

// ---- UnfairLock: futex three-state lock -------------------------------------------------------------

void UnfairLock::Lock() {
    std::uint32_t c = 0;
    if (__atomic_compare_exchange_n(&word_, &c, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(&word_, 2u, __ATOMIC_ACQUIRE);
    while (c != 0) {
        (void)FutexWait32(&word_, 2);
        c = __atomic_exchange_n(&word_, 2u, __ATOMIC_ACQUIRE);
    }
}

bool UnfairLock::TryLock() {
    std::uint32_t c = 0;
    return __atomic_compare_exchange_n(&word_, &c, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void UnfairLock::Unlock() {
    if (__atomic_fetch_sub(&word_, 1u, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(&word_, 0u, __ATOMIC_RELEASE);
        FutexWake32(&word_, 1);
    }
}

void UnfairLock::AssertOwned() {}

}  // namespace rt::platform
