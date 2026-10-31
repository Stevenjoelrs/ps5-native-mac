// Address-based waiting (futex equivalent) and the locks built on it. Used for guest
// sceKernelWaitOnAddress / APR WaitOnAddress, guest pthread mutexes/conds/semaphores (macOS has no
// pthread_mutex_timedlock, no unnamed POSIX semaphores, no pthread spinlocks).
//
// Wait-on-address contract (both widths):
//   * Wait atomically checks *address == expected and sleeps until woken, the deadline passes, or a
//     signal interrupts it. Spurious wake-ups are allowed: callers always re-check their condition.
//   * A waker must change the value and then call Wake on the same address.
//   * Deadlines are absolute MonotonicNanos() values; kNoDeadline waits forever.
//   * The address must be naturally aligned. Waiters and wakers must use the same width.
//
// Hosts: macOS __ulock_wait2/__ulock_wake (UL_COMPARE_AND_WAIT / _WAIT64); Linux futex(2) for 32-bit
// and a hashed parking lot for 64-bit (Linux futex has no 64-bit compare).
#pragma once

#include <atomic>
#include <cstdint>

#include "platform/status.hpp"

namespace rt::platform {

inline constexpr std::uint64_t kNoDeadline = ~0ull;
inline constexpr std::uint32_t kWakeAll = ~0u;

enum class WaitResult : std::uint8_t {
    Woken,         // woken by Wake (or spuriously)
    ValueChanged,  // *address != expected on entry; did not sleep
    TimedOut,
    Interrupted,
};

WaitResult FutexWait32(const std::uint32_t* address, std::uint32_t expected, std::uint64_t deadline_ns = kNoDeadline);
WaitResult FutexWait64(const std::uint64_t* address, std::uint64_t expected, std::uint64_t deadline_ns = kNoDeadline);

// Wake up to count waiters (kWakeAll: all). macOS can only wake one or all, so count > 1 wakes all
// there; callers must not depend on exact counts (spurious wake-ups are allowed anyway).
void FutexWake32(const std::uint32_t* address, std::uint32_t count);
void FutexWake64(const std::uint64_t* address, std::uint32_t count);

// Short critical sections in the runtime itself. macOS: os_unfair_lock (priority-inheriting).
// Linux: futex-based. Not recursive; unlocking from another thread is undefined (macOS aborts).
class UnfairLock {
public:
    UnfairLock() = default;
    UnfairLock(const UnfairLock&) = delete;
    UnfairLock& operator=(const UnfairLock&) = delete;
    void Lock();
    bool TryLock();
    void Unlock();
    // Debug check: aborts if the calling thread does not own the lock (macOS) / no-op on Linux.
    void AssertOwned();

private:
    alignas(4) std::uint32_t word_ = 0;  // os_unfair_lock is a 32-bit word, 0 = unlocked
};

// Mutex with timed acquisition (guest pthread_mutex_timedlock / sceKernelLockMutex with timeout).
// Portable implementation on FutexWait32 (Drepper's three-state mutex).
class FutexMutex {
public:
    FutexMutex() = default;
    FutexMutex(const FutexMutex&) = delete;
    FutexMutex& operator=(const FutexMutex&) = delete;
    void Lock();
    bool TryLock();
    // false on timeout. Never returns early on signals.
    bool TryLockUntil(std::uint64_t deadline_ns);
    void Unlock();

private:
    std::atomic<std::uint32_t> state_{0};  // 0 unlocked, 1 locked, 2 locked with waiters
};

// Counting semaphore (replaces sem_init/sem_timedwait, which macOS does not support).
class Semaphore {
public:
    explicit Semaphore(std::uint32_t initial = 0) : count_(initial) {}
    Semaphore(const Semaphore&) = delete;
    Semaphore& operator=(const Semaphore&) = delete;
    // Adds n. Returns false and changes nothing if the count would exceed UINT32_MAX.
    [[nodiscard]] bool Post(std::uint32_t n = 1);
    void Wait();
    bool TryWait();
    bool WaitUntil(std::uint64_t deadline_ns);  // false on timeout
    std::uint32_t Value() const { return count_.load(std::memory_order_relaxed); }

private:
    std::atomic<std::uint32_t> count_;
    std::atomic<std::uint32_t> waiters_{0};
};

}  // namespace rt::platform
