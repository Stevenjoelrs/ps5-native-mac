/* freeze-130: recomp_f32_op/recomp_f64_op FTZ/DAZ fast path vs the exact slow path. Build: clang -std=gnu11 -O2 -Irecomp/runtime -Ishared recomp/tests/ftz_daz_fastpath_test.c recomp/runtime/recomp_simd.c
   Run with "N v" twice (APS5_NO_FTZ_FASTPATH=1 and unset) and diff: results and effective flags (fl | sticky mx flags) must be identical. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "recomp_rt.h"
#include "recomp_simd.h"
static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static float rf(void) {
    uint32_t u; int k = rnd() % 16;
    if (k == 0) u = (uint32_t)rnd() & 0x807fffffu;            /* denormal / zero */
    else if (k == 1) u = ((uint32_t)rnd() & 0x80000000u) | ((uint32_t)(rnd() % 4) << 23) | ((uint32_t)rnd() & 0x7fffff); /* near min */
    else if (k == 2) u = ((uint32_t)rnd() & 0x80000000u) | ((uint32_t)(251 + rnd() % 4) << 23) | ((uint32_t)rnd() & 0x7fffff); /* near max */
    else if (k == 3) u = (rnd() & 1) ? 0x80000000u : 0;
    else if (k == 4) u = ((uint32_t)rnd() & 0x80000000u) | ((uint32_t)(100 + rnd() % 56) << 23); /* exact-ish */
    else u = ((uint32_t)rnd() & 0x80000000u) | ((uint32_t)(64 + rnd() % 128) << 23) | ((uint32_t)rnd() & 0x7fffff);
    float f; memcpy(&f, &u, 4); return f;
}
static double rd(void) {
    uint64_t u; int k = rnd() % 16;
    if (k == 0) u = rnd() & 0x800fffffffffffffull;
    else if (k == 1) u = (rnd() & 0x8000000000000000ull) | ((rnd() % 112) << 52) | (rnd() & 0xfffffffffffffull);
    else if (k == 2) u = (rnd() & 0x8000000000000000ull) | ((uint64_t)(2043 + rnd() % 4) << 52) | (rnd() & 0xfffffffffffffull);
    else if (k == 3) u = (rnd() & 1) ? 0x8000000000000000ull : 0;
    else u = (rnd() & 0x8000000000000000ull) | ((uint64_t)(900 + rnd() % 250) << 52) | (rnd() & 0xfffffffffffffull);
    double d; memcpy(&d, &u, 8); return d;
}
int main(int argc, char** argv) {
    const long n = argc > 1 ? atol(argv[1]) : 2000000;
    const uint32_t modes[] = {0x9FC0u, 0x1FC0u, 0x9F80u, 0x9FC0u | MXF_PE, 0x1FC0u | MXF_PE, 0x9F80u | MXF_PE | MXF_UE};
    uint64_t h = 1469598103934665603ull; long fastable = 0;
    for (long i = 0; i < n; ++i) {
        const uint32_t mx = modes[rnd() % 6]; const int op = rnd() % 6;
        uint32_t fl = 0;
        if (rnd() & 1) {
            float a = rf(), b = rf(), c = rf(); float r = recomp_f32_op(op, mx, &fl, a, b, c);
            uint32_t u; memcpy(&u, &r, 4); h = (h ^ u) * 1099511628211ull;
            if (argc > 2) printf("f %d %x %08x %08x %08x -> %08x %x\n", op, mx, *(uint32_t*)&a, *(uint32_t*)&b, *(uint32_t*)&c, u, fl | (mx & 0x3f));
        } else {
            double a = rd(), b = rd(), c = rd(); double r = recomp_f64_op(op, mx, &fl, a, b, c);
            uint64_t u; memcpy(&u, &r, 8); h = (h ^ u) * 1099511628211ull;
            if (argc > 2) printf("d %d %x %016llx %016llx %016llx -> %016llx %x\n", op, mx, *(unsigned long long*)&a, *(unsigned long long*)&b, *(unsigned long long*)&c, (unsigned long long)u, fl | (mx & 0x3f));
        }
        h = (h ^ (fl | (mx & 0x3f))) * 1099511628211ull;
    }
    printf("hash %016llx n %ld\n", (unsigned long long)h, n);
    (void)fastable;
    return 0;
}
