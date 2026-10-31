F32 = [0, 0x80000000, 0x3f800000, 0x40400000, 0x00800000, 0x00000001, 0x807fffff, 0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x7fa00000, 0xbf800000, 0x3f000000, 0x3f7ffffe, 0x00800001, 0x4f000000, 0xcf000001, 0x5f000000]
F64 = [0, 1<<63, 0x3ff0000000000000, 0x4008000000000000, 0x0010000000000000, 1, 0x800fffffffffffff, 0x7fefffffffffffff, 0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0x7ff4000000000000, 0xbff0000000000000, 0x3fe0000000000000, 0x3810000000000000, 0x36a0000000000000, 0x47efffffe0000000, 0x43e0000000000000, 0xc3e0000000000001]
MODES = [0x1f80, 0x1fc0, 0x9f80, 0x9fc0, 0x3f80, 0x5f80, 0x7f80, 0xdfc0, 0x1fbf]
import itertools
f32fns = ['divss_', 'mulss_', 'addss_', 'addps_', 'sqrtss_', 'minss_', 'cvtss2sd_', 'cvtps2pd_', 'cvtps2dq_', 'cvtss2si_', 'comiss_', 'ucomiss_', 'cmpltss_', 'roundss_', 'fma231ss_', 'dpps_', 'haddps_', 'rcpss_', 'cvtps2ph_', 'cvtdq2ps_']
f64fns = ['divsd_', 'subsd_', 'sqrtsd_', 'maxsd_', 'cvtsd2ss_', 'cvttsd2si_', 'cmpeqsd_', 'roundsd9_', 'fma213sd_', 'addsubpd_']
for fn in f32fns:
    for m in MODES:
        for a in F32:
            for b in F32:
                c = random.choice(F32)
                add(fn, m, a, b, c, 0); add(fn, m, a, b, c, 1)
for fn in f64fns:
    for m in MODES:
        for a in F64:
            for b in F64:
                c = random.choice(F64)
                add(fn, m, a, b, c, 0); add(fn, m, a, b, c, 1)
for m in MODES:
    for v in [0, 1, 0x7fffffff, (1 << 63), (1 << 63) - 1, 0x1000001, 0xffffffffffffffff, 123456789123]:
        add('cvtsi2ss_', m, 0, v, 0, 0); add('cvtsi2ss_', m, 0, v, 0, 1)
    for h in [0x0001, 0x3c00, 0x7c01, 0x7e00, 0x8400, 0x03ff]:
        add('cvtph2ps_', m, 0, h, 0, 0); add('cvtph2ps_', m, 0, h, 0, 1)
    # packed: lane exceptions differ
    for a, b in [(0x7f800000 | (0x3f800000 << 32), 0xff800000 | (0x00000001 << 32)), (0x00000001 | (0x7fa00000 << 32), 0x3f800000 | (0x3f800000 << 32))]:
        add('addps2_', m, a, b, 0, 0); add('addps2_', m, a, b, 0, 1)
    for a, b, c in [(0x7ff0000000000000, 0, 0x0010000000000000), (1, 0x3fe0000000000000, 0x7fefffffffffffff)]:
        add('mulpd2_', m, a, b, c, 0); add('mulpd2_', m, a, b, c, 1)
