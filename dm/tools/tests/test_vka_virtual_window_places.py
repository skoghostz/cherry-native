"""A wide window of a virtual pool (whole 8 MiB steps) that cannot bind all its pieces when it is made takes none of the VW_MAX places."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

GFX = Path(__file__).resolve().parents[2] / "gfx"


def function(source, start):
    i = source.index(start)
    return source[i:source.index("\n}", i) + 2] + "\n"


def engine():
    """The real look-up, its plans and its binds, over maps and memory of the test's own. Binds are carried out at once: bound is what each buffer reaches"""
    mem = (GFX / "vk_android/vka_mem.c").read_text()
    types = [re.search(p, mem).group() for p in (r"enum \{ VW_MAX = [^}]*\};", r"typedef struct \{ uint64_t v, n; VkDeviceMemory mem;[^}]*\} vpiece;",
                                                 r"typedef struct \{ uint64_t lo, hi; VkBuffer buf;[^}]*\} vwin;")]
    return r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t VkDeviceMemory, VkDeviceSize, VkBuffer;
#define VK_NULL_HANDLE 0
""" + "\n".join(types) + r"""
#define VRED(...) ((void)(0 && printf(__VA_ARGS__)))
#define VRED_ONCE(...) VRED(__VA_ARGS__)
#define VLOG(...) VRED(__VA_ARGS__)
#define VKA_ENV(name, d) (d)
typedef struct { uintptr_t lo, hi; uint32_t head; int sparse_ok; VkDeviceMemory mem; uint64_t uid; } seg_t;
#define G ((uint64_t)VW_GRAN)
#define STEP (8ull << 20)
#define BASE 0x7000000000ull
enum { PAGES = 66 * 128, REACH = 260 };   // the virtual pool: PAGES granules from BASE, each mapped to memory of its own
static uint8_t gone[PAGES], unfit[PAGES], odd[PAGES], later[PAGES];   // not mapped; mapped to memory that sparse buffers do not take, that lies off the granule, that is not placed yet
static struct { int sparse_buf, dev; uint64_t sb_align, ub_align; struct { struct { uint64_t minTexelBufferOffsetAlignment; } limits; } props; } V = {.sparse_buf = 1};
static vwin g_vw[VW_MAX]; static int g_nvw, given, plans, taken_back, breaks; static _Atomic uint64_t g_sg_gen = 1; static uint64_t maps = 1; static pthread_mutex_t g_vwmu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t mem, off, uid; } bound[VW_MAX + 1][REACH];
static uint64_t memory(uint64_t i) { return 0x5000000000ull + i * 2 * G; }   // (never next to each other: each granule is a piece)
static int seg_at(uintptr_t a, seg_t *g) {
    uint64_t i = (a - 0x5000000000ull) / G / 2;
    if (i >= PAGES || later[i] || a - memory(i) >= G) return 0;
    *g = (seg_t){memory(i), memory(i) + G, odd[i] ? 0x1000 : 0, !unfit[i], 100 + i, 1 + i}; return 1;
}
static uint64_t nvn_sparse_run(uint64_t a, uint64_t n, uint64_t *ph) {
    uint64_t i = (a - BASE) / G; if (a < BASE || i >= PAGES || gone[i]) return 0;
    uint64_t left = BASE + (i + 1) * G - a; *ph = memory(i) + (a - BASE) % G; return n < left ? n : left;
}
static uint64_t nvn_sparse_gen(void) { return maps; }
static void mtl_pool_need(const void *p, uint64_t n, const char *w) { (void)p; (void)n; (void)w; }
static int vks_timeline(void) { return 1; }
static int vka_hung(void) { return 0; }
static int vw_phase_on(void) { return PHASE; }
static uint64_t vw_up(uint64_t n) { return (n + VW_GRAN - 1) & ~(uint64_t)(VW_GRAN - 1); }
static VkDeviceMemory vw_zero(void) { return 9; }
static int vks_buf_bind(VkBuffer b, uint64_t at, uint64_t n, uint64_t mem, uint64_t off, uint64_t uid) {
    assert(b && b <= VW_MAX && !(at % G) && !(n % G) && !(off % G) && at + n <= REACH * G);
    for (uint64_t i = 0; i < n / G; i++) { bound[b][at / G + i].mem = mem; bound[b][at / G + i].off = off + (mem == 9 ? 0 : i * G); bound[b][at / G + i].uid = uid; }
    return 1;
}
static void destroy(int dev, VkBuffer b, const void *a) {   // only a buffer that nothing was queued for may go at once
    (void)dev; (void)a; taken_back++; for (int i = 0; i < REACH; i++) assert(!bound[b][i].mem);
}
static struct { void (*vkDestroyBuffer)(int, VkBuffer, const void *); } vk = {destroy};
""" + "".join(function(mem, f).replace("{", "{ plans++;", 1 if f in ("static int vw_pieces(", "static int vw_plan(") else 0)
                 for f in ("static int vw_pieces(", "static int vw_runs(", "static uint64_t vw_phase_at(", "static int vw_plan(", "static int vw_holds(", "static int vw_fill(")) + mem[mem.index("#define VW_SAME("):mem.index("static vwin *vw_new(")] + r"""
static vwin *vw_new(uint64_t lo, uint64_t hi, uint64_t sh) {
    if (g_nvw == VW_MAX) return NULL;
    vwin *w = &g_vw[g_nvw++]; memset(w, 0, sizeof *w); w->lo = lo; w->hi = hi; w->sh = sh; w->size = hi - lo + (vw_phase_on() ? VW_GRAN : 0); w->buf = (uint64_t)g_nvw;
    if (breaks) { unfit[breaks] = 1; maps++; breaks = 0; }   // the game maps other memory while the window is made
    return w;
}
""" + function(mem, "uint64_t vka_vwin_run(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {").replace("    static int given;", "    /* clear() sets it back */") + r"""
static VkBuffer buf;   // of the last range served
// The range of n granules from granule i, half a granule into it: 1 when it is served whole, and then every byte of it is the memory the game has there (nothing mapped: the zeroed memory)
static int range(int i, int n) {
    VkDeviceSize off; uint64_t len = (uint64_t)n * G, r = vka_vwin_run(BASE + (uint64_t)i * G + G / 2, len - G / 2, &buf, &off);
    if (!r) return 0;
    assert(r == len - G / 2);
    for (uint64_t x = G / 2; x < (uint64_t)n * G; x += G / 2) {   // the first byte of each half granule, by the buffer's offset
        uint64_t k = (uint64_t)i + x / G, at = off + x - G / 2; __typeof__(bound[0][0]) b = bound[buf][at / G];
        if (gone[k]) assert(b.mem == 9 && !b.uid); else assert(b.mem == 100 + k && b.uid == 1 + k && b.off + at % G == (odd[k] ? 0x1000 : 0) + x % G);
    }
    return 1;
}
static int wide(void) { return g_vw[buf - 1].wide; }
static int wides(void) { int n = 0; for (int i = 0; i < g_nvw; i++) n += g_vw[i].wide; return n; }
static void clear(void) { (void)vk; g_nvw = given = plans = taken_back = breaks = 0; maps++; memset(g_vw, 0, sizeof g_vw); memset(bound, 0, sizeof bound); memset(gone, 0, sizeof gone); memset(unfit, 0, sizeof unfit); memset(odd, 0, sizeof odd); memset(later, 0, sizeof later); }
"""


class VirtualWindowPlaces(unittest.TestCase):
    def check_c(self, body, phases=(1, 0)):
        """Under both forms of a window: DM_VK_VW_PHASE=1 and 0"""
        for phase in phases:
            with self.subTest(phase=phase), tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp) / "t.c"
                source.write_text(engine().replace("return PHASE;", f"return {phase};") + "int main(void) {\n" + body + "\n    return 0;\n}\n")
                exe = source.with_suffix("")
                subprocess.run(["cc", "-std=gnu11", "-O1", "-Wall", "-Wno-unused-function", "-Werror", "-fsanitize=address,undefined", source, "-o", exe], check=True)
                subprocess.run([exe], check=True)

    def test_a_wide_window_serves_the_ranges_of_its_step(self):
        self.check_c("    for (int i = 0; i + 2 <= 128; i++) assert(range(i, 2) && wide());\n    assert(g_nvw == 1);")

    def test_ranges_in_steps_that_cannot_be_wide_get_all_the_places(self):
        """One granule in each 8 MiB step is of memory that sparse buffers do not take: every place goes to a range of its own, as many as there are"""
        self.check_c(r"""
  uint8_t *kinds[] = {unfit, odd};   // (or memory that lies off the granule)
  for (int kind = 0; kind < 2; kind++) {
    clear(); for (int s = 0; s < PAGES / 128; s++) kinds[kind][s * 128 + 127] = 1;
    int whole = 0; for (int i = 0; i + 2 <= PAGES; i += 4) if (i % 128 < 124) whole += range(i, 2) && !wide();
    assert(whole == VW_MAX && g_nvw == VW_MAX && !wides());
    whole = 0; for (int i = 0; i + 2 <= PAGES; i += 4) if (i % 128 < 124) whole += range(i, 2);
    assert(whole == VW_MAX);   // the same ranges again
  }""")

    def test_a_step_whose_memory_is_not_placed_yet(self):
        self.check_c(r"""
    memset(later, 1, 128); assert(!range(3, 2) && !wides() && g_nvw == 1 && taken_back == 1);
    memset(later, 0, 128); atomic_fetch_add(&g_sg_gen, 1); assert(range(3, 2) && !wide() && range(60, 2) && wide() && g_nvw == 2);""")

    def test_a_step_of_too_many_pieces(self):
        """Two steps of a piece for each granule, and the spare granule after them, are more than VW_PIECES: the range across the steps gets its own, and each step can still be wide"""
        self.check_c(r"""
    gone[60] = gone[62] = 1;
    assert(range(127, 2) && !wide() && g_nvw == 1);
    assert(range(3, 2) && wide() && range(140, 2) && wide() && g_nvw == 3);
    assert(range(59, 5) && wide() && g_nvw == 3);   // the bytes the game has not mapped read the zeroed memory""", (1,))

    def test_a_wide_window_that_breaks_later_is_not_used_again(self):
        """Its buffer may be in recorded commands, so it is not destroyed and keeps its place. The step gets another one once it can be bound whole"""
        self.check_c(r"""
  uint8_t *kinds[] = {unfit, odd};
  for (int kind = 0; kind < 2; kind++) {
    clear(); assert(range(3, 2) && wide()); VkBuffer first = buf;
    kinds[kind][90] = gone[100] = 1; maps++;
    for (int i = 0; i < 80; i += 4) assert(range(i, 2) && !wide());
    if (vw_phase_on() && kind) assert(bound[first][100].mem == 9);   // the pieces that fit follow the maps once more: commands recorded with it may still be submitted
    assert(g_nvw == 21 && wides() == 1 && g_vw[0].bad && taken_back == 20);   // the broken one, and a window for each range
    kinds[kind][90] = 0; maps++;
    assert(range(89, 2) && wide() && buf != first && wides() == 2 && g_nvw == 22);
  }""")

    def test_wide_windows_are_tried_a_limited_number_of_times(self):
        """A place that was given back counts as used here: after 256 places, used or given back, a range only tries a window of its own"""
        self.check_c(r"""
    for (int s = 0; s < PAGES / 128 - 1; s++) unfit[s * 128 + 127] = 1;
    int n = 0; for (int i = 0; n < 200; i += 4) if (i % 128 < 124) { assert(range(i, 2) && !wide()); n++; }
    assert(taken_back == 128 && plans == 128 + 200 && g_nvw == 200 && range(PAGES - 60, 2) && !wide());
    clear(); for (int s = 0; s < 32; s++) unfit[s * 128 + 127] = 1;
    n = 0; for (int i = 0; n < 127; i += 4) if (i % 128 < 124) { assert(range(i, 2) && !wide()); n++; }
    assert(g_nvw + taken_back == 254 && range(PAGES - 60, 2) && wide() && range(PAGES - 200, 2) && wide() && g_nvw + taken_back == 256 && range(PAGES - 300, 2) && !wide());""")

    def test_a_smaller_range_keeps_its_window_when_a_larger_one_fails(self):
        """Wide windows end where they did when each failed one kept its place. One made later would serve the smaller range until the step breaks, and the range would be left with the larger one's window"""
        self.check_c(r"""
    for (int s = 0; s < PAGES / 128 - 1; s++) unfit[s * 128 + 127] = 1;
    int n = 0, at = PAGES - 128; for (int i = 0; n < 128; i += 4) if (i % 128 < 124) { assert(range(i, 2) && !wide()); n++; }
    assert(range(at + 3, 2) && !wide());
    unfit[at + 6] = 1; maps++; assert(!range(at + 3, 5) && range(at + 3, 2));""")

    def test_the_maps_change_while_a_wide_window_is_made(self):
        self.check_c("    breaks = 90; assert(range(3, 2) && !wide() && !wides() && g_nvw == 1 && taken_back == 1);\n    unfit[90] = 0; maps++; assert(range(60, 2) && wide());")

    def test_a_plan_that_fails_is_not_made_again(self):
        """A range of more pieces than a window can have: planned once, and again when the maps or the segment table change"""
        self.check_c(r"""
    assert(!range(0, 257) && plans == 1 && g_nvw == 1);
    int before = plans; for (int i = 0; i < 9; i++) assert(!range(0, 257)); assert(plans == before && g_nvw == 1);
    maps++; assert(!range(0, 257) && plans == before + 1); atomic_fetch_add(&g_sg_gen, 1); assert(!range(0, 257) && !range(0, 257) && plans == before + 2);
    memset(gone + 1, 1, 200); maps++; assert(range(0, 257));""", (0,))

    def test_a_pool_that_goes_changes_the_number_of_the_maps(self):
        """A failed plan stands while this number and the segment table's both stay the same. A pool that goes leaves it 0 while no request to map or unmap was ever made: the Metal renderer takes 0 as leave for its faster copies"""
        nvn = (GFX / "nvn/hle_nvn.c").read_text()
        code = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
struct vpool { uint8_t *base; uint64_t len, size; int nrun; struct { uint64_t lo, hi; } run[1]; void **pt, *buffer_pages; };
typedef struct { struct vpool *vp; } pool_t;
static struct vpool *of[3], **g_vp = of; static int g_nvp; static _Atomic uint64_t g_vp_gen;
#define mtl_pool_del(p) ((void)(p))
#define munmap(p, n) ((void)(p))
""" + function(nvn, "static void vpool_drop(pool_t *o) {") + r"""
int main(void) {
    pool_t p[3] = {{0}}; for (int i = 0; i < 3; i++) { of[g_nvp++] = p[i].vp = calloc(1, sizeof(struct vpool)); }
    vpool_drop(&p[2]); assert(!g_vp_gen && g_nvp == 2);
    g_vp_gen = 1;   // the first request
    vpool_drop(&p[0]); assert(g_vp_gen == 2 && g_nvp == 1 && of[0] == p[1].vp && !p[0].vp);
    vpool_drop(&p[0]); assert(g_vp_gen == 2);   // (it had none any more)
    vpool_drop(&p[1]); assert(g_vp_gen == 3 && !g_nvp);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "t.c"
            source.write_text(code)
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-fsanitize=address,undefined", source, "-o", source.with_suffix("")], check=True)
            subprocess.run([source.with_suffix("")], check=True)

    def test_all_places_used(self):
        """Ranges that have a window keep it; a new one is cut at its first run, and a wide window that is there still serves new ranges of its step"""
        self.check_c(r"""
    assert(range(3, 2) && wide()); VkBuffer first = buf;
    for (int s = 1; s < PAGES / 128; s++) unfit[s * 128 + 127] = 1;
    for (int i = 128; g_nvw < VW_MAX; i++) if (i % 128 < 124) assert(range(i, 2) && !wide());
    assert(!range(4000, 2) && range(70, 2) && buf == first && range(128, 2) && g_nvw == VW_MAX);""")


if __name__ == "__main__":
    unittest.main()
