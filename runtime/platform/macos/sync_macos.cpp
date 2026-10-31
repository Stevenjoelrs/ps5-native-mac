// macOS implementation of the wait-on-address primitives and UnfairLock.
//
// Futex equivalent: __ulock_wait2 / __ulock_wake (xnu sys_ulock_wait2/sys_ulock_wake), the same
// primitive libc++ uses for std::atomic::wait on Apple platforms. It compares 32-bit
// (UL_COMPARE_AND_WAIT) or 64-bit (UL_COMPARE_AND_WAIT64) values natively and takes a relative
// timeout in nanoseconds (0 = forever). The public wrapper os_sync_wait_on_address (macOS 14.4+) has
// the same semantics; switching to it is a one-file change if distribution rules ever require public
// API only.
//
// Waits are keyed by virtual address in this process (private ulock), so two aliased views of the same
// direct-memory page are different wait addresses — the same as PS5 sceKernelWaitOnAddress keyed by VA.
#include <cerrno>
#include <cstdint>

#include <os/lock.h>

#include "platform/sync.hpp"
#include "platform/time.hpp"
#include "mach_decls.hpp"

namespace rt::platform {

namespace {

static_assert(sizeof(os_unfair_lock) == sizeof(std::uint32_t));

constexpr std::uint64_t kMaxRelativeWaitNs = 1ull << 62;

template <class T>
WaitResult UlockWait(std::uint32_t op, const T* address, T expected, std::uint64_t deadline_ns) {
    if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != expected) return WaitResult::ValueChanged;
    std::uint64_t timeout = 0;  // 0 = no timeout
    if (deadline_ns != kNoDeadline) {
        const std::uint64_t now = MonotonicNanos();
        if (now >= deadline_ns) return WaitResult::TimedOut;
        timeout = deadline_ns - now;  // >= 1, so never the "infinite" encoding
        // More than ~146 years away is "forever". xnu turns the timeout into an absolute deadline by
        // adding mach_absolute_time(); keep far-future values from wrapping into an immediate
        // ETIMEDOUT, which would make every caller's retry loop spin (review R-0).
        if (timeout > kMaxRelativeWaitNs) timeout = 0;
    }
    const int r = __ulock_wait2(op | mac::kUlfNoErrno, const_cast<T*>(address), static_cast<std::uint64_t>(expected),
                                timeout, 0);
    if (r >= 0) return WaitResult::Woken;  // also returned when the value differed at sleep time
    switch (-r) {
        case ETIMEDOUT: return WaitResult::TimedOut;
        case EINTR: return WaitResult::Interrupted;
        case EFAULT:
        default:
            // EFAULT: the page is not readable; the caller passed a bad guest address. Report it as a
            // changed value so the caller's re-check (which will fault loudly) runs.
            return WaitResult::ValueChanged;
    }
}

template <class T>
void UlockWake(std::uint32_t op, const T* address, std::uint32_t count) {
    const std::uint32_t flags = op | mac::kUlfNoErrno | (count > 1 ? mac::kUlfWakeAll : 0u);
    // -ENOENT (no waiters) is not an error for us.
    (void)__ulock_wake(flags, const_cast<T*>(address), 0);
}

os_unfair_lock_t AsLock(std::uint32_t* word) { return reinterpret_cast<os_unfair_lock_t>(word); }

}  // namespace

WaitResult FutexWait32(const std::uint32_t* address, std::uint32_t expected, std::uint64_t deadline_ns) {
    return UlockWait(mac::kUlCompareAndWait, address, expected, deadline_ns);
}

WaitResult FutexWait64(const std::uint64_t* address, std::uint64_t expected, std::uint64_t deadline_ns) {
    return UlockWait(mac::kUlCompareAndWait64, address, expected, deadline_ns);
}

void FutexWake32(const std::uint32_t* address, std::uint32_t count) {
    if (count == 0) return;
    UlockWake(mac::kUlCompareAndWait, address, count);
}

void FutexWake64(const std::uint64_t* address, std::uint32_t count) {
    if (count == 0) return;
    UlockWake(mac::kUlCompareAndWait64, address, count);
}

void UnfairLock::Lock() { os_unfair_lock_lock(AsLock(&word_)); }
bool UnfairLock::TryLock() { return os_unfair_lock_trylock(AsLock(&word_)); }
void UnfairLock::Unlock() { os_unfair_lock_unlock(AsLock(&word_)); }
void UnfairLock::AssertOwned() { os_unfair_lock_assert_owner(AsLock(&word_)); }

}  // namespace rt::platform
