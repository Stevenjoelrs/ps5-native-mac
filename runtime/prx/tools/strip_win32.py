#!/usr/bin/env python3
"""Remove `_WIN32` conditional branches from AnyPS5 sources (a minimal unifdef -U_WIN32).

Only directives whose whole condition is `_WIN32` (ifdef/ifndef/defined(_WIN32)/!defined(_WIN32), also as
#elif) are resolved; every other conditional is kept verbatim, including its nesting. Usage:
  strip_win32.py FILE...   (rewrites in place, prints a summary)
"""
import re, sys

W = r'(?:defined\s*\(\s*_WIN32\s*\)|defined\s+_WIN32)'
def classify(line):
    s = line.strip()
    m = re.match(r'#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)', s)
    if not m:
        return None, None
    d, rest = m.group(1), m.group(2).strip()
    rest = re.sub(r'//.*$', '', rest).strip()
    if d == 'ifdef':
        return d, (True if rest == '_WIN32' else None)
    if d == 'ifndef':
        return d, (False if rest == '_WIN32' else None)
    if d in ('if', 'elif'):
        if re.fullmatch(W, rest): return d, True
        if re.fullmatch(r'!\s*' + W, rest): return d, False
        return d, None
    return d, None

def strip(text):
    out = []
    # stack entries: dict(kind='win'|'other', live=bool(currently emitting), win_true=bool, done=bool)
    stack = []
    def emitting():
        return all(e['emit'] for e in stack)
    for line in text.splitlines(keepends=True):
        d, val = classify(line)
        if d in ('ifdef', 'ifndef', 'if'):
            if val is None:
                if emitting(): out.append(line)
                stack.append({'kind': 'other', 'emit': True})
            else:
                # val True: condition "is win32" -> branch dropped
                stack.append({'kind': 'win', 'emit': not val, 'taken': not val})
            continue
        if d == 'elif' and stack:
            top = stack[-1]
            if top['kind'] == 'win':
                if val is None:
                    # #if _WIN32 ... #elif X: becomes #if X (only when the win branch was false)
                    top['kind'] = 'other'; top['emit'] = True
                    if emitting(): out.append(line.replace('#elif', '#if', 1))
                    top['converted'] = True
                else:
                    top['emit'] = (not val) and not top['taken']
                    top['taken'] = top['taken'] or top['emit']
                continue
            if val is not None:
                raise SystemExit('unsupported: #elif _WIN32 inside a non-_WIN32 conditional')
            if emitting_parent(stack): out.append(line)
            continue
        if d == 'else' and stack:
            top = stack[-1]
            if top['kind'] == 'win':
                top['emit'] = not top['taken']; top['taken'] = True
                continue
            if emitting_parent(stack): out.append(line)
            continue
        if d == 'endif' and stack:
            top = stack.pop()
            if top['kind'] == 'other' and emitting(): out.append(line)
            continue
        if emitting(): out.append(line)
    if stack:
        raise SystemExit('unbalanced conditionals')
    return ''.join(out)

def emitting_parent(stack):
    return all(e['emit'] for e in stack[:-1])

for path in sys.argv[1:]:
    src = open(path).read()
    res = strip(src)
    open(path, 'w').write(res)
    print('%s: %d -> %d lines' % (path, src.count('\n'), res.count('\n')))
