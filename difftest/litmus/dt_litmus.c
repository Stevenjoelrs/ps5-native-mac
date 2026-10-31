/* dt_litmus.c — multithreaded litmus driver (portable; any ABI v1 backend).
 *
 *   dt_litmus <litmus.dtbin> <litmus_spec.txt> <iterations> <out.json> [test-name]
 *
 * For each test: one pthread per litmus thread. Each iteration:
 *   barrier -> thread 0 resets the shared variables -> barrier ->
 *   each thread spins a random 0..DELAY loops (shifts the interleaving) ->
 *   dt_backend_run(thread body) -> barrier -> thread 0 records the outcome
 *   (observed registers from each thread's final dt_state, observed memory).
 * Writes a histogram {test: {"a,b,..": count}} as JSON. tools: check_litmus.py
 * verifies observed outcomes are a subset of the TSO-allowed set.
 */
#define _GNU_SOURCE
#include "../runner/dt_corpus.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXT 4
#define MAXV 8
#define MAXO 8
#define MAXOUT 64
#define DELAY 64

int dt_backend_thread_init(void) __attribute__((weak));

typedef struct { int kind, thread, reg; uint32_t off, len; } obs_t;
typedef struct {
    char name[64];
    int nthreads, nvars, nobs;
    int tidx[MAXT];
    uint32_t var_off[MAXV], var_len[MAXV];
    obs_t obs[MAXO];
} ltest_t;

static dt_corpus corpus;
static uint8_t *arena;
static ltest_t *cur;
static long iters;
static dt_state finals[MAXT];
static char keys[MAXOUT][96];
static long counts[MAXOUT];
static int nkeys;
static int backend_err;

/* sense-reversing spin barrier that yields (threads may outnumber cores) */
static atomic_int bar_count, bar_sense;
static void barrier(int n, int *local_sense) {
    *local_sense = !*local_sense;
    if (atomic_fetch_add(&bar_count, 1) == n - 1) {
        atomic_store(&bar_count, 0);
        atomic_store(&bar_sense, *local_sense);
    } else {
        int spins = 0;
        while (atomic_load(&bar_sense) != *local_sense)
            if (++spins > 200) { sched_yield(); spins = 0; }
    }
}

static void record(void) {
    char k[96] = "";
    for (int i = 0; i < cur->nobs; i++) {
        obs_t *o = &cur->obs[i];
        uint64_t v = 0;
        if (o->kind == 0) v = finals[o->thread].gpr[o->reg];
        else memcpy(&v, arena + o->off, o->len);
        char b[24];
        snprintf(b, sizeof b, "%s%llu", i ? "," : "", (unsigned long long)v);
        strncat(k, b, sizeof k - strlen(k) - 1);
    }
    for (int i = 0; i < nkeys; i++)
        if (!strcmp(keys[i], k)) { counts[i]++; return; }
    if (nkeys < MAXOUT) { strcpy(keys[nkeys], k); counts[nkeys++] = 1; }
}

static void *worker(void *arg) {
    int me = (int)(intptr_t)arg, sense = 0;
    if (dt_backend_thread_init) dt_backend_thread_init();
    const dt_test *t = &corpus.tests[cur->tidx[me]];
    unsigned seed = 0x9E3779B9u * (unsigned)(me + 1);
    for (long it = 0; it < iters; it++) {
        barrier(cur->nthreads, &sense);
        if (me == 0)
            for (int v = 0; v < cur->nvars; v++) memset(arena + cur->var_off[v], 0, cur->var_len[v]);
        barrier(cur->nthreads, &sense);
        seed = seed * 1103515245u + 12345u;
        for (volatile unsigned d = (seed >> 16) % DELAY; d; d--) { }
        dt_state st = t->init;
        st.valid = 0;
        if (dt_backend_run(t, &st, arena) || st.exception) backend_err = 1;
        finals[me] = st;
        barrier(cur->nthreads, &sense);
        if (me == 0) record();
    }
    return NULL;
}

static int parse_spec(const char *path, ltest_t *tests, int max) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return -1; }
    char line[256];
    int n = -1;
    while (fgets(line, sizeof line, f)) {
        char w[32], a[64];
        unsigned x, y;
        int i, j;
        if (sscanf(line, "test %63s %d", a, &i) == 2) {
            if (++n >= max) break;
            memset(&tests[n], 0, sizeof tests[n]);
            strcpy(tests[n].name, a);
            tests[n].nthreads = i;
        } else if (sscanf(line, "thread %d %63s", &i, a) == 2) {
            int k = dt_corpus_find(&corpus, a);
            if (k < 0 || i >= MAXT) { fprintf(stderr, "bad thread %s\n", a); return -1; }
            tests[n].tidx[i] = k;
        } else if (sscanf(line, "var %x %u", &x, &y) == 2) {
            tests[n].var_off[tests[n].nvars] = x;
            tests[n].var_len[tests[n].nvars++] = y;
        } else if (sscanf(line, "obs reg %d %d", &i, &j) == 2) {
            tests[n].obs[tests[n].nobs++] = (obs_t){0, i, j, 0, 0};
        } else if (sscanf(line, "obs mem %x %u", &x, &y) == 2) {
            tests[n].obs[tests[n].nobs++] = (obs_t){1, 0, 0, x, y};
        } else if (sscanf(line, "%31s", w) == 1 && strcmp(w, "end")) {
            fprintf(stderr, "spec: cannot parse: %s", line);
            return -1;
        }
    }
    fclose(f);
    return n + 1;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s litmus.dtbin spec.txt iterations out.json [test]\n", argv[0]);
        return 2;
    }
    if (dt_corpus_load(argv[1], &corpus)) return 1;
    static ltest_t tests[64];
    int nt = parse_spec(argv[2], tests, 64);
    if (nt < 0) return 1;
    iters = atol(argv[3]);
    arena = dt_arena_map();
    if (!arena || dt_backend_init(arena, DT_ARENA_SIZE)) return 1;
    dt_arena_prepare(arena, &corpus.tests[0], NULL);
    FILE *out = fopen(argv[4], "w");
    fprintf(out, "{\"backend\": \"%s\", \"iterations\": %ld, \"results\": {", dt_backend_name(), iters);
    int first = 1;
    for (int i = 0; i < nt; i++) {
        if (argc > 5 && strcmp(argv[5], tests[i].name)) continue;
        cur = &tests[i];
        nkeys = 0;
        backend_err = 0;
        atomic_store(&bar_count, 0);
        atomic_store(&bar_sense, 0);
        pthread_t th[MAXT];
        for (int k = 0; k < cur->nthreads; k++) pthread_create(&th[k], NULL, worker, (void *)(intptr_t)k);
        for (int k = 0; k < cur->nthreads; k++) pthread_join(th[k], NULL);
        fprintf(out, "%s\n  \"%s\": {\"backend_error\": %d, \"outcomes\": {", first ? "" : ",", cur->name, backend_err);
        for (int k = 0; k < nkeys; k++) fprintf(out, "%s\"%s\": %ld", k ? ", " : "", keys[k], counts[k]);
        fprintf(out, "}}");
        fprintf(stderr, "%-14s %d outcome(s)%s\n", cur->name, nkeys, backend_err ? "  BACKEND ERROR" : "");
        first = 0;
    }
    fprintf(out, "\n}}\n");
    fclose(out);
    return 0;
}
