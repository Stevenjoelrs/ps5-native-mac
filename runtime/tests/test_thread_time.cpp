// Thread and clock tests.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <set>
#include <vector>

#include <csignal>

#include <sys/wait.h>
#include <unistd.h>

#include "minitest.hpp"
#include "platform/memory.hpp"
#include "platform/thread.hpp"
#include "platform/time.hpp"

#if defined(__linux__)
#include <pthread.h>
#endif

using namespace rt::platform;

namespace {

constexpr std::uint64_t kMs = 1000000ull;

struct Probe {
    std::uint64_t id = 0;
    StackRange stack;
    std::uint64_t local_address = 0;
    bool stack_ok = false;
    char name[64] = {};
    std::uint64_t ran = 0;
};

void ProbeMain(void* p) {
    auto* probe = static_cast<Probe*>(p);
    // Frame address, not &local: ASan's fake stacks put locals on the heap.
    probe->local_address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)));
    probe->id = CurrentThreadId();
    probe->stack_ok = CurrentThreadStack(&probe->stack).ok();
#if defined(__linux__) || defined(__APPLE__)
    pthread_getname_np(pthread_self(), probe->name, sizeof probe->name);
#endif
    probe->ran = 1;
}

}  // namespace

TEST(thread_runs_with_requested_stack_and_name) {
    Probe probe;
    ThreadOptions o;
    o.stack_size = 1024 * 1024 + 123;  // rounded up to a page
    o.name = "rt-probe-thread";
    o.qos = ThreadQos::UserInteractive;
    Thread t;
    REQUIRE(Thread::Create(o, &ProbeMain, &probe, &t).ok());
    CHECK(t.joinable());
    REQUIRE(t.Join().ok());
    CHECK(!t.joinable());
    CHECK(probe.ran == 1);
    CHECK(probe.stack_ok);
    CHECK(probe.stack.low < probe.local_address && probe.local_address < probe.stack.high);
    CHECK(probe.stack.high - probe.stack.low >= 1024 * 1024);
    CHECK(std::strncmp(probe.name, "rt-probe-thread", 15) == 0);
    CHECK(probe.id != 0 && probe.id != CurrentThreadId());
}

TEST(thread_ids_are_distinct) {
    std::vector<Probe> probes(8);
    std::vector<Thread> threads(8);
    for (std::size_t i = 0; i < probes.size(); ++i) REQUIRE(Thread::Create({}, &ProbeMain, &probes[i], &threads[i]).ok());
    for (auto& t : threads) CHECK(t.Join().ok());
    std::set<std::uint64_t> ids;
    for (auto& p : probes) ids.insert(p.id);
    CHECK(ids.size() == probes.size());
}

TEST(thread_detach_and_misuse) {
    std::atomic<int> flag{0};
    struct Ctx {
        std::atomic<int>* flag;
    } ctx{&flag};
    Thread t;
    REQUIRE(Thread::Create({}, [](void* p) { static_cast<Ctx*>(p)->flag->store(1); }, &ctx, &t).ok());
    CHECK(t.Detach().ok());
    CHECK(!t.joinable());
    CHECK(t.Join().err == Err::Invalid);
    CHECK(t.Detach().err == Err::Invalid);
    const std::uint64_t deadline = MonotonicNanos() + 5000 * kMs;
    while (flag.load() == 0 && MonotonicNanos() < deadline) YieldThread();
    CHECK(flag.load() == 1);
    Thread none;
    CHECK(Thread::Create({}, nullptr, nullptr, &none).err == Err::Invalid);
}

TEST(main_thread_stack_contains_locals) {
    StackRange r;
    REQUIRE(CurrentThreadStack(&r).ok());
    const auto a = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)));
    CHECK(r.low < a && a < r.high);
}

TEST(affinity_hint) {
    const Status s = SetCurrentThreadAffinityHint(1);
#if defined(__APPLE__)
    CHECK(s.err == Err::Unsupported);
#else
    CHECK(s.ok());
    // Restore: allow every CPU we may have.
    (void)SetCurrentThreadAffinityHint(~0ull);
#endif
    CHECK(SetCurrentThreadAffinityHint(0).err == Err::Invalid);
}

TEST(monotonic_clock_is_monotonic_and_sleep_is_long_enough) {
    std::uint64_t prev = MonotonicNanos();
    bool monotonic = true;
    for (int i = 0; i < 100000; ++i) {
        const std::uint64_t now = MonotonicNanos();
        monotonic = monotonic && now >= prev;
        prev = now;
    }
    CHECK(monotonic);
    const std::uint64_t start = MonotonicNanos();
    SleepNanos(15 * kMs);
    const std::uint64_t slept = MonotonicNanos() - start;
    CHECK(slept >= 15 * kMs);
    CHECK(slept < 1000 * kMs);
}

TEST(realtime_clock_is_after_2025) {
    CHECK(RealtimeNanos() > 1735689600ull * 1000000000ull);  // 2025-01-01T00:00:00Z
}

TEST(thread_cpu_clock_advances_with_work) {
    const std::uint64_t start = ThreadCpuNanos();
    volatile std::uint64_t sink = 0;
    for (std::uint64_t i = 0; i < 20000000; ++i) sink = sink + i;
    CHECK(ThreadCpuNanos() > start);
}

TEST(cycle_counter_frequency_matches_monotonic_clock) {
    const std::uint64_t freq = CycleCounterFrequency();
    CHECK(freq >= 1000000ull);  // >= 1 MHz (Apple Silicon: 24 MHz; typical arm64 Linux: 25 MHz-1 GHz)
    const std::uint64_t c0 = ReadCycleCounter();
    const std::uint64_t t0 = MonotonicNanos();
    SleepNanos(50 * kMs);
    const std::uint64_t c1 = ReadCycleCounter();
    const std::uint64_t t1 = MonotonicNanos();
    REQUIRE(c1 > c0 && t1 > t0);
    const double measured = static_cast<double>(c1 - c0) * 1e9 / static_cast<double>(t1 - t0);
    const double ratio = measured / static_cast<double>(freq);
    std::printf("  counter %llu Hz, measured %.0f Hz (ratio %.4f)\n", static_cast<unsigned long long>(freq), measured, ratio);
    CHECK(ratio > 0.98 && ratio < 1.02);
}

TEST(sleep_with_huge_duration_does_not_return_early) {
    // Review R-0: the Linux SleepNanos computed MonotonicNanos() + ns, which wrapped for huge ns and
    // returned immediately. A guest asking for a very long sleep must actually sleep.
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        SleepNanos(~0ull);
        _exit(0);  // reached only if the sleep returned early
    }
    REQUIRE(pid > 0);
    SleepNanos(200 * kMs);
    int status = 0;
    const pid_t done = waitpid(pid, &status, WNOHANG);
    CHECK(done == 0);  // still sleeping
    kill(pid, SIGKILL);
    (void)waitpid(pid, &status, 0);
}
