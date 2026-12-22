// Prewarm resolves all stages of a key against one mapping. With an empty prepared library the
// layer owns the original task/mesh entry. Pin it until layer_make has copied that entry.
static const vka_shlib *pw_library(vka_lyh **held) {
    *held = NULL;
    if (!lib_ready()) return NULL;
    if (!g_lib_empty) return &g_lib;
    *held = vka_ly_get(&g_ly);
    return *held ? (*held)->obj : NULL;
}
// A key the prepared library lacks is NULL here, as layer_make's is for the layer: vka_shader_by_key then asks the layer, and a key neither has counts as
// incompatible in the prewarm's summary. vka_shader_make on such a key recorded a bad shader and printed "not in the shader library; its draws are skipped" for
// every shader the prewarm list takes from the layer (Ocarina of Time on a kept library: the first 64 at every launch, each then made from the layer; no draw skipped)
// A sampled keep plays the layer's entry of a stage where it differs from the kept library's (vka_prog_shaders, vka_kept_layer_wins), another shader object than the kept
// entry's. The prewarm takes that one too, so its pipelines are made with the others before play: it used to make the kept entry's, and each differing shader's
// pipelines were compiled at its first draw (0.3.45-aw36, Ocarina of Time's rewritten raw-load vertex shaders: 5 to 7 pipelines and 3 to 9 s in one frame in Castle Town).
// NULL = the kept library's shader is the one played (no sampled keep, the layer lacks the key or has the same bytes), or the layer's was refused.
// Not covered: a program that lacks a stage in the kept library takes every stage the layer has, also of the same bytes; a prewarm record is resolved a key at a time
static int pw_layer_differs(const vka_shlib *layer, const dmsh_vk_entry *e, const dmsh_vk_entry *main_entry) {
    return vka_kept_layer_wins(g_kept, 0, 1, vka_shlib_entry_hash(layer, e) == vka_shlib_entry_hash(&g_lib, main_entry));
}
static vka_shader *pw_layer_shader(uint64_t key) {
    if (g_kept != VKA_KEPT_SAMPLED) return NULL;
    const dmsh_vk_entry *mk = vka_shlib_find(&g_lib, key);
    vka_lyh *LH = mk ? vka_ly_get(&g_ly) : NULL;
    const dmsh_vk_entry *en = LH ? vka_shlib_find(LH->obj, key) : NULL;
    vka_shader *s = en && pw_layer_differs(LH->obj, en, mk) ? layer_make(LH->obj, key) : NULL;
    vka_ly_put(&g_ly, LH);
    return s;
}
static vka_shader *pw_make_shader(const vka_shlib *L, uint64_t key) {
    if (L == &g_lib && !vka_shlib_find(L, key)) return NULL;
    if (L == &g_lib) { vka_shader *s = pw_layer_shader(key); if (s) return s; }
    return L == &g_lib ? vka_shader_make(L, key) : layer_make(L, key);
}
// Each generated stage has one of the key tags (vka_memu.h vka_memu_tag: three forms, each in two vertex orders, and those with a primitive ID). An ordinary key takes precedence.
// The caller checks the literal key before checking these possible parents in order.
static const dmsh_vk_entry *pw_memu_parent(const vka_shlib *L, uint64_t key, int form) {
    if (vka_memu_tag_pid(form) > 1 && !vka_memu_tag_vs(form)) return NULL;   // (one compute form with the primitive ID, whatever its location)
    const dmsh_vk_entry *e = vka_shlib_find(L, key ^ vka_memu_tag(form));
    if (!e || (e->stage != DMSH_VK_STAGE_TS && e->stage != DMSH_VK_STAGE_MS)) return NULL;
    if (vka_memu_tag_gl(form) && !(e->flags & DMSH_VK_F_GL_DEPTH)) return NULL;
    if ((vka_memu_tag_vs(form) || vka_memu_tag_soa(form) || vka_memu_tag_pid(form)) && e->stage != DMSH_VK_STAGE_MS) return NULL;   // (a task shader has no vertex shader and one vertex order)
    return e;
}
static vka_shader *pw_resolve_shader(const vka_shlib *L, uint64_t key) {
    if (V.memu && !vka_shlib_find(L, key)) {
        for (int i = 0; i < VKA_MEMU_NFORM; i++) {
            const dmsh_vk_entry *e = pw_memu_parent(L, key, i);
            if (!e) continue;
            vka_shader *s = pw_make_shader(L, e->key);
            if (!s) continue;
            vka_shader *derived = vka_memu_tag_vs(i) ? vka_memu_vs_of(s, vka_memu_tag_soa(i), vka_memu_tag_pid(i)) : vka_memu_cs_of(s, vka_memu_tag_gl(i), vka_memu_tag_soa(i), vka_memu_tag_pid(i));
            if (derived) return derived;
            break;
        }
        for (int loc = 0; loc < 32; loc++) {   // a pixel shader that reads a mesh program's primitive ID there
            const dmsh_vk_entry *e = vka_shlib_find(L, key ^ vka_memu_tag_fs(loc));
            if (e && e->stage == DMSH_VK_STAGE_FS) return vka_memu_fs_of(pw_make_shader(L, e->key), loc);
        }
    }
    return pw_make_shader(L, key);
}
vka_shader *vka_shader_by_key(uint64_t key) {
    vka_lyh *held;
    const vka_shlib *L = pw_library(&held);
    vka_shader *s = L ? pw_resolve_shader(L, key) : NULL;
    vka_ly_put(&g_ly, held);
    if (!s && L == &g_lib) {
        held = vka_ly_get(&g_ly);
        if (held) s = pw_resolve_shader(held->obj, key);
        vka_ly_put(&g_ly, held);
    }
    return s;
}
int vka_shader_memu_key(uint64_t key) {
    vka_lyh *held;
    const vka_shlib *L = pw_library(&held);
    int derived = 0;
    if (L && !vka_shlib_find(L, key))
        for (int i = 0; i < VKA_MEMU_NFORM && !derived; i++) derived = pw_memu_parent(L, key, i) != NULL;
    vka_ly_put(&g_ly, held);
    return derived;
}

int vka_shader_lib_has(uint64_t key) { return lib_ready() && vka_shlib_find(&g_lib, key) != NULL; }

// Stage identity only. Scanning declarations during the hold must not make shader modules.
int vka_predict_stage(uint64_t key) {
    const dmsh_vk_entry *e = g_lib.h ? vka_shlib_find(&g_lib, key) : NULL;
    if (e) return vka_nvn_stage(e->stage);
    vka_lyh *h = vka_ly_get(&g_ly);
    e = h ? vka_shlib_find(h->obj, key) : NULL;
    int stage = e ? vka_nvn_stage(e->stage) : -1;
    vka_ly_put(&g_ly, h);
    return stage;
}

// A private parent for a prediction. Borrow the selected library and build the same corrected binding records as play.
// Compute conversion needs neither a live parent module nor a constant buffer. The caller releases the borrow after using the derived shader.
vka_shader *vka_memu_parent_open(uint64_t key, vka_lyh **held) {
    const vka_shlib *lib = pw_library(held);
    const dmsh_vk_entry *e = lib ? vka_shlib_find(lib, key) : NULL;
    if (lib == &g_lib && (!e || g_kept == VKA_KEPT_SAMPLED)) {
        *held = vka_ly_get(&g_ly);
        const vka_shlib *layer = *held ? (*held)->obj : NULL;
        const dmsh_vk_entry *le = layer ? vka_shlib_find(layer, key) : NULL;
        if (le && (!e || pw_layer_differs(layer, le, e))) { e = le; lib = layer; }
    }
    vka_shader *s = e && (e->stage == DMSH_VK_STAGE_MS || e->stage == DMSH_VK_STAGE_TS) ? make_new(lib, key, 1) : NULL;
    if (s && !s->bad) return s;
    free(s); vka_ly_put(&g_ly, *held); *held = NULL;
    return NULL;
}
void vka_memu_parent_close(vka_shader *s, vka_lyh *held) {
    free(s); vka_ly_put(&g_ly, held);
}
