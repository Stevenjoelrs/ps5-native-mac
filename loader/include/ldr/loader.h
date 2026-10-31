/*
 * loader.h — the native module loader (PX-LOADER) C API: guest-image placement, relocation, import
 * binding, static/dynamic TLS, module init/fini, and the dynlib table behind sceKernelLoadStartModule /
 * sceKernelDlsym / sceKernelStopUnloadModule.
 *
 * Errors: functions return 0 / a handle >= 0 on success and a negative LDR_E* code on failure, with a
 * human-readable reason from ldr_last_error() (thread-local). States the loader cannot continue from
 * (a recompiled module calling a missing import, an indirect branch to a non-function) abort the process
 * with a diagnostic: never interpret, never continue silently (the no-run-time-translation and fail-loudly rules).
 *
 * Threading: ldr_* calls may come from any thread; module loading is serialised internally. Guest code
 * only runs on threads that called ldr_thread_enter (the initial thread via ldr_thread_enter too).
 */
#ifndef LDR_LOADER_H
#define LDR_LOADER_H

#include <stddef.h>
#include <stdint.h>

#include "ldr/module_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    LDR_OK = 0,
    LDR_EINVAL = -1,     /* bad argument */
    LDR_ENOENT = -2,     /* module / symbol not found */
    LDR_ENOMEM = -3,     /* guest arena exhausted or host allocation failed */
    LDR_EBADMOD = -4,    /* malformed module descriptor (ABI/ctx size mismatch, bad relocation, ...) */
    LDR_EUNRESOLVED = -5,/* an import could not be bound and is not allowed to be missing */
    LDR_EBUSY = -6,      /* state does not allow the call (e.g. static TLS already frozen) */
    LDR_ESRCH = -7,      /* unknown handle */
};

const char* ldr_last_error(void);

typedef struct ldr_config {
    uint64_t image_arena_base;   /* guest VA of the image arena (ABI_BRIDGE §2: 0x0080_0000_0000); 0 = default */
    uint64_t image_arena_size;   /* bytes; 0 = default (64 GiB of address space, reserved, uncommitted) */
    uint64_t thunk_window_base;  /* guest VA of the import/host-export slot window (never mapped); 0 = default */
    uint64_t static_tls_surplus; /* bytes of static TLS kept for modules loaded later with initial-exec TLS */
    uint32_t allow_missing_data; /* 1: a missing data import binds to a no-access page instead of failing */
    uint32_t verbose;            /* 1: log module placement and binding to stderr */
} ldr_config;

/* Once per process, before anything else. config may be NULL (defaults). */
int ldr_init(const ldr_config* config);

/* ---- host exports (the PRX export tables) ------------------------------------------------------- */
enum { LDR_EXPORT_FUNC = 0, LDR_EXPORT_DATA = 1 };
typedef struct ldr_host_export {
    const char* nid;      /* 11-character NID */
    const char* library;  /* PRX library name (libkernel, libSceUserService, ...) */
    const char* name;     /* export name for diagnostics, may be NULL */
    uint32_t kind;        /* LDR_EXPORT_FUNC: thunk is a guest-callable thunk (bridge.hpp HostThunk);
                             LDR_EXPORT_DATA: data is the host address of the object (identity mapping) */
    uint32_t reserved;
    ldr_guest_fn thunk;
    void* data;
} ldr_host_export;
/* Register exports (the table must outlive the process). A (library, nid) registered twice with a
 * different target is LDR_EINVAL. */
int ldr_register_host_exports(const ldr_host_export* table, size_t count);
/* Like ldr_register_host_exports, but first drops any (library, nid) already registered: a launcher-side
 * wrapper replaces the runtime's export (before modules bind). */
int ldr_replace_host_exports(const ldr_host_export* table, size_t count);

/* ---- binding policy and report (shtsm-native --dry-run, PX-LAUNCH) ------------------------------- */
enum ldr_bind_kind {
    LDR_BIND_GUEST = 0,          /* export of a loaded guest module, (library, NID) */
    LDR_BIND_LIBC_FALLBACK = 1,  /* libSceLibcInternal NID served by the game's libc (AnyPS5 fallback) */
    LDR_BIND_HOST = 2,           /* host function export (import slot) */
    LDR_BIND_HOST_DATA = 3,      /* host data export (identity address) */
    LDR_BIND_WEAK_ZERO = 4,      /* unresolved weak reference: 0 */
    LDR_BIND_MISSING_THUNK = 5,  /* LDR_MISSING_THUNK policy: named abort thunk */
    LDR_BIND_MISSING = 6,        /* LDR_MISSING_FAIL policy: not bound, the load fails */
};
typedef struct ldr_bind_event {
    const ldr_module_desc* module;
    uint32_t import_index;       /* into module->imports */
    uint32_t kind;               /* ldr_bind_kind */
    const char* provider;        /* guest module file name / host library / "" */
    uint64_t value;              /* bound VA (0 for weak/missing) */
} ldr_bind_event;
typedef void (*ldr_bind_observer)(const ldr_bind_event* e, void* user);
/* Called once per import as it is bound (under the load lock, from the loading thread). NULL to remove. */
void ldr_set_bind_observer(ldr_bind_observer fn, void* user);
enum { LDR_MISSING_THUNK = 0, LDR_MISSING_FAIL = 1 };
/* LDR_MISSING_THUNK (default): a missing function import gets a named abort thunk (fatal only when called).
 * LDR_MISSING_FAIL: every non-weak import nobody provides is reported (observer, LDR_BIND_MISSING) and the load
 * fails with LDR_EUNRESOLVED after all of the module's imports were examined; nothing is stubbed. */
void ldr_set_missing_import_policy(int policy);
/* TLS module index 1 + the first static block for the executable, before its dependencies are loaded with
 * ldr_load_descriptor (ldr_load_with_dependencies does this itself). */
int ldr_reserve_executable_tls(const ldr_module_desc* exe);

/* ---- modules ------------------------------------------------------------------------------------ */
/* Load a recompiled module from a dylib built by ps5link (dlopen + descriptor) or from a descriptor
 * already linked into the process. Returns a module handle (>= 1). Dependencies are not loaded
 * implicitly; imports from guest modules bind to modules already loaded, so load in dependency order
 * (ldr_load_with_dependencies does that from the module directory). */
int ldr_load_dylib(const char* dylib_path);
int ldr_load_descriptor(const ldr_module_desc* desc);
/* Register the directory that holds <module file name>.dylib for every recompiled module, used by
 * ldr_load_with_dependencies and the dynlib table (sceKernelLoadStartModule). */
int ldr_set_module_directory(const char* dir);
int ldr_load_with_dependencies(const char* module_file_name);

/* Initialisers, AnyPS5 order (relinker LinuxGuestModuleWriter / MacOsImage): for every loaded module that
 * is not yet started, dependencies first, executable excluded (its crt runs its own): DT_INIT called as
 * int init(size_t args, const void* argp, void* func=0) — its result is the module_start result — then
 * DT_INIT_ARRAY entries in order. Returns the first non-zero module_start result or 0. */
int ldr_start_module(int handle, size_t args, uint64_t argp, int* start_result);
int ldr_start_all(void);
/* Finalisers for one module: DT_FINI_ARRAY in reverse, then DT_FINI(args, argp, 0). */
int ldr_stop_module(int handle, size_t args, uint64_t argp, int* stop_result);
/* Run the executable's entry point on the calling guest thread: rdi = EntryParams {int argc; uint32 pad;
 * const char* argv[argc+1]} built on the guest stack (Kyty RunEntry layout), rsi = exit_handler (guest VA
 * or 0). The entry must not return; if it does, the loader aborts. */
void ldr_run_entry(int handle, int argc, const char* const* argv, uint64_t exit_handler);

/* Module queries (sceKernelGetModuleInfo*, unwinder, diagnostics). */
typedef struct ldr_module_info {
    int handle;
    const char* name;
    const char* file_name;
    uint64_t base;          /* load bias: runtime VA = base + link address */
    uint64_t image_start, image_end;   /* runtime VAs */
    uint64_t entry;         /* runtime VA or 0 */
    uint64_t eh_frame_hdr;  /* runtime VA or 0 */
    uint32_t tls_index;     /* 0 if the module has no PT_TLS */
    int64_t tls_offset;     /* static TLS offset below the TCB (variant II), 0 if dynamic/no TLS */
    uint32_t started;
    const ldr_module_desc* desc;
} ldr_module_info;
int ldr_module_info_get(int handle, ldr_module_info* out);
int ldr_module_for_address(uint64_t va);           /* handle or LDR_ENOENT */
int ldr_module_by_name(const char* name);          /* module name or file name */
size_t ldr_module_list(int* handles, size_t capacity); /* number of loaded modules */
/* Return the mapped PT_SCE_PROCPARAM block of the loaded executable.  The
 * pointer is a guest VA backed by the loader arena and remains valid until
 * the executable is unloaded (which is forbidden for the main executable).
 * Returns NULL when no executable is loaded or it has no process-parameter
 * segment; size is optional and receives the validated byte count. */
const void* ldr_process_param(size_t* size);
/* Sum the mapped PT_LOAD image spans of all loaded guest modules.  PRX memory
 * accounting uses this from its Darwin module-info port. */
uint64_t ldr_guest_image_segment_bytes(void);
/* guest runtime VA of an export, by symbol name or NID (dlsym semantics: name first, then its NID) */
int ldr_module_symbol(int handle, const char* name_or_nid, uint64_t* va);

/* ---- dynlib table (libkernel Module port, P-2) -------------------------------------------------- */
/* sceKernelLoadStartModule: path is the guest path (/app0/sce_module/libfoo.prx); the module is found
 * by file name in the module directory. Returns the handle or a negative LDR_E* code. */
int ldr_dynlib_load_start(const char* guest_path, size_t args, uint64_t argp, int* start_result);
/* Called (outside the loader lock) after every successful sceKernelLoadStartModule, with the handle and guest path;
 * a launcher can install address-table overrides on the module's exports there (diagnostics). */
typedef void (*ldr_dynlib_observer)(int handle, const char* guest_path);
void ldr_set_dynlib_observer(ldr_dynlib_observer fn);
int ldr_dynlib_dlsym(int handle, const char* symbol, uint64_t* va);   /* handle 0 = global scope */
int ldr_dynlib_stop_unload(int handle, size_t args, uint64_t argp, int* stop_result);

/* ---- indirect-branch resolution (also exposed to modules through ldr_runtime) ------------------- */
ldr_guest_fn ldr_lookup(uint64_t va);
/* as ldr_lookup, and the owning image's load bias (0 for import slots), which recompiled code reads from the
 * guest context (recomp_ctx_load_bias); ldr_init installs this as recomp_rt's recomp_lookup_hook */
ldr_guest_fn ldr_lookup_bias(uint64_t va, uint64_t* bias);
const ldr_runtime* ldr_get_runtime(void);
/* Host override of a recompiled guest function entry (runtime VA `va`, which must be an entry in a loaded module's
 * function table). Every later resolution of va through the address table -- recompiled indirect calls and indirect
 * tail jumps (recomp_call_indirect / recomp_resolve), host->guest calls (GuestFn, ldr_guest_call) -- returns
 * `replacement` instead; *original receives the module's own entry, which the replacement calls to wrap it (the
 * guest state, including dispatch_pc, is exactly what the original would have received). DIRECT calls between
 * recompiled functions are C calls inside the module and are NOT affected. Install before starting guest threads
 * (tableGen is bumped, so a later install also takes effect, at the next cache miss of each thread). */
int ldr_override_install(uint64_t va, ldr_guest_fn replacement, ldr_guest_fn* original);
int ldr_override_remove(uint64_t va);

/* ---- threads and TLS (ABI_BRIDGE §6.1, §7) ------------------------------------------------------ */
/* Make the calling host thread a guest thread: allocates its rt_guest_state (rt_gs_init), sets rsp to
 * the top of [stack, stack+size) (guest memory; if stack is NULL the loader allocates `size` bytes with a
 * guard page), allocates the static TLS block + TCB + DTV and points fs_base at the TCB. Freezes the
 * static TLS layout on first call. Returns the state (an rt_guest_state*). */
void* ldr_thread_enter(void* stack, size_t size);
void ldr_thread_leave(void);
void* ldr_current_state(void);                     /* rt_guest_state* or NULL */
int ldr_current_guest_stack(uint64_t* low, uint64_t* high);
/* __tls_get_addr(tls_index*) for the calling thread (also registered as host export vNe1w4diLCs) */
uint64_t ldr_tls_get_addr(uint64_t tls_index_va);
/* word 0 of __stack_chk_guard (libkernel data f7uOxY9mM1U, registered by ldr_init; random, never 0, never changes) */
uint64_t ldr_stack_chk_guard(void);
/* TCB word i (fs:[8*i]) of the calling thread; 0 = self, 1 = DTV; i >= 2 are free for libkernel */
uint64_t* ldr_tcb_word(unsigned i);

#ifdef __cplusplus
}
#endif
#endif
