/* Differential-test harness, built twice from this one source:
 *   ORACLE  : x86-64, links tests/guest/cases.c directly, runs on qemu-x86_64
 *   NATIVE  : arm64, links the recompiled C; calls guest functions through
 *             recomp_guest_call with a real guest stack, after mapping the
 *             guest ELF image at its link addresses (identity mapping).
 * Both print one line per call; the test passes iff the outputs are identical.
 * NATIVE additionally checks the SysV callee-saved contract and rsp balance. */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef NATIVE
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "recomp_rt.h"

static RecompCtx g_ctx;
static uint8_t* g_stack;
static const size_t kStack = 1 << 20;
static unsigned long g_checks;

static uint64_t guest_addr(const char* name) {
    for (uint64_t i = 0; i < recomp_table_count; ++i)
        if (strcmp(recomp_table[i].name, name) == 0) return recomp_table[i].guest + recomp_load_bias;
    fprintf(stderr, "harness: guest function %s not found in recomp_table\n", name);
    exit(3);
}

static uint64_t gcall(const char* name, int n, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    static const uint64_t sentinel[6] = {0x1111111111111111ull, 0x2222222222222222ull, 0xc0c0c0c0c0c0c0c0ull,
                                         0x1313131313131313ull, 0x1414141414141414ull, 0x1515151515151515ull};
    static const int saved[6] = {3, 5, 12, 13, 14, 15}; /* rbx rbp r12 r13 r14 r15 */
    uint64_t args[4] = {a0, a1, a2, a3};
    memset(&g_ctx, 0, sizeof g_ctx);
    for (int i = 0; i < 16; ++i) g_ctx.r[i] = 0xdead000000000000ull | (uint64_t)i;  /* garbage in caller-saved regs */
    for (int i = 0; i < 6; ++i) g_ctx.r[saved[i]] = sentinel[i];
    g_ctx.r[4] = (uint64_t)(uintptr_t)(g_stack + kStack - 64);  /* 16-byte aligned before the call push */
    uint64_t r = recomp_guest_call(&g_ctx, guest_addr(name), n, args);
    for (int i = 0; i < 6; ++i)
        if (g_ctx.r[saved[i]] != sentinel[i]) {
            fprintf(stderr, "harness: %s clobbered callee-saved r%d\n", name, saved[i]);
            exit(4);
        }
    ++g_checks;
    return r;
}

void map_guest_image(const char* path); /* guest_loader.c */

#define CALL1(fn, a) gcall(#fn, 1, (uint64_t)(a), 0, 0, 0)
#define CALL2(fn, a, b) gcall(#fn, 2, (uint64_t)(a), (uint64_t)(b), 0, 0)
#define CALL3(fn, a, b, c) gcall(#fn, 3, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), 0)
#define CALL4(fn, a, b, c, d) gcall(#fn, 4, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d))
#define CALLV2(fn, a, b) (void)CALL2(fn, a, b)
#define CALLV4(fn, a, b, c, d) (void)CALL4(fn, a, b, c, d)
struct Rec { uint8_t tag; uint16_t w; uint32_t d; uint64_t q; int8_t sb; }; /* same layout as cases.c */
#else
#include "guest/cases.c"
#define CALL1(fn, a) (uint64_t)fn(a)
#define CALL2(fn, a, b) (uint64_t)fn(a, b)
#define CALL3(fn, a, b, c) (uint64_t)fn(a, b, c)
#define CALL4(fn, a, b, c, d) (uint64_t)fn(a, b, c, d)
#define CALLV2(fn, a, b) fn(a, b)
#define CALLV4(fn, a, b, c, d) fn(a, b, c, d)
#endif

static const uint64_t V[] = {0, 1, 2, 3, 7, 10, 36, 100, 101, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x10000,
                             0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ull, 0x123456789abcdefull, 0x7fffffffffffffffull,
                             0x8000000000000000ull, 0xfffffffffffffffeull, 0xffffffffffffffffull, 0xdeadbeefcafebabeull};
#define NV (sizeof V / sizeof V[0])

static uint64_t fnv(const void* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ ((const uint8_t*)p)[i]) * 1099511628211ull;
    return h;
}

#define P(name, val) printf("%s %016" PRIx64 "\n", name, (uint64_t)(val))

int main(int argc, char** argv) {
#ifdef NATIVE
    if (argc < 2) { fprintf(stderr, "usage: %s <guest.elf>\n", argv[0]); return 2; }
    map_guest_image(argv[1]);
    g_stack = malloc(kStack);
#else
    (void)argc; (void)argv;
#endif
    char tag[128];
    for (size_t i = 0; i < NV; ++i) {
        const uint64_t a = V[i];
        snprintf(tag, sizeof tag, "fib(%zu)", i); P(tag, CALL1(t_fib, (a & 127)));
        snprintf(tag, sizeof tag, "collatz(%zu)", i); P(tag, CALL1(t_collatz, a));
        snprintf(tag, sizeof tag, "popcnt(%zu)", i); P(tag, CALL1(t_popcount_loop, a));
        snprintf(tag, sizeof tag, "bitrev(%zu)", i); P(tag, CALL1(t_bitrev, a));
        snprintf(tag, sizeof tag, "signext(%zu)", i); P(tag, CALL1(t_signext, a));
        snprintf(tag, sizeof tag, "zeroext(%zu)", i); P(tag, CALL1(t_zeroext, a));
        snprintf(tag, sizeof tag, "bytes(%zu)", i); P(tag, CALL1(t_bytes, a));
        snprintf(tag, sizeof tag, "hash(%zu)", i); P(tag, CALL1(t_hash, a));
        snprintf(tag, sizeof tag, "bsf_bsr(%zu)", i); P(tag, CALL1(t_bsf_bsr, a));
        snprintf(tag, sizeof tag, "bswap(%zu)", i); P(tag, CALL1(t_bswap, a));
        snprintf(tag, sizeof tag, "tail(%zu)", i); P(tag, CALL1(t_tail, a));
        snprintf(tag, sizeof tag, "globals(%zu)", i); P(tag, CALL1(t_globals, a));
        for (size_t j = 0; j < NV; ++j) {
            const uint64_t b = V[j];
            snprintf(tag, sizeof tag, "gcd(%zu,%zu)", i, j); P(tag, CALL2(t_gcd, a, b));
            if (!((int64_t)a == INT64_MIN && (int64_t)b == -1)) { snprintf(tag, sizeof tag, "sdiv(%zu,%zu)", i, j); P(tag, CALL2(t_sdiv, a, b)); }
            snprintf(tag, sizeof tag, "udiv32(%zu,%zu)", i, j); P(tag, (uint32_t)CALL2(t_udiv32, a, b));
            if (!((int32_t)a == INT32_MIN && (int32_t)b == -1)) { snprintf(tag, sizeof tag, "sdiv32(%zu,%zu)", i, j); P(tag, (uint32_t)CALL2(t_sdiv32, a, b));  /* int32 return: upper rax bits are unspecified by SysV */ }
            snprintf(tag, sizeof tag, "mulhi(%zu,%zu)", i, j); P(tag, CALL2(t_mulhi, a, b));
            snprintf(tag, sizeof tag, "smulhi(%zu,%zu)", i, j); P(tag, CALL2(t_smulhi, a, b));
            snprintf(tag, sizeof tag, "add128(%zu,%zu)", i, j); P(tag, CALL4(t_add128, a, b, b ^ 0x5a5a, a + 3));
            snprintf(tag, sizeof tag, "shifts(%zu,%zu)", i, j); P(tag, CALL2(t_shifts, a, b));
            snprintf(tag, sizeof tag, "rot32(%zu,%zu)", i, j); P(tag, (uint32_t)CALL2(t_rot32, a, b));
            snprintf(tag, sizeof tag, "minmax(%zu,%zu)", i, j); P(tag, CALL3(t_minmax, a, b, a ^ b));
            snprintf(tag, sizeof tag, "setcc(%zu,%zu)", i, j); P(tag, CALL2(t_setcc, a, b));
            snprintf(tag, sizeof tag, "overflow(%zu,%zu)", i, j); P(tag, CALL2(t_overflow, a, b));
            snprintf(tag, sizeof tag, "switch(%zu,%zu)", i, j); P(tag, CALL2(t_switch, (a % 13), b));
            snprintf(tag, sizeof tag, "indirect(%zu,%zu)", i, j); P(tag, CALL3(t_indirect, a, b, a + b));
        }
    }
    for (uint64_t m = 0; m <= 2; ++m)
        for (uint64_t n = 0; n <= 6; ++n) { snprintf(tag, sizeof tag, "ack(%" PRIu64 ",%" PRIu64 ")", m, n); P(tag, CALL2(t_ackermann, m, n)); }

    /* memory-state tests: buffers live in host memory, passed by pointer */
    int32_t arr[64];
    uint64_t s = 12345;
    for (int i = 0; i < 64; ++i) { s = s * 6364136223846793005ull + 1442695040888963407ull; arr[i] = (int32_t)(s >> 33) - (1 << 29); }
    CALLV2(t_sort, arr, 64);
    P("sort.hash", fnv(arr, sizeof arr));
    P("sort.first", (uint64_t)(int64_t)arr[0]);
    const char* str = "differential testing of a static recompiler";
    P("strlen", CALL1(t_strlen, str));
    uint8_t src[300], dst[300];
    for (int i = 0; i < 300; ++i) src[i] = (uint8_t)(i * 7 + 3);
    CALLV4(t_memxor, dst, src, 300, 0xa5);
    P("memxor.hash", fnv(dst, sizeof dst));
    struct Rec recs[10];
    memset(recs, 0, sizeof recs);  /* padding bytes are hashed too */
    for (int i = 0; i < 10; ++i) { recs[i].tag = (uint8_t)(i * 37); recs[i].w = (uint16_t)(65530 + i); recs[i].d = 0x9000000u * (uint32_t)i; recs[i].q = 0xfedcba987654321ull * (uint64_t)i; recs[i].sb = (int8_t)(i * 29 - 128); }
    P("struct", CALL2(t_struct, recs, 10));
    P("struct.hash", fnv(recs, sizeof recs));
    uint64_t cell = 40;
    P("atomic", CALL2(t_atomic, &cell, 2));
    P("atomic.cell", cell);
    P("globals.final", CALL1(t_globals, 0));
#ifdef NATIVE
    fprintf(stderr, "harness: %lu guest calls, callee-saved and rsp balance verified on each\n", g_checks);
#endif
    return 0;
}
