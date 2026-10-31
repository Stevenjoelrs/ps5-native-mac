/* arm64 crypto-extension path vs portable C path of recomp_crypto.h on pseudo-random inputs (review RC-2).
 * Built with -march=armv8-a+aes so RECOMP_ARM_AES=1 selects AESE/AESD/AESMC/AESIMC/PMULL for X_aes* and
 * X_pclmulqdq while the X_*_p portable versions are compiled alongside. Prints the number of mismatches. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_rt.h"
#include "recomp_crypto.h"
#if !RECOMP_ARM_AES
#error "build with the arm64 crypto extension (-march=armv8-a+aes)"
#endif
static uint64_t s = 0x243f6a8885a308d3ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static RV rv(void) { RVu u; u.u64[0] = rnd(); u.u64[1] = rnd(); return V(u); }
static int same(RV a, RV b) { return memcmp(&a, &b, 16) == 0; }
int main(int argc, char** argv) {
    long n = argc > 1 ? atol(argv[1]) : 200000, bad = 0;
    for (long i = 0; i < n; ++i) {
        RV a = rv(), k = rv();
        if (i < 4) { memset(&a, i & 1 ? 0xff : 0, 16); memset(&k, i & 2 ? 0xff : 0, 16); }
        bad += !same(X_aesenc(a, k), X_aesenc_p(a, k));
        bad += !same(X_aesenclast(a, k), X_aesenclast_p(a, k));
        bad += !same(X_aesdec(a, k), X_aesdec_p(a, k));
        bad += !same(X_aesdeclast(a, k), X_aesdeclast_p(a, k));
        bad += !same(X_aesimc(a), X_aesimc_p(a));
        static const int imms[] = {0x00, 0x01, 0x10, 0x11, 0xee, 0xff};
        for (int j = 0; j < 6; ++j) bad += !same(X_pclmulqdq(a, k, imms[j]), X_pclmulqdq_p(a, k, imms[j]));
    }
    printf("%ld\n", bad);
    return bad != 0;
}
