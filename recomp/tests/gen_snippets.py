#!/usr/bin/env python3
"""Generate instruction-level differential tests (register + flags + memory state).

Each snippet is an x86-64 function snip_N(State* rdi):
    save callee-saved regs; load rax..r15 (except rsp, rdi) and two memory slots
    from *rdi; run a flag-setting prelude (add r14, r15) so input flags are
    data-dependent; run the instruction(s) under test; store every register and
    the memory slots back; store the flags that are architecturally DEFINED for
    that instruction via setcc (undefined flags are never compared).
The same .S is assembled for the x86 oracle (run on qemu-x86_64 -cpu max) and
recompiled to arm64; the harness prints the final state for both.

State layout (bytes): r[16] at 0 (index = x86 encoding; rsp/rdi slots unused),
mem[2] at 128, flags out at 144: cf pf zf sf of (one byte each).
"""
import sys

CF, PF, ZF, SF, OF = 1, 2, 4, 8, 16
ALL = CF | PF | ZF | SF | OF
FLAGNAMES = [(CF, "setc", 144), (PF, "setp", 145), (ZF, "setz", 146), (SF, "sets", 147), (OF, "seto", 148)]

R64 = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]
R32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d"]
R16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di", "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"]
R8 = ["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil", "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b"]
REGS = {64: R64, 32: R32, 16: R16, 8: R8}
PTR = {64: "qword", 32: "dword", 16: "word", 8: "byte"}
MEM0 = "[rdi + 128]"
MEM1 = "[rdi + 136]"

snips = []  # (asm lines, flagmask, description)


def add(lines, mask, desc=None):
    if isinstance(lines, str):
        lines = [lines]
    snips.append((lines, mask, desc or "; ".join(lines)))


# Register pairs avoiding rsp/rdi (and r14/r15 which feed the prelude).
PAIRS = [(0, 3), (1, 2), (8, 9), (6, 13), (3, 3), (12, 0)]
IMMS = {8: [0, 1, 0x7f, -128, -1, 0x55], 16: [0, 1, 0x7fff, -32768, -1, 0x1234], 32: [0, 1, 0x7fffffff, -2147483648, -1, 0x12345678],
        64: [0, 1, 0x7fffffff, -2147483648, -1, 0x12345678]}

for op in ["add", "sub", "adc", "sbb", "and", "or", "xor", "cmp", "test"]:
    for bits in (8, 16, 32, 64):
        R = REGS[bits]
        logic = op in ("and", "or", "xor", "test")
        mask = (CF | PF | ZF | SF | OF)
        for a, b in PAIRS:
            add(f"{op} {R[a]}, {R[b]}", mask)
        for imm in IMMS[bits]:
            add(f"{op} {R[1]}, {imm}", mask)
        add(f"{op} {PTR[bits]} ptr {MEM0}, {R[3]}", mask)
        add(f"{op} {R[2]}, {PTR[bits]} ptr {MEM1}", mask) if op != "test" else None
        add(f"{op} {PTR[bits]} ptr {MEM1}, {IMMS[bits][-1]}", mask)
    # high-byte registers
    add(f"{op} ah, bl", ALL)
    add(f"{op} ch, dh", ALL)

for op in ["inc", "dec", "neg", "not"]:
    for bits in (8, 16, 32, 64):
        R = REGS[bits]
        mask = 0 if op == "not" else (PF | ZF | SF | OF | (CF if op == "neg" else 0))
        add(f"{op} {R[0]}", mask)
        add(f"{op} {R[9]}", mask)
        add(f"{op} {PTR[bits]} ptr {MEM0}", mask)
    add(f"{op} bh", 0 if op == "not" else (PF | ZF | SF | OF | (CF if op == "neg" else 0)))

# Shifts and rotates.
for op in ["shl", "shr", "sar", "rol", "ror"]:
    rot = op in ("rol", "ror")
    for bits in (8, 16, 32, 64):
        R = REGS[bits]
        szp = 0 if rot else (PF | ZF | SF)
        add(f"{op} {R[0]}, 1", CF | OF | szp)
        for imm in (3, bits - 1):
            add(f"{op} {R[3]}, {imm}", CF | szp)
        # by cl: keep the count in range where CF is defined for every size
        cm = {8: 7, 16: 15, 32: 31, 64: 63}[bits]
        add([f"and ecx, {cm}", f"{op} {R[2]}, cl"], CF | szp, f"{op} {R[2]}, cl (cl&{cm})")
        add([f"and ecx, {cm}", f"{op} {PTR[bits]} ptr {MEM0}, cl"], CF | szp, f"{op} mem{bits}, cl")
        add(f"{op} {PTR[bits]} ptr {MEM1}, 1", CF | OF | szp)

# Multiply / divide.
for bits in (8, 16, 32, 64):
    R = REGS[bits]
    add(f"mul {R[3]}", CF | OF)
    add(f"imul {R[3]}", CF | OF)
    add(f"mul {PTR[bits]} ptr {MEM0}", CF | OF)
    if bits >= 16:
        add(f"imul {R[0]}, {R[3]}", CF | OF)
        add(f"imul {R[2]}, {R[1]}, {IMMS[bits][-1] if bits > 16 else 0x123}", CF | OF)
        add(f"imul {R[2]}, {R[1]}, -7", CF | OF)
        add(f"imul {R[8]}, {PTR[bits]} ptr {MEM1}", CF | OF)
for bits in (32, 64):
    R = REGS[bits]
    # unsigned: rdx := 0, divisor forced odd (non-zero)
    add([f"xor edx, edx", f"or {R[3]}, 1", f"div {R[3]}"], 0, f"div {bits}")
    add([f"shr {R[3]}, 1", f"or {R[3]}, 1", ("cdq" if bits == 32 else "cqo"), f"idiv {R[3]}"], 0, f"idiv {bits} (positive divisor)")
    add([f"or {R[3]}, 1", f"neg {R[3]}", ("cdq" if bits == 32 else "cqo"), f"idiv {R[3]}"] if False else [f"shr {R[3]}, 2", f"or {R[3]}, 3", f"neg {R[3]}", ("cdq" if bits == 32 else "cqo"), f"idiv {R[3]}"], 0, f"idiv {bits} (negative divisor <= -3)")

# setcc / cmovcc over all conditions (flags come from the prelude).
CONDS = ["o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"]
for c in CONDS:
    add(f"set{c} al", 0)
    add(f"set{c} byte ptr {MEM0}", 0)
    add(f"cmov{c} rbx, rcx", 0)
    add(f"cmov{c} ebx, ecx", 0)   # 32-bit cmov zero-extends even when false
    add(f"cmov{c} dx, r8w", 0)
    add(f"cmov{c} rax, qword ptr {MEM1}", 0)

# Bit operations.
for bits in (16, 32, 64):
    R = REGS[bits]
    for op in ("bt", "bts", "btr", "btc"):
        add(f"{op} {R[0]}, {R[1]}", CF)
        add(f"{op} {R[3]}, {bits - 3}", CF)
        add(f"{op} {PTR[bits]} ptr {MEM0}, 5", CF)
    add([f"bts {R[3]}, {bits - 5}", f"bsf {R[0]}, {R[3]}"], ZF, f"bsf {bits}")
    add([f"bts {R[3]}, 2", f"bsr {R[0]}, {R[3]}"], ZF, f"bsr {bits}")
    add(f"tzcnt {R[0]}, {R[3]}", CF | ZF)
    add(f"lzcnt {R[0]}, {R[3]}", CF | ZF)
    add(f"popcnt {R[0]}, {R[3]}", ALL)
    add([f"xor {R[3]}, {R[3]}", f"tzcnt {R[0]}, {R[3]}"], CF | ZF, f"tzcnt {bits} zero")
    add([f"xor {R[3]}, {R[3]}", f"lzcnt {R[0]}, {R[3]}"], CF | ZF, f"lzcnt {bits} zero")
add("bswap eax", 0)
add("bswap r9", 0)

# Data movement and conversions.
for line in ["mov al, bh", "mov ah, cl", "mov bh, ch", "mov eax, ebx", "mov ax, r9w", "mov r10b, al", "movzx eax, bh", "movzx rcx, word ptr [rdi + 130]",
             "movsx rax, bl", "movsx ecx, ax", "movsx rdx, word ptr [rdi + 136]", "movsxd rax, ebx", "movsxd r8, dword ptr [rdi + 132]",
             "movzx r9d, byte ptr [rdi + 137]", "mov byte ptr [rdi + 129], ah", "mov word ptr [rdi + 134], r12w", "mov dword ptr [rdi + 128], -5",
             "mov qword ptr [rdi + 136], -6", "movabs r11, 0x123456789abcdef0", "mov ecx, -1", "cdq", "cqo", "cdqe", "cwde", "cbw", "cwd",
             "xchg rax, rbx", "xchg ecx, edx", "xchg ah, al", "xchg qword ptr [rdi + 128], r9", "lea rax, [rbx + rcx*4 + 0x1234]",
             "lea eax, [rbx + rcx*8 - 5]", "lea r12, [r12 + r12*2]", "lea cx, [rax + rdx]", "push rbx\npop rcx", "push -3\npop rdx",
             "push qword ptr [rdi + 136]\npop qword ptr [rdi + 128]", "clc", "stc", "cmc"]:
    mask = CF if line in ("clc", "stc", "cmc") else 0
    add(line.split("\n"), mask, line.replace("\n", "; "))

# Atomics (single-threaded semantics + flags).
for bits in (32, 64):
    R = REGS[bits]
    add(f"lock xadd {PTR[bits]} ptr {MEM0}, {R[3]}", ALL)
    add(f"lock cmpxchg {PTR[bits]} ptr {MEM0}, {R[3]}", ALL)
    add([f"mov {R[0]}, {PTR[bits]} ptr {MEM0}", f"lock cmpxchg {PTR[bits]} ptr {MEM0}, {R[3]}"], ALL, f"cmpxchg {bits} (equal)")
    add(f"lock add {PTR[bits]} ptr {MEM1}, {R[1]}", ALL)
    add(f"lock inc {PTR[bits]} ptr {MEM1}", PF | ZF | SF | OF)

# review-recomp: CS/DS/ES/SS overrides are ignored in 64-bit mode.
add("mov eax, dword ptr ds:[rdi + 128]", 0)
add("add qword ptr ss:[rdi + 136], rbx", ALL)
add("mov ecx, dword ptr cs:[rdi + 132]", 0)
add("xor word ptr es:[rdi + 130], dx", ALL)

# review-recomp: locked RMW forms at every width (CAS-loop lifting), xchg mem,
# rotates by cl with the full 5-bit count (CF defined whenever count&31 != 0,
# including multiples of the width for 8/16-bit), count-0 shifts of 32-bit regs.
add(f"lock adc byte ptr {MEM0}, bl", ALL)
add(f"lock sbb word ptr {MEM1}, cx", ALL)
add(f"lock sub dword ptr {MEM0}, -7", ALL)
add(f"lock neg qword ptr {MEM1}", ALL)
add(f"lock not word ptr {MEM0}", 0)
add(f"lock dec byte ptr {MEM1}", PF | ZF | SF | OF)
add(f"lock and qword ptr {MEM0}, rdx", ALL)
add(f"lock or word ptr {MEM1}, 0x1234", ALL)
add(f"lock xor byte ptr {MEM0}, ah", ALL)
add(f"lock btc qword ptr {MEM0}, 63", CF)
add(f"lock bts word ptr {MEM1}, 3", CF)
add(f"lock btr dword ptr {MEM0}, 31", CF)
add(f"xchg byte ptr {MEM0}, bl", 0)
add(f"xchg word ptr {MEM1}, cx", 0)
add(f"xchg dword ptr {MEM0}, esi", 0)
for bits in (8, 16):
    R = REGS[bits]
    for op in ("rol", "ror"):
        add([f"and ecx, 31", f"{op} {R[0]}, cl"], CF, f"{op} {R[0]}, cl (cl&31)")
for op in ("shl", "shr", "sar", "rol", "ror"):
    add([f"xor ecx, ecx", f"{op} ebx, cl"], ALL, f"{op} ebx, cl (cl=0: flags kept, upper half zeroed)")

# Multi-instruction sequences with flag consumers (128-bit add, carries through branches).
add(["add rax, rbx", "adc rcx, rdx", "sbb r8, r9", "setb r10b"], ALL)
add(["sub eax, ebx", "sbb ecx, 0", "adc edx, -1"], ALL)
add(["cmp rax, rbx", "jb 1f", "mov rcx, 1", "jmp 2f", "1: mov rcx, 2", "2: nop"], 0, "cmp/jb diamond")
add(["test eax, eax", "jle 1f", "neg rbx", "1: nop"], 0, "test/jle")
add(["mov ecx, 13", "1: add rax, rcx", "rol rax, 7", "dec ecx", "jnz 1b"], ALL & ~OF, "counted loop")

PRELUDE = ["add r14, r15"]


def emit_s(path):
    out = [".intel_syntax noprefix", ".text"]
    for i, (lines, mask, desc) in enumerate(snips):
        name = f"snip_{i}"
        out += [f".globl {name}", f".type {name},@function", f"{name}:", "  push rbx", "  push rbp", "  push r12", "  push r13", "  push r14", "  push r15"]
        for r in range(16):
            if r in (4, 7):
                continue
            out.append(f"  mov {R64[r]}, qword ptr [rdi + {r * 8}]")
        out += ["  " + p for p in PRELUDE]
        out += ["  " + ln for ln in lines]
        for r in range(16):
            if r in (4, 7):
                continue
            out.append(f"  mov qword ptr [rdi + {r * 8}], {R64[r]}")
        for bit, setcc, off in FLAGNAMES:
            if mask & bit:
                out.append(f"  {setcc} byte ptr [rdi + {off}]")
        out += ["  pop r15", "  pop r14", "  pop r13", "  pop r12", "  pop rbp", "  pop rbx", "  ret", f".size {name}, .-{name}", ""]
    open(path, "w").write("\n".join(out) + "\n")


def emit_h(path):
    out = ["/* generated by gen_snippets.py */", f"#define NSNIP {len(snips)}"]
    out.append("static const char* const snip_desc[NSNIP] = {")
    for lines, mask, desc in snips:
        out.append('  "' + desc.replace('"', "'") + '",')
    out.append("};")
    out.append("#ifndef NATIVE")
    for i in range(len(snips)):
        out.append(f"void snip_{i}(void*);")
    out.append("static void (*const snip_fn[NSNIP])(void*) = {" + ", ".join(f"snip_{i}" for i in range(len(snips))) + "};")
    out.append("#endif")
    open(path, "w").write("\n".join(out) + "\n")


if __name__ == "__main__":
    emit_s(sys.argv[1])
    emit_h(sys.argv[2])
    print(f"{len(snips)} snippets", file=sys.stderr)
