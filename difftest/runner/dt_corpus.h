#ifndef DT_CORPUS_H
#define DT_CORPUS_H
#include "../abi/difftest_abi.h"
#include <stdio.h>

typedef struct dt_corpus {
    dt_file_header hdr;
    dt_test       *tests;
    uint8_t       *blob;
} dt_corpus;

typedef struct dt_results {
    FILE    *f;
    uint32_t written;
} dt_results;

int      dt_corpus_load(const char *path, dt_corpus *c);
int      dt_corpus_find(const dt_corpus *c, const char *id);
uint8_t *dt_arena_map(void);
/* Fill arena with the pattern + patches; optionally copy the result. */
void     dt_arena_prepare(uint8_t *arena, const dt_test *t, uint8_t *initial_copy);
int      dt_results_open(dt_results *r, const char *path, uint32_t count, const char *producer);
int      dt_results_write(dt_results *r, const dt_test *t, uint32_t status, const dt_state *fin,
                          const uint8_t *arena, const uint8_t *initial);
int      dt_results_close(dt_results *r);
#endif
