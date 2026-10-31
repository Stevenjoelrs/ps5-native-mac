#!/usr/bin/env python3
"""Compare oracle vs native output of harness_simd. Lines whose description starts with GOLDEN
are checked against the hand-computed value in the description instead of the oracle (QEMU's
two-NaN choice deviates from the SDM); a QEMU deviation on those lines is reported, not failed.
Exit 0 iff every non-golden line matches the oracle and every golden line matches its value."""
import re, sys

orc = open(sys.argv[1]).read().splitlines()
nat = open(sys.argv[2]).read().splitlines()
if len(orc) != len(nat):
    print(f"FAIL line count oracle={len(orc)} native={len(nat)}")
    sys.exit(1)
import struct


def fields(line):
    return dict(re.findall(r" (y\d+|r\d+|m\d+|mx|f:)=?(\S+)", line.split("#")[0]))


def lane_ok(o, n, rsqrt=False):
    """RCP/RSQRT lane: x86 allows |rel err| <= 1.5*2^-12 and flushes tiny results to 0 (SDM)."""
    if o == n:
        return True
    big = 0x5f000000 if rsqrt else 0x7e000000   # rcp/rsqrt of the smallest denormal ... MIN
    if (n & 0x7fffffff) == 0x7f800000 and big <= (o & 0x7fffffff) < 0x7f800000 and (o >> 31) == (n >> 31):
        return True  # denormal input: x86 treats it as 0 and returns inf; QEMU divides exactly
    if rsqrt and o == 0xffc00000 and n == 0xff800000:
        return True  # rsqrt(negative denormal): x86 treats it as -0 -> -inf; QEMU returns the default NaN
    if (o & 0x7fffffff) == 0x7f7fffff and (n & 0x7fffffff) == 0x7f800000 and (o >> 31) == (n >> 31):
        return True  # denormal input: x86 returns inf (input treated as 0); QEMU divides and rounds to MAX in RD/RZ
    fo, fn = struct.unpack("<f", struct.pack("<I", o))[0], struct.unpack("<f", struct.pack("<I", n))[0]
    if fo != fo or fn != fn or abs(fo) == float("inf") or abs(fn) == float("inf"):
        return False
    if (o & 0x7f800000) == 0 and (n & 0x7fffffff) == 0 and (o >> 31) == (n >> 31):
        return True  # oracle (QEMU, exact division) kept a denormal; x86 flushes tiny results
    return fo != 0 and abs(fn - fo) / abs(fo) <= 1.5 * 2 ** -12


def approx_ok(o, n):
    rs = "rsqrt" in n.split("#")[1]
    fo, fn = fields(o), fields(n)
    if set(fo) != set(fn):
        return False
    for k in fo:
        if fo[k] == fn[k]:
            continue
        if not k.startswith("y"):
            return False
        a, b = fo[k], fn[k]
        for i in range(0, 64, 8):
            if not lane_ok(int(a[i:i + 8], 16), int(b[i:i + 8], 16), rs):
                return False
    return True


def f16_ftz_ok(o, n):
    """VCVTPS2PH ignores MXCSR.FTZ (SDM: tiny results become half denormals); QEMU flushes them.
    Accept exactly that difference: oracle ±0 half where native is a same-sign half denormal."""
    fo, fn = fields(o), fields(n)
    if set(fo) - set(fn) - {"m0"} or not (int(fo.get("mx", "0"), 16) & 0x8000):
        pass
    if not (int(fn.get("mx", "0"), 16) & 0x8000):
        return False
    keys = set(fo) | set(fn)
    for k in keys:
        a, b = fo.get(k), fn.get(k)
        if a == b:
            continue
        if a is None or b is None or not (k.startswith("y") or k.startswith("m")):
            return False
        for i in range(0, len(a), 4):
            ha, hb = int(a[i:i + 4], 16), int(b[i:i + 4], 16)
            if ha == hb:
                continue
            if (ha & 0x7fff) == 0 and (hb & 0x7c00) == 0 and (hb & 0x3ff) and (ha >> 15) == (hb >> 15):
                continue
            return False
    return True


bad = gold = qdev = approx = qf16 = 0
for o, n in zip(orc, nat):
    if "# golden: GOLDEN" in n:
        gold += 1
        m = re.search(r"-> (0x[0-9a-f]+)", n)
        want = int(m.group(1), 16)
        def r0(line):
            mm = re.search(r" r0=([0-9a-f]+)", line)
            return int(mm.group(1), 16) if mm else None
        if r0(n) != want:
            bad += 1
            print(f"GOLDEN FAIL native r0={r0(n)!s} want {want:#x}: {n[-90:]}")
        if r0(o) != want:
            qdev += 1
            print(f"note: QEMU deviates from the SDM: got {r0(o)!s:>}: {o.split('#')[1].strip()}")
        continue
    if "cvtps2ph" in n and o != n and f16_ftz_ok(o, n):
        qf16 += 1
        continue
    if "APPROX " in n and o != n and approx_ok(o, n):
        approx += 1
        continue
    if o != n:
        bad += 1
        if bad <= 40:
            print("DIFF oracle:", o)
            print("     native:", n)
print(f"{len(orc)} lines, {approx} approx-matched (rcp/rsqrt tolerance), {qf16} vcvtps2ph-under-FTZ QEMU deviations accepted, {gold} golden, {bad} mismatches, {qdev} golden lines where QEMU deviates")
sys.exit(1 if bad else 0)
