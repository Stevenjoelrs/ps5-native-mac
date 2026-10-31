#!/usr/bin/env python3
"""Generate build/prx/build.ninja for the ported prx libraries (incremental, parallel, depfile-aware).

Configurations:
  asan   g++ -O1 ASan+UBSan, Linux platform layer      -> build/prx/asan/prx_tests     (run in sandbox)
  tsan   g++ -O1 TSan, Linux platform layer            -> build/prx/tsan/prx_tests     (run in sandbox)
  clang  zig clang -O2 -mcpu=generic, Linux platform    -> build/prx/clang/prx_tests    (run in sandbox)
  macos  zig clang -target aarch64-macos -Werror        -> build/prx/macos/prx_tests    (Mach-O, not run)
Source lists come from prx/tools/sources.sh.
"""
import os, re, shlex, subprocess, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
os.chdir(ROOT)
env = subprocess.run(['sh', '-c', '. prx/tools/sources.sh; set'], capture_output=True, text=True).stdout
def var(name):
    m = re.search(r"^%s='?([^'\n]*)'?$" % name, env, re.M)
    return m.group(1).split() if m else []

srcs = []
for name in sorted(set(re.findall(r'^(PRX_[A-Z0-9_]+)=', env, re.M))):
    if not name.startswith('PRX_TESTS'):
        srcs += var(name)
tests = [t for name in sorted(set(re.findall(r'^(PRX_TESTS[A-Z0-9_]*)=', env, re.M))) for t in var(name)]
plat_common = ['platform/common/status.cpp', 'platform/common/locks.cpp', 'platform/common/shared_memory.cpp', 'platform/common/audio_stream.cpp', 'platform/common/media_common.cpp']
plat = {
    'linux': ['platform/linux/%s_linux.cpp' % n for n in ('memory', 'sync', 'thread', 'time', 'audio', 'media')],
    'macos': ['platform/macos/%s_macos.cpp' % n for n in ('memory', 'sync', 'thread', 'time', 'audio', 'media')],
}
_pydep_candidates = [
    os.environ.get('SHTSM_PYDEPS', ''),
    # Monorepo-local dependencies, when the checkout carries them.
    os.path.join(os.path.dirname(ROOT), 'tools', 'pydeps'),
    # The Mac worktree keeps shared tool dependencies beside the checkout.
    os.path.join(os.path.dirname(os.path.dirname(ROOT)), 'tools', 'pydeps'),
]
pydeps = next((p for p in _pydep_candidates if p and os.path.isdir(os.path.join(p, 'ziglang'))), '')
zig = 'env PYTHONPATH=%s python3 -m ziglang c++' % pydeps
inc = '-I. -Iprx/common/include -Iplatform/include -Ibridge/include -I../shared -I../loader/include -Itests'
warn = '-Wall -Wextra -Werror -Wno-unused-parameter'
# Per-source extra flags. Test sources that compile AnyPS5's reference PM4 decoder (libSceAgcDriver
# Execution/src/Pm4.cpp, not ported yet) find the reference headers after the runtime's own (-idirafter): a
# header the runtime ports (GuestMemory.hpp, General.hpp, PreciseWait.hpp) still resolves to the port.
extra = {s: '-idirafter anyps5-ref/core/libs' for s in ('prx/tests/anyps5_pm4_ref.cpp', 'prx/tests/test_agc_packets.cpp')}
# Keys may also be (source, host): flags for one host only. The Linux media backend (platform/linux/
# media_linux.cpp) compiles against the FFmpeg 7.1 headers in third_party/ffmpeg (it dlopens the system's
# libavcodec/libswscale at run time, so nothing is linked); macOS uses AudioToolbox/VideoToolbox instead.
extra[('platform/linux/media_linux.cpp', 'linux')] = '-isystem third_party/ffmpeg/include'
cfgs = {
    'asan': ('g++', '-std=c++20 -O1 -g -fsigned-char -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer',
             '-fsanitize=address,undefined -lpthread', 'linux'),
    'tsan': ('g++', '-std=c++20 -O1 -g -fsigned-char -fsanitize=thread -fno-omit-frame-pointer',
             '-fsanitize=thread -lpthread', 'linux'),
    'clang': (zig, '-std=c++20 -O2 -g -mcpu=generic -fsigned-char -Wno-unused-command-line-argument',
              '-lpthread', 'linux'),
    # The bundled zig libc++ currently lacks C++20 std::atomic_ref.  On the
    # Mac, use AppleClang for the native arm64 validation binary; keep zig as
    # the cross-compiler on non-Darwin hosts and allow an explicit override.
    'macos': (
        os.environ.get('SHTSM_MACOS_CXX') or ('clang++' if sys.platform == 'darwin' else zig),
        '-arch arm64 -std=c++20 -O2 -Wno-unused-command-line-argument'
        if sys.platform == 'darwin' else
        '-target aarch64-macos -mcpu=apple_m1 -std=c++20 -O2 -Wno-unused-command-line-argument',
        '-arch arm64' if sys.platform == 'darwin' else '-target aarch64-macos',
        'macos'),
}
out = ['ninja_required_version = 1.10', 'builddir = build/prx', '']
macos_runtime_objects = []
for c, (cxx, flags, ldflags, host) in cfgs.items():
    out += ['rule cxx_%s' % c, '  command = %s %s %s %s -MMD -MF $out.d -c $in -o $out' % (cxx, flags, warn, inc),
            '  depfile = $out.d', '  deps = gcc', '  description = %s $in' % c,
            'rule cxx_%s_extra' % c, '  command = %s %s %s %s $extra -MMD -MF $out.d -c $in -o $out' % (cxx, flags, warn, inc),
            '  depfile = $out.d', '  deps = gcc', '  description = %s $in' % c,
            # Third-party C sources (third_party/*): C11, warnings off (not our code, never -Werror).
            'rule cc_%s' % c, '  command = %s %s -w %s -MMD -MF $out.d -c $in -o $out' % (
                # clang++ ends in the substring g++; replace it first so the
                # native Mac C compiler is clang rather than the bogus clangcc.
                cxx.replace('clang++', 'clang').replace('g++', 'gcc').replace('ziglang c++', 'ziglang cc'),
                flags.replace('-std=c++20', '-std=c11'), inc),
            '  depfile = $out.d', '  deps = gcc', '  description = %s $in' % c,
            'rule link_%s' % c, '  command = %s $in -o $out %s' % (cxx, ldflags), '  description = link %s' % c, '']
    objs = []
    runtime_sources = srcs + plat_common + plat[host]
    if host == 'macos':
        runtime_sources = [s for s in runtime_sources if s not in {
            'prx/libkernel/System/src/Rtld.cpp',
            'prx/libkernel/System/src/Exception.cpp',
        }]
    for s in runtime_sources + tests:
        o = 'build/prx/%s/obj/%s.o' % (c, os.path.splitext(s.replace('/', '_'))[0])
        flags_extra = extra.get((s, host), extra.get(s))
        if s.endswith('.c'):
            out.append('build %s: cc_%s %s' % (o, c, s))
        elif flags_extra:
            out.append('build %s: cxx_%s_extra %s' % (o, c, s))
            out.append('  extra = %s' % flags_extra)
        else:
            out.append('build %s: cxx_%s %s' % (o, c, s))
        objs.append(o)
        if c == 'macos' and s in runtime_sources:
            macos_runtime_objects.append(o)
    out.append('build build/prx/%s/prx_tests: link_%s %s' % (c, c, ' '.join(objs)))
    out.append('build %s: phony build/prx/%s/prx_tests' % (c, c))
    out.append('')
out += [
    'rule ar_macos',
    '  command = libtool -static -o $out $in',
    '  description = archive macOS runtime $out',
    'build build/prx/macos/libruntime_prx.a: ar_macos %s' % ' '.join(macos_runtime_objects),
    'build macoslib: phony build/prx/macos/libruntime_prx.a',
    '',
]
out.append("default asan macos")
os.makedirs('build/prx', exist_ok=True)
open('build/prx/build.ninja', 'w').write('\n'.join(out) + '\n')
print('wrote build/prx/build.ninja: %d sources, %d tests' % (len(srcs), len(tests)))
