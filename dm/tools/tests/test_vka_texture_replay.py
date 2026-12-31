"""Exercise texture replay using host-controlled fence and descriptor operations."""
import subprocess
import tempfile
import unittest
from pathlib import Path


DM = Path(__file__).resolve().parents[2]


TEX = (DM / "gfx/vk_android/vka_tex.c").read_text()

def section(first, end):
    start = TEX.index(first)
    return TEX[start:TEX.index(end, start)]


def run_fixture(code, *sources, args=((),)):
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / "replay.c"
        source.write_text("""#define vka_grid_enabled 0
#define grid_overlap(...) ((void)0)
#define grid_register(...) ((void)0)
#define grid_reject(...) 0
""" + code)
        exe = source.with_suffix("")
        subprocess.run(["cc", "-std=gnu11", "-Werror", "-fsanitize=address,undefined",
                        "-I", DM / "gfx/vk_android", "-I", DM / "gfx/nvn", "-I", DM / "gfx/nvn/include",
                        "-I", DM / "third_party/vulkan-headers/include",
                        source, *sources, "-o", exe], check=True)
        for argv in args:
            subprocess.run([exe, *argv], check=True)


class ReplayTextures(unittest.TestCase):
    def test_compute_handle_table_follows_gpu_writes(self):
        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
static struct { int ub_join, ub_shadows; } V;
static uint64_t recording = 1, completed, finish_on_read;
static int placed;
#define vka_done() completed
#define vka_rp_prep_fence() recording
#define vka_addr_run(a,n,b,o) (placed ? (n) : 0)
#define vka_rp_fence() recording
#define vka_tbuf_wrote(a,n) ((void)0)
#define grid_copy(src,dst,n,backed) assert(0)  // Diagnostics are off in this fixture.
#define vka_addr(...) 0
#define dm_guest_unmapped(...) 0
static uint64_t dm_guest_read_mapped(void *dst, uintptr_t addr, size_t n) {
    if (placed) { memset(dst, 0, n); return 1; }  // kernel rejects the placed page
    memcpy(dst, (void *)addr, n);
    if (finish_on_read) { completed = finish_on_read; finish_on_read = 0; }
    return 0;
}
"""
        code += section("enum { GW_COPY", "static int mip_moves")
        code += section("static uint64_t gw_base(", "// The storage [mem,")
        code += section("static const gw_t *gw_source(", "const char *vka_tex_index_read(")
        code += r"""
int main(void) {
    uint32_t cpu[] = {11, 12, 13, 14}, words[4], src = 51, id = 21;
    uintptr_t a = (uintptr_t)cpu;
    placed = 1;
    gw_add(GW_UPDATE, a, 4, 0, 0, &id);
    assert(vka_tex_handle_words(a, words, 4));
    assert(words[0] == 21 && words[1] == 12 && cpu[0] == 11);
    gw_add(GW_FILL, a + 16, 4, 0, 99, NULL);
    assert(!vka_tex_handle_words(a, words, 4));  // unrelated write
    id = 31;
    gw_add(GW_UPDATE, a, 4, 0, 0, &id);  // coalesced update in the same submission
    assert(vka_tex_handle_words(a, words, 4) && words[0] == 31);
    assert(!vka_tex_handle_words(a, words, 4));
    gw_add(GW_FILL, a + 4, 4, 0, 41, NULL);
    gw_add(GW_COPY, a + 8, 4, (uintptr_t)&src, 0, NULL);
    assert(vka_tex_handle_words(a, words, 4) && words[1] == 41 && words[2] == 51);
    placed = 0;
    assert(vka_tex_gw_read(a, sizeof cpu, words) && words[0] == 31);
    gw_add(GW_OPAQUE, a + 8, 4, 0, 0, NULL);
    assert(!vka_tex_gw_read(a, sizeof cpu, NULL));  // a full UBO shadow must still reject it
    assert(vka_tex_handle_words(a, words, 4) && words[2] == 0 && words[3] == 14);
    cpu[3] = 61;
    recording++;
    assert(vka_tex_handle_words(a, words, 4) && words[3] == 61);
    // A previous submission lands during the first read. The scan uses one
    // fence cutoff, then retries the opaque word once without a new write.
    for (int i = 0; i < g_ngw; i++) g_gw[i].fence = recording;
    finish_on_read = recording++;
    assert(vka_tex_handle_words(a, words, 4) && words[0] == 31 && !words[2]);
    cpu[2] = 71;
    assert(vka_tex_handle_words(a, words, 4) && words[2] == 71);
    assert(!vka_tex_handle_words(a, words, 4));

    // A copy reads its source at the copy's position in command order.
    uint32_t table[] = {80, 81, 82, 83}, intermediate[4] = {0};
    uintptr_t t = (uintptr_t)table, mid = (uintptr_t)intermediate;
    gw_add(GW_UPDATE, t, 4, 0, 0, &id);
    gw_add(GW_OPAQUE, t + 4, 4, 0, 0, NULL);
    gw_add(GW_FILL, t + 8, 4, 0, 88, NULL);
    gw_add(GW_COPY, mid, 16, t, 0, NULL);
    gw_add(GW_COPY, a, 16, mid, 0, NULL);
    gw_add(GW_OPAQUE, t + 4, 4, 0, 0, NULL);
    gw_add(GW_FILL, t, 16, 0, 99, NULL);
    assert(!vka_tex_gw_read(a, sizeof cpu, NULL));
    assert(vka_tex_handle_words(a, words, 4));
    assert(words[0] == id && !words[1] && words[2] == 88 && words[3] == 83);
    // A partly overwritten unknown word stays unknown until all bytes are known.
    gw_add(GW_UPDATE, a + 4, 2, 0, 0, &id);
    assert(vka_tex_handle_words(a, words, 4) && !words[1]);
    gw_add(GW_UPDATE, a + 6, 2, 0, 0, (uint8_t *)&id + 2);
    assert(vka_tex_handle_words(a, words, 4) && words[1] == id);
    for (int i = 0; i < g_ngw; i++) free(g_gw[i].data);
    free(g_gw);
}
"""
        run_fixture(code)

    def test_compute_handles_precede_aliased_output_writes(self):
        draw = (DM / "gfx/vk_android/vka_draw.c").read_text()
        bind = draw[draw.index("static int bind_sets("):draw.index("static int ahead_images(")]
        # Writable storage can alias the dispatch's input table. Binding that
        # output records an opaque write which would mask the initial handles.
        self.assertLess(bind.index("vka_tex_handle_words("), bind.index("stage_writes("))

    def test_large_image_room(self):
        # Run the prune scheduler and both candidate loops. Model an immediate
        # release and no separate saver cap, time budget or parked images.
        code = r"""
#include <assert.h>
#include <stdlib.h>
#include "vka_lowram.h"
typedef struct {
    uint64_t last_frame, bytes, pool_frame, last_fence;
    int holds, nkids, is_video, gpu_owned, refs, saver_recurs;
} vka_img;
static vka_img images[10], *g_live[10];
static int g_nlive = 10, scans;
static uint64_t g_room, g_prune_dry, g_img_bytes, g_img_keep, g_img_base_lim, g_img_ws;
static struct { uint64_t keep, cap, dry_bytes, dry_frame, keep_frames; } g_img_saver;
#define VKA_ENV(key, def) (def)
#define vka_imem_slack() 0
#define vka_imem_spare_bytes() 0
#define now_ns() 0
#define img_pool_dead(im) 0
#define park_once_stale(im, f, pf) 0
#define gpu_redrawn(im) 0
#define gpu_allowed(im) 0
#define vksm_cache_only(map, im, refs) (!(refs))
"""
        code += section("typedef struct { vka_img *im; uint64_t last;", "} prune_ent;") + "} prune_ent;\n"
        code += section("static int prune_cmp(", "\n")
        code += r"""
static void prune(uint64_t cur_frame, uint64_t request) {
    vktl_cfg cfg = {.psi = 1, .saver = 2};
    uint64_t total_bytes = g_img_bytes, g_img_keep_fr = 60;
    int pressed = 1;
    g_room = vklr_room(cfg.saver, request);
"""
        code += section("    static uint64_t prune_frame, prune_ns;", "    uint64_t done_fence = vka_done();")
        code += r"""
    scans++;
    uint64_t done_fence = 1, gpu_kept = 0;
    int video = 0, pool_keep = 1, pinned = 0, once_pf = 0, ngpu_kept = 0;
#define PBLK(k, im) ((void)0)
"""
        loop = TEX.index("\n", TEX.index("#define PBLK(k, im)"))
        code += TEX[loop:TEX.index("        uint64_t before = g_img_bytes", loop)]
        code += r"""
        g_img_bytes -= bytes;
        c[k].im->bytes = 0;
        total_bytes = g_img_bytes;
    }
"""
        code += section("    if (total_bytes > g_img_base_lim && !cut)", "    if (total_bytes > limit_bytes && !cut)")
        code += r"""
}
#define MB VKTL_MIB
int main(int argc, char **argv) {
    int dry_first = argc > 1;
    g_img_bytes = 1024 * MB;
    g_img_ws = 600 * MB;
    g_img_keep = g_img_base_lim = (dry_first ? 990 : 800) * MB;
    for (int i = 0; i < 10; i++) {
        g_live[i] = &images[i];
        images[i] = (vka_img){.last_frame = 65 + i, .bytes = 64 * MB};
    }
    images[0].gpu_owned = 1;
    images[1].saver_recurs = 1;
    images[2].last_fence = 2;
    images[3].refs = 1;
    images[4].holds = 1;
    images[5].pool_frame = 100;
    images[6].is_video = 1;
    images[7].last_frame = 100 - VKTL_WS_FRAMES;
    if (dry_first) {
        prune(100, 0);
        assert(g_prune_dry == 100 && g_img_bytes == 1024 * MB);
    }
    prune(100, 64 * MB);
    assert(g_img_bytes == 960 * MB && !images[8].bytes && images[9].bytes);
    prune(100, 128 * MB);
    assert(g_img_bytes == 896 * MB && !images[9].bytes);
    int done = scans;
    prune(100, 128 * MB);
    assert(scans == done && g_img_bytes == 896 * MB);
    for (int i = 0; i < 8; i++) assert(images[i].bytes);
    images[5].pool_frame = 101;
    images[7].last_frame++;
    images[9].bytes = 64 * MB;
    g_img_ws = 850 * MB;
    prune(101, 64 * MB);
    assert(g_img_bytes == 896 * MB);
    return 0;
}
"""
        run_fixture(code, args=((), ("dry",)))

    def test_pending_texture_update_keeps_placed_storage(self):
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
static uintptr_t a;
static uint64_t reserved = 12, placed, missing, reads;
#define vka_done() 11
#define vka_rp_prep_fence() reserved
#define dm_guest_unmapped(p,n) missing
static uint64_t vka_addr_run(uint64_t p, uint64_t n, VkBuffer *b, VkDeviceSize *o) {
    if (p < placed) return 0;
    uint64_t rest = 0x10000 - ((p - a) & 0xffff);
    return n < rest ? n : rest;
}
// Guest pages may be CPU accessible but unreadable via process_vm_readv.
static uint64_t dm_guest_read_mapped(void *out, uintptr_t p, size_t n) {
    reads++;
    if (p + n <= placed) { memcpy(out, (void *)p, n); return 0; }
    memset(out, 0, n);
    return (n + 4095) / 4096;
}
"""
        code += section("enum { GW_COPY,", "static _Atomic uint64_t g_ub_write_epoch;")
        code += section("static uint64_t gw_base(", "// A raw store's address")
        run_fixture(code + r"""
int main(void) {
    static _Alignas(4096) uint8_t mem[0x34600], expected[sizeof mem];
    uint8_t update[4] = {4,3,2,1};
    memset(mem, 0x5a, sizeof mem);
    memcpy(expected, mem, sizeof mem);
    memcpy(expected + 0x10008, update, sizeof update);
    a = (uintptr_t)mem;
    gw_t w[] = {{a + 0x10008, a + 0x1000c, 0, 7, 0, GW_UPDATE, 0, update}};
    g_gw = w; g_ngw = 1; g_gwseq = 8;
    uint64_t seen;
    // Whole placed range, mixed regular and placed pages, then regular RAM.
    uintptr_t starts[] = {a, a + 4096, a + sizeof mem};
    for (unsigned i = 0; i < 3; i++) {
        placed = starts[i];
        reads = 0;
        uint8_t *c = gw_content(mem, sizeof mem, &seen);
        assert(c && seen == 7 && !memcmp(c, expected, sizeof mem));
        assert(reads == (i != 0));
        free(c);
    }
    // No reservation, expired reservation, or unmapped pages. Never dereference
    // the inaccessible address or acknowledge the incomplete snapshot.
    a = placed = 0x40000;
    w->lo = a + 4; w->hi = a + 8;
    for (int i = 0; i < 3; i++) {
        reserved = i ? 10 + i : 0;
        missing = i == 2;
        uint8_t *c = gw_content((void *)a, 16, &seen);
        assert(c && !c[0] && !memcmp(c + 4, update, 4) && !c[15] && seen == 6);
        free(c);
    }
    // A full overwrite needs no prior bytes, even with inaccessible storage.
    reads = 0;
    w->lo = a; w->hi = a + 16; w->kind = GW_FILL; w->value = 0x07070707;
    uint8_t *filled = gw_content((void *)a, 16, &seen);
    assert(filled && seen == 7 && !reads);
    for (int i = 0; i < 16; i++) assert(filled[i] == 7);
    free(filled);
    w->kind = GW_OPAQUE;
    assert(!gw_content((void *)a, 16, &seen) && seen == 6);
    w->fence = 11;
    assert(!gw_content((void *)a, 16, &seen) && seen == 7);
}
""")

    def test_mip_writeback_checks_actual_segment_bits_and_retains_readers(self):
        source = (DM / "gfx/vk_android/vka_mip_back.inc").read_text()
        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "vka_gml.h"
typedef struct { VkBuffer buf; VkDeviceSize off; uint8_t *ptr; } vka_span;
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t completed = 7;
static struct { int sb_align; } V;
#define vka_done() completed
#define vka_shader_lib_differs() 0
#define VRED_ONCE(...) ((void)0)
#define vka_static(...) 0
"""
        code += section("typedef struct {\n    const uint8_t *table;", "static int img_by_mem(")
        code += source[source.index("enum { MIP_CHECK_MAX"):source.index("// An exact buffer copy")]
        run_fixture(code + r"""
int main(void) {
    uint32_t bits[2][VKA_GML_BITMAP_BYTES / 4] = {{123}, {456}};
    gml_log free_log = {.s.ptr=(uint8_t *)bits[1]};
    gml_log held = {.s.ptr=(uint8_t *)bits[0], .reuse_after=9, .next=&free_log};
    g_gml_free[0]=&held;
    uint8_t table[34 * DMSH_GMEM_MAP_ENTRY] = {0};
    for (unsigned i=1; i<=33; i++) {
        uint64_t r[2]={i*4096,(i+1)*4096};
        memcpy(table+i*DMSH_GMEM_MAP_ENTRY,r,sizeof r);
    }
    VkDescriptorBufferInfo bi;
    assert(vka_tex_gml_take(&bi,table,33));
    assert(g_gml_pending==&free_log && g_gml_free[0]==&held);
    assert(bits[0][0]==123 && !bits[1][0]);
    mip_check out[MIP_CHECK_MAX];
    // Segment numbers include the sink at 0. Cross a word boundary.
    uint64_t a=31*4096, n=3*4096;
    assert(mip_store_checks(a,n,out)==2);
    assert(out[0].word==0 && out[0].mask==0x80000000u);
    assert(out[1].word==1 && out[1].mask==3);
    assert(!mip_store_checks(0,4096,out));
    assert(!mip_store_checks(a+n,1,out));
    bits[1][0]=1u<<30;
    bits[1][1]=2;
    free_log.fence=8;
    assert(mip_store_checks(a,n,out)==2); // queued, never trust a partial bitmap
    completed=8;
    assert(mip_store_checks(a,n,out)==MIP_CONFLICT);
    assert(!mip_store_checks(a,n-4096,out));
    completed=9;
    assert(vka_tex_gml_take(&bi,table,33));
    assert(g_gml_pending==&held && !held.reuse_after && !bits[0][0]);
    assert(mip_store_checks(a,n,out)==MIP_CONFLICT);
    bits[1][1]=0;
    assert(mip_store_checks(a,n,out)==2 && out[0].log==&held);
    free(held.map);
    held.map=NULL;
    assert(mip_store_checks(a,n,out)==MIP_UNKNOWN);
    free(free_log.map);
    g_gml_pending=NULL;
    g_gml_none=1;
    assert(mip_store_checks(a,n,out)==MIP_UNKNOWN);
}
""")

    def test_edge_reads_under_shared_writes(self):
        code = r"""
#include <assert.h>
#include "vka_texlimit.h"
typedef struct {
    uint8_t *mem;
    struct { uint64_t size; } L;
    const void *span;
    uint64_t stamp, edge_h[2], mip_pgen;
    int vpool, edged, edge_skipped;
} vka_img;
static uint64_t generation = 1, granularity, hashed;
static uintptr_t dirty;
static int race;
#define mip_candidate(im) 0
#define first_read() ((void)0)
#define VLOGQ(...) ((void)0)
#define getpagesize() 4096
#define nvn_dirty_block_bytes() granularity
#define nvn_dirty_span(p,n) (&generation)
#define dm_guest_unmapped(a,n) 0
#define nvn_dirty_now() generation
#define nvn_dirty_protect(p,n) ((void)0)
static void wrote(uintptr_t p) { dirty = p & ~(granularity - 1); generation++; }
static int nvn_dirty_since_span(const void *s, const void *p, size_t n, uint64_t t) {
    uintptr_t a = (uintptr_t)p;
    return generation > t && a < dirty + granularity && dirty < a + n;
}
"""
        code += section("enum { EDGE_PARTIAL =", "static int mip_cpu_clean(")
        code += section("static uint64_t ft_hash(", "static void img_edges_take(")
        code += r"""
static uint64_t counted(uintptr_t lo, uintptr_t hi) {
    hashed += hi - lo;
    uint64_t h = ft_hash(lo, hi);
    if (race) { (*(uint8_t *)lo)++; wrote(lo); }
    return h;
}
#define ft_hash counted
"""
        code += section("static void img_edges_take(", "static inline void block_changed(")
        run_fixture(code + r"""
static void check(uintptr_t pg) {
    granularity = pg;
    static uint8_t pool[5 * 262144];
    uint8_t *p = pool + pg - (uintptr_t)pool % pg + 512;
    vka_img im = {.mem=p, .span=&generation, .stamp=generation, .L={2 * pg}};
    hashed = 0;
    img_edges_take(&im);
    assert(im.edged == EDGE_PARTIAL && hashed == pg);
    wrote((uintptr_t)p - 1);  // neighbour in the first shared block
    hashed = 0;
    assert(img_edges_clean(&im) && hashed == pg && im.stamp == generation);
    hashed = 0;
    wrote((uintptr_t)p + pg);
    assert(!img_edges_clean(&im) && !hashed);
    img_edges_take(&im);
    assert(!im.edged && !hashed);
    im.stamp = generation;
    img_edges_take(&im);
    (*p)++;
    wrote((uintptr_t)p);
    hashed = 0;
    assert(!img_edges_clean(&im) && hashed == pg - 512);
    (*p)--;
    p[2 * pg - 1]++;
    wrote((uintptr_t)p + 2 * pg - 1);
    assert(!img_edges_clean(&im));
    p[2 * pg - 1]--;
    uint64_t before = im.stamp;
    race = 1;  // a write after reading a shared block must not be accepted
    assert(!img_edges_clean(&im) && im.stamp == before);
    im.stamp = generation;
    img_edges_take(&im);
    assert(!im.edged);
    race = 0;
}
int main(void) { check(4096); check(16384); check(65536); check(262144); }
""")

    def test_late_hash_skip_invalidates_baseline(self):
        # late_hash is called only for first uploads of compressed textures.
        code = r"""
#include <assert.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/resource.h>
#include "vka_lowram.h"
#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD RUSAGE_SELF
#endif
typedef struct { int edged, edge_skipped; } vka_img;
static int enabled, saver, cpu, block, pressure, hashes, probes;
static _Atomic uint64_t g_first_edge_ns;
#define img_pressed() pressure
#define VKA_ENV(k,d) (!strcmp(k,"DM_VK_RAM_SAVER") ? saver : enabled)
#define nvn_dirty_block_bytes() block
#define probe_cpu(im) (probes++, cpu)
#define now_ns() 0
#define img_edges_take(im) (hashes++)
"""
        code += section("static _Atomic uint64_t g_late_edge_n,", "static void upload_tracked(")
        run_fixture(code + r"""
int main(void) {
    for (int mode = 0; mode <= 2; mode++) {
        saver = mode;
        for (int i = 0; i < 32; i++) {
            enabled = i & 1; pressure = i & 2; cpu = i & 4; block = i & 8;
            int direct = i & 16;
            hashes = probes = g_edge.skip = 0;
            vka_img im = {1, 0};
            late_hash(&im, direct);
            int eligible = enabled && direct && (pressure || (mode == 2 && block));
            int skip = eligible && cpu;
            assert(probes == eligible && hashes == !skip);
            assert(im.edged == !skip && im.edge_skipped == skip && g_edge.skip == skip);
        }
    }
}
""")

    def test_grid_copies_opt_in(self):
        mem = (DM / "gfx/vk_android/vka_mem.c").read_text()
        code = r"""
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static unsigned reads;
static int fail;
static int plat_mem_read(uintptr_t p, void *dst, size_t bytes) {
    reads++;
    if (fail) return -1;
    memcpy(dst, (const void *)p, bytes);
    return 0;
}
#define fresh_memcpy memcpy
#define mono_ns() 0
#define VLOG(...) ((void)0)
"""
        code += mem[mem.index("enum { GRID_CPU_BYTES"):mem.index("// ---------- Resident keeper")]
        run_fixture(code + r"""
int main(void) {
    static unsigned char src[GRID_CPU_BYTES], dst[GRID_CPU_BYTES];
    unsetenv("DM_MEM_FILEBACK_FRESH");
    unsetenv("DM_VK_GRID_TRACE");
    assert(dm_gfx_guest_memcpy() == (void *)fresh_memcpy);
    setenv("DM_VK_GRID_TRACE", "0", 1);
    assert(dm_gfx_guest_memcpy() == (void *)fresh_memcpy);
    setenv("DM_VK_GRID_TRACE", "2", 1);
    assert(dm_gfx_guest_memcpy() == (void *)grid_cpu_memcpy);
    src[sizeof src-1] = 73;
    grid_cpu_memcpy(dst, src, sizeof src-1);
    assert(!reads && !dst[sizeof dst-1]);
    grid_cpu_memcpy(dst, src, sizeof src);
    assert(reads == 2 && !memcmp(src, dst, sizeof src));
    fail = 1;
    src[0] = 94;
    grid_cpu_memcpy(dst, src, sizeof src);
    assert(reads == 4 && !memcmp(src, dst, sizeof src));
    assert(grid_cpu_sample(src).nz == -1);
    setenv("DM_MEM_FILEBACK_FRESH", "0", 1);
    assert(!dm_gfx_guest_memcpy());
}
""")

    def test_mip_copy_after_shared_block_fault(self):
        source = (DM / "gfx/vk_android/vka_mip_back.inc").read_text()
        code = r"""
#include <assert.h>
#include "vka_texlimit.h"
typedef struct {
    const uint8_t *mem;
    struct { uint64_t size; } L;
    const void *span;
    uint64_t stamp, edge_h[2], gw_seen, mip_pgen;
    int vpool, edged, edge_skipped;
    const void *pool;
    uint64_t pgen, last_frame, wr_frame, gpu_last, block_source, first_fence, gpu_first;
    int track, from_mem, inited, levels, gpu_owned, wt, cpu_dirty, wb_pending, par, nkids;
    int holds, is_video, block_writer, block_wrote;
} vka_img;
static vka_img *g_live[2];
typedef struct { uint64_t lo, hi, seq; } gw_t;
static gw_t g_gw[1];
static int g_ngw, g_nlive, raw_writer, unmapped, race, protections, candidate = 1;
static int g_gml_none, save = 1;
static uint64_t generation = 1, block_size;
static const void *span = &generation;
#define mip_candidate(im) candidate
#define first_read() ((void)0)
#define VLOGQ(...) ((void)0)
#define getpagesize() 4096
#define nvn_dirty_block_bytes() block_size
#define nvn_dirty_span(p,n) span
#define dm_guest_unmapped(a,n) unmapped
#define gml_may_write(...) raw_writer
#define nvn_dirty_now() generation
#define nvn_dirty_since_span(s,p,n,t) (generation > (t))
static void nvn_dirty_protect(const void *p, size_t n) {
    protections++;
    if (race) generation++;
}
"""
        code += section("enum { EDGE_PARTIAL =", "static int mip_cpu_clean(")
        code += section("static uint64_t ft_hash(", "static inline void block_changed(")
        code += "static int eligible(const vka_img *im) {\n"
        code += source[source.index("    uintptr_t a = (uintptr_t)im->mem;"):source.index("    VkBuffer dst;")]
        run_fixture(code + r"""
    return 1;
}
static void shared_block(uint64_t granularity) {
    static uint8_t pool[3 * 262144];
    uint8_t *storage = (uint8_t *)(((uintptr_t)pool + 262143) & ~(uintptr_t)262143) + 0xa000;
    const size_t last = 0x34600 - 1;
    block_size = granularity;
    protections = 0;
    storage[last] = 0xa5;
    vka_img im = {.mem = storage, .L = {last + 1}, .span = span, .stamp = generation, .mip_pgen = 7};
    uint64_t uploaded = im.stamp;
    img_edges_take(&im);
    assert(eligible(&im) && !protections);
    generation++;  // an adjacent fault releases the whole protected run, including interior blocks
    assert(eligible(&im) && protections == 1 && im.stamp == uploaded);
    storage[0x18000]++;  // interior write after the run was released, without a second fault
    assert(!eligible(&im) && !img_edges_clean(&im));
    storage[0x18000]--;
    storage[last] = 0;
    assert(!eligible(&im));
    storage[last] = 0xa5;
    race = 1;
    assert(!eligible(&im) && im.stamp == uploaded);  // late fault while protecting
    race = 0;
    unmapped = 1;
    assert(!eligible(&im));
    unmapped = 0;
    span = NULL;
    assert(!eligible(&im));
    span = im.span;
    int before = protections;
    raw_writer = 1;
    assert(!eligible(&im));
    raw_writer = 0;
    g_gml_none = 1;
    assert(!eligible(&im));
    g_gml_none = 0;
    g_gw[g_ngw++] = (gw_t){(uintptr_t)storage, (uintptr_t)storage + 1, 1};
    assert(!eligible(&im));
    g_ngw = 0;
    vka_img alias = im;
    g_live[g_nlive++] = &alias;
    assert(!eligible(&im) && protections == before);
    g_nlive = 0;
    vka_img cpu = im;
    assert(img_edges_clean(&cpu) && cpu.stamp == generation);
    img_edges_take(&im);  // a write since the upload stamp invalidates the baseline
    assert(!eligible(&im));
}
static void old_reader(size_t tile, size_t offset, size_t bytes, uint64_t last, uint64_t frame,
                       uint64_t read_fence, uint64_t write_fence) {
    static uint8_t pool[0x66000];
    vka_img im = {.mem = pool + tile, .L = {0x34600}, .pool = pool, .pgen = 7, .span = span,
                  .stamp = generation, .wr_frame = frame, .gpu_first = write_fence};
    vka_img reader = {.mem = pool + offset, .L = {bytes}, .pool = pool, .pgen = 7, .span = span,
                      .track = 1, .from_mem = 1, .inited = 1, .levels = 1, .last_frame = last, .first_fence = read_fence};
    g_live[0] = &reader;
    g_nlive = 1;
    assert(!eligible(&im));  // an independent copy still requires an exclusive source
    save = 0;
    assert(eligible(&im));
    g_gw[g_ngw++] = (gw_t){(uintptr_t)im.mem, (uintptr_t)im.mem + 1, 1};
    assert(!eligible(&im));
    g_ngw = 0;
    vka_img other;
    g_live[g_nlive++] = &other;  // a second overlap must still be checked
#define BLOCKED(field, value) do { other = reader; other.field = value; assert(!eligible(&im)); } while (0)
    BLOCKED(last_frame, frame + 1);
    if (last == frame) {
        BLOCKED(first_fence, 0);
        BLOCKED(first_fence, write_fence);
        BLOCKED(first_fence, write_fence + 1);
        im.gpu_first = 0;
        BLOCKED(first_fence, read_fence);
        im.gpu_first = write_fence;
    }
    BLOCKED(gpu_owned, 1);
    BLOCKED(gpu_last, 1);
    BLOCKED(wr_frame, 1);
    BLOCKED(wb_pending, 1);
    BLOCKED(cpu_dirty, 1);
    BLOCKED(wt, 1);
    BLOCKED(track, 0);
    BLOCKED(from_mem, 0);
    BLOCKED(pgen, 8);
    BLOCKED(pool, pool + 1);
    BLOCKED(span, NULL);
    BLOCKED(levels, 2);
    BLOCKED(nkids, 1);
    BLOCKED(block_source, 1);
    BLOCKED(holds, 1);
#undef BLOCKED
    g_nlive = 0;
    save = 1;
}
int main(void) {
    // An older single-level texture contains the new chain or lies inside it.
    old_reader(0x2d000, 0, 0x66000, 1855, 1876, 0, 0);
    old_reader(0, 0xf000, 0x22000, 2076, 2077, 0, 0);
    // The two ranges straddle opposite ends, uploaded in earlier submissions.
    old_reader(0, 0x2a000, 0x22000, 18775, 18775, 112680, 112685);
    old_reader(0xb000, 0, 0x22000, 18923, 18923, 113569, 113579);
    shared_block(65536);
    shared_block(262144);
    static uint8_t storage[0x34600];
    vka_img im = {.mem = storage, .L = {sizeof storage}, .span = span, .stamp = generation, .mip_pgen = 7};
    int before = protections;
    block_size = 0;
    img_edges_take(&im);
    block_size = 65536;
    generation++;
    assert(!eligible(&im) && protections == before);  // a partial hash predates coarse tracking
    candidate = 0;
    im.stamp = generation;
    img_edges_take(&im);
    candidate = 1;
    block_size = 262144;
    generation++;
    assert(!eligible(&im) && protections == before);  // ordinary edges do not cover the interior
}
""")

    def test_failed_static_block_releases_only_acquired_resources(self):
        # The write bitmap shares static blocks with shader constants. A failed
        # growth must leave the old block usable and release the partial one.
        shader = (DM / "gfx/vk_android/vka_shader.c").read_text()
        block = shader[shader.index("// ---------- Static memory:"):
                       shader.index("// ---------- Physical pointers")]
        run_fixture(r"""
#include <assert.h>
#include <pthread.h>
#include <vulkan/vulkan_core.h>
typedef struct { VkBuffer buf; uint8_t *ptr; VkDeviceSize off; } vka_span;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int fail, errors, buffers, allocations;
static uint8_t data[128];
#define VRED(...) (++errors)
#define vka_mem_type(...) (fail == 2 ? UINT32_MAX : 0u)
// Failed calls may overwrite output handles. A handle is owned only on success.
static VkResult create(VkDevice d, const VkBufferCreateInfo *b, const VkAllocationCallbacks *a, VkBuffer *out) {
    *out = (VkBuffer)(uintptr_t)9;
    if (fail == 1) return VK_ERROR_OUT_OF_HOST_MEMORY;
    ++buffers; return VK_SUCCESS;
}
static void req(VkDevice d, VkBuffer b, VkMemoryRequirements *r) { *r = (VkMemoryRequirements){.size = 4u<<20}; }
static VkResult alloc(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a, VkDeviceMemory *out) {
    *out = (VkDeviceMemory)(uintptr_t)10;
    if (fail == 3) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    ++allocations; return VK_SUCCESS;
}
static VkResult attach(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    return fail == 4 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}
static VkResult map(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize n, VkMemoryMapFlags f, void **p) {
    *p = data; return fail == 5 ? VK_ERROR_MEMORY_MAP_FAILED : VK_SUCCESS;
}
static void destroy(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { assert(buffers == 2); --buffers; }
static void release(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) { assert(allocations == 2); --allocations; }
static struct { VkDevice dev; } V;
static struct {
    PFN_vkCreateBuffer vkCreateBuffer;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements;
    PFN_vkAllocateMemory vkAllocateMemory;
    PFN_vkBindBufferMemory vkBindBufferMemory;
    PFN_vkMapMemory vkMapMemory;
    PFN_vkDestroyBuffer vkDestroyBuffer;
    PFN_vkFreeMemory vkFreeMemory;
} vk = {create, req, alloc, attach, map, destroy, release};
""" + block + r"""
int main(void) {
    vka_span span;
    assert(vka_static(16, 16, &span) && span.ptr == data);
    for (fail = 1; fail <= 5; ++fail) {
        assert(!vka_static(4u<<20, 16, &span));
        assert(buffers == 1 && allocations == 1 && errors == fail);
        assert(vka_static(16, 16, &span) && span.ptr == data + fail * 16);
    }
    fail = 0;
    assert(vka_static(4u<<20, 16, &span) && buffers == 2 && allocations == 2);
}
""")

    def test_rejected_published_map_cannot_block_new_storage(self):
        code = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef struct { int bpb; } vka_fmt;
typedef struct {
    const uint8_t *mem;
    vka_fmt f;
    int gpu_owned, refs, base;
    uint64_t wb_fence, mip_pgen, last_fence;
} vka_img;
typedef struct { const uint8_t *mem; int has_layout; } tex_t;
static int dirty, g_park_reused;
static vka_img *live, *second;
#define live_first(mem,k) live
#define live_next(o,mem,k) ((o) == live ? second : NULL)
#define compressed(f) 0
#define img_pool_dead(o) 0
#define same_shape(o,t,f,learn) ((o)->mem == (t)->mem)
#define same_place(o,t) 0
#define same_texels(o,f) 0
#define img_relist(o,v,cb,mine) 0
#define sparse_gpu(t,f) 0
#define vksm_get(...) 0
#define park_cpu_wrote(o,t) dirty
#define vka_fence_last() 20
"""
        code += section("static void reup_dropped(vka_img *im) {", "static int park_drop_locked(")
        code += r"""
static int park_drop_locked(vka_img *o) {
    assert(o == live && !o->refs && o->last_fence >= 21);
    live = second; second = NULL;
    return 1;
}
"""
        code += section("static int gpu_image_over(", "static int nvn2_sampled_content(")
        code += r"""
static int take(const tex_t *t) {
    vka_fmt f = {0};
    vka_img *im = NULL;
"""
        code += section("int lk, block_candidate = 0;", "            im = o; im->refs++")
        run_fixture(code + r"""
            return 1;
        }
    return 0;
}
int main(void) {
    uint8_t buf[2];
    vka_img old = {.mem=buf,.gpu_owned=1,.mip_pgen=1,.wb_fence=17};
    tex_t t = {.mem=buf};
    live = &old;
    assert(take(&t) && live);  // clean parked map
    dirty = 1;
    old.refs = 1;
    assert(take(&t) && live);  // still referenced
    old.refs = 0;
    t.mem++;
    assert(!take(&t) && live);  // unrelated storage
    t.mem = buf;
    old.wb_fence = 0;
    assert(!take(&t) && live);  // no published copy
    old.wb_fence = 17;
    assert(!take(&t));
    assert(!gpu_image_over(t.mem) && g_park_reused == 1);
    vka_img retained = {.mem=buf, .refs=1};
    live = &old;
    old.last_fence = 25;
    second = &retained;
    assert(take(&t) && live == &retained && g_park_reused == 2);
    assert(old.last_fence == 25);
}
""")

    def test_parked_map_honors_new_contents_and_pool_lifetime(self):
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
typedef struct {
    const void *pool, *mem;
    struct { size_t size; } L;
    uint64_t pgen, mip_pgen, wb_fence;
    int edged;
} vka_img;
typedef struct { const void *pool, *mem; } tex_t;
static struct park_ent { vka_img *im; int keep, prot; uint64_t stamp; } g_park[1];
static int g_npark=1, dirty, pinned, busy, checks, unchanged=1;
static uint64_t live=7;
#define nvn_dirty_since(...) dirty
#define nvn_dirty_since_span(...) dirty
#define mip_candidate(im) 1
#define mem_any_mapped(...) 1
#define nvn_pool_try_use() (!busy && (++pinned))
#define nvn_pool_live(...) live
#define nvn_pool_use(on) do {assert(!(on) && pinned==1); pinned--;} while (0)
static int mip_cpu_clean(const vka_img *im) { assert(pinned==1); checks++; return unchanged; }
"""
        code += section("enum { EDGE_PARTIAL =", "static int mip_cpu_clean(")
        code += section("static int park_cpu_wrote(", "static void park_take(")
        run_fixture(code + r"""
int main(void) {
    vka_img im = {.pool=&im,.mem=&im,.pgen=7,.mip_pgen=7,.edged=EDGE_WHOLE};
    tex_t t = {im.pool, im.mem};
    g_park[0] = (struct park_ent){&im,1,1,42};
    assert(!park_cpu_wrote(&im,&t) && !checks);
    dirty=1;
    assert(!park_cpu_wrote(&im,&t) && checks==1 && !pinned);
    unchanged=0;  // includes a game clear to zero
    assert(park_cpu_wrote(&im,&t) && checks==2 && !pinned);
    unchanged=1;
    busy=1;
    assert(park_cpu_wrote(&im,&t) && !pinned);
    busy=0; live++;
    assert(park_cpu_wrote(&im,&t) && !pinned);
    live--; im.edged=0; im.wb_fence=99; g_park[0].prot=0;
    assert(park_cpu_wrote(&im,&t) && !pinned && checks==2);
}
""")

    def test_publish_only_the_committing_draw(self):
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
typedef struct {
    uint64_t gpu_first, gpu_last, wb_fence, last_fence, mip_pgen, gw_seen;
    struct { size_t size; } L;
    int refs, edged, gpu_again, gpu_until, gpu_pfb, sup_again;
    const void *mem;
} vka_img;
static vka_img *g_live[1];
static int g_nlive=1, g_wb_mips, dirty, dead, stores, failures, conditional;
enum { MIP_CONDITIONAL = 2 };
#include <stdatomic.h>
#include <stdlib.h>
static uint64_t current;
static struct { int ub_join, ub_shadows; } V = {1,0};
#define vka_tbuf_wrote(...) ((void)0)
#define vka_rp_fence() current
#define img_pool_dead(im) dead
#define nvn_dirty_since_span(...) dirty
static int mip_store(int cb,vka_img *im,uintptr_t target,void *save) {
    assert(cb && target==(uintptr_t)im->mem && !save);
    stores++;
    return failures ? 0 : conditional ? MIP_CONDITIONAL : 1;
}
"""
        code += section("static void gpu_written(", "void vka_img_drawn(")
        code += section("enum { GW_COPY,", "uint64_t vka_ub_write_epoch(")
        code += section("static void gw_grow(", "\n") + "\n"
        code += section("static void mip_published(", "void vka_tex_writeback(")
        code += "static void commit(int cb, uint64_t fence) {\n"
        code += section("    // CPU copies bypass", "    pthread_mutex_unlock(&g_tmu);")
        run_fixture(code + r"""
}
int main(void) {
    vka_img im = {.mip_pgen=1,.mem=&im,.refs=1,.edged=2,.L={256}};
    g_live[0]=&im;
    current=101; g_wb_mips=1;
    commit(1,101);  // bound but never drawn
    assert(!stores && !g_wb_mips);
    gpu_written(&im);
    current=102; g_wb_mips=1;  // recording fence cleared at commit
    commit(1,101);
    assert(stores==1 && im.wb_fence==101 && im.last_fence==101 && !im.edged);
    gpu_written(&im);
    assert(im.gpu_first==101 && im.gpu_last==102);
    current=103; g_wb_mips=1;
    conditional=1;
    commit(1,102);  // another draw in this frame
    assert(stores==2 && im.wb_fence==102);
    g_wb_mips=1; commit(1,103);
    gpu_written(&im);
    dirty=1; g_wb_mips=1; commit(1,103);
    dirty=0; dead=1; g_wb_mips=1; commit(1,103);
    dead=0; im.refs=0; g_wb_mips=1; commit(1,103);
    assert(stores==2 && im.wb_fence==102);
    im.refs=1; failures=1; g_wb_mips=1; commit(1,103);
    assert(stores==3 && im.wb_fence==102);
    assert(g_ngw==2 && g_gw[1].seq==im.gw_seen && g_gw[1].kind==GW_OPAQUE);
    assert(!g_gw[0].value && g_gw[1].value);
    assert(g_gw[1].lo==(uintptr_t)&im && g_gw[1].hi-g_gw[1].lo==256 && !g_gw[1].fence);
    assert(g_ub_write_epoch==2);
    free(g_gw);
}
""")

    def test_dirty_published_chain_taken_over_before_paint(self):
        draw = (DM / "gfx/vk_android/vka_draw.c").read_text()
        code = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "vka_texlimit.h"
typedef int VkCommandBuffer;
typedef struct { uint64_t size; } layout;
typedef struct { uint64_t serial; uint8_t *mem; const void *pool; layout L; int has_layout; } tex_t;
typedef struct {
    uint8_t *mem;
    const void *pool, *span;
    layout L;
    uint64_t serial, mip_serial, mip_pgen, pgen, stamp, gw_seen, gpu_first, gpu_last, wb_fence, last_fence;
    int refs, edged, gpu_owned, gpu_again, gpu_until, gpu_pfb, sup_again, inited, cpu_dirty, wb_pending;
} vka_img;
static uint8_t storage[0x34600], gpu[sizeof storage], moved[sizeof storage];
static vka_img *g_live[1];
static int g_nlive=1, g_wb_mips, g_gml_none, busy, raw, unmapped, pinned, uploads, barriers, race, stores;
static uint64_t generation, done, current, live;
static struct { int ub_join, ub_shadows; } V;
enum { MIP_CONDITIONAL = 2 };
#define vka_tbuf_wrote(...) ((void)0)
#define vka_rp_fence() current
#define vka_done() done
#define img_pool_dead(im) 0
#define mip_candidate(im) 1
#define nvn_dirty_since_span(s,p,n,stamp) (generation > (stamp))
#define nvn_dirty_span(p,n) storage
#define nvn_pool_live(...) live
#define nvn_pool_try_use() (!busy && ++pinned)
#define nvn_pool_use(on) do { assert(!(on) && pinned==1); pinned--; } while (0)
#define dm_guest_unmapped(...) unmapped
#define gml_may_write(...) raw
#define pthread_mutex_lock(...) ((void)0)
#define pthread_mutex_unlock(...) ((void)0)
#define vka_barrier(cb) (barriers++)
#define vka_img_written(im,kind) (g_wb_mips=1)
static void upload_tracked(vka_img *im, const tex_t *t, int cb, int first) {
    assert(cb && !first && pinned && im->mem==t->mem && im->L.size==sizeof gpu);
    uploads++;
    im->stamp=generation;
    memcpy(gpu,t->mem,sizeof gpu);
    if (race) { t->mem[1]=0xdd; generation++; }
}
static int mip_store(int cb,vka_img *im,uintptr_t target,void *save) {
    assert(cb && target==(uintptr_t)im->mem && !save);
    memcpy(im->mem,gpu,sizeof gpu); stores++;
    return 1;
}
"""
        code += section("static void gpu_written(", "void vka_img_drawn(")
        code += section("enum { GW_COPY,", "uint64_t vka_ub_write_epoch(")
        code += section("static void gw_grow(", "\n") + "\n"
        code += section("void vka_img_written_at(", "// g_tmu held. A new view").split("\n}\n", 1)[1]
        code += section("static void mip_published(", "void vka_tex_writeback(")
        code += "static void commit(int cb, uint64_t fence) {\n"
        code += section("    // CPU copies bypass", "    pthread_mutex_unlock(&g_tmu);")
        code += "}\nstatic void bind(vka_img *im, const tex_t *t, int g_cb) {\n"
        start = draw.index("\n", draw.index("if (nl < layers) layers = nl;", draw.index('rt_peek("colour"')))
        code += draw[start:draw.index("        if (!im->gpu_first", start)]
        run_fixture(code + r"""
}
static void takeover(uint64_t original,uint64_t next,uint64_t published,uint64_t redraw) {
    memset(storage,0,sizeof storage); memset(gpu,0x55,sizeof gpu);
    live=2075; done=published; current=redraw; generation=2;
    vka_img im={.mem=storage,.L={sizeof storage},.pool=storage,.span=storage,.refs=1,.inited=1,
        .serial=original,.mip_pgen=live,.pgen=live,.stamp=1,.gpu_owned=1,.gpu_last=published,.wb_fence=published};
    tex_t t={.serial=next,.pool=storage,.mem=storage,.L=im.L};
    g_live[0]=&im; g_ngw=uploads=barriers=stores=0;
    bind(&im,&t,1);
    gpu[0]=0x7e; gpu_written(&im);
    commit(1,redraw);
    memcpy(moved,storage,sizeof moved);
    assert(moved[0]==0x7e && !moved[1] && !moved[sizeof moved-1]);
    assert(uploads==1 && stores==1 && !pinned && im.wb_fence==redraw);
    // Partial redraw keeps new CPU bytes. Binding alone never publishes.
    done=current++; t.serial++; storage[1]=0xa4; generation++;
    bind(&im,&t,1); commit(1,current);
    assert(uploads==2 && stores==1 && gpu[1]==0xa4);
    bind(&im,&t,1); gpu[0]=0x28; gpu_written(&im); commit(1,current);
    assert(uploads==2 && stores==2 && storage[0]==0x28 && storage[1]==0xa4);
    done=current++;
    storage[0]=0xba; generation++;
    bind(&im,&t,1);  // no refresh on a second bind of the same serial
    assert(uploads==2);
#define SKIP(change) do { vka_img copy=im; tex_t other=t; other.serial++; change; \
    bind(&copy,&other,1); assert(uploads==2 && !pinned && copy.stamp==im.stamp); } while (0)
    generation--;
    SKIP((void)0);
    generation++;
    SKIP(other.mem++);
    SKIP(other.L.size--);
    SKIP(copy.gpu_last++);
    SKIP(copy.wb_fence=0);
    SKIP(copy.mip_pgen++);
    SKIP(other.pool=storage+1);
    SKIP(other.serial=original);
    SKIP(other.has_layout=1);
    SKIP(done--); done++;
    SKIP(live++); live--;
    SKIP(busy=1); busy=0;
    SKIP(unmapped=1); unmapped=0;
    SKIP(raw=1); raw=0;
    SKIP(g_gw[0].seq=im.gw_seen+1); g_ngw=0;
#undef SKIP
    t.serial++; race=1;
    bind(&im,&t,1); race=0;
    bind(&im,&t,1); gpu[1]=0xff; gpu_written(&im); commit(1,current);
    assert(uploads==3 && !pinned && stores==2 && storage[1]==0xdd);
}
int main(void) {
    takeover(546572,559763,97823,99467);
    takeover(661886,689696,111953,115547);
    free(g_gw);
}
""")

    def test_published_storage_refreshes_only_older_views_after_completion(self):
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
typedef struct { uint64_t size; } layout;
typedef struct { int serial, d; layout L; uint8_t *mem; } tex_t;
typedef struct {
    uint8_t *mem;
    layout L;
    int from_mem, gpu_owned, vpool, track, serial, d, loads;
    uint64_t mip_pgen, gw_seen;
} vka_img;
static vka_img *g_live[4];
static int g_nlive=4, g_live_gen=1, keep_sorted, mip_moves;
static struct { int ub_join, ub_shadows; } V;
static uint64_t completed;
typedef struct log_ { struct log_ *next; uint64_t fence; } gml_log;
static gml_log *g_gml_pending;
#define pthread_mutex_lock(...) ((void)0)
#define pthread_mutex_unlock(...) ((void)0)
#define vka_done() completed
#define VKA_ENV(...) keep_sorted
#define img_pool_dead(...) 0
#define VLOGQ(...) ((void)0)
#define rc_on() 0
#define rc_writes(...) ((void)0)
#define vka_tbuf_wrote(...) ((void)0)
#define upload_tracked(im, ...) ((im)->loads++)
#define upload_fill(im, ...) ((im)->loads++)
"""
        code += section("enum { GW_COPY,", "uint64_t vka_ub_write_epoch(")
        code += section("static int img_by_mem(", "\n") + "\n"
        code += section("static void gw_grow(", "\n") + "\n"
        code += section("static void mip_published(", "void vka_tex_writeback(")
        code += section("void vka_tex_gw_commit(", "\n}") + "\n}\n"
        code += "static void retire(void) {\n"
        code += section("    if (g_ngw) {\n        // The images whose content", "    // Tracked images whose pages")
        run_fixture(code + r"""
}
int main(int argc,char **argv) {
    keep_sorted = atoi(argv[1]);
    uint8_t mem[128];
    vka_img producer={.mem=mem,.L={64},.from_mem=1,.gpu_owned=1,.mip_pgen=8};
    vka_img older={.mem=mem+32,.L={16},.from_mem=1,.track=1};
    vka_img current=older, neighbor=older;
    neighbor.mem=mem+64;
    g_live[0]=&producer;
    mip_published(&producer);
    vka_tex_gw_commit(11);
    current.gw_seen=producer.gw_seen;
    g_live[1]=&older; g_live[2]=&current; g_live[3]=&neighbor;
    completed=10; retire();
    assert(g_ngw==1 && !older.loads && producer.mip_pgen==8);
    completed=11; retire(); retire();
    assert(!g_ngw && older.loads==1 && !current.loads && !neighbor.loads);
    assert(producer.mip_pgen==8 && !producer.loads);
    // A second real writer to the same memory supersedes the producer.
    vka_img other=producer;
    mip_published(&other);
    vka_tex_gw_commit(12);
    retire();
    assert(g_ngw==1 && producer.mip_pgen==8);
    completed=12; retire();
    assert(!g_ngw && !producer.mip_pgen && !producer.loads && older.loads==2);
    assert(current.loads==1 && !neighbor.loads);
    free(g_gw);
}
""", args=(("0",), ("1",)))

    def test_mip_copy_requires_matching_storage_and_no_newer_writes(self):
        source = (DM / "gfx/vk_android/vka_mip_back.inc").read_text()
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <pthread.h>
#include "vka_texlimit.h"
#include <vulkan/vulkan_core.h>
typedef struct {
    const uint8_t *mem;
    struct { uint64_t size; } L;
    uint64_t mip_pgen, gw_seen;
    int from_mem, gpu_owned, vpool;
} vka_img;
typedef struct { uint64_t lo, hi, seq; } gw_t;
typedef struct { int unused; } mip_snapshot;
static vka_img image = {(void *)0x40000, {0x34600}, 7, 2, 1, 1};
static unsigned copies;
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
#define nvn_pool_use(v) ((void)0)
#define img_pool_dead(i) 0
#define live_first(a,k) (&image) // a linear scan can return an unrelated image
#define live_next(i,a,k) NULL
#define mip_store(cb,im,dst,save) (++copies)
#define gw_add(...) ((void)0)
"""
        code += source[source.index("void vka_tex_gw_copy("):source.index("// The upload batch")]
        code += section("#define GW_TAKES(im)", "\n") + "\n"
        code += """
static void retire(gw_t *w) {
    vka_img *im = &image;
    if (!GW_TAKES(im) || (uintptr_t)im->mem >= w->hi) return;
    do {
        uint64_t a = (uintptr_t)im->mem;
""" + section("if (w->lo >= a + im->L.size || im->gw_seen", "if (keep && !GW_TAKES") + """
    } while (0);
}
int main(void) {
    VkCommandBuffer cb = (VkCommandBuffer)1;
    vka_tex_gw_copy(cb, 0x100000, 0x200000, 0x34600);
    vka_tex_gw_copy(cb, 0x40000, 0x200000, 0x34400);
    vka_tex_gw_copy(cb, 0x40000, 0x41000, 0x34600);
    assert(!copies);
    retire(&(gw_t){0x40000,0x40001,2});
    retire(&(gw_t){0x74600,0x74610,3});
    vka_tex_gw_copy(cb, 0x40000, 0x200000, 0x34600);
    assert(copies == 1);
    retire(&(gw_t){0x745ff,0x74610,4});
    vka_tex_gw_copy(cb, 0x40000, 0x200000, 0x34600);
    assert(copies == 1 && image.gpu_owned && !image.mip_pgen);
}
"""
        run_fixture(code)

    def test_mip_snapshot_only_supplies_the_current_copy(self):
        source = (DM / "gfx/vk_android/vka_mip_back.inc").read_text()
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>
typedef struct {
    uintptr_t mem;
    struct { uint64_t size; } L;
    struct { unsigned format; } d;
    unsigned w, h, levels, usage;
    VkImage img;
    uint64_t gw_seen;
} vka_img;
enum { GW_COPY, GW_OPAQUE };
typedef struct { uint64_t lo, hi, src, seq, fence; uint32_t kind, value; uint8_t *data; } gw_t;
static gw_t g_gw[2];
static int g_ngw, copies, g_gml_none;
#define vka_rp_fence() 45
#define vka_rp_cb() ((VkCommandBuffer)1)
#define vka_rp_is_open() 0
#define mip_candidate(im) 1
#define vka_barrier(cb) ((void)0)
#define gml_may_write(...) 0
static void copy(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout layout, uint32_t n, const VkBufferImageCopy *r) {
    assert(n == 9 && r[8].bufferOffset == 2048);
    copies++;
}
static struct { PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage; } vk = {copy};
"""
        code += source[source.index("typedef struct {\n    VkBuffer buf;"):source.index("static int mip_store(")]
        code += source[source.index("static const gw_t *mip_find("):]
        code += r"""
int main(void) {
    vka_img im = {8192, {0x34600}, {13}, 260, 260, 9, VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    mip_snapshot snap = {0, 45, 260, 260, 9, 13};
    snap.regions[8].bufferOffset = 2048;
    g_gw[0] = (gw_t){8192, 8192+0x34600, 4096, 8, 0, GW_COPY, 0, (uint8_t *)&snap};
    g_ngw = 1;
    assert(!mip_restore(&im, (VkCommandBuffer)2)); // independent upload batch
    snap.fence--;
    assert(!mip_restore(&im, vka_rp_cb()));
    snap.fence++;
    g_gw[0].fence = 45;
    assert(!mip_restore(&im, vka_rp_cb()));
    g_gw[0].fence = 0;
    g_gw[0].hi--;
    assert(!mip_restore(&im, vka_rp_cb()));
    g_gw[0].hi++;
    im.d.format++;
    assert(!mip_restore(&im, vka_rp_cb()));
    im.d.format--;
    g_gw[1] = (gw_t){8191, 8193, 0, 9, 0, GW_OPAQUE};
    g_ngw++;
    assert(!mip_restore(&im, vka_rp_cb()) && !copies && !im.gw_seen);
    g_gw[1].hi = 8192;
    g_gml_none = 1;
    assert(!mip_restore(&im, vka_rp_cb()) && !copies && !im.gw_seen);
    g_gml_none = 0;
    assert(mip_restore(&im, vka_rp_cb()) && copies == 1 && im.gw_seen == 8);
}
"""
        run_fixture(code)

    def test_atlas_feedback(self):
        code = r"""
#include <assert.h>
#include "vka_poolslot.h"
#include <stdatomic.h>
static _Atomic uint32_t versions[4], *g_tver = versions;
enum { PFB_RING = 2 };
static vkps g_sv[1];
static struct { unsigned n; } g_pfb_r[PFB_RING];
static uint64_t now_ns(void) { return 20; }
"""
        code += section("enum { AO_POOL,", "static void atlas_start(")
        code += section("// DM_VK_ATLAS_OBSERVE.", "static void atlas_event(")
        code += section("static uint32_t atlas_ver(", "static void atlas_at(")
        run_fixture(code + r"""
int main(void) {
    atlas_image a[] = {{.serial=11}, {.serial=22}};
    g_ao.im = a; g_ao.n = 2; g_ao.start = 10; g_ao.end = 40;
    uint32_t bits = 1u << 3;
    g_pfb_r[0].n = g_pfb_r[1].n = sizeof bits;
    atlas_watch(3);
    vkps_put(g_sv, 3, &a[0], 11, NULL);
    atlas_feedback(0, &bits);  // pre-load copy
    assert(!a[0].first);
    atlas_capture(1);
    g_tver[3]++;
    vkps_put(g_sv, 3, &a[1], 22, NULL);  // ID reused before readback
    atlas_feedback(1, &bits);
    assert(a[0].count[AO_POOL] == 1 && a[0].read == 20 && a[0].first == 20);
    assert(!a[1].read && !a[1].first && g_ao.changed == 1);
    atlas_note(a + 1, AO_DIRECT, 40);
    assert(!a[1].first);
    vkps_free(g_sv);
    free(g_ao.slot);
}
""")

    def test_load_drain(self):
        code = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vka_texlimit.h"
#define MB (1ull << 20)
#define VK_MAX_MEMORY_TYPES 32
typedef int VkCommandBuffer;
typedef struct { void *blk; int z; } mem;
typedef struct { mem m; int gpu_owned, nkids, refs, smap_n, is_video, holds;
                 uint64_t pfb_frame, last_frame, last_fence, bytes; } vka_img;
typedef struct { uint32_t runs, type; uint64_t used, room; int spare; } vka_imem_blkinfo;
static vktl_load g_img_load;
static _Atomic uint64_t g_stage_until;
static uint64_t g_load_end_ns, now = 1, fence = 9, done = 7, g_img_bytes, g_img_evict_b, g_img_evict_n;
static int g_slots_incomplete, g_nlive = 2, moves, fit, switch_on = 1;
static _Atomic int g_tgen;
static vka_img *g_live[10];
static int attempts;
static struct { int cap, drain_freed; } g_img_saver;
static int strong;
#define VKA_ENV(k, d) (!strcmp(k, "DM_VK_RAM_SAVER") ? strong : strcmp(k, "DM_VK_IMG_LOAD_DRAIN") ? (d) : switch_on)
#define now_ns() now
#define vka_rp_prep_fence() fence
#define vka_done() done
static uint64_t vka_imem_returns(uint64_t *p, uint64_t *i) { if (p) *p = 0; if (i) *i = 0; return 0; }
static uint64_t slack_bytes = 16*MB, used = 5*MB;
#define vka_imem_slack() slack_bytes
#define vka_imem_blk_info(m, b) (*(b) = (vka_imem_blkinfo){2, 0, used, 8*MB-used})
#define vka_imem_avoid(...) abort()
#define img_keep_frames_env() 300
#define dm_movie_playing() 0
#define img_movable(im) (!(im)->holds)
#define img_unmovable(im) 0
#define MV_NWHY 1
static const char *g_mv_why[] = {"held"};
#define load_reserve(e, n, dst, budget, stats, idle) (++attempts, assert((n) == 2), (dst)[0] = (e)[0].im, (dst)[1] = (e)[1].im, fit)
#define img_move(im, cb, dst) (assert((im) == (dst)), ++moves)
#define img_evict_(...) abort()
#define redirty_id(...) abort()
#define redirty_ids(...) abort()
#define prune_ids_gather(...) 0
#define vka_barrier(cb) assert(moves % 2 == 0)
#define VLOGQ(...) ((void)0)
"""
        code += section("typedef struct { vka_img *im; uint64_t last;", "} prune_ent;") + "} prune_ent;\n"
        code += section("typedef struct { uint32_t k, id; } rd_pair;", "static int rdp_cmp")
        code += section("typedef struct { const void *blk; vka_img *im;", "// Whether an image may")
        code += section("static void stage_update(", "static vktl_load g_img_load;")
        code += section("static int load_drain_tick(", "static void vka_tex_prune_locked(void) {")
        code += r"""
int main(void) {
    // One cold CPU and one GPU image, in a more than half full block below the normal cap.
    vka_img a = {.m.blk=&a, .bytes=2*MB, .last_frame=1}, b = {.m.blk=&a, .bytes=3*MB, .gpu_owned=1};
    g_live[0] = &a; g_live[1] = &b;
    strong = 2;
    vktl_load next = {.frame = 400, .made = 8*MB};
    stage_update(&next, 23*MB, now); assert(!vka_load_staging());
    stage_update(&next, 24*MB, now); assert(vka_load_staging() && !next.on);
    next.frame = 0; stage_update(&next, 24*MB, now);
    now += 2000000000; assert(vka_load_staging());
    next.frame = 480; stage_update(&next, 40*MB, now);
    now += 2000000000; assert(vka_load_staging());
    strong = 0; assert(!vka_load_staging());
    g_img_load.on = 1;
    switch_on = 0; img_drain_blocks(500, 1); assert(!g_load_drain.start);
    switch_on = 1; fit = 1; img_drain_blocks(501, 1); assert(g_load_drain.start && !moves);
    fence = 8; img_drain_blocks(502, 1); assert(!moves);  // 9 already started
    done = 9; fence = 10; fit = 0; img_drain_blocks(503, 1); assert(!moves);
    fit = 1; img_drain_blocks(506, 1); assert(moves == 2 && g_tgen == 1);
    g_img_load.on = 0; g_load_end_ns = now; stage_update(&g_img_load, 0, now); now += 2000000000;
    img_drain_blocks(507, 1); assert(g_load_drain.start && moves == 2 && g_stage_until > now);
    img_drain_blocks(509, 1); assert(moves == 4 && g_load_drain.copied == 10*MB);
    now += 1000000000; stage_update(&g_img_load, 0, now); img_drain_blocks(512, 1); assert(!g_load_drain.start && moves == 4 && !g_stage_until);
    strong = 2; slack_bytes = 96*MB;
    img_drain_blocks(600, 1); assert(moves == 4);   // oversized source
    used = MB; g_live[0]->bytes = g_live[1]->bytes = MB/2;
    g_img_load.frame = 605; img_drain_blocks(660, 1); assert(moves == 4);   // pending load
    g_img_load.frame = 0; g_slots_incomplete = 1;
    img_drain_blocks(720, 1); assert(moves == 4);
    g_slots_incomplete = 0; img_drain_blocks(780, 1); assert(moves == 6 && !g_load_drain.copied);
    img_drain_blocks(781, 1); assert(moves == 6);
    // Even two blocks that would fit together in the copy budget take two passes.
    used = MB / 2; a.bytes = b.bytes = MB / 4;
    vka_img c = a, d = b; c.m.blk = d.m.blk = &c;
    g_live[2] = &c; g_live[3] = &d; g_nlive = 4;
    img_drain_blocks(840, 1); assert(moves == 8);
    vka_img extra[6];
    for (int i = 0; i < 6; i++) {
        extra[i] = a; extra[i].m.blk = &extra[i & ~1]; g_live[i + 4] = &extra[i];
    }
    g_nlive = 10; attempts = fit = 0;
    img_drain_blocks(900, 1); assert(moves == 8 && attempts == 4);
}
"""
        run_fixture(code)

    def test_load_block_fit(self):
        vk = DM / "gfx/vk_android"
        mem = (vk / "vka_imgmem.c").read_text()
        def part(first, end):
            start = mem.index(first)
            return mem[start:mem.index(end, start)]
        code = r"""
#include <assert.h>
#include <pthread.h>
#include <vulkan/vulkan_core.h>
#include "vka_extents.h"
#include "vka_imgspare.h"
#include "vka_zshare.h"
static int saver = 2;
#define VKA_ENV(k,d) (!strcmp(k, "DM_VK_RAM_SAVER") ? saver : (d))
#define VRED_ONCE(...) abort()
#define dedicated_free(m) abort()
static vkz_tab Z;
static struct { VkDevice dev; VkPhysicalDeviceProperties props; } V;
static void release(VkDevice dev, VkDeviceMemory dm, void *a) {}
static struct { typeof(&release) vkFreeMemory; } vk = {release};
"""
        code += next(line for line in (vk / "vka.h").read_text().splitlines() if "} vka_imem;" in line) + "\n"
        code += next(line for line in (vk / "vka.h").read_text().splitlines() if "VKA_PACK_IDLE" in line) + "\n"
        code += part("#define UNIT", "// Allocations made")
        code += part("static int take(", "// Recheck the driver")
        code += part("static void block_release(", "// For the stats line:")
        code += r"""
static iblock *block(void) {
    iblock *b = calloc(1, sizeof *b);
    b->dm = (VkDeviceMemory)b; b->next = g_blocks[0]; g_blocks[0] = b; S.blocks++;
    assert(vke_init(&b->free, 16)); return b;
}
static vka_imem run(iblock *b, int n, int align) {
    VkMemoryRequirements mr = {.size = n * UNIT}; vka_imem m = {0};
    assert(take(b, 0, n, align, &mr, &m)); return m;
}
int main(void) {
    V.props.limits.maxMemoryAllocationCount = UINT32_MAX;
    assert(BLOCK == 4ull << 20);
    saver = 0;
    assert(BLOCK == 4ull << 20);   // a live change must leave the existing unit counts alone
    iblock edge = {0};
    assert(vke_init(&edge.free, BLOCK / UNIT));
    vka_imem body = run(&edge, BLOCK / UNIT - 16, 16);
    vka_imem tail = run(&edge, 16, 16), over;
    assert(tail.off + tail.size == BLOCK && tail.off % 4096 == 0);
    assert(!take(&edge, 0, 1, 1, &(VkMemoryRequirements){.size = UNIT}, &over));
    assert(!give_run(&body) && !give_run(&tail) && vke_empty(&edge.free) && !S.runs);
    vke_fini(&edge.free);
    iblock *a = block(), *b = block();
    vka_imem x = run(a, 4, 1), y = run(a, 2, 4), dst[2] = {0};
    vka_imem p = run(b, 6, 1), q = run(b, 1, 1), r = run(b, 2, 1);
    const vka_imem *src[] = {&x, &y};
    // Seven free units, six needed, but alignment pushes the second past the end.
    assert(!vka_imem_plan(src, dst, 2));
    assert(!a->draining && b->free.used == 9 && S.runs == 5 && S.req_bytes == 15 * UNIT);
    assert(vka_imem_plan(src, dst, 2) == -1);
    vka_imem_free(&r);
    assert(vka_imem_plan(src, dst, 2) == 1 && dst[1].off == 12 * UNIT);
    vka_imem_finish(&x, dst, 2, 0);  // e.g. failed view creation
    assert(!a->draining && b->free.used == 7 && vka_imem_plan(src, dst, 2) == -1);
    vka_imem_free(&q);
    assert(vka_imem_plan(src, dst, 2) == 1);
    vka_imem_finish(&x, dst, 2, 1);
    vka_imem_free(&x); assert(avoided(a));
    vka_imem_free(&y); assert(!avoided(a) && S.blocks == 2);
    VkMemoryRequirements mr = {.size = 5 * UNIT};
    assert(place(NULL, 0, 0, 5, 1, &mr, &x) && x.blk == a);
    vka_imem_free(&x); vka_imem_free(&p); vka_imem_free(&dst[0]); vka_imem_free(&dst[1]);
    assert(S.blocks == 1 && S.freed == 1 && !S.runs);
    assert(S.returned == 4ull << 20);
    block_release(a);
}
"""
        run_fixture(code)

    def test_upload_batch_claims(self):
        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/resource.h>
#include <unistd.h>
typedef int nvn_texdesc;
#define VKA_ENV(name, def) (def)
#define vka_fp_host(name) ((void)0)
#define pthread_setname_np(...) ((void)0)
#define now_ns() 0
#define touch_active() 0
#define getrusage(...) (-1)
static _Atomic uint64_t g_ra_helper_maj, g_ra_helper_min;
static _Atomic int visits[8];
#define nvn_deswizzle_rows(d, lv, ly, src, dst, pitch, y0, y1) (atomic_fetch_add(&visits[y0], 1), 0)
"""
        code += section("typedef struct { const nvn_texdesc *d; const uint8_t *src;", "static int upload_mt(")
        code += r"""
int main(void) {
    alarm(10);  // A missed completion wakeup must fail the test.
    up_part parts[8] = {0};
    for (unsigned i = 0; i < 8; i++) parts[i].y0 = i;
    for (int batch = 0; batch < 4000; batch++) {
        unsigned n = batch & 1 ? 2 : 8;
        int fail;
        assert(up_parallel(&parts[8 - n], n, &fail) && !fail);
        for (unsigned i = 0; i < 8; i++) assert(atomic_exchange(&visits[i], 0) == (i >= 8 - n));
    }
}
"""
        run_fixture(code)

    def test_strong_parked_map(self):
        code = r"""
#include <assert.h>
#include "vka_texlimit.h"
typedef struct { uint64_t size; } layout;
typedef struct { uint64_t *mem; layout L; } vka_img;
static struct park_ent { vka_img *im; uint64_t frame, stamp, sample; int keep, prot, sampled; } g_park[1];
static int g_npark = 1, dirty, tracked = 1, unmapped;
#define nvn_dirty_since(mem, size, stamp) (dirty)
#define nvn_dirty_span(mem, size) (tracked)
#define dm_guest_read_mapped(dst, addr, size) (*(dst) = *(uint64_t *)(addr), unmapped)
"""
        code += section("static int park_once_stale(", "static void park_expire(")
        code += r"""
int main(void) {
    uint64_t slot = 0;
    vka_img im = {&slot, {8}};
    g_park[0] = (struct park_ent){&im, 5, 7, 1, 2, 1, 1};
    dirty = 1;
    assert(!park_once_stale(&im, 100, 30));  // neighbouring write, zero slot
    slot = 1;
    assert(!park_once_stale(&im, 100, 30));  // unchanged pre-existing data on a dirty page
    slot = 2;
    tracked = 0;
    assert(!park_once_stale(&im, 100, 30));
    tracked = 1; unmapped = 1;
    assert(!park_once_stale(&im, 100, 30));
    unmapped = 0;
    assert(park_once_stale(&im, 100, 30));
    assert(!park_once_stale(&im, 100, 120));  // live increase to the ordinary window
    dirty = 0;
    assert(!park_once_stale(&im, 100, 30));  // old bytes
    dirty = 1;
    g_park[0].keep = 1;
    assert(!park_once_stale(&im, 100, 30));  // read after drawing
    g_park[0].keep = 0;
    assert(!park_once_stale(&im, 100, 30));
}
"""
        run_fixture(code)

    def test_bound_alias_does_not_overwrite_or_redraw(self):
        code = r"""
#include <assert.h>
#include "vka_texlimit.h"
typedef struct {
    struct { uint64_t size; } L;
    struct { int width, height; } d;
    struct { int vk; } f;
    unsigned levels, layers, depth;
    char *mem;
    uint64_t gpu_first, gpu_last, gpu_until, last_frame, wr_frame, wr_prev, wr_run;
    int gpu_again, gpu_pfb, sup_again, gpu_owned;
} vka_img;
enum { VKA_SUP_BIND = 1, VKA_SUP_CLEAR, VK_FORMAT_R32_SFLOAT };
static int frame = 50;
#define vka_rp_fence() (100 + frame)
#define vka_frame() frame
#define block_changed(im) ((void)0)
"""
        code += section("static void gpu_written(", "void vka_img_drawn(")
        code += "static void mark(vka_img *im, int kind) {\n"
        code += section("    block_changed(im);   // a direct GPU write", "    if (kind && vka_sup_diag())")
        code += "}\n"
        code += section("static int overwrite_writer(", "static void img_overwritten_out(")
        run_fixture(code + r"""
static int displaced(vka_img *im, vka_img **w, int nw, uint64_t cur) {
    assert(cur > im->last_frame);
    return overwrite_writer(im, w, nw, 1) < nw;
}
static int overwritten(vka_img *im, vka_img *alias) {
    return displaced(im, &alias, 1, frame);
}
int main(void) {
    char data[512];
    vka_img old = {.mem=data+64, .L={128}, .last_frame=40, .wr_frame=39};
    vka_img next = {.mem=data, .L={512}, .sup_again=1, .wr_frame=35, .gpu_first=135};
    mark(&next, VKA_SUP_BIND);
    assert(!overwritten(&old, &next));
    assert(next.gpu_owned && next.sup_again);
    gpu_written(&next);
    mark(&next, VKA_SUP_BIND);
    assert(!next.sup_again && overwritten(&old, &next));
    old.last_frame = frame++;
    next.sup_again = 1;
    mark(&next, VKA_SUP_CLEAR);
    assert(!next.sup_again && overwritten(&old, &next));

    // A lower depth level is read again after draws to overlapping targets.
    old = (vka_img){.mem=data+64, .L={128}, .d={240,135}, .f={VK_FORMAT_R32_SFLOAT},
                    .levels=1, .layers=1, .last_frame=3049, .wr_frame=3049};
    vka_img large = {.mem=data+32, .L={384}, .d={480,270}, .f={VK_FORMAT_R32_SFLOAT},
                     .levels=1, .layers=1, .wr_frame=3059, .gpu_first=1};
    next.wr_frame = 3050;
    vka_img *aliases[] = {&next, &large};
    assert(!displaced(&old, aliases, 2, 3060));
    assert(!displaced(&old, aliases+1, 1, 3060));
    next.mem = data+48;
    next.L.size = 320;
    vka_img *reverse[] = {&large, &next};
    assert(!displaced(&old, reverse, 2, 3060));
    next.mem = data;
    next.L.size = sizeof data;
    // A later scene reused this level 2,124 frames after the shortcut removed it.
    old.last_frame = old.wr_frame = 16992;
    next.wr_frame = 17111;
    assert(!displaced(&old, aliases, 1, 17112));
    assert(!displaced(&old, aliases, 1, 19236));
    old.last_frame = old.wr_frame = 3049;
    next.wr_frame = 3050;
    // The same targets survived intervening draws from unrelated colour and shadow maps.
    assert(!displaced(&old, aliases, 1, 3063));
    large.gpu_last = 1;
    frame = 3060;
    mark(&large, VKA_SUP_BIND);
    assert(!large.gpu_first && !displaced(&old, aliases, 2, 3060));
    old.d.width = 480; old.d.height = 270;
    assert(!displaced(&old, aliases, 1, 3063));
    old.f.vk = 0;
    assert(displaced(&old, aliases, 1, 3063));
    old.f.vk = VK_FORMAT_R32_SFLOAT;
    old.layers = 2;
    assert(displaced(&old, aliases, 1, 3063));
    old.layers = 1;
    old.L.size = VKTL_MIB + 1;
    next.L.size = 2 * old.L.size;
    assert(displaced(&old, aliases, 1, 3063));
    old.L.size = VKTL_MIB;
    assert(!displaced(&old, aliases, 1, 3063));

    // Frame 5830. The depth level was needed again at 5832. Draws and a clear
    // covered all but 512 bytes of the range, each touching only part of it.
    static char pool[0x6e0000];
    old = (vka_img){.mem=pool+0x31f600, .L={0x258000}, .d={960,540}, .f={VK_FORMAT_R32_SFLOAT},
                    .levels=1, .layers=1, .last_frame=5819, .wr_frame=5818};
    vka_img a = {.mem=pool+0x17ba00, .L={0x258000}, .wr_frame=5830, .gpu_first=1};
    vka_img b = {.mem=pool+0x22fe00, .L={0x258000}, .wr_frame=5830, .gpu_first=1};
    vka_img c = {.mem=pool+0x488000, .L={0x258000}, .wr_frame=5830, .gpu_first=1};
    vka_img *partials[] = {&a, &b, &c};
    assert(!displaced(&old, partials, 3, 5830));
    old.last_frame = old.wr_frame;
    assert(displaced(&old, partials, 3, 5830));
    old.last_frame = 5819;
    a.L.size = 0x577600 - 0x17ba00;
    assert(displaced(&old, partials, 3, 5830));
}
""")

    def test_gpu_prune_regret(self):
        code = r"""
#include <assert.h>
#include <stdatomic.h>
#include "vka_texlimit.h"
typedef struct vka_img {
    struct vka_img *par;
    const void *mem;
    struct { unsigned width, height, format; } d;
    uint64_t first_fence, wr_frame, gpu_first, gpu_last, gpu_until;
    unsigned gpu_again, gpu_pfb, sup_again;
    _Atomic uint8_t gpu_history;
} vka_img;
#define VRED(...) ((void)0)
#define vka_frame() 42
#define vka_rp_fence() 100
PRODUCTION
int main(void) {
    vka_img im = {.mem=&im, .d={8, 8, 10}, .first_fence=95};
    uint64_t key = vktl_gone_key(im.mem, 8, 8, 10);
    gpu_gone(&im, 10, GPU_LOAD);
    im.gpu_again = gpu_take(key, 40, 1);
    assert(im.gpu_again == GPU_LOAD && !gpu_take(key, 40, 1));
    im.wr_frame = 42;  // bound only
    vka_img_read(&im);
    vka_img_read(&im);
    assert(g_gpu_regret == 1 && im.gpu_history && !im.gpu_again);
    gpu_gone(&im, 41, GPU_GATE);
    im.gpu_again = gpu_take(key, 42, 1);
    assert(im.gpu_again == GPU_GATE);
    vka_img_drawn(&im);
    vka_img_read(&im);
    gpu_read(&im, 39, 94);  // before this incarnation
    gpu_read(&im, 42, 100);
    assert(!im.gpu_again && g_gpu_regret == 1 && im.gpu_history);
    gpu_read(&im, 41, 98);  // feedback delayed past the redraw
    gpu_read(&im, 41, 98);
    assert(g_gpu_regret == 2 && g_gpu_evicted[GPU_GATE] == 1 && g_gpu_evicted[GPU_LOAD] == 1);
    gpu_gone(&im, 44, GPU_GATE);
    assert(!gpu_take(key, 45, 0) && !gpu_take(key, 46, 1));
}
"""
        run_fixture(code.replace("PRODUCTION", section("enum { GPU_LOAD =", "static uint64_t g_sup_keep")))

    def test_sampler_startup_policy(self):
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "nvn_obj.h"
static int switch_value, created;
#define VKA_ENV(name, def) switch_value
#define VRED_ONCE(...) ((void)0)
static struct { VkDevice dev; VkPhysicalDeviceProperties props; int minmax; } V;
static VkResult create(VkDevice d, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *s) {
    *s = (VkSampler)(uintptr_t)++created; return VK_SUCCESS;
}
static void destroy(VkDevice d, VkSampler s, const VkAllocationCallbacks *a) {}
static struct {
    PFN_vkCreateSampler vkCreateSampler;
    PFN_vkDestroySampler vkDestroySampler;
    PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets;
} vk = {create, destroy, NULL};
static samp_par g_sreg[2];
static int *g_sdirty, g_nsd, g_sdcap;
static uint8_t *g_sdflag;
static uint32_t g_nsamp_slots;
"""
        code += section("typedef struct { samp_par p; VkSampler", "static VkSampler *g_sres")
        code += section("static VkSamplerAddressMode wrap(", "static VkComponentSwizzle")
        code += section("static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id) {",
                        "static void treg(")
        code += r"""
static int g_nsreg = 2;
static VkDescriptorSet g_set;
static VkSampler prepare(void) {
    enum { BATCH = 64 };
    VkWriteDescriptorSet w[BATCH]; VkDescriptorImageInfo ii[BATCH]; int nw = 0;
"""
        code += section("    for (int k = 0; k < g_nsd; k++)", "    if (nw) vk.vkUpdateDescriptorSets")
        code += r"""
    assert(nw <= 1 && (!nw || w[0].dstArrayElement == 1));
    return nw ? ii[0].sampler : VK_NULL_HANDLE;
}
"""
        code += section("void vka_bindless_init(void) {", "    if (!V.uab)") + "}\n"
        code += r"""
int main(int argc, char **argv) {
    switch_value = argc == 2;
    vka_bindless_init();
    switch_value = !switch_value;
    samp_par p = {0};
    V.props.limits.maxSamplerAllocationCount = 35;
    assert(!sampler_of(&p, 0));   // unresolved pair before bindless initialization
    g_nsamp_slots = 2;
    assert(sampler_of(&p, 0));
    g_sreg[1].lod_bias = 1;
    dirty(&g_sdirty, &g_nsd, &g_sdcap, &g_sdflag, 4096 * 4, 1);
    assert(prepare() == (VkSampler)(uintptr_t)2);
    g_sreg[1].lod_bias = 2;
    dirty(&g_sdirty, &g_nsd, &g_sdcap, &g_sdflag, 4096 * 4, 1);
    if (argc == 2) {
        assert(prepare() == (VkSampler)(uintptr_t)3);
        assert(sampler_of(&g_sreg[1], 0) == (VkSampler)(uintptr_t)3 && g_nsamp_legacy == 2);
        p.lod_bias = 3;
        assert(!sampler_of(&p, 1) && created == 3);
    } else {
        assert(!prepare() && created == 2);
    }
    assert(!prepare());
    free(g_samp); free(g_sdirty); free(g_sdflag);
}
"""
        run_fixture(code, args=((), ("expanded",)))

    def test_separate_sampler_formats(self):
        draw = (DM / "gfx/vk_android/vka_draw.c").read_text()
        start = draw.index("VkSampler vka_samp_view_rec(")
        stage = draw[start:draw.index("// Specialize the loop", start)]
        stage = stage[:stage.index("        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:")] + stage[stage.index("        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:"):]
        stage = stage[:stage.index("        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:")] + stage[stage.index('        default: VRED_ONCE("descriptor type'):]
        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "nvn_obj.h"
#include "vka_shlib.h"
#include "vka_bind.h"
static struct grid_tag { uint64_t key; int tid; unsigned binding; int stage; } vka_grid_tag;
typedef struct { uint64_t key; const vka_shlib *lib; const dmsh_vk_entry *e; } vka_shader;
typedef int vka_dstate, c0_at;
static struct { int null_desc, minmax, descriptor_join, replay_hot; } V;
static struct { int n; uint64_t ad[512]; uint8_t dim[512]; VkWriteDescriptorSet w[512];
                VkDescriptorBufferInfo bi[512]; VkDescriptorImageInfo ii[512]; } g_w;
static int g_prof, g_ps[6], g_skip_dev[1];
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t *g_sver;
int vka_direct_pools = 1;
static int modules_read;
static const uint32_t module[] = {
    0x07230203, 0x10000, 0, 45, 0,
    4u<<16|71, 1, 33, 0,   4u<<16|71, 2, 33, 12,  // image array and scalar
    4u<<16|71, 3, 33, 13,  4u<<16|71, 4, 33, 14,  // sampler array and scalar
    4u<<16|71, 5, 33, 0,   4u<<16|71, 5, 34, 1,   // same binding number in the pool set
    4u<<16|71, 6, 33, 15,  4u<<16|71, 7, 33, 16,
    4u<<16|43, 20, 8, 1,
    5u<<16|65, 20, 22, 1, 30,  5u<<16|65, 20, 23, 3, 30,
    4u<<16|61, 20, 24, 22, 4u<<16|61, 20, 25, 23, 5u<<16|86, 20, 26, 24, 25,
    4u<<16|61, 20, 27, 2,  4u<<16|61, 20, 28, 4,  5u<<16|86, 20, 29, 27, 28,
    5u<<16|86, 20, 31, 24, 28,  // the scalar sampler can also sample any image array element
    5u<<16|65, 20, 32, 5, 30,   4u<<16|61, 20, 33, 32, 4u<<16|61, 20, 34, 6, 5u<<16|86, 20, 35, 33, 34,
    5u<<16|65, 20, 36, 1, 8,    4u<<16|61, 20, 37, 36, 4u<<16|61, 20, 38, 7, 5u<<16|86, 20, 39, 37, 38
};
const dmsh_vk_module *vka_shlib_module(const vka_shlib *l, const dmsh_vk_entry *e, int variant) {
    static dmsh_vk_module mod; return &mod;
}
uint32_t *vka_shlib_spirv(const vka_shlib *l, const dmsh_vk_module *m, size_t *bytes, char *err, size_t n) {
    uint32_t *w = malloc(sizeof module); memcpy(w, module, sizeof module);
    modules_read++; *bytes = sizeof module; return w;
}
#define SAMP_IDS 16384
#define VKA_ENV(name,def) (def)
#define VRED_ONCE(...) ((void)0)
#define VRED(...) ((void)0)
#define VLOGQ(...) ((void)0)
#define VKS_FEATURE 0
#define cntvct() 0
#define vka_img_samp_rec(...) 0
#define vka_tex_id_is_buffer(t) 0
#define vka_tbuf_image_view_format(...) VK_NULL_HANDLE
#define vka_tbuf_image_view(...) VK_NULL_HANDLE
#define vka_tex_sampled_view_rec(t,cb,dim,f) (*(f)=(VkFormat)(t),(VkImageView)(uintptr_t)1)
#define binding_view(...) ((VkImageView)(uintptr_t)1)
#define vka_tex_id_target(t) 0
#define vka_tex_id_can_cube(t) 0
#define vka_tex_id_desc(...) ((void)0)
#define class_note(...) ((void)0)
#define tex_peek(...) ((void)0)
#define placeholder(...) VK_NULL_HANDLE
#define placeholder_format(...) VK_FORMAT_UNDEFINED
#define LINEAR ((VkSampler)(uintptr_t)1)
#define NEAREST ((VkSampler)(uintptr_t)2)
#define vka_samp_id_rec(id) LINEAR
#define vka_samp_default() NEAREST
#define feats(f) ((f) == VK_FORMAT_R32_UINT ? 0u : VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
static const samp_par *direct_sampler(int id) {
    static const samp_par p = {.minf=NVN_MIN_FILTER_LINEAR,.magf=NVN_MAG_FILTER_LINEAR}; return &p;
}
#define sampler_of(p, expanded) ((p)->magf == NVN_MAG_FILTER_LINEAR ? LINEAR : NEAREST)
"""
        code += section("VkSampler vka_samp_view_rec(", "// The format of the same texel size") + stage
        code += r"""
int main(void) {
    vka_res r[] = {
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLER, .binding=13, .sid=1},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,.binding=0,.what=VKA_R_TEX,.tid=VK_FORMAT_R32_UINT},
        {.desc=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.binding=10,.what=VKA_R_TEX,.tid=VK_FORMAT_R8G8B8A8_UNORM,.sid=1},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLER,.binding=13,.elem=1,.sid=1},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,.binding=0,.elem=1,.what=VKA_R_TEX,.tid=VK_FORMAT_R8G8B8A8_UNORM},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,.binding=12,.what=VKA_R_TEX,.tid=VK_FORMAT_R8G8B8A8_UNORM},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLER,.binding=14,.sid=1},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLER,.binding=15,.sid=1},
        {.desc=VK_DESCRIPTOR_TYPE_SAMPLER,.binding=16,.sid=1}
    };
    dmsh_vk_entry entry = {0}; vka_shlib lib = {0}; vka_shader sh = {.e=&entry,.lib=&lib};
    vka_shader pool_shader = sh;
    int pool = 0;
#define WRITE(count, filter) do { g_w.n=0; assert(stage_write_descriptors(NULL, 1, pool ? &pool_shader : &sh, r, count, pool, NULL, filter)); } while (0)
    WRITE(3, 0); assert(g_w.ii[0].sampler == LINEAR);
    WRITE(3, 1); assert(g_w.ii[0].sampler == NEAREST && g_w.ii[2].sampler == LINEAR && !modules_read);
    WRITE(7, 1); assert(g_w.ii[0].sampler == NEAREST && g_w.ii[3].sampler == LINEAR && g_w.ii[6].sampler == NEAREST);
    r[4].tid = VK_FORMAT_R32_UINT; r[1].tid = VK_FORMAT_R8G8B8A8_UNORM;
    WRITE(7, 1); assert(g_w.ii[0].sampler == LINEAR && g_w.ii[3].sampler == NEAREST && g_w.ii[6].sampler == NEAREST);
    assert(modules_read == 1);
    pool = 1; WRITE(9, 1); assert(g_w.ii[7].sampler == LINEAR && g_w.ii[8].sampler == NEAREST);
    r[4].tid = VK_FORMAT_R8G8B8A8_UNORM; r[1].tid = VK_FORMAT_R32_UINT;
    WRITE(9, 1); assert(g_w.ii[0].sampler == NEAREST && g_w.ii[7].sampler == LINEAR && g_w.ii[8].sampler == LINEAR);
    assert(modules_read == 2);
}
"""
        run_fixture(code)

    def test_texture_copy_staging_allocation(self):
        hle = (DM / "gfx/nvn/hle_nvn.c").read_text()
        start = hle.index("int nvn_tex_mirror_t2t(")
        end = hle.index("\n}", start) + 2
        code = r"""
#include <assert.h>
#include <stdlib.h>
#include "nvn_obj.h"
#define malloc(n) NULL
#define nvn_deswizzle(...) (abort(), -1)
#define mirror_prepare(...) 0
#define write_region_bl(...) 0
"""
        code += hle[start:end]
        code += r"""
int main(void) {
    uint8_t src[64], dst[64];
    tex_t t = {.mem=src, .d={.target=NVN_TEXTURE_TARGET_2D, .format=NVN_FORMAT_RGBA8, .width=4, .height=4, .levels=1}};
    tex_t d = t; d.mem = dst;
    NVNcopyRegion r = {.width=4, .height=4, .depth=1};
    assert(nvn_tex_mirror_t2t(&t, 0, 0, &r, &d, 0, 0, &r) == -1);
}
"""
        run_fixture(code, DM / "gfx/nvn/nvn_tex.c")

    def test_buffer_image_numeric_class(self):
        tbuf = (DM / "gfx/vk_android/vka_tbuf.c").read_text()

        def part(first, end):
            start = tbuf.index(first)
            return tbuf[start:tbuf.index(end, start)]

        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <vulkan/vulkan_core.h>
#include "dmsh_abi_vk.h"
#define NIMG 2
#define NBUCKET 4096
#define vka_frame() 9u
#define tbuf_mode() 1
#define vka_tex_id_is_buffer(id) ((id) == 7)
#define vka_ub_overlaps(a,n) 0
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct { struct { VkFormat view; } f; int format; unsigned elems; uint64_t addr, bytes; } tb_t;
static tb_t tex = {{VK_FORMAT_R32_UINT}, 13, 16, 0x1000, 64};
static int tb_of(int id, tb_t *t) { *t = tex; return id == 7; }
"""
        vka_h = (DM / "gfx/vk_android/vka.h").read_text()
        code += vka_h[vka_h.index("typedef struct { VkDeviceMemory dm;"):].split("\n", 1)[0] + "\n"   # vka_imem: an image's memory
        code += part("typedef struct { uint64_t addr, bytes, last, copied_frame;", "static void img_free")
        code += part("static int shape(", "static timg *img_make")
        code += part("int vka_tbuf_pending(", "void vka_tbuf_refresh(")
        code += part("VkImageView vka_tbuf_image_view_format(", "VkImageView vka_tbuf_image_view(")
        code += r"""
int main(void) {
    int dims[] = {1, 1 | DMSH_VK_DIM_UINT, 1 | DMSH_VK_DIM_SINT};
    assert(vka_tbuf_pending(7, 1));
    g_i[0] = (timg){.addr=tex.addr, .bytes=tex.bytes, .elems=tex.elems, .format=tex.format,
                    .is2d=1, .copied_frame=vka_frame(), .v=(VkImageView)(uintptr_t)3};
    img_link(0);
    g_ni = 1;
    for (unsigned i = 0; i < sizeof dims / sizeof *dims; i++) {
        VkFormat fmt;
        assert(!vka_tbuf_pending(7, dims[i]));
        assert(vka_tbuf_image_view_format(7, dims[i], &fmt) == g_i[0].v && fmt == VK_FORMAT_R32_UINT);
    }
    assert(vka_tbuf_pending(7, 0));
    vka_tbuf_wrote(tex.addr + tex.bytes, 4); assert(!vka_tbuf_pending(7, 1));
    vka_tbuf_wrote(tex.addr + 4, 4); assert(vka_tbuf_pending(7, dims[1]));
    tex.format++; assert(!vka_tbuf_image_view_format(7, dims[1], NULL));
}
"""
        run_fixture(code)

    def test_buffer_images_drop_move_and_limits(self):
        """A dropped image's slot goes to the last one; the limits by count and by bytes take the longest unread; idle images go with no new one made; the memory is the shared image memory's"""
        tbuf = (DM / "gfx/vk_android/vka_tbuf.c").read_text()
        vka_h = (DM / "gfx/vk_android/vka.h").read_text()

        def part(first, end, text=tbuf):
            start = text.index(first)
            return text[start:text.index(end, start)]

        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "dmsh_abi_vk.h"
enum { ROW = 16384, NIMG = 8, NBUCKET = 4096, IDLE = 300, MAXH = 64 };
#define MIB (1ull << 20)
static uint64_t frame;
static int max_images = NIMG, max_mb = 1024, reds;
static int env(const char *k, int d) { return !strcmp(k, "DM_VK_TBUF_IMAGES") ? max_images : !strcmp(k, "DM_VK_TBUF_IMAGES_MB") ? max_mb : d; }
#define VKA_ENV(k, d) env(k, d)
#define VRED(...) assert(0)
#define VRED_ONCE(...) (reds++)
#define VLOGQ(...) ((void)0)
#define vka_frame() frame
#define tbuf_mode() 1
#define vka_tex_id_is_buffer(id) 1
#define vka_ub_overlaps(a,n) 0
#define vka_barrier(cb) ((void)0)
#define not_placed(...) assert(0)
#define vka_mem_type(...) 0u
#define vka_fence_last() 7
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct { VkFormat vk, view; uint32_t bpb; } fmt_t;
typedef struct { int id, format; uint64_t addr, bytes; uint32_t elems; fmt_t f; } tb_t;
// texture ID k: 16 * k texels at 0x10000 * k, an image whose memory is k MiB
static int tb_of(int id, tb_t *t) { *t = (tb_t){id, 13, 0x10000ull * (unsigned)id, 64ull * (unsigned)id, 16u * (unsigned)id, {VK_FORMAT_R32_UINT, VK_FORMAT_R32_UINT, 4}}; return 1; }
static uint64_t vka_addr_run(uint64_t a, uint64_t n, VkBuffer *b, VkDeviceSize *o) { *b = VK_NULL_HANDLE; *o = 0; return n; }
static struct { VkDevice dev; struct { struct { uint32_t maxImageDimension1D, maxImageDimension2D; } limits; } props; } V = {.props.limits = {16384, 16384}};
static uintptr_t made; static uint64_t size_of[MAXH], held, short_by, spare_mib, after_fence; static int gone[MAXH], binds, no_mem;
static VkResult create_image(VkDevice d, const VkImageCreateInfo *c, const VkAllocationCallbacks *a, VkImage *o) {
    made++; assert(made < MAXH); size_of[made] = c->extent.width / 16 * MIB - short_by; *o = (VkImage)made; return VK_SUCCESS;
}
static void requirements(VkDevice d, VkImage i, VkMemoryRequirements *r) { *r = (VkMemoryRequirements){size_of[(uintptr_t)i], 4096, 1}; }
static VkResult create_view(VkDevice d, const VkImageViewCreateInfo *c, const VkAllocationCallbacks *a, VkImageView *o) { *o = (VkImageView)c->image; return VK_SUCCESS; }
static void destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { assert(!gone[(uintptr_t)v]); }
static void destroy_image(VkDevice d, VkImage i, const VkAllocationCallbacks *a) { assert(!gone[(uintptr_t)i]); gone[(uintptr_t)i] = 1; }
static void barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
                    uint32_t ni, const VkImageMemoryBarrier *i) {}
static void copy(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r) {}
static struct { __typeof__(create_image) *vkCreateImage; __typeof__(requirements) *vkGetImageMemoryRequirements; __typeof__(create_view) *vkCreateImageView; __typeof__(destroy_view) *vkDestroyImageView;
                __typeof__(destroy_image) *vkDestroyImage; __typeof__(barrier) *vkCmdPipelineBarrier; __typeof__(copy) *vkCmdCopyBufferToImage; }
    vk = {create_image, requirements, create_view, destroy_view, destroy_image, barrier, copy};
"""
        code += part("typedef struct { VkDeviceMemory dm;", "\n", vka_h)
        code += r"""
// The shared image memory as its callers see it (vka_imgmem.c): memory of the kind made from the game's storage, given back after vkDestroyImage. An image's memory is
// a run of 256-byte units in a block, or (spare_mib) an allocation of its own that held another image before and is larger than asked
static uint64_t holds_of(const vka_imem *m) { return m->blk ? m->units * 256ull : m->size; }
static VkResult vka_imem_bind_kind(VkImage img, uint32_t type, const VkMemoryRequirements *mr, int kind, vka_imem *m) {
    memset(m, 0, sizeof *m); assert(!type && !kind && mr->size == size_of[(uintptr_t)img]);
    m->dm = (VkDeviceMemory)img; m->size = mr->size; binds++;
    if (spare_mib) { m->size = spare_mib * MIB; spare_mib = 0; } else { m->blk = &binds; m->units = (uint32_t)((mr->size + 255) / 256); }
    held += holds_of(m); return VK_SUCCESS;
}
static void vka_imem_free(vka_imem *m) { if (!m->dm) return; assert(gone[(uintptr_t)m->dm]); held -= holds_of(m); memset(m, 0, sizeof *m); }
// vka_after: the work waits until the GPU is done (gpu_done)
static struct { void (*fn)(void *); void *arg; } after[MAXH]; static int nafter;
static void vka_after(uint64_t fence, void (*fn)(void *), void *arg) { assert(nafter < MAXH); after_fence = fence; after[nafter].fn = fn; after[nafter++].arg = arg; }
static void gpu_done(void) { for (int i = 0; i < nafter; i++) after[i].fn(after[i].arg); nafter = 0; }
static void *no_malloc(size_t n) { return no_mem ? NULL : malloc(n); }
#define malloc(n) no_malloc(n)
"""
        code += part("typedef struct { uint64_t addr, bytes, last, copied_frame;", "// DM_VK_TBUF_RECOPY=1")
        code += "static int g_force;\n"
        code += part("int vka_tbuf_pending(", "VkImageView vka_tbuf_image_view(")
        code += r"""
static timg *img_of(int id) { tb_t t; tb_of(id, &t); return img_find(&t, 1); }
static void read_tex(int id) {   // as a draw: the copy when one is pending, then the view
    if (vka_tbuf_pending(id, 1)) vka_tbuf_refresh(id, 1, (VkCommandBuffer)(uintptr_t)1);
    const timg *x = img_of(id); assert(x && vka_tbuf_image_view_format(id, 1, NULL) == (VkImageView)x->img);
}
static void no_image(int id) {   // a draw of a texture that gets no image: nothing is made, and its slot reads nothing
    uintptr_t was = made;
    if (vka_tbuf_pending(id, 1)) vka_tbuf_refresh(id, 1, (VkCommandBuffer)(uintptr_t)1);
    assert(!vka_tbuf_image_view_format(id, 1, NULL) && !img_of(id) && made == was);
}
static void holds(const char *ids, uint64_t mib) {   // the list is these textures' images, each found by the hash, and the byte total is what their memory holds
    uint64_t sum = 0;
    assert(g_ni == (int)strlen(ids));
    for (int i = 0; i < g_ni; i++) { const timg *x = img_of(ids[i] - '0'); assert(x); sum += holds_of(&x->m); }
    assert(sum == mib * MIB && g_ibytes == sum);
}
int main(void) {
    for (int k = 1; k <= 5; k++) { frame = 1000 + (unsigned)k; read_tex(k); }   // five images, read in frames 1001 to 1005
    holds("12345", 15); assert(binds == 5 && held == 15 * MIB);
    // no memory for the record its destruction waits in: the image stays
    no_mem = 1; img_drop(1); no_mem = 0;
    holds("12345", 15); assert(img_of(2) == &g_i[1] && !nafter && held == 15 * MIB);
    // dropped: the last image takes the slot, and the hash still finds each one
    img_drop(1);
    holds("1345", 13); assert(!img_of(2) && img_of(1) == &g_i[0] && img_of(5) == &g_i[1] && img_of(3) == &g_i[2] && img_of(4) == &g_i[3]);
    assert(held == 15 * MIB); gpu_done(); assert(held == 13 * MIB);   // its memory goes back once the GPU is done, after its image
    // a GPU write into the moved image's memory marks it at its new slot
    vka_tbuf_wrote(0x50000 + 8, 4);
    assert(g_i[1].dirty && !g_i[0].dirty && !g_i[2].dirty && !g_i[3].dirty && vka_tbuf_pending(5, 1));
    // the limit by count, lowered live: the longest unread goes (texture 1, read in frame 1001), and the next one for a new image (texture 3)
    max_images = 3; frame = 1006; read_tex(5);
    holds("345", 12);
    frame = 1007; read_tex(6);
    holds("456", 15); gpu_done(); assert(held == 15 * MIB);
    // over the count none read in this frame goes: with the list full of them a new image is not made (one line in the log)
    read_tex(4); read_tex(5); no_image(7);
    holds("456", 15); assert(reds == 1);
    // in the next frame the list is full of images read in the frame before: the new image is made and one of those goes (texture 4), so a frame can read as many
    // images as the list holds, all at new addresses
    frame = 1008; read_tex(7);
    holds("567", 18); assert(reds == 1);
    read_tex(5); read_tex(6); no_image(4);   // (and again none read in this frame)
    holds("567", 18); assert(reds == 2);
    frame = 1009; read_tex(5); read_tex(7); frame = 1010; read_tex(7);   // (texture 6 is now the longest unread, then 5)
    // the limit by bytes, 16 MiB, lowered live: the longest unread goes (texture 6)
    max_images = NIMG; max_mb = 16; frame = 1020; read_tex(1);
    holds("157", 13);
    // counted as what the memory holds, not as what was asked: 3 MiB less 100 bytes asked would fit, the 4 MiB allocation handed back does not (texture 5 goes)
    short_by = 100; spare_mib = 4; read_tex(3);
    holds("137", 12);
    // over the limit in bytes the images in use stay and the new one is made (one line in the log)
    read_tex(7); read_tex(8);
    holds("1378", 20); assert(reds == 3);
    frame = 1021; read_tex(9);
    holds("13789", 29); assert(reds == 4);
    frame = 1022; read_tex(2);   // two frames on they go, the longest unread first, until the limit holds
    holds("239", 15); assert(reds == 4);
    gpu_done(); assert(held == 15 * MIB && after_fence == 8);   // (destroyed after the submission being recorded: the last fence reserved + 1)
    // as a frame begins, with no image made or read: over a limit lowered live the longest unread go, then the ones not read for IDLE frames, every 60 frames
    uintptr_t was = made; max_mb = 4;
    no_mem = 1; vka_tbuf_frame(frame = 1100); no_mem = 0; holds("239", 15);   // (no memory for a record: nothing goes, and the sweep ends)
    vka_tbuf_frame(frame = 1160); holds("2", 2);
    vka_tbuf_frame(frame = 1219); holds("2", 2);
    vka_tbuf_frame(frame = 1322); holds("2", 2);   // (read in frame 1022: 300 frames ago, not more)
    vka_tbuf_frame(frame = 1382); holds("", 0);
    gpu_done(); assert(!held && made == was && binds == (int)made);
    // a search that found none to go over the bytes (both were read in this frame or the one before) does not end the one over the count in the same frame
    max_images = 2; max_mb = 2; frame = 1400; read_tex(1); frame = 1401; read_tex(2);
    holds("12", 3); assert(reds == 5);
    read_tex(3);
    holds("23", 5); assert(reds == 6);
    gpu_done(); assert(held == 5 * MIB && binds == (int)made);
}
"""
        run_fixture(code)

    def test_rotating_direct_pools(self):
        code = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "nvn_obj.h"
#include "vka_bind.h"
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
static int *g_tdirty, g_ntd, g_tdcap, *g_sdirty, g_nsd, g_sdcap;
static uint8_t *g_tdflag, *g_sdflag;
static _Atomic uint32_t *g_tver, *g_sver;
static _Atomic uint8_t *g_tisbuf;
static samp_par *g_sreg;
static VkSampler *g_sres;
static int g_nsreg, g_nsres;
#define nvn_pool_live(...) 1
#define VKA_ENV(k,d) vka_direct_pools
#define idlog_id(id) 0
#define idlog_watch(s) ((void)0)
#define vka_atlas_on() 0
#define atlas_event(...) ((void)0)
#define VLOG(...) ((void)0)
#define VRED_ONCE(...) ((void)0)
"""
        code += section("typedef struct { tex_t t; view_t v; uint8_t has_v, img;", "static void mark_video_entries")
        code += section("static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id) {",
                        "void mtl_set_tex_pool_n")
        code += section("static int capture_id(", "int vka_cap_cpuw")
        hle = (DM / "gfx/nvn/hle_nvn.c").read_text()
        start = hle.index("static p_bind_handles *bind_handles(")
        code += r"""
#define __ANDROID__ 1
static p_bind_handles recorded;
static struct { int tex_base, samp_base; } pools = {TEX_IDS, SAMP_IDS};
#define CB(c) (&pools)
#define RECN(...) (&recorded)
#define LOG(...) ((void)0)
"""
        code += hle[start:hle.index("\n}", start) + 2]
        code += r"""
int main(void) {
    vka_bstate state = {0};
    dmsh_vk_entry shader = {.bind_count = 3};
    dmsh_vk_bind binds[] = {{.kind=DMSH_VK_KIND_TEX_C2A, .off=DMSH_C2_TEX, .skind=DMSH_VK_KIND_SAMP_C2A, .soff=DMSH_C2_SAMP},
                           {.kind=DMSH_VK_KIND_IMG}, {.kind=DMSH_VK_KIND_TEX, .skind=DMSH_VK_KIND_SAMP_TEX}};
    vka_res out[3];
    const uint32_t local = 7 | (2u << 20);
    uint64_t handle = (1ull << 32) | local;
    state.tex[1][0] = bind_handles(NULL, OP_BIND_TEX, 1, 0, 1, &handle)->h[0];
    assert(recorded.stage == (1 | VKA_LOCAL_STAGE) && state.tex[1][0] >> 32 == local);
    handle = 4u << 20; state.samp[1][0] = bind_handles(NULL, OP_BIND_SAMP, 1, 0, 1, &handle)->h[0];
    handle = 8; state.img[1][0] = bind_handles(NULL, OP_BIND_IMG, 1, 0, 1, &handle)->h[0];
    for (int pool = 0; pool < 3; pool++) {
        state.tex_base = pool * TEX_IDS;
        state.samp_base = pool * SAMP_IDS;
        tex_t texture = {.serial = 1u + pool}; texture.d.target = NVN_TEXTURE_TARGET_BUFFER;
        samp_par sampler = {.lod_bias = 1 + pool};
        mtl_reg_tex(state.tex_base + 7, &texture, NULL);
        mtl_reg_samp(state.samp_base + 6, &sampler);
        assert(vka_walk(&state, 1, &shader, binds, 0, 0, NULL, NULL, out, 3, NULL, NULL, 0) == 3);
        assert(out[0].tid == state.tex_base + 7 && out[0].sid == state.samp_base + 6);
        assert(out[1].tid == state.tex_base + 8 && out[2].tid == out[0].tid && out[2].sid == state.samp_base + 2);
        assert(vka_tex_id_is_buffer(out[0].tid) && direct_texture(out[0].tid)->t.serial == texture.serial);
        assert(direct_sampler(out[0].sid)->lod_bias == sampler.lod_bias);
        assert(g_high_tex.count == pool && g_high_samp.count == pool && g_ntreg == 1024 && g_nsreg == 256);
    }
    uint8_t driver[DMSH_DRV_SIZE]; uint32_t word;
    vka_drv_fill(&state, 1, 2, 1, driver); memcpy(&word, driver + DMSH_C2_TEX, sizeof word); assert(word == local);
    assert(!direct_texture(3 * TEX_IDS + 7) && !direct_sampler(3 * SAMP_IDS + 6));
    assert(g_high_tex.count == 2 && g_high_samp.count == 2);
    int actual, n; uint8_t hv, img; tex_t t; view_t v; samp_par sp;
    assert(vka_cap_treg(1, REG_PAGE + 7, &actual, &t, &v, &hv, &img, &n) && actual == 2 * TEX_IDS + 7 && n == 2 * REG_PAGE && t.serial == 3);
    assert(vka_cap_sreg(1, REG_PAGE + 6, &actual, &sp, &n) && actual == 2 * SAMP_IDS + 6 && n == 2 * REG_PAGE && sp.lod_bias == 3);
    actual = 2 * TEX_IDS + 7; t.serial = 4; mtl_reg_tex(actual, &t, NULL);
    assert(direct_texture(actual)->t.serial == 4 && g_high_tex.count == 2);
    vka_direct_pools = 0;
    assert(vka_walk(&state, 1, &shader, binds, 0, 0, NULL, NULL, out, 3, NULL, NULL, 0) == 3);
    assert(out[0].tid == 7 && out[0].sid == 7 && out[1].tid == 8);
    assert(!direct_texture(actual) && !direct_sampler(2 * SAMP_IDS + 6));
    vka_direct_pools = 1; assert(direct_texture(actual)->t.serial == 4);
    state.tex[1][0] = local; state.samp[1][0] = 4u << 20;
    assert(vka_walk(&state, 1, &shader, binds, 0, 0, NULL, NULL, out, 3, NULL, NULL, 0) == 3);
    assert(out[0].tid == 7 && out[0].sid == 6);
}
"""
        run_fixture(code, DM / "gfx/vk_android/vka_bind.c")


    def test_keep_windows_follow_out_of_ram(self):   # VKA_ENV keeps a call site's first value until a live env line, so a default that follows g_img_tight never changed (e8v, 484)
        import re
        nest = r'[^()]*(?:\([^()]*(?:\([^()]*\)[^()]*)*\)[^()]*)*'
        for key, default in re.findall(r'VKA_ENVF?\("([A-Z0-9_]+)",\s*(' + nest + r')\)', TEX):
            self.assertNotIn("g_img_tight", default, key)
        for key in ("DM_VK_IMG_KEEP_FRAMES", "DM_VK_RAM_SAVER_KEEP_FRAMES"):
            self.assertIn('vklr_keep_window(VKA_ENVF("%s", NAN)' % key, TEX)


if __name__ == "__main__":
    unittest.main()
