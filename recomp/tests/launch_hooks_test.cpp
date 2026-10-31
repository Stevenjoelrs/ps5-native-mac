// recomp_launch_install_runtime_hooks(): recomp_exception_hook = rt::kernel::exceptions::Hook() and the
// guest bridge is installed. An eboot `int 0x41` then goes through libkernel: with no guest handler the
// PS5 default action (libkernel diagnostic + SIGBUS), not recomp_rt's "no exception hook installed" path.
#include "recomp_launch.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "prx/libkernel/System/include/GuestExceptions.hpp"
#include "recomp_rt.h"
#include "rt/guest_call.hpp"

extern "C" const RecompEntry recomp_table[] = {{0x400000, nullptr, "unused"}};
extern "C" const std::uint64_t recomp_table_count = 0;

static int fail(int code, const char* what) {
    std::fprintf(stderr, "launch_hooks_test: FAIL %d: %s\n", code, what);
    return code;
}

int main() {
    if (recomp_exception_hook != nullptr) return fail(1, "hook set before the launcher installed it");
    recomp_launch_install_runtime_hooks();
    if (recomp_exception_hook != rt::kernel::exceptions::Hook()) return fail(2, "recomp_exception_hook != Hook()");
    if (rt::guest::CurrentState("before enter") != nullptr) return fail(3, "guest state outside a guest thread");

    int pipefd[2];
    if (pipe(pipefd) != 0) return fail(4, "pipe");
    const pid_t pid = fork();
    if (pid < 0) return fail(5, "fork");
    if (pid == 0) {
        dup2(pipefd[1], 2);
        close(pipefd[0]);
        static std::array<unsigned char, 1 << 16> stack;
        rt::guest::ThreadEnter("launch_hooks_test", stack.data(), stack.size());
        RecompCtx* c = rt::guest::CurrentState("child");
        if (c == nullptr) _exit(90);
        c->rip = 0x401000;
        recomp_rt_int(0x41, c, 0x401000);  // PS5: #GP(0x20a) -> SIGBUS/BUS_OBJERR, no handler installed
        _exit(91);                         // must not return
    }
    close(pipefd[1]);
    std::string err;
    char buf[512];
    for (ssize_t n; (n = read(pipefd[0], buf, sizeof buf)) > 0;) err.append(buf, static_cast<size_t>(n));
    close(pipefd[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return fail(6, "waitpid");
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGBUS) {
        std::fprintf(stderr, "child status 0x%x, stderr:\n%s", status, err.c_str());
        return fail(7, "int 0x41 did not end the process with SIGBUS");
    }
    if (err.find("libkernel: guest exception vector") == std::string::npos) {
        std::fprintf(stderr, "child stderr:\n%s", err.c_str());
        return fail(8, "the exception did not go through libkernel's hook");
    }
    if (err.find("no exception hook installed") != std::string::npos) return fail(9, "recomp_rt no-hook path taken");
    std::printf("launch_hooks_test: PASS (hook installed, int 0x41 -> libkernel default action SIGBUS)\n");
    return 0;
}
