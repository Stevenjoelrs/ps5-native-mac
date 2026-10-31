/* recomp_rt.c — minimal host runtime for recompiled guest code.
 * Indirect control flow resolves through the build-time table only; a miss is
 * a hard failure with a diagnostic (the no-run-time-translation rule: never interpret). */
#include "recomp_rt.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

uint64_t recomp_load_bias = 0;
RecompLookupHook recomp_lookup_hook = NULL;

/* A PRX-only launcher may link a prefixed generated table and no legacy
 * global eboot table. Keep the historical symbols weak at the runtime
 * boundary so that image can still load; when an eboot is present its normal
 * strong definitions win. */
#if defined(__GNUC__) || defined(__clang__)
const RecompEntry recomp_table[1] __attribute__((weak)) = {{0, NULL, NULL}};
const uint64_t recomp_table_count __attribute__((weak)) = 0;
#endif

typedef struct RecompModuleRecord {
    const RecompEntry* table;
    uint64_t count;
    uint64_t load_bias;
    const char* name;
} RecompModuleRecord;

/* Module registration is deliberately single-writer/pre-launch.  Once the
 * title starts guest threads, lookup performs read-only binary searches and
 * does not take a host lock or allocate memory. */
static RecompModuleRecord recomp_modules[RECOMP_MAX_MODULES];
static uint64_t recomp_module_count = 0;

static const RecompEntry* lookup_table(const RecompEntry* table, uint64_t count, uint64_t load_bias,
                                       uint64_t runtime_addr) {
    if (!table || count == 0 || runtime_addr < load_bias) return NULL;
    const uint64_t guest = runtime_addr - load_bias;
    uint64_t lo = 0, hi = count;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        uint64_t g = table[mid].guest;
        if (g == guest) return &table[mid];
        if (g < guest) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/* Resolve an entry and report the bias belonging to the image that owns it.
 * Keeping this association in the registry (rather than in a process-global
 * "active image" variable) lets generated prefixed modules coexist safely. */
static const RecompEntry* lookup_entry_with_bias(uint64_t runtime_addr, uint64_t* bias_out) {
    const RecompEntry* found = NULL;
#if defined(__GNUC__) || defined(__clang__)
    if (&recomp_table != NULL && &recomp_table_count != NULL)
#endif
        found = lookup_table(recomp_table, recomp_table_count, recomp_load_bias, runtime_addr);
    if (found) {
        if (bias_out) *bias_out = recomp_load_bias;
        return found;
    }
    for (uint64_t i = 0; i < recomp_module_count; ++i) {
        found = lookup_table(recomp_modules[i].table, recomp_modules[i].count,
                             recomp_modules[i].load_bias, runtime_addr);
        if (found) {
            if (bias_out) *bias_out = recomp_modules[i].load_bias;
            return found;
        }
    }
    return NULL;
}

const RecompEntry* recomp_lookup_entry(uint64_t runtime_addr) {
    return lookup_entry_with_bias(runtime_addr, NULL);
}

void recomp_ctx_set_load_bias(RecompCtx* c, uint64_t load_bias) {
    if (!c) return;
    c->module_load_bias = load_bias;
    /* Publish the value last: generated code only consumes this state on its
     * own guest thread, but this ordering also keeps a debugger/host observer
     * from seeing a valid bit paired with a stale bias. */
    c->module_load_bias_valid = 1;
}

void recomp_ctx_clear_load_bias(RecompCtx* c) {
    if (!c) return;
    c->module_load_bias_valid = 0;
    c->module_load_bias = 0;
}

/* GX-FP-NATIVE thread start: every generated function asks for its load bias on entry, so the first guest
 * function a guest state runs programs this host thread's FPCR from the state's MXCSR (recomp_simd.c). The
 * marker is a byte of the recompiler-private tail (0 after rt_gs_init), so every new guest state, whoever
 * creates it (ldr_thread_enter, the bridge, tests), passes here once; host threads that never run guest
 * code (CP, Metal, GCD) keep the default FPCR. */
void recomp_fp_thread_start(uint32_t mx);
#define RECOMP_CTX_FP_STARTED(c) ((c)->module_load_bias_pad[0])
static __attribute__((noinline)) void fp_ctx_first(RecompCtx* c) {
    RECOMP_CTX_FP_STARTED(c) = 1;
    recomp_fp_thread_start(c->mxcsr);
}

uint64_t recomp_ctx_load_bias(const RecompCtx* c) {
    if (__builtin_expect(c && !RECOMP_CTX_FP_STARTED(c), 0)) fp_ctx_first((RecompCtx*)c);
    return c && c->module_load_bias_valid ? c->module_load_bias : recomp_load_bias;
}

RecompFn recomp_lookup(uint64_t runtime_addr) {
    const RecompEntry* entry = recomp_lookup_entry(runtime_addr);
    if (entry) return entry->fn;
    return recomp_lookup_hook ? recomp_lookup_hook(runtime_addr, NULL) : NULL;
}

int recomp_register_module(const RecompEntry* table, uint64_t count, uint64_t load_bias, const char* name) {
    if (!table || count == 0) return -1;
    /* Generated tables are sorted by guest address.  Rejecting malformed
     * tables here prevents a silent binary-search miss at runtime. */
    for (uint64_t i = 1; i < count; ++i)
        if (table[i - 1].guest >= table[i].guest) return -2;
    for (uint64_t i = 0; i < recomp_module_count; ++i) {
        if (recomp_modules[i].table == table && recomp_modules[i].count == count &&
            recomp_modules[i].load_bias == load_bias) return 0; /* idempotent */
    }
    if (recomp_module_count >= RECOMP_MAX_MODULES) return -3;
    recomp_modules[recomp_module_count++] = (RecompModuleRecord){table, count, load_bias, name};
    return 0;
}

int recomp_unregister_module(const RecompEntry* table, uint64_t count, uint64_t load_bias) {
    for (uint64_t i = 0; i < recomp_module_count; ++i) {
        if (recomp_modules[i].table != table || recomp_modules[i].count != count ||
            recomp_modules[i].load_bias != load_bias) continue;
        recomp_modules[i] = recomp_modules[--recomp_module_count];
        return 0;
    }
    return -1;
}

void recomp_clear_modules(void) {
    recomp_module_count = 0;
}

/* Set by libc's exit path (runtime/prx/libc/src/Shutdown.cpp, weak twin there) once the process is exiting:
 * guest threads still running while the host tears modules down then park instead of aborting. v6 and
 * fz-ftz9 both ended "exit(0) on a host thread (system-initiated close)" followed by this FATAL (a teardown
 * artefact that also produced a crash report each time). APS5_STRICT_RESOLVE=1 keeps the old abort. */
volatile int recomp_exiting = 0;

/* Loader overrides (ldr_override_install) on intra-module indirect transfers. The loader's lookup hook returns the
 * host wrapper for an overridden entry, but recomp_resolve finds intra-module targets in the module tables first, so
 * an indirect call from the overridden function's own module bypassed the wrapper (SoS: the eboot's vtable call to
 * its ScreenManager SetResolution, sos_stubs.cpp). The loader publishes the overridden addresses here; a 4096-bit
 * filter keeps the common case to one load and one test. Written under the loader's table lock, read lock-free;
 * a reader racing an update at worst takes the module table (as before) for that one transfer. */
#define RECOMP_MAX_OVERRIDES 256
static uint64_t recomp_override_vas[RECOMP_MAX_OVERRIDES];
static uint64_t recomp_override_filter[64];
static volatile uint32_t recomp_override_count;
static inline uint32_t recomp_override_bit(uint64_t va) { return (uint32_t)((va >> 4) & 4095u); }
void recomp_set_override_vas(const uint64_t* vas, uint32_t n) {
    if (n > RECOMP_MAX_OVERRIDES) n = RECOMP_MAX_OVERRIDES;
    __atomic_store_n(&recomp_override_count, 0, __ATOMIC_RELEASE);
    for (unsigned w = 0; w < 64; ++w) __atomic_store_n(&recomp_override_filter[w], 0, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; ++i) {
        __atomic_store_n(&recomp_override_vas[i], vas[i], __ATOMIC_RELAXED);
        const uint32_t b = recomp_override_bit(vas[i]);
        __atomic_fetch_or(&recomp_override_filter[b >> 6], 1ull << (b & 63), __ATOMIC_RELAXED);
    }
    __atomic_store_n(&recomp_override_count, n, __ATOMIC_RELEASE);
}
static inline int recomp_is_override(uint64_t va) {
    const uint32_t b = recomp_override_bit(va);
    if (__builtin_expect(!(__atomic_load_n(&recomp_override_filter[b >> 6], __ATOMIC_RELAXED) & (1ull << (b & 63))), 1)) return 0;
    const uint32_t n = __atomic_load_n(&recomp_override_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i)
        if (__atomic_load_n(&recomp_override_vas[i], __ATOMIC_RELAXED) == va) return 1;
    return 0;
}

RecompFn recomp_resolve(RecompCtx* c, uint64_t target, uint64_t site) {
    uint64_t target_bias = 0;
    if (__builtin_expect(recomp_is_override(target), 0) && recomp_lookup_hook) {
        RecompFn fn = recomp_lookup_hook(target, &target_bias);
        if (fn) {
            recomp_ctx_set_load_bias(c, target_bias);
            if (c) c->dispatch_pc = target - target_bias;
            return fn;
        }
    }
    const RecompEntry* entry = lookup_entry_with_bias(target, &target_bias);
    if (entry) {
        recomp_ctx_set_load_bias(c, target_bias);
        /* Interior aliases share the containing function's native body.  The
         * generated entry consumes this link-time address before jumping to
         * the requested label. */
        if (c) c->dispatch_pc = target - target_bias;
        return entry->fn;
    }
    if (recomp_lookup_hook) {
        RecompFn fn = recomp_lookup_hook(target, &target_bias);
        if (fn) {
            recomp_ctx_set_load_bias(c, target_bias);
            if (c) c->dispatch_pc = target - target_bias;
            return fn;
        }
    }
    if (recomp_exiting && !getenv("APS5_STRICT_RESOLVE")) {
        fprintf(stderr, "recomp: indirect control transfer at guest 0x%llx to 0x%llx during process exit: parking this thread\n",
                (unsigned long long)site, (unsigned long long)target);
        for (;;) sleep(3600);
    }
    c->last_pc = site;
    fprintf(stderr, "recomp: FATAL indirect control transfer at guest 0x%llx to 0x%llx: target is not a recompiled function entry\n",
            (unsigned long long)site, (unsigned long long)target);
    abort();
}

void recomp_call_indirect(RecompCtx* c, uint64_t target, uint64_t site) {
    const uint8_t had_bias = c && c->module_load_bias_valid;
    const uint64_t old_bias = c ? c->module_load_bias : 0;
    recomp_resolve(c, target, site)(c);
    if (c) {
        /* A non-local transfer in flight (module_context_reserved != 0) carries its target pc in dispatch_pc up to
         * the landing frame's post-call check: keep it. */
        if (c->module_context_reserved == 0) c->dispatch_pc = 0;
        if (had_bias) recomp_ctx_set_load_bias(c, old_bias);
        else recomp_ctx_clear_load_bias(c);
    }
}

void recomp_bad_jump(RecompCtx* c, uint64_t site, uint64_t target) {
    (void)c;
    fprintf(stderr, "recomp: FATAL jump-table dispatch at guest 0x%llx reached unknown target 0x%llx\n", (unsigned long long)site,
            (unsigned long long)target);
    abort();
}

void recomp_trap(RecompCtx* c, uint64_t site, const char* what) {
    (void)c;
    fprintf(stderr, "recomp: FATAL guest trap '%s' at 0x%llx\n", what, (unsigned long long)site);
    abort();
}

RecompExceptionHook recomp_exception_hook = NULL;

static const char* exc_name(int v) {
    switch (v) {
        case RECOMP_EXC_DE: return "#DE divide error";
        case RECOMP_EXC_BP: return "#BP breakpoint (int3)";
        case RECOMP_EXC_OF: return "#OF overflow (int 4)";
        case RECOMP_EXC_UD: return "#UD invalid opcode";
        case RECOMP_EXC_GP: return "#GP general protection";
        case RECOMP_EXC_MF: return "#MF x87 floating-point";
        case RECOMP_EXC_AC: return "#AC alignment check";
        case RECOMP_EXC_XM: return "#XM SIMD floating-point";
        default: return "exception";
    }
}

/* GX-FP-NATIVE (recomp_simd.c): the handler sees the MXCSR flags the host FPSR holds, and whatever MXCSR
 * the (possibly edited) context resumes with reprograms the thread's FPCR. */
uint32_t recomp_fp_ldmxcsr(uint32_t mx);
uint32_t recomp_fp_stmxcsr(uint32_t mx);
static void exception_hook_fp(RecompCtx* c, int vector, uint64_t info) {
    c->mxcsr = recomp_fp_stmxcsr(c->mxcsr);
    recomp_exception_hook(c, vector, info);
    (void)recomp_fp_ldmxcsr(c->mxcsr);
}

void recomp_raise(RecompCtx* c, int vector, uint64_t site, uint64_t info) {
    c->last_pc = site;
    if (!recomp_exception_hook) {
        fprintf(stderr, "recomp: FATAL guest %s at 0x%llx (info 0x%llx) and no exception hook installed\n", exc_name(vector),
                (unsigned long long)site, (unsigned long long)info);
        abort();
    }
    exception_hook_fp(c, vector, info);
}

int recomp_rt_int(unsigned n, RecompCtx* c, uint64_t site) {
    const uint64_t next = site + 2; /* CD ib */
    int vector = RECOMP_EXC_GP;
    uint64_t info = ((uint64_t)(n & 0xff) << 3) | 2; /* #GP error code: IDT entry n, EXT = 0 */
    uint64_t at = site;                               /* #GP is a fault: rip = the int instruction */
    if (n == 3 || n == 4) { vector = n == 3 ? RECOMP_EXC_BP : RECOMP_EXC_OF; info = 0; at = next; } /* user gates: traps */
    c->last_pc = at;
    if (!recomp_exception_hook) {
        /* FreeBSD amd64 trap(): T_PROTFLT -> SIGBUS, T_BPTFLT -> SIGTRAP, T_OFLOW -> SIGFPE (FPE_INTOVF). */
        const int sig = vector == RECOMP_EXC_GP ? SIGBUS : vector == RECOMP_EXC_OF ? SIGFPE : SIGTRAP;
        fprintf(stderr, "recomp: guest 'int 0x%x' at 0x%llx: %s and no exception hook installed; raising %s (PS5 default action)\n", n & 0xff,
                (unsigned long long)site, vector == RECOMP_EXC_GP ? "#GP (not a user gate)" : exc_name(vector), sig == SIGBUS ? "SIGBUS" : sig == SIGFPE ? "SIGFPE" : "SIGTRAP");
        fflush(stderr);
        signal(sig, SIG_DFL);
        raise(sig);
        abort(); /* the signal was blocked */
    }
    exception_hook_fp(c, vector, info);
    return c->last_pc == next;
}

RecompFn recomp_unwind_land(RecompCtx* c, uint64_t site) {
    const uint64_t target = c->dispatch_pc;
    uint64_t bias = 0;
    const RecompEntry* entry = lookup_entry_with_bias(target, &bias);
    RecompFn fn = entry ? entry->fn : NULL;
    if (!fn && recomp_lookup_hook) fn = recomp_lookup_hook(target, &bias);
    if (!fn) {
        fprintf(stderr, "recomp: FATAL non-local transfer (C++ exception resume / longjmp) to guest 0x%llx, caught by the frame of the "
                        "call at 0x%llx: not a recompiled entry (landing pad not seeded: ps5link .lpads.txt / recompc --landing-pads)\n",
                (unsigned long long)target, (unsigned long long)site);
        abort();
    }
    recomp_ctx_set_load_bias(c, bias);
    c->dispatch_pc = target - bias;
    return fn;
}

RecompFn recomp_resume(RecompCtx* c) {
    uint64_t target_bias = 0;
    const RecompEntry* entry = lookup_entry_with_bias(c->last_pc, &target_bias);
    RecompFn fn = entry ? entry->fn : NULL;
    if (!fn && recomp_lookup_hook) fn = recomp_lookup_hook(c->last_pc, &target_bias);
    if (!fn) {
        fprintf(stderr, "recomp: FATAL exception handler resumed at guest 0x%llx, which is not a recompiled function entry\n",
                (unsigned long long)c->last_pc);
        abort();
    }
    c->dispatch_pc = 0;
    recomp_ctx_set_load_bias(c, target_bias);
    return fn;
}

/* ---- raw syscalls (item RC-SYSCALL) ------------------------------------------------------- */
RecompSyscallFn recomp_syscall_table[RECOMP_NSYSCALL];

void recomp_syscall(RecompCtx* c, uint64_t site) {
    /* The kernel's user-visible effects (FreeBSD amd64 fast_syscall): rcx = return rip, r11 = rflags. The
     * return path is sysretq with r11 = the trap frame's final tf_rflags, which cpu_set_syscall_retval has
     * already given the result CF (PSL_C), so r11 is written after the call (review RC-3 #7). */
    c->r[1] = site + 2;
    uint64_t n = c->r[0];
    uint64_t a[6] = {c->r[7], c->r[6], c->r[2], c->r[10], c->r[8], c->r[9]};
    if (n == 0 || n == 198) { /* syscall(2) / __syscall(2): number in rdi, arguments shifted by one */
        n = a[0];
        for (int i = 0; i < 5; ++i) a[i] = a[i + 1];
        a[5] = 0; /* the 7th argument would be on the guest stack; no PS5 syscall takes six after the number */
    }
    RecompSyscallFn fn = n < RECOMP_NSYSCALL ? recomp_syscall_table[n] : NULL;
    if (!fn) {
        c->last_pc = site;
        fprintf(stderr, "recomp: FATAL raw syscall %llu at guest 0x%llx has no handler in recomp_syscall_table\n",
                (unsigned long long)n, (unsigned long long)site);
        abort();
    }
    for (;;) {
        uint64_t ret[2] = {0, c->r[2]};
        const int err = fn(c, a, ret);
        if (err == RECOMP_ERESTART) continue;  /* re-execute (interrupted, restartable) */
        if (err == RECOMP_EJUSTRETURN) return; /* the handler set the whole context (sigreturn, setcontext) */
        if (err) { c->r[0] = (uint64_t)(uint32_t)err; c->cf = 1; }
        else { c->r[0] = ret[0]; c->r[2] = ret[1]; c->cf = 0; }
        c->r[11] = recomp_get_rflags(c);
        return;
    }
}

/* ---- time stamp counter (item RC-SYS, P-12) ------------------------------------------------ */
uint64_t (*recomp_tsc_hook)(void);
uint32_t (*recomp_cpu_hook)(void);

#if defined(__APPLE__)
#include <mach/mach_time.h>
#elif !defined(__aarch64__)
#include <time.h>
#endif
uint64_t recomp_rdtsc(void) {
    if (recomp_tsc_hook) return recomp_tsc_hook();
#if defined(__APPLE__)
    return mach_absolute_time(); /* = platform::ReadCycleCounter on macOS */
#elif defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v)::"memory"); /* = platform::ReadCycleCounter on Linux arm64 */
    return v;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
uint32_t recomp_tsc_aux(void) { return recomp_cpu_hook ? recomp_cpu_hook() : 0; }

/* ---- CPUID: the PS5's Zen 2 (docs/CPUID_PS5.md) ------------------------------------------- */
#include "recomp_cpuid.inc"
void recomp_cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4]) {
    const uint32_t cpu = recomp_tsc_aux() & 0xFF;
    out[0] = out[1] = out[2] = out[3] = 0;
    int found = 0;
    for (size_t i = 0; i < sizeof RECOMP_CPUID_TABLE / sizeof RECOMP_CPUID_TABLE[0]; ++i)
        if (RECOMP_CPUID_TABLE[i].leaf == leaf && (RECOMP_CPUID_TABLE[i].sub < 0 || (uint32_t)RECOMP_CPUID_TABLE[i].sub == sub)) {
            memcpy(out, RECOMP_CPUID_TABLE[i].r, 16);
            found = 1;
            break;
        }
    /* per-logical-CPU fields: APIC ID = CPU number (16 threads, 2 per core) */
    switch (leaf) {
        case 0x1: out[1] = (out[1] & 0x00FFFFFFu) | (cpu << 24); break;
        case 0xB:
            if (!found) { out[0] = out[1] = 0; out[2] = sub & 0xFF; } /* invalid level: type 0, level number echoed */
            out[3] = cpu;
            break;
        case 0x8000001E: out[0] = cpu; out[1] = 0x100u | (cpu >> 1); break;
        default: break;
    }
}

uint64_t recomp_guest_call(RecompCtx* c, uint64_t guest_fn, int nargs, const uint64_t* args) {
    static const int argRegs[6] = {7, 6, 2, 1, 8, 9}; /* rdi rsi rdx rcx r8 r9 */
    if (nargs > 6) {
        fprintf(stderr, "recomp: guest_call with >6 integer args is not supported by this helper\n");
        abort();
    }
    for (int i = 0; i < nargs; ++i) c->r[argRegs[i]] = args[i];
    uint64_t target_bias = 0;
    const RecompEntry* entry = lookup_entry_with_bias(guest_fn, &target_bias);
    RecompFn f = entry ? entry->fn : NULL;
    if (!f && recomp_lookup_hook) f = recomp_lookup_hook(guest_fn, &target_bias);
    if (!f) {
        fprintf(stderr, "recomp: FATAL guest_call to 0x%llx: not a recompiled function\n", (unsigned long long)guest_fn);
        abort();
    }
    const uint8_t had_bias = c && c->module_load_bias_valid;
    const uint64_t old_bias = c ? c->module_load_bias : 0;
    recomp_ctx_set_load_bias(c, target_bias);
    c->dispatch_pc = guest_fn - target_bias;
    /* SysV x86-64: (rsp + 8) % 16 == 0 at the callee's entry. A nested host->guest call (a callback
     * from a PRX the guest called) starts from that guest's function-entry rsp (rsp % 16 == 8), so
     * align down before the push and give the caller its own rsp back afterwards (review AF-RECOMP #3). */
    const uint64_t rspBefore = c->r[4];
    c->r[4] &= ~(uint64_t)15;
    /* Emulate the x86 `call`: push a sentinel return address the callee's `ret` pops. */
    c->r[4] -= 8;
    uint64_t sentinel = 0x5e17e1ull << 20;
    memcpy((void*)(uintptr_t)c->r[4], &sentinel, 8);
    const uint64_t rspAfter = c->r[4] + 8;
    f(c);
    if (c->module_context_reserved != 0) {
        fprintf(stderr, "recomp: FATAL non-local transfer to guest 0x%llx rsp 0x%llx crossed the host boundary (guest_call 0x%llx)\n",
                (unsigned long long)c->dispatch_pc, (unsigned long long)c->module_context_reserved, (unsigned long long)guest_fn);
        abort();
    }
    c->dispatch_pc = 0;
    if (c->r[4] != rspAfter) {
        fprintf(stderr, "recomp: FATAL guest function 0x%llx returned with unbalanced rsp (0x%llx != 0x%llx)\n",
                (unsigned long long)guest_fn, (unsigned long long)c->r[4], (unsigned long long)rspAfter);
        abort();
    }
    c->r[4] = rspBefore;
    if (had_bias) recomp_ctx_set_load_bias(c, old_bias);
    else recomp_ctx_clear_load_bias(c);
    return c->r[0];
}

/* ---- locked operations: misaligned and split-lock paths (recomp_atomic.h, docs/SPLITLOCK.md) ---- */
#include <pthread.h>
#include <sched.h>

RecompAtomSlot recomp_atom_slots[RECOMP_ATOM_SLOTS];
uint32_t recomp_atom_gate;
uint64_t recomp_split_lock_count;

static pthread_mutex_t atom_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t atom_hw;                       /* highest slot index ever handed out */
static uint32_t atom_free[RECOMP_ATOM_SLOTS];  /* released slots */
static uint32_t atom_nfree;

#define ATOM_STRIPES 256u
static pthread_mutex_t atom_stripe[ATOM_STRIPES] = {[0 ... ATOM_STRIPES - 1] = PTHREAD_MUTEX_INITIALIZER};
static unsigned atom_stripe_of(uint64_t a) { return (unsigned)(((a >> 4) * 0x9E3779B97F4A7C15ull) >> 56); }

static void atom_register(RecompCtx* c) {
    static int warned;
    pthread_mutex_lock(&atom_reg_mu);
    uint32_t i = 0;
    if (atom_nfree) i = atom_free[--atom_nfree];
    else if (atom_hw + 1 < RECOMP_ATOM_SLOTS) i = atom_hw + 1;
    if (i) {
        __atomic_store_n(&recomp_atom_slots[i].busy, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&recomp_atom_slots[i].owner, c, __ATOMIC_SEQ_CST);
        if (i > atom_hw) __atomic_store_n(&atom_hw, i, __ATOMIC_SEQ_CST);
        c->atomic_slot = i;
    } else if (!warned) {
        /* Still correct: this context's locked operations always take the stripe-locked path. */
        warned = 1;
        fprintf(stderr, "recomp: warning: all %u locked-operation slots in use; further threads use the serialized path\n",
                RECOMP_ATOM_SLOTS - 1);
    }
    pthread_mutex_unlock(&atom_reg_mu);
}

void recomp_atom_release(RecompCtx* c) {
    pthread_mutex_lock(&atom_reg_mu);
    const uint32_t i = c->atomic_slot & (RECOMP_ATOM_SLOTS - 1);
    if (i && __atomic_load_n(&recomp_atom_slots[i].owner, __ATOMIC_RELAXED) == c) {
        __atomic_store_n(&recomp_atom_slots[i].owner, (const RecompCtx*)0, __ATOMIC_SEQ_CST);
        atom_free[atom_nfree++] = i;
    }
    c->atomic_slot = 0;
    pthread_mutex_unlock(&atom_reg_mu);
}

/* CAS of n bytes at a, which lie inside the aligned container word *w (8 or 16 bytes) at byte offset off.
 * Only the operand's bytes change; a concurrent store to the other bytes makes the CAS fail and retry
 * with the new neighbours. A failed compare still ends in a successful CAS of the unchanged value, which
 * is the atomic snapshot the caller receives (x86 cmpxchg also writes the old value back on failure). */
#define ATOM_CONTAINER_CAS(T)                                                                          \
    static _Bool atom_cas_in_##T(T* w, unsigned off, unsigned n, void* e, const void* d) {             \
        T old;                                                                                         \
        memcpy(&old, (const void*)w, sizeof old);                                                      \
        for (;;) {                                                                                     \
            T nw = old;                                                                                \
            const int eq = memcmp((const uint8_t*)&old + off, e, n) == 0;                              \
            if (eq) memcpy((uint8_t*)&nw + off, d, n);                                                 \
            if (__atomic_compare_exchange_n(w, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {     \
                if (!eq) memcpy(e, (const uint8_t*)&nw + off, n);                                      \
                return eq;                                                                             \
            }                                                                                          \
        }                                                                                              \
    }
ATOM_CONTAINER_CAS(uint64_t)
ATOM_CONTAINER_CAS(__uint128_t)

/* A locked CAS whose operand lies inside one aligned 16-byte granule (paths A and B). */
static _Bool atom_cas_granule(uint64_t a, unsigned n, void* e, const void* d) {
    if ((a & (n - 1)) == 0) {
        switch (n) {
            case 1: return __atomic_compare_exchange_n((uint8_t*)(uintptr_t)a, (uint8_t*)e, *(const uint8_t*)d, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            case 2: { uint16_t x, y; memcpy(&x, e, 2); memcpy(&y, d, 2);
                      _Bool ok = __atomic_compare_exchange_n((uint16_t*)(uintptr_t)a, &x, y, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                      memcpy(e, &x, 2); return ok; }
            case 4: { uint32_t x, y; memcpy(&x, e, 4); memcpy(&y, d, 4);
                      _Bool ok = __atomic_compare_exchange_n((uint32_t*)(uintptr_t)a, &x, y, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                      memcpy(e, &x, 4); return ok; }
            case 8: { uint64_t x, y; memcpy(&x, e, 8); memcpy(&y, d, 8);
                      _Bool ok = __atomic_compare_exchange_n((uint64_t*)(uintptr_t)a, &x, y, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                      memcpy(e, &x, 8); return ok; }
            default: { __uint128_t x, y; memcpy(&x, e, 16); memcpy(&y, d, 16);
                      _Bool ok = __atomic_compare_exchange_n((__uint128_t*)(uintptr_t)a, &x, y, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                      memcpy(e, &x, 16); return ok; }
        }
    }
    if ((a & 7) + n <= 8) return atom_cas_in_uint64_t((uint64_t*)(uintptr_t)(a & ~7ull), (unsigned)(a & 7), n, e, d);
    return atom_cas_in___uint128_t((__uint128_t*)(uintptr_t)(a & ~15ull), (unsigned)(a & 15), n, e, d);
}

static void atom_spin_pause(unsigned* k) {
    if (++*k < 64) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    } else {
        sched_yield();
    }
}

/* Path C: the operand (n <= 8 bytes) crosses a 16-byte boundary, so it spans the aligned 8-byte words
 * w0 (offset 8 of granule g) and w1 (offset 0 of granule g+1). */
static _Bool atom_cas_split(uint64_t a, unsigned n, void* e, const void* d) {
    static int trap = -1;
    if (trap < 0) { const char* v = getenv("RECOMP_SPLITLOCK_TRAP"); trap = v && *v && *v != '0'; }
    if (trap) {
        fprintf(stderr, "recomp: FATAL split lock (%u-byte locked operand at 0x%llx crosses a 16-byte boundary) and RECOMP_SPLITLOCK_TRAP is set\n",
                n, (unsigned long long)a);
        abort();
    }
    const uint64_t b = (a | 15) + 1; /* first byte of granule g+1 */
    unsigned s0 = atom_stripe_of(a), s1 = atom_stripe_of(b);
    if (s0 > s1) { unsigned t = s0; s0 = s1; s1 = t; }
    pthread_mutex_lock(&atom_stripe[s0]);
    if (s1 != s0) pthread_mutex_lock(&atom_stripe[s1]);
    /* Raise the gate, then wait out every thread already inside a path-A/B commit (Dekker: a thread either
     * sees the gate after setting busy and diverts to its stripe lock, which we hold, or we see its busy). */
    __atomic_fetch_add(&recomp_atom_gate, 1u, __ATOMIC_SEQ_CST);
    const uint32_t hw = __atomic_load_n(&atom_hw, __ATOMIC_SEQ_CST);
    for (uint32_t i = 1; i <= hw; ++i) {
        unsigned k = 0;
        while (__atomic_load_n(&recomp_atom_slots[i].busy, __ATOMIC_SEQ_CST)) atom_spin_pause(&k);
    }
    uint8_t cur[8];
    for (unsigned i = 0; i < n; ++i) cur[i] = __atomic_load_n((const uint8_t*)(uintptr_t)(a + i), __ATOMIC_RELAXED);
    const _Bool ok = memcmp(cur, e, n) == 0;
    if (ok) {
        /* Commit both words with byte-merging CASes: plain stores by other threads to the neighbouring
         * bytes of w0/w1 are preserved. */
        const uint64_t w0 = a & ~7ull;
        for (uint64_t w = w0; w < a + n; w += 8) {
            uint64_t* p = (uint64_t*)(uintptr_t)w;
            uint64_t old = __atomic_load_n(p, __ATOMIC_RELAXED), nw;
            do {
                nw = old;
                for (unsigned i = 0; i < 8; ++i)
                    if (w + i >= a && w + i < a + n) ((uint8_t*)&nw)[i] = ((const uint8_t*)d)[w + i - a];
            } while (!__atomic_compare_exchange_n(p, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        }
    } else {
        memcpy(e, cur, n);
    }
    __atomic_fetch_add(&recomp_split_lock_count, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&recomp_atom_gate, 1u, __ATOMIC_SEQ_CST);
    if (s1 != s0) pthread_mutex_unlock(&atom_stripe[s1]);
    pthread_mutex_unlock(&atom_stripe[s0]);
    return ok;
}

_Bool recomp_atom_cas_slow(RecompCtx* c, uint64_t a, unsigned n, void* e, const void* d) {
    if ((a & 15) + n > 16) return atom_cas_split(a, n, e, d);
    RecompAtomSlot* s = recomp_atom_enter(c);
    if (!s && __atomic_load_n(&recomp_atom_slots[c->atomic_slot & (RECOMP_ATOM_SLOTS - 1)].owner, __ATOMIC_RELAXED) != c) {
        atom_register(c);
        s = recomp_atom_enter(c);
    }
    if (s) {
        const _Bool ok = atom_cas_granule(a, n, e, d);
        recomp_atom_exit(s);
        return ok;
    }
    /* Gate raised (a split operation is in progress somewhere) or no slot: serialize with split
     * operations on this granule through its stripe lock. */
    pthread_mutex_t* m = &atom_stripe[atom_stripe_of(a)];
    pthread_mutex_lock(m);
    const _Bool ok = atom_cas_granule(a, n, e, d);
    pthread_mutex_unlock(m);
    return ok;
}
