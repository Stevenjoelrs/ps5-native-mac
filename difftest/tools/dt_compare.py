#!/usr/bin/env python3
"""dt_compare.py — compare a backend's results against the golden files.

  dt_compare.py <candidate.dtres> [--corpus corpus] [--golden golden]
                [--prefix P] [--ignore mxcsr-flags,x87,mem,ymm-hi]
                [--show N] [--json report.json] [--allow-missing]

A test PASSES when, after applying the per-test masks recorded in the
corpus (rflags_mask, undef, fsw_mask), every compared element is equal:
  exception (+ fault_off), 16 GPRs, RFLAGS & mask, MXCSR, YMM0-15 (both
  halves), x87 FCW / FSW&mask / abridged FTW / ST(i) of valid registers,
  and the set of changed arena bytes.
Exit status: 0 all compared tests pass, 1 otherwise.
--ignore exists for triage only; a run with ignores is never a full pass
(the summary says so).
"""
import argparse
import collections
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dtlib  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load_dir(d, kind):
    out = {}
    man = json.load(open(os.path.join(d, "manifest.json")))
    cats = man["categories"] if kind == "corpus" else None
    if cats is None:
        cats = json.load(open(os.path.join(ROOT, "corpus", "manifest.json")))["categories"]
    for c in cats:
        p = os.path.join(d, c + ".jsonl")
        if os.path.exists(p):
            for r in dtlib.load_jsonl(p):
                out[r["id"]] = r
    return out


def memmap(changes):
    m = {}
    for off, data in changes:
        for i, b in enumerate(data):
            m[off + i] = b
    return m


def golden_memmap(g):
    return memmap([(int(x["off"], 16), bytes.fromhex(x["hex"])) for x in g["mem"]])


def compare_one(t, g, r, ignore):
    """Return list of human-readable differences (empty = pass)."""
    diffs = []
    if r["status"]:
        return ["backend error (status=%d): no execution" % r["status"]]
    s = r["state"]
    cmpm = t["compare"]
    undef = set(cmpm["undef"])
    gexc = g["exception"]
    cexc = dtlib.EXC_NAMES.get(s["exception"], "OTHER")
    if gexc != cexc:
        diffs.append("exception: golden=%s got=%s" % (gexc, cexc))
        return diffs
    if gexc != "none" and g.get("fault_off") != s["fault_off"]:
        diffs.append("fault_off: golden=%s got=%d" % (g.get("fault_off"), s["fault_off"]))
    gv, cv = int(g["valid"], 16), s["valid"]
    for i, n in enumerate(dtlib.GPR_NAMES):
        if n in undef:
            continue
        gval = int(g["gpr"][n], 16)
        if gval != s["gpr"][i]:
            diffs.append("%s: golden=%#018x got=%#018x" % (n, gval, s["gpr"][i]))
    fm = int(cmpm["rflags_mask"], 16)
    grf = int(g["rflags"], 16)
    if (grf ^ s["rflags"]) & fm:
        bad = (grf ^ s["rflags"]) & fm
        names = [nm for nm, b in (("CF", 1), ("PF", 4), ("AF", 16), ("ZF", 64), ("SF", 128), ("DF", 1024), ("OF", 2048)) if bad & b]
        diffs.append("rflags: golden=%#x got=%#x mask=%#x differ=%s" % (grf, s["rflags"], fm, ",".join(names)))
    gmx = int(g["mxcsr"], 16)
    mxm = 0xFFFFFFC0 if "mxcsr-flags" in ignore or "mxcsr.flags" in undef else 0xFFFFFFFF
    if "mxcsr.DE" in undef:
        mxm &= ~0x2
    if (gmx ^ s["mxcsr"]) & mxm:
        diffs.append("mxcsr: golden=%#x got=%#x" % (gmx, s["mxcsr"]))
    hi_ok = (gv & dtlib.VALID_YMM_HI) and (cv & dtlib.VALID_YMM_HI) and "ymm-hi" not in ignore
    if "ymm" not in ignore:
        for rgi in range(16):
            if "ymm%d" % rgi in undef:
                continue
            gy = bytes.fromhex(g["ymm"][rgi])
            cy = s["ymm"][rgi]
            if gy[:16] != cy[:16]:
                diffs.append("xmm%d: golden=%s got=%s" % (rgi, gy[:16].hex(), cy[:16].hex()))
            if hi_ok and "ymm%d.hi" % rgi not in undef and gy[16:] != cy[16:]:
                diffs.append("ymm%d.hi: golden=%s got=%s" % (rgi, gy[16:].hex(), cy[16:].hex()))
    if "x87" not in ignore and "x87" not in undef:
        gx = g["x87"]
        gfcw, gfsw, gftw = int(gx["fcw"], 16), int(gx["fsw"], 16), int(gx["ftw"], 16)
        fsm = int(cmpm.get("fsw_mask", "0xffff"), 16)
        if gfcw != s["fcw"]:
            diffs.append("fcw: golden=%#x got=%#x" % (gfcw, s["fcw"]))
        if (gfsw ^ s["fsw"]) & fsm:
            diffs.append("fsw: golden=%#x got=%#x mask=%#x" % (gfsw, s["fsw"], fsm))
        if gftw != s["ftw"]:
            diffs.append("ftw: golden=%#04x got=%#04x" % (gftw, s["ftw"]))
        top = (gfsw >> 11) & 7
        for i in range(8):
            if gftw & (1 << ((top + i) & 7)):
                if bytes.fromhex(gx["st"][i]) != s["st"][i]:
                    diffs.append("st(%d): golden=%s got=%s" % (i, gx["st"][i], s["st"][i].hex()))
    if "mem" not in ignore:
        gm, cm = golden_memmap(g), memmap(r["changes"])
        if gm != cm:
            keys = sorted(set(gm) | set(cm))
            bad = [k for k in keys if gm.get(k) != cm.get(k)]
            diffs.append("memory: %d byte(s) differ, first at arena+%#x (golden=%s got=%s)" % (
                len(bad), bad[0], "%02x" % gm[bad[0]] if bad[0] in gm else "unchanged",
                "%02x" % cm[bad[0]] if bad[0] in cm else "unchanged"))
    return diffs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("candidate")
    ap.add_argument("--corpus", default=os.path.join(ROOT, "corpus"))
    ap.add_argument("--golden", default=os.path.join(ROOT, "golden"))
    ap.add_argument("--prefix", default="", help="comma-separated id prefixes")
    ap.add_argument("--ignore", default="")
    ap.add_argument("--show", type=int, default=20)
    ap.add_argument("--json")
    ap.add_argument("--allow-missing", action="store_true",
                    help="do not count corpus tests absent from the candidate as failures")
    a = ap.parse_args()
    ignore = set(x for x in a.ignore.split(",") if x)
    prefixes = tuple(x for x in a.prefix.split(",")) or ("",)

    def pref(tid):
        return tid.startswith(prefixes)
    corpus = load_dir(a.corpus, "corpus")
    golden = load_dir(a.golden, "golden")
    producer, results = dtlib.read_results(a.candidate)
    seen = set()
    stats = collections.defaultdict(lambda: [0, 0])
    fails = []
    for r in results:
        tid = r["id"]
        if not pref(tid) or tid not in golden:
            continue
        seen.add(tid)
        t = corpus[tid]
        d = compare_one(t, golden[tid], r, ignore)
        stats[t["cat"]][0 if not d else 1] += 1
        if d:
            fails.append({"id": tid, "asm": t["asm"], "diffs": d})
    missing = [tid for tid in golden if pref(tid) and tid not in seen]
    if not a.allow_missing:
        for tid in missing:
            stats[corpus[tid]["cat"]][1] += 1
            fails.append({"id": tid, "asm": corpus[tid]["asm"], "diffs": ["missing from candidate results"]})
    tp = sum(v[0] for v in stats.values())
    tf = sum(v[1] for v in stats.values())
    print("candidate: %s   golden: %s" % (producer, a.golden))
    for c in sorted(stats):
        p, f = stats[c]
        print("  %-8s pass %5d  fail %5d" % (c, p, f))
    print("TOTAL pass %d fail %d%s" % (tp, tf, ("   (ignoring: %s — NOT a full pass)" % ",".join(sorted(ignore))) if ignore else ""))
    for f in fails[:a.show]:
        print("FAIL %s  [%s]" % (f["id"], " ; ".join(f["asm"])))
        for d in f["diffs"][:6]:
            print("     " + d)
    if a.json:
        with open(a.json, "w") as fh:
            json.dump({"producer": producer, "pass": tp, "fail": tf, "ignore": sorted(ignore),
                       "per_category": stats, "failures": fails}, fh, indent=1)
    sys.exit(0 if tf == 0 else 1)


if __name__ == "__main__":
    main()
