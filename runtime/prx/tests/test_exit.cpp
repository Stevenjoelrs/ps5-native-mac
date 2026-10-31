// libc process exit (prx/libc/src/Exit.cpp, item P-23). Exit ends the process, so every case runs in a forked
// child and reports the order of events through a pipe; the parent checks the order and the exit status.
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/Shutdown.hpp"

extern "C" {
int __cxa_atexit_nid_postfix(void (*func)(void*), void* arg, void* dsoHandle);
void cxa_finalize_nid_postfix(void* dsoHandle);
int atexit_nid_postfix(void (*func)());
int at_quick_exit_nid_postfix(void (*func)());
[[noreturn]] void quick_exit_nid_postfix(int status);
[[noreturn]] void catchReturnFromMain_nid_postfix(int status);
[[noreturn]] void _Exit_nid_postfix(int code);
void exit_nid_postfix(int code);
void __pthread_cxa_finalize_nid_postfix(void* argument);
}

namespace {

template <class To, class From>
To FnCast(From f) { return reinterpret_cast<To>(reinterpret_cast<void*>(f)); }

int g_pipe = -1;
void Note(char c) {
    if (write(g_pipe, &c, 1) != 1) std::abort();
}

// "Guest" handlers: the native test bridge calls a guest address as fn(u64 x6).
std::uint64_t WithArg(std::uint64_t arg, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) {
    Note(static_cast<char>(arg));
    return 0;
}
std::uint64_t NoArgA(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) { Note('a'); return 0; }
std::uint64_t NoArgB(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) { Note('b'); return 0; }
std::uint64_t Registers(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) {
    // A handler that registers another one while exit runs: it still runs (LIFO).
    Note('r');
    __cxa_atexit_nid_postfix(FnCast<void (*)(void*)>(&WithArg), reinterpret_cast<void*>(std::uintptr_t{'n'}), nullptr);
    return 0;
}
void ShutdownCallback() { Note('S'); }

auto ArgHandler() { return FnCast<void (*)(void*)>(&WithArg); }
void* Code(char c) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(c)); }

// Runs fn in a child; returns the bytes the child noted and its exit status (or 128 + signal).
template <class F>
std::string RunChild(F fn, int* status) {
    prxtest::EnsureNativeBridge();
    int fds[2];
    if (pipe(fds) != 0) std::abort();
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        g_pipe = fds[1];
        fn();
        _exit(99);  // fn must not return
    }
    close(fds[1]);
    std::string out;
    char buffer[64];
    for (;;) {
        const auto n = read(fds[0], buffer, sizeof(buffer));
        if (n <= 0) break;
        out.append(buffer, static_cast<std::size_t>(n));
    }
    close(fds[0]);
    int raw = 0;
    waitpid(pid, &raw, 0);
    *status = WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + WTERMSIG(raw);
    return out;
}

}  // namespace

TEST(exit_runs_shutdown_then_guest_handlers_lifo) {
    int status = -1;
    const auto order = RunChild([] {
        LibcRegisterShutdown_nid_postfix(&ShutdownCallback);
        __cxa_atexit_nid_postfix(ArgHandler(), Code('1'), Code('A'));
        atexit_nid_postfix(FnCast<void (*)()>(&NoArgA));
        __cxa_atexit_nid_postfix(ArgHandler(), Code('2'), Code('B'));
        __cxa_atexit_nid_postfix(FnCast<void (*)(void*)>(&Registers), nullptr, Code('A'));
        __cxa_atexit_nid_postfix(ArgHandler(), Code('3'), Code('B'));
        atexit_nid_postfix(nullptr);  // ignored
        cxa_finalize_nid_postfix(Code('B'));  // module B unloads: its handlers only, LIFO
        Note('|');
        exit_nid_postfix(7);
    }, &status);
    CHECK(status == 7);
    CHECK(order == std::string("32|Srna1"));
}

TEST(exit_from_return_of_main_and_pthread_cxa_finalize) {
    int status = -1;
    const auto order = RunChild([] {
        __cxa_atexit_nid_postfix(ArgHandler(), Code('x'), Code('M'));
        __cxa_atexit_nid_postfix(ArgHandler(), Code('y'), nullptr);
        __pthread_cxa_finalize_nid_postfix(Code('M'));  // libkernel forwards to libc's CxaFinalize
        Note('|');
        catchReturnFromMain_nid_postfix(3);
    }, &status);
    CHECK(status == 3);
    CHECK(order == std::string("x|y"));
}

TEST(exit_on_a_host_thread_skips_guest_handlers) {
    int status = -1;
    const auto order = RunChild([] {
        LibcRegisterShutdown_nid_postfix(&ShutdownCallback);
        __cxa_atexit_nid_postfix(ArgHandler(), Code('g'), nullptr);
        // A host thread (not a guest thread): what LibcRequestExit does after the window is closed.
        std::thread([] { LibcExit_nid_no_patch(5); }).join();
    }, &status);
    CHECK(status == 5);
    CHECK(order == std::string("S"));
}

TEST(exit_request_from_host_parks_other_exit_callers) {
    int status = -1;
    const auto order = RunChild([] {
        LibcRegisterShutdown_nid_postfix(&ShutdownCallback);
        LibcRequestExit_nid_postfix(4);  // detached host thread runs LibcExit(4)
        LibcRequestExit_nid_postfix(9);  // ignored: exit already requested
        LibcAwaitExit_nid_postfix();     // parks until the process exits
    }, &status);
    CHECK(status == 4);
    CHECK(order == std::string("S"));
}

TEST(quick_exit_runs_only_quick_handlers) {
    int status = -1;
    const auto order = RunChild([] {
        LibcRegisterShutdown_nid_postfix(&ShutdownCallback);
        atexit_nid_postfix(FnCast<void (*)()>(&NoArgA));
        at_quick_exit_nid_postfix(FnCast<void (*)()>(&NoArgA));
        at_quick_exit_nid_postfix(FnCast<void (*)()>(&NoArgB));
        quick_exit_nid_postfix(6);
    }, &status);
    CHECK(status == 6);
    CHECK(order == std::string("ba"));
}

TEST(underscore_exit_runs_nothing) {
    int status = -1;
    const auto order = RunChild([] {
        LibcRegisterShutdown_nid_postfix(&ShutdownCallback);
        atexit_nid_postfix(FnCast<void (*)()>(&NoArgA));
        _Exit_nid_postfix(2);
    }, &status);
    CHECK(status == 2);
    CHECK(order == std::string(""));
}

// scePthreadExit on the initial guest thread (3kg7rT0NQIs, imported by the game): FreeBSD semantics — the
// process keeps running until the last thread exits, then exits with status 0 (exit handlers run).
#include "prx/libkernel/Pthread/include/Pthread.hpp"
extern "C" {
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadAttrInit(PthreadAttr* attr);
int scePthreadAttrSetdetachstate(PthreadAttr* attr, int detachstate);
void scePthreadExit(void* retval);
Pthread scePthreadSelf();
}
namespace {
std::uint64_t Worker(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) {
    usleep(50000);  // the initial thread is already parked in scePthreadExit
    Note('w');
    return 0;
}
}  // namespace

TEST(exit_initial_thread_pthread_exit_waits_for_last_thread) {
    int status = -1;
    const auto order = RunChild([] {
        (void)scePthreadSelf();  // adopt the initial guest thread
        atexit_nid_postfix(FnCast<void (*)()>(&NoArgA));
        Pthread worker = nullptr;
        PthreadAttr attr = nullptr;
        // Detached: nobody joins it (a joinable one would be reported as leaked by TSan at exit; FreeBSD allows both).
        if (scePthreadAttrInit(&attr) != 0 || scePthreadAttrSetdetachstate(&attr, 1 /* PTHREAD_CREATE_DETACHED */) != 0) std::abort();
        if (scePthreadCreate(&worker, &attr, FnCast<PthreadEntry>(&Worker), nullptr, "worker") != 0) std::abort();
        scePthreadExit(nullptr);
        Note('!');  // never reached
    }, &status);
    CHECK(status == 0);
    CHECK(order == std::string("wa"));
}
