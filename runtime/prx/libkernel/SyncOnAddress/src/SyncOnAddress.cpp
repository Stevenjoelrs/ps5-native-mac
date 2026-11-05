// Ported from AnyPS5 core/libs/prx/libkernel/SyncOnAddress/src/SyncOnAddress.cpp (GPL-2.0, commit 5507642).
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <os/os_sync_wait_on_address.h>
#include <cstdint>
#include <limits>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"

extern "C" int* APS5_VABI __error_nid_postfix();

namespace {

constexpr int SYNC_ON_ADDRESS_OK = 0;

constexpr int UMTX_OP_RESERVED1 = 1;
constexpr int UMTX_OP_WAIT = 2;
constexpr int UMTX_OP_WAKE = 3;
constexpr int UMTX_OP_WAIT_UINT = 11;
constexpr int UMTX_OP_WAIT_UINT_PRIVATE = 15;
constexpr int UMTX_OP_WAKE_PRIVATE = 16;
constexpr int UMTX_OP_NWAKE_PRIVATE = 21;
constexpr int UMTX_OP_MAX = 27;
constexpr std::uint32_t UMTX_ABSTIME = 1;
constexpr int GUEST_CLOCK_REALTIME = 0;

constexpr int GUEST_EFAULT = 14;
constexpr int GUEST_EINVAL = 22;
constexpr int GUEST_EOPNOTSUPP = 45;
constexpr int GUEST_ETIMEDOUT = 60;

constexpr std::int64_t NANOS_PER_SECOND = 1000000000;
constexpr std::uint64_t UNBOUNDED_WAIT_NANOS = 1ULL << 62;

struct UmtxTime {
    KernelTimespec timeout;
    std::uint32_t flags;
    std::uint32_t clockId;
};

struct AddressWaiter {
    TimedWait::Condition condition;
    bool woken = false;
};

std::mutex g_waitersLock;
std::unordered_map<std::uintptr_t, std::list<AddressWaiter*>> g_waiters;
std::atomic<std::uint64_t> g_legacyWaiters{0};  // threads in the map-based wait (8/16-bit values, or futex off)

// GX-FUTEX-NATIVE: 32/64-bit waits map onto the macOS futex (os_sync_wait_on_address, the same compare-and-block on
// the guest word as FreeBSD umtx). The map-based path served every wait through ONE global mutex and signalled the
// waiter's condition variable while holding it, so each woken worker immediately blocked on that mutex again: the
// SoS main thread spent 10.7% of its time in WakeAddress (prof-walk2-20261105). 8/16-bit waits (no kernel support)
// keep the map path. APS5_FUTEX_NATIVE=0 restores the map path for every size.
bool FutexNative() {
    static const bool on = [] {
        const char* v = std::getenv("APS5_FUTEX_NATIVE");
        return v == nullptr || std::strcmp(v, "0") != 0;
    }();
    return on;
}

// True when woken (or the value already differs, or a spurious return: callers re-check, as with umtx); false on timeout.
template <class TValue>
bool FutexWait(TValue* address, TValue expected, std::optional<std::uint64_t> deadlineNanos) {
    static_assert(sizeof(TValue) == 4 || sizeof(TValue) == 8);
    for (;;) {
        int r;
        if (!deadlineNanos) {
            r = os_sync_wait_on_address(address, static_cast<std::uint64_t>(expected), sizeof(TValue), OS_SYNC_WAIT_ON_ADDRESS_NONE);
        } else {
            const std::uint64_t now = TimedWait::NowNanos();
            if (now >= *deadlineNanos) return std::atomic_ref<TValue>(*address).load() != expected;
            r = os_sync_wait_on_address_with_timeout(address, static_cast<std::uint64_t>(expected), sizeof(TValue), OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, *deadlineNanos - now);
        }
        if (r >= 0) return true;
        if (errno == ETIMEDOUT) {
            // The libkernel clock decides (TimedWait contract): retry the remainder if the kernel woke us early.
            if (TimedWait::NowNanos() < *deadlineNanos) continue;
            return false;
        }
        return true;  // EINTR (spurious) / EFAULT: report woken, the guest re-checks its word
    }
}

// Wakes up to `count` futex waiters on `key` (all for INT_MAX). The kernel keys a waiter by address AND the size it
// waited with, and a wake of the other size reports ENOENT (not EINVAL: futex-hang-20261105, a 64-bit UMTX_OP_WAIT
// never woken by a 4-byte wake), so both sizes are tried until `count` threads are woken.
// Returns the number of threads woken (0 for wake-all: its count is not reported, and wake-all wakes the map path too).
std::int32_t FutexWake(std::uintptr_t key, std::int32_t count, bool wakesAtLeastOne) {
    void* address = reinterpret_cast<void*>(key);
    if (count <= 0) {
        if (!wakesAtLeastOne) return 0;
        count = 1;
    }
    const bool all = count == std::numeric_limits<std::int32_t>::max();
    std::int32_t woken = 0;
    for (const std::size_t size : {std::size_t{8}, std::size_t{4}}) {
        if (key % size != 0) continue;
        if (all) {
            os_sync_wake_by_address_all(address, size, OS_SYNC_WAKE_BY_ADDRESS_NONE);
            continue;
        }
        while (woken < count && os_sync_wake_by_address_any(address, size, OS_SYNC_WAKE_BY_ADDRESS_NONE) == 0) ++woken;
        if (woken >= count) break;
    }
    return woken;
}

template <class TValue>
bool IsAlignedAddress(std::uintptr_t address) {
    return address != 0 && address % alignof(TValue) == 0;
}

template <class TValue>
bool WaitOnAddressUntil(TValue* address, TValue expected, std::optional<std::uint64_t> deadlineNanos, const void* caller) {
    if constexpr (sizeof(TValue) == 4 || sizeof(TValue) == 8) {
        if (FutexNative()) {
            if (std::atomic_ref<TValue>(*address).load() != expected) return true;
            const auto waitStart = std::chrono::steady_clock::now();
            const bool woken = FutexWait(address, expected, deadlineNanos);
            const auto waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart);
            KernelTraceWait_nid_postfix("addr", caller, static_cast<std::uint64_t>(waited.count()), !woken);
            return woken;
        }
    }
    const auto key = reinterpret_cast<std::uintptr_t>(address);
    std::unique_lock<std::mutex> lock(g_waitersLock);
    // Counted BEFORE the value check (Dekker with WakeAddress's fence + count load): a waker that stored the new value
    // and then saw no map-path waiter guarantees this check sees the new value.
    g_legacyWaiters.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (std::atomic_ref<TValue>(*address).load() != expected) {
        g_legacyWaiters.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }

    AddressWaiter waiter;
    auto& queue = g_waiters[key];
    const auto position = queue.insert(queue.end(), &waiter);
    const auto isWoken = [&] { return waiter.woken; };
    const auto waitStart = std::chrono::steady_clock::now();
    if (!deadlineNanos) {
        waiter.condition.Wait(lock, isWoken);
    } else {
        waiter.condition.WaitUntil(lock, *deadlineNanos, isWoken);
    }
    const auto waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart);

    const bool woken = waiter.woken;
    if (!woken) {
        queue.erase(position);
        if (queue.empty()) {
            g_waiters.erase(key);
        }
    }
    g_legacyWaiters.fetch_sub(1, std::memory_order_relaxed);
    lock.unlock();
    KernelTraceWait_nid_postfix("addr", caller, static_cast<std::uint64_t>(waited.count()), !woken);
    return woken;
}

template <class TValue>
int WaitOnAddress(TValue* address, TValue expected, const KernelUseconds* timeout, const void* caller) {
    const auto deadline = timeout == nullptr ? std::nullopt : std::optional<std::uint64_t>(TimedWait::DeadlineNanos(*timeout));
    return WaitOnAddressUntil(address, expected, deadline, caller) ? SYNC_ON_ADDRESS_OK : SCE_KERNEL_ERROR_ETIMEDOUT;
}

void WakeAddress(std::uintptr_t key, std::int32_t count, bool wakesAtLeastOne) {
    if (FutexNative()) {
        const std::int32_t woken = FutexWake(key, count, wakesAtLeastOne);
        // The map path wakes only the remainder (codex review: a 64-bit futex waiter and an 8-bit map waiter on one
        // address must not both return for a wake of one).
        if (woken > 0 && count != std::numeric_limits<std::int32_t>::max()) {
            if (count <= woken) return;
            count -= woken;
            wakesAtLeastOne = false;
        }
        // Map-path waiters (8/16-bit) are counted before they check the value; the guest stored the new value before
        // this wake, so after the fence a waiter not counted here is guaranteed to see the new value and not block.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (g_legacyWaiters.load(std::memory_order_relaxed) == 0) return;
    }
    std::lock_guard<std::mutex> lock(g_waitersLock);
    const auto entry = g_waiters.find(key);
    if (entry == g_waiters.end()) {
        return;
    }
    auto& queue = entry->second;
    for (std::int32_t woken = 0; !queue.empty() && (woken < count || (wakesAtLeastOne && woken == 0)); ++woken) {
        AddressWaiter* waiter = queue.front();
        queue.pop_front();
        waiter->woken = true;
        waiter->condition.NotifyOne();
    }
    if (queue.empty()) {
        g_waiters.erase(entry);
    }
}

std::uint64_t SaturatingNanos(std::int64_t seconds, std::int64_t nanos) {
    if (seconds < 0) {
        return 0;
    }
    if (seconds >= static_cast<std::int64_t>(UNBOUNDED_WAIT_NANOS / NANOS_PER_SECOND)) {
        return UNBOUNDED_WAIT_NANOS;
    }
    const std::int64_t total = seconds * NANOS_PER_SECOND + nanos;
    return total <= 0 ? 0 : static_cast<std::uint64_t>(total);
}

int UmtxDeadline(const void* sizeArgument, const void* timeArgument, std::optional<std::uint64_t>& deadlineNanos) {
    deadlineNanos.reset();
    if (timeArgument == nullptr) {
        return 0;
    }
    UmtxTime time{{0, 0}, 0, GUEST_CLOCK_REALTIME};
    if (reinterpret_cast<std::uintptr_t>(sizeArgument) <= sizeof(KernelTimespec)) {
        time.timeout = *static_cast<const KernelTimespec*>(timeArgument);
    } else {
        time = *static_cast<const UmtxTime*>(timeArgument);
    }
    // FreeBSD umtx_copyin_umtx_time: an invalid timeout is EINVAL whatever the size argument (0 included,
    // which selects a plain relative timespec on CLOCK_REALTIME). Port fix (review P-0): AnyPS5 aborted for size 0.
    if (time.timeout.tv_sec < 0 || time.timeout.tv_nsec < 0 || time.timeout.tv_nsec >= NANOS_PER_SECOND) {
        return GUEST_EINVAL;
    }

    std::uint64_t remaining = 0;
    if ((time.flags & UMTX_ABSTIME) == 0) {
        remaining = SaturatingNanos(time.timeout.tv_sec, time.timeout.tv_nsec);
    } else {
        KernelTimespec now{};
        clock_gettime_nid_postfix(static_cast<int>(time.clockId), &now);
        remaining = SaturatingNanos(time.timeout.tv_sec - now.tv_sec, time.timeout.tv_nsec - now.tv_nsec);
    }
    if (remaining < UNBOUNDED_WAIT_NANOS) {
        deadlineNanos = TimedWait::NowNanos() + remaining;
    }
    return 0;
}

template <class TValue>
int UmtxWait(void* object, std::uint64_t expected, const void* sizeArgument, const void* timeArgument, const void* caller) {
    std::optional<std::uint64_t> deadline;
    if (const int error = UmtxDeadline(sizeArgument, timeArgument, deadline); error != 0) {
        return error;
    }
    if (object == nullptr) {
        return GUEST_EFAULT;
    }
    if (!IsAlignedAddress<TValue>(reinterpret_cast<std::uintptr_t>(object))) {
        APS5_INVALID_ARG_EX;
    }
    if (expected > std::numeric_limits<TValue>::max()) {
        return 0;
    }
    return WaitOnAddressUntil(static_cast<TValue*>(object), static_cast<TValue>(expected), deadline, caller) ? 0 : GUEST_ETIMEDOUT;
}

int UmtxWake(void* object, std::uint64_t count, bool isPrivate) {
    if (object == nullptr) {
        return isPrivate ? 0 : GUEST_EFAULT;
    }
    WakeAddress(reinterpret_cast<std::uintptr_t>(object), static_cast<std::int32_t>(count), true);
    return 0;
}

int UmtxNwakePrivate(void* object, std::uint64_t value) {
    const auto count = static_cast<std::int32_t>(value);
    if (count <= 0) {
        return 0;
    }
    if (object == nullptr) {
        return GUEST_EFAULT;
    }
    const auto* addresses = static_cast<void* const*>(object);
    for (std::int32_t index = 0; index < count; ++index) {
        WakeAddress(reinterpret_cast<std::uintptr_t>(addresses[index]), std::numeric_limits<std::int32_t>::max(), true);
    }
    return 0;
}

}  // namespace

extern "C" {

int APS5_VABI sceKernelSyncOnAddressWait(std::uint32_t* address, std::uint32_t expected, const KernelUseconds* timeout, const char* name) {
    (void)name;
    if (!IsAlignedAddress<std::uint32_t>(reinterpret_cast<std::uintptr_t>(address))) {
        APS5_INVALID_ARG_EX;
    }
    return WaitOnAddress(address, expected, timeout, __builtin_return_address(0));
}

int APS5_VABI sceKernelSyncOnAddressWait8(std::uint8_t* address, std::uint8_t expected, const KernelUseconds* timeout, const char* name) {
    (void)name;
    if (!IsAlignedAddress<std::uint8_t>(reinterpret_cast<std::uintptr_t>(address))) {
        APS5_INVALID_ARG_EX;
    }
    return WaitOnAddress(address, expected, timeout, __builtin_return_address(0));
}

int APS5_VABI sceKernelSyncOnAddressWait16(std::uint16_t* address, std::uint16_t expected, const KernelUseconds* timeout, const char* name) {
    (void)name;
    if (!IsAlignedAddress<std::uint16_t>(reinterpret_cast<std::uintptr_t>(address))) {
        APS5_INVALID_ARG_EX;
    }
    return WaitOnAddress(address, expected, timeout, __builtin_return_address(0));
}

int APS5_VABI sceKernelSyncOnAddressWait32(std::uint32_t* address, std::uint32_t expected, const KernelUseconds* timeout, const char* name) {
    (void)name;
    if (!IsAlignedAddress<std::uint32_t>(reinterpret_cast<std::uintptr_t>(address))) {
        APS5_INVALID_ARG_EX;
    }
    return WaitOnAddress(address, expected, timeout, __builtin_return_address(0));
}

int APS5_VABI sceKernelSyncOnAddressWait64(std::uint64_t* address, std::uint64_t expected, const KernelUseconds* timeout, const char* name) {
    (void)name;
    if (!IsAlignedAddress<std::uint64_t>(reinterpret_cast<std::uintptr_t>(address))) {
        APS5_INVALID_ARG_EX;
    }
    return WaitOnAddress(address, expected, timeout, __builtin_return_address(0));
}

int APS5_VABI sceKernelSyncOnAddressWake(void* address, std::int32_t count) {
    const auto key = reinterpret_cast<std::uintptr_t>(address);
    if (!IsAlignedAddress<std::uint8_t>(key) || count < 0) {
        APS5_INVALID_ARG_EX;
    }

    WakeAddress(key, count, false);
    return SYNC_ON_ADDRESS_OK;
}

int APS5_VABI _umtx_op_nid_postfix(void* object, int operation, std::uint64_t value, void* sizeArgument, void* timeArgument) {
    const void* caller = __builtin_return_address(0);
    int error = 0;
    switch (operation) {
        case UMTX_OP_WAIT:
            error = UmtxWait<std::uint64_t>(object, value, sizeArgument, timeArgument, caller);
            break;
        case UMTX_OP_WAIT_UINT:
        case UMTX_OP_WAIT_UINT_PRIVATE:
            error = UmtxWait<std::uint32_t>(object, value, sizeArgument, timeArgument, caller);
            break;
        case UMTX_OP_WAKE:
        case UMTX_OP_WAKE_PRIVATE:
            error = UmtxWake(object, value, operation == UMTX_OP_WAKE_PRIVATE);
            break;
        case UMTX_OP_NWAKE_PRIVATE:
            error = UmtxNwakePrivate(object, value);
            break;
        default:
            if (operation < 0 || operation >= UMTX_OP_MAX) {
                error = GUEST_EINVAL;
            } else if (operation == UMTX_OP_RESERVED1) {
                NotImplemented_nid_no_patch("_umtx_op operation 1");
            } else if (operation < UMTX_OP_RESERVED1) {
                error = GUEST_EOPNOTSUPP;
            } else {
                NotImplemented_nid_no_patch(("_umtx_op operation " + std::to_string(operation)).c_str());
            }
            break;
    }
    if (error == 0) {
        return 0;
    }
    *__error_nid_postfix() = error;
    return -1;
}

}
