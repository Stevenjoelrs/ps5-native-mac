#!/usr/bin/env python3
"""prx_manifest.py — the runtime/prx export registry as an ldr-prx-manifest (src/link/Manifest.hpp format).

    prx_manifest.py <runtime> -o prx_manifest.tsv [--jobs N] [--libclang PATH]

Scans exactly the sources the port builds (runtime/prx/tools/sources.sh, PRX_* variables except PRX_TESTS*), with
libclang, and lists every export the native PRX libraries define, the way AnyPS5 names them:
  * a function or variable named `<name>_nid_postfix`       -> NID(<name>)
  * a function declared APS5_VABI (not `_nid_no_patch`)      -> NID(<function name>)
  * APS5_EXPORT("<nid>", fn)                                 -> <nid>, with fn's signature
Columns: nid, library (the prx/<dir> it lives in), name, kind (func|data), status, bridge, signature.
  status  implemented | partial (the body calls NotImplemented* on some path) | abort (the body is only that call)
  bridge  scalar: every parameter and the result are what include/ldr/bridge.hpp marshals (integers <= 64 bit, bool,
          enums, pointers, lvalue references as arguments, float, double; void result)
          needs-R4:<why>: struct/union by value, long double, __int128, vector, variadic, reference result, ...
The NID algorithm is the loader's (tools/ldr/nid.py = src/common/nid.hpp = AnyPS5 NidCompute).
Static analysis of our own sources only; nothing is executed.
"""
import argparse, concurrent.futures, glob, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from nid import nid  # noqa: E402

# Both macros publish the same NID row. APS5_EXPORT_EXTERN is used for
# cross-translation-unit aliases whose target must remain a real Mach-O symbol;
# omitting it makes the generated host table and import report under-count the
# native runtime on Darwin.
EXPORT_RE = re.compile(
    r'\bAPS5_EXPORT(?:_EXTERN)?\s*\(\s*"([A-Za-z0-9+\-]{11})"\s*,\s*([A-Za-z_]\w*)\s*\)'
)


_CI = None


def load_clang(libpath):
    global _CI
    if _CI is not None: return _CI
    try:
        import clang.cindex as ci  # noqa: F401
    except ImportError:
        sys.path.insert(0, os.path.join(HERE, '..', 'pydeps'))
        import clang.cindex as ci  # noqa: F401
    import clang.cindex as ci
    if libpath:
        ci.Config.set_library_file(libpath)
    else:
        cands = ([os.environ['LDR_LIBCLANG']] if os.environ.get('LDR_LIBCLANG') else []) + sorted(glob.glob('/usr/lib/llvm-*/lib/libclang*.so*')) + \
            ['/Library/Developer/CommandLineTools/usr/lib/libclang.dylib',
             '/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/lib/libclang.dylib']
        for c in cands:
            if os.path.exists(c):
                ci.Config.set_library_file(c)
                break
    _CI = ci
    return ci


def built_sources(runtime):
    out = subprocess.run(['bash', '-c', 'cd "%s" && . prx/tools/sources.sh && set' % runtime], capture_output=True, text=True,
                         check=True).stdout
    files = []
    for line in out.splitlines():
        m = re.match(r"^(PRX_[A-Z0-9_]+)='?([^']*)'?$", line)
        if not m or m.group(1).startswith('PRX_TESTS'): continue
        files += m.group(2).split()
    result = sorted(set(f for f in files if f.endswith(('.cpp', '.cc', '.mm')) and not f.endswith('.mm')))
    if sys.platform == 'darwin':
        # The portable implementations include Linux/ELF headers. The Mac PRX
        # archive substitutes RtldMac/ExceptionMac, so scan the same source set
        # that the native archive actually builds.
        result = [f for f in result if f not in {
            'prx/libkernel/System/src/Rtld.cpp',
            'prx/libkernel/System/src/Exception.cpp',
        }]
    return result


def classify_type(ci, t, is_result):
    """None if the bridge marshals the type, else the R-4 reason."""
    K = ci.TypeKind
    c = t.get_canonical()
    k = c.kind
    if k == K.VOID: return None if is_result else 'void-argument'
    if k == K.LVALUEREFERENCE: return 'reference-result' if is_result else None
    if k == K.RVALUEREFERENCE: return 'rvalue-reference'
    if k in (K.BOOL, K.CHAR_U, K.UCHAR, K.CHAR16, K.CHAR32, K.USHORT, K.UINT, K.ULONG, K.ULONGLONG, K.CHAR_S, K.SCHAR, K.WCHAR,
             K.SHORT, K.INT, K.LONG, K.LONGLONG, K.POINTER, K.ENUM, K.NULLPTR, K.FLOAT, K.DOUBLE):
        return None
    if k in (K.INT128, K.UINT128): return 'int128'
    if k == K.LONGDOUBLE: return 'long-double'
    if k == K.RECORD: return 'struct-by-value'
    if k == K.MEMBERPOINTER: return 'member-pointer'
    if k in (K.VECTOR, K.EXTVECTOR) if hasattr(K, 'EXTVECTOR') else k == K.VECTOR: return 'vector'
    if k == K.COMPLEX: return 'complex'
    return 'type-' + str(k).split('.')[-1].lower()


def bridge_of(ci, fn):
    reasons = []
    if fn.type.kind == ci.TypeKind.FUNCTIONPROTO and fn.type.is_function_variadic(): reasons.append('varargs')
    r = classify_type(ci, fn.result_type, True)
    if r: reasons.append('result ' + r)
    for a in fn.get_arguments():
        r = classify_type(ci, a.type, False)
        if r: reasons.append(r)
    return 'scalar' if not reasons else 'needs-R4:' + ','.join(dict.fromkeys(reasons))


def status_of(ci, fn):
    body = next((c for c in fn.get_children() if c.kind == ci.CursorKind.COMPOUND_STMT), None)
    if body is None: return 'implemented'
    hits = []

    def walk(c):
        if c.kind == ci.CursorKind.CALL_EXPR and (c.spelling or '').startswith('NotImplemented'): hits.append(c)
        for ch in c.get_children(): walk(ch)
    walk(body)
    if not hits: return 'implemented'
    stmts = list(body.get_children())
    if len(stmts) == 1:
        s = stmts[0]
        if s.kind == ci.CursorKind.RETURN_STMT:
            s = next(iter(s.get_children()), s)
        while s.kind in (ci.CursorKind.UNEXPOSED_EXPR,) and list(s.get_children()):
            s = list(s.get_children())[0]
        if s.kind == ci.CursorKind.CALL_EXPR and (s.spelling or '').startswith('NotImplemented'): return 'abort'
    return 'partial'


def abi_code(ci, t):
    """Exact host ABI type of a bridgeable scalar (for the generated thunk declarations), or None."""
    K = ci.TypeKind
    c = t.get_canonical()
    k = c.kind
    if k == K.ENUM:
        d = c.get_declaration()
        return abi_code(ci, d.enum_type) if d is not None else None
    return {K.VOID: 'v', K.BOOL: 'b', K.CHAR_S: 'i8', K.SCHAR: 'i8', K.CHAR_U: 'u8', K.UCHAR: 'u8', K.SHORT: 'i16',
            K.USHORT: 'u16', K.CHAR16: 'u16', K.INT: 'i32', K.UINT: 'u32', K.CHAR32: 'u32', K.WCHAR: 'i32',
            K.LONG: 'i64', K.LONGLONG: 'i64', K.ULONG: 'u64', K.ULONGLONG: 'u64', K.POINTER: 'p', K.LVALUEREFERENCE: 'p',
            K.NULLPTR: 'p', K.FLOAT: 'f32', K.DOUBLE: 'f64'}.get(k)


def abi_of(ci, fn):
    """'ret:arg,arg' in abi_code terms ('' when not every type is a bridgeable scalar)."""
    codes = [abi_code(ci, fn.result_type)] + [abi_code(ci, a.type) for a in fn.get_arguments()]
    if any(x is None for x in codes) or 'v' in codes[1:]: return ''
    return codes[0] + ':' + ','.join(codes[1:])


def link_of(ci, c):
    """The symbol the definition is reachable by from another translation unit ('' for internal linkage)."""
    if c.linkage != ci.LinkageKind.EXTERNAL: return ''
    name = c.mangled_name or c.spelling
    # libclang's mangled_name carries the target's user-label prefix on Darwin ('_'); the manifest holds the
    # prefix-free name (the generated table adds __USER_LABEL_PREFIX__ itself)
    if sys.platform == 'darwin' and name.startswith('_'): name = name[1:]
    return name


def signature(fn):
    args = ', '.join(a.type.spelling for a in fn.get_arguments())
    if fn.type.kind.name == 'FUNCTIONPROTO' and fn.type.is_function_variadic(): args += ', ...' if args else '...'
    return '%s (%s)' % (fn.result_type.spelling, args)


def scan(job):
    runtime, rel, libpath, resource = job
    ci = load_clang(libpath)
    path = os.path.join(runtime, rel)
    lib = rel.split('/')[1]
    args = ['-x', 'c++', '-std=c++20', '-fsigned-char', '-I' + runtime, '-I' + runtime + '/prx/common/include',
            '-I' + runtime + '/platform/include', '-I' + runtime + '/bridge/include', '-I' + runtime + '/../shared',
            '-I' + runtime + '/../loader/include',
            '-I' + runtime + '/tests'] + (['-isystem', resource] if resource else [])
    if sys.platform == 'darwin':
        # libclang does not inherit the driver's SDK and libc++ search paths.
        # Without these, every TU appears to fail in <cstdint>/<vector>, and
        # the manifest silently loses the runtime exports on the Mac.
        try:
            sdk = subprocess.check_output(
                ['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True, stderr=subprocess.DEVNULL
            ).strip()
            args += ['-target', 'arm64-apple-macos26', '-isysroot', sdk, '-stdlib=libc++',
                     '-isystem', os.path.join(sdk, 'usr/include/c++/v1')]
        except (OSError, subprocess.CalledProcessError):
            pass
    tu = ci.Index.create().parse(path, args=args, options=ci.TranslationUnit.PARSE_SKIP_FUNCTION_BODIES * 0)
    # errors inside the scanned file are fatal (its declarations may be wrong); errors only inside system headers
    # (libclang + libstdc++ disagreeing on a construct g++/zig accept) leave this file's AST intact: reported, tolerated
    errs = [d for d in tu.diagnostics if d.severity >= ci.Diagnostic.Error]
    own = [d for d in errs if d.location.file and os.path.abspath(d.location.file.name) == os.path.abspath(path)]
    if own:
        return rel, None, ['%s: %s' % (rel, d) for d in own[:5]]
    if errs:
        sys.stderr.write('prx_manifest: note: %s: %d error(s) inside system headers only (tolerated), first: %s\n' % (rel, len(errs), errs[0]))
    rows, fns = [], {}
    text = open(path, errors='replace').read()

    def visit(c):
        for ch in c.get_children():
            if ch.location.file is None or os.path.abspath(ch.location.file.name) != os.path.abspath(path):
                if ch.kind in (ci.CursorKind.NAMESPACE, ci.CursorKind.LINKAGE_SPEC, ci.CursorKind.UNEXPOSED_DECL): visit(ch)
                continue
            if ch.kind in (ci.CursorKind.NAMESPACE, ci.CursorKind.LINKAGE_SPEC, ci.CursorKind.UNEXPOSED_DECL):
                visit(ch); continue
            if ch.kind == ci.CursorKind.FUNCTION_DECL:
                name = ch.spelling
                fns.setdefault(name, ch)
                # External alias rows (APS5_EXPORT_EXTERN) are declared in
                # TitleExports.cpp and defined in the owning PRX source. Keep
                # the declaration for macro resolution, but only emit a direct
                # export row for an actual definition in this translation unit.
                if not ch.is_definition():
                    continue
                toks = []
                for t in ch.get_tokens():
                    if t.spelling == '{': break
                    toks.append(t.spelling)
                if name.endswith('_nid_postfix'):
                    ex = name[:-len('_nid_postfix')]
                elif 'APS5_VABI' in toks and not name.endswith(('_nid_no_patch', '_nid_no_patch_cut')):
                    ex = name
                else:
                    continue
                rows.append((nid(ex), lib, ex, 'func', status_of(ci, ch), bridge_of(ci, ch), signature(ch), abi_of(ci, ch), link_of(ci, ch)))
            elif ch.kind == ci.CursorKind.VAR_DECL and ch.spelling.endswith('_nid_postfix') and ch.is_definition():
                ex = ch.spelling[:-len('_nid_postfix')]
                rows.append((nid(ex), lib, ex, 'data', 'implemented', 'scalar', ch.type.spelling, 'data', link_of(ci, ch)))
    visit(tu.cursor)
    for m in EXPORT_RE.finditer(re.sub(r'//[^\n]*', '', text)):
        n, fname = m.group(1), m.group(2)
        fn = fns.get(fname)
        if fn is None:
            rows.append((n, lib, fname, 'func', 'implemented', 'needs-R4:signature-not-found', '', '', ''))
        else:
            # APS5_EXPORT publishes "<nid>_nid_no_patch_cut" (asm alias, unmangled): reachable even for a static fn
            rows.append((n, lib, fname, 'func', status_of(ci, fn), bridge_of(ci, fn), signature(fn), abi_of(ci, fn), n + '_nid_no_patch_cut'))
    return rel, rows, []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('runtime')
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--libclang')
    a = ap.parse_args()
    runtime = os.path.abspath(a.runtime)
    srcs = built_sources(runtime)
    resource = None
    for d in sorted(glob.glob('/usr/lib/llvm-*/lib/clang/*/include')) + ([os.environ['LDR_CLANG_RESOURCE']] if os.environ.get('LDR_CLANG_RESOURCE') else []):
        resource = d
    rows, errors = [], []
    with concurrent.futures.ProcessPoolExecutor(max_workers=max(1, a.jobs)) as ex:
        for rel, r, e in ex.map(scan, [(runtime, s, a.libclang, resource) for s in srcs]):
            errors += e
            rows += r or []
    if errors:
        sys.stderr.write('prx_manifest: libclang could not parse every built source:\n  ' + '\n  '.join(errors) + '\n')
        sys.exit(1)
    seen, out = {}, []
    order = {'implemented': 0, 'partial': 1, 'abort': 2}
    for r in rows:
        k = (r[1], r[0])
        if k in seen:  # a definition seen twice (e.g. APS5_EXPORT alias of a _nid_postfix function): keep the strongest
            i = seen[k]
            if order[r[4]] < order[out[i][4]]: out[i] = r
            continue
        seen[k] = len(out)
        out.append(r)
    out.sort(key=lambda r: (r[1], r[2], r[0]))
    with open(a.out, 'w') as f:
        f.write('# ldr-prx-manifest 2 (nid, library, name, kind, status, bridge, signature, abi, link)\n# generated by loader/tools/ldr/prx_manifest.py from runtime/prx (%d built sources)\n' % len(srcs))
        for r in out:
            f.write('\t'.join(x.replace('\t', ' ') for x in r) + '\n')
    n = {s: sum(1 for r in out if r[4] == s) for s in order}
    r4 = sum(1 for r in out if r[5] != 'scalar')
    print('prx_manifest: %d exports from %d sources (%d implemented, %d partial, %d abort; %d need R-4) -> %s' % (
        len(out), len(srcs), n['implemented'], n['partial'], n['abort'], r4, a.out))


if __name__ == '__main__':
    main()
