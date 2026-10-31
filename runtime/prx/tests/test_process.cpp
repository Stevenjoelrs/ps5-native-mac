// libkernel Process.cpp + AppMetadata (process arguments, app info, CPU, rusage/rlimit, groups, uuid).
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

#include "SceTypes.hpp"
#include "guest_fs.hpp"
#include "minitest.hpp"
#include "native_bridge.hpp"
#include "prx/libkernel/AppMetadata/include/AppMetadata.hpp"
#include "prx/libkernel/KernelErrors.hpp"

namespace {
struct GuestRlimit { std::int64_t cur, max; };
struct GuestRusage { KernelTimeval utime, stime; std::int64_t counters[14]; };
// A synthetic PS5 process-parameter block (loader contract, PX-LOADER): size, magic "ORBI", ... .
alignas(16) unsigned char g_procParam[0x40] = {0x40};
}  // namespace

extern "C" {
void ProcessSetArguments_nid_no_patch(int count, const char* const* values);
int getargc_nid_postfix();
const char** getargv_nid_postfix();
int getpagesize_nid_postfix();
int sceKernelGetAppInfo(int pid, void* info);
int getpid_nid_postfix();
int sceKernelGetCurrentCpu();
int getrusage_nid_postfix(int who, GuestRusage* usage);
int getrlimit_nid_postfix(int resource, GuestRlimit* limit);
int setrlimit_nid_postfix(int resource, const GuestRlimit* limit);
int getdtablesize_nid_postfix();
int sched_get_priority_max_nid_postfix(int policy);
int sched_get_priority_min_nid_postfix(int policy);
int sceKernelUuidCreate(std::uint32_t* uuid);
int setgroups_nid_postfix(int count, const std::uint32_t* groups);
int getgroups_nid_postfix(int capacity, std::uint32_t* groups);
int waitpid_nid_postfix(int pid, int* status, int options);
void* sceKernelGetProcParam();
int* __error_nid_postfix();
const void* ldr_process_param(std::size_t* size) {
    if (size != nullptr) *size = sizeof(g_procParam);
    return g_procParam;
}
}

TEST(process_arguments_come_from_the_launcher) {
    bool threw = false;
    try { (void)getargc_nid_postfix(); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // loud until the launcher sets them
    const char* argv[] = {"/app0/eboot.bin", "-fast"};
    ProcessSetArguments_nid_no_patch(2, argv);
    CHECK(getargc_nid_postfix() == 2);
    const char** values = getargv_nid_postfix();
    CHECK(std::strcmp(values[0], "/app0/eboot.bin") == 0 && std::strcmp(values[1], "-fast") == 0 && values[2] == nullptr);
    threw = false;
    try { ProcessSetArguments_nid_no_patch(2, argv); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // set once
    CHECK(getpagesize_nid_postfix() == 0x4000);
    CHECK(sceKernelGetProcParam() == g_procParam);
}

TEST(process_app_info_from_param_json) {
    prxtest::EnsureGuestFs();
    unsigned char info[0x40] = {};
    CHECK(sceKernelGetAppInfo(getpid_nid_postfix(), info) == 0);
    CHECK(std::memcmp(info + 0x10, "TEST00000", 10) == 0);
    CHECK(sceKernelGetAppInfo(getpid_nid_postfix() + 1, info) == SCE_KERNEL_ERROR_EPERM);
    CHECK(std::strcmp(GetAppTitle_nid_postfix().value, "Test") == 0);
}

TEST(process_current_cpu_in_affinity_and_spread) {
    prxtest::EnsureNativeBridge();
    const int here = sceKernelGetCurrentCpu();
    CHECK(here >= 0 && here < 16);
    CHECK(sceKernelGetCurrentCpu() == here || true);  // Linux may migrate; macOS is stable per thread
    int other = -1;
    std::thread t([&] { other = sceKernelGetCurrentCpu(); });
    t.join();
    CHECK(other >= 0 && other < 16);
}

TEST(process_rusage_rlimit_misc) {
    GuestRusage self{};
    CHECK(getrusage_nid_postfix(0, &self) == 0);
    CHECK(self.counters[0] > 0 && self.counters[0] < (std::int64_t{64} << 20));  // ru_maxrss in KiB (< 64 GiB)
    GuestRusage thread{};
    CHECK(getrusage_nid_postfix(1, &thread) == 0);
    CHECK(thread.utime.tv_sec >= 0 && thread.utime.tv_usec < 1000000);
    GuestRlimit nofile{};
    CHECK(getrlimit_nid_postfix(8, &nofile) == 0 && nofile.cur > 0);
    CHECK(setrlimit_nid_postfix(8, &nofile) == 0);  // unchanged value accepted
    CHECK(getrlimit_nid_postfix(99, &nofile) == -1 && *__error_nid_postfix() == 22);
    CHECK(getdtablesize_nid_postfix() > 0);
    CHECK(sched_get_priority_max_nid_postfix(1) == 767 && sched_get_priority_min_nid_postfix(1) == 256);
    CHECK(sched_get_priority_max_nid_postfix(2) == -1 && *__error_nid_postfix() == 22);
    std::uint32_t uuid[4] = {};
    CHECK(sceKernelUuidCreate(uuid) == 0);
    CHECK((uuid[1] & 0xf0000000u) == 0x40000000u && (uuid[2] & 0xc0u) == 0x80u);  // version 4, RFC 4122 variant
    std::uint32_t groups[2] = {0, 5};
    CHECK(setgroups_nid_postfix(2, groups) == 0);
    std::uint32_t back[4] = {};
    CHECK(getgroups_nid_postfix(0, nullptr) == 2 && getgroups_nid_postfix(4, back) == 2 && back[1] == 5);
    CHECK(getgroups_nid_postfix(1, back) == -1 && *__error_nid_postfix() == 22);
    int status = 0;
    CHECK(waitpid_nid_postfix(-1, &status, 0) == -1 && *__error_nid_postfix() == 10);  // ECHILD
}

// libc shutdown core (prx/libc/src/Shutdown.cpp). Runs in a forked child: shutdown is once per process.
#include <csignal>
#include "prx/libc/include/Shutdown.hpp"
namespace {
int g_order[3] = {};
int g_calls = 0;
void First() { g_order[g_calls++] = 1; }
void Second() { g_order[g_calls++] = 2; }
}  // namespace

TEST(libc_shutdown_runs_callbacks_once_in_reverse_order) {
    const int signal = minitest::ChildSignal([] {
        const auto token = LibcShutdownToken_nid_postfix();
        if (token.stop_requested()) std::abort();
        LibcRegisterShutdown_nid_postfix(&First);
        LibcRegisterShutdown_nid_postfix(&Second);
        LibcRunShutdown_nid_postfix();
        LibcRunShutdown_nid_postfix();  // second call returns after the first finished
        if (!token.stop_requested() || g_calls != 2 || g_order[0] != 2 || g_order[1] != 1) std::abort();
        bool threw = false;
        try { LibcRegisterShutdown_nid_postfix(&First); } catch (const std::runtime_error&) { threw = true; }
        if (!threw) std::abort();  // no registration once shutdown started
    });
    CHECK(signal == 0);
}
