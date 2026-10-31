// GPR ISA extensions of the C lifter:
//   - string instructions movs/stos/lods/cmps/scas (b/w/d/q) with rep/repe/repne and DF,
//   - 8/16-bit DIV/IDIV (#DE on zero divisor or quotient overflow),
//   - BMI1/BMI2: andn bextr blsi blsmsk blsr bzhi mulx pdep pext rorx sarx shlx shrx.
// 32-bit address-size (0x67) string forms and segment overrides are refused at build time.
#include "LiftInternal.hpp"

#include <sstream>
#include <string>

namespace recomp::lift {

namespace {

std::string M(int bits) { return "MASK(" + std::to_string(bits) + ")"; }

void emitDivFault(Fn& F, const Insn& in) { emitFault(F, in, "RECOMP_EXC_DE"); }

// rax-family register write of `n` bytes with x86 partial-register rules.
std::string accWrite(int n, const std::string& v) {
    switch (n) {
        case 1: return "rax = (rax & ~0xffull) | ((" + v + ") & 0xffull);";
        case 2: return "rax = (rax & ~0xffffull) | ((" + v + ") & 0xffffull);";
        case 4: return "rax = (" + v + ") & 0xffffffffull;";
        default: return "rax = (" + v + ");";
    }
}

// REP/REPNE of a string instruction, read from the prefix bytes: the last F2/F3 wins. capstone drops
// F2 on MOVS/STOS/LODS (prints plain "movsd"), but the CPU treats it as REP there (and QEMU does too),
// so trusting capstone's prefix array silently lifted `F2 A5` as a single MOVSD (review RC-1).
uint8_t repPrefix(const Insn& in) {
    uint8_t r = 0;
    for (int i = 0; i < in.len && i < 15; ++i) {
        const uint8_t b = in.raw[i];
        if (b == 0xf2 || b == 0xf3) r = b;
        else if (b == 0x66 || b == 0xf0 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 || b == 0x64 || b == 0x65 || b == 0x67 ||
                 (b & 0xf0) == 0x40)
            continue;
        else break;
    }
    return r;
}

void cmpFlags(Fn& F, const std::string& a, const std::string& b, int bits) {
    // flags of a - b (CMP semantics)
    const std::string r = F.t();
    F.o() << "  uint64_t " << r << " = (" << a << " - " << b << ") & " << M(bits) << ";\n"
          << "  cf = (" << a << " < " << b << ");\n"
          << "  of = ((MSB(" << a << "," << bits << ") != MSB(" << b << "," << bits << ")) && (MSB(" << r << "," << bits << ") != MSB(" << a << "," << bits << ")));\n"
          << "  af = (((" << a << " ^ " << b << " ^ " << r << ") >> 4) & 1);\n";
    emitSZP(F, r, bits);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
void liftDiv816(Fn& F, const Insn& in, bool sg, const std::string& a) {
    std::ostream& o = F.o();
    const int bits = in.ops[0].size * 8;
    if (bits == 8) {
        if (sg)
            o << "  { int32_t _n = (int16_t)(uint16_t)rax, _d = (int8_t)(uint8_t)" << a << ";\n"
              << "    int32_t _q = _n / _d, _r = _n % _d;\n"
              << "    if (_q > 127 || _q < -128) ";
        else
            o << "  { uint32_t _n = (uint16_t)rax, _d = (uint8_t)" << a << ";\n"
              << "    uint32_t _q = _n / _d, _r = _n % _d;\n"
              << "    if (_q > 0xff) ";
        emitDivFault(F, in);
        o << "\n    rax = (rax & ~0xffffull) | ((uint64_t)((uint32_t)_r & 0xff) << 8) | (uint64_t)((uint32_t)_q & 0xff); }\n";
    } else {
        if (sg)
            o << "  { int64_t _n = (int32_t)(((uint32_t)(uint16_t)rdx << 16) | (uint16_t)rax), _d = (int16_t)(uint16_t)" << a << ";\n"
              << "    int64_t _q = _n / _d, _r = _n % _d;\n"
              << "    if (_q > 32767 || _q < -32768) ";
        else
            o << "  { uint32_t _n = ((uint32_t)(uint16_t)rdx << 16) | (uint16_t)rax, _d = (uint16_t)" << a << ";\n"
              << "    uint32_t _q = _n / _d, _r = _n % _d;\n"
              << "    if (_q > 0xffff) ";
        emitDivFault(F, in);
        o << "\n    rax = (rax & ~0xffffull) | ((uint64_t)_q & 0xffff); rdx = (rdx & ~0xffffull) | ((uint64_t)_r & 0xffff); }\n";
    }
}

// ---------------------------------------------------------------------------------------------
Ext liftString(Fn& F, const Insn& in) {
    std::ostream& o = F.o();
    for (const auto& op : in.ops)
        if (op.kind == OpKind::Vec) return Ext::NotMine;  // movsd/cmpsd SSE forms share mnemonics
    std::string m = in.mnem;
    for (const char* p : {"rep ", "repe ", "repne ", "repz ", "repnz "})
        if (m.rfind(p, 0) == 0) m = m.substr(std::string(p).size());

    // ---- string instructions ----
    static const char* kStr[] = {"movs", "stos", "lods", "cmps", "scas"};
    for (const char* k : kStr) {
        if (m.size() != 5 || m.compare(0, 4, k) != 0) continue;
        const char sz = m[4];
        const int n = sz == 'b' ? 1 : sz == 'w' ? 2 : sz == 'd' ? 4 : sz == 'q' ? 8 : 0;
        if (!n) break;
        if (in.addr32) { F.fail(in.addr, "string instruction with 32-bit address size: " + in.text()); return Ext::Terminate; }
        for (const auto& op : in.ops)
            if (op.kind == OpKind::Mem && op.mem.seg != Seg::None) {
                F.fail(in.addr, "string instruction with a segment override: " + in.text());
                return Ext::Terminate;
            }
        const int bits = n * 8;
        const std::string N = std::to_string(n), B = std::to_string(bits);
        const std::string step = "(df ? (uint64_t)-" + N + "ll : (uint64_t)" + N + ")";
        const uint8_t rp = repPrefix(in);
        const bool rep = rp != 0, repne = rp == 0xf2;
        const std::string kind = k;
        if (kind == "movs" && rep) {
            o << "  X_rep_movs(&rdi, &rsi, &rcx, " << n << ", df);\n";
            return Ext::Continue;
        }
        if (kind == "stos" && rep) {
            o << "  X_rep_stos(&rdi, &rcx, rax, " << n << ", df);\n";
            return Ext::Continue;
        }
        std::string body;
        {
            std::ostringstream b;
            if (kind == "movs") b << "  WR" << B << "(rdi, RD" << B << "(rsi)); rsi += " << step << "; rdi += " << step << ";\n";
            else if (kind == "stos") b << "  WR" << B << "(rdi, rax); rdi += " << step << ";\n";
            else if (kind == "lods") b << "  " << accWrite(n, "RD" + B + "(rsi)") << " rsi += " << step << ";\n";
            body = b.str();
        }
        const bool cmp = kind == "cmps" || kind == "scas";
        if (rep) o << "  while (rcx != 0) {\n";
        if (!cmp) {
            o << body;
        } else {
            const std::string a = F.t(), b = F.t();
            if (kind == "cmps")
                o << "  uint64_t " << a << " = RD" << B << "(rsi), " << b << " = RD" << B << "(rdi); rsi += " << step << "; rdi += " << step << ";\n";
            else
                o << "  uint64_t " << a << " = rax & " << M(bits) << ", " << b << " = RD" << B << "(rdi); rdi += " << step << ";\n";
            cmpFlags(F, a, b, bits);
        }
        if (rep) {
            o << "  rcx -= 1;\n";
            if (cmp) o << (repne ? "  if (zf) break;\n" : "  if (!zf) break;\n");
            o << "  }\n";
        }
        return Ext::Continue;
    }

    // ---- BMI1 / BMI2 ----
    const auto& ops = in.ops;
    auto bits0 = [&] { return ops[0].size * 8; };
    if ((m == "andn" || m == "bextr" || m == "bzhi" || m == "sarx" || m == "shlx" || m == "shrx" || m == "pdep" || m == "pext") && ops.size() == 3) {
        const int bits = bits0();
        const std::string Bs = std::to_string(bits);
        const std::string a = F.t(), b = F.t(), r = F.t();
        o << "  uint64_t " << a << " = " << readOp(F, in, ops[1]) << ", " << b << " = " << readOp(F, in, ops[2]) << ", " << r << ";\n";
        if (m == "andn") {
            o << "  " << r << " = ~" << a << " & " << b << " & " << M(bits) << ";\n  cf = 0; of = 0; zf = (" << r << " == 0); sf = MSB(" << r << ", " << bits << ");\n";
        } else if (m == "bextr") {
            o << "  { unsigned _s = (unsigned)(" << b << " & 0xff), _l = (unsigned)((" << b << " >> 8) & 0xff);\n"
              << "    " << r << " = _s >= " << bits << " ? 0 : (" << a << " >> _s);\n"
              << "    if (_l < " << bits << ") " << r << " &= (1ull << _l) - 1; }\n"
              << "  cf = 0; of = 0; zf = (" << r << " == 0);\n";
        } else if (m == "bzhi") {
            o << "  { unsigned _n = (unsigned)(" << b << " & 0xff);\n"
              << "    if (_n < " << bits << ") { " << r << " = " << a << " & ((1ull << _n) - 1); cf = 0; } else { " << r << " = " << a << "; cf = 1; } }\n"
              << "  of = 0; zf = (" << r << " == 0); sf = MSB(" << r << ", " << bits << ");\n";
        } else if (m == "sarx") {
            o << "  " << r << " = (uint64_t)(SX(" << a << ", " << bits << ") >> (" << b << " & " << (bits - 1) << ")) & " << M(bits) << ";\n";
        } else if (m == "shlx") {
            o << "  " << r << " = (" << a << " << (" << b << " & " << (bits - 1) << ")) & " << M(bits) << ";\n";
        } else if (m == "shrx") {
            o << "  " << r << " = " << a << " >> (" << b << " & " << (bits - 1) << ");\n";
        } else if (m == "pdep") {
            o << "  { uint64_t _m = " << b << ", _k = 1; " << r << " = 0;\n"
              << "    while (_m) { uint64_t _lb = _m & (0 - _m); if (" << a << " & _k) " << r << " |= _lb; _m ^= _lb; _k <<= 1; } }\n";
        } else {  // pext
            o << "  { uint64_t _m = " << b << ", _k = 1; " << r << " = 0;\n"
              << "    while (_m) { uint64_t _lb = _m & (0 - _m); if (" << a << " & _lb) " << r << " |= _k; _m ^= _lb; _k <<= 1; } }\n";
        }
        writeOp(F, in, ops[0], r);
        return Ext::Continue;
    }
    if ((m == "blsi" || m == "blsmsk" || m == "blsr") && ops.size() == 2) {
        const int bits = bits0();
        const std::string a = F.t(), r = F.t();
        o << "  uint64_t " << a << " = " << readOp(F, in, ops[1]) << ";\n";
        if (m == "blsi")
            o << "  uint64_t " << r << " = (" << a << " & (0 - " << a << ")) & " << M(bits) << ";\n  cf = (" << a << " != 0); zf = (" << r << " == 0);\n";
        else if (m == "blsmsk")
            o << "  uint64_t " << r << " = (" << a << " ^ (" << a << " - 1)) & " << M(bits) << ";\n  cf = (" << a << " == 0); zf = 0;\n";
        else
            o << "  uint64_t " << r << " = (" << a << " & (" << a << " - 1)) & " << M(bits) << ";\n  cf = (" << a << " == 0); zf = (" << r << " == 0);\n";
        o << "  of = 0; sf = MSB(" << r << ", " << bits << ");\n";
        writeOp(F, in, ops[0], r);
        return Ext::Continue;
    }
    if (m == "rorx" && ops.size() == 3 && ops[2].kind == OpKind::Imm) {
        const int bits = bits0();
        const unsigned s = static_cast<unsigned>(ops[2].imm) & (bits - 1);
        const std::string a = F.t();
        o << "  uint64_t " << a << " = " << readOp(F, in, ops[1]) << ";\n";
        writeOp(F, in, ops[0],
                s == 0 ? a : "((" + a + " >> " + std::to_string(s) + ") | (" + a + " << " + std::to_string(bits - s) + ")) & " + M(bits));
        return Ext::Continue;
    }
    if (m == "mulx" && ops.size() == 3) {
        const int bits = bits0();
        const std::string s = F.t(), lo = F.t(), hi = F.t();
        o << "  uint64_t " << s << " = " << readOp(F, in, ops[2]) << ", " << lo << ", " << hi << ";\n";
        if (bits == 64)
            o << "  { __uint128_t _p = (__uint128_t)rdx * " << s << "; " << lo << " = (uint64_t)_p; " << hi << " = (uint64_t)(_p >> 64); }\n";
        else
            o << "  { uint64_t _p = (uint64_t)(uint32_t)rdx * (uint32_t)" << s << "; " << lo << " = _p & 0xffffffffull; " << hi << " = _p >> 32; }\n";
        writeOp(F, in, ops[1], lo);  // low half first: if both destinations are the same register, it gets the high half
        writeOp(F, in, ops[0], hi);
        return Ext::Continue;
    }
    return Ext::NotMine;
}

}  // namespace recomp::lift
