"""Integer categories: alu, shift, muldiv, bitops, cmov/setcc/jcc, misc, string, bmi."""
from core import (ALLF, CF, PF, AF, ZF, SF, OF, DF, STATUS, OPERAND_IDX, PTR, H8, ARENA_BASE,
                  DATA_OFF, regname, mask, edge_values)

CONDS = ["o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"]


def imm_for(st, w):
    rng = st.rng
    if w == 8:
        return rng.choice([0, 1, -1, 127, -128, 0x55, rng.randrange(-128, 256)])
    if w == 16:
        return rng.choice([0, 1, -1, 0x7FFF, -0x8000, 0x7F, -0x80, rng.randrange(-0x8000, 0x10000)])
    return rng.choice([0, 1, -1, 0x7FFFFFFF, -0x80000000, 0x7F, -0x80, 0xFF,
                       rng.randrange(-0x80000000, 0x80000000)])


def pick(st, n):
    return st.rng.sample(OPERAND_IDX, n)


# ============================================================ ALU
def gen_alu(C):
    ops = ["add", "adc", "sub", "sbb", "and", "or", "xor", "cmp", "test"]
    for op in ops:
        logic = op in ("and", "or", "xor", "test")
        fm = (ALLF & ~AF) if logic else ALLF          # logic: AF undefined, CF/OF cleared
        for w in (8, 16, 32, 64):
            for form in ("rr", "ri", "rm", "mr", "mi"):
                if op == "test" and form == "rm":
                    continue
                for _ in range(5 if form in ("rr", "ri") else 3):
                    tid, rng, st = C.new("alu", "%s.%s%d" % (op, form, w))
                    a, b = pick(st, 2)
                    st.set_gpr(a, st.rand_w(w), w)
                    st.set_gpr(b, st.rand_w(w), w)
                    ra, rb = regname(a, w), regname(b, w)
                    if form == "rr":
                        asm = "%s %s, %s" % (op, ra, rb)
                    elif form == "ri":
                        asm = "%s %s, %d" % (op, ra, imm_for(st, w))
                    elif form == "rm":
                        asm = "%s %s, %s" % (op, ra, st.mem_operand(w, st.rand_w(w)))
                    elif form == "mr":
                        asm = "%s %s, %s" % (op, st.mem_operand(w, st.rand_w(w)), rb)
                    else:
                        asm = "%s %s, %d" % (op, st.mem_operand(w, st.rand_w(w)), imm_for(st, w))
                    C.add(tid, "alu", st, asm, fm)
            # same-register idioms (xor eax,eax / sub r,r / cmp r,r)
            tid, rng, st = C.new("alu", "%s.same%d" % (op, w))
            a = pick(st, 1)[0]
            C.add(tid, "alu", st, "%s %s, %s" % (op, regname(a, w), regname(a, w)), fm)
        # legacy high-byte registers
        for pair in [("ah", "bl"), ("bh", "ah"), ("ch", "dh"), ("dl", "ah"), ("ah", "ah")]:
            tid, rng, st = C.new("alu", "%s.h8" % op)
            for r in H8:
                st.set_h8(r, st.rand_w(8))
            C.add(tid, "alu", st, "%s %s, %s" % (op, pair[0], pair[1]), fm)
    # unary
    for op in ["neg", "not", "inc", "dec"]:
        for w in (8, 16, 32, 64):
            for k in range(6):
                tid, rng, st = C.new("alu", "%s.%s%d" % (op, "m" if k >= 4 else "r", w))
                a = pick(st, 1)[0]
                st.set_gpr(a, st.rand_w(w), w)
                tgt = st.mem_operand(w, st.rand_w(w)) if k >= 4 else regname(a, w)
                C.add(tid, "alu", st, "%s %s" % (op, tgt), ALLF)
        tid, rng, st = C.new("alu", "%s.h8" % op)
        st.set_h8("ah", st.rand_w(8))
        C.add(tid, "alu", st, "%s ah" % op, ALLF)


# ============================================================ shifts / rotates
def shift_mask(op, w, count):
    cm = 0x3F if w == 64 else 0x1F
    c = count & cm
    if c == 0:
        return ALLF                                   # no flags affected
    if op in ("rol", "ror", "rcl", "rcr"):
        m = ALLF                                      # only CF/OF written, others preserved
        if c != 1:
            m &= ~OF
        return m
    m = ALLF & ~AF                                    # SHL/SHR/SAR/SHLD/SHRD: AF undefined
    if c != 1:
        m &= ~OF
    if w in (8, 16) and c >= w and op in ("shl", "sal", "shr", "sar"):
        m &= ~CF                                      # SDM: CF undefined when count >= size
    return m


def gen_shift(C):
    counts_all = [0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 0xFF]
    for op in ["shl", "shr", "sar", "rol", "ror", "rcl", "rcr"]:
        for w in (8, 16, 32, 64):
            cm = 0x3F if w == 64 else 0x1F
            # imm8 forms (count 1 uses the D0/D1 short encoding)
            for cnt in counts_all:
                tid, rng, st = C.new("shift", "%s.ri%d" % (op, w))
                a = pick(st, 1)[0]
                st.set_gpr(a, st.rand_w(w), w)
                C.add(tid, "shift", st, "%s %s, %d" % (op, regname(a, w), cnt), shift_mask(op, w, cnt))
            # CL forms: random upper bits in rcx must be ignored
            for cnt in counts_all + [st_rand for st_rand in (5, 40)]:
                tid, rng, st = C.new("shift", "%s.rcl%d" % (op, w))
                a = rng.choice([i for i in OPERAND_IDX if i != 1])
                st.set_gpr(a, st.rand_w(w), w)
                st.set_gpr(1, cnt & 0xFF, 8)
                C.add(tid, "shift", st, "%s %s, cl" % (op, regname(a, w)), shift_mask(op, w, cnt))
            # memory forms
            for cnt in (1, 3, w - 1, cm):
                tid, rng, st = C.new("shift", "%s.m%d" % (op, w))
                m = st.mem_operand(w, st.rand_w(w))
                C.add(tid, "shift", st, "%s %s, %d" % (op, m, cnt), shift_mask(op, w, cnt))
            # rcl/rcr with explicit CF in/out
            if op in ("rcl", "rcr"):
                for cf in (0, 1):
                    tid, rng, st = C.new("shift", "%s.cf%d.%d" % (op, cf, w))
                    a = pick(st, 1)[0]
                    st.set_gpr(a, st.rand_w(w), w)
                    st.set_flags((st.rflags & STATUS & ~CF) | cf)
                    cnt = rng.choice([1, 2, w // 2, w - 1])
                    C.add(tid, "shift", st, "%s %s, %d" % (op, regname(a, w), cnt), shift_mask(op, w, cnt))
    # double-precision shifts. 16-bit counts > 16 give undefined results -> only 0..15.
    for op in ["shld", "shrd"]:
        for w in (16, 32, 64):
            cnts = [0, 1, 2, 7, 8, 15] + ([16, 31, 32 + 3] if w >= 32 else []) + ([33, 63, 64] if w == 64 else [])
            for cnt in cnts:
                for form in ("ri", "rcl"):
                    tid, rng, st = C.new("shift", "%s.%s%d" % (op, form, w))
                    a, b = rng.sample([i for i in OPERAND_IDX if i != 1], 2)
                    st.set_gpr(a, st.rand_w(w), w)
                    st.set_gpr(b, st.rand_w(w), w)
                    if form == "ri":
                        asm = "%s %s, %s, %d" % (op, regname(a, w), regname(b, w), cnt)
                    else:
                        st.set_gpr(1, cnt, 8)
                        asm = "%s %s, %s, cl" % (op, regname(a, w), regname(b, w))
                    C.add(tid, "shift", st, asm, shift_mask(op, w, cnt))
            for cnt in (1, 5):
                tid, rng, st = C.new("shift", "%s.m%d" % (op, w))
                b = pick(st, 1)[0]
                m = st.mem_operand(w, st.rand_w(w))
                C.add(tid, "shift", st, "%s %s, %s, %d" % (op, m, regname(b, w), cnt), shift_mask(op, w, cnt))


# ============================================================ mul / div
def split(v, w):
    return v & mask(w), (v >> w) & mask(w)


def set_acc(st, w, lo, hi):
    """Set the implicit accumulator pair: AX for 8-bit, DX:AX / EDX:EAX / RDX:RAX."""
    if w == 8:
        st.set_gpr(0, (hi << 8) | lo, 16)
    else:
        st.set_gpr(0, lo, w)
        st.set_gpr(2, hi, w)


def gen_muldiv(C):
    MULM = CF | OF | DF          # MUL/IMUL: SF ZF AF PF undefined
    for op in ["mul", "imul"]:
        for w in (8, 16, 32, 64):
            for k in range(14):
                tid, rng, st = C.new("muldiv", "%s1.%s%d" % (op, "m" if k >= 11 else "r", w))
                st.set_gpr(0, st.rand_w(w), w)
                if k >= 11:
                    src = st.mem_operand(w, st.rand_w(w))
                else:
                    b = rng.choice([i for i in OPERAND_IDX if i not in (0, 2)])
                    st.set_gpr(b, st.rand_w(w), w)
                    src = regname(b, w)
                C.add(tid, "muldiv", st, "%s %s" % (op, src), MULM)
    for w in (16, 32, 64):
        for k in range(12):
            tid, rng, st = C.new("muldiv", "imul2.%s%d" % ("m" if k >= 9 else "r", w))
            a, b = pick(st, 2)
            st.set_gpr(a, st.rand_w(w), w)
            st.set_gpr(b, st.rand_w(w), w)
            src = st.mem_operand(w, st.rand_w(w)) if k >= 9 else regname(b, w)
            C.add(tid, "muldiv", st, "imul %s, %s" % (regname(a, w), src), MULM)
        for k in range(12):
            tid, rng, st = C.new("muldiv", "imul3.%d" % w)
            a, b = pick(st, 2)
            st.set_gpr(b, st.rand_w(w), w)
            imm = imm_for(st, w) if k % 2 else rng.choice([-128, 127, -1, 3, 0x40])
            src = st.mem_operand(w, st.rand_w(w)) if k >= 10 else regname(b, w)
            C.add(tid, "muldiv", st, "imul %s, %s, %d" % (regname(a, w), src, imm), MULM)
    # DIV (unsigned)
    for w in (8, 16, 32, 64):
        for k in range(16):
            tid, rng, st = C.new("muldiv", "div.%d" % w)
            d = 0
            while d == 0:
                d = st.rand_w(w)
            hi = rng.randrange(0, d)
            lo = st.rand_w(w)
            set_acc(st, w, lo, hi)
            if k >= 13:
                src = st.mem_operand(w, d)
            else:
                b = rng.choice([i for i in OPERAND_IDX if i not in (0, 2)])
                st.set_gpr(b, d, w)
                src = regname(b, w)
            C.add(tid, "muldiv", st, "div %s" % src, DF)   # all status flags undefined
        for kind in ("zero", "zero_m", "ovf", "ovf_max"):
            tid, rng, st = C.new("muldiv", "div.de.%d" % w)
            d = 0 if kind.startswith("zero") else (st.rand_w(w) or 1)
            hi = (rng.randrange(d, mask(w) + 1) if d else st.rand_w(w)) if kind != "ovf_max" else mask(w)
            if kind == "ovf_max":
                d = mask(w)
            set_acc(st, w, st.rand_w(w), hi)
            if kind == "zero_m":
                src = st.mem_operand(w, 0)
            else:
                b = rng.choice([i for i in OPERAND_IDX if i not in (0, 2)])
                st.set_gpr(b, d, w)
                src = regname(b, w)
            C.add(tid, "muldiv", st, "div %s" % src, ALLF, expect="DE",
                  notes="#DE: state must equal the initial state, fault_off=0")
    # IDIV (signed)
    for w in (8, 16, 32, 64):
        smin, smax = -(1 << (w - 1)), (1 << (w - 1)) - 1
        for k in range(16):
            tid, rng, st = C.new("muldiv", "idiv.%d" % w)
            while True:
                d = st.rand_w(w)
                d = d - (1 << w) if d >> (w - 1) else d
                if d == 0:
                    continue
                q = rng.choice([0, 1, -1, smax, smin, rng.randrange(smin, smax + 1)])
                r = rng.randrange(0, abs(d))
                prod = q * d
                sign = -1 if (prod < 0 or (prod == 0 and rng.random() < 0.5)) else 1
                dividend = prod + sign * r
                if not (-(1 << (2 * w - 1)) <= dividend < (1 << (2 * w - 1))):
                    continue
                qq = abs(dividend) // abs(d) * (1 if (dividend >= 0) == (d > 0) else -1)
                if smin <= qq <= smax:
                    break
            lo, hi = split(dividend & mask(2 * w), w)
            set_acc(st, w, lo, hi)
            if k >= 13:
                src = st.mem_operand(w, d & mask(w))
            else:
                b = rng.choice([i for i in OPERAND_IDX if i not in (0, 2)])
                st.set_gpr(b, d & mask(w), w)
                src = regname(b, w)
            C.add(tid, "muldiv", st, "idiv %s" % src, DF)
        for kind in ("zero", "min_by_m1", "ovf_pos", "ovf_neg"):
            tid, rng, st = C.new("muldiv", "idiv.de.%d" % w)
            if kind == "zero":
                d, dividend = 0, rng.randrange(-(1 << (2 * w - 1)), 1 << (2 * w - 1))
            elif kind == "min_by_m1":
                d, dividend = -1, smin
            elif kind == "ovf_pos":
                d, dividend = 1, smax + 1
            else:
                d, dividend = 2, 2 * smin - 2
            lo, hi = split(dividend & mask(2 * w), w)
            set_acc(st, w, lo, hi)
            b = rng.choice([i for i in OPERAND_IDX if i not in (0, 2)])
            st.set_gpr(b, d & mask(w), w)
            C.add(tid, "muldiv", st, "idiv %s" % regname(b, w), ALLF, expect="DE",
                  notes="#DE (%s): precise, state unchanged" % kind)


# ============================================================ bit ops
def gen_bitops(C):
    BTM = CF | DF        # BT*: CF defined; OF SF AF PF undefined (Intel: ZF unaffected; AMD: ZF undefined)
    for op in ["bt", "bts", "btr", "btc"]:
        for w in (16, 32, 64):
            for k in range(6):
                tid, rng, st = C.new("bitops", "%s.rr%d" % (op, w))
                a, b = pick(st, 2)
                st.set_gpr(a, st.rand_w(w), w)
                st.set_gpr(b, rng.choice([0, 1, w - 1, w, w + 3, 2 * w + 1, rng.getrandbits(16)]), w)
                C.add(tid, "bitops", st, "%s %s, %s" % (op, regname(a, w), regname(b, w)), BTM)
            for k in range(5):
                tid, rng, st = C.new("bitops", "%s.ri%d" % (op, w))
                a = pick(st, 1)[0]
                st.set_gpr(a, st.rand_w(w), w)
                C.add(tid, "bitops", st, "%s %s, %d" % (op, regname(a, w), rng.choice([0, 1, w - 1, w, 255, rng.randrange(256)])), BTM)
            # bit-string addressing: register bit offset is signed and may reach outside the operand
            for k in range(6):
                tid, rng, st = C.new("bitops", "%s.mr%d" % (op, w))
                b = pick(st, 1)[0]
                off = rng.choice([0, 5, w, w + 7, 3 * w - 1, -1, -w - 3, rng.randrange(-1500, 1500)])
                st.set_gpr(b, off & mask(w), w)
                st.patch(DATA_OFF - 0x200, st.rand_vec("int", 0x400))
                C.add(tid, "bitops", st, "%s %s [r15], %s" % (op, PTR[w], regname(b, w)), BTM,
                      notes="bit-string: EA = r15 + (sext(offset) >> log2(w)) * (w/8)")
            for k in range(3):
                tid, rng, st = C.new("bitops", "%s.mi%d" % (op, w))
                m = st.mem_operand(w, st.rand_w(w))
                C.add(tid, "bitops", st, "%s %s, %d" % (op, m, rng.choice([0, w - 1, w + 1, 200])), BTM)
    for op in ["bsf", "bsr"]:
        for w in (16, 32, 64):
            for k in range(9):
                tid, rng, st = C.new("bitops", "%s.%d" % (op, w))
                a, b = pick(st, 2)
                v = 0 if k < 2 else st.rand_w(w)
                st.set_gpr(b, v, w)
                undef = [regname(a, 64)] if (v == 0 and w == 32) else []
                src = st.mem_operand(w, v) if k in (1, 8) else regname(b, w)
                C.add(tid, "bitops", st, "%s %s, %s" % (op, regname(a, w), src), ZF | DF, undef=undef,
                      notes="zero source: AMD APM defines dest unchanged; 32-bit form treated as undefined (upper-half zeroing differs by vendor)" if v == 0 else "")
    for op in ["lzcnt", "tzcnt", "popcnt"]:
        fm = ALLF if op == "popcnt" else (CF | ZF | DF)
        for w in (16, 32, 64):
            for k in range(10):
                tid, rng, st = C.new("bitops", "%s.%d" % (op, w))
                a, b = pick(st, 2)
                v = rng.choice([0, mask(w), 1 << (w - 1), 1]) if k < 3 else st.rand_w(w)
                st.set_gpr(b, v, w)
                src = st.mem_operand(w, v) if k == 9 else regname(b, w)
                C.add(tid, "bitops", st, "%s %s, %s" % (op, regname(a, w), src), fm)
    for w in (32, 64):
        for k in range(4):
            tid, rng, st = C.new("bitops", "bswap.%d" % w)
            C.add(tid, "bitops", st, "bswap %s" % regname(pick(st, 1)[0], w))
    for w in (16, 32, 64):
        for k in range(3):
            tid, rng, st = C.new("bitops", "movbe.load%d" % w)
            m = st.mem_operand(w)
            C.add(tid, "bitops", st, "movbe %s, %s" % (regname(pick(st, 1)[0], w), m))
            tid, rng, st = C.new("bitops", "movbe.store%d" % w)
            m = st.mem_operand(w)
            C.add(tid, "bitops", st, "movbe %s, %s" % (m, regname(pick(st, 1)[0], w)))


# ============================================================ cmov / setcc / jcc
def gen_cond(C):
    for cc in CONDS:
        for w in (16, 32, 64):
            for k in range(4):
                tid, rng, st = C.new("cond", "cmov%s.%s%d" % (cc, "m" if k == 3 else "r", w))
                a, b = pick(st, 2)
                st.set_flags(st.rand_status())
                src = st.mem_operand(w) if k == 3 else regname(b, w)
                C.add(tid, "cond", st, "cmov%s %s, %s" % (cc, regname(a, w), src),
                      notes="32-bit cmov zero-extends the destination even when the condition is false")
        for k in range(6):
            tid, rng, st = C.new("cond", "set%s.%s" % (cc, "m" if k >= 4 else "r"))
            st.set_flags(st.rand_status())
            tgt = st.mem_operand(8) if k >= 4 else rng.choice(["al", "bh", "sil", "r9b", "ah", "dl"])
            C.add(tid, "cond", st, "set%s %s" % (cc, tgt))
        for k in range(4):
            tid, rng, st = C.new("cond", "j%s" % cc)
            st.set_flags(st.rand_status())
            C.add(tid, "cond", st, ["j%s 1f" % cc, "mov eax, 0x1111", "1:", "mov ecx, 0x2222"])
    # jrcxz / loop family
    for k in range(4):
        for ins in ("jrcxz", "jecxz", "loop", "loope", "loopne"):
            tid, rng, st = C.new("cond", ins)
            st.set_gpr(1, rng.choice([0, 1, 2, 0x100000000, 0xFFFFFFFF00000000]))
            st.set_flags(st.rand_status())
            C.add(tid, "cond", st, ["%s 1f" % ins, "mov eax, 0x1111", "1:", "nop"])
    for k in range(3):
        tid, rng, st = C.new("cond", "loop_count")
        st.set_gpr(1, rng.choice([1, 5, 17]))
        C.add(tid, "cond", st, ["xor edx, edx", "1:", "add edx, ecx", "loop 1b"])


# ============================================================ misc integer
def gen_misc(C):
    def one(name, asm, fm=ALLF, setup=None, n=4, undef=()):
        for _ in range(n):
            tid, rng, st = C.new("misc", name)
            a = asm(st) if callable(asm) else asm
            if setup:
                setup(st)
            C.add(tid, "misc", st, a, fm, undef=undef)

    R = lambda st, w: regname(pick(st, 1)[0], w)  # noqa: E731
    for dw, sw in [(16, 8), (32, 8), (64, 8), (32, 16), (64, 16)]:
        one("movzx.r%d_%d" % (dw, sw), lambda st, dw=dw, sw=sw: "movzx %s, %s" % (R(st, dw), R(st, sw)))
        one("movsx.r%d_%d" % (dw, sw), lambda st, dw=dw, sw=sw: "movsx %s, %s" % (R(st, dw), R(st, sw)))
        one("movzx.m%d_%d" % (dw, sw), lambda st, dw=dw, sw=sw: "movzx %s, %s" % (R(st, dw), st.mem_operand(sw)), n=2)
        one("movsx.m%d_%d" % (dw, sw), lambda st, dw=dw, sw=sw: "movsx %s, %s" % (R(st, dw), st.mem_operand(sw)), n=2)
    one("movzx.h8", lambda st: "movzx esi, ah")
    one("movsxd", lambda st: "movsxd %s, %s" % (R(st, 64), R(st, 32)))
    one("movsxd.m", lambda st: "movsxd %s, %s" % (R(st, 64), st.mem_operand(32)), n=2)
    for w in (8, 16, 32, 64):
        one("mov.rr%d" % w, lambda st, w=w: "mov %s, %s" % (R(st, w), R(st, w)),
            n=3)
        one("mov.ri%d" % w, lambda st, w=w: "mov %s, %d" % (R(st, w), imm_for(st, w) if w < 64 else st.rng.getrandbits(64)), n=3)
        one("mov.load%d" % w, lambda st, w=w: "mov %s, %s" % (R(st, w), st.mem_operand(w)), n=2)
        one("mov.store%d" % w, lambda st, w=w: "mov %s, %s" % (st.mem_operand(w), R(st, w)), n=2)
    one("mov.self32", lambda st: "mov %s, %s" % ((lambda r: (r, r))(R(st, 32))), n=3)
    one("mov.h8", lambda st: "mov ah, bh")
    # LEA, including 32-bit address size and 16-bit operand size
    for k in range(10):
        tid, rng, st = C.new("misc", "lea")
        a, b, c = pick(st, 3)
        sc = rng.choice([1, 2, 4, 8])
        disp = rng.choice([0, 8, -8, 0x7FFFFFFF, -0x80000000, rng.randrange(-5000, 5000)])
        form = k % 5
        if form == 0:
            asm = "lea %s, [%s+%s*%d%+d]" % (regname(a, 64), regname(b, 64), regname(c, 64), sc, disp)
        elif form == 1:
            asm = "lea %s, [%s+%s*%d%+d]" % (regname(a, 32), regname(b, 32), regname(c, 32), sc, disp)
        elif form == 2:
            asm = "lea %s, [%s+%s*%d%+d]" % (regname(a, 32), regname(b, 64), regname(c, 64), sc, disp)
        elif form == 3:
            asm = "lea %s, [%s+%s*%d%+d]" % (regname(a, 16), regname(b, 64), regname(c, 64), sc, disp)
        else:
            asm = "lea %s, [%s*%d%+d]" % (regname(a, 64), regname(c, 64), sc, disp)
        C.add(tid, "misc", st, asm)
    for w in (8, 16, 32, 64):
        one("xchg.rr%d" % w, lambda st, w=w: "xchg %s, %s" % tuple(regname(i, w) for i in pick(st, 2)), n=3)
    one("xchg.eax_eax", "xchg eax, ecx", n=2)
    for ins in ("cbw", "cwde", "cdqe", "cwd", "cdq", "cqo"):
        one(ins, ins, setup=lambda st: st.set_gpr(0, st.rand_w(64)), n=4)
    # push/pop/call/ret/enter/leave touch the guest stack in the arena
    one("push.r", lambda st: "push %s" % R(st, 64))
    one("push.r16", lambda st: "push %s" % R(st, 16), n=2)
    one("push.imm", lambda st: "push %d" % imm_for(st, 32))
    one("push.m", lambda st: "push %s" % st.mem_operand(64), n=2)
    one("pop.r", lambda st: ["push %s" % R(st, 64), "pop %s" % R(st, 64)])
    one("pop.m", lambda st: ["push %s" % R(st, 64), "pop %s" % st.mem_operand(64, disp=st.rng.randrange(0, 64) * 8)], n=2)
    one("pushfq", ["pushfq", "pop rax"], setup=lambda st: st.set_flags(st.rand_status(), st.rng.random() < 0.5))
    for k in range(6):
        tid, rng, st = C.new("misc", "popfq")
        v = rng.getrandbits(64) & (STATUS | DF)
        C.add(tid, "misc", st, ["push %d" % v, "popfq"], notes="only status flags and DF are popped")
    one("call_ret", ["call 1f", "jmp 2f", "1:", "mov rax, [rsp]", "ret", "2:"], n=2,
        )
    one("call_pop", ["call 1f", "1:", "pop rbx"], n=2)
    one("ret_imm", ["call 1f", "jmp 2f", "1:", "ret 16", "2:"], n=1)
    one("enter_leave", ["enter 32, 0", "mov qword ptr [rbp-8], rbx", "leave"], n=2)
    for w in (8, 16, 32, 64):
        one("xadd.rr%d" % w, lambda st, w=w: "xadd %s, %s" % tuple(regname(i, w) for i in pick(st, 2)), n=3)
        for k in range(4):
            tid, rng, st = C.new("misc", "cmpxchg.rr%d" % w)
            a, b = rng.sample([i for i in OPERAND_IDX if i != 0], 2)
            if k % 2 == 0:
                st.set_gpr(0, st.gpr[a], w)     # accumulator == dest -> success
            C.add(tid, "misc", st, "cmpxchg %s, %s" % (regname(a, w), regname(b, w)))
    one("lahf", "lahf", setup=lambda st: st.set_flags(st.rand_status()), n=6)
    one("sahf", "sahf", setup=lambda st: st.set_h8("ah", st.rng.getrandbits(8)), n=6)
    for ins in ("stc", "clc", "cmc", "std", "cld"):
        one(ins, [ins] if ins != "std" else ["std", "pushfq", "cld", "pop rax"], n=2)
    for ins in ("adcx", "adox"):
        for w in (32, 64):
            one("%s.%d" % (ins, w), lambda st, ins=ins, w=w: "%s %s, %s" % ((ins,) + tuple(regname(i, w) for i in pick(st, 2))), n=5)
            one("%s.m%d" % (ins, w), lambda st, ins=ins, w=w: "%s %s, %s" % (ins, R(st, w), st.mem_operand(w)), n=2)
    one("adx_chain", ["adcx rax, rbx", "adox rcx, rdx", "adcx rsi, rdi", "adox r8, r9"], n=4)
    one("nop_forms", ["nop", "nop dword ptr [rax+rax*1+0]", "pause", "xchg ax, ax"], n=1)
    one("movnti", lambda st: "movnti %s, %s" % (st.mem_operand(64, align=8), R(st, 64)), n=3)
    one("movnti32", lambda st: "movnti %s, %s" % (st.mem_operand(32, align=4), R(st, 32)), n=2)
    one("fences", ["mfence", "lfence", "sfence"], n=1)
    one("crc32.b", lambda st: "crc32 %s, %s" % (R(st, 32), R(st, 8)), n=5)
    one("crc32.w", lambda st: "crc32 %s, %s" % (R(st, 32), R(st, 16)), n=3)
    one("crc32.d", lambda st: "crc32 %s, %s" % (R(st, 32), R(st, 32)), n=5)
    one("crc32.q", lambda st: "crc32 %s, %s" % (R(st, 64), R(st, 64)), n=5)
    one("crc32.m", lambda st: "crc32 %s, %s" % (R(st, 32), st.mem_operand(32)), n=3)


# ============================================================ string ops
def gen_string(C):
    SRC, DST = 0x3000, 0x5000
    sizes = {"b": 1, "w": 2, "d": 4, "q": 8}
    for sfx, sz in sizes.items():
        for rep in (False, True):
            for k in range(7 if rep else 3):
                df = k >= 5
                cnt = [0, 1, 7, 64, 300, 3, 33][k] if rep else 1
                tid, rng, st = C.new("string", "%smovs%s" % ("rep_" if rep else "", sfx))
                st.patch(SRC - 0x400, st.rand_vec("int", 0xC00))
                base_s = ARENA_BASE + SRC + (0x200 if df else 0) + rng.randrange(0, 8)
                base_d = ARENA_BASE + DST + (0x200 if df else 0) + rng.randrange(0, 8)
                st.gpr[6], st.gpr[7] = base_s, base_d
                st.gpr[1] = cnt if rep else st.gpr[1]
                st.set_flags(st.rand_status(), df)
                C.add(tid, "string", st, ("rep movs%s" if rep else "movs%s") % sfx)
                tid, rng, st = C.new("string", "%sstos%s" % ("rep_" if rep else "", sfx))
                st.gpr[7] = base_d
                st.gpr[1] = cnt if rep else st.gpr[1]
                st.set_flags(st.rand_status(), df)
                C.add(tid, "string", st, ("rep stos%s" if rep else "stos%s") % sfx)
        for k in range(3):
            tid, rng, st = C.new("string", "lods%s" % sfx)
            st.patch(SRC, st.rand_vec("int", 64))
            st.gpr[6] = ARENA_BASE + SRC + 16
            st.set_flags(st.rand_status(), k == 2)
            C.add(tid, "string", st, "lods%s" % sfx)
    # overlapping forward copy: byte-by-byte semantics replicate the head
    for k, delta in enumerate([1, 2, 3, 7, -3, 8]):
        tid, rng, st = C.new("string", "rep_movsb_overlap")
        st.patch(SRC, st.rand_vec("int", 0x100))
        st.gpr[6] = ARENA_BASE + SRC
        st.gpr[7] = ARENA_BASE + SRC + delta
        st.gpr[1] = rng.choice([20, 64, 100])
        st.set_flags(st.rand_status(), 0)
        C.add(tid, "string", st, "rep movsb", notes="overlap: must behave as sequential byte copy, not memmove")
    for sfx, sz in sizes.items():
        for k in range(6):
            tid, rng, st = C.new("string", "repe_cmps%s" % sfx)
            n = rng.choice([0, 1, 5, 16])
            data = st.rand_vec("int", 64)
            st.patch(SRC, data)
            other = bytearray(data)
            stop = rng.randrange(0, 20)
            if k % 2 and stop * sz < 64:
                other[stop * sz] ^= 0x41
            st.patch(DST, bytes(other))
            st.gpr[6], st.gpr[7], st.gpr[1] = ARENA_BASE + SRC, ARENA_BASE + DST, n
            st.set_flags(st.rand_status(), 0)
            C.add(tid, "string", st, "repe cmps%s" % sfx)
            tid, rng, st = C.new("string", "repne_scas%s" % sfx)
            data = st.rand_vec("int", 128)
            st.patch(DST, data)
            pos = rng.randrange(0, 128 // sz)
            st.set_gpr(0, int.from_bytes(data[pos * sz:pos * sz + sz], "little"), sz * 8)
            st.gpr[7], st.gpr[1] = ARENA_BASE + DST, rng.choice([0, 3, 40, 200 // sz])
            st.set_flags(st.rand_status(), 0)
            C.add(tid, "string", st, "repne scas%s" % sfx)
        tid, rng, st = C.new("string", "cmps%s" % sfx)
        st.patch(SRC, st.rand_vec("int", 16))
        st.gpr[6], st.gpr[7] = ARENA_BASE + SRC, ARENA_BASE + SRC + 8
        C.add(tid, "string", st, "cmps%s" % sfx)


# ============================================================ BMI1 / BMI2
def gen_bmi(C):
    flagm = {
        "andn": SF | ZF | CF | OF | DF,      # AF PF undefined
        "bextr": ZF | CF | OF | DF,          # AF SF PF undefined
        "blsi": SF | ZF | CF | OF | DF,
        "blsmsk": SF | ZF | CF | OF | DF,
        "blsr": SF | ZF | CF | OF | DF,
        "bzhi": SF | ZF | CF | OF | DF,
        "pdep": ALLF, "pext": ALLF, "mulx": ALLF, "rorx": ALLF,
        "sarx": ALLF, "shlx": ALLF, "shrx": ALLF,
    }
    for op, fm in flagm.items():
        for w in (32, 64):
            for k in range(14):
                tid, rng, st = C.new("bmi", "%s.%s%d" % (op, "m" if k >= 12 else "r", w))
                a, b, c = pick(st, 3)
                st.set_gpr(b, st.rand_w(w), w)
                if op == "bextr":
                    ctl = (rng.choice([0, 1, 8, w - 1, w, w + 5, 255, rng.randrange(256)]) |
                           rng.choice([0, 1, 4, w - 1, w, 64, 200, rng.randrange(256)]) << 8 |
                           rng.getrandbits(16) << 16)
                    st.set_gpr(c, ctl, w)
                elif op == "bzhi":
                    st.set_gpr(c, rng.choice([0, 1, w - 1, w, w + 1, 255, 0x1F05, rng.getrandbits(w)]), w)
                elif op in ("sarx", "shlx", "shrx"):
                    st.set_gpr(c, rng.choice([0, 1, w - 1, w, w + 3, rng.getrandbits(w)]), w)
                else:
                    st.set_gpr(c, st.rand_w(w), w)
                rb = st.mem_operand(w, st.rand_w(w)) if k >= 12 else regname(b, w)
                ra, rc = regname(a, w), regname(c, w)
                if op in ("andn", "pdep", "pext"):
                    asm = "%s %s, %s, %s" % (op, ra, rc, rb)
                elif op in ("bextr", "bzhi", "sarx", "shlx", "shrx"):
                    asm = "%s %s, %s, %s" % (op, ra, rb, rc)
                elif op in ("blsi", "blsmsk", "blsr"):
                    asm = "%s %s, %s" % (op, ra, rb)
                elif op == "rorx":
                    asm = "rorx %s, %s, %d" % (ra, rb, rng.choice([0, 1, w - 1, w + 3, rng.randrange(256)]))
                else:  # mulx hi, lo, src  (rdx implicit)
                    st.set_gpr(2, st.rand_w(w), w)
                    a, c = rng.sample([i for i in OPERAND_IDX if i != 2], 2)
                    if k == 11:
                        c = a                 # identical destinations -> high half
                    asm = "mulx %s, %s, %s" % (regname(a, w), regname(c, w), rb)
                C.add(tid, "bmi", st, asm, fm)
        if op in ("blsi", "blsmsk", "blsr"):
            for w in (32, 64):
                tid, rng, st = C.new("bmi", "%s.zero%d" % (op, w))
                a, b = pick(st, 2)
                st.set_gpr(b, 0, w)
                C.add(tid, "bmi", st, "%s %s, %s" % (op, regname(a, w), regname(b, w)), fm)


def gen_all(C):
    gen_alu(C)
    gen_shift(C)
    gen_muldiv(C)
    gen_bitops(C)
    gen_cond(C)
    gen_misc(C)
    gen_string(C)
    gen_bmi(C)
