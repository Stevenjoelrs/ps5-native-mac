/* module_shim.c — compiled into every recompiled module image (ps5link), with -fvisibility=hidden.
 *
 * Runtime model (loader/DESIGN.md §2, item AF-BIAS-DESIGN): ONE recomp runtime per process. The host executable
 * (shtsm-native, test_loader) links recomp/runtime/recomp_rt.c + recomp_simd.c + recomp_x87.c once and exports
 * them; a module image leaves every recomp_* symbol of the generated code undefined and binds it to the host at
 * load time (macOS: -bundle -bundle_loader <host> or -undefined dynamic_lookup; ELF: the executable's dynamic
 * symbols). Indirect branches resolve through recomp_rt's registry, whose miss path asks libldr_rt
 * (recomp_lookup_hook, installed by ldr_init), so every loaded image and every import slot is one address space
 * with one split-lock table, one exception hook, one syscall table. The generated code reads its load bias from
 * the guest context (recomp_ctx_load_bias), which recomp_rt publishes on every resolved transfer and the loader's
 * host->guest bridge publishes on every GuestFn call.
 *
 * What is left here is loader-specific glue: the module's own bias (descriptor bias_slot, diagnostics), the
 * runtime pointer, and the call target of the named abort thunks ps5link emits for imports missing at build time.
 */
#include "ldr/module_abi.h"

#include <stdio.h>
#include <stdlib.h>

uint64_t ldr_module_bias = 0;
const ldr_runtime* ldr_module_runtime = 0;

/* Named abort thunks for imports missing at build time call this (ps5link glue). */
void ldr_missing_import_abort(void* c, const ldr_module_desc* m, uint32_t i) {
    const ldr_runtime* r = ldr_module_runtime;
    if (!r) {
        fprintf(stderr, "ldr: FATAL recompiled code ran before the loader attached its runtime (module not loaded by libldr_rt)\n");
        abort();
    }
    r->missing_import(c, m, i);
    abort();
}
