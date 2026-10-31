#!/usr/bin/env python3
# write_variant_manifest.py: the AOT shader manifest (variants.json) for the Metal runtime (item SH-CACHE).
#
#   write_variant_manifest.py --set MSL_DIR LIBRARY [REPORT.tsv] [--set ...] -o variants.json
#
# One --set per metallib, in library-index order: the offline harvest (game.metallib) and the modules the
# runtime dumped on a VariantMissing ($TMPDIR/anyps5-missing-<key>.spv, converted the same way).
#
# Inputs are what the offline harvest leaves (gfx/tools/agcharvest/README.md): per shader, anyps5-shaderc's
# reflection X.json (abi_version, msl_entry, argument buffers, ...; its "source" names the SPIR-V the
# Metal SpirvTarget produced) beside X.metal. One manifest entry per shader that converted (ok) and, when
# REPORT (build_metallib.sh's report.tsv) is given, also compiled into the metallib:
#
#   {"abi_version": 1, "libraries": [LIBRARY],
#    "variants": [{"key": "<16 hex>", "library": 0, "reflection": <X.json>} ...]}
#
# key = SpirvVariantKey (gfx/metal/core/VariantManifest.cpp, gfx/VARIANT_KEYS.md section 1): FNV-1a-64 over
# the SPIR-V words, each fed as 4 bytes little-endian, bit 63 cleared. Two shaders with identical SPIR-V
# share one key (the first set, then first by name, is kept: same module, same MSL). LIBRARY is relative to the manifest's
# directory (MetalRuntime loads DirectoryOf(manifest)/LIBRARY). Writes nothing from the game itself: keys and
# reflection only. Game-derived outputs stay on the Mac, outside git (the no-decryption rule).
# SPDX-License-Identifier: GPL-2.0-only
import argparse, json, os, struct, sys

ABI_VERSION = 1  # gfx/shaderc/src/MslAbi.hpp AbiVersion


def spirv_key(path):
    data = open(path, 'rb').read()
    if len(data) < 20 or len(data) % 4:
        raise ValueError(f'{path}: not a SPIR-V module ({len(data)} bytes)')
    magic = struct.unpack_from('<I', data, 0)[0]
    if magic == 0x03022307:  # big-endian file: the words are what the key hashes, so feed them little-endian
        data = b''.join(struct.pack('<I', w) for w in struct.unpack(f'>{len(data) // 4}I', data))
    elif magic != 0x07230203:
        raise ValueError(f'{path}: bad SPIR-V magic {magic:#x}')
    h = 0xcbf29ce484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001b3) & 0xffffffffffffffff
    return h & ~(1 << 63)


def compiled_set(report):
    # build_metallib.sh report.tsv: status, errors, warnings, input (relative to the input dir), first diagnostic
    ok = set()
    for line in open(report):
        f = line.rstrip('\n').split('\t')
        if len(f) >= 4 and f[0] in ('ok', 'OK', 'pass', 'PASS', 'compiled'):
            ok.add(os.path.normpath(f[3]))
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--set', nargs='+', action='append', required=True, metavar=('MSL_DIR', 'LIBRARY'))
    ap.add_argument('-o', '--output', required=True)
    a = ap.parse_args()
    variants, seen, libraries = [], {}, []
    skipped = {'not_ok': 0, 'no_metal': 0, 'not_compiled': 0, 'duplicate': 0}
    for st in a.set:
        if len(st) not in (2, 3):
            sys.exit('--set takes MSL_DIR LIBRARY [REPORT]')
        libraries.append(st[1])
        add_set(st[0], len(libraries) - 1, compiled_set(st[2]) if len(st) == 3 else None, variants, seen, skipped)
    variants.sort(key=lambda v: v['key'])
    with open(a.output, 'w') as out:
        json.dump({'abi_version': ABI_VERSION, 'libraries': libraries, 'variants': variants}, out, separators=(',', ':'))
    print(f'{len(variants)} variants in {len(libraries)} libraries -> {a.output}; skipped {skipped}')


def add_set(msl, library, built, variants, seen, skipped):
    for root, _, files in os.walk(msl):
        for name in sorted(files):
            if not name.endswith('.json'):
                continue
            refl = json.load(open(os.path.join(root, name)))
            metal = os.path.join(root, name[:-5] + '.metal')
            if not refl.get('ok'):
                skipped['not_ok'] += 1; continue
            if not os.path.exists(metal):
                skipped['no_metal'] += 1; continue
            rel = os.path.normpath(os.path.relpath(metal, msl))
            if built is not None and rel not in built:
                skipped['not_compiled'] += 1; continue
            if refl.get('abi_version') != ABI_VERSION:
                sys.exit(f'{name}: reflection abi_version {refl.get("abi_version")} != {ABI_VERSION}')
            src = refl['source']  # as shaderc was given it: absolute, or relative to where it ran
            if not os.path.isabs(src) and not os.path.exists(src):
                src = os.path.join(os.path.dirname(os.path.abspath(msl)), src)
            key = spirv_key(src)
            if key in seen:
                skipped['duplicate'] += 1; continue
            seen[key] = name
            variants.append({'key': f'{key:016x}', 'library': library, 'reflection': refl})


if __name__ == '__main__':
    main()
