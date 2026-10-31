/*
 * guest_state.h — THE guest x86-64 architectural state shared by every workstream (proposal, R-7).
 *
 * One struct, one layout, used by:
 *   - recompiled code and recomp_rt (recomp/: today `RecompCtx`, recomp-simd/: `RecompCtx` + mxcsr/ymm),
 *   - the ABI bridge thunks, GuestFn host->guest calls, the fault handler and libkernel
 *     (runtime/: today `rt_guest_context` in bridge/include/rt/guest_context.h),
 *   - the difftest backend (difftest/abi/difftest_abi.h `dt_state` copies field by field; see
 *     shared/tests/test_guest_state.c).
 *
 * Layout rules (normative; every offset is _Static_assert-ed below so emitted arm64 code and asm can use
 * immediate offsets):
 *   - Prefix-compatible with recomp-simd's RecompCtx: gpr/r, the seven flag bytes, fs_base, gs_base,
 *     rip/last_pc, thread/host_tls, mxcsr and ymm keep the offsets the recompiler already emits, and the
 *     recompiler's field names are available as anonymous-union aliases, so adopting this header is
 *     `typedef rt_guest_state RecompCtx;` with no lifter change.
 *   - GPR order is the x86 register encoding (rax=0 … r15=15), as in RecompCtx.r and dt_state.gpr.
 *   - RFLAGS: the six status flags and DF live unpacked, one byte each holding 0 or 1, because that is
 *     what the lifter computes and spills; every other RFLAGS bit (bit 1 = 1, IF, AC, ID, …) lives in
 *     `rflags_other`. The architectural value is rt_gs_get_rflags(); rt_gs_set_rflags() splits one.
 *     Nobody may read or write status bits through rflags_other.
 *   - ymm[r] bytes 0..15 are xmm r, bytes 16..31 the upper lane (VEX.128 writes zero bytes 16..31).
 *   - MXCSR is the value stmxcsr would return. x87: fcw/fsw/ftw/fop/fip/fdp as in the FXSAVE image
 *     (fsw holds TOP in bits 13:11; ftw is the abridged tag byte indexed by PHYSICAL register), st[i] is
 *     ST(i) = R[(TOP+i)&7], bytes 0..9 the 80-bit value (64-bit significand LE, then sign/exponent),
 *     bytes 10..15 zero. Identical conventions to difftest's dt_state.
 *   - fs_base/gs_base: guest TCB / gs segment base; every fs:/gs: operand is base + ea (ABI_BRIDGE §7).
 *   - 64-byte alignment, size 0x380. New fields go into `reserved` only, never by moving a field.
 *
 * Build check: cc -std=c11 -Wall -Wextra -Werror tests/test_guest_state.c && c++ -std=c++20 -x c++ …
 */
#ifndef RT_GUEST_STATE_H
#define RT_GUEST_STATE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
#define RT_GS_ALIGNAS(n) alignas(n)
#define RT_GS_ALIGNOF(t) alignof(t)
#define RT_GS_STATIC_ASSERT static_assert
extern "C" {
#else
#define RT_GS_ALIGNAS(n) _Alignas(n)
#define RT_GS_ALIGNOF(t) _Alignof(t)
#define RT_GS_STATIC_ASSERT _Static_assert
#endif

#define RT_GS_VERSION 1u

enum rt_gs_gpr {
    RT_GS_RAX = 0, RT_GS_RCX, RT_GS_RDX, RT_GS_RBX, RT_GS_RSP, RT_GS_RBP, RT_GS_RSI, RT_GS_RDI,
    RT_GS_R8, RT_GS_R9, RT_GS_R10, RT_GS_R11, RT_GS_R12, RT_GS_R13, RT_GS_R14, RT_GS_R15,
    RT_GS_GPR_COUNT
};

/* RFLAGS bit positions. */
#define RT_GS_CF 0x0001u
#define RT_GS_PF 0x0004u
#define RT_GS_AF 0x0010u
#define RT_GS_ZF 0x0040u
#define RT_GS_SF 0x0080u
#define RT_GS_DF 0x0400u
#define RT_GS_OF 0x0800u
#define RT_GS_UNPACKED_FLAGS (RT_GS_CF | RT_GS_PF | RT_GS_AF | RT_GS_ZF | RT_GS_SF | RT_GS_DF | RT_GS_OF)
#define RT_GS_RFLAGS_RESERVED1 0x0002u /* bit 1 always reads as 1 */
#define RT_GS_RFLAGS_IF 0x0200u        /* user mode always runs with IF = 1 */

/* Power-on / FreeBSD-amd64 process-start values (__INITIAL_NPXCW__, __INITIAL_MXCSR__). */
#define RT_GS_INIT_MXCSR 0x1F80u
#define RT_GS_INIT_FCW 0x037Fu
#define RT_GS_INIT_RFLAGS_OTHER (RT_GS_RFLAGS_RESERVED1 | RT_GS_RFLAGS_IF)

typedef struct rt_guest_state {
    union { uint64_t gpr[RT_GS_GPR_COUNT]; uint64_t r[RT_GS_GPR_COUNT]; };  /* 0x000 (r: RecompCtx name) */
    uint8_t  cf, pf, af, zf, sf, of, df;  /* 0x080 status flags + DF, each 0 or 1                    */
    uint8_t  flags_reserved;               /* 0x087 must stay 0 (RecompCtx pad_)                     */
    uint64_t fs_base;                      /* 0x088 guest TCB address                                 */
    uint64_t gs_base;                      /* 0x090                                                   */
    union { uint64_t rip; uint64_t last_pc; };  /* 0x098 guest PC of the current crossing / fault     */
    union { void* thread; void* host_tls; };    /* 0x0A0 owning GuestThread* (runtime-private)        */
    uint32_t mxcsr;                        /* 0x0A8                                                   */
    uint16_t fcw;                          /* 0x0AC x87 control word                                  */
    uint16_t fsw;                          /* 0x0AE x87 status word, TOP in bits 13:11                */
    uint64_t rflags_other;                 /* 0x0B0 RFLAGS minus RT_GS_UNPACKED_FLAGS                 */
    uint8_t  ftw;                          /* 0x0B8 abridged tag byte, physical-register indexed      */
    uint8_t  x87_reserved;                 /* 0x0B9                                                   */
    uint16_t fop;                          /* 0x0BA last x87 opcode (11 bits)                         */
    uint32_t atomic_slot;                  /* 0x0BC locked-op slot index, 0 = none (RC-MEM-SPLITLOCK) */
    RT_GS_ALIGNAS(64) uint8_t ymm[16][32]; /* 0x0C0 xmm r = bytes 0..15, upper lane 16..31            */
    uint8_t  st[8][16];                    /* 0x2C0 ST(i), 80-bit in 16-byte slots                    */
    uint64_t fip;                          /* 0x340 last x87 instruction pointer                      */
    uint64_t fdp;                          /* 0x348 last x87 data pointer                             */
    uint64_t host_sp_top;                  /* 0x350 top of this thread's host stack (bridge)          */
    uint64_t pending_signals;              /* 0x358 async guest signals, bit n = signal n+1 (bridge)  */
    /* Recompiler-private module context.  This lives in the reserved tail so
     * the architectural prefix stays byte-for-byte compatible with the
     * bridge, signal frame and difftest snapshots.  A zero-initialised state
     * has module_load_bias_valid == 0 and therefore retains the historical
     * process-global load-bias behaviour. */
    uint64_t module_load_bias;             /* 0x360 runtime - link-time address bias                  */
    uint8_t  module_load_bias_valid;       /* 0x368 0 = use the process-global load bias              */
    uint8_t  module_load_bias_pad[7];      /* 0x369                                                   */
    /* A non-zero value requests an indirect entry at this guest address.  It
     * lives in the existing private tail so bridge/signal/difftest ABI stays
     * byte-for-byte unchanged.  Generated functions consume and clear it
     * before jumping to an interior basic block. */
    uint64_t dispatch_pc;                   /* 0x370 guest target for interior-entry dispatch         */
    uint64_t module_context_reserved;      /* 0x378                                                   */
} rt_guest_state;                          /* 0x380 */

RT_GS_STATIC_ASSERT(sizeof(void*) == 8, "64-bit hosts only");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, gpr) == 0x000, "gpr");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, r) == 0x000, "r");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, cf) == 0x080, "cf");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, df) == 0x086, "df");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, fs_base) == 0x088, "fs_base");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, gs_base) == 0x090, "gs_base");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, rip) == 0x098, "rip");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, last_pc) == 0x098, "last_pc");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, thread) == 0x0A0, "thread");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, mxcsr) == 0x0A8, "mxcsr");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, fcw) == 0x0AC, "fcw");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, fsw) == 0x0AE, "fsw");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, rflags_other) == 0x0B0, "rflags_other");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, ftw) == 0x0B8, "ftw");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, fop) == 0x0BA, "fop");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, ymm) == 0x0C0, "ymm");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, st) == 0x2C0, "st");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, fip) == 0x340, "fip");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, fdp) == 0x348, "fdp");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, host_sp_top) == 0x350, "host_sp_top");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, pending_signals) == 0x358, "pending_signals");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, module_load_bias) == 0x360, "module_load_bias");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, module_load_bias_valid) == 0x368, "module_load_bias_valid");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, dispatch_pc) == 0x370, "dispatch_pc");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_state, module_context_reserved) == 0x378, "module_context_reserved");
RT_GS_STATIC_ASSERT(sizeof(rt_guest_state) == 0x380, "size");
RT_GS_STATIC_ASSERT(RT_GS_ALIGNOF(rt_guest_state) == 64, "alignment");

/* Architectural RFLAGS from the split representation. */
static inline uint64_t rt_gs_get_rflags(const rt_guest_state* s) {
    return (s->rflags_other & ~(uint64_t)RT_GS_UNPACKED_FLAGS) | RT_GS_RFLAGS_RESERVED1 |
           ((uint64_t)(s->cf & 1u) << 0) | ((uint64_t)(s->pf & 1u) << 2) | ((uint64_t)(s->af & 1u) << 4) |
           ((uint64_t)(s->zf & 1u) << 6) | ((uint64_t)(s->sf & 1u) << 7) | ((uint64_t)(s->df & 1u) << 10) |
           ((uint64_t)(s->of & 1u) << 11);
}

/* Store an architectural RFLAGS value (popfq, signal return, difftest initial state). */
static inline void rt_gs_set_rflags(rt_guest_state* s, uint64_t v) {
    s->cf = (uint8_t)((v >> 0) & 1u);
    s->pf = (uint8_t)((v >> 2) & 1u);
    s->af = (uint8_t)((v >> 4) & 1u);
    s->zf = (uint8_t)((v >> 6) & 1u);
    s->sf = (uint8_t)((v >> 7) & 1u);
    s->df = (uint8_t)((v >> 10) & 1u);
    s->of = (uint8_t)((v >> 11) & 1u);
    s->rflags_other = (v & ~(uint64_t)RT_GS_UNPACKED_FLAGS) | RT_GS_RFLAGS_RESERVED1;
}

/* Process-start state: everything zero except MXCSR, FCW, RFLAGS bit 1 and IF, and an empty x87 stack. */
static inline void rt_gs_init(rt_guest_state* s) {
    memset(s, 0, sizeof *s);
    s->mxcsr = RT_GS_INIT_MXCSR;
    s->fcw = RT_GS_INIT_FCW;
    s->rflags_other = RT_GS_INIT_RFLAGS_OTHER;
}

#ifdef __cplusplus
}
#endif

#endif /* RT_GUEST_STATE_H */
