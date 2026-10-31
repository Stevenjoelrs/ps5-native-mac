/* Verify that generated-style module dispatch carries the owning image's
 * load bias in RecompCtx without changing the legacy global fallback. */
#include "recomp_rt.h"

#include <stdint.h>

const RecompEntry recomp_table[] = {{0, 0, 0}};
const uint64_t recomp_table_count = 0;

static uint64_t g_seen_bias;

static void ModuleA(RecompCtx* c) {
    g_seen_bias = recomp_ctx_load_bias(c);
    c->r[0] = g_seen_bias;
    c->r[4] += 8;
}

static void ModuleB(RecompCtx* c) {
    g_seen_bias = recomp_ctx_load_bias(c);
    c->r[0] = g_seen_bias;
    c->r[4] += 8;
}

static void CrossCall(RecompCtx* c) {
    const uint64_t old = recomp_ctx_load_bias(c);
    /* Model the generated `call`: the callee consumes this nested return
     * slot, while the outer guest_call sentinel is consumed below. */
    c->r[4] -= 8;
    recomp_call_indirect(c, 0x7000002000ull, 0x1010ull);
    /* recomp_call_indirect restores the caller's module after a non-tail call. */
    if (recomp_ctx_load_bias(c) != old) c->r[0] = 0;
    else c->r[0] = g_seen_bias;
    c->r[4] += 8;
}

static const RecompEntry kModuleA[] = {
    {0x1000, ModuleA, "module_a"},
    {0x1010, CrossCall, "cross_call"},
};
static const RecompEntry kModuleB[] = {
    {0x2000, ModuleB, "module_b"},
};

int main(void) {
    if (recomp_register_module(kModuleA, 2, 0x6000000000ull, "module-a") != 0) return 1;
    if (recomp_register_module(kModuleB, 1, 0x7000000000ull, "module-b") != 0) return 2;

    RecompCtx c;
    recomp_ctx_init(&c);
    uint64_t stack[32] = {0};
    c.r[4] = (uint64_t)(uintptr_t)(stack + 32);

    /* Host entry into a registered module selects its per-module bias. */
    if (recomp_guest_call(&c, 0x6000001000ull, 0, NULL) != 0x6000000000ull) return 3;
    if (c.module_load_bias_valid != 0) return 4; /* restores the legacy context */

    /* A non-zero caller bias survives a nested guest call to another module. */
    recomp_ctx_set_load_bias(&c, 0x11110000ull);
    if (recomp_guest_call(&c, 0x7000002000ull, 0, NULL) != 0x7000000000ull) return 5;
    if (!c.module_load_bias_valid || recomp_ctx_load_bias(&c) != 0x11110000ull) return 6;

    /* Indirect module crossing updates the callee and restores the caller. */
    if (recomp_guest_call(&c, 0x6000001010ull, 0, NULL) != 0x7000000000ull) return 7;
    if (!c.module_load_bias_valid || recomp_ctx_load_bias(&c) != 0x11110000ull) return 8;

    /* Zero is a valid ET_EXEC bias when the valid bit is set. */
    recomp_ctx_set_load_bias(&c, 0);
    if (recomp_ctx_load_bias(&c) != 0) return 9;
    recomp_ctx_clear_load_bias(&c);
    recomp_load_bias = 0x22220000ull;
    if (recomp_ctx_load_bias(&c) != 0x22220000ull) return 10;

    recomp_clear_modules();
    return 0;
}
