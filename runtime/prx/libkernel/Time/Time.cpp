// Ported from AnyPS5 core/libs/prx/libkernel/Time/Time.cpp (GPL-2.0, commit 5507642).
// Native macOS arm64 port:
//  * sceKernelReadTsc = platform::ReadCycleCounter (arm64 CNTVCT_EL0, 24 MHz on Apple Silicon) and
//    sceKernelGetTscFrequency = its exact frequency (AnyPS5: __rdtsc() and a 20 ms calibration sleep). Games
//    divide TSC deltas by the reported frequency, so a different rate than the PS5's is correct by design.
//  * All guest monotonic clocks (sceKernelGetProcessTime*, clock_gettime MONOTONIC/UPTIME*) use
//    platform::MonotonicNanos, the same base as TimedWait, so guest-computed relative deadlines agree with
//    the waits that consume them; CLOCK_REALTIME* use platform::RealtimeNanos; the calling thread's CPU clock
//    uses platform::ThreadCpuNanos. Windows timer code removed.
#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"
#include "prx/libkernel/Pthread/include/Cancel.hpp"

#include "prx/libc/include/General.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#include <stdexcept>
#include <string>
#include <system_error>

#include <time.h>
#include <sys/time.h>
#include <sys/times.h>
#include <unistd.h>

#include "platform/time.hpp"

extern "C" int* APS5_VABI __error_nid_postfix();

static constexpr int GUEST_EFAULT = 14;
static constexpr int GUEST_EINVAL = 22;
static constexpr int GUEST_CLOCK_REALTIME = 0;
static constexpr int GUEST_CLOCK_THREAD_CPUTIME_ID = 14;

static bool IsCpuClock(int clockId) {
    const auto bits = static_cast<std::uint32_t>(clockId);
    if ((bits & CPU_CLOCK_BIT) == 0)
        return false;
    if ((bits & CPU_CLOCK_PROCESS_BIT) != 0)
        throw std::runtime_error("clock: unsupported process CPU clock_id " + std::to_string(clockId));
    return true;
}

static std::uint64_t RawMonotonicNanos() {
    return rt::platform::MonotonicNanos();
}

// Debug aid: APS5_TIME_SCALE=<factor> slows (or speeds) the guest's monotonic clocks and TSC, so a
// title running far below its frame rate sees plausible frame times. Sleeps still take real time.
static double TimeScale() {
    static const double scale = [] {
        const char* value = std::getenv("APS5_TIME_SCALE");
        const double parsed = value ? std::strtod(value, nullptr) : 1.0;
        return parsed > 0.0 ? parsed : 1.0;
    }();
    return scale;
}

static std::uint64_t ClockOrigin() {
    static const std::uint64_t origin = RawMonotonicNanos();
    return origin;
}

static std::uint64_t GetMonotonicNanos() {
    if (TimeScale() == 1.0) return RawMonotonicNanos();
    const auto origin = ClockOrigin();
    const auto raw = RawMonotonicNanos();
    return origin + static_cast<std::uint64_t>(static_cast<double>(raw - origin) * TimeScale());
}

static std::uint64_t GetStartNanos() {
    static const std::uint64_t start = GetMonotonicNanos();
    return start;
}

static const std::uint64_t g_processStart = GetStartNanos();


extern "C" {

std::uint64_t APS5_VABI sceKernelGetProcessTime() {
    const std::uint64_t start = GetStartNanos();
    return (GetMonotonicNanos() - start) / 1000ULL;
}

std::uint64_t APS5_VABI sceKernelGetProcessTimeCounter() {
    const std::uint64_t start = GetStartNanos();
    return GetMonotonicNanos() - start;
}

std::uint64_t APS5_VABI sceKernelGetProcessTimeCounterFrequency() {
    return 1000000000ULL;
}

// Debug aid: APS5_TRACE_USLEEP reports every 2000 calls which guest call sites sleep, so a CPU
// thread polling for GPU or I/O completion can be found (offsets are relative to the executable).
static void TraceSleep(const void* caller, std::uint64_t microseconds) {
    static const bool enabled = std::getenv("APS5_TRACE_USLEEP") != nullptr;
    if (!enabled) return;
    static std::mutex mutex;
    static std::unordered_map<std::uintptr_t, std::pair<std::uint64_t, std::uint64_t>> sites;
    static std::uint64_t calls = 0;
    std::lock_guard lock(mutex);
    auto& site = sites[reinterpret_cast<std::uintptr_t>(caller)];
    ++site.first;
    site.second += microseconds;
    if (++calls % 2000 != 0) return;
    const std::uintptr_t image = 0;
    std::vector<std::pair<std::uintptr_t, std::pair<std::uint64_t, std::uint64_t>>> hot(sites.begin(), sites.end());
    std::sort(hot.begin(), hot.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    std::fprintf(stderr, "[usleep] %llu calls:", static_cast<unsigned long long>(calls));
    for (std::size_t i = 0; i < hot.size() && i < 6; ++i) std::fprintf(stderr, " exe+0x%llx x%llu (%llu us)", static_cast<unsigned long long>(hot[i].first - image), static_cast<unsigned long long>(hot[i].second.first), static_cast<unsigned long long>(hot[i].second.second));
    std::fprintf(stderr, "\n");
}

void KernelTraceWait_nid_postfix(const char* kind, const void* caller, std::uint64_t waitedNanos, bool timedOut) {
    static const bool enabled = std::getenv("APS5_TRACE_WAITS") != nullptr;
    if (!enabled) return;
    struct Site { std::uint64_t calls = 0; std::uint64_t timeouts = 0; std::uint64_t nanos = 0; std::uint64_t longest = 0; unsigned long lastThread = 0; };
    static std::mutex mutex;
    static std::unordered_map<std::string, Site> sites;
    static std::uint64_t lastReport = 0;
    char key[96];
    const std::uintptr_t image = 0;
    const unsigned long thread = 0;
    std::snprintf(key, sizeof(key), "%s exe+0x%llx", kind, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(caller) - image));
    std::lock_guard lock(mutex);
    auto& site = sites[key];
    ++site.calls;
    site.timeouts += timedOut ? 1u : 0u;
    site.nanos += waitedNanos;
    site.longest = std::max(site.longest, waitedNanos);
    site.lastThread = thread;
    const auto now = GetMonotonicNanos();
    if (lastReport == 0) lastReport = now;
    if (now - lastReport < 3000000000ULL) return;
    lastReport = now;
    std::vector<std::pair<std::string, Site>> hot(sites.begin(), sites.end());
    std::sort(hot.begin(), hot.end(), [](const auto& a, const auto& b) { return a.second.nanos > b.second.nanos; });
    std::fprintf(stderr, "[waits]");
    for (std::size_t i = 0; i < hot.size() && i < 8; ++i) {
        const auto& s = hot[i].second;
        std::fprintf(stderr, " | %s x%llu %.1fs (avg %.1f ms, max %.0f ms, %llu timeouts, tid %lu)", hot[i].first.c_str(), static_cast<unsigned long long>(s.calls), s.nanos / 1e9, s.nanos / 1e6 / static_cast<double>(s.calls), s.longest / 1e6, static_cast<unsigned long long>(s.timeouts), s.lastThread);
    }
    std::fprintf(stderr, "\n");
    for (auto& [name, s] : sites) s = Site{};
}

static void CancellableSleep(std::uint64_t nanos) {
    ThreadCancel::Check();
    TimedWait::SleepNanos(nanos);
    ThreadCancel::Check();
}

int APS5_VABI sceKernelUsleep_nid_postfix(KernelUseconds microseconds) {
    TraceSleep(__builtin_return_address(0), microseconds);
    CancellableSleep(static_cast<std::uint64_t>(microseconds) * 1000ULL);
    return 0;
}

static int SleepForRequest(const KernelTimespec* rqtp) {
    constexpr int guestFault = 14;
    constexpr int guestInvalid = 22;
    if (rqtp == nullptr) return guestFault;
    if (rqtp->tv_nsec < 0 || rqtp->tv_nsec >= 1000000000LL) return guestInvalid;
    if (rqtp->tv_sec >= 0) {
        CancellableSleep(static_cast<std::uint64_t>(rqtp->tv_sec) * 1000000000ULL +
                         static_cast<std::uint64_t>(rqtp->tv_nsec));
    }
    return 0;
}

int APS5_VABI sceKernelNanosleep(const KernelTimespec* rqtp, KernelTimespec* rmtp) {
    const int error = SleepForRequest(rqtp);
    return error == 0 ? 0 : SceKernelError(error);
}

int APS5_VABI nanosleep_nid_postfix(const KernelTimespec* rqtp, KernelTimespec* rmtp) {
    const int error = SleepForRequest(rqtp);
    if (error == 0) return 0;
    *__error_nid_postfix() = error;
    return -1;
}

int APS5_VABI _nanosleep_nid_postfix(const KernelTimespec* rqtp, KernelTimespec* rmtp) {
    return nanosleep_nid_postfix(rqtp, rmtp);
}

int APS5_VABI usleep_nid_postfix(KernelUseconds microseconds) {
    CancellableSleep(static_cast<std::uint64_t>(microseconds) * 1000ULL);
    return 0;
}

static std::uint64_t ClockTicksPerSecond() {
    const long rate = sysconf(_SC_CLK_TCK);
    if (rate <= 0)
        throw std::runtime_error("clock_gettime: sysconf(_SC_CLK_TCK) reported no clock tick rate");
    return static_cast<std::uint64_t>(rate);
}

static std::uint64_t ProcessCpuNanos(bool countSystem) {
    struct tms usage{};
    errno = 0;
    if (times(&usage) == static_cast<clock_t>(-1) && errno != 0)
        throw std::system_error(errno, std::generic_category(), "clock_gettime: times failed");
    const std::uint64_t rate = ClockTicksPerSecond();
    const std::uint64_t ticks = static_cast<std::uint64_t>(usage.tms_utime) + (countSystem ? static_cast<std::uint64_t>(usage.tms_stime) : 0ULL);
    return ticks / rate * 1000000000ULL + ticks % rate * 1000000000ULL / rate;
}

static std::uint64_t ProcessCpuResolutionNanos() {
    const std::uint64_t rate = ClockTicksPerSecond();
    return (1000000000ULL + rate - 1ULL) / rate;
}

int APS5_VABI clock_gettime_nid_postfix(int clockId, KernelTimespec* tp) {
    if (tp == nullptr) {
        APS5_INVALID_ARG_EX;
    }
    if (IsCpuClock(clockId)) {
        std::uint64_t nanos = 0;
        if (!GuestThreadCpuNanos(static_cast<int>(static_cast<std::uint32_t>(clockId) & CPU_CLOCK_ID_MASK), &nanos)) {
            *__error_nid_postfix() = GUEST_EINVAL;
            return -1;
        }
        tp->tv_sec = static_cast<std::int64_t>(nanos / 1000000000ULL);
        tp->tv_nsec = static_cast<std::int64_t>(nanos % 1000000000ULL);
        return 0;
    }
    if (clockId == 1 || clockId == 2) {
        const std::uint64_t nanos = ProcessCpuNanos(clockId == 2);
        tp->tv_sec = static_cast<std::int64_t>(nanos / 1000000000ULL);
        tp->tv_nsec = static_cast<std::int64_t>(nanos % 1000000000ULL);
        return 0;
    }
    std::uint64_t nanos = 0;
    switch (clockId) {
        case 0:   // CLOCK_REALTIME
        case 9:   // CLOCK_REALTIME_PRECISE
        case 10:  // CLOCK_REALTIME_FAST
        case 13:  // CLOCK_SECOND
            nanos = rt::platform::RealtimeNanos();
            break;
        case 4:   // CLOCK_MONOTONIC
        case 5:   // CLOCK_UPTIME
        case 7:   // CLOCK_UPTIME_PRECISE
        case 8:   // CLOCK_UPTIME_FAST
        case 11:  // CLOCK_MONOTONIC_PRECISE
        case 12:  // CLOCK_MONOTONIC_FAST
            nanos = RawMonotonicNanos();
            break;
        case 14:  // CLOCK_THREAD_CPUTIME_ID
            nanos = rt::platform::ThreadCpuNanos();
            break;
        case 15: {  // CLOCK_PROCESS_CPUTIME_ID (POSIX; present on macOS >= 10.12)
            struct timespec ts{};
            if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
                throw std::system_error(errno, std::generic_category(), "clock_gettime(CLOCK_PROCESS_CPUTIME_ID)");
            nanos = static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
            break;
        }
        default:
            throw std::runtime_error(std::string(__func__) + ": unsupported clock_id " + std::to_string(clockId));
    }
    tp->tv_sec = static_cast<std::int64_t>(nanos / 1000000000ULL);
    tp->tv_nsec = clockId == 13 ? 0 : static_cast<std::int64_t>(nanos % 1000000000ULL);
    return 0;
}

int APS5_VABI gettimeofday_nid_postfix(KernelTimeval* tv, KernelTimezone* tz) {
    KernelTimeval ignoredTime{};
    if (tv == nullptr) tv = &ignoredTime;
    const std::uint64_t nanos = rt::platform::RealtimeNanos();
    tv->tv_sec = static_cast<std::int64_t>(nanos / 1000000000ULL);
    tv->tv_usec = static_cast<std::int64_t>((nanos % 1000000000ULL) / 1000ULL);
    if (tz != nullptr) {
        tz->tz_minuteswest = 0;
        tz->tz_dsttime = 0;
    }
    return 0;
}

int APS5_VABI clock_getres_nid_postfix(int clockId, KernelTimespec* res) {
    if (res == nullptr) return 0;
    if (IsCpuClock(clockId))
        return clock_getres_nid_postfix(GUEST_CLOCK_THREAD_CPUTIME_ID, res);
    if (clockId == 1 || clockId == 2) {
        const std::uint64_t nanos = ProcessCpuResolutionNanos();
        res->tv_sec = static_cast<std::int64_t>(nanos / 1000000000ULL);
        res->tv_nsec = static_cast<std::int64_t>(nanos % 1000000000ULL);
        return 0;
    }
    if (clockId == 13) {
        res->tv_sec = 1;
        res->tv_nsec = 0;
        return 0;
    }
    clockid_t nativeId;
    switch (clockId) {
        case 0:
        case 9:
            nativeId = CLOCK_REALTIME;
            break;
        case 10:
#ifdef CLOCK_REALTIME_COARSE
            nativeId = CLOCK_REALTIME_COARSE;
#else
            nativeId = CLOCK_REALTIME;
#endif
            break;
        case 4:
        case 7:
        case 11:
            nativeId = CLOCK_MONOTONIC;
            break;
        case 5:
        case 8:
        case 12:
            nativeId = CLOCK_MONOTONIC;
            break;
        case 14:
            nativeId = CLOCK_THREAD_CPUTIME_ID;
            break;
        case 15:
            nativeId = CLOCK_PROCESS_CPUTIME_ID;
            break;
        default:
            throw std::runtime_error(std::string(__func__) + ": unsupported clock_id " + std::to_string(clockId));
    }
    struct timespec ts{};
    if (clock_getres(nativeId, &ts) != 0) {
        return -1;
    }
    res->tv_sec = static_cast<std::int64_t>(ts.tv_sec);
    res->tv_nsec = static_cast<std::int64_t>(ts.tv_nsec);
    return 0;
}

int APS5_VABI clock_settime_nid_postfix(int clockId, const KernelTimespec* tp) {
    if (tp == nullptr) {
        *__error_nid_postfix() = GUEST_EFAULT;
        return -1;
    }
    if (clockId != GUEST_CLOCK_REALTIME || tp->tv_nsec < 0 || tp->tv_nsec >= 1000000000 || tp->tv_sec < 0) {
        *__error_nid_postfix() = GUEST_EINVAL;
        return -1;
    }
    char requested[48];
    std::snprintf(requested, sizeof(requested), "%lld.%09lld", static_cast<long long>(tp->tv_sec), static_cast<long long>(tp->tv_nsec));
    throw std::runtime_error(std::string("clock_settime: setting CLOCK_REALTIME to ") + requested + " is not supported, the host clock is not changed");
}

// ---------------------------------------------------------------------------
// Moved as-is (not yet implemented) from the monolithic libkernel/Export.cpp.
// ---------------------------------------------------------------------------

// The sce* clock calls share the POSIX implementations above. The console clock is kept in UTC:
// the time zone reported here and by gettimeofday has no offset and no daylight saving.
static constexpr int SceKernelErrorEfault = static_cast<int>(0x8002000e);

int APS5_VABI sceKernelClockGetres(KernelClockid clock_id, KernelTimespec* tp) {
    if (tp == nullptr) return SceKernelErrorEfault;
    if (clock_getres_nid_postfix(static_cast<int>(clock_id), tp) != 0) return SceKernelError(*__error_nid_postfix());
    return 0;
}

int APS5_VABI sceKernelClockGettime(KernelClockid clock_id, KernelTimespec* tp) {
    if (tp == nullptr) return SceKernelErrorEfault;
    if (clock_gettime_nid_postfix(static_cast<int>(clock_id), tp) != 0) return SceKernelError(*__error_nid_postfix());
    return 0;
}

int APS5_VABI sceKernelConvertLocaltimeToUtc(int64_t local_time, int64_t reserved, int64_t* utc_time, KernelTimesec* timezone, int32_t* dst_seconds) {
    (void)reserved;
    if (utc_time != nullptr) *utc_time = local_time;
    if (timezone != nullptr) *timezone = {local_time, 0u, 0u};
    if (dst_seconds != nullptr) *dst_seconds = 0;
    return 0;
}

int APS5_VABI sceKernelConvertUtcToLocaltime(int64_t utc_time, int64_t* local_time, KernelTimesec* st, int32_t* dst_sec) {
    if (local_time != nullptr) *local_time = utc_time;
    if (st != nullptr) *st = {utc_time, 0u, 0u};
    if (dst_sec != nullptr) *dst_sec = 0;
    return 0;
}

int APS5_VABI sceKernelGettimeofday(KernelTimeval* tp) {
    if (tp == nullptr) return SceKernelErrorEfault;
    return gettimeofday_nid_postfix(tp, nullptr);
}

int APS5_VABI sceKernelGettimezone(KernelTimezone* tz) {
    if (tz == nullptr) return SceKernelErrorEfault;
    *tz = {0, 0};
    return 0;
}

uint64_t APS5_VABI sceKernelReadTsc(void) {
    if (TimeScale() == 1.0) return rt::platform::ReadCycleCounter();
    static const std::uint64_t origin = rt::platform::ReadCycleCounter();
    return origin + static_cast<std::uint64_t>(static_cast<double>(rt::platform::ReadCycleCounter() - origin) * TimeScale());
}

uint64_t APS5_VABI sceKernelGetTscFrequency(void) {
    return rt::platform::CycleCounterFrequency();
}

std::int64_t APS5_VABI sceKernelGetCpuFrequency(void) {
    return static_cast<std::int64_t>(sceKernelGetTscFrequency());
}

unsigned int APS5_VABI sceKernelSleep(unsigned int seconds) {
    CancellableSleep(static_cast<std::uint64_t>(seconds) * 1000000000ULL);
    return 0;
}

}
