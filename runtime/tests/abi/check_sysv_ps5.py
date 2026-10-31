#!/usr/bin/env python3
"""Compile the SysV probes for the PS5 target and assert the argument/result locations that
ABI_BRIDGE.md relies on. Usage: check_sysv_ps5.py [clang]. Exit 0 = all rules hold."""
import re, subprocess, sys, os

HERE = os.path.dirname(os.path.abspath(__file__))
CLANG = sys.argv[1] if len(sys.argv) > 1 else "clang"
TARGETS = ["x86_64-sie-ps5", "x86_64-unknown-freebsd"]  # PS5 triple first; FreeBSD amd64 is the same SysV ABI
FLAGS = ["-O2", "-ffreestanding", "-fno-asynchronous-unwind-tables", "-fno-stack-protector", "-S", "-o", "-"]

# function -> list of regexes that must all appear in its body (AT&T syntax)
EXPECT = {
    "stack_int_after_sse_overflow": [r"movq\s+24\(%rsp\), %rax"],
    "stack_sse_after_int_overflow": [r"movsd\s+16\(%rsp\), %xmm0"],
    "stack_long_double_aligned16": [r"fldt\s+24\(%rsp\)"],
    # rbp = entry rsp - 8: the vector is at entry rsp + 40 = argument area + 32 (32-byte aligned slot)
    "stack_int128_aligned16": [r"movq\s+24\(%rsp\), %rax", r"movq\s+32\(%rsp\), %rdx"],
    "ret_complex_long_double": [r"fldt\s+8\(%rsp\)", r"fxch"],
    "narrow_result_not_extended": [r"movq\s+%rdi, %rax"],
    "stack_m256_aligned32": [r"vmovaps\s+48\(%rbp\), %ymm0"],
    "struct_not_split_goes_to_stack": [r"movq\s+16\(%rsp\), %rax"],
    "struct_skipped_register_reused": [r"movq\s+%r9, %rax"],
    "narrow_arg_callee_trusts_extension": [r"movl\s+%edi, %eax"],
    "narrow_arg_caller_extends": [r"movsbl\s+\(%rdi\), %edi"],
    "ret_struct_long_double": [r"fldt\s+8\(%rsp\)"],
    "ret_float3": [r"%xmm1"],
    "ret_mixed": [r"movq\s+%rdi, %rax"],
    "variadic_callee": [r"testb\s+%al, %al", r"\$206158430216"],  # gp_offset 8 | fp_offset 48 << 32
    "variadic_caller_sets_al": [r"movb\s+\$2, %al"],
    "red_zone_leaf": [r"-\d+\(%rsp\)"],
    "_Z24non_trivial_by_reference10NonTrivial": [r"movq\s+\(%rdi\), %rax"],
}
FORBID = {
    "narrow_arg_callee_trusts_extension": [r"movsbl"],  # proves the callee does NOT re-extend
    "red_zone_leaf": [r"subq\s+\$\d+, %rsp"],
    "narrow_result_not_extended": [r"movsb", r"movzb"],
}

def compile_all(target):
    out = ""
    for src, lang in (("sysv_ps5_probe.c", "c"), ("sysv_ps5_probe.cpp", "c++")):
        r = subprocess.run([CLANG, "-x", lang, f"--target={target}"] + FLAGS + [os.path.join(HERE, src)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            return None, r.stderr
        out += r.stdout
    return out, ""

def bodies(asm):
    funcs, cur = {}, None
    for line in asm.splitlines():
        m = re.match(r"^([A-Za-z_][\w.$]*):", line)
        if m and not m.group(1).startswith(".L"):
            cur = m.group(1); funcs[cur] = []
        elif cur is not None and line.startswith("\t") and not line.lstrip().startswith("."):
            funcs[cur].append(line.strip())
    return {k: "\n".join(v) for k, v in funcs.items()}

asm, err = None, ""
for t in TARGETS:
    asm, err = compile_all(t)
    if asm is not None:
        print(f"target {t}")
        break
if asm is None:
    print("cannot compile probes:", err); sys.exit(2)
b = bodies(asm)
fail = 0
for fn, pats in EXPECT.items():
    body = b.get(fn)
    if body is None:
        print(f"FAIL {fn}: not found"); fail += 1; continue
    for p in pats:
        if not re.search(p, body):
            print(f"FAIL {fn}: expected /{p}/ in:\n{body}"); fail += 1
    for p in FORBID.get(fn, []):
        if re.search(p, body):
            print(f"FAIL {fn}: unexpected /{p}/ in:\n{body}"); fail += 1
print(f"{len(EXPECT)} probes, {fail} failure(s)")
sys.exit(1 if fail else 0)
