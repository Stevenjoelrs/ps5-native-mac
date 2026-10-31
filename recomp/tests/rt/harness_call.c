/* harness_call: map a guest image and call one recompiled function.
 *   harness_call <guest.elf> <function> [int args...]   prints rax in decimal. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_rt.h"

/* RT_RESUME=<fn>: install an exception hook that reports the fault (vector, guest pc relative to
 * the function, rax/rdx as they were before the instruction) on stderr and resumes at <fn>. */
static uint64_t g_resume, g_fn;
static int g_next;
static void hook(RecompCtx* c, int vector, uint64_t info) {
    uint32_t x0;
    memcpy(&x0, c->ymm[0], 4);
    fprintf(stderr, "exception %d at +%" PRIu64 " rax=%" PRIu64 " rdx=%" PRIu64 " mxcsr=%x xmm0=%x info=%" PRIx64 "\n", vector,
            c->last_pc - g_fn, c->r[0], c->r[2], c->mxcsr, x0, info);
    if (g_next) {  /* RT_RESUME=next: resume after an `int n` (a #GP fault reports the int itself) */
        if (vector == RECOMP_EXC_GP) c->last_pc += 2;
    } else
        c->last_pc = g_resume;
}

/* RT_SYSCALL: raw-syscall handlers for x87sys.S do_syscall: 42 -> rdi + rsi, 43 -> EINVAL. */
static int sys42(RecompCtx* c, const uint64_t a[6], uint64_t ret[2]) { (void)c; ret[0] = a[0] + a[1]; return 0; }
static int sys43(RecompCtx* c, const uint64_t a[6], uint64_t ret[2]) { (void)c; (void)a; (void)ret; return 22; }

int main(int argc, char** argv) {
    if (getenv("RT_SYSCALL")) { recomp_syscall_table[42] = sys42; recomp_syscall_table[43] = sys43; }
    extern void map_guest_image(const char*);
    if (argc < 3) return 2;
    map_guest_image(argv[1]);
    uint64_t fn = 0;
    for (uint64_t k = 0; k < recomp_table_count; ++k)
        if (strcmp(recomp_table[k].name, argv[2]) == 0) fn = recomp_table[k].guest + recomp_load_bias;
    if (!fn) { fprintf(stderr, "missing %s\n", argv[2]); return 3; }
    g_fn = fn;
    if (getenv("RT_RESUME")) {
        for (uint64_t k = 0; k < recomp_table_count; ++k)
            if (strcmp(recomp_table[k].name, getenv("RT_RESUME")) == 0) g_resume = recomp_table[k].guest + recomp_load_bias;
        g_next = strcmp(getenv("RT_RESUME"), "next") == 0;
        recomp_exception_hook = hook;
    }
    uint64_t args[6] = {0};
    int n = argc - 3 > 6 ? 6 : argc - 3;
    for (int i = 0; i < n; ++i) args[i] = strtoull(argv[3 + i], NULL, 0);
    static RecompCtx c;
    recomp_ctx_init(&c);
    uint8_t* stack = aligned_alloc(16, 1 << 20);
    c.r[4] = (uint64_t)(uintptr_t)(stack + (1 << 20) - 64);
    printf("%" PRIu64 "\n", recomp_guest_call(&c, fn, n, args));
    return 0;
}
