// System instructions (item RC-SYS): rdtsc, rdtscp, rdpid, cpuid, xgetbv, rd/wr fs/gs base.
// Semantics: Intel SDM Vol.2 / AMD APM Vol.3 instruction pages; values from recomp_rt.h
// (recomp_rdtsc / recomp_tsc_aux / recomp_cpuid, docs/CPUID_PS5.md).
#include "LiftInternal.hpp"

#include <capstone/x86.h>

namespace recomp::lift {

Ext liftSys(Fn& F, const Insn& in) {
    std::ostream& o = F.o();
    const auto& ops = in.ops;
    switch (in.id) {
        case X86_INS_RDTSC:
            o << "  { uint64_t _t = recomp_rdtsc(); rax = (uint32_t)_t; rdx = _t >> 32; }\n";
            return Ext::Continue;
        case X86_INS_RDTSCP:
            // waits until all earlier instructions (incl. loads) have executed: full fence first
            o << "  __atomic_thread_fence(__ATOMIC_SEQ_CST);\n"
              << "  { uint64_t _t = recomp_rdtsc(); rax = (uint32_t)_t; rdx = _t >> 32; rcx = recomp_tsc_aux(); }\n";
            return Ext::Continue;
        case X86_INS_RDPID:
            if (ops.size() != 1 || ops[0].kind != OpKind::Reg) return Ext::NotMine;
            writeReg(F, RegRef{ops[0].reg.idx, 8, false}, "(uint64_t)recomp_tsc_aux()");  // r64 in 64-bit mode
            return Ext::Continue;
        case X86_INS_CPUID:
            o << "  { uint32_t _o[4]; recomp_cpuid((uint32_t)rax, (uint32_t)rcx, _o); rax = _o[0]; rbx = _o[1]; rcx = _o[2]; rdx = _o[3]; }\n";
            return Ext::Continue;
        case X86_INS_XGETBV:
            o << "  if ((uint32_t)rcx == 0) { rax = (uint32_t)RECOMP_XCR0; rdx = 0; }\n"
              << "  else if ((uint32_t)rcx == 1) {";
            simdSpill(F);  // XINUSE reads the vector state
            o << "  uint64_t _u = x87_xinuse(c); rax = (uint32_t)_u; rdx = _u >> 32; }\n"
              << "  else ";
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            return Ext::Continue;
        case X86_INS_RDFSBASE: case X86_INS_RDGSBASE:
            if (ops.size() != 1 || ops[0].kind != OpKind::Reg) return Ext::NotMine;
            writeReg(F, ops[0].reg, in.id == X86_INS_RDFSBASE ? "c->fs_base" : "c->gs_base");  // r32 form zero-extends
            return Ext::Continue;
        case X86_INS_WRFSBASE: case X86_INS_WRGSBASE: {
            if (ops.size() != 1 || ops[0].kind != OpKind::Reg) return Ext::NotMine;
            const std::string v = F.t();
            o << "  uint64_t " << v << " = " << readReg(ops[0].reg) << ";\n"
              << "  if ((uint64_t)((int64_t)(" << v << " << 16) >> 16) != " << v << ") ";  // non-canonical: #GP(0)
            emitFault(F, in, "RECOMP_EXC_GP", "0");
            o << "  " << (in.id == X86_INS_WRFSBASE ? "c->fs_base" : "c->gs_base") << " = " << v << ";\n";
            return Ext::Continue;
        }
        default:
            return Ext::NotMine;
    }
}

}  // namespace recomp::lift
