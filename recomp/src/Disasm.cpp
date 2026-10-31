#include "Disasm.hpp"

#include <capstone/capstone.h>

#include <stdexcept>

namespace recomp {

namespace {

RegRef mapReg(x86_reg r) {
    switch (r) {
#define Q(n, i) case X86_REG_##n: return {i, 8, false};
#define D(n, i) case X86_REG_##n: return {i, 4, false};
#define W(n, i) case X86_REG_##n: return {i, 2, false};
#define B(n, i) case X86_REG_##n: return {i, 1, false};
#define H(n, i) case X86_REG_##n: return {i, 1, true};
        Q(RAX, 0) Q(RCX, 1) Q(RDX, 2) Q(RBX, 3) Q(RSP, 4) Q(RBP, 5) Q(RSI, 6) Q(RDI, 7)
        Q(R8, 8) Q(R9, 9) Q(R10, 10) Q(R11, 11) Q(R12, 12) Q(R13, 13) Q(R14, 14) Q(R15, 15)
        D(EAX, 0) D(ECX, 1) D(EDX, 2) D(EBX, 3) D(ESP, 4) D(EBP, 5) D(ESI, 6) D(EDI, 7)
        D(R8D, 8) D(R9D, 9) D(R10D, 10) D(R11D, 11) D(R12D, 12) D(R13D, 13) D(R14D, 14) D(R15D, 15)
        W(AX, 0) W(CX, 1) W(DX, 2) W(BX, 3) W(SP, 4) W(BP, 5) W(SI, 6) W(DI, 7)
        W(R8W, 8) W(R9W, 9) W(R10W, 10) W(R11W, 11) W(R12W, 12) W(R13W, 13) W(R14W, 14) W(R15W, 15)
        B(AL, 0) B(CL, 1) B(DL, 2) B(BL, 3) B(SPL, 4) B(BPL, 5) B(SIL, 6) B(DIL, 7)
        B(R8B, 8) B(R9B, 9) B(R10B, 10) B(R11B, 11) B(R12B, 12) B(R13B, 13) B(R14B, 14) B(R15B, 15)
        H(AH, 0) H(CH, 1) H(DH, 2) H(BH, 3)
#undef Q
#undef D
#undef W
#undef B
#undef H
        case X86_REG_RIP: return {GREG_RIP, 8, false};
        default: return {};
    }
}

// XMM0-15 / YMM0-15 (16 architectural vector registers on Zen 2; xmm16+ are EVEX-only).
bool mapVec(x86_reg r, RegRef& out) {
    if (r >= X86_REG_XMM0 && r <= X86_REG_XMM15) { out = {static_cast<int8_t>(r - X86_REG_XMM0), 16, false}; return true; }
    if (r >= X86_REG_YMM0 && r <= X86_REG_YMM15) { out = {static_cast<int8_t>(r - X86_REG_YMM0), 32, false}; return true; }
    return false;
}

}  // namespace

struct Disassembler::Impl {
    csh h = 0;
};

Disassembler::Disassembler() : impl_(std::make_unique<Impl>()) {
    if (cs_open(CS_ARCH_X86, CS_MODE_64, &impl_->h) != CS_ERR_OK) throw std::runtime_error("capstone: cs_open failed");
    cs_option(impl_->h, CS_OPT_DETAIL, CS_OPT_ON);
}

Disassembler::~Disassembler() {
    if (impl_ && impl_->h) cs_close(&impl_->h);
}

std::optional<Insn> Disassembler::decode(const uint8_t* code, size_t avail, uint64_t addr) const {
    cs_insn* ci = nullptr;
    size_t n = cs_disasm(impl_->h, code, avail < 15 ? avail : 15, addr, 1, &ci);
    if (n == 0) return std::nullopt;
    Insn in;
    in.addr = ci->address;
    in.len = static_cast<uint8_t>(ci->size);
    in.id = ci->id;
    in.mnem = ci->mnemonic;
    in.opstr = ci->op_str;
    const cs_x86& x = ci->detail->x86;
    for (size_t i = 0; i < ci->size && i < sizeof in.raw; ++i) in.raw[i] = ci->bytes[i];
    bool simdPrefix = false;  // 66/F2/F3/F0 seen
    for (size_t i = 0; i < ci->size; ++i) {  // skip legacy prefixes (REX cannot precede VEX/EVEX)
        const uint8_t b = ci->bytes[i];
        if (b == 0x66 || b == 0xf2 || b == 0xf3 || b == 0xf0) { simdPrefix = true; continue; }
        if (b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 || b == 0x64 || b == 0x65) continue;
        if (b == 0x67) { in.addr32 = true; continue; }
        in.vex = (b == 0xc4 || b == 0xc5);
        in.evex = (b == 0x62);
        break;
    }
    // A 66/F2/F3/F0 prefix before VEX/EVEX is #UD (SDM Vol.2 2.3.2); capstone still decodes e.g.
    // 66 C5 F8 58 C1 as vaddps. Treat it as undecodable so the build fails instead of lifting it.
    if ((in.vex || in.evex) && simdPrefix) {
        cs_free(ci, 1);
        return std::nullopt;
    }
    for (int i = 0; i < 4; ++i) {
        if (x.prefix[i] == X86_PREFIX_LOCK) in.lock = true;
        if (x.prefix[i] == X86_PREFIX_REP) in.rep = true;
        if (x.prefix[i] == X86_PREFIX_REPNE) in.repne = true;
        if (x.prefix[i] == X86_PREFIX_ADDRSIZE) in.addr32 = true;
    }
    for (int i = 0; i < x.op_count; ++i) {
        const cs_x86_op& o = x.operands[i];
        Operand op;
        op.size = o.size;
        switch (o.type) {
            case X86_OP_REG:
                if (mapVec(o.reg, op.reg)) { op.kind = OpKind::Vec; op.size = op.reg.size; break; }
                if (o.reg >= X86_REG_MM0 && o.reg <= X86_REG_MM7) {
                    op.kind = OpKind::Mmx;
                    op.reg.idx = static_cast<int8_t>(o.reg - X86_REG_MM0);
                    op.reg.size = 8;
                    op.size = 8;
                    break;
                }
                op.reg = mapReg(o.reg);
                op.kind = op.reg.valid() ? OpKind::Reg : OpKind::Unsupported;
                break;
            case X86_OP_IMM:
                op.kind = OpKind::Imm;
                op.imm = o.imm;
                break;
            case X86_OP_MEM: {
                op.kind = OpKind::Mem;
                op.mem.disp = o.mem.disp;
                op.mem.scale = static_cast<uint8_t>(o.mem.scale);
                // In 64-bit mode CS/DS/ES/SS overrides are ignored (base 0, no limit
                // checks; SDM Vol.1 3.3.7.1): only FS/GS change the address.
                op.mem.seg = o.mem.segment == X86_REG_INVALID || o.mem.segment == X86_REG_CS || o.mem.segment == X86_REG_DS ||
                                     o.mem.segment == X86_REG_ES || o.mem.segment == X86_REG_SS
                                 ? Seg::None
                             : o.mem.segment == X86_REG_FS ? Seg::FS
                             : o.mem.segment == X86_REG_GS ? Seg::GS
                                                           : Seg::Other;
                // 0x67: 32-bit address size. Base/index are 32-bit GPRs and the sum wraps to 32
                // bits (zero-extended); EIP-relative is not supported.
                op.mem.addr32 = in.addr32;
                const unsigned regBytes = in.addr32 ? 4 : 8;
                if (o.mem.base != X86_REG_INVALID) {
                    RegRef b = mapReg(o.mem.base);
                    if (!b.valid() || b.high8 || (b.idx == GREG_RIP ? in.addr32 : b.size != regBytes)) op.kind = OpKind::Unsupported;
                    op.mem.base = b.idx;
                }
                if (o.mem.index != X86_REG_INVALID) {
                    RegRef vx;
                    if (mapVec(o.mem.index, vx)) {  // VSIB (gathers): index is a vector register
                        op.mem.vindex = vx.idx;
                        op.mem.vindexSize = vx.size;
                        break;
                    }
                    RegRef ix = mapReg(o.mem.index);
                    if (!ix.valid() || ix.high8 || ix.size != regBytes) op.kind = OpKind::Unsupported;
                    op.mem.index = ix.idx;
                }
                break;
            }
            default:
                op.kind = OpKind::Unsupported;
        }
        in.ops.push_back(op);
    }
    cs_free(ci, 1);
    return in;
}

const char* gregName64(int idx) {
    static const char* n[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                              "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    return (idx >= 0 && idx < 16) ? n[idx] : "?";
}

}  // namespace recomp
