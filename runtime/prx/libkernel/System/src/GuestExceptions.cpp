// Guest exceptions for recompiled code: libkernel's recomp_exception_hook (item RC-INT-HOOK).
// See prx/libkernel/System/include/GuestExceptions.hpp for the contract.
//
// Sources: FreeBSD sys/amd64/amd64/trap.c trap() (user-mode vector -> signal/si_code), fpetable in
// sys/x86/x86/fpu.c (x87/SSE exception priority), AnyPS5 core/libs/prx/libkernel/System/src/Exception.cpp
// (sceKernelInstallExceptionHandler rules, guest ucontext layout, MXCSR masking after the handler).
// sceKernelRaiseException (asynchronous delivery to another thread) is not part of this file: item PX-EXC.
#include "prx/libkernel/System/include/GuestExceptions.hpp"

#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "rt/guest_call.hpp"

namespace rt::kernel::exceptions {
namespace {

constexpr std::array<int, 6> AllowedSignals{1, 4, 8, 10, 11, 30};
std::array<std::atomic<std::uint64_t>, 32> g_handlers{};

bool Allowed(int signum) {
    for (const int s : AllowedSignals)
        if (s == signum) return true;
    return false;
}

// fpetable (FreeBSD sys/x86/x86/fpu.c): the si_code of the highest-priority unmasked exception.
// bits: IE DE ZE OE UE PE (bit 0..5) as in FSW/MXCSR; sf: x87 stack fault (FSW.SF) with IE.
int FpCode(unsigned bits, bool sf) {
    if (bits & 0x01) return sf ? kFPE_FLTSUB : kFPE_FLTINV;
    if (bits & 0x02) return kFPE_FLTUND;  // denormal operand
    if (bits & 0x04) return kFPE_FLTDIV;
    if (bits & 0x08) return kFPE_FLTOVF;
    if (bits & 0x10) return kFPE_FLTUND;
    if (bits & 0x20) return kFPE_FLTRES;
    return 0;
}

void Put16(std::uint8_t* p, std::uint16_t v) { std::memcpy(p, &v, 2); }
void Put32(std::uint8_t* p, std::uint32_t v) { std::memcpy(p, &v, 4); }
void Put64(std::uint8_t* p, std::uint64_t v) { std::memcpy(p, &v, 8); }
std::uint16_t Get16(const std::uint8_t* p) { std::uint16_t v; std::memcpy(&v, p, 2); return v; }
std::uint32_t Get32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
std::uint64_t Get64(const std::uint8_t* p) { std::uint64_t v; std::memcpy(&v, p, 8); return v; }

int HostSignal(int guestSignal) {
    switch (guestSignal) {
        case GuestSIGILL: return SIGILL;
        case GuestSIGTRAP: return SIGTRAP;
        case GuestSIGFPE: return SIGFPE;
        case GuestSIGBUS: return SIGBUS;
        default: return SIGSEGV;
    }
}

const char* SignalName(int guestSignal) {
    switch (guestSignal) {
        case GuestSIGILL: return "SIGILL";
        case GuestSIGTRAP: return "SIGTRAP";
        case GuestSIGFPE: return "SIGFPE";
        case GuestSIGBUS: return "SIGBUS";
        default: return "SIGSEGV";
    }
}

[[noreturn]] void DefaultAction(const rt_guest_state& c, const Trap& t, int vector, std::uint64_t info) {
    std::fprintf(stderr,
                 "libkernel: guest exception vector %d (info 0x%llx) at guest pc 0x%llx -> %s code %d, no guest handler "
                 "installed: default action (process terminates)\n",
                 vector, static_cast<unsigned long long>(info), static_cast<unsigned long long>(c.rip), SignalName(t.signo), t.code);
    std::fflush(stderr);
    const int sig = HostSignal(t.signo);
    std::signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    std::raise(sig);
    std::abort();
}

}  // namespace

bool FromVector(const rt_guest_state& c, int vector, std::uint64_t info, Trap* out) {
    switch (vector) {
        case VecDE: *out = {GuestSIGFPE, kFPE_INTDIV, kT_DIVIDE}; return true;
        case VecBP: *out = {GuestSIGTRAP, kTRAP_BRKPT, kT_BPTFLT}; return true;
        case VecOF: *out = {GuestSIGFPE, kFPE_INTOVF, kT_OFLOW}; return true;
        case VecUD: *out = {GuestSIGILL, kILL_PRVOPC, kT_PRIVINFLT}; return true;
        case VecGP: *out = {GuestSIGBUS, kBUS_OBJERR, kT_PROTFLT}; return true;
        case VecAC: *out = {GuestSIGBUS, kBUS_ADRALN, kT_ALIGNFLT}; return true;
        case VecMF: {  // fputrap_x87: status & ~control, stack fault from FSW.SF
            const unsigned bits = static_cast<unsigned>(c.fsw & ~c.fcw) & 0x3fu;
            *out = {GuestSIGFPE, FpCode(bits, (c.fsw & 0x40u) != 0), kT_ARITHTRAP};
            return true;
        }
        case VecXM: {  // fputrap_sse: the exceptions the instruction detected that MXCSR does not mask
            const unsigned bits = static_cast<unsigned>(info & ~(static_cast<std::uint64_t>(c.mxcsr) >> 7)) & 0x3fu;
            *out = {GuestSIGFPE, FpCode(bits, false), kT_XMMFLT};
            return true;
        }
        default: return false;
    }
}

void ToMcontext(const rt_guest_state& c, GuestMcontext* m) {
    std::memset(m, 0, sizeof(*m));
    m->rdi = c.gpr[RT_GS_RDI];
    m->rsi = c.gpr[RT_GS_RSI];
    m->rdx = c.gpr[RT_GS_RDX];
    m->rcx = c.gpr[RT_GS_RCX];
    m->r8 = c.gpr[RT_GS_R8];
    m->r9 = c.gpr[RT_GS_R9];
    m->rax = c.gpr[RT_GS_RAX];
    m->rbx = c.gpr[RT_GS_RBX];
    m->rbp = c.gpr[RT_GS_RBP];
    m->r10 = c.gpr[RT_GS_R10];
    m->r11 = c.gpr[RT_GS_R11];
    m->r12 = c.gpr[RT_GS_R12];
    m->r13 = c.gpr[RT_GS_R13];
    m->r14 = c.gpr[RT_GS_R14];
    m->r15 = c.gpr[RT_GS_R15];
    m->rsp = c.gpr[RT_GS_RSP];
    m->rip = c.rip;
    m->rflags = rt_gs_get_rflags(&c);
    m->cs = 0x43;  // FreeBSD amd64 GUCODE_SEL | SEL_UPL
    m->ss = 0x3b;  // GUDATA_SEL | SEL_UPL
    m->fsbase = c.fs_base;
    m->gsbase = c.gs_base;
    m->len = sizeof(GuestMcontext);
    m->fpformat = kMC_FPFMT_XMM;
    m->ownedfp = kMC_FPOWNED_FPU;
    // FXSAVE legacy area (SDM Vol.1 10.5.1, 64-bit format).
    std::uint8_t* f = m->fpstate;
    Put16(f + 0, c.fcw);
    Put16(f + 2, c.fsw);
    f[4] = c.ftw;
    Put16(f + 6, c.fop);
    Put64(f + 8, c.fip);
    Put64(f + 16, c.fdp);
    Put32(f + 24, c.mxcsr);
    Put32(f + 28, MxcsrMask);
    for (int i = 0; i < 8; ++i) std::memcpy(f + 32 + 16 * i, c.st[i], 10);
    for (int i = 0; i < 16; ++i) std::memcpy(f + 160 + 16 * i, c.ymm[i], 16);
    // XSAVE header: x87 | SSE | AVX present; YMM_Hi128 at its standard-format offset 576.
    Put64(f + 512, 7);
    for (int i = 0; i < 16; ++i) std::memcpy(f + 576 + 16 * i, c.ymm[i] + 16, 16);
}

void FromMcontext(const GuestMcontext& m, rt_guest_state* c) {
    c->gpr[RT_GS_RDI] = m.rdi;
    c->gpr[RT_GS_RSI] = m.rsi;
    c->gpr[RT_GS_RDX] = m.rdx;
    c->gpr[RT_GS_RCX] = m.rcx;
    c->gpr[RT_GS_R8] = m.r8;
    c->gpr[RT_GS_R9] = m.r9;
    c->gpr[RT_GS_RAX] = m.rax;
    c->gpr[RT_GS_RBX] = m.rbx;
    c->gpr[RT_GS_RBP] = m.rbp;
    c->gpr[RT_GS_R10] = m.r10;
    c->gpr[RT_GS_R11] = m.r11;
    c->gpr[RT_GS_R12] = m.r12;
    c->gpr[RT_GS_R13] = m.r13;
    c->gpr[RT_GS_R14] = m.r14;
    c->gpr[RT_GS_R15] = m.r15;
    c->gpr[RT_GS_RSP] = m.rsp;
    c->rip = m.rip;
    // Only user-changeable flags come from the context (FreeBSD set_mcontext keeps the rest). Of
    // PSL_USERCHANGE (CF PF AF ZF SF TF DF OF NT AC ID) the status flags and DF are taken; TF/AC are not
    // modelled by recompiled code (popf setting them traps loudly), NT/ID have no effect at CPL3.
    constexpr std::uint64_t UserChange = 0x1 | 0x4 | 0x10 | 0x40 | 0x80 | 0x400 | 0x800;
    const std::uint64_t old = rt_gs_get_rflags(c);
    rt_gs_set_rflags(c, (old & ~UserChange) | (m.rflags & UserChange));
    c->fs_base = m.fsbase;
    c->gs_base = m.gsbase;
    const std::uint8_t* f = m.fpstate;
    c->fcw = Get16(f + 0);
    c->fsw = Get16(f + 2);
    c->ftw = f[4];
    c->fop = static_cast<std::uint16_t>(Get16(f + 6) & 0x7ffu);
    c->fip = Get64(f + 8);
    c->fdp = Get64(f + 16);
    // AnyPS5 CallHandler: the handler's MXCSR is masked with the context's MXCSR_MASK.
    const std::uint32_t mask = Get32(f + 28);
    c->mxcsr = Get32(f + 24) & (mask != 0 ? mask : 0xffbfu);
    for (int i = 0; i < 8; ++i) std::memcpy(c->st[i], f + 32 + 16 * i, 10);
    for (int i = 0; i < 16; ++i) std::memcpy(c->ymm[i], f + 160 + 16 * i, 16);
    if (Get64(f + 512) & 4)
        for (int i = 0; i < 16; ++i) std::memcpy(c->ymm[i] + 16, f + 576 + 16 * i, 16);
}

int Install(int signum, std::uint64_t guestHandler) {
    if (!Allowed(signum) || guestHandler == 0) return SCE_KERNEL_ERROR_EINVAL;
    std::uint64_t expected = 0;
    if (!g_handlers[static_cast<std::size_t>(signum)].compare_exchange_strong(expected, guestHandler, std::memory_order_acq_rel))
        return SCE_KERNEL_ERROR_EAGAIN;
    return 0;
}

int Remove(int signum) {
    if (!Allowed(signum)) return SCE_KERNEL_ERROR_EINVAL;
    g_handlers[static_cast<std::size_t>(signum)].store(0, std::memory_order_release);
    return 0;
}

std::uint64_t Handler(int signum) {
    if (signum <= 0 || signum >= static_cast<int>(g_handlers.size())) return 0;
    return g_handlers[static_cast<std::size_t>(signum)].load(std::memory_order_acquire);
}

void Deliver(rt_guest_state* c, int vector, std::uint64_t info) {
    Trap t;
    if (!FromVector(*c, vector, info, &t)) {
        std::fprintf(stderr, "libkernel: recomp_exception_hook: unknown vector %d at guest pc 0x%llx\n", vector,
                     static_cast<unsigned long long>(c->rip));
        std::abort();
    }
    const std::uint64_t handler = Handler(t.signo);
    if (handler == 0) DefaultAction(*c, t, vector, info);
    if (rt::guest::CurrentState("recomp_exception_hook") != c) {
        std::fprintf(stderr, "libkernel: recomp_exception_hook: the faulting context is not the calling thread's guest state\n");
        std::abort();
    }
    // The signal frame: below the interrupted code's red zone, 64-byte aligned (XSAVE image).
    const std::uint64_t rsp = c->gpr[RT_GS_RSP];
    const std::uint64_t frame = (rsp - RedZone - sizeof(GuestUcontext)) & ~static_cast<std::uint64_t>(63);
    auto* uc = reinterpret_cast<GuestUcontext*>(frame);
    std::memset(uc, 0, sizeof(*uc));
    ToMcontext(*c, &uc->mcontext);
    uc->mcontext.trapno = static_cast<std::uint32_t>(t.trapno);
    uc->mcontext.err = vector == VecGP ? info : 0;  // tf_err: the #GP error code (int n: (n << 3) | 2)
    uc->mcontext.addr = 0;                          // tf_addr is only set for page faults
    // The handler runs on the guest stack below the frame; everything it may clobber is restored from
    // the (possibly edited) context afterwards. The snapshot keeps bridge-owned fields as they were.
    alignas(64) rt_guest_state saved;
    std::memcpy(&saved, c, sizeof(saved));
    c->gpr[RT_GS_RSP] = frame;
    rt::guest::Call("guest exception handler", handler, {static_cast<std::uint64_t>(t.signo), frame});
    GuestMcontext edited;
    std::memcpy(&edited, &uc->mcontext, sizeof(edited));
    std::memcpy(c, &saved, sizeof(saved));
    FromMcontext(edited, c);
}

namespace {
void HookEntry(rt_guest_state* c, int vector, std::uint64_t info) { Deliver(c, vector, info); }
}  // namespace

RecompHook Hook() { return &HookEntry; }

}  // namespace rt::kernel::exceptions

extern "C" {

APS5_EXPORT("WkwEd3N7w0Y", sceKernelInstallExceptionHandler);
APS5_EXPORT("Qhv5ARAoOEc", sceKernelRemoveExceptionHandler);

int APS5_VABI sceKernelInstallExceptionHandler(int signum, std::uint64_t handler) {
    return rt::kernel::exceptions::Install(signum, handler);
}

int APS5_VABI sceKernelRemoveExceptionHandler(int signum) {
    return rt::kernel::exceptions::Remove(signum);
}

}
