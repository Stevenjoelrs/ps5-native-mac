"""x87 basics and atomics.

x87 scope: loads/stores/conversions, the four basic arithmetic ops, sqrt,
abs/chs, frndint, fscale, fxtract, fprem/fprem1, compares (FCOM/FUCOM/FCOMI),
FCMOVcc, stack manipulation, constants (rounding-control dependent) and
precision control. Transcendentals (fsin, fptan, f2xm1, fyl2x ...) are
deliberately excluded: their results are implementation-specific.
"""
import struct
from core import (ALLF, CF, PF, ZF, DF, OF, SF, AF, STATUS, OPERAND_IDX, PTR, regname, mask,
                  f80_from_float, f80_raw, x87_push_values, F64_SPECIAL, TF_USES_X87)

C0, C1, C2, C3 = 0x0100, 0x0200, 0x0400, 0x4000
FSW_ARITH = 0xFFFF & ~(C0 | C2 | C3)     # C0/C2/C3 undefined after arithmetic, C1 = round-up
FSW_FULL = 0xFFFF
FCW_VARIANTS = [0x037F, 0x037F, 0x037F, 0x027F, 0x007F, 0x077F, 0x0B7F, 0x0F7F]

F80_SPECIAL = [f80_raw(0, 0x7FFE, 0xFFFFFFFFFFFFFFFF), f80_raw(1, 0x0001, 0x8000000000000000),
               f80_raw(0, 0x0000, 0x0000000000000001), f80_raw(0, 0x7FFF, 0xC000000000001234),
               f80_raw(0, 0x3FFF, 0xC90FDAA22168C235), f80_raw(1, 0x403E, 0x8000000000000000),
               f80_raw(0, 0x403D, 0xFFFFFFFFFFFFFFFF)]


def xval(rng):
    r = rng.random()
    if r < 0.3:
        b = rng.choice(F64_SPECIAL)
        return struct.unpack("<d", struct.pack("<Q", b))[0]
    if r < 0.4:
        return rng.choice(F80_SPECIAL)
    if r < 0.6:
        return float(rng.randrange(-100000, 100000))
    return rng.uniform(-1e6, 1e6) * (10 ** rng.randrange(-30, 30))


def xmem(st, rng, w):
    """Memory operand holding a float/int of width w (32/64/80 float; i16/i32/i64)."""
    if w in (32, 64):
        v = xval(rng)
        if isinstance(v, bytes):
            v = 1.0
        data = struct.pack("<f" if w == 32 else "<d", v) if abs(v) < 3e38 or w == 64 else struct.pack("<I", rng.getrandbits(32))
        if w == 32 and rng.random() < 0.2:
            data = struct.pack("<I", rng.choice([0x7F800000, 0x7FC00000, 0x00000001, 0xFF800001, 0x80000000]))
        return st.mem_operand(w, data=data, align=w // 8)
    if w == 80:
        v = xval(rng)
        return st.mem_operand(80, data=v if isinstance(v, bytes) else f80_from_float(v), align=16)
    iw = {"i16": 16, "i32": 32, "i64": 64}[w]
    v = rng.choice([0, 1, -1, (1 << (iw - 1)) - 1, -(1 << (iw - 1)), rng.randrange(-(1 << (iw - 1)), 1 << (iw - 1))])
    return st.mem_operand(iw, value=v & mask(iw), align=iw // 8)


def X(C, name, body, n=4, depth=(0, 3), fsw_mask=FSW_ARITH, fm=ALLF, fcw=True, notes="", setup=None):
    for _ in range(n):
        tid, rng, st = C.new("x87", name)
        d = rng.randrange(depth[0], depth[1] + 1)
        x87_push_values(st, [xval(rng) for _ in range(d)])
        if fcw and rng.random() < 0.4:
            st.fcw = rng.choice(FCW_VARIANTS[3:])
        if setup:
            setup(st, rng)
        asm = body(st, rng) if callable(body) else body
        C.add(tid, "x87", st, asm, fm, fsw_mask=fsw_mask, notes=notes, tflags=TF_USES_X87)


def gen_x87(C):
    for w in (32, 64, 80):
        X(C, "fld.m%d" % w, lambda st, rng, w=w: "fld %s" % xmem(st, rng, w), n=6)
    for w in ("i16", "i32", "i64"):
        X(C, "fild.%s" % w, lambda st, rng, w=w: "fild %s" % xmem(st, rng, w), n=5)
    for w in (32, 64, 80):
        X(C, "fstp.m%d" % w, lambda st, rng, w=w: "fstp %s [r15+64]" % PTR[w], n=7, depth=(1, 3))
    X(C, "fst.m64", "fst qword ptr [r15+64]", n=4, depth=(1, 3))
    for w in (16, 32, 64):
        X(C, "fistp.i%d" % w, "fistp %s [r15+64]" % PTR[w], n=7, depth=(1, 3),
          notes="out of range / NaN -> integer indefinite, IE set")
        X(C, "fisttp.i%d" % w, "fisttp %s [r15+64]" % PTR[w], n=4, depth=(1, 3))
    X(C, "fist.i32", "fist dword ptr [r15+64]", n=3, depth=(1, 3))
    for op in ["fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"]:
        X(C, op + ".st0_sti", "%s st(0), st(1)" % op, n=5, depth=(2, 4))
        X(C, op + ".sti_st0", "%s st(2), st(0)" % op, n=3, depth=(3, 4))
        X(C, op + "p", "%sp st(1), st(0)" % op, n=3, depth=(2, 4))
        X(C, op + ".m32", lambda st, rng, op=op: "%s %s" % (op, xmem(st, rng, 32)), n=3, depth=(1, 3))
        X(C, op + ".m64", lambda st, rng, op=op: "%s %s" % (op, xmem(st, rng, 64)), n=3, depth=(1, 3))
        X(C, "fi" + op[1:] + ".i32", lambda st, rng, op=op: "fi%s %s" % (op[1:], xmem(st, rng, "i32")), n=2, depth=(1, 3))
        X(C, "fi" + op[1:] + ".i16", lambda st, rng, op=op: "fi%s %s" % (op[1:], xmem(st, rng, "i16")), n=1, depth=(1, 3))
    for op in ["fsqrt", "fabs", "fchs", "frndint", "fxtract", "ftst", "fxam"]:
        fsm = FSW_FULL if op in ("ftst", "fxam") else FSW_ARITH
        X(C, op, op, n=7, depth=(1, 3), fsw_mask=fsm)
    X(C, "fscale", "fscale", n=6, depth=(2, 3),
      setup=lambda st, rng: x87_push_values(st, [xval(rng), float(rng.choice([0, 1, -3, 10, 100, -1070, 20000, 2.7]))]))
    for op in ["fprem", "fprem1"]:
        X(C, op, op, n=6, depth=(2, 3), fsw_mask=FSW_FULL,
          notes="C2=1 when reduction incomplete; C0/C3/C1 = quotient bits q2,q0,q1")
    for op in ["fcom", "fcomp", "fucom", "fucomp"]:
        X(C, op, ["%s st(1)" % op, "fnstsw ax"], n=5, depth=(2, 3), fsw_mask=FSW_FULL)
    for op in ["fcompp", "fucompp"]:
        X(C, op, [op, "fnstsw ax"], n=4, depth=(2, 3), fsw_mask=FSW_FULL)
    X(C, "fcom.m64", lambda st, rng: ["fcom %s" % xmem(st, rng, 64), "fnstsw ax"], n=4, depth=(1, 2), fsw_mask=FSW_FULL)
    X(C, "ficom.i32", lambda st, rng: ["ficom %s" % xmem(st, rng, "i32"), "fnstsw ax"], n=3, depth=(1, 2), fsw_mask=FSW_FULL)
    for op in ["fcomi", "fucomi", "fcomip", "fucomip"]:
        X(C, op, "%s st(0), st(1)" % op, n=6, depth=(2, 3), fm=ZF | PF | CF | DF,
          notes="ZF/PF/CF defined; OF/SF/AF treated as undefined (vendor docs differ)")

    def eq_pair(st, rng):
        v = xval(rng)
        x87_push_values(st, [v, v])
    X(C, "fucomi.equal", "fucomi st(0), st(1)", n=2, depth=(0, 0), setup=eq_pair, fm=ZF | PF | CF | DF)
    for cc in ["b", "e", "be", "u", "nb", "ne", "nbe", "nu"]:
        X(C, "fcmov" + cc, "fcmov%s st(0), st(1)" % cc, n=4, depth=(2, 3),
          setup=lambda st, rng: st.set_flags(st.rand_status()))
    X(C, "fxch", "fxch st(2)", n=3, depth=(3, 4), fsw_mask=FSW_ARITH)
    X(C, "fld.sti", "fld st(1)", n=3, depth=(2, 3))
    X(C, "fst.sti", "fst st(2)", n=2, depth=(3, 3))
    X(C, "fstp.sti", "fstp st(1)", n=2, depth=(2, 3))
    X(C, "ffree", "ffree st(1)", n=2, depth=(2, 3))
    X(C, "fincstp", "fincstp", n=2, depth=(1, 3))
    X(C, "fdecstp", "fdecstp", n=2, depth=(1, 3))
    for op in ["fld1", "fldz", "fldpi", "fldl2e", "fldln2", "fldl2t", "fldlg2"]:
        X(C, op, op, n=5, depth=(0, 2), notes="constant rounded per FCW.RC (pi, log constants)")
    X(C, "fnstcw", "fnstcw word ptr [r15+64]", n=2, fsw_mask=FSW_FULL)
    X(C, "fldcw", lambda st, rng: ["mov word ptr [r15+64], %d" % rng.choice(FCW_VARIANTS), "fldcw word ptr [r15+64]"], n=3, fsw_mask=FSW_FULL)
    X(C, "fninit", "fninit", n=2, depth=(1, 3), fsw_mask=FSW_FULL)
    X(C, "fnclex", "fnclex", n=2, depth=(1, 3), fsw_mask=FSW_FULL,
      setup=lambda st, rng: setattr(st, "fsw", st.fsw | 0x3F))
    X(C, "fnstsw", "fnstsw ax", n=2, depth=(1, 3), fsw_mask=FSW_FULL)
    # precision control applied to arithmetic
    for pc in (0x007F, 0x027F):
        for op in ["fadd", "fdiv", "fmul"]:
            X(C, "%s.pc%d" % (op, 24 if pc == 0x7F else 53), "%s st(0), st(1)" % op, n=3, depth=(2, 3), fcw=False,
              setup=lambda st, rng, pc=pc: setattr(st, "fcw", pc))
        X(C, "fsqrt.pc%d" % (24 if pc == 0x7F else 53), "fsqrt", n=3, depth=(1, 2), fcw=False,
          setup=lambda st, rng, pc=pc: setattr(st, "fcw", pc))
    # stack faults (masked IE): overflow on push to full stack, underflow on empty operand
    X(C, "stack_overflow", "fld1", n=2, depth=(8, 8), fsw_mask=FSW_ARITH,
      notes="IE+SF, C1=1, ST0 = real indefinite")
    X(C, "stack_underflow", "fadd st(0), st(1)", n=2, depth=(0, 1), fsw_mask=FSW_ARITH,
      notes="IE+SF, C1=0")
    # small sequence: int -> x87 -> int round trip with rounding modes
    X(C, "seq_fild_fdiv_fistp", lambda st, rng: ["fild %s" % xmem(st, rng, "i32"), "fild %s" % xmem(st, rng, "i32"),
                                                  "fdivp st(1), st(0)", "fistp dword ptr [r15+128]"], n=6, depth=(0, 2))


def gen_atomic(C):
    cat = "atomic"
    for op in ["add", "sub", "and", "or", "xor", "adc", "sbb"]:
        fm = (ALLF & ~AF) if op in ("and", "or", "xor") else ALLF
        for w in (8, 16, 32, 64):
            for form in ("mr", "mi"):
                tid, rng, st = C.new(cat, "lock_%s.%s%d" % (op, form, w))
                b = rng.choice(OPERAND_IDX)
                st.set_gpr(b, st.rand_w(w), w)
                m = st.mem_operand(w, st.rand_w(w), align=w // 8)
                src = regname(b, w) if form == "mr" else str(rng.choice([1, -1, 0x7F, -128]))
                C.add(tid, cat, st, "lock %s %s, %s" % (op, m, src), fm)
    for op in ["inc", "dec", "neg", "not"]:
        for w in (8, 16, 32, 64):
            for _ in range(2):
                tid, rng, st = C.new(cat, "lock_%s.%d" % (op, w))
                C.add(tid, cat, st, "lock %s %s" % (op, st.mem_operand(w, st.rand_w(w), align=w // 8)))
    for w in (8, 16, 32, 64):
        for _ in range(3):
            tid, rng, st = C.new(cat, "xchg.m%d" % w)
            b = rng.choice(OPERAND_IDX)
            C.add(tid, cat, st, "xchg %s, %s" % (st.mem_operand(w, align=w // 8), regname(b, w)),
                  notes="xchg with memory is implicitly locked (full barrier)")
            tid, rng, st = C.new(cat, "lock_xadd.%d" % w)
            b = rng.choice(OPERAND_IDX)
            st.set_gpr(b, st.rand_w(w), w)
            C.add(tid, cat, st, "lock xadd %s, %s" % (st.mem_operand(w, st.rand_w(w), align=w // 8), regname(b, w)))
        for k in range(4):
            tid, rng, st = C.new(cat, "lock_cmpxchg.%d" % w)
            b = rng.choice([i for i in OPERAND_IDX if i != 0])
            cur = st.rand_w(w)
            m = st.mem_operand(w, cur, align=w // 8)
            st.set_gpr(0, cur if k % 2 == 0 else (cur ^ (1 << rng.randrange(w))), w)
            C.add(tid, cat, st, "lock cmpxchg %s, %s" % (m, regname(b, w)),
                  notes="success" if k % 2 == 0 else "failure: accumulator <- memory (32-bit: zero-extends rax)")
    for k in range(6):
        tid, rng, st = C.new(cat, "lock_cmpxchg8b")
        cur = rng.getrandbits(64)
        m = st.mem_operand(64, cur, align=8)
        exp = cur if k % 2 == 0 else cur ^ (1 << rng.randrange(64))
        st.set_gpr(0, exp & 0xFFFFFFFF, 32)
        st.set_gpr(2, exp >> 32, 32)
        C.add(tid, cat, st, "lock cmpxchg8b %s" % m, notes="failure loads EDX:EAX, zero-extending RAX/RDX")
    for k in range(8):
        tid, rng, st = C.new(cat, "lock_cmpxchg16b")
        cur = rng.getrandbits(128)
        m = st.mem_operand(128, data=cur.to_bytes(16, "little"), align=16)
        exp = cur if k % 2 == 0 else cur ^ (1 << rng.randrange(128))
        st.gpr[0], st.gpr[2] = exp & mask(64), exp >> 64
        C.add(tid, cat, st, "lock cmpxchg16b %s" % m.replace("xmmword ptr", "xmmword ptr"))
    for k in range(2):
        tid, rng, st = C.new(cat, "cmpxchg16b.misaligned")
        C.add(tid, cat, st, "lock cmpxchg16b xmmword ptr [r15+8]", expect="GP",
              notes="cmpxchg16b requires 16-byte alignment -> #GP")
    for op in ["bts", "btr", "btc"]:
        for w in (16, 32, 64):
            for form in ("mr", "mi"):
                tid, rng, st = C.new(cat, "lock_%s.%s%d" % (op, form, w))
                b = rng.choice(OPERAND_IDX)
                st.set_gpr(b, rng.randrange(0, 4 * w), w)
                m = st.mem_operand(w, st.rand_w(w), align=w // 8, disp=rng.randrange(8, 48) * 8)
                src = regname(b, w) if form == "mr" else str(rng.randrange(w))
                C.add(tid, cat, st, "lock %s %s, %s" % (op, m, src), CF | DF)
    for fence in ["mfence", "lfence", "sfence"]:
        tid, rng, st = C.new(cat, fence)
        C.add(tid, cat, st, ["mov qword ptr [r15], rax", fence, "mov rbx, qword ptr [r15]"])


def gen_all(C):
    gen_x87(C)
    gen_atomic(C)
