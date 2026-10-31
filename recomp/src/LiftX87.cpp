// x87 FPU (D8..DF escape opcodes), FWAIT, FXSAVE/FXRSTOR, XSAVE family and EMMS → calls into
// runtime/recomp_x87.h (item RC-X87). Decoded from the raw opcode bytes (escape byte + ModRM,
// Intel SDM Vol.2 Appendix A.5 "Escape opcode instructions"), not from capstone's mnemonics, so
// operand order and the undocumented aliases (FSTP1/8/9, FXCH4/7, FCOM2, FCOMP3/5, FFREEP) are
// exact; capstone is used only for the memory operand's effective address.
//
// Every x87 instruction except the no-wait control forms (FNINIT FNCLEX FNSTCW FNSTSW FNSTENV
// FNSAVE) and FXSAVE/FXRSTOR first raises a pending unmasked x87 exception as #MF (SDM Vol.1
// 8.6/8.7, precise: state before the instruction). Non-control instructions record FOP/FIP (and
// FDP for memory forms) as FNSTENV/FXSAVE report them.
#include "LiftInternal.hpp"

#include <capstone/x86.h>

#include <sstream>

namespace recomp::lift {

namespace {

struct X87Dec {
    int esc = -1;       // 0..7 for D8..DF; 8 = FWAIT; 9 = 0F AE/0F C7 state group; 10 = EMMS
    uint8_t modrm = 0;
    int mod = 0, reg = 0, rm = 0;
    bool opsize = false; // 0x66
    bool rexw = false;
    bool prefF3 = false, prefF2 = false;
    int sub = 0;        // 0F xx opcode byte for esc 9
};

bool decodeX87(const Insn& in, X87Dec& d) {
    size_t i = 0;
    for (; i < in.len; ++i) {
        const uint8_t b = in.raw[i];
        if (b == 0x66) { d.opsize = true; continue; }
        if (b == 0xF3) { d.prefF3 = true; continue; }
        if (b == 0xF2) { d.prefF2 = true; continue; }
        if (b == 0x67 || b == 0xF0 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 || b == 0x64 || b == 0x65) continue;
        if ((b & 0xF0) == 0x40) { d.rexw = (b & 8) != 0; continue; }
        break;
    }
    if (i >= in.len) return false;
    const uint8_t op = in.raw[i];
    auto setModrm = [&](size_t k) {
        if (k >= in.len) return false;
        d.modrm = in.raw[k];
        d.mod = d.modrm >> 6;
        d.reg = (d.modrm >> 3) & 7;
        d.rm = d.modrm & 7;
        return true;
    };
    if (op >= 0xD8 && op <= 0xDF) {
        d.esc = op - 0xD8;
        return setModrm(i + 1);
    }
    if (op == 0x9B && in.len == i + 1) { d.esc = 8; return true; }
    if (op == 0x0F && i + 1 < in.len) {
        const uint8_t o2 = in.raw[i + 1];
        if (o2 == 0x77 && !in.vex) { d.esc = 10; return true; }
        if (o2 == 0xAE || o2 == 0xC7) {
            if (!setModrm(i + 2) || d.mod == 3 || d.prefF3 || d.prefF2) return false;
            if (o2 == 0xAE && (d.reg == 0 || d.reg == 1 || d.reg == 4 || d.reg == 5 || (d.reg == 6 && !d.opsize))) {
                d.esc = 9; d.sub = o2; return true;
            }
            if (o2 == 0xC7 && (d.reg == 3 || d.reg == 4 || d.reg == 5) && !d.opsize) { d.esc = 9; d.sub = o2; return true; }
        }
    }
    return false;
}

const Operand* memOp(const Insn& in) {
    for (const auto& op : in.ops)
        if (op.kind == OpKind::Mem) return &op;
    return nullptr;
}

std::string ld(Fn& F, const Insn& in, const Operand& m, int bits, int64_t off = 0) {
    std::string a = memAddr(F, in, m.mem);
    if (off) a = "(" + a + " + " + std::to_string(off) + ")";
    return std::string(memIsStack(F, m.mem) ? "S" : "") + "RD" + std::to_string(bits) + "(" + a + ")";
}
std::string st(Fn& F, const Insn& in, const Operand& m, int bits, const std::string& v, int64_t off = 0) {
    std::string a = memAddr(F, in, m.mem);
    if (off) a = "(" + a + " + " + std::to_string(off) + ")";
    return std::string(memIsStack(F, m.mem) ? "S" : "") + "WR" + std::to_string(bits) + "(" + a + ", " + v + ");";
}

}  // namespace

bool isX87(const Insn& in) {
    X87Dec d;
    return decodeX87(in, d);
}

Ext liftX87(Fn& F, const Insn& in) {
    X87Dec d;
    if (!decodeX87(in, d)) return Ext::NotMine;
    std::ostream& o = F.o();
    const Operand* M = memOp(in);
    const bool mem = d.esc <= 7 && d.mod != 3;
    if (mem && !M) {
        F.fail(in.addr, "x87 memory form without a decoded memory operand: " + in.text());
        o << "  recomp_trap(c, " << hx(in.addr) << ", \"x87 operand\");\n";
        return Ext::Terminate;
    }
    auto ud = [&]() {
        emitFault(F, in, "RECOMP_EXC_UD");
        return Ext::Terminate;
    };
    auto waitcheck = [&]() {
        o << "  if (X87_PENDING(c)) ";
        emitFault(F, in, "RECOMP_EXC_MF");
    };
    // FOP = (opcode & 7) << 8 | ModRM; FIP = this instruction; FDP = memory operand
    auto record = [&]() {
        o << "  c->fop = " << ((d.esc << 8) | d.modrm) << "; c->fip = " << ga(in.addr) << ";";
        if (mem) o << " c->fdp = " << memAddr(F, in, M->mem) << ";";
        o << "\n";
    };
    const int i = d.rm;  // ST(i) for register forms
    const std::string I = std::to_string(i);

    // ---- FWAIT / EMMS / state group ----
    if (d.esc == 8) { waitcheck(); return Ext::Continue; }
    if (d.esc == 10) {
        waitcheck();
        o << "  x87_emms(c);\n";
        return Ext::Continue;
    }
    if (d.esc == 9) {
        if (!M) return ud();
        const std::string a = memAddr(F, in, M->mem);
        const std::string tv = F.t();
        o << "  { uint64_t " << tv << " = " << a << ";\n";
        if (d.sub == 0xC7 && (d.reg == 3 || d.reg == 5)) {  // XRSTORS / XSAVES: CPL0 only
            o << "  (void)" << tv << ";\n  ";
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            o << "  }\n";
            return Ext::Terminate;
        }
        const bool fx = d.sub == 0xAE && (d.reg == 0 || d.reg == 1);
        const unsigned align = fx ? 15 : 63;
        o << "  if (" << tv << " & " << align << "u) ";
        emitFault(F, in, "RECOMP_EXC_GP", "0");
        if (d.sub == 0xAE && d.reg == 0) {  // FXSAVE
            simdSpill(F);
            o << "  x87_fxsave(c, " << tv << ", " << d.rexw << "); }\n";
        } else if (d.sub == 0xAE && d.reg == 1) {  // FXRSTOR
            simdSpill(F);
            o << "  if (!x87_fxrstor(c, " << tv << ", " << d.rexw << ")) ";
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            simdFill(F);
            o << "  }\n";
        } else if (d.sub == 0xAE && d.reg == 5) {  // XRSTOR: no FSW.ES check (SDM: no #MF; review RC-3 #4)
            simdSpill(F);
            o << "  if (!x87_xrstor(c, " << tv << ", (rdx << 32) | (rax & 0xffffffffull))) ";
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            simdFill(F);
            o << "  }\n";
        } else {  // XSAVE (AE /4), XSAVEOPT (AE /6), XSAVEC (C7 /4): no FSW.ES check, like FXSAVE (RC-3 #4)
            simdSpill(F);
            o << "  x87_xsave(c, " << tv << ", (rdx << 32) | (rax & 0xffffffffull), " << (d.sub == 0xC7) << "); }\n";
        }
        return Ext::Continue;
    }

    // ---- D8..DF ----
    // D8/DC-memory/DA/DE-memory and D8 register forms: ST0 = ST0 op src
    auto opName = [&](int r) {
        switch (r) { case 0: return std::string("X87_ADD"); case 1: return std::string("X87_MUL");
                     case 4: return std::string("X87_SUB"); case 5: return std::string("X87_SUBR");
                     case 6: return std::string("X87_DIV"); default: return std::string("X87_DIVR"); }
    };
    // register forms DC/DE: dest ST(i), and FSUB/FSUBR, FDIV/FDIVR swap roles (SDM: DC E8+i = FSUB ST(i),ST(0))
    auto opNameRev = [&](int r) {
        switch (r) { case 0: return std::string("X87_ADD"); case 1: return std::string("X87_MUL");
                     case 4: return std::string("X87_SUBR"); case 5: return std::string("X87_SUB");
                     case 6: return std::string("X87_DIVR"); default: return std::string("X87_DIV"); }
    };
    const std::string flagsTake[8] = {"cf", "zf", "(cf | zf)", "pf", "!cf", "!zf", "!(cf | zf)", "!pf"};

    // no-wait control instructions first
    if (d.esc == 3 && d.mod == 3 && (d.modrm == 0xE2 || d.modrm == 0xE3)) {
        o << (d.modrm == 0xE2 ? "  x87_fnclex(c);\n" : "  x87_fninit(c);\n");
        return Ext::Continue;
    }
    if (d.esc == 7 && d.mod == 3 && d.modrm == 0xE0) {  // FNSTSW AX
        o << "  rax = (rax & ~0xffffull) | c->fsw;\n";
        return Ext::Continue;
    }
    if (mem && d.esc == 1 && d.reg == 7) { o << "  " << st(F, in, *M, 16, "c->fcw") << "\n"; return Ext::Continue; }  // FNSTCW
    if (mem && d.esc == 5 && d.reg == 7) { o << "  " << st(F, in, *M, 16, "c->fsw") << "\n"; return Ext::Continue; }  // FNSTSW m16
    if (mem && d.esc == 1 && d.reg == 6) { o << "  x87_fnstenv(c, " << memAddr(F, in, M->mem) << ", " << d.opsize << ");\n"; return Ext::Continue; }
    if (mem && d.esc == 5 && d.reg == 6) { o << "  x87_fnsave(c, " << memAddr(F, in, M->mem) << ", " << d.opsize << ");\n"; return Ext::Continue; }

    // everything else waits
    const bool control = (mem && ((d.esc == 1 && (d.reg == 4 || d.reg == 5)) || (d.esc == 5 && d.reg == 4)));
    if (!mem && d.esc == 3 && (d.modrm == 0xE0 || d.modrm == 0xE1 || d.modrm == 0xE4)) {  // FNENI FNDISI FNSETPM: no-ops on 387+
        return Ext::Continue;
    }

    if (mem) {
        const int r = d.reg;
        std::string body;
        bool ok = true;
        std::ostringstream b;
        switch (d.esc) {
            case 0: case 4: case 2: case 6: {  // arithmetic / compare with m32fp, m64fp, m32int, m16int
                const char* kind = d.esc == 0 ? "X87_M32" : d.esc == 4 ? "X87_M64" : d.esc == 2 ? "X87_I32" : "X87_I16";
                const int bits = d.esc == 0 ? 32 : d.esc == 4 ? 64 : d.esc == 2 ? 32 : 16;
                if (r == 2 || r == 3) b << "  x87_fcom_mem(c, " << kind << ", " << ld(F, in, *M, bits) << ", " << (r == 3) << ");\n";
                else b << "  x87_arith_mem(c, " << opName(r) << ", " << kind << ", " << ld(F, in, *M, bits) << ");\n";
                break;
            }
            case 1:
                switch (r) {
                    case 0: b << "  x87_fld_f32(c, (uint32_t)" << ld(F, in, *M, 32) << ");\n"; break;
                    case 2: case 3: {
                        const std::string v = F.t();
                        b << "  { uint32_t " << v << "; if (x87_fst_f32(c, &" << v << ", " << (r == 3) << ")) " << st(F, in, *M, 32, v) << " }\n";
                        break;
                    }
                    case 4: b << "  x87_fldenv(c, " << memAddr(F, in, M->mem) << ", " << d.opsize << ");\n"; break;
                    case 5: b << "  x87_fldcw(c, (uint16_t)" << ld(F, in, *M, 16) << ");\n"; break;
                    default: ok = false;
                }
                break;
            case 3:
                switch (r) {
                    case 0: b << "  x87_fild(c, (int32_t)" << ld(F, in, *M, 32) << ");\n"; break;
                    case 1: case 2: case 3: {
                        const std::string v = F.t();
                        b << "  { uint64_t " << v << "; if (x87_fist(c, &" << v << ", 32, " << (r == 1) << ", " << (r != 2) << ")) " << st(F, in, *M, 32, v) << " }\n";
                        break;
                    }
                    case 5: b << "  x87_fld_f80(c, " << ld(F, in, *M, 64) << ", (uint16_t)" << ld(F, in, *M, 16, 8) << ");\n"; break;
                    case 7: {
                        const std::string v = F.t(), w = F.t();
                        b << "  { uint64_t " << v << "; uint16_t " << w << "; if (x87_fst_f80(c, &" << v << ", &" << w << ", 1)) { "
                          << st(F, in, *M, 64, v) << " " << st(F, in, *M, 16, w, 8) << " } }\n";
                        break;
                    }
                    default: ok = false;
                }
                break;
            case 5:
                switch (r) {
                    case 0: b << "  x87_fld_f64(c, " << ld(F, in, *M, 64) << ");\n"; break;
                    case 1: {
                        const std::string v = F.t();
                        b << "  { uint64_t " << v << "; if (x87_fist(c, &" << v << ", 64, 1, 1)) " << st(F, in, *M, 64, v) << " }\n";
                        break;
                    }
                    case 2: case 3: {
                        const std::string v = F.t();
                        b << "  { uint64_t " << v << "; if (x87_fst_f64(c, &" << v << ", " << (r == 3) << ")) " << st(F, in, *M, 64, v) << " }\n";
                        break;
                    }
                    case 4: b << "  x87_frstor(c, " << memAddr(F, in, M->mem) << ", " << d.opsize << ");\n"; break;
                    default: ok = false;
                }
                break;
            case 7:
                switch (r) {
                    case 0: b << "  x87_fild(c, (int16_t)" << ld(F, in, *M, 16) << ");\n"; break;
                    case 1: case 2: case 3: {
                        const std::string v = F.t();
                        b << "  { uint64_t " << v << "; if (x87_fist(c, &" << v << ", 16, " << (r == 1) << ", " << (r != 2) << ")) " << st(F, in, *M, 16, v) << " }\n";
                        break;
                    }
                    case 4: b << "  x87_fbld(c, " << ld(F, in, *M, 64) << ", (uint16_t)" << ld(F, in, *M, 16, 8) << ");\n"; break;
                    case 5: b << "  x87_fild(c, (int64_t)" << ld(F, in, *M, 64) << ");\n"; break;
                    case 6: {
                        const std::string v = F.t(), w = F.t();
                        b << "  { uint64_t " << v << "; uint16_t " << w << "; if (x87_fbstp(c, &" << v << ", &" << w << ")) { "
                          << st(F, in, *M, 64, v) << " " << st(F, in, *M, 16, w, 8) << " } }\n";
                        break;
                    }
                    case 7: {
                        const std::string v = F.t();
                        b << "  { uint64_t " << v << "; if (x87_fist(c, &" << v << ", 64, 0, 1)) " << st(F, in, *M, 64, v) << " }\n";
                        break;
                    }
                }
                break;
        }
        if (!ok) return ud();
        waitcheck();
        if (!control) record();
        o << b.str();
        return Ext::Continue;
    }

    // ---- register forms ----
    std::ostringstream b;
    bool ok = true;
    switch (d.esc) {
        case 0:  // D8: ST0 = ST0 op ST(i); FCOM/FCOMP ST(i)
            if (d.reg == 2 || d.reg == 3) b << "  x87_fcom_st(c, " << I << ", 0, " << (d.reg == 3) << ");\n";
            else b << "  x87_arith(c, " << opName(d.reg) << ", 0, " << I << ", 0);\n";
            break;
        case 1:
            switch (d.reg) {
                case 0: b << "  x87_fld_st(c, " << I << ");\n"; break;
                case 1: b << "  x87_fxch(c, " << I << ");\n"; break;
                case 2: if (i != 0) ok = false; break;  // D9 D0 FNOP
                case 3: b << "  x87_fst_st(c, " << I << ", 1);\n"; break;  // FSTP1 alias
                case 4:
                    switch (i) { case 0: b << "  x87_fchs(c);\n"; break; case 1: b << "  x87_fabs(c);\n"; break;
                                 case 4: b << "  x87_ftst(c);\n"; break; case 5: b << "  x87_fxam(c);\n"; break; default: ok = false; }
                    break;
                case 5: {
                    static const int K[8] = {0, 5, 3, 2, 6, 4, 1, -1};  // E8 fld1 E9 l2t EA l2e EB pi EC lg2 ED ln2 EE z
                    if (K[i] < 0) ok = false;
                    else b << "  x87_fldconst(c, " << K[i] << ");\n";
                    break;
                }
                case 6: {
                    static const char* N[8] = {"x87_f2xm1(c)", "x87_fyl2x(c)", "x87_fptan(c)", "x87_fpatan(c)", "x87_fxtract(c)", "x87_fprem(c, 1)", "x87_fincstp(c, -1)", "x87_fincstp(c, 1)"};
                    b << "  " << N[i] << ";\n";
                    break;
                }
                default: {
                    static const char* N[8] = {"x87_fprem(c, 0)", "x87_fyl2xp1(c)", "x87_fsqrt(c)", "x87_fsincos(c)", "x87_frndint(c)", "x87_fscale(c)", "x87_fsin(c)", "x87_fcos(c)"};
                    b << "  " << N[i] << ";\n";
                }
            }
            break;
        case 2:
            if (d.reg <= 3) b << "  x87_fcmov(c, " << I << ", " << flagsTake[d.reg] << ");\n";
            else if (d.modrm == 0xE9) b << "  x87_fcom_st(c, 1, 1, 2);\n";  // FUCOMPP
            else ok = false;
            break;
        case 3:
            if (d.reg <= 3) b << "  x87_fcmov(c, " << I << ", " << flagsTake[4 + d.reg] << ");\n";
            else if (d.reg == 5 || d.reg == 6) {
                const std::string v = F.t();
                b << "  { unsigned " << v << " = x87_fcomi(c, " << I << ", " << (d.reg == 5) << ", 0); of = 0; sf = 0; af = 0; if (" << v << " != 0x80u) { zf = " << v
                  << " & 1; pf = (" << v << " >> 1) & 1; cf = (" << v << " >> 2) & 1; } }\n";
            } else ok = false;
            break;
        case 4:  // DC: ST(i) = ST(i) op ST0
            if (d.reg == 2 || d.reg == 3) b << "  x87_fcom_st(c, " << I << ", 0, " << (d.reg == 3) << ");\n";  // FCOM2 / FCOMP3 aliases
            else b << "  x87_arith(c, " << opNameRev(d.reg) << ", " << I << ", 0, 0);\n";
            break;
        case 5:
            switch (d.reg) {
                case 0: b << "  x87_ffree(c, " << I << ", 0);\n"; break;
                case 1: b << "  x87_fxch(c, " << I << ");\n"; break;  // FXCH4 alias
                case 2: b << "  x87_fst_st(c, " << I << ", 0);\n"; break;
                case 3: b << "  x87_fst_st(c, " << I << ", 1);\n"; break;
                case 4: b << "  x87_fcom_st(c, " << I << ", 1, 0);\n"; break;
                case 5: b << "  x87_fcom_st(c, " << I << ", 1, 1);\n"; break;
                default: ok = false;
            }
            break;
        case 6:  // DE: ST(i) = ST(i) op ST0, pop
            if (d.reg == 2) b << "  x87_fcom_st(c, " << I << ", 0, 1);\n";  // FCOMP5 alias
            else if (d.reg == 3) { if (i == 1) b << "  x87_fcom_st(c, 1, 0, 2);\n"; else ok = false; }  // FCOMPP
            else b << "  x87_arith(c, " << opNameRev(d.reg) << ", " << I << ", 0, 1);\n";
            break;
        default:  // DF
            switch (d.reg) {
                case 0: b << "  x87_ffree(c, " << I << ", 1);\n"; break;  // FFREEP
                case 1: b << "  x87_fxch(c, " << I << ");\n"; break;      // FXCH7 alias
                case 2: case 3: b << "  x87_fst_st(c, " << I << ", 1);\n"; break;  // FSTP8 / FSTP9 aliases
                case 5: case 6: {
                    const std::string v = F.t();
                    b << "  { unsigned " << v << " = x87_fcomi(c, " << I << ", " << (d.reg == 5) << ", 1); of = 0; sf = 0; af = 0; if (" << v << " != 0x80u) { zf = " << v
                      << " & 1; pf = (" << v << " >> 1) & 1; cf = (" << v << " >> 2) & 1; } }\n";
                    break;
                }
                default: ok = false;
            }
    }
    if (!ok) return ud();
    waitcheck();
    // FNOP, FFREE, FXCH, FINCSTP/FDECSTP... are non-control and update FOP/FIP like the rest
    record();
    o << b.str();
    return Ext::Continue;
}

}  // namespace recomp::lift
