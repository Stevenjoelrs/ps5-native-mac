#!/usr/bin/env python3
"""List every NotImplemented_nid_no_patch site in the *built* prx sources (prx/tools/sources.sh), with the
enclosing exported function, its NID and the message. Output: markdown table rows for the project open-items list.
NIDs come from nid.py (same algorithm as AnyPS5); APS5_EXPORT("<nid>", fn) overrides the computed NID."""
import os, re, subprocess, sys
sys.path.insert(0, os.path.dirname(__file__))
from nid import nid

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
os.chdir(ROOT)
env = subprocess.run(['sh', '-c', '. prx/tools/sources.sh; set'], capture_output=True, text=True).stdout
files = []
for name, val in re.findall(r"^(PRX_[A-Z0-9_]+)='?([^'\n]*)'?$", env, re.M):
    if not name.startswith('PRX_TESTS'):
        files += val.split()
func_re = re.compile(r'^[^\n;{}]*?\b(\w+)\s*\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{', re.M)
KEYWORDS = {'if', 'for', 'while', 'switch', 'catch', 'return'}
# Internal helpers whose NotImplemented belongs to the export that calls them.
HELPER_EXPORT = {'UnconvertedExecutable': 'sceSystemServiceLoadExec', 'UmtxDeadline': '_umtx_op_nid_postfix'}
rows = []
for f in files:
    src = open(f).read()
    exports = dict((fn, n) for n, fn in re.findall(r'APS5_EXPORT\("([^"]+)",\s*(\w+)\)', src))
    for m in re.finditer(r'NotImplemented_nid_no_patch\((.*?)\);', src):
        if 'extern "C" [[noreturn]] void NotImplemented' in src[max(0, m.start() - 80):m.start()]:
            continue
        head = src[:m.start()]
        fns = [x for x in func_re.finditer(head) if x.group(1) not in KEYWORDS]
        fn = fns[-1].group(1) if fns else '?'
        fn = HELPER_EXPORT.get(fn, fn)
        sym = fn[:-len('_nid_postfix')] if fn.endswith('_nid_postfix') else fn
        n = exports.get(fn) or (nid(sym) if not (fn.endswith('_nid_no_patch') or f.endswith('libc/src/Pending.cpp')) else '(host-internal)')
        msg = m.group(1).strip()
        line = head.count('\n') + 1
        rows.append((f, line, sym, n, msg))
for f, line, sym, n, msg in rows:
    print('| `%s` | %s | `%s:%d` | %s |' % (sym, n, f[len('prx/'):], line, msg.replace('|', '\\|')))
