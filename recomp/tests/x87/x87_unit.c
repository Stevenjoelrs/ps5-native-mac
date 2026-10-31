/* x87_unit: drive the soft-x87 runtime directly (no lifter) for reference-model comparisons.
 * stdin lines:  <op> <fcw hex> <st0 m hex> <st0 se hex> [<st1 m hex> <st1 se hex>]
 * stdout lines: <fsw hex> <ftw hex> <st0 m> <st0 se> <st1 m> <st1 se>
 * The operand(s) are pushed (st1 first) on an empty stack; ops: f2xm1 fyl2x fyl2xp1 fpatan fsin fcos
 * fsincos fptan fsqrt frndint fscale fxtract fprem fprem1 add sub mul div. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "recomp_x87.h"

static void st(const RecompCtx* c, int i, uint64_t* m, uint16_t* se) {
    memcpy(m, c->st[i], 8);
    memcpy(se, c->st[i] + 8, 2);
}
int main(void) {
    char line[512], op[32];
    while (fgets(line, sizeof line, stdin)) {
        unsigned fcw, se0 = 0, se1 = 0;
        uint64_t m0 = 0, m1 = 0;
        const int n = sscanf(line, "%31s %x %" SCNx64 " %x %" SCNx64 " %x", op, &fcw, &m0, &se0, &m1, &se1);
        if (n < 4) continue;
        RecompCtx c;
        recomp_ctx_init(&c);
        if (n >= 6) x87_fld_f80(&c, m1, (uint16_t)se1);
        x87_fld_f80(&c, m0, (uint16_t)se0);
        c.fcw = (uint16_t)fcw;
        c.fsw &= 0x3800; /* keep TOP only */
        if (!strcmp(op, "f2xm1")) x87_f2xm1(&c);
        else if (!strcmp(op, "fyl2x")) x87_fyl2x(&c);
        else if (!strcmp(op, "fyl2xp1")) x87_fyl2xp1(&c);
        else if (!strcmp(op, "fpatan")) x87_fpatan(&c);
        else if (!strcmp(op, "fsin")) x87_fsin(&c);
        else if (!strcmp(op, "fcos")) x87_fcos(&c);
        else if (!strcmp(op, "fsincos")) x87_fsincos(&c);
        else if (!strcmp(op, "fptan")) x87_fptan(&c);
        else if (!strcmp(op, "fsqrt")) x87_fsqrt(&c);
        else if (!strcmp(op, "frndint")) x87_frndint(&c);
        else if (!strcmp(op, "fscale")) x87_fscale(&c);
        else if (!strcmp(op, "fxtract")) x87_fxtract(&c);
        else if (!strcmp(op, "fprem")) x87_fprem(&c, 0);
        else if (!strcmp(op, "fprem1")) x87_fprem(&c, 1);
        else if (!strcmp(op, "add")) x87_arith(&c, X87_ADD, 0, 1, 0);
        else if (!strcmp(op, "sub")) x87_arith(&c, X87_SUB, 0, 1, 0);
        else if (!strcmp(op, "mul")) x87_arith(&c, X87_MUL, 0, 1, 0);
        else if (!strcmp(op, "div")) x87_arith(&c, X87_DIV, 0, 1, 0);
        else { printf("? %s\n", op); continue; }
        uint64_t a, b;
        uint16_t sa, sb;
        st(&c, 0, &a, &sa);
        st(&c, 1, &b, &sb);
        printf("%04x %02x %016" PRIx64 " %04x %016" PRIx64 " %04x\n", c.fsw, c.ftw, a, sa, b, sb);
    }
    return 0;
}
