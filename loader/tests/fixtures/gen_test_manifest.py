#!/usr/bin/env python3
"""Manifest + NID names for the fixture host exports (tests/unit/host_exports.cpp registers the same set).
usage: gen_test_manifest.py manifest.tsv names.txt"""
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'ldr'))
from nid import nid  # noqa: E402

FUNCS = ['ldr_test_twice', 'ldr_test_many', 'ldr_test_fma', 'ldr_test_mixed', 'ldr_test_narrow', 'ldr_test_call_back',
         'ldr_test_call_back_d', 'ldr_test_record', 'ldr_test_exit']
DATA = ['ldr_test_host_data']
mf, names = sys.argv[1], sys.argv[2]
with open(mf, 'w') as f:
    f.write('# ldr-prx-manifest 1\n# fixture host exports (tests/unit/host_exports.cpp)\n')
    for n in FUNCS:
        f.write('\t'.join([nid(n), 'libkernel', n, 'func', 'implemented', 'scalar', '']) + '\n')
    for n in DATA:
        f.write('\t'.join([nid(n), 'libkernel', n, 'data', 'implemented', 'scalar', '']) + '\n')
    # host (HLE) exports a game-shipped guest module also provides (libc) or that share a NID with one (libSceLibcInternal)
    f.write('\t'.join([nid('ldr_test_shadowed'), 'libc', 'ldr_test_shadowed', 'func', 'implemented', 'scalar', '']) + '\n')
    f.write('\t'.join([nid('ldr_test_internal'), 'libSceLibcInternal', 'ldr_test_internal', 'func', 'implemented', 'scalar', '']) + '\n')
    # one export that exists but needs the R-4 generator (struct by value): its import must become a named abort thunk
    f.write('\t'.join([nid('ldr_test_struct_arg'), 'libkernel', 'ldr_test_struct_arg', 'func', 'implemented',
                       'needs-R4:struct-by-value', 'int (Pair)']) + '\n')
with open(names, 'w') as f:
    for n in FUNCS + DATA + ['ldr_test_missing', 'ldr_test_struct_arg', 'mod_add3', 'mod_counter', 'mod_tls', 'mod_tls_get',
                  '__stack_chk_fail', 'ldr_test_shadowed', 'ldr_test_jmp', 'ldr_test_internal', 'ldr_test_internal2']:
        f.write('%s %s\n' % (nid(n), n))
