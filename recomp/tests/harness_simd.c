/* SIMD / string / BMI differential harness (registers + ymm + memory + MXCSR + flags).
 * ORACLE: x86-64, calls simd_N directly (qemu-x86_64 -cpu max).
 * NATIVE: arm64, calls the recompiled simd_N through recomp_guest_call.
 * Every snippet runs on kStates random states (edge-heavy FP/int lane values) for each MXCSR
 * mode listed in its metadata. Only state that changed is printed, so output stays small. */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "simd_meta.h"

typedef struct State {
    uint64_t r[16];                                   /* 0   */
    uint8_t ymm[16][32];                              /* 128 */
    uint8_t mem[256];                                 /* 640 */
    uint32_t mxcsr_in, mxcsr_out, mxcsr_def, pad0;    /* 896 */
    uint8_t flags[5];                                 /* 912: cf pf zf sf of */
    uint8_t pad[11];
} __attribute__((aligned(32))) State;
_Static_assert(sizeof(State) == 928, "layout");

#ifdef NATIVE
#include "recomp_rt.h"
static RecompCtx g_ctx;
static uint8_t g_stack[1 << 16] __attribute__((aligned(16)));
static uint64_t snip_addr(int i) {
    char name[32];
    snprintf(name, sizeof name, "simd_%d", i);
    for (uint64_t k = 0; k < recomp_table_count; ++k)
        if (strcmp(recomp_table[k].name, name) == 0) return recomp_table[k].guest + recomp_load_bias;
    fprintf(stderr, "harness: %s missing from recomp_table\n", name);
    exit(3);
}
static void run(int i, State* s) {
    recomp_ctx_init(&g_ctx);
    for (int k = 0; k < 16; ++k) g_ctx.r[k] = 0xbad0000000000000ull | (uint64_t)k;
    for (int k = 0; k < 16; ++k) memset(g_ctx.ymm[k], 0xa5, 32);
    g_ctx.r[4] = (uint64_t)(uintptr_t)(g_stack + sizeof g_stack - 64);
    uint64_t arg = (uint64_t)(uintptr_t)s;
    recomp_guest_call(&g_ctx, snip_addr(i), 1, &arg);
}
#else
static void run(int i, State* s) { simd_fn[i](s); }
#endif

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static const uint32_t f32_edge[] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x3f000000, 0x3fc00000, 0x40200000, 0xc0200000, 0x40400000,
    0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fc12345, 0x7f800001, 0xff812345, 0x7fbfffff,
    0x00000001, 0x807fffff, 0x00400000, 0x00800000, 0x80800000, 0x7f7fffff, 0xff7fffff,
    0x4f000000, 0xcf000000, 0x4effffff, 0xcf000001, 0x4f800000, 0x5f000000, 0xdf000000, 0x5effffff,
    0x477fe000, 0x477ff000, 0x38800000, 0x33800000, 0x33000001, 0x387fc000, 0x3f7fffff, 0x3f800001,
    0x20000400, 0x1ffff800, 0x20000001, 0x1fffffff, 0x1f800000, 0x20000000, 0x5e800000, 0x00ffffff, 0x3eaaaaab,
};
static const uint64_t f64_edge[] = {
    0, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x3fe0000000000000ull, 0x3ff8000000000000ull,
    0x4004000000000000ull, 0xc004000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
    0xfff8000000000000ull, 0x7ff8000000012345ull, 0x7ff0000000000001ull, 0xfff0000000054321ull, 0x0000000000000001ull,
    0x800fffffffffffffull, 0x0010000000000000ull, 0x7fefffffffffffffull, 0x41e0000000000000ull, 0xc1e0000000000000ull,
    0x41dfffffffffffffull, 0x41dfffffffe00000ull, 0xc1e0000000200000ull, 0x43e0000000000000ull, 0xc3e0000000000000ull,
    0x43dfffffffffffffull, 0x47efffffe0000000ull, 0x47efffff00000000ull, 0x3810000000000000ull, 0x380fffffe0000000ull,
    0x36a0000000000000ull, 0x2000000000000001ull, 0x1fffffffffffffffull, 0x3fefffffffffffffull, 0x3ff0000000000001ull,
    0x41e0000000100000ull, 0x3fd5555555555555ull,
};
static const uint32_t i32_edge[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000u, 0xffffffffu,
                                    0x80008000u, 0x7fff7fffu, 0x00ff00ffu, 0x80808080u, 0x01010101u, 0x10, 0x20, 0x41};

static int is_nan32(uint32_t v) { return (v & 0x7f800000u) == 0x7f800000u && (v & 0x7fffff); }
static int is_nan64(uint64_t v) { return (v & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (v & 0xfffffffffffffull); }

/* Fill n bytes with lane values of a randomly chosen flavour; allow_nan=0 keeps NaNs out. */
static void fill(uint8_t* p, int n, int allow_nan) {
    int flavour = (int)(next() % 6);
    for (int off = 0; off < n;) {
        uint64_t k = next();
        if (flavour <= 1) {        /* f32 */
            uint32_t v;
            if (k & 1) v = f32_edge[(k >> 8) % (sizeof f32_edge / 4)];
            else if (k & 2) { float f = (float)((int64_t)(next() % 2000001) - 1000000) / 997.0f; memcpy(&v, &f, 4); }
            else v = (uint32_t)next();
            if (!allow_nan && is_nan32(v)) v = 0x3f800000;
            memcpy(p + off, &v, 4); off += 4;
        } else if (flavour <= 3) { /* f64 */
            uint64_t v;
            if (k & 1) v = f64_edge[(k >> 8) % (sizeof f64_edge / 8)];
            else if (k & 2) { double f = (double)((int64_t)(next() % 2000001) - 1000000) / 997.0; memcpy(&v, &f, 8); }
            else v = next();
            if (!allow_nan && is_nan64(v)) v = 0x3ff0000000000000ull;
            if (off + 8 > n) { memcpy(p + off, &v, (size_t)(n - off)); off = n; }
            else { memcpy(p + off, &v, 8); off += 8; }
        } else if (flavour == 4) { /* int edges / small values */
            uint32_t v = (k & 1) ? i32_edge[(k >> 8) % (sizeof i32_edge / 4)] : (uint32_t)(next() & 0x8000001f);
            memcpy(p + off, &v, 4); off += 4;
        } else {                   /* raw bits (byte-level structure for pshufb, pcmpstr, ...) */
            uint8_t b = (uint8_t)next();
            if ((k & 7) == 0) b = 0;
            if (!allow_nan && b == 0x7f) b = 0x3f;  /* keep NaN-shaped words rare-ish but present */
            p[off++] = b;
        }
    }
    if (!allow_nan) /* no NaN at either FP width (an f64 NaN's high half is an f32 NaN too) */
        for (int off = 0; off + 4 <= n; off += 4) {
            uint32_t v; memcpy(&v, p + off, 4);
            if (is_nan32(v)) { v &= 0xffbfffffu; v ^= 0x00800000u; memcpy(p + off, &v, 4); }
            if ((off & 4) && off >= 4) { uint64_t d; memcpy(&d, p + off - 4, 8); if (is_nan64(d)) { d ^= 0x0010000000000000ull; memcpy(p + off - 4, &d, 8); } }
        }
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;
#ifdef NATIVE
    extern void map_guest_image(const char*);
    if (argc < 2) { fprintf(stderr, "usage: %s <simd.elf>\n", argv[0]); return 2; }
    map_guest_image(argv[1]);
#endif
    static const uint32_t modes_fp[] = {0x1f80, 0x3f80, 0x5f80, 0x7f80, 0x9f80, 0x1fc0, 0x9fc0, 0xff80};
    static State s, in;
    for (int i = 0; i < NSIMD; ++i) {
        const int nmodes = simd_meta[i].fp ? 8 : 1;
        for (int mode = 0; mode < nmodes; ++mode)
            for (int k = 0; k < simd_meta[i].states; ++k) {
                memset(&s, 0, sizeof s);
                for (int r = 0; r < 16; ++r) {
                    uint64_t v = next();
                    if ((v & 3) == 0) v = (uint64_t)(int64_t)(int32_t)i32_edge[(v >> 8) % (sizeof i32_edge / 4)];
                    s.r[r] = v;
                }
                for (int r = 0; r < 16; ++r) fill(s.ymm[r], 32, (simd_meta[i].nanmask >> r) & 1);
                fill(s.mem, 256, (simd_meta[i].nanmask >> 16) & 1);
                s.mxcsr_in = simd_meta[i].fp ? modes_fp[mode] : 0x1f80;
                s.mxcsr_def = 0x1f80;
                in = s;
                run(i, &s);
                printf("%d.%d.%d", i, mode, k);
                for (int r = 0; r < 16; ++r)
                    if (r != 4 && r != 15 && s.r[r] != in.r[r]) printf(" r%d=%" PRIx64, r, s.r[r]);
                const int all = strstr(simd_desc[i], "APPROX") != NULL;  /* tolerance compare needs every lane */
                for (int r = 0; r < 16; ++r)
                    if (all || memcmp(s.ymm[r], in.ymm[r], 32)) {
                        printf(" y%d=", r);
                        for (int b = 31; b >= 0; --b) printf("%02x", s.ymm[r][b]);
                    }
                for (int b = 0; b < 256; b += 8)
                    if (memcmp(s.mem + b, in.mem + b, 8)) { uint64_t v; memcpy(&v, s.mem + b, 8); printf(" m%d=%016" PRIx64, b, v); }
                printf(" mx=%x f:%u%u%u%u%u  # %s\n", s.mxcsr_out & ~0x3fu, s.flags[0], s.flags[1], s.flags[2], s.flags[3], s.flags[4], simd_desc[i]);
            }
    }
    return 0;
}
