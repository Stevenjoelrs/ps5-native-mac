// x86-64 -> C lifter. The emitted C is compiled by clang for arm64 (Mach-O on
// macOS, ELF on Linux); LLVM does register allocation, flag DCE and NEON
// selection. See PLAN_NATIVE_MAC.md §A for why C/LLVM rather than a direct
// arm64 emitter.
#pragma once
#include "Cfg.hpp"

#include <ostream>
#include <string>
#include <vector>

namespace recomp {

struct LiftOptions {
    bool checkReturns = true;  // emit RECOMP_CHECK_RET return-address validation
    // Prefix all emitted function/table symbols so several translated images
    // (eboot plus PRXs) can be linked into one launcher binary. Empty keeps
    // the historical recomp_table/f_<address> names.
    std::string symbolPrefix;
};

struct LiftResult {
    std::vector<Diagnostic> unsupported;  // instructions the lifter cannot express
    size_t functions = 0, instructions = 0;
};

LiftResult liftProgram(const Program& prog, std::ostream& out, const LiftOptions& opt);

}  // namespace recomp
