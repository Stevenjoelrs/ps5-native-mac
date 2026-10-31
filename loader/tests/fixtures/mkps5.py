#!/usr/bin/env python3
"""Turn an x86-64 ELF shared object linked by ld.lld into a PS5-style image (test fixtures only).

The result has what the loader expects from a retail PS5 eboot/sprx, without any Sony tooling:
  * e_type ET_SCE_EXEC_ASLR (0xFE10, --kind exec) or ET_SCE_DYNAMIC (0xFE18, --kind prx); OSABI FreeBSD (9);
  * no section headers (retail images are stripped of them);
  * --layout ps5 (default; what the game's eboot.bin and sce_module/*.prx use, mac/IMPORT_COVERAGE.md):
    no PT_SCE_DYNLIBDATA. The dynamic table, string table, symbol table and relocation tables sit in a
    flags-0 PT_LOAD (file-backed, never loaded) placed above the image; PT_DYNAMIC points inside it;
    the table tags are the standard DT_STRTAB/DT_SYMTAB/DT_RELA/DT_JMPREL virtual addresses, the symbol count
    is DT_SCE_SYMTABSZ; module/library tags are the _1 variants (0x61000041..49) with IMPORT/EXPORT_LIB_ATTR;
    library ids share one space (imports 0..n-1, the export library n), module ids: self 0, needed 1..m;
  * --layout ps4: a PT_SCE_DYNLIBDATA segment holding those tables, DT_SCE_* table tags as offsets into it,
    the non-_1 module/library tags, library ids from 1;
  * symbol names "<nid>#<library id>#<module id>".
Symbol order is unchanged, so relocation symbol indices stay valid.

usage: mkps5.py in.so out.elf --kind exec|prx --module NAME [--library NAME]
                [--import SYM=LIB[:MODULE]]... [--default-import LIB[:MODULE]]
                [--export SYM=LIB]... [--layout ps5|ps4] [--self fake|encrypted|ps5magic]
"""
import argparse, os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'ldr'))
from nid import nid, is_nid, encode_id  # noqa: E402

PT_DYNAMIC, PT_INTERP_, PT_PHDR, PT_GNU_STACK, PT_GNU_RELRO = 2, 3, 6, 0x6474e551, 0x6474e552
PT_SCE_DYNLIBDATA = 0x61000000
DT = dict(NULL=0, NEEDED=1, PLTRELSZ=2, PLTGOT=3, HASH=4, STRTAB=5, SYMTAB=6, RELA=7, RELASZ=8, RELAENT=9, STRSZ=10,
          SYMENT=11, INIT=12, FINI=13, SONAME=14, PLTREL=20, DEBUG=21, JMPREL=23, BIND_NOW=24, INIT_ARRAY=25,
          FINI_ARRAY=26, INIT_ARRAYSZ=27, FINI_ARRAYSZ=28, FLAGS=30, PREINIT_ARRAY=32, PREINIT_ARRAYSZ=33,
          GNU_HASH=0x6ffffef5, RELACOUNT=0x6ffffff9, FLAGS_1=0x6ffffffb, VERSYM=0x6ffffff0, VERNEED=0x6ffffffe,
          VERNEEDNUM=0x6fffffff, VERDEF=0x6ffffffc, VERDEFNUM=0x6ffffffd)
SCE = dict(MODULE_INFO=0x6100000d, NEEDED_MODULE=0x6100000f, EXPORT_LIB=0x61000013, IMPORT_LIB=0x61000015,
           PLTGOT=0x61000027, JMPREL=0x61000029, PLTREL=0x6100002b, PLTRELSZ=0x6100002d, RELA=0x6100002f,
           RELASZ=0x61000031, RELAENT=0x61000033, STRTAB=0x61000035, STRSZ=0x61000037, SYMTAB=0x61000039,
           SYMENT=0x6100003b, SYMTABSZ=0x6100003f)
SCE1 = dict(MODULE_INFO=0x61000043, NEEDED_MODULE=0x61000045, EXPORT_LIB=0x61000047, IMPORT_LIB=0x61000049,
            ORIGINAL_FILENAME=0x61000041)
SCE['IMPORT_LIB_ATTR'], SCE['EXPORT_LIB_ATTR'] = 0x61000019, 0x61000017
KEEP = {DT['INIT'], DT['FINI'], DT['INIT_ARRAY'], DT['FINI_ARRAY'], DT['INIT_ARRAYSZ'], DT['FINI_ARRAYSZ'],
        DT['PREINIT_ARRAY'], DT['PREINIT_ARRAYSZ']}
IGNORE = {DT['HASH'], DT['GNU_HASH'], DT['RELACOUNT'], DT['FLAGS_1'], DT['DEBUG'], DT['BIND_NOW'], DT['SONAME'],
          DT['VERSYM'], DT['VERNEED'], DT['VERNEEDNUM'], DT['VERDEF'], DT['VERDEFNUM'], DT['NEEDED'], DT['SYMENT'],
          DT['RELAENT'], DT['PLTREL']}


def u(fmt, b, o):
    return struct.unpack_from('<' + fmt, b, o)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('inp'); ap.add_argument('out')
    ap.add_argument('--kind', choices=['exec', 'prx'], required=True)
    ap.add_argument('--module', required=True)
    ap.add_argument('--library')
    ap.add_argument('--import', dest='imports', action='append', default=[])
    ap.add_argument('--default-import', default='libkernel')
    ap.add_argument('--export', dest='exports', action='append', default=[],
                    help='SYM=LIB: export SYM under an additional export library LIB of this module (as libc.prx exports '
                         'libc and libc_setjmp); other definitions go to --library')
    ap.add_argument('--keep-names', action='store_true', help='do not NID-hash names (debug)')
    ap.add_argument('--layout', choices=['ps5', 'ps4'], default='ps5')
    ap.add_argument('--self', choices=['fake', 'encrypted', 'ps5magic'],
                    help='wrap in a SELF container: fake = plaintext fSELF as the game ships (accepted), encrypted = '
                         'segment entries flagged encrypted (refused), ps5magic = unknown container magic (refused)')
    a = ap.parse_args()
    b = bytearray(open(a.inp, 'rb').read())
    assert b[:4] == b'\x7fELF' and b[4] == 2 and u('H', b, 18)[0] == 62, 'need an x86-64 ELF64'
    phoff, shoff = u('Q', b, 32)[0], u('Q', b, 40)[0]
    phnum, shnum, shstrndx = u('H', b, 56)[0], u('H', b, 60)[0], u('H', b, 62)[0]
    phdrs = [list(u('IIQQQQQQ', b, phoff + 56 * i)) for i in range(phnum)]
    shdrs = [u('IIQQQQIIQQ', b, shoff + 64 * i) for i in range(shnum)]
    shstr = shdrs[shstrndx][4]
    secname = lambda s: b[shstr + s[0]:b.index(b'\0', shstr + s[0])].decode()
    secs = {secname(s): s for s in shdrs}
    dyn = next(p for p in phdrs if p[0] == PT_DYNAMIC)
    tags = []
    for o in range(dyn[2], dyn[2] + dyn[5], 16):
        t, v = u('qQ', b, o)
        if t == 0: break
        tags.append((t, v))
    td = dict(tags)
    loads = [p for p in phdrs if p[0] == 1]

    def off_of(va, n):
        for p in loads:
            if p[3] <= va and va + n <= p[3] + p[5]:
                return p[2] + va - p[3]
        raise SystemExit('va %#x not file-backed' % va)
    strtab_off, strsz = off_of(td[DT['STRTAB']], td[DT['STRSZ']]), td[DT['STRSZ']]
    dynsym = secs['.dynsym']
    nsym = dynsym[5] // 24
    sym_off = off_of(td[DT['SYMTAB']], dynsym[5])
    oldname = lambda o: b[strtab_off + o:b.index(b'\0', strtab_off + o)].decode()

    imap = {}
    for spec in a.imports:
        s, lm = spec.split('=', 1)
        imap[s] = lm
    lib_ids, mod_ids = {}, {}
    lib_base = 0 if a.layout == 'ps5' else 1
    def ids_for(lm):
        lib, _, mod = lm.partition(':')
        mod = mod or lib
        if lib not in lib_ids: lib_ids[lib] = len(lib_ids) + lib_base
        if mod not in mod_ids: mod_ids[mod] = len(mod_ids) + 1
        return lib_ids[lib], mod_ids[mod]
    own_lib = a.library or a.module
    emap = dict(spec.split('=', 1) for spec in a.exports)
    exp_libs = [own_lib] + sorted(set(emap.values()) - {own_lib})
    strtab = bytearray(b'\0')
    def addstr(s):
        o = len(strtab); strtab.extend(s.encode() + b'\0'); return o
    syms = bytearray(b[sym_off:sym_off + 24])  # null symbol
    pending = []
    for i in range(1, nsym):
        e = bytearray(b[sym_off + 24 * i:sym_off + 24 * i + 24])
        name, info, shndx = oldname(u('I', e, 0)[0]), e[4], u('H', e, 6)[0]
        bind = info >> 4
        if not name:
            new = ''
        else:
            h = name if (a.keep_names or is_nid(name)) else nid(name)
            if shndx == 0:
                li, mi = ids_for(imap.get(name, a.default_import))
                new = '%s#%s#%s' % (h, encode_id(li), encode_id(mi))
            elif bind in (1, 2):
                new = '%s#@EXPLIB:%s@#%s' % (h, emap.get(name, own_lib), encode_id(0))
            else:
                new = h
        pending.append((e, new))
    # every import library is known now: the export library id follows them in the PS5 layout
    exp_base = len(lib_ids) if a.layout == 'ps5' else 0
    if a.layout == 'ps4' and len(exp_libs) > 1: raise SystemExit('mkps5: several export libraries need --layout ps5')
    exp_ids = {lib: exp_base + i for i, lib in enumerate(exp_libs)}
    for e, new in pending:
        if '#@EXPLIB:' in new:
            h, rest = new.split('#@EXPLIB:', 1)
            lib, mod = rest.split('@#', 1)
            new = '%s#%s#%s' % (h, encode_id(exp_ids[lib]), mod)
        struct.pack_into('<I', e, 0, addstr(new) if new else 0)
        syms += e
    rela = bytes(b[off_of(td[DT['RELA']], td[DT['RELASZ']]):][:td[DT['RELASZ']]]) if DT['RELA'] in td else b''
    jmprel = bytes(b[off_of(td[DT['JMPREL']], td[DT['PLTRELSZ']]):][:td[DT['PLTRELSZ']]]) if DT['JMPREL'] in td else b''

    newtags = []
    for t, v in tags:
        if t in KEEP: newtags.append((t, v))
        elif t == DT['FLAGS']: newtags.append((t, v & 0x18))
        elif t in (DT['STRTAB'], DT['STRSZ'], DT['SYMTAB'], DT['RELA'], DT['RELASZ'], DT['JMPREL'], DT['PLTRELSZ'], DT['PLTGOT']) or t in IGNORE:
            pass
        else:
            raise SystemExit('mkps5: unexpected dynamic tag %#x' % t)
    T = SCE1 if a.layout == 'ps5' else SCE
    ver_mod = (1 << 40) | (1 << 32) if a.layout == 'ps5' else (1 << 40)
    for mod, i in mod_ids.items():
        newtags.append((1, addstr(mod + '.prx')))
        newtags.append((T['NEEDED_MODULE'], (i << 48) | ver_mod | addstr(mod)))
    for lib, i in lib_ids.items():
        newtags.append((T['IMPORT_LIB'], (i << 48) | (1 << 32) | addstr(lib)))
        if a.layout == 'ps5': newtags.append((SCE['IMPORT_LIB_ATTR'], (i << 48) | 9))
    newtags.append((T['MODULE_INFO'], (0 << 48) | ver_mod | addstr(a.module)))
    for lib in exp_libs:
        newtags.append((T['EXPORT_LIB'], (exp_ids[lib] << 48) | (1 << 32) | addstr(lib)))
        if a.layout == 'ps5':
            newtags.append((SCE['EXPORT_LIB_ATTR'], (exp_ids[lib] << 48) | 1))
    if a.layout == 'ps5':
        newtags.append((SCE1['ORIGINAL_FILENAME'], addstr(os.path.basename(a.out))))
    strtab = bytes(strtab) + b'\0' * (-len(strtab) % 8)
    if a.layout == 'ps5':
        table_tags = [DT['STRTAB'], DT['STRSZ'], DT['SYMTAB'], DT['SYMENT'], SCE['SYMTABSZ']]
        if rela: table_tags += [DT['RELA'], DT['RELASZ'], DT['RELAENT']]
        if DT['PLTGOT'] in td: table_tags += [DT['PLTGOT']]
        if jmprel: table_tags += [DT['JMPREL'], DT['PLTRELSZ'], DT['PLTREL']]
    else:
        table_tags = [SCE['STRTAB'], SCE['STRSZ'], SCE['SYMTAB'], SCE['SYMENT'], SCE['SYMTABSZ']]
        if rela: table_tags += [SCE['RELA'], SCE['RELASZ'], SCE['RELAENT']]
        if DT['PLTGOT'] in td: table_tags += [SCE['PLTGOT']]
        if jmprel: table_tags += [SCE['JMPREL'], SCE['PLTRELSZ'], SCE['PLTREL']]
    b += b'\0' * (-len(b) % 16)
    blob_off = len(b)
    if a.layout == 'ps5':
        b = layout_ps5(a, b, phdrs, loads, td, newtags, table_tags, strtab, syms, rela, jmprel)
    else:
        b = layout_ps4(b, phdrs, td, newtags, table_tags, strtab, syms, rela, jmprel, blob_off)
    struct.pack_into('<H', b, 16, 0xFE10 if a.kind == 'exec' else 0xFE18)
    b[7] = 9  # ELFOSABI_FREEBSD
    struct.pack_into('<Q', b, 40, 0)       # e_shoff
    struct.pack_into('<HHH', b, 58, 0, 0, 0)  # shentsize, shnum, shstrndx
    if a.self == 'ps5magic':
        b = bytearray(struct.pack('<I', 0xeef51454)) + b
    elif a.self:
        b = wrap_fself(bytes(b), encrypted=a.self == 'encrypted')
    open(a.out, 'wb').write(b)


def elf_hash(name):
    h = 0
    for c in name.encode():
        h = ((h << 4) + c) & 0xffffffff
        g = h & 0xf0000000
        if g: h ^= g >> 24
        h &= ~g & 0xffffffff
    return h


def sysv_hash(strtab, syms):
    """DT_HASH table (nbucket, nchain = symbol count, buckets, chains) over the rewritten names."""
    n = len(syms) // 24
    nb = max(1, n // 2)
    buckets, chains = [0] * nb, [0] * n
    for i in range(1, n):
        no = u('I', syms, 24 * i)[0]
        name = bytes(strtab[no:strtab.index(b'\0', no)]).decode()
        h = elf_hash(name) % nb
        chains[i] = buckets[h]
        buckets[h] = i
    return struct.pack('<II', nb, n) + b''.join(struct.pack('<I', x) for x in buckets + chains)


def layout_ps4(b, phdrs, td, newtags, table_tags, strtab, syms, rela, jmprel, blob_off):
    """PT_SCE_DYNLIBDATA (file only) holding [dynamic][strtab][symtab][rela][jmprel]; DT_SCE_* table tags are
    offsets into it; PT_DYNAMIC points at the table inside it (vaddr 0)."""
    dyn_size = (len(newtags) + len(table_tags) + 1) * 16
    so = dyn_size
    sy = so + len(strtab)
    ro = sy + len(syms)
    jo = ro + len(rela)
    val = {SCE['STRTAB']: so, SCE['STRSZ']: len(strtab), SCE['SYMTAB']: sy, SCE['SYMENT']: 24, SCE['SYMTABSZ']: len(syms),
           SCE['RELA']: ro, SCE['RELASZ']: len(rela), SCE['RELAENT']: 24, SCE['PLTGOT']: td.get(DT['PLTGOT'], 0),
           SCE['JMPREL']: jo, SCE['PLTRELSZ']: len(jmprel), SCE['PLTREL']: 7}
    tags = newtags + [(t, val[t]) for t in table_tags] + [(0, 0)]
    dyn_blob = b''.join(struct.pack('<qQ', t, v) for t, v in tags)
    assert len(dyn_blob) == dyn_size
    blob = dyn_blob + strtab + bytes(syms) + rela + jmprel
    b += blob
    slot = None
    for i, p in enumerate(phdrs):
        if p[0] == PT_DYNAMIC:
            phdrs[i] = [PT_DYNAMIC, 4, blob_off, 0, 0, dyn_size, dyn_size, 8]
        elif p[0] in (PT_GNU_STACK, PT_PHDR) and slot is None:
            slot = i
    if slot is None: raise SystemExit('mkps5: no free program header slot (need PT_GNU_STACK or PT_PHDR)')
    phdrs[slot] = [PT_SCE_DYNLIBDATA, 4, blob_off, 0, 0, len(blob), 0, 16]
    phoff = u('Q', b, 32)[0]
    for i, p in enumerate(phdrs):
        struct.pack_into('<IIQQQQQQ', b, phoff + 56 * i, *p)
    return b


PT_TLS, PT_NOTE, PT_SCE_PROCPARAM, PT_SCE_MODULE_PARAM = 7, 4, 0x61000001, 0x61000002
PT_SCE_COMMENT, PT_SCE_VERSION, DT_SCE_HASHSZ = 0x6fffff00, 0x6fffff01, 0x6100003d
SHIFT = 0x4000  # the game's images start their first segment at file offset 0x4000 (headers alone in page 0)


def layout_ps5(a, b, phdrs, loads, td, newtags, table_tags, strtab, syms, rela, jmprel):
    """What PPSA10112's eboot.bin and sce_module/*.prx look like (mac/imports.json, IMPORT_COVERAGE.md):
      * no PT_SCE_DYNLIBDATA: [strtab][symtab][hash][rela][jmprel][note][dynamic] form one flags-0 PT_LOAD placed above
        the image (file-backed, never loaded), at a vaddr NOT congruent to its file offset mod 16 KiB (as in the game);
      * PT_DYNAMIC (RW) sits at the end of that segment; the table tags are standard DT_* virtual addresses into it,
        plus DT_HASH / DT_SCE_HASHSZ, DT_SCE_SYMTABSZ, DT_RELACOUNT and DT_DEBUG;
      * the program header table sits alone in the first 16 KiB page, every segment is shifted by 0x4000 in the file;
      * extra headers the game carries: PT_SCE_PROCPARAM (exec) or PT_SCE_MODULE_PARAM (prx) inside the RW data, an
        empty PT_TLS (all zero) when the module has no TLS, PT_NOTE and file-only PT_SCE_COMMENT / PT_SCE_VERSION;
      * no PT_PHDR, PT_INTERP or PT_GNU_STACK."""
    hash_ = sysv_hash(strtab, syms)
    relcount = sum(1 for i in range(0, len(rela), 24) if u('Q', rela, i + 8)[0] & 0xffffffff == 8)
    extra = [(DT['HASH'], 'HASH'), (DT_SCE_HASHSZ, len(hash_)), (DT['RELACOUNT'], relcount), (DT['DEBUG'], 0)]
    dyn_size = (len(newtags) + len(table_tags) + len(extra) + 1) * 16
    note = struct.pack('<III', 8, 4, 1) + b'ldrtest\0' + b'\x01\x00\x00\x00' + b'\0' * 12   # 36 bytes like the game's
    so = 0
    sy = so + len(strtab)
    ho = sy + len(syms)
    ro = (ho + len(hash_) + 7) & ~7
    jo = ro + len(rela)
    no = (jo + len(jmprel) + 3) & ~3
    do = (no + len(note) + 7) & ~7
    top = max(p[3] + p[6] for p in loads)
    blob_off = len(b)
    # vaddr above the image, 16-byte aligned, deliberately 0x200 off congruence with the file offset
    base = ((top + 0x3fff) & ~0x3fff) + ((blob_off - 0x200) & 0x3fff)
    va = lambda o: base + o
    val = {'STRTAB': va(so), 'STRSZ': len(strtab), 'SYMTAB': va(sy), 'SYMENT': 24, 'SYMTABSZ': len(syms),
           'RELA': va(ro), 'RELASZ': len(rela), 'RELAENT': 24, 'PLTGOT': td.get(DT['PLTGOT'], 0),
           'JMPREL': va(jo), 'PLTRELSZ': len(jmprel), 'PLTREL': 7}
    tags = list(newtags)
    for t in table_tags:
        name = next(k for k, v in list(DT.items()) + list(SCE.items()) if v == t)
        tags.append((t, val[name]))
    tags += [(t, va(ho) if v == 'HASH' else v) for t, v in extra]
    tags.append((0, 0))
    dyn_blob = b''.join(struct.pack('<qQ', t, v) for t, v in tags)
    assert len(dyn_blob) == dyn_size
    blob = bytearray(strtab + bytes(syms))
    blob += hash_
    blob += b'\0' * (ro - len(blob))
    blob += rela + jmprel
    blob += b'\0' * (no - len(blob))
    blob += note
    blob += b'\0' * (do - len(blob))
    blob += dyn_blob
    b += blob
    rw = next(p for p in loads if p[1] & 2 and p[5] >= 0x20)
    ph = []
    for p in phdrs:
        if p[0] in (PT_PHDR, PT_INTERP_, PT_GNU_STACK): continue
        if p[0] == PT_DYNAMIC: continue
        ph.append(list(p))
    ph.append([1, 0, blob_off, base, base, len(blob), len(blob), 0x4000])        # the dynlib segment
    ph.append([PT_NOTE, 0, blob_off + no, va(no), va(no), len(note), len(note), 4])
    ph.append([PT_DYNAMIC, 6, blob_off + do, va(do), va(do), dyn_size, dyn_size, 8])
    ph.append([PT_SCE_PROCPARAM if a.kind == 'exec' else PT_SCE_MODULE_PARAM, 4, rw[2], rw[3], rw[3], 0x20, 0x20, 8])
    if not any(p[0] == PT_TLS for p in ph):
        ph.append([PT_TLS, 4, 0, 0, 0, 0, 0, 0])                                # the game's empty PT_TLS
    comment = b'ldr synthetic fixture (mkps5.py)\0'
    version = b'\x01libLdrTest:1.00\0'
    b += b'\0' * (-len(b) % 16)
    ph.append([PT_SCE_COMMENT, 0, len(b), 0, 0, len(comment), 0, 16])
    b += comment + b'\0' * (-len(comment) % 16)
    ph.append([PT_SCE_VERSION, 0, len(b), 0, 0, len(version), len(version), 1])
    b += version
    # relayout: headers alone in page 0, every file offset + SHIFT
    hdr = bytearray(b[:64])
    struct.pack_into('<Q', hdr, 32, 64)
    struct.pack_into('<H', hdr, 56, len(ph))
    assert 64 + 56 * len(ph) <= SHIFT
    for p in ph:
        if p[5] or p[2]: p[2] += SHIFT
        hdr += struct.pack('<IIQQQQQQ', *p)
    return bytearray(hdr + b'\0' * (SHIFT - len(hdr)) + b)


def wrap_fself(elf, encrypted=False):
    """PS4-style SELF container as the game ships it (mac/unself.py layout): header, one entry per non-empty
    segment (props: bit 11 = has blocks, bit 1 = encrypted, bit 3 = compressed, bits 20..31 = phdr index), the ELF
    header + program headers, then each segment's plaintext bytes."""
    phoff = struct.unpack_from('<Q', elf, 32)[0]
    phnum = struct.unpack_from('<H', elf, 56)[0]
    phs = [struct.unpack_from('<IIQQQQQQ', elf, phoff + 56 * i) for i in range(phnum)]
    segs = [i for i, p in enumerate(phs) if p[5] and p[0] in (1, 2, 7, 0x6474e550, 0x61000001)]
    segs = [i for i in segs if phs[i][0] == 1]  # PT_LOAD contents cover every table
    ne = len(segs)
    hdr_len = 0x20 + 0x20 * ne
    elf_hdr = elf[:phoff + 56 * phnum]
    data_off = (hdr_len + len(elf_hdr) + 15) & ~15
    out = bytearray(data_off)
    ents = []
    off = data_off
    body = bytearray()
    for i in segs:
        p = phs[i]
        props = (1 << 11) | (i << 20) | ((1 << 1) if encrypted else 0)
        ents.append(struct.pack('<QQQQ', props, off + len(body), p[5], p[5]))
        body += elf[p[2]:p[2] + p[5]]
        body += b'\0' * (-len(body) % 16)
    struct.pack_into('<IBBBBIHHQHH', out, 0, 0x1d3d154f, 0, 1, 1, 0x12, 0x101, hdr_len, 0, data_off + len(body), ne, 0x22)
    for k, e in enumerate(ents):
        out[0x20 + 0x20 * k:0x40 + 0x20 * k] = e
    out[hdr_len:hdr_len + len(elf_hdr)] = elf_hdr
    return bytes(out + body)


if __name__ == '__main__':
    main()
