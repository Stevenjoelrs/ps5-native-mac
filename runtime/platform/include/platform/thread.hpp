// Host threads for guest threads (ABI_BRIDGE.md §6.1).
#pragma once

#include <cstddef>
#include <cstdint>

#include "platform/status.hpp"

namespace rt::platform {

// Scheduling class. macOS maps these to QoS classes; ignored on the Linux test host.
enum class ThreadQos : std::uint8_t {
    Default,
    UserInteractive,  // render / game thread
    UserInitiated,    // audio mixing, streaming that the frame waits on
    Utility,          // background loading
    Background,
};

struct ThreadOptions {
    std::size_t stack_size = 0;  // 0 = platform default; rounded up to PageSize(), min 64 KiB
    const char* name = nullptr;  // copied; truncated to the host limit (15 on Linux, 63 on macOS)
    ThreadQos qos = ThreadQos::Default;
};

using ThreadFn = void (*)(void* arg);

class Thread {
public:
    Thread() = default;
    ~Thread();  // aborts if still joinable: a guest thread must be joined or detached explicitly
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;
    Thread(Thread&& other) noexcept;
    Thread& operator=(Thread&& other) noexcept;

    static Status Create(const ThreadOptions& options, ThreadFn fn, void* arg, Thread* out);
    Status Join();
    Status Detach();
    bool joinable() const { return joinable_; }
    // Changes the scheduling class of this thread after it started (guest scePthreadSetprio). macOS can
    // only retune the calling thread; another thread returns Err::Unsupported and keeps its class.
    Status SetQos(ThreadQos qos);

private:
    std::uintptr_t handle_ = 0;  // pthread_t
    bool joinable_ = false;
};

// Kernel-level id of the calling thread (gettid / pthread_threadid_np); unique while it runs.
std::uint64_t CurrentThreadId();

// Name the calling thread (both hosts only allow naming yourself portably).
void SetCurrentThreadName(const char* name);

// Retunes the calling thread's scheduling class (macOS QoS). No-op on the Linux test host.
void SetCurrentThreadQos(ThreadQos qos);

// PS5 CPU masks are advisory for us. Linux applies them; macOS returns Err::Unsupported (Apple Silicon
// has no hard affinity) and callers treat that as success.
Status SetCurrentThreadAffinityHint(std::uint64_t cpu_mask);

void YieldThread();

struct StackRange {
    std::uint64_t low = 0;   // lowest usable address
    std::uint64_t high = 0;  // one past the highest address (initial stack pointer side)
};
Status CurrentThreadStack(StackRange* out);

}  // namespace rt::platform
