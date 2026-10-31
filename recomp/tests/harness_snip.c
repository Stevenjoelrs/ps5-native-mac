/* Instruction-level differential harness (register + flags + memory state).
 * ORACLE: x86-64, calls snip_N directly (qemu-x86_64 -cpu max).
 * NATIVE: arm64, calls the recompiled snip_N through recomp_guest_call. */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snippets_meta.h"

typedef struct State {
    uint64_t r[16];
    uint64_t mem[2];
    uint8_t flags[5]; /* cf pf zf sf of — only defined flags are written */
    uint8_t pad[3];
} State;

#ifdef NATIVE
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "recomp_rt.h"
static RecompCtx g_ctx;
static uint8_t g_stack[1 << 16] __attribute__((aligned(16)));
static uint64_t snip_addr(int i) {
    char name[32];
    snprintf(name, sizeof name, "snip_%d", i);
    for (uint64_t k = 0; k < recomp_table_count; ++k)
        if (strcmp(recomp_table[k].name, name) == 0) return recomp_table[k].guest + recomp_load_bias;
    fprintf(stderr, "harness: %s missing from recomp_table\n", name);
    exit(3);
}
static void run(int i, State* s) {
    memset(&g_ctx, 0, sizeof g_ctx);
    for (int k = 0; k < 16; ++k) g_ctx.r[k] = 0xbad0000000000000ull | (uint64_t)k;
    g_ctx.r[4] = (uint64_t)(uintptr_t)(g_stack + sizeof g_stack - 64);
    uint64_t arg = (uint64_t)(uintptr_t)s;
    recomp_guest_call(&g_ctx, snip_addr(i), 1, &arg);
}
#else
static void run(int i, State* s) { snip_fn[i](s); }
#endif

static uint64_t rng = 0x243f6a8885a308d3ull;
static uint64_t next(void) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return rng;
}
static uint64_t pick(void) {
    static const uint64_t edge[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000ull, 0xffffffffull,
                                    0x7fffffffffffffffull, 0x8000000000000000ull, 0xffffffffffffffffull, 0xfffffffffffffffeull};
    uint64_t k = next();
    if ((k & 3) == 0) return edge[(k >> 8) % (sizeof edge / sizeof edge[0])];
    if ((k & 3) == 1) return next() & 0xff;
    return next();
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;
#ifdef NATIVE
    extern void map_guest_image(const char*);
    if (argc < 2) { fprintf(stderr, "usage: %s <snippets.elf>\n", argv[0]); return 2; }
    map_guest_image(argv[1]);
#endif
    const int kStates = 12;
    for (int i = 0; i < NSNIP; ++i) {
        for (int k = 0; k < kStates; ++k) {
            State s;
            memset(&s, 0, sizeof s);
            for (int r = 0; r < 16; ++r) s.r[r] = pick();
            s.mem[0] = pick();
            s.mem[1] = pick();
            State in = s;
            (void)in;
            run(i, &s);
            printf("%d.%d", i, k);
            for (int r = 0; r < 16; ++r)
                if (r != 4 && r != 7) printf(" %" PRIx64, s.r[r]);
            printf(" m:%" PRIx64 ",%" PRIx64 " f:%u%u%u%u%u  # %s\n", s.mem[0], s.mem[1], s.flags[0], s.flags[1], s.flags[2], s.flags[3], s.flags[4],
                   snip_desc[i]);
        }
    }
    return 0;
}
