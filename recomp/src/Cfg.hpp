// Code discovery: functions, basic blocks, jump tables, address-taken code.
// Policy (the no-run-time-translation rule): anything we cannot discover statically becomes a
// build-time diagnostic or a runtime hard failure. Nothing is interpreted.
#pragma once
#include "Disasm.hpp"
#include "Elf.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace recomp {

// One LSDA call-site range whose calls pass stack arguments (ps5link .csargs.txt / recompc --call-args):
// the unwinder pops DW_CFA_GNU_args_size bytes before entering the landing pad, so the post-call check
// compares the target rsp against rsp + 8 + args.
struct CallSiteArgs {
    uint64_t begin = 0, end = 0, args = 0;
};

struct JumpTable {
    uint64_t jumpAddr = 0;   // address of the indirect jmp
    uint64_t tableAddr = 0;  // address of entry 0
    uint64_t loadAddr = 0;   // the instruction that loads the entry (the jmp itself for `jmp [T+i*8]`)
    uint64_t relBase = 0;    // relative tables: entries are relative to this base (the lea value)
    unsigned entrySize = 0;  // 4 (relative to base) or 8 (absolute)
    bool relative = false;
    uint64_t hoistedLea = 0;     // entry-block `lea reg,[rip+T]` the base was taken from (base hoisted above a loop)
    int8_t hoistedReg = -1;      // its register (not rsp/rbp); explore() proves no other write (or call, if caller-saved) on any path
    int8_t baseReg = -1;         // relative add-form tables: the register holding the base at the add; explore()
                                 // proves on every path that it holds relBase (provenHoistedBase), else drops the table
    bool deferredBase = false;   // hoisted base with several rip-leas into the register: the value is taken from the
                                 // reaching definitions once the function is explored (provenHoistedBase), then read
    int64_t entryDisp = 0;       // `movsxd d, [b + i*4 + entryDisp]`
    uint64_t boundCount = 0;     // bounded tables: number of entries the guard admits
    std::set<uint64_t> bridgeJumps; // unconditional edges skipped while walking back to a hoisted table base
    bool bounded = false;    // bound proven from cmp/ja guard
    bool speculative = false; // hoisted base without a proven bound: once explore() proves the base, entries are read until
                              // the first that is not an instruction boundary of this function; others dispatch through the
                              // function table (eboot 0x1960018 / 0x19601ba, UTF-8 tables indexed through lea/sbb)
    bool relShape = false;   // diagnostics: `movsxd d,[b+i*4]; add y,x; jmp y` seen (a relative table whose base or bound was not proven)
    uint64_t guardAddr = 0;  // the ja/jae guard (bounded tables); only its fall-through may enter (guard, jumpAddr]
    uint64_t guardLo = 0;    // if set: the guard bounds a register the index was copied from at guardLo-1 insn; (guardLo, jumpAddr] must then be entered only by fall-through
    std::vector<uint64_t> targets;  // in table order (may repeat)
    // Bounded tables: for each instruction in (guardAddr, table load], the GPR
    // that holds the (still unconsumed) index on entry to it. Lets a second
    // path into the guarded range be accepted when it carries its own guard.
    std::map<uint64_t, int8_t> indexRegAt;
};

struct BasicBlock {
    uint64_t start = 0, end = 0;  // [start, end)
    std::vector<uint64_t> insnAddrs;
    std::vector<uint64_t> succs;  // intra-function successors
};

struct Function {
    uint64_t entry = 0;
    std::string name;
    std::map<uint64_t, Insn> insns;                // all reached instructions
    std::map<uint64_t, BasicBlock> blocks;         // by start
    std::set<uint64_t> leaders;
    std::map<uint64_t, JumpTable> jumpTables;      // by jmp address
    std::set<uint64_t> tailCalls;                  // jmp/jcc sites whose target is another function
    std::set<uint64_t> fallTail;                   // insns whose fallthrough enters another function
};

struct Diagnostic {
    uint64_t addr;
    std::string msg;
};

class Program {
public:
    Program(const ElfFile& elf, const Disassembler& dis) : elf_(elf), dis_(dis) {}
    void discover(const std::vector<uint64_t>& extraSeeds = {});

    const std::map<uint64_t, Function>& functions() const { return funcs_; }
    // Guest addresses that are valid indirect-call/jump targets but land at
    // an instruction inside an already discovered function.  The lifter
    // emits one table alias for each address and dispatches into the
    // containing function after restoring its architectural state.
    const std::map<uint64_t, uint64_t>& entryAliases() const { return aliases_; }
    // C++ landing pads by function start (ps5link .lpads.txt): explored with their function and made interior
    // entries (aliases) so an exception resume can dispatch to them (recomp_unwind_land).
    void setLandingPads(std::map<uint64_t, std::vector<uint64_t>> pads) { landingPads_ = std::move(pads); }
    // LSDA call sites that pass stack arguments (recompc --call-args), sorted by begin; returns the
    // DW_CFA_GNU_args_size in effect at a call, or 0 when the call is not a protected call site.
    void setCallArgs(std::vector<CallSiteArgs> v) {
        std::sort(v.begin(), v.end(), [](const CallSiteArgs& a, const CallSiteArgs& b) { return a.begin < b.begin; });
        callArgs_ = std::move(v);
    }
    uint64_t callArgsAt(uint64_t pc) const {
        auto it = std::upper_bound(callArgs_.begin(), callArgs_.end(), pc,
                                   [](uint64_t p, const CallSiteArgs& c) { return p < c.begin; });
        if (it == callArgs_.begin()) return 0;
        --it;
        return pc < it->end ? it->args : 0;
    }
    size_t landingPadAliases() const { return landingPadAliases_; }
    const std::vector<Diagnostic>& errors() const { return errors_; }
    const std::vector<Diagnostic>& warnings() const { return warnings_; }
    const ElfFile& elf() const { return elf_; }
    bool isFunctionEntry(uint64_t a) const { return funcs_.count(a) != 0; }

private:
    bool explore(Function& f);  // returns true if new function seeds were added
    void buildBlocks(Function& f);
    std::optional<Insn> decodeAt(uint64_t addr);
    bool resolveJumpTable(Function& f, const Insn& jmp, JumpTable& out);
    bool readJumpTable(const Insn& jmp, JumpTable& jt);  // entries -> jt.targets, once tableAddr/relBase are known
    void scanAddressTaken();
    std::optional<uint64_t> containingFunction(uint64_t addr) const;

    const ElfFile& elf_;
    const Disassembler& dis_;
    std::map<uint64_t, Function> funcs_;
    std::map<uint64_t, uint64_t> aliases_; // interior guest address -> function entry
    std::map<uint64_t, std::vector<uint64_t>> landingPads_;
    std::vector<CallSiteArgs> callArgs_;
    size_t landingPadAliases_ = 0;
    std::set<uint64_t> seeds_;
    std::map<uint64_t, Insn> decodeCache_;
    // Non-executable addresses referenced by decoded code (RIP-relative or
    // absolute memory operands / LEAs): jump-table bases, globals. An unbounded
    // jump table never extends into the next referenced address.
    std::set<uint64_t> dataRefs_;
    std::vector<Diagnostic> errors_, warnings_;
};

bool isCondJump(const Insn& in);
bool isUncondJump(const Insn& in);
bool isCall(const Insn& in);
bool isRet(const Insn& in);
// No-fallthrough instructions, including user-mode privileged faults.
bool isTrap(const Insn& in);

}  // namespace recomp
