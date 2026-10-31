/* recomp_x87.h — x87 FPU for recompiled code (item RC-X87).
 *
 * Software 80-bit extended precision, bit-exact, no host long double and no host FP environment:
 * exact integer arithmetic on 64/128-bit significands (recomp_x87.c), rounded once to the
 * precision-control width under the rounding control.
 *
 * Architectural rules implemented (Intel SDM Vol.1 ch.4.9 + ch.8, Vol.2 instruction pages;
 * AMD APM Vol.1 ch.6 + Vol.5 x87 reference; the PS5 CPU is AMD Zen 2):
 *   - FCW: exception masks (IM DM ZM OM UM PM), PC (24/53/64 bits; applies to FADD FSUB FSUBR FMUL
 *     FDIV FDIVR and their P/I forms, and FSQRT, only), RC (nearest-even, down, up, chop).
 *   - FSW: IE DE ZE OE UE PE, SF, ES, B, C0..C3, TOP. C1 = 1 when the delivered result was rounded up
 *     in magnitude (inexact), 0 otherwise; C1 = 1/0 on stack overflow/underflow.
 *   - Abridged tag byte (FXSAVE format, PHYSICAL-register indexed) in RecompCtx.ftw; the full
 *     2-bit tag word (FNSTENV/FNSAVE) is derived from it and the register contents.
 *   - Masked responses: real indefinite (0xFFFF C000000000000000) on invalid, integer indefinite on
 *     out-of-range integer stores, x87 NaN rule (QNaN over SNaN, else larger significand, else the
 *     positive one; quieted), unsupported encodings (unnormal, pseudo-NaN, pseudo-infinity) are
 *     invalid operands, pseudo-denormals are denormal operands. Underflow tininess is detected after
 *     rounding (unbounded exponent, destination precision); masked UE needs tiny AND inexact.
 *   - Unmasked responses: IE/DE/ZE leave the destination, the stack and TOP unchanged; OE/UE deliver
 *     a register result with the exponent re-biased by 24576 (a memory store is suppressed, no pop);
 *     PE delivers the rounded result. Each sets ES and B. The NEXT waiting x87 instruction raises
 *     #MF (vector 16) precisely: the lifter emits X87_PENDING(c) before every waiting instruction.
 *   - Stack: push onto a valid register = stack overflow (IE|SF, C1=1, masked: indefinite pushed);
 *     reading an empty register = stack underflow (IE|SF, C1=0, masked: indefinite result).
 *   - Transcendentals: argument reduction for FSIN/FCOS/FSINCOS/FPTAN by the 66-bit pi approximation
 *     that Intel documents (SDM Vol.1 8.3.8) and that Zen/Zen 2 also use; |x| >= 2^63 sets C2 and
 *     leaves ST(0). Function values are computed in 128-bit precision and rounded once under RC, i.e.
 *     within the manuals' 1-ulp bound (APM Vol.1 6.4.5.1). Bit-identity with Zen 2 microcode in the
 *     last ulp is not guaranteed (documented exception, item RC-X87).
 * State lives in RecompCtx (fcw, fsw with TOP, ftw, fop, fip, fdp, st[i] = ST(i) in 16-byte slots,
 * the register file rotating on push/pop so empty registers keep their physical contents).
 * MMX: MMX instructions alias R[i] significands; x87_mmx_enter() (TOP=0, all tags valid) and
 * x87_emms() implement the transitions (SDM Vol.1 9.5). */
#ifndef RECOMP_X87_H
#define RECOMP_X87_H

#include <stdint.h>
#include "recomp_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* FSW bits */
#define X87_IE 0x0001u
#define X87_DE 0x0002u
#define X87_ZE 0x0004u
#define X87_OE 0x0008u
#define X87_UE 0x0010u
#define X87_PE 0x0020u
#define X87_SF 0x0040u
#define X87_ES 0x0080u
#define X87_C0 0x0100u
#define X87_C1 0x0200u
#define X87_C2 0x0400u
#define X87_C3 0x4000u
#define X87_B 0x8000u

/* An unmasked exception is pending: the next waiting x87 instruction (and FWAIT) raises #MF. */
#define X87_PENDING(c) __builtin_expect(((c)->fsw & X87_ES) != 0, 0)

enum { X87_ADD, X87_SUB, X87_SUBR, X87_MUL, X87_DIV, X87_DIVR };
/* memory operand kinds of arithmetic / compare forms */
enum { X87_M32, X87_M64, X87_I16, X87_I32, X87_I64 };

/* ---- loads (push) ---- */
void x87_fld_st(RecompCtx* c, int i);
void x87_fld_f32(RecompCtx* c, uint32_t v);
void x87_fld_f64(RecompCtx* c, uint64_t v);
void x87_fld_f80(RecompCtx* c, uint64_t m, uint16_t se);
void x87_fild(RecompCtx* c, int64_t v);
void x87_fbld(RecompCtx* c, uint64_t lo, uint16_t hi);
void x87_fldconst(RecompCtx* c, int which); /* 0 fld1 1 fldz 2 fldpi 3 fldl2e 4 fldln2 5 fldl2t 6 fldlg2 */

/* ---- stores: return 1 when the memory store must happen (value in *out); 'pop' after a P form.
 * A suppressed store (unmasked exception) never pops. */
int x87_fst_st(RecompCtx* c, int i, int pop);
int x87_fst_f32(RecompCtx* c, uint32_t* out, int pop);
int x87_fst_f64(RecompCtx* c, uint64_t* out, int pop);
int x87_fst_f80(RecompCtx* c, uint64_t* m, uint16_t* se, int pop);
int x87_fist(RecompCtx* c, uint64_t* out, int bits, int truncate, int pop); /* bits 16/32/64; fisttp: truncate */
int x87_fbstp(RecompCtx* c, uint64_t* lo, uint16_t* hi);

/* ---- arithmetic: ST(d) = ST(d) op ST(s) (pop after a P form); ST0 = ST0 op mem ---- */
void x87_arith(RecompCtx* c, int op, int d, int s, int pop);
void x87_arith_mem(RecompCtx* c, int op, int kind, uint64_t raw);
void x87_fsqrt(RecompCtx* c);
void x87_fabs(RecompCtx* c);
void x87_fchs(RecompCtx* c);
void x87_frndint(RecompCtx* c);
void x87_fscale(RecompCtx* c);
void x87_fxtract(RecompCtx* c);
void x87_fprem(RecompCtx* c, int ieee); /* ieee: FPREM1 */
void x87_ftst(RecompCtx* c);
void x87_fxam(RecompCtx* c);
void x87_fxch(RecompCtx* c, int i);
/* transcendental */
void x87_f2xm1(RecompCtx* c);
void x87_fyl2x(RecompCtx* c);
void x87_fyl2xp1(RecompCtx* c);
void x87_fptan(RecompCtx* c);
void x87_fpatan(RecompCtx* c);
void x87_fsin(RecompCtx* c);
void x87_fcos(RecompCtx* c);
void x87_fsincos(RecompCtx* c);

/* ---- compares: FCOM/FUCOM family set C0 C2 C3 (pops = 0, 1, 2); FCOMI family returns the
 * RFLAGS image ZF | PF<<1 | CF<<2 for the lifter, which also clears OF SF AF (SDM) in every case;
 * 0x80 = unmasked IE: ZF PF CF left unchanged, OF SF AF still cleared (SDM: "regardless of whether an
 * invalid-operation exception is detected"). ---- */
void x87_fcom_st(RecompCtx* c, int i, int unordered, int pops);
void x87_fcom_mem(RecompCtx* c, int kind, uint64_t raw, int pops);
unsigned x87_fcomi(RecompCtx* c, int i, int unordered, int pop);
void x87_fcmov(RecompCtx* c, int i, int take);

/* ---- control ---- */
void x87_ffree(RecompCtx* c, int i, int pop); /* pop: FFREEP */
void x87_fincstp(RecompCtx* c, int d);       /* d = +1 FINCSTP, -1 FDECSTP */
void x87_fninit(RecompCtx* c);
void x87_fnclex(RecompCtx* c);
void x87_fldcw(RecompCtx* c, uint16_t v);
/* full 2-bit tag word (00 valid, 01 zero, 10 special, 11 empty) and its inverse for FLDENV/FRSTOR */
uint16_t x87_full_tag(const RecompCtx* c);
uint8_t x87_abridge_tag(uint16_t full);

/* ---- environment / state images (guest memory at linear address a; 64-bit mode formats) ----
 * FNSTENV/FLDENV: 28-byte protected-mode 32-bit image (o16: 14-byte image).
 * FNSAVE/FRSTOR: environment + 8 x 10-byte ST(i) (FNSAVE then initialises like FNINIT).
 * FXSAVE/FXRSTOR: 512-byte image, rex64 = 64-bit FIP/FDP form (FXSAVE64). FXRSTOR #GP on reserved
 *   MXCSR bits is checked by the caller (x87_fxrstor returns 0 on such a fault, before any change). */
void x87_fnstenv(RecompCtx* c, uint64_t a, int o16);
void x87_fldenv(RecompCtx* c, uint64_t a, int o16);
void x87_fnsave(RecompCtx* c, uint64_t a, int o16);
void x87_frstor(RecompCtx* c, uint64_t a, int o16);
void x87_fxsave(RecompCtx* c, uint64_t a, int rex64);
int x87_fxrstor(RecompCtx* c, uint64_t a, int rex64);

/* XSAVE family, XCR0 = 0x7 (x87 | SSE | AVX). rfbm = EDX:EAX; compact: XSAVEC. XSAVEOPT is XSAVE.
 * x87_xrstor returns 0 for #GP (reserved header bits, or reserved MXCSR bits when MXCSR is loaded),
 * before any state change. MXCSR follows the SDM per form: standard saves/loads it when RFBM[1] | RFBM[2];
 * compacted only with SSE state (XSAVEC TO_BE_SAVED[1], XRSTOR TO_BE_RESTORED[1]; SSE init -> 1F80H).
 * The caller checks 64-byte alignment; none of these checks FSW.ES. x87_xinuse = XGETBV(ECX=1). */
uint64_t x87_xinuse(const RecompCtx* c);
void x87_xsave(RecompCtx* c, uint64_t a, uint64_t rfbm, int compact);
int x87_xrstor(RecompCtx* c, uint64_t a, uint64_t rfbm);

/* ---- MMX aliasing (SDM Vol.1 9.5) ---- */
void x87_mmx_enter(RecompCtx* c); /* any MMX instruction: TOP = 0, all tags valid */
void x87_emms(RecompCtx* c);      /* EMMS: all tags empty */
/* MMX register i is the significand of PHYSICAL register R[i]; a write sets its exponent word to
 * 0xFFFF (SDM Vol.1 9.5.1). */
uint64_t x87_mm_read(RecompCtx* c, int i);
void x87_mm_write(RecompCtx* c, int i, uint64_t v);

#ifdef __cplusplus
}
#endif
#endif
