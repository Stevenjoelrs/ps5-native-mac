// SSE/SSE2/SSE3/SSSE3/SSE4.1/SSE4.2, AVX/AVX2, FMA3, F16C and MXCSR → C over recomp_simd.h.
//
// Register model: each guest xmm/ymm the function touches lives in RV locals `x<i>` (bits
// 127:0) and `xh<i>` (bits 255:128, only for registers some VEX/256-bit instruction touches),
// filled from / spilled to RecompCtx::ymm exactly where the GPRs are (entry, calls, exits).
// Legacy SSE writes leave xh<i> alone (upper half preserved); VEX.128 writes zero it; VEX.256
// writes both halves. The guest MXCSR lives in the local `mx`.
// Anything outside the table below is refused at build time (the no-run-time-translation rule).
#include "LiftInternal.hpp"

#include <capstone/x86.h>

#include <map>
#include <sstream>

namespace recomp::lift {

namespace {

std::string X(int i) { return "x" + std::to_string(i); }
std::string XH(int i) { return "xh" + std::to_string(i); }

bool hasVec(const Insn& in) {
    for (const auto& op : in.ops)
        if (op.kind == OpKind::Vec || (op.kind == OpKind::Mem && op.mem.vindex != GREG_NONE)) return true;
    return false;
}

// REX.W / VEX.W of the instruction (operand size of implicit GPR operands, e.g. pcmpestri).
// A REX byte only counts when it immediately precedes the opcode: a legacy prefix after it makes
// the CPU ignore it (SDM Vol.2 2.2.1), e.g. 48 66 0F 3A 61 is pcmpestri with 32-bit lengths.
bool wBit(const Insn& in) {
    uint8_t rex = 0;
    for (int i = 0; i < 15 && i < in.len; ++i) {
        const uint8_t b = in.raw[i];
        if (b == 0x66 || b == 0xf2 || b == 0xf3 || b == 0xf0 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 || b == 0x64 ||
            b == 0x65 || b == 0x67) {
            rex = 0;
            continue;
        }
        if ((b & 0xf0) == 0x40) {
            rex = b;
            continue;
        }
        if (b == 0xc4 && i + 2 < in.len) return (in.raw[i + 2] & 0x80) != 0;
        return (rex & 8) != 0;
    }
    return false;
}

struct VOp {
    std::string lo, hi;
};

struct Em {
    Fn& F;
    const Insn& in;
    std::ostream& o;
    Em(Fn& f, const Insn& i) : F(f), in(i), o(f.o()) {}

    std::string tmpRV(const std::string& expr) {
        const std::string t = F.t();
        o << "  RV " << t << " = " << expr << ";\n";
        return t;
    }
    std::string addr(const Operand& op) {
        const std::string t = F.t();
        o << "  uint64_t " << t << " = " << memAddr(F, in, op.mem) << ";\n";
        alignCheck(op, t);
        return t;
    }
    // #GP(0) for a misaligned operand that must be aligned (SDM Vol.2 2.4 exception classes):
    // every legacy-SSE 16-byte memory operand except the explicitly unaligned movups/movupd/
    // movdqu/lddqu and the SSE4.2 string compares, and the VEX aligned moves vmovaps/vmovapd/
    // vmovdqa/vmovnt* (16- or 32-byte). Checked before any state changes: precise.
    void alignCheck(const Operand& op, const std::string& a) {
        if (op.kind != OpKind::Mem) return;
        std::string b = in.mnem;
        if (in.vex && !b.empty() && b[0] == 'v') b = b.substr(1);
        int need = 0;
        // Legacy SSE: every m128 operand must be 16-byte aligned except the explicitly unaligned
        // forms; scalar and partial (m8..m64) operands never need alignment. Decided by mnemonic:
        // capstone reports some scalar operands as 16 bytes ("comisd xmm, xmmword ptr").
        static const char* const kNoAlign[] = {
            "movups", "movupd", "movdqu", "lddqu", "pcmpestri", "pcmpestrm", "pcmpistri", "pcmpistrm", "maskmovdqu",
            "addss", "addsd", "subss", "subsd", "mulss", "mulsd", "divss", "divsd", "minss", "minsd", "maxss", "maxsd",
            "sqrtss", "sqrtsd", "rcpss", "rsqrtss", "roundss", "roundsd", "comiss", "comisd", "ucomiss", "ucomisd",
            "cvtss2sd", "cvtsd2ss", "cvtss2si", "cvtsd2si", "cvttss2si", "cvttsd2si", "cvtsi2ss", "cvtsi2sd",
            "movss", "movsd", "movlps", "movhps", "movlpd", "movhpd", "movq", "movd", "cvtdq2pd", "cvtps2pd", "movddup",
            "insertps", "pinsrb", "pinsrw", "pinsrd", "pinsrq", "pextrb", "pextrw", "pextrd", "pextrq", "extractps"};
        bool noAlign = b.rfind("pmovzx", 0) == 0 || b.rfind("pmovsx", 0) == 0 ||
                       (b.rfind("cmp", 0) == 0 && b.size() > 5 && (b.compare(b.size() - 2, 2, "ss") == 0 || b.compare(b.size() - 2, 2, "sd") == 0));
        for (const char* n : kNoAlign) noAlign = noAlign || b == n;
        if (!in.vex) {
            if (op.size >= 16 && !noAlign)
                need = 16;
        } else if (b == "movaps" || b == "movapd" || b == "movdqa" || b == "movntps" || b == "movntpd" || b == "movntdq" || b == "movntdqa") {
            need = op.size >= 32 ? 32 : 16;
        }
        if (!need) return;
        o << "  if (" << a << " & " << need - 1 << ") ";
        emitFault(F, in, "RECOMP_EXC_GP", "0");
    }
    // Load `n` bytes (1,2,4,8,16) zero-extended into an RV.
    std::string load(const Operand& op, const std::string& a, int n, bool fence = true) {
        const bool st = memIsStack(F, op.mem);
        return tmpRV(std::string(st || !fence ? "SVLD" : "VLD") + std::to_string(n) + "(" + a + ")");
    }
    // Read a vector source; for memory, op.size bytes (32 → both halves).
    VOp read(const Operand& op) {
        if (op.kind == OpKind::Vec) return {X(op.reg.idx), op.size == 32 ? XH(op.reg.idx) : std::string("VZERO()")};
        if (op.kind == OpKind::Mem) {
            const std::string a = addr(op);
            if (op.size == 32) {
                std::string lo = load(op, a, 16, false);
                std::string hi = load(op, a + " + 16", 16);
                return {lo, hi};
            }
            int n = op.size;
            if (n != 1 && n != 2 && n != 4 && n != 8 && n != 16) { F.fail(in.addr, "unexpected vector memory operand size"); n = 16; }
            return {load(op, a, n), "VZERO()"};
        }
        F.fail(in.addr, "vector operand expected: " + in.text());
        return {"VZERO()", "VZERO()"};
    }
    // Write a vector destination with the legacy/VEX upper-half rules.
    void write(const Operand& d, const std::string& lo, const std::string& hi = "") {
        commit();
        if (d.kind == OpKind::Vec) {
            const int i = d.reg.idx;
            o << "  " << X(i) << " = " << lo << ";\n";
            if (d.size == 32) o << "  " << XH(i) << " = " << (hi.empty() ? "VZERO()" : hi) << ";\n";
            else if (in.vex) o << "  " << XH(i) << " = VZERO();\n";
        } else if (d.kind == OpKind::Mem) {
            const std::string a = addr(d);
            const bool st = memIsStack(F, d.mem);
            const std::string S = st ? "S" : "";
            if (d.size == 32) {
                o << "  " << S << "VST16(" << a << ", " << lo << ");\n  SVST16(" << a << " + 16, " << hi << ");\n";
            } else {
                o << "  " << S << "VST" << int(d.size) << "(" << a << ", " << lo << ");\n";
            }
        } else {
            F.fail(in.addr, "bad vector destination: " + in.text());
        }
    }
    // FP instruction: per-instruction MXCSR flag accumulator `_fl` (recomp_simd.h), committed into
    // mx before the destination is written; unmasked flags raise #XM precisely instead.
    bool fpFlags = false, committed = false;
    void needMx() {
        F.usesMx = true;
        if (!fpFlags) { fpFlags = true; o << "  uint32_t _fl = 0;\n"; }
    }
    void needMxState() { F.usesMx = true; }  // reads/writes MXCSR without raising FP exceptions
    // SDM 11.5.2: an unmasked exception leaves the destination unchanged and raises #XM; when an
    // unmasked pre-computation exception (IE/DE/ZE) occurred, only the pre-computation flags are
    // recorded, else every flag the instruction detected.
    void commit() {
        if (!fpFlags || committed) return;
        committed = true;
        o << "  if (__builtin_expect(_fl != 0, 0)) {\n"
          << "    const uint32_t _un = _fl & ~(mx >> 7) & 0x3fu;\n"
          << "    if (_un) { mx |= (_un & MXF_PRE) ? (_fl & MXF_PRE) : _fl; ";
        emitFault(F, in, "RECOMP_EXC_XM", "(uint64_t)_fl");
        o << "    }\n    mx |= _fl;\n  }\n";
    }
};

enum class Shape { Bin, BinI, Un, UnI, Widen, Narrow };
struct Spec {
    Shape shape;
    const char* fn;
    bool fp = false;      // takes mx as first argument
    int hiImmShift = 0;   // 256-bit forms: imm >> shift for the upper lane
    bool b128 = false;    // 256-bit forms: second source is 128-bit and shared by both lanes
    int widenShift = 0;   // Widen: bytes of source consumed per 128-bit result
};

const std::map<std::string, Spec>& table() {
    static const std::map<std::string, Spec> t = [] {
        std::map<std::string, Spec> m;
        auto bin = [&](const char* n, const char* f) { m[n] = {Shape::Bin, f}; };
        auto binf = [&](const char* n, const char* f) { m[n] = {Shape::Bin, f, true}; };
        // logic
        for (auto [n, f] : {std::pair{"pand", "X_pand"}, {"pandn", "X_pandn"}, {"por", "X_por"}, {"pxor", "X_pxor"}, {"andps", "X_pand"},
                            {"andnps", "X_pandn"}, {"orps", "X_por"}, {"xorps", "X_pxor"}, {"andpd", "X_pand"}, {"andnpd", "X_pandn"},
                            {"orpd", "X_por"}, {"xorpd", "X_pxor"}})
            bin(n, f);
        // integer lane-wise
        for (const char* n : {"paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq", "paddsb", "paddsw", "paddusb",
                              "paddusw", "psubsb", "psubsw", "psubusb", "psubusw", "pmullw", "pmulhw", "pmulhuw", "pmulld", "pmuludq",
                              "pmuldq", "pmaddwd", "pmaddubsw", "pmulhrsw", "pavgb", "pavgw", "pminub", "pmaxub", "pminsb", "pmaxsb",
                              "pminuw", "pmaxuw", "pminsw", "pmaxsw", "pminud", "pmaxud", "pminsd", "pmaxsd", "pcmpeqb", "pcmpeqw",
                              "pcmpeqd", "pcmpeqq", "pcmpgtb", "pcmpgtw", "pcmpgtd", "pcmpgtq", "psignb", "psignw", "psignd", "phaddw",
                              "phaddd", "phaddsw", "phsubw", "phsubd", "phsubsw", "psadbw", "psllvd", "psllvq", "psrlvd", "psrlvq",
                              "psravd", "pshufb", "punpcklbw", "punpckhbw", "punpcklwd", "punpckhwd", "punpckldq", "punpckhdq",
                              "punpcklqdq", "punpckhqdq", "packsswb", "packuswb", "packssdw", "packusdw", "movhlps", "movlhps"})
            bin(n, (new std::string(std::string("X_") + n))->c_str());
        for (auto [n, f] : {std::pair{"unpcklps", "X_punpckldq"}, {"unpckhps", "X_punpckhdq"}, {"unpcklpd", "X_punpcklqdq"},
                            {"unpckhpd", "X_punpckhqdq"}})
            bin(n, f);
        // shifts by xmm count (the count operand is 128-bit even in 256-bit forms)
        for (const char* n : {"psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"})
            m[n] = {Shape::Bin, (new std::string(std::string("X_") + n))->c_str(), false, 0, true};
        // FP
        for (const char* op : {"add", "sub", "mul", "div", "min", "max"})
            for (const char* s : {"ps", "pd", "ss", "sd"}) {
                std::string n = std::string(op) + s;
                binf((new std::string(n))->c_str(), (new std::string("X_" + n))->c_str());
            }
        for (const char* n : {"sqrtss", "sqrtsd", "rcpss", "rsqrtss", "addsubps", "addsubpd", "haddps", "haddpd", "hsubps", "hsubpd",
                              "cvtss2sd", "cvtsd2ss"})
            binf(n, (new std::string(std::string("X_") + n))->c_str());
        // binary + imm8
        for (const char* n : {"palignr", "shufps", "pblendw", "insertps", "mpsadbw", "blendps", "blendpd", "pblendd", "shufpd"})
            m[n] = {Shape::BinI, (new std::string(std::string("X_") + n))->c_str()};
        m["blendps"].hiImmShift = 4;
        m["pblendd"].hiImmShift = 4;
        m["blendpd"].hiImmShift = 2;
        m["shufpd"].hiImmShift = 2;
        m["mpsadbw"].hiImmShift = 3;
        for (const char* n : {"dpps", "dppd", "roundss", "roundsd"}) m[n] = {Shape::BinI, (new std::string(std::string("X_") + n))->c_str(), true};
        // unary
        for (const char* n : {"pabsb", "pabsw", "pabsd", "movddup", "movshdup", "movsldup", "phminposuw"})
            m[n] = {Shape::Un, (new std::string(std::string("X_") + n))->c_str()};
        for (const char* n : {"sqrtps", "sqrtpd", "rcpps", "rsqrtps", "cvtdq2ps", "cvtps2dq", "cvttps2dq"})
            m[n] = {Shape::Un, (new std::string(std::string("X_") + n))->c_str(), true};
        // unary + imm8
        for (const char* n : {"pshufd", "pshufhw", "pshuflw", "pslldq", "psrldq"}) m[n] = {Shape::UnI, (new std::string(std::string("X_") + n))->c_str()};
        for (const char* n : {"roundps", "roundpd"}) m[n] = {Shape::UnI, (new std::string(std::string("X_") + n))->c_str(), true};
        // widening (source = low part)
        auto widen = [&](const char* n, const char* f, bool fp, int sh) { m[n] = {Shape::Widen, f, fp, 0, false, sh}; };
        for (const char* n : {"pmovzxbw", "pmovzxwd", "pmovzxdq", "pmovsxbw", "pmovsxwd", "pmovsxdq"})
            widen(n, (new std::string(std::string("X_") + n))->c_str(), false, 8);
        for (const char* n : {"pmovzxbd", "pmovzxwq", "pmovsxbd", "pmovsxwq"}) widen(n, (new std::string(std::string("X_") + n))->c_str(), false, 4);
        for (const char* n : {"pmovzxbq", "pmovsxbq"}) widen(n, (new std::string(std::string("X_") + n))->c_str(), false, 2);
        widen("cvtdq2pd", "X_cvtdq2pd", false, 8);
        widen("cvtph2ps", "X_cvtph2ps", true, 8);  // IE for an SNaN half
        widen("cvtps2pd", "X_cvtps2pd", true, 8);
        // narrowing (256-bit source → xmm)
        for (const char* n : {"cvtpd2ps", "cvtpd2dq", "cvttpd2dq"}) m[n] = {Shape::Narrow, (new std::string(std::string("X_") + n))->c_str(), true};
        return m;
    }();
    return t;
}

// Immediate operand value (last operand), or -1.
int immOf(const Insn& in) {
    if (!in.ops.empty() && in.ops.back().kind == OpKind::Imm) return static_cast<int>(in.ops.back().imm & 0xff);
    return -1;
}

std::string mxArg(const Spec& s) { return s.fp ? "mx, &_fl, " : ""; }

Ext emitTable(Em& E, const Spec& s, const std::string& base) {
    const Insn& in = E.in;
    const auto& ops = in.ops;
    if (s.fp) E.needMx();
    const Operand& d = ops[0];
    const bool y = d.size == 32 || (ops.size() > 1 && ops[1].size == 32 && s.shape != Shape::Narrow);
    // INSERTPS with a memory source loads one float into lane 0: the count_s field is ignored
    const int immv = (base == "insertps" && ops.size() >= 2 && ops[ops.size() - 2].kind == OpKind::Mem) ? (immOf(in) & 0x3f) : immOf(in);
    std::string imm = std::to_string(immv);
    std::string immH = std::to_string(immOf(in) >> s.hiImmShift);
    const size_t nNonImm = ops.size() - (immOf(in) >= 0 ? 1 : 0);
    // compares carry their predicate in the imm8 byte; capstone may print it as a pseudo-mnemonic
    switch (s.shape) {
        case Shape::Bin:
        case Shape::BinI: {
            VOp a, b;
            if (!in.vex) {
                if (nNonImm != 2) return Ext::NotMine;
                a = E.read(ops[0]);
                b = E.read(ops[1]);
            } else {
                if (nNonImm != 3) return Ext::NotMine;
                a = E.read(ops[1]);
                b = E.read(ops[2]);
            }
            const std::string tail = s.shape == Shape::BinI ? ", " + imm : "", tailH = s.shape == Shape::BinI ? ", " + immH : "";
            const std::string lo = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + a.lo + ", " + b.lo + tail + ")");
            std::string hi;
            if (y) hi = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + a.hi + ", " + (s.b128 ? b.lo : b.hi) + tailH + ")");
            E.write(d, lo, hi);
            return Ext::Continue;
        }
        case Shape::Un:
        case Shape::UnI: {
            // legacy shift-by-imm forms (psllw xmm, imm8; pslldq) read and write the same register
            const bool same = !in.vex && nNonImm == 1 && s.shape == Shape::UnI;
            if (nNonImm != 2 && !same) return Ext::NotMine;
            VOp b = E.read(ops[same ? 0 : 1]);
            const std::string tail = s.shape == Shape::UnI ? ", " + imm : "", tailH = s.shape == Shape::UnI ? ", " + immH : "";
            const std::string lo = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + b.lo + tail + ")");
            std::string hi;
            if (y) hi = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + b.hi + tailH + ")");
            E.write(d, lo, hi);
            return Ext::Continue;
        }
        case Shape::Widen: {
            if (nNonImm != 2) return Ext::NotMine;
            VOp b = E.read(ops[1]);
            const std::string lo = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + b.lo + ")");
            std::string hi;
            if (d.size == 32) hi = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + "VSRLB(" + b.lo + ", " + std::to_string(s.widenShift) + "))");
            E.write(d, lo, hi);
            return Ext::Continue;
        }
        case Shape::Narrow: {
            if (nNonImm != 2) return Ext::NotMine;
            VOp b = E.read(ops[1]);
            std::string lo = E.tmpRV(std::string(s.fn) + "(" + mxArg(s) + b.lo + ")");
            if (ops[1].size == 32) lo = E.tmpRV("VCAT64(" + lo + ", " + std::string(s.fn) + "(" + mxArg(s) + b.hi + "))");
            E.write(d, lo);
            return Ext::Continue;
        }
    }
    (void)base;
    return Ext::NotMine;
}

// SSE/AVX compares: cmp<pred>ps/pd/ss/sd and vcmp<pred>ps/...; predicate from the imm8 byte.
Ext emitCmp(Em& E, const std::string& base) {
    const Insn& in = E.in;
    const std::string suf = base.substr(base.size() - 2);
    const int pred = in.raw[in.len - 1] & 31;
    E.needMx();
    const auto& ops = in.ops;
    size_t n = ops.size();
    if (n && ops.back().kind == OpKind::Imm) --n;
    VOp a, b;
    if (!in.vex) {
        if (n != 2) return Ext::NotMine;
        if (pred > 7) { E.F.fail(in.addr, "legacy CMPPS predicate > 7"); return Ext::Continue; }
        a = E.read(ops[0]); b = E.read(ops[1]);
    } else {
        if (n != 3) return Ext::NotMine;
        a = E.read(ops[1]); b = E.read(ops[2]);
    }
    const std::string fn = "X_cmp" + suf, P = std::to_string(pred);
    const std::string lo = E.tmpRV(fn + "(mx, &_fl, " + a.lo + ", " + b.lo + ", " + P + ")");
    std::string hi;
    if (ops[0].size == 32) hi = E.tmpRV(fn + "(mx, &_fl, " + a.hi + ", " + b.hi + ", " + P + ")");
    E.write(ops[0], lo, hi);
    return Ext::Continue;
}

bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

}  // namespace

// ---------------------------------------------------------------------------------------------
void simdScan(Fn& F) {
    F.vecLo = F.vecHi = 0;
    F.usesMx = false;
    for (const auto& [a, in] : F.f->insns) {
        bool any = false;
        auto mark = [&](int r, bool hi) {
            F.vecLo |= uint16_t(1u << r);
            if (hi) F.vecHi |= uint16_t(1u << r);
            any = true;
        };
        for (const auto& op : in.ops) {
            if (op.kind == OpKind::Vec) mark(op.reg.idx, op.size == 32 || in.vex);
            if (op.kind == OpKind::Mem && op.mem.vindex != GREG_NONE) mark(op.mem.vindex, true);
        }
        const std::string& m = in.mnem;
        if (m == "blendvps" || m == "blendvpd" || m == "pblendvb" || m == "pcmpestrm" || m == "pcmpistrm" || m == "sha256rnds2") mark(0, false);
        if (m == "vpcmpestrm" || m == "vpcmpistrm") mark(0, true);
        // Scalar FP->int conversions from memory (`vcvttss2si esi, [rdi+8]`) have no vector operand
        // but read and update MXCSR: they need `mx` too (full-eboot compile, Silent Hill 0xe0da84).
        const std::string b = in.vex && !m.empty() && m[0] == 'v' ? m.substr(1) : m;
        const bool cvt2si = b == "cvtss2si" || b == "cvttss2si" || b == "cvtsd2si" || b == "cvttsd2si" || b == "cvtps2pi" ||
                            b == "cvttps2pi" || b == "cvtpd2pi" || b == "cvttpd2pi" || b == "cvtpi2ps";
        if (any || cvt2si || m == "ldmxcsr" || m == "stmxcsr" || m == "vldmxcsr" || m == "vstmxcsr") F.usesMx = true;
    }
}

void simdPrologue(Fn& F) {
    std::ostream& o = F.o();
    for (int i = 0; i < 16; ++i) {
        if (F.vecLo & (1u << i)) o << "  RV " << X(i) << " = VLDC(c->ymm[" << i << "]);\n";
        if (F.vecHi & (1u << i)) o << "  RV " << XH(i) << " = VLDC(c->ymm[" << i << "] + 16);\n";
    }
    if (F.usesMx) o << "  uint32_t mx = c->mxcsr; (void)mx;\n";
}

void simdSpill(Fn& F) {
    std::ostream& o = F.o();
    for (int i = 0; i < 16; ++i) {
        if (F.vecLo & (1u << i)) o << "  VSTC(c->ymm[" << i << "], " << X(i) << ");";
        if (F.vecHi & (1u << i)) o << "  VSTC(c->ymm[" << i << "] + 16, " << XH(i) << ");";
    }
    if (F.usesMx) o << "  c->mxcsr = mx;";
    if (F.vecLo || F.usesMx) o << "\n";
}

void simdFill(Fn& F) {
    std::ostream& o = F.o();
    for (int i = 0; i < 16; ++i) {
        if (F.vecLo & (1u << i)) o << "  " << X(i) << " = VLDC(c->ymm[" << i << "]);";
        if (F.vecHi & (1u << i)) o << "  " << XH(i) << " = VLDC(c->ymm[" << i << "] + 16);";
    }
    if (F.usesMx) o << "  mx = c->mxcsr;";
    if (F.vecLo || F.usesMx) o << "\n";
}

Ext liftExt(Fn& F, const Insn& in) {
    Ext e = liftSys(F, in);
    if (e != Ext::NotMine) return e;
    e = liftString(F, in);
    if (e != Ext::NotMine) return e;
    return liftSimd(F, in);
}

// ---------------------------------------------------------------------------------------------
Ext liftSimd(Fn& F, const Insn& in) {
    if (in.evex) {
        F.fail(in.addr, "EVEX (AVX-512) instruction: not available on the PS5 CPU: " + in.text());
        return Ext::Terminate;
    }
    std::string base = in.mnem;
    if (in.vex && !base.empty() && base[0] == 'v') base = base.substr(1);
    Em E(F, in);
    std::ostream& o = F.o();
    const auto& ops = in.ops;
    const bool V = hasVec(in);

    // ---- MXCSR / state ----
    if (base == "ldmxcsr" && ops.size() == 1 && ops[0].kind == OpKind::Mem) {
        // Zen 2 MXCSR_MASK is 0x2FFFF: setting any other bit is #GP(0). Bit 17 (MM, AMD misaligned-SSE
        // mode) is valid on the PS5 CPU but not modelled (aligned-SSE #GP would be wrong): loud trap.
        E.needMxState();
        const std::string v = F.t();
        o << "  uint32_t " << v << " = (uint32_t)" << readMem(F, in, ops[0]) << ";\n"
          << "  if (" << v << " & ~0x2FFFFu) ";
        emitFault(F, in, "RECOMP_EXC_GP", "0");
        o << "  if (" << v << " & 0x20000u) { c->last_pc = " << hx(in.addr) << "; ";
        spill(F);
        // GX-FP-NATIVE: RECOMP_LDMXCSR programs the thread's host FPCR from the new MXCSR (recomp_simd.h).
        o << "  recomp_trap(c, " << hx(in.addr) << ", \"ldmxcsr sets MXCSR.MM (misaligned SSE mode): not supported by recompiled code\"); }\n"
          << "  mx = " << v << "; RECOMP_LDMXCSR(mx);\n";
        return Ext::Continue;
    }
    if (base == "stmxcsr" && ops.size() == 1 && ops[0].kind == OpKind::Mem) {
        E.needMxState();
        // GX-FP-NATIVE: natively computed instructions keep their flags in the host FPSR until read.
        writeOp(F, in, ops[0], "(uint64_t)RECOMP_STMXCSR(mx)");
        return Ext::Continue;
    }
    if (in.vex && (base == "zeroupper" || base == "zeroall")) {
        for (int i = 0; i < 16; ++i) {
            if (F.vecHi & (1u << i)) o << "  " << XH(i) << " = VZERO();\n";
            else o << "  memset(c->ymm[" << i << "] + 16, 0, 16);\n";
            if (base == "zeroall") {
                if (F.vecLo & (1u << i)) o << "  " << X(i) << " = VZERO();\n";
                else o << "  memset(c->ymm[" << i << "], 0, 16);\n";
            }
        }
        return Ext::Continue;
    }
    if (base == "crc32" && ops.size() == 2 && ops[0].kind == OpKind::Reg) {
        o << "  " << R(ops[0].reg.idx) << " = (uint64_t)recomp_crc32c((uint32_t)" << R(ops[0].reg.idx) << ", " << readOp(F, in, ops[1]) << ", "
          << int(ops[1].size) << ");\n";
        return Ext::Continue;
    }
    if (base == "movnti" && ops.size() == 2 && ops[0].kind == OpKind::Mem && ops[1].kind == OpKind::Reg) {
        writeOp(F, in, ops[0], readOp(F, in, ops[1]));
        return Ext::Continue;
    }
    const bool scalarMem = base == "cvtss2si" || base == "cvttss2si" || base == "cvtsd2si" || base == "cvttsd2si";
    if (!V && !scalarMem) return Ext::NotMine;

    // ---- AES-NI / PCLMULQDQ / SHA-NI (recomp_crypto.h) ----
    // Zen 2 has the legacy and VEX.128 forms; VAES / VPCLMULQDQ on ymm (Zen 3+) would #UD on the
    // PS5 and are refused at build time.
    if (base == "aesenc" || base == "aesenclast" || base == "aesdec" || base == "aesdeclast" || base == "aesimc" ||
        base == "aeskeygenassist" || base.rfind("pclmul", 0) == 0) {
        for (const auto& op : ops)
            if (op.size == 32) {
                F.fail(in.addr, "VAES/VPCLMULQDQ on ymm registers: not available on the PS5 CPU (Zen 2): " + in.text());
                return Ext::Terminate;
            }
        const bool unary = base == "aesimc" || base == "aeskeygenassist";
        const bool hasImm = base == "aeskeygenassist" || base.rfind("pclmul", 0) == 0;
        // the imm8 is the last instruction byte (capstone prints pclmul aliases without it)
        const std::string immS = std::to_string(in.raw[in.len - 1]);
        const size_t n = ops.size() - (!ops.empty() && ops.back().kind == OpKind::Imm ? 1 : 0);
        std::string fn = base.rfind("pclmul", 0) == 0 ? "X_pclmulqdq" : "X_" + base;
        std::string v;
        if (unary) {
            if (n != 2) return Ext::NotMine;
            VOp b = E.read(ops[1]);
            v = E.tmpRV(fn + "(" + b.lo + (hasImm ? ", " + immS : "") + ")");
        } else {
            if (n != (in.vex ? 3u : 2u)) return Ext::NotMine;
            VOp a = E.read(ops[in.vex ? 1 : 0]), b = E.read(ops[in.vex ? 2 : 1]);
            v = E.tmpRV(fn + "(" + a.lo + ", " + b.lo + (hasImm ? ", " + immS : "") + ")");
        }
        E.write(ops[0], v);
        return Ext::Continue;
    }
    if (base.rfind("sha1", 0) == 0 || base.rfind("sha256", 0) == 0) {
        if (in.vex) return Ext::NotMine;
        if (ops.size() < 2 || ops[0].kind != OpKind::Vec) return Ext::NotMine;
        VOp a = E.read(ops[0]), b = E.read(ops[1]);
        std::string v;
        if (base == "sha1rnds4") v = E.tmpRV("X_sha1rnds4(" + a.lo + ", " + b.lo + ", " + std::to_string(in.raw[in.len - 1] & 3) + ")");
        else if (base == "sha256rnds2") v = E.tmpRV("X_sha256rnds2(" + a.lo + ", " + b.lo + ", " + X(0) + ")");  // implicit xmm0
        else if (base == "sha1nexte" || base == "sha1msg1" || base == "sha1msg2" || base == "sha256msg1" || base == "sha256msg2")
            v = E.tmpRV("X_" + base + "(" + a.lo + ", " + b.lo + ")");
        else return Ext::NotMine;
        E.write(ops[0], v);
        return Ext::Continue;
    }

    // ---- table-driven lane-wise ops ----
    {
        const auto& T = table();
        auto it = T.find(base);
        if (it != T.end()) {
            // shift-by-imm forms share mnemonics with shift-by-xmm forms
            if (immOf(in) >= 0 && (base == "psllw" || base == "pslld" || base == "psllq" || base == "psrlw" || base == "psrld" ||
                                    base == "psrlq" || base == "psraw" || base == "psrad")) {
                Spec s{Shape::UnI, nullptr};
                std::string fn = "X_" + base + "i";
                s.fn = fn.c_str();
                return emitTable(E, s, base);
            }
            if (base == "permilps" || base == "permilpd") {}  // handled below
            else return emitTable(E, it->second, base);
        }
    }
    if ((startsWith(base, "cmp")) && base.size() > 5) {
        const std::string suf = base.substr(base.size() - 2);
        if ((suf == "ps" || suf == "pd" || suf == "ss" || suf == "sd") && ops.size() >= 2 && ops[0].kind == OpKind::Vec) return emitCmp(E, base);
    }

    const Operand& d = ops.empty() ? Operand{} : ops[0];
    const int imm = immOf(in);

    // ---- full-register moves ----
    if (base == "movaps" || base == "movups" || base == "movapd" || base == "movupd" || base == "movdqa" || base == "movdqu" ||
        base == "lddqu" || base == "movntps" || base == "movntpd" || base == "movntdq" || base == "movntdqa") {
        if (ops.size() != 2) return Ext::NotMine;
        VOp s = E.read(ops[1]);
        E.write(d, s.lo, s.hi);
        return Ext::Continue;
    }
    if (base == "movss" || base == "movsd") {
        const int n = base == "movss" ? 4 : 8;
        const std::string rr = base == "movss" ? "X_movss_rr" : "X_movsd_rr";
        if (ops.size() == 3) {  // VEX reg,reg,reg
            VOp a = E.read(ops[1]), b = E.read(ops[2]);
            E.write(d, E.tmpRV(rr + "(" + a.lo + ", " + b.lo + ")"));
            return Ext::Continue;
        }
        if (ops.size() != 2) return Ext::NotMine;
        if (d.kind == OpKind::Mem) {
            const std::string a = E.addr(d);
            o << "  " << (memIsStack(F, d.mem) ? "S" : "") << "VST" << n << "(" << a << ", " << X(ops[1].reg.idx) << ");\n";
            return Ext::Continue;
        }
        if (ops[1].kind == OpKind::Mem) {  // load: zero bits 127:n
            VOp s = E.read(ops[1]);
            E.write(d, s.lo);
            return Ext::Continue;
        }
        VOp a = E.read(d), b = E.read(ops[1]);  // legacy reg,reg: merge
        E.write(d, E.tmpRV(rr + "(" + a.lo + ", " + b.lo + ")"));
        return Ext::Continue;
    }
    if (base == "movd" || base == "movq") {
        if (ops.size() != 2) return Ext::NotMine;
        const Operand& s = ops[1];
        if (d.kind == OpKind::Vec) {
            std::string v;
            if (s.kind == OpKind::Vec) v = E.tmpRV("VMOVQ(" + X(s.reg.idx) + ")");
            else if (s.kind == OpKind::Reg) v = E.tmpRV(std::string(s.size == 8 ? "VFROM64(" : "VFROM32(") + readOp(F, in, s) + ")");
            else v = E.read(s).lo;  // m32/m64, zero-extended
            E.write(d, v);
            return Ext::Continue;
        }
        if (s.kind != OpKind::Vec) return Ext::NotMine;
        const std::string val = std::string(d.size == 8 ? "VLO64(" : "VLO32(") + X(s.reg.idx) + ")";
        writeOp(F, in, d, val);
        return Ext::Continue;
    }
    if (base == "movlps" || base == "movlpd" || base == "movhps" || base == "movhpd") {
        const bool hi = base[3] == 'h';
        if (d.kind == OpKind::Mem) {
            if (ops.size() != 2 || ops[1].kind != OpKind::Vec) return Ext::NotMine;
            const std::string a = E.addr(d);
            o << "  " << (memIsStack(F, d.mem) ? "S" : "") << "VST8(" << a << ", " << (hi ? "VHI2LO(" + X(ops[1].reg.idx) + ")" : X(ops[1].reg.idx)) << ");\n";
            return Ext::Continue;
        }
        VOp a = in.vex ? E.read(ops[1]) : E.read(d);
        VOp m = E.read(ops.back());
        E.write(d, E.tmpRV(std::string(hi ? "X_movhps_ld(" : "X_movlps_ld(") + a.lo + ", " + m.lo + ")"));
        return Ext::Continue;
    }
    if (base == "movmskps" || base == "movmskpd" || base == "pmovmskb") {
        if (ops.size() != 2 || d.kind != OpKind::Reg || ops[1].kind != OpKind::Vec) return Ext::NotMine;
        const int sh = base == "movmskps" ? 4 : base == "movmskpd" ? 2 : 16;
        std::string v = "X_" + base + "(" + X(ops[1].reg.idx) + ")";
        if (ops[1].size == 32) v = "(" + v + " | (X_" + base + "(" + XH(ops[1].reg.idx) + ") << " + std::to_string(sh) + "))";
        writeReg(F, d.reg, v);
        return Ext::Continue;
    }
    // SSE4a: extrq xmm, imm8 len, imm8 idx (66 0F 78 /0) / extrq xmm, xmm (66 0F 79);
    // insertq xmm, xmm, imm8 len, imm8 idx (F2 0F 78) / insertq xmm, xmm (F2 0F 79). The two imm8
    // are the last two instruction bytes (length first).
    if ((base == "extrq" || base == "insertq") && !in.vex && d.kind == OpKind::Vec) {
        size_t k = 0;
        while (k + 1 < in.len && !(in.raw[k] == 0x0F && (in.raw[k + 1] == 0x78 || in.raw[k + 1] == 0x79))) ++k;
        if (k + 1 >= in.len) return Ext::NotMine;
        const bool immForm = in.raw[k + 1] == 0x78;
        const int len = in.raw[in.len - 2] & 63, idx = in.raw[in.len - 1] & 63;
        VOp a = E.read(d);
        if (base == "extrq") {
            if (immForm) E.write(d, E.tmpRV("X_extrq(" + a.lo + ", " + std::to_string(len) + ", " + std::to_string(idx) + ")"));
            else {
                if (ops.size() < 2 || ops[1].kind != OpKind::Vec) return Ext::NotMine;
                VOp b = E.read(ops[1]);
                E.write(d, E.tmpRV("X_extrq_r(" + a.lo + ", " + b.lo + ")"));
            }
            return Ext::Continue;
        }
        if (ops.size() < 2 || ops[1].kind != OpKind::Vec) return Ext::NotMine;
        VOp b = E.read(ops[1]);
        if (immForm) E.write(d, E.tmpRV("X_insertq(" + a.lo + ", " + b.lo + ", " + std::to_string(len) + ", " + std::to_string(idx) + ")"));
        else E.write(d, E.tmpRV("X_insertq_r(" + a.lo + ", " + b.lo + ")"));
        return Ext::Continue;
    }
    if ((base == "pextrb" || base == "pextrw" || base == "pextrd" || base == "pextrq" || base == "extractps") && ops.size() == 3) {
        const std::string fn = base == "extractps" ? "X_pextrd" : "X_" + base;
        writeOp(F, in, d, fn + "(" + X(ops[1].reg.idx) + ", " + std::to_string(imm) + ")");
        return Ext::Continue;
    }
    if (base == "pinsrb" || base == "pinsrw" || base == "pinsrd" || base == "pinsrq") {
        const Operand& s = ops[ops.size() - 2];
        VOp a = in.vex ? E.read(ops[1]) : E.read(d);
        E.write(d, E.tmpRV("X_" + base + "(" + a.lo + ", " + readOp(F, in, s) + ", " + std::to_string(imm) + ")"));
        return Ext::Continue;
    }
    if (base == "cvtsi2ss" || base == "cvtsi2sd") {
        E.needMx();
        const Operand& s = ops.back();
        VOp a = in.vex ? E.read(ops[1]) : E.read(d);
        E.write(d, E.tmpRV("X_" + base + "(mx, &_fl, " + a.lo + ", SX(" + readOp(F, in, s) + ", " + std::to_string(s.size * 8) + "))"));
        return Ext::Continue;
    }
    if (base == "cvtss2si" || base == "cvttss2si" || base == "cvtsd2si" || base == "cvttsd2si") {
        if (ops.size() != 2 || d.kind != OpKind::Reg) return Ext::NotMine;
        E.needMx();
        const bool dbl = base.find("sd2si") != std::string::npos, tr = base[3] == 't';
        VOp s = E.read(ops[1]);
        const std::string lane = dbl ? "U(" + s.lo + ").f64[0]" : "U(" + s.lo + ").f32[0]";
        const std::string iv = F.t();
        o << "  uint64_t " << iv << " = " << (dbl ? "xd_toi" : "xf_toi") << (d.size == 8 ? "64" : "32") << "(mx, &_fl, " << lane << ", " << (tr ? "1" : "0") << ");\n";
        E.commit();
        writeReg(F, d.reg, iv);
        return Ext::Continue;
    }
    if (base == "ucomiss" || base == "comiss" || base == "ucomisd" || base == "comisd") {
        if (ops.size() != 2) return Ext::NotMine;
        E.needMx();
        VOp a = E.read(ops[0]), b = E.read(ops[1]);
        const std::string t = F.t();
        o << "  unsigned " << t << " = X_comis" << base.back() << "(mx, &_fl, " << a.lo << ", " << b.lo << ", " << (base[0] == 'c' ? 1 : 0) << ");\n";
        E.commit();
        o
          << "  zf = " << t << " & 1; pf = (" << t << " >> 1) & 1; cf = (" << t << " >> 2) & 1; of = 0; sf = 0; af = 0;\n";
        return Ext::Continue;
    }
    if (base == "ptest" || base == "testps" || base == "testpd") {
        if (ops.size() != 2) return Ext::NotMine;
        VOp a = E.read(ops[0]), b = E.read(ops[1]);
        const std::string f = base == "ptest" ? "X_ptest" : "X_" + base;
        std::string z = f + "_z(" + a.lo + ", " + b.lo + ")", c = f + "_c(" + a.lo + ", " + b.lo + ")";
        if (ops[0].size == 32) {
            z = "(" + z + " & " + f + "_z(" + a.hi + ", " + b.hi + "))";
            c = "(" + c + " & " + f + "_c(" + a.hi + ", " + b.hi + "))";
        }
        o << "  zf = (uint8_t)" << z << "; cf = (uint8_t)" << c << "; of = 0; sf = 0; af = 0; pf = 0;\n";
        return Ext::Continue;
    }
    if (base == "pcmpestri" || base == "pcmpestrm" || base == "pcmpistri" || base == "pcmpistrm") {
        if (ops.size() != 3) return Ext::NotMine;
        const bool expl = base[4] == 'e', idx = base.back() == 'i';
        VOp a = E.read(ops[0]), b = E.read(ops[1]);
        const std::string fl = F.t(), res = F.t();
        const bool w = wBit(in);
        const std::string la = expl ? (w ? "(int64_t)rax" : "(int64_t)(int32_t)(uint32_t)rax") : "0";
        const std::string lb = expl ? (w ? "(int64_t)rdx" : "(int64_t)(int32_t)(uint32_t)rdx") : "0";
        o << "  unsigned " << fl << ", " << res << " = recomp_pcmpstr(" << a.lo << ", " << b.lo << ", " << la << ", " << lb << ", " << imm << ", "
          << (expl ? 0 : 1) << ", &" << fl << ");\n"
          << "  cf = " << fl << " & 1; zf = (" << fl << " >> 1) & 1; sf = (" << fl << " >> 2) & 1; of = (" << fl << " >> 3) & 1; af = 0; pf = 0;\n";
        if (idx) o << "  rcx = X_pcmpstr_idx(" << res << ", " << imm << ");\n";
        else {
            o << "  x0 = X_pcmpstr_mask(" << res << ", " << imm << ");\n";
            if (in.vex) o << "  xh0 = VZERO();\n";
        }
        return Ext::Continue;
    }
    // blendv: legacy implicit xmm0 mask, VEX explicit 4th operand
    if (base == "blendvps" || base == "blendvpd" || base == "pblendvb") {
        const std::string fn = "X_" + base;
        if (!in.vex) {
            if (ops.size() != 2) return Ext::NotMine;
            VOp a = E.read(d), b = E.read(ops[1]);
            E.write(d, E.tmpRV(fn + "(" + a.lo + ", " + b.lo + ", x0)"));
            return Ext::Continue;
        }
        if (ops.size() != 4) return Ext::NotMine;
        VOp a = E.read(ops[1]), b = E.read(ops[2]), m = E.read(ops[3]);
        const std::string lo = E.tmpRV(fn + "(" + a.lo + ", " + b.lo + ", " + m.lo + ")");
        std::string hi;
        if (d.size == 32) hi = E.tmpRV(fn + "(" + a.hi + ", " + b.hi + ", " + m.hi + ")");
        E.write(d, lo, hi);
        return Ext::Continue;
    }
    if (base == "maskmovdqu" && ops.size() == 2) {
        if (in.addr32) {  // 67 prefix: the implicit destination is [edi], not [rdi]
            F.fail(in.addr, "maskmovdqu with 32-bit address size ([edi]) is not lifted: " + in.text());
            return Ext::Terminate;
        }
        o << "  X_maskmovdqu(rdi, " << X(ops[0].reg.idx) << ", " << X(ops[1].reg.idx) << ");\n";
        return Ext::Continue;
    }
    if (!in.vex) return Ext::NotMine;

    // ================= VEX-only =================
    if (base == "permilps" || base == "permilpd") {
        const bool pd = base == "permilpd";
        if (imm >= 0) {
            VOp s = E.read(ops[1]);
            const std::string lo = E.tmpRV(std::string(pd ? "X_permilpd(" : "X_permilps(") + s.lo + ", " + std::to_string(imm) + ")");
            std::string hi;
            if (d.size == 32) hi = E.tmpRV(std::string(pd ? "X_permilpd(" : "X_permilps(") + s.hi + ", " + std::to_string(pd ? imm >> 2 : imm) + ")");
            E.write(d, lo, hi);
        } else {
            VOp a = E.read(ops[1]), b = E.read(ops[2]);
            const std::string fn = pd ? "X_permilpdv(" : "X_permilpsv(";
            const std::string lo = E.tmpRV(fn + a.lo + ", " + b.lo + ")");
            std::string hi;
            if (d.size == 32) hi = E.tmpRV(fn + a.hi + ", " + b.hi + ")");
            E.write(d, lo, hi);
        }
        return Ext::Continue;
    }
    if (base == "broadcastss" || base == "broadcastsd" || base == "pbroadcastb" || base == "pbroadcastw" || base == "pbroadcastd" ||
        base == "pbroadcastq" || base == "broadcastf128" || base == "broadcasti128") {
        VOp s = E.read(ops[1]);
        std::string v;
        if (base == "broadcastf128" || base == "broadcasti128") v = s.lo;
        else {
            const char w = base.back();
            const std::string fn = w == 'b' ? "X_bcast8" : w == 'w' ? "X_bcast16" : (base == "pbroadcastd" || base == "broadcastss") ? "X_bcast32" : "X_bcast64";
            v = E.tmpRV(fn + "(" + s.lo + ")");
        }
        E.write(d, v, v);
        return Ext::Continue;
    }
    if ((base == "insertf128" || base == "inserti128") && ops.size() == 4) {
        VOp a = E.read(ops[1]), b = E.read(ops[2]);
        if (imm & 1) E.write(d, E.tmpRV(a.lo), E.tmpRV(b.lo));
        else E.write(d, E.tmpRV(b.lo), E.tmpRV(a.hi));
        return Ext::Continue;
    }
    if ((base == "extractf128" || base == "extracti128") && ops.size() == 3) {
        VOp s = E.read(ops[1]);
        E.write(d, E.tmpRV((imm & 1) ? s.hi : s.lo));
        return Ext::Continue;
    }
    if ((base == "perm2f128" || base == "perm2i128") && ops.size() == 4) {
        VOp a = E.read(ops[1]), b = E.read(ops[2]);
        const std::string args = a.lo + ", " + a.hi + ", " + b.lo + ", " + b.hi;
        const std::string lo = E.tmpRV("X_perm2x128(" + args + ", " + std::to_string(imm & 15) + ")");
        const std::string hi = E.tmpRV("X_perm2x128(" + args + ", " + std::to_string(imm >> 4) + ")");
        E.write(d, lo, hi);
        return Ext::Continue;
    }
    if ((base == "permq" || base == "permpd") && ops.size() == 3) {
        VOp s = E.read(ops[1]);
        const std::string lo = E.tmpRV("X_permq(" + s.lo + ", " + s.hi + ", " + std::to_string(imm) + ", 0)");
        const std::string hi = E.tmpRV("X_permq(" + s.lo + ", " + s.hi + ", " + std::to_string(imm) + ", 1)");
        E.write(d, lo, hi);
        return Ext::Continue;
    }
    if ((base == "permd" || base == "permps") && ops.size() == 3) {
        VOp ix = E.read(ops[1]), s = E.read(ops[2]);
        const std::string lo = E.tmpRV("X_permd(" + s.lo + ", " + s.hi + ", " + ix.lo + ", 0)");
        const std::string hi = E.tmpRV("X_permd(" + s.lo + ", " + s.hi + ", " + ix.hi + ", 1)");
        E.write(d, lo, hi);
        return Ext::Continue;
    }
    if (base == "cvtps2ph" && ops.size() == 3) {
        E.needMx();
        VOp s = E.read(ops[1]);
        std::string lo = E.tmpRV("X_cvtps2ph(mx, &_fl, " + s.lo + ", " + std::to_string(imm) + ")");
        if (ops[1].size == 32) lo = E.tmpRV("VCAT64(" + lo + ", X_cvtps2ph(mx, &_fl, " + s.hi + ", " + std::to_string(imm) + "))");
        E.write(d, lo);
        return Ext::Continue;
    }
    if (base == "maskmovps" || base == "maskmovpd" || base == "pmaskmovd" || base == "pmaskmovq") {
        const int ew = (base.back() == 's' || base.back() == 'd') && base != "maskmovpd" ? 4 : 8;
        const std::string w = std::to_string(ew);
        if (ops.size() != 3) return Ext::NotMine;
        if (d.kind == OpKind::Vec) {  // load: dst, mask, mem
            VOp m = E.read(ops[1]);
            const std::string a = E.addr(ops[2]);
            const std::string lo = E.tmpRV("X_maskld" + w + "(" + a + ", " + m.lo + ")");
            std::string hi;
            if (d.size == 32) hi = E.tmpRV("X_maskld" + w + "(" + a + " + 16, " + m.hi + ")");
            E.write(d, lo, hi);
        } else {  // store: mem, mask, src
            VOp m = E.read(ops[1]), s = E.read(ops[2]);
            const std::string a = E.addr(d);
            o << "  X_maskst" << w << "(" << a << ", " << m.lo << ", " << s.lo << ");\n";
            if (ops[2].size == 32) o << "  X_maskst" << w << "(" << a << " + 16, " << m.hi << ", " << s.hi << ");\n";
        }
        return Ext::Continue;
    }
    if (startsWith(base, "gather") || startsWith(base, "pgather")) {
        // v[p]gather{d,q}{ps,pd,d,q} dst, [base + vindex*scale + disp], mask
        if (ops.size() != 3 || ops[1].kind != OpKind::Mem || ops[1].mem.vindex == GREG_NONE) return Ext::NotMine;
        const std::string b = startsWith(base, "p") ? base.substr(7) : base.substr(6);  // "dps", "qd", ...
        const bool qidx = b[0] == 'q';
        const bool qel = b == "dpd" || b == "qpd" || b == "dq" || b == "qq";
        const MemRef& m = ops[1].mem;
        const int ixs = m.vindexSize;
        const int count = qel ? (qidx ? ixs / 8 : d.size / 8) : (qidx ? ixs / 8 : d.size / 4);
        MemRef mb = m;
        mb.vindex = GREG_NONE;
        const std::string ba = F.t();
        o << "  uint64_t " << ba << " = " << memAddr(F, in, mb) << ";\n";
        const int mk = ops[2].reg.idx, dr = d.reg.idx, vx = m.vindex;
        if (dr == mk || dr == vx || mk == vx) {  // SDM VGATHER*: any two of dest/index/mask equal -> #UD
            F.fail(in.addr, "gather with overlapping destination/index/mask registers is #UD: " + in.text());
            return Ext::Terminate;
        }
        auto lane = [&](int r, int sz) {  // RVu pair of a register
            return std::string("RVu ") + "_" + std::to_string(r) + "_" + std::to_string(sz);
        };
        (void)lane;
        o << "  { RVu _d[2] = {U(" << X(dr) << "), U(" << (F.vecHi & (1u << dr) ? XH(dr) : std::string("VZERO()")) << ")};\n"
          << "    RVu _m[2] = {U(" << X(mk) << "), U(" << (F.vecHi & (1u << mk) ? XH(mk) : std::string("VZERO()")) << ")};\n"
          << "    RVu _x[2] = {U(" << X(vx) << "), U(" << (F.vecHi & (1u << vx) ? XH(vx) : std::string("VZERO()")) << ")};\n"
          << "    for (int _i = 0; _i < " << count << "; ++_i) {\n";
        const char* ef = qel ? "u64" : "u32";
        const int per = qel ? 2 : 4;
        o << "      int _msb = (int)(_m[_i / " << per << "]." << ef << "[_i % " << per << "] >> " << (qel ? 63 : 31) << ");\n"
          << "      int64_t _ix = " << (qidx ? "_x[_i / 2].i64[_i % 2]" : "(int64_t)_x[_i / 4].i32[_i % 4]") << ";\n"
          << "      if (_msb) _d[_i / " << per << "]." << ef << "[_i % " << per << "] = (" << (qel ? "uint64_t" : "uint32_t") << ")RD"
          << (qel ? 64 : 32) << "(" << ba << " + (uint64_t)_ix * " << int(m.scale) << "u);\n"
          << "    }\n"
          << "    for (int _i = " << count << "; _i < " << (qel ? 4 : 8) << "; ++_i) _d[_i / " << per << "]." << ef << "[_i % " << per << "] = 0;\n"
          << "    " << X(dr) << " = V(_d[0]); " << X(mk) << " = VZERO();\n";
        if (F.vecHi & (1u << dr)) o << "    " << XH(dr) << " = V(_d[1]);\n";
        if (F.vecHi & (1u << mk)) o << "    " << XH(mk) << " = VZERO();\n";
        o << "  }\n";
        return Ext::Continue;
    }
    // FMA3: f[n]madd/f[n]msub/fmaddsub/fmsubadd {132,213,231} {ps,pd,ss,sd}
    if (base[0] == 'f' && (startsWith(base, "fmadd") || startsWith(base, "fmsub") || startsWith(base, "fnmadd") || startsWith(base, "fnmsub"))) {
        if (ops.size() != 3) return Ext::NotMine;
        const std::string suf = base.substr(base.size() - 2);
        const std::string form = base.substr(base.size() - 5, 3);
        const std::string kname = base.substr(1, base.size() - 6);  // madd, msub, nmadd, nmsub, maddsub, msubadd
        int kind = kname == "madd" ? 0 : kname == "msub" ? 1 : kname == "nmadd" ? 2 : kname == "nmsub" ? 3 : kname == "maddsub" ? 4 : kname == "msubadd" ? 5 : -1;
        if (kind < 0 || (form != "132" && form != "213" && form != "231")) return Ext::NotMine;
        E.needMx();
        VOp a = E.read(ops[0]), b = E.read(ops[1]), c = E.read(ops[2]);
        const std::string fn = "X_fma" + suf, tail = ", " + form + ", " + std::to_string(kind) + ")";
        const std::string lo = E.tmpRV(fn + "(mx, &_fl, " + a.lo + ", " + b.lo + ", " + c.lo + tail);
        std::string hi;
        if (d.size == 32) hi = E.tmpRV(fn + "(mx, &_fl, " + a.hi + ", " + b.hi + ", " + c.hi + tail);
        E.write(d, lo, hi);
        return Ext::Continue;
    }
    return Ext::NotMine;
}

// ---- MMX (mm0..mm7) ------------------------------------------------------------------------
// The MMX registers alias the x87 significands (SDM Vol.1 9.5): they live in RecompCtx::st and are
// accessed through runtime/recomp_x87.h (x87_mmx_enter: TOP = 0, all tags valid; x87_mm_read/write).
// Every MMX instruction is computed with the 128-bit SSE helpers on a zero-extended 64-bit value:
// lane-wise ops take the low 64 bits; unpack-high takes bits 127:64 of the matching unpack-low;
// pack/horizontal ops pack the concatenation dest:src as one 128-bit operand. Anything else is
// refused at build time (the no-run-time-translation rule). Used by Unity's libresonanceaudio (int16<->float) and the
// SoS eboot's MMX codec paths.
bool isMmx(const Insn& in) {
    if (in.vex || in.evex) return false;
    if (in.mnem == "cvtpi2ps" || in.mnem == "cvtpi2pd") return true;  // also the m64 forms (no MMX operand)
    for (const auto& op : in.ops)
        if (op.kind == OpKind::Mmx) return true;
    return false;
}

Ext liftMmx(Fn& F, const Insn& in) {
    Em E(F, in);
    std::ostream& o = F.o();
    const auto& ops = in.ops;
    const std::string& m = in.mnem;
    auto refuse = [&](const std::string& why) {
        F.fail(in.addr, "MMX: " + why + ": " + in.text());
        o << "  recomp_trap(c, " << hx(in.addr) << ", \"unlifted mmx\");\n";
        return Ext::Terminate;
    };
    for (const auto& op : ops)
        if (op.kind == OpKind::Unsupported) return refuse("unsupported operand form");
    if (in.lock || in.rep || in.repne) return refuse("prefix");
    // x87 -> MMX transition (SDM Vol.1 9.5): every MMX instruction that names an MMX register; not
    // cvtpi2ps/cvtpi2pd with a memory source.
    bool namesMm = false;
    for (const auto& op : ops) namesMm = namesMm || op.kind == OpKind::Mmx;
    if (namesMm) o << "  x87_mmx_enter(c);\n";
    auto rd = [&](const Operand& s, int n) -> std::string {  // uint64 value of an mm register or m8..m64 (zero-extended)
        const std::string t = F.t();
        if (s.kind == OpKind::Mmx) {
            o << "  uint64_t " << t << " = x87_mm_read(c, " << int(s.reg.idx) << ");\n";
        } else if (s.kind == OpKind::Mem) {
            const std::string a = E.addr(s);
            const std::string v = E.load(s, a, n);  // emits its own statement first
            o << "  uint64_t " << t << " = VLO64(" << v << ");\n";
        } else if (s.kind == OpKind::Reg) {
            const std::string v = readOp(F, in, s);
            o << "  uint64_t " << t << " = " << v << ";\n";
        } else {
            return std::string();
        }
        return t;
    };
    auto wr = [&](const Operand& d, const std::string& v) {
        E.commit();
        o << "  x87_mm_write(c, " << int(d.reg.idx) << ", " << v << ");\n";
    };
    auto memN = [](const Operand& s, int dflt) { return (s.size == 1 || s.size == 2 || s.size == 4 || s.size == 8) ? int(s.size) : dflt; };
    const int imm = immOf(in);
    const size_t n = ops.size() - (imm >= 0 ? 1 : 0);
    if (ops.empty()) return refuse("no operands");
    const Operand& d = ops[0];

    // moves
    if (m == "movd" || m == "movq" || m == "movntq") {
        if (n != 2) return refuse("operands");
        const Operand& s = ops[1];
        if (d.kind == OpKind::Mmx) {
            std::string v = rd(s, m == "movd" ? 4 : 8);
            if (v.empty()) return refuse("source");
            if (m == "movd") v = "(" + v + " & 0xffffffffull)";
            wr(d, v);
            return Ext::Continue;
        }
        if (s.kind != OpKind::Mmx || (d.kind != OpKind::Reg && d.kind != OpKind::Mem)) return refuse("destination");
        const std::string v = rd(s, 8);
        writeOp(F, in, d, m == "movd" ? "(" + v + " & 0xffffffffull)" : v);
        return Ext::Continue;
    }
    if (m == "movq2dq") {
        if (n != 2 || d.kind != OpKind::Vec || ops[1].kind != OpKind::Mmx) return refuse("operands");
        E.write(d, E.tmpRV("VFROM64(" + rd(ops[1], 8) + ")"));
        return Ext::Continue;
    }
    if (m == "movdq2q") {
        if (n != 2 || d.kind != OpKind::Mmx || ops[1].kind != OpKind::Vec) return refuse("operands");
        wr(d, "VLO64(" + X(ops[1].reg.idx) + ")");
        return Ext::Continue;
    }
    // conversions (MXCSR rounding and flags through the SSE helpers; upper lanes zero = exact, no flags)
    if (m == "cvtpi2ps" || m == "cvtpi2pd") {
        if (n != 2 || d.kind != OpKind::Vec) return refuse("operands");
        const std::string b = rd(ops[1], 8);
        if (b.empty()) return refuse("source");
        if (m == "cvtpi2pd") {
            E.write(d, E.tmpRV("X_cvtdq2pd(VFROM64(" + b + "))"));
            return Ext::Continue;
        }
        E.needMx();
        const std::string r = E.tmpRV("X_cvtdq2ps(mx, &_fl, VFROM64(" + b + "))");
        E.write(d, E.tmpRV("VCAT64(" + r + ", VHI2LO(" + X(d.reg.idx) + "))"));  // bits 127:64 preserved
        return Ext::Continue;
    }
    if (m == "cvtps2pi" || m == "cvttps2pi" || m == "cvtpd2pi" || m == "cvttpd2pi") {
        if (n != 2 || d.kind != OpKind::Mmx) return refuse("operands");
        const Operand& s = ops[1];
        const bool pd = m[m.size() - 4] == 'd';  // cvt[t]pd2pi
        E.needMx();
        std::string src;
        if (s.kind == OpKind::Vec) src = pd ? X(s.reg.idx) : E.tmpRV("VMOVQ(" + X(s.reg.idx) + ")");
        else if (s.kind == OpKind::Mem) src = pd ? E.read(s).lo : E.tmpRV("VFROM64(" + rd(s, 8) + ")");
        else return refuse("source");
        const std::string fn = pd ? (m[3] == 't' ? "X_cvttpd2dq" : "X_cvtpd2dq") : (m[3] == 't' ? "X_cvttps2dq" : "X_cvtps2dq");
        wr(d, "VLO64(" + E.tmpRV(fn + "(mx, &_fl, " + src + ")") + ")");
        return Ext::Continue;
    }
    // GPR <-> word lanes
    if (m == "pextrw") {
        if (n != 2 || imm < 0 || d.kind != OpKind::Reg || ops[1].kind != OpKind::Mmx) return refuse("operands");
        writeOp(F, in, d, "((" + rd(ops[1], 8) + " >> " + std::to_string(16 * (imm & 3)) + ") & 0xffffull)");
        return Ext::Continue;
    }
    if (m == "pinsrw") {
        if (n != 2 || imm < 0 || d.kind != OpKind::Mmx) return refuse("operands");
        const std::string a = rd(d, 8), v = rd(ops[1], memN(ops[1], 2));
        if (v.empty()) return refuse("source");
        const int sh = 16 * (imm & 3);
        wr(d, "((" + a + " & ~(0xffffull << " + std::to_string(sh) + ")) | ((" + v + " & 0xffffull) << " + std::to_string(sh) + "))");
        return Ext::Continue;
    }
    if (m == "pmovmskb") {
        if (n != 2 || d.kind != OpKind::Reg || ops[1].kind != OpKind::Mmx) return refuse("operands");
        const std::string b = rd(ops[1], 8), t = F.t();
        o << "  uint64_t " << t << " = 0;\n  for (int _i = 0; _i < 8; ++_i) " << t << " |= ((" << b << " >> (8 * _i + 7)) & 1ull) << _i;\n";
        writeOp(F, in, d, t);
        return Ext::Continue;
    }
    if (d.kind != OpKind::Mmx) return refuse("destination");
    // shifts: by mm/m64 count or imm8 (0F 71/72/73)
    static const char* const kShift[] = {"psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"};
    for (const char* sh : kShift)
        if (m == sh) {
            const std::string a = rd(d, 8);
            std::string cnt;
            if (n == 1 && imm >= 0) cnt = "VFROM64(" + std::to_string(imm) + "ull)";
            else if (n == 2) { const std::string b = rd(ops[1], 8); if (b.empty()) return refuse("count"); cnt = "VFROM64(" + b + ")"; }
            else return refuse("operands");
            wr(d, "VLO64(" + E.tmpRV(std::string("X_") + sh + "(VFROM64(" + a + "), " + cnt + ")") + ")");
            return Ext::Continue;
        }
    if (m == "pshufw") {
        if (n != 2 || imm < 0) return refuse("operands");
        const std::string b = rd(ops[1], 8);
        if (b.empty()) return refuse("source");
        wr(d, "VLO64(" + E.tmpRV("X_pshuflw(VFROM64(" + b + "), " + std::to_string(imm) + ")") + ")");
        return Ext::Continue;
    }
    if (m == "palignr") {
        if (n != 2 || imm < 0) return refuse("operands");
        const std::string a = rd(d, 8), b = rd(ops[1], 8);
        if (b.empty()) return refuse("source");
        wr(d, "VLO64(" + E.tmpRV("X_palignr(VZERO(), VCAT64(VFROM64(" + b + "), VFROM64(" + a + ")), " + std::to_string(imm) + ")") + ")");
        return Ext::Continue;
    }
    if (m == "pabsb" || m == "pabsw" || m == "pabsd") {
        if (n != 2) return refuse("operands");
        const std::string b = rd(ops[1], 8);
        if (b.empty()) return refuse("source");
        wr(d, "VLO64(" + E.tmpRV("X_" + m + "(VFROM64(" + b + "))") + ")");
        return Ext::Continue;
    }
    // binary dest, src
    if (n != 2 || imm >= 0) return refuse("not lifted");
    const bool unpackLo = m == "punpcklbw" || m == "punpcklwd" || m == "punpckldq";
    const bool unpackHi = m == "punpckhbw" || m == "punpckhwd" || m == "punpckhdq";
    const bool packLike = m == "packsswb" || m == "packssdw" || m == "packuswb" || m == "phaddw" || m == "phaddd" || m == "phaddsw" ||
                          m == "phsubw" || m == "phsubd" || m == "phsubsw";
    static const char* const kLane[] = {"paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq", "paddsb", "paddsw",
                                        "paddusb", "paddusw", "psubsb", "psubsw", "psubusb", "psubusw", "pmullw", "pmulhw", "pmulhuw",
                                        "pmuludq", "pmaddwd", "pmaddubsw", "pmulhrsw", "pavgb", "pavgw", "pminub", "pmaxub", "pminsw",
                                        "pmaxsw", "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd", "psignb", "psignw",
                                        "psignd", "psadbw", "pand", "pandn", "por", "pxor", "pshufb"};
    bool lane = false;
    for (const char* l : kLane) lane = lane || m == l;
    if (!lane && !unpackLo && !unpackHi && !packLike) return refuse("not lifted");
    const std::string a = rd(d, 8);
    // punpckl* read m32 (SDM: PUNPCKLBW mm, mm/m32)
    std::string b = rd(ops[1], unpackLo && ops[1].kind == OpKind::Mem ? 4 : 8);
    if (b.empty()) return refuse("source");
    if (m == "pshufb") b = "(" + b + " & 0x8787878787878787ull)";  // index bits 2:0 (bit 7 zeroes): stay in the low qword
    std::string r;
    if (unpackLo) r = "VLO64(" + E.tmpRV("X_" + m + "(VFROM64(" + a + "), VFROM64(" + b + "))") + ")";
    else if (unpackHi) {
        const std::string lo = "X_punpckl" + m.substr(7);
        r = "VLO64(VHI2LO(" + E.tmpRV(lo + "(VFROM64(" + a + "), VFROM64(" + b + "))") + "))";
    } else if (packLike) {
        r = "VLO64(" + E.tmpRV("X_" + m + "(VCAT64(VFROM64(" + a + "), VFROM64(" + b + ")), VZERO())") + ")";
    } else {
        r = "VLO64(" + E.tmpRV("X_" + m + "(VFROM64(" + a + "), VFROM64(" + b + "))") + ")";
    }
    wr(d, r);
    return Ext::Continue;
}

}  // namespace recomp::lift
