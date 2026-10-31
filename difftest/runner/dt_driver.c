/* dt_driver.c — portable single-threaded difftest driver.
 *
 *   dt_driver <corpus.dtbin> <out.dtres> [--prefix P1,P2,..] [--id ID] [-v]
 *
 * For every selected test: fill the arena (pattern + patches), copy the
 * initial state, call dt_backend_run(), diff the arena and append a result
 * record. Link with exactly one backend. */
#include "dt_corpus.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* prefix may be a comma-separated list; a test matches if any entry is a prefix of its id. */
static int match_prefix(const char *list, const char *id) {
    const char *p = list;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && !strncmp(id, p, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *prefix = NULL, *only = NULL;
    int verbose = 0;
    if (argc < 3) {
        fprintf(stderr, "usage: %s corpus.dtbin out.dtres [--prefix P] [--id ID] [-v]\n", argv[0]);
        return 2;
    }
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--prefix") && i + 1 < argc) prefix = argv[++i];
        else if (!strcmp(argv[i], "--id") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    dt_corpus c;
    if (dt_corpus_load(argv[1], &c)) return 1;
    uint8_t *arena = dt_arena_map();
    if (!arena) return 1;
    if (dt_backend_init(arena, DT_ARENA_SIZE)) {
        fprintf(stderr, "dt: backend %s failed to initialise\n", dt_backend_name());
        return 1;
    }
    uint8_t *initial = malloc(DT_ARENA_SIZE);
    dt_results r;
    if (dt_results_open(&r, argv[2], c.hdr.count, dt_backend_name())) return 1;
    uint32_t ran = 0, errors = 0;
    for (uint32_t i = 0; i < c.hdr.count; i++) {
        const dt_test *t = &c.tests[i];
        if (t->flags & DT_TF_LITMUS) continue;
        if (prefix && !match_prefix(prefix, t->id)) continue;
        if (only && strcmp(t->id, only)) continue;
        if (verbose) { fprintf(stderr, "%s\n", t->id); fflush(stderr); }
        dt_arena_prepare(arena, t, initial);
        dt_state st = t->init;
        st.exception = DT_EXC_NONE;
        st.fault_off = 0;
        st.valid = 0;
        int rc = dt_backend_run(t, &st, arena);
        if (rc) errors++;
        dt_results_write(&r, t, rc ? 1u : 0u, &st, arena, initial);
        ran++;
    }
    dt_results_close(&r);
    fprintf(stderr, "dt: backend=%s ran=%u backend_errors=%u\n", dt_backend_name(), ran, errors);
    return errors ? 3 : 0;
}
