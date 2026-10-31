// Process-wide support for the ported prx libraries (native macOS arm64 build).
//
// NotImplemented_nid_no_patch: AnyPS5 core/libs/prx/libc/src/General.cpp:515 throws std::runtime_error;
// here it aborts, because a C++ exception thrown into recompiled guest frames cannot be caught or unwound
// by them (ABI_BRIDGE.md §8.3) and a guest that kept running after an unimplemented call would be a
// silent stub (the fail-loudly rule).
//
// __error_nid_postfix: AnyPS5 core/libs/prx/libc/src/Process.cpp:157 returns the host errno. Here guest
// errno is its own thread-local, so host calls made by the runtime (Metal, libc++, CoreAudio) can never
// clobber a value the guest is about to read, and every guest-visible errno is FreeBSD-numbered by
// construction. Ported code therefore sets guest errno explicitly wherever it returns -1.
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "prx/libc/include/General.hpp"
#include "rt/guest_call.hpp"

extern "C" [[noreturn]] void NotImplemented_nid_no_patch(const char* funcName) {
    std::fprintf(stderr, "[prx] NOT IMPLEMENTED: %s (unimplemented entry point); aborting\n",
                 funcName ? funcName : "(null)");
    std::fflush(nullptr);
    std::abort();
}

namespace {
thread_local int g_guest_errno = 0;
}

extern "C" int* APS5_VABI __error_nid_postfix() { return &g_guest_errno; }

namespace rt::guest {
namespace {
Bridge g_bridge{};
std::once_flag g_once;
bool g_set = false;

[[noreturn]] void NoBridge(const char* what) {
    std::fprintf(stderr, "[prx] %s: guest call bridge not linked (open item R-5); aborting\n", what ? what : "?");
    std::fflush(nullptr);
    std::abort();
}
}  // namespace

void SetBridge(const Bridge& bridge) {
    if (!bridge.call || !bridge.thread_enter || !bridge.thread_leave || !bridge.current_guest_stack ||
        !bridge.current_state) {
        std::fprintf(stderr, "[prx] SetBridge: incomplete bridge; aborting\n");
        std::abort();
    }
    bool first = false;
    std::call_once(g_once, [&] { first = true; g_bridge = bridge; g_set = true; });
    if (!first) {
        std::fprintf(stderr, "[prx] SetBridge called twice; aborting\n");
        std::abort();
    }
}

bool HaveBridge() { return g_set; }

std::uint64_t Call(const char* what, std::uint64_t fn, std::initializer_list<std::uint64_t> args) {
    if (!g_set) NoBridge(what);
    if (args.size() > 6) {
        std::fprintf(stderr, "[prx] %s: more than 6 guest call arguments; aborting\n", what);
        std::abort();
    }
    return g_bridge.call(fn, args.begin(), static_cast<unsigned>(args.size()));
}

void ThreadEnter(const char* what, void* stack, std::size_t size) {
    if (!g_set) NoBridge(what);
    g_bridge.thread_enter(stack, size);
}

void ThreadLeave(const char* what) {
    if (!g_set) NoBridge(what);
    g_bridge.thread_leave();
}

bool CurrentGuestStack(const char* what, std::uint64_t* low, std::uint64_t* high) {
    if (!g_set) NoBridge(what);
    return g_bridge.current_guest_stack(low, high);
}

State* CurrentState(const char* what) {
    if (!g_set) NoBridge(what);
    return g_bridge.current_state();
}

std::uint64_t CurrentGuestPc(const char* what) {
    const State* s = CurrentState(what);
    return s ? s->rip : 0;
}

}  // namespace rt::guest
