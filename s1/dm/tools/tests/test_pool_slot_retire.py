"""The texture pool's slots when an image goes: both engines' own code (vka_tex.c, cut out) with a GPU that lags behind. No slot may hold a view that is destroyed before
the submissions recorded after it are done: a shader reads any slot of the pool by a handle from memory, and the host cannot see which."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
PRELUDE = r'''
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VKA_ENV(n, d) (!strcmp(n, "DM_VK_POOL_SLOT_RETIRE") ? RETIRE : (d))
#define VLOG(...) ((void)0)
#define VRED_ONCE(...) ((void)0)
#define NVN_TEXTURE_FLAGS_IMAGE 0
#define DEV(x) x
typedef uint64_t VkImage, VkImageView, VkSampler, VkDescriptorSet, VkCommandBuffer; typedef int VkFormat;
enum { VK_NULL_HANDLE = 0, VK_FORMAT_UNDEFINED = 0, VK_IMAGE_LAYOUT_GENERAL = 1, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
       VK_IMAGE_USAGE_STORAGE_BIT = 8 };
typedef struct { VkSampler sampler; VkImageView imageView; int imageLayout; } VkDescriptorImageInfo;
typedef struct { int sType; const void *pNext; VkDescriptorSet dstSet; uint32_t dstBinding, dstArrayElement, descriptorCount; int descriptorType; const VkDescriptorImageInfo *pImageInfo; } VkWriteDescriptorSet;
typedef struct pool_s { uint64_t gen; } pool_t;
typedef struct { uint64_t serial; void *mem; pool_t *pool; struct { int flags, target, format; } d; } tex_t;
typedef struct { int set_target, target, set_format, format; } view_t;
typedef struct { tex_t t; view_t v; uint8_t has_v, img; uint64_t pgen; } treg_ent;
struct vka_mem { uint64_t size; int z; };
typedef struct vka_img { int refs, holds, nkids, idl, cpu_dirty, gpu_owned, usage, rsc, rw_pend, track, pdead, soft; uint64_t serial, last_fence, last_frame, linger, bytes; void *mem, *vpool, *views; const void *pool;
    struct vka_img *par, *zold, *hnext; uint64_t hfence; uint32_t smap_n, slots, kheld; VkImage img; struct vka_mem m; int fl; } vka_img;
#define VKA_SMAP_IM vka_img
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
#include "vka_smap.h"
#include "vka_treg.h"
#include "vka_poolslot.h"
enum { NV = 1 << 20, N = 400 };
static vksm g_smap; static vka_img *g_live[4096], *g_linger[64]; static int g_nlive, g_nlinger, DRIVER;
static struct { int driver_id; } V; enum { VK_DRIVER_ID_MESA_RADV = 1, VK_DRIVER_ID_SAMSUNG_PROPRIETARY = 2 };
static _Atomic uint64_t g_tgen; static VkDescriptorSet g_set = 1;
static uint32_t g_ntex_slots = N, g_nimg_slots = N; static uint8_t *g_pfb_st; static uint64_t g_pfb_made, g_pfb_made_b, g_pfb_again; enum { PFB_WANT = 1, PFB_NULL = 2, PFB_MADE = 4, PFB_READ = 8 };
enum { ZERO = 1, DMSH_VK_DIM_ARRAY = 16, DMSH_VK_DIM_UINT = 32, DMSH_VK_DIM_SINT = 64, NVN_TEXTURE_TARGET_3D = 100, NVN_TEXTURE_TARGET_CUBEMAP, NVN_TEXTURE_TARGET_CUBEMAP_ARRAY, NVN_TEXTURE_TARGET_2D_ARRAY };
typedef struct { int kind; } vka_fmt; static int vka_fmt_of(int f, vka_fmt *o) { (void)f; o->kind = 0; return 1; }
static int no_ph; static VkImageView vka_placeholder_made(uint8_t dim) { (void)dim; return no_ph ? 0 : ZERO; }   // the 1x1 zero image; no_ph: it could not be made
static _Thread_local int t_no_wr_stamp, g_first_sampled;
// The GPU: fences reserved, recorded and done; what waits for a fence (vka_after); the slots of the pool set; the views destroyed
static uint64_t g_last, g_recorded_fence, g_done; static struct { uint64_t f; vka_img *im; } A[8192]; static int nA;
static VkImageView GPU[3][N]; static uint8_t dead[NV], idead[NV]; static VkImage vimg[NV], nexti; static VkImageView freev[NV]; static int nfree; static VkImageView nextv = 2;
static uint64_t vka_fence_last(void) { return g_last; }
static uint64_t vka_frame(void) { return g_last; }
static uint64_t vka_done(void) { return g_done; }
static VkImageView vw(const vka_img *im) { return (VkImageView)(uintptr_t)im->views; }
static VkImage newi(void) { if (++nexti == NV) abort(); return nexti; }
static void *newv(const vka_img *im) { VkImageView v = nfree ? freev[--nfree] : nextv++; if (nextv == NV) abort(); dead[v] = 0; vimg[v] = im->par ? im->par->img : im->img; return (void *)(uintptr_t)v; }   // the handle freed last comes back first, as drivers give them
static void img_destroy(void *a) { vka_img *im = a; if (im->zold) img_destroy(im->zold); if (!im->par) idead[im->img] = 1; if (vw(im)) { dead[vw(im)] = 1; freev[nfree++] = vw(im); } free(im); }
static void vka_after(uint64_t f, void (*fn)(void *), void *a) { if (f <= g_done) { fn(a); return; } if (nA == 8192) abort(); A[nA].f = f; A[nA++].im = a; }
static void complete(uint64_t f) { g_done = f; for (int i = 0; i < nA;) if (A[i].f <= f) { vka_img *im = A[i].im; A[i] = A[--nA]; img_destroy(im); } else i++; }
static uint64_t vto_retire_fence(uint64_t a, uint64_t b) { return a > b ? a : b; }
static smap_ent *map_get(uint64_t s) { return vksm_get(&g_smap, s); }
static void map_del(uint64_t s) { vksm_del(&g_smap, s); }
static void map_del_im(vka_img *im) { vksm_del_im(&g_smap, im); }
static void live_del(vka_img *im) { for (int i = 0; i < g_nlive; i++) if (g_live[i] == im) { g_live[i] = g_live[--g_nlive]; return; } }
static int nvn_pool_registration_live(const tex_t *t, uint64_t gen) { return t->pool->gen == gen; }
static void nvn_pool_use(int on) { (void)on; }
static int vka_rs_turns(void) { return 0; }
static void im_unhold_locked(vka_img *im);
static int KIDS; static vka_img *PARENT;
static vka_img *vka_tex_get(const tex_t *t, VkCommandBuffer cb) {   // the image of a texture, made at its first use
    (void)cb; smap_ent *e = map_get(t->serial); vka_img *im = e ? e->im : NULL;
    if (!im) { im = calloc(1, sizeof *im); im->refs = 1; im->serial = t->serial; im->mem = t->mem; im->pool = t->pool; im->usage = VK_IMAGE_USAGE_STORAGE_BIT; im->img = newi(); vksm_put(&g_smap, t->serial, im);
        if (KIDS && t->serial % 3 == 0) { if (!PARENT) { PARENT = calloc(1, sizeof *PARENT); PARENT->refs = 1; PARENT->img = newi(); } im->par = PARENT; PARENT->refs++; PARENT->nkids++; }   // an image over a level of another one (level_child)
        else g_live[g_nlive++] = im;
        im->views = newv(im); }
    im->last_fence = g_last; return im;
}
static void (*meanwhile)(void);   // what the game's threads do while write_tex has let the lock go
static VkImageView view_of(const treg_ent *e, vka_img *im, int a, int b, VkFormat c, int d, void *f) { if (meanwhile) meanwhile(); (void)e; (void)a; (void)b; (void)c; (void)d; (void)f; if (!im->views) im->views = newv(im); return vw(im); }
static void img_own(vka_img *im, VkCommandBuffer cb) { (void)im; (void)cb; }
static void img_storage_upgrade(vka_img *im, VkCommandBuffer cb, VkFormat f) { (void)im; (void)cb; (void)f; }
static VkFormat img_view_learn(const treg_ent *e, vka_img *im) { (void)e; (void)im; return 0; }
static int wbf_reg_writes(int a, int b) { (void)a; (void)b; return 0; } static int img_wb_kind(vka_img *im) { (void)im; return 0; } static void vka_img_written(vka_img *im) { (void)im; }
static void vka_qtrace(int k, ...) { (void)k; } enum { QT_SLOT };
// The last submission that used a slot's texture while the game had it, and the view it reads there. Zeros written before that submission is done are read by it
static struct { uint64_t f; VkImageView v; } USE[3][N]; static long early;
static void vkUpdate(uint64_t dev, uint32_t n, const VkWriteDescriptorSet *w, int c, void *p) { (void)dev; (void)c; (void)p; for (uint32_t i = 0; i < n; i++) { uint32_t b = w[i].dstBinding, k = w[i].dstArrayElement; VkImageView v = w[i].pImageInfo->imageView;
    if (v == ZERO && USE[b][k].f > g_done && USE[b][k].v == GPU[b][k]) early++;
    GPU[b][k] = v; } }
static struct { void (*vkUpdateDescriptorSets)(uint64_t, uint32_t, const VkWriteDescriptorSet *, int, void *); } vk = {vkUpdate};
#define VKDEV 0
static void wb_cancel_locked(vka_img *im) { (void)im; } static void rw_cancel_locked(vka_img *im, int d) { (void)im; (void)d; } static void bc_cancel_locked(vka_img *im) { (void)im; }
'''
MAIN = r'''
// A submission's start (vka_tex_prepare): the fence it will have, then the slots
static void prepare(uint64_t cb) {
    pthread_mutex_lock(&g_tmu); g_recorded_fence = vto_retire_fence(g_recorded_fence, ++g_last);
    TABLES
    pthread_mutex_unlock(&g_tmu);
}
// An image's VkImage swapped for another (img_own)
static void swap(vka_img *im) {
    vka_img *n = calloc(1, sizeof *n); n->img = newi();
SWAP
    (void)nid;
}
// The GPU runs what was recorded up to now: every slot any shader may read must hold a view that lives
static long bad;
static void gpu_reads(void) { for (int b = 0; b < 3; b += 2) for (int i = 0; i < N; i++) if (GPU[b][i] && (dead[GPU[b][i]] || idead[vimg[GPU[b][i]]])) bad++; }
// The memo and what the GPU has agree
static void agree(void) { for (int b = 0; b < 3; b += 2) for (uint32_t i = 1; i < N && i < g_sv[b].n; i++) if (g_sv[b].e[i].v && (VkImageView)(uintptr_t)g_sv[b].e[i].v != GPU[b][i]) { printf("slot %u of %d: the memo and the set differ\n", i, b); exit(2); }
    for (int b = 0; b < 3; b += 2) for (uint32_t i = 1; RETIRE && i < N && i < g_sv[b].n; i++) if (!g_sv[b].e[i].v && vkps_at(g_sv, i << 2 | (uint32_t)b) && !vkps_at(g_sv, i << 2 | (uint32_t)b)->full && GPU[b][i] > ZERO) { printf("slot %u of %d: written with zeros, but the set has a view\n", i, b); exit(2); } }
static void reg(int id, const tex_t *t, int img) { treg_ent *e = treg_add(id); e->t = *t; e->img = img; e->pgen = t->pool->gen; dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, TREG_GPU, id); }
static tex_t T[N];
static vka_img *LATER[4096]; static int nlater;   // images another texture object keeps for some submissions
static void uses(void) { for (int i = 1; i < N; i++) { smap_ent *e = T[i].serial ? map_get(T[i].serial) : NULL; int b = treg_lookup(i)->img ? 2 : 0; if (e && e->im && GPU[b][i] == vw(e->im)) { USE[b][i].f = g_last; USE[b][i].v = vw(e->im); } } }
static int fresh[12], nfresh;   // the textures registered since the last submission: their slots are the ones being written
static void game(void) { if (rand() % 6 || !nfresh) return; int id = fresh[rand() % nfresh]; if (!T[id].serial) return; smap_ent *e = map_get(T[id].serial); vka_img *im = e ? e->im : NULL; if (e) map_del(T[id].serial); if (im) unref_locked(im); T[id].serial = 0; }
int main(int argc, char **argv) {
    int mode = argc > 1 ? atoi(argv[1]) : 0, lag = argc > 2 ? atoi(argv[2]) : 3, ph_at = argc > 3 ? atoi(argv[3]) : 0; V.driver_id = 1; static pool_t P[8]; uint64_t serial = 0, gen = 0; int late_game = 0; srand(7); if (mode == 5) KIDS = 1;
    for (int i = 0; i < 8; i++) P[i].gen = ++gen;
    for (int step = 0; step < 3000; step++) {
        no_ph = step < ph_at;
        nfresh = 0; for (int k = 0; k < 12; k++) {   // the game registers textures and draws with some of them
            int id = 1 + rand() % (N - 1); if (T[id].serial) { if (rand() % 2) { pthread_mutex_lock(&g_tmu); vka_tex_get(&T[id], 0); dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, TREG_GPU, id); pthread_mutex_unlock(&g_tmu); } continue; }
            T[id] = (tex_t){.serial = ++serial, .mem = &T[id], .pool = &P[rand() % 8]}; fresh[nfresh++] = id; reg(id, &T[id], rand() % 4 == 0); vka_tex_get(&T[id], 0);
        }
        if (mode == 4) { mode = 0; late_game = 1; }
        if (late_game) meanwhile = game;
        prepare(0); meanwhile = NULL; agree(); gpu_reads(); uses();
        if (mode != 1) { int id = 1 + rand() % (N - 1); if (T[id].serial) { smap_ent *e = map_get(T[id].serial); vka_img *im = e ? e->im : NULL; if (e) map_del(T[id].serial); if (im) unref_locked(im); T[id].serial = 0; } }   // nvnTextureFinalize (mtl_tex_release)
        if (mode != 0 && mode != 5 && rand() % 20 == 0) {   // a match is left: a memory pool is finalized with its textures still registered
            pool_t *p = &P[rand() % 8]; vka_tex_drop_pool(p); for (int i = 1; i < N; i++) if (T[i].pool == p) T[i].serial = 0;
            p->gen = ++gen;
        }
        if (mode == 3 && rand() % 4 == 0 && g_nlive) { vka_img *im = g_live[rand() % g_nlive]; map_del_im(im); im->refs = 1; dirty_of(im); unref_locked(im); complete(g_last); }   // evicted with the GPU idle, and made again with the freed handle
        if (mode == 5) for (int k = 0; k < 4; k++) {   // an image swapped after its texture object went, another one (or a holder) keeping it; one swapped under its texture
            int j = 1 + rand() % (N - 1); smap_ent *e = T[j].serial ? map_get(T[j].serial) : NULL; vka_img *o = e ? e->im : NULL; if (!o || o->par) continue;
            if (rand() % 3 == 0) { swap(o); continue; }
            int held = rand() % 2; o->holds += held; map_del(T[j].serial); T[j].serial = 0; swap(o); if (held) im_unhold_locked(o); LATER[nlater++] = o; }
        while (nlater && rand() % 5) unref_locked(LATER[--nlater]);
        if (mode == 5 && PARENT && rand() % 8 == 0) {   // a parent's children finalized, then its VkImage swapped, or the parent let go too
            vka_img *q = PARENT; for (int i = 1; i < N; i++) { smap_ent *e = T[i].serial ? map_get(T[i].serial) : NULL; vka_img *c = e ? e->im : NULL; if (c && c->par == q) { map_del(T[i].serial); unref_locked(c); T[i].serial = 0; } }
            if (rand() % 2 && !q->nkids) swap(q); if (rand() % 2) { PARENT = NULL; unref_locked(q); } }
        if (g_last > (uint64_t)lag && g_last - lag > g_done && rand() % 3) { complete(g_last - lag); gpu_reads(); }   // (now and then several submissions are done at once)
    }
    // A texture that shaders read through the pool finalized and another registered with its ID: the next submission reads the new one, not zeros
    g_pfb_st = calloc(TREG_GPU, 1);
    for (int id = 1; id < N; id++) if (GPU[0][id] > ZERO && !treg_lookup(id)->img && T[id].serial && T[id].pool->gen == treg_lookup(id)->pgen && map_get(T[id].serial)) {
        vka_img *im = map_get(T[id].serial)->im; if (!im || GPU[0][id] != vw(im)) continue;
        im->last_frame = vka_frame(); g_pfb_st[id] |= PFB_READ; map_del(T[id].serial); unref_locked(im); T[id].serial = ++serial; reg(id, &T[id], 0); prepare(0); complete(g_last - 1);
        smap_ent *e = map_get(serial);
        if (RETIRE && (!e || !e->im || GPU[0][id] != vw(e->im))) { printf("ID %d reads zeros\n", id); return 3; }
        break;
    }
    if (ph_at && ph_at < 3000) for (vka_img *h = g_held; h; h = h->hnext) if (h->hfence + 64 < g_done && !h->kheld) { printf("an image is kept for good\n"); return 4; }
    printf("%ld %ld\n", bad, early); return 0;
}
'''


def cut(s, a, b='\n}\n'):
    i = s.index(a)
    return s[i:s.index(b, i) + len(b)]


def program(engine):
    s = (REPO / 'dm/gfx' / engine / 'vka_tex.c').read_text(encoding='utf-8')
    un = cut(s, 'static void unref_locked(vka_img *im) {')
    # what else an image leaves when it goes is not this test's
    head, tail = un.split('    map_del_im(im);\n', 1)
    ret = tail[tail.index('    uint64_t f = vto_retire_fence('):].split('\n', 1)[0] + '\n'
    par = tail[tail.index('    if (im->par) {'):tail.index('    if (im->cpu_dirty)')]
    let = tail[tail.rindex('    img_let(im, f);'):]
    un = 'static void unref_locked(vka_img *im) {\n    if (--im->refs) return;\n    map_del_im(im);\n' + ret + par + '    live_del(im);\n' + let
    drop = cut(s, 'void vka_tex_drop_pool(const void *pool) {')
    drop = '\n'.join(l for l in drop.split('\n') if 'g_ifam' not in l)
    slots = s[s.index('static vkps g_sv[3];'):]
    slots = slots[:slots.index('\n}\n', slots.rindex('static int slot_put_locked(', 0, slots.index('static VkImageView '))) + 3]
    tables = s[s.index('    held_poll_locked();   // 3DECKER-NX'):]
    tables = tables[:tables.index('\n', tables.index('slots_null_locked();')) + 1] + '    if (nw) vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL);\n'
    decl = (next(l for l in s.split('\n') if l.startswith('static VkImageView g_null_view')) + '\n'
            'static void unref_locked(vka_img *im); static void img_let(vka_img *im, uint64_t f); static int slot_retire(void);\n'
            'static int *g_tdirty, g_ntd, g_tdcap; static uint8_t *g_tdflag;\n')
    rest = (decl + cut(s, 'static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id) {') + un + drop + cut(s, 'static int treg_dead(int id, const treg_ent *e) {') +
            slots + cut(s, 'static inline void im_unhold_locked(vka_img *im) {').replace('static inline', 'static') + cut(s, 'static unsigned redirty_ids(vka_img *im) {') + cut(s, 'static void write_tex(int id,') +
            'static void dirty_of(vka_img *im) { for (int i = 1; i < N; i++) if (treg_lookup(i)->t.serial == im->serial) dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, TREG_GPU, i); }\n')
    own = cut(s, 'static int img_own(vka_img *im, VkCommandBuffer cb) {')
    own = own[own.index('    VkImage oi = im->img;'):]
    own = own[:own.index('\n', own.index('    unsigned nid = redirty_ids(im);')) + 1].replace('vka_imem om', 'struct vka_mem om')
    return (PRELUDE + rest + MAIN.replace('TABLES', tables).replace('SWAP', own)).replace('V.dev', '0')


class PoolSlotRetire(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = shutil.which('cc') or shutil.which('gcc')
        if not cls.cc:
            raise unittest.SkipTest('needs a C compiler')

    # per mode: slots read through a view that is destroyed, and slots written with zeros while a submission that uses their texture is not done
    def stale(self, engine, retire, lag=3, ph=0):
        with tempfile.TemporaryDirectory() as tmp:
            c, x = Path(tmp) / 't.c', Path(tmp) / 't'
            c.write_text(program(engine), encoding='utf-8', newline='')
            b = subprocess.run([self.cc, '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-pthread', f'-DRETIRE={retire}', '-I', str(REPO / 'dm/gfx' / engine), str(c), '-o', str(x)],
                               capture_output=True, text=True)
            self.assertEqual(b.returncode, 0, b.stderr[:6000])
            out = []
            for mode in '012345':   # a texture object finalized, a pool finalized, both, images made again with a freed handle, textures finalized by another thread while the slots are being written, and images swapped, with level children
                r = subprocess.run([str(x), mode, str(lag), str(ph)], capture_output=True, text=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr[:4000])
                out.append(tuple(int(v) for v in r.stdout.split()))
            return out

    def test_no_slot_keeps_a_freed_view_or_loses_one_in_use(self):
        for engine in ('vk_android_mali',):
            with self.subTest(engine):
                for lag in (1, 3, 6):
                    self.assertEqual(self.stale(engine, 1, lag), [(0, 0)] * 6, f'a GPU {lag} submissions behind')
                self.assertTrue(all(n > 100 and not e for n, e in self.stale(engine, 0)), 'the test does not show the fault with the switch off')

    def test_a_placeholder_that_cannot_be_made(self):
        # not for the first 1500 submissions, and never: the image stays, with the views its slots name, until zeros can take their place
        for engine in ('vk_android_mali',):
            for ph in (1500, 3000):
                with self.subTest(engine, ph=ph): self.assertEqual(self.stale(engine, 1, 3, ph), [(0, 0)] * 6)


if __name__ == '__main__':
    unittest.main()
