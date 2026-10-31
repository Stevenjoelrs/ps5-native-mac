#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "fns.h"
int main(void) {
  char name[64]; unsigned long long a[6];
  while (scanf("%63s %llu %llu %llu %llu %llu %llu", name, &a[0],&a[1],&a[2],&a[3],&a[4],&a[5]) == 7) {
    int k; for (k = 0; fns[k].n; ++k) if (!strcmp(fns[k].n, name)) break;
    if (!fns[k].n) { printf("missing\n"); continue; }
    printf("%llu\n", fns[k].f(a[0],a[1],a[2],a[3],a[4],a[5])); fflush(stdout);
  }
}
