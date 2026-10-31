/* backend_selftest.c — HARNESS SELF-TEST FIXTURE (not part of the recompiler).
 *
 * Purpose: prove, on the arm64 host itself, that the portable driver, the
 * ABI v1 file formats, the fixed arena mapping and tools/dt_compare.py work
 * end-to-end for a non-x86 backend, and that the comparator catches a
 * semantic bug. It understands exactly one instruction shape - the 64-bit
 * register-register ALU forms REX.W {01,29,31,21,09} /r (mod=11) used by the
 * corpus tests alu.{add,sub,xor,and,or}.rr64.* and .same64.* - and computes
 * their results and flags in C. Any other test returns a backend error,
 * which the comparator counts as a failure. It is never used to execute
 * game code. Build/run: `make -C fixtures run`.
 *
 * DT_SELFTEST_BUG=1 deliberately computes OF wrong for ADD so the negative
 * check can confirm the comparator reports it.
 */
#include "../abi/difftest_abi.h"
#include <stdlib.h>
#include <string.h>

const char *dt_backend_name(void) { return "selftest-fixture"; }

static int bug;

int dt_backend_init(uint8_t *arena, uint64_t arena_size) {
    (void)arena; (void)arena_size;
    bug = getenv("DT_SELFTEST_BUG") != NULL;
    return 0;
}

static int parity8(uint64_t v) { return !__builtin_parity((unsigned)(v & 0xFF)); }

int dt_backend_run(const dt_test *t, dt_state *st, uint8_t *arena) {
    (void)arena;
    const uint8_t *c = t->code;
    if (t->code_len != 3 || (c[0] & 0xF8) != 0x48 || (c[2] >> 6) != 3) return 1;
    unsigned rm = (c[2] & 7) | ((c[0] & 1) << 3);
    unsigned reg = ((c[2] >> 3) & 7) | ((c[0] & 4) << 1);
    uint64_t a = st->gpr[rm], b = st->gpr[reg], r;
    uint64_t f = st->rflags & ~(uint64_t)DT_STATUS_FLAGS;
    switch (c[1]) {
    case 0x01: /* add */
        r = a + b;
        if (r < a) f |= DT_CF;
        if (((a ^ r) & (b ^ r)) >> 63) f |= DT_OF;
        if (bug && (r >> 63)) f ^= DT_OF;
        if ((a ^ b ^ r) & 0x10) f |= DT_AF;
        break;
    case 0x29: /* sub */
        r = a - b;
        if (a < b) f |= DT_CF;
        if (((a ^ b) & (a ^ r)) >> 63) f |= DT_OF;
        if ((a ^ b ^ r) & 0x10) f |= DT_AF;
        break;
    case 0x31: r = a ^ b; break;
    case 0x21: r = a & b; break;
    case 0x09: r = a | b; break;
    default: return 1;
    }
    if (r == 0) f |= DT_ZF;
    if (r >> 63) f |= DT_SF;
    if (parity8(r)) f |= DT_PF;
    st->gpr[rm] = r;
    st->rflags = f;
    st->exception = DT_EXC_NONE;
    st->valid = DT_VALID_ALL;   /* SIMD/x87 untouched by these instructions */
    return 0;
}
