// libkernel POSIX mutexes (libScePosix exports; port of AnyPS5 Pthread/Posix/Mutex.cpp) on the native test
// bridge. Error values are FreeBSD errno numbers returned directly (POSIX pthread convention), not SCE codes:
// EPERM 1, EDEADLK 11, EBUSY 16, EINVAL 22, ETIMEDOUT 60.
#include <atomic>
#include <cstdint>
#include <thread>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include "prx/libkernel/Pthread/include/Mutex.hpp"

extern "C" {
int pthread_create_nid_postfix(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg);
int pthread_join_nid_postfix(Pthread thread, void** value);
Pthread pthread_self_nid_postfix(void);
int pthread_mutex_init_nid_postfix(PthreadMutex* mutex, const PthreadMutexattr* attr);
int pthread_mutex_destroy_nid_postfix(PthreadMutex* mutex);
int pthread_mutex_lock_nid_postfix(PthreadMutex* mutex);
int pthread_mutex_trylock_nid_postfix(PthreadMutex* mutex);
int pthread_mutex_unlock_nid_postfix(PthreadMutex* mutex);
int pthread_mutex_timedlock_nid_postfix(PthreadMutex* mutex, const KernelTimespec* abstime);
int pthread_mutexattr_init_nid_postfix(PthreadMutexattr* attr);
int pthread_mutexattr_destroy_nid_postfix(PthreadMutexattr* attr);
int pthread_mutexattr_settype_nid_postfix(PthreadMutexattr* attr, int type);
int pthread_mutexattr_gettype_nid_postfix(const PthreadMutexattr* attr, int* type);
int pthread_mutexattr_setprotocol_nid_postfix(PthreadMutexattr* attr, int protocol);
int clock_gettime_nid_postfix(int clockId, KernelTimespec* tp);
}

namespace {

constexpr int kEPERM = 1, kEDEADLK = 11, kEBUSY = 16, kEINVAL = 22, kETIMEDOUT = 60;
constexpr int kErrorCheck = 1, kRecursive = 2, kNormal = 3;

TEST(posix_mutex_static_initializer_is_errorcheck) {
    prxtest::EnsureNativeBridge();
    PthreadMutex m = nullptr;  // PTHREAD_MUTEX_INITIALIZER
    CHECK(pthread_mutex_lock_nid_postfix(&m) == 0);
    CHECK(m != nullptr);  // initialized on first use
    CHECK(pthread_mutex_lock_nid_postfix(&m) == kEDEADLK);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == kEPERM);
    CHECK(pthread_mutex_destroy_nid_postfix(&m) == 0);
    PthreadMutex unused = nullptr;
    CHECK(pthread_mutex_destroy_nid_postfix(&unused) == 0);  // never-used static initializer
}

TEST(posix_mutex_adaptive_static_initializer) {
    prxtest::EnsureNativeBridge();
    PthreadMutex m = reinterpret_cast<PthreadMutex>(std::uintptr_t{1});  // PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
    CHECK(pthread_mutex_trylock_nid_postfix(&m) == 0);
    CHECK(reinterpret_cast<std::uintptr_t>(m) > 1);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_destroy_nid_postfix(&m) == 0);
}

TEST(posix_mutex_default_init_errorcheck_and_owner_rules) {
    prxtest::EnsureNativeBridge();
    PthreadMutex m = nullptr;
    CHECK(pthread_mutex_init_nid_postfix(&m, nullptr) == 0);
    CHECK(pthread_mutex_lock_nid_postfix(&m) == 0);
    std::atomic<int> other{-1}, otherUnlock{-1};
    std::thread([&] {
        Pthread s = pthread_self_nid_postfix();  // adopt as a guest thread
        (void)s;
        other = pthread_mutex_trylock_nid_postfix(&m);
        otherUnlock = pthread_mutex_unlock_nid_postfix(&m);
    }).join();
    CHECK(other.load() == kEBUSY);
    CHECK(otherUnlock.load() == kEPERM);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_destroy_nid_postfix(&m) == 0);
}

TEST(posix_mutexattr_types) {
    prxtest::EnsureNativeBridge();
    PthreadMutexattr a = nullptr;
    CHECK(pthread_mutexattr_init_nid_postfix(&a) == 0);
    int type = 0;
    CHECK(pthread_mutexattr_gettype_nid_postfix(&a, &type) == 0);
    CHECK(type == kErrorCheck);  // FreeBSD PTHREAD_MUTEX_DEFAULT
    CHECK(pthread_mutexattr_settype_nid_postfix(&a, 99) == kEINVAL);
    CHECK(pthread_mutexattr_settype_nid_postfix(&a, kRecursive) == 0);
    CHECK(pthread_mutexattr_gettype_nid_postfix(&a, &type) == 0);
    CHECK(type == kRecursive);
    PthreadMutex m = nullptr;
    CHECK(pthread_mutex_init_nid_postfix(&m, &a) == 0);
    CHECK(pthread_mutex_lock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_lock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_trylock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == kEPERM);
    CHECK(pthread_mutex_destroy_nid_postfix(&m) == 0);
    CHECK(pthread_mutexattr_settype_nid_postfix(&a, kNormal) == 0);
    CHECK(pthread_mutexattr_gettype_nid_postfix(&a, &type) == 0);
    CHECK(type == kNormal);
    CHECK(pthread_mutexattr_destroy_nid_postfix(&a) == 0);
}

TEST(posix_mutexattr_setprotocol) {
    prxtest::EnsureNativeBridge();
    PthreadMutexattr a = nullptr;
    CHECK(pthread_mutexattr_init_nid_postfix(&a) == 0);
    CHECK(pthread_mutexattr_setprotocol_nid_postfix(&a, 0) == 0);  // PTHREAD_PRIO_NONE
    CHECK(pthread_mutexattr_setprotocol_nid_postfix(&a, 1) == 0);  // PTHREAD_PRIO_INHERIT
    CHECK(pthread_mutexattr_setprotocol_nid_postfix(&a, 2) == 0);  // PTHREAD_PRIO_PROTECT
    CHECK(pthread_mutexattr_setprotocol_nid_postfix(&a, 3) == kEINVAL);
    CHECK(pthread_mutexattr_setprotocol_nid_postfix(&a, -1) == kEINVAL);
    PthreadMutex m = nullptr;
    CHECK(pthread_mutex_init_nid_postfix(&m, &a) == 0);
    CHECK(pthread_mutex_lock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_destroy_nid_postfix(&m) == 0);
    CHECK(pthread_mutexattr_destroy_nid_postfix(&a) == 0);
}

TEST(posix_mutex_timedlock_times_out_on_realtime_deadline) {
    prxtest::EnsureNativeBridge();
    PthreadMutex m = nullptr;
    CHECK(pthread_mutex_init_nid_postfix(&m, nullptr) == 0);
    CHECK(pthread_mutex_lock_nid_postfix(&m) == 0);
    std::atomic<int> result{-1};
    std::atomic<std::int64_t> waitedNs{0};
    std::thread([&] {
        (void)pthread_self_nid_postfix();
        KernelTimespec now{};
        clock_gettime_nid_postfix(0, &now);
        KernelTimespec deadline = now;
        deadline.tv_nsec += 30000000;  // +30 ms
        if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec += 1; deadline.tv_nsec -= 1000000000; }
        const auto t0 = rt::platform::MonotonicNanos();
        result = pthread_mutex_timedlock_nid_postfix(&m, &deadline);
        waitedNs = static_cast<std::int64_t>(rt::platform::MonotonicNanos() - t0);
        KernelTimespec bad = now;
        bad.tv_nsec = 1000000000;  // invalid deadline once the lock is not free
        CHECK(pthread_mutex_timedlock_nid_postfix(&m, &bad) == kEINVAL);
    }).join();
    CHECK(result.load() == kETIMEDOUT);
    CHECK(waitedNs.load() >= 20000000);
    CHECK(pthread_mutex_unlock_nid_postfix(&m) == 0);
    CHECK(pthread_mutex_destroy_nid_postfix(&m) == 0);
}

struct Counter {
    PthreadMutex m = nullptr;
    long value = 0;
};

void* Bump(void* arg) {
    auto* c = static_cast<Counter*>(arg);
    for (int i = 0; i < 20000; ++i) {
        CHECK(pthread_mutex_lock_nid_postfix(&c->m) == 0);
        ++c->value;
        CHECK(pthread_mutex_unlock_nid_postfix(&c->m) == 0);
    }
    return nullptr;
}

TEST(posix_mutex_excludes_concurrent_guest_threads) {
    prxtest::EnsureNativeBridge();
    Counter c;  // static initializer raced by four threads on first lock
    Pthread t[4] = {};
    for (auto& x : t) CHECK(pthread_create_nid_postfix(&x, nullptr, Bump, &c) == 0);
    for (auto& x : t) CHECK(pthread_join_nid_postfix(x, nullptr) == 0);
    CHECK(c.value == 4 * 20000);
    CHECK(pthread_mutex_destroy_nid_postfix(&c.m) == 0);
}

}  // namespace
