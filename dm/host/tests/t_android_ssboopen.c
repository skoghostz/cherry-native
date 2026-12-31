// The reach of a storage buffer bound without a size (vka_ssbo_open.h), on Resident Evil 4's material buffer as its log maps it
#include <stdio.h>
#include <stdlib.h>
#include "../../gfx/vk_android/vka_ssbo_open.h"
static struct { uint64_t v, n, p; } M[] = {{0x6f42c00000, 0x220000, 0x49af1e0000}, {0x6f42e20000, 0x400000, 0x49a8800000}, {0x6f43220000, 0x400000, 0x49a8400000},
    {0x6f43620000, 0x400000, 0x49a8000000}, {0x6f43a20000, 0x400000, 0x49a7c00000}, {0x6f43e20000, 0x1f0000, 0x49a7800000}, {0x6f44c00000, 0x210000, 0x49a79f0000},
    {0x7000000000, 0x10000000, 0x5000000000}};
static uint64_t run(uint64_t a, uint64_t n, uint64_t *ph) {
    for (unsigned i = 0; i < sizeof M / sizeof *M; i++) if (a >= M[i].v && a < M[i].v + M[i].n) { uint64_t k = M[i].v + M[i].n - a; *ph = M[i].p + (a - M[i].v); return k < n ? k : n; }
    return 0;
}
#define OK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
int main(void) {
    OK(vkso_extent(0x6f42c00000, run) == 0x1410000);                      // all six pieces, to the hole
    OK(vkso_extent(0x6f42c04300, run) == 0x1410000 - 0x4300);             // the same end from inside
    OK(vkso_extent(0x6f44010000, run) == 0);                              // nothing mapped
    OK(vkso_extent(0x6f44c00000, run) == 0x210000);                       // one piece
    OK(vkso_extent(0x7000000000, run) == 0x3000000);                      // limited
    OK(0x7000000100 + vkso_extent(0x7000000100, run) == 0x7003000000);    // and near addresses end together
    puts("t_android_ssboopen OK"); return 0;
}
