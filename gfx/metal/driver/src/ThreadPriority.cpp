#include "prx/libSceAgcDriver/Execution/include/ThreadPriority.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <cstdio>
#include <pthread.h>
#include <pthread/qos.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>

namespace AgcDriver {

ThreadPriorityMode ParseThreadPriorityMode(const char* text) {
    if (text == nullptr || *text == '\0' || std::strcmp(text, "off") == 0) return ThreadPriorityMode::Off;
    if (std::strcmp(text, "high") == 0) return ThreadPriorityMode::High;
    if (std::strcmp(text, "rt") == 0) return ThreadPriorityMode::Realtime;
    throw std::invalid_argument(std::string("APS5_THREAD_PRIORITY=") + text + " is not off, high or rt");
}

RealtimePlan PlanRealtime(std::uint32_t priority, const std::optional<RtkitLimits>&, RttimeLimit, std::uint64_t) {
    (void)priority;
    return {"Darwin Metal backend does not expose Linux RTKit/RLIMIT_RTTIME", std::nullopt};
}

// perf (GX-QOS): on Darwin the queue workers (the frame-rate-critical command processors) run at
// QOS_CLASS_USER_INTERACTIVE so the scheduler keeps them on performance cores; at the default QoS they shared
// 4 P-cores with the Wwise poll loop and render-thread yield spins and could be pushed to efficiency cores.
// APS5_THREAD_PRIORITY unset, "high" or "rt": user-interactive; "off": leave the default QoS.
// APS5_THREAD_PRIORITY=rt (GX-QOS-RT): additionally a Mach time-constraint policy, the real-time class audio and
// game render threads use. At user-interactive QoS alone the command processor still ran on the efficiency cores
// ~77% of the time on the M5 (4 P + 6 E) while other apps loaded the P-cores; a time-constraint thread is
// scheduled ahead of every timeshare thread. Period 16.7 ms, computation 12 ms, constraint 16.7 ms, preemptible.
void RaiseWorkerThreadPriority(const char* role) {
    const char* text = std::getenv("APS5_THREAD_PRIORITY");
    const auto mode = text == nullptr ? ThreadPriorityMode::High : ParseThreadPriorityMode(text);
    if (mode == ThreadPriorityMode::Off) return;
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) != 0)
        std::fprintf(stderr, "[agc] could not raise the QoS of the %s thread\n", role ? role : "worker");
    if (mode != ThreadPriorityMode::Realtime) return;
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    const auto toAbs = [&](double ms) { return static_cast<std::uint32_t>(ms * 1e6 * timebase.denom / timebase.numer); };
    thread_time_constraint_policy_data_t policy{};
    policy.period = toAbs(16.7);
    policy.computation = toAbs(12.0);
    policy.constraint = toAbs(16.7);
    policy.preemptible = 1;
    const auto kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    std::fprintf(stderr, "[agc] %s thread: time-constraint policy %s (kr %d)\n", role ? role : "worker", kr == KERN_SUCCESS ? "set" : "REFUSED", kr);
}

}  // namespace AgcDriver
