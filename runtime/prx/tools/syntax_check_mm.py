#!/usr/bin/env python3
"""aarch64-macos Objective-C++ syntax check of the macOS-only .mm sources (the sandbox has no macOS SDK; see
prx/libSceVideoOut/src/mac/syntax_stubs/README.md). Fails unless every .mm passes with -Werror AND the negative
control is rejected.

zig's `c++ -fsyntax-only` driver runs the clang front end and then tries to rename an object file that was never
written (same issue as gfx/metal/scripts/syntax_check_macos.py), so the cc1 command is taken from `-###` and run
through `zig clang` directly: the exit status is clang's own."""
import os, shlex, subprocess, sys, tempfile

runtime = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
zig = os.path.abspath(os.path.join(runtime, '..', 'tools', 'pydeps', 'ziglang', 'zig'))
stubs = 'prx/libSceVideoOut/src/mac/syntax_stubs'
flags = ['-x', 'objective-c++', '-target', 'aarch64-macos', '-std=c++20', '-fobjc-arc', '-fsyntax-only', '-Wall',
         '-Wextra', '-Werror', '-Wno-unused-parameter', '-I' + runtime, '-I' + os.path.join(runtime, 'prx/common/include'),
         '-I' + os.path.join(runtime, 'platform/include'), '-I' + os.path.join(runtime, '..', 'shared'),
         '-I' + os.path.join(runtime, stubs)]
files = ['prx/libSceVideoOut/src/mac/CocoaDisplayHost.mm']


def check(path):
    scratch = tempfile.mkdtemp(prefix='mm-syntax-')
    probe = subprocess.run([zig, 'c++', *flags, os.path.abspath(path), '-###'], capture_output=True, text=True, cwd=scratch)
    cc1 = [l for l in probe.stderr.splitlines() if '"-cc1"' in l]
    if not cc1:
        return False, 'could not obtain the cc1 command\n' + probe.stderr
    args = shlex.split(cc1[0])
    args[0:1] = [zig, 'clang']
    r = subprocess.run(args, capture_output=True, text=True, cwd=scratch)
    return r.returncode == 0 and 'error' not in r.stderr, r.stderr


failures = 0
control = os.path.join(tempfile.mkdtemp(prefix='mm-control-'), 'control.mm')
open(control, 'w').write('#import <AppKit/AppKit.h>\nvoid probe(NSWindow* w) { [w rtNoSuchSelector]; }\n')
ok, _ = check(control)
if ok:
    failures += 1
    print('FAIL negative control was accepted: the stubs hide undeclared selectors')
else:
    print('negative control rejected as expected')
for f in files:
    ok, err = check(os.path.join(runtime, f))
    print(('PASS ' if ok else 'FAIL ') + f)
    if not ok:
        failures += 1
        print(err)
print('%d file(s), %d failure(s) [aarch64-macos, objective-c++ ARC, -Werror, syntax_stubs]' % (len(files), failures))
sys.exit(1 if failures else 0)
