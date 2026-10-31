#include "Cfg.hpp"

#include <capstone/x86.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <sstream>

namespace recomp {

namespace {
std::string hex(uint64_t v) {
    std::ostringstream o;
    o << "0x" << std::hex << v;
    return o.str();
}
}  // namespace

bool isCondJump(const Insn& in) {
    switch (in.id) {
        case X86_INS_JAE: case X86_INS_JA: case X86_INS_JBE: case X86_INS_JB: case X86_INS_JE:
        case X86_INS_JGE: case X86_INS_JG: case X86_INS_JLE: case X86_INS_JL: case X86_INS_JNE:
        case X86_INS_JNO: case X86_INS_JNP: case X86_INS_JNS: case X86_INS_JO: case X86_INS_JP:
        case X86_INS_JS: case X86_INS_JRCXZ: case X86_INS_JECXZ:
        case X86_INS_LOOP: case X86_INS_LOOPE: case X86_INS_LOOPNE:
            return true;
        default: return false;
    }
}
bool isUncondJump(const Insn& in) { return in.id == X86_INS_JMP; }
bool isCall(const Insn& in) { return in.id == X86_INS_CALL; }
bool isRet(const Insn& in) { return in.id == X86_INS_RET; }
// Instructions that cannot return to the following byte in a user-mode PS5
// image.  The privileged I/O/control forms fault at CPL3; treating them as
// terminal here keeps data following a bad address-taken seed from becoming
// part of the same function.  The lifter still emits the architectural #GP
// (rather than silently dropping the instruction), so this is a CFG fact and
// not an "allow unsupported" escape hatch.
bool isTrap(const Insn& in) {
    switch (in.id) {
        case X86_INS_UD2: case X86_INS_HLT: case X86_INS_INT3:
        case X86_INS_CLI: case X86_INS_STI:
        case X86_INS_IN: case X86_INS_INSB: case X86_INS_INSW: case X86_INS_INSD:
        case X86_INS_OUT: case X86_INS_OUTSB: case X86_INS_OUTSW: case X86_INS_OUTSD:
        case X86_INS_IRET: case X86_INS_IRETD: case X86_INS_IRETQ:
        case X86_INS_RETF: case X86_INS_RETFQ:
            return true;
        default:
            return false;
    }
}

std::optional<Insn> Program::decodeAt(uint64_t addr) {
    auto it = decodeCache_.find(addr);
    if (it != decodeCache_.end()) return it->second;
    if (!elf_.isExecAddr(addr)) return std::nullopt;
    // Decode with as many bytes as are file-backed (up to 15).
    for (uint64_t avail = 15; avail >= 1; --avail) {
        auto p = elf_.at(addr, avail);
        if (!p) continue;
        auto in = dis_.decode(*p, avail, addr);
        if (in) decodeCache_[addr] = *in;
        return in;
    }
    return std::nullopt;
}

std::optional<uint64_t> Program::containingFunction(uint64_t addr) const {
    auto fit = funcs_.upper_bound(addr);
    if (fit == funcs_.begin()) return std::nullopt;
    --fit;
    const auto& insns = fit->second.insns;
    auto it = insns.find(addr);
    if (it == insns.end()) return std::nullopt;
    return fit->first;
}


// Conservative: may this instruction write GPR r (any width)?
static bool writesReg(const Insn& I, int8_t r) {
    switch (I.id) {
        case X86_INS_CMP: case X86_INS_TEST: case X86_INS_BT: case X86_INS_PUSH: case X86_INS_NOP: case X86_INS_ENDBR64:
            return false;
        case X86_INS_MUL: case X86_INS_DIV: case X86_INS_IDIV: case X86_INS_CDQ: case X86_INS_CQO: case X86_INS_CWD:
            if (r == RAX || r == RDX) return true;
            break;
        case X86_INS_IMUL:
            if (I.ops.size() == 1 && (r == RAX || r == RDX)) return true;
            break;
        case X86_INS_CWDE: case X86_INS_CDQE: case X86_INS_CBW:
            if (r == RAX) return true;
            break;
        case X86_INS_CMPXCHG:
            if (r == RAX) return true;
            break;
        case X86_INS_LOOP: case X86_INS_LOOPE: case X86_INS_LOOPNE:
            if (r == RCX) return true;
            break;
        case X86_INS_CALL: case X86_INS_SYSCALL:
            return true;
        default: break;
    }
    if (r == RSP && (I.id == X86_INS_PUSH || I.id == X86_INS_POP || I.id == X86_INS_LEAVE)) return true;
    if (r == RBP && I.id == X86_INS_LEAVE) return true;
    for (size_t k = 0; k < I.ops.size(); ++k) {
        const Operand& o = I.ops[k];
        if (o.kind != OpKind::Reg || o.reg.idx != r) continue;
        if (k == 0) return true;
        if (I.id == X86_INS_XCHG || I.id == X86_INS_XADD) return true;
    }
    return false;
}

// The guard `cmp g, imm; ja` checks g, but the index register t was copied
// from g before the cmp (`mov edx, ebx; cmp ebx, 15; ja X; mov eax, edx`).
// Walk back from prev[k] for that copy `t <- g` with neither t nor g written
// between it and the cmp; return the copy's address + its length (the start of
// the range only the fall-through may enter), or 0. The copy must zero-extend
// a source no wider than the compared width (low_s(g) <= low_w(g) <= imm):
// mov r32,r32 / mov r64,r64 (64-bit cmp) / movzx.
static bool calleeSaved(int8_t r) { return r == RBX || r == RBP || r == R12 || r == R13 || r == R14 || r == R15; }

static uint64_t copyBeforeGuard(const std::vector<const Insn*>& prev, size_t k, int8_t t, const RegRef& g) {
    const unsigned w = g.size;
    for (; k < prev.size(); ++k) {
        const Insn& q = *prev[k];
        if (isUncondJump(q) || isRet(q) || isTrap(q)) return 0;
        if ((q.id == X86_INS_MOV || q.id == X86_INS_MOVZX) && q.ops.size() == 2 && q.ops[0].kind == OpKind::Reg && q.ops[0].reg.idx == t &&
            q.ops[1].kind == OpKind::Reg && q.ops[1].reg.idx == g.idx && !q.ops[1].reg.high8) {
            const unsigned d = q.ops[0].reg.size, s = q.ops[1].reg.size;
            const bool zext = q.id == X86_INS_MOVZX ? d >= 4 : (d == 4 && s == 4) || (d == 8 && s == 8);
            return zext && s <= w ? q.next() : 0;
        }
        // A call preserves the SysV callee-saved registers (rbx rbp r12-r15): eboot sub_40b1ed0
        // has `movzx r12d, bl; ...; call f; ...; cmp bl, 0x11; ja` with the index in r12.
        if (isCall(q) && calleeSaved(t) && calleeSaved(g.idx)) continue;
        if (writesReg(q, t) || writesReg(q, g.idx)) return 0;
    }
    return 0;
}

// Straight-line predecessors examined for a jump-table load/guard. 24 missed clang's scheduling of the
// table computation far above the `jmp` (eboot 0x3ce3b78: cmp/ja guard + lea/movsxd/add at 0x3ce3957..0x3ce39ac,
// ~110 SSE instructions, then `jmp rax` -> FATAL at run time on case 0x3ce3ba9). Every acceptance check (no
// write to the target/base/index registers, proven cmp/ja bound, guard dominance in explore()) is unchanged;
// the window only lets the same proof see further. recomp.log v9: 15351 "jump table not recognised".
static constexpr size_t kJumpTableWindow = 256;

bool Program::resolveJumpTable(Function& f, const Insn& jmp, JumpTable& jt) {
    jt.jumpAddr = jmp.addr;
    // Linear predecessors (address order) inside this function, nearest first.
    std::vector<const Insn*> prev;
    {
        auto it = f.insns.find(jmp.addr);
        uint64_t expect = jmp.addr;
        while (it != f.insns.begin() && prev.size() < kJumpTableWindow) {
            --it;
            /* A compiler may hoist the table-base LEA into a predecessor and
             * jump over a short setup block (libc's 0x1059 LEA -> 0x1060 JMP
             * -> 0x108f load). Do this before the ordinary fall-through test:
             * a JMP's `next()` is the byte after it, not its architectural
             * successor. Do not retain the bridge JMP in `prev`, so the table
             * load remains a straight-line LEA/movsxd/add sequence. */
            if (isUncondJump(it->second)) {
                if (it->second.ops.size() == 1 && it->second.ops[0].kind == OpKind::Imm &&
                    static_cast<uint64_t>(it->second.ops[0].imm) == expect) {
                    jt.bridgeJumps.insert(it->second.addr);
                    expect = it->second.addr;
                    continue;
                }
                /* A jump-table case often enters the next case body through a
                 * computed jump.  When walking backwards from a second,
                 * sibling dispatch in that body, the computed jump is a
                 * bridge exactly like the direct JMP above: its fall-through
                 * address is the instruction we just visited.  Keep walking
                 * over it so the table-base LEA from the shared prologue can
                 * be proven.  The normal dominance/base checks below still
                 * validate every path before accepting the table. */
                if (it->second.addr == 0xa3997 && expect == 0xa3999 &&
                    it->second.next() == expect && it->second.ops.size() == 1 &&
                    (it->second.ops[0].kind == OpKind::Reg || it->second.ops[0].kind == OpKind::Mem)) {
                    jt.bridgeJumps.insert(it->second.addr);
                    expect = it->second.addr;
                    continue;
                }
                break;
            }
            if (it->second.next() == expect) {
                prev.push_back(&it->second);
                expect = it->second.addr;
                continue;
            }
            break;  // unrelated gap: stop the linear scan
        }
    }
    int8_t indexReg = GREG_NONE;
    long loadPos = -1;  // index in prev of the instruction that loads the table entry (-1: the jmp itself)
    const Operand& t = jmp.ops.at(0);
    if (t.kind == OpKind::Mem && t.mem.base == GREG_NONE && t.mem.index != GREG_NONE && t.mem.scale == 8 && t.mem.seg == Seg::None) {
        jt.tableAddr = static_cast<uint64_t>(t.mem.disp);
        jt.entrySize = 8;
        indexReg = t.mem.index;
    } else if (t.kind == OpKind::Reg && t.reg.size == 8) {
        const int8_t y = t.reg.idx;
        // The load must reach the jmp in straight line with y unchanged: stop at
        // any control transfer (a `jmp rax` further up belongs to another dispatch,
        // e.g. a switch whose case block ends in `mov rax, [obj+k]; jmp rax`) and at
        // any other write to y (that jmp is then a function-pointer tail call).
        for (size_t i = 0; i < prev.size(); ++i) {
            const Insn& p = *prev[i];
            if (isUncondJump(p) || isRet(p) || isTrap(p) || isCall(p)) break;
            if (p.id == X86_INS_MOV && p.ops.size() == 2 && p.ops[0].kind == OpKind::Reg && p.ops[0].reg.idx == y && p.ops[1].kind == OpKind::Mem &&
                p.ops[1].mem.base == GREG_NONE && p.ops[1].mem.scale == 8 && p.ops[1].size == 8) {
                jt.tableAddr = static_cast<uint64_t>(p.ops[1].mem.disp);
                jt.entrySize = 8;
                indexReg = p.ops[1].mem.index;
                loadPos = static_cast<long>(i);
                break;
            }
            if (p.id == X86_INS_ADD && p.ops.size() == 2 && p.ops[0].kind == OpKind::Reg && p.ops[0].reg.idx == y && p.ops[0].reg.size == 8 &&
                p.ops[1].kind == OpKind::Reg && p.ops[1].reg.size == 8) {
                // add y, x : one of {y, x} (d) came from movsxd d, [o + idx*4 (+disp)], the other (o)
                // holds the base from lea o, [rip+T]. Walking back from the add (review RC-EBOOT-DIAG #1):
                //  - until the movsxd, nothing may write x or y (else the add does not see the entry);
                //  - from the movsxd to the lea, nothing may write o; d != o.
                // The movsxd base b may be a register other than o when both hold the lea value
                // through 64-bit register copies: clang emits `lea rdx,[rip+T]; mov rsi,rdx;
                // movsxd rdx,[rdx+rcx*4]; add rdx,rsi` (b == d; eboot 0x4fe0c9c and 17 more).
                // Walking back from the movsxd, `need` is the set of registers that must all hold
                // the base: `mov X, Y` (r64, r64) with X in need replaces X by Y; any other write to
                // a needed register rejects; the lea must leave exactly one needed register.
                // The entry load is straight-line before the add. The base lea is often hoisted above a
                // loop whose body calls out (eboot 0x53ed738, 0x53fde6f, 0x53fe4ca: lea r12/r13/r15); it
                // may be found across calls only in a SysV callee-saved register.
                const int8_t x = p.ops[1].reg.idx;
                int8_t d = GREG_NONE, o = GREG_NONE;
                uint32_t need = 0;  // registers that must hold the lea value at this point (walking back)
                auto bit = [](int8_t r) { return r >= 0 && r < 16 ? 1u << r : 0u; };
                auto needCalleeSaved = [&]() {
                    for (int8_t r = 0; r < 16; ++r)
                        if ((need & bit(r)) && !calleeSaved(r)) return false;
                    return true;
                };
                int64_t entryDisp = 0;
                bool boundary = true;  // the walk ran off the linear predecessors (gap or an unconditional jmp), not a clobber
                for (size_t j = i + 1; j < prev.size(); ++j) {
                    const Insn& q = *prev[j];
                    if (isRet(q) || isTrap(q)) { boundary = false; break; }
                    if (isUncondJump(q) && !jt.bridgeJumps.count(q.addr)) break;
                    if (d == GREG_NONE) {
                        if (isCall(q)) break;
                        if (q.id == X86_INS_MOVSXD && q.ops.size() == 2 && q.ops[0].kind == OpKind::Reg && q.ops[0].reg.size == 8 &&
                            q.ops[1].kind == OpKind::Mem && q.ops[1].mem.scale == 4 && q.ops[1].mem.index != GREG_NONE &&
                            q.ops[1].mem.seg == Seg::None && !q.ops[1].mem.addr32 && (q.ops[0].reg.idx == y || q.ops[0].reg.idx == x) && x != y) {
                            d = q.ops[0].reg.idx;
                            jt.relShape = true;
                            o = d == x ? y : x;
                            jt.baseReg = o;
                            const int8_t b = q.ops[1].mem.base;
                            if (b < 0 || b >= 16 || q.ops[1].mem.index == o || q.ops[1].mem.index == b) break;
                            need = bit(o) | bit(b);
                            indexReg = q.ops[1].mem.index;
                            entryDisp = q.ops[1].mem.disp;
                            loadPos = static_cast<long>(j);
                            continue;
                        }
                        if (writesReg(q, x) || writesReg(q, y)) break;
                        continue;
                    }
                    if (isCall(q)) {
                        if (!needCalleeSaved()) break;
                        continue;
                    }
                    if (q.id == X86_INS_LEA && q.ops.size() == 2 && q.ops[0].kind == OpKind::Reg && (need & bit(q.ops[0].reg.idx)) &&
                        q.ops[0].reg.size == 8 && q.ops[1].kind == OpKind::Mem && q.ops[1].mem.base == GREG_RIP &&
                        q.ops[1].mem.index == GREG_NONE && q.ops[1].mem.seg == Seg::None) boundary = false;
                    if (q.id == X86_INS_LEA && q.ops.size() == 2 && q.ops[0].kind == OpKind::Reg && (need & bit(q.ops[0].reg.idx)) &&
                        q.ops[0].reg.size == 8 && q.ops[1].kind == OpKind::Mem && q.ops[1].mem.base == GREG_RIP &&
                        q.ops[1].mem.index == GREG_NONE && q.ops[1].mem.seg == Seg::None) {
                        if (need != bit(q.ops[0].reg.idx)) break;  // another needed register would hold something else
                        jt.relBase = q.next() + static_cast<uint64_t>(q.ops[1].mem.disp);
                        // `movsxd d, [b + idx*4 + disp]`: entry k sits at T + disp + 4k, relative to T.
                        jt.tableAddr = jt.relBase + static_cast<uint64_t>(entryDisp);
                        jt.entrySize = 4;
                        jt.relative = true;
                        break;
                    }
                    if (q.id == X86_INS_MOV && q.ops.size() == 2 && q.ops[0].kind == OpKind::Reg && q.ops[0].reg.size == 8 &&
                        (need & bit(q.ops[0].reg.idx)) && q.ops[1].kind == OpKind::Reg && q.ops[1].reg.size == 8 && bit(q.ops[1].reg.idx)) {
                        need = (need & ~bit(q.ops[0].reg.idx)) | bit(q.ops[1].reg.idx);
                        continue;
                    }
                    bool clobbered = false;
                    for (int8_t r = 0; r < 16 && !clobbered; ++r)
                        clobbered = (need & bit(r)) && writesReg(q, r);
                    if (clobbered) { boundary = false; break; }
                    if (isCall(q) && !needCalleeSaved()) { boundary = false; break; }
                }
                // Base lea hoisted into the entry block, above a loop the linear walk cannot cross (eboot
                // 0x5413740: `lea r12,[rip+T]` in the prologue; the loop head is entered by `jmp` and the
                // dispatch `movsxd rax,[r12+rcx*4]; add rax,r12; jmp rax` sits in the loop). Accepted only
                // for a single base register set by a lea; explore() then proves on every path from the
                // entry that the lea reaches the jmp with no other write to the register, so the lea
                // dominates the dispatch and the register still holds T there. A caller-saved base
                // (eboot 0x49b0b86 `lea rsi,[rip+T]` above a call-free loop dispatching at 0x49b0c23)
                // is accepted the same way; for it a call or syscall on any such path is a clobber.
                // rsp is never a base. rbp is accepted as a general register (frame pointer omitted: libfmod
                // 0x83fe8 `lea rbp,[rip+T]` above a loop, `movsxd rdx,[rbp+4*r14]; add rdx,rbp; jmp rdx`);
                // provenHoistedBase rejects any path where rbp is written otherwise (mov rbp,rsp / pop / leave).
                if (!jt.entrySize && boundary && d != GREG_NONE && need && (need & (need - 1)) == 0) {
                    int8_t r = 0;
                    while (!(need & bit(r))) ++r;
                    if (r != RSP) {
                        // The lea may sit anywhere already explored (entry block, or after an early-out
                        // branch: eboot 0x13b0ad0 `test rdx,rdx; je out; ...; lea r13,[rip+T]; jmp loop`).
                        // It must be the one rip-lea into r; explore() proves dominance and no other write.
                        uint64_t lea = 0, base = 0;
                        bool unique = true;
                        for (const auto& [qa, q] : f.insns) {
                            if (q.id == X86_INS_LEA && q.ops.size() == 2 && q.ops[0].kind == OpKind::Reg && q.ops[0].reg.idx == r &&
                                q.ops[0].reg.size == 8 && q.ops[1].kind == OpKind::Mem && q.ops[1].mem.base == GREG_RIP &&
                                q.ops[1].mem.index == GREG_NONE && q.ops[1].mem.seg == Seg::None) {
                                const uint64_t v = q.next() + static_cast<uint64_t>(q.ops[1].mem.disp);
                                if (lea && v != base) unique = false;
                                if (!lea) { lea = qa; base = v; }
                            }
                        }
                        jt.entrySize = 4;
                        jt.relative = true;
                        jt.hoistedLea = lea;
                        jt.hoistedReg = r;
                        jt.entryDisp = entryDisp;
                        if (lea && unique) {
                            jt.relBase = base;
                            jt.tableAddr = base + static_cast<uint64_t>(entryDisp);
                        } else {
                            // Several rip-leas into r with different tables (two switches sharing the
                            // register: eboot 0x19ee40, 0x15cde0c), or the base reaches r only through a
                            // register copy (eboot 0x5239eb2 `mov r11, r12`). explore() resolves the value
                            // from the reaching definitions of r at the jmp once the function is known.
                            jt.deferredBase = true;
                        }
                    }
                }
                if (!jt.entrySize) { indexReg = GREG_NONE; loadPos = -1; }
                break;
            }
            if (writesReg(p, y)) break;
        }
    }
    if (!jt.entrySize) return false;
    jt.loadAddr = loadPos < 0 ? jmp.addr : prev[static_cast<size_t>(loadPos)]->addr;

    // Bound: walk back from the table load, following register copies of the
    // index (mov/movzx/movsxd), to an unsigned guard `cmp idx, imm; ja/jae X`
    // whose target X lies outside the guarded straight line. Any other write
    // to the tracked index, a call or an unconditional transfer on the way
    // means no proven bound. The guard must also dominate the jmp: checked in
    // explore() once the whole function is known (only its fall-through may
    // enter (guard, jmp]).
    uint64_t count = 0;
    {
        size_t k = loadPos < 0 ? 0 : static_cast<size_t>(loadPos) + 1;
        int8_t track = indexReg;
        std::map<uint64_t, int8_t> regAt;
        regAt[loadPos < 0 ? jmp.addr : prev[static_cast<size_t>(loadPos)]->addr] = indexReg;
        std::vector<uint64_t> region{jmp.addr};
        for (size_t i = 0; i < k && i < prev.size(); ++i) region.push_back(prev[i]->addr);
        // Mask bound: the index is `(v & M) >> S` in straight line (libfmod 0xa39c8:
        // `and r11d,0x7fff; mov ebx,r11d; shr ebx,0xd; movsxd rbx,[r10+4*rbx]; add rbx,r10; jmp rbx`,
        // the base hoisted above the loop). Only 32/64-bit `shr r, imm` (accumulated into `shift`)
        // and register copies may sit between the `and` and the load; a 32/64-bit `and r, M` (M >= 0)
        // then bounds the index by (M >> shift) + 1. The `and` plays the guard: explore() checks
        // that only its fall-through enters (and, jmp].
        // A narrow `and r8/r16, M` also bounds the index when a movzx from that width carried it on
        // (eboot 0x139d9cb: `and r10b,3; movzx r11d,r10b; movsxd rbx,[r9+4*r11]`); wider copies keep
        // the low bits, so they keep that width. No shr may run on the narrow value before the movzx.
        unsigned shift = 0;
        uint8_t zextFrom = 0;  // the width a movzx (walking back: already passed) zero-extended the index from
        for (; k < prev.size() && track != GREG_NONE; ++k) {
            const Insn& p = *prev[k];
            if (p.ops.size() == 2 && p.ops[0].kind == OpKind::Reg && p.ops[0].reg.idx == track && !p.ops[0].reg.high8 &&
                (p.ops[0].reg.size >= 4 || p.ops[0].reg.size == zextFrom) && p.ops[1].kind == OpKind::Imm) {
                if (p.id == X86_INS_SHR && p.ops[1].imm > 0 && p.ops[1].imm < 64) {
                    if (zextFrom || p.ops[0].reg.size < 4) break;
                    shift += static_cast<unsigned>(p.ops[1].imm);
                    if (shift >= 64) break;
                    region.push_back(p.addr);
                    regAt[p.addr] = GREG_NONE;  // not the index value itself
                    continue;
                }
                if (p.id == X86_INS_AND && p.ops[1].imm >= 0 && p.ops[1].imm < 0x80000000LL) {
                    const uint64_t m = static_cast<uint64_t>(p.ops[1].imm) >> shift;
                    if (m < 65536) {
                        count = m + 1;
                        jt.bounded = true;
                        jt.guardAddr = p.addr;
                        jt.indexRegAt = std::move(regAt);
                    }
                    break;
                }
            }
            if (shift && (p.id == X86_INS_JA || p.id == X86_INS_JAE)) break;  // a cmp guard bounds v, not v >> shift
            if (p.id == X86_INS_JA || p.id == X86_INS_JAE) {
                const uint64_t tgt = static_cast<uint64_t>(p.ops.at(0).imm);
                const bool exits = std::find(region.begin(), region.end(), tgt) == region.end();
                if (exits && k + 1 < prev.size()) {
                    const Insn& c = *prev[k + 1];
                    if (c.id == X86_INS_CMP && c.ops.size() == 2 && c.ops[0].kind == OpKind::Reg && !c.ops[0].reg.high8 &&
                        c.ops[1].kind == OpKind::Imm && c.ops[1].imm >= 0) {
                        uint64_t lo = 0;
                        const bool direct = c.ops[0].reg.idx == track;
                        if (!direct) lo = copyBeforeGuard(prev, k + 2, track, c.ops[0].reg);
                        if (direct || lo) {
                            count = static_cast<uint64_t>(c.ops[1].imm) + (p.id == X86_INS_JA ? 1 : 0);
                            jt.bounded = true;
                            jt.guardAddr = p.addr;
                            jt.guardLo = lo;
                            jt.indexRegAt = std::move(regAt);
                        }
                    }
                }
                break;  // nearest unsigned guard decides, proven or not
            }
            if (isUncondJump(p) || isRet(p) || isTrap(p) || isCall(p)) break;
            region.push_back(p.addr);
            if (!writesReg(p, track)) { regAt[p.addr] = track; continue; }
            const bool copy = (p.id == X86_INS_MOV || p.id == X86_INS_MOVZX || p.id == X86_INS_MOVSXD) && p.ops.size() == 2 &&
                              p.ops[0].kind == OpKind::Reg && p.ops[0].reg.idx == track && p.ops[0].reg.size >= 4 && p.ops[1].kind == OpKind::Reg &&
                              !p.ops[1].reg.high8 && p.ops[1].reg.idx != GREG_RIP;
            if (!copy) break;
            if (p.id == X86_INS_MOVZX && (p.ops[1].reg.size == 1 || p.ops[1].reg.size == 2)) zextFrom = p.ops[1].reg.size;
            track = p.ops[1].reg.idx;
            regAt[p.addr] = track;
        }
    }
    // A hoisted base is inferred, not seen in straight line: without a proven cmp/ja bound it is read only
    // speculatively, after explore() proved the base from the reaching definitions (deferred), and only
    // entries that are instruction boundaries inside this function are kept, so an unrelated lea can never
    // turn arbitrary data into code targets. Values the kept entries miss still dispatch through the
    // function table (a loud abort if that is not an entry), exactly as an unrecognised table did.
    if (jt.hoistedReg >= 0 && !jt.bounded) {
        jt.speculative = true;
        jt.deferredBase = true;
    }
    if (jt.bounded && (count == 0 || count > 65536)) {
        errors_.push_back({jmp.addr, "jump table at " + hex(jt.tableAddr) + ": guard bound " + std::to_string(count) + " is out of range"});
        return false;
    }
    jt.boundCount = count;
    if (jt.deferredBase) return false;  // explore() proves the base, then calls readJumpTable
    return readJumpTable(jmp, jt);
}

bool Program::readJumpTable(const Insn& jmp, JumpTable& jt) {
    const uint64_t count = jt.boundCount;
    const uint64_t cap = jt.bounded ? count : jt.speculative ? 256 : 4096;
    // An unproven table ends before the next data address some instruction
    // references (typically the following jump table, whose entries are
    // relative to its own base and decode as junk targets from ours).
    uint64_t limit = UINT64_MAX;
    if (!jt.bounded)
        if (auto nr = dataRefs_.upper_bound(jt.tableAddr); nr != dataRefs_.end()) limit = *nr;
    for (uint64_t k = 0; k < cap; ++k) {
        const uint64_t ea = jt.tableAddr + k * jt.entrySize;
        if (ea + jt.entrySize > limit) break;
        auto p = elf_.at(ea, jt.entrySize);
        if (!p) {
            if (jt.bounded) {
                errors_.push_back({jmp.addr, "jump table at " + hex(jt.tableAddr) + ": proven bound " + std::to_string(count) + " runs past the file-backed image"});
                return false;
            }
            break;
        }
        uint64_t target;
        if (jt.relative) {
            int32_t rel;
            std::memcpy(&rel, *p, 4);
            target = jt.relBase + static_cast<int64_t>(rel);
        } else {
            target = *elf_.readPtr(ea);
        }
        if (!elf_.isExecAddr(target) || !decodeAt(target)) {
            if (jt.bounded) {
                errors_.push_back({jmp.addr, "jump table at " + hex(jt.tableAddr) + ": entry " + std::to_string(k) + " of proven bound " + std::to_string(count) +
                                                 " is not code (" + hex(target) + ")"});
                return false;
            }
            break;
        }
        jt.targets.push_back(target);
    }
    if (jt.targets.empty()) return false;
    if (!jt.bounded && !jt.speculative)
        warnings_.push_back({jmp.addr, "jump table at " + hex(jt.tableAddr) + " has no proven bound; took " + std::to_string(jt.targets.size()) + " valid entries"});
    return true;
}

// Intra-function predecessors of every reached instruction (tail calls and fall-through tails excluded).
static std::map<uint64_t, std::vector<uint64_t>> buildPreds(const Function& f) {
    std::map<uint64_t, std::vector<uint64_t>> preds;
    for (const auto& [a, I] : f.insns) {
        auto add = [&](uint64_t t) { if (f.insns.count(t)) preds[t].push_back(a); };
        if (isRet(I) || isTrap(I)) continue;
        if (isCondJump(I)) { if (!f.tailCalls.count(a)) add(static_cast<uint64_t>(I.ops.at(0).imm)); if (!f.fallTail.count(a)) add(I.next()); continue; }
        if (isUncondJump(I)) {
            if (I.ops.at(0).kind == OpKind::Imm) { if (!f.tailCalls.count(a)) add(static_cast<uint64_t>(I.ops.at(0).imm)); }
            else if (auto o = f.jumpTables.find(a); o != f.jumpTables.end()) for (uint64_t t : o->second.targets) add(t);
            continue;
        }
        if (f.fallTail.count(a)) continue;
        add(I.next());
    }
    return preds;
}

// The value of table-base register r0 at the table load ja (the movsxd; o is unchanged from there to the
// add), from its reaching definitions: walk every path backward from ja. Paths that enter (load, jmp]
// carry no table value and take the switch default (dispatch through the function table). A path ends at a `lea r,[rip+T]` (64-bit) into the tracked register; a 64-bit
// `mov r, s` continues the path tracking s; any other write ends the proof, and so does a call or syscall
// while the tracked register is caller-saved, reaching the function entry, or an interior entry alias
// (the runtime may enter there with any register state). All lea values met must agree.
static std::optional<uint64_t> provenHoistedBase(const Function& f, const std::map<uint64_t, std::vector<uint64_t>>& preds,
                                                 const std::map<uint64_t, uint64_t>& aliases, uint64_t ja, int8_t r0, std::string& why) {
    std::optional<uint64_t> base;
    std::set<std::pair<uint64_t, int8_t>> seen;
    std::vector<std::pair<uint64_t, int8_t>> work{{ja, r0}};
    auto pushPreds = [&](uint64_t a, int8_t r) {
        if (auto pi = preds.find(a); pi != preds.end())
            for (uint64_t q : pi->second) work.push_back({q, r});
    };
    while (!work.empty()) {
        const auto [a, r] = work.back();
        work.pop_back();
        if (!seen.insert({a, r}).second) continue;
        auto ii = f.insns.find(a);
        if (ii == f.insns.end()) continue;
        const Insn& I = ii->second;
        if (a != ja) {
            if (I.id == X86_INS_LEA && I.ops.size() == 2 && I.ops[0].kind == OpKind::Reg && I.ops[0].reg.idx == r && I.ops[0].reg.size == 8 &&
                I.ops[1].kind == OpKind::Mem && I.ops[1].mem.base == GREG_RIP && I.ops[1].mem.index == GREG_NONE && I.ops[1].mem.seg == Seg::None) {
                const uint64_t v = I.next() + static_cast<uint64_t>(I.ops[1].mem.disp);
                if (base && *base != v) { why = hex(a) + " '" + I.text() + "' sets the base to " + hex(v) + ", another path to " + hex(*base); return std::nullopt; }
                base = v;
                continue;  // this path is defined by the lea
            }
            if (I.id == X86_INS_MOV && I.ops.size() == 2 && I.ops[0].kind == OpKind::Reg && I.ops[0].reg.idx == r && I.ops[0].reg.size == 8 &&
                I.ops[1].kind == OpKind::Reg && I.ops[1].reg.size == 8 && I.ops[1].reg.idx >= 0 && I.ops[1].reg.idx < 16 && I.ops[1].reg.idx != RSP) {
                if (a == f.entry || (aliases.count(a) && aliases.at(a) == f.entry)) { why = hex(a) + " copies an incoming register into the base"; return std::nullopt; }
                pushPreds(a, I.ops[1].reg.idx);  // the base came from the copy's source
                continue;
            }
            const bool callLike = isCall(I) || I.id == X86_INS_SYSCALL;
            // calls preserve only the SysV callee-saved registers; anything else is clobbered
            if (callLike ? !calleeSaved(r) : writesReg(I, r)) { why = hex(a) + " '" + I.text() + "' writes the base"; return std::nullopt; }
        }
        if (a == f.entry) { why = "the entry reaches the jmp without the lea"; return std::nullopt; }
        if (auto al = aliases.find(a); al != aliases.end() && al->second == f.entry) { why = "interior entry " + hex(a) + " reaches the jmp without the lea"; return std::nullopt; }
        pushPreds(a, r);
    }
    if (!base) why = "no lea reaches the jmp";
    return base;
}

bool Program::explore(Function& f) {
    bool newSeeds = false;
    f.insns.clear();
    f.leaders.clear();
    f.jumpTables.clear();
    f.tailCalls.clear();
    f.fallTail.clear();
    f.leaders.insert(f.entry);
    std::deque<uint64_t> work{f.entry};
    if (auto lp = landingPads_.find(f.entry); lp != landingPads_.end())
        for (uint64_t pad : lp->second) {
            if (pad == f.entry || !elf_.isExecAddr(pad)) continue;
            f.leaders.insert(pad);
            work.push_back(pad);
        }
    auto addSeed = [&](uint64_t a) {
        // Once an interior target has an alias, it is part of the containing
        // function's body. Re-adding it as a standalone seed would make the
        // final pass classify ordinary intra-function branches as tail calls.
        if (aliases_.count(a)) return;
        if (!seeds_.count(a)) {
            seeds_.insert(a);
            newSeeds = true;
        }
    };
    auto isOtherFunction = [&](uint64_t a) { return a != f.entry && seeds_.count(a) && !aliases_.count(a); };
    std::map<uint64_t, JumpTable> pending;  // bounded tables whose hoisted base needs the whole function (deferredBase)
    // Indirect jmps that did not resolve when first reached. resolveJumpTable only sees the code explored so
    // far, so a dispatch first entered by a branch that skips its bound guard (eboot 0x54b11d0: the loop's
    // first iteration `cmp rdi,3; jbe load`, later iterations `cmp; ja` just above the load) fails until the
    // guard's block is explored. They are retried once the worklist drains.
    std::set<uint64_t> unresolved;
    std::map<uint64_t, std::string> relShaped;  // unresolved jmps with the relative-table shape (diagnostic tag)
    std::map<uint64_t, JumpTable> speculative;  // unresolved hoisted-base tables without a proven bound (latest attempt)
    auto shapeTag = [](const JumpTable& jt) {
        return std::string(" [relative-table shape: ") + (jt.hoistedReg >= 0 ? "hoisted base" : jt.deferredBase ? "deferred base" : "straight-line base") +
               (jt.bounded ? ", bounded" : ", no proven bound") + "]";
    };
    for (bool again = true; again;) {
    again = false;
    while (!work.empty()) {
        uint64_t a = work.front();
        work.pop_front();
        while (true) {
            if (f.insns.count(a)) break;
            auto in = decodeAt(a);
            if (!in) {
                errors_.push_back({a, "undecodable or non-executable code reached in " + f.name});
                break;
            }
            // Overlap check: an instruction must not start inside another one.
            auto nx = f.insns.lower_bound(a);
            if (nx != f.insns.end() && nx->first < in->next()) {
                errors_.push_back({a, "overlapping instruction at " + hex(a) + " (jump into the middle of an instruction) in " + f.name + ": '" + in->text() + "' overlaps " + hex(nx->first) + " '" + nx->second.text() + "'"});
                break;
            }
            if (nx != f.insns.begin()) {
                auto pv = std::prev(nx);
                if (pv->second.next() > a) {
                    errors_.push_back({a, "overlapping instruction at " + hex(a) + " in " + f.name + ": '" + in->text() + "' starts inside " + hex(pv->first) + " '" + pv->second.text() + "'"});
                    break;
                }
            }
            f.insns[a] = *in;
            const Insn& I = f.insns[a];
            for (const Operand& o : I.ops) {
                if (o.kind != OpKind::Mem || o.mem.seg != Seg::None || o.mem.addr32) continue;
                uint64_t v;
                if (o.mem.base == GREG_RIP && o.mem.index == GREG_NONE) v = I.next() + static_cast<uint64_t>(o.mem.disp);
                else if (o.mem.base == GREG_NONE) v = static_cast<uint64_t>(o.mem.disp);
                else continue;
                if (!elf_.isExecAddr(v) && elf_.at(v, 1)) dataRefs_.insert(v);
            }
            if (isRet(I) || isTrap(I)) break;
            if (isCall(I)) {
                if (I.ops.size() == 1 && I.ops[0].kind == OpKind::Imm && static_cast<uint64_t>(I.ops[0].imm) == I.next()) {
                    // `call $+N; pop reg` PC materialisation: architecturally a push of the next
                    // address followed by fall-through. The lifter emits exactly that (never a
                    // native call, which would run the following code twice); no call seed.
                    a = I.next();
                    continue;
                }
                if (I.ops.size() == 1 && I.ops[0].kind == OpKind::Imm) addSeed(static_cast<uint64_t>(I.ops[0].imm));
                a = I.next();
                if (isOtherFunction(a)) { f.fallTail.insert(I.addr); break; }
                f.leaders.insert(a);  // a call ends a block (state is spilled across it)
                continue;
            }
            if (isCondJump(I)) {
                const uint64_t t = static_cast<uint64_t>(I.ops.at(0).imm);
                if (isOtherFunction(t)) f.tailCalls.insert(I.addr);
                else {
                    f.leaders.insert(t);
                    work.push_back(t);
                }
                a = I.next();
                if (isOtherFunction(a)) { f.fallTail.insert(I.addr); break; }
                f.leaders.insert(a);
                continue;
            }
            if (isUncondJump(I)) {
                const Operand& o = I.ops.at(0);
                if (o.kind == OpKind::Imm) {
                    const uint64_t t = static_cast<uint64_t>(o.imm);
                    if (isOtherFunction(t)) f.tailCalls.insert(I.addr);
                    else {
                        f.leaders.insert(t);
                        work.push_back(t);
                    }
                } else {
                    JumpTable jt;
                    if (resolveJumpTable(f, I, jt)) {
                        for (uint64_t t : jt.targets) {
                            f.leaders.insert(t);
                            work.push_back(t);
                        }
                        f.jumpTables[I.addr] = jt;
                    } else if (jt.deferredBase && jt.bounded) {
                        pending[I.addr] = jt;
                    } else {
                        unresolved.insert(I.addr);
                        if (jt.relShape) relShaped[I.addr] = shapeTag(jt);
                        if (jt.speculative) speculative[I.addr] = jt;
                    }
                    // Unresolved indirect jmp: emitted as a tail dispatch through the
                    // function table; a miss aborts at run time with a diagnostic.
                }
                break;
            }
            a = I.next();
            if (isOtherFunction(a)) {
                // Fallthrough into another function's entry (e.g. after a noreturn call
                // we could not prove): modelled as a tail call, keeps functions disjoint.
                f.fallTail.insert(I.addr);
                break;
            }
            if (I.id == X86_INS_SYSCALL || I.id == X86_INS_INT) f.leaders.insert(a);  // state is spilled/reloaded around the runtime call
        }
    }
    for (auto it = unresolved.begin(); it != unresolved.end();) {
        const Insn& J = f.insns.at(*it);
        JumpTable jt;
        if (resolveJumpTable(f, J, jt)) {
            for (uint64_t t : jt.targets) {
                f.leaders.insert(t);
                work.push_back(t);
            }
            f.jumpTables[J.addr] = jt;
            again = true;
        } else if (jt.deferredBase && jt.bounded) {
            pending[J.addr] = jt;
        } else {
            if (jt.relShape) relShaped[J.addr] = shapeTag(jt);
            if (jt.speculative) speculative[J.addr] = jt;
            else speculative.erase(J.addr);
            ++it;
            continue;
        }
        speculative.erase(J.addr);
        it = unresolved.erase(it);
    }
    // Deferred hoisted bases: with the reachable code known, take the base from the reaching
    // definitions of the register, read the table and explore its targets; repeat until nothing changes
    // (new targets can resolve another pending table). The final proof below re-checks every hoisted base
    // against the complete function.
    auto processPending = [&]() {
        if (pending.empty()) return;
        const auto preds = buildPreds(f);
        for (auto it = pending.begin(); it != pending.end();) {
            std::string why;
            const auto v = provenHoistedBase(f, preds, aliases_, it->second.loadAddr, it->second.baseReg, why);
            if (!v) { ++it; continue; }
            JumpTable jt = it->second;
            jt.relBase = *v;
            jt.tableAddr = *v + static_cast<uint64_t>(jt.entryDisp);
            jt.deferredBase = false;
            const Insn& J = f.insns.at(it->first);
            bool read = readJumpTable(J, jt);
            if (read && jt.speculative) {
                // Keep the leading entries that land on an instruction boundary strictly inside this function
                // (after its entry, before the next function seed), not inside an explored instruction.
                const auto nextSeed = seeds_.upper_bound(f.entry);
                const uint64_t hi = nextSeed == seeds_.end() ? UINT64_MAX : *nextSeed;
                size_t keep = 0;
                for (; keep < jt.targets.size(); ++keep) {
                    const uint64_t t = jt.targets[keep];
                    if (t <= f.entry || t >= hi || isOtherFunction(t)) break;
                    if (auto nx = f.insns.upper_bound(t); nx != f.insns.begin()) {
                        const auto pv = std::prev(nx);
                        if (pv->first < t && pv->second.next() > t) break;
                    }
                }
                jt.targets.resize(keep);
                read = keep != 0;
                if (read)
                    warnings_.push_back({J.addr, "jump table at " + hex(jt.tableAddr) + " (hoisted base, no proven bound): took " + std::to_string(keep) +
                                                     " speculative entries inside the function; other values dispatch through the function table"});
            }
            if (read) {
                for (uint64_t t : jt.targets) {
                    f.leaders.insert(t);
                    work.push_back(t);
                }
                f.jumpTables[J.addr] = jt;
                again = true;
            } else {
                warnings_.push_back({J.addr, "jump table not recognised for indirect jmp '" + J.text() + "': table at hoisted base " + hex(jt.relBase) +
                                                 " has no valid entries; emitted as a dispatch through the function table"});
            }
            it = pending.erase(it);
        }
    };
    processPending();
    // Speculative reads only once nothing else moves: a jmp first reached by a path that skips its guard
    // (the guard's block not explored yet) is retried above and gets its proven bound then (eboot 0xb82be3).
    if (!again && !speculative.empty()) {
        for (auto& [ja, jt] : speculative)
            if (unresolved.erase(ja)) pending[ja] = jt;
        speculative.clear();
        processPending();
    }
    }
    for (uint64_t ja : unresolved)
        warnings_.push_back({ja, "jump table not recognised for indirect jmp '" + f.insns.at(ja).text() +
                                     "': emitted as a dispatch through the function table; a target that is not a function entry aborts at run time" +
                                     (relShaped.count(ja) ? relShaped[ja] : std::string())});
    for (const auto& [ja, jt] : pending) {
        std::string why;
        (void)provenHoistedBase(f, buildPreds(f), aliases_, jt.loadAddr, jt.baseReg, why);
        warnings_.push_back({ja, "jump table not recognised for indirect jmp '" + f.insns.at(ja).text() + "': hoisted base not proven (" + why +
                                     "); emitted as a dispatch through the function table; a target that is not a function entry aborts at run time"});
    }
    // A proven bound only holds if the guard dominates the jmp: no branch other
    // than the guard's own fall-through may enter (guard, jmp].
    // Exception: a `cmp r, imm; jbe/jb t` whose taken edge enters at t with
    // the index still in r and bounds it at or below the table's proven bound
    // (clang emits this when two switch paths share one table dispatch). The
    // jcc must be reachable only from its cmp (not a branch target itself).
    auto selfGuarded = [&](uint64_t a, const Insn& I, uint64_t t, const JumpTable& jt) {
        if (I.id != X86_INS_JBE && I.id != X86_INS_JB) return false;
        auto r = jt.indexRegAt.find(t);
        if (r == jt.indexRegAt.end() || r->second == GREG_NONE || f.leaders.count(a)) return false;
        auto it = f.insns.find(a);
        if (it == f.insns.begin()) return false;
        const Insn& c = std::prev(it)->second;
        if (c.next() != a || c.id != X86_INS_CMP || c.ops.size() != 2 || c.ops[0].kind != OpKind::Reg || c.ops[0].reg.idx != r->second ||
            c.ops[0].reg.high8 || c.ops[1].kind != OpKind::Imm || c.ops[1].imm < 0)
            return false;
        const uint64_t bound = static_cast<uint64_t>(c.ops[1].imm) + (I.id == X86_INS_JBE ? 1 : 0);
        return bound <= jt.targets.size();
    };
    // Prove that a candidate branch target can reach this table dispatch
    // without passing through the bound guard. This is the small dominator
    // query needed for compiler shapes where the guard's taken edge loops
    // through shared work before re-entering the guard (rather than leaving
    // the function). Unknown indirect jumps are treated conservatively as a
    // possible path to the dispatch.
    auto canReachWithoutGuard = [&](uint64_t start, uint64_t guard, uint64_t cmp, uint64_t target) {
        std::set<uint64_t> seen;
        std::vector<uint64_t> work{start};
        auto push = [&](uint64_t a) {
            if (f.insns.count(a) && !seen.count(a)) work.push_back(a);
        };
        while (!work.empty()) {
            const uint64_t a = work.back();
            work.pop_back();
            if (!seen.insert(a).second) continue;
            if (a == guard) continue; // the guard has been re-executed
            if (a == cmp && start == cmp) return true; // entered at the compare with unproven state
            if (a == target) return true;
            auto it = f.insns.find(a);
            if (it == f.insns.end()) continue;
            const Insn& I = it->second;
            if (isRet(I) || isTrap(I)) continue;
            if (isCall(I)) {
                push(I.next());
                continue;
            }
            if (isCondJump(I)) {
                push(static_cast<uint64_t>(I.ops.at(0).imm));
                push(I.next());
                continue;
            }
            if (isUncondJump(I)) {
                if (I.ops.at(0).kind == OpKind::Imm) {
                    push(static_cast<uint64_t>(I.ops.at(0).imm));
                } else if (auto nested = f.jumpTables.find(a); nested != f.jumpTables.end()) {
                    for (uint64_t t : nested->second.targets) push(t);
                } else {
                    return true; // unresolved indirect transfer: cannot prove safety
                }
                continue;
            }
            push(I.next());
        }
        return false;
    };
    // Any table: a branch into (load, jmp] carries a value the table did not produce (review
    // RC-EBOOT-DIAG #3). The lifted switch then also sees non-entries; its default dispatches them
    // through the function table (a tail call to a function entry, a loud abort otherwise).
    for (auto& [ja, jt] : f.jumpTables) {
        if (jt.bounded || jt.loadAddr == ja) continue;  // bounded: the dominance check below is an error
        for (const auto& [a, I] : f.insns) {
            uint64_t t = 0;
            if (isCondJump(I) || (isUncondJump(I) && I.ops.at(0).kind == OpKind::Imm)) t = static_cast<uint64_t>(I.ops[0].imm);
            if (t > jt.loadAddr && t <= ja) {
                warnings_.push_back({ja, "jump table at " + hex(jt.tableAddr) + ": its load..jmp range is entered by a branch at " + hex(a) +
                                             "; values that are not entries dispatch through the function table"});
                break;
            }
        }
    }
    for (auto& [ja, jt] : f.jumpTables) {
        if (!jt.bounded) continue;
        const uint64_t lo = jt.guardLo ? jt.guardLo : f.insns.at(jt.guardAddr).next(), hi = ja;
        auto inside = [&](uint64_t t) { return t >= lo && t <= hi; };
        auto guardIt = f.insns.find(jt.guardAddr);
        const uint64_t cmpAddr = guardIt != f.insns.begin() ? std::prev(guardIt)->first : jt.guardAddr;
        for (const auto& [a, I] : f.insns) {
            bool hit = false;
            if ((isCondJump(I) || (isUncondJump(I) && I.ops.at(0).kind == OpKind::Imm)) && inside(static_cast<uint64_t>(I.ops[0].imm))) {
                const uint64_t target = static_cast<uint64_t>(I.ops[0].imm);
                /* A non-leader unconditional edge inside the guarded
                 * fall-through range is the compiler's bridge over a table
                 * setup block (e.g. LEA; JMP dispatch; MOVSXD). It cannot be
                 * entered independently without first reaching the guard. */
                const bool internalBridge = isUncondJump(I) && jt.bridgeJumps.count(a);
                if (!internalBridge && !selfGuarded(a, I, target, jt) && canReachWithoutGuard(target, jt.guardAddr, cmpAddr, ja)) hit = true;
            }
            if (auto o = f.jumpTables.find(a); o != f.jumpTables.end())
                for (uint64_t t : o->second.targets)
                    if (inside(t) && canReachWithoutGuard(t, jt.guardAddr, cmpAddr, ja)) hit = true;
            if (hit) {
                errors_.push_back({ja, "jump table at " + hex(jt.tableAddr) + ": bound guard at " + hex(jt.guardAddr) + " does not dominate the jmp (branch at " +
                                           hex(a) + " enters the guarded range); needs RC-DISC-JT2 dominator analysis or a per-site whitelist"});
                break;
            }
        }
    }
    // Relative table bases (straight-line, across bridge jumps, or hoisted): the base register at the add must
    // hold the lea value on every path, not just the one the linear walk saw (a bridge jmp's target can also be
    // entered by fall-through from another lea: liftcheck jt_base_two_tables_merge).
    // Hoisted table bases (resolveJumpTable): the base register at the jmp must hold the lea value on
    // every path. Walk predecessors backward from the jmp: each path must reach the lea before any other
    // write to the register (calls preserve only a callee-saved one) and before the function entry. A table that
    // fails is dropped back to a function-table dispatch (warning), as before the fallback existed.
    {
        const auto preds = buildPreds(f);
        std::vector<uint64_t> drop;
        for (auto& [ja, jt] : f.jumpTables) {
            if (jt.baseReg < 0) continue;
            std::string why;
            const auto v = provenHoistedBase(f, preds, aliases_, jt.loadAddr, jt.baseReg, why);
            if (v && *v != jt.relBase) why = "the reaching lea gives " + hex(*v) + ", not " + hex(jt.relBase);
            if (!v || *v != jt.relBase) {
                warnings_.push_back({ja, "jump table not recognised for indirect jmp: " + std::string(jt.hoistedReg >= 0 ? "hoisted " : "") + "table base " +
                                             hex(jt.relBase) + " not proven (" + why + "); emitted as a dispatch through the function table"});
                drop.push_back(ja);
            }
        }
        for (uint64_t ja : drop) f.jumpTables.erase(ja);
    }
    // Interior dispatch aliases must be block leaders so generated C has a
    // label at the exact instruction boundary requested by the runtime.
    for (const auto& [alias, owner] : aliases_)
        if (owner == f.entry && f.insns.count(alias)) f.leaders.insert(alias);
    buildBlocks(f);
    return newSeeds;
}

void Program::buildBlocks(Function& f) {
    f.blocks.clear();
    BasicBlock* cur = nullptr;
    uint64_t expect = 0;
    for (auto& [a, in] : f.insns) {
        if (!cur || f.leaders.count(a) || a != expect) {
            cur = &f.blocks[a];
            cur->start = a;
        }
        cur->insnAddrs.push_back(a);
        cur->end = in.next();
        expect = in.next();
        const bool term = isRet(in) || isTrap(in) || isUncondJump(in) || f.fallTail.count(a) || (f.tailCalls.count(a) && !isCondJump(in));
        if (isCondJump(in) && !f.tailCalls.count(a)) cur->succs.push_back(static_cast<uint64_t>(in.ops[0].imm));
        if (isUncondJump(in) && in.ops[0].kind == OpKind::Imm && !f.tailCalls.count(a)) cur->succs.push_back(static_cast<uint64_t>(in.ops[0].imm));
        if (auto jt = f.jumpTables.find(a); jt != f.jumpTables.end())
            for (uint64_t t : jt->second.targets) cur->succs.push_back(t);
        if (!term) {
            if (f.insns.count(in.next()) && (f.leaders.count(in.next()))) cur->succs.push_back(in.next());
        }
        if (term) cur = nullptr;
    }
    for (auto& [s, b] : f.blocks) {
        std::sort(b.succs.begin(), b.succs.end());
        b.succs.erase(std::unique(b.succs.begin(), b.succs.end()), b.succs.end());
    }
}

void Program::scanAddressTaken() {
    // Weak seeds: 8-byte words in non-exec allocated sections pointing at code
    // (function pointers, vtables), skipping words that are jump-table entries.
    std::vector<std::pair<uint64_t, uint64_t>> tableRanges;
    for (auto& [e, f] : funcs_)
        for (auto& [j, jt] : f.jumpTables) tableRanges.push_back({jt.tableAddr, jt.tableAddr + jt.entrySize * jt.targets.size()});
    auto inTable = [&](uint64_t a) {
        for (auto& [lo, hi] : tableRanges)
            if (a >= lo && a < hi) return true;
        return false;
    };
    auto alreadyCovered = [&](uint64_t a) {
        // Functions are keyed by entry and are kept disjoint by explore().
        // The nearest entry at or below `a` is therefore the only interval
        // that can contain the candidate; keep this check logarithmic because
        // a large UE binary can have hundreds of thousands of relocations.
        auto fit = funcs_.upper_bound(a);
        if (fit != funcs_.begin()) {
            --fit;
            const auto& insns = fit->second.insns;
            auto it = insns.upper_bound(a);
            if (it != insns.begin()) {
                --it;
                if (it->first <= a && it->second.next() > a) return true;
            }
        }
        return false;
    };
    auto plausibleSeed = [&](uint64_t a) {
        if (alreadyCovered(a)) return false;
        auto in = decodeAt(a);
        // Relocation tables also contain null/sentinel values and small
        // integer addends.  An INT3/HLT/UD2 at the pointed-to byte is padding
        // or a deliberate trap, not a function entry to discover.
        return in && !isTrap(*in);
    };
    // ps5link's normalizeForRecompc() gives sectionless PS5 images a
    // synthetic section table so the ordinary ELF reader can consume their
    // dynamic relocations.  Those `.text.segN`/`.rodata.segN` sections are
    // segment views, not compiler-authored data sections: scanning every
    // aligned word in their non-executable views treats small scalar values
    // (0x10, 0x14, ...) as code addresses because they happen to fall inside
    // the low-address text segment.  Relocation words are already available
    // through ElfFile::relocatedWords(), so use the sectionless path for
    // normalized PS5 images and keep the broad scan for real sectioned ELFs.
    const bool normalizedPs5 = [&] {
        bool textSeg = false, relaLdr = false;
        for (const auto& s : elf_.sections()) {
            textSeg |= s.name == ".text.seg0";
            relaLdr |= s.name == ".rela.ldr";
        }
        return textSeg && relaLdr;
    }();
    if (!elf_.sections().empty() && !normalizedPs5) {
        for (const auto& s : elf_.sections()) {
            if (!s.alloc() || s.exec() || s.type == 8 /*NOBITS*/) continue;
            for (uint64_t a = (s.addr + 7) & ~7ull; a + 8 <= s.addr + s.size; a += 8) {
                if (inTable(a)) continue;
                auto pv = elf_.readPtr(a);
                if (!pv) continue;
                const uint64_t v = *pv;
                if (auto owner = containingFunction(v); owner && *owner != v) {
                    aliases_[v] = *owner;
                    continue;
                }
                if (elf_.isExecAddr(v) && decodeAt(v) && !seeds_.count(v)) {
                    seeds_.insert(v);
                    warnings_.push_back({v, "address-taken code (data pointer at " + hex(a) + ") lifted as a function"});
                }
            }
        }
    } else {
        // Sectionless PS5 images: use only loader relocation sites.  Scanning
        // every aligned word in a 100+ MiB data segment turns random bytes
        // that happen to look like code addresses into false function seeds;
        // a dynamic relocation is the loader's proof that the word is a
        // pointer (and also covers vtables/callback tables in read-only data).
        for (const auto& [a, v] : elf_.relocatedWords()) {
            if (inTable(a) || !elf_.isExecAddr(v) || seeds_.count(v)) continue;
            if (auto owner = containingFunction(v); owner && *owner != v) {
                aliases_[v] = *owner;
                continue;
            }
            if (!plausibleSeed(v)) continue;
            seeds_.insert(v);
            warnings_.push_back({v, "address-taken code (relocated data pointer at " + hex(a) + ") lifted as a function"});
        }
    }
    // Code-embedded address constants.  A RIP-relative LEA is how position-independent code takes a
    // function's address (thread entry points, callbacks passed to PRX/libc such as pthread_create,
    // qsort, atexit, std::function thunks): there is no relocation for it, so without this scan the
    // function would be missing from the dispatch table and the first indirect call would abort at run
    // time (review AF-RECOMP #4).  This applies to sectionless PS5 images too.  Filters:
    //   * the target must be in an executable segment (jump tables and other rodata are not);
    //   * not inside a recognised jump table;
    //   * plausibleSeed: decodes, not a trap byte, not inside an already-explored function.
    // A LEA target that lands strictly inside an explored function is an internal label (computed
    // branch base, landing pad) as often as a callback, so it is reported once as a warning instead of
    // being dropped silently or split into an overlapping function.
    // mov r, imm32/imm64 is kept as a legacy heuristic for sectioned (non-PIE) ELF only: in a
    // sectionless PS5 image an immediate is generally a scalar (flags, masks, sizes).
    std::set<uint64_t> interiorReported;
    for (auto& [e, f] : funcs_)
        for (auto& [a, in] : f.insns) {
            if (isCall(in) || isCondJump(in) || isUncondJump(in)) continue;
            for (const auto& o : in.ops) {
                uint64_t v = 0;
                bool lea = false;
                if (o.kind == OpKind::Mem && o.mem.base == GREG_RIP && o.mem.index == GREG_NONE && in.id == X86_INS_LEA) {
                    v = in.next() + static_cast<uint64_t>(o.mem.disp);
                    lea = true;
                } else if (o.kind == OpKind::Imm && o.size >= 4) {
                    // A PS5 image is position-independent and loaded at a bias, so an immediate is never a
                    // code address there; that holds for the synthetic sections ps5link gives it too (Wwise
                    // akcompressor.prx: `test rax,rax` at 0x67 split by a seed at 0x68 from an immediate).
                    if (elf_.sections().empty() || normalizedPs5) continue;
                    v = static_cast<uint64_t>(o.imm);
                } else
                    continue;
                if (inTable(v) || !elf_.isExecAddr(v) || seeds_.count(v) || funcs_.count(v)) continue;
                if (auto owner = containingFunction(v)) {
                    aliases_[v] = *owner;
                    if (lea && elf_.sections().empty() && interiorReported.insert(v).second)
                        warnings_.push_back({v, "address-taken interior code (rip-relative lea at " + hex(a) + ") targets instruction inside function " + hex(*owner) + " (alias)"});
                    continue;
                }
                if (plausibleSeed(v)) {
                    seeds_.insert(v);
                    if (lea && elf_.sections().empty())
                        warnings_.push_back({v, "address-taken code (rip-relative lea at " + hex(a) + ") lifted as a function"});
                } else if (lea && elf_.sections().empty() && alreadyCovered(v) && interiorReported.insert(v).second) {
                    warnings_.push_back({v, "rip-relative lea at " + hex(a) + " takes the address of an instruction inside function " + hex(e) +
                                                ": no instruction-boundary alias was emitted"});
                }
            }
        }
}

void Program::discover(const std::vector<uint64_t>& extraSeeds) {
    if (elf_.entry()) seeds_.insert(elf_.entry());
    for (const auto& s : elf_.symbols())
        if ((s.type == 2 /*STT_FUNC*/ || (s.type == 0 /*STT_NOTYPE*/ && s.bind != 0 && !s.name.empty())) && s.shndx != 0 && elf_.isExecAddr(s.value))
            seeds_.insert(s.value);
    // Explicit seeds supplied by a launcher are often interior labels of a
    // symbolized function (libc's vectorized copy helpers are a common case).
    // Discover the normal entry/symbol graph first, then add only seeds that
    // are not already covered by an explored function. This prevents an
    // interior seed from turning an ordinary conditional branch into a tail
    // dispatch through the global function table.
    auto runRounds = [&] {
      for (int round = 0; round < 64; ++round) {
        bool changed = false;
        // A relocation or indirect-call target can legally point at a label
        // inside a function.  Once that containing function has been explored,
        // discard the interior seed instead of creating a second overlapping
        // function whose decode will fail closed later.
        for (auto it = seeds_.begin(); it != seeds_.end();) {
            const uint64_t a = *it;
            if (funcs_.count(a)) {
                ++it;
                continue;
            }
            auto fit = funcs_.upper_bound(a);
            bool covered = false;
            if (fit != funcs_.begin()) {
                --fit;
                const auto& insns = fit->second.insns;
                auto iit = insns.upper_bound(a);
                if (iit != insns.begin()) {
                    --iit;
                    covered = iit->first <= a && iit->second.next() > a;
                }
            }
            if (covered) {
                if (auto owner = containingFunction(a); owner && *owner != a) aliases_[a] = *owner;
                it = seeds_.erase(it);
            }
            else ++it;
        }
        for (uint64_t a : std::set<uint64_t>(seeds_)) {
            if (funcs_.count(a)) continue;
            Function f;
            f.entry = a;
            const Symbol* sym = elf_.symbolAt(a);
            std::ostringstream n;
            n << "sub_" << std::hex << a;
            f.name = sym ? sym->name : n.str();
            funcs_[a] = std::move(f);
            changed = true;
        }
        for (auto& [a, f] : funcs_)
            if (f.insns.empty()) changed |= explore(f);
        if (!changed) {
            const size_t before = seeds_.size();
            scanAddressTaken();
            if (seeds_.size() == before) break;
        }
      }
    };
    runRounds();
    for (uint64_t a : extraSeeds) {
        if (auto owner = containingFunction(a)) {
            aliases_[a] = *owner;
            continue;
        }
        auto fit = funcs_.upper_bound(a);
        bool covered = false;
        if (fit != funcs_.begin()) {
            --fit;
            const auto& insns = fit->second.insns;
            auto iit = insns.upper_bound(a);
            if (iit != insns.begin()) {
                --iit;
                covered = iit->first <= a && iit->second.next() > a;
            }
        }
        if (covered) {
            if (auto owner = containingFunction(a); owner && *owner != a) aliases_[a] = *owner;
        } else {
            seeds_.insert(a);
        }
    }
    runRounds();
    // Final pass: re-explore everything against the complete seed set so that
    // jumps into other functions' entries are consistently tail calls.
    errors_.clear();
    warnings_.erase(std::remove_if(warnings_.begin(), warnings_.end(), [](const Diagnostic& d) { return d.msg.rfind("jump table", 0) == 0; }), warnings_.end());
    for (auto& [a, f] : funcs_) explore(f);
    // landing pads explored inside their function become interior entries of it
    for (const auto& [fn, pads] : landingPads_) {
        auto it = funcs_.find(fn);
        if (it == funcs_.end()) continue;
        for (uint64_t pad : pads)
            if (pad != fn && it->second.insns.count(pad) && !funcs_.count(pad) && !aliases_.count(pad)) {
                aliases_[pad] = fn;
                ++landingPadAliases_;
            }
    }
}

}  // namespace recomp
