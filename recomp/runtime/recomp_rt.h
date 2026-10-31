/* recomp_rt.h — runtime contract between AOT-recompiled guest code and the host.
 *
 * Guest model: guest virtual address == host virtual address (identity mapping,
 * same as AnyPS5's native relinked executables). Guest GPRs live in host locals
 * inside each recompiled function and are spilled to RecompCtx at calls,
 * returns and runtime helper calls. Flags are computed eagerly into locals and
 * left to the C compiler's dead-store elimination.
 *
 * Memory ordering (x86 TSO on a weakly ordered arm64 host):
 *   RECOMP_TSO=0  plain accesses (single-threaded tests only)
 *   RECOMP_TSO=1  (default) non-stack loads are followed by `dmb ishld` and
 *                 non-stack stores are preceded by `dmb ishst`; this restores
 *                 load->load, load->store and store->store order, which is
 *                 exactly what TSO adds over arm64. Stack-relative accesses
 *                 (base rsp, or rbp in a frame-pointer function) stay plain.
 *   LOCK-prefixed and implicitly locked ops (xchg mem) are atomic RMWs through
 *   recomp_xadd/xchg/cas (below): xadd/xchg/cmpxchg map to one native atomic when
 *   the operand is naturally aligned, every other lockable RMW is a seq_cst CAS
 *   loop; misaligned and split-lock operands take the paths of recomp_atomic.h.
 *   All are followed by RECOMP_LOCK_FENCE().
 */
#ifndef RECOMP_RT_H
#define RECOMP_RT_H

#include "guest_state.h"

#include <stdint.h>
#include <string.h>

#include "recomp_atomic.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef RECOMP_TSO
#define RECOMP_TSO 1
#endif

/* The recompiler and host bridge share one architectural image.  Keep this as
 * a typedef rather than a second hand-maintained struct so libkernel, PRX
 * thunks, signals, and generated code cannot drift in layout.  0x0BC is atomic_slot
 * (RC-MEM-SPLITLOCK, recomp_atomic.h) in shared/guest_state.h since shared 4c05e37. */
typedef rt_guest_state RecompCtx;

#ifdef __cplusplus
#define RECOMP_STATIC_ASSERT static_assert
#else
#define RECOMP_STATIC_ASSERT _Static_assert
#endif
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, gpr) == 0x000, "gpr offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, cf) == 0x080, "flags offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, fs_base) == 0x088, "fs_base offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, rip) == 0x098, "rip offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, thread) == 0x0A0, "thread offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, mxcsr) == 0x0A8, "mxcsr offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, ymm) == 0x0C0, "ymm offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, fcw) == 0x0AC, "fcw offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, rflags_other) == 0x0B0, "rflags_other offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, ftw) == 0x0B8, "ftw offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, atomic_slot) == 0x0BC, "atomic_slot offset (guest_state.h, RC-MEM-SPLITLOCK)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, st) == 0x2C0, "st offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, fip) == 0x340, "fip offset (guest_state.h)");
RECOMP_STATIC_ASSERT(__builtin_offsetof(RecompCtx, dispatch_pc) == 0x370, "dispatch_pc offset (guest_state.h)");
RECOMP_STATIC_ASSERT(sizeof(RecompCtx) == 0x380, "RecompCtx size (guest_state.h)");

/* Zero all guest state and set the process-start values of guest_state.h rt_gs_init: MXCSR 0x1F80,
 * FCW 0x037F, RFLAGS bit 1 and IF, empty x87 stack. */
static inline void recomp_ctx_init(RecompCtx* c) {
    rt_gs_init(c);
}
/* Architectural RFLAGS <-> split representation (status flags + DF unpacked, rest in rflags_other). */
static inline uint64_t recomp_get_rflags(const RecompCtx* c) {
    return rt_gs_get_rflags(c);
}
static inline void recomp_set_rflags(RecompCtx* c, uint64_t v) {
    rt_gs_set_rflags(c, v);
}

typedef void (*RecompFn)(RecompCtx*);

typedef struct RecompEntry {
    uint64_t guest;
    RecompFn fn;
    const char* name;
} RecompEntry;

/* A generated translation unit normally exposes one static `recomp_table`.
 * Real PS5 packages have an eboot plus many PRX images, though, so a launcher
 * can register additional generated tables before starting guest threads.
 * `guest` values remain link-time addresses; `load_bias` is added only while
 * dispatching. Registration is intentionally a pre-launch operation (the
 * table is read lock-free by guest threads after registration). */
#define RECOMP_MAX_MODULES 128
int recomp_register_module(const RecompEntry* table, uint64_t count, uint64_t load_bias, const char* name);
int recomp_unregister_module(const RecompEntry* table, uint64_t count, uint64_t load_bias);
void recomp_clear_modules(void);
/* Return the entry record for a runtime address, or NULL.  This is useful to
 * launchers that need a stable name/module association for diagnostics. */
const RecompEntry* recomp_lookup_entry(uint64_t guest_runtime_addr);

/* Runtime load bias: (address the guest image was mapped at) - (its link
 * address). 0 for ET_EXEC images mapped at their link address. Every guest
 * code/data address the lifter materialises is emitted as rb + link_address. */
extern uint64_t recomp_load_bias;

/* Per-guest-context load bias for generated prefixed modules.  New launchers
 * should set this before entering a PRX and let the runtime update it for
 * indirect cross-module calls.  The valid bit lives in the reserved tail of
 * RecompCtx, so contexts created by older callers remain compatible: when it
 * is clear these helpers return the legacy process-global `recomp_load_bias`.
 * A bias of zero is valid (ET_EXEC images), hence the explicit valid bit. */
void recomp_ctx_set_load_bias(RecompCtx* c, uint64_t load_bias);
void recomp_ctx_clear_load_bias(RecompCtx* c);
uint64_t recomp_ctx_load_bias(const RecompCtx* c);

/* Provided by the generated translation unit. */
extern const RecompEntry recomp_table[];
extern const uint64_t recomp_table_count;

/* Optional launcher-owned lookup for modules that are not in the static registry.  The hook is
 * consulted only after the built-in table/module registry misses, and may return the owning
 * module's load bias for cross-module guest-context updates. */
typedef RecompFn (*RecompLookupHook)(uint64_t guest_runtime_addr, uint64_t* load_bias_out);
extern RecompLookupHook recomp_lookup_hook;
/* The loader's overridden guest entries (ldr_override_install): recomp_resolve asks recomp_lookup_hook for these
 * before the module tables, so intra-module indirect calls reach the host wrapper too. */
void recomp_set_override_vas(const uint64_t* vas, uint32_t n);

/* Provided by recomp_rt.c */
RecompFn recomp_lookup(uint64_t guest_runtime_addr);        /* NULL on miss */
void recomp_call_indirect(RecompCtx* c, uint64_t target, uint64_t site) __attribute__((noinline));
/* Resolve an indirect tail-transfer target; aborts with a diagnostic on a miss.
 * Used as RECOMP_TAIL(recomp_resolve(c, t, site)(c)) so indirect tail calls
 * (jmp reg / jmp [mem]) never grow the host stack. */
RecompFn recomp_resolve(RecompCtx* c, uint64_t target, uint64_t site);
_Noreturn void recomp_bad_jump(RecompCtx* c, uint64_t site, uint64_t target);
_Noreturn void recomp_trap(RecompCtx* c, uint64_t site, const char* what);

/* ---- guest exceptions (item RC-EXC-DE) ------------------------------------------------------
 * A faulting guest instruction (div/idiv #DE, misaligned aligned-SSE or cmpxchg16b #GP, ud2 #UD,
 * int3 #BP, unmasked SIMD FP #XM, ...) is delivered PRECISELY: the generated code spills the
 * architectural state as it was BEFORE the faulting instruction and calls recomp_raise(), which sets
 * c->last_pc to the reported guest rip: the faulting instruction for faults (#DE #UD #GP #XM), the
 * NEXT instruction for the int3 trap (#BP), as the CPU reports them (SDM Vol.3 6.5). recomp_raise hands it to recomp_exception_hook, which the runtime installs
 * (libkernel: translate to the guest signal / UserContext, run the guest handler). If the hook
 * returns, execution resumes at c->last_pc through the build-time address table (a guest handler that
 * changed rip to a recompiled function entry, e.g. a longjmp-style landing); a rip that is not an
 * entry aborts with a diagnostic. With no hook installed the fault is fatal and loud.
 * `vector` is the x86 vector number; `info` is vector specific (#XM: the MXCSR exception bits the
 * instruction detected, else 0; #GP(0) carries no address, as on the CPU). */
enum {
    RECOMP_EXC_DE = 0, RECOMP_EXC_BP = 3, RECOMP_EXC_UD = 6, RECOMP_EXC_GP = 13,
    RECOMP_EXC_MF = 16, RECOMP_EXC_AC = 17, RECOMP_EXC_XM = 19
};
typedef void (*RecompExceptionHook)(RecompCtx* c, int vector, uint64_t info);
extern RecompExceptionHook recomp_exception_hook;
void recomp_raise(RecompCtx* c, int vector, uint64_t site, uint64_t info) __attribute__((cold, noinline));
RecompFn recomp_resume(RecompCtx* c);
/* Non-local transfers (C++ exception resume through libunwind's jumpto, longjmp): a lifted function that loads
 * rsp from memory turns its ret / indirect jmp into "continue at pc = dispatch_pc with rsp = module_context_reserved"
 * (both runtime values) and returns; after every call the caller returns too unless its post-call rsp is the target,
 * where execution continues (plain return address) or enters the landing pad through recomp_unwind_land, which
 * resolves dispatch_pc like recomp_resolve (function entry or interior alias: recompc --landing-pads). */
RecompFn recomp_unwind_land(RecompCtx* c, uint64_t site);
/* ---- software interrupts `int n` (item RC-EBOOT-DIAG, docs/EBOOT_DIAG.md) -------------------------
 * PS5 titles keep `int 0x41` / `int 0x45` debug-assert breaks behind a "debugger attached" flag. On the
 * PS5's FreeBSD kernel only vectors 3 (#BP) and 4 (#OF) are user gates (SEL_UPL); any other `int n` at
 * CPL3 is #GP with error code (n << 3) | 2 (IDT bit) reported at the int instruction (a fault), which
 * FreeBSD's trap() turns into SIGBUS / BUS_OBJERR (T_PROTFLT). AnyPS5 leaves the instruction to run
 * natively, so it faults on the host the same way (Windows access violation, Linux SIGSEGV) and its
 * crash reporter ends the process. recomp_rt_int(n, c, site) reproduces the PS5 behaviour: the generated
 * code spills the state before the instruction and calls it; it raises the guest exception through
 * recomp_exception_hook (vector RECOMP_EXC_GP, info = the error code; n == 3: RECOMP_EXC_BP reported
 * at site + 2, n == 4: RECOMP_EXC_OF likewise), so libkernel delivers the guest SIGBUS (SIGTRAP for 3)
 * to the title's handler. It returns 1 when the hook left c->last_pc at site + 2 (a handler that resumes
 * after the int, e.g. a debug-break "continue"): the generated code then reloads the state and falls
 * through. Otherwise execution resumes at c->last_pc through recomp_resume (aborts if not an entry).
 * With no hook installed (no guest handler can exist) it prints the site and raises the host signal
 * the PS5 default action would give: SIGBUS (SIGTRAP for 3, SIGFPE for 4: FreeBSD trap() T_OFLOW) with its default disposition, i.e. the
 * process ends abnormally, as on the console with no debugger attached. `int 0x80` is refused by recompc. */
enum { RECOMP_EXC_OF = 4 };
int recomp_rt_int(unsigned n, RecompCtx* c, uint64_t site) __attribute__((cold, noinline));
/* ---- raw syscalls (item RC-SYSCALL) ---------------------------------------------------------
 * A recompiled `syscall` spills the guest state and calls recomp_syscall(c, runtime address of the
 * syscall instruction). FreeBSD/PS5 amd64 convention: number in rax, arguments rdi rsi rdx r10 r8 r9;
 * result rax (and rdx) with CF = 0, or errno in rax with CF = 1; rcx = return rip, r11 = rflags.
 * Syscall 0 (syscall) and 198 (__syscall) are indirect (number in rdi). The runtime (libkernel port)
 * installs one handler per number in recomp_syscall_table: it receives the six arguments and
 * ret[2] = {0, guest rdx}, and returns 0 (success: rax = ret[0], rdx = ret[1]), a positive errno,
 * RECOMP_ERESTART (re-execute) or RECOMP_EJUSTRETURN (the handler set the context itself).
 * A number with no handler is a loud fatal error (never silently ENOSYS). */
#define RECOMP_NSYSCALL 1024
#define RECOMP_ERESTART (-1)
#define RECOMP_EJUSTRETURN (-2)
typedef int (*RecompSyscallFn)(RecompCtx* c, const uint64_t args[6], uint64_t ret[2]);
extern RecompSyscallFn recomp_syscall_table[RECOMP_NSYSCALL];
void recomp_syscall(RecompCtx* c, uint64_t site);

/* ---- system instructions (item RC-SYS) ---------------------------------------------------------
 * rdtsc/rdtscp return recomp_rdtsc(): the runtime sets recomp_tsc_hook to its sceKernelReadTsc so
 * both report the identical counter (item P-12); without a hook it is platform::ReadCycleCounter's
 * source (mach_absolute_time on macOS, CNTVCT_EL0 on Linux arm64). rdtscp's ECX (IA32_TSC_AUX) and
 * rdpid return recomp_tsc_aux() = recomp_cpu_hook() (FreeBSD stores the CPU number), default 0.
 * cpuid answers as the PS5's Zen 2 (recomp_cpuid.inc, docs/CPUID_PS5.md). XCR0 = 0x7. */
extern uint64_t (*recomp_tsc_hook)(void);
extern uint32_t (*recomp_cpu_hook)(void);
uint64_t recomp_rdtsc(void);
uint32_t recomp_tsc_aux(void);
void recomp_cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4]);
#define RECOMP_XCR0 0x7ull
/* Host-side helper: call a recompiled guest function with SysV integer args. */
uint64_t recomp_guest_call(RecompCtx* c, uint64_t guest_fn, int nargs, const uint64_t* args);

/* Guaranteed tail call between recompiled functions (all share one signature),
 * so guest tail-call chains never grow the host stack. */
#if defined(__clang__)
#define RECOMP_TAIL(call) __attribute__((musttail)) return call
#else
#define RECOMP_TAIL(call) do { call; return; } while (0)
#endif

/* ---- memory access -------------------------------------------------- */
#if defined(__aarch64__) && RECOMP_TSO
#define RECOMP_FENCE_LD() __asm__ volatile("dmb ishld" ::: "memory")
#define RECOMP_FENCE_ST() __asm__ volatile("dmb ishst" ::: "memory")
#else
#define RECOMP_FENCE_LD() __asm__ volatile("" ::: "memory")
#define RECOMP_FENCE_ST() __asm__ volatile("" ::: "memory")
#endif

/* Trailing barrier for LOCK-prefixed / implicitly locked operations, which are
 * full fences on x86. A seq_cst LSE atomic (casal/ldaddal/swpal) already orders
 * every earlier access before every later one; an LL/SC loop (ldaxr/stlxr, or
 * the outline-atomics fallback on cores without LSE) does not order an earlier
 * plain store against a later plain load, so add `dmb ish` there. */
#if defined(__aarch64__) && !defined(__ARM_FEATURE_ATOMICS)
#define RECOMP_LOCK_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#else
#define RECOMP_LOCK_FENCE() ((void)0)
#endif

#define RECOMP_DEF_MEM(bits)                                                                    \
    static inline uint64_t RD##bits(uint64_t a) {                                               \
        uint##bits##_t v; memcpy(&v, (const void*)(uintptr_t)a, sizeof v); RECOMP_FENCE_LD();   \
        return v; }                                                                             \
    static inline void WR##bits(uint64_t a, uint64_t v) {                                       \
        uint##bits##_t t = (uint##bits##_t)v; RECOMP_FENCE_ST();                                \
        memcpy((void*)(uintptr_t)a, &t, sizeof t); }                                            \
    static inline uint64_t SRD##bits(uint64_t a) {                                              \
        uint##bits##_t v; memcpy(&v, (const void*)(uintptr_t)a, sizeof v); return v; }          \
    static inline void SWR##bits(uint64_t a, uint64_t v) {                                      \
        uint##bits##_t t = (uint##bits##_t)v; memcpy((void*)(uintptr_t)a, &t, sizeof t); }
RECOMP_DEF_MEM(8)
RECOMP_DEF_MEM(16)
RECOMP_DEF_MEM(32)
RECOMP_DEF_MEM(64)

/* ---- locked operations (recomp_atomic.h, item RC-MEM-SPLITLOCK) ----------------------------------
 * recomp_casN(c, a, &expected, desired): seq_cst compare-and-swap of the N-bit guest operand at a
 * (any alignment); on failure expected = current value. recomp_xaddN / recomp_xchgN return the old
 * value. recomp_ldN is the initial (non-atomic, plain) guess for a CAS loop. */
static inline RecompAtomSlot* recomp_atom_enter(RecompCtx* c) {
    RecompAtomSlot* s = &recomp_atom_slots[c->atomic_slot & (RECOMP_ATOM_SLOTS - 1)];
    if (__builtin_expect(__atomic_load_n(&s->owner, __ATOMIC_RELAXED) != c, 0)) return 0;
    __atomic_store_n(&s->busy, 1u, __ATOMIC_SEQ_CST);                 /* stlr */
    if (__builtin_expect(__atomic_load_n(&recomp_atom_gate, __ATOMIC_SEQ_CST) != 0, 0)) {  /* ldar */
        __atomic_store_n(&s->busy, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    return s;
}
static inline void recomp_atom_exit(RecompAtomSlot* s) { __atomic_store_n(&s->busy, 0u, __ATOMIC_RELEASE); }

#define RECOMP_DEF_LOCKED(bits)                                                                              \
    static inline uint##bits##_t recomp_ld##bits(uint64_t a) {                                               \
        uint##bits##_t v; memcpy(&v, (const void*)(uintptr_t)a, sizeof v); return v; }                       \
    static inline bool recomp_cas##bits(RecompCtx* c, uint64_t a, uint##bits##_t* e, uint##bits##_t d) {    \
        if (__builtin_expect((a & (bits / 8 - 1)) == 0, 1)) {                                                \
            RecompAtomSlot* s = recomp_atom_enter(c);                                                        \
            if (__builtin_expect(s != 0, 1)) {                                                               \
                bool ok = __atomic_compare_exchange_n((uint##bits##_t*)(uintptr_t)a, e, d, 0, __ATOMIC_SEQ_CST, \
                                                       __ATOMIC_SEQ_CST);                                    \
                recomp_atom_exit(s);                                                                         \
                return ok;                                                                                   \
            }                                                                                                \
        }                                                                                                    \
        return recomp_atom_cas_slow(c, a, bits / 8, e, &d);                                                  \
    }                                                                                                        \
    static inline uint##bits##_t recomp_xadd##bits(RecompCtx* c, uint64_t a, uint##bits##_t v) {             \
        if (__builtin_expect((a & (bits / 8 - 1)) == 0, 1)) {                                                \
            RecompAtomSlot* s = recomp_atom_enter(c);                                                        \
            if (__builtin_expect(s != 0, 1)) {                                                               \
                uint##bits##_t o = __atomic_fetch_add((uint##bits##_t*)(uintptr_t)a, v, __ATOMIC_SEQ_CST);   \
                recomp_atom_exit(s);                                                                         \
                return o;                                                                                    \
            }                                                                                                \
        }                                                                                                    \
        uint##bits##_t o = recomp_ld##bits(a), n_;                                                           \
        do { n_ = (uint##bits##_t)(o + v); } while (!recomp_atom_cas_slow(c, a, bits / 8, &o, &n_));         \
        return o;                                                                                            \
    }                                                                                                        \
    static inline uint##bits##_t recomp_xchg##bits(RecompCtx* c, uint64_t a, uint##bits##_t v) {             \
        if (__builtin_expect((a & (bits / 8 - 1)) == 0, 1)) {                                                \
            RecompAtomSlot* s = recomp_atom_enter(c);                                                        \
            if (__builtin_expect(s != 0, 1)) {                                                               \
                uint##bits##_t o = __atomic_exchange_n((uint##bits##_t*)(uintptr_t)a, v, __ATOMIC_SEQ_CST);  \
                recomp_atom_exit(s);                                                                         \
                return o;                                                                                    \
            }                                                                                                \
        }                                                                                                    \
        uint##bits##_t o = recomp_ld##bits(a);                                                               \
        while (!recomp_atom_cas_slow(c, a, bits / 8, &o, &v)) {}                                             \
        return o;                                                                                            \
    }
RECOMP_DEF_LOCKED(8)
RECOMP_DEF_LOCKED(16)
RECOMP_DEF_LOCKED(32)
RECOMP_DEF_LOCKED(64)
/* cmpxchg16b: the caller has already raised #GP for a misaligned operand. */
static inline bool recomp_cas128(RecompCtx* c, uint64_t a, __uint128_t* e, __uint128_t d) {
    RecompAtomSlot* s = recomp_atom_enter(c);
    if (__builtin_expect(s != 0, 1)) {
        bool ok = __atomic_compare_exchange_n((__uint128_t*)(uintptr_t)a, e, d, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        recomp_atom_exit(s);
        return ok;
    }
    return recomp_atom_cas_slow(c, a, 16, e, &d);
}

/* ---- flag helpers --------------------------------------------------- */
static inline uint64_t MASK(int bits) { return bits == 64 ? ~0ull : ((1ull << bits) - 1); }
static inline uint8_t MSB(uint64_t v, int bits) { return (uint8_t)((v >> (bits - 1)) & 1); }
static inline uint8_t PARITY(uint64_t v) { return (uint8_t)!(__builtin_popcountll(v & 0xff) & 1); }
static inline int64_t SX(uint64_t v, int bits) { return bits == 64 ? (int64_t)v : (int64_t)(v << (64 - bits)) >> (64 - bits); }

#define RECOMP_SZP(res, bits) do { zf = (res) == 0; sf = MSB((res), (bits)); pf = PARITY(res); } while (0)

#ifdef __cplusplus
}
#endif
#endif
