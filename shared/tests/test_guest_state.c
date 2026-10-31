/* Layout and helper test for shared/guest_state.h (compiled as C11 and as C++20).
 *  1. offsets match the recompiler's current RecompCtx (recomp-simd/runtime/recomp_rt.h, copied below as
 *     it was on 2026-10-14) for every field the lifter already emits;
 *  2. RFLAGS split/pack round-trips for every bit pattern class;
 *  3. difftest's dt_state converts losslessly in both directions. */
#include "../guest_state.h"
#include "../../difftest/abi/difftest_abi.h"

#include <stdio.h>
#include <string.h>

/* Snapshot of recomp-simd RecompCtx (do not edit; it documents what adoption must preserve). */
typedef struct RecompCtxSnapshot {
    uint64_t r[16];
    uint8_t cf, pf, af, zf, sf, of, df, pad_;
    uint64_t fs_base, gs_base;
    uint64_t last_pc;
    void* host_tls;
    uint32_t mxcsr;
    uint32_t pad1_;
    uint8_t ymm[16][32] __attribute__((aligned(32)));
} RecompCtxSnapshot;

#define SAME(f) (offsetof(RecompCtxSnapshot, f) == offsetof(rt_guest_state, f))
RT_GS_STATIC_ASSERT(SAME(r) && SAME(cf) && SAME(pf) && SAME(af) && SAME(zf) && SAME(sf) && SAME(of) && SAME(df),
                    "gpr/flags offsets differ from RecompCtx");
RT_GS_STATIC_ASSERT(SAME(fs_base) && SAME(gs_base) && SAME(last_pc) && SAME(host_tls) && SAME(mxcsr) && SAME(ymm),
                    "fs/gs/pc/tls/mxcsr/ymm offsets differ from RecompCtx");

static void from_dt(rt_guest_state* g, const dt_state* d) {
    rt_gs_init(g);
    memcpy(g->gpr, d->gpr, sizeof g->gpr);
    rt_gs_set_rflags(g, d->rflags);
    g->mxcsr = d->mxcsr;
    g->fcw = d->fcw;
    g->fsw = d->fsw;
    g->ftw = d->ftw;
    memcpy(g->st, d->st, sizeof g->st);
    memcpy(g->ymm, d->ymm, sizeof g->ymm);
}

static void to_dt(dt_state* d, const rt_guest_state* g) {
    memset(d, 0, sizeof *d);
    memcpy(d->gpr, g->gpr, sizeof d->gpr);
    d->rflags = rt_gs_get_rflags(g);
    d->mxcsr = g->mxcsr;
    d->fcw = g->fcw;
    d->fsw = g->fsw;
    d->ftw = g->ftw;
    memcpy(d->st, g->st, sizeof d->st);
    memcpy(d->ymm, g->ymm, sizeof d->ymm);
}

static int failures;
#define CHECK(c) do { if (!(c)) { printf("CHECK failed line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main(void) {
    rt_guest_state g;
    rt_gs_init(&g);
    CHECK(g.mxcsr == 0x1F80u && g.fcw == 0x037Fu);
    CHECK(rt_gs_get_rflags(&g) == 0x202u);

    /* RFLAGS round trip: every subset of the unpacked bits, combined with other bits. */
    const uint64_t others[] = {0x2u, 0x202u, 0x40202u, 0x200202u, 0x2u | (1u << 8)};
    for (unsigned o = 0; o < sizeof others / sizeof others[0]; ++o) {
        for (uint32_t m = 0; m < 0x1000u; ++m) {
            const uint64_t v = (m & RT_GS_UNPACKED_FLAGS) | others[o];
            rt_gs_set_rflags(&g, v);
            CHECK(rt_gs_get_rflags(&g) == v);
            CHECK(g.cf <= 1 && g.pf <= 1 && g.af <= 1 && g.zf <= 1 && g.sf <= 1 && g.df <= 1 && g.of <= 1);
            CHECK((g.rflags_other & RT_GS_UNPACKED_FLAGS) == 0);
        }
    }
    /* Bit 1 always reads as 1, even if a writer cleared it. */
    rt_gs_set_rflags(&g, 0);
    CHECK(rt_gs_get_rflags(&g) == 0x2u);
    /* The lifter writes flag bytes directly; the packed view follows. */
    rt_gs_set_rflags(&g, 0x202u);
    g.zf = 1;
    g.cf = 1;
    CHECK(rt_gs_get_rflags(&g) == (0x202u | RT_GS_ZF | RT_GS_CF));

    /* dt_state <-> rt_guest_state */
    dt_state d, back;
    memset(&d, 0, sizeof d);
    for (int i = 0; i < 16; ++i) d.gpr[i] = 0x0101010101010101ull * (uint64_t)(i + 1);
    d.rflags = 0x202u | RT_GS_CF | RT_GS_OF | RT_GS_AF;
    d.mxcsr = 0x1FA0u;
    d.fcw = 0x027Fu;
    d.fsw = 0x3800u;
    d.ftw = 0x80u;
    for (int i = 0; i < 8; ++i) d.st[i][0] = (uint8_t)(0x10 + i);
    for (int r = 0; r < 16; ++r) for (int b = 0; b < 32; ++b) d.ymm[r][b] = (uint8_t)(r * 32 + b);
    from_dt(&g, &d);
    CHECK(g.gpr[RT_GS_RSP] == d.gpr[DT_RSP] && g.r[RT_GS_R15] == d.gpr[DT_R15]);
    CHECK(g.cf == 1 && g.of == 1 && g.af == 1 && g.zf == 0);
    to_dt(&back, &g);
    CHECK(memcmp(back.gpr, d.gpr, sizeof d.gpr) == 0);
    CHECK(back.rflags == d.rflags);
    CHECK(back.mxcsr == d.mxcsr && back.fcw == d.fcw && back.fsw == d.fsw && back.ftw == d.ftw);
    CHECK(memcmp(back.st, d.st, sizeof d.st) == 0 && memcmp(back.ymm, d.ymm, sizeof d.ymm) == 0);

    printf("guest_state: size=0x%zx align=%zu, %d failure(s)\n", sizeof(rt_guest_state),
           (size_t)RT_GS_ALIGNOF(rt_guest_state), failures);
    return failures != 0;
}
