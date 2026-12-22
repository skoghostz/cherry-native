// NVN2 task and mesh draws through compute (dm/gfx/vk_android/vka_memu_spv.c), on the Mac: the hand-written fixtures in memu/ (the translator's task and mesh forms:
// triangles with a payload and the workgroup ID, points with a point size, a per-primitive location and the cull array, a task module, a pixel shader of a
// per-primitive input, a mesh and a pixel shader of a primitive ID) converted (the task / mesh module to GLCompute, the vertex shader of each mesh layout, the pixel shader made flat), checked by structure and,
// when spirv-val is on the PATH, by validation (--target-env vulkan1.3). DM_VK_MEMU_LIB=<dmsh_vk.lib> converts and validates every task and mesh module of a real
// library and every pixel shader of per-primitive inputs, as the replay makes them (the specialization constants folded first, GL depth 0 and 1); with DM_VK_MEMU_OUT=<folder>
// each module (GL depth 0) is written there as <key>.in.spv (folded) and <key>.cs.spv / .vs.spv / .flat.spv, for a look with spirv-dis or an interpreter.
// DM_VK_MEMU_MODS=<folder> takes such a folder's ms_ / ts_ <key>.in.spv instead and checks the guest loads moved down to their first use (vka_memu_sink.h) on each
#include "../../gfx/vk_android/vka_memu_spv.h"
#include "../../gfx/vk_android/vka_memu_abi.h"
#include "../../gfx/vk_android/vka_memu_order.h"
#include "../../gfx/vk_android/vka_memu_record.h"
#include "../../gfx/vk_android/vka_memu_size.h"
#include "../../gfx/vk_android/vka_memu_sink.h"
#include "../../gfx/vk_android/vka_spvpatch.h"
#include "../../gfx/vk_android/vka_shlib.h"
#include "memu/memu_fixtures.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static int g_val;
static int validate(const uint32_t *w, size_t n, const char *tag) {
    if (!g_val) return 1;
    char path[256]; snprintf(path, sizeof path, "/tmp/t_memu_%d.spv", (int)getpid());
    FILE *f = fopen(path, "wb"); if (!f) return 0; fwrite(w, 4, n, f); fclose(f);
    char cmd[400]; snprintf(cmd, sizeof cmd, "spirv-val --target-env vulkan1.3 %s", path);
    int r = system(cmd);
    if (r) { char keep[300]; snprintf(keep, sizeof keep, "/tmp/t_memu_fail_%s.spv", tag); rename(path, keep); printf("  spirv-val failed on %s (kept as %s)\n", tag, keep); }
    else remove(path);
    return r == 0;
}
static int count_op(const uint32_t *w, size_t n, uint32_t op) { int k = 0; for (size_t i = 5; i < n; i += w[i] >> 16) { if (!(w[i] >> 16)) break; k += (w[i] & 0xffff) == op; } return k; }
static int count_dec(const uint32_t *w, size_t n, uint32_t dec) { int k = 0; for (size_t i = 5; i < n; i += w[i] >> 16) { if (!(w[i] >> 16)) break; k += (w[i] & 0xffff) == 71 && (w[i] >> 16) >= 3 && w[i + 2] == dec; } return k; }
static int count_var(const uint32_t *w, size_t n, uint32_t sc) { int k = 0; for (size_t i = 5; i < n; i += w[i] >> 16) { if (!(w[i] >> 16)) break; k += (w[i] & 0xffff) == 59 && (w[i] >> 16) >= 4 && w[i + 3] == sc; } return k; }
static uint32_t model_of(const uint32_t *w, size_t n) { for (size_t i = 5; i < n; i += w[i] >> 16) { if (!(w[i] >> 16)) break; if ((w[i] & 0xffff) == 15) return w[i + 1]; } return ~0u; }

// A task or mesh module as the replay makes it (vka_shader.c memu_cs_words): its specialization constants folded (GL depth gl), then converted
static const char *g_out;
static void dump(const char *tag, const char *kind, const uint32_t *w, size_t n) {
    if (!g_out) return;
    char p[1024]; snprintf(p, sizeof p, "%s/%s.%s.spv", g_out, tag, kind);
    FILE *f = fopen(p, "wb"); if (f) { fwrite(w, 4, n, f); fclose(f); }
}
static int convert1(const uint32_t *w, size_t nw, int gl, int form, const char *tag, vka_memu_layout *L) {
    char err[256]; size_t fn = 0; uint32_t *fz = vka_spv_spec_freeze(w, nw, 0, (uint32_t)gl, &fn);
    const uint32_t *src = fz ? fz : w; size_t sn = fz ? fn : nw;
    if (!vka_memu_layout_of(src, sn, L, err, sizeof err)) { printf("  %s: layout refused: %s\n", tag, err); free(fz); return 0; }
    int soa = form & 1; if (form & VKA_MEMU_FORM_PID) vka_memu_layout_pid(L, vka_memu_pid_loc(L, 0, 32), 0);
    size_t on = 0; uint32_t *o = vka_memu_cs(src, sn, form, &on, err, sizeof err);
    int ok = o != NULL, out = g_out && !gl && !form;
    if (out) dump(tag, "in", src, sn);
    if (o && out) dump(tag, "cs", o, on);
    CHECK(o, "%s: converted (%s)", tag, err);
    if (o) {
        CHECK(model_of(o, on) == 5, "%s: GLCompute", tag);
        CHECK(count_var(o, on, 3) == 0, "%s: no Output variable", tag);
        CHECK(count_var(o, on, 5402) == 0, "%s: no task payload variable", tag);
        CHECK(count_op(o, on, 5294) == 0 && count_op(o, on, 5295) == 0, "%s: no OpEmitMeshTasksEXT / OpSetMeshOutputsEXT", tag);
        CHECK(count_dec(o, on, 5271) == 0, "%s: no PerPrimitiveEXT", tag);
        ok = validate(o, on, tag); CHECK(ok, "%s: converted module valid", tag);
        free(o);
    }
    if (ok && !L->task) {
        uint32_t *v = vka_memu_vs(L, soa, &on, err, sizeof err);
        CHECK(v, "%s: vertex shader made (%s)", tag, err);
        if (v) { char t2[200]; snprintf(t2, sizeof t2, "%s_vs", tag); ok = validate(v, on, t2); CHECK(ok, "%s: vertex shader valid", tag); if (out) dump(tag, "vs", v, on); free(v); }
    }
    free(fz);
    return ok;
}
// Both vertex orders (DM_VK_MESH_EMU_SOA 0 and 1); a mesh module that writes a primitive ID also with it stored, both orders
static int convert(const uint32_t *w, size_t nw, int gl, const char *tag, vka_memu_layout *L) {
    char t2[200]; snprintf(t2, sizeof t2, "%s_soa", tag);
    int a = convert1(w, nw, gl, 0, tag, L), b = convert1(w, nw, gl, 1, t2, L), c = 1;
    if (L->pid) {
        vka_memu_layout P; char t3[200]; snprintf(t3, sizeof t3, "%s_pid", tag);
        c = convert1(w, nw, gl, VKA_MEMU_FORM_PID, t3, &P); c &= convert1(w, nw, gl, VKA_MEMU_FORM_PID | 1, t3, &P);
        CHECK(P.pid == 2 && !P.indexed && P.pw == L->pw + 1, "%s: the primitive ID stored: expanded, one word more a primitive", tag);
    }
    return a && b && c;
}

// Where the compute form stores a vertex's words and where the vertex shader reads them (vka_memu_spv.h, the helpers both generators are built on), in both vertex
// orders: for every slot, vertex and word of a layout the read finds the word stored, and a slot's stores fill its vertex region exactly once (nothing past it, where an
// expanded draw's primitives are, no two words on one place). Slots: an indexed draw's vertex region starts at any multiple of vw (memu_common.glsl place), an expanded
// draw's slot at a multiple of the slot
static void t_vaddr(const vka_memu_layout *L, const char *tag) {
    uint32_t region = L->max_v * L->vw, sw = L->indexed ? region : region + L->max_p * L->pw;
    uint8_t *seen = calloc(region, 1); if (!seen) return;
    const uint32_t bases[] = {0, 7, 1000003, 4000037};   // (in vw units: also bases that are no multiple of the region)
    for (int soa = 0; soa < 2; soa++) for (int bi = 0; bi < 4; bi++) for (uint32_t wg = 0; wg < 3; wg++) {
        uint32_t slot = L->indexed ? bases[bi] * L->vw + wg * region : (bases[bi] + wg) * sw;
        int bad = 0; memset(seen, 0, region);
        for (uint32_t v = 0; v < L->max_v; v++) for (uint32_t w = 0; w < L->vw; w++) {
            uint32_t a = vka_memu_vword(L, soa, slot, v, w);
            if (a < slot || a - slot >= region || seen[a - slot]++) bad++;
            if (L->indexed && vka_memu_vread(L, soa, vka_memu_vindex(L, soa, slot, v), w) != a) bad++;
        }
        CHECK(!bad, "%s: vertex words placed and found again (soa %d, slot %u): %d wrong", tag, soa, slot, bad);
    }
    free(seen);
    // the indices fit: OoT's arena limit (256 MiB) and the device's limit; an arena too large for them falls back to the vertex-major order
    CHECK(vka_memu_soa_fits(L, 256u << 18, 0xffffffffu), "%s: component-major indices of a 256 MiB arena fit", tag);
    if (L->indexed) CHECK(!vka_memu_soa_fits(L, 0xffffffffu, 0xffffffffu) && !vka_memu_soa_fits(L, 256u << 18, 0xffffffu), "%s: indices past 32 bits or the device's limit do not", tag);
}

// A batch's entries matched to the draws replayed (vka_memu_order.h): a record met twice in one look-ahead (one command list called for the depth prepass, then for
// the colour pass, another program bound between) has an entry per meeting, taken in order; the old lookup (the record's first entry) gave the second meeting the first's
static void t_order(void) {
    static const char rec[4] = {0};   // three draw records: a, b, c
    const void *a = &rec[0], *b = &rec[1], *c = &rec[2];
    vka_memu_order o; vka_memu_order_reset(&o);
    // the look-ahead met a, b (the prepass), then a, b again (the colour pass), then c
    CHECK(vka_memu_order_add(&o, a) == 0 && vka_memu_order_add(&o, b) == 1 && vka_memu_order_add(&o, a) == 2 && vka_memu_order_add(&o, b) == 3 && vka_memu_order_add(&o, c) == 4, "entries in walk order");
    CHECK(vka_memu_order_find(&o, a) == 0 && vka_memu_order_find(&o, a) == 0, "find does not take");
    CHECK(vka_memu_order_take(&o, a) == 0 && vka_memu_order_take(&o, b) == 1, "prepass meetings: entries 0, 1");
    CHECK(vka_memu_order_find(&o, a) == 2, "after the prepass, record a still has an entry (the colour pass's)");
    CHECK(vka_memu_order_take(&o, a) == 2 && vka_memu_order_take(&o, b) == 3, "colour pass meetings: entries 2, 3, not the prepass's 0, 1");
    CHECK(vka_memu_order_take(&o, a) == -1 && o.next == 4 && vka_memu_order_find(&o, b) == -1, "a third meeting of a has no entry (the replay looks ahead again), the cursor unchanged");
    CHECK(vka_memu_order_take(&o, c) == 4 && o.next == 5, "c");
    // a draw the replay does not meet (a render condition skipped it) is passed over
    vka_memu_order_reset(&o); vka_memu_order_add(&o, a); vka_memu_order_add(&o, b); vka_memu_order_add(&o, c);
    CHECK(vka_memu_order_take(&o, b) == 1 && vka_memu_order_find(&o, a) == -1 && vka_memu_order_take(&o, c) == 2, "an entry not met is passed over");
    // past game barriers: entries 0, 1 before any, 2 after one, 3 and 4 after two. The replay took entry 0 and the first barrier inside the pass, then met the second
    // one and did not take it (it ended the pass): entries 3 and 4 go, 1 and 2 stay; a cut at no barrier taken leaves only those before the first
    {
        uint16_t bar[5] = {0, 0, 1, 2, 2};
        vka_memu_order_reset(&o); for (int i = 0; i < 5; i++) vka_memu_order_add(&o, i == 4 ? c : i & 1 ? b : a);
        CHECK(vka_memu_order_take(&o, a) == 0, "entry 0 taken");
        CHECK(vka_memu_order_cut(&o, bar, 1) == 2 && o.n == 3 && o.next == 1, "a barrier not taken after one taken: 2 entries dropped (n %d next %d)", o.n, o.next);
        CHECK(vka_memu_order_find(&o, c) == -1 && vka_memu_order_take(&o, b) == 1 && vka_memu_order_take(&o, a) == 2, "c's entry is gone, b and a's later meeting stay");
        CHECK(vka_memu_order_cut(&o, bar, 1) == 0 && o.n == 3, "nothing past it: no entry dropped");
        vka_memu_order_reset(&o); for (int i = 0; i < 5; i++) vka_memu_order_add(&o, a);
        CHECK(vka_memu_order_take(&o, a) == 0 && vka_memu_order_take(&o, a) == 1 && vka_memu_order_cut(&o, bar, 0) == 3 && o.n == 2 && o.next == 2, "the first barrier not taken: the entries before it stay");
    }
    // full
    vka_memu_order_reset(&o); for (int i = 0; i < VKA_MEMU_ORDER_MAX; i++) vka_memu_order_add(&o, a);
    CHECK(vka_memu_order_add(&o, b) == -1 && o.n == VKA_MEMU_ORDER_MAX, "a full batch takes no more");
    // Render conditions crossed (DM_VK_MESH_EMU_COND): what the look-ahead knows of each mode, as the replay decides it (OP_RENDER_COND)
    CHECK(vka_memu_cond_of(2) == VKA_MEMU_COND_DRAW && vka_memu_cond_of(3) == VKA_MEMU_COND_SKIP && vka_memu_cond_of(4) == VKA_MEMU_COND_DRAW, "SetRenderEnable is known ahead");
    CHECK(vka_memu_cond_of(0) == VKA_MEMU_COND_MAYBE && vka_memu_cond_of(1) == VKA_MEMU_COND_MAYBE && vka_memu_cond_of(-1) == VKA_MEMU_COND_MAYBE, "a condition on counters is not");
    // a, b prepared under a condition not known ahead, then a met again after it: the condition skips the first a, which takes its entry (vka_memu_cskip), so the
    // second meeting of a draws its own entry, not the skipped one's
    vka_memu_order_reset(&o); vka_memu_order_add(&o, a); vka_memu_order_add(&o, b); vka_memu_order_add(&o, a);
    CHECK(vka_memu_order_take(&o, a) == 0 && vka_memu_order_take(&o, b) == 1 && vka_memu_order_take(&o, a) == 2, "a skipped draw's entry taken: the later meeting gets entry 2");
}

// The arena sized ahead (vka_memu_size.h): 1.5 times what the slot asked for, in whole MiB, within the start size and the per-arena limit; a persisted hint counts as
// demand; a slot that asks little keeps the start size; demand rises at once and falls slowly
static void t_size(void) {
    const uint32_t MB = 262144, start = 16 * MB, maxw = 256 * MB;
    CHECK(vka_memu_size_want(0, 0, start, maxw) == start && vka_memu_size_want(2 * MB, 0, start, maxw) == start, "a small submission gets the start size, not more");
    CHECK(vka_memu_size_want(36 * MB, 0, start, maxw) == 54 * MB, "36 MiB asked: 54 MiB (%u)", vka_memu_size_want(36 * MB, 0, start, maxw) / MB);
    CHECK(vka_memu_size_want(17 * MB + MB / 5, 0, start, maxw) == 26 * MB, "17.2 MiB asked: 26 MiB, whole MiB up (%u)", vka_memu_size_want(17 * MB + MB / 5, 0, start, maxw) / MB);
    CHECK(vka_memu_size_want(200 * MB, 0, start, maxw) == maxw && vka_memu_size_want(0, 0, 300 * MB, maxw) == maxw, "never past DM_VK_MESH_EMU_MB");
    CHECK(vka_memu_size_want(4 * MB, 40 * MB, start, maxw) == 60 * MB && vka_memu_size_want(40 * MB, 4 * MB, start, maxw) == 60 * MB, "a persisted hint is honoured as demand");
    uint64_t d = vka_memu_size_seen(0, 30 * MB);
    CHECK(d == 30 * MB && vka_memu_size_seen(d, 10 * MB) < d && vka_memu_size_seen(d, 10 * MB) > 29 * MB, "demand rises at once, falls slowly");
    // The batch cap (upstream #620): an arena limited to 128 MiB
    const uint32_t lim = 128 * MB;
    CHECK(vka_memu_cap_after(128, lim, lim, 128) == 128 && vka_memu_cap_after(128, 64 * MB, lim, 128) == 128, "a batch within the limit leaves the cap");
    CHECK(vka_memu_cap_after(128, lim + 1, lim, 128) == 64, "a batch of 128 draws past the limit: 64");
    CHECK(vka_memu_cap_after(64, lim + MB, lim, 128) == 64, "a submission in flight, made with 128, reports the same overflow: still 64");
    CHECK(vka_memu_cap_after(64, lim + MB, lim, 64) == 32 && vka_memu_cap_after(32, lim + MB, lim, 128) == 32, "halved from the size it was made with, never raised");
    CHECK(vka_memu_cap_after(8, lim + MB, lim, 8) == 8 && vka_memu_cap_after(16, lim + MB, lim, 12) == 8, "8 draws at the least");
}

// A generated vertex shader against a pixel shader (vka_memu_vs_feeds' parts): the locations each writes and reads. Every pixel shader input must be a vertex output
// (Vulkan; Qualcomm refuses the pipeline with -13), so the prewarm list drops a record of a pair that leaves one unwritten
static void t_feeds(void) {
    char err[256]; vka_memu_layout L; uint64_t in = 1;
    CHECK(vka_memu_fs_input_locs(MEMU_FS_PRIM, sizeof MEMU_FS_PRIM / 4, &in) && in == 0x3, "pixel shader inputs at locations 0 and 1 (%#llx)", (unsigned long long)in);
    CHECK(vka_memu_layout_of(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, &L, err, sizeof err) && vka_memu_vs_locs(&L) == 0x5, "triangle mesh writes 0 and 2");
    CHECK(in & ~vka_memu_vs_locs(&L), "triangle mesh leaves location 1 unwritten");
    CHECK(vka_memu_layout_of(MEMU_MESH_PTS, sizeof MEMU_MESH_PTS / 4, &L, err, sizeof err) && vka_memu_vs_locs(&L) == 0x2, "points mesh writes location 1 (per primitive)");
    CHECK(!vka_memu_fs_input_locs(MEMU_MESH_TRI, 3, &in), "not SPIR-V: cannot tell");
    CHECK(vka_memu_fs_input_locs(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, &in) && in == 0, "a mesh module has no user inputs");
}

// b is a within-block reordering of a (vka_memu_sink): the words before the first function the same, every OpFunction, parameter, OpLabel and OpFunctionEnd at the
// same place, and between two of them the same instructions (as a multiset) ending with the same one
static int ins_cmp(const void *x, const void *y) {
    const uint32_t *a = *(const uint32_t *const *)x, *b = *(const uint32_t *const *)y;
    return (a[0] >> 16) != (b[0] >> 16) ? (a[0] >> 16) < (b[0] >> 16) ? -1 : 1 : memcmp(a, b, (a[0] >> 16) * 4);
}
static int edge_op(uint32_t op) { return op == 54 || op == 55 || op == 56 || op == 248; }
static size_t segment(const uint32_t *w, size_t n, size_t i, const uint32_t **p, size_t *np) {   // the instructions from i to the next edge: → where it is
    for (*np = 0; i < n && (w[i] >> 16) && !edge_op(w[i] & 0xffff); i += w[i] >> 16) p[(*np)++] = w + i;
    return i;
}
static int reorder_only(const uint32_t *a, const uint32_t *b, size_t n) {
    size_t i = 5, na, nb; int ok = 1;
    while (i < n && (a[i] >> 16) && (a[i] & 0xffff) != 54) i += a[i] >> 16;
    const uint32_t **pa = malloc(n * sizeof *pa), **pb = malloc(n * sizeof *pb);
    if (!pa || !pb || memcmp(a, b, i * 4)) ok = 0;
    while (ok && i < n) {
        if (!(a[i] >> 16) || !edge_op(a[i] & 0xffff) || memcmp(a + i, b + i, (a[i] >> 16) * 4)) { ok = 0; break; }
        i += a[i] >> 16;
        size_t ea = segment(a, n, i, pa, &na), eb = segment(b, n, i, pb, &nb);
        if (ea != eb || na != nb || (na && ins_cmp(&pa[na - 1], &pb[nb - 1]))) { ok = 0; break; }
        qsort(pa, na, sizeof *pa, ins_cmp); qsort(pb, nb, sizeof *pb, ins_cmp);
        for (size_t k = 0; k < na && ok; k++) ok = !ins_cmp(&pa[k], &pb[k]);
        i = ea;
    }
    free(pa); free(pb);
    return ok;
}
// The offsets of the instructions of the first block of function fn (0 the first), up to the next label
static int first_block(const uint32_t *w, size_t n, int fn, size_t *at, int max) {
    int f = -1, k = 0;
    for (size_t i = 5; i < n && (w[i] >> 16); i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        f += op == 54;
        if (f == fn && op == 248 && k) break;
        if (f == fn && (op == 248 || k) && k < max) at[k++] = i;
    }
    return k;
}

// Guest loads moved down to their first use (vka_memu_sink.h), on the hand-written sink.spvasm: its body's first block calls the lookup helper four times (units A to D)
static void t_sink(void) {
    const uint32_t *w = MEMU_SINK; size_t n = sizeof MEMU_SINK / 4; vka_memu_sink_stats st;
    uint32_t *o = vka_memu_sink(w, n, &st);
    CHECK(o && st.helpers == 1 && st.units == 4 && st.moved == 4, "sink fixture: 1 helper, 4 units, all 4 moved (%d, %d, %d; %s)", st.helpers, st.units, st.moved, st.refused ? st.refused : "-");
    if (!o) return;
    CHECK(reorder_only(w, o, n), "sink fixture: reordered inside blocks only, the same words");
    // the body's first block, as the input's instruction indexes (sink.spvasm: 5 ra, 8 rb, 14 ub, 15 ua, 16 rc, 19 t2, 20 the barrier, 22 rd, 25 t3, 26 the branch):
    // B goes past the workgroup store to just before ub, A past B to just before ua, C stops at the barrier, D at the block's end
    static const int want[27] = {0, 1, 2, 3, 4, 11, 12, 13, 8, 9, 10, 14, 5, 6, 7, 15, 19, 16, 17, 18, 20, 21, 25, 22, 23, 24, 26};
    size_t ia[32], io[32]; int got[27] = {0}, na = first_block(w, n, 1, ia, 32), no = first_block(o, n, 1, io, 32), same = na == 27 && no == 27;
    for (int k = 0; same && k < 27; k++) { got[k] = -1; for (int j = 0; j < 27; j++) if ((w[ia[j]] >> 16) == (o[io[k]] >> 16) && !memcmp(w + ia[j], o + io[k], (w[ia[j]] >> 16) * 4)) got[k] = j; }
    char s[200] = ""; for (int k = 0; k < no && k < 27; k++) snprintf(s + strlen(s), sizeof s - strlen(s), " %d", got[k]);
    CHECK(same && !memcmp(got, want, sizeof want), "sink fixture: each unit just before its first use, none past the barrier or the block's end (order%s)", s);
    free(o);
    // the read of A's return slot no longer right after its call (t, the instruction after B, put between them): a helper's Private word read outside a unit, so
    // nothing moves
    uint32_t *m = malloc(n * 4); if (!m || na != 27) { free(m); return; }
    memcpy(m, w, n * 4);
    size_t p = ia[5], lt = w[ia[11]] >> 16, la = w[ia[5]] >> 16;
    memcpy(m + p, w + ia[5], la * 4); memcpy(m + p + la, w + ia[11], lt * 4); memcpy(m + p + la + lt, w + ia[6], (ia[11] - ia[6]) * 4);
    o = vka_memu_sink(m, n, &st);
    CHECK(!o && st.refused && !st.moved, "sink fixture with a slot read apart from its call: refused (%s)", st.refused ? st.refused : "not refused");
    free(o); free(m);
}

// DM_VK_MEMU_MODS=<folder>: every ms_ / ts_ <key>.in.spv there (DM_VK_MEMU_OUT's folded modules, what vka_memu_cs receives): the pass only reorders inside blocks,
// the module converts with it on and off (DM_VK_MEMU_SINK), the same words when no unit moved, and where one did the converted module is valid whenever the one without
// the pass is. With DM_VK_MEMU_OUT each moved module is written there as <key>.sunk.spv
static uint32_t *read_spv(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *w = sz > 20 && !(sz & 3) ? malloc((size_t)sz) : NULL;
    if (w && fread(w, 1, (size_t)sz, f) != (size_t)sz) { free(w); w = NULL; }
    fclose(f); *n = (size_t)sz / 4;
    return w;
}
static void t_sink_mods(const char *dir) {
    DIR *d = opendir(dir); CHECK(d, "%s: no such folder", dir); if (!d) return;
    int nmod = 0, nhelp = 0, nunits = 0, nmovmod = 0, nmoved = 0, nrefused = 0, nval = 0, bad = 0; char err[256];
    for (struct dirent *e; (e = readdir(d));) {
        size_t len = strlen(e->d_name), n, on, offn;
        if (len < 8 || (strncmp(e->d_name, "ms_", 3) && strncmp(e->d_name, "ts_", 3)) || strcmp(e->d_name + len - 7, ".in.spv")) continue;
        char path[1024], tag[256]; snprintf(path, sizeof path, "%s/%s", dir, e->d_name); snprintf(tag, sizeof tag, "%.*s", (int)(len - 7), e->d_name);
        uint32_t *w = read_spv(path, &n); if (!w) { bad++; printf("  %s: unreadable\n", tag); continue; }
        vka_memu_sink_stats st; uint32_t *s = vka_memu_sink(w, n, &st);
        nmod++; nhelp += st.helpers > 0; nunits += st.units; nmovmod += st.moved > 0; nmoved += st.moved;
        if (st.refused && st.units) { nrefused++; printf("  %s: %d units, refused: %s\n", tag, st.units, st.refused); }
        if (s && !reorder_only(w, s, n)) { bad++; printf("  %s: not a reordering inside blocks\n", tag); }
        setenv("DM_VK_MEMU_SINK", "0", 1); uint32_t *off = vka_memu_cs(w, n, 0, &offn, err, sizeof err);
        setenv("DM_VK_MEMU_SINK", "1", 1); uint32_t *cs = vka_memu_cs(w, n, 0, &on, err, sizeof err);
        if (!off || !cs) { bad++; printf("  %s: converted %s / %s (%s)\n", tag, off ? "off" : "-", cs ? "on" : "-", err); }
        else if (!s && (on != offn || memcmp(cs, off, on * 4))) { bad++; printf("  %s: nothing moved, yet the converted words differ\n", tag); }
        else if (s) {
            char t2[300]; snprintf(t2, sizeof t2, "%s_off", tag);
            int vo = validate(off, offn, t2), vn = validate(cs, on, tag); nval += vo && vn;
            if (vo && !vn) { bad++; printf("  %s: valid without the pass, not with it\n", tag); }
            if (!vo) printf("  %s: not valid without the pass either\n", tag);
            dump(tag, "sunk", s, n);
        }
        free(off); free(cs); free(s); free(w);
    }
    closedir(d); unsetenv("DM_VK_MEMU_SINK");
    printf("t_android_memu: %s: %d task and mesh modules, %d with lookup helpers, %d helper calls; %d units moved in %d modules (%d validated with and without), %d refused, %d failed\n",
           dir, nmod, nhelp, nunits, nmoved, nmovmod, nval, nrefused, bad);
    CHECK(nmod && !bad, "every module of %s reordered inside blocks, converted with and without the pass, and valid with it where valid without", dir);
}

// The triangle fixture reads a payload. In its generated entry point the arena loads are the task search, the final offset and the payload copy.
// A taskless draw has no offsets, and a short payload has no words past its end. Selecting zero after a load still reads a live output slot.
static void t_task_reads(const uint32_t *w, size_t n, int direct) {
    uint32_t entry = 0, arena = 0, fn = 0, task = 0, use = 0, task_end = 0, copy_end = 0;
    int search = 0, copy = 0, unguarded = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        uint32_t op = p[0] & 0xffff;
        if (op == 15) entry = p[2];   // OpEntryPoint
        if (op == 71 && p[2] == 33 && p[3] == VKA_MEMU_ARENA_BINDING) arena = p[1];
        if (op == 54) fn = p[2];
        if (!entry || fn != entry) continue;
        if (op == 171 && !task) task = p[2];   // first OpINotEqual: (flags & TASK) != 0
        if (op == 167 && p[3] == task) use = p[2];   // OpLogicalAnd: has a task and i < payload words
        if (op == 250 && p[1] == task) task_end = p[3];   // OpBranchConditional: false edge
        if (op == 250 && p[1] == use) copy_end = p[3];
        if (op == 248 && p[1] == task_end) task_end = 0;
        if (op == 248 && p[1] == copy_end) copy_end = 0;
        if (op == 65 && p[3] == arena) {   // OpAccessChain
            if (task_end) search++;
            else if (copy_end) copy++;
            else unguarded++;
        }
    }
    CHECK(search == 18 && (direct ? copy == 0 : copy > 0) && !unguarded, "mesh arena reads: %d in task lookup, %d in payload range, %d unguarded", search, copy, unguarded);
}

static void t_recording(void) {
    for (int task = MEMU_NONE; task <= MEMU_SETS_FAILED; task++) {
        for (int mesh = MEMU_NONE; mesh <= MEMU_SETS_FAILED; mesh++) {
            CHECK(!memu_draw_ready(0, task, 1, 1, mesh), "missing setup");
            CHECK(!memu_draw_ready(1, task, 0, 1, mesh), "missing distribution");
            CHECK(memu_draw_ready(1, task, 1, 1, mesh) == (task == MEMU_RECORDED && mesh == MEMU_RECORDED), "task %d mesh %d", task, mesh);
            CHECK(memu_draw_ready(1, task, 0, 0, mesh) == (mesh == MEMU_RECORDED), "direct mesh %d", mesh);
        }
    }
    // Holes at either end and in the middle. Each remaining record keeps its original index.
    for (unsigned mask = 0; mask < 256; mask++) {
        uint8_t missing[8]; unsigned seen = 0;
        for (int i = 0; i < 8; i++) missing[i] = (mask >> i) & 1;
        for (int first = 0; first < 8;) {
            int n = memu_dist_range(missing, 8, &first);
            if (!n) break;
            CHECK(first + n <= 8, "distribution range past end");
            for (int j = 0; j < n; j++) seen |= 1u << (first + j);
            first += n;
        }
        CHECK(seen == (255u ^ mask), "distribution mask %#x drew %#x", mask, seen);
    }
}

// The built-in PrimitiveId a mesh program writes: nothing of it where the pixel shader does not read it, else stored per primitive and handed on as a flat value at a
// location neither uses, which the pixel shader reads in the built-in's place
static void t_pid(void) {
    char err[256]; vka_memu_layout L, P; size_t n, pn, on; const size_t mn = sizeof MEMU_MESH_PID / 4, fn = sizeof MEMU_FS_PID / 4;
    CHECK(vka_memu_layout_of(MEMU_MESH_PID, mn, &L, err, sizeof err) && L.pid == 1 && L.indexed && L.pw == 3 && vka_memu_vs_locs(&L) == 0x1, "mesh of a primitive ID: indexed as read (%s)", err);
    CHECK(vka_memu_pid_loc(&L, 0x1, 32) == 1 && vka_memu_pid_loc(&L, 0x6, 32) == 3 && vka_memu_pid_loc(&L, 0xfffffffeu, 32) == -1 && vka_memu_pid_loc(&L, 0x1, 1) == -1,
          "the location: the lowest neither uses, within the device's");
    P = L; vka_memu_layout_pid(&P, 1, 0);
    CHECK(P.pid == 2 && !P.indexed && P.pw == 4 && vka_memu_vs_locs(&P) == 0x3, "stored: expanded, 4 words a primitive, location 1 written");
    uint32_t rec[32] = {0}; vka_memu_rec_mesh(&P, rec);
    CHECK(rec[VKA_MEMU_R_PSTRIDE] == 32 * 8 + 64 * 4 && rec[VKA_MEMU_R_DRAWV] == 192 && (rec[VKA_MEMU_R_FLAGS] & VKA_MEMU_F_INTERLEAVED), "its record words");
    P = L; P.pid = 0; vka_memu_layout_pid(&P, 1, 0); CHECK(!P.pid && P.indexed && P.pw == 3, "a layout without one stays as it is");
    uint32_t *a = vka_memu_cs(MEMU_MESH_PID, mn, 0, &n, err, sizeof err), *b = vka_memu_cs(MEMU_MESH_PID, mn, VKA_MEMU_FORM_PID, &pn, err, sizeof err);
    CHECK(a && b && count_op(b, pn, 62) == count_op(a, n, 62) + 2, "the two ID stores are in the stored form alone");
    free(a); free(b);
    a = vka_memu_cs(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, 0, &n, err, sizeof err); b = vka_memu_cs(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, VKA_MEMU_FORM_PID, &pn, err, sizeof err);
    CHECK(a && b && n == pn && !memcmp(a, b, n * 4), "a mesh module without one: the same words either way");
    free(a); free(b);
    CHECK(vka_memu_layout_of(MEMU_MESH_PTS, sizeof MEMU_MESH_PTS / 4, &P, err, sizeof err), "points"); P.pid = 1;   // (next to a cull word and a per-primitive location)
    for (int k = 0; k < 2; k++) {
        vka_memu_layout Q = k ? P : L; vka_memu_layout_pid(&Q, vka_memu_pid_loc(&Q, 0x1, 32), k);
        uint32_t *v = vka_memu_vs(&Q, k, &on, err, sizeof err);
        CHECK(v && count_dec(v, on, 14) == 1 && count_dec(v, on, 30) == 2 && validate(v, on, "pid_vs"), "vertex shader of a primitive ID as %s (%s)", k ? "a uint" : "an int", err);
        free(v);
    }
    // the pixel shader
    CHECK(vka_memu_fs_pid_in(MEMU_FS_PID, fn) == 1 && vka_memu_fs_pid_in(MEMU_FS_PRIM, sizeof MEMU_FS_PRIM / 4) == 0 && vka_memu_fs_pid_in(MEMU_MESH_PID, mn) == -1, "who reads one: an int, none, no pixel shader");
    CHECK(!vka_memu_fs_pid(MEMU_FS_PID, fn, 1, &on, err, sizeof err) && err[0], "still per primitive: refused");
    CHECK(!vka_memu_fs_pid(MEMU_FS_PRIM, sizeof MEMU_FS_PRIM / 4, 1, &on, err, sizeof err) && err[0], "nothing to move: refused");
    uint32_t *f = vka_memu_fs_flat(MEMU_FS_PID, fn, &n, err, sizeof err), *o = f ? vka_memu_fs_pid(f, n, 1, &on, err, sizeof err) : NULL; uint64_t in = 0;
    CHECK(o, "pixel shader of a primitive ID moved (%s)", err); if (!o) { free(f); return; }
    int geo = 0; for (size_t i = 5; i < on; i += o[i] >> 16) geo |= (o[i] & 0xffff) == 17 && o[i + 1] == 2;
    CHECK(count_dec(o, on, 11) == 0 && count_dec(o, on, 14) == 1 && count_dec(o, on, 30) == 3 && !geo && on == n - 2, "location 1 and Flat in the built-in's place, Geometry gone");
    CHECK(vka_memu_fs_input_locs(o, on, &in) && in == 0x3 && vka_memu_fs_pid_in(o, on) == 0 && validate(o, on, "fs_pid"), "it reads locations 0 and 1, valid");
    free(o);
    for (size_t i = 5; i < n; i += f[i] >> 16) {   // as a uint (the module's only integer type), its Flat made RelaxedPrecision
        if ((f[i] & 0xffff) == 21) f[i + 3] = 0;
        if ((f[i] & 0xffff) == 71 && f[i + 2] == 14) f[i + 2] = 0;
    }
    o = vka_memu_fs_pid(f, n, 5, &on, err, sizeof err);
    CHECK(vka_memu_fs_pid_in(f, n) == 2 && o && count_dec(o, on, 14) == 1, "a uint ID not decorated Flat gets it");
    free(o); free(f);
}

int main(void) {
    setenv("DM_VK_MEMU_TASK_GUARD", "1", 1);
    g_val = system("spirv-val --version >/dev/null 2>&1") == 0;
    t_recording();
    t_order();
    t_size();
    t_feeds();
    t_pid();
    t_sink();
    char err[256]; vka_memu_layout L; size_t on;
    if (vka_memu_layout_of(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, &L, err, sizeof err)) t_vaddr(&L, "mesh_tri");
    if (vka_memu_layout_of(MEMU_MESH_PTS, sizeof MEMU_MESH_PTS / 4, &L, err, sizeof err)) t_vaddr(&L, "mesh_pts");
    // The layouts
    CHECK(vka_memu_layout_of(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, &L, err, sizeof err), "triangle mesh layout (%s)", err);
    CHECK(!L.task && L.max_v == 64 && L.max_p == 126 && !L.points && L.nvloc == 2 && L.vloc[0] == 0 && L.vloc[1] == 2 && !L.nploc && L.vw == 12 && L.indexed && L.payload_words == 8 && L.threads == 32,
          "triangle mesh: 64 / 126, locations 0 and 2, 12 words a vertex, indexed, 8 payload words (v %u p %u n %d vw %u idx %d pl %u)", L.max_v, L.max_p, L.nvloc, L.vw, L.indexed, L.payload_words);
    uint32_t rec[32] = {0}; vka_memu_rec_mesh(&L, rec);
    CHECK(rec[VKA_MEMU_R_VSTRIDE] == 64 * 12 && rec[VKA_MEMU_R_PSTRIDE] == 126 * 3 && rec[VKA_MEMU_R_DRAWV] == 378 && (rec[VKA_MEMU_R_FLAGS] & VKA_MEMU_F_INDEXED), "indexed record words");
    CHECK(vka_memu_layout_of(MEMU_MESH_PTS, sizeof MEMU_MESH_PTS / 4, &L, err, sizeof err), "points mesh layout (%s)", err);
    CHECK(L.points && L.point_size && L.cull && L.nploc == 1 && L.ploc[0] == 1 && !L.nvloc && L.vw == 5 && L.pw == 6 && !L.indexed && !L.payload_words,
          "points mesh: point size, cull, per-primitive location 1, 5 words a vertex, 6 a point, expanded (vw %u pw %u)", L.vw, L.pw);
    memset(rec, 0, sizeof rec); vka_memu_rec_mesh(&L, rec);
    CHECK(rec[VKA_MEMU_R_VSTRIDE] == 32 * 5 + 32 * 6 && rec[VKA_MEMU_R_VSTRIDE] == rec[VKA_MEMU_R_PSTRIDE] && rec[VKA_MEMU_R_DRAWV] == 32 && (rec[VKA_MEMU_R_FLAGS] & VKA_MEMU_F_INTERLEAVED), "interleaved record words");
    CHECK(vka_memu_layout_of(MEMU_TASK, sizeof MEMU_TASK / 4, &L, err, sizeof err) && L.task && L.payload_words == 8, "task layout (%s)", err);
    CHECK(!vka_memu_layout_of(MEMU_FS_PRIM, sizeof MEMU_FS_PRIM / 4, &L, err, sizeof err), "a pixel shader is no task or mesh module");
    // The conversions
    convert(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, 0, "mesh_tri", &L);
    convert(MEMU_MESH_PTS, sizeof MEMU_MESH_PTS / 4, 0, "mesh_pts", &L);
    convert(MEMU_TASK, sizeof MEMU_TASK / 4, 0, "task", &L);
    convert(MEMU_MESH_PID, sizeof MEMU_MESH_PID / 4, 0, "mesh_pid", &L);
    {   // Elect lane three instead of zero. The conversion must preserve the election and the other payload writes.
        uint32_t task[sizeof MEMU_TASK / 4], three = 0, eq = 0;
        memcpy(task, MEMU_TASK, sizeof task);
        for (size_t i = 5; i < sizeof task / 4; i += task[i] >> 16) {
            if ((task[i] & 0xffff) == 43 && task[i + 3] == 3) three = task[i + 2];
            if ((task[i] & 0xffff) == 170) { task[i + 4] = three; eq = task[i + 2]; break; }
        }
        size_t n = 0;
        uint32_t *cs = vka_memu_cs(task, sizeof task / 4, 0, &n, err, sizeof err);
        CHECK(cs && three && eq && validate(cs, n, "task_count"), "nonzero task publisher (%s)", err);
        if (cs) {
            uint32_t ptr = 0, scope = 0, sem = 0, index = 0, wg = 0;
            int elected = 0, one = 0, relaxed = 0, local = 0;
            for (size_t i = 5; i < n; i += cs[i] >> 16) {
                if ((cs[i] & 0xffff) == 228) { ptr = cs[i + 1]; scope = cs[i + 2]; sem = cs[i + 3]; }
                if ((cs[i] & 0xffff) == 170 && cs[i + 2] == eq && cs[i + 4] == three) elected++;
            }
            for (size_t i = 5; i < n; i += cs[i] >> 16)
                if ((cs[i] & 0xffff) == 65 && cs[i + 2] == ptr) { wg = cs[i + 3]; index = cs[i + 4]; }
            for (size_t i = 5; i < n; i += cs[i] >> 16) {
                if ((cs[i] & 0xffff) == 59 && cs[i + 2] == wg) CHECK(cs[i + 3] == 4, "count in Workgroup storage");
                if ((cs[i] & 0xffff) != 43) continue;
                one += cs[i + 2] == index && cs[i + 3] == 1;
                local += cs[i + 2] == scope && cs[i + 3] == 2;
                relaxed += cs[i + 2] == sem && cs[i + 3] == 0;
            }
            CHECK(elected && wg && one && local && relaxed && count_op(cs, n, 228) == 1, "one relaxed workgroup atomic to payload[1]");
            CHECK(count_op(cs, n, 62) >= 2 && count_op(cs, n, 224) == 2, "retain ordinary stores and both task barriers");
            free(cs);
        }
    }
    {   // the task module's own storage buffer at set 0 binding VKA_MEMU_OCC_BINDING (an occlusion edit's pyramid) is kept as it is: decorated, a StorageBuffer variable, in
        // the entry point's interface (SPIR-V 1.4)
        size_t n; uint32_t *o = vka_memu_cs(MEMU_TASK, sizeof MEMU_TASK / 4, 0, &n, err, sizeof err);
        uint32_t var = 0; int set0 = 0, sb = 0, ifc = 0;
        for (size_t i = 5; o && i < n; i += o[i] >> 16) if ((o[i] & 0xffff) == 71 && o[i + 2] == 33 && o[i + 3] == VKA_MEMU_OCC_BINDING) var = o[i + 1];
        for (size_t i = 5; o && var && i < n; i += o[i] >> 16) {
            uint32_t op = o[i] & 0xffff, len = o[i] >> 16;
            if (op == 71 && o[i + 1] == var && o[i + 2] == 34 && o[i + 3] == 0) set0 = 1;
            if (op == 59 && o[i + 2] == var && o[i + 3] == 12) sb = 1;
            if (op == 15) for (uint32_t k = 3 + (uint32_t)strlen((const char *)(o + i + 3)) / 4 + 1; k < len; k++) ifc |= o[i + k] == var;
        }
        CHECK(var && set0 && sb && ifc, "converted task module: its set 0 binding %d storage buffer kept, in the interface (var %u set %d storage %d interface %d)", VKA_MEMU_OCC_BINDING, var, set0, sb, ifc);
        free(o);
    }
    {   // the converted triangle mesh stores every word of its outputs into the arena: 4 (position) + 1 (z again) + 4 (location 0) + 1 (location 2's component) + 3 (indices)
        const char *env = getenv("DM_VK_MESH_PAYLOAD_DIRECT");
        char *saved = env ? strdup(env) : NULL;
        unsetenv("DM_VK_MESH_PAYLOAD_DIRECT");
        size_t n; uint32_t *o = vka_memu_cs(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, 0, &n, err, sizeof err);
        CHECK(o && count_op(o, n, 62) >= 13, "13 word stores into the arena at least (%d stores)", o ? count_op(o, n, 62) : -1);
        if (o) t_task_reads(o, n, 0);
        int bind = 0; for (size_t i = 5; o && i < n; i += o[i] >> 16) if ((o[i] & 0xffff) == 71 && o[i + 2] == 33 && (o[i + 3] == VKA_MEMU_ARENA_BINDING || o[i + 3] == VKA_MEMU_REC_BINDING || o[i + 3] == VKA_MEMU_CTL_BINDING)) bind++;
        CHECK(bind == 3, "the arena, the records and the control words bound at VKA_MEMU_ARENA_BINDING / _REC_BINDING / _CTL_BINDING");
        CHECK(o && count_op(o, n, 234) == 1, "one OpAtomicIAdd: the workgroup count of the statistics (%d)", o ? count_op(o, n, 234) : -1);
        {   // added once a draw (its first workgroup), the draw's count: the atomic's value is no constant (a constant 1 would be once a workgroup)
            int one = 0; for (size_t i = 5; o && i < n; i += o[i] >> 16) if ((o[i] & 0xffff) == 234) { uint32_t v = o[i + 6]; for (size_t j = 5; j < i; j += o[j] >> 16) one |= (o[j] & 0xffff) == 43 && o[j + 2] == v; }
            CHECK(!one, "the workgroup count adds the draw's workgroups, not 1 a workgroup");
        }
        // the search: 17 steps, each one a selection on the tasks left (DM_VK_MESH_EMU_SEARCH), so at least 17 more merges than the task module's own
        CHECK(o && count_op(o, n, 247) >= 17, "the search's 17 guarded steps (%d selection merges)", o ? count_op(o, n, 247) : -1);
        int shl0 = o ? count_op(o, n, 196) : -1;
        size_t n1; uint32_t *o1 = vka_memu_cs(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, 1, &n1, err, sizeof err);
        CHECK(o1 && count_op(o1, n1, 196) == shl0 + 1 && count_op(o1, n1, 62) == count_op(o, n, 62), "component-major: the index bias shifted (vka_memu_vindex), as many stores");
        free(o1);
        // The guard is fixed at first conversion. Direct payload reads bypass the copy loop.
        setenv("DM_VK_MEMU_TASK_GUARD", "0", 1);
        setenv("DM_VK_MESH_PAYLOAD_DIRECT", "1", 1);
        o1 = vka_memu_cs(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, 0, &n1, err, sizeof err);
        CHECK(o1 && validate(o1, n1, "tri_direct"), "direct mesh payload valid (%s)", err);
        if (o1) t_task_reads(o1, n1, 1);
        free(o1);
        setenv("DM_VK_MEMU_TASK_GUARD", "1", 1);
        if (saved) setenv("DM_VK_MESH_PAYLOAD_DIRECT", saved, 1);
        else unsetenv("DM_VK_MESH_PAYLOAD_DIRECT");
        free(saved);
        // position invariance: each floating-point result NoContraction, once (the fixture's OpFMul, and its OpFAdd that already was)
        CHECK(o && count_dec(o, n, 42) == 2, "the OpFMul and the OpFAdd NoContraction, each once (%d)", o ? count_dec(o, n, 42) : -1);
        free(o);
    }
    {   // the pixel shader made flat
        uint32_t *o = vka_memu_fs_flat(MEMU_FS_PRIM, sizeof MEMU_FS_PRIM / 4, &on, err, sizeof err);
        CHECK(o && count_dec(o, on, 5271) == 0 && count_dec(o, on, 14) == 1 && count_op(o, on, 10) == 0, "per-primitive input made flat, the extension dropped (%s)", err);
        if (o) CHECK(validate(o, on, "fs_flat"), "flat pixel shader valid");
        free(o);
        o = vka_memu_fs_flat(MEMU_MESH_TRI, sizeof MEMU_MESH_TRI / 4, &on, err, sizeof err);
        CHECK(!o && !err[0], "a module without per-primitive inputs: nothing to do");
    }
    // A real library (DM_VK_MEMU_LIB)
    const char *lp = getenv("DM_VK_MEMU_LIB"); g_out = getenv("DM_VK_MEMU_OUT");
    if (lp) {
        vka_shlib S; CHECK(vka_shlib_open(&S, lp, NULL, NULL, NULL, NULL, err, sizeof err), "%s: %s", lp, err);
        int nt = 0, nm = 0, nf = 0, bad = 0, refused = 0, nidx = 0, npts = 0, nprim = 0, nmpid = 0, npid = 0;
        for (uint32_t i = 0; S.h && i < S.h->entry_count; i++) {
            const dmsh_vk_entry *e = &S.ent[i];
            int ts = e->stage == DMSH_VK_STAGE_TS, ms = e->stage == DMSH_VK_STAGE_MS, fs = e->stage == DMSH_VK_STAGE_FS && (e->flags & DMSH_VK_F_MESH_PRIM);
            if (!ts && !ms && !fs) continue;
            const dmsh_vk_module *m = vka_shlib_module(&S, e, DMSH_VK_MOD_BASE); if (!m) continue;
            size_t nb; uint32_t *w = vka_shlib_spirv(&S, m, &nb, err, sizeof err); if (!w) { bad++; continue; }
            char tag[64]; snprintf(tag, sizeof tag, "%s_%016llx", ts ? "ts" : ms ? "ms" : "fs", (unsigned long long)e->key);
            if (fs) { nf++; uint32_t *o = vka_memu_fs_flat(w, nb / 4, &on, err, sizeof err); if (!o || !validate(o, on, tag)) { bad++; if (!o) printf("  %s: %s\n", tag, err); } if (o) { dump(tag, "in", w, nb / 4); dump(tag, "flat", o, on); }
                size_t pn; uint32_t *p = o && vka_memu_fs_pid_in(o, on) ? vka_memu_fs_pid(o, on, 30, &pn, err, sizeof err) : NULL;
                if (p) { npid++; if (!validate(p, pn, tag)) bad++; } else if (o && vka_memu_fs_pid_in(o, on)) { bad++; printf("  %s: %s\n", tag, err); }
                free(p); free(o); }
            else {
                for (int gl = 0; gl < 2; gl++) {
                    if (gl && !(e->flags & DMSH_VK_F_GL_DEPTH)) break;
                    char t2[80]; snprintf(t2, sizeof t2, "%s_gl%d", tag, gl);
                    vka_memu_layout L2; char e2[256];
                    if (!vka_memu_layout_of(w, nb / 4, &L2, e2, sizeof e2)) { refused++; if (refused <= 8) printf("  %s refused: %s\n", tag, e2); break; }
                    if (!gl) { if (ts) nt++; else { nm++; nidx += L2.indexed; npts += L2.points; nprim += L2.nploc > 0; nmpid += L2.pid; } }
                    if (!convert(w, nb / 4, gl, gl ? t2 : tag, &L2)) bad++;
                    if (!gl && ms) t_vaddr(&L2, tag);
                }
            }
            free(w);
        }
        printf("t_android_memu: %s: %d task and %d mesh modules converted (%d indexed, %d points, %d with per-primitive values, %d with a primitive ID), %d pixel shaders made flat (%d read a primitive ID); %d refused, %d failed\n",
               lp, nt, nm, nidx, npts, nprim, nmpid, nf, npid, refused, bad);
        CHECK(!bad, "every module of the library converts and validates");
        vka_shlib_close(&S);
    }
    const char *md = getenv("DM_VK_MEMU_MODS");   // (after DM_VK_MEMU_LIB, which also reads DM_VK_MEMU_OUT)
    if (md) t_sink_mods(md);
    printf("t_android_memu: %s%s\n", g_fail ? "FAILED" : "ok", g_val ? "" : " (no spirv-val: structure only)");
    return g_fail ? 1 : 0;
}
