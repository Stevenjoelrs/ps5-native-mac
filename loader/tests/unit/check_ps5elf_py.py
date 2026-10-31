#!/usr/bin/env python3
"""Cross-check the C++ reader (ldr-import-report --dump-json) against mac/ps5elf.py, the parser that produced
mac/imports.json from the real game files, on fixtures that mimic the game's layout.
usage: check_ps5elf_py.py <ldr-import-report> <mac> <file>...
A SELF input is unwrapped with mac/unself.py first (ps5elf.py takes plain ELFs only); the C++ reader is given the
SELF itself and must report the same structure."""
import json, os, subprocess, sys, tempfile
tool, macdir, files = sys.argv[1], sys.argv[2], sys.argv[3:]
sys.path.insert(0, macdir)
import ps5elf, unself  # noqa: E402

KEYS = ['e_type', 'entry', 'module_info', 'needed_modules', 'import_libraries', 'export_libraries', 'needed_so',
        'relocations', 'symbols', 'imports', 'export_counts']
fail = 0
for f in files:
    plain = f
    with open(f, 'rb') as fh:
        selfish = fh.read(4) == b'\x4f\x15\x3d\x1d'
    tmp = None
    if selfish:
        tmp = tempfile.NamedTemporaryFile(delete=False, suffix='.elf'); tmp.close()
        unself.unself(f, tmp.name)
        plain = tmp.name
    py = ps5elf.parse(plain)
    if tmp: os.unlink(tmp.name)
    cpp = json.loads(subprocess.run([tool, f, '--dump-json'], check=True, capture_output=True, text=True).stdout)
    py['entry'] = py['entry']
    py['imports'] = {k: sorted([dict(nid=x['nid'], module=x['module'], type=x['type']) for x in v], key=lambda x: (x['nid'], x['module']))
                     for k, v in py['imports'].items()}
    cpp['imports'] = {k: sorted(v, key=lambda x: (x['nid'], x['module'])) for k, v in cpp['imports'].items()}
    bad = [k for k in KEYS if py[k] != cpp[k]]
    if selfish != cpp['self']: bad.append('self')
    if bad:
        fail += 1
        for k in bad: print('FAIL %s: %s differs\n  ps5elf.py: %s\n  C++:       %s' % (os.path.basename(f), k, py.get(k), cpp.get(k)))
    else:
        print('PASS %s (%d imports in %d libraries, %d relocations, layout %s%s)' % (
            os.path.basename(f), sum(len(v) for v in cpp['imports'].values()), len(cpp['imports']), cpp['relocations'],
            'ps5' if cpp['ps5_layout'] else 'ps4', ', fSELF' if selfish else ''))
sys.exit(1 if fail else 0)
