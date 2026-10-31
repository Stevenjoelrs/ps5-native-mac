// libkernel guest synchronisation (ports of AnyPS5 Pthread/src Mutex/Cond/Rwlock/Sem, Posix wrappers,
// Semaphore, EventFlag, SyncOnAddress) on the native test bridge.
#include <atomic>
#include <thread>
#include <vector>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Cond.hpp"
#include "prx/libkernel/Pthread/include/Mutex.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include "prx/libkernel/Semaphore/include/Semaphore.hpp"

extern "C" {
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadJoin(Pthread thread, void** retval);
int scePthreadRwlockInit(PthreadRwlock* rwlock, const PthreadRwlockattr* attr, const char* name);
int scePthreadRwlockDestroy(PthreadRwlock* rwlock);
int scePthreadRwlockRdlock(PthreadRwlock* rwlock);
int scePthreadRwlockTryrdlock(PthreadRwlock* rwlock);
int scePthreadRwlockWrlock(PthreadRwlock* rwlock);
int scePthreadRwlockTrywrlock(PthreadRwlock* rwlock);
int scePthreadRwlockTimedwrlock(PthreadRwlock* rwlock, KernelUseconds usec);
int scePthreadRwlockUnlock(PthreadRwlock* rwlock);
int scePthreadSemInit(PthreadSem* sem, int flag, unsigned int value, const char* name);
int scePthreadSemDestroy(PthreadSem* sem);
int scePthreadSemPost(PthreadSem* sem);
int scePthreadSemWait(PthreadSem* sem);
int scePthreadSemTrywait(PthreadSem* sem);
int scePthreadSemTimedwait(PthreadSem* sem, KernelUseconds usec);
int scePthreadSemGetvalue(PthreadSem* sem, int* value);
int sceKernelCreateEventFlag(KernelEventFlag* ef, const char* name, uint32_t attr, uint64_t init_pattern, const void* param);
int sceKernelDeleteEventFlag(KernelEventFlag ef);
int sceKernelSetEventFlag(KernelEventFlag ef, uint64_t bit_pattern);
int sceKernelClearEventFlag(KernelEventFlag ef, uint64_t bit_pattern);
int sceKernelCancelEventFlag(KernelEventFlag ef, uint64_t set_pattern, int* num_wait_threads);
int sceKernelPollEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode, uint64_t* result_pat);
int sceKernelWaitEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode, uint64_t* result_pat, KernelUseconds* timeout);
int sceKernelSyncOnAddressWait32(std::uint32_t* address, std::uint32_t expected, const KernelUseconds* timeout, const char* name);
int sceKernelSyncOnAddressWait64(std::uint64_t* address, std::uint64_t expected, const KernelUseconds* timeout, const char* name);
int sceKernelSyncOnAddressWait8(std::uint8_t* address, std::uint8_t expected, const KernelUseconds* timeout, const char* name);
int sceKernelSyncOnAddressWake(void* address, std::int32_t count);
int _umtx_op_nid_postfix(void* object, int operation, std::uint64_t value, void* sizeArgument, void* timeArgument);
int pthread_spin_init_nid_postfix(void** lock, int pshared);
int pthread_spin_lock_nid_postfix(void** lock);
int pthread_spin_trylock_nid_postfix(void** lock);
int pthread_spin_unlock_nid_postfix(void** lock);
int pthread_spin_destroy_nid_postfix(void** lock);
int pthread_barrier_init_nid_postfix(void** barrier, void* const* attr, unsigned count);
int pthread_barrier_wait_nid_postfix(void** barrier);
int pthread_barrier_destroy_nid_postfix(void** barrier);
int sem_init_nid_postfix(void* sem, int pshared, unsigned int value);
int sem_destroy_nid_postfix(void* sem);
int sem_wait_nid_postfix(void* sem);
int sem_trywait_nid_postfix(void* sem);
int sem_post_nid_postfix(void* sem);
int sem_getvalue_nid_postfix(void* sem, int* value);
int pthread_once_nid_postfix(void* control, void (*initialize)());
int* __error_nid_postfix();
}

namespace {
constexpr int EPERM_K = static_cast<int>(0x80020001), EDEADLK_K = static_cast<int>(0x8002000B), EBUSY_K = static_cast<int>(0x80020010),
              ETIMEDOUT_K = static_cast<int>(0x8002003C), ECANCELED_K = static_cast<int>(0x80020055), EACCES_K = static_cast<int>(0x8002000D),
              EINVAL_K = static_cast<int>(0x80020016);

TEST(sync_mutex_errorcheck_recursive_trylock_timedlock) {
    PthreadMutex m = nullptr;
    CHECK(scePthreadMutexInit(&m, nullptr, "m") == 0);
    CHECK(scePthreadMutexLock(&m) == 0);
    CHECK(scePthreadMutexLock(&m) == EDEADLK_K);  // default type: error check
    CHECK(scePthreadMutexTrylock(&m) == EBUSY_K);
    int other = 0;
    std::thread([&] {
        other = scePthreadMutexUnlock(&m);  // not the owner
        const std::uint64_t t0 = rt::platform::MonotonicNanos();
        const int r = scePthreadMutexTimedlock(&m, 3000);
        CHECK(r == ETIMEDOUT_K);
        CHECK(rt::platform::MonotonicNanos() - t0 >= 3000000);
    }).join();
    CHECK(other == EPERM_K);
    CHECK(scePthreadMutexUnlock(&m) == 0);
    CHECK(scePthreadMutexDestroy(&m) == 0);

    PthreadMutexattr a = nullptr;
    CHECK(scePthreadMutexattrInit(&a) == 0);
    CHECK(scePthreadMutexattrSettype(&a, 2) == 0);  // recursive
    CHECK(scePthreadMutexInit(&m, &a, "r") == 0);
    CHECK(scePthreadMutexLock(&m) == 0 && scePthreadMutexLock(&m) == 0 && scePthreadMutexTrylock(&m) == 0);
    CHECK(scePthreadMutexUnlock(&m) == 0 && scePthreadMutexUnlock(&m) == 0);
    int stillHeld = -1;
    std::thread([&] { stillHeld = scePthreadMutexTrylock(&m); }).join();
    CHECK(stillHeld == EBUSY_K);
    CHECK(scePthreadMutexUnlock(&m) == 0);
    CHECK(scePthreadMutexDestroy(&m) == 0);
    CHECK(scePthreadMutexattrDestroy(&a) == 0);
}

TEST(sync_mutex_contention_counts_exactly) {
    PthreadMutex m = nullptr;
    CHECK(scePthreadMutexInit(&m, nullptr, nullptr) == 0);
    long counter = 0;
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; ++i)
        ts.emplace_back([&] {
            for (int k = 0; k < 20000; ++k) {
                scePthreadMutexLock(&m);
                ++counter;
                scePthreadMutexUnlock(&m);
            }
        });
    for (auto& t : ts) t.join();
    CHECK(counter == 80000);
    CHECK(scePthreadMutexDestroy(&m) == 0);
}

TEST(sync_cond_signal_and_timeout) {
    PthreadMutex m = nullptr;
    PthreadCond c = nullptr;
    CHECK(scePthreadMutexInit(&m, nullptr, nullptr) == 0);
    CHECK(scePthreadCondInit(&c, nullptr, nullptr) == 0);
    CHECK(scePthreadMutexLock(&m) == 0);
    const std::uint64_t t0 = rt::platform::MonotonicNanos();
    CHECK(scePthreadCondTimedwait(&c, &m, 2000) == ETIMEDOUT_K);
    CHECK(rt::platform::MonotonicNanos() - t0 >= 2000000);
    bool ready = false;
    std::thread signaller([&] {
        rt::platform::SleepNanos(1000000);
        scePthreadMutexLock(&m);
        ready = true;
        scePthreadCondSignal(&c);
        scePthreadMutexUnlock(&m);
    });
    while (!ready) CHECK(scePthreadCondWait(&c, &m) == 0);
    CHECK(scePthreadMutexUnlock(&m) == 0);
    signaller.join();
    CHECK(scePthreadCondDestroy(&c) == 0);
    CHECK(scePthreadMutexDestroy(&m) == 0);
}

TEST(sync_rwlock_readers_share_writer_excludes) {
    PthreadRwlock rw = nullptr;
    CHECK(scePthreadRwlockInit(&rw, nullptr, nullptr) == 0);
    CHECK(scePthreadRwlockRdlock(&rw) == 0);
    int r2 = -1, w = -1, tw = -1;
    std::thread([&] {
        r2 = scePthreadRwlockTryrdlock(&rw);
        if (r2 == 0) scePthreadRwlockUnlock(&rw);
        w = scePthreadRwlockTrywrlock(&rw);
        tw = scePthreadRwlockTimedwrlock(&rw, 2000);
    }).join();
    CHECK(r2 == 0);
    CHECK(w == EBUSY_K);
    CHECK(tw == ETIMEDOUT_K);
    CHECK(scePthreadRwlockUnlock(&rw) == 0);
    CHECK(scePthreadRwlockWrlock(&rw) == 0);
    std::thread([&] { r2 = scePthreadRwlockTryrdlock(&rw); }).join();
    CHECK(r2 == EBUSY_K);
    CHECK(scePthreadRwlockUnlock(&rw) == 0);
    CHECK(scePthreadRwlockDestroy(&rw) == 0);
}

TEST(sync_pthread_sem_and_posix_sem) {
    PthreadSem s = nullptr;
    CHECK(scePthreadSemInit(&s, 0, 1, "s") == 0);
    CHECK(scePthreadSemTrywait(&s) == 0);
    CHECK(scePthreadSemTrywait(&s) != 0);
    CHECK(scePthreadSemTimedwait(&s, 2000) == ETIMEDOUT_K);
    std::thread([&] { scePthreadSemPost(&s); }).join();
    CHECK(scePthreadSemWait(&s) == 0);
    int v = -1;
    CHECK(scePthreadSemGetvalue(&s, &v) == 0 && v == 0);
    CHECK(scePthreadSemDestroy(&s) == 0);

    alignas(8) unsigned char guestSem[16] = {};  // guest sem_t storage
    CHECK(sem_init_nid_postfix(guestSem, 0, 2) == 0);
    CHECK(sem_trywait_nid_postfix(guestSem) == 0 && sem_wait_nid_postfix(guestSem) == 0);
    CHECK(sem_trywait_nid_postfix(guestSem) == -1);
    CHECK(*__error_nid_postfix() == 35);  // FreeBSD EAGAIN
    CHECK(sem_post_nid_postfix(guestSem) == 0);
    CHECK(sem_getvalue_nid_postfix(guestSem, &v) == 0 && v == 1);
    CHECK(sem_destroy_nid_postfix(guestSem) == 0);
}

TEST(sync_kernel_semaphore_wait_signal_cancel_delete) {
    KernelSema sem = nullptr;
    CHECK(sceKernelCreateSema(&sem, "ks", 1, 0, 4, nullptr) == 0);
    CHECK(sceKernelPollSema(sem, 1) == EBUSY_K);
    KernelUseconds t = 2000;
    CHECK(sceKernelWaitSema(sem, 1, &t) == ETIMEDOUT_K);
    CHECK(t == 0);
    std::thread([&] {
        rt::platform::SleepNanos(1000000);
        sceKernelSignalSema(sem, 2);
    }).detach();
    CHECK(sceKernelWaitSema(sem, 2, nullptr) == 0);
    int canceledResult = 0;
    std::thread waiter([&] { canceledResult = sceKernelWaitSema(sem, 1, nullptr); });
    rt::platform::SleepNanos(2000000);
    int waiting = -1;
    CHECK(sceKernelCancelSema(sem, 0, &waiting) == 0);
    waiter.join();
    CHECK(waiting == 1);
    CHECK(canceledResult == ECANCELED_K);
    int deletedResult = 0;
    std::thread waiter2([&] { deletedResult = sceKernelWaitSema(sem, 1, nullptr); });
    rt::platform::SleepNanos(2000000);
    CHECK(sceKernelDeleteSema(sem) == 0);  // waits for the waiter to leave before freeing
    waiter2.join();
    CHECK(deletedResult == EACCES_K);
}

TEST(sync_event_flag_and_or_clear_timeout_cancel) {
    KernelEventFlag ef = nullptr;
    CHECK(sceKernelCreateEventFlag(&ef, "ef", 0x20, 0, nullptr) == 0);  // multi waiters
    std::uint64_t res = 0;
    CHECK(sceKernelPollEventFlag(ef, 0x3, 0x01, &res) == EBUSY_K);
    CHECK(sceKernelSetEventFlag(ef, 0x1) == 0);
    CHECK(sceKernelPollEventFlag(ef, 0x3, 0x02, &res) == 0 && res == 0x1);  // OR satisfied
    CHECK(sceKernelPollEventFlag(ef, 0x3, 0x01, &res) == EBUSY_K);          // AND not
    std::thread([&] {
        rt::platform::SleepNanos(1000000);
        sceKernelSetEventFlag(ef, 0x2);
    }).detach();
    CHECK(sceKernelWaitEventFlag(ef, 0x3, 0x01 | 0x10, &res, nullptr) == 0);  // AND + CLEAR_ALL
    CHECK(res == 0x3);
    CHECK(sceKernelPollEventFlag(ef, 0x3, 0x02, &res) == EBUSY_K);  // cleared
    KernelUseconds t = 2000;
    CHECK(sceKernelWaitEventFlag(ef, 0x4, 0x02, &res, &t) == ETIMEDOUT_K);
    int cancelResult = 0;
    std::thread waiter([&] { cancelResult = sceKernelWaitEventFlag(ef, 0x8, 0x02, &res, nullptr); });
    rt::platform::SleepNanos(2000000);
    int n = -1;
    CHECK(sceKernelCancelEventFlag(ef, 0x10, &n) == 0);
    waiter.join();
    CHECK(n == 1 && cancelResult == ECANCELED_K);
    CHECK(sceKernelWaitEventFlag(ef, 0, 0x02, &res, nullptr) == EINVAL_K);
    CHECK(sceKernelDeleteEventFlag(ef) == 0);
}

TEST(sync_on_address_wait_wake_widths_and_timeout) {
    alignas(8) std::uint64_t word64 = 5;
    alignas(4) std::uint32_t word32 = 7;
    alignas(1) std::uint8_t byte = 1;
    KernelUseconds t = 2000;
    CHECK(sceKernelSyncOnAddressWait32(&word32, 8, &t, "x") == 0);  // value differs: returns at once
    CHECK(sceKernelSyncOnAddressWait32(&word32, 7, &t, "x") == ETIMEDOUT_K);
    std::thread waker([&] {
        rt::platform::SleepNanos(1000000);
        std::atomic_ref<std::uint64_t>(word64).store(6);
        sceKernelSyncOnAddressWake(&word64, 1);
        std::atomic_ref<std::uint8_t>(byte).store(2);
        sceKernelSyncOnAddressWake(&byte, 1);
    });
    CHECK(sceKernelSyncOnAddressWait64(&word64, 5, nullptr, "w") == 0);
    CHECK(sceKernelSyncOnAddressWait8(&byte, 1, nullptr, "b") == 0 || byte == 2);
    waker.join();
}

TEST(sync_umtx_op_wait_uint_and_wake) {
    alignas(4) std::uint32_t word = 0;
    std::atomic<int> r{-2};
    std::thread waiter([&] { r = _umtx_op_nid_postfix(&word, 15 /*WAIT_UINT_PRIVATE*/, 0, nullptr, nullptr); });
    rt::platform::SleepNanos(2000000);
    std::atomic_ref<std::uint32_t>(word).store(1);
    CHECK(_umtx_op_nid_postfix(&word, 16 /*WAKE_PRIVATE*/, 1, nullptr, nullptr) == 0);
    waiter.join();
    CHECK(r.load() == 0);
    CHECK(_umtx_op_nid_postfix(&word, 99, 0, nullptr, nullptr) == -1);
    CHECK(*__error_nid_postfix() == 22);
}

TEST(sync_spinlock_and_barrier) {
    void* spin = nullptr;
    CHECK(pthread_spin_init_nid_postfix(&spin, 0) == 0);
    long counter = 0;
    std::vector<std::thread> ts;
    for (int i = 0; i < 3; ++i)
        ts.emplace_back([&] {
            for (int k = 0; k < 10000; ++k) {
                pthread_spin_lock_nid_postfix(&spin);
                ++counter;
                pthread_spin_unlock_nid_postfix(&spin);
            }
        });
    for (auto& t : ts) t.join();
    CHECK(counter == 30000);
    CHECK(pthread_spin_trylock_nid_postfix(&spin) == 0);
    int busy = 0;
    std::thread([&] { busy = pthread_spin_trylock_nid_postfix(&spin); }).join();
    CHECK(busy == 16);
    CHECK(pthread_spin_unlock_nid_postfix(&spin) == 0);
    CHECK(pthread_spin_destroy_nid_postfix(&spin) == 0);

    void* barrier = nullptr;
    CHECK(pthread_barrier_init_nid_postfix(&barrier, nullptr, 3) == 0);
    std::atomic<int> serial{0}, passed{0};
    ts.clear();
    for (int i = 0; i < 3; ++i)
        ts.emplace_back([&] {
            const int r = pthread_barrier_wait_nid_postfix(&barrier);
            if (r != 0) serial.fetch_add(1);
            passed.fetch_add(1);
        });
    for (auto& t : ts) t.join();
    CHECK(passed.load() == 3);
    CHECK(serial.load() == 1);  // exactly one PTHREAD_BARRIER_SERIAL_THREAD
    CHECK(pthread_barrier_destroy_nid_postfix(&barrier) == 0);
}

std::atomic<int> g_posixOnce{0};
void PosixOnceInit() { g_posixOnce.fetch_add(1); }

TEST(sync_posix_once_runs_guest_initializer_once) {
    prxtest::EnsureNativeBridge();
    struct { std::int32_t state; void* mutex; } control{0, nullptr};
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; ++i) ts.emplace_back([&] { CHECK(pthread_once_nid_postfix(&control, PosixOnceInit) == 0); });
    for (auto& t : ts) t.join();
    CHECK(g_posixOnce.load() == 1);
    CHECK(control.state == 1);
}

}  // namespace
