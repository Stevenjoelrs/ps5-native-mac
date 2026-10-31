"""core.py — test-case model shared by all corpus categories.

A test is ONE snippet of x86-64 code (usually a single instruction) executed
from a fully specified initial state. Every register not set by the
category is filled from a deterministic per-test RNG (seeded from the test
id), so every run of the generator produces the identical corpus.

Comparison metadata recorded per test (consumed by tools/dt_compare.py):
  rflags_mask  RFLAGS bits whose final value is architecturally defined
               (intersection of Intel SDM and AMD APM definitions; Zen 2 is the
               PS5 CPU, so where AMD leaves a flag undefined we do too).
  undef        state elements whose final value is undefined:
               "rax".."r15", "ymmN", "ymmN.hi", "mxcsr.flags", "x87".
  fsw_mask     x87 status-word bits to compare (C0..C3 are undefined after
               most arithmetic).
"""
import hashlib
import random
import struct
import sys
import os

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import dtlib  # noqa: E402
from dtlib import CF, PF, AF, ZF, SF, DF, OF, STATUS, ARENA_BASE, DEFAULT_RSP  # noqa: E402,F401
from dtlib import TF_USES_AVX, TF_USES_X87  # noqa: E402,F401

ALLF = STATUS | DF
MEMBASE = "r15"                         # reserved: always points into the arena data area
DATA_OFF = 0x2000                       # r15 = ARENA_BASE + DATA_OFF (+ small offset)

R64 = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
       "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]
R32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
       "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d"]
R16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
       "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"]
R8 = ["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil",
      "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b"]
H8 = {"ah": 0, "ch": 1, "dh": 2, "bh": 3}
REGS = {8: R8, 16: R16, 32: R32, 64: R64}
PTR = {8: "byte ptr", 16: "word ptr", 32: "dword ptr", 64: "qword ptr",
       128: "xmmword ptr", 256: "ymmword ptr", 80: "tbyte ptr"}

# GPR indices usable as random operands (not rsp, not the memory base r15).
OPERAND_IDX = [0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14]


def regname(idx, w):
    return REGS[w][idx]


def mask(w):
    return (1 << w) - 1


def edge_values(w):
    m = mask(w)
    smax = (1 << (w - 1)) - 1
    smin = 1 << (w - 1)
    return [0, 1, 2, m, m - 1, smax, smin, smax - 1, smin + 1, 0x55555555_55555555 & m,
            0xAAAAAAAA_AAAAAAAA & m, 0x80 & m, 0x7F, 0xFF & m, 0x0F0F0F0F_0F0F0F0F & m]


# ---------------------------------------------------------------- FP value pools
def f32b(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def f64b(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


F32_SPECIAL = [0x00000000, 0x80000000, f32b(1.0), f32b(-1.0), f32b(1.5), f32b(0.5), f32b(-2.5),
               f32b(3.0), f32b(3.14159265), 0x00000001, 0x807FFFFF, 0x00400000, 0x00800000,
               0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000,
               0x7FC12345, 0x7F800001, 0xFF812345, 0x7FBFFFFF, f32b(16777217.0), f32b(2.5),
               f32b(-0.5), f32b(1e10), f32b(-3e9), f32b(2147483648.0), f32b(-2147483904.0),
               f32b(65504.0), f32b(65520.0), f32b(6.1e-5), f32b(5.96e-8)]
F64_SPECIAL = [0, 0x8000000000000000, f64b(1.0), f64b(-1.0), f64b(1.5), f64b(0.5), f64b(-2.5),
               f64b(3.0), f64b(3.141592653589793), 1, 0x800FFFFFFFFFFFFF, 0x0008000000000000,
               0x0010000000000000, 0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF, 0x7FF0000000000000,
               0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000000, 0x7FF8000000012345,
               0x7FF0000000000001, 0xFFF0000000012345, f64b(9007199254740993.0), f64b(2.5),
               f64b(1e300), f64b(-1e-300), f64b(2147483648.0), f64b(-2147483649.0),
               f64b(9.2233720368547758e18), f64b(1e-310), f64b(3.4028235677973366e38),
               f64b(1.401298464324817e-45)]


class State:
    """Initial architectural state of one test (mutable while building)."""

    def __init__(self, rng):
        self.rng = rng
        self.gpr = [self.rand64() for _ in range(16)]
        self.gpr[4] = DEFAULT_RSP
        self.gpr[15] = ARENA_BASE + DATA_OFF
        self.rflags = 0x202 | self.rand_status()
        self.mxcsr = 0x1F80
        self.fcw, self.fsw, self.ftw = 0x037F, 0, 0
        self.st = [bytes(10)] * 8
        self.ymm = [self.rand_vec("mixed") for _ in range(16)]
        self.mem = []          # (off, bytes)

    # ---- random helpers
    def rand64(self):
        r = self.rng.random()
        if r < 0.35:
            return self.rng.getrandbits(64)
        if r < 0.55:
            return self.rng.getrandbits(self.rng.choice([4, 8, 12, 16, 31, 32]))
        v = self.rng.choice(edge_values(self.rng.choice([8, 16, 32, 64])))
        return v & mask(64)

    def rand_w(self, w):
        """Value of width w biased toward edge cases."""
        if self.rng.random() < 0.45:
            return self.rng.choice(edge_values(w)) & mask(w)
        return self.rng.getrandbits(w)

    def rand_status(self):
        return sum(f for f in (CF, PF, AF, ZF, SF, OF) if self.rng.random() < 0.5)

    def lane(self, kind):
        rng = self.rng
        if kind == "ps":
            return struct.pack("<I", rng.choice(F32_SPECIAL) if rng.random() < 0.45 else
                               f32b(rng.uniform(-1e4, 1e4)) if rng.random() < 0.7 else rng.getrandbits(32))
        if kind == "pd":
            return struct.pack("<Q", rng.choice(F64_SPECIAL) if rng.random() < 0.45 else
                               f64b(rng.uniform(-1e6, 1e6)) if rng.random() < 0.7 else rng.getrandbits(64))
        if kind == "int":
            c = rng.random()
            if c < 0.5:
                return rng.getrandbits(32).to_bytes(4, "little")
            return bytes(rng.choice([0, 0x80, 0x7F, 0xFF, 0x01, 0xFE, rng.getrandbits(8)]) for _ in range(4))
        # mixed
        return self.lane(rng.choice(["ps", "int", "int"]))

    def rand_vec(self, kind, nbytes=32):
        out = b""
        while len(out) < nbytes:
            out += self.lane(kind)
        return out[:nbytes]

    # ---- setters
    def set_gpr(self, idx, value, w=64):
        """Set the low w bits of register idx, keep upper bits random (tests
        partial-register merge / zero-extension)."""
        value &= mask(w)
        if w == 64:
            self.gpr[idx] = value
        else:
            self.gpr[idx] = (self.gpr[idx] & ~mask(w) & mask(64)) | value

    def set_h8(self, name, value):
        idx = H8[name]
        self.gpr[idx] = (self.gpr[idx] & ~0xFF00) | ((value & 0xFF) << 8)

    def set_flags(self, status, df=0):
        self.rflags = 0x202 | (status & STATUS) | (DF if df else 0)

    def patch(self, off, data):
        assert 0 <= off and off + len(data) <= dtlib.ARENA_SIZE
        self.mem.append((off, bytes(data)))

    def mem_operand(self, w, value=None, data=None, align=None, disp=None):
        """Return an Intel memory operand string addressing [r15+disp] and
        patch the arena with `value` (int, w bits) or raw `data`."""
        rng = self.rng
        if disp is None:
            a = align or max(1, w // 8 if w <= 64 else 16)
            disp = rng.randrange(0, 0x200 // a) * a
            if align is None and w <= 64 and rng.random() < 0.25:
                disp += rng.randrange(1, 8)   # integer ops: unaligned is legal
        if data is None:
            nb = (w + 7) // 8
            if value is None:
                value = rng.getrandbits(nb * 8)
            data = value.to_bytes(nb, "little")
        self.patch(DATA_OFF + disp, data)
        return "%s [r15+%d]" % (PTR.get(w, ""), disp) if w in PTR else "[r15+%d]" % disp

    def to_json(self):
        return {
            "gpr": {R64[i]: "0x%016x" % self.gpr[i] for i in range(16)},
            "rflags": "0x%x" % self.rflags,
            "mxcsr": "0x%x" % self.mxcsr,
            "x87": {"fcw": "0x%x" % self.fcw, "fsw": "0x%x" % self.fsw, "ftw": "0x%02x" % self.ftw,
                    "st": [s.hex() for s in self.st]},
            "ymm": [y.hex() for y in self.ymm],
        }


class Corpus:
    def __init__(self):
        self.tests = []
        self.counters = {}
        self.ids = set()

    def new(self, cat, name):
        key = (cat, name)
        n = self.counters.get(key, 0)
        self.counters[key] = n + 1
        tid = "%s.%s.%04d" % (cat, name, n)
        assert tid not in self.ids and len(tid) < 64, tid
        self.ids.add(tid)
        seed = int.from_bytes(hashlib.sha256(tid.encode()).digest()[:8], "little")
        rng = random.Random(seed)
        return tid, rng, State(rng)

    def add(self, tid, cat, st, asm, rflags_mask=ALLF, undef=(), expect="none",
            fsw_mask=0xFFFF, notes="", tflags=0):
        if isinstance(asm, str):
            asm = [asm]
        if cat in ("sse", "avx", "avx2", "fma", "f16c") and denormal_fp_input(st, asm):
            # Review finding: the reference emulator never sets MXCSR.DE for denormal
            # source operands, so the golden DE bit is not trustworthy here.
            undef = tuple(undef) + ("mxcsr.DE",)
        self.tests.append({
            "id": tid, "cat": cat, "asm": list(asm), "init": st.to_json(),
            "mem": [{"off": "0x%x" % o, "hex": d.hex()} for o, d in st.mem],
            "compare": {"rflags_mask": "0x%x" % rflags_mask, "undef": sorted(set(undef)),
                        "fsw_mask": "0x%x" % fsw_mask},
            "expect": expect, "notes": notes, "tflags": tflags,
        })


def denormal_fp_input(st, asm):
    """True if an FP instruction reads a denormal lane (with MXCSR.DAZ clear)."""
    import re
    if st.mxcsr & 0x40:
        return False
    mn = asm[0].split()[0]
    if re.search(r"(ps|ss)$", mn) or mn.startswith("vcvtps2ph"):
        ew, mb, eb = 32, 23, 8
    elif re.search(r"(pd|sd)$", mn):
        ew, mb, eb = 64, 52, 11
    elif mn.startswith("vcvtph2ps"):
        ew, mb, eb = 16, 10, 5
    else:
        return False
    blobs = [st.ymm[int(r)] for r in re.findall(r"[xy]mm(\d+)", asm[0])] + [d for _, d in st.mem]
    for b in blobs:
        for i in range(0, len(b) - ew // 8 + 1, ew // 8):
            x = int.from_bytes(b[i:i + ew // 8], "little")
            if (x >> mb) & ((1 << eb) - 1) == 0 and x & ((1 << mb) - 1):
                return True
    return False


# ---------------------------------------------------------------- x87 helpers
def f80_from_float(x):
    """Exact 80-bit extended encoding of a Python float (double)."""
    b = f64b(x)
    sign = b >> 63
    e = (b >> 52) & 0x7FF
    m = b & ((1 << 52) - 1)
    if e == 0x7FF:
        se = (sign << 15) | 0x7FFF
        mant = (1 << 63) | (m << 11)          # inf: 0x8000.., NaN keeps payload (quiet bit kept)
    elif e == 0:
        if m == 0:
            se, mant = sign << 15, 0
        else:                                  # double denormal -> normal extended
            shift = 52 - m.bit_length() + 1
            exp = -1022 - shift
            mant = (m << (11 + shift))
            se = (sign << 15) | (exp + 16383)
    else:
        se = (sign << 15) | (e - 1023 + 16383)
        mant = (1 << 63) | (m << 11)
    return mant.to_bytes(8, "little") + se.to_bytes(2, "little")


def f80_raw(sign, exp, mant):
    return mant.to_bytes(8, "little") + ((sign << 15) | exp).to_bytes(2, "little")


def x87_push_values(st, values):
    """Initial x87 stack: values[0] is ST(0). TOP = 8 - len(values)."""
    n = len(values)
    top = (8 - n) & 7
    st.fsw = (st.fsw & ~0x3800) | (top << 11)
    st.ftw = 0
    regs = [bytes(10)] * 8
    for i, v in enumerate(values):
        phys = (top + i) & 7
        st.ftw |= 1 << phys
        regs[i] = v if isinstance(v, bytes) else f80_from_float(v)
    st.st = regs
