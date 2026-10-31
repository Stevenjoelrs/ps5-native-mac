/* guest_loader.c — test-only guest image loader for NATIVE harnesses. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "recomp_rt.h"

#ifndef MAP_FIXED_NOREPLACE
/* macOS has no MAP_FIXED_NOREPLACE: pass the address as a hint (no MAP_FIXED, so
 * nothing existing is ever clobbered) and verify the kernel honoured it. */
#define MAP_FIXED_NOREPLACE 0
#endif

/* Minimal guest image loader (the real one is libkernel's module loader on the
 * Mac port): maps PT_LOADs, picks a base for ET_DYN, applies RELATIVE relocs. */
void map_guest_image(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); exit(2); }
    struct stat st;
    fstat(fd, &st);
    uint8_t* f = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    const uint16_t etype = *(uint16_t*)(f + 16);
    const uint64_t phoff = *(uint64_t*)(f + 32);
    const uint16_t phentsize = *(uint16_t*)(f + 54), phnum = *(uint16_t*)(f + 56);
    const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    const uint64_t base = etype == 3 /*ET_DYN*/ ? 0x6000000000ull : 0;  /* far from dyld shared cache / host heap on both OSes */
    recomp_load_bias = base;
    uint64_t dynVa = 0;
    /* One reservation covering every PT_LOAD (segments may share pages). */
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t* ph = f + phoff + (uint64_t)i * phentsize;
        const uint32_t type = *(uint32_t*)ph;
        const uint64_t va = *(uint64_t*)(ph + 16) + base, msz = *(uint64_t*)(ph + 40);
        if (type == 2) dynVa = va;
        if (type != 1) continue;
        if ((va & ~(page - 1)) < lo) lo = va & ~(page - 1);
        if (((va + msz + page - 1) & ~(page - 1)) > hi) hi = (va + msz + page - 1) & ~(page - 1);
    }
    void* m = mmap((void*)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m == MAP_FAILED || m != (void*)(uintptr_t)lo) { fprintf(stderr, "harness: cannot map guest image at 0x%" PRIx64 " (errno %d)\n", lo, errno); exit(2); }
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t* ph = f + phoff + (uint64_t)i * phentsize;
        if (*(uint32_t*)ph != 1) continue;
        const uint64_t off = *(uint64_t*)(ph + 8), va = *(uint64_t*)(ph + 16) + base, fsz = *(uint64_t*)(ph + 32);
        memcpy((void*)(uintptr_t)va, f + off, fsz);  /* guest code bytes are plain data here; nothing executes them */
    }
    if (dynVa) {
        uint64_t rela = 0, relasz = 0;
        for (const uint64_t* d = (const uint64_t*)(uintptr_t)dynVa; d[0]; d += 2) {
            if (d[0] == 7) rela = d[1] + base;   /* DT_RELA */
            if (d[0] == 8) relasz = d[1];        /* DT_RELASZ */
        }
        for (uint64_t r = rela; r && r < rela + relasz; r += 24) {
            const uint64_t roff = *(uint64_t*)(uintptr_t)r, info = *(uint64_t*)(uintptr_t)(r + 8);
            const int64_t add = *(int64_t*)(uintptr_t)(r + 16);
            if ((uint32_t)info == 8) *(uint64_t*)(uintptr_t)(roff + base) = base + (uint64_t)add;
            else { fprintf(stderr, "harness: unsupported relocation type %u\n", (unsigned)(uint32_t)info); exit(2); }
        }
    }
}

