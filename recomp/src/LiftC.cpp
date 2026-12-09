#include "LiftC.hpp"
#include "LiftInternal.hpp"

#include <capstone/x86.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace recomp {

namespace lift {

std::string hx(uint64_t v) {
    std::ostringstream o;
    o << "0x" << std::hex << v << "ull";
    return o.str();
}
// A signed 64-bit C literal. INT64_MIN has no decimal literal in C (`-9223372036854775808ll` is the
// negation of an out-of-range literal: -Wimplicitly-unsigned-literal, found by the full-eboot compile at
// `movabs rsi, 0x8000000000000000`); it is written as the cast of its bit pattern.
static std::string slit(int64_t v) {
    if (v == INT64_MIN) return "((int64_t)0x8000000000000000ull)";
    return std::to_string(v) + "ll";
}
// A guest code/data address: link-time value plus the runtime load bias.
std::string ga(uint64_t v) {
    std::ostringstream o;
    o << "(rb + 0x" << std::hex << v << "ull)";
    return o.str();
}
std::string lbl(uint64_t v) {
    std::ostringstream o;
    o << "L_" << std::hex << v;
    return o.str();
}
std::string fname(const std::string& prefix, uint64_t v) {
    std::ostringstream o;
    o << prefix << "f_" << std::hex << v;
    return o.str();
}

const char* R(int i) {
    static const char* n[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    return n[i];
}


// ---- operand reads/writes -------------------------------------------------

bool memIsStack(const Fn& F, const MemRef& m) {
    if (m.seg != Seg::None || !F.stackPrivate) return false;
    if (m.base == RSP) return true;
    if (F.rbpFrame && m.base == RBP) return true;
    return false;
}

std::string memAddr(Fn& F, const Insn& in, const MemRef& m, uint64_t* constOut) {
    std::string e;
    if (m.base == GREG_RIP) {
        const uint64_t v = in.next() + static_cast<uint64_t>(m.disp);
        if (m.index != GREG_NONE) {
            e = ga(v) + " + " + R(m.index) + " * " + std::to_string(m.scale);
        } else {
            if (constOut) *constOut = v;
            e = ga(v);
        }
    } else {
        if (m.base != GREG_NONE) e = R(m.base);
        if (m.index != GREG_NONE) {
            std::string ix = std::string(R(m.index)) + (m.scale == 1 ? "" : " * " + std::to_string(m.scale));
            e = e.empty() ? ix : e + " + " + ix;
        }
        if (m.disp || e.empty()) {
            std::ostringstream d;
            d << "(int64_t)" << slit(static_cast<int64_t>(m.disp));
            e = e.empty() ? d.str() : e + " + " + d.str();
        }
    }
    if (m.addr32) e = "(uint64_t)(uint32_t)(" + e + ")";  // 0x67: effective address mod 2^32, before the segment base
    switch (m.seg) {
        case Seg::FS: e = "c->fs_base + (" + e + ")"; break;
        case Seg::GS: e = "c->gs_base + (" + e + ")"; break;
        case Seg::Other: F.fail(in.addr, "segment-prefixed memory operand (not FS/GS)"); break;
        default: break;
    }
    return "(uint64_t)(" + e + ")";
}

std::string readMem(Fn& F, const Insn& in, const Operand& op) {
    const std::string a = memAddr(F, in, op.mem);
    const bool st = memIsStack(F, op.mem);
    const int bits = op.size * 8;
    return std::string(st ? "S" : "") + "RD" + std::to_string(bits) + "(" + a + ")";
}

std::string readReg(const RegRef& r) {
    if (r.high8) return "((" + std::string(R(r.idx)) + " >> 8) & 0xff)";
    switch (r.size) {
        case 1: return "(" + std::string(R(r.idx)) + " & 0xff)";
        case 2: return "(" + std::string(R(r.idx)) + " & 0xffff)";
        case 4: return "(" + std::string(R(r.idx)) + " & 0xffffffffu)";
        default: return R(r.idx);
    }
}

std::string readOp(Fn& F, const Insn& in, const Operand& op) {
    if (F.lockMode && F.lockInsn == &in && &op == &in.ops[0]) return "((uint64_t)_lo)";
    switch (op.kind) {
        case OpKind::Reg: return readReg(op.reg);
        case OpKind::Imm: {
            std::ostringstream s;
            // Capstone sign-extends immediates to 64 bits already.
            s << "(uint64_t)" << slit(static_cast<int64_t>(op.imm));
            if (op.size < 8) s << " & " << hx(op.size == 1 ? 0xffull : op.size == 2 ? 0xffffull : 0xffffffffull);
            return "(" + s.str() + ")";
        }
        case OpKind::Mem: return readMem(F, in, op);
        default: F.fail(in.addr, "unsupported operand kind"); return "0";
    }
}

void writeReg(Fn& F, const RegRef& r, const std::string& val) {
    const std::string d = R(r.idx);
    if (r.high8) {
        F.o() << "  " << d << " = (" << d << " & ~0xff00ull) | ((" << val << " & 0xffull) << 8);\n";
        return;
    }
    switch (r.size) {
        case 1: F.o() << "  " << d << " = (" << d << " & ~0xffull) | ((" << val << ") & 0xffull);\n"; break;
        case 2: F.o() << "  " << d << " = (" << d << " & ~0xffffull) | ((" << val << ") & 0xffffull);\n"; break;
        case 4: F.o() << "  " << d << " = ((" << val << ") & 0xffffffffull);\n"; break;  // zero-extends
        default: F.o() << "  " << d << " = (" << val << ");\n"; break;
    }
}

void writeOp(Fn& F, const Insn& in, const Operand& op, const std::string& val) {
    if (F.lockMode && F.lockInsn == &in && &op == &in.ops[0]) {
        F.o() << "  _ln = (uint" << op.size * 8 << "_t)(" << val << ");\n";
        return;
    }
    if (op.kind == OpKind::Reg) {
        writeReg(F, op.reg, val);
    } else if (op.kind == OpKind::Mem) {
        const std::string a = memAddr(F, in, op.mem);
        const bool st = memIsStack(F, op.mem);
        F.o() << "  " << (st ? "S" : "") << "WR" << op.size * 8 << "(" << a << ", " << val << ");\n";
    } else {
        F.fail(in.addr, "write to a non-writable operand");
    }
}

// ---- flag emission --------------------------------------------------------

void emitSZP(Fn& F, const std::string& res, int bits) {
    F.o() << "  zf = ((" << res << ") == 0); sf = MSB(" << res << ", " << bits << "); pf = PARITY(" << res << ");\n";
}

const char* condExpr(unsigned id) {
    switch (id) {
        case X86_INS_JA: case X86_INS_SETA: case X86_INS_CMOVA: return "(!cf && !zf)";
        case X86_INS_JAE: case X86_INS_SETAE: case X86_INS_CMOVAE: return "(!cf)";
        case X86_INS_JB: case X86_INS_SETB: case X86_INS_CMOVB: return "(cf)";
        case X86_INS_JBE: case X86_INS_SETBE: case X86_INS_CMOVBE: return "(cf || zf)";
        case X86_INS_JE: case X86_INS_SETE: case X86_INS_CMOVE: return "(zf)";
        case X86_INS_JNE: case X86_INS_SETNE: case X86_INS_CMOVNE: return "(!zf)";
        case X86_INS_JG: case X86_INS_SETG: case X86_INS_CMOVG: return "(!zf && sf == of)";
        case X86_INS_JGE: case X86_INS_SETGE: case X86_INS_CMOVGE: return "(sf == of)";
        case X86_INS_JL: case X86_INS_SETL: case X86_INS_CMOVL: return "(sf != of)";
        case X86_INS_JLE: case X86_INS_SETLE: case X86_INS_CMOVLE: return "(zf || sf != of)";
        case X86_INS_JO: case X86_INS_SETO: case X86_INS_CMOVO: return "(of)";
        case X86_INS_JNO: case X86_INS_SETNO: case X86_INS_CMOVNO: return "(!of)";
        case X86_INS_JP: case X86_INS_SETP: case X86_INS_CMOVP: return "(pf)";
        case X86_INS_JNP: case X86_INS_SETNP: case X86_INS_CMOVNP: return "(!pf)";
        case X86_INS_JS: case X86_INS_SETS: case X86_INS_CMOVS: return "(sf)";
        case X86_INS_JNS: case X86_INS_SETNS: case X86_INS_CMOVNS: return "(!sf)";
        default: return nullptr;
    }
}

void spill(Fn& F) {
    for (int i = 0; i < 16; ++i) F.o() << "  c->r[" << i << "] = " << R(i) << ";";
    F.o() << "\n  c->cf=cf;c->pf=pf;c->af=af;c->zf=zf;c->sf=sf;c->of=of;c->df=df;\n";
    simdSpill(F);
}
void fill(Fn& F) {
    for (int i = 0; i < 16; ++i) F.o() << "  " << R(i) << " = c->r[" << i << "];";
    F.o() << "\n  cf=c->cf;pf=c->pf;af=c->af;zf=c->zf;sf=c->sf;of=c->of;df=c->df;\n";
    simdFill(F);
}

void emitFault(Fn& F, const Insn& in, const char* vector, const std::string& info, bool trap) {
    F.o() << "{ ";
    spill(F);
    // A fault reports the faulting instruction; a trap (int3 #BP) the instruction after it (SDM Vol.3 6.5).
    F.o() << "  recomp_raise(c, " << vector << ", " << ga(trap ? in.next() : in.addr) << ", " << info << "); RECOMP_TAIL(recomp_resume(c)(c)); }\n";
}

// ---- one instruction ------------------------------------------------------

// BT/BTS/BTR/BTC m, r: bit-string addressing. The register is a SIGNED bit offset of the
// operand size; the operand accessed is the operand-size word at
// ea + (offset >> log2(bits)) * (bits/8), bit offset & (bits-1) inside it (SDM Vol.2 BT,
// "bit base / bit offset"). LOCK forms are a seq_cst CAS loop on that word.
void emitBitString(Fn& F, const Insn& in, bool locked) {
    std::ostream& o = F.o();
    const auto& ops = in.ops;
    const int bits = ops[0].size * 8;
    const int lg = bits == 64 ? 6 : bits == 32 ? 5 : 4;
    const std::string off = F.t(), a = F.t(), b = F.t(), ty = "uint" + std::to_string(bits) + "_t";
    // 0x67: the bit-string displacement is part of the 32-bit effective address (wraps mod 2^32, as
    // qemu computes it); with an FS/GS base on top the wrap would have to precede the base: refused.
    if (ops[0].mem.addr32 && ops[0].mem.seg != Seg::None) {
        F.fail(in.addr, "BT* bit-string operand with both 0x67 and an FS/GS segment: " + in.text());
        return;
    }
    o << "  int64_t " << off << " = SX(" << readReg(ops[1].reg) << ", " << bits << ");\n"
      << "  uint64_t " << a << " = " << (ops[0].mem.addr32 ? "(uint64_t)(uint32_t)(" : "(") << memAddr(F, in, ops[0].mem)
      << " + (uint64_t)((" << off << " >> " << lg << ") * " << bits / 8 << "));\n"
      << "  unsigned " << b << " = (unsigned)(" << off << " & " << bits - 1 << ");\n";
    const char* op = in.id == X86_INS_BTS ? "|" : in.id == X86_INS_BTR ? "& ~" : "^";
    if (locked) {
        o << "  { " << ty << " _lo = recomp_ld" << bits << "(" << a << "), _ln;\n"
          << "    do { _ln = (" << ty << ")(_lo " << op << " ((" << ty << ")1 << " << b << ")); }\n"
          << "    while (!recomp_cas" << bits << "(c, " << a << ", &_lo, _ln));\n"
          << "    RECOMP_LOCK_FENCE(); cf = (uint8_t)((_lo >> " << b << ") & 1); }\n";
        return;
    }
    const bool st = memIsStack(F, ops[0].mem);
    const std::string v = F.t();
    o << "  uint64_t " << v << " = " << (st ? "S" : "") << "RD" << bits << "(" << a << ");\n"
      << "  cf = (uint8_t)((" << v << " >> " << b << ") & 1);\n";
    if (in.id != X86_INS_BT)
        o << "  " << (st ? "S" : "") << "WR" << bits << "(" << a << ", (" << v << " " << op << " (1ull << " << b << ")) & " << "MASK(" << bits << "));\n";
}

// capstone 5 gives cmpord{ps,pd,ss,sd} the id X86_INS_CMPXCHG16B, and its mnemonic carries a
// "lock " prefix: identify cmpxchg8b/16b by the mnemonic's last word.
bool isCmpxchg8b16b(const Insn& in) {
    const std::string& m = in.mnem;
    const size_t sp = m.rfind(' ');
    const std::string w = sp == std::string::npos ? m : m.substr(sp + 1);
    return w == "cmpxchg8b" || w == "cmpxchg16b";
}

// Returns false if this instruction terminates the block's straight-line code.
bool liftInsn(Fn& F, const Insn& in) {
    std::ostream& o = F.o();
    const auto& ops = in.ops;
    o << "  /* " << std::hex << in.addr << std::dec << ": " << in.text() << " */\n";
    if (isX87(in)) return liftX87(F, in) == Ext::Continue;
    if (isMmx(in)) return liftMmx(F, in) == Ext::Continue;
    for (const auto& op : ops)
        if (op.kind == OpKind::Unsupported) {
            F.fail(in.addr, "unsupported operand form (32-bit addressing, non-GPR register, ...): " + in.text());
            o << "  recomp_trap(c, " << hx(in.addr) << ", \"unsupported operand\");\n";
            return false;
        }
    const int bits = ops.empty() ? 64 : ops[0].size * 8;
    const std::string M = "MASK(" + std::to_string(bits) + ")";

    // LOCK prefix: x86 makes the whole read-modify-write atomic and a full
    // barrier. XADD/CMPXCHG/XCHG are emitted as atomics below; every other
    // lockable RMW becomes a seq_cst CAS loop over the memory destination.
    // Anything else carrying LOCK is refused (never lifted non-atomically).
    if (in.lock && !F.lockMode) {
        switch (in.id) {
            case X86_INS_XADD: case X86_INS_CMPXCHG: case X86_INS_XCHG: break;
            case X86_INS_CMPXCHG8B: case X86_INS_CMPXCHG16B:
                if (isCmpxchg8b16b(in)) break;
                F.fail(in.addr, "LOCK prefix on an instruction that is not lifted atomically: " + in.text());
                o << "  recomp_trap(c, " << hx(in.addr) << ", \"unlifted lock\");\n";
                return false;
            case X86_INS_ADD: case X86_INS_ADC: case X86_INS_SUB: case X86_INS_SBB: case X86_INS_AND: case X86_INS_OR:
            case X86_INS_XOR: case X86_INS_INC: case X86_INS_DEC: case X86_INS_NEG: case X86_INS_NOT:
            case X86_INS_BTS: case X86_INS_BTR: case X86_INS_BTC: {
                if (ops.empty() || ops[0].kind != OpKind::Mem || (bits != 8 && bits != 16 && bits != 32 && bits != 64)) {
                    F.fail(in.addr, "LOCK prefix without a memory destination: " + in.text());
                    o << "  recomp_trap(c, " << hx(in.addr) << ", \"bad lock\");\n";
                    return false;
                }
                if ((in.id == X86_INS_BTS || in.id == X86_INS_BTR || in.id == X86_INS_BTC) && ops[1].kind != OpKind::Imm) {
                    emitBitString(F, in, true);
                    return true;
                }
                const std::string ty = "uint" + std::to_string(bits) + "_t";
                o << "  { const uint64_t _la = " << memAddr(F, in, ops[0].mem) << "; " << ty << " _lo = recomp_ld" << bits << "(_la), _ln; const uint8_t _lcf = cf;\n"
                  << "  do { cf = _lcf;\n";
                F.lockMode = true;
                F.lockInsn = &in;
                const bool cont = liftInsn(F, in);
                F.lockMode = false;
                F.lockInsn = nullptr;
                o << "  } while (!recomp_cas" << bits << "(c, _la, &_lo, _ln));\n"
                  << "  RECOMP_LOCK_FENCE(); }\n";
                return cont;
            }
            default:
                F.fail(in.addr, "LOCK prefix on an instruction that is not lifted atomically: " + in.text());
                o << "  recomp_trap(c, " << hx(in.addr) << ", \"unlifted lock\");\n";
                return false;
        }
    }

    auto binArith = [&](const char* op, bool withCarry, bool store, bool isSub) {
        const std::string a = F.t(), b = F.t(), r = F.t();
        o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ", " << b << " = " << readOp(F, in, ops[1]) << ";\n";
        if (withCarry)
            o << "  uint64_t " << r << " = (" << a << " " << op << " " << b << " " << (isSub ? "-" : "+") << " (uint64_t)cf) & " << M << ";\n";
        else
            o << "  uint64_t " << r << " = (" << a << " " << op << " " << b << ") & " << M << ";\n";
        // CF / OF / AF
        if (isSub) {
            if (withCarry)
                o << "  cf = (" << a << " < " << b << ") || (" << a << " == " << b << " && cf);\n";
            else
                o << "  cf = (" << a << " < " << b << ");\n";
            o << "  of = ((MSB(" << a << "," << bits << ") != MSB(" << b << "," << bits << ")) && (MSB(" << r << "," << bits << ") != MSB(" << a << "," << bits << ")));\n"
              << "  af = (((" << a << " ^ " << b << " ^ " << r << ") >> 4) & 1);\n";
        } else {
            o << "  cf = (" << r << " < " << a << ")" << (withCarry ? " || (cf && " + r + " == " + a + ")" : "") << ";\n"
              << "  of = ((MSB(" << a << "," << bits << ") == MSB(" << b << "," << bits << ")) && (MSB(" << r << "," << bits << ") != MSB(" << a << "," << bits << ")));\n"
              << "  af = (((" << a << " ^ " << b << " ^ " << r << ") >> 4) & 1);\n";
        }
        emitSZP(F, r, bits);
        if (store) writeOp(F, in, ops[0], r);
    };

    auto binLogic = [&](const char* op, bool store) {
        const std::string a = F.t(), b = F.t(), r = F.t();
        o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ", " << b << " = " << readOp(F, in, ops[1]) << ";\n"
          << "  uint64_t " << r << " = (" << a << " " << op << " " << b << ") & " << M << ";\n"
          << "  cf = 0; of = 0; af = 0;\n";
        emitSZP(F, r, bits);
        if (store) writeOp(F, in, ops[0], r);
    };

    // capstone 5 gives cmpord{ps,pd,ss,sd} the id X86_INS_CMPXCHG16B: dispatch on the mnemonic.
    if (isCmpxchg8b16b(in)) {
        // Compare EDX:EAX (RDX:RAX) with m64 (m128); equal -> ZF=1, m = ECX:EBX (RCX:RBX); else
        // ZF=0, EDX:EAX = m (32-bit writes zero-extend). Always a seq_cst atomic CAS (the
        // locked and unlocked forms are indistinguishable to a single thread). cmpxchg16b
        // requires a 16-byte aligned operand: #GP(0) otherwise, delivered precisely.
        const bool w = in.mnem.size() >= 10 && in.mnem.compare(in.mnem.size() - 10, 10, "cmpxchg16b") == 0;
        const std::string a = F.t();
        o << "  uint64_t " << a << " = " << memAddr(F, in, ops[0].mem) << ";\n";
        if (w) {
            o << "  if (" << a << " & 15) ";
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            o << "  { __uint128_t _e = ((__uint128_t)rdx << 64) | rax, _n = ((__uint128_t)rcx << 64) | rbx;\n"
              << "    _Bool _ok = recomp_cas128(c, " << a << ", &_e, _n);\n"
              << "    zf = _ok; if (!_ok) { rax = (uint64_t)_e; rdx = (uint64_t)(_e >> 64); } }\n";
        } else {
            o << "  { uint64_t _e = ((rdx & 0xffffffffull) << 32) | (rax & 0xffffffffull), _n = ((rcx & 0xffffffffull) << 32) | (rbx & 0xffffffffull);\n"
              << "    _Bool _ok = recomp_cas64(c, " << a << ", &_e, _n);\n"
              << "    zf = _ok; if (!_ok) { rax = _e & 0xffffffffull; rdx = _e >> 32; } }\n";
    }
        o << "  RECOMP_LOCK_FENCE();\n";
        return true;
    }

    switch (in.id) {
        case X86_INS_NOP: case X86_INS_ENDBR64: case X86_INS_ENDBR32: case X86_INS_PAUSE:
        case X86_INS_PREFETCH: case X86_INS_PREFETCHT0: case X86_INS_PREFETCHT1: case X86_INS_PREFETCHT2: case X86_INS_PREFETCHNTA:
        case X86_INS_PREFETCHW: case X86_INS_PREFETCHWT1:
            return true;
        case X86_INS_XLATB: {
            // XLATB reads seg:[RBX + zero-extended AL] and replaces AL; upper RAX bits are preserved in
            // long mode. 0x67 forms the address in EBX + AL mod 2^32 (before the segment base), and an
            // FS/GS override adds that base, exactly as memAddr does for ordinary operands.
            // capstone reports no memory operand for XLATB, so read the segment override from the
            // legacy prefixes (CS/DS/ES/SS have no base in long mode; the last override wins).
            Seg seg = Seg::None;
            for (unsigned i = 0; i + 1 < in.len && i < sizeof in.raw; ++i) {
                const uint8_t b = in.raw[i];
                if (b == 0x64) seg = Seg::FS;
                else if (b == 0x65) seg = Seg::GS;
                else if (b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26) seg = Seg::None;
                else if (b == 0x67 || b == 0x66 || b == 0xf0 || b == 0xf2 || b == 0xf3 || (b & 0xf0) == 0x40) continue;
                else break;
            }
            for (const auto& op : ops)
                if (op.kind == OpKind::Mem && op.mem.seg != Seg::None) seg = op.mem.seg;
            std::string e = "rbx + (rax & 0xffull)";
            if (in.addr32) e = "(uint64_t)(uint32_t)(" + e + ")";
            if (seg == Seg::FS) e = "c->fs_base + (" + e + ")";
            else if (seg == Seg::GS) e = "c->gs_base + (" + e + ")";
            else if (seg == Seg::Other) { F.fail(in.addr, "segment-prefixed xlat (not FS/GS)"); return false; }
            o << "  rax = (rax & ~0xffull) | RD8((uint64_t)(" << e << "));\n";
            return true;
        }
        case X86_INS_MOV: case X86_INS_MOVABS: {
            if (ops[0].kind == OpKind::Reg && ops[1].kind == OpKind::Reg && ops[0].reg.size == 8)
                o << "  " << R(ops[0].reg.idx) << " = " << R(ops[1].reg.idx) << ";\n";
            else
                writeOp(F, in, ops[0], readOp(F, in, ops[1]));
            return true;
        }
        case X86_INS_MOVZX: writeOp(F, in, ops[0], "(" + readOp(F, in, ops[1]) + ")"); return true;
        case X86_INS_MOVSX: case X86_INS_MOVSXD: {
            const int sb = ops[1].size * 8;
            writeOp(F, in, ops[0], "(uint64_t)SX(" + readOp(F, in, ops[1]) + ", " + std::to_string(sb) + ")");
            return true;
        }
        case X86_INS_LEA: {
            uint64_t k = 0;
            const std::string a = memAddr(F, in, ops[1].mem, &k);
            writeOp(F, in, ops[0], a);
            return true;
        }
        case X86_INS_ADD: binArith("+", false, true, false); return true;
        case X86_INS_ADC: binArith("+", true, true, false); return true;
        case X86_INS_SUB: binArith("-", false, true, true); return true;
        case X86_INS_SBB: binArith("-", true, true, true); return true;
        case X86_INS_CMP: binArith("-", false, false, true); return true;
        case X86_INS_AND: binLogic("&", true); return true;
        case X86_INS_OR: binLogic("|", true); return true;
        case X86_INS_XOR: binLogic("^", true); return true;
        case X86_INS_TEST: binLogic("&", false); return true;
        case X86_INS_INC: case X86_INS_DEC: {
            const bool up = in.id == X86_INS_INC;
            const std::string a = F.t(), r = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  uint64_t " << r << " = (" << a << (up ? " + 1" : " - 1") << ") & " << M << ";\n"
              << "  of = (MSB(" << a << "," << bits << ") != MSB(" << r << "," << bits << ")) && (MSB(" << r << "," << bits << ") == " << (up ? 1 : 0) << ");\n"
              << "  af = ((" << a << " ^ " << r << ") >> 4) & 1;\n";
            emitSZP(F, r, bits);
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_NEG: {
            const std::string a = F.t(), r = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  uint64_t " << r << " = (0 - " << a << ") & " << M << ";\n"
              << "  cf = (" << a << " != 0);\n"
              << "  of = (MSB(" << a << "," << bits << ") && MSB(" << r << "," << bits << "));\n"
              << "  af = ((" << a << " ^ " << r << ") >> 4) & 1;\n";
            emitSZP(F, r, bits);
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_NOT: writeOp(F, in, ops[0], "(~(" + readOp(F, in, ops[0]) + ")) & " + M); return true;
        case X86_INS_XCHG: {
            // xchg with a memory operand is implicitly locked: one atomic swap + full barrier.
            if (ops[0].kind == OpKind::Mem || ops[1].kind == OpKind::Mem) {
                const Operand& m = ops[0].kind == OpKind::Mem ? ops[0] : ops[1];
                const Operand& r = ops[0].kind == OpKind::Mem ? ops[1] : ops[0];
                const std::string ty = "uint" + std::to_string(bits) + "_t", old = F.t();
                o << "  uint64_t " << old << " = (uint64_t)recomp_xchg" << bits << "(c, " << memAddr(F, in, m.mem) << ", (" << ty << ")("
                  << readOp(F, in, r) << "));\n  RECOMP_LOCK_FENCE();\n";
                writeOp(F, in, r, old);
                return true;
            }
            const std::string a = F.t(), b = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ", " << b << " = " << readOp(F, in, ops[1]) << ";\n";
            writeOp(F, in, ops[0], b);
            writeOp(F, in, ops[1], a);
            return true;
        }
        case X86_INS_PUSH: {
            // 64-bit push, or 66-prefixed 16-bit push (rsp -= 2, 2-byte store). The value is read
            // before rsp changes (push rsp pushes the old rsp).
            const int n = ops[0].size == 2 ? 2 : 8;
            const std::string v = F.t();
            o << "  uint64_t " << v << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  rsp -= " << n << "; " << (F.stackPrivate ? "SWR" : "WR") << n * 8 << "(rsp, " << v << ");\n";
            return true;
        }
        case X86_INS_POP: {
            // 64-bit pop, or 66-prefixed 16-bit pop (2-byte load, rsp += 2, 16-bit register merge).
            const int n = ops[0].size == 2 ? 2 : 8;
            const std::string v = F.t();
            o << "  uint64_t " << v << " = " << (F.stackPrivate ? "SRD" : "RD") << n * 8 << "(rsp); rsp += " << n << ";\n";
            writeOp(F, in, ops[0], v);
            return true;
        }
        case X86_INS_LEAVE: o << "  rsp = rbp; rbp = " << (F.stackPrivate ? "SRD64" : "RD64") << "(rsp); rsp += 8;\n"; return true;
        case X86_INS_CWDE: o << "  rax = (uint64_t)(uint32_t)(int32_t)(int16_t)(uint16_t)rax;\n"; return true;
        case X86_INS_CDQE: o << "  rax = (uint64_t)(int64_t)(int32_t)(uint32_t)rax;\n"; return true;
        case X86_INS_CBW: o << "  rax = (rax & ~0xffffull) | ((uint64_t)(uint16_t)(int16_t)(int8_t)(uint8_t)rax);\n"; return true;
        case X86_INS_CDQ: o << "  rdx = (uint64_t)(uint32_t)((int32_t)(uint32_t)rax >> 31);\n"; return true;  // 32-bit write zero-extends
        case X86_INS_CQO: o << "  rdx = (uint64_t)((int64_t)rax >> 63);\n"; return true;
        case X86_INS_CWD: o << "  rdx = (rdx & ~0xffffull) | ((uint64_t)(uint16_t)((int16_t)(uint16_t)rax >> 15));\n"; return true;
        case X86_INS_CLC: o << "  cf = 0;\n"; return true;
        case X86_INS_STC: o << "  cf = 1;\n"; return true;
        case X86_INS_CMC: o << "  cf = !cf;\n"; return true;
        case X86_INS_CLD: o << "  df = 0;\n"; return true;
        case X86_INS_STD: o << "  df = 1;\n"; return true;
        case X86_INS_BSWAP: {
            const std::string a = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n";
            writeOp(F, in, ops[0], bits == 64 ? "__builtin_bswap64(" + a + ")" : "(uint64_t)__builtin_bswap32((uint32_t)" + a + ")");
            return true;
        }
        case X86_INS_SHL: case X86_INS_SAL: case X86_INS_SHR: case X86_INS_SAR: case X86_INS_ROL: case X86_INS_ROR: {
            const std::string a = F.t(), s = F.t(), r = F.t();
            const std::string cnt = ops.size() > 1 ? readOp(F, in, ops[1]) : std::string("1");
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  unsigned " << s << " = (unsigned)((" << cnt << ") & " << (bits == 64 ? "0x3f" : "0x1f") << ");\n"
              << "  uint64_t " << r << " = " << a << ";\n"
              << "  if (" << s << ") {\n";
            if (in.id == X86_INS_SHL || in.id == X86_INS_SAL) {
                o << "    " << r << " = (" << a << " << " << s << ") & " << M << ";\n"
                  << "    cf = (" << s << " <= " << bits << ") ? (uint8_t)((" << a << " >> (" << bits << " - " << s << ")) & 1) : 0;\n"
                  << "    of = (uint8_t)(MSB(" << r << "," << bits << ") ^ cf);\n";
            } else if (in.id == X86_INS_SHR) {
                o << "    " << r << " = (" << a << " & " << M << ") >> " << s << ";\n"
                  << "    cf = (uint8_t)((" << a << " >> (" << s << " - 1)) & 1);\n"
                  << "    of = MSB(" << a << "," << bits << ");\n";
            } else if (in.id == X86_INS_SAR) {
                o << "    " << r << " = (uint64_t)(SX(" << a << "," << bits << ") >> " << s << ") & " << M << ";\n"
                  << "    cf = (uint8_t)((SX(" << a << "," << bits << ") >> (" << s << " - 1)) & 1);\n"
                  << "    of = 0;\n";
            } else if (in.id == X86_INS_ROL) {
                o << "    unsigned _n = " << s << " % " << bits << ";\n"
                  << "    " << r << " = ((" << a << " << _n) | ((" << a << " & " << M << ") >> ((" << bits << " - _n) % " << bits << "))) & " << M << ";\n"
                  << "    cf = (uint8_t)(" << r << " & 1);\n"
                  << "    of = (uint8_t)(MSB(" << r << "," << bits << ") ^ cf);\n";
            } else {
                o << "    unsigned _n = " << s << " % " << bits << ";\n"
                  << "    " << r << " = (((" << a << " & " << M << ") >> _n) | (" << a << " << ((" << bits << " - _n) % " << bits << "))) & " << M << ";\n"
                  << "    cf = MSB(" << r << "," << bits << ");\n"
                  << "    of = (uint8_t)(MSB(" << r << "," << bits << ") ^ ((" << r << " >> (" << bits << " - 2)) & 1));\n";
            }
            if (in.id != X86_INS_ROL && in.id != X86_INS_ROR) {
                o << "    zf = (" << r << " == 0); sf = MSB(" << r << "," << bits << "); pf = PARITY(" << r << "); af = 0;\n";
            }
            o << "  }\n";
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_SHLD: case X86_INS_SHRD: {
            // Double-precision shift: count masked to 5 bits (6 for 64-bit); count 0 leaves flags
            // alone (a 32-bit destination register is still written, i.e. zero-extended). 16-bit
            // counts 17..31 are architecturally undefined; the result is taken from the 48-bit
            // dest:src:dest pattern (shld shifts it left, shrd right), as QEMU and Intel silicon do.
            // CF = last bit shifted out, OF (count 1) = sign change, SZP from the result, AF undefined (0).
            const bool left = in.id == X86_INS_SHLD;
            const std::string a = F.t(), b = F.t(), s = F.t(), r = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ", " << b << " = " << readOp(F, in, ops[1]) << ";\n"
              << "  unsigned " << s << " = (unsigned)((" << readOp(F, in, ops[2]) << ") & " << (bits == 64 ? "0x3f" : "0x1f") << ");\n"
              << "  uint64_t " << r << " = " << a << ";\n"
              << "  if (" << s << ") {\n";
            if (bits == 64 || bits == 32) {
                const std::string W = std::to_string(bits);
                if (left)
                    o << "    __uint128_t _v = ((__uint128_t)" << a << " << " << W << ") | (__uint128_t)" << b << ";\n"
                      << "    _v <<= " << s << ";\n"
                      << "    " << r << " = (uint64_t)(_v >> " << W << ") & " << M << ";\n"
                      << "    cf = (uint8_t)((" << a << " >> (" << W << " - " << s << ")) & 1);\n";
                else
                    o << "    __uint128_t _v = ((__uint128_t)" << b << " << " << W << ") | (__uint128_t)" << a << ";\n"
                      << "    " << r << " = (uint64_t)(_v >> " << s << ") & " << M << ";\n"
                      << "    cf = (uint8_t)((" << a << " >> (" << s << " - 1)) & 1);\n";
            } else {
                // 16-bit: 48-bit pattern, count < 32
                if (left)
                    o << "    uint64_t _v = (" << a << " << 32) | (" << b << " << 16) | " << a << ";\n"
                      << "    " << r << " = ((_v << " << s << ") >> 32) & 0xffff;\n"
                      << "    cf = (uint8_t)((_v >> (48 - " << s << ")) & 1);\n";
                else
                    o << "    uint64_t _v = (" << a << " << 32) | (" << b << " << 16) | " << a << ";\n"
                      << "    " << r << " = (_v >> " << s << ") & 0xffff;\n"
                      << "    cf = (uint8_t)((_v >> (" << s << " - 1)) & 1);\n";
            }
            o << "    of = (uint8_t)(MSB(" << r << "," << bits << ") ^ MSB(" << a << "," << bits << "));\n"
              << "    zf = (" << r << " == 0); sf = MSB(" << r << "," << bits << "); pf = PARITY(" << r << "); af = 0;\n"
              << "  }\n";
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_RCL: case X86_INS_RCR: {
            // Rotate through carry: a (bits+1)-bit rotation of CF:dest. Count is masked to 5 bits
            // (6 for 64-bit), then taken mod (bits+1) for 8/16-bit operands. A masked count of 0
            // leaves every flag alone; OF is defined only for count 1 (RCL: MSB(result)^CF after,
            // RCR: MSB(dest)^CF before), and is computed the same way for other counts.
            const bool left = in.id == X86_INS_RCL;
            const std::string a = F.t(), s = F.t(), r = F.t();
            const std::string cnt = ops.size() > 1 ? readOp(F, in, ops[1]) : std::string("1");
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  unsigned " << s << " = (unsigned)((" << cnt << ") & " << (bits == 64 ? "0x3f" : "0x1f") << ");\n"
              << "  uint64_t " << r << " = " << a << ";\n"
              << "  if (" << s << ") {\n"
              << "    unsigned _n = " << s << " % " << (bits + 1) << ";\n";
            if (!left) o << "    of = (uint8_t)(MSB(" << a << "," << bits << ") ^ cf);\n";
            o << "    __uint128_t _v = ((__uint128_t)cf << " << bits << ") | (__uint128_t)(" << a << " & " << M << ");\n"
              << "    const __uint128_t _m = (((__uint128_t)1) << " << (bits + 1) << ") - 1;\n"
              << "    if (_n) _v = (" << (left ? "(_v << _n) | (_v >> (" + std::to_string(bits + 1) + " - _n))"
                                             : "(_v >> _n) | (_v << (" + std::to_string(bits + 1) + " - _n))")
              << ") & _m;\n"
              << "    " << r << " = (uint64_t)_v & " << M << "; cf = (uint8_t)(_v >> " << bits << ") & 1;\n";
            if (left) o << "    of = (uint8_t)(MSB(" << r << "," << bits << ") ^ cf);\n";
            o << "  }\n";
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_MOVBE: {
            // Byte-swapping move (load or store); a 16-bit register destination keeps bits 63:16,
            // a 32-bit one is zero-extended. No flags.
            const std::string v = F.t();
            o << "  uint64_t " << v << " = " << readOp(F, in, ops[1]) << ";\n";
            const char* sw = bits == 64 ? "__builtin_bswap64(" : bits == 32 ? "(uint64_t)__builtin_bswap32((uint32_t)" : "(uint64_t)__builtin_bswap16((uint16_t)";
            writeOp(F, in, ops[0], std::string(sw) + v + ")");
            return true;
        }
        case X86_INS_ADCX: case X86_INS_ADOX: {
            // ADX: unsigned add with carry-in/out through CF (adcx) or OF (adox) only; every other
            // flag is preserved. 32-bit destinations are zero-extended.
            const char* fl = in.id == X86_INS_ADCX ? "cf" : "of";
            const std::string a = F.t(), b = F.t(), r = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ", " << b << " = " << readOp(F, in, ops[1]) << ";\n";
            if (bits == 64)
                o << "  __uint128_t _s = (__uint128_t)" << a << " + " << b << " + " << fl << ";\n"
                  << "  uint64_t " << r << " = (uint64_t)_s; " << fl << " = (uint8_t)(_s >> 64);\n";
            else
                o << "  uint64_t _s = (" << a << " & 0xffffffffull) + (" << b << " & 0xffffffffull) + " << fl << ";\n"
                  << "  uint64_t " << r << " = _s & 0xffffffffull; " << fl << " = (uint8_t)(_s >> 32);\n";
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_LAHF:
            o << "  rax = (rax & ~0xff00ull) | ((uint64_t)((sf << 7) | (zf << 6) | (af << 4) | (pf << 2) | 2u | cf) << 8);\n";
            return true;
        case X86_INS_SAHF:
            o << "  { uint64_t _h = (rax >> 8) & 0xff; sf = (_h >> 7) & 1; zf = (_h >> 6) & 1; af = (_h >> 4) & 1; pf = (_h >> 2) & 1; cf = _h & 1; }\n";
            return true;
        case X86_INS_PUSHFQ: case X86_INS_PUSHF: {
            // Image: status flags + DF from the locals, every other bit from c->rflags_other; RF and VM
            // read as 0 in the pushed image. 66-prefixed pushf pushes the low 16 bits (rsp -= 2).
            const int n = in.id == X86_INS_PUSHF ? 2 : 8;
            const std::string v = F.t();
            o << "  uint64_t " << v << " = (c->rflags_other & ~0x30CD5ull) | 2u | (uint64_t)cf | ((uint64_t)pf << 2) | ((uint64_t)af << 4) | ((uint64_t)zf << 6) | ((uint64_t)sf << 7) | ((uint64_t)df << 10) | ((uint64_t)of << 11);\n"
              << "  rsp -= " << n << "; " << (F.stackPrivate ? "SWR" : "WR") << n * 8 << "(rsp, " << v << ");\n";
            return true;
        }
        case X86_INS_POPFQ: case X86_INS_POPF: {
            // CPL 3, IOPL 0: CF PF AF ZF SF DF OF, NT, AC, ID are loaded; IF, IOPL, VIF, VIP, VM keep their
            // values; RF is cleared. TF (single-step) and AC (alignment checking) cannot be honoured by
            // recompiled code, so a popf that sets either is a loud runtime trap (never silently ignored).
            const int n = in.id == X86_INS_POPF ? 2 : 8;
            const std::string v = F.t();
            o << "  uint64_t " << v << " = " << (F.stackPrivate ? "SRD" : "RD") << n * 8 << "(rsp);\n";
            if (n == 2) o << "  " << v << " |= c->rflags_other & ~0xffffull;\n";
            o << "  if (" << v << " & 0x40100ull) { c->last_pc = " << hx(in.addr) << "; ";
            spill(F);
            o << "  recomp_trap(c, " << hx(in.addr) << ", \"popf sets TF (single-step) or AC (alignment check): not supported by recompiled code\"); }\n"
              << "  rsp += " << n << ";\n"
              << "  cf = " << v << " & 1; pf = (" << v << " >> 2) & 1; af = (" << v << " >> 4) & 1; zf = (" << v << " >> 6) & 1; sf = (" << v << " >> 7) & 1; df = (" << v << " >> 10) & 1; of = (" << v << " >> 11) & 1;\n"
              << "  c->rflags_other = (c->rflags_other & ~0x254100ull) | (" << v << " & 0x244000ull) | 2u;\n";
            return true;
        }
        case X86_INS_ENTER: {
            // ENTER size, level (64-bit operand size): push rbp; frame = rsp; for level > 1 copy
            // level-1 outer frame pointers from [rbp-8*i] and push frame; rbp = frame; rsp -= size.
            const int64_t size = ops[0].imm & 0xffff, level = ops[1].imm & 31;
            const char* W = F.stackPrivate ? "SWR64" : "WR64";
            const char* Rd = F.stackPrivate ? "SRD64" : "RD64";
            o << "  { rsp -= 8; " << W << "(rsp, rbp); uint64_t _fr = rsp;\n";
            if (level > 0) {
                o << "    for (int _i = 1; _i < " << level << "; ++_i) { uint64_t _p = " << Rd << "(rbp - 8ull * (uint64_t)_i); rsp -= 8; " << W << "(rsp, _p); }\n"
                  << "    rsp -= 8; " << W << "(rsp, _fr);\n";
            }
            o << "    rbp = _fr; rsp -= " << size << "ull; }\n";
            return true;
        }
        case X86_INS_IMUL: {
            if (ops.size() == 1) {
                const std::string a = F.t();
                o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n";
                if (bits == 64) {
                    o << "  { __int128 _p = (__int128)(int64_t)rax * (__int128)SX(" << a << ",64);\n"
                      << "    rax = (uint64_t)_p; rdx = (uint64_t)(_p >> 64);\n"
                      << "    cf = of = ((__int128)(int64_t)rax != _p); }\n";
                } else if (bits == 8) {
                    o << "  { int64_t _p = (int64_t)SX(rax & 0xff, 8) * SX(" << a << ", 8);\n"
                      << "    rax = (rax & ~0xffffull) | ((uint64_t)_p & 0xffff); cf = of = (SX((uint64_t)_p & 0xff, 8) != _p); }\n";
                } else {
                    o << "  { int64_t _p = (int64_t)SX(rax & " << M << "," << bits << ") * SX(" << a << "," << bits << ");\n"
                      << "    uint64_t _lo = (uint64_t)_p & " << M << ", _hi = ((uint64_t)_p >> " << bits << ") & " << M << ";\n";
                    o << "    rax = " << (bits == 32 ? "_lo" : "(rax & ~" + M + ") | _lo") << "; rdx = " << (bits == 32 ? "_hi" : "(rdx & ~" + M + ") | _hi") << ";\n"
                      << "    cf = of = (SX(_lo," << bits << ") != _p); }\n";
                }
                return true;
            }
            const Operand& src1 = ops.size() == 3 ? ops[1] : ops[0];
            const Operand& src2 = ops.size() == 3 ? ops[2] : ops[1];
            const std::string a = F.t(), b = F.t(), r = F.t();
            o << "  int64_t " << a << " = SX(" << readOp(F, in, src1) << "," << src1.size * 8 << ");\n"
              << "  int64_t " << b << " = SX(" << readOp(F, in, src2) << "," << src2.size * 8 << ");\n";
            if (bits == 64) {
                o << "  __int128 _w = (__int128)" << a << " * (__int128)" << b << ";\n"
                  << "  uint64_t " << r << " = (uint64_t)_w;\n"
                  << "  cf = of = ((__int128)(int64_t)" << r << " != _w);\n";
            } else {
                o << "  int64_t _w = " << a << " * " << b << ";\n"
                  << "  uint64_t " << r << " = (uint64_t)_w & " << M << ";\n"
                  << "  cf = of = (SX(" << r << "," << bits << ") != _w);\n";
            }
            emitSZP(F, r, bits);
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_MUL: {
            const std::string a = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n";
            if (bits == 64)
                o << "  { __uint128_t _p = (__uint128_t)rax * (__uint128_t)" << a << ";\n"
                  << "    rax = (uint64_t)_p; rdx = (uint64_t)(_p >> 64); cf = of = (rdx != 0); }\n";
            else if (bits == 32)
                o << "  { uint64_t _p = (uint64_t)(uint32_t)rax * (uint64_t)(uint32_t)" << a << ";\n"
                  << "    rax = _p & 0xffffffffull; rdx = (_p >> 32) & 0xffffffffull; cf = of = (rdx != 0); }\n";
            else if (bits == 16)
                o << "  { uint32_t _p = (uint32_t)(uint16_t)rax * (uint32_t)(uint16_t)" << a << ";\n"
                  << "    rax = (rax & ~0xffffull) | (_p & 0xffff); rdx = (rdx & ~0xffffull) | ((_p >> 16) & 0xffff); cf = of = ((_p >> 16) != 0); }\n";
            else
                o << "  { uint16_t _p = (uint16_t)(uint8_t)rax * (uint16_t)(uint8_t)" << a << ";\n"
                  << "    rax = (rax & ~0xffffull) | _p; cf = of = ((_p >> 8) != 0); }\n";
            return true;
        }
        case X86_INS_DIV: case X86_INS_IDIV: {
            // #DE on a zero divisor or a quotient that does not fit: delivered precisely (state
            // before the instruction) through emitFault; the checks run before any register write.
            const bool sg = in.id == X86_INS_IDIV;
            const std::string a = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  if (" << a << " == 0) ";
            emitFault(F, in, "RECOMP_EXC_DE");
            if (bits == 64) {
                if (sg) {
                    o << "  { __int128 _n = (__int128)(((__uint128_t)rdx << 64) | (__uint128_t)rax);\n"
                      << "    if ((int64_t)" << a << " == -1 && rdx == 0x8000000000000000ull && rax == 0) ";
                    emitFault(F, in, "RECOMP_EXC_DE");
                    o << "    __int128 _q = _n / (int64_t)" << a << ", _r = _n % (int64_t)" << a << ";\n"
                      << "    if (_q > (__int128)INT64_MAX || _q < (__int128)INT64_MIN) ";
                    emitFault(F, in, "RECOMP_EXC_DE");
                    o << "    rax = (uint64_t)_q; rdx = (uint64_t)_r; }\n";
                } else {
                    o << "  { __uint128_t _n = ((__uint128_t)rdx << 64) | rax;\n"
                      << "    if (rdx >= " << a << ") ";  // quotient >= 2^64
                    emitFault(F, in, "RECOMP_EXC_DE");
                    o << "    __uint128_t _q = _n / " << a << ", _r = _n % " << a << ";\n"
                      << "    rax = (uint64_t)_q; rdx = (uint64_t)_r; }\n";
                }
            } else if (bits == 32) {
                if (sg) {
                    o << "  { int64_t _n = (int64_t)(((uint64_t)(uint32_t)rdx << 32) | (uint32_t)rax); int32_t _d = (int32_t)(uint32_t)" << a << ";\n"
                      << "    if (_d == -1 && _n == INT64_MIN) ";
                    emitFault(F, in, "RECOMP_EXC_DE");
                    o << "    int64_t _q = _n / _d; if (_q > INT32_MAX || _q < INT32_MIN) ";
                    emitFault(F, in, "RECOMP_EXC_DE");
                    o << "    rax = (uint64_t)(uint32_t)_q; rdx = (uint64_t)(uint32_t)(int32_t)(_n % _d); }\n";
                } else {
                    o << "  { uint64_t _n = ((uint64_t)(uint32_t)rdx << 32) | (uint32_t)rax; uint32_t _d = (uint32_t)" << a << ";\n"
                      << "    uint64_t _q = _n / _d; if (_q > UINT32_MAX) ";
                    emitFault(F, in, "RECOMP_EXC_DE");
                    o << "    rax = (uint64_t)(uint32_t)_q; rdx = (uint64_t)(uint32_t)(_n % _d); }\n";
                }
            } else {
                liftDiv816(F, in, sg, a);
            }
            return true;
        }
        case X86_INS_SETA: case X86_INS_SETAE: case X86_INS_SETB: case X86_INS_SETBE: case X86_INS_SETE:
        case X86_INS_SETNE: case X86_INS_SETG: case X86_INS_SETGE: case X86_INS_SETL: case X86_INS_SETLE:
        case X86_INS_SETO: case X86_INS_SETNO: case X86_INS_SETP: case X86_INS_SETNP: case X86_INS_SETS: case X86_INS_SETNS: {
            writeOp(F, in, ops[0], std::string("(uint64_t)") + condExpr(in.id));
            return true;
        }
        case X86_INS_CMOVA: case X86_INS_CMOVAE: case X86_INS_CMOVB: case X86_INS_CMOVBE: case X86_INS_CMOVE:
        case X86_INS_CMOVNE: case X86_INS_CMOVG: case X86_INS_CMOVGE: case X86_INS_CMOVL: case X86_INS_CMOVLE:
        case X86_INS_CMOVO: case X86_INS_CMOVNO: case X86_INS_CMOVP: case X86_INS_CMOVNP: case X86_INS_CMOVS: case X86_INS_CMOVNS: {
            // A 32-bit cmov always writes (zero-extending) even when the condition is false.
            const std::string v = F.t();
            o << "  uint64_t " << v << " = " << condExpr(in.id) << " ? (" << readOp(F, in, ops[1]) << ") : (" << readReg(ops[0].reg) << ");\n";
            writeOp(F, in, ops[0], v);
            return true;
        }
        case X86_INS_BT: case X86_INS_BTS: case X86_INS_BTR: case X86_INS_BTC: {
            if (ops[0].kind == OpKind::Mem && ops[1].kind == OpKind::Reg) {
                emitBitString(F, in, false);
                return true;
            }
            const std::string a = F.t(), b = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[0]) << ";\n"
              << "  unsigned " << b << " = (unsigned)((" << readOp(F, in, ops[1]) << ") & " << (bits == 64 ? "0x3f" : bits == 32 ? "0x1f" : "0xf") << ");\n"
              << "  cf = (uint8_t)((" << a << " >> " << b << ") & 1);\n";
            if (in.id != X86_INS_BT) {
                const char* op = in.id == X86_INS_BTS ? "|" : in.id == X86_INS_BTR ? "& ~" : "^";
                o << "  " << a << " = (" << a << " " << op << " (1ull << " << b << ")) & " << M << ";\n";
                writeOp(F, in, ops[0], a);
            }
            return true;
        }
        case X86_INS_BSF: case X86_INS_BSR: case X86_INS_TZCNT: case X86_INS_LZCNT: case X86_INS_POPCNT: {
            const std::string a = F.t(), r = F.t();
            o << "  uint64_t " << a << " = " << readOp(F, in, ops[1]) << ";\n  uint64_t " << r << " = 0;\n";
            if (in.id == X86_INS_POPCNT) {
                o << "  " << r << " = (uint64_t)__builtin_popcountll(" << a << ");\n  cf = of = sf = af = pf = 0; zf = (" << a << " == 0);\n";
            } else if (in.id == X86_INS_BSF || in.id == X86_INS_TZCNT) {
                o << "  zf = (" << a << " == 0);\n"
                  << "  if (" << a << ") " << r << " = (uint64_t)__builtin_ctzll(" << a << ");\n";
                if (in.id == X86_INS_TZCNT) o << "  else " << r << " = " << bits << "; cf = (" << a << " == 0);\n";
                else o << "  else { " << r << " = " << readOp(F, in, ops[0]) << "; }\n";
            } else {
                o << "  zf = (" << a << " == 0);\n"
                  << "  if (" << a << ") " << r << " = " << (in.id == X86_INS_BSR ? std::to_string(bits - 1) + " - (uint64_t)__builtin_clzll(" + a + " << (64 - " + std::to_string(bits) + "))"
                                                                                  : "(uint64_t)__builtin_clzll(" + a + " << (64 - " + std::to_string(bits) + "))")
                  << ";\n";
                if (in.id == X86_INS_LZCNT) o << "  else " << r << " = " << bits << "; cf = (" << a << " == 0);\n";
                else o << "  else { " << r << " = " << readOp(F, in, ops[0]) << "; }\n";
            }
            if (in.id == X86_INS_TZCNT || in.id == X86_INS_LZCNT) o << "  zf = (" << r << " == 0);\n";
            if (in.id != X86_INS_POPCNT) o << "  if (!(" << a << " == 0) || " << (in.id == X86_INS_TZCNT || in.id == X86_INS_LZCNT ? 1 : 0) << ") ";
            writeOp(F, in, ops[0], r);
            return true;
        }
        case X86_INS_CMPXCHG: {
            const std::string want = bits == 64 ? "rax" : "(rax & " + M + ")";
            const std::string d = F.t(), s = F.t();
            o << "  uint64_t " << d << " = " << want << ", " << s << " = " << readOp(F, in, ops[1]) << ";\n";
            if (ops[0].kind == OpKind::Mem) {
                const std::string a = memAddr(F, in, ops[0].mem);
                o << "  { uint" << bits << "_t _e = (uint" << bits << "_t)" << d << ", _n = (uint" << bits << "_t)" << s << ";\n"
                  << "    _Bool _ok = recomp_cas" << bits << "(c, " << a << ", &_e, _n);\n"
                  << "    zf = _ok; if (!_ok) rax = " << (bits == 64 ? "(uint64_t)_e" : bits == 32 ? "(uint64_t)_e" : "(rax & ~" + M + ") | _e") << ";\n"
                  << "    { uint64_t _r = (" << d << " - (uint64_t)_e) & " << M << "; cf = (" << d << " < (uint64_t)_e); sf = MSB(_r," << bits << "); pf = PARITY(_r); af = ((" << d << " ^ (uint64_t)_e ^ _r) >> 4) & 1;\n"
                  << "      of = ((MSB(" << d << "," << bits << ") != MSB((uint64_t)_e," << bits << ")) && (MSB(_r," << bits << ") != MSB(" << d << "," << bits << "))); } }\n"
                  << "  RECOMP_LOCK_FENCE();\n";
            } else {
                // Register destination: flags of CMP acc,dest; equal -> dest = src, else acc = dest.
                // The destination is always written back (a 32-bit one is zero-extended either way);
                // the accumulator only on failure (SDM CMPXCHG operation; matches the goldens).
                const std::string dv = F.t();
                o << "  uint64_t " << dv << " = " << readOp(F, in, ops[0]) << ";\n"
                  << "  { uint64_t _r = (" << d << " - " << dv << ") & " << M << "; cf = (" << d << " < " << dv << "); sf = MSB(_r," << bits << "); pf = PARITY(_r); af = ((" << d << " ^ " << dv << " ^ _r) >> 4) & 1;\n"
                  << "    of = ((MSB(" << d << "," << bits << ") != MSB(" << dv << "," << bits << ")) && (MSB(_r," << bits << ") != MSB(" << d << "," << bits << "))); zf = (_r == 0); }\n";
                const std::string nv = F.t();
                o << "  uint64_t " << nv << " = zf ? " << s << " : " << dv << ";\n";
                writeOp(F, in, ops[0], nv);
                o << "  if (!zf) {\n";
                writeReg(F, RegRef{RAX, static_cast<uint8_t>(bits / 8), false}, dv);
                o << "  }\n";
            }
            return true;
        }
        case X86_INS_XADD: {
            if (ops[0].kind != OpKind::Mem) {
                // xadd dest, src (registers): temp = dest + src; src = dest; dest = temp (dest wins when
                // both name the same register). Flags of the addition.
                const std::string dv = F.t(), sv = F.t(), r = F.t();
                o << "  uint64_t " << dv << " = " << readOp(F, in, ops[0]) << ", " << sv << " = " << readOp(F, in, ops[1]) << ";\n"
                  << "  uint64_t " << r << " = (" << dv << " + " << sv << ") & " << M << ";\n"
                  << "  cf = (" << r << " < " << dv << "); of = ((MSB(" << dv << "," << bits << ") == MSB(" << sv << "," << bits << ")) && (MSB(" << r << "," << bits << ") != MSB(" << dv << "," << bits << ")));\n"
                  << "  af = ((" << dv << " ^ " << sv << " ^ " << r << ") >> 4) & 1;\n";
                emitSZP(F, r, bits);
                writeOp(F, in, ops[1], dv);
                writeOp(F, in, ops[0], r);
                return true;
            }
            const std::string a = memAddr(F, in, ops[0].mem), s = F.t(), old = F.t();
            o << "  uint64_t " << s << " = " << readOp(F, in, ops[1]) << ";\n"
              << "  uint64_t " << old << " = (uint64_t)recomp_xadd" << bits << "(c, " << a << ", (uint" << bits << "_t)" << s << ");\n"
              << "  RECOMP_LOCK_FENCE();\n";
            writeOp(F, in, ops[1], old);
            {
                const std::string r = F.t();
                o << "  uint64_t " << r << " = (" << old << " + " << s << ") & " << M << ";\n"
                  << "  cf = (" << r << " < " << old << "); of = ((MSB(" << old << "," << bits << ") == MSB(" << s << "," << bits << ")) && (MSB(" << r << "," << bits << ") != MSB(" << old << "," << bits << ")));\n"
                  << "  af = ((" << old << " ^ " << s << " ^ " << r << ") >> 4) & 1;\n";
                emitSZP(F, r, bits);
            }
            return true;
        }
        case X86_INS_MFENCE: case X86_INS_LFENCE: case X86_INS_SFENCE:
            o << "  __atomic_thread_fence(__ATOMIC_SEQ_CST);\n";
            return true;
        case X86_INS_SYSCALL:
            o << "  c->last_pc = " << hx(in.addr) << ";\n";
            spill(F);
            o << "  recomp_syscall(c, " << ga(in.addr) << ");\n";  // runtime address: rcx = it + 2
            fill(F);
            return true;
        case X86_INS_INT: {
            // Software interrupt (PS5 `int 0x41`/`int 0x45` debug-assert breaks): a precise guest
            // exception through the runtime, see recomp_rt_int in recomp_rt.h. Falls through when the
            // guest handler resumes after the instruction.
            const unsigned n = static_cast<unsigned>(in.ops.at(0).imm) & 0xff;
            if (n == 0x80) {
                F.fail(in.addr, "int 0x80 (FreeBSD ia32 syscall gate) has no defined PS5 64-bit semantics: not lifted");
                o << "  recomp_trap(c, " << hx(in.addr) << ", \"int 0x80\");\n";
                return false;
            }
            o << "  c->last_pc = " << hx(in.addr) << ";\n";
            spill(F);
            o << "  if (!recomp_rt_int(" << hx(n) << ", c, " << ga(in.addr) << ")) { RECOMP_TAIL(recomp_resume(c)(c)); }\n";
            fill(F);
            return true;
        }
        case X86_INS_UD2: case X86_INS_INT3: case X86_INS_HLT:
            // ud2 -> #UD, int3 -> #BP, hlt at CPL3 -> #GP(0): guest exceptions, not host aborts. #UD and #GP
            // are faults (rip = the instruction); #BP is a trap (rip = the next instruction).
            emitFault(F, in, in.id == X86_INS_UD2 ? "RECOMP_EXC_UD" : in.id == X86_INS_INT3 ? "RECOMP_EXC_BP" : "RECOMP_EXC_GP", "0",
                      in.id == X86_INS_INT3);
            return false;
        case X86_INS_CLI: case X86_INS_STI:
        case X86_INS_IN: case X86_INS_INSB: case X86_INS_INSW: case X86_INS_INSD:
        case X86_INS_OUT: case X86_INS_OUTSB: case X86_INS_OUTSW: case X86_INS_OUTSD:
        case X86_INS_IRET: case X86_INS_IRETD: case X86_INS_IRETQ:
        case X86_INS_RETF: case X86_INS_RETFQ:
            // User-mode PS5 code cannot change IF, access I/O ports, or return
            // through an interrupt/far frame.  All of these fault with #GP(0).
            // Keep the exception precise and terminal; never turn them into a
            // host no-op that would hide a bad guest control transfer.
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            return false;
        default:
            switch (liftExt(F, in)) {
                case Ext::Continue: return true;
                case Ext::Terminate: return false;
                case Ext::NotMine: break;
            }
            F.fail(in.addr, "unlifted instruction: " + in.text());
            o << "  recomp_trap(c, " << hx(in.addr) << ", \"unlifted: " << in.mnem << "\");\n";
            return false;
    }
}

// ---- control flow ---------------------------------------------------------

void emitCall(Fn& F, const Insn& in, const std::string& targetExpr, bool direct, uint64_t directTarget) {
    std::ostream& o = F.o();
    const std::string tv = "_tgt_" + std::to_string(F.tmp++);
    o << "  uint64_t " << tv << " = " << targetExpr << "; (void)" << tv << ";\n";
    o << "  rsp -= 8; SWR64(rsp, " << ga(in.next()) << ");\n"
      << "  c->last_pc = " << hx(in.addr) << ";\n";
    spill(F);
    // A direct callee reads its module's bias from the context at entry. Re-publish this function's
    // own rb first: an earlier callee may have left the context naming another module (an indirect
    // tail transfer through recomp_resolve sets the target's bias and nothing restores it).
    if (direct && F.prog->isFunctionEntry(directTarget))
        o << "  c->module_load_bias = rb; c->module_load_bias_valid = 1;\n"
          << "  " << fname(F.symbolPrefix, directTarget) << "(c);\n";
    else
        o << "  recomp_call_indirect(c, " << tv << ", " << hx(in.addr) << ");\n";
    // Non-local transfer in flight (exception resume / longjmp, recomp_rt.h): this native frame returns unless its
    // guest frame is the target (post-call rsp == target rsp); then a plain return address continues here, anything
    // else (a landing pad) is entered through recomp_unwind_land. The guest state is already in the context.
    // A call that passes stack arguments has DW_CFA_GNU_args_size bytes that the unwinder pops before the landing
    // pad, so its guest frame post-call rsp is rsp + 8 + args (ps5link .csargs.txt).
    const uint64_t stackArgs = F.prog->callArgsAt(in.addr);
    o << "  if (__builtin_expect(c->module_context_reserved != 0, 0)) {\n"
      << "    if (c->module_context_reserved != rsp + 8";
    if (stackArgs) o << " + " << stackArgs << "ull";
    o << ") return;\n"
      << "    c->module_context_reserved = 0; goto L_unwind_land;\n"
      << "  }\n";
    fill(F);
}

void emitTail(Fn& F, const Insn& in, const std::string& targetExpr, bool direct, uint64_t directTarget) {
    std::ostream& o = F.o();
    const std::string tv = "_tgt_" + std::to_string(F.tmp++);
    o << "  { uint64_t " << tv << " = " << targetExpr << "; (void)" << tv << ";\n";
    o << "  c->last_pc = " << hx(in.addr) << ";\n";
    spill(F);
    if (direct && F.prog->isFunctionEntry(directTarget))
        o << "  c->module_load_bias = rb; c->module_load_bias_valid = 1;\n"
          << "  RECOMP_TAIL(" << fname(F.symbolPrefix, directTarget) << "(c)); }\n";
    else
        o << "  RECOMP_TAIL(recomp_resolve(c, " << tv << ", " << hx(in.addr) << ")(c)); }\n";
}

// ---- stack escape analysis (TSO fast path soundness) -------------------------

bool isMovRbpRsp(const Insn& I) {
    return I.id == X86_INS_MOV && I.ops.size() == 2 && I.ops[0].kind == OpKind::Reg && I.ops[0].reg.idx == RBP && I.ops[0].reg.size == 8 &&
           I.ops[1].kind == OpKind::Reg && I.ops[1].reg.idx == RSP;
}

// Any write to rbp other than the frame setup (mov rbp,rsp) and restore (pop rbp, leave).
bool clobbersFramePointer(const Function& f) {
    for (const auto& [a, I] : f.insns) {
        if (isMovRbpRsp(I) || I.id == X86_INS_POP || I.id == X86_INS_LEAVE || I.id == X86_INS_PUSH || I.id == X86_INS_CMP ||
            I.id == X86_INS_TEST || I.id == X86_INS_BT)
            continue;
        for (size_t k = 0; k < I.ops.size(); ++k) {
            const Operand& op = I.ops[k];
            if (op.kind != OpKind::Reg || op.reg.idx != RBP) continue;
            const bool writesSrcToo = I.id == X86_INS_XCHG || I.id == X86_INS_XADD || I.id == X86_INS_CMPXCHG;
            if (k == 0 || writesSrcToo) return true;
        }
    }
    return false;
}

// Does a stack address leave the stack-pointer registers {rsp, rbp-as-frame-pointer}?
// rbp counts as a stack pointer if the function ever does `mov rbp, rsp` and never
// clobbers rbp otherwise (covers shrink-wrapped prologues too).
bool stackAddressEscapes(const Function& f, uint64_t* where) {
    bool rbpIsStack = false;
    for (const auto& [a, I] : f.insns)
        if (isMovRbpRsp(I) || I.id == X86_INS_ENTER) rbpIsStack = true;  // enter sets rbp to the new frame
    if (rbpIsStack && clobbersFramePointer(f)) rbpIsStack = false;
    auto sp = [&](int8_t r) { return r == RSP || (rbpIsStack && r == RBP); };
    for (const auto& [a, I] : f.insns) {
        const bool dstIsSp = !I.ops.empty() && I.ops[0].kind == OpKind::Reg && sp(I.ops[0].reg.idx) && I.ops[0].reg.size == 8;
        if (I.id == X86_INS_LEA) {
            const MemRef& m = I.ops[1].mem;
            if ((sp(m.base) || sp(m.index)) && !dstIsSp) { *where = a; return true; }
            continue;
        }
        if (I.id == X86_INS_CMP || I.id == X86_INS_TEST) continue;
        if (I.id == X86_INS_PUSH && I.ops.size() == 1 && I.ops[0].kind == OpKind::Reg && I.ops[0].reg.idx == RBP) continue;  // saves the caller's rbp
        for (size_t k = 0; k < I.ops.size(); ++k) {
            const Operand& op = I.ops[k];
            if (op.kind == OpKind::Mem && op.mem.index != GREG_NONE && sp(op.mem.index)) { *where = a; return true; }
            if (op.kind != OpKind::Reg || !sp(op.reg.idx)) continue;
            if (k == 0 && dstIsSp) continue;  // updates a stack pointer in place (sub rsp, and rsp, pop rbp, ...)
            if (k > 0 && dstIsSp && I.id != X86_INS_XCHG && I.id != X86_INS_XADD && I.id != X86_INS_CMPXCHG) continue;  // mov rsp, rbp / add rsp, rbp
            *where = a;
            return true;
        }
    }
    return false;
}

void emitFunction(Fn& F) {
    std::ostream& o = F.o();
    const Function& f = *F.f;

    // Frame-pointer detection for the stack-access fast path.
    {
        auto it = f.insns.find(f.entry);
        int n = 0;
        bool sawPush = false;
        while (it != f.insns.end() && n < 4) {
            const Insn& I = it->second;
            if (I.id == X86_INS_PUSH && I.ops.size() == 1 && I.ops[0].kind == OpKind::Reg && I.ops[0].reg.idx == RBP) sawPush = true;
            else if (sawPush && isMovRbpRsp(I)) {
                F.rbpFrame = true;
                break;
            } else if (I.id != X86_INS_ENDBR64 && I.id != X86_INS_NOP)
                break;
            ++it;
            ++n;
        }
    }
    // The fast path is only sound for thread-private stack slots (RC-MEM-TSO):
    //  * rbp must stay the frame pointer: any other write to rbp disables it;
    //  * if a stack address escapes this function's stack-pointer registers
    //    (lea r,[rsp+X]; mov r,rsp; push rsp; ...), another thread may access the
    //    frame, so every stack access keeps its barrier.
    if (F.rbpFrame && clobbersFramePointer(f)) F.rbpFrame = false;
    if (uint64_t where = 0; stackAddressEscapes(f, &where)) {
        F.stackPrivate = false;
        o << "/* stack address escapes at 0x" << std::hex << where << std::dec << ": stack accesses keep TSO barriers */\n";
    }

    // `mov rsp, [m]`: the function switches to a stack pointer it loaded (jumpto / longjmp / swapcontext)
    for (const auto& [ia, I] : f.insns)
        if (I.id == X86_INS_MOV && I.ops.size() == 2 && I.ops[0].kind == OpKind::Reg && I.ops[0].reg.idx == RSP && I.ops[0].reg.size == 8 &&
            I.ops[1].kind == OpKind::Mem) {
            F.nonLocal = true;
            o << "/* rsp loaded from memory at 0x" << std::hex << ia << std::dec << ": ret / indirect jmp are non-local transfers */\n";
            break;
        }

    simdScan(F);
    o << "/* " << f.name << " @ " << std::hex << f.entry << std::dec << " */\n"
      << "void " << fname(F.symbolPrefix, f.entry) << "(RecompCtx* c) {\n";
    for (int i = 0; i < 16; ++i) o << "  uint64_t " << R(i) << " = c->r[" << i << "];\n";
    o << "  uint8_t cf=c->cf, pf=c->pf, af=c->af, zf=c->zf, sf=c->sf, of=c->of, df=c->df;\n"
      << "  const uint64_t rb = recomp_ctx_load_bias(c); (void)rb;\n"
      << "  (void)af; (void)df; (void)pf;\n";
    simdPrologue(F);

    /* An indirect guest pointer may legally name a basic-block entry inside
     * this function (the libc copy helpers use such interior entry points).
     * Runtime lookup returns this containing function and records the exact
     * guest address in the private dispatch marker.  Locals are restored
     * above, so jumping to the label is equivalent to entering the original
     * x86 block with the spilled architectural state. */
    o << "  const uint64_t _dispatch_pc = c->dispatch_pc; c->dispatch_pc = 0;\n";
    for (const auto& [alias, owner] : F.prog->entryAliases()) {
        if (owner != f.entry || alias == f.entry || !f.insns.count(alias)) continue;
        o << "  if (_dispatch_pc == " << hx(alias) << ") goto " << lbl(alias) << ";\n";
    }

    // Blocks are stored in address order, but a discovered function can have
    // an entry block at a higher address than another reachable block (for
    // example after a backward branch or a shared tail). Start at the
    // declared entry; falling through the first map element executes the
    // wrong guest instructions and can corrupt argument-dependent state.
    o << "  goto " << lbl(f.entry) << ";\n";

    // Non-local transfer landing (recomp_rt.h): the post-call check of the frame whose post-call rsp is the target
    // comes here. The guest state is in the context; the target pc is a return address of one of this function's
    // calls (longjmp to a setjmp caller), one of its landing pads (an alias), or anything else (recomp_unwind_land).
    {
        std::vector<uint64_t> lands;
        bool calls = false;
        for (const auto& [ia, I] : f.insns)
            if (isCall(I) && !(I.ops.size() == 1 && I.ops[0].kind == OpKind::Imm && static_cast<uint64_t>(I.ops[0].imm) == I.next())) {
                calls = true;
                if (f.insns.count(I.next())) lands.push_back(I.next());
            }
        if (calls) {
            for (const auto& [alias, owner] : F.prog->entryAliases())
                if (owner == f.entry && alias != f.entry && f.insns.count(alias)) lands.push_back(alias);
            std::sort(lands.begin(), lands.end());
            lands.erase(std::unique(lands.begin(), lands.end()), lands.end());
            o << " L_unwind_land: ;\n";
            fill(F);
            o << "  { const uint64_t _ul = c->dispatch_pc; c->dispatch_pc = 0;\n    switch (_ul - rb) {\n";
            for (uint64_t t : lands) o << "      case " << hx(t) << ": goto " << lbl(t) << ";\n";
            o << "      default: break;\n    }\n    c->dispatch_pc = _ul;\n";
            spill(F);
            o << "    RECOMP_TAIL(recomp_unwind_land(c, " << hx(f.entry) << ")(c)); }\n";
        }
    }

    for (const auto& [start, b] : f.blocks) {
        o << " " << lbl(start) << ": ;\n";
        for (size_t i = 0; i < b.insnAddrs.size(); ++i) {
            const uint64_t a = b.insnAddrs[i];
            const Insn& in = f.insns.at(a);
            const bool last = i + 1 == b.insnAddrs.size();

            if (isCall(in) && in.ops[0].kind == OpKind::Imm && static_cast<uint64_t>(in.ops[0].imm) == in.next()) {
                // call to the next instruction (PC materialisation): push the guest return address
                // and fall through; it is not a call.
                o << "  rsp -= 8; " << (F.stackPrivate ? "SWR64" : "WR64") << "(rsp, " << ga(in.next()) << ");\n";
                if (last) {
                    if (f.fallTail.count(a)) { emitTail(F, in, ga(in.next()), true, in.next()); break; }
                    o << "  goto " << lbl(in.next()) << ";\n";
                }
                continue;
            }
            if (isCall(in)) {
                const Operand& t = in.ops[0];
                if (t.kind == OpKind::Imm) emitCall(F, in, ga(static_cast<uint64_t>(t.imm)), true, static_cast<uint64_t>(t.imm));
                else emitCall(F, in, readOp(F, in, t), false, 0);
                if (last && f.fallTail.count(a)) { emitTail(F, in, ga(in.next()), true, in.next()); break; }
                if (last) o << "  goto " << lbl(in.next()) << ";\n";
                continue;
            }
            if (isRet(in)) {
                o << "  { uint64_t _ra = SRD64(rsp); rsp += 8; (void)_ra;\n";
                if (in.ops.size() == 1 && in.ops[0].kind == OpKind::Imm) o << "    rsp += " << static_cast<uint64_t>(in.ops[0].imm) << "ull;\n";
                if (F.nonLocal) o << "    c->dispatch_pc = _ra; c->module_context_reserved = rsp;  /* non-local transfer (recomp_rt.h) */\n";
                o << "  }\n";
                spill(F);
                o << "  return;\n";
                break;
            }
            if (isCondJump(in)) {
                const uint64_t t = static_cast<uint64_t>(in.ops[0].imm);
                if (in.id == X86_INS_JRCXZ || in.id == X86_INS_JECXZ) {
                    o << "  if ((" << (in.id == X86_INS_JRCXZ ? "rcx" : "(rcx & 0xffffffffull)") << ") == 0) ";
                } else if ((in.id == X86_INS_LOOP || in.id == X86_INS_LOOPE || in.id == X86_INS_LOOPNE) && in.addr32) {
                    F.fail(in.addr, "LOOP with an address-size prefix (ECX counter) is not lifted: " + in.text());
                    o << "  if (0) ";
                } else if (in.id == X86_INS_LOOP || in.id == X86_INS_LOOPE || in.id == X86_INS_LOOPNE) {
                    o << "  rcx -= 1;\n  if (rcx != 0" << (in.id == X86_INS_LOOPE ? " && zf" : in.id == X86_INS_LOOPNE ? " && !zf" : "") << ") ";
                } else {
                    o << "  if " << condExpr(in.id) << " ";
                }
                if (f.tailCalls.count(a)) {
                    o << "{\n  ";
                    emitTail(F, in, ga(t), true, t);
                    o << "  }\n";
                } else {
                    o << "goto " << lbl(t) << ";\n";
                }
                if (last) {
                    if (f.fallTail.count(a)) emitTail(F, in, ga(in.next()), true, in.next());
                    else o << "  goto " << lbl(in.next()) << ";\n";
                }
                continue;
            }
            if (isUncondJump(in)) {
                const Operand& t = in.ops[0];
                if (t.kind == OpKind::Imm) {
                    const uint64_t d = static_cast<uint64_t>(t.imm);
                    if (f.tailCalls.count(a)) emitTail(F, in, ga(d), true, d);
                    else o << "  goto " << lbl(d) << ";\n";
                } else if (auto jt = f.jumpTables.find(a); jt != f.jumpTables.end()) {
                    const std::string tv = F.t();
                    o << "  uint64_t " << tv << " = " << readOp(F, in, t) << ";\n  switch (" << tv << " - rb) {\n";
                    std::vector<uint64_t> seen;
                    for (uint64_t d : jt->second.targets) {
                        if (std::find(seen.begin(), seen.end(), d) != seen.end()) continue;
                        seen.push_back(d);
                        o << "    case " << hx(d) << ": goto " << lbl(d) << ";\n";
                    }
                    // Not a table entry: x86 `jmp` semantics through the function table, as for an
                    // unresolved indirect jmp (a function entry is a tail call, anything else aborts
                    // loudly in recomp_resolve). Review RC-EBOOT-DIAG #3: a misidentified table or a
                    // second path into the dispatch then never turns a correct tail call into an abort.
                    o << "    default:\n";
                    emitTail(F, in, tv, false, 0);
                    o << "  }\n";
                } else if (F.nonLocal) {
                    // longjmp-style `jmp target` after `mov rsp, [m]`: a non-local transfer to (rsp, target)
                    const std::string tv = F.t();
                    o << "  { uint64_t " << tv << " = " << readOp(F, in, t) << ";\n"
                      << "    c->dispatch_pc = " << tv << "; c->module_context_reserved = rsp; }\n";
                    spill(F);
                    o << "  return;\n";
                } else {
                    // Unresolved indirect branch: a tail dispatch through the function table.
                    emitTail(F, in, readOp(F, in, t), false, 0);
                }
                break;
            }
            o << "  {\n";
            const bool cont = liftInsn(F, in);
            o << "  }\n";
            if (!cont) break;
            if (last) {
                if (f.fallTail.count(a)) emitTail(F, in, ga(in.next()), true, in.next());
                else if (f.insns.count(in.next())) o << "  goto " << lbl(in.next()) << ";\n";
                else {
                    spill(F);
                    o << "  recomp_trap(c, " << hx(a) << ", \"fell off the end of a function\");\n";
                }
            }
        }
    }
    o << "}\n\n";
}

}  // namespace lift

using namespace lift;

LiftResult liftProgram(const Program& prog, std::ostream& out, const LiftOptions& opt) {
    LiftResult res;
    out << "/* generated by recompc — do not edit */\n"
        << "#include \"recomp_rt.h\"\n"
        << "#include \"recomp_simd.h\"\n"
        << "#include \"recomp_crypto.h\"\n"
        << "#include \"recomp_x87.h\"\n\n"
        << "#pragma clang diagnostic ignored \"-Wunused-variable\"\n"
        << "#pragma clang diagnostic ignored \"-Wunused-but-set-variable\"\n"
        << "#pragma clang diagnostic ignored \"-Wunused-label\"\n\n";
    for (const auto& [a, f] : prog.functions()) out << "void " << fname(opt.symbolPrefix, a) << "(RecompCtx* c);\n";
    out << "\n";
    for (const auto& [a, f] : prog.functions()) {
        Fn F;
        F.prog = &prog;
        F.f = &f;
        F.out = &out;
        F.bad = &res.unsupported;
        F.symbolPrefix = opt.symbolPrefix;
        emitFunction(F);
        res.functions++;
        res.instructions += f.insns.size();
    }
    const std::string table = opt.symbolPrefix + "recomp_table";
    const std::string tableCount = opt.symbolPrefix + "recomp_table_count";
    out << "const RecompEntry " << table << "[] = {\n";
    /* Merge ordinary function entries with aliases in guest-address order;
     * recomp_register_module relies on strict monotonicity for binary search.
     * An alias points at the same generated function, while dispatch_pc tells
     * that function which interior label to enter. */
    auto fit = prog.functions().begin();
    auto ait = prog.entryAliases().begin();
    while (fit != prog.functions().end() || ait != prog.entryAliases().end()) {
        if (fit != prog.functions().end() && ait != prog.entryAliases().end() && fit->first == ait->first) {
            // A scan can record an ordinary function entry as an alias of
            // itself. Emit one table row only; the loader requires strictly
            // increasing guest addresses.
            const auto [a, f] = *fit++;
            out << "  { " << hx(a) << ", " << fname(opt.symbolPrefix, a) << ", \"" << f.name << "\" },\n";
            while (ait != prog.entryAliases().end() && ait->first == a) ++ait;
            continue;
        }
        if (ait == prog.entryAliases().end() || (fit != prog.functions().end() && fit->first < ait->first)) {
            const auto& [a, f] = *fit++;
            out << "  { " << hx(a) << ", " << fname(opt.symbolPrefix, a) << ", \"" << f.name << "\" },\n";
            continue;
        }
        const auto [alias, owner] = *ait++;
        auto ownerIt = prog.functions().find(owner);
        if (ownerIt == prog.functions().end()) continue; // defensive: aliases are only emitted for live owners
        out << "  { " << hx(alias) << ", " << fname(opt.symbolPrefix, owner) << ", \"alias_" << std::hex << alias << "\" },\n";
    }
    out << "};\nconst uint64_t " << tableCount << " = sizeof(" << table << ")/sizeof(" << table << "[0]);\n";
    if (!opt.symbolPrefix.empty()) {
        out << "int " << opt.symbolPrefix << "recomp_register_module(uint64_t load_bias, const char* name) {\n"
            << "  return recomp_register_module(" << table << ", " << tableCount << ", load_bias, name);\n"
            << "}\n";
    }
    return res;
}

}  // namespace recomp
