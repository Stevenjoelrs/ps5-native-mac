// Decoder abstraction. Capstone today; the rest of the recompiler only sees
// these structs, so swapping to Zydis (tracker: RC-DEC-ZYDIS) is local.
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace recomp {

// Guest general purpose register index (SysV numbering by encoding).
enum GReg : int8_t {
    RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15,
    GREG_RIP = 16, GREG_NONE = -1
};

enum class Seg : uint8_t { None, FS, GS, Other };

struct RegRef {
    int8_t idx = GREG_NONE;  // 0..15, or GREG_RIP
    uint8_t size = 0;        // bytes: 1,2,4,8
    bool high8 = false;      // AH/CH/DH/BH
    bool valid() const { return idx != GREG_NONE; }
};

// Vec: an XMM/YMM register; reg.idx = 0..15 and size = 16 (xmm) or 32 (ymm).
// Mmx: an MMX register mm0..mm7; reg.idx = 0..7, size 8 (aliases the x87 significands; LiftSimd.cpp liftMmx).
enum class OpKind : uint8_t { None, Reg, Imm, Mem, Vec, Unsupported, Mmx };

struct MemRef {
    Seg seg = Seg::None;
    int8_t base = GREG_NONE;   // 0..15 or GREG_RIP
    int8_t index = GREG_NONE;  // 0..15
    uint8_t scale = 1;
    int64_t disp = 0;
    int8_t vindex = GREG_NONE;  // VSIB vector index register (gathers), 0..15
    uint8_t vindexSize = 0;     // 16 or 32
    bool addr32 = false;        // 0x67 address size: the effective address is computed mod 2^32
};

struct Operand {
    OpKind kind = OpKind::None;
    uint8_t size = 0;  // bytes
    RegRef reg;
    int64_t imm = 0;
    MemRef mem;
};

struct Insn {
    uint64_t addr = 0;
    uint8_t len = 0;
    unsigned id = 0;  // decoder-specific instruction id (capstone x86_insn)
    std::string mnem;
    std::string opstr;
    std::vector<Operand> ops;
    bool lock = false, rep = false, repne = false;
    bool vex = false;    // VEX-encoded (AVX/AVX2/FMA/F16C/BMI): 128-bit forms zero the upper ymm half
    bool evex = false;   // EVEX (AVX-512): not a PS5 (Zen 2) feature, always refused
    bool addr32 = false; // 0x67 address-size prefix (string ops would use esi/edi/ecx)
    uint8_t raw[15] = {};  // instruction bytes (imm8 predicates, prefix checks)
    uint64_t next() const { return addr + len; }
    std::string text() const { return mnem + (opstr.empty() ? "" : " " + opstr); }
};

class Disassembler {
public:
    Disassembler();
    ~Disassembler();
    Disassembler(const Disassembler&) = delete;
    Disassembler& operator=(const Disassembler&) = delete;
    // Decode one instruction at addr from code[0..avail). nullopt = invalid encoding.
    std::optional<Insn> decode(const uint8_t* code, size_t avail, uint64_t addr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

const char* gregName64(int idx);

}  // namespace recomp
