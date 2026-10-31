// Clocks for sceKernelGetProcessTime, sceKernelReadTsc, clock_gettime and timed waits.
#pragma once

#include <cstdint>

namespace rt::platform {

// Monotonic nanoseconds since an arbitrary origin (never jumps; includes time asleep is NOT
// guaranteed — macOS mach_absolute_time stops during system sleep, Linux CLOCK_MONOTONIC too).
std::uint64_t MonotonicNanos();

// Wall-clock nanoseconds since the Unix epoch.
std::uint64_t RealtimeNanos();

// CPU time consumed by the calling thread.
std::uint64_t ThreadCpuNanos();

// The fastest monotonic counter (arm64 CNTVCT_EL0 / mach_absolute_time) and its exact frequency.
// Replaces AnyPS5's __rdtsc() in sceKernelReadTsc / sceKernelGetTscFrequency.
std::uint64_t ReadCycleCounter();
std::uint64_t CycleCounterFrequency();

// Sleep at least ns nanoseconds (restarts after signals).
void SleepNanos(std::uint64_t ns);

}  // namespace rt::platform
