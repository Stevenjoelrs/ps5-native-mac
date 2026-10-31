// Shared internals of the C lifter. LiftC.cpp holds the integer/control-flow
// core; LiftSimd.cpp (SSE..AVX2/FMA/F16C, MXCSR) and LiftString.cpp (string
// ops, 8/16-bit div, BMI) extend it through liftExt(). Kept in separate files
// so the integer core and the extensions can be reviewed/edited independently.
#pragma once
#include "Cfg.hpp"

#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

namespace recomp::lift {

// A single emitted function's state.
struct Fn {
    const Program* prog = nullptr;
    const Function* f = nullptr;
    std::ostream* out = nullptr;
    std::vector<Diagnostic>* bad = nullptr;
    std::string symbolPrefix;
    bool rbpFrame = false;  // push rbp; mov rbp,rsp prologue → rbp-relative is stack
    bool stackPrivate = true;  // no stack address escapes: rsp/rbp-frame accesses may skip barriers
    int tmp = 0;
    // LOCK-prefixed read-modify-write being emitted as a CAS loop: the memory
    // destination (ops[0]) reads the loop's snapshot `_lo` and writes `_ln`.
    bool lockMode = false;
    const Insn* lockInsn = nullptr;
    // Vector state (LiftSimd.cpp): which xmm low halves / ymm upper halves are
    // kept in locals, and whether the function touches MXCSR-dependent state.
    uint16_t vecLo = 0, vecHi = 0;
    bool usesMx = false;
    // The function loads rsp from memory (`mov rsp, [m]`: libunwind jumpto, longjmp, context switches): its `ret` and
    // unresolved indirect `jmp` are non-local transfers (recomp_rt.h RECOMP_UNWIND_*): the target rsp and pc go to
    // RecompCtx module_context_reserved / dispatch_pc and the native frames return until the guest frame whose
    // post-call rsp matches resumes at the target (emitCall's check, recomp_unwind_land).
    bool nonLocal = false;

    std::ostream& o() { return *out; }
    std::string t() { return "t" + std::to_string(tmp++); }
    void fail(uint64_t a, const std::string& m) { bad->push_back({a, m}); }
};

std::string hx(uint64_t v);
std::string ga(uint64_t v);
const char* R(int i);
bool memIsStack(const Fn& F, const MemRef& m);
std::string memAddr(Fn& F, const Insn& in, const MemRef& m, uint64_t* constOut = nullptr);
std::string readMem(Fn& F, const Insn& in, const Operand& op);
std::string readReg(const RegRef& r);
std::string readOp(Fn& F, const Insn& in, const Operand& op);
void writeReg(Fn& F, const RegRef& r, const std::string& val);
void writeOp(Fn& F, const Insn& in, const Operand& op, const std::string& val);
void emitSZP(Fn& F, const std::string& res, int bits);
void spill(Fn& F);
void fill(Fn& F);
// Precise guest exception at `in` (state before the instruction): spill, recomp_raise, then resume
// through the address table if the hook returns. Emits one statement (a braced block). `trap`: the
// reported guest pc is the next instruction (int3), else the faulting one.
void emitFault(Fn& F, const Insn& in, const char* vector, const std::string& info = "0", bool trap = false);

// ---- extensions ------------------------------------------------------------
enum class Ext { NotMine, Continue, Terminate };
// String ops (LiftString.cpp) and SIMD (LiftSimd.cpp). Called for instructions
// the integer core does not handle.
Ext liftExt(Fn& F, const Insn& in);
Ext liftString(Fn& F, const Insn& in);
Ext liftSimd(Fn& F, const Insn& in);
// MMX (an operand is mm0..mm7): dispatched before operand screening (LiftSimd.cpp). The MMX registers live
// in RecompCtx::st (x87 aliasing, runtime/recomp_x87.h x87_mm_read/x87_mm_write/x87_mmx_enter).
bool isMmx(const Insn& in);
Ext liftMmx(Fn& F, const Insn& in);
// x87 / FWAIT / FXSAVE-XSAVE family / EMMS (LiftX87.cpp), dispatched before operand screening
// because capstone's ST(i) operands are not modelled.
bool isX87(const Insn& in);
// rdtsc rdtscp rdpid cpuid xgetbv rd/wr fs/gs base (LiftSys.cpp)
Ext liftSys(Fn& F, const Insn& in);
Ext liftX87(Fn& F, const Insn& in);
// 8/16-bit DIV/IDIV (LiftString.cpp); `a` names the C local holding the divisor.
void liftDiv816(Fn& F, const Insn& in, bool sg, const std::string& a);
// Vector-register bookkeeping (LiftSimd.cpp).
void simdScan(Fn& F);      // decide which vector registers get locals
void simdPrologue(Fn& F);  // declare + fill them
void simdSpill(Fn& F);     // locals -> RecompCtx
void simdFill(Fn& F);      // RecompCtx -> locals

}  // namespace recomp::lift
