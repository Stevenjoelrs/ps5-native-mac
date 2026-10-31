// Wait-on-address and lock tests. Every potentially blocking test has a deadline so a lost wake-up
// shows up as a failure, not a hang.
#include <atomic>
#include <cstdint>
#include <vector>

#include "minitest.hpp"
#include "platform/sync.hpp"
#include "platform/thread.hpp"
#include "platform/time.hpp"

using namespace rt::platform;

namespace {

constexpr std::uint64_t kMs = 1000000ull;

template <class F>
struct Closure {
    F fn;
    static void Run(void* p) { static_cast<Closure*>(p)->fn(); }
};

// Runs n copies of fn on platform threads and joins them.
template <class F>
void RunThreads(int n, F fn) {
    std::vector<Closure<F>> closures(static_cast<std::size_t>(n), Closure<F>{fn});
    std::vector<Thread> threads(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        ThreadOptions o;
        o.name = "rt-test";
        if (!Thread::Create(o, &Closure<F>::Run, &closures[static_cast<std::size_t>(i)], &threads[static_cast<std::size_t>(i)]).ok()) {
            std::printf("  thread create failed\n");
            ++minitest::Failures();
        }
    }
    for (auto& t : threads) {
        if (t.joinable()) (void)t.Join();
    }
}

}  // namespace

TEST(futex32_value_mismatch_returns_immediately) {
    std::uint32_t word = 5;
    CHECK(FutexWait32(&word, 4) == WaitResult::ValueChanged);
}

TEST(futex64_value_mismatch_returns_immediately) {
    std::uint64_t word = 0x100000005ull;
    CHECK(FutexWait64(&word, 5) == WaitResult::ValueChanged);  // same low half, different high half
}

TEST(futex32_timeout_is_honoured) {
    std::uint32_t word = 0;
    const std::uint64_t start = MonotonicNanos();
    WaitResult r;
    do {
        r = FutexWait32(&word, 0, start + 20 * kMs);
    } while (r == WaitResult::Woken || r == WaitResult::Interrupted);  // spurious wake-ups allowed
    const std::uint64_t elapsed = MonotonicNanos() - start;
    CHECK(r == WaitResult::TimedOut);
    CHECK(elapsed >= 20 * kMs);
    CHECK(elapsed < 2000 * kMs);
    CHECK(FutexWait32(&word, 0, MonotonicNanos() - 1) == WaitResult::TimedOut);  // past deadline
}

TEST(futex64_timeout_is_honoured) {
    std::uint64_t word = 0;
    const std::uint64_t start = MonotonicNanos();
    WaitResult r;
    do {
        r = FutexWait64(&word, 0, start + 20 * kMs);
    } while (r == WaitResult::Woken || r == WaitResult::Interrupted);
    CHECK(r == WaitResult::TimedOut);
    CHECK(MonotonicNanos() - start >= 20 * kMs);
}

template <class T, WaitResult (*Wait)(const T*, T, std::uint64_t), void (*Wake)(const T*, std::uint32_t)>
void WakeAllWaiters(T changed) {
    alignas(8) T word = 0;
    std::atomic<int> done{0};
    const std::uint64_t deadline = MonotonicNanos() + 5000 * kMs;
    auto waiter = [&] {
        while (__atomic_load_n(&word, __ATOMIC_SEQ_CST) == 0 && MonotonicNanos() < deadline) (void)Wait(&word, 0, deadline);
        done.fetch_add(1);
    };
    std::vector<Closure<decltype(waiter)>> cs(4, Closure<decltype(waiter)>{waiter});
    std::vector<Thread> ts(4);
    for (int i = 0; i < 4; ++i) REQUIRE(Thread::Create({}, &Closure<decltype(waiter)>::Run, &cs[static_cast<std::size_t>(i)], &ts[static_cast<std::size_t>(i)]).ok());
    SleepNanos(20 * kMs);  // let them block (correctness does not depend on it)
    __atomic_store_n(&word, changed, __ATOMIC_SEQ_CST);
    Wake(&word, kWakeAll);
    for (auto& t : ts) CHECK(t.Join().ok());
    CHECK(done.load() == 4);
    CHECK(MonotonicNanos() < deadline);  // nobody needed the safety deadline
}

TEST(futex32_wake_all) { WakeAllWaiters<std::uint32_t, FutexWait32, FutexWake32>(1u); }
TEST(futex64_wake_all_high_half_change) {
    // Only the high half changes: a 32-bit futex on the low half would miss this.
    WakeAllWaiters<std::uint64_t, FutexWait64, FutexWake64>(1ull << 40);
}

TEST(futex64_ping_pong_no_lost_wakeups) {
    alignas(8) std::uint64_t turn = 0;
    constexpr std::uint64_t kRounds = 2000;
    const std::uint64_t deadline = MonotonicNanos() + 20000 * kMs;
    std::atomic<bool> timed_out{false};
    // Both halves of the word change on every move, so a waiter keyed on either half alone would
    // still be correct; the 64-bit compare is what is under test.
    auto encode = [](std::uint64_t x) { return (x << 32) | x; };
    auto player = [&](std::uint64_t parity) {
        for (std::uint64_t i = parity; i < 2 * kRounds; i += 2) {
            for (;;) {
                const std::uint64_t v = __atomic_load_n(&turn, __ATOMIC_ACQUIRE);
                if (v == encode(i)) break;
                if (MonotonicNanos() >= deadline) {
                    timed_out = true;
                    return;
                }
                (void)FutexWait64(&turn, v, deadline);
            }
            __atomic_store_n(&turn, encode(i + 1), __ATOMIC_RELEASE);
            FutexWake64(&turn, 1);
        }
    };
    auto even = [&] { player(0); };
    auto odd = [&] { player(1); };
    Closure<decltype(even)> ce{even};
    Closure<decltype(odd)> co{odd};
    Thread a, b;
    REQUIRE(Thread::Create({}, &Closure<decltype(even)>::Run, &ce, &a).ok());
    REQUIRE(Thread::Create({}, &Closure<decltype(odd)>::Run, &co, &b).ok());
    CHECK(a.Join().ok());
    CHECK(b.Join().ok());
    CHECK(!timed_out.load());
    CHECK(turn == encode(2 * kRounds));
}

TEST(unfair_lock_mutual_exclusion) {
    UnfairLock lock;
    std::uint64_t counter = 0;
    RunThreads(4, [&] {
        for (int i = 0; i < 20000; ++i) {
            lock.Lock();
            lock.AssertOwned();
            ++counter;
            lock.Unlock();
        }
    });
    CHECK(counter == 80000);
    CHECK(lock.TryLock());
    CHECK(!lock.TryLock());
    lock.Unlock();
}

TEST(futex_mutex_mutual_exclusion_and_timed_lock) {
    FutexMutex m;
    std::uint64_t counter = 0;
    RunThreads(4, [&] {
        for (int i = 0; i < 20000; ++i) {
            m.Lock();
            ++counter;
            m.Unlock();
        }
    });
    CHECK(counter == 80000);

    m.Lock();
    std::atomic<int> result{-1};
    std::uint64_t waited = 0;
    auto contender = [&] {
        const std::uint64_t start = MonotonicNanos();
        result = m.TryLockUntil(start + 30 * kMs) ? 1 : 0;
        waited = MonotonicNanos() - start;
    };
    Closure<decltype(contender)> cc{contender};
    Thread t;
    REQUIRE(Thread::Create({}, &Closure<decltype(contender)>::Run, &cc, &t).ok());
    CHECK(t.Join().ok());
    CHECK(result.load() == 0);
    CHECK(waited >= 30 * kMs);
    m.Unlock();
    CHECK(m.TryLockUntil(MonotonicNanos() + 30 * kMs));
    m.Unlock();
}

TEST(futex_mutex_timed_lock_acquires_when_released) {
    FutexMutex m;
    m.Lock();
    std::atomic<int> result{-1};
    auto contender = [&] { result = m.TryLockUntil(MonotonicNanos() + 5000 * kMs) ? 1 : 0; if (result == 1) m.Unlock(); };
    Closure<decltype(contender)> cc{contender};
    Thread t;
    REQUIRE(Thread::Create({}, &Closure<decltype(contender)>::Run, &cc, &t).ok());
    SleepNanos(20 * kMs);
    m.Unlock();
    CHECK(t.Join().ok());
    CHECK(result.load() == 1);
}

TEST(semaphore_counts_and_times_out) {
    Semaphore s(2);
    CHECK(s.TryWait());
    CHECK(s.TryWait());
    CHECK(!s.TryWait());
    const std::uint64_t start = MonotonicNanos();
    CHECK(!s.WaitUntil(start + 20 * kMs));
    CHECK(MonotonicNanos() - start >= 20 * kMs);
    CHECK(s.Post(3));
    CHECK(s.Value() == 3);
    CHECK(s.WaitUntil(MonotonicNanos() + 20 * kMs));
    CHECK(s.Value() == 2);
}

TEST(semaphore_producer_consumer) {
    Semaphore items(0);
    std::atomic<std::uint64_t> consumed{0};
    constexpr int kPerProducer = 5000;
    std::atomic<bool> timed_out{false};
    auto consumer = [&] {
        for (int i = 0; i < kPerProducer; ++i) {
            if (!items.WaitUntil(MonotonicNanos() + 10000 * kMs)) {
                timed_out = true;
                return;
            }
            consumed.fetch_add(1);
        }
    };
    auto producer = [&] {
        for (int i = 0; i < kPerProducer; ++i) (void)items.Post();
    };
    Closure<decltype(consumer)> cc{consumer};
    Closure<decltype(producer)> pc{producer};
    Thread c1, c2, p1, p2;
    REQUIRE(Thread::Create({}, &Closure<decltype(consumer)>::Run, &cc, &c1).ok());
    REQUIRE(Thread::Create({}, &Closure<decltype(consumer)>::Run, &cc, &c2).ok());
    REQUIRE(Thread::Create({}, &Closure<decltype(producer)>::Run, &pc, &p1).ok());
    REQUIRE(Thread::Create({}, &Closure<decltype(producer)>::Run, &pc, &p2).ok());
    for (Thread* t : {&p1, &p2, &c1, &c2}) CHECK(t->Join().ok());
    CHECK(!timed_out.load());
    CHECK(consumed.load() == 2 * kPerProducer);
    CHECK(items.Value() == 0);
}

TEST(semaphore_post_never_wraps_the_count) {
    // Review R-0: Post() did an unchecked fetch_add, so posting past UINT32_MAX wrapped the count to a
    // small number and silently lost signals. Guest semaphores (sceKernelSignalSema) must see a failure.
    constexpr std::uint32_t kMax = ~0u;
    Semaphore s(kMax - 1);
    CHECK(!s.Post(2));
    CHECK(s.Value() == kMax - 1);
    CHECK(s.Post(1));
    CHECK(s.Value() == kMax);
    CHECK(!s.Post(1));
    CHECK(s.Value() == kMax);
    CHECK(s.TryWait());
    CHECK(s.Value() == kMax - 1);
    CHECK(s.Post(0));
}

TEST(futex_waits_with_far_future_deadline_sleep_instead_of_spinning) {
    // Review R-0: on the Linux host FutexWait64 turned (deadline - now) > INT64_MAX into a negative
    // std::chrono duration, so every wait_for returned at once and the waiter spun at 100% CPU until
    // woken. A far-future deadline must behave like "no deadline".
    for (int width = 32; width <= 64; width += 32) {
        std::uint64_t word64 = 0;
        std::uint32_t word32 = 0;
        std::atomic<std::uint64_t> cpu{0};
        std::atomic<int> result{-1};
        auto waiter = [&] {
            const std::uint64_t cpu0 = ThreadCpuNanos();
            const std::uint64_t far = (1ull << 63) + 12345;
            WaitResult r;
            do {
                r = width == 64 ? FutexWait64(&word64, 0, far) : FutexWait32(&word32, 0, far);
            } while (r == WaitResult::Interrupted ||
                     (r == WaitResult::Woken && __atomic_load_n(&word64, __ATOMIC_SEQ_CST) == 0 &&
                      __atomic_load_n(&word32, __ATOMIC_SEQ_CST) == 0));
            cpu = ThreadCpuNanos() - cpu0;
            result = static_cast<int>(r);
        };
        Closure<decltype(waiter)> wc{waiter};
        Thread t;
        REQUIRE(Thread::Create({}, &Closure<decltype(waiter)>::Run, &wc, &t).ok());
        SleepNanos(150 * kMs);
        __atomic_store_n(&word64, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&word32, 1u, __ATOMIC_SEQ_CST);
        FutexWake64(&word64, kWakeAll);
        FutexWake32(&word32, kWakeAll);
        CHECK(t.Join().ok());
        CHECK(result.load() == static_cast<int>(WaitResult::Woken) ||
              result.load() == static_cast<int>(WaitResult::ValueChanged));
        std::printf("  width %d: waiter used %llu us of CPU\n", width,
                    static_cast<unsigned long long>(cpu.load() / 1000));
        CHECK(cpu.load() < 50 * kMs);  // a spinning waiter burns ~150 ms here
    }
}
