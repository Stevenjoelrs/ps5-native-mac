// libkernel Time (port of AnyPS5 Time/Time.cpp): TSC on the arm64 counter, one monotonic base, CPU clocks.
#include <atomic>
#include <thread>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include "prx/libkernel/Time/include/Time.hpp"

extern "C" {
std::uint64_t sceKernelReadTsc(void);
std::uint64_t sceKernelGetTscFrequency(void);
int* __error_nid_postfix();
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadJoin(Pthread thread, void** retval);
Pthread scePthreadSelf();
}

TEST(time_tsc_uses_host_counter_and_its_frequency) {
    CHECK(sceKernelGetTscFrequency() == rt::platform::CycleCounterFrequency());
    const std::uint64_t f = sceKernelGetTscFrequency();
    const std::uint64_t t0 = sceKernelReadTsc();
    rt::platform::SleepNanos(10000000);
    const std::uint64_t t1 = sceKernelReadTsc();
    const double seconds = static_cast<double>(t1 - t0) / static_cast<double>(f);
    CHECK(seconds >= 0.0099 && seconds < 1.0);
}

TEST(time_process_time_and_monotonic_clock_share_one_base) {
    KernelTimespec a{}, b{};
    const std::uint64_t before = rt::platform::MonotonicNanos();
    CHECK(clock_gettime_nid_postfix(4, &a) == 0);
    CHECK(clock_gettime_nid_postfix(12, &b) == 0);
    const std::uint64_t after = rt::platform::MonotonicNanos();
    const std::uint64_t an = static_cast<std::uint64_t>(a.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(a.tv_nsec);
    CHECK(an >= before && an <= after);
    CHECK(sceKernelGetProcessTimeCounterFrequency() == 1000000000ULL);
    const std::uint64_t p0 = sceKernelGetProcessTimeCounter();
    rt::platform::SleepNanos(1000000);
    CHECK(sceKernelGetProcessTimeCounter() - p0 >= 1000000);
}

TEST(time_realtime_and_second_clock) {
    KernelTimespec r{}, s{};
    CHECK(clock_gettime_nid_postfix(0, &r) == 0);
    CHECK(clock_gettime_nid_postfix(13, &s) == 0);
    CHECK(r.tv_sec > 1700000000);  // after 2023
    CHECK(s.tv_nsec == 0);
    KernelTimeval tv{};
    KernelTimezone tz{1, 1};
    CHECK(gettimeofday_nid_postfix(&tv, &tz) == 0);
    CHECK(tv.tv_sec >= r.tv_sec && tv.tv_usec < 1000000 && tz.tz_minuteswest == 0);
}

TEST(time_nanosleep_rejects_bad_request_with_guest_errno) {
    KernelTimespec bad{0, 1000000000};
    *__error_nid_postfix() = 0;
    CHECK(nanosleep_nid_postfix(&bad, nullptr) == -1);
    CHECK(*__error_nid_postfix() == 22);
    CHECK(sceKernelNanosleep(&bad, nullptr) == static_cast<int>(0x80020016));
    KernelTimespec ok{0, 1000000};
    const std::uint64_t t0 = rt::platform::MonotonicNanos();
    CHECK(sceKernelNanosleep(&ok, nullptr) == 0);
    CHECK(rt::platform::MonotonicNanos() - t0 >= 1000000);
    CHECK(sceKernelUsleep_nid_postfix(500) == 0);
}

std::atomic<int> g_cpuClock{0};
std::atomic<bool> g_spinDone{false};
void* SpinForCpu(void*) {
    g_cpuClock = GuestThreadCpuClockId(scePthreadSelf());
    volatile std::uint64_t x = 0;
    const std::uint64_t until = rt::platform::MonotonicNanos() + 30000000ULL;
    while (rt::platform::MonotonicNanos() < until) x = x + 1;
    while (!g_spinDone.load()) rt::platform::SleepNanos(100000);
    return nullptr;
}

TEST(time_cpu_clock_of_another_guest_thread) {
    prxtest::EnsureNativeBridge();
    g_cpuClock = 0;
    g_spinDone = false;
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, nullptr, SpinForCpu, nullptr, "spin") == 0);
    while (g_cpuClock.load() == 0) std::this_thread::yield();
    rt::platform::SleepNanos(40000000);
    KernelTimespec ts{};
    CHECK(clock_gettime_nid_postfix(g_cpuClock.load(), &ts) == 0);
    const std::uint64_t ns = static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
    CHECK(ns >= 5000000);  // it spun for 30 ms of wall time
    g_spinDone = true;
    CHECK(scePthreadJoin(t, nullptr) == 0);
    CHECK(clock_gettime_nid_postfix(g_cpuClock.load(), &ts) == -1);  // finished thread: EINVAL
    CHECK(*__error_nid_postfix() == 22);
    KernelTimespec own{};
    CHECK(clock_gettime_nid_postfix(14, &own) == 0);
}
