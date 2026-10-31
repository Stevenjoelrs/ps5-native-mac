// libkernel guest exceptions (item RC-INT-HOOK, prx/libkernel/System/src/GuestExceptions.cpp): the
// recomp_exception_hook maps a recompiled x86 exception to the PS5 (FreeBSD) signal, runs the guest
// handler on the guest stack below the red zone with a ucontext, and restores the edited context; with no
// handler the process dies of that signal. The "guest" handler is native test code (native bridge).
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "nid_pointer.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/System/include/GuestExceptions.hpp"
#include "rt/guest_call.hpp"

extern "C" {
int sceKernelInstallExceptionHandler(int signum, std::uint64_t handler);
int sceKernelRemoveExceptionHandler(int signum);
}
NID_POINTER(g_nidInstall, "WkwEd3N7w0Y");
NID_POINTER(g_nidRemove, "Qhv5ARAoOEc");

namespace {

namespace ex = rt::kernel::exceptions;

struct Seen {
    int calls = 0;
    int signum = 0;
    std::uint64_t ucAddr = 0, rip = 0, err = 0, rax = 0, rsp = 0, rflags = 0;
    std::uint32_t trapno = 0, mxcsr = 0;
    std::uint8_t xmm1[16] = {}, ymm1hi[16] = {};
    std::uint64_t stateRsp = 0;  // guest rsp while the handler runs
} g_seen;

// The guest handler (native bridge signature: six integer arguments): records what it got, then resumes after the 2-byte `int 0x41` with rax = 7 and
// MXCSR edited (FZ set and a bit outside MXCSR_MASK, which must be dropped).
std::uint64_t Handler(std::uint64_t signum, std::uint64_t ucontext, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) {
    auto* uc = reinterpret_cast<ex::GuestUcontext*>(ucontext);
    auto& m = uc->mcontext;
    g_seen.calls++;
    g_seen.signum = static_cast<int>(signum);
    g_seen.ucAddr = reinterpret_cast<std::uintptr_t>(uc);
    g_seen.rip = m.rip;
    g_seen.err = m.err;
    g_seen.rax = m.rax;
    g_seen.rsp = m.rsp;
    g_seen.rflags = m.rflags;
    g_seen.trapno = m.trapno;
    std::memcpy(&g_seen.mxcsr, m.fpstate + 24, 4);
    std::memcpy(g_seen.xmm1, m.fpstate + 160 + 16, 16);
    std::memcpy(g_seen.ymm1hi, m.fpstate + 576 + 16, 16);
    g_seen.stateRsp = rt::guest::CurrentState("test")->gpr[RT_GS_RSP];
    // the handler clobbers live guest state; the kernel restores it from the context
    rt::guest::CurrentState("test")->gpr[RT_GS_RBX] = 0xdeadbeef;
    rt::guest::CurrentState("test")->ymm[2][0] = 0xee;
    m.rip += 2;
    m.rax = 7;
    m.rflags |= 0x1;  // CF
    const std::uint32_t mx = g_seen.mxcsr | 0x8000u | 0x40000u;
    std::memcpy(m.fpstate + 24, &mx, 4);
    return 0;
}

void Reset() {
    for (int s : {1, 4, 5, 8, 10, 11, 30}) ex::Remove(s);
    g_seen = Seen{};
}

TEST(guest_exceptions_vector_to_signal_freebsd_trap) {
    rt_guest_state c;
    rt_gs_init(&c);
    ex::Trap t;
    CHECK(ex::FromVector(c, ex::VecGP, (0x41 << 3) | 2, &t) && t.signo == 10 && t.code == ex::kBUS_OBJERR && t.trapno == 9);
    CHECK(ex::FromVector(c, ex::VecBP, 0, &t) && t.signo == 5 && t.code == ex::kTRAP_BRKPT && t.trapno == 3);
    CHECK(ex::FromVector(c, ex::VecOF, 0, &t) && t.signo == 8 && t.code == ex::kFPE_INTOVF && t.trapno == 20);
    CHECK(ex::FromVector(c, ex::VecDE, 0, &t) && t.signo == 8 && t.code == ex::kFPE_INTDIV && t.trapno == 18);
    CHECK(ex::FromVector(c, ex::VecUD, 0, &t) && t.signo == 4 && t.code == ex::kILL_PRVOPC && t.trapno == 1);
    CHECK(ex::FromVector(c, ex::VecAC, 0, &t) && t.signo == 10 && t.code == ex::kBUS_ADRALN && t.trapno == 14);
    c.mxcsr = 0x1f80 & ~0x200u;  // ZE unmasked
    CHECK(ex::FromVector(c, ex::VecXM, 0x04 | 0x20, &t) && t.signo == 8 && t.code == ex::kFPE_FLTDIV && t.trapno == 29);
    c.fcw = 0x037f & ~0x1u;  // IE unmasked
    c.fsw = 0x41;           // IE + stack fault
    CHECK(ex::FromVector(c, ex::VecMF, 0, &t) && t.code == ex::kFPE_FLTSUB && t.trapno == 6);
    c.fsw = 0x01;
    CHECK(ex::FromVector(c, ex::VecMF, 0, &t) && t.code == ex::kFPE_FLTINV);
    CHECK(!ex::FromVector(c, 14, 0, &t));
}

TEST(guest_exceptions_install_remove_rules) {
    prxtest::EnsureNativeBridge();
    Reset();
    const auto h = reinterpret_cast<std::uint64_t>(&Handler);
    CHECK(sceKernelInstallExceptionHandler(5, h) == SCE_KERNEL_ERROR_EINVAL);  // SIGTRAP is not installable
    CHECK(sceKernelInstallExceptionHandler(10, 0) == SCE_KERNEL_ERROR_EINVAL);
    CHECK(Fn<int (*)(int, std::uint64_t)>(g_nidInstall)(10, h) == 0);
    CHECK(sceKernelInstallExceptionHandler(10, h) == SCE_KERNEL_ERROR_EAGAIN);
    CHECK(ex::Handler(10) == h);
    CHECK(Fn<int (*)(int)>(g_nidRemove)(10) == 0);
    CHECK(ex::Handler(10) == 0);
    CHECK(sceKernelRemoveExceptionHandler(12) == SCE_KERNEL_ERROR_EINVAL);
}

// int 0x41 (eboot debug-assert break) -> #GP(0x20a) -> SIGBUS handler, which resumes after the int.
TEST(guest_exceptions_int41_runs_handler_and_resumes) {
    prxtest::EnsureNativeBridge();
    Reset();
    CHECK(sceKernelInstallExceptionHandler(10, reinterpret_cast<std::uint64_t>(&Handler)) == 0);
    rt_guest_state* c = rt::guest::CurrentState("test");
    alignas(64) static std::uint8_t stack[64 * 1024];
    const std::uint64_t top = reinterpret_cast<std::uintptr_t>(stack + sizeof(stack)) - 8;
    alignas(64) rt_guest_state before;
    std::memcpy(&before, c, sizeof(before));
    c->gpr[RT_GS_RSP] = top;
    c->gpr[RT_GS_RAX] = 1;
    c->gpr[RT_GS_RBX] = 0x1234;
    c->rip = 0x40001000;  // the int (a fault: reported at the instruction)
    c->cf = 0;
    c->zf = 1;
    c->mxcsr = 0x1f80;
    for (int i = 0; i < 32; ++i) c->ymm[1][i] = static_cast<std::uint8_t>(i + 1);
    c->ymm[2][0] = 0x55;
    ex::Hook()(c, ex::VecGP, (0x41 << 3) | 2);
    CHECK(g_seen.calls == 1);
    CHECK(g_seen.signum == 10);
    CHECK(g_seen.rip == 0x40001000 && g_seen.err == 0x20a && g_seen.trapno == 9);
    CHECK(g_seen.rax == 1 && g_seen.rsp == top);
    CHECK((g_seen.rflags & 0x40) != 0 && (g_seen.rflags & 0x2) != 0);  // ZF, reserved bit 1
    CHECK(g_seen.mxcsr == 0x1f80);
    CHECK(g_seen.xmm1[0] == 1 && g_seen.xmm1[15] == 16 && g_seen.ymm1hi[0] == 17 && g_seen.ymm1hi[15] == 32);
    // frame below the red zone, 64-byte aligned; the handler ran with rsp at the frame
    CHECK(g_seen.ucAddr + sizeof(ex::GuestUcontext) <= top - ex::RedZone && g_seen.ucAddr % 64 == 0);
    CHECK(g_seen.stateRsp == g_seen.ucAddr);
    // restored from the edited context: resume after the int, rax/CF/MXCSR edited, rest as before
    CHECK(c->rip == 0x40001002);
    CHECK(c->gpr[RT_GS_RAX] == 7 && c->cf == 1 && c->zf == 1);
    CHECK(c->gpr[RT_GS_RBX] == 0x1234 && c->gpr[RT_GS_RSP] == top);
    CHECK(c->ymm[2][0] == 0x55 && c->ymm[1][31] == 32);
    CHECK(c->mxcsr == (0x1f80u | 0x8000u));  // FZ kept; bit 18 is outside MXCSR_MASK 0x2ffff, dropped
    std::memcpy(c, &before, sizeof(before));
    Reset();
}

// No guest handler: the PS5 default action, the process ends with the signal.
TEST(guest_exceptions_no_handler_default_action) {
    prxtest::EnsureNativeBridge();
    Reset();
    const struct { int vector; int hostSignal; } cases[] = {
        {ex::VecGP, SIGBUS}, {ex::VecOF, SIGFPE}, {ex::VecBP, SIGTRAP}, {ex::VecUD, SIGILL}};
    for (const auto& k : cases) {
        std::fflush(stdout);
        std::fflush(stderr);
        const pid_t pid = fork();
        if (pid == 0) {
            rt_guest_state c;
            rt_gs_init(&c);
            c.rip = 0x40002000;
            ex::Hook()(&c, k.vector, k.vector == ex::VecGP ? 0x20a : 0);
            _exit(99);  // must not return
        }
        int raw = 0;
        waitpid(pid, &raw, 0);
        CHECK(WIFSIGNALED(raw) && WTERMSIG(raw) == k.hostSignal);
    }
}

}  // namespace
