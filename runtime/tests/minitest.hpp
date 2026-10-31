// Minimal self-registering test harness (no third-party dependency, builds with any C++20 compiler
// for Linux and macOS). CHECK failures are reported with file:line and make the binary exit non-zero.
#pragma once

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace minitest {

struct Case {
    const char* name;
    void (*fn)();
};

inline std::vector<Case>& Registry() {
    static std::vector<Case> cases;
    return cases;
}

inline int& Failures() {
    static int failures = 0;
    return failures;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) { Registry().push_back({name, fn}); }
};

// Runs fn in a forked child with default fault handling (sanitizer runtimes install their own SIGSEGV
// handlers, which would turn the expected fault into an exit code). Returns the terminating signal, or 0
// if the child exited normally.
template <class F>
int ChildSignal(F fn) {
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGSEGV, SIG_DFL);
        std::signal(SIGBUS, SIG_DFL);
        fn();
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

inline bool IsFaultSignal(int s) { return s == SIGSEGV || s == SIGBUS; }

inline int RunAll(int argc, char** argv) {
    int ran = 0;
    for (const Case& c : Registry()) {
        if (argc > 1 && std::strstr(c.name, argv[1]) == nullptr) continue;
        const int before = Failures();
        std::printf("[ RUN  ] %s\n", c.name);
        std::fflush(stdout);
        c.fn();
        std::printf("[ %s ] %s\n", Failures() == before ? " OK " : "FAIL", c.name);
        ++ran;
    }
    std::printf("%d test(s), %d failure(s)\n", ran, Failures());
    return Failures() == 0 && ran > 0 ? 0 : 1;
}

}  // namespace minitest

#define MT_CAT2(a, b) a##b
#define MT_CAT(a, b) MT_CAT2(a, b)
#define TEST(name)                                                                  \
    static void MT_CAT(test_, name)();                                              \
    static const minitest::Registrar MT_CAT(reg_, name)(#name, &MT_CAT(test_, name)); \
    static void MT_CAT(test_, name)()

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::printf("  %s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);        \
            ++minitest::Failures();                                                       \
        }                                                                                 \
    } while (0)

#define REQUIRE(cond)                                                                     \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::printf("  %s:%d: REQUIRE failed: %s\n", __FILE__, __LINE__, #cond);      \
            ++minitest::Failures();                                                       \
            return;                                                                       \
        }                                                                                 \
    } while (0)
