#!/usr/bin/env python3
# Sandbox syntax check of the internal MSL kernels (kernels/*.metal) with gfx/shaderc's clang-based
# MSL pre-check (anyps5-shaderc --check-msl). The kernels include ../core/*.h, so kernels/ and
# core/*.h are staged into a work directory with the same relative layout (the checker writes
# its .syntax-check.cpp next to the input). A negative control (one deliberate type error per kernel
# file) must be rejected, proving the check is live. Not a substitute for `xcrun metal` on the Mac
# (item GFX-MAC-XCRUN / GX-KERNELS-XCRUN).
# SPDX-License-Identifier: GPL-2.0-only
import argparse, os, shutil, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(here)
ap = argparse.ArgumentParser()
ap.add_argument('--shaderc', required=True)
ap.add_argument('--work', required=True)
a = ap.parse_args()
if not os.path.exists(a.shaderc):
    print(f'anyps5-shaderc not built at {a.shaderc}; build gfx/shaderc first'); sys.exit(1)
shutil.rmtree(a.work, ignore_errors=True)
os.makedirs(os.path.join(a.work, 'kernels')); os.makedirs(os.path.join(a.work, 'core'))
# Headers shared between the kernels and the C++ core (DetileMath.h, ScanoutMath.h).
for h in sorted(f for f in os.listdir(os.path.join(root, 'core')) if f.endswith('.h')):
    shutil.copy(os.path.join(root, 'core', h), os.path.join(a.work, 'core'))
kernels = sorted(f for f in os.listdir(os.path.join(root, 'kernels')) if f.endswith('.metal'))
failures = 0
import re
for k in kernels:
    src = open(os.path.join(root, 'kernels', k)).read()
    # Review G-0: positions must be invariant (the metallib is built with -fpreserve-invariance).
    for m in re.finditer(r'\[\[\s*position\b([^\]]*)\]\]', src):
        if 'invariant' not in m.group(1):
            failures += 1; print(f'{k}: vertex position without invariant: {m.group(0)}')
for k in kernels:
    dst = os.path.join(a.work, 'kernels', k)
    shutil.copy(os.path.join(root, 'kernels', k), dst)
    r = subprocess.run([a.shaderc, '--check-msl', '-o', os.path.join(a.work, 'out'), dst], capture_output=True, text=True)
    print(r.stdout.strip())
    if r.returncode != 0:
        failures += 1; print(r.stderr)
    bad = os.path.join(a.work, 'kernels', 'negative_' + k)
    src = open(dst).read()
    open(bad, 'w').write(src + '\nkernel void anyps5_negative_control(device uint* p [[buffer(0)]]) { p[0] = undeclared_identifier_xyz; }\n')
    r = subprocess.run([a.shaderc, '--check-msl', '--expect-fail', 'syntax', '-o', os.path.join(a.work, 'out'), bad], capture_output=True, text=True)
    if r.returncode != 0:
        failures += 1; print('negative control was NOT rejected:', r.stdout, r.stderr)
    else:
        print(f'negative control for {k} rejected as expected')
print(f'{len(kernels)} kernel file(s), {failures} failure(s)')
sys.exit(1 if failures or not kernels else 0)
