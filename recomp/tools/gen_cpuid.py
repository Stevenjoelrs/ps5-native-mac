#!/usr/bin/env python3
"""gen_cpuid.py <instlatx64 dump> > runtime/recomp_cpuid.inc
Extracts logical CPU #0 of an InstLatx64 CPUID dump (docs/cpuid_4700s_cpu0.txt keeps the PS5/4700S one)
into the C table used by recomp_cpuid() (item RC-SYS)."""
import re, sys
lines = open(sys.argv[1]).read().split('\n')
rows = []
for l in lines:
    if l.startswith('------[') and rows: break
    m = re.match(r'CPUID ([0-9A-F]{8}): ([0-9A-F]{8})-([0-9A-F]{8})-([0-9A-F]{8})-([0-9A-F]{8})(?: \[SL ([0-9A-F]{2})\])?', l)
    if m:
        regs = [int(m.group(i), 16) for i in range(2, 6)]
        if any(regs):
            rows.append((int(m.group(1), 16), int(m.group(6), 16) if m.group(6) else -1, regs))
print('static const struct { uint32_t leaf; int32_t sub; uint32_t r[4]; } RECOMP_CPUID_TABLE[] = {')
for leaf, sub, r in rows:
    print('    {0x%08Xu, %d, {0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu}},' % (leaf, sub, *r))
print('};')
