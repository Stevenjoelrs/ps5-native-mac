/* x87_soft.inc — exact 80-bit extended arithmetic core (included by recomp_x87.c only).
 *
 * Values: X80 {m = 64-bit significand with explicit integer bit, se = sign<<15 | biased exponent}.
 * A finite nonzero operand is unpacked to (s, E, m) with m normalised (bit 63 set) and
 * value = m * 2^(E - 63); denormals and pseudo-denormals use the minimum exponent 1 - 16383.
 * Intermediate results are exact or carry a sticky bit, and are rounded exactly once by rnd(). */

typedef unsigned __int128 u128;
typedef struct { uint64_t m; uint16_t se; } X80;

#define XB 16383               /* exponent bias */
#define XEMIN (-16382)         /* minimum normal exponent (unbiased) */
#define XEMAX 16383            /* maximum finite exponent (unbiased) */
#define XREBIAS 24576          /* unmasked OE/UE re-bias (SDM Vol.1 8.5.4 / 8.5.5) */

static const X80 X_INDEF = {0xC000000000000000ull, 0xFFFF};

/* Per-instruction FP environment and the status it produces. */
typedef struct {
    uint16_t fcw;
    int rc;          /* 0 nearest-even, 1 down, 2 up, 3 chop */
    int prec;        /* 24, 53 or 64 */
    unsigned fl;     /* FSW exception bits raised (IE DE ZE OE UE PE SF) */
    int c1;          /* C1 value to deliver */
} Env;

static Env env_of(const RecompCtx* c) {
    Env v;
    v.fcw = c->fcw;
    v.rc = (c->fcw >> 10) & 3;
    const int pc = (c->fcw >> 8) & 3;
    v.prec = pc == 0 ? 24 : pc == 2 ? 53 : 64; /* PC=01 is reserved; it behaves as 64 bits */
    v.fl = 0;
    v.c1 = 0;
    return v;
}
static int unmasked(const Env* v, unsigned f) { return (f & ~v->fcw & 0x3Fu) != 0; }

enum { K_ZERO, K_NORM, K_DEN, K_INF, K_QNAN, K_SNAN, K_UNSUP };

static int xsgn(X80 a) { return a.se >> 15; }
static int xexp(X80 a) { return a.se & 0x7FFF; }
static int xkind(X80 a) {
    const int e = xexp(a);
    if (e == 0x7FFF) {
        if (!(a.m >> 63)) return K_UNSUP;           /* pseudo-infinity / pseudo-NaN */
        if (!(a.m << 1)) return K_INF;
        return (a.m >> 62) & 1 ? K_QNAN : K_SNAN;
    }
    if (e == 0) return a.m ? K_DEN : K_ZERO;        /* bit 63 set = pseudo-denormal, still DE */
    return a.m >> 63 ? K_NORM : K_UNSUP;            /* unnormal */
}
static int xisnan(int k) { return k == K_QNAN || k == K_SNAN; }
static X80 mk(int s, int e, uint64_t m) { X80 r = {m, (uint16_t)((s << 15) | e)}; return r; }
static X80 xinf(int s) { return mk(s, 0x7FFF, 0x8000000000000000ull); }
static X80 xzero(int s) { return mk(s, 0, 0); }
static X80 xquiet(X80 a) { a.m |= 0x4000000000000000ull; return a; }

/* finite nonzero (normal, denormal, pseudo-denormal) -> normalised exponent and significand */
static void unpack(X80 a, int* E, uint64_t* m) {
    int e = xexp(a);
    uint64_t mm = a.m;
    int EE = (e ? e : 1) - XB;
    const int lz = __builtin_clzll(mm);
    mm <<= lz;
    *E = EE - lz;
    *m = mm;
}

static int clz128(u128 x) {
    const uint64_t hi = (uint64_t)(x >> 64);
    return hi ? __builtin_clzll(hi) : 64 + __builtin_clzll((uint64_t)x);
}

/* x87 two-NaN rule (SDM Vol.1 Table 4-7; QEMU float_2nan_prop_x87): SNaN+QNaN -> the QNaN;
 * two of a kind -> larger significand, equal -> the positive one; result quieted. IE for any SNaN. */
static X80 pick_nan(Env* v, X80 a, X80 b) {
    const int ka = xkind(a), kb = xkind(b);
    if (ka == K_SNAN || kb == K_SNAN) v->fl |= X87_IE;
    if (!xisnan(ka)) return xquiet(b);
    if (!xisnan(kb)) return xquiet(a);
    if (ka == K_QNAN && kb == K_SNAN) return xquiet(a);
    if (kb == K_QNAN && ka == K_SNAN) return xquiet(b);
    const uint64_t ma = a.m & 0x7FFFFFFFFFFFFFFFull, mb = b.m & 0x7FFFFFFFFFFFFFFFull;
    if (ma > mb) return xquiet(a);
    if (mb > ma) return xquiet(b);
    return xquiet(a.se < b.se ? a : b);
}

/* Rounding increment for the kept integer `keep` with discarded part rem (+sticky) where half is
 * the weight of the first discarded bit; half_above: every discarded bit is below half (shift
 * beyond the operand). */
static int rinc(int rc, int s, u128 keep, u128 rem, u128 half, int sticky, int half_above) {
    if (rem == 0 && !sticky) return 0;
    switch (rc) {
        case 0:
            if (half_above) return 0;
            if (rem > half) return 1;
            if (rem < half) return 0;
            return sticky ? 1 : (int)(keep & 1);
        case 1: return s;
        case 2: return !s;
        default: return 0;
    }
}
/* Shift sig right by sh (>= 1) and round: returns the rounded integer, sets *inx / *up. */
static u128 shround(int rc, int s, u128 sig, int sticky, int sh, int* inx, int* up) {
    u128 keep, rem, half;
    int above = 0;
    if (sh >= 129) { keep = 0; rem = sig; half = 0; above = 1; }
    else if (sh == 128) { keep = 0; rem = sig; half = (u128)1 << 127; }
    else { keep = sig >> sh; rem = sig & (((u128)1 << sh) - 1); half = (u128)1 << (sh - 1); }
    *inx = rem != 0 || sticky;
    *up = rinc(rc, s, keep, rem, half, sticky, above);
    return keep + (u128)*up;
}

/* Round sign s, value sig * 2^(E - 127) (sig != 0, bit 127 set, `sticky` = nonzero bits below)
 * to `prec` significant bits in the format (emin, emax), x87 masked/unmasked rules.
 * Output: *r and *q with result = r * 2^q (r < 2^prec, r == 0 possible), or a return code:
 *   0 finite result in (r, q); 1 overflow to infinity; 2 overflow to largest finite (in r, q);
 *   3 unmasked OE/UE with a memory destination (store suppressed, flags set).
 * `reg`: register destination (unmasked OE/UE deliver the re-biased result: *q is adjusted, the
 * caller packs it without range checks). */
static int rnd(Env* v, int s, int E, u128 sig, int sticky, int prec, int emin, int emax, int reg, u128* r, int* q) {
    int inx, up;
    /* unbounded-exponent rounding: decides tininess (after rounding) and overflow */
    u128 rr = shround(v->rc, s, sig, sticky, 128 - prec, &inx, &up);
    int E2 = E;
    if (rr >> prec) { rr >>= 1; E2++; }
    if (E2 > emax) {
        if (!unmasked(v, X87_OE)) {
            v->fl |= X87_OE | X87_PE;
            const int toinf = v->rc == 0 || (v->rc == 1 && s) || (v->rc == 2 && !s);
            v->c1 = toinf;
            if (toinf) return 1;
            *r = ((u128)1 << prec) - 1;
            *q = emax - (prec - 1);
            return 2;
        }
        v->fl |= X87_OE | (inx ? X87_PE : 0);
        v->c1 = up;
        if (!reg) return 3;
        *r = rr;
        *q = E2 - XREBIAS - (prec - 1);
        return 0;
    }
    const int tiny = E2 < emin;
    if (tiny && unmasked(v, X87_UE)) {
        v->fl |= X87_UE | (inx ? X87_PE : 0);
        v->c1 = up;
        if (!reg) return 3;
        *r = rr;
        *q = E2 + XREBIAS - (prec - 1);
        return 0;
    }
    if (E < emin) {
        /* denormal: quantum 2^(emin - prec + 1) */
        rr = shround(v->rc, s, sig, sticky, 128 - prec + (emin - E), &inx, &up);
        *r = rr;
        *q = emin - (prec - 1);
        if (inx) v->fl |= X87_PE | (tiny ? X87_UE : 0);
        v->c1 = up;
        return 0;
    }
    if (inx) v->fl |= X87_PE;
    v->c1 = up;
    *r = rr;
    *q = E2 - (prec - 1);
    return 0;
}

/* Pack r * 2^q (from rnd with the extended range) into X80. Values below the normal range become
 * denormals of quantum 2^(XEMIN-63); re-biased values are packed as-is. A re-biased (unmasked UE)
 * value can still lie below the denormal quantum (FSCALE by a huge negative ST1): sh < 0, the
 * significand is shifted right and chopped, 0 when nothing is left (defined for every sh, review
 * RC-3 #6; a 128-bit shift by >= 128 or by a negative count was undefined behaviour). */
static X80 pack80(int s, u128 r, int q) {
    if (r == 0) return xzero(s);
    const int msb = 127 - clz128(r);
    const int E = q + msb;
    if (E >= XEMIN) {
        uint64_t m = (uint64_t)(msb >= 63 ? r >> (msb - 63) : r << (63 - msb));
        int e = E + XB;
        if (e >= 0x7FFF) return xinf(s); /* unmasked re-bias still out of range */
        if (e <= 0) return xzero(s);
        return mk(s, e, m);
    }
    const int sh = q - (XEMIN - 63);       /* < 63 - msb here, so a left shift keeps r below 2^63 */
    if (sh >= 0) return mk(s, 0, (uint64_t)(r << sh));
    return mk(s, 0, -sh >= 128 ? 0 : (uint64_t)(r >> -sh));
}

/* Round an exact value (s, E, sig, sticky) to the extended format at precision prec. */
static X80 round80(Env* v, int s, int E, u128 sig, int sticky, int prec) {
    u128 r;
    int q;
    switch (rnd(v, s, E, sig, sticky, prec, XEMIN, XEMAX, 1, &r, &q)) {
        case 1: return xinf(s);
        default: return pack80(s, r, q);
    }
}

/* ---- conversions -------------------------------------------------------------------------- */
/* IEEE binary32/64 -> X80 exactly. SNaN keeps signalling (callers decide on IE); `den` set for a
 * denormal source. */
static X80 from_ieee(uint64_t bits, int mbits, int ebits, int* den) {
    const int s = (int)(bits >> (mbits + ebits)) & 1;
    const int emask = (1 << ebits) - 1, bias = emask >> 1;
    const int e = (int)(bits >> mbits) & emask;
    const uint64_t f = bits & ((1ull << mbits) - 1);
    *den = 0;
    if (e == emask) {
        if (!f) return xinf(s);
        return mk(s, 0x7FFF, 0x8000000000000000ull | (f << (63 - mbits)));
    }
    if (e == 0) {
        if (!f) return xzero(s);
        *den = 1;
        const int lz = __builtin_clzll(f);
        const int E = (1 - bias) - mbits + (63 - lz);
        return mk(s, E + XB, f << lz);
    }
    return mk(s, e - bias + XB, (0x8000000000000000ull | (f << (63 - mbits))));
}

/* X80 -> binary32/64 under RC with x87 flags. Returns 0 and the bits, or 3 = store suppressed
 * (unmasked exception). */
static int to_ieee(Env* v, X80 a, int mbits, int ebits, uint64_t* out) {
    const int k = xkind(a), s = xsgn(a);
    const int emask = (1 << ebits) - 1, bias = emask >> 1;
    const uint64_t sbit = (uint64_t)s << (mbits + ebits);
    const uint64_t inf = sbit | ((uint64_t)emask << mbits);
    v->c1 = 0;
    if (k == K_UNSUP) {
        v->fl |= X87_IE;
        if (unmasked(v, X87_IE)) return 3;
        *out = ((uint64_t)1 << (mbits + ebits)) | ((uint64_t)emask << mbits) | (1ull << (mbits - 1));
        return 0;
    }
    if (xisnan(k)) {
        if (k == K_SNAN) {
            v->fl |= X87_IE;
            if (unmasked(v, X87_IE)) return 3;
        }
        *out = inf | (1ull << (mbits - 1)) | ((a.m & 0x3FFFFFFFFFFFFFFFull) >> (63 - mbits));
        return 0;
    }
    if (k == K_INF) { *out = inf; return 0; }
    if (k == K_ZERO) { *out = sbit; return 0; }
    /* a denormal (or pseudo-denormal) source raises no DE: SDM Vol.2 FST/FSTP lists only #IS #IA #U
     * #O #P (review RC-3 #2); it is always tiny for m32/m64 and goes through #U below */
    int E;
    uint64_t m;
    unpack(a, &E, &m);
    u128 r;
    int q;
    const int emin = 1 - bias, emax = bias, prec = mbits + 1;
    switch (rnd(v, s, E, (u128)m << 64, 0, prec, emin, emax, 0, &r, &q)) {
        case 3: return 3;
        case 1: *out = inf; return 0;
        default: break;
    }
    if (r == 0) { *out = sbit; return 0; }
    /* r * 2^q: normal when r has prec bits (q >= emin - mbits), else denormal (q == emin - mbits) */
    if (r >> mbits) {
        const int Eb = q + mbits; /* exponent of the leading bit */
        *out = sbit | ((uint64_t)(Eb + bias) << mbits) | ((uint64_t)r & ((1ull << mbits) - 1));
    } else {
        *out = sbit | (uint64_t)r; /* denormal: q == emin - mbits */
    }
    return 0;
}

static X80 from_int(int64_t iv) {
    if (iv == 0) return xzero(0);
    const int s = iv < 0;
    const uint64_t mag = s ? 0 - (uint64_t)iv : (uint64_t)iv;
    const int lz = __builtin_clzll(mag);
    return mk(s, 63 - lz + XB, mag << lz);
}

/* Round |a| (finite) to an integer magnitude under rc (or chop). Returns 0 on success with the
 * magnitude in *mag (fits 64 bits), 1 when |a| >= 2^64 after rounding. */
static int round_int_mag(int rc, X80 a, uint64_t* mag, int* inx, int* up) {
    *inx = *up = 0;
    if (xkind(a) == K_ZERO) { *mag = 0; return 0; }
    int E;
    uint64_t m;
    unpack(a, &E, &m);
    if (E >= 64) return 1;
    if (E == 63) { *mag = m; return 0; }
    const int sh = 63 - E; /* >= 1 */
    u128 rr = shround(rc, xsgn(a), (u128)m, 0, sh, inx, up);
    if (rr >> 64) return 1;
    *mag = (uint64_t)rr;
    return 0;
}

/* ---- arithmetic on finite operands (exact, rounded once) --------------------------------- */
static X80 add_core(Env* v, X80 a, X80 b, int prec) {
    const int ka = xkind(a), kb = xkind(b);
    const int sa = xsgn(a), sb = xsgn(b);
    if (ka == K_ZERO && kb == K_ZERO) return xzero(sa == sb ? sa : v->rc == 1);
    if (kb == K_ZERO || ka == K_ZERO) {
        X80 x = kb == K_ZERO ? a : b;
        int E;
        uint64_t m;
        unpack(x, &E, &m);
        return round80(v, xsgn(x), E, (u128)m << 64, 0, prec);
    }
    int Ea, Eb;
    uint64_t ma, mb;
    unpack(a, &Ea, &ma);
    unpack(b, &Eb, &mb);
    int s = sa;
    u128 A = (u128)ma << 62, B = (u128)mb << 62; /* MSB at bit 125 */
    if (Eb > Ea || (Eb == Ea && mb > ma)) {
        u128 t = A; A = B; B = t;
        int te = Ea; Ea = Eb; Eb = te;
        s = sb;
    }
    const int d = Ea - Eb;
    if (d) B = d >= 127 ? (u128)(B != 0) : (B >> d) | (u128)((B & (((u128)1 << d) - 1)) != 0);
    u128 S = sa == sb ? A + B : A - B;
    if (S == 0) return xzero(v->rc == 1);
    const int lz = clz128(S);
    return round80(v, s, Ea + 2 - lz, S << lz, 0, prec);
}

static X80 mul_core(Env* v, X80 a, X80 b, int prec) {
    const int s = xsgn(a) ^ xsgn(b);
    if (xkind(a) == K_ZERO || xkind(b) == K_ZERO) return xzero(s);
    int Ea, Eb;
    uint64_t ma, mb;
    unpack(a, &Ea, &ma);
    unpack(b, &Eb, &mb);
    u128 P = (u128)ma * mb;
    const int lz = clz128(P);
    return round80(v, s, Ea + Eb + 1 - lz, P << lz, 0, prec);
}

/* a / b, b finite nonzero */
static X80 div_core(Env* v, X80 a, X80 b, int prec) {
    const int s = xsgn(a) ^ xsgn(b);
    if (xkind(a) == K_ZERO) return xzero(s);
    int Ea, Eb;
    uint64_t ma, mb;
    unpack(a, &Ea, &ma);
    unpack(b, &Eb, &mb);
    const u128 n1 = (u128)ma << 63;
    const u128 hi = n1 / mb, r1 = n1 % mb;
    const u128 n2 = r1 << 63;
    const u128 lo = n2 / mb, r2 = n2 % mb;
    const u128 Q = (hi << 63) | lo;
    const int lz = clz128(Q);
    return round80(v, s, Ea - Eb + 1 - lz, Q << lz, r2 != 0, prec);
}

/* sqrt of a finite positive nonzero value */
static X80 sqrt_core(Env* v, X80 a, int prec) {
    int E;
    uint64_t m;
    unpack(a, &E, &m);
    /* value = m * 2^(E-63) = M * 2^(2k), N = M * 2^134 (136 bits), root R = floor(sqrt(N)) has 68 bits */
    const int odd = E & 1;
    const int k = (E - odd) / 2;
    const int sh = odd ? 72 : 71;
    u128 rem = 0, root = 0;
    for (int j = 135; j >= 1; j -= 2) {
        unsigned b2 = 0;
        for (int t = 0; t < 2; ++t) {
            const int bit = j - t;
            const unsigned bv = (bit >= sh && bit - sh < 64) ? (unsigned)((m >> (bit - sh)) & 1) : 0;
            b2 = (b2 << 1) | bv;
        }
        rem = (rem << 2) | b2;
        const u128 trial = (root << 2) | 1;
        if (rem >= trial) { rem -= trial; root = (root << 1) | 1; }
        else root <<= 1;
    }
    /* root has its MSB at bit 67 and value root * 2^(k - 67) */
    return round80(v, 0, k, root << 60, rem != 0, prec);
}

/* -1 less, 0 equal, 1 greater (both ordered: finite or infinite) */
static int cmp_ord(X80 a, X80 b) {
    const int ka = xkind(a), kb = xkind(b);
    const int za = ka == K_ZERO, zb = kb == K_ZERO;
    if (za && zb) return 0;
    const int sa = xsgn(a), sb = xsgn(b);
    if (za) return sb ? 1 : -1;
    if (zb) return sa ? -1 : 1;
    if (sa != sb) return sa ? -1 : 1;
    int r;
    if (ka == K_INF || kb == K_INF) {
        r = (ka == K_INF) - (kb == K_INF);
    } else {
        int Ea, Eb;
        uint64_t ma, mb;
        unpack(a, &Ea, &ma);
        unpack(b, &Eb, &mb);
        r = Ea != Eb ? (Ea > Eb ? 1 : -1) : ma != mb ? (ma > mb ? 1 : -1) : 0;
    }
    return sa ? -r : r;
}
