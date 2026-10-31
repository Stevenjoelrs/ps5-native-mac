/* difftest runner-ABI backend for recompc output (difftest/abi/RUNNER_ABI.md).
 * corpus/snippets.elf is recompiled by recompc (with --allow-unsupported, so tests whose
 * instructions are outside coverage trap and are reported as failures, never skipped).
 * Each dt_t<N> ends with `jmp [rip+dt_exit_slot]`; the recompiled dt_exit (a ud2) traps into
 * recomp_trap, which this backend overrides to longjmp back with the final guest state. */
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "difftest_abi.h"
#include "recomp_rt.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0
#endif

/* snippets.elf is ET_EXEC with PT_LOADs 24 GiB apart (0x400000 and 0x600000000): map each one
 * separately (guest code bytes are data here; dt_exit_slot is read by the recompiled jmp). */
static void map_segments(const char* path) {
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { perror(path); exit(2); }
    uint8_t* f = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    const uint64_t phoff = *(uint64_t*)(f + 32);
    const uint16_t phentsize = *(uint16_t*)(f + 54), phnum = *(uint16_t*)(f + 56);
    const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t* ph = f + phoff + (uint64_t)i * phentsize;
        if (*(uint32_t*)ph != 1) continue;
        const uint64_t off = *(uint64_t*)(ph + 8), va = *(uint64_t*)(ph + 16), fsz = *(uint64_t*)(ph + 32), msz = *(uint64_t*)(ph + 40);
        const uint64_t lo = va & ~(page - 1), hi = (va + msz + page - 1) & ~(page - 1);
        void* m = mmap((void*)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (m != (void*)(uintptr_t)lo) { fprintf(stderr, "cannot map segment at 0x%llx\n", (unsigned long long)lo); exit(2); }
        memcpy((void*)(uintptr_t)va, f + off, fsz);
    }
}
static RecompCtx g_ctx;
static sigjmp_buf g_jb;
static uint64_t g_exit, g_site;
static int g_kind;

_Noreturn void recomp_trap(RecompCtx* c, uint64_t site, const char* what) {
    (void)c; (void)what;
    g_site = site;
    g_kind = DT_EXC_OTHER;  /* fatal runtime trap (unsupported operand, refused block, ...) */
    siglongjmp(g_jb, 1);
}

/* Guest exceptions arrive precisely (c = state before the faulting instruction, c->rip = it).
 * The dt_exit marker is a ud2: #UD there is the normal end of a test. */
static void dt_exception_hook(RecompCtx* c, int vector, uint64_t info) {
    (void)info;
    g_site = c->last_pc;
    switch (vector) {
        case RECOMP_EXC_UD: g_kind = g_site == g_exit ? DT_EXC_NONE : DT_EXC_UD; break;
        case RECOMP_EXC_DE: g_kind = DT_EXC_DE; break;
        case RECOMP_EXC_GP: g_kind = DT_EXC_GP; break;
        case RECOMP_EXC_BP: g_kind = DT_EXC_BP; break;
        case RECOMP_EXC_XM: g_kind = DT_EXC_XM; break;
        case RECOMP_EXC_MF: g_kind = DT_EXC_MF; break;
        case RECOMP_EXC_AC: g_kind = DT_EXC_AC; break;
        default: g_kind = DT_EXC_OTHER; break;
    }
    siglongjmp(g_jb, 1);
}

/* recomp_rt aborts on fatal guest errors (unknown indirect target, ...): report the test as
 * failed (DT_EXC_OTHER) and continue with the next one. */
static void on_abort(int sig) {
    (void)sig;
    g_site = 0;
    g_kind = DT_EXC_OTHER;
    siglongjmp(g_jb, 1);
}

const char* dt_backend_name(void) { return "recompc-arm64"; }

int dt_backend_init(uint8_t* arena, uint64_t size) {
    (void)arena; (void)size;
    const char* elf = getenv("DT_SNIPPETS_ELF");
    if (!elf) { fprintf(stderr, "set DT_SNIPPETS_ELF\n"); return 1; }
    map_segments(elf);
    const char* ex = getenv("DT_EXIT_ADDR");  /* recompc --seed'ed the dt_exit symbol */
    g_exit = ex ? strtoull(ex, NULL, 0) : 0;
    if (!g_exit || !recomp_lookup(g_exit)) { fprintf(stderr, "dt_exit (DT_EXIT_ADDR) not recompiled\n"); return 1; }
    recomp_exception_hook = dt_exception_hook;
    return 0;
}

int dt_backend_run(const dt_test* t, dt_state* st, uint8_t* arena) {
    (void)arena;
    RecompFn fn = recomp_lookup(t->code_addr);
    if (!fn) return 1;
    recomp_ctx_init(&g_ctx);
    memcpy(g_ctx.r, st->gpr, sizeof g_ctx.r);
    recomp_set_rflags(&g_ctx, st->rflags);
    g_ctx.mxcsr = st->mxcsr;
    memcpy(g_ctx.ymm, st->ymm, sizeof g_ctx.ymm);
    g_ctx.fcw = st->fcw;
    g_ctx.fsw = st->fsw;
    g_ctx.ftw = st->ftw;
    memcpy(g_ctx.st, st->st, sizeof g_ctx.st);
    signal(SIGABRT, on_abort);
    if (!sigsetjmp(g_jb, 1)) {
        fn(&g_ctx);
        g_kind = DT_EXC_OTHER;  /* returned instead of reaching the exit */
        g_site = 0;
    }
    memcpy(st->gpr, g_ctx.r, sizeof g_ctx.r);
    st->rflags = recomp_get_rflags(&g_ctx);
    st->mxcsr = g_ctx.mxcsr;
    memcpy(st->ymm, g_ctx.ymm, sizeof st->ymm);
    st->fcw = g_ctx.fcw;
    st->fsw = g_ctx.fsw;
    st->ftw = g_ctx.ftw;
    memcpy(st->st, g_ctx.st, sizeof st->st);
    st->exception = (uint32_t)g_kind;
    st->fault_off = g_kind ? g_site - t->code_addr : 0;
    st->valid = DT_VALID_ALL;
    return 0;
}
