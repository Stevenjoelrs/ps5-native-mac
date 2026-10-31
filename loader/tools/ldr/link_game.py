#!/usr/bin/env python3
"""link_game.py — build every recompiled module of a PS5 title: eboot.bin plus the game's own sce_module/*.prx.

    link_game.py <app dir> --out-dir DIR --ps5link PATH --import-report PATH [--jobs N] [-- ps5link options...]

<app dir> holds eboot.bin and sce_module/ (the user's own extracted copy, or a fixture tree). Each module is linked with
ps5link with every *other* sce_module prx as a guest (ps5link --guest-dir), so imports bind guest-module-first by
(library, NID) at build time and in the report; the HLE (host) exports are the fallback. Nothing is executed or
loaded: the files are parsed (ldr-import-report --dump-json) and recompiled.

Writes DIR/<file>.dylib + report for each module, and DIR/load_order.txt: the guest modules in dependency order (a
module after every guest module whose library it imports), then eboot.bin. The runtime loads dependencies itself
(ldr_load_with_dependencies follows DT_SCE_NEEDED_MODULE); the file is for review and for launchers that preload.
A dependency cycle among guest modules is a build error (the PS5 resolves those lazily; this loader binds at load).
Exit status: 0 when every module linked, else the first failing ps5link status.
"""
import argparse, concurrent.futures, json, os, subprocess, sys


def dump(tool, path):
    r = subprocess.run([tool, path, '--dump-json'], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit('link_game: cannot parse %s: %s' % (path, r.stderr.strip()))
    return json.loads(r.stdout)


def main():
    argv = sys.argv[1:]
    extra = []
    if '--' in argv:
        k = argv.index('--')
        argv, extra = argv[:k], argv[k + 1:]
    ap = argparse.ArgumentParser()
    ap.add_argument('app')
    ap.add_argument('--out-dir', required=True)
    ap.add_argument('--ps5link', required=True)
    ap.add_argument('--import-report', required=True)
    ap.add_argument('--jobs', type=int, default=1, help='modules linked in parallel (each runs recompc + cc)')
    ap.add_argument('--eboot', default='eboot.bin')
    a = ap.parse_args(argv)
    sce = os.path.join(a.app, 'sce_module')
    eboot = os.path.join(a.app, a.eboot)
    if not os.path.isfile(eboot):
        raise SystemExit('link_game: no %s in %s' % (a.eboot, a.app))
    mods = sorted(os.path.join(sce, f) for f in os.listdir(sce) if f.endswith(('.prx', '.sprx'))) if os.path.isdir(sce) else []
    info = {m: dump(a.import_report, m) for m in mods + [eboot]}
    # library -> guest module that exports it
    lib_of = {}
    for m in mods:
        for l in info[m]['export_libraries']:
            lib_of.setdefault(l['name'], m)
    deps = {m: sorted({lib_of[lib] for lib in info[m]['imports'] if lib in lib_of and lib_of[lib] != m}) for m in mods + [eboot]}
    order, state = [], {}

    def visit(m, path):
        if state.get(m) == 2: return
        if state.get(m) == 1:
            raise SystemExit('link_game: guest module dependency cycle: %s' % ' -> '.join(os.path.basename(x) for x in path + [m]))
        state[m] = 1
        for d in deps[m]: visit(d, path + [m])
        state[m] = 2
        order.append(m)
    for m in mods: visit(m, [])
    os.makedirs(a.out_dir, exist_ok=True)

    def link(m):
        cmd = [a.ps5link, m, '--out-dir', a.out_dir] + (['--guest-dir', sce] if mods else []) + extra
        log = os.path.join(a.out_dir, os.path.basename(m) + '.ps5link.log')
        with open(log, 'w') as f:
            rc = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT).returncode
        return m, rc, log
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as ex:
        for m, rc, log in ex.map(link, order + [eboot]):
            print('%-40s %s' % (os.path.basename(m), 'ok' if rc == 0 else 'FAILED (status %d, see %s)' % (rc, log)))
            if rc and not failed: failed = rc
    with open(os.path.join(a.out_dir, 'load_order.txt'), 'w') as f:
        f.write('# guest modules in dependency order, then the executable (link_game.py)\n')
        for m in order + [eboot]:
            d = ', '.join(os.path.basename(x) for x in deps[m])
            f.write('%s%s\n' % (os.path.basename(m), ('\t# needs ' + d) if d else ''))
    if failed: sys.exit(failed)


if __name__ == '__main__':
    main()
