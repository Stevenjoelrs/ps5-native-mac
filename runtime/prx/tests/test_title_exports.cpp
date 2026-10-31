// libkernel NID exports published from another translation unit (prx/libkernel/TitleExports.cpp,
// APS5_EXPORT_EXTERN tail-jump stubs). Each test calls the "<nid>_nid_no_patch_cut" symbol itself, the name
// the NID tables and the bridge bind, and checks it reaches the implementation with arguments and results intact.
// Before APS5_EXPORT_EXTERN these symbols did not exist in the ELF build (link error here) and pointed into
// TitleExports.o's own section on Mach-O.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "nid_pointer.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"


extern "C" {
Pthread scePthreadSelf();
int scePthreadGetthreadid(void);
std::uint64_t sceKernelGetProcessTimeCounterFrequency();
int* __error_nid_postfix();
}
NID_POINTER(g_nidSelf, "aI+OeCz8xrQ");
NID_POINTER(g_nidGetthreadid, "EI-5-jlq2dE");
NID_POINTER(g_nidTimeFreq, "BNowx2l588E");
NID_POINTER(g_nidAttrInit, "F8bUHwAG284");
NID_POINTER(g_nidAttrSettype, "iMp8QpE+XO4");
NID_POINTER(g_nidAttrDestroy, "smWEktiyyG0");
NID_POINTER(g_nidError, "9BcDykPmo1I");
NID_POINTER(g_nidStackChkFail, "Ou3iL1abvng");

namespace {

TEST(title_exports_nid_stubs_reach_implementation_results) {
    prxtest::EnsureNativeBridge();
    CHECK(Fn<Pthread (*)()>(g_nidSelf)() == scePthreadSelf());
    CHECK(Fn<int (*)()>(g_nidGetthreadid)() == scePthreadGetthreadid());
    const auto freq = Fn<std::uint64_t (*)()>(g_nidTimeFreq);
    CHECK(freq() == sceKernelGetProcessTimeCounterFrequency());
    CHECK(freq() != 0);
    // the stub is its own code, not the target's address (that would be the `.set` alias form)
    CHECK(g_nidSelf != reinterpret_cast<void*>(&scePthreadSelf));
}

TEST(title_exports_nid_stubs_pass_arguments) {
    prxtest::EnsureNativeBridge();
    PthreadMutexattr attr = nullptr;
    const auto init = Fn<int (*)(PthreadMutexattr*)>(g_nidAttrInit);
    const auto settype = Fn<int (*)(PthreadMutexattr*, int)>(g_nidAttrSettype);
    const auto destroy = Fn<int (*)(PthreadMutexattr*)>(g_nidAttrDestroy);
    CHECK(init(&attr) == 0);
    CHECK(attr != nullptr);
    CHECK(settype(&attr, 2) == 0);  // recursive
    CHECK(settype(&attr, 99) == static_cast<int>(0x80020016u));  // SCE_KERNEL_ERROR_EINVAL
    CHECK(settype(nullptr, 2) == static_cast<int>(0x80020016u));
    CHECK(destroy(&attr) == 0);
}

TEST(title_exports_libkernel_error_is_guest_errno_per_thread) {
    prxtest::EnsureNativeBridge();
    const auto err = Fn<int* (*)()>(g_nidError);
    int* mine = err();
    CHECK(mine == __error_nid_postfix());
    *mine = 0;
    *mine = 35;  // FreeBSD EAGAIN, written through the libkernel export
    CHECK(*__error_nid_postfix() == 35);
    std::atomic<int*> other{nullptr};
    std::atomic<int> otherValue{-1};
    std::thread([&] {
        other = err();
        otherValue = *other.load();
    }).join();
    CHECK(other.load() != mine);  // thread-local, like FreeBSD's per-thread errno
    CHECK(otherValue.load() == 0);
    CHECK(*mine == 35);
    *mine = 0;
}

TEST(title_exports_libkernel_stack_chk_fail_aborts) {
    prxtest::EnsureNativeBridge();
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        Fn<void (*)()>(g_nidStackChkFail)();
        _exit(0);  // not reached: __stack_chk_fail never returns
    }
    int raw = 0;
    CHECK(waitpid(pid, &raw, 0) == pid);
    CHECK(WIFSIGNALED(raw));
    CHECK(WTERMSIG(raw) == SIGABRT);
}

}  // namespace
