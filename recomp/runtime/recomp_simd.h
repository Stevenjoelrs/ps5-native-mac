/* recomp_simd.h — x86 SSE..SSE4.2 / AVX / AVX2 / FMA3 / F16C semantics for recompiled code.
 *
 * Every guest vector instruction is lifted (src/LiftSimd.cpp) to calls of the helpers below on
 * 128-bit values (RV). 256-bit AVX operations are two 128-bit operations; cross-lane ones have
 * their own helpers. The helpers implement exact x86 semantics, not ARM ones:
 *   - NaN propagation: SSE/AVX rule (SDM Vol.1 Table 4-7): if the first source is NaN return it
 *     quieted, else the second source quieted. FMA: first NaN in arithmetic order X, Y, Z of X*Y+Z.
 *   - Invalid operations produce the x86 default NaN (0xFFC00000 / 0xFFF8000000000000), not
 *     ARM's positive default NaN.
 *   - min/max are compare+select ((a<b)?a:b), returning the 2nd operand for NaNs and ±0 ties.
 *   - float->int conversions give "integer indefinite" (0x80000000 / 0x8000000000000000) on NaN
 *     or overflow (ARM saturates).
 *   - MXCSR: the guest MXCSR lives in a local (`mx`). RC (rounding), FTZ and DAZ are applied in
 *     software: the common case (RN, no FTZ/DAZ) is inline; any other mode takes the out-of-line
 *     slow path in recomp_simd.c (compiled with FENV_ACCESS), which applies DAZ to inputs, rounds
 *     with the guest mode and flushes tiny results with x86's tininess-after-rounding rule.
 *     Exception-status flags (MXCSR bits 0..5) are computed per instruction and unmasked exceptions
 *     raise #XM (see "MXCSR exception flags" below).
 *   - GX-FP-NATIVE (default on FEAT_AFP hosts, APS5_FP_EXACT=1 disables): the above is the exact
 *     path. In round-to-nearest with every exception masked each FP helper is the host instruction
 *     instead, on a per-thread FPCR programmed from MXCSR (AH=1, FIZ=DAZ, FZ=FTZ), which gives the
 *     same results; flags then come lazily from FPSR (see "GX-FP-NATIVE" below).
 * Generated code must not be compiled with -ffast-math; FP contraction is disabled below.
 */
#ifndef RECOMP_SIMD_H
#define RECOMP_SIMD_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#pragma STDC FP_CONTRACT OFF
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t RV __attribute__((vector_size(16)));
typedef union RVu {
    uint8_t u8[16]; int8_t i8[16]; uint16_t u16[8]; int16_t i16[8];
    uint32_t u32[4]; int32_t i32[4]; uint64_t u64[2]; int64_t i64[2];
    float f32[4]; double f64[2];
} RVu;

#define XS static inline
XS RVu U(RV v) { RVu u; memcpy(&u, &v, 16); return u; }
XS RV V(RVu u) { RV v; memcpy(&v, &u, 16); return v; }
XS RV VZERO(void) { RVu z; memset(&z, 0, 16); return V(z); }
XS RV VONES(void) { RVu z; memset(&z, 0xff, 16); return V(z); }

/* ---- context + guest memory -------------------------------------------------------------- */
XS RV VLDC(const uint8_t* p) { RV v; memcpy(&v, p, 16); return v; }
XS void VSTC(uint8_t* p, RV v) { memcpy(p, &v, 16); }

#define RECOMP_DEF_VMEM(n)                                                                              \
    XS RV VLD##n(uint64_t a) { RVu u; memset(&u, 0, 16); memcpy(&u, (const void*)(uintptr_t)a, n); RECOMP_FENCE_LD(); return V(u); } \
    XS RV SVLD##n(uint64_t a) { RVu u; memset(&u, 0, 16); memcpy(&u, (const void*)(uintptr_t)a, n); return V(u); }              \
    XS void VST##n(uint64_t a, RV v) { RVu u = U(v); RECOMP_FENCE_ST(); memcpy((void*)(uintptr_t)a, &u, n); }                  \
    XS void SVST##n(uint64_t a, RV v) { RVu u = U(v); memcpy((void*)(uintptr_t)a, &u, n); }
RECOMP_DEF_VMEM(1)
RECOMP_DEF_VMEM(2)
RECOMP_DEF_VMEM(4)
RECOMP_DEF_VMEM(8)
RECOMP_DEF_VMEM(16)

/* ---- GPR <-> vector ---------------------------------------------------------------------- */
XS RV VFROM64(uint64_t x) { RVu r; memset(&r, 0, 16); r.u64[0] = x; return V(r); }
XS RV VFROM32(uint64_t x) { RVu r; memset(&r, 0, 16); r.u32[0] = (uint32_t)x; return V(r); }
XS uint64_t VLO64(RV v) { return U(v).u64[0]; }
XS uint64_t VLO32(RV v) { return U(v).u32[0]; }
XS RV VHI2LO(RV v) { RVu a = U(v), r; r.u64[0] = a.u64[1]; r.u64[1] = 0; return V(r); }       /* bytes 8..15 -> 0..7 */
XS RV VCAT64(RV lo, RV hi) { RVu a = U(lo), b = U(hi), r; r.u64[0] = a.u64[0]; r.u64[1] = b.u64[0]; return V(r); }
XS RV VSRLB(RV v, int n) { RVu a = U(v), r; for (int i = 0; i < 16; ++i) r.u8[i] = i + n < 16 ? a.u8[i + n] : 0; return V(r); }
XS RV VMOVQ(RV v) { RVu a = U(v), r; r.u64[0] = a.u64[0]; r.u64[1] = 0; return V(r); }       /* movq xmm,xmm */

/* ---- scalar bit helpers ------------------------------------------------------------------ */
XS uint32_t F2U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
XS float U2F(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
XS uint64_t D2U(double f) { uint64_t u; memcpy(&u, &f, 8); return u; }
XS double U2D(uint64_t u) { double f; memcpy(&f, &u, 8); return f; }
#define XNANF 0xFFC00000u
#define XNAND 0xFFF8000000000000ull
#define MX_DAZ 0x0040u
#define MX_FTZ 0x8000u
#define MX_RC(mx) (((mx) >> 13) & 3u)
XS float qnf(float x) { return U2F(F2U(x) | 0x00400000u); }
XS double qnd(double x) { return U2D(D2U(x) | 0x0008000000000000ull); }
XS int isdenf(float x) { return (F2U(x) & 0x7f800000u) == 0 && (F2U(x) & 0x7fffffu) != 0; }
XS int isdend(double x) { return (D2U(x) & 0x7ff0000000000000ull) == 0 && (D2U(x) & 0xfffffffffffffull) != 0; }
XS float dazf(uint32_t mx, float x) { return ((mx & MX_DAZ) && isdenf(x)) ? U2F(F2U(x) & 0x80000000u) : x; }
XS double dazd(uint32_t mx, double x) { return ((mx & MX_DAZ) && isdend(x)) ? U2D(D2U(x) & 0x8000000000000000ull) : x; }
/* ---- MXCSR exception flags (item RC-SIMD-MXCSR-FLAGS) ------------------------------------
 * Every FP helper takes the guest MXCSR by value (`mx`, rounding/FTZ/DAZ/masks/sticky bits) and a
 * pointer to the per-instruction flag accumulator `fl`, into which it ORs the x86 exception flags
 * (IE DE ZE OE UE PE, MXCSR bits 0..5) its lanes raise. The lifted instruction then commits `fl`
 * (recomp_simd_commit in LiftSimd.cpp): unmasked flags raise #XM precisely (destination unchanged,
 * MXCSR updated with the flags the SDM says are recorded), otherwise mx |= fl.
 * Exactness with a cheap common case ("lazy" in two ways):
 *   - Fast path only in the default mode (RN, FTZ=0, DAZ=0, every exception masked) and only when no
 *     input is a NaN/inf/denormal and the result is a normal number comfortably inside the range (or
 *     an exact zero). Then the only possible flag is PE, and inexactness is detected with an exact
 *     error term (TwoSum, FMA residual) -- and skipped altogether once PE is already sticky in mx,
 *     because ORing it again changes nothing (PE is masked in the fast path, so no #XM can depend
 *     on it). Real FP code sets PE early, after which the fast path costs one exponent check per lane.
 *   - Everything else goes out of line (recomp_simd.c) and is computed with the host FP environment
 *     under the guest rounding mode, plus x86 rules the host does not have: tininess after rounding,
 *     FTZ/DAZ, DE, precedence (IE > ZE > DE for pre-computation exceptions), integer indefinite.
 * Flags are data flow (no host FPSR is read in recompiled code), so compiler optimisation of
 * recompiled code cannot lose or invent them. */
#define MXF_IE 0x01u
#define MXF_DE 0x02u
#define MXF_ZE 0x04u
#define MXF_OE 0x08u
#define MXF_UE 0x10u
#define MXF_PE 0x20u
#define MXF_PRE (MXF_IE | MXF_DE | MXF_ZE)
/* Not a fast-path mode: every FP op takes the exact slow path. Fast-path modes are round-to-nearest with
 * every exception masked, FTZ and DAZ either way (GX/RC-FP-FTZDAZ-INLINE). FTZ and DAZ cannot change an
 * operation the inline fast path accepts: it only runs on operands that are normal or zero (f_ok/d_ok,
 * so DAZ has nothing to rewrite and DE cannot arise) and only keeps results with a normal exponent or an
 * exact zero (f_er/d_er, so FTZ has nothing to flush and UE cannot arise); everything else still goes to
 * recomp_simd.c, which applies FTZ/DAZ exactly. Wwise's audio renderer in SH:TSM runs with FTZ|DAZ, and
 * the old mask sent every one of its FP ops out of line. Build with -DRECOMP_NO_FTZ_INLINE for the old
 * default-mode-only behaviour (A/B, bisecting). Tests: recomp/tests/ftz_daz_inline_test.c. */
#ifdef RECOMP_NO_FTZ_INLINE
#define MX_SLOW(mx) __builtin_expect(((mx) & 0xFFC0u) != 0x1F80u, 0)
#else
#define MX_SLOW(mx) __builtin_expect(((mx) & 0x7F80u) != 0x1F80u, 0)
#endif
/* PE must still be detected: it is not yet sticky (the fast path only runs with PE masked). */
#define MX_NEEDPE(mx) (((mx) & MXF_PE) == 0)
XS int issnf(float x) { return (F2U(x) & 0x7fc00000u) == 0x7f800000u && (F2U(x) & 0x3fffffu); }
XS int issnd(double x) { return (D2U(x) & 0x7ff8000000000000ull) == 0x7ff0000000000000ull && (D2U(x) & 0x7ffffffffffffull); }
XS uint32_t fexpf_(float x) { return (F2U(x) >> 23) & 0xffu; }
XS uint32_t fexpd_(double x) { return (uint32_t)(D2U(x) >> 52) & 0x7ffu; }
/* finite and not denormal (zero allowed) */
XS int f_ok(float x) { uint32_t e = fexpf_(x); return e != 0xffu && (e != 0 || (F2U(x) << 1) == 0); }
XS int d_ok(double x) { uint32_t e = fexpd_(x); return e != 0x7ffu && (e != 0 || (D2U(x) << 1) == 0); }
/* exponent field in [lo, hi] */
XS int f_er(float x, uint32_t lo, uint32_t hi) { return fexpf_(x) - lo <= hi - lo; }
XS int d_er(double x, uint32_t lo, uint32_t hi) { return fexpd_(x) - lo <= hi - lo; }
XS float nan2f(uint32_t* fl, float a, float b) {
    if (issnf(a) || issnf(b)) *fl |= MXF_IE;
    return a != a ? qnf(a) : qnf(b);
}
XS double nan2d(uint32_t* fl, double a, double b) {
    if (issnd(a) || issnd(b)) *fl |= MXF_IE;
    return a != a ? qnd(a) : qnd(b);
}

/* ---- slow path (recomp_simd.c) ----------------------------------------------------------- */
enum { RF_ADD, RF_SUB, RF_MUL, RF_DIV, RF_SQRT, RF_FMA };
/* Exact x86 result + flags for non-NaN operands (NaNs are handled inline). FMA: a*b+c. */
float recomp_f32_op(int op, uint32_t mx, uint32_t* fl, float a, float b, float c);
double recomp_f64_op(int op, uint32_t mx, uint32_t* fl, double a, double b, double c);
float recomp_d2f_op(uint32_t mx, uint32_t* fl, double a);
float recomp_i2f_op(uint32_t mx, uint32_t* fl, int64_t v);
double recomp_i2d_op(uint32_t mx, uint32_t* fl, int64_t v);

/* ---- scalar FP semantics ------------------------------------------------------------------ */
XS float xf_add(uint32_t mx, uint32_t* fl, float a, float b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2f(fl, a, b);
    if (MX_SLOW(mx) || !f_ok(a) || !f_ok(b)) return recomp_f32_op(RF_ADD, mx, fl, a, b, 0);
    float r = a + b;
    if (!f_er(r, 2, 254) && r != 0) return recomp_f32_op(RF_ADD, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx)) { float z = r - a, e = (a - (r - z)) + (b - z); if (e != 0) *fl |= MXF_PE; }  /* TwoSum */
    return r;
}
XS float xf_sub(uint32_t mx, uint32_t* fl, float a, float b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2f(fl, a, b);
    if (MX_SLOW(mx) || !f_ok(a) || !f_ok(b)) return recomp_f32_op(RF_SUB, mx, fl, a, b, 0);
    float r = a - b;
    if (!f_er(r, 2, 254) && r != 0) return recomp_f32_op(RF_SUB, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx)) { float nb = -b, z = r - a, e = (a - (r - z)) + (nb - z); if (e != 0) *fl |= MXF_PE; }
    return r;
}
/* mul/div/sqrt fast path: the exact residual (FMA) must not underflow, so the result (mul) or the
 * dividend/radicand (div/sqrt) must have an exponent field >= 25 (|x| >= 2^-102). */
XS float xf_mul(uint32_t mx, uint32_t* fl, float a, float b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2f(fl, a, b);
    if (MX_SLOW(mx) || !f_ok(a) || !f_ok(b)) return recomp_f32_op(RF_MUL, mx, fl, a, b, 0);
    float r = a * b;
    if (r == 0) { if (a == 0 || b == 0) return r; return recomp_f32_op(RF_MUL, mx, fl, a, b, 0); }
    if (!f_er(r, 25, 254)) return recomp_f32_op(RF_MUL, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx) && __builtin_fmaf(a, b, -r) != 0) *fl |= MXF_PE;
    return r;
}
XS float xf_div(uint32_t mx, uint32_t* fl, float a, float b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2f(fl, a, b);
    if (MX_SLOW(mx) || !f_ok(a) || !f_ok(b) || b == 0) return recomp_f32_op(RF_DIV, mx, fl, a, b, 0);
    if (a == 0) return a / b;
    float r = a / b;
    if (!f_er(a, 25, 253) || !f_er(r, 2, 254)) return recomp_f32_op(RF_DIV, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx) && __builtin_fmaf(-r, b, a) != 0) *fl |= MXF_PE;
    return r;
}
XS float xf_sqrt(uint32_t mx, uint32_t* fl, float b) {
    if (__builtin_expect(b != b, 0)) return nan2f(fl, b, b);
    if (b == 0 && !MX_SLOW(mx)) return b;
    if (MX_SLOW(mx) || b < 0 || !f_er(b, 25, 254)) return recomp_f32_op(RF_SQRT, mx, fl, 0, b, 0);
    float r = __builtin_sqrtf(b);
    if (MX_NEEDPE(mx) && __builtin_fmaf(-r, r, b) != 0) *fl |= MXF_PE;
    return r;
}
XS double xd_add(uint32_t mx, uint32_t* fl, double a, double b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2d(fl, a, b);
    if (MX_SLOW(mx) || !d_ok(a) || !d_ok(b)) return recomp_f64_op(RF_ADD, mx, fl, a, b, 0);
    double r = a + b;
    if (!d_er(r, 2, 2046) && r != 0) return recomp_f64_op(RF_ADD, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx)) { double z = r - a, e = (a - (r - z)) + (b - z); if (e != 0) *fl |= MXF_PE; }
    return r;
}
XS double xd_sub(uint32_t mx, uint32_t* fl, double a, double b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2d(fl, a, b);
    if (MX_SLOW(mx) || !d_ok(a) || !d_ok(b)) return recomp_f64_op(RF_SUB, mx, fl, a, b, 0);
    double r = a - b;
    if (!d_er(r, 2, 2046) && r != 0) return recomp_f64_op(RF_SUB, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx)) { double nb = -b, z = r - a, e = (a - (r - z)) + (nb - z); if (e != 0) *fl |= MXF_PE; }
    return r;
}
/* f64 residuals: exponent field >= 108 (|x| >= 2^-915) keeps a - r*b and a*b - r representable. */
XS double xd_mul(uint32_t mx, uint32_t* fl, double a, double b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2d(fl, a, b);
    if (MX_SLOW(mx) || !d_ok(a) || !d_ok(b)) return recomp_f64_op(RF_MUL, mx, fl, a, b, 0);
    double r = a * b;
    if (r == 0) { if (a == 0 || b == 0) return r; return recomp_f64_op(RF_MUL, mx, fl, a, b, 0); }
    if (!d_er(r, 108, 2046)) return recomp_f64_op(RF_MUL, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx) && __builtin_fma(a, b, -r) != 0) *fl |= MXF_PE;
    return r;
}
XS double xd_div(uint32_t mx, uint32_t* fl, double a, double b) {
    if (__builtin_expect(a != a || b != b, 0)) return nan2d(fl, a, b);
    if (MX_SLOW(mx) || !d_ok(a) || !d_ok(b) || b == 0) return recomp_f64_op(RF_DIV, mx, fl, a, b, 0);
    if (a == 0) return a / b;
    double r = a / b;
    if (!d_er(a, 108, 2045) || !d_er(r, 2, 2046)) return recomp_f64_op(RF_DIV, mx, fl, a, b, 0);
    if (MX_NEEDPE(mx) && __builtin_fma(-r, b, a) != 0) *fl |= MXF_PE;
    return r;
}
XS double xd_sqrt(uint32_t mx, uint32_t* fl, double b) {
    if (__builtin_expect(b != b, 0)) return nan2d(fl, b, b);
    if (b == 0 && !MX_SLOW(mx)) return b;
    if (MX_SLOW(mx) || b < 0 || !d_er(b, 108, 2046)) return recomp_f64_op(RF_SQRT, mx, fl, 0, b, 0);
    double r = __builtin_sqrt(b);
    if (MX_NEEDPE(mx) && __builtin_fma(-r, r, b) != 0) *fl |= MXF_PE;
    return r;
}
/* MIN/MAX: dest = (a < b) ? a : b — second operand on NaN or equal (incl. ±0); SNaN not quieted.
 * IE for any NaN operand (QNaN too), else DE for a denormal operand when DAZ=0. DAZ affects the
 * comparison only; the selected operand is returned unmodified (as QEMU and the difftest SDM model
 * do; not yet confirmed on Zen 2 silicon — item RC-SIMD-SSE2 notes). */
XS void xf_cmpflags(uint32_t mx, uint32_t* fl, float a, float b, int qnan_ie) {
    if (__builtin_expect(f_ok(a) && f_ok(b), 1)) return;
    if (a != a || b != b) { if (qnan_ie || issnf(a) || issnf(b)) *fl |= MXF_IE; return; }
    if (!(mx & MX_DAZ) && (isdenf(a) || isdenf(b))) *fl |= MXF_DE;
}
XS void xd_cmpflags(uint32_t mx, uint32_t* fl, double a, double b, int qnan_ie) {
    if (__builtin_expect(d_ok(a) && d_ok(b), 1)) return;
    if (a != a || b != b) { if (qnan_ie || issnd(a) || issnd(b)) *fl |= MXF_IE; return; }
    if (!(mx & MX_DAZ) && (isdend(a) || isdend(b))) *fl |= MXF_DE;
}
XS float xf_min(uint32_t mx, uint32_t* fl, float a, float b) { xf_cmpflags(mx, fl, a, b, 1); return dazf(mx, a) < dazf(mx, b) ? a : b; }
XS float xf_max(uint32_t mx, uint32_t* fl, float a, float b) { xf_cmpflags(mx, fl, a, b, 1); return dazf(mx, a) > dazf(mx, b) ? a : b; }
XS double xd_min(uint32_t mx, uint32_t* fl, double a, double b) { xd_cmpflags(mx, fl, a, b, 1); return dazd(mx, a) < dazd(mx, b) ? a : b; }
XS double xd_max(uint32_t mx, uint32_t* fl, double a, double b) { xd_cmpflags(mx, fl, a, b, 1); return dazd(mx, a) > dazd(mx, b) ? a : b; }
/* RCP/RSQRT: architecturally approximate (|rel err| <= 1.5*2^-12); AMD and Intel differ bitwise.
 * We return the correctly rounded value (deterministic, within spec), with the architectural
 * special cases: ±0 and denormal inputs -> ±inf, NaN -> quiet NaN, rsqrt(<0) -> default NaN,
 * rcp results in the denormal range flushed to ±0. MXCSR is ignored and no flag is raised (as on
 * hardware). */
XS float xf_rcp(float b) {
    if (b != b) return qnf(b);
    if (isdenf(b) || b == 0) return U2F((F2U(b) & 0x80000000u) | 0x7f800000u);
    float r = 1.0f / b;
    if (isdenf(r)) r = U2F(F2U(r) & 0x80000000u);
    return r;
}
XS float xf_rsqrt(float b) {
    if (b != b) return qnf(b);
    if (isdenf(b) || b == 0) return U2F((F2U(b) & 0x80000000u) | 0x7f800000u);
    if (b < 0) return U2F(XNANF);
    return 1.0f / __builtin_sqrtf(b);
}
/* FMA: o1,o2,o3 are the instruction operands in encoding order; form picks the multiplicands and
 * addend: 132: o1*o3+o2, 213: o2*o1+o3, 231: o2*o3+o1. NaN priority follows the arithmetic order
 * X, Y, Z of X*Y+Z (Intel "Floating-Point Reference Sheet", FMA NaN table; SDM Vol.1 14.5.2). negp
 * negates the product, nega the addend (fmsub: nega; fnmadd: negp; fnmsub: both).
 * Flags: IE for an SNaN operand; inf*0 + QNaN returns the QNaN addend WITHOUT IE (SDM Vol.1 14.5.2,
 * "FMA numeric behavior": invalid only for an SNaN input in that case; IEEE 754-2008 7.2 leaves it
 * implementation-defined; qemu >= 10.0 does the same). Non-NaN inf*0 / inf-inf are IE in the slow
 * path; otherwise the usual arithmetic flags of the fused result. */
XS float xf_fma(uint32_t mx, uint32_t* fl, float o1, float o2, float o3, int form, int negp, int nega) {
    float m1 = form == 132 ? o1 : o2, m2 = form == 213 ? o1 : o3, ad = form == 132 ? o2 : form == 213 ? o3 : o1;
    if (__builtin_expect(m1 != m1 || m2 != m2 || ad != ad, 0)) {
        if (issnf(m1) || issnf(m2) || issnf(ad)) *fl |= MXF_IE;
        return m1 != m1 ? qnf(m1) : m2 != m2 ? qnf(m2) : qnf(ad);  /* sign unchanged */
    }
    if (negp) m1 = -m1;
    if (nega) ad = -ad;
    if (MX_SLOW(mx) || !f_ok(m1) || !f_ok(m2) || !f_ok(ad)) return recomp_f32_op(RF_FMA, mx, fl, m1, m2, ad);
    float r = __builtin_fmaf(m1, m2, ad);
    /* exact check in double: the product is exact, TwoSum(P, c) = S + e exactly */
    double P = (double)m1 * (double)m2, C = ad, S = P + C, z = S - P, e = (P - (S - z)) + (C - z);
    if (r == 0) { if (S == 0 && e == 0) return r; return recomp_f32_op(RF_FMA, mx, fl, m1, m2, ad); }
    if (!f_er(r, 2, 254)) return recomp_f32_op(RF_FMA, mx, fl, m1, m2, ad);
    if (MX_NEEDPE(mx) && !(S == (double)r && e == 0)) *fl |= MXF_PE;
    return r;
}
/* f64 FMA has no wider type for an inline exactness check: once PE is sticky the fast path needs
 * none; before that the slow path computes the flags. */
XS double xd_fma(uint32_t mx, uint32_t* fl, double o1, double o2, double o3, int form, int negp, int nega) {
    double m1 = form == 132 ? o1 : o2, m2 = form == 213 ? o1 : o3, ad = form == 132 ? o2 : form == 213 ? o3 : o1;
    if (__builtin_expect(m1 != m1 || m2 != m2 || ad != ad, 0)) {
        if (issnd(m1) || issnd(m2) || issnd(ad)) *fl |= MXF_IE;
        return m1 != m1 ? qnd(m1) : m2 != m2 ? qnd(m2) : qnd(ad);
    }
    if (negp) m1 = -m1;
    if (nega) ad = -ad;
    if (MX_SLOW(mx) || MX_NEEDPE(mx) || !d_ok(m1) || !d_ok(m2) || !d_ok(ad)) return recomp_f64_op(RF_FMA, mx, fl, m1, m2, ad);
    double r = __builtin_fma(m1, m2, ad);
    if (!d_er(r, 2, 2046)) return recomp_f64_op(RF_FMA, mx, fl, m1, m2, ad);  /* zero/tiny/overflow: exact flags */
    return r;
}
/* Comparison predicate 0..31 (CMPPS imm8; SSE uses 0..7). Signalling predicates raise IE on a
 * QNaN operand too, quiet ones only on an SNaN; DE for a denormal operand (DAZ=0) when no NaN. */
XS int xcmp(int p, int lt, int eq, int gt, int un) {
    switch (p & 15) {
        case 0: return eq; case 1: return lt; case 2: return lt || eq; case 3: return un;
        case 4: return !eq; case 5: return !lt; case 6: return !(lt || eq); case 7: return !un;
        case 8: return eq || un; case 9: return lt || un; case 10: return !gt; case 11: return 0;
        case 12: return !eq && !un; case 13: return gt || eq; case 14: return gt; default: return 1;
    }
}
/* signalling predicates of the 32-entry VEX table: 1 2 5 6 9 10 13 14 16 19 20 23 24 27 28 31 */
XS int xcmp_signals(int p) { return (int)((0x99996666u >> (p & 31)) & 1u); }
XS int xf_cmp(uint32_t mx, uint32_t* fl, float a, float b, int p) {
    xf_cmpflags(mx, fl, a, b, xcmp_signals(p));
    a = dazf(mx, a); b = dazf(mx, b);
    return xcmp(p, a < b, a == b, a > b, a != a || b != b);
}
XS int xd_cmp(uint32_t mx, uint32_t* fl, double a, double b, int p) {
    xd_cmpflags(mx, fl, a, b, xcmp_signals(p));
    a = dazd(mx, a); b = dazd(mx, b);
    return xcmp(p, a < b, a == b, a > b, a != a || b != b);
}

/* Rounding to integral value with an explicit x86 rounding control (0 RN, 1 RD, 2 RU, 3 RZ). */
XS float xf_rndi(float x, unsigned rc) { return rc == 0 ? __builtin_rintf(x) : rc == 1 ? __builtin_floorf(x) : rc == 2 ? __builtin_ceilf(x) : __builtin_truncf(x); }
XS double xd_rndi(double x, unsigned rc) { return rc == 0 ? __builtin_rint(x) : rc == 1 ? __builtin_floor(x) : rc == 2 ? __builtin_ceil(x) : __builtin_trunc(x); }
/* float -> integer with integer-indefinite and IE on NaN/overflow, PE when rounding changed the
 * value. trunc=1: cvtt* forms. No DE (SDM: CVT*2SI/CVT*2DQ raise Invalid and Precision only). */
XS uint32_t xf_toi32(uint32_t mx, uint32_t* fl, float x, int trunc) {
    x = dazf(mx, x);
    if (x != x) { *fl |= MXF_IE; return 0x80000000u; }
    float r = xf_rndi(x, trunc ? 3 : MX_RC(mx));
    if (!(r >= -2147483648.0f && r < 2147483648.0f)) { *fl |= MXF_IE; return 0x80000000u; }
    if (r != x) *fl |= MXF_PE;
    return (uint32_t)(int32_t)r;
}
XS uint64_t xf_toi64(uint32_t mx, uint32_t* fl, float x, int trunc) {
    x = dazf(mx, x);
    if (x != x) { *fl |= MXF_IE; return 0x8000000000000000ull; }
    float r = xf_rndi(x, trunc ? 3 : MX_RC(mx));
    if (!(r >= -9223372036854775808.0f && r < 9223372036854775808.0f)) { *fl |= MXF_IE; return 0x8000000000000000ull; }
    if (r != x) *fl |= MXF_PE;
    return (uint64_t)(int64_t)r;
}
XS uint32_t xd_toi32(uint32_t mx, uint32_t* fl, double x, int trunc) {
    x = dazd(mx, x);
    if (x != x) { *fl |= MXF_IE; return 0x80000000u; }
    double r = xd_rndi(x, trunc ? 3 : MX_RC(mx));
    if (!(r >= -2147483648.0 && r < 2147483648.0)) { *fl |= MXF_IE; return 0x80000000u; }
    if (r != x) *fl |= MXF_PE;
    return (uint32_t)(int32_t)r;
}
XS uint64_t xd_toi64(uint32_t mx, uint32_t* fl, double x, int trunc) {
    x = dazd(mx, x);
    if (x != x) { *fl |= MXF_IE; return 0x8000000000000000ull; }
    double r = xd_rndi(x, trunc ? 3 : MX_RC(mx));
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) { *fl |= MXF_IE; return 0x8000000000000000ull; }
    if (r != x) *fl |= MXF_PE;
    return (uint64_t)(int64_t)r;
}
/* integer -> float: PE when not exact (int32 -> double is always exact) */
XS float xf_fromi(uint32_t mx, uint32_t* fl, int64_t v) {
    if (MX_SLOW(mx)) return recomp_i2f_op(mx, fl, v);
    float r = (float)v;
    if (MX_NEEDPE(mx) && (r >= 9223372036854775808.0f || (int64_t)r != v)) *fl |= MXF_PE;
    return r;
}
XS double xd_fromi(uint32_t mx, uint32_t* fl, int64_t v) {
    if (MX_SLOW(mx)) return recomp_i2d_op(mx, fl, v);
    double r = (double)v;
    if (MX_NEEDPE(mx) && (r >= 9223372036854775808.0 || (int64_t)r != v)) *fl |= MXF_PE;
    return r;
}
/* float -> double: exact; IE for SNaN, DE for a denormal (DAZ=0; DAZ=1 converts it to ±0). */
XS double xf2d(uint32_t mx, uint32_t* fl, float x) {
    if (x != x) { if (issnf(x)) *fl |= MXF_IE; return (double)qnf(x); }
    if (__builtin_expect(isdenf(x), 0)) { if (mx & MX_DAZ) x = dazf(mx, x); else *fl |= MXF_DE; }
    return (double)x;
}
XS float xd2f(uint32_t mx, uint32_t* fl, double x) {
    if (x != x) { if (issnd(x)) *fl |= MXF_IE; return (float)qnd(x); }
    if (MX_SLOW(mx) || !d_ok(x)) return recomp_d2f_op(mx, fl, x);
    float r = (float)x;
    if (r == 0) { if (x == 0) return r; return recomp_d2f_op(mx, fl, x); }
    if (!f_er(r, 2, 254)) return recomp_d2f_op(mx, fl, x);
    if (MX_NEEDPE(mx) && (double)r != x) *fl |= MXF_PE;
    return r;
}
/* ROUNDPS/PD imm8: bit2 = use MXCSR.RC, else bits1:0; bit3 suppresses PE. IE for SNaN. No DE. */
XS float xf_round(uint32_t mx, uint32_t* fl, float x, int imm) {
    x = dazf(mx, x);
    if (x != x) { if (issnf(x)) *fl |= MXF_IE; return qnf(x); }
    float r = xf_rndi(x, (imm & 4) ? MX_RC(mx) : (unsigned)(imm & 3));
    if (!(imm & 8) && r != x) *fl |= MXF_PE;
    return r;
}
XS double xd_round(uint32_t mx, uint32_t* fl, double x, int imm) {
    x = dazd(mx, x);
    if (x != x) { if (issnd(x)) *fl |= MXF_IE; return qnd(x); }
    double r = xd_rndi(x, (imm & 4) ? MX_RC(mx) : (unsigned)(imm & 3));
    if (!(imm & 8) && r != x) *fl |= MXF_PE;
    return r;
}

/* ---- lane-wise helper generators ---------------------------------------------------------- */
#define DEFV2(name, F, N, EXPR) \
    XS RV name(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; for (int i = 0; i < N; ++i) { r.F[i] = (EXPR); } return V(r); }
#define DEFV1(name, F, N, EXPR) \
    XS RV name(RV B_) { RVu b = U(B_), r; for (int i = 0; i < N; ++i) { r.F[i] = (EXPR); } return V(r); }

/* ---- GX-FP-NATIVE: FP instructions as single host instructions ------------------------------
 * With FEAT_AFP the host FPCR can be made to compute exactly what SSE computes: FPCR.AH=1 gives x86
 * NaN propagation (first NaN operand, FMA order X, Y, Z), the x86 default NaN 0xFFC00000, x86 FMIN/
 * FMAX and FNEG/FABS that leave NaNs alone; FIZ is DAZ, FZ (with AH=1) is FTZ with x86 tininess
 * after rounding, and the FPSR cumulative bits are the MXCSR IE ZE OE UE PE flags. Verified bit for
 * bit (results and flags) against the exact helpers below for add/sub/mul/div/sqrt/FMA/min/max/
 * cvt in every FTZ/DAZ combination (recomp/tests/fp_native_test.c).
 * So a guest thread runs with the host FPCR programmed from its MXCSR (recomp_simd.c: first guest
 * function of a guest state, every LDMXCSR/FXRSTOR/XRSTOR, return from a guest exception handler), and in the common mode (round to nearest, every exception
 * masked; FTZ/DAZ either way) each FP helper is the host instruction. MXCSR flags are lazy: they
 * accumulate in FPSR and are ORed into mx when the guest reads MXCSR (STMXCSR/FXSAVE/XSAVE). DE
 * (denormal operand) is never reported natively (ARM has no such flag; nothing in SH:TSM reads it).
 * Every other mode (directed rounding, an unmasked exception) and APS5_FP_EXACT=1 call the exact
 * helpers (`*_x`, out of line in recomp_simd.c; they save/restore FPCR/FPSR around host fenv use).
 * One global (`recomp_fp_native`, written once before any guest code runs) selects the mode: one
 * load + compare per FP instruction that the compiler CSEs and threads across consecutive FP
 * instructions, instead of compiling every module twice. Kept as inline checks, because ARM still
 * differs with AH=1: float->int "integer indefinite" (ARM saturates), MIN/MAX/compares under DAZ
 * (compare+select: FIZ flushes the compare, the selected operand keeps its bits, as the exact path).
 * FPCR.NEP stays 0: clang relies on scalar FP instructions zeroing the upper lanes. */
#if defined(RECOMP_SIMD_IMPL)
extern uint32_t recomp_fp_native;
#else
extern const uint32_t recomp_fp_native;  /* 0: exact software path; 1: native (recomp_simd.c) */
#endif
/* LDMXCSR & co: program this thread's FPCR from mx and clear the FPSR flags (they are in mx now). */
uint32_t recomp_fp_ldmxcsr(uint32_t mx);
/* STMXCSR & co: mx with the flags accumulated in FPSR since the last LDMXCSR. */
uint32_t recomp_fp_stmxcsr(uint32_t mx);
/* A guest state runs its first guest function on this host thread (recomp_rt.c recomp_ctx_load_bias). */
void recomp_fp_thread_start(uint32_t mx);
#define RECOMP_LDMXCSR(mx) ((mx) = recomp_fp_native ? recomp_fp_ldmxcsr(mx) : (mx))
#define RECOMP_STMXCSR(mx) ((mx) = recomp_fp_native ? recomp_fp_stmxcsr(mx) : (mx))
#if defined(__aarch64__) && !defined(RECOMP_NO_FP_NATIVE)
#define RECOMP_FP_NATIVE_BUILD 1
#define MX_NATIVE(mx) __builtin_expect(recomp_fp_native != 0 && ((mx) & 0x7F80u) == 0x1F80u, 1)
#else
#define RECOMP_FP_NATIVE_BUILD 0
#define MX_NATIVE(mx) 0
#endif
/* Exact helpers: defined in recomp_simd.c (RECOMP_SIMD_IMPL), declared everywhere else. */
#if defined(RECOMP_SIMD_IMPL)
#define XEX(ret, name, params, ...) __attribute__((used, noinline)) ret name params __VA_ARGS__
void recomp_fp_exact_note(void);
#define XEX_NOTE() recomp_fp_exact_note()
#else
#define XEX(ret, name, params, ...) ret name params;
#endif

/* FP packed (P) and scalar (S: lane 0 from the op, rest from a); exact versions are name##_x. */
#define DEFFP2(name, F, N, EXPR) \
    XEX(RV, name##_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_), { XEX_NOTE(); RVu a = U(A_), b = U(B_), r; for (int i = 0; i < N; ++i) { r.F[i] = (EXPR); } return V(r); })
#define DEFFS2(name, F, EXPR) \
    XEX(RV, name##_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_), { XEX_NOTE(); RVu a = U(A_), b = U(B_), r = a; { const int i = 0; (void)i; r.F[0] = (EXPR); } (void)b; return V(r); })
#define DEFFP1(name, F, N, EXPR) \
    XEX(RV, name##_x, (uint32_t mx, uint32_t* fl, RV B_), { XEX_NOTE(); RVu b = U(B_), r; for (int i = 0; i < N; ++i) { r.F[i] = (EXPR); } return V(r); })
#define FPARITH(op, fx, dx)                                     \
    DEFFP2(X_##op##ps, f32, 4, fx(mx, fl, a.f32[i], b.f32[i]))  \
    DEFFP2(X_##op##pd, f64, 2, dx(mx, fl, a.f64[i], b.f64[i]))  \
    DEFFS2(X_##op##ss, f32, fx(mx, fl, a.f32[i], b.f32[i]))     \
    DEFFS2(X_##op##sd, f64, dx(mx, fl, a.f64[i], b.f64[i]))
FPARITH(add, xf_add, xd_add)
FPARITH(sub, xf_sub, xd_sub)
FPARITH(mul, xf_mul, xd_mul)
FPARITH(div, xf_div, xd_div)
FPARITH(min, xf_min, xd_min)
FPARITH(max, xf_max, xd_max)
DEFFP1(X_sqrtps, f32, 4, xf_sqrt(mx, fl, b.f32[i]))
DEFFP1(X_sqrtpd, f64, 2, xd_sqrt(mx, fl, b.f64[i]))
DEFFS2(X_sqrtss, f32, xf_sqrt(mx, fl, b.f32[0]))
DEFFS2(X_sqrtsd, f64, xd_sqrt(mx, fl, b.f64[0]))
DEFFP2(X_addsubps, f32, 4, (i & 1) ? xf_add(mx, fl, a.f32[i], b.f32[i]) : xf_sub(mx, fl, a.f32[i], b.f32[i]))
DEFFP2(X_addsubpd, f64, 2, (i & 1) ? xd_add(mx, fl, a.f64[i], b.f64[i]) : xd_sub(mx, fl, a.f64[i], b.f64[i]))
DEFFP2(X_haddps, f32, 4, i < 2 ? xf_add(mx, fl, a.f32[2 * i], a.f32[2 * i + 1]) : xf_add(mx, fl, b.f32[2 * i - 4], b.f32[2 * i - 3]))
DEFFP2(X_hsubps, f32, 4, i < 2 ? xf_sub(mx, fl, a.f32[2 * i], a.f32[2 * i + 1]) : xf_sub(mx, fl, b.f32[2 * i - 4], b.f32[2 * i - 3]))
DEFFP2(X_haddpd, f64, 2, i == 0 ? xd_add(mx, fl, a.f64[0], a.f64[1]) : xd_add(mx, fl, b.f64[0], b.f64[1]))
DEFFP2(X_hsubpd, f64, 2, i == 0 ? xd_sub(mx, fl, a.f64[0], a.f64[1]) : xd_sub(mx, fl, b.f64[0], b.f64[1]))
/* RCP/RSQRT ignore MXCSR (xf_rcp/xf_rsqrt): one definition for both modes. */
XS RV X_rcpps(uint32_t mx, uint32_t* fl, RV B_) { RVu b = U(B_), r; for (int i = 0; i < 4; ++i) r.f32[i] = xf_rcp(b.f32[i]); (void)mx; (void)fl; return V(r); }
XS RV X_rcpss(uint32_t mx, uint32_t* fl, RV A_, RV B_) { RVu r = U(A_); r.f32[0] = xf_rcp(U(B_).f32[0]); (void)mx; (void)fl; return V(r); }
XS RV X_rsqrtps(uint32_t mx, uint32_t* fl, RV B_) { RVu b = U(B_), r; for (int i = 0; i < 4; ++i) r.f32[i] = xf_rsqrt(b.f32[i]); (void)mx; (void)fl; return V(r); }
XS RV X_rsqrtss(uint32_t mx, uint32_t* fl, RV A_, RV B_) { RVu r = U(A_); r.f32[0] = xf_rsqrt(U(B_).f32[0]); (void)mx; (void)fl; return V(r); }
/* compares */
XEX(RV, X_cmpps_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), { XEX_NOTE(); RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 4; ++i) r.u32[i] = xf_cmp(mx, fl, a.f32[i], b.f32[i], p) ? ~0u : 0; return V(r); })
XEX(RV, X_cmppd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), { XEX_NOTE(); RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 2; ++i) r.u64[i] = xd_cmp(mx, fl, a.f64[i], b.f64[i], p) ? ~0ull : 0; return V(r); })
XEX(RV, X_cmpss_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), { XEX_NOTE(); RVu a = U(A_), b = U(B_), r = a; r.u32[0] = xf_cmp(mx, fl, a.f32[0], b.f32[0], p) ? ~0u : 0; return V(r); })
XEX(RV, X_cmpsd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), { XEX_NOTE(); RVu a = U(A_), b = U(B_), r = a; r.u64[0] = xd_cmp(mx, fl, a.f64[0], b.f64[0], p) ? ~0ull : 0; return V(r); })
/* (U)COMISS/SD -> ZF PF CF (OF SF AF cleared): returns zf | pf<<1 | cf<<2. COMIS: IE on any NaN,
 * UCOMIS: IE on SNaN only; DE for a denormal (DAZ=0). */
XEX(unsigned, X_comiss_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int signal), {
    XEX_NOTE();
    float a0 = U(A_).f32[0], b0 = U(B_).f32[0];
    xf_cmpflags(mx, fl, a0, b0, signal);
    float a = dazf(mx, a0), b = dazf(mx, b0);
    return (a != a || b != b) ? 7u : a < b ? 4u : a == b ? 1u : 0u;
})
XEX(unsigned, X_comisd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int signal), {
    XEX_NOTE();
    double a0 = U(A_).f64[0], b0 = U(B_).f64[0];
    xd_cmpflags(mx, fl, a0, b0, signal);
    double a = dazd(mx, a0), b = dazd(mx, b0);
    return (a != a || b != b) ? 7u : a < b ? 4u : a == b ? 1u : 0u;
})
/* round */
XEX(RV, X_roundps_x, (uint32_t mx, uint32_t* fl, RV B_, int imm), { XEX_NOTE(); RVu b = U(B_), r; for (int i = 0; i < 4; ++i) r.f32[i] = xf_round(mx, fl, b.f32[i], imm); return V(r); })
XEX(RV, X_roundpd_x, (uint32_t mx, uint32_t* fl, RV B_, int imm), { XEX_NOTE(); RVu b = U(B_), r; for (int i = 0; i < 2; ++i) r.f64[i] = xd_round(mx, fl, b.f64[i], imm); return V(r); })
XEX(RV, X_roundss_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int imm), { XEX_NOTE(); RVu r = U(A_); r.f32[0] = xf_round(mx, fl, U(B_).f32[0], imm); return V(r); })
XEX(RV, X_roundsd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int imm), { XEX_NOTE(); RVu r = U(A_); r.f64[0] = xd_round(mx, fl, U(B_).f64[0], imm); return V(r); })
/* DPPS/DPPD (SDM pseudo-code order: products, then (t0+t1)+(t2+t3)); flags of every step */
XEX(RV, X_dpps_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int imm), {
    XEX_NOTE();
    RVu a = U(A_), b = U(B_), r;
    float t[4];
    for (int i = 0; i < 4; ++i) t[i] = ((imm >> (4 + i)) & 1) ? xf_mul(mx, fl, a.f32[i], b.f32[i]) : 0.0f;
    float s = xf_add(mx, fl, xf_add(mx, fl, t[0], t[1]), xf_add(mx, fl, t[2], t[3]));
    for (int i = 0; i < 4; ++i) r.f32[i] = ((imm >> i) & 1) ? s : 0.0f;
    return V(r);
})
XEX(RV, X_dppd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int imm), {
    XEX_NOTE();
    RVu a = U(A_), b = U(B_), r;
    double t0 = (imm & 0x10) ? xd_mul(mx, fl, a.f64[0], b.f64[0]) : 0.0, t1 = (imm & 0x20) ? xd_mul(mx, fl, a.f64[1], b.f64[1]) : 0.0;
    double s = xd_add(mx, fl, t0, t1);
    r.f64[0] = (imm & 1) ? s : 0.0;
    r.f64[1] = (imm & 2) ? s : 0.0;
    return V(r);
})
/* FMA (op1, op2, op3 values per 128-bit lane). kind: 0 madd 1 msub 2 nmadd 3 nmsub 4 maddsub 5 msubadd */
XS int xfma_nega(int kind, int i) { return kind == 1 || kind == 3 || (kind == 4 && !(i & 1)) || (kind == 5 && (i & 1)); }
XEX(RV, X_fmaps_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, RV C_, int form, int kind), {
    XEX_NOTE();
    RVu a = U(A_), b = U(B_), c = U(C_), r;
    for (int i = 0; i < 4; ++i) r.f32[i] = xf_fma(mx, fl, a.f32[i], b.f32[i], c.f32[i], form, kind == 2 || kind == 3, xfma_nega(kind, i));
    return V(r);
})
XEX(RV, X_fmapd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, RV C_, int form, int kind), {
    XEX_NOTE();
    RVu a = U(A_), b = U(B_), c = U(C_), r;
    for (int i = 0; i < 2; ++i) r.f64[i] = xd_fma(mx, fl, a.f64[i], b.f64[i], c.f64[i], form, kind == 2 || kind == 3, xfma_nega(kind, i));
    return V(r);
})
XEX(RV, X_fmass_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, RV C_, int form, int kind), {
    XEX_NOTE();
    RVu a = U(A_), b = U(B_), c = U(C_), r = a;
    r.f32[0] = xf_fma(mx, fl, a.f32[0], b.f32[0], c.f32[0], form, kind == 2 || kind == 3, xfma_nega(kind, 0));
    return V(r);
})
XEX(RV, X_fmasd_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_, RV C_, int form, int kind), {
    XEX_NOTE();
    RVu a = U(A_), b = U(B_), c = U(C_), r = a;
    r.f64[0] = xd_fma(mx, fl, a.f64[0], b.f64[0], c.f64[0], form, kind == 2 || kind == 3, xfma_nega(kind, 0));
    return V(r);
})

/* ---- conversions -------------------------------------------------------------------------- */
DEFFP1(X_cvtdq2ps, f32, 4, xf_fromi(mx, fl, b.i32[i]))
DEFFP1(X_cvtps2dq, u32, 4, xf_toi32(mx, fl, b.f32[i], 0))
DEFFP1(X_cvttps2dq, u32, 4, xf_toi32(mx, fl, b.f32[i], 1))
DEFFP1(X_cvtps2pd, f64, 2, xf2d(mx, fl, b.f32[i]))          /* uses the low 64 bits of b */
DEFV1(X_cvtdq2pd, f64, 2, (double)b.i32[i])
XEX(RV, X_cvtpd2ps_x, (uint32_t mx, uint32_t* fl, RV B_), { XEX_NOTE(); RVu b = U(B_), r; r.f32[0] = xd2f(mx, fl, b.f64[0]); r.f32[1] = xd2f(mx, fl, b.f64[1]); r.u64[1] = 0; return V(r); })
DEFFS2(X_cvtss2sd, f64, xf2d(mx, fl, b.f32[0]))
XEX(RV, X_cvtsd2ss_x, (uint32_t mx, uint32_t* fl, RV A_, RV B_), { XEX_NOTE(); RVu r = U(A_); r.f32[0] = xd2f(mx, fl, U(B_).f64[0]); return V(r); })
XEX(RV, X_cvtsi2ss_x, (uint32_t mx, uint32_t* fl, RV A_, int64_t v), { XEX_NOTE(); RVu r = U(A_); r.f32[0] = xf_fromi(mx, fl, v); return V(r); })
XEX(RV, X_cvtsi2sd_x, (uint32_t mx, uint32_t* fl, RV A_, int64_t v), { XEX_NOTE(); RVu r = U(A_); r.f64[0] = xd_fromi(mx, fl, v); return V(r); })
/* double -> int32 keeps the inline exact helper in both modes (it reads MXCSR.RC itself, rare in practice). */
XS RV X_cvtpd2dq(uint32_t mx, uint32_t* fl, RV B_) { RVu b = U(B_), r; r.u32[0] = xd_toi32(mx, fl, b.f64[0], 0); r.u32[1] = xd_toi32(mx, fl, b.f64[1], 0); r.u64[1] = 0; return V(r); }
XS RV X_cvttpd2dq(uint32_t mx, uint32_t* fl, RV B_) { RVu b = U(B_), r; r.u32[0] = xd_toi32(mx, fl, b.f64[0], 1); r.u32[1] = xd_toi32(mx, fl, b.f64[1], 1); r.u64[1] = 0; return V(r); }

/* ---- native/exact dispatch (the functions the recompiled code calls) ----------------------- */
#if RECOMP_FP_NATIVE_BUILD
#include <arm_neon.h>
typedef float XF4 __attribute__((vector_size(16)));
typedef double XD2 __attribute__((vector_size(16)));
typedef int32_t XI4 __attribute__((vector_size(16)));
typedef int64_t XL2 __attribute__((vector_size(16)));
/* Every native operation takes one operand through an empty asm that also reads mx: FPCR.FZ/FIZ are
 * state the compiler cannot see, and this data dependence keeps it from hoisting an operation above
 * (or merging it with an identical one before) the LDMXCSR that set them. No instruction is emitted. */
XS XF4 NF4(uint32_t mx, RV v) { XF4 x = (XF4)v; __asm__("" : "+w"(x) : "r"(mx)); return x; }
XS XD2 ND2(uint32_t mx, RV v) { XD2 x = (XD2)v; __asm__("" : "+w"(x) : "r"(mx)); return x; }
#define F4(v) ((XF4)(v))
#define D2(v) ((XD2)(v))
/* Arithmetic as inline asm: LLVM treats fadd/fmul as commutative and may swap operands, which would
 * change which of two NaNs propagates (x86 and FPCR.AH=1: the first). The mx input is the same
 * data dependence as NF4/ND2; scalar forms stay scalar so the upper lanes raise no FPSR flags. */
#define XOP_ASM(name, ins)                                                                                    \
    XS XF4 name##4(uint32_t mx, XF4 a, XF4 b) { XF4 r; __asm__(ins " %0.4s, %1.4s, %2.4s" : "=w"(r) : "w"(a), "w"(b), "r"(mx)); return r; } \
    XS XD2 name##2(uint32_t mx, XD2 a, XD2 b) { XD2 r; __asm__(ins " %0.2d, %1.2d, %2.2d" : "=w"(r) : "w"(a), "w"(b), "r"(mx)); return r; } \
    XS float name##s(uint32_t mx, float a, float b) { float r; __asm__(ins " %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b), "r"(mx)); return r; } \
    XS double name##d(uint32_t mx, double a, double b) { double r; __asm__(ins " %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b), "r"(mx)); return r; }
XOP_ASM(nadd, "fadd")
XOP_ASM(nsub, "fsub")
XOP_ASM(nmul, "fmul")
XOP_ASM(ndiv, "fdiv")
/* scalar MIN/MAX: signalling compare (x86 raises IE for a QNaN) + select of the original bits */
XS float nmins(uint32_t mx, float a, float b) { float r; __asm__("fcmpe %s1, %s2\n\tfcsel %s0, %s1, %s2, mi" : "=w"(r) : "w"(a), "w"(b), "r"(mx) : "cc"); return r; }
XS float nmaxs(uint32_t mx, float a, float b) { float r; __asm__("fcmpe %s1, %s2\n\tfcsel %s0, %s1, %s2, gt" : "=w"(r) : "w"(a), "w"(b), "r"(mx) : "cc"); return r; }
XS double nmind(uint32_t mx, double a, double b) { double r; __asm__("fcmpe %d1, %d2\n\tfcsel %d0, %d1, %d2, mi" : "=w"(r) : "w"(a), "w"(b), "r"(mx) : "cc"); return r; }
XS double nmaxd(uint32_t mx, double a, double b) { double r; __asm__("fcmpe %d1, %d2\n\tfcsel %d0, %d1, %d2, gt" : "=w"(r) : "w"(a), "w"(b), "r"(mx) : "cc"); return r; }
#define XNAT(ret, name, params, args, ...)                                                        \
    XS ret name params {                                                                          \
        if (MX_NATIVE(mx)) { __VA_ARGS__ }                                                        \
        uint32_t f_ = 0; const ret r_ = name##_x args; *fl |= f_; return r_;                      \
    }
#else
#define XNAT(ret, name, params, args, ...) \
    XS ret name params { uint32_t f_ = 0; const ret r_ = name##_x args; *fl |= f_; return r_; }
#endif
#define XNAT2(name, ...) XNAT(RV, name, (uint32_t mx, uint32_t* fl, RV A_, RV B_), (mx, &f_, A_, B_), __VA_ARGS__)
#define XNAT1(name, ...) XNAT(RV, name, (uint32_t mx, uint32_t* fl, RV B_), (mx, &f_, B_), __VA_ARGS__)
#define XNAT2I(name, ...) XNAT(RV, name, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int imm), (mx, &f_, A_, B_, imm), __VA_ARGS__)
#define XNAT1I(name, ...) XNAT(RV, name, (uint32_t mx, uint32_t* fl, RV B_, int imm), (mx, &f_, B_, imm), __VA_ARGS__)
#define XNAT3(name, ...) XNAT(RV, name, (uint32_t mx, uint32_t* fl, RV A_, RV B_, RV C_, int form, int kind), (mx, &f_, A_, B_, C_, form, kind), __VA_ARGS__)
/* packed/scalar binary arithmetic: one instruction (scalar forms keep a's upper lanes) */
#define XNAT_ARITH(op)                                                                                        \
    XNAT2(X_##op##ps, return (RV)n##op##4(mx, F4(A_), F4(B_));)                                              \
    XNAT2(X_##op##pd, return (RV)n##op##2(mx, D2(A_), D2(B_));)                                              \
    XNAT2(X_##op##ss, XF4 a = F4(A_); a[0] = n##op##s(mx, a[0], F4(B_)[0]); return (RV)a;)                   \
    XNAT2(X_##op##sd, XD2 a = D2(A_); a[0] = n##op##d(mx, a[0], D2(B_)[0]); return (RV)a;)
XNAT_ARITH(add)
XNAT_ARITH(sub)
XNAT_ARITH(mul)
XNAT_ARITH(div)
/* MIN/MAX: (a < b) ? a : b as compare + select (x86 operand rules; under DAZ, FIZ flushes the compare
 * and the selected operand keeps its bits, as the exact path does). */
#define XNAT_MINMAX(op, CMP)                                                                                  \
    XNAT2(X_##op##ps, XF4 a = NF4(mx, A_), b = F4(B_); XI4 m = a CMP b; return (RV)((m & (XI4)a) | (~m & (XI4)b));) \
    XNAT2(X_##op##pd, XD2 a = ND2(mx, A_), b = D2(B_); XL2 m = a CMP b; return (RV)((m & (XL2)a) | (~m & (XL2)b));) \
    XNAT2(X_##op##ss, XF4 a = F4(A_); a[0] = n##op##s(mx, a[0], F4(B_)[0]); return (RV)a;)                   \
    XNAT2(X_##op##sd, XD2 a = D2(A_); a[0] = n##op##d(mx, a[0], D2(B_)[0]); return (RV)a;)
XNAT_MINMAX(min, <)
XNAT_MINMAX(max, >)
XNAT1(X_sqrtps, return (RV)__builtin_elementwise_sqrt(NF4(mx, B_));)
XNAT1(X_sqrtpd, return (RV)__builtin_elementwise_sqrt(ND2(mx, B_));)
XNAT2(X_sqrtss, XF4 a = F4(A_); a[0] = __builtin_sqrtf(NF4(mx, B_)[0]); return (RV)a;)
XNAT2(X_sqrtsd, XD2 a = D2(A_); a[0] = __builtin_sqrt(ND2(mx, B_)[0]); return (RV)a;)
/* ADDSUB/HADD/HSUB: both results + shuffle (the unused lanes can only add FPSR flags) */
XNAT2(X_addsubps, XF4 a = F4(A_), b = F4(B_); return (RV)__builtin_shufflevector(nsub4(mx, a, b), nadd4(mx, a, b), 0, 5, 2, 7);)
XNAT2(X_addsubpd, XD2 a = D2(A_), b = D2(B_); return (RV)__builtin_shufflevector(nsub2(mx, a, b), nadd2(mx, a, b), 0, 3);)
XNAT2(X_haddps, XF4 a = F4(A_), b = F4(B_); return (RV)nadd4(mx, __builtin_shufflevector(a, b, 0, 2, 4, 6), __builtin_shufflevector(a, b, 1, 3, 5, 7));)
XNAT2(X_hsubps, XF4 a = F4(A_), b = F4(B_); return (RV)nsub4(mx, __builtin_shufflevector(a, b, 0, 2, 4, 6), __builtin_shufflevector(a, b, 1, 3, 5, 7));)
XNAT2(X_haddpd, XD2 a = D2(A_), b = D2(B_); return (RV)nadd2(mx, __builtin_shufflevector(a, b, 0, 2), __builtin_shufflevector(a, b, 1, 3));)
XNAT2(X_hsubpd, XD2 a = D2(A_), b = D2(B_); return (RV)nsub2(mx, __builtin_shufflevector(a, b, 0, 2), __builtin_shufflevector(a, b, 1, 3));)
/* compares: the xcmp predicate table on lane masks (-1/0) */
#if RECOMP_FP_NATIVE_BUILD
#define XCMP_MASKS(T, lt, eq, gt, un, p)                                                                      \
    switch ((p) & 15) {                                                                                       \
        case 0: return (T)(eq); case 1: return (T)(lt); case 2: return (T)((lt) | (eq)); case 3: return (T)(un); \
        case 4: return (T)~(eq); case 5: return (T)~(lt); case 6: return (T)~((lt) | (eq)); case 7: return (T)~(un); \
        case 8: return (T)((eq) | (un)); case 9: return (T)((lt) | (un)); case 10: return (T)~(gt); case 11: return (T)((eq) & 0); \
        case 12: return (T)(~(eq) & ~(un)); case 13: return (T)((gt) | (eq)); case 14: return (T)(gt); default: return (T)((eq) | ~(eq)); \
    }
XS RV xcmp_v4(XF4 a, XF4 b, int p) { XI4 lt = a < b, eq = a == b, gt = a > b, un = (a != a) | (b != b); XCMP_MASKS(RV, lt, eq, gt, un, p) }
XS RV xcmp_v2(XD2 a, XD2 b, int p) { XL2 lt = a < b, eq = a == b, gt = a > b, un = (a != a) | (b != b); XCMP_MASKS(RV, lt, eq, gt, un, p) }
#endif
XNAT(RV, X_cmpps, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), (mx, &f_, A_, B_, p), return xcmp_v4(NF4(mx, A_), F4(B_), p);)
XNAT(RV, X_cmppd, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), (mx, &f_, A_, B_, p), return xcmp_v2(ND2(mx, A_), D2(B_), p);)
XNAT(RV, X_cmpss, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), (mx, &f_, A_, B_, p),
     float a = NF4(mx, A_)[0], b = F4(B_)[0]; RVu r = U(A_); r.u32[0] = xcmp(p, a < b, a == b, a > b, a != a || b != b) ? ~0u : 0; return V(r);)
XNAT(RV, X_cmpsd, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int p), (mx, &f_, A_, B_, p),
     double a = ND2(mx, A_)[0], b = D2(B_)[0]; RVu r = U(A_); r.u64[0] = xcmp(p, a < b, a == b, a > b, a != a || b != b) ? ~0ull : 0; return V(r);)
XNAT(unsigned, X_comiss, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int signal), (mx, &f_, A_, B_, signal),
     float a = NF4(mx, A_)[0], b = F4(B_)[0]; (void)signal; return (a != a || b != b) ? 7u : a < b ? 4u : a == b ? 1u : 0u;)
XNAT(unsigned, X_comisd, (uint32_t mx, uint32_t* fl, RV A_, RV B_, int signal), (mx, &f_, A_, B_, signal),
     double a = ND2(mx, A_)[0], b = D2(B_)[0]; (void)signal; return (a != a || b != b) ? 7u : a < b ? 4u : a == b ? 1u : 0u;)
/* ROUNDPS/PD: imm8 bit 2 selects MXCSR.RC, which is round-to-nearest whenever the native path runs */
#if RECOMP_FP_NATIVE_BUILD
XS XF4 xrnd4(XF4 x, int imm) { const int rc = (imm & 4) ? 0 : (imm & 3); return rc == 0 ? __builtin_elementwise_roundeven(x) : rc == 1 ? __builtin_elementwise_floor(x) : rc == 2 ? __builtin_elementwise_ceil(x) : __builtin_elementwise_trunc(x); }
XS XD2 xrnd2(XD2 x, int imm) { const int rc = (imm & 4) ? 0 : (imm & 3); return rc == 0 ? __builtin_elementwise_roundeven(x) : rc == 1 ? __builtin_elementwise_floor(x) : rc == 2 ? __builtin_elementwise_ceil(x) : __builtin_elementwise_trunc(x); }
#endif
XNAT1I(X_roundps, return (RV)xrnd4(NF4(mx, B_), imm);)
XNAT1I(X_roundpd, return (RV)xrnd2(ND2(mx, B_), imm);)
XNAT2I(X_roundss, XF4 a = F4(A_); a[0] = xrnd4(NF4(mx, B_), imm)[0]; return (RV)a;)
XNAT2I(X_roundsd, XD2 a = D2(A_); a[0] = xrnd2(ND2(mx, B_), imm)[0]; return (RV)a;)
/* DPPS/DPPD: masked products (+0.0 where masked), then (t0+t1)+(t2+t3) */
XNAT2I(X_dpps,
       XF4 t = nmul4(mx, F4(A_), F4(B_));
       for (int i = 0; i < 4; ++i) if (!((imm >> (4 + i)) & 1)) t[i] = 0.0f;
       const float s = nadds(mx, nadds(mx, t[0], t[1]), nadds(mx, t[2], t[3])); XF4 r;
       for (int i = 0; i < 4; ++i) r[i] = ((imm >> i) & 1) ? s : 0.0f;
       return (RV)r;)
XNAT2I(X_dppd,
       XD2 t = nmul2(mx, D2(A_), D2(B_));
       if (!(imm & 0x10)) t[0] = 0.0; if (!(imm & 0x20)) t[1] = 0.0;
       const double s = naddd(mx, t[0], t[1]); XD2 r = {(imm & 1) ? s : 0.0, (imm & 2) ? s : 0.0};
       return (RV)r;)
/* FMA3: the fused host instruction. x86 m1*m2+ad / m1*m2-ad / -(m1*m2)+ad / -(m1*m2)-ad are scalar
 * FMADD / FNMSUB / FMSUB / FNMADD; vector FMLA / FNEG+FMLA / FMLS / FNEG+FMLS (FNEG leaves NaNs alone
 * with AH=1). Inline asm: the exact instruction matters for NaN signs and clang treats fneg as a
 * plain sign flip. */
#if RECOMP_FP_NATIVE_BUILD
XS XF4 xfma4(XF4 m1, XF4 m2, XF4 ad, int sub, int negp) {
    if (sub) __asm__("fneg %0.4s, %0.4s" : "+w"(ad));
    if (negp) __asm__("fmls %0.4s, %1.4s, %2.4s" : "+w"(ad) : "w"(m1), "w"(m2));
    else __asm__("fmla %0.4s, %1.4s, %2.4s" : "+w"(ad) : "w"(m1), "w"(m2));
    return ad;
}
XS XD2 xfma2(XD2 m1, XD2 m2, XD2 ad, int sub, int negp) {
    if (sub) __asm__("fneg %0.2d, %0.2d" : "+w"(ad));
    if (negp) __asm__("fmls %0.2d, %1.2d, %2.2d" : "+w"(ad) : "w"(m1), "w"(m2));
    else __asm__("fmla %0.2d, %1.2d, %2.2d" : "+w"(ad) : "w"(m1), "w"(m2));
    return ad;
}
XS float xfma1f(float m1, float m2, float ad, int sub, int negp) {
    float r;
    if (!negp && !sub) __asm__("fmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    else if (!negp) __asm__("fnmsub %s0, %s1, %s2, %s3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    else if (!sub) __asm__("fmsub %s0, %s1, %s2, %s3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    else __asm__("fnmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    return r;
}
XS double xfma1d(double m1, double m2, double ad, int sub, int negp) {
    double r;
    if (!negp && !sub) __asm__("fmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    else if (!negp) __asm__("fnmsub %d0, %d1, %d2, %d3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    else if (!sub) __asm__("fmsub %d0, %d1, %d2, %d3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    else __asm__("fnmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(m1), "w"(m2), "w"(ad));
    return r;
}
/* operands by form (132: o1*o3+o2, 213: o2*o1+o3, 231: o2*o3+o1); maddsub/msubadd blend two results */
#define XFMA_OPS(T, NT)                                                                                       \
    const T o1 = NT(mx, A_), o2 = (T)B_, o3 = (T)C_;                                                          \
    const T m1 = form == 132 ? o1 : o2, m2 = form == 213 ? o1 : o3, ad = form == 132 ? o2 : form == 213 ? o3 : o1;
#endif
XNAT3(X_fmaps,
      XFMA_OPS(XF4, NF4)
      if (kind < 4) return (RV)xfma4(m1, m2, ad, kind == 1 || kind == 3, kind >= 2);
      const XF4 s = xfma4(m1, m2, ad, 1, 0), d = xfma4(m1, m2, ad, 0, 0);
      return kind == 4 ? (RV)__builtin_shufflevector(s, d, 0, 5, 2, 7) : (RV)__builtin_shufflevector(d, s, 0, 5, 2, 7);)
XNAT3(X_fmapd,
      XFMA_OPS(XD2, ND2)
      if (kind < 4) return (RV)xfma2(m1, m2, ad, kind == 1 || kind == 3, kind >= 2);
      const XD2 s = xfma2(m1, m2, ad, 1, 0), d = xfma2(m1, m2, ad, 0, 0);
      return kind == 4 ? (RV)__builtin_shufflevector(s, d, 0, 3) : (RV)__builtin_shufflevector(d, s, 0, 3);)
XNAT3(X_fmass,
      XFMA_OPS(XF4, NF4)
      XF4 r = F4(A_); r[0] = xfma1f(m1[0], m2[0], ad[0], xfma_nega(kind, 0), kind == 2 || kind == 3); return (RV)r;)
XNAT3(X_fmasd,
      XFMA_OPS(XD2, ND2)
      XD2 r = D2(A_); r[0] = xfma1d(m1[0], m2[0], ad[0], xfma_nega(kind, 0), kind == 2 || kind == 3); return (RV)r;)
/* conversions. float -> int32: the host conversion saturates; x86 gives the integer indefinite
 * 0x80000000 for NaN and out-of-range lanes (INT32_MIN saturation is already that value; a float
 * converting to INT32_MAX was >= 2^31, since 2^31-1 is not a float). */
#if RECOMP_FP_NATIVE_BUILD
XS RV xf2i_fix(XF4 x, int32x4_t r) {
    const uint32x4_t bad = vorrq_u32(vceqq_s32(r, vdupq_n_s32(0x7fffffff)), vmvnq_u32(vceqq_f32(x, x)));
    return (RV)vbslq_s32(bad, vdupq_n_s32((int32_t)0x80000000), r);
}
#endif
XNAT1(X_cvtdq2ps, return (RV)__builtin_convertvector((XI4)NF4(mx, B_), XF4);)
XNAT1(X_cvtps2dq, const XF4 x = NF4(mx, B_); return xf2i_fix(x, vcvtnq_s32_f32(x));)
XNAT1(X_cvttps2dq, const XF4 x = NF4(mx, B_); return xf2i_fix(x, vcvtq_s32_f32(x));)
XNAT1(X_cvtps2pd, return (RV)vcvt_f64_f32(vget_low_f32(NF4(mx, B_)));)
XNAT1(X_cvtpd2ps, return (RV)vcombine_f32(vcvt_f32_f64(ND2(mx, B_)), vdup_n_f32(0));)
XNAT2(X_cvtss2sd, XD2 a = D2(A_); a[0] = (double)NF4(mx, B_)[0]; return (RV)a;)
XNAT2(X_cvtsd2ss, XF4 a = F4(A_); a[0] = (float)ND2(mx, B_)[0]; return (RV)a;)
XNAT(RV, X_cvtsi2ss, (uint32_t mx, uint32_t* fl, RV A_, int64_t v), (mx, &f_, A_, v), XF4 a = NF4(mx, A_); a[0] = (float)v; return (RV)a;)
XNAT(RV, X_cvtsi2sd, (uint32_t mx, uint32_t* fl, RV A_, int64_t v), (mx, &f_, A_, v), XD2 a = ND2(mx, A_); a[0] = (double)v; return (RV)a;)
/* F16C. Half -> float is exact (SNaN quieted with IE, denormals converted, MXCSR ignored otherwise).
 * Float -> half rounds with imm8 RC (or MXCSR.RC if imm8 bit 2); NaN keeps the top payload bits,
 * quieted (IE for SNaN); overflow -> inf or max-half per rounding direction (OE PE); denormal halves
 * are produced (FTZ ignored; UE when tiny and inexact, x86 tininess after rounding); DAZ applies to
 * the float input, else DE for a denormal float; PE when inexact. */
XS float xh2f(uint32_t* fl, uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    if (e == 0x1f) {
        if (m && !(m & 0x200)) *fl |= MXF_IE;
        return U2F(s | 0x7f800000u | (m << 13) | (m ? 0x00400000u : 0));
    }
    if (e == 0) { if (!m) return U2F(s); float f = (float)m * 0x1p-24f; return s ? -f : f; }
    return U2F(s | ((e + 112) << 23) | (m << 13));
}
XS uint16_t xf2h(uint32_t mx, uint32_t* fl, float f, unsigned rc) {
    uint32_t u = F2U(f), s = (u >> 16) & 0x8000;
    if ((u & 0x7f800000u) == 0x7f800000u) {
        if (u & 0x7fffff) { if (!(u & 0x400000)) *fl |= MXF_IE; return (uint16_t)(s | 0x7e00 | ((u >> 13) & 0x3ff)); }
        return (uint16_t)(s | 0x7c00);
    }
    if (isdenf(f)) { if (mx & MX_DAZ) f = dazf(mx, f); else *fl |= MXF_DE; }
    double a = fabs((double)f);
    if (a == 0) return (uint16_t)s;
    /* scale so that one half-ulp step is an integer: ulp = 2^(e-10) for normal, 2^-24 for subnormal */
    int ex;
    frexp(a, &ex);                           /* a = m * 2^ex, m in [0.5,1) */
    int e = ex - 1;                          /* a in [2^e, 2^(e+1)) */
    const int tinyIn = e < -14;
    if (e < -14) e = -14;
    double q = ldexp(a, 10 - e);             /* exact (a has 24 significant bits) */
    double qi = floor(q), fr = q - qi;
    int up;
    switch (rc) {
        case 0: up = fr > 0.5 || (fr == 0.5 && fmod(qi, 2.0) != 0); break;
        case 1: up = s && fr > 0; break;
        case 2: up = !s && fr > 0; break;
        default: up = 0; break;
    }
    if (fr != 0) *fl |= MXF_PE;
    double v = ldexp(qi + up, e - 10);
    if (v >= 65536.0) {   /* overflow (>= 2^16 after rounding) */
        int toinf = rc == 0 || (rc == 1 && s) || (rc == 2 && !s);
        *fl |= MXF_OE | MXF_PE;
        return (uint16_t)(s | (toinf ? 0x7c00 : 0x7bff));
    }
    if (tinyIn && fr != 0) {
        /* tininess after rounding: round to 11 significant bits with unbounded exponent */
        int ex2;
        double m2 = frexp(a, &ex2);          /* a = m2 * 2^ex2 */
        double q2 = ldexp(m2, 11), q2i = floor(q2), f2 = q2 - q2i;
        int up2;
        switch (rc) {
            case 0: up2 = f2 > 0.5 || (f2 == 0.5 && fmod(q2i, 2.0) != 0); break;
            case 1: up2 = s && f2 > 0; break;
            case 2: up2 = !s && f2 > 0; break;
            default: up2 = 0; break;
        }
        if (ldexp(q2i + up2, ex2 - 11) < 0x1p-14) *fl |= MXF_UE;
    }
    if (v < 0x1p-14) return (uint16_t)(s | (uint32_t)ldexp(v, 24));
    int ve;
    double vm = frexp(v, &ve);               /* v = vm*2^ve, vm in [0.5,1) */
    return (uint16_t)(s | ((uint32_t)(ve - 1 + 15) << 10) | ((uint32_t)ldexp(vm * 2 - 1, 10)));
}
XS RV X_cvtph2ps(uint32_t mx, uint32_t* fl, RV B_) { RVu b = U(B_), r; (void)mx; for (int i = 0; i < 4; ++i) r.f32[i] = xh2f(fl, b.u16[i]); return V(r); }
XS RV X_cvtps2ph(uint32_t mx, uint32_t* fl, RV B_, int imm) {
    RVu b = U(B_), r;
    unsigned rc = (imm & 4) ? MX_RC(mx) : (unsigned)(imm & 3);
    for (int i = 0; i < 4; ++i) r.u16[i] = xf2h(mx, fl, b.f32[i], rc);
    r.u64[1] = 0;
    return V(r);
}

/* ---- logic / integer ---------------------------------------------------------------------- */
DEFV2(X_pand, u64, 2, a.u64[i] & b.u64[i])
DEFV2(X_pandn, u64, 2, ~a.u64[i] & b.u64[i])
DEFV2(X_por, u64, 2, a.u64[i] | b.u64[i])
DEFV2(X_pxor, u64, 2, a.u64[i] ^ b.u64[i])
XS int8_t sat8(int v) { return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }
XS uint8_t satu8(int v) { return (uint8_t)(v > 255 ? 255 : v < 0 ? 0 : v); }
XS int16_t sat16(int v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
XS uint16_t satu16(int v) { return (uint16_t)(v > 65535 ? 65535 : v < 0 ? 0 : v); }
DEFV2(X_paddb, u8, 16, (uint8_t)(a.u8[i] + b.u8[i]))
DEFV2(X_paddw, u16, 8, (uint16_t)(a.u16[i] + b.u16[i]))
DEFV2(X_paddd, u32, 4, a.u32[i] + b.u32[i])
DEFV2(X_paddq, u64, 2, a.u64[i] + b.u64[i])
DEFV2(X_psubb, u8, 16, (uint8_t)(a.u8[i] - b.u8[i]))
DEFV2(X_psubw, u16, 8, (uint16_t)(a.u16[i] - b.u16[i]))
DEFV2(X_psubd, u32, 4, a.u32[i] - b.u32[i])
DEFV2(X_psubq, u64, 2, a.u64[i] - b.u64[i])
DEFV2(X_paddsb, i8, 16, sat8(a.i8[i] + b.i8[i]))
DEFV2(X_paddsw, i16, 8, sat16(a.i16[i] + b.i16[i]))
DEFV2(X_paddusb, u8, 16, satu8(a.u8[i] + b.u8[i]))
DEFV2(X_paddusw, u16, 8, satu16(a.u16[i] + b.u16[i]))
DEFV2(X_psubsb, i8, 16, sat8(a.i8[i] - b.i8[i]))
DEFV2(X_psubsw, i16, 8, sat16(a.i16[i] - b.i16[i]))
DEFV2(X_psubusb, u8, 16, satu8(a.u8[i] - b.u8[i]))
DEFV2(X_psubusw, u16, 8, satu16(a.u16[i] - b.u16[i]))
DEFV2(X_pmullw, u16, 8, (uint16_t)((int32_t)a.i16[i] * b.i16[i]))
DEFV2(X_pmulhw, u16, 8, (uint16_t)(((int32_t)a.i16[i] * b.i16[i]) >> 16))
DEFV2(X_pmulhuw, u16, 8, (uint16_t)(((uint32_t)a.u16[i] * b.u16[i]) >> 16))
DEFV2(X_pmulld, u32, 4, a.u32[i] * b.u32[i])
DEFV2(X_pmuludq, u64, 2, (uint64_t)a.u32[2 * i] * b.u32[2 * i])
DEFV2(X_pmuldq, i64, 2, (int64_t)a.i32[2 * i] * b.i32[2 * i])
DEFV2(X_pmaddwd, u32, 4, (uint32_t)((int32_t)a.i16[2 * i] * b.i16[2 * i]) + (uint32_t)((int32_t)a.i16[2 * i + 1] * b.i16[2 * i + 1]))
DEFV2(X_pmaddubsw, i16, 8, sat16(a.u8[2 * i] * b.i8[2 * i] + a.u8[2 * i + 1] * b.i8[2 * i + 1]))
DEFV2(X_pmulhrsw, u16, 8, (uint16_t)(((((int32_t)a.i16[i] * b.i16[i]) >> 14) + 1) >> 1))
DEFV2(X_pavgb, u8, 16, (uint8_t)((a.u8[i] + b.u8[i] + 1) >> 1))
DEFV2(X_pavgw, u16, 8, (uint16_t)((a.u16[i] + b.u16[i] + 1) >> 1))
DEFV2(X_pminub, u8, 16, a.u8[i] < b.u8[i] ? a.u8[i] : b.u8[i])
DEFV2(X_pmaxub, u8, 16, a.u8[i] > b.u8[i] ? a.u8[i] : b.u8[i])
DEFV2(X_pminsb, i8, 16, a.i8[i] < b.i8[i] ? a.i8[i] : b.i8[i])
DEFV2(X_pmaxsb, i8, 16, a.i8[i] > b.i8[i] ? a.i8[i] : b.i8[i])
DEFV2(X_pminuw, u16, 8, a.u16[i] < b.u16[i] ? a.u16[i] : b.u16[i])
DEFV2(X_pmaxuw, u16, 8, a.u16[i] > b.u16[i] ? a.u16[i] : b.u16[i])
DEFV2(X_pminsw, i16, 8, a.i16[i] < b.i16[i] ? a.i16[i] : b.i16[i])
DEFV2(X_pmaxsw, i16, 8, a.i16[i] > b.i16[i] ? a.i16[i] : b.i16[i])
DEFV2(X_pminud, u32, 4, a.u32[i] < b.u32[i] ? a.u32[i] : b.u32[i])
DEFV2(X_pmaxud, u32, 4, a.u32[i] > b.u32[i] ? a.u32[i] : b.u32[i])
DEFV2(X_pminsd, i32, 4, a.i32[i] < b.i32[i] ? a.i32[i] : b.i32[i])
DEFV2(X_pmaxsd, i32, 4, a.i32[i] > b.i32[i] ? a.i32[i] : b.i32[i])
DEFV2(X_pcmpeqb, u8, 16, a.u8[i] == b.u8[i] ? 0xff : 0)
DEFV2(X_pcmpeqw, u16, 8, a.u16[i] == b.u16[i] ? 0xffff : 0)
DEFV2(X_pcmpeqd, u32, 4, a.u32[i] == b.u32[i] ? ~0u : 0)
DEFV2(X_pcmpeqq, u64, 2, a.u64[i] == b.u64[i] ? ~0ull : 0)
DEFV2(X_pcmpgtb, u8, 16, a.i8[i] > b.i8[i] ? 0xff : 0)
DEFV2(X_pcmpgtw, u16, 8, a.i16[i] > b.i16[i] ? 0xffff : 0)
DEFV2(X_pcmpgtd, u32, 4, a.i32[i] > b.i32[i] ? ~0u : 0)
DEFV2(X_pcmpgtq, u64, 2, a.i64[i] > b.i64[i] ? ~0ull : 0)
DEFV2(X_psignb, u8, 16, (uint8_t)(b.i8[i] < 0 ? -a.u8[i] : b.i8[i] == 0 ? 0 : a.u8[i]))
DEFV2(X_psignw, u16, 8, (uint16_t)(b.i16[i] < 0 ? -a.u16[i] : b.i16[i] == 0 ? 0 : a.u16[i]))
DEFV2(X_psignd, u32, 4, b.i32[i] < 0 ? -a.u32[i] : b.i32[i] == 0 ? 0 : a.u32[i])
DEFV1(X_pabsb, u8, 16, (uint8_t)(b.i8[i] < 0 ? -b.u8[i] : b.u8[i]))
DEFV1(X_pabsw, u16, 8, (uint16_t)(b.i16[i] < 0 ? -b.u16[i] : b.u16[i]))
DEFV1(X_pabsd, u32, 4, b.i32[i] < 0 ? -b.u32[i] : b.u32[i])
DEFV2(X_phaddw, u16, 8, i < 4 ? (uint16_t)(a.u16[2 * i] + a.u16[2 * i + 1]) : (uint16_t)(b.u16[2 * i - 8] + b.u16[2 * i - 7]))
DEFV2(X_phaddd, u32, 4, i < 2 ? a.u32[2 * i] + a.u32[2 * i + 1] : b.u32[2 * i - 4] + b.u32[2 * i - 3])
DEFV2(X_phaddsw, i16, 8, i < 4 ? sat16(a.i16[2 * i] + a.i16[2 * i + 1]) : sat16(b.i16[2 * i - 8] + b.i16[2 * i - 7]))
DEFV2(X_phsubw, u16, 8, i < 4 ? (uint16_t)(a.u16[2 * i] - a.u16[2 * i + 1]) : (uint16_t)(b.u16[2 * i - 8] - b.u16[2 * i - 7]))
DEFV2(X_phsubd, u32, 4, i < 2 ? a.u32[2 * i] - a.u32[2 * i + 1] : b.u32[2 * i - 4] - b.u32[2 * i - 3])
DEFV2(X_phsubsw, i16, 8, i < 4 ? sat16(a.i16[2 * i] - a.i16[2 * i + 1]) : sat16(b.i16[2 * i - 8] - b.i16[2 * i - 7]))
XS RV X_psadbw(RV A_, RV B_) {
    RVu a = U(A_), b = U(B_), r;
    for (int j = 0; j < 2; ++j) { unsigned s = 0; for (int k = 0; k < 8; ++k) { int d = a.u8[8 * j + k] - b.u8[8 * j + k]; s += (unsigned)(d < 0 ? -d : d); } r.u64[j] = s; }
    return V(r);
}
/* shifts by xmm count (low 64 bits of b) */
XS uint64_t xcnt(RV B_) { return U(B_).u64[0]; }
DEFV2(X_psllw, u16, 8, xcnt(B_) > 15 ? 0 : (uint16_t)(a.u16[i] << xcnt(B_)))
DEFV2(X_pslld, u32, 4, xcnt(B_) > 31 ? 0 : a.u32[i] << xcnt(B_))
DEFV2(X_psllq, u64, 2, xcnt(B_) > 63 ? 0 : a.u64[i] << xcnt(B_))
DEFV2(X_psrlw, u16, 8, xcnt(B_) > 15 ? 0 : (uint16_t)(a.u16[i] >> xcnt(B_)))
DEFV2(X_psrld, u32, 4, xcnt(B_) > 31 ? 0 : a.u32[i] >> xcnt(B_))
DEFV2(X_psrlq, u64, 2, xcnt(B_) > 63 ? 0 : a.u64[i] >> xcnt(B_))
DEFV2(X_psraw, i16, 8, (int16_t)(a.i16[i] >> (xcnt(B_) > 15 ? 15 : xcnt(B_))))
DEFV2(X_psrad, i32, 4, a.i32[i] >> (xcnt(B_) > 31 ? 31 : xcnt(B_)))
/* AVX2 per-element variable shifts */
DEFV2(X_psllvd, u32, 4, b.u32[i] > 31 ? 0 : a.u32[i] << b.u32[i])
DEFV2(X_psllvq, u64, 2, b.u64[i] > 63 ? 0 : a.u64[i] << b.u64[i])
DEFV2(X_psrlvd, u32, 4, b.u32[i] > 31 ? 0 : a.u32[i] >> b.u32[i])
DEFV2(X_psrlvq, u64, 2, b.u64[i] > 63 ? 0 : a.u64[i] >> b.u64[i])
DEFV2(X_psravd, i32, 4, a.i32[i] >> (b.u32[i] > 31 ? 31 : b.u32[i]))
/* immediate shifts: count = imm8 */
XS RV X_psllwi(RV B_, int n) { return X_psllw(B_, VFROM64((uint64_t)n)); }
XS RV X_pslldi(RV B_, int n) { return X_pslld(B_, VFROM64((uint64_t)n)); }
XS RV X_psllqi(RV B_, int n) { return X_psllq(B_, VFROM64((uint64_t)n)); }
XS RV X_psrlwi(RV B_, int n) { return X_psrlw(B_, VFROM64((uint64_t)n)); }
XS RV X_psrldi(RV B_, int n) { return X_psrld(B_, VFROM64((uint64_t)n)); }
XS RV X_psrlqi(RV B_, int n) { return X_psrlq(B_, VFROM64((uint64_t)n)); }
XS RV X_psrawi(RV B_, int n) { return X_psraw(B_, VFROM64((uint64_t)n)); }
XS RV X_psradi(RV B_, int n) { return X_psrad(B_, VFROM64((uint64_t)n)); }
XS RV X_pslldq(RV B_, int n) { RVu b = U(B_), r; for (int i = 0; i < 16; ++i) r.u8[i] = (n < 16 && i >= n) ? b.u8[i - n] : 0; return V(r); }
XS RV X_psrldq(RV B_, int n) { RVu b = U(B_), r; for (int i = 0; i < 16; ++i) r.u8[i] = (n < 16 && i + n < 16) ? b.u8[i + n] : 0; return V(r); }

/* ---- shuffles / pack / unpack / blend ------------------------------------------------------ */
DEFV2(X_pshufb, u8, 16, (b.u8[i] & 0x80) ? 0 : a.u8[b.u8[i] & 15])
XS RV X_palignr(RV A_, RV B_, int n) {
    RVu a = U(A_), b = U(B_), r;
    for (int i = 0; i < 16; ++i) { int k = i + n; r.u8[i] = k < 16 ? b.u8[k] : k < 32 ? a.u8[k - 16] : 0; }
    return V(r);
}
XS RV X_pshufd(RV B_, int m) { RVu b = U(B_), r; for (int i = 0; i < 4; ++i) r.u32[i] = b.u32[(m >> (2 * i)) & 3]; return V(r); }
XS RV X_pshuflw(RV B_, int m) { RVu b = U(B_), r = b; for (int i = 0; i < 4; ++i) r.u16[i] = b.u16[(m >> (2 * i)) & 3]; return V(r); }
XS RV X_pshufhw(RV B_, int m) { RVu b = U(B_), r = b; for (int i = 0; i < 4; ++i) r.u16[4 + i] = b.u16[4 + ((m >> (2 * i)) & 3)]; return V(r); }
XS RV X_shufps(RV A_, RV B_, int m) {
    RVu a = U(A_), b = U(B_), r;
    r.u32[0] = a.u32[m & 3]; r.u32[1] = a.u32[(m >> 2) & 3]; r.u32[2] = b.u32[(m >> 4) & 3]; r.u32[3] = b.u32[(m >> 6) & 3];
    return V(r);
}
XS RV X_shufpd(RV A_, RV B_, int m) { RVu a = U(A_), b = U(B_), r; r.u64[0] = a.u64[m & 1]; r.u64[1] = b.u64[(m >> 1) & 1]; return V(r); }
DEFV2(X_punpcklbw, u8, 16, (i & 1) ? b.u8[i >> 1] : a.u8[i >> 1])
DEFV2(X_punpckhbw, u8, 16, (i & 1) ? b.u8[8 + (i >> 1)] : a.u8[8 + (i >> 1)])
DEFV2(X_punpcklwd, u16, 8, (i & 1) ? b.u16[i >> 1] : a.u16[i >> 1])
DEFV2(X_punpckhwd, u16, 8, (i & 1) ? b.u16[4 + (i >> 1)] : a.u16[4 + (i >> 1)])
DEFV2(X_punpckldq, u32, 4, (i & 1) ? b.u32[i >> 1] : a.u32[i >> 1])
DEFV2(X_punpckhdq, u32, 4, (i & 1) ? b.u32[2 + (i >> 1)] : a.u32[2 + (i >> 1)])
DEFV2(X_punpcklqdq, u64, 2, i ? b.u64[0] : a.u64[0])
DEFV2(X_punpckhqdq, u64, 2, i ? b.u64[1] : a.u64[1])
DEFV2(X_packsswb, i8, 16, i < 8 ? sat8(a.i16[i]) : sat8(b.i16[i - 8]))
DEFV2(X_packuswb, u8, 16, i < 8 ? satu8(a.i16[i]) : satu8(b.i16[i - 8]))
DEFV2(X_packssdw, i16, 8, i < 4 ? sat16(a.i32[i] > 32767 ? 32767 : a.i32[i] < -32768 ? -32768 : a.i32[i]) : sat16(b.i32[i - 4] > 32767 ? 32767 : b.i32[i - 4] < -32768 ? -32768 : b.i32[i - 4]))
DEFV2(X_packusdw, u16, 8, i < 4 ? (uint16_t)(a.i32[i] > 65535 ? 65535 : a.i32[i] < 0 ? 0 : a.i32[i]) : (uint16_t)(b.i32[i - 4] > 65535 ? 65535 : b.i32[i - 4] < 0 ? 0 : b.i32[i - 4]))
XS RV X_pblendw(RV A_, RV B_, int m) { RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 8; ++i) r.u16[i] = ((m >> i) & 1) ? b.u16[i] : a.u16[i]; return V(r); }
XS RV X_blendps(RV A_, RV B_, int m) { RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 4; ++i) r.u32[i] = ((m >> i) & 1) ? b.u32[i] : a.u32[i]; return V(r); }
XS RV X_blendpd(RV A_, RV B_, int m) { RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 2; ++i) r.u64[i] = ((m >> i) & 1) ? b.u64[i] : a.u64[i]; return V(r); }
#define X_pblendd X_blendps
XS RV X_pblendvb(RV A_, RV B_, RV M_) { RVu a = U(A_), b = U(B_), m = U(M_), r; for (int i = 0; i < 16; ++i) r.u8[i] = (m.u8[i] & 0x80) ? b.u8[i] : a.u8[i]; return V(r); }
XS RV X_blendvps(RV A_, RV B_, RV M_) { RVu a = U(A_), b = U(B_), m = U(M_), r; for (int i = 0; i < 4; ++i) r.u32[i] = (m.u32[i] >> 31) ? b.u32[i] : a.u32[i]; return V(r); }
XS RV X_blendvpd(RV A_, RV B_, RV M_) { RVu a = U(A_), b = U(B_), m = U(M_), r; for (int i = 0; i < 2; ++i) r.u64[i] = (m.u64[i] >> 63) ? b.u64[i] : a.u64[i]; return V(r); }
/* zero/sign extension from the low bytes of b */
DEFV1(X_pmovzxbw, u16, 8, b.u8[i])
DEFV1(X_pmovzxbd, u32, 4, b.u8[i])
DEFV1(X_pmovzxbq, u64, 2, b.u8[i])
DEFV1(X_pmovzxwd, u32, 4, b.u16[i])
DEFV1(X_pmovzxwq, u64, 2, b.u16[i])
DEFV1(X_pmovzxdq, u64, 2, b.u32[i])
DEFV1(X_pmovsxbw, i16, 8, b.i8[i])
DEFV1(X_pmovsxbd, i32, 4, b.i8[i])
DEFV1(X_pmovsxbq, i64, 2, b.i8[i])
DEFV1(X_pmovsxwd, i32, 4, b.i16[i])
DEFV1(X_pmovsxwq, i64, 2, b.i16[i])
DEFV1(X_pmovsxdq, i64, 2, b.i32[i])
DEFV1(X_movddup, u64, 2, b.u64[0])
DEFV1(X_movshdup, u32, 4, b.u32[i | 1])
DEFV1(X_movsldup, u32, 4, b.u32[i & ~1])
XS RV X_movhlps(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; r.u64[0] = b.u64[1]; r.u64[1] = a.u64[1]; return V(r); }
XS RV X_movlhps(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; r.u64[0] = a.u64[0]; r.u64[1] = b.u64[0]; return V(r); }
XS RV X_movlps_ld(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; r.u64[0] = b.u64[0]; r.u64[1] = a.u64[1]; return V(r); }  /* B = loaded m64 */
XS RV X_movhps_ld(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; r.u64[0] = a.u64[0]; r.u64[1] = b.u64[0]; return V(r); }
XS RV X_movss_rr(RV A_, RV B_) { RVu a = U(A_), b = U(B_); a.u32[0] = b.u32[0]; return V(a); }
XS RV X_movsd_rr(RV A_, RV B_) { RVu a = U(A_), b = U(B_); a.u64[0] = b.u64[0]; return V(a); }
XS RV X_insertps(RV A_, RV B_, int m) {
    RVu a = U(A_), b = U(B_), r = a;
    r.u32[(m >> 4) & 3] = b.u32[(m >> 6) & 3];
    for (int i = 0; i < 4; ++i) if ((m >> i) & 1) r.u32[i] = 0;
    return V(r);
}
XS RV X_pinsrb(RV A_, uint64_t v, int m) { RVu r = U(A_); r.u8[m & 15] = (uint8_t)v; return V(r); }
XS RV X_pinsrw(RV A_, uint64_t v, int m) { RVu r = U(A_); r.u16[m & 7] = (uint16_t)v; return V(r); }
XS RV X_pinsrd(RV A_, uint64_t v, int m) { RVu r = U(A_); r.u32[m & 3] = (uint32_t)v; return V(r); }
XS RV X_pinsrq(RV A_, uint64_t v, int m) { RVu r = U(A_); r.u64[m & 1] = v; return V(r); }
XS uint64_t X_pextrb(RV B_, int m) { return U(B_).u8[m & 15]; }
XS uint64_t X_pextrw(RV B_, int m) { return U(B_).u16[m & 7]; }
XS uint64_t X_pextrd(RV B_, int m) { return U(B_).u32[m & 3]; }
XS uint64_t X_pextrq(RV B_, int m) { return U(B_).u64[m & 1]; }
/* SSE4a (AMD APM Vol.4 EXTRQ/INSERTQ): field length 0 means 64; bits 127:64 of the destination are
 * architecturally undefined and are left unchanged (as QEMU; Zen 2 behaviour not documented).
 * length + index > 64 is undefined: the low 64 bits then follow the shift/mask formula. */
XS uint64_t sse4a_mask(int len) { return (len & 63) ? (1ull << (len & 63)) - 1 : ~0ull; }
XS RV X_extrq(RV A_, int len, int idx) { RVu r = U(A_); r.u64[0] = (r.u64[0] >> (idx & 63)) & sse4a_mask(len); return V(r); }
XS RV X_extrq_r(RV A_, RV B_) { RVu b = U(B_); return X_extrq(A_, b.u8[0], b.u8[1]); }
XS RV X_insertq(RV A_, RV B_, int len, int idx) {
    RVu r = U(A_), b = U(B_);
    const uint64_t m = sse4a_mask(len);
    const int sh = idx & 63;
    r.u64[0] = (r.u64[0] & ~(m << sh)) | ((b.u64[0] & m) << sh);
    return V(r);
}
XS RV X_insertq_r(RV A_, RV B_) { RVu b = U(B_); return X_insertq(A_, B_, b.u8[8], b.u8[9]); }
XS uint64_t X_movmskps(RV B_) { RVu b = U(B_); uint64_t r = 0; for (int i = 0; i < 4; ++i) r |= (uint64_t)(b.u32[i] >> 31) << i; return r; }
XS uint64_t X_movmskpd(RV B_) { RVu b = U(B_); return (b.u64[0] >> 63) | ((b.u64[1] >> 63) << 1); }
XS uint64_t X_pmovmskb(RV B_) { RVu b = U(B_); uint64_t r = 0; for (int i = 0; i < 16; ++i) r |= (uint64_t)(b.u8[i] >> 7) << i; return r; }
XS RV X_phminposuw(RV B_) {
    RVu b = U(B_), r;
    memset(&r, 0, 16);
    int k = 0;
    for (int i = 1; i < 8; ++i) if (b.u16[i] < b.u16[k]) k = i;
    r.u16[0] = b.u16[k]; r.u16[1] = (uint16_t)k;
    return V(r);
}
XS RV X_mpsadbw(RV A_, RV B_, int m) {
    RVu a = U(A_), b = U(B_), r;
    int ao = ((m >> 2) & 1) * 4, bo = (m & 3) * 4;
    for (int i = 0; i < 8; ++i) {
        int s = 0;
        for (int j = 0; j < 4; ++j) { int d = a.u8[ao + i + j] - b.u8[bo + j]; s += d < 0 ? -d : d; }
        r.u16[i] = (uint16_t)s;
    }
    return V(r);
}
/* PTEST/VTESTPS/VTESTPD: returns zf | cf<<1 contributions as two "all-zero" booleans per lane. */
XS unsigned X_ptest_z(RV A_, RV B_) { RVu a = U(A_), b = U(B_); return ((a.u64[0] & b.u64[0]) | (a.u64[1] & b.u64[1])) == 0; }
XS unsigned X_ptest_c(RV A_, RV B_) { RVu a = U(A_), b = U(B_); return ((~a.u64[0] & b.u64[0]) | (~a.u64[1] & b.u64[1])) == 0; }
#define XSGN32 0x8000000080000000ull
#define XSGN64 0x8000000000000000ull
XS unsigned X_testps_z(RV A_, RV B_) { RVu a = U(A_), b = U(B_); return (((a.u64[0] & b.u64[0]) | (a.u64[1] & b.u64[1])) & XSGN32) == 0; }
XS unsigned X_testps_c(RV A_, RV B_) { RVu a = U(A_), b = U(B_); return (((~a.u64[0] & b.u64[0]) | (~a.u64[1] & b.u64[1])) & XSGN32) == 0; }
XS unsigned X_testpd_z(RV A_, RV B_) { RVu a = U(A_), b = U(B_); return (((a.u64[0] & b.u64[0]) | (a.u64[1] & b.u64[1])) & XSGN64) == 0; }
XS unsigned X_testpd_c(RV A_, RV B_) { RVu a = U(A_), b = U(B_); return (((~a.u64[0] & b.u64[0]) | (~a.u64[1] & b.u64[1])) & XSGN64) == 0; }
/* AVX permutes within a 128-bit lane */
XS RV X_permilps(RV B_, int m) { return X_pshufd(B_, m); }
XS RV X_permilpd(RV B_, int m) { RVu b = U(B_), r; r.u64[0] = b.u64[m & 1]; r.u64[1] = b.u64[(m >> 1) & 1]; return V(r); }
XS RV X_permilpsv(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 4; ++i) r.u32[i] = a.u32[b.u32[i] & 3]; return V(r); }
XS RV X_permilpdv(RV A_, RV B_) { RVu a = U(A_), b = U(B_), r; for (int i = 0; i < 2; ++i) r.u64[i] = a.u64[(b.u64[i] >> 1) & 1]; return V(r); }
/* AVX2 cross-lane permutes on 256-bit values given as (lo, hi) */
XS RV X_permd(RV lo, RV hi, RV idx, int half) {   /* VPERMD/VPERMPS: dest dword i = src[idx[i] & 7] */
    RVu l = U(lo), h = U(hi), x = U(idx), r;
    for (int i = 0; i < 4; ++i) { unsigned k = x.u32[i] & 7; r.u32[i] = k < 4 ? l.u32[k] : h.u32[k - 4]; }
    (void)half;
    return V(r);
}
XS RV X_permq(RV lo, RV hi, int m, int half) {   /* VPERMQ/VPERMPD imm: qword i = src[m >> 2i & 3] */
    RVu l = U(lo), h = U(hi), r;
    for (int i = 0; i < 2; ++i) { unsigned k = (m >> (2 * (2 * half + i))) & 3; r.u64[i] = k < 2 ? l.u64[k] : h.u64[k - 2]; }
    return V(r);
}
XS RV X_perm2x128(RV alo, RV ahi, RV blo, RV bhi, int sel) { /* sel = 4-bit field of VPERM2F128/I128 */
    if (sel & 8) return VZERO();
    switch (sel & 3) { case 0: return alo; case 1: return ahi; case 2: return blo; default: return bhi; }
}


/* ---- broadcasts / masked memory ops ------------------------------------------------------- */
XS RV X_bcast8(RV B_) { RVu b = U(B_), r; for (int i = 0; i < 16; ++i) r.u8[i] = b.u8[0]; return V(r); }
XS RV X_bcast16(RV B_) { RVu b = U(B_), r; for (int i = 0; i < 8; ++i) r.u16[i] = b.u16[0]; return V(r); }
XS RV X_bcast32(RV B_) { RVu b = U(B_), r; for (int i = 0; i < 4; ++i) r.u32[i] = b.u32[0]; return V(r); }
XS RV X_bcast64(RV B_) { RVu b = U(B_), r; for (int i = 0; i < 2; ++i) r.u64[i] = b.u64[0]; return V(r); }
/* VMASKMOV/VPMASKMOV: masked-off elements are never accessed (no faults), loads give 0 there. */
XS RV X_maskld4(uint64_t a, RV M_) {
    RVu m = U(M_), r; memset(&r, 0, 16);
    for (int i = 0; i < 4; ++i) if (m.u32[i] >> 31) memcpy(&r.u32[i], (const void*)(uintptr_t)(a + 4 * i), 4);
    RECOMP_FENCE_LD(); return V(r);
}
XS RV X_maskld8(uint64_t a, RV M_) {
    RVu m = U(M_), r; memset(&r, 0, 16);
    for (int i = 0; i < 2; ++i) if (m.u64[i] >> 63) memcpy(&r.u64[i], (const void*)(uintptr_t)(a + 8 * i), 8);
    RECOMP_FENCE_LD(); return V(r);
}
XS void X_maskst4(uint64_t a, RV M_, RV S_) {
    RVu m = U(M_), s = U(S_); RECOMP_FENCE_ST();
    for (int i = 0; i < 4; ++i) if (m.u32[i] >> 31) memcpy((void*)(uintptr_t)(a + 4 * i), &s.u32[i], 4);
}
XS void X_maskst8(uint64_t a, RV M_, RV S_) {
    RVu m = U(M_), s = U(S_); RECOMP_FENCE_ST();
    for (int i = 0; i < 2; ++i) if (m.u64[i] >> 63) memcpy((void*)(uintptr_t)(a + 8 * i), &s.u64[i], 8);
}
/* MASKMOVDQU: byte stores to [rdi] where the mask byte's msb is set. */
XS void X_maskmovdqu(uint64_t a, RV S_, RV M_) {
    RVu m = U(M_), s = U(S_); RECOMP_FENCE_ST();
    for (int i = 0; i < 16; ++i) if (m.u8[i] & 0x80) *(volatile uint8_t*)(uintptr_t)(a + i) = s.u8[i];
}


/* ---- REP MOVS / REP STOS ----------------------------------------------------------------- */
/* Element-by-element semantics (incl. overlapping copies that replicate a pattern); runs as one
 * memmove when that gives the same bytes. Fast-string stores are not ordered among themselves on
 * x86, so one fence before and after the whole operation preserves TSO with surrounding code. */
XS void X_rep_movs(uint64_t* rdi, uint64_t* rsi, uint64_t* rcx, int n, int df) {
    uint64_t cnt = *rcx;
    if (!cnt) return;
    const uint64_t bytes = cnt * (uint64_t)n;
    uint64_t d = *rdi, s = *rsi;
    RECOMP_FENCE_ST();
    if (!df) {
        if (d <= s || d >= s + bytes) memmove((void*)(uintptr_t)d, (const void*)(uintptr_t)s, bytes);
        else for (uint64_t i = 0; i < cnt; ++i) memmove((void*)(uintptr_t)(d + i * n), (const void*)(uintptr_t)(s + i * n), (size_t)n);
        *rdi = d + bytes; *rsi = s + bytes;
    } else {
        const uint64_t dl = d - (bytes - n), sl = s - (bytes - n);   /* lowest element addresses */
        if (dl >= sl || dl + bytes <= sl) memmove((void*)(uintptr_t)dl, (const void*)(uintptr_t)sl, bytes);
        else for (uint64_t i = 0; i < cnt; ++i) memmove((void*)(uintptr_t)(d - i * n), (const void*)(uintptr_t)(s - i * n), (size_t)n);
        *rdi = d - bytes; *rsi = s - bytes;
    }
    RECOMP_FENCE_LD();
    *rcx = 0;
}
XS void X_rep_stos(uint64_t* rdi, uint64_t* rcx, uint64_t rax, int n, int df) {
    uint64_t cnt = *rcx;
    if (!cnt) return;
    const uint64_t bytes = cnt * (uint64_t)n;
    uint64_t d = *rdi;
    const uint64_t lo = df ? d - (bytes - n) : d;
    RECOMP_FENCE_ST();
    if (n == 1) memset((void*)(uintptr_t)lo, (int)(rax & 0xff), bytes);
    else for (uint64_t i = 0; i < cnt; ++i) memcpy((void*)(uintptr_t)(lo + i * n), &rax, (size_t)n);  /* little-endian low bytes */
    *rdi = df ? d - bytes : d + bytes;
    *rcx = 0;
}

/* ---- SSE4.2 string compare + CRC32 (recomp_simd.c) ---------------------------------------- */
/* Returns IntRes2 (n bits); flags = cf | zf<<1 | sf<<2 | of<<3. la/lb ignored when implicit. */
unsigned recomp_pcmpstr(RV a, RV b, int64_t la, int64_t lb, int imm, int implicit, unsigned* flags);
XS uint64_t X_pcmpstr_idx(unsigned res, int imm) {
    int n = (imm & 1) ? 8 : 16;
    if (!res) return (uint64_t)n;
    return (imm & 0x40) ? (uint64_t)(31 - __builtin_clz(res)) : (uint64_t)__builtin_ctz(res);
}
XS RV X_pcmpstr_mask(unsigned res, int imm) {
    RVu r;
    memset(&r, 0, 16);
    if (!(imm & 0x40)) { r.u16[0] = (uint16_t)res; return V(r); }
    if (imm & 1) for (int i = 0; i < 8; ++i) r.u16[i] = ((res >> i) & 1) ? 0xffff : 0;
    else for (int i = 0; i < 16; ++i) r.u8[i] = ((res >> i) & 1) ? 0xff : 0;
    return V(r);
}
XS uint32_t recomp_crc32c(uint32_t crc, uint64_t v, int bytes) {
    for (int k = 0; k < bytes; ++k) {
        crc ^= (uint8_t)(v >> (8 * k));
        for (int j = 0; j < 8; ++j) crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1)));
    }
    return crc;
}

#ifdef __cplusplus
}
#endif
#endif
