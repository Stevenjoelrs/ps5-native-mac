"""refmodel_simd.py — SSE..AVX2 reference semantics for the review pass.

Written from the Intel SDM Vol. 2 operation pseudo-code (lane order, in-lane
behaviour of 256-bit forms, saturation, shift-count rules, VEX zero-upper,
legacy-SSE preserve-upper, legacy alignment #GP). FP lanes use softfloat_ref.
"""
import softfloat_ref as SF

CF, PF, AF, ZF, SFL, OF = 0x1, 0x4, 0x10, 0x40, 0x80, 0x800


class Unsupported(Exception):
    pass


def L(b, ew):
    n = ew // 8
    return [int.from_bytes(b[i:i + n], "little") for i in range(0, len(b), n)]


def J(vals, ew):
    n = ew // 8
    return b"".join((v & ((1 << ew) - 1)).to_bytes(n, "little") for v in vals)


def sx(v, w):
    v &= (1 << w) - 1
    return v - (1 << w) if v >> (w - 1) else v


def sat_s(v, w):
    return max(-(1 << (w - 1)), min((1 << (w - 1)) - 1, v))


def sat_u(v, w):
    return max(0, min((1 << w) - 1, v))


def ew_of(s):
    return {"b": 8, "w": 16, "d": 32, "q": 64}[s]


def elementwise(fn, ew, signed=False):
    def op(a, b, imm, ctx):
        A, B = L(a, ew), L(b, ew)
        if signed:
            A, B = [sx(x, ew) for x in A], [sx(x, ew) for x in B]
        return J([fn(x, y) for x, y in zip(A, B)], ew)
    return op


# Binary block ops on 16-byte chunks: op(a=first source, b=second source, imm, ctx)
BIN = {}
for s in "bwdq":
    w = ew_of(s)
    BIN["padd" + s] = elementwise(lambda x, y: x + y, w)
    BIN["psub" + s] = elementwise(lambda x, y: x - y, w)
    BIN["pcmpeq" + s] = elementwise(lambda x, y: -1 if x == y else 0, w)
    BIN["pcmpgt" + s] = elementwise(lambda x, y: -1 if x > y else 0, w, True)
for s in "bw":
    w = ew_of(s)
    BIN["padds" + s] = elementwise(lambda x, y, w=w: sat_s(x + y, w), w, True)
    BIN["psubs" + s] = elementwise(lambda x, y, w=w: sat_s(x - y, w), w, True)
    BIN["paddus" + s] = elementwise(lambda x, y, w=w: sat_u(x + y, w), w)
    BIN["psubus" + s] = elementwise(lambda x, y, w=w: sat_u(x - y, w), w)
    BIN["pavg" + s] = elementwise(lambda x, y: (x + y + 1) >> 1, w)
for nm in ("ps", "pd"):
    BIN["and" + nm] = elementwise(lambda x, y: x & y, 64)
    BIN["or" + nm] = elementwise(lambda x, y: x | y, 64)
    BIN["xor" + nm] = elementwise(lambda x, y: x ^ y, 64)
    BIN["andn" + nm] = elementwise(lambda x, y: ~x & y, 64)
BIN.update({
    "pmullw": elementwise(lambda x, y: x * y, 16, True),
    "pmulhw": elementwise(lambda x, y: (x * y) >> 16, 16, True),
    "pmulhuw": elementwise(lambda x, y: (x * y) >> 16, 16),
    "pmulld": elementwise(lambda x, y: x * y, 32, True),
    "pmulhrsw": elementwise(lambda x, y: (((x * y) >> 14) + 1) >> 1, 16, True),
    "pminub": elementwise(min, 8), "pmaxub": elementwise(max, 8),
    "pminsw": elementwise(min, 16, True), "pmaxsw": elementwise(max, 16, True),
    "pminsb": elementwise(min, 8, True), "pmaxsb": elementwise(max, 8, True),
    "pminuw": elementwise(min, 16), "pmaxuw": elementwise(max, 16),
    "pminsd": elementwise(min, 32, True), "pmaxsd": elementwise(max, 32, True),
    "pminud": elementwise(min, 32), "pmaxud": elementwise(max, 32),
    "pand": elementwise(lambda x, y: x & y, 64), "por": elementwise(lambda x, y: x | y, 64),
    "pxor": elementwise(lambda x, y: x ^ y, 64), "pandn": elementwise(lambda x, y: ~x & y, 64),
    "psignb": elementwise(lambda x, y: -x if y < 0 else (0 if y == 0 else x), 8, True),
    "psignw": elementwise(lambda x, y: -x if y < 0 else (0 if y == 0 else x), 16, True),
    "psignd": elementwise(lambda x, y: -x if y < 0 else (0 if y == 0 else x), 32, True),
})


def _pmuludq(a, b, imm, ctx):
    return J([(x & 0xFFFFFFFF) * (y & 0xFFFFFFFF) for x, y in zip(L(a, 64), L(b, 64))], 64)


def _pmuldq(a, b, imm, ctx):
    return J([sx(x, 32) * sx(y, 32) for x, y in zip(L(a, 64), L(b, 64))], 64)


def _pmaddwd(a, b, imm, ctx):
    A, B = [sx(x, 16) for x in L(a, 16)], [sx(x, 16) for x in L(b, 16)]
    return J([A[2 * i] * B[2 * i] + A[2 * i + 1] * B[2 * i + 1] for i in range(4)], 32)


def _pmaddubsw(a, b, imm, ctx):
    A, B = L(a, 8), [sx(x, 8) for x in L(b, 8)]
    return J([sat_s(A[2 * i] * B[2 * i] + A[2 * i + 1] * B[2 * i + 1], 16) for i in range(8)], 16)


def _psadbw(a, b, imm, ctx):
    A, B = L(a, 8), L(b, 8)
    return J([sum(abs(A[j] - B[j]) for j in range(8 * i, 8 * i + 8)) for i in range(2)], 64)


def _pack(sw, dw, signed_out):
    def op(a, b, imm, ctx):
        vals = [sx(x, sw) for x in L(a, sw)] + [sx(x, sw) for x in L(b, sw)]
        return J([sat_s(v, dw) if signed_out else sat_u(v, dw) for v in vals], dw)
    return op


def _unpck(ew, high):
    def op(a, b, imm, ctx):
        A, B = L(a, ew), L(b, ew)
        h = len(A) // 2
        A, B = (A[h:], B[h:]) if high else (A[:h], B[:h])
        out = []
        for x, y in zip(A, B):
            out += [x, y]
        return J(out, ew)
    return op


def _hop(ew, fn, sat=False):
    def op(a, b, imm, ctx):
        out = []
        for src in (a, b):
            v = [sx(x, ew) for x in L(src, ew)]
            out += [fn(v[2 * i], v[2 * i + 1]) for i in range(len(v) // 2)]
        return J([sat_s(x, ew) for x in out] if sat else out, ew)
    return op


def _pshufb(a, b, imm, ctx):
    A = L(a, 8)
    return J([0 if c & 0x80 else A[c & 15] for c in L(b, 8)], 8)


def _palignr(a, b, imm, ctx):      # a = first source (high half), b = second (low half)
    if imm >= 32:
        return bytes(16)
    cat = int.from_bytes(b + a, "little")
    return ((cat >> (8 * imm)) & ((1 << 128) - 1)).to_bytes(16, "little")


def _shufps(a, b, imm, ctx):
    A, B = L(a, 32), L(b, 32)
    return J([A[imm & 3], A[(imm >> 2) & 3], B[(imm >> 4) & 3], B[(imm >> 6) & 3]], 32)


def _shufpd(a, b, imm, ctx):
    A, B = L(a, 64), L(b, 64)
    k = 2 * ctx.get("lane", 0)
    return J([A[(imm >> k) & 1], B[(imm >> (k + 1)) & 1]], 64)


def _blend(ew):
    def op(a, b, imm, ctx):
        A, B = L(a, ew), L(b, ew)
        n = len(A)
        base = 0 if ew == 16 else ctx.get("lane", 0) * n
        return J([B[i] if (imm >> (base + i)) & 1 else A[i] for i in range(n)], ew)
    return op


def _vpermil_var(ew):
    def op(a, b, imm, ctx):
        A = L(a, ew)
        return J([A[c & 3] if ew == 32 else A[(c >> 1) & 1] for c in L(b, ew)], ew)
    return op


def _pclmul(a, b, imm, ctx):
    x = int.from_bytes(a[8:16] if imm & 1 else a[:8], "little")
    y = int.from_bytes(b[8:16] if imm & 0x10 else b[:8], "little")
    r = 0
    for i in range(64):
        if y >> i & 1:
            r ^= x << i
    return r.to_bytes(16, "little")


def _mpsadbw(a, b, imm, ctx):
    sel = (imm >> (3 * ctx.get("lane", 0))) & 7
    A, B = L(a, 8), L(b, 8)
    ao, bo = 4 * ((sel >> 2) & 1), 4 * (sel & 3)
    return J([sum(abs(A[ao + i + j] - B[bo + j]) for j in range(4)) for i in range(8)], 16)


BIN.update({"pmuludq": _pmuludq, "pmuldq": _pmuldq, "pmaddwd": _pmaddwd, "pmaddubsw": _pmaddubsw,
            "psadbw": _psadbw, "packsswb": _pack(16, 8, True), "packuswb": _pack(16, 8, False),
            "packssdw": _pack(32, 16, True), "packusdw": _pack(32, 16, False),
            "phaddw": _hop(16, lambda x, y: x + y), "phaddd": _hop(32, lambda x, y: x + y),
            "phaddsw": _hop(16, lambda x, y: x + y, True), "phsubw": _hop(16, lambda x, y: x - y),
            "phsubd": _hop(32, lambda x, y: x - y), "phsubsw": _hop(16, lambda x, y: x - y, True),
            "pshufb": _pshufb, "palignr": _palignr, "shufps": _shufps, "shufpd": _shufpd,
            "blendps": _blend(32), "blendpd": _blend(64), "pblendw": _blend(16), "pblendd": _blend(32),
            "vpermilps.v": _vpermil_var(32), "vpermilpd.v": _vpermil_var(64),
            "pclmulqdq": _pclmul, "mpsadbw": _mpsadbw})
for nm, ew in [("bw", 8), ("wd", 16), ("dq", 32), ("qdq", 64)]:
    BIN["punpckl" + nm] = _unpck(ew, False)
    BIN["punpckh" + nm] = _unpck(ew, True)
BIN.update({"unpcklps": _unpck(32, False), "unpckhps": _unpck(32, True),
            "unpcklpd": _unpck(64, False), "unpckhpd": _unpck(64, True)})


# Unary block ops: op(src16, imm, ctx)
def _u(fn, ew, signed=False):
    def op(b, imm, ctx):
        B = L(b, ew)
        return J([fn(sx(x, ew) if signed else x) for x in B], ew)
    return op


def _bshift(left):
    def op(b, imm, ctx):
        if imm > 15:
            return bytes(16)
        v = int.from_bytes(b, "little")
        v = (v << (8 * imm)) if left else (v >> (8 * imm))
        return (v & ((1 << 128) - 1)).to_bytes(16, "little")
    return op


def _permil_imm(ew):
    def op(b, imm, ctx):
        B = L(b, ew)
        if ew == 32:
            return J([B[(imm >> (2 * i)) & 3] for i in range(4)], 32)
        k = 2 * ctx.get("lane", 0)
        return J([B[(imm >> (k + i)) & 1] for i in range(2)], 64)
    return op


UN = {
    "pabsb": _u(abs, 8, True), "pabsw": _u(abs, 16, True), "pabsd": _u(abs, 32, True),
    "pshufd": lambda b, imm, c: J([L(b, 32)[(imm >> (2 * i)) & 3] for i in range(4)], 32),
    "pshuflw": lambda b, imm, c: J([L(b, 16)[(imm >> (2 * i)) & 3] for i in range(4)] + L(b, 16)[4:], 16),
    "pshufhw": lambda b, imm, c: J(L(b, 16)[:4] + [L(b, 16)[4 + ((imm >> (2 * i)) & 3)] for i in range(4)], 16),
    "movddup": lambda b, imm, c: b[:8] + b[:8],
    "movshdup": lambda b, imm, c: J([L(b, 32)[k] for k in (1, 1, 3, 3)], 32),
    "movsldup": lambda b, imm, c: J([L(b, 32)[k] for k in (0, 0, 2, 2)], 32),
    "vpermilps.i": _permil_imm(32), "vpermilpd.i": _permil_imm(64),
    "pslldq": _bshift(True), "psrldq": _bshift(False),
    "phminposuw": lambda b, imm, c: J([min(L(b, 16)), L(b, 16).index(min(L(b, 16)))] + [0] * 6, 16),
}


def shift_vals(kind, ew, vals, cnt):
    if kind == "sll":
        return [0 if cnt > ew - 1 else x << cnt for x in vals]
    if kind == "srl":
        return [0 if cnt > ew - 1 else x >> cnt for x in vals]
    return [sx(x, ew) >> min(cnt, ew - 1) for x in vals]


# ------------------------------------------------------------ FP block ops (need rc/daz in ctx)
def _addsub(ew):
    def op(a, b, imm, c):
        A, B = L(a, ew), L(b, ew)
        return J([SF.arith("sub" if i % 2 == 0 else "add", A[i], B[i], ew, c["rc"], c["daz"]) for i in range(len(A))], ew)
    return op


def _hfp(ew, sub):
    def op(a, b, imm, c):
        out = []
        for src in (a, b):
            v = L(src, ew)
            out += [SF.arith("sub" if sub else "add", v[2 * i], v[2 * i + 1], ew, c["rc"], c["daz"])
                    for i in range(len(v) // 2)]
        return J(out, ew)
    return op


CMP_FN = {0: lambda r: r == "eq", 1: lambda r: r == "lt", 2: lambda r: r in ("lt", "eq"), 3: lambda r: r == "un",
          4: lambda r: r != "eq", 5: lambda r: r != "lt", 6: lambda r: r not in ("lt", "eq"), 7: lambda r: r != "un",
          8: lambda r: r in ("eq", "un"), 9: lambda r: r in ("lt", "un"), 10: lambda r: r in ("lt", "eq", "un"),
          11: lambda r: False, 12: lambda r: r in ("lt", "gt"), 13: lambda r: r in ("gt", "eq"),
          14: lambda r: r == "gt", 15: lambda r: True}


def fcmp_rel(x, y, ew, daz):
    dx, dy = SF.decode(x, ew, daz), SF.decode(y, ew, daz)
    if SF.is_nan(dx) or SF.is_nan(dy):
        return "un"
    big = SF.Fraction(10) ** 400

    def v(d):
        return d[2] if d[0] == "num" else (-big if d[1] else big)
    a, b = v(dx), v(dy)
    return "eq" if a == b else ("lt" if a < b else "gt")


def _cmpfp(ew):
    def op(a, b, imm, c):
        fn = CMP_FN[imm & 15]
        return J([-1 if fn(fcmp_rel(x, y, ew, c["daz"])) else 0 for x, y in zip(L(a, ew), L(b, ew))], ew)
    return op


def round_lane(x, ew, rc, daz):
    d = SF.decode(x, ew, daz)
    if SF.is_nan(d):
        return SF.quiet(x, ew)
    if d[0] == "inf":
        return x
    v = d[2]
    neg = v < 0 or (v == 0 and d[1] == 1)
    r = SF.round_int(-v if v < 0 else v, rc, v < 0)
    return SF.encode(SF.Fraction(-r if v < 0 else r), ew, 0, zero_sign=1 if neg else 0)


def _dpps(a, b, imm, c):
    A, B = L(a, 32), L(b, 32)
    t = [SF.arith("mul", A[i], B[i], 32, c["rc"], c["daz"]) if (imm >> (4 + i)) & 1 else 0 for i in range(4)]
    t2 = SF.arith("add", t[0], t[1], 32, c["rc"], c["daz"])
    t3 = SF.arith("add", t[2], t[3], 32, c["rc"], c["daz"])
    s = SF.arith("add", t2, t3, 32, c["rc"], c["daz"])
    return J([s if (imm >> i) & 1 else 0 for i in range(4)], 32)


def _dppd(a, b, imm, c):
    A, B = L(a, 64), L(b, 64)
    t = [SF.arith("mul", A[i], B[i], 64, c["rc"], c["daz"]) if (imm >> (4 + i)) & 1 else 0 for i in range(2)]
    s = SF.arith("add", t[0], t[1], 64, c["rc"], c["daz"])
    return J([s if (imm >> i) & 1 else 0 for i in range(2)], 64)


FPBIN = {"addsubps": _addsub(32), "addsubpd": _addsub(64), "haddps": _hfp(32, False), "haddpd": _hfp(64, False),
         "hsubps": _hfp(32, True), "hsubpd": _hfp(64, True), "cmpps": _cmpfp(32), "cmppd": _cmpfp(64),
         "dpps": _dpps, "dppd": _dppd}


# =================================================================== dispatcher
class GPFault(Exception):
    pass


UNALIGNED_OK = {"movups", "movupd", "movdqu", "lddqu"}
VEX_ALIGNED = {"vmovaps", "vmovapd", "vmovdqa", "vmovntdqa"}


def is_mem(o):
    return "[" in o


def is_imm(o):
    o = o.strip()
    return not is_mem(o) and (o[0].isdigit() or o[0] == "-")


class V:
    """Vector-register access on top of refmodel.Mach."""

    def __init__(self, m):
        self.m = m

    def ymm(self, o):
        return int("".join(ch for ch in o if ch.isdigit()))

    def is256(self, o):
        return o.strip().startswith("ymm")

    def read(self, o, n):
        o = o.strip()
        if is_mem(o):
            off = self.m.addr(o) - 0x700000000
            return bytes(self.m.mem[off:off + n])
        return bytes(self.m.ymm[self.ymm(o)][:n])

    def write(self, o, data, vex):
        o = o.strip()
        if is_mem(o):
            off = self.m.addr(o) - 0x700000000
            self.m.mem[off:off + len(data)] = data
            return
        r = self.ymm(o)
        if vex:
            self.m.ymm[r][:] = data + bytes(32 - len(data))
        else:
            self.m.ymm[r][:len(data)] = data


def check_align(m, mn, ops, vex):
    for o in ops:
        if is_mem(o) and ("xmmword" in o or "ymmword" in o):
            a = m.addr(o)
            need = 32 if "ymmword" in o else 16
            if (not vex and mn not in UNALIGNED_OK) or (vex and mn in VEX_ALIGNED):
                if a % need:
                    raise GPFault()


def fpctx(m):
    return {"rc": (m.mxcsr >> 13) & 3, "daz": bool(m.mxcsr & 0x40)}


def lanewise(fn, a, b, imm, ctx, nbytes):
    out = b""
    for lane in range(nbytes // 16):
        c = dict(ctx)
        c["lane"] = lane
        out += fn(a[16 * lane:16 * lane + 16], b[16 * lane:16 * lane + 16], imm, c)
    return out


def exec_simd(m, mn, ops):
    v = V(m)
    vex = mn.startswith("v")
    base = mn[1:] if vex else mn
    check_align(m, mn, ops, vex)
    imm = int(ops[-1], 0) if ops and is_imm(ops[-1]) else None
    if imm is not None:
        ops = ops[:-1]
    nb = 32 if (ops and v.is256(ops[0])) or (len(ops) > 1 and v.is256(ops[1]) and base not in (
        "extractf128", "extracti128", "cvtpd2ps", "cvttpd2dq", "cvtpd2dq")) else 16
    ctx = {"rc": (m.mxcsr >> 13) & 3, "daz": bool(m.mxcsr & 0x40)}
    key = base
    if base in ("permilps", "permilpd"):
        key = "v" + base + (".i" if imm is not None else ".v")
    if base == "pblendd":
        key = "pblendd"

    # ---- binary block ops (integer and FP)
    if key in BIN or key in FPBIN:
        fn = BIN.get(key) or FPBIN[key]
        if key in FPBIN:
            ctx = fpctx(m)
        if vex:
            a, b = v.read(ops[1], nb), v.read(ops[2], nb)
        else:
            a, b = v.read(ops[0], 16), v.read(ops[1], 16)
        v.write(ops[0], lanewise(fn, a, b, imm, ctx, nb), vex)
        return
    if key in UN:
        src = ops[1] if len(ops) > 1 else ops[0]
        v.write(ops[0], lanewise(lambda a, b, i, c: UN[key](b, i, c), b"", v.read(src, nb).ljust(nb, b"\0"), imm, ctx, nb), vex)
        return
    # ---- shifts by scalar count / per-lane counts
    import re as _re
    ms = _re.match(r"p(sll|srl|sra)([wdq])$", base)
    if ms:
        kind, ew = ms.group(1), ew_of(ms.group(2))
        if vex:
            data = v.read(ops[1], nb)
            cnt = imm if imm is not None else int.from_bytes(v.read(ops[2], 8), "little")
        else:
            data = v.read(ops[0], 16)
            cnt = imm if imm is not None else int.from_bytes(v.read(ops[1], 8), "little")
        v.write(ops[0], J(shift_vals(kind, ew, L(data, ew), cnt), ew), vex)
        return
    ms = _re.match(r"p(sll|srl|sra)v([dq])$", base)
    if ms:
        kind, ew = ms.group(1), ew_of(ms.group(2))
        data, cnts = L(v.read(ops[1], nb), ew), L(v.read(ops[2], nb), ew)
        out = [shift_vals(kind, ew, [x], c)[0] for x, c in zip(data, cnts)]
        v.write(ops[0], J(out, ew), vex)
        return
    # ---- blendv
    if base in ("blendvps", "blendvpd", "pblendvb"):
        ew = {"blendvps": 32, "blendvpd": 64, "pblendvb": 8}[base]
        if vex:
            a, b, msk = v.read(ops[1], nb), v.read(ops[2], nb), v.read(ops[3], nb)
        else:
            a, b, msk = v.read(ops[0], 16), v.read(ops[1], 16), v.read("xmm0", 16)
        out = [y if mm >> (ew - 1) & 1 else x for x, y, mm in zip(L(a, ew), L(b, ew), L(msk, ew))]
        v.write(ops[0], J(out, ew), vex)
        return
    # ---- scalar FP compare / round
    mc = _re.match(r"cmp(ss|sd)$", base)
    if mc or base in ("roundss", "roundsd", "roundps", "roundpd"):
        ctx = fpctx(m)
        ew = 32 if base.endswith(("ss", "ps")) else 64
        if base.startswith("cmp"):
            a = v.read(ops[0] if not vex else ops[1], 16)
            b = v.read(ops[1] if not vex else ops[2], ew // 8)
            r = -1 if CMP_FN[imm & 15](fcmp_rel(L(a, ew)[0], L(b, ew)[0], ew, ctx["daz"])) else 0
            out = J([r], ew) + a[ew // 8:16]
            v.write(ops[0], out, vex)
            return
        rc = ctx["rc"] if imm & 4 else imm & 3
        if base in ("roundps", "roundpd"):
            src = v.read(ops[1], nb)
            v.write(ops[0], J([round_lane(x, ew, rc, ctx["daz"]) for x in L(src, ew)], ew), vex)
        else:
            a = v.read(ops[0], 16)
            b = v.read(ops[1], ew // 8)
            v.write(ops[0], J([round_lane(L(b, ew)[0], ew, rc, ctx["daz"])], ew) + a[ew // 8:], vex)
        return
    # ---- comis / ucomis
    if base in ("comiss", "ucomiss", "comisd", "ucomisd"):
        ew = 32 if base.endswith("ss") else 64
        a, b = L(v.read(ops[0], ew // 8), ew)[0], L(v.read(ops[1], ew // 8), ew)[0]
        r = fcmp_rel(a, b, ew, ctx["daz"])
        m.fl &= ~(CF | PF | AF | ZF | SFL | OF)
        if r == "un":
            m.fl |= ZF | PF | CF
        elif r == "lt":
            m.fl |= CF
        elif r == "eq":
            m.fl |= ZF
        return
    # ---- ptest / vtestps / vtestpd
    if base in ("ptest", "testps", "testpd"):
        a, b = v.read(ops[0], nb), v.read(ops[1], nb)
        if base == "ptest":
            A, B = int.from_bytes(a, "little"), int.from_bytes(b, "little")
            msk = (1 << (8 * nb)) - 1
        else:
            ew = 32 if base == "testps" else 64
            sb = sum(1 << (i * ew + ew - 1) for i in range(nb * 8 // ew))
            A, B, msk = int.from_bytes(a, "little") & sb, int.from_bytes(b, "little") & sb, sb
        m.fl &= ~(CF | PF | AF | ZF | SFL | OF)
        if A & B == 0:
            m.fl |= ZF
        if (~A & msk) & B == 0:
            m.fl |= CF
        return
    # ---- movemask
    if base in ("movmskps", "movmskpd", "pmovmskb"):
        ew = {"movmskps": 32, "movmskpd": 64, "pmovmskb": 8}[base]
        src = v.read(ops[1], 32 if v.is256(ops[1]) else 16)
        r = sum(((x >> (ew - 1)) & 1) << i for i, x in enumerate(L(src, ew)))
        m.wr(ops[0], r, 32)
        return
    # ---- conversions
    conv = {"cvtdq2ps": (32, 32), "cvtps2dq": (32, 32), "cvttps2dq": (32, 32), "cvtdq2pd": (32, 64),
            "cvtps2pd": (32, 64), "cvtpd2ps": (64, 32), "cvtpd2dq": (64, 32), "cvttpd2dq": (64, 32)}
    if base in conv:
        ctx = fpctx(m)
        sw, dw = conv[base]
        if base in ("cvtdq2pd", "cvtps2pd"):
            n = (32 if v.is256(ops[0]) else 16) // 8
            src = L(v.read(ops[1], n * 4), 32)
        elif base in ("cvtpd2ps", "cvtpd2dq", "cvttpd2dq"):
            src = L(v.read(ops[1], 32 if v.is256(ops[1]) else 16), 64)
        else:
            src = L(v.read(ops[1], nb), 32)
        out = []
        for x in src:
            if base == "cvtdq2ps":
                out.append(SF.from_int(sx(x, 32), 32, ctx["rc"]))
            elif base == "cvtdq2pd":
                out.append(SF.from_int(sx(x, 32), 64))
            elif base in ("cvtps2dq", "cvttps2dq"):
                out.append(SF.to_int(x, 32, 32, ctx["rc"], base.startswith("cvtt"), ctx["daz"]))
            elif base in ("cvtpd2dq", "cvttpd2dq"):
                out.append(SF.to_int(x, 64, 32, ctx["rc"], base.startswith("cvtt"), ctx["daz"]))
            elif base == "cvtps2pd":
                out.append(SF.convert(x, 32, 64, ctx["rc"], ctx["daz"]))
            else:
                out.append(SF.convert(x, 64, 32, ctx["rc"], ctx["daz"]))
        data = J(out, dw)
        if len(data) < 16:
            data = data + bytes(16 - len(data))
        if vex:
            v.write(ops[0], data, True)
        else:
            v.write(ops[0], data[:16], False)
        return
    if base in ("cvtss2sd", "cvtsd2ss", "cvtsi2ss", "cvtsi2sd"):
        ctx = fpctx(m)
        dst_src = ops[1] if vex else ops[0]
        a = v.read(dst_src, 16)
        s = ops[-1]
        if base == "cvtss2sd":
            r = J([SF.convert(L(v.read(s, 4), 32)[0], 32, 64, ctx["rc"], ctx["daz"])], 64)
        elif base == "cvtsd2ss":
            r = J([SF.convert(L(v.read(s, 8), 64)[0], 64, 32, ctx["rc"], ctx["daz"])], 32)
        else:
            gw = m.width_of(s)
            x = sx(m.rd(s), gw)
            r = J([SF.from_int(x, 32 if base.endswith("ss") else 64, ctx["rc"])], 32 if base.endswith("ss") else 64)
        v.write(ops[0], r + a[len(r):], vex)
        return
    # ---- moves
    if base in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "lddqu", "movntdqa"):
        n = 32 if (v.is256(ops[0]) or v.is256(ops[1])) else 16
        data = v.read(ops[1], n)
        v.write(ops[0], data, vex)
        return
    if base in ("movss", "movsd") and len(ops) == 2 or base in ("movss", "movsd") and vex:
        ew = 4 if base == "movss" else 8
        if vex and len(ops) == 3:
            v.write(ops[0], v.read(ops[2], ew) + v.read(ops[1], 16)[ew:], True)
        elif is_mem(ops[1]):
            v.write(ops[0], v.read(ops[1], ew) + bytes(16 - ew), vex)
        elif is_mem(ops[0]):
            v.write(ops[0], v.read(ops[1], ew), False)
        else:
            v.write(ops[0], v.read(ops[1], ew), False)
        return
    if base in ("movhlps", "movlhps"):
        a, b = v.read(ops[0], 16), v.read(ops[1], 16)
        v.write(ops[0], (b[8:] + a[8:]) if base == "movhlps" else (a[:8] + b[:8]), False)
        return
    if base in ("movhps", "movhpd", "movlps", "movlpd"):
        hi = base.startswith("movh")
        if is_mem(ops[0]):
            src = v.read(ops[1], 16)
            v.write(ops[0], src[8:] if hi else src[:8], False)
        else:
            a = v.read(ops[0], 16)
            d = v.read(ops[1], 8)
            v.write(ops[0], (a[:8] + d) if hi else (d + a[8:]), False)
        return
    if base in ("movd", "movq"):
        n = 4 if base == "movd" else 8
        if ops[0].startswith("xmm") and not is_mem(ops[1]) and not ops[1].startswith("xmm"):
            v.write(ops[0], m.rd(ops[1]).to_bytes(8, "little")[:n] + bytes(16 - n), vex)
        elif ops[0].startswith("xmm"):
            v.write(ops[0], v.read(ops[1], n) + bytes(16 - n), vex)
        elif is_mem(ops[0]):
            v.write(ops[0], v.read(ops[1], n), False)
        else:
            m.wr(ops[0], int.from_bytes(v.read(ops[1], n), "little"), 8 * n)
        return
    # ---- insert/extract
    if base in ("pextrb", "pextrw", "pextrd", "pextrq", "extractps"):
        ew = {"pextrb": 8, "pextrw": 16, "pextrd": 32, "pextrq": 64, "extractps": 32}[base]
        lanes = L(v.read(ops[1], 16), ew)
        val = lanes[imm % len(lanes)]
        if is_mem(ops[0]):
            v.write(ops[0], val.to_bytes(ew // 8, "little"), False)
        else:
            m.wr(ops[0], val, 64 if ew == 64 else 32 if m.width_of(ops[0]) == 32 else m.width_of(ops[0]))
        return
    if base in ("pinsrb", "pinsrw", "pinsrd", "pinsrq"):
        ew = {"pinsrb": 8, "pinsrw": 16, "pinsrd": 32, "pinsrq": 64}[base]
        lanes = L(v.read(ops[0], 16), ew)
        x = int.from_bytes(v.read(ops[1], ew // 8), "little") if is_mem(ops[1]) else m.rd(ops[1]) & ((1 << ew) - 1)
        lanes[imm % len(lanes)] = x
        v.write(ops[0], J(lanes, ew), False)
        return
    if base == "insertps":
        a = L(v.read(ops[0], 16), 32)
        if is_mem(ops[1]):
            s = L(v.read(ops[1], 4), 32)[0]
        else:
            s = L(v.read(ops[1], 16), 32)[(imm >> 6) & 3]
        a[(imm >> 4) & 3] = s
        a = [0 if (imm >> i) & 1 else x for i, x in enumerate(a)]
        v.write(ops[0], J(a, 32), False)
        return
    if base in ("pmovzxbw", "pmovzxbd", "pmovzxbq", "pmovzxwd", "pmovzxwq", "pmovzxdq",
                "pmovsxbw", "pmovsxbd", "pmovsxbq", "pmovsxwd", "pmovsxwq", "pmovsxdq"):
        sw, dw = ew_of(base[6]), ew_of(base[7])
        n = (32 if v.is256(ops[0]) else 16) // (dw // 8)
        src = L(v.read(ops[1], n * sw // 8), sw)
        out = [sx(x, sw) if base[4] == "s" else x for x in src]
        v.write(ops[0], J(out, dw), vex)
        return
    # ---- AVX/AVX2 cross-lane
    if base in ("permd", "permps"):
        idx, src = L(v.read(ops[1], 32), 32), L(v.read(ops[2], 32), 32)
        v.write(ops[0], J([src[i & 7] for i in idx], 32), True)
        return
    if base in ("permq", "permpd"):
        src = L(v.read(ops[1], 32), 64)
        v.write(ops[0], J([src[(imm >> (2 * i)) & 3] for i in range(4)], 64), True)
        return
    if base in ("perm2f128", "perm2i128"):
        s1, s2 = v.read(ops[1], 32), v.read(ops[2], 32)
        parts = [s1[:16], s1[16:], s2[:16], s2[16:]]
        lo = bytes(16) if imm & 8 else parts[imm & 3]
        hi = bytes(16) if imm & 0x80 else parts[(imm >> 4) & 3]
        v.write(ops[0], lo + hi, True)
        return
    if base in ("broadcastss", "broadcastsd", "broadcastf128", "pbroadcastb", "pbroadcastw", "pbroadcastd",
                "pbroadcastq"):
        n = {"broadcastss": 4, "broadcastsd": 8, "broadcastf128": 16, "pbroadcastb": 1, "pbroadcastw": 2,
             "pbroadcastd": 4, "pbroadcastq": 8}[base]
        tot = 32 if v.is256(ops[0]) else 16
        e = v.read(ops[1], n)
        v.write(ops[0], e * (tot // n), True)
        return
    if base in ("insertf128", "inserti128"):
        s1, s2 = v.read(ops[1], 32), v.read(ops[2], 16)
        v.write(ops[0], (s2 + s1[16:]) if imm & 1 == 0 else (s1[:16] + s2), True)
        return
    if base in ("extractf128", "extracti128"):
        s = v.read(ops[1], 32)
        part = s[16:] if imm & 1 else s[:16]
        v.write(ops[0], part, not is_mem(ops[0]))
        return
    if base == "zeroupper":
        for r in range(16):
            m.ymm[r][16:] = bytes(16)
        return
    if base == "zeroall":
        for r in range(16):
            m.ymm[r][:] = bytes(32)
        return
    if base in ("maskmovps", "maskmovpd", "pmaskmovd", "pmaskmovq"):
        ew = 32 if base in ("maskmovps", "pmaskmovd") else 64
        n = 32 if (v.is256(ops[0]) or v.is256(ops[-1])) else 16
        if is_mem(ops[2]):   # load: dst, mask, mem
            msk, mem = L(v.read(ops[1], n), ew), L(v.read(ops[2], n), ew)
            v.write(ops[0], J([x if mm >> (ew - 1) & 1 else 0 for x, mm in zip(mem, msk)], ew), True)
        else:                # store: mem, mask, src
            msk, src = L(v.read(ops[1], n), ew), L(v.read(ops[2], n), ew)
            off = m.addr(ops[0]) - 0x700000000
            for i, (x, mm) in enumerate(zip(src, msk)):
                if mm >> (ew - 1) & 1:
                    m.mem[off + i * ew // 8: off + (i + 1) * ew // 8] = x.to_bytes(ew // 8, "little")
        return
    if base in ("gatherdps", "gatherdpd", "gatherqps", "gatherqpd", "pgatherdd", "pgatherdq", "pgatherqd",
                "pgatherqq"):
        iw = 32 if base.endswith(("dd", "dq", "dps", "dpd")) else 64
        ew = 32 if base.endswith(("dd", "qd", "dps", "qps")) else 64
        mm = _re.search(r"\[r15\+(\w+)\*(\d)\]", ops[1])
        idx_reg, scale = mm.group(1), int(mm.group(2))
        dst_n = 32 if v.is256(ops[0]) else 16
        msk_bytes = v.read(ops[2], dst_n)
        idx_n = 32 if idx_reg.startswith("ymm") else 16
        # element count is limited by the narrower of index and destination vectors (SDM VPGATHER*)
        nel = min(dst_n // (ew // 8), idx_n // (iw // 8))
        idx = L(v.read(idx_reg, 32), iw)[:nel]
        dst = L(v.read(ops[0], dst_n), ew)
        msk = L(msk_bytes, ew)
        base_addr = m.rd("r15")
        for i in range(nel):
            if msk[i] >> (ew - 1) & 1:
                off = base_addr + sx(idx[i], iw) * scale - 0x700000000
                dst[i] = int.from_bytes(m.mem[off:off + ew // 8], "little")
        dst = [dst[i] if i < nel else 0 for i in range(len(dst))]
        v.write(ops[0], J(dst, ew), True)
        v.write(ops[2], bytes(dst_n), True)
        return
    if base == "maskmovdqu":
        src, msk = v.read(ops[0], 16), v.read(ops[1], 16)
        off = m.rd("rdi") - 0x700000000
        for i in range(16):
            if msk[i] & 0x80:
                m.mem[off + i] = src[i]
        return
    raise Unsupported(mn)
