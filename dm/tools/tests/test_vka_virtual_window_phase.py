"""A window whose pieces all lie the same amount off the sparse granule is bound whole from a shifted start (DM_VK_VW_PHASE); a piece at another phase reads zeroed memory."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

GFX = Path(__file__).resolve().parents[2] / "gfx"


def function(source, start):
    i = source.index(start)
    return source[i:source.index("\n}", i) + 2] + "\n"


class VirtualWindowPhase(unittest.TestCase):
    def test_phase(self):
        mem = (GFX / "vk_android/vka_mem.c").read_text()
        sizes = re.search(r"enum \{ VW_MAX = [^}]*\};", mem).group()
        piece = re.search(r"typedef struct \{ uint64_t v, n; VkDeviceMemory mem;[^}]*\} vpiece;", mem).group()
        window = re.search(r"typedef struct \{ uint64_t lo, hi; VkBuffer buf;[^}]*\} vwin;", mem).group()
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint64_t VkDeviceMemory, VkDeviceSize, VkBuffer;
""" + sizes + "\n" + piece + "\n" + window + r"""
typedef struct { uintptr_t lo, hi; uint32_t head; int sparse_ok; VkDeviceMemory mem; uint64_t uid; } seg_t;
// 4 MiB physical pools, each a segment of its own (not next to each other); maps: virtual [v, v + n) -> pool k from offset o
#define POOL 0x400000ull
static uint64_t head[8];
static struct { uint64_t v, n, k, o; } map[16]; static int nmap;
static uint64_t pool_at(uint64_t k) { return 0x5000001000ull + k * (POOL + 0x3000); }
static void map_pools(uint64_t vbase, int from, int to) { for (int k = from; k < to; k++) map[nmap++] = (typeof(map[0])){vbase + (uint64_t)k * POOL, POOL, (uint64_t)k, 0}; }
static int seg_at(uintptr_t a, seg_t *g) {
    for (uint64_t k = 0; k < 8; k++) if (a >= pool_at(k) && a < pool_at(k) + POOL) { *g = (seg_t){pool_at(k), pool_at(k) + POOL, (uint32_t)head[k], 1, 100 + k, k + 1}; return 1; }
    return 0;
}
static uint64_t nvn_sparse_run(uint64_t a, uint64_t n, uint64_t *ph) {
    for (int i = 0; i < nmap; i++) if (a >= map[i].v && a < map[i].v + map[i].n) {
        uint64_t left = map[i].v + map[i].n - a; *ph = pool_at(map[i].k) + map[i].o + (a - map[i].v); return n < left ? n : left;
    }
    return 0;
}
static void mtl_pool_need(const void *p, uint64_t n, const char *w) { (void)p; (void)n; (void)w; }
static uint64_t vw_up(uint64_t n) { return (n + VW_GRAN - 1) & ~(uint64_t)(VW_GRAN - 1); }
static VkDeviceMemory vw_zero(void) { return 9; }
""" + "".join(function(mem, f) for f in ("static int vw_pieces(", "static int vw_runs(", "static uint64_t vw_phase_at(", "static int vw_plan(", "static int vw_holds(", "static int vw_fill(")) + r"""
static vwin w; static vpiece pp[VW_PIECES], strict[VW_PIECES]; static char why[200];
// A window made for addr as vka_vwin_run makes it with DM_VK_VW_PHASE=1, its pieces planned and filled as vw_sync does; returns the pieces of memory bound
static int make(uint64_t addr, uint64_t len, int *skipped) {
    memset(&w, 0, sizeof w);
    w.lo = addr & ~(uint64_t)(VW_GRAN - 1); w.hi = w.lo + vw_up(addr + len - w.lo); w.sh = vw_phase_at(w.lo, addr); w.size = w.hi - w.lo + VW_GRAN;
    int real = vw_plan(&w, pp, VW_PIECES, skipped, why, sizeof why); assert(real >= 0);
    uint64_t base = w.lo - w.sh; int n = vw_fill(base, base + w.size, pp, real, w.p, VW_PIECES); assert(n >= real);
    w.np = n; w.real = real; w.skipped = *skipped;
    uint64_t at = 0;   // the buffer is covered from 0 to its end by granule-aligned binds that stay inside their memory
    for (int i = 0; i < n; i++) {
        uint64_t b = w.p[i].v - base; assert(b == at && !(b % VW_GRAN) && !(w.p[i].moff % VW_GRAN) && !(w.p[i].n % VW_GRAN));
        if (w.p[i].mem != 9) assert(w.p[i].moff + w.p[i].n <= POOL + head[w.p[i].uid - 1]);
        at += w.p[i].n;
    }
    assert(at == w.size);
    return real;
}
// Every mapped page of [lo, hi) reads its own memory through the window, or the zeroed memory (zero_ok); never another page's
static void check_pages(int zero_ok) {
    uint64_t base = w.lo - w.sh;
    for (uint64_t a = w.lo; a < w.hi; a += 4096) {
        uint64_t ph = 0; seg_t g; if (!nvn_sparse_run(a, 1, &ph)) continue;
        assert(seg_at((uintptr_t)ph, &g));
        uint64_t x = a - base; int found = 0;
        for (int i = 0; i < w.np && !found; i++) {
            uint64_t b = w.p[i].v - base; if (x < b || x >= b + w.p[i].n) continue;
            found = 1;
            if (w.p[i].mem == 9) assert(zero_ok);
            else assert(w.p[i].mem == g.mem && w.p[i].moff + (x - b) == ph - g.lo + g.head);
        }
        assert(found);
    }
}
int main(void) {
    int sk;
    // Devil May Cry 5: the pool 0xb000 past a granule, a window from the granule whose first 0xb000 bytes are the end of a pool
    uint64_t lo = 0x6f054d0000ull; nmap = 0; map_pools(lo + 0xb000 - 4 * POOL, 0, 8);
    assert(vw_pieces(lo, lo + 0x880000, strict, VW_PIECES, why, sizeof why) == -1);
    assert(strstr(why, "piece at virtual +0 (0xb000 bytes) is 0x3f5000 into its segment of 0x400000 bytes"));
    assert(make(lo + 0x40, 0x880000 - 0x40, &sk) == 4 && !sk && w.sh == 0x5000);
    assert(w.p[0].v == lo - 0x5000 && w.p[0].moff == 0x3f0000 && w.p[0].mem == 103 && w.p[0].n == VW_GRAN);
    assert(w.p[1].v == lo + 0xb000 && w.p[1].moff == 0 && w.p[1].mem == 104 && w.p[1].n == POOL);
    check_pages(0); assert(vw_holds(&w, lo + 0x40, 0x880000 - 0x40) && vw_holds(&w, lo + 0x500000, 0x1000));
    // Devil May Cry 5: 0x3000 bytes at 0x3fd000, so a shift of 0xd000; a window made for an address in the second piece has the same shift
    lo = 0x6f16cb0000ull; nmap = 0; map_pools(lo + 0x3000 - 4 * POOL, 0, 8);
    assert(make(lo, 0x880000, &sk) == 4 && !sk && w.sh == 0xd000); check_pages(0);
    assert(make(lo + 0x8000, 0x10000, &sk) == 2 && !sk && w.sh == 0xd000); check_pages(0);
    // A pool on a granule: no shift, and the same binds as vw_pieces gives
    lo = 0x71f41a0000ull; nmap = 0; map_pools(0x71f3db0000ull, 0, 8);
    int n = vw_pieces(lo, lo + 0x890000, strict, VW_PIECES, why, sizeof why); assert(n == 4);
    assert(make(lo + 0x123, 0x890000 - 0x123, &sk) == 4 && !sk && w.sh == 0);
    for (int i = 0; i < n; i++) assert(pp[i].v == strict[i].v && pp[i].mem == strict[i].mem && pp[i].moff == strict[i].moff && pp[i].n == vw_up(strict[i].n));
    check_pages(0);
    // Another phase in the middle (pool 5, the third piece, with a head of 0x1000): it is left out, the pieces around it stay bound, and a range that reaches it is not served
    lo = 0x6f054d0000ull; nmap = 0; map_pools(lo + 0xb000 - 4 * POOL, 0, 8); head[5] = 0x1000;
    assert(make(lo + 0x40, 0x880000 - 0x40, &sk) == 3 && sk == 1 && w.sh == 0x5000); check_pages(1);
    assert(vw_holds(&w, lo + 0x40, 0x100) && vw_holds(&w, lo + 0xb000 + 0x1000, 0x100) && !vw_holds(&w, lo + 0xb000 + POOL + 0x2000, 0x100) && vw_holds(&w, lo + 0xb000 + 2 * POOL + 0x3000, 0x100));
    // A range that starts in a bound piece and reaches the skipped one is not served either: its later bytes would read zeros. Up to the skipped piece it is
    assert(vw_holds(&w, lo + 0x40, 0xb000 + POOL - 0x40) && !vw_holds(&w, lo + 0x40, 0xb000 + POOL - 0x40 + 1) && !vw_holds(&w, lo + 0x40, 0x880000 - 0x40));
    head[5] = 0;
    // Two pieces of one phase in one granule (a mapping that changes 0x8000 into it): neither can be widened, the window binds no memory (the caller keeps its first run)
    lo = 0x6e00000000ull; nmap = 0; map[nmap++] = (typeof(map[0])){lo, 0x8000, 1, 0x3f0000}; map[nmap++] = (typeof(map[0])){lo + 0x8000, 0x18000, 2, 0x8000};
    assert(make(lo, 0x20000, &sk) == 0 && sk == 2);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "t.c"
            source.write_text(code)
            exe = source.with_suffix("")
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-fsanitize=address,undefined", source, "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
