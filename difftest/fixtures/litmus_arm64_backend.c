/* litmus_arm64_backend.c — HARNESS SELF-TEST FIXTURE (not part of the recompiler).
 *
 * Hand-written arm64 versions of the litmus thread bodies for MP and
 * SB+mfences, used to show that dt_litmus + check_litmus.py detect a missing
 * memory barrier in arm64 code:
 *   DT_NAIVE unset : TSO-correct mapping  (MP: str; stlr / ldar; ldr.
 *                                          SB+mfences: str; dmb ish; ldr)
 *   DT_NAIVE=1     : plain str/ldr without barriers, i.e. what a recompiler
 *                    that ignores x86 ordering would emit. On a weakly
 *                    ordered arm64 core this is expected to produce
 *                    TSO-forbidden outcomes (timing dependent).
 * Other litmus tests return a backend error.
 */
#include "../abi/difftest_abi.h"
#include <stdlib.h>
#include <string.h>

#if !defined(__aarch64__)
#error "arm64 only"
#endif

static int naive;
const char *dt_backend_name(void) { return naive ? "arm64-fixture-naive" : "arm64-fixture-tso"; }
int dt_backend_init(uint8_t *arena, uint64_t arena_size) {
    (void)arena; (void)arena_size;
    naive = getenv("DT_NAIVE") != NULL;
    return 0;
}

int dt_backend_run(const dt_test *t, dt_state *st, uint8_t *arena) {
    volatile uint32_t *x = (volatile uint32_t *)(arena + 0x2100);
    volatile uint32_t *y = (volatile uint32_t *)(arena + 0x2140);
    uint32_t r0 = 0, r1 = 0, one = 1;
    if (!strcmp(t->id, "litmus.MP.t0.0000")) {
        if (naive) __asm__ volatile("str %w0, [%1]\n\tstr %w0, [%2]" :: "r"(one), "r"(x), "r"(y) : "memory");
        else       __asm__ volatile("str %w0, [%1]\n\tstlr %w0, [%2]" :: "r"(one), "r"(x), "r"(y) : "memory");
    } else if (!strcmp(t->id, "litmus.MP.t1.0000")) {
        if (naive) __asm__ volatile("ldr %w0, [%2]\n\tldr %w1, [%3]" : "=&r"(r0), "=&r"(r1) : "r"(y), "r"(x) : "memory");
        else       __asm__ volatile("ldar %w0, [%2]\n\tldr %w1, [%3]" : "=&r"(r0), "=&r"(r1) : "r"(y), "r"(x) : "memory");
        st->gpr[DT_RAX] = r0;
        st->gpr[DT_RBX] = r1;
    } else if (!strncmp(t->id, "litmus.SB_mfences.t", 19)) {
        int me = t->id[19] - '0';
        volatile uint32_t *mine = me ? y : x, *other = me ? x : y;
        if (naive) __asm__ volatile("str %w1, [%2]\n\tldr %w0, [%3]" : "=&r"(r0) : "r"(one), "r"(mine), "r"(other) : "memory");
        else       __asm__ volatile("str %w1, [%2]\n\tdmb ish\n\tldr %w0, [%3]" : "=&r"(r0) : "r"(one), "r"(mine), "r"(other) : "memory");
        st->gpr[DT_RAX] = r0;
    } else {
        return 1;
    }
    st->valid = DT_VALID_ALL;
    return 0;
}
