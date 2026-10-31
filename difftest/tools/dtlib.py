"""dtlib — Python mirror of abi/difftest_abi.h (ABI v1).

Packs corpus records (corpus/*.jsonl -> corpus.dtbin), unpacks result files
(*.dtres) and converts states to/from the JSON form used by the corpus and
golden files. Keep in sync with difftest_abi.h (offsets asserted there).
"""
import json
import struct

ABI_VERSION = 1
ARENA_BASE = 0x0000000700000000
ARENA_SIZE = 0x10000
DEFAULT_RSP = ARENA_BASE + 0xF000
CODE_BASE = 0x0000000600000000

GPR_NAMES = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
             "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]
CF, PF, AF, ZF, SF, DF, OF = 0x1, 0x4, 0x10, 0x40, 0x80, 0x400, 0x800
STATUS = CF | PF | AF | ZF | SF | OF

EXC_NAMES = {0: "none", 1: "DE", 2: "UD", 3: "GP", 4: "PF", 5: "AC", 6: "BP",
             7: "XM", 8: "MF", 15: "OTHER"}
EXC_CODES = {v: k for k, v in EXC_NAMES.items()}

VALID_GPR, VALID_RFLAGS, VALID_XMM, VALID_YMM_HI, VALID_X87, VALID_MXCSR = 1, 2, 4, 8, 16, 32
VALID_ALL = 0x3F

TF_EXPECT_FAULT, TF_LITMUS, TF_USES_X87, TF_USES_AVX = 1, 2, 4, 8

STATE_SIZE = 0x330
HDR_FMT = "<8sIIQQQ32s"        # 72 bytes
CREC_FMT = "<64sQIII4x"         # + state = 904
RREC_FMT = "<64sII"             # + state = 888


def arena_pattern(off):
    return (off * 0x9D + (off >> 8) * 0x3B + 0x5A) & 0xFF


_PATTERN = bytes(arena_pattern(o) for o in range(ARENA_SIZE))


def initial_arena(patches):
    a = bytearray(_PATTERN)
    for off, data in patches:
        a[off:off + len(data)] = data
    return a


def pad8(b):
    return b + b"\0" * ((-len(b)) % 8)


# ---------------------------------------------------------------- state <-> bytes
def pack_state(s):
    """s: dict with gpr(list16 int), rflags, mxcsr, exception, fault_off,
    fcw, fsw, ftw, st(list8 bytes10), ymm(list16 bytes32), valid."""
    b = bytearray(STATE_SIZE)
    struct.pack_into("<16Q", b, 0, *s["gpr"])
    struct.pack_into("<QIIQHHB", b, 0x80, s["rflags"], s["mxcsr"], s.get("exception", 0),
                     s.get("fault_off", 0), s["fcw"], s["fsw"], s["ftw"])
    for i in range(8):
        b[0xA0 + 16 * i:0xA0 + 16 * i + 10] = s["st"][i]
    for r in range(16):
        b[0x120 + 32 * r:0x140 + 32 * r] = s["ymm"][r]
    struct.pack_into("<I", b, 0x320, s.get("valid", 0))
    return bytes(b)


def unpack_state(b):
    gpr = list(struct.unpack_from("<16Q", b, 0))
    rflags, mxcsr, exc, foff, fcw, fsw, ftw = struct.unpack_from("<QIIQHHB", b, 0x80)
    st = [bytes(b[0xA0 + 16 * i:0xA0 + 16 * i + 10]) for i in range(8)]
    ymm = [bytes(b[0x120 + 32 * r:0x140 + 32 * r]) for r in range(16)]
    valid, = struct.unpack_from("<I", b, 0x320)
    return dict(gpr=gpr, rflags=rflags, mxcsr=mxcsr, exception=exc, fault_off=foff,
                fcw=fcw, fsw=fsw, ftw=ftw, st=st, ymm=ymm, valid=valid)


# ---------------------------------------------------------------- JSON forms
def h64(v):
    return "0x%016x" % v


def state_to_json(s, full=True):
    j = {
        "gpr": {GPR_NAMES[i]: h64(s["gpr"][i]) for i in range(16)},
        "rflags": "0x%x" % s["rflags"],
        "mxcsr": "0x%x" % s["mxcsr"],
        "x87": {"fcw": "0x%x" % s["fcw"], "fsw": "0x%x" % s["fsw"], "ftw": "0x%02x" % s["ftw"],
                "st": [x.hex() for x in s["st"]]},
        "ymm": [y.hex() for y in s["ymm"]],
    }
    return j


def state_from_json(j):
    return dict(
        gpr=[int(j["gpr"][n], 16) for n in GPR_NAMES],
        rflags=int(j["rflags"], 16), mxcsr=int(j["mxcsr"], 16),
        fcw=int(j["x87"]["fcw"], 16), fsw=int(j["x87"]["fsw"], 16), ftw=int(j["x87"]["ftw"], 16),
        st=[bytes.fromhex(x) for x in j["x87"]["st"]],
        ymm=[bytes.fromhex(y) for y in j["ymm"]],
        exception=0, fault_off=0, valid=0)


# ---------------------------------------------------------------- corpus pack
def pack_corpus(tests, path, producer="gen_corpus.py"):
    """tests: list of corpus JSON dicts (with code_addr/code_hex filled)."""
    out = bytearray(struct.pack(HDR_FMT, b"DTCORPS1", ABI_VERSION, len(tests), ARENA_BASE,
                                ARENA_SIZE, CODE_BASE, producer.encode()[:31]))
    for t in tests:
        code = bytes.fromhex(t["code_hex"])
        patches = [(int(m["off"], 16), bytes.fromhex(m["hex"])) for m in t.get("mem", [])]
        flags = 0
        if t.get("expect", "none") != "none":
            flags |= TF_EXPECT_FAULT
        if t.get("litmus"):
            flags |= TF_LITMUS
        flags |= t.get("tflags", 0)
        idb = t["id"].encode()
        assert len(idb) < 64, t["id"]
        out += struct.pack(CREC_FMT, idb, int(t["code_addr"], 16), len(code), len(patches), flags)
        out += pack_state(state_from_json(t["init"]))
        out += pad8(code)
        for off, data in patches:
            out += struct.pack("<II", off, len(data)) + pad8(data)
    with open(path, "wb") as f:
        f.write(out)


# ---------------------------------------------------------------- results
def read_results(path):
    with open(path, "rb") as f:
        b = f.read()
    magic, ver, count, abase, asize, cbase, prod = struct.unpack_from(HDR_FMT, b, 0)
    if magic != b"DTRESLT1" or ver != ABI_VERSION:
        raise ValueError("%s: not an ABI v%d result file" % (path, ABI_VERSION))
    p = struct.calcsize(HDR_FMT)
    res = []
    for _ in range(count):
        idb, status, nch = struct.unpack_from(RREC_FMT, b, p)
        p += struct.calcsize(RREC_FMT)
        st = unpack_state(b[p:p + STATE_SIZE])
        p += STATE_SIZE
        ch = []
        for _ in range(nch):
            off, ln = struct.unpack_from("<II", b, p)
            p += 8
            ch.append((off, bytes(b[p:p + ln])))
            p += ln + ((-ln) % 8)
        res.append(dict(id=idb.rstrip(b"\0").decode(), status=status, state=st, changes=ch))
    return prod.rstrip(b"\0").decode(), res


def result_to_golden(r):
    s = r["state"]
    g = {"id": r["id"], "status": r["status"], "exception": EXC_NAMES.get(s["exception"], "OTHER"),
         "valid": "0x%x" % s["valid"]}
    if s["exception"]:
        g["fault_off"] = s["fault_off"]
    g.update(state_to_json(s))
    g["mem"] = [{"off": "0x%x" % off, "hex": d.hex()} for off, d in r["changes"]]
    return g


def load_jsonl(path):
    with open(path) as f:
        return [json.loads(l) for l in f if l.strip()]


def write_jsonl(path, rows):
    with open(path, "w") as f:
        for r in rows:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")
