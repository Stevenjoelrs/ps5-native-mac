/* recomp_x87.c — x87 FPU semantics for recompiled code (item RC-X87). See recomp_x87.h. */
#include "recomp_x87.h"

#include <string.h>

#include "x87_soft.inc"

/* ---- register file ----------------------------------------------------------------------- */
static int top_of(const RecompCtx* c) { return (c->fsw >> 11) & 7; }
static int phys(const RecompCtx* c, int i) { return (top_of(c) + i) & 7; }
static int valid(const RecompCtx* c, int i) { return (c->ftw >> phys(c, i)) & 1; }
static X80 rd(const RecompCtx* c, int i) {
    X80 r;
    memcpy(&r.m, c->st[i & 7], 8);
    memcpy(&r.se, c->st[i & 7] + 8, 2);
    return r;
}
static void wr(RecompCtx* c, int i, X80 v) {
    i &= 7;
    memcpy(c->st[i], &v.m, 8);
    memcpy(c->st[i] + 8, &v.se, 2);
    memset(c->st[i] + 10, 0, 6);
    c->ftw |= (uint8_t)(1u << phys(c, i));
}
/* Change TOP keeping the physical registers: st[] is ST(i)-ordered, so rotate it. */
static void set_top(RecompCtx* c, int t) {
    t &= 7;
    const int d = (t - top_of(c)) & 7; /* new ST(i) = old ST(i + d) */
    if (d) {
        uint8_t tmp[8][16];
        memcpy(tmp, c->st, sizeof tmp);
        for (int i = 0; i < 8; ++i) memcpy(c->st[i], tmp[(i + d) & 7], 16);
    }
    c->fsw = (uint16_t)((c->fsw & ~0x3800u) | ((unsigned)t << 11));
}
static void pop(RecompCtx* c) {
    c->ftw &= (uint8_t)~(1u << phys(c, 0));
    set_top(c, top_of(c) + 1);
}

/* Deliver the instruction's status: sticky exception flags, C1, and ES/B when any raised flag is
 * unmasked (SF rides on IE). */
static void commit(RecompCtx* c, const Env* v) {
    uint16_t f = (uint16_t)(c->fsw | (v->fl & 0x7Fu));
    f = (uint16_t)((f & ~X87_C1) | (v->c1 ? X87_C1 : 0));
    if (v->fl & ~c->fcw & 0x3Fu) f |= X87_ES | X87_B;
    c->fsw = f;
}
static void set_cc(RecompCtx* c, unsigned cc) { /* C0 C1 C2 C3 */
    c->fsw = (uint16_t)((c->fsw & ~(X87_C0 | X87_C1 | X87_C2 | X87_C3)) | cc);
}

/* Stack underflow (reading an empty register): IE|SF, C1 = 0. Returns 1 when masked (the caller
 * delivers the indefinite), 0 when unmasked (nothing changes). */
static int underflow(Env* v) {
    v->fl |= X87_IE | X87_SF;
    v->c1 = 0;
    return !unmasked(v, X87_IE);
}
/* Push x, detecting stack overflow (R[TOP-1] valid: IE|SF, C1 = 1, masked: push the indefinite). */
static void push(RecompCtx* c, Env* v, X80 x) {
    if ((c->ftw >> ((top_of(c) + 7) & 7)) & 1) {
        v->fl |= X87_IE | X87_SF;
        v->c1 = 1;
        if (unmasked(v, X87_IE)) return;
        x = X_INDEF;
    }
    set_top(c, top_of(c) + 7);
    wr(c, 0, x);
}
static int room(const RecompCtx* c) { return !((c->ftw >> ((top_of(c) + 7) & 7)) & 1); }

/* ---- loads -------------------------------------------------------------------------------- */
void x87_fld_st(RecompCtx* c, int i) {
    Env v = env_of(c);
    X80 x;
    if (!valid(c, i)) {
        if (!underflow(&v)) { commit(c, &v); return; }
        x = X_INDEF;
    } else {
        x = rd(c, i);
    }
    push(c, &v, x);
    commit(c, &v);
}
static void fld_ieee(RecompCtx* c, uint64_t bits, int mbits, int ebits) {
    Env v = env_of(c);
    int den;
    X80 x = from_ieee(bits, mbits, ebits, &den);
    if (xkind(x) == K_SNAN) { v.fl |= X87_IE; x = xquiet(x); }
    if (den) v.fl |= X87_DE;
    if (unmasked(&v, v.fl)) { commit(c, &v); return; }
    push(c, &v, x);
    commit(c, &v);
}
void x87_fld_f32(RecompCtx* c, uint32_t b) { fld_ieee(c, b, 23, 8); }
void x87_fld_f64(RecompCtx* c, uint64_t b) { fld_ieee(c, b, 52, 11); }
void x87_fld_f80(RecompCtx* c, uint64_t m, uint16_t se) {
    Env v = env_of(c);
    push(c, &v, mk(se >> 15, se & 0x7FFF, m));
    commit(c, &v);
}
void x87_fild(RecompCtx* c, int64_t iv) {
    Env v = env_of(c);
    push(c, &v, from_int(iv));
    commit(c, &v);
}
/* FBLD: 18 packed-BCD digits, sign in bit 79. Invalid digit encodings give an undefined result;
 * they are converted digit-wise (each nibble weighted by its decimal position). */
void x87_fbld(RecompCtx* c, uint64_t lo, uint16_t hi) {
    Env v = env_of(c);
    uint64_t n = 0;
    const uint8_t b9 = (uint8_t)hi; /* digits 17..16 */
    n = (uint64_t)(b9 >> 4) * 10 + (b9 & 15);
    for (int i = 7; i >= 0; --i) {
        const uint8_t b = (uint8_t)(lo >> (8 * i));
        n = n * 100 + (uint64_t)(b >> 4) * 10 + (b & 15);
    }
    const int s = (hi >> 15) & 1;
    X80 x = from_int((int64_t)n);
    if (s) x.se |= 0x8000; /* -0 stays -0 */
    push(c, &v, x);
    commit(c, &v);
}
void x87_fldconst(RecompCtx* c, int which) {
    /* 128-bit significands (MSB at bit 127) and exponents; irrational constants are rounded under
     * RC without raising PE (constant loads never signal precision, SDM FLD1/FLDPI pages). */
    static const struct { uint64_t hi, lo; int E; } K[7] = {
        {0x8000000000000000ull, 0, 0},                                     /* 1 */
        {0, 0, 0},                                                         /* 0 */
        {0xC90FDAA22168C234ull, 0xC4C6628B80DC1CD1ull, 1},                 /* pi */
        {0xB8AA3B295C17F0BBull, 0xBE87FED0691D3E88ull, 0},                 /* log2(e) */
        {0xB17217F7D1CF79ABull, 0xC9E3B39803F2F6AFull, -1},                /* ln(2) */
        {0xD49A784BCD1B8AFEull, 0x492BF6FF4DAFDB4Cull, 1},                 /* log2(10) */
        {0x9A209A84FBCFF798ull, 0x8F8959AC0B7C9178ull, -2},                /* log10(2) */
    };
    Env v = env_of(c);
    X80 x;
    if (which == 1) x = xzero(0);
    else {
        Env t = v;
        x = round80(&t, 0, K[which].E, ((u128)K[which].hi << 64) | K[which].lo, which >= 2, 64);
    }
    v.c1 = 0;
    push(c, &v, x);
    commit(c, &v);
}

/* ---- stores ------------------------------------------------------------------------------- */
int x87_fst_st(RecompCtx* c, int i, int p) {
    Env v = env_of(c);
    X80 x;
    if (!valid(c, 0)) {
        if (!underflow(&v)) { commit(c, &v); return 0; }
        x = X_INDEF;
    } else {
        x = rd(c, 0);
    }
    wr(c, i, x);
    if (p) pop(c);
    commit(c, &v);
    return 1;
}
static int fst_ieee(RecompCtx* c, uint64_t* out, int mbits, int ebits, int p) {
    Env v = env_of(c);
    if (!valid(c, 0)) {
        if (!underflow(&v)) { commit(c, &v); return 0; }
        const int emask = (1 << ebits) - 1;
        *out = (1ull << (mbits + ebits)) | ((uint64_t)emask << mbits) | (1ull << (mbits - 1));
    } else if (to_ieee(&v, rd(c, 0), mbits, ebits, out) == 3) {
        commit(c, &v);
        return 0;
    }
    if (p) pop(c);
    commit(c, &v);
    return 1;
}
int x87_fst_f32(RecompCtx* c, uint32_t* out, int p) {
    uint64_t r = 0;
    const int ok = fst_ieee(c, &r, 23, 8, p);
    *out = (uint32_t)r;
    return ok;
}
int x87_fst_f64(RecompCtx* c, uint64_t* out, int p) { return fst_ieee(c, out, 52, 11, p); }
int x87_fst_f80(RecompCtx* c, uint64_t* m, uint16_t* se, int p) {
    Env v = env_of(c);
    X80 x;
    if (!valid(c, 0)) {
        if (!underflow(&v)) { commit(c, &v); return 0; }
        x = X_INDEF;
    } else {
        x = rd(c, 0);
    }
    *m = x.m;
    *se = x.se;
    if (p) pop(c);
    commit(c, &v);
    return 1;
}
int x87_fist(RecompCtx* c, uint64_t* out, int bits, int truncate, int p) {
    Env v = env_of(c);
    const uint64_t indef = 1ull << (bits - 1);
    const uint64_t wmask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    if (!valid(c, 0)) {
        if (!underflow(&v)) { commit(c, &v); return 0; }
        *out = indef;
    } else {
        const X80 a = rd(c, 0);
        const int k = xkind(a);
        int bad = k == K_UNSUP || xisnan(k) || k == K_INF;
        uint64_t mag = 0;
        int inx = 0, up = 0;
        if (!bad) {
            /* denormal source: no DE (SDM Vol.2 FIST/FISTP/FISTTP/FBSTP list only #IS #IA #P;
             * review RC-3 #2); it rounds to 0 or +-1 under RC with PE */
            if (round_int_mag(truncate ? 3 : v.rc, a, &mag, &inx, &up)) bad = 1;
            else if (xsgn(a) ? mag > indef : mag >= indef) bad = 1;
        }
        if (bad) {
            v.fl |= X87_IE;
            v.c1 = 0;
            if (unmasked(&v, X87_IE)) { commit(c, &v); return 0; }
            *out = indef;
        } else {
            if (inx) v.fl |= X87_PE;
            v.c1 = up;
            *out = (xsgn(a) ? 0 - mag : mag) & wmask;
        }
    }
    if (p) pop(c);
    commit(c, &v);
    return 1;
}
/* FBSTP: round under RC to an integer of at most 18 decimal digits; else IE, BCD indefinite. */
int x87_fbstp(RecompCtx* c, uint64_t* lo, uint16_t* hi) {
    Env v = env_of(c);
    if (!valid(c, 0)) {
        if (!underflow(&v)) { commit(c, &v); return 0; }
        *lo = 0xC000000000000000ull;
        *hi = 0xFFFF;
    } else {
        const X80 a = rd(c, 0);
        const int k = xkind(a);
        int bad = k == K_UNSUP || xisnan(k) || k == K_INF;
        uint64_t mag = 0;
        int inx = 0, up = 0;
        if (!bad) {
            /* denormal source: no DE (SDM Vol.2 FIST/FISTP/FISTTP/FBSTP list only #IS #IA #P;
             * review RC-3 #2); it rounds to 0 or +-1 under RC with PE */
            if (round_int_mag(v.rc, a, &mag, &inx, &up) || mag > 999999999999999999ull) bad = 1;
        }
        if (bad) {
            v.fl |= X87_IE;
            v.c1 = 0;
            if (unmasked(&v, X87_IE)) { commit(c, &v); return 0; }
            *lo = 0xC000000000000000ull;
            *hi = 0xFFFF;
        } else {
            if (inx) v.fl |= X87_PE;
            v.c1 = up;
            uint64_t l = 0;
            for (int i = 0; i < 8; ++i) {
                const uint64_t d0 = mag % 10, d1 = (mag / 10) % 10;
                mag /= 100;
                l |= (d0 | (d1 << 4)) << (8 * i);
            }
            const uint16_t h = (uint16_t)((mag % 10) | (((mag / 10) % 10) << 4));
            *lo = l;
            *hi = (uint16_t)(h | (xsgn(a) ? 0x8000u : 0));
        }
    }
    pop(c);
    commit(c, &v);
    return 1;
}

/* ---- arithmetic --------------------------------------------------------------------------- */
/* a op b (op = ADD SUB MUL DIV). Returns 0 when an unmasked pre-computation exception (IE DE ZE)
 * aborts the instruction. */
static int arith_core(Env* v, int op, X80 a, X80 b, X80* out) {
    const int ka = xkind(a), kb = xkind(b);
    v->c1 = 0;
    if (ka == K_UNSUP || kb == K_UNSUP) {
        v->fl |= X87_IE;
        *out = X_INDEF;
        return !unmasked(v, X87_IE);
    }
    if (xisnan(ka) || xisnan(kb)) {
        *out = pick_nan(v, a, b);
        return !unmasked(v, v->fl & X87_IE);
    }
    if (ka == K_DEN || kb == K_DEN) {
        v->fl |= X87_DE;
        if (unmasked(v, X87_DE)) return 0;
    }
    const int sa = xsgn(a), sb = xsgn(b);
    switch (op) {
        case X87_ADD:
        case X87_SUB: {
            if (op == X87_SUB) b.se ^= 0x8000;
            const int sbb = xsgn(b);
            if (ka == K_INF && kb == K_INF) {
                if (sa != sbb) { v->fl |= X87_IE; *out = X_INDEF; return !unmasked(v, X87_IE); }
                *out = a;
                return 1;
            }
            if (ka == K_INF) { *out = a; return 1; }
            if (kb == K_INF) { *out = b; return 1; }
            *out = add_core(v, a, b, v->prec);
            return 1;
        }
        case X87_MUL:
            if (ka == K_INF || kb == K_INF) {
                if (ka == K_ZERO || kb == K_ZERO) { v->fl |= X87_IE; *out = X_INDEF; return !unmasked(v, X87_IE); }
                *out = xinf(sa ^ sb);
                return 1;
            }
            *out = mul_core(v, a, b, v->prec);
            return 1;
        default: /* DIV */
            if (ka == K_INF && kb == K_INF) { v->fl |= X87_IE; *out = X_INDEF; return !unmasked(v, X87_IE); }
            if (ka == K_INF) { *out = xinf(sa ^ sb); return 1; }
            if (kb == K_INF) { *out = xzero(sa ^ sb); return 1; }
            if (kb == K_ZERO) {
                if (ka == K_ZERO) { v->fl |= X87_IE; *out = X_INDEF; return !unmasked(v, X87_IE); }
                v->fl |= X87_ZE;
                *out = xinf(sa ^ sb);
                return !unmasked(v, X87_ZE);
            }
            *out = div_core(v, a, b, v->prec);
            return 1;
    }
}
static int base_op(int op) { return op == X87_SUBR ? X87_SUB : op == X87_DIVR ? X87_DIV : op; }
static int rev_op(int op) { return op == X87_SUBR || op == X87_DIVR; }

void x87_arith(RecompCtx* c, int op, int d, int s, int p) {
    Env v = env_of(c);
    X80 r;
    if (!valid(c, d) || !valid(c, s)) {
        if (!underflow(&v)) { commit(c, &v); return; }
        r = X_INDEF;
    } else {
        X80 a = rd(c, d), b = rd(c, s);
        if (rev_op(op)) { X80 t = a; a = b; b = t; }
        if (!arith_core(&v, base_op(op), a, b, &r)) { commit(c, &v); return; }
    }
    wr(c, d, r);
    if (p) pop(c);
    commit(c, &v);
}
/* memory operand -> X80; m32/m64 SNaN are quieted with IE on conversion and denormals raise DE
 * (as the reference model / QEMU: the operand is converted to extended first). */
static X80 mem_operand(Env* v, int kind, uint64_t raw) {
    int den = 0;
    X80 x;
    switch (kind) {
        case X87_M32: x = from_ieee(raw & 0xFFFFFFFFu, 23, 8, &den); break;
        case X87_M64: x = from_ieee(raw, 52, 11, &den); break;
        case X87_I16: return from_int((int16_t)raw);
        case X87_I32: return from_int((int32_t)raw);
        default: return from_int((int64_t)raw);
    }
    if (xkind(x) == K_SNAN) { v->fl |= X87_IE; x = xquiet(x); }
    if (den) v->fl |= X87_DE;
    return x;
}
void x87_arith_mem(RecompCtx* c, int op, int kind, uint64_t raw) {
    Env v = env_of(c);
    X80 r;
    if (!valid(c, 0)) {
        if (!underflow(&v)) { commit(c, &v); return; }
        r = X_INDEF;
    } else {
        X80 a = rd(c, 0), b = mem_operand(&v, kind, raw);
        if (unmasked(&v, v.fl)) { commit(c, &v); return; }
        if (rev_op(op)) { X80 t = a; a = b; b = t; }
        if (!arith_core(&v, base_op(op), a, b, &r)) { commit(c, &v); return; }
    }
    wr(c, 0, r);
    commit(c, &v);
}

/* Common prologue of one-operand ST(0) instructions: returns 0 when the instruction is finished
 * (underflow handled: masked -> ST0 = indefinite), else 1 with *a = ST(0). */
static int st0_operand(RecompCtx* c, Env* v, X80* a) {
    if (valid(c, 0)) { *a = rd(c, 0); return 1; }
    if (underflow(v)) wr(c, 0, X_INDEF);
    commit(c, v);
    return 0;
}
/* NaN / unsupported / denormal screening for one operand. Returns 0 = finished (result in *r or
 * aborted when *abort), 1 = continue with a finite or infinite operand. */
static int screen1(Env* v, X80 a, X80* r, int* abort) {
    const int k = xkind(a);
    *abort = 0;
    v->c1 = 0;
    if (k == K_UNSUP) { v->fl |= X87_IE; *r = X_INDEF; *abort = unmasked(v, X87_IE); return 0; }
    if (xisnan(k)) {
        if (k == K_SNAN) v->fl |= X87_IE;
        *r = xquiet(a);
        *abort = unmasked(v, v->fl & X87_IE);
        return 0;
    }
    if (k == K_DEN) {
        v->fl |= X87_DE;
        if (unmasked(v, X87_DE)) { *abort = 1; return 0; }
    }
    return 1;
}

void x87_fsqrt(RecompCtx* c) {
    Env v = env_of(c);
    X80 a, r;
    int ab;
    if (!st0_operand(c, &v, &a)) return;
    if (screen1(&v, a, &r, &ab)) {
        const int k = xkind(a);
        if (k == K_ZERO) r = a;
        else if (xsgn(a)) { v.fl |= X87_IE; r = X_INDEF; ab = unmasked(&v, X87_IE); }
        else if (k == K_INF) r = a;
        else r = sqrt_core(&v, a, v.prec);
    }
    if (!ab) wr(c, 0, r);
    commit(c, &v);
}
void x87_fabs(RecompCtx* c) {
    Env v = env_of(c);
    X80 a;
    if (!st0_operand(c, &v, &a)) return;
    a.se &= 0x7FFF;
    wr(c, 0, a);
    commit(c, &v);
}
void x87_fchs(RecompCtx* c) {
    Env v = env_of(c);
    X80 a;
    if (!st0_operand(c, &v, &a)) return;
    a.se ^= 0x8000;
    wr(c, 0, a);
    commit(c, &v);
}
void x87_frndint(RecompCtx* c) {
    Env v = env_of(c);
    X80 a, r;
    int ab;
    if (!st0_operand(c, &v, &a)) return;
    if (screen1(&v, a, &r, &ab)) {
        const int k = xkind(a);
        uint64_t mag;
        int inx, up;
        if (k == K_ZERO || k == K_INF || round_int_mag(v.rc, a, &mag, &inx, &up)) {
            r = a;
        } else {
            if (inx) v.fl |= X87_PE;
            v.c1 = up;
            r = from_int(0);
            if (mag) {
                const int lz = __builtin_clzll(mag);
                r = mk(0, 63 - lz + XB, mag << lz);
            }
            r.se |= (uint16_t)(xsgn(a) << 15);
        }
    }
    if (!ab) wr(c, 0, r);
    commit(c, &v);
}

void x87_fscale(RecompCtx* c) {
    Env v = env_of(c);
    X80 r;
    if (!valid(c, 0) || !valid(c, 1)) {
        if (underflow(&v)) wr(c, 0, X_INDEF);
        commit(c, &v);
        return;
    }
    const X80 a = rd(c, 0), b = rd(c, 1);
    const int ka = xkind(a), kb = xkind(b);
    int ab = 0;
    v.c1 = 0;
    if (ka == K_UNSUP || kb == K_UNSUP) {
        v.fl |= X87_IE; r = X_INDEF; ab = unmasked(&v, X87_IE);
    } else if (xisnan(ka) || xisnan(kb)) {
        r = pick_nan(&v, a, b);
        ab = unmasked(&v, v.fl & X87_IE);
    } else {
        if (ka == K_DEN || kb == K_DEN) v.fl |= X87_DE;
        if (unmasked(&v, v.fl)) ab = 1;
        else if (kb == K_INF) {
            if (xsgn(b)) {
                if (ka == K_INF) { v.fl |= X87_IE; r = X_INDEF; ab = unmasked(&v, X87_IE); }
                else r = xzero(xsgn(a));
            } else {
                if (ka == K_ZERO) { v.fl |= X87_IE; r = X_INDEF; ab = unmasked(&v, X87_IE); }
                else r = xinf(xsgn(a));
            }
        } else if (ka == K_ZERO || ka == K_INF) {
            r = a;
        } else {
            /* n = trunc(ST1), clamped far beyond the reachable exponent range */
            long n = 0;
            if (kb != K_ZERO) {
                int Eb;
                uint64_t mb;
                unpack(b, &Eb, &mb);
                if (Eb >= 20) n = 1L << 20;
                else if (Eb >= 0) n = (long)(mb >> (63 - Eb));
                if (xsgn(b)) n = -n;
            }
            int Ea;
            uint64_t ma;
            unpack(a, &Ea, &ma);
            r = round80(&v, xsgn(a), Ea + (int)n, (u128)ma << 64, 0, 64);
        }
    }
    if (!ab) wr(c, 0, r);
    commit(c, &v);
}

void x87_fxtract(RecompCtx* c) {
    Env v = env_of(c);
    X80 a;
    if (!st0_operand(c, &v, &a)) return;
    const int k = xkind(a);
    X80 e, s;
    v.c1 = 0;
    if (k == K_UNSUP) {
        v.fl |= X87_IE; e = s = X_INDEF;
    } else if (xisnan(k)) {
        if (k == K_SNAN) v.fl |= X87_IE;
        e = s = xquiet(a);
    } else if (k == K_ZERO) {
        v.fl |= X87_ZE;
        e = xinf(1);
        s = a;
    } else if (k == K_INF) {
        e = xinf(0);
        s = a;
    } else {
        if (k == K_DEN) v.fl |= X87_DE;
        int E;
        uint64_t m;
        unpack(a, &E, &m);
        e = from_int(E);
        s = mk(xsgn(a), XB, m);
    }
    if (unmasked(&v, v.fl)) { commit(c, &v); return; }
    if (!room(c)) { /* stack overflow on the push of the significand */
        v.fl |= X87_IE | X87_SF;
        v.c1 = 1;
        if (unmasked(&v, X87_IE)) { commit(c, &v); return; }
        e = s = X_INDEF;
    }
    wr(c, 0, e);
    set_top(c, top_of(c) + 7);
    wr(c, 0, s);
    commit(c, &v);
}

/* FPREM / FPREM1 (SDM Vol.2 FPREM, FPREM1; AMD APM Vol.5): exact partial remainder.
 * D = exponent(ST0) - exponent(ST1). D < 64: complete; quotient bits Q2 Q1 Q0 -> C0 C3 C1, C2 = 0.
 * D >= 64: partial reduction by 2^(D-N) with N = 32 + (D mod 32) (AMD's choice, as in QEMU),
 * quotient chopped for both FPREM and FPREM1, C2 = 1, C0 C3 C1 cleared. Never inexact. */
void x87_fprem(RecompCtx* c, int ieee) {
    Env v = env_of(c);
    if (!valid(c, 0) || !valid(c, 1)) {
        if (underflow(&v)) wr(c, 0, X_INDEF);
        commit(c, &v);
        return;
    }
    const X80 a = rd(c, 0), b = rd(c, 1);
    const int ka = xkind(a), kb = xkind(b);
    X80 r;
    unsigned cc = 0;
    v.c1 = 0;
    if (ka == K_UNSUP || kb == K_UNSUP) {
        v.fl |= X87_IE; r = X_INDEF;
    } else if (xisnan(ka) || xisnan(kb)) {
        r = pick_nan(&v, a, b);
    } else if (ka == K_INF || kb == K_ZERO) {
        if (ka == K_DEN || kb == K_DEN) v.fl |= X87_DE;
        v.fl |= X87_IE; r = X_INDEF;
    } else {
        if (ka == K_DEN || kb == K_DEN) v.fl |= X87_DE;
        if (ka == K_ZERO || kb == K_INF) {
            r = a;
        } else {
            int Ea, Eb;
            uint64_t ma, mb;
            unpack(a, &Ea, &ma);
            unpack(b, &Eb, &mb);
            const int D = Ea - Eb;
            const int sa = xsgn(a);
            if (D < 64) {
                u128 Q = 0, R;
                int rexp;  /* R * 2^(rexp) is the remainder magnitude before sign */
                int neg = 0;
                if (D < 0) {
                    /* |a| < |b|: Q = 0; FPREM1 may round the quotient to 1 when D == -1 */
                    if (ieee && D == -1 && (u128)ma > (u128)mb) {
                        /* a/b > 1/2 -> Q = 1, r = a - b (negative relative to a) */
                        R = ((u128)mb << 1) - ma; /* in units of 2^(Ea-63) ... */
                        rexp = Ea - 63;
                        neg = 1;
                        Q = 1;
                    } else if (ieee && D == -1 && ma == mb) {
                        /* exactly 1/2: round to even -> Q = 0 */
                        R = ma; rexp = Ea - 63;
                    } else {
                        R = ma; rexp = Ea - 63;
                    }
                } else {
                    const u128 N = (u128)ma << D;
                    Q = N / mb;
                    R = N % mb;
                    rexp = Eb - 63;
                    if (ieee) {
                        const u128 twoR = R << 1;
                        if (twoR > mb || (twoR == mb && (Q & 1))) { R = (u128)mb - R; neg = 1; Q++; }
                    }
                }
                cc = (Q & 4 ? X87_C0 : 0) | (Q & 2 ? X87_C3 : 0) | (Q & 1 ? X87_C1 : 0);
                const int rs = sa ^ neg;
                if (R == 0) r = xzero(sa);
                else {
                    const int lz = clz128(R);
                    r = round80(&v, rs, rexp + 127 - lz, R << lz, 0, 64);
                }
            } else {
                const int Nn = 32 + (D % 32);
                const u128 N = (u128)ma << Nn;
                const u128 R = N % mb;
                /* remainder = R * 2^(Eb - 63 + D - Nn) */
                const int rexp = Eb - 63 + D - Nn;
                cc = X87_C2;
                if (R == 0) r = xzero(sa);
                else {
                    const int lz = clz128(R);
                    r = round80(&v, sa, rexp + 127 - lz, R << lz, 0, 64);
                }
            }
        }
    }
    if (unmasked(&v, v.fl & (X87_IE | X87_DE))) { commit(c, &v); return; }
    wr(c, 0, r);
    commit(c, &v);
    set_cc(c, cc);
}

/* ---- compares ----------------------------------------------------------------------------- */
/* Returns 0 gt, 1 lt, 2 eq, 3 unordered; -1 when an unmasked IE/DE aborts. `quiet`: FUCOM family
 * (IE only for SNaN); unsupported encodings are always IE. DE only for ordered compares. */
static int compare(Env* v, X80 a, X80 b, int quiet) {
    const int ka = xkind(a), kb = xkind(b);
    if (ka == K_UNSUP || kb == K_UNSUP || xisnan(ka) || xisnan(kb)) {
        if (!quiet || ka == K_SNAN || kb == K_SNAN || ka == K_UNSUP || kb == K_UNSUP) v->fl |= X87_IE;
        return unmasked(v, v->fl & X87_IE) ? -1 : 3;
    }
    if (ka == K_DEN || kb == K_DEN) {
        v->fl |= X87_DE;
        if (unmasked(v, v->fl)) return -1;
    }
    if (unmasked(v, v->fl)) return -1;
    const int r = cmp_ord(a, b);
    return r > 0 ? 0 : r < 0 ? 1 : 2;
}
static const unsigned CC_OF[4] = {0, X87_C0, X87_C3, X87_C0 | X87_C2 | X87_C3};

static void fcom_finish(RecompCtx* c, Env* v, int rel, int pops) {
    if (rel < 0) { commit(c, v); return; }
    v->c1 = 0;
    for (int i = 0; i < pops; ++i) pop(c);
    commit(c, v);
    set_cc(c, CC_OF[rel]);
}
void x87_fcom_st(RecompCtx* c, int i, int unordered, int pops) {
    Env v = env_of(c);
    int rel;
    if (!valid(c, 0) || !valid(c, i)) rel = underflow(&v) ? 3 : -1;
    else rel = compare(&v, rd(c, 0), rd(c, i), unordered);
    fcom_finish(c, &v, rel, pops);
}
void x87_fcom_mem(RecompCtx* c, int kind, uint64_t raw, int pops) {
    Env v = env_of(c);
    int rel;
    if (!valid(c, 0)) rel = underflow(&v) ? 3 : -1;
    else {
        X80 b = mem_operand(&v, kind, raw);
        rel = unmasked(&v, v.fl) ? -1 : compare(&v, rd(c, 0), b, 0);
    }
    fcom_finish(c, &v, rel, pops);
}
void x87_ftst(RecompCtx* c) {
    Env v = env_of(c);
    int rel;
    if (!valid(c, 0)) rel = underflow(&v) ? 3 : -1;
    else rel = compare(&v, rd(c, 0), xzero(0), 0);
    fcom_finish(c, &v, rel, 0);
}
unsigned x87_fcomi(RecompCtx* c, int i, int unordered, int p) {
    Env v = env_of(c);
    int rel;
    if (!valid(c, 0) || !valid(c, i)) rel = underflow(&v) ? 3 : -1;
    else rel = compare(&v, rd(c, 0), rd(c, i), unordered);
    if (rel < 0) { commit(c, &v); return 0x80u; }  /* flags unchanged */
    v.c1 = 0;
    if (p) pop(c);
    commit(c, &v);
    static const unsigned F[4] = {0, 4, 1, 7};      /* ZF | PF<<1 | CF<<2 */
    return F[rel];
}
void x87_fxam(RecompCtx* c) {
    const X80 a = rd(c, 0);
    unsigned cc = xsgn(a) ? X87_C1 : 0;
    if (!valid(c, 0)) cc |= X87_C3 | X87_C0;
    else switch (xkind(a)) {
        case K_UNSUP: break;
        case K_QNAN: case K_SNAN: cc |= X87_C0; break;
        case K_NORM: cc |= X87_C2; break;
        case K_INF: cc |= X87_C2 | X87_C0; break;
        case K_ZERO: cc |= X87_C3; break;
        default: cc |= X87_C3 | X87_C2; break; /* denormal */
    }
    set_cc(c, cc);
}
void x87_fxch(RecompCtx* c, int i) {
    Env v = env_of(c);
    X80 a, b;
    if (!valid(c, 0) || !valid(c, i)) {
        if (!underflow(&v)) { commit(c, &v); return; }
        a = valid(c, 0) ? rd(c, 0) : X_INDEF;
        b = valid(c, i) ? rd(c, i) : X_INDEF;
    } else {
        a = rd(c, 0);
        b = rd(c, i);
    }
    wr(c, 0, b);
    wr(c, i, a);
    commit(c, &v);
}
void x87_fcmov(RecompCtx* c, int i, int take) {
    Env v = env_of(c);
    if (!valid(c, 0) || !valid(c, i)) {
        if (underflow(&v) && take) wr(c, 0, X_INDEF);
        commit(c, &v);
        return;
    }
    if (take) wr(c, 0, rd(c, i));
    commit(c, &v);
}

/* ---- control ------------------------------------------------------------------------------ */
void x87_ffree(RecompCtx* c, int i, int p) {
    c->ftw &= (uint8_t)~(1u << phys(c, i));
    if (p) pop(c);
}
void x87_fincstp(RecompCtx* c, int d) {
    set_top(c, top_of(c) + d);
    c->fsw &= (uint16_t)~X87_C1;
}
void x87_fninit(RecompCtx* c) {
    set_top(c, 0);
    c->fcw = 0x037F;
    c->fsw = 0;
    c->ftw = 0;
    c->fop = 0;
    c->fip = 0;
    c->fdp = 0;
}
void x87_fnclex(RecompCtx* c) { c->fsw &= (uint16_t)~0x80FFu; }
/* ES/B summarise the unmasked exception flags (FLDCW / FLDENV / FRSTOR recompute them). */
static void resummarise(RecompCtx* c) {
    if (c->fsw & ~c->fcw & 0x3Fu) c->fsw |= X87_ES | X87_B;
    else c->fsw &= (uint16_t)~(X87_ES | X87_B);
}
void x87_fldcw(RecompCtx* c, uint16_t w) {
    c->fcw = w;
    resummarise(c);
}

uint16_t x87_full_tag(const RecompCtx* c) {
    uint16_t t = 0;
    for (int p = 0; p < 8; ++p) {
        unsigned tag = 3;
        if ((c->ftw >> p) & 1) {
            const X80 x = rd(c, (p - top_of(c)) & 7);
            const int k = xkind(x);
            tag = k == K_ZERO ? 1 : k == K_NORM ? 0 : 2;
        }
        t |= (uint16_t)(tag << (2 * p));
    }
    return t;
}
uint8_t x87_abridge_tag(uint16_t full) {
    uint8_t a = 0;
    for (int p = 0; p < 8; ++p)
        if (((full >> (2 * p)) & 3) != 3) a |= (uint8_t)(1u << p);
    return a;
}

/* ---- MMX aliasing -------------------------------------------------------------------------- */
void x87_mmx_enter(RecompCtx* c) {
    set_top(c, 0);
    c->ftw = 0xFF;
}
void x87_emms(RecompCtx* c) { c->ftw = 0; }
uint64_t x87_mm_read(RecompCtx* c, int i) {
    uint64_t m;
    memcpy(&m, c->st[(i - top_of(c)) & 7], 8);
    return m;
}
void x87_mm_write(RecompCtx* c, int i, uint64_t val) {
    uint8_t* s = c->st[(i - top_of(c)) & 7];
    memcpy(s, &val, 8);
    s[8] = s[9] = 0xFF;
}

#include "x87_trans.inc"
#include "x87_env.inc"
