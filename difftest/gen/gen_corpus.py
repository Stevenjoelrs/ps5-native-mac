#!/usr/bin/env python3
"""gen_corpus.py — build the x86-64 instruction-semantics corpus.

Outputs (in corpus/):
  snippets.S       all snippets, section .dtcode, labels dt_t<N>/dt_t<N>_end,
                   each followed by "jmp [rip+dt_exit_slot]" (not part of the snippet)
  snippets.o       assembled object (linked into the x86 reference runner)
  snippets.elf     standalone static ELF with .dtcode at DT_CODE_BASE and
                   symbols dt_t<N> (input for the recompiler)
  <cat>.jsonl      canonical test records (asm, code bytes, init state, compare masks)
  corpus.dtbin     binary corpus consumed by every runner (ABI v1)
  manifest.json    counts per category

Deterministic: the same generator source always yields byte-identical output.
"""
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))

import dtlib  # noqa: E402
from core import Corpus  # noqa: E402
import cat_int  # noqa: E402
import cat_simd  # noqa: E402
import cat_x87_atomic  # noqa: E402

CROSS = os.environ.get("DT_CROSS", "x86_64-linux-gnu-")


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        sys.stderr.write(r.stdout + r.stderr)
        raise SystemExit("command failed: %s" % " ".join(cmd))
    return r.stdout


def write_snippets(tests, path):
    lines = [".intel_syntax noprefix", ".section .dtcode,\"ax\",@progbits", ".globl dt_snippets_begin",
             "dt_snippets_begin:"]
    linemap = {}
    for i, t in enumerate(tests):
        lines.append(".balign 16")
        lines.append("/* %s */" % t["id"])
        lines.append(".globl dt_t%d" % i)
        lines.append("dt_t%d:" % i)
        for a in t["asm"]:
            lines.append("    " + a)
            linemap[len(lines)] = t["id"]
        lines.append(".globl dt_t%d_end" % i)
        lines.append("dt_t%d_end:" % i)
        lines.append("    jmp qword ptr [rip+dt_exit_slot]")
    # Absolute pointer to the runner's dt_exit; the RIP-relative indirect jump
    # keeps snippet bytes position-independent and leaves flags/registers intact.
    lines += [".balign 8", ".globl dt_exit_slot", "dt_exit_slot:", "    .quad dt_exit"]
    lines.append(".section .note.GNU-stack,\"\",@progbits")
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    return linemap


def build_elf(tests, out, stem="snippets"):
    """Assemble tests into <stem>.S/.o, link <stem>.elf with .dtcode at
    DT_CODE_BASE, and fill code_addr/code_hex/sym into each test."""
    spath = os.path.join(out, stem + ".S")
    linemap = write_snippets(tests, spath)
    obj = os.path.join(out, stem + ".o")
    r = subprocess.run([CROSS + "as", "--64", "-o", obj, spath], capture_output=True, text=True)
    if r.returncode:
        for m in re.finditer(r"\.S:(\d+): (Error: .*)", r.stderr):
            print("ASM ERROR %s: %s" % (linemap.get(int(m.group(1)), "?"), m.group(2)))
        raise SystemExit("assembly failed")
    stub_s = os.path.join(out, "exit_stub.S")
    with open(stub_s, "w") as f:
        f.write(".text\n.globl dt_exit\n.globl _start\n_start:\ndt_exit:\n    ud2\n"
                ".section .note.GNU-stack,\"\",@progbits\n")
    stub_o = os.path.join(out, "exit_stub.o")
    run([CROSS + "as", "--64", "-o", stub_o, stub_s])
    elf = os.path.join(out, stem + ".elf")
    run([CROSS + "ld", "-static", "-nostdlib", "--section-start=.dtcode=0x%x" % dtlib.CODE_BASE,
         "-o", elf, obj, stub_o])
    syms = {}
    for line in run([CROSS + "nm", elf]).splitlines():
        p = line.split()
        if len(p) == 3:
            syms[p[2]] = int(p[0], 16)
    binp = os.path.join(out, stem + ".dtcode.bin")
    run([CROSS + "objcopy", "-O", "binary", "--only-section=.dtcode", elf, binp])
    blob = open(binp, "rb").read()
    os.remove(binp)
    base = syms["dt_snippets_begin"]
    assert base == dtlib.CODE_BASE, hex(base)
    for i, t in enumerate(tests):
        a, e = syms["dt_t%d" % i], syms["dt_t%d_end" % i]
        t["code_addr"] = "0x%x" % a
        t["code_hex"] = blob[a - base:e - base].hex()
        t["sym"] = "dt_t%d" % i


def main():
    out = os.path.join(ROOT, "corpus")
    os.makedirs(out, exist_ok=True)
    C = Corpus()
    cat_int.gen_all(C)
    cat_simd.gen_all(C)
    cat_x87_atomic.gen_all(C)
    tests = C.tests
    build_elf(tests, out)
    cats = {}
    for t in tests:
        cats.setdefault(t["cat"], []).append(t)
    for c, rows in cats.items():
        dtlib.write_jsonl(os.path.join(out, "%s.jsonl" % c), rows)
    dtlib.pack_corpus(tests, os.path.join(out, "corpus.dtbin"))
    manifest = {"abi_version": dtlib.ABI_VERSION, "total": len(tests),
                "categories": {c: len(r) for c, r in sorted(cats.items())},
                "distinct_forms": len(C.counters),
                "expect_fault": sum(1 for t in tests if t["expect"] != "none")}
    with open(os.path.join(out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=1)
    print(json.dumps(manifest))


if __name__ == "__main__":
    main()
