#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_rt.h"
int main(int argc, char** argv) {
    extern void map_guest_image(const char*);
    map_guest_image(argv[1]);
    char name[64]; unsigned long long a[6];
    uint8_t* stack = aligned_alloc(16, 1 << 20);
    static RecompCtx c;
    while (scanf("%63s %llu %llu %llu %llu %llu %llu", name, &a[0],&a[1],&a[2],&a[3],&a[4],&a[5]) == 7) {
        uint64_t fn = 0;
        for (uint64_t k = 0; k < recomp_table_count; ++k)
            if (strcmp(recomp_table[k].name, name) == 0) fn = recomp_table[k].guest + recomp_load_bias;
        if (!fn) { printf("missing\n"); continue; }
        recomp_ctx_init(&c);
        c.r[4] = (uint64_t)(uintptr_t)(stack + (1 << 20) - 64);
        uint64_t args[6]; for (int i = 0; i < 6; ++i) args[i] = a[i];
        printf("%" PRIu64 "\n", recomp_guest_call(&c, fn, 6, args)); fflush(stdout);
    }
}
