#!/usr/bin/env python3
"""check_litmus.py — verify a dt_litmus histogram against the TSO-allowed sets.

  check_litmus.py <results.json> [litmus_expect.json]

FAIL if any observed outcome is outside the allowed set (an ordering
violation), or if a backend error occurred. Observing a relaxed outcome
(e.g. SB 0,0) is legal and reported as information; NOT observing one is
also legal (timing-dependent).
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    res = json.load(open(sys.argv[1]))
    exp = json.load(open(sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, "litmus_expect.json")))
    bad = 0
    print("backend %s, %d iterations per test" % (res["backend"], res["iterations"]))
    for name, r in res["results"].items():
        allowed = {tuple(a) for a in exp[name]["allowed"]}
        relaxed = {tuple(a) for a in exp[name]["relaxed_tso_outcomes"]}
        obs = {tuple(int(x) for x in k.split(",")): v for k, v in r["outcomes"].items()}
        viol = {k: v for k, v in obs.items() if k not in allowed}
        seen_relaxed = [k for k in obs if k in relaxed]
        status = "OK"
        if viol or r["backend_error"]:
            status = "FAIL"
            bad += 1
        print("%-14s %-4s observed %d/%d allowed outcomes%s%s" % (
            name, status, len(set(obs) & allowed), len(allowed),
            ("; relaxed seen: %s" % seen_relaxed) if seen_relaxed else "",
            ("; VIOLATIONS: %s" % viol) if viol else ""))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
