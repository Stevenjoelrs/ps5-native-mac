/* backend_x86_64.c — reference backend: runs the original x86-64 snippet.
 *
 * The snippets object (corpus/snippets.o) is linked into this executable
 * with section .dtcode at DT_CODE_BASE, so t->code_addr is directly
 * executable. Before every run the backend checks the bytes at code_addr
 * equal the corpus copy (guards against a stale link).
 *
 * Faults: SIGFPE/SIGSEGV/SIGBUS/SIGILL/SIGTRAP raised inside a snippet are
 * converted into dt_exception values with the precise state taken from the
 * signal ucontext (GPRs, RFLAGS, FXSAVE image, and YMM upper halves from the
 * XSAVE extension of the signal frame when the kernel/emulator provides it).
 * Handlers run on an alternate stack so the guest stack (inside the arena)
 * is never written by signal delivery. A per-test alarm (DT_TIMEOUT_S)
 * turns a runaway snippet into DT_EXC_OTHER.
 */
#define _GNU_SOURCE
#include "../abi/difftest_abi.h"
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "backend_x86_64.c must be built for x86-64"
#endif

#define DT_TIMEOUT_S 5

/* TLS used by backend_x86_64.S (local-exec @tpoff). */
__thread dt_state dt_tls_out __attribute__((aligned(64)));
__thread uint8_t  dt_tls_fx[512] __attribute__((aligned(64)));
__thread uint8_t  dt_tls_stack[4096] __attribute__((aligned(64)));
__thread uint64_t dt_tls_hostrsp;
__thread uint64_t dt_tls_target;

static __thread sigjmp_buf dt_tls_jb;
static __thread volatile int dt_tls_active;
static __thread uint64_t dt_tls_code_addr;
static __thread dt_state dt_tls_fault;

void dt_x86_enter(const dt_state *st, const void *fximage, uint64_t target);

const char *dt_backend_name(void) { return "x86_64-native"; }

static void fx_to_state(const uint8_t *fx, dt_state *s) {
    memcpy(&s->fcw, fx + 0, 2);
    memcpy(&s->fsw, fx + 2, 2);
    s->ftw = fx[4];
    memcpy(&s->mxcsr, fx + 24, 4);
    for (int i = 0; i < 8; i++) {
        memset(s->st[i], 0, 16);
        memcpy(s->st[i], fx + 32 + 16 * i, 10);
    }
    for (int r = 0; r < 16; r++) memcpy(s->ymm[r], fx + 160 + 16 * r, 16);
}

static void state_to_fx(const dt_state *s, uint8_t *fx) {
    memset(fx, 0, 512);
    memcpy(fx + 0, &s->fcw, 2);
    memcpy(fx + 2, &s->fsw, 2);
    fx[4] = s->ftw;
    memcpy(fx + 24, &s->mxcsr, 4);
    uint32_t mask = 0xFFFF;
    memcpy(fx + 28, &mask, 4);
    for (int i = 0; i < 8; i++) memcpy(fx + 32 + 16 * i, s->st[i], 10);
    for (int r = 0; r < 16; r++) memcpy(fx + 160 + 16 * r, s->ymm[r], 16);
}

static void on_fault(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = (ucontext_t *)uc_;
    if (!dt_tls_active) {
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }
    dt_state *s = &dt_tls_fault;
    memset(s, 0, sizeof *s);
    greg_t *g = uc->uc_mcontext.gregs;
    s->gpr[DT_RAX] = g[REG_RAX]; s->gpr[DT_RCX] = g[REG_RCX];
    s->gpr[DT_RDX] = g[REG_RDX]; s->gpr[DT_RBX] = g[REG_RBX];
    s->gpr[DT_RSP] = g[REG_RSP]; s->gpr[DT_RBP] = g[REG_RBP];
    s->gpr[DT_RSI] = g[REG_RSI]; s->gpr[DT_RDI] = g[REG_RDI];
    s->gpr[DT_R8]  = g[REG_R8];  s->gpr[DT_R9]  = g[REG_R9];
    s->gpr[DT_R10] = g[REG_R10]; s->gpr[DT_R11] = g[REG_R11];
    s->gpr[DT_R12] = g[REG_R12]; s->gpr[DT_R13] = g[REG_R13];
    s->gpr[DT_R14] = g[REG_R14]; s->gpr[DT_R15] = g[REG_R15];
    s->rflags = (uint64_t)g[REG_EFL];
    s->fault_off = (uint64_t)g[REG_RIP] - dt_tls_code_addr;
    s->valid = DT_VALID_GPR | DT_VALID_RFLAGS;
    const uint8_t *fx = (const uint8_t *)uc->uc_mcontext.fpregs;
    if (fx) {
        fx_to_state(fx, s);
        s->valid |= DT_VALID_XMM | DT_VALID_X87 | DT_VALID_MXCSR;
        uint32_t magic1, xsize;
        memcpy(&magic1, fx + 464, 4);
        memcpy(&xsize, fx + 468, 4);
        if (magic1 == 0x46505853u && xsize >= 576 + 256) {
            uint64_t xstate_bv;
            memcpy(&xstate_bv, fx + 512, 8);
            for (int r = 0; r < 16; r++) {
                if (xstate_bv & 4) memcpy(s->ymm[r] + 16, fx + 576 + 16 * r, 16);
                else memset(s->ymm[r] + 16, 0, 16); /* YMM in init state */
            }
            s->valid |= DT_VALID_YMM_HI;
        }
    }
    switch (sig) {
    case SIGFPE:
        s->exception = (si->si_code == FPE_INTDIV || si->si_code == FPE_INTOVF) ? DT_EXC_DE
                       : DT_EXC_XM;
        break;
    case SIGSEGV: s->exception = (si->si_code == SI_KERNEL) ? DT_EXC_GP : DT_EXC_PF; break;
    case SIGBUS:  s->exception = (si->si_code == BUS_ADRALN) ? DT_EXC_AC : DT_EXC_GP; break;
    case SIGILL:  s->exception = DT_EXC_UD; break;
    case SIGTRAP: s->exception = DT_EXC_BP; break;
    default:      s->exception = DT_EXC_OTHER; break;
    }
    siglongjmp(dt_tls_jb, 1);
}

static int install_altstack(void) {
    stack_t ss;
    ss.ss_size = 1 << 16;
    ss.ss_sp = malloc(ss.ss_size);
    ss.ss_flags = 0;
    return ss.ss_sp ? sigaltstack(&ss, NULL) : -1;
}

int dt_backend_init(uint8_t *arena, uint64_t arena_size) {
    (void)arena_size;
    if ((uint64_t)(uintptr_t)arena != DT_ARENA_BASE) {
        fprintf(stderr, "x86 backend: arena must be at DT_ARENA_BASE (identity)\n");
        return -1;
    }
    if (install_altstack()) return -1;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    int sigs[] = { SIGFPE, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGALRM };
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
        if (sigaction(sigs[i], &sa, NULL)) return -1;
    return 0;
}

/* Threads other than main must call this once (litmus driver does). */
int dt_backend_thread_init(void) { return install_altstack(); }

int dt_backend_run(const dt_test *t, dt_state *st, uint8_t *arena) {
    (void)arena;
    if (memcmp((const void *)(uintptr_t)t->code_addr, t->code, t->code_len)) {
        fprintf(stderr, "x86 backend: code bytes at %#llx differ from corpus for %s (stale link?)\n",
                (unsigned long long)t->code_addr, t->id);
        return 1;
    }
    static __thread uint8_t fx[512] __attribute__((aligned(64)));
    state_to_fx(st, fx);
    dt_tls_code_addr = t->code_addr;
    int threaded = (t->flags & DT_TF_LITMUS) != 0;
    if (sigsetjmp(dt_tls_jb, 1) == 0) {
        dt_tls_active = 1;
        if (!threaded) alarm(DT_TIMEOUT_S);
        dt_x86_enter(st, fx, t->code_addr);
        if (!threaded) alarm(0);
        dt_tls_active = 0;
        dt_state out = dt_tls_out;
        fx_to_state(dt_tls_fx, &out);
        /* fx_to_state wrote xmm low halves; keep the full ymm saved by vmovdqu. */
        memcpy(out.ymm, dt_tls_out.ymm, sizeof out.ymm);
        out.exception = DT_EXC_NONE;
        out.fault_off = 0;
        out.valid = DT_VALID_ALL;
        *st = out;
    } else {
        if (!threaded) alarm(0);
        dt_tls_active = 0;
        __asm__ volatile("fninit\n\tpush $0x1F80\n\tldmxcsr (%%rsp)\n\tadd $8,%%rsp\n\tcld" ::: "memory");
        *st = dt_tls_fault;
    }
    return 0;
}
