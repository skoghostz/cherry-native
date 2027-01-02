// Shaders of the Vulkan replay: the game's library (android/SHADERS.md), its entries as VkShaderModules, and NVN programs resolved to one shader per stage.
// The library is <pack folder>/shaders/v-<DMSH_VK_CHAIN>/dmsh_vk.lib beside its inputs.tsv (the pack folder is the one the modules came from, dm_module_dir), or the file
// DM_VK_SHLIB names. One whose chain, Vulkan chain or game is not this host's is refused with a [RED] line: the game runs on with no draws. While this version's library is
// not in the pack yet (the app's delta update makes it, android/SHADERS.md#delta-updates), another v-<V>/ of the pack whose header carries this host's DMSH_VK_ABI is played
// instead (the newest): what the replay reads of it is the same; the new library is taken from the next start. Modules are made at a program's first draw (the submit
// thread), not at nvnProgramSetShaders
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_memu_spv.h"
#include "../nvn/nvn_mtl.h"
#include "../nvn/dmsh_chain.h"
#include "../nvn/dmsh_chain_vk.h"
#include "game_profile.h"
#include "vka_spvpatch.h"
#include "vka_tess.h"
#include "vka_er_foliage.h"
#include "vka_er_haze.h"
#include "vka_layerreq.h"
#include "vka_cachefile.h"
#include "vka_modmap.h"
#include "vka_psogate.h"
#include "vka_depth_copy_spv.h"
#include "plat/plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include "vka_mixed_binding.h"

static vka_shlib g_lib; static int g_lib_state;   // 0 not tried, 1 loaded, -1 none
static int g_lib_empty; static dmsh_vk_header g_lib_empty_h;   // no library in the pack: an empty one played, every shader from the run-time layer (lib_load)
static const char *layer_root(void); static void layer_map(const char *root);
static void layer_drop(void *obj) { vka_shlib_close(obj); free(obj); }
static vka_lylife g_ly = VKA_LYLIFE_INIT(layer_drop);   // the run-time layer's mappings (vka_layerreq.h): the current one, and replaced ones while a lookup still holds them
static _Atomic unsigned g_layer_gen; static time_t g_layer_mt, g_layer_polled; static off_t g_layer_sz; static unsigned g_layer_n;
static char g_lib_path[1024];                       // the library loaded (vka_shader_lib_path)
static int g_kept;                                  // the library is one a chain move kept (sampled-keep.json beside it, lib_load; VKA_KEPT_*): the layer verifies the shaders played (vka_prog_shaders)
static _Atomic int g_check_due;                     // DM_VK_SHLIB_CHECK: the check is to run (lib_ready)
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

// How each stage runs the subgroup operations of a library built for sg lanes (DMSH_VK_F_SUBGROUP shaders). A module built for 64 lanes splits ballots and shuffles into
// 32-lane halves, so it is right on 32 or 64 lanes; one built for n lanes, on n. Per stage, in this order: no subgroup operations in the stage on this device = rewritten
// as one-invocation subgroups (single_lane); a size the library is right for that the device may vary and lets a pipeline pin (subgroupSizeControl, the stage in
// requiredSubgroupSizeStages) = pinned to it (VkPipelineShaderStageRequiredSubgroupSizeCreateInfo, vka_pso.c); the device's fixed size right for the library = as built;
// otherwise (a wrong or varying size that cannot be pinned) = one-invocation subgroups too. Mesa Turnip on the Adreno 840 reports 128 lanes (64-128) with fragment and
// compute pinnable: before this, every stage ran the 64-lane modules at up to 128 lanes (black cave walls in DKB); now fragment and compute are pinned to 64 and the
// vertex, tessellation and geometry stages run one-lane subgroups, as on Qualcomm's driver (which has none in those stages). DM_VK_SUBGROUP_PIN (restart): 0 = no pinning,
// 1 = every stage the device lets pin (default), any other value = a VkShaderStageFlags mask of the stages that may pin (0x30: fragment and compute)
static uint32_t g_sg_pin[8]; static uint8_t g_sg_one[8];   // by DMSH_VK_STAGE_*
static const uint32_t g_stage_bit[8] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
                                        VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT};
static void sg_plan(unsigned sg) {
    static const char *const nm[8] = {"vertex", "tess control", "tess evaluation", "geometry", "fragment", "compute", "task", "mesh"};
#define SG_OK(n) (sg == 64 ? ((n) == 32 || (n) == 64) : (n) == sg)
    unsigned pin = 0; int pm = VKA_ENV("DM_VK_SUBGROUP_PIN", 1); uint32_t pin_stages = pm == 1 ? V.subgroup_req_stages : V.subgroup_req_stages & (uint32_t)pm;
    if (V.subgroup_min != V.subgroup_max && pin_stages)
        for (unsigned c = sg; c >= 32 && !pin; c /= 2) if (SG_OK(c) && c >= V.subgroup_min && c <= V.subgroup_max) pin = c;
    // Turnip's geometry stage computes subgroup operations wrong at a pinned 64 (T30, Mesa 26.3: DKB's terrain culling GS 5d537f7630ec3671 left the cave walls black; one-lane
    // subgroups there drew them right, with every other stage pinned). Eden leaves geometry out of Turnip's subgroup stages too. DM_VK_SUBGROUP_GS (restart): 0 = the geometry
    // stage runs one-lane subgroups, 1 = as the device reports; default 0 on VK_DRIVER_ID_MESA_TURNIP, 1 on other drivers
    uint32_t stages = V.subgroup_stages;
    if (!VKA_ENV("DM_VK_SUBGROUP_GS", V.driver_id != VK_DRIVER_ID_MESA_TURNIP)) stages &= ~(uint32_t)VK_SHADER_STAGE_GEOMETRY_BIT;
    char q[256]; size_t qn = 0; q[0] = 0; int one_new = 0;
    for (int i = 0; i < 8; i++) {
        if (i >= DMSH_VK_STAGE_TS && !V.mesh) continue;
        uint32_t b = g_stage_bit[i]; g_sg_pin[i] = 0; g_sg_one[i] = 0;
        if (!(stages & b)) g_sg_one[i] = 1;
        else if (pin && (pin_stages & b)) g_sg_pin[i] = pin;
        else if (!SG_OK(V.subgroup_size) || V.subgroup_min != V.subgroup_max) g_sg_one[i] = 1, one_new = 1;
        qn += (size_t)snprintf(q + qn, sizeof q - qn, "%s%s %s", i ? ", " : "", nm[i], g_sg_one[i] ? "one lane" : g_sg_pin[i] ? (pin == 64 ? "pinned 64" : "pinned 32") : "as built");
        if (qn >= sizeof q) qn = sizeof q - 1;
    }
#undef SG_OK
    VLOGQ(shader, "subgroup shaders (built for %u lanes; the device's %u, %u-%u, pinnable in %#x, pinned in %#x): %s", sg, V.subgroup_size, V.subgroup_min, V.subgroup_max, V.subgroup_req_stages, pin ? pin_stages : 0, q);
    if (one_new) VLOGQ(shader, "subgroup shaders: stages whose subgroup size is wrong for the library or varies unpinned run them as one-invocation subgroups");
}
uint32_t vka_shader_sg_pin(int stage) { return stage >= 0 && stage < 8 ? g_sg_pin[stage] : 0; }

// Compute shaders' subgroup shuffles through workgroup memory (the library's DMSH_VK_MOD_SHUFFLE_LDS modules, vk_android_spv.py shuffle_lds). Turnip has no
// arbitrary-index shuffle instruction: ir3 makes each OpGroupNonUniformShuffle a loop of rotates, one pass per distinct (index - lane) in the subgroup, and the translator's
// LDSM / MOVM gathers take up to 24 (agl's upscaler network in DKB, 14a8aaf3e0a9edbd: 10.7 ms a dispatch on the Adreno 840, 2.0 ms with the module through workgroup
// memory). Qualcomm's driver shuffles natively and runs the base module faster (1.7 ms against 1.9). DM_VK_SHUFFLE_LDS (restart): 1 = those modules, 0 = the base ones;
// default 1 on VK_DRIVER_ID_MESA_TURNIP, 0 on other drivers. Needs DMSH_VK_SHARED_MAX bytes of shared memory (the library keeps the modules within it).
// Those modules index workgroup memory by SubgroupId * SubgroupSize + lane. A shader whose subgroup operations run as one-invocation subgroups (single_lane) takes the
// base module instead (cs_variant): the rewrite makes SubgroupSize 1 and the lane 0 but leaves SubgroupId, so every invocation of a subgroup would share one slot
static int g_shuffle_lds = -1;
static void shuffle_plan(void) {
    const char *ev = getenv("DM_VK_SHUFFLE_LDS");
    int want = ev && *ev ? atoi(ev) != 0 : V.driver_id == VK_DRIVER_ID_MESA_TURNIP;
    int fits = V.props.limits.maxComputeSharedMemorySize >= DMSH_VK_SHARED_MAX;
    g_shuffle_lds = want && fits;
    VLOGQ(shader, "compute subgroup shuffles: %s", g_shuffle_lds ? "through workgroup memory where the library has the module (DM_VK_SHUFFLE_LDS=0: the instruction)"
         : want ? "the instruction (the device's shared memory is under DMSH_VK_SHARED_MAX)" : "the instruction (DM_VK_SHUFFLE_LDS=1: through workgroup memory)");
}
// Half-subgroup shuffles as broadcasts (vka_spv_half_bcast: ir3 makes each shuffle a loop of rotates, a constant lane is one broadcast). Only where the stage the module runs
// in has exactly 64 lanes (pinned by sg_plan, or the device's fixed size) and the device has ballot there, on a 64-lane library. DM_VK_HALF_BCAST (restart): 0 = off;
// 1 = the modules of task and mesh shaders (default on VK_DRIVER_ID_MESA_TURNIP, 0 on other drivers: Qualcomm's shuffles natively); any other value = a VkShaderStageFlags
// mask of the library stages whose modules take it (0xe0 adds compute's base modules, 0xd0 pixel shaders: measure those first). Only task / mesh were measured: Ocarina of
// Time's grass, mesh draws through compute on the Adreno 740, GPU busy about 1.7 ms (6 %) lower a frame
static uint32_t g_hb_stages;   // VkShaderStageFlags of library stages (sg_plan)
static void half_bcast_plan(unsigned sg) {
    int v = VKA_ENV("DM_VK_HALF_BCAST", V.driver_id == VK_DRIVER_ID_MESA_TURNIP);
    g_hb_stages = sg != 64 || !(V.subgroup_ops & VK_SUBGROUP_FEATURE_BALLOT_BIT) ? 0 : v == 1 ? VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT : (uint32_t)v;
    if (g_hb_stages) VLOGQ(shader, "half-subgroup shuffles as broadcasts: in the modules of library stages %#x that run at 64 lanes (DM_VK_HALF_BCAST=0: off)", g_hb_stages);
    else if (v) VLOGQ(shader, "half-subgroup shuffles as broadcasts: off (%s)", sg != 64 ? "the library is not built for 64 lanes" : "no ballot on this device");
}
static int runs_64(int stage) {   // the stage's subgroups have exactly 64 lanes: pinned to 64, or the device's fixed size
    return stage >= 0 && stage < 8 && !g_sg_one[stage] && (V.subgroup_stages & g_stage_bit[stage]) &&
           (g_sg_pin[stage] == 64 || (!g_sg_pin[stage] && V.subgroup_min == 64 && V.subgroup_max == 64));
}
static void half_bcast(uint64_t key, int run, int lib_stage, uint32_t **w, size_t *nb) {
    if (lib_stage < 0 || lib_stage >= 8 || !(g_hb_stages & g_stage_bit[lib_stage]) || !runs_64(run)) return;
    size_t on = 0; int n = 0; char e[256] = ""; uint32_t *o = vka_spv_half_bcast(*w, *nb / 4, &on, &n, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int c; if (atomic_fetch_add(&c, 1) < 8) VRED("shader %016llx: half-subgroup shuffles not rewritten: %s", (unsigned long long)key, e); } return; }
    static _Atomic int c; if (atomic_fetch_add(&c, 1) < 8) VLOGQ(shader, "shader %016llx: %d half-subgroup shuffles as broadcasts (DM_VK_HALF_BCAST)", (unsigned long long)key, n);
    free(*w); *w = o; *nb = on * 4;
}
// DM_VK_ONE_LANE_BASE (restart; default 1): 1 = a one-lane compute shader takes the base module, and single_lane leaves a module that addresses whole subgroups as built;
// 0 = neither (the shuffle module is rewritten like any other)
static _Atomic int g_one_lane_base = -1;
static int one_lane_base(void) {
    if (g_one_lane_base < 0) { const char *ev = getenv("DM_VK_ONE_LANE_BASE"); g_one_lane_base = !(ev && *ev && !atoi(ev)); }
    return g_one_lane_base;
}
static int one_lane_forced(uint64_t key);
static int runs_one_lane(uint64_t key, int stage) { return stage >= 0 && stage < 8 && (g_sg_one[stage] || one_lane_forced(key)); }   // single_lane rewrites its modules
static int one_lane_pick_base(const vka_shader *s) { return (s->e->flags & DMSH_VK_F_SUBGROUP) && one_lane_base() && runs_one_lane(s->key, s->e->stage); }
// The compute module variant a pipeline of s uses: DMSH_VK_MOD_SHUFFLE_LDS where the device takes it and the shader does not run as one lane, else the base
static int cs_variant(const vka_shader *s) {
    if (g_shuffle_lds < 0) shuffle_plan();
    if (s->e->stage != DMSH_VK_STAGE_CS || !g_shuffle_lds || !vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_SHUFFLE_LDS)) return DMSH_VK_MOD_BASE;
    if (!one_lane_pick_base(s)) return DMSH_VK_MOD_SHUFFLE_LDS;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t seen[32]; static int nseen; int fresh = 1;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < nseen; i++) if (seen[i] == s->key) fresh = 0;
    if (fresh && nseen < 32) seen[nseen++] = s->key; else fresh = 0;
    pthread_mutex_unlock(&mu);
    if (fresh) VLOGQ(shader, "shader %016llx: the base module (one-invocation subgroups; DM_VK_ONE_LANE_BASE)", (unsigned long long)s->key);
    return DMSH_VK_MOD_BASE;
}
VkShaderModule vka_shader_cs_module(vka_shader *s) {
    VkShaderModule m = cs_variant(s) == DMSH_VK_MOD_SHUFFLE_LDS ? vka_shader_module(s, DMSH_VK_MOD_SHUFFLE_LDS) : VK_NULL_HANDLE;
    return m ? m : vka_shader_module(s, DMSH_VK_MOD_BASE);   // (that module not made: logged by vka_shader_module; the base one)
}

const char *vka_shader_lib_path(void) { return g_lib_path; }
unsigned vka_shader_lib_differs(void) { return g_lib_state > 0 ? g_lib.differs : 0; }

static int lib_load(void) {
    if (g_lib_state) return g_lib_state > 0;
    g_lib_state = -1;
    char path[1024], err[256]; const char *e = getenv("DM_VK_SHLIB"); const char *dir = dm_module_dir(); dir = dir && *dir ? dir : ".";
    if (e && *e) snprintf(path, sizeof path, "%s", e);
    else snprintf(path, sizeof path, "%s/shaders/" DMSH_VK_DIR_PREFIX "%s/" DMSH_VK_LIB_FILE, dir, DMSH_VK_CHAIN);
    int have = !access(path, R_OK) && vka_shlib_open(&g_lib, path, DMSH_CHAIN, DMSH_VK_CHAIN, DM_GAME_ID, DMSH_VK_ABI, err, sizeof err);
    if (!have && !(e && *e)) {   // this version's library not in the pack (yet): the newest other v-<V>/ that this host reads the same (its ABI), else the newest of a compatible older ABI
        char why[256]; snprintf(why, sizeof why, "%s", access(path, R_OK) ? "missing" : err);
        char sd[1024], best[1024] = "", cbest[1024] = "", old[1024] = ""; time_t bt = 0, cbt = 0, ot = 0; snprintf(sd, sizeof sd, "%s/shaders", dir);
        DIR *d = opendir(sd); struct dirent *de;
        while (d && (de = readdir(d))) {
            if (strncmp(de->d_name, DMSH_VK_DIR_PREFIX, strlen(DMSH_VK_DIR_PREFIX))) continue;
            char p[1024]; struct stat st; vka_shlib t; char e2[256];
            if (snprintf(p, sizeof p, "%s/%s/" DMSH_VK_LIB_FILE, sd, de->d_name) >= (int)sizeof p || stat(p, &st) || !strcmp(p, path)) continue;
            if (vka_shlib_open(&t, p, DMSH_CHAIN, DMSH_VK_CHAIN, DM_GAME_ID, DMSH_VK_ABI, e2, sizeof e2)) {
                int compat = t.by_abi == 2; vka_shlib_close(&t);
                if (compat) { if (!*cbest || st.st_mtime > cbt) { snprintf(cbest, sizeof cbest, "%s", p); cbt = st.st_mtime; } }
                else if (!*best || st.st_mtime > bt) { snprintf(best, sizeof best, "%s", p); bt = st.st_mtime; }
                continue;
            }
            // A library made before the abi field (all zero): its ABI is not known, so it is the last resort, played with a warning rather than nothing drawn
            // (the user's choice: never block Play on it; the app suggests one more shader update, after which updates are deltas of the same ABI)
            int legacy = vka_shlib_open(&t, p, NULL, NULL, DM_GAME_ID, NULL, e2, sizeof e2);
            if (legacy) { static const char z[12]; legacy = !memcmp(t.h->abi, z, sizeof z); vka_shlib_close(&t); if (!legacy) snprintf(e2, sizeof e2, "another ABI than this host's %s", DMSH_VK_ABI); }
            if (!legacy) { VLOGQ(shader, "shader library %s not usable here: %s", p, e2); continue; }
            if (!*old || st.st_mtime > ot) { snprintf(old, sizeof old, "%s", p); ot = st.st_mtime; }
        }
        if (d) closedir(d);
        if (!*best && *cbest) snprintf(best, sizeof best, "%s", cbest);   // (an older ABI's library: after every one of the host's own ABI)
        if (*best && vka_shlib_open(&g_lib, best, DMSH_CHAIN, DMSH_VK_CHAIN, DM_GAME_ID, DMSH_VK_ABI, err, sizeof err)) {
            char v[17], a[13]; vka_shlib_str(g_lib.h->vk_chain, v); memcpy(a, g_lib.h->abi, 12); a[12] = 0;
            if (g_lib.by_abi == 2) VLOG("shader library %s: this host's version %s is %s (the app's shader update makes it); playing version %s, of the older ABI %s that this host's %s "
                                        "still plays (vka_abi_compat.h: differences %#x)", path, DMSH_VK_CHAIN, why, v, a, DMSH_VK_ABI, g_lib.differs);
            else VLOG("shader library %s: this host's version %s is %s (the app's shader update makes it); playing version %s, the same ABI %s", path, DMSH_VK_CHAIN, why, v, DMSH_VK_ABI);
            snprintf(path, sizeof path, "%s", best); have = 1;
        } else if (!*best && *old && vka_shlib_open(&g_lib, old, NULL, NULL, DM_GAME_ID, NULL, err, sizeof err)) {
            char v[17]; vka_shlib_str(g_lib.h->vk_chain, v);
            VRED("shader library %s: this host's version %s is %s; playing version %s, made before versioned shader updates (no ABI in its header, this host's is %s): "
                 "it may draw wrong. Update the shaders once in the app; later updates are then partial", path, DMSH_VK_CHAIN, why, v, DMSH_VK_ABI);
            snprintf(path, sizeof path, "%s", old); have = 1;
        } else if (layer_root()) {
            // No library at all, but the run-time layer may make every shader the game asks for (android/SHADERS.md "Shaders the library lacks"): an empty library of this
            // host's header, so every key is a miss (noted, requested, its draws skipped until the layer has it). Its translator answers are the ones this host's tools build
            // the layer with (DMSH_VK_SUBGROUP_SIZE, DMSH_VK_SSBO_ALIGN), so the subgroup plan below is the layer's
            char e2[256];
            if (!vka_shlib_empty(&g_lib, &g_lib_empty_h, DMSH_CHAIN, DMSH_VK_CHAIN, DM_GAME_ID, DMSH_VK_ABI, DMSH_VK_SUBGROUP_SIZE,
                                 V.sb_align > DMSH_VK_SSBO_ALIGN ? (unsigned)V.sb_align : DMSH_VK_SSBO_ALIGN /* vk_android_build.py device_ssbo_align */, e2, sizeof e2)) {
                VRED("no shader library at %s and no empty one made (%s): nothing is drawn", path, e2); return 0; }
            VRED("no shader library at %s (the pack's shaders/" DMSH_VK_DIR_PREFIX "%s: %s) and none of another version with this host's ABI %s: playing with an empty one; the shader "
                 "layer (%s) makes each shader the game asks for while it runs, and the draws and dispatches that need one are skipped until it has it", path, DMSH_VK_CHAIN, why, DMSH_VK_ABI, layer_root());
            g_lib_empty = 1; have = 1;
        } else { VRED("no shader library at %s (the pack's shaders/" DMSH_VK_DIR_PREFIX "%s: %s) and none of another version with this host's ABI %s: nothing is drawn", path, DMSH_VK_CHAIN, why, DMSH_VK_ABI); return 0; }
    }
    if (!have) { VRED("shader library %s refused: %s; nothing is drawn", path, access(path, R_OK) ? "missing" : err); return 0; }
    if (!g_lib_empty) snprintf(g_lib_path, sizeof g_lib_path, "%s", path);   // (empty: none named, vcap_shlib_path)
    if (!g_lib_empty) {   // a library a sample kept (android/SHADERS.md "Sampled keep"): one stat at the load, never in a draw
        char kp[1100]; const char *sl = strrchr(path, '/');
        FILE *kf = sl && snprintf(kp, sizeof kp, "%.*s/sampled-keep.json", (int)(sl - path), path) < (int)sizeof kp ? fopen(kp, "r") : NULL;
        if (kf) { char kb[1024]; size_t kn = fread(kb, 1, sizeof kb - 1, kf); fclose(kf); kb[kn] = 0; g_kept = vka_kept_kind(kb); }
        if (g_kept == VKA_KEPT_KNOWN) VLOGQ(shader, "shader layer: the library was kept through a known transition: played as this version's, its shaders are not asked of the layer");
        else if (g_kept) VLOGQ(shader, "shader layer: the library is a sampled keep: the shaders played are asked of the layer to verify them, and a differing one is the layer's");
    }
    // The translator's answers in the header against this device: modules built for 64-lane subgroups split ballots and shuffles into 32-lane halves, so they are right on
    // 32 or 64 lanes; storage buffers are bound rounded down to ssbo_align, which the device's alignment must divide (android/SHADERS.md "Translator answers")
    unsigned sg = g_lib.h->subgroup_size ? g_lib.h->subgroup_size : 32, sa = g_lib.h->ssbo_align;
    sg_plan(sg); shuffle_plan(); half_bcast_plan(sg);
    if (sa && (sa % V.sb_align)) { VRED("shader library %s refused: built for storage buffers at %u-byte boundaries, the device needs %llu; nothing is drawn", path, sa, (unsigned long long)V.sb_align); vka_shlib_close(&g_lib); return 0; }
    char inputs[17]; vka_shlib_str(g_lib.h->inputs, inputs);
    VLOGQ(shader, "shader library %s: %u shaders, %u modules, %.1f MB (chain %s, Vulkan chain %s, inputs %s; %u-lane subgroups, storage buffers at %u)", g_lib_empty ? "(none: empty, the shader layer only)" : path,
         g_lib.h->entry_count, g_lib.h->mod_count, g_lib.size / 1e6, DMSH_CHAIN, DMSH_VK_CHAIN, inputs, sg, sa ? sa : 1);
    g_lib_state = 1;
    // An earlier run's layer at once, not at the first present's poll: the prewarm threads take their shaders from it (vka_shader_by_key). Until 2026-11-24 only for a
    // pack without a library; with one, a prewarm record whose shader the layer holds was resolved before the layer was mapped (about 9 s in), counted "incompatible",
    // marked bad and dropped at the save, and its pipeline compiled on the frame path at its first draw: Ocarina of Time's 39 seed records with a layer vertex shader on
    // every start, among them the 22 pipelines of a first Peahat kill (4.6 s). layer_map returns at once without a layer root or file
    layer_map(layer_root());
    const char *ck = getenv("DM_VK_SHLIB_CHECK");
    if (ck && atoi(ck)) atomic_store(&g_check_due, 1);   // (run by lib_ready without g_mu: the check makes shaders, which take it)
    return 1;
}
// lib_load under g_mu, then DM_VK_SHLIB_CHECK's check once the library is in (on the caller's thread, g_mu released). 1 = a library is played
static int lib_ready(void) {
    pthread_mutex_lock(&g_mu); int ok = lib_load(); pthread_mutex_unlock(&g_mu);
    if (ok && atomic_exchange(&g_check_due, 0)) vka_shlib_check_all(&g_lib);
    return ok;
}
// The library played as one number: FNV-1a of its header (chains, game, profile inputs, table sizes, blob size, ABI), which every rebuild or shader update changes. 0 = none.
// With no library (the empty one, every shader from the run-time layer) the empty header is the same in every run, so the layer's header is hashed after it (its inputs
// digest, entry count and blob size change whenever the packer adds or rebuilds a shader); without a layer yet, the empty header alone, as before. The pipeline cache reads
// the id once, when it opens at the start (vka_pso.c pc_open_once, after lib_load mapped an earlier run's layer), and stamps its file with it: a later start whose layer
// changed compares the shaders the stamp lists (vka_pckeep.h vka_pck_decide, by vka_shader_content) instead of reading the file as the same library's, so the pipelines of
// layer entries rebuilt since are counted stale. A layer mapped while the game runs does not change the run's stamp
static uint64_t fnv(const void *p, size_t n, uint64_t h) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull; return h; }
uint64_t vka_shader_lib_id(void) {
    pthread_mutex_lock(&g_mu);   // (lib_load and layer_map change g_lib and the layer under g_mu)
    uint64_t h = 0;
    if (lib_load()) {
        h = fnv(g_lib.h, sizeof *g_lib.h, 1469598103934665603ull);
        vka_lyh *LH = g_lib_empty ? vka_ly_get(&g_ly) : NULL;
        if (LH) { const vka_shlib *LY = LH->obj; h = fnv("layer", 5, h); h = fnv(LY->h, sizeof *LY->h, h); }
        vka_ly_put(&g_ly, LH);
        if (!h) h = 1;
    }
    pthread_mutex_unlock(&g_mu);
    return h;
}

// ---------- Static memory: buffers that live as long as the process ----------
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *ptr; VkDeviceSize size, used; } stblk;
static stblk g_st;
int vka_static(VkDeviceSize n, VkDeviceSize align, vka_span *out) {
    if (!align) align = 16;
    pthread_mutex_lock(&g_mu);
    VkDeviceSize o = (g_st.used + align - 1) / align * align;
    if (!g_st.buf || o + n > g_st.size) {
        stblk b = {0}; b.size = n > (4u << 20) ? (n + 0xFFFF) & ~(VkDeviceSize)0xFFFF : 4u << 20;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = b.size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
        VkMemoryRequirements mr; void *p = NULL; uint32_t t = UINT32_MAX;
        int created = !vk.vkCreateBuffer(V.dev, &bi, NULL, &b.buf), allocated = 0;
        if (created) {
            vk.vkGetBufferMemoryRequirements(V.dev, b.buf, &mr);
            t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
            allocated = t != UINT32_MAX && !vk.vkAllocateMemory(V.dev, &ai, NULL, &b.mem);
            if (!allocated || vk.vkBindBufferMemory(V.dev, b.buf, b.mem, 0) || vk.vkMapMemory(V.dev, b.mem, 0, VK_WHOLE_SIZE, 0, &p)) p = NULL;
        }
        if (!p) {
            if (created) vk.vkDestroyBuffer(V.dev, b.buf, NULL);
            if (allocated) vk.vkFreeMemory(V.dev, b.mem, NULL);
            pthread_mutex_unlock(&g_mu);
            VRED("static block of %llu bytes not allocated", (unsigned long long)b.size);
            return 0;
        }
        b.ptr = p; g_st = b; o = 0;   // the old block stays (its buffers are still bound by shaders)
    }
    g_st.used = o + n; *out = (vka_span){g_st.buf, g_st.ptr + o, o};
    pthread_mutex_unlock(&g_mu);
    return 1;
}

// ---------- Physical pointers without 64-bit integers (vka_spv_i64_ptr), on a device that reports no shaderInt64 ----------
// The GPL shader parts key on the words sent to the driver. This hook sits under the rewrites, so the early and late pool-read modules and every variant get their own ID.
static vka_modmap g_mod_ids; static pthread_mutex_t g_mod_mu = PTHREAD_MUTEX_INITIALIZER;
static PFN_vkCreateShaderModule g_id_csm; static PFN_vkDestroyShaderModule g_id_dsm;
static VkResult VKAPI_CALL csm_id(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    VkResult r = g_id_csm(d, ci, a, m);
    if (r) return r;
    uint64_t id = vka_mod_id(ci->pCode, ci->codeSize);
    pthread_mutex_lock(&g_mod_mu);
    int ok = vka_modmap_add(&g_mod_ids, (uint64_t)*m, id);
    pthread_mutex_unlock(&g_mod_mu);
    if (ok == 2) VRED("graphics pipeline library: shader module %#llx made again with other words while still listed (a destroy bypassed the hook): its ID replaced", (unsigned long long)(uint64_t)*m);
    if (ok) return VK_SUCCESS;
    g_id_dsm(d, *m, a); *m = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}
static void VKAPI_CALL dsm_id(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&g_mod_mu);
    vka_modmap_del(&g_mod_ids, (uint64_t)m);
    pthread_mutex_unlock(&g_mod_mu);
    g_id_dsm(d, m, a);
}
void vka_shader_module_id_hook(void) {
    g_id_csm = vk.vkCreateShaderModule; vk.vkCreateShaderModule = csm_id;
    g_id_dsm = vk.vkDestroyShaderModule; vk.vkDestroyShaderModule = dsm_id;
}
uint64_t vka_shader_module_id(VkShaderModule m) {
    pthread_mutex_lock(&g_mod_mu);
    uint64_t id = vka_modmap_get(&g_mod_ids, (uint64_t)m);
    pthread_mutex_unlock(&g_mod_mu);
    if (!id) { VRED("graphics pipeline library: shader module has no content ID"); abort(); }
    return id;
}

// The library's raw global memory accesses declare Int64 only to make their pointers. Qualcomm's 512.676 on the Adreno 740 (AYN Thor, 0x802a4035) reports
// shaderInt64 = 0 and refuses those pipelines with -13 at once, so their draws and dispatches are skipped and the import's GPU preparation returns -2 (GitHub #9,
// Mario Kart World on a Thor Pro). Ocarina of Time's 16 compute modules refused that way all compile once lowered (each alone on the Thor, 2026-12-07); the one
// refusal left in its run, 48d00da84b3484df, declares no Int64 (agl's upscaler: the driver gives up on 186 inlined HMMA helpers). The hook sits under the pool reads' one (vka_dev.c installs it first), so every
// module the host makes is lowered last, after the variants and rewrites above it. DM_VK_I64_PTR (restart; read once): unset = on where the device reports no
// shaderInt64, 0 = off, 1 = on on every device (an A/B on Turnip). A module that uses 64-bit integers for more than pointers is made as it is, with a red line
static PFN_vkCreateShaderModule g_i64_next; static _Atomic uint64_t g_i64_mods, g_i64_sites, g_i64_refused;
static VkResult VKAPI_CALL csm_i64(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    if (!ci || !ci->pCode || ci->codeSize < 20) return g_i64_next(d, ci, a, m);
    size_t on = 0; int sites = 0; char err[160] = "";
    uint32_t *o = vka_spv_i64_ptr(ci->pCode, ci->codeSize / 4, &on, &sites, err, sizeof err);
    if (!o) {
        if (err[0] && atomic_fetch_add(&g_i64_refused, 1) < 8)
            VRED("64-bit integers: a module that declares Int64 is used as it is (%s): this device reports no shaderInt64, so its pipelines may be refused", err);
        return g_i64_next(d, ci, a, m);
    }
    VkShaderModuleCreateInfo c2 = *ci; c2.codeSize = on * 4; c2.pCode = o;
    VkResult r = g_i64_next(d, &c2, a, m);
    free(o);
    if (r) return r;
    uint64_t nm = atomic_fetch_add(&g_i64_mods, 1) + 1, ns = atomic_fetch_add(&g_i64_sites, (uint64_t)sites) + (uint64_t)sites;
    if (nm == 1 || !(nm & (nm - 1)))
        VLOGQ(shader, "64-bit integers: %llu modules made without Int64, %llu physical pointers bitcast from their two 32-bit words (DM_VK_I64_PTR)", (unsigned long long)nm, (unsigned long long)ns);
    return r;
}
void vka_shader_i64_hook(void) {
    const char *e = getenv("DM_VK_I64_PTR");
    int on = e && *e ? strcmp(e, "0") != 0 : !V.int64;
    if (!on || !vk.vkCreateShaderModule || vk.vkCreateShaderModule == csm_i64) return;
    g_i64_next = vk.vkCreateShaderModule; vk.vkCreateShaderModule = csm_i64;
    VLOGQ(shader, "64-bit integers: modules that declare Int64 only for physical pointers are made without it (%s)", e && *e ? "DM_VK_I64_PTR=1" : "the device reports no shaderInt64; DM_VK_I64_PTR=0: off");
}

// ---------- Texture pool reads: every module made reports the pool IDs it reads (vka_spv_pool_fb; vka_tex.c "Texture pool reads") ----------
// The hook sits over vkCreateShaderModule, so every module of the library and every variant made from it at pipeline time (vertex inputs, outputs, textures retyped,
// instanced, geometry claim and link, folded constants) carries the code; the replay's own modules read no pool and pass unchanged. A pixel module given
// EarlyFragmentTests (its stores would otherwise move its depth test after shading) gets a twin without them for the pipelines whose tests must stay late: alpha to
// coverage, or the alpha test on when its discard is the module's only one (vka_shader_pfb_pick, vka_pso.c). A module the rewrite refuses is used as it is: its pool
// reads report nothing (counted, logged)
static PFN_vkCreateShaderModule g_csm_next; static PFN_vkDestroyShaderModule g_dsm_next;
typedef struct { VkShaderModule early, late; int kind; } pfb_twin;
static pfb_twin *g_tw; static size_t g_ntw, g_twcap; static pthread_mutex_t g_twmu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_pfb_mods, g_pfb_sites, g_pfb_early, g_pfb_blind;
static VkResult VKAPI_CALL csm_pfb_(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    unsigned fl = vka_tex_pfb_flags();
    // DM_VK_EARLY_STORES (the profile's early_stores, else 0): pixel shaders that store to memory are depth tested before they run where only their stores can tell (no discard,
    // no depth, stencil or sample mask export). Vulkan otherwise shades every hidden fragment in full (Resident Evil Requiem's materials store texture page requests).
    // Hidden fragments then no longer store, which the game did not ask for, so it is per game (after Swap2-Native 80d7f77, MIT). Pipelines with alpha to coverage or the
    // alpha test take the twin without the mode, as for the pool reads
    if ((fl & VKA_PFB_EARLY) && VKA_ENV("DM_VK_EARLY_STORES", DM_GAME_EARLY_STORES)) fl |= VKA_PFB_EARLY_STORE;
    if (!fl || !ci || !ci->pCode || ci->codeSize < 20) return g_csm_next(d, ci, a, m);
    size_t on = 0; int sites = 0, kind = 0; char err[200] = "";
    uint32_t *o = vka_spv_pool_fb(ci->pCode, ci->codeSize / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_TEX_BINDING, VKA_POOL_FB_SET, VKA_POOL_FB_BINDING, fl, DMSH_VK_SPEC_ALPHA_FUNC, &on, &sites, &kind, err, sizeof err);
    if (!o) {
        if (err[0]) { uint64_t n = atomic_fetch_add(&g_pfb_blind, 1); if (n < 8) VRED("texture pool reads: a module's pool reads report nothing (%s): a texture it alone reads through the pool is not made", err); }
        return g_csm_next(d, ci, a, m);
    }
    VkShaderModuleCreateInfo c2 = *ci; c2.codeSize = on * 4; c2.pCode = o;
    VkResult r = g_csm_next(d, &c2, a, m);
    free(o);
    if (r) return r;
    uint64_t nm = sites ? atomic_fetch_add(&g_pfb_mods, 1) + 1 : 3; atomic_fetch_add(&g_pfb_sites, (uint64_t)sites);   // (3: no line)
    if (kind) {   // the twin without EarlyFragmentTests
        atomic_fetch_add(&g_pfb_early, 1);
        size_t ln = 0; int ls = 0, lk = 0; uint32_t *l = vka_spv_pool_fb(ci->pCode, ci->codeSize / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_TEX_BINDING, VKA_POOL_FB_SET, VKA_POOL_FB_BINDING, fl & ~(unsigned)VKA_PFB_EARLY,
                                                            DMSH_VK_SPEC_ALPHA_FUNC, &ln, &ls, &lk, err, sizeof err);
        VkShaderModule lm = VK_NULL_HANDLE;
        if (l) { c2.codeSize = ln * 4; c2.pCode = l; if (g_csm_next(d, &c2, a, &lm)) lm = VK_NULL_HANDLE; free(l); }
        else if (!sites && g_csm_next(d, ci, a, &lm)) lm = VK_NULL_HANDLE;   // (no pool read in it: the late form is the module as it came)
        pthread_mutex_lock(&g_twmu);
        if (lm && g_ntw == g_twcap) { size_t nc = g_twcap ? 2 * g_twcap : 256; pfb_twin *n = realloc(g_tw, nc * sizeof *n); if (n) { g_tw = n; g_twcap = nc; } }
        int twin = lm && g_ntw < g_twcap;
        if (twin) { g_tw[g_ntw++] = (pfb_twin){*m, lm, kind}; lm = VK_NULL_HANDLE; }
        pthread_mutex_unlock(&g_twmu);
        if (!twin) {   // no twin: the module without the mode serves every pipeline (late tests: correct, slower)
            if (lm) g_dsm_next(d, lm, a);
            g_dsm_next(d, *m, a); *m = VK_NULL_HANDLE;
            if (!sites) return g_csm_next(d, ci, a, m);
            uint32_t *w2 = vka_spv_pool_fb(ci->pCode, ci->codeSize / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_TEX_BINDING, VKA_POOL_FB_SET, VKA_POOL_FB_BINDING, fl & ~(unsigned)VKA_PFB_EARLY, DMSH_VK_SPEC_ALPHA_FUNC, &ln, &ls, &lk, err, sizeof err);
            if (!w2) return g_csm_next(d, ci, a, m);
            c2.codeSize = ln * 4; c2.pCode = w2; r = g_csm_next(d, &c2, a, m); free(w2);
        }
    }
    if (nm == 1 || !(nm & (nm - 1)))
        VLOGQ(shader, "texture pool reads: %llu modules report the pool IDs they read (%llu reads given the code, %llu pixel modules with early depth tests and a twin without, %llu refused; DM_VK_POOL_FB=0 off)",
             (unsigned long long)nm, (unsigned long long)atomic_load(&g_pfb_sites), (unsigned long long)atomic_load(&g_pfb_early), (unsigned long long)atomic_load(&g_pfb_blind));
    return r;
}
// ---------- Raw global memory loads (DM_VK_RAWLOAD, vka_spv_rawload): the 16-byte raw loads of a module read through the pool table entry kept last ----------
// Off by default; DM_VK_RAWLOAD=1 rewrites every module that has a wide raw load helper so its calls read through the entry the helper chose last (the same words, the
// helper's own lookup only when the address leaves it: docs/reference/shaders.md, Raw global memory loads one block each on Turnip); 9 is a diagnostic with a wrong
// picture (every raw load reads the table's sink, no lookup: the bound of what a cheaper lookup can give). Restart only: modules are made once. It sits in front of the
// pool reads' rewrite, which then takes the patched module. A patched module is a new pipeline to the driver, so every pipeline of those shaders compiles again
static _Atomic uint64_t g_rl_mods, g_rl_calls, g_rl_refused;
static VkResult VKAPI_CALL csm_rl(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    int mode = VKA_ENV("DM_VK_RAWLOAD", 0);
    if (!mode || !ci || !ci->pCode || ci->codeSize < 20) return csm_pfb_(d, ci, a, m);
    size_t on = 0; int calls = 0; char err[200] = "";
    uint32_t *o = vka_spv_rawload(ci->pCode, ci->codeSize / 4, mode, &on, &calls, err, sizeof err);
    if (!o) {
        if (err[0] && atomic_fetch_add(&g_rl_refused, 1) < 8) VRED("raw loads: a module's wide raw load helper not rewritten (%s): used as it is (DM_VK_RAWLOAD=%d)", err, mode);
        return csm_pfb_(d, ci, a, m);
    }
    VkShaderModuleCreateInfo c2 = *ci; c2.codeSize = on * 4; c2.pCode = o;
    VkResult r = csm_pfb_(d, &c2, a, m);
    free(o);
    if (r) return r;
    uint64_t nm = atomic_fetch_add(&g_rl_mods, 1) + 1, nc = atomic_fetch_add(&g_rl_calls, (uint64_t)calls) + (uint64_t)calls;
    if (nm == 1 || !(nm & (nm - 1)))
        VLOG("raw loads: %llu modules' wide helper calls (%llu calls) %s (DM_VK_RAWLOAD=%d)", (unsigned long long)nm, (unsigned long long)nc,
             mode == 9 ? "read the sink (diagnostic, wrong picture)" : "read through the entry kept last", mode);
    return r;
}
// The outermost hook: every module the host makes is counted (vka_shader_mod_stats), a pixel module's twin with it as one
static _Atomic uint64_t g_mod_made, g_mod_freed;
// ---------- Compute shaders whose workgroups wait for one another (DM_VK_FAIR, vka_spv_fair) ----------
// On by default for Turnip, the driver that reads the request; DM_VK_FAIR=0 leaves every module as it is. A patched module is a new pipeline to the driver
static VkResult VKAPI_CALL csm_fair(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    size_t on = 0; uint32_t *o = V.driver_id == VK_DRIVER_ID_MESA_TURNIP && VKA_ENV("DM_VK_FAIR", 1) && ci && ci->pCode ? vka_spv_fair(ci->pCode, ci->codeSize / 4, &on) : NULL;
    if (!o) return csm_rl(d, ci, a, m);
    static _Atomic uint64_t made;
    uint64_t n = atomic_fetch_add(&made, 1) + 1;
    if (!(n & (n - 1))) VLOGQ(shader, "fair scheduling: %llu compute modules wait on other workgroups and ask for it (DM_VK_FAIR=0 off)", (unsigned long long)n);
    VkShaderModuleCreateInfo c2 = *ci; c2.codeSize = on * 4; c2.pCode = o;
    VkResult r = csm_rl(d, &c2, a, m);
    free(o); return r;
}
static VkResult VKAPI_CALL csm_pfb(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    VkResult r = csm_fair(d, ci, a, m);
    if (!r && d == V.dev) atomic_fetch_add_explicit(&g_mod_made, 1, memory_order_relaxed);
    return r;
}
void vka_shader_mod_stats(uint64_t *made, uint64_t *freed) { *made = atomic_load(&g_mod_made); *freed = atomic_load(&g_mod_freed); }
static void VKAPI_CALL dsm_pfb(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    VkShaderModule late = VK_NULL_HANDLE;
    if (m) atomic_fetch_add_explicit(&g_mod_freed, 1, memory_order_relaxed);
    if (m) { pthread_mutex_lock(&g_twmu);
             for (size_t i = 0; i < g_ntw; i++) if (g_tw[i].early == m) { late = g_tw[i].late; g_tw[i] = g_tw[--g_ntw]; break; }
             pthread_mutex_unlock(&g_twmu); }
    if (late) g_dsm_next(d, late, a);
    g_dsm_next(d, m, a);
}
void vka_shader_pfb_hook(void) {
    if (!vk.vkCreateShaderModule || vk.vkCreateShaderModule == csm_pfb || !vk.vkDestroyShaderModule) return;
    g_csm_next = vk.vkCreateShaderModule; vk.vkCreateShaderModule = csm_pfb;
    g_dsm_next = vk.vkDestroyShaderModule; vk.vkDestroyShaderModule = dsm_pfb;
}
VkShaderModule vka_shader_pfb_pick(VkShaderModule m, int a2c, int alpha_func) {
    if (!m) return m;
    VkShaderModule r = m;
    pthread_mutex_lock(&g_twmu);
    for (size_t i = 0; i < g_ntw; i++) if (g_tw[i].early == m) { if (a2c || (g_tw[i].kind == 2 && alpha_func)) r = g_tw[i].late; break; }
    pthread_mutex_unlock(&g_twmu);
    return r;
}

// ---------- Shaders by key ----------
// By key and library; a shader of the run-time layer by key and entry hash under g_ly_tag instead: it keeps its own copy of the entry (vka_shlib_extract), so a new layer
// whose entry for the key is byte for byte the same finds the same shader (its modules and pipelines are not made again) and the replaced layer's mapping can go
typedef struct { uint64_t key; vka_shader *sh; const vka_shlib *lib; uint64_t ch; } shent;
static shent *g_sh; static size_t g_shcap, g_shn;
static const vka_shlib g_ly_tag;   // (never read: the layer's shaders' lib in the table)
static size_t hslot(uint64_t k, size_t cap) { return (size_t)((k * 0x9E3779B97F4A7C15ull) >> 17) & (cap - 1); }
static shent *sh_find(uint64_t key, const vka_shlib *L, uint64_t ch) {
    if (!g_shcap) return NULL;
    for (size_t i = hslot(key, g_shcap);; i = (i + 1) & (g_shcap - 1)) { if (!g_sh[i].sh) return NULL; if (g_sh[i].key == key && g_sh[i].lib == L && g_sh[i].ch == ch) return &g_sh[i]; }
}
static void sh_put(uint64_t key, const vka_shlib *L, uint64_t ch, vka_shader *s) {
    if (2 * (g_shn + 1) > g_shcap) {
        size_t nc = g_shcap ? 2 * g_shcap : 1024; shent *n = calloc(nc, sizeof *n);
        for (size_t i = 0; i < g_shcap; i++) if (g_sh[i].sh) { size_t j = hslot(g_sh[i].key, nc); while (n[j].sh) j = (j + 1) & (nc - 1); n[j] = g_sh[i]; }
        free(g_sh); g_sh = n; g_shcap = nc;
    }
    size_t j = hslot(key, g_shcap); while (g_sh[j].sh) j = (j + 1) & (g_shcap - 1);
    g_sh[j] = (shent){key, s, L, ch}; g_shn++;
}

static const char *stage_name(int s) { static const char *n[] = {"vertex", "tess control", "tess evaluation", "geometry", "fragment", "compute", "task", "mesh"}; return s >= 0 && s < 8 ? n[s] : "?"; }
// What the replay cannot run yet, decided once per shader: refused shaders keep their entry, so the draws that use them are skipped and counted
static const char *refusal(const vka_shlib *L, const dmsh_vk_entry *e) {
    if (e->flags & (DMSH_VK_F_NV_PASSTHROUGH | DMSH_VK_F_NV_VIEWPORT)) return "NV-only geometry passthrough / viewport mask (a library built before the gs_passthrough answer)";
    if (e->flags & DMSH_VK_F_INTERLOCK) return "fragment shader interlock";
    if (e->stage == DMSH_VK_STAGE_GS && !V.geom) return "a geometry shader on a device without geometryShader";
    if ((e->stage == DMSH_VK_STAGE_TCS || e->stage == DMSH_VK_STAGE_TES) && !V.tess) return "a tessellation shader on a device without tessellationShader";
    // NVN2 task and mesh programs, and the pixel shaders that read their per-primitive outputs (valid only in a mesh pipeline): only with VK_EXT_mesh_shader (vka_dev.c)
    if ((e->stage == DMSH_VK_STAGE_TS || e->stage == DMSH_VK_STAGE_MS || (e->flags & DMSH_VK_F_MESH_PRIM)) && !V.mesh && !V.memu) return "a task / mesh shader (or a pixel shader of their per-primitive outputs) on a device without VK_EXT_mesh_shader (or DM_VK_MESH=0)";
    if (e->stage == DMSH_VK_STAGE_TS && !V.task && !V.memu) return "a task shader on a device with mesh shaders but without taskShader";
    if (e->stage == DMSH_VK_STAGE_TS || e->stage == DMSH_VK_STAGE_MS) {   // the workgroup (the entry's local) within the device's limit
        uint64_t inv = (uint64_t)e->local[0] * e->local[1] * e->local[2];
        if (!inv || inv > (V.memu ? V.props.limits.maxComputeWorkGroupInvocations : e->stage == DMSH_VK_STAGE_TS ? V.task_inv : V.mesh_inv)) return "a task / mesh workgroup larger than the device's (maxTaskWorkGroupInvocations / maxMeshWorkGroupInvocations)";
    }
    const dmsh_vk_bind *b = vka_shlib_binds(L, e);
    for (unsigned i = 0; i < e->bind_count; i++) if (b[i].kind == DMSH_VK_KIND_UNKNOWN) return "a binding the build could not place";
    return NULL;
}
// A module of a stage sg_plan runs as one lane (no subgroup operations there on this device, or a subgroup size the library is not right for that cannot be pinned) has them
// rewritten as subgroups of one invocation, a pixel shader's as its 2x2 quad (vka_spv_subgroup_single; Qualcomm's Adreno 840 driver has them in fragment, compute, task and mesh shaders, not in the vertex pipeline's). Logged once per shader key; a module that cannot be rewritten is used as it is, with a red line
// Profile subgroup_one_lane (a workaround for Qualcomm's own driver): these shaders take the rewrite even where the device has the operations at the library's size, by
// default on VK_DRIVER_ID_QUALCOMM_PROPRIETARY only, the driver the failure was seen on. Fire Emblem Fortune's Weave's light grid (compute 35d12d6f98fa05e2, 30x17x16
// workgroups of 256: Maxwell warp OR-reductions as constant-lane shuffles, some in a branch only the reducing lane takes) lost the device at its first dispatch on the
// Adreno 830's stock 512.800.77 driver (vkQueueSubmit -4); as one invocation each lane ORs its share into the shared words atomically, the same union. That holds for its
// base module (native shuffles); its shuffle-through-memory module addresses whole subgroups, so it takes the base one (cs_variant). Other drivers (Turnip) run it as built.
// DM_VK_ONE_LANE (restart; read once): 0 = the profile's keys off; 1 = the profile's keys on any driver; <key>[,<key>...] = those keys too, on any driver (where the profile's keys
// are off, those keys only); 1,<key>[,<key>...] = both
static uint64_t g_one_env[16]; static int g_one_nenv, g_one_mode;   // g_one_mode: 0 = the profile's keys by driver, 1 = on, -1 = off
static void one_lane_env(void) {
    const char *q = getenv("DM_VK_ONE_LANE");
    if (q && !strcmp(q, "0")) g_one_mode = -1;
    else {
        if (q && q[0] == '1' && (!q[1] || q[1] == ',')) g_one_mode = 1, q += q[1] ? 2 : 1;
        for (; q && *q && g_one_nenv < 16;) { char *e; uint64_t v = strtoull(q, &e, 16); if (e == q) break; if (v) g_one_env[g_one_nenv++] = v; q = *e ? e + 1 : e; }
    }
    int on = g_one_mode > 0 || (!g_one_mode && V.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY);
    if (DM_GAME_NSUBGROUP_ONE_LANE) VLOGQ(shader, "profile subgroup_one_lane (%d shader key%s): %s%s", DM_GAME_NSUBGROUP_ONE_LANE, DM_GAME_NSUBGROUP_ONE_LANE == 1 ? "" : "s",
                                         g_one_mode < 0 ? "off (DM_VK_ONE_LANE=0)" : g_one_mode > 0 ? "on (DM_VK_ONE_LANE=1)" : on ? "on (Qualcomm's driver; DM_VK_ONE_LANE=0: off)" : "off (this driver; DM_VK_ONE_LANE=1: on)",
                                         g_one_nenv ? ", plus DM_VK_ONE_LANE's keys" : "");
    else if (g_one_nenv) VLOG("subgroup_one_lane: %d shader key%s from DM_VK_ONE_LANE", g_one_nenv, g_one_nenv == 1 ? "" : "s");
}
static int one_lane_forced(uint64_t key) {
    static const uint64_t prof[] = DM_GAME_SUBGROUP_ONE_LANE; static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, one_lane_env);
    for (int i = 0; i < g_one_nenv; i++) if (g_one_env[i] == key) return 1;
    if (g_one_mode > 0 || (!g_one_mode && V.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY))
        for (int i = 0; i < DM_GAME_NSUBGROUP_ONE_LANE; i++) if (prof[i] == key) return 1;
    return 0;
}
static void single_lane(uint64_t key, int stage, uint32_t **w, size_t *nb) {
    if (!runs_one_lane(key, stage)) return;   // sg_plan, or the profile's subgroup_one_lane
    int forced = one_lane_forced(key);
    if (forced) VLOGQ(shader, "shader %016llx: subgroup operations as one-invocation subgroups (profile subgroup_one_lane / DM_VK_ONE_LANE)", (unsigned long long)key);
    // A module that addresses whole subgroups (SubgroupId, NumSubgroups: the shuffle-through-memory modules' rows) is wrong as one-invocation subgroups, which leave those
    // built-ins as the device has them: used as built, with a red line (cs_variant keeps one-lane compute shaders off those modules)
    if (one_lane_base() && vka_spv_subgroup_rows(*w, *nb / 4)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("shader %016llx: subgroup operations not rewritten as one-invocation subgroups: it addresses whole subgroups (SubgroupId / NumSubgroups); used as built", (unsigned long long)key); return; }
    // A task or mesh workgroup uses its subgroup operations across the workgroup (output counts, compaction): one-lane subgroups give it wrong results. The Adreno 840's
    // driver has them in both stages at its fixed 64 (subgroupSupportedStages 0xf0), so this is a device the library was not made for
    if (stage >= DMSH_VK_STAGE_TS) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("%s shader %016llx: its subgroup operations run as one lane (the device's subgroups in this stage do not fit the library): its output is likely wrong", stage == DMSH_VK_STAGE_TS ? "task" : "mesh", (unsigned long long)key); }
    size_t on = 0; int ch = 0; char e[256] = ""; uint32_t *o = vka_spv_subgroup_single(*w, *nb / 4, &on, &ch, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("shader %016llx: subgroup operations in a stage without them not rewritten: %s", (unsigned long long)key, e); } return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(shader, "shader %016llx: subgroup operations rewritten as one-invocation subgroups (%s)", (unsigned long long)key,
                                                            forced ? "profile subgroup_one_lane / DM_VK_ONE_LANE" : stage == DMSH_VK_STAGE_GS && V.driver_id == VK_DRIVER_ID_MESA_TURNIP ? "Turnip's geometry stage (DM_VK_SUBGROUP_GS)" : V.subgroup_stages & g_stage_bit[stage] ? "the device's subgroup size in this stage is not the library's and cannot be pinned" : "the device has none in this stage");
    free(*w); *w = o; *nb = on * 4;
}
// A subgroup shader's words for a module that runs in stage run (the compute form of a task / mesh shader runs in compute): one-lane subgroups where run has none
// (single_lane), else half-subgroup shuffles as broadcasts where run has exactly 64 lanes (half_bcast; DM_VK_HALF_BCAST picks by the library stage, lib_stage)
static void sub_words(uint64_t key, int run, int lib_stage, uint32_t **w, size_t *nb) {
    if (runs_one_lane(key, run)) single_lane(key, run, w, nb);
    else half_bcast(key, run, lib_stage, w, nb);
}
// A geometry shader that may emit nothing for a primitive emits a degenerate one instead (vka_spv_gs_fill: Qualcomm's driver stops the GPU when the binning and rendering
// passes of Adreno's tiled rendering disagree on what such a shader emitted). DM_VK_GS_FILL: 1 on Qualcomm's driver, 0 elsewhere (Turnip untested); 0 / 1 to choose. Logged
// once per shader for the first few
void vka_shader_gs_fill(uint64_t key, int stage, uint32_t **w, size_t *nb) {
    if (stage != DMSH_VK_STAGE_GS) return;
    if (!VKA_ENV("DM_VK_GS_FILL", V.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY)) return;
    size_t on = 0; char e[256] = ""; uint32_t *o = vka_spv_gs_fill(*w, *nb / 4, &on, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("geometry shader %016llx: not made to emit a primitive when it emits none: %s", (unsigned long long)key, e); } return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(shader, "geometry shader %016llx: emits a degenerate primitive where it would emit none (DM_VK_GS_FILL)", (unsigned long long)key);
    free(*w); *w = o; *nb = on * 4;
}
// ---------- Modules only while a pipeline is built (vka_modhold.h; vka_shader_pin / vka_shader_unpin below) ----------
// DM_VK_MOD_RELEASE=0 (restart only) keeps the shader's slotted modules for the process. The GPL parts' maps key on module content (vka_pso.c prekey / fskey),
// so a module made again can reuse its parts
static int rel_on(void) {
    static _Atomic int v = -1; int r = atomic_load(&v);
    if (r >= 0) return r;
    r = VKA_ENV("DM_VK_MOD_RELEASE", 1) != 0;
    int was = -1;
    if (atomic_compare_exchange_strong(&v, &was, r))
        VLOGQ(shader, "shader modules: %s", r ? "given back to the driver when the last pipeline build of their shader ends, made again from the library when another build asks (DM_VK_MOD_RELEASE=0 keeps them)"
             : "kept for the process (DM_VK_MOD_RELEASE=0)");
    return r;
}
// A handle asked for outside a build's hold can be destroyed by another thread's unpin before it is used. The shader's lock is held while checking
static void held(const vka_shader *s, const char *what) {
    if (!s->pins && !s->own_mod && rel_on()) VRED_ONCE("shader %016llx: its %s module was asked for outside a pipeline build's hold (vka_shader_pin): the handle may not last", (unsigned long long)s->key, what);
}
// Dynamic row indices into a uniform block's power-of-two array ANDed with its length - 1, in every stage (vka_spv_ubo_row_mask: Qualcomm's compiler reads some rows of a
// shifted-address index as 0). DM_VK_UBO_ROW_MASK: 1 on Qualcomm's driver, 0 elsewhere; 0 / 1 to choose (restart). Logged for the first few shaders
static void ubo_row_mask(uint64_t key, int stage, uint32_t **w, size_t *nb) {
    if (!VKA_ENV("DM_VK_UBO_ROW_MASK", V.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY)) return;
    size_t on = 0; char e[256] = ""; uint32_t *o = vka_spv_ubo_row_mask(*w, *nb / 4, &on, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("%s shader %016llx: uniform block row indices not masked: %s", stage_name(stage), (unsigned long long)key, e); } return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("%s shader %016llx: dynamic uniform block row indices masked to the array (DM_VK_UBO_ROW_MASK)", stage_name(stage), (unsigned long long)key);
    free(*w); *w = o; *nb = on * 4;
}
// A pixel shader's early discards ahead of implicit derivatives made demotions to a helper invocation (vka_spv_kill_demote: an OpKill lane leaves its quad on Vulkan, and the
// survivors' implicit LOD read its stale coordinates; Maxwell keeps it as a helper). Done in lib_words, so every variant and retype has it. Needs the device's
// shaderDemoteToHelperInvocation; DM_VK_KILL_DEMOTE=0 (restart): as built. Logged for the first few shaders
static void kill_demote(uint64_t key, uint32_t **w, size_t *nb) {
    if (!V.demote || !VKA_ENV("DM_VK_KILL_DEMOTE", 1)) return;
    size_t on_ = 0; int ch = 0; char e[256] = ""; uint32_t *o = vka_spv_kill_demote(*w, *nb / 4, &on_, &ch, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("pixel shader %016llx: early discards not made demotions: %s", (unsigned long long)key, e); } return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("pixel shader %016llx: %d early discard%s ahead of implicit derivatives made demotion%s to a helper invocation (DM_VK_KILL_DEMOTE=0: as built)",
                                                            (unsigned long long)key, ch, ch == 1 ? "" : "s", ch == 1 ? "" : "s");
    free(*w); *w = o; *nb = on_ * 4;
}
static void shfl_up(uint64_t key, uint32_t stage, uint32_t **w, size_t *nb) {   // 355: vka_spv_shfl_up, every stage (a library of 354v2 to 355 reads the wrong lane in SHFL.UP)
    size_t on_ = 0; int n_ = 0; char e[256] = ""; uint32_t *o = vka_spv_shfl_up(*w, *nb / 4, &on_, &n_, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("%s shader %016llx: SHFL.UP as built: %s", stage_name(stage), (unsigned long long)key, e); } return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("%s shader %016llx: SHFL.UP reads the lane below again", stage_name(stage), (unsigned long long)key);
    free(*w); *w = o; *nb = on_ * 4;
}
// 355: a pixel shader's warp operations made cheap on a wide subgroup (vka_spv_fs_warp): Resident Evil 4's materials shuffle 12 times a pixel for their derivatives and its occlusion
// boxes elect one pixel per object before storing a constant; Mesa's ir3 runs each generic shuffle as a loop. DM_VK_FS_WARP=0 (restart): as built. Logged for the first few shaders
static void fs_warp(uint64_t key, uint32_t **w, size_t *nb) {
    if (!VKA_ENV("DM_VK_FS_WARP", 1)) return;
    size_t on_ = 0; int xors = 0, once = 0; char e[256] = ""; uint32_t *o = vka_spv_fs_warp(*w, *nb / 4, &on_, &xors, &once, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("pixel shader %016llx: warp operations as built: %s", (unsigned long long)key, e); } return; }
    static _Atomic int n, m;
    if (once) { if (atomic_fetch_add(&m, 1) < 8) VLOG("pixel shader %016llx: stores one constant per object: the election of one pixel dropped (DM_VK_FS_WARP=0: as built)", (unsigned long long)key); }
    else if (atomic_fetch_add(&n, 1) < 8) VLOG("pixel shader %016llx: %d butterfly shuffle%s made native (DM_VK_FS_WARP=0: as built)", (unsigned long long)key, xors, xors == 1 ? "" : "s");
    free(*w); *w = o; *nb = on_ * 4;
}
// 355: a vertex or pixel shader's raw global memory reads at one pointer share one lookup (vka_spv_gmem_group): Resident Evil 4's materials read 30 to 95 words of one instance, each with
// its own test of the kept entry and its own search. DM_VK_GMEM_GROUP (restart): 1 on Mesa's Turnip, whose compiler the inlined searches cost most; 2 on every driver; 0 as built
static void gmem_group(uint64_t key, uint32_t stage, uint32_t **w, size_t *nb) {
    int on = VKA_ENV("DM_VK_GMEM_GROUP", 1);
    if (!on || (on == 1 && V.driver_id != VK_DRIVER_ID_MESA_TURNIP)) return;
    size_t on_ = 0; int reads = 0, groups = 0; char e[256] = ""; uint32_t *o = vka_spv_gmem_group(*w, *nb / 4, &on_, &reads, &groups, e, sizeof e);
    if (!o) { if (e[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("%s shader %016llx: raw memory reads not grouped: %s", stage_name(stage), (unsigned long long)key, e); } return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 12) VLOG("%s shader %016llx: %d raw memory reads share %d lookup%s (DM_VK_GMEM_GROUP=0: as built)", stage_name(stage), (unsigned long long)key, reads, groups, groups == 1 ? "" : "s");
    free(*w); *w = o; *nb = on_ * 4;
}
// 355: a raw pointer's pool is searched among those that touch its 2 MiB chunk, not the whole table (vka_spv_gmem_short), in every stage. DM_VK_GMEM_SHORT (restart): 1 on Adreno GPUs,
// with Mesa's driver or Qualcomm's; 2 on every GPU; 0 as built
static void gmem_short(uint64_t key, uint32_t stage, uint32_t **w, size_t *nb) {
    int on = VKA_ENV("DM_VK_GMEM_SHORT", 1);
    if (!on || (on == 1 && V.driver_id != VK_DRIVER_ID_MESA_TURNIP && V.driver_id != VK_DRIVER_ID_QUALCOMM_PROPRIETARY)) return;
    size_t on_ = 0; int loops = 0; uint32_t *o = vka_spv_gmem_short(*w, *nb / 4, &on_, &loops); if (!o) return;
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("%s shader %016llx: %d memory pool search%s short (DM_VK_GMEM_SHORT=0: as built)", stage_name(stage), (unsigned long long)key, loops, loops == 1 ? "" : "es");
    free(*w); *w = o; *nb = on_ * 4;
}
// DM_VK_LOOP_GUARD (restart; default 1): compute shaders whose loops leave after a number of turns (vka_spv_loop_guard), so one that never ends costs its result and not the
// device; the log names each shader that met its limit (vka_tex_guard_poll). 1: only the shaders listed here, each for its game; 0: none; 2: every compute shader of any game
// (a diagnostic: finds which one does not end). The list is a workaround: what keeps those loops from ending is open. The modules are changed as they are loaded: the library
// and its version stay. The list and the limits of loops with barriers are 3DECKER-NX's (GPL-3.0: 64c402a19, 259c99b61, 8b0c3d97c)
enum { GUARD_LOOPS = 1 << 18, GUARD_BARRIER_LOOPS = 1 << 14, GUARD_BARRIER_TOTAL = 1 << 15 };   // the back edges of a call (nxnative's budget); of one run of a loop with a barrier in it; of all runs of all such loops
// 3DECKER-NX: Resident Evil Requiem's own are a quarter of those. Report #3047 (Adreno 825) says "loop limit met" for cc1baed32a8ed2e1 and the device is lost all the same, 2 s after the
// submission went to the queue: a limit is for one lane, and a dispatch of many groups that each go up to it can still take longer than the driver allows. Not run with the game
static int guard_shift(void) { return (uint64_t)DM_GAME_PROGRAM_ID == 0x0400A58024718000ull ? 2 : 0; }
static const struct { uint64_t program, key; } g_guarded[] = {
    // 3DECKER-NX: Resident Evil Requiem (#2597): the GPU stopped in a dispatch of the first one, whose lists had no memory (vka_re_pools gives it to them); the others work on the same lists
    {0x0400A58024718000ull, 0xcc1baed32a8ed2e1ull}, {0x0400A58024718000ull, 0x80d9e67517c9dc1full}, {0x0400A58024718000ull, 0x214b4079422772c2ull}, {0x0400A58024718000ull, 0x3c5dde027a045df7ull},
    {0x0400A58024718000ull, 0x1b16be7a9ee2c490ull}, {0x0400A58024718000ull, 0x91dc70802786de8aull}, {0x0400A58024718000ull, 0xbea118b662592711ull},
    // and where the GPU stopped in #3760 with all of those done (2.0.2, Adreno 825). Whether it has loops is not known: the log says so when it is loaded
    {0x0400A58024718000ull, 0x0d9d7953d2910767ull},
    // the same in #4193 (2.0.3, Adreno 840), the only one of six that stopped somewhere else
    {0x0400A58024718000ull, 0xf0fccfe78c982edaull}};
enum { GUARDED = sizeof g_guarded / sizeof *g_guarded };
static uint64_t g_guard_keys[VKA_GUARD_KEYS]; static _Atomic uint32_t g_guard_n; static pthread_mutex_t g_guard_mu = PTHREAD_MUTEX_INITIALIZER;   // (mode 2's shaders by bit)
static int guard_mode(void) {
    static _Atomic int v = -1; int m = atomic_load_explicit(&v, memory_order_relaxed); if (m >= 0) return m;
    m = VKA_ENV("DM_VK_LOOP_GUARD", 1); if (m < 0 || m > 2) m = 1;
    int listed = 0; for (int i = 0; i < GUARDED; i++) listed += g_guarded[i].program == (uint64_t)DM_GAME_PROGRAM_ID;
    if (m == 1 && !listed) m = 0;
    if (m && !vka_tex_pfb_flags()) { VRED("loop limits: off, the buffer they report through is not there (DM_VK_POOL_FB=0, or the device cannot have it)"); m = 0; }
    int was = -1;
    if (atomic_compare_exchange_strong(&v, &was, m) && m) { if (m == 2) VLOG("loop limits: every compute shader (DM_VK_LOOP_GUARD=2, a diagnostic)"); else VLOG("loop limits: %d compute shaders of this game (DM_VK_LOOP_GUARD=0: off)", listed); }
    return atomic_load(&v);
}
static int guard_listed(uint64_t key) { for (int i = 0; i < GUARDED; i++) if (g_guarded[i].key == key && g_guarded[i].program == (uint64_t)DM_GAME_PROGRAM_ID) return i; return -1; }
int vka_guard_any(void) { return guard_mode() != 0; }
int vka_guard_on(uint64_t key) { int m = guard_mode(); return m == 2 || (m && guard_listed(key) >= 0); }
uint64_t vka_guard_key(uint32_t slot) {
    int m = guard_mode();
    return m == 1 ? slot < GUARDED ? g_guarded[slot].key : 0 : m && slot < atomic_load_explicit(&g_guard_n, memory_order_acquire) ? g_guard_keys[slot] : 0;
}
uint64_t vka_guard_site_key(uint32_t i) { return guard_mode() == 1 && i < GUARDED ? g_guarded[i].key : 0; }   // whose loops the word VKA_GUARD_SITES + i names
_Static_assert(VKA_GUARD_SITES + GUARDED < VKA_GUARD_WORDS, "a word for each listed shader's loops");
static void loop_guard(uint64_t key, uint32_t **w, size_t *nb) {
    int m = guard_mode(), at; if (!m || (m == 1 && guard_listed(key) < 0)) return;
    if (m == 1) at = guard_listed(key);   // (the same bit in every run: the driver's pipeline cache knows the module again)
    else {
        pthread_mutex_lock(&g_guard_mu);
        uint32_t n = atomic_load(&g_guard_n), i = 0; while (i < n && g_guard_keys[i] != key) i++;
        if (i == n && n < VKA_GUARD_KEYS) { g_guard_keys[n] = key; atomic_store_explicit(&g_guard_n, n + 1, memory_order_release); }
        pthread_mutex_unlock(&g_guard_mu);
        if (i == VKA_GUARD_KEYS) { VRED_ONCE("loop limits: more than %d compute shaders: the rest have none", VKA_GUARD_KEYS); return; }
        at = (int)i;
    }
    size_t on = 0; int loops, bl; char e[200] = ""; static _Atomic int k;
    uint32_t *o = vka_spv_loop_guard(*w, *nb / 4, GUARD_LOOPS >> guard_shift(), GUARD_BARRIER_LOOPS >> guard_shift(), GUARD_BARRIER_TOTAL >> guard_shift(), (uint32_t)at, VKA_GUARD_WORD, m == 1 ? VKA_GUARD_WORD + VKA_GUARD_SITES + (uint32_t)at : 0, VKA_POOL_FB_SET, VKA_POOL_FB_BINDING, &on, &loops, &bl, e, sizeof e);
    if (!o) { if (e[0] && atomic_fetch_add(&k, 1) < 24) VRED("compute shader %016llx: its loops have no limit: %s", (unsigned long long)key, e);
        else if (!e[0] && m == 1 && atomic_fetch_add(&k, 1) < 24) VLOG("compute shader %016llx: listed for a limit, but it has no loops (DM_VK_LOOP_GUARD)", (unsigned long long)key);
        return; }
    if (atomic_fetch_add(&k, 1) < 24) VLOG("compute shader %016llx: limits on its %d loops, %d of them with barriers (DM_VK_LOOP_GUARD)", (unsigned long long)key, loops, bl);
    free(*w); *w = o; *nb = on * 4;
}
// Small subgroup compute workgroups fill a wave on Qualcomm's driver; added Z planes return before the body (vka_spv_cs_pad_wave). Original invocation indices stay intact.
static void cs_pad_wave(uint64_t key, const dmsh_vk_entry *e, uint32_t **w, size_t *nb) {
    if (e->stage != DMSH_VK_STAGE_CS || runs_one_lane(key, DMSH_VK_STAGE_CS)) return;
    if (!VKA_ENV("DM_VK_CS_PAD_WAVE", V.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY)) return;
    uint32_t sg = vka_shader_sg_pin(DMSH_VK_STAGE_CS); if (!sg) sg = V.subgroup_size;
    uint64_t n = (uint64_t)e->local[0] * e->local[1] * e->local[2];
    if (!sg || !n || n >= sg) return;
    size_t on = 0; char err[256] = ""; uint32_t *o = vka_spv_cs_pad_wave(*w, *nb / 4, sg, &on, err, sizeof err);
    if (!o) { if (err[0]) { static _Atomic int logged; if (atomic_fetch_add(&logged, 1) < 8) VRED("compute shader %016llx: workgroup not padded to a wave: %s", (unsigned long long)key, err); } return; }
    static _Atomic int logged; if (atomic_fetch_add(&logged, 1) < 8) VLOG("compute shader %016llx: workgroup %ux%ux%u padded along Z to at least %u invocations (DM_VK_CS_PAD_WAVE)", (unsigned long long)key, e->local[0], e->local[1], e->local[2], sg);
    free(*w); *w = o; *nb = on * 4;
}
// 350: a pixel shader's per-vertex reads and barycentric weights on a device without fragment shader barycentrics (vka_spv_bary_flatten: libraries built before
// vk_android_spv.py per_vertex_inputs keep them, and Qualcomm's driver reads undefined values there). DM_VK_BARY_FLATTEN=0 (restart): as built
static void bary_flatten(uint64_t key, const dmsh_vk_entry *e, uint32_t **w, size_t *nb) {
    if (V.bary || e->stage != DMSH_VK_STAGE_FS || !VKA_ENV("DM_VK_BARY_FLATTEN", 1)) return;
    size_t on = 0; char er[256] = ""; uint32_t *o = vka_spv_bary_flatten(*w, *nb / 4, &on, er, sizeof er);
    if (!o && !er[0]) { static _Atomic int k0; if (atomic_fetch_add(&k0, 1) < 2) VLOG("pixel shader %016llx: no per-vertex reads to rewrite (DM_VK_BARY_FLATTEN)", (unsigned long long)key); }
    if (!o) { if (er[0]) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("pixel shader %016llx: per-vertex reads not rewritten for a device without barycentrics: %s", (unsigned long long)key, er); } return; }
    static _Atomic uint64_t k; uint64_t n = atomic_fetch_add(&k, 1) + 1;
    if (n <= 4 || !(n & (n - 1))) VLOG("pixel shader %016llx: per-vertex reads made the interpolated attribute, barycentrics (1/3, 1/3, 1/3) (%llu shaders so far; DM_VK_BARY_FLATTEN)", (unsigned long long)key, (unsigned long long)n);
    free(*w); *w = o; *nb = on * 4;
}
// ELDEN RING's foliage mask and fog composite (Elden Native, vka_er_foliage.h, vka_er_haze.h), on by default on Turnip with an Adreno 740 (chip 0x43050a01), the GPU they
// were made on. A module that is not the one they know is kept as it is (the fog rewrite knows its modules by hash, so another translation of the shader is left alone)
static void er_words(const dmsh_vk_entry *e, uint32_t **w, size_t *nb) {
    if (e->stage != DMSH_VK_STAGE_FS || strcmp(DM_GAME_ID, "0400F5802371E000")) return;
    int haze = e->key == ER_HAZE_KEY;
    if (!haze && !er_foliage_key(e->key)) return;
    int a740 = V.driver_id == VK_DRIVER_ID_MESA_TURNIP && V.props.deviceID == 0x43050a01u;
    if (!(haze ? VKA_ENV("DM_ER_HAZE", a740) : VKA_ENV("DM_ER_FOLIAGE", a740))) return;
    size_t n = 0; uint32_t *out = haze ? er_haze_spv(*w, *nb / 4, &n) : er_foliage_spv(*w, *nb / 4, &n);
    if (!out) { VLOGQ(shader, "ELDEN RING: %s shader %016llx is not the module the correction knows: kept as it is", haze ? "fog" : "foliage", (unsigned long long)e->key); return; }
    free(*w); *w = out; *nb = n * 4;
    VLOGQ(shader, "ELDEN RING: %s correction in %016llx", haze ? "fog" : "foliage", (unsigned long long)e->key);
}
// The library's words for a module, made ready for this device: subgroups of one lane where the stage has none (single_lane) or half-subgroup shuffles as broadcasts
// (half_bcast; sub_words), a geometry shader's empty runs filled (gs_fill)
static void prep_words(const dmsh_vk_entry *e, uint64_t key, uint32_t **w, size_t *nb) {
    if (e->reserved) key = e->key;   // (vka_memu_fs_of: the lists name the library's shader)
    if (e->flags & DMSH_VK_F_SUBGROUP) { sub_words(key, e->stage, e->stage, w, nb); cs_pad_wave(key, e, w, nb); }   // 350 (PR #967): small compute workgroups padded to a wave
    vka_shader_gs_fill(key, e->stage, w, nb);
    ubo_row_mask(key, e->stage, w, nb);   // 350 (PR #968): last, so every chain the module has by then is covered
    er_words(e, w, nb);
}
// Profile fs_nan_zero: pixel shaders whose float colour outputs are written as 0 where they are NaN or infinite (vka_spv_fout_finite), on every driver. For a shader that
// divides by a sum that can be 0 and blends the result with alpha 0: Ocarina of Time's ground mist, whose NaN colour Adreno keeps and the later passes spread into a white
// cloud (docs/reference/shaders.md "A pixel shader that writes NaN with alpha 0 left a white cloud"). DM_VK_FS_NAN_ZERO (restart; read once): 0 = the profile's keys off;
// <key>[,<key>...] = those keys too
static uint64_t g_fnz_env[16]; static int g_fnz_nenv, g_fnz_off;
static void fs_nan_zero_env(void) {
    const char *q = getenv("DM_VK_FS_NAN_ZERO");
    if (q && !strcmp(q, "0")) g_fnz_off = 1;
    else for (; q && *q && g_fnz_nenv < 16;) { char *e; uint64_t v = strtoull(q, &e, 16); if (e == q) break; if (v) g_fnz_env[g_fnz_nenv++] = v; q = *e ? e + 1 : e; }
    if (DM_GAME_NFS_NAN_ZERO || g_fnz_nenv) VLOG("profile fs_nan_zero (%d shader key%s): %s%s", DM_GAME_NFS_NAN_ZERO, DM_GAME_NFS_NAN_ZERO == 1 ? "" : "s",
                                                 g_fnz_off ? "off (DM_VK_FS_NAN_ZERO=0)" : "on (DM_VK_FS_NAN_ZERO=0: off)", g_fnz_nenv ? ", plus DM_VK_FS_NAN_ZERO's keys" : "");
}
static int fs_nan_zero_key(uint64_t key) {
    static const uint64_t prof[] = DM_GAME_FS_NAN_ZERO; static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, fs_nan_zero_env);
    for (int i = 0; i < g_fnz_nenv; i++) if (g_fnz_env[i] == key) return 1;
    if (!g_fnz_off) for (int i = 0; i < DM_GAME_NFS_NAN_ZERO; i++) if (prof[i] == key) return 1;
    return 0;
}
static void fs_nan_zero(uint64_t key, uint32_t **w, size_t *nb) {
    size_t on = 0; int sites = 0; char e[256] = ""; uint32_t *o = vka_spv_fout_finite(*w, *nb / 4, &on, &sites, e, sizeof e);
    if (!o) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("pixel shader %016llx: its NaN / infinite colour outputs are not written as 0 (profile fs_nan_zero): %s", (unsigned long long)key, e[0] ? e : "no store into a float colour output"); return; }
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("pixel shader %016llx: NaN / infinite colour outputs written as 0 at %d stores (profile fs_nan_zero / DM_VK_FS_NAN_ZERO)", (unsigned long long)key, sites);
    free(*w); *w = o; *nb = on * 4;
}
// Vertex shaders' float arithmetic made NoContraction, as vka_memu_spv.c does for mesh programs: Maxwell rounds FMUL and FADD each (a fused form is the program's own FFMA),
// and the translator's reduced mode leaves vertex shaders without the decoration, so the driver may fuse a multiply and an add in one program and not in another. Two
// programs that compute the same position (a depth prepass, then an EQUAL colour pass: Resident Evil 4) then disagree in the last bit. DM_VK_VS_PRECISE=0 (restart): as built
static void vs_precise(uint64_t key, uint32_t **w, size_t *nb) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_VS_PRECISE", 1) != 0;
    size_t n = *nb / 4; uint32_t *s = *w;
    if (!on || n < 5 || s[0] != 0x07230203u) return;
    uint32_t bound = s[3]; uint8_t *had = calloc(bound ? bound : 1, 1); if (!had) return;
    size_t ins = 0, i = 5; int nd = 0;
    for (; i < n;) {   // the module's preamble: names, decorations; ins = the first instruction after it
        uint32_t op = s[i] & 0xffff, len = s[i] >> 16; if (!len || i + len > n) { free(had); return; }
        int pre = op == 17 || op == 10 || op == 11 || op == 14 || op == 15 || op == 16 || op == 331 || (op >= 2 && op <= 8) || op == 330 || (op >= 71 && op <= 75) || op == 332 || op == 5632 || op == 5633 || op == 317;
        if (!pre) break;
        if (op == 71 && len >= 3 && s[i + 2] == 42 && s[i + 1] < bound) had[s[i + 1]] = 1;
        i += len;
    }
    ins = i;
    for (; i < n;) { uint32_t op = s[i] & 0xffff, len = s[i] >> 16; if (!len || i + len > n) { free(had); return; }
        if ((op == 127 || op == 129 || op == 131 || op == 133 || op == 136 || op == 140 || op == 141 || (op >= 142 && op <= 148)) && len >= 3 && s[i + 2] < bound && !had[s[i + 2]]) { had[s[i + 2]] = 2; nd++; }
        i += len; }
    if (!nd) { free(had); return; }
    uint32_t *o = malloc((n + (size_t)nd * 3) * 4); if (!o) { free(had); return; }
    memcpy(o, s, ins * 4); size_t k = ins;
    for (uint32_t id = 0; id < bound; id++) if (had[id] == 2) { o[k++] = 3u << 16 | 71; o[k++] = id; o[k++] = 42; }
    memcpy(o + k, s + ins, (n - ins) * 4); k += n - ins;
    free(had); free(*w); *w = o; *nb = k * 4;
    static _Atomic int lg; if (atomic_fetch_add(&lg, 1) < 4) VLOG("vertex shader %016llx: %d float results made NoContraction (DM_VK_VS_PRECISE)", (unsigned long long)key, nd);
}
// Pixel shader inputs that vk_android_spv.py per_vertex_inputs made from per-vertex reads (named dm_vertexattr<N>) and that the shader bitcasts to integers: packed bits
// (Resident Evil 4's G-buffer pixel shaders read material and texture indices there), which interpolation turned to garbage, so most materials drew a black albedo. They
// are made Flat (the provoking vertex's value: per-object data is the same at every vertex). DM_VK_ATTR_FLAT=0 (restart): as built
static void attr_flat(uint64_t key, uint32_t **w, size_t *nb) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_ATTR_FLAT", 1) != 0;
    size_t n = *nb / 4; uint32_t *s = *w;
    if (!on || n < 5 || s[0] != 0x07230203u) return;
    uint32_t bound = s[3]; uint8_t *st = calloc(bound ? bound : 1, 1); uint32_t *base = calloc(bound ? bound : 1, 4);
    uint8_t *cmask = calloc(bound ? bound : 1, 1), *bc_m = calloc(bound ? bound : 1, 1), *use_m = calloc(bound ? bound : 1, 1);
    uint32_t *cval = malloc((bound ? bound : 1) * sizeof *cval), *loc = calloc(bound ? bound : 1, 4);
    if (!st || !base || !cmask || !bc_m || !use_m || !cval || !loc) { free(st); free(base); free(cmask); free(bc_m); free(use_m); free(cval); free(loc); return; }
    memset(cval, 0xff, (bound ? bound : 1) * sizeof *cval);
    size_t ins = 0, i = 5;
    for (; i < n;) {
        uint32_t op = s[i] & 0xffff, len = s[i] >> 16; if (!len || i + len > n) goto out;
        if (op == 5 && len >= 3 && s[i + 1] < bound && !strncmp((const char *)(s + i + 2), "dm_vertexattr", 13)) st[s[i + 1]] |= 1;
        if (op == 71 && len >= 3 && s[i + 1] < bound && s[i + 2] == 14) st[s[i + 1]] |= 2;
        if (op == 71 && len >= 4 && s[i + 1] < bound && s[i + 2] == 30) loc[s[i + 1]] = s[i + 3] + 1;
        if (op == 43 && len == 4 && s[i + 2] < bound) cval[s[i + 2]] = s[i + 3];
        if (op == 54) break;   // OpFunction
        if (!ins && !(op == 17 || op == 10 || op == 11 || op == 14 || op == 15 || op == 16 || op == 331 || (op >= 2 && op <= 8) || op == 330 || (op >= 71 && op <= 75) || op == 332 || op == 5632 || op == 5633 || op == 317)) ins = i;
        i += len;
    }
    for (; i < n;) {
        uint32_t op = s[i] & 0xffff, len = s[i] >> 16; if (!len || i + len > n) goto out;
        if ((op == 65 || op == 66) && len >= 4 && s[i + 2] < bound && s[i + 3] < bound && (st[s[i + 3]] & 1)) {
            base[s[i + 2]] = s[i + 3];
            cmask[s[i + 2]] = (len >= 5 && s[i + 4] < bound && cval[s[i + 4]] < 4) ? (uint8_t)(1u << cval[s[i + 4]]) : 0xf;
        } else if (op == 61 && len >= 4 && s[i + 2] < bound && s[i + 3] < bound) {
            uint32_t p = s[i + 3]; uint32_t b = (st[p] & 1) ? p : base[p];
            if (b) { base[s[i + 2]] = b; cmask[s[i + 2]] = (st[p] & 1) ? 0xf : cmask[p]; }
        } else if (op == 81 && len >= 5 && s[i + 2] < bound && s[i + 3] < bound && base[s[i + 3]]) {
            base[s[i + 2]] = base[s[i + 3]]; cmask[s[i + 2]] = s[i + 4] < 4 ? (uint8_t)(1u << s[i + 4]) : cmask[s[i + 3]];
        } else if (op == 83 && len >= 4 && s[i + 2] < bound && s[i + 3] < bound && base[s[i + 3]]) {
            base[s[i + 2]] = base[s[i + 3]]; cmask[s[i + 2]] = cmask[s[i + 3]];
        } else if (op == 79 && len >= 5 && s[i + 2] < bound) {
            uint32_t b = s[i + 3] < bound && base[s[i + 3]] ? base[s[i + 3]] : s[i + 4] < bound ? base[s[i + 4]] : 0;
            if (b) { base[s[i + 2]] = b; cmask[s[i + 2]] = 0xf; }
        } else if (op == 124 && len >= 4 && s[i + 3] < bound && base[s[i + 3]]) {
            uint32_t b = base[s[i + 3]]; st[b] |= 4; bc_m[b] |= cmask[s[i + 3]];
        } else {
            for (uint32_t k = 3; k < len; k++) if (s[i + k] < bound && base[s[i + k]]) use_m[base[s[i + k]]] |= cmask[s[i + k]];
        }
        i += len;
    }
    int nd = 0; uint32_t loc_m = 0, bcm = 0, usm = 0;
    for (uint32_t id = 1; id < bound; id++) if ((st[id] & 5) == 5 && !(st[id] & 2)) {
        nd++; if (loc[id] && loc[id] <= 32) loc_m |= 1u << (loc[id] - 1); bcm |= bc_m[id]; usm |= use_m[id];
    }
    if (nd && ins) {
        uint32_t *o = malloc((n + (size_t)nd * 3) * 4); if (!o) goto out;
        memcpy(o, s, ins * 4); size_t k = ins;
        for (uint32_t id = 1; id < bound; id++) if ((st[id] & 5) == 5 && !(st[id] & 2)) { o[k++] = 3u << 16 | 71; o[k++] = id; o[k++] = 14; }
        memcpy(o + k, s + ins, (n - ins) * 4); k += n - ins;
        free(*w); *w = o; *nb = k * 4;
        static _Atomic int lg; if (atomic_fetch_add(&lg, 1) < 6) VLOG("pixel shader %016llx: %d per-vertex inputs read as integers made Flat (DM_VK_ATTR_FLAT, loc=%#x, bc=%#x, other=%#x)", (unsigned long long)key, nd, loc_m, bcm, usm);
    }
out:
    free(st); free(base); free(cmask); free(bc_m); free(use_m); free(cval); free(loc);
}
// DM_VK_TEXID_HIST=<pixel shader key> (restart, diagnostic): that pixel shader counts, in a host-visible histogram of 32768 words reached by its device address, the
// bindless texture index of each sample it takes (the result of its UMin(…, 1048575) index clamps); vka_texhist_poll logs the most sampled IDs with their textures
static uint32_t *g_th_ptr; static uint64_t g_th_bda;
uint64_t vka_frame(void); void vka_tex_id_desc(int id, char *out, size_t n);
static int texhist_buf(void) {
    static int tried; if (tried) return g_th_bda != 0; tried = 1;
    if (!V.bda) return 0;
    VkBuffer b; VkDeviceMemory mem; VkMemoryRequirements mr;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536 * 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &b)) return 0;
    vk.vkGetBufferMemoryRequirements(V.dev, b, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &af, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &mem)) { vk.vkDestroyBuffer(V.dev, b, NULL); return 0; }
    vk.vkBindBufferMemory(V.dev, b, mem, 0);
    void *p = NULL; if (vk.vkMapMemory(V.dev, mem, 0, VK_WHOLE_SIZE, 0, &p)) return 0;
    memset(p, 0, 65536 * 4); g_th_ptr = p;
    VkBufferDeviceAddressInfo bdi = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b};
    g_th_bda = vk.vkGetBufferDeviceAddress(V.dev, &bdi);
    return g_th_bda != 0;
}
void vka_texhist_poll(void) {
    if (!g_th_ptr) return;
    static uint64_t last; uint64_t f = vka_frame(); if (f - last < 90) return; last = f;
    uint32_t top[24] = {0}, cnt[24] = {0}; uint64_t tot = 0; int nz = 0;
    for (uint32_t i = 0; i < 32768; i++) { uint32_t c = g_th_ptr[i]; if (!c) continue; nz++; tot += c;
        for (int k = 0; k < 24; k++) if (c > cnt[k]) { memmove(cnt + k + 1, cnt + k, (23 - k) * 4); memmove(top + k + 1, top + k, (23 - k) * 4); cnt[k] = c; top[k] = i; break; } }
    memset(g_th_ptr, 0, 32768 * 4);
    VLOG("texid hist: frame %llu: %llu samples over %d texture IDs; the most sampled:", (unsigned long long)f, (unsigned long long)tot, nz);
    for (int k = 0; k < 24 && cnt[k]; k++) { char why[320]; vka_tex_id_desc((int)top[k], why, sizeof why);
        VLOG("texid hist:   ID %u: %u samples (%.1f%%): %s", top[k], cnt[k], 100.0 * cnt[k] / (double)tot, why); }
    // the raw handles before the shader's range check (words 32768: count, 32800+: values) and its raw global memory loads (32769: count, 37000+: address lo, hi, word 0)
    uint32_t *R = g_th_ptr; uint32_t na = R[32768] < 4096 ? R[32768] : 4096, nl = R[32769] < 3000 ? R[32769] : 3000;
    uint32_t hv[16] = {0}, hc[16] = {0}; int nh = 0;
    for (uint32_t i = 0; i < na; i++) { uint32_t v = R[32800 + i]; int k = 0; for (; k < nh && hv[k] != v; k++) {} if (k < nh) hc[k]++; else if (nh < 16) hv[nh] = v, hc[nh++] = 1; }
    VLOG("texid hist: %u raw handles recorded (of %u); distinct (first 16):", na, R[32768]);
    for (int k = 0; k < nh; k++) VLOG("texid hist:   handle %#010x (%d): %u", hv[k], (int)hv[k], hc[k]);
    VLOG("texid hist: %u raw global memory loads recorded (of %u); distinct (first 16):", nl, R[32769]);
    uint64_t la[16]; uint32_t lv[16], lc[16]; int nld = 0;
    for (uint32_t i = 0; i < nl; i++) { uint32_t *q = R + 37000 + 3 * i; uint64_t ad = (uint64_t)q[1] << 32 | q[0]; int k = 0;
        for (; k < nld && !(la[k] == ad && lv[k] == q[2]); k++) {} if (k < nld) lc[k]++; else if (nld < 16) la[nld] = ad, lv[nld] = q[2], lc[nld++] = 1; }
    for (int k = 0; k < nld; k++) VLOG("texid hist:   ldg %#llx -> %#010x: %u", (unsigned long long)la[k], lv[k], lc[k]);
    {   // named values (DM_VK_TEXID_IDS): words 32770 count, 46100+ (tag, value) pairs
        uint32_t nc = R[32770] < 4000 ? R[32770] : 4000, tg[32], tv[32], tc[32]; int nt = 0;
        for (uint32_t i = 0; i < nc; i++) { uint32_t a = R[46100 + 2 * i], v = R[46101 + 2 * i]; int k = 0;
            for (; k < nt && !(tg[k] == a && tv[k] == v); k++) {} if (k < nt) tc[k]++; else if (nt < 32) tg[nt] = a, tv[nt] = v, tc[nt++] = 1; }
        VLOG("texid hist: %u named values recorded (of %u); distinct (first 32):", nc, R[32770]);
        for (int k = 0; k < nt; k++) VLOG("texid hist:   %%%u = %#010x: %u", tg[k], tv[k], tc[k]);
    }
    { void vka_addr_probe(uint64_t addr); static int np; if (nld && np < 12) { np++; vka_addr_probe(la[0] & ~31ull); if (nld > 1) vka_addr_probe(la[nld - 1] & ~31ull); } }
    memset(R + 32768, 0, 32768 * 4);
}
static void texid_hist(uint64_t key, uint32_t **w, size_t *nb) {
    if (!VKA_ENV("DM_VK_TEXID_ARM", 0)) return;   // an old env.txt line alone does not turn it on: it adds atomics to every sample of the game's main material shader
    char e[24]; if (!vka_env_str("DM_VK_TEXID_HIST", e, sizeof e) || strtoull(e, NULL, 16) != key || !texhist_buf()) return;
    size_t n = *nb / 4; uint32_t *s = *w; if (n < 5 || s[0] != 0x07230203u) return;
    uint32_t bound = s[3], t_u32 = 0, t_u64 = 0, t_ptr = 0, c_mask = 0, c_two = 0, c_one = 0, c_zero = 0, c_dev = 0, glsl = 0;
    size_t first_fn = 0;
    for (size_t i = 5; i < n; i += s[i] >> 16) {
        uint32_t op = s[i] & 0xffff, len = s[i] >> 16; if (!len) return;
        if (op == 54) { first_fn = i; break; }
        if (op == 21 && len == 4 && s[i + 2] == 32 && s[i + 3] == 0) t_u32 = s[i + 1];
        if (op == 21 && len == 4 && s[i + 2] == 64 && s[i + 3] == 0) t_u64 = s[i + 1];
        if (op == 11 && len >= 3 && !strcmp((const char *)(s + i + 2), "GLSL.std.450")) glsl = s[i + 1];
    }
    for (size_t i = 5; i < first_fn; i += s[i] >> 16) {
        uint32_t op = s[i] & 0xffff, len = s[i] >> 16;
        if (op == 32 && len == 4 && s[i + 2] == 5349 && s[i + 3] == t_u32) t_ptr = s[i + 1];
        if (op == 43 && len == 4 && s[i + 1] == t_u32) { uint32_t v = s[i + 3];
            if (v == 32767) c_mask = s[i + 2]; else if (v == 2) c_two = s[i + 2]; else if (v == 1) c_one = s[i + 2]; else if (v == 0) c_zero = s[i + 2]; }
    }
    int add_mask = !c_mask, add_two = !c_two, add_one = !c_one, add_zero = !c_zero, add_ptr = !t_ptr;
    if (!first_fn || !t_u32 || !glsl) { VLOG("texid hist: shader %016llx: not instrumented (no uint type or GLSL import)", (unsigned long long)key); return; }
    uint32_t nid = bound;
    if (add_mask) c_mask = nid++; if (add_two) c_two = nid++; if (add_one) c_one = nid++; if (add_zero) c_zero = nid++; c_dev = nid++;
    if (!t_u64) t_u64 = nid++; else t_u64 |= 0x80000000u;   // (high bit: present)
    int add_u64 = !(t_u64 & 0x80000000u); t_u64 &= 0x7fffffffu;
    if (add_ptr) t_ptr = nid++;
    uint32_t c_base = nid++;
    // test30 record streams: constants (uint) and the u64 addresses of the two counters
    uint32_t t_i32 = 0, c_256 = 0; for (size_t i = 5; i < first_fn; i += s[i] >> 16) { uint32_t op = s[i] & 0xffff, len = s[i] >> 16;
        if (op == 21 && len == 4 && s[i + 2] == 32 && s[i + 3] == 1) t_i32 = s[i + 1]; }
    for (size_t i = 5; i < first_fn; i += s[i] >> 16) if ((s[i] & 0xffff) == 43 && (s[i] >> 16) == 4 && s[i + 1] == t_i32 && s[i + 3] == 256) c_256 = s[i + 2];
    char le[24]; uint32_t ldg_fn = vka_env_str("DM_VK_TEXID_LDG", le, sizeof le) ? (uint32_t)strtoul(le, NULL, 10) : 0;
    static const uint32_t kv[7] = {4095, 32800, 2999, 37000, 3, 3999, 46100}; uint32_t kc[7]; for (int q = 0; q < 7; q++) kc[q] = nid++;
    uint32_t c_ctrA = nid++, c_ctrB = nid++, c_ctrC = nid++;
    uint32_t vid[16]; int nvid = 0; { char ie[160]; if (vka_env_str("DM_VK_TEXID_IDS", ie, sizeof ie)) for (char *q = ie; *q && nvid < 16;) { char *e2; unsigned long v = strtoul(q, &e2, 10); if (e2 == q) break; vid[nvid++] = (uint32_t)v; q = *e2 ? e2 + 1 : e2; } }
    uint32_t c_tag[16]; for (int q = 0; q < nvid; q++) c_tag[q] = nid++;
    // the UMin(x, 1048575) results
    size_t nhit = 0; for (size_t i = first_fn; i < n; i += s[i] >> 16) if ((s[i] & 0xffff) == 12 && (s[i] >> 16) == 7 && s[i + 3] == glsl && s[i + 4] == 38) {
        uint32_t c = s[i + 6]; for (size_t j = 5; j < first_fn; j += s[j] >> 16) if ((s[j] & 0xffff) == 43 && s[j + 2] == c && s[j + 3] == 1048575) { nhit++; break; } }
    if (!nhit) { VLOG("texid hist: shader %016llx: no texture index clamp found", (unsigned long long)key); return; }
    uint32_t *o = malloc((n + 256 + nhit * 24 + 32768) * 4); if (!o) return; size_t k = 0;
    memcpy(o, s, first_fn * 4); k = first_fn;
    if (add_u64) { o[k++] = 4u << 16 | 21; o[k++] = t_u64; o[k++] = 64; o[k++] = 0; }
    if (add_ptr) { o[k++] = 4u << 16 | 32; o[k++] = t_ptr; o[k++] = 5349; o[k++] = t_u32; }
    if (add_mask) { o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = c_mask; o[k++] = 32767; }
    if (add_two) { o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = c_two; o[k++] = 2; }
    if (add_one) { o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = c_one; o[k++] = 1; }
    if (add_zero) { o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = c_zero; o[k++] = 0; }
    o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = c_dev; o[k++] = 1;   // Scope Device
    o[k++] = 5u << 16 | 43; o[k++] = t_u64; o[k++] = c_base; o[k++] = (uint32_t)g_th_bda; o[k++] = (uint32_t)(g_th_bda >> 32);
    for (int q = 0; q < 7; q++) { o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = kc[q]; o[k++] = kv[q]; }
    for (int q = 0; q < nvid; q++) { o[k++] = 4u << 16 | 43; o[k++] = t_u32; o[k++] = c_tag[q]; o[k++] = vid[q]; }
    { uint64_t a2 = g_th_bda + 32770 * 4; o[k++] = 5u << 16 | 43; o[k++] = t_u64; o[k++] = c_ctrC; o[k++] = (uint32_t)a2; o[k++] = (uint32_t)(a2 >> 32); }
    { uint64_t a0 = g_th_bda + 32768 * 4, a1 = g_th_bda + 32769 * 4;
      o[k++] = 5u << 16 | 43; o[k++] = t_u64; o[k++] = c_ctrA; o[k++] = (uint32_t)a0; o[k++] = (uint32_t)(a0 >> 32);
      o[k++] = 5u << 16 | 43; o[k++] = t_u64; o[k++] = c_ctrB; o[k++] = (uint32_t)a1; o[k++] = (uint32_t)(a1 >> 32); }
    size_t nrec = 0;
    // record: slot = UMin(AtomicIAdd(counter), cap); word w = dbase + slot * stride + j gets vals[j] (uint ids)
    #define TH_REC(CTR, CAP, DBASE, STRIDE, NV, VALS) do { \
        uint32_t cp = nid++, rt = nid++, sl = nid++, ml = nid++, wb = nid++; \
        o[k++] = 4u << 16 | 120; o[k++] = t_ptr; o[k++] = cp; o[k++] = CTR; \
        o[k++] = 7u << 16 | 234; o[k++] = t_u32; o[k++] = rt; o[k++] = cp; o[k++] = c_dev; o[k++] = c_zero; o[k++] = c_one; \
        o[k++] = 7u << 16 | 12; o[k++] = t_u32; o[k++] = sl; o[k++] = glsl; o[k++] = 38; o[k++] = rt; o[k++] = CAP; \
        o[k++] = 5u << 16 | 132; o[k++] = t_u32; o[k++] = ml; o[k++] = sl; o[k++] = STRIDE; \
        o[k++] = 5u << 16 | 128; o[k++] = t_u32; o[k++] = wb; o[k++] = ml; o[k++] = DBASE; \
        for (int j_ = 0; j_ < (NV); j_++) { uint32_t wj = nid++, sh_ = nid++, cv_ = nid++, ad_ = nid++, p_ = nid++; \
            o[k++] = 5u << 16 | 128; o[k++] = t_u32; o[k++] = wj; o[k++] = wb; o[k++] = j_ == 0 ? c_zero : j_ == 1 ? c_one : c_two; \
            o[k++] = 5u << 16 | 196; o[k++] = t_u32; o[k++] = sh_; o[k++] = wj; o[k++] = c_two; \
            o[k++] = 4u << 16 | 113; o[k++] = t_u64; o[k++] = cv_; o[k++] = sh_; \
            o[k++] = 5u << 16 | 128; o[k++] = t_u64; o[k++] = ad_; o[k++] = c_base; o[k++] = cv_; \
            o[k++] = 4u << 16 | 120; o[k++] = t_ptr; o[k++] = p_; o[k++] = ad_; \
            o[k++] = 5u << 16 | 62; o[k++] = p_; o[k++] = (VALS)[j_]; o[k++] = 2; o[k++] = 4; } \
        nrec++; } while (0)
    for (size_t i = first_fn; i < n; i += s[i] >> 16) {
        uint32_t op = s[i] & 0xffff, len = s[i] >> 16;
        memcpy(o + k, s + i, len * 4); k += len;
        if (op == 169 && len == 6 && c_256 && s[i + 5] == c_256 && s[i + 1] == t_i32) {   // OpSelect int cond h 256: the raw handle h
            uint32_t bc = nid++; o[k++] = 4u << 16 | 124; o[k++] = t_u32; o[k++] = bc; o[k++] = s[i + 4];
            uint32_t vv[1] = {bc}; TH_REC(c_ctrA, kc[0], kc[1], c_one, 1, vv);
        }
        if (nvid && len >= 3 && op != 54 && op != 55 && op != 248 && op != 245) for (int q = 0; q < nvid; q++) if (s[i + 2] == vid[q] && op != 59 && op != 65 && op != 66) {   // a named result: (tag, value)
            uint32_t vv[2] = {c_tag[q], s[i + 2]};
            if (s[i + 1] != t_u32) { uint32_t bc = nid++; o[k++] = 4u << 16 | 124; o[k++] = t_u32; o[k++] = bc; o[k++] = s[i + 2]; vv[1] = bc; }
            TH_REC(c_ctrC, kc[5], kc[6], c_two, 2, vv);
        }
        if (op == 57 && len == 6 && ldg_fn && s[i + 3] == ldg_fn) {   // a raw global memory load: address lo, hi and the first word read
            uint32_t b0 = nid++, b1 = nid++, x0 = nid++;
            o[k++] = 4u << 16 | 124; o[k++] = t_u32; o[k++] = b0; o[k++] = s[i + 4];
            o[k++] = 4u << 16 | 124; o[k++] = t_u32; o[k++] = b1; o[k++] = s[i + 5];
            o[k++] = 5u << 16 | 81; o[k++] = t_u32; o[k++] = x0; o[k++] = s[i + 2]; o[k++] = 0;
            uint32_t vv[3] = {b0, b1, x0}; TH_REC(c_ctrB, kc[2], kc[3], kc[4], 3, vv);
        }
        if (op == 12 && len == 7 && s[i + 3] == glsl && s[i + 4] == 38) {
            uint32_t c = s[i + 6]; int hit = 0; for (size_t j = 5; j < first_fn; j += s[j] >> 16) if ((s[j] & 0xffff) == 43 && s[j + 2] == c && s[j + 3] == 1048575) { hit = 1; break; }
            if (!hit) continue;
            uint32_t r = s[i + 2], a = nid++, sh = nid++, cv = nid++, ad = nid++, p = nid++, at = nid++;
            o[k++] = 5u << 16 | 199; o[k++] = t_u32; o[k++] = a; o[k++] = r; o[k++] = c_mask;          // OpBitwiseAnd
            o[k++] = 5u << 16 | 196; o[k++] = t_u32; o[k++] = sh; o[k++] = a; o[k++] = c_two;          // OpShiftLeftLogical
            o[k++] = 4u << 16 | 113; o[k++] = t_u64; o[k++] = cv; o[k++] = sh;                         // OpUConvert
            o[k++] = 5u << 16 | 128; o[k++] = t_u64; o[k++] = ad; o[k++] = c_base; o[k++] = cv;       // OpIAdd
            o[k++] = 4u << 16 | 120; o[k++] = t_ptr; o[k++] = p; o[k++] = ad;                         // OpConvertUToPtr
            o[k++] = 7u << 16 | 234; o[k++] = t_u32; o[k++] = at; o[k++] = p; o[k++] = c_dev; o[k++] = c_zero; o[k++] = c_one;   // OpAtomicIAdd
        }
    }
    #undef TH_REC
    o[3] = nid; free(*w); *w = o; *nb = k * 4;
    VLOG("texid hist: shader %016llx: %zu records (raw handles, ldg %u) instrumented", (unsigned long long)key, nrec, ldg_fn);
    VLOG("texid hist: shader %016llx: %zu texture index clamps instrumented, histogram at %#llx (DM_VK_TEXID_HIST)", (unsigned long long)key, nhit, (unsigned long long)g_th_bda);
}
// A library module's words. With the mesh draws drawn through compute (V.memu, vka_memu.c), a pixel shader of per-primitive inputs is only ever drawn behind the generated
// vertex shader: every module of it is made from its words with those inputs flat (vka_memu_fs_flat), so the variants and retypes made from them are too. A pixel shader the
// profile names in fs_nan_zero has its colour outputs made finite here for the same reason (fs_nan_zero). A pixel shader's form that reads its mesh program's primitive ID
// at a location (vka_memu_fs_of, e->reserved) has the built-in input moved there, in every module too
// A profile's vk_depth_copy pair on Qualcomm's older drivers (V.qcom_old): the interpolated coordinate of a depth-only screen triangle can jump between tiles there, so the shader takes it
// from the pixel's place in the viewport (vka_depth_copy.frag). The descriptors are checked, for older libraries. Not with the resolution scale, whose viewport is another one
int vka_depth_copy_module(const vka_shlib *lib, const dmsh_vk_entry *e) {
    if (!V.qcom_old || !DM_GAME_DEPTH_COPY_FS || !e || e->key != DM_GAME_DEPTH_COPY_FS || e->stage != DMSH_VK_STAGE_FS || e->bind_count != 2 || vka_rs_on()) return 0;
    const dmsh_vk_bind *b = vka_shlib_binds(lib, e);
    return b && !b[0].set && !b[1].set && b[0].count == 1 && b[1].count == 1 && b[0].binding == 256 && b[0].kind == DMSH_VK_KIND_SUPPORT && b[0].desc == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
           b[1].binding == 257 && b[1].kind == DMSH_VK_KIND_TEX && b[1].desc == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}
// Phase 3: max location count available for GS barycentric emulation (<= 32, bounded by device limits).
static uint32_t bary_gs_max_locs(void) {
    uint32_t go = V.props.limits.maxGeometryOutputComponents / 4;
    uint32_t fi = V.props.limits.maxFragmentInputComponents / 4;
    uint32_t m = go < fi ? go : fi;
    if (!m || m > 32) m = 32;
    return m;
}
static int bary_to_gs_words(uint64_t key, const dmsh_vk_entry *e, uint32_t **w, size_t *nb, vka_bary_gs_info *info_out) {
    if (V.bary || !V.geom || e->stage != DMSH_VK_STAGE_FS) return 0;
    vka_bary_gs_info info; size_t on = 0; char er[256] = "";
    uint32_t *o = vka_spv_bary_to_gs(*w, *nb / 4, bary_gs_max_locs(), &info, &on, er, sizeof er);
    if (!o) {
        if (er[0]) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VLOG("pixel shader %016llx: GS barycentric fallback to flatten (%s)", (unsigned long long)key, er); }
        return 0;
    }
    if (info_out) *info_out = info;
    free(*w); *w = o; *nb = on * 4;
    return 1;
}
static uint32_t *lib_words_ex(const vka_shlib *L, const dmsh_vk_entry *e, const dmsh_vk_module *m, size_t *nb, char *err, size_t errn, int use_bary_gs) {
    if (vka_depth_copy_module(L, e)) {
        uint32_t *copy = malloc(sizeof vka_depth_copy_frag);
        if (!copy) { snprintf(err, errn, "out of memory for the depth copy shader"); return NULL; }
        memcpy(copy, vka_depth_copy_frag, sizeof vka_depth_copy_frag); *nb = sizeof vka_depth_copy_frag;
        VLOG("depth copy %016llx: viewport coordinates for the screen triangle", (unsigned long long)e->key);
        return copy;
    }
    uint32_t *w = vka_shlib_spirv(L, m, nb, err, errn);
    if (w && e && e->stage <= DMSH_VK_STAGE_GS && V.props.limits.maxCombinedClipAndCullDistances == 8) *nb = vka_spv_trim_cull(w, *nb / 4) * 4;   // eight clip distances and a spare cull distance: one over the limit
    // Handle arrays a compute shader indexes: marked NonUniform where the index can differ between invocations (a device without the feature keeps the module as built)
    if (w && e && e->stage == DMSH_VK_STAGE_CS && V.sampled_nonuniform && VKA_ENV("DM_VK_C2A_NONUNIFORM", 1)) {
        uint64_t indexed = 0; const dmsh_vk_bind *bind = vka_shlib_binds(L, e);
        for (unsigned i = 0; bind && i < e->bind_count; i++) {
            const dmsh_vk_bind *b = &bind[i];
            if (b->set == DMSH_VK_SET_DRAW && b->count > 1 && b->binding < 64
                && ((b->kind == DMSH_VK_KIND_TEX_C2A && (b->desc == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || b->desc == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE))
                    || (b->kind == DMSH_VK_KIND_SAMP_C2A && b->desc == VK_DESCRIPTOR_TYPE_SAMPLER))) indexed |= UINT64_C(1) << b->binding;
        }
        size_t on = 0; uint32_t *o = vka_spv_sampled_nonuniform(w, *nb / 4, indexed, &on);
        if (o) { free(w); w = o; *nb = on * 4; }
    }
    // Refuse only modules declaring Int64ImageEXT. Ordinary modules and buffer
    // address lowering remain available on devices without 64-bit image atomics.
    if (w && !V.image_atomic64) {
        for (size_t i = 5; i + 1 < *nb / 4 && w[i] == ((2u << 16) | 17u); i += 2) {
            if (w[i + 1] != 5016) continue;
            snprintf(err, errn, "shader requires VK_EXT_shader_image_atomic_int64 and R64_UINT storage atomics");
            free(w);
            return NULL;
        }
    }
    if (w && e && e->stage == DMSH_VK_STAGE_FS && fs_nan_zero_key(e->key)) fs_nan_zero(e->key, &w, nb);
    if (w && e && e->stage == DMSH_VK_STAGE_VS) vs_precise(e->key, &w, nb);
    if (w && e && e->stage == DMSH_VK_STAGE_FS) attr_flat(e->key, &w, nb);
    if (w && e && e->stage == DMSH_VK_STAGE_FS) texid_hist(e->key, &w, nb);
    if (w && V.memu && e && e->stage == DMSH_VK_STAGE_FS && (e->flags & DMSH_VK_F_MESH_PRIM)) {
        size_t on = 0; char e2[160]; uint32_t *o = vka_memu_fs_flat(w, *nb / 4, &on, e2, sizeof e2);
        if (o) { free(w); w = o; *nb = on * 4; }
        else if (e2[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("pixel shader %016llx: per-primitive inputs not made flat (%s): its pipelines are refused", (unsigned long long)e->key, e2); }
    }
    if (w && e && e->stage == DMSH_VK_STAGE_FS && e->reserved) {
        size_t on = 0; uint32_t *o = vka_memu_fs_pid(w, *nb / 4, (int)e->reserved - 1, &on, err, errn);
        free(w); w = o; *nb = on * 4;   // (NULL: refused with the reason in err; as built it would read another ID)
    }
    if (w && e && e->stage == DMSH_VK_STAGE_FS) {
        if (use_bary_gs) {   // the weights and per-vertex values from the synthetic geometry shader (vka_spv_bary_to_gs)
            if (!bary_to_gs_words(e->key, e, &w, nb, NULL)) { snprintf(err, errn, "GS barycentric rewrite unavailable"); free(w); return NULL; }
        } else bary_flatten(e->key, e, &w, nb);   // 350: every module of a pixel shader, on a device without barycentrics (a library built before per_vertex_inputs)
    }
    if (w && e && e->stage == DMSH_VK_STAGE_FS) kill_demote(e->key, &w, nb);   // 350 (PR #965): early discards ahead of implicit derivatives made demotions, in every module of a pixel shader
    if (w && e) shfl_up(e->key, e->stage, &w, nb);
    if (w && e && e->stage == DMSH_VK_STAGE_FS) fs_warp(e->key, &w, nb);   // 355: butterfly shuffles native, a constant store's election dropped
    if (w && e && (e->stage == DMSH_VK_STAGE_FS || e->stage == DMSH_VK_STAGE_VS)) gmem_group(e->key, e->stage, &w, nb);   // 355: one lookup for the reads at one pointer
    if (w && e && e->stage == DMSH_VK_STAGE_FS && VKA_ENV("DM_VK_VRS", 0) > 0) { size_t on = 0; uint32_t *o = vka_spv_sample_zero(w, *nb / 4, &on); if (o) { free(w); w = o; *nb = on * 4; } }   // 355: so coarse shading can take it
    if (w && e) gmem_short(e->key, e->stage, &w, nb);   // 355: the pool search starts at the chunk's bounds (after gmem_group, before loop_guard counts the loops' turns)
    if (w && e && e->stage == DMSH_VK_STAGE_CS) loop_guard(e->key, &w, nb);   // DM_VK_LOOP_GUARD: every module of a listed compute shader
    return w;
}
static uint32_t *lib_words(const vka_shlib *L, const dmsh_vk_entry *e, const dmsh_vk_module *m, size_t *nb, char *err, size_t errn) {
    return lib_words_ex(L, e, m, nb, err, errn, 0);
}
int vka_shader_pixel_cuts(vka_shader *s) {   // the replay thread only
    if (!s->pixel_cuts) {
        const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
        size_t nb = 0; char err[256] = ""; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
        s->pixel_cuts = (uint16_t)((w ? vka_spv_pixel_cuts(w, nb / 4) : VKA_CUTS_ALL) + 1);
        free(w);
    }
    return s->pixel_cuts - 1;
}
// EVOLVED: 273 — the adapted module of a compute shader the driver refused (vka_pso.c cs_build, vka_csretry.h): the words of the module it refused as made for the device
// (lib_words, prep_words), through SPIRV-Tools' --redundancy-elimination and --simplify-instructions (libdmspvopt.so, dm/gfx/vk_android/spvopt), validated for
// Vulkan 1.3 before and after. VK_NULL_HANDLE when the library or the passes are not there (*why says which); the caller destroys the module
#include <dlfcn.h>
VkShaderModule vka_shader_cs_adapted(vka_shader *s, const char **why) {
    static int looked; static int (*adapt)(const uint32_t *, size_t, uint32_t **, size_t *); static void (*afree)(uint32_t *);
    if (!looked) { looked = 1; void *h = dlopen("libdmspvopt.so", RTLD_NOW | RTLD_LOCAL);
                   if (h) { adapt = (int (*)(const uint32_t *, size_t, uint32_t **, size_t *))dlsym(h, "dm_spvopt_adapt"); afree = (void (*)(uint32_t *))dlsym(h, "dm_spvopt_free"); } }
    if (!adapt || !afree) { *why = "libdmspvopt.so not loaded"; return VK_NULL_HANDLE; }
    char err[256]; const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, cs_variant(s));
    size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
    if (!w) { *why = "no base module"; return VK_NULL_HANDLE; }
    prep_words(s->e, s->key, &w, &nb);
    uint32_t *o = NULL; size_t on = 0; int rc = adapt(w, nb / 4, &o, &on);
    free(w);
    if (rc || !o) { *why = rc == -3 ? "the passes or their validation failed" : "the adaptation failed"; return VK_NULL_HANDLE; }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
    VkShaderModule mod = VK_NULL_HANDLE; VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod);
    afree(o);
    if (r) { *why = "vkCreateShaderModule refused the adapted words"; return VK_NULL_HANDLE; }
    return mod;
}
static VkShaderModule spv_module_(VkDevice dev, const vka_shlib *L, const dmsh_vk_entry *e, const dmsh_vk_module *m, uint64_t key, const char **why, char *err, size_t errn, uint8_t *fcomp, dmsh_vk_bind *legacy, dmsh_vk_entry *vin, int deferred) {
    if (deferred && !legacy && !fcomp && !vin) return VK_NULL_HANDLE;
    size_t nb = 0; uint32_t *w = lib_words(L, e, m, &nb, err, errn);
    if (!w) { *why = err; return VK_NULL_HANDLE; }
    if (legacy) {
        int fixed = vka_mixed_bindings(w, nb / sizeof *w, legacy, e->bind_count);
        static _Atomic unsigned reports;
        if (fixed && atomic_fetch_add(&reports, 1) < 32)
            VLOGQ(shader, "shader %016llx: recovered %d uniform-buffer texture bindings with separate samplers", (unsigned long long)key, fixed);
    }
    if (fcomp && vka_spv_fout_comps(w, nb / 4, fcomp)) memset(fcomp, 0xf, 8);   // a pixel shader's output components (the colour write mask: vka_draw.c)
    if (vin) {
        vka_spv_vin_arrays(w, nb / 4, &vin->vin_mask, &vin->vin_types);
        if (vin->vin_mask != e->vin_mask || vin->vin_types != e->vin_types)
            VLOGQ(shader, "shader %016llx: recovered vertex input array locations (%#x -> %#x)", (unsigned long long)key, e->vin_mask, vin->vin_mask);
    }
    if (deferred) { free(w); return VK_NULL_HANDLE; }
    prep_words(e, key, &w, &nb);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nb, .pCode = w};
    VkShaderModule mod = VK_NULL_HANDLE; VkResult r = vk.vkCreateShaderModule(dev, &ci, NULL, &mod);
    free(w);
    if (r) { snprintf(err, errn, "vkCreateShaderModule %d (variant %u of %016llx)", r, m->variant, (unsigned long long)key); *why = err; return VK_NULL_HANDLE; }
    return mod;
}
static VkShaderModule spv_module(const vka_shlib *L, const dmsh_vk_entry *e, const dmsh_vk_module *m, uint64_t key, const char **why, char *err, size_t errn) { return spv_module_(V.dev, L, e, m, key, why, err, errn, NULL, NULL, NULL, 0); }
// An unslotted module on the compiler device. Use the same variant, SPIR-V edits and
// module hooks as the dispatch. A refusal leaves the import record incomplete.
VkShaderModule vka_hold_module(VkDevice dev, vka_shader *cs) {
    const dmsh_vk_module *m = vka_shlib_module(cs->lib, cs->e, cs_variant(cs));
    if (!m) return VK_NULL_HANDLE;
    const char *why = NULL; char err[256];
    VkShaderModule mod = spv_module_(dev, cs->lib, cs->e, m, cs->key, &why, err, sizeof err, NULL, NULL, NULL, 0);
    if (!mod) VRED_ONCE("hold compute module: %s", why);
    return mod;
}
// An instanced variant (vka_draw.c's instanced runs): the base module with the uniform block at `binding` read at data[i + d] (vka_spv_instance), made from the
// library's SPIR-V; the caller caches it. VK_NULL_HANDLE (the reason logged a few times) when the shader cannot take it
VkShaderModule vka_shader_inst_module(vka_shader *s, uint32_t binding, uint32_t loc) {
    char err[256]; const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
    if (!w) return VK_NULL_HANDLE;
    prep_words(s->e, s->key, &w, &nb);
    size_t on = 0; uint32_t *o = vka_spv_instance(w, nb / 4, binding, loc, &on, err, sizeof err);
    free(w);
    if (o) { on *= 4; ubo_row_mask(s->key, s->e->stage, &o, &on); on /= 4; }   // 350 (PR #968): the instance offset is added to the masked index: the sum gets a mask of its own
    if (!o) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("instanced runs: shader %016llx (binding %u) takes no variant: %s", (unsigned long long)s->key, binding, err); return VK_NULL_HANDLE; }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
    VkShaderModule mod = VK_NULL_HANDLE; VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod);
    free(o);
    if (r) { VRED("instanced runs: variant of %016llx (binding %u): vkCreateShaderModule %d", (unsigned long long)s->key, binding, r); return VK_NULL_HANDLE; }
    return mod;
}
// A variant owns its module and its rewrite slots. Copy the source's immutable data, leaving its live modules and pins with the source.
void vka_shader_own_init(vka_shader *v, const vka_shader *s, VkShaderModule mod) {
    *v = (vka_shader){.key = s->key, .e = s->e, .b = s->b, .lib = s->lib, .mods = {[DMSH_VK_MOD_BASE] = mod}, .own_mod = 1,
                      .c1 = s->c1, .c1_len = s->c1_len, .bad = s->bad, .gs_fx = s->gs_fx, .chash = s->chash};
    memcpy(v->fcomp, s->fcomp, sizeof v->fcomp);
}
// A pixel shader drawn behind another mesh module than its own (vka_draw.c mesh_cut's depth draw): its base module with the inputs moved or made constant by map
// (vka_spv_input_remap), as a shader of its own (another key, so neither the pipeline table nor the prewarm list takes it for the library's shader). Made once per
// (shader, map); NULL when the rewrite refuses it (logged)
vka_shader *vka_shader_remap(vka_shader *s, uint64_t map) {
    static struct { vka_shader *s, *v; uint64_t map; } cache[32]; static int ncache; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (!s || s->e->stage != DMSH_VK_STAGE_FS) return NULL;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < ncache; i++) if (cache[i].s == s && cache[i].map == map) { vka_shader *v = cache[i].v; pthread_mutex_unlock(&mu); return v; }
    vka_shader *v = NULL; char err[256] = ""; uint32_t mv = 0, cs = 0;
    const dmsh_vk_module *m = ncache < 32 ? vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE) : NULL;
    size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
    if (w && (s->e->flags & DMSH_VK_F_SUBGROUP)) sub_words(s->key, s->e->stage, s->e->stage, &w, &nb);
    size_t on = 0; uint32_t *o = w ? vka_spv_input_remap(w, nb / 4, map, &on, &mv, &cs, err, sizeof err) : NULL;
    free(w);
    VkShaderModule mod = VK_NULL_HANDLE;
    if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o}; VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod);
             if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; } }
    free(o);
    if (mod && (v = calloc(1, sizeof *v))) {
        vka_shader_own_init(v, s, mod);
        v->key = s->key ^ 0x52454d41505f5053ull ^ map * 0x9E3779B97F4A7C15ull;   // ("REMAP_PS"): no library key
        VLOGQ(shader, "pixel shader %016llx for another mesh module: inputs at locations %#x moved, at %#x made (0, 0, 0, 1) (map %016llx)", (unsigned long long)s->key, mv, cs, (unsigned long long)map);
    } else {
        if (mod) vk.vkDestroyShaderModule(V.dev, mod, NULL);
        VRED("pixel shader %016llx: its inputs not moved for another mesh module (map %016llx): %s", (unsigned long long)s->key, (unsigned long long)map, err[0] ? err : ncache >= 32 ? "too many such shaders" : "nothing to move");
    }
    if (ncache < 32) { cache[ncache].s = s; cache[ncache].map = map; cache[ncache++].v = v; }
    pthread_mutex_unlock(&mu);
    return v;
}
// A boot prediction's lookups (vka_shader_trial; vka_pso.c vka_prediction.inc): a shader refused then is undone instead of kept (a later draw makes it again and decides),
// one made then is marked pred_only, and a module refused then marks the trial bad instead of being remembered
static _Thread_local int g_trial, g_trial_bad;
VkShaderModule vka_shader_module(vka_shader *s, int variant) {
    if (variant < 0 || variant > DMSH_VK_MOD_SHUFFLE_LDS) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mu); held(s, "library"); VkShaderModule have = s->mods[variant]; pthread_mutex_unlock(&g_mu);
    if (have || (variant == DMSH_VK_MOD_BASE && s->own_mod)) return have;   // (own_mod: its maker's module, which the library's words do not give)
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, variant);
    if (!m) return VK_NULL_HANDLE;
    const char *why = NULL; char err[256];
    VkShaderModule mod = spv_module(s->lib, s->e, m, s->key, &why, err, sizeof err);
    if (!mod) { g_trial_bad |= g_trial; static _Atomic int n; if (!g_trial && atomic_fetch_add(&n, 1) < 8) VRED("shader %016llx variant %d: %s", (unsigned long long)s->key, variant, why); return VK_NULL_HANDLE; }
    pthread_mutex_lock(&g_mu);
    have = s->mods[variant];
    if (!have) s->mods[variant] = mod;
    pthread_mutex_unlock(&g_mu);
    if (have) { vk.vkDestroyShaderModule(V.dev, mod, NULL); return have; }
    return mod;
}
// A geometry shader that writes memory, with those writes made by one run per primitive (vka_spv_gs_claim: the Adreno 840 runs a geometry shader several times for each
// primitive, each run writing memory). out NULL: only counts them. Made from the base module after the one-invocation subgroup rewrite
static int gs_words(vka_shader *s, uint32_t **out, size_t *on, char *err, size_t errn) {
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, errn) : NULL;
    if (!w) return -1;
    prep_words(s->e, s->key, &w, &nb);
    int r = vka_spv_gs_claim(w, nb / 4, VKA_GS_CLAIM_BINDING, out, on, err, errn);
    free(w); return r;
}
VkShaderModule vka_shader_gs_module(vka_shader *s) {
    if (s->gs_fx <= 0) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mu); held(s, "geometry claim"); VkShaderModule have = s->gs_claim; pthread_mutex_unlock(&g_mu);
    if (have) return have;
    uint32_t *o = NULL; size_t on = 0; char err[256] = ""; VkShaderModule mod = VK_NULL_HANDLE;
    if (gs_words(s, &o, &on, err, sizeof err) > 0 && o) {
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
        VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; }
    }
    free(o);
    if (!mod) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("geometry shader %016llx: module with the claim not made: %s", (unsigned long long)s->key, err); return VK_NULL_HANDLE; }
    pthread_mutex_lock(&g_mu);
    have = s->gs_claim;
    if (!have) s->gs_claim = mod;
    pthread_mutex_unlock(&g_mu);
    if (have) { vk.vkDestroyShaderModule(V.dev, mod, NULL); return have; }
    return mod;
}
// A task or mesh shader's base module with its specialization constants made plain constants, the GL depth one (DMSH_VK_SPEC_GL_DEPTH) set to gl, when it reads a subgroup
// lane built-in (vka_spv_spec_freeze: Qualcomm's driver reads the lane as 0 in a compute or mesh module with any specialization constant, and the translated mesh code takes
// its vertex and primitive slots from the lane). Made once per value; VK_NULL_HANDLE: the module needs none, its pipelines take the base module and VkSpecializationInfo
// On by default (DM_VK_SPEC_FOLD=0 turns it off). Right lanes once made the plane stores of the translator's mesh code (a chain of per-component stores into the output
// arrays at a lane-derived vertex) run Qualcomm's compiler out of memory; the translator now stores them into a workgroup copy written to the outputs once (docs/reference/shaders.md,
// "Mesh plane stores into outputs exhaust Qualcomm's compiler"), which needs a library of that chain
VkShaderModule vka_shader_spec_module(vka_shader *s, int gl) {
    if (!VKA_ENV("DM_VK_SPEC_FOLD", 1)) return VK_NULL_HANDLE;
    gl = gl != 0;
    pthread_mutex_lock(&g_mu); held(s, "folded"); VkShaderModule have = s->frz[gl]; int none = s->frz_none; pthread_mutex_unlock(&g_mu);
    if (have || none) return have;
    char err[256] = ""; VkShaderModule mod = VK_NULL_HANDLE;
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
    if (w) prep_words(s->e, s->key, &w, &nb);
    size_t on = 0; uint32_t *o = w ? vka_spv_spec_freeze(w, nb / 4, DMSH_VK_SPEC_GL_DEPTH, (uint32_t)gl, &on) : NULL;
    free(w);
    if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
             VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); free(o);
             if (r) { mod = VK_NULL_HANDLE; static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("%s shader %016llx: module with its specialization constants folded not made (vkCreateShaderModule %d): its subgroup lanes read 0 on Qualcomm's driver", stage_name(s->e->stage), (unsigned long long)s->key, r); }
             else { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOGQ(shader, "%s shader %016llx: specialization constants folded into the module (GL depth %d), so its subgroup lanes read right", stage_name(s->e->stage), (unsigned long long)s->key, gl); } }
    pthread_mutex_lock(&g_mu);
    if (!mod) s->frz_none = 1;
    else if (s->frz[gl]) { VkShaderModule had = s->frz[gl]; pthread_mutex_unlock(&g_mu); vk.vkDestroyShaderModule(V.dev, mod, NULL); return had; }
    else s->frz[gl] = mod;
    pthread_mutex_unlock(&g_mu);
    return mod;
}

// A geometry shader's module for one vertex / pixel pair: outputs added for the pixel inputs it does not write (vka_spv_gs_link: the passthrough copies a geometry shader
// translated alone lacks; Qualcomm's driver refuses such a pipeline with -13). Slotted by pair and claim choice. VK_NULL_HANDLE: nothing to add, or
// not made (logged): the caller's module as before
struct vka_gslink { struct vka_gslink *next; uint64_t vs, fs; int claim; vka_mh h; };
static struct vka_gslink *gl_find(struct vka_gslink *l, uint64_t vs, uint64_t fs, int claim) { for (; l; l = l->next) if (l->vs == vs && l->fs == fs && l->claim == claim) break; return l; }
static uint32_t *base_words(vka_shader *s, size_t *nb, char *err, size_t errn) {
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    return m ? lib_words(s->lib, s->e, m, nb, err, errn) : NULL;
}
VkShaderModule vka_shader_gs_link_module(vka_shader *gs, vka_shader *vs, vka_shader *fs, int claim) {
    if (!gs || !vs || !fs || !VKA_ENV("DM_VK_GS_LINK", 1)) return VK_NULL_HANDLE;
    VkShaderModule mod = VK_NULL_HANDLE, drop = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mu);
    held(gs, "geometry link");
    struct vka_gslink *l = gl_find(gs->gslink, vs->key, fs->key, claim); int again = l != NULL, have = l && vka_mh_get(&l->h, &mod);
    pthread_mutex_unlock(&g_mu);
    if (have) return mod;
    char err[256] = ""; size_t gn = 0, vn = 0, fn = 0, on = 0; uint32_t *g = NULL, *o = NULL, copied = 0, nulled = 0;
    if (claim) { if (gs_words(gs, &g, &gn, err, sizeof err) <= 0) { free(g); g = NULL; } }   // (gn in words)
    else if ((g = base_words(gs, &gn, err, sizeof err))) { prep_words(gs->e, gs->key, &g, &gn); gn /= 4; }
    uint32_t *v = g ? base_words(vs, &vn, err, sizeof err) : NULL, *f = v ? base_words(fs, &fn, err, sizeof err) : NULL;
    if (f) o = vka_spv_gs_link(g, gn, v, vn / 4, f, fn / 4, &copied, &nulled, &on, err, sizeof err);
    if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
             VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; } }
    free(g); free(v); free(f); free(o);
    if (mod && !again) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOGQ(shader, "geometry shader %016llx: outputs added for pixel shader %016llx's inputs it does not write: locations %#x copied from vertex shader %016llx, %#x null (vka_spv_gs_link)",
                                                                       (unsigned long long)gs->key, (unsigned long long)fs->key, copied, (unsigned long long)vs->key, nulled); }
    else if (err[0]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("geometry shader %016llx with pixel shader %016llx: inputs it does not write not added (%s); a driver may refuse the pipeline", (unsigned long long)gs->key, (unsigned long long)fs->key, err); }
    pthread_mutex_lock(&g_mu);   // (two threads may have made it at once: the first one in the list wins, the other's module is destroyed; no pipeline was made from it)
    if (!(l = gl_find(gs->gslink, vs->key, fs->key, claim)) && (l = calloc(1, sizeof *l))) { l->next = gs->gslink; l->vs = vs->key; l->fs = fs->key; l->claim = claim; gs->gslink = l; }
    if (l) mod = vka_mh_put(&l->h, mod, &drop);
    pthread_mutex_unlock(&g_mu);
    if (drop) vk.vkDestroyShaderModule(V.dev, drop, NULL);
    return mod;
}
// The base vertex module with the inputs of umask / smask retyped (vka_spvpatch.c), slotted by pair of masks
struct vka_vinmod { struct vka_vinmod *next; uint32_t u, s; vka_mh h; };
static struct vka_vinmod *vin_find(struct vka_vinmod *l, uint32_t u, uint32_t s) { for (; l; l = l->next) if (l->u == u && l->s == s) break; return l; }
// A rewritten module (none: the rewrite refused) into its node of *list. Two threads (the frame path and a prewarm or optimizer thread) may have made it at once: the
// first one in the list wins, the other's module is destroyed (no pipeline was made from it: it never left its maker)
static VkShaderModule vin_put(struct vka_vinmod **list, uint32_t u, uint32_t s, VkShaderModule mod) {
    VkShaderModule drop = VK_NULL_HANDLE;
    if (!mod && g_trial) { g_trial_bad = 1; return VK_NULL_HANDLE; }   // (a prediction's refusal is not remembered: the caller's base module is not used, vka_shader_trial_bad)
    pthread_mutex_lock(&g_mu);
    struct vka_vinmod *v = vin_find(*list, u, s);
    if (!v && (v = calloc(1, sizeof *v))) { v->next = *list; v->u = u; v->s = s; *list = v; }
    if (v) mod = vka_mh_put(&v->h, mod, &drop);
    pthread_mutex_unlock(&g_mu);
    if (drop) vk.vkDestroyShaderModule(V.dev, drop, NULL);
    return mod;
}
VkShaderModule vka_shader_vin_module(vka_shader *s, uint32_t umask, uint32_t smask) {
    VkShaderModule mod = VK_NULL_HANDLE; char err[256] = "";
    pthread_mutex_lock(&g_mu);
    held(s, "retyped vertex");
    struct vka_vinmod *v = vin_find(s->vin, umask, smask); int have = v && vka_mh_get(&v->h, &mod);
    pthread_mutex_unlock(&g_mu);
    if (!have) {
        const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
        size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
        if (w) prep_words(s->e, s->key, &w, &nb);
        size_t on = 0; uint32_t *o = w ? vka_spv_vin_retype(w, nb / 4, umask, smask, &on, err, sizeof err) : NULL;
        if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
                 VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; } }
        free(w); free(o);
        if (!mod) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("vertex shader %016llx: inputs %#x (uint) / %#x (int) not retyped: %s; the base module reads them as floats", (unsigned long long)s->key, umask, smask, err); }
        mod = vin_put(&s->vin, umask, smask, mod);
    }
    return mod ? mod : vka_shader_module(s, DMSH_VK_MOD_BASE);   // (the rewrite refused: the base module)
}
// The base pixel module with the float outputs of umask / smask retyped for integer attachments (vka_spvpatch.c vka_spv_fout_retype): made once per pair of masks, as the vertex ones
VkShaderModule vka_shader_fout_module(vka_shader *s, uint32_t umask, uint32_t smask) {
    VkShaderModule mod = VK_NULL_HANDLE; char err[256] = "";
    pthread_mutex_lock(&g_mu);
    held(s, "retyped pixel");
    struct vka_vinmod *v = vin_find(s->fout, umask, smask); int again = v != NULL, have = v && vka_mh_get(&v->h, &mod);
    pthread_mutex_unlock(&g_mu);
    if (!have) {
        const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
        size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
        if (w) prep_words(s->e, s->key, &w, &nb);
        size_t on = 0; uint32_t *o = w ? vka_spv_fout_retype(w, nb / 4, umask, smask, &on, err, sizeof err) : NULL;
        if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
                 VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; } }
        free(w); free(o);
        if (!mod) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("pixel shader %016llx: outputs %#x (uint) / %#x (int) not retyped for their integer targets: %s; the base module, whose float outputs those targets do not take", (unsigned long long)s->key, umask, smask, err); }
        else if (!again) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(shader, "pixel shader %016llx: float outputs %#x (uint) / %#x (int) retyped for their integer targets (their bits written as they are)", (unsigned long long)s->key, umask, smask); }
        mod = vin_put(&s->fout, umask, smask, mod);
    }
    return mod ? mod : vka_shader_module(s, DMSH_VK_MOD_BASE);   // (the rewrite refused: the base module)
}
// The yes / no questions of the draw path, which builds no pipeline and so must hold no handle: asked of the node (vka_mh_has). The first question of a kind makes
// the module once, under a hold of its own, to learn the answer
#define MOD_ASK(find, make) \
    for (int pass = 0; ; pass++) { \
        pthread_mutex_lock(&g_mu); __typeof__(find) v_ = (find); int known = v_ != NULL, own = v_ && vka_mh_has(&v_->h); pthread_mutex_unlock(&g_mu); \
        if (known || pass) return own; \
        vka_shader *one_[1] = {s}; vka_shader_pin(one_, 1); (void)(make); vka_shader_unpin(one_, 1); \
    }
int vka_shader_fout_retyped(vka_shader *s, uint32_t umask, uint32_t smask) { MOD_ASK(vin_find(s->fout, umask, smask), vka_shader_fout_module(s, umask, smask)) }
// A compute module with the float storage images at bindings of umask / smask retyped as uint / int images (vka_spvpatch.c vka_spv_img_retype), for integer textures bound
// there: made once per pair of masks from the module the pipeline would use (cs_variant, as vka_shader_cs_module). VK_NULL_HANDLE when it cannot be made (logged): the caller
// keeps the base pipeline, whose bound views read the bits as floats (vka_tex.c class_twin)
struct vka_imgmod { struct vka_imgmod *next; uint64_t u, s; vka_mh h; };
static struct vka_imgmod *img_find(struct vka_imgmod *l, uint64_t u, uint64_t s) { for (; l; l = l->next) if (l->u == u && l->s == s) break; return l; }
VkShaderModule vka_shader_img_module(vka_shader *s, uint64_t umask, uint64_t smask) {
    VkShaderModule mod = VK_NULL_HANDLE, drop = VK_NULL_HANDLE; char err[256] = "";
    pthread_mutex_lock(&g_mu);
    held(s, "retyped compute");
    struct vka_imgmod *v = img_find(s->img, umask, smask); int again = v != NULL, have = v && vka_mh_get(&v->h, &mod);
    pthread_mutex_unlock(&g_mu);
    if (have) return mod;
    int var = cs_variant(s);
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, var);
    size_t nb = 0; uint32_t *w = m ? lib_words(s->lib, s->e, m, &nb, err, sizeof err) : NULL;
    if (w) prep_words(s->e, s->key, &w, &nb);
    size_t on = 0; uint32_t *o = NULL;
    if (w && s->pool_rt) {   // the masks name the words its handles come from (vka_draw.c cs_pipe)
        uint32_t at[64], c1b = UINT32_MAX; uint8_t cl[64]; int nt = s->n_tex_at, n = nt + s->n_im_at;
        for (int k = 0; k < n; k++) { int bit = k < nt ? k : 48 + k - nt; at[k] = k < nt ? s->tex_at[k] : s->im_at[k - nt]; cl[k] = umask >> bit & 1 ? 1 : smask >> bit & 1 ? 2 : 0; }
        for (uint32_t k = 0; k < s->e->bind_count; k++) if (s->b[k].kind == DMSH_VK_KIND_C1) c1b = s->b[k].binding;
        o = vka_spv_pool_retype(w, nb / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_TEX_BINDING, DMSH_VK_POOL_IMG_BINDING, DMSH_VK_SET_DRAW, c1b != UINT32_MAX ? vka_shlib_c1(s->lib, s->e) : NULL, s->e->c1_len, c1b, at, cl, nt, n, &on, err, sizeof err);
        if (!o && !err[0]) snprintf(err, sizeof err, "no read or write of these words' textures was found");
    } else if (w) o = vka_spv_tex_variant(w, nb / 4, 0, umask, smask, vka_rs_q / 4.0f, &on, err, sizeof err);   // (compute: stage 0's binding range)
    if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
             VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; } }
    free(w); free(o);
    if (!again || !mod) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) {
        if (mod) VLOGQ(shader, "compute shader %016llx: images and textures at bindings %#llx (uint) / %#llx (int; in both: rectangle, its coordinates normalized) retyped for the integer textures bound there (their bits read and written as they are)",
                      (unsigned long long)s->key, (unsigned long long)umask, (unsigned long long)smask);
        else VRED("compute shader %016llx: images and textures at bindings %#llx (uint) / %#llx (int) not retyped for their integer textures: %s; the base module, which reads them as floats",
                  (unsigned long long)s->key, (unsigned long long)umask, (unsigned long long)smask, err); } }
    pthread_mutex_lock(&g_mu);
    if (!(v = img_find(s->img, umask, smask)) && (v = calloc(1, sizeof *v))) { v->next = s->img; v->u = umask; v->s = smask; s->img = v; }
    if (v) mod = vka_mh_put(&v->h, mod, &drop);
    pthread_mutex_unlock(&g_mu);
    if (drop) vk.vkDestroyShaderModule(V.dev, drop, NULL);
    return mod;
}
int vka_shader_img_ok(vka_shader *s, uint64_t umask, uint64_t smask) { MOD_ASK(img_find(s->img, umask, smask), vka_shader_img_module(s, umask, smask)) }
// A graphics stage's module with its float textures and images at the bindings of tex_u / tex_s (of its binding range) retyped as uint / int (vka_spv_img_retype), for
// integer texture views bound there (an R16G16_UINT, R32_UINT or RGBA8_UINT view: the hardware hands the shader their integer bits, and a float view of the same size,
// class_twin, converts them). Made on top of what the pipeline would use: the library variant, the vertex input or pixel output retype, the folded specialization constants.
// Made once per key; VK_NULL_HANDLE when it cannot be made (logged once per shader): the caller keeps the module without it
// An evaluation module's execution modes set to mode (vka_tess.h), in place. 0 = not an evaluation module with one domain, one spacing and one winding: not made (Elden Native)
static int tess_words(uint32_t **words, size_t *bytes, unsigned mode) {
    size_t count = *bytes / sizeof(uint32_t), end_modes = 0, point = 0;
    uint32_t *w = *words, entry = 0;
    if (!mode || !vka_tess_mode_valid(mode) || count < 5 || *bytes % sizeof *w) return 0;
    unsigned primitive = 0, spacing = 0, order = 0;
    for (size_t i = 5; i < count;) {
        unsigned n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || n > count - i) return 0;
        if (op == 15 && n >= 4 && w[i + 1] == 2) entry = w[i + 2];   // OpEntryPoint TessellationEvaluation
        if (op == 16 && n >= 3 && w[i + 1] == entry && entry) {
            unsigned execution_mode = w[i + 2];
            end_modes = i + n;
            if (execution_mode == 22 || execution_mode == 24 || execution_mode == 25) {
                if (n != 3 || primitive++) return 0;
                w[i + 2] = (const unsigned[]){22, 24, 25}[mode & VKA_TESS_PRIMITIVE];
            } else if (execution_mode >= 1 && execution_mode <= 3) {
                if (n != 3 || spacing++) return 0;
                w[i + 2] = mode & 4 ? 2 : mode & 16 ? 3 : 1;
            } else if (execution_mode == 4 || execution_mode == 5) {
                if (n != 3 || order++) return 0;
                w[i + 2] = mode & VKA_TESS_CW ? 4 : 5;
            } else if (execution_mode == 10) {
                if (n != 3 || point) return 0;
                point = i;
            }
        }
        i += n;
    }
    if (!primitive || !spacing || !order) return 0;
    if (point && !(mode & VKA_TESS_POINT)) {
        memmove(w + point, w + point + 3, (count - point - 3) * sizeof *w);
        *bytes -= 3 * sizeof *w;
    } else if (!point && (mode & VKA_TESS_POINT)) {
        w = realloc(w, *bytes + 3 * sizeof *w);
        if (!w) return 0;
        memmove(w + end_modes + 3, w + end_modes, (count - end_modes) * sizeof *w);
        w[end_modes] = 3u << 16 | 16;
        w[end_modes + 1] = entry;
        w[end_modes + 2] = 10;
        *words = w;
        *bytes += 3 * sizeof *w;
    }
    return 1;
}
struct vka_texmod { struct vka_texmod *next; vka_texmod_key k; vka_mh h; };
static struct vka_texmod *tex_find(struct vka_texmod *l, const vka_texmod_key *k) { for (; l; l = l->next) if (!memcmp(&l->k, k, sizeof *k)) break; return l; }
static vka_texmod_key tex_key(const vka_texmod_key *key) {   // (every byte set: the keys are compared whole)
    vka_texmod_key k; memset(&k, 0, sizeof k); k.variant = key->variant; k.vin_u = key->vin_u; k.vin_s = key->vin_s; k.fout_u = key->fout_u; k.fout_s = key->fout_s;
    k.frz = key->frz; k.tex_u = key->tex_u; k.tex_s = key->tex_s; k.tess_mode = key->tess_mode; k.bary_gs = key->bary_gs;
    return k;
}
int vka_shader_tex_range(const vka_shader *s) {
    int st = s->e->stage;
    return st == DMSH_VK_STAGE_TS ? DMSH_VK_STAGE_TCS : st == DMSH_VK_STAGE_MS || st == DMSH_VK_STAGE_CS ? DMSH_VK_STAGE_VS : st;
}
VkShaderModule vka_shader_tex_module(vka_shader *s, const vka_texmod_key *key) {
    vka_texmod_key k = tex_key(key);
    VkShaderModule mod = VK_NULL_HANDLE, drop = VK_NULL_HANDLE; char err[256] = "";
    pthread_mutex_lock(&g_mu);
    held(s, "retyped texture");
    struct vka_texmod *v = tex_find(s->tex, &k); int again = v != NULL, have = v && vka_mh_get(&v->h, &mod);
    pthread_mutex_unlock(&g_mu);
    if (have) return mod;
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, k.variant);
    size_t nb = 0; uint32_t *w = m ? lib_words_ex(s->lib, s->e, m, &nb, err, sizeof err, k.bary_gs) : NULL;
    if (!m) snprintf(err, sizeof err, "no module of variant %d", k.variant);
    if (w) prep_words(s->e, s->key, &w, &nb);
    size_t on = 0; uint32_t *o;
    if (w && (k.vin_u | k.vin_s)) { o = vka_spv_vin_retype(w, nb / 4, k.vin_u, k.vin_s, &on, err, sizeof err); free(w); w = o; nb = on * 4; }
    if (w && (k.fout_u | k.fout_s)) { o = vka_spv_fout_retype(w, nb / 4, k.fout_u, k.fout_s, &on, err, sizeof err); free(w); w = o; nb = on * 4; }
    if (w && k.frz >= 0) { o = vka_spv_spec_freeze(w, nb / 4, DMSH_VK_SPEC_GL_DEPTH, (uint32_t)k.frz, &on); if (o) { free(w); w = o; nb = on * 4; } }
    if (w && k.tess_mode && !tess_words(&w, &nb, k.tess_mode)) { free(w); w = NULL; snprintf(err, sizeof err, "no evaluation module with one domain, spacing and winding, or no memory"); }
    if (w && !(k.tex_u | k.tex_s)) { o = w; w = NULL; on = nb / 4; }   // the tessellation modes alone
    else o = w ? vka_spv_tex_variant(w, nb / 4, (uint32_t)vka_shader_tex_range(s) * DMSH_VK_STAGE_BINDINGS, k.tex_u, k.tex_s, vka_rs_q / 4.0f, &on, err, sizeof err) : NULL;
    if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
             VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) { snprintf(err, sizeof err, "vkCreateShaderModule %d", r); mod = VK_NULL_HANDLE; } }
    free(w); free(o);
    if (!again || !mod) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) {
        if (k.tess_mode && !(k.tex_u | k.tex_s)) {
            if (mod) VLOGQ(shader, "evaluation shader %016llx: given the game's tessellation modes %#x", (unsigned long long)s->key, k.tess_mode);
            else VRED("evaluation shader %016llx: tessellation modes %#x not set: %s", (unsigned long long)s->key, k.tess_mode, err);
        } else if (mod) VLOGQ(shader, "%s shader %016llx: textures at bindings %#llx (uint) / %#llx (int) of its range retyped for the integer texture views bound there (variant %d; their bits read as they are)",
                      stage_name(s->e->stage), (unsigned long long)s->key, (unsigned long long)k.tex_u, (unsigned long long)k.tex_s, k.variant);
        else VRED("%s shader %016llx: textures at bindings %#llx (uint) / %#llx (int) not retyped for their integer texture views: %s; read through float views of the same size, which convert them",
                  stage_name(s->e->stage), (unsigned long long)s->key, (unsigned long long)k.tex_u, (unsigned long long)k.tex_s, err); } }
    pthread_mutex_lock(&g_mu);
    if (!(v = tex_find(s->tex, &k)) && (v = calloc(1, sizeof *v))) { v->next = s->tex; v->k = k; s->tex = v; }
    if (v) mod = vka_mh_put(&v->h, mod, &drop);
    pthread_mutex_unlock(&g_mu);
    if (drop) vk.vkDestroyShaderModule(V.dev, drop, NULL);
    return mod;
}
int vka_shader_tex_ok(vka_shader *s, const vka_texmod_key *key) { vka_texmod_key k = tex_key(key); MOD_ASK(tex_find(s->tex, &k), vka_shader_tex_module(s, &k)) }

// ---------- Phase 3: Geometry-Shader emulation of PerVertexKHR + BaryCoordKHR ----------
int vka_shader_bary_gs_want(vka_shader *fs) {
    if (!fs || !fs->e || fs->e->stage != DMSH_VK_STAGE_FS || V.bary || !V.geom || fs->own_mod ||
        !VKA_ENV("DM_VK_GS_BARY", V.driver_id != VK_DRIVER_ID_QUALCOMM_PROPRIETARY)) return 0;   // (Qualcomm's compiler died with SIGILL in the first such pipeline: Resident Evil 4, driver 891.14)
    if (vka_pso_bary_skip(fs->key)) return 0;
    pthread_mutex_lock(&g_mu);
    uint8_t st = fs->bary_gs_state;
    pthread_mutex_unlock(&g_mu);
    if (st) return st == 1;
    const dmsh_vk_module *m = vka_shlib_module(fs->lib, fs->e, DMSH_VK_MOD_BASE);
    size_t nb = 0; char err[256] = "";
    uint32_t *w = m ? vka_shlib_spirv(fs->lib, m, &nb, err, sizeof err) : NULL;
    int max_kb = VKA_ENV("DM_VK_GS_BARY_MAX_KB", 640);
    if (w && max_kb > 0 && nb > (size_t)max_kb * 1024u) {
        free(w); w = NULL;
        snprintf(err, sizeof err, "SPIR-V %.0f KiB > DM_VK_GS_BARY_MAX_KB=%d", nb / 1024.0, max_kb);
    }
    vka_bary_gs_info info; memset(&info, 0, sizeof info);
    size_t on = 0; uint32_t *o = w ? vka_spv_bary_to_gs(w, nb / 4, bary_gs_max_locs(), &info, &on, err, sizeof err) : NULL;
    free(w); free(o);
    int ok = o != NULL && info.active;
    if (!ok && err[0]) {
        static _Atomic int nf;
        if (atomic_fetch_add(&nf, 1) < 16) VLOG("pixel shader %016llx: GS barycentric skipped (%s), using bary_flatten", (unsigned long long)fs->key, err);
    }
    pthread_mutex_lock(&g_mu);
    if (!fs->bary_gs_state) {
        if (ok) { fs->bary_gs = info; fs->bary_gs_state = 1; }
        else fs->bary_gs_state = 2;
    }
    st = fs->bary_gs_state;
    pthread_mutex_unlock(&g_mu);
    if (ok && st == 1) {
        static _Atomic uint64_t nready; uint64_t n = atomic_fetch_add(&nready, 1) + 1;
        if (n <= 4 || !(n & (n - 1)))
            VLOG("pixel shader %016llx: PerVertexKHR/BaryCoordKHR -> GS emulation ready (%.0f KiB, pv=%#x, in=%#x, bary=%u/%u; %llu shaders so far; DM_VK_GS_BARY)",
                 (unsigned long long)fs->key, nb / 1024.0, info.pv_mask, info.in_mask, info.bary_persp, info.bary_nopersp, (unsigned long long)n);
    }
    return st == 1;
}

VkShaderModule vka_shader_bary_fs_module(vka_shader *fs, int variant, uint32_t fout_u, uint32_t fout_s) {
    if (!fs || variant < 0 || variant > DMSH_VK_MOD_SHUFFLE_LDS) return VK_NULL_HANDLE;
    if (fout_u | fout_s) {
        VkShaderModule mod = VK_NULL_HANDLE; char err[256] = "";
        pthread_mutex_lock(&g_mu);
        held(fs, "bary gs fout");
        struct vka_vinmod *v = vin_find(fs->bary_fout, fout_u, fout_s); int have = v && vka_mh_get(&v->h, &mod);
        pthread_mutex_unlock(&g_mu);
        if (!have) {
            const dmsh_vk_module *m = vka_shlib_module(fs->lib, fs->e, DMSH_VK_MOD_BASE);
            size_t nb = 0; uint32_t *w = m ? lib_words_ex(fs->lib, fs->e, m, &nb, err, sizeof err, 1) : NULL;
            if (w) prep_words(fs->e, fs->key, &w, &nb);
            size_t on = 0; uint32_t *o = w ? vka_spv_fout_retype(w, nb / 4, fout_u, fout_s, &on, err, sizeof err) : NULL;
            if (o) { VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
                     VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod); if (r) mod = VK_NULL_HANDLE; }
            free(w); free(o);
            mod = vin_put(&fs->bary_fout, fout_u, fout_s, mod);
        }
        return mod;
    }
    pthread_mutex_lock(&g_mu); held(fs, "bary gs fs"); VkShaderModule have = fs->bary_mods[variant]; pthread_mutex_unlock(&g_mu);
    if (have) return have;
    const dmsh_vk_module *m = vka_shlib_module(fs->lib, fs->e, variant);
    if (!m) return VK_NULL_HANDLE;
    char err[256] = ""; size_t nb = 0;
    uint32_t *w = lib_words_ex(fs->lib, fs->e, m, &nb, err, sizeof err, 1);
    if (!w) return VK_NULL_HANDLE;
    prep_words(fs->e, fs->key, &w, &nb);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nb, .pCode = w};
    VkShaderModule mod = VK_NULL_HANDLE; VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod);
    free(w);
    if (r) { static _Atomic int ne; if (atomic_fetch_add(&ne, 1) < 8) VRED("pixel shader %016llx: GS barycentric FS module vkCreateShaderModule %d", (unsigned long long)fs->key, r); return VK_NULL_HANDLE; }
    pthread_mutex_lock(&g_mu);
    have = fs->bary_mods[variant];
    if (!have) fs->bary_mods[variant] = mod;
    pthread_mutex_unlock(&g_mu);
    if (have) { vk.vkDestroyShaderModule(V.dev, mod, NULL); return have; }
    return mod;
}

typedef struct vka_bary_gs_ent { struct vka_bary_gs_ent *next; vka_vs_out_sig vs; vka_bary_gs_info fs; VkShaderModule mod; } vka_bary_gs_ent;
static vka_bary_gs_ent *g_bary_gs_cache;
static pthread_mutex_t g_bary_gs_mu = PTHREAD_MUTEX_INITIALIZER;

VkShaderModule vka_shader_bary_gs_module(vka_shader *vs, vka_shader *fs) {
    if (!vs || !fs || !vka_shader_bary_gs_want(fs)) return VK_NULL_HANDLE;
    // Ensure VS output signature is cached once per vertex shader.
    pthread_mutex_lock(&g_mu);
    uint8_t vok = vs->vs_outs_ok;
    vka_vs_out_sig vsig = vs->vs_outs;
    vka_bary_gs_info finfo = fs->bary_gs;
    pthread_mutex_unlock(&g_mu);
    if (!vok) {
        const dmsh_vk_module *m = vka_shlib_module(vs->lib, vs->e, DMSH_VK_MOD_BASE);
        size_t nb = 0; char err[128] = "";
        uint32_t *w = m ? vka_shlib_spirv(vs->lib, m, &nb, err, sizeof err) : NULL;
        int ok = w && vka_spv_vs_outs(w, nb / 4, &vsig) == 0;
        free(w);
        pthread_mutex_lock(&g_mu);
        if (!vs->vs_outs_ok) { if (ok) { vs->vs_outs = vsig; vs->vs_outs_ok = 1; } else vs->vs_outs_ok = 2; }
        vok = vs->vs_outs_ok; vsig = vs->vs_outs;
        pthread_mutex_unlock(&g_mu);
    }
    if (vok != 1) return VK_NULL_HANDLE;

    // Look up cached synthetic GS by exact (vs_out_sig, fs_bary_gs_info) pair.
    pthread_mutex_lock(&g_bary_gs_mu);
    for (vka_bary_gs_ent *e = g_bary_gs_cache; e; e = e->next) {
        if (!memcmp(&e->vs, &vsig, sizeof vsig) && !memcmp(&e->fs, &finfo, sizeof finfo)) {
            VkShaderModule mod = e->mod; pthread_mutex_unlock(&g_bary_gs_mu); return mod;
        }
    }
    pthread_mutex_unlock(&g_bary_gs_mu);

    size_t gn = 0; char err[256] = "";
    uint32_t *gw = vka_spv_make_bary_gs(&vsig, &finfo, &gn, err, sizeof err);
    if (!gw) { static _Atomic int ne; if (atomic_fetch_add(&ne, 1) < 8) VRED("synthetic barycentric GS not generated: %s", err); return VK_NULL_HANDLE; }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = gn * 4, .pCode = gw};
    VkShaderModule mod = VK_NULL_HANDLE; VkResult r = vk.vkCreateShaderModule(V.dev, &ci, NULL, &mod);
    free(gw);
    if (r) { static _Atomic int ne; if (atomic_fetch_add(&ne, 1) < 8) VRED("synthetic barycentric GS vkCreateShaderModule %d", r); return VK_NULL_HANDLE; }

    pthread_mutex_lock(&g_bary_gs_mu);
    for (vka_bary_gs_ent *e = g_bary_gs_cache; e; e = e->next) {
        if (!memcmp(&e->vs, &vsig, sizeof vsig) && !memcmp(&e->fs, &finfo, sizeof finfo)) {
            VkShaderModule have = e->mod; pthread_mutex_unlock(&g_bary_gs_mu);
            vk.vkDestroyShaderModule(V.dev, mod, NULL); return have;
        }
    }
    vka_bary_gs_ent *ne = calloc(1, sizeof *ne);
    if (ne) { ne->vs = vsig; ne->fs = finfo; ne->mod = mod; ne->next = g_bary_gs_cache; g_bary_gs_cache = ne; }
    static uint64_t ngs; uint64_t cnt = ++ngs;
    pthread_mutex_unlock(&g_bary_gs_mu);
    if (cnt <= 4 || !(cnt & (cnt - 1)))
        VLOG("synthetic barycentric GS created (#%llu: vs_out=%#x, fs_in=%#x, pv=%#x, bary=%u/%u)",
             (unsigned long long)cnt, vsig.out_mask, finfo.in_mask, finfo.pv_mask, finfo.bary_persp, finfo.bary_nopersp);
    return mod;
}

// A build's hold on its shaders. The last unpin destroys every module of the shader, g_mu held: no build has a handle of it then, and one that begins pins first
static void slot_drop(vka_mh *h) { VkShaderModule m = vka_mh_take(h); if (m) vk.vkDestroyShaderModule(V.dev, m, NULL); }
static void mods_drop(vka_shader *s) {
    for (size_t i = 0; i < sizeof s->mods / sizeof *s->mods; i++) if (s->mods[i]) { vk.vkDestroyShaderModule(V.dev, s->mods[i], NULL); s->mods[i] = VK_NULL_HANDLE; }
    for (size_t i = 0; i < sizeof s->bary_mods / sizeof *s->bary_mods; i++) if (s->bary_mods[i]) { vk.vkDestroyShaderModule(V.dev, s->bary_mods[i], NULL); s->bary_mods[i] = VK_NULL_HANDLE; }
    if (s->gs_claim) { vk.vkDestroyShaderModule(V.dev, s->gs_claim, NULL); s->gs_claim = VK_NULL_HANDLE; }
    for (int i = 0; i < 2; i++) if (s->frz[i]) { vk.vkDestroyShaderModule(V.dev, s->frz[i], NULL); s->frz[i] = VK_NULL_HANDLE; }
    for (struct vka_vinmod *v = s->vin; v; v = v->next) slot_drop(&v->h);
    for (struct vka_vinmod *v = s->fout; v; v = v->next) slot_drop(&v->h);
    for (struct vka_vinmod *v = s->bary_fout; v; v = v->next) slot_drop(&v->h);
    for (struct vka_imgmod *v = s->img; v; v = v->next) slot_drop(&v->h);
    for (struct vka_texmod *v = s->tex; v; v = v->next) slot_drop(&v->h);
    for (struct vka_gslink *v = s->gslink; v; v = v->next) slot_drop(&v->h);
}
void vka_shader_pin(vka_shader *const *sh, int n) {
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < n; i++) if (sh[i]) vka_mh_pin(&sh[i]->pins);
    pthread_mutex_unlock(&g_mu);
}
// ponytail: a shader several queued builds share is made again for each; a short grace list of given-back shaders if a start's prewarm time shows it
void vka_shader_unpin(vka_shader *const *sh, int n) {
    int rel = rel_on();
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < n; i++) if (sh[i] && vka_mh_unpin(&sh[i]->pins) && rel && !sh[i]->own_mod) mods_drop(sh[i]);
    pthread_mutex_unlock(&g_mu);
}
// Which storage buffers a compute shader loads its image table handles from, for DM_VK_IMG_POOL_TEX (vka_tex.c vka_tex_img_pool_tex): read once, when the shader is made
static void img_src_scan(vka_shader *s, const vka_shlib *L, const dmsh_vk_entry *e, const dmsh_vk_module *m) {
    int pool = 0, tex = 0; uint32_t c1b = UINT32_MAX; for (uint32_t k = 0; k < e->bind_count; k++) { pool |= e->stage == DMSH_VK_STAGE_CS && s->b[k].kind == DMSH_VK_KIND_IMG_POOL; tex |= s->b[k].kind == DMSH_VK_KIND_TEX_POOL; if (s->b[k].kind == DMSH_VK_KIND_C1) c1b = s->b[k].binding; }
    if (!pool && !tex) return;
    size_t nb = 0; char err[96]; uint32_t *w = vka_shlib_spirv(L, m, &nb, err, sizeof err);
    if (!w) return;
    int left = 0, n;
    if (tex) { n = vka_spv_img_pool_src(w, nb / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_TEX_BINDING, 0, DMSH_VK_SET_DRAW, c1b != UINT32_MAX ? vka_shlib_c1(L, e) : NULL, e->c1_len, c1b, s->tex_at, 48, &left); s->n_tex_at = (uint8_t)(n > 0 ? n : 0); }
    if (!pool) { free(w); return; }
    left = 0; n = vka_spv_img_pool_src(w, nb / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_IMG_BINDING, 0, DMSH_VK_SET_DRAW, c1b != UINT32_MAX ? vka_shlib_c1(L, e) : NULL, e->c1_len, c1b, s->im_at, 16, &left); s->n_im_at = (uint8_t)(n > 0 ? n : 0);
    s->pool_rt = 1;
    for (uint32_t k = 0; k < e->bind_count; k++) switch (s->b[k].kind) { case DMSH_VK_KIND_TEX: case DMSH_VK_KIND_TBUF: case DMSH_VK_KIND_IMG: case DMSH_VK_KIND_TEX_UBO: case DMSH_VK_KIND_TEX_C2A: case DMSH_VK_KIND_IMG_UBO: s->pool_rt = 0; }
    left = 0; n = vka_spv_img_pool_src(w, nb / 4, DMSH_VK_SET_POOL, DMSH_VK_POOL_IMG_BINDING, 1, DMSH_VK_SET_DRAW, c1b != UINT32_MAX ? vka_shlib_c1(L, e) : NULL, e->c1_len, c1b, s->img_at, 16, &left); s->n_img_at = (uint8_t)(n > 0 ? n : 0);
    if (n <= 0 || left) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VLOGQ(pool, "shader %016llx: %d image handles come from no storage buffer word the scan can name (%d words named)", (unsigned long long)s->key, left, n); }
    free(w);
}
// PEANUTS begin (350, from the Switch 1 engine): resolution scale (DM_RES_SCALE, vka_tex.c vka_resscale.inc): what a shader made while it is on does with the translator's
// scale code: rs_fetch (it reads render_scale[1 + i]: vka_draw.c rs_fetch_fix brings its 2D textures to one scale), and the counts of the `res scale:` statistics line
static void rs_scan(vka_shader *s, const vka_shlib *L, const dmsh_vk_entry *e, const dmsh_vk_module *m) {
    size_t nb = 0; char err[96]; uint32_t *w = vka_shlib_spirv(L, m, &nb, err, sizeof err);
    if (!w) return;
    uint32_t bind = UINT32_MAX;
    for (uint32_t k = 0; k < e->bind_count; k++) if (s->b[k].kind == DMSH_VK_KIND_SUPPORT && s->b[k].set == DMSH_VK_SET_DRAW) bind = s->b[k].binding;
    unsigned fl = vkrs_spv_scan(w, nb / 4, bind, &s->rs_fb);
    free(w);
    s->rs_fetch = (fl & VKRS_SPV_TEX) != 0;
    atomic_fetch_add(&vka_rs_sh[0], 1);
    if (fl & VKRS_SPV_TEX) atomic_fetch_add(&vka_rs_sh[1], 1);
    if ((fl & VKRS_SPV_PIXEL) && !(fl & VKRS_SPV_TEX) && atomic_fetch_add(&vka_rs_sh[2], 1) < 16)
        VLOG("res scale: shader %016llx fetches from or sizes an image by pixel with no scale helper (a texture array, a pool read or a shape the translator does not scale): a scaled image it reads that way is read at the texture's coordinates",
             (unsigned long long)s->key);
}
// PEANUTS end
// A new shader of key from L (not in the table yet)
static vka_shader *make_new(const vka_shlib *L, uint64_t key, int private_parent) {
    const dmsh_vk_entry *e = vka_shlib_find(L, key);
    const dmsh_vk_bind *binds = e ? vka_shlib_binds(L, e) : NULL;
    int mixed = 0;
    for (unsigned i = 0; e && i < e->bind_count; i++)
        if (vka_mixed_candidate(&binds[i])) { mixed = 1; break; }
    size_t copy_bytes = e && (mixed || vka_texel_bindings(binds, e->bind_count, NULL)) ? e->bind_count * sizeof *binds : 0;
    size_t vin_bytes = e && e->stage == DMSH_VK_STAGE_VS ? sizeof *e : 0;
    vka_shader *s = calloc(1, sizeof *s + vin_bytes + copy_bytes); if (!s) return NULL;
    dmsh_vk_entry *vin = vin_bytes ? memcpy(s + 1, e, vin_bytes) : NULL;
    dmsh_vk_bind *legacy = copy_bytes ? memcpy((uint8_t *)(s + 1) + vin_bytes, binds, copy_bytes) : NULL;
    s->key = key; s->lib = L;
    const char *why = NULL; char err[256] = "";
    if (!e) why = "not in the shader library";
    else {
        // Draws and capture use the corrected entry. The library hash still identifies the on-disk bytes.
        s->e = vin ? vin : e; s->b = legacy ? legacy : binds; s->chash = private_parent ? 0 : vka_shlib_entry_hash(L, e);
        why = refusal(L, e);
        const dmsh_vk_module *m = why ? NULL : vka_shlib_module(L, e, DMSH_VK_MOD_BASE);
        if (!why && !m) why = "no base module";
        memset(s->fcomp, 0xf, sizeof s->fcomp);
        // No module yet for a task / mesh shader drawn through compute (converted at first draw, with the same binding records), nor, with modules given back after
        // their builds (rel_on), for any shader: its first pipeline build makes it (vka_shader_module), so a shader that is resolved and never built holds none
        int deferred = (private_parent && e->stage == DMSH_VK_STAGE_CS) || (V.memu && (e->stage == DMSH_VK_STAGE_TS || e->stage == DMSH_VK_STAGE_MS)) || rel_on();
        if (m) s->mods[DMSH_VK_MOD_BASE] = spv_module_(V.dev, L, e, m, key, &why, err, sizeof err,
            e->stage == DMSH_VK_STAGE_FS && VKA_ENV("DM_VK_FOUT_COMPS", 1) ? s->fcomp : NULL, mixed ? legacy : NULL, vin, deferred);
        if (legacy) vka_texel_bindings(legacy, e->bind_count, legacy);  // after mixed-handle recovery, which uses the sampler metadata
        if (m && !why) img_src_scan(s, L, s->e, m);
        if (m && !why && vka_rs_on()) rs_scan(s, L, s->e, m);   // PEANUTS (350): DM_RES_SCALE: its use of the translator's scale code (below)
        if (!why && e->stage == DMSH_VK_STAGE_GS && VKA_ENV("DM_VK_GS_CLAIM", 1)) {   // memory writes: made once per primitive (vka_spv_gs_claim)
            char e2[256] = ""; s->gs_fx = gs_words(s, NULL, NULL, e2, sizeof e2);
            if (s->gs_fx < 0) VRED("geometry shader %016llx: memory writes not put under a claim (%s): drawn as it is, its writes repeated by the device's runs of each primitive", (unsigned long long)key, e2);
            else if (s->gs_fx) VLOGQ(shader, "geometry shader %016llx: %d memory writes, made by one run per primitive (a claim word per primitive at set 0 binding %d)", (unsigned long long)key, s->gs_fx, VKA_GS_CLAIM_BINDING);
        }
        if (!why && !private_parent && e->c1_len) {   // the c1 bytes: a uniform buffer of their own, made once
            if (vka_static(e->c1_len, V.ub_align, &s->c1)) { memcpy(s->c1.ptr, vka_shlib_c1(L, e), e->c1_len); s->c1_len = e->c1_len; }
            else why = "no static memory for its c1 bytes";
        }
    }
    if (why) {
        s->bad = 1;
        static _Atomic int n; if (!g_trial && atomic_fetch_add(&n, 1) < 64) VRED("shader %016llx (%s): %s; its draws are skipped", (unsigned long long)key, e ? stage_name(e->stage) : "?", why);
    }
    return s;
}
vka_shader *vka_shader_loaded(uint64_t key) {
    pthread_mutex_lock(&g_mu);
    shent *h = sh_find(key, &g_lib, 0);
    vka_shader *s = h ? h->sh : NULL;
    pthread_mutex_unlock(&g_mu);
    return s;
}
// The import list names the prepared library itself. Resolve binding corrections
// without a game module, constant buffer or an entry in the game's shader table.
vka_shader *vka_hold_shader(uint64_t key) {
    vka_shader *s = make_new(&g_lib, key, 1);
    if (s && s->bad) { free(s); return NULL; }
    return s;
}
// s into the table under (key, tag, ch), unless another thread put one there meanwhile: then s is undone and that one returned. own: s's own library (a layer shader's), freed with s
void vka_shader_trial(int on) { g_trial = on; g_trial_bad = 0; }
int vka_shader_trial_bad(void) { return g_trial_bad; }
static vka_shader *sh_settle(uint64_t key, const vka_shlib *tag, uint64_t ch, vka_shader *s, vka_shlib *own) {
    pthread_mutex_lock(&g_mu);
    shent *h = sh_find(key, tag, ch);
    if (h || (g_trial && s->bad)) {
        if (s->mods[0]) vk.vkDestroyShaderModule(V.dev, s->mods[0], NULL);
        free(s); s = h ? h->sh : NULL; if (own) { vka_shlib_close(own); free(own); }
        if (!s) { g_trial_bad = 1; pthread_mutex_unlock(&g_mu); return NULL; }
        if (!g_trial) s->pred_only = 0;
    }
    else { s->pred_only = g_trial != 0; sh_put(key, tag, ch, s); }
    pthread_mutex_unlock(&g_mu);
    return s->bad ? NULL : s;
}
vka_shader *vka_shader_make(const vka_shlib *L, uint64_t key) {
    pthread_mutex_lock(&g_mu);
    shent *h = sh_find(key, L, 0);
    if (h) { vka_shader *s = h->sh; if (!g_trial) s->pred_only = 0; pthread_mutex_unlock(&g_mu); return s->bad ? NULL : s; }
    pthread_mutex_unlock(&g_mu);
    vka_shader *s = make_new(L, key, 0);
    return s ? sh_settle(key, L, 0, s, NULL) : NULL;
}
// A shader of the run-time layer LY (held by the caller: vka_ly_get): found by key and entry hash, else made from a copy of its entry, so it never points into LY.
// NULL = LY lacks key, the copy failed (logged), or the shader is refused
static vka_shader *layer_make(const vka_shlib *LY, uint64_t key) {
    const dmsh_vk_entry *e = vka_shlib_find(LY, key);
    if (!e) return NULL;
    uint64_t ch = vka_shlib_entry_hash(LY, e);
    pthread_mutex_lock(&g_mu);
    shent *h = sh_find(key, &g_ly_tag, ch);
    if (h) { vka_shader *s = h->sh; if (!g_trial) s->pred_only = 0; pthread_mutex_unlock(&g_mu); return s->bad ? NULL : s; }
    pthread_mutex_unlock(&g_mu);
    char err[256]; vka_shlib *own = calloc(1, sizeof *own);
    if (!own || !vka_shlib_extract(own, LY, e, err, sizeof err)) {
        static _Atomic int n; if (!g_trial && atomic_fetch_add(&n, 1) < 8) VRED("shader %016llx of the shader layer not copied (%s): its draws are skipped", (unsigned long long)key, own ? err : "out of memory");
        free(own); return NULL;
    }
    vka_shader *s = make_new(own, key, 0);
    if (!s) { vka_shlib_close(own); free(own); return NULL; }
    return sh_settle(key, &g_ly_tag, ch, s, own);
}

// A shader of the game's library by key, the library loaded if it is not yet (the prewarm threads, vka_pso.c); NULL = no library, not in it, or refused
int vka_shader_variant_key(uint64_t key) {
    int ok = lib_ready();
    return ok && !vka_shlib_find(&g_lib, key) && vka_shlib_find(&g_lib, key ^ VKA_INST_KEY_XOR);
}
#include "vka_pwshader.inc"
// s was made from the run-time layer: its lib is the entry's own copy (layer_make), never the game's library; a variant copies its base whole (vka_shader_remap), lib included
int vka_shader_from_layer(const vka_shader *s) { return s && s->lib && s->lib != &g_lib; }

// A decoded source program names its stages, but contains no attachment or vertex state.
int vka_prepare_source_pair(uint64_t vertex, uint64_t fragment) {
    if (!lib_ready() || g_lib_empty) return 0;
    const dmsh_vk_entry *vs = vka_shlib_find(&g_lib, vertex), *fs = vka_shlib_find(&g_lib, fragment);
    if (!vs || !fs || vs->stage != DMSH_VK_STAGE_VS || fs->stage != DMSH_VK_STAGE_FS) return 0;
    vka_shader *sh[VKA_NSTAGE] = {0};
    sh[0] = vka_shader_make(&g_lib, vertex);
    sh[1] = vka_shader_make(&g_lib, fragment);
    vka_layout layout;
    return sh[0] && sh[1] && vka_layout_of(sh, 0, &layout);
}

// The pipeline cache's stamp (vka_pso.c, vka_pckeep.h): key's entry in the game's library as a hash of its bytes (vka_shlib_entry_hash); with no library (the empty one),
// its entry in the run-time layer mapped now (lib_load maps an earlier run's before the cache opens). 0 = not there, or no library. With a real library the layer's
// shaders are not counted, as before (its layer is mapped only at the first poll, after the cache opened)
uint64_t vka_shader_content(uint64_t key) {
    int ok = lib_ready();
    const dmsh_vk_entry *e = ok ? vka_shlib_find(&g_lib, key) : NULL;
    if (e || !ok || !g_lib_empty) return e ? vka_shlib_entry_hash(&g_lib, e) : 0;
    vka_lyh *LH = vka_ly_get(&g_ly); const vka_shlib *LY = LH ? LH->obj : NULL;
    e = LY ? vka_shlib_find(LY, key) : NULL;
    uint64_t h = e ? vka_shlib_entry_hash(LY, e) : 0;
    vka_ly_put(&g_ly, LH);
    return h;
}
// The shaders of the game's library this run made (refused ones, instanced variants and those only a prediction with no pipeline in the cache made left out), and with no library the run-time layer's (vka_shader_content), with
// their entry hashes: malloc'd, *n of them (NULL, 0 = none). A key the layer rebuilt during the run may be listed twice, once per entry made
vka_pck_ent *vka_shader_made(size_t *n) {
    *n = 0;
    pthread_mutex_lock(&g_mu);
    vka_pck_ent *out = g_lib_state > 0 && g_shn ? malloc(g_shn * sizeof *out) : NULL;
    for (size_t i = 0; out && i < g_shcap; i++) {
        const shent *h = &g_sh[i];
        if (h->sh && (h->lib == &g_lib || (g_lib_empty && h->lib == &g_ly_tag)) && !h->sh->bad && !h->sh->pred_only && h->sh->e && h->sh->e->key == h->key && h->sh->chash) out[(*n)++] = (vka_pck_ent){h->key, h->sh->chash};
    }
    pthread_mutex_unlock(&g_mu);
    return out;
}

// Every shader of a library through the device's compiler: each module made, each stage's set-0 layout made, each compute shader's pipeline built (graphics pipelines need
// a pair and state, so vertex and pixel shaders stop at the module and layout). DM_VK_SHLIB_CHECK=1 runs it when the game's library loads; the selftest runs it on DM_VK_SHLIB.
// Returns the number of failures; one log line per failure kind and a summary
int vka_shlib_check_all(const vka_shlib *L) {
    unsigned n = L->h->entry_count, made = 0, refused = 0, nolayout = 0, cs = 0, csfail = 0; uint64_t t0 = now_ns();
    for (unsigned i = 0; i < n; i++) {
        const dmsh_vk_entry *e = &L->ent[i];
        vka_shader *s = vka_shader_make(L, e->key);
        if (!s) { refused++; continue; }
        made++;
        vka_shader *one[1] = {s}; vka_shader_pin(one, 1);
        if (rel_on() && !(V.memu && (e->stage == DMSH_VK_STAGE_TS || e->stage == DMSH_VK_STAGE_MS)) && !vka_shader_module(s, DMSH_VK_MOD_BASE)) nolayout++;
        for (int v = 1; v <= DMSH_VK_MOD_SHUFFLE_LDS; v++)   // the variants through the compiler too (counted as failures); not the shuffle module of a one-lane shader (cs_variant)
            if (vka_shlib_module(L, e, v) && !(v == DMSH_VK_MOD_SHUFFLE_LDS && e->stage == DMSH_VK_STAGE_CS && one_lane_pick_base(s)) && !vka_shader_module(s, v)) nolayout++;
        vka_shader *sh[VKA_NSTAGE] = {0}; int st = vka_nvn_stage(e->stage); if (st < 0) { nolayout++; vka_shader_unpin(one, 1); continue; } sh[st] = s;
        vka_layout lay;
        if (!vka_layout_of(sh, st == 5, &lay)) { nolayout++; vka_shader_unpin(one, 1); continue; }
        if (st == 5) { uint64_t t = now_ns(); cs++; if (!vka_cs_pipeline(s, &lay)) csfail++;
                       if (cs <= 3 || cs % 25 == 0) VLOG("shader library check: compute pipeline %u (%016llx) %.0f ms; %u / %u shaders", cs, (unsigned long long)e->key, (now_ns() - t) / 1e6, i + 1, n); }
        vka_shader_unpin(one, 1);
        if ((i + 1) % 2000 == 0) VLOG("shader library check: %u / %u shaders, %.1f s", i + 1, n, (now_ns() - t0) / 1e9);
    }
    VLOG("shader library check: %u shaders, %u modules made, %u refused, %u without a layout, %u compute pipelines (%u failed), %.1f s",
         n, made, refused, nolayout, cs, csfail, (now_ns() - t0) / 1e9);
    vka_pso_save(1);
    return (int)(nolayout + csfail);
}

// Import uses a separate process with its per-build cache lease held. No surface, draws,
// guest memory or title-specific recipe is needed for an unspecialized compute pipeline.
// Graphics and binding-mask specializations remain exact-state work learned during play.
// Keep shader and layout creation on the import thread. Only independent driver
// calls overlap. A bounded group drains before another pressure check or cache save.
typedef struct {
    vka_shader *cs;
    vka_layout layout;
    int result;
} import_job;

static void *import_compile(void *arg) {
    import_job *job = arg;
    vka_fp_host("vk-import");
    if (job->cs) job->result = vka_prepare_compute_pipeline(job->cs, &job->layout);
    return NULL;
}

static void import_run(import_job *jobs, int count) {
    pthread_t threads[VKPG_CAP_MAX];
    uint64_t keys[VKPG_CAP_MAX];
    int n = 0, started = 0;
    for (int i = 0; i < count; i++)
        if (jobs[i].cs) keys[n++] = jobs[i].cs->key;
    vka_pso_prep_begin(keys, n);
    while (started < count && !vka_compiler_thread(&threads[started], import_compile, &jobs[started]))
        started++;
    for (int i = started; i < count; i++) import_compile(&jobs[i]);
    for (int i = 0; i < started; i++) pthread_join(threads[i], NULL);
    vka_pso_prep_end(keys, n);
}

// Publish the cursor only after the corresponding driver cache is durable. The play
// lease may end this process between any two shaders, including during a checkpoint.
static int compute_cursor_save(const char *path, uint64_t id, unsigned done, unsigned total, unsigned skipped) {
    char record[120];
    int n = snprintf(record, sizeof record, "1 %016llx %u %u %u\n", (unsigned long long)id, done, total, skipped);
    return vka_cache_replace(path, record, (size_t)n) != 0;
}

// Both the offline importer and the hold count compute entries in library order.
static unsigned compute_cursor_read(const char *path, uint64_t identity, unsigned total, unsigned *skipped) {
    *skipped = 0;
    FILE *mark = path ? fopen(path, "r") : NULL;
    if (!mark) return 0;
    unsigned long long id; unsigned done, count, unused;
    int valid = fscanf(mark, "1 %llx %u %u %u", &id, &done, &count, &unused) == 4 &&
                id == identity && count == total && done <= total && unused <= done;
    fclose(mark);
    if (!valid) return 0;
    *skipped = unused;
    return done;
}

__attribute__((visibility("default"))) int nxhost_vk_prepare_compute(int (*limit)(void *), void *arg) {
    vka_fp_host("vk-import");
    if (!vka_init() || !lib_ready() || g_lib_empty) return -1;
    unsigned total = 0, made = 0, failed = 0, skipped = 0; int partial = 0;
    for (unsigned i = 0; i < g_lib.h->entry_count; i++) total += g_lib.ent[i].stage == DMSH_VK_STAGE_CS;
    const char *progress = getenv("DM_VK_IMPORT_PROGRESS");
    int accepted;
    uint64_t identity = vka_compute_cache_id(&accepted);
    unsigned resume = compute_cursor_read(accepted ? progress : NULL, identity, total, &skipped), ordinal = 0;
    made = resume - skipped;
    if (progress && !compute_cursor_save(progress, identity, resume, total, skipped)) return -3;
    VLOGQ(pso, "import GPU preparation: starting at %u/%u verified compute pipelines", resume, total);
    unsigned i = 0;
    int last = 0;
    while (made + failed + skipped < total) {
        int slots = vka_pso_prep_slots(limit(arg));
        if (!slots) { partial = 1; break; }
        if (slots != last) {
            VLOGQ(pso, "import GPU preparation: up to %d workers at %u/%u", slots, ordinal, total);
            last = slots;
        }
        import_job jobs[VKPG_CAP_MAX];
        int count = 0;
        while (count < slots && i < g_lib.h->entry_count) {
            const dmsh_vk_entry *e = &g_lib.ent[i];
            if (e->stage != DMSH_VK_STAGE_CS) { i++; continue; }
            if (ordinal < resume) { i++; ordinal++; continue; }
            // Even on a cold cache, keep the large matrix kernels alone. On a
            // later run the driver also knows which other compiles took seconds.
            int alone = vka_pso_prep_heavy(e->key) || (e->flags & DMSH_VK_F_HMMA);
            if (alone && count) break;
            i++; ordinal++;
            import_job *job = &jobs[count++];
            vka_shader *sh[VKA_NSTAGE] = {0};
            sh[5] = vka_shader_make(&g_lib, e->key);
            job->cs = sh[5] && vka_layout_of(sh, 1, &job->layout) ? sh[5] : NULL;
            job->result = job->cs ? 0 : -1;
            if (job->cs && vka_pso_prep_skip(e->key)) job->cs = NULL;
            if (alone || ordinal % 100 == 0) break;
        }
        import_run(jobs, count);
        for (int j = 0; j < count; j++) {
            if (jobs[j].result > 0) made++;
            else if (jobs[j].result < 0) failed++;
            else skipped++;
        }
        if (ordinal / 25 != (ordinal - count) / 25)
            VLOGQ(pso, "import GPU preparation: %u/%u compute pipelines, %u failed", ordinal, total, failed);
        if (progress && !failed && ordinal % 100 == 0 &&
                (!vka_pso_checkpoint() || !compute_cursor_save(progress, identity, ordinal, total, skipped))) return -3;
    }
    int saved = !made || vka_pso_checkpoint();
    if (progress && saved && !failed)
        saved = compute_cursor_save(progress, identity, made + skipped, total, skipped);
    VLOGQ(pso, "import GPU preparation: %u/%u compute pipelines made, %u failed, %u unused by this renderer, resource limit %d, cache saved %d; graphics pipelines need recorded draw state",
         made, total, failed, skipped, partial, saved);
    vka_compute_report_log();
    return failed ? -2 : !saved ? -3 : partial ? 1 : 0;
}
// For the boot hold's compute pass: return only the suffix the accepted cache has yet to cover.
unsigned vka_compute_pass_list(uint64_t **keys, unsigned *resume, unsigned *skipped) {
    const char *progress = getenv("DM_VK_IMPORT_PROGRESS");
    if (!progress || !*progress || !lib_ready() || g_lib_empty) return 0;
    unsigned total = 0, n = 0;
    for (unsigned i = 0; i < g_lib.h->entry_count; i++) total += g_lib.ent[i].stage == DMSH_VK_STAGE_CS;
    int accepted; uint64_t identity = vka_compute_cache_id(&accepted);
    *resume = compute_cursor_read(accepted ? progress : NULL, identity, total, skipped);
    if (*resume == total || !(*keys = malloc((total - *resume) * sizeof **keys))) return 0;
    unsigned ordinal = 0;
    for (unsigned i = 0; i < g_lib.h->entry_count; i++)
        if (g_lib.ent[i].stage == DMSH_VK_STAGE_CS && ++ordinal > *resume) (*keys)[n++] = g_lib.ent[i].key;
    return n;
}
int vka_compute_pass_done(unsigned done, unsigned total, unsigned skipped) {
    const char *progress = getenv("DM_VK_IMPORT_PROGRESS"); int accepted;
    if (!progress) return 0;
    uint64_t identity = vka_compute_cache_id(&accepted);
    return accepted && compute_cursor_save(progress, identity, done, total, skipped);
}

// ---------- Programs ----------
// By serial (a new serial at every nvnProgramSetShaders; mtl_prog_release drops it): the program's stage keys resolved to shaders, each at the NVN stage its entry names
typedef struct { uint64_t serial; vka_progsh ps; } prent;
static prent *g_pr; static size_t g_prcap, g_prn;
static prent *pr_find(uint64_t s) {
    if (!g_prcap) return NULL;
    for (size_t i = hslot(s, g_prcap);; i = (i + 1) & (g_prcap - 1)) { if (!g_pr[i].serial) return NULL; if (g_pr[i].serial == s) return &g_pr[i]; }
}
static void pr_put(uint64_t s, const vka_progsh *ps) {
    prent *e = pr_find(s); if (e) { e->ps = *ps; return; }
    if (2 * (g_prn + 1) > g_prcap) {
        size_t nc = g_prcap ? 2 * g_prcap : 1024; prent *n = calloc(nc, sizeof *n);
        for (size_t i = 0; i < g_prcap; i++) if (g_pr[i].serial && g_pr[i].serial != ~0ull) { size_t j = hslot(g_pr[i].serial, nc); while (n[j].serial) j = (j + 1) & (nc - 1); n[j] = g_pr[i]; }
        free(g_pr); g_pr = n; g_prcap = nc; size_t live = 0; for (size_t i = 0; i < nc; i++) live += n[i].serial != 0; g_prn = live;
    }
    size_t j = hslot(s, g_prcap); while (g_pr[j].serial && g_pr[j].serial != ~0ull) j = (j + 1) & (g_prcap - 1);
    if (!g_pr[j].serial) g_prn++;
    g_pr[j] = (prent){s, *ps};
}
void vka_prog_put(uint64_t serial, const vka_progsh *ps) { pthread_mutex_lock(&g_mu); pr_put(serial, ps); pthread_mutex_unlock(&g_mu); }
void mtl_prog_release(prog_t *p) {
    if (!p || !p->serial) return;
    pthread_mutex_lock(&g_mu); prent *e = pr_find(p->serial); if (e) { e->serial = ~0ull; memset(&e->ps, 0, sizeof e->ps); } pthread_mutex_unlock(&g_mu);   // a tombstone
}
// Modules are made at the program's first draw (vka_prog_shaders). With DM_VK_PSO_LIBS_AHEAD the program's stage keys are queued for its two shader libraries
// (vka_pso.c la_main): the game's thread, inside nvnProgramSetShaders, so nothing is resolved here. A stage an NVN2 control section names compute, task or mesh (+0x56,
// as miss_stage reads it) is not queued: those pipelines have no such libraries here
// With DM_VK_PREDICT the program's stage keys, once all are known, go to the boot predictor's table first (vka_predict_declare: a few atomics, nothing resolved). The keys
// come from one look at the program's table (nvn_prog_keys_ready: g_pk_mu, which nvnProgramSetShaders took just before to publish it, held for a map lookup)
static void prog_declare(const prog_t *p) {
    uint8_t md[6][8]; uint64_t key[5] = {0};
    unsigned n = p->nstage, ok = n && n <= 5 ? nvn_prog_keys_ready(p, md) : 0;
    if (!n || (ok & ((1u << n) - 1)) != (1u << n) - 1) return;
    for (unsigned i = 0; i < n; i++) key[i] = vka_shlib_key(md[i]);
    vka_predict_declare(key);
}
void mtl_prog_prefetch(const prog_t *p) {
    if (p && p->serial && vka_predict_on()) prog_declare(p);
    if (!p || !p->serial || !vka_pso_libs_ahead_on()) return;
    uint64_t key[6]; int n = 0;
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        uint32_t size; const uint8_t *c = nvn_prog_ctl(p, i, &size); uint8_t md[8];
        if (nvn_ctl_is_nvn2(c, size) && c[0x56] >= 5 && c[0x56] <= 7) { vka_pso_libs_ahead(p->serial, NULL, 0); return; }
        if (!nvn_prog_key_ready(p, i, md)) { vka_pso_libs_ahead(p->serial, NULL, -1); return; }   // (its code not in a pool yet: the key comes at the first draw)
        key[n++] = vka_shlib_key(md);
    }
    if (n) vka_pso_libs_ahead(p->serial, key, n);
}

static int mem_read(uint64_t addr, void *out, size_t n) {
    if (vka_addr(addr, n, NULL, NULL, NULL)) { memcpy(out, (const void *)(uintptr_t)addr, n); return 1; }
    return !plat_mem_read(addr, out, n);
}
// Whether the program's stage with this shader key is a passthrough geometry shader: SPH word 0 type 4 (geometry) with bit 24 set, read as miss_stage reads it (an NVN2
// capture's code as is; Maxwell code after its 0x30-byte prefix and 0x12345678 magic). 1 yes, 0 no, -1 the stage or its header cannot be read (vka_tf_prepare)
int vka_shader_gs_passthrough(const prog_t *p, uint64_t key) {
    for (unsigned i = 0; p && i < p->nstage && i < 6; i++) {
        uint8_t k[8]; uint32_t size, ncode = 0, sw = 0;
        if (!prog_key(p, i, k) || vka_shlib_key(k) != key) continue;
        const uint8_t *c = nvn_prog_ctl(p, i, &size); uint64_t addr = p->sd[i].data;
        if (!c || !addr) return -1;
        if (!nvn_ctl_is_nvn2(c, size)) {
            if (size < 0x708 || addr > UINT64_MAX - 0x30) return -1;
            memcpy(&ncode, c + 0x704, sizeof ncode);
            if (ncode < 0x34 || !mem_read(addr, &sw, sizeof sw) || sw != 0x12345678u) return -1;
            addr += 0x30;
        }
        if (!mem_read(addr, &sw, sizeof sw)) return -1;
        return (sw >> 10 & 0xf) == 4 ? (int)(sw >> 24 & 1) : -1;
    }
    return -1;
}

// A shader the library lacks, noted once per key: one `[shaders-missing] <key><TAB><stage>` log line (the game's log carries it, so a log attached to an issue carries the list)
// and a row of $DM_TEMP/missing_shaders.tsv (rows key<TAB>stage, as shader_seen.tsv; kept across runs, each key once). The stage is read from the shader as shader_split.py
// does (nvn2_stage, sph_stage; "?" when the code cannot be read): NVN2 control +0x56 says compute / task / mesh, else the code's SPH type; Maxwell graphics has a 0x30-byte prefix, compute may be headerless.
// Nothing leaves the phone: the file is the player's to attach (android/SHADERS.md "Shaders the library lacks")
static const char *miss_stage(const prog_t *p, unsigned i) {
    uint32_t size, sw;
    const uint8_t *c = nvn_prog_ctl(p, i, &size);
    if (!c) return "?";
    if (nvn_ctl_is_nvn2(c, size)) {
        static const char *by[8] = {NULL, NULL, NULL, NULL, NULL, "compute", "task", "mesh"};
        uint8_t b = c[0x56];
        if (b < 8 && by[b]) return by[b];
    }
    uint64_t addr = p->sd[i].data;
    uint32_t ncode = 0;
    if (!nvn_ctl_is_nvn2(c, size)) {
        memcpy(&ncode, c + 0x704, sizeof ncode);
        if (ncode < sizeof sw) return "?";
    }
    if (!addr || !mem_read(addr, &sw, sizeof sw)) return "?";
    if (!nvn_ctl_is_nvn2(c, size)) {
        if (sw == 0x12345679u) return "compute";
        if (sw != 0x12345678u) {
            uint32_t group[3]; memcpy(group, c + 0x748, sizeof group);
            return group[0] && group[1] && group[2] ? "compute" : "?";
        }
        if (ncode < 0x34 || !mem_read(addr + 0x30, &sw, sizeof sw)) return "?";
    }
    unsigned ty = sw >> 10 & 0xf;
    if (ty == 0 && (sw & 0x1f) == 1) return "vertex";
    static const char *g[6] = {NULL, "vertex", "hull", "domain", "geometry", "pixel"};
    return ty < 6 && g[ty] ? g[ty] : "?";
}
#define MISS_CAP 16384   // keys noted per run (open addressing, power of two, twice the keys)
static uint64_t g_miss[2 * MISS_CAP]; static unsigned g_miss_n; static int g_miss_init; static char g_miss_path[1024];
static unsigned miss_slot(uint64_t k) { return (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 40) & (2 * MISS_CAP - 1); }
static int miss_add(uint64_t k) {   // 1 = new
    unsigned i = miss_slot(k); while (g_miss[i]) { if (g_miss[i] == k) return 0; i = (i + 1) & (2 * MISS_CAP - 1); }
    if (g_miss_n >= MISS_CAP) return 0;
    g_miss[i] = k; g_miss_n++; return 1;
}
static int miss_note(const prog_t *p, unsigned i, uint64_t key) {   // 1 = a key not noted before
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (!key) return 0;   // (0 is the empty slot)
    int isnew;
    pthread_mutex_lock(&mu);
    if (!g_miss_init) {   // the file's rows from earlier runs count as noted (no second row), and are not logged again
        g_miss_init = 1; const char *t = getenv("DM_TEMP");
        if (t && *t) { snprintf(g_miss_path, sizeof g_miss_path, "%s/missing_shaders.tsv", t);
            FILE *f = fopen(g_miss_path, "r"); char ln[128];
            while (f && fgets(ln, sizeof ln, f)) { if (ln[0] == '#' || strlen(ln) < 16) continue; char *e; uint64_t k = strtoull(ln, &e, 16); if (e == ln + 16 && k) miss_add(k); }
            if (f) fclose(f); }
    }
    if ((isnew = miss_add(key))) {
        const char *st = miss_stage(p, i);
        LOG("[shaders-missing] %016llx\t%s", (unsigned long long)key, st);
        if (g_miss_path[0]) {
            int fresh = access(g_miss_path, F_OK); FILE *f = fopen(g_miss_path, "a");
            if (f) { if (fresh) fputs("# Shaders this game asked for that its shader library lacks (rows key<TAB>stage, as shader_seen.tsv). Attach this file to an issue: it is only ever sent by you.\n", f);
                     fprintf(f, "%016llx\t%s\n", (unsigned long long)key, st); fclose(f); }
        }
    }
    pthread_mutex_unlock(&mu);
    return isnew;
}

// ---- The run-time layer (android/SHADERS.md "Shaders the library lacks"): a second, small library of the shaders the game asked for and the prepared one lacks, made while
// the game runs by the app's packer (dm/gfx/tools/shader_layer.py) in $DM_TEMP/shader_layer/. Requests: for a program with a shader the library lacks, each stage's control section
// (nvn_prog_ctl) and code as req/<key>.ctl and .code (.ctl last: it says the pair is whole), and the program's (vertex, pixel) pairs as req/pairs.tsv. The layer is
// lib/v-<DMSH_VK_CHAIN>/dmsh_vk.lib, polled once a second (vka_layer_poll, from the present path). A new layer is a new mapping; the one it replaces is unmapped as soon as
// no lookup holds it (g_ly, vka_layerreq.h), which frees the disk space of the file the packer replaced: a shader made from a layer keeps a copy of its entry (layer_make,
// vka_shlib_extract) and is found again by key and entry hash, so a rebuilt layer whose entry is unchanged gives the same shader, modules and pipelines. DM_VK_LAYER=0:
// neither requests nor layer; the draws of a missing shader stay skipped. The prepared library is never changed, and an entry it has wins over the layer's.
// DM_VK_LAYER_DROP=<n> (a test): the prepared library is taken to lack the keys whose value mod 1000 is below n, so the layer's whole path runs on a game that lacks nothing
static const dmsh_vk_entry *main_find(uint64_t key) {
    static int drop = -1; if (drop < 0) { const char *e = getenv("DM_VK_LAYER_DROP"); drop = e ? atoi(e) : 0; }
    const dmsh_vk_entry *en = vka_shlib_find(&g_lib, key);
    return en && drop > 0 && (int)(key % 1000) < drop ? NULL : en;
}
// DM_VK_LAYER_DIR=<folder> (restart): the layer's folder instead of $DM_TEMP/shader_layer (the launcher may keep it in the pack, past the game's temp files being cleared)
static const char *layer_root(void) {
    static char root[1024]; static int init;
    if (!init) { init = 1; vka_layer_root_of(root, sizeof root, getenv("DM_VK_LAYER_DIR"), getenv("DM_TEMP"), VKA_ENV("DM_VK_LAYER", 1) != 0); }
    return root[0] ? root : NULL;
}
unsigned vka_layer_gen(void) { return atomic_load(&g_layer_gen); }
int vka_layer_on(void) { return layer_root() != NULL; }   // the run-time layer can supply missing shaders (the skipped-work notice counts them only when it cannot: vka_draw.c SKIP_COUNT)
// The requests (vka_layerreq.h): each key once a run (g_req) and each (vertex, pixel) pair once (g_pairs), the stages' control sections and code copied here and written
// by the writer thread, so the program's first draw (the submit thread) does no file work. A key or pair is marked when its request is queued and unmarked when the writer
// could not write it (req_unwritten: the disk full, the folder removed by Storage while the game runs); a request the queue refuses (full: 256 requests or 64 MB waiting)
// leaves its keys and pairs unmarked. Either way the programs that lack a shader are resolved again (req_retry: at the next poll once the queue has room after a refusal;
// after a write failure 1 s later, the wait doubling up to 64 s while writes keep failing), so they ask again. g_req holds VKA_KEYSET_CAP keys: past that a key is not
// marked, and a stage whose request file is there already is not copied again (one stat)
static vka_keyset g_req, g_pairs; static pthread_mutex_t g_req_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_req_refused, g_req_failed; static time_t g_req_retry_at; static int g_req_wait = 1; static unsigned long long g_req_written;
static void req_unwritten(void *ctx, int pair, uint64_t a, uint64_t b, int err) {
    (void)ctx;
    pthread_mutex_lock(&g_req_mu); vka_keyset_del(pair ? &g_pairs : &g_req, pair ? vka_lreq_pair_id(a, b) : a); pthread_mutex_unlock(&g_req_mu);
    atomic_store(&g_req_failed, 1);
    static _Atomic unsigned n; unsigned k = atomic_fetch_add(&n, 1);
    if (k < 16) {
        if (pair) VRED("shader layer request pair %016llx %016llx not written: %s (asked again later)", (unsigned long long)a, (unsigned long long)b, strerror(err));
        else VRED("shader layer request %016llx not written: %s (asked again later)", (unsigned long long)a, strerror(err));
    } else if (k == 16) VRED("shader layer requests: more not written, not logged");
}
static vka_lrq g_lrq = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER, .max_n = 256, .max_bytes = 64u << 20, .unwritten = req_unwritten};
// A program that lacks a shader or takes one from the layer (LY: held by the caller, or NULL): each of its stages the layer lacks (not asked for this run yet), and its pairs
static void layer_request(const prog_t *p, const vka_shlib *LY) {
    const char *root = layer_root(); if (!root) return;
    vka_lreq *r = calloc(1, sizeof *r); if (!r) return;
    uint64_t kk[6] = {0}; const char *st[6] = {0};
    pthread_mutex_lock(&g_req_mu);
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        uint32_t size, nctl, ncode; uint8_t md[8];
        const uint8_t *ctl = nvn_prog_ctl(p, i, &size);
        if (!ctl || !prog_key(p, i, md)) continue;
        kk[i] = vka_shlib_key(md); st[i] = miss_stage(p, i);
        if ((LY && vka_shlib_find(LY, kk[i])) || vka_keyset_has(&g_req, kk[i])) continue;
        if (g_req.n >= VKA_KEYSET_CAP) {   // (not marked any more: the request file says it was asked for)
            VRED_ONCE("shader layer: %u shaders asked for this run, more than the key set holds; a request on disk is not copied again (one stat a stage)", g_req.n);
            char f[1200]; snprintf(f, sizeof f, "%s/req/%016llx.ctl", root, (unsigned long long)kk[i]);
            if (!access(f, F_OK)) continue;
        }
        nvn_ctl_lens(ctl, &nctl, &ncode);
        if (!p->sd[i].data || !ncode || ncode >= (1u << 24)) continue;
        void *code = malloc(ncode); if (!code) continue;
        if (mem_read(p->sd[i].data, code, ncode)) vka_lreq_add(r, kk[i], ctl, size, code, ncode);
        free(code);
    }
    for (unsigned a = 0; a < 6; a++) for (unsigned b = 0; b < 6; b++)   // (pairs already recorded this run: not again)
        if (kk[a] && kk[b] && st[a] && st[b] && !strcmp(st[a], "vertex") && !strcmp(st[b], "pixel") && !vka_keyset_has(&g_pairs, vka_lreq_pair_id(kk[a], kk[b]))) vka_lreq_pair(r, kk[a], kk[b]);
    uint64_t ks[VKA_LREQ_STAGES], pv[VKA_LREQ_STAGES * VKA_LREQ_STAGES], pp[VKA_LREQ_STAGES * VKA_LREQ_STAGES]; unsigned nk = r->ns, np = r->np;
    for (unsigned i = 0; i < nk; i++) ks[i] = r->st[i].key;
    for (unsigned i = 0; i < np; i++) { pv[i] = r->pr[i].vs; pp[i] = r->pr[i].ps; }
    if ((nk || np) && vka_lrq_push(&g_lrq, root, r)) {   // (r is the writer's now)
        for (unsigned i = 0; i < nk; i++) vka_keyset_add(&g_req, ks[i]);
        for (unsigned i = 0; i < np; i++) vka_keyset_add(&g_pairs, vka_lreq_pair_id(pv[i], pp[i]));
        r = NULL;
    } else if (nk || np) {
        atomic_store(&g_req_refused, 1);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("shader layer: the request queue is full; the program's %u shaders and %u pairs are asked for again once it has room", nk, np);
    }
    pthread_mutex_unlock(&g_req_mu);
    vka_lreq_free(r);
}
// The cached programs that lacked a shader resolved again (they are asked for again, or take the layer's shaders): vka_draw.c's g_pm follows vka_layer_gen. g_mu held
static void missing_stale(void) {
    for (size_t i = 0; i < g_prcap; i++) if (g_pr[i].serial && g_pr[i].serial != ~0ull && (g_pr[i].ps.bad & VKA_BAD_MISSING)) { g_pr[i].serial = ~0ull; memset(&g_pr[i].ps, 0, sizeof g_pr[i].ps); }
    atomic_fetch_add(&g_layer_gen, 1);
}
// A layer file that changed, mapped as a new layer; the programs whose draws were skipped for a missing shader are resolved again. g_mu held (or lib_load's first call).
// A layer built for other translator answers than the main library's (its subgroup size: sg_plan ran for the main one's), or for storage buffers this device cannot bind, is refused
static void layer_map(const char *root) {
    if (!root || g_lib_state <= 0) return;
    char path[1200]; struct stat sb;
    snprintf(path, sizeof path, "%s/lib/" DMSH_VK_DIR_PREFIX "%s/" DMSH_VK_LIB_FILE, root, DMSH_VK_CHAIN);
    if (stat(path, &sb) || (sb.st_mtime == g_layer_mt && sb.st_size == g_layer_sz)) return;
    g_layer_mt = sb.st_mtime; g_layer_sz = sb.st_size;
    vka_shlib *n = calloc(1, sizeof *n); char err[256];
    if (n && vka_shlib_open(n, path, DMSH_CHAIN, DMSH_VK_CHAIN, DM_GAME_ID, DMSH_VK_ABI, err, sizeof err)) {
        unsigned lsg = n->h->subgroup_size ? n->h->subgroup_size : 32, msg = g_lib.h->subgroup_size ? g_lib.h->subgroup_size : 32, lsa = n->h->ssbo_align;
        if (lsg != msg || (lsa && (lsa % V.sb_align))) {
            VRED("shader layer %s not used: built for %u-lane subgroups and storage buffers at %u, the shader library for %u-lane subgroups, the device's storage buffers at %llu",
                 path, lsg, lsa ? lsa : 1, msg, (unsigned long long)V.sb_align);
            vka_shlib_close(n); free(n); return;
        }
        unsigned cnt = n->h->entry_count;
        if (!vka_ly_set(&g_ly, n)) { VRED("shader layer %s not used: out of memory", path); vka_shlib_close(n); free(n); return; }
        g_layer_n = cnt;
        missing_stale();
        pthread_mutex_lock(&g_ly.mu); unsigned live = g_ly.live; unsigned long long dropped = g_ly.dropped; pthread_mutex_unlock(&g_ly.mu);
        VLOGQ(shader, "shader layer %s: %u shaders (the draws and dispatches that lacked a shader are resolved again; %u layer mapping%s, %llu replaced ones unmapped)", path, g_layer_n,
             live, live == 1 ? "" : "s", dropped);
    } else { VRED("shader layer %s not used: %s", path, n ? err : "out of memory"); free(n); }
}
// Requests the queue refused or the writer could not write are asked for again (see g_req). g_mu held
static void req_retry(time_t now) {
    unsigned long long w = vka_lrq_written(&g_lrq);
    if (w != g_req_written) { g_req_written = w; g_req_wait = 1; }   // (writes go through again: no more waiting)
    int want = 0;
    if (atomic_load(&g_req_refused) && vka_lrq_room(&g_lrq)) { atomic_store(&g_req_refused, 0); want = 1; }
    if (atomic_load(&g_req_failed)) {
        if (!g_req_retry_at) g_req_retry_at = now + g_req_wait;
        else if (now >= g_req_retry_at) { atomic_store(&g_req_failed, 0); g_req_retry_at = 0; want = 1; if (g_req_wait < 64) g_req_wait *= 2; }
    }
    if (want) missing_stale();
}
// Once a second (the present path)
void vka_layer_poll(void) {
    const char *root = layer_root(); if (!root) return;
    time_t now = time(NULL); if (now == g_layer_polled) return;
    pthread_mutex_lock(&g_mu);
    g_layer_polled = now;
    layer_map(root);
    if (g_lib_state > 0) req_retry(now);
    pthread_mutex_unlock(&g_mu);
}

// A missing compute shader skips its dispatches, whose results later work may read (a wrong picture until the layer has it, never a wait: vka_dispatch returns at once).
// A line for each of the first 32 keys a run, then one at every 1,000th
static void miss_compute(const prog_t *p, unsigned i, uint64_t key) {
    static vka_keyset seen; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static unsigned nkeys;
    pthread_mutex_lock(&mu); int fresh = vka_keyset_add(&seen, key) == 1; pthread_mutex_unlock(&mu);
    if (!fresh || strcmp(miss_stage(p, i), "compute")) return;
    pthread_mutex_lock(&mu); unsigned k = ++nkeys; pthread_mutex_unlock(&mu);
    if (k > 32) { if (k % 1000 == 0) VRED("compute shaders missing: %u this run (their dispatches skipped; the first 32 logged by key)", k); return; }
    if (layer_root()) VRED("compute shader %016llx missing: its dispatch is skipped until the shader layer has it%s", (unsigned long long)key, k == 32 ? " (the last one logged by key)" : "");
    else VRED("compute shader %016llx missing: its dispatch is skipped (no shader layer: DM_VK_LAYER=0, or neither DM_VK_LAYER_DIR nor DM_TEMP)%s", (unsigned long long)key, k == 32 ? " (the last one logged by key)" : "");
}
int vka_prog_shaders(const prog_t *p, vka_progsh *out) {
    memset(out, 0, sizeof *out);
    if (!p || !p->serial) return 0;
    pthread_mutex_lock(&g_mu); prent *e = pr_find(p->serial); if (e) *out = e->ps; pthread_mutex_unlock(&g_mu);
    if (e) return 1;
    int ok = lib_ready();
    if (!ok) return 0;
    // A program with a shader the prepared library lacks takes its other stages from the layer too, where the layer has them: the layer built the program's vertex shader padded for
    // the program's pixel shader (the requests carry the pairs), which the prepared library's own vertex shader is not. The layer is held (g_ly) while it is looked up in
    // A sampled keep (g_kept): every program asks the layer for its stages and for the ones the layer lacks, so the launcher's verify step translates the shaders played, in the
    // background, and compares them with the kept entries; a differing one is then the layer's. Once for a program (cached below), not per draw
    // The layer's entry is taken only where it is another shader that matters (vka_kept_layer_wins): the same bytes, or a known transition's benign difference, stay
    // the kept library's shader, whose pipelines prewarm has made. Before 2026-11-21 the layer's entry always won, and every pipeline of a played shader was made again
    // on the frame path at the start
    // A library kept through a known transition is played as this version's: no stage is asked of the layer (the launcher does not verify it either, ShaderLibs.keptVerifies)
    vka_lyh *LH = vka_ly_get(&g_ly); const vka_shlib *LY = LH ? LH->obj : NULL; int ly = g_kept == VKA_KEPT_SAMPLED && (LY || layer_root()) ? 1 : 0, missing = 0, lacks = 0;
    for (unsigned i = 0; i < p->nstage && i < 6; i++) { uint8_t md[8]; if (prog_key(p, i, md) && !main_find(vka_shlib_key(md))) ly = lacks = 1; }
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {   // (a program has at most 6 shaders: hle_nvn.c nvnProgramSetShaders)
        uint8_t md[8];
        if (!prog_key(p, i, md)) continue;
        uint64_t key = vka_shlib_key(md);
        const dmsh_vk_entry *en = ly && LY ? vka_shlib_find(LY, key) : NULL; const vka_shlib *L = LY;
        if (en && !lacks) {
            const dmsh_vk_entry *mk = main_find(key);
            int same = mk && vka_shlib_entry_hash(LY, en) == vka_shlib_entry_hash(&g_lib, mk);
            if (!vka_kept_layer_wins(g_kept, 0, mk != NULL, same)) en = NULL;
            else { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(shader, "shader %016llx: the layer's entry differs from the kept library's and takes its place (its pipelines are made anew)", (unsigned long long)key); }
        }
        if (!en) { en = main_find(key); L = &g_lib; }
        if (!en) {
            out->bad |= VKA_BAD_MISSING; missing = 1;
            miss_note(p, i, key);
            miss_compute(p, i, key);
            static _Atomic int n;
            if (atomic_fetch_add(&n, 1) < 32)
                VRED("shader %016llx (program stage %u) is not in the shader library", (unsigned long long)key, i);
            static const char *shd; static int shd_init;
            if (!shd_init) { shd = getenv("DM_NVN_SHDUMP"); shd_init = 1; if (shd && *shd) mkdir(shd, 0777); }
            if (shd && p->sd[i].control) {
                char path[1024]; FILE *f; uint32_t ncode = 0, nctl = 0;
                nvn_ctl_lens(p->sd[i].control, &nctl, &ncode);
                if (nctl == 0x48) nctl = NVN2_CAPTURE_SIZE;
                snprintf(path, sizeof path, "%s/%016llx.ctl", shd, (unsigned long long)key);
                if ((f = fopen(path, "wb"))) { fwrite(p->sd[i].control, 1, nctl, f); fclose(f); }
                snprintf(path, sizeof path, "%s/%016llx.code", shd, (unsigned long long)key);
                if (p->sd[i].data && ncode && ncode < (1u << 24)) {
                    void *code = malloc(ncode);
                    if (code && mem_read(p->sd[i].data, code, ncode)) {
                        if ((f = fopen(path, "wb"))) { fwrite(code, 1, ncode, f); fclose(f); }
                    }
                    free(code);
                }
            }
            continue;
        }
        int st = vka_nvn_stage(en->stage);
        if (st < 0) { out->bad |= VKA_BAD_MISSING; continue; }   // (vka_shlib_open refuses a stage past DMSH_VK_STAGE_MS)
        if (out->sh[st]) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("program serial %llu has two %s shaders (%016llx, %016llx): the second is used", (unsigned long long)p->serial, stage_name(en->stage), (unsigned long long)out->sh[st]->key, (unsigned long long)key); }
        out->sh[st] = L == LY ? layer_make(LY, key) : vka_shader_make(L, key);
        if (!out->sh[st]) out->bad |= 1u << st;
    }
    // Once for the program, when it lacks a shader or takes one from the layer: the stages the layer lacks and its pairs (a vertex shader of the layer is padded for the
    // pixel shaders it is paired with, so a new pairing of shaders asked for before is recorded too)
    if (missing || ly) layer_request(p, LY);
    vka_ly_put(&g_ly, LH);
    vka_prog_put(p->serial, out);
    return 1;
}
// A task / mesh shader's base words for its compute form (vka_memu.c): the library's module, with the one-invocation subgroup rewrite where the device's compute stage
// needs it, else the half-subgroup broadcasts where it runs at 64 lanes (sg_plan's compute row, not the mesh stage's; sub_words). malloc'd
uint32_t *vka_shader_memu_words(vka_shader *s, size_t *nb, char *err, size_t errn) {
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    uint32_t *w = m ? lib_words(s->lib, s->e, m, nb, err, errn) : NULL;
    if (!m) snprintf(err, errn, "no base module");
    if (w && (s->e->flags & DMSH_VK_F_SUBGROUP)) sub_words(s->key, DMSH_VK_STAGE_CS, s->e->stage, &w, nb);
    return w;
}
// The same words without the subgroup rewrites (vka_memu.c: the 32-lane warp as the workgroup on a narrower subgroup, vka_spv_wg32.h, takes them as built). malloc'd
uint32_t *vka_shader_memu_raw_words(vka_shader *s, size_t *nb, char *err, size_t errn) {
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    uint32_t *w = m ? lib_words(s->lib, s->e, m, nb, err, errn) : NULL;
    if (!m) snprintf(err, errn, "no base module");
    return w;
}
#endif
