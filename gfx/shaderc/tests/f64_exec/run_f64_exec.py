#!/usr/bin/env python3
"""End-to-end execution test of the float64 lowering.

Assembles tests/spvasm/float64_anyps5_ops.spvasm, converts it with anyps5-shaderc (float64 lowered
to soft-f64 calls, library spliced in, syntax check on), then compiles the emitted .metal as C++
with a minimal MSL host stand-in (f64_exec/include) together with anyps5_ops_driver.cpp, runs it,
and compares every output with host IEEE double. The only edit to the MSL is widening the runtime
array SPIRV-Cross declares as `[1]`, so the host driver may index past element 0.
"""
import argparse, pathlib, re, subprocess, sys

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tool', required=True)
    ap.add_argument('--spirv-as', required=True)
    ap.add_argument('--cxx', required=True)
    ap.add_argument('--tests', required=True, help='gfx/shaderc/tests')
    ap.add_argument('--work', required=True)
    args = ap.parse_args()
    tests = pathlib.Path(args.tests).resolve()
    work = pathlib.Path(args.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    stem = 'float64_anyps5_ops'
    spv = work / f'{stem}.spv'
    subprocess.run([args.spirv_as, '--target-env', 'vulkan1.3', str(tests / 'spvasm' / f'{stem}.spvasm'), '-o', str(spv)], check=True)
    r = subprocess.run([args.tool, '-o', str(work / 'out'), '--clang', args.cxx, str(spv)], capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr)
        return 1
    msl = (work / 'out' / f'{stem}.metal').read_text()
    patched, n = re.subn(r'^(\s+uint2 _m0)\[1\];$', r'\1[16];', msl, flags=re.M)
    if n != 1:
        print('expected exactly one runtime array to widen, found', n)
        return 1
    host = work / f'{stem}.host.cpp'
    host.write_text(patched)
    exe = work / f'{stem}.exec'
    inc = tests / 'f64_exec' / 'include'
    cmd = [args.cxx, '-std=c++17', '-O1', '-ffp-contract=off', '-fno-strict-aliasing', '-Wno-unknown-attributes', '-Wno-unknown-pragmas',
           '-I', str(inc), f'-DGENERATED_MSL="{host}"', str(tests / 'f64_exec' / 'anyps5_ops_driver.cpp'), '-o', str(exe)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(' '.join(cmd))
        print(r.stdout, r.stderr)
        return 1
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    sys.stderr.write(r.stderr)
    return r.returncode

if __name__ == '__main__':
    sys.exit(main())
