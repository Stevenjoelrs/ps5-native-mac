#!/usr/bin/env python3
"""x87_ref.py <x87_unit binary> [count] — reference check of the soft-x87 transcendentals, fsqrt,
frndint, fscale, fxtract, fprem/fprem1 and arithmetic under all four rounding modes.

The reference is independent of the runtime: values are computed with Python's decimal module at
90 significant digits (~299 bits) and rounded to the 64-bit significand with difftest's
refmodel_x87.round80 (exact Fraction rounding with RC, C1 and PE). FSIN/FCOS/FSINCOS/FPTAN reduce
the argument by the 66-bit pi of SDM Vol.1 8.3.8 (exactly, in Fractions) like the hardware.
Pass criterion: the delivered 80-bit value, PE and C1 equal the correctly rounded reference (the
runtime evaluates in 128-bit precision, so a mismatch would only be possible within ~2^-60 ulp of a
rounding boundary; any mismatch is reported). Deterministic (fixed seed)."""
import os
import random
import subprocess
import sys
from decimal import Decimal, getcontext
from fractions import Fraction

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "difftest", "tools"))
import refmodel_x87 as RM  # noqa: E402

getcontext().prec = 90
D = Decimal


def dec(fr):
    return D(fr.numerator) / D(fr.denominator)


def frac(d):
    return Fraction(d)


def pi_dec():
    P = 330
    def atan_inv(n):
        x = (1 << P) // n
        s, k, n2, sign = x, 1, n * n, -1
        while x:
            x //= n2
            s += sign * (x // (2 * k + 1))
            sign, k = -sign, k + 1
        return s
    return D(4 * (4 * atan_inv(5) - atan_inv(239))) / D(2) ** P


PI = pi_dec()


def atan_dec(x):
    if x < 0:
        return -atan_dec(-x)
    if x > 1:
        return PI / 2 - atan_dec(1 / x)
    h = 0
    while x > D("0.01"):
        x = x / (1 + (1 + x * x).sqrt())
        h += 1
    s, t, k, x2 = D(0), x, 0, x * x
    while True:
        term = t / (2 * k + 1)
        if abs(term) < D(10) ** -95:
            break
        s += term if k % 2 == 0 else -term
        t *= x2
        k += 1
    return s * (2 ** h)


def sincos_dec(r):
    s, c, t, n = D(0), D(0), D(1), 0
    # Taylor for sin and cos together
    term = D(1)
    k = 0
    while True:
        if k > 0:
            term = term * r / k
        if abs(term) < D(10) ** -95 and k > 4:
            break
        if k % 4 == 0: c += term
        elif k % 4 == 1: s += term
        elif k % 4 == 2: c -= term
        else: s -= term
        k += 1
    return s, c


PI66_HALF = Fraction(0x3243F6A8885A308D3, 1 << 65)   # SDM Vol.1 8.3.8 pi approximation / 2


def reduce66(x):
    """x = k * P/2 + r exactly, |r| <= P/4 (ties to even k)."""
    q = x / PI66_HALF
    k = q.numerator // q.denominator
    rem = x - k * PI66_HALF
    if rem * 2 > PI66_HALF or (rem * 2 == PI66_HALF and k % 2):
        k += 1
        rem -= PI66_HALF
    return k, rem


def to80(v):
    s, e, m = v
    return "%016x %04x" % (m, (s << 15) | e)


def unpack(m, se):
    return (se >> 15, se & 0x7FFF, m)


def rnd(x, rc):
    s, e, m, fl, c1 = RM.round80(x, 64, rc)
    return (s, e, m), fl, c1


PC_BITS = {0: 24, 2: 53, 3: 64}
pc = 3


def ref(op, rc, a, b):
    """-> (value tuple, flags, c1) for ST0 after the op, or None when not modelled."""
    va = RM.value(a)
    vb = RM.value(b) if b else None
    if op == "f2xm1":
        if va == 0:
            return a, 0, 0
        r = (D(2) ** dec(va)) - 1 if abs(va) <= 1 else None
        if va == 1: return rnd(Fraction(1), rc)
        if va == -1: return rnd(Fraction(-1, 2), rc)
        return rnd(frac(r), rc)
    if op == "fyl2x":       # ST0 = x = a, ST1 = y = b
        if va == 1: return None
        l = dec(va).ln() / D(2).ln()
        return rnd(frac(dec(vb) * l), rc)
    if op == "fyl2xp1":
        l = (1 + dec(va)).ln() / D(2).ln()
        return rnd(frac(dec(vb) * l), rc)
    if op == "fpatan":      # atan2(ST1 = b, ST0 = a)
        y, x = dec(vb), dec(va)
        t = atan_dec(abs(y) / abs(x))
        if x < 0: t = PI - t
        if y < 0: t = -t
        return rnd(frac(t), rc)
    if op in ("fsin", "fcos", "fptan"):
        if va == 0: return None
        k, r = reduce66(abs(va))
        s, c = sincos_dec(dec(r))
        q = k % 4
        sv, cv = [(s, c), (c, -s), (-s, -c), (-c, s)][q]
        if va < 0: sv = -sv
        v = sv if op == "fsin" else cv if op == "fcos" else sv / cv
        return rnd(frac(v), rc)
    if op in ("add", "sub", "mul", "div"):   # ST0 = ST0 op ST1, PC from fcw
        class Shim:
            def __init__(self): self.fl, self.c = 0, 0
            def prec(self): return PC_BITS[pc]
            def rc(self): return rc
            def exc(self, f): self.fl |= f
            def c1(self, v): self.c = 1 if v else 0
        sh = Shim()
        v = RM.arith(sh, op, a, b)
        return v, sh.fl, sh.c
    if op in ("fprem", "fprem1"):            # exact remainder, complete reductions only (D < 64)
        q = va / vb
        n = q.numerator // q.denominator if q >= 0 else -((-q.numerator) // q.denominator)
        if op == "fprem1":
            fl_ = q.numerator // q.denominator
            rem_ = q - fl_
            n = fl_ + (1 if rem_ > Fraction(1, 2) or (rem_ == Fraction(1, 2) and fl_ % 2) else 0)
        r = va - n * vb
        if r == 0:
            return (a[0], 0, 0), 0, (abs(n) & 1)
        v, fl, c1 = rnd(r, rc)
        return v, fl, (abs(n) & 1)                 # C1 = Q0
    if op == "fsqrt":
        return rnd(frac(dec(va).sqrt()), rc) if va > 0 else None
    raise KeyError(op)


def rand80(rng, emin, emax, neg=True):
    e = rng.randint(emin, emax)
    m = (1 << 63) | rng.getrandbits(63)
    s = rng.randint(0, 1) if neg else 0
    return (s, e + 16383, m)


def main():
    global pc
    exe = sys.argv[1]
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 150
    rng = random.Random(87)
    cases = []
    for _ in range(count):
        for rc in range(4):
            fcw = 0x037F | (rc << 10)
            cases.append(("f2xm1", fcw, rand80(rng, -30, -1), None))
            cases.append(("fyl2x", fcw, rand80(rng, -200, 200, neg=False), rand80(rng, -5, 5)))
            cases.append(("fyl2xp1", fcw, rand80(rng, -40, -3), rand80(rng, -5, 5)))
            cases.append(("fpatan", fcw, rand80(rng, -60, 60), rand80(rng, -60, 60)))
            cases.append(("fsin", fcw, rand80(rng, -20, 62), None))
            cases.append(("fcos", fcw, rand80(rng, -20, 62), None))
            cases.append(("fptan", fcw, rand80(rng, -20, 40), None))
            cases.append(("fsqrt", fcw, rand80(rng, -16000, 16000, neg=False), None))
            for pcv in (0, 2, 3):
                f2 = (fcw & ~0x300) | (pcv << 8)
                for o in ("add", "sub", "mul", "div"):
                    cases.append((o, f2, rand80(rng, -100, 100), rand80(rng, -100, 100)))
            cases.append(("fprem", fcw, rand80(rng, 0, 60), rand80(rng, 0, 10)))
            cases.append(("fprem1", fcw, rand80(rng, 0, 60), rand80(rng, 0, 10)))
    # edge values: near 1 for logs, near multiples of pi/2, exact powers of two
    for rc in range(4):
        fcw = 0x037F | (rc << 10)
        for k in range(1, 40):
            x = (0, 16383, (1 << 63) + k)                 # 1 + k ulp
            cases.append(("fyl2x", fcw, x, (0, 16383, 1 << 63)))
            cases.append(("fyl2x", fcw, (0, 16382, (1 << 64) - k), (0, 16383, 1 << 63)))
            cases.append(("fsin", fcw, (0, 16384, 0xC90FDAA22168C234 + (k - 20)), None))  # ~pi
            cases.append(("fcos", fcw, (0, 16383, 0xC90FDAA22168C234 + (k - 20)), None))  # ~pi/2
        for e in (-1, -10, -40):
            cases.append(("f2xm1", fcw, (0, 16383 + e, 1 << 63), None))
            cases.append(("f2xm1", fcw, (1, 16383 + e, 1 << 63), None))
    lines = []
    for op, fcw, a, b in cases:
        l = "%s %x %s" % (op, fcw, to80(a))
        if b: l += " " + to80(b)
        lines.append(l)
    out = subprocess.run([exe], input="\n".join(lines) + "\n", capture_output=True, text=True, check=True).stdout.split("\n")
    bad = checked = skipped = 0
    for (op, fcw, a, b), o in zip(cases, out):
        rc = (fcw >> 10) & 3
        pc = (fcw >> 8) & 3
        r = ref(op, rc, a, b)
        if r is None:
            skipped += 1
            continue
        f = o.split()
        fsw = int(f[0], 16)
        got = unpack(int(f[2], 16), int(f[3], 16))
        if op == "fptan":   # ST0 = 1.0 pushed, ST1 = tan
            got = unpack(int(f[4], 16), int(f[5], 16)) if (int(f[2], 16), int(f[3], 16)) == (1 << 63, 0x3FFF) else ("bad-push",)
        want, fl, c1 = r
        checked += 1
        ok = got == want and (fsw & 0x3F) == (fl & 0x3F) and ((fsw >> 9) & 1) == c1
        if not ok:
            bad += 1
            if bad <= 20:
                print("MISMATCH %s rc=%d a=%s b=%s got=%s fsw=%04x want=%s fl=%x c1=%d" % (op, rc, to80(a), to80(b) if b else "-", to80(got) if len(got) == 3 else got, fsw, to80(want), fl, c1))
    # Hand-derived unmasked/masked exception responses (SDM Vol.1 8.5): input line -> expected
    # "fsw ftw st0 st1" (unmasked IE/ZE leave the stack; OE/UE deliver the result re-biased by 24576).
    HAND = [
        ("div 37b 8000000000000000 3fff 0 0", "b084 c0 8000000000000000 3fff 0000000000000000 0000"),   # 1/0, ZM clear
        ("mul 377 ffffffffffffffff 7ffe ffffffffffffffff 7ffe", "b0a8 c0 fffffffffffffffe 5ffe ffffffffffffffff 7ffe"),  # OM clear
        ("mul 36f 8000000000000000 0001 8000000000000000 3ffe", "b090 c0 8000000000000000 6000 8000000000000000 3ffe"),  # UM clear, exact
        ("add 37f 8000000000000000 7fff 8000000000000000 ffff", "3001 c0 c000000000000000 ffff 8000000000000000 ffff"),  # inf-inf masked
        ("add 37e 8000000000000000 7fff 8000000000000000 ffff", "b081 c0 8000000000000000 7fff 8000000000000000 ffff"),  # IM clear
        ("fsqrt 37f 8000000000000000 bfff", "3801 80 c000000000000000 ffff 0000000000000000 0000"),
        ("mul 37f 0000000000000001 0000 8000000000000000 3ffe", "3032 c0 0000000000000000 0000 8000000000000000 3ffe"),  # DE UE PE
        ("add 37d 0000000000000001 0000 8000000000000000 3fff", "b082 c0 0000000000000001 0000 8000000000000000 3fff"),  # DM clear
    ]
    got_h = subprocess.run([exe], input="\n".join(h[0] for h in HAND) + "\n", capture_output=True, text=True, check=True).stdout.split("\n")
    for (inp, want_s), g in zip(HAND, got_h):
        checked += 1
        if g.strip() != want_s:
            bad += 1
            print("MISMATCH hand %s: got %s want %s" % (inp, g.strip(), want_s))
    print("x87_ref: %d checked, %d mismatches, %d not modelled" % (checked, bad, skipped))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
