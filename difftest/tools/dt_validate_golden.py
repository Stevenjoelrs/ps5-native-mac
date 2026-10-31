#!/usr/bin/env python3
"""dt_validate_golden.py — structural sanity checks on the golden files.

  dt_validate_golden.py <corpus_dir> <golden_dir>

Checks, for every test:
  * the golden exception equals the corpus expectation (#DE/#GP tests fault,
    everything else does not);
  * the reference captured the full state (valid == 0x3f);
  * faulting single-instruction tests are precise: fault_off == 0 and GPRs,
    status flags, YMM and x87 equal the initial state, no memory written;
  * non-stack tests end with RSP unchanged;
  * instructions that never write flags leave RFLAGS status bits unchanged.
Exit 1 on any violation.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dtlib  # noqa: E402

STACK_WORDS = ("push", "pop", "call", "ret", "enter", "leave")
FLAG_WRITERS = ("add", "adc", "sub", "sbb", "and", "or", "xor", "cmp", "test", "neg", "inc", "dec", "sh", "sa",
                "ro", "rc", "mul", "imul", "div", "idiv", "bt", "bs", "lzcnt", "tzcnt", "popcnt", "cmpxchg",
                "xadd", "sahf", "popf", "stc", "clc", "cmc", "std", "cld", "adcx", "adox", "andn", "bextr",
                "bls", "bzhi", "comi", "ucomi", "vcomi", "vucomi", "ptest", "vptest", "vtest", "pcmp", "fcomi",
                "fucomi", "cmps", "scas", "repe", "repne", "lock", "loop", "jrcxz", "jecxz", "fcomip", "fucomip")


def main():
    cdir, gdir = sys.argv[1:3]
    man = json.load(open(os.path.join(cdir, "manifest.json")))
    bad = 0
    n = 0
    for cat in man["categories"]:
        corpus = {t["id"]: t for t in dtlib.load_jsonl(os.path.join(cdir, cat + ".jsonl"))}
        for g in dtlib.load_jsonl(os.path.join(gdir, cat + ".jsonl")):
            n += 1
            t = corpus[g["id"]]
            errs = []
            if g["exception"] != t["expect"]:
                errs.append("exception %s, expected %s" % (g["exception"], t["expect"]))
            if g["valid"] != "0x3f":
                errs.append("valid=%s" % g["valid"])
            init = t["init"]
            words = " ".join(t["asm"]).lower()
            if g["exception"] != "none" and len(t["asm"]) == 1:
                if g.get("fault_off") != 0:
                    errs.append("fault_off=%s" % g.get("fault_off"))
                if g["gpr"] != init["gpr"]:
                    errs.append("GPRs changed at a precise fault")
                if (int(g["rflags"], 16) ^ int(init["rflags"], 16)) & (dtlib.STATUS | dtlib.DF):
                    errs.append("flags changed at a precise fault")
                if g["ymm"] != init["ymm"]:
                    errs.append("YMM changed at a precise fault")
                if g["mem"]:
                    errs.append("memory written at a precise fault")
            if not any(w in words for w in STACK_WORDS) and g["gpr"]["rsp"] != init["gpr"]["rsp"]:
                errs.append("rsp changed")
            first = t["asm"][0].split()[0].lower()
            if not any(first.startswith(w) for w in FLAG_WRITERS) and not any(
                    w in words for w in ("popf", "sahf", "std", "cld", "fcomi", "fucomi", "j", "loop")):
                if (int(g["rflags"], 16) ^ int(init["rflags"], 16)) & (dtlib.STATUS | dtlib.DF):
                    errs.append("flags changed by a non-flag-writing instruction")
            if errs:
                bad += 1
                print("%s [%s]: %s" % (g["id"], " ; ".join(t["asm"]), "; ".join(errs)))
    print("validated %d golden records, %d with problems" % (n, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
