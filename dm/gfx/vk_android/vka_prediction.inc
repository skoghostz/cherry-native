// ---------- The boot predictor (DM_VK_PREDICT; vka_predict.h) ----------
// DM_VK_PREDICT=1 (restart; default 0; Game settings › Predict unseen pipelines): the programs the game declares (mtl_prog_prefetch → vka_predict_declare) are kept in
// <cache>.progs, and the profile's list (dm/games/<id>/vk_progs.bin, compiled in) adds those of our own runs. The plan is made when the boot hold starts (hold_plan), so
// the screen's total holds from the start: one whole recorded recipe (vkpr_guess; programs sharing a recorded shader first) for each declared program that no recipe names
// and the prediction store does not hold yet. After every recorded key and the library's compute pass have been taken, the prewarm threads compile each into a cache of its
// own and append that cache's data to the store (<cache>.pstore, vka_predict.h): nothing goes into the driver's cache or a map, so a prediction costs no memory until a draw
// needs it. A start reads only the store's index (its heads and recipes). In play a map miss whose exact recipe is in the index is made from that blob alone
// (ps_obtain: FAIL_ON_PIPELINE_COMPILE_REQUIRED, nothing compiled, a few milliseconds once): on the frame path, or for a draw that may come late (DM_VK_PSO_ASYNC_BLEND) on the
// late-draw thread ahead of its compiles; a load that fails marks its entry bad and the miss takes the normal path, so nothing renders differently. A loaded pipeline is
// recorded as any the frame path makes (pw_note), so the next start builds it with the recorded keys. The rules in the hold: a prediction compiles only while the hold
// runs (a first Skip waits for those compiling, a second one or DM_VK_PREDICT_STOP_MS does not, and one that returns later is discarded and its shader never predicted again
// on this driver: pred_enter, prep_end, pred_one); one build of a shader at a time (hw_hold, <cache>.pred.busy); a failed one leaves no trace in a shared map (layout_get
// with keep_fail 0, the shader table through vka_shader_trial); the store stays under DM_VK_PREDICT_MB on disk (default 1024) and VKPR_MAX entries, and starts again when
// the driver or key layout changes, the driver's cache starts empty or a different library has no carried cache. Predicted: derived mesh/task compute and plain graphics recipes. Not
// predicted: base compute (covered by import), instanced, native mesh, geometry, retyped-texture and
// transform-feedback recipes, shaders on either .unfinished list, and anything with classic render passes (DM_VK_CLASSIC_RP). Those with a shader on the .heavy list
// (a build of it took DM_VK_PREWARM_HEAVY_MS before) are planned last and built DM_VK_PREDICT_HEAVY at once (pred_heavy_take): they are the worst stalls in play, and a
// Skip loses only them
#include <sys/stat.h>
static vkpr_decls g_decls;   // (static: the game's thread never allocates for it; untouched while the switch is off)
static int g_pred_fresh;     // the driver's cache started empty this run: the store starts again
static char g_ps_path[1100], g_progs_path[1100], g_pbusy_path[1100], g_punf_path[1100];
static _Atomic int g_pred_loaded;
static uint32_t g_decl_saved;   // declarations in <cache>.progs (under g_save_mu)
static vkpb_set g_pbusy, g_punf;   // predictions compiling now / whose compile did not finish in an earlier run (under g_unf_mu): never predicted again on this driver
static pthread_mutex_t g_pred_mu = PTHREAD_MUTEX_INITIALIZER; static _Atomic int g_pred_planned;   // 1 the plan below is made, -1 it could not be (set under g_pred_mu)
static uint8_t *g_pred_buf; static size_t *g_pred_off; static uint32_t g_pred_n;   // the plan: this run's guesses
static _Atomic uint32_t g_pred_next, g_pred_in, g_pred_compiled, g_pred_dropped, g_pred_end;
// Why predictions were dropped, for the summary: a shader not in the library or the layer yet, refused or with no layout (resolve); a shader on an .unfinished
// list (listed); a module refused while it was built or no pipeline from the driver (failed); its blob not written to the store (store)
enum { PRED_WHY_RESOLVE, PRED_WHY_LISTED, PRED_WHY_FAILED, PRED_WHY_STORE, PRED_NWHY };
static _Atomic uint32_t g_pred_why_n[PRED_NWHY];
static uint32_t g_decl_bundled;   // declarations the profile's list added (pred_files_load)
enum { PRED_MESH_MAX = 512 };
static uint8_t g_mesh_form[PRED_MESH_MAX];   // the first recipes in the plan. The tag recovers the parent from the stored compute key
static unsigned g_mesh_n, g_mesh_skip;
static _Atomic unsigned g_mesh_built;
static _Atomic uint64_t g_mesh_bytes;
// The prediction store's index (vka_predict.h): entries appended under g_ps_mu and published by g_ps_n (release), immutable after but for bad, so a lookup reads them without
// the lock; the file open for reading and appending (g_ps_fd), its valid length (g_ps_end, under g_ps_mu)
typedef struct { uint64_t h, off; uint32_t rlen, blen; _Atomic uint8_t bad; } psent;
static pthread_mutex_t g_ps_mu = PTHREAD_MUTEX_INITIALIZER;
static psent *g_ps; static _Atomic uint32_t g_ps_n; static uint64_t g_ps_end; static int g_ps_fd = -1;
// Its hash slots (VKPR_SLOTS, allocated with g_ps): entry i as i + 1 at the first free slot from its recipe hash, stored (release) after the entry and before g_ps_n
// publishes it, never removed (one writer: ps_open, or ps_append under g_ps_mu). A lookup walks from the hash to a free slot, so it reads a few slots, not every entry
static _Atomic uint32_t *g_ps_slot;
static void ps_slot_put(uint32_t i) {
    uint32_t s = (uint32_t)g_ps[i].h & (VKPR_SLOTS - 1);
    while (atomic_load_explicit(&g_ps_slot[s], memory_order_relaxed)) s = (s + 1) & (VKPR_SLOTS - 1);
    atomic_store_explicit(&g_ps_slot[s], i + 1, memory_order_release);
}
// The next entry of this recipe hash and length from slot *s on (a walk starts at h & (VKPR_SLOTS - 1)); NULL past the last
static psent *ps_next(uint64_t h, uint32_t rlen, uint32_t *s) {
    for (uint32_t v; g_ps_slot && (v = atomic_load_explicit(&g_ps_slot[*s], memory_order_acquire)); ) {
        psent *e = &g_ps[v - 1]; *s = (*s + 1) & (VKPR_SLOTS - 1);
        if (e->h == h && e->rlen == rlen) return e;
    }
    return NULL;
}

int vka_predict_on(void) {
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
#ifdef NX_VK_MALI
    if (v < 0) { v = 0; atomic_store(&on, v); }   // Cherry Native Mali: the Mali compiler is slow and memory-hungry; no prediction
#endif
    if (v < 0) { v = VKA_ENV("DM_VK_PREDICT", 0) > 0 && !vka_fp_guest(); atomic_store(&on, v); }
    return v;
}
void vka_predict_declare(const uint64_t keys[5]) { vkpr_declare(&g_decls, keys); }   // the game's thread (mtl_prog_prefetch): a few atomics

// pc_open_once, before the saver thread starts: on only with a cache file the driver can be asked about alone, and with paths that are no other file's
static void pred_conf(int fresh) {
    if (!vka_predict_on() || !g_pc || !g_pc_path[0] || !V.cache_ctl) return;
    char lib[1100], pri[1100], heavy[1100];
    snprintf(g_ps_path, sizeof g_ps_path, "%s.pstore", g_pc_path); snprintf(g_progs_path, sizeof g_progs_path, "%s.progs", g_pc_path);
    snprintf(g_pbusy_path, sizeof g_pbusy_path, "%s.pred.busy", g_pc_path); snprintf(g_punf_path, sizeof g_punf_path, "%s.pred.unfinished", g_pc_path);
    snprintf(lib, sizeof lib, "%s.lib", g_pc_path); snprintf(pri, sizeof pri, "%s.priority", g_pc_path); snprintf(heavy, sizeof heavy, "%s.heavy", g_pc_path);
    const char *mine[] = {g_ps_path, g_progs_path, g_pbusy_path, g_punf_path};
    const char *theirs[] = {g_pc_path, g_pw_path, g_pw_shared, lib, pri, heavy, g_busy_path, g_unf_path};
    for (size_t i = 0; i < sizeof mine / sizeof *mine; i++) {
        char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.tmp", mine[i]);
        for (size_t j = 0; j < sizeof mine / sizeof *mine; j++) if (j != i && !strcmp(mine[i], mine[j])) return;
        for (size_t j = 0; j < sizeof theirs / sizeof *theirs; j++) {
            char their_tmp[1200]; snprintf(their_tmp, sizeof their_tmp, "%s.tmp", theirs[j]);
            if (theirs[j][0] && (!strcmp(mine[i], theirs[j]) || !strcmp(tmp, theirs[j]) || !strcmp(mine[i], their_tmp))) {
                VRED("pipeline predictions off: %s is also another file of the pipeline cache (DM_VK_PCACHE, DM_VK_PREWARM_FILE)", mine[i]);
                return;
            }
        }
    }
    g_pred_fresh = fresh; g_pred_on = 1;
}
static void pred_header(vkpr_progs_hdr *h) { vkpr_progs_header(h, DM_GAME_ID, dm_main_build()); }
// The store at a start (pred_files_load): its index from the heads and recipes, the blobs left on disk.
// A new library may inherit candidates from the exact cache pc_open_once carried. That stamp does not
// cover prediction-only shaders. ps_make still checks the recipe and checksum and asks the driver for
// the current modules and layout with FAIL_ON_PIPELINE_COMPILE_REQUIRED. A miss builds normally.
static void ps_open(void) {
    vkps_hdr want, h; vkps_header(&want, V.props.pipelineCacheUUID, g_pc_lib);
    int fd = open(g_ps_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct stat st; uint8_t rec[VKPS_RMAX]; uint32_t n = 0; uint64_t end = sizeof h;
    if (fd < 0 || fstat(fd, &st) || !(g_ps = calloc(VKPR_MAX, sizeof *g_ps)) || !(g_ps_slot = calloc(VKPR_SLOTS, sizeof *g_ps_slot))) { VRED("pipeline predictions: the store %s could not be opened (%s): none this run", g_ps_path, strerror(errno)); if (fd >= 0) close(fd); return; }
    int readable = !g_pred_fresh && pread(fd, &h, sizeof h, 0) == sizeof h;
    int same = readable && !memcmp(&h, &want, sizeof h);
    if (readable && !same && g_pc_carried_from && h.lib == g_pc_carried_from) {
        h.lib = want.lib;
        if (!memcmp(&h, &want, sizeof h)) {   // same format, driver UUID and key layout
            if (pwrite(fd, &want, sizeof want, 0) != sizeof want) {
                VRED("pipeline predictions: could not update the store header: none this run"); close(fd); return;
            }
            same = 1;
            VLOGQ(pso, "pipeline predictions: kept the previous library's candidates with its driver cache");
        }
    }
    for (vkps_ent e; same && n < VKPR_MAX && pread(fd, &e, sizeof e, end) == sizeof e && e.rlen <= VKPS_RMAX && pread(fd, rec, e.rlen, end + sizeof e) == (ssize_t)e.rlen
                     && vkps_ent_ok(&e, rec, end, (uint64_t)st.st_size); end += sizeof e + e.rlen + e.blen) {
        pwrec r; memcpy(&r, rec, sizeof r);
        g_ps[n].h = vka_pw_hash(&r, rec + sizeof r); g_ps[n].off = end; g_ps[n].rlen = e.rlen; g_ps[n].blen = e.blen; ps_slot_put(n); n++;
    }
    if (!same) { n = 0; end = sizeof want; if (ftruncate(fd, 0) || pwrite(fd, &want, sizeof want, 0) != sizeof want) { VRED("pipeline predictions: the store %s could not be written: none this run", g_ps_path); close(fd); return; } }
    else if (end < (uint64_t)st.st_size && ftruncate(fd, (off_t)end)) {}   // (not cut: the next entry is written over it, and a start stops at what is left)
    g_ps_fd = fd; g_ps_end = end; atomic_store_explicit(&g_ps_n, n, memory_order_release);
    VLOGQ(pso, "pipeline predictions: the store holds %u (%llu bytes on disk, at most %d MiB: DM_VK_PREDICT_MB)%s", n, (unsigned long long)end, VKA_ENV("DM_VK_PREDICT_MB", VKPR_MB),
          same ? "" : g_pred_fresh ? "; started again: the driver's cache started empty" : "; started again: none yet, or another driver, library or key layout");
}
// An entry into the store (a prewarm thread in the hold): 1 written, 0 not (a write error), -1 full (DM_VK_PREDICT_MB, VKPR_MAX: no more predictions this run)
static int ps_append(const uint8_t *rec, uint32_t rlen, const void *blob, size_t blen) {
    vkps_ent e = {rlen, (uint32_t)blen, vkps_sum(rec, rlen, blob, (uint32_t)blen)};
    size_t total = sizeof e + rlen + blen; uint8_t *b = malloc(total);
    if (!b || blen > UINT32_MAX) { free(b); return 0; }
    memcpy(b, &e, sizeof e); memcpy(b + sizeof e, rec, rlen); memcpy(b + sizeof e + rlen, blob, blen);
    pthread_mutex_lock(&g_ps_mu);
    uint32_t n = atomic_load(&g_ps_n);
    int r = g_ps_fd < 0 ? 0 : n >= VKPR_MAX || g_ps_end + total > (uint64_t)VKA_ENV("DM_VK_PREDICT_MB", VKPR_MB) << 20 ? -1 : pwrite(g_ps_fd, b, total, (off_t)g_ps_end) == (ssize_t)total;
    if (r > 0) {
        pwrec pr; memcpy(&pr, rec, sizeof pr);
        g_ps[n].h = vka_pw_hash(&pr, rec + sizeof pr); g_ps[n].off = g_ps_end; g_ps[n].rlen = rlen; g_ps[n].blen = (uint32_t)blen; ps_slot_put(n);
        g_ps_end += total; atomic_store_explicit(&g_ps_n, n + 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_ps_mu);
    free(b);
    return r;
}
static int ps_full(void) {
    pthread_mutex_lock(&g_ps_mu);
    int full = g_ps_fd < 0 || atomic_load(&g_ps_n) >= VKPR_MAX || g_ps_end >= (uint64_t)VKA_ENV("DM_VK_PREDICT_MB", VKPR_MB) << 20;
    pthread_mutex_unlock(&g_ps_mu);
    return full;
}
// The store's file out of the page cache (hold_give_back): written out first, since dropping leaves dirty pages. Reads after it (ps_obtain) go to flash, a few per new area
static void pred_store_uncache(void) {
    if (g_ps_fd >= 0 && !fdatasync(g_ps_fd)) vka_cache_drop_pages(g_ps_fd);   // (g_ps_fd: set once by ps_open, before the hold, and never closed)
}
static int ps_holds(uint64_t h, uint32_t rlen) {   // an entry of this recipe hash (the plan: a guess the store holds is not made again)
    uint32_t s = (uint32_t)h & (VKPR_SLOTS - 1);
    return ps_next(h, rlen, &s) != NULL;
}
// Once (pred_files_load_once, under g_save_mu): by the saver thread before its first save, or by the hold's plan if that comes first (hold_plan, the game held)
static void pred_files_load(void) {
    size_t size; const uint8_t *d = vka_cache_map(g_progs_path, &size);
    vkpr_progs_hdr want; pred_header(&want);
    int64_t n = *dm_main_build() ? vkpr_progs_check(d, size, &want) : -1;
    for (int64_t i = 0; i < n; i++) { uint64_t k[5]; memcpy(k, d + sizeof want + i * sizeof k, sizeof k); vkpr_declare(&g_decls, k); }
    if (d) munmap((void *)d, size);
    if (d && n < 0) VLOGQ(pso, "pipeline predictions: %s is of another build or damaged: not read (replaced at the next save)", g_progs_path);
    g_decl_saved = n > 0 ? (uint32_t)n : 0;
    // The game's lists of its other drivers (vka_pso.c game_list_next) of this title and game build: the union is saved to <cache>.progs at the next save
    uint32_t others = 0;
    { DIR *dd = NULL; char p[1200];
      while (game_list_next(&dd, g_progs_path, ".progs", p, sizeof p)) {
          size_t on = 0; const uint8_t *od = vka_cache_map(p, &on);
          int64_t m = *dm_main_build() ? vkpr_progs_check(od, on, &want) : -1;
          for (int64_t i = 0; i < m; i++) { uint64_t k[5]; memcpy(k, od + sizeof want + i * sizeof k, sizeof k); others += (uint32_t)vkpr_declare(&g_decls, k); }
          if (od) munmap((void *)od, on);
      } }
    // The profile's list after the device's own: any game build (vka_predict.h); the union is saved to <cache>.progs at the next save
    vkpr_progs_hdr bw; vkpr_progs_header(&bw, DM_GAME_ID, NULL);
    int64_t nb = dm_vk_progs_seed_len ? vkpr_progs_read(dm_vk_progs_seed, dm_vk_progs_seed_len, &bw, 1) : 0;
    for (int64_t i = 0; i < nb; i++) { uint64_t k[5]; memcpy(k, dm_vk_progs_seed + sizeof bw + i * sizeof k, sizeof k); g_decl_bundled += vkpr_declare(&g_decls, k); }
    if (nb < 0) VRED("pipeline predictions: the profile's declared programs (vk_progs.bin, %u bytes) are of another title or damaged: not used (dm/tools/vk_prewarm.py progs "
                     "makes them again)", (unsigned)dm_vk_progs_seed_len);
    ps_open();
    pthread_mutex_lock(&g_unf_mu);
    unf_read(g_punf_path, &g_punf);
    vkpb_set busy; memset(&busy, 0, sizeof busy); unf_read(g_pbusy_path, &busy);
    if (vkpb_carry(&g_punf, &busy)) unf_write(g_punf_path, &g_punf);
    if (busy.n) unlink(g_pbusy_path);
    pthread_mutex_unlock(&g_unf_mu);
    for (int i = 0; i < busy.n; i++) VRED("pipeline prediction with shader %016llx was still compiling when the process ended: never predicted again on this driver (%s)",
                                         (unsigned long long)busy.k[i], g_punf_path);
    atomic_store(&g_pred_loaded, 1);
    VLOGQ(pso, "pipeline predictions: %u declared programs (%u more from the game's lists of other drivers, %u from the profile's list) read", vkpr_decl_count(&g_decls),
          others, g_decl_bundled);
}
static pthread_once_t g_pred_load_once = PTHREAD_ONCE_INIT;
static void pred_files_load_locked(void) { pthread_mutex_lock(&g_save_mu); pred_files_load(); pthread_mutex_unlock(&g_save_mu); }
static void pred_files_load_once(void) { pthread_once(&g_pred_load_once, pred_files_load_locked); }
static int pred_unf_has(uint64_t k) { pthread_mutex_lock(&g_unf_mu); int r = vkpb_has(&g_punf, k); pthread_mutex_unlock(&g_unf_mu); return r; }
// <cache>.pred.busy: a prediction's build of shader k starts (1 = it is this one's; 0 = another prediction builds k now, or the set is full: wait) or returns; one that returned
// after the hold ended (late) joins <cache>.pred.unfinished, as one still running when the process ended does at the next start
static int pred_busy_take(uint64_t k) {
    pthread_mutex_lock(&g_unf_mu);
    int mine = vkpb_add(&g_pbusy, k);
    if (mine && !g_spec_exiting) unf_write(g_pbusy_path, &g_pbusy);
    pthread_mutex_unlock(&g_unf_mu);
    return mine;
}
static void pred_busy_give(uint64_t k, int late) {
    pthread_mutex_lock(&g_unf_mu);
    if (!g_spec_exiting && late && vkpb_add(&g_punf, k)) unf_write(g_punf_path, &g_punf);
    if (vkpb_del(&g_pbusy, k) && !g_spec_exiting) { if (g_pbusy.n) unf_write(g_pbusy_path, &g_pbusy); else unlink(g_pbusy_path); }
    pthread_mutex_unlock(&g_unf_mu);
}
// A deliberate exit can kill a worker inside the driver. Its next prepare may retry the shader.
void vka_pso_clean_exit(void) {
    // exit() from inside a compile: Turnip ends the process with status 1 over a compute shader whose workgroup waits at a barrier with more waves than the chip can hold at once.
    // Taken for a normal end, the busy file was dropped and the preparation came back to the same shader until it gave up. Noted as after a crash instead (Asterwake 612cf7e7)
    if (build_mine()) { VRED("the driver ended the process while it compiled a shader: it is left out from the next run (DM_VK_DEADLY)"); deadly_note(0); return; }
    pthread_mutex_lock(&g_unf_mu);
    g_spec_exiting = 1;
    if (g_busy.n) { unlink(g_busy_path); g_busy.n = 0; }
    if (g_bary_busy.n) { unlink(g_bary_busy_path); g_bary_busy.n = 0; }
    if (g_pbusy.n) unlink(g_pbusy_path);
    pthread_mutex_unlock(&g_unf_mu);
}
// Under g_save_mu (save_now, the saver), before pw_save: the declarations when there are new ones (the store is written as it is made, ps_append)
static void pred_files_save(void) {
    if (!atomic_load(&g_pred_loaded)) return;
    uint32_t n = vkpr_decl_count(&g_decls), m = 0;
    if (n == g_decl_saved || !*dm_main_build()) return;
    vkpr_progs_hdr h; pred_header(&h);
    uint8_t *out = malloc(sizeof h + (size_t)n * h.rec);
    if (!out) return;
    for (uint32_t i = 0; i < n; i++) if (atomic_load_explicit(&g_decls.ok[i], memory_order_acquire)) memcpy(out + sizeof h + (size_t)m++ * h.rec, g_decls.rec[i], h.rec);
    vkpr_progs_seal(&h, out + sizeof h, m); memcpy(out, &h, sizeof h);
    if (m != g_decl_saved && vka_cache_replace(g_progs_path, out, sizeof h + (size_t)m * h.rec)) g_decl_saved = m;
    free(out);
}
// The replay thread at a submission (vka_pso_save): new declarations are saved within DM_VK_PCACHE_SAVE_S, also when no pipeline is made
static void pred_poke(uint64_t t) {
    static _Atomic uint32_t last_n; static _Atomic uint64_t last_ns;
    uint32_t n = vkpr_decl_count(&g_decls);
    if (n == atomic_load(&last_n) || t - atomic_load(&last_ns) < (uint64_t)VKA_ENV("DM_VK_PCACHE_SAVE_S", 20) * 1000000000ull) return;
    atomic_store(&last_n, n); atomic_store(&last_ns, t);
    if (g_sv_up) vka_save_request(&g_save_queue, VKA_SAVE_RECIPES);
}

static int pred_live(void) { return atomic_load(&g_prep) && !atomic_load(&g_pred_stop) && !vka_hung(); }
// Literal stage keys for recipe matching. pred_mesh_plan handles declarations with task or mesh stages.
static int pred_program(const uint64_t raw[5], pwrec *p) {
    uint64_t stages[VKA_NSTAGE] = {0};
    for (int i = 0; i < 5 && raw[i]; i++) {
        int s = vka_predict_stage(raw[i]);
        if (s < 0 || s >= VKA_NSTAGE || s == 2 || s >= 6 || stages[s]) return 0;
        stages[s] = raw[i];
    }
    memset(p, 0, sizeof *p);
    if (stages[5]) {
        if (raw[1]) return 0;
        p->kind = VKA_PW_CS; p->key[0] = stages[5];
        return 1;
    }
    if (!stages[0]) return 0;
    memcpy(p->key, stages, sizeof p->key);
    return 1;
}
// A recipe the predictor builds: a plain graphics one of this device's vertex input path (no geometry stage, no retyped textures)
static int pred_kind_ok(const pwrec *r, const uint8_t *kb) {
    if (!vka_pw_rec_ok(r, kb) || r->inst[0] || r->inst[1] || r->kind != VKA_PW_GFX || r->key[2]) return 0;
    vka_gkey k; memset(&k, 0, sizeof k); memcpy(&k, kb, r->klen);
    if (k.vin_static != (uint32_t)!V.vin_dyn || (k.topo == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST && (!V.tess || !VKA_ENV("DM_VK_TESS", 1)))) return 0;
    for (int i = 0; i < 5; i++) if (k.tex_u[i] | k.tex_s[i]) return 0;
    return 1;
}
static int pred_append(const pwrec *r, const void *kb, size_t *len) {
    if (g_pred_n >= VKPR_MAX) return 0;
    g_pred_off[g_pred_n++] = *len;
    memcpy(g_pred_buf + *len, r, sizeof *r); memset(g_pred_buf + *len + sizeof *r, 0, vka_pw_size(r) - sizeof *r);
    if (r->klen) memcpy(g_pred_buf + *len + sizeof *r, kb, r->klen);
    ((pwrec *)(g_pred_buf + *len))->bad = 0;
    *len += vka_pw_size(r);
    return 1;
}
static pwrec mesh_recipe(uint64_t key) { return (pwrec){.kind = VKA_PW_CS, .key = {key}}; }
static void pred_mesh_append(uint64_t key, int form, size_t *len) {
    pwrec r = mesh_recipe(key);
    if (pred_append(&r, NULL, len)) g_mesh_form[g_mesh_n++] = (uint8_t)form;
}
static int mesh_recorded(uint64_t key) {
    pwrec r = mesh_recipe(key);
    uint64_t h = vka_pw_hash(&r, NULL);
    pthread_mutex_lock(&g_pw_mu);
    pw_entry *e = pw_slot(h ? h : 1);
    int have = e && e->cost.hash;
    pthread_mutex_unlock(&g_pw_mu);
    return have;
}
// Count observed mesh orders even when the recorded parent belongs to another declaration.
static int mesh_preferred_order(void) {
    unsigned count[2] = {0};
    for (size_t off = 0; off < g_pw_load_len && pred_live();) {
        const pwrec *r = (const pwrec *)(g_pw_load + off);
        off += vka_pw_size(r);
        if (r->kind != VKA_PW_CS || r->klen) continue;
        for (int i = 0; i < VKA_MEMU_NTAG; i++) {
            if (!vka_memu_tag_vs(i) && vka_predict_stage(r->key[0] ^ vka_memu_tag(i)) == 7) { count[vka_memu_tag_soa(i)]++; break; }
        }
    }
    return count[1] >= count[0];   // with no history, try the configured component-major order first where it fits
}
static void pred_mesh_plan(uint32_t nd, size_t *len) {
    struct { uint64_t key; int form; } other[PRED_MESH_MAX];
    unsigned nother = 0;
    vkla_progs seen = {0};
    int prefer = nd && VKA_ENV("DM_VK_MESH_EMU_SOA", 0) ? mesh_preferred_order() : 0;
    int zero = vka_depth_zero();
    vka_shader_trial(1);
    for (uint32_t i = 0; i < nd && pred_live(); i++) {
        if (!atomic_load_explicit(&g_decls.ok[i], memory_order_acquire)) continue;
        for (int j = 0; j < 5 && g_decls.rec[i][j]; j++) {
            uint64_t parent = g_decls.rec[i][j], id[5] = {parent};
            int stage = vka_predict_stage(parent);
            if ((stage != 6 && stage != 7) || vkla_prog_has(&seen, id) || !vkla_prog_add(&seen, id)) continue;
            if (prep_low_memory(g_prep_floor ? mem_avail_mb() : 0)) goto done;
            struct vka_lyh *held;
            vka_shader *s = vka_memu_parent_open(parent, &held);
            if (!s) continue;
            unsigned orders = vka_memu_orders(s);
            int gl = s->e->stage == DMSH_VK_STAGE_MS && !zero && (s->e->flags & DMSH_VK_F_GL_DEPTH);
            vka_memu_parent_close(s, held);
            if (!orders) continue;
            int first = orders == 3 ? prefer : orders == 2;
            if (orders == 3) {   // this parent's other depth convention is evidence of its arena order too
                int a = mesh_recorded(parent ^ vka_memu_tag(!gl)), b = mesh_recorded(parent ^ vka_memu_tag((!gl) + 3));
                if (a != b) first = b;
            }
            for (int soa = 0; soa <= 1; soa++) {
                if (!(orders & (1u << soa))) continue;
                int form = gl + 3 * soa;
                uint64_t key = parent ^ vka_memu_tag(form), derived[5] = {0, key};
                if (vkla_prog_has(&seen, derived) || !vkla_prog_add(&seen, derived)) continue;
                pwrec r = mesh_recipe(key);
                if (mesh_recorded(key) || ps_holds(vka_pw_hash(&r, NULL), sizeof r)) { g_mesh_skip++; continue; }
                if (soa == first && g_mesh_n < PRED_MESH_MAX) pred_mesh_append(key, form, len);
                else if (soa != first && nother < PRED_MESH_MAX) { other[nother].key = key; other[nother++].form = form; }
                else g_mesh_skip++;
            }
        }
    }
done:
    vka_shader_trial(0);
    free(seen.k);
    for (unsigned i = 0; i < nother; i++) {
        if (g_mesh_n < PRED_MESH_MAX) pred_mesh_append(other[i].key, other[i].form, len); else g_mesh_skip++;
    }
    VLOGQ(pso, "mesh compute predictions: %u planned (limit %u), %u skipped (recorded, stored or over limit)", g_mesh_n, PRED_MESH_MAX, g_mesh_skip);
}
// Plan once at the start of the hold. Derived compute keys precede the graphics guesses in the shared VKPR_MAX budget.
static int pred_plan(void) {
    pred_files_load_once();
    if (ps_full()) { VLOGQ(pso, "pipeline predictions: none new this run (the store is full or could not be opened: DM_VK_PREDICT_MB)"); return 0; }
    size_t cap = (size_t)VKPR_MAX * (sizeof(pwrec) + sizeof(vka_gkey)), len = 0;
    g_pred_buf = malloc(cap); g_pred_off = malloc(VKPR_MAX * sizeof *g_pred_off);
    vkpr_model m = {0};
    if (!g_pred_buf || !g_pred_off || !vkpr_train(&m, g_pw_load, g_pw_load_n, !V.vin_dyn, pred_live)) { vkpr_free(&m); return 0; }
    uint32_t nd = vkpr_decl_count(&g_decls), held = 0;
    if (V.memu) pred_mesh_plan(nd, &len);
    vkpr_recipe *guess = malloc(sizeof *guess);
    for (int pass = 0; guess && pass < 4; pass++) {   // a recorded shader in it first; a .heavy one last (from g_pred_heavy0)
        if (pass == 2) atomic_store(&g_pred_heavy0, g_pred_n);
        for (uint32_t i = 0; i < nd && g_pred_n < VKPR_MAX && pred_live(); i++) {
            if (!atomic_load_explicit(&g_decls.ok[i], memory_order_acquire)) continue;
            pwrec p; unsigned support;
            if (!pred_program(g_decls.rec[i], &p) || p.kind != VKA_PW_GFX || vkla_prog_has(&m.known[p.kind], p.key)) continue;
            if ((heavy_has(p.key[0]) || heavy_has(p.key[1])) != pass >> 1) continue;   // (gate_heavy's shaders: pre-rasterization and fragment)
            int shared = 0;
            for (int j = 0; j < 5; j++) shared |= p.key[j] && vkla_last_get(&m.stages[j], p.key[j]) != NULL;
            if (shared != !(pass & 1) || !vkpr_guess(&m, &p, guess, &support) || !pred_kind_ok(&guess->r, (const uint8_t *)&guess->k)) continue;
            vkla_prog_add(&m.known[p.kind], p.key);
            guess->r.bad = 0;
            if (ps_holds(vka_pw_hash(&guess->r, &guess->k), (uint32_t)(sizeof(pwrec) + guess->r.klen))) { held++; continue; }   // (made in an earlier hold)
            pred_append(&guess->r, &guess->k, &len);
        }
    }
    free(guess); vkpr_free(&m);
    VLOGQ(pso, "pipeline predictions: %u new for %u declared programs, %u in the store already", g_pred_n, nd, held);
    return 1;
}
static int pred_plan_once(void) {   // 1 = a plan to build
    pthread_mutex_lock(&g_pred_mu);
    if (!atomic_load(&g_pred_planned)) { int ok = pred_plan(); atomic_store(&g_pred_total, ok ? g_pred_n : 0); atomic_store(&g_pred_planned, ok ? 1 : -1); }
    int planned = atomic_load(&g_pred_planned) > 0;
    pthread_mutex_unlock(&g_pred_mu);
    return planned;
}
// The stages, layout and state of a recipe, resolved as prewarm resolves a record. Under vka_shader_trial: a shader refused here is not left in the table
static int pred_resolve(const pwrec *r, vka_shader *sh[VKA_NSTAGE], vka_layout *lay) {
    for (int i = 0; i < 5; i++) if (r->key[i]) {
        vka_shader *v = vka_shader_by_key(r->key[i]);
        if (!v || v->memu || vka_nvn_stage(v->e->stage) != i || sh[i]) return 0;
        sh[i] = v;
    }
    if (!sh[0] || vka_tf_shader(sh[0])) return 0;
    if (r->key[3] && r->key[4] && (sh[3]->e->stage != DMSH_VK_STAGE_TCS || sh[4]->e->stage != DMSH_VK_STAGE_TES)) return 0;
    return layout_get(sh, 0, lay, 0);
}
// A compile may start only while the hold runs; the hold's end waits for the ones started (prep_end, pred_leave)
static int pred_enter(void) {
    pthread_mutex_lock(&g_prep_mu);
    int ok = pred_live();
    if (ok) atomic_fetch_add(&g_pred_busy, 1);
    pthread_mutex_unlock(&g_prep_mu);
    return ok;
}
static void pred_leave(void) {
    pthread_mutex_lock(&g_prep_mu);
    int last = atomic_fetch_sub(&g_pred_busy, 1) == 1 && atomic_load(&g_pred_stop);
    const char *why = g_pred_why;
    pthread_mutex_unlock(&g_prep_mu);
    if (last) prep_end(why);   // (the end that was waiting for it)
}
// Predictions with a .heavy shader compile DM_VK_PREDICT_HEAVY at once (default 2), each in an ordinary slot of the gate, not alone as a recorded key's does: the list
// does not say how long, and most take 1-2 s, but a few run 10 s or more and take ~14-20k memory maps each (three at once took 58,619 of 65,530), so two at most. The
// gate's share of the maps (vkpg_spec_mode) still holds every speculative compile
static _Atomic int g_pred_heavy_n;
static int pred_heavy_take(void) {
    int n = atomic_load(&g_pred_heavy_n), most = VKA_ENV("DM_VK_PREDICT_HEAVY", 2);
    return n < (most > 1 ? most : 1) && atomic_compare_exchange_strong(&g_pred_heavy_n, &n, n + 1);
}
static void pred_heavy_give(int heavy) { if (heavy) atomic_fetch_sub(&g_pred_heavy_n, 1); }
static int pred_drop(int why) { atomic_fetch_add(&g_pred_dropped, 1); atomic_fetch_add(&g_pred_why_n[why], 1); return 0; }
static VkPipeline pred_mesh_build(uint64_t key, int form, VkPipelineCache cache) {
    struct vka_lyh *held;
    vka_shader *parent = vka_memu_parent_open(key ^ vka_memu_tag(form), &held);
    if (!parent) return VK_NULL_HANDLE;
    vka_shader *cs = cs_shared_over(parent) ? NULL : vka_memu_trial_cs(parent, form);
    vka_shader *sh[VKA_NSTAGE] = {[5] = cs};
    vka_layout lay;
    // The private shader address must never be a key in the layout shortcut map.
    VkPipeline p = cs && cs->key == key && layout_slow(sh, 1, &lay, 0) ? cs_create(cache, 0, cs, &lay, 0, 0, 0).p : VK_NULL_HANDLE;
    if (cs) vka_memu_free_cs(cs);
    vka_memu_parent_close(parent, held);
    return p;
}
// Recipe i of the plan: compiled into a cache of its own whose data joins the store, the pipeline and the cache destroyed (nothing in the driver's cache or a map). 1 stored,
// 0 not (dropped, or left for a later hold), -1 the hold ended or the store is full
static int pred_one(uint32_t i) {
    const uint8_t *rec = g_pred_buf + g_pred_off[i];
    pwrec r; memcpy(&r, rec, sizeof r);
    vka_gkey k; memset(&k, 0, sizeof k); memcpy(&k, rec + sizeof r, r.klen);
    vka_shader *sh[VKA_NSTAGE] = {0}; vka_layout lay;
    int compute = r.kind == VKA_PW_CS;
    if (!compute) {
        if (!pred_enter()) return -1;
        vka_shader_trial(1);
        int ok = !vka_classic_rp() && pred_resolve(&r, sh, &lay) && !vka_shader_trial_bad();
        vka_shader_trial(0);
        pred_leave();
        if (!ok) return pred_drop(PRED_WHY_RESOLVE);
    }
    uint64_t key = r.key[0];
    if (unf_has(key) || pred_unf_has(key)) return pred_drop(PRED_WHY_LISTED);
    int heavy = compute ? heavy_has(key) : gate_heavy(sh[0], sh[1]);
    g_gate_cs = compute;
    int cached = 0, tok = hw_enter(0, &cached);   // (a .heavy one too in an ordinary slot: pred_heavy_take below)
    if (cached || !hw_hold(tok, key)) { hw_leave(tok); return cached ? 0 : -1; }   // (over the maps' share: no compile, left for a later hold; none past a stop)
    while (!pred_busy_take(key)) {   // (another prediction builds it now)
        if (!pred_live()) { hw_leave(tok); return -1; }
        usleep(50000);
    }
    while (heavy && !pred_heavy_take()) {   // (another .heavy one may be one that runs 10 s or more)
        if (!pred_live()) { pred_busy_give(key, 0); hw_leave(tok); return -1; }
        usleep(50000);
    }
    if (pred_seconds_left(now_ns()) == 0 || prep_low_memory(g_prep_floor ? mem_avail_mb() : 0) || !pred_enter()) {
        pred_heavy_give(heavy); pred_busy_give(key, 0); hw_leave(tok); return -1;
    }
    VkPipelineCacheCreateInfo cci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipelineCache c = VK_NULL_HANDLE; VkPipeline p = VK_NULL_HANDLE; uint8_t *blob = NULL; size_t blen = 0;
    vka_shader_trial(1);
    int bs = build_begin("predicted pipeline", key, sh[1] ? sh[1]->key : 0);   // (a long one joins .heavy; the watchdog names it)
    if (vk.vkCreatePipelineCache(V.dev, &cci, NULL, &c) == VK_SUCCESS)
        p = compute ? pred_mesh_build(key, g_mesh_form[i], c) : graphics_from_cache(c, 0, sh, &lay, &k);
    build_end(bs);
    pred_heavy_give(heavy);
    int bad = vka_shader_trial_bad();   // (a module made in place of a refused one: not this recipe's pipeline)
    vka_shader_trial(0);
    if (p) vk.vkDestroyPipeline(V.dev, p, NULL);
    if (p && !bad && vk.vkGetPipelineCacheData(V.dev, c, &blen, NULL) == VK_SUCCESS && blen && (blob = malloc(blen))
        && vk.vkGetPipelineCacheData(V.dev, c, &blen, blob) != VK_SUCCESS) { free(blob); blob = NULL; }
    if (c) vk.vkDestroyPipelineCache(V.dev, c, NULL);
    int late = !atomic_load(&g_prep);   // (the hold ended while it compiled, a second Skip or DM_VK_PREDICT_STOP_MS: discarded)
    int had = blob != NULL, stored = had && !late ? ps_append(rec, (uint32_t)(sizeof r + r.klen), blob, blen) : 0;
    free(blob);
    pred_busy_give(key, late);
    pred_leave();
    hw_leave(tok);
    if (stored < 0) return -1;
    if (!stored) return late ? 0 : pred_drop(had ? PRED_WHY_STORE : PRED_WHY_FAILED);
    if (compute) { atomic_fetch_add(&g_mesh_built, 1); atomic_fetch_add(&g_mesh_bytes, sizeof(vkps_ent) + sizeof r + blen); }
    atomic_fetch_add(&g_pred_compiled, 1);
    if (atomic_load(&g_prep)) vka_pso_save(0);   // (as pw_main: new declarations reach <cache>.progs in a long hold)
    return 1;
}
// A prewarm thread past the recorded keys and the compute pass (pw_main). Only inside the boot hold: one here before the first submission decided on the hold waits for that decision
static void pred_phase(void) {
    if (!g_pred_on || !hold_decided() || !pred_plan_once()) return;
    pred_begin_window(now_ns());
    atomic_fetch_add(&g_pred_in, 1);
    uint64_t reserve = (uint64_t)VKA_ENV("DM_VK_PREWARM_MEM_MB", 2048);
    for (;;) {
        pause_point();
        if (!pred_live() || pred_seconds_left(now_ns()) == 0 || atomic_load(&g_pred_next) >= g_pred_n) break;
        uint64_t av = reserve || g_prep_floor ? mem_avail_mb() : 0;
        if (prep_low_memory(av) || (av && av < reserve)) break;
        uint32_t i = atomic_fetch_add(&g_pred_next, 1);
        if (i >= g_pred_n) break;
        int r = pred_one(i);
        atomic_fetch_add(&g_pred_checked, 1);
        if (r < 0) break;
        setpriority(PRIO_PROCESS, 0, 10);
    }
    if (atomic_fetch_sub(&g_pred_in, 1) == 1 && !atomic_exchange(&g_pred_end, 1)) {   // the last one out, once (one that comes later finds none left)
        pthread_mutex_lock(&g_ps_mu); uint64_t end = g_ps_end; pthread_mutex_unlock(&g_ps_mu);
        VLOGQ(pso, "pipeline predictions: %u of %u taken, %u compiled into the store, %u dropped (%u a shader not in the library or the layer, refused or with no layout; "
             "%u on an .unfinished list; %u refused or failed while built; %u not written to the store); the store %u entries, %llu bytes on disk (at most %d MiB)",
             atomic_load(&g_pred_checked), g_pred_n, atomic_load(&g_pred_compiled), atomic_load(&g_pred_dropped), atomic_load(&g_pred_why_n[PRED_WHY_RESOLVE]),
             atomic_load(&g_pred_why_n[PRED_WHY_LISTED]), atomic_load(&g_pred_why_n[PRED_WHY_FAILED]), atomic_load(&g_pred_why_n[PRED_WHY_STORE]), atomic_load(&g_ps_n),
             (unsigned long long)end, VKA_ENV("DM_VK_PREDICT_MB", VKPR_MB));
    }
}
static void pred_mesh_summary(void) {
    if (atomic_load(&g_pred_planned) <= 0) {
        VLOGQ(pso, "mesh compute predictions: 0 planned, 0 built, 0 skipped (no boot plan)");
        return;
    }
    unsigned built = atomic_load(&g_mesh_built);
    VLOGQ(pso, "mesh compute predictions: %u planned, %u built, %u skipped (%u planned but not stored), %llu bytes added to the store",
          g_mesh_n, built, g_mesh_skip + g_mesh_n - built, g_mesh_n - built, (unsigned long long)atomic_load(&g_mesh_bytes));
}
// ---------- Play: a map miss made from the store ----------
static uint64_t rec_key(const uint8_t *rec, int i) { pwrec r; memcpy(&r, rec, sizeof r); return r.key[i]; }
// The recipe a graphics miss would record (pw_note's, without variants: what the predictor builds), and its hash. 0: not such a recipe
static int ps_recipe(vka_shader *const sh[VKA_NSTAGE], const vka_gkey *k, uint32_t klen, uint8_t rec[VKPS_RMAX], uint64_t *h) {
    if (sh[2] || sh[5] || sh[6] || sh[7] || klen > sizeof *k) return 0;
    pwrec r; memset(&r, 0, sizeof r); r.kind = VKA_PW_GFX; r.klen = klen;
    for (int i = 0; i < 5; i++) { if (sh[i] && vka_shader_is_variant(sh[i])) return 0; r.key[i] = sh[i] ? sh[i]->key : 0; }
    memcpy(rec, &r, sizeof r); memcpy(rec + sizeof r, k, klen);
    *h = vka_pw_hash(&r, k);
    return 1;
}
static int ps_has(vka_shader *const sh[VKA_NSTAGE], const vka_gkey *k, size_t len) {
    uint8_t rec[VKPS_RMAX]; uint64_t h; uint32_t klen = (uint32_t)(len - offsetof(gkey_full, k)), n = atomic_load_explicit(&g_ps_n, memory_order_acquire);
    if (!n || !ps_recipe(sh, k, klen, rec, &h)) return 0;
    uint32_t s = (uint32_t)h & (VKPR_SLOTS - 1);
    for (psent *e; (e = ps_next(h, (uint32_t)sizeof(pwrec) + klen, &s)); ) if (!atomic_load(&e->bad)) return 1;
    return 0;
}
// Entry e's pipeline for this create info: its blob read (pread: the file's pages, which the system may drop, not a heap the driver keeps), a cache made from it alone, the
// pipeline made from that cache with FAIL_ON_PIPELINE_COMPILE_REQUIRED (compiling nothing: a blob that does not hold this exact pipeline gives none), the cache destroyed.
// The full recipe is compared first: a hash shared with another recipe never crosses. A read error, a changed byte or no pipeline marks the entry bad
static VkPipeline ps_make(psent *e, const uint8_t *rec, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, cs_result *compute) {
    size_t n = sizeof(vkps_ent) + e->rlen + e->blen; uint8_t *b = malloc(n); VkPipeline p = VK_NULL_HANDLE; vkps_ent head;
    if (!b) return VK_NULL_HANDLE;
    int read = pread(g_ps_fd, b, n, (off_t)e->off) == (ssize_t)n;
    if (read) memcpy(&head, b, sizeof head);
    if (read && head.rlen == e->rlen && memcmp(b + sizeof head, rec, e->rlen)) { free(b); return VK_NULL_HANDLE; }   // (another recipe of the same hash: not this one's, not bad)
    if (read && head.rlen == e->rlen && head.blen == e->blen && vkps_sum(b + sizeof head, e->rlen, b + sizeof head + e->rlen, e->blen) == head.sum) {
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = e->blen, .pInitialData = b + sizeof head + e->rlen};
        VkPipelineCache c;
        if (vk.vkCreatePipelineCache(V.dev, &ci, NULL, &c) == VK_SUCCESS) {
            if (compute) {
                *compute = cs_create(c, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, sh[5], lay, 0, 0, 0);
                p = compute->p;
            } else p = graphics_from_cache(c, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, sh, lay, k);
            vk.vkDestroyPipelineCache(V.dev, c, NULL);
        }
    }
    free(b);
    if (!p) { atomic_store(&e->bad, 1); atomic_fetch_add(&g_ps_failed, 1); }
    return p;
}
// A frame-path miss (gfx_obtain) or the late-draw thread (as_main, bg 1: its time not the frame's): entry g (busy) made from the store and published, recorded as a pipeline the frame path made (pw_note:
// the next start builds it with the recorded keys). 0: the store does not hold this recipe or could not make it: the caller's normal path, as without the store
static int ps_obtain(gval *g, size_t len, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, uint64_t t_make, int bg) {
    uint8_t rec[VKPS_RMAX]; uint64_t h; uint32_t klen = (uint32_t)(len - offsetof(gkey_full, k)), n = atomic_load_explicit(&g_ps_n, memory_order_acquire);
    if (!n || !ps_recipe(sh, k, klen, rec, &h)) return 0;
    uint64_t t0 = now_ns(); VkPipeline p = VK_NULL_HANDLE; uint32_t s = (uint32_t)h & (VKPR_SLOTS - 1);
    for (psent *e; !p && (e = ps_next(h, (uint32_t)sizeof(pwrec) + klen, &s)); ) if (!atomic_load(&e->bad)) p = ps_make(e, rec, sh, lay, k, NULL);
    if (!p) return 0;
    uint64_t dns = now_ns() - t0;
    pw_note(VKA_PW_GFX, sh, k, klen, now_ns() - t_make);
    pthread_mutex_lock(&g_mu);
    g_ngfx++; g_made++; g_create_ms += dns / 1e6; if (!bg) { g_frame_made++; g_create_ns += dns; }
    __atomic_store_n(&g->p, p, __ATOMIC_RELEASE); __atomic_store_n(&g->busy, 0, __ATOMIC_RELEASE); pthread_cond_broadcast(&g_busy_cv);
    pthread_mutex_unlock(&g_mu);
    if (atomic_fetch_add(&g_ps_loads, 1) < 32)   // (the first ones: their cost)
        VLOGQ(pso, "predicted pipeline %016llx/%016llx made from the store in %.2f ms %s", (unsigned long long)rec_key(rec, 0), (unsigned long long)rec_key(rec, 1), dns / 1e6,
              bg ? "in the background (a late draw's)" : "on the frame path");
    return 1;
}

// cs_build publishes a hit and records it like any other pipeline used by a draw.
static int ps_load_cs(vka_shader *cs, const vka_layout *lay, int prewarm, cs_result *out) {
    pwrec r = mesh_recipe(cs->key);
    uint64_t t0 = now_ns(), h = vka_pw_hash(&r, NULL);
    uint32_t slot = (uint32_t)h & (VKPR_SLOTS - 1);
    vka_shader *sh[VKA_NSTAGE] = {[5] = cs};
    VkPipeline p = VK_NULL_HANDLE;
    int stored = 0;
    if (atomic_load_explicit(&g_ps_n, memory_order_acquire)) {
        for (psent *e; !p && (e = ps_next(h, sizeof r, &slot));) {
            stored = 1;
            if (!atomic_load(&e->bad)) p = ps_make(e, (const uint8_t *)&r, sh, lay, NULL, out);
        }
    }
    if (!p) {
        if (!prewarm) {
            int planned = 0;
            if (!stored && atomic_load(&g_pred_planned) > 0)
                for (unsigned i = 0; i < g_mesh_n; i++) {
                    if (rec_key(g_pred_buf + g_pred_off[i], 0) == cs->key) { planned = 1; break; }
                }
            VLOGQ(pso, "mesh compute %016llx draw-time miss: prediction %s; building synchronously", (unsigned long long)cs->key,
                  stored ? "stored but not loadable" : planned ? "planned but not stored" : "absent");
        }
        return 0;
    }
    uint64_t dns = now_ns() - t0;
    atomic_fetch_add(&g_ps_loads, 1);
    VLOGQ(pso, "mesh compute %016llx made from the prediction store in %.2f ms (%s)", (unsigned long long)cs->key, dns / 1e6, prewarm ? "prewarm" : "draw");
    return 1;
}
