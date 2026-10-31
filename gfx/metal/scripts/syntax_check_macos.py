#!/usr/bin/env python3
# aarch64-macos -fsyntax-only check of the Metal-touching device layer (gfx/metal/device/*.cpp) and
# the core, with zig's clang against the vendored metal-cpp headers.
#
# The Linux sandbox has no macOS SDK frameworks. zig ships Darwin libc/objc/dispatch headers; the four
# framework headers metal-cpp also includes (CoreFoundation, IOSurface, CoreGraphics geometry and
# colour space) come from gfx/metal/syntax_stubs/, which exist ONLY for this check and are never
# linked or shipped. On the Mac the real SDK is used (CMake APPLE branch) and this script is not
# needed.
#
# zig's `c++ -fsyntax-only` driver runs the clang front end but then tries to rename a non-existent
# object file, so the script asks the driver for the exact cc1 command (-###) and runs that through
# `zig clang` directly: the exit status is then clang's own.
# SPDX-License-Identifier: GPL-2.0-only
import argparse, glob, os, shlex, shutil, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(here)
gfx = os.path.dirname(root)
ap = argparse.ArgumentParser()
ap.add_argument('--zig', required=True)
ap.add_argument('--anyps5', required=True)
ap.add_argument('--runtime', default=os.path.join(os.path.dirname(gfx), 'runtime'), help='native runtime tree: its Vulkan-free prx/libSceAgcDriver/Execution/include/Presentation.hpp is the one gfx compiles against (item GX-VIDEOOUT-FLIP)')
ap.add_argument('--cache', default='', help='zig cache dir (default: zig\'s global cache; a fresh one costs minutes)')
ap.add_argument('--spirv-headers', default='/usr/include/spirv', help='Khronos SPIRV-Headers include/spirv directory (AnyPS5 and core/MetalSpirvTarget.cpp include <spirv/unified1/spirv.hpp>)')
ap.add_argument('--driver', action='store_true', help='GX-CP-DRIVER-WIRE: check the AnyPS5 driver TUs of the Metal driver build (driver/DRIVER_BUILD.md) with its include order, arm64 compat headers and libc++ atomic<shared_ptr> shim; -Werror only on gfx-owned TUs')
ap.add_argument('--driver-sources', default='', help='file listing the driver TUs (one per line); default: every driver TU the CMake build lists')
ap.add_argument('--zlib-include', default='', help='directory with zlib.h (the macOS SDK has it; zig\'s Darwin headers do not): TraceFile.cpp in --driver mode')
ap.add_argument('--jobs', type=int, default=1)
ap.add_argument('files', nargs='*')
a = ap.parse_args()
a.zig = os.path.abspath(a.zig)
a.anyps5 = os.path.abspath(a.anyps5)
presentation = os.path.join(os.path.abspath(a.runtime), 'prx', 'libSceAgcDriver', 'Execution', 'include', 'Presentation.hpp')
if not os.path.exists(presentation):
    print(f'runtime Presentation.hpp not found at {presentation}'); sys.exit(1)
if not os.path.exists(a.zig):
    print(f'zig not found at {a.zig}'); sys.exit(1)
env = dict(os.environ)
if a.cache:
    os.makedirs(a.cache, exist_ok=True)
    env.update(ZIG_GLOBAL_CACHE_DIR=os.path.abspath(a.cache), ZIG_LOCAL_CACHE_DIR=os.path.abspath(a.cache))
# Only the spirv/ directory is exposed (a host /usr/include on the path would leak Linux headers into
# the aarch64-macos check).
spirv_root = tempfile.mkdtemp(prefix='metal-syntax-spirv-')
if os.path.isdir(a.spirv_headers):
    os.symlink(os.path.abspath(a.spirv_headers), os.path.join(spirv_root, 'spirv'))
files = a.files or (sorted(glob.glob(os.path.join(root, 'device', '*.cpp'))) + sorted(glob.glob(os.path.join(root, 'core', '*.cpp')))
                    + sorted(glob.glob(os.path.join(root, 'cp', 'src', '*.cpp')))
                    + sorted(glob.glob(os.path.join(root, 'tests', 'macos_syntax', '*.cpp'))))
flags = ['-target', 'aarch64-macos', '-std=c++20', '-fsyntax-only', '-Wall', '-Wextra', '-Werror',
         '-Wno-unused-command-line-argument',
         '-I', os.path.join(gfx, 'third_party', 'vulkan-headers', 'types-only'), '-I', os.path.join(gfx, 'third_party', 'vulkan-headers', 'include'),
         # GX-CP-PM4: the command processor's Pm4/QueueState headers ahead of AnyPS5's.
         '-I', os.path.join(root, 'cp', 'include'),
         '-I', os.path.join(root, 'device', 'override'), '-I', os.path.join(root, 'runtime_abi'), f'-DANYPS5_RUNTIME_PRESENTATION_HPP="{presentation}"',
         '-I', os.path.join(root, 'core'), '-I', os.path.join(root, 'device'), '-isystem', os.path.join(a.anyps5, 'core'),
         '-isystem', os.path.join(a.anyps5, 'core', 'libs'), '-isystem', os.path.join(a.anyps5, 'core', 'shader', 'recompiler'),
         # AnyPS5's recompiler module include roots (its CMake adds each <module>/include).
         *[x for m in ('IntermediateRepresentation', 'Optimization', 'ControlFlow', 'Translation', 'RdnaDecoder', 'SpirvBackend')
           for x in ('-isystem', os.path.join(a.anyps5, 'core', 'shader', 'recompiler', m, 'include'))],
         '-I', os.path.join(gfx, 'shaderc', 'src'),
         '-isystem', os.path.join(gfx, 'third_party', 'metal-cpp'),
         '-isystem', os.path.join(root, 'syntax_stubs'), '-isystem', spirv_root]
if a.driver:
    # Same order as anyps5_metal_driver_options() in CMakeLists.txt: gfx overrides, then the runtime tree, then AnyPS5.
    trace = tempfile.mkdtemp(prefix='metal-syntax-trace-')
    os.makedirs(os.path.join(trace, 'prx', 'libSceAgcDriver'))
    open(os.path.join(trace, 'prx', 'libSceAgcDriver', 'TraceRevision.hpp'), 'w').write('#pragma once\n#define APS5_TRACE_COMMIT "gfx-metal"\n#define APS5_TRACE_DIRTY -1\n')
    runtime = os.path.abspath(a.runtime)
    flags = (['-target', 'aarch64-macos', '-std=c++20', '-fsyntax-only', '-DAPS5_ENABLE_TIMING_LOG=0',
              '-include', os.path.join(root, 'driver', 'compat', 'atomic_shared_ptr.hpp'),
              '-I', os.path.join(root, 'driver', 'include'), '-I', os.path.join(root, 'driver', 'compat', 'arm64')]
             + [x for x in flags if x not in ('-std=c++20', '-fsyntax-only', '-target', 'aarch64-macos', '-Wall', '-Wextra', '-Werror')]
             + ['-I', runtime, '-I', os.path.join(runtime, 'prx', 'common', 'include'), '-I', trace])
    # zig's Darwin libc headers are on the default path; the SDK's zlib is not.
    zlib = a.zlib_include
    if zlib and os.path.exists(os.path.join(zlib, 'zlib.h')):
        zdir = tempfile.mkdtemp(prefix='metal-syntax-zlib-')
        for h in ('zlib.h', 'zconf.h'): os.symlink(os.path.join(zlib, h), os.path.join(zdir, h))
        flags += ['-isystem', zdir]
    if not a.files:
        listed = open(a.driver_sources).read().split() if a.driver_sources else None
        if listed is None:
            d = os.path.join(a.anyps5, 'core', 'libs', 'prx', 'libSceAgcDriver')
            listed = [f for f in sorted(glob.glob(os.path.join(d, 'Execution', 'src', 'Driver', '**', '*.cpp'), recursive=True))
                      if not f.endswith(('Queues/Submission.cpp', 'Packets/PacketExecution.cpp', 'Synchronization/DeferredLabels.cpp'))]
            listed += sorted(glob.glob(os.path.join(root, 'driver', 'src', '**', '*.cpp'), recursive=True))
            listed += [os.path.join(d, 'Execution', 'src', f + '.cpp') for f in 'AspectFit ComputePipelineCapture DisplayBuffer DisplayFormat PerformanceTrace ShaderDeviceProfile ShaderMemory SubgroupClock SubmissionCapture ThreadPriority TraceFile WorkerSampler'.split()]
            listed += [os.path.join(d, 'Graphics', 'src', f + '.cpp') for f in 'BdaResources ColorTargetLayout ColorTargetTransfer GuestSamplerResource GuestTextureResource ParallelCompare PassHazards ShaderAddressResources ShaderInputState ShaderValidation State TextureCache TextureTiling'.split()]
        files = listed

def owned(f):
    return os.path.abspath(f).startswith(root + os.sep)

def check(f):
    scratch = tempfile.mkdtemp(prefix='metal-syntax-')
    extra = (['-Wall', '-Wextra', '-Werror'] if owned(f) else ['-w']) if a.driver else []
    probe = subprocess.run([a.zig, 'c++', *flags, *extra, os.path.abspath(f), '-###'], capture_output=True, text=True, env=env, cwd=scratch)
    shutil.rmtree(scratch, ignore_errors=True)
    cc1 = [l for l in probe.stderr.splitlines() if '"-cc1"' in l]
    if not cc1:
        return False, 'could not obtain the cc1 command\n' + probe.stderr
    args = shlex.split(cc1[0])
    args[0:1] = [a.zig, 'clang']
    r = subprocess.run(args, capture_output=True, text=True, env=env)
    return r.returncode == 0 and 'error:' not in r.stderr, r.stderr

failures = 0
# Negative control: a call to a metal-cpp method that does not exist must be rejected, proving the
# check really parses metal-cpp (and is not passing everything).
control = os.path.join(tempfile.mkdtemp(prefix='metal-syntax-control-'), 'control.cpp')
open(control, 'w').write('#include <Metal/Metal.hpp>\nvoid f(MTL::Device* d) { d->newBufferThatDoesNotExist(1); }\n')
ok, _ = check(control)
if ok:
    failures += 1; print('FAIL negative control was accepted: the syntax check is not live')
else:
    print('negative control rejected as expected')
import concurrent.futures
with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
    results = list(pool.map(check, files))
for f, (ok, stderr) in zip(files, results):
    rel = os.path.relpath(f, gfx) if owned(f) else os.path.relpath(f, a.anyps5)
    if ok:
        print(f'PASS {rel}')
    else:
        failures += 1
        print(f'FAIL {rel}\n{stderr}')
print(f'{len(files)} file(s), {failures} failure(s) [aarch64-macos, -fsyntax-only, metal-cpp + syntax_stubs]')
sys.exit(1 if failures else 0)
