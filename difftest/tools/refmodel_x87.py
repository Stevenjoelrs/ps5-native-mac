"""refmodel_x87.py — x87 reference semantics for the review pass (Intel SDM Vol.1 ch.8,
Vol.2 instruction pages; AMD APM Vol.5). Exact Fraction arithmetic in the 80-bit
format with precision control (PC), rounding control (RC), C1 round-up
reporting, masked-exception flags (IE, DE, ZE, OE, UE, PE, SF), stack
over/underflow and x87 NaN rules (QNaN preferred over SNaN, else larger
significand; invalid -> real indefinite).
"""
import re
import struct
from fractions import Fraction

import softfloat_ref as SF

IE, DE, ZE, OE, UE, PE, SFLT = 1, 2, 4, 8, 16, 32, 64
C0, C1, C2, C3 = 0x100, 0x200, 0x400, 0x4000
INDEF = (1, 0x7FFF, 0xC000000000000000)
BIAS = 16383
EMIN = 1 - BIAS


class Unsupported(Exception):
    pass


# --------------------------------------------------------------- 80-bit codec
def unpack80(b):
    mant = int.from_bytes(b[:8], "little")
    se = int.from_bytes(b[8:10], "little")
    return se >> 15, se & 0x7FFF, mant


def pack80(s, e, m):
    return m.to_bytes(8, "little") + ((s << 15) | e).to_bytes(2, "little")


def classify(v):
    s, e, m = v
    if e == 0x7FFF:
        if m >> 63 == 0:
            raise Unsupported("pseudo-NaN/inf")
        if m & ((1 << 63) - 1) == 0:
            return "inf"
        return "qnan" if m >> 62 & 1 else "snan"
    if e == 0:
        return "zero" if m == 0 else "denormal"
    if m >> 63 == 0:
        raise Unsupported("unnormal")
    return "normal"


def value(v):
    s, e, m = v
    x = Fraction(m) * Fraction(2) ** ((e if e else 1) - BIAS - 63)
    return -x if s else x


def round80(x, prec, rc, zero_sign=0):
    """-> (s, e, m, flags, c1) with masked-response semantics."""
    if x == 0:
        return zero_sign, 0, 0, 0, 0
    neg = x < 0
    ax = -x if neg else x
    s = 1 if neg else 0
    ex = SF.ilog2(ax)
    qe = max(ex, EMIN) - (prec - 1)
    if ex < EMIN:
        qe = EMIN - 63            # denormals keep extended quantum
    q = SF.round_int(ax / Fraction(2) ** qe, rc, neg)
    val = q * Fraction(2) ** qe
    flags = 0
    c1 = 1 if val > ax else 0
    if val != ax:
        flags |= PE
    if val >= Fraction(2) ** (BIAS + 1):
        flags |= OE | PE
        if rc == 0 or (rc == 1 and neg) or (rc == 2 and not neg):
            return s, 0x7FFF, 1 << 63, flags, 1
        mx = ((1 << prec) - 1) << (64 - prec)
        return s, 0x7FFE, mx, flags, 0
    if ex < EMIN and val != ax:
        flags |= UE
    if val == 0:
        return s, 0, 0, flags, c1
    e2 = SF.ilog2(val)
    if e2 < EMIN:
        return s, 0, int(val / Fraction(2) ** (EMIN - 63)), flags, c1
    return s, e2 + BIAS, int(val / Fraction(2) ** (e2 - 63)), flags, c1


def quiet80(v):
    return (v[0], v[1], v[2] | (1 << 62))


def nan_pick(a, b):
    ca, cb = classify(a), classify(b)
    if ca in ("qnan", "snan") and cb in ("qnan", "snan"):
        if ca == "qnan" and cb == "snan":
            return quiet80(a)
        if cb == "qnan" and ca == "snan":
            return quiet80(b)
        ma, mb = a[2] & ((1 << 63) - 1), b[2] & ((1 << 63) - 1)
        return quiet80(a if ma >= mb else b)
    return quiet80(a if ca in ("qnan", "snan") else b)


# --------------------------------------------------------------- machine
class X87:
    def __init__(self, st):
        self.fcw, self.fsw, self.ftw = st["fcw"], st["fsw"], st["ftw"]
        top = (self.fsw >> 11) & 7
        self.R = [None] * 8
        for i in range(8):
            p = (top + i) & 7
            if self.ftw >> p & 1:
                self.R[p] = unpack80(st["st"][i])

    @property
    def top(self):
        return (self.fsw >> 11) & 7

    def set_top(self, t):
        self.fsw = (self.fsw & ~0x3800) | ((t & 7) << 11)

    def rc(self):
        return (self.fcw >> 10) & 3

    def prec(self):
        return {0: 24, 2: 53, 3: 64}.get((self.fcw >> 8) & 3) or 64

    def exc(self, f):
        self.fsw |= f & 0x7F

    def c1(self, v):
        self.fsw = (self.fsw | C1) if v else (self.fsw & ~C1)

    def get(self, i):
        v = self.R[(self.top + i) & 7]
        if v is None:
            raise StackUnderflow()
        return v

    def put(self, i, v):
        self.R[(self.top + i) & 7] = v

    def push(self, v):
        t = (self.top - 1) & 7
        if self.R[t] is not None:
            self.exc(IE | SFLT)
            self.c1(1)
            v = INDEF
        self.set_top(t)
        self.R[t] = v

    def pop(self):
        self.R[self.top] = None
        self.set_top(self.top + 1)

    def tags(self):
        return sum(1 << p for p in range(8) if self.R[p] is not None)


class StackUnderflow(Exception):
    pass


def check_denorm(x, vals):
    for v in vals:
        if classify(v) == "denormal":
            x.exc(DE)


def arith(x, op, a, b):
    """a op b in extended format with PC/RC. Returns 80-bit tuple."""
    ca, cb = classify(a), classify(b)
    if ca in ("qnan", "snan") or cb in ("qnan", "snan"):
        if "snan" in (ca, cb):
            x.exc(IE)
        x.c1(0)
        return nan_pick(a, b)
    check_denorm(x, (a, b))
    sa, sb = a[0], b[0]
    x.c1(0)
    if op in ("add", "sub"):
        if op == "sub":
            b = (b[0] ^ 1, b[1], b[2])
            sb ^= 1
        if ca == "inf" and cb == "inf":
            if sa != sb:
                x.exc(IE)
                return INDEF
            return a
        if ca == "inf":
            return a
        if cb == "inf":
            return b
        r = value(a) + value(b)
        if r == 0:
            zs = (sa if sa == sb else (1 if x.rc() == 1 else 0)) if (value(a) == 0 and value(b) == 0) else (1 if x.rc() == 1 else 0)
            return (zs, 0, 0)
    elif op == "mul":
        s = sa ^ sb
        if ca == "inf" or cb == "inf":
            if "zero" in (ca, cb):
                x.exc(IE)
                return INDEF
            return (s, 0x7FFF, 1 << 63)
        r = value(a) * value(b)
        if r == 0:
            return (s, 0, 0)
    elif op == "div":
        s = sa ^ sb
        if ca == "inf" and cb == "inf":
            x.exc(IE)
            return INDEF
        if ca == "inf":
            return (s, 0x7FFF, 1 << 63)
        if cb == "inf":
            return (s, 0, 0)
        if cb == "zero":
            if ca == "zero":
                x.exc(IE)
                return INDEF
            x.exc(ZE)
            return (s, 0x7FFF, 1 << 63)
        r = value(a) / value(b)
        if r == 0:
            return (s, 0, 0)
    else:
        raise Unsupported(op)
    s_, e_, m_, fl, c1 = round80(r, x.prec(), x.rc())
    x.exc(fl)
    x.c1(c1)
    return (s_, e_, m_)


def sqrt80(x, a):
    ca = classify(a)
    if ca in ("qnan", "snan"):
        if ca == "snan":
            x.exc(IE)
        return quiet80(a)
    check_denorm(x, (a,))
    x.c1(0)
    if ca == "zero":
        return a
    if a[0]:
        x.exc(IE)
        return INDEF
    if ca == "inf":
        return a
    v = value(a)
    k = 140 + max(0, -SF.ilog2(v))
    scaled = v * Fraction(4) ** k
    n = scaled.numerator // scaled.denominator
    r = SF.isqrt(n)
    approx = Fraction(r, 2 ** k)
    if not (r * r == n and scaled.denominator == 1):
        approx += Fraction(1, 2 ** (k + 1))
    s_, e_, m_, fl, c1 = round80(approx, x.prec(), x.rc())
    x.exc(fl)
    x.c1(c1)
    return (s_, e_, m_)


def from_fmt(bits, w, x):
    """Load f32/f64 into extended (exact); DE for denormal source; sNaN -> IE + quiet."""
    d = SF.decode(bits, w)
    s = bits >> (w - 1) & 1
    if d[0] == "inf":
        return (s, 0x7FFF, 1 << 63)
    if d[0] in ("qnan", "snan"):
        m = SF.FMT[w][0]
        payload = (bits & ((1 << m) - 1)) << (63 - m)
        if d[0] == "snan":
            x.exc(IE)
            payload |= 1 << 62
        return (s, 0x7FFF, (1 << 63) | payload)
    m_, e_ = SF.FMT[w][0], SF.FMT[w][1]
    if (bits >> m_) & ((1 << e_) - 1) == 0 and bits & ((1 << m_) - 1):
        x.exc(DE)
    if d[2] == 0:
        return (s, 0, 0)
    s2, e2, mm, fl, c1 = round80(d[2], 64, 0)
    return (s2, e2, mm)


def to_fmt(v, w, x):
    c = classify(v)
    m_ = SF.FMT[w][0]
    if c in ("qnan", "snan"):
        if c == "snan":
            x.exc(IE)
        payload = (v[2] & ((1 << 62) - 1)) >> (63 - m_)
        return SF.quiet(SF.inf_bits(w, v[0]) | payload, w)
    if c == "inf":
        return SF.inf_bits(w, v[0])
    if c == "zero":
        return v[0] << (w - 1)
    if c == "denormal":
        x.exc(DE)
    val = value(v)
    r = SF.encode(val, w, x.rc())
    back = SF.decode(r, w)
    if back[0] == "inf":
        x.exc(OE | PE)
        x.c1(1)
    elif back[2] != val:
        x.exc(PE)
        tiny = abs(val) < Fraction(2) ** (2 - (1 << (SF.FMT[w][1] - 1)))
        if tiny:
            x.exc(UE)
        x.c1(1 if abs(back[2]) > abs(val) else 0)
    else:
        x.c1(0)
    return r


def to_int(v, iw, x, truncate=False):
    c = classify(v)
    indef = 1 << (iw - 1)
    if c in ("qnan", "snan", "inf"):
        x.exc(IE)
        return indef
    if c == "denormal":
        x.exc(DE)
    val = value(v)
    if truncate:
        r = int(val)
    else:
        neg = val < 0
        r = SF.round_int(-val if neg else val, x.rc(), neg)
        r = -r if neg else r
    if not (-(1 << (iw - 1)) <= r < (1 << (iw - 1))):
        x.exc(IE)
        return indef
    if Fraction(r) != val:
        x.exc(PE)
        x.c1(1 if abs(Fraction(r)) > abs(val) else 0)
    else:
        x.c1(0)
    return r & ((1 << iw) - 1)


def compare_rel(a, b):
    ca, cb = classify(a), classify(b)
    if ca in ("qnan", "snan") or cb in ("qnan", "snan"):
        return "un"
    big = Fraction(2) ** 20000
    va = value(a) if ca != "inf" else (-big if a[0] else big)
    vb = value(b) if cb != "inf" else (-big if b[0] else big)
    return "eq" if va == vb else ("lt" if va < vb else "gt")


CONSTS = {
    "fld1": Fraction(1), "fldz": Fraction(0),
    "fldpi": Fraction("3.14159265358979323846264338327950288419716939937510582097494459"),
    "fldl2e": Fraction("1.44269504088896340735992468100189213742664595415298593413544940"),
    "fldln2": Fraction("0.69314718055994530941723212145817656807550013436025525412068001"),
    "fldl2t": Fraction("3.32192809488736234787031942948939017586483139302458061205475640"),
    "fldlg2": Fraction("0.30102999566398119521373889472449302676818988146210854130800000"),
}


# --------------------------------------------------------------- executor
def x_exec(m, x, line):
    """Execute one x87 instruction line on Mach m / X87 x."""
    mn, _, rest = line.partition(" ")
    ops = [o.strip() for o in re.split(r",(?![^\[]*\])", rest)] if rest else []

    def sti(o):
        mm = re.match(r"st\((\d)\)", o)
        return int(mm.group(1)) if mm else (0 if o == "st" else None)

    def memw(o):
        return {"dword": 32, "qword": 64, "tbyte": 80, "word": 16}[o.split()[0]]

    def load_mem(o, integer=False):
        w = memw(o)
        raw = m.rd(o, w) if w != 80 else None
        if integer:
            iv = raw - (1 << w) if raw >> (w - 1) else raw
            if iv == 0:
                return (0, 0, 0)
            s, e, mm, fl, c1 = round80(Fraction(iv), 64, 0)
            return (s, e, mm)
        if w == 80:
            off = m.addr(o) - 0x700000000
            v = unpack80(bytes(m.mem[off:off + 10]))
            classify(v)
            return v
        return from_fmt(raw, w, x)

    try:
        if mn in ("fld", "fild"):
            if sti(ops[0]) is not None:
                v = x.get(sti(ops[0]))
            else:
                v = load_mem(ops[0], integer=mn == "fild")
            x.c1(0)
            x.push(v)
        elif mn in CONSTS:
            c = CONSTS[mn]
            if c == 0:
                v = (0, 0, 0)
            else:
                s, e, mm, fl, c1 = round80(c, 64, x.rc())
                v = (s, e, mm)
            x.c1(0)
            x.push(v)
        elif mn in ("fst", "fstp"):
            v = x.get(0)
            if sti(ops[0]) is not None:
                x.put(sti(ops[0]), v)
                x.c1(0)
            else:
                w = memw(ops[0])
                if w == 80:
                    off = m.addr(ops[0]) - 0x700000000
                    m.mem[off:off + 10] = pack80(*v)
                    x.c1(0)
                else:
                    m.wr(ops[0], to_fmt(v, w, x), w)
            if mn == "fstp":
                x.pop()
        elif mn in ("fist", "fistp", "fisttp"):
            v = x.get(0)
            w = memw(ops[0])
            m.wr(ops[0], to_int(v, w, x, truncate=mn == "fisttp"), w)
            if mn != "fist":
                x.pop()
        elif mn in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr", "faddp", "fsubp", "fsubrp",
                    "fmulp", "fdivp", "fdivrp", "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr"):
            base = mn.rstrip("p") if mn.endswith("p") and mn not in ("fmulp",) else mn
            if mn == "fmulp":
                base = "fmul"
            integer = base.startswith("fi")
            core = base[2:] if integer else base[1:]
            rev = core.endswith("r")
            core = core.rstrip("r") if rev else core
            if len(ops) == 1:          # memory operand: st0 = st0 op mem
                a, b, dst = x.get(0), load_mem(ops[0], integer), 0
            else:
                d, s = sti(ops[0]), sti(ops[1])
                a, b, dst = x.get(d), x.get(s), d
            if rev:
                a, b = b, a
            x.put(dst, arith(x, core, a, b))
            if mn.endswith("p") and len(ops) != 1:
                x.pop()
        elif mn == "fsqrt":
            x.put(0, sqrt80(x, x.get(0)))
        elif mn in ("fabs", "fchs"):
            v = x.get(0)
            x.put(0, (0 if mn == "fabs" else v[0] ^ 1, v[1], v[2]))
            x.c1(0)
        elif mn == "frndint":
            v = x.get(0)
            c = classify(v)
            if c in ("qnan", "snan"):
                if c == "snan":
                    x.exc(IE)
                x.put(0, quiet80(v))
            elif c in ("normal", "denormal"):
                if c == "denormal":
                    x.exc(DE)
                val = value(v)
                neg = val < 0
                r = SF.round_int(-val if neg else val, x.rc(), neg)
                if Fraction(r) != abs(val):
                    x.exc(PE)
                    x.c1(1 if r > abs(val) else 0)
                else:
                    x.c1(0)
                if r == 0:
                    x.put(0, (v[0], 0, 0))
                else:
                    s, e, mm, fl, c1 = round80(Fraction(-r if neg else r), 64, 0)
                    x.put(0, (s, e, mm))
        elif mn == "fxch":
            i = sti(ops[0]) if ops else 1
            a, b = x.get(0), x.get(i)
            x.put(0, b)
            x.put(i, a)
            x.c1(0)
        elif mn in ("fcom", "fcomp", "fucom", "fucomp", "fcompp", "fucompp", "ficom"):
            a = x.get(0)
            if mn.endswith("pp"):
                b = x.get(1)
            elif ops and "ptr" in ops[0]:
                b = load_mem(ops[0], integer=mn == "ficom")
            else:
                b = x.get(sti(ops[0]) if ops else 1)
            r = compare_rel(a, b)
            ca, cb = classify(a), classify(b)
            if r == "un":
                if mn.startswith("fu"):
                    if "snan" in (ca, cb):
                        x.exc(IE)
                else:
                    x.exc(IE)
            else:
                check_denorm(x, (a, b))
            cc = {"gt": 0, "lt": C0, "eq": C3, "un": C0 | C2 | C3}[r]
            x.fsw = (x.fsw & ~(C0 | C1 | C2 | C3)) | cc
            if mn.endswith("pp"):
                x.pop()
                x.pop()
            elif mn.endswith("p"):
                x.pop()
        elif mn in ("fcomi", "fucomi", "fcomip", "fucomip"):
            a, b = x.get(0), x.get(sti(ops[1]))
            r = compare_rel(a, b)
            ca, cb = classify(a), classify(b)
            if r == "un" and (not mn.startswith("fu") or "snan" in (ca, cb)):
                x.exc(IE)
            elif r != "un":
                check_denorm(x, (a, b))
            m.fl &= ~(0x1 | 0x4 | 0x40)
            m.fl |= {"gt": 0, "lt": 0x1, "eq": 0x40, "un": 0x45}[r]
            x.c1(0)
            if mn.endswith("p"):
                x.pop()
        elif mn.startswith("fcmov"):
            cc = mn[5:]
            c, z, p = m.fl & 1, m.fl >> 6 & 1, m.fl >> 2 & 1
            take = {"b": c, "e": z, "be": c or z, "u": p, "nb": not c, "ne": not z, "nbe": not (c or z),
                    "nu": not p}[cc]
            src = x.get(sti(ops[1]))
            x.get(0)
            if take:
                x.put(0, src)
            x.c1(0)
        elif mn == "ffree":
            x.R[(x.top + sti(ops[0])) & 7] = None
        elif mn == "fincstp":
            x.set_top(x.top + 1)
            x.c1(0)
        elif mn == "fdecstp":
            x.set_top(x.top - 1)
            x.c1(0)
        elif mn == "fninit":
            x.fcw, x.fsw, x.R = 0x37F, 0, [None] * 8
        elif mn == "fnclex":
            x.fsw &= ~0x80FF
        elif mn == "fnstsw":
            m.wr("ax", x.fsw)
        elif mn == "fnstcw":
            m.wr(ops[0], x.fcw, 16)
        elif mn == "fldcw":
            x.fcw = m.rd(ops[0], 16)
        else:
            raise Unsupported(mn)
    except StackUnderflow:
        x.exc(IE | SFLT)
        x.c1(0)
        if mn in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr", "fsqrt") and (len(ops) <= 1 or sti(ops[0]) is not None):
            dst = sti(ops[0]) if len(ops) == 2 else 0
            x.R[(x.top + dst) & 7] = INDEF
        else:
            raise Unsupported("stack underflow in %s" % mn)


def state_out(x):
    """-> (fcw, fsw, ftw, st list of 10-byte values or None) in ST(i) order."""
    sts = []
    for i in range(8):
        v = x.R[(x.top + i) & 7]
        sts.append(pack80(*v) if v is not None else None)
    return x.fcw, x.fsw, x.tags(), sts
