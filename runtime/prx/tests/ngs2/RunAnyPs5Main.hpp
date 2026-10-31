// Runs an AnyPS5 test main() in a forked child and reports whether it succeeded: a clean exit with status 0.
// Its Require() aborts, a sanitizer report exits non-zero, and its atexit hooks run at the child's exit.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

#include "../native_bridge.hpp"

template <class Main>
bool RunAnyPs5Main(Main main, void (*prepare)() = nullptr) {
    std::fflush(stdout);
    std::fflush(stderr);
    const pid_t pid = fork();
    if (pid == 0) {
        prxtest::EnsureNativeBridge();
        if (prepare != nullptr) prepare();
        std::exit(main());
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
