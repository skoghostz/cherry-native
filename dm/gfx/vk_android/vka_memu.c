// SPDX-FileCopyrightText: Copyright 2026 Hokkaido contributors (the compute mesh emulation: pavelgajdo/Hokkaido #569 per-submission arena, #642 descriptor budget)
// SPDX-FileCopyrightText: Copyright 2026 Banana Native (this port)
// SPDX-License-Identifier: GPL-3.0-or-later
//
// NVN2 task and mesh draws through compute (docs/reference/rendering.md "Mesh draws through compute"), the Vulkan side that is not a draw: each task / mesh shader's
// compute form and vertex shader (made from the library's own modules by vka_memu_spv.c, as derived shaders with keys of their own, so the pipeline cache and the
// prewarm list keep them), the arena the converted modules write into (device-local, one per submission in flight, grown when a submission asked for more), and the
// helper passes (memu/memu_setup.comp, memu/memu_dist.comp). The batches of a pass's draws are vka_draw.c's (vka_memu_draw.inc); the look-ahead that finds them is
// vka_exec.c's memu_scan. GPL-3.0-or-later: see vka_memu_abi.h.
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_memu.h"
#include "vka_memu_abi.h"
#include "vka_memu_size.h"
#include "vka_memu_helpers_spv.h"
#include "vka_spvpatch.h"
#include "vka_spv_wg32.h"   // MIT (DroidPlay Core #557)
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

uint64_t vka_memu_n_batches, vka_memu_n_draws, vka_memu_n_splits, vka_memu_n_skip;
extern uint64_t vka_memu_n_cross, vka_memu_n_dropped, vka_memu_n_nbar, vka_memu_n_cond, vka_memu_n_cskip, vka_memu_n_soa, vka_memu_n_soa_no, vka_memu_n_vcut;   // vka_memu_draw.inc
static uint64_t g_wg_mesh, g_wg_task, g_words;   // what the finished submissions ran and handed out (harvest): mesh and task workgroups, arena words (the statistics)
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
uint64_t vka_frame(void);   // vka_exec.c
static const char *stage_name(int st) { return st == DMSH_VK_STAGE_TS ? "task" : "mesh"; }

// ---------- Shaders ----------
static VkShaderModule make_module(const uint32_t *w, size_t n) {
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n * 4, .pCode = w};
    VkShaderModule m = VK_NULL_HANDLE; if (vk.vkCreateShaderModule(V.dev, &ci, NULL, &m)) m = VK_NULL_HANDLE;
    return m;
}
static void memu_describe(vka_shader *s, vka_memu_sh *d, char *err, size_t errlen) {
    size_t nb = 0;
    uint32_t *w = vka_shader_memu_words(s, &nb, err, errlen);
    if (w && vka_memu_layout_of(w, nb / 4, &d->L, err, errlen)) {
        d->state = 1;
        // The storage buffers its stage binds and the emulation's two, within the device's limit for one compute stage (Hokkaido #642). And its workgroup
        for (unsigned i = 0; i < s->e->bind_count; i++) if (s->b[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) d->nsb += s->b[i].count ? s->b[i].count : 1;
        d->nsb += d->L.task ? 4 : 3;   // (a task shader's also the occlusion test's buffer, VKA_MEMU_OCC_BINDING)
        if (d->nsb > V.props.limits.maxPerStageDescriptorStorageBuffers) { snprintf(err, errlen, "%u storage buffers with the arena, the records and the control words, the device's compute stage takes %u", d->nsb, V.props.limits.maxPerStageDescriptorStorageBuffers); d->state = -1; }
        if (d->L.threads > V.props.limits.maxComputeWorkGroupInvocations) { snprintf(err, errlen, "a workgroup of %u invocations", d->L.threads); d->state = -1; }
        for (int o = 0; o < 2; o++) { memset(&d->ve[o], 0, sizeof d->ve[o]); d->ve[o].key = s->key ^ VKA_MEMU_KEY_VS ^ (o ? VKA_MEMU_KEY_SOA : 0); d->ve[o].stage = DMSH_VK_STAGE_VS; }
    } else d->state = -1;
    free(w);
}

vka_memu_sh *vka_memu_of(vka_shader *s) {
    if (!s || !s->e || (s->e->stage != DMSH_VK_STAGE_TS && s->e->stage != DMSH_VK_STAGE_MS)) return NULL;
    pthread_mutex_lock(&g_mu);
    vka_memu_sh *d = s->memu_d;
    if (d) { pthread_mutex_unlock(&g_mu); return d->state > 0 ? d : NULL; }
    d = calloc(1, sizeof *d); char err[256] = "";
    if (!d) { pthread_mutex_unlock(&g_mu); return NULL; }
    memu_describe(s, d, err, sizeof err);
    if (d->state < 0) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("%s shader %016llx is not drawn through compute: %s; its draws are skipped", stage_name(s->e->stage), (unsigned long long)s->key, err); }
    else { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOGQ(draw, "%s shader %016llx through compute: %u x %u x %u invocations%s", stage_name(s->e->stage), (unsigned long long)s->key, d->L.local[0], d->L.local[1], d->L.local[2],
                                                                     d->L.task ? "" : d->L.indexed ? ", indexed triangles" : d->L.points ? ", points" : ", triangles with per-primitive values"); }
    s->memu_d = d;
    pthread_mutex_unlock(&g_mu);
    return d->state > 0 ? d : NULL;
}
// A derived shader: s's fields, its own entry, key and module (vka_shader_remap's form)
static void derive_init(vka_shader *v, vka_shader *s, const dmsh_vk_entry *e, VkShaderModule mod, uint8_t kind) {
    vka_shader_own_init(v, s, mod);
    v->frz_none = 1; v->memu = kind; v->e = e; v->key = e->key; v->chash = 0;
    if (kind == 2) { v->b = NULL; v->c1_len = 0; }
}
// A compute form's 32-lane warp as its whole workgroup where the compute stage's subgroups are narrower (vka_spv_wg32.h, from DroidPlay Core #557; GitHub issue #17):
// a Mali's fixed 16 lanes, which the 64-lane library does not fit, so sg_plan gave compute one-invocation subgroups and every lane of a task / mesh workgroup read
// lane 0 (the red "its output is likely wrong" line). Only on a fixed size of 4-16 with ballot, shuffle and arithmetic in compute; a module the rewrite does not take
// (another subgroup operation, the game reading the subgroup's size or ID, a workgroup other than 32 x 1 x 1) goes the one-lane way as before.
// DM_VK_MESH_WG32 (restart): 0 = off, 1 = on where it applies (default)
static int wg32_size(void) {
    static int v = -1; if (v >= 0) return v;
    const uint32_t need = VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
    uint32_t sz = V.subgroup_size;
    int ok = VKA_ENV("DM_VK_MESH_WG32", 1) && V.subgroup_min == V.subgroup_max && sz == V.subgroup_max && sz >= 4 && sz < 32 && !(sz & (sz - 1)) &&
             (V.subgroup_stages & VK_SHADER_STAGE_COMPUTE_BIT) && (V.subgroup_ops & need) == need && !vka_shader_sg_pin(DMSH_VK_STAGE_CS);
    v = ok ? (int)sz : 0;
    if (v) VLOGQ(draw, "task / mesh compute forms: the 32-lane warp as the workgroup on %u-lane subgroups (DM_VK_MESH_WG32=0: one-invocation subgroups)", sz);
    return v;
}
// o[*on] → the rewritten words (malloc'd, *on updated), or NULL when the module is not taken (logged for the first few)
static uint32_t *wg32_rewrite(uint64_t key, const uint32_t *o, size_t *on) {
    size_t n = *on; if (n < 5) return NULL;
    uint32_t bound = o[3]; uint8_t *div = malloc(bound ? bound : 1); uint32_t *dsc = malloc(SPV_WG32_DIV_SC(bound, n) * 4), *sc = malloc((size_t)bound * 2 * 4 + 4);
    uint32_t *r = NULL; size_t need = 0, rn = 0; int what = 0, made = 0, part = 0;
    if (div && dsc && sc && spv_wg32_wanted(o, n)) {
        if (!spv_wg32_div(o, n, div, dsc)) { free(div); div = NULL; }   // could not tell: every site per subgroup is not safe either, so none is left to it
        else {
            spv_wg32(o, n, (uint32_t)wg32_size(), div, sc, NULL, 0, &need, &what, &made, &part);
            if (need && (r = malloc(need * 4))) rn = spv_wg32(o, n, (uint32_t)wg32_size(), div, sc, r, need, &need, &what, &made, &part);
        }
    }
    free(div); free(dsc); free(sc);
    static _Atomic int c;
    if (!rn) { free(r); if ((what & SPV_WG32_OTHER) && atomic_fetch_add(&c, 1) < 8) VRED("shader %016llx: its compute form's warp not made the workgroup (another subgroup operation or built-in): one-invocation subgroups", (unsigned long long)key); return NULL; }
    if (atomic_fetch_add(&c, 1) < 8) VLOGQ(draw, "shader %016llx: compute form's warp as the workgroup (%d sites through workgroup memory, %d per subgroup)", (unsigned long long)key, made, part);
    *on = rn; return r;
}
// Both the draw and the predictor build this module. Its entry is allocated with the shader.
static vka_shader *memu_make_cs(vka_shader *s, int gl, int soa, int pid, int trial) {
    char err[256] = ""; size_t nb = 0, fn = 0, on = 0; int form = soa | (pid ? VKA_MEMU_FORM_PID : 0);
    VkShaderModule mod = VK_NULL_HANDLE;
    if ((s->e->flags & DMSH_VK_F_SUBGROUP) && wg32_size()) {   // the warp as the workgroup, from the module as built; else the one-lane way below
        uint32_t *w = vka_shader_memu_raw_words(s, &nb, err, sizeof err);
        uint32_t *fz = w ? vka_spv_spec_freeze(w, nb / 4, DMSH_VK_SPEC_GL_DEPTH, (uint32_t)gl, &fn) : NULL;
        uint32_t *o = w ? vka_memu_cs(fz ? fz : w, fz ? fn : nb / 4, form, &on, err, sizeof err) : NULL;
        uint32_t *g = o ? wg32_rewrite(s->key, o, &on) : NULL;
        if (g) mod = make_module(g, on);
        free(w); free(fz); free(o); free(g);
        err[0] = 0; nb = fn = on = 0;
    }
    if (!mod) {
    uint32_t *w = vka_shader_memu_words(s, &nb, err, sizeof err);
    uint32_t *fz = w ? vka_spv_spec_freeze(w, nb / 4, DMSH_VK_SPEC_GL_DEPTH, (uint32_t)gl, &fn) : NULL;   // (folded: Qualcomm's lanes read 0 in a compute module with a specialization constant)
    uint32_t *o = w ? vka_memu_cs(fz ? fz : w, fz ? fn : nb / 4, form, &on, err, sizeof err) : NULL;
    mod = o ? make_module(o, on) : VK_NULL_HANDLE;
    free(w); free(fz); free(o);
    }
    if (!mod) { static _Atomic int n; if (!trial && atomic_fetch_add(&n, 1) < 16) VRED("%s shader %016llx: its compute form not made (%s); its draws are skipped", stage_name(s->e->stage), (unsigned long long)s->key, err[0] ? err : "vkCreateShaderModule failed"); return NULL; }
    vka_shader *v = malloc(sizeof *v + sizeof(dmsh_vk_entry));
    if (!v) { vk.vkDestroyShaderModule(V.dev, mod, NULL); return NULL; }
    dmsh_vk_entry *e = (dmsh_vk_entry *)(v + 1);
    *e = *s->e; e->stage = DMSH_VK_STAGE_CS; e->key = s->key ^ vka_memu_tag(gl + 3 * soa + (pid ? VKA_MEMU_NTAG : 0));
    e->flags &= (uint16_t)~DMSH_VK_F_GL_DEPTH;
    derive_init(v, s, e, mod, s->e->stage == DMSH_VK_STAGE_TS ? 3 : 1);
    return v;
}
void vka_memu_free_cs(vka_shader *s) {
    for (unsigned i = 0; i < sizeof s->mods / sizeof *s->mods; i++)
        if (s->mods[i]) vk.vkDestroyShaderModule(V.dev, s->mods[i], NULL);
    free(s);
}
vka_shader *vka_memu_trial_cs(vka_shader *s, int form) {
    int gl = vka_memu_tag_gl(form), soa = vka_memu_tag_soa(form);
    if ((gl && !(s->e->flags & DMSH_VK_F_GL_DEPTH)) || !(vka_memu_orders(s) & (1u << soa))) return NULL;
    return memu_make_cs(s, gl, soa, 0, 1);
}
// A form for a primitive ID the pixel shader reads, on the mesh or pixel shader it is made from (few: one or two locations each). g_mu held
static vka_shader *form_find(vka_shader *s, uint64_t key) { vka_shader *v = s->memu_next; while (v && v->key != key) v = v->memu_next; return v; }
static vka_shader *form_put(vka_shader *s, vka_shader *v) {   // v, or the one another thread made meanwhile (v undone)
    pthread_mutex_lock(&g_mu); vka_shader *h = form_find(s, v->key); if (!h) { v->memu_next = s->memu_next; s->memu_next = v; } pthread_mutex_unlock(&g_mu);
    if (h) vka_memu_free_cs(v);
    return h ? h : v;
}
vka_shader *vka_memu_cs_of(vka_shader *s, int gl, int soa, int pid) {
    vka_memu_sh *d = vka_memu_of(s); if (!d || (pid && !d->L.pid)) return NULL;
    gl = gl && (s->e->flags & DMSH_VK_F_GL_DEPTH); soa = soa && !d->L.task;
    pthread_mutex_lock(&g_mu); vka_shader *have = pid ? form_find(s, s->key ^ vka_memu_tag(gl + 3 * soa + VKA_MEMU_NTAG)) : d->cs[gl][soa]; pthread_mutex_unlock(&g_mu);
    if (have) return have;
    vka_shader *v = memu_make_cs(s, gl, soa, pid, 0); if (!v) return NULL;
    if (pid) return form_put(s, v);
    pthread_mutex_lock(&g_mu);
    if (d->cs[gl][soa]) { vka_shader *h = d->cs[gl][soa]; pthread_mutex_unlock(&g_mu); vka_memu_free_cs(v); return h; }
    d->cs[gl][soa] = v; pthread_mutex_unlock(&g_mu);
    return v;
}
vka_shader *vka_memu_vs_of(vka_shader *s, int soa, int pid) {
    vka_memu_sh *d = vka_memu_of(s); if (!d || d->L.task || (pid && !d->L.pid)) return NULL;
    if (pid && (vka_memu_vs_locs(&d->L) >> vka_memu_pid_at(pid) & 1)) return NULL;   // a prewarm record of an older library: the mesh writes that location itself now
    soa = soa ? 1 : 0;
    uint64_t key = s->key ^ vka_memu_tag(2 + 3 * soa + VKA_MEMU_NTAG * pid);
    pthread_mutex_lock(&g_mu); vka_shader *have = pid ? form_find(s, key) : d->vs[soa]; pthread_mutex_unlock(&g_mu);
    if (have) return have;
    char err[256] = ""; size_t on = 0; vka_memu_layout L = d->L;
    if (pid) vka_memu_layout_pid(&L, vka_memu_pid_at(pid), pid > 32);
    uint32_t *o = vka_memu_vs(&L, soa, &on, err, sizeof err);
    VkShaderModule mod = o ? make_module(o, on) : VK_NULL_HANDLE; free(o);
    if (!mod) { VRED_ONCE("mesh shader %016llx: the vertex shader of its output not made (%s); its draws are skipped", (unsigned long long)s->key, err[0] ? err : "vkCreateShaderModule failed"); return NULL; }
    vka_shader *v = malloc(sizeof *v + sizeof(dmsh_vk_entry));
    if (!v) { vk.vkDestroyShaderModule(V.dev, mod, NULL); return NULL; }
    dmsh_vk_entry *e = (dmsh_vk_entry *)(v + 1); *e = d->ve[soa]; e->key = key;
    derive_init(v, s, e, mod, 2);
    memset(v->fcomp, 0xf, sizeof v->fcomp); v->memu_locs = vka_memu_vs_locs(&L);
    if (pid) return form_put(s, v);
    pthread_mutex_lock(&g_mu);
    if (d->vs[soa]) { vka_shader *h = d->vs[soa]; pthread_mutex_unlock(&g_mu); vk.vkDestroyShaderModule(V.dev, mod, NULL); free(v); return h; }
    d->vs[soa] = v; pthread_mutex_unlock(&g_mu);
    return v;
}
// What pixel shader fs does with a mesh program's primitive ID (vka_memu_spv.h): its words are read once, at its first draw with a mesh shader that writes one
int vka_memu_pid(vka_shader *ms, vka_shader *fs) {
    vka_memu_sh *d = vka_memu_of(ms);
    if (!d || !d->L.pid || !fs || !fs->e || fs->own_mod) return 0;   // (own_mod: mesh_cut's depth draw, a module that is not the library's: it reads the vertex pipeline's own ID)
    pthread_mutex_lock(&g_mu); int st = fs->memu_pid; uint64_t in = fs->memu_locs; pthread_mutex_unlock(&g_mu);
    if (!st) {
        char err[256]; size_t nb = 0; uint32_t *w = vka_shader_memu_words(fs, &nb, err, sizeof err);
        int r = w ? vka_memu_fs_pid_in(w, nb / 4) : -1; st = r < 0 || (r && !vka_memu_fs_input_locs(w, nb / 4, &in)) ? 4 : 1 + r;
        free(w);
        pthread_mutex_lock(&g_mu); fs->memu_locs = in; fs->memu_pid = (uint8_t)st; pthread_mutex_unlock(&g_mu);
    }
    if (st == 1) return 0;
    uint32_t c = V.props.limits.maxFragmentInputComponents, cv = V.props.limits.maxVertexOutputComponents;
    int loc = st == 4 ? -1 : vka_memu_pid_loc(&d->L, in, (int)((c < cv ? c : cv) / 4));
    if (loc < 0) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("mesh shader %016llx: the primitive ID it writes cannot be handed to pixel shader %016llx (%s); their draws are skipped",
                                                                              (unsigned long long)ms->key, (unsigned long long)fs->key, st == 4 ? "its inputs are not known" : "no location is free"); return -1; }
    return 1 + loc + (st == 3 ? 32 : 0);
}
// No own module: every module of it (variants, retypes) is made from the library's words like fs's, which lib_words then rewrites for e->reserved
vka_shader *vka_memu_fs_of(vka_shader *fs, int loc) {
    if (!fs || !fs->e || fs->own_mod || fs->e->reserved) return NULL;
    uint64_t key = fs->key ^ vka_memu_tag_fs(loc);
    pthread_mutex_lock(&g_mu); vka_shader *have = form_find(fs, key); pthread_mutex_unlock(&g_mu);
    if (have) return have;
    vka_shader *v = malloc(sizeof *v + sizeof(dmsh_vk_entry)); if (!v) return NULL;
    dmsh_vk_entry *e = (dmsh_vk_entry *)(v + 1); *e = *fs->e; e->reserved = 1 + (uint32_t)loc;
    vka_shader_own_init(v, fs, VK_NULL_HANDLE);
    v->own_mod = 0; v->e = e; v->key = key; v->rs_fb = fs->rs_fb; v->rs_fetch = fs->rs_fetch;
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOGQ(draw, "pixel shader %016llx reads its mesh program's primitive ID at location %d", (unsigned long long)fs->key, loc);
    return form_put(fs, v);
}
vka_shader *vka_memu_by_key(uint64_t key) {
    for (int i = 0; i < VKA_MEMU_NFORM; i++) {
        uint64_t k = key ^ vka_memu_tag(i);
        if (!vka_shader_lib_has(k)) continue;
        vka_shader *s = vka_shader_by_key(k); if (!s || !s->e || s->e->stage < DMSH_VK_STAGE_TS) continue;
        return vka_memu_tag_vs(i) ? vka_memu_vs_of(s, vka_memu_tag_soa(i), vka_memu_tag_pid(i)) : vka_memu_cs_of(s, vka_memu_tag_gl(i), vka_memu_tag_soa(i), vka_memu_tag_pid(i));
    }
    return NULL;
}

int vka_memu_vs_feeds(vka_shader *vs, vka_shader *fs) {
    if (!vs || vs->memu != 2 || !fs || !fs->e || fs->e->stage != DMSH_VK_STAGE_FS) return 1;
    char err[128]; size_t nb = 0; uint64_t in = 0;
    uint32_t *w = vka_shader_memu_words(fs, &nb, err, sizeof err);   // (the pixel shader's base words; their inputs are every module's)
    int known = w && vka_memu_fs_input_locs(w, nb / 4, &in);
    free(w);
    return !known || !(in & ~vs->memu_locs);
}

// ---------- The arena ----------
// One buffer all submissions share (g_big, below), with a control buffer per submission in flight: taken at the submission's first emulated batch (its counter
// cleared in the command buffer), given the submission's fence at its commit (vka_memu_retire), free again once that fence is done. Each batch hands it out from its start (vka_memu_draw.inc memu_restart, DM_VK_MESH_EMU_RESET), so it holds
// the largest batch, not the whole submission. Its control words are host-visible: once the fence is done, the most a batch of the submission asked for is read
// (harvest). Workgroups that did not fit were not drawn (geometry lost: counted, logged). Sizing ahead (vka_memu_size.h): what the submission's slot (its place among
// the frame's mesh-using submissions) asked for lately, and for the first frames the slot's peak of earlier runs ($DM_TEMP/vk_mesh_batch.txt; vk_mesh_arena.txt when
// the arena is handed out across the submission, whose peaks are larger), times 1.5; the shared arena
// takes the largest slot's size (a quarter more when it grows), never shrinking. DM_VK_MESH_EMU_MB (default 256) is the most one arena takes, and never more than the device's maxStorageBufferRange (it is bound
// whole as a storage buffer: 128 MiB on the Adreno 740, Turnip and Qualcomm's driver); DM_VK_MESH_EMU_START_MB (16) the least; DM_VK_MESH_EMU_PREDICT=0 is the
// old way (the arena starts at the start size and doubles after any submission asked for more; no file)
// The most mesh draws a batch takes (vka_exec.c memu_walk; at most VKA_MEMU_ORDER_MAX, 128; upstream Banana Native #620). One batch's output can still pass the
// arena's limit (a Hyrule Field batch of Ocarina of Time asked 128.5 MiB on Turnip): when the largest batch of a finished submission asked for more than the arena
// at its limit, the next batches take half as many draws as that submission was made with, down to 8 (vka_memu_size.h vka_memu_cap_after), for the rest of the run
// (upstream's phone: back at 128 after a few seconds, the same batches outgrew it again). DM_VK_MESH_EMU_BATCH=<n> (live) fixes it instead
static _Atomic int g_bcap = 128;
int vka_memu_batch_cap(void) {
    int f = VKA_ENV("DM_VK_MESH_EMU_BATCH", 0);
    if (f > 0) return f < 128 ? f : 128;
    return atomic_load_explicit(&g_bcap, memory_order_relaxed);
}
enum { NARENA = 6, HINT_FRAMES = 1800, CTL_BYTES = 4096 };   // CTL_BYTES: the control buffer; the compute forms bind its first 64 bytes, the rest takes DM_VK_GPUPROF's counts
typedef struct { VkBuffer buf, ctl; VkDeviceMemory mem, cmem; volatile uint32_t *cp; uint32_t words, grow, prof_n; uint64_t fence, frame; int used, seen, slot, bcap; } arena;   // bcap: the batch size its submission was made with
static arena g_ar[NARENA]; static int g_cur = -1;
// The arena itself is one buffer all submissions share; each keeps its own control buffer (the host reads what it asked once it is done). Five of 128 MiB, one per
// submission in flight, held 640 MiB for at most 49 MiB a frame (Ocarina of Time, 2026-12-09). The batches of a submission already share it (memu_restart): each
// batch's first barrier (vka_barrier: every stage to every stage) orders all the work before it in submission order before its compute writes the arena again, and
// with every submission on the one queue (V.q) that takes in the earlier submissions' draws too. A larger arena replaces it; the old one is freed once the
// submissions recorded before have finished (g_old)
static struct { VkBuffer buf; VkDeviceMemory mem; uint32_t words; } g_big;
enum { NOLD = 16 };
static struct { VkBuffer buf; VkDeviceMemory mem; uint64_t fence; uint32_t words; } g_old[NOLD];
static uint64_t g_last_fence; static uint32_t g_grow;   // the latest submission that took an arena; the old way's next size (DM_VK_MESH_EMU_PREDICT=0)
static uint64_t g_dem[VKA_MEMU_SLOTS], g_hint[VKA_MEMU_SLOTS], g_peak[VKA_MEMU_SLOTS], g_hint_f0 = UINT64_MAX;   // words: demand, earlier runs' peak, this run's peak with the hint
static uint64_t g_lost_sub, g_lost_frames, g_lost_f = UINT64_MAX; static char g_hint_path[1024];
static void hint_save(void) {   // the file is written whole (a temporary file renamed over it), as vk_view_formats.txt
    if (!g_hint_path[0]) return;
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.%d.tmp", g_hint_path, (int)getpid());
    FILE *f = fopen(tmp, "we"); if (!f) { VRED("mesh draws through compute: cannot write %s (errno %d): the arena sizes are not kept", tmp, errno); return; }
    for (int i = 0; i < VKA_MEMU_SLOTS; i++) if (g_peak[i]) fprintf(f, "%d %llu\n", i, (unsigned long long)(g_peak[i] / 256));   // slot, KiB
    int bad = fflush(f) != 0 || ferror(f); bad |= fclose(f) != 0;
    if (bad || rename(tmp, g_hint_path)) { VRED("mesh draws through compute: cannot write %s (errno %d): the arena sizes are not kept", g_hint_path, errno); unlink(tmp); }
}
static void hint_load(void) {
    const char *t = getenv("DM_TEMP"); if (!t || !*t) return;
    snprintf(g_hint_path, sizeof g_hint_path, "%s/%s", t, VKA_ENV("DM_VK_MESH_EMU_RESET", 1) ? "vk_mesh_batch.txt" : "vk_mesh_arena.txt");   // (a batch's peaks, or a whole submission's)
    FILE *f = fopen(g_hint_path, "re"); if (!f) return;
    char ln[64]; double mb = 0;
    while (fgets(ln, sizeof ln, f)) {
        int s; unsigned long long kb; char more;
        if (sscanf(ln, "%d %llu %c", &s, &kb, &more) != 2 || s < 0 || s >= VKA_MEMU_SLOTS || kb > (1ull << 32)) continue;
        g_hint[s] = g_peak[s] = kb * 256; mb = mb > kb / 1024.0 ? mb : kb / 1024.0;
    }
    fclose(f);
    VLOGQ(draw, "mesh draws through compute: arena sizes of earlier runs from %s (at most %.1f MiB asked), used for the first %d frames", g_hint_path, mb, HINT_FRAMES);
}
// The finished submissions' arenas: what each asked for, once
static void harvest(uint64_t done, uint32_t start, uint32_t maxw, int predict, const char *lim) {   // lim: what set maxw (the log)
    int keep = 0;
    for (int i = 0; i < NARENA; i++) {
        arena *a = &g_ar[i];
        if (!a->cp || a->used || a->seen || a->fence > done) continue;
        a->seen = 1;
        uint64_t asked = a->cp[VKA_MEMU_CTL_ASKED]; int s = a->slot;
        g_wg_mesh += a->cp[VKA_MEMU_CTL_MESH_WG]; g_wg_task += a->cp[VKA_MEMU_CTL_TASK_WG]; g_words += asked;   // (every word handed out is written: whole vertex slots, every index)
        g_dem[s] = vka_memu_size_seen(g_dem[s], asked);
        { int c = atomic_load_explicit(&g_bcap, memory_order_relaxed), used = a->bcap ? a->bcap : 128, n = VKA_ENV("DM_VK_MESH_EMU_RESET", 1) ? vka_memu_cap_after(c, asked, maxw, used) : c;   // (handed out across the submission: fewer draws a batch would not make it fit)
          if (n != c) { atomic_store(&g_bcap, n);
              VLOGQ(draw, "mesh draws through compute: a batch of at most %d draws asked for %.1f MiB, more than the arena's %u MiB (%s): batches take at most %d draws now, for the rest of the run (DM_VK_MESH_EMU_BATCH)",
                   used, asked / 262144.0, maxw >> 18, lim, n); } }
        if (asked > g_peak[s] + g_peak[s] / 8) { g_peak[s] = asked; keep = 1; }
        if (asked <= a->words) continue;
        uint64_t w = a->words; while (w < asked && w < maxw) w *= 2; if (w > maxw) w = maxw;
        a->grow = (uint32_t)w; if (a->grow > g_grow) g_grow = a->grow;   // (the old way's next size)
        g_lost_sub++; if (a->frame != g_lost_f) { g_lost_f = a->frame; g_lost_frames++; }
        uint32_t next = predict ? vka_memu_size_want(g_dem[s], 0, start, maxw) : a->grow;
        if (g_lost_sub <= 4) VRED("mesh draws through compute: submission %d of frame %llu asked for %.1f MiB of arena, it had %.1f: mesh geometry was lost in it (workgroups not drawn); "
                                  "%s now %.1f MiB (at most %u MiB: %s)", s, (unsigned long long)a->frame, asked / 262144.0, a->words / 262144.0, predict ? "arenas for that submission" : "that arena", next / 262144.0, maxw >> 18, lim);
        else VLOG("mesh draws through compute: submission %d of frame %llu asked for %.1f MiB of arena, it had %.1f: mesh geometry was lost in it; %s now %.1f MiB (at most %u MiB: %s)",
                  s, (unsigned long long)a->frame, asked / 262144.0, a->words / 262144.0, predict ? "arenas for that submission" : "that arena", next / 262144.0, maxw >> 18, lim);
    }
    if (keep && predict) hint_save();
}
static void arena_free(arena *a) {
    if (a->buf) { vk.vkDestroyBuffer(V.dev, a->buf, NULL); vk.vkFreeMemory(V.dev, a->mem, NULL); }
    a->buf = VK_NULL_HANDLE; a->mem = VK_NULL_HANDLE; a->words = 0;
}
static int arena_buf(VkBuffer *buf, VkDeviceMemory *mem, uint32_t words) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)words * 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    *mem = VK_NULL_HANDLE;
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, buf)) { *buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, *buf, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (t == UINT32_MAX) t = vka_mem_type(mr.memoryTypeBits, 0, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, mem) || vk.vkBindBufferMemory(V.dev, *buf, *mem, 0)) {
        if (*mem) vk.vkFreeMemory(V.dev, *mem, NULL); vk.vkDestroyBuffer(V.dev, *buf, NULL); *buf = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE; return 0; }
    vka_mem_grew(mr.size);
    return 1;
}
static int arena_ctl(arena *a) {
    if (a->ctl) return 1;
    VkMemoryRequirements mr; uint32_t t;
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CTL_BYTES, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(V.dev, &ci, NULL, &a->ctl)) { a->ctl = VK_NULL_HANDLE; return 0; }
    vk.vkGetBufferMemoryRequirements(V.dev, a->ctl, &mr);
    t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ci2 = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t}; void *p = NULL;
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ci2, NULL, &a->cmem) || vk.vkBindBufferMemory(V.dev, a->ctl, a->cmem, 0) || vk.vkMapMemory(V.dev, a->cmem, 0, VK_WHOLE_SIZE, 0, &p)) {
        if (a->cmem) vk.vkFreeMemory(V.dev, a->cmem, NULL); vk.vkDestroyBuffer(V.dev, a->ctl, NULL); a->ctl = VK_NULL_HANDLE; a->cmem = VK_NULL_HANDLE; return 0; }
    a->cp = p; a->cp[VKA_MEMU_CTL_COUNTER] = a->cp[VKA_MEMU_CTL_ASKED] = 0;
    return 1;
}
static int arena_make(arena *a, uint32_t words) {   // an arena of its own with its control buffer (the bench below)
    if (!arena_buf(&a->buf, &a->mem, words)) return 0;
    a->words = words;
    if (!arena_ctl(a)) { arena_free(a); return 0; }
    return 1;
}
// The arenas a larger one replaced, freed once the submissions recorded before it have finished
static void old_reap(uint64_t done) {
    for (int i = 0; i < NOLD; i++) if (g_old[i].buf && g_old[i].fence <= done) {
        vk.vkDestroyBuffer(V.dev, g_old[i].buf, NULL); vk.vkFreeMemory(V.dev, g_old[i].mem, NULL); g_old[i].buf = VK_NULL_HANDLE; g_old[i].mem = VK_NULL_HANDLE; }
}
// The shared arena made words large; the one it replaces waits in g_old. 0: none made (the old one stays). Never waits for the GPU: on the replay thread a fence it
// waited for could be held by a parked queue only this thread releases. With the size taken from every slot at once and a quarter more a time, a grow is rare
static int big_grow(uint32_t words) {
    int j = 0; while (j < NOLD && g_old[j].buf) j++;
    if (g_big.buf && j == NOLD) return 0;
    VkBuffer b; VkDeviceMemory m;
    if (!arena_buf(&b, &m, words)) return 0;
    if (g_big.buf) { g_old[j].buf = g_big.buf; g_old[j].mem = g_big.mem; g_old[j].fence = g_last_fence; g_old[j].words = g_big.words; }
    g_big.buf = b; g_big.mem = m; g_big.words = words;
    return 1;
}
static int arena_limits(uint32_t *start, uint32_t *maxw) {
    *maxw = (uint32_t)((uint64_t)VKA_ENV("DM_VK_MESH_EMU_MB", 256) << 18);
    *start = (uint32_t)((uint64_t)VKA_ENV("DM_VK_MESH_EMU_START_MB", 16) << 18);
    uint32_t rng = V.props.limits.maxStorageBufferRange / 4;
    int byrng = rng && *maxw > rng;
    if (byrng) *maxw = rng;
    if (!*start || *start > *maxw) *start = *maxw;
    return byrng;
}
// Possible orders over the arena's size range. The largest index increases with its capacity.
unsigned vka_memu_orders(vka_shader *s) {
    char err[256] = ""; vka_memu_sh info = {0};
    memu_describe(s, &info, err, sizeof err);
    if (info.state < 0 || info.L.pid) return 0;   // (a mesh program that writes a primitive ID: which form it takes is the pixel shader's to say, not known here; not predicted)
    if (info.L.task || !VKA_ENV("DM_VK_MESH_EMU_SOA", 0)) return 1;
    uint32_t start, maxw, limit = V.props.limits.maxDrawIndexedIndexValue;
    arena_limits(&start, &maxw);
    return (!vka_memu_soa_fits(&info.L, maxw, limit)) | (vka_memu_soa_fits(&info.L, start, limit) << 1);
}
int vka_memu_arena(VkCommandBuffer cb, VkBuffer *buf, VkBuffer *ctl, uint32_t *cap) {
    int fresh = 0;
    if (g_cur < 0) {
        uint64_t done = vka_done(), f = vka_frame(); int k = -1, predict = VKA_ENV("DM_VK_MESH_EMU_PREDICT", 1) != 0;
        static uint64_t lastf = UINT64_MAX; static int ord, loaded;
        if (f != lastf) { lastf = f; ord = 0; }
        int slot = ord < VKA_MEMU_SLOTS ? ord : VKA_MEMU_SLOTS - 1; ord++;
        uint32_t start, maxw; int byrng = arena_limits(&start, &maxw);
        if (!loaded) { loaded = 1; if (predict) hint_load(); }
        if (g_hint_f0 == UINT64_MAX) g_hint_f0 = f;
        harvest(done, start, maxw, predict, byrng ? "the device's maxStorageBufferRange" : "DM_VK_MESH_EMU_MB");
        uint32_t want = start;   // (the shared arena: the largest slot's size)
        if (predict) for (int s = 0; s < VKA_MEMU_SLOTS; s++) { uint32_t w = vka_memu_size_want(g_dem[s], f - g_hint_f0 < HINT_FRAMES ? g_hint[s] : 0, start, maxw); if (w > want) want = w; }
        old_reap(done);
        for (int i = 0; i < NARENA && k < 0; i++) if (g_ar[i].cp && !g_ar[i].used && g_ar[i].fence <= done) k = i;
        for (int i = 0; i < NARENA && k < 0; i++) if (!g_ar[i].cp) k = i;
        if (k < 0) {
            // Every arena is still in flight: wait for the earliest one whose fence is already on the queue (never an unsignalled parked commit, which this thread would release later)
            uint64_t queued = vka_fence_queued(), best_f = UINT64_MAX; int best = -1;
            for (int i = 0; i < NARENA; i++) if (g_ar[i].buf && !g_ar[i].used && g_ar[i].fence <= queued && g_ar[i].fence < best_f) { best_f = g_ar[i].fence; best = i; }
            if (best >= 0 && vka_wait_done(best_f, vka_hang_ns())) k = best;
        }
        if (k < 0) { VRED_ONCE("mesh draws through compute: more than %d submissions in flight with them; the draws of this one are skipped", NARENA); return 0; }
        arena *a = &g_ar[k];
        if (!predict) { want = g_big.words > start ? g_big.words : start; if (g_grow > want) want = g_grow; }
        if (g_big.words < want) { uint32_t q = g_big.words + g_big.words / 4; if (q > want) want = q < maxw ? q : maxw; }
        if (g_big.words < want && !big_grow(want) && !g_big.buf) {   // (no larger one: the one there draws, and only what overflows it is lost and counted)
            VRED_ONCE("mesh draws through compute: no arena of %.0f MiB; the mesh draws are skipped", want / 262144.0); return 0; }
        if (!arena_ctl(a)) { VRED_ONCE("mesh draws through compute: no control buffer; the mesh draws are skipped"); return 0; }
        a->words = g_big.words;
        a->used = 1; a->seen = 0; a->grow = 0; a->prof_n = 0; a->slot = slot; a->frame = f; g_cur = k; fresh = 1; a->bcap = vka_memu_batch_cap();
        vk.vkCmdFillBuffer(cb, a->ctl, 0, 64, 0);   // (outside a pass; the batch's barrier after it)
    }
    arena *a = &g_ar[g_cur]; *buf = g_big.buf; *ctl = a->ctl; *cap = a->words;
    return fresh ? 2 : 1;
}
// DM_VK_GPUPROF: the next free word of the current arena's control buffer past its control words (*off: its byte offset in the buffer), for the replay to copy a
// record's workgroup count into on the GPU; the report reads it once the submission is done (the buffer stays mapped for the process's life, a batch's scratch
// records do not). NULL: no arena, or the words are used up
const volatile uint32_t *vka_memu_prof_word(VkDeviceSize *off) {
    arena *a = g_cur >= 0 ? &g_ar[g_cur] : NULL;
    if (!a || !a->cp || a->prof_n >= (CTL_BYTES - 64) / 4) return NULL;
    uint32_t w = 16 + a->prof_n++; *off = (VkDeviceSize)w * 4; return &a->cp[w];
}
void vka_memu_retire(uint64_t fence) { if (g_cur >= 0) { g_ar[g_cur].fence = fence; g_ar[g_cur].used = 0; g_cur = -1; if (fence > g_last_fence) g_last_fence = fence; } }   // (fences can retire out of order across queues: the latest)

// ---------- The helper passes ----------
int vka_memu_helpers(VkPipeline *setup, VkPipeline *dist, VkPipelineLayout *layout) {
    static int state; static VkPipeline ps, pd; static VkPipelineLayout pl;
    if (!state) {
        state = -1;
        VkDescriptorSetLayoutBinding b[3]; for (uint32_t i = 0; i < 3; i++) b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 3, .pBindings = b};
        VkDescriptorSetLayout sl; VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        if (!V.push_desc || vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &sl)) { VRED("mesh draws through compute: no push descriptors for the helper passes; the mesh draws are skipped"); return 0; }
        VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
        if (vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &pl)) return 0;
        const uint32_t *code[2] = {SPV_MEMU_SETUP, SPV_MEMU_DIST}; size_t len[2] = {sizeof SPV_MEMU_SETUP, sizeof SPV_MEMU_DIST}; VkPipeline *out[2] = {&ps, &pd};
        for (int i = 0; i < 2; i++) {
            VkShaderModule m = make_module(code[i], len[i] / 4); if (!m) return 0;
            VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}};
            VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, out[i]); vk.vkDestroyShaderModule(V.dev, m, NULL);
            if (r) { VRED("mesh draws through compute: helper pipeline %d: %d", i, r); return 0; }
        }
        state = 1;
    }
    if (state < 0) return 0;
    *setup = ps; *dist = pd; *layout = pl; return 1;
}
// The occlusion test's depth pyramid (memu/memu_occ.comp; vka_memu_draw.inc, DM_VK_MESH_OCCLUSION): its pipeline and layout (push descriptors: the depth image, sampled,
// and the buffer of the levels; push constants: the level's source and destination), made at its first use
int vka_memu_occ_pipe(VkPipeline *pipe, VkPipelineLayout *layout) {
    static int state; static VkPipeline p; static VkPipelineLayout pl;
    if (!state) {
        state = -1;
        VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 2, .pBindings = b};
        VkDescriptorSetLayout sl; VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
        if (!V.push_desc || vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &sl)) { VRED("mesh occlusion: no push descriptors for the depth pyramid; every cell is kept"); return 0; }
        VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
        if (vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &pl)) return 0;
        VkShaderModule m = make_module(SPV_MEMU_OCC, sizeof SPV_MEMU_OCC / 4); if (!m) return 0;
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}};
        VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p); vk.vkDestroyShaderModule(V.dev, m, NULL);
        if (r) { VRED("mesh occlusion: depth pyramid pipeline: %d; every cell is kept", r); return 0; }
        state = 1;
    }
    if (state < 0) return 0;
    *pipe = p; *layout = pl; return 1;
}
void vka_memu_stats(char *b, size_t n) {
    static uint64_t b0, d0, s0, k0, c0, x0, r0;
    uint64_t nb = vka_memu_n_batches - b0, nd = vka_memu_n_draws - d0, ns = vka_memu_n_splits - s0, nk = vka_memu_n_skip - k0, nc = vka_memu_n_cross - c0, nx = vka_memu_n_dropped - x0;
    uint64_t nr = vka_memu_n_nbar - r0;
    static uint64_t q0, qs0; uint64_t nq = vka_memu_n_cond - q0, nqs = vka_memu_n_cskip - qs0; q0 = vka_memu_n_cond; qs0 = vka_memu_n_cskip;
    b0 = vka_memu_n_batches; d0 = vka_memu_n_draws; s0 = vka_memu_n_splits; k0 = vka_memu_n_skip; c0 = vka_memu_n_cross; x0 = vka_memu_n_dropped; r0 = vka_memu_n_nbar;
    static uint64_t l0, lf0; uint64_t nl = g_lost_sub - l0, nlf = g_lost_frames - lf0; l0 = g_lost_sub; lf0 = g_lost_frames;   // (read racily from the statistics: a count may lag)
    if (!nb && !nd) { if (n) b[0] = 0; return; }
    uint64_t mem = g_big.words; int na = g_big.buf != VK_NULL_HANDLE;   // (one arena, shared; with those a larger one replaced and not yet freed)
    for (int i = 0; i < NOLD; i++) if (g_old[i].buf) { mem += g_old[i].words; na++; }
    snprintf(b, n, "mesh draws through compute: %llu draws in %llu batches (%.1f a batch), %llu render passes split for one, %llu not prepared; %llu draws prepared past a game barrier "
             "(DM_VK_MESH_EMU_BAR), %llu of them dropped at a barrier that ended the pass; %llu draws prepared past a render condition (DM_VK_MESH_EMU_COND), %llu of them skipped by it; "
             "%llu compute barriers besides one full barrier a batch; mesh geometry lost (arena too small) in "
             "%llu submissions of %llu frames (%llu frames since start); arenas %d, %.0f MiB", (unsigned long long)nd, (unsigned long long)nb,
             nb ? (double)nd / (double)nb : 0.0, (unsigned long long)ns, (unsigned long long)nk, (unsigned long long)nc, (unsigned long long)nx, (unsigned long long)nq, (unsigned long long)nqs, (unsigned long long)nr,
             (unsigned long long)nl, (unsigned long long)nlf, (unsigned long long)g_lost_frames, na, mem / 262144.0);
    // Appended (phases.py reads the line up to here): per frame of this block, what the GPU ran and wrote, as the finished submissions' control words say (counted when
    // their arena is taken again, so a block lags a little), and the entries made component-major
    static uint64_t f0, wm0, wt0, ww0, so0, sn0; uint64_t f = vka_frame();
    double fr = f > f0 ? (double)(f - f0) : 0; uint64_t nso = vka_memu_n_soa - so0, nsn = vka_memu_n_soa_no - sn0;
    size_t bl = strlen(b);
    if (fr > 0 && bl < n) snprintf(b + bl, n - bl, "; per frame %.0f mesh workgroups and %.0f task workgroups ran, %.1f MiB of arena asked (each submission's largest batch; DM_VK_MESH_EMU_RESET=0: all it wrote); %llu of %llu draws component-major (DM_VK_MESH_EMU_SOA), %llu kept vertex-major (indices past the limit)",
                                   (double)(g_wg_mesh - wm0) / fr, (double)(g_wg_task - wt0) / fr, (double)(g_words - ww0) / fr / 262144.0, (unsigned long long)nso, (unsigned long long)nd, (unsigned long long)nsn);
    static uint64_t vc0; uint64_t nvc = vka_memu_n_vcut - vc0; vc0 = vka_memu_n_vcut; bl = strlen(b);
    if (nvc && bl < n) snprintf(b + bl, n - bl, "; %llu draws given no mesh work for the vegetation cut (DM_VK_MESH_EMU_VCUT)", (unsigned long long)nvc);
    f0 = f; wm0 = g_wg_mesh; wt0 = g_wg_task; ww0 = g_words; so0 = vka_memu_n_soa; sn0 = vka_memu_n_soa_no;
}

// ---------- The benchmark ----------
// DM_VK_MEMU_BENCH=1 (at launch, diagnostic; vka_init runs it once the device is made, before anything else uses the GPU): what compute like a mesh program's
// compute form costs on this GPU and driver, by workgroup size and by what the program does (memu/memu_bench.comp: the modes). Every run dispatches the same
// BENCH_INV invocations, each writing 64 words of one buffer, as workgroups of 32 to 1024 invocations (specialization constant 0), BENCH_REP dispatches a
// submission; the time is the host clock's from the submit to the fence, the least of BENCH_ROUNDS rounds after one that is not counted (the GPU's clock coming
// up). Before the times it counts on the GPU the invocations each workgroup size ran (mode BENCH_COUNT): the first form of this benchmark patched the LocalSize
// execution mode only, the driver kept the WorkgroupSize constant's 32, and its "128" ran a quarter of the invocations in a quarter of the time.
// The numbers say whether running several mesh workgroups in one compute workgroup, or storing a vec4 in one store, would make the compute forms cheaper
#include "vka_memu_bench_spv.h"
#include <time.h>
enum { BENCH_INV = 131072, BENCH_WORDS = 64, BENCH_REP = 8, BENCH_ROUNDS = 3, BENCH_NL = 6, BENCH_IDLE = 9, BENCH_COUNT = 10, BENCH_NM = 11, BENCH_SHARED = 28672 };
static double bench_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static double bench_run(VkCommandBuffer cb, VkFence f, VkPipelineLayout pl, VkPipeline p, VkBuffer buf, uint32_t groups, const uint32_t pc[2], int rep) {   // ms a dispatch of rep in one submission, -1: failed
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk.vkBeginCommandBuffer(cb, &bi)) return -1;
    VkDescriptorBufferInfo di = {buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wd = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &di};
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &wd);
    vk.vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    for (int k = 0; k < rep; k++) vk.vkCmdDispatch(cb, groups, 1, 1);
    if (vk.vkEndCommandBuffer(cb)) return -1;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    double t0 = bench_ms();
    pthread_mutex_lock(&V.qmu); VkResult r = vk.vkQueueSubmit(V.q, 1, &si, f); pthread_mutex_unlock(&V.qmu);
    if (r || vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 20000000000ull)) return -1;
    double ms = (bench_ms() - t0) / rep;
    return vk.vkResetFences(V.dev, 1, &f) || vk.vkResetCommandBuffer(cb, 0) ? -1 : ms;
}
void vka_memu_bench(void) {
#define BENCH_M(n) SPV_MEMU_BENCH_##n
    static const uint32_t *const code[BENCH_NM] = {BENCH_M(0), BENCH_M(1), BENCH_M(2), BENCH_M(3), BENCH_M(4), BENCH_M(5), BENCH_M(6), BENCH_M(7), BENCH_M(8), BENCH_M(9), BENCH_M(10)};
    static const size_t len[BENCH_NM] = {sizeof BENCH_M(0), sizeof BENCH_M(1), sizeof BENCH_M(2), sizeof BENCH_M(3), sizeof BENCH_M(4), sizeof BENCH_M(5), sizeof BENCH_M(6),
                                         sizeof BENCH_M(7), sizeof BENCH_M(8), sizeof BENCH_M(9), sizeof BENCH_M(10)};
#undef BENCH_M
    static const char *const name[BENCH_COUNT] = {"arithmetic and one-word stores (the compute forms' way)", "arithmetic and four-word stores", "arithmetic, one word stored an invocation",
        "one-word stores, no arithmetic", "empty workgroups", "as the first with 4 KiB of workgroup memory and three barriers", "as the first with 28 KiB of workgroup memory and three barriers",
        "as the first with 64 one-word loads an invocation", "as the first with the lanes of each 32 branching apart (3 to 9 rounds)",
        "as the first in four times the workgroups, three quarters of them returning at once"};
    static const uint32_t local[BENCH_NL] = {32, 64, 128, 256, 512, 1024};
    VkPipeline pipe[BENCH_NM][BENCH_NL] = {{0}}; VkDescriptorSetLayout sl = VK_NULL_HANDLE; VkPipelineLayout pl = VK_NULL_HANDLE; VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence f = VK_NULL_HANDLE; arena a = {0}; double best[BENCH_COUNT][BENCH_NL]; uint32_t ran[BENCH_NL] = {0};
    const VkPhysicalDeviceLimits *lim = &V.props.limits; const char *why = "its objects were not made"; int nl = 0;
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 1, .pBindings = &b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    while (nl < BENCH_NL && local[nl] <= lim->maxComputeWorkGroupInvocations && local[nl] <= lim->maxComputeWorkGroupSize[0]) nl++;   // the sizes this device takes
    if (!V.push_desc || !nl || lim->maxComputeSharedMemorySize < BENCH_SHARED || lim->maxComputeWorkGroupCount[0] < BENCH_INV / local[0] * 4) {
        why = "no push descriptors, or workgroups of 32, 28 KiB of workgroup memory or 16384 workgroups a dispatch are not taken"; goto out; }
    if (vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &sl)) { sl = VK_NULL_HANDLE; goto out; }
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &pl)) { pl = VK_NULL_HANDLE; goto out; }
    for (int m = 0; m < BENCH_NM; m++) {
        VkShaderModule mod = make_module(code[m], len[m] / 4); if (!mod) goto out;
        for (int l = 0; l < nl; l++) {
            VkSpecializationMapEntry se = {0, 0, 4}; VkSpecializationInfo sp = {1, &se, 4, &local[l]};   // constant 0: the workgroup size (local_size_x_id)
            VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl,
                .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main", .pSpecializationInfo = &sp}};
            if (vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipe[m][l])) { pipe[m][l] = VK_NULL_HANDLE; vk.vkDestroyShaderModule(V.dev, mod, NULL); goto out; }
            if (m < BENCH_COUNT) best[m][l] = 1e30;
        }
        vk.vkDestroyShaderModule(V.dev, mod, NULL);
    }
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    if (vk.vkCreateCommandPool(V.dev, &cpi, NULL, &pool)) { pool = VK_NULL_HANDLE; goto out; }
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkAllocateCommandBuffers(V.dev, &ai, &cb) || vk.vkCreateFence(V.dev, &fi, NULL, &f) || !arena_make(&a, BENCH_INV * BENCH_WORDS)) goto out;
    why = "a submission failed";
    for (int l = 0; l < nl; l++) {   // the check: the invocations one dispatch runs at each size, counted in the control buffer's first word
        uint32_t pc[2] = {BENCH_INV / local[l], 0}; a.cp[0] = 0;
        if (bench_run(cb, f, pl, pipe[BENCH_COUNT][l], a.ctl, pc[0], pc, 1) < 0) goto out;
        ran[l] = a.cp[0];
    }
    for (int round = 0; round <= BENCH_ROUNDS; round++) for (int m = 0; m < BENCH_COUNT; m++) for (int l = 0; l < nl; l++) {
        uint32_t pc[2] = {BENCH_INV / local[l], (uint32_t)round};
        double ms = bench_run(cb, f, pl, pipe[m][l], a.buf, pc[0] * (m == BENCH_IDLE ? 4 : 1), pc, BENCH_REP); if (ms < 0) goto out;
        if (round && ms < best[m][l]) best[m][l] = ms;
    }
    why = NULL;
    char sz[64], row[96]; int o = 0, bad = 0;
    for (int l = 0; l < nl; l++) o += snprintf(sz + o, sizeof sz - o, "%s%u", l ? " / " : "", local[l]);
    o = 0; for (int l = 0; l < nl; l++) { o += snprintf(row + o, sizeof row - o, "%s%u", l ? " / " : "", ran[l]); bad |= ran[l] != BENCH_INV; }
    VLOG("mesh bench: invocations the GPU ran a dispatch: %s of %d asked, with workgroups of %s invocations", row, BENCH_INV, sz);
    if (bad) VRED("mesh bench (DM_VK_MEMU_BENCH): a workgroup size did not run the invocations asked: its times below do not compare with the others'");
    for (int m = 0; m < BENCH_COUNT; m++) {
        o = 0; for (int l = 0; l < nl; l++) o += snprintf(row + o, sizeof row - o, "%s%.2f", l ? " / " : "", best[m][l]);
        VLOG("mesh bench: %s: %s ms a dispatch with workgroups of %s invocations (%d invocations, %d MiB written by the storing modes; least of %d rounds)",
             name[m], row, sz, BENCH_INV, BENCH_INV * BENCH_WORDS >> 18, BENCH_ROUNDS);
    }
out:
    if (why) VRED("mesh bench (DM_VK_MEMU_BENCH): not run: %s", why);
    if (f) vk.vkDestroyFence(V.dev, f, NULL);
    if (pool) vk.vkDestroyCommandPool(V.dev, pool, NULL);
    for (int m = 0; m < BENCH_NM; m++) for (int l = 0; l < BENCH_NL; l++) if (pipe[m][l]) vk.vkDestroyPipeline(V.dev, pipe[m][l], NULL);
    if (pl) vk.vkDestroyPipelineLayout(V.dev, pl, NULL);
    if (sl) vk.vkDestroyDescriptorSetLayout(V.dev, sl, NULL);
    if (a.ctl) { vk.vkUnmapMemory(V.dev, a.cmem); vk.vkDestroyBuffer(V.dev, a.ctl, NULL); vk.vkFreeMemory(V.dev, a.cmem, NULL); }
    arena_free(&a);
}
#endif
