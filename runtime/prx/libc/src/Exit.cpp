// libc process exit — the exit half of AnyPS5 core/libs/prx/libc/src/Process.cpp plus the __cxa_atexit /
// __cxa_finalize registry of core/libs/prx/libc/src/RuntimeSupport.cpp (GPL-2.0, commit 5507642). The
// shutdown core (stop token, shutdown callbacks) is in Shutdown.cpp. Replaces the P-23 placeholders.
//
// Port changes (native Mac, PRX-PORT, item P-23):
//  * Exit handlers registered by the title (__cxa_atexit, atexit, at_quick_exit) are guest code: they are
//    recorded as guest addresses and run through rt::guest::Call (bridge R-5), never as host function pointers.
//    AnyPS5 wrapped atexit callbacks in a host trampoline; here the entry records that the callback takes no
//    argument.
//  * AnyPS5 also registered CxaFinalize with the host's std::atexit. Not here: host atexit handlers run after
//    host static destructors may have torn down the bridge and on whatever thread calls std::exit; the guest
//    handlers run exactly once, from LibcExit, before the process exits.
//  * LibcExit runs, in order: the shutdown callbacks (once per process, LibcRunShutdown), the title's exit
//    handlers (CxaFinalize(nullptr), LIFO), the application heap finalizer (ApplicationHeapFinalize, guest code,
//    P-21), then std::exit. Guest code can only run on a guest thread. When LibcExit runs on a host thread
//    (LibcRequestExit after the user closed the window, or a host-side failure path) the title's exit handlers
//    and heap finalizer are not run, and this is reported on stderr: on a PS5 an application closed by the
//    system is terminated without running its exit handlers, which is the behaviour reproduced here (tracker
//    P-28 records this decision for review).
//  * exit (libc NID) is not defined here: libkernel's exit_nid_postfix (System/src/Process.cpp) is the same
//    function (LibcExit) and both libraries share one native image, so one C symbol serves both NIDs.
//  * Exit tracing (APS5_TRACE_EXIT) reports the guest return address (rt::guest::CurrentGuestPc, P-8) instead
//    of __builtin_return_address(0), which would be a bridge thunk.
//  * Windows branches removed.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <vector>

#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "rt/guest_call.hpp"

namespace {

struct ExitHandler {
    std::uint64_t function;  // guest address
    std::uint64_t argument;
    std::uint64_t dsoHandle;
    bool takesArgument;      // false: atexit(void (*)(void)) callback
};

std::mutex exitMutex;
std::vector<ExitHandler> exitHandlers;
std::mutex quickExitMutex;
std::vector<std::uint64_t> quickExitHandlers;

std::atomic<bool> exitStarted{false};
thread_local bool runningExit = false;

bool OnGuestThread() {
    return rt::guest::HaveBridge() && rt::guest::CurrentState("libc exit") != nullptr;
}

void TraceExit(const char* what, int code) {
    static const bool trace = std::getenv("APS5_TRACE_EXIT") != nullptr;
    if (!trace) return;
    const std::uint64_t pc = rt::guest::HaveBridge() ? rt::guest::CurrentGuestPc(what) : 0;
    std::fprintf(stderr, "[libc] %s(%d) called from guest pc 0x%llx\n", what, code, static_cast<unsigned long long>(pc));
    std::fflush(stderr);
}

int RegisterExitHandler(std::uint64_t function, std::uint64_t argument, std::uint64_t dsoHandle, bool takesArgument) {
    std::lock_guard lock(exitMutex);
    exitHandlers.push_back({function, argument, dsoHandle, takesArgument});
    return 0;
}

}  // namespace

extern "C" {

void CxaFinalize_nid_no_patch(void* dsoHandle) {
    const auto dso = reinterpret_cast<std::uintptr_t>(dsoHandle);
    for (;;) {
        ExitHandler handler{};
        {
            std::lock_guard lock(exitMutex);
            const auto found = std::find_if(exitHandlers.rbegin(), exitHandlers.rend(), [&](const ExitHandler& entry) {
                return dso == 0 || entry.dsoHandle == dso;
            });
            if (found == exitHandlers.rend()) return;
            handler = *found;
            exitHandlers.erase(std::next(found).base());
        }
        // A handler may register further handlers or finalize recursively; the lock is not held across the call.
        if (handler.takesArgument) rt::guest::Call("__cxa_atexit handler", handler.function, {handler.argument});
        else rt::guest::Call("atexit handler", handler.function, {});
    }
}

int APS5_VABI __cxa_atexit_nid_postfix(void (APS5_VABI *func)(void*), void* arg, void* dsoHandle) {
    if (func == nullptr) return 0;
    return RegisterExitHandler(rt::guest::Fn(func), rt::guest::Arg(arg), rt::guest::Arg(dsoHandle), true);
}

int APS5_VABI cxa_atexit_nid_postfix(void (APS5_VABI *func)(void*), void* arg, void* dsoHandle) {
    return __cxa_atexit_nid_postfix(func, arg, dsoHandle);
}

void APS5_VABI cxa_finalize_nid_postfix(void* dsoHandle) {
    CxaFinalize_nid_no_patch(dsoHandle);
}

int APS5_VABI atexit_nid_postfix(void (APS5_VABI *func)()) {
    if (func == nullptr) return 0;
    return RegisterExitHandler(rt::guest::Fn(func), 0, 0, false);
}

int APS5_VABI at_quick_exit_nid_postfix(void (APS5_VABI *func)()) {
    if (func == nullptr) return 0;
    std::lock_guard lock(quickExitMutex);
    quickExitHandlers.push_back(rt::guest::Fn(func));
    return 0;
}

[[noreturn]] void LibcTerminate_nid_no_patch(int code) {
    std::fflush(nullptr);
    std::_Exit(code);
}

[[noreturn]] void LibcExit_nid_no_patch(int code) {
    // LibcAwaitExit parks every caller but the first until the process is gone (AnyPS5).
    LibcMarkExitRequested_nid_no_patch();
    if (exitStarted.exchange(true)) {
        if (!runningExit) LibcAwaitExit_nid_postfix();
    } else {
        runningExit = true;
        LibcRunShutdown_nid_postfix();
    }
    if (OnGuestThread()) {
        CxaFinalize_nid_no_patch(nullptr);
        ApplicationHeapFinalize_nid_no_patch();
    } else {
        std::size_t pending = 0;
        {
            std::lock_guard lock(exitMutex);
            pending = exitHandlers.size();
        }
        std::fprintf(stderr, "[libc] exit(%d) on a host thread: the title's %zu exit handler(s) and heap finalizer are not run (system-initiated close, P-28)\n", code, pending);
    }
    std::fflush(nullptr);
    std::exit(code);
}

[[noreturn]] void APS5_VABI _Exit_nid_postfix(int code) {
    TraceExit("_Exit", code);
    LibcTerminate_nid_no_patch(code);
}

[[noreturn]] void APS5_VABI catchReturnFromMain_nid_postfix(int status) {
    LibcExit_nid_no_patch(status);
}

[[noreturn]] void APS5_VABI quick_exit_nid_postfix(int status) {
    std::vector<std::uint64_t> handlers;
    {
        std::lock_guard lock(quickExitMutex);
        handlers = std::move(quickExitHandlers);
    }
    for (auto it = handlers.rbegin(); it != handlers.rend(); ++it) rt::guest::Call("at_quick_exit handler", *it, {});
    _Exit_nid_postfix(status);
}

// AnyPS5 signature (six ignored integer arguments) kept: the bridge thunks are generated from it.
[[noreturn]] void abort_nid_postfix(std::uint64_t arg0, std::uint64_t arg1, std::uint64_t arg2, std::uint64_t arg3, std::uint64_t arg4, std::uint64_t arg5) {
    (void)arg0; (void)arg1; (void)arg2; (void)arg3; (void)arg4; (void)arg5;
    const std::uint64_t pc = rt::guest::HaveBridge() ? rt::guest::CurrentGuestPc("abort") : 0;
    std::fprintf(stderr, "[libc] abort() called from guest pc 0x%llx\n", static_cast<unsigned long long>(pc));
    std::fflush(nullptr);
    std::abort();
}

[[noreturn]] void APS5_VABI __stack_chk_fail_nid_postfix() {
    const std::uint64_t pc = rt::guest::HaveBridge() ? rt::guest::CurrentGuestPc("__stack_chk_fail") : 0;
    std::fprintf(stderr, "[libc] __stack_chk_fail: guest stack protector tripped (guest pc 0x%llx)\n", static_cast<unsigned long long>(pc));
    std::fflush(nullptr);
    std::abort();
}

}
