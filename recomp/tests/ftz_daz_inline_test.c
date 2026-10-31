/* GX/RC-FP-FTZDAZ-INLINE: the INLINE fast path of recomp_simd.h (xf_* / xd_* helpers the recompiled code
 * calls) under MXCSR modes with FTZ and/or DAZ set must give bit-identical results and identical effective
 * flags (fl | sticky mx flags) to the exact out-of-line path computed with the host FP environment
 * (recomp_f32_op & co with APS5_NO_FTZ_FASTPATH=1, i.e. no shortcut anywhere).
 * Build: clang -std=gnu11 -O2 -Irecomp/runtime -Ishared recomp/tests/ftz_daz_inline_test.c recomp/runtime/recomp_simd.c -o ftz_daz_inline_test
 * Run:   ./ftz_daz_inline_test [N]         exactness (exit 1 on any mismatch; also checks the default mode)
 *        ./ftz_daz_inline_test bench [N]   ns per op of an FTZ|DAZ mul/add/fma mix (compare with -DRECOMP_NO_FTZ_INLINE) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "recomp_rt.h"

/* Route the inline helpers' out-of-line calls through counters, so the test also reports how many
 * operations the inline fast path served itself. */
#define recomp_f32_op cnt_f32_op
#define recomp_f64_op cnt_f64_op
#define recomp_d2f_op cnt_d2f_op
#define recomp_i2f_op cnt_i2f_op
#define recomp_i2d_op cnt_i2d_op
#include "recomp_simd.h"
#undef recomp_f32_op
#undef recomp_f64_op
#undef recomp_d2f_op
#undef recomp_i2f_op
#undef recomp_i2d_op
float recomp_f32_op(int op, uint32_t mx, uint32_t* fl, float a, float b, float c);
double recomp_f64_op(int op, uint32_t mx, uint32_t* fl, double a, double b, double c);
float recomp_d2f_op(uint32_t mx, uint32_t* fl, double a);
float recomp_i2f_op(uint32_t mx, uint32_t* fl, int64_t v);
double recomp_i2d_op(uint32_t mx, uint32_t* fl, int64_t v);
static unsigned long long g_ool;
float cnt_f32_op(int op, uint32_t mx, uint32_t* fl, float a, float b, float c) { ++g_ool; return recomp_f32_op(op, mx, fl, a, b, c); }
double cnt_f64_op(int op, uint32_t mx, uint32_t* fl, double a, double b, double c) { ++g_ool; return recomp_f64_op(op, mx, fl, a, b, c); }
float cnt_d2f_op(uint32_t mx, uint32_t* fl, double a) { ++g_ool; return recomp_d2f_op(mx, fl, a); }
float cnt_i2f_op(uint32_t mx, uint32_t* fl, int64_t v) { ++g_ool; return recomp_i2f_op(mx, fl, v); }
double cnt_i2d_op(uint32_t mx, uint32_t* fl, int64_t v) { ++g_ool; return recomp_i2d_op(mx, fl, v); }

static uint64_t s = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static float rf(void) {
    uint32_t u, sg = (uint32_t)rnd() & 0x80000000u;
    switch (rnd() % 20) {
        case 0: u = (uint32_t)rnd() & 0x807fffffu; break;                                        /* denormal / zero */
        case 1: u = sg | ((uint32_t)(rnd() % 30) << 23) | ((uint32_t)rnd() & 0x7fffff); break;  /* tiny normals */
        case 2: u = sg | ((uint32_t)(240 + rnd() % 15) << 23) | ((uint32_t)rnd() & 0x7fffff); break; /* huge */
        case 3: u = sg; break;                                                                   /* ±0 */
        case 4: u = sg | 0x7f800000u; break;                                                     /* ±inf */
        case 5: u = sg | ((uint32_t)(110 + rnd() % 36) << 23) | ((uint32_t)rnd() & 0x7f0000u); break; /* short mantissas: exact results */
        case 6: u = sg | ((uint32_t)(127 + rnd() % 2) << 23) | ((uint32_t)rnd() & 0x7fffff); break;  /* ~1, cancellation */
        default: u = sg | ((uint32_t)(64 + rnd() % 128) << 23) | ((uint32_t)rnd() & 0x7fffff);
    }
    float f; memcpy(&f, &u, 4); return f;
}
static double rd(void) {
    uint64_t u, sg = rnd() & 0x8000000000000000ull;
    switch (rnd() % 20) {
        case 0: u = rnd() & 0x800fffffffffffffull; break;
        case 1: u = sg | ((rnd() % 200) << 52) | (rnd() & 0xfffffffffffffull); break;
        case 2: u = sg | ((uint64_t)(1900 + rnd() % 146) << 52) | (rnd() & 0xfffffffffffffull); break;
        case 3: u = sg; break;
        case 4: u = sg | 0x7ff0000000000000ull; break;
        case 5: u = sg | ((uint64_t)(1000 + rnd() % 46) << 52) | (rnd() & 0xff00000000000ull); break;
        case 6: u = sg | ((uint64_t)(1023 + rnd() % 2) << 52) | (rnd() & 0xfffffffffffffull); break;
        case 7: u = sg | ((uint64_t)(874 + rnd() % 300) << 52) | (rnd() & 0xfffffffffffffull); break; /* d2f range edges */
        default: u = sg | ((uint64_t)(700 + rnd() % 650) << 52) | (rnd() & 0xfffffffffffffull);
    }
    double d; memcpy(&d, &u, 8); return d;
}
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t d2u(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }

static long g_n, g_bad;
static void check(const char* what, uint32_t mx, uint64_t r1, uint32_t fl1, uint64_t r2, uint32_t fl2, uint64_t a, uint64_t b, uint64_t c) {
    ++g_n;
    fl1 |= mx & 0x3f; fl2 |= mx & 0x3f;
    if (r1 == r2 && fl1 == fl2) return;
    if (++g_bad <= 20) printf("MISMATCH %s mx=%04x a=%llx b=%llx c=%llx inline=%llx/%02x exact=%llx/%02x\n", what, mx,
                              (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)r1, fl1, (unsigned long long)r2, fl2);
}

static void one(uint32_t mx) {
    uint32_t f1 = 0, f2 = 0;
    const int op = (int)(rnd() % 11);
    if (op < 6) {
        float a = rf(), b = rf(), c = rf(), r1, r2;
        switch (op) {
            case 0: r1 = xf_add(mx, &f1, a, b); r2 = recomp_f32_op(RF_ADD, mx, &f2, a, b, 0); break;
            case 1: r1 = xf_sub(mx, &f1, a, b); r2 = recomp_f32_op(RF_SUB, mx, &f2, a, b, 0); break;
            case 2: r1 = xf_mul(mx, &f1, a, b); r2 = recomp_f32_op(RF_MUL, mx, &f2, a, b, 0); break;
            case 3: r1 = xf_div(mx, &f1, a, b); r2 = recomp_f32_op(RF_DIV, mx, &f2, a, b, 0); break;
            case 4: b = b < 0 ? -b : b; r1 = xf_sqrt(mx, &f1, b); r2 = recomp_f32_op(RF_SQRT, mx, &f2, 0, b, 0); break;
            default: {
                const int np = (int)(rnd() & 1), na = (int)(rnd() & 1);
                r1 = xf_fma(mx, &f1, a, b, c, 213, np, na);  /* 213: o2*o1+o3 */
                r2 = recomp_f32_op(RF_FMA, mx, &f2, np ? -b : b, a, na ? -c : c);
            }
        }
        check("f32", mx | (uint32_t)op << 16, f2u(r1), f1, f2u(r2), f2, f2u(a), f2u(b), f2u(c));
    } else if (op < 10) {
        double a = rd(), b = rd(), c = rd(), r1, r2;
        switch (op) {
            case 6: r1 = xd_add(mx, &f1, a, b); r2 = recomp_f64_op(RF_ADD, mx, &f2, a, b, 0); break;
            case 7: r1 = xd_mul(mx, &f1, a, b); r2 = recomp_f64_op(RF_MUL, mx, &f2, a, b, 0); break;
            case 8: r1 = xd_div(mx, &f1, a, b); r2 = recomp_f64_op(RF_DIV, mx, &f2, a, b, 0); break;
            default: {
                const int np = (int)(rnd() & 1), na = (int)(rnd() & 1);
                r1 = xd_fma(mx, &f1, a, b, c, 213, np, na);
                r2 = recomp_f64_op(RF_FMA, mx, &f2, np ? -b : b, a, na ? -c : c);
            }
        }
        check("f64", mx | (uint32_t)op << 16, d2u(r1), f1, d2u(r2), f2, d2u(a), d2u(b), d2u(c));
        if (op == 6) {  /* sub and sqrt share the f64 slot */
            uint32_t g1 = 0, g2 = 0;
            check("f64sub", mx, d2u(xd_sub(mx, &g1, a, b)), g1, d2u(recomp_f64_op(RF_SUB, mx, &g2, a, b, 0)), g2, d2u(a), d2u(b), 0);
            const double q = b < 0 ? -b : b; g1 = g2 = 0;
            check("f64sqrt", mx, d2u(xd_sqrt(mx, &g1, q)), g1, d2u(recomp_f64_op(RF_SQRT, mx, &g2, 0, q, 0)), g2, 0, d2u(q), 0);
        }
    } else {
        const double x = rd();
        const float r1 = xd2f(mx, &f1, x), r2 = recomp_d2f_op(mx, &f2, x);
        check("d2f", mx, f2u(r1), f1, f2u(r2), f2, d2u(x), 0, 0);
        const int64_t v = (int64_t)(rnd() >> (rnd() % 64)) * ((rnd() & 1) ? -1 : 1);
        uint32_t g1 = 0, g2 = 0;
        check("i2f", mx, f2u(xf_fromi(mx, &g1, v)), g1, f2u(recomp_i2f_op(mx, &g2, v)), g2, (uint64_t)v, 0, 0);
        g1 = g2 = 0;
        check("i2d", mx, d2u(xd_fromi(mx, &g1, v)), g1, d2u(recomp_i2d_op(mx, &g2, v)), g2, (uint64_t)v, 0, 0);
    }
}

static int bench(long n) {
    volatile float sink = 0;
    float acc = 1.0f, x = 1.0001f, y = 0.9999f;
    uint32_t fl = 0, mx = 0x9FC0u | MXF_PE;  /* Wwise: FTZ|DAZ, RN, all masked, PE sticky */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (long i = 0; i < n; ++i) {
        acc = xf_mul(mx, &fl, acc, x);
        acc = xf_add(mx, &fl, acc, y);
        acc = xf_fma(mx, &fl, acc, x, -y, 213, 0, 0);
        if (acc > 1e6f || acc < -1e6f) acc = 1.0f;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    sink = acc;
    const double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / (3.0 * n);
    printf("bench %s: %.2f ns/op over %ld ops, %llu out of line (%.1f%%)\n",
#ifdef RECOMP_NO_FTZ_INLINE
           "RECOMP_NO_FTZ_INLINE",
#else
           "inline FTZ/DAZ",
#endif
           ns, 3 * n, g_ool, 100.0 * g_ool / (3.0 * n));
    (void)sink;
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "bench") == 0) return bench(argc > 2 ? atol(argv[2]) : 20000000);
    setenv("APS5_NO_FTZ_FASTPATH", "1", 1);  /* the reference is the fenv path, no shortcut */
    const long n = argc > 1 ? atol(argv[1]) : 3000000;
    const uint32_t modes[] = {0x9FC0u, 0x1FC0u, 0x9F80u, 0x9FC0u | MXF_PE, 0x1FC0u | MXF_PE, 0x9F80u | MXF_PE | MXF_UE, 0x9FC0u | 0x3f,
                              0x1F80u, 0x1F80u | MXF_PE};  /* last two: default mode, unchanged behaviour */
    const int nm = (int)(sizeof modes / sizeof modes[0]);
    for (long i = 0; i < n; ++i) one(modes[rnd() % nm]);
    const unsigned long long ool = g_ool;
    printf("checks %ld mismatches %ld; out-of-line calls by the inline helpers %llu (%.1f%% of checks served inline)\n", g_n, g_bad, ool,
           100.0 * (1.0 - (double)ool / (double)g_n));
    return g_bad != 0;
}
