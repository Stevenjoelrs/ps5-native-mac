/* recomp_simd.c — out-of-line parts of recomp_simd.h:
 *  - GX-FP-NATIVE: the per-thread host FPCR that mirrors the guest MXCSR, lazy MXCSR flags,
 *  - the exact helpers (`*_x`, defined by recomp_simd.h under RECOMP_SIMD_IMPL),
 *  - the MXCSR slow path (non-default rounding, FTZ, DAZ) for FP arithmetic/conversions,
 *  - SSE4.2 PCMPxSTRx.
 * Directed rounding uses the host rounding mode, set and restored around each operation in this
 * translation unit only (FENV_ACCESS ON keeps the compiler from moving or folding FP operations
 * across the mode changes). The slow path computes in the IEEE host environment (FPCR.AH/FIZ/FZ
 * clear) whatever the thread's FPCR is, and restores FPCR and the FPSR flags afterwards.
 */
#define RECOMP_SIMD_IMPL 1
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include "recomp_rt.h"
#include "recomp_simd.h"

/* ---- GX-FP-NATIVE (recomp_simd.h) ------------------------------------------------------------ */
uint32_t recomp_fp_native = 0;
#define FPCR_FIZ (1ull << 0)
#define FPCR_AH (1ull << 1)
#define FPCR_NEP (1ull << 2)
#define FPCR_RMODE (3ull << 22)
#define FPCR_FZ (1ull << 24)
#define FPCR_DN (1ull << 25)
#define FPCR_OURS (FPCR_FIZ | FPCR_AH | FPCR_NEP | FPCR_RMODE | FPCR_FZ | FPCR_DN)
#define FPSR_CUM 0x9Full /* IOC DZC OFC UFC IXC IDC */
#if defined(__aarch64__)
static inline uint64_t rd_fpcr(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)::"memory"); return v; }
static inline void wr_fpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" ::"r"(v) : "memory"); }
static inline uint64_t rd_fpsr(void) { uint64_t v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)::"memory"); return v; }
static inline void wr_fpsr(uint64_t v) { __asm__ volatile("msr fpsr, %0" ::"r"(v) : "memory"); }
#else
static inline uint64_t rd_fpcr(void) { return 0; }
static inline void wr_fpcr(uint64_t v) { (void)v; }
static inline uint64_t rd_fpsr(void) { return 0; }
static inline void wr_fpsr(uint64_t v) { (void)v; }
#endif
static _Atomic unsigned long long g_fpn_threads, g_fpn_ld, g_fpn_fpcr_writes, g_fpn_st, g_fpn_exact, g_fpn_slow;
static unsigned long long fpn_load(_Atomic unsigned long long* v) { return atomic_load_explicit(v, memory_order_relaxed); }
static void fpn_add(_Atomic unsigned long long* v) { atomic_fetch_add_explicit(v, 1, memory_order_relaxed); }

/* Guest MXCSR -> host FPCR: AH always (x86 NaNs, min/max, FNEG), FIZ = DAZ, FZ = FTZ. RMode stays
 * round-to-nearest: directed rounding takes the exact path, so the generated code (compiled with
 * the default-environment assumption) and host code called from guest threads never see another
 * mode. NEP and DN stay clear. */
/* APS5_FP_AH=0 (GX-FP-NATIVE-AH0): native mode with FPCR.AH clear. AH=1 also changes clang-compiled host code that
 * runs on guest threads (FNEG of a NaN constant: `movi #-1; fneg` builds 0xffff... instead of 0x7fff..., which broke
 * recomp_pcmpstr and 135 lifted sites in the SoS eboot), so SoS ran the exact software path, whose helpers cost FMOD's
 * mixer thread ~55% of its time (stutter). With AH=0 host code is unaffected; what is lost is x86 fidelity in corner
 * cases only: NaN propagation/sign (ARM rules), tininess before rounding for FTZ, and FZ also flushing inputs. */
static uint64_t g_fpcr_ah = FPCR_AH;
static uint64_t fpcr_for(uint64_t cur, uint32_t mx) {
    return (cur & ~FPCR_OURS) | g_fpcr_ah | ((mx & MX_DAZ) ? FPCR_FIZ : 0) | ((mx & MX_FTZ) ? FPCR_FZ : 0);
}
uint32_t recomp_fp_ldmxcsr(uint32_t mx) {
    if (!recomp_fp_native) return mx;
    fpn_add(&g_fpn_ld);
    const uint64_t cur = rd_fpcr(), want = fpcr_for(cur, mx);
    if (cur != want) { wr_fpcr(want); fpn_add(&g_fpn_fpcr_writes); }  /* MSR FPCR ~17 ns when the value changes */
    const uint64_t sr = rd_fpsr();
    if (sr & FPSR_CUM) wr_fpsr(sr & ~FPSR_CUM);  /* the guest's flags are mx & 0x3f from now on */
    return mx;
}
/* FPSR IOC DZC OFC UFC IXC -> MXCSR IE ZE OE UE PE. IDC (an input flushed by FIZ) is not x86 DE. */
static uint32_t fpsr_to_mx(uint64_t sr) {
    return (uint32_t)(((sr & 1) ? MXF_IE : 0) | ((sr & 2) ? MXF_ZE : 0) | ((sr & 4) ? MXF_OE : 0) | ((sr & 8) ? MXF_UE : 0) |
                      ((sr & 16) ? MXF_PE : 0));
}
uint32_t recomp_fp_stmxcsr(uint32_t mx) {
    if (!recomp_fp_native) return mx;
    fpn_add(&g_fpn_st);
    return mx | fpsr_to_mx(rd_fpsr());
}
void recomp_fp_exact_note(void) {
    if (recomp_fp_native) fpn_add(&g_fpn_exact);
}
static int fp_env_flag(const char* name) {
    const char* t = getenv(name);
    return t && *t && *t != '0';
}
/* 10 s stats (only while something changed): proves the mode is live in a run.log. */
static void* fpn_stats_thread(void* arg) {
    (void)arg;
    unsigned long long last[6] = {0};
    for (;;) {
        struct timespec ts = {10, 0};
        nanosleep(&ts, NULL);
        const unsigned long long v[6] = {fpn_load(&g_fpn_threads), fpn_load(&g_fpn_ld), fpn_load(&g_fpn_fpcr_writes), fpn_load(&g_fpn_st),
                                         fpn_load(&g_fpn_exact), fpn_load(&g_fpn_slow)};
        if (memcmp(v, last, sizeof v) == 0) continue;
        fprintf(stderr,
                "[fp-native] GX-FP-NATIVE 10 s: guest threads %llu (total), ldmxcsr %llu (FPCR writes %llu), stmxcsr %llu, exact-path vector ops %llu, "
                "fenv slow-path ops %llu (directed rounding / unmasked exceptions)\n",
                v[0], v[1] - last[1], v[2] - last[2], v[3] - last[3], v[4] - last[4], v[5] - last[5]);
        memcpy(last, v, sizeof v);
    }
    return NULL;
}
static pthread_once_t g_fpn_stats_once = PTHREAD_ONCE_INIT;
static void fpn_stats_start(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, fpn_stats_thread, NULL) == 0) pthread_detach(t);
}
void recomp_fp_thread_start(uint32_t mx) {
    if (!recomp_fp_native) return;
    fpn_add(&g_fpn_threads);
    pthread_once(&g_fpn_stats_once, fpn_stats_start);
    (void)recomp_fp_ldmxcsr(mx);
}
/* Native mode needs FEAT_AFP (FPCR.AH/FIZ); written once, before any guest code runs. */
__attribute__((constructor)) static void recomp_fp_init(void) {
#if defined(__aarch64__) && !defined(RECOMP_NO_FP_NATIVE)
    int afp = 0;
#if defined(__APPLE__)
    size_t n = sizeof afp;
    if (sysctlbyname("hw.optional.arm.FEAT_AFP", &afp, &n, NULL, 0) != 0) afp = 0;
#endif
    const int exact = fp_env_flag("APS5_FP_EXACT");
    recomp_fp_native = afp && !exact;
    { const char* ah = getenv("APS5_FP_AH"); if (ah && *ah == '0') g_fpcr_ah = 0; }
    if (fp_env_flag("APS5_FP_QUIET")) return;
    if (recomp_fp_native)
        fprintf(stderr, "[fp-native] GX-FP-NATIVE on: guest threads run SSE FP on the host FPCR (AH=%d, FIZ=DAZ, FZ=FTZ); APS5_FP_EXACT=1 for the exact software path\n", g_fpcr_ah ? 1 : 0);
    else
        fprintf(stderr, "[fp-native] GX-FP-NATIVE off: exact software FP (FEAT_AFP=%d, APS5_FP_EXACT=%d)\n", afp, exact);
#endif
}

#pragma STDC FENV_ACCESS ON

/* The slow path's host environment: IEEE (AH/FIZ/FZ clear) with the guest rounding mode and the FPSR
 * flags cleared for the operation; fp_leave restores the thread's FPCR and keeps its earlier flags.
 * Direct FPCR/FPSR access, written only when the value changes (libm fe* did 3 calls per op). */
typedef struct FpSave { uint64_t fpcr, want, fpsr; } FpSave;
static uint64_t arm_rmode(uint32_t mx) {
    switch (MX_RC(mx)) {
        case 1: return 2ull << 22; /* RD -> RM (toward -inf) */
        case 2: return 1ull << 22; /* RU -> RP (toward +inf) */
        case 3: return 3ull << 22; /* RZ */
        default: return 0;
    }
}
static inline void fp_enter(FpSave* s, uint32_t mx) {
    s->fpcr = rd_fpcr();
    s->want = (s->fpcr & ~FPCR_OURS) | arm_rmode(mx);
    if (s->want != s->fpcr) wr_fpcr(s->want);
    s->fpsr = rd_fpsr();
    if (s->fpsr & FPSR_CUM) wr_fpsr(s->fpsr & ~FPSR_CUM);
    if (recomp_fp_native) fpn_add(&g_fpn_slow);
}
static inline void fp_leave(const FpSave* s) {
    if (s->want != s->fpcr) wr_fpcr(s->fpcr);
    if (s->fpsr & FPSR_CUM) wr_fpsr(rd_fpsr() | (s->fpsr & FPSR_CUM));
}

static __attribute__((noinline)) float f32_raw(int op, float a, float b, float c) {
    switch (op) {
        case RF_ADD: return a + b;
        case RF_SUB: return a - b;
        case RF_MUL: return a * b;
        case RF_DIV: return a / b;
        case RF_SQRT: return sqrtf(b);
        default: return fmaf(a, b, c);
    }
}
static __attribute__((noinline)) double f64_raw(int op, double a, double b, double c) {
    switch (op) {
        case RF_ADD: return a + b;
        case RF_SUB: return a - b;
        case RF_MUL: return a * b;
        case RF_DIV: return a / b;
        case RF_SQRT: return sqrt(b);
        default: return fma(a, b, c);
    }
}

/* x86 detects tininess AFTER rounding (as if the exponent range were unbounded). A host result
 * strictly inside the subnormal range is tiny under either rule; a host result of exactly ±MIN
 * may come from a value whose unbounded-exponent rounding is below MIN, so the operation is
 * recomputed on operands scaled by 2^S (exact) where no subnormal rounding happens. Add/sub never
 * need it (their tiny results are exact). */
static int f32_tiny_after_rounding(int op, float a, float b, float c, float r) {
    if (r == 0) return fetestexcept(FE_INEXACT) != 0;  /* a nonzero exact result rounded to zero */
    if (isinf(r) || isnan(r)) return 0;
    if (fabsf(r) < FLT_MIN) return 1;
    if (fabsf(r) != FLT_MIN || op == RF_ADD || op == RF_SUB || op == RF_SQRT) return 0;
    const float S = 0x1p64f;
    float rs;
    if (op == RF_MUL) rs = fabsf(a) <= fabsf(b) ? f32_raw(op, a * S, b, 0) : f32_raw(op, a, b * S, 0);
    else if (op == RF_DIV) rs = fabsf(a) <= 1 ? f32_raw(op, a * S, b, 0) : f32_raw(op, a, b * 0x1p-64f, 0);
    else rs = fabsf(a) <= fabsf(b) ? f32_raw(op, a * S, b, c * S) : f32_raw(op, a, b * S, c * S);
    return fabsf(rs) < 0x1p-62f;
}
static int f64_tiny_after_rounding(int op, double a, double b, double c, double r) {
    if (r == 0) return fetestexcept(FE_INEXACT) != 0;
    if (isinf(r) || isnan(r)) return 0;
    if (fabs(r) < DBL_MIN) return 1;
    if (fabs(r) != DBL_MIN || op == RF_ADD || op == RF_SUB || op == RF_SQRT) return 0;
    const double S = 0x1p128;
    double rs;
    if (op == RF_MUL) rs = fabs(a) <= fabs(b) ? f64_raw(op, a * S, b, 0) : f64_raw(op, a, b * S, 0);
    else if (op == RF_DIV) rs = fabs(a) <= 1 ? f64_raw(op, a * S, b, 0) : f64_raw(op, a, b * 0x1p-128, 0);
    else rs = fabs(a) <= fabs(b) ? f64_raw(op, a * S, b, c * S) : f64_raw(op, a, b * S, c * S);
    return fabs(rs) < 0x1p-894;
}

/* Exact x86 SSE arithmetic for non-NaN operands (recomp_simd.h handles NaNs inline):
 *  1. DAZ zeroes denormal inputs; otherwise a denormal input is a pending DE.
 *  2. Invalid (inf-inf, 0*inf, 0/0, inf/inf, sqrt(<0), FMA inf*0 / inf-inf) -> IE + default NaN;
 *     finite x/0 -> ZE + inf (inf/0 = inf is exact: no flag, SDM Vol.1 4.9.1.3). These pre-computation exceptions take precedence over DE (SDM 11.5.2.2).
 *  3. Otherwise compute under the guest rounding mode with the host FP environment: PE from
 *     FE_INEXACT, OE from FE_OVERFLOW; UE from x86 tininess AFTER rounding (computed here, the
 *     host's ARM rule is before rounding) when inexact or UE is unmasked; FTZ (UE masked) flushes
 *     a tiny result to ±0 and raises UE+PE. */
static int f32_invalid(int op, float a, float b, float c) {
    switch (op) {
        case RF_ADD: return isinf(a) && isinf(b) && signbit(a) != signbit(b);
        case RF_SUB: return isinf(a) && isinf(b) && signbit(a) == signbit(b);
        case RF_MUL: return (isinf(a) && b == 0) || (isinf(b) && a == 0);
        case RF_DIV: return (a == 0 && b == 0) || (isinf(a) && isinf(b));
        case RF_SQRT: return b < 0;
        default:
            if ((isinf(a) && b == 0) || (isinf(b) && a == 0)) return 1;
            return (isinf(a) || isinf(b)) && isinf(c) && (signbit(a) ^ signbit(b)) != signbit(c);
    }
}
static int f64_invalid(int op, double a, double b, double c) {
    switch (op) {
        case RF_ADD: return isinf(a) && isinf(b) && signbit(a) != signbit(b);
        case RF_SUB: return isinf(a) && isinf(b) && signbit(a) == signbit(b);
        case RF_MUL: return (isinf(a) && b == 0) || (isinf(b) && a == 0);
        case RF_DIV: return (a == 0 && b == 0) || (isinf(a) && isinf(b));
        case RF_SQRT: return b < 0;
        default:
            if ((isinf(a) && b == 0) || (isinf(b) && a == 0)) return 1;
            return (isinf(a) || isinf(b)) && isinf(c) && (signbit(a) ^ signbit(b)) != signbit(c);
    }
}

/* FTZ/DAZ fast path (GX/RC-FP-FTZDAZ). Audio DSP code (Wwise's renderer in SH:TSM) runs with MXCSR
 * FTZ|DAZ set (round-to-nearest, every exception masked), so MX_SLOW sends each of its FP ops out of
 * line, and the fenv round trip below (fesetround/feclearexcept/fetestexcept: FPCR/FPSR accesses)
 * made the audio thread ~20x slower than real time; it then held Wwise's main lock back to back and
 * starved the game thread (the frame-~130 black screen).
 * In that mode FTZ and DAZ have no effect on an operation whose operands are normal or zero and
 * whose result has a normal exponent: DAZ only rewrites denormal inputs, FTZ only flushes tiny
 * results, and neither DE nor UE can arise. Those are exactly the conditions under which the inline
 * fast path in recomp_simd.h runs in the default mode, so the same checks and the same exact
 * error-term PE detection give the exact x86 result and flags here; every other case (denormal
 * operand, zero/tiny/huge result, directed rounding, unmasked exceptions) still takes the exact
 * slow path. Kill switch: APS5_NO_FTZ_FASTPATH=1. Diagnostics: APS5_TRACE_FP_SLOW=1. */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define MX_FTZDAZ_ONLY(mx) ((((mx) & 0xFFC0u) & ~(MX_FTZ | MX_DAZ)) == 0x1F80u)
static int env_flag(atomic_int* cache, const char* name) {
    int v = atomic_load_explicit(cache, memory_order_relaxed);
    if (v < 0) {
        const char* t = getenv(name);
        v = (t && *t && *t != '0') ? 1 : 0;
        atomic_store_explicit(cache, v, memory_order_relaxed);
    }
    return v;
}
static atomic_int g_no_fast = -1, g_trace = -1;
static int ftz_fast_enabled(uint32_t mx) { return MX_FTZDAZ_ONLY(mx) && !env_flag(&g_no_fast, "APS5_NO_FTZ_FASTPATH"); }
static _Atomic unsigned long long g_calls, g_fast, g_ftzdaz, g_default, g_other;
static _Atomic unsigned g_last_mx;
static void trace_slow(uint32_t mx, int fast) {
    if (!env_flag(&g_trace, "APS5_TRACE_FP_SLOW")) return;
    const uint32_t mode = mx & 0xFFC0u;
    if (fast) atomic_fetch_add_explicit(&g_fast, 1, memory_order_relaxed);
    if (mode == 0x1F80u) atomic_fetch_add_explicit(&g_default, 1, memory_order_relaxed);
    else if (MX_FTZDAZ_ONLY(mx)) atomic_fetch_add_explicit(&g_ftzdaz, 1, memory_order_relaxed);
    else { atomic_fetch_add_explicit(&g_other, 1, memory_order_relaxed); atomic_store_explicit(&g_last_mx, mx, memory_order_relaxed); }
    const unsigned long long n = atomic_fetch_add_explicit(&g_calls, 1, memory_order_relaxed) + 1;
    if ((n & ((1ull << 23) - 1)) == 0)
        fprintf(stderr, "[fp-slow] %llu out-of-line FP ops: %llu FTZ/DAZ-only mode (%llu served by the FTZ/DAZ fast path), %llu default mode (denormal/tiny/huge operands or results), %llu other modes (last mxcsr 0x%x)\n",
                n, (unsigned long long)g_ftzdaz, (unsigned long long)g_fast, (unsigned long long)g_default, (unsigned long long)g_other, g_last_mx);
}
static int f32_fast(int op, uint32_t mx, uint32_t* fl, float a, float b, float c, float* out) {
    if (!f_ok(b) || (op != RF_SQRT && !f_ok(a)) || (op == RF_FMA && !f_ok(c))) return 0;
    float r;
    switch (op) {
        case RF_ADD:
        case RF_SUB: {
            const float bb = op == RF_SUB ? -b : b;
            r = op == RF_SUB ? a - b : a + b;
            if (!f_er(r, 2, 254) && r != 0) return 0;
            if (MX_NEEDPE(mx)) { float z = r - a, e = (a - (r - z)) + (bb - z); if (e != 0) *fl |= MXF_PE; }
            break;
        }
        case RF_MUL:
            r = a * b;
            if (r == 0) { if (a == 0 || b == 0) break; return 0; }
            if (!f_er(r, 25, 254)) return 0;
            if (MX_NEEDPE(mx) && __builtin_fmaf(a, b, -r) != 0) *fl |= MXF_PE;
            break;
        case RF_DIV:
            if (b == 0) return 0;
            if (a == 0) { r = a / b; break; }
            r = a / b;
            if (!f_er(a, 25, 253) || !f_er(r, 2, 254)) return 0;
            if (MX_NEEDPE(mx) && __builtin_fmaf(-r, b, a) != 0) *fl |= MXF_PE;
            break;
        case RF_SQRT:
            if (b == 0) { r = b; break; }
            if (b < 0 || !f_er(b, 25, 254)) return 0;
            r = __builtin_sqrtf(b);
            if (MX_NEEDPE(mx) && __builtin_fmaf(-r, r, b) != 0) *fl |= MXF_PE;
            break;
        default: {
            r = __builtin_fmaf(a, b, c);
            const double P = (double)a * (double)b, C = c, S = P + C, z = S - P, e = (P - (S - z)) + (C - z);
            if (r == 0) { if (S == 0 && e == 0) break; return 0; }
            if (!f_er(r, 2, 254)) return 0;
            if (MX_NEEDPE(mx) && !(S == (double)r && e == 0)) *fl |= MXF_PE;
            break;
        }
    }
    *out = r;
    return 1;
}
static int f64_fast(int op, uint32_t mx, uint32_t* fl, double a, double b, double c, double* out) {
    if (!d_ok(b) || (op != RF_SQRT && !d_ok(a)) || (op == RF_FMA && !d_ok(c))) return 0;
    double r;
    switch (op) {
        case RF_ADD:
        case RF_SUB: {
            const double bb = op == RF_SUB ? -b : b;
            r = op == RF_SUB ? a - b : a + b;
            if (!d_er(r, 2, 2046) && r != 0) return 0;
            if (MX_NEEDPE(mx)) { double z = r - a, e = (a - (r - z)) + (bb - z); if (e != 0) *fl |= MXF_PE; }
            break;
        }
        case RF_MUL:
            r = a * b;
            if (r == 0) { if (a == 0 || b == 0) break; return 0; }
            if (!d_er(r, 108, 2046)) return 0;
            if (MX_NEEDPE(mx) && __builtin_fma(a, b, -r) != 0) *fl |= MXF_PE;
            break;
        case RF_DIV:
            if (b == 0) return 0;
            if (a == 0) { r = a / b; break; }
            r = a / b;
            if (!d_er(a, 108, 2045) || !d_er(r, 2, 2046)) return 0;
            if (MX_NEEDPE(mx) && __builtin_fma(-r, b, a) != 0) *fl |= MXF_PE;
            break;
        case RF_SQRT:
            if (b == 0) { r = b; break; }
            if (b < 0 || !d_er(b, 108, 2046)) return 0;
            r = __builtin_sqrt(b);
            if (MX_NEEDPE(mx) && __builtin_fma(-r, r, b) != 0) *fl |= MXF_PE;
            break;
        default:
            if (MX_NEEDPE(mx)) return 0;  /* no wider type for an exactness check (as xd_fma) */
            r = __builtin_fma(a, b, c);
            if (!d_er(r, 2, 2046)) return 0;
            break;
    }
    *out = r;
    return 1;
}

float recomp_f32_op(int op, uint32_t mx, uint32_t* fl, float a, float b, float c) {
    if (ftz_fast_enabled(mx)) { float r; if (f32_fast(op, mx, fl, a, b, c, &r)) { trace_slow(mx, 1); return r; } }
    trace_slow(mx, 0);
    uint32_t f = 0;
    const int uses_a = op != RF_SQRT, uses_c = op == RF_FMA;
    if (mx & MX_DAZ) { a = dazf(mx, a); b = dazf(mx, b); c = dazf(mx, c); }
    else if ((uses_a && isdenf(a)) || isdenf(b) || (uses_c && isdenf(c))) f |= MXF_DE;
    if (f32_invalid(op, a, b, c)) { *fl |= MXF_IE; return U2F(XNANF); }
    if (op == RF_DIV && b == 0 && !isinf(a)) { *fl |= MXF_ZE; return U2F(((F2U(a) ^ F2U(b)) & 0x80000000u) | 0x7f800000u); }
    FpSave env;
    fp_enter(&env, mx);
    float r = f32_raw(op, a, b, c);
    const int ex = fetestexcept(FE_INEXACT | FE_OVERFLOW);
    const int tiny = f32_tiny_after_rounding(op, a, b, c, r);
    fp_leave(&env);
    if (ex & FE_OVERFLOW) f |= MXF_OE | MXF_PE;
    if (ex & FE_INEXACT) f |= MXF_PE;
    if (tiny) {
        if ((mx & MX_FTZ) && (mx & 0x0800u)) { f |= MXF_UE | MXF_PE; r = U2F(F2U(r) & 0x80000000u); }
        else if ((ex & FE_INEXACT) || !(mx & 0x0800u)) f |= MXF_UE;
    }
    *fl |= f;
    return r;
}

double recomp_f64_op(int op, uint32_t mx, uint32_t* fl, double a, double b, double c) {
    if (ftz_fast_enabled(mx)) { double r; if (f64_fast(op, mx, fl, a, b, c, &r)) { trace_slow(mx, 1); return r; } }
    trace_slow(mx, 0);
    uint32_t f = 0;
    const int uses_a = op != RF_SQRT, uses_c = op == RF_FMA;
    if (mx & MX_DAZ) { a = dazd(mx, a); b = dazd(mx, b); c = dazd(mx, c); }
    else if ((uses_a && isdend(a)) || isdend(b) || (uses_c && isdend(c))) f |= MXF_DE;
    if (f64_invalid(op, a, b, c)) { *fl |= MXF_IE; return U2D(XNAND); }
    if (op == RF_DIV && b == 0 && !isinf(a)) { *fl |= MXF_ZE; return U2D(((D2U(a) ^ D2U(b)) & 0x8000000000000000ull) | 0x7ff0000000000000ull); }
    FpSave env;
    fp_enter(&env, mx);
    double r = f64_raw(op, a, b, c);
    const int ex = fetestexcept(FE_INEXACT | FE_OVERFLOW);
    const int tiny = f64_tiny_after_rounding(op, a, b, c, r);
    fp_leave(&env);
    if (ex & FE_OVERFLOW) f |= MXF_OE | MXF_PE;
    if (ex & FE_INEXACT) f |= MXF_PE;
    if (tiny) {
        if ((mx & MX_FTZ) && (mx & 0x0800u)) { f |= MXF_UE | MXF_PE; r = U2D(D2U(r) & 0x8000000000000000ull); }
        else if ((ex & FE_INEXACT) || !(mx & 0x0800u)) f |= MXF_UE;
    }
    *fl |= f;
    return r;
}

static __attribute__((noinline)) float d2f_raw(double a) { return (float)a; }

float recomp_d2f_op(uint32_t mx, uint32_t* fl, double a) {
    uint32_t f = 0;
    if (mx & MX_DAZ) a = dazd(mx, a);
    else if (isdend(a)) f |= MXF_DE;
    FpSave env;
    fp_enter(&env, mx);
    float r = d2f_raw(a);
    const int ex = fetestexcept(FE_INEXACT | FE_OVERFLOW);
    int tiny = 0;
    if (r != 0 && !isinf(r)) {
        if (fabsf(r) < FLT_MIN) tiny = 1;
        else if (fabsf(r) == FLT_MIN) tiny = fabsf(d2f_raw(a * 0x1p64)) < 0x1p-62f;
    } else if (r == 0 && a != 0) {
        tiny = 1;
    }
    fp_leave(&env);
    if (ex & FE_OVERFLOW) f |= MXF_OE | MXF_PE;
    if (ex & FE_INEXACT) f |= MXF_PE;
    if (tiny) {
        if ((mx & MX_FTZ) && (mx & 0x0800u)) { f |= MXF_UE | MXF_PE; r = U2F(F2U(r) & 0x80000000u); }
        else if ((ex & FE_INEXACT) || !(mx & 0x0800u)) f |= MXF_UE;
    }
    *fl |= f;
    return r;
}

static __attribute__((noinline)) float i2f_raw(int64_t v) { return (float)v; }
static __attribute__((noinline)) double i2d_raw(int64_t v) { return (double)v; }

float recomp_i2f_op(uint32_t mx, uint32_t* fl, int64_t v) {
    FpSave env;
    fp_enter(&env, mx);
    float r = i2f_raw(v);
    if (fetestexcept(FE_INEXACT)) *fl |= MXF_PE;
    fp_leave(&env);
    return r;
}
double recomp_i2d_op(uint32_t mx, uint32_t* fl, int64_t v) {
    FpSave env;
    fp_enter(&env, mx);
    double r = i2d_raw(v);
    if (fetestexcept(FE_INEXACT)) *fl |= MXF_PE;
    fp_leave(&env);
    return r;
}

/* ---- PCMPESTRI/PCMPESTRM/PCMPISTRI/PCMPISTRM (SDM Vol.2 4.1) --------------------------------- */
unsigned recomp_pcmpstr(RV A_, RV B_, int64_t la, int64_t lb, int imm, int implicit, unsigned* flags) {
    RVu a = U(A_), b = U(B_);
    const int words = imm & 1, sgn = (imm >> 1) & 1, n = words ? 8 : 16;
    int64_t elem_a[16], elem_b[16];
    for (int i = 0; i < n; ++i) {
        elem_a[i] = words ? (sgn ? (int64_t)a.i16[i] : (int64_t)a.u16[i]) : (sgn ? (int64_t)a.i8[i] : (int64_t)a.u8[i]);
        elem_b[i] = words ? (sgn ? (int64_t)b.i16[i] : (int64_t)b.u16[i]) : (sgn ? (int64_t)b.i8[i] : (int64_t)b.u8[i]);
    }
    if (implicit) {
        la = n; lb = n;
        for (int i = n - 1; i >= 0; --i) { if (elem_a[i] == 0) la = i; if (elem_b[i] == 0) lb = i; }
    } else {
        /* absolute value, saturated to n (|INT64_MIN| saturates too) */
        la = la < 0 ? (la == INT64_MIN ? n : -la) : la;
        lb = lb < 0 ? (lb == INT64_MIN ? n : -lb) : lb;
        if (la > n) la = n;
        if (lb > n) lb = n;
    }
    unsigned res1 = 0;
    const int agg = (imm >> 2) & 3;
    for (int j = 0; j < n; ++j) {
        int bit = 0;
        const int vb = j < lb;
        switch (agg) {
            case 0:  /* equal any */
                for (int i = 0; i < la && vb; ++i) if (elem_a[i] == elem_b[j]) { bit = 1; break; }
                break;
            case 1:  /* ranges: a holds (lo, hi) pairs */
                for (int i = 0; i + 1 < n && vb; i += 2) {
                    if (i + 1 >= la) { if (i < la) { /* odd element count: the dangling lower bound */ } break; }
                    if (elem_b[j] >= elem_a[i] && elem_b[j] <= elem_a[i + 1]) { bit = 1; break; }
                }
                break;
            case 2: {  /* equal each */
                const int va = j < la;
                bit = (!va && !vb) ? 1 : (va != vb) ? 0 : elem_a[j] == elem_b[j];
                break;
            }
            default: {  /* equal ordered: needle a at position j of b */
                bit = 1;
                for (int k = 0; k < n - j; ++k) {
                    const int va = k < la, vbk = (j + k) < lb;
                    int eq;
                    if (!va) eq = 1;
                    else if (!vbk) eq = 0;
                    else eq = elem_a[k] == elem_b[j + k];
                    if (!eq) { bit = 0; break; }
                }
                break;
            }
        }
        res1 |= (unsigned)bit << j;
    }
    const unsigned all = (1u << n) - 1;
    unsigned res2;
    switch ((imm >> 4) & 3) {
        case 1: res2 = ~res1 & all; break;
        case 3: res2 = (res1 ^ ((1u << lb) - 1)) & all; break;  /* negate valid elements of b only */
        default: res2 = res1; break;
    }
    *flags = (res2 != 0) | ((unsigned)(lb < n) << 1) | ((unsigned)(la < n) << 2) | ((res2 & 1) << 3);
    return res2;
}
