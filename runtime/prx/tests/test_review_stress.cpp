// Reviewer stress tests (review P-0, [review-prx]): concurrency of the ported libkernel sync and thread code
// under ASan and TSan. Each test is bounded: a lost wake-up shows up as a hang that the per-test watchdog turns
// into a failure instead of a stuck run.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Cancel.hpp"
#include "prx/libkernel/Pthread/include/Cond.hpp"
#include "prx/libkernel/Pthread/include/Mutex.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include "prx/libkernel/Semaphore/include/Semaphore.hpp"

extern "C" {
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadJoin(Pthread thread, void** retval);
int scePthreadDetach(Pthread thread);
int scePthreadCancel(Pthread thread);
int scePthreadAttrInit(PthreadAttr* attr);
int scePthreadAttrDestroy(PthreadAttr* attr);
int scePthreadAttrSetdetachstate(PthreadAttr* attr, int detachstate);
int scePthreadOnce(int32_t* once, void (*init)(void));
int scePthreadRwlockInit(PthreadRwlock* rwlock, const PthreadRwlockattr* attr, const char* name);
int scePthreadRwlockDestroy(PthreadRwlock* rwlock);
int scePthreadRwlockRdlock(PthreadRwlock* rwlock);
int scePthreadRwlockWrlock(PthreadRwlock* rwlock);
int scePthreadRwlockTimedwrlock(PthreadRwlock* rwlock, KernelUseconds usec);
int scePthreadRwlockUnlock(PthreadRwlock* rwlock);
int scePthreadSemInit(PthreadSem* sem, int flag, unsigned int value, const char* name);
int scePthreadSemDestroy(PthreadSem* sem);
int scePthreadSemPost(PthreadSem* sem);
int scePthreadSemWait(PthreadSem* sem);
int scePthreadSemTimedwait(PthreadSem* sem, KernelUseconds usec);
int sceKernelCreateEventFlag(KernelEventFlag* ef, const char* name, uint32_t attr, uint64_t init_pattern, const void* param);
int sceKernelDeleteEventFlag(KernelEventFlag ef);
int sceKernelSetEventFlag(KernelEventFlag ef, uint64_t bit_pattern);
int sceKernelWaitEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode, uint64_t* result_pat, KernelUseconds* timeout);
int sceKernelSyncOnAddressWait32(std::uint32_t* address, std::uint32_t expected, const KernelUseconds* timeout, const char* name);
int sceKernelSyncOnAddressWake(void* address, std::int32_t count);
int _umtx_op_nid_postfix(void* object, int operation, std::uint64_t value, void* sizeArgument, void* timeArgument);
}

namespace {

constexpr int ETIMEDOUT_K = static_cast<int>(0x8002003C);

// Aborts the run if a test does not finish in time (a lost wake-up would otherwise hang the suite).
struct Watchdog {
    std::atomic<bool> done{false};
    std::thread t;
    explicit Watchdog(const char* name, int seconds) {
        t = std::thread([this, name, seconds] {
            const std::uint64_t end = rt::platform::MonotonicNanos() + std::uint64_t(seconds) * 1000000000ull;
            while (!done.load()) {
                if (rt::platform::MonotonicNanos() > end) {
                    std::fprintf(stderr, "[watchdog] %s did not finish in %d s (lost wake-up / deadlock)\n", name, seconds);
                    std::abort();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
    }
    ~Watchdog() {
        done = true;
        t.join();
    }
};

// Producer/consumer through scePthreadCond{Signal,Timedwait} with a short timeout: every item must be
// consumed exactly once and no consumer may miss a signal for longer than the run.
TEST(review_stress_cond_producer_consumer) {
    prxtest::EnsureNativeBridge();
    Watchdog wd("cond_producer_consumer", 60);
    PthreadMutex m = nullptr;
    PthreadCond c = nullptr;
    CHECK(scePthreadMutexInit(&m, nullptr, "m") == 0);
    CHECK(scePthreadCondInit(&c, nullptr, "c") == 0);
    constexpr int kItems = 20000, kConsumers = 4;
    int queued = 0;
    std::atomic<int> consumed{0};
    bool closing = false;
    std::vector<std::thread> consumers;
    for (int i = 0; i < kConsumers; ++i)
        consumers.emplace_back([&] {
            for (;;) {
                CHECK(scePthreadMutexLock(&m) == 0);
                while (queued == 0 && !closing) {
                    const int r = scePthreadCondTimedwait(&c, &m, 200);
                    CHECK(r == 0 || r == ETIMEDOUT_K);
                }
                if (queued == 0 && closing) {
                    scePthreadMutexUnlock(&m);
                    return;
                }
                --queued;
                CHECK(scePthreadMutexUnlock(&m) == 0);
                consumed.fetch_add(1);
            }
        });
    for (int i = 0; i < kItems; ++i) {
        CHECK(scePthreadMutexLock(&m) == 0);
        ++queued;
        CHECK(scePthreadMutexUnlock(&m) == 0);
        scePthreadCondSignal(&c);
    }
    scePthreadMutexLock(&m);
    closing = true;
    scePthreadMutexUnlock(&m);
    scePthreadCondBroadcast(&c);
    for (auto& t : consumers) t.join();
    CHECK(consumed.load() == kItems);
    CHECK(scePthreadCondDestroy(&c) == 0);
    CHECK(scePthreadMutexDestroy(&m) == 0);
}

// Untimed cond wait ping-pong between two threads: any lost signal deadlocks (watchdog).
TEST(review_stress_cond_pingpong_untimed) {
    prxtest::EnsureNativeBridge();
    Watchdog wd("cond_pingpong_untimed", 60);
    PthreadMutex m = nullptr;
    PthreadCond c = nullptr;
    PthreadMutexattr a = nullptr;
    CHECK(scePthreadMutexattrInit(&a) == 0);
    CHECK(scePthreadMutexattrSettype(&a, 2) == 0);  // recursive: exercises the count save/restore path
    CHECK(scePthreadMutexInit(&m, &a, "m") == 0);
    CHECK(scePthreadCondInit(&c, nullptr, "c") == 0);
    int turn = 0;
    constexpr int kRounds = 20000;
    auto player = [&](int me) {
        for (int i = 0; i < kRounds; ++i) {
            CHECK(scePthreadMutexLock(&m) == 0);
            CHECK(scePthreadMutexLock(&m) == 0);  // depth 2
            while (turn != me) CHECK(scePthreadCondWait(&c, &m) == 0);
            turn = 1 - me;
            CHECK(scePthreadMutexUnlock(&m) == 0);
            CHECK(scePthreadMutexUnlock(&m) == 0);
            scePthreadCondSignal(&c);
        }
    };
    std::thread a0(player, 0), a1(player, 1);
    a0.join();
    a1.join();
    scePthreadCondDestroy(&c);
    scePthreadMutexDestroy(&m);
    scePthreadMutexattrDestroy(&a);
}

// Mutex types under contention: the counter must equal the number of increments.
TEST(review_stress_mutex_types_contended) {
    Watchdog wd("mutex_types_contended", 60);
    for (int type : {1, 2, 3, 4}) {
        PthreadMutexattr a = nullptr;
        PthreadMutex m = nullptr;
        CHECK(scePthreadMutexattrInit(&a) == 0);
        CHECK(scePthreadMutexattrSettype(&a, type) == 0);
        CHECK(scePthreadMutexInit(&m, &a, "m") == 0);
        long counter = 0;
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t)
            ts.emplace_back([&, t] {
                for (int i = 0; i < 5000; ++i) {
                    const int r = (i + t) % 3 == 0 ? scePthreadMutexTimedlock(&m, 1000000) : scePthreadMutexLock(&m);
                    CHECK(r == 0);
                    ++counter;
                    CHECK(scePthreadMutexUnlock(&m) == 0);
                }
            });
        for (auto& t : ts) t.join();
        CHECK(counter == 20000);
        CHECK(scePthreadMutexDestroy(&m) == 0);
        scePthreadMutexattrDestroy(&a);
    }
}

// Readers and writers: a writer must always be alone; readers never see a torn pair.
TEST(review_stress_rwlock_invariant) {
    Watchdog wd("rwlock_invariant", 60);
    PthreadRwlock rw = nullptr;
    CHECK(scePthreadRwlockInit(&rw, nullptr, "rw") == 0);
    long a = 0, b = 0;
    std::atomic<int> writersIn{0}, readersIn{0};
    std::atomic<bool> bad{false};
    std::vector<std::thread> ts;
    for (int t = 0; t < 3; ++t)
        ts.emplace_back([&] {
            for (int i = 0; i < 3000; ++i) {
                const int r = i % 2 ? scePthreadRwlockWrlock(&rw) : scePthreadRwlockTimedwrlock(&rw, 10000000);
                CHECK(r == 0);
                if (writersIn.fetch_add(1) != 0 || readersIn.load() != 0) bad = true;
                ++a;
                ++b;
                writersIn.fetch_sub(1);
                CHECK(scePthreadRwlockUnlock(&rw) == 0);
            }
        });
    for (int t = 0; t < 3; ++t)
        ts.emplace_back([&] {
            for (int i = 0; i < 6000; ++i) {
                CHECK(scePthreadRwlockRdlock(&rw) == 0);
                readersIn.fetch_add(1);
                if (writersIn.load() != 0 || a != b) bad = true;
                readersIn.fetch_sub(1);
                CHECK(scePthreadRwlockUnlock(&rw) == 0);
            }
        });
    for (auto& t : ts) t.join();
    CHECK(!bad.load());
    CHECK(a == 9000 && b == 9000);
    CHECK(scePthreadRwlockDestroy(&rw) == 0);
}

// Counting semaphores (pthread sem + kernel sema): tokens are conserved.
TEST(review_stress_semaphores_conserve_tokens) {
    Watchdog wd("semaphores_conserve_tokens", 60);
    PthreadSem s = nullptr;
    CHECK(scePthreadSemInit(&s, 0, 0, "s") == 0);
    KernelSema ks = nullptr;
    CHECK(sceKernelCreateSema(&ks, "ks", 1, 0, 1000000, nullptr) == 0);
    constexpr int kPerThread = 5000;
    std::atomic<int> got{0}, kgot{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 3; ++t)
        ts.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; ++i) {
                if ((i + t) % 2) {
                    CHECK(scePthreadSemWait(&s) == 0);
                } else {
                    int r;
                    while ((r = scePthreadSemTimedwait(&s, 100)) == ETIMEDOUT_K) {}
                    CHECK(r == 0);
                }
                got.fetch_add(1);
                KernelUseconds us = 1000;
                int r;
                while ((r = sceKernelWaitSema(ks, 1, (i % 2) ? &us : nullptr)) == ETIMEDOUT_K) us = 1000;
                CHECK(r == 0);
                kgot.fetch_add(1);
            }
        });
    for (int i = 0; i < 3 * kPerThread; ++i) {
        CHECK(scePthreadSemPost(&s) == 0);
        CHECK(sceKernelSignalSema(ks, 1) == 0);
    }
    for (auto& t : ts) t.join();
    CHECK(got.load() == 3 * kPerThread);
    CHECK(kgot.load() == 3 * kPerThread);
    CHECK(scePthreadSemDestroy(&s) == 0);
    CHECK(sceKernelDeleteSema(ks) == 0);
}

// Event flag used as a token ring between threads with CLEAR_PAT: no bit may be lost.
TEST(review_stress_event_flag_token_ring) {
    Watchdog wd("event_flag_token_ring", 60);
    KernelEventFlag ef = nullptr;
    CHECK(sceKernelCreateEventFlag(&ef, "ring", 0x20, 1, nullptr) == 0);  // multi waiters, bit0 set
    constexpr int kThreads = 4, kRounds = 4000;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&, t] {
            const std::uint64_t mine = 1ull << t, next = 1ull << ((t + 1) % kThreads);
            for (int i = 0; i < kRounds; ++i) {
                std::uint64_t res = 0;
                if (i % 2) {
                    KernelUseconds us = 20;
                    int r;
                    while ((r = sceKernelWaitEventFlag(ef, mine, 0x01 | 0x20, &res, &us)) == ETIMEDOUT_K) us = 20;
                    CHECK(r == 0);
                } else {
                    CHECK(sceKernelWaitEventFlag(ef, mine, 0x01 | 0x20, &res, nullptr) == 0);
                }
                CHECK(sceKernelSetEventFlag(ef, next) == 0);
            }
        });
    for (auto& t : ts) t.join();
    CHECK(sceKernelDeleteEventFlag(ef) == 0);
}

// Futex-style ping-pong on sceKernelSyncOnAddress and _umtx_op WAIT_UINT/WAKE (guest atomics + wake).
TEST(review_stress_wait_on_address_pingpong) {
    Watchdog wd("wait_on_address_pingpong", 60);
    alignas(8) std::uint32_t word = 0;
    constexpr int kRounds = 20000;
    auto player = [&](std::uint32_t me, bool umtx) {
        std::atomic_ref<std::uint32_t> w(word);
        for (int i = 0; i < kRounds; ++i) {
            for (;;) {
                const std::uint32_t v = w.load();
                if (v % 2 == me) break;
                if (umtx) _umtx_op_nid_postfix(&word, 15 /*WAIT_UINT_PRIVATE*/, v, nullptr, nullptr);
                else sceKernelSyncOnAddressWait32(&word, v, nullptr, "w");
            }
            w.fetch_add(1);
            if (umtx) _umtx_op_nid_postfix(&word, 16 /*WAKE_PRIVATE*/, 1, nullptr, nullptr);
            else sceKernelSyncOnAddressWake(&word, 1);
        }
    };
    std::thread p0(player, 0, true), p1(player, 1, false);
    p0.join();
    p1.join();
    CHECK(word == 2u * kRounds);
}

// Thread churn: joinable and detached guest threads, detach racing the thread's own exit.
std::atomic<int> g_ran{0};
void* CountAndReturn(void* arg) {
    g_ran.fetch_add(1);
    return arg;
}

TEST(review_stress_thread_create_join_detach_churn) {
    prxtest::EnsureNativeBridge();
    Watchdog wd("thread_churn", 120);
    g_ran = 0;
    PthreadAttr detachedAttr = nullptr;
    CHECK(scePthreadAttrInit(&detachedAttr) == 0);
    CHECK(scePthreadAttrSetdetachstate(&detachedAttr, 1) == 0);
    constexpr int kRounds = 200;
    for (int i = 0; i < kRounds; ++i) {
        Pthread a = nullptr, b = nullptr, c = nullptr;
        CHECK(scePthreadCreate(&a, nullptr, CountAndReturn, reinterpret_cast<void*>(std::uintptr_t(i)), "j") == 0);
        CHECK(scePthreadCreate(&b, nullptr, CountAndReturn, nullptr, "d-late") == 0);
        CHECK(scePthreadCreate(&c, &detachedAttr, CountAndReturn, nullptr, "d") == 0);
        if (i % 2) std::this_thread::yield();
        CHECK(scePthreadDetach(b) == 0);  // may race b's exit
        void* ret = nullptr;
        CHECK(scePthreadJoin(a, &ret) == 0);
        CHECK(reinterpret_cast<std::uintptr_t>(ret) == std::uintptr_t(i));
    }
    for (int spins = 0; g_ran.load() < 3 * kRounds && spins < 5000; ++spins) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(g_ran.load() == 3 * kRounds);
    scePthreadAttrDestroy(&detachedAttr);
}

// Cancellation of threads blocked in cond wait / sem wait, repeatedly.
struct CancelTarget {
    PthreadMutex m = nullptr;
    PthreadCond c = nullptr;
    PthreadSem s = nullptr;
    std::atomic<int> waiting{0};
};
void UnlockCleanup(void* arg) { scePthreadMutexUnlock(&static_cast<CancelTarget*>(arg)->m); }

void* CondWaiter(void* arg) {
    auto* t = static_cast<CancelTarget*>(arg);
    CleanupHandler h{};
    scePthreadMutexLock(&t->m);
    __pthread_cleanup_push_imp_nid_postfix(UnlockCleanup, t, &h);
    t->waiting.fetch_add(1);
    for (;;) scePthreadCondWait(&t->c, &t->m);
}
void* SemWaiter(void* arg) {
    auto* t = static_cast<CancelTarget*>(arg);
    t->waiting.fetch_add(1);
    for (;;) scePthreadSemWait(&t->s);
}

TEST(review_stress_cancel_blocked_waiters) {
    prxtest::EnsureNativeBridge();
    Watchdog wd("cancel_blocked_waiters", 120);
    CancelTarget t;
    CHECK(scePthreadMutexInit(&t.m, nullptr, "m") == 0);
    CHECK(scePthreadCondInit(&t.c, nullptr, "c") == 0);
    CHECK(scePthreadSemInit(&t.s, 0, 0, "s") == 0);
    for (int i = 0; i < 100; ++i) {
        t.waiting = 0;
        Pthread a = nullptr, b = nullptr;
        CHECK(scePthreadCreate(&a, nullptr, CondWaiter, &t, "cw") == 0);
        CHECK(scePthreadCreate(&b, nullptr, SemWaiter, &t, "sw") == 0);
        while (t.waiting.load() < 2) std::this_thread::yield();
        if (i % 3 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        CHECK(scePthreadCancel(a) == 0);
        CHECK(scePthreadCancel(b) == 0);
        void* ra = nullptr;
        void* rb = nullptr;
        CHECK(scePthreadJoin(a, &ra) == 0);
        CHECK(scePthreadJoin(b, &rb) == 0);
        CHECK(ra == reinterpret_cast<void*>(1) && rb == reinterpret_cast<void*>(1));  // PTHREAD_CANCELED
        // The cleanup handler unlocked the mutex the cancelled cond waiter re-acquired.
        CHECK(scePthreadMutexTrylock(&t.m) == 0);
        CHECK(scePthreadMutexUnlock(&t.m) == 0);
    }
    scePthreadSemDestroy(&t.s);
    scePthreadCondDestroy(&t.c);
    scePthreadMutexDestroy(&t.m);
}

// scePthreadOnce from many threads at once: the initializer runs exactly once and everyone sees its effect.
std::atomic<int> g_onceRuns{0};
std::atomic<int> g_onceValue{0};
void OnceInit() {
    g_onceRuns.fetch_add(1);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    g_onceValue.store(42, std::memory_order_relaxed);
}

TEST(review_stress_once_many_threads) {
    prxtest::EnsureNativeBridge();
    Watchdog wd("once_many_threads", 60);
    for (int round = 0; round < 50; ++round) {
        g_onceRuns = 0;
        g_onceValue = 0;
        alignas(8) std::int32_t once[4] = {0, 0, 0, 0};
        std::atomic<bool> bad{false};
        std::vector<std::thread> ts;
        for (int t = 0; t < 6; ++t)
            ts.emplace_back([&] {
                CHECK(scePthreadOnce(once, OnceInit) == 0);
                if (g_onceValue.load(std::memory_order_relaxed) != 42) bad = true;
            });
        for (auto& t : ts) t.join();
        CHECK(g_onceRuns.load() == 1);
        CHECK(!bad.load());
    }
}

}  // namespace
