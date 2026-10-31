/* GX-FP-NATIVE: every FP helper the recompiled code calls (recomp_simd.h X_*), run natively (host FPCR
 * programmed from MXCSR by recomp_fp_ldmxcsr, flags read back by recomp_fp_stmxcsr) must give the
 * bit-identical result of its exact software version (X_*_x, host FPCR default) for random lanes heavy
 * in denormals, NaNs (quiet/signalling, payloads), infinities, zeros, tiny/huge values and integer bit
 * patterns, in all four FTZ/DAZ combinations. MXCSR flags: the arithmetic/FMA/conversion helpers must
 * also match exactly (DE excluded: never reported natively); compares, ADDSUB/HADD/HSUB and DPPS may
 * differ (signalling-compare choice, flags of computed-but-unused lanes) and are only counted.
 * Directed rounding and unmasked exceptions must leave the native path (checked against _x as well).
 * Also: FPCR programming per MXCSR, lazy FPSR flags, fresh host threads keep the default FPCR, and the
 * first recomp_ctx_load_bias of a new guest state programs its thread's FPCR.
 * Build: clang -std=gnu11 -O2 -Irecomp/runtime -Ishared recomp/tests/fp_native_test.c recomp/runtime/recomp_simd.c
 *          recomp/runtime/recomp_rt.c -o fp_native_test
 * Run:   ./fp_native_test [N]          differential test (exit 1 on a result mismatch)
 *        ./fp_native_test bench [N]    ns per vector op (dependent chain) and per helper, native vs exact */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "recomp_rt.h"
#include "recomp_simd.h"

#if !RECOMP_FP_NATIVE_BUILD
int main(void) { puts("fp_native_test: not an arm64 build, nothing to test"); return 0; }
#else
static inline void set_fpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" ::"r"(v) : "memory"); }
static inline void set_fpsr(uint64_t v) { __asm__ volatile("msr fpsr, %0" ::"r"(v) : "memory"); }
static __attribute__((noinline)) void set_native(uint32_t on) { *(volatile uint32_t*)(uintptr_t)&recomp_fp_native = on; }

static uint64_t s = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static uint32_t rf(void) {
    uint32_t sg = (uint32_t)rnd() & 0x80000000u;
    switch (rnd() % 24) {
        case 0: return (uint32_t)rnd() & 0x807fffffu;                                              /* denormal / zero */
        case 1: return sg | ((uint32_t)(rnd() % 30) << 23) | ((uint32_t)rnd() & 0x7fffff);        /* tiny normal */
        case 2: return sg | ((uint32_t)(240 + rnd() % 15) << 23) | ((uint32_t)rnd() & 0x7fffff);  /* huge */
        case 3: return sg;
        case 4: return sg | 0x7f800000u;
        case 5: return sg | ((uint32_t)(110 + rnd() % 36) << 23) | ((uint32_t)rnd() & 0x7f0000u); /* short mantissa */
        case 6: return sg | ((uint32_t)(127 + rnd() % 2) << 23) | ((uint32_t)rnd() & 0x7fffff);   /* ~1: cancellation */
        case 7: return sg | 0x7fc00000u | ((uint32_t)rnd() & 0x3fffff);                          /* QNaN */
        case 8: return sg | 0x7f800000u | (((uint32_t)rnd() & 0x3fffff) | 1);                     /* SNaN */
        case 9: return (uint32_t)rnd() % 64;                                                     /* small ints as floats */
        case 10: return sg | ((uint32_t)(150 + rnd() % 12) << 23) | ((uint32_t)rnd() & 0x7fffff); /* ~2^31 (cvt range) */
        case 11: return sg | ((uint32_t)(126 + rnd() % 3) << 23) | (((uint32_t)rnd() & 1) << 22); /* .5 ties */
        default: return sg | ((uint32_t)(64 + rnd() % 128) << 23) | ((uint32_t)rnd() & 0x7fffff);
    }
}
static uint64_t rd(void) {
    uint64_t sg = rnd() & 0x8000000000000000ull;
    switch (rnd() % 24) {
        case 0: return rnd() & 0x800fffffffffffffull;
        case 1: return sg | ((rnd() % 200) << 52) | (rnd() & 0xfffffffffffffull);
        case 2: return sg | ((uint64_t)(1900 + rnd() % 146) << 52) | (rnd() & 0xfffffffffffffull);
        case 3: return sg;
        case 4: return sg | 0x7ff0000000000000ull;
        case 5: return sg | ((uint64_t)(1000 + rnd() % 46) << 52) | (rnd() & 0xff00000000000ull);
        case 6: return sg | ((uint64_t)(1023 + rnd() % 2) << 52) | (rnd() & 0xfffffffffffffull);
        case 7: return sg | 0x7ff8000000000000ull | (rnd() & 0x7ffffffffffffull);
        case 8: return sg | 0x7ff0000000000000ull | ((rnd() & 0x7ffffffffffffull) | 1);
        case 9: return sg | ((uint64_t)(874 + rnd() % 300) << 52) | (rnd() & 0xfffffffffffffull); /* float range edges */
        case 10: return sg | ((uint64_t)(1050 + rnd() % 12) << 52) | (rnd() & 0xfffffffffffffull);
        default: return sg | ((uint64_t)(700 + rnd() % 650) << 52) | (rnd() & 0xfffffffffffffull);
    }
}
static RV rvf(void) { RVu u; for (int i = 0; i < 4; ++i) u.u32[i] = rf(); return V(u); }
static RV rvd(void) { RVu u; for (int i = 0; i < 2; ++i) u.u64[i] = rd(); return V(u); }
static RV rvi(void) { RVu u; for (int i = 0; i < 2; ++i) u.u64[i] = rnd() % 3 ? rnd() : rnd() % 100000; return V(u); }

/* one uniform signature: (mx, fl, a, b, c, k), k = predicate / imm / form*16+kind / int64 */
typedef RV (*Fn)(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k);
#define T2(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; (void)k; return X_##n(mx, fl, a, b); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; (void)k; return X_##n##_x(mx, fl, a, b); }
#define T1(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)a; (void)c; (void)k; return X_##n(mx, fl, b); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)a; (void)c; (void)k; return X_##n##_x(mx, fl, b); }
#define T2K(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; return X_##n(mx, fl, a, b, k); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; return X_##n##_x(mx, fl, a, b, k); }
#define T1K(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)a; (void)c; return X_##n(mx, fl, b, k); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)a; (void)c; return X_##n##_x(mx, fl, b, k); }
#define T3(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { return X_##n(mx, fl, a, b, c, k >> 4 == 1 ? 132 : k >> 4 == 2 ? 213 : 231, k & 15); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { return X_##n##_x(mx, fl, a, b, c, k >> 4 == 1 ? 132 : k >> 4 == 2 ? 213 : 231, k & 15); }
#define TCOMI(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; return VFROM32(X_##n(mx, fl, a, b, k)); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; return VFROM32(X_##n##_x(mx, fl, a, b, k)); }
#define TSI(n) \
    static __attribute__((noinline)) RV n##_N(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; (void)k; return X_##n(mx, fl, a, (int64_t)U(b).u64[0]); } \
    static __attribute__((noinline)) RV n##_E(uint32_t mx, uint32_t* fl, RV a, RV b, RV c, int k) { (void)c; (void)k; return X_##n##_x(mx, fl, a, (int64_t)U(b).u64[0]); }
#define ARITH4(op) T2(op##ps) T2(op##pd) T2(op##ss) T2(op##sd)
ARITH4(add) ARITH4(sub) ARITH4(mul) ARITH4(div) ARITH4(min) ARITH4(max)
T1(sqrtps) T1(sqrtpd) T2(sqrtss) T2(sqrtsd)
T2(addsubps) T2(addsubpd) T2(haddps) T2(haddpd) T2(hsubps) T2(hsubpd)
T2K(cmpps) T2K(cmppd) T2K(cmpss) T2K(cmpsd) TCOMI(comiss) TCOMI(comisd)
T1K(roundps) T1K(roundpd) T2K(roundss) T2K(roundsd) T2K(dpps) T2K(dppd)
T3(fmaps) T3(fmapd) T3(fmass) T3(fmasd)
T1(cvtdq2ps) T1(cvtps2dq) T1(cvttps2dq) T1(cvtps2pd) T1(cvtpd2ps) T2(cvtss2sd) T2(cvtsd2ss) TSI(cvtsi2ss) TSI(cvtsi2sd)

enum { IN_F, IN_D, IN_I, IN_FD /* a,c float; b double */, IN_DF, IN_FI };
typedef struct Case { const char* name; Fn n, e; int in; int kmin, kmax; int flags_exact; } Case;
#define C(nm, in, k0, k1, fx) {#nm, nm##_N, nm##_E, in, k0, k1, fx}
static const Case cases[] = {
    C(addps, IN_F, 0, 0, 1), C(addpd, IN_D, 0, 0, 1), C(addss, IN_F, 0, 0, 1), C(addsd, IN_D, 0, 0, 1),
    C(subps, IN_F, 0, 0, 1), C(subpd, IN_D, 0, 0, 1), C(subss, IN_F, 0, 0, 1), C(subsd, IN_D, 0, 0, 1),
    C(mulps, IN_F, 0, 0, 1), C(mulpd, IN_D, 0, 0, 1), C(mulss, IN_F, 0, 0, 1), C(mulsd, IN_D, 0, 0, 1),
    C(divps, IN_F, 0, 0, 1), C(divpd, IN_D, 0, 0, 1), C(divss, IN_F, 0, 0, 1), C(divsd, IN_D, 0, 0, 1),
    C(minps, IN_F, 0, 0, 1), C(minpd, IN_D, 0, 0, 1), C(minss, IN_F, 0, 0, 1), C(minsd, IN_D, 0, 0, 1),
    C(maxps, IN_F, 0, 0, 1), C(maxpd, IN_D, 0, 0, 1), C(maxss, IN_F, 0, 0, 1), C(maxsd, IN_D, 0, 0, 1),
    C(sqrtps, IN_F, 0, 0, 1), C(sqrtpd, IN_D, 0, 0, 1), C(sqrtss, IN_F, 0, 0, 1), C(sqrtsd, IN_D, 0, 0, 1),
    C(addsubps, IN_F, 0, 0, 0), C(addsubpd, IN_D, 0, 0, 0), C(haddps, IN_F, 0, 0, 0), C(haddpd, IN_D, 0, 0, 0),
    C(hsubps, IN_F, 0, 0, 0), C(hsubpd, IN_D, 0, 0, 0),
    C(cmpps, IN_F, 0, 31, 0), C(cmppd, IN_D, 0, 31, 0), C(cmpss, IN_F, 0, 31, 0), C(cmpsd, IN_D, 0, 31, 0),
    C(comiss, IN_F, 0, 1, 0), C(comisd, IN_D, 0, 1, 0),
    C(roundps, IN_F, 0, 15, 0), C(roundpd, IN_D, 0, 15, 0), C(roundss, IN_F, 0, 15, 0), C(roundsd, IN_D, 0, 15, 0),
    C(dpps, IN_F, 0, 255, 0), C(dppd, IN_D, 0, 255, 0),
    C(fmaps, IN_F, 16, 53, 2), C(fmapd, IN_D, 16, 53, 2), C(fmass, IN_F, 16, 51, 1), C(fmasd, IN_D, 16, 51, 1),
    C(cvtdq2ps, IN_I, 0, 0, 1), C(cvtps2dq, IN_F, 0, 0, 1), C(cvttps2dq, IN_F, 0, 0, 1), C(cvtps2pd, IN_F, 0, 0, 1),
    C(cvtpd2ps, IN_D, 0, 0, 1), C(cvtss2sd, IN_DF, 0, 0, 1), C(cvtsd2ss, IN_FD, 0, 0, 1), C(cvtsi2ss, IN_FI, 0, 0, 1),
    C(cvtsi2sd, IN_FI, 0, 0, 1),
};
#define NCASES (int)(sizeof cases / sizeof cases[0])

static uint32_t fl_native;
static RV run_native(const Case* t, uint32_t mx, RV a, RV b, RV c, int k) {
    set_native(1);
    recomp_fp_ldmxcsr(mx);  /* programs FPCR, clears FPSR */
    uint32_t fl = 0;
    RV r = t->n(mx, &fl, a, b, c, k);
    fl_native = (recomp_fp_stmxcsr(0) | fl) & 0x3f;
    set_fpcr(0); set_fpsr(0);
    set_native(0);
    return r;
}
static RV run_exact(const Case* t, uint32_t mx, RV a, RV b, RV c, int k, uint32_t* fl) {
    set_fpcr(0); set_fpsr(0);
    *fl = 0;
    return t->e(mx, fl, a, b, c, k);
}
static RV gen(int in, int which) {
    switch (in) {
        case IN_F: return rvf();
        case IN_D: return rvd();
        case IN_I: return rvi();
        case IN_FD: return which == 1 ? rvd() : rvf();
        case IN_DF: return which == 1 ? rvf() : rvd();
        default: return which == 1 ? rvi() : rvf();
    }
}
static int kpick(const Case* t) {
    if (t->kmin == 16) {  /* FMA: form 1..3 << 4 | kind 0..5 (scalar: 0..3) */
        const int kinds = t->kmax == 53 ? 6 : 4;
        return (int)((1 + rnd() % 3) << 4) | (int)(rnd() % kinds);
    }
    return t->kmin + (int)(rnd() % (uint64_t)(t->kmax - t->kmin + 1));
}

static int test(long N) {
    long bad_total = 0, flag_bad_exact = 0;
    static const uint32_t modes[] = {0x1F80u, 0x1F80u | MX_FTZ, 0x1F80u | MX_DAZ, 0x1F80u | MX_FTZ | MX_DAZ,
                                     /* not native: must route to the exact helper */ 0x1F80u | 0x6000u, 0x1F80u | 0x2000u | MX_FTZ | MX_DAZ,
                                     0x1F80u & ~0x0200u /* ZE unmasked */, 0x1F80u | 0x20u /* PE already sticky */};
    for (int ci = 0; ci < NCASES; ++ci) {
        const Case* t = &cases[ci];
        long bad = 0, fbad = 0, fnreq = 0, n = 0;
        for (unsigned mi = 0; mi < sizeof modes / sizeof modes[0]; ++mi) {
            const uint32_t mx = modes[mi];
            for (long i = 0; i < N; ++i) {
                RV a = gen(t->in, 0), b = gen(t->in, 1), c = gen(t->in, 2);
                const int k = kpick(t);
                uint32_t fe;
                RV rn = run_native(t, mx, a, b, c, k), re = run_exact(t, mx, a, b, c, k, &fe);
                ++n;
                if (memcmp(&rn, &re, 16) != 0) {
                    if (++bad <= 5) {
                        RVu A = U(a), B = U(b), Cc = U(c), X = U(rn), Y = U(re);
                        printf("MISMATCH %-9s mx=%04x k=%d a=%016llx%016llx b=%016llx%016llx c=%016llx%016llx native=%016llx%016llx exact=%016llx%016llx\n",
                               t->name, mx, k, (unsigned long long)A.u64[1], (unsigned long long)A.u64[0], (unsigned long long)B.u64[1],
                               (unsigned long long)B.u64[0], (unsigned long long)Cc.u64[1], (unsigned long long)Cc.u64[0], (unsigned long long)X.u64[1],
                               (unsigned long long)X.u64[0], (unsigned long long)Y.u64[1], (unsigned long long)Y.u64[0]);
                    }
                    continue;
                }
                /* flags: sticky union as STMXCSR would show it, DE excluded (never reported natively) */
                const uint32_t want = (fe | (mx & 0x3f)) & ~MXF_DE & 0x3f, got = (fl_native | (mx & 0x3f)) & ~MXF_DE & 0x3f;
                /* fmaddsub/fmsubadd compute both results: flags of unused lanes are allowed */
                const int need = t->flags_exact == 2 ? (k & 15) < 4 : t->flags_exact;
                if (want != got && !need) ++fnreq;
                else if (want != got) {
                    ++fbad;
                    if (fbad <= 3)
                        printf("FLAGS    %-9s mx=%04x k=%d native=%02x exact=%02x\n", t->name, mx, k, got, want);
                }
            }
        }
        printf("  %-10s %9ld ops  %6ld result mismatches  %7ld flag mismatches  %7ld flag differences (allowed)\n", t->name, n, bad, fbad, fnreq);
        bad_total += bad;
        flag_bad_exact += fbad;
    }
    printf("fp_native_test: %ld result mismatches, %ld flag mismatches in flag-exact helpers\n", bad_total, flag_bad_exact);
    return bad_total || flag_bad_exact ? 1 : 0;
}

/* ---- microbenchmark: a dependent mul/add/fma chain like Wwise/PhysX inner loops -------------- */
static double now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e9 + ts.tv_nsec; }
static __attribute__((noinline)) RV chain(uint32_t mx, RV x, RV y, RV z, RV w, long n, uint32_t* flp) {
    uint32_t _fl = 0;
    for (long i = 0; i < n; ++i) {  /* bounded: x -> 0.9999 (lane 3 of the denormal runs stays denormal) */
        x = X_mulps(mx, &_fl, x, y);
        x = X_addps(mx, &_fl, x, z);
        x = X_fmaps(mx, &_fl, x, y, z, 231, 0);
        x = X_subps(mx, &_fl, x, z);
        x = X_minps(mx, &_fl, x, w);
    }
    *flp = _fl;
    return x;
}
static void bench(long N) {
    RVu x, y, z, w;
    for (int i = 0; i < 4; ++i) { x.f32[i] = 0.75f + 0.01f * i; y.f32[i] = 0.9999f; z.f32[i] = 1e-4f; w.f32[i] = 2.0f; }
    struct { const char* what; uint32_t native, mx; RVu x; } runs[] = {
        {"native, MXCSR 0x1f80", 1, 0x1F80u, x}, {"native, MXCSR 0x9fc0 (FTZ|DAZ)", 1, 0x9FC0u, x},
        {"exact (APS5_FP_EXACT=1), 0x1f80", 0, 0x1F80u, x}, {"exact (APS5_FP_EXACT=1), 0x9fc0", 0, 0x9FC0u, x},
        {"native, denormal lanes 0x1f80", 1, 0x1F80u, x}, {"exact, denormal lanes 0x1f80 (fenv slow path)", 0, 0x1F80u, x},
        {"native, round-to-zero 0x7f80 (exact path)", 1, 0x7F80u, x}};
    for (unsigned r = 0; r < sizeof runs / sizeof runs[0]; ++r) {
        RVu xi = runs[r].x, zi = z;
        if (strstr(runs[r].what, "denormal")) { xi.u32[3] = 5; zi.u32[3] = 3; }  /* SH:TSM AABB 4th lane: an int as a float */
        set_native(runs[r].native);
        if (runs[r].native) recomp_fp_ldmxcsr(runs[r].mx); else set_fpcr(0);
        uint32_t fl;
        const long n = strstr(runs[r].what, "exact") || strstr(runs[r].what, "zero") ? N / 20 : N;
        const double t0 = now();
        RV o = chain(runs[r].mx, V(xi), V(y), V(zi), V(w), n, &fl);
        const double t1 = now();
        printf("  %-48s %7.2f ns per vector op (%.3g)\n", runs[r].what, (t1 - t0) / (5.0 * n), (double)U(o).f32[0]);
        set_fpcr(0);
    }
    set_native(0);
}

/* ---- per-helper cost: one call of the (noinline) wrapper on normal lanes, and on lanes that make the
 * exact helper take its fenv slow path (denormal / tiny operands) ----------------------------------- */
static void bench_helpers(long N) {
    printf("  %-10s %9s %9s %12s %12s   (ns per call incl. ~1 ns call overhead)\n", "helper", "native", "exact", "native-den", "exact-den");
    for (int ci = 0; ci < NCASES; ++ci) {
        const Case* t = &cases[ci];
        RVu a, b, c, ad, bd;
        for (int i = 0; i < 4; ++i) { a.f32[i] = 1.25f + i; b.f32[i] = 0.75f - 0.1f * i; c.f32[i] = 3.0f; }
        if (t->in == IN_D || t->in == IN_DF) for (int i = 0; i < 2; ++i) { a.f64[i] = 1.25 + i; b.f64[i] = 0.75 - 0.1 * i; c.f64[i] = 3.0; }
        if (t->in == IN_I || t->in == IN_FI) for (int i = 0; i < 4; ++i) b.i32[i] = 1000 + i;
        if (t->in == IN_FD) for (int i = 0; i < 2; ++i) b.f64[i] = 0.75 - 0.1 * i;
        if (t->in == IN_DF) for (int i = 0; i < 4; ++i) b.f32[i] = 0.75f - 0.1f * i;
        ad = a; bd = b;
        if (t->in == IN_F || t->in == IN_FD || t->in == IN_FI) { ad.u32[0] = 5; ad.u32[3] = 7; }
        if (t->in == IN_D || t->in == IN_DF) { ad.u64[0] = 5; }
        const int k = t->kmin == 16 ? 0x30 : t->kmin;
        double ns[4];
        for (int m = 0; m < 4; ++m) {
            const int native = !(m & 1);
            const RV A = V(m >= 2 ? ad : a), B = V(m >= 2 ? bd : b), C3 = V(c);
            set_native(native);
            if (native) recomp_fp_ldmxcsr(0x1F80u); else set_fpcr(0);
            uint32_t fl = 0;
            const Fn f = native ? t->n : t->e;
            const long n = native ? N : N / 4;
            RV acc = VZERO();
            const double t0 = now();
            for (long i = 0; i < n; ++i) acc = X_pxor(acc, f(0x1F80u, &fl, A, B, C3, k));
            ns[m] = (now() - t0) / n;
            if (U(acc).u64[0] == 0x123456789ull) puts("");
        }
        set_native(0); set_fpcr(0);
        printf("  %-10s %9.2f %9.2f %12.2f %12.2f\n", t->name, ns[0], ns[1], ns[2], ns[3]);
    }
}

/* ---- runtime: FPCR programming, lazy flags, per-thread state ------------------------------------ */
static inline uint64_t get_fpcr(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)::"memory"); return v; }
static void* fpcr_of_new_thread(void* out) { *(uint64_t*)out = get_fpcr(); return NULL; }
static int runtime_checks(void) {
    int bad = 0;
    set_native(1);
    static const struct { uint32_t mx; uint64_t fpcr; } map[] = {
        {0x1F80u, 0x2}, {0x9F80u, 0x1000002}, {0x1FC0u, 0x3}, {0x9FC0u, 0x1000003}, {0xFFC0u, 0x1000003}, {0x1F80u, 0x2}};
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; ++i) {
        recomp_fp_ldmxcsr(map[i].mx);
        if (get_fpcr() != map[i].fpcr) { printf("FPCR for mxcsr %04x: %llx, want %llx\n", map[i].mx, (unsigned long long)get_fpcr(), (unsigned long long)map[i].fpcr); ++bad; }
    }
    /* lazy flags: 1/0 -> ZE, 1/3 -> PE, huge*huge -> OE PE, LDMXCSR clears them, DE never */
    volatile float one = 1.0f, zero = 0.0f, three = 3.0f, huge = 3e38f;
    recomp_fp_ldmxcsr(0x1F80u);
    uint32_t _fl = 0;
    RVu x; x.f32[0] = one; x.f32[1] = one; x.f32[2] = huge; x.f32[3] = one;
    RVu y; y.f32[0] = zero; y.f32[1] = three; y.f32[2] = huge; y.f32[3] = one;
    volatile RV sink;  /* a native op whose result is dead is deleted by the compiler, flags included */
    sink = X_divps(0x1F80u, &_fl, V(x), V(y));
    sink = X_mulps(0x1F80u, &_fl, V(x), V(y));
    (void)sink;
    const uint32_t got = recomp_fp_stmxcsr(0x1F80u);
    if (got != (0x1F80u | MXF_ZE | MXF_PE | MXF_OE) || _fl) { printf("lazy flags: stmxcsr %04x (fl %x), want %04x\n", got, _fl, 0x1F80u | MXF_ZE | MXF_PE | MXF_OE); ++bad; }
    recomp_fp_ldmxcsr(0x1F80u);
    if (recomp_fp_stmxcsr(0x1F80u) != 0x1F80u) { printf("ldmxcsr did not clear the FPSR flags\n"); ++bad; }
    /* a fresh host thread starts with the default FPCR (CP/Metal/GCD threads are never affected) */
    uint64_t child = ~0ull;
    pthread_t th;
    recomp_fp_ldmxcsr(0x9FC0u);
    pthread_create(&th, NULL, fpcr_of_new_thread, &child);
    pthread_join(th, NULL);
    if (child != 0) { printf("new thread FPCR %llx (want 0)\n", (unsigned long long)child); ++bad; }
    /* lazy thread start: the first recomp_ctx_load_bias of a fresh guest state programs FPCR from its MXCSR */
    set_fpcr(0);
    static RecompCtx ctx __attribute__((aligned(64)));
    recomp_ctx_init(&ctx);
    ctx.mxcsr = 0x9FC0u;
    (void)recomp_ctx_load_bias(&ctx);
    if (get_fpcr() != 0x1000003) { printf("first guest function: FPCR %llx, want 1000003\n", (unsigned long long)get_fpcr()); ++bad; }
    set_fpcr(0);
    (void)recomp_ctx_load_bias(&ctx);
    if (get_fpcr() != 0) { printf("FPCR reprogrammed on a later call\n"); ++bad; }
    set_native(0); set_fpcr(0);
    printf("runtime checks: %d failures\n", bad);
    return bad != 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "bench")) { bench(argc > 2 ? atol(argv[2]) : 20000000); bench_helpers(argc > 2 ? atol(argv[2]) / 4 : 5000000); return 0; }
    const int rt = runtime_checks();
    return test(argc > 1 ? atol(argv[1]) : 20000) | rt;
}
#endif
