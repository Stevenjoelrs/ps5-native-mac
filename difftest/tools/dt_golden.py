#!/usr/bin/env python3
"""dt_golden.py — convert reference-runner results into golden JSON files.

  dt_golden.py <golden.dtres> <corpus_dir> <golden_dir> [corrections.json]

corrections.json (from tools/refmodel.py --emit-corrections, reviewed and
committed as golden/corrections.json) replaces the YMM state of records where
the reference emulator is known to deviate from the architecture; each such
record carries "corrected": <reason> and "reference" (what QEMU produced for
the replaced fields).

Writes golden/<cat>.jsonl (one record per test, same order as the corpus)
and golden/manifest.json (producer, counts, exception histogram).
"""
import collections
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dtlib  # noqa: E402


def main():
    res_path, corpus_dir, out_dir = sys.argv[1:4]
    corrections = json.load(open(sys.argv[4])) if len(sys.argv) > 4 else {}
    applied = 0
    producer, results = dtlib.read_results(res_path)
    byid = {r["id"]: r for r in results}
    os.makedirs(out_dir, exist_ok=True)
    man = json.load(open(os.path.join(corpus_dir, "manifest.json")))
    hist = collections.Counter()
    total = 0
    for cat in man["categories"]:
        rows = []
        for t in dtlib.load_jsonl(os.path.join(corpus_dir, cat + ".jsonl")):
            r = byid.get(t["id"])
            if r is None:
                raise SystemExit("no result for %s" % t["id"])
            g = dtlib.result_to_golden(r)
            if t["id"] in corrections:
                c = corrections[t["id"]]
                ref = {}
                for key, val in c["set"].items():
                    if key == "gpr":
                        ref["gpr"] = {n: g["gpr"][n] for n in val}
                        g["gpr"].update(val)
                    else:
                        ref[key] = g[key]
                        g[key] = val
                g["reference"] = ref          # what the emulator produced
                g["corrected"] = c["reason"]
                applied += 1
            hist[g["exception"]] += 1
            rows.append(g)
        dtlib.write_jsonl(os.path.join(out_dir, cat + ".jsonl"), rows)
        total += len(rows)
    with open(os.path.join(out_dir, "manifest.json"), "w") as f:
        json.dump({"producer": producer, "reference": os.environ.get("DT_REFERENCE", "qemu-x86_64 10.0.13 -cpu max (TCG) on aarch64"),
                   "total": total, "exceptions": dict(hist), "corrected_records": applied}, f, indent=1)
    if applied != len(corrections):
        raise SystemExit("only %d of %d corrections matched corpus ids" % (applied, len(corrections)))
    print("golden: %d records, exceptions %s, %d corrected" % (total, dict(hist), applied))


if __name__ == "__main__":
    main()
