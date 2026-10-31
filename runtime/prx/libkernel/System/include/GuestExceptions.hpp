// Guest exceptions for recompiled code (item RC-INT-HOOK).
//
// Recompiled guest code reports a precise x86 exception through recomp_exception_hook(c, vector, info)
// (recomp runtime/recomp_rt.h: #DE #BP #OF #UD #GP #MF #AC #XM; `int n` other than 3/4 is #GP with error
// code (n << 3) | 2). Hook() is libkernel's implementation; the launcher installs it with
// `recomp_exception_hook = rt::kernel::exceptions::Hook();` before the first guest thread runs.
//
// It does what the PS5 (FreeBSD amd64) kernel does for a user-mode trap:
//   * trap() maps the vector to a signal and si_code (sys/amd64/amd64/trap.c): #GP -> SIGBUS/BUS_OBJERR,
//     #AC -> SIGBUS/BUS_ADRALN, #UD -> SIGILL/ILL_PRVOPC, #BP -> SIGTRAP/TRAP_BRKPT, #DE -> SIGFPE/FPE_INTDIV,
//     #OF -> SIGFPE/FPE_INTOVF, #MF/#XM -> SIGFPE with the code of the highest-priority unmasked exception;
//   * with a guest handler installed for that signal (sceKernelInstallExceptionHandler), the interrupted
//     state goes into a guest ucontext placed below the 128-byte red zone of the guest stack, the handler
//     runs on that stack as handler(signum, &ucontext), and the (possibly edited) context is restored: the
//     recompiled code resumes at its rip (recomp_rt.h: falls through when rip is the next instruction of
//     an `int n`, else recomp_resume);
//   * with no handler, the default action: the process ends with that signal (raised on the host with
//     its default disposition), after a diagnostic naming the guest pc.
#pragma once

#include <cstddef>
#include <cstdint>

#include "guest_state.h"

namespace rt::kernel::exceptions {

// FreeBSD amd64 user-visible numbers (sys/signal.h, machine/trap.h).
enum : int { GuestSIGILL = 4, GuestSIGTRAP = 5, GuestSIGFPE = 8, GuestSIGBUS = 10, GuestSIGSEGV = 11, GuestSIGUSR1 = 30 };
enum : int { kILL_PRVOPC = 3, kTRAP_BRKPT = 1, kBUS_ADRALN = 1, kBUS_ADRERR = 2, kBUS_OBJERR = 3 };
enum : int { kFPE_INTOVF = 1, kFPE_INTDIV = 2, kFPE_FLTDIV = 3, kFPE_FLTOVF = 4, kFPE_FLTUND = 5, kFPE_FLTRES = 6, kFPE_FLTINV = 7, kFPE_FLTSUB = 8 };
enum : int { kT_PRIVINFLT = 1, kT_BPTFLT = 3, kT_ARITHTRAP = 6, kT_PROTFLT = 9, kT_ALIGNFLT = 14, kT_DIVIDE = 18, kT_OFLOW = 20, kT_XMMFLT = 29 };
// recomp runtime/recomp_rt.h vectors (x86 vector numbers).
enum : int { VecDE = 0, VecBP = 3, VecOF = 4, VecUD = 6, VecGP = 13, VecMF = 16, VecAC = 17, VecXM = 19 };

struct Trap {
    int signo = 0;   // guest signal
    int code = 0;    // si_code
    int trapno = 0;  // mc_trapno (T_*)
};
// false for a vector recompiled code never raises.
bool FromVector(const rt_guest_state& c, int vector, std::uint64_t info, Trap* out);

// The PS5 guest mcontext/ucontext (layout as AnyPS5 core/libs/prx/libkernel/System/src/Exception.cpp,
// FreeBSD amd64 mcontext_t with an 832-byte XSAVE-format fpstate: legacy FXSAVE area, XSAVE header at
// 512, YMM_Hi128 at 576).
struct GuestMcontext {
    std::uint64_t onstack, rdi, rsi, rdx, rcx, r8, r9, rax, rbx, rbp, r10, r11, r12, r13, r14, r15;
    std::uint32_t trapno;
    std::uint16_t fs, gs;
    std::uint64_t addr;
    std::uint32_t flags;
    std::uint16_t es, ds;
    std::uint64_t err, rip, cs, rflags, rsp, ss, len, fpformat, ownedfp, lbrfrom, lbrto, aux1, aux2;
    alignas(16) std::uint8_t fpstate[832];
    std::uint64_t fsbase, gsbase;
    std::uint64_t spare[6];
};
struct alignas(64) GuestUcontext {
    std::uint32_t sigmask[4];
    std::int32_t reserved[12];
    GuestMcontext mcontext;
    GuestUcontext* link;
    void* stackPointer;
    std::uint64_t stackSize;
    std::int32_t stackFlags, stackAlign, flags;
    std::int32_t spare[4];
    std::int32_t tail[3];
};
static_assert(offsetof(GuestUcontext, mcontext) == 0x40, "AnyPS5 Exception.cpp layout");
static_assert(offsetof(GuestUcontext, mcontext) + offsetof(GuestMcontext, rsp) == 0xf8, "AnyPS5 Exception.cpp layout");
static_assert(offsetof(GuestMcontext, fpstate) == 0x100 && offsetof(GuestMcontext, fsbase) == 0x440, "PS5 mcontext layout");

constexpr std::uint64_t kMC_FPFMT_XMM = 0x10002;   // FreeBSD _MC_FPFMT_XMM
constexpr std::uint64_t kMC_FPOWNED_FPU = 0x20001; // FreeBSD _MC_FPOWNED_FPU
constexpr std::uint32_t MxcsrMask = 0x2ffff;      // Zen 2 FXSAVE MXCSR_MASK (as recomp RC-XSAVE)
constexpr std::size_t RedZone = 128;

// Interrupted state <-> guest mcontext (GPRs, rip, rflags, fs/gs base, x87/SSE/AVX state).
void ToMcontext(const rt_guest_state& c, GuestMcontext* m);
void FromMcontext(const GuestMcontext& m, rt_guest_state* c);

// sceKernelInstallExceptionHandler / sceKernelRemoveExceptionHandler (PS5 libkernel semantics as AnyPS5:
// signals 1 4 8 10 11 30 only, EINVAL otherwise or for a null handler, EAGAIN when one is installed).
int Install(int signum, std::uint64_t guestHandler);
int Remove(int signum);
std::uint64_t Handler(int signum);

// The recomp_exception_hook implementation (signature of recomp_rt.h RecompExceptionHook).
void Deliver(rt_guest_state* c, int vector, std::uint64_t info);
using RecompHook = void (*)(rt_guest_state*, int, std::uint64_t);
RecompHook Hook();

}  // namespace rt::kernel::exceptions
