// libkernel signals (System/src/Signals.cpp): a guest handler runs through the guest call bridge, and a
// processor fault or an asynchronous signal for a guest handler ends the process instead of hanging it
// (boot b32: a guest SIGSEGV handler turned a fault into an endless re-execution and SIGTERM was swallowed).
#include <atomic>
#include <pthread.h>
#include <csignal>
#include <cstdint>
#include <sys/wait.h>
#include <unistd.h>

#include "minitest.hpp"
#include "native_bridge.hpp"

namespace {
struct TestSigaction {
    std::uintptr_t handler;
    int flags;
    std::uint32_t mask[4];
};
std::atomic<int> g_seen{0};
void OnSignal(int guest) { g_seen.store(guest); }

// The child starts with no host signal blocked (forked from a test thread that may block some).
void UnblockAll() {
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, nullptr);
}

// Waits at most 10 s for `pid`; a child still running then is killed and reported as SIGKILL (a hang).
int WaitBounded(pid_t pid) {
    int status = 0;
    for (int i = 0; i < 1000; ++i) {
        if (waitpid(pid, &status, WNOHANG) == pid) return status;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return status;
}

// Runs `body` in a child process and returns its wait status.
template <class Body>
int InChild(Body body) {
    const pid_t pid = fork();
    if (pid == 0) {
        UnblockAll();
        body();
        _exit(0);
    }
    return WaitBounded(pid);
}
}  // namespace

extern "C" {
int sigaction_nid_postfix(int guest, const TestSigaction* action, TestSigaction* previous);
int raise_nid_postfix(int guest);
int _sigprocmask_nid_postfix(int how, const std::uint32_t* set, std::uint32_t* previous);
}

TEST(signals_guest_handler_runs_through_the_bridge_on_raise) {
    prxtest::EnsureNativeBridge();
    const std::uint32_t sigterm[4] = {1u << (15 - 1), 0, 0, 0};
    std::uint32_t before[4] = {};
    CHECK(_sigprocmask_nid_postfix(2, sigterm, before) == 0);  // SIG_UNBLOCK: earlier tests may block it
    sigset_t hostTerm, hostBefore;  // and the host thread mask, or the host raise only pends
    sigemptyset(&hostTerm);
    sigaddset(&hostTerm, SIGTERM);
    pthread_sigmask(SIG_UNBLOCK, &hostTerm, &hostBefore);
    const TestSigaction handler{reinterpret_cast<std::uintptr_t>(&OnSignal), 0, {}};
    const TestSigaction defaults{0, 0, {}};
    g_seen.store(0);
    CHECK(sigaction_nid_postfix(15, &handler, nullptr) == 0);
    CHECK(raise_nid_postfix(15) == 0);
    CHECK(g_seen.load() == 15);
    CHECK(sigaction_nid_postfix(15, &defaults, nullptr) == 0);
    CHECK(_sigprocmask_nid_postfix(3, before, nullptr) == 0);  // SIG_SETMASK: restore
    pthread_sigmask(SIG_SETMASK, &hostBefore, nullptr);
}

TEST(signals_processor_fault_with_a_guest_handler_crashes_instead_of_spinning) {
    const int status = InChild([] {
        const TestSigaction handler{reinterpret_cast<std::uintptr_t>(&OnSignal), 0, {}};
        sigaction_nid_postfix(11, &handler, nullptr);
        *reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uintptr_t>(8)) = 1;
    });
    CHECK(WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS));
}

TEST(signals_ignored_processor_fault_still_crashes) {
    const int status = InChild([] {
        const TestSigaction ignore{1, 0, {}};
        sigaction_nid_postfix(11, &ignore, nullptr);
        *reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uintptr_t>(8)) = 1;
    });
    CHECK(WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS));
}

TEST(signals_asynchronous_signal_for_a_guest_handler_terminates) {
    int ready[2];
    CHECK(pipe(ready) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        UnblockAll();
        const TestSigaction handler{reinterpret_cast<std::uintptr_t>(&OnSignal), 0, {}};
        sigaction_nid_postfix(15, &handler, nullptr);
        const char one = 1;
        (void)!write(ready[1], &one, 1);
        for (;;) pause();
    }
    char got = 0;
    CHECK(read(ready[0], &got, 1) == 1);
    kill(pid, SIGTERM);
    const int status = WaitBounded(pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    close(ready[0]);
    close(ready[1]);
}
