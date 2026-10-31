/*
 * module_abi.h — the contract between a recompiled module dylib (produced by ps5link) and the loader
 * runtime (libldr_rt). C only, so the generated glue compiles as C and the runtime as C++.
 *
 * A module dylib contains:
 *   - the recompiled code (recompc output: one `void f_<addr>(RecompCtx*)` per guest function and the sorted
 *     `recomp_table`), compiled with -fvisibility=hidden;
 *   - the module shim (src/rt/module_shim.c): definitions of recomp_load_bias, recomp_lookup, recomp_resolve,
 *     recomp_call_indirect, recomp_bad_jump, recomp_trap, recomp_div_fault, recomp_syscall, recomp_guest_call,
 *     all hidden, forwarding to the loader through `ldr_runtime` (no undefined symbols in the dylib);
 *   - the generated glue (ps5link): the guest image (segment bytes via .incbin, raw Elf64_Rela records), the
 *     symbol/import/export tables, one named abort thunk per import missing at build time, and exactly one
 *     default-visibility symbol, `ldr_module_descriptor`, of type ldr_module_desc.
 *
 * The loader dlopen()s the dylib, reads the descriptor, places the guest image in the guest arena at
 * base + p_vaddr (identity mapping: guest VA == host VA), writes base into *bias_slot and the runtime into
 * *runtime_slot, applies relocations, registers the function table, sets up TLS and runs initialisers.
 * Nothing in a module is ever host-executable guest bytes: segment copies are data (the no-run-time-translation rule).
 *
 * Versioning: any layout change bumps LDR_MODULE_ABI_VERSION; the loader refuses a mismatch.
 */
#ifndef LDR_MODULE_ABI_H
#define LDR_MODULE_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LDR_MODULE_ABI_VERSION 3u  /* 3: process-parameter range is carried by executable descriptors */
#define LDR_DESCRIPTOR_SYMBOL "ldr_module_descriptor"

/* Function signature of every recompiled guest function and of every host-export thunk. The argument
 * is the calling thread's guest state (shared/guest_state.h rt_guest_state; recompc's RecompCtx is a
 * layout-compatible prefix of it). */
typedef void (*ldr_guest_fn)(void* ctx);

/* recompc's RecompEntry layout (recomp/runtime/recomp_rt.h): sorted by guest link address. */
typedef struct ldr_fn_entry {
    uint64_t guest;
    ldr_guest_fn fn;
    const char* name;
} ldr_fn_entry;

enum {
    LDR_SEG_R = 4, LDR_SEG_W = 2, LDR_SEG_X = 1 /* p_flags; X is recorded, never applied to host memory */
};

typedef struct ldr_segment {
    uint64_t vaddr;     /* link address (p_vaddr) */
    uint64_t memsz;
    uint64_t filesz;
    uint32_t flags;     /* LDR_SEG_* */
    uint32_t reserved;
    const uint8_t* data; /* filesz bytes */
} ldr_segment;

/* Elf64_Rela as stored in the PS5 file (r_info = sym << 32 | type). */
typedef struct ldr_rela {
    uint64_t offset;
    uint64_t info;
    int64_t addend;
} ldr_rela;

enum ldr_import_build_status {
    LDR_IMPORT_HOST = 0,        /* resolved at build time against the PRX manifest */
    LDR_IMPORT_GUEST = 1,       /* resolved at build time against another guest module */
    LDR_IMPORT_MISSING = 2,     /* nobody provides it at build time: bound to `missing_thunk` */
    LDR_IMPORT_UNCHECKED = 3,   /* no manifest was given to ps5link */
};

typedef struct ldr_import {
    const char* nid;
    const char* library;        /* library name from DT_SCE_IMPORT_LIB ("" if the name has no ids) */
    const char* module;         /* module name from DT_SCE_NEEDED_MODULE */
    const char* name;           /* known export name or NULL */
    uint32_t sym_type;          /* STT_* */
    uint32_t build_status;      /* ldr_import_build_status */
    ldr_guest_fn missing_thunk; /* named abort thunk, aborts with nid/library/name */
} ldr_import;

typedef struct ldr_symbol {
    const char* nid;            /* "" for the null symbol */
    uint64_t value;
    uint64_t size;
    uint8_t type, bind;         /* STT_*, STB_* */
    uint16_t shndx;             /* 0 = undefined */
    uint32_t import_index;      /* index into imports for an undefined symbol, else UINT32_MAX */
    uint32_t export_index;      /* index into exports for a defined global symbol, else UINT32_MAX */
} ldr_symbol;

typedef struct ldr_export {
    const char* nid;
    const char* library;        /* from DT_SCE_EXPORT_LIB */
    uint64_t value;             /* link address (or TLS offset for STT_TLS) */
    uint64_t size;
    uint8_t type, bind;
    uint16_t reserved;
} ldr_export;

typedef struct ldr_tls_template {
    uint64_t present;
    uint64_t vaddr;             /* initialisation image (link address, inside a segment) */
    uint64_t filesz, memsz, align;
} ldr_tls_template;

struct ldr_runtime;

typedef struct ldr_module_desc {
    uint32_t abi_version;       /* LDR_MODULE_ABI_VERSION */
    uint32_t ctx_size;          /* sizeof(RecompCtx) the code was compiled against */
    const char* name;           /* module name (DT_SCE_MODULE_INFO) */
    const char* file_name;      /* input file name (eboot.bin, libfoo.prx) */
    uint32_t is_executable;     /* 1 for the main executable */
    uint32_t elf_type;
    uint64_t entry;             /* e_entry link address (0 if none) */
    uint64_t init, fini;        /* DT_INIT / DT_FINI link addresses (0 if none) */
    uint64_t init_array, init_array_count;
    uint64_t fini_array, fini_array_count;
    uint64_t preinit_array, preinit_array_count;
    uint64_t image_low, image_high; /* [min p_vaddr, max p_vaddr+p_memsz) */
    uint64_t image_align;       /* max PT_LOAD p_align */
    uint64_t eh_frame_hdr;      /* link address of .eh_frame_hdr or 0 (guest unwinder, R-11) */
    const ldr_segment* segments; uint32_t segment_count;
    uint32_t rela_count; const ldr_rela* relas;
    const ldr_symbol* symbols; uint32_t symbol_count;
    uint32_t import_count; const ldr_import* imports;
    const ldr_export* exports; uint32_t export_count;
    uint32_t needed_count; const char* const* needed;  /* needed module names */
    ldr_tls_template tls;
    const ldr_fn_entry* functions; uint64_t function_count;
    uint64_t* bias_slot;                          /* the module's recomp_load_bias */
    const struct ldr_runtime** runtime_slot;     /* the module shim's runtime pointer */
    const char* build_id;                         /* ps5link input hash + recompc pin, for diagnostics */
    /* PT_SCE_PROCPARAM / PT_SCE_MODULE_PARAM link range.  Only an executable's
     * proc_param is exposed by ldr_process_param(); module_param is retained
     * for diagnostics and future sceKernelGetModuleInfo support. */
    uint64_t proc_param;
    uint64_t proc_param_size;
    uint64_t module_param;
    uint64_t module_param_size;
} ldr_module_desc;

/* Services the loader provides to recompiled code (filled in before any module code runs). */
typedef struct ldr_runtime {
    uint32_t abi_version;
    uint32_t reserved;
    /* guest runtime address -> native entry (NULL on miss); covers every loaded module and the import slots */
    ldr_guest_fn (*lookup)(uint64_t va);
    /* the miss paths: never return */
    void (*bad_target)(void* ctx, uint64_t site, uint64_t target, const char* kind);
    void (*trap)(void* ctx, uint64_t site, const char* what);
    void (*div_fault)(void* ctx, uint64_t site);
    void (*syscall)(void* ctx, uint64_t site);
    void (*missing_import)(void* ctx, const ldr_module_desc* m, uint32_t import_index);
    /* host -> guest call with SysV integer arguments (recomp_guest_call compatibility) */
    uint64_t (*guest_call)(void* ctx, uint64_t fn, int nargs, const uint64_t* args);
} ldr_runtime;

#ifdef __cplusplus
}
#endif
#endif
