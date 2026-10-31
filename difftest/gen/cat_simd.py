"""SIMD categories: sse (SSE..SSE4.2 + AES/PCLMUL), avx, avx2, fma, f16c.

Legacy-SSE forms must preserve YMM[255:128]; VEX.128 forms must zero it.
Every test starts with random data in all 16 YMM registers (both halves), so
both rules are checked by every SIMD test.
"""
import struct
from core import ALLF, DATA_OFF, PTR, OPERAND_IDX, regname, TF_USES_AVX

MXCSR_VARIANTS = [0x1F80, 0x1F80, 0x1F80, 0x3F80, 0x5F80, 0x7F80, 0x9FC0, 0x1FC0, 0x9F80, 0x1FBF & 0xFFFF]
HALF_SPECIAL = [0x0000, 0x8000, 0x3C00, 0xBC00, 0x7C00, 0xFC00, 0x7E00, 0xFE00, 0x7C01, 0x7D55,
                0x0001, 0x8001, 0x03FF, 0x0400, 0x7BFF, 0xFBFF, 0x3555, 0x4248]


def half_vec(rng, nbytes):
    out = b""
    while len(out) < nbytes:
        v = rng.choice(HALF_SPECIAL) if rng.random() < 0.5 else rng.getrandbits(16)
        out += struct.pack("<H", v)
    return out


def V(C, cat, name, fmt, kind="ps", n=5, w=128, memw=16, align=16, imms=None, fp=False,
      fm=ALLF, undef=(), alias=True, implicit_x0=False, setup=None, notes="", expect="none",
      nodup=False):
    imm_list = imms if imms is not None else [None]
    for imm in imm_list:
        for _ in range(n):
            tid, rng, st = C.new(cat, name)
            for r in range(16):
                st.ymm[r] = half_vec(rng, 32) if kind == "half" else st.rand_vec(kind)
            pool = list(range(1, 16)) if implicit_x0 else list(range(16))
            regs = rng.sample(pool, 4)
            if alias and not nodup and rng.random() < 0.15:
                regs[1] = regs[0]
            if fp and rng.random() < 0.35:
                st.mxcsr = rng.choice(MXCSR_VARIANTS[3:])
            if fp and rng.random() < 0.1:
                st.mxcsr |= rng.choice([0x01, 0x20, 0x3F])     # pre-set sticky flags
            vn = "ymm" if w == 256 else "xmm"
            sub = {}
            for i in range(4):
                sub["X%d" % i] = "%s%d" % (vn, regs[i])
                sub["x%d" % i] = "xmm%d" % regs[i]
                sub["y%d" % i] = "ymm%d" % regs[i]
            g = rng.sample(OPERAND_IDX, 2)
            sub["G32"], sub["G64"], sub["G8"] = regname(g[0], 32), regname(g[0], 64), regname(g[0], 8)
            if imm is not None:
                sub["I"] = str(imm)
            if "{M}" in fmt:
                data = half_vec(rng, memw) if kind == "half" else st.rand_vec(kind, memw)
                sub["M"] = st.mem_operand(memw * 8 if memw * 8 in PTR else 0, data=data, align=align)
                if memw * 8 not in PTR:
                    sub["M"] = sub["M"].strip()
            if setup:
                setup(st, rng, regs, g)
            asm = fmt.format(**sub)
            tf = TF_USES_AVX if (asm.startswith("v") or w == 256) else 0
            C.add(tid, cat, st, asm.split(";"), fm, undef=undef, notes=notes, expect=expect, tflags=tf)


# =================================================================== SSE family
def gen_sse(C):
    cat = "sse"
    for t in ["ps", "pd"]:
        s = "ss" if t == "ps" else "sd"
        sw = 4 if t == "ps" else 8
        for op in ["add", "sub", "mul", "div", "min", "max"]:
            V(C, cat, op + t, op + t + " {X0}, {X1}", t, n=8, fp=True)
            V(C, cat, op + t + ".m", op + t + " {X0}, {M}", t, n=2, fp=True)
            V(C, cat, op + s, op + s + " {X0}, {X1}", t, n=7, fp=True)
            V(C, cat, op + s + ".m", op + s + " {X0}, {M}", t, n=2, memw=sw, align=sw, fp=True)
        for op in ["and", "andn", "or", "xor", "unpckl", "unpckh"]:
            V(C, cat, op + t, op + t + " {X0}, {X1}", t, n=3)
        V(C, cat, "sqrt" + t, "sqrt" + t + " {X0}, {X1}", t, n=8, fp=True)
        V(C, cat, "sqrt" + s, "sqrt" + s + " {X0}, {X1}", t, n=6, fp=True)
        V(C, cat, "cmp" + t, "cmp" + t + " {X0}, {X1}, {I}", t, n=2, imms=range(8), fp=True)
        V(C, cat, "cmp" + s, "cmp" + s + " {X0}, {X1}, {I}", t, n=2, imms=range(8), fp=True)
        V(C, cat, "shuf" + t, "shuf" + t + " {X0}, {X1}, {I}", t, n=4, imms=[0x1B, 0x00, 0xE4, 0x4E, 0xB1, 0x01, 0x02, 0x03] if t == "ps" else [0, 1, 2, 3])
        for op in ["comi", "ucomi"]:
            V(C, cat, op + s, op + s + " {X0}, {X1}", t, n=10, fp=True)
            V(C, cat, op + s + ".m", op + s + " {X0}, {M}", t, n=2, memw=sw, align=sw, fp=True)
        V(C, cat, "movmsk" + t, "movmsk" + t + " {G32}, {X0}", t, n=4)
        V(C, cat, "mova" + t + ".rr", "mova" + t + " {X0}, {X1}", t, n=2)
        V(C, cat, "mova" + t + ".load", "mova" + t + " {X0}, {M}", t, n=2)
        V(C, cat, "movu" + t + ".store", "movu" + t + " {M}, {X0}", t, n=2, align=1)
        V(C, cat, "mov" + s + ".rr", "mov" + s + " {X0}, {X1}", t, n=3)
        V(C, cat, "mov" + s + ".load", "mov" + s + " {X0}, {M}", t, n=3, memw=sw, align=sw,
          notes="load form zeroes bits 127:%d, keeps 255:128" % (sw * 8))
        V(C, cat, "mov" + s + ".store", "mov" + s + " {M}, {X0}", t, n=2, memw=sw, align=sw)
        V(C, cat, "movh" + t + ".load", "movh" + t + " {X0}, {M}", t, n=2, memw=8, align=8)
        V(C, cat, "movl" + t + ".store", "movl" + t + " {M}, {X0}", t, n=2, memw=8, align=8)
        for g in (32, 64):
            gr = "{G32}" if g == 32 else "{G64}"
            V(C, cat, "cvtsi2%s.%d" % (s, g), "cvtsi2%s {X0}, %s" % (s, gr), t, n=5, fp=True,
              setup=lambda st, rng, regs, gg: st.set_gpr(gg[0], st.rand_w(64)))
            V(C, cat, "cvt%s2si.%d" % (s, g), "cvt%s2si %s, {X0}" % (s, gr), t, n=6, fp=True,
              notes="NaN/out-of-range -> integer indefinite (0x80..0)")
            V(C, cat, "cvtt%s2si.%d" % (s, g), "cvtt%s2si %s, {X0}" % (s, gr), t, n=6, fp=True)
    V(C, cat, "movhlps", "movhlps {X0}, {X1}", "ps", n=2)
    V(C, cat, "movlhps", "movlhps {X0}, {X1}", "ps", n=2)
    for op, k in [("cvtsd2ss", "pd"), ("cvtss2sd", "ps"), ("cvtps2pd", "ps"), ("cvtpd2ps", "pd"),
                  ("cvtdq2ps", "int"), ("cvtps2dq", "ps"), ("cvttps2dq", "ps"), ("cvtdq2pd", "int"),
                  ("cvtpd2dq", "pd"), ("cvttpd2dq", "pd")]:
        V(C, cat, op, op + " {X0}, {X1}", k, n=7, fp=True)
    # movd / movq
    V(C, cat, "movd.x_r", "movd {X0}, {G32}", "int", n=3)
    V(C, cat, "movd.r_x", "movd {G32}, {X0}", "int", n=3)
    V(C, cat, "movq.x_r", "movq {X0}, {G64}", "int", n=3)
    V(C, cat, "movq.r_x", "movq {G64}, {X0}", "int", n=3)
    V(C, cat, "movq.x_x", "movq {X0}, {X1}", "int", n=3, notes="zeroes bits 127:64")
    V(C, cat, "movq.load", "movq {X0}, {M}", "int", n=2, memw=8, align=8)
    V(C, cat, "movd.load", "movd {X0}, {M}", "int", n=2, memw=4, align=4)
    V(C, cat, "movdqa.load", "movdqa {X0}, {M}", "int", n=2)
    V(C, cat, "movdqu.store", "movdqu {M}, {X0}", "int", n=2, align=1)
    # SSE2 integer
    for op in ["paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq", "paddsb", "paddsw",
               "paddusb", "paddusw", "psubsb", "psubsw", "psubusb", "psubusw", "pmullw", "pmulhw", "pmulhuw",
               "pmuludq", "pmaddwd", "pavgb", "pavgw", "pminub", "pmaxub", "pminsw", "pmaxsw", "psadbw",
               "pand", "pandn", "por", "pxor", "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd",
               "packsswb", "packssdw", "packuswb", "punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq",
               "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq"]:
        V(C, cat, op, op + " {X0}, {X1}", "int", n=5)
        V(C, cat, op + ".m", op + " {X0}, {M}", "int", n=1)
    for op in ["pshufd", "pshuflw", "pshufhw"]:
        V(C, cat, op, op + " {X0}, {X1}, {I}", "int", n=1, imms=[0x1B, 0x00, 0xE4, 0x4E, 0xD8, 0x93])
    for op, w in [("psllw", 16), ("psrlw", 16), ("psraw", 16), ("pslld", 32), ("psrld", 32), ("psrad", 32),
                  ("psllq", 64), ("psrlq", 64)]:
        V(C, cat, op + ".i", op + " {X0}, {I}", "int", n=1, imms=[0, 1, w // 2, w - 1, w, 255])

        def setcnt(st, rng, regs, g, w=w):
            cnt = rng.choice([0, 1, w - 1, w, 1 << 32, 0xFFFFFFFFFFFFFFFF, 3])
            st.ymm[regs[1]] = cnt.to_bytes(8, "little") + st.ymm[regs[1]][8:]
        V(C, cat, op + ".x", op + " {X0}, {X1}", "int", n=5, setup=setcnt, nodup=True,
          notes="count = full low 64 bits of source; >= width -> zero / sign fill")
    for op in ["pslldq", "psrldq"]:
        V(C, cat, op, op + " {X0}, {I}", "int", n=1, imms=[0, 1, 7, 8, 15, 16, 255])
    V(C, cat, "pmovmskb", "pmovmskb {G32}, {X0}", "int", n=4)
    V(C, cat, "pextrw", "pextrw {G32}, {X0}, {I}", "int", n=1, imms=[0, 3, 7, 9])
    V(C, cat, "pinsrw", "pinsrw {X0}, {G32}, {I}", "int", n=1, imms=[0, 5, 7, 8])

    def mmdq(st, rng, regs, g):
        st.gpr[7] = st.gpr[15] + 64
    V(C, cat, "maskmovdqu", "maskmovdqu {X0}, {X1}", "int", n=4, setup=mmdq, nodup=True,
      notes="byte-masked non-temporal store to [rdi]")
    # SSE3
    for op, k in [("addsubps", "ps"), ("addsubpd", "pd"), ("haddps", "ps"), ("haddpd", "pd"),
                  ("hsubps", "ps"), ("hsubpd", "pd")]:
        V(C, cat, op, op + " {X0}, {X1}", k, n=5, fp=True)
    for op, k in [("movddup", "pd"), ("movshdup", "ps"), ("movsldup", "ps")]:
        V(C, cat, op, op + " {X0}, {X1}", k, n=2)
    V(C, cat, "lddqu", "lddqu {X0}, {M}", "int", n=2, align=1)
    # SSSE3
    for op in ["pshufb", "phaddw", "phaddd", "phaddsw", "phsubw", "phsubd", "phsubsw", "pmaddubsw",
               "pmulhrsw", "psignb", "psignw", "psignd", "pabsb", "pabsw", "pabsd"]:
        V(C, cat, op, op + " {X0}, {X1}", "int", n=5)
    V(C, cat, "palignr", "palignr {X0}, {X1}, {I}", "int", n=1, imms=[0, 1, 4, 8, 15, 16, 20, 31, 32, 255])
    # SSE4.1
    V(C, cat, "blendps", "blendps {X0}, {X1}, {I}", "ps", n=1, imms=[0, 5, 0xA, 0xF])
    V(C, cat, "blendpd", "blendpd {X0}, {X1}, {I}", "pd", n=1, imms=[0, 1, 2, 3])
    V(C, cat, "pblendw", "pblendw {X0}, {X1}, {I}", "int", n=1, imms=[0, 0x55, 0xF0, 0xFF])
    for op, k in [("blendvps", "ps"), ("blendvpd", "pd"), ("pblendvb", "int")]:
        V(C, cat, op, op + " {X0}, {X1}, xmm0", k, n=5, implicit_x0=True, notes="xmm0 implicit mask (sign bits)")
    V(C, cat, "dpps", "dpps {X0}, {X1}, {I}", "ps", n=2, imms=[0xFF, 0x71, 0xF1, 0x3C, 0x00, 0x8F], fp=True)
    V(C, cat, "dppd", "dppd {X0}, {X1}, {I}", "pd", n=2, imms=[0x33, 0x31, 0x12, 0x00], fp=True)
    for op, k in [("roundps", "ps"), ("roundpd", "pd"), ("roundss", "ps"), ("roundsd", "pd")]:
        V(C, cat, op, op + " {X0}, {X1}, {I}", k, n=2, imms=[0, 1, 2, 3, 4, 8, 9, 10, 11, 12], fp=True)
    for op in ["pmulld", "pmuldq", "pminsb", "pminsd", "pminuw", "pminud", "pmaxsb", "pmaxsd", "pmaxuw",
               "pmaxud", "pcmpeqq", "packusdw", "pcmpgtq"]:
        V(C, cat, op, op + " {X0}, {X1}", "int", n=5)
    for op in ["pmovzxbw", "pmovzxbd", "pmovzxbq", "pmovzxwd", "pmovzxwq", "pmovzxdq",
               "pmovsxbw", "pmovsxbd", "pmovsxbq", "pmovsxwd", "pmovsxwq", "pmovsxdq"]:
        V(C, cat, op, op + " {X0}, {X1}", "int", n=3)
    V(C, cat, "pmovzxbw.m", "pmovzxbw {X0}, {M}", "int", n=2, memw=8, align=1)
    V(C, cat, "ptest", "ptest {X0}, {X1}", "int", n=10, notes="ZF/CF defined, AF OF PF SF cleared")

    def ptest_zero(st, rng, regs, g):
        st.ymm[regs[1]] = bytes(16) + st.ymm[regs[1]][16:]
    V(C, cat, "ptest.zero", "ptest {X0}, {X1}", "int", n=3, setup=ptest_zero, nodup=True)
    V(C, cat, "pextrb", "pextrb {G32}, {X0}, {I}", "int", n=1, imms=[0, 7, 15, 17])
    V(C, cat, "pextrd", "pextrd {G32}, {X0}, {I}", "int", n=1, imms=[0, 1, 3, 5])
    V(C, cat, "pextrq", "pextrq {G64}, {X0}, {I}", "int", n=1, imms=[0, 1, 3])
    V(C, cat, "pextrd.m", "pextrd {M}, {X0}, 2", "int", n=2, memw=4, align=4)
    V(C, cat, "pinsrb", "pinsrb {X0}, {G32}, {I}", "int", n=1, imms=[0, 9, 15])
    V(C, cat, "pinsrd", "pinsrd {X0}, {G32}, {I}", "int", n=1, imms=[0, 2, 3])
    V(C, cat, "pinsrq", "pinsrq {X0}, {G64}, {I}", "int", n=1, imms=[0, 1])
    V(C, cat, "insertps", "insertps {X0}, {X1}, {I}", "ps", n=1, imms=[0x00, 0x10, 0x4E, 0xC0, 0x3F, 0x9A, 0x30])
    V(C, cat, "insertps.m", "insertps {X0}, {M}, {I}", "ps", n=1, memw=4, align=4, imms=[0x00, 0x20, 0xC5])
    V(C, cat, "extractps", "extractps {G32}, {X0}, {I}", "ps", n=1, imms=[0, 1, 2, 3])
    V(C, cat, "phminposuw", "phminposuw {X0}, {X1}", "int", n=5)
    V(C, cat, "mpsadbw", "mpsadbw {X0}, {X1}, {I}", "int", n=1, imms=range(8))
    V(C, cat, "movntdqa", "movntdqa {X0}, {M}", "int", n=2)
    # SSE4.2 string compares (flags fully defined)
    for op in ["pcmpistri", "pcmpistrm", "pcmpestri", "pcmpestrm"]:
        def lens(st, rng, regs, g):
            st.gpr[0] = rng.choice([0, 3, 16, 17, 0xFFFFFFFFFFFFFFFE, 0x100000005])
            st.gpr[2] = rng.choice([0, 7, 15, 16, 0xFFFFFFFFFFFFFFF0])
            if rng.random() < 0.5:   # embed NULs for the implicit-length forms
                b = bytearray(st.ymm[regs[1]])
                b[rng.randrange(16)] = 0
                st.ymm[regs[1]] = bytes(b)
        V(C, cat, op, op + " {X1}, {X2}, {I}", "int", n=2, imms=[0x00, 0x08, 0x0C, 0x18, 0x1A, 0x40, 0x44, 0x4C, 0x01, 0x09, 0x34, 0x70],
          implicit_x0=op.endswith("m"), setup=lens, nodup=True)
    # AES-NI / PCLMULQDQ (Zen 2 has both)
    V(C, cat, "pclmulqdq", "pclmulqdq {X0}, {X1}, {I}", "int", n=2, imms=[0x00, 0x01, 0x10, 0x11])
    for op in ["aesenc", "aesenclast", "aesdec", "aesdeclast"]:
        V(C, cat, op, op + " {X0}, {X1}", "int", n=3)
    V(C, cat, "aesimc", "aesimc {X0}, {X1}", "int", n=3)
    V(C, cat, "aeskeygenassist", "aeskeygenassist {X0}, {X1}, {I}", "int", n=1, imms=[0x01, 0x1B, 0x80])
    # alignment faults: legacy SSE memory operands must be 16-byte aligned
    V(C, cat, "addps.misaligned", "addps {X0}, xmmword ptr [r15+4]", "ps", n=2, expect="GP",
      notes="legacy SSE packed memory operand not 16-aligned -> #GP")
    V(C, cat, "movaps.misaligned", "movaps {X0}, xmmword ptr [r15+8]", "ps", n=2, expect="GP")
    V(C, cat, "movups.misaligned", "movups {X0}, xmmword ptr [r15+8]", "ps", n=2)


# =================================================================== AVX
def gen_avx(C):
    cat = "avx"
    for w in (128, 256):
        sfx = ".%d" % w
        for op, k in [("vaddps", "ps"), ("vaddpd", "pd"), ("vsubps", "ps"), ("vsubpd", "pd"), ("vmulps", "ps"),
                      ("vmulpd", "pd"), ("vdivps", "ps"), ("vdivpd", "pd"), ("vminps", "ps"), ("vminpd", "pd"),
                      ("vmaxps", "ps"), ("vmaxpd", "pd"), ("vaddsubps", "ps"), ("vaddsubpd", "pd"),
                      ("vhaddps", "ps"), ("vhaddpd", "pd")]:
            V(C, cat, op + sfx, op + " {X0}, {X1}, {X2}", k, n=4, w=w, fp=True)
            V(C, cat, op + ".m" + sfx, op + " {X0}, {X1}, {M}", k, n=1, w=w, memw=w // 8, align=4, fp=True,
              notes="VEX memory operands need no alignment")
        for op, k in [("vandps", "ps"), ("vandnps", "ps"), ("vorps", "ps"), ("vxorps", "ps"), ("vunpcklps", "ps"),
                      ("vunpckhps", "ps"), ("vunpcklpd", "pd"), ("vunpckhpd", "pd")]:
            V(C, cat, op + sfx, op + " {X0}, {X1}, {X2}", k, n=2, w=w)
        V(C, cat, "vsqrtps" + sfx, "vsqrtps {X0}, {X1}", "ps", n=4, w=w, fp=True)
        V(C, cat, "vsqrtpd" + sfx, "vsqrtpd {X0}, {X1}", "pd", n=4, w=w, fp=True)
        V(C, cat, "vroundps" + sfx, "vroundps {X0}, {X1}, {I}", "ps", n=1, w=w, imms=[0, 1, 2, 3, 4, 9, 12], fp=True)
        V(C, cat, "vroundpd" + sfx, "vroundpd {X0}, {X1}, {I}", "pd", n=1, w=w, imms=[0, 1, 2, 3, 4, 9, 12], fp=True)
        V(C, cat, "vcmpps" + sfx, "vcmpps {X0}, {X1}, {X2}, {I}", "ps", n=1, w=w, imms=range(32), fp=True)
        V(C, cat, "vcmppd" + sfx, "vcmppd {X0}, {X1}, {X2}, {I}", "pd", n=1, w=w, imms=range(32), fp=True)
        V(C, cat, "vblendps" + sfx, "vblendps {X0}, {X1}, {X2}, {I}", "ps", n=1, w=w, imms=[0, 0x5A, 0xFF, 0x0F])
        V(C, cat, "vblendpd" + sfx, "vblendpd {X0}, {X1}, {X2}, {I}", "pd", n=1, w=w, imms=[0, 5, 0xA, 0xF])
        V(C, cat, "vblendvps" + sfx, "vblendvps {X0}, {X1}, {X2}, {X3}", "ps", n=3, w=w)
        V(C, cat, "vblendvpd" + sfx, "vblendvpd {X0}, {X1}, {X2}, {X3}", "pd", n=3, w=w)
        V(C, cat, "vshufps" + sfx, "vshufps {X0}, {X1}, {X2}, {I}", "ps", n=1, w=w, imms=[0x1B, 0x4E, 0xE4, 0x00])
        V(C, cat, "vshufpd" + sfx, "vshufpd {X0}, {X1}, {X2}, {I}", "pd", n=1, w=w, imms=[0, 5, 0xA, 0xF])
        V(C, cat, "vpermilps.i" + sfx, "vpermilps {X0}, {X1}, {I}", "ps", n=1, w=w, imms=[0x1B, 0x00, 0xB1, 0x4E])
        V(C, cat, "vpermilps.v" + sfx, "vpermilps {X0}, {X1}, {X2}", "ps", n=3, w=w)
        V(C, cat, "vpermilpd.i" + sfx, "vpermilpd {X0}, {X1}, {I}", "pd", n=1, w=w, imms=[0, 1, 5, 0xF])
        V(C, cat, "vpermilpd.v" + sfx, "vpermilpd {X0}, {X1}, {X2}", "pd", n=3, w=w)
        V(C, cat, "vtestps" + sfx, "vtestps {X0}, {X1}", "ps", n=5, w=w)
        V(C, cat, "vtestpd" + sfx, "vtestpd {X0}, {X1}", "pd", n=5, w=w)
        V(C, cat, "vptest" + sfx, "vptest {X0}, {X1}", "int", n=5, w=w)
        V(C, cat, "vmovmskps" + sfx, "vmovmskps {G32}, {X0}", "ps", n=2, w=w)
        V(C, cat, "vmovmskpd" + sfx, "vmovmskpd {G32}, {X0}", "pd", n=2, w=w)
        V(C, cat, "vdpps" + sfx, "vdpps {X0}, {X1}, {X2}, {I}", "ps", n=1, w=w, imms=[0xFF, 0x71, 0xF3, 0x1F], fp=True)
        for op, k in [("vmovddup", "pd"), ("vmovshdup", "ps"), ("vmovsldup", "ps")]:
            V(C, cat, op + sfx, op + " {X0}, {X1}", k, n=2, w=w)
        for op, k in [("vcvtdq2ps", "int"), ("vcvtps2dq", "ps"), ("vcvttps2dq", "ps")]:
            V(C, cat, op + sfx, op + " {X0}, {X1}", k, n=4, w=w, fp=True)
        V(C, cat, "vmaskmovps.load" + sfx, "vmaskmovps {X0}, {X1}, {M}", "ps", n=3, w=w, memw=w // 8, align=4,
          notes="masked-out lanes read as zero and never fault")
        V(C, cat, "vmaskmovps.store" + sfx, "vmaskmovps {M}, {X1}, {X0}", "ps", n=3, w=w, memw=w // 8, align=4)
        V(C, cat, "vmaskmovpd.load" + sfx, "vmaskmovpd {X0}, {X1}, {M}", "pd", n=2, w=w, memw=w // 8, align=8)
        V(C, cat, "vmaskmovpd.store" + sfx, "vmaskmovpd {M}, {X1}, {X0}", "pd", n=2, w=w, memw=w // 8, align=8)
        V(C, cat, "vmovaps.load" + sfx, "vmovaps {X0}, {M}", "ps", n=2, w=w, memw=w // 8, align=w // 8)
        V(C, cat, "vmovups.store" + sfx, "vmovups {M}, {X0}", "ps", n=2, w=w, memw=w // 8, align=1)
        V(C, cat, "vmovdqu.load" + sfx, "vmovdqu {X0}, {M}", "int", n=2, w=w, memw=w // 8, align=1)
        V(C, cat, "vmovaps.rr" + sfx, "vmovaps {X0}, {X1}", "ps", n=2, w=w)
    # scalar VEX: upper 127:32/64 from src1, 255:128 zeroed
    for op in ["vaddss", "vaddsd", "vsubss", "vsubsd", "vmulss", "vmulsd", "vdivss", "vdivsd", "vminss",
               "vminsd", "vmaxss", "vmaxsd", "vsqrtss", "vsqrtsd"]:
        k = "ps" if op.endswith("ss") else "pd"
        V(C, cat, op, op + " {x0}, {x1}, {x2}", k, n=4, fp=True)
    V(C, cat, "vmovss.rr", "vmovss {x0}, {x1}, {x2}", "ps", n=2)
    V(C, cat, "vmovss.load", "vmovss {x0}, {M}", "ps", n=2, memw=4, align=4)
    V(C, cat, "vmovsd.load", "vmovsd {x0}, {M}", "pd", n=2, memw=8, align=8)
    V(C, cat, "vmovd.x_r", "vmovd {x0}, {G32}", "int", n=2)
    V(C, cat, "vmovq.x_x", "vmovq {x0}, {x1}", "int", n=2)
    V(C, cat, "vcvtss2sd", "vcvtss2sd {x0}, {x1}, {x2}", "ps", n=3, fp=True)
    V(C, cat, "vcvtsd2ss", "vcvtsd2ss {x0}, {x1}, {x2}", "pd", n=3, fp=True)
    V(C, cat, "vcvtsi2ss", "vcvtsi2ss {x0}, {x1}, {G64}", "ps", n=3, fp=True)
    V(C, cat, "vcvttss2si", "vcvttss2si {G64}, {x0}", "ps", n=3, fp=True)
    V(C, cat, "vucomiss", "vucomiss {x0}, {x1}", "ps", n=4, fp=True)
    V(C, cat, "vcomisd", "vcomisd {x0}, {x1}", "pd", n=4, fp=True)
    V(C, cat, "vcvtps2pd.256", "vcvtps2pd {y0}, {x1}", "ps", n=4, fp=True)
    V(C, cat, "vcvtpd2ps.256", "vcvtpd2ps {x0}, {y1}", "pd", n=4, fp=True)
    V(C, cat, "vcvtdq2pd.256", "vcvtdq2pd {y0}, {x1}", "int", n=3, fp=True)
    V(C, cat, "vcvttpd2dq.256", "vcvttpd2dq {x0}, {y1}", "pd", n=4, fp=True)
    V(C, cat, "vperm2f128", "vperm2f128 {y0}, {y1}, {y2}, {I}", "ps", n=1, imms=[0x00, 0x01, 0x10, 0x20, 0x31, 0x08, 0x80, 0x88, 0x13, 0x02])
    V(C, cat, "vbroadcastss.m", "vbroadcastss {y0}, {M}", "ps", n=2, memw=4, align=4)
    V(C, cat, "vbroadcastss.m128", "vbroadcastss {x0}, {M}", "ps", n=2, memw=4, align=4)
    V(C, cat, "vbroadcastsd.m", "vbroadcastsd {y0}, {M}", "pd", n=2, memw=8, align=8)
    V(C, cat, "vbroadcastf128", "vbroadcastf128 {y0}, {M}", "ps", n=2, memw=16, align=1)
    V(C, cat, "vinsertf128", "vinsertf128 {y0}, {y1}, {x2}, {I}", "ps", n=2, imms=[0, 1])
    V(C, cat, "vextractf128", "vextractf128 {x0}, {y1}, {I}", "ps", n=2, imms=[0, 1])
    V(C, cat, "vextractf128.m", "vextractf128 {M}, {y1}, 1", "ps", n=2, memw=16, align=1)
    V(C, cat, "vzeroupper", "vzeroupper", "ps", n=2)
    V(C, cat, "vzeroall", "vzeroall", "ps", n=2)
    V(C, cat, "vex128_zeroes_upper", "vpor {x0}, {x1}, {x2}", "int", n=3, notes="VEX.128 clears 255:128")
    V(C, cat, "sse_keeps_upper", "por {x0}, {x1}", "int", n=3, notes="legacy SSE keeps 255:128")
    V(C, cat, "vmovaps.misaligned", "vmovaps {y0}, ymmword ptr [r15+16]", "ps", n=2, expect="GP")


# =================================================================== AVX2
def gen_avx2(C):
    cat = "avx2"
    binops = ["vpaddb", "vpaddw", "vpaddd", "vpaddq", "vpsubb", "vpsubw", "vpsubd", "vpsubq", "vpaddsb", "vpaddusw",
              "vpsubusb", "vpsubsw", "vpmullw", "vpmulld", "vpmulhw", "vpmulhuw", "vpmuludq", "vpmuldq", "vpmaddwd",
              "vpmaddubsw", "vpmulhrsw", "vpavgb", "vpavgw", "vpminub", "vpmaxub", "vpminsw", "vpmaxsw", "vpminsd",
              "vpmaxud", "vpsadbw", "vpand", "vpandn", "vpor", "vpxor", "vpcmpeqb", "vpcmpeqw", "vpcmpeqd",
              "vpcmpeqq", "vpcmpgtb", "vpcmpgtw", "vpcmpgtd", "vpcmpgtq", "vpacksswb", "vpackssdw", "vpackuswb",
              "vpackusdw", "vpunpcklbw", "vpunpckhbw", "vpunpcklwd", "vpunpckldq", "vpunpckhdq", "vpunpcklqdq",
              "vpunpckhqdq", "vpshufb", "vpsignb", "vpsignd", "vphaddd", "vphaddw", "vphsubd"]
    for op in binops:
        V(C, cat, op, op + " {y0}, {y1}, {y2}", "int", n=4, w=256)
    V(C, cat, "vpaddd.m", "vpaddd {y0}, {y1}, {M}", "int", n=2, w=256, memw=32, align=1)
    for op in ["vpabsb", "vpabsw", "vpabsd"]:
        V(C, cat, op, op + " {y0}, {y1}", "int", n=3, w=256)

    V(C, cat, "vpermd", "vpermd {y0}, {y1}, {y2}", "int", n=5, w=256, nodup=True,
      notes="Intel order: vpermd dst, idx, src")
    V(C, cat, "vpermps", "vpermps {y0}, {y1}, {y2}", "ps", n=5, w=256, nodup=True)
    V(C, cat, "vpermq", "vpermq {y0}, {y1}, {I}", "int", n=1, w=256, imms=[0x1B, 0x00, 0xD8, 0x4E, 0x93, 0xFF])
    V(C, cat, "vpermpd", "vpermpd {y0}, {y1}, {I}", "pd", n=1, w=256, imms=[0x1B, 0x44, 0xE4])
    V(C, cat, "vperm2i128", "vperm2i128 {y0}, {y1}, {y2}, {I}", "int", n=1, w=256, imms=[0x00, 0x01, 0x20, 0x31, 0x08, 0x80, 0x83])
    V(C, cat, "vpalignr", "vpalignr {y0}, {y1}, {y2}, {I}", "int", n=1, w=256, imms=[0, 1, 8, 15, 16, 20, 31],
      notes="operates per 128-bit lane")
    V(C, cat, "vpblendd.256", "vpblendd {y0}, {y1}, {y2}, {I}", "int", n=1, w=256, imms=[0x00, 0x55, 0xF0, 0xA5, 0xFF])
    V(C, cat, "vpblendd.128", "vpblendd {x0}, {x1}, {x2}, {I}", "int", n=1, imms=[0x05, 0xF3])
    V(C, cat, "vpblendw", "vpblendw {y0}, {y1}, {y2}, {I}", "int", n=1, w=256, imms=[0x00, 0x5A, 0xFF])
    V(C, cat, "vpblendvb", "vpblendvb {y0}, {y1}, {y2}, {y3}", "int", n=4, w=256)
    for op, lw in [("vpsllvd", 32), ("vpsrlvd", 32), ("vpsravd", 32), ("vpsllvq", 64), ("vpsrlvq", 64)]:
        def cnts(st, rng, regs, g, lw=lw):
            n = 32 // (lw // 8)
            st.ymm[regs[2]] = b"".join(rng.choice([0, 1, lw - 1, lw, lw + 1, 0xFFFFFFFF, rng.randrange(lw)]).to_bytes(lw // 8, "little")
                                       for _ in range(n))
        for w in (128, 256):
            V(C, cat, "%s.%d" % (op, w), op + " {X0}, {X1}, {X2}", "int", n=4, w=w, setup=cnts, nodup=True,
              notes="per-lane counts >= width give 0 (sravd: sign fill)")
    for op, lw in [("vpsllw", 16), ("vpsrlw", 16), ("vpsraw", 16), ("vpslld", 32), ("vpsrld", 32), ("vpsrad", 32),
                   ("vpsllq", 64), ("vpsrlq", 64)]:
        V(C, cat, op + ".i", op + " {y0}, {y1}, {I}", "int", n=1, w=256, imms=[0, 1, lw - 1, lw, 200])
    V(C, cat, "vpsrld.x", "vpsrld {y0}, {y1}, {x2}", "int", n=3, w=256, nodup=True,
      setup=lambda st, rng, regs, g: st.__setattr__("ymm", st.ymm[:regs[2]] + [rng.choice([3, 31, 32, 1 << 40]).to_bytes(8, "little") + st.ymm[regs[2]][8:]] + st.ymm[regs[2] + 1:]))
    for op in ["vpslldq", "vpsrldq"]:
        V(C, cat, op, op + " {y0}, {y1}, {I}", "int", n=1, w=256, imms=[0, 1, 8, 15, 16, 255])
    for op in ["vpshufd", "vpshuflw", "vpshufhw"]:
        V(C, cat, op, op + " {y0}, {y1}, {I}", "int", n=1, w=256, imms=[0x1B, 0xE4, 0x4E])
    V(C, cat, "vinserti128", "vinserti128 {y0}, {y1}, {x2}, {I}", "int", n=2, imms=[0, 1])
    V(C, cat, "vextracti128", "vextracti128 {x0}, {y1}, {I}", "int", n=2, imms=[0, 1])
    for op in ["vpbroadcastb", "vpbroadcastw", "vpbroadcastd", "vpbroadcastq"]:
        V(C, cat, op + ".256", op + " {y0}, {x1}", "int", n=2)
        V(C, cat, op + ".128", op + " {x0}, {x1}", "int", n=1)
    V(C, cat, "vpbroadcastd.m", "vpbroadcastd {y0}, {M}", "int", n=2, memw=4, align=1)
    V(C, cat, "vbroadcastss.r", "vbroadcastss {y0}, {x1}", "ps", n=2)
    V(C, cat, "vbroadcastsd.r", "vbroadcastsd {y0}, {x1}", "pd", n=2)
    for op in ["vpmovzxbw", "vpmovzxbd", "vpmovzxbq", "vpmovzxwd", "vpmovzxwq", "vpmovzxdq",
               "vpmovsxbw", "vpmovsxbd", "vpmovsxbq", "vpmovsxwd", "vpmovsxwq", "vpmovsxdq"]:
        V(C, cat, op, op + " {y0}, {x1}", "int", n=2)
    V(C, cat, "vpmovmskb", "vpmovmskb {G32}, {y0}", "int", n=4)
    V(C, cat, "vmpsadbw", "vmpsadbw {y0}, {y1}, {y2}, {I}", "int", n=1, imms=[0, 0x05, 0x2A, 0x3F])
    for op, lw in [("vpmaskmovd", 4), ("vpmaskmovq", 8)]:
        V(C, cat, op + ".load", op + " {y0}, {y1}, {M}", "int", n=3, memw=32, align=lw)
        V(C, cat, op + ".store", op + " {M}, {y1}, {y0}", "int", n=3, memw=32, align=lw)
    # gathers
    gathers = [("vpgatherdd", 4, 4, "int"), ("vpgatherdq", 4, 8, "int"), ("vpgatherqd", 8, 4, "int"),
               ("vpgatherqq", 8, 8, "int"), ("vgatherdps", 4, 4, "ps"), ("vgatherdpd", 4, 8, "pd"),
               ("vgatherqps", 8, 4, "ps"), ("vgatherqpd", 8, 8, "pd")]
    for op, iw, ew, k in gathers:
        for w in (128, 256):
            # register widths per SDM
            if iw == ew:
                dst, idx, msk = ("ymm" if w == 256 else "xmm",) * 3
            elif iw == 4:   # dword index, qword elems: dst/mask w, index xmm
                dst, idx, msk = ("ymm" if w == 256 else "xmm"), "xmm", ("ymm" if w == 256 else "xmm")
            else:           # qword index, dword elems: dst/mask xmm, index w
                dst, idx, msk = "xmm", ("ymm" if w == 256 else "xmm"), "xmm"
            for kk in range(4):
                tid, rng, st = C.new(cat, "%s.%d" % (op, w))
                for r in range(16):
                    st.ymm[r] = st.rand_vec(k)
                rd, ri, rm = rng.sample(range(16), 3)
                scale = rng.choice([1, 2, 4, 8])
                st.patch(DATA_OFF - 0x400, st.rand_vec(k, 0x800))
                lanes = 32 // iw
                vals = [rng.randrange(-0x400 // scale, 0x3F8 // scale) for _ in range(lanes)]
                st.ymm[ri] = b"".join((v & ((1 << (8 * iw)) - 1)).to_bytes(iw, "little") for v in vals)
                mlanes = 32 // ew
                st.ymm[rm] = b"".join(((rng.choice([0, 1]) << (8 * ew - 1)) | rng.getrandbits(8 * ew - 1)).to_bytes(ew, "little")
                                      for _ in range(mlanes))
                asm = "%s %s%d, [r15+%s%d*%d], %s%d" % (op, dst, rd, idx, ri, scale, msk, rm)
                C.add(tid, cat, st, asm, notes="mask register is cleared on completion; masked-off elements keep dst",
                      tflags=TF_USES_AVX)


# =================================================================== FMA
def gen_fma(C):
    cat = "fma"
    for base in ["vfmadd", "vfmsub", "vfnmadd", "vfnmsub"]:
        for order in ["132", "213", "231"]:
            for t in ["ps", "pd"]:
                for w in (128, 256):
                    op = base + order + t
                    V(C, cat, "%s.%d" % (op, w), op + " {X0}, {X1}, {X2}", t, n=4, w=w, fp=True,
                      notes="single rounding")
                op = base + order + ("ss" if t == "ps" else "sd")
                V(C, cat, op, op + " {x0}, {x1}, {x2}", t, n=4, fp=True)
            V(C, cat, base + order + "ps.m", base + order + "ps {y0}, {y1}, {M}", "ps", n=1, w=256, memw=32, align=4, fp=True)
    for base in ["vfmaddsub", "vfmsubadd"]:
        for order in ["132", "213", "231"]:
            for t in ["ps", "pd"]:
                for w in (128, 256):
                    op = base + order + t
                    V(C, cat, "%s.%d" % (op, w), op + " {X0}, {X1}, {X2}", t, n=2, w=w, fp=True)

    # exactness check: a*b+c where a*b is not representable (fused vs unfused differ)
    def exact(st, rng, regs, g):
        a = struct.pack("<f", 1.0 + 2.0 ** -12) * 8
        c = struct.pack("<f", -(1.0 + 2.0 ** -11)) * 8
        st.ymm[regs[0]], st.ymm[regs[1]], st.ymm[regs[2]] = a, a, c
    V(C, cat, "vfmadd231ps.fused", "vfmadd231ps {y2}, {y0}, {y1}", "ps", n=2, w=256, setup=exact, nodup=True,
      notes="result 2^-24 only if fused (single rounding)")


# =================================================================== F16C
def gen_f16c(C):
    cat = "f16c"
    V(C, cat, "vcvtph2ps.128", "vcvtph2ps {x0}, {x1}", "half", n=8)
    V(C, cat, "vcvtph2ps.256", "vcvtph2ps {y0}, {x1}", "half", n=8)
    V(C, cat, "vcvtph2ps.m", "vcvtph2ps {y0}, {M}", "half", n=3, memw=16, align=2)
    for imm in [0, 1, 2, 3, 4, 8]:
        V(C, cat, "vcvtps2ph.128.i%d" % imm, "vcvtps2ph {x0}, {x1}, %d" % imm, "ps", n=4, fp=True)
        V(C, cat, "vcvtps2ph.256.i%d" % imm, "vcvtps2ph {x0}, {y1}, %d" % imm, "ps", n=4, fp=True)
    V(C, cat, "vcvtps2ph.m", "vcvtps2ph {M}, {y1}, 0", "ps", n=3, memw=16, align=2, fp=True)


# NaN-propagation stress: every lane of every source is a NaN, so the result
# lane is decided purely by the x86 NaN rules (SSE/AVX: first source wins,
# quieted; FMA: first NaN of X, Y, Z). ARM's default rule (first SNaN, else first
# QNaN) differs, so a recompiler must handle these explicitly.
NAN32 = [0x7F800001, 0x7FBFFFFF, 0xFF812345, 0x7FC00000, 0x7FC00001, 0xFFFFFFFF, 0x7FE00000, 0xFFC12345]
NAN64 = [0x7FF0000000000001, 0x7FF7FFFFFFFFFFFF, 0xFFF0000000012345, 0x7FF8000000000000,
         0x7FF8000000000001, 0xFFFFFFFFFFFFFFFF, 0x7FFC000000000000, 0xFFF8000000012345]


def nan_fill(ew):
    def setup(st, rng, regs, g):
        pool = NAN32 if ew == 32 else NAN64
        for r in regs[:3]:
            st.ymm[r] = b"".join(rng.choice(pool).to_bytes(ew // 8, "little") for _ in range(32 // (ew // 8)))
    return setup


def gen_nan(C):
    for op in ["addps", "subps", "mulps", "divps", "addss", "mulss", "haddps", "addsubps"]:
        V(C, "sse", "nan2." + op, op + " {X0}, {X1}", "ps", n=4, nodup=True, setup=nan_fill(32))
    for op in ["addpd", "divpd", "subsd", "mulsd"]:
        V(C, "sse", "nan2." + op, op + " {X0}, {X1}", "pd", n=4, nodup=True, setup=nan_fill(64))
    for op, k, w in [("vaddps", 32, 128), ("vaddps", 32, 256), ("vmulps", 32, 256), ("vsubpd", 64, 256),
                     ("vdivpd", 64, 128), ("vaddss", 32, 128), ("vmulsd", 64, 128)]:
        fmt = op + (" {X0}, {X1}, {X2}" if w == 256 or not op.endswith(("ss", "sd")) else " {x0}, {x1}, {x2}")
        V(C, "avx", "nan2.%s.%d" % (op, w), fmt, "ps" if k == 32 else "pd", n=4, w=w, nodup=True, setup=nan_fill(k))
    for op, k in [("vfmadd132ps", 32), ("vfmadd213ps", 32), ("vfmadd231ps", 32), ("vfnmsub231pd", 64),
                  ("vfmadd231ss", 32), ("vfmsub132sd", 64)]:
        w = 128 if op.endswith(("ss", "sd")) else 256
        V(C, "fma", "nan3." + op, op + " {X0}, {X1}, {X2}", "ps" if k == 32 else "pd", n=4, w=w, nodup=True,
          setup=nan_fill(k))

    def mixed(ew):          # half the lanes NaN, half numbers: NaN vs number selection
        def setup(st, rng, regs, g):
            pool = NAN32 if ew == 32 else NAN64
            for r in regs[:3]:
                lanes = []
                for _ in range(32 // (ew // 8)):
                    lanes.append(rng.choice(pool) if rng.random() < 0.5 else int.from_bytes(st.lane("ps" if ew == 32 else "pd"), "little"))
                st.ymm[r] = b"".join(x.to_bytes(ew // 8, "little") for x in lanes)
        return setup
    V(C, "fma", "nan3.mixed.vfmadd231ps", "vfmadd231ps {y0}, {y1}, {y2}", "ps", n=6, w=256, nodup=True, setup=mixed(32))
    V(C, "avx", "nan2.mixed.vmulps", "vmulps {y0}, {y1}, {y2}", "ps", n=6, w=256, nodup=True, setup=mixed(32))


def gen_all(C):
    gen_sse(C)
    gen_avx(C)
    gen_avx2(C)
    gen_fma(C)
    gen_f16c(C)
    gen_nan(C)
