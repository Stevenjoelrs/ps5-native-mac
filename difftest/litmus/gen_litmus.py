#!/usr/bin/env python3
"""gen_litmus.py — multithreaded memory-ordering litmus tests for x86-TSO.

Each test is described once as abstract ops; this script emits
  build/litmus.S/.o/.elf   one snippet per thread body (runner ABI v1, DT_TF_LITMUS)
  build/litmus.dtbin       thread bodies + initial states
  build/litmus_spec.txt    test layout for dt_litmus (threads, variables, observations)
  litmus_expect.json       allowed outcome set per test, computed by the exhaustive
                           x86-TSO model (tso_model.py), cross-checked against the
                           hand-written forbidden/relaxed outcomes from the literature.
Shared variables live at arena offsets 0x2100.. (r15 = arena+0x2000), each on its
own 64-byte line.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "gen"))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, HERE)
import dtlib  # noqa: E402
from core import Corpus  # noqa: E402
from gen_corpus import build_elf  # noqa: E402
import tso_model  # noqa: E402

VAR_OFF = {"x": 0x100, "y": 0x140, "z": 0x180, "w": 0x1C0, "f0": 0x200, "f1": 0x240, "f2": 0x280, "f3": 0x2C0}
VALREG = {1: "r8d", 2: "r9d"}
R32 = {"rax": "eax", "rbx": "ebx", "rcx": "ecx", "rdx": "edx"}

st = lambda v, k: ("st", v, k)          # noqa: E731
nt = lambda v, k: ("nt", v, k)          # noqa: E731
ld = lambda r, v: ("ld", r, v)          # noqa: E731
MF, SF = ("mfence",), ("sfence",)

# name: (threads, observe, forbidden outcomes (literature), relaxed outcomes that TSO allows)
TESTS = {
    "MP": ([[st("x", 1), st("y", 1)], [ld("rax", "y"), ld("rbx", "x")]],
           [("reg", 1, "rax"), ("reg", 1, "rbx")], [(1, 0)], []),
    "MP+nt": ([[nt("x", 1), st("y", 1)], [ld("rax", "y"), ld("rbx", "x")]],
              [("reg", 1, "rax"), ("reg", 1, "rbx")], [], [(1, 0)]),
    "MP+nt+sfence": ([[nt("x", 1), SF, st("y", 1)], [ld("rax", "y"), ld("rbx", "x")]],
                     [("reg", 1, "rax"), ("reg", 1, "rbx")], [(1, 0)], []),
    "SB": ([[st("x", 1), ld("rax", "y")], [st("y", 1), ld("rax", "x")]],
           [("reg", 0, "rax"), ("reg", 1, "rax")], [], [(0, 0)]),
    "SB+mfences": ([[st("x", 1), MF, ld("rax", "y")], [st("y", 1), MF, ld("rax", "x")]],
                   [("reg", 0, "rax"), ("reg", 1, "rax")], [(0, 0)], []),
    "SB+xchgs": ([[("xchg", "rcx", "x", 1), ld("rax", "y")], [("xchg", "rcx", "y", 1), ld("rax", "x")]],
                 [("reg", 0, "rax"), ("reg", 1, "rax")], [(0, 0)], []),
    "SB+lockadds": ([[st("x", 1), ("lockadd", "f0", 0), ld("rax", "y")],
                     [st("y", 1), ("lockadd", "f1", 0), ld("rax", "x")]],
                    [("reg", 0, "rax"), ("reg", 1, "rax")], [(0, 0)], []),
    "SB+rfi": ([[st("x", 1), ld("rax", "x"), ld("rbx", "y")], [st("y", 1), ld("rax", "y"), ld("rbx", "x")]],
               [("reg", 0, "rax"), ("reg", 0, "rbx"), ("reg", 1, "rax"), ("reg", 1, "rbx")], [], [(1, 0, 1, 0)]),
    "LB": ([[ld("rax", "x"), st("y", 1)], [ld("rax", "y"), st("x", 1)]],
           [("reg", 0, "rax"), ("reg", 1, "rax")], [(1, 1)], []),
    "IRIW": ([[st("x", 1)], [st("y", 1)], [ld("rax", "x"), ld("rbx", "y")], [ld("rax", "y"), ld("rbx", "x")]],
             [("reg", 2, "rax"), ("reg", 2, "rbx"), ("reg", 3, "rax"), ("reg", 3, "rbx")], [(1, 0, 1, 0)], []),
    "WRC": ([[st("x", 1)], [ld("rax", "x"), st("y", 1)], [ld("rax", "y"), ld("rbx", "x")]],
            [("reg", 1, "rax"), ("reg", 2, "rax"), ("reg", 2, "rbx")], [(1, 1, 0)], []),
    "2+2W": ([[st("x", 1), st("y", 2)], [st("y", 1), st("x", 2)]],
             [("mem", "x"), ("mem", "y")], [(1, 1)], []),
    "R": ([[st("x", 1), st("y", 1)], [st("y", 2), ld("rax", "x")]],
          [("mem", "y"), ("reg", 1, "rax")], [], [(2, 0)]),
    "R+mfence": ([[st("x", 1), st("y", 1)], [st("y", 2), MF, ld("rax", "x")]],
                 [("mem", "y"), ("reg", 1, "rax")], [(2, 0)], []),
    "CoRR": ([[st("x", 1), st("x", 2)], [ld("rax", "x"), ld("rbx", "x")]],
             [("reg", 1, "rax"), ("reg", 1, "rbx")], [(2, 1), (2, 0), (1, 0)], []),
}


def asm_for(op):
    k = op[0]
    if k == "st":
        return ["mov dword ptr [r15+%d], %d" % (VAR_OFF[op[1]], op[2])]
    if k == "nt":
        return ["movnti dword ptr [r15+%d], %s" % (VAR_OFF[op[1]], VALREG[op[2]])]
    if k == "ld":
        return ["mov %s, dword ptr [r15+%d]" % (R32[op[1]], VAR_OFF[op[2]])]
    if k == "mfence":
        return ["mfence"]
    if k == "sfence":
        return ["sfence"]
    if k == "xchg":
        return ["mov %s, %d" % (R32[op[1]], op[3]), "xchg dword ptr [r15+%d], %s" % (VAR_OFF[op[2]], R32[op[1]])]
    if k == "lockadd":
        return ["lock add dword ptr [r15+%d], %d" % (VAR_OFF[op[1]], op[2])]
    raise ValueError(op)


def main():
    out = os.path.join(HERE, "build")
    os.makedirs(out, exist_ok=True)
    C = Corpus()
    spec = []
    expect = {}
    problems = []
    for name, (threads, observe, forbidden, relaxed) in TESTS.items():
        allowed = tso_model.allowed_outcomes(threads, observe)
        for f in forbidden:
            if f in allowed:
                problems.append("%s: literature-forbidden %s is allowed by the model" % (name, f))
        for r in relaxed:
            if r not in allowed:
                problems.append("%s: relaxed outcome %s not allowed by the model" % (name, r))
        everything = tso_model.all_combinations(threads, observe)
        expect[name] = {
            "threads": [[" ; ".join(asm_for(op)) for op in th] for th in threads],
            "observe": [list(o) for o in observe],
            "allowed": sorted(list(a) for a in allowed),
            "forbidden_by_tso": sorted(list(x) for x in everything - allowed),
            "relaxed_tso_outcomes": [list(r) for r in relaxed],
        }
        vars_used = sorted({VAR_OFF[v] for v in VAR_OFF if any(
            v in op[1:] for th in threads for op in th)})
        spec.append("test %s %d" % (name, len(threads)))
        for t, th in enumerate(threads):
            tid, rng, s = C.new("litmus", "%s.t%d" % (name.replace("+", "_"), t))
            s.gpr[4] = dtlib.DEFAULT_RSP - 0x1000 * t
            s.gpr[8], s.gpr[9] = 1, 2
            for r in ("rax", "rbx", "rcx", "rdx"):
                s.gpr[["rax", "rcx", "rdx", "rbx"].index(r)] = 0
            asm = [a for op in th for a in asm_for(op)]
            C.add(tid, "litmus", s, asm)
            C.tests[-1]["litmus"] = True
            spec.append("thread %d %s" % (t, tid))
        for off in vars_used:
            spec.append("var 0x%x 4" % (dtlib.ARENA_BASE + 0x2000 + off - dtlib.ARENA_BASE))
        for o in observe:
            if o[0] == "reg":
                spec.append("obs reg %d %d" % (o[1], dtlib.GPR_NAMES.index(o[2])))
            else:
                spec.append("obs mem 0x%x 4" % (0x2000 + VAR_OFF[o[1]]))
        spec.append("end")
    if problems:
        print("\n".join(problems))
        raise SystemExit("TSO model disagrees with the literature expectations")
    build_elf(C.tests, out, "litmus")
    dtlib.pack_corpus(C.tests, os.path.join(out, "litmus.dtbin"), "gen_litmus.py")
    with open(os.path.join(out, "litmus_spec.txt"), "w") as f:
        f.write("\n".join(spec) + "\n")
    with open(os.path.join(HERE, "litmus_expect.json"), "w") as f:
        json.dump(expect, f, indent=1)
    dtlib.write_jsonl(os.path.join(HERE, "litmus_threads.jsonl"), C.tests)
    print("litmus: %d tests, %d thread bodies; model agrees with literature for all" % (len(TESTS), len(C.tests)))


if __name__ == "__main__":
    main()
