/* Multithreaded check that recompiled LOCK-prefixed RMWs are atomic.
 * Each guest function runs on NTHREADS host threads at once, each with its own
 * RecompCtx and guest stack; lost updates mean a non-atomic lifting. */
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_rt.h"

#define NTHREADS 4
#define ITERS 200000

static uint64_t g_block[64] __attribute__((aligned(64)));
static uint64_t fn_addr;
static uint64_t fn_mix[NTHREADS];

static uint64_t lookup(const char* name) {
    for (uint64_t k = 0; k < recomp_table_count; ++k)
        if (strcmp(recomp_table[k].name, name) == 0) return recomp_table[k].guest + recomp_load_bias;
    fprintf(stderr, "missing %s\n", name);
    exit(3);
}

static pthread_barrier_t g_bar;
static void* worker(void* arg) {
    const uint64_t fn = arg ? *(const uint64_t*)arg : fn_addr;
    RecompCtx c;
    memset(&c, 0, sizeof c);
    uint8_t* stack = aligned_alloc(16, 1 << 16);
    c.r[4] = (uint64_t)(uintptr_t)(stack + (1 << 16) - 64);
    uint64_t args[2] = {(uint64_t)(uintptr_t)g_block, ITERS};
    pthread_barrier_wait(&g_bar);
    recomp_guest_call(&c, fn, 2, args);
    recomp_atom_release(&c);
    free(stack);
    return NULL;
}

static int run(const char* name, int slot, uint64_t mask, uint64_t expect) {
    memset(g_block, 0, sizeof g_block);
    fn_addr = lookup(name);
    pthread_t t[NTHREADS];
    pthread_barrier_init(&g_bar, NULL, NTHREADS);
    for (int i = 0; i < NTHREADS; ++i) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < NTHREADS; ++i) pthread_join(t[i], NULL);
    pthread_barrier_destroy(&g_bar);
    const uint64_t got = g_block[slot] & mask;
    printf("%s %-11s got %" PRIu64 " expect %" PRIu64 "\n", got == expect ? "PASS" : "FAIL", name, got, expect);
    return got != expect;
}

/* RC-MEM-SPLITLOCK: four different guest functions at once (split / misaligned locked operations mixed
 * with aligned locked operations on overlapping bytes and plain stores to neighbouring bytes). The value
 * at byte offset `off`, `bytes` wide, must equal `expect`; `split` = the mix includes path-C operations. */
static int run_mix(const char* label, const char* const names[NTHREADS], unsigned off, unsigned bytes, uint64_t expect, int split) {
    memset(g_block, 0, sizeof g_block);
    for (int i = 0; i < NTHREADS; ++i) fn_mix[i] = lookup(names[i]);
    const uint64_t before = __atomic_load_n(&recomp_split_lock_count, __ATOMIC_RELAXED);
    pthread_t t[NTHREADS];
    pthread_barrier_init(&g_bar, NULL, NTHREADS);
    for (int i = 0; i < NTHREADS; ++i) pthread_create(&t[i], NULL, worker, &fn_mix[i]);
    for (int i = 0; i < NTHREADS; ++i) pthread_join(t[i], NULL);
    pthread_barrier_destroy(&g_bar);
    uint64_t got = 0;
    memcpy(&got, (const uint8_t*)g_block + off, bytes);
    const uint64_t splits = __atomic_load_n(&recomp_split_lock_count, __ATOMIC_RELAXED) - before;
    const int ok = got == expect && (split ? splits > 0 : splits == 0);
    printf("%s %-16s got %#" PRIx64 " expect %#" PRIx64 " (split ops %" PRIu64 ")\n", ok ? "PASS" : "FAIL", label, got, expect, splits);
    return !ok;
}

int main(int argc, char** argv) {
    extern void map_guest_image(const char*);
    if (argc < 2) return 2;
    map_guest_image(argv[1]);
    const uint64_t n = (uint64_t)NTHREADS * ITERS;
    int bad = 0;
    bad |= run("lock_inc32", 0, 0xffffffffull, n & 0xffffffffull);
    bad |= run("lock_add64", 1, ~0ull, 3 * n);
    bad |= run("xchg_spin", 3, ~0ull, n);
    bad |= run("bts_spin", 5, ~0ull, n);
    bad |= run("lock_xadd", 6, ~0ull, 2 * n);
    bad |= run("cas_inc", 7, ~0ull, n);
    bad |= run("lock_adc16", 8, 0xffffull, n & 0xffffull);
    const uint64_t h = n / 2; /* iterations done by two of the four threads */
    {
        const char* m[NTHREADS] = {"split_add32", "split_add32", "aligned_add16_hi", "plain_neigh16"};
        bad |= run_mix("split_add32", m, 142, 4, (2 * (n / 4) + (n / 4) * 0x10000ull) & 0xffffffffull, 1);
        bad |= run_mix("plain_neighbour", m, 140, 2, (n / 4) & 0xffff, 1);
    }
    {
        const char* m[NTHREADS] = {"split_xchg_spin", "split_xchg_spin", "split_xchg_spin", "split_xchg_spin"};
        bad |= run_mix("split_xchg_spin", m, 216, 8, n, 1);
    }
    {
        const char* m[NTHREADS] = {"mis16_xadd64", "aligned_add8_top", "mis16_xadd64", "aligned_add8_top"};
        bad |= run_mix("mis16_xadd64", m, 258, 8, h + (h << 56), 0);
    }
    {
        const char* m[NTHREADS] = {"mis8_add32", "aligned_inc16_292", "mis8_add32", "aligned_inc16_292"};
        bad |= run_mix("mis8_add32", m, 290, 4, (h + h * 0x10000ull) & 0xffffffffull, 0);
    }
    {
        const char* m[NTHREADS] = {"split_cas64", "aligned_add32_320", "split_cas64", "aligned_add32_320"};
        bad |= run_mix("split_cas64", m, 316, 8, h + (h << 32), 1);
    }
    {
        const char* m[NTHREADS] = {"split_bts_spin", "aligned_bts_spin", "split_bts_spin", "aligned_bts_spin"};
        bad |= run_mix("split_bts_spin", m, 360, 8, n, 1);
    }
    {
        const char* m[NTHREADS] = {"split_cx8", "aligned_xadd32_384", "split_cx8", "aligned_xadd32_384"};
        bad |= run_mix("split_cx8", m, 380, 8, h + (h << 32), 1);
    }
    {
        const char* m[NTHREADS] = {"split_btsr_spin", "aligned_bts16_416", "split_btsr_spin", "aligned_bts16_416"};
        bad |= run_mix("split_btsr_spin", m, 424, 8, n, 1);
    }
    return bad;
}
