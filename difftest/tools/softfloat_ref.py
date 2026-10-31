"""softfloat_ref.py — exact IEEE-754 reference arithmetic built on Python Fractions,
following x86 conventions (SSE NaN propagation, the real-indefinite default NaN,
MXCSR rounding control, DAZ). It is used only by the review pass (refmodel.py)
to re-derive the golden results independently of QEMU.

Formats: F16 (10/5), F32 (23/8), F64 (52/11).
Rounding: 0 = nearest-even, 1 = down (-inf), 2 = up (+inf), 3 = toward zero (MXCSR.RC encoding).
"""
from fractions import Fraction
from math import isqrt

FMT = {16: (10, 5), 32: (23, 8), 64: (52, 11)}


def params(w):
    m, e = FMT[w]
    bias = (1 << (e - 1)) - 1
    return m, e, bias


def decode(bits, w, daz=False):
    """-> (kind, sign, value) kind in num/inf/qnan/snan; value Fraction for num."""
    m, e, bias = params(w)
    sign = bits >> (w - 1) & 1
    ex = (bits >> m) & ((1 << e) - 1)
    man = bits & ((1 << m) - 1)
    if ex == (1 << e) - 1:
        if man == 0:
            return ("inf", sign, None)
        return ("qnan" if man >> (m - 1) & 1 else "snan", sign, None)
    if ex == 0:
        if daz or man == 0:
            return ("num", sign, Fraction(0))
        v = Fraction(man, 1 << m) * Fraction(2) ** (1 - bias)
    else:
        v = Fraction((1 << m) | man, 1 << m) * Fraction(2) ** (ex - bias)
    return ("num", sign, -v if sign else v)


def quiet(bits, w):
    m = FMT[w][0]
    return bits | (1 << (m - 1))


def default_nan(w):
    m, e, _ = params(w)
    return (1 << (w - 1)) | (((1 << e) - 1) << m) | (1 << (m - 1))


def inf_bits(w, sign):
    m, e, _ = params(w)
    return (sign << (w - 1)) | (((1 << e) - 1) << m)


def max_bits(w, sign):
    m, e, _ = params(w)
    return (sign << (w - 1)) | ((((1 << e) - 2) << m) | ((1 << m) - 1))


def ilog2(v):
    """floor(log2(v)) for a positive Fraction."""
    e = v.numerator.bit_length() - v.denominator.bit_length()
    while Fraction(2) ** e > v:
        e -= 1
    while Fraction(2) ** (e + 1) <= v:
        e += 1
    return e


def round_int(q, rc, neg):
    """Round a non-negative Fraction q to an integer, sign of value given by neg."""
    fl = q.numerator // q.denominator
    rem = q - fl
    if rem == 0:
        return fl
    if rc == 0:
        if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and fl & 1):
            return fl + 1
        return fl
    if rc == 3:
        return fl
    if rc == 1:          # toward -inf
        return fl + 1 if neg else fl
    return fl if neg else fl + 1


def encode(x, w, rc=0, zero_sign=0):
    """Round exact Fraction x to format w. zero_sign applies when x == 0."""
    m, e, bias = params(w)
    if x == 0:
        return zero_sign << (w - 1)
    neg = x < 0
    ax = -x if neg else x
    sign = 1 if neg else 0
    emin = 1 - bias
    # exponent of ax
    ex = ilog2(ax)
    qe = max(ex, emin) - m
    quantum = Fraction(2) ** qe
    q = round_int(ax / quantum, rc, neg)
    val = q * quantum
    emax = bias
    if val >= Fraction(2) ** (emax + 1):
        if rc == 0 or (rc == 1 and neg) or (rc == 2 and not neg):
            return inf_bits(w, sign)
        return max_bits(w, sign)
    if val == 0:
        return sign << (w - 1)
    if val < Fraction(2) ** emin:
        return (sign << (w - 1)) | q              # denormal: q < 2^m
    e2 = ilog2(val)
    mant = val / Fraction(2) ** e2 * (1 << m) - (1 << m)
    assert mant.denominator == 1
    return (sign << (w - 1)) | ((e2 + bias) << m) | int(mant)


def is_nan(d):
    return d[0] in ("qnan", "snan")


def nan_prop(a_bits, b_bits, w, da, db):
    """SSE rule: first source NaN (quieted) wins, else second."""
    if is_nan(da):
        return quiet(a_bits, w)
    return quiet(b_bits, w)


def val_of(d):
    return d[2]


def arith(op, a_bits, b_bits, w, rc=0, daz=False):
    """op in add/sub/mul/div. Returns result bits (x86 SSE semantics)."""
    da, db = decode(a_bits, w, daz), decode(b_bits, w, daz)
    if is_nan(da) or is_nan(db):
        return nan_prop(a_bits, b_bits, w, da, db)
    sa, sb = da[1], db[1]
    if op == "sub":
        db = (db[0], sb ^ 1, -db[2] if db[2] is not None else None)
        sb ^= 1
        op = "add"
    if op == "add":
        if da[0] == "inf" and db[0] == "inf":
            return inf_bits(w, sa) if sa == sb else default_nan(w)
        if da[0] == "inf":
            return inf_bits(w, sa)
        if db[0] == "inf":
            return inf_bits(w, sb)
        x = da[2] + db[2]
        if x == 0:
            if da[2] == 0 and db[2] == 0:          # (+-0) + (+-0)
                zs = sa if sa == sb else (1 if rc == 1 else 0)
            else:                                  # exact cancellation
                zs = 1 if rc == 1 else 0
            return zs << (w - 1)
        return encode(x, w, rc)
    if op == "mul":
        s = sa ^ sb
        if da[0] == "inf" or db[0] == "inf":
            other = db if da[0] == "inf" else da
            if other[0] == "num" and other[2] == 0:
                return default_nan(w)
            return inf_bits(w, s)
        return encode(da[2] * db[2], w, rc, zero_sign=s)
    if op == "div":
        s = sa ^ sb
        if da[0] == "inf":
            return default_nan(w) if db[0] == "inf" else inf_bits(w, s)
        if db[0] == "inf":
            return s << (w - 1)
        if db[2] == 0:
            return default_nan(w) if da[2] == 0 else inf_bits(w, s)
        return encode(da[2] / db[2], w, rc, zero_sign=s)
    raise ValueError(op)


def sqrt(a_bits, w, rc=0, daz=False):
    da = decode(a_bits, w, daz)
    if is_nan(da):
        return quiet(a_bits, w)
    if da[0] == "inf":
        return default_nan(w) if da[1] else a_bits
    v = da[2]
    if v == 0:
        return da[1] << (w - 1)
    if v < 0:
        return default_nan(w)
    m = FMT[w][0]
    # exact enough: compute floor(sqrt(v * 2^(2k))) with a sticky bit
    k = 2 * (m + 8) + max(0, -(v.numerator.bit_length() - v.denominator.bit_length()))
    scaled = v * Fraction(4) ** k
    n = scaled.numerator // scaled.denominator
    r = isqrt(n)
    exact = (r * r == n) and (scaled.denominator == 1)
    approx = Fraction(r, 2 ** k)
    if not exact:
        approx += Fraction(1, 2 ** (k + 1))      # sticky: strictly between r and r+1
    return encode(approx, w, rc)


def minmax(op, a_bits, b_bits, w, daz=False):
    da, db = decode(a_bits, w, daz), decode(b_bits, w, daz)
    if is_nan(da) or is_nan(db):
        return b_bits
    va = da[2] if da[0] == "num" else (Fraction(-1, 1) * 10 ** 400 if da[1] else Fraction(10) ** 400)
    vb = db[2] if db[0] == "num" else (Fraction(-1, 1) * 10 ** 400 if db[1] else Fraction(10) ** 400)
    if op == "min":
        return a_bits if va < vb else b_bits
    return a_bits if va > vb else b_bits


def fma(a_bits, b_bits, c_bits, w, neg_prod=False, neg_c=False, rc=0, daz=False):
    """round(±(a*b) ± c); returns None when any input is NaN (precedence not modelled)."""
    da, db, dc = decode(a_bits, w, daz), decode(b_bits, w, daz), decode(c_bits, w, daz)
    if is_nan(da) or is_nan(db) or is_nan(dc):
        return None
    ps = da[1] ^ db[1] ^ (1 if neg_prod else 0)
    cs = dc[1] ^ (1 if neg_c else 0)
    pinf = da[0] == "inf" or db[0] == "inf"
    if pinf:
        other = db if da[0] == "inf" else da
        if other[0] == "num" and other[2] == 0:
            return default_nan(w)
        if dc[0] == "inf" and cs != ps:
            return default_nan(w)
        return inf_bits(w, ps)
    if dc[0] == "inf":
        return inf_bits(w, cs)
    p = da[2] * db[2] * (-1 if neg_prod else 1)
    c = dc[2] * (-1 if neg_c else 1)
    x = p + c
    if x == 0:
        if p == 0 and c == 0:
            return (ps if ps == cs else (1 if rc == 1 else 0)) << (w - 1)
        return (1 if rc == 1 else 0) << (w - 1)
    return encode(x, w, rc)


def convert(bits, w_from, w_to, rc=0, daz=False):
    d = decode(bits, w_from, daz)
    m_from, m_to = FMT[w_from][0], FMT[w_to][0]
    if is_nan(d):
        payload = bits & ((1 << m_from) - 1)
        if m_to >= m_from:
            payload <<= (m_to - m_from)
        else:
            payload >>= (m_from - m_to)
        return quiet(inf_bits(w_to, d[1]) | payload, w_to)
    if d[0] == "inf":
        return inf_bits(w_to, d[1])
    return encode(d[2], w_to, rc, zero_sign=d[1])


def to_int(bits, w, iw, rc=0, truncate=False, daz=False):
    d = decode(bits, w, daz)
    indef = 1 << (iw - 1)
    if d[0] != "num":
        return indef
    v = d[2]
    if truncate:
        r = int(v)        # toward zero
    else:
        neg = v < 0
        r = round_int(-v if neg else v, rc, neg)
        r = -r if neg else r
    if not (-(1 << (iw - 1)) <= r < (1 << (iw - 1))):
        return indef
    return r & ((1 << iw) - 1)


def from_int(v, w, rc=0):
    return encode(Fraction(v), w, rc)
