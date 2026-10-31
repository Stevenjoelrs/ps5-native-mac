/* dt_corpus.c — portable corpus loader, arena mapping and result writer.
 * Shared by dt_driver (single-thread semantics tests) and dt_litmus. */
#define _GNU_SOURCE
#include "dt_corpus.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static uint8_t *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n ? (size_t)n : 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static size_t pad8(size_t n) { return (n + 7) & ~(size_t)7; }

int dt_corpus_load(const char *path, dt_corpus *c) {
    memset(c, 0, sizeof *c);
    size_t len;
    uint8_t *buf = slurp(path, &len);
    if (!buf) return -1;
    if (len < sizeof(dt_file_header)) goto bad;
    memcpy(&c->hdr, buf, sizeof c->hdr);
    if (memcmp(c->hdr.magic, DT_CORPUS_MAGIC, 8) || c->hdr.version != DT_ABI_VERSION) goto bad;
    if (c->hdr.arena_base != DT_ARENA_BASE || c->hdr.arena_size != DT_ARENA_SIZE) goto bad;
    c->tests = calloc(c->hdr.count ? c->hdr.count : 1, sizeof(dt_test));
    size_t p = sizeof(dt_file_header);
    for (uint32_t i = 0; i < c->hdr.count; i++) {
        dt_corpus_rec rec;
        if (p + sizeof rec > len) goto bad;
        memcpy(&rec, buf + p, sizeof rec);
        p += sizeof rec;
        dt_test *t = &c->tests[i];
        t->index = i;
        memcpy(t->id, rec.id, 64);
        t->id[63] = 0;
        t->code_addr = rec.code_addr;
        t->code_len = rec.code_len;
        t->flags = rec.flags;
        t->init = rec.init;
        if (p + pad8(rec.code_len) > len) goto bad;
        t->code = buf + p;
        p += pad8(rec.code_len);
        t->n_patches = rec.n_patches;
        dt_patch *pt = calloc(rec.n_patches ? rec.n_patches : 1, sizeof(dt_patch));
        for (uint32_t k = 0; k < rec.n_patches; k++) {
            uint32_t hdr[2];
            if (p + 8 > len) goto bad;
            memcpy(hdr, buf + p, 8);
            p += 8;
            if (hdr[0] + (uint64_t)hdr[1] > DT_ARENA_SIZE || p + pad8(hdr[1]) > len) goto bad;
            pt[k].off = hdr[0];
            pt[k].len = hdr[1];
            pt[k].data = buf + p;
            p += pad8(hdr[1]);
        }
        t->patches = pt;
    }
    c->blob = buf;
    return 0;
bad:
    fprintf(stderr, "dt: corpus %s is malformed or has a different ABI version/layout\n", path);
    free(buf);
    return -1;
}

int dt_corpus_find(const dt_corpus *c, const char *id) {
    for (uint32_t i = 0; i < c->hdr.count; i++)
        if (!strcmp(c->tests[i].id, id)) return (int)i;
    return -1;
}

uint8_t *dt_arena_map(void) {
    void *want = (void *)(uintptr_t)DT_ARENA_BASE;
    int fl = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
    fl |= MAP_FIXED_NOREPLACE;
#endif
    void *p = mmap(want, DT_ARENA_SIZE, PROT_READ | PROT_WRITE, fl, -1, 0);
    if (p == MAP_FAILED) { perror("dt: mmap arena"); return NULL; }
    if (p != want)
        fprintf(stderr, "dt: note: arena mapped at %p, not at DT_ARENA_BASE; "
                        "backend must translate guest addresses\n", p);
    return (uint8_t *)p;
}

void dt_arena_prepare(uint8_t *arena, const dt_test *t, uint8_t *initial_copy) {
    for (uint32_t o = 0; o < DT_ARENA_SIZE; o++) arena[o] = dt_arena_pattern(o);
    for (uint32_t k = 0; k < t->n_patches; k++)
        memcpy(arena + t->patches[k].off, t->patches[k].data, t->patches[k].len);
    if (initial_copy) memcpy(initial_copy, arena, DT_ARENA_SIZE);
}

int dt_results_open(dt_results *r, const char *path, uint32_t count, const char *producer) {
    r->f = fopen(path, "wb");
    if (!r->f) { perror(path); return -1; }
    dt_file_header h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, DT_RESULT_MAGIC, 8);
    h.version = DT_ABI_VERSION;
    h.count = count;
    h.arena_base = DT_ARENA_BASE;
    h.arena_size = DT_ARENA_SIZE;
    h.code_base = DT_CODE_BASE;
    strncpy(h.producer, producer, sizeof h.producer - 1);
    fwrite(&h, sizeof h, 1, r->f);
    r->written = 0;
    return 0;
}

int dt_results_write(dt_results *r, const dt_test *t, uint32_t status, const dt_state *fin,
                     const uint8_t *arena, const uint8_t *initial) {
    /* Collect maximal runs of changed bytes. */
    uint32_t n = 0;
    for (uint32_t o = 0; o < DT_ARENA_SIZE;) {
        if (arena[o] == initial[o]) { o++; continue; }
        while (o < DT_ARENA_SIZE && arena[o] != initial[o]) o++;
        n++;
    }
    dt_result_rec rec;
    memset(&rec, 0, sizeof rec);
    memcpy(rec.id, t->id, 64);
    rec.status = status;
    rec.n_changes = n;
    rec.final = *fin;
    fwrite(&rec, sizeof rec, 1, r->f);
    static const uint8_t zeros[8];
    for (uint32_t o = 0; o < DT_ARENA_SIZE;) {
        if (arena[o] == initial[o]) { o++; continue; }
        uint32_t s = o;
        while (o < DT_ARENA_SIZE && arena[o] != initial[o]) o++;
        uint32_t hdr[2] = { s, o - s };
        fwrite(hdr, 8, 1, r->f);
        fwrite(arena + s, 1, o - s, r->f);
        fwrite(zeros, 1, pad8(o - s) - (o - s), r->f);
    }
    r->written++;
    return 0;
}

int dt_results_close(dt_results *r) {
    /* Patch the count in case the run was filtered. */
    fseek(r->f, 12, SEEK_SET);
    fwrite(&r->written, 4, 1, r->f);
    return fclose(r->f);
}
