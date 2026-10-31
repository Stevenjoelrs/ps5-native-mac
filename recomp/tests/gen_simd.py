#!/usr/bin/env python3
"""Generate SIMD / string / 8-16-bit div / BMI differential snippets.

Each snippet simd_N(State* rdi) loads all 16 ymm registers, MXCSR and the GPRs (except rsp, rdi
and r15) from the state, points r15 at a 256-byte memory area inside the state, sets data-dependent
flags (add r14, r13), runs the instruction(s), and stores everything back (plus the defined flags).
The same .S is run natively on x86 (qemu-x86_64 -cpu max) and recompiled to arm64.

Usage: gen_simd.py out.S out_meta.h [group,group,...]
Groups: str div bmi sse sse2 sse3 ssse3 sse41 sse42 avx avx2 fma f16c golden review crypto (crypto: opt-in)

QEMU caveat (difftest REVIEW.md): QEMU picks between two NaN operands with the x87 rule, while
SSE/AVX return the first source NaN. FP snippets therefore come in variants that allow NaNs in
only ONE source register (the `nan` mask); the two-NaN rule is covered by difftest's corrected
goldens and by the hand-checked golden snippets at the end of this file.
"""
import sys

CF, PF, ZF, SF, OF = 1, 2, 4, 8, 16
ALL = CF | PF | ZF | SF | OF
ALLNAN = (1 << 17) - 1
MEM = 1 << 16

snips = []  # dict(lines, mask, fp, nan, states, desc, group)


def add(group, lines, mask=ALL, fp=False, nan=ALLNAN, states=None, desc=None):
    if isinstance(lines, str):
        lines = [lines]
    desc = desc or "; ".join(lines)
    if any(k in desc for k in ("rcpps", "rcpss", "rsqrtps", "rsqrtss")):
        desc = "APPROX " + desc  # architecturally approximate: compared with tolerance (compare_simd.py)
    snips.append(dict(lines=lines, mask=mask, fp=fp, nan=nan, states=states or (8 if fp else 24), desc=desc, group=group))


def R(i):
    return 1 << i


X = lambda i: f"xmm{i}"
Y = lambda i: f"ymm{i}"
XP = lambda off: f"xmmword ptr [r15 + {off}]"
YP = lambda off: f"ymmword ptr [r15 + {off}]"
QP = lambda off: f"qword ptr [r15 + {off}]"
DP = lambda off: f"dword ptr [r15 + {off}]"
WP = lambda off: f"word ptr [r15 + {off}]"
BP = lambda off: f"byte ptr [r15 + {off}]"


def int_bin(group, op, vex256=True, legacy=True, imm=None, mem=True):
    t = "" if imm is None else f", {imm}"
    if legacy:
        add(group, f"{op} xmm1, xmm2{t}")
        if mem:
            add(group, f"{op} xmm9, {XP(32)}{t}")
        add(group, f"{op} xmm3, xmm3{t}")
    add(group if not legacy else "avx", f"v{op} xmm4, xmm5, xmm14{t}")
    if mem:
        add(group if not legacy else "avx", f"v{op} xmm10, xmm11, {XP(48)}{t}")
    if vex256:
        g = "avx2"
        add(g, f"v{op} ymm6, ymm7, ymm8{t}")
        add(g, f"v{op} ymm12, ymm13, {YP(64)}{t}")


def fp_bin(group, op, scalar=None, v256=True, imm=None, legacy=True, memp=None):
    """op ends in ps/pd/ss/sd. Variants allow NaNs in src1 only or in src2 only."""
    t = "" if imm is None else f", {imm}"
    sc = scalar if scalar is not None else op[-2] in "s" and op[-1] in "sd" and op[-2:] in ("ss", "sd")
    mp = (DP if op.endswith("ss") else QP) if sc else XP
    if memp:
        mp = memp
    if legacy:
        add(group, f"{op} xmm1, xmm2{t}", fp=True, nan=R(1))
        add(group, f"{op} xmm1, xmm2{t}", fp=True, nan=R(2))
        add(group, f"{op} xmm9, {mp(32)}{t}", fp=True, nan=R(9))
        add(group, f"{op} xmm9, {mp(32)}{t}", fp=True, nan=MEM)
    add("avx", f"v{op} xmm4, xmm5, xmm14{t}", fp=True, nan=R(5))
    add("avx", f"v{op} xmm4, xmm5, xmm14{t}", fp=True, nan=R(14))
    add("avx", f"v{op} xmm10, xmm11, {mp(48)}{t}", fp=True, nan=MEM)
    if v256 and not sc:
        add("avx", f"v{op} ymm6, ymm7, ymm8{t}", fp=True, nan=R(7))
        add("avx", f"v{op} ymm6, ymm7, ymm8{t}", fp=True, nan=R(8))
        add("avx", f"v{op} ymm12, ymm13, {YP(64)}{t}", fp=True, nan=R(13))


def un(group, op, fp=False, imm=None, v256=True, srcsz=16, avxgroup="avx", legacy=True):
    """packed unary: op dst, src[, imm]. srcsz = bytes read by the 128-bit form."""
    t = "" if imm is None else f", {imm}"
    mp = {16: XP, 8: QP, 4: DP, 2: WP}[srcsz]
    if legacy:
        add(group, f"{op} xmm1, xmm2{t}", fp=fp)
        add(group, f"{op} xmm9, {mp(32)}{t}", fp=fp)
    add(avxgroup, f"v{op} xmm4, xmm14{t}", fp=fp)
    add(avxgroup, f"v{op} xmm10, {mp(48)}{t}", fp=fp)
    if v256:
        m2 = {16: YP, 8: XP, 4: QP, 2: DP}[srcsz]
        src = "ymm8" if srcsz == 16 else "xmm8"
        add(avxgroup, f"v{op} ymm6, {src}{t}", fp=fp)
        add(avxgroup, f"v{op} ymm12, {m2(64)}{t}", fp=fp)


# ---------------------------------------------------------------- string ops
for sz, sfx in ((1, "b"), (2, "w"), (4, "d"), (8, "q")):
    pre = ["lea rsi, [r15 + 32]", "lea rdi, [r15 + 128]"]
    post = ["sub rsi, r15", "sub rdi, r15"]
    add("str", pre + [f"movs{sfx}"] + post, 0, desc=f"movs{sfx}")
    add("str", pre + [f"stos{sfx}"] + post, 0, desc=f"stos{sfx}")
    add("str", pre + [f"lods{sfx}"] + post, 0, desc=f"lods{sfx}")
    add("str", pre + [f"cmps{sfx}"] + post, ALL, desc=f"cmps{sfx}")
    add("str", pre + [f"scas{sfx}"] + post, ALL, desc=f"scas{sfx}")
    add("str", ["std"] + pre + [f"movs{sfx}", f"cmps{sfx}", f"scas{sfx}", f"lods{sfx}", f"stos{sfx}", "cld"] + post, ALL, desc=f"DF=1 movs/cmps/scas/lods/stos{sfx}")
    n = 96 // sz
    add("str", pre + [f"and ecx, {n - 1}", f"rep movs{sfx}"] + post, 0, desc=f"rep movs{sfx}")
    add("str", pre + [f"and ecx, {n - 1}", f"rep stos{sfx}"] + post, 0, desc=f"rep stos{sfx}")
    add("str", pre + [f"and ecx, {n - 1}", f"rep lods{sfx}"] + post, 0, desc=f"rep lods{sfx}")
    add("str", pre + [f"and ecx, 7", f"repe cmps{sfx}"] + post, ALL, desc=f"repe cmps{sfx}")
    add("str", pre + [f"and ecx, 7", f"repne cmps{sfx}"] + post, ALL, desc=f"repne cmps{sfx}")
    add("str", pre + [f"and ecx, 15", f"repe scas{sfx}"] + post, ALL, desc=f"repe scas{sfx}")
    add("str", pre + [f"and ecx, 15", f"repne scas{sfx}"] + post, ALL, desc=f"repne scas{sfx}")
    add("str", ["std", "lea rsi, [r15 + 120]", "lea rdi, [r15 + 248]", f"and ecx, {(64 // sz) - 1}", f"rep movs{sfx}", "cld"] + post, 0, desc=f"std rep movs{sfx}")
    add("str", ["std", "lea rdi, [r15 + 248]", f"and ecx, {(64 // sz) - 1}", f"rep stos{sfx}", "cld", "sub rdi, r15"], 0, desc=f"std rep stos{sfx}")
    add("str", ["std", "lea rsi, [r15 + 64]", "lea rdi, [r15 + 160]", "and ecx, 7", f"repe cmps{sfx}", "cld"] + post, ALL, desc=f"std repe cmps{sfx}")
    # overlapping forward copy (pattern replication) and overlapping backward copy
    add("str", ["lea rsi, [r15 + 32]", f"lea rdi, [r15 + {32 + sz}]", f"and ecx, {(128 // sz) - 1 if sz < 8 else 15}", f"rep movs{sfx}"] + post, 0, desc=f"overlap fwd rep movs{sfx}")
    add("str", ["lea rsi, [r15 + 64]", "lea rdi, [r15 + 40]", "and ecx, 15", f"rep movs{sfx}"] + post, 0, desc=f"overlap fwd dst<src rep movs{sfx}")
    add("str", ["std", "lea rsi, [r15 + 120]", f"lea rdi, [r15 + {120 - sz}]", "and ecx, 7", f"rep movs{sfx}", "cld"] + post, 0, desc=f"overlap bwd rep movs{sfx}")
    add("str", ["std", "lea rsi, [r15 + 96]", "lea rdi, [r15 + 120]", "and ecx, 7", f"rep movs{sfx}", "cld"] + post, 0, desc=f"overlap bwd dst>src rep movs{sfx}")
    add("str", pre + ["xor ecx, ecx", f"repe cmps{sfx}"] + post, ALL, desc=f"repe cmps{sfx} rcx=0 keeps flags")
# F2 (REPNE) on MOVS/STOS/LODS acts as REP on the CPU; capstone drops it from the decoded prefixes (review RC-1)
for sfx, op in (("b", "a4"), ("d", "a5"), ("q", "48, 0xa5")):
    add("str", ["lea rsi, [r15 + 8]", "lea rdi, [r15 + 72]", "mov ecx, 6", f".byte 0xf2, 0x{op}"] + ["sub rsi, r15", "sub rdi, r15"], 0, desc=f"F2 movs{sfx} = rep movs{sfx}")
add("str", ["lea rdi, [r15 + 72]", "mov ecx, 5", ".byte 0xf2, 0xab"] + ["sub rdi, r15"], 0, desc="F2 stosd = rep stosd")
add("str", ["lea rsi, [r15 + 8]", "mov ecx, 5", ".byte 0xf2, 0xac"] + ["sub rsi, r15"], 0, desc="F2 lodsb = rep lodsb")
add("str", ["lea rsi, [r15 + 8]", "lea rdi, [r15 + 72]", "mov ecx, 5", ".byte 0xf3, 0x66, 0xa5"] + ["sub rsi, r15", "sub rdi, r15"], 0, desc="F3 66 A5 = rep movsw")
add("str", ["lea rsi, [r15 + 8]", "lea rdi, [r15 + 72]", "mov ecx, 5", ".byte 0x66, 0xf3, 0xa5"] + ["sub rsi, r15", "sub rdi, r15"], 0, desc="66 F3 A5 = rep movsw")
# repne scasb strlen idiom with a guaranteed terminator
add("str", ["lea rdi, [r15 + 16]", "mov byte ptr [r15 + 40], 0", "xor eax, eax", "mov rcx, -1", "repne scasb", "not rcx", "sub rdi, r15"], ALL, desc="strlen via repne scasb")

# ---------------------------------------------------------------- 8/16-bit div
for op in ("div", "idiv"):
    for bits, reg, mp in ((8, "bl", BP(16)), (16, "bx", WP(16))):
        if op == "div":
            fix8 = ["or bl, 1", "movzx eax, al"] if bits == 8 else ["or bx, 1", "xor edx, edx"]
            add("div", fix8 + [f"div {reg}"], 0, desc=f"div r{bits} (no overflow)")
            add("div", (["or byte ptr [r15 + 16], 0x81", "movzx eax, al"] if bits == 8 else ["or word ptr [r15 + 16], 0x8001", "and edx, 0x7fff"]) + [f"div {mp}"], 0, desc=f"div m{bits}")
        else:
            fix = ["or bl, 3", "movsx ax, al"] if bits == 8 else ["or bx, 3", "cwd"]
            add("div", fix + [f"idiv {reg}"], 0, desc=f"idiv r{bits} (sign-extended dividend)")
            add("div", (["mov bl, -7", "movsx ax, al"] if bits == 8 else ["mov bx, -7", "cwd"]) + [f"idiv {reg}"], 0, desc=f"idiv r{bits} negative divisor")
            add("div", (["or byte ptr [r15 + 16], 0x83", "movsx ax, al"] if bits == 8 else ["or word ptr [r15 + 16], 0x8003", "cwd"]) + [f"idiv {mp}"], 0, desc=f"idiv m{bits}")
# quotient that just fits
add("div", ["mov ax, 0x7f80", "mov bl, 0xff", "div bl"], 0)
add("div", ["mov ax, -32640", "mov bl, 0xff", "idiv bl"], 0, desc="idiv -32640/-1 -> fits? (q=32640 overflows) skipped") if False else None
add("div", ["mov ax, -16256", "mov bl, -128", "idiv bl"], 0, desc="idiv -16256/-128 = 127")
add("div", ["mov ax, 16384", "mov bl, -128", "idiv bl"], 0, desc="idiv 16384/-128 = -128")
add("div", ["mov dx, 0x7fff", "mov ax, 0x8000", "mov bx, -1", "idiv bx"] if False else ["mov dx, -1", "mov ax, 0x8000", "mov bx, 1", "idiv bx"], 0, desc="idiv -32768/1")

# ---------------------------------------------------------------- BMI1 / BMI2
for b, R_ in ((32, ["eax", "ebx", "ecx", "edx", "r9d", "r10d"]), (64, ["rax", "rbx", "rcx", "rdx", "r9", "r10"])):
    a, bb, c, d, e, f = R_
    mp = DP(8) if b == 32 else QP(8)
    add("bmi", f"andn {a}, {bb}, {c}", ZF | SF | CF | OF)
    add("bmi", f"andn {e}, {f}, {mp}", ZF | SF | CF | OF)
    add("bmi", [f"and {c}, 0x3f3f", f"bextr {a}, {bb}, {c}"], ZF | CF | OF, desc=f"bextr {b} (small start/len)")
    add("bmi", f"bextr {a}, {bb}, {c}", ZF | CF | OF)
    add("bmi", f"bextr {e}, {mp}, {f}", ZF | CF | OF)
    for op in ("blsi", "blsmsk", "blsr"):
        msk = (SF | CF | OF | ZF)
        add("bmi", f"{op} {a}, {bb}", msk)
        add("bmi", f"{op} {e}, {mp}", msk)
        add("bmi", [f"xor {bb}, {bb}", f"{op} {a}, {bb}"], msk, desc=f"{op} {b} zero")
    add("bmi", f"bzhi {a}, {bb}, {c}", ZF | SF | CF | OF)
    add("bmi", [f"and {c}, 0x7f", f"bzhi {a}, {bb}, {c}"], ZF | SF | CF | OF, desc=f"bzhi {b} small")
    add("bmi", f"bzhi {e}, {mp}, {f}", ZF | SF | CF | OF)
    for op in ("sarx", "shlx", "shrx"):
        add("bmi", f"{op} {a}, {bb}, {c}", ALL)
        add("bmi", f"{op} {e}, {mp}, {f}", ALL)
    for op in ("pdep", "pext"):
        add("bmi", f"{op} {a}, {bb}, {c}", ALL)
        add("bmi", f"{op} {e}, {f}, {mp}", ALL)
    for s in (0, 1, 7, b - 1):
        add("bmi", f"rorx {a}, {bb}, {s}", ALL)
    add("bmi", f"rorx {e}, {mp}, 5", ALL)
    add("bmi", f"mulx {a}, {bb}, {c}", ALL)
    add("bmi", f"mulx {e}, {f}, {mp}", ALL)
    add("bmi", f"mulx {a}, {a}, {c}", ALL, desc=f"mulx {b} same dst")

# ---------------------------------------------------------------- SSE / SSE2: moves
for op in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu"):
    g = "sse" if op.endswith("ps") else "sse2"
    add(g, f"{op} xmm1, xmm2")
    add(g, f"{op} xmm9, {XP(32)}")
    add(g, f"{op} {XP(64)}, xmm10")
    add("avx", f"v{op} xmm4, xmm14")
    add("avx", f"v{op} xmm10, {XP(48)}")
    add("avx", f"v{op} {XP(96)}, xmm11")
    add("avx", f"v{op} ymm6, ymm8")
    add("avx", f"v{op} ymm12, {YP(64)}")
    add("avx", f"v{op} {YP(128)}, ymm13")
for op, g in (("lddqu", "sse3"), ("movntdqa", "sse41")):
    add(g, f"{op} xmm9, {XP(32)}")
    add("avx", f"v{op} xmm10, {XP(48)}")
    add("avx2" if op == "movntdqa" else "avx", f"v{op} ymm12, {YP(64)}")
for op, g in (("movntps", "sse"), ("movntpd", "sse2"), ("movntdq", "sse2")):
    add(g, f"{op} {XP(64)}, xmm10")
    add("avx", f"v{op} {XP(96)}, xmm11")
    add("avx", f"v{op} {YP(128)}, ymm13")
add("sse2", f"movnti {DP(4)}, ecx")
add("sse2", f"movnti {QP(8)}, r9")
for op, mp in (("movss", DP), ("movsd", QP)):
    g = "sse" if op == "movss" else "sse2"
    add(g, f"{op} xmm1, xmm2")
    add(g, f"{op} xmm9, {mp(32)}")
    add(g, f"{op} {mp(64)}, xmm10")
    add("avx", f"v{op} xmm4, xmm5, xmm14")
    add("avx", f"v{op} xmm10, {mp(48)}")
    add("avx", f"v{op} {mp(96)}, xmm11")
for line in ["movd xmm1, eax", "movd xmm9, r10d", f"movd xmm2, {DP(12)}", "movd ecx, xmm3", "movd r11d, xmm12", f"movd {DP(20)}, xmm5",
             "movq xmm1, rax", "movq xmm9, r10", f"movq xmm2, {QP(24)}", "movq rcx, xmm3", "movq r11, xmm12", f"movq {QP(40)}, xmm5", "movq xmm6, xmm7",
             "movq xmm14, xmm1"]:
    add("sse2", line)
    add("avx", "v" + line)
for op in ("movlps", "movhps", "movlpd", "movhpd"):
    g = "sse" if op.endswith("ps") else "sse2"
    add(g, f"{op} xmm1, {QP(16)}")
    add(g, f"{op} {QP(48)}, xmm10")
    add("avx", f"v{op} xmm4, xmm5, {QP(24)}")
    add("avx", f"v{op} {QP(56)}, xmm11")
int_bin("sse", "movhlps", vex256=False, mem=False)
int_bin("sse", "movlhps", vex256=False, mem=False)
for op in ("movmskps", "movmskpd", "pmovmskb"):
    g = "sse" if op == "movmskps" else "sse2"
    add(g, f"{op} eax, xmm3")
    add(g, f"{op} r10d, xmm12")
    add("avx", f"v{op} ecx, xmm4")
    add("avx2" if op == "pmovmskb" else "avx", f"v{op} edx, ymm5")
add("sse2", ["ldmxcsr dword ptr [r15 + 0]", "stmxcsr dword ptr [r15 + 8]", "ldmxcsr dword ptr [rsp + 0]"] if False else ["mov dword ptr [r15], 0x7f80", "ldmxcsr dword ptr [r15]", "stmxcsr dword ptr [r15 + 8]"], 0, desc="ldmxcsr/stmxcsr")
add("avx", ["mov dword ptr [r15], 0x9fc0", "vldmxcsr dword ptr [r15]", "vstmxcsr dword ptr [r15 + 8]"], 0, desc="vldmxcsr/vstmxcsr")

# ---------------------------------------------------------------- SSE/SSE2 FP arithmetic
for op in ("add", "sub", "mul", "div", "min", "max"):
    for s in ("ps", "pd", "ss", "sd"):
        fp_bin("sse" if s in ("ps", "ss") else "sse2", op + s, scalar=s in ("ss", "sd"))
for s in ("ps", "pd"):
    un("sse" if s == "ps" else "sse2", "sqrt" + s, fp=True)
for s in ("ss", "sd"):
    fp_bin("sse" if s == "ss" else "sse2", "sqrt" + s, scalar=True)
un("sse", "rcpps", fp=True)
un("sse", "rsqrtps", fp=True)
fp_bin("sse", "rcpss", scalar=True)
fp_bin("sse", "rsqrtss", scalar=True)
for op in ("and", "andn", "or", "xor"):
    for s in ("ps", "pd"):
        int_bin("sse" if s == "ps" else "sse2", op + s)
        snips[-1]["group"] = snips[-2]["group"] = "avx"  # 256-bit FP logic is AVX, not AVX2
# compares: all legacy predicates, all 32 VEX predicates
for s in ("ps", "pd", "ss", "sd"):
    g = "sse" if s in ("ps", "ss") else "sse2"
    mp = DP if s == "ss" else QP if s == "sd" else XP
    for p in range(8):
        add(g, f"cmp{s} xmm1, xmm2, {p}", fp=True, nan=R(1) | R(2) if False else R(2))
        add(g, f"cmp{s} xmm9, {mp(32)}, {p}", fp=True, nan=R(9))
    for p in range(32):
        add("avx", f"vcmp{s} xmm4, xmm5, xmm14, {p}", fp=True)
        if s in ("ps", "pd"):
            add("avx", f"vcmp{s} ymm6, ymm7, {YP(64)}, {p}", fp=True)
for op in ("ucomiss", "comiss", "ucomisd", "comisd"):
    g = "sse" if op.endswith("ss") else "sse2"
    mp = DP if op.endswith("ss") else QP
    add(g, f"{op} xmm1, xmm2", ALL, fp=True)
    add(g, f"{op} xmm9, {mp(32)}", ALL, fp=True)
    add(g, f"{op} xmm3, xmm3", ALL, fp=True)
    add("avx", f"v{op} xmm4, xmm14", ALL, fp=True)
# conversions
un("sse2", "cvtdq2ps", fp=True)
un("sse2", "cvtps2dq", fp=True)
un("sse2", "cvttps2dq", fp=True)
un("sse2", "cvtps2pd", fp=True, srcsz=8)
un("sse2", "cvtdq2pd", fp=True, srcsz=8)
for op in ("cvtpd2ps", "cvtpd2dq", "cvttpd2dq"):
    add("sse2", f"{op} xmm1, xmm2", fp=True)
    add("sse2", f"{op} xmm9, {XP(32)}", fp=True)
    add("avx", f"v{op} xmm4, xmm14", fp=True)
    add("avx", f"v{op} xmm10, {XP(48)}", fp=True)
    add("avx", f"v{op} xmm6, ymm8", fp=True)
    add("avx", f"v{op} xmm12, {YP(64)}", fp=True)
fp_bin("sse2", "cvtss2sd", scalar=True, memp=DP)
fp_bin("sse2", "cvtsd2ss", scalar=True, memp=QP)
for op in ("cvtsi2ss", "cvtsi2sd"):
    g = "sse" if op.endswith("ss") else "sse2"
    for src in ("eax", "r9d", "rax", "r9", DP(4), QP(8)):
        add(g, f"{op} xmm1, {src}", fp=True)
        add("avx", f"v{op} xmm4, xmm5, {src}", fp=True)
for op in ("cvtss2si", "cvttss2si", "cvtsd2si", "cvttsd2si"):
    g = "sse" if "ss" in op else "sse2"
    mp = DP if "ss" in op else QP
    for dst in ("eax", "r10", ):
        add(g, f"{op} {dst}, xmm3", fp=True)
        add(g, f"{op} {dst}, {mp(16)}", fp=True)
        add("avx", f"v{op} {dst}, xmm12", fp=True)

# ---------------------------------------------------------------- SSE2 integer
for op in ("paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq", "paddsb", "paddsw", "paddusb", "paddusw", "psubsb",
           "psubsw", "psubusb", "psubusw", "pmullw", "pmulhw", "pmulhuw", "pmuludq", "pmaddwd", "pavgb", "pavgw", "pminub", "pmaxub",
           "pminsw", "pmaxsw", "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd", "psadbw", "punpcklbw", "punpckhbw",
           "punpcklwd", "punpckhwd", "punpckldq", "punpckhdq", "punpcklqdq", "punpckhqdq", "packsswb", "packuswb", "packssdw", "pand",
           "pandn", "por", "pxor"):
    int_bin("sse2", op)
for op in ("unpcklps", "unpckhps", "unpcklpd", "unpckhpd"):
    int_bin("sse" if op.endswith("ps") else "sse2", op)
    snips[-1]["group"] = snips[-2]["group"] = "avx"
for op in ("psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"):
    # by xmm count: keep the count small in half the cases via a masked memory count
    add("sse2", f"{op} xmm1, xmm2")
    add("sse2", ["and qword ptr [r15 + 32], 0x3f", "mov qword ptr [r15 + 40], -1", f"{op} xmm9, {XP(32)}"], desc=f"{op} xmm, m128 (count < 64)")
    add("avx", ["and qword ptr [r15 + 48], 0x1f", f"v{op} xmm4, xmm5, {XP(48)}"], desc=f"v{op} xmm (count < 32)")
    add("avx2", ["and qword ptr [r15 + 48], 0x1f", f"v{op} ymm6, ymm7, {XP(48)}"], desc=f"v{op} ymm (count < 32)")
    for n in (0, 1, 7, 15, 16, 31, 33, 63, 64, 200):
        add("sse2", f"{op} xmm3, {n}")
    add("avx", f"v{op} xmm4, xmm14, 5")
    add("avx2", f"v{op} ymm6, ymm8, 9")
for op in ("pslldq", "psrldq"):
    for n in (0, 1, 5, 15, 16, 255):
        add("sse2", f"{op} xmm3, {n}")
    add("avx", f"v{op} xmm4, xmm14, 3")
    add("avx2", f"v{op} ymm6, ymm8, 7")
for op in ("pshufd", "pshufhw", "pshuflw"):
    for m in (0x1b, 0xe4, 0x00, 0x93):
        un("sse2", op, imm=m, avxgroup="avx2" if m == 0x1b else "avx", v256=(m == 0x1b))
int_bin("sse", "shufps", imm=0x4e)
int_bin("sse", "shufps", imm=0xb1)
int_bin("sse2", "shufpd", imm=1)
int_bin("sse2", "shufpd", imm=2)
for x in snips[-12:]:
    if "ymm" in x["desc"]:
        x["group"] = "avx"
for line in ["pextrw eax, xmm3, 5", "pextrw r10d, xmm12, 0", "pinsrw xmm1, eax, 3", f"pinsrw xmm9, {WP(6)}, 7"]:
    add("sse2", line)
add("avx", "vpextrw ecx, xmm4, 2")
add("avx", "vpinsrw xmm4, xmm5, eax, 6")
add("sse2", "maskmovdqu xmm1, xmm2" if False else ["lea rdi, [r15 + 48]", "maskmovdqu xmm1, xmm2", "sub rdi, r15"], 0, desc="maskmovdqu")

# ---------------------------------------------------------------- SSE3
fp_bin("sse3", "addsubps")
fp_bin("sse3", "addsubpd")
_n0 = len(snips)
fp_bin("sse3", "haddps")
fp_bin("sse3", "haddpd")
fp_bin("sse3", "hsubps")
fp_bin("sse3", "hsubpd")
for x in snips[_n0:]:
    x["nan"] = 0  # horizontal ops add two lanes of one register: QEMU's two-NaN choice is wrong
un("sse3", "movddup", srcsz=8)
# vmovddup ymm reads 32 bytes; fix the generic 256-bit memory form above
for x in snips[-6:]:
    if x["desc"].startswith("vmovddup ymm12"):
        x["lines"] = [f"vmovddup ymm12, {YP(64)}"]
        x["desc"] = x["lines"][0]
    if x["desc"].startswith("vmovddup ymm6"):
        x["lines"] = ["vmovddup ymm6, ymm8"]
        x["desc"] = x["lines"][0]
un("sse3", "movshdup")
un("sse3", "movsldup")

# ---------------------------------------------------------------- SSSE3
for op in ("pshufb", "psignb", "psignw", "psignd", "phaddw", "phaddd", "phaddsw", "phsubw", "phsubd", "phsubsw", "pmaddubsw", "pmulhrsw"):
    int_bin("ssse3", op)
for op in ("pabsb", "pabsw", "pabsd"):
    un("ssse3", op, avxgroup="avx2")
for n in (0, 1, 7, 15, 16, 17, 31, 32, 200):
    int_bin("ssse3", "palignr", imm=n, vex256=(n in (7, 17)))

# ---------------------------------------------------------------- SSE4.1
for op in ("pmulld", "pmuldq", "pminsb", "pmaxsb", "pminuw", "pmaxuw", "pminud", "pmaxud", "pminsd", "pmaxsd", "pcmpeqq", "packusdw"):
    int_bin("sse41", op)
for m in (0x00, 0xa5, 0xff, 0x3c):
    int_bin("sse41", "pblendw", imm=m)
for m in (0x0, 0x5, 0xa, 0xf):
    int_bin("sse41", "blendps", imm=m, vex256=False)
    add("avx", f"vblendps ymm6, ymm7, ymm8, {m | (15 - m) << 4}")
for m in (0, 1, 2, 3):
    int_bin("sse41", "blendpd", imm=m, vex256=False)
    add("avx", f"vblendpd ymm6, ymm7, ymm8, {m | (3 - m) << 2}")
for op in ("blendvps", "blendvpd", "pblendvb"):
    add("sse41", f"{op} xmm1, xmm2, xmm0" if False else f"{op} xmm1, xmm2")
    add("sse41", f"{op} xmm9, {XP(32)}")
    add("avx", f"v{op} xmm4, xmm5, xmm14, xmm3")
    add("avx2" if op == "pblendvb" else "avx", f"v{op} ymm6, ymm7, {YP(64)}, ymm9")
for op, sz in (("pmovzxbw", 8), ("pmovzxbd", 4), ("pmovzxbq", 2), ("pmovzxwd", 8), ("pmovzxwq", 4), ("pmovzxdq", 8),
               ("pmovsxbw", 8), ("pmovsxbd", 4), ("pmovsxbq", 2), ("pmovsxwd", 8), ("pmovsxwq", 4), ("pmovsxdq", 8)):
    un("sse41", op, srcsz=sz, avxgroup="avx2")
for imm in (0x00, 0x1c, 0x4e, 0x93, 0xc0 | 0x05, 0x0f):
    add("sse41", f"insertps xmm1, xmm2, {imm}")
    add("sse41", f"insertps xmm9, {DP(36)}, {imm}")
    add("avx", f"vinsertps xmm4, xmm5, xmm14, {imm}")
for op, w, mp in (("pextrb", 15, BP(3)), ("pextrw", 7, WP(6)), ("pextrd", 3, DP(12)), ("extractps", 3, DP(16))):
    for i in (0, 1, w):
        add("sse41", f"{op} eax, xmm3, {i}" if op != "pextrw" or True else "")
    add("sse41", f"{op} {mp}, xmm10, {w}")
    add("avx", f"v{op} ecx, xmm4, 1")
add("sse41", "pextrq rax, xmm3, 1")
add("sse41", "pextrq r10, xmm12, 0")
add("sse41", f"pextrq {QP(40)}, xmm5, 1")
add("avx", "vpextrq rcx, xmm4, 1")
for op, w, src in (("pinsrb", 15, "eax"), ("pinsrd", 3, "r9d"), ("pinsrq", 1, "r10")):
    for i in (0, w):
        add("sse41", f"{op} xmm1, {src}, {i}")
    add("sse41", f"{op} xmm9, {BP(5) if op == 'pinsrb' else DP(12) if op == 'pinsrd' else QP(16)}, {w}")
    add("avx", f"v{op} xmm4, xmm5, {src}, 1")
# DPPS/DPPD add NaN products from different lanes of one register, where QEMU's two-NaN choice
# is wrong; run them without NaN inputs (the NaN ordering comes from xf_add, checked above).
_n0 = len(snips)
for imm in (0xff, 0x31, 0xf1, 0x7c, 0x00):
    fp_bin("sse41", "dpps", imm=imm, v256=(imm == 0xff))
for imm in (0x33, 0x31, 0x12, 0x00):
    fp_bin("sse41", "dppd", imm=imm, v256=False)
for x in snips[_n0:]:
    x["nan"] = 0
for imm in (0, 1, 2, 3, 4, 8, 9, 0xc):
    un("sse41", "roundps", fp=True, imm=imm, v256=(imm in (1, 4)))
    un("sse41", "roundpd", fp=True, imm=imm, v256=(imm in (2, 4)))
    fp_bin("sse41", "roundss", imm=imm, scalar=True)
    fp_bin("sse41", "roundsd", imm=imm, scalar=True)
un("sse41", "phminposuw", v256=False)
for imm in (0, 1, 2, 3, 4, 5, 6, 7):
    int_bin("sse41", "mpsadbw", imm=imm, vex256=(imm in (5, 0x2b & 7)))
add("avx2", "vmpsadbw ymm6, ymm7, ymm8, 0x2b")
for op in ("ptest",):
    add("sse41", f"{op} xmm1, xmm2", ALL)
    add("sse41", f"{op} xmm9, {XP(32)}", ALL)
    add("sse41", ["pxor xmm1, xmm1", f"{op} xmm1, xmm2"], ALL, desc="ptest zero")
    add("sse41", ["pcmpeqd xmm2, xmm2", f"{op} xmm2, xmm2"], ALL, desc="ptest ones")
    add("avx", f"v{op} xmm4, xmm14", ALL)
    add("avx", f"v{op} ymm6, ymm8", ALL)
    add("avx", f"v{op} ymm12, {YP(64)}", ALL)
for op in ("vtestps", "vtestpd"):
    add("avx", f"{op} xmm4, xmm14", ALL)
    add("avx", f"{op} ymm6, ymm8", ALL)
    add("avx", f"{op} ymm12, {YP(64)}", ALL)

# ---------------------------------------------------------------- SSE4.2
int_bin("sse42", "pcmpgtq")
for imm in (0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x08, 0x09, 0x0c, 0x0d, 0x10, 0x14, 0x18, 0x1a, 0x30, 0x34, 0x38, 0x3a, 0x40, 0x44,
            0x48, 0x4c, 0x6c, 0x70, 0x7c):
    for op in ("pcmpistri", "pcmpistrm", "pcmpestri", "pcmpestrm"):
        pre = ["and eax, 0x1f", "and edx, 0x1f"] if "e" in op[4] else []
        add("sse42", pre + [f"{op} xmm1, xmm2, {imm}"], ALL, desc=f"{op} xmm1, xmm2, {imm:#x}")
    add("sse42", ["and eax, 0x1f", "and edx, 0x1f", f"pcmpestri xmm9, {XP(32)}, {imm}"], ALL, desc=f"pcmpestri m128 {imm:#x}")
add("sse42", ["neg eax", "and edx, 0x1f", "pcmpestri xmm1, xmm2, 0x0c"], ALL, desc="pcmpestri negative/huge length")
add("sse42", ["mov rax, -5", "mov rdx, 0x7fffffffffffff00", "rex64 pcmpestri xmm1, xmm2, 0x0c"], ALL, desc="pcmpestri 48 66 prefix order: REX ignored (32-bit lengths)")
add("sse42", ["mov rax, 0x100000003", "mov rdx, 0x100000005", "pcmpestri xmm1, xmm2, 0x00"], ALL, desc="pcmpestri without REX.W ignores rax/rdx[63:32]")
add("avx", ["and eax, 0x1f", "and edx, 0x1f", "vpcmpestrm xmm4, xmm14, 0x44"], ALL, desc="vpcmpestrm (VEX zeroes ymm0 upper?)")
add("avx", "vpcmpistri xmm4, xmm14, 0x0c", ALL)
for src in ("al", "bx", "ecx", "r9d", BP(1), WP(2), DP(4)):
    add("sse42", f"crc32 eax, {src}", 0)
for src in ("rcx", QP(8), "bl"):
    add("sse42", f"crc32 r10, {src}", 0)

# ---------------------------------------------------------------- AVX-only
for op, srcs in (("vbroadcastss", [DP(4), "xmm3"]), ("vbroadcastsd", [QP(8), "xmm3"]), ("vbroadcastf128", [XP(16)]), ("vbroadcasti128", [XP(16)]),
                 ("vpbroadcastb", [BP(1), "xmm3"]), ("vpbroadcastw", [WP(2), "xmm3"]), ("vpbroadcastd", [DP(4), "xmm3"]), ("vpbroadcastq", [QP(8), "xmm3"])):
    g = "avx" if op in ("vbroadcastss", "vbroadcastsd", "vbroadcastf128") else "avx2"
    for s in srcs:
        if not (op == "vbroadcastsd" and False):
            add(g if not s.startswith("xmm") else "avx2", f"{op} ymm6, {s}")
        if op not in ("vbroadcastsd", "vbroadcastf128", "vbroadcasti128"):
            add(g if not s.startswith("xmm") else "avx2", f"{op} xmm4, {s}")
for op in ("vinsertf128", "vinserti128"):
    g = "avx" if op.endswith("f128") else "avx2"
    for i in (0, 1):
        add(g, f"{op} ymm6, ymm7, xmm8, {i}")
        add(g, f"{op} ymm12, ymm13, {XP(32)}, {i}")
for op in ("vextractf128", "vextracti128"):
    g = "avx" if op.endswith("f128") else "avx2"
    for i in (0, 1):
        add(g, f"{op} xmm6, ymm7, {i}")
        add(g, f"{op} {XP(64)}, ymm13, {i}")
for op in ("vperm2f128", "vperm2i128"):
    g = "avx" if op.endswith("f128") else "avx2"
    for imm in (0x00, 0x01, 0x20, 0x31, 0x13, 0x88, 0x08, 0x80, 0x12):
        add(g, f"{op} ymm6, ymm7, ymm8, {imm}")
    add(g, f"{op} ymm12, ymm13, {YP(64)}, 0x21")
for imm in (0x1b, 0x00, 0xe4, 0x4e, 0x93):
    add("avx", f"vpermilps xmm4, xmm14, {imm}")
    add("avx", f"vpermilps ymm6, {YP(64)}, {imm}")
for imm in (0x0, 0x5, 0xa, 0x6, 0x9, 0xf):
    add("avx", f"vpermilpd xmm4, xmm14, {imm}")
    add("avx", f"vpermilpd ymm6, ymm8, {imm}")
for op in ("vpermilps", "vpermilpd"):
    add("avx", f"{op} xmm4, xmm5, xmm14")
    add("avx", f"{op} ymm6, ymm7, ymm8")
    add("avx", f"{op} ymm12, ymm13, {YP(64)}")
for op in ("vpermq", "vpermpd"):
    for imm in (0x1b, 0x00, 0xe4, 0x4e, 0x93, 0xd8):
        add("avx2", f"{op} ymm6, ymm8, {imm}")
    add("avx2", f"{op} ymm12, {YP(64)}, 0x39")
for op in ("vpermd", "vpermps"):
    add("avx2", f"{op} ymm6, ymm7, ymm8")
    add("avx2", f"{op} ymm12, ymm13, {YP(64)}")
for m in (0x0, 0x5, 0xa5, 0xff, 0x3c):
    add("avx2", f"vpblendd xmm4, xmm5, xmm14, {m & 15}")
    add("avx2", f"vpblendd ymm6, ymm7, ymm8, {m}")
for op in ("vpsllvd", "vpsllvq", "vpsrlvd", "vpsrlvq", "vpsravd"):
    q = op.endswith("q")
    msk = "0x0000004f0000004f" if not q else "0x4f"
    add("avx2", f"{op} xmm4, xmm5, xmm14")
    add("avx2", f"{op} ymm6, ymm7, ymm8")
    add("avx2", ["mov rax, 0x0000003f0000003f", "and qword ptr [r15 + 64], rax", "and qword ptr [r15 + 72], rax", "and qword ptr [r15 + 80], rax",
                 "and qword ptr [r15 + 88], rax", f"{op} ymm12, ymm13, {YP(64)}"], desc=f"{op} ymm, m256 (small counts)")
for op in ("vmaskmovps", "vmaskmovpd", "vpmaskmovd", "vpmaskmovq"):
    g = "avx" if op.startswith("vmask") else "avx2"
    add(g, f"{op} xmm4, xmm5, {XP(32)}")
    add(g, f"{op} ymm6, ymm7, {YP(64)}")
    add(g, f"{op} {XP(96)}, xmm5, xmm14")
    add(g, f"{op} {YP(128)}, ymm7, ymm8")
# gathers: indices masked into [0, 8) elements of the memory area, scale 1..8
for op, isz, esz in (("vgatherdps", 4, 4), ("vpgatherdd", 4, 4), ("vgatherqps", 8, 4), ("vpgatherqd", 8, 4), ("vgatherdpd", 4, 8),
                     ("vpgatherdq", 4, 8), ("vgatherqpd", 8, 8), ("vpgatherqq", 8, 8)):
    for wide in (False, True):
        msk = "pand" if True else ""
        idxmask = "0x7" if True else ""
        dst = ("xmm" if (not wide or (esz == 4 and isz == 8)) else "ymm")
        ix = ("ymm" if wide and not (isz == 4 and esz == 8) else "xmm")
        mk = dst
        lines = [f"mov eax, 7", f"vmovd xmm15, eax", f"vpbroadcast{'d' if isz == 4 else 'q'} ymm15, xmm15", f"vpand {ix}5, {ix}5, {ix}15"]
        sc = 8 if esz == 8 else 4
        lines += [f"{op} {dst}4, [r15 + {ix}5 * {sc} + 8], {mk}6"]
        add("avx2", lines, desc=f"{op} {dst} idx {ix} scale {sc}")
# index*scale wraps modulo 2^64 (the generated C must not multiply in int64_t: signed overflow is UB at -O2)
add("avx2", ["mov rax, 0x2000000000000001", "vmovq xmm5, rax", "mov rax, 0x2000000000000003", "vpinsrq xmm5, xmm5, rax, 1",
             "vpcmpeqq xmm6, xmm6, xmm6", "vpgatherqq xmm4, [r15 + xmm5*8 + 8], xmm6"], desc="vpgatherqq index*scale wraps 2^64")
add("avx2", ["mov rax, 0xe000000000000002", "vmovq xmm5, rax", "vpbroadcastq ymm5, xmm5", "vpcmpeqd ymm6, ymm6, ymm6",
             "vgatherqps xmm4, [r15 + ymm5*8 + 8], xmm6"], desc="vgatherqps negative index*scale wraps 2^64")
add("avx2", ["mov eax, -3", "vmovd xmm5, eax", "vpbroadcastd ymm5, xmm5", "vpcmpeqd ymm6, ymm6, ymm6", "vpgatherdd ymm4, [r15 + ymm5*4 + 64], ymm6"],
    desc="vpgatherdd negative dword index")
add("avx2", ["vpxor xmm6, xmm6, xmm6", "vpgatherdq ymm4, [rax + xmm5*8], ymm6"], desc="gather with an all-zero mask reads no memory")
add("avx", "vzeroupper")
add("avx", "vzeroall")

# ---------------------------------------------------------------- FMA3
for kind in ("fmadd", "fmsub", "fnmadd", "fnmsub", "fmaddsub", "fmsubadd"):
    for form in ("132", "213", "231"):
        for s in ("ps", "pd", "ss", "sd"):
            if kind in ("fmaddsub", "fmsubadd") and s in ("ss", "sd"):
                continue
            op = f"v{kind}{form}{s}"
            sc = s in ("ss", "sd")
            mp = (DP if s == "ss" else QP) if sc else XP
            for n in (R(4), R(5), R(14)):
                add("fma", f"{op} xmm4, xmm5, xmm14", fp=True, nan=n, states=6)
            # NaNs in all three sources: priority is X, Y, Z of X*Y+Z (QEMU uses the same rule)
            add("fma", f"{op} xmm4, xmm5, xmm14", fp=True, nan=R(4) | R(5) | R(14), states=6, desc=f"{op} xmm4, xmm5, xmm14 (multi-NaN)")
            if not sc:
                add("fma", f"{op} ymm6, ymm7, ymm8", fp=True, nan=R(6) | R(7) | R(8), states=4, desc=f"{op} ymm6, ymm7, ymm8 (multi-NaN)")
            add("fma", f"{op} xmm10, xmm11, {mp(48)}", fp=True, nan=MEM, states=6)
            if not sc:
                add("fma", f"{op} ymm6, ymm7, ymm8", fp=True, nan=R(7), states=6)
                add("fma", f"{op} ymm12, ymm13, {YP(64)}", fp=True, nan=R(12), states=6)

# ---------------------------------------------------------------- F16C
add("f16c", "vcvtph2ps xmm4, xmm14")
add("f16c", f"vcvtph2ps xmm10, {QP(48)}")
add("f16c", "vcvtph2ps ymm6, xmm8")
add("f16c", f"vcvtph2ps ymm12, {XP(64)}")
for imm in (0, 1, 2, 3, 4):
    add("f16c", f"vcvtps2ph xmm4, xmm14, {imm}", fp=True)
    add("f16c", f"vcvtps2ph xmm6, ymm8, {imm}", fp=True)
    add("f16c", f"vcvtps2ph {QP(48)}, xmm11, {imm}", fp=True)
    add("f16c", f"vcvtps2ph {XP(64)}, ymm13, {imm}", fp=True)

# ---------------------------------------------------------------- hand-checked goldens
# (two-NaN choice: QEMU is known to be wrong here; these use fixed inputs and are compared
# against values computed by hand from SDM Vol.1 Table 4-7, see GOLDEN_NAN below)
NAN2 = []


def nan2(op, a, b, expect, w=32):
    mvA = f"mov eax, {a:#x}" if w == 32 else f"mov rax, {a:#x}"
    mvB = f"mov ecx, {b:#x}" if w == 32 else f"mov rcx, {b:#x}"
    mv = "movd" if w == 32 else "movq"
    lines = [mvA, mvB, f"{mv} xmm1, {'eax' if w == 32 else 'rax'}", f"{mv} xmm2, {'ecx' if w == 32 else 'rcx'}", f"{op} xmm1, xmm2",
             f"{mv} {'eax' if w == 32 else 'rax'}, xmm1"]
    NAN2.append((op, a, b, expect, w))
    add("golden", lines, 0, states=1, desc=f"GOLDEN {op} {a:#x},{b:#x} -> {expect:#x}")


for op in ("addss", "subss", "mulss", "divss"):
    nan2(op, 0x7fc00001, 0xffc00002, 0x7fc00001)          # two QNaN: first source
    nan2(op, 0x7f800001, 0x7fc00002, 0x7fc00001)          # SNaN first: first source quieted
    nan2(op, 0x7fc00001, 0x7f800002, 0x7fc00001)          # QNaN first, SNaN second: still first (ARM picks the SNaN)
    nan2(op, 0x7f800005, 0xff800002, 0x7fc00005)          # two SNaN
for op in ("addsd", "mulsd"):
    nan2(op, 0x7ff8000000000001, 0x7ff0000000000002, 0x7ff8000000000001, 64)
    nan2(op, 0x7ff0000000000003, 0xfff8000000000002, 0x7ff8000000000003, 64)
nan2("maxss", 0x7fc00001, 0x7f800002, 0x7f800002)         # max/min: second operand, not quieted
nan2("minss", 0x3f800000, 0x7f800002, 0x7f800002)
nan2("minss", 0x7f800002, 0x3f800000, 0x3f800000)
nan2("addss", 0x7f800000, 0xff800000, 0xffc00000)         # inf - inf: x86 default NaN (negative)
nan2("mulss", 0x00000000, 0x7f800000, 0xffc00000)
nan2("sqrtss", 0x3f800000, 0xbf800000, 0xffc00000)


# PCMPESTRI with REX.W takes 64-bit lengths from rax/rdx (SDM Vol.2 PCMPESTRI: 66 REX.W 0F 3A 61). QEMU 10/11
# drops REX.W (gen_PCMPESTRI passes only imm8), so these are hand-checked. A REX byte followed by a legacy
# prefix (48 66 0F 3A 61, what `rex64 pcmpestri` assembles to) is ignored by the CPU: 32-bit lengths.
# Equal-ordered (imm 0x0c) results depend only on the lengths here: needle la=16 vs haystack lb=3 -> no match
# (rcx=16, ZF); empty needle -> match everywhere (rcx=0, CF SF OF, ZF iff lb<16). r0 = (CF | ZF<<1 | SF<<2 | OF<<3) << 8 | rcx.
PCMPESTRI_W = ".byte 0x66, 0x48, 0x0f, 0x3a, 0x61, 0xca, 0x0c"  # pcmpestri xmm1, xmm2, 0x0c with REX.W
PCMPESTRI_REX_IGNORED = ".byte 0x48, 0x66, 0x0f, 0x3a, 0x61, 0xca, 0x0c"
PCMPESTRI_32 = "pcmpestri xmm1, xmm2, 0x0c"
FLAGS2RAX = ["setc r8b", "setz r9b", "sets r10b", "seto r11b", "movzx eax, r8b", "movzx r9d, r9b", "shl r9d, 1", "or eax, r9d",
             "movzx r10d, r10b", "shl r10d, 2", "or eax, r10d", "movzx r11d, r11b", "shl r11d, 3", "or eax, r11d", "shl eax, 8", "or rax, rcx"]
for ins, rax, rdx, want, what in ((PCMPESTRI_W, 0x8000000000000000, 3, 0x210, "REX.W rax=INT64_MIN saturates to 16"),
                                  (PCMPESTRI_W, 0x100000000, 3, 0x210, "REX.W uses rax[63:32]"),
                                  (PCMPESTRI_W, 0, 0x100000003, 0xd00, "REX.W uses rdx[63:32]"),
                                  (PCMPESTRI_REX_IGNORED, 0x8000000000000000, 3, 0xf00, "48 66: REX ignored, eax=0"),
                                  (PCMPESTRI_32, 0x100000000, 3, 0xf00, "no REX.W: eax=0"),
                                  (PCMPESTRI_32, 0, 0x100000003, 0xf00, "no REX.W: edx=3")):
    add("golden", [f"mov rax, {rax:#x}", f"mov rdx, {rdx:#x}", ins] + FLAGS2RAX, 0, states=1, desc=f"GOLDEN pcmpestri {what} -> {want:#x}")


# ---------------------------------------------------------------- review RC-1 (adversarial)
# Cross-call vector/MXCSR state, MXCSR combinations outside the 8 standard modes, pcmpestri length edges,
# rep movs overlaps smaller than one element, 8/16-bit div operand aliasing, BMI count/length edges,
# float->int conversions at the indefinite boundaries under each RC, and operands that alias the destination.
# vector state across guest calls: the callee mixes VEX.128 (zeroes upper), legacy SSE (keeps upper),
# vzeroupper and ldmxcsr while the caller keeps the same registers in locals.
add("review", ["vpaddd ymm3, ymm3, ymm4", "vaddps ymm5, ymm6, ymm7", "jmp 2f", "1:", "vpxor xmm3, xmm3, xmm9", "movaps xmm5, xmm9",
               "addps xmm7, xmm8", "ret", "2:", "call 1b", "vpaddd ymm10, ymm3, ymm5", "vpaddd ymm11, ymm7, ymm3"], 0, nan=R(8), desc="call: callee VEX.128/legacy writes")
add("review", ["vpaddd ymm3, ymm3, ymm4", "jmp 2f", "1:", "vzeroupper", "ret", "2:", "call 1b", "vpaddd ymm10, ymm3, ymm4", "vmovdqa ymm11, ymm12"], 0,
    desc="call: callee vzeroupper")
add("review", ["movaps xmm1, xmm2", "jmp 2f", "1:", "vzeroall", "ret", "2:", "call 1b", "paddd xmm1, xmm2"], 0, desc="call: callee vzeroall")
add("review", ["jmp 2f", "1:", "mov dword ptr [r15], 0x7f80", "ldmxcsr dword ptr [r15]", "ret", "2:", "call 1b", "cvtps2dq xmm1, xmm2",
               "divps xmm3, xmm4", "stmxcsr dword ptr [r15 + 4]", "and dword ptr [r15 + 4], -64"], 0, desc="call: callee ldmxcsr RZ, caller converts")
add("review", ["mov dword ptr [r15], 0x3f80", "ldmxcsr dword ptr [r15]", "jmp 2f", "1:", "cvtps2dq xmm1, xmm2", "addps xmm3, xmm4", "ret", "2:",
               "call 1b"], 0, desc="call: caller ldmxcsr RD, callee converts")
# MXCSR combinations outside the 8 standard modes (FTZ/DAZ with directed rounding)
for mx in (0xbf80, 0xdf80, 0x3fc0, 0x5fc0, 0xffc0, 0x8040 | 0x1f80):
    for op in ("mulps xmm1, xmm2", "divps xmm3, xmm4", "addps xmm5, xmm6", "sqrtps xmm7, xmm8", "cvtpd2ps xmm9, xmm10",
               "vfmadd231ps xmm11, xmm12, xmm13", "cvtsd2ss xmm14, xmm1", "cvtsi2ss xmm2, rax", "cvtps2dq xmm3, xmm4", "minps xmm5, xmm6",
               "vcvtps2ph xmm7, xmm8, 4", "roundps xmm9, xmm10, 4", "cmpltps xmm11, xmm12", "dpps xmm13, xmm14, 0xff"):
        srcreg = int(op.replace(",", " ").split()[-1 if not op.split()[-1].isdigit() and not op.split()[-1].startswith("0x") else -2].replace("xmm", "").replace("rax", "-1"))
        nm = 0 if "dpps" in op else (R(srcreg) if srcreg >= 0 else 0)
        add("review", [f"mov dword ptr [r15 + 252], {mx:#x}", "ldmxcsr dword ptr [r15 + 252]", op], 0, nan=nm, desc=f"mx={mx:#x} {op}")
# pcmpestri lengths at the extremes
add("review", ["mov eax, 0x80000000", "mov edx, 0xfffffff0", "pcmpestri xmm1, xmm2, 0x08"], ALL, desc="pcmpestri eax=INT32_MIN edx=-16")
add("review", ["mov eax, 3", "mov edx, 5", "pcmpestri xmm1, xmm2, 0x04"], ALL, desc="pcmpestri ranges odd length")
add("review", ["mov eax, 0", "mov edx, 0", "pcmpestri xmm1, xmm2, 0x0c"], ALL, desc="pcmpestri ordered empty/empty")
add("review", ["mov eax, 0", "mov edx, 5", "pcmpestrm xmm1, xmm2, 0x7c"], ALL, desc="pcmpestrm masked-negative ordered empty needle")
# string ops: overlap smaller than the element size
for sfx, n in (("w", 2), ("d", 4), ("q", 8)):
    for delta in range(1, n):
        add("review", [f"lea rsi, [r15 + 32]", f"lea rdi, [r15 + {32 + delta}]", "mov ecx, 9", f"rep movs{sfx}", "sub rsi, r15", "sub rdi, r15"], 0,
            desc=f"rep movs{sfx} fwd overlap {delta}")
        add("review", [f"lea rsi, [r15 + {40 + delta}]", "lea rdi, [r15 + 40]", "mov ecx, 9", f"rep movs{sfx}", "sub rsi, r15", "sub rdi, r15"], 0,
            desc=f"rep movs{sfx} fwd dst<src overlap {delta}")
        add("review", ["std", "lea rsi, [r15 + 160]", f"lea rdi, [r15 + {160 + delta}]", "mov ecx, 9", f"rep movs{sfx}", "cld", "sub rsi, r15",
                       "sub rdi, r15"], 0, desc=f"std rep movs{sfx} dst>src overlap {delta}")
        add("review", ["std", "lea rsi, [r15 + 160]", f"lea rdi, [r15 + {160 - delta}]", "mov ecx, 9", f"rep movs{sfx}", "cld", "sub rsi, r15",
                       "sub rdi, r15"], 0, desc=f"std rep movs{sfx} dst<src overlap {delta}")
add("review", ["lea rsi, [r15 + 32]", "lea rdi, [r15 + 35]", "mov ecx, 100", "rep movsb", "sub rsi, r15", "sub rdi, r15"], 0, desc="rep movsb pattern 3")
add("review", ["std", "lea rdi, [r15 + 100]", "mov ecx, 13", "rep stosq", "cld", "sub rdi, r15"], 0, desc="std rep stosq")
add("review", ["lea rdi, [r15 + 3]", "mov ecx, 0", "rep stosd", "sub rdi, r15"], 0, desc="rep stosd rcx=0")
add("review", ["lea rsi, [r15 + 3]", "lea rdi, [r15 + 5]", "xor ecx, ecx", "std", "rep movsq", "cld", "sub rsi, r15", "sub rdi, r15"], 0, desc="std rep movsq rcx=0")
add("review", ["lea rsi, [r15 + 3]", "lea rdi, [r15 + 5]", "mov ecx, 4", "repne lodsw", "sub rsi, r15", "sub rdi, r15"], 0, desc="repne lodsw")
# 8/16-bit division with the divisor in AH / the dividend register
add("review", ["mov ax, 0x0013", "div al"], 0, desc="div al")
add("review", ["mov ax, 0xfff3", "idiv al"], 0, desc="idiv al")
add("review", ["mov ax, 0x00f3", "mov bh, 0x10", "div bh"], 0, desc="div bh")
add("review", ["mov ax, 0x0010", "or al, 1", "mov bl, al", "div bl"], 0, desc="div al-copy")
add("review", ["mov dx, 0x0001", "mov ax, 0x0002", "mov bx, 0x0003", "div bx"], 0, desc="div16 with dx:ax")
add("review", ["mov ax, -128", "mov bl, 1", "idiv bl"], 0, desc="idiv -128/1")
add("review", ["mov ax, 127", "mov bl, -1", "idiv bl"], 0, desc="idiv 127/-1")
add("review", ["mov ax, 0x4000", "mov dx, 0", "mov bx, -2", "idiv bx"], 0, desc="idiv16 16384/-2")
# BMI edges
for b, (a, bb, c) in ((32, ("eax", "ebx", "ecx")), (64, ("rax", "rbx", "rcx"))):
    for ctl in (0x0000, 0x00ff, 0x4000, 0x0140, 0x2020, 0x3f01, 0xff00, 0x2000 | (b - 1), 0x101, 0xffff):
        add("review", [f"mov {c}, {ctl:#x}", f"bextr {a}, {bb}, {c}"], ZF | CF | OF, desc=f"bextr{b} ctl={ctl:#x}")
    for n in (0, 1, b - 1, b, b + 1, 255, 256, 0x1ff):
        add("review", [f"mov {c}, {n:#x}", f"bzhi {a}, {bb}, {c}"], ZF | SF | CF | OF, desc=f"bzhi{b} n={n:#x}")
    for n in (b - 1, b, b + 1, 255):
        for op in ("sarx", "shlx", "shrx"):
            add("review", [f"mov {c}, {n}", f"{op} {a}, {bb}, {c}"], ALL, desc=f"{op}{b} count={n}")
    add("review", [f"mov {bb}, -1", f"pdep {a}, {bb}, {c}"], ALL, desc=f"pdep{b} all-ones src")
    add("review", [f"mov {c}, -1", f"pext {a}, {bb}, {c}"], ALL, desc=f"pext{b} all-ones mask")
add("review", ["mulx rdx, rax, rdx"], ALL, desc="mulx dst=rdx src=rdx")
add("review", ["mulx eax, edx, eax"], ALL, desc="mulx32 dst2=edx")
# conversions at the integer-indefinite boundaries under each rounding mode
for mx in (0x1f80, 0x3f80, 0x5f80, 0x7f80):
    for v in (0x4f000000, 0xcf000000, 0xcf000001, 0x4effffff, 0x5f000000, 0xdf000000, 0xdf000001, 0x7f800000, 0x7fc00000, 0x3f000000, 0xbf000000,
              0x3fc00000, 0x40200000, 0xbfc00000):
        add("review", [f"mov dword ptr [r15 + 252], {mx:#x}", "ldmxcsr dword ptr [r15 + 252]", f"mov eax, {v:#x}", "movd xmm1, eax",
                       "cvtss2si ecx, xmm1", "cvtss2si r8, xmm1", "cvttss2si r9d, xmm1", "cvttss2si r10, xmm1", "cvtss2sd xmm2, xmm1",
                       "cvtsd2si r11, xmm2", "cvtsd2si r12d, xmm2", "pshufd xmm1, xmm1, 0", "cvtps2dq xmm3, xmm1"], 0, desc=f"cvt edges mx={mx:#x} v={v:#x}")
    for v in (0x41dfffffffc00000, 0x41dfffffffe00000, 0xc1e0000000100000, 0xc1e00000001fffff, 0x43e0000000000000, 0xc3e0000000000000,
              0xc3e0000000000001, 0x41e0000000000000, 0x3fe0000000000000, 0xbfe0000000000001, 0x4004000000000000):
        add("review", [f"mov dword ptr [r15 + 252], {mx:#x}", "ldmxcsr dword ptr [r15 + 252]", f"mov rax, {v:#x}", "movq xmm1, rax",
                       "cvtsd2si ecx, xmm1", "cvtsd2si r8, xmm1", "cvttsd2si r9d, xmm1", "cvttsd2si r10, xmm1", "movddup xmm1, xmm1",
                       "cvtpd2dq xmm3, xmm1", "cvttpd2dq xmm4, xmm1", "cvtsd2ss xmm5, xmm1"], 0, desc=f"cvt64 edges mx={mx:#x} v={v:#x}")
# self-aliasing operands
for line in ["vpermq ymm1, ymm1, 0x1b", "vpermd ymm1, ymm1, ymm1", "vperm2f128 ymm1, ymm1, ymm1, 0x01", "vinsertf128 ymm1, ymm1, xmm1, 1",
             "vpshufb ymm1, ymm1, ymm1", "vpmovzxbw ymm1, xmm1", "vcvtps2pd ymm1, xmm1", "vbroadcastss ymm1, xmm1", "vextractf128 xmm1, ymm1, 1",
             "vpunpckhqdq ymm1, ymm1, ymm1", "vpermilps ymm1, ymm1, ymm1", "vmaskmovps ymm1, ymm1, ymmword ptr [r15 + 64]", "vpblendvb ymm1, ymm1, ymm2, ymm1",
             "vfmadd231pd ymm1, ymm1, ymm1", "pblendvb xmm0, xmm1", "vcvtpd2ps xmm1, ymm1", "vpackusdw ymm1, ymm1, ymm1", "vmovhlps xmm1, xmm1, xmm1",
             "insertps xmm1, xmm1, 0x5a", "vpalignr ymm1, ymm1, ymm1, 7", "vmpsadbw ymm1, ymm1, ymm1, 0x2d", "vpsllq ymm1, ymm1, xmm1", "vpermpd ymm1, ymm1, 0x93"]:
    add("review", [line], desc=f"alias {line}")
# legacy SSE after VEX in one function keeps the VEX-written upper half
add("review", ["vaddps ymm1, ymm2, ymm3", "addps xmm1, xmm4", "vpaddd ymm5, ymm6, ymm7", "pinsrw xmm5, eax, 3", "vmovdqa ymm8, ymm9", "movss xmm8, xmm1",
               "cvtsi2sd xmm8, rax"], 0, nan=0, desc="legacy after VEX keeps upper")
add("review", ["vaddps ymm1, ymm2, ymm3", "vaddps xmm1, xmm1, xmm4", "vmovd xmm5, eax", "vmovq xmm6, xmm6", "vpinsrb xmm7, xmm7, eax, 3",
               "vcvtsi2ss xmm8, xmm8, eax", "vmovss xmm9, xmm9, xmm10", "vmovhps xmm10, xmm10, qword ptr [r15 + 8]", "vroundss xmm11, xmm11, xmm12, 1",
               "vpcmpistrm xmm13, xmm14, 0x40", "vcvtph2ps xmm2, xmm3"], 0, nan=0, desc="VEX.128 writes zero upper")


# ---------------------------------------------------------------- emit
PRE = ["add r14, r13"]
FLAGS = [(CF, "setc", 0), (PF, "setp", 1), (ZF, "setz", 2), (SF, "sets", 3), (OF, "seto", 4)]
R64 = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]


# ---------------------------------------------------------------- AES-NI / PCLMULQDQ / SHA-NI (crypto)
for op in ("aesenc", "aesenclast", "aesdec", "aesdeclast"):
    add("crypto", f"{op} xmm1, xmm2")
    add("crypto", f"{op} xmm3, xmm3")
    add("crypto", f"{op} xmm9, {XP(32)}")
    add("crypto", f"v{op} xmm4, xmm5, xmm14")
    add("crypto", f"v{op} xmm10, xmm11, {XP(48)}")
add("crypto", "aesimc xmm1, xmm2")
add("crypto", f"aesimc xmm9, {XP(32)}")
add("crypto", "vaesimc xmm4, xmm5")
for imm in (0, 1, 0x1b, 0x36, 0x80, 0xff):
    add("crypto", f"aeskeygenassist xmm1, xmm2, {imm}")
    add("crypto", f"vaeskeygenassist xmm4, {XP(48)}, {imm}")
for imm in (0x00, 0x01, 0x10, 0x11, 0xee):
    add("crypto", f"pclmulqdq xmm1, xmm2, {imm}")
    add("crypto", f"pclmulqdq xmm9, {XP(32)}, {imm}")
    add("crypto", f"vpclmulqdq xmm4, xmm5, xmm14, {imm}")
for imm in range(4):
    add("crypto", f"sha1rnds4 xmm1, xmm2, {imm}")
    add("crypto", f"sha1rnds4 xmm9, {XP(32)}, {imm}")
for op in ("sha1nexte", "sha1msg1", "sha1msg2", "sha256msg1", "sha256msg2"):
    add("crypto", f"{op} xmm1, xmm2")
    add("crypto", f"{op} xmm9, {XP(32)}")
    add("crypto", f"{op} xmm3, xmm3")
add("crypto", "sha256rnds2 xmm1, xmm2")
add("crypto", f"sha256rnds2 xmm9, {XP(32)}")
add("crypto", "sha256rnds2 xmm0, xmm2")
# a full SHA-256 4-round step as used by real code
add("crypto", ["movdqa xmm0, xmm5", "paddd xmm0, xmm6", "sha256rnds2 xmm2, xmm1", "pshufd xmm0, xmm0, 0x0e", "sha256rnds2 xmm1, xmm2"])


def emit(path_s, path_h, groups):
    # "crypto" is opt-in (difftest_crypto, qemu only): it is not in tests/golden/simd.txt.gz
    sel = [s for s in snips if (groups is None and s["group"] != "crypto") or (groups is not None and s["group"] in groups)]
    out = [".intel_syntax noprefix", ".text"]
    for i, s in enumerate(sel):
        n = f"simd_{i}"
        out += [f".globl {n}", f".type {n},@function", f"{n}:"]
        out += ["  push rbx", "  push rbp", "  push r12", "  push r13", "  push r14", "  push r15", "  push rdi", "  lea r15, [rdi + 640]",
                "  ldmxcsr dword ptr [rdi + 896]"]
        out += [f"  vmovdqu ymm{r}, ymmword ptr [rdi + {128 + 32 * r}]" for r in range(16)]
        out += [f"  mov {R64[r]}, qword ptr [rdi + {8 * r}]" for r in range(16) if r not in (4, 7, 15)]
        out += ["  mov rdi, qword ptr [rdi + 56]"] + ["  " + p for p in PRE] + ["  " + l for l in s["lines"]]
        out += ["  xchg rdi, qword ptr [rsp]"]
        out += [f"  mov qword ptr [rdi + {8 * r}], {R64[r]}" for r in range(16) if r not in (4, 7, 15)]
        out += ["  pop rax", "  mov qword ptr [rdi + 56], rax"]
        out += [f"  vmovdqu ymmword ptr [rdi + {128 + 32 * r}], ymm{r}" for r in range(16)]
        out += ["  stmxcsr dword ptr [rdi + 900]", "  ldmxcsr dword ptr [rdi + 904]"]
        out += [f"  {cc} byte ptr [rdi + {912 + o}]" for bit, cc, o in FLAGS if s["mask"] & bit]
        out += ["  vzeroupper", "  pop r15", "  pop r14", "  pop r13", "  pop r12", "  pop rbp", "  pop rbx", "  ret", f".size {n}, .-{n}", ""]
    open(path_s, "w").write("\n".join(out) + "\n")
    h = ["/* generated by gen_simd.py */", f"#define NSIMD {len(sel)}",
         "typedef struct { int fp, states; unsigned nanmask; } SimdMeta;",
         "static const SimdMeta simd_meta[NSIMD] = {"]
    h += [f"  {{{int(s['fp'])}, {s['states']}, {s['nan']:#x}u}}," for s in sel]
    h += ["};", "static const char* const simd_desc[NSIMD] = {"]
    h += ['  "' + (s["group"] + ": " + s["desc"]).replace('"', "'") + '",' for s in sel]
    h += ["};", "#ifndef NATIVE"]
    h += [f"void simd_{i}(void*);" for i in range(len(sel))]
    h += ["static void (*const simd_fn[NSIMD])(void*) = {" + ", ".join(f"simd_{i}" for i in range(len(sel))) + "};", "#endif"]
    open(path_h, "w").write("\n".join(h) + "\n")
    print(f"{len(sel)} snippets", file=sys.stderr)


if __name__ == "__main__":
    groups = set(sys.argv[3].split(",")) if len(sys.argv) > 3 and sys.argv[3] else None
    emit(sys.argv[1], sys.argv[2], groups)
