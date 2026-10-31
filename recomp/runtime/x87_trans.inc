/* x87_trans.inc — x87 transcendental instructions (included by recomp_x87.c only).
 *
 * Function values are evaluated in a 128-bit-significand software float (Q, truncating, ~2^-120
 * relative error after the series) and rounded once to 64 bits under RC: within the 1-ulp bound
 * of SDM Vol.1 8.3.10 / APM Vol.1 6.4.5.1. FSIN/FCOS/FSINCOS/FPTAN reduce the argument exactly by
 * the 66-bit approximation of pi (SDM Vol.1 8.3.8; Zen and Zen 2 use the same 66-bit value), so
 * results follow the hardware's reduced-argument behaviour for large arguments. Precision control
 * does not apply to transcendental instructions. */

typedef struct { int s; int e; u128 m; } Q; /* value = (-1)^s * m * 2^(e - 127); m == 0 -> zero */

static Q qnorm(int s, int e, u128 m) {
    Q r = {s, e, m};
    if (!m) { r.e = 0; return r; }
    const int lz = clz128(m);
    r.m = m << lz;
    r.e = e - lz;
    return r;
}
static Q q_of(X80 a) { /* finite */
    if (xkind(a) == K_ZERO) { Q z = {xsgn(a), 0, 0}; return z; }
    int E;
    uint64_t m;
    unpack(a, &E, &m);
    Q r = {xsgn(a), E, (u128)m << 64};
    return r;
}
static Q q_int(long v) {
    const int s = v < 0;
    const uint64_t mag = s ? 0 - (uint64_t)v : (uint64_t)v;
    return qnorm(s, 127, mag);
}
static Q q_k(uint64_t hi, uint64_t lo, int E) { Q r = {0, E, ((u128)hi << 64) | lo}; return r; }
static Q qneg(Q a) { a.s ^= 1; return a; }
static Q qmul(Q a, Q b) {
    if (!a.m || !b.m) { Q z = {a.s ^ b.s, 0, 0}; return z; }
    const uint64_t ah = (uint64_t)(a.m >> 64), al = (uint64_t)a.m, bh = (uint64_t)(b.m >> 64), bl = (uint64_t)b.m;
    const u128 p0 = (u128)al * bl, p1 = (u128)al * bh, p2 = (u128)ah * bl, p3 = (u128)ah * bh;
    const u128 mid = (p0 >> 64) + (uint64_t)p1 + (uint64_t)p2;
    u128 hi = p3 + (p1 >> 64) + (p2 >> 64) + (mid >> 64);
    int e = a.e + b.e + 1;
    if (!(hi >> 127)) { hi = (hi << 1) | (((uint64_t)mid) >> 63); e--; }
    Q r = {a.s ^ b.s, e, hi};
    return r;
}
static Q qadd(Q a, Q b) {
    if (!b.m) return a;
    if (!a.m) return b;
    if (b.e > a.e || (b.e == a.e && b.m > a.m)) { Q t = a; a = b; b = t; }
    const int d = a.e - b.e;
    /* B aligned with a sticky (jam) bit, so a nonzero addend never vanishes: an exactly
     * representable A plus a tiny B still rounds as inexact, in the right direction */
    const u128 b1 = b.m >> 1;
    u128 A = a.m >> 1, B = d >= 127 ? 1 : (b1 >> d) | (u128)((b1 & (((u128)1 << d) - 1)) != 0);
    if (a.s == b.s) return qnorm(a.s, a.e + 1, A + B);
    return qnorm(a.s, a.e + 1, A - B);
}
static Q qsub(Q a, Q b) { return qadd(a, qneg(b)); }
/* A series stopped at a term far below the last bit of sum: move sum one 128-bit unit towards the
 * omitted tail (sign of the first omitted term) so the final rounding sees an inexact value on the
 * correct side (directed rounding, PE, C1). */
static Q qnudge(Q sum, Q term, int subtract) {
    if (!term.m || !sum.m) return sum;
    const int ts = term.s ^ subtract;
    if (ts == sum.s) return qnorm(sum.s, sum.e, sum.m + 1 > sum.m ? sum.m + 1 : sum.m);
    return qnorm(sum.s, sum.e, sum.m - 1);
}
static Q qdiv(Q a, Q b) { /* b != 0; q = floor(a.m * 2^127 / b.m) < 2^128 */
    if (!a.m) { Q z = {a.s ^ b.s, 0, 0}; return z; }
    u128 r = a.m, q = 0;
    int carry = 0;
    for (int i = 127; i >= 0; --i) {
        if (carry || r >= b.m) { r -= b.m; q |= (u128)1 << i; }
        carry = (int)(r >> 127);
        r <<= 1;
    }
    return qnorm(a.s ^ b.s, a.e - b.e, q);
}
static Q qdivi(Q a, unsigned n) { /* a / n, n small */
    if (!a.m) return a;
    const uint64_t hi = (uint64_t)(a.m >> 64), lo = (uint64_t)a.m;
    const u128 qh = hi / n, rh = hi % n;
    const u128 t = (rh << 64) | lo;
    const u128 ql = t / n, rl = t % n;
    const u128 q = (qh << 64) | ql;
    /* one more limb of precision below the quotient */
    const u128 qx = ((rl << 64) / n);
    const int lz = clz128(q);
    u128 m = q << lz;
    if (lz) m |= (u128)((uint64_t)qx) >> (64 - lz);
    Q r = {a.s, a.e - lz, m};
    return r;
}
static X80 q_round(Env* v, Q a) {
    if (!a.m) return xzero(a.s);
    return round80(v, a.s, a.e, a.m, 0, 64);
}

static const Q Q_ONE = {0, 0, (u128)1 << 127};
#define Q_LN2 q_k(0xB17217F7D1CF79ABull, 0xC9E3B39803F2F6AFull, -1)
#define Q_L2E q_k(0xB8AA3B295C17F0BBull, 0xBE87FED0691D3E88ull, 0)
#define Q_PI q_k(0xC90FDAA22168C234ull, 0xC4C6628B80DC1CD1ull, 1)
#define Q_PI2 q_k(0xC90FDAA22168C234ull, 0xC4C6628B80DC1CD1ull, 0)
#define Q_PI4 q_k(0xC90FDAA22168C234ull, 0xC4C6628B80DC1CD1ull, -1)
#define Q_SQRT2 q_k(0xB504F333F9DE6484ull, 0x597D89B3754ABE9Full, 0)

static int qlt_mag(Q a, Q b) { return a.m == 0 ? b.m != 0 : b.m == 0 ? 0 : a.e != b.e ? a.e < b.e : a.m < b.m; }

/* e^t - 1, |t| <= ~0.75 (Taylor) */
static Q q_expm1(Q t) {
    Q sum = t, term = t;
    for (unsigned n = 2; n < 60 && term.m; ++n) {
        term = qdivi(qmul(term, t), n);
        if (term.m && term.e < sum.e - 130) return qnudge(sum, term, 0);
        sum = qadd(sum, term);
    }
    return sum;
}
/* atanh(z) = z + z^3/3 + ...  |z| < 1 */
static Q q_atanh(Q z) {
    const Q z2 = qmul(z, z);
    Q sum = z, p = z;
    for (unsigned k = 1; k < 400; ++k) {
        p = qmul(p, z2);
        if (!p.m) break;
        if (p.e < sum.e - 132) return qnudge(sum, p, 0);
        sum = qadd(sum, qdivi(p, 2 * k + 1));
    }
    return sum;
}
/* atan(w), |w| <= 1/32 */
static Q q_atan_small(Q w) {
    const Q w2 = qmul(w, w);
    Q sum = w, p = w;
    for (unsigned k = 1; k < 60; ++k) {
        p = qmul(p, w2);
        if (!p.m) break;
        if (p.e < sum.e - 132) return qnudge(sum, p, k & 1);
        Q t = qdivi(p, 2 * k + 1);
        sum = (k & 1) ? qsub(sum, t) : qadd(sum, t);
    }
    return sum;
}
static const struct { uint64_t hi, lo; int E; } ATAN16[17] = {
    {0, 0, 0},
    {0xffaaddb967ef4e36ull, 0xcb2792dc0e2e0d51ull, -5}, {0xfeadd4d5617b6e32ull, 0xc897989f3e888ef7ull, -4},
    {0xbdcbda5e72d81134ull, 0x7b0b4f881c9c7487ull, -3}, {0xfadbafc96406eb15ull, 0x6dc79ef5f7a217e5ull, -3},
    {0x9b13b9b83f5e5e69ull, 0xc5abb498d27af328ull, -2}, {0xb7b0ca0f26f78473ull, 0x8aa32122dcfe4483ull, -2},
    {0xd327761e611fe5b6ull, 0x427c95e9001e7136ull, -2}, {0xed63382b0dda7b45ull, 0x6fe445ecbc3a8d03ull, -2},
    {0x832bf4a6d9867e2aull, 0x4b6a09cb61a515c0ull, -1}, {0x8f005d5ef7f59f9bull, 0x5c835e1665c43747ull, -1},
    {0x9a2f80e671bdda20ull, 0x4226f8e2204ff3bcull, -1}, {0xa4bc7d1934f70924ull, 0x19a87f2a457dac9eull, -1},
    {0xaeac4c38b4d8c080ull, 0x14725e2f3e52070aull, -1}, {0xb8053e2bc2319e73ull, 0xcb2da55210a4443dull, -1},
    {0xc0ce85b8ac526640ull, 0x89dd62c46e92fa24ull, -1}, {0xc90fdaa22168c234ull, 0xc4c6628b80dc1cd1ull, -1},
};
/* atan(t), 0 <= t <= 1 */
static Q q_atan01(Q t) {
    if (!t.m) return t;
    /* k = round(16 t) */
    unsigned k = 0;
    if (t.e >= -6) {
        const int sh = 127 - (t.e + 4);   /* 16t = m * 2^(e+4-127) */
        u128 v = sh >= 128 ? 0 : t.m >> sh;
        const int half = sh >= 1 && sh <= 128 ? (int)((t.m >> (sh - 1)) & 1) : 0;
        k = (unsigned)v + (unsigned)half;
        if (k > 16) k = 16;
    }
    if (!k) return q_atan_small(t);
    const Q cq = qdivi(q_int((long)k), 16);
    const Q w = qdiv(qsub(t, cq), qadd(Q_ONE, qmul(t, cq)));
    return qadd(q_k(ATAN16[k].hi, ATAN16[k].lo, ATAN16[k].E), q_atan_small(w));
}
/* log2(x) for x > 0 finite (Q) */
static Q q_log2(Q x) {
    /* x = m * 2^E, m in [sqrt2/2, sqrt2) */
    int E = x.e;
    Q m = {0, 0, x.m};
    if (!qlt_mag(m, Q_SQRT2)) { m.e = -1; E += 1; }
    const Q z = qdiv(qsub(m, Q_ONE), qadd(m, Q_ONE));
    const Q ln = qmul(q_atanh(z), q_int(2));
    return qadd(q_int(E), qmul(ln, Q_L2E));
}
/* sin and cos of |r| <= ~pi/4 + epsilon */
static Q q_sin_small(Q r) {
    const Q r2 = qmul(r, r);
    Q sum = r, term = r;
    for (unsigned n = 1; n < 40; ++n) {
        term = qdivi(qdivi(qmul(term, r2), 2 * n), 2 * n + 1);
        if (!term.m) break;
        if (term.e < sum.e - 132) return qnudge(sum, term, n & 1);
        sum = (n & 1) ? qsub(sum, term) : qadd(sum, term);
    }
    return sum;
}
static Q q_cos_small(Q r) {
    const Q r2 = qmul(r, r);
    Q sum = Q_ONE, term = Q_ONE;
    for (unsigned n = 1; n < 40; ++n) {
        term = qdivi(qdivi(qmul(term, r2), 2 * n - 1), 2 * n);
        if (!term.m) break;
        if (term.e < sum.e - 132) return qnudge(sum, term, n & 1);
        sum = (n & 1) ? qsub(sum, term) : qadd(sum, term);
    }
    return sum;
}
/* Reduce |x| (finite, < 2^63) by the 66-bit pi/2 approximation: |x| = k * P66/2 + r, |r| <= P66/4.
 * Pi66 = 0x3.243F6A8885A308D3 (SDM Vol.1 8.3.8 "0.C90FDAA2 2168C234 C x 2^2"). */
static Q q_reduce(X80 a, unsigned* quad) {
    Q x = q_of(a);
    x.s = 0;
    *quad = 0;
    int E;
    uint64_t m;
    unpack(a, &E, &m);
    if (E < -1) return x; /* |x| < 0.5 < P/2 */
    /* X = |x| * 2^65 = m * 2^(E + 2), E <= 62 -> X < 2^128; Pi = Pi66 = pi/2 * 2^65 */
    const u128 PI66 = ((u128)0x3ull << 64) | 0x243F6A8885A308D3ull;
    const u128 X = (u128)m << (E + 2);
    u128 k = X / PI66, r = X % PI66;
    int neg = 0;
    if ((r << 1) > PI66 || ((r << 1) == PI66 && (k & 1))) { r = PI66 - r; k++; neg = 1; }
    *quad = (unsigned)(k & 3);
    return qnorm(neg, 127 - 65, r);
}

/* ---- instruction wrappers ----------------------------------------------------------------- */
static void set_c2(RecompCtx* c, int on) { c->fsw = (uint16_t)((c->fsw & ~X87_C2) | (on ? X87_C2 : 0)); }

/* One-operand prologue with NaN/unsupported/denormal screening; returns 1 to compute. */
static int trans1(RecompCtx* c, Env* v, X80* a, X80* r, int* ab) {
    if (!st0_operand(c, v, a)) return -1;
    return screen1(v, *a, r, ab);
}

void x87_f2xm1(RecompCtx* c) {
    Env v = env_of(c);
    X80 a, r;
    int ab;
    const int go = trans1(c, &v, &a, &r, &ab);
    if (go < 0) return;
    if (go) {
        const int k = xkind(a);
        if (k == K_ZERO) r = a;
        else if (k == K_INF) r = xsgn(a) ? mk(1, XB, 0x8000000000000000ull) : a;
        else {
            Q x = q_of(a);
            int E; uint64_t m;
            unpack(a, &E, &m);
            if (E == 0 && m == 0x8000000000000000ull) r = xsgn(a) ? mk(1, XB - 1, m) : mk(0, XB, m); /* +-1 exact */
            else if (E < 0) r = q_round(&v, q_expm1(qmul(x, Q_LN2)));
            else {
                /* |x| > 1 is outside the architectural domain (result undefined): 2^x - 1 evaluated
                 * as 2^i * 2^f - 1 so the value is still the mathematical one */
                Q ax = x;
                ax.s = 0;
                const long i = E >= 15 ? 32768 : (long)(m >> (63 - E));
                const Q f = qsub(ax, q_int(i));
                Q p = qadd(Q_ONE, q_expm1(qmul(f, Q_LN2)));
                p.e += (int)i;
                if (xsgn(a)) p = qdiv(Q_ONE, p);
                r = q_round(&v, qsub(p, Q_ONE));
            }
        }
    }
    if (!ab) wr(c, 0, r);
    commit(c, &v);
}

/* two-operand prologue (ST0 = x, ST1 = y; result to ST1 then pop) */
static int trans2(RecompCtx* c, Env* v, X80* x, X80* y) {
    if (!valid(c, 0) || !valid(c, 1)) {
        if (underflow(v)) { wr(c, 1, X_INDEF); pop(c); }
        commit(c, v);
        return 0;
    }
    *x = rd(c, 0);
    *y = rd(c, 1);
    return 1;
}
static void trans2_done(RecompCtx* c, Env* v, X80 r, int ab) {
    if (!ab) { wr(c, 1, r); pop(c); }
    commit(c, v);
}
/* NaN/unsupported/denormal screening of two operands; 0 = result decided (or aborted). */
static int screen2(Env* v, X80 x, X80 y, X80* r, int* ab) {
    const int kx = xkind(x), ky = xkind(y);
    *ab = 0;
    v->c1 = 0;
    if (kx == K_UNSUP || ky == K_UNSUP) { v->fl |= X87_IE; *r = X_INDEF; *ab = unmasked(v, X87_IE); return 0; }
    if (xisnan(kx) || xisnan(ky)) { *r = pick_nan(v, y, x); *ab = unmasked(v, v->fl & X87_IE); return 0; }
    if (kx == K_DEN || ky == K_DEN) {
        v->fl |= X87_DE;
        if (unmasked(v, X87_DE)) { *ab = 1; return 0; }
    }
    return 1;
}
static int invalid(Env* v, X80* r) { v->fl |= X87_IE; *r = X_INDEF; return unmasked(v, X87_IE); }

void x87_fyl2x(RecompCtx* c) {
    Env v = env_of(c);
    X80 x, y, r;
    int ab;
    if (!trans2(c, &v, &x, &y)) return;
    if (screen2(&v, x, y, &r, &ab)) {
        const int kx = xkind(x), ky = xkind(y), sy = xsgn(y);
        if (xsgn(x) && kx != K_ZERO) ab = invalid(&v, &r);            /* log of a negative number */
        else if (kx == K_ZERO) {
            if (ky == K_ZERO) ab = invalid(&v, &r);
            else if (ky == K_INF) r = xinf(!sy);
            else { v.fl |= X87_ZE; r = xinf(!sy); ab = unmasked(&v, X87_ZE); }
        } else if (kx == K_INF) {
            if (ky == K_ZERO) ab = invalid(&v, &r);
            else r = xinf(sy);
        } else {
            const Q l = q_log2(q_of(x));
            if (!l.m) { /* x == 1 */
                if (ky == K_INF) ab = invalid(&v, &r);
                else r = xzero(sy);
            } else if (ky == K_INF) r = xinf(sy ^ l.s);
            else if (ky == K_ZERO) r = xzero(sy ^ l.s);
            else r = q_round(&v, qmul(q_of(y), l));
        }
    }
    trans2_done(c, &v, r, ab);
}

void x87_fyl2xp1(RecompCtx* c) {
    Env v = env_of(c);
    X80 x, y, r;
    int ab;
    if (!trans2(c, &v, &x, &y)) return;
    if (screen2(&v, x, y, &r, &ab)) {
        const int kx = xkind(x), ky = xkind(y), sx = xsgn(x), sy = xsgn(y);
        if (kx == K_INF) {
            if (sx || ky == K_ZERO) ab = invalid(&v, &r);
            else r = xinf(sy);
        } else if (kx == K_ZERO) {
            if (ky == K_INF) ab = invalid(&v, &r);
            else r = xzero(sx ^ sy);
        } else {
            const Q xq = q_of(x);
            const Q xp1 = qadd(Q_ONE, xq);
            if (xp1.s && xp1.m) ab = invalid(&v, &r);                  /* x < -1 */
            else if (!xp1.m) {                                         /* x == -1: log2(0) */
                if (ky == K_ZERO) ab = invalid(&v, &r);
                else if (ky == K_INF) r = xinf(!sy);
                else { v.fl |= X87_ZE; r = xinf(!sy); ab = unmasked(&v, X87_ZE); }
            } else {
                const Q z = qdiv(xq, qadd(q_int(2), xq));
                const Q l = qmul(qmul(q_atanh(z), q_int(2)), Q_L2E);
                if (ky == K_INF) r = xinf(sy ^ sx);
                else if (ky == K_ZERO) r = xzero(sy ^ sx);
                else r = q_round(&v, qmul(q_of(y), l));
            }
        }
    }
    trans2_done(c, &v, r, ab);
}

void x87_fpatan(RecompCtx* c) {
    Env v = env_of(c);
    X80 x, y, r;
    int ab;
    if (!trans2(c, &v, &x, &y)) return;
    if (screen2(&v, x, y, &r, &ab)) {
        const int kx = xkind(x), ky = xkind(y), sx = xsgn(x), sy = xsgn(y);
        Q res;
        int exact_zero = 0;
        if (ky == K_ZERO) {
            if (!sx) { r = y; exact_zero = 1; }
            else res = Q_PI;
        } else if (ky == K_INF) {
            if (kx == K_INF) res = sx ? qmul(Q_PI4, q_int(3)) : Q_PI4;
            else res = Q_PI2;
        } else if (kx == K_INF) {
            if (!sx) { r = xzero(sy); exact_zero = 1; }
            else res = Q_PI;
        } else if (kx == K_ZERO) {
            res = Q_PI2;
        } else {
            Q ax = q_of(x), ay = q_of(y);
            ax.s = ay.s = 0;
            Q a;
            if (!qlt_mag(ax, ay)) a = q_atan01(qdiv(ay, ax));
            else a = qsub(Q_PI2, q_atan01(qdiv(ax, ay)));
            res = sx ? qsub(Q_PI, a) : a;
        }
        if (!exact_zero) {
            res.s = sy;
            r = q_round(&v, res);
        }
    }
    trans2_done(c, &v, r, ab);
}

/* FSIN / FCOS / FSINCOS / FPTAN. which: 0 sin, 1 cos, 2 sincos, 3 tan */
static void trig(RecompCtx* c, int which) {
    Env v = env_of(c);
    X80 a, r, r2 = X_INDEF;
    int ab;
    if (!valid(c, 0)) {
        if (underflow(&v)) {
            wr(c, 0, X_INDEF);
            if (which >= 2 && room(c)) { set_top(c, top_of(c) + 7); wr(c, 0, X_INDEF); }
        }
        commit(c, &v);
        set_c2(c, 0);
        return;
    }
    a = rd(c, 0);
    const int k = xkind(a);
    if (k != K_UNSUP && !xisnan(k) && k != K_INF && k != K_ZERO) {
        int E; uint64_t m;
        unpack(a, &E, &m);
        if (E >= 63) { set_c2(c, 1); return; } /* out of range: C2 = 1, ST0 unchanged, no exception */
    }
    const int push2 = which >= 2;
    r2 = X_INDEF;
    if (!screen1(&v, a, &r, &ab)) {
        r2 = r;
    } else if (k == K_INF) {
        ab = invalid(&v, &r);
        r2 = r;
    } else if (k == K_ZERO) {
        r = which == 1 ? mk(0, XB, 0x8000000000000000ull) : a; /* sin/tan(+-0) = +-0, cos(+-0) = 1 */
        r2 = mk(0, XB, 0x8000000000000000ull);                  /* FSINCOS: cos = 1; FPTAN: 1.0 */
    } else {
        unsigned quad;
        const Q red = q_reduce(a, &quad);
        const Q s = q_sin_small(red), co = q_cos_small(red);
        Q sv, cv;
        switch (quad) {
            case 0: sv = s; cv = co; break;
            case 1: sv = co; cv = qneg(s); break;
            case 2: sv = qneg(s); cv = qneg(co); break;
            default: sv = qneg(co); cv = s; break;
        }
        if (xsgn(a)) sv = qneg(sv);
        switch (which) {
            case 0: r = q_round(&v, sv); break;
            case 1: r = q_round(&v, cv); break;
            case 2: { Env t = v; r = q_round(&v, sv); r2 = q_round(&t, cv); v.fl |= t.fl; v.c1 = t.c1; break; }
            default: r = q_round(&v, qdiv(sv, cv)); r2 = mk(0, XB, 0x8000000000000000ull); break;
        }
    }
    if (ab) { commit(c, &v); return; }
    if (push2 && !room(c)) {
        v.fl |= X87_IE | X87_SF;
        v.c1 = 1;
        if (unmasked(&v, X87_IE)) { commit(c, &v); return; }
        r = r2 = X_INDEF;
    }
    if (which == 3 && !(push2 && r.se == X_INDEF.se && r.m == X_INDEF.m && (v.fl & X87_SF))) r2 = mk(0, XB, 0x8000000000000000ull); /* FPTAN pushes 1.0 */
    wr(c, 0, r);
    if (push2) { set_top(c, top_of(c) + 7); wr(c, 0, r2); }
    commit(c, &v);
    set_c2(c, 0);
}
void x87_fsin(RecompCtx* c) { trig(c, 0); }
void x87_fcos(RecompCtx* c) { trig(c, 1); }
void x87_fsincos(RecompCtx* c) { trig(c, 2); }
void x87_fptan(RecompCtx* c) { trig(c, 3); }
