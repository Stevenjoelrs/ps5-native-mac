/*
 * difftest_abi.h — Differential-testing runner ABI (version 1)
 *
 * This header is the contract between the portable difftest driver
 * (runner/dt_driver.c) and an execution backend. Two backends exist:
 *
 *   - runner/backend_x86_64.c + backend_x86_64.S : executes the original
 *     x86-64 snippet natively (reference / golden generator).
 *   - the recompiler's backend (owned by recomp/): executes the
 *     AOT-recompiled arm64 version of the same snippet.
 *
 * Both are linked against the SAME driver, read the SAME corpus file
 * (corpus/corpus.dtbin) and write results in the SAME format, which
 * tools/dt_compare.py compares against golden/<cat>.jsonl.
 *
 * Everything is little-endian. All structs have fixed offsets (asserted
 * below) so they can be produced/consumed from Python, C, or asm.
 * See abi/RUNNER_ABI.md for the full specification.
 */
#ifndef DIFFTEST_ABI_H
#define DIFFTEST_ABI_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DT_ABI_VERSION      1u

/* Guest address-space layout shared by every test. */
#define DT_ARENA_BASE       0x0000000700000000ull  /* data/stack arena (guest VA) */
#define DT_ARENA_SIZE       0x10000ull             /* 64 KiB                      */
#define DT_DEFAULT_RSP      (DT_ARENA_BASE + 0xF000ull)
#define DT_CODE_BASE        0x0000000600000000ull  /* snippets are linked here    */

/* Deterministic arena fill applied before each test (then the test's patches). */
static inline uint8_t dt_arena_pattern(uint32_t off) {
    return (uint8_t)(off * 0x9Du + (off >> 8) * 0x3Bu + 0x5Au);
}

/* GPR index = x86 register encoding number. */
enum {
    DT_RAX = 0, DT_RCX, DT_RDX, DT_RBX, DT_RSP, DT_RBP, DT_RSI, DT_RDI,
    DT_R8, DT_R9, DT_R10, DT_R11, DT_R12, DT_R13, DT_R14, DT_R15
};

/* RFLAGS bits that tests may define. */
#define DT_CF  0x0001u
#define DT_PF  0x0004u
#define DT_AF  0x0010u
#define DT_ZF  0x0040u
#define DT_SF  0x0080u
#define DT_DF  0x0400u
#define DT_OF  0x0800u
#define DT_STATUS_FLAGS (DT_CF|DT_PF|DT_AF|DT_ZF|DT_SF|DT_OF)

/* Exception classes (x86 vector semantics, independent of host signals). */
enum dt_exception {
    DT_EXC_NONE = 0,
    DT_EXC_DE   = 1,   /* #DE divide error (div by 0, quotient overflow)   */
    DT_EXC_UD   = 2,   /* #UD invalid opcode                               */
    DT_EXC_GP   = 3,   /* #GP (e.g. misaligned cmpxchg16b / movaps)        */
    DT_EXC_PF   = 4,   /* #PF access outside mapped memory                 */
    DT_EXC_AC   = 5,   /* #AC alignment check                              */
    DT_EXC_BP   = 6,   /* int3                                             */
    DT_EXC_XM   = 7,   /* #XM unmasked SIMD FP exception                   */
    DT_EXC_MF   = 8,   /* #MF unmasked x87 exception                       */
    DT_EXC_OTHER = 15
};

/* dt_state.valid bits: which parts of a *result* state are meaningful. */
#define DT_VALID_GPR        0x01u
#define DT_VALID_RFLAGS     0x02u
#define DT_VALID_XMM        0x04u   /* low 128 bits of each ymm */
#define DT_VALID_YMM_HI     0x08u   /* high 128 bits of each ymm */
#define DT_VALID_X87        0x10u
#define DT_VALID_MXCSR      0x20u
#define DT_VALID_ALL        0x3Fu

/*
 * Architectural state. 816 bytes. The x87 part mirrors the FXSAVE image:
 *   fsw holds TOP in bits 13:11; ftw is the *abridged* tag byte indexed by
 *   PHYSICAL register (bit p = 1 -> R[p] valid); st[i] is ST(i), i.e. the
 *   physical register R[(TOP+i)&7]; bytes 0..9 hold the 80-bit value
 *   (64-bit significand little-endian, then 16-bit sign/exponent), bytes
 *   10..15 are zero.
 * ymm[r] bytes 0..15 are xmm r, bytes 16..31 the upper lane.
 */
typedef struct dt_state {
    uint64_t gpr[16];        /* 0x000 */
    uint64_t rflags;         /* 0x080 */
    uint32_t mxcsr;          /* 0x088 */
    uint32_t exception;      /* 0x08C  enum dt_exception (results only)        */
    uint64_t fault_off;      /* 0x090  faulting RIP - code_addr (results only)  */
    uint16_t fcw;            /* 0x098 */
    uint16_t fsw;            /* 0x09A */
    uint8_t  ftw;            /* 0x09C  abridged, physical-register indexed      */
    uint8_t  _pad0[3];       /* 0x09D */
    uint8_t  st[8][16];      /* 0x0A0 */
    uint8_t  ymm[16][32];    /* 0x120 */
    uint32_t valid;          /* 0x320  DT_VALID_* (results only)                */
    uint32_t _pad1[3];       /* 0x324 */
} dt_state;                  /* 0x330 */

/* One test as loaded from corpus.dtbin by the driver. */
typedef struct dt_patch {
    uint32_t off;            /* arena offset */
    uint32_t len;
    const uint8_t *data;
} dt_patch;

typedef struct dt_test {
    uint32_t       index;     /* position in corpus                          */
    char           id[64];    /* NUL-terminated, e.g. "alu.add.r64.0007"     */
    uint64_t       code_addr; /* guest VA of first instruction               */
    uint32_t       code_len;  /* guest VA code_addr+code_len is the EXIT     */
    uint32_t       flags;     /* DT_TF_* */
    const uint8_t *code;      /* code_len bytes of x86-64 machine code       */
    dt_state       init;      /* initial architectural state                 */
    uint32_t       n_patches;
    const dt_patch *patches;
} dt_test;

#define DT_TF_EXPECT_FAULT  0x1u  /* informational: golden expects an exception */
#define DT_TF_LITMUS        0x2u  /* a litmus-test thread body                    */
#define DT_TF_USES_X87      0x4u
#define DT_TF_USES_AVX      0x8u

/*
 * ===== Backend interface: what an execution backend must implement =====
 *
 * dt_backend_init  : called once per process before any test. Return 0 on
 *                    success. `arena` is the host pointer of the 64 KiB arena;
 *                    the driver maps it at host VA == DT_ARENA_BASE when the
 *                    OS allows (Linux, macOS arm64), so identity guest mapping
 *                    works, but a backend must not assume it and should use
 *                    `arena` to translate guest VA DT_ARENA_BASE+o -> arena+o.
 *
 * dt_backend_run   : execute test `t` starting from `*st` (already a copy of
 *                    t->init) against `arena` (already filled with the pattern
 *                    plus t's patches). Execution begins at t->code_addr and
 *                    ends when control reaches t->code_addr + t->code_len.
 *                    On return `*st` must hold the final state, `valid` set
 *                    to the parts it could capture, `exception` = DT_EXC_NONE
 *                    or the x86 exception raised (precise: registers as they
 *                    were BEFORE the faulting instruction, fault_off = its
 *                    offset from code_addr). Must be thread-safe: litmus tests
 *                    call it concurrently from several threads that share one
 *                    arena, each with its own dt_state.
 *                    Return 0 on success, nonzero only for a harness failure
 *                    (e.g. recompiler has no code for this test -> the driver
 *                    records it as a hard failure, never as a pass).
 *
 * dt_backend_name  : short identifier written into the results header.
 */
int         dt_backend_init(uint8_t *arena, uint64_t arena_size);
/* Optional (weak): called once in every litmus worker thread before its
 * first dt_backend_run (e.g. to install a per-thread signal altstack). */
int         dt_backend_thread_init(void) __attribute__((weak));
int         dt_backend_run(const dt_test *t, dt_state *st, uint8_t *arena);
const char *dt_backend_name(void);

/* ===== File formats (see RUNNER_ABI.md §4) ===== */
#define DT_CORPUS_MAGIC  "DTCORPS1"
#define DT_RESULT_MAGIC  "DTRESLT1"

typedef struct dt_file_header {
    char     magic[8];
    uint32_t version;        /* DT_ABI_VERSION */
    uint32_t count;
    uint64_t arena_base;
    uint64_t arena_size;
    uint64_t code_base;
    char     producer[32];   /* corpus: generator id; results: backend name */
} dt_file_header;            /* 72 bytes */

typedef struct dt_corpus_rec {
    char     id[64];
    uint64_t code_addr;
    uint32_t code_len;       /* followed by code bytes padded to 8         */
    uint32_t n_patches;      /* then n_patches x {u32 off,u32 len,data pad8} */
    uint32_t flags;
    uint32_t _pad;
    dt_state init;
} dt_corpus_rec;             /* 64+8+16+816 = 904 bytes */

typedef struct dt_result_rec {
    char     id[64];
    uint32_t status;         /* 0 ran, 1 backend error (counts as FAIL)     */
    uint32_t n_changes;      /* then n_changes x {u32 off,u32 len,data pad8} */
    dt_state final;          /* changes = arena bytes != initial arena       */
} dt_result_rec;             /* 64+8+816 = 888 bytes */

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(dt_state, rflags) == 0x80, "abi");
_Static_assert(offsetof(dt_state, mxcsr) == 0x88, "abi");
_Static_assert(offsetof(dt_state, fault_off) == 0x90, "abi");
_Static_assert(offsetof(dt_state, fcw) == 0x98, "abi");
_Static_assert(offsetof(dt_state, st) == 0xA0, "abi");
_Static_assert(offsetof(dt_state, ymm) == 0x120, "abi");
_Static_assert(offsetof(dt_state, valid) == 0x320, "abi");
_Static_assert(sizeof(dt_state) == 0x330, "abi");
_Static_assert(sizeof(dt_file_header) == 72, "abi");
_Static_assert(sizeof(dt_corpus_rec) == 904, "abi");
_Static_assert(sizeof(dt_result_rec) == 888, "abi");
#endif

#ifdef __cplusplus
}
#endif
#endif /* DIFFTEST_ABI_H */
