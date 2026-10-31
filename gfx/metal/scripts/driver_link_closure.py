#!/usr/bin/env python3
# Link closure of the AnyPS5 driver on the gfx command processor (item GX-CP-DRIVER-WIRE, driver/DRIVER_BUILD.md).
#
# Collects the C++ symbols the driver objects + command processor + core reference but do not define, removes the
# ones the Mac build provides elsewhere (VulkanDevice members defined by device/*.cpp = MetalDevice), classifies the
# rest by owner, and compares the set with driver/LINK_CLOSURE.txt. Any difference fails: a new unresolved symbol is a
# regression; a listed symbol that is now resolved means the list (and tracker) must be updated. Standard-library, libc
# and compiler-runtime symbols are not driver closure and are ignored; runtime-provided entry points are listed under
# their own owner so the runtime link can be checked against them.
#   driver_link_closure.py --expected LINK_CLOSURE.txt --device-sources metal/device obj... lib.a ... [--write]
# SPDX-License-Identifier: GPL-2.0-only
import argparse, collections, glob, os, re, subprocess, sys

ap = argparse.ArgumentParser()
ap.add_argument('--expected', required=True)
ap.add_argument('--device-sources', required=True, help='gfx/metal/device: VulkanDevice members defined there are provided on the Mac')
ap.add_argument('--nm', default='nm')
ap.add_argument('--write', action='store_true', help='rewrite the expected file from this build')
ap.add_argument('inputs', nargs='+')
a = ap.parse_args()

def symbols(flag):
    out = subprocess.run([a.nm, flag, *a.inputs], capture_output=True, text=True, check=True).stdout
    names = set()
    for line in out.splitlines():
        parts = line.split()
        if flag == '--undefined-only' and len(parts) == 2 and parts[0] in ('U', 'w', 'v'): names.add(parts[1])
        # Apple LLVM nm prints one bare name for --undefined-only (and an archive
        # member header ending in ':') unless --format=posix is requested.  Keep
        # the script portable so the Mac closure CTest exercises the real archives.
        elif flag == '--undefined-only' and len(parts) == 1 and not parts[0].endswith(':'): names.add(parts[0])
        elif flag == '--defined-only' and len(parts) == 3 and parts[1] not in ('U',): names.add(parts[2])
    return names

missing = sorted(symbols('--undefined-only') - symbols('--defined-only'))
demangled = subprocess.run(['c++filt'], input='\n'.join(missing), capture_output=True, text=True, check=True).stdout.splitlines()

provided = set()
for f in glob.glob(os.path.join(a.device_sources, '*.cpp')):
    provided |= set(re.findall(r'VulkanDevice::(~?\w+)\s*\(', open(f).read()))

# Owners: (regex on the demangled name, owner tag). First match wins. Tags name the tracker row that closes them.
OWNERS = [
    (r'^AgcDriver::Graphics::Recorder::', 'GX-DRIVER-RECORDER (Metal Recorder statics over MetalRuntime/LabelTable)'),
    (r'^AgcDriver::Graphics::(StorageTexture|Texture|Buffer|GuestBufferMemory|ShaderResources|MultisampleTarget|DepthSurface)::', 'GX-DRIVER-GRAPHICS (Graphics-layer class statics the driver calls)'),
    (r'^AgcDriver::Graphics::', 'GX-DRIVER-GRAPHICS (free functions in AnyPS5 Vulkan-mixed Graphics files)'),
    (r'^AgcDriver::GuestMemory::', 'GX-DRIVER-GUESTMEMORY (AnyPS5 Execution/src/GuestMemory.cpp on the runtime libc, arm64)'),
    (r'^(typeinfo for |vtable for )?ShaderRecompiler::', 'GX-DRIVER-RECOMPILER (AnyPS5 core/shader/recompiler built for the driver)'),
    (r'^AgcDriver::VulkanDevice::', 'MetalDevice member missing (device/MetalDevice.cpp)'),
    (r'^(_?(AgcDriverDeliverEopInterrupt|\w+_nid_postfix|(GuestArena|GuestAllocations|GuestWriteWatch|Libc)\w+_nid_no_patch|rt::platform::))', 'runtime (provided by the linked runtime libraries)'),
]
IGNORE = re.compile(r'^(std::|__gnu|__cxx|__cxa|__asan|__ubsan|__sanitizer|__aarch64_|__tls|_Unwind|vtable for (std|__cxxabiv1)|typeinfo for (std|__cxxabiv1)|VTT for std|operator (new|delete)|guard variable for std|__dso_handle|__once_proxy|__libc|__isoc|__errno|__stack_chk|_GLOBAL_OFFSET_TABLE_)')

closure = collections.defaultdict(list)
for raw, name in zip(missing, demangled):
    # c++filt prefixes templated libc++ functions such as `void std::__1::__sort`
    # with the return type, so the anchored std:: IGNORE regex below misses them.
    if ' std::' in name:
        continue
    if IGNORE.match(name): continue
    if '::' not in name and '(' not in name and not name.endswith(('_nid_postfix', '_nid_no_patch')) and not name.startswith('AgcDriver'):
        continue  # plain C library / POSIX symbol
    m = re.match(r'^AgcDriver::VulkanDevice::(~?\w+)', name)
    if m and m.group(1) in provided: continue
    owner = next((tag for rx, tag in OWNERS if re.match(rx, name)), 'unclassified')
    closure[owner].append(name)

lines = []
for owner in sorted(closure):
    lines.append(f'## {owner}: {len(closure[owner])}')
    lines += sorted(set(closure[owner]))
text = '\n'.join(lines) + '\n'
header = ('# Open link closure of the AnyPS5 driver on the gfx command processor + MetalDevice (item GX-CP-DRIVER-WIRE).\n'
          '# Generated by scripts/driver_link_closure.py --write; the metal_driver_link_closure test fails on any change.\n'
          '# Every group is a tracker row; an empty file means the driver links (with the runtime libraries).\n')
if a.write:
    open(a.expected, 'w').write(header + text)
    print(f'wrote {a.expected}: {sum(len(v) for v in closure.values())} symbols in {len(closure)} groups')
    sys.exit(0)
expected = [l for l in open(a.expected).read().splitlines() if l and not l.startswith('#')]
got = [l for l in text.splitlines() if l]
exp_syms = {l for l in expected if not l.startswith('## ')}
got_syms = {l for l in got if not l.startswith('## ')}
for owner in sorted(closure): print(f'{owner}: {len(set(closure[owner]))}')
new, gone = sorted(got_syms - exp_syms), sorted(exp_syms - got_syms)
for s in new: print('NEW unresolved:', s)
for s in gone: print('RESOLVED (update LINK_CLOSURE.txt and tracker):', s)
print(f'{len(got_syms)} open symbols; {len(new)} new, {len(gone)} resolved')
sys.exit(1 if new or gone else 0)
