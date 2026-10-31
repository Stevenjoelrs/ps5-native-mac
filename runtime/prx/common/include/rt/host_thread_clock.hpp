// CPU time of *another* host thread (guest clock_gettime(CPU clock id of thread X), AnyPS5 Pthread/src/Thread.cpp).
// runtime/platform only offers the calling thread's CPU time (platform::ThreadCpuNanos); until it grows a
// per-thread variant this prx-local shim provides it: macOS thread_info(THREAD_EXTENDED_INFO) on the thread's
// Mach port (AnyPS5 used pthread_getcpuclockid, which macOS lacks), Linux pthread_getcpuclockid.
#pragma once

#include <cstdint>

namespace rt::prxhost {

struct ThreadCpuClock {
    std::uint64_t handle = 0;  // mach_port_t (macOS) or clockid_t (Linux)
};

// Binds the calling thread. Returns false (errno-style code in *error) on failure.
bool BindCurrentThreadCpuClock(ThreadCpuClock* clock, int* error);
// CPU time (user + system) of the bound thread in nanoseconds; false if the thread is gone.
bool ReadThreadCpuNanos(const ThreadCpuClock& clock, std::uint64_t* nanos);

}  // namespace rt::prxhost
