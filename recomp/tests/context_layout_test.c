#include "recomp_rt.h"

#include <stdint.h>

/* The generated arm64 entry points and the native bridge must be able to pass
 * the same state object without an adapter or a field-by-field copy. */
int main(void) {
    RecompCtx c;
    recomp_ctx_init(&c);
    if (sizeof(RecompCtx) != sizeof(rt_guest_state) || _Alignof(RecompCtx) != 64u) return 1;
    if (c.mxcsr != RT_GS_INIT_MXCSR || c.fcw != RT_GS_INIT_FCW || recomp_get_rflags(&c) != RT_GS_INIT_RFLAGS_OTHER)
        return 2;

    c.r[RT_GS_RSP] = 0x7000000000ull;
    c.last_pc = 0x12345678ull;
    c.host_tls = (void*)(uintptr_t)0xfeedfaceull;
    if (c.gpr[RT_GS_RSP] != 0x7000000000ull || c.rip != 0x12345678ull || c.thread != (void*)(uintptr_t)0xfeedfaceull)
        return 3;

    recomp_set_rflags(&c, 0x2a3u);
    if (rt_gs_get_rflags(&c) != 0x2a3u || recomp_get_rflags(&c) != 0x2a3u || c.cf != 1u || c.zf != 0u)
        return 4;
    return 0;
}
