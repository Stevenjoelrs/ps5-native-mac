import random, subprocess, sys
random.seed(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
name = sys.argv[1]
import os
Q = os.environ.get("QEMU_X86_64", "qemu-x86_64")
cases = []
def add(fn, *a):
    a = list(a) + [0] * (6 - len(a)); cases.append((fn, a))
vals = [0, 1, 0x80, 0xff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x8000000000000000, 0xffffffffffffffff, 0x0123456789abcdef]
vals += [random.getrandbits(64) for _ in range(6)]
FL = [0x202, 0x203, 0xa03, 0x8d7, 0xad6]
W = {'8': 8, '16': 16, '32': 32, '64': 64, 'h': 8}
if name == 'ri':
    for op in ['rcl', 'rcr']:
        for w in ['8', '16', '32', '64', 'h'] if op == 'rcl' else ['8', '16', '32', '64']:
            m = 0x3f if w == '64' else 0x1f
            for v in vals[:10]:
                for c in list(range(0, 70)):
                    for f in random.sample(FL, 2):
                        mc = c & m
                        mask = 0x8d5 if mc <= 1 else 0x0d5
                        add(op + w, v, c, f, 0, 0, 0); add(op + w, v, c, f, 0, 1, mask)
    for op in ['shld', 'shrd']:
        for w in ['16', '32', '64']:
            wd = int(w); m = 0x3f if w == '64' else 0x1f
            for v in vals[:9]:
                for c in range(0, 70):
                    s = random.choice(vals)
                    f = random.choice(FL)
                    mc = c & m
                    if mc > wd: continue
                    mask = 0x8d5 if mc == 0 else (0x0c5 | (0x800 if mc == 1 else 0) | 1)
                    add(op + w, v, c, f, s, 0, 0); add(op + w, v, c, f, s, 1, mask)
    for fn, mask in [('shld32i31', 0xc5 | 1), ('shld32i32', 0x8d5), ('shrd64i63', 0xc5 | 1), ('shrd16i16', 0xc5 | 1), ('rcl8i9', 0x0d5), ('rcr16i17', 0x0d5), ('rcl32i32', 0x8d5), ('rcl8i1', 0x8d5), ('rcr8i1', 0x8d5)]:
        for v in vals:
            for f in FL:
                s = random.choice(vals); add(fn, v, 0, f, s, 0, 0); add(fn, v, 0, f, s, 1, mask)
    for fn in ['adcx32', 'adcx64', 'adox32', 'adox64', 'cmpxr32', 'cmpxr8h', 'cmpxr64', 'xaddr32', 'xaddself', 'sahf_', 'lahf_', 'movbe16']:
        for v in vals:
            for f in FL:
                for s in random.sample(vals, 4) + [v]:
                    cnt = random.choice(vals + [v])
                    add(fn, v, cnt, f, s, 0, 0); add(fn, v, cnt, f, s, 1, 0x8d5)
    add('popf_if'); 
    for f in [0, 0xfeff, 0x8d5, 0x4cd5, 0x7ed5]: add('popfw_', f, 0xffffffff & ~0x10000 & ~0x100)
    for f in FL: add('pushfw_', f, 0xffffffffffffffff & ~0x100)
    for fn in ['bts64', 'btr32', 'btc16', 'bt16', 'lbts64', 'lbtr32', 'lbtc16']:
        for off in [0, 1, 7, 15, 16, 31, 32, 63, 64, 255, -1, -2, -16, -17, -32, -33, -64, -65, -256, 0x1ff, -0x200, -0x8000, -0x12345]:
            for mis in [0, 2] if fn[0] != 'l' else [0]:
                add(fn, off & 0xffffffffffffffff, mis, 0, 0, off & 0xffffffffffffffff)
    for mis in [0, 8]:
        for eq in [0, 1]: add('cx8b', mis, eq)
    for e in ['enter0', 'enter1', 'enter2', 'enter3', 'enter33']: add(e)
else:
    exec(open(name + '_cases.py').read())
inp = "".join("%s %s\n" % (fn, " ".join(str(x & 0xffffffffffffffff) for x in a)) for fn, a in cases)
open(name + ".inp", "w").write(inp)
def run(cmd):
    return subprocess.run(cmd, input=inp, capture_output=True, text=True, timeout=600)
o = run([Q, "./%s.x86" % name]).stdout.split()
bad = 0
for opt in ["-O0", "-O2"]:
    r = run(["./%s%s" % (name, opt), "%s.elf" % name])
    g = r.stdout.split()
    if len(g) != len(cases): print(opt, "short output", len(g), len(cases), r.stderr[-500:])
    for i, (c, x) in enumerate(zip(cases, o)):
        y = g[i] if i < len(g) else None
        if x != y:
            bad += 1
            if bad < 40: print("MISMATCH", opt, c[0], [hex(v & 0xffffffffffffffff) for v in c[1]], "qemu", hex(int(x)) if x.isdigit() else x, "recomp", hex(int(y)) if y and y.isdigit() else y)
print(name, len(cases), "cases,", bad, "mismatches")
