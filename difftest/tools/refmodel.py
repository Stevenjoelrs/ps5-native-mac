#!/usr/bin/env python3
"""refmodel.py — second-pass semantic review: an independent reference model.

Re-derives the expected final state of corpus tests directly from the
instruction definitions in the Intel SDM Vol. 2 / AMD APM Vol. 3 (integer
ops, flags, partial-register rules, #DE) and from exact IEEE arithmetic with
x86 NaN/indefinite rules (softfloat_ref.py) for SSE/AVX/FMA/F16C arithmetic,
then compares with the golden files on every element the corpus marks as
defined.

  refmodel.py <corpus_dir> <golden_dir> [--show N] [--report REVIEW_DATA.json]

A disagreement means one of: a wrong compare mask in the corpus (flag marked
defined but vendor-specific), a reference (QEMU) bug, or a model bug - each
one is triaged in REVIEW.md. Tests whose form the model does not cover are
counted as "not modelled" (they are still differential-tested; the review
coverage is reported per category).
"""
import argparse
import collections
import json
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dtlib  # noqa: E402
import softfloat_ref as SF  # noqa: E402
import refmodel_simd as RS  # noqa: E402
import refmodel_x87 as RX  # noqa: E402

CF, PF, AF, ZF, SFL, DF, OF = 0x1, 0x4, 0x10, 0x40, 0x80, 0x400, 0x800
R64 = dtlib.GPR_NAMES
REG = {}
for i, n in enumerate(R64):
    REG[n] = (i, 64, 0)
for i, n in enumerate(["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"] + ["r%dd" % k for k in range(8, 16)]):
    REG[n] = (i, 32, 0)
for i, n in enumerate(["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"] + ["r%dw" % k for k in range(8, 16)]):
    REG[n] = (i, 16, 0)
for i, n in enumerate(["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"] + ["r%db" % k for k in range(8, 16)]):
    REG[n] = (i, 8, 0)
for i, n in enumerate(["ah", "ch", "dh", "bh"]):
    REG[n] = (i, 8, 8)
PTRW = {"byte": 8, "word": 16, "dword": 32, "qword": 64, "xmmword": 128, "ymmword": 256, "tbyte": 80}


class Unsupported(Exception):
    pass


class DivideError(Exception):
    pass


def M(w):
    return (1 << w) - 1


def sx(v, w):
    v &= M(w)
    return v - (1 << w) if v >> (w - 1) else v


def parity(v):
    return bin(v & 0xFF).count("1") % 2 == 0


class Mach:
    def __init__(self, t):
        st = dtlib.state_from_json(t["init"])
        self.g = list(st["gpr"])
        self.fl = st["rflags"]
        self.mxcsr = st["mxcsr"]
        self.ymm = [bytearray(y) for y in st["ymm"]]
        patches = [(int(m["off"], 16), bytes.fromhex(m["hex"])) for m in t["mem"]]
        self.mem = dtlib.initial_arena(patches)
        self.mem0 = bytes(self.mem)

    # ---------------- operands
    def addr(self, s):
        m = re.search(r"\[(.*)\]", s)
        expr = m.group(1).replace(" ", "")
        total = 0
        for term in re.findall(r"[+-]?[^+-]+", expr):
            sign = -1 if term.startswith("-") else 1
            term = term.lstrip("+-")
            if "*" in term:
                r, sc = term.split("*")
                total += sign * self.rd(r) * int(sc)
            elif term in REG:
                total += sign * self.rd(term)
            else:
                total += sign * int(term, 0)
        return total

    def width_of(self, s):
        s = s.strip()
        if s in REG:
            return REG[s][1]
        m = re.match(r"(\w+) ptr", s)
        if m:
            return PTRW[m.group(1)]
        return None

    def rd(self, s, w=None):
        s = s.strip()
        if s in REG:
            i, rw, sh = REG[s]
            return (self.g[i] >> sh) & M(rw)
        if "[" in s:
            w = w or self.width_of(s)
            off = self.addr(s) - dtlib.ARENA_BASE
            if not (0 <= off <= dtlib.ARENA_SIZE - w // 8):
                raise Unsupported("address outside arena")
            return int.from_bytes(self.mem[off:off + w // 8], "little")
        return int(s, 0) & M(w or 64)

    def wr(self, s, v, w=None):
        s = s.strip()
        if s in REG:
            i, rw, sh = REG[s]
            v &= M(rw)
            if rw == 32:
                self.g[i] = v                      # 32-bit writes zero-extend
            elif rw == 64:
                self.g[i] = v
            else:
                self.g[i] = (self.g[i] & ~(M(rw) << sh) & M(64)) | (v << sh)
            return
        w = w or self.width_of(s)
        off = self.addr(s) - dtlib.ARENA_BASE
        self.mem[off:off + w // 8] = (v & M(w)).to_bytes(w // 8, "little")

    def f(self, flag):
        return 1 if self.fl & flag else 0

    def setf(self, flag, cond):
        self.fl = (self.fl | flag) if cond else (self.fl & ~flag)

    def szp(self, r, w):
        self.setf(ZF, (r & M(w)) == 0)
        self.setf(SFL, (r >> (w - 1)) & 1)
        self.setf(PF, parity(r))

    # ---------------- vector helpers
    def xr(self, name):
        n = int(re.sub(r"\D", "", name))
        return n, name.startswith("y")

    def lanes(self, src, ew, nbytes):
        if "[" in src:
            off = self.addr(src) - dtlib.ARENA_BASE
            b = bytes(self.mem[off:off + nbytes])
        else:
            n, _ = self.xr(src)
            b = bytes(self.ymm[n][:nbytes])
        return [int.from_bytes(b[i:i + ew // 8], "little") for i in range(0, nbytes, ew // 8)]


def cond(m, cc):
    c, z, s, o, p = m.f(CF), m.f(ZF), m.f(SFL), m.f(OF), m.f(PF)
    t = {"o": o, "no": not o, "b": c, "ae": not c, "e": z, "ne": not z, "be": c or z, "a": not (c or z),
         "s": s, "ns": not s, "p": p, "np": not p, "l": s != o, "ge": s == o, "le": z or (s != o), "g": not z and s == o}
    return bool(t[cc])


def add_flags(m, a, b, cin, w, sub=False):
    if sub:
        r = (a - b - cin) & M(w)
        m.setf(CF, a < b + cin)
        m.setf(OF, ((a ^ b) & (a ^ r)) >> (w - 1) & 1)
    else:
        full = a + b + cin
        r = full & M(w)
        m.setf(CF, full >> w)
        m.setf(OF, ((a ^ r) & (b ^ r)) >> (w - 1) & 1)
    m.setf(AF, (a ^ b ^ r) & 0x10)
    m.szp(r, w)
    return r


def split_ops(s):
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch == "[":
            depth += 1
        elif ch == "]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


CRC32C_POLY = 0x82F63B78


def crc32c(crc, data_bytes):
    for b in data_bytes:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (CRC32C_POLY if crc & 1 else 0)
    return crc


# ======================================================================= integer semantics
def exec_int(m, mn, ops):
    if mn.startswith("lock "):
        mn = mn[5:]
    w = None
    for o in ops:
        w = w or m.width_of(o)
    if mn in ("add", "adc", "sub", "sbb", "cmp"):
        a, b = m.rd(ops[0], w), m.rd(ops[1], w) & M(w)
        if not (ops[1] in REG or "[" in ops[1]):
            b = int(ops[1], 0) & M(w)
        cin = m.f(CF) if mn in ("adc", "sbb") else 0
        r = add_flags(m, a, b, cin, w, sub=mn in ("sub", "sbb", "cmp"))
        if mn != "cmp":
            m.wr(ops[0], r, w)
    elif mn in ("and", "or", "xor", "test"):
        a = m.rd(ops[0], w)
        b = m.rd(ops[1], w) if (ops[1] in REG or "[" in ops[1]) else int(ops[1], 0) & M(w)
        r = {"and": a & b, "test": a & b, "or": a | b, "xor": a ^ b}[mn]
        m.setf(CF, 0); m.setf(OF, 0); m.szp(r, w)
        if mn != "test":
            m.wr(ops[0], r, w)
    elif mn in ("inc", "dec"):
        c = m.f(CF)
        r = add_flags(m, m.rd(ops[0], w), 1, 0, w, sub=mn == "dec")
        m.setf(CF, c)
        m.wr(ops[0], r, w)
    elif mn == "neg":
        a = m.rd(ops[0], w)
        r = add_flags(m, 0, a, 0, w, sub=True)
        m.setf(CF, a != 0)
        m.wr(ops[0], r, w)
    elif mn == "not":
        m.wr(ops[0], ~m.rd(ops[0], w), w)
    elif mn in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"):
        a = m.rd(ops[0], w)
        cnt = m.rd(ops[1]) if ops[1] in REG else int(ops[1], 0)
        c = cnt & (0x3F if w == 64 else 0x1F)
        if c == 0:
            if ops[0] in REG and REG[ops[0]][1] == 32:
                m.wr(ops[0], a, w)       # model: 32-bit destination still zero-extended
            return
        if mn in ("shl", "sal"):
            r = (a << c) & M(w)
            m.setf(CF, (a >> (w - c)) & 1 if c <= w else 0)
            m.setf(OF, (r >> (w - 1) & 1) ^ m.f(CF))
            m.szp(r, w)
        elif mn == "shr":
            r = a >> c if c < w else 0
            m.setf(CF, (a >> (c - 1)) & 1 if c <= w else 0)
            m.setf(OF, a >> (w - 1) & 1)
            m.szp(r, w)
        elif mn == "sar":
            sa = sx(a, w)
            r = (sa >> c) & M(w)
            m.setf(CF, (sa >> (c - 1)) & 1 if c <= w else (sa < 0))
            m.setf(OF, 0)
            m.szp(r, w)
        elif mn in ("rol", "ror"):
            k = c % w
            r = ((a << k) | (a >> (w - k))) & M(w) if mn == "rol" else ((a >> k) | (a << (w - k))) & M(w)
            if mn == "rol":
                m.setf(CF, r & 1)
                m.setf(OF, (r >> (w - 1) & 1) ^ (r & 1))
            else:
                m.setf(CF, r >> (w - 1) & 1)
                m.setf(OF, (r >> (w - 1) & 1) ^ (r >> (w - 2) & 1))
        else:  # rcl / rcr over w+1 bits
            k = c % (w + 1)
            v = (m.f(CF) << w) | a
            if mn == "rcl":
                v = ((v << k) | (v >> (w + 1 - k))) & M(w + 1)
                r, cf = v & M(w), v >> w
                m.setf(CF, cf)
                m.setf(OF, (r >> (w - 1) & 1) ^ cf)
            else:
                of = (a >> (w - 1) & 1) ^ m.f(CF)
                v = ((v >> k) | (v << (w + 1 - k))) & M(w + 1)
                r, cf = v & M(w), v >> w
                m.setf(CF, cf)
                m.setf(OF, of)
        m.wr(ops[0], r, w)
    elif mn in ("shld", "shrd"):
        a, b = m.rd(ops[0], w), m.rd(ops[1], w)
        cnt = m.rd(ops[2]) if ops[2] in REG else int(ops[2], 0)
        c = cnt & (0x3F if w == 64 else 0x1F)
        if c == 0:
            if ops[0] in REG and REG[ops[0]][1] == 32:
                m.wr(ops[0], a, w)
            return
        if c > w:
            raise Unsupported("shld/shrd count > size: undefined")
        if mn == "shld":
            r = ((a << c) | (b >> (w - c))) & M(w)
            m.setf(CF, (a >> (w - c)) & 1)
        else:
            r = ((a >> c) | (b << (w - c))) & M(w)
            m.setf(CF, (a >> (c - 1)) & 1)
        m.setf(OF, (r ^ a) >> (w - 1) & 1)
        m.szp(r, w)
        m.wr(ops[0], r, w)
    elif mn in ("mul", "imul") and len(ops) == 1:
        s = m.rd(ops[0], w)
        acc = m.rd({8: "al", 16: "ax", 32: "eax", 64: "rax"}[w])
        if mn == "mul":
            p = acc * s
            hi = p >> w
            m.setf(CF, hi != 0); m.setf(OF, hi != 0)
        else:
            p = sx(acc, w) * sx(s, w)
            m.setf(CF, p != sx(p, w)); m.setf(OF, p != sx(p, w))
        p &= M(2 * w)
        if w == 8:
            m.wr("ax", p)
        else:
            m.wr({16: "ax", 32: "eax", 64: "rax"}[w], p & M(w))
            m.wr({16: "dx", 32: "edx", 64: "rdx"}[w], p >> w)
    elif mn == "imul":
        a = m.rd(ops[1 if len(ops) == 3 else 0], w)
        b = (int(ops[2], 0) if len(ops) == 3 else m.rd(ops[1], w))
        p = sx(a, w) * (b if len(ops) == 3 else sx(b, w))
        m.setf(CF, p != sx(p, w)); m.setf(OF, p != sx(p, w))
        m.wr(ops[0], p & M(w), w)
    elif mn in ("div", "idiv"):
        d = m.rd(ops[0], w)
        if w == 8:
            n = m.rd("ax")
        else:
            n = (m.rd({16: "dx", 32: "edx", 64: "rdx"}[w]) << w) | m.rd({16: "ax", 32: "eax", 64: "rax"}[w])
        if d == 0:
            raise DivideError()
        if mn == "div":
            q, r = divmod(n, d)
            if q > M(w):
                raise DivideError()
        else:
            sn, sd = sx(n, 2 * w), sx(d, w)
            q = abs(sn) // abs(sd) * (1 if (sn >= 0) == (sd > 0) else -1)
            r = sn - q * sd
            if not (-(1 << (w - 1)) <= q < (1 << (w - 1))):
                raise DivideError()
        if w == 8:
            m.wr("al", q); m.wr("ah", r)
        else:
            m.wr({16: "ax", 32: "eax", 64: "rax"}[w], q)
            m.wr({16: "dx", 32: "edx", 64: "rdx"}[w], r)
    elif mn in ("bt", "bts", "btr", "btc"):
        if ops[1] in REG and "[" in ops[0]:
            off = sx(m.rd(ops[1]), w)
            base = m.addr(ops[0]) + (off >> {16: 4, 32: 5, 64: 6}[w]) * (w // 8)
            loc = "%s ptr [%d]" % ({16: "word", 32: "dword", 64: "qword"}[w], base)
            bit = off & (w - 1)
        else:
            loc = ops[0]
            bit = (m.rd(ops[1]) if ops[1] in REG else int(ops[1], 0)) % w
        v = m.rd(loc, w)
        m.setf(CF, v >> bit & 1)
        if mn != "bt":
            v = {"bts": v | (1 << bit), "btr": v & ~(1 << bit), "btc": v ^ (1 << bit)}[mn]
            m.wr(loc, v, w)
    elif mn in ("bsf", "bsr"):
        s = m.rd(ops[1], w)
        m.setf(ZF, s == 0)
        if s:
            m.wr(ops[0], (s & -s).bit_length() - 1 if mn == "bsf" else s.bit_length() - 1, w)
    elif mn in ("lzcnt", "tzcnt", "popcnt"):
        s = m.rd(ops[1], w)
        if mn == "lzcnt":
            r = w - s.bit_length()
        elif mn == "tzcnt":
            r = (s & -s).bit_length() - 1 if s else w
        else:
            r = bin(s).count("1")
        if mn == "popcnt":
            m.fl &= ~(CF | PF | AF | SFL | OF)
            m.setf(ZF, s == 0)
        else:
            m.setf(CF, s == 0)
            m.setf(ZF, r == 0)
        m.wr(ops[0], r, w)
    elif mn == "bswap":
        v = m.rd(ops[0])
        m.wr(ops[0], int.from_bytes(v.to_bytes(w // 8, "little"), "big"))
    elif mn == "movbe":
        v = m.rd(ops[1], w)
        m.wr(ops[0], int.from_bytes(v.to_bytes(w // 8, "little"), "big"), w)
    elif mn.startswith("cmov"):
        v = m.rd(ops[1], w)
        if cond(m, mn[4:]):
            m.wr(ops[0], v, w)
        elif w == 32:
            m.wr(ops[0], m.rd(ops[0]), 32)       # zero-extends even when false
    elif mn.startswith("set"):
        m.wr(ops[0], 1 if cond(m, mn[3:]) else 0, 8)
    elif mn in ("movzx", "movsx", "movsxd", "mov"):
        sw = m.width_of(ops[1]) or w
        dw = m.width_of(ops[0])
        v = m.rd(ops[1], sw) if (ops[1] in REG or "[" in ops[1]) else int(ops[1], 0) & M(dw)
        if mn in ("movsx", "movsxd"):
            v = sx(v, sw) & M(dw)
        m.wr(ops[0], v, dw)
    elif mn == "lea":
        dw = m.width_of(ops[0])
        inner = re.search(r"\[(.*)\]", ops[1]).group(1)
        regs32 = any(REG.get(tok, (0, 0))[1] == 32 for tok in re.findall(r"[a-z0-9]+", inner))
        a = m.addr(ops[1])
        if regs32:
            # 32-bit address size: the registers are read as 32-bit, sum truncated to 32
            a = a & M(32)
        m.wr(ops[0], a & M(dw), dw)
    elif mn == "xchg":
        a, b = m.rd(ops[0], w), m.rd(ops[1], w)
        m.wr(ops[0], b, w); m.wr(ops[1], a, w)
    elif mn in ("cbw", "cwde", "cdqe"):
        sw = {"cbw": 8, "cwde": 16, "cdqe": 32}[mn]
        m.wr({"cbw": "ax", "cwde": "eax", "cdqe": "rax"}[mn], sx(m.g[0], sw) & M(2 * sw))
    elif mn in ("cwd", "cdq", "cqo"):
        sw = {"cwd": 16, "cdq": 32, "cqo": 64}[mn]
        m.wr({16: "dx", 32: "edx", 64: "rdx"}[sw], M(sw) if (m.g[0] >> (sw - 1)) & 1 else 0)
    elif mn == "lahf":
        m.wr("ah", (m.fl & (SFL | ZF | AF | PF | CF)) | 2)
    elif mn == "sahf":
        ah = m.rd("ah")
        m.fl = (m.fl & ~(SFL | ZF | AF | PF | CF)) | (ah & (SFL | ZF | AF | PF | CF))
    elif mn in ("stc", "clc", "cmc"):
        m.setf(CF, {"stc": 1, "clc": 0, "cmc": 1 - m.f(CF)}[mn])
    elif mn in ("adcx", "adox"):
        fl = CF if mn == "adcx" else OF
        full = m.rd(ops[0], w) + m.rd(ops[1], w) + m.f(fl)
        m.setf(fl, full >> w)
        m.wr(ops[0], full & M(w), w)
    elif mn == "crc32":
        sw = m.width_of(ops[1])
        v = m.rd(ops[1], sw)
        m.wr(ops[0], crc32c(m.rd(ops[0]) & M(32), v.to_bytes(sw // 8, "little")), m.width_of(ops[0]))
    elif mn == "xadd":
        a, b = m.rd(ops[0], w), m.rd(ops[1], w)
        r = add_flags(m, a, b, 0, w)
        m.wr(ops[1], a, w); m.wr(ops[0], r, w)
    elif mn == "cmpxchg":
        accn = {8: "al", 16: "ax", 32: "eax", 64: "rax"}[w]
        acc, d = m.rd(accn), m.rd(ops[0], w)
        add_flags(m, acc, d, 0, w, sub=True)
        if acc == d:
            m.wr(ops[0], m.rd(ops[1], w), w)
        else:
            m.wr(accn, d)
    elif mn in ("andn", "bextr", "blsi", "blsmsk", "blsr", "bzhi", "pdep", "pext", "mulx", "rorx",
                "sarx", "shlx", "shrx"):
        exec_bmi(m, mn, ops, w)
    elif mn in ("cmpxchg8b", "cmpxchg16b"):
        w2 = 32 if mn == "cmpxchg8b" else 64
        if mn == "cmpxchg16b" and m.addr(ops[0]) % 16:
            raise RS.GPFault()            # SDM: CMPXCHG16B requires a 16-byte aligned operand
        cur = m.rd(ops[0], 2 * w2)
        exp = (m.g[2] & M(w2)) << w2 | (m.g[0] & M(w2))
        if cur == exp:
            m.setf(ZF, 1)
            m.wr(ops[0], (m.g[1] & M(w2)) << w2 | (m.g[3] & M(w2)), 2 * w2)
        else:
            m.setf(ZF, 0)
            m.wr({32: "eax", 64: "rax"}[w2], cur & M(w2))
            m.wr({32: "edx", 64: "rdx"}[w2], cur >> w2)
    elif mn in ("nop", "pause", "mfence", "lfence", "sfence"):
        pass
    else:
        raise Unsupported(mn)


def exec_bmi(m, mn, ops, w):
    if mn == "andn":
        r = ~m.rd(ops[1], w) & m.rd(ops[2], w) & M(w)
        m.setf(CF, 0); m.setf(OF, 0); m.szp(r, w)
    elif mn == "bextr":
        src, ctl = m.rd(ops[1], w), m.rd(ops[2], w)
        st, ln = ctl & 0xFF, (ctl >> 8) & 0xFF
        r = src >> st if st < w else 0
        if ln < w:
            r &= M(ln)
        m.setf(CF, 0); m.setf(OF, 0); m.setf(ZF, r == 0)
    elif mn in ("blsi", "blsmsk", "blsr"):
        s = m.rd(ops[1], w)
        r = {"blsi": s & -s, "blsmsk": s ^ (s - 1), "blsr": s & (s - 1)}[mn] & M(w)
        m.setf(CF, (s != 0) if mn == "blsi" else (s == 0))
        m.setf(OF, 0)
        m.szp(r, w)
    elif mn == "bzhi":
        s, n = m.rd(ops[1], w), m.rd(ops[2], w) & 0xFF
        r = s & M(n) if n < w else s
        m.setf(CF, n > w - 1); m.setf(OF, 0); m.szp(r, w)
    elif mn in ("pdep", "pext"):
        s, msk = m.rd(ops[1], w), m.rd(ops[2], w)
        r, k = 0, 0
        for i in range(w):
            if msk >> i & 1:
                if mn == "pdep":
                    r |= ((s >> k) & 1) << i
                else:
                    r |= ((s >> i) & 1) << k
                k += 1
    elif mn == "mulx":
        p = m.rd({32: "edx", 64: "rdx"}[w]) * m.rd(ops[2], w)
        m.wr(ops[1], p & M(w), w)
        m.wr(ops[0], p >> w, w)          # high written last: wins when dest1 == dest2
        return
    elif mn == "rorx":
        a, k = m.rd(ops[1], w), int(ops[2], 0) % w
        r = ((a >> k) | (a << (w - k))) & M(w)
    else:
        a, c = m.rd(ops[1], w), m.rd(ops[2], w) & (w - 1)
        r = {"sarx": (sx(a, w) >> c) & M(w), "shlx": (a << c) & M(w), "shrx": a >> c}[mn]
    m.wr(ops[0], r, w)


# ======================================================================= FP / SIMD subset
FP_BIN = {"add", "sub", "mul", "div", "min", "max"}


def exec_fp(m, mn, ops):
    """SSE/AVX packed & scalar add/sub/mul/div/min/max/sqrt, FMA, F16C, cvt*2si."""
    rc = (m.mxcsr >> 13) & 3
    daz = bool(m.mxcsr & 0x40)
    vex = mn.startswith("v")
    base = mn[1:] if vex else mn
    if base.startswith("cvt") and base[-2:] == "si" or base.startswith("cvtt") and "2si" in base:
        w = 32 if "ss2si" in base else 64
        n, _ = m.xr(ops[1])
        bits = int.from_bytes(m.ymm[n][:w // 8], "little")
        iw = m.width_of(ops[0])
        m.wr(ops[0], SF.to_int(bits, w, iw, rc, truncate=base.startswith("cvtt"), daz=daz), iw)
        return
    if base in ("cvtph2ps", "cvtps2ph"):
        return exec_f16c(m, mn, ops, rc, daz)
    mfma = re.match(r"(fmaddsub|fmsubadd|fmadd|fmsub|fnmadd|fnmsub)(132|213|231)(ps|pd|ss|sd)$", base)
    if vex and mfma:
        return exec_fma(m, mfma, ops, rc, daz)
    mt = re.match(r"(add|sub|mul|div|min|max|sqrt)(ps|pd|ss|sd)$", base)
    if not mt:
        try:
            return RS.exec_simd(m, mn, ops)
        except RS.Unsupported as e:
            raise Unsupported(str(e))
    RS.check_align(m, mn, ops, vex)
    op, ty = mt.groups()
    ew = 32 if ty in ("ps", "ss") else 64
    scalar = ty in ("ss", "sd")
    dn, dy = m.xr(ops[0])
    nbytes = 32 if dy else 16
    if vex:
        s1, s2 = (ops[1], ops[2]) if op != "sqrt" or scalar else (ops[1], ops[1])
        if op == "sqrt" and scalar:
            s1, s2 = ops[1], ops[2]
    else:
        s1, s2 = ops[0], ops[1]
    nl = (ew // 8) if scalar else nbytes
    a = m.lanes(s1, ew, 16 if scalar else nbytes)
    if "[" in s2 and scalar:
        b = m.lanes(s2, ew, ew // 8)
    else:
        b = m.lanes(s2, ew, 16 if scalar else nbytes)
    res = list(a)
    count = 1 if scalar else nbytes // (ew // 8)
    for i in range(count):
        if op == "sqrt":
            res[i] = SF.sqrt(b[i], ew, rc, daz)
        elif op in ("min", "max"):
            res[i] = SF.minmax(op, a[i], b[i], ew, daz)
        else:
            res[i] = SF.arith(op, a[i], b[i], ew, rc, daz)
    out = b"".join(v.to_bytes(ew // 8, "little") for v in res)
    del nl
    if vex:
        m.ymm[dn][:len(out)] = out
        m.ymm[dn][len(out):] = bytes(32 - len(out))          # VEX zeroes up to bit 255
    else:
        m.ymm[dn][:len(out)] = out                           # legacy SSE keeps the rest


def exec_fma(m, mt, ops, rc, daz):
    kind, order, ty = mt.groups()
    ew = 32 if ty in ("ps", "ss") else 64
    scalar = ty in ("ss", "sd")
    dn, dy = m.xr(ops[0])
    nbytes = 16 if (scalar or not dy) else 32
    r1 = m.lanes(ops[0], ew, nbytes)
    r2 = m.lanes(ops[1], ew, nbytes)
    r3 = m.lanes(ops[2], ew, ew // 8 if (scalar and "[" in ops[2]) else nbytes)
    count = 1 if scalar else nbytes // (ew // 8)
    res = list(r1)
    for i in range(count):
        a, b, c = {"132": (r1[i], r3[i], r2[i]), "213": (r2[i], r1[i], r3[i]), "231": (r2[i], r3[i], r1[i])}[order]
        if kind in ("fmaddsub", "fmsubadd"):
            negc = (i % 2 == 0) == (kind == "fmaddsub")     # fmaddsub: even lanes subtract
        else:
            negc = kind.endswith("sub")
        v = SF.fma(a, b, c, ew, neg_prod=kind.startswith("fn"), neg_c=negc, rc=rc, daz=daz)
        if v is None:
            # Intel FP reference sheet (v2.13) FMA NaN table: the first NaN among the
            # multiplicands X, Y and then the addend Z (in X*Y+Z roles, not encoding
            # order) is returned, quieted. Signalling NaNs get no extra priority.
            v = next(SF.quiet(x, ew) for x in (a, b, c) if SF.is_nan(SF.decode(x, ew, daz)))
        res[i] = v
    out = b"".join(v.to_bytes(ew // 8, "little") for v in res)
    m.ymm[dn][:len(out)] = out
    m.ymm[dn][len(out):] = bytes(32 - len(out))


def exec_f16c(m, mn, ops, rc, daz):
    if mn == "vcvtph2ps":
        dn, dy = m.xr(ops[0])
        n = 8 if dy else 4
        src = m.lanes(ops[1], 16, 2 * n)
        out = b"".join(SF.convert(h, 16, 32).to_bytes(4, "little") for h in src)
        m.ymm[dn][:] = out + bytes(32 - len(out))
        return
    imm = int(ops[2], 0)
    r = rc if imm & 4 else imm & 3
    sn, sy = m.xr(ops[1])
    n = 8 if sy else 4
    src = m.lanes(ops[1], 32, 4 * n)
    out = b"".join(SF.convert(f, 32, 16, r, daz).to_bytes(2, "little") for f in src)
    if "[" in ops[0]:
        off = m.addr(ops[0]) - dtlib.ARENA_BASE
        m.mem[off:off + len(out)] = out
    else:
        dn, _ = m.xr(ops[0])
        m.ymm[dn][:] = out + bytes(32 - len(out))


# ======================================================================= driver
SIMD_CATS = {"sse", "avx", "avx2", "fma", "f16c"}


STR_ACC = {"b": "al", "w": "ax", "d": "eax", "q": "rax"}


def exec_string(m, prefix, ins):
    sfx = ins[-1]
    n = {"b": 1, "w": 2, "d": 4, "q": 8}[sfx]
    w = 8 * n
    op = ins[:-1]
    step = -n if m.fl & DF else n

    def once():
        if op == "movs":
            src, dst = m.g[6] - dtlib.ARENA_BASE, m.g[7] - dtlib.ARENA_BASE
            m.mem[dst:dst + n] = m.mem[src:src + n]
            m.g[6] = (m.g[6] + step) & M(64)
            m.g[7] = (m.g[7] + step) & M(64)
        elif op == "stos":
            dst = m.g[7] - dtlib.ARENA_BASE
            m.mem[dst:dst + n] = (m.g[0] & M(w)).to_bytes(n, "little")
            m.g[7] = (m.g[7] + step) & M(64)
        elif op == "lods":
            src = m.g[6] - dtlib.ARENA_BASE
            m.wr(STR_ACC[sfx], int.from_bytes(m.mem[src:src + n], "little"))
            m.g[6] = (m.g[6] + step) & M(64)
        elif op == "cmps":
            a = int.from_bytes(m.mem[m.g[6] - dtlib.ARENA_BASE:][:n], "little")
            b = int.from_bytes(m.mem[m.g[7] - dtlib.ARENA_BASE:][:n], "little")
            add_flags(m, a, b, 0, w, sub=True)
            m.g[6] = (m.g[6] + step) & M(64)
            m.g[7] = (m.g[7] + step) & M(64)
        elif op == "scas":
            b = int.from_bytes(m.mem[m.g[7] - dtlib.ARENA_BASE:][:n], "little")
            add_flags(m, m.g[0] & M(w), b, 0, w, sub=True)
            m.g[7] = (m.g[7] + step) & M(64)
        else:
            raise Unsupported(ins)
    if not prefix:
        once()
        return
    while m.g[1] != 0:
        once()
        m.g[1] = (m.g[1] - 1) & M(64)
        if prefix == "repe" and op in ("cmps", "scas") and not m.f(ZF):
            break
        if prefix == "repne" and op in ("cmps", "scas") and m.f(ZF):
            break


def model(t):
    m = Mach(t)
    asm = t["asm"]
    if t["cat"] == "x87":
        m.x87 = RX.X87(dtlib.state_from_json(t["init"]))
        for line in asm:
            if line.startswith("mov "):
                mn, _, rest = line.partition(" ")
                exec_int(m, "mov", split_ops(rest))
            else:
                try:
                    RX.x_exec(m, m.x87, line)
                except RX.Unsupported as e:
                    raise Unsupported("x87 " + str(e))
        return m
    if len(asm) == 1 and t["cat"] == "string":
        p = asm[0].split()
        exec_string(m, p[0] if len(p) == 2 else None, p[-1])
    elif len(asm) == 1:
        line = asm[0]
        mn, _, rest = line.partition(" ")
        if mn == "lock":
            mn2, _, rest = rest.partition(" ")
            mn = "lock " + mn2
        ops = split_ops(rest)
        if t["cat"] in SIMD_CATS:
            exec_fp(m, mn, ops)
        else:
            exec_int(m, mn, ops)
    elif len(asm) == 4 and asm[0].startswith("j") and asm[2] == "1:":
        mn = asm[0].split()[0]
        taken = False
        if mn in ("jrcxz", "jecxz"):
            taken = (m.g[1] if mn == "jrcxz" else m.g[1] & M(32)) == 0
        elif mn.startswith("j"):
            taken = cond(m, mn[1:])
        if not taken:
            exec_int(m, "mov", ["eax", "0x1111"])
        if asm[3] != "nop":
            exec_int(m, "mov", ["ecx", "0x2222"])
    elif len(asm) == 4 and asm[0].startswith("loop") and asm[2] == "1:":
        mn = asm[0].split()[0]
        m.g[1] = (m.g[1] - 1) & M(64)
        taken = m.g[1] != 0 and (mn == "loop" or (mn == "loope" and m.f(ZF)) or (mn == "loopne" and not m.f(ZF)))
        if not taken:
            exec_int(m, "mov", ["eax", "0x1111"])
    else:
        raise Unsupported("multi-instruction snippet")
    return m


def ftz_guard(t, m):
    """With MXCSR.FTZ the model computes the unflushed result; that is exact
    unless some result lane is denormal (then FTZ would have flushed it)."""
    if not (m.mxcsr & 0x8000) or t["cat"] not in SIMD_CATS:
        return
    mn = t["asm"][0].split()[0]
    ew = 16 if mn.endswith("ph") else 64 if re.search(r"(pd|sd)$", mn) else 32
    mbits, ebits = SF.FMT[ew]
    first = split_ops(t["asm"][0].partition(" ")[2])[0]
    if not first.startswith(("xmm", "ymm")):
        return
    for r in [int(first[3:])]:
        y = bytes(m.ymm[r])
        for i in range(0, 32, ew // 8):
            x = int.from_bytes(y[i:i + ew // 8], "little")
            if (x >> mbits) & ((1 << ebits) - 1) == 0 and x & ((1 << mbits) - 1):
                raise Unsupported("FTZ with denormal result")


def compare(t, g, m):
    diffs = []
    undef = set(t["compare"]["undef"])
    for i, n in enumerate(R64):
        if n in undef:
            continue
        if int(g["gpr"][n], 16) != m.g[i]:
            diffs.append("%s golden=%s model=%#018x" % (n, g["gpr"][n], m.g[i]))
    mask = int(t["compare"]["rflags_mask"], 16)
    if (int(g["rflags"], 16) ^ m.fl) & mask:
        diffs.append("rflags golden=%s model=%#x mask=%#x" % (g["rflags"], m.fl, mask))
    gm = {}
    for x in g["mem"]:
        o = int(x["off"], 16)
        for k, b in enumerate(bytes.fromhex(x["hex"])):
            gm[o + k] = b
    mm = {i: m.mem[i] for i in range(len(m.mem)) if m.mem[i] != m.mem0[i]}
    if gm != mm:
        diffs.append("memory differs")
    if t["cat"] == "x87":
        fcw, fsw, ftw, sts = RX.state_out(m.x87)
        gx = g["x87"]
        fsm = int(t["compare"]["fsw_mask"], 16)
        if int(gx["fcw"], 16) != fcw:
            diffs.append("fcw golden=%s model=%#x" % (gx["fcw"], fcw))
        if (int(gx["fsw"], 16) ^ fsw) & fsm:
            diffs.append("fsw golden=%s model=%#x mask=%#x" % (gx["fsw"], fsw, fsm))
        if int(gx["ftw"], 16) != ftw:
            diffs.append("ftw golden=%s model=%#04x" % (gx["ftw"], ftw))
        for i in range(8):
            if sts[i] is not None and bytes.fromhex(gx["st"][i]) != sts[i]:
                diffs.append("st(%d) golden=%s model=%s" % (i, gx["st"][i], sts[i].hex()))
    if t["cat"] in SIMD_CATS:
        for r in range(16):
            if bytes.fromhex(g["ymm"][r]) != bytes(m.ymm[r]):
                diffs.append("ymm%d golden=%s model=%s" % (r, g["ymm"][r], bytes(m.ymm[r]).hex()))
    return diffs


def review_category(args):
    cdir, gdir, cat = args
    stats = collections.Counter()
    disagree = []
    unsupported = collections.Counter()
    corpus = {t["id"]: t for t in dtlib.load_jsonl(os.path.join(cdir, cat + ".jsonl"))}
    for g in dtlib.load_jsonl(os.path.join(gdir, cat + ".jsonl")):
        t = corpus[g["id"]]
        try:
            m = model(t)
            ftz_guard(t, m)
            if g["exception"] != "none":
                d = ["golden faulted %s, model did not" % g["exception"]]
            else:
                d = compare(t, g, m)
        except DivideError:
            d = [] if g["exception"] == "DE" else ["model #DE, golden %s" % g["exception"]]
        except RS.GPFault:
            d = [] if g["exception"] == "GP" else ["model #GP, golden %s" % g["exception"]]
        except Unsupported as e:
            stats["not_modelled"] += 1
            unsupported[str(e).split(":")[0]] += 1
            continue
        except Exception as e:  # model bug: report, never hide
            d = ["MODEL ERROR %s: %s" % (type(e).__name__, e)]
        if d:
            stats["disagree"] += 1
            entry = {"id": t["id"], "asm": t["asm"], "diffs": d}
            reason = classify_nan_only(t, g, m) if t["cat"] in SIMD_CATS and g["exception"] == "none" else None
            if reason:
                entry["correction"] = {"set": {"ymm": [bytes(y).hex() for y in m.ymm]}, "reason": reason}
            elif t["cat"] == "x87" and g["exception"] == "none":
                c = classify_x87(t, g, m)
                if c:
                    entry["correction"] = c
            disagree.append(entry)
        else:
            stats["agree"] += 1
    return dict(stats), disagree, dict(unsupported)


X87_REASONS = {
    "C1": "QEMU does not report the C1 round-up indicator (SDM Vol.1 8.1.3.3: C1=1 when the result was rounded up)",
    "DE": "QEMU does not raise DE for denormal x87 operands (SDM Vol.1 8.5.2 denormal-operand exception)",
    "PC": "QEMU applies precision control to FLD/FCOM memory operands; PC only affects FADD/FSUB/FMUL/FDIV/FSQRT results (SDM Vol.1 8.1.5.2)",
    "SF": "QEMU does not detect x87 stack overflow/underflow (SDM Vol.1 8.5.1.1: IE+SF, C1, real indefinite)",
}


def classify_x87(t, g, m):
    """Correction for x87 records where QEMU deviates in one of the known ways."""
    d = compare(t, g, m)
    words = " ".join(t["asm"])
    for x in d:
        head = x.split()[0]
        if head in ("fsw", "ftw") or head.startswith("st("):
            continue
        if head == "rax" and "fnstsw" in words:
            continue
        return None
    fcw, fsw, ftw, sts = RX.state_out(m.x87)
    gfsw = int(g["x87"]["fsw"], 16)
    dbits = (gfsw ^ fsw) & int(t["compare"]["fsw_mask"], 16)
    reasons = []
    if dbits & RX.C1 and not (dbits & RX.SFLT):
        reasons.append("C1")
    if dbits & RX.DE:
        reasons.append("DE")
    if dbits & RX.SFLT:
        reasons.append("SF")
    pc = (int(t["init"]["x87"]["fcw"], 16) >> 8) & 3
    if (dbits & RX.PE or any(x.startswith("st(") for x in d)) and pc != 3 and re.search(r"\b(fld|fcom)\b.*ptr", words):
        reasons.append("PC")
    leftover = dbits & ~(RX.C1 | RX.DE | RX.SFLT | RX.IE | RX.PE | RX.C0 | RX.C2 | RX.C3)
    if not reasons or leftover:
        return None
    if any(x.startswith("st(") for x in d) and not ({"SF", "PC"} & set(reasons)):
        return None
    st_hex = list(g["x87"]["st"])
    for i in range(8):
        if sts[i] is not None:
            st_hex[i] = sts[i].hex()
    newset = {"x87": {"fcw": "0x%x" % fcw, "fsw": "0x%x" % fsw, "ftw": "0x%02x" % ftw, "st": st_hex}}
    if "fnstsw" in words:
        newset["gpr"] = {"rax": "0x%016x" % m.g[0]}
    return {"set": newset, "reason": "; ".join(X87_REASONS[r] for r in reasons)}


def classify_nan_only(t, g, m):
    """A disagreement qualifies for a golden correction only if GPRs, flags
    and memory agree and every differing YMM lane is a NaN in BOTH the golden
    and the model, i.e. only the NaN-propagation choice differs."""
    if any(not x.startswith("ymm") for x in compare(t, g, m)):
        return None
    mn = t["asm"][0].split()[0]
    ew = 64 if re.search(r"(pd|sd)$", mn) else 32
    for r in range(16):
        gy, my = bytes.fromhex(g["ymm"][r]), bytes(m.ymm[r])
        for i in range(0, 32, ew // 8):
            a, b = int.from_bytes(gy[i:i + ew // 8], "little"), int.from_bytes(my[i:i + ew // 8], "little")
            if a != b and not (SF.is_nan(SF.decode(a, ew)) and SF.is_nan(SF.decode(b, ew))):
                return None
    return ("QEMU applies the x87 NaN rule (larger significand / QNaN preferred) to SSE/AVX; "
            "x86 SSE/AVX return the first source NaN, quieted (SDM Vol.1 Table 4-7; Intel FP "
            "reference sheet v2.13)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("corpus")
    ap.add_argument("golden")
    ap.add_argument("--show", type=int, default=40)
    ap.add_argument("--report")
    ap.add_argument("--emit-corrections", help="write NaN-propagation golden corrections (JSON)")
    ap.add_argument("--ignore-corrected", action="store_true",
                    help="count golden records already marked corrected as agreeing")
    a = ap.parse_args()
    man = json.load(open(os.path.join(a.corpus, "manifest.json")))
    import multiprocessing
    with multiprocessing.Pool() as pool:
        parts = pool.map(review_category, [(a.corpus, a.golden, c) for c in man["categories"]])
    stats = {c: collections.Counter(p[0]) for c, p in zip(man["categories"], parts)}
    disagree = [d for p in parts for d in p[1]]
    unsupported = collections.Counter()
    for p in parts:
        unsupported.update(p[2])
    tot = collections.Counter()
    print("%-8s %7s %9s %13s" % ("category", "agree", "disagree", "not_modelled"))
    for c in man["categories"]:
        s = stats[c]
        tot.update(s)
        print("%-8s %7d %9d %13d" % (c, s["agree"], s["disagree"], s["not_modelled"]))
    print("%-8s %7d %9d %13d" % ("TOTAL", tot["agree"], tot["disagree"], tot["not_modelled"]))
    for d in disagree[:a.show]:
        print("DISAGREE %s [%s]" % (d["id"], " ; ".join(d["asm"])))
        for x in d["diffs"][:4]:
            print("    " + x)
    if a.emit_corrections:
        corr = {d["id"]: d["correction"] for d in disagree if "correction" in d}
        with open(a.emit_corrections, "w") as f:
            json.dump(corr, f, indent=1, sort_keys=True)
        print("wrote %d golden corrections to %s" % (len(corr), a.emit_corrections))
    if a.report:
        with open(a.report, "w") as f:
            json.dump({"per_category": stats, "totals": tot, "disagreements": disagree,
                       "not_modelled_reasons": unsupported}, f, indent=1)
    sys.exit(1 if tot["disagree"] else 0)


if __name__ == "__main__":
    main()
