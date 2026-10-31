/* GX-FP-NATIVE (recomp_simd.c): MXCSR flags of natively computed instructions live in the host FPSR
 * until read, and a loaded MXCSR reprograms this thread's FPCR. */
uint32_t recomp_fp_ldmxcsr(uint32_t mx);
uint32_t recomp_fp_stmxcsr(uint32_t mx);
/* x87_env.inc — x87 environment/state images and XSAVE (included by recomp_x87.c only).
 * Layouts: Intel SDM Vol.1 8.1.10 (Fig. 8-9/8-10), 10.5.1 (Table 10-2, FXSAVE), 13.4-13.12
 * (XSAVE); AMD APM Vol.2 11.4.4 (FXSAVE/FXRSTOR), 11.5 (XSAVE). Guest linear address == host
 * address. Images are built in a local buffer and copied with TSO-store / load ordering.
 * AMD Zen 2 reports CPUID Fn8000_0008_EBX[2] (XSaveErPtr): FXSAVE/XSAVE always store FOP/FIP/FDP. */

static void img_put(uint64_t a, const void* src, size_t n) {
    RECOMP_FENCE_ST();
    memcpy((void*)(uintptr_t)a, src, n);
}
static void img_get(void* dst, uint64_t a, size_t n) {
    memcpy(dst, (const void*)(uintptr_t)a, n);
    RECOMP_FENCE_LD();
}
static void put16(uint8_t* b, size_t o, uint32_t v) { b[o] = (uint8_t)v; b[o + 1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* b, size_t o, uint32_t v) { for (int i = 0; i < 4; ++i) b[o + i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t* b, size_t o, uint64_t v) { for (int i = 0; i < 8; ++i) b[o + i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t* b, size_t o) { return (uint16_t)(b[o] | (b[o + 1] << 8)); }
static uint32_t get32(const uint8_t* b, size_t o) { uint32_t v = 0; for (int i = 3; i >= 0; --i) v = (v << 8) | b[o + i]; return v; }
static uint64_t get64(const uint8_t* b, size_t o) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | b[o + i]; return v; }

/* Protected-mode environment (64-bit mode uses it; selectors are 0): 32-bit = 28 bytes, 16-bit = 14. */
static size_t env_build(const RecompCtx* c, uint8_t* b, int o16) {
    const uint16_t tag = x87_full_tag(c);
    if (o16) {
        put16(b, 0, c->fcw); put16(b, 2, c->fsw); put16(b, 4, tag);
        put16(b, 6, (uint32_t)c->fip); put16(b, 8, 0); put16(b, 10, (uint32_t)c->fdp); put16(b, 12, 0);
        return 14;
    }
    put32(b, 0, c->fcw); put32(b, 4, c->fsw); put32(b, 8, tag);
    put32(b, 12, (uint32_t)c->fip);
    put32(b, 16, ((uint32_t)(c->fop & 0x7FF) << 16)); /* FPU CS = 0, opcode in bits 26:16 */
    put32(b, 20, (uint32_t)c->fdp);
    put32(b, 24, 0);                                   /* FPU DS = 0 */
    return 28;
}
static size_t env_load(RecompCtx* c, const uint8_t* b, int o16) {
    uint16_t fcw, fsw, tag;
    if (o16) {
        fcw = get16(b, 0); fsw = get16(b, 2); tag = get16(b, 4);
        c->fip = get16(b, 6); c->fdp = get16(b, 10);
    } else {
        fcw = get16(b, 0); fsw = get16(b, 4); tag = get16(b, 8);
        c->fip = get32(b, 12); c->fop = (uint16_t)((get32(b, 16) >> 16) & 0x7FF); c->fdp = get32(b, 20);
    }
    c->fcw = fcw;
    set_top(c, (fsw >> 11) & 7);  /* keep physical registers in place */
    c->fsw = fsw;
    resummarise(c); /* ES/B from the loaded flags and mask, not the image (review RC-3 #3) */
    c->ftw = x87_abridge_tag(tag);
    return o16 ? 14 : 28;
}

void x87_fnstenv(RecompCtx* c, uint64_t a, int o16) {
    uint8_t b[28];
    const size_t n = env_build(c, b, o16);
    img_put(a, b, n);
    c->fcw |= 0x3F; /* FNSTENV then masks all x87 exceptions */
}
void x87_fldenv(RecompCtx* c, uint64_t a, int o16) {
    uint8_t b[28];
    img_get(b, a, o16 ? 14 : 28);
    env_load(c, b, o16);
}
void x87_fnsave(RecompCtx* c, uint64_t a, int o16) {
    uint8_t b[28 + 80];
    const size_t n = env_build(c, b, o16);
    for (int i = 0; i < 8; ++i) memcpy(b + n + 10 * i, c->st[i], 10);
    img_put(a, b, n + 80);
    x87_fninit(c);
}
void x87_frstor(RecompCtx* c, uint64_t a, int o16) {
    uint8_t b[28 + 80];
    const size_t n = o16 ? 14 : 28;
    img_get(b, a, n + 80);
    env_load(c, b, o16);
    for (int i = 0; i < 8; ++i) { memcpy(c->st[i], b + n + 10 * i, 10); memset(c->st[i] + 10, 0, 6); }
}

#define X87_MXCSR_MASK 0x0002FFFFu /* DAZ and MM supported (AMD) */

static void fx_legacy_x87(const RecompCtx* c, uint8_t* b, int rex64) {
    put16(b, 0, c->fcw); put16(b, 2, c->fsw); b[4] = c->ftw; b[5] = 0; put16(b, 6, c->fop & 0x7FF);
    if (rex64) { put64(b, 8, c->fip); put64(b, 16, c->fdp); }
    else { put32(b, 8, (uint32_t)c->fip); put32(b, 12, 0); put32(b, 16, (uint32_t)c->fdp); put32(b, 20, 0); }
    for (int i = 0; i < 8; ++i) { memcpy(b + 32 + 16 * i, c->st[i], 10); memset(b + 32 + 16 * i + 10, 0, 6); }
}
static void fx_legacy_x87_load(RecompCtx* c, const uint8_t* b, int rex64) {
    c->fcw = get16(b, 0);
    const uint16_t fsw = get16(b, 2);
    set_top(c, (fsw >> 11) & 7);
    c->fsw = fsw;
    resummarise(c); /* FXRSTOR / XRSTOR: ES/B recomputed as for FLDENV (review RC-3 #3) */
    c->ftw = b[4];
    c->fop = get16(b, 6) & 0x7FF;
    if (rex64) { c->fip = get64(b, 8); c->fdp = get64(b, 16); }
    else { c->fip = get32(b, 8); c->fdp = get32(b, 16); }
    for (int i = 0; i < 8; ++i) { memcpy(c->st[i], b + 32 + 16 * i, 10); memset(c->st[i] + 10, 0, 6); }
}
static void fx_sse(const RecompCtx* c, uint8_t* b) {
    for (int i = 0; i < 16; ++i) memcpy(b + 160 + 16 * i, c->ymm[i], 16);
}
static void fx_sse_load(RecompCtx* c, const uint8_t* b) {
    for (int i = 0; i < 16; ++i) memcpy(c->ymm[i], b + 160 + 16 * i, 16);
}

/* FXSAVE: bytes 0..415 (416..511 are reserved/available and not written). */
void x87_fxsave(RecompCtx* c, uint64_t a, int rex64) {
    uint8_t b[416];
    fx_legacy_x87(c, b, rex64);
    put32(b, 24, recomp_fp_stmxcsr(c->mxcsr));
    put32(b, 28, X87_MXCSR_MASK);
    fx_sse(c, b);
    img_put(a, b, sizeof b);
}
int x87_fxrstor(RecompCtx* c, uint64_t a, int rex64) {
    uint8_t b[416];
    img_get(b, a, sizeof b);
    const uint32_t mx = get32(b, 24);
    if (mx & ~X87_MXCSR_MASK) return 0; /* #GP(0), nothing loaded */
    fx_legacy_x87_load(c, b, rex64);
    c->mxcsr = recomp_fp_ldmxcsr(mx);
    fx_sse_load(c, b);
    return 1;
}

/* ---- XSAVE family (XCR0 = 0x7: x87 | SSE | AVX, the PS5 OS setting; recomp_sys.c xgetbv) ---- */
#define XCR0_PS5 0x7ull
static int x87_in_init(const RecompCtx* c) {
    if (c->fcw != 0x037F || c->fsw || c->ftw || c->fop || c->fip || c->fdp) return 0;
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 10; ++j)
            if (c->st[i][j]) return 0;
    return 1;
}
static int sse_in_init(const RecompCtx* c) {
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j)
            if (c->ymm[i][j]) return 0;
    return 1;
}
static int avx_in_init(const RecompCtx* c) {
    for (int i = 0; i < 16; ++i)
        for (int j = 16; j < 32; ++j)
            if (c->ymm[i][j]) return 0;
    return 1;
}
/* XINUSE as XGETBV(ECX=1) reports it: a component is "in use" unless it is in its init state. */
uint64_t x87_xinuse(const RecompCtx* c) {
    return (uint64_t)!x87_in_init(c) | ((uint64_t)!sse_in_init(c) << 1) | ((uint64_t)!avx_in_init(c) << 2);
}

/* Extended-region layout (SDM Vol.1 13.4.3). Components 0 and 1 live in the legacy region; component i >= 2
 * sits at its standard offset CPUID.(0DH,i).EBX, or in the compacted form at 576 + the sizes of the
 * components 2 <= j < i set in XCOMP_BV (no 64-byte alignment bit: CPUID.(0DH,i).ECX[1] = 0 for AVX).
 * XCR0 = 0x7, so only component 2 (AVX: 256 bytes at standard offset 576) exists. */
#define XSAVE_AVX_SIZE 256u
static const uint32_t xsave_comp_size[3] = {0, 0, XSAVE_AVX_SIZE};
static uint64_t xsave_compacted_off(uint64_t comp_mask, int comp) {
    uint64_t off = 576;
    for (int j = 2; j < comp; ++j)
        if ((comp_mask >> j) & 1) off += xsave_comp_size[j];
    return off;
}

/* XSAVE / XSAVEOPT (standard form) and XSAVEC (compacted form). rfbm = EDX:EAX & XCR0.
 * The caller has checked 64-byte alignment. None of them checks FSW.ES (no #MF).
 *   standard (SDM XSAVE Operation): x87 if RFBM[0], XMM if RFBM[1], MXCSR + MXCSR_MASK if RFBM[1] | RFBM[2],
 *     AVX if RFBM[2]; XSTATE_BV := (old & ~RFBM) | (XINUSE & RFBM); the rest of the header is untouched.
 *   compacted (SDM XSAVEC Operation): TO_BE_SAVED = RFBM & XINUSE, plus bit 1 when RFBM[1] and MXCSR != 1F80H
 *     (XINUSE[1] ignores MXCSR); x87 if TO_BE_SAVED[0]; XMM + MXCSR + MXCSR_MASK only if TO_BE_SAVED[1]
 *     (RFBM[2] alone does not save MXCSR); AVX at its compacted offset if TO_BE_SAVED[2];
 *     XSTATE_BV := TO_BE_SAVED, XCOMP_BV := RFBM | 2^63, and no other header byte is written.
 * XSAVEOPT is lifted as XSAVE (architecturally permitted: it may skip init/unmodified components, and
 * writing them is a valid outcome since XSTATE_BV records which are in use). */
void x87_xsave(RecompCtx* c, uint64_t a, uint64_t rfbm, int compact) {
    rfbm &= XCR0_PS5;
    const uint64_t inuse = x87_xinuse(c);
    uint8_t leg[512], hdr[16], avx[XSAVE_AVX_SIZE];
    img_get(leg, a, 512);  /* untouched bytes of the legacy region keep their contents */
    uint64_t save, mx_save;
    if (compact) {
        save = rfbm & inuse;
        if ((rfbm & 2) && recomp_fp_stmxcsr(c->mxcsr) != 0x1F80u) save |= 2;
        mx_save = save & 2;
        put64(hdr, 0, save);
        put64(hdr, 8, (1ull << 63) | rfbm);
    } else {
        save = rfbm;
        mx_save = rfbm & 6;
        img_get(hdr, a + 512, 8);
        put64(hdr, 0, (get64(hdr, 0) & ~rfbm) | (rfbm & inuse));
    }
    if (save & 1) fx_legacy_x87(c, leg, 1);
    if (mx_save) { put32(leg, 24, recomp_fp_stmxcsr(c->mxcsr)); put32(leg, 28, X87_MXCSR_MASK); }
    if (save & 2) fx_sse(c, leg);
    img_put(a, leg, 512);
    img_put(a + 512, hdr, compact ? 16 : 8);
    if (save & 4) {
        for (int i = 0; i < 16; ++i) memcpy(avx + 16 * i, c->ymm[i] + 16, 16);
        img_put(a + (compact ? xsave_compacted_off(rfbm, 2) : 576), avx, sizeof avx);
    }
}
/* XRSTOR (standard or compacted, chosen by XCOMP_BV[63]; SDM XRSTOR Operation). Returns 0 for #GP before
 * any state change: header checks, then reserved MXCSR bits, but only when MXCSR would be loaded.
 *   standard: TO_BE_RESTORED = RFBM & XSTATE_BV, TO_BE_INITIALIZED = RFBM & ~XSTATE_BV; MXCSR loaded from the
 *     image if RFBM[1] | RFBM[2]; XMM init does not touch MXCSR.
 *   compacted: FORMAT = XCOMP_BV[62:0]; TO_BE_RESTORED = FORMAT & RFBM & XSTATE_BV; TO_BE_INITIALIZED =
 *     (RFBM & ~XSTATE_BV) | (RFBM & ~FORMAT); restoring SSE loads XMM and MXCSR, initialising SSE zeroes
 *     XMM and sets MXCSR := 1F80H; RFBM[2] alone leaves MXCSR alone; AVX is read at its compacted offset. */
int x87_xrstor(RecompCtx* c, uint64_t a, uint64_t rfbm) {
    rfbm &= XCR0_PS5;
    uint8_t leg[512], hdr[64], avx[XSAVE_AVX_SIZE];
    img_get(hdr, a + 512, 64);
    const uint64_t xstate_bv = get64(hdr, 0), xcomp_bv = get64(hdr, 8);
    const int compact = (int)(xcomp_bv >> 63);
    const uint64_t format = xcomp_bv & ~(1ull << 63);
    uint64_t restore, init;
    if (compact) {
        if (format & ~XCR0_PS5) return 0;
        if (xstate_bv & ~format) return 0;
        for (int i = 16; i < 64; ++i) if (hdr[i]) return 0;
        restore = format & rfbm & xstate_bv;
        init = (rfbm & ~xstate_bv) | (rfbm & ~format);
    } else {
        if (xstate_bv & ~XCR0_PS5) return 0;
        for (int i = 8; i < 24; ++i) if (hdr[i]) return 0;
        restore = rfbm & xstate_bv;
        init = rfbm & ~xstate_bv;
    }
    img_get(leg, a, 512);
    const uint32_t mx = get32(leg, 24);
    const int mx_load = compact ? (int)((restore >> 1) & 1) : (rfbm & 6) != 0;
    if (mx_load && (mx & ~X87_MXCSR_MASK)) return 0;
    if (restore & 4) img_get(avx, a + (compact ? xsave_compacted_off(format, 2) : 576), sizeof avx);
    if (restore & 1) fx_legacy_x87_load(c, leg, 1);
    else if (init & 1) {
        set_top(c, 0);
        c->fcw = 0x037F; c->fsw = 0; c->ftw = 0; c->fop = 0; c->fip = 0; c->fdp = 0;
        memset(c->st, 0, sizeof c->st);
    }
    if (mx_load) c->mxcsr = mx;
    if (restore & 2) fx_sse_load(c, leg);
    else if (init & 2) {
        for (int i = 0; i < 16; ++i) memset(c->ymm[i], 0, 16);
        if (compact) c->mxcsr = 0x1F80u;
    }
    if (restore & 4) for (int i = 0; i < 16; ++i) memcpy(c->ymm[i] + 16, avx + 16 * i, 16);
    else if (init & 4) for (int i = 0; i < 16; ++i) memset(c->ymm[i] + 16, 0, 16);
    if (mx_load || (init & 2)) (void)recomp_fp_ldmxcsr(c->mxcsr);
    return 1;
}
