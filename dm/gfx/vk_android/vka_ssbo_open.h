// How far a storage buffer bound without a size reaches in an NVN virtual pool (vka_mem.c vka_ssbo_run). No Vulkan here: dm/host/tests/t_android_ssboopen.c runs it on the PC
#pragma once
#include <stdint.h>
typedef uint64_t (*vkso_run_fn)(uint64_t addr, uint64_t len, uint64_t *physical);   // nvn_sparse_run: the first run of [addr, addr+len) on consecutive physical memory, 0 when addr is not mapped
enum { VKSO_STEP = 16 << 20 };
// The mapped bytes from addr on, over any number of physical pieces, up to the first page with nothing mapped or 32 to 48 MiB. The limit is a 16 MiB step of the address, not a
// length, so that addresses near each other end at the same place and share one window
static inline uint64_t vkso_extent(uint64_t addr, vkso_run_fn run) {
    uint64_t end = (addr / VKSO_STEP + 3) * VKSO_STEP, at = addr;
    while (at < end) {
        uint64_t ph = 0, k = run(at, end - at, &ph);
        if (!k || !ph) break;
        at += k;
    }
    return at - addr;
}
