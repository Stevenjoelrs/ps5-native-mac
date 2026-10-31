// Ported from AnyPS5 core/libs/prx/libkernel/Pthread/src/Mutex.cpp (GPL-2.0, commit 5507642).
#include "../include/Pthread.hpp"
#include "../include/Mutex.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>

namespace {

constexpr int sceNotPermitted = static_cast<int>(0x80020001u);
constexpr int sceDeadlock = static_cast<int>(0x8002000bu);
constexpr int sceBusy = static_cast<int>(0x80020010u);
constexpr int sceTimedOut = static_cast<int>(0x8002003cu);
std::mutex initializationMutex;

PthreadMutex destroyedMutex() {
    return reinterpret_cast<PthreadMutex>(std::uintptr_t{2});
}

PthreadMutex adaptiveInitializer() {
    return reinterpret_cast<PthreadMutex>(std::uintptr_t{1});
}

bool isInitializedMutex(PthreadMutex mutex) {
    return mutex && mutex != destroyedMutex() && mutex != adaptiveInitializer();
}

PthreadMutex resolveMutex(PthreadMutex* mutex, bool initialize) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    std::atomic_ref<PthreadMutex> slot(*mutex);
    if (const auto current = slot.load(std::memory_order_acquire); isInitializedMutex(current))
        return current;
    std::lock_guard lock(initializationMutex);
    const auto current = slot.load(std::memory_order_acquire);
    if (current == destroyedMutex())
        throw std::runtime_error("Mutex has been destroyed");
    if (current && current != adaptiveInitializer())
        return current;
    if (!initialize)
        throw std::runtime_error("Mutex is not initialized");
    auto* created = new PthreadMutexPrivate();
    if (current == adaptiveInitializer())
        created->_type = MutexType::Adaptive;
    slot.store(created, std::memory_order_release);
    return created;
}

// FreeBSD libthr mutex_self_lock: a timed lock of a non-recursive mutex the caller already owns sleeps until
// the deadline and fails with ETIMEDOUT (ERRORCHECK/ADAPTIVE untimed: EDEADLK; NORMAL untimed: deadlock).
// Port fix (review P-0): AnyPS5 returned EDEADLK at once (error check) or threw (normal).
bool ownedNonRecursive(PthreadMutex mutex) {
    return mutex->_type != MutexType::Recursive && mutex->_owner.load(std::memory_order_acquire) == std::this_thread::get_id();
}

template<typename TAcquire>
int acquireMutex(PthreadMutex mutex, TAcquire acquire, int unavailable, bool tryOnly) {
    const auto thread = std::this_thread::get_id();
    const bool owned = mutex->_owner.load(std::memory_order_acquire) == thread;
    if (owned && mutex->_type != MutexType::Recursive) {
        if (tryOnly)
            return sceBusy;
        if (mutex->_type == MutexType::ErrorCheck || mutex->_type == MutexType::Adaptive)
            return sceDeadlock;
        throw std::runtime_error("Mutex is already owned by the current thread");
    }
    if (owned && mutex->_count == std::numeric_limits<int>::max())
        throw std::overflow_error("Recursive mutex lock count overflow");
    if (mutex->_type == MutexType::Recursive) {
        if (!acquire(mutex->_rmtx))
            return unavailable;
        ++mutex->_count;
    } else {
        if (!acquire(mutex->_mtx))
            return unavailable;
    }
    mutex->_owner.store(thread, std::memory_order_release);
    return 0;
}

// Debug aid: APS5_TRACE_MUTEX_WAIT_MS=<ms> reports every scePthreadMutexLock that waits longer than
// <ms>, with the waiting and owning host thread names (host threads carry the guest names).
long MutexWaitTraceMs() {
    static const long ms = [] { const char* t = std::getenv("APS5_TRACE_MUTEX_WAIT_MS"); return t ? std::strtol(t, nullptr, 10) : 0L; }();
    return ms;
}
void HostThreadName(std::thread::id id, char* buf, std::size_t size) {
    std::snprintf(buf, size, "?");
    if (id == std::thread::id{}) { std::snprintf(buf, size, "<none>"); return; }
    pthread_t thread{};
    static_assert(sizeof(thread) == sizeof(id));
    std::memcpy(&thread, &id, sizeof(thread));
    if (thread == pthread_self()) { pthread_getname_np(thread, buf, size); return; }
    if (pthread_getname_np(thread, buf, size) != 0) std::snprintf(buf, size, "?");
}

}

int MutexOperations::Timedlock(PthreadMutex* mutex, const KernelTimespec* abstime) {
    if (!abstime || abstime->tv_sec < 0 || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000)
        throw std::invalid_argument("Invalid absolute mutex timeout");
    const auto maximum = std::chrono::nanoseconds::max().count();
    if (abstime->tv_sec > (maximum - abstime->tv_nsec) / 1000000000)
        throw std::overflow_error("Absolute mutex timeout exceeds the host clock range");
    const auto duration = std::chrono::nanoseconds(abstime->tv_sec * 1000000000 + abstime->tv_nsec);
    if (std::chrono::duration<long double>(duration) >= std::chrono::duration<long double>(std::chrono::system_clock::duration::max()))
        throw std::overflow_error("Absolute mutex timeout exceeds the host clock range");
    const auto deadline = std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(duration));
    auto* current = resolveMutex(mutex, true);
    if (ownedNonRecursive(current)) {
        std::this_thread::sleep_until(deadline);
        return sceTimedOut;
    }
    return acquireMutex(current, [&](auto& native) {
        static_cast<void>(current);
        return native.try_lock_until(deadline);
    }, sceTimedOut, false);
}

extern "C" {

int APS5_VABI scePthreadMutexattrInit(PthreadMutexattr* attr) {
    if (!attr)
        throw std::invalid_argument("Mutex attribute pointer is null");
    *attr = new PthreadMutexattrPrivate{MutexType::ErrorCheck};
    return 0;
}

int APS5_VABI scePthreadMutexattrDestroy(PthreadMutexattr* attr) {
    if (!attr || !*attr)
        return SCE_KERNEL_ERROR_EINVAL;
    delete *attr;
    *attr = nullptr;
    return 0;
}

int APS5_VABI scePthreadMutexattrSettype(PthreadMutexattr* attr, int type) {
    if (!attr || !*attr)
        return SCE_KERNEL_ERROR_EINVAL;
    switch (type) {
    case 1: (*attr)->type = MutexType::ErrorCheck; break;
    case 2: (*attr)->type = MutexType::Recursive; break;
    case 3: (*attr)->type = MutexType::Normal; break;
    case 4: (*attr)->type = MutexType::Adaptive; break;
    default: return SCE_KERNEL_ERROR_EINVAL;
    }
    return 0;
}

int APS5_VABI scePthreadMutexattrSetprotocol(PthreadMutexattr* attr, int protocol) {
    if (!attr || !*attr)
        return SCE_KERNEL_ERROR_EINVAL;
    constexpr int PrioNone = 0;
    constexpr int PrioProtect = 2;
    if (protocol < PrioNone || protocol > PrioProtect)
        return SCE_KERNEL_ERROR_EINVAL;
    return 0;
}

int APS5_VABI scePthreadMutexInit(PthreadMutex* mutex, const PthreadMutexattr* attr, const char*) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    auto replacement = std::make_unique<PthreadMutexPrivate>();
    if (attr && *attr)
        replacement->_type = (*attr)->type;
    std::lock_guard lock(initializationMutex);
    std::atomic_ref<PthreadMutex>(*mutex).store(replacement.release(), std::memory_order_release);
    return 0;
}

int APS5_VABI scePthreadMutexDestroy(PthreadMutex* mutex) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    std::lock_guard lock(initializationMutex);
    if (*mutex == destroyedMutex())
        return SCE_KERNEL_ERROR_EINVAL;
    if (*mutex == adaptiveInitializer()) {
        std::atomic_ref<PthreadMutex>(*mutex).store(destroyedMutex(), std::memory_order_release);
        return 0;
    }
    if (*mutex && (*mutex)->_owner.load(std::memory_order_acquire) != std::thread::id{})
        return SCE_KERNEL_ERROR_EBUSY;
    delete *mutex;
    std::atomic_ref<PthreadMutex>(*mutex).store(destroyedMutex(), std::memory_order_release);
    return 0;
}

int APS5_VABI scePthreadMutexLock(PthreadMutex* mutex) {
    auto* current = resolveMutex(mutex, true);
    if (const long traceMs = MutexWaitTraceMs(); traceMs > 0) {
        return acquireMutex(current, [current, mutex, traceMs](auto& native) {
            if (native.try_lock_for(std::chrono::milliseconds(traceMs))) return true;
            char self[64], owner[64];
            HostThreadName(std::this_thread::get_id(), self, sizeof(self));
            HostThreadName(current->_owner.load(std::memory_order_acquire), owner, sizeof(owner));
            std::fprintf(stderr, "[mutex-wait] '%s' waits > %ld ms on guest mutex slot %p (type %d), owner '%s'\n", self, traceMs, static_cast<void*>(mutex), static_cast<int>(current->_type), owner);
            const auto start = std::chrono::steady_clock::now();
            native.lock();
            std::fprintf(stderr, "[mutex-wait] '%s' got guest mutex slot %p after %lld ms more\n", self, static_cast<void*>(mutex),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
            return true;
        }, 0, false);
    }
    return acquireMutex(current, [current](auto& native) {
        static_cast<void>(current);
        native.lock();
        return true;
    }, 0, false);
}

int APS5_VABI scePthreadMutexUnlock(PthreadMutex* mutex) {
    auto* current = resolveMutex(mutex, false);
    if (current->_owner.load(std::memory_order_acquire) != std::this_thread::get_id())
        return sceNotPermitted;
    bool released = true;
    if (current->_type == MutexType::Recursive) {
        released = --current->_count == 0;
        if (released)
            current->_owner.store(std::thread::id{}, std::memory_order_release);
        current->_rmtx.unlock();
    } else {
        current->_owner.store(std::thread::id{}, std::memory_order_release);
        current->_mtx.unlock();
    }
    static_cast<void>(released);
    return 0;
}

int APS5_VABI scePthreadMutexTimedlock(PthreadMutex* mutex, KernelUseconds usec) {
    const auto deadline = TimedWait::DeadlineNanos(usec);
    auto* current = resolveMutex(mutex, true);
    if (ownedNonRecursive(current)) {
        TimedWait::SleepUntil(deadline);
        return sceTimedOut;
    }
    return acquireMutex(current, [=](auto& native) {
        return TimedWait::AcquireUntil(current, deadline, [&] { return native.try_lock(); }, [&](std::uint64_t micros) { return native.try_lock_for(std::chrono::microseconds(micros)); });
    }, sceTimedOut, false);
}

int APS5_VABI scePthreadMutexTrylock(PthreadMutex* mutex) {
    return acquireMutex(resolveMutex(mutex, true), [](auto& native) { return native.try_lock(); }, sceBusy, true);
}

}
