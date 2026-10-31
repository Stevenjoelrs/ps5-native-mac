/* Compiles the bridge view of the shared guest state in C11 and C++20; the static_asserts in
 * shared/guest_state.h and rt/guest_context.h are the layout test. */
#include "rt/guest_context.h"
#include <stdio.h>
#include <string.h>
int main(void) {
    rt_guest_context c;
    rt_gs_init(&c);
    c.gpr[RT_RSP] = 0x1000;
    rt_gs_set_rflags(&c, 0x203u);
    printf("guest_context: size=0x%zx align=%zu ok\n", sizeof c, (size_t)RT_GS_ALIGNOF(rt_guest_context));
    return c.r[RT_RSP] == 0x1000 && rt_gs_get_rflags(&c) == 0x203u && c.cf == 1 ? 0 : 1;
}
