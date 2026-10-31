/* Verify that an eboot/PRX launcher can register more than the generated
 * translation unit's legacy global table and dispatch by runtime address. */
#include "recomp_rt.h"

#include <stdint.h>

/* This test does not provide a generated eboot table.  The zero-count table
 * exercises the same runtime fallback used when a launcher starts with only a
 * dynamically registered PRX. */
const RecompEntry recomp_table[] = {{0, 0, 0}};
const uint64_t recomp_table_count = 0;

static int saw_interior_alias;

static void Add(RecompCtx* c) {
    const uint64_t dispatch_pc = c->dispatch_pc;
    c->dispatch_pc = 0; /* generated entries consume the private marker */
    if (dispatch_pc == 0x1008) saw_interior_alias = 1;
    c->r[0] += c->r[7];
    c->r[4] += 8; /* return-address sentinel installed by recomp_guest_call */
}

static void Xor(RecompCtx* c) {
    c->r[0] ^= c->r[7];
    c->r[4] += 8;
}

static const RecompEntry kModule[] = {
    {0x1000, Add, "add"},
    {0x1008, Add, "add+interior"},
    {0x1010, Xor, "xor"},
};

static RecompFn Hook(uint64_t runtime_addr, uint64_t* load_bias_out) {
    if (runtime_addr != 0x7000002000ull) return 0;
    if (load_bias_out) *load_bias_out = 0x7000000000ull;
    return Xor;
}

int main(void) {
    if (recomp_register_module(kModule, 3, 0x6000000000ull, "test-prx") != 0) return 1;
    /* Registration is safe to repeat when a package dependency is seen twice. */
    if (recomp_register_module(kModule, 3, 0x6000000000ull, "test-prx") != 0) return 2;
    if (recomp_lookup(0x6000001000ull) != Add) return 3;
    const RecompEntry* entry = recomp_lookup_entry(0x6000001010ull);
    if (!entry || entry->fn != Xor || entry->name[0] != 'x') return 4;
    if (recomp_lookup(0x6000001008ull) != Add) return 5;

    /* The runtime uses the same six-register guest ABI as the static table. */
    RecompCtx c;
    recomp_ctx_init(&c);
    uint64_t stack[32] = {0};
    c.r[4] = (uint64_t)(uintptr_t)(stack + 32);
    uint64_t arg = 9;
    c.r[0] = arg;
    if (recomp_guest_call(&c, 0x6000001000ull, 1, &arg) != 18) return 6;
    if (recomp_guest_call(&c, 0x6000001008ull, 1, &arg) != 27 || !saw_interior_alias) return 7;
    if (recomp_guest_call(&c, 0x6000001010ull, 1, &arg) != (27 ^ 9)) return 8;

    if (recomp_unregister_module(kModule, 3, 0x6000000000ull) != 0) return 9;
    if (recomp_lookup(0x6000001000ull) != 0) return 10;
    if (recomp_unregister_module(kModule, 3, 0x6000000000ull) == 0) return 11;

    /* A launcher-owned registry is consulted after the local tables and can supply the
     * target module's bias for an indirect cross-module transfer. */
    recomp_lookup_hook = Hook;
    if (recomp_lookup(0x7000002000ull) != Xor) return 12;
    RecompCtx hooked;
    recomp_ctx_init(&hooked);
    if (recomp_resolve(&hooked, 0x7000002000ull, 0x7000002010ull) != Xor) return 13;
    if (!hooked.module_load_bias_valid || hooked.module_load_bias != 0x7000000000ull) return 14;

    /* Direct host-to-guest calls and exception resumes must use the same launcher hook,
     * not only recomp_resolve's indirect-transfer path. */
    RecompCtx hook_call;
    recomp_ctx_init(&hook_call);
    uint64_t hook_stack[32] = {0};
    hook_call.r[4] = (uint64_t)(uintptr_t)(hook_stack + 32);
    uint64_t hook_arg = 9;
    hook_call.r[0] = hook_arg;
    if (recomp_guest_call(&hook_call, 0x7000002000ull, 1, &hook_arg) != 0) return 15; /* 9 ^ 9 */
    if (hook_call.module_load_bias_valid != 0) return 16;

    RecompCtx resumed;
    recomp_ctx_init(&resumed);
    resumed.last_pc = 0x7000002000ull;
    if (recomp_resume(&resumed) != Xor) return 17;
    if (!resumed.module_load_bias_valid || resumed.module_load_bias != 0x7000000000ull) return 18;

    recomp_lookup_hook = NULL;
    return 0;
}
