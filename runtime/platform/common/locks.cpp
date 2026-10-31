// Host-independent locks built on FutexWait32/FutexWake32.
#include <atomic>
#include <cstdint>

#include "platform/sync.hpp"
#include "platform/time.hpp"

namespace rt::platform {

static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t), "futex word must be a plain u32");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

namespace {

const std::uint32_t* Word(const std::atomic<std::uint32_t>& a) {
    return reinterpret_cast<const std::uint32_t*>(&a);
}

bool DeadlinePassed(std::uint64_t deadline_ns) {
    return deadline_ns != kNoDeadline && MonotonicNanos() >= deadline_ns;
}

}  // namespace

// ---- FutexMutex: Drepper, "Futexes Are Tricky", mutex2 -------------------------------------------

bool FutexMutex::TryLock() {
    std::uint32_t expected = 0;
    return state_.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed);
}

void FutexMutex::Lock() {
    (void)TryLockUntil(kNoDeadline);
}

bool FutexMutex::TryLockUntil(std::uint64_t deadline_ns) {
    std::uint32_t c = 0;
    if (state_.compare_exchange_strong(c, 1, std::memory_order_acquire, std::memory_order_relaxed)) return true;
    // Mark contended. If it was free at that instant we own it (in state 2, which only costs an
    // extra wake on unlock).
    if (c != 2) c = state_.exchange(2, std::memory_order_acquire);
    while (c != 0) {
        if (DeadlinePassed(deadline_ns)) return false;
        (void)FutexWait32(Word(state_), 2, deadline_ns);  // any result: re-check below
        c = state_.exchange(2, std::memory_order_acquire);
    }
    return true;
}

void FutexMutex::Unlock() {
    if (state_.fetch_sub(1, std::memory_order_release) != 1) {
        state_.store(0, std::memory_order_release);
        FutexWake32(Word(state_), 1);
    }
}

// ---- Semaphore ------------------------------------------------------------------------------------

bool Semaphore::TryWait() {
    std::uint32_t c = count_.load(std::memory_order_relaxed);
    while (c != 0) {
        if (count_.compare_exchange_weak(c, c - 1, std::memory_order_acquire, std::memory_order_relaxed)) return true;
    }
    return false;
}

bool Semaphore::Post(std::uint32_t n) {
    if (n == 0) return true;
    // seq_cst pairs with the waiter's seq_cst waiters_ increment: either the waiter sees the new
    // count before sleeping (FutexWait compares it), or we see the waiter and wake it.
    // CAS, not fetch_add: the count must never wrap past UINT32_MAX.
    std::uint32_t c = count_.load(std::memory_order_relaxed);
    do {
        if (c > ~0u - n) return false;
    } while (!count_.compare_exchange_weak(c, c + n, std::memory_order_seq_cst, std::memory_order_relaxed));
    if (waiters_.load(std::memory_order_seq_cst) != 0) FutexWake32(Word(count_), n == 1 ? 1 : kWakeAll);
    return true;
}

void Semaphore::Wait() {
    (void)WaitUntil(kNoDeadline);
}

bool Semaphore::WaitUntil(std::uint64_t deadline_ns) {
    for (;;) {
        if (TryWait()) return true;
        if (DeadlinePassed(deadline_ns)) return false;
        waiters_.fetch_add(1, std::memory_order_seq_cst);
        if (count_.load(std::memory_order_seq_cst) == 0) (void)FutexWait32(Word(count_), 0, deadline_ns);
        waiters_.fetch_sub(1, std::memory_order_relaxed);
    }
}

}  // namespace rt::platform
