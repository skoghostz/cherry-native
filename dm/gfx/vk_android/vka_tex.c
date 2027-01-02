// NVN textures as Vulkan images, and the texture / sampler pools as update-after-bind descriptor arrays.
// An image lives in its own device memory, not over the pool: Vulkan's optimal tiling is not the Tegra block-linear layout. A texture the CPU filled (packaged data, WriteTexels,
// a CPU write the dirty tracker saw: mtl_tex_cpu_written) is deswizzled from its pool storage (nvn_tex.c layout, tex/nvn_deswizzle.c) into scratch memory and copied in;
// every other texture starts cleared to zero and is GPU content from then on (render targets, copy destinations), as nvn_mtl.m's private textures are.
// Images are found by the texture's serial (the game copies texture objects by value). A texture over the same storage and shape as a live one shares its image, so a clear through
// one object and a present through another meet. Every image stays in VK_IMAGE_LAYOUT_GENERAL after its first use: no layout tracking until the draw path needs it
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_poolslot.h"
#include "../nvn/nvn_mtl.h"
#include "../tex/nvn_deswizzle.h"
#include "../nvn/dmsh_abi_vk.h"
#include "../nvn/nvn_dirty.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include "vka_zshare.h"
#include "vka_gml.h"
#include "vka_texlimit.h"
#include "vka_texprobe.h"
#include "vka_rsslog.h"
#include "vka_lowram.h"
#include "vka_spvpatch.h"
#include "game_profile.h"
#include "vka_texown.h"
#include "vka_wbfollow.h"
#include "vka_relist.h"      // when an image is made again with a view's format in its list (img_relist; dm/host/tests/t_android_relist.c)
#include "../nvn/nvn_tex.h"

__attribute__((weak)) int dm_codec_is_video_mem(const void *mem, uint64_t size, uint32_t *stride) { (void)mem; (void)size; (void)stride; return 0; }
__attribute__((weak)) uint64_t dm_codec_video_gen(const void *mem) { (void)mem; return 0; }
__attribute__((weak)) uint64_t dm_codec_video_epoch(void) { return 1; }    // (no codec: no video pool, ever)
__attribute__((weak)) uint64_t dm_codec_video_writes(void) { return 0; }
__attribute__((weak)) int dm_movie_playing(void) { return 0; }
uint64_t vka_frame(void);

// ---------- Formats ----------
typedef struct { VkFormat vk; uint8_t kind, srgb; } fmt_ent;
static fmt_ent fmt_ent_of(int f) {
#define C(v) (fmt_ent){VK_FORMAT_##v, 0, 0}
#define U(v) (fmt_ent){VK_FORMAT_##v, 1, 0}
#define S(v) (fmt_ent){VK_FORMAT_##v, 2, 0}
#define SRGB(v) (fmt_ent){VK_FORMAT_##v, 0, 1}
    if (f >= 0x79 && f <= 0x86) return (fmt_ent){(VkFormat)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * (f - 0x79)), 0, 0};   // the 14 ASTC block sizes are in the same order in both enums
    if (f >= 0x87 && f <= 0x94) return (fmt_ent){(VkFormat)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * (f - 0x87)), 0, 1};
    switch (f) {
    case 0x01: case 0x51: case 0x52: return f == 0x01 ? C(R8_UNORM) : f == 0x51 ? U(R8_UINT) : S(R8_SINT);
    case 0x02: return C(R8_SNORM); case 0x03: return U(R8_UINT); case 0x04: return S(R8_SINT);
    case 0x05: return C(R16_SFLOAT); case 0x06: return C(R16_UNORM); case 0x07: return C(R16_SNORM); case 0x08: case 0x53: return U(R16_UINT); case 0x09: case 0x54: return S(R16_SINT);
    case 0x0A: return C(R32_SFLOAT); case 0x0B: case 0x55: return U(R32_UINT); case 0x0C: case 0x56: return S(R32_SINT);
    case 0x0D: return C(R8G8_UNORM); case 0x0E: return C(R8G8_SNORM); case 0x0F: case 0x57: return U(R8G8_UINT); case 0x10: case 0x58: return S(R8G8_SINT);
    case 0x11: return C(R16G16_SFLOAT); case 0x12: return C(R16G16_UNORM); case 0x13: return C(R16G16_SNORM); case 0x14: case 0x59: return U(R16G16_UINT); case 0x15: case 0x5A: return S(R16G16_SINT);
    case 0x16: return C(R32G32_SFLOAT); case 0x17: case 0x5B: return U(R32G32_UINT); case 0x18: case 0x5C: return S(R32G32_SINT);
    case 0x22: return C(R32G32B32_SFLOAT); case 0x23: case 0x61: return U(R32G32B32_UINT); case 0x24: case 0x62: return S(R32G32B32_SINT);
    case 0x25: case 0x6D: return C(R8G8B8A8_UNORM); case 0x26: case 0x6E: return C(R8G8B8A8_SNORM); case 0x27: case 0x6F: case 0x63: return U(R8G8B8A8_UINT); case 0x28: case 0x70: case 0x64: return S(R8G8B8A8_SINT);
    case 0x29: case 0x71: return C(R16G16B16A16_SFLOAT); case 0x2A: case 0x72: return C(R16G16B16A16_UNORM); case 0x2B: case 0x73: return C(R16G16B16A16_SNORM);
    case 0x2C: case 0x74: case 0x65: return U(R16G16B16A16_UINT); case 0x2D: case 0x75: case 0x66: return S(R16G16B16A16_SINT);
    case 0x2E: case 0x76: return C(R32G32B32A32_SFLOAT); case 0x2F: case 0x77: case 0x67: return U(R32G32B32A32_UINT); case 0x30: case 0x78: case 0x68: return S(R32G32B32A32_SINT);
    case 0x31: return (fmt_ent){VK_FORMAT_S8_UINT, 4, 0};
    case 0x32: return (fmt_ent){VK_FORMAT_D16_UNORM, 3, 0};
    case 0x33: return (fmt_ent){VK_FORMAT_X8_D24_UNORM_PACK32, 3, 0};
    case 0x34: return (fmt_ent){VK_FORMAT_D32_SFLOAT, 3, 0};
    case 0x35: return (fmt_ent){VK_FORMAT_D24_UNORM_S8_UINT, 5, 0};
    case 0x36: return (fmt_ent){VK_FORMAT_D32_SFLOAT_S8_UINT, 5, 0};
    case 0x37: case 0x38: return SRGB(R8G8B8A8_UNORM);
    case 0x39: return C(A4B4G4R4_UNORM_PACK16);   // Maxwell's packed formats start with R in the low bits
    case 0x3A: case 0x3B: return C(A1B5G5R5_UNORM_PACK16);
    case 0x3C: return C(B5G6R5_UNORM_PACK16); case 0x95: return C(R5G6B5_UNORM_PACK16);
    case 0x3D: return C(A2B10G10R10_UNORM_PACK32); case 0x3E: case 0x6B: return U(A2B10G10R10_UINT_PACK32); case 0x69: return C(A2B10G10R10_SNORM_PACK32); case 0x6A: case 0x6C: return S(A2B10G10R10_SINT_PACK32);
    case 0x3F: return C(B10G11R11_UFLOAT_PACK32); case 0x40: return C(E5B9G9R9_UFLOAT_PACK32);
    case 0x41: return C(BC1_RGB_UNORM_BLOCK); case 0x42: return C(BC1_RGBA_UNORM_BLOCK); case 0x43: return C(BC2_UNORM_BLOCK); case 0x44: return C(BC3_UNORM_BLOCK);
    case 0x45: return SRGB(BC1_RGB_UNORM_BLOCK); case 0x46: return SRGB(BC1_RGBA_UNORM_BLOCK); case 0x47: return SRGB(BC2_UNORM_BLOCK); case 0x48: return SRGB(BC3_UNORM_BLOCK);
    case 0x49: return C(BC4_UNORM_BLOCK); case 0x4A: return C(BC4_SNORM_BLOCK); case 0x4B: return C(BC5_UNORM_BLOCK); case 0x4C: return C(BC5_SNORM_BLOCK);
    case 0x4D: return C(BC7_UNORM_BLOCK); case 0x4E: return SRGB(BC7_UNORM_BLOCK); case 0x4F: return C(BC6H_SFLOAT_BLOCK); case 0x50: return C(BC6H_UFLOAT_BLOCK);
    case 0x99: case 0x9A: return C(B8G8R8A8_UNORM); case 0x9B: case 0x9C: return SRGB(B8G8R8A8_UNORM);
    }
#undef C
#undef U
#undef S
#undef SRGB
    return (fmt_ent){VK_FORMAT_UNDEFINED, 0, 0};
}
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB; case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK; case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK; case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK; case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
    default: return f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK ? (VkFormat)(f + 1) : f;
    }
}
static VkFormat raw_unorm_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    default: return f;
    }
}
static VkFormatFeatureFlags feats(VkFormat f) {
    static struct { VkFormat f; VkFormatFeatureFlags ff; } cache[128]; static int n; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < n; i++) if (cache[i].f == f) { VkFormatFeatureFlags ff = cache[i].ff; pthread_mutex_unlock(&mu); return ff; }
    VkFormatProperties p; vk.vkGetPhysicalDeviceFormatProperties(V.pd, f, &p);
    if (n < 128) cache[n++].f = f, cache[n - 1].ff = p.optimalTilingFeatures;
    pthread_mutex_unlock(&mu);
    return p.optimalTilingFeatures;
}
static int fmt_of_slow(int nf, vka_fmt *o);
// By NVN format, answered once (the draws ask for every target and texture view: ~3% of the replay thread in format lookups and the feature cache's lock)
int vka_fmt_of(int nf, vka_fmt *o) {
    static _Atomic uint8_t st[512]; static vka_fmt memo[512];   // st: 0 unknown, 1 has a format (memo), 2 none
    if (nf >= 0 && nf < 512) {
        int k = atomic_load_explicit(&st[nf], memory_order_acquire);
        if (k == 1) { *o = memo[nf]; return 1; }
        if (k == 2) return 0;
        vka_fmt f; int ok = fmt_of_slow(nf, &f);
        if (ok) { memo[nf] = f; *o = f; }
        atomic_store_explicit(&st[nf], ok ? 1 : 2, memory_order_release);
        return ok;
    }
    return fmt_of_slow(nf, o);
}
static int fmt_of_slow(int nf, vka_fmt *o) {
    fmt_ent e = fmt_ent_of(nf); int bw, bh, bpb = nvn_fmt_bpb(nf, &bw, &bh);
    if (e.vk == VK_FORMAT_D24_UNORM_S8_UINT && !(feats(e.vk) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) e.vk = VK_FORMAT_D32_SFLOAT_S8_UINT;
    if (e.vk == VK_FORMAT_X8_D24_UNORM_PACK32 && !(feats(e.vk) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) e.vk = VK_FORMAT_D32_SFLOAT;
    if (e.vk == VK_FORMAT_UNDEFINED || !bpb || !(feats(e.vk) & (VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))) {
        static uint64_t logged[4]; unsigned b = (unsigned)nf & 255;
        if (!(__atomic_fetch_or(&logged[b >> 6], 1ull << (b & 63), __ATOMIC_RELAXED) >> (b & 63) & 1)) VRED("NVN format %#x has no Vulkan format on this device (VkFormat %d)", nf, e.vk);
        return 0;
    }
    *o = (vka_fmt){e.vk, e.srgb ? srgb_twin(e.vk) : e.vk, e.kind, e.srgb, (uint8_t)bpb, (uint8_t)bw, (uint8_t)bh};
    return 1;
}
static VkImageAspectFlags aspect_of(int kind) { return kind == 3 ? VK_IMAGE_ASPECT_DEPTH_BIT : kind == 4 ? VK_IMAGE_ASPECT_STENCIL_BIT : kind == 5 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
static int compressed(const vka_fmt *f) { return f->bw > 1 || f->bh > 1; }

uint64_t vka_n_bar;   // full barriers recorded (vka_exec.c replay statistics)
// DM_VK_XP_TS=mask (experiment, live): a bottom-of-pipe timestamp (Turnip: a wait for idle) at chosen sites, to find which one the Turnip LRZ hang needs
// (docs/reference/rendering.md "Turnip hangs in the first 3D frame of a cold run"): 1 after a pass end's barrier, 2 at an upload batch's end, 4 before a depth pass begins,
// 8 after every other full barrier
void vka_xp_ts(VkCommandBuffer cb, int site) {
    static PFN_vkCmdWriteTimestamp wr; static PFN_vkCmdResetQueryPool rs; static VkQueryPool qp; static int ok = -1; static _Atomic uint32_t qi;
    if (!(VKA_ENV("DM_VK_XP_TS", 0) & site) || !cb) return;
    if (ok < 0) {
        ok = 0; wr = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); rs = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
        PFN_vkCreateQueryPool cr = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4096};
        if (wr && rs && cr && !cr(V.dev, &ci, NULL, &qp)) ok = 1; else VRED("DM_VK_XP_TS: no timestamp query pool");
    }
    if (!ok) return;
    uint32_t q = atomic_fetch_add(&qi, 1) % 4096;
    if (cb == vka_rp_cb()) vka_enc_sync();
    rs(cb, qp, q, 1); wr(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, q);
}
void vka_barrier_at(VkCommandBuffer cb, const char *file, int line) {
    vka_n_bar++;
    { extern uint64_t vka_disp_cleared; VkCommandBuffer p = cb; if (cb && atomic_compare_exchange_strong(&vka_disp_pend, &p, VK_NULL_HANDLE)) vka_disp_cleared++; }   // this barrier also orders the dispatches before it (vka_disp_settle)
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    if (vka_gp_active) vka_gp_mark(cb, file, line);
    vka_xp_ts(cb, 8);
}
void vka_img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// ---------- Images by serial ----------
typedef struct view_ent { struct view_ent *next; VkImageView v; VkFormat f; VkImageViewType t; VkImageAspectFlags asp; uint32_t l0, nl, a0, na; VkComponentMapping swz; } view_ent;
#define VKA_SMAP_IM vka_img
#include "vka_smap.h"
static vksm g_smap;   // (under g_tmu) texture serial -> image; the entry's im NULL = a texture that has no image (format refused)
static vka_img **g_live; static int g_nlive, g_livecap; static uint64_t g_live_gen;   // g_live_gen: raised when an image joins or leaves g_live (vka_tex_prepare's sorted list)
// Live images (2026-11-10): the list (g_live), each image's place in it and chains by storage address (vka_livemap.h). A new texture looked for an image of its storage and
// shape (vka_tex_get, same_shape) and for a GPU-written image over its storage (gpu_image_over) by walking every live image, and an image that went was looked for in the list
// the same way: Mario Kart World's race starts make 750-1,100 textures in one frame beside 2,600 live images, 2-6 million image reads, in frames where the replay thread
// spent 160-217 ms of its own CPU time (phone, Adreno 840 at a heat-capped 2.2 GHz; the walks' share was not measured: the [longframe] line's "new images" says it now)
#define VKA_LIVE_T vka_img
#include "vka_livemap.h"
static vkl_index g_lvx;   // (under g_tmu)
static void live_add(vka_img *im) { if (vkl_add(&g_live, &g_nlive, &g_livecap, &g_lvx, im)) g_live_gen++; }   // caller holds g_tmu
static void live_del(vka_img *im) { if (vkl_del(g_live, &g_nlive, &g_lvx, im)) g_live_gen++; }                // caller holds g_tmu; nothing when im is not live
static vka_img *live_first(const uint8_t *mem, int *k) { return vkl_first(g_live, g_nlive, &g_lvx, mem, k); }   // the live images whose storage starts at mem: the first, then live_next
static vka_img *live_next(const vka_img *im, const uint8_t *mem, int *k) { return vkl_next(g_live, g_nlive, &g_lvx, im, mem, k); }
static vksm g_cpuw;   // (under g_tmu) serials the CPU wrote before their image existed (a set: vksm with no images)
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_img_bytes;
// Observation owns no image references. All data except the fast gate is under g_tmu.
_Atomic int vka_atlas_active;
enum { AO_POOL, AO_DIRECT, AO_REGISTER, AO_WRITE, AO_UPLOAD, AO_EVENTS };
static void atlas_start(uint64_t since);
static void atlas_event(uint64_t serial, int event);
static void atlas_arrival(const vka_img *im);
static void atlas_capture(unsigned k);
static void atlas_feedback(unsigned k, const uint32_t *bits);
// Since start, for the diagnostics (`ctl stats`, the `image cache pressure` line): what the cache made and what it took back. An eviction a scene undoes by asking for the same
// texture again is the cost the whole limit exists to weigh, so both sides are counted
static uint64_t g_img_made_n, g_img_made_b, g_img_evict_n, g_img_evict_b;
// The images made since the last ctl stats, by storage and shape (diagnostic, printed with the ctl stats: made_log): which images a scene makes again and again. One key is
// one storage address with one shape and format, so a key made more than once is a texture made again (after an eviction, a finalized texture object made again over the
// same storage, or a view change). Ocarina of Time at Lon Lon Ranch makes 1.5-1.7 GiB of images every 10 s, about 20 a frame, most over a storage and shape made before.
// ponytail: a fixed open-addressing table; once 3/4 full until the next ctl stats, new keys are only counted as dropped
enum { MADE_N = 2048, MADE_BITS = 11 };
typedef struct { uint64_t mem, b; uint32_t w, h, ly, lv, fmt, fl, n; } made_ent;
static made_ent g_made[MADE_N]; static int g_made_used, g_made_drop; static pthread_mutex_t g_made_mu = PTHREAD_MUTEX_INITIALIZER;
static void made_note(uint64_t mem, uint32_t w, uint32_t h, uint32_t ly, uint32_t lv, uint32_t fmt, uint32_t fl, uint64_t bytes) {
    // (the slot from the product's top bits: storage addresses are page-aligned, so the low bits of mem times an odd constant are zero and every key would start in one cluster)
    uint64_t k = (mem ^ ((uint64_t)w << 32 | h) ^ ((uint64_t)fmt << 16) ^ ly ^ ((uint64_t)lv << 8)) * 0x9E3779B97F4A7C15ull;
    pthread_mutex_lock(&g_made_mu);
    for (int i = 0; i < MADE_N; i++) {
        made_ent *e = &g_made[((k >> (64 - MADE_BITS)) + (uint64_t)i) & (MADE_N - 1)];
        if (!e->n) {
            if (g_made_used >= MADE_N * 3 / 4) { g_made_drop++; break; }
            *e = (made_ent){mem, bytes, w, h, ly, lv, fmt, fl, 1}; g_made_used++; break;
        }
        if (e->mem == mem && e->w == w && e->h == h && e->ly == ly && e->lv == lv && e->fmt == fmt) { e->n++; e->b += bytes; break; }
    }
    pthread_mutex_unlock(&g_made_mu);
}
static void made_log(void) {
    pthread_mutex_lock(&g_made_mu);
    enum { TOPM = 12 }; made_ent top[TOPM]; int nt = 0;
    uint64_t all_n = 0, all_b = 0, rep_k = 0, rep_n = 0, rep_b = 0;
    for (int i = 0; i < MADE_N; i++) {
        const made_ent *e = &g_made[i];
        if (!e->n) continue;
        all_n += e->n; all_b += e->b;
        if (e->n > 1) { rep_k++; rep_n += e->n; rep_b += e->b; }
        int j = nt < TOPM ? nt++ : TOPM;
        if (j == TOPM) { if (e->b <= top[TOPM - 1].b) continue; j = TOPM - 1; }
        while (j > 0 && top[j - 1].b < e->b) { top[j] = top[j - 1]; j--; }
        top[j] = *e;
    }
    VLOG("ctl: images made since the last stats: %llu (%.0f MiB) over %d storage+shape keys%s; made more than once: %llu keys, %llu images (%.0f MiB)",
         (unsigned long long)all_n, all_b / 1048576.0, g_made_used, g_made_drop ? " (table full: some not counted)" : "", (unsigned long long)rep_k, (unsigned long long)rep_n, rep_b / 1048576.0);
    for (int i = 0; i < nt; i++)
        VLOG("ctl: made %d: %ux%u layers %u levels %u format %#x flags %#x storage %#llx: %u times, %.1f MiB", i + 1, top[i].w, top[i].h, top[i].ly, top[i].lv, top[i].fmt, top[i].fl,
             (unsigned long long)top[i].mem, top[i].n, top[i].b / 1048576.0);
    memset(g_made, 0, sizeof g_made); g_made_used = 0; g_made_drop = 0;
    pthread_mutex_unlock(&g_made_mu);
}
static vksoft_set g_soft_hard; static uint64_t g_soft_n, g_soft_bytes, g_soft_made, g_soft_whole;   // (under g_tmu) soft textures ("Soft textures" below): live, the storage bytes left out, made, made whole
static int g_rswant;   // PEANUTS (350): (under g_tmu) img_create_ makes the image at DM_RES_SCALE times the texture's size (vka_resscale.inc rs_set_locked)
static int g_imkind;   // (under g_tmu) the image img_create_ makes holds the GPU's own content (ST_ZERO, or a remade GPU-written one): vka_imgmem.c "Two block lists"
VkResult vka_imem_bind_kind(VkImage img, uint32_t type, const VkMemoryRequirements *mr, int kind, vka_imem *m);   // (vka_imgmem.c)
static int g_zwant;   // (under g_tmu) img_create_ may make a zero-shared image: vka_tex_get's new image whose content is ST_ZERO ("Zero-shared images" below)

// The images' memory for the stats line: all of it, and the part whose content the GPU wrote (render targets, copy and storage destinations); the rest was filled from the
// texture's storage in guest memory, which stays in its memory pool, so those bytes are held twice
uint64_t vka_tex_mem_nolock(int *n) { if (n) *n = g_nlive; return g_img_bytes + vka_imem_zbytes_nolock(); }   // (zero-shared allocations counted once each)
uint64_t vka_tex_mem(int *n, uint64_t *gpu_written) {
    pthread_mutex_lock(&g_tmu); uint64_t all = g_img_bytes + vka_imem_zbytes(), gw = 0;
    for (int i = 0; i < g_nlive; i++) if (g_live[i]->gpu_owned) gw += g_live[i]->bytes;
    if (n) *n = g_nlive; if (gpu_written) *gpu_written = gw;
    pthread_mutex_unlock(&g_tmu); return all;
}
// The images' bytes by where their content came from, and the part whose memory requirements would let it live on its texture's storage in the pool (the memory type the
// pools use, a size within the storage, the storage's offset aligned as the image needs): what binding images onto pool memory could give back. Only measured: an image over
// its storage would overwrite the guest's block-linear bytes with the driver's layout, so a texture the CPU rewrites in part (streamed mip levels) would re-upload garbage;
// only content no CPU write follows is a candidate (docs/reference/rendering.md "Images filled from pool storage hold texture bytes twice on the Vulkan replay")
void vka_tex_alias_stats(char *b, size_t n) {
    uint64_t by[3][2] = {{0}}, gw = 0; int cnt[3] = {0};
    pthread_mutex_lock(&g_tmu);
    for (int i = 0; i < g_nlive; i++) { const vka_img *im = g_live[i]; if (im->gpu_owned) { gw += im->bytes; continue; }
        int m = im->mode < 3 ? im->mode : 0; by[m][0] += im->bytes; cnt[m]++; if (im->pool_fit) by[m][1] += im->bytes; }
    pthread_mutex_unlock(&g_tmu);
    snprintf(b, n, "images not GPU-written: cleared %.0f MB (%d, %.0f MB would fit their storage), filled once %.0f MB (%d, %.0f MB fit), tracked %.0f MB (%d, %.0f MB fit); GPU-written %.0f MB",
             by[0][0] / 1e6, cnt[0], by[0][1] / 1e6, by[1][0] / 1e6, cnt[1], by[1][1] / 1e6, by[2][0] / 1e6, cnt[2], by[2][1] / 1e6, gw / 1e6);
}
static _Atomic uint32_t g_tgen, *g_tver, *g_sver;   // the recording thread's view memo: see unref_locked
static _Atomic uint8_t *g_tisbuf;                   // per texture ID: registered as a buffer texture (vka_tex_id_is_buffer)
static smap_ent *map_get(uint64_t s) { return vksm_get(&g_smap, s); }
static vksm_epochs g_map_epochs;
static void map_del(uint64_t s) {
    if (V.scoped_map) vksm_del_scoped(&g_smap, g_map_epochs, s);
    else if (vksm_del(&g_smap, s)) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
}
static void map_del_im(vka_img *im) { if (im && vksm_del_im(&g_smap, im)) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release); }
static int cpuw_take(uint64_t s, int add) {   // add: insert; else: remove and say whether it was there
    if (add) { vksm_put(&g_cpuw, s, NULL); return 0; }
    return vksm_del(&g_cpuw, s);
}

static void img_destroy(void *arg) {
    vka_img *im = arg;
    if (im->par) {   // a level child: its views only (the image and its memory are its parent's)
        for (view_ent *v = im->views, *n; v; v = n) { n = v->next; vk.vkDestroyImageView(V.dev, v->v, NULL); free(v); }
        free(im->snap); free(im); return; }
    if (im->zold) { img_destroy(im->zold); im->zold = NULL; }   // (the zero-shared image it left: no holder is left either)
    for (view_ent *v = im->views, *n; v; v = n) { n = v->next; vk.vkDestroyImageView(V.dev, v->v, NULL); free(v); }
    if (im->rs) { vks_free(im->rs); vks_va_give(im->va); }   // (its binds dropped or run first)
    if (im->img) vk.vkDestroyImage(V.dev, im->img, NULL);
    vka_imem_free(&im->m);   // after the image: its run or allocation (vka_after: the GPU is done with it)
    free(im->snap); free(im);
}
static inline void im_unhold_locked(vka_img *im) {
    if (!im) return;
    if (im->holds > 0) im->holds--;
    if (!im->holds && im->zold) {
        vka_after(vka_fence_last() + 1, img_destroy, im->zold);
        im->zold = NULL;
    }
}
#define VIEWS(im) (*(view_ent **)&(im)->views)

// The recording thread's memo of texture ID -> view (vka_tex_id_view_rec) and sampler ID -> sampler (vka_samp_id_rec): an entry holds while the ID was not registered
// again (g_tver / g_sver, per ID) and no texture mapping was dropped or image let go since (g_tgen). It saves the table lock and the lookups 3-4 times a texture binding
static vka_img *g_big[64]; static int g_nbig;   // large images (DM_VK_BIGIMG_MB), for the storage overlap check (big_note)
static vka_img *g_lrz_prev;   // the depth image of the last pass that had one (vka_lrz_touch), under g_tmu
// An image a pool slot named, let go (its texture finalized, or evicted): the parts on the GPU and those recorded until that slot is written again read it through the
// slot when they run, and nothing records which. It is destroyed (DM_VK_POOL_SWAP_LATE, default 1) ZOMB_FRAMES frames later, or once the slot write that waits for a new image's
// first content is done (slot_late_locked, zomb_poll_locked); it is out of the maps and the live list at once, so nothing uploads to it or shares it meanwhile.
// On NVN a finalized texture's descriptor in the pool still reads its storage. Caller holds g_tmu; 1 = kept
enum { ZOMB_FRAMES = 3, LATE_FRAMES = 4 };
typedef struct { vka_img *im; uint64_t frame; int swapped; } zomb_t;   // swapped: only the image a live texture had before its rebase (img_rebase), under that texture's serial (Asterwake 691e5cf2)
static zomb_t *g_zomb; static int g_nzomb, g_zombcap; static uint64_t g_zomb_n;
static int idlog_serial(uint64_t serial);
// Images a pool slot named, let go (g_rel, under g_tmu; DM_VK_POOL_REL_REWRITE, live, default 1): their slots are written again at the next submission (vka_tex_prepare,
// rel_rewrite_locked). On NVN a texture's descriptor stays in the pool after the texture is finalized and still reads its storage, and games read it there (Kirby Air
// Riders' Air Ride menu bakes its vertex lighting with compute dc18 from light-probe textures whose texture objects it finalized after the boot menu). The slot kept the
// view of the destroyed image: the bake read freed memory and the menu came out white, cyan or grey at random until a restart. ponytail: 1024 at a time, the rest by a scan
enum { REL_MAX = 1024 };
static uint64_t g_rel[REL_MAX]; static int g_nrel, g_rel_over; static uint64_t g_rel_n, g_rel_ids;
static int zomb_keep_locked(vka_img *im) {
    if (!im->pool_named || !VKA_ENV("DM_VK_POOL_SWAP_LATE", 1)) return 0;
    if (g_nzomb == g_zombcap) { int n = g_zombcap ? g_zombcap * 2 : 256; zomb_t *a = realloc(g_zomb, (size_t)n * sizeof *a); if (!a) return 0; g_zomb = a; g_zombcap = n; }
    g_zomb[g_nzomb++] = (zomb_t){im, vka_frame(), 0}; g_zomb_n++;
    return 1;
}
// Parked images (DM_VK_IMG_PARK=<frames>, live, default 0 = off): an image whose last texture object was finalized waits that many frames, unmapped but live (refs 0, on the
// live list), before it goes, and a texture object made over the same storage and shape in that time takes it again (vka_tex_get's live_first walk) instead of a new image.
// Ocarina of Time finalizes and makes again its half- and quarter-resolution targets' texture objects: one 960x540 target was made 118 times in 30 s, and 1.5-3 GiB of images
// were made per 30 s, most of them over a storage and shape made before. Only the Finalize path parks (g_park_ok, mtl_tex_release). An entry holds only while the image's refs
// are 0: another path that takes a reference (a level child's parent, the capture, a dump) ends the parking, and its last drop lets the image go as before (park_expire, unref_locked).
// No serial maps a parked image, so an eviction or a pool's drop lets it go here (park_drop_locked), not through vksm_release_image.
// Only images whose content is still right when taken again are parked: GPU-written ones (as a live image another texture object takes over) and tracked ones (a CPU
// write since shows by its stamp, nvn_dirty_since_span). Not one uploaded once (ST_FILL) or cleared and never written: a new image would read the storage again, a parked
// one would keep what it had. Nor is one taken by a texture object the CPU wrote before its first use or that has a packaged layout (vka_tex_get): a new image takes that
// DM_VK_IMG_PARK_DRAWN_ONCE (live, default 1): a parked GPU-written image the game read long after it drew it (vktl_park_keep) stays parked until a new image is made over its
// storage or its pool goes, not DM_VK_IMG_PARK frames (vktl_park_expired), and the PARK_N entries (the cap on the others) do not refuse it; 0 = every one expires, as before
enum { PARK_N = 256 };
static struct park_ent { vka_img *im; uint64_t frame, stamp, sample; int keep, prot, sampled; } *g_park;   // keep: 1 read after drawing (vktl_park_keep), 2 drawn once and small (vktl_park_keep_once)
static uint64_t g_park_pressure;   // extra keeps already replaced in storage, released first by Strong
static uint64_t g_park_once_bytes;   // the bytes of the keep 2 entries (under g_tmu)   // prot, stamp: a drawn-once one's storage protected once it was parked DM_VK_IMG_PARK frames (park_expire, park_cpu_wrote)
static int g_npark, g_parkcap, g_npark_keep, g_park_ok; static uint64_t g_park_n, g_park_revived, g_park_expired, g_park_reused, g_park_stale, g_unused_n;   // (under g_tmu)
static uint64_t g_sup_n, g_sup_b;   // DM_VK_IMG_SUPERSEDE: GPU-written images let go as overwritten, and their bytes (under g_tmu)
static vktl_gone g_sup_gone[VKTL_GONE_N]; static int g_sup_regret;   // their textures, and how many were sampled again before the game drew them (under g_tmu)
#include "vka_grid.inc"
// GPU-only images lost to the limit prune. Keep the reason with the same bounded, one-use note as for supersede. Neither rule learns from the other's regrets.
enum { GPU_LOAD = 1, GPU_GATE };
static const char *const gpu_reason[] = {NULL, "load rule", "pressure gate"};
static vktl_gone g_gpu_gone[VKTL_GONE_N];
static uint8_t g_gpu_opener[VKTL_GONE_N];
static uint64_t g_gpu_evicted[3];
static _Atomic uint64_t g_gpu_regret;
static void gpu_gone(const vka_img *im, uint64_t frame, int why) {
    uint64_t key = vktl_gone_key(im->mem, im->d.width, im->d.height, im->d.format);
    vktl_gone_note(g_gpu_gone, key, frame);
    g_gpu_opener[vktl_gone_slot(g_gpu_gone, key) - g_gpu_gone] = why;
    if (++g_gpu_evicted[why] <= 8)
        VRED("image cache: GPU-written image serial %llu %ux%u format %#x evicted by %s: it is made again empty when the game uses it",
             (unsigned long long)im->serial, im->w, im->h, im->d.format, gpu_reason[why]);
}
static int gpu_take(uint64_t key, uint64_t frame, int zero) {
    if (!vktl_gone_take(g_gpu_gone, key, frame, 3600) || !zero) return 0;
    return g_gpu_opener[vktl_gone_slot(g_gpu_gone, key) - g_gpu_gone];
}
// Recording order, including memo hits. A level view also reads its parent's content. A pool bit describes an earlier submission: only count regret if it
// named this incarnation and preceded the first redraw. The order within a submission is unknown, so keep the image but do not claim a regret on a tie.
static void gpu_read(vka_img *im, uint64_t frame, uint64_t fence) {
    for (; im; im = im->par) {
        if (fence && fence < im->first_fence) continue;
        if (!atomic_load_explicit(&im->gpu_history, memory_order_relaxed) && vktl_gpu_history(frame, im->wr_frame, im->gpu_first, fence))
            atomic_store_explicit(&im->gpu_history, 1, memory_order_relaxed);
        int why = im->gpu_again;
        if (!why && fence && fence < im->gpu_until) why = im->gpu_pfb;
        if (!why) continue;
        im->gpu_again = im->gpu_pfb = 0;
        uint64_t n = ++g_gpu_regret;
        if (n <= 16) VRED("image cache: GPU-written image serial %llu %ux%u format %#x evicted by %s and sampled again before a redraw: empty (%llu so far)",
                          (unsigned long long)im->serial, im->w, im->h, im->d.format, gpu_reason[why], (unsigned long long)n);
    }
}
void vka_img_read(vka_img *im) { gpu_read(im, vka_frame(), 0); }
static void gpu_written(vka_img *im) {
    im->sup_again = 0;
    im->gpu_last = vka_rp_fence();
    if (!im->gpu_first) im->gpu_first = im->gpu_last;
    if (im->gpu_again) {
        im->gpu_until = im->gpu_first;
        im->gpu_pfb = im->gpu_again;
        im->gpu_again = 0;
    }
}
void vka_img_drawn(vka_img *im) {
    for (; im; im = im->par) gpu_written(im);
}
// The sizes and formats sampled so: the rule leaves those alone from then on (under g_tmu). Kept between runs ($DM_TEMP/vk_supersede_keep.txt): the first sample of each comes back
// empty, and a game that draws such a picture once (Splatoon 3's text and card textures, Cherry issue #38) had it missing in every run
enum { SUP_KEEP = 256 };
static uint64_t g_sup_keep[SUP_KEEP]; static int g_sup_nkeep, g_sup_loaded; static char g_sup_path[1024];
static int sup_kept(uint32_t w, uint32_t h, uint32_t fmt, int add) {
    if (!g_sup_loaded) {
        g_sup_loaded = 1; const char *t = getenv("DM_TEMP");
        if (t && *t) {
            snprintf(g_sup_path, sizeof g_sup_path, "%s/vk_supersede_keep.txt", t);
            FILE *f = fopen(g_sup_path, "re"); char ln[96]; unsigned a, b, c;
            while (f && g_sup_nkeep < SUP_KEEP && fgets(ln, sizeof ln, f)) if (sscanf(ln, "%u %u %u", &a, &b, &c) == 3) g_sup_keep[g_sup_nkeep++] = vktl_gone_key(NULL, a, b, c);
            if (f) { fclose(f); VLOGQ(tex, "DM_VK_IMG_SUPERSEDE: %d kinds of image kept from earlier runs (%s)", g_sup_nkeep, g_sup_path); }
        }
    }
    uint64_t k = vktl_gone_key(NULL, w, h, fmt);
    for (int i = 0; i < g_sup_nkeep; i++) if (g_sup_keep[i] == k) return 1;
    if (add && g_sup_nkeep < SUP_KEEP) {
        g_sup_keep[g_sup_nkeep++] = k;
        FILE *f = g_sup_path[0] ? fopen(g_sup_path, "ae") : NULL;
        if (f) { fprintf(f, "%u %u %u\n", w, h, fmt); fclose(f); }
    }
    return 0;
}
// DM_VK_SUP_DIAG (live): observe the prune under g_tmu. Keep the writer that stopped the search with the eviction, and the other overlaps in a separate ring.
// The gone slot names the eviction until the texture comes back, then sup_id follows the new image. Neither ring holds a reference to an image.
enum { SUP_RECORDS = 8192, SUP_OTHERS = 32768 };
typedef struct {
    unsigned long long serial, mem, size, wr;
    uint32_t w, h, fmt;
    uint8_t kind, qualifies;
} sup_image;
typedef struct {
    sup_image old, trigger;
    unsigned long long frame, last, bytes, covered, written, drawn, first;
    uint32_t id, levels, layers, others;
    int same, exact;
} sup_record;
static sup_record g_sup_rec[SUP_RECORDS];
static uint32_t g_sup_id, g_sup_slot[VKTL_GONE_N];
static sup_image g_sup_other[SUP_OTHERS];
static uint64_t g_sup_next;
static const char *const sup_kinds[VKA_SUP_N] = {"unknown", "bind", "clear", "draw", "copy", "partial"};

static void sup_mark(vka_img *im, int kind) {
    // A bind in the frame of a clear or draw does not undo it. A bind alone in a later frame is all we know about that wr_frame.
    if (kind == VKA_SUP_BIND && im->sup_kind && im->sup_frame == (uint32_t)im->wr_frame) return;
    im->sup_kind = kind; im->sup_frame = (uint32_t)im->wr_frame;
}
void vka_sup_drawn(const p_set_rt *rt, unsigned mask) {
    pthread_mutex_lock(&g_tmu);
    for (; mask; mask &= mask - 1) {
        int i = __builtin_ctz(mask);
        const tex_t *t = i == 8 ? rt->depth : rt->color[i];
        smap_ent *e = t ? map_get(t->serial) : NULL;
        for (vka_img *im = e ? e->im : NULL; im; im = im->par) sup_mark(im, VKA_SUP_DRAW);
    }
    pthread_mutex_unlock(&g_tmu);
}
static sup_image sup_snapshot(const vka_img *im, int qualifies) {
    int kind = im->sup_frame == (uint32_t)im->wr_frame ? im->sup_kind : VKA_SUP_UNKNOWN;
    return (sup_image){im->serial, (uintptr_t)im->mem, im->L.size, im->wr_frame, im->d.width, im->d.height, im->d.format, kind, qualifies};
}
typedef struct { unsigned long long n, bytes; } sup_count;
typedef struct { sup_count total, cover[4], kind[VKA_SUP_N], written, drawn, same, exact; } sup_hist;
// Stop can arrive during the drain (input_android.c). Take just the counts, without waiting for the texture cache or the driver.
static sup_hist g_sup_hist;
static pthread_mutex_t g_sup_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_sup_frame;
static void sup_add(sup_count *c, uint64_t bytes) { c->n++; c->bytes += bytes; }
static void sup_count_out(const sup_record *r) {
    uint64_t n = r->covered, size = r->old.size;
    int bucket = n == size ? 3 : n * 2 >= size ? 2 : n * 4 >= size ? 1 : 0;
    pthread_mutex_lock(&g_sup_mu);
    sup_add(&g_sup_hist.total, r->bytes);
    sup_add(&g_sup_hist.cover[bucket], r->bytes);
    sup_add(&g_sup_hist.kind[r->trigger.kind], r->bytes);
    if (r->written == size) sup_add(&g_sup_hist.written, r->bytes);
    if (r->drawn == size) sup_add(&g_sup_hist.drawn, r->bytes);
    if (r->same) sup_add(&g_sup_hist.same, r->bytes);
    if (r->exact) sup_add(&g_sup_hist.exact, r->bytes);
    pthread_mutex_unlock(&g_sup_mu);
}
void vka_sup_report(void) {
    if (!vka_sup_diag()) return;
    pthread_mutex_lock(&g_sup_mu);
    sup_hist h = g_sup_hist;
    pthread_mutex_unlock(&g_sup_mu);
    #define SUP_PAIR(x) h.x.n, h.x.bytes / 1048576.0
    VLOG("sup diag hist frame=%llu images/MiB total=%llu/%.2f <25=%llu/%.2f 25-50=%llu/%.2f 50-99=%llu/%.2f 100=%llu/%.2f "
         "trigger bind=%llu/%.2f clear=%llu/%.2f draw=%llu/%.2f copy=%llu/%.2f partial=%llu/%.2f unknown=%llu/%.2f write100=%llu/%.2f draw_clear100=%llu/%.2f same_wh=%llu/%.2f same_range=%llu/%.2f",
         (unsigned long long)atomic_load(&g_sup_frame), SUP_PAIR(total), SUP_PAIR(cover[0]), SUP_PAIR(cover[1]), SUP_PAIR(cover[2]), SUP_PAIR(cover[3]),
         SUP_PAIR(kind[VKA_SUP_BIND]), SUP_PAIR(kind[VKA_SUP_CLEAR]), SUP_PAIR(kind[VKA_SUP_DRAW]), SUP_PAIR(kind[VKA_SUP_COPY]), SUP_PAIR(kind[VKA_SUP_PART]),
         SUP_PAIR(kind[VKA_SUP_UNKNOWN]), SUP_PAIR(written), SUP_PAIR(drawn), SUP_PAIR(same), SUP_PAIR(exact));
    #undef SUP_PAIR
}
// w is still intact and sorted by address. Include even overlaps too small to evict alone and other formats of the same size at the same address.
// Coverage is of the writers' storage. Even a draw with colour writes enabled need not touch every pixel.
static void sup_note(const vka_img *im, vka_img *const *w, int nw, int hit, int one2d, uint64_t cur) {
    uint32_t id = ++g_sup_id;
    sup_record *r = &g_sup_rec[id % SUP_RECORDS];
    *r = (sup_record){.old = sup_snapshot(im, 0), .trigger = sup_snapshot(w[hit], 1), .frame = cur, .last = im->last_frame, .bytes = im->bytes,
                      .first = g_sup_next, .id = id, .levels = im->levels, .layers = im->layers};
    uint64_t key = vktl_gone_key(im->mem, im->d.width, im->d.height, im->d.format);
    g_sup_slot[vktl_gone_slot(g_sup_gone, key) - g_sup_gone] = id;
    uintptr_t a = (uintptr_t)im->mem;
    uint64_t an = im->L.size, last = im->wr_frame > im->last_frame ? im->wr_frame : im->last_frame;
    vktl_cover all = {0}, written = {0}, drawn = {0};
    for (int i = 0; i < nw && (uintptr_t)w[i]->mem < a + an; i++) {
        const vka_img *b = w[i]; uintptr_t lo = (uintptr_t)b->mem;
        if (b->wr_frame <= last || !vktl_cover_add(&all, a, an, lo, b->L.size)) continue;
        int same = lo == a && b->d.width == im->d.width && b->d.height == im->d.height;
        if (same) r->same = 1;
        if (lo == a && b->L.size == an) r->exact = 1;
        sup_image writer = sup_snapshot(b, !same && b->gpu_first && vktl_overwritten(a, an, last, one2d, lo, b->L.size, b->wr_frame));
        if (writer.kind != VKA_SUP_UNKNOWN && writer.kind != VKA_SUP_BIND) vktl_cover_add(&written, a, an, lo, b->L.size);
        if (writer.kind == VKA_SUP_CLEAR || writer.kind == VKA_SUP_DRAW) vktl_cover_add(&drawn, a, an, lo, b->L.size);
        if (i != hit) { g_sup_other[g_sup_next++ % SUP_OTHERS] = writer; r->others++; }
    }
    r->covered = all.bytes; r->written = written.bytes; r->drawn = drawn.bytes;
    sup_count_out(r);
}
// Called only after a successful take. The take clears the key but leaves the eviction frame.
static void sup_take(vka_img *im) {
    uint64_t key = vktl_gone_key(im->mem, im->d.width, im->d.height, im->d.format);
    const vktl_gone *slot = vktl_gone_slot(g_sup_gone, key);
    uint32_t id = g_sup_slot[slot - g_sup_gone];
    const sup_record *r = &g_sup_rec[id % SUP_RECORDS];
    if (r->id == id && r->frame == slot->frame && r->old.mem == (uintptr_t)im->mem && r->old.w == im->d.width && r->old.h == im->d.height && r->old.fmt == im->d.format)
        im->sup_id = id;
}
static void sup_log_writer(const sup_record *r, const sup_image *b, const char *role) {
    vktl_cover c = {0};
    unsigned long long overlap = vktl_cover_add(&c, r->old.mem, r->old.size, b->mem, b->size);
    VLOG("sup diag writer old=%llu role=%s serial=%llu %ux%u fmt=%#x guest=[%#llx,%#llx) wr_frame=%llu overlap=%llu kind=%s",
         r->old.serial, role, b->serial, b->w, b->h, b->fmt, b->mem, b->mem + b->size, b->wr, overlap, sup_kinds[b->kind]);
}
static void sup_log_again(const vka_img *im) {
    const sup_record *r = &g_sup_rec[im->sup_id % SUP_RECORDS];
    if (!im->sup_id || r->id != im->sup_id) { VLOG("sup diag regret sample=%llu eviction unobserved or expired", (unsigned long long)im->serial); return; }
    const sup_image *a = &r->old;
    uint64_t lost = g_sup_next - r->first > SUP_OTHERS ? g_sup_next - r->first - SUP_OTHERS : 0;
    if (lost > r->others) lost = r->others;
    VLOG("sup diag regret sample=%llu frame=%llu old=%llu %ux%u fmt=%#x levels=%u layers=%u guest=[%#llx,%#llx) bytes=%llu evicted=%llu last_frame=%llu wr_frame=%llu "
         "unused=%llu covered=%llu/%llu (%.2f%%) written=%llu draw_clear=%llu same_wh=%d same_range=%d writers=%u expired=%u",
         (unsigned long long)im->serial, (unsigned long long)vka_frame(), a->serial, a->w, a->h, a->fmt, r->levels, r->layers, a->mem, a->mem + a->size,
         r->bytes, r->frame, r->last, a->wr, r->frame - r->last, r->covered, a->size, 100.0 * r->covered / a->size, r->written, r->drawn, r->same, r->exact, 1 + r->others, (unsigned)lost);
    sup_log_writer(r, &r->trigger, "trigger");
    for (uint64_t i = lost; i < r->others; i++) {
        const sup_image *b = &g_sup_other[(r->first + i) % SUP_OTHERS];
        sup_log_writer(r, b, b->qualifies ? "qualifies" : "overlap");
    }
}
static int supersede_on(void) { return VKA_ENV("DM_VK_IMG_SUPERSEDE", VKA_ENV("DM_VK_RAM_SAVER", 0) > 0) != 0; }
static int park_frames(void) { int n = VKA_ENV("DM_VK_IMG_PARK", 0); return n > 0 ? n : 0; }
static int park_once_mb(void) { return vktl_park_once_mb(VKA_ENV("DM_VK_RAM_SAVER", 0), VKA_ENV("DM_VK_IMG_PARK_ONCE_MB", 16)); }
// Its content is nowhere else: 1 = the game went on reading it after drawing it (vktl_park_keep), 2 = drawn once and small, kept within DM_VK_IMG_PARK_ONCE_MB (live, default 16;
// vktl_park_keep_once: Ocarina's far terrain maps, painted at the area load and drawn with later), 0 = it expires after DM_VK_IMG_PARK frames
static int park_drawn_once(const vka_img *im) {
    if (!VKA_ENV("DM_VK_IMG_PARK_DRAWN_ONCE", 1) || !im->gpu_owned || !im->mem) return 0;
    if (vktl_park_keep(im->last_frame, im->wr_frame, VKTL_KEEP_FRAMES)) return 1;
    return vktl_park_keep_once(im->wr_frame, im->wr_run, im->bytes, g_park_once_bytes, park_once_mb() * VKTL_MIB) ? 2 : 0;
}
static int park_add(vka_img *im) {
    int keep = park_drawn_once(im);
    if (!keep && g_npark - g_npark_keep >= PARK_N) return 0;
    if (g_npark == g_parkcap) { int n = g_parkcap ? g_parkcap * 2 : PARK_N; struct park_ent *a = realloc(g_park, (size_t)n * sizeof *a); if (!a) return 0; g_park = a; g_parkcap = n; }
    g_park[g_npark++] = (struct park_ent){.im = im, .frame = vka_frame(), .keep = keep}; g_npark_keep += !!keep; g_park_n++;
    if (keep == 2) g_park_once_bytes += im->bytes;
    return 1;
}
static int mem_any_mapped(const uint8_t *c, const tex_t *t);
int nvn_pool_registration_live(const tex_t *t, uint64_t gen);
uint64_t nvn_pool_live(const void *pool, unsigned *flags, int *sparse); void nvn_pool_use(int on);   // hle_nvn.c: the replay reads a texture's pool only through it (the game may have finalized it)
int nvn_pool_try_use(void);
enum { EDGE_PARTIAL = 1, EDGE_WHOLE };
static int mip_cpu_clean(const vka_img *im);
static int mip_candidate(const vka_img *im);
// Whether a kept parked image (vktl_park_keep) must not be taken again by a new texture t of its storage and shape: parked longer than DM_VK_IMG_PARK frames (the window every parked image
// had before; its storage is protected then, park_expire, so a target parked again every frame costs no protection), the CPU wrote its storage since, and the storage holds data. GPU draws never reach the storage, so data there that the CPU wrote since is the new texture's
// content (Mario Kart World stores its tiles into reused slots before nvnTextureInitialize). A write over a storage still all zero (a neighbour's in the same page) is not
// content, nor are bytes left from before with no write since: the image is taken again. Refused, a new image is made from the storage and this one goes (park_reused_locked)
static int park_cpu_wrote(const vka_img *im, const tex_t *t) {
    // Published maps were protected at upload. Even a write before the
    // delayed park protection (including a clear back to zero) counts.
    if (im->wb_fence && im->mip_pgen)
        return im->pool != t->pool || im->pgen != im->mip_pgen || nvn_pool_live(t->pool, NULL, NULL) != im->pgen ||
            nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp);
    for (int i = 0; i < g_npark; i++) if (g_park[i].im == im) {
        const struct park_ent *e = &g_park[i];
        if (!e->keep || !e->prot || !nvn_dirty_since(im->mem, im->L.size, e->stamp)) return 0;
        // A neighbouring write can release this map's protection. Its old
        // padding is not a new upload. A changed map can also be all zero.
        if (im->mip_pgen && mip_candidate(im) && im->edged == EDGE_WHOLE) {
            // g_tmu is held. Never wait behind a pool finalizer here.
            if (im->mip_pgen != im->pgen || im->pool != t->pool || !nvn_pool_try_use()) return 1;
            int changed = nvn_pool_live(t->pool, NULL, NULL) != im->pgen || !mip_cpu_clean(im);
            nvn_pool_use(0);
            return changed;
        }
        return mem_any_mapped(t->mem, t);
    }
    return 0;
}
static void park_take(int i) { g_npark_keep -= !!g_park[i].keep; if (g_park[i].keep == 2) g_park_once_bytes -= g_park[i].im->bytes; g_park[i] = g_park[--g_npark]; }   // entry i leaves the list (the last entry takes its slot)
static int park_del(vka_img *im) { for (int i = 0; i < g_npark; i++) if (g_park[i].im == im) { park_take(i); return 1; } return 0; }
static void unref_locked(vka_img *im);
// An upload recorded into it earlier in this submission, or still on the GPU (uploads leave last_fence alone), is done before it is destroyed
static void reup_dropped(vka_img *im) { uint64_t f = vka_fence_last() + 1; if (im->last_fence < f) im->last_fence = f; }
static int park_drop_locked(vka_img *im) {   // a parked image goes now (evicted, its pool dropped, or expired); 0 = not parked
    if (im->refs || !park_del(im)) return 0;
    g_park_expired++; im->refs = 1; unref_locked(im); return 1;
}
static int rc_on(void) { return VKA_ENV("DM_VK_RECREATE_DIAG", 0); }
static void rc_note(vka_img *im);
static int img_pressed(void);
// Only active during the prepare thread's limit/age scan. A detached image has no map
// entry or live-list membership. Keep its views and allocation until the batch is written.
static _Thread_local vka_img **g_prune_hold;
static int pool_clear_null(void) {
    return V.driver_id == VK_DRIVER_ID_MESA_TURNIP && V.null_desc &&
           VKA_ENV("DM_VK_POOL_CLEAR_NULL", 1) != 0;
}
static int prune_ordered(void) {
    return pool_clear_null() && VKA_ENV("DM_VK_PRUNE_ORDERED", 1) != 0;
}
static void prune_after_writes_locked(vka_img *head, uint64_t recording) {
    if (!head) return;
    uint64_t reserved = vka_fence_last();

    while (head) {
        vka_img *im = head;
        head = im->prune_next;
        im->prune_next = NULL;
        im->last_fence = vktl_after_write(im->last_fence, recording, reserved);
        vka_after(im->last_fence, img_destroy, im);
    }
}
static void unref_locked(vka_img *im) {
    if (!V.scoped_map || im->refs == 1) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    if (--im->refs) return;
    park_del(im);   // (parked before and taken by another path whose reference this was: it goes now, or is parked again below; never two entries)
    if (g_park_ok && (im->gpu_owned || im->track) && !im->par && !im->nkids && !im->holds && !im->is_video && !im->pdead && park_frames() && park_add(im)) { map_del_im(im); return; }   // (parked: refs 0, still live)
    if (g_lrz_prev == im) g_lrz_prev = NULL;   // (vka_lrz_touch)
    map_del_im(im);
    if (im->par) {   // a level child: destroyed after its last use, then its reference on the parent let go (the parent's image outlives the child's views' use)
        vka_img *p = im->par; uint64_t f = im->last_fence ? im->last_fence : (vka_fence_last() + 1);
        p->nkids--; if (f > p->last_fence) p->last_fence = f;
        vka_after(f, img_destroy, im);
        unref_locked(p); return; }
    if (rc_on()) rc_note(im);
    live_del(im);
    for (int i = 0; i < g_nbig; i++) if (g_big[i] == im) { g_big[i] = g_big[--g_nbig]; break; }
    g_img_bytes -= im->bytes;
    if (im->soft) { g_soft_n--; g_soft_bytes -= im->soft_saved; }
    if (g_prune_hold) {
        im->prune_next = *g_prune_hold;
        *g_prune_hold = im;
        return;
    }
    if (im->pool_named && VKA_ENV("DM_VK_POOL_REL_REWRITE", 1)) { if (g_nrel < REL_MAX) g_rel[g_nrel++] = im->serial; else g_rel_over = 1; }
    int kept = zomb_keep_locked(im);
    uint64_t f = im->last_fence ? im->last_fence : (vka_fence_last() + 1);
    if (idlog_serial(im->serial)) VLOG("id log: frame %llu serial %llu image let go: %s, %s", (unsigned long long)vka_frame(), (unsigned long long)im->serial,
                                       im->pool_named ? "named by a pool slot" : "named by no pool slot", kept ? "kept as a zombie" : "destroyed after its last fence");
    if (kept) return;
    vka_after(f, img_destroy, im);
}
// A new image to be made over the storage of kept parked images (vktl_park_keep): that storage is another texture's now, so they go (the console would hold the new content there). Called
// before the new image's mode is chosen: a parked GPU-written image over the storage would make first_mode (gpu_image_over) refuse the CPU's content there
static void park_reused_locked(const uint8_t *mem, uint64_t size) {
    for (int i = g_npark - 1; i >= 0; i--) {
        vka_img *im = g_park[i].im;
        if (g_park[i].keep && vktl_ranges_overlap((uintptr_t)im->mem, im->L.size, (uintptr_t)mem, size) && park_drop_locked(im)) g_park_reused++;
    }
}
// Take only an extra keep a new texture would already refuse. A clean or all-zero slot still needs the painted copy.
static int park_once_stale(const vka_img *im, uint64_t cur, int pf) {
    for (int i = 0; i < g_npark; i++) if (g_park[i].im == im) {
        const struct park_ent *e = &g_park[i];
        if (e->keep != 2 || !vktl_park_expired(cur, e->frame, pf, 0)) return 0;
        // A neighbouring write also dirties a page. Require a tracked slot and a changed, nonzero word inside this image.
        if (!e->sampled || !nvn_dirty_since(im->mem, im->L.size, e->stamp) || !nvn_dirty_span(im->mem, im->L.size)) return 0;
        uint64_t now;
        return !dm_guest_read_mapped(&now, (uintptr_t)im->mem, sizeof now) && now && now != e->sample;
    }
    return 0;
}
static void park_expire(uint64_t cur) {   // caller holds g_tmu: parked images past DM_VK_IMG_PARK frames (all of them once it is 0) go
    int pf = park_frames();
    for (int i = g_npark - 1; i >= 0; i--) {   // (from the end: park_drop_locked swaps the last entry, one already seen, into its slot)
        vka_img *im = g_park[i].im;
        if (im->refs) { park_take(i); g_park_revived++; continue; }   // (taken by another path: no longer parked)
        struct park_ent *e = &g_park[i];
        if (vktl_park_expired(cur, e->frame, pf, e->keep && VKA_ENV("DM_VK_IMG_PARK_DRAWN_ONCE", 1))) { park_drop_locked(im); continue; }   // (the switch turned off: they expire too)
        if (e->keep && !e->prot && vktl_park_expired(cur, e->frame, pf, 0)) {
            e->stamp = nvn_dirty_now(); nvn_dirty_protect(im->mem, im->L.size); e->prot = 1;
            if (e->keep == 2 && VKA_ENV("DM_VK_RAM_SAVER", 0) >= 2 && im->L.size >= sizeof e->sample && nvn_dirty_span(im->mem, im->L.size))
                e->sampled = !dm_guest_read_mapped(&e->sample, (uintptr_t)im->mem, sizeof e->sample);
        }
    }
}

// Textures of one memory and shape share an image (one storage, many texture objects: a clear through one and a present through another meet), and so do ones of another
// uncompressed colour format of the same texel size whose formats (storage and view) the image's format list takes: they see the image through views in their own format.
// A texture whose format the list lacks gets its own image of its format, and the pair is learned (Learned view formats, below), so the images made from then on, and in
// the next runs from their first use, take it and are shared. Shared without the format, its views fell back to the image's format (vka_view): DKB's R11G11B10 HDR target
// over an RGBA8 texture's memory was drawn and sampled as RGBA8 UNORM, and a colour attachment view in another format than the pipeline's rendering format breaks a valid
// usage rule. The split loses a bit-for-bit reinterpretation between the two formats through the memory in that run, which the format list never allowed anyway; it stays
// for the run without DM_TEMP's file, once the table is full, or under DM_VK_VIEW_LEARN=0. Not compressed textures of another format: a view takes only a format of the image's own compatibility class (BC1 and BC4 blocks have one size, as BC3, BC5, BC7 and ASTC 4x4 blocks have, but no view
// reinterprets one as the other), and view learning takes uncompressed pairs only, so a BC4 texture over a BC1 image's memory was sampled through the BC1 view: garbage.
// Such a texture gets its own image, filled from its own storage; what it loses is GPU content passing between the two through the memory, which compressed textures
// (never render targets) do not have
static int img_lists(const vka_img *a, VkFormat v) {   // the image's format list takes views in v (img_create)
    return vkfl_has(&a->fl, a->f.vk, v);
}
static int vl_learn(VkFormat a, VkFormat b, uint32_t w, uint32_t h);
static pthread_mutex_t g_vlmu;
static int img_relist(vka_img *im, VkFormat v, VkCommandBuffer cb, int mine);
static int same_place(const vka_img *a, const tex_t *t) {   // one memory and shape, whatever the format
    if (a->mem != t->mem || a->d.target != t->d.target || a->d.width != t->d.width || a->d.height != t->d.height || a->d.depth != t->d.depth || a->d.levels != t->d.levels || a->d.samples != t->d.samples) return 0;
    if ((a->d.flags | t->d.flags) & NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT) {
        if (a->d.flags != t->d.flags || a->d.pkg_layout != t->d.pkg_layout || a->L.size != t->L.size ||
            a->L.tileH != t->L.tileH || a->L.tileD != t->L.tileD) return 0;
    }
    return 1;
}
static int same_texels(const vka_img *a, const vka_fmt *f) { return a->f.kind <= 2 && f->kind <= 2 && a->f.bpb == f->bpb && !compressed(&a->f) && !compressed(f); }   // (formats that can share an image)
static int same_shape(const vka_img *a, const tex_t *t, const vka_fmt *f, int learn) {   // learn = 0: a diagnostic's question (vka_cap_shared), nothing learned or logged
    if (!same_place(a, t)) return 0;
    if (a->f.vk == f->vk) return 1;
    if (!same_texels(a, f)) return 0;
    int lv = img_lists(a, f->vk), lw = img_lists(a, f->view);
    if (lv && lw) return 1;
    if (!learn) return 0;
    pthread_mutex_lock(&g_vlmu);   // (under g_tmu: the order vka_view takes them in)
    uint32_t lw_ = a->rsc ? (uint32_t)a->d.width : a->w, lh_ = a->rsc ? (uint32_t)a->d.height : a->h;   // PEANUTS (350): learned by the texture's size, which a scaled image's (DM_RES_SCALE) is not
    int learned = (!lv && vl_learn(a->f.vk, f->vk, lw_, lh_)) | (!lw && f->view != f->vk && vl_learn(a->f.vk, f->view, lw_, lh_));
    pthread_mutex_unlock(&g_vlmu);
    static struct { VkFormat a, b; } seen[16]; static int ns; int k = 0;   // (under g_tmu)
    while (k < ns && !(seen[k].a == a->f.vk && seen[k].b == f->vk)) k++;
    if (k == ns && ns < 16) { seen[ns].a = a->f.vk; seen[ns++].b = f->vk;
        VLOGQ(tex, "textures of VkFormat %d and %d over the same memory (%ux%u): separate images, the first's format list cannot take the second%s", a->f.vk, f->vk, a->w, a->h,
             learned ? " (learned: images of the first format and this size made from now on, and in the next runs, take it and are shared)" : ""); }
    return 0;
}

// ---------- Learned view formats ----------
// Textures of one memory and shape share one image (same_shape) when the image's format list takes their formats: content passes between them through it, whatever the
// operation (draws, copies, clears, presents, write-back). Images keep Adreno's compression with a short format list (own format, sRGB twin) instead of a bare
// MUTABLE_FORMAT, and an image cannot take a new format once made, so the formats are learned: a texture of another format over the memory (same_shape), or a view asked
// in a format outside the list (vka_view: a texture view's own format), records the pair (image format, other format, size), and every image made from then on with that
// format and size takes the other format in its list (MUTABLE_FORMAT; that image loses UBWC). The pairs are kept in $DM_TEMP/vk_view_formats.txt, so the next run makes
// the image right from its first use. Meanwhile the texture gets its own image (same_shape), and a view keeps the fallback to the image's own format ([RED]) for the life
// of an image made before the pair was learned (its views are in use; replacing it would mean rebinding every view and descriptor); so it stays in a run without DM_TEMP,
// once the table is full (256 pairs) or with 4 formats learned for that image format and size (VL_PER_IMAGE).
// A pair is taken (learned, or read from the file) only when both formats are uncompressed colour formats (kind 0) of one texel size: a format list may hold only formats
// compatible with the image's, and a bad pair in the file (an older build's, a hand edit) would break that rule on every image of its format in every run. The file is
// written whole (a temporary file renamed over it), so a run that ends while writing leaves the old one. DM_VK_VIEW_LEARN=0: nothing learned or read (views in the image's
// own format, as before)
typedef struct { VkFormat a, b; uint32_t w, h; } vlearn;
enum { NVL = 256 };   // (Cyberpunk 2077 filled 64)
static vlearn g_vl[NVL]; static int g_nvl, g_vl_loaded; static char g_vl_path[1024]; static pthread_mutex_t g_vlmu = PTHREAD_MUTEX_INITIALIZER;
enum { VL_PER_IMAGE = VKFL_MAX };   // learned formats one image takes at most (vka_img.fl.x)   // under g_vlmu
static int vl_bytes(VkFormat v) {   // bytes per texel of an uncompressed colour (kind 0..2) format of the textures (an image's own format or its sRGB view format), else 0
    for (int nf = 1; nf < 0x100; nf++) {
        fmt_ent e = fmt_ent_of(nf); int bw = 0, bh = 0, bpb;
        if (e.vk == VK_FORMAT_UNDEFINED || !(e.vk == v || (e.srgb && srgb_twin(e.vk) == v) || raw_unorm_twin(e.vk) == v)) continue;
        return e.kind <= 2 && (bpb = nvn_fmt_bpb(nf, &bw, &bh)) && bw == 1 && bh == 1 ? bpb : 0;
    }
    return 0;
}
static int vl_pair_ok(VkFormat a, VkFormat b) {
    int n = vl_bytes(a);
    // A wide reduction views two 32-bit words as a single atomic texel. R64_UINT is a Vulkan-only view format,
    // so it has no NVN texture entry. Check the current device when loading a pair saved on another driver too.
    if (b == VK_FORMAT_R64_UINT) return V.image_atomic64 && n == 8;
    return n && a != b && n == vl_bytes(b);
}
static void vl_save(void) {   // caller holds g_vlmu
    if (!g_vl_path[0]) return;
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.%d.tmp", g_vl_path, (int)getpid());
    FILE *f = fopen(tmp, "we"); if (!f) { VRED("learned view formats: cannot write %s (errno %d): the pairs learned now are not kept", tmp, errno); return; }
    for (int i = 0; i < g_nvl; i++) fprintf(f, "%u %u %u %u\n", (unsigned)g_vl[i].a, (unsigned)g_vl[i].b, g_vl[i].w, g_vl[i].h);
    int bad = fflush(f) != 0 || ferror(f); bad |= fclose(f) != 0;
    if (bad || rename(tmp, g_vl_path)) { VRED("learned view formats: cannot write %s (errno %d): the pairs learned now are not kept", g_vl_path, errno); unlink(tmp); }
}
static void vl_load(void) {   // caller holds g_vlmu
    if (g_vl_loaded) return; g_vl_loaded = 1;
    const char *t = getenv("DM_TEMP"); if (!t || !*t) return;
    snprintf(g_vl_path, sizeof g_vl_path, "%s/vk_view_formats.txt", t);
    FILE *f = fopen(g_vl_path, "re"); if (!f) return;
    char ln[128]; int dropped = 0;
    while (g_nvl < NVL && fgets(ln, sizeof ln, f)) {
        unsigned a, b, w, h; char more;
        if (sscanf(ln, "%u %u %u %u %c", &a, &b, &w, &h, &more) != 4 || (!w) != (!h) || !vl_pair_ok((VkFormat)a, (VkFormat)b)) { dropped++; continue; }
        int dup = 0, same = 0;
        for (int i = 0; i < g_nvl; i++) { dup |= g_vl[i].a == (VkFormat)a && g_vl[i].b == (VkFormat)b && g_vl[i].w == w && g_vl[i].h == h; same += g_vl[i].a == (VkFormat)a && g_vl[i].w == w && g_vl[i].h == h; }
        if (dup || same >= VL_PER_IMAGE) { dropped++; continue; }
        g_vl[g_nvl++] = (vlearn){(VkFormat)a, (VkFormat)b, w, h};
    }
    fclose(f);
    if (g_nvl || dropped) VLOGQ(tex, "learned view formats %s: %d pairs (images of those formats and sizes take the second format in their format list)%s", g_vl_path, g_nvl,
                               dropped ? "; dropped lines that are not a pair of uncompressed colour formats of one texel size, duplicates and those past 4 for one format and size (the file is written again without them)" : "");
    if (dropped) vl_save();
}
// img: the texture has image intent (NVN_TEXTURE_FLAGS_IMAGE, or bound to an image slot): it also takes the pairs learned from shader-image views, which are kept for every
// size (w = h = 0 in the table). Those come from a texture view in another format of the same texel size that a compute pass binds as a storage image (Ocarina of Time binds
// its RGBA8, R11G11B10 and RGB9E5 targets as r32ui images for atomics and packed writes), and dynamic resolution gives the target a new size every few frames: a pair keyed
// by the size missed at each one, and the pass read and wrote through the target's own format (or nothing)
static int vl_formats(VkFormat a, uint32_t w, uint32_t h, int img, VkFormat *out, int max) {   // caller holds g_vlmu
    int lm = VKA_ENV("DM_VK_VIEW_LEARN", 1);   // (2: the shader-image pairs alone)
    if (!lm) return 0;
    vl_load(); int n = 0;
    for (int i = 0; i < g_nvl && n < max; i++) if (g_vl[i].a == a && ((lm != 2 && g_vl[i].w == w && g_vl[i].h == h) || (img && !g_vl[i].w && !g_vl[i].h))) { int dup = 0; for (int k = 0; k < n; k++) dup |= out[k] == g_vl[i].b; if (!dup) out[n++] = g_vl[i].b; }   // (vl_learn and vl_load keep at most VL_PER_IMAGE a format and size)
    return n;
}
static int vl_learn(VkFormat a, VkFormat b, uint32_t w, uint32_t h) {   // caller holds g_vlmu; 1 = new
    int lm = VKA_ENV("DM_VK_VIEW_LEARN", 1);
    if (!lm || (lm == 2 && (w || h)) || !vl_pair_ok(a, b)) return 0;
    vl_load();
    int same = 0;
    for (int i = 0; i < g_nvl; i++) { if (g_vl[i].a == a && g_vl[i].b == b && g_vl[i].w == w && g_vl[i].h == h) return 0; same += g_vl[i].a == a && g_vl[i].w == w && g_vl[i].h == h; }
    if (g_nvl == NVL || same >= VL_PER_IMAGE) {
        static int nr; if (nr++ < 4) VRED("learned view formats: VkFormat %d as a view of VkFormat %d (%ux%u) not learned: %s", b, a, w, h, same >= VL_PER_IMAGE ? "that image format and size has 4 already" : "the table is full (256 pairs)");
        return 0;
    }
    g_vl[g_nvl++] = (vlearn){a, b, w, h};
    vl_save();
    return 1;
}

static VkImageViewType view_type(int target, uint32_t layers) {
    switch (target) {
    case NVN_TEXTURE_TARGET_1D: return VK_IMAGE_VIEW_TYPE_2D; case NVN_TEXTURE_TARGET_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;   // one-row 2D images (img_create)
    case NVN_TEXTURE_TARGET_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP: return layers >= 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return layers >= 12 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

uint64_t nvn_pool_fin(void);
static int pool_sparse(const void *pool) { int sp = 0; return pool && nvn_pool_live(pool, NULL, &sp) && sp; }
static unsigned pool_flags(const void *pool) { unsigned f = 0; nvn_pool_live(pool, &f, NULL); return f; }
uint64_t nvn_sparse_gen(void); uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);   // hle_nvn.c: sparse virtual pools
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp); void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n);
int nvn_sparse_any(const void *pool, uint64_t a, uint64_t n); int nvn_sparse_mapped(const void *pool, uint64_t a, uint64_t n);
static void upload(vka_img *im, const tex_t *t, VkCommandBuffer cb);
static uint64_t g_rows_up;   // bytes of partial row re-uploads (upload_rows_tracked)

// ---------- Sparse textures: images of their mapped levels ----------
// A sampled texture of a sparse virtual pool holds what the physical pages mapped behind it hold (hle_nvn.c), and games map only part of it: Mario Kart World's 8192x8192 x 68-layer
// ASTC 8x8 arrays (1.45 GB each, 12 levels) have 25 to 130 MB mapped at the title, its levels from 2048 or 1024 texels down; 45 such textures were 8.8 GB uploaded in one frame
// ("Sparse texture arrays made at their full size" in docs/reference/nvn-objects.md). Vulkan's answer, sparse residency, does not fit them on the Adreno 840: its 3 GiB of sparse
// address space is under the 6.8 GB these textures span. So the image holds only the levels where pages are mapped: image level 0 is the texture's finest level with a mapped
// page in any layer (base), the finer ones are left out. A view or a target of a left-out level starts at the image's level 0 (the finest data there is). Sampling with an
// implicit level of detail picks the same texels as with the whole chain (normalized coordinates on an image 2^base times smaller: the level of detail is base lower, which is
// the level the image numbers from 0), except that the levels finer than base read base; an explicit level of detail, a texel fetch with a level or a size query sees the image's
// numbering (open, nvn-objects.md). Each level and layer is uploaded from the page table only when its pages or mappings change, unmapped pages as zero texels; when a finer level
// is mapped the image is made again with it (rebase), and when the finest mapped level becomes two or more levels coarser it is made again without the finer ones, which frees them.
// DM_VK_SPARSE_LEVELS=0 makes every sparse texture at its full size (the earlier behaviour)
static int sparse_sampled(const tex_t *t, const vka_fmt *f) {   // a sparse pool's texture whose content is its storage (storage_mode ST_SPARSE)
    const nvn_texdesc *d = &t->d;
    return t->mem && t->pool && pool_sparse(t->pool) && d->samples <= 1 && f->kind < 3 && d->target != NVN_TEXTURE_TARGET_BUFFER
        && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE));
}
// A sparse pool's SPARSE texture whose content is the GPU's (a render target or shader image: COMPRESSIBLE or IMAGE, which sparse_sampled leaves out): on the Switch only
// its mapped 64 KB pages have memory. Mario Kart World 1.8.0 makes ten of them after its first frames (16384x16384 R8, 8192x8192 RG16 / R16 terrain render targets, kartnative's
// note: 8-26 MB mapped each), 3.4 GB as dense images. A residency image from level 0 (the game renders into it), its tiles bound behind the mapped pages and nothing uploaded (sparse_bind)
static int sparse_gpu(const tex_t *t, const vka_fmt *f) {
    const nvn_texdesc *d = &t->d;
    return t->mem && t->pool && (d->flags & NVN_TEXTURE_FLAGS_SPARSE) && (d->flags & (NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE)) && pool_sparse(t->pool) && d->samples <= 1
        && f->kind < 3 && (d->target == NVN_TEXTURE_TARGET_2D || d->target == NVN_TEXTURE_TARGET_2D_ARRAY) && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET));
}
static int sparse_levels_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_SPARSE_LEVELS"); on = !e || atoi(e) != 0; } return on; }
static void sub_range(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t lv, uint32_t ly, uint64_t *off, uint64_t *len) {   // level lv of layer ly in the storage
    uint32_t n = d->levels ? d->levels : 1;
    uint64_t o = nvn_tex_level_offset(d, lv), e = lv + 1 < n ? nvn_tex_level_offset(d, lv + 1) : L->layer_size;
    *off = (uint64_t)ly * L->layer_size + o; *len = e > o ? e - o : 0;
}
// The finest level with a mapped page in any layer (the image's base); the coarsest level when nothing is mapped. 3D textures keep every level (their depth halves with the level too).
// *vmin: the finest level from which every level of every layer is wholly mapped (the coarsest when none is), where views start (nvn_mtl.m sparse_view: the translator drops
// TEX's level-of-detail clamp and residency predicate, so a game that clamps its samples to the mapped levels would read the unmapped tiles of a partly mapped level as zeros)
static uint32_t sparse_base(const void *pool, const uint8_t *mem, const nvn_texdesc *d, const nvn_texlayout *L, uint32_t *vmin) {
    uint32_t n = d->levels ? d->levels : 1, layers = L->layers ? L->layers : 1, b = n - 1, r = n;
    if (vmin) *vmin = 0;
    if (d->target == NVN_TEXTURE_TARGET_3D || !sparse_levels_on()) return 0;
    for (uint32_t lv = 0; lv + 1 < n && b == n - 1; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) { uint64_t o, l; sub_range(d, L, lv, ly, &o, &l); if (l && nvn_sparse_any(pool, (uint64_t)(uintptr_t)mem + o, l)) { b = lv; break; } }
    for (int full = 1; r > b && full; ) {
        for (uint32_t ly = 0; ly < layers && full; ly++) { uint64_t o, l; sub_range(d, L, r - 1, ly, &o, &l); full = !l || nvn_sparse_mapped(pool, (uint64_t)(uintptr_t)mem + o, l); }
        if (full) r--;
    }
    if (vmin) *vmin = r < n ? r : n - 1;
    return b;
}
// A sparse residency image (vka_sparse.c) instead of a dense one: a sampled sparse pool texture, 2D or 2D array, single-sampled, with NVN tiled levels from base on, whose dense
// image from base would take DM_VK_SPARSE_RES_MB (default 32) or more; or a GPU-written one (sparse_gpu) from level 0. Smaller ones stay dense (the tiles' bookkeeping and binds cost more than they save)
static int res_candidate(const tex_t *t, const vka_fmt *f, uint32_t base) {
    const nvn_texdesc *d = &t->d; uint32_t tw, th, td;
    if (!vks_on() || !(sparse_sampled(t, f) || (base == 0 && sparse_gpu(t, f))) || (d->target != NVN_TEXTURE_TARGET_2D && d->target != NVN_TEXTURE_TARGET_2D_ARRAY) || d->samples > 1) return 0;
    if (nvn_tex_sparse_tiles(d, &tw, &th, &td) <= (int)base || td != 1) return 0;
    uint64_t lo = nvn_tex_level_offset(d, base), ly = t->L.layer_size > lo ? t->L.layer_size - lo : 0;
    return (double)ly * (t->L.layers ? t->L.layers : 1) >= VKA_ENVF("DM_VK_SPARSE_RES_MB", 32.0) * 1048576.0;
}
static vka_img *img_create_(const tex_t *t, const vka_fmt *f, uint32_t base, int res, int *why, uint64_t *need);
// A sparse texture with no residency image (its format has no sparse residency, or the residency image was refused) is a dense image from base: Mario Kart World's 8192x8192 x68
// terrain arrays are 1.45 GB of ASTC 8x8 and 6.08 GB of BC6H each that way, of which the game maps 3-12%. The Adreno 840 gives sparse residency to no block-compressed format
// (probe 2026-11-03: vkGetPhysicalDeviceSparseImageFormatProperties returns no properties for any BC, ETC2 or ASTC format, with any usage, flags or format list; RGBA8 and
// RGBA16F have 128x128 / 128x64 tiles), and an uncompressed residency image would take 16x (ASTC 8x8 to RGBA8) or 8x (BC6H to RGBA16F) the bytes of each mapped tile and more
// sparse address space than the device has (4 GiB). So a dense image of a sparse texture starts at the finest level from base whose levels take at most DM_VK_SPARSE_DENSE_MB
// (default 128; NVN storage bytes, which the Vulkan image's size is close to; 0: no cap): its finer levels are left out and sampled from that level, as for the address space (bfloor). A platform limit, logged
static uint64_t dense_bytes(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t b) {
    uint64_t lo = nvn_tex_level_offset(d, b); return (L->layer_size > lo ? L->layer_size - lo : 0) * (L->layers ? L->layers : 1);
}
static uint32_t dense_floor(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t b) {
    double cap = VKA_ENVF("DM_VK_SPARSE_DENSE_MB", 128.0) * 1048576.0; uint32_t n = d->levels ? d->levels : 1;
    if (cap <= 0 || d->target == NVN_TEXTURE_TARGET_3D || !sparse_levels_on()) return b;
    while (b + 1 < n && (double)dense_bytes(d, L, b) > cap) b++;
    return b;
}
// The residency query with the image's view format list (VkImageFormatListCreateInfo, none for a bare MUTABLE_FORMAT): a driver may refuse sparse residency for a
// list it would make linear, which tile binds cannot address (Turnip before A750: a swapped view format, or R8G8 beside R16; its sparse.patch). Without the Vulkan 1.1
// query, the one without a list
static VkResult res_query(VkFormat fmt, VkImageUsageFlags u, VkImageCreateFlags fl, const VkImageFormatListCreateInfo *fli, VkImageFormatProperties *p) {
    if (!vk.vkGetPhysicalDeviceImageFormatProperties2) return vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, fl, p);
    VkPhysicalDeviceImageFormatInfo2 in = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = fli, .format = fmt, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                           .usage = u, .flags = fl};
    VkImageFormatProperties2 out = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    VkResult r = vk.vkGetPhysicalDeviceImageFormatProperties2(V.pd, &in, &out);
    *p = out.imageFormatProperties; return r;
}
// The image of texture t from level base: a sparse residency image when it is one (res_candidate). One that does not fit the sparse address space starts at a coarser level
// (bfloor: its finer levels are left out, sampled from the coarser one; a platform limit, logged), down to where it is no candidate any more, then dense from there
static vka_img *img_create(const tex_t *t, const vka_fmt *f, uint32_t base) {
    uint32_t b = base; uint64_t need = 0; int wlast = 0;   // (the address space the last finer level asked for and did not get: once that much is free, a finer start is tried again, sparse_refresh)
    for (; res_candidate(t, f, b); b++) {
        int why = 0; vka_img *im = img_create_(t, f, b, 1, &why, &need); wlast = why;
        if (im) {
            im->bfloor = b > base ? b : 0; im->bneed = need;   // (0: nothing left out; a later rebase may go finer)
            if (b > base) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) { char st[256]; vks_stats(st, sizeof st);
                VRED("sparse texture serial %llu %ux%u layers %u format %#x: levels %u-%u left out, the sparse address space is full (%s)", (unsigned long long)t->serial, t->d.width, t->d.height,
                     im->layers, t->d.format, base, b - 1, st); } }
            return im;
        }
        if (why != 1 || !sparse_sampled(t, f)) { b = base; break; }   // refused for another reason (3: the format has no sparse residency at this shape), or a GPU-written one (drawn into at level 0: no coarser start): dense from base
    }
    uint32_t bd = sparse_sampled(t, f) ? dense_floor(&t->d, &t->L, b) : b;   // (at most DM_VK_SPARSE_DENSE_MB from there)
    if (bd > b) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VRED("sparse texture serial %llu %ux%u layers %u format %#x: no residency image; dense from level %u (levels %u-%u left out: %.0f MiB from level %u, %.0f MiB from level %u, DM_VK_SPARSE_DENSE_MB)",
             (unsigned long long)t->serial, t->d.width, t->d.height, t->L.layers, t->d.format, bd, b, bd - 1, dense_bytes(&t->d, &t->L, b) / 1048576.0, b, dense_bytes(&t->d, &t->L, bd) / 1048576.0, bd); }
    int capped = bd > b; b = bd;
    vka_img *im = img_create_(t, f, b, 0, NULL, NULL);
    // dcap only when residency is not to be tried again (a transient refusal, 2, retries it at the next finer start: sparse_refresh does not clamp it)
    if (im) { im->bfloor = b > base ? b : 0; im->bneed = need; im->dcap = (uint8_t)(capped && wlast != 2); }
    if (im && b > base && !capped) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VRED("sparse texture serial %llu %ux%u format %#x: dense from level %u (levels %u-%u left out: the sparse address space is full)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, b, base, b - 1); }
    return im;
}
static VkResult image_create_handle(const vka_img *im, VkImage *out) {
    VkImageFormatListCreateInfo fli = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = im->nvf, .pViewFormats = im->vf};
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = im->nvf ? &fli : NULL, .flags = im->cflags,
        .imageType = im->d.target == NVN_TEXTURE_TARGET_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = im->f.vk, .extent = {im->w, im->h, im->depth},
        .mipLevels = im->levels, .arrayLayers = im->layers, .samples = (VkSampleCountFlagBits)im->samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = im->usage};
    return vk.vkCreateImage(V.dev, &ci, NULL, out);
}
// res: a sparse residency image; *why (with res, on NULL): 1 = the sparse address space is full, 2 = refused otherwise (a dense one may be made), 3 = the format has no sparse
// residency at this shape (a dense one may be made)
static vka_img *img_create_(const tex_t *t, const vka_fmt *f, uint32_t base, int res, int *why, uint64_t *need) {
    const nvn_texdesc *d = &t->d;
    if (d->target == NVN_TEXTURE_TARGET_BUFFER) { VRED_ONCE("texture buffers are not images yet (first: serial %llu)", (unsigned long long)t->serial); return NULL; }
    vka_img *im = calloc(1, sizeof *im);
    im->serial = t->serial; im->mem = t->mem; im->d = *d; im->L = t->L; im->f = *f; im->refs = 1;
    im->last_frame = vka_frame();
    im->last_fence = vka_fence_last();
    int is3d = d->target == NVN_TEXTURE_TARGET_3D, is1d = d->target == NVN_TEXTURE_TARGET_1D || d->target == NVN_TEXTURE_TARGET_1D_ARRAY;
    im->w = d->width ? d->width : 1; im->h = is1d ? 1 : d->height ? d->height : 1; im->depth = is3d ? (d->depth ? d->depth : 1) : 1;
    uint32_t vstride = 0;
    int is_vid = dm_codec_is_video_mem(im->mem, im->L.size, &vstride);
    if (is_vid) {
        im->is_video = 1;
        im->d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
        if (!im->d.stride) im->d.stride = vstride ? vstride : 7680;
        VLOGQ(tex, "video texture serial %llu %ux%u: mem=%p size=%llu is_vid=%d vstride=%u flags=%#x",
             (unsigned long long)im->serial, im->w, im->h, (const void *)im->mem, (unsigned long long)im->L.size, is_vid, im->d.stride, im->d.flags);
    }
    if (t->pool && pool_sparse(t->pool)) im->vpool = t->pool;
    im->pool = t->pool; im->pfin = nvn_pool_fin(); im->pgen = nvn_pool_live(t->pool, NULL, NULL);   // (the count first: a pool event in between is seen at the next check)
    // 1D and 1D-array textures are one-row 2D / 2D-array images, as nvn_mtl.m makes them: the translator declares every such read as a 2D one (no Dim1D in any DKB module),
    // and Vulkan has no 2D view of a 1D image, so a 1D image read as unbound
    im->layers = is3d ? 1 : t->L.layers ? t->L.layers : 1; im->levels = d->levels ? d->levels : 1; im->samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    if (base >= im->levels || is3d) base = 0;
    im->base = base; im->levels -= base; im->w = im->w >> base ? im->w >> base : 1; im->h = im->h >> base ? im->h >> base : 1;
    im->aspect = aspect_of(f->kind);
    if (!res && !is3d && vklr_half_map(VKA_ENV("DM_VK_RAM_SAVER", 0), g_imkind && im->aspect == VK_IMAGE_ASPECT_DEPTH_BIT, im->w, im->h, im->levels, im->layers, im->samples)) {
        im->half = 1; im->w /= 2; im->h /= 2;
        VLOGQ(tex, "texture serial %llu: a %ux%u shadow map at half size (RAM saver Strong)", (unsigned long long)im->serial, d->width, d->height);
    }
    VkFormatFeatureFlags ff = feats(f->vk);
    VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) u |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !compressed(f)) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE)) u |= VK_IMAGE_USAGE_STORAGE_BIT;
    // Views in another format: only an 8-bit / BC / ASTC UNORM image as its sRGB twin (NVN sRGB formats are stored as UNORM, and UNORM textures have sRGB views; the
    // only reinterpretation DKB's level makes). A two-entry format list instead of a bare MUTABLE_FORMAT keeps Adreno's UBWC compression on the image; every other image
    // takes views of its own format only
    // DM_VK_UBWC=0: every colour image MUTABLE_FORMAT without a list, as before (any view format; no UBWC on Adreno)
    int ubwc = VKA_ENV("DM_VK_UBWC", 1);   // live: images made from now on
    VkFormat alt = f->kind == 0 && srgb_twin(f->vk) != f->vk ? srgb_twin(f->vk) :
                   f->kind == 0 && raw_unorm_twin(f->vk) != f->vk ? raw_unorm_twin(f->vk) : VK_FORMAT_UNDEFINED;
    im->fl = (vkfl){0};
    if (ubwc && f->kind <= 2) { VkFormat x[VKFL_MAX]; pthread_mutex_lock(&g_vlmu); im->fl.nx = vl_formats(f->vk, im->w, im->h, (d->flags & NVN_TEXTURE_FLAGS_IMAGE) != 0, x, VL_PER_IMAGE); pthread_mutex_unlock(&g_vlmu); for (int k = 0; k < im->fl.nx; k++) im->fl.x[k] = (uint32_t)x[k]; }   // learned view formats
    if (ubwc) im->fl.alt = (uint32_t)alt; else im->fl.any = f->kind <= 2;
    // ELDEN RING on Turnip with an Adreno 830 (chip 0x44050000) views its RGBA8_UINT images as UNORM and sRGB before its first dynamic resize (Elden Native)
    if (ubwc && f->vk == VK_FORMAT_R8G8B8A8_UINT && !strcmp(DM_GAME_ID, "0400F5802371E000") &&
        VKA_ENV("DM_ER_RGBA8_FMTLIST", V.driver_id == VK_DRIVER_ID_MESA_TURNIP && V.props.deviceID == 0x44050000u)) {
        vkfl_include(&im->fl, (uint32_t)f->vk, VK_FORMAT_R8G8B8A8_UNORM); vkfl_include(&im->fl, (uint32_t)f->vk, VK_FORMAT_R8G8B8A8_SRGB);
    }
    uint32_t fls[2 + VKFL_MAX]; int nfl = ubwc ? vkfl_entries(&im->fl, (uint32_t)f->vk, fls) : 0;   // (own format first, no UNDEFINED entry)
    VkImageCreateFlags fl = nfl || im->fl.any ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    // A texture with image intent whose own format has no storage use (RGB9E5, R11G11B10 on some drivers) but a listed view format has (R32_UINT): storage use through
    // that view (EXTENDED_USAGE); views in formats without it leave storage out (vka_view)
    if (!(u & VK_IMAGE_USAGE_STORAGE_BIT) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE) && ubwc && f->kind <= 2)
        for (int k = 0; k < im->fl.nx; k++) if (feats((VkFormat)im->fl.x[k]) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) { u |= VK_IMAGE_USAGE_STORAGE_BIT; fl |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT; break; }
    if (!res && !is3d && !is1d && im->w == im->h && im->layers >= 6 && im->layers % 6 == 0 && im->samples == 1) fl |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    uint32_t rtw = 0, rth = 0, rtd = 0; int ntl = res ? nvn_tex_sparse_tiles(d, &rtw, &rth, &rtd) : 0;
    if (res) {   // the format takes sparse residency at this shape, with the usage it would have (storage use dropped: sampled sparse textures have none)
        VkImageFormatProperties sp = {0}; uint32_t nsp = 0;
        VkImageCreateFlags sfl = fl | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        int gpu = !sparse_sampled(t, f);   // (sparse_gpu: drawn into, so its attachment and storage use stay, or no residency image)
        if (!gpu) u &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
        VkImageFormatListCreateInfo fli = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = (uint32_t)nfl, .pViewFormats = (const VkFormat *)fls};
        VkResult r1 = res_query(f->vk, u, sfl, nfl ? &fli : NULL, &sp), r2 = r1;
        if (r1 && !gpu) { u &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; r2 = res_query(f->vk, u, sfl, nfl ? &fli : NULL, &sp); }
        if (!r2 && sp.maxArrayLayers >= im->layers && sp.maxMipLevels >= im->levels)
            vk.vkGetPhysicalDeviceSparseImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT, u, VK_IMAGE_TILING_OPTIMAL, &nsp, NULL);
        if (!nsp || ntl <= (int)base) {   // logged once per VkFormat (up to 8 formats), with what refused it
            static _Atomic int seen[8]; int k = 0; for (; k < 8; k++) { int e = 0; if (atomic_compare_exchange_strong(&seen[k], &e, (int)f->vk) || e == (int)f->vk) break; }
            static _Atomic int logged[8]; if (k < 8 && !atomic_exchange(&logged[k], 1))
                VRED("VkFormat %d (serial %llu): no sparse residency at %ux%u x%u levels %u: format query %d/%d (layers %u levels %u), %u sparse format properties, usage %#x, flags %#x%s, NVN tiled levels %d from %u: dense images instead",
                     f->vk, (unsigned long long)t->serial, im->w, im->h, im->layers, im->levels, r1, r2, sp.maxArrayLayers, sp.maxMipLevels, nsp, u, sfl, nfl ? " (format list)" : "", ntl, base);
            *why = 3; free(im); return NULL; }
        fl = sfl;
    }
    // A 3D texture is drawn into slice by slice (NVN render target views of its slices, or all of them layered): 2D / 2D-array views of slices need this (Vulkan 1.1 maintenance1)
    if (is3d && (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) fl |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    // Zero-shared images (below): a large GPU-content image the caller makes (g_zwant: vka_tex_get, its content ST_ZERO) is made to alias the zeroed memory of its create info
    int zs = g_zwant && VKA_ENV("DM_VK_ZSHARE", 1) && vkz_candidate(t->L.size, (uint64_t)(VKA_ENVF("DM_VK_ZSHARE_MB", 4.0) * 1048576.0),
                                                                    vkz_max(f->kind >= 3, V.driver_id == VK_DRIVER_ID_MESA_TURNIP, (int64_t)VKA_ENVF("DM_VK_ZSHARE_MAX_MB", -1.0)), res, im->samples, is3d, compressed(f),
                                                                    (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_DISPLAY)) != 0);
    if (zs) fl |= VK_IMAGE_CREATE_ALIAS_BIT;
    if (g_rswant) { im->w = vkrs_dim(im->w, vka_rs_q); im->h = vkrs_dim(im->h, vka_rs_q); im->rsc = 1; zs = 0; fl &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_ALIAS_BIT; }   // PEANUTS (350): a scaled render target (vka_resscale.inc)
    VkImageType it = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    VkImageFormatProperties ip;
    for (int k = 0; k < 3 && vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, it, VK_IMAGE_TILING_OPTIMAL, u, fl, &ip); k++)
        u &= k == 0 ? ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT : ~(VkImageUsageFlags)(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    im->usage = u; im->cflags = fl; im->nvf = (uint32_t)nfl; memcpy(im->vf, fls, sizeof im->vf);   // (fls: 2 + VKFL_MAX entries, as vf)
    VkResult r = image_create_handle(im, &im->img);
    if (r && res) { VRED_ONCE("sparse residency image of serial %llu: vkCreateImage %d: dense images instead", (unsigned long long)t->serial, r); *why = 2; free(im); return NULL; }
    if (r) { VRED("texture serial %llu %ux%ux%u format %#x (VkFormat %d) levels %u layers %u samples %u: vkCreateImage %d", (unsigned long long)t->serial, im->w, im->h, im->depth, d->format, f->vk, im->levels, im->layers, im->samples, r); free(im); return NULL; }
    VkMemoryRequirements mr; vk.vkGetImageMemoryRequirements(V.dev, im->img, &mr);
    uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (mt == UINT32_MAX) mt = vka_mem_type(mr.memoryTypeBits, 0, 0);
    if (res) {   // no memory of its own: tiles bound as the page table maps them (vks_tile), the rest now (vks_new)
        int ok = mt != UINT32_MAX && mr.alignment && 0x10000 % mr.alignment == 0;
        if (ok && !vks_va_take(mr.size)) { vk.vkDestroyImage(V.dev, im->img, NULL); free(im); *why = 1; *need = mr.size; return NULL; }
        if (ok && !(im->rs = vks_new(im->img, mt, im->w, im->h, im->levels, im->layers, rtw, rth, (uint32_t)ntl - base))) { vks_va_give(mr.size); ok = 0; }
        else if (!ok) VRED_ONCE("sparse residency image of serial %llu: memory alignment %llu, type %u: dense images instead", (unsigned long long)t->serial, (unsigned long long)mr.alignment, mt);
        if (!ok) { vk.vkDestroyImage(V.dev, im->img, NULL); free(im); *why = 2; return NULL; }
        im->va = mr.size; im->rs_tw = rtw; im->rs_th = rth; im->bytes = 0;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) { char st[256]; vks_stats(st, sizeof st);
            VLOGQ(tex, "sparse residency image: serial %llu %ux%u layers %u levels %u+%u format %#x, tiles %ux%u, %u levels by tile, %.0f MiB of address space (%s)", (unsigned long long)t->serial, im->w, im->h,
                 im->layers, base, im->levels, d->format, rtw, rth, vks_tiled(im->rs), mr.size / 1048576.0, st); }
        return im;
    }
    int fresh = 0;
    if (zs && mt != UINT32_MAX) {   // the key: the whole create info (ALIAS_BIT in its flags), the format list, the memory type and requirements (images that may alias consistently)
        struct { VkImageCreateFlags fl; VkFormat f; VkImageType it; uint32_t w, h, dp, lv, ly, sm; VkImageUsageFlags u; uint32_t mt, nfl; VkFormat fls[6]; VkDeviceSize size, al; } k;
        memset(&k, 0, sizeof k);
        k.fl = fl; k.f = f->vk; k.it = it; k.w = im->w; k.h = im->h; k.dp = im->depth; k.lv = im->levels; k.ly = im->layers; k.sm = im->samples; k.u = u; k.mt = mt; k.size = mr.size; k.al = mr.alignment;
        if (nfl) { k.nfl = (uint32_t)nfl; memcpy(k.fls, fls, (size_t)nfl * sizeof *fls); }
        if ((r = vka_imem_bind_zero(im->img, mt, &mr, &k, (uint32_t)sizeof k, &im->m, &fresh))) zs = 0;   // (refused: the image's own memory, as before)
        else if (!im->m.z) zs = 0;   // (the table had no room: the allocation is its own)
    } else zs = 0;
    if (!im->m.dm && (r = vka_imem_bind_kind(im->img, mt, &mr, g_imkind, &im->m))) {   // a run of a shared block, or a dedicated allocation (vka_imgmem.c)
        VRED("texture serial %llu: %llu bytes of image memory not allocated (%d; %.0f MiB in %d images, %llu image allocations, at most %u allocations)", (unsigned long long)t->serial,
             (unsigned long long)mr.size, r, g_img_bytes / 1048576.0, g_nlive, (unsigned long long)vka_imem_allocations(), V.props.limits.maxMemoryAllocationCount);
        vk.vkDestroyImage(V.dev, im->img, NULL); free(im); return NULL;
    }
    if (zs) {   // its bytes are the shared allocation's, counted once (vka_tex_mem)
        im->bytes = 0; if (fresh) vka_mem_grew(mr.size);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)
            VLOGQ(tex, "zero-shared image: texture serial %llu %ux%u layers %u levels %u format %#x flags %#x: %.1f MiB of zeroed memory %s (memory of its own at its first write)", (unsigned long long)t->serial,
                 im->w, im->h, im->layers, im->levels, d->format, d->flags, mr.size / 1048576.0, fresh ? "made for its create info" : "shared with images of the same create info");
    } else { im->bytes = mr.size; g_img_bytes += mr.size; vka_mem_grew(mr.size); }
    g_img_made_n++; g_img_made_b += im->bytes ? im->bytes : fresh ? mr.size : 0;   // (a zero-shared image's bytes are the shared allocation's: counted once, when it is made)
    made_note((uint64_t)(uintptr_t)t->mem, im->w, im->h, im->layers, im->levels, d->format, d->flags, mr.size);
    if (mr.size >= (VkDeviceSize)(VKA_ENVF("DM_VK_BIGIMG_MB", 64.0) * 1048576.0)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)   // large images, for memory walls
        VLOGQ(tex, "large image: texture serial %llu %ux%ux%u layers %u levels %u (base %u) samples %u format %#x target %d flags %#x: %.1f MiB of image memory (storage %.1f MiB at %p, pool flags %#x)",
             (unsigned long long)t->serial, im->w, im->h, im->depth, im->layers, im->levels, im->base, im->samples, t->d.format, t->d.target, t->d.flags, mr.size / 1048576.0,
             t->L.size / 1048576.0, (void *)t->mem, pool_flags(t->pool)); }
    { VkBuffer sb; VkDeviceSize so;   // could the image be bound on its storage's own pool memory (HANDOFF "pool-aliased images")? Measured only (vka_tex_alias_stats)
      im->pool_fit = t->mem && V.guest_type < 32 && (mr.memoryTypeBits >> V.guest_type & 1) && mr.size <= t->L.size && vka_addr((uintptr_t)t->mem, t->L.size ? t->L.size : 1, &sb, &so, NULL)
                     && mr.alignment && so % mr.alignment == 0; }
    if ((u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && im->w >= 1024 && im->levels == 1 && im->layers == 1) { static int n; if (n++ < 6)   // UBWC shows as room for its metadata
        VLOGQ(tex, "target %ux%u VkFormat %d%s: %llu bytes (%.2f a texel)", im->w, im->h, f->vk, nfl ? " (format list)" : fl ? " (mutable)" : "", (unsigned long long)mr.size, (double)mr.size / ((double)im->w * im->h)); }
    return im;
}

// Where a new image's content comes from (nvn_mtl.m tex_mtl_, tex_from_storage, tex_cpu_content, tex_init_fill, tex_linear). On the Switch a texture is its storage: the GPU reads
// what the pool holds, whoever wrote it. The replay keeps images in memory of their own, so content the CPU put into the storage is copied in:
//   ST_TRACK: uploaded now and again whenever the CPU writes its pages (write-protected after each upload, nvn_dirty.c; vka_tex_prepare re-uploads at the next submission):
//     a packaged layout (BNTX assets: the game loads the file into the pool and sets the layout; only compressed formats used to be uploaded, so every uncompressed asset
//     texture, font sheets among them, read zeros: Donkey Kong Bananza's menus had their panels but no text), CPU-written ones (WriteTexels, packaged data), linear textures in a
//     pool the CPU can write (Metal makes those on the pool buffer itself: SMBW's glyph cache, rasterized into an R8 linear texture by the CPU), and block-compressed textures
//     whose storage holds data at their first use (the GPU cannot render into them)
//   ST_FILL: uploaded once: what a CPU_NO_ACCESS or CPU_UNCACHED pool, or a range the CPU flushed before the first use, holds (the CPU cannot or did not say it would write it again)
//   ST_ZERO: GPU content (render targets, copy destinations): cleared
// The GPU writing an image (gpu_owned) ends its tracking, as on Metal: its content is the GPU's from then on. DM_VK_TEX_TRACK=0 uploads ST_TRACK textures once (no write protection)
enum { ST_ZERO, ST_FILL, ST_TRACK, ST_SPARSE };
// DM_VK_ID_LOG=<first ID> with DM_VK_ID_LOG_N=<count, default 16> (diagnostic, live, 0 = off): `id log:` lines for the texture IDs first .. first + count - 1: each
// registration (serial, shape, storage), each pool-slot write (why, and the view it got), and for the serials registered under them the image's first content
// (storage_mode) and its first GPU write. Tells whether a frame that read 0 through such a slot had the null view or an image whose content came later
// (docs/reference/rendering.md "Textures read only through the pool were never made", Open). The last 64 such serials are watched
static _Atomic uint64_t g_idlog_ser[64]; static _Atomic unsigned g_idlog_k;
static int idlog_id(int id) { int a = VKA_ENV("DM_VK_ID_LOG", 0); return a > 0 && id >= a && id < a + VKA_ENV("DM_VK_ID_LOG_N", 16); }
static void idlog_watch(uint64_t serial) { atomic_store(&g_idlog_ser[atomic_fetch_add(&g_idlog_k, 1) & 63], serial); }
static int idlog_serial(uint64_t serial) {
    if (!serial || VKA_ENV("DM_VK_ID_LOG", 0) <= 0) return 0;
    for (int i = 0; i < 64; i++) if (atomic_load(&g_idlog_ser[i]) == serial) return 1;
    return 0;
}
int nvn_flushed(const void *p, uint64_t n);   // hle_nvn.c
static int mem_any(const uint8_t *p, uint64_t n) { uint64_t i = 0, v; for (; i + 8 <= n; i += 8) { memcpy(&v, p + i, 8); if (v) return 1; } for (; i < n; i++) if (p[i]) return 1; return 0; }
static uint64_t g_st_up[4], g_reup;
// Time and bytes of uploads from guest memory (deswizzle / row copy into scratch and the copy commands), on the replay thread: the [longframe] line's "texture uploads ... MB / ms"
// (hle_nvn.c mtl_upload_ns_take, mtl_upload_bytes; stubs that said 0 until 2026-11-03)
static _Atomic uint64_t g_up_ns, g_up_bytes;
uint64_t mtl_upload_ns_take(void) { return atomic_exchange(&g_up_ns, 0); }
uint64_t mtl_upload_bytes(void) { return atomic_load(&g_up_bytes); }
// New images (vka_tex_get: the search for one to share, the cache's prune, the image, its memory and its first content, the uploads above included), cumulative: the
// [longframe] line's "new images" (vka_perf.c mtl_frame_extra), which tells a frame of many first texture uses from one of slow uploads
static _Atomic uint64_t g_new_ns, g_new_n;
void vka_tex_new_stats(uint64_t *n, uint64_t *ns) { *n = atomic_load_explicit(&g_new_n, memory_order_relaxed); *ns = atomic_load_explicit(&g_new_ns, memory_order_relaxed); }
// That time split, and the major page faults the thread took in it (2026-11-24): the cache's prune, the storage scan that picks the image's mode (first_mode: the first
// read of the texture's bytes, so a file-backed or swapped pool's pages come back here), the image and its memory (img_create); the rest is the first content. In a play
// session of Ocarina of Time on the AYN Thor the copies were 3.7 ms of the 34 ms nine new images took, and 102 of 170 ms in a frame of 517: which part the rest was the
// line could not say. The faults are this thread's own (getrusage RUSAGE_THREAD), where the [longframe] line's "page faults" are the process's
static _Atomic uint64_t g_new_prune_ns, g_new_scan_ns, g_new_img_ns, g_new_maj;
void vka_tex_new_split(uint64_t out[4]) {
    out[0] = atomic_load_explicit(&g_new_prune_ns, memory_order_relaxed); out[1] = atomic_load_explicit(&g_new_scan_ns, memory_order_relaxed);
    out[2] = atomic_load_explicit(&g_new_img_ns, memory_order_relaxed); out[3] = atomic_load_explicit(&g_new_maj, memory_order_relaxed);
}
static inline uint64_t thr_majflt(void) { struct rusage u; return getrusage(RUSAGE_THREAD, &u) ? 0 : (uint64_t)u.ru_majflt; }
static inline uint64_t thr_minflt(void) { struct rusage u; return getrusage(RUSAGE_THREAD, &u) ? 0 : (uint64_t)u.ru_minflt; }
static _Atomic uint64_t g_new_min;   // the replay thread's minor faults in new images' time (first touches: staging, file-backed storage mapped again)
// Only during first content in a grouped draw. The storage scan can be the first read, or, when it
// needs no bytes, the early edge hash or the upload. All three run under g_tmu.
static _Thread_local int g_group;
static struct { _Atomic int active; int slot; uint64_t first, ns, maj, min; } g_touch;
// Upload helpers only need the flag to count their own faults. The other fields stay under g_tmu.
static inline int touch_active(void) { return atomic_load_explicit(&g_touch.active, memory_order_relaxed); }
static void first_read(void) { if (touch_active() && !g_touch.first) g_touch.first = now_ns(); }
// Replay-thread faults in the storage scan and first content, excluding image creation between them.
static void touch_faults(int begin) {
    static struct rusage a;
    static int ok;
    if (begin) { ok = !getrusage(RUSAGE_THREAD, &a); return; }
    struct rusage b;
    if (ok && !getrusage(RUSAGE_THREAD, &b)) {
        g_touch.maj += b.ru_majflt - a.ru_majflt;
        g_touch.min += b.ru_minflt - a.ru_minflt;
    }
}
// The guest can unmap storage while replay probes it. Only a private copy can be scanned in place.
static int mem_any_mapped(const uint8_t *c, const tex_t *t) {
    first_read();
    if (c != t->mem) return mem_any(c, t->L.size);
    static uint8_t buf[128 * 1024];   // storage_mode holds g_tmu
    for (size_t off = 0; off < t->L.size; ) {
        size_t len = t->L.size - off;
        size_t chunk = off ? sizeof buf : 4096;   // a nonzero first page ends the scan
        if (len > chunk) len = chunk;
        dm_guest_read_mapped(buf, (uintptr_t)c + off, len);
        if (mem_any(buf, len)) return 1;
        off += len;
    }
    return 0;
}
// Switch 2 (NVN2) memory is coherent: the driver's FlushMappedRange / FlushTexels are bare returns, so the GPU reads what the CPU stored, flushed or not. A texture whose first
// use is a sample (a texture ID written into the sampled table: write_tex / id_view, g_first_sampled) that the GPU has not written holds what its storage holds, whatever its
// format. So on NVN2 an uncompressed texture in a pool the CPU can write is taken from its storage (tracked: re-uploaded when the CPU writes its pages, flushed or uncached pools
// too) when its first use is a sample, unless an image the GPU drew into already lies over the same storage (a render target sampled through another texture object keeps the GPU's
// content; one drawn only later is not seen here, and its draw ends the tracking: gpu_owned). Storage still all zero is tracked too: a later texture object of the same shape over a
// reused slot shares this image (same_shape) and never has a first use of its own, so the CPU's later fill must reach it through the tracking. The sampled table's descriptors are
// written for every dirty registered ID at each submission (vka_tex_prepare → write_tex), so a render target registered for sampling counts as sampled first when its draw comes later:
// its stale storage is uploaded (what the Switch shows too) until its first draw makes it GPU content.
// Mario Kart World stores its terrain tiles (260x260 R16 height, RG8 material, RGBA8 and R11G11B10F colour, 68x68 RGBA16; MINIMAL_LAYOUT, one CPU_CACHED | GPU_CACHED pool,
// flags 0x24) into reused slots before nvnTextureInitialize and never flushes them: as zero images its ground beside the roads came out flat and untextured. A texture first used
// as an attachment, a copy destination or a shader image stays GPU content. The rule and the finding follow kartnative (pahorema/kartnative, MIT: "Switch 2: uncompressed storage
// the CPU wrote before a texture's first sample", nvn_mtl.m tex_cpu_content). DM_VK_STORAGE_FIRST_USE=0 turns it off (to measure it)
static _Thread_local int g_first_sampled;
static int img_pool_dead(vka_img *im);
static int gpu_image_over(const uint8_t *mem) {   // caller holds g_tmu; images of finalized pools do not count (a new pool may lie at the same address)
    int k; for (vka_img *im = mem ? live_first(mem, &k) : NULL; im; im = live_next(im, mem, &k)) if (im->mem == mem && im->gpu_owned && !img_pool_dead(im)) return 1;
    return 0;
}
static int nvn2_sampled_content(const tex_t *t, const vka_fmt *f, unsigned pf, int sampled) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_STORAGE_FIRST_USE", 1) != 0 && vka_nvn2();   // (vka_nvn2: captures too)
    const nvn_texdesc *d = &t->d;
    if (!on || !sampled || !t->pool || t->has_layout || compressed(f) || f->kind >= 3) return 0;
    if (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    if (d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) return 0;
    return !gpu_image_over(t->mem);
}
static uint64_t g_nvn2_first[2];   // textures taken from their storage at a first sample (nvn2_sampled_content): [0] with data, [1] storage all zero (tracked from zeros)
static int storage_mode(const tex_t *t, const uint8_t *c, const vka_fmt *f, int cpuw, int sampled) {   // c: the storage's content as the GPU will see it (t->mem or gw_content's copy)
    const nvn_texdesc *d = &t->d;
    if (!t->mem || d->samples > 1 || f->kind >= 3 || d->target == NVN_TEXTURE_TARGET_BUFFER) return ST_ZERO;
    // A sparse virtual pool's texture (nvn_mtl.m tex_from_storage): a sampled one holds what the CPU wrote into the physical pages mapped behind it (streamed textures), read
    // through the page table and uploaded again when its mappings or those pages change (ST_SPARSE); render targets and images are GPU content. Its address is reserved, inaccessible
    // memory where nothing is mapped (no host alias on Android), so mem_any and the other checks below must not read it
    int sp = 0; unsigned pf = 0; if (t->pool && !nvn_pool_live(t->pool, &pf, &sp)) return ST_ZERO;   // a finalized pool: its memory may be unmapped (treg_dead)
    if (sp) return sparse_sampled(t, f) ? ST_SPARSE : ST_ZERO;
    int linear = (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0, comp = compressed(f);
    int is_vid = t->mem && dm_codec_is_video_mem(t->mem, t->L.size, NULL);
    int want = ST_ZERO;
    if (cpuw || t->has_layout) want = ST_TRACK;
    else if (linear && t->pool) want = ST_TRACK;
    else if (is_vid) want = ST_TRACK;
    else if (comp && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE)) && mem_any_mapped(c, t)) want = ST_TRACK;
    // A partial first render must preserve the other texels and levels for a later buffer copy.
    else if (d->flags == NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT && d->levels > 1 && d->target == NVN_TEXTURE_TARGET_2D &&
             d->levels <= 16 && (f->bpb == 1 || f->bpb == 2 || f->bpb == 4) &&
             t->L.size <= VKTL_PARK_ONCE_MAX && !d->pkg_layout && !t->L.tileH && !t->L.tileD &&
             (pf & NVN_MEMORY_POOL_FLAGS_CPU_CACHED) && nvn2_sampled_content(t, f, pf, 1)) want = ST_TRACK;
    else if (nvn2_sampled_content(t, f, pf, sampled)) {
        want = ST_TRACK;
        if (LOG_ON(tex) && g_nvn2_first[0] < 4) {
            int any = mem_any_mapped(c, t); uint64_t k = g_nvn2_first[!any]++;
            if (any) VLOGQ(tex, "texture serial %llu %ux%ux%u format %#x pool flags %#x: written by the CPU before its first use, a sample (NVN2): uploaded from its storage, re-uploaded when it changes (%llu so far, %llu more with empty storage)",
                               (unsigned long long)t->serial, d->width, d->height, d->depth, d->format, pf, (unsigned long long)k + 1, (unsigned long long)g_nvn2_first[1]);
        }
    }
    // Profile tex_dirty_upload (upstream Banana Native #549): hle_nvn.c no longer protects a texture's pages at nvnTextureInitialize on Android, so a sampled texture
    // whose storage holds nothing yet is tracked from this first use, and what the CPU writes afterwards is uploaded (before, nvn_ft_poll found it). The guards are
    // those of nvn2_sampled_content and ft_add, which the merged change left out (its review): a texture in a pool (without one pf says nothing, and ft_add never
    // registered it), not linear, and no GPU-written image over its storage (a render target or copy destination sampled through another texture: its storage is
    // stale, and an upload would replace what the GPU drew). A compressed texture stays in: with empty storage it is uploaded from its (zero) storage either way
    // (vka_tex_new, Vulkan cannot clear it), a GPU copy into it ends its tracking (gpu_owned), and left out, a CPU fill after its first sample would never be seen
    else if (DM_GAME_TEX_DIRTY_UPLOAD && sampled && t->pool && !linear && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE))
             && !(pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) && !gpu_image_over(t->mem)) want = ST_TRACK;
    else if (!(d->flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) && t->pool && ((pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) || nvn_flushed(t->mem, t->L.size))
             && mem_any_mapped(c, t)) want = ST_FILL;
    // No later CPU writes to follow: a pool the CPU cannot access, a virtual pool (its pages are not the storage's), storage outside every tracked pool, or tracking off
    int trk = VKA_ENV("DM_VK_TEX_TRACK", 1) != 0;   // live: textures made from now on
    if (want == ST_TRACK && !is_vid && (!trk || (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) || !nvn_dirty_span(t->mem, t->L.size))) want = ST_FILL;
    // Diagnostic DM_VK_ZEROLOG=<n>: the first n textures made as zero images whose storage holds data (virtual pools left out: their range may be reserved, inaccessible memory) (what they are, and whether their first use was a sample)
    { int zl = VKA_ENV("DM_VK_ZEROLOG", 0); static _Atomic int nz;
      if (zl > 0 && want == ST_ZERO && !(pf & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && atomic_load(&nz) < zl && mem_any_mapped(c, t) && atomic_fetch_add(&nz, 1) < zl)
          VLOG("zero image over data: serial %llu %ux%ux%u levels %u format %#x target %d flags %#x pool flags %#x layout %d sampled %d cpuw %d gpu over %d",
               (unsigned long long)t->serial, d->width, d->height, d->depth, d->levels, d->format, d->target, d->flags, pf, t->has_layout, sampled, cpuw, gpu_image_over(t->mem)); }
    return want;
}
static uint64_t mem_hash(const uint8_t *p, uint64_t n) { uint64_t h = 1469598103934665603ull, v; uint64_t i = 0; for (; i + 8 <= n; i += 8) { memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; } for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
// GPU writes into guest memory. On the Switch a texture is its storage, so a copy, fill or inline update into that memory (or a shader's store into a storage buffer over it)
// changes what the texture reads from then on, in GPU order. Here a texture is an image of its own, which the CPU uploads from the storage when the replay records its first use
// (or again after a CPU write the dirty tracker saw). A GPU write is not a CPU write: it does not fault, and the CPU sees its bytes only when the submission holding it completes.
// Donkey Kong Bananza streams textures that way (a buffer copy into the pool, then the first draw with the texture, in the same submission): the image got the bytes the storage held
// before the copy (an earlier texture's or zeros; ASTC blocks of another block size or all zero decode to NaN on the Adreno 840, so its lamps, rocks and signs rendered as black
// cores with white bloom), and kept them, since no fault ever came. So each GPU write is kept here, in recording order (seq), with its submission's fence:
//   - an upload reads the storage as the GPU will see it at that point: the copies, fills and inline updates not yet done are applied over a copy of the storage (gw_content);
//   - once a write's fence is done, the images over its range whose upload did not include it (gw_seen) are uploaded again (vka_tex_prepare): writes whose bytes the host cannot
//     know at recording (shader stores, texture → buffer copies), and images first used before the write
// Images whose content is the GPU's (gpu_owned: render targets, copy destinations) keep it, as for CPU writes
enum { GW_COPY, GW_FILL, GW_UPDATE, GW_OPAQUE };
typedef struct { uint64_t lo, hi, src, seq, fence; uint32_t kind, value; uint8_t *data;
                 uint8_t guess;   // the range is a guess: a storage buffer whose size the game does not say (vka_tex_gw_guess)
#ifdef NX_VK_MALI
                 uint8_t back;   // Cherry Mali flavor: its bytes were copied from the shadow buffer into guest memory (vka_tex_mali_landed)
#endif
               } gw_t;
static gw_t *g_gw; static int g_ngw, g_gwcap; static uint64_t g_gwseq = 1, g_gw_over, g_gw_late, g_gw_guess;
// Banana #1089 (after Peanuts 9909a8f): the candidates for the ordered pending-write walks of gw_content and gw_overlay, from an address index over the log's stable
// prefix (vka_spanix.h, the S1 copy). Caller holds g_tmu. The walks keep their order and their filters; only entries the index proves outside [lo, hi) are skipped
#include "vka_spanix.h"
enum { GW_MOVABLE = 16 };   // gw_add moves duplicate writes within this tail, which is never indexed
typedef struct { vksx spans; uint64_t *bits; int indexed, capacity, scans, active; } gw_index;
static gw_index g_gwix = {.spans = {.shift = 12, .max_cells = 64}};
static inline void gw_index_reset(gw_index *ix) {
    if (ix->indexed) vksx_clear(&ix->spans);
    ix->active = ix->indexed = ix->scans = 0;
}
// Small and rarely scanned logs, and broad queries, walk the array as before. The prefix is append-only until compaction (vka_tex_prepare resets the index)
static inline int gw_first(gw_index *ix, const gw_t *log, int count, uint64_t lo, uint64_t hi) {
    ix->active = 0;
    if (count < 128 || hi <= lo || ((hi - 1) >> ix->spans.shift) - (lo >> ix->spans.shift) >= (uint64_t)count / 4) return 0;
    if (ix->scans < 16) { ix->scans++; return 0; }
    int end = count - GW_MOVABLE;
    if (end > ix->capacity) {
        size_t words = ((size_t)end + 63) / 64;
        uint64_t *bits = realloc(ix->bits, words * sizeof *bits);
        if (!bits) { gw_index_reset(ix); return 0; }
        ix->bits = bits; ix->capacity = (int)(words * 64);
    }
    while (ix->indexed < end) { int i = ix->indexed++; vksx_insert(&ix->spans, (uint32_t)i, log[i].lo, log[i].hi); }
    if (ix->spans.all || ix->spans.nwide >= (uint32_t)end / 4) return 0;
    vksx_query(&ix->spans, lo, hi, (uint32_t)end, ix->bits);
    ix->active = end;
    int i = vksx_next(ix->bits, end, 0);
    return i < 0 ? end : i;
}
static inline int gw_next(const gw_index *ix, int i) {   // the tail from active on is always walked
    if (++i >= ix->active) return i;
    int next = vksx_next(ix->bits, ix->active, i);
    return next < 0 ? ix->active : next;
}
#ifdef NX_VK_MALI
// Cherry Mali flavor: after a wait the game reads what the GPU wrote (queries, compute results, readbacks), so the done writes are copied back now, each once;
// vka_tex_prepare drops them later as before
void vka_tex_mali_landed(void) {
    if (!VKA_MALI_ON) return;
    pthread_mutex_lock(&g_tmu);
    uint64_t done = vka_done();
    for (int i = 0; i < g_ngw; i++) { gw_t *w = &g_gw[i]; if (w->fence && w->fence <= done && !w->back) { w->back = 1; vka_mali_from_gpu(w->lo, w->hi - w->lo); } }
    pthread_mutex_unlock(&g_tmu);
}
#else
void vka_tex_mali_landed(void) {}
#endif
static _Atomic uint64_t g_ub_write_epoch;
uint64_t vka_ub_write_epoch(void) { return atomic_load_explicit(&g_ub_write_epoch, memory_order_acquire); }
static void gw_add_as(int kind, uint64_t dst, uint64_t n, uint64_t src, uint32_t value, const void *data, int guess) {
    if (!n) return;
    vka_tbuf_wrote(dst, n);   // (images of buffer textures over it are copied again at their next use)
    pthread_mutex_lock(&g_tmu);
    if (vka_grid_enabled && kind==GW_COPY) grid_copy(src,dst,n,data!=NULL);
    if (kind != GW_UPDATE && (V.ub_join || V.ub_shadows)) atomic_fetch_add_explicit(&g_ub_write_epoch, 1, memory_order_release);
    if (g_ngw == g_gwcap) { g_gwcap = g_gwcap ? 2 * g_gwcap : 256; g_gw = realloc(g_gw, (size_t)g_gwcap * sizeof *g_gw); }
    if (kind == GW_OPAQUE)   // the same range again in this submission (a storage buffer bound by draw after draw): one entry, at the newest place
        for (int i = g_ngw - 1; i >= 0 && i >= g_ngw - GW_MOVABLE && !g_gw[i].fence; i--) {
            if (g_gw[i].kind == GW_COPY) break;   // the copy may need the earlier store at its original position
            if (g_gw[i].kind != GW_OPAQUE || g_gw[i].lo != dst || g_gw[i].hi != dst + n) continue;
            gw_t w = g_gw[i]; memmove(&g_gw[i], &g_gw[i + 1], (size_t)(g_ngw - 1 - i) * sizeof *g_gw); w.seq = g_gwseq++; w.guess &= (uint8_t)guess; g_gw[g_ngw - 1] = w; pthread_mutex_unlock(&g_tmu); return; }
    if (kind == GW_UPDATE)   // the same inline update range again in this submission (Splatoon Raiders' 1,550 occlusion queries: 11,010 updates to 7 ranges): overwrite in place
        for (int i = g_ngw - 1; i >= 0 && i >= g_ngw - GW_MOVABLE && !g_gw[i].fence; i--) {
            if (g_gw[i].kind == GW_COPY) break;
            if (g_gw[i].kind == GW_UPDATE && g_gw[i].lo == dst && g_gw[i].hi == dst + n && g_gw[i].data) {
                memcpy(g_gw[i].data, data, (size_t)n);
                gw_t w = g_gw[i]; memmove(&g_gw[i], &g_gw[i + 1], (size_t)(g_ngw - 1 - i) * sizeof *g_gw); w.seq = g_gwseq++; g_gw[g_ngw - 1] = w;
                pthread_mutex_unlock(&g_tmu); return;
            }
            if (g_gw[i].lo < dst + n && dst < g_gw[i].hi) break;
        }
    uint8_t *cp = kind == GW_COPY ? (uint8_t *)data : NULL;   // an optional snapshot owned by the copy, freed with the write
    if (kind == GW_UPDATE && (cp = malloc(n))) memcpy(cp, data, n); else if (kind == GW_UPDATE) kind = GW_OPAQUE;
    g_gw[g_ngw++] = (gw_t){.lo = dst, .hi = dst + n, .src = src, .seq = g_gwseq++, .kind = (uint32_t)kind, .value = value, .data = cp, .guess = (uint8_t)guess};
    pthread_mutex_unlock(&g_tmu);
}
static void gw_add(int kind, uint64_t dst, uint64_t n, uint64_t src, uint32_t value, const void *data) { gw_add_as(kind, dst, n, src, value, data, 0); }
static int mip_moves;   // exact copies with a linear scratch snapshot in this submission (g_tmu)
void vka_tex_gw_fill(uint64_t dst, uint64_t n, uint32_t value) { gw_add(GW_FILL, dst, n, 0, value, NULL); }
void vka_tex_gw_update(uint64_t dst, uint64_t n, const void *data) { gw_add(GW_UPDATE, dst, n, 0, 0, data); }
void vka_tex_gw_opaque(uint64_t dst, uint64_t n) { gw_add(GW_OPAQUE, dst, n, 0, 0, NULL); }
// A storage buffer the game gives only as an address (the binding runs to the end of what is mapped, up to 128 MiB): where in the range the shader stores is not known.
// Everything but the sparse textures takes it as a store over all of it; see sp_gpu_landed's caller for those
void vka_tex_gw_guess(uint64_t dst, uint64_t n) { gw_add_as(GW_OPAQUE, dst, n, 0, 0, NULL, 1); }
// Each draw writes its own log. The bitmap writer uses an ordinary load before
// its atomic OR, and the older page hash can fill. Recycle logs on completion,
// growing to the game's high-water mark. Logs using the same table while recording
// share the immutable guest ranges needed to decode their bits after the fence.
typedef struct {
    const uint8_t *table;
    int count;
    size_t refs;
    uint64_t ranges[][2];
} gml_table;
typedef struct gml_log {
    struct gml_log *next;
    vka_span s;
    uint64_t fence;
    uint64_t reuse_after; // A later submission may also read this bitmap. Decode stores at the original fence.
    unsigned differs;
    gml_table *map;
} gml_log;
static gml_log *g_gml_pending, *g_gml_free[2];  // free lists by log size
static uint64_t g_gml_pages, g_gml_full, g_gml_none;
int vka_tex_gml_take(VkDescriptorBufferInfo *bi, const uint8_t *table, int count) {
    unsigned differs = vka_shader_lib_differs();
    uint32_t n = vka_gml_bytes(differs);
    int pages = (differs & VKA_ABI_LOG_PAGES) != 0;
    pthread_mutex_lock(&g_tmu);
    gml_log **slot = &g_gml_free[pages];
    if (*slot && (*slot)->reuse_after) {
        uint64_t done = vka_done();
        while (*slot && (*slot)->reuse_after > done) slot = &(*slot)->next;
    }
    gml_log *log = *slot;
    if (!log) {
        log = calloc(1, sizeof *log);
        if (!log) goto no_memory;
        if (!vka_static(n, V.sb_align, &log->s)) { free(log); goto no_memory; }
        *slot = log;
    }
    gml_table *map = NULL;
    if (!pages) {
        if (g_gml_pending && !g_gml_pending->fence) map = g_gml_pending->map;
        if (!map || map->table != table) {
            map = malloc(sizeof *map + (size_t)count * sizeof map->ranges[0]);
            if (!map) goto no_memory;
            map->table = table;
            map->count = count;
            map->refs = 0;
            for (int i = 0; i < count; i++)
                memcpy(map->ranges[i], table + (size_t)(i + 1) * DMSH_GMEM_MAP_ENTRY, sizeof map->ranges[i]);
        }
        map->refs++;
    }
    log->map = map;
    log->fence = 0;
    log->reuse_after = 0;
    log->differs = differs;
    memset(log->s.ptr, 0, n);
    *slot = log->next;
    log->next = g_gml_pending;
    g_gml_pending = log;
    *bi = (VkDescriptorBufferInfo){log->s.buf, log->s.off, n};
    pthread_mutex_unlock(&g_tmu);
    return 1;
no_memory:
    g_gml_none++;
    pthread_mutex_unlock(&g_tmu);
    VRED_ONCE("no memory for a raw global memory write log: its stores are not followed into textures");
    return 0;
}
static int img_by_mem(const void *a, const void *b) { uintptr_t x = (uintptr_t)(*(vka_img *const *)a)->mem, y = (uintptr_t)(*(vka_img *const *)b)->mem; return x < y ? -1 : x > y; }
static void gw_grow(void) { if (g_ngw == g_gwcap) { g_gwcap = g_gwcap ? 2 * g_gwcap : 256; g_gw = realloc(g_gw, (size_t)g_gwcap * sizeof *g_gw); } }
static void gml_entry(void *arg, int k) {
    const gml_log *log = arg;
    if (k - 1 >= log->map->count) return;
    uint64_t a = log->map->ranges[k - 1][0], b = log->map->ranges[k - 1][1];
    for (int j = g_ngw - 1; j >= 0 && j >= g_ngw - 32; j--)
        if (g_gw[j].kind == GW_OPAQUE && !g_gw[j].value && g_gw[j].fence == log->fence && g_gw[j].lo <= a && g_gw[j].hi >= b) return;
    gw_grow(); g_gw[g_ngw++] = (gw_t){a, b, 0, g_gwseq++, log->fence, GW_OPAQUE, 0, NULL}; g_gml_pages += (b - a) >> 12;
}
static void gml_page(void *arg, uint64_t a) {   // the page-hash set of an older ABI: the 4 KiB page at a was written
    const gml_log *log = arg;
    gw_grow(); g_gw[g_ngw++] = (gw_t){a, a + 4096, 0, g_gwseq++, log->fence, GW_OPAQUE, 0, NULL}; g_gml_pages++;
}
static void gml_poll(void) {   // caller holds g_tmu
    uint64_t done = vka_done();
    if (!g_gml_pending) return;
    int track = V.ub_join || V.ub_shadows;
    int before = track ? g_ngw : 0;
    gml_log **link = &g_gml_pending;
    while (*link) {
        gml_log *log = *link;
        if (!log->fence || log->fence > done) { link = &log->next; continue; }
        int full = vka_gml_walk((const uint32_t *)log->s.ptr, log->differs, gml_entry, gml_page, log); g_gml_full += full;
        if (full) VRED_ONCE("a raw global memory write log ran out of slots: some stores are not followed into textures");
        *link = log->next;
        if (log->map && !--log->map->refs) free(log->map);
        log->map = NULL;
        int pages = (log->differs & VKA_ABI_LOG_PAGES) != 0;
        log->next = g_gml_free[pages];
        g_gml_free[pages] = log;
    }
    if (track && g_ngw != before) atomic_fetch_add_explicit(&g_ub_write_epoch, 1, memory_order_release);
}
// DM_VK_NANSCAN storage watch: the first 64 bytes of every tracked texture's storage, checked at each submission; a change the dirty tracker did not see (no CPU fault) is logged
// with the compute shaders the submissions since its upload dispatched (a GPU writer)
enum { WD_N = 4096 }; static struct { uint64_t fence, key; } g_wd[WD_N]; static uint64_t g_nwd;
void vka_tex_watch_dispatch(uint64_t key) {
    uint64_t f = vka_fence_last() + 1;
    for (uint64_t i = g_nwd > 64 ? g_nwd - 64 : 0; i < g_nwd; i++) if (g_wd[i % WD_N].fence == f && g_wd[i % WD_N].key == key) return;
    g_wd[g_nwd % WD_N].fence = f; g_wd[g_nwd % WD_N].key = key; g_nwd++;
}
uint64_t vka_frame(void);
// The GPU's view of the same bytes: copied out of the pool's buffer in this submission, compared with what the CPU reads once it is done
typedef struct { vka_span s; const uint8_t *mem; uint64_t serial; } gv_t;
static void gview_report(void *arg) {
    gv_t *g = arg; char a[40], b[40]; for (int j = 0; j < 16; j++) { snprintf(a + 2 * j, 3, "%02x", g->s.ptr[j]); snprintf(b + 2 * j, 3, "%02x", g->mem[j]); }
    char sd[400]; void vka_mem_describe(uint64_t, char *, size_t); vka_mem_describe((uint64_t)(uintptr_t)g->mem, sd, sizeof sd);
    char mp_[200] = ""; { FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t ad = (uintptr_t)g->mem;
        while (f && fgets(ln, sizeof ln, f)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && ad >= lo && ad < hi) { ln[strcspn(ln, "\n")] = 0; snprintf(mp_, sizeof mp_, "%.120s", ln); break; } } if (f) fclose(f); }
    VLOG("NaN scan: watch: serial %llu at %p: the GPU reads %s, the CPU reads %s (%s); %s; maps %s", (unsigned long long)g->serial, (const void *)g->mem, a, b, memcmp(g->s.ptr, g->mem, 256) ? "DIFFERENT memory" : "the same", sd, mp_);
}
static void gview(VkCommandBuffer cb, const vka_img *im) {
    static gv_t g[16]; static int n; if (n >= 16 || !cb) return;
    VkBuffer b; VkDeviceSize o; if (!vka_addr((uint64_t)(uintptr_t)im->mem, 256, &b, &o, NULL)) return;
    gv_t *x = &g[n]; if (!vka_static(256, 16, &x->s)) return; n++;
    x->mem = im->mem; x->serial = im->serial;
    vka_barrier(cb); VkBufferCopy c = {o, x->s.off, 256}; vk.vkCmdCopyBuffer(cb, b, x->s.buf, 1, &c); vka_barrier(cb);
    vka_after(vka_fence_last() + 1, gview_report, x);
}
// DM_VK_NANSCAN: placed memory against mprotect, once. Six 4 KB pages of a placed pool: each written by the CPU, some protected read-only and back as the dirty tracker
// does, then copied by the GPU into a buffer; when the submission is done the GPU's bytes are compared with what the CPU reads
static uint8_t *g_pt; static vka_span g_pt_out;
static void ptest_report(void *arg) {
    (void)arg; static const char *what[6] = {"written, untouched", "written, then read-only, then read-write", "written, then read-only (still read-only)", "read-only then read-write, then written",
                                             "written, read-only, read-write, written again", "written, read-only and back 64 times"};
    for (int p = 0; p < 6; p++) { const uint8_t *c = g_pt + 4096 * p, *g = g_pt_out.ptr + 4096 * p; int d = 0; for (int i = 0; i < 4096; i++) d += c[i] != g[i];
        VLOG("NaN scan: placed memory test: page %d (%s): %d of 4096 bytes differ between the CPU (%02x%02x%02x%02x) and the GPU (%02x%02x%02x%02x)", p, what[p], d, c[0], c[1], c[2], c[3], g[0], g[1], g[2], g[3]); }
}
static void ptest(VkCommandBuffer cb) {
    static int done; if (done || !cb) return; done = 1;
    uint8_t *m = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return;
    memset(m, 0x11, 1 << 16);
    mtl_pool_add(m, 1 << 16);
    VkBuffer b; VkDeviceSize o; if (!vka_addr((uint64_t)(uintptr_t)m, 6 * 4096, &b, &o, NULL) || !vka_static(6 * 4096, 16, &g_pt_out)) { VLOG("NaN scan: placed memory test: not placed"); return; }
    g_pt = m; uint8_t *P[6]; for (int i = 0; i < 6; i++) P[i] = m + 4096 * i;
    memset(P[0], 0xa0, 4096);
    memset(P[1], 0xa1, 4096); mprotect(P[1], 4096, PROT_READ); mprotect(P[1], 4096, PROT_READ | PROT_WRITE);
    memset(P[2], 0xa2, 4096); mprotect(P[2], 4096, PROT_READ);
    mprotect(P[3], 4096, PROT_READ); mprotect(P[3], 4096, PROT_READ | PROT_WRITE); memset(P[3], 0xa3, 4096);
    memset(P[4], 0x44, 4096); mprotect(P[4], 4096, PROT_READ); mprotect(P[4], 4096, PROT_READ | PROT_WRITE); memset(P[4], 0xa4, 4096);
    memset(P[5], 0xa5, 4096); for (int k = 0; k < 64; k++) { mprotect(P[5], 4096, PROT_READ); mprotect(P[5], 4096, PROT_READ | PROT_WRITE); }
    vka_barrier(cb); VkBufferCopy c = {o, g_pt_out.off, 6 * 4096}; vk.vkCmdCopyBuffer(cb, b, g_pt_out.buf, 1, &c); vka_barrier(cb);
    vka_after(vka_fence_last() + 1, ptest_report, NULL);
}
// An image whose texture's pool was finalized since the image was made (or is another pool now): the game may have unmapped its storage, so it is not read again (re-uploads,
// scans); the image keeps its content. Caller holds g_tmu and nvn_pool_use from this check until it is done reading the storage. Cheap: the table is looked up only when a
// pool was finalized since the image's last check
static int img_pool_dead(vka_img *im) {
    if (im->pdead) return 1;
    if (!im->pool || !im->pgen) return 0;
    uint64_t f = nvn_pool_fin(); if (f == im->pfin) return 0;
    im->pfin = f;
    if (nvn_pool_live(im->pool, NULL, NULL) == im->pgen) return 0;
    im->pdead = 1; im->track = 0;   // (vtrack stays: view_of's level cut follows it; every loop that refreshes checks pdead first)
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(tex, "texture serial %llu (storage %p): its pool %p was finalized: its image keeps its content, its storage is not read again", (unsigned long long)im->serial, (void *)im->mem, im->pool);
    return 1;
}
static void watch_scan(VkCommandBuffer cb) {   // caller holds g_tmu and nvn_pool_use
    ptest(cb);
    static int nlog;
    if (nlog >= 24) return;
    for (int i = 0; i < g_nlive && nlog < 24; i++) {
        vka_img *im = g_live[i];
        if (!im->track || im->gpu_owned || !im->mem || !im->up_fence || img_pool_dead(im)) continue;
        uint64_t h = mem_hash(im->mem, im->L.size < 64 ? im->L.size : 64);
        if (h == im->head) continue;
        im->head = h;
        if (nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) continue;   // a CPU write the tracker saw
        char keys[300] = ""; size_t o = 0; int nk = 0;
        for (uint64_t j = g_nwd > WD_N ? g_nwd - WD_N : 0; j < g_nwd && nk < 12; j++) if (g_wd[j % WD_N].fence >= im->up_fence) { o += (size_t)snprintf(keys + o, sizeof keys - o, " %016llx@%llu", (unsigned long long)g_wd[j % WD_N].key, (unsigned long long)g_wd[j % WD_N].fence); nk++; }
        nlog++;
        char why[600], mp_[160] = ""; nvn_dirty_debug(im->span, im->mem, im->L.size, im->stamp, why, sizeof why);
        { FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t a = (uintptr_t)im->mem; int nv = 0;
          while (f && fgets(ln, sizeof ln, f)) { nv++; unsigned long lo, hi; if (!mp_[0] && sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) { ln[strcspn(ln, "\n")] = 0; snprintf(mp_, sizeof mp_, "%.100s", ln); } }
          if (f) fclose(f); size_t k = strlen(mp_); snprintf(mp_ + k, sizeof mp_ - k, " (%d mappings)", nv); }
        char df[200] = ""; if (im->snap) { size_t n = im->L.size < 256 ? im->L.size : 256, k = 0; while (k < n && im->snap[k] == im->mem[k]) k++; k &= ~(size_t)15;
            size_t o = (size_t)snprintf(df, sizeof df, "first change at +%#zx: ", k); for (size_t j = k; j < k + 16 && j < n; j++) o += (size_t)snprintf(df + o, sizeof df - o, "%02x", im->snap[j]);
            o += (size_t)snprintf(df + o, sizeof df - o, " -> "); for (size_t j = k; j < k + 16 && j < n; j++) o += (size_t)snprintf(df + o, sizeof df - o, "%02x", im->mem[j]);
            memcpy(im->snap, im->mem, n); }
        VLOG("NaN scan: watch: %s; frame %llu", df, (unsigned long long)vka_frame());
        gview(cb, im);
        VLOG("NaN scan: watch: storage of texture serial %llu (%p+%#llx, format %#x %ux%u) changed with no CPU fault; uploaded in submission %llu, now %llu done / %llu recorded; compute since:%s; %s; maps: %s",
             (unsigned long long)im->serial, (const void *)im->mem, (unsigned long long)im->L.size, im->d.format, im->w, im->h, (unsigned long long)im->up_fence, (unsigned long long)vka_done(), (unsigned long long)vka_fence_last(), keys, why, mp_);
    }
}
// 350 (nxnative "GPU copies into a sparse pool's textures"): a GPU write that is done into the memory behind a sparse pool's textures (a buffer copy, fill or store into the virtual
// pool's address, or into a physical pool's own) is marked on the dirty tracker's pages of the physical memory, as a CPU write there would be: the textures over it then see it
// at their next check (nvn_sparse_since) and upload the parts it changed. The re-upload of textures after a GPU write leaves sparse pools out (GW_TAKES: their storage is read
// through the page table), so Resident Evil 4's textures, whose levels it streams in by GPU copies into their storage, kept what their pages held before, and drew dark or as noise
uint64_t nvn_sparse_run(uint64_t a, uint64_t n, uint64_t *physical); int vka_mem_in_phys(uint64_t lo, uint64_t hi);
static uint64_t g_spgw_n, g_spgw_b;
static void sp_gpu_landed(uint64_t lo, uint64_t hi) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_SPARSE_GW", 1);
    if (!on || hi <= lo) return;
    uint64_t ph = 0;
    if (nvn_sparse_run(lo, 1, &ph) || nvn_sparse_run((lo | 4095) + 1 < hi ? (lo | 4095) + 1 : lo, 1, &ph)) {   // the virtual pool's address: each run of physical memory behind it
        for (uint64_t pos = lo; pos < hi;) {
            uint64_t k = nvn_sparse_run(pos, hi - pos, &ph);
            if (!k) { pos = (pos + 4096) & ~4095ull; continue; }
            nvn_dirty_hold((const void *)(uintptr_t)ph, (size_t)k); nvn_dirty_unhold();
            g_spgw_b += k; pos += k;
        }
    } else if (vka_mem_in_phys(lo, hi)) { nvn_dirty_hold((const void *)(uintptr_t)lo, (size_t)(hi - lo)); nvn_dirty_unhold(); g_spgw_b += hi - lo; }
    else return;
    if (g_spgw_n++ < 4 || !(g_spgw_n & (g_spgw_n - 1))) VLOG("sparse textures: %llu GPU writes into memory behind sparse pools marked for their textures (%.1f MiB)", (unsigned long long)g_spgw_n, g_spgw_b / 1048576.0);
}
void vka_tex_gw_commit(uint64_t fence) {   // the writes recorded since the last commit belong to this submission
    pthread_mutex_lock(&g_tmu);
    mip_moves = 0;
    for (int i = g_ngw - 1; i >= 0 && !g_gw[i].fence; i--) g_gw[i].fence = fence;
    for (gml_log *log = g_gml_pending; log && !log->fence; log = log->next) log->fence = fence;
    pthread_mutex_unlock(&g_tmu);
}
// A placed mapping can be CPU readable even when the kernel rejects a read
// through process_vm_readv. Its segment stays live through a reserved replay
// fence (vka_mem.c unplace). Keep the guarded read for all other storage.
static uint64_t gw_base(uint8_t *dst, uintptr_t a, uint64_t n, uint64_t done) {
    if (vka_rp_prep_fence() <= done) return dm_guest_read_mapped(dst, a, n);
    uint64_t start = 0, holes = 0;
    for (uint64_t i = 0; i < n; ) {
        VkBuffer buf; VkDeviceSize off;
        uint64_t len = vka_addr_run(a + i, n - i, &buf, &off);
        if (!len) { i += 4096 - ((a + i) & 4095); continue; }   // next guest page
        if (!dm_guest_unmapped(a + i, len)) {
            if (start < i) holes += dm_guest_read_mapped(dst + start, a + start, i - start);
            memcpy(dst + i, (const void *)(a + i), len);
            start = i + len;
        }
        i += len;
    }
    if (start < n) holes += dm_guest_read_mapped(dst + start, a + start, n - start);
    return holes;
}
// The storage [mem, mem + n) as the GPU sees it after the writes recorded so far: NULL = memory as it is (no pending write over it), else a malloc'd copy with the pending writes
// applied in order. *seen = the newest write the content includes with every older one (the writes not done and not applied, opaque ones, cap it). Caller holds g_tmu
static uint8_t *gw_content(const uint8_t *mem, uint64_t n, uint64_t *seen) {
    uint64_t a = (uint64_t)(uintptr_t)mem, b = a + n, done = vka_done(), cap = g_gwseq - 1; uint8_t *c = NULL;
    for (int i = gw_first(&g_gwix, g_gw, g_ngw, a, b); i < g_ngw; i = gw_next(&g_gwix, i)) {
        gw_t *w = &g_gw[i];
        if (w->fence && w->fence <= done) continue;   // landed: memory has it
        if (w->hi <= a || w->lo >= b) continue;
        if (w->kind == GW_OPAQUE || (w->kind == GW_COPY && w->data)) { if (w->seq - 1 < cap) cap = w->seq - 1; continue; }
        if (!c) {
            if (!(c = malloc(n))) { cap = 0; break; }
            // A partial write cannot supply the unreadable remainder. Re-upload once it lands.
            if ((w->lo > a || w->hi < b) && gw_base(c, a, n, done) && w->seq <= cap) cap = w->seq - 1;
        }
        uint64_t lo = w->lo > a ? w->lo : a, hi = w->hi < b ? w->hi : b;
        if (w->kind == GW_FILL) { for (uint64_t k = lo; k < hi; k++) { uint32_t v = w->value; c[k - a] = ((const uint8_t *)&v)[(k - w->lo) & 3]; } }
        else if (w->kind == GW_UPDATE) memcpy(c + (lo - a), w->data + (lo - w->lo), hi - lo);
        else {   // a copy: its source as the GPU will read it, which an earlier pending write over the source would change (then the write lands later: re-uploaded)
            const uint8_t *s = (const uint8_t *)(uintptr_t)(w->src + (lo - w->lo));
            for (int j = 0; j < i; j++) { const gw_t *x = &g_gw[j]; if ((!x->fence || x->fence > done) && x->lo < w->src + (hi - w->lo) && x->hi > w->src + (lo - w->lo)) { if (w->seq - 1 < cap) cap = w->seq - 1; break; } }
            memmove(c + (lo - a), s, hi - lo);
        }
    }
    *seen = cap;
    return c;
}
// A raw store's address becomes known at its fence. Before then, an index
// snapshot cannot establish the contents of a range that store could reach.
static int gml_may_write(uint64_t a, uint64_t n, uint64_t done) {
    for (const gml_log *log = g_gml_pending; log; log = log->next) {
        if (log->fence && log->fence <= done) continue;
        if (!log->map) return 1;
        for (int i = 0; i < log->map->count; i++)
            if (log->map->ranges[i][0] < a + n && log->map->ranges[i][1] > a) return 1;
    }
    return 0;
}
#include "vka_mip_back.inc"

// Resolve one contiguous run of a copied range. Follow earlier copies backwards
// at their position in the log. A later write into the source cannot change it.
// A full shadow still rejects any pending source write, even a known one.
static const gw_t *gw_source(int before, uint64_t *src, uint64_t *len, uint64_t done, int handles) {
    for (int i = before - 1; i >= 0; i--) {
        const gw_t *w = &g_gw[i];
        if ((w->fence && w->fence <= done) || w->hi <= *src || w->lo >= *src + *len) continue;
        if (!handles) return w;
        if (w->lo > *src) { *len = w->lo - *src; continue; }
        if (*len > w->hi - *src) *len = w->hi - *src;
        if (w->kind != GW_COPY || w->data) return w;
        *src = w->src + (*src - w->lo);
    }
    return NULL;
}
// Overlay pending writes in GPU order (g_tmu held). Only handle prefetch
// accepts a partial result, revisiting unknown words when their fence lands.
static int gw_overlay(uint64_t a, uint64_t n, uint8_t *c, uint64_t done, uint64_t *retry) {
    uint64_t b = a + n;
    static uint8_t unknown[65536];   // one byte per UBO byte, used only for partial handle tables
    int partial = 0;
    for (int i = gw_first(&g_gwix, g_gw, g_ngw, a, b); i < g_ngw; i = gw_next(&g_gwix, i)) {
        const gw_t *w = &g_gw[i];
        if (w->fence && w->fence <= done) continue;
        if (w->hi <= a || w->lo >= b) continue;
        uint64_t lo = w->lo > a ? w->lo : a, hi = w->hi < b ? w->hi : b;
        while (lo < hi) {
            const gw_t *x = w;
            uint64_t src = lo, len = hi - lo;
            if (w->kind == GW_COPY && !w->data) {
                src = w->src + (lo - w->lo);
                x = gw_source(i, &src, &len, done, retry != NULL);
                if (x && !retry) return 0;
            }
            int opaque = x && (x->kind == GW_OPAQUE || x->kind == GW_COPY);
            if (opaque) {
                if (!retry) return 0;
                if (x->fence && x->fence < *retry) *retry = x->fence;
                if (!partial) { memset(unknown, 0, n); partial = 1; }
            } else if (c) {
                uint8_t *dst = c + (lo - a);
                if (!x) gw_base(dst, src, len, done);
                else if (x->kind == GW_UPDATE) memcpy(dst, x->data + (src - x->lo), len);
                else for (uint64_t k = 0; k < len; k++) dst[k] = ((const uint8_t *)&x->value)[(src - x->lo + k) & 3];
            }
            if (partial) memset(unknown + (lo - a), opaque, len);
            lo += len;
        }
    }
    // Never assemble a handle from a partial update and unknown bytes.
    if (partial) for (uint64_t i = 0; i < n; i += 4)
        if (unknown[i] | unknown[i + 1] | unknown[i + 2] | unknown[i + 3]) memset(c + i, 0, 4);
    return 1;
}
// Guest range [addr, addr + n) as the GPU sees it after the writes recorded so far (for a uniform buffer shadowed in scratch while inline updates are deferred in an open pass):
// 1 = known and written to out (or, when out is NULL, known without reading), 0 = an uncompleted opaque write or a copy from a range with a pending write overlaps [addr, addr + n)
int vka_tex_gw_read(uint64_t addr, uint64_t n, void *out) {
    if (!n) return 1;
    uint64_t done = vka_done();
    if (out) {
        if (vka_addr(addr, n, NULL, NULL, NULL)) memcpy(out, (const void *)(uintptr_t)addr, (size_t)n);
        else dm_guest_read_mapped(out, (uintptr_t)addr, (size_t)n);
    } else if (!vka_addr(addr, n, NULL, NULL, NULL) && dm_guest_unmapped((uintptr_t)addr, n)) return 0;
    pthread_mutex_lock(&g_tmu);
    int ok = gw_overlay(addr, n, out, done, NULL);
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
// A pass can dispatch many times with one handle table, or rewrite the table
// between dispatches at the same address. Check only writes since its last scan.
int vka_tex_handle_words(uint64_t addr, uint32_t *words, size_t n) {
    typedef struct { uint64_t addr, bytes, fence, next, retry; } table;
    static table seen[16]; static int slot;
    uint64_t bytes = n * sizeof *words, fence = vka_rp_fence();
    if (!n || n > 65536 / sizeof *words || addr + bytes < addr) return 0;
    pthread_mutex_lock(&g_tmu);
    uint64_t done = vka_done();   // same cutoff for the CPU snapshot, copies and pending writes
    table *entry = NULL;
    for (int k = 0; k < 16; k++)
        if (seen[k].addr == addr && seen[k].bytes == bytes && seen[k].fence == fence) { entry = &seen[k]; break; }
    if (entry && done < entry->retry) {
        int changed = 0;
        for (int i = g_ngw - 1; i >= 0 && g_gw[i].seq >= entry->next; i--)
            if (g_gw[i].lo < addr + bytes && g_gw[i].hi > addr) { changed = 1; break; }
        if (!changed) { entry->next = g_gwseq; pthread_mutex_unlock(&g_tmu); return 0; }
    }
    if (!entry) { entry = &seen[slot]; slot = (slot + 1) & 15; }
    *entry = (table){addr, bytes, fence, g_gwseq, UINT64_MAX};
    gw_base((uint8_t *)words, addr, bytes, done);
    gw_overlay(addr, bytes, (uint8_t *)words, done, &entry->retry);
    pthread_mutex_unlock(&g_tmu);
    return 1;
}
const char *vka_tex_index_read(uint64_t addr, size_t n, void *out) {
    pthread_mutex_lock(&g_tmu);
    uint64_t done = vka_done();
    const char *why = NULL;
    // Like read_indices in vka_draw.c, this CPU snapshot cannot account for unlogged raw GPU stores.
    if (gml_may_write(addr, n, done)) why = "a pending global memory store can reach the index buffer";
    for (int i = 0; i < g_ngw && !why; i++) {
        const gw_t *w = &g_gw[i];
        if ((!w->fence || w->fence > done) && w->lo < addr + n && addr < w->hi)
            why = "index buffer has an unresolved GPU write";
    }
    int gated = 0;
    if (!why) {
        // The snapshot is taken at record time, like read_indices and ubo_desc. CPU writes between recording and the gate's signal are not seen.
        gated = vka_rp_gate_pending();
        if (plat_mem_read(addr, out, n)) why = "index buffer is not CPU readable";
    }
    pthread_mutex_unlock(&g_tmu);
    if (!why && gated) VRED_ONCE("indexed transform feedback took an index snapshot behind an unsignalled event gate");
    return why;
}
// Storage the guest has not mapped (all or part of it): its content as zeros, in a copy (NULL: all mapped). A memory pool is placed memory only once the GPU gets an address
// in it (vka_mem.c mtl_pool_need); before, placing mapped the whole pool read-write, and Mario Kart World 1.8.0 uploads a texture of a CPU_NO_ACCESS pool whose pages its
// SDK has not mapped (SIGSEGV in the deswizzle at 0x4074003000, phone m22)
static uint8_t *unmapped_content(const tex_t *t) {
    uint64_t u = dm_guest_unmapped((uintptr_t)t->mem, t->L.size); if (!u) return NULL;
    uint8_t *c = malloc(t->L.size); if (!c) return NULL;
    dm_guest_read_mapped(c, (uintptr_t)t->mem, t->L.size);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("texture serial %llu: %llu of its %llu storage pages at %p are not mapped by the guest: read as zeros", (unsigned long long)t->serial,
                                                              (unsigned long long)u, (unsigned long long)((t->L.size + 4095) >> 12), (const void *)t->mem);
    return c;
}
static uint64_t ft_hash(uintptr_t lo, uintptr_t hi) {
    const uint8_t *p = (const uint8_t *)lo; size_t n = hi - lo, i = 0; uint64_t h = 0x9e3779b97f4a7c15ull ^ n, w;
    for (; i + 8 <= n; i += 8) { memcpy(&w, p + i, 8); h ^= w * 0x87c37b91114253d5ull; h = ((h << 31) | (h >> 33)) * 0x4cf5ad432745937full; }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h ^ (h >> 29);
}
static void img_edges_take(vka_img *im) {
    if (!im) return;
    im->edged = 0; im->edge_skipped = 0;
    if (im->vpool || !im->span || !im->mem) return;
    // Writes while the upload helpers ran already invalidate this baseline.
    // Still check again after hashing for a write during the read.
    if (nvn_dirty_now() != im->stamp && nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) return;
    if (dm_guest_unmapped((uintptr_t)im->mem, im->L.size)) return;   // the edges are read in place: a page the guest has not mapped would fault
    uintptr_t block = nvn_dirty_block_bytes(), pg = block ? block : (uintptr_t)getpagesize();
    uintptr_t r[2][2], ia, ie;
    uintptr_t a = (uintptr_t)im->mem, e = a + im->L.size;
    ia = (a + pg - 1) & ~(pg - 1); ie = e & ~(pg - 1);
    // A single fault can release the interior blocks too. Expand the upload
    // hash only for small tracked chains eligible for a whole-image copy.
    int whole = ie <= ia || (block && im->mip_pgen && mip_candidate(im));
    if (whole) { r[0][0] = a; r[0][1] = e; r[1][0] = r[1][1] = 0; }
    else { r[0][0] = a; r[0][1] = ia; r[1][0] = ie; r[1][1] = e; }
    if (r[0][1] > r[0][0] || r[1][1] > r[1][0]) first_read();
    for (int i = 0; i < 2; i++) im->edge_h[i] = r[i][1] > r[i][0] ? ft_hash(r[i][0], r[i][1]) : 0;
    if (!nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) im->edged = whole ? EDGE_WHOLE : EDGE_PARTIAL;
}
// A neighbouring allocation can release the whole block. Compare all storage
// with the upload and keep its stamp and hash intact. A CPU rewrite of the
// same bytes remains indistinguishable from the neighbour's write.
static int mip_cpu_clean(const vka_img *im) {
    size_t n = im->L.size;
    if (!nvn_dirty_since_span(im->span, im->mem, n, im->stamp)) return 1;
    uintptr_t a = (uintptr_t)im->mem;
    if (im->edged != EDGE_WHOLE || !nvn_dirty_block_bytes() || nvn_dirty_span(im->mem, n) != im->span || dm_guest_unmapped(a, n)) return 0;
    uint64_t stamp = nvn_dirty_now();
    nvn_dirty_protect(im->mem, n);
    return ft_hash(a, a + n) == im->edge_h[0] && !nvn_dirty_since_span(im->span, im->mem, n, stamp);
}
static int img_edges_clean(vka_img *im) {
    if (!im || !im->edged || im->vpool || !im->span || !im->mem) return 0;
    if (dm_guest_unmapped((uintptr_t)im->mem, im->L.size)) return 0;
    uintptr_t pg = nvn_dirty_block_bytes(); if (!pg) pg = (uintptr_t)getpagesize();
    uintptr_t r[2][2], ia, ie;
    uintptr_t a = (uintptr_t)im->mem, e = a + im->L.size;
    ia = (a + pg - 1) & ~(pg - 1); ie = e & ~(pg - 1);
    if (im->edged == EDGE_WHOLE || ie <= ia) { r[0][0] = a; r[0][1] = e; r[1][0] = r[1][1] = 0; ia = ie = 0; }
    else { r[0][0] = a; r[0][1] = ia; r[1][0] = ie; r[1][1] = e; }
    uint64_t st = nvn_dirty_now();
    nvn_dirty_protect(im->mem, im->L.size);
    if (ie > ia && nvn_dirty_since_span(im->span, (const void *)ia, ie - ia, im->stamp)) return 0;
    for (int i = 0; i < 2; i++)
        if (r[i][1] > r[i][0] && ft_hash(r[i][0], r[i][1]) != im->edge_h[i]) return 0;
    // The old hashes just matched. Keep them, and only advance the stamp
    // if the comparison did not race a write.
    if (nvn_dirty_since_span(im->span, im->mem, im->L.size, st)) return 0;
    im->stamp = st;
    static uint64_t g_edge_skips;
    if (++g_edge_skips <= 8) VLOGQ(tex, "texture serial %llu %ux%u format %#x: only shared pages written beside it, re-upload skipped (%llu so far)",
                                  (unsigned long long)im->serial, im->w, im->h, im->d.format, (unsigned long long)g_edge_skips);
    return 1;
}
static inline void block_changed(vka_img *im) {
    if (im->block_source && im->block_source != UINT64_MAX) im->block_source = 0;
}
static _Atomic uint64_t g_first_prot_ns, g_first_edge_ns, g_first_batch_ns;   // a new image's first content on the replay thread: its write protection, its edge hashes, the upload batch's begin and budget check (with any drain and send)
// Even a completed guest write can still be waiting for prepare to fold it into the image.
static int probe_gpu(uintptr_t a, uint64_t n) {
    if (gml_may_write(a, n, 0)) return 1;
    for (int i = 0; i < g_ngw; i++) if (g_gw[i].lo < a + n && g_gw[i].hi > a) return 1;
    return 0;
}
static int probe_cpu(const vka_img *im) {
    return im->track && im->span && im->mem && !im->vpool && !im->gpu_owned && !im->is_video && !im->wt && !im->block_source
           && !probe_gpu((uintptr_t)im->mem, im->L.size);
}
static _Atomic uint64_t g_late_edge_n, g_late_edge_ns, g_late_edge_us, g_late_edge_maj;
typedef struct { unsigned skip, dirty, edge; uint64_t ns, edge_ns; } edge_stats;
static edge_stats g_edge;
static int64_t cpu_us(const struct rusage *r) {
    return (r->ru_utime.tv_sec + r->ru_stime.tv_sec) * 1000000LL + r->ru_utime.tv_usec + r->ru_stime.tv_usec;
}
static void late_hash(vka_img *im, int direct) {
    // On Strong with block tracking, a second read after the first direct
    // upload can fault the texture back in before pressure is sampled.
    // Only CPU textures qualify. A later dirty write still forces an upload.
    if (VKA_ENV("DM_VK_EDGE_LATE_SKIP", 1) && direct &&
        (img_pressed() || (vklr_strong(VKA_ENV("DM_VK_RAM_SAVER", 0)) && nvn_dirty_block_bytes())) &&
        probe_cpu(im)) {
        im->edged = 0; im->edge_skipped = 1; g_edge.skip++;
        return;   // no clean-edge shortcut until a real upload takes the baseline
    }
    struct rusage a, b;
    int ok = !getrusage(RUSAGE_THREAD, &a);
    uint64_t t = now_ns();
    img_edges_take(im);
    uint64_t dt = now_ns() - t;
    if (ok && !getrusage(RUSAGE_THREAD, &b)) {
        atomic_fetch_add_explicit(&g_late_edge_us, cpu_us(&b) - cpu_us(&a), memory_order_relaxed);
        atomic_fetch_add_explicit(&g_late_edge_maj, b.ru_majflt - a.ru_majflt, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&g_late_edge_n, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_late_edge_ns, dt, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_first_edge_ns, dt, memory_order_relaxed);
}
static void upload_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb, int first) {   // stamp, protect, then read (nvn_mtl.m pkg_upload): a write during the copy is seen at the next check
    uint64_t t0 = first ? now_ns() : 0;
    im->stamp = nvn_dirty_now(); nvn_dirty_protect(t->mem, t->L.size);
    uint64_t t1 = first ? now_ns() : 0;
    // The copy can fault source pages in on the upload helpers before the replay thread hashes the edges.
    // img_edges_take invalidates the baseline if there was a write since the stamp taken above.
    int late_edges = first && compressed(&im->f) && VKA_ENV("DM_VK_FIRST_EDGES_AFTER_UPLOAD", 0);
    if (!late_edges) img_edges_take(im);
    if (first) { atomic_fetch_add_explicit(&g_first_prot_ns, t1 - t0, memory_order_relaxed); if (!late_edges) atomic_fetch_add_explicit(&g_first_edge_ns, now_ns() - t1, memory_order_relaxed); }
    if (vka_nan_on()) { first_read(); im->hash = mem_hash(t->mem, t->L.size); }
    if (first && mip_moves && mip_restore(im, cb)) return;
    uint8_t *c = im->vpool ? NULL : gw_content(t->mem, t->L.size, &im->gw_seen);   // (a sparse pool's storage is read through its page table: upload_)
    int overlay = c != NULL;
    if (!c && !im->vpool) c = unmapped_content(t);
    if (vka_grid_enabled) grid_source(im, t, c, overlay, first);
    int direct = !c;
    if (c) { tex_t tc = *t; tc.mem = c; upload(im, &tc, cb); free(c); g_gw_over++; } else upload(im, t, cb);
    if (late_edges) late_hash(im, direct);
    if (vka_nan_on()) { im->head = mem_hash(t->mem, t->L.size < 64 ? t->L.size : 64); im->up_fence = vka_fence_last() + 1;
        if (!im->snap) im->snap = malloc(256); if (im->snap) memcpy(im->snap, t->mem, t->L.size < 256 ? t->L.size : 256); }
}
static void upload_fill(vka_img *im, const tex_t *t, VkCommandBuffer cb) {   // the same without tracking (ST_FILL)
    uint8_t *c = im->vpool ? NULL : gw_content(t->mem, t->L.size, &im->gw_seen);
    if (!c && !im->vpool) c = unmapped_content(t);
    if (c) { tex_t tc = *t; tc.mem = c; upload(im, &tc, cb); free(c); g_gw_over++; } else upload(im, t, cb);
}
// A linear 2D texture of one level and layer whose pages the CPU wrote between byte lo and hi of its storage: only those rows again (Donkey Kong Bananza's glyph cache,
// 1024x8192 R8: the whole 8 MB was deswizzled and copied each time a glyph was rasterized into it). 0 = not such a texture (the caller uploads all of it)
static int upload_rows_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb, size_t lo, size_t hi, uint64_t stamp) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    if (!(im->is_video || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) || im->levels > 1 || im->layers > 1 || im->depth > 1 || f->kind >= 3) return 0;
    uint32_t bx = (im->w + f->bw - 1) / f->bw, by = (im->h + f->bh - 1) / f->bh; size_t pitch = (size_t)bx * f->bpb, st = im->d.stride ? im->d.stride : d->stride ? d->stride : pitch;
    if (st < pitch) return 0;
    uint32_t r0 = (uint32_t)(lo / st), r1 = (uint32_t)((hi + st - 1) / st); if (r1 > by) r1 = by;
    if (r0 >= r1) r0 = 0, r1 = by;
    im->stamp = stamp; nvn_dirty_protect(t->mem, t->L.size);
    img_edges_take(im);
    vka_span s; if (!vka_scratch(pitch * (r1 - r0), 16, &s)) return 1;
    for (uint32_t y = r0; y < r1; y++) memcpy(s.ptr + (size_t)(y - r0) * pitch, t->mem + (size_t)y * st, pitch);
    uint32_t y0 = r0 * f->bh, y1 = r1 * f->bh > im->h ? im->h : r1 * f->bh;
    VkBufferImageCopy c = {s.off, bx * f->bw, (r1 - r0) * f->bh, {im->aspect, 0, 0, 1}, {0, (int32_t)y0, 0}, {im->w, y1 - y0, 1}};
    vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (vka_atlas_on()) atlas_event(im->serial, AO_UPLOAD);
    if (vka_picture_trace(im->w)) VLOG("[codec-trace] rows frame=%llu tex=%llu mem=%p rows=%u..%u pitch=%zu ns=%llu",
        (unsigned long long)vka_frame(), (unsigned long long)t->serial, (const void *)t->mem, r0, r1, st, (unsigned long long)now_ns());
    g_rows_up += pitch * (r1 - r0);
    return 1;
}
// A dense block-linear 2D texture whose pages the CPU wrote since im->stamp (old): only the bands (one row of GOB blocks, one range of the storage) with a written page
// (within lo..hi) are deswizzled and copied, runs of them through scratch memory, as upload_sparse_parts does. Splatoon Raiders keeps an 8192x8192 BC5 texture (85.3 MiB with its levels)
// in memory beside data the CPU writes every frame: the whole texture was deswizzled and copied 9-10 times a frame (850 MB, 255 ms) for a few 64 KiB blocks. DM_VK_BANDS=0 = whole
// texture again. 0 = not such a texture, or content the GPU has pending writes over (the caller uploads all of it)
static int rows_mt(const nvn_texdesc *d, uint32_t lv, uint32_t ly, const uint8_t *src, uint8_t *dst, size_t pitch, uint32_t y0, uint32_t y1);
static int upload_bands_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb, size_t lo, size_t hi, uint64_t stamp) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    if (!VKA_ENV("DM_VK_BANDS", 1) || im->vpool || im->m.z || im->is_video || vka_nan_on() || f->kind >= 3 || d->target == NVN_TEXTURE_TARGET_3D || im->depth > 1 ||
        (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || im->L.size < (1u << 20)) return 0;
    uint64_t seen; uint8_t *c = gw_content(t->mem, t->L.size, &seen);
    if (c) { free(c); return 0; }
    if ((c = unmapped_content(t))) { free(c); return 0; }
    // Only a full upload can acknowledge GPU writes outside the CPU-dirty bands.
    uint64_t old = im->stamp;
    im->stamp = stamp; nvn_dirty_protect(t->mem, t->L.size);
    img_edges_take(im);
    uint64_t up = 0;
    uint8_t *bst = NULL; uint32_t bst_cap = 0;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh; size_t pitch = (size_t)bx * f->bpb;
        uint32_t tl = lv + im->base;   // (the texture's level: image level lv is texture level lv + base, a soft texture's)
        uint32_t band_rows = by; uint64_t band_bytes = 0;
        if (nvn_deswizzle_block_rows(d, tl) != (int)by || nvn_deswizzle_bands(d, tl, &band_rows, &band_bytes)) band_rows = by, band_bytes = 0;
        for (uint32_t ly = 0; ly < im->layers; ly++) {
            uint64_t off, len; sub_range(d, &im->L, tl, ly, &off, &len);
            if (!len || off + len <= lo || off >= hi) continue;
            uint32_t nb = band_bytes ? (by + band_rows - 1) / band_rows : 1;
            if (bst_cap < nb) { free(bst); bst_cap = nb; if (!(bst = malloc(bst_cap))) { bst_cap = 0; return 0; } }
            int any = 0;
            for (uint32_t k = 0; k < nb; k++) {
                uint64_t bo = band_bytes ? (uint64_t)k * band_bytes : 0, bl = band_bytes ? (bo < len ? (len - bo < band_bytes ? len - bo : band_bytes) : 0) : len;
                if (!bl || off + bo + bl <= lo || off + bo >= hi) { bst[k] = 0; continue; }
                bst[k] = nvn_dirty_since_span(im->span, t->mem + off + bo, bl, old); any |= bst[k];
            }
            if (!any) continue;
            for (uint32_t k = 0, k1; k < nb; k = k1) {
                k1 = k + 1;
                if (!bst[k]) continue;
                size_t maxrun = 16u << 20; if (maxrun < (size_t)band_rows * pitch) maxrun = (size_t)band_rows * pitch;
                while (k1 < nb && (size_t)(k1 + 1 - k) * band_rows * pitch <= maxrun && bst[k1]) k1++;
                if (!band_bytes) k1 = nb;
                uint32_t y0 = k * band_rows, y1 = k1 * band_rows < by ? k1 * band_rows : by;
                size_t sz = (size_t)(y1 - y0) * pitch;
                vka_span s; if (!vka_scratch(sz, 16, &s)) { free(bst); return 0; }
                if (rows_mt(d, tl, ly, t->mem, s.ptr - (size_t)y0 * pitch, pitch, y0, y1)) {
                    VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target); free(bst); return 0; }
                uint32_t py0 = y0 * f->bh, py1 = y1 * f->bh > h ? h : y1 * f->bh;
                VkBufferImageCopy cp = {s.off, bx * f->bw, (y1 - y0) * f->bh, {im->aspect, lv, ly, 1}, {0, (int32_t)py0, 0}, {w, py1 - py0, 1}};
                vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
                if (!up && vka_atlas_on()) atlas_event(im->serial, AO_UPLOAD);
                up += sz;
                if (!(cb = vka_up_point(cb))) { free(bst); return 0; }
            }
        }
    }
    free(bst);
    if (up) block_changed(im);
    atomic_fetch_add_explicit(&g_up_bytes, up, memory_order_relaxed);
    return 1;
}
// A zero texel block: zeros, except ASTC, whose all-zero block is a reserved mode (the error colour): a void-extent block of colour (0, 0, 0, 0) there
static int is_astc(VkFormat v) { return v >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && v <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; }
static const uint8_t k_astc_zero[16] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static void astc_zero_blocks(uint8_t *p, size_t n) {   // the zeros of unmapped pages, as zero texels
    for (size_t i = 0; i + 16 <= n; i += 16) { uint64_t a, b; memcpy(&a, p + i, 8); memcpy(&b, p + i + 8, 8); if (!(a | b)) memcpy(p + i, k_astc_zero, 16); }
}
// Zero texels without staging: a buffer of zero blocks (first half) and of ASTC's zero blocks (second half), the source of every unmapped part of a sparse texture
enum { ZHALF = 2 << 20 };
static VkBuffer g_zbuf; static int g_zstate;   // 0 not tried, 1 made, -1 failed
static int zero_src(void) {
    if (g_zstate) return g_zstate > 0;
    g_zstate = -1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * ZHALF, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VkBuffer b; VkDeviceMemory m = VK_NULL_HANDLE; void *p = NULL;
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &b)) return 0;
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, b, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &m) || vk.vkBindBufferMemory(V.dev, b, m, 0) || vk.vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)) {
        VRED("zero texel buffer not made: unmapped parts of sparse textures go through scratch memory"); if (m) vk.vkFreeMemory(V.dev, m, NULL); vk.vkDestroyBuffer(V.dev, b, NULL); return 0; }
    memset(p, 0, ZHALF);
    for (size_t k = 0; k < ZHALF; k += 16) memcpy((uint8_t *)p + ZHALF + k, k_astc_zero, 16);
    vk.vkUnmapMemory(V.dev, m);
    g_zbuf = b; g_zstate = 1; return 1;
}
// Block rows [y0, y1) of slices [z0, z1) (a 2D image: 0, 1) of image level i, layer ly (w x h texels, bx blocks a row, pitch bytes a row) as zero texels from the zero buffer:
// 0 = not done (no buffer, or a row wider than it), the caller zeroes them through scratch memory. A region is as many slices of the rows as the buffer holds
static int zero_rows(vka_img *im, VkCommandBuffer cb, uint32_t i, uint32_t ly, uint32_t w, uint32_t h, uint32_t bx, size_t pitch, uint32_t y0, uint32_t y1, uint32_t z0, uint32_t z1) {
    const vka_fmt *f = &im->f; uint32_t per = (uint32_t)(ZHALF / pitch);
    if (!per || !zero_src()) return 0;
    uint32_t zper = y1 - y0 <= per ? per / (y1 - y0 ? y1 - y0 : 1) : 1;
    VkBufferImageCopy rg[64]; uint32_t n = 0;
    for (uint32_t z = z0; z < z1; z += zper) for (uint32_t y = y0; y < y1; y += per) {
        uint32_t ye = y + per < y1 ? y + per : y1, py0 = y * f->bh, py1 = ye * f->bh > h ? h : ye * f->bh, ze = z + zper < z1 ? z + zper : z1;
        rg[n++] = (VkBufferImageCopy){is_astc(f->vk) ? ZHALF : 0, bx * f->bw, 0, {im->aspect, i, ly, 1}, {0, (int32_t)py0, (int32_t)z}, {w, py1 - py0, ze - z}};
        if (n == 64) { vk.vkCmdCopyBufferToImage(cb, g_zbuf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg); n = 0; }
    }
    if (n) vk.vkCmdCopyBufferToImage(cb, g_zbuf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    return 1;
}
// Tiles across image level i of a sparse residency image (its tile width in texels from the format's granularity)
static uint32_t rs_ntx(const vka_img *im, uint32_t i) { uint32_t w = im->w >> i ? im->w >> i : 1; return (w + im->rs_tw - 1) / im->rs_tw; }
// Image level i is bound tile by tile, and its bands are its rows of 64 KB tiles (one band = one tile high, tiles across x 64 KB): 1. A tiled level whose bands are not that
// shape (never seen) has all its tiles bound and is uploaded as a dense one
static int res_level(vka_img *im, uint32_t i, uint32_t band_rows, uint64_t band_bytes) {
    if (!im->rs || i >= vks_tiled(im->rs)) return 0;
    uint32_t ntx = rs_ntx(im, i), h = im->h >> i ? im->h >> i : 1, nty = (h + im->rs_th - 1) / im->rs_th;
    if (band_rows * im->f.bh == im->rs_th && band_bytes == (uint64_t)ntx * 0x10000) return 1;
    VRED_ONCE("sparse texture serial %llu level %u: bands of %u block rows / %llu bytes are not rows of %ux%u tiles: the level is bound whole", (unsigned long long)im->serial, i + im->base,
              band_rows, (unsigned long long)band_bytes, im->rs_tw, im->rs_th);
    for (uint32_t ly = 0; ly < im->layers; ly++) for (uint32_t ty = 0; ty < nty; ty++) for (uint32_t tx = 0; tx < ntx; tx++) vks_tile(im->rs, i, ly, tx, ty, 1);
    return 0;
}
// The bound tiles of bands [k, k1) of image level i, layer ly from staging s (rows from block row y0 at pitch): one copy region per run of bound tiles in a band
static void copy_bound(vka_img *im, VkCommandBuffer cb, const vka_span *s, uint32_t i, uint32_t ly, uint32_t w, uint32_t h, size_t pitch, uint32_t band_rows, uint32_t k, uint32_t k1, uint32_t y0) {
    const vka_fmt *f = &im->f; uint32_t ntx = rs_ntx(im, i), bx = (w + f->bw - 1) / f->bw;
    VkBufferImageCopy rg[32]; uint32_t n = 0;
    for (uint32_t kk = k; kk < k1; kk++) {
        uint32_t r0 = kk * band_rows, py0 = r0 * f->bh; if (py0 >= h) break;
        uint32_t py1 = (r0 + band_rows) * f->bh > h ? h : (r0 + band_rows) * f->bh;
        for (uint32_t tx = 0, t1; tx < ntx; tx = t1 + 1) {
            for (t1 = tx; t1 < ntx && vks_tile_bound(im->rs, i, ly, t1, kk); t1++) {}
            if (t1 == tx) continue;
            uint32_t px0 = tx * im->rs_tw, px1 = t1 * im->rs_tw > w ? w : t1 * im->rs_tw;
            rg[n++] = (VkBufferImageCopy){s->off + (VkDeviceSize)(r0 - y0) * pitch + (VkDeviceSize)(px0 / f->bw) * f->bpb, bx * f->bw, (py1 - py0 + f->bh - 1) / f->bh * f->bh,
                                          {im->aspect, i, ly, 1}, {(int32_t)px0, (int32_t)py0, 0}, {px1 - px0, py1 - py0, 1}};
            if (n == 32) { vk.vkCmdCopyBufferToImage(cb, s->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg); n = 0; }
        }
    }
    if (n) vk.vkCmdCopyBufferToImage(cb, s->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
}
// Levels and layers of a sparse texture's image whose pages or mappings changed since (gen, stamp), or all of them, gathered from the page table and deswizzled by bands:
// a band is one row of GOB blocks (8 << block height block rows), which is one range of the storage. Bands with nothing mapped are zero texels from the zero buffer, bands that
// did not change (all = 0) are left alone, and runs of mapped bands go through scratch memory of at most 16 MiB a run, gathered from the page table (unmapped pages of a
// band as zero texels): the staging is about what is mapped, never a whole level (Mario Kart World 1.8.0's 6144x6144 RGBA8 array levels, 144 MiB each, have about half of
// their pages mapped at boot, and its 8192x8192 x68 arrays' levels a few MiB in all). A 3D texture's band is one row of blocks of one layer of blocks (nvn_deswizzle_bands3d:
// block rows x block slices, again one range of the storage), and a run stays in one layer of blocks, so it is a box of the image. Until 2026-12-05 3D textures went by
// whole levels: a sparse 3D texture with a few pages mapped was gathered (zeros for the unmapped pages), deswizzled and staged whole each time a mapping in it changed
// (Metroid Prime 4, walking: ~250 MB and ~125,000 page faults a refresh on the replay thread, six in a frame: 0.35-1 s). Each run is a point where the upload batch may
// go to the queue (vka_up_point)
#include "vka_sparse_follow.h"
static uint32_t g_sp_keep;   // 350: texture levels from this one on (0: none) keep their content in a whole upload: a rebased GPU-written sparse texture's levels copied from the image before (img_rebase)
static void upload_sparse_parts(vka_img *im, VkCommandBuffer cb, uint64_t gen, uint64_t stamp, int all_in, int bind_only) {
    int all = all_in, follow = VKA_ENV("DM_VK_SPARSE_GPU_FOLLOW", 1);
    const nvn_texdesc *d = &im->d; const vka_fmt *f = &im->f; uint64_t mem = (uint64_t)(uintptr_t)im->mem;
    uint8_t *part = NULL, *bst = NULL; uint64_t cap = 0, up = 0, mapped = 0, zeroed = 0, staged = 0, lvl_bb = 0; unsigned nsub = 0, nzero = 0; uint32_t bst_cap = 0;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D;   // (staged: bytes through scratch memory, zero texels among them; lvl_bb: the finest level's band bytes, 0 = a whole level)
    for (uint32_t i = 0; i < im->levels && cb; i++) {
        uint32_t lv = i + im->base, w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh;
        size_t pitch = (size_t)bx * f->bpb;
        int act = vksf_level(bind_only, all_in, im->gpu_owned, g_sp_keep, lv, follow);   // (vka_sparse_follow.h: texels the GPU wrote are not in the storage)
        int all = act == VKSF_UPLOAD_ALL || act == VKSF_BIND_ALL, bind = act == VKSF_BIND_ALL || act == VKSF_BIND_CHANGED;
        // Bands: block rows, slices and storage bytes of each (bands_y of them a slab of band_z slices; a level whose bands are not known: one band of all of it)
        uint32_t dzl = is3d ? (im->depth >> i ? im->depth >> i : 1) : 1;
        uint32_t band_rows = by, band_z = dzl; uint64_t band_bytes = 0;
        if (nvn_deswizzle_block_rows(d, lv) != (int)by || (is3d ? nvn_deswizzle_bands3d(d, lv, &band_rows, &band_z, &band_bytes) : nvn_deswizzle_bands(d, lv, &band_rows, &band_bytes)) || !band_rows || !band_z)
            band_rows = by, band_z = dzl, band_bytes = 0;
        uint32_t bands_y = band_bytes ? (by + band_rows - 1) / band_rows : 1; if (!bands_y) bands_y = 1;
        if (!i) lvl_bb = band_bytes;
        for (uint32_t ly = 0; ly < im->layers && cb; ly++) {
            uint64_t off, len; sub_range(d, &im->L, lv, ly, &off, &len);
            if (!len || (!all && !nvn_sparse_since(im->vpool, mem + off, len, gen, stamp))) continue;
            uint32_t nb = band_bytes ? bands_y * ((dzl + band_z - 1) / band_z) : 1;
            // Band k: 0 = left alone, 1 = zero texels, 2 = from the page table
            #define BAND_OFF(k) ((uint64_t)(k) * band_bytes)
            #define BAND_LEN(k) (band_bytes ? (BAND_OFF(k) < len ? (len - BAND_OFF(k) < band_bytes ? len - BAND_OFF(k) : band_bytes) : 0) : len)
            // (a band is redone only when it changed: unmapped since the last upload counts, so a run never mixes changed and unchanged bands)
            #define BAND_CHANGED(k) (all || nvn_sparse_since(im->vpool, mem + off + BAND_OFF(k), BAND_LEN(k), gen, stamp))
            #define BAND_STATE(k) (!BAND_LEN(k) ? all : !BAND_CHANGED(k) ? 0 : nvn_sparse_any(im->vpool, mem + off + BAND_OFF(k), BAND_LEN(k)) ? 2 : 1)
            int any = 0;
            // A sparse residency image's tiled level (vka_sparse.c): a band is one row of 64 KB tiles. Each changed tile is bound when a page of it is mapped and unbound when
            // none is; a band with a bound tile is gathered (2) and only its bound tiles copied, the rest is left alone (0: unbound tiles read 0, no zero texels)
            int rt = res_level(im, i, band_rows, is3d ? 0 : band_bytes);   // (a 3D image is never one)
            if (bind && !rt) continue;   // (a GPU-written image's levels past the tiled ones are bound whole, vks_new; their content is the GPU's)
            if (bst_cap < nb) { free(bst); bst_cap = nb; if (!(bst = malloc(bst_cap))) { bst_cap = 0; VRED("sparse texture serial %llu: band states not allocated", (unsigned long long)im->serial); goto out; } }
            for (uint32_t k = 0; k < nb; k++) {
                if (!rt) { bst[k] = (uint8_t)BAND_STATE(k); continue; }
                int b2 = 0;
                if (BAND_CHANGED(k)) for (uint32_t tx = 0; tx < rs_ntx(im, i); tx++) {
                    uint64_t po = off + BAND_OFF(k) + (uint64_t)tx * 0x10000;
                    b2 |= vks_tile(im->rs, i, ly, tx, k, po < off + len && nvn_sparse_any(im->vpool, mem + po, 0x10000));
                }
                bst[k] = b2 ? 2 : 0;
            }
            if (bind) continue;
            for (uint32_t k = 0, k1; k < nb && cb; k = k1) {
                int st = bst[k]; k1 = k + 1;
                // The run's box: slices [z0, z1) of slab k / bands_y, block rows [y0, y1) from band k % bands_y on (a 2D level: one slab of one slice)
                uint32_t kr = k % bands_y, z0 = band_bytes ? k / bands_y * band_z : 0, z1 = band_bytes && z0 + band_z < dzl ? z0 + band_z : dzl, nz = z1 - z0;
                size_t maxrun = 16u << 20; if (maxrun < (size_t)band_rows * pitch * nz) maxrun = (size_t)band_rows * pitch * nz;
                while (k1 < nb && k1 % bands_y && (size_t)(k1 + 1 - k) * band_rows * pitch * nz <= maxrun && bst[k1] == st) k1++;
                if (!band_bytes) k1 = nb;
                uint32_t y0 = kr * band_rows, y1 = (kr + (k1 - k)) * band_rows < by ? (kr + (k1 - k)) * band_rows : by;
                if (!st) continue;
                any = 1;
                size_t sz = (size_t)(y1 - y0) * pitch * nz;
                if (st == 1 && zero_rows(im, cb, i, ly, w, h, bx, pitch, y0, y1, z0, z1)) { zeroed += sz; continue; }
                vka_span s; if (!vka_scratch(sz, 16, &s)) { VRED("sparse texture serial %llu: no scratch memory for level %u layer %u (%zu bytes)", (unsigned long long)im->serial, lv, ly, sz); goto out; }
                if (st == 1) { if (is_astc(f->vk)) for (size_t q = 0; q + 16 <= sz; q += 16) memcpy(s.ptr + q, k_astc_zero, 16); else memset(s.ptr, 0, sz); zeroed += sz; }
                else {
                    uint64_t so = off + BAND_OFF(k), sl = band_bytes ? BAND_OFF(k1) - BAND_OFF(k) : len;
                    if (so + sl > off + len) sl = off + len - so;
                    if (sl > cap) { free(part); cap = sl; if (!(part = malloc(cap))) { VRED("sparse texture serial %llu: copy of %llu bytes not allocated", (unsigned long long)im->serial, (unsigned long long)sl); goto out; } }
                    mapped += sl - nvn_sparse_copy(im->vpool, part, mem + so, sl);
                    if (is_astc(f->vk)) astc_zero_blocks(part, sl);
                    // the deswizzler reads level lv of layer ly at its offset in the whole storage, and writes row y at y * pitch: part holds just this run's bytes
                    const uint8_t *src = (const uint8_t *)((uintptr_t)part - (uintptr_t)so);
                    if (is3d ? nvn_deswizzle_box(d, lv, ly, src, s.ptr, pitch, y0, y1, z0, z1) : nvn_deswizzle_rows(d, lv, ly, src, s.ptr - (size_t)y0 * pitch, pitch, y0, y1)) {
                        VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)im->serial, d->format, d->target); goto out; }
                    up += sz;
                }
                staged += sz;
                uint32_t py0 = y0 * f->bh, py1 = y1 * f->bh > h ? h : y1 * f->bh;
                VkBufferImageCopy c = {s.off, bx * f->bw, (y1 - y0) * f->bh, {im->aspect, i, ly, 1}, {0, (int32_t)py0, (int32_t)z0}, {w, py1 - py0, nz}};
                if (rt) copy_bound(im, cb, &s, i, ly, w, h, pitch, band_rows, k, k1, y0);   // only the bound tiles (an unbound one takes no write)
                else vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
                cb = vka_up_point(cb);
            }
            #undef BAND_STATE
            #undef BAND_CHANGED
            #undef BAND_LEN
            #undef BAND_OFF
            nsub += any; if (any && !nvn_sparse_any(im->vpool, mem + off, len)) nzero++;
        }
    }
out:
    free(part); free(bst);
    // Always logged (16 times): a call that staged more than 32 MiB, the cost of a sparse texture that goes by parts larger than what is mapped
    static _Atomic int nbig; if (staged > (32u << 20) && atomic_fetch_add(&nbig, 1) < 16)
        VLOG("sparse texture serial %llu %ux%ux%u layers %u levels %u+%u of %u format %#x target %d flags %#x: one upload staged %.1f MiB (%.1f deswizzled, %.1f MiB of pages mapped behind them; %.1f MiB of zero texels in all), bands of %llu bytes at its finest level (0: the whole level), %s, frame %llu",
             (unsigned long long)im->serial, im->d.width, im->d.height, im->depth, im->layers, im->base, im->levels, im->base + im->levels, d->format, d->target, d->flags, staged / 1048576.0, up / 1048576.0, mapped / 1048576.0,
             zeroed / 1048576.0, (unsigned long long)lvl_bb, all ? "all of it" : "the parts that changed", (unsigned long long)vka_frame());
    static _Atomic int nl; if (nsub && atomic_fetch_add(&nl, 1) < 64)
        VLOGQ(tex, "sparse texture serial %llu %ux%u layers %u levels %u+%u of %u format %#x: %u levels x layers uploaded (%u with nothing mapped), %.1f MiB through staging, %.1f MiB of zero texels, %.1f MiB of pages mapped behind them%s",
             (unsigned long long)im->serial, im->d.width, im->d.height, im->layers, im->base, im->levels, im->base + im->levels, d->format, nsub, nzero, up / 1048576.0, zeroed / 1048576.0, mapped / 1048576.0, all ? "" : " (changed since the last upload)");
}
static void upload_sparse(vka_img *im, VkCommandBuffer cb, int all) {   // generation and stamp, protect the physical pages behind it, then read (nvn_mtl.m pkg_upload)
    uint64_t gen = im->vgen, stamp = im->stamp;
    im->vgen = nvn_sparse_gen(); im->stamp = nvn_dirty_now(); nvn_sparse_protect(im->vpool, (uint64_t)(uintptr_t)im->mem, im->L.size);
    upload_sparse_parts(im, cb, gen, stamp, all, 0);
}
// A GPU-written sparse texture's residency image (sparse_gpu): its tiles bound where pages are mapped and unbound where none is, nothing read (all: every tile; else those whose
// mappings changed since). Open: a tile bound again starts with what its memory slot held (the Switch keeps the physical page's content), not cleared
static void sparse_bind(vka_img *im, VkCommandBuffer cb, int all) {
    uint64_t gen = im->vgen, stamp = im->stamp;
    im->vgen = nvn_sparse_gen(); im->stamp = nvn_dirty_now();
    upload_sparse_parts(im, cb, gen, stamp, all, 1);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 24)
        VLOGQ(tex, "sparse GPU-written texture serial %llu %ux%u layers %u levels %u format %#x: tiles bound %s, %.1f MiB bound of %.1f MiB of address space", (unsigned long long)im->serial, im->w, im->h, im->layers,
             im->levels, im->d.format, all ? "at its first use" : "again (its mappings changed)", vks_img_bytes(im->rs) / 1048576.0, im->va / 1048576.0);
}
static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id);
static int *g_tdirty, g_ntd, g_tdcap; static uint8_t *g_tdflag;
typedef struct { tex_t t; view_t v; uint8_t has_v, img; uint64_t pgen; } treg_ent;   // pgen: the texture's pool's Initialize serial at registration (nvn_pool_live)
static treg_ent *g_treg; static int g_ntreg;   // indexed by host texture ID
// Direct IDs beyond the dense tables have no GPU slot. Keep only pages reached by registration.
enum { REG_PAGE = 256, REG_BUCKETS = 256, TEX_IDS = 1 << 20, SAMP_IDS = 4096 * 4 };
typedef struct reg_page { int base; struct reg_page *next; void *entries; } reg_page;
typedef struct { reg_page *bucket[REG_BUCKETS], **order; int count; } reg_pages;
static reg_pages g_high_tex, g_high_samp;
static void *page_entry(reg_pages *pages, int id, size_t size, int create) {   // g_tmu held
    int base = id & ~(REG_PAGE - 1);
    reg_page **head = &pages->bucket[(unsigned)id / REG_PAGE % REG_BUCKETS];
    reg_page *p = *head;
    while (p && p->base != base) p = p->next;
    if (!p) {
        if (!create) return NULL;
        p = calloc(1, sizeof *p + REG_PAGE * size);
        if (!p) return NULL;
        reg_page **order = realloc(pages->order, (pages->count + 1u) * sizeof *order);
        if (!order) { free(p); return NULL; }
        pages->order = order; order[pages->count++] = p;
        p->entries = p + 1; p->base = base; p->next = *head; *head = p;
    }
    return (char *)p->entries + (id - base) * size;
}
static treg_ent *direct_texture(int id) {
    if ((unsigned)id < (unsigned)g_ntreg) return &g_treg[id];
    if (id < TEX_IDS || !vka_direct_pools) return NULL;
    return page_entry(&g_high_tex, id, sizeof(treg_ent), 0);
}
static void mark_video_entries(treg_ent *entries, int count, uint64_t serial, uint32_t stride) {
    for (int i = 0; i < count; i++) if (entries[i].t.serial == serial) {
        entries[i].t.d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
        if (!entries[i].t.d.stride) entries[i].t.d.stride = stride;
    }
}
static void video_registrations(uint64_t serial, uint32_t stride) {
    if (g_ntreg > 1) mark_video_entries(g_treg + 1, g_ntreg - 1, serial, stride);
    for (int i = 0; i < g_high_tex.count; i++)
        mark_video_entries(g_high_tex.order[i]->entries, REG_PAGE, serial, stride);
}
// The image made again from texture level base (caller holds g_tmu): the old image, its memory and views go when the GPU is done with them, and the texture IDs that name it
// are written again at this submission (vka_tex_prepare); then everything is uploaded
static uint64_t g_rebase;
static void redirty_id(int id) {   // texture ID id written again at this submission (caller holds g_tmu)
    // A new resident mip range or backing image also changes the recorder's cached view.
    if (g_tver) atomic_fetch_add_explicit(&g_tver[id], 1, memory_order_release);
    dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
}
static unsigned redirty_ids(vka_img *im) {   // the texture IDs registered with im's texture, written again at this submission (caller holds g_tmu)
    unsigned nid = 0;
    for (int id = 1; id < g_ntreg; id++) {
        if (!g_treg[id].t.serial) continue;
        smap_ent *e = map_get(g_treg[id].t.serial);
        if (!e || e->im != im) continue;
        redirty_id(id);
        nid++;
    }
    return nid;
}
static int img_rebase(vka_img *im, uint32_t base, VkCommandBuffer cb) {
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem; t.pool = (pool_t *)im->vpool;   // (the pool: a sparse residency image again)
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // (made with storage use, or upgraded to it: its storage use and learned formats stay)
    vka_img *n = img_create(&t, &im->f, base);
    if (!n) return 0;
    // Going finer but the address space (which still counts this image's own) did not take it: the image stays as it is, rather than one at a coarser level or dense
    // (and a sparse image is not swapped for a dense one from a finer level: a large memory jump when only the residency image was refused)
    if ((base < im->base && (n->base >= im->base || (im->rs && !n->rs))) || (n->base == im->base && n->levels == im->levels && !!n->rs == !!im->rs)) {
        int floored = base < im->base;
        uint64_t need = n->bneed > im->va ? n->bneed : im->va + 1;   // (a start finer than im->base asks for more than im itself: n's ask may be of a coarser level)
        if (n->dcap) im->dcap = 1;   // (its dense images are capped: sparse_refresh does not make this one again)
        g_img_bytes -= n->bytes; img_destroy(n);
        if (floored) { im->bfloor = im->base; im->bneed = need; }   // (tried again once what the finer level asked for is free)
        return 0;
    }
    vka_img *old = calloc(1, sizeof *old);
    if (!old) { g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    old->serial = im->serial; old->pool_named = im->pool_named;
    old->img = im->img; old->m = im->m; old->views = im->views; old->rs = im->rs; old->va = im->va;
    uint32_t ob = im->base, ol = im->levels; uint64_t obytes = im->bytes;
    g_img_bytes -= im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf); im->w = n->w; im->h = n->h; im->levels = n->levels; im->base = n->base; im->bytes = n->bytes; im->fl = n->fl;
    im->rs = n->rs; im->va = n->va; im->rs_tw = n->rs_tw; im->rs_th = n->rs_th; im->bfloor = n->bfloor; im->bneed = n->bneed; im->dcap = n->dcap;   // (old's address space, still counted, goes back
                                                                                                                           // at its img_destroy: a finer start is tried again once enough is free)
    free(n);
    vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    // 350 (nxnative "GPU copies into a sparse pool's textures"): a sparse texture the GPU wrote (Resident Evil 4 streams its textures' levels in with buffer-to-texture copies)
    // holds content its storage does not: the GPU's writes stay in the image, not in the physical pages behind it. Made again for a newly mapped level, it was uploaded whole from
    // the page table, which put the stale storage bytes back over every level the copies had filled. The levels both images hold are copied over on the GPU instead, and the upload
    // after (sparse_refresh) leaves them alone (g_sp_keep, vka_sparse_follow.h)
    g_sp_keep = 0;
    if (im->gpu_owned) {
        uint32_t k0 = ob > im->base ? ob : im->base, k1 = ob + ol < im->base + im->levels ? ob + ol : im->base + im->levels;
        VkImageCopy rg[16]; uint32_t n = 0;
        for (uint32_t L = k0; L < k1 && n < 16; L++) {
            uint32_t w = im->w >> (L - im->base), h = im->h >> (L - im->base);
            rg[n++] = (VkImageCopy){{im->aspect, L - ob, 0, im->layers}, {0, 0, 0}, {im->aspect, L - im->base, 0, im->layers}, {0, 0, 0}, {w ? w : 1, h ? h : 1, 1}};
        }
        if (n) {
            vka_barrier(cb);
            vk.vkCmdCopyImage(cb, old->img, VK_IMAGE_LAYOUT_GENERAL, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
            vka_barrier(cb);
            g_sp_keep = k0;
            static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 16)
                VLOG("sparse texture serial %llu %ux%u format %#x, written by the GPU: made again from level %u, its levels %u..%u copied over from the image before (not read back from its storage)",
                     (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, im->base, k0, k1 - 1);
        }
    }
    if (zomb_keep_locked(old)) g_zomb[g_nzomb - 1].swapped = 1;   // (a slot may name it a little longer: slot_late_locked)
    else vka_after(vka_fence_last() + 1, img_destroy, old);
    if (V.scoped_map || V.descriptor_join) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    unsigned nid = redirty_ids(im);
    if (g_rebase++ < 32) VLOGQ(tex, "sparse texture serial %llu %ux%u format %#x: levels %u+%u → %u+%u (%.1f → %.1f MiB of image memory, %u texture IDs written again)", (unsigned long long)im->serial, im->d.width, im->d.height,
                              im->d.format, ob, ol, im->base, im->levels, obytes / 1048576.0, im->bytes / 1048576.0, nid);
    return 1;
}
// A sparse texture whose pages or mappings changed: its finest mapped level moved finer, or two or more levels coarser, → made again; else the changed parts uploaded
static void sparse_refresh(vka_img *im, VkCommandBuffer cb) {
    uint32_t vmin, b = sparse_base(im->vpool, im->mem, &im->d, &im->L, &vmin);
    if (b < im->bfloor && vks_va_free() < im->bneed) b = im->bfloor;   // (levels left out for the sparse address space; tried again once what the finer level asked for is free: a
                                                                          // rebase counts the old image's address space until it goes, vka_after, and a finer start must fit beside the current image)
    if (im->dcap && !im->rs) { uint32_t bd = dense_floor(&im->d, &im->L, b); if (bd > b) b = bd; }   // (a dense image under DM_VK_SPARSE_DENSE_MB: no rebase to a start the cap moves back)
    uint64_t part = vka_rp_prep_fence(); if (!part) part = vka_rp_fence();
    if (vmin != im->vmin) {   // the views start elsewhere: the texture IDs that name it are written again
        if (g_rebase < 32) VLOGQ(tex, "sparse texture serial %llu %ux%u format %#x: sampled from level %u (was %u)", (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, vmin, im->vmin);
        if (V.scoped_map || V.descriptor_join) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
        // Finer levels are filled by this part, but the parts still on the GPU read the slot when they run: it changes once they are done. Coarser ones are filled already
        im->swap_fence = vmin < im->vmin ? part : 0;
        im->vmin = vmin; redirty_ids(im);
    }
    // A new image (rebase): its barrier and its whole upload in the upload batch when cb is the replay's (nothing recorded before reads the new image)
    if (im->d.target != NVN_TEXTURE_TARGET_3D && (b < im->base || b >= im->base + 2)) {
        VkCommandBuffer ucb = cb && cb == vka_rp_cb() && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE;
        int made = img_rebase(im, b, ucb ? ucb : cb);
        if (made) upload_sparse(im, ucb ? ucb : cb, 1);
        g_sp_keep = 0;
        if (ucb) vka_up_end();
        if (made) { im->swap_fence = part; return; }
    }
    upload_sparse(im, cb, 0);
}
// ---------- Large images (diagnostic, DM_VK_BIGIMG_MB) ----------
// For each image of at least DM_VK_BIGIMG_MB (default 64; memrun-style runs set 16): its first GPU write (vka_img_written_at: frame and site), the draws that bound it for sampling
// (id_view), and the other textures found over its storage (a texture of the same storage and shape shares the image, same_shape; one of another shape or format gets an image
// of its own, so content drawn through one is not in the other). The ctl stats add the largest ones the GPU has not written (vka_tex_big_stats). Caller holds g_tmu
static uint64_t big_min(void) { double mb = VKA_ENVF("DM_VK_BIGIMG_MB", 64.0); return mb > 0 ? (uint64_t)(mb * 1048576.0) : UINT64_MAX; }
static int ranges_meet(const uint8_t *a, uint64_t an, const uint8_t *b, uint64_t bn) { return a && b && a < b + bn && b < a + an; }
static void ovl_add(vka_img *big, uint64_t serial) { if (big->novl < 4) big->ovl[big->novl] = serial; big->novl++; }
static void big_note(vka_img *im, const tex_t *t) {   // a new image of texture t
    uint64_t mn = big_min(); static _Atomic int nl;
    if (!t->mem || mn == UINT64_MAX) return;
    for (int i = 0; i < g_nbig; i++) { vka_img *b = g_big[i];
        if (b == im || !ranges_meet(b->mem, b->L.size, t->mem, t->L.size)) continue;
        ovl_add(b, t->serial);
        if (atomic_fetch_add(&nl, 1) < 32) VLOGQ(tex, "large image serial %llu (%ux%u format %#x, storage %p+%#llx): texture serial %llu %ux%ux%u layers %u format %#x flags %#x target %d over its storage (%p+%#llx), an image of its own%s",
            (unsigned long long)b->serial, b->w, b->h, b->d.format, (const void *)b->mem, (unsigned long long)b->L.size, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->L.layers,
            t->d.format, t->d.flags, t->d.target, (const void *)t->mem, (unsigned long long)t->L.size, im->m.z ? " (zero-shared)" : ""); }
    if (im->m.size < mn) return;
    for (int i = 0; i < g_nlive; i++) { vka_img *o = g_live[i];
        if (o == im || !ranges_meet(o->mem, o->L.size, t->mem, t->L.size)) continue;
        ovl_add(im, o->serial);
        if (atomic_fetch_add(&nl, 1) < 32) VLOGQ(tex, "large image serial %llu (%ux%u format %#x, storage %p+%#llx): made over the storage of texture serial %llu %ux%u format %#x flags %#x (%p+%#llx, %s)",
            (unsigned long long)im->serial, im->w, im->h, im->d.format, (const void *)t->mem, (unsigned long long)t->L.size, (unsigned long long)o->serial, o->w, o->h, o->d.format, o->d.flags,
            (const void *)o->mem, (unsigned long long)o->L.size, o->gpu_owned ? "GPU-written" : "not GPU-written"); }
    if (g_nbig < 64) g_big[g_nbig++] = im;
}
static void big_share(vka_img *im, const tex_t *t) {   // texture t shares im (same storage and shape)
    if (im->m.size < big_min() || t->serial == im->serial) return;
    ovl_add(im, t->serial);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOGQ(tex, "large image serial %llu (%ux%u format %#x): texture serial %llu (format %#x) of the same storage and shape shares it", (unsigned long long)im->serial,
                                                                  im->w, im->h, im->d.format, (unsigned long long)t->serial, t->d.format);
}
void vka_tex_big_stats(char *b, size_t n) {
    uint64_t mn = big_min(); if (n) b[0] = 0;
    if (mn == UINT64_MAX || !n) return;
    pthread_mutex_lock(&g_tmu);
    vka_img *top[8]; int nt = 0, all = 0;
    for (int i = 0; i < g_nlive; i++) { vka_img *im = g_live[i];
        if (im->gpu_owned || im->mode != ST_ZERO || im->from_mem || im->m.size < mn) continue;
        all++;
        int k = nt < 8 ? nt++ : 8; if (k == 8) { if (im->m.size <= top[7]->m.size) continue; k = 7; }
        while (k > 0 && top[k - 1]->m.size < im->m.size) { top[k] = top[k - 1]; k--; }
        top[k] = im; }
    size_t l = (size_t)snprintf(b, n, "large images the GPU has not written: %d", all);
    for (int i = 0; i < nt && l < n; i++) { vka_img *im = top[i];
        l += (size_t)snprintf(b + l, n - l, "; serial %llu %ux%u format %#x %.0f MiB%s, sampled by %u draws, %d refs, %u other textures over its storage", (unsigned long long)im->serial, im->w, im->h, im->d.format,
                              im->m.size / 1048576.0, im->m.z ? " zero-shared" : "", im->nsamp, im->refs, im->novl);
        for (uint32_t k = 0; k < im->novl && k < 4 && l < n; k++) { smap_ent *e = map_get(im->ovl[k]);
            l += (size_t)snprintf(b + l, n - l, "%s%llu%s", k ? " " : " (", (unsigned long long)im->ovl[k], !e || !e->im ? "?" : e->im == im ? "=" : e->im->gpu_owned ? "W" : "-"); }
        if (im->novl && l < n) l += (size_t)snprintf(b + l, n - l, ")"); }
    pthread_mutex_unlock(&g_tmu);
}

// ---------- Zero-shared images ----------
// A large image whose content is the GPU's (ST_ZERO: render targets, copy destinations, shader images) holds zeros until the GPU first writes it, and many engines make such
// targets long before they draw into them, or never: Mario Kart World 1.8.0 keeps four 16384² R8 terrain targets (341 MiB each, flags SPARSE | COMPRESSIBLE, no sparse
// residency for 8-bit formats on the Adreno 840) and about 300 MB of other cleared images that its scene never writes. On the Switch such a texture costs only its pool
// storage. So a new image of at least DM_VK_ZSHARE_MB (default 4; NVN storage bytes) that is dense, single-sampled, not 3D, not block-compressed, not linear and not a display
// texture, made with ST_ZERO content, is created with VK_IMAGE_CREATE_ALIAS_BIT and bound at offset 0 of one zeroed allocation per identical create info (vka_imgmem.c
// vka_imem_bind_zero; Vulkan's "Memory Aliasing": images of identical create info with ALIAS_BIT bound at the same offset read the memory alike). Each image's first use clears
// it to zero behind a full barrier as before (zeros onto zeros, which also sets that image's layout and the driver's compression metadata). Before its first write (vka_tex_own:
// an attachment at render-pass begin, a clear, a copy or blit destination, a buffer-to-image copy, a shader image, a CPU re-upload) it gets memory of its own (img_own): a new
// image of the same texture, cleared to zero in the upload batch (nothing recorded before reads it), swapped in place as img_storage_upgrade does (every serial and view that
// shares it follows; the recording memo and the texture IDs that name it are made again), the old one destroyed after the submission, or once its holders let it go.
// A write that comes without it is logged [RED] (vka_img_written_at). DM_VK_ZSHARE=0 (live: images made from then on): every image has memory of its own, as before
static uint64_t g_zown;
// A depth / stencil image's first content (its zero clear at its first use, img_first_use, or with the memory of its own a zero-shared one gets, img_own) is recorded into
// the submission being recorded when no pass is open there, not into the upload batch: a clear has no staging for the batch to retire. On Turnip (Adreno 840, Mainline
// Turnip v32) a depth image first cleared in the upload batch (another command buffer, earlier on the queue) and then cleared and drawn into with LRZ by a pass right after a
// pass over another depth target lost the device (docs/reference/rendering.md "Turnip hangs in the first 3D frame of a cold run"); with the clear in the pass's own command
// buffer it did not. No valid-usage rule of ours was found broken (queue order, a full barrier at the batch's end), so this is a workaround for the driver, whose cause is
// open; it holds for every driver. DM_VK_DS_FIRST_HERE=0 (live): through the upload batch, as before
static int ds_here(const vka_img *im, VkCommandBuffer cb) { return im->f.kind >= 3 && cb && cb == vka_rp_cb() && !vka_rp_is_open() && VKA_ENV("DM_VK_DS_FIRST_HERE", 1); }
static int img_own(vka_img *im, VkCommandBuffer cb) {   // caller holds g_tmu; 1 = im has memory of its own
    if (!im->m.z) return 1;
    tex_t t = {0}; t.serial = im->serial; t.mem = (uint8_t *)im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // (made with storage use, or upgraded to it)
    VkCommandBuffer ucb = !vka_scr_up && !ds_here(im, cb) && cb && cb == vka_rp_cb() && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE, rc = ucb ? ucb : cb;
    g_imkind = 1;
    vka_img *n = rc ? img_create(&t, &im->f, im->base) : NULL;   // (g_zwant is 0: memory of its own)
    g_imkind = 0;
    if (!n) { if (ucb) vka_up_end();
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("zero-shared image serial %llu %ux%u format %#x: no memory of its own (%.0f MiB%s): its writes go to the memory it shares", (unsigned long long)im->serial,
                                                                      im->w, im->h, im->d.format, im->m.size / 1048576.0, rc ? "" : ", no command buffer");
        return 0; }
    vka_img_barrier(rc, n->img, n->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageSubresourceRange rg = {n->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (n->f.kind >= 3) { VkClearDepthStencilValue z = {0, 0}; vk.vkCmdClearDepthStencilImage(rc, n->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else { VkClearColorValue z = {{0}}; vk.vkCmdClearColorImage(rc, n->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    vka_barrier(rc);
    if (ucb) vka_up_end();
    n->inited = 1;
    VkImage oi = im->img; vka_imem om = im->m; void *ov = im->views;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->bytes = n->bytes; im->fl = n->fl;
    // Moves recreate this handle from its flags and format list. The zero-shared image had different flags.
    im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf);
    n->img = oi; n->m = om; n->views = ov; n->bytes = 0;
    if (im->holds) { n->zold = im->zold; im->zold = n; }   // (a holder may read im->img unlocked: the old image stays until it lets go, vka_tex_drop)
    else vka_after(vka_fence_last() + 1, img_destroy, n);   // (after the submission being recorded, which may hold commands that read it)
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    unsigned nid = redirty_ids(im);
    vka_imem_zowned();
    if (g_zown++ < 16) VLOGQ(tex, "zero-shared image serial %llu %ux%u layers %u format %#x: memory of its own at its first write (%.1f MiB, frame %llu, %u texture IDs written again)", (unsigned long long)im->serial,
                            im->w, im->h, im->layers, im->d.format, im->bytes / 1048576.0, (unsigned long long)vka_frame(), nid);
    return 1;
}
// A render target and a separate texture object over the same block-linear bytes. Keep their normal VkImages and descriptors.
static int block_pair(vka_img *rt, vka_img *bc) {
    return bc->block_source != UINT64_MAX && (rt->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !(rt->usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
           (bc->usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
           compressed(&bc->f) && !rt->base && !bc->base && !rt->vpool && !bc->vpool &&
           rt->pool && rt->pool == bc->pool && rt->pgen && rt->pgen == bc->pgen &&
           nvn_tex_block_alias(rt->mem, &rt->d, &rt->L, bc->mem, &bc->d, &bc->L) && !img_pool_dead(rt) && !img_pool_dead(bc);
}

static void img_written_locked(vka_img *im, const char *file, int line, int kind);
// Outside rendering, in the replay command buffer (the upload batch runs ahead of earlier draws). rect is in RT texels.
static void block_copy(VkCommandBuffer cb, vka_img *rt, vka_img *bc, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rect, int store) {
    if (lv >= rt->levels) return;
    uint32_t rw = rt->w >> lv, rh = rt->h >> lv;
    if (rect.offset.x < 0 || rect.offset.y < 0 || !rect.extent.width || !rect.extent.height ||
        (uint64_t)rect.offset.x + rect.extent.width > (rw ? rw : 1) ||
        (uint64_t)rect.offset.y + rect.extent.height > (rh ? rh : 1) || !nl || (uint64_t)l0 + nl > rt->layers) return;
    uint32_t bw = bc->f.bw, bh = bc->f.bh, w = bc->w >> lv, h = bc->h >> lv;
    if (!w) w = 1;
    if (!h) h = 1;
    VkImageSubresourceLayers sub = {VK_IMAGE_ASPECT_COLOR_BIT, lv, l0, nl};
    VkOffset3D ro = {rect.offset.x, rect.offset.y, 0}, bo = {ro.x * (int)bw, ro.y * (int)bh, 0};
    VkExtent3D blocks = {rect.extent.width, rect.extent.height, 1};
    VkExtent3D texels = {blocks.width * bw, blocks.height * bh, 1};
    if (texels.width > w - bo.x) texels.width = w - bo.x;
    if (texels.height > h - bo.y) texels.height = h - bo.y;
    vka_barrier(cb);   // previous attachment/transfer writes and shader reads of either image, including a previous pass's sample of bc
    if (store && (texels.width != blocks.width * bw || texels.height != blocks.height * bh)) {
        // Separate extents for a partial final block: the RT has a whole texel there, the BC copy must end at its logical edge.
        vka_span s;
        if (!vka_scratch((VkDeviceSize)blocks.width * blocks.height * nl * bc->f.bpb, bc->f.bpb, &s)) {
            VRED_ONCE("block-texel sync: no staging for a partial edge block");
            bc->block_stale = 1; return;   // (its marker stays: the next pass must not load the stale cache over the target)
        }
        VkBufferImageCopy r = {s.off, 0, 0, sub, ro, blocks}, b = {s.off, 0, 0, sub, bo, texels};
        vk.vkCmdCopyImageToBuffer(cb, rt->img, VK_IMAGE_LAYOUT_GENERAL, s.buf, 1, &r);
        vka_barrier(cb);
        vk.vkCmdCopyBufferToImage(cb, s.buf, bc->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b);
    } else {
        // VkImageCopy.extent is in SOURCE texels. Each offset is in its own image's texels.
        VkImageCopy r = store ? (VkImageCopy){sub, ro, sub, bo, blocks} : (VkImageCopy){sub, bo, sub, ro, texels};
        vk.vkCmdCopyImage(cb, store ? rt->img : bc->img, VK_IMAGE_LAYOUT_GENERAL, store ? bc->img : rt->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    }
    vka_barrier(cb);   // copy visible to sampling, and its source read finished before a later attachment write
    vka_img_read(store ? rt : bc);
    int log = store && (!bc->gpu_owned || (vka_texstats_on() && bc->wr_frame != vka_frame()));
    if (store) {
        img_written_locked(bc, __FILE_NAME__, __LINE__, VKA_SUP_COPY);
        bc->block_source = rt->serial;
    } else if (bc->gpu_owned) img_written_locked(rt, __FILE_NAME__, __LINE__, VKA_SUP_COPY);
    else { rt->sup_again = 0; if (rt->gpu_again) gpu_written(rt); }   // restored from storage, still the CPU's
    uint64_t fence = vka_rp_fence();
    if (rt->last_fence < fence) rt->last_fence = fence;
    if (bc->last_fence < fence) bc->last_fence = fence;
    if (log) {
        VLOG("block-texel sync: RT %llu -> compressed %llu, mip %u layers %u+%u, blocks (%d,%d) %ux%u",
            (unsigned long long)rt->serial, (unsigned long long)bc->serial, lv, l0, nl, ro.x, ro.y, blocks.width, blocks.height);
    }
}
static void block_copy_all(VkCommandBuffer cb, vka_img *rt, vka_img *bc, int store) {
    for (uint32_t lv = 0; lv < rt->levels; lv++) {
        uint32_t w = rt->w >> lv, h = rt->h >> lv;
        block_copy(cb, rt, bc, lv, 0, rt->layers, (VkRect2D){{0, 0}, {w ? w : 1, h ? h : 1}}, store);
    }
}
static void block_discover(vka_img *im, VkCommandBuffer cb) {   // a new live image, after its normal initial content, under g_tmu
    int is_bc = compressed(&im->f), lk;
    if (vka_nvn2() || !im->mem || !im->pool) return;
    vka_img *written = NULL;
    int writers = 0;
    for (vka_img *o = live_first(im->mem, &lk); o; o = live_next(o, im->mem, &lk)) {
        vka_img *bc = is_bc ? im : o, *rt = is_bc ? o : im;
        if (o == im || !block_pair(rt, bc)) continue;
        rt->block_writer = 1;
        if (!is_bc && bc->block_source == im->serial) bc->block_source = 0;   // a new image of an evicted producer: the cache's blocks first (vka_tex_own)
        // A cache first made after the producer drew has missed its entire write history. Subsequent stores copy only their bounds.
        if (is_bc && rt->gpu_owned && rt->block_wrote) { written = rt; writers++; }
    }
    if (writers > 1) {
        im->block_source = UINT64_MAX;
        VRED_ONCE("block-texel sync: a new compressed texture has multiple prior GPU writers; leaving its images independent");
    } else if (writers && im->mode != ST_ZERO) {   // the CPU's blocks in its storage are kept: the target's earlier tiles stay missing there
        im->block_stale = 1;
        VRED_ONCE("block-texel sync: a new compressed texture with data in its storage over a drawn render target: not caught up");
    } else if (writers && (!cb || cb != vka_rp_cb() || vka_rp_is_open())) {   // never inside rendering (a texture ID replaced between a draw's preflight and its binding)
        im->block_stale = 1;
        VRED_ONCE("block-texel sync: a new compressed texture over a drawn render target was made inside a render pass: not caught up");
    } else if (writers) block_copy_all(cb, written, im, 1);
}
void vka_block_store(VkCommandBuffer cb, vka_img *rt, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rect) {
    pthread_mutex_lock(&g_tmu);
    int lk, found = 0;
    for (vka_img *bc = live_first(rt->mem, &lk); bc; bc = live_next(bc, rt->mem, &lk)) {
        if (!block_pair(rt, bc)) continue;
        found = 1;
        block_copy(cb, rt, bc, lv, l0, nl, rect, 1);
    }
    rt->block_writer = found;
    pthread_mutex_unlock(&g_tmu);
}
void vka_tex_own(vka_img *im, VkCommandBuffer cb) {
    if (!im || (!im->m.z && !im->block_writer)) return;
    if (!vka_up_on() && cb && cb == vka_rp_cb() && vka_rp_is_open()) vka_rp_end();   // (no upload batch: the clear goes into cb, outside a pass)
    pthread_mutex_lock(&g_tmu);
    if (img_own(im, cb) && im->block_writer && !(cb == vka_rp_cb() && vka_rp_is_open())) {
        // LOAD, masked channels and holes inside a scissor must retain the compressed cache's initial blocks (never a cache that missed the target's blocks).
        int lk, found = 0;
        for (vka_img *bc = live_first(im->mem, &lk); bc; bc = live_next(bc, im->mem, &lk))
            if (block_pair(im, bc)) {
                found = 1;
                if (bc->block_source != im->serial && !bc->block_stale) {
                    block_copy_all(cb, im, bc, 0);
                    bc->block_source = im->serial;
                }
            }
        im->block_writer = found;   // (its last partner gone: plain passes again)
    }
    pthread_mutex_unlock(&g_tmu);
}

// Adreno's low-resolution depth (LRZ) across depth buffers, after nx2android's Vulkan backend: its driver applied the LRZ of the depth buffer used before in the binning of
// later passes on other depth images and culled whole triangles (Xenoblade Chronicles 3's cloud dome, 13 Sentinels' checkerboard of stale bins there). A transfer write into
// the image a pass switches away from drops it; a one-texel read before a pass that loads its depth drops a stale one of its own. vka_draw.c rp_begin calls this before a
// pass with a depth image when DM_VK_LRZ_TOUCH=1 (experimental, live, default 0: no game here is shown to need it yet). The image switched away from is kept to this
// submission (its last fence), so the copy never meets a freed image
static void lrz_copy(VkCommandBuffer cb, vka_img *im, int write) {
    if (!im || !im->img || !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || im->samples > 1) return;   // (a multisampled image cannot be copied to a buffer)
    vka_span s; if (!vka_scratch(16, 16, &s)) return;
    VkBufferImageCopy c = {s.off, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {0, 0, 0}, {1, 1, 1}};
    vka_barrier(cb); vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, s.buf, 1, &c); vka_barrier(cb);
    if (write) { vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c); vka_barrier(cb); }   // the same texel back: unchanged
}
void vka_lrz_touch(VkCommandBuffer cb, vka_img *cur, int loads) {
    vka_img *prev = NULL;
    pthread_mutex_lock(&g_tmu);
    if (g_lrz_prev && g_lrz_prev != cur) { prev = g_lrz_prev; uint64_t f = vka_fence_last() + 1; if (prev->last_fence < f) prev->last_fence = f; }
    g_lrz_prev = cur;
    pthread_mutex_unlock(&g_tmu);
    if (prev) lrz_copy(cb, prev, 1);
    if (loads) lrz_copy(cb, cur, 0);
}

// ---------- Soft textures (vka_soft.h; profile tex_soft) ----------
// How many of the finest levels a soft texture leaves out: DM_VK_TEX_SOFT_LEVELS (live, 1 by default, 2 with DM_VK_RAM_SAVER=2 from older settings (Strong); 1 to 3; Game settings ›
// Texture detail: Softer 1, Softest 2), leaving at least two levels. Each level out quarters what
// is left: 1 keeps a quarter of the texture, 2 a sixteenth. For a game whose textures in use alone overrun memory (Mario Kart World on a 12 GB device: 3.9 GB of images in use)
static uint32_t soft_levels(uint32_t levels) {
    uint32_t n = (uint32_t)VKA_ENV("DM_VK_TEX_SOFT_LEVELS", VKA_ENV("DM_VK_RAM_SAVER", 0) >= 2 ? 2 : 1); if (n < 1) n = 1; if (n > 3) n = 3;
    return levels > 2 && n > levels - 2 ? levels - 2 : n;
}
static uint32_t d_levels_of(const tex_t *t) { return t->d.levels ? (uint32_t)t->d.levels : 1; }
// A large block-compressed texture from the game's files (vksoft_candidate, with content from its storage: ST_TRACK / ST_FILL) is an image from texture level 1 (img_create's
// base, the mechanism a sparse texture's left-out levels use): uploads deswizzle texture level image level + base (upload_, upload_mt), views, render targets and copies map
// texture levels through vka_img_lv / vksoft_view, and a view of level 0 starts at level 1 while a copy of level 0 is skipped. What the game sees differently: softer texels
// where level 0 would be sampled, and a size query, an explicit level of detail or a texel fetch with a level in a shader sees the image's numbering (one level lower, half
// the size), as for sparse textures. A copy out of a soft texture, or into its level 0, makes it whole first (soft_harden: a new image from level 0, uploaded from its
// storage, swapped in place as img_own does), and its storage stays whole for every texture made over it from then on. Ported from plumber-racer-2 (MIT, copyright seedds:
// nvn_mtl.m tex_soft, tex_soft_level, soft_harden). Not ported: tex_soft_release / soft_sweep, which give the guest pages only level 0 holds back to the system. On Android
// a texture's pool is placed Vulkan memory once the GPU has an address in it (vka_mem.c): one VkDeviceMemory, committed when allocated, mapped at the pool's address, so
// dropping those pages (madvise) frees nothing; releasing them would take splitting the pool's allocation (open). DM_VK_TEX_SOFT=0 / 1 overrides the profile (live: images made from then on)
static int soft_on(void) {
    // The profile's tex_soft (Mario Kart World: memory; Ocarina of Time: fewer image-making hitches); DM_VK_TEX_SOFT=0 / 1 wins (Game settings › Texture detail)
    int on = VKA_ENV("DM_VK_TEX_SOFT", vklr_strong(VKA_ENV("DM_VK_RAM_SAVER", 0)) ? 1 : DM_GAME_TEX_SOFT) != 0;   // (RAM saver Strong: on in every game)
    static _Atomic int logged; if (on && !atomic_exchange(&logged, 1)) VLOGQ(tex, "soft textures: large block-compressed textures from the game's files kept without their finest level (profile tex_soft or Texture detail; DM_VK_TEX_SOFT=0, Full, turns it off)");
    return on;
}
static int soft_want(const tex_t *t, const vka_fmt *f, int mode) {   // caller holds g_tmu
    if (mode != ST_TRACK && mode != ST_FILL) return 0;
    const nvn_texdesc *d = &t->d;
    vksoft_tex c = {(uint32_t)d->width, (uint32_t)d->height, (uint32_t)d->levels, d->samples > 1 ? (uint32_t)d->samples : 1, f->bw, t->has_layout, t->mem != NULL,
                    d->target == NVN_TEXTURE_TARGET_2D || d->target == NVN_TEXTURE_TARGET_2D_ARRAY, t->pool && pool_sparse(t->pool),
                    (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0};
    return f->kind < 3 && vksoft_candidate(&c) && !vksoft_has(&g_soft_hard, (uint64_t)(uintptr_t)t->mem) && soft_on();
}
static void soft_line(char *b, size_t n) {   // caller holds g_tmu
    snprintf(b, n, "soft textures: %llu now without their finest level, %.1f MiB of storage left out of their images (%llu made, %llu made whole again: the game copied from them)",
             (unsigned long long)g_soft_n, g_soft_bytes / 1048576.0, (unsigned long long)g_soft_made, (unsigned long long)g_soft_whole);
}
static void soft_note(vka_img *im, const tex_t *t) {   // a new soft image (caller holds g_tmu)
    if (!im->base) return;   // (img_create_ starts it at 0 when it could not; DM_VK_TEX_SOFT_LEVELS may start it at 2 or 3)
    im->soft = 1; im->soft_saved = vksoft_saved(nvn_tex_level_offset(&t->d, im->base ? im->base : 1), im->layers);
    g_soft_n++; g_soft_bytes += im->soft_saved; g_soft_made++;
    if (g_soft_made <= 4) VLOGQ(tex, "soft texture serial %llu %ux%u layers %u levels %u format %#x: an image of its levels %u-%u (%.1f MiB of storage left out)", (unsigned long long)t->serial,
                               t->d.width, t->d.height, im->layers, t->d.levels, t->d.format, im->base, t->d.levels - 1, im->soft_saved / 1048576.0);
    if (!(g_soft_made & (g_soft_made - 1)) || !(g_soft_made % 1024)) { char b[300]; soft_line(b, sizeof b); VLOGQ(tex, "%s", b); }   // (1, 2, 4, ... and every 1024th; the ctl stats print it too)
}
void vka_tex_soft_stats(char *b, size_t n) { pthread_mutex_lock(&g_tmu); soft_line(b, n); pthread_mutex_unlock(&g_tmu); }

// ---------- Where the image memory goes (diagnostic, the ctl stats) ----------
// The live images by content and by why the cache keeps them (vktl_evictable's reasons), and the largest ones: for a game whose images in use overrun memory (Mario Kart World,
// 3.9 GB on a 12 GB device) this says which lever helps - smaller texture assets (soft textures, compressed or resized), render targets (resolution), or images kept by a rule
static int g_psi_shrink;    // the pressure policy is pressed past its shrink mark, or MemAvailable under DM_VK_IMG_GPU_AVAIL_MB, at the last update: GPU-written images may go too (vktl_gpu_gate, vktl_evictable)
static uint64_t g_load_end_ns;
// Uploads and the spare worker run without g_tmu. Publish only the deadline, never the cache state.
static _Atomic uint64_t g_stage_until;
// Use the same low working set as load eviction, but react after one batch of new images.
// This only controls temporary memory. Eviction of live images still needs the full load test.
static void stage_update(const vktl_load *l, uint64_t made, uint64_t now) {
    uint64_t until = atomic_load_explicit(&g_stage_until, memory_order_relaxed);
    if (l->on || (l->frame && made - l->made >= 16 * VKTL_MIB)) until = UINT64_MAX;
    else if (until == UINT64_MAX) until = now + VKTL_LOAD_TAIL_NS;
    else if (until <= now) until = 0;
    atomic_store_explicit(&g_stage_until, until, memory_order_relaxed);
}
int vka_load_staging(void) {
    uint64_t until = atomic_load_explicit(&g_stage_until, memory_order_relaxed);
    return until && vktl_load_stage(VKA_ENV("DM_VK_RAM_SAVER", 0), VKA_ENV("DM_VK_IMG_LOAD_STAGE", 1),
                                    until, until == UINT64_MAX ? 0 : now_ns());
}
static vktl_load g_img_load;   // a loading screen (vktl_load_update), as of the last limit update
static int g_img_pinned;    // DM_VK_IMG_LIMIT_MB is set: the pinned limit replaces the policy's rule, its working set and its guard (vktl_ws_active)
// The texture cache's switches (vka_texlimit.h): DM_VK_IMG_RESERVE_MB picks the RAM reserve's rule, DM_VK_IMG_PSI the pressure policy, and the three marks its thresholds
static vktl_cfg img_cfg(void) {
    vktl_cfg c = vktl_cfg_default();
    c.mb = VKA_ENV("DM_VK_IMG_RESERVE_MB", 0);
    c.psi = VKA_ENV("DM_VK_IMG_PSI", 1);
    c.hold = VKA_ENVF("DM_VK_IMG_PSI_HOLD", VKTL_PSI_HOLD);
    c.ease = VKA_ENVF("DM_VK_IMG_PSI_EASE", VKTL_PSI_EASE);
    c.shrink = VKA_ENVF("DM_VK_IMG_PSI_SHRINK", VKTL_PSI_SHRINK);
    c.saver = VKA_ENV("DM_VK_RAM_SAVER", 0);
    c.deficit = VKA_ENV("DM_VK_IMG_DEFICIT", -1);   // (-1: on while the file-backed pools are counted, vktl_fb_counted)
    return vktl_cfg_check(c);   // (vktl_cfg_check: a hold mark at or under the ease mark flaps, so the defaults fill in for it)
}
// The file-backed pools' bytes for the RAM rule (vktl_in fb_bytes); DM_VK_IMG_FB_AVAIL=0 (live): 0, so they count as free memory as before 2026-12-06
static uint64_t img_fb_bytes(void) { return VKA_ENV("DM_VK_IMG_FB_AVAIL", 1) ? vka_fileback_bytes() : 0; }
enum { IK_GPU, IK_ZERO_SHARED, IK_BC, IK_RAW, IK_SPARSE, IK_CLEARED, IK_N };
static const char *const ik_name[IK_N] = {"GPU-written", "zero-shared, not yet written", "from storage, block-compressed", "from storage, uncompressed", "sparse", "cleared, never written"};
enum { IR_HELD, IR_NEW, IR_FENCE, IR_RECENT, IR_WS, IR_GPU_GRACE, IR_EVICTABLE, IR_N };
static const char *const ir_name[IR_N] = {"held", "never used", "GPU not done", "used in the last 2 frames", "in the working set", "GPU-written, kept", "evictable"};
static int img_kind(const vka_img *im) {
    if (im->gpu_owned) return IK_GPU;
    if (im->m.z) return IK_ZERO_SHARED;
    if (im->mode == ST_SPARSE || im->rs) return IK_SPARSE;
    if (im->mode == ST_TRACK || im->mode == ST_FILL) return im->f.bw > 1 ? IK_BC : IK_RAW;
    return IK_CLEARED;
}
// Whether the prune would skip this image for the working set, with the switches in force: what makes IR_WS (vktl_skip_ws, the same predicate the prune loop calls)
static int ws_kept(uint64_t cur, uint64_t last) { vktl_cfg c = img_cfg(); return vktl_skip_ws(&c, g_img_pinned > 0, cur, last); }
// DM_VK_IMG_GPU_REDRAWN (live, default 1): only GPU-written images the game draws again before reading may go under pressure (vktl_gpu_redrawn); 0 = any, as before 2026-12-07
// A level child is drawn through its parent (img_written_locked writes the parent's frames): the parent's writes, the child's own reads
static int gpu_redrawn(const vka_img *im) { const vka_img *w = im->par ? im->par : im;
    return !VKA_ENV("DM_VK_IMG_GPU_REDRAWN", 1) || vktl_gpu_redrawn(im->last_frame, w->wr_frame, w->wr_prev, VKTL_KEEP_FRAMES); }
static int gpu_allowed(const vka_img *im) {
    return g_psi_shrink || (g_img_load.on && vktl_load_gpu(&g_img_load, im->wr_run, VKA_ENV("DM_VK_IMG_LOAD_GPU", 0),
                                                          atomic_load_explicit(&im->gpu_history, memory_order_relaxed)));
}
static int img_keep_reason(const vka_img *im, uint64_t cur, uint64_t done, int ws) {   // ws: vktl_skip_ws says this image is the working set
    if (im->holds) return IR_HELD;
    if (!im->last_frame || cur <= im->last_frame) return IR_NEW;
    if (im->last_fence && done < im->last_fence) return IR_FENCE;
    uint64_t age = cur - im->last_frame;
    if (age < VKTL_KEEP_FRAMES) return IR_RECENT;
    if (ws) return IR_WS;
    if (im->gpu_owned && !(gpu_allowed(im) && age >= VKTL_GPU_FRAMES && gpu_redrawn(im))) return IR_GPU_GRACE;
    return IR_EVICTABLE;
}
void vka_tex_kind_log(void) {
    pthread_mutex_lock(&g_tmu);
    uint64_t cur = vka_frame(), done = vka_done(), kb[IK_N] = {0}, rb[IR_N] = {0}, kr[IK_N][IR_N] = {{0}}, soft_b = 0, bc_big = 0;
    int kn[IK_N] = {0}, rn[IR_N] = {0}, soft_n = 0;
    enum { TOP = 16 }; vka_img *top[TOP]; int nt = 0;
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i]; int k = img_kind(im), r = img_keep_reason(im, cur, done, ws_kept(cur, im->last_frame));
        kb[k] += im->bytes; kn[k]++; rb[r] += im->bytes; rn[r]++; kr[k][r] += im->bytes;
        if (im->soft) { soft_n++; soft_b += im->bytes; } else if (k == IK_BC && im->bytes >= 4 * 1048576ull) bc_big += im->bytes;
        int j = nt < TOP ? nt++ : TOP; if (j == TOP) { if (im->bytes <= top[TOP - 1]->bytes) continue; j = TOP - 1; }
        while (j > 0 && top[j - 1]->bytes < im->bytes) { top[j] = top[j - 1]; j--; }
        top[j] = im;
    }
    char b[1600]; size_t l = (size_t)snprintf(b, sizeof b, "ctl: images by content, frame %llu:", (unsigned long long)cur);
    for (int k = 0; k < IK_N && l < sizeof b; k++) {
        if (!kn[k]) continue;
        l += (size_t)snprintf(b + l, sizeof b - l, " %s %.0f MiB (%d;", ik_name[k], kb[k] / 1048576.0, kn[k]);
        for (int r = 0; r < IR_N && l < sizeof b; r++) if (kr[k][r]) l += (size_t)snprintf(b + l, sizeof b - l, " %s %.0f", ir_name[r], kr[k][r] / 1048576.0);
        if (l < sizeof b) l += (size_t)snprintf(b + l, sizeof b - l, ");");
    }
    VLOG("%s", b);
    l = (size_t)snprintf(b, sizeof b, "ctl: images by why they stay:");
    for (int r = 0; r < IR_N && l < sizeof b; r++) l += (size_t)snprintf(b + l, sizeof b - l, " %s %.0f MiB (%d);", ir_name[r], rb[r] / 1048576.0, rn[r]);
    if (l < sizeof b) snprintf(b + l, sizeof b - l, " soft textures %.0f MiB (%d); block-compressed from storage, 4 MiB or more and not soft, %.0f MiB", soft_b / 1048576.0, soft_n, bc_big / 1048576.0);
    VLOG("%s", b);
    for (int i = 0; i < nt; i++) {
        vka_img *im = top[i];
        VLOG("ctl: image %d: serial %llu %ux%ux%u layers %u levels %u (from %u) format %#x vk %d samples %u, %.1f MiB, %s, %s (last used %lld frames ago), %d holds, sampled by %u draws%s%s",
             i + 1, (unsigned long long)im->serial, im->w, im->h, im->depth, im->layers, im->levels, im->base, im->d.format, (int)im->f.vk, im->samples, im->bytes / 1048576.0,
             ik_name[img_kind(im)], ir_name[img_keep_reason(im, cur, done, ws_kept(cur, im->last_frame))], im->last_frame ? (long long)(cur - im->last_frame) : -1LL, im->holds, im->nsamp,
             im->soft ? ", soft" : "", im->is_video ? ", video" : "");
    }
    // The GPU-written images kept by rule (IR_GPU_GRACE), by shape: the largest groups, with how long ago the first and the last of each were used
    struct { const vka_img *im; int n; uint64_t b, lo, hi; } g[96]; int ng = 0;
    for (int i = 0; i < g_nlive; i++) {
        const vka_img *im = g_live[i]; if (img_keep_reason(im, cur, done, ws_kept(cur, im->last_frame)) != IR_GPU_GRACE) continue;
        int k = 0; while (k < ng && !(g[k].im->w == im->w && g[k].im->h == im->h && g[k].im->layers == im->layers && g[k].im->levels == im->levels && g[k].im->d.format == im->d.format)) k++;
        uint64_t age = cur - im->last_frame;
        if (k == ng) { if (ng == 96) continue; g[ng].im = im; g[ng].n = 0; g[ng].b = 0; g[ng].lo = g[ng].hi = age; ng++; }
        g[k].n++; g[k].b += im->bytes; if (age < g[k].lo) g[k].lo = age; if (age > g[k].hi) g[k].hi = age;
    }
    for (int t = 0; t < 12 && t < ng; t++) {
        int m = t; for (int k = t + 1; k < ng; k++) if (g[k].b > g[m].b) m = k;
        __typeof__(g[0]) x = g[t]; g[t] = g[m]; g[m] = x;
        VLOG("ctl: kept GPU-written: %d of %ux%u layers %u levels %u vk %d: %.1f MiB, unused for %llu to %llu frames", g[t].n, g[t].im->w, g[t].im->h, g[t].im->layers, g[t].im->levels,
             (int)g[t].im->f.vk, g[t].b / 1048576.0, (unsigned long long)g[t].lo, (unsigned long long)g[t].hi);
    }
    uint64_t keep_bytes = 0; for (int i = 0; i < g_npark; i++) if (g_park[i].keep) keep_bytes += g_park[i].im->bytes;
    VLOG("ctl: parked images (DM_VK_IMG_PARK %d frames): %d now (%d kept until their storage is reused, %.1f MiB: DM_VK_IMG_PARK_DRAWN_ONCE %d; drawn once %.1f/%d MiB), %llu parked, %llu taken again, %llu let go (%llu for a new image over their storage, %llu as the CPU wrote theirs), %llu unused ones the CPU wrote let go; "
         "GPU-written images overwritten since their last use let go (DM_VK_IMG_SUPERSEDE %d): %llu, %.0f MiB, Strong park drops %llu",
         park_frames(), g_npark, g_npark_keep, keep_bytes / 1048576.0, VKA_ENV("DM_VK_IMG_PARK_DRAWN_ONCE", 1), g_park_once_bytes / 1048576.0, park_once_mb(), (unsigned long long)g_park_n, (unsigned long long)g_park_revived,
         (unsigned long long)g_park_expired, (unsigned long long)g_park_reused, (unsigned long long)g_park_stale, (unsigned long long)g_unused_n, supersede_on(),
         (unsigned long long)g_sup_n, g_sup_b / 1048576.0, (unsigned long long)g_park_pressure);
    pthread_mutex_unlock(&g_tmu);
    vka_sup_report();
    made_log();
}
// The image of a soft texture made again from level 0 and uploaded whole from its storage, swapped in place (every serial and view that shares it follows; the texture IDs
// that name it are written again); the old image goes after the submission being recorded, or once its holders let it go. Caller holds nvn_pool_use and g_tmu; 1 = whole
static int soft_harden(vka_img *im, VkCommandBuffer cb, const char *why) {
    if (!im->soft) return 1;
    vksoft_add(&g_soft_hard, (uint64_t)(uintptr_t)im->mem);   // (textures made over this storage from now on are whole)
    if (img_pool_dead(im)) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("soft texture serial %llu %ux%u format %#x: %s, but its pool was finalized: its finest level cannot be read again (that copy of it is skipped)",
                                                                                   (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, why); return 0; }
    tex_t t = {0}; t.serial = im->serial; t.mem = (uint8_t *)im->mem; t.d = im->d; t.L = im->L;
    VkCommandBuffer ucb = !vka_scr_up && cb && cb == vka_rp_cb() && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE, rc = ucb ? ucb : cb;
    vka_img *n = rc ? img_create(&t, &im->f, 0) : NULL;
    if (!n) { if (ucb) vka_up_end();
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("soft texture serial %llu %ux%u format %#x: %s, but no whole image was made%s: its finest level stays out (that copy of it is skipped)",
                                                                  (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, why, rc ? "" : " (no command buffer)");
        return 0; }
    if (im->gpu_owned) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("soft texture serial %llu: %s after the GPU wrote it: made whole from its storage, which does not hold those writes (open)", (unsigned long long)im->serial, why); }
    VkImage oi = im->img; vka_imem om = im->m; void *ov = im->views; uint64_t ob = im->bytes; uint32_t ow = im->w, oh = im->h;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->bytes = n->bytes; im->w = n->w; im->h = n->h; im->levels = n->levels; im->base = 0;
    im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf); im->fl = n->fl; im->pool_fit = n->pool_fit;   // (the new image's format list, as img_storage_upgrade takes it)
    n->img = oi; n->m = om; n->views = ov; n->bytes = 0; g_img_bytes -= ob;
    if (im->holds) { n->zold = im->zold; im->zold = n; }   // (a holder may read im->img unlocked: the old image stays until it lets go, vka_tex_drop)
    else vka_after(vka_fence_last() + 1, img_destroy, n);   // (after the submission being recorded, which may hold commands that read it)
    im->soft = 0; g_soft_n--; g_soft_bytes -= im->soft_saved; g_soft_whole++;
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    unsigned nid = redirty_ids(im);
    vka_img_barrier(rc, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    if (im->track) upload_tracked(im, &t, rc, 0); else upload_fill(im, &t, rc);
    VkCommandBuffer ec = vka_up_cur(rc); if (ec) vka_barrier(ec);
    if (ucb) { vka_up_point(vka_up_cur(ucb)); vka_up_end(); }
    if (g_soft_whole <= 4 || !(g_soft_whole & (g_soft_whole - 1)))
        VLOGQ(tex, "soft texture serial %llu %ux%u layers %u format %#x: %s: made whole (%ux%u → %ux%u, %.1f → %.1f MiB, %u texture IDs written again; %llu so far)", (unsigned long long)im->serial,
             im->d.width, im->d.height, im->layers, im->d.format, why, ow, oh, im->w, im->h, ob / 1048576.0, im->bytes / 1048576.0, nid, (unsigned long long)g_soft_whole);
    return 1;
}
void vka_tex_soft_copy(vka_img *im, int dst_level, VkCommandBuffer cb) {
    if (!im || !im->soft || dst_level > 0) return;   // (soft changes on the recording thread only; a copy into level 1 or coarser goes into the image's levels: vka_img_lv)
    if (!vka_up_on() && cb && cb == vka_rp_cb() && vka_rp_is_open()) vka_rp_end();   // (no upload batch: the upload goes into cb, outside a pass)
    nvn_pool_use(1); pthread_mutex_lock(&g_tmu);   // (the upload reads guest storage: no pool is finalized under it; taken before g_tmu, as vka_tex_prepare does)
    soft_harden(im, cb, dst_level < 0 ? "the game copies from it" : "the game copies into its finest level");
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}

// The storage of a texture about to get its first image from it, read ahead (MADV_WILLNEED) once its mode and levels are known, before the image is made and the deswizzle
// reads it: a file-backed pool's page the kernel dropped (DM_MEM_FILEBACK) was read back from flash by the deswizzle's faults one read-around window at a time, each
// behind the game's own loading. Asked for at once, the reads go to the device together. Ocarina of Time on the Thor: 75% of the replay thread's major faults were the
// deswizzle's loads, and the frames with the most were the worst (878 in an 856 ms frame, 657 in 568 ms; 2026-12-07). A file's readahead takes at most one window a call
// (max of read_ahead_kb and the device's I/O size), so the range is asked for in pieces of 128 KiB, under any device's window. Anonymous memory in swap is read back
// by the call itself (zram: the same work as the faults); a device mapping (placed pools) takes no readahead. from: the first byte uploaded (a soft image's level 1).
// The calls are made by a thread of their own, vk-ahead: they take their pages from memory first, which under pressure held the replay thread 10-90 ms a texture (Ocarina
// of Time with a 12 GB device's memory, 2026-12-10). A hint: more than RA_N waiting are dropped, and a range the game gave back meanwhile is refused by the kernel.
// DM_VK_TEX_WILLNEED=0 (live): not asked
// A layered texture keeps every level in each layer (nvn_tex_layout: size = layers × layer_size, level offsets within a layer), so its range is asked for layer by layer:
// from the first level uploaded to the layer's end. One range to the texture's end also read the skipped levels of layers 1 up (Ocarina's 90-layer ASTC arrays at Zora
// River, uploaded from level 1: ~79 MiB of read-ahead a pair that nothing uploads, 2026-12-11). One queue entry a texture: n ranges step bytes apart
typedef struct { ra_range r; const void *pool; int slot; } ra_job;
typedef struct {
    unsigned groups, ids, eligible, queued, dup, cap, drop, suppressed, reads, covered, started;
    uint64_t bytes, lead, issue, maj, min, ns, covered_ns;
} ra_stats;
static ra_stats g_as;   // g_tmu
static _Atomic unsigned g_ra_stale;
static _Atomic uint64_t g_ra_helper_maj, g_ra_helper_min;
static struct {
    pthread_mutex_t mu; pthread_cond_t cv;
    ra_job q[RA_N]; unsigned at, n; int up; uintptr_t pg;
    ra_book book;   // only the extra hints, until both the helper and the draw finish
} g_ra = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void *ra_main(void *x) {
    (void)x; pthread_setname_np(pthread_self(), "vk-ahead");
    enum { PIECE = 128 << 10 };
    const uintptr_t pg = g_ra.pg;   // (set before the thread is made)
    for (;;) {
        pthread_mutex_lock(&g_ra.mu); while (!g_ra.n) pthread_cond_wait(&g_ra.cv, &g_ra.mu);
        ra_job j = g_ra.q[g_ra.at]; g_ra.at = (g_ra.at + 1) % RA_N; g_ra.n--;
        pthread_mutex_unlock(&g_ra.mu);
        int live = 1;
        for (uint32_t i = 0; live && i < j.r.n; i++) {
            uintptr_t start = (j.r.a + i * j.r.step) & ~(pg - 1), e = (j.r.e + i * j.r.step + pg - 1) & ~(pg - 1);
            for (uintptr_t a = start; a < e; a += PIECE) {
                if (j.slot >= 0) {
                    nvn_pool_use(1);
                    live = nvn_pool_live(j.pool, NULL, NULL) == j.r.gen;
                    if (live && !i && a == start) {
                        pthread_mutex_lock(&g_ra.mu);
                        g_ra.book.h[j.slot].started = now_ns();
                        pthread_mutex_unlock(&g_ra.mu);
                    }
                }
                if (live) madvise((void *)a, e - a < PIECE ? e - a : PIECE, MADV_WILLNEED);
                if (j.slot >= 0) nvn_pool_use(0);
                if (!live) { atomic_fetch_add(&g_ra_stale, 1); break; }
            }
        }
        if (j.slot >= 0) {
            pthread_mutex_lock(&g_ra.mu); ra_release(&g_ra.book, j.slot, 1); pthread_mutex_unlock(&g_ra.mu);
        }
    }
    return NULL;
}
static ra_range ra_source(const tex_t *t, uint64_t from, uint64_t gen) {
    uint64_t ls = t->L.layer_size, end = t->L.size, step = 0; uint32_t n = 1;
    if (from && ls && ls < t->L.size) { n = (uint32_t)(t->L.size / ls); end = step = ls; }
    return (ra_range){(uintptr_t)t->mem + from, (uintptr_t)t->mem + end, step, n, gen};
}
static void ra_send(const tex_t *t, ra_range r, int early) {
    pthread_mutex_lock(&g_ra.mu);
    if (!g_ra.pg) g_ra.pg = (uintptr_t)sysconf(_SC_PAGESIZE);
    if (!g_ra.up) { pthread_t th; g_ra.up = !pthread_create(&th, NULL, ra_main, NULL); if (g_ra.up) pthread_detach(th); }
    int slot = -1;
    if (r.gen && (slot = ra_find(&g_ra.book, r)) >= 0) {
        if (early) { g_ra.book.h[slot].group = 1; g_as.dup++; }
        else {
            g_as.suppressed++;
            if (touch_active() && g_ra.book.h[slot].group) g_touch.slot = slot;
        }
    } else if (!g_ra.up || g_ra.n == RA_N) {
        if (early || r.gen) g_as.drop++;
    } else if (early && (slot = ra_book_hint(&g_ra.book, r, g_ra.pg)) < 0) {
        if (slot == RA_CAP) g_as.cap++; else g_as.drop++;
    } else {
        if (early) {
            ra_hint *h = &g_ra.book.h[slot];
            h->queued = now_ns(); g_as.queued++; g_as.bytes += h->bytes;
        }
        unsigned k = (g_ra.at + g_ra.n++) % RA_N;
        g_ra.q[k] = (ra_job){r, t->pool, slot};
        pthread_cond_signal(&g_ra.cv);
    }
    pthread_mutex_unlock(&g_ra.mu);
}
static inline int ahead_mode(void) {
    int mode = VKA_ENV("DM_VK_AHEAD_GROUP", 1);
    return mode == 1 || mode == 2 ? mode : 0;
}
static void src_willneed(const tex_t *t, uint64_t from) {
    if (!t->mem || from >= t->L.size || (t->pool && pool_sparse(t->pool)) || !VKA_ENV("DM_VK_TEX_WILLNEED", 1)) return;
    uint64_t gen = ahead_mode() == 1 ? nvn_pool_live(t->pool, NULL, NULL) : 0;
    ra_send(t, ra_source(t, from, gen), 0);
}

// Same storage and level bounds as a sampled first use. No speculative storage_mode (it can fault in the
// source), no cpuw_take, no image creation. Unknown producers, aliases and upgrades wait for the real get.
static void ra_sample(int id) {
    const treg_ent *e = direct_texture(id);
    if (!e || e->img || !e->pgen || !e->t.serial || map_get(e->t.serial)) return;
    const tex_t *t = &e->t;
    unsigned pf; int sp, lk; vka_fmt f;
    if (!t->mem || !t->L.size || nvn_pool_live(t->pool, &pf, &sp) != e->pgen || sp ||
        (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) ||
        t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER || !vka_fmt_of(t->d.format, &f) || f.kind >= 3) return;
    if (!t->has_layout && !vksm_get(&g_cpuw, t->serial) && !DM_GAME_TEX_DIRTY_UPLOAD && !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR)) return;
    for (vka_img *o = live_first(t->mem, &lk); o; o = live_next(o, t->mem, &lk)) if (o->mem == t->mem) return;
    if (dm_codec_is_video_mem(t->mem, t->L.size, NULL) || probe_gpu((uintptr_t)t->mem, t->L.size) || dm_guest_unmapped((uintptr_t)t->mem, t->L.size)) return;
    uint32_t base = soft_want(t, &f, ST_TRACK) ? soft_levels(d_levels_of(t)) : 0;
    g_as.eligible++;
    ra_send(t, ra_source(t, nvn_tex_level_offset(&t->d, base), e->pgen), 1);
}
int vka_tex_ahead(const int *ids, int n) {
    int mode = ahead_mode();
    if (!mode || !VKA_ENV("DM_VK_TEX_WILLNEED", 1)) return 0;
    nvn_pool_use(1); pthread_mutex_lock(&g_tmu);
    if (img_pressed()) {
        // Mode 2 measures the same group with only the usual first-use hints (src_willneed).
        g_group = mode; g_as.groups++; g_as.ids += n;
        if (mode == 1) for (int i = 0; i < n; i++) ra_sample(ids[i]);
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
    return g_group;
}
void vka_tex_ahead_end(void) {
    int mode = g_group;
    g_group = 0;
    if (mode != 1) return;
    pthread_mutex_lock(&g_ra.mu);
    for (int i = 0; i < RA_N; i++) if (g_ra.book.h[i].group) ra_release(&g_ra.book, i, 0);
    pthread_mutex_unlock(&g_ra.mu);
}
static void ra_finish(void) {
    atomic_store_explicit(&g_touch.active, 0, memory_order_relaxed);
    if (!g_touch.ns || !g_touch.first) return;
    g_as.reads++; g_as.ns += g_touch.ns; g_as.maj += g_touch.maj; g_as.min += g_touch.min;
    if (g_touch.slot < 0) return;
    pthread_mutex_lock(&g_ra.mu);
    ra_hint h = g_ra.book.h[g_touch.slot];
    pthread_mutex_unlock(&g_ra.mu);
    if (!h.queued || h.queued > g_touch.first) return;
    g_as.covered++; g_as.covered_ns += g_touch.ns; g_as.lead += g_touch.first - h.queued;
    if (h.started && h.started <= g_touch.first) { g_as.started++; g_as.issue += g_touch.first - h.started; }
}
// The content a new image of t starts with (storage_mode), decided before the image is made (vka_tex_get: a zero-shared image is made only for ST_ZERO)
static int first_mode(const tex_t *t, const vka_fmt *f, int cpu) {
    int samples = t->d.samples > 1 ? t->d.samples : 1, vpool = t->pool && pool_sparse(t->pool);
    uint64_t seen; uint8_t *c = samples == 1 && t->mem && !vpool ? gw_content(t->mem, t->L.size, &seen) : NULL;   // the content the mode's "holds data" checks look at
    int mode = samples == 1 ? storage_mode(t, c ? c : t->mem, f, cpu, g_first_sampled) : ST_ZERO;
    free(c);
    return mode;
}
static void img_first_use(vka_img *im, const tex_t *t, VkCommandBuffer cb, int mode) {
    if (idlog_serial(t->serial)) VLOG("id log: frame %llu serial %llu image made: first content %s", (unsigned long long)vka_frame(), (unsigned long long)t->serial,
                                      mode == ST_ZERO ? "zeros (GPU content)" : mode == ST_FILL ? "its storage, uploaded once" : mode == ST_TRACK ? "its storage, tracked" : "its sparse pages");
    vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    im->inited = 1; im->first_fence = vka_rp_fence();   // (its first content is recorded below, into this part or an upload batch sent before it)
    if (mode != ST_ZERO) im->from_mem = 1;
    if (mode == ST_TRACK && im->d.flags == NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT && im->levels > 1) im->mip_pgen = im->pgen;
    im->mode = (uint8_t)mode;
    if (im->rs && mode == ST_ZERO && sparse_gpu(t, &im->f)) { im->vbind = 1; sparse_bind(im, cb, 1); }   // (a GPU-written sparse texture: its tiles bound before the clear below)
    // (an upload into the upload batch may send it and go on in the next one: vka_up_cur is where it ended; NULL: none could be begun after a GPU hang)
    if (mode == ST_TRACK) { im->track = 1; im->span = nvn_dirty_span(t->mem, t->L.size); upload_tracked(im, t, cb, 1); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }
    if (mode == ST_SPARSE) { im->vtrack = 1; upload_sparse(im, cb, 1); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }
    if (mode == ST_FILL) { upload_fill(im, t, cb); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }   // the copy before the draw or copy that reads it
    g_st_up[ST_ZERO]++;
    VkImageSubresourceRange rg = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (im->f.kind >= 3) { VkClearDepthStencilValue z = {0, 0}; vk.vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else if (!compressed(&im->f)) { VkClearColorValue z = {{0}}; vk.vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else if (t->mem) { im->from_mem = 1; upload_fill(im, t, cb); cb = vka_up_cur(cb); }   // a compressed texture with no data yet: its storage (zeros) is a valid block pattern; Vulkan cannot clear it
    if (cb) vka_barrier(cb);
}

// An image a texture ID names can be read through the texture pool by work already submitted or recorded (a bindless handle from memory: no bind stamps it, and the pool
// readback stamps it only once the reading fence is done), so its last_fence can be done while a pending part still samples it. Its IDs are written again at this
// submission, and it goes when every fence reserved so far is done, as img_rebase's old image does: freed earlier, the GPU reads freed memory (a kgsl page fault)
static void img_evict_(vka_img *im, int ids, int reason) {   // ids 0: the caller wrote its texture IDs again itself (vka_tex_prune_locked's gathered IDs)
    if (!im) return;
    if (rc_on()) {
        im->rc_reason = reason + 1;
        if (im->smap_n != 1 || im->refs != 1) im->rc_repeat = 0;
    }
    if ((ids && redirty_ids(im)) || im->pool_named) { uint64_t f = vka_fence_last() + 1; if (f > im->last_fence) im->last_fence = f; }
    if (park_drop_locked(im)) return;   // (a parked image: no serial maps it, so vksm_release_image would let nothing go)
    if (V.scoped_map || V.descriptor_join) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    vksm_release_image(&g_smap, im, unref_locked);
}
static void img_evict_locked(vka_img *im) { img_evict_(im, 1, RC_AGE); }
// The texture cache's limit (vka_texlimit.h): measured from the device every 60 frames (15 under memory pressure), or DM_VK_IMG_LIMIT_MB. Images over it are evicted least recently
// used first, never one used in this frame or the last, and never one of the working set (the scene's own images, which evicting only makes the next frames upload again); a working
// set larger than the limit stays (logged), as uploading it again every frame costs far more than the memory
static uint64_t g_img_lim, g_lim_frame, g_prune_dry, g_img_ws, g_img_keep, g_img_keep_fr;   // g_img_ws: the working set at the last limit update (vktl_in ws_bytes); g_img_keep, g_img_keep_fr: what the prune keeps, in bytes and frames (vktl_keep_set, vktl_keep_frames)
static uint64_t g_img_base_lim;   // the ordinary limit also governs eviction of GPU-written images
static struct {
    uint64_t budget, anon, swap, gpu, placed, cache, cap, slack, keep, dry_bytes, dry_frame, drain_freed, remade, remade_bytes, evicted, evicted_bytes;   // placed: the placed pools in the total (vktl_saver_total_placed)
    const char *gpu_source;
    int cpu_known, keep_frames;
    vktl_kgsl kgsl;
} g_img_saver;   // the saver policy and its last limit update's sample (g_tmu)
static vktl_gone g_saver_gone[VKTL_GONE_N];   // textures the saver alone evicted, and when (vka_texlimit.h vktl_gone_*; g_tmu)
static vktl_psi g_psi;   // the pressure policy across updates (vktl_psi_update: hysteresis, so a spike does not flap the limit)
static uint64_t meminfo_kb(const char *buf, const char *key) { const char *p = strstr(buf, key); return p ? strtoull(p + strlen(key), NULL, 10) : 0; }
// /proc/pressure/memory: the share of the last 10 s that some (full: every) task stalled on memory, in percent (-1 = not known). Android's lmkd decides by these, not by MemAvailable
static void psi_read(double *some, double *full) {   // either may be NULL
    if (some) *some = -1;
    if (full) *full = -1;
    int fd = open("/proc/pressure/memory", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char b[256]; ssize_t n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0) return;
    b[n] = 0;
    double sv = vktl_psi_field(b, VKTL_PSI_SOME), fv = vktl_psi_field(b, VKTL_PSI_FULL);
    if (some && sv >= 0.0) *some = sv;
    if (full && fv >= 0.0) *full = fv;
}
// Bytes used within `frames`: the working set (VKTL_WS_FRAMES) or the longer keep window for the file-backed deficit or the RAM saver.
static uint64_t img_used_bytes(uint64_t cur_frame, uint64_t frames) {   // caller holds g_tmu
    if (!cur_frame) return 0;
    uint64_t b = 0;
    for (int i = 0; i < g_nlive; i++) {
        const vka_img *im = g_live[i];
        if (im->last_frame && cur_frame >= im->last_frame && cur_frame - im->last_frame <= frames) b += im->bytes;
    }
    return b;
}
static uint64_t img_ws_bytes(uint64_t cur_frame) { return img_used_bytes(cur_frame, VKTL_WS_FRAMES); }
static int g_img_tight;   // RAM saver Strong out of RAM at the last limit update (vklr_tight)
static _Atomic int g_kind_due;   // DM_VK_IMG_DIAG with Strong out of RAM: the breakdown of the images at the next frame
static int img_pressed(void) { return g_psi.pressed || g_img_tight; }
void vka_tex_diag_frame(void) {   // (vka_exec.c, at a frame's end)
    grid_frame();
    if (atomic_exchange(&g_kind_due, 0)) vka_tex_kind_log();
    if (vka_sup_diag()) {
        static uint64_t last;
        uint64_t f = vka_frame(); atomic_store(&g_sup_frame, f);
        if (f - last >= 1800) { last = f; vka_sup_report(); }
    }
}
static int img_keep_frames_env(void) { int f = vklr_keep_window(VKA_ENVF("DM_VK_IMG_KEEP_FRAMES", NAN), VKA_ENV("DM_VK_RAM_SAVER", 0), g_img_tight, 300); return f > 0 ? f : 0; }   // (RAM saver Strong: 60)
static uint64_t g_room;   // RAM saver Strong: the bytes of a large image about to be made (vka_tex_get; taken by the next prune, vklr_room_target; g_tmu)
// The profile's low-RAM keys (vka_lowram.h): decided once, from MemTotal, which does not change. One line says whether they apply, for a profile that sets them
int vka_low_ram(void) {
    static _Atomic int on = -1;
    int r = atomic_load(&on);
    if (r >= 0) return r;
    int has = DM_GAME_LOW_RAM_PLACE_PART_MB || DM_GAME_LOW_RAM_IMG_CACHE_MAX_MB || DM_GAME_LOW_RAM_APP_POOL_MB, force = VKA_ENV("DM_VK_LOW_RAM", -1);
    uint64_t total = 0;
    if (has) {
        int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { char buf[2048]; ssize_t n = read(fd, buf, sizeof buf - 1); close(fd); if (n > 0) { buf[n] = 0; total = meminfo_kb(buf, "MemTotal:") << 10; } }
    }
    r = vklr_applies(has, total, force);
    int exp = -1;
    if (atomic_compare_exchange_strong(&on, &exp, r) && has)
        VLOGQ(mem, "low-RAM profile keys %s: MemTotal %.0f MiB%s (placed parts from %d MiB, image cache at most %d MiB, reported memory total %d MiB; DM_VK_LOW_RAM=0 / 1 overrides)", r ? "apply" : "do not apply",
             total / 1048576.0, force >= 0 ? (force ? ", DM_VK_LOW_RAM=1" : ", DM_VK_LOW_RAM=0") : total && total <= VKLR_MEM_TOTAL_MAX ? ", 12 GiB or less" : ", over 12 GiB",
             DM_GAME_LOW_RAM_PLACE_PART_MB, DM_GAME_LOW_RAM_IMG_CACHE_MAX_MB, DM_GAME_LOW_RAM_APP_POOL_MB);
    return atomic_load(&on);
}
int vka_low_ram_place_part_mb(void) { return vklr_place_part_mb(DM_GAME_LOW_RAM_PLACE_PART_MB && vka_low_ram() ? DM_GAME_LOW_RAM_PLACE_PART_MB : 0, VKA_ENV("DM_VK_RAM_SAVER", 0)); }   // (or RAM saver Strong's)
// Read by hle_svc.c at the SDK's start, before the Vulkan device: vka_low_ram needs only /proc/meminfo, the switches (vka_ctl.c, getenv until the control thread sets one) and LOG
int vka_low_ram_app_pool_mb(void) { return DM_GAME_LOW_RAM_APP_POOL_MB && vka_low_ram() ? DM_GAME_LOW_RAM_APP_POOL_MB : 0; }
// The `image cache pressure` line (DM_VK_IMG_DIAG seconds, 0 = off): the numbers the eviction policy decides on, and what it has cost so far. The `ctl stats` line prints the same
// state on demand, so a run needs this only to see it over time
static void img_diag(const vktl_in *in, uint64_t lim, uint64_t imgs, const vktl_cfg *c, int pressed) {   // caller holds g_tmu
    double secs = VKA_ENVF("DM_VK_IMG_DIAG", 0.0);
    if (secs <= 0) return;
    static uint64_t next; static uint64_t last_n, last_b, last_en, last_eb;
    uint64_t now = now_ns();
    if (now < next) return;
    next = now + (uint64_t)(secs * 1e9);
    double full = -1; if (c->psi) { double some = in->psi_some10; psi_read(&some, &full); }
    VLOG("image cache pressure: limit %.0f MiB, images %.0f MiB (working set %.0f MiB in %d frames), MemAvailable %.0f MiB of %.0f MiB (reserve %.0f; file-backed pools %.0f MiB, %s), PSI some avg10 %.1f %% / full %.1f %%; %s; since the last line made %llu images (%.0f MiB), evicted %llu (%.0f MiB); GPU since start load=%llu gate=%llu regret=%llu",
         lim / 1048576.0, imgs / 1048576.0, in->ws_bytes / 1048576.0, VKTL_WS_FRAMES, in->mem_avail / 1048576.0, in->mem_total / 1048576.0, vktl_reserve(in->mem_total, c, pressed) / 1048576.0,
         in->fb_bytes / 1048576.0, vktl_fb_counted(in, c) ? "counted out" : "counted as free",
         in->psi_some10 < 0 ? 0 : in->psi_some10, full < 0 ? 0 : full, !c->psi ? "pressure term off (DM_VK_IMG_PSI=0)" : pressed ? "under memory pressure: an eighth of RAM reserved, what is not the working set given back from the shrink mark" : "no memory pressure: the RAM rule",
         (unsigned long long)(g_img_made_n - last_n), (g_img_made_b - last_b) / 1048576.0, (unsigned long long)(g_img_evict_n - last_en), (g_img_evict_b - last_eb) / 1048576.0,
         (unsigned long long)g_gpu_evicted[GPU_LOAD], (unsigned long long)g_gpu_evicted[GPU_GATE], (unsigned long long)atomic_load(&g_gpu_regret));
    last_n = g_img_made_n; last_b = g_img_made_b; last_en = g_img_evict_n; last_eb = g_img_evict_b;
    if (g_img_tight) atomic_store(&g_kind_due, 1);
}
int vka_kgsl_counter(const char *counter, uint64_t *bytes) {
    char path[96];
    snprintf(path, sizeof path, "/sys/class/kgsl/kgsl/proc/%d/%s", getpid(), counter);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    unsigned long long value;
    int ok = fscanf(f, "%llu", &value) == 1;
    fclose(f);
    if (ok) *bytes = value;
    return ok;
}
static void img_saver_log(int requested) {   // caller holds g_tmu
    static unsigned logged;
    if (!requested && ++logged > 8 && logged % 8) return;
    VLOG("RAM saver: budget %.0f MiB, total %.1f MiB (anon %.1f, swap %.1f, GPU %.1f MiB via %s%s), allocated cache %.1f MiB, cap %.1f MiB, bound %s, "
         "%.1f MiB free in blocks, drain freed %.1f MiB of live images, saver evicted %llu images (%.1f MiB), %llu (%.1f MiB) made again within %d frames: kept until unused that long; the total counts %.1f MiB of placed pools",
         g_img_saver.budget / (double)VKTL_MIB, (g_img_saver.anon + g_img_saver.swap + g_img_saver.gpu + g_img_saver.placed) / (double)VKTL_MIB,
         g_img_saver.anon / (double)VKTL_MIB, g_img_saver.swap / (double)VKTL_MIB, g_img_saver.gpu / (double)VKTL_MIB,
         g_img_saver.gpu_source, g_img_saver.cpu_known ? "" : ", /proc/self/status unavailable", g_img_saver.cache / (double)VKTL_MIB,
         g_img_saver.cap / (double)VKTL_MIB, g_img_lim < g_img_base_lim ? "yes" : "no",
         g_img_saver.slack / (double)VKTL_MIB, g_img_saver.drain_freed / (double)VKTL_MIB, (unsigned long long)g_img_saver.evicted, g_img_saver.evicted_bytes / (double)VKTL_MIB,
         (unsigned long long)g_img_saver.remade, g_img_saver.remade_bytes / (double)VKTL_MIB, VKTL_SHIELD_WINDOW, g_img_saver.placed / (double)VKTL_MIB);
}
static void img_limit_update(uint64_t cur_frame, vktl_cfg cfg);
void vka_tex_cache_stats(char *b, size_t n) {   // the `ctl stats` line's texture-cache state (vka_ctl.c): the same numbers as img_diag, plus the counters since start
    vktl_cfg c = img_cfg();
    pthread_mutex_lock(&g_tmu);
    if (c.saver > 0) {
        if (g_img_saver.cap) img_saver_log(1);
        else img_limit_update(vka_frame(), c);   // the first limit update logs its sample
    }
    vktl_in in = {.img_bytes = g_img_bytes + vka_imem_zbytes(), .ws_bytes = g_img_ws, .fb_bytes = img_fb_bytes()};
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { char buf[2048]; ssize_t r = read(fd, buf, sizeof buf - 1); close(fd);
                   if (r > 0) { buf[r] = 0; in.mem_total = meminfo_kb(buf, "MemTotal:") << 10; in.mem_avail = meminfo_kb(buf, "MemAvailable:") << 10; } }
    double full = -1; if (c.psi) psi_read(&in.psi_some10, &full);
    int pressed = g_psi.pressed;
    snprintf(b, n, "texture cache: limit %.0f MiB, images %.0f MiB in %d (working set %.0f MiB, kept %.0f MiB), MemAvailable %.0f of %.0f MiB (reserve %.0f, %s; file-backed pools %.0f MiB, %s), PSI some avg10 %.1f %% / full %.1f %% (%s); made %llu images (%.0f MiB), evicted %llu (%.0f MiB); GPU since start load=%llu gate=%llu regret=%llu",
             g_img_lim / 1048576.0, in.img_bytes / 1048576.0, g_nlive, g_img_ws / 1048576.0, g_img_keep / 1048576.0, in.mem_avail / 1048576.0, in.mem_total / 1048576.0,
             vktl_reserve(in.mem_total, &c, pressed) / 1048576.0, c.mb > 0 ? "DM_VK_IMG_RESERVE_MB" : !c.psi ? "an eighth: no pressure term" : pressed ? "an eighth: under pressure" : "a 32nd: no pressure",
             in.fb_bytes / 1048576.0, vktl_fb_counted(&in, &c) ? "counted out" : "counted as free",
             in.psi_some10 < 0 ? 0 : in.psi_some10, full < 0 ? 0 : full, c.psi == 0 ? "pressure term off" : pressed ? "pressed" : "the RAM rule",
             (unsigned long long)g_img_made_n, g_img_made_b / 1048576.0, (unsigned long long)g_img_evict_n, g_img_evict_b / 1048576.0,
             (unsigned long long)g_gpu_evicted[GPU_LOAD], (unsigned long long)g_gpu_evicted[GPU_GATE], (unsigned long long)atomic_load(&g_gpu_regret));
    pthread_mutex_unlock(&g_tmu);
}
// MemTotal in bytes, read once (it does not change): the RAM saver's budget needs it on every path, also with DM_VK_IMG_LIMIT_MB, which skips the meminfo read below; 0 = not known
uint64_t vka_mem_total(void) {
    static _Atomic uint64_t total;
    uint64_t t = atomic_load(&total);
    if (t) return t;
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { char buf[2048]; ssize_t n = read(fd, buf, sizeof buf - 1); close(fd); if (n > 0) { buf[n] = 0; t = meminfo_kb(buf, "MemTotal:") << 10; } }
    atomic_store(&total, t);
    return t;
}
static void img_limit_update(uint64_t cur_frame, vktl_cfg cfg) {   // caller holds g_tmu
    int env = VKA_ENV("DM_VK_IMG_LIMIT_MB", 0);
    g_img_pinned = env > 0;
    // DM_VK_IMG_UPDATE_MS=<ms> (live, default 0 = off): also measured again once that much time went by, whatever the frame count (60 frames at 9 fps are 6.6 s, in which a
    // scene that makes 170 MiB of images a second ran MemAvailable down before the limit and the GPU-written gate saw it)
    static uint64_t lim_ns, saver_log_ns;
    int ums = VKA_ENV("DM_VK_IMG_UPDATE_MS", 0), saver = cfg.saver > 0;
    uint64_t tnow = ums > 0 || saver ? now_ns() : 0;
    int saver_log_due = saver && (!saver_log_ns || tnow - saver_log_ns >= 30000000000ull);
    if (g_img_lim && !saver_log_due && saver == (g_img_saver.cap != 0) && cur_frame < g_lim_frame + (g_psi.pressed || g_img_load.frame ? 15 : 60)
        && !(ums > 0 && tnow - lim_ns >= (uint64_t)ums * 1000000ull)) return;
    g_lim_frame = cur_frame; lim_ns = tnow;
    uint64_t imgs = g_img_bytes + vka_imem_zbytes();
    vktl_in in = {.img_bytes = imgs, .psi_some10 = -1};
    int keep_frames = 0;
    uint64_t gpu_bytes = 0;
    const char *gpu_source = NULL;
    if (saver) {
        uint64_t mapped = 0, unmapped = 0;
        int ok = vka_kgsl_counter("gpumem_mapped", &mapped) && vka_kgsl_counter("gpumem_unmapped", &unmapped);
        if (vktl_kgsl_update(&g_img_saver.kgsl, ok, mapped + unmapped)) {
            gpu_bytes = g_img_saver.kgsl.bytes;
            gpu_source = ok ? "KGSL" : "last KGSL sample";
        }
    }
    if (env <= 0) {
        int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { char buf[2048]; ssize_t n = read(fd, buf, sizeof buf - 1); close(fd);
                       if (n > 0) { buf[n] = 0; in.mem_total = meminfo_kb(buf, "MemTotal:") << 10; in.mem_avail = meminfo_kb(buf, "MemAvailable:") << 10; } }
        in.fb_bytes = img_fb_bytes();   // (vktl_fb_counted: off MemAvailable in the RAM rule only)
        // Memory pressure (vktl_pressure_limit): /proc/pressure/memory, read before the limit so the reserve rule and the pressure term decide on the same state
        if (cfg.psi) psi_read(&in.psi_some10, NULL);
    }
    if (env <= 0 || (saver && !gpu_source)) {
        uint32_t heap = V.local_type < V.memp.memoryTypeCount ? V.memp.memoryTypes[V.local_type].heapIndex : 0;
        if (heap < V.memp.memoryHeapCount) in.heap_size = V.memp.memoryHeaps[heap].size;
        static PFN_vkGetPhysicalDeviceMemoryProperties2 gmp2;
        if (V.mem_budget && !gmp2) gmp2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)vk.vkGetInstanceProcAddr(V.inst, "vkGetPhysicalDeviceMemoryProperties2");
        if (V.mem_budget && gmp2 && heap < VK_MAX_MEMORY_HEAPS) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT bp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 mp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &bp};
            gmp2(V.pd, &mp); in.heap_budget = bp.heapBudget[heap]; in.heap_usage = bp.heapUsage[heap];
            if (saver && !gpu_source) {
                for (uint32_t h = 0; h < mp.memoryProperties.memoryHeapCount; h++)
                    if (mp.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) gpu_bytes += bp.heapUsage[h];
                if (gpu_bytes) gpu_source = "VK_EXT_memory_budget";
            }
        }
    }
    if (env <= 0 || saver) in.ws_bytes = img_ws_bytes(cur_frame);
    int loaded = g_img_load.on, load = vktl_load_update(&g_img_load, env <= 0 && saver && VKA_ENV("DM_VK_IMG_LOAD_DROP", 1), cur_frame, imgs, in.ws_bytes, g_img_made_b);
    stage_update(&g_img_load, g_img_made_b, saver ? tnow : now_ns());
    int tight = vklr_tight(cfg.saver, g_img_tight, in.mem_avail);
    if (tight != g_img_tight) {
        static _Atomic int nt; g_img_tight = tight;
        if (atomic_fetch_add(&nt, 1) < 32) VLOGQ(tex, "image cache: RAM saver Strong %s (MemAvailable %.0f MiB, images %.0f MiB, working set %.0f MiB)", tight ? "out of RAM: only what the last frames drew stays" : "has RAM again", in.mem_avail / 1048576.0, imgs / 1048576.0, in.ws_bytes / 1048576.0);
    }
    if (env <= 0) {
        keep_frames = vktl_load_keep_frames(&g_img_load, cur_frame, img_keep_frames_env());
        in.recent_bytes = img_used_bytes(cur_frame, (uint64_t)keep_frames);
    }
    if (env > 0) g_psi.pressed = 0;   // (DM_VK_IMG_LIMIT_MB replaces the limit: pressure is not measured, so its state must not stay pressed: 15-frame updates, no margin)
    int was = g_psi.pressed, pressed = env <= 0 ? vktl_psi_update(&g_psi, &cfg, in.psi_some10, in.mem_total, in.mem_avail) : 0;
    vka_scratch_pressure(vklr_strong(cfg.saver) && pressed);
    uint64_t lim = env > 0 ? (uint64_t)env << 20 : vktl_limit(&in, &cfg, pressed), old = g_img_lim;
    // DM_VK_IMG_HOLD=1 (live, default 0 = off): while MemAvailable is under the reserve the limit does not rise above the last one (never under the working set). Under the
    // reserve the limit is the cache's own bytes (less half the shortfall with DM_VK_IMG_DEFICIT=1), so a cache that grew by a scene's load grew its limit with it: Ocarina of
    // Time at Lon Lon Ranch on an Odin 2 made 1 GiB of images in 10 s, the limit went 988 -> 1418 MiB with images at 1675 and a working set of 716, 72 MiB was evicted, and lmkd ended the game
    if (env <= 0 && VKA_ENV("DM_VK_IMG_HOLD", 0) && g_img_base_lim && in.mem_avail && in.mem_avail < vktl_reserve(in.mem_total, &cfg, pressed) && lim > g_img_base_lim) {
        uint64_t held = g_img_base_lim > in.ws_bytes ? g_img_base_lim : in.ws_bytes;
        if (held < lim) lim = held;
    }
    // The profile's low-RAM ceiling (low_ram_img_cache_max_mb, vka_lowram.h): on top of the measured limit, which still acts below it; DM_VK_IMG_LIMIT_MB replaces both
    uint64_t measured = lim, ceil_mb = env <= 0 && DM_GAME_LOW_RAM_IMG_CACHE_MAX_MB && vka_low_ram() ? DM_GAME_LOW_RAM_IMG_CACHE_MAX_MB : 0;
    lim = g_img_base_lim = vklr_ceiling(lim, ceil_mb << 20);
    g_img_keep = env <= 0 ? vktl_keep_set(&in, &cfg) : 0;
    if (load && vktl_keep_bytes(g_img_keep) < lim) lim = g_img_base_lim = vktl_keep_bytes(g_img_keep);
    if (load != loaded) {
        static _Atomic int n; static uint64_t eb;
        if (load && VKA_ENV("DM_VK_ATLAS_OBSERVE", 0)) atlas_start(g_img_load.frame);
        if (load) { eb = g_img_evict_b; g_load_end_ns = 0; }
        else g_load_end_ns = now_ns();
        if (atomic_load(&n) < 64 && vka_load_staging())
            VLOGQ(tex, "Strong load staging: %s, %.1f MiB in image spares", load ? "start" : "tail", vka_imem_spare_bytes() / 1048576.0);
        if (atomic_fetch_add(&n, 1) < 64) VLOGQ(tex, "image cache: %s (images %.0f MiB, working set %.0f MiB, %.0f MiB evicted meanwhile)", load ? "an area loads, the last one's images go (DM_VK_IMG_LOAD_DROP)" : "the area is loaded",
                                                imgs / 1048576.0, in.ws_bytes / 1048576.0, load ? 0.0 : (g_img_evict_b - eb) / 1048576.0);
    }
    g_img_keep_fr = vktl_keep_frames(&in, &cfg, keep_frames);
    if (saver) {
        static int source_logged;
        int frames = vktl_saver_keep_frames(vklr_keep_window(VKA_ENVF("DM_VK_RAM_SAVER_KEEP_FRAMES", NAN), cfg.saver, g_img_tight, VKTL_SAVER_KEEP_FRAMES));
        if (frames != keep_frames) in.recent_bytes = img_used_bytes(cur_frame, (uint64_t)frames);
        g_img_saver.keep_frames = frames;
        g_img_saver.keep = vktl_saver_keep(&in);
        g_img_saver.dry_bytes = 0;
        g_img_saver.anon = g_img_saver.swap = 0;
        g_img_saver.cpu_known = vkrs_status(&g_img_saver.anon, &g_img_saver.swap);
        in.saver_budget = vktl_saver_budget(&cfg, VKA_ENV("DM_VK_RAM_BUDGET_MB", 0), vka_mem_total());
        in.cache_allocated = vka_imem_cache_bytes(&g_img_saver.slack);
        uint64_t cpu_bytes = g_img_saver.anon + g_img_saver.swap;
        // Image memory of the app's own pages is in cpu_bytes: only KGSL's counters leave it out, so the other two estimates must not add it again
        uint64_t own = vka_imem_own_pages() && !g_img_saver.kgsl.known ? in.cache_allocated : 0;
        in.process_total = vktl_saver_total(cpu_bytes, vktl_sub(gpu_bytes, own), gpu_source != NULL, in.cache_allocated - own);
        g_img_saver.budget = in.saver_budget;
        g_img_saver.gpu = in.process_total - cpu_bytes;
        g_img_saver.placed = vktl_saver_total_placed(0, vka_mem_placed_nolock(), VKA_ENV("DM_VK_RAM_BUDGET_PLACED", 1) != 0);
        in.process_total = vktl_saver_total_placed(in.process_total, g_img_saver.placed, 1);
        g_img_saver.gpu_source = gpu_source ? gpu_source : "cache allocation estimate";
        g_img_saver.cache = in.cache_allocated;
        g_img_saver.cap = vktl_saver_cap(&in);
        lim = vktl_saver_limit(lim, vktl_saver_live_limit(g_img_saver.cap, g_img_saver.slack, g_img_saver.keep));
        if (!source_logged) { source_logged = 1; VLOG("RAM saver GPU memory source: %s", g_img_saver.gpu_source); }
    } else { g_img_saver.cap = 0; saver_log_ns = 0; }
    // The state vktl_pressure_limit gives RAM back in, and so the one vktl_evictable may take a GPU-written image in: the policy's own shrink mark, not a literal. With the
    // pressure term off there is no such state, so the gate stays shut, as the build before this rule had it
    // DM_VK_IMG_GPU_AVAIL_MB=<MiB> (live, default 0 = off): MemAvailable under that many MiB opens the gate as well (vktl_gpu_gate)
    int ga = VKA_ENV("DM_VK_IMG_GPU_AVAIL_MB", 0), gate_was = g_psi_shrink;
    g_psi_shrink = env <= 0 && vktl_gpu_gate(&cfg, pressed, in.psi_some10, in.mem_avail, ga > 0 ? (uint64_t)ga << 20 : 0);
    if (g_psi_shrink != gate_was) {
        static _Atomic int ngt;
        if (atomic_fetch_add(&ngt, 1) < 512) VLOGQ(tex, "image cache: GPU-written images %s (MemAvailable %.0f MiB, DM_VK_IMG_GPU_AVAIL_MB %d, PSI some avg10 %.1f %%, %llu GPU-written evicted so far)",
                                                    g_psi_shrink ? "may go after 120 unused frames" : "kept again", in.mem_avail / 1048576.0, ga, in.psi_some10 < 0 ? 0 : in.psi_some10, (unsigned long long)(g_gpu_evicted[GPU_GATE] + g_gpu_evicted[GPU_LOAD]));
    }
    if (pressed != was) {
        static _Atomic int np;
        if (atomic_fetch_add(&np, 1) < 32) VLOGQ(tex, "image cache: memory pressure %.1f %% (some avg10): %s, limit %llu MiB, images %.0f MiB (working set %.0f MiB, MemAvailable %.0f MiB, reserve %.0f MiB)", in.psi_some10 < 0 ? 0 : in.psi_some10,
                                                 pressed ? (in.psi_some10 >= cfg.shrink ? "shrinking" : "holding") : "eased, the RAM rule again", (unsigned long long)(lim >> 20), imgs / 1048576.0,
                                                 in.ws_bytes / 1048576.0, in.mem_avail / 1048576.0, vktl_reserve(in.mem_total, &cfg, pressed) / 1048576.0);
    }
    g_img_lim = lim; g_img_ws = in.ws_bytes;
    if (saver_log_due) { saver_log_ns = tnow; img_saver_log(0); }
    uint64_t d = lim > old ? lim - old : old - lim;
    static _Atomic int nl;
    if ((!old || d >= 512 * VKTL_MIB) && atomic_fetch_add(&nl, 1) < 16) {
        if (env > 0) VLOG("image cache limit %llu MiB (DM_VK_IMG_LIMIT_MB; images %.0f MiB)", (unsigned long long)(lim >> 20), imgs / 1048576.0);
        else if (lim == g_img_base_lim && lim < measured) VLOGQ(tex, "image cache limit %llu MiB: the profile's ceiling on a low-RAM device (low_ram_img_cache_max_mb; measured %llu MiB): images %.0f MiB, MemTotal %.0f MiB, MemAvailable %.0f MiB",
                                      (unsigned long long)(lim >> 20), (unsigned long long)(measured >> 20), imgs / 1048576.0, in.mem_total / 1048576.0, in.mem_avail / 1048576.0);
        else VLOGQ(tex, "image cache limit %llu MiB: images %.0f MiB, MemTotal %.0f MiB, MemAvailable %.0f MiB (reserve %.0f), image heap %.0f MiB, budget %.0f MiB, usage %.0f MiB%s",
                  (unsigned long long)(lim >> 20), imgs / 1048576.0, in.mem_total / 1048576.0, in.mem_avail / 1048576.0, vktl_reserve(in.mem_total, &cfg, pressed) / 1048576.0,
                  in.heap_size / 1048576.0, in.heap_budget / 1048576.0, in.heap_usage / 1048576.0, V.mem_budget ? "" : " (no VK_EXT_memory_budget)");
    }
    img_diag(&in, lim, imgs, &cfg, pressed);
}
typedef struct { vka_img *im; uint64_t last; int8_t gpu; uint8_t base, saver, room; } prune_ent;
// DM_VK_IMG_DIAG: the bytes each rule kept from the last prune pass (first rule that applies), by frames since the image was drawn: 0-8, 9-29, 30-119, 120 or more
enum { PB_SLOT, PB_PARENT, PB_WINDOW, PB_GPU, PB_USE, PB_LEFT, PB_N };
static int64_t g_pblk[PB_N][4];
static inline int prune_age_b(uint64_t cur, uint64_t last) { uint64_t a = cur > last ? cur - last : 0; return a < 9 ? 0 : a < 30 ? 1 : a < 120 ? 2 : 3; }
// DM_VK_RECREATE_DIAG. A victim is the last reference going away, never a park, a child or a descriptor
// refresh. Only the first new allocation can match. Nothing here decides whether content can be reused.
static rc_ring g_rc;
typedef struct {
    unsigned gone, made, hit, why[RC_REASONS], age[4], same, dirty, repeat, pairs, saved, induced, cap, censored;
    uint64_t bytes, ns, same_ns, dirty_ns, saved_ns, charge_ns;
} rc_stats;
static rc_stats g_rs;

// The CPU tracker alone cannot rule out GPU stores during an absence. Fold completed writes into a bounded
// table of 1 MiB regions. A hash collision can only move a match to unknown. Pending writes: probe_gpu.
enum { RC_REGIONS = 8192 };
static uint64_t g_rc_write[RC_REGIONS];
static uint64_t rc_writes(uint64_t lo, uint64_t hi, uint64_t seq) {
    uint64_t newest = 0;
    for (uint64_t i = lo >> 20; i <= (hi - 1) >> 20 && i - (lo >> 20) < RC_REGIONS; i++) {
        uint64_t *w = &g_rc_write[i % RC_REGIONS];
        if (*w < seq) *w = seq;
        if (*w > newest) newest = *w;
    }
    return newest;
}
static rc_key rc_identity(const vka_img *im) {
    uint64_t desc = ft_hash((uintptr_t)&im->d, (uintptr_t)(&im->d + 1));
    return (rc_key){im->serial, im->pgen, (uintptr_t)im->mem, im->L.size, desc ^ ((uint64_t)im->base << 32) ^ im->half};
}
static int rc_tracked(const vka_img *im) {
    return im->mode == ST_TRACK && im->from_mem && im->pgen && !im->pdead && probe_cpu(im);
}

// The displaced image stays live in reality. Its last_frame includes memo hits. A hit closes the swap:
// pay for the cold image once, giving up the kept image if it has not returned yet. If the real cache
// releases the cold allocation first, the swap would exceed the new byte cap and earns no credit.
static void rc_charge(vka_img *im, int leaving) {
    if (!im->rc_pair) return;
    rc_victim *v = &g_rc.v[im->rc_pair - 1];
    if (v->cold != im->serial) { im->rc_pair = 0; return; }
    if (im->last_frame >= v->frame) { g_rs.induced++; g_rs.charge_ns += v->cold_ns; }
    else if (!leaving) return;
    else if (v->key.serial) g_rs.cap++;
    v->cold = 0; im->rc_pair = 0;
}
static void rc_check(rc_victim *v, int wrap) {
    if (!v->cold) return;
    smap_ent *e = map_get(v->cold);
    vka_img *im = e ? e->im : NULL;
    if (im && im->rc_pair == v - g_rc.v + 1) {
        rc_charge(im, 0);
        if (!wrap || !v->cold) return;
        im->rc_pair = 0;
    }
    // The observation window ended or the serial left the map. Charge any credit already taken.
    if (v->credited) g_rs.charge_ns += v->cold_ns;
    g_rs.censored++; v->cold = 0;
}
static int rc_replaceable(const vka_img *im, uint64_t frame, uint64_t done) {
    return im->rc_ns && im->bytes && !im->m.z && !im->m.spare && !im->rs && !im->par && !im->nkids && !im->holds &&
           im->last_frame && frame > im->last_frame + VKTL_WS_FRAMES && im->last_fence <= done && im->first_fence <= done &&
           im->pool_frame != frame && !im->pfb_frame && rc_tracked(im);
}
static void rc_note(vka_img *im) {
    rc_charge(im, 1);
    if (!im->inited || !im->serial || !im->mem || !im->L.size) return;
    int why = im->rc_reason ? im->rc_reason - 1 : RC_RELEASE;
    rc_victim v = {.key = rc_identity(im), .frame = vka_frame(), .bytes = im->bytes, .ns = im->rc_ns,
                   .stamp = im->stamp, .gw = g_gwseq - 1, .reason = why, .tracked = rc_tracked(im)};
    if (why <= RC_SAVER && im->rc_repeat && img_pressed() && rc_replaceable(im, v.frame, vka_done())) {
        v.repeat = 1; v.blk = (uintptr_t)im->m.blk;
    }
    rc_check(&g_rc.v[g_rc.at], 1);
    rc_put(&g_rc, v); g_rs.gone++;
}
static void rc_made(vka_img *im, uint64_t ns) {
    g_rs.made++; im->rc_ns = ns;
    rc_victim *v = rc_take(&g_rc, rc_identity(im));
    if (!v) return;
    rc_check(v, 0);
    uint64_t frame = vka_frame();
    g_rs.hit++; g_rs.why[v->reason]++; g_rs.age[prune_age_b(frame, v->frame)]++;
    g_rs.ns += ns; g_rs.bytes += v->bytes;
    uintptr_t a = (uintptr_t)im->mem;
    if (!v->tracked || !rc_tracked(im) || rc_writes(a, a + im->L.size, 0) > v->gw) return;
    if (nvn_dirty_since_span(im->span, im->mem, im->L.size, v->stamp)) { g_rs.dirty++; g_rs.dirty_ns += ns; return; }
    g_rs.same++; g_rs.same_ns += ns;
    im->rc_repeat = frame - v->frame <= VKTL_SHIELD_WINDOW;
    if (v->cold) { v->credited = 1; g_rs.saved++; g_rs.saved_ns += ns; }
}

static void rc_slots(void);
// Only survivors of this prune, including the soft age margin beyond the working set. One cold allocation
// per victim, in the same block (or both dedicated), at least as large and cheaper per byte. No real moves.
static void rc_shadow(unsigned start, uint64_t frame, uint64_t done) {
    int marked = 0;
    for (unsigned i = start; i != g_rc.at; i = (i + 1) % RC_N) {
        rc_victim *v = &g_rc.v[i];
        if (!v->repeat || !v->key.serial) continue;
        g_rs.repeat++;
        if (!marked) { rc_slots(); marked = 1; }
        vka_img *cold = NULL;
        double best = (double)v->ns / v->bytes;
        for (int j = 0; j < g_nlive; j++) {
            vka_img *im = g_live[j];
            if (im->rc_pair || im->rc_repeat || im->rc_named || im->refs != 1 || im->smap_n != 1 ||
                (uintptr_t)im->m.blk != v->blk || im->bytes < v->bytes || (double)im->rc_ns >= best * im->bytes) continue;
            if (!rc_replaceable(im, frame, done)) continue;
            smap_ent *e = map_get(im->serial);
            if (!e || e->im != im || nvn_pool_live(im->pool, NULL, NULL) != im->pgen) continue;
            if (nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) continue;
            cold = im; best = (double)im->rc_ns / im->bytes;
        }
        if (cold) { cold->rc_pair = i + 1; v->cold = cold->serial; v->cold_ns = cold->rc_ns; g_rs.pairs++; }
    }
}

// Ten-second deltas. Victims and open swaps live across the boundary, so a charge can follow its saving
// in another window. Take the snapshots under the texture lock and format the lines outside it.
static void probe_frame(void) {
    static uint64_t last;
    static int prev;
    int flags = !!rc_on() | (!!VKA_ENV("DM_VK_EDGE_LATE_SKIP", 1) << 1) | (ahead_mode() << 2);
    if (!flags && !prev) return;
    uint64_t now = now_ns();
    if (!prev) { prev = flags; last = now; return; }
    if (flags == prev && now - last < 10000000000ULL) return;
    double sec = (now - last) / 1e9;
    unsigned long long f = vka_frame();
    pthread_mutex_lock(&g_tmu);
    if (prev & 1) for (int i = 0; i < RC_N; i++) if (g_rc.v[i].cold) rc_check(&g_rc.v[i], !(flags & 1));
    rc_stats r = g_rs; g_rs = (rc_stats){0};
    unsigned collisions = g_rc.collisions, drops = g_rc.drops;
    g_rc.collisions = g_rc.drops = 0;
    if ((prev & 1) && !(flags & 1)) {
        memset(&g_rc, 0, sizeof g_rc);
        for (int i = 0; i < g_nlive; i++) {
            vka_img *im = g_live[i];
            im->rc_reason = im->rc_repeat = im->rc_pair = 0; im->rc_ns = 0;
        }
    }
    edge_stats e = g_edge; g_edge = (edge_stats){0};
    ra_stats a = g_as; g_as = (ra_stats){0};
    unsigned stale = atomic_exchange(&g_ra_stale, 0);
    uint64_t hmaj = atomic_exchange(&g_ra_helper_maj, 0), hmin = atomic_exchange(&g_ra_helper_min, 0);
    pthread_mutex_unlock(&g_tmu);
    if (prev & 1) VLOG("recreate diag: frame=%llu sec=%.2f gone=%u made=%u hit=%u MiB=%.2f why=%u/%u/%u/%u/%u/%u age=%u/%u/%u/%u same=%u dirty=%u unknown=%u "
                       "first_ms=%.2f same_ms=%.2f dirty_ms=%.2f collisions=%u drops=%u repeat=%u pairs=%u saved=%u induced=%u saved_ms=%.2f charge_ms=%.2f net_ms=%.2f cap=%u censored=%u",
                       f, sec, r.gone, r.made, r.hit, r.bytes / 1048576.0, r.why[0], r.why[1], r.why[2], r.why[3], r.why[4], r.why[5],
                       r.age[0], r.age[1], r.age[2], r.age[3], r.same, r.dirty, r.hit - r.same - r.dirty, r.ns / 1e6, r.same_ns / 1e6, r.dirty_ns / 1e6,
                       collisions, drops, r.repeat, r.pairs, r.saved, r.induced, r.saved_ns / 1e6, r.charge_ns / 1e6, ((double)r.saved_ns - r.charge_ns) / 1e6, r.cap, r.censored);
    if (prev & 2) VLOG("edge late: frame=%llu sec=%.2f skipped=%u dirty=%u dirty_ms=%.2f extra_max=%u extra_max_ms=%.2f",
                       f, sec, e.skip, e.dirty, e.ns / 1e6, e.edge, e.edge_ns / 1e6);
    if (prev >> 2) VLOG("ahead group: frame=%llu sec=%.2f groups=%u ids=%u eligible=%u queued=%u MiB=%.2f dup=%u suppressed=%u cap=%u drops=%u stale=%u "
                       "reads=%u covered=%u started=%u lead_ms=%.3f issue_ms=%.3f major=%llu minor=%llu helper_major=%llu helper_minor=%llu upload_ms=%.2f covered_ms=%.2f mode=%d",
                       f, sec, a.groups, a.ids, a.eligible, a.queued, a.bytes / 1048576.0, a.dup, a.suppressed, a.cap, a.drop, stale,
                       a.reads, a.covered, a.started, a.covered ? a.lead / 1e6 / a.covered : 0., a.started ? a.issue / 1e6 / a.started : 0.,
                       (unsigned long long)a.maj, (unsigned long long)a.min, (unsigned long long)hmaj, (unsigned long long)hmin, a.ns / 1e6, a.covered_ns / 1e6, prev >> 2);
    last = now; prev = flags;
}

static void prune_blk_log(uint64_t cur_frame, uint64_t total, uint64_t target, uint64_t freed) {
    static uint64_t at; static _Atomic int n;
    if (at && cur_frame - at < 120) return;
    at = cur_frame;
    if (atomic_fetch_add(&n, 1) >= 256) return;
    char r[PB_N][48];
    for (int k = 0; k < PB_N; k++) snprintf(r[k], sizeof r[k], "%.0f/%.0f/%.0f/%.0f", g_pblk[k][0] / 1048576.0, g_pblk[k][1] / 1048576.0, g_pblk[k][2] / 1048576.0, g_pblk[k][3] / 1048576.0);
    VLOGQ(tex, "image cache keeps, MiB by frames since drawn 0-8/9-29/30-119/120+ (frame %llu): a live pool slot names it %s, a level parent %s, keep window %s, GPU-written %s, "
               "in use (holds, fence, video) %s, candidates left %s; evicted %.0f MiB, %.0f MiB left over a target of %.0f MiB; keep %d frames (RAM saver %d), out of RAM %d",
          (unsigned long long)cur_frame, r[PB_SLOT], r[PB_PARENT], r[PB_WINDOW], r[PB_GPU], r[PB_USE], r[PB_LEFT], freed / 1048576.0, total / 1048576.0, target / 1048576.0,
          (int)g_img_keep_fr, (int)g_img_saver.keep_frames, g_img_tight);
}
static int prune_cmp(const void *a, const void *b) { const prune_ent *x = a, *y = b; return vktl_order(x->gpu, x->last, y->gpu, y->last); }
// Age-out (DM_VK_IMG_AGE=<frames>, live, default 0 = off): at most every 60 frames, images unused for that many frames go whatever memory is left, so the cache does not
// carry the areas the player left until an area change pushes it over (Ocarina of Time on an Odin 2: ~800 MiB outside the working set at each area change). Only images the
// prune could take and that can be uploaded again: never a GPU-written one (it would come back empty), a held one, a playing video's, one whose submission is not done, a level child's parent, or one that something besides its serials holds
// (vksm_cache_only). Off with DM_VK_EAGER_TEX=1:
// an image only a pool slot names never moves its last_frame, so it would go and be made again at every pass (vka_tex_prune_locked's pool_keep)
static int oot_atlas_prefetch(void) { return !strcmp(DM_GAME_ID, "0400486024DEC000") && VKA_ENV("DM_VK_OOT_LIGHT_ATLAS_PREFETCH", 0); }
static int oot_light_atlas(const treg_ent *e);
static void img_age_out(uint64_t cur_frame) {
    int age = VKA_ENV("DM_VK_IMG_AGE", 0); static uint64_t last; static vka_img **c; static int ccap;
    if (age <= 0 || cur_frame - last < 60 || VKA_ENV("DM_VK_EAGER_TEX", 0)) return;
    last = cur_frame;
    if (ccap < g_nlive) { int n = g_nlive + 256; vka_img **a = realloc(c, (size_t)n * sizeof *a); if (!a) return; c = a; ccap = n; }
    uint64_t done_fence = vka_done(); int video = dm_movie_playing(), nc = 0;
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i];
        if (im->nkids || im->gpu_owned || !im->last_frame || cur_frame - im->last_frame < (uint64_t)age) continue;
        if (vktl_evictable(cur_frame, im->last_frame, im->holds, 0, im->is_video && video, im->last_fence && done_fence < im->last_fence, 0) && vksm_cache_only(&g_smap, im, im->refs)) c[nc++] = im;
    }
    if (!nc) return;
    uint64_t freed = 0;
    for (int k = 0; k < nc; k++) { uint64_t before = g_img_bytes + vka_imem_zbytes(); img_evict_locked(c[k]); uint64_t after = g_img_bytes + vka_imem_zbytes(); freed += before > after ? before - after : 0; }
    g_img_evict_n += (uint64_t)nc; g_img_evict_b += freed;
    static _Atomic int n;
    if (atomic_fetch_add(&n, 1) < 128) VLOG("image cache age-out: evicted %d images unused for %d+ frames (%.1f MiB freed, %d live remaining, %.1f MiB; DM_VK_IMG_AGE)", nc, age, freed / 1048576.0, g_nlive, (g_img_bytes + vka_imem_zbytes()) / 1048576.0);
}
// The texture IDs of a prune's candidates, gathered in one pass over the registrations at its first eviction, instead of redirty_ids' pass per evicted image: an area
// load in Ocarina of Time evicts hundreds of images a prune, and those passes took 0.42 s of the replay thread in 28 long frames (simpleperf, 2026-12-07). Pairs of a
// candidate's index and an ID, sorted by index then ID (the order redirty_ids writes them in); the mapping cannot change before each candidate's own eviction (g_tmu held,
// and evicting one image releases only its own serials). 0 = no memory for the pairs (the caller writes each evicted image's IDs as before)
typedef struct { uint32_t k, id; } rd_pair;
static rd_pair *g_rdp; static uint32_t g_nrdp, g_rdcap;
static int rdp_cmp(const void *a, const void *b) { const rd_pair *x = a, *y = b; return x->k != y->k ? (x->k > y->k) - (x->k < y->k) : (x->id > y->id) - (x->id < y->id); }
static int prune_ids_gather(const prune_ent *c, int nc) {
    int ok = 1;
    for (int k = 0; k < nc; k++) c[k].im->pk = (uint32_t)k + 1;
    g_nrdp = 0;
    for (int id = 1; id < g_ntreg && ok; id++) {
        if (!g_treg[id].t.serial) continue;
        smap_ent *e = map_get(g_treg[id].t.serial);
        if (!e || !e->im || !e->im->pk) continue;
        if (g_nrdp == g_rdcap) { uint32_t nc2 = g_rdcap ? g_rdcap * 2 : 1024; rd_pair *n2 = realloc(g_rdp, nc2 * sizeof *n2); if (!n2) { ok = 0; break; } g_rdp = n2; g_rdcap = nc2; }
        g_rdp[g_nrdp++] = (rd_pair){e->im->pk - 1, (uint32_t)id};
    }
    for (int k = 0; k < nc; k++) c[k].im->pk = 0;
    if (ok) qsort(g_rdp, g_nrdp, sizeof *g_rdp, rdp_cmp);
    return ok;
}
// GPU-written images overwritten since (DM_VK_IMG_SUPERSEDE, live; unset: on with RAM saver): at most every 10 frames, a GPU-written image unused for 10 frames or more goes when
// the GPU wrote, after its last use, another image over its storage (vktl_overwritten). On the console its content is gone then, so the game draws it again before it reads
// it. Ocarina of Time lays its render targets out in shared memory, anew per area and camera: 605 of them, 701 MiB, at one area load, some unused for 4,000 frames
// (2026-12-11). Ten frames: two targets that take turns in the same memory every frame are never unused that long. Compared by guest address, so never a sparse one; never a
// level child or its parent (one image, several textures)
static int pfb_avail(void);
// Small depth levels can be read thousands of frames after another target
// covered their entire address range. Leave these to normal image retirement.
static int overwrite_writer(const vka_img *im, vka_img **w, int nw, int one2d) {
    if (im->f.vk == VK_FORMAT_R32_SFLOAT && im->levels == 1 && im->layers == 1 && im->depth <= 1) {
        if (im->L.size <= VKTL_MIB) return nw;
        // A later use or delayed pool feedback can belong to a larger depth
        // level still needed after several partial writes to its storage.
        if (im->last_frame > im->wr_frame) one2d = 0;
    }
    uintptr_t lo = (uintptr_t)im->mem, end = lo + im->L.size;
    uint64_t last = im->wr_frame > im->last_frame ? im->wr_frame : im->last_frame;
    for (int j = 0; j < nw && (uintptr_t)w[j]->mem < end; j++) {
        const vka_img *a = w[j];
        // Binding advances wr_frame even when no command writes the target.
        if (a == im || !a->gpu_first) continue;
        if (a->mem == im->mem && a->d.width == im->d.width && a->d.height == im->d.height) continue;
        if (vktl_overwritten(lo, im->L.size, last, one2d, (uintptr_t)a->mem, a->L.size, a->wr_frame)) return j;
    }
    return nw;
}
static void img_overwritten_out(uint64_t cur) {
    enum { EVERY = 10, UNUSED = 10, MOST = 256 };
    static uint64_t last; static vka_img **w; static int wcap;
    if (cur - last < EVERY || !supersede_on() || VKA_ENV("DM_VK_EAGER_TEX", 0)) return;
    last = cur;
    if (wcap < g_nlive) { int n = g_nlive + 256; vka_img **a = realloc(w, (size_t)n * sizeof *a); if (!a) return; w = a; wcap = n; }
    int nw = 0, nc = 0; prune_ent c[MOST]; uint64_t done = vka_done();
    for (int i = 0; i < g_nlive; i++) { vka_img *im = g_live[i]; if (im->gpu_owned && im->mem && !im->rs && im->mode != ST_SPARSE && !im->par && !im->nkids) w[nw++] = im; }
    qsort(w, (size_t)nw, sizeof *w, img_by_mem);
    for (int i = 0; i < nw && nc < MOST; i++) {
        vka_img *im = w[i];
        if (!im->last_frame || cur - im->last_frame < UNUSED || im->is_video || sup_kept(im->d.width, im->d.height, im->d.format, 0) || !vktl_evictable(cur, im->last_frame, im->holds, 0, 0, im->last_fence && done < im->last_fence, 0)) continue;
        // (one the game went on reading after its last write, vktl_park_keep, is drawn once and its content nowhere else: Ocarina's floor maps. Only all of it overwritten counts)
        int one2d = im->levels == 1 && im->layers == 1 && im->depth <= 1 && !vktl_park_keep(im->last_frame, im->wr_frame, VKTL_KEEP_FRAMES) && pfb_avail();
        int j = overwrite_writer(im, w, nw, one2d);
        if (j < nw && vksm_cache_only(&g_smap, im, im->refs)) {
            c[nc++] = (prune_ent){.im = im, .last = im->last_frame, .gpu = 1};
            if (vka_sup_diag()) sup_note(im, w, nw, j, one2d, cur);
        }
    }
    if (!nc) return;
    int rd = prune_ids_gather(c, nc);
    if (rd) for (uint32_t r = 0; r < g_nrdp; r++) redirty_id((int)g_rdp[r].id);
    for (int k = 0; k < nc; k++) {
        vka_img *im = c[k].im;
        g_sup_n++; g_sup_b += im->bytes; vktl_gone_note(g_sup_gone, vktl_gone_key(im->mem, im->d.width, im->d.height, im->d.format), cur);
        img_evict_(im, !rd, RC_OVERWRITE);
    }
}
static VkResult image_create_view(const vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t level, uint32_t nlevels,
                                  uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz, VkImageView *out) {
    // A view in a format without storage use (an sRGB twin, or the image's own format when its storage use comes through a listed format: EXTENDED_USAGE, img_create)
    // leaves storage out; a view in another format that has it (R32_UINT over RGB9E5, R11G11B10 or RGBA8, bound as a shader image) keeps it (vka_fmtlist.h vkfl_view_usage)
    _Static_assert(VKFL_USAGE_STORAGE == VK_IMAGE_USAGE_STORAGE_BIT && VKFL_FEAT_STORAGE_IMAGE == VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, "vka_fmtlist.h usage bits");
    VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = vkfl_view_usage(im->usage, feats(fmt))};
    if (fmt == VK_FORMAT_R64_UINT) vu.usage &= VK_IMAGE_USAGE_STORAGE_BIT;   // the atomic view needs no sampling or attachment support
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = vu.usage != im->usage ? &vu : NULL, .image = im->img, .viewType = type, .format = fmt, .components = *swz, .subresourceRange = {asp, level, nlevels, layer, nlayers}};
    return vk.vkCreateImageView(V.dev, &ci, NULL, out);
}

// Block drain (DM_VK_IMG_DRAIN_MB=<MiB>, live, default 256; 0 = off). Small images share 64 MiB blocks (vka_imgmem.c), and a block's memory goes back only with its last
// image, so evicting an image whose block keeps others frees no RAM: neither the limit's prune nor the age-out shrank the blocks. Ocarina of Time's grew to 2,048-2,240 MiB
// over a route, 807-1,496 MiB of it free space (2026-12-08), the GPU memory climb that pushed its file-backed pools out of the page cache and the game toward lmkd.
// At most every 60 frames, while the blocks' free space is over the cap, the blocks whose every image may go now and be uploaded again (img_age_out's rule, unused for
// DM_VK_IMG_KEEP_FRAMES) are emptied, the emptiest first, up to DRAIN_STEP_MB of images a pass. An image comes back in the fullest block it fits when the game binds it
// again (DM_VK_IMGMEM_FIT). A block that keeps an image in use, a GPU-written one (its content is nowhere else), a held one or one read through the texture pool in the
// last ten keeps (pfb_frame) is left as it is (counted in the log line).
// Moves (DM_VK_IMG_MOVE_MB=<MiB>, live, default 32; 0 = off): on Ocarina of Time's route no block qualified: every block over half free kept an image in use, read through the
// pool or GPU-written (aw359, 2026-12-08). So the pass runs at a submission's start (vka_tex_prepare, with cb: nothing recorded in it has used an image yet), and a block over
// half free whose images may each go or be moved (img_movable) is emptied too: the ones that may go evicted, the others moved with their content (img_move) into other
// blocks, up to DM_VK_IMG_MOVE_MB of moved images a pass. Without cb (DM_VK_IMG_MOVE_MB=0) only evictions, as before
typedef struct { const void *blk; vka_img *im; uint8_t cls; } drain_ent;   // cls: 0 may go, 1 in use, held or read through the pool, 2 GPU-written, 3 to be moved
typedef struct { int at, n; vka_imem_blkinfo b; } drain_blk;
typedef struct { uint32_t *links[3]; int failed; } drain_slots;
enum { LOAD_IMAGES = 24, LOAD_VIEWS = 64 };
typedef struct { int images, views; uint32_t visits, writes; } load_budget;
typedef struct {
    uint64_t start, last, returned, packed, logged, copied;
    unsigned no_fit, skipped, slot, create, budget, incomplete, busy;
    int changed;
} drain_stats;
static drain_stats g_load_drain;
static int drain_cmp(const void *a, const void *b) { uintptr_t x = (uintptr_t)((const drain_ent *)a)->blk, y = (uintptr_t)((const drain_ent *)b)->blk; return (x > y) - (x < y); }
static int drain_size_cmp(const void *a, const void *b) {
    uint64_t x = ((const drain_ent *)a)->im->bytes, y = ((const drain_ent *)b)->im->bytes;
    return (x < y) - (x > y);
}
static int drain_blk_cmp(const void *a, const void *b) { uint64_t x = ((const drain_blk *)a)->b.room, y = ((const drain_blk *)b)->b.room; return (x < y) - (x > y); }   // emptiest first
// Whether an image may be moved to other memory with its content (img_move): not held from outside recording (the present reads img unlocked), not a level child or a level
// child's parent (the children share its VkImage), written at least once (its layout is GENERAL), not sparse, soft, video or zero-shared, and at most 16 levels.
// Single-sample only. Depth and stencil images move too (Ocarina of Time's half-free blocks were all kept by them, up to 202 images in 27 blocks): the copy is recorded into
// the submission's own command buffer with no pass open, as ds_here records a depth image's first content (the Turnip device loss came from a depth image first written in
// the upload batch), and Turnip's vkCmdCopyImage2 disables LRZ for a depth destination (tu_disable_lrz). Leave the old image of a put-off slot write
// (slot_late_locked) in place until the slot has switched to its new image.
// img_unmovable: the first reason an image may not be moved (g_mv_why, named in the drain's log), or -1
static int late_names(uint64_t serial);
enum { MV_NWHY = 10 };
static const char *const g_mv_why[MV_NWHY] = {"held from outside recording", "an old zero-shared image", "a level child or parent", "never written", "sparse", "soft", "video",
                                             "over 16 levels", "multisampled", "the old image of a put-off slot write"};
static int img_unmovable(const vka_img *im) {
    return im->holds ? 0 : im->zold ? 1 : im->par || im->nkids ? 2 : !im->inited ? 3 : im->rs ? 4 : im->soft ? 5 : im->is_video ? 6 : im->levels > 16 ? 7
         : im->samples != 1 ? 8 : late_names(im->serial) ? 9 : -1;
}
static int img_movable(const vka_img *im) { return im->img && !im->m.z && img_unmovable(im) < 0; }
static int move_slots(const vka_img *im, const vka_img *n, load_budget *idle);
static int drain_view(drain_slots *slots, uint64_t serial, VkImageView old, VkImageView replacement);
// A move preserves the image's creation parameters and does not count as load traffic.
// Packing reserves the run separately and needs every cached view. The ordinary drain
// can recreate unbound views on demand, as before.
static vka_img *move_create(const vka_img *im, const vka_imem *plan, drain_slots *slots) {
    vka_img *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    VkImage img;
    if (image_create_handle(im, &img)) { free(n); return NULL; }
    n->img = img; n->usage = im->usage;
    if (plan) {
        if (!vka_imem_bind_move(img, plan)) goto fail;
    } else {
        VkMemoryRequirements mr; vk.vkGetImageMemoryRequirements(V.dev, img, &mr);
        if (mr.size != im->bytes) goto fail;
        uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (mt == UINT32_MAX) mt = vka_mem_type(mr.memoryTypeBits, 0, 0);
        if (mt == UINT32_MAX || vka_imem_bind_kind(img, mt, &mr, im->gpu_owned || im->mode == ST_ZERO, &n->m)) goto fail;
    }
    view_ent **tail = &VIEWS(n);
    for (view_ent *v = im->views; v; v = v->next) {
        if (!plan) {
            int named = drain_view(slots, im->serial, v->v, VK_NULL_HANDLE);
            if (named < 0) goto fail;
            if (!named) continue;
        }
        view_ent *w = malloc(sizeof *w);
        if (!w) goto fail;
        *w = *v; w->next = NULL;
        if (image_create_view(n, v->f, v->t, v->asp, v->l0, v->nl, v->a0, v->na, &v->swz, &w->v)) { free(w); goto fail; }
        *tail = w; tail = &w->next;
    }
    return n;
fail:
    img_destroy(n);
    return NULL;
}
// A load pass reserves every destination and duplicates every cached view before it
// records anything for this block. Do not run image policy again (mip floor, usage,
// learned formats), count a move as new load traffic or create a fresh allocation.
static int load_reserve(drain_ent *e, int count, vka_img **dst, load_budget *left, drain_stats *stats, int idle) {
    const vka_imem *src[LOAD_IMAGES];
    vka_imem plan[LOAD_IMAGES] = {0};
    int views = 0;
    if (count > left->images) { stats->budget++; return 0; }
    for (int i = 0; i < count; i++) {
        src[i] = &e[i].im->m;
        for (view_ent *v = e[i].im->views; v; v = v->next)
            if (++views > left->views) { stats->budget++; return 0; }
    }
    // Reject an idle pass over its slot budget before reserving. Cancelling a
    // reservation caches a failed fit, which would also suppress the next load.
    if (idle) for (int i = 0; i < count; i++) if (!move_slots(e[i].im, NULL, left)) {
        stats->slot++;
        return 0;
    }
    int fit = vka_imem_plan(src, plan, (uint32_t)count);
    if (fit <= 0) {
        if (fit < 0) stats->skipped++; else stats->no_fit++;
        return 0;
    }
    if (!idle) for (int i = 0; i < count; i++) if (!move_slots(e[i].im, NULL, NULL)) {
        stats->slot++;
        vka_imem_finish(src[0], plan, (uint32_t)count, VKA_PACK_CANCEL);
        return 0;
    }
    // Charge attempts too, even if creating a later image or view fails.
    left->images -= count; left->views -= views;
    for (int i = 0; i < count; i++) {
        dst[i] = move_create(e[i].im, &plan[i], NULL);
        if (dst[i]) continue;
        stats->create++;
        for (int j = 0; j < i; j++) img_destroy(dst[j]);
        vka_imem_finish(src[0], plan, (uint32_t)count, VKA_PACK_CANCEL);
        return 0;
    }
    vka_imem_finish(src[0], plan, (uint32_t)count, idle ? VKA_PACK_IDLE : VKA_PACK_LOAD);
    for (int i = 0; i < count; i++) dst[i]->m = plan[i];
    return 1;
}
static int g_slots_incomplete;
static int drain_slots_ok(drain_slots *slots, const drain_ent *e, int count) {
    for (int i = 0; i < count; i++) if (e[i].cls == 3)
        for (view_ent *v = e[i].im->views; v; v = v->next)
            if (drain_view(slots, e[i].im->serial, v->v, VK_NULL_HANDLE) < 0) return 0;
    return 1;
}
// At submission start under g_tmu, copy every level and layer. Swap in place so
// all serials follow the move. The caller barriers the copies and invalidates
// the recording memo before any draws. Keep both allocations through the copy.
static int img_move(vka_img *im, VkCommandBuffer cb, vka_img *reserved, drain_slots *slots) {
    vka_img *n = reserved ? reserved : move_create(im, NULL, slots);
    if (!n) return 0;
    vka_img_barrier(cb, n->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c[16]; uint32_t nc = 0;
    for (uint32_t lv = 0; lv < im->levels && nc < 16; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        c[nc++] = (VkImageCopy){sr, {0, 0, 0}, sr, {0, 0, 0}, {im->w >> lv ? im->w >> lv : 1, im->h >> lv ? im->h >> lv : 1, im->depth >> lv ? im->depth >> lv : 1}};
    }
    vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, nc, c);
    VkImage oi = im->img; vka_imem od = im->m; void *ov = im->views; uint64_t ob = im->bytes;
    uint64_t pf = vka_rp_prep_fence();
    if (reserved) move_slots(im, n, NULL);
    else {
        // The new list has just the views with slots, in the old list's order.
        view_ent *w = n->views;
        for (view_ent *v = im->views; v && w; v = v->next)
            if (drain_view(slots, im->serial, v->v, w->v) > 0) w = w->next;
    }
    im->img = n->img; im->m = n->m; im->views = n->views; im->first_fence = pf;
    if (im->last_fence < pf) im->last_fence = pf;   // even a cold destination is in use until this copy finishes
    n->img = oi; n->m = od; n->views = ov; n->bytes = ob;
    vka_after(reserved ? pf : vka_fence_last() + 1, img_destroy, n);
    return 1;
}
// Follow the cache's load edges, including three seconds after the working set
// returns. Count actual releases (including normal retirement) separately from
// copies recorded. g_tmu serializes this with the load detector.
static int load_drain_tick(int enabled, uint64_t now, uint64_t frame) {
    if (g_load_end_ns && now - g_load_end_ns >= VKTL_LOAD_TAIL_NS) g_load_end_ns = 0;
    int on = enabled && (g_img_load.on || g_load_end_ns);
    if (!on && !g_load_drain.start) return 0;
    uint64_t packed, returned = vka_imem_returns(&packed, NULL);
    if (!g_load_drain.start) {
        g_load_drain.start = now; g_load_drain.logged = returned; g_load_drain.returned = returned; g_load_drain.packed = packed;
    }
    int due = !on || !g_load_drain.last || now - g_load_drain.last >= 1000000000ull;
    if (due && (g_load_drain.changed || returned != g_load_drain.logged)) {
        VLOGQ(tex, "image load drain: frame %llu +%.2f s, %.0f MiB returned in blocks (%.0f MiB by moves), %.1f MiB copied, %.1f MiB free in blocks, "
                   "blocks refused: no fit %u, cached or unavailable %u, ambiguous slot %u, create/bind/view %u, budget %u; prepares skipped: incomplete slots %u, busy %u",
              (unsigned long long)frame, (now - g_load_drain.start) / 1e9, (returned - g_load_drain.returned) / 1048576.0,
              (packed - g_load_drain.packed) / 1048576.0, g_load_drain.copied / 1048576.0, vka_imem_slack() / 1048576.0,
              g_load_drain.no_fit, g_load_drain.skipped, g_load_drain.slot, g_load_drain.create, g_load_drain.budget, g_load_drain.incomplete, g_load_drain.busy);
        g_load_drain.changed = 0;
        g_load_drain.last = now; g_load_drain.logged = returned;
    }
    if (!on) memset(&g_load_drain, 0, sizeof g_load_drain);
    return on;
}
// Moves wait for a prepare at which every submission before the one being recorded (its fence from the replay worker: vka_rp_prep_fence) is done (up to DRAIN_IDLE_WAIT frames; then the pass evicts only). A moved image's
// texture IDs name its new image at once, and every part handed to the GPU reads the pool set when it runs (slot_late_locked): one still on the GPU would sample the new
// image before the copy. Putting the slot write off instead leaves the part being recorded reading the old image while its draws write the new one
static uint64_t g_drain_mv_pass, g_drain_mv_timeout;
static void img_drain_blocks(uint64_t cur_frame, VkCommandBuffer cb) {   // caller holds g_tmu; cb: the submission's, at its start (vka_tex_prepare), for moves
    enum { DRAIN_STEP_MB = 64, DRAIN_IDLE_WAIT = 60, DRAIN_MOVE_MAX = 128 };   // DRAIN_MOVE_MAX: images moved a pass (each one an image made, bound and copied on this thread)
    int cap = VKA_ENV("DM_VK_IMG_DRAIN_MB", 256), mmb = cb ? VKA_ENV("DM_VK_IMG_MOVE_MB", 32) : 0; static uint64_t last;
    int enabled = cap > 0 && cur_frame && !VKA_ENV("DM_VK_EAGER_TEX", 0);
    // A later submission may have run before this one on another replay queue.
    // The contiguous done fence alone cannot tell whether that work is still live.
    static uint64_t highest;
    uint64_t pf = vka_rp_prep_fence();
    if (pf > highest) highest = pf;
    int was = g_load_drain.start != 0;
    int load = (was || g_img_load.on || g_load_end_ns) && load_drain_tick(enabled && mmb > 0 && VKA_ENV("DM_VK_IMG_LOAD_DRAIN", 1), now_ns(), cur_frame);
    if (!enabled) return;
    if (load) {
        if (was && cur_frame - last < 3) return;
        if (g_slots_incomplete) { g_load_drain.incomplete++; g_load_drain.changed = 1; return; }
    } else if (cur_frame - last < 60) return;
    if (mmb > 0 && (!pf || pf < highest || g_slots_incomplete || vka_done() + 1 != pf)) {
        if (load) { g_load_drain.busy++; g_load_drain.changed = 1; return; }
        if (cur_frame - last < 60 + DRAIN_IDLE_WAIT) return;
        mmb = 0; g_drain_mv_timeout++;
    } else if (mmb > 0) g_drain_mv_pass++;
    last = cur_frame;
    uint64_t t_pass = now_ns(), slack = vka_imem_slack(), capb = load ? (8ull << 20) - 1 : (uint64_t)cap << 20;
    // Between loads use only the otherwise idle 60-frame pass. No waiting, new memory blocks or evictions.
    // Reserve all the views and ranges before recording. Limit the work to one block, 1 MiB, four images and eight views.
    int idle = !load && !g_img_load.on && !g_img_load.frame && !g_load_end_ns && slack <= capb && g_nlive <= 4096
               && VKA_ENV("DM_VK_IMG_IDLE_PACK", 1) && VKA_ENV("DM_VK_IMG_LOAD_DROP", 1) && VKA_ENV("DM_VK_IMG_LIMIT_MB", 0) <= 0
               && vktl_idle_pack(VKA_ENV("DM_VK_RAM_SAVER", 0), slack, mmb, g_slots_incomplete, pf, highest);
    if (!idle && slack <= capb) return;
    if (idle) capb = (8ull << 20) - 1;
    int pack = load || idle;
    drain_stats pass = {0}, *stats = idle ? &pass : &g_load_drain;
    static drain_ent *e; static drain_blk *g; static prune_ent *sel; static int ecap;
    if (!g_nlive) return;
    if (ecap < g_nlive) {
        int n = g_nlive + 256; drain_ent *a = realloc(e, (size_t)n * sizeof *a); if (!a) return; e = a;
        drain_blk *b = realloc(g, (size_t)n * sizeof *b); if (!b) return; g = b;
        prune_ent *c = realloc(sel, (size_t)n * sizeof *c); if (!c) return; sel = c; ecap = n;
    }
    enum { DRAIN_MIN_FRAMES = 300, DRAIN_POOL_MULT = 10 };   // (never colder than DRAIN_MIN_FRAMES, whatever DM_VK_IMG_KEEP_FRAMES says: a working-set image would go and come back each pass)
    uint64_t done_fence = vka_done(), keep = (uint64_t)img_keep_frames_env(); int video = dm_movie_playing(), ne = 0;
    if (keep < DRAIN_MIN_FRAMES) keep = DRAIN_MIN_FRAMES;
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i];
        if (!im->m.blk || im->m.z) continue;
        int gpu = im->gpu_owned;
        // pfb_frame: a texture the GPU read through the pool gets the null view when evicted and reads 0 for a frame when it is read again ("Texture pool reads"), so one
        // read that way stays until DRAIN_POOL_MULT times the keep went by since (a lightmap of an area left long ago no longer holds its block for good).
        // refs == smap_n: vksm_cache_only's test from the image's own count (vksm_cache_only walks the whole map, per image: too slow for every cold image each pass)
        int pool_hot = im->pfb_frame && cur_frame - im->pfb_frame <= keep * DRAIN_POOL_MULT;
        int go = !pack && !gpu && !im->nkids && !pool_hot && im->last_frame && cur_frame - im->last_frame > keep && im->refs == (int)im->smap_n
                 && vktl_evictable(cur_frame, im->last_frame, im->holds, 0, im->is_video && video, im->last_fence && done_fence < im->last_fence, 0);
        e[ne++] = (drain_ent){im->m.blk, im, (uint8_t)(go ? 0 : mmb > 0 && img_movable(im) ? 3 : gpu ? 2 : 1)};
    }
    qsort(e, (size_t)ne, sizeof *e, drain_cmp);
    int ng = 0, nblk = 0, by_gpu = 0, by_use = 0;   // blocks over half free that stay: one keeps a GPU-written image, or only images in use, held or read through the pool (none movable)
    // Why those stay: by_runs blocks hold runs of no image in the cache (runs_out: parked images, or memory freed and waiting for its fence); why[]: their images that may
    // not move, by img_unmovable's reason; busy: images not moved because this pass waited out an idle GPU (DRAIN_IDLE_WAIT)
    int by_runs = 0, why[MV_NWHY] = {0}, busy = 0; uint32_t runs_out = 0;
    for (int i = 0; i < ne;) {
        int j = i, ngo = 0, nmv = 0, ngpu = 0;
        for (; j < ne && e[j].blk == e[i].blk; j++) ngo += !e[j].cls, nmv += e[j].cls == 3, ngpu += e[j].cls == 2;
        vka_imem_blkinfo bi; vka_imem_blk_info(&e[i].im->m, &bi);
        nblk++;
        // (runs over n: another image of the block, not in the cache, or one whose memory is not back yet; a block with moves only when over half free: the copy is worth it)
        int worth = idle ? bi.used <= (1ull << 20) && bi.used + bi.room <= slack : pack ? bi.room && bi.used + bi.room <= slack : !nmv || bi.room > bi.used;
        if (worth && ngo + nmv == j - i && bi.runs == (uint32_t)(j - i)) g[ng++] = (drain_blk){i, j - i, bi};
        else if (bi.room > bi.used) {
            if (ngpu) by_gpu++; else by_use++;
            if (bi.runs != (uint32_t)(j - i)) { by_runs++; runs_out += bi.runs > (uint32_t)(j - i) ? bi.runs - (uint32_t)(j - i) : 0; }
            for (int q = i; q < j; q++) if (e[q].cls == 1 || e[q].cls == 2) { int w = mmb > 0 ? img_unmovable(e[q].im) : -1; if (w >= 0) why[w]++; else busy++; }
        }
        i = j;
    }
    qsort(g, (size_t)ng, sizeof *g, drain_blk_cmp);
    // On a packing pass every selected image moves. A block that will not fit
    // entirely in existing holes stays intact. There is no eviction timeout.
    // left: the free space once this pass's blocks are emptied. A freed block takes its room out of it; the memory type's kept empty block (the first emptied of a type
    // with none, vka_imem_free) stays, and adds its images' bytes to it
    // mv_b: the bytes of the images moved this pass (DM_VK_IMG_MOVE_MB); a block whose moves would pass it waits for a later pass. sel[k].gpu: 1 = to be moved
    // av: the blocks moved images must not go to: every block this pass empties, and the ones waiting for the move budget (a moved image put there would move again)
    // A freed block takes its room and the moved bytes (placed in other blocks' free space) out of left; the kept empty block adds its evicted bytes
    int ns = 0, nb = 0, nav = 0, over = 0, mv_n = 0; uint64_t img_b = 0, mv_b = 0, left = slack, mvcap = (uint64_t)(mmb > 0 ? mmb : 0) << 20; uint8_t spare[VK_MAX_MEMORY_TYPES] = {0};
    drain_slots slots = {0};
    enum { NAV = 64 };
    const void *av[NAV]; vka_img *reserved[LOAD_IMAGES];
    load_budget budget = idle ? (load_budget){4, 8, 262144, 8} : (load_budget){LOAD_IMAGES, LOAD_VIEWS, 0, 0};
    static int idle_next;   // sorted rank only, under g_tmu
    vktl_drain_span span = vktl_drain_scan(idle, ng, &idle_next);
    for (int k = span.first; k < span.end && img_b < (uint64_t)DRAIN_STEP_MB << 20 && left > capb; k++) {
        uint64_t bm = 0; int bn = 0; for (int q = g[k].at; q < g[k].at + g[k].n; q++) if (e[q].cls == 3) bm += e[q].im->bytes, bn++;
        if (pack) {
            // Empty whole blocks only. Try the largest runs first.
            stats->changed = 1;
            if (mv_b + bm > mvcap || bn > budget.images || g[k].b.used + g[k].b.room > left) { stats->budget++; continue; }
            qsort(e + g[k].at, (size_t)bn, sizeof *e, drain_size_cmp);
            if (!load_reserve(e + g[k].at, bn, reserved + ns, &budget, stats, idle)) continue;
        } else if (bm) {
            if (mv_b + bm > mvcap || mv_n + bn > DRAIN_MOVE_MAX || nav == NAV) { over++; if (nav < NAV) av[nav++] = e[g[k].at].blk; continue; }
            if (!drain_slots_ok(&slots, e + g[k].at, g[k].n)) continue;
        }
        if (!pack && nav < NAV) av[nav++] = e[g[k].at].blk;
        mv_b += bm; mv_n += bn; nb++;
        for (int q = g[k].at; q < g[k].at + g[k].n; q++) { sel[ns++] = (prune_ent){.im = e[q].im, .last = e[q].im->last_frame, .gpu = e[q].cls == 3}; img_b += e[q].im->bytes; }
        uint32_t t = g[k].b.type < VK_MAX_MEMORY_TYPES ? g[k].b.type : 0;
        if (idle) { idle_next = 0; break; }
        if (pack) left -= g[k].b.room + g[k].b.used;
        else if (g[k].b.spare || spare[t]) left = left > g[k].b.room + bm ? left - g[k].b.room - bm : 0;
        else { spare[t] = 1; left += g[k].b.used > bm ? g[k].b.used - bm : 0; }
    }
    if (pack && !ns) {
        if (idle && ng) VLOGQ(tex, "image idle pack skipped: %d blocks, no fit %u, cached %u, slots %u, create %u, budget %u",
                             ng, stats->no_fit, stats->skipped, stats->slot, stats->create, stats->budget);
        return;
    }
    enum { DRAIN_LOG_MAX = 1000 };   // (a pass every 60 frames or more: about 300 lines in a 7-minute route)
    static _Atomic int nlog;
    char wb[512]; int wl = 0; wb[0] = 0;
    for (int w = 0; w < MV_NWHY && wl < (int)sizeof wb; w++) if (why[w]) wl += snprintf(wb + wl, sizeof wb - (size_t)wl, "%s%d %s", wl ? ", " : "", why[w], g_mv_why[w]);
    if (!ns) {
        free(slots.links[0]); free(slots.links[2]);
        if (atomic_fetch_add(&nlog, 1) < DRAIN_LOG_MAX)
            VLOGQ(tex, "image memory blocks: %.0f MiB free in %d blocks, none can be emptied now (over half free and kept: %d by a GPU-written image, %d by images in use, held or read through the pool; "
                       "%d of them hold %u runs of no image in the cache; images there that may not move: %s; %d not moved for want of an idle GPU; %d waiting for the move budget; pass %.2f ms; "
                       "DM_VK_IMG_DRAIN_MB %d, DM_VK_IMG_MOVE_MB %d)", slack / 1048576.0, nblk, by_gpu, by_use, by_runs, runs_out, wl ? wb : "none", busy, over, (now_ns() - t_pass) / 1e6, cap, mmb);
        return;
    }
    uint64_t before = g_img_bytes, moved_b = 0, t0 = now_ns(); int nmoved = 0, nmfail = 0, nev = 0;
    if (nav) vka_imem_avoid(av, nav);
    // Moved views follow their actual slots. Only evictions need the current registrations.
    int rd = ns > mv_n && prune_ids_gather(sel, ns); uint32_t rd_at = 0;
    for (int k = 0; k < ns; k++) {
        if (!sel[k].gpu) {
            if (rd) { while (rd_at < g_nrdp && g_rdp[rd_at].k < (uint32_t)k) rd_at++; for (; rd_at < g_nrdp && g_rdp[rd_at].k == (uint32_t)k; rd_at++) redirty_id((int)g_rdp[rd_at].id); }
            img_evict_(sel[k].im, !rd, RC_DRAIN); nev++; continue;
        }
        uint64_t b = sel[k].im->bytes;
        if (img_move(sel[k].im, cb, pack ? reserved[k] : NULL, &slots)) { nmoved++; moved_b += b; } else nmfail++;
    }
    free(slots.links[0]); free(slots.links[2]);
    if (nav) vka_imem_avoid(NULL, 0);
    uint64_t dt = now_ns() - t0;
    if (nmoved) { vka_barrier(cb); atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release); }   // (the copies before anything later in the submission writes or reads the
    // new images; views made of the old ones are gone: the recording memo is made again)
    if (idle) {
        uint64_t retired; vka_imem_returns(NULL, &retired);
        VLOGQ(tex, "image idle pack: frame %llu, %d images, %.2f MiB copied, %.1f MiB free before, %.2f ms, %.0f MiB returned by earlier idle moves",
              (unsigned long long)cur_frame, nmoved, moved_b / 1048576.0, slack / 1048576.0, (now_ns() - t_pass) / 1e6, retired / 1048576.0);
        return;
    }
    if (load) { stats->copied += moved_b; return; }
    uint64_t freed = before > g_img_bytes ? before - g_img_bytes : 0;   // (only evictions change the live bytes)
    if (g_img_saver.cap) g_img_saver.drain_freed += freed;
    g_img_evict_n += (uint64_t)nev; g_img_evict_b += freed;
    if (atomic_fetch_add(&nlog, 1) < DRAIN_LOG_MAX) VLOGQ(tex, "image memory blocks drained: %d blocks emptied: %d images evicted (%.1f MiB, unused for %llu+ frames), %d moved with their content (%.1f MiB copied, "
                                               "%d could not be: their blocks stay; %.2f ms; passes with moves %llu, %llu without them for want of an idle GPU), %.0f MiB free in %d blocks before (over half free and kept: %d by a GPU-written image, %d by images in use, held or read "
                                               "through the pool; %d of them hold %u runs of no image in the cache; images there that may not move: %s; %d not moved for want of an idle GPU; "
                                               "%d waiting for the move budget; pass %.2f ms; DM_VK_IMG_DRAIN_MB %d, DM_VK_IMG_MOVE_MB %d)",
                                               nb, nev, freed / 1048576.0, (unsigned long long)keep, nmoved, moved_b / 1048576.0, nmfail, dt / 1e6, (unsigned long long)g_drain_mv_pass, (unsigned long long)g_drain_mv_timeout, slack / 1048576.0, nblk, by_gpu, by_use, by_runs, runs_out, wl ? wb : "none", busy, over,
                                               (now_ns() - t_pass) / 1e6, cap, mmb);
}
static void vka_tex_prune_locked(int prepare, int ordered) {
    if (!vktl_prune_here(ordered, prepare)) return;
    uint64_t cur_frame = vka_frame();
    if (!cur_frame) return;
    park_expire(cur_frame);
    vktl_cfg cfg = img_cfg();
    img_limit_update(cur_frame, cfg);
    // Spares go at once under pressure, and while Strong is out of RAM: MemAvailable can be under its reserve with PSI under the pressed threshold (e8zb, 2026-12-11: 9 small
    // spares, 87 MiB, held into the last area load, where Strong ran out of RAM at 187 MiB). Each prune frees what came back since the last, so an image evicted for a new one
    // still hands its memory on within the frame
    vka_imem_spare_tick(g_psi.pressed || g_img_tight);
    img_age_out(cur_frame);
    img_overwritten_out(cur_frame);
    int pressed = g_psi.pressed;
    uint64_t total_bytes = g_img_bytes + vka_imem_zbytes();
    // DM_VK_PRUNE_MS=<ms> (0, the default: all at once): the most replay-thread time a frame gives to evictions. A prune takes the cache from its limit down a sixteenth,
    // about 900 images in Mario Kart World at a 2300 MiB limit, and that took 0.8-1.2 s in one frame on Turnip (Adreno 740; each race lap met one). With a budget the
    // evictions go on in the next frames until the target is reached; the cache is over its limit by what was made meanwhile
    static uint64_t prune_frame, prune_ns; static int base_more, saver_more;
    uint64_t budget_ns = (uint64_t)VKA_ENV("DM_VK_PRUNE_MS", 0) * 1000000ull, t_prune = 0;
    if (!budget_ns) base_more = saver_more = 0;
    uint64_t base_target = vktl_target(g_img_base_lim, g_img_keep, &cfg, pressed);
    int base_due = vktl_prune_due(total_bytes, g_img_base_lim, base_target, base_more);
    // Strong can reclaim uploads outside the working set even when the ordinary prune has a lower
    // target but must keep those uploads. Stop using this shorter window once the new image fits.
    static uint64_t room_dry;
    uint64_t room_floor = vktl_keep_bytes(g_img_ws);
    uint64_t room_target = vklr_room_target(total_bytes, g_room, room_floor);
    int room_due = g_room && g_img_base_lim && room_target < total_bytes && room_dry != cur_frame;
    g_room = 0;
    uint64_t saver_keep = g_img_saver.keep, saver_limit = 0, saver_target = 0;
    if (g_img_saver.cap) {
        saver_limit = vktl_saver_live_limit(g_img_saver.cap, vka_imem_slack() + vka_imem_spare_bytes(), saver_keep);
        saver_target = vktl_target(saver_limit, saver_keep, &cfg, pressed);
        if (total_bytes <= saver_limit) g_img_saver.dry_bytes = 0;
    }
    uint64_t limit_bytes = vktl_saver_limit(g_img_base_lim, saver_limit);
    int saver_due = saver_limit && saver_limit < g_img_base_lim && g_img_saver.dry_frame != cur_frame + 1 &&
                    vktl_saver_prune_due(total_bytes, saver_limit, saver_target, saver_more, g_img_saver.dry_bytes);
    if (!base_due) base_more = 0;
    if (!saver_due) saver_more = 0;
    if (!room_due && (g_prune_dry == cur_frame || (!base_due && !saver_due))) return;
    uint64_t target = base_due ? base_target : total_bytes;
    if (saver_due && saver_target < target) target = saver_target;
    if (room_due && room_target < target) target = room_target;
    if (budget_ns) {
        if (prune_frame != cur_frame) { prune_frame = cur_frame; prune_ns = 0; }
        if (prune_ns >= budget_ns) return;
        t_prune = now_ns();
    }
    static prune_ent *c; static int ccap; int nc = 0;
    if (ccap < g_nlive) { ccap = g_nlive + 256; c = realloc(c, (size_t)ccap * sizeof *c); }
    uint64_t done_fence = vka_done(); int video = dm_movie_playing();
    // A texture a shader reads only through the pool (a bindless handle from a record in a storage buffer: Ocarina of Time's lightmaps) is never bound by a draw,
    // so its last_frame does not move: evicting it rewrote its slot (redirty_ids), write_tex made it again at the next submission, and the cache evicted and
    // remade thousands of images a second (Turnip under 1 fps, a crash in Qualcomm's driver). An image a live pool slot names is in use: it stays, and a working
    // set over the limit is kept (logged below). Only with DM_VK_EAGER_TEX=1 (default 0): without it no image is made for a slot alone, so nothing to keep
    // Ocarina's baked-lighting atlases are such images too (DM_VK_OOT_LIGHT_ATLAS_PREFETCH): evicted after 300 frames unread and made again by write_tex one frame later,
    // up to 187 MB of them in one frame every 301 frames in Zora's Domain (frames of 100-355 ms under the RAM saver)
    int eager = VKA_ENV("DM_VK_EAGER_TEX", 0), pool_keep = eager || oot_atlas_prefetch(), npool = 0;
    if (pool_keep)
        for (int id = 1; id < g_ntreg; id++) {
            const treg_ent *te = &g_treg[id];
            if (!eager && !oot_light_atlas(te)) continue;
            if (!te->t.serial || (te->t.pool && te->pgen && !nvn_pool_registration_live(&te->t, te->pgen))) continue;   // (a finalized pool's slot has the null view: treg_dead)
            smap_ent *se = map_get(te->t.serial);
            if (se && se->im && se->im->pool_frame != cur_frame) { se->im->pool_frame = cur_frame; npool++; }
        }
    uint64_t gpu_kept = 0; int ngpu_kept = 0;
    // The shipped pressure policy (DM_VK_IMG_PSI=1) also keeps the working set out of the candidates: the target is never under it, but the array order is the LRU order and
    // a GPU-only image is protected for 120 frames, so the oldest candidate can be one the scene used 3 frames ago (and g_img_ws is up to 60 frames stale). With the pressure
    // term off (DM_VK_IMG_PSI=0) there is none of that: the cache is the build before this rule. A pinned limit replaces the rule, and this guard with it
    int pinned = g_img_pinned > 0;
    // DM_VK_IMG_DIAG: what keeps each image from this pass, by the first rule that keeps it and frames since it was drawn (prune_blk_log). Since 484 (e8v, 2026-12-11:
    // 469 MiB counted evictable at death, but the light atlases a pool slot names never are)
    int once_pf = g_park_once_bytes && vktl_park_once_pressure(cfg.saver, g_img_tight, saver_due) ? park_frames() : 0;
    unsigned rc_start = g_rc.at;
    int dg = VKA_ENVF("DM_VK_IMG_DIAG", 0.0) > 0;
    if (dg) memset(g_pblk, 0, sizeof g_pblk);
#define PBLK(k, im) do { if (dg) g_pblk[k][prune_age_b(cur_frame, (im)->last_frame)] += (im)->bytes; } while (0)
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i];
        if (pool_keep && im->pool_frame == cur_frame) { PBLK(PB_SLOT, im); continue; }
        if (im->nkids) { PBLK(PB_PARENT, im); continue; }   // (a level child's parent: its children see its image)
        // Only unreferenced, parked images can use the exception. Keep the saver's age and recurrence guards and the GPU fence and grace below.
        int once = once_pf && !im->refs && im->gpu_owned && !im->holds && !im->is_video && im->last_fence <= done_fence &&
                   !vktl_skip_keep(g_img_saver.keep_frames, cur_frame, im->last_frame) && !img_pool_dead(im) && park_once_stale(im, cur_frame, once_pf);
        int base = !once && base_due && !vktl_skip_ws(&cfg, pinned, cur_frame, im->last_frame) && !vktl_skip_keep(g_img_keep_fr, cur_frame, im->last_frame);
        // Apart from these keeps only uploadable images can go to meet the process budget. The ordinary prune keeps its own eligibility and target.
        int saver = saver_due && vktl_saver_candidate((uint64_t)g_img_saver.keep_frames, cur_frame, im->last_frame, im->bytes, im->holds, im->gpu_owned && !once, im->is_video, im->saver_recurs);
        int room = room_due && vktl_saver_candidate(VKTL_WS_FRAMES, cur_frame, im->last_frame, im->bytes, im->holds, im->gpu_owned, im->is_video, im->saver_recurs);
        if (!base && !saver && !room) {   // (an image past the saver's own window that it still refuses is GPU-written or in use: vktl_saver_candidate)
            uint64_t sk = im->saver_recurs && (uint64_t)g_img_saver.keep_frames < VKTL_SHIELD_WINDOW ? VKTL_SHIELD_WINDOW : (uint64_t)g_img_saver.keep_frames;
            int aged = saver_due && !vktl_skip_keep(sk, cur_frame, im->last_frame);
            PBLK(!aged ? PB_WINDOW : im->gpu_owned ? PB_GPU : PB_USE, im); continue;
        }
        int gpu = im->gpu_owned;
        if (gpu && !once && !gpu_redrawn(im)) { PBLK(PB_GPU, im); gpu_kept += im->bytes; ngpu_kept++; continue; }   // (its content is nowhere else: vktl_gpu_redrawn)
        if (vktl_evictable(cur_frame, im->last_frame, im->holds, gpu, im->is_video && video, im->last_fence && done_fence < im->last_fence, once || (gpu && gpu_allowed(im)))) {
            PBLK(PB_LEFT, im); c[nc++] = (prune_ent){im, im->last_frame, once ? VKTL_ONCE_FIRST : gpu, base, saver, room};
        } else if (im->gpu_owned) { PBLK(PB_GPU, im); gpu_kept += im->bytes; ngpu_kept++; }
        else PBLK(PB_USE, im);
    }
#undef PBLK
    qsort(c, (size_t)nc, sizeof *c, prune_cmp);
    uint64_t bytes_freed = 0; int pruned = 0;
    // An eviction is whole images, so one of them can cross what the target respects: refused when what would be left is under what the policy keeps. A zero-shared image
    // (im->bytes 0, its bytes the shared allocation's, counted once in total_bytes and released with the last image of its create info) is not predicted here: it is never
    // in the working set either (that exclusion ran above), and the working set is what this guard protects. The prerequisite is vktl_sub's: a lone image is the whole cache
    uint64_t last_age = 0;
    int cut = 0, rd = 0; uint32_t rd_at = 0;   // rd: the candidates' IDs gathered (1), not yet (0), or no memory for them (-1: redirty_ids per image)
    for (int k = 0; k < nc && total_bytes > target; k++) {
        int base = c[k].base && total_bytes > base_target, saver = c[k].saver && total_bytes > saver_target;
        int room = c[k].room && total_bytes > room_target;
        if (!base && !saver && !room) continue;
        if (budget_ns && vktl_budget_spent(budget_ns, k, prune_ns + (now_ns() - t_prune))) { cut = 1; break; }
        uint64_t bytes = c[k].im->bytes;
        int base_ok = base && !vktl_guard_ws(&cfg, pinned, total_bytes, bytes, g_img_keep);
        if (!base_ok && !(saver && vktl_sub(total_bytes, bytes) >= saver_keep) &&
                        !(room && vktl_sub(total_bytes, bytes) >= room_floor)) continue;
        if (!vksm_cache_only(&g_smap, c[k].im, c[k].im->refs)) continue;
        uint64_t before = g_img_bytes + vka_imem_zbytes();
        if (c[k].gpu == VKTL_ONCE_FIRST) g_park_pressure++;
        else if (c[k].gpu) gpu_gone(c[k].im, cur_frame, g_psi_shrink ? GPU_GATE : GPU_LOAD);
        if (!rd) rd = prune_ids_gather(c, nc) ? 1 : -1;
        if (rd > 0) { while (rd_at < g_nrdp && g_rdp[rd_at].k < (uint32_t)k) rd_at++; for (; rd_at < g_nrdp && g_rdp[rd_at].k == (uint32_t)k; rd_at++) redirty_id((int)g_rdp[rd_at].id); }
        if (!base_ok) {   // (the saver alone took it)
            vktl_gone_note(g_saver_gone, vktl_gone_key(c[k].im->mem, c[k].im->d.width, c[k].im->d.height, c[k].im->d.format), cur_frame);
            g_img_saver.evicted++; g_img_saver.evicted_bytes += bytes;
        }
        if (dg) g_pblk[PB_LEFT][prune_age_b(cur_frame, c[k].last)] -= bytes;
        img_evict_(c[k].im, rd < 0, base_ok ? RC_BASE : RC_SAVER);
        uint64_t after = g_img_bytes + vka_imem_zbytes(), b = before > after ? before - after : 0;
        pruned++; bytes_freed += b; total_bytes = after; last_age = cur_frame - c[k].last;   // (skipped candidates break the array's order: not c[pruned - 1])
    }
    if (budget_ns) {
        prune_ns += now_ns() - t_prune;
        base_more = cut && base_due && total_bytes > base_target;
        saver_more = cut && saver_due && total_bytes > saver_target;
    }
    // A completed pass can leave only protected images, or no image small enough for the floor's remaining headroom.
    // dry_frame: no saver pass again this frame (an area load's hundreds of misses would each rescan and sort the live images for nothing)
    if (saver_due && !cut && total_bytes > saver_target) { g_img_saver.dry_bytes = total_bytes; g_img_saver.dry_frame = cur_frame + 1; }
    if (dg && (g_img_tight || g_img_saver.dry_frame == cur_frame + 1)) prune_blk_log(cur_frame, total_bytes, target, bytes_freed);
    if (pruned && rc_on()) rc_shadow(rc_start, cur_frame, done_fence);
    g_img_evict_n += (uint64_t)pruned; g_img_evict_b += bytes_freed;
    if (pruned) {
        static _Atomic int n; static int was_cut;   // (a prune spread over frames is one line, its first)
        int quiet = was_cut; was_cut = cut;
        if (!quiet && atomic_fetch_add(&n, 1) < 128)
            VLOGQ(tex, "image cache pruned: evicted %d images unused for %llu+ frames (%.1f MiB freed, %d live remaining, %.1f MiB, limit %.0f MiB)%s",
                 pruned, (unsigned long long)last_age, bytes_freed / 1048576.0, g_nlive, total_bytes / 1048576.0, limit_bytes / 1048576.0,
                 cut ? "; the frame's budget is spent, the rest in the next frames (DM_VK_PRUNE_MS)" : "");
    }
    if (total_bytes > g_img_base_lim && !cut) g_prune_dry = cur_frame;
    if (room_due && !cut && total_bytes > room_target) room_dry = cur_frame;
    if (total_bytes > limit_bytes && !cut) {   // what is left is in use: kept over the limit (logged when the excess first appears and each time it grows by 256 MiB)
        static uint64_t logged; static _Atomic int n;
        if (total_bytes >= logged + 256 * VKTL_MIB && atomic_fetch_add(&n, 1) < 8) {
            logged = total_bytes;
            VLOGQ(tex, "image cache over its limit: %.0f MiB of images, limit %.0f MiB; the rest was used in the last %d frames, is held, is named by a texture pool slot (%d images) or is GPU-written (%d images, %.0f MiB: its content cannot be uploaded again), so it stays",
                 total_bytes / 1048576.0, limit_bytes / 1048576.0, VKTL_KEEP_FRAMES, npool, ngpu_kept, gpu_kept / 1048576.0);
        }
    }
}

#include "vka_resscale.inc"   // PEANUTS (350): resolution scale (DM_RES_SCALE)

// ---------- Level children ----------
// On the Switch textures over the same pool memory are one storage. A texture whose storage is levels k.. of a live image's (nvn_tex_level_of: the same format and the same
// layout level by level) is a child of that image: par's VkImage seen from level k, not an image of its own. Mario Tennis Fever draws its far shadows through a 3584x3584 depth
// texture over level 1 of its 7168x7168 shadow map and samples the map: made an image of its own, the far shadows never reached the map (a tree's shadow half drawn).
// The parent is looked for where its level k would put it (nvn_tex_parent_off, k 1-4), among the live images of that storage address. Only a parent made first, of one layer and
// one sample, not sparse, soft, zero-shared, video or a child itself; it is not evicted while it has children and neither is remade (img_storage_upgrade). Caller holds g_tmu
static int g_nnp; static void null_pend_note(const uint8_t *mem);   // (slots written with the null view, waiting for an image of their storage: "Texture objects over storage an image holds")
static vka_img *level_child(const tex_t *t, const vka_fmt *f) {
    if (!t->mem || t->d.target != NVN_TEXTURE_TARGET_2D || !VKA_ENV("DM_VK_LEVEL_SHARE", 1)) return NULL;
    uint32_t cn = t->d.levels ? t->d.levels : 1;
    for (unsigned k = 1; k <= 4; k++) {
        uint64_t off = nvn_tex_parent_off(&t->d, k);
        if (!off || off > (uintptr_t)t->mem) continue;
        const uint8_t *pm = t->mem - off; int lk; unsigned kk = 0;
        for (vka_img *p = live_first(pm, &lk); p; p = live_next(p, pm, &lk)) {
            if (p->par || p->base || p->rs || p->soft || p->m.z || p->is_video || p->pdead || img_pool_dead(p) || p->f.vk != f->vk || p->layers != 1 || p->samples != 1 ||
                k + cn > p->levels || !nvn_tex_level_of(&p->d, &t->d, off, &kk) || kk != k) continue;
            vka_img *c = calloc(1, sizeof *c);
            if (!c) return NULL;
            c->serial = t->serial; c->mem = t->mem; c->d = t->d; c->L = t->L;
            c->img = p->img; c->f = p->f; c->usage = p->usage; c->aspect = p->aspect; c->cflags = p->cflags; c->nvf = p->nvf; memcpy(c->vf, p->vf, sizeof c->vf); c->fl = p->fl;
            c->w = p->w; c->h = p->h; c->depth = p->depth; c->layers = p->layers; c->levels = p->levels; c->samples = p->samples;
            c->refs = 1; c->inited = 1; c->gpu_owned = p->gpu_owned; c->mode = p->mode; c->pool = p->pool; c->pgen = p->pgen; c->pfin = p->pfin;
            c->par = p; c->lvk = k; p->refs++; p->nkids++;
            static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
                VLOGQ(tex, "texture serial %llu %ux%u format %#x (%u levels) over level %u of serial %llu's storage (%ux%u, %u levels): that level of its image, not an image of its own (DM_VK_LEVEL_SHARE=0: its own)",
                     (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, cn, k, (unsigned long long)p->serial, p->w, p->h, p->levels);
            return c;
        }
    }
    return NULL;
}

// A view's hold on the image, with the fence of the submission being recorded (Banana #1150, done our way: our holds own no reference). Taken in the same critical section
// that finds or makes the image, so that a Finalize on the game's thread sees it. With the replay worker the fence is reserved before the recording, so vka_fence_last
// covers it already; an inline replay reserves it at the commit, after this. Caller holds g_tmu
static void hold_view_locked(vka_img *im) {
    uint64_t f = vka_rp_fence();
    im->holds++;
    if (im->last_fence < f) im->last_fence = f;
}
static vka_img *tex_get(const tex_t *t, VkCommandBuffer cb, int hold) {
    if (!t || !t->serial || !vka_ok()) return NULL;
    pthread_mutex_lock(&g_tmu);
    smap_ent *e = map_get(t->serial);
    if (e) {
        vka_img *im = e->im;
        if (im) { im->last_frame = vka_frame(); uint64_t lf = vka_fence_last(); if (im->last_fence < lf) im->last_fence = lf; }   // (never lowered: a view's hold or a catch-up copy may have stamped a later one)
        uint64_t vep = im && !im->is_video && im->mem ? dm_codec_video_epoch() : 0;
        if (vep && im->vep != vep) {   // (checked again only after a video pool came or went: "Live images" above)
            uint32_t vs = 0; im->vep = vep;
            if (dm_codec_is_video_mem(im->mem, im->L.size, &vs)) {
                im->is_video = 1;
                im->d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
                if (!im->d.stride) im->d.stride = vs ? vs : 7680;
                im->track = 1;
                im->gpu_owned = 0;
                video_registrations(t->serial, im->d.stride);
                VLOGQ(tex, "texture serial %llu: late video pool detection, marked linear (stride %u)", (unsigned long long)im->serial, im->d.stride);
            }
        }
        if (im && hold) hold_view_locked(im);
        pthread_mutex_unlock(&g_tmu);
        return im;
    }
    tex_t t_mod = *t;
    uint32_t vs = 0;
    if (dm_codec_is_video_mem(t->mem, t->L.size, &vs)) {
        t_mod.d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
        if (!t_mod.d.stride) t_mod.d.stride = vs ? vs : 7680;
        t = &t_mod;
    }
    vka_fmt f; vka_img *im = NULL; int throttle = 0, reload = 0;
    if (vka_fmt_of(t->d.format, &f)) {
        // An image whose pool was finalized (img_pool_dead) holds that pool's content. One the GPU drew is taken over by a new texture of the same storage and shape (the GPU
        // draws it again, and a large depth buffer is not made twice), but not one whose content came from the storage: the new pool's storage is the new texture's content,
        // and its pages were never protected for that image, so its tracking would not see the CPU's writes there and it kept the old pool's texels (tiles of the scene
        // before; docs/reference/nvn-objects.md "An image of a finalized pool taken over with its old content")
        int lk, block_candidate = 0;
    find_live:
        for (vka_img *o = t->mem ? live_first(t->mem, &lk) : NULL; o && !im; o = live_next(o, t->mem, &lk)) {
            if (o->mem == t->mem && o->f.bpb == f.bpb && compressed(&o->f) != compressed(&f)) { block_candidate = 1; continue; }
            if ((o->base && sparse_gpu(t, &f)) || (img_pool_dead(o) && !o->gpu_owned)) continue;
            // (its list lacks the texture's format: made again with it, so that both stay one image; not a parked one)
            if (!same_shape(o, t, &f, 0) && !(o->refs && same_place(o, t) && same_texels(o, &f) && img_relist(o, f.vk, cb, 0) && img_relist(o, f.view, cb, 0)) && !same_shape(o, t, &f, 1)) continue;
            if (!o->refs && (t->has_layout || vksm_get(&g_cpuw, t->serial) || park_cpu_wrote(o, t))) {
                // A rejected published map can still be in the short parking window. Left live, it
                // suppresses the replacement's upload in gpu_image_over and prevents its writeback.
                if (o->wb_fence && o->mip_pgen) {
                    reup_dropped(o);
                    if (!park_drop_locked(o)) continue;
                    g_park_reused++;
                    goto find_live;   // live_del invalidated the iterator
                }
                continue;
            }
            im = o; im->refs++;
            if (im->refs == 1 && park_del(im)) g_park_revived++;   // (a parked image taken again: DM_VK_IMG_PARK)
            // DM_VK_GPU_TAKEOVER_RELOAD (live): 1 = a new texture taking over a GPU-drawn image of a finalized pool gets its content from its own storage, as on the console
            // (the new pool's memory holds what the CPU put there, not the old pool's GPU content); 2 = the same for a live pool too (diagnostic)
            { int rl = VKA_ENV("DM_VK_GPU_TAKEOVER_RELOAD", 0); if (rl && o->gpu_owned && o->serial != t->serial && (rl >= 2 || img_pool_dead(o))) reload = 1; }
            if (o->gpu_owned && o->serial != t->serial) {   // (diagnostic: a new texture object reads the GPU-drawn content of an image it did not draw, whatever the CPU wrote to the storage since)
                static int nl; if (nl < VKA_ENV("DM_VK_TAKEOVER_LOG", 64)) { nl++; VLOGQ(tex, "takeover: frame %llu texture serial %llu format %#x %ux%ux%u flags %#x storage %p takes over the GPU-drawn image of serial %llu (pool %s)",
                    (unsigned long long)vka_frame(), (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, t->d.depth, t->d.flags, (void *)t->mem, (unsigned long long)o->serial, img_pool_dead(o) ? "finalized" : "live"); } }
            int revived = im->pdead;
            if (revived) {
                im->pdead = 0; im->track = (im->mode == ST_TRACK);
                im->serial = t->serial;
            }
            if (t->pool && (im->pool != t->pool || revived)) { uint64_t fin = nvn_pool_fin(), g = nvn_pool_live(t->pool, NULL, NULL); if (g) { im->pool = t->pool; im->pfin = fin; im->pgen = g; } }
            if (reload) {
                im->gpu_owned = 0; upload_fill(im, t, cb);
                static int nr; if (nr < 64) { nr++; VLOG("takeover reload: frame %llu texture serial %llu format %#x %ux%u storage %p: content uploaded from its storage", (unsigned long long)vka_frame(), (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, (void *)t->mem); }
            } }
        if (!im) im = level_child(t, &f);   // (a texture over mip levels of a live image: that image)
        if (im && !im->par) big_share(im, t);   // (another texture object of the same storage and shape: DM_VK_BIGIMG_MB diagnostic)
        uint32_t vmin = 0, base = sparse_sampled(t, &f) ? sparse_base(t->pool, t->mem, &t->d, &t->L, &vmin) : 0;
        int mode = 0;
        int soft = 0;
        uint64_t t_new = 0, t_pruned = 0, t_scanned = 0, t_made = 0, maj0 = 0, min0 = 0;
        if (!im) {
            t_new = now_ns(); maj0 = thr_majflt(); min0 = thr_minflt();
            g_room = vklr_room(VKA_ENV("DM_VK_RAM_SAVER", 0), t->L.size);
            vka_tex_prune_locked(0, prune_ordered());
            t_pruned = now_ns();
            if (g_npark_keep) park_reused_locked(t->mem, t->L.size);   // (kept parked images over this storage: DM_VK_IMG_PARK_DRAWN_ONCE)
            if (g_group && g_first_sampled) {
                g_touch.slot = -1;
                g_touch.first = g_touch.ns = g_touch.maj = g_touch.min = 0;
                atomic_store_explicit(&g_touch.active, 1, memory_order_relaxed);
                touch_faults(1);
            }
            mode = first_mode(t, &f, cpuw_take(t->serial, 0));
            if (touch_active()) touch_faults(0);
            t_scanned = now_ns();
            soft = !base && soft_want(t, &f, mode);
            if (mode == ST_TRACK || mode == ST_FILL) src_willneed(t, nvn_tex_level_offset(&t->d, soft ? soft_levels(d_levels_of(t)) : base));   // (GPU content, ST_ZERO, reads none of
            // it; the image's creation below runs while it is read)
            g_zwant = mode == ST_ZERO && !(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE);   // (size: vkz_candidate)
            g_imkind = mode == ST_ZERO;
            im = img_create(t, &f, soft ? soft_levels(d_levels_of(t)) : base);
            g_zwant = 0; g_imkind = 0;
            if (im && soft) soft_note(im, t);   // (a soft texture: from level 1, "Soft textures" above)
            if (im && g_img_saver.cap && vktl_gone_take(g_saver_gone, vktl_gone_key(t->mem, t->d.width, t->d.height, t->d.format), vka_frame(), VKTL_SHIELD_WINDOW)) {
                im->saver_recurs = 1; g_img_saver.remade++; g_img_saver.remade_bytes += im->bytes;   // (back soon after the saver took it)
            }
            if (im) {
                uint64_t key = vktl_gone_key(t->mem, t->d.width, t->d.height, t->d.format), frame = vka_frame();
                im->gpu_again = gpu_take(key, frame, mode == ST_ZERO);
                if (mode == ST_ZERO && vktl_gone_take(g_sup_gone, key, frame, 3600)) {
                    im->sup_again = 1;
                    if (vka_sup_diag()) sup_take(im);
                }
            }
            if (im && g_nnp) null_pend_note(t->mem);   // (slots of this storage written with the null view: vka_tex_null_flush)
            t_made = now_ns();
        }
        if (im && !im->inited) {
            im->vmin = vmin;
            live_add(im);
            big_note(im, t);
            // Its first content through the upload batch when cb is the replay's (vka_dev.c "Upload batches"): staging that retires on the batch's own completion
            uint64_t tb0 = now_ns();
            int ordered = mip_moves && im->d.flags == NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT && !vka_rp_is_open() && mip_find(im);
            VkCommandBuffer ucb = !ordered && !ds_here(im, cb) && cb && cb == vka_rp_cb() && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE;
            uint64_t tb = now_ns() - tb0;
            if (touch_active()) touch_faults(1);
            if (vka_atlas_on() && (mode == ST_TRACK || mode == ST_FILL)) atlas_arrival(im);
            img_first_use(im, t, ucb ? ucb : cb, mode);
            if (touch_active()) touch_faults(0);
            if (ucb) { tb0 = now_ns(); vka_up_point(vka_up_cur(ucb)); vka_up_end(); tb += now_ns() - tb0; }   // (an upload of many pieces, upload_mt or the helpers', checks the batch budget only here)
            atomic_fetch_add_explicit(&g_first_batch_ns, tb, memory_order_relaxed);
            if (block_candidate) block_discover(im, cb);
            throttle = ucb != VK_NULL_HANDLE;
            if (t_new && rc_on()) rc_made(im, now_ns() - t_made);
        }
        if (touch_active()) ra_finish();
        if (t_new) { atomic_fetch_add_explicit(&g_new_ns, now_ns() - t_new, memory_order_relaxed); atomic_fetch_add_explicit(&g_new_n, 1, memory_order_relaxed);
                     atomic_fetch_add_explicit(&g_new_prune_ns, t_pruned - t_new, memory_order_relaxed); atomic_fetch_add_explicit(&g_new_scan_ns, t_scanned - t_pruned, memory_order_relaxed);
                     atomic_fetch_add_explicit(&g_new_img_ns, t_made - t_scanned, memory_order_relaxed); atomic_fetch_add_explicit(&g_new_maj, thr_majflt() - maj0, memory_order_relaxed); atomic_fetch_add_explicit(&g_new_min, thr_minflt() - min0, memory_order_relaxed); }
    }
    if (im) { im->last_frame = vka_frame(); uint64_t lf = vka_fence_last(); if (im->last_fence < lf) im->last_fence = lf; }   // (never below a catch-up copy's fence, block_copy)
    if (!vksm_put(&g_smap, t->serial, im) && im) { unref_locked(im); im = NULL; }
    if (im && hold) hold_view_locked(im);
    pthread_mutex_unlock(&g_tmu);
    if (throttle) vka_up_throttle();
    return im;
}
vka_img *vka_tex_get(const tex_t *t, VkCommandBuffer cb) { return tex_get(t, cb, 0); }
vka_img *vka_tex_acquire(uint64_t serial) {
    pthread_mutex_lock(&g_tmu); smap_ent *e = map_get(serial); vka_img *im = e ? e->im : NULL; if (im) { im->refs++; im->holds++; im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); } pthread_mutex_unlock(&g_tmu); return im;
}
// References to the live images (at most max), for the replayer's dumps; each dropped with vka_tex_drop. Returns how many were taken
int vka_tex_live_refs(vka_img **out, int max) {
    pthread_mutex_lock(&g_tmu); int n = 0;
    for (int i = 0; i < g_nlive && n < max; i++) { vka_img *im = g_live[i]; im->refs++; im->holds++; out[n++] = im; }
    pthread_mutex_unlock(&g_tmu); return n;
}
// (an image made by its holder, frame generation's outputs, starts with a reference and no hold: its last drop finds holds at 0)
void vka_tex_drop(vka_img *im) {
    if (!im) return;
    pthread_mutex_lock(&g_tmu);
    im_unhold_locked(im);
    unref_locked(im);
    pthread_mutex_unlock(&g_tmu);
}
void vka_block_unref(vka_img *im) {
    pthread_mutex_lock(&g_tmu);
    im_unhold_locked(im);
    if (im->refs > 1) im->refs--; else unref_locked(im);   // (other references: no mapping or image goes, the view memo holds)
    pthread_mutex_unlock(&g_tmu);
}
vka_img *vka_tex_ref(vka_img *im) { if (im) { pthread_mutex_lock(&g_tmu); im->refs++; im->holds++; im->last_fence = vka_fence_last(); pthread_mutex_unlock(&g_tmu); } return im; }
void vka_tex_drop_pool(const void *pool) {
    if (!pool) return;
    pthread_mutex_lock(&g_tmu);
    int ndrop = 0;
    uint64_t bytes_dropped = 0;
    for (int i = 0; i < g_nlive; ) {
        vka_img *im = g_live[i];
        if (im->pool == pool) {
            bytes_dropped += im->m.size;
            ndrop++;
            if (park_drop_locked(im)) continue;   // (a parked image of the pool goes now: unref_locked took it off the live list)
            im->pdead = 1;
            im->track = 0;
            live_del(im);   // held images no longer serve new storage lookups
        } else {
            i++;
        }
    }
    // Mip children have serial mappings but no separate entry in g_live.
    if (V.scoped_map || V.descriptor_join) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    size_t serials = vksm_release_pool(&g_smap, pool, unref_locked);
    if (ndrop || serials) {
        for (int id = 1; id < g_ntreg; id++) {
            if (g_treg[id].t.pool == pool)
                dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
        }
    }
    pthread_mutex_unlock(&g_tmu);
    if (ndrop) {
        VLOGQ(tex, "finalized pool %p: removed %d images (%.1f MiB) from the cache", pool, ndrop, bytes_dropped / 1048576.0);
    }
}

static _Thread_local int t_view_strict;   // set by id_view's class reinterpretation: a format outside the image's list gives NULL (after it is learned) instead of the image's own format, whose class the shader does not read
static VkImageView image_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz, VkFormat *actual) {
    VkComponentMapping id = {0}; if (!swz) swz = &id;
    pthread_mutex_lock(&g_tmu);
    int listed = img_lists(im, fmt) || fmt == raw_unorm_twin(im->f.vk);
    if (!listed) {   // a format outside the image's format list (img_create): its own format instead; the pair is learned for the images made from now on (Learned view formats)
        int learned = 0;   // (only uncompressed colour formats of one texel size: vl_learn checks the pair)
        if (im->f.kind <= 2 && !compressed(&im->f)) { pthread_mutex_lock(&g_vlmu); learned = vl_learn(im->f.vk, fmt, im->rsc ? (uint32_t)im->d.width : im->w, im->rsc ? (uint32_t)im->d.height : im->h); /* PEANUTS (350): DM_RES_SCALE */ pthread_mutex_unlock(&g_vlmu); }
        if (learned)
            VLOGQ(tex, "image VkFormat %d (NVN %#x, %ux%u) asked for a view as VkFormat %d, which its format list does not have: viewed in its own format; learned (images of this format and size made from now on, and in the next runs, take it)", im->f.vk, im->d.format, im->w, im->h, fmt);
        else { static struct { VkFormat a, b; } seen[32]; static int ns; int k = 0;
            while (k < ns && !(seen[k].a == im->f.vk && seen[k].b == fmt)) k++;
            if (k == ns && ns < 32) { seen[ns].a = im->f.vk; seen[ns++].b = fmt;
                VRED("image VkFormat %d (NVN %#x, %ux%u) asked for a view as VkFormat %d, which its format list does not have: viewed in its own format%s", im->f.vk, im->d.format, im->w, im->h, fmt,
                     VKA_ENV("DM_VK_VIEW_LEARN", 1) ? " (an image made before the pair was learned, or the table is full)" : " (DM_VK_VIEW_LEARN=0)"); } }
        if (t_view_strict) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
        fmt = im->f.vk;
    }
    if (actual) *actual = fmt;
    // Moved to the front when found: an image shared by many textures (one storage, many views) has a long list, and the draws ask for the same few views again and again
    for (view_ent **pv = &VIEWS(im), *v; (v = *pv); pv = &v->next)
        if (v->f == fmt && v->t == type && v->asp == asp && v->l0 == level && v->nl == nlevels && v->a0 == layer && v->na == nlayers && !memcmp(&v->swz, swz, sizeof *swz)) {
            if (pv != &VIEWS(im)) { *pv = v->next; v->next = VIEWS(im); VIEWS(im) = v; }
            pthread_mutex_unlock(&g_tmu); return v->v; }
    VkImageView view = VK_NULL_HANDLE;
    VkResult r = image_create_view(im, fmt, type, asp, level, nlevels, layer, nlayers, swz, &view);
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("image view of serial %llu format %d type %d levels %u+%u layers %u+%u: %d", (unsigned long long)im->serial, fmt, type, level, nlevels, layer, nlayers, r); }
    else { view_ent *v = malloc(sizeof *v); *v = (view_ent){VIEWS(im), view, fmt, type, asp, level, nlevels, layer, nlayers, *swz}; VIEWS(im) = v; }
    pthread_mutex_unlock(&g_tmu);
    return view;
}
VkImageView vka_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz) {
    return image_view(im, fmt, type, asp, level, nlevels, layer, nlayers, swz, NULL);
}

// Guest storage → image: every level and layer deswizzled (block-linear) or copied by rows (LINEAR, pitch d.stride) into scratch memory, then one copy per piece
static void upload_(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes);
// Large block-linear uploads deswizzled on several threads (DM_VK_UPLOAD_MT, live: helper threads, default 3, 0 = on the calling thread only): a texture's pieces (each level
// and layer) are cut into runs of block rows (nvn_deswizzle_rows, at least ~64 KB each) that the helpers and the calling thread take in turn; the copies are recorded after
// all of them, in the same order as before. Only uploads of at least DM_VK_UPLOAD_MT_MIN bytes (default 256 KB): the first uploads of a level's textures came in loading
// frames, 1-93 textures a frame, all deswizzled on the replay thread one after another
typedef struct { const nvn_texdesc *d; const uint8_t *src; uint8_t *dst; size_t pitch; uint32_t lv, ly, y0, y1; _Atomic int *bad; } up_part;   // bad: its piece's flag
// Publish, claim and retire under mu so a late helper always takes its part and completion count from the same batch.
static struct { pthread_mutex_t mu; pthread_cond_t cv, done_cv; up_part *p; uint32_t n, next; _Atomic uint32_t done; _Atomic int fail; uint64_t gen; int nth; } UP = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
static pthread_mutex_t g_up_one = PTHREAD_MUTEX_INITIALIZER;   // one parallel upload at a time (another thread's upload runs on its own thread)
static _Atomic uint64_t g_upmt_wait_ns;   // the caller's wait for the helpers' last parts (up_parallel)
static void up_run(int helper) {   // take parts until none is left
    struct rusage a;
    int timed = 0;
    for (;;) {
        pthread_mutex_lock(&UP.mu);
        uint32_t n = UP.n;
        if (UP.next >= n) { pthread_mutex_unlock(&UP.mu); break; }
        up_part *q = &UP.p[UP.next++];
        pthread_mutex_unlock(&UP.mu);
        // A claimed part keeps the caller in up_parallel and g_touch fixed until done. Count a helper
        // only if it takes work, once per run of parts. Replay already counts its own faults.
        if (helper && !timed && touch_active()) timed = !getrusage(RUSAGE_THREAD, &a);
        if (nvn_deswizzle_rows(q->d, q->lv, q->ly, q->src, q->dst, q->pitch, q->y0, q->y1)) { atomic_store(&UP.fail, 1); atomic_store(q->bad, 1); }
        if (atomic_fetch_add(&UP.done, 1) + 1 == n) { pthread_mutex_lock(&UP.mu); pthread_cond_broadcast(&UP.done_cv); pthread_mutex_unlock(&UP.mu); }
    }
    struct rusage b;
    if (timed && !getrusage(RUSAGE_THREAD, &b)) {
        atomic_fetch_add_explicit(&g_ra_helper_maj, b.ru_majflt - a.ru_majflt, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ra_helper_min, b.ru_minflt - a.ru_minflt, memory_order_relaxed);
    }
}
static void *up_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-upload"); vka_fp_host("vk-upload");
    uint64_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&UP.mu); while (UP.gen == seen) pthread_cond_wait(&UP.cv, &UP.mu); seen = UP.gen; pthread_mutex_unlock(&UP.mu);
        up_run(1);
    }
    return NULL;
}
// 1 = done in parallel (fail: a piece could not be deswizzled); 0 = not here (the caller does it piece by piece)
static int up_parallel(up_part *p, uint32_t n, int *fail) {
    int want = VKA_ENV("DM_VK_UPLOAD_MT", 3); if (want <= 0 || n < 2) return 0;
    if (want > 6) want = 6;
    if (pthread_mutex_trylock(&g_up_one)) return 0;
    while (UP.nth < want) { pthread_t th; if (pthread_create(&th, NULL, up_main, NULL)) break; pthread_detach(th); UP.nth++; }
    if (!UP.nth) { pthread_mutex_unlock(&g_up_one); return 0; }
    pthread_mutex_lock(&UP.mu);
    atomic_store(&UP.fail, 0); atomic_store(&UP.done, 0); UP.p = p; UP.next = 0; UP.n = n; UP.gen++;
    pthread_cond_broadcast(&UP.cv);
    pthread_mutex_unlock(&UP.mu);
    up_run(0);   // this thread takes parts too
    uint64_t w0 = now_ns();
    pthread_mutex_lock(&UP.mu); while (atomic_load(&UP.done) < n) pthread_cond_wait(&UP.done_cv, &UP.mu); UP.n = 0; pthread_mutex_unlock(&UP.mu);
    atomic_fetch_add_explicit(&g_upmt_wait_ns, now_ns() - w0, memory_order_relaxed);   // (the long-frame line: the caller waiting for the helpers' last parts)
    *fail = atomic_load(&UP.fail);
    pthread_mutex_unlock(&g_up_one);
    return 1;
}
// A changed texture's block rows y0..y1 (upload_bands_tracked), shared with the helpers from DM_VK_UPLOAD_MT_MIN bytes on: the recording thread read them alone, about 0.35 ms
// per MB (Asterwake 4da8a9ef measured up to 72 MB in one frame of Ocarina of Time's Castle Town). Returns when all are done. 0 = done, else no CPU deswizzle
static int rows_mt(const nvn_texdesc *d, uint32_t lv, uint32_t ly, const uint8_t *src, uint8_t *dst, size_t pitch, uint32_t y0, uint32_t y1) {
    enum { PARTS = 64 }; up_part p[PARTS]; uint32_t n = 0, rows = y1 - y0; size_t sz = (size_t)rows * pitch; int fail = 0, minb = VKA_ENV("DM_VK_UPLOAD_MT_MIN", 256 << 10);
    if (rows && sz >= (size_t)(minb > 0 ? minb : 1)) {
        _Atomic int bad = 0; size_t want = sz / PARTS > 65536 ? sz / PARTS : 65536; uint32_t per = (uint32_t)((want + pitch - 1) / pitch);
        if (per < (rows + PARTS - 1) / PARTS) per = (rows + PARTS - 1) / PARTS;
        for (uint32_t y = y0; y < y1; y += per) p[n++] = (up_part){d, src, dst, pitch, lv, ly, y, y + per < y1 ? y + per : y1, &bad};
        if (up_parallel(p, n, &fail)) return fail;
    }
    return nvn_deswizzle_rows(d, lv, ly, src, dst, pitch, y0, y1);
}
// The block-linear pieces of a texture of at least DM_VK_UPLOAD_MT_MIN bytes, deswizzled in parallel into their scratch spans and copied; 0 = not taken (the serial path does it)
static int upload_mt(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (vka_nan_on() || im->is_video || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || f->kind >= 3) return 0;
    uint64_t total = 0; uint32_t npieces = im->levels * im->layers;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        total += (uint64_t)((w + f->bw - 1) / f->bw) * f->bpb * ((h + f->bh - 1) / f->bh) * z * im->layers;
    }
    int minb = VKA_ENV("DM_VK_UPLOAD_MT_MIN", 256 << 10);
    if (total < (uint64_t)(minb > 0 ? minb : 1) || npieces > 4096 || VKA_ENV("DM_VK_UPLOAD_MT", 3) <= 0) return 0;
    typedef struct { vka_span s; uint32_t lv, ly, w, h, z, bx, by; size_t pitch; _Atomic int bad; } piece_t;
    piece_t *pc = malloc(npieces * sizeof *pc); up_part *parts = NULL; uint32_t np = 0, cap = 0;
    if (!pc) return 0;
    uint32_t k = 0;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh; size_t pitch = (size_t)bx * f->bpb, piece = pitch * by * z;
        int rows = nvn_deswizzle_block_rows(d, lv + im->base);   // (the texture's level: image level lv is texture level lv + base, a soft texture's)
        if (rows < 0 || (uint32_t)rows != by) { free(pc); free(parts); return 0; }   // (a shape the serial path reports)
        for (uint32_t ly = 0; ly < im->layers; ly++, k++) {
            piece_t *q = &pc[k]; *q = (piece_t){{0}, lv, ly, w, h, z, bx, by, pitch, 0};
            if (!vka_scratch(piece, 16, &q->s)) goto cut;   // (no scratch: as the serial path, the pieces before it are uploaded)
            // Runs of block rows of at least ~64 KB (all slices of a 3D level in each)
            uint32_t per = (uint32_t)((65536 + pitch * z - 1) / (pitch * z)); if (!per) per = 1;
            for (uint32_t y = 0; y < by; y += per) {
                if (np == cap) { cap = cap ? cap * 2 : 64; up_part *n2 = realloc(parts, cap * sizeof *parts); if (!n2) { free(pc); free(parts); return 0; } parts = n2; }
                parts[np++] = (up_part){d, t->mem, q->s.ptr, pitch, lv + im->base, ly, y, y + per < by ? y + per : by, &q->bad};
            }
        }
    }
cut:;
    int fail = 0;
    if (np) first_read();   // staging ready: dispatch the reads to the helpers and the caller
    if (!up_parallel(parts, np, &fail)) { for (uint32_t i = 0; i < np; i++) if (nvn_deswizzle_rows(parts[i].d, parts[i].lv, parts[i].ly, parts[i].src, parts[i].dst, parts[i].pitch, parts[i].y0, parts[i].y1)) { fail = 1; *parts[i].bad = 1; } }
    free(parts);
    // A piece that could not be deswizzled ends the upload there, as on the serial path: the pieces before it are copied, it and those after it are not
    if (fail) VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target);
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < k; i++) {
        piece_t *q = &pc[i];
        if (atomic_load(&q->bad)) break;
        VkBufferImageCopy c = {q->s.off, q->bx * f->bw, q->by * f->bh, {im->aspect, q->lv, q->ly, 1}, {0, 0, 0}, {q->w, q->h, q->z}};
        vk.vkCmdCopyBufferToImage(cb, q->s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        if (vka_grid_enabled && !q->lv && !q->ly) grid_upload(im, q->s.ptr, q->pitch * q->by * q->z);
        bytes += q->pitch * q->by * q->z;
    }
    free(pc);
    if (bytes != total) im->mip_pgen = 0;   // Never write uninitialized levels back to the pool.
    *nbytes = bytes;
    return 1;
}
void vka_tex_first_stats(uint64_t out[9]) {   // vka_perf.c's long-frame line: first contents' write protection, edge hashes, upload batch; new images' minor faults; upload_mt's wait; late edges (count, wall ns, CPU us, major faults)
    out[0] = atomic_load_explicit(&g_first_prot_ns, memory_order_relaxed); out[1] = atomic_load_explicit(&g_first_edge_ns, memory_order_relaxed);
    out[2] = atomic_load_explicit(&g_first_batch_ns, memory_order_relaxed); out[3] = atomic_load_explicit(&g_new_min, memory_order_relaxed);
    out[4] = atomic_load_explicit(&g_upmt_wait_ns, memory_order_relaxed);
    out[5] = atomic_load_explicit(&g_late_edge_n, memory_order_relaxed); out[6] = atomic_load_explicit(&g_late_edge_ns, memory_order_relaxed);
    out[7] = atomic_load_explicit(&g_late_edge_us, memory_order_relaxed); out[8] = atomic_load_explicit(&g_late_edge_maj, memory_order_relaxed);
}
static int img_own(vka_img *im, VkCommandBuffer cb);
static int rs_set_locked(vka_img *im, VkCommandBuffer cb, int up, int why, int self);   // PEANUTS (350): vka_resscale.inc
static void upload(vka_img *im, const tex_t *t, VkCommandBuffer cb) {   // (callers hold g_tmu)
    if (im->half) return;   // (a half-size shadow map: the GPU's content only)
    block_changed(im);
    // PEANUTS (350): the storage's texels are the texture's size: a scaled image is made 1x first (vka_resscale.inc); when that cannot be done now, the upload is left out
    if (im->rsc && rs_set_locked(im, cb, 0, RS_WHY_UPLOAD, 0) <= 0) { vka_rs_st.skip++; VRED_ONCE("res scale: an upload into scaled texture serial %llu was left out (it could not be made 1x then)", (unsigned long long)im->serial); return; }
    if (im->m.z) img_own(im, cb);   // a CPU write into a zero-shared image's storage (vka_tex_prepare): memory of its own before the upload
    uint64_t t0 = now_ns(), nb = 0; upload_(im, t, cb, &nb);
    if (vka_atlas_on() && nb) atlas_event(im->serial, AO_UPLOAD);
    if (touch_active()) g_touch.ns += now_ns() - t0;
    if (vka_picture_trace(im->w)) VLOG("[codec-trace] upload frame=%llu tex=%llu mem=%p src=%p %ux%u fmt=%#x pitch=%u video=%d gen=%llu bytes=%llu ns=%llu..%llu",
        (unsigned long long)vka_frame(), (unsigned long long)t->serial, (const void *)im->mem, (const void *)t->mem, im->w, im->h, t->d.format, im->d.stride,
        im->is_video, (unsigned long long)im->vgen, (unsigned long long)nb, (unsigned long long)t0, (unsigned long long)now_ns());
    atomic_fetch_add_explicit(&g_up_ns, now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_up_bytes, nb, memory_order_relaxed);
}
static void upload_(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes) {
    if (!im->vpool && upload_mt(im, t, cb, nbytes)) return;   // (a sparse pool's storage is read through its page table below, never at its address)
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    int linear = im->is_video || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)), is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (f->kind >= 3) { VRED_ONCE("depth / stencil textures are not uploaded from guest memory yet (format %#x)", d->format); return; }
    if (linear && (im->levels > 1 || im->layers > 1 || is3d)) { VRED_ONCE("linear texture with levels or layers (format %#x %ux%u): only level 0 uploaded", d->format, d->width, d->height); }
    uint64_t bytes = 0;
    // A sparse pool's texture: gathered from its page table by bands, unmapped ones as zero texels (until 2026-11-03 a copy of its whole range was made first)
    if (im->vpool) { if (!im->vbind) upload_sparse_parts(im, cb, 0, 0, 1, 0); return; }   // (a GPU-written one's content is the GPU's: sparse_bind)
    uint8_t *part = NULL; const uint8_t *src = t->mem;
    for (uint32_t lv = 0; lv < (linear ? 1 : im->levels); lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh;
        size_t pitch = (size_t)bx * f->bpb, piece = pitch * by * z;
        for (uint32_t ly = 0; ly < (linear ? 1 : im->layers); ly++) {
            vka_span s; if (!vka_scratch(piece, 16, &s)) { im->mip_pgen = 0; free(part); return; }
            if (!lv && !ly) first_read();
            if (linear) { size_t st = im->d.stride ? im->d.stride : d->stride ? d->stride : pitch; for (uint32_t y = 0; y < by; y++) memcpy(s.ptr + y * pitch, src + y * st, pitch); }
            else if (nvn_deswizzle(d, lv + im->base, ly, src, s.ptr, pitch)) { VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target); im->mip_pgen = 0; free(part); return; }   // (image level lv is texture level lv + base: a soft texture's; a sparse pool's go above)
            if (d->format >= 0x79 && d->format <= 0x94 && vka_nan_on()) {   // DM_VK_NANSCAN: all-zero blocks of ASTC textures (an all-zero ASTC block is an error block)
                uint64_t zb = 0, nb = piece / 16; for (uint64_t k = 0; k < nb; k++) if (!mem_any(s.ptr + 16 * k, 16)) zb++;
                const char *dm = getenv("DM_VK_NANSCAN_DUMP"); static _Atomic int nd;   // <format>x<w>: level 0 of such textures written to DM_TEMP (diagnostic, at most 64)
                if (dm && lv == 0 && ly == 0 && (int)strtol(dm, NULL, 16) == d->format && (uint32_t)atoi(strchr(dm, 'x') ? strchr(dm, 'x') + 1 : "0") == im->w && atomic_fetch_add(&nd, 1) < 64) {
                    char fn[512]; snprintf(fn, sizeof fn, "%s/nan-%llu-%#x-%ux%u.blk", getenv("DM_TEMP") ? getenv("DM_TEMP") : "/data/local/tmp", (unsigned long long)t->serial, d->format, w, h);
                    FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(s.ptr, 1, piece, fo); fclose(fo); VLOG("NaN scan: level 0 of serial %llu written to %s", (unsigned long long)t->serial, fn); }
                }
                static _Atomic int nz; if (zb && atomic_fetch_add(&nz, 1) < 64) VLOG("NaN scan: upload of serial %llu format %#x level %u layer %u: %llu of %llu blocks all zero (storage %p)", (unsigned long long)t->serial, d->format, lv, ly, (unsigned long long)zb, (unsigned long long)nb, (const void *)t->mem);
            }
            VkBufferImageCopy c = {s.off, bx * f->bw, by * f->bh, {im->aspect, lv, ly, 1}, {0, 0, 0}, {w, h, z}};
            vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            if (vka_grid_enabled && !lv && !ly) grid_upload(im, s.ptr, piece);
            bytes += piece;
            if (!(cb = vka_up_point(cb))) { im->mip_pgen = 0; free(part); *nbytes = bytes; return; }
        }
    }
    free(part);
    *nbytes = bytes;
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOGQ(tex, "texture serial %llu %ux%u format %#x: %llu bytes uploaded from guest memory", (unsigned long long)t->serial, im->w, im->h, d->format, (unsigned long long)bytes);
}

// The object each serial was initialized in (vka_texown.h): a Finalize of a copy of a texture object whose original lives on ends nothing
static nvn_hmap g_tex_own;   // serial -> the texture object nvnTextureInitialize ran on (g_tmu)
static int tex_obj_holds(uintptr_t obj, uint64_t serial) {   // read through the guest's mappings: the game may have freed and unmapped the object
    tex_t seen; dm_guest_read_mapped(&seen, obj, sizeof seen);
    return seen.magic == MAGIC('T', 'E', 'X', 0) && seen.serial == serial;
}
void mtl_tex_init(const tex_t *t) { if (!t || !t->serial) return; pthread_mutex_lock(&g_tmu); vto_own(&g_tex_own, t->serial, t); pthread_mutex_unlock(&g_tmu); }
int mtl_tex_release(tex_t *t) {
    pthread_mutex_lock(&g_tmu);
    if (!vto_release(&g_tex_own, t->serial, t, tex_obj_holds)) {
        static _Atomic uint64_t n; uint64_t k = atomic_fetch_add(&n, 1) + 1;
        if (k <= 4 || !(k & (k - 1))) VLOGQ(tex, "texture serial %llu: Finalize of a copy of its texture object, the original still holds it: its image stays (%llu so far)", (unsigned long long)t->serial, (unsigned long long)k);
        pthread_mutex_unlock(&g_tmu); return 0;
    }
    smap_ent *e = map_get(t->serial); vka_img *im = e ? e->im : NULL;
    if (e) map_del(t->serial);
    cpuw_take(t->serial, 0);
    if (im) { g_park_ok = 1; unref_locked(im); g_park_ok = 0; }   // (DM_VK_IMG_PARK: the image may wait for a texture object of the same storage and shape)
    pthread_mutex_unlock(&g_tmu);
    return 1;
}
// Textures the GPU wrote in this submission whose content is copied back into their storage. Metal makes a linear texture on the pool buffer, so what the GPU renders there
// is in guest memory for the CPU to read (agl reads small linear render targets back on the CPU, such as a 1x1 R16F one in Donkey Kong Bananza's level); here the image is
// copied back into the storage. On the Switch every texture is memory the CPU can map, block-linear ones too: Xenoblade Chronicles X: Definitive Edition's engine measures
// the scene's brightness into 1x1 block-linear render targets (written by compute stores, flags IMAGE | COMPRESSIBLE) and reads them on the CPU to set the exposure, which
// read zeros (a dark scene: the highest exposure, the picture blown out to white). A block-linear texture whose one level fits one GOB (64 bytes by 8 rows) is copied back after any GPU write as a linear one is, which costs as little
// (img_wb_gob). DM_VK_TILED_WB=0 (live) leaves those out too: read when a write queues the copy-back, whose kind (im->wb_gob) the copy then keeps, so a switch
// while one is queued never sends a block-linear texture through the linear copy
static vka_img **g_wb; static int g_nwb, g_wbcap, g_wb_mips;
// A block-linear colour texture whose only level fits one GOB: its layout (nvn_deswizzle_geom: row bytes, block rows, the level's start, the tile height and depth), else 0.
// 2D, one layer, single-sample, plain texels whose size divides 16 bytes (each 16-byte piece of a GOB is contiguous in memory, in either GOB order: nvn_bl_offset).
// Not in a pool the CPU cannot access (CPU_NO_ACCESS): the CPU never reads it, so nothing is copied back (Ocarina of Time's 1x1 RGBA32F targets)
static int img_wb_linear(const vka_img *im) { return (im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0; }
static int img_wb_gob(const vka_img *im, uint32_t *row_bytes, uint32_t *rows, uint64_t *base, unsigned *th, unsigned *td) {
    if (img_wb_linear(im) || im->d.target != NVN_TEXTURE_TARGET_2D || (im->d.levels ? im->d.levels : 1) != 1 || im->layers > 1) return 0;
    if (im->pool && (pool_flags(im->pool) & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
    uint32_t slices, bpb;
    if (nvn_deswizzle_geom(&im->d, 0, 0, row_bytes, rows, &slices, base, th, td, &bpb) || slices != 1 || !bpb || 16 % bpb || bpb != im->f.bpb) return 0;
    return *row_bytes <= 64 && *rows <= 8;
}
// A texture whose GPU writes are copied back into its storage (vka_tex_writeback), single-sample colour of plain texels: 1 a linear one, 2 a block-linear one of one GOB
// (unless DM_VK_TILED_WB=0), else 0
static int img_wb_kind(const vka_img *im) {
    uint32_t rb, rows; uint64_t base; unsigned th, td;
    if (!im->mem || im->samples != 1 || im->f.kind >= 3 || im->f.bw != 1) return 0;
    if (img_wb_linear(im)) return 1;
    if (im->mip_pgen && VKA_ENV("DM_VK_MIP_WRITEBACK", DM_GAME_TEX_MIP_WRITEBACK)) return 0;   // (published by the mip write-back)
    return VKA_ENV("DM_VK_TILED_WB", 2) != 0 && img_wb_gob(im, &rb, &rows, &base, &th, &td) ? 2 : 0;
}
// DM_VK_IMG_WATCH=<serial>[,<serial>…] (diagnostic, live): every frame's GPU writes to those images, with the write's site (who writes a GPU-baked image when it should not)
extern _Atomic uint32_t vka_env_gen;
static int imgwatch(uint64_t serial) {
    static uint64_t ser[16]; static int n; static uint32_t gen = ~0u;
    uint32_t g = atomic_load_explicit(&vka_env_gen, memory_order_relaxed);
    if (g != gen) { gen = g; n = 0; char v[256]; if (vka_env_str("DM_VK_IMG_WATCH", v, sizeof v)) for (char *q = v; *q && n < 16;) { char *e; unsigned long long x = strtoull(q, &e, 10); if (e == q) break; ser[n++] = x; q = *e == ',' ? e + 1 : e; } }
    for (int i = 0; i < n; i++) if (ser[i] == serial) return 1;
    return 0;
}
static void img_written_locked(vka_img *im, const char *file, int line, int kind) {
    // A zero-shared image must have memory of its own before any write (vka_tex_own at the write's site): this one did not, so every image sharing its memory sees the write
    if (im->m.z) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("zero-shared image serial %llu %ux%u format %#x written at %s:%d without memory of its own (a write path without vka_tex_own): the images that share its memory see the write",
                                                                            (unsigned long long)im->serial, im->w, im->h, im->d.format, file, line); }
    if (!im->gpu_owned && im->m.size >= big_min()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)   // large images: the first GPU write (DM_VK_BIGIMG_MB)
        VLOGQ(tex, "large image serial %llu %ux%u layers %u format %#x (%.1f MiB): first GPU write at frame %llu (%s:%d), sampled by %u draws before, %u other textures over its storage", (unsigned long long)im->serial,
             im->w, im->h, im->layers, im->d.format, im->m.size / 1048576.0, (unsigned long long)vka_frame(), file, line, im->nsamp, im->novl); }
    if (!im->gpu_owned && g_nnp && im->mem) null_pend_note(im->mem);   // (slots of its storage written with the null view now name it: vka_tex_null_flush)
    if (!im->gpu_owned && idlog_serial(im->serial)) VLOG("id log: frame %llu serial %llu first GPU write (%s:%d)", (unsigned long long)vka_frame(), (unsigned long long)im->serial, file, line);
    if (imgwatch(im->serial)) { static int nl; uint64_t f0 = vka_frame(); if (im->wr_frame != f0 && nl < VKA_ENV("DM_VK_IMG_WATCH_LINES", 400)) { nl++; VLOG("img watch: frame %llu serial %llu %ux%u format %#x written at %s:%d (GPU-drawn before %d)", (unsigned long long)f0, (unsigned long long)im->serial, im->w, im->h, im->d.format, file, line, im->gpu_owned); } }
    block_changed(im);   // a direct GPU write supersedes the cached RT contents
    im->gpu_owned = 1;   // A bind reserves the image. Only gpu_written confirms a new write.
    { uint64_t f = vka_frame(); if (im->wr_frame != f) { im->wr_run = f - im->wr_frame <= VKTL_KEEP_FRAMES ? im->wr_run + 1 : 1; im->wr_prev = im->wr_frame; im->wr_frame = f; im->gpu_first = 0; } }   // (vka_draw.c pass_redrawn)
    if (kind != VKA_SUP_BIND) gpu_written(im);
    if (kind && vka_sup_diag()) sup_mark(im, kind);
    im->last_fence = vka_fence_last();
    if (!im->mip_pgen) im->wb_fence = wbf_fence_after_write(im->wb_fence);   // the last copy-back no longer holds the image, queued again below or not (vka_wbfollow.h). A published map's fence is vka_mip_target's
    int wbk = img_wb_kind(im);
    if (wbk) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)   // which GPU writes a copied-back texture takes (the copy-back covers the whole image)
        VLOGQ(tex, "%s texture serial %llu %ux%u format %#x pool flags %#x: GPU write at frame %llu (%s:%d)%s", wbk == 1 ? "linear" : "block-linear", (unsigned long long)im->serial, im->w, im->h, im->d.format,
             im->pool ? pool_flags(im->pool) : 0, (unsigned long long)vka_frame(), file, line, im->wb_pending ? ", a copy-back already queued" : ""); }
    // The draw confirms a target bind later, when a draw is actually recorded.
    // Don't retain an image here. An extra reference would prevent parking.
    if (!g_wb_mips && im->mip_pgen && im->L.size <= VKTL_PARK_ONCE_MAX &&
        VKA_ENV("DM_VK_MIP_WRITEBACK", DM_GAME_TEX_MIP_WRITEBACK)) g_wb_mips = 1;
    if (wbk && !im->wb_pending) {
        if (g_nwb == g_wbcap) { g_wbcap = g_wbcap ? 2 * g_wbcap : 32; g_wb = realloc(g_wb, (size_t)g_wbcap * sizeof *g_wb); }
        im->wb_pending = 1; im->wb_gob = wbk == 2; im->refs++; g_wb[g_nwb++] = im;
    }
}
void vka_img_written_at(vka_img *im, const char *file, int line, int kind) {
    if (!im) return;
    if (im->par) vka_img_written_at(im->par, file, line, kind == VKA_SUP_CLEAR ? VKA_SUP_PART : kind);   // a level child's write is its parent's
    if (im->is_video) return;
    pthread_mutex_lock(&g_tmu);
    img_written_locked(im, file, line, kind);
    pthread_mutex_unlock(&g_tmu);
}
// A new texture can take over a still-live image after the CPU reused its
// published storage. LOAD and partial draws need the new bytes at every level.
// Check once before the first pass, never rebase a later CPU edit at commit.
void vka_mip_target(vka_img *im, const tex_t *t, VkCommandBuffer cb) {
    pthread_mutex_lock(&g_tmu);
    im->mip_serial = t->serial;
    if (!im->wb_fence || im->gpu_last != im->wb_fence || im->wb_fence > vka_done() ||
        !im->gpu_owned || !im->inited || im->cpu_dirty || im->mip_pgen != im->pgen || !mip_candidate(im) ||
        im->pool != t->pool || im->mem != t->mem || im->L.size != t->L.size || t->has_layout || img_pool_dead(im) ||
        !nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) goto out;
    uintptr_t a = (uintptr_t)im->mem;
    uint64_t n = im->L.size;
    if (g_gml_none || gml_may_write(a, n, 0)) goto out;
    for (int i = 0; i < g_ngw; i++) {
        const gw_t *w = &g_gw[i];
        if (w->seq > im->gw_seen && w->lo < a + n && w->hi > a) goto out;
    }
    if (!nvn_pool_try_use()) goto out;
    if (nvn_pool_live(t->pool, NULL, NULL) == im->pgen && nvn_dirty_span(im->mem, n) == im->span &&
        !dm_guest_unmapped(a, n)) {
        vka_barrier(cb);
        upload_tracked(im, t, cb, 0);
        vka_barrier(cb);
    }
    nvn_pool_use(0);
out:
    pthread_mutex_unlock(&g_tmu);
}
// g_tmu held. A new view can start uploading before the submission
// completes. Schedule a refresh for it, but not for the producer itself.
static void mip_published(vka_img *im) {
    uint64_t a = (uintptr_t)im->mem, n = im->L.size;
    vka_tbuf_wrote(a, n);
    if (V.ub_join || V.ub_shadows) atomic_fetch_add_explicit(&g_ub_write_epoch, 1, memory_order_release);
    gw_grow();
    im->gw_seen = g_gwseq++;
    g_gw[g_ngw++] = (gw_t){a, a + n, 0, im->gw_seen, 0, GW_OPAQUE, 0, NULL};
}
void vka_tex_writeback(VkCommandBuffer cb, uint64_t fence) {
    nvn_pool_use(1);
    pthread_mutex_lock(&g_tmu);
    int any = 0;
    for (int i = 0; i < g_nwb; i++) {
        vka_img *im = g_wb[i]; im->wb_pending = 0;
        if (img_pool_dead(im)) { unref_locked(im); continue; }
        uint32_t bpb = im->f.bpb, h = im->h; size_t row = im->d.stride ? im->d.stride : (size_t)im->w * bpb;
        VkBuffer b; VkDeviceSize o;
        uint32_t trb, trows; uint64_t tbase; unsigned th, td;
        int gob = im->wb_gob; im->wb_gob = 0;   // the kind decided when the copy-back was queued, whatever DM_VK_TILED_WB says now
        if (gob || !img_wb_linear(im)) {   // block-linear, one GOB: each 16-byte piece of each block row to its place (nvn_bl_offset, the texture's GOB order). Never the linear copy
            if (!gob || !img_wb_gob(im, &trb, &trows, &tbase, &th, &td)) {
                VRED_ONCE("block-linear texture serial %llu %ux%u format %#x queued for a copy-back of no known kind: not copied, the CPU reads what its storage held", (unsigned long long)im->serial, im->w, im->h, im->d.format);
                unref_locked(im); continue; }
            if ((im->pgen && nvn_pool_live(im->pool, NULL, NULL) != im->pgen) || !vka_addr((uint64_t)(uintptr_t)im->mem, tbase + 512, &b, &o, NULL) || o % 16) {
                VRED_ONCE("block-linear texture serial %llu (format %#x, pool flags %#x) cannot be copied back into its storage: the CPU reads what it held", (unsigned long long)im->serial, im->d.format,
                          im->pool ? pool_flags(im->pool) : 0); unref_locked(im); continue; }
            VkBufferImageCopy c[32]; uint32_t n = 0;
            for (uint32_t y = 0; y < trows && y < h; y++)
                for (uint32_t x = 0; x < trb && x < im->w * bpb; x += 16) {
                    uint32_t bytes = trb - x < 16 ? trb - x : 16; if (bytes > im->w * bpb - x) bytes = im->w * bpb - x;
                    c[n++] = (VkBufferImageCopy){o + tbase + nvn_bl_offset(x, y, 0, trb, trows, th, td), 0, 0, {im->aspect, 0, 0, 1}, {(int32_t)(x / bpb), (int32_t)y, 0}, {bytes / bpb, 1, 1}};
                }
            if (!any) { vka_barrier(cb); any = 1; }
            vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, n, c);
            im->wb_fence = vka_fence_last();
            static _Atomic int nt; if (atomic_fetch_add(&nt, 1) < 4) VLOG("block-linear texture serial %llu %ux%u format %#x: the GPU's content copied back into its storage (%u pieces)", (unsigned long long)im->serial, im->w, im->h, im->d.format, n);
            unref_locked(im);
            continue;
        }
        if (row % bpb || !vka_addr((uint64_t)(uintptr_t)im->mem, (uint64_t)row * (h - 1) + (uint64_t)im->w * bpb, &b, &o, NULL) || o % (bpb % 4 ? 4 * bpb : bpb)) {
            VRED_ONCE("linear texture serial %llu (format %#x, row %zu) cannot be copied back into its storage: the CPU reads what it held", (unsigned long long)im->serial, im->d.format, row); unref_locked(im); continue; }
        if (!any) { vka_barrier(cb); any = 1; }
        VkBufferImageCopy c = {o, (uint32_t)(row / bpb), h, {im->aspect, 0, 0, 1}, {0, 0, 0}, {im->w, h, 1}};
        vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &c);
        im->wb_fence = vka_fence_last();   // (the submission this copy is recorded in, as vka_img_written's last_fence: vka_wbfollow.h)
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOGQ(tex, "linear texture serial %llu %ux%u format %#x: the GPU's content copied back into its storage", (unsigned long long)im->serial, im->w, h, im->d.format);
        unref_locked(im);
    }
    g_nwb = 0;
    // CPU copies bypass the buffer commands. Publish the producer's texels in
    // that submission, before its host barrier. Never revisit a retired image.
    if (g_wb_mips) {
        g_wb_mips = 0;
        for (int i = 0; i < g_nlive; i++) {
            vka_img *im = g_live[i];
            if (!im->mip_pgen || !im->refs || !fence || im->gpu_last != fence || img_pool_dead(im)) continue;
            // Never write into a range the CPU may already be reusing, even
            // if the current bytes still match the pre-render upload.
            if (nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) {
                grid_reject(im, "producer_dirty");
                continue;
            }
            int stored = mip_store(cb, im, (uintptr_t)im->mem, NULL);
            if (stored) {
                // The upload hash predates this GPU write. A later clear back
                // to those same bytes must be treated as a real edit.
                im->edged = 0;
                im->wb_fence = fence;
                mip_published(im);
                // A conditional marker must never hide the actual writer in gml_entry.
                if (stored == MIP_CONDITIONAL) g_gw[g_ngw-1].value = 1;
                if (im->last_fence < fence) im->last_fence = fence;
            }
        }
    }
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(0);
}
int mtl_tex_gpu_owned(uint64_t serial) {   // hle_nvn.c nvn_ft_poll: the GPU has written the image (render target, copy or clear destination)
    pthread_mutex_lock(&g_tmu); smap_ent *e = map_get(serial); int r = e && e->im && (e->im->gpu_owned || (e->im->par && e->im->par->gpu_owned)); pthread_mutex_unlock(&g_tmu); return r;
}
unsigned mtl_cpu_tex_count(void) {   // live images whose content follows their storage
    pthread_mutex_lock(&g_tmu); unsigned n = 0; for (int i = 0; i < g_nlive; i++) n += g_live[i]->track && !g_live[i]->gpu_owned; pthread_mutex_unlock(&g_tmu); return n;
}
void mtl_pkg_stats(uint64_t *uploads, uint64_t *reuploads) { if (uploads) *uploads = g_st_up[ST_TRACK] + g_st_up[ST_FILL] + g_st_up[ST_SPARSE]; if (reuploads) *reuploads = g_reup; }
// The CPU wrote the texture's storage: uploaded at its first use, or again at the next submission unless the GPU has written it since (then the GPU's content wins)
static uint64_t *g_redo; static int g_nredo, g_redocap;
static void redo_add_locked(vka_img *im) {   // (g_tmu held) its guest storage holds a write the next prepare must read again
    if (im && im->par) im = im->par;   // (a level child's storage is its parent's: the parent is uploaded)
    if (!im || im->gpu_owned || im->cpu_dirty) return;
    im->cpu_dirty = 1;
    if (g_nredo == g_redocap) { g_redocap = g_redocap ? g_redocap * 2 : 64; g_redo = realloc(g_redo, (size_t)g_redocap * sizeof *g_redo); }
    g_redo[g_nredo++] = im->serial;
}
void mtl_tex_cpu_written(const tex_t *t) {
    pthread_mutex_lock(&g_tmu);
    smap_ent *e = map_get(t->serial);
    if (!e) cpuw_take(t->serial, 1);
    else redo_add_locked(e->im);
    pthread_mutex_unlock(&g_tmu);
}

typedef struct {
    vka_img *im;
    uint32_t level, layer;
    int32_t x, y, z;
    uint32_t w, h;
    uint8_t *data;
    size_t size;
    int copied;   // the drain recorded its copy (two copies over the same texels need a barrier between them)
} tex_region_write_t;
// Whether a region copy already recorded in this prepare writes texels this one also writes: the copies must then be separated by a barrier, since a write-after-write hazard
// between two transfer commands has no order of its own (a tile baked twice in one frame must keep the game's order)
static int reg_write_overlap(const tex_region_write_t *a, const tex_region_write_t *b) {
    if (!a->copied || a->im != b->im || a->level != b->level || a->layer != b->layer) return 0;
    return a->x < b->x + (int32_t)b->w && b->x < a->x + (int32_t)a->w && a->y < b->y + (int32_t)b->h && b->y < a->y + (int32_t)a->h;
}
static tex_region_write_t *g_reg_writes;
static int g_nreg_writes, g_reg_writes_cap;

void mtl_tex_write_region(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img) {
    if (!t || !r || !src) return;
    if (vka_picture_trace(r->width)) VLOG("[codec-trace] WriteTexels tex=%llu mem=%p src=%p %dx%d pitch=%zu ns=%llu",
        (unsigned long long)t->serial, (const void *)t->mem, (const void *)src, r->width, r->height, row, (unsigned long long)now_ns());
    pthread_mutex_lock(&g_tmu);
    smap_ent *e = map_get(t->serial);
    vka_img *im = e ? e->im : NULL;
    if (!im) {
        cpuw_take(t->serial, 1);
        pthread_mutex_unlock(&g_tmu);
        return;
    }
    if (im->gpu_owned || img_pool_dead(im)) {
        pthread_mutex_unlock(&g_tmu);
        return;
    }
    // A texture the game updates through WriteTexels gets its content from those writes (the region copies below, or a whole re-upload): it stops following its pages. Tracking
    // it write-protected the pool memory around it, which is shared with command memory, and a large atlas faulted tens of thousands of times (Splatoon Raiders: 57,000 faults,
    // texture prepare 65-79 ms; untracked 5,900 and 1 ms). Its protected pages fault once each and are not protected again. A game that also fills the texture with plain CPU
    // stores is not followed from here on: if one exists, this is where it shows (the texture stays as WriteTexels left it)
    if (im->track || im->mode == ST_TRACK) { im->track = 0; im->mode = ST_FILL; }
    im->wt = 1;
    const vka_fmt *f = &im->f;
    int nz = r->depth ? r->depth : 1;
    // The raw guest bytes are only the image's texels when no conversion lies between them (depth/stencil, video, a mapped format: the whole-image upload handles those),
    // and only valid Vulkan usage inside the image: otherwise the storage holds the write and the next prepare reads all of it
    uint32_t lw = im->w >> level ? im->w >> level : 1, lh = im->h >> level ? im->h >> level : 1;
    // (an image from a finer texture level, a soft or sparse texture's: im->base, its levels are not the texture's; the whole re-upload maps them)
    if (f->kind >= 3 || im->m.z || im->is_video || im->base || im->rsc /* PEANUTS (350): a scaled image (DM_RES_SCALE): the whole upload makes it 1x first */ || level >= im->levels || layer0 + (unsigned)r->zoffset + (unsigned)nz > im->layers ||
        r->xoffset < 0 || r->yoffset < 0 || r->width <= 0 || r->height <= 0 ||
        (uint64_t)r->xoffset + (uint64_t)r->width > lw || (uint64_t)r->yoffset + (uint64_t)r->height > lh) {
        redo_add_locked(im);
        pthread_mutex_unlock(&g_tmu);
        return;
    }
    uint32_t bx = (r->width + f->bw - 1) / f->bw;
    uint32_t by = (r->height + f->bh - 1) / f->bh;
    size_t row_bytes = (size_t)bx * f->bpb;
    size_t slice_bytes = row_bytes * by;
    size_t src_row = row ? row : row_bytes;
    size_t src_img = img ? img : src_row * by;
    if (!slice_bytes) {
        pthread_mutex_unlock(&g_tmu);
        return;
    }
    for (int z = 0; z < nz; z++) {
        uint8_t *data = malloc(slice_bytes);
        if (!data) {
            // the storage holds the write; the next prepare re-reads all of it. Slices queued before this one stay queued: they are copied first and the re-upload follows
            // in the same order, so the image ends with the storage's content either way
            redo_add_locked(im);
            break;
        }
        for (uint32_t y = 0; y < by; y++) {
            memcpy(data + (size_t)y * row_bytes,
                   src + (size_t)z * src_img + (size_t)y * src_row,
                   row_bytes);
        }
        if (g_nreg_writes == g_reg_writes_cap) {
            g_reg_writes_cap = g_reg_writes_cap ? g_reg_writes_cap * 2 : 32;
            g_reg_writes = realloc(g_reg_writes, (size_t)g_reg_writes_cap * sizeof *g_reg_writes);
        }
        g_reg_writes[g_nreg_writes++] = (tex_region_write_t){
            .im = im,
            .level = level,
            .layer = layer0 + (unsigned)(r->zoffset + z),
            .x = r->xoffset,
            .y = r->yoffset,
            .z = 0,
            .w = (uint32_t)r->width,
            .h = (uint32_t)r->height,
            .data = data,
            .size = slice_bytes,
        };
        im->refs++;
    }
    pthread_mutex_unlock(&g_tmu);
}

// ---------- Descriptor tables ----------
// One update-after-bind set: binding 0 the texture pool (sampled images, up to 2^20), 1 the sampler pool (up to 4096), 2 images (storage). A registration writes its slot at the next
// submission. Nothing draws yet, so no command buffer holds the set while it is written
static samp_par *g_sreg; static int g_nsreg;
static int *g_sdirty; static int g_nsd, g_sdcap;
static uint8_t *g_sdflag;
static VkDescriptorSetLayout g_dsl; static VkDescriptorPool g_dpool; static VkDescriptorSet g_set;
static uint32_t g_ntex_slots, g_nsamp_slots, g_nimg_slots;
typedef struct { samp_par p; VkSampler s; int legacy; } samp_ent; static samp_ent *g_samp; static int g_nsamp, g_nsamp_legacy;
int vka_samp_filter;   // set once at device initialization for direct and bindless samplers
static VkSampler *g_sres; static int g_nsres;   // the sampler of each registered ID, found once per registration (sampler_of searches every distinct sampler)

// ---------- Texture pool reads (DM_VK_POOL_FB) ----------
// A shader whose texture handle the translator could not trace to a slot reads the pool (set 1 binding 0) at an ID the host never sees: agl / gsys lit materials read their
// lightmaps from handles in material records in a storage buffer. A pool slot names only an image already made (write_tex), and no draw binds those textures, so they were
// never made (Ocarina of Time's black walls in Link's house); making an image for every registered texture instead (DM_VK_EAGER_TEX=1) made 6,000 images, 3-4.5 GiB, and
// Android's low-memory killer closed the game (issue #97). Here the GPU reports the IDs it reads: every module made carries vka_spv_pool_fb's code (vka_shader.c hook), which
// sets bit id of a 2^20-bit bitmap (set VKA_POOL_FB_SET binding VKA_POOL_FB_BINDING, a set of its own) before each pool read. Each submission with a draw or dispatch that reads the pool ends with the
// bitmap's first ceil(registered IDs / 8) bytes copied into a host-visible ring slot and then, behind a barrier, the bitmap cleared (vka_tex_pfb_commit); the next vka_tex_prepare after that
// submission's fence takes the slot (pfb_consume_locked). An ID read whose slot holds the null view is written again at this submission with its image made (PFB_WANT:
// write_tex makes it, as a draw's first use would); an ID read whose slot names its image stamps that image used (last_frame, last_fence), so the image cache's LRU prune
// treats pool reads as uses. An image no longer read goes as any other; its slot gets the null view, and a later read makes it again (one frame of the null view). A
// texture first read through the pool reads 0 for the frame that reports it. Memory: the bitmap 128 KiB and the ring 8 x 128 KiB of host-visible memory, a byte per ID.
// The bitmap has a set of its own, bound with the pool's set in one call: in the pool's set (as binding 3 after its 2^20 sampled images, 2^12 samplers and 2^16 storage
// images) Qualcomm's driver never wrote it (0x8034a02c: no bit in 3,602 readbacks; the probe pfbbisect: not written beside 2^20 sampled images, written beside 2^19 or
// fewer, and written in another set), while Turnip did.
// DM_VK_POOL_FB (restart): 1 (default) on, 0 off (the pool's reads name only images made otherwise, as 0.2.2-0.2.7); DM_VK_POOL_FB_EARLY=0: no pixel module gets early
// depth tests (each one that reads the pool then runs its tests after shading). Needs fragmentStoresAndAtomics and update-after-bind storage buffers beyond set 0's
// (a vertex-pipeline module also vertexPipelineStoresAndAtomics, else it reports nothing). Idea and bitmap layout after Anka Native's texture-use feedback (MIT, copyright 2026
// seedds and 2026 EddizEge), which needs a library built with it; here no library change
enum { PFB_BYTES = 1 << 17, PFB_RING = 8, PFB_WANT = 1, PFB_NULL = 2, PFB_MADE = 4 };
static _Atomic int g_pfb = -1;   // -1 not decided; 0 off; 1 on (the bitmap and the ring made)
static vka_span g_pfb_map, g_pfb_ring;
static VkResult bitmap_layout(VkDevice dev, PFN_vkCreateDescriptorSetLayout create, VkDescriptorSetLayout *out) {
    VkDescriptorSetLayoutBinding fb = {VKA_POOL_FB_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL};
    VkDescriptorSetLayoutCreateInfo fli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &fb};
    return create(dev, &fli, NULL, out);
}
static VkDescriptorSetLayout g_pfb_dsl; static VkDescriptorPool g_pfb_dpool; static VkDescriptorSet g_pfb_set;   // the bitmap's set (made in bindless_init)
static struct { uint64_t fence, frame; uint32_t n; int busy, tag; } g_pfb_r[PFB_RING];   // (under g_tmu)
static _Atomic int g_pfb_any;   // the submission being recorded has a draw or dispatch that reads the pool
static uint8_t *g_pfb_st;   // (under g_tmu) per texture ID: PFB_WANT, PFB_NULL (its slot was last written with the null view)
static uint64_t g_pfb_nrb, g_pfb_skip, g_pfb_hits, g_pfb_wants, g_pfb_made, g_pfb_made_b, g_pfb_again, g_pfb_logged;   // (under g_tmu)
static uint64_t g_np_named;   // (under g_tmu) of those, slots named when an image of their storage was made (vka_tex_null_flush)
static uint64_t g_pool_share_once;   // (under g_tmu) left out: drawn in one frame only (storage_has_image, DM_VK_POOL_SHARE_REDRAWN)
static uint64_t g_pool_share_old;   // (under g_tmu) GPU-drawn images of a slot's storage and shape left out: last drawn too long ago (storage_has_image)
static uint64_t g_pool_share;   // (under g_tmu) slots named with the live image of their storage and shape although their serial had none (storage_has_image)
static int pfb_avail(void) {
    int v = atomic_load(&g_pfb);
    if (v >= 0) return v;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if ((v = atomic_load(&g_pfb)) >= 0) { pthread_mutex_unlock(&mu); return v; }
    v = VKA_ENV("DM_VK_POOL_FB", 1) != 0 && V.dev && V.uab;
    if (v && !V.fstores) { VRED("texture pool reads: the device has no fragmentStoresAndAtomics: pool reads are not reported (a texture read only through the pool is not made)"); v = 0; }
    if (v) {
        VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12}; vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
        if (p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers <= 64 || p12.maxDescriptorSetUpdateAfterBindStorageBuffers <= 64) {
            VRED("texture pool reads: %u / %u update-after-bind storage buffers a stage / a layout leave no room beside set 0's: pool reads are not reported",
                 p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers, p12.maxDescriptorSetUpdateAfterBindStorageBuffers); v = 0; }
        else if (V.props.limits.maxBoundDescriptorSets <= VKA_POOL_FB_SET) { VRED("texture pool reads: %u descriptor sets a pipeline: no room for the bitmap's set; pool reads are not reported", V.props.limits.maxBoundDescriptorSets); v = 0; }
    }
    if (v) {
        VkDeviceSize al = V.sb_align > 256 ? V.sb_align : 256;
        uint8_t *st = calloc(1u << 20, 1);
        if (!st || !vka_static(PFB_BYTES, al, &g_pfb_map) || !vka_static((VkDeviceSize)PFB_BYTES * PFB_RING, al, &g_pfb_ring)) { free(st); VRED("texture pool reads: no memory for the bitmap: not reported"); v = 0; }
        else {
            memset(g_pfb_map.ptr, 0, PFB_BYTES); memset(g_pfb_ring.ptr, 0, (size_t)PFB_BYTES * PFB_RING); g_pfb_st = st;
            // The bitmap's set (set VKA_POOL_FB_SET of every pipeline layout), written once: made here, at device init, before any module or pipeline layout
            VkDescriptorPoolSize fps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
            VkDescriptorPoolCreateInfo fpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &fps};
            VkDescriptorSetAllocateInfo fai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1, .pSetLayouts = &g_pfb_dsl};
            VkResult r;
            if ((r = bitmap_layout(V.dev, vk.vkCreateDescriptorSetLayout, &g_pfb_dsl)) || (r = vk.vkCreateDescriptorPool(V.dev, &fpi, NULL, &g_pfb_dpool)) ||
                ((fai.descriptorPool = g_pfb_dpool), (r = vk.vkAllocateDescriptorSets(V.dev, &fai, &g_pfb_set)))) {
                VRED("texture pool reads: the bitmap's descriptor set: %d; pool reads are not reported", r); g_pfb_set = VK_NULL_HANDLE; v = 0;
            } else {
                VkDescriptorBufferInfo bi = {g_pfb_map.buf, g_pfb_map.off, PFB_BYTES};
                VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_pfb_set, .dstBinding = VKA_POOL_FB_BINDING, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
                vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
            }
        }
        if (v) VLOGQ(pool, "texture pool reads: the GPU reports the texture IDs shaders read through the pool (a bitmap in descriptor set %d); their images are made when read and kept while read (DM_VK_POOL_FB=0 off)", VKA_POOL_FB_SET);
    }
    atomic_store(&g_pfb, v);
    pthread_mutex_unlock(&mu);
    return v;
}
unsigned vka_tex_pfb_flags(void) {
    if (!pfb_avail()) return 0;
    return (V.vstores ? VKA_PFB_VTX_STORES : 0u) | (VKA_ENV("DM_VK_POOL_FB_EARLY", 1) ? VKA_PFB_EARLY : 0u);
}
void vka_tex_pfb_draw(void) { if (atomic_load_explicit(&g_pfb, memory_order_relaxed) > 0) atomic_store_explicit(&g_pfb_any, 1, memory_order_relaxed); }
void vka_tex_pfb_commit(VkCommandBuffer cb, uint64_t fence) {
    (void)vka_tex_pfb_capture(cb, fence, 0);
}
// DM_VK_LOOP_GUARD's report: the bits the compute shaders with limits set when a loop met its own (vka_spv_loop_guard)
void vka_tex_guard_poll(void) {   // read in place: the bits are only ever set, and the buffer is the host's to see
    static _Atomic uint32_t seen[VKA_GUARD_WORDS];
    if (!vka_guard_any() || atomic_load(&g_pfb) <= 0) return;
    const volatile uint32_t *w = (const volatile uint32_t *)g_pfb_map.ptr + VKA_GUARD_WORD;
    for (uint32_t i = 0; i < VKA_GUARD_KEYS / 32; i++) {   // (the last word is not used)
        uint32_t x = w[i]; x &= ~atomic_fetch_or(&seen[i], x);
        uint64_t sk = i >= VKA_GUARD_SITES ? vka_guard_site_key(i - VKA_GUARD_SITES) : 0;
        if (sk) { if (x) VRED("loop limit met: %016llx: loops %#x (bit n: the module's loop n in order, from 0; each said once)", (unsigned long long)sk, x); continue; }
        for (; x; x &= x - 1) { uint64_t k = vka_guard_key(i * 32 + (uint32_t)__builtin_ctz(x));
            if (k) VRED("loop limit met: compute shader %016llx had a loop that did not end and was cut short, so its result may be incomplete (seen at frame %llu; said once a shader; DM_VK_LOOP_GUARD)", (unsigned long long)k, (unsigned long long)vka_frame()); }
    }
}
int vka_tex_pfb_capture(VkCommandBuffer cb, uint64_t fence, int tag) {
    vka_tex_guard_poll();
    if (!cb || atomic_load(&g_pfb) <= 0 || !atomic_exchange(&g_pfb_any, 0)) return 0;
    pthread_mutex_lock(&g_tmu);
    uint32_t n = (uint32_t)(((uint64_t)g_ntreg + 31) / 32 * 4), k = PFB_RING; if (n > PFB_BYTES) n = PFB_BYTES;
    for (uint32_t i = 0; i < PFB_RING && k == PFB_RING; i++) if (!g_pfb_r[i].busy) k = i;
    if (!n || k == PFB_RING) { g_pfb_skip++; atomic_store(&g_pfb_any, 1); pthread_mutex_unlock(&g_tmu); return 0; }   // (every slot waiting: the bits stay for the next submission's copy)
    g_pfb_r[k].fence = fence; g_pfb_r[k].frame = vka_frame(); g_pfb_r[k].n = n; g_pfb_r[k].busy = 1; g_pfb_r[k].tag = tag;
    if (vka_atlas_on()) atlas_capture(k);
    pthread_mutex_unlock(&g_tmu);
    VkMemoryBarrier b0 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b0, 0, NULL, 0, NULL);
    VkBufferCopy c = {g_pfb_map.off, g_pfb_ring.off + (VkDeviceSize)k * PFB_BYTES, n}; vk.vkCmdCopyBuffer(cb, g_pfb_map.buf, g_pfb_ring.buf, 1, &c);
    // The fill writes what the copy reads (a write-after-read hazard): without this barrier Vulkan lets the two transfers run in any order (a spec fix; Qualcomm's driver
    // reading no IDs has another cause, docs/reference/rendering.md "Texture pool reads report nothing on Qualcomm's driver")
    VkMemoryBarrier bm = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &bm, 0, NULL, 0, NULL);
    vk.vkCmdFillBuffer(cb, g_pfb_map.buf, g_pfb_map.off, vka_guard_any() ? (VkDeviceSize)VKA_GUARD_WORD * 4 : PFB_BYTES, 0);   // (DM_VK_LOOP_GUARD: its report words stay)
    VkMemoryBarrier b1 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b1, 0, NULL, 0, NULL);
    return 1;
}
static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id);
// Texture ID id was read through the pool (caller holds g_tmu)
static void pfb_hit(int id, uint64_t frame, uint64_t fence, uint64_t read_frame, uint64_t read_fence) {
    if (id <= 0 || id >= g_ntreg || (uint32_t)id >= g_ntex_slots) return;
    const treg_ent *e = &g_treg[id];
    if (!e->t.serial || e->img || (e->t.pool && e->pgen && !nvn_pool_registration_live(&e->t, e->pgen))) return;   // (a storage image's ID is another table; a finalized pool's: null)
    g_pfb_hits++;
    smap_ent *se = map_get(e->t.serial); vka_img *im = se ? se->im : NULL;
    if (im) { if (im->last_frame < frame) im->last_frame = frame; if (im->last_fence < fence) im->last_fence = fence; if (im->pfb_frame < read_frame) im->pfb_frame = read_frame; }
    if (im && !(g_pfb_st[id] & PFB_NULL)) { gpu_read(im, read_frame, read_fence); return; }   // (its slot names its image)
    if (!(g_pfb_st[id] & PFB_WANT)) {
        g_pfb_st[id] |= PFB_WANT; g_pfb_wants++;
        // Its storage read ahead now: the next prepare makes the images wanted one after another, and each one's deswizzle waited for its own pages (one major fault an image
        // with a 12 GB device's memory, 2026-12-10)
        vka_fmt rf; if (!se && vka_fmt_of(e->t.d.format, &rf)) src_willneed(&e->t, nvn_tex_level_offset(&e->t.d, soft_want(&e->t, &rf, ST_TRACK) ? soft_levels(d_levels_of(&e->t)) : 0));
        // DM_VK_PFB_LOG=<n> (diagnostic, live, 0 = off): the first n pool reads of a slot that held the null view: the texture, whether its serial has an image now, and
        // whether a live image of its storage and shape was there to name (what vka_tex_get would have taken without making one)
        static int nl; if (nl < VKA_ENV("DM_VK_PFB_LOG", 0)) { nl++; vka_fmt f; int same = 0, lk;
            if (e->t.mem && vka_fmt_of(e->t.d.format, &f)) for (vka_img *o = live_first(e->t.mem, &lk); o && !same; o = live_next(o, e->t.mem, &lk)) if (same_shape(o, &e->t, &f, 1)) same = o->gpu_owned ? 2 : 1;
            VLOG("pfb log: frame %llu texture ID %d serial %llu target %d format %#x %ux%ux%u levels %u flags %#x storage %p: read through the pool while its slot held the null view; its serial %s; a live image of its storage and shape %s",
                 (unsigned long long)frame, id, (unsigned long long)e->t.serial, e->t.d.target, e->t.d.format, e->t.d.width, e->t.d.height, e->t.d.depth, e->t.d.levels, e->t.d.flags, (void *)e->t.mem,
                 im ? "has an image" : se ? "was refused one" : "has none", same == 2 ? "exists (GPU-drawn)" : same ? "exists (from storage)" : "does not exist"); }
    }
    dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
}
// DM_VK_POOL_EAGER=1 (experimental, live, default 0). A texture read only through the pool reads black from the submission whose shader set its bit until the prepare that
// finds that submission's fence done: however many submissions the CPU recorded past it before the GPU caught up, up to the readback ring's depth (PFB_RING) on a loading
// spike. With it on, the prepare waits (at most the hang time) for the oldest readback still out instead of only taking those already done, so the image is made about one
// submission after its first pool read. Off by default: the wait stalls the recording thread, on frames that are already long, and it has not been measured on a device
// (after nx2android's Vulkan backend)
static void pfb_consume_locked(void) {
    if (atomic_load(&g_pfb) <= 0) return;
    if (VKA_ENV("DM_VK_POOL_EAGER", 0)) {
        uint64_t oldest = UINT64_MAX;
        for (int k = 0; k < PFB_RING; k++) if (g_pfb_r[k].busy && g_pfb_r[k].fence < oldest) oldest = g_pfb_r[k].fence;
        if (oldest != UINT64_MAX && oldest > vka_done() && oldest <= vka_fence_queued()) {   // (only a submission already queued)
            pthread_mutex_unlock(&g_tmu); vka_wait_done(oldest, vka_hang_ns()); pthread_mutex_lock(&g_tmu); }
    }
    uint64_t done = vka_done(), frame = vka_frame(), fence = vka_fence_last();
    for (int k = 0; k < PFB_RING; k++) {
        if (!g_pfb_r[k].busy || g_pfb_r[k].fence > done) continue;
        const uint32_t *wd = (const uint32_t *)(g_pfb_ring.ptr + (size_t)k * PFB_BYTES);
        if (vka_atlas_on()) atlas_feedback(k, wd);
        if (g_pfb_r[k].tag) {
            unsigned hits = 0;
            for (uint32_t i = 0; i < g_pfb_r[k].n / 4; i++) {
                for (uint32_t bits = wd[i]; bits; bits &= bits - 1) {
                    uint32_t id = i * 32 + (uint32_t)__builtin_ctz(bits);
                    VLOG("probe shot %d f59d texture %u", g_pfb_r[k].tag, id);
                    hits++;
                }
            }
            VLOG("probe shot %d f59d hits %u fence %llu", g_pfb_r[k].tag,
                 hits, (unsigned long long)g_pfb_r[k].fence);
        }
        for (uint32_t i = 0, nw = g_pfb_r[k].n / 4; i < nw; i++)
            for (uint32_t x = wd[i]; x; x &= x - 1) pfb_hit((int)(i * 32 + (uint32_t)__builtin_ctz(x)), frame, fence, g_pfb_r[k].frame, g_pfb_r[k].fence);
        g_pfb_r[k].busy = 0; g_pfb_nrb++;
    }
    if (g_pfb_nrb >= g_pfb_logged + 1800 || (g_pfb_nrb && !g_pfb_logged)) {
        g_pfb_logged = g_pfb_nrb;
        VLOGQ(pool, "texture pool reads: %llu readbacks (%llu put off, every slot waiting), %llu IDs read in them, %llu slots made for a read (%llu images made, %.1f MiB, %llu of them for an ID made before: evicted and read again); %llu slots named the image of their storage at once, %llu when it was made, %llu drawn too long ago and %llu drawn once left out (DM_VK_POOL_SHARE)",
             (unsigned long long)g_pfb_nrb, (unsigned long long)g_pfb_skip, (unsigned long long)g_pfb_hits, (unsigned long long)g_pfb_wants, (unsigned long long)g_pfb_made, g_pfb_made_b / 1048576.0, (unsigned long long)g_pfb_again, (unsigned long long)g_pool_share, (unsigned long long)g_np_named, (unsigned long long)g_pool_share_old, (unsigned long long)g_pool_share_once);
    }
}

static VkResult pool_layout(VkDevice dev, PFN_vkCreateDescriptorSetLayout create, VkDescriptorSetLayout *out) {
    VkDescriptorSetLayoutBinding b[4] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_ntex_slots, VK_SHADER_STAGE_ALL, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, g_nsamp_slots, VK_SHADER_STAGE_ALL, NULL},
                                         {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_nimg_slots, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT, bfs[4] = {bf, bf, bf, 0};
    uint32_t nb = g_nimg_slots ? 3 : 2;
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = nb, .pBindingFlags = bfs};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bfi, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, .bindingCount = nb, .pBindings = b};
    return create(dev, &li, NULL, out);
}
// The compiler needs matching layouts only. It never allocates or binds a descriptor set.
VkResult vka_pool_layouts(VkDevice dev, PFN_vkCreateDescriptorSetLayout create, VkDescriptorSetLayout *pool, VkDescriptorSetLayout *bitmap) {
    VkResult r = vka_bindless_layout() ? pool_layout(dev, create, pool) : VK_SUCCESS;
    if (r) *pool = VK_NULL_HANDLE;
    else if (vka_pfb_layout() && (r = bitmap_layout(dev, create, bitmap))) *bitmap = VK_NULL_HANDLE;
    return r;
}
void vka_bindless_init(void) {
    vka_samp_filter = VKA_ENV("DM_VK_SAMP_FILTER", 1) != 0;
    if (!V.uab) { VRED("no update-after-bind descriptor indexing: the texture and sampler pools have no tables"); return; }
    VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12}; vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
#define MIN(a, b) ((a) < (b) ? (a) : (b))
    // Every pipeline layout holds this set beside set 0, whose combined image samplers and storage images count against the same limits: RESERVE of each is left to set 0
    // (a stage's set-0 range is DMSH_VK_STAGE_BINDINGS bindings; 5 graphics stages)
    enum { RESERVE = 5 * 64 };   // (what stages hold, not the range's size: only a few of Resident Evil Requiem's shaders have more than 64)
#define HEAD(lim) ((lim) > 2 * RESERVE ? (lim) - RESERVE : (lim) / 2)
    g_ntex_slots = MIN(1u << 20, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindSampledImages)));
    g_nsamp_slots = MIN(4096u, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindSamplers, p12.maxPerStageDescriptorUpdateAfterBindSamplers)));
    g_nimg_slots = MIN(1u << 16, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindStorageImages, p12.maxPerStageDescriptorUpdateAfterBindStorageImages)));
#undef HEAD
#undef MIN
    VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_ntex_slots}, {VK_DESCRIPTOR_TYPE_SAMPLER, g_nsamp_slots}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_nimg_slots}};
    uint32_t nb = g_nimg_slots ? 3 : 2;
    int pfb = pfb_avail();   // (the pool reads' bitmap has a set of its own, made with it: "Texture pool reads")
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1, .poolSizeCount = nb, .pPoolSizes = ps};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1, .pSetLayouts = &g_dsl};
    VkResult r;
    if ((r = pool_layout(V.dev, vk.vkCreateDescriptorSetLayout, &g_dsl)) || (r = vk.vkCreateDescriptorPool(V.dev, &pi, NULL, &g_dpool)) || ((ai.descriptorPool = g_dpool), (r = vk.vkAllocateDescriptorSets(V.dev, &ai, &g_set)))) {
        VRED("bindless set (%u textures, %u samplers, %u images): %d", g_ntex_slots, g_nsamp_slots, g_nimg_slots, r); g_set = VK_NULL_HANDLE; return; }
    VLOGQ(pool, "bindless tables: %u textures, %u samplers, %u images (update after bind)%s", g_ntex_slots, g_nsamp_slots, g_nimg_slots, pfb ? "; the pool reads' bitmap in a set of its own" : "");
}
VkDescriptorSet vka_bindless_set(void) { return g_set; }
VkDescriptorSetLayout vka_bindless_layout(void) { return g_dsl; }
VkDescriptorSetLayout vka_pfb_layout(void) { return atomic_load(&g_pfb) > 0 ? g_pfb_dsl : VK_NULL_HANDLE; }
VkDescriptorSet vka_pfb_set(void) { return atomic_load(&g_pfb) > 0 ? g_pfb_set : VK_NULL_HANDLE; }

static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id) {
    if (!*flag) *flag = calloc((size_t)nslots, 1);
    if ((*flag)[id]) return;
    (*flag)[id] = 1;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 256; *list = realloc(*list, (size_t)*cap * sizeof **list); }
    (*list)[(*n)++] = id;
}
static void treg(int id, const tex_t *t, const view_t *v, int img) {
    if (id < 0) return;
    pthread_mutex_lock(&g_tmu);
    treg_ent *e;
    if (id >= TEX_IDS) {
        e = page_entry(&g_high_tex, id, sizeof *e, 1);
        if (!e) { pthread_mutex_unlock(&g_tmu); VRED_ONCE("cannot allocate texture registry page for ID %d", id); return; }
    } else {
        if (id >= g_ntreg) { int n = g_ntreg ? g_ntreg : 1024; while (n <= id) n *= 2; g_treg = realloc(g_treg, (size_t)n * sizeof *g_treg); memset(g_treg + g_ntreg, 0, (size_t)(n - g_ntreg) * sizeof *g_treg); g_ntreg = n; }
        e = &g_treg[id];
    }
    if (vka_grid_enabled) grid_register(id, &e->t, t);
    e->t = *t; e->has_v = v != NULL; if (v) e->v = *v; e->img = (uint8_t)img; e->pgen = nvn_pool_live(t->pool, NULL, NULL);
    if (vka_atlas_on()) atlas_event(t->serial, AO_REGISTER);
    if (idlog_id(id)) { idlog_watch(t->serial);
        VLOG("id log: frame %llu ID %d registered: serial %llu target %d format %#x %ux%ux%u storage %p size %#llx%s", (unsigned long long)vka_frame(), id, (unsigned long long)t->serial,
             t->d.target, t->d.format, t->d.width, t->d.height, t->d.depth, (void *)t->mem, (unsigned long long)t->L.size, img ? " (image table)" : ""); }
    if (id >= TEX_IDS) { pthread_mutex_unlock(&g_tmu); return; }
    dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
    if (!g_tver) g_tver = calloc(1 << 20, sizeof *g_tver);
    if (g_tver) atomic_fetch_add_explicit(&g_tver[id], 1, memory_order_release);
    if (!g_tisbuf) g_tisbuf = calloc(1 << 20, 1);
    if (g_tisbuf) atomic_store_explicit(&g_tisbuf[id], (v && v->set_target ? v->target : t->d.target) == NVN_TEXTURE_TARGET_BUFFER, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
int vka_tex_id_is_buffer(int id) {   // low IDs stay lock-free on the draw path
    if (id >= TEX_IDS) {
        if (!vka_direct_pools) return 0;
        pthread_mutex_lock(&g_tmu);
        const treg_ent *e = page_entry(&g_high_tex, id, sizeof *e, 0);
        int buffer = e && e->t.serial && (e->has_v && e->v.set_target ? e->v.target : e->t.d.target) == NVN_TEXTURE_TARGET_BUFFER;
        pthread_mutex_unlock(&g_tmu);
        return buffer;
    }
    return id > 0 && id < (1 << 20) && g_tisbuf && atomic_load_explicit(&g_tisbuf[id], memory_order_acquire);
}
void mtl_reg_tex(int id, const tex_t *t, const view_t *v) { treg(id, t, v, 0); }
static int g_img_pool, g_img_left, g_img_want; static uint64_t g_img_pool_b; static _Atomic int g_img_pool_new;   // a shader indexes the image pool; an image was registered since the last look ("Images picked at run time")
void mtl_reg_image(int id, const tex_t *t, const view_t *v) { treg(id, t, v, 1); atomic_store_explicit(&g_img_pool_new, 1, memory_order_release); }
typedef struct { samp_par p; int registered; } high_sampler;
static const samp_par *direct_sampler(int id) {
    if ((unsigned)id < (unsigned)g_nsreg) return &g_sreg[id];
    if (id < SAMP_IDS || !vka_direct_pools) return NULL;
    high_sampler *e = page_entry(&g_high_samp, id, sizeof *e, 0);
    return e && e->registered ? &e->p : NULL;
}
void mtl_reg_samp(int id, const samp_par *p) {
    if (id < 0) return;
    pthread_mutex_lock(&g_tmu);
    if (id >= SAMP_IDS) {
        high_sampler *e = page_entry(&g_high_samp, id, sizeof *e, 1);
        if (e) *e = (high_sampler){*p, 1};
        else VRED_ONCE("cannot allocate sampler registry page for ID %d", id);
        pthread_mutex_unlock(&g_tmu);
        return;
    }
    if (id >= g_nsreg) { int n = g_nsreg ? g_nsreg : 256; while (n <= id) n *= 2; g_sreg = realloc(g_sreg, (size_t)n * sizeof *g_sreg); memset(g_sreg + g_nsreg, 0, (size_t)(n - g_nsreg) * sizeof *g_sreg); g_nsreg = n; }
    if (id < g_nsres) g_sres[id] = VK_NULL_HANDLE;
    g_sreg[id] = *p; dirty(&g_sdirty, &g_nsd, &g_sdcap, &g_sdflag, 4096 * 4, id);
    if (!g_sver) g_sver = calloc(4096 * 4, sizeof *g_sver);
    if (g_sver) atomic_fetch_add_explicit(&g_sver[id], 1, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
void mtl_set_tex_pool_n(int n) { (void)n; }

static VkSamplerAddressMode wrap(int w) {
    switch (w) {
    case NVN_WRAP_MODE_REPEAT: return VK_SAMPLER_ADDRESS_MODE_REPEAT; case NVN_WRAP_MODE_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case NVN_WRAP_MODE_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
// Maxwell clamps with max(minLod, min(maxLod, lod)). Vulkan requires an ordered range.
static void sampler_lod(const samp_par *p, float *lo, float *hi) {
    *lo = isnan(p->lod_min) ? 0.0f : p->lod_min;
    *hi = p->lod_max > *lo ? p->lod_max : *lo;
}
static samp_ent *sampler_entry(const samp_par *p, int expanded) {
    // Unpaired samplers use the legacy cap even when format-aware sampling is enabled.
    samp_ent *hit = NULL;
    for (int i = 0; i < g_nsamp; i++) if (!memcmp(&g_samp[i].p, p, sizeof *p)) { hit = &g_samp[i]; break; }
    if (hit && (expanded || hit->legacy)) return hit;
    if (!expanded && (uint32_t)g_nsamp_legacy >= g_nsamp_slots) { VRED_ONCE("more than %u distinct samplers", g_nsamp_slots); return NULL; }
    if (hit) { hit->legacy = 1; g_nsamp_legacy++; return hit; }
    if (vka_samp_filter) {
        // Leave room for the default, depth copy, draw, presentation and frame-generation samplers, including their lazy creation.
        enum { HOST_SAMPLERS = 32 };
        uint32_t limit = V.props.limits.maxSamplerAllocationCount;
        if (limit <= HOST_SAMPLERS || (uint32_t)g_nsamp >= limit - HOST_SAMPLERS) {
            VRED_ONCE("guest sampler cache reached its share of the %u device samplers", limit);
            return NULL;
        }
    }
    int mip = p->minf >= NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST;
    float lod_min, lod_max; sampler_lod(p, &lod_min, &lod_max);
    float aniso = p->aniso > 1 ? (p->aniso < V.props.limits.maxSamplerAnisotropy ? p->aniso : V.props.limits.maxSamplerAnisotropy) : 1;
    float bias = p->lod_bias, bl = V.props.limits.maxSamplerLodBias; if (bias > bl) bias = bl; if (bias < -bl) bias = -bl;
    int white = p->border[0] > 0.5f && p->border[3] > 0.5f, opaque = p->border[3] > 0.5f;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = p->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = p->minf == NVN_MIN_FILTER_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = p->minf == NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = wrap(p->ws), .addressModeV = wrap(p->wt), .addressModeW = wrap(p->wr), .mipLodBias = bias,
        .anisotropyEnable = aniso > 1, .maxAnisotropy = aniso, .compareEnable = p->cmp_mode == NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE,
        .compareOp = p->cmp_func >= 1 && p->cmp_func <= 8 ? (VkCompareOp)(p->cmp_func - 1) : VK_COMPARE_OP_NEVER,
        .minLod = lod_min, .maxLod = mip ? lod_max : (lod_min < 0.25f ? 0.25f : lod_min),
        .borderColor = white ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : opaque ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
    // Reduction: a filtered sample takes the min or max of the texels it covers instead of their weighted average (NVN 1 min, 2 max: Vulkan's own numbers).
    // samplerFilterMinmax guarantees it for the depth formats and R32_SFLOAT among others (Vulkan 1.2, "Required Format Support"), the formats depth pyramids use
    VkSamplerReductionModeCreateInfo red = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, .reductionMode = (VkSamplerReductionMode)p->reduction};
    if (p->reduction == 1 || p->reduction == 2) {
        if (V.minmax) ci.pNext = &red;
        else VRED_ONCE("sampler reduction mode %d not applied: the device has no samplerFilterMinmax", p->reduction);
    } else if (p->reduction) VRED_ONCE("sampler reduction mode %d not applied: not an NVN reduction mode", p->reduction);
    VkSampler s = VK_NULL_HANDLE;
    if (vk.vkCreateSampler(V.dev, &ci, NULL, &s)) return NULL;
    samp_ent *entries = realloc(g_samp, (size_t)(g_nsamp + 1) * sizeof *g_samp);
    if (!entries) { vk.vkDestroySampler(V.dev, s, NULL); return NULL; }
    g_samp = entries;
    g_samp[g_nsamp++] = (samp_ent){*p, s, !expanded};
    if (!expanded) g_nsamp_legacy++;
    return &g_samp[g_nsamp - 1];
}
static VkSampler sampler_of(const samp_par *p, int expanded) {
    samp_ent *e = sampler_entry(p, expanded);
    return e ? e->s : VK_NULL_HANDLE;
}
VkSampler vka_samp_default(void) {
    static VkSampler s;
    if (!s) { VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                         .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
              vk.vkCreateSampler(V.dev, &ci, NULL, &s); }
    return s;
}

static VkComponentSwizzle swz1(int n) { return n >= 0 && n <= 5 ? (VkComponentSwizzle)(n + 1) : VK_COMPONENT_SWIZZLE_IDENTITY; }   // NVN ZERO ONE R G B A = Vulkan's minus 1

// The view a registered texture ID stands for: its view_t (levels, layers, format, target, swizzle, depth-stencil mode) over the texture's image. vt: the view type, or -1 for
// the registration's own target; storage: a storage image view (no sRGB decode, no swizzle)
// The attachments of the open render pass (vka_draw.c rp_begin): a sampled view of the same image whose levels start below an attached level and include it is cut to the
// levels below (nvn_mtl.m fb_prepare, "Mip-chain pass sampling the level it renders" in docs/reference/rendering.md). DKB fills its environment cube's mip chain level by level,
// each drawn from the one above through a view of the whole chain; sampling the attached level is a feedback loop Vulkan leaves undefined (on Adreno: NaN texels, which bloom
// spread into white blotches and black speckles over the whole level)
static VkImage g_fb_im[9]; static uint32_t g_fb_lv[9]; static int g_nfb;
static uint64_t g_fb_bits;
static inline uint64_t fb_bit(VkImage img) {
    return UINT64_C(1) << (((uint64_t)(uintptr_t)img * UINT64_C(0x9e3779b97f4a7c15)) >> 58);
}
void vka_tex_feedback(vka_img *const *ims, const uint32_t *levels, int n) {
    g_nfb = n > 9 ? 9 : n;
    for (int i = 0; i < g_nfb; i++) { g_fb_im[i] = ims[i]->img; g_fb_lv[i] = levels[i]; }
    if (V.replay_hot && g_nfb > 1) {
        g_fb_bits = 0;
        for (int i = 0; i < g_nfb; i++) g_fb_bits |= fb_bit(g_fb_im[i]);
    }
}
static VkImageView view_of(const treg_ent *e, vka_img *im, int vt_want, int storage, VkFormat ovr, VkFormat *actual) {
    vka_fmt f; const view_t *v = e->has_v ? &e->v : NULL;
    if (!vka_fmt_of(v && v->set_format ? v->format : e->t.d.format, &f)) f = im->f;
    uint32_t mip_count = vka_img_mip_count(im), tl = im->base + mip_count;
    uint32_t l0 = v && v->set_levels ? v->base_level : 0, nl = v && v->set_levels && v->nlevels ? v->nlevels : tl > l0 ? tl - l0 : 1;
    if (im->vtrack && !storage && l0 < im->vmin) { uint32_t cut = im->vmin - l0; nl = nl > cut ? nl - cut : 1; l0 = im->vmin; }   // a sparse texture: from its wholly mapped levels
    vksoft_view(im->base, &l0, &nl);   // texture levels → the image's (a sparse texture's left-out levels, a soft texture's level 0)
    if (l0 >= mip_count) return VK_NULL_HANDLE;
    if (nl > mip_count - l0) nl = mip_count - l0;
    l0 += im->lvk;   // (a level child: from its parent's level lvk)
    uint32_t a0 = v && v->set_layers ? v->min_layer : 0, na = v && v->set_layers && v->nlayers ? v->nlayers : im->layers - a0;
    if (im->d.target == NVN_TEXTURE_TARGET_3D) { a0 = 0; na = 1; }   // a 3D texture's view range names slices (a render target view's), which a 3D view does not take
    if (a0 >= im->layers) return VK_NULL_HANDLE;
    if (a0 + na > im->layers) na = im->layers - a0;
    if (vt_want >= 0 && !storage) for (int i = 0; i < g_nfb; i++) if (g_fb_im[i] == im->img && g_fb_lv[i] > l0 && g_fb_lv[i] < l0 + nl) {
        static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("a pass samples the texture it renders (serial %llu level %u) through levels %u+%u: sampled through the levels below it", (unsigned long long)im->serial, g_fb_lv[i], l0, nl);
        nl = g_fb_lv[i] - l0; }
    int tgt = v && v->set_target ? v->target : e->t.d.target;
    VkComponentMapping m = {0};
    if (storage) nl = 1;
    else if (v && v->set_swizzle) m = (VkComponentMapping){swz1(v->swz[0]), swz1(v->swz[1]), swz1(v->swz[2]), swz1(v->swz[3])};
    else if (e->t.set_swz) m = (VkComponentMapping){swz1(e->t.swz & 7), swz1(e->t.swz >> 3 & 7), swz1(e->t.swz >> 6 & 7), swz1(e->t.swz >> 9 & 7)};
    else { int fmt = v && v->set_format ? v->format : e->t.d.format; if (fmt == 0x37 || fmt == 0x6D || fmt == 0x6E || fmt == 0x6F || fmt == 0x70 || (fmt >= 0x71 && fmt <= 0x78) || fmt == 0x99 || fmt == 0x9B) m.a = VK_COMPONENT_SWIZZLE_ONE; }
    VkImageViewType vt = vt_want >= 0 ? (VkImageViewType)vt_want : view_type(tgt, na);
    // What the image's type lets the view be (img_create: 3D for a 3D target, 1D for the 1D targets, cube-compatible for square 2D images of whole cubes)
    int img3d = im->d.target == NVN_TEXTURE_TARGET_3D;
    if ((vt == VK_IMAGE_VIEW_TYPE_3D) != img3d || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY) return VK_NULL_HANDLE;   // no 1D images (img_create)
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        if (im->w != im->h || im->layers < 6 || im->layers % 6 || im->samples > 1 || na < 6) return VK_NULL_HANDLE;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE) na = 6; else na -= na % 6;
    } else if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_2D) na = 1;
    else if (vt == VK_IMAGE_VIEW_TYPE_3D) { a0 = 0; na = 1; }
    VkImageAspectFlags asp = im->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : e->t.stencil || (v && v->set_dsmode && v->dsmode) ? VK_IMAGE_ASPECT_STENCIL_BIT : im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    return image_view(im, ovr ? ovr : e->img || storage ? f.vk : f.view, vt, asp, l0, nl, a0, na, storage ? NULL : &m, actual);
}

// n, im's image made again in another way (storage use, another format list), takes im's content and place: n then carries the old image and goes after the submission being
// recorded, or once its holders let it go. Returns how many texture IDs name im. Caller holds g_tmu; no render pass open in cb
static int img_remade(vka_img *im, vka_img *n, VkCommandBuffer cb) {
    vka_img_barrier(cb, n->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c[16]; uint32_t nc = 0;
    for (uint32_t lv = 0; lv < im->levels && nc < 16; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        c[nc++] = (VkImageCopy){sr, {0, 0, 0}, sr, {0, 0, 0}, {im->w >> lv ? im->w >> lv : 1, im->h >> lv ? im->h >> lv : 1, im->depth >> lv ? im->depth >> lv : 1}};
    }
    vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, nc, c);
    vka_barrier(cb);
    VkImage oi = im->img; vka_imem od = im->m; void *ov = im->views; uint64_t ob = im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf); im->bytes = n->bytes; im->fl = n->fl;   // (the new image's list whole: its learned formats too, need among them)
    n->img = oi; n->m = od; n->views = ov; n->bytes = ob; g_img_bytes -= ob;
    if (im->holds) { n->zold = im->zold; im->zold = n; }
    else vka_after(vka_fence_last() + 1, img_destroy, n);
    // Views made of the old image are gone with it: the recording memo (g_tgen) and the registered pool slots that name the image are made again
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    int named = 0;
    for (int id = 1; id < g_ntreg; id++) { smap_ent *e = g_treg[id].t.serial ? map_get(g_treg[id].t.serial) : NULL; if (e && e->im == im) { dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); named++; } }
    return named;
}
// DM_VK_IMG_UPGRADE=0: no image intent from a binding: made and kept without storage use, the binding reads as unbound (as before); live
// need: the view format the binding asks for (UNDEFINED: the image's own); storage use through it counts (img_create: EXTENDED_USAGE)
static int storage_able(const vka_img *im, VkFormat need) {
    return !im->no_storage && !im->rs && VKA_ENV("DM_VK_IMG_UPGRADE", 1) && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
           ((feats(im->f.vk) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || (need && (feats(need) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)));
}
// A texture made without NVN's IMAGE flag and then bound to a shader image slot (nvn_mtl.m image_prepare: the binding is the image intent; some engines register a texture with
// RegisterTexture and use its handle in an image slot). Its image was made without storage use (img_create), so the shader's writes went nowhere and what read the texture
// afterwards saw what was there before: DKB's opening area drew purple (a compute pass writing a 1536x864 R11G11B10 target). The image is remade with storage use, its content
// copied, and swapped in place, so every serial and view that shares it follows; the old image goes once the submissions that may use it complete. Not while a thread outside
// recording holds it (the present reads img unlocked): that binding stays unbound and the next one tries again. Caller holds g_tmu; no render pass open in cb
// need: a view format the binding asks for (a texture view in another format of the same texel size, bound as a shader image): an image whose format list lacks it is remade
// the same way, once the pair is learned (img_view_learn), so the view sees the image's bits in that format instead of reading as unbound
static int img_storage_upgrade(vka_img *im, VkCommandBuffer cb, VkFormat need) {
    // PEANUTS (350, from the Switch 1 engine): a scaled render target bound as a shader image: the shader writes it in the texture's pixels, so it is made 1x first
    // (vka_resscale.inc; its caller, id_view, holds it once), also when it has storage use already. Not inside an open pass (vka_tex_id_storage_pending ends it for a
    // scaled image), and when it cannot be done now the binding reads as unbound this once
    if (im->rsc && (!cb || (cb == vka_rp_cb() && vka_rp_is_open()) || rs_set_locked(im, cb, 0, RS_WHY_STORAGE, 1) <= 0)) { vka_rs_st.skip++; return 0; }
    int listed = !need || img_lists(im, need);
    if ((im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && listed) return 1;
    if (im->par || im->nkids) { VRED_ONCE("texture serial %llu: a level child or its parent bound as a shader image needs remaking with storage use, which they do not take (vka_tex.c level_child): the binding reads as unbound", (unsigned long long)im->serial); return 0; }
    if (!cb || !storage_able(im, need) || im->holds > 1) return 0;
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE; t.L = im->L;
    g_imkind = im->gpu_owned || im->mode == ST_ZERO;
    vka_img *n = img_create(&t, &im->f, im->base);
    g_imkind = 0;
    if (!n) return 0;
    if (need && !img_lists(n, need)) {   // the pair is not in the table (full, or DM_VK_VIEW_LEARN=0): the image stays as it is
        g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    if (!(n->usage & VK_IMAGE_USAGE_STORAGE_BIT)) {   // the format's image limits refuse storage at this shape
        VRED("texture serial %llu %ux%u VkFormat %d: bound as a shader image, but the driver has no storage use for it at this shape: its writes go nowhere", (unsigned long long)im->serial, im->w, im->h, im->f.vk);
        g_img_bytes -= n->bytes; img_destroy(n); im->no_storage = 1; return 0; }
    int named = img_remade(im, n, cb);
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 16)
        VLOGQ(tex, "texture serial %llu %ux%u format %#x (VkFormat %d) flags %#x: bound as a shader image %s, remade with storage use%s (content copied, %d texture IDs rewritten)",
             (unsigned long long)im->serial, im->w, im->h, im->d.format, im->f.vk, im->d.flags, listed ? "without the image flag" : "through a view in another format", listed ? "" : " and that format in its list", named);
    return 1;
}

// A shader-image binding's view format need, when it is another uncompressed format of im's texel size that im's format list lacks: the pair is learned for every size of
// image-intent textures (vl_formats), and need is returned for the caller to remake im with it (img_storage_upgrade). UNDEFINED: none needed, or the pair cannot be listed
static VkFormat img_view_learn_fmt(VkFormat need, vka_img *im) {
    if (!need || need == im->f.vk || im->f.kind > 2 || compressed(&im->f)) return VK_FORMAT_UNDEFINED;
    pthread_mutex_lock(&g_tmu); int listed = img_lists(im, need); pthread_mutex_unlock(&g_tmu);
    if (listed) return VK_FORMAT_UNDEFINED;
    pthread_mutex_lock(&g_vlmu);
    int ok = vl_pair_ok(im->f.vk, need);
    if (ok && vl_learn(im->f.vk, need, 0, 0))
        VLOGQ(tex, "image VkFormat %d (NVN %#x, %ux%u) bound as a shader image through a view as VkFormat %d: learned for image-intent textures of that format at every size", im->f.vk, im->d.format, im->w, im->h, need);
    pthread_mutex_unlock(&g_vlmu);
    return ok ? need : VK_FORMAT_UNDEFINED;
}
static vka_fmt view_fmt(const treg_ent *e, const vka_img *im) {   // the format texture e is viewed in: its texture view's, else its own
    vka_fmt f; const view_t *v = e->has_v ? &e->v : NULL;
    if (!vka_fmt_of(v && v->set_format ? v->format : e->t.d.format, &f)) f = im->f;
    return f;
}
static VkFormat img_view_learn(const treg_ent *e, vka_img *im) { return img_view_learn_fmt(view_fmt(e, im).vk, im); }
// ---------- Images made again with a view's format ----------
// An image cannot take a new format once made (Learned view formats): one made before its pair was learned kept its list for life, so the first run of a game, and the first at
// another resolution, drew through the image's own format until a later start (Ocarina of Time's packed scene came out pure red; Cyberpunk 2077's targets). It is made again at
// once with the format, its content copied, where the format is asked: a texture over its memory in another format (tex_get), a sampled view (id_view), a colour target's view
// (rp_begin) and a clear's (vka_exec.c). Never inside a render pass: a draw that samples such a texture ends its pass first (tex_id_pending). After Swap2-Native 0d0474c (MIT);
// the decision is vka_relist.h. A shader image goes through img_storage_upgrade. DM_VK_VIEW_REMAKE=0 (live): never, as before
static vkrl_in relist_in(const vka_img *im, VkFormat v, VkCommandBuffer cb, int mine) {   // caller holds g_tmu; mine: the holds the caller took itself
    vkrl_in q = {.listed = !v || img_lists(im, v)};
    if (q.listed) return q;
    q.off = !VKA_ENV("DM_VK_VIEW_REMAKE", 1) || VKA_ENV("DM_VK_VIEW_LEARN", 1) != 1;
    q.refused = im->no_relist;
    q.special = im->rs || im->soft || im->vtrack || im->rsc || im->is_video || im->par || im->nkids || im->block_source || im->block_writer || !im->inited || im->levels > 16 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT;
    q.pair = !q.off && !q.refused && !q.special && im->f.kind <= 2 && !compressed(&im->f) && vl_pair_ok(im->f.vk, v);
    q.cb = cb != VK_NULL_HANDLE; q.pass = cb == vka_rp_cb() && vka_rp_is_open(); q.held = im->holds > mine;
    return q;
}
static int img_relist(vka_img *im, VkFormat v, VkCommandBuffer cb, int mine) {   // 1 = im's list has v now. Caller holds g_tmu
    vkrl_in q = relist_in(im, v, cb, mine); int w = vkrl_when(&q);
    if (w != VKRL_NOW) return w == VKRL_LISTED;
    if (im->m.z) { if (!img_own(im, cb)) { im->no_relist = 1; return 0; } if (img_lists(im, v)) return 1; }   // (a zero-shared image: memory of its own first)
    pthread_mutex_lock(&g_vlmu); vl_learn(im->f.vk, v, im->w, im->h); pthread_mutex_unlock(&g_vlmu);
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    g_imkind = im->gpu_owned || im->mode == ST_ZERO;
    vka_img *n = img_create(&t, &im->f, im->base);
    g_imkind = 0;
    if (!n || n->base != im->base || n->levels != im->levels || n->layers != im->layers || n->w != im->w || n->h != im->h || (im->usage & ~n->usage) || !img_lists(n, v)) {
        if (n) { g_img_bytes -= n->bytes; img_destroy(n); }
        im->no_relist = 1;
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("texture serial %llu %ux%u VkFormat %d: not made again with VkFormat %d in its format list: its views in it use its own format", (unsigned long long)im->serial, im->w, im->h, im->f.vk, v);
        return 0;
    }
    vka_barrier(cb);
    int named = img_remade(im, n, cb);
    static uint64_t nr; if (++nr <= 16 || !(nr & (nr - 1)))
        VLOGQ(tex, "texture serial %llu %ux%u format %#x (VkFormat %d): asked for as VkFormat %d, which its format list lacked: made again with it (content copied, %d texture IDs rewritten, %llu so far)",
             (unsigned long long)im->serial, im->w, im->h, im->d.format, im->f.vk, v, named, (unsigned long long)nr);
    return 1;
}
void vka_tex_relist(vka_img *im, VkFormat v, VkCommandBuffer cb) {
    if (!im || !cb) return;
    pthread_mutex_lock(&g_tmu); img_relist(im, v, cb, 0); pthread_mutex_unlock(&g_tmu);
}
static int dim_view_type(uint8_t dim); static VkFormat class_twin(VkFormat v, int cls);
// The format a sampled binding of registration e in shape dim asks im for (id_view, view_of)
static VkFormat sampled_fmt(const treg_ent *e, const vka_img *im, uint8_t dim) {
    vka_fmt vf = view_fmt(e, im);
    int want = dim & DMSH_VK_DIM_SINT ? 2 : dim & DMSH_VK_DIM_UINT ? 1 : 0, have = vf.kind == 1 ? 1 : vf.kind == 2 ? 2 : 0;
    if (vf.kind > 2) return VK_FORMAT_UNDEFINED;
    return want != have ? class_twin(vf.vk, want) : vf.view;
}

// A texture whose pool was finalized since it was registered (or is another pool now, initialized at the same address) is not made or read: the game may have unmapped its
// storage and the pool object (Mario Kart World on the phone, m22 / m23). Its ID gets the null view: sampling a texture of a finalized pool is undefined in NVN, and an ID
// registered again is dirty again. pgen 0: its pool was not live at the registration (registered before the pool's Initialize, or after its Finalize): not dead by this
// test, but storage_mode makes it zero texels while the pool is not live. The caller holds nvn_pool_use from this check until the image is made and uploaded
static int treg_dead(int id, const treg_ent *e) {
    int dead = e->t.pool && e->pgen && !nvn_pool_registration_live(&e->t, e->pgen);
    if (dead) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(tex, "texture ID %d (serial %llu, storage %p): its pool %p was finalized after the registration: null view", id, (unsigned long long)e->t.serial, (void *)e->t.mem, (const void *)e->t.pool); }
    return dead;
}
// Texture objects over storage an image holds. On NVN a texture is a view of its storage: a new texture object over storage the GPU drew reads what was drawn, at once.
// Ocarina of Time draws its shadow maps (1600x1600 and 1280x1280 D32F, 256x256) into one texture object and samples them through another, registered under a new texture ID
// with a new serial every frame and read only through the pool (a bindless handle). write_tex named only an image made for that serial, so the slot got the null view
// until a pool read reported it (one or more submissions later, "Texture pool reads"): the lighting read 0 from the shadow map and the ground went fully shadowed or black
// for frames at a time (the sun shadows flicker in Castle Town). 1 = write_tex names the live GPU-drawn image of the texture's storage and shape, the one vka_tex_get would take
// (no image is made for this alone); DM_VK_POOL_SHARE=0 (live) names only an image made for the serial, as before. Caller holds g_tmu
static int storage_has_image(const treg_ent *e) {
    if (!e->t.serial || !e->t.mem || !VKA_ENV("DM_VK_POOL_SHARE", 1)) return 0;
    smap_ent *se = map_get(e->t.serial);
    if (se) return 0;   // (an entry: its image, or a refusal, is the serial's own)
    vka_fmt f; int lk;
    if (!vka_fmt_of(e->t.d.format, &f)) return 0;
    // Only an image the GPU drew (gpu_owned): its content is what NVN shows for that storage. An image whose content comes from the storage (CPU-written, streamed) is left
    // to the path before (the read is reported, then the image is taken and its storage checked): a slot must not show such an image's last upload for storage the game
    // has rewritten for another texture since
    // Only one the GPU drew in this frame or the one before (DM_VK_POOL_SHARE_FRAMES, live, default 2): a render target sampled through another texture object is drawn
    // every frame. An image last drawn before a scene change is the old scene's: the game's new texture over that storage (memory reused for the next scene's textures, same
    // shape) holds what the game put there since, not what the GPU drew. Kirby Air Riders: the Air Ride menu's textures named the race's GPU-drawn images after a race and
    // the menu came out over-lit, cyan or white until the game was restarted
    uint64_t fr = vka_frame(), keep = (uint64_t)VKA_ENV("DM_VK_POOL_SHARE_FRAMES", 2);
    for (vka_img *o = live_first(e->t.mem, &lk); o; o = live_next(o, e->t.mem, &lk))
        if (o->gpu_owned && !o->par && same_shape(o, &e->t, &f, 1) && !(o->base && sparse_gpu(&e->t, &f))) {
            if (o->wr_frame + keep < fr || img_pool_dead(o)) { g_pool_share_old++; continue; }
            // And drawn in two of the last frames (DM_VK_POOL_SHARE_REDRAWN, live, default 1): a render target the game keeps drawing. An image the GPU drew once is left
            // to the path before. Kirby Air Riders draws three 1024x1024 / 256x256 textures once while it loads (frame ~741) and registers three texture objects over each
            // the next frame: named and taken over at once, the Air Ride title sign came out dark at boot and white after races; left to the path before it is right
            if (VKA_ENV("DM_VK_POOL_SHARE_REDRAWN", 1) && (!o->wr_prev || o->wr_frame - o->wr_prev > keep)) { g_pool_share_once++; continue; }
            g_pool_share++;
            static int nl; if (nl < VKA_ENV("DM_VK_POOL_SHARE_LOG", 0)) { nl++;   // (live: which image a texture without one of its own got)
                VLOG("pool share: frame %llu texture serial %llu format %#x flags %#x %ux%ux%u levels %u storage %p named image serial %llu (%ux%u layers %u vk format %d, mode %d, drawn frames %llu/%llu, made at %p)",
                     (unsigned long long)fr, (unsigned long long)e->t.serial, e->t.d.format, e->t.d.flags, e->t.d.width, e->t.d.height, e->t.d.depth, e->t.d.levels, (void *)e->t.mem,
                     (unsigned long long)o->serial, o->w, o->h, o->layers, (int)o->f.vk, o->mode, (unsigned long long)o->wr_frame, (unsigned long long)o->wr_prev, (const void *)o->mem); }
            return 1;
        }
    return 0;
}
// The other half: a slot written with the null view because no image of its storage and shape existed yet (the game registers the texture it samples before the pass that
// draws the storage, in the same submission) is named when one is made: vka_tex_get notes the new image's storage (g_np_ready), and the next draw that binds the pool
// (vka_draw.c sets_push) writes those slots first (vka_tex_null_flush), as a draw's own binding writes a slot's first image (id_view). The IDs wait in g_np (under g_tmu)
// until named, registered again or dropped at the next submission's start (the null view's pool read then asks for the image as before, "Texture pool reads")
enum { NP_MAX = 4096 };
static int g_np[NP_MAX], g_nnp; static _Atomic int g_np_ready; static uint64_t g_np_named;
static void null_pend_add(int id) { if (g_nnp < NP_MAX && VKA_ENV("DM_VK_POOL_SHARE", 1)) g_np[g_nnp++] = id; }
static void null_pend_note(const uint8_t *mem) {   // a new image of storage mem was made (caller holds g_tmu)
    for (int k = 0; k < g_nnp; k++) { int id = g_np[k]; if (id > 0 && id < g_ntreg && g_treg[id].t.mem == mem) { atomic_store_explicit(&g_np_ready, 1, memory_order_release); return; } }
}
static void write_tex(int id, VkCommandBuffer cb, VkWriteDescriptorSet *w, VkDescriptorImageInfo *ii, uint64_t *serial);
static vkps g_sv[3];
static int slot_put_locked(int b, int id, VkImageView v, uint64_t serial, int why);
void vka_tex_null_flush(VkCommandBuffer cb) {   // the recording thread, before a draw or dispatch binds the pool; no lock held
    if (!atomic_load_explicit(&g_np_ready, memory_order_acquire) || !cb) return;
    atomic_store_explicit(&g_np_ready, 0, memory_order_relaxed);
    pthread_mutex_lock(&g_tmu);
    if (!g_set || !g_pfb_st) { pthread_mutex_unlock(&g_tmu); return; }
    for (int k = 0; k < g_nnp;) {
        int id = g_np[k];
        if (id <= 0 || id >= g_ntreg || !(g_pfb_st[id] & PFB_NULL) || g_treg[id].img || (uint32_t)id >= g_ntex_slots) { g_np[k] = g_np[--g_nnp]; continue; }
        if (!storage_has_image(&g_treg[id])) { k++; continue; }
        g_np[k] = g_np[--g_nnp];
        VkWriteDescriptorSet w; VkDescriptorImageInfo ii; uint64_t ser = 0;
        write_tex(id, cb, &w, &ii, &ser);   // (lets g_tmu go while it takes the image: g_np may change meanwhile, k is checked again below)
        if (ii.imageView && ser && slot_put_locked(0, id, ii.imageView, ser, 2)) {
            g_np_named++;
            pthread_mutex_unlock(&g_tmu); w.pImageInfo = &ii; vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL); pthread_mutex_lock(&g_tmu);
        }
        if (k > g_nnp) k = g_nnp;
    }
    pthread_mutex_unlock(&g_tmu);
}
// Images picked at run time: a compute shader that takes its image handle from a storage buffer (DMSH_VK_KIND_IMG_POOL; 161 of The Witcher 3's on the Switch 2) writes slot ID
// of the image table, and nothing tells the host which. A slot whose image is not made holds the null view, and what is written there is lost. From the first such shader on,
// the registered images (nvnTexturePoolRegisterImage: textures shaders write) are made when their slot is written, and those registered since the last
// submission's start before the dispatch. A graphics stage cannot make one inside its pass: it gets them at the next submission's start.
// A game with dynamic resolution registers an image of each size: past DM_VK_IMG_POOL_MB (live, default 768) only an image whose ID stands in the first 64 KiB of a storage
// buffer the dispatch reads is made (vka_tex_img_pool_words); a handle the host cannot find there writes the null view
void vka_tex_img_pool_use(VkCommandBuffer cb) {   // the recording thread, no lock held
    if (g_img_pool && (!cb || !atomic_load_explicit(&g_img_pool_new, memory_order_acquire))) return;
    pthread_mutex_lock(&g_tmu);
    if (!g_set || !g_nimg_slots) { pthread_mutex_unlock(&g_tmu); VRED_ONCE("a shader picks its images at run time and there is no image table: what it writes is lost"); return; }
    if (!g_img_pool) {
        int n = 0; g_img_pool = 1;
        for (int id = 1; id < g_ntreg; id++) if (g_treg[id].img && g_treg[id].t.serial) { n++; dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); }
        VLOGQ(pool, "a shader picks its images at run time: the %d registered images are made for the image table", n);
    }
    if (cb) {
        atomic_store_explicit(&g_img_pool_new, 0, memory_order_relaxed);
        for (int k = 0; k < g_ntd;) {
            int id = g_tdirty[k];
            if (!g_treg[id].img || (uint32_t)id >= g_nimg_slots) { k++; continue; }   // (the next prepare writes it, or reports an ID past the table)
            g_tdirty[k] = g_tdirty[--g_ntd]; g_tdflag[id] = 0;
            VkWriteDescriptorSet w; VkDescriptorImageInfo ii; uint64_t ser = 0;
            write_tex(id, cb, &w, &ii, &ser);   // (lets g_tmu go while it makes the image)
            if (!slot_put_locked((int)w.dstBinding, id, ii.imageView, ser, 2)) continue;
            pthread_mutex_unlock(&g_tmu); w.pImageInfo = &ii; vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL); pthread_mutex_lock(&g_tmu);
        }
    }
    pthread_mutex_unlock(&g_tmu);
}
int vka_tex_img_pool_left(void) { return g_img_left; }
void vka_tex_img_pool_words(VkCommandBuffer cb, const uint32_t *wd, size_t n) {   // the recording thread, before the dispatch; no lock held
    pthread_mutex_lock(&g_tmu);
    for (size_t i = 0; i < n && g_set; i++) {
        uint32_t id = wd[i];   // (an image handle is the ID alone: no sampler above it)
        if (!id || id >= (uint32_t)g_ntreg || id >= g_nimg_slots || !g_treg[id].img || !g_treg[id].t.serial || vkps_serial(&g_sv[2], id)) continue;
        VkWriteDescriptorSet w; VkDescriptorImageInfo ii; uint64_t ser = 0;
        g_img_want = 1; write_tex((int)id, cb, &w, &ii, &ser); g_img_want = 0;
        if (!slot_put_locked((int)w.dstBinding, (int)id, ii.imageView, ser, 2)) continue;
        pthread_mutex_unlock(&g_tmu); w.pImageInfo = &ii; vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL); pthread_mutex_lock(&g_tmu);
    }
    pthread_mutex_unlock(&g_tmu);
}
// Handle tables (DM_VK_POOL_HANDLES, live, default 1): a compute shader that reads the pool at IDs it loads from a uniform buffer (a table of handles: texture ID in the low
// 20 bits, sampler ID above) reads 0 through every slot still holding the null view, and the pool-read feedback makes those images only after the dispatch ran. A pass that
// runs once (Kirby Air Riders bakes each menu's vertex lighting with compute dc18 in one frame, its light textures read through the pool: 2D arrays the bake reads nowhere
// else) keeps that 0 for good. Before such a dispatch, the words of its uniform buffers that name a registered sampled texture with a registered sampler and a null slot get
// their image made and their slot written now (update-after-bind), as vka_tex_null_flush does. A word that only looks like a handle makes an image the game also registered
// The same for handles a shader of any stage loads from a storage buffer (NVN2 bindless: The Witcher 3 keeps each pass's texture handles there), from the exact words its module
// reads (vka_spv_img_pool_src, tex_at). The Witcher 3 bakes its light probes' distances once, on the frame their stored surfaces are first read: zeros stayed for good, and the
// NaN they made spread through its reflections (each frame blends into the last). A texture that got no image is asked for again after HP_RETRY frames, not at every draw (a try ends
// the open pass). Handles the GPU writes in the same submission stay unknown here (gw_overlay clears them): the pool-read feedback still makes those images after the first read
enum { HP_RETRY = 30 };
static struct { uint32_t serial, frame; } g_hp_fail[1 << 20];   // by texture ID (20 bits), under g_tmu: the texture whose try gave no image, and when
static int hp_wanted(uint32_t w) {   // g_tmu held: word w names a registered texture whose slot holds the null view and that has no image
    uint32_t id = w & 0xFFFFFu, sid = w >> 20;
    if (!id || id >= (uint32_t)g_ntreg || id >= g_ntex_slots || sid >= (uint32_t)g_nsreg || sid >= g_nsamp_slots) return 0;
    if (!(g_pfb_st[id] & PFB_NULL) || g_treg[id].img || !g_treg[id].t.serial || !g_treg[id].t.mem) return 0;
    if (g_hp_fail[id].serial == (uint32_t)g_treg[id].t.serial && (uint32_t)vka_frame() - g_hp_fail[id].frame < HP_RETRY) return 0;
    return !treg_dead((int)id, &g_treg[id]);
}
int vka_tex_pool_missing(const uint64_t *addr, int n, uint32_t *words) {   // the recording thread, no lock held; n up to 48
    uint32_t wd[48][16]; uint64_t line[48], lo = UINT64_MAX, hi = 0; uint8_t of[48]; int nl = 0, m = 0;
    if (n > 48) n = 48;
    for (int i = 0; i < n; i++) {   // the cache lines the words are in
        uint64_t b = addr[i] & ~63ull; int k = 0; while (k < nl && line[k] != b) k++;
        if (k == nl) line[nl++] = b;
        of[i] = (uint8_t)k;
    }
    uint64_t nvn_sparse_resolve(uint64_t a, uint64_t n);   // a sparse virtual pool's address has no CPU mapping on Android: the physical memory behind it is read (as vka_draw.c cpu_read)
    for (int k = 0; k < nl; k++) { uint64_t ph = nvn_sparse_resolve(line[k], 64); if (ph) line[k] = ph; if (line[k] < lo) lo = line[k]; if (line[k] + 64 > hi) hi = line[k] + 64; }
    uint64_t done = vka_done();
    for (int k = 0; k < nl; k++) gw_base((uint8_t *)wd[k], line[k], 64, done);
    pthread_mutex_lock(&g_tmu);
    if (!g_set || !g_pfb_st) { pthread_mutex_unlock(&g_tmu); return 0; }
    int pend = 0; for (int i = 0; i < g_ngw && !pend; i++) pend = g_gw[i].lo < hi && g_gw[i].hi > lo && !(g_gw[i].fence && g_gw[i].fence <= done);
    for (int k = 0; pend && k < nl; k++) { uint64_t retry = UINT64_MAX; gw_overlay(line[k], 64, (uint8_t *)wd[k], done, &retry); }
    for (int i = 0; i < n; i++) {
        uint32_t w = wd[of[i]][(addr[i] & 63) / 4]; if (!hp_wanted(w)) continue;
        int k = 0; while (k < m && words[k] != w) k++;
        if (k == m) words[m++] = w;
    }
    pthread_mutex_unlock(&g_tmu);
    return m;
}
void vka_tex_handle_prefetch(VkCommandBuffer cb, const uint32_t *wd, size_t n) {   // the recording thread, before the dispatch; no lock held
    if (!cb || !n) return;
    pthread_mutex_lock(&g_tmu);
    if (!g_set || !g_pfb_st) { pthread_mutex_unlock(&g_tmu); return; }
    int made = 0; static uint64_t g_hp_made; static int nl;
    for (size_t i = 0; i < n && made < 256; i++) {
        uint32_t id = wd[i] & 0xFFFFFu, sid = wd[i] >> 20;
        if (!id || id >= (uint32_t)g_ntreg || id >= g_ntex_slots || sid >= (uint32_t)g_nsreg || sid >= g_nsamp_slots) continue;
        if (!(g_pfb_st[id] & PFB_NULL) || g_treg[id].img || !g_treg[id].t.serial || !g_treg[id].t.mem) continue;   // (no sampler check: the word may hold the ID alone, Kirby's bake ORs in the sampler from another word)
        if (treg_dead((int)id, &g_treg[id])) continue;
        g_pfb_st[id] |= PFB_WANT;
        VkWriteDescriptorSet w; VkDescriptorImageInfo ii; uint64_t ser = 0; uint32_t tried = (uint32_t)g_treg[id].t.serial;
        write_tex((int)id, cb, &w, &ii, &ser);   // (lets g_tmu go while it makes the image: the ID may name another texture afterwards)
        if (ii.imageView && ser && slot_put_locked(0, (int)id, ii.imageView, ser, 2)) {
            made++; g_hp_made++;
            if (nl < 16) { nl++; VLOGQ(pool, "handle table: texture ID %u serial %llu %ux%ux%u format %#x made before a shader reads it through the pool (%llu so far; DM_VK_POOL_HANDLES=0 off)",
                                      id, (unsigned long long)ser, g_treg[id].t.d.width, g_treg[id].t.d.height, g_treg[id].t.d.depth, g_treg[id].t.d.format, (unsigned long long)g_hp_made); }
            pthread_mutex_unlock(&g_tmu); w.pImageInfo = &ii; vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL); pthread_mutex_lock(&g_tmu);
        } else if (id < sizeof g_hp_fail / sizeof *g_hp_fail) { g_hp_fail[id].serial = tried; g_hp_fail[id].frame = (uint32_t)vka_frame(); }
    }
    pthread_mutex_unlock(&g_tmu);
}
// Ocarina's baked lighting uses single-mip BC5 maps and three-layer BC6H/BC7 arrays of varying sizes.
// Prepare them when writing sampled pool slots so indirect reads have an image on the first use.
static int oot_light_atlas(const treg_ent *e) {
    const nvn_texdesc *d = &e->t.d;
    if (e->img || !e->t.mem || (d->flags && d->flags != NVN_TEXTURE_FLAGS_IMAGE) || d->levels != 1 || d->samples > 1) return 0;
    if (d->format == NVN_FORMAT_RGTC2_UNORM && d->target == NVN_TEXTURE_TARGET_2D && d->depth == 1)
        return 1;
    return d->target == NVN_TEXTURE_TARGET_2D_ARRAY && d->depth == 3 &&
           (d->format == NVN_FORMAT_BPTC_UFLOAT || d->format == NVN_FORMAT_BPTC_UNORM);
}
// The null view of a pool slot whose ID has no image (evicted, not made yet, its pool finalized, or no view of it can be made): a 1x1 zero image of the registration's
// shape and numeric class (vka_draw.c placeholder), so that the slot reads zeros. It was a view handle never made (VK_NULL_HANDLE), which the flush at the end of
// vka_tex_prepare does not write (a null view in vkUpdateDescriptorSets crashes Qualcomm's driver, vka_draw.c set_no_nulls): an evicted image's slot kept naming its
// destroyed view, and the next pool read of that ID read freed memory (KGSL "premature free" page faults in Ocarina of Time with DM_VK_IMG_LIMIT_MB=512, 200 a run).
// VK_NULL_HANDLE (the slot is not written, as before) for the image table (binding 2: a shader may write a storage image, and the placeholders are shared zeros), and for
// shapes without a placeholder (multisampled; the first submission, before the placeholders are made)
static VkImageView null_view(const treg_ent *e) {
    VkImageView vka_placeholder_made(uint8_t dim, int storage);
    if (e->img) return VK_NULL_HANDLE;
    const view_t *v = e->has_v ? &e->v : NULL;
    int tgt = v && v->set_target ? v->target : e->t.d.target;
    uint32_t na = v && v->set_layers && v->nlayers ? v->nlayers : e->t.d.depth ? e->t.d.depth : 1;
    if (tgt == NVN_TEXTURE_TARGET_2D_MULTISAMPLE || tgt == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY) return VK_NULL_HANDLE;
    uint8_t dim;
    switch (view_type(tgt, na)) {
    case VK_IMAGE_VIEW_TYPE_3D: dim = 2; break;
    case VK_IMAGE_VIEW_TYPE_CUBE: dim = 3; break;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: dim = 3 | DMSH_VK_DIM_ARRAY; break;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: dim = 1 | DMSH_VK_DIM_ARRAY; break;
    default: dim = 1; break;
    }
    vka_fmt f;
    if (vka_fmt_of(v && v->set_format ? v->format : e->t.d.format, &f)) dim |= f.kind == 1 ? DMSH_VK_DIM_UINT : f.kind == 2 ? DMSH_VK_DIM_SINT : 0;
    return vka_placeholder_made(dim, 0);
}
static void write_tex(int id, VkCommandBuffer cb, VkWriteDescriptorSet *w, VkDescriptorImageInfo *ii, uint64_t *serial) {   // caller holds g_tmu; it is let go while the image is made. serial: the image's (0: the null view)
    treg_ent ent = g_treg[id], *e = &ent;
    if (e->img && VKA_ENV("DM_VK_IMG_UPGRADE", 1)) e->t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // an image registration is image intent (nvn_mtl.m image_prepare), with or without the texture's IMAGE flag
    // DM_VK_EAGER_TEX=1: the slot's image is made here (and uploaded) when it is not made yet. A texture a shader reads only through the pool (a bindless handle from a
    // record in a storage buffer, as agl / gsys lit materials read their lightmaps) has no other first use, and a slot written while its image is not made stays the null
    // view (reads 0) until something rewrites it (Ocarina of Time's lightmaps: black walls in Link's house). Default 0, only an image already made is named: making one for
    // every registered texture made an image of every texture the game holds in its pools, kept while the pool lives (vka_tex_prune_locked), on top of the pools themselves:
    // Ocarina of Time 6,000 images and 3.1-3.6 GiB of them in Link's house instead of 1,400 and 1.6 GiB, up to 4.5 GiB on a roam, and Android's low-memory killer closed it
    // (docs/reference/rendering.md "Textures read only through the pool were never made", issue #97). Open: make such a texture at its first read through the pool
    // A slot the GPU read through the pool while it held the null view (PFB_WANT, "Texture pool reads") is made here as a first use: the image the read asked for
    int want = g_pfb_st && (g_pfb_st[id] & PFB_WANT), eager = want || VKA_ENV("DM_VK_EAGER_TEX", 0);
    if (!eager && oot_atlas_prefetch() && oot_light_atlas(e)) eager = 1;
    if (want) g_pfb_st[id] &= (uint8_t)~PFB_WANT;
    // A texture object whose storage and shape a live image already holds (another texture object over the same storage drew it or uploaded it) reads that image now:
    // vka_tex_get takes the image without making one ("Texture objects over storage an image holds", docs/reference/rendering.md)
    if (!eager && storage_has_image(e)) eager = 1;
    int pool_img = g_img_pool && e->img && e->t.serial, fresh = pool_img && !map_get(e->t.serial);   // "Images picked at run time"
    if (pool_img && !eager) {
        if (!fresh || g_img_want || g_img_pool_b < (uint64_t)VKA_ENV("DM_VK_IMG_POOL_MB", 768) << 20) eager = 1;
        else if (!g_img_left) { g_img_left = 1; VLOGQ(pool, "image table: %.0f MiB of images made; further ones only when a handle in the shader's buffers names them", g_img_pool_b / 1048576.0); }
    }
    vka_img *im = NULL;
    if (eager) {
        pthread_mutex_unlock(&g_tmu);
        nvn_pool_use(1);
        g_first_sampled = !e->img;   // (a texture ID in the sampled table: a first use here is a sample, nvn2_sampled_content)
        im = treg_dead(id, e) ? NULL : tex_get(&e->t, cb, 1);   // (held as it is found: hold_view_locked)
        g_first_sampled = 0;
        nvn_pool_use(0);
        if (im && fresh) { pthread_mutex_lock(&g_tmu); g_img_pool_b += im->bytes; pthread_mutex_unlock(&g_tmu); }
    } else {
        smap_ent *se = e->t.serial ? map_get(e->t.serial) : NULL;
        im = se ? se->im : NULL;
        if (im) hold_view_locked(im);
        pthread_mutex_unlock(&g_tmu);
    }
    // (img_storage_upgrade runs without nvn_pool_use: it copies image to image and never reads the storage)
    if (im && e->img && im->m.z) { pthread_mutex_lock(&g_tmu); img_own(im, cb); pthread_mutex_unlock(&g_tmu); }   // (shaders write it: memory of its own first)
    if (im && e->img && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { pthread_mutex_lock(&g_tmu); img_storage_upgrade(im, cb, VK_FORMAT_UNDEFINED); pthread_mutex_unlock(&g_tmu); }
    if (im && e->img) { VkFormat need = img_view_learn(e, im); if (need) { pthread_mutex_lock(&g_tmu); img_storage_upgrade(im, cb, need); pthread_mutex_unlock(&g_tmu); } }
    VkImageView view = (im && !treg_dead(id, e)) ? view_of(e, im, -1, 0, VK_FORMAT_UNDEFINED, NULL) : VK_NULL_HANDLE;
    int null = !view;
    if (null) view = null_view(e);
    *serial = !null && im ? im->serial : 0;
    pthread_mutex_lock(&g_tmu);
    if (im && !null && !e->img) im->pool_named = 1;
    if (g_pfb_st && !e->img) {   // (whether the slot holds the null view: a pool read of it asks for its image, pfb_hit)
        if (null) g_pfb_st[id] |= PFB_NULL; else g_pfb_st[id] &= (uint8_t)~PFB_NULL;
        if (null && e->t.mem && !treg_dead(id, e)) {
            null_pend_add(id);   // (named as soon as an image of its storage and shape is made: vka_tex_null_flush)
            // DM_VK_PFB_LOG also logs these writes (a quarter of its lines): why the slot got the null view
            static int nw; if (nw < VKA_ENV("DM_VK_PFB_LOG", 0) / 4) { nw++; vka_fmt f; int same = 0, lk; smap_ent *se = map_get(e->t.serial);
                if (vka_fmt_of(e->t.d.format, &f)) for (vka_img *o = live_first(e->t.mem, &lk); o && !same; o = live_next(o, e->t.mem, &lk)) if (same_shape(o, &e->t, &f, 1)) same = o->gpu_owned ? 2 : 1;
                VLOG("pfb log: frame %llu texture ID %d serial %llu format %#x %ux%u storage %p written with the null view (%s): its serial %s; a live image of its storage and shape %s",
                     (unsigned long long)vka_frame(), id, (unsigned long long)e->t.serial, e->t.d.format, e->t.d.width, e->t.d.height, (void *)e->t.mem, eager ? "eager" : "named only",
                     im ? "has an image" : se ? "was refused one" : "has none", same == 2 ? "exists (GPU-drawn)" : same ? "exists (from storage)" : "does not exist"); }
        }
        if (want && im) { g_pfb_made++; g_pfb_made_b += im->bytes; if (g_pfb_st[id] & PFB_MADE) g_pfb_again++; g_pfb_st[id] |= PFB_MADE; }   // (again: an ID whose image a read made before, evicted since)
    }
    if (idlog_id(id)) {
        const char *why = want ? "wanted by a pool read" : eager ? "eager" : "named only";
        if (null) VLOG("id log: frame %llu ID %d slot write: serial %llu, %s: the null view", (unsigned long long)vka_frame(), id, (unsigned long long)e->t.serial, why);
        else VLOG("id log: frame %llu ID %d slot write: serial %llu, %s: image serial %llu (first content mode %d, GPU-written %d)", (unsigned long long)vka_frame(), id,
                  (unsigned long long)e->t.serial, why, (unsigned long long)im->serial, im->mode, im->gpu_owned);
    }
    im_unhold_locked(im);
    if (im && e->img) { pthread_mutex_unlock(&g_tmu); vka_img_written(im, VKA_SUP_BIND); pthread_mutex_lock(&g_tmu); }   // an image registration: shaders write it (vka_tex_id_view)
    *ii = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e->img ? 2 : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                .descriptorType = e->img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii};
}

// ---------- What each slot of the pool tables holds ----------
// The pool tables (set 1: the sampled table, binding 0, and the image table, binding 2) are one update-after-bind set that every command buffer in flight reads.
// UPDATE_UNUSED_WHILE_PENDING lets a slot be written while command buffers are pending only when none of them uses it; a shader that reads texture ID i through the pool
// (a bindless handle from memory: GPU-driven materials) uses slot i, and the host cannot know which IDs a pending part reads. Until 2026-11-10 every direct binding of a
// texture (id_view, at each draw or dispatch that named it) wrote its slot with the view in that binding's shape and class: a compute pass that binds a texture as a
// storage image in another format, or a shader that samples it as another type, wrote another view into the slot than a draw before it, and back again at the next
// binding of the first kind, while the parts recorded before were already on the GPU reading that slot. With GPU waits on, Mario Kart World 1.8.0's frames alternate
// between queue 1's render parts and queue 6's compute parts up to six times, each handed to the queue as soon as it is recorded (the GPU idles, so it runs each part
// while the next one, of the other queue, is recorded and rewrites the slots the running one reads). Now a slot holds one view: the texture's own (its registration's
// type, format and range: what write_tex writes at a submission's start), written only when it changes (a first image, an image made again); a binding's own view goes
// only into that draw's descriptors. g_sv: the view each slot was last written with and its image's serial (under g_tmu; a recreated backing can reuse both the view handle and
// the guest serial). DM_VK_POOL_SLOT_BIND=1 (live) writes the binding's view as before
static vkps g_sv[3];   // bindings 0 (sampled) and 2 (images) (vka_poolslot.h)

// DM_VK_ATLAS_OBSERVE. Only values survive the snapshot, never a reference to
// an image, a view or guest storage. One row per owner serial, even for aliases.
typedef struct {
    uint64_t serial, bytes, pgen, stamp, first, read, draw;
    uint32_t format, id, ver, count[AO_EVENTS], path;
} atlas_image;
typedef struct {
    uint32_t id, ver[PFB_RING];
    uint64_t serial[PFB_RING];
} atlas_slot;
static struct {
    atlas_image *im;
    atlas_slot *slot;
    unsigned n, ns, cap, copies, changed, incomplete;
    uint64_t start, end, arrival, burst, made, capture[PFB_RING], skipped, hits, draw;
} g_ao;
static unsigned g_ao_load;

static int atlas_cmp(const void *a, const void *b) {
    uint64_t x = ((const atlas_image *)a)->serial, y = ((const atlas_image *)b)->serial;
    return (x > y) - (x < y);
}
static atlas_image *atlas_find(uint64_t serial) {
    if (!serial || !g_ao.n) return NULL;
    atlas_image key = {.serial = serial};
    return bsearch(&key, g_ao.im, g_ao.n, sizeof key, atlas_cmp);
}
static void atlas_note(atlas_image *a, int event, uint64_t ns) {
    if (ns >= g_ao.end) return;
    a->count[event]++;
    if (!a->first || ns < a->first) a->first = ns;
    if ((event == AO_POOL || event == AO_DIRECT) && (!a->read || ns < a->read)) {
        a->read = ns;
        a->path = event;
    }
}
static void atlas_event(uint64_t serial, int event) {
    if (event == AO_REGISTER) {
        smap_ent *e = map_get(serial);
        if (e && e->im) serial = e->im->serial;
    }
    atlas_image *a = atlas_find(serial);
    if (a) atlas_note(a, event, now_ns());
}
static int atlas_view(const vka_img *im, VkImageView view) {
    for (const view_ent *v = im->views; v; v = v->next) if (v->v == view) return 1;
    return 0;
}
void vka_atlas_draw(const vka_atlas_binding *bindings, unsigned n) {
    pthread_mutex_lock(&g_tmu);
    g_ao.draw++;
    for (unsigned i = 0; i < n && g_ao.n; i++) {
        const vka_atlas_binding *b = &bindings[i];
        const treg_ent *e = direct_texture(b->id);
        smap_ent *se = e ? map_get(e->t.serial) : NULL;
        vka_img *im = se ? se->im : NULL;
        // The game can re-register the ID between resolution and emission.
        // Only attribute the actual view written into this command.
        if (!im || !atlas_view(im, b->view)) {
            im = NULL;
            for (int j = 0; j < g_nlive; j++) if (atlas_view(g_live[j], b->view)) { im = g_live[j]; break; }
        }
        if (!im) { g_ao.incomplete = 1; continue; }
        atlas_image *a = atlas_find(im->serial);
        if (a && a->draw != g_ao.draw) { // one command can bind several views of the same image
            a->draw = g_ao.draw;
            atlas_note(a, AO_DIRECT, now_ns());
        }
    }
    pthread_mutex_unlock(&g_tmu);
}
// The game supplies no area ID. Mark first content of non-candidates, excluding
// moves and re-uploads. Also mark 64 MiB in case a small image precedes the burst.
static void atlas_arrival(const vka_img *im) {
    if (g_ao.burst || !im->bytes || atlas_find(im->serial)) return;
    uint64_t ns = now_ns();
    if (ns >= g_ao.end) return;
    if (!g_ao.arrival) g_ao.arrival = ns;
    g_ao.made += im->bytes;
    if (g_ao.made >= (64ull << 20)) g_ao.burst = ns;
}
static uint32_t atlas_ver(uint32_t id) {
    return g_tver ? atomic_load_explicit(&g_tver[id], memory_order_relaxed) : 0;
}
static void atlas_watch(uint32_t id) {
    if (g_ao.ns == g_ao.cap) {
        unsigned cap = g_ao.cap ? g_ao.cap * 2 : 64;
        atlas_slot *s = realloc(g_ao.slot, cap * sizeof *s);
        if (!s) { g_ao.incomplete = 1; return; }
        g_ao.slot = s;
        g_ao.cap = cap;
    }
    g_ao.slot[g_ao.ns++] = (atlas_slot){.id = id};
}
static void atlas_write(int binding, uint32_t id, uint64_t serial) {
    atlas_image *a = atlas_find(serial);
    if (!a) return;
    atlas_note(a, AO_WRITE, now_ns());
    if (binding) return;
    for (unsigned i = 0; i < g_ao.ns; i++) if (g_ao.slot[i].id == id) return;
    atlas_watch(id);
}
// Feedback bits name IDs, not serials. Preserve the descriptor at the copy,
// even when that ID is registered again before the fence retires. A rewrite
// while pending can still make attribution ambiguous (update after bind).
static void atlas_capture(unsigned k) {
    uint64_t ns = now_ns();
    if (ns >= g_ao.end) return;
    g_ao.capture[k] = ns;
    for (unsigned i = 0; i < g_ao.ns; i++) {
        atlas_slot *s = &g_ao.slot[i];
        s->serial[k] = vkps_serial(&g_sv[0], s->id);
        s->ver[k] = atlas_ver(s->id);
    }
}
static void atlas_feedback(unsigned k, const uint32_t *bits) {
    uint64_t ns = g_ao.capture[k];
    if (!ns) return;   // copy from before the load
    g_ao.capture[k] = 0;
    g_ao.copies++;
    for (uint32_t j = 0; j < g_pfb_r[k].n / 4; j++) g_ao.hits += __builtin_popcount(bits[j]);
    for (unsigned i = 0; i < g_ao.ns; i++) {
        atlas_slot *s = &g_ao.slot[i];
        if (s->id / 32 >= g_pfb_r[k].n / 4 || !(bits[s->id / 32] & (1u << (s->id % 32)))) continue;
        if (s->serial[k] != vkps_serial(&g_sv[0], s->id) || s->ver[k] != atlas_ver(s->id)) g_ao.changed++;
        atlas_image *a = atlas_find(s->serial[k]);
        if (a) atlas_note(a, AO_POOL, ns);
    }
}

static void atlas_at(char *buf, size_t n, uint64_t when, uint64_t bytes) {
    if (when) snprintf(buf, n, "%.2f MiB (%llu B) at +%.3f s", bytes / 1048576., (unsigned long long)bytes, (when - g_ao.start) / 1e9);
    else snprintf(buf, n, "n/a");
}
static void atlas_finish(void) {
    if (!g_ao.start) return;
    // Pick up already-completed copies without consuming them for the cache or waiting.
    unsigned pending = 0;
    for (unsigned k = 0; k < PFB_RING; k++) if (g_ao.capture[k]) {
        if (g_pfb_r[k].fence <= vka_done()) atlas_feedback(k, (const uint32_t *)(g_pfb_ring.ptr + (size_t)k * PFB_BYTES));
        else pending++;
    }
    uint64_t total = 0, again = 0, never = 0, arrival = 0, burst = 0, counts[AO_EVENTS] = {0};
    unsigned nr = 0, nw = 0, nu = 0;
    const atlas_image *first[8] = {0};
    for (unsigned i = 0; i < g_ao.n; i++) {
        atlas_image *a = &g_ao.im[i];
        total += a->bytes;
        for (int j = 0; j < AO_EVENTS; j++) counts[j] += a->count[j];
        if (a->count[AO_REGISTER] || a->count[AO_WRITE] || a->count[AO_UPLOAD]) nw++;
        if (!a->first) { nu++; never += a->bytes; }
        if (!a->first || a->first > g_ao.arrival) arrival += a->bytes;
        if (!a->first || a->first > g_ao.burst) burst += a->bytes;
        if (!a->read) continue;
        nr++; again += a->bytes;
        for (int j = 0; j < 8; j++) if (!first[j] || a->read < first[j]->read) {
            for (int l = 7; l > j; l--) first[l] = first[l-1];
            first[j] = a;
            break;
        }
    }
    char when[40] = "n/a", at[64], batch[64];
    if (nr) snprintf(when, sizeof when, "+%.3f s", (first[0]->read - g_ao.start) / 1e9);
    atlas_at(at, sizeof at, g_ao.arrival, arrival);
    atlas_at(batch, sizeof batch, g_ao.burst, burst);
    VLOG("[atlas-observe] load #%u: candidates %u (%.2f MiB); read again %u (%.2f MiB) first at %s; written/rebound %u; never touched %u (%.2f MiB); "
         "untouched at arrival %s, at 64 MiB %s; events pool/direct/register/write/upload %llu/%llu/%llu/%llu/%llu; feedback %d copies %u IDs %llu pending %u deferred %llu changed %u%s",
         g_ao_load, g_ao.n, total / 1048576., nr, again / 1048576., when, nw, nu, never / 1048576., at, batch,
         (unsigned long long)counts[0], (unsigned long long)counts[1], (unsigned long long)counts[2], (unsigned long long)counts[3], (unsigned long long)counts[4],
         atomic_load(&g_pfb), g_ao.copies, (unsigned long long)g_ao.hits, pending, (unsigned long long)(g_pfb_skip - g_ao.skipped),
         g_ao.changed, g_ao.incomplete || g_slots_incomplete ? " INCOMPLETE" : "");
    for (int i = 0; i < 8 && first[i]; i++) {
        const atlas_image *a = first[i];
        VLOG("[atlas-observe] load #%u serial %llu %.3f MiB format %#x read +%.3f s via %s, first touch +%.3f s, storage %llu stamp %llu slot %u gen %u",
             g_ao_load, (unsigned long long)a->serial, a->bytes / 1048576., a->format, (a->read - g_ao.start) / 1e9, a->path == AO_POOL ? "pool" : "direct",
             (a->first - g_ao.start) / 1e9, (unsigned long long)a->pgen, (unsigned long long)a->stamp, a->id, a->ver);
    }
    atomic_store(&vka_atlas_active, 0);
    free(g_ao.im);
    free(g_ao.slot);
    memset(&g_ao, 0, sizeof g_ao);
}
void vka_atlas_report(void) {
    if (!vka_atlas_on()) return;
    pthread_mutex_lock(&g_tmu);
    atlas_finish();
    pthread_mutex_unlock(&g_tmu);
}
static void atlas_start(uint64_t since) {
    atlas_finish();
    if (++g_ao_load == 1) atexit(vka_atlas_report);
    g_ao.start = now_ns();
    g_ao.end = g_ao.start + 120000000000ull;
    g_ao.skipped = g_pfb_skip;
    unsigned cap = 0;
    // The working-set fall precedes the detector's rising edge. last_frame
    // includes preparations as well as actual uses, so err toward exclusion.
    for (int id = 1; id < g_ntreg && (uint32_t)id < g_sv[0].n; id++) {
        const treg_ent *te = &g_treg[id];
        uint64_t serial = vkps_serial(&g_sv[0], id);
        if (!serial || !te->t.serial || te->img) continue;
        smap_ent *se = map_get(te->t.serial);
        vka_img *im = se ? se->im : NULL;
        if (!im || !im->inited || serial != im->serial || im->last_frame >= since || im->pfb_frame >= since || !im->bytes ||
            !im->from_mem || (im->mode != ST_TRACK && im->mode != ST_FILL) || im->gpu_owned || im->wr_frame ||
            im->block_source || im->wt || im->is_video || im->par || im->nkids || im->holds || im->pdead || !im->mem ||
            (te->t.pool && te->pgen && nvn_pool_live(te->t.pool, NULL, NULL) != te->pgen) ||
            (im->pool && im->pgen && nvn_pool_live(im->pool, NULL, NULL) != im->pgen) || probe_gpu((uintptr_t)im->mem, im->L.size)) continue;
        if (!atlas_view(im, (VkImageView)g_sv[0].e[id].v)) { g_ao.incomplete = 1; continue; }
        if (g_ao.n == cap) {
            cap = cap ? cap * 2 : 64;
            atlas_image *a = realloc(g_ao.im, cap * sizeof *a);
            if (!a) { g_ao.incomplete = 1; break; }
            g_ao.im = a;
        }
        g_ao.im[g_ao.n++] = (atlas_image){.serial = serial, .bytes = im->bytes, .format = im->d.format, .pgen = im->pgen, .stamp = im->stamp,
                                          .id = id, .ver = atlas_ver(id)};
    }
    if (g_ao.n) {
        qsort(g_ao.im, g_ao.n, sizeof *g_ao.im, atlas_cmp);
        unsigned n = 1;
        for (unsigned i = 1; i < g_ao.n; i++) if (g_ao.im[i].serial != g_ao.im[n-1].serial) g_ao.im[n++] = g_ao.im[i];
        g_ao.n = n;
        // Include alias descriptors even if their registrations have already changed.
        for (uint32_t id = 1; id < g_sv[0].n; id++) if (atlas_find(vkps_serial(&g_sv[0], id))) atlas_watch(id);
    }
    atomic_store(&vka_atlas_active, 1);
}

// pool_named remembers even a slot since rewritten. Exclude every image a slot still holds, including
// delayed swaps whose registration already names something else. Only single-serial images can compete.
static void rc_slots(void) {
    for (int i = 0; i < g_nlive; i++) g_live[i]->rc_named = 0;
    for (int b = 0; b <= 2; b += 2) for (uint32_t id = 1; id < g_sv[b].n; id++) {
        uint64_t serial = vkps_serial(&g_sv[b], id);
        smap_ent *e = serial ? map_get(serial) : NULL;
        if (e && e->im) e->im->rc_named = 1;
    }
}
static uint64_t g_slot_bindw;   // slots written with a binding's own view (DM_VK_POOL_SLOT_BIND=1)
void vka_tex_slot_counts(uint64_t *writes, uint64_t *changes) { pthread_mutex_lock(&g_tmu); *writes = g_sv[0].writes + g_sv[2].writes; *changes = g_sv[0].changes + g_sv[2].changes; pthread_mutex_unlock(&g_tmu); }
// Slot id of binding b will hold v: 1 = write it (another view than it holds, or not known yet), 0 = it holds v already. why: 1 a binding, 2 a submission's start
static int slot_put_locked(int b, int id, VkImageView v, uint64_t serial, int why) {
    if (b < 0 || b > 2 || id <= 0) return v != VK_NULL_HANDLE;
    const void *old = NULL;
    if (!v) {
        // write_tex marked the sampled slot empty. A skipped update would leave its previous view
        // visible after destruction. Some drivers cannot handle null descriptor updates (set_no_nulls).
        if (b != 0 || why != 2 || !pool_clear_null() || !vkps_clear(&g_sv[b], (uint32_t)id, &old)) return 0;
    } else if (!vkps_put(&g_sv[b], (uint32_t)id, (const void *)v, serial, &old)) return 0;
    if ((uint32_t)id >= g_sv[b].n) g_slots_incomplete = 1;   // vkps_put could not record this descriptor
    if (vka_atlas_on()) atlas_write(b, id, serial);
    if (old) vka_qtrace(QT_SLOT, (uint64_t)why, 0, (uint64_t)(uintptr_t)old, (uint32_t)b, (uint32_t)id, 0, 0, (const volatile void *)v);
    return 1;
}
static void move_slot(int b, uint32_t id, VkImageView view, uint64_t serial) {
    VkDescriptorImageInfo di = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = (uint32_t)b, .dstArrayElement = id, .descriptorCount = 1,
                               .descriptorType = b ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &di};
    slot_put_locked(b, (int)id, view, serial, 2);
    vk.vkUpdateDescriptorSets(V.dev, 1, &wr, 0, NULL);
}
// Index each pool table once per ordinary pass, under g_tmu. Up to 64 KiB of
// bucket heads per binding, then one link per slot. Zero is never a slot.
// -1: ambiguous or unknown, 0: unused, 1: named (rewrite if given a replacement).
static int drain_view(drain_slots *slots, uint64_t serial, VkImageView old, VkImageView replacement) {
    if (!g_set) return 0;
    if (slots->failed) return -1;
    int named = 0;
    for (int b = 0; b <= 2; b += 2) {
        uint32_t n = g_sv[b].n;
        if (!n) continue;
        uint32_t heads = n < 16384 ? n : 16384;   // both powers of two
        uint32_t *links = slots->links[b];
        if (!links) {
            links = slots->links[b] = calloc(heads + (size_t)n, sizeof *links);
            if (!links) { slots->failed = 1; return -1; }
            for (uint32_t id = 1; id < n; id++) if (g_sv[b].e[id].v) {
                size_t h = vksm_hslot((uintptr_t)g_sv[b].e[id].v, heads);
                links[heads + id] = links[h]; links[h] = id;
            }
        }
        for (uint32_t id = links[vksm_hslot((uintptr_t)old, heads)]; id; id = links[heads + id]) {
            vkps_ent slot = g_sv[b].e[id];
            if (slot.v != (const void *)old) continue;
            if (slot.serial != serial) return -1;
            named = 1;
            if (replacement) move_slot(b, id, replacement, serial);
        }
    }
    return named;
}
// Check the actual slots during reservation (n == NULL), then replace their
// views in the same list order. A different serial with the same handle can
// mean revival or handle reuse. Leave that block alone in either case. Under
// g_tmu no other writer can change a slot between these two passes.
static int move_slots(const vka_img *im, const vka_img *n, load_budget *idle) {
    if (!im->views || !g_set) return 1;
    // Reserve visits for both validation and replacement. Charge all slots of this serial as potential writes.
    // A matching serial alone is conservative. A foreign serial naming this image's view still vetoes the move.
    if (idle && !vktl_pack_visits(&idle->visits, g_sv[0].n, g_sv[2].n)) return 0;
    for (int b = 0; b <= 2; b += 2) for (uint32_t id = 1; id < g_sv[b].n; id++) {
        vkps_ent slot = g_sv[b].e[id];
        if (!slot.v) continue;
        if (!n && slot.serial == im->serial) {
            if (idle && !idle->writes) return 0;
            if (idle) idle->writes--;
            continue;
        }
        if (n && slot.serial != im->serial) continue;
        view_ent *v = im->views, *w = n ? n->views : NULL;
        while (v && (const void *)v->v != slot.v) { v = v->next; if (w) w = w->next; }
        if (!v) continue;
        if (!n) return 0;
        move_slot(b, id, w->v, slot.serial);
    }
    return 1;
}
// DM_VK_POOL_HANDLES_LOG=<lines> (live) with DM_VK_BIND_LOG=<compute key>: each dispatch of that shader logs the handles of its uniform buffers that name a registered
// texture and sampler, and what the texture ID's pool slot names at record time (a diagnostic: which image a pass that reads the pool reads)
void vka_tex_handle_log(const uint32_t *wd, size_t n, uint64_t key, int buf) {
    pthread_mutex_lock(&g_tmu);
    static int nl; uint64_t fr = vka_frame(), done = vka_done();
    for (size_t i = 0; i < n && g_set && nl < VKA_ENV("DM_VK_POOL_HANDLES_LOG", 0); i++) {
        uint32_t id = wd[i] & 0xFFFFFu, sid = wd[i] >> 20;
        // (the word may hold the texture ID alone: Kirby's bake ORs in the sampler from another word)
        if (!id || id >= (uint32_t)g_ntreg || id >= g_ntex_slots || sid >= (uint32_t)g_nsreg || sid >= g_nsamp_slots) continue;
        const treg_ent *e = &g_treg[id]; if (e->img || !e->t.serial || !e->t.mem) continue;
        uint64_t ss = vkps_serial(&g_sv[0], id); smap_ent *se = map_get(e->t.serial); vka_img *own = se ? se->im : NULL;
        vka_img *si = NULL; smap_ent *ses = ss ? map_get(ss) : NULL; if (ses) si = ses->im;
        int zomb = 0; for (int z = 0; !si && ss && z < g_nzomb; z++) if (g_zomb[z].im->serial == ss && !g_zomb[z].swapped) { si = g_zomb[z].im; zomb = 1; }
        if (!si && own && own->serial == ss) si = own;
        nl++;
        VLOG("handle log: frame %llu %016llx b%d word %zu: ID %u sampler %u texture serial %llu format %#x %ux%ux%u levels %u storage %p pool %s | own image %llu | slot image %llu %s%s mode %d gpu %d drawn %llu first fence %llu (done %llu) %ux%u layers %u",
             (unsigned long long)fr, (unsigned long long)key, buf, i, id, sid, (unsigned long long)e->t.serial, e->t.d.format, e->t.d.width, e->t.d.height, e->t.d.depth, e->t.d.levels, (void *)e->t.mem,
             treg_dead((int)id, e) ? "dead" : "live", (unsigned long long)(own ? own->serial : 0), (unsigned long long)ss,
             !ss ? "(null view)" : !si ? "(GONE: not in the maps)" : zomb ? "(zombie)" : "", g_pfb_st && (g_pfb_st[id] & PFB_NULL) ? " pfb-null" : "",
             si ? si->mode : -1, si ? si->gpu_owned : -1, (unsigned long long)(si ? si->wr_frame : 0), (unsigned long long)(si ? si->first_fence : 0), (unsigned long long)done,
             si ? si->w : 0, si ? si->h : 0, si ? si->layers : 0);
    }
    pthread_mutex_unlock(&g_tmu);
}
// A slot that names an image and gets another one whose first content is not on the GPU yet (DM_VK_POOL_SWAP_LATE, live, default 1, 0 = written at once as before 0.3.45-aw28; docs/reference/rendering.md "A texture
// ID registered again reads black for a frame"). Every part handed to the GPU reads the pool set when it runs, not when it was recorded, so a part recorded before the
// one that holds the new image's first content samples the new image before that content: what the texture lights is black for that frame (Ocarina of Time moves its
// baked-lighting atlases to new storage and registers them again under the same texture IDs, twice four frames apart; it submits six parts a frame and the GPU runs
// up to two frames behind the recording). On NVN the registration is safe at once, because the new texture's storage holds its texels already. So
// the prepare leaves such a slot on the image it names (kept alive: zomb_keep_locked) and marks the ID dirty again at every prepare until the parts before the new
// image's first content are done, then writes it. Nothing waits; after LATE_FRAMES frames it is written anyway. Until then the part being recorded samples the old
// image too: the same texels when the game moved a texture, the ID's previous texture for those frames when it gave the ID to another one.
// g_late: the texture IDs put off: the slot's image (old), the new one, the frame it was first put off and the prepare that last looked. Caller holds g_tmu.
// 0 = write the slot now, 1 = put off (the caller marks the ID dirty again), 2 = put off earlier in this same prepare. The slot write at a draw's own binding
// (vka_tex_id_view) is not put off. ponytail: 64 IDs at a time, more are written at once; raise it if a game moves more textures in one frame
static struct { int id; uint64_t old, ser, frame, prep; } g_late[64]; static int g_nlate; static uint64_t g_late_n, g_late_gaveup, g_prep_n, g_late_other;
static int slot_late_locked(int id, uint64_t serial, VkImageView v) {
    int k = 0; while (k < g_nlate && g_late[k].id != id) k++;
    if (k < g_nlate && g_late[k].prep == g_prep_n) return 2;
    uint64_t old = vkps_serial(&g_sv[0], (uint32_t)id), done = vka_done(), fr = vka_frame();
    smap_ent *se = map_get(serial); vka_img *im = se ? se->im : NULL;
    int late = im && vkps_late(old, serial, im->first_fence, done), same = im && vkps_late_view(&g_sv[0], (uint32_t)id, (const void *)v, serial, im->swap_fence, done), on = VKA_ENV("DM_VK_POOL_SWAP_LATE", 1) != 0;
    late |= same;
    if (k < g_nlate) {   // put off at an earlier prepare
        if (g_late[k].ser != serial) { g_late[k].ser = serial; g_late[k].frame = fr; }   // (registered again meanwhile: the wait is for this image's content now)
        if (late && on && fr < g_late[k].frame + LATE_FRAMES) { g_late[k].prep = g_prep_n; return 1; }
        if (late) g_late_gaveup++;
        if (idlog_id(id)) VLOG("id log: frame %llu ID %d slot write: image serial %llu written now over serial %llu, put off since frame %llu: %s", (unsigned long long)fr, id, (unsigned long long)serial,
                               (unsigned long long)old, (unsigned long long)g_late[k].frame, late ? "the parts before its first content are still not done" : "the parts before its first content are done");
        g_late[k] = g_late[--g_nlate];
        return 0;
    }
    if (!late) return 0;
    // Only a texture the game moved: the slot's image has the new one's shape and format and its pool is live (DM_VK_POOL_SWAP_LATE_SAME, live, default 1). A texture
    // ID the game gave to another texture (a new scene's, often over a pool that was finalized) gets its new image at once: the old image is another texture, and a pass
    // that runs once in those frames keeps what it read for good. Kirby Air Riders gives the race's texture IDs to the Air Ride menu's light probes after a race and bakes
    // the menu's vertex lighting from them in one frame (compute dc18): the bake read the race's textures and the menu stayed over-lit, cyan or grey until a restart
    if (on && !same && VKA_ENV("DM_VK_POOL_SWAP_LATE_SAME", 1)) {
        vka_img *o = NULL; smap_ent *os = map_get(old); if (os) o = os->im;
        for (int z = 0; !o && z < g_nzomb; z++) if (g_zomb[z].im->serial == old && !g_zomb[z].swapped) o = g_zomb[z].im;
        // And among the live images: a texture ID registered again lets its old serial's map entry go at once while the image lives on (Ocarina of Time's baked-lighting
        // atlases, re-registered every 14-18 frames: the image goes two or three registrations later). Not found, the slot took the new image at once and the parts on the
        // GPU before its first content (held at a gate) sampled it unwritten: neon or missing ice in Zora's Domain. Only a pool-named image that is no level child: let go while the
        // write is put off, it stays as a zombie (zomb_keep_locked, zomb_poll_locked). The put-off still needs the same shape and a live pool (moved, below), as for an image
        // found in the map. DM_VK_POOL_SWAP_LATE_LIVE (live, default 1; 0 = map and zombies only, as before). Kirby Air Riders' race-to-menu (its menu lighting baked once from
        // pool reads) never reached this path on 2026-12-06: no differing-image late swap in boot plus three races, menus the same with 0 and 1; that shows the path did not run
        // there, not that it is safe where it does. ponytail: a scan of the live list, only for a late write
        int live_scan = VKA_ENV("DM_VK_POOL_SWAP_LATE_LIVE", 1);
        for (int i = 0; !o && live_scan && i < g_nlive; i++) if (g_live[i]->serial == old && g_live[i]->pool_named && !g_live[i]->par) o = g_live[i];
        int moved = o && o->d.format == im->d.format && o->d.target == im->d.target && o->d.width == im->d.width && o->d.height == im->d.height &&
                    o->d.depth == im->d.depth && o->d.levels == im->d.levels && !img_pool_dead(o);
        if (!moved) {
            uint64_t n = ++g_late_other;
            if (n <= 8 || !(n & (n - 1))) VLOGQ(pool, "pool slot %d: a new image (serial %llu, %ux%u format %#x) replaces serial %llu (%s): written at once, the ID went to another texture (%llu so far)",
                                               id, (unsigned long long)serial, im->w, im->h, im->d.format, (unsigned long long)old,
                                               !o ? "not found" : img_pool_dead(o) ? "its pool was finalized" : "another shape or format", (unsigned long long)n);
            if (idlog_id(id)) VLOG("id log: frame %llu ID %d slot write: image serial %llu replaces serial %llu (%s): written at once", (unsigned long long)vka_frame(), id, (unsigned long long)serial,
                                   (unsigned long long)old, !o ? "not found" : img_pool_dead(o) ? "its pool was finalized" : "another shape or format");
            return 0;
        }
    }
    on = on && g_nlate < 64;
    if (idlog_id(id)) VLOG("id log: frame %llu ID %d slot write: image serial %llu replaces serial %llu; its first content is in fence %llu and the newest fence done is %llu: the parts between read the slot before that content (%s)",
                           (unsigned long long)fr, id, (unsigned long long)serial, (unsigned long long)old, (unsigned long long)im->first_fence, (unsigned long long)done, on ? "put off until they are done" : "written at once");
    if (!on) return 0;
    g_late[g_nlate].id = id; g_late[g_nlate].old = old; g_late[g_nlate].ser = serial; g_late[g_nlate].frame = fr; g_late[g_nlate++].prep = g_prep_n;
    if (same) {
        static uint64_t ns; ns++;
        if (ns <= 4 || !(ns & (ns - 1))) VLOGQ(pool, "pool slot %d: serial %llu (%ux%u format %#x) has new levels, filled in fence %llu while the newest done is %llu: frame %llu, the slot keeps the old ones until the parts between are done (%llu so far)",
            id, (unsigned long long)serial, im->d.width, im->d.height, im->d.format, (unsigned long long)im->swap_fence, (unsigned long long)done, (unsigned long long)fr, (unsigned long long)ns);
        return 1;
    }
    uint64_t n = ++g_late_n;
    if (n <= 4 || !(n & (n - 1))) VLOGQ(pool, "pool slot %d: a new image (serial %llu, %ux%u format %#x) replaces the one it names (serial %llu) while fences %llu to %llu are not done: written once they are, so no part on the GPU samples it before its first content (%llu so far, %llu written after %d frames without that; %llu images kept past their release; DM_VK_POOL_SWAP_LATE=0 writes at once)",
                                       id, (unsigned long long)serial, im->w, im->h, im->d.format, (unsigned long long)old, (unsigned long long)(done + 1), (unsigned long long)(im->first_fence - 1), (unsigned long long)n, (unsigned long long)g_late_gaveup, LATE_FRAMES, (unsigned long long)g_zomb_n);
    return 1;
}
static int late_names(uint64_t serial) { for (int k = 0; k < g_nlate; k++) if (g_late[k].old == serial) return 1; return 0; }   // (img_movable; caller holds g_tmu)
// The images kept past their release (zomb_keep_locked) whose frames are over and whose slot no put-off write waits on: destroyed once the parts recorded so far are done
static void zomb_poll_locked(void) {
    uint64_t fr = vka_frame();
    for (int i = 0; i < g_nzomb;) {
        vka_img *im = g_zomb[i].im; int held = !g_zomb[i].swapped && fr < g_zomb[i].frame + ZOMB_FRAMES;
        for (int k = 0; k < g_nlate && !held; k++) held = g_late[k].old == im->serial;
        if (held) { i++; continue; }
        uint64_t f = vka_fence_last() + 1; if (f < im->last_fence) f = im->last_fence;
        vka_after(f, img_destroy, im);
        g_zomb[i] = g_zomb[--g_nzomb];
    }
}
// ---------- Per-draw lookups (vka_draw.c) ----------
// A shader's binding names the shape it samples (dim: SPIR-V Dim, array, multisample, sampled type): the view is made in that shape when the image allows it, else none
static int dim_view_type(uint8_t dim) {
    int a = (dim & DMSH_VK_DIM_ARRAY) != 0;
    switch (dim & DMSH_VK_DIM_MASK) {
    case 0: return a ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    case 1: return a ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    case 2: return VK_IMAGE_VIEW_TYPE_3D;
    case 3: return a ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    default: return -1;
    }
}
static VkImageView id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, vka_img **imo, VkFormat force, VkFormat *actual, vksm_stamp *stamp);
VkImageView vka_tex_id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return id_view(id, cb, dim, storage, NULL, VK_FORMAT_UNDEFINED, NULL, NULL);
}
static int in_fb_image(VkImage img) {
    if (V.replay_hot) {
        if (!g_nfb) return 0;
        if (g_nfb == 1) return g_fb_im[0] == img;
        if (!(g_fb_bits & fb_bit(img))) return 0;
    }
    for (int i = 0; i < g_nfb; i++) if (g_fb_im[i] == img) return 1;
    return 0;
}
static int in_fb(const vka_img *im) { return g_nfb && im && in_fb_image(im->img); }
// Texture ID id stands for an image the open pass draws into (any level): 1 = colour attachment, 2 = depth / stencil attachment, 0 = neither. A draw sampling it after a
// game barrier inside the pass (or sampling depth after SetRenderTargets continued the pass) needs the pass ended first (vka_draw.c). An ID whose image is not made yet is
// not one (the pass's attachments were made when it opened; make_images ends the pass for a new one anyway)
int vka_tex_id_in_pass(int id) {
    if (!g_nfb || id <= 0) return 0;
    pthread_mutex_lock(&g_tmu);
    int r = 0;
    const treg_ent *te = direct_texture(id);
    if (te && te->t.serial) { smap_ent *e = map_get(te->t.serial); if (e && e->im && in_fb(e->im)) r = e->im->f.kind >= 3 ? 2 : 1; }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
typedef struct { int id; uint8_t dim, bucket; uint32_t ver, gen; vka_img *im; VkImageView v; VkFormat fmt; uint32_t epoch; } vmemo;
static vmemo g_vm[8192]; static struct { int id; uint32_t ver; VkSampler s; } g_sm[2048];
static inline vmemo *vm_slot(int id, uint8_t dim) {
    if (V.replay_hot) return &g_vm[((unsigned)id * 2654435761u ^ (unsigned)dim * 40503u) & 8191];
    return &g_vm[((unsigned)id * 7u + dim) & 2047];
}
static inline int vm_current(const vmemo *m, int id, uint8_t dim) {
    return m->id == id && m->dim == dim && g_tver && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire)
        && m->gen == atomic_load_explicit(&g_tgen, memory_order_acquire) && (!V.scoped_map || vksm_stamp_valid(g_map_epochs, (vksm_stamp){m->bucket, m->epoch}));
}
static inline int vm_hit(const vmemo *m, int id, uint8_t dim) { return vm_current(m, id, dim) && !in_fb(m->im); }
int vka_tex_id_in_pass_rec(int id, uint8_t dim) {
    if (!g_nfb || id <= 0) return 0;
    if (id < (1 << 20) && VKA_ENV("DM_VK_TEX_MEMO", 1)) {
        const vmemo *m = vm_slot(id, dim);
        if (vm_current(m, id, dim) && m->im)
            return in_fb(m->im) ? (m->im->f.kind >= 3 ? 2 : 1) : 0;
    }
    return vka_tex_id_in_pass(id);
}
// vka_tex_id_view for the recording thread (one thread at a time: the replay worker, or the submitting thread inline), with the memo; storage images take the full path
static VkImageView id_view_rec(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkFormat *actual) {
    if (storage || id <= 0 || id >= (1 << 20) || !VKA_ENV("DM_VK_TEX_MEMO", 1)) return id_view(id, cb, dim, storage, NULL, VK_FORMAT_UNDEFINED, actual, NULL);
    vmemo *m = vm_slot(id, dim);
    if (vm_hit(m, id, dim) && (!actual || m->fmt != VK_FORMAT_UNDEFINED)) {
        if (m->im) { m->im->last_frame = vka_frame(); m->im->last_fence = vka_fence_last(); gpu_read(m->im, m->im->last_frame, 0); if (vka_grid_enabled) grid_bound(m->im); }
        if (actual) *actual = m->fmt;
        return m->v;
    }
    uint32_t gen = atomic_load_explicit(&g_tgen, memory_order_acquire), ver = g_tver ? atomic_load_explicit(&g_tver[id], memory_order_acquire) : 0;
    vksm_stamp stamp;
    vka_img *im = NULL; VkImageView v = id_view(id, cb, dim, 0, &im, VK_FORMAT_UNDEFINED, actual, V.scoped_map ? &stamp : NULL);
    if (im) { im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); }
    if (v && im && g_tver && !in_fb(im)) {
        m->id = id; m->dim = dim; m->ver = ver; m->gen = gen;
        m->im = im; m->v = v; m->fmt = actual ? *actual : VK_FORMAT_UNDEFINED;
        if (V.scoped_map) { m->bucket = stamp.bucket; m->epoch = stamp.value; }
    }
    return v;
}
VkImageView vka_tex_id_view_rec(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return id_view_rec(id, cb, dim, storage, NULL);
}
VkImageView vka_tex_output_view(int id, VkCommandBuffer cb, uint8_t dim, vka_img **out) {
    return id_view(id, cb, dim, VKA_VIEW_STORAGE, out, VK_FORMAT_UNDEFINED, NULL, NULL);
}
VkImageView vka_tex_sampled_view_rec(int id, VkCommandBuffer cb, uint8_t dim, VkFormat *fmt) {
    VkImageView v = id_view_rec(id, cb, dim, 0, fmt);
    if (!v) *fmt = VK_FORMAT_UNDEFINED;
    return v;
}
static int tex_id_pending(int id, uint8_t dim);
int vka_tex_id_pending_rec(int id, uint8_t dim) {   // 0 at once when the memo holds the ID (its image was made)
    if (id > 0 && id < (1 << 20) && VKA_ENV("DM_VK_TEX_MEMO", 1) && vm_hit(vm_slot(id, dim), id, dim)) return 0;
    return tex_id_pending(id, dim);
}
VkSampler vka_samp_id_rec(int id) {
    if (id <= 0 || id >= 4096 * 4 || !g_sver || !VKA_ENV("DM_VK_TEX_MEMO", 1)) return vka_samp_id(id);
    uint32_t ver = atomic_load_explicit(&g_sver[id], memory_order_acquire);
    typeof(g_sm[0]) *m = &g_sm[id & (V.replay_hot ? 2047 : 511)];
    if (m->id == id && m->ver == ver && m->s) return m->s;
    VkSampler sp = vka_samp_id(id);
    m->id = id; m->ver = ver; m->s = sp;
    return sp;
}
VkSampler vka_samp_view_rec(int id, const VkFormat *formats, int n) {
    if (id <= 0 || (id >= SAMP_IDS && !vka_direct_pools)) return VK_NULL_HANDLE;
    VkFormat fmt = formats[0];
    static struct { int id; uint32_t ver; VkFormat fmt; VkSampler s; } memo[2048];
    typeof(memo[0]) *m = &memo[((unsigned)id + 31u * (unsigned)fmt) & (V.replay_hot ? 2047 : 511)];
    int use_memo = n == 1 && id < SAMP_IDS && g_sver && VKA_ENV("DM_VK_TEX_MEMO", 1);
    uint32_t ver = use_memo ? atomic_load_explicit(&g_sver[id], memory_order_acquire) : 0;
    if (use_memo && m->id == id && m->ver == ver && m->fmt == fmt && m->s) return m->s;
    pthread_mutex_lock(&g_tmu);
    VkSampler s = VK_NULL_HANDLE;
    const samp_par *entry = direct_sampler(id);
    if (entry) {
        samp_par p = *entry;
        int filtered = p.magf == NVN_MAG_FILTER_LINEAR || p.aniso > 1 ||
                       (p.minf != NVN_MIN_FILTER_NEAREST && p.minf != NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST);
        if (fmt != VK_FORMAT_UNDEFINED && filtered) {
            VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            if (V.minmax && (p.reduction == NVN_SAMPLER_REDUCTION_MIN || p.reduction == NVN_SAMPLER_REDUCTION_MAX))
                need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT;
            else if (p.cmp_mode == NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE) need = 0;
            for (int i = 0; need && i < n; i++) if (!(feats(formats[i]) & need)) {
                p.minf = p.minf >= NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST ? NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST : NVN_MIN_FILTER_NEAREST;
                p.magf = NVN_MAG_FILTER_NEAREST;
                p.aniso = 1;
                break;
            }
        }
        s = sampler_of(&p, 1);
    }
    pthread_mutex_unlock(&g_tmu);
    if (use_memo) *m = (typeof(*m)){id, ver, fmt, s};
    return s;
}
// The format of the same texel size and channel layout in numeric class cls (0 float / unorm, 1 uint, 2 sint) for a view that reads a texture as another class, else UNDEFINED
static VkFormat class_twin(VkFormat v, int cls) {
    static const struct { VkFormat f[3]; } t[] = {
        {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT}}, {{VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT}},
        {{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT}},
        {{VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT}}, {{VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT}},
        {{VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT}},
        {{VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT}}, {{VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT}},
        {{VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT}},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) for (int c = 0; c < 3; c++) if (t[i].f[c] == v) return t[i].f[cls];
    if (v == VK_FORMAT_R16_UNORM || v == VK_FORMAT_R16_SNORM) return cls == 1 ? VK_FORMAT_R16_UINT : cls == 2 ? VK_FORMAT_R16_SINT : VK_FORMAT_UNDEFINED;
    if (v == VK_FORMAT_R16G16_UNORM || v == VK_FORMAT_R16G16_SNORM) return cls == 1 ? VK_FORMAT_R16G16_UINT : cls == 2 ? VK_FORMAT_R16G16_SINT : VK_FORMAT_UNDEFINED;
    return VK_FORMAT_UNDEFINED;
}
// Only registered low IDs have versions. A pass attachment always resolves its view again.
int vka_img_samp_rec(int tid, int sid, uint8_t dim, int filter, uint64_t *frame, uint64_t *fence, VkImageView *view, VkSampler *sampler) {
    static struct {
        vmemo image;
        int sid, filter;
        uint32_t sver;
        VkSampler sampler;
        VkImage handle;
        uint64_t frame, fence;
    } memo[4096];
    if (tid <= 0 || tid >= TEX_IDS || sid < 0 || sid >= SAMP_IDS || (sid && !g_sver) || !VKA_ENV("DM_VK_TEX_MEMO", 1)) return 0;
    typeof(memo[0]) *m = &memo[((unsigned)tid * 131u ^ (unsigned)sid * 17u ^ dim) & 4095];
    uint32_t ver = sid ? atomic_load_explicit(&g_sver[sid], memory_order_acquire) : 0;
    int fill = m->sid != sid || m->filter != filter || m->sver != ver || !vm_current(&m->image, tid, dim);
    const vmemo *vm = &m->image;
    VkSampler s = VK_NULL_HANDLE;
    if (fill) {
        vm = vm_slot(tid, dim);
        if (!vm_current(vm, tid, dim) || (filter && !vm->fmt) || vka_tex_id_is_buffer(tid)) return 0;
        if (sid) s = filter ? vka_samp_view_rec(sid, &vm->fmt, 1) : vka_samp_id_rec(sid);
        else s = vka_samp_default();
        if (!s) return 0;
    } else if (in_fb_image(m->handle)) return 0;
    if (*fence == UINT64_MAX) { *frame = vka_frame(); *fence = vka_rp_fence(); }
    if (fill || m->frame != *frame || m->fence != *fence) {
        // Retirement and presentation update the same image under g_tmu. Touch it once per recorded frame and fence.
        pthread_mutex_lock(&g_tmu);
        if (!vm_hit(vm, tid, dim)) { pthread_mutex_unlock(&g_tmu); return 0; }
        vka_img *im = vm->im;
        gpu_read(im, *frame, 0); if (vka_grid_enabled) grid_bound(im);
        if (im->last_frame < *frame) im->last_frame = *frame;
        if (im->last_fence < *fence) im->last_fence = *fence;
        if (fill) *m = (typeof(*m)){*vm, sid, filter, ver, s, im->img};
        m->frame = *frame; m->fence = *fence;
        pthread_mutex_unlock(&g_tmu);
    }
    *view = m->image.v;
    *sampler = m->sampler;
    return 1;
}
// The Vulkan format texture ID id is viewed in (its texture view's, else its own), UNDEFINED for none. Not its image's: textures of one memory and shape share an image made in
// the first one's format, so an image's own format can be another texture's (Ocarina of Time's RGB9E5 upscaler input lives in a B10G11R11 image; vka_draw.c NDSR)
VkFormat vka_tex_id_vkfmt(int id) {
    pthread_mutex_lock(&g_tmu);
    VkFormat r = VK_FORMAT_UNDEFINED;
    const treg_ent *e = direct_texture(id);
    if (id > 0 && e && e->t.serial) { vka_fmt f;
        if (vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f)) r = f.vk;
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// The numeric class of the format texture ID id is viewed in (its texture view's, else its own): 1 uint, 2 sint, 0 float / normalized / depth / none. A compute shader's float
// storage image bound to an integer one is retyped (vka_draw.c img_masks, vka_shader_img_module) instead of reading it through a float view of the same size (class_twin)
static int tex_id_kind(int id) {
    pthread_mutex_lock(&g_tmu);
    int r = 0;
    const treg_ent *e = direct_texture(id);
    if (id > 0 && e && e->t.serial) { vka_fmt f;
        if (vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f)) r = f.kind == 1 ? 1 : f.kind == 2 ? 2 : 0;
        if ((e->has_v && e->v.set_target ? e->v.target : e->t.d.target) == NVN_TEXTURE_TARGET_RECTANGLE) r |= VKA_TEX_RECT;
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// vka_tex_id_class for the recording thread: a memo by ID, valid while the ID was not registered again (its version: the class is its registration's format); the draws ask it for each texture they bind (vka_draw.c tex_masks, img_retype)
int vka_tex_id_kind_rec(int id) {
    static struct { int id; uint32_t ver; int cls; } m[8192];
    if (id <= 0 || id >= (1 << 20) || !g_tver) return tex_id_kind(id);
    uint32_t ver = atomic_load_explicit(&g_tver[id], memory_order_acquire);
    typeof(m[0]) *e = &m[(unsigned)id & (V.replay_hot ? 8191 : 2047)];
    if (e->id == id && e->ver == ver) return e->cls;
    int c = tex_id_kind(id);
    e->id = id; e->ver = ver; e->cls = c;
    return c;
}
int vka_tex_id_class(int id) { return tex_id_kind(id) & ~VKA_TEX_RECT; }
int vka_tex_id_class_rec(int id) { return vka_tex_id_kind_rec(id) & ~VKA_TEX_RECT; }
int vka_tex_id_rsc(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *e = id > 0 ? direct_texture(id) : NULL; smap_ent *m = e && e->t.serial ? map_get(e->t.serial) : NULL;
    int r = m && m->im && m->im->rsc;
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// The replay's own storage view of texture ID id's image as R32_UINT, its texels' 32-bit words (a 4-byte colour format without storage use of its own: B10G11R11 on
// Qualcomm's driver), for a host pass that packs the texels itself (vka_draw.c ndsr_fsr). The image's format list learns R32_UINT (remade once, as for a game's own R32_UINT
// view); the bindless table is not written. VK_NULL_HANDLE when the format is not of 4-byte texels or the view cannot be made
VkImageView vka_tex_id_view_bits(int id, VkCommandBuffer cb, VkImageLayout *layout) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return id_view(id, cb, 1, 1, NULL, VK_FORMAT_R32_UINT, NULL, NULL);   // (dim 1: 2D)
}
static VkImageView id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, vka_img **imo, VkFormat force, VkFormat *actual, vksm_stamp *stamp) {
    int writes = wbf_view_writes(storage); storage &= VKA_VIEW_STORAGE;   // (VKA_VIEW_RO: a shader image the shader only reads)
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    if (id <= 0 || !te || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    if (stamp) *stamp = vksm_stamp_of(g_map_epochs, te->t.serial);
    treg_ent e = *te, e0 = e;   // (e0: the registration as it is, for the slot's own view)
    if (storage && VKA_ENV("DM_VK_IMG_UPGRADE", 1)) e.t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // bound to an image slot: image intent (img_storage_upgrade)
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); g_first_sampled = !storage; vka_img *im = treg_dead(id, &e) ? NULL : tex_get(&e.t, cb, 1); g_first_sampled = 0; nvn_pool_use(0);
    if (!im) return VK_NULL_HANDLE;   // (held as it is found: hold_view_locked)
    int vt = dim_view_type(dim);
    if (vt < 0) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    if (((dim & DMSH_VK_DIM_MS) != 0) != (im->samples > 1)) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    // The sampled type must be the view format's class (float / sint / uint): another class is undefined in Vulkan. The view's, not the image's: a texture view may name
    // another format of the same texel size (Ocarina of Time binds RGBA8, R11G11B10 and RGB9E5 targets as r32ui shader images). Judged by the image's format, an RGBA8
    // target's r32ui binding was given an RGBA8_UINT view (no atomics, not the shader's declared format) and an RGB9E5 one nothing
    vka_fmt vf = view_fmt(&e, im);
    int want = dim & DMSH_VK_DIM_SINT ? 2 : dim & DMSH_VK_DIM_UINT ? 1 : 0, have = vf.kind == 1 ? 1 : vf.kind == 2 ? 2 : 0;
    VkFormat ovr = VK_FORMAT_UNDEFINED;
    if (vka_r64_image(dim)) {
        if (!storage || !V.image_atomic64 || vf.bw != 1 || vf.bh != 1 || vf.bpb != 8 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
            pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE;
        }
        ovr = VK_FORMAT_R64_UINT;
    } else if (force) {   // (vka_tex_id_view_bits: a colour format of 4-byte texels)
        if (vf.bw != 1 || vf.bh != 1 || vf.bpb != 4 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
        ovr = force;
    } else if (want != have && !(vf.kind >= 3 && want == 0)) {
        // Another class (a compute pass reading a UINT texture as float, or the reverse: Ocarina of Time's UI pass, R16G16_UINT): a view in the same-size format of the shader's
        // class when the image's format list takes it (learned on first use: vka_view, then the next images of this format and size are made with it). Not the bits' own class
        // otherwise: that reads as unbound
        ovr = class_twin(vf.vk, want);
        if (!ovr || vf.kind > 2) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    }
    VkFormat need = storage ? img_view_learn_fmt(ovr ? ovr : vf.vk, im) : VK_FORMAT_UNDEFINED;   // (a storage view in a format the image's list lacks: learned, the image remade below)
    if (storage && im->m.z) { pthread_mutex_lock(&g_tmu); img_own(im, cb); pthread_mutex_unlock(&g_tmu); }   // (a shader image: memory of its own before the draw writes it; vka_tex_id_storage_pending ended the pass)
    if (!storage && im->m.size >= big_min()) { pthread_mutex_lock(&g_tmu); im->nsamp++; pthread_mutex_unlock(&g_tmu); }   // (DM_VK_BIGIMG_MB: bound for sampling)
    if (!storage && im->sup_again) { pthread_mutex_lock(&g_tmu); im->sup_again = 0; int n = ++g_sup_regret; sup_kept(im->d.width, im->d.height, im->d.format, 1);
        if (vka_sup_diag()) sup_log_again(im);
        pthread_mutex_unlock(&g_tmu);
        if (n <= 16 || !(n % 256)) VRED("texture serial %llu %ux%u layers %u format %#x: its image went as overwritten (DM_VK_IMG_SUPERSEDE) and the game samples it without drawing it again: empty; its kind is kept from now on (%d so far)",
                                        (unsigned long long)im->serial, im->w, im->h, im->layers, im->d.format, n); }
    if (storage && (!(im->usage & VK_IMAGE_USAGE_STORAGE_BIT) || need)) { pthread_mutex_lock(&g_tmu); int ok = img_storage_upgrade(im, cb, need); pthread_mutex_unlock(&g_tmu); if (!ok && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; } }
    // Bound as a shader image the shader writes (the binding's DMSH_VK_BF_RW, or a host pass's output): the GPU writes it (nvn_mtl.m mtl_tex_gpu_owned: ShaderWrite usage), so
    // its storage is no longer its content. Without this a CPU write near a tracked image's pages re-uploaded stale storage over what a compute pass wrote (DKB's 1x1 R16F
    // texture, re-uploaded in the level). A shader image only read is not a write (vka_wbfollow.h wbf_view_writes: Mario Tennis Fever's glyph cache)
    if (writes && !im->is_video) vka_img_written(im, VKA_SUP_BIND);
    if (!storage) { pthread_mutex_lock(&g_tmu); img_relist(im, ovr ? ovr : vf.view, cb, 1); pthread_mutex_unlock(&g_tmu); }   // (held once here)
    if (!storage && !(im->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    if (imo) *imo = im;
    // Strict (unbound rather than the image's own format) for a class reinterpretation, and for a shader image in another format than the image's: the shader declares
    // its image format, and the image's own bits in another one are not what it reads or writes
    VkImageView vw; t_view_strict = ovr != VK_FORMAT_UNDEFINED || (storage && vf.vk != im->f.vk); vw = view_of(&e, im, vt, storage, ovr, actual); t_view_strict = 0;
    // The pool table's slot: the texture's own view ("What each slot of the pool tables holds"), written only when it changes
    VkImageView sv = VK_NULL_HANDLE; int bind_view = VKA_ENV("DM_VK_POOL_SLOT_BIND", 0) != 0;
    if (g_set && vw && !force && id > 0 && id < (int)(e0.img ? g_nimg_slots : g_ntex_slots)) sv = bind_view ? vw : treg_dead(id, &e0) ? VK_NULL_HANDLE : view_of(&e0, im, -1, 0, VK_FORMAT_UNDEFINED, NULL);
    pthread_mutex_lock(&g_tmu);
    if (vw && !writes) { vka_img_read(im); if (vka_grid_enabled) grid_bound(im); }
    int put = sv && slot_put_locked(e0.img ? 2 : 0, id, sv, im->serial, 1);
    if (put && !e0.img && g_pfb_st) g_pfb_st[id] &= (uint8_t)~PFB_NULL;
    if (put && !e0.img) im->pool_named = 1;
    if (bind_view && sv) g_slot_bindw++;
    im_unhold_locked(im);
    pthread_mutex_unlock(&g_tmu);
    if (put) {
        VkDescriptorImageInfo di = {VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e0.img ? 2 : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                   .descriptorType = e0.img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &di};
        vk.vkUpdateDescriptorSets(V.dev, 1, &wr, 0, NULL);
    }
    return vw;
}
// Images picked at run time that the game registered as textures (DM_VK_IMG_POOL_TEX, live, default 1): image and texture handles index one pool, so a game may name in an
// image handle an ID it gave nvnTexturePoolRegisterTexture only. The Witcher 3 registers no image at all: its lighting passes wrote the null view and the scene stayed
// black. addr is the word the shader loads the handle from (vka_spv_img_pool_src). The slot is written with a storage view of the
// texture's image when it holds another one. Only what a storage image can be: 2D, one texel a block, colour, one sample
vka_img *vka_tex_img_pool_tex(VkCommandBuffer cb, uint64_t addr) {   // the recording thread, before the dispatch; no lock held. NULL: no such handle there
    uint32_t wd[16]; uint64_t base = addr & ~63ull, retry = UINT64_MAX; vka_fmt f;
    pthread_mutex_lock(&g_tmu);
    uint64_t done = vka_done(); gw_base((uint8_t *)wd, base, sizeof wd, done); gw_overlay(base, sizeof wd, (uint8_t *)wd, done, &retry);
    uint32_t id = wd[(addr - base) / 4] & 0xfffff; int ok = 0;
    if (id && g_set && id < (uint32_t)g_ntreg && id < g_nimg_slots && !g_treg[id].img && g_treg[id].t.serial) {
        const treg_ent *e = &g_treg[id]; int tgt = e->has_v && e->v.set_target ? e->v.target : e->t.d.target;
        ok = tgt == NVN_TEXTURE_TARGET_2D && e->t.d.samples <= 1 && vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f) && f.bw == 1 && f.bh == 1 && f.kind <= 2;
    }
    pthread_mutex_unlock(&g_tmu);
    if (!ok) return NULL;
    // The view is of the texture's own class: the shader's variant reads and writes an integer one as integers (vka_draw.c pool_masks). DM_VK_POOL_RETYPE=0: a float view of the same size
    uint8_t dim = (uint8_t)(1 | (VKA_ENV("DM_VK_POOL_RETYPE", 1) ? f.kind == 1 ? DMSH_VK_DIM_UINT : f.kind == 2 ? DMSH_VK_DIM_SINT : 0 : 0));   // (1: 2D)
    vka_img *im = NULL; VkImageView v = id_view((int)id, cb, dim, VKA_VIEW_STORAGE, &im, VK_FORMAT_UNDEFINED, NULL, NULL);
    if (!v || !im) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("image table: ID %u (format %#x) is named by a shader's image handle and no storage view of it can be made: what is written there is lost", id, (unsigned)f.vk); return NULL; }
    pthread_mutex_lock(&g_tmu); int put = slot_put_locked(2, (int)id, v, im->serial, 1); pthread_mutex_unlock(&g_tmu);
    if (put) {
        VkDescriptorImageInfo di = {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = 2, .dstArrayElement = id, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &di};
        vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64) VLOGQ(pool, "image table: ID %u, a texture registration, is written by a shader: serial %llu %ux%u VkFormat %d", id, (unsigned long long)im->serial, im->w, im->h, (int)im->f.vk);
    }
    return im;
}
int vka_tex_img_handle(uint64_t addr) {   // the registered texture ID the handle at guest address addr names, 0 = none
    uint32_t wd[16]; uint64_t base = addr & ~63ull, retry = UINT64_MAX;
    pthread_mutex_lock(&g_tmu);
    uint64_t done = vka_done(); gw_base((uint8_t *)wd, base, sizeof wd, done); gw_overlay(base, sizeof wd, (uint8_t *)wd, done, &retry);
    uint32_t id = wd[(addr & 63) / 4] & 0xfffff; if (id >= (uint32_t)g_ntreg || !g_treg[id].t.serial) id = 0;
    pthread_mutex_unlock(&g_tmu);
    return (int)id;
}
vka_img *vka_tex_id_img(int id, VkCommandBuffer cb) {   // the image of texture ID id (DM_VK_NANSCAN), NULL = none
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    if (id <= 0 || !te || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return NULL; }
    treg_ent e = *te;
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e.t, cb); nvn_pool_use(0);
    return im;
}
// DM_VK_NANSCAN_DUMP: level 0 of texture ID id as its storage holds it now (deswizzled), written to DM_TEMP as nan-now-<serial>.blk
void vka_tex_id_dump(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    if (id <= 0 || !te || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = *te;
    pthread_mutex_unlock(&g_tmu);
    vka_fmt f; if (!e.t.mem || !vka_fmt_of(e.t.d.format, &f)) return;
    uint32_t bx = (e.t.d.width + f.bw - 1) / f.bw, by = (e.t.d.height + f.bh - 1) / f.bh; size_t pitch = (size_t)bx * f.bpb, n = pitch * by;
    uint8_t *buf = malloc(n); if (!buf) return;
    nvn_pool_use(1); int bad = treg_dead(id, &e) || (e.t.pool && !nvn_pool_live(e.t.pool, NULL, NULL)) || nvn_deswizzle(&e.t.d, 0, 0, e.t.mem, buf, pitch); nvn_pool_use(0);   // (a finalized pool's storage is not read)
    if (!bad) {
        char fn[512]; snprintf(fn, sizeof fn, "%s/nan-now-%llu.blk", getenv("DM_TEMP") ? getenv("DM_TEMP") : "/data/local/tmp", (unsigned long long)e.t.serial);
        FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(buf, 1, n, fo); fclose(fo); VLOG("NaN scan: texture ID %d serial %llu storage %p (pool flags %#x, layout %d): level 0 as it is now written to %s", id, (unsigned long long)e.t.serial, (void *)e.t.mem, pool_flags(e.t.pool), e.t.has_layout, fn); }
    }
    free(buf);
}
// DM_VK_NANSCAN: texture ID id's storage now against its last upload: changed with the tracker's knowledge (re-uploaded at the next submission) or without it (a missed write)
void vka_tex_id_check(int id) {
    nvn_pool_use(1); pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    if (id <= 0 || !te || !te->t.serial) { pthread_mutex_unlock(&g_tmu); nvn_pool_use(0); return; }
    smap_ent *e = map_get(te->t.serial); vka_img *im = e ? e->im : NULL;
    if (im && im->track && !im->gpu_owned && im->mem && im->hash && !img_pool_dead(im)) {
        uint64_t h = mem_hash(im->mem, im->L.size); int dirty = nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp);
        static _Atomic int n; if (h != im->hash && atomic_fetch_add(&n, 1) < 32) { char why[600]; nvn_dirty_debug(im->span, im->mem, im->L.size, im->stamp, why, sizeof why);
            {   // the mapping's protection as the kernel has it (diagnostic)
                FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t a = (uintptr_t)im->mem;
                while (f && fgets(ln, sizeof ln, f)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) { size_t k = strlen(why); ln[strcspn(ln, "\n")] = 0; snprintf(why + k, sizeof why - k, "; maps: %s", ln); break; } }
                if (f) fclose(f);
            }
            VLOG("NaN scan: texture ID %d serial %llu storage %p+%#llx changed since its upload; the dirty tracker %s: %s", id, (unsigned long long)im->serial, (const void *)im->mem, (unsigned long long)im->L.size, dirty ? "knows (re-upload pending)" : "MISSED it", why); }
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}
// What texture ID id is, for a report: its texture, the registration's view and the image (or why there is none)
void vka_tex_id_desc(int id, char *b, size_t n) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    if (id <= 0 || !te || !te->t.serial) { snprintf(b, n, "not registered"); pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = *te; smap_ent *m = map_get(e.t.serial); vka_img *im = m ? m->im : NULL;
    uint64_t held = vkps_serial(&g_sv[e.img ? 2 : 0], (uint32_t)id), ims = im ? im->serial : 0;   // what the pool slot was last written with, against the registration's image
    int mode = im ? im->mode : -1, wt = im ? im->wt : 0;
    // Diagnostic (aw104): the other live images whose storage starts at this texture's (an alias the GPU writes, which gpu_image_over counts), at most 4
    char oth[400]; size_t ol = 0; oth[0] = 0;
    { vka_fmt ef; int hf = vka_fmt_of(e.t.d.format, &ef), k, no = 0;
      for (vka_img *o = e.t.mem ? live_first(e.t.mem, &k) : NULL; o && no < 4 && ol < sizeof oth - 100; o = live_next(o, e.t.mem, &k)) {
          if (o == im || o->mem != e.t.mem) continue;
          no++; ol += (size_t)snprintf(oth + ol, sizeof oth - ol, "%s serial %llu format %#x vk %d %ux%ux%u levels %u flags %#x usage %#x gpu_owned %d mode %d same shape %d%s",
                                        no > 1 ? ";" : "", (unsigned long long)o->serial, o->d.format, (int)o->f.vk, o->w, o->h, o->layers, o->levels, o->d.flags, o->usage,
                                        o->gpu_owned, o->mode, hf ? same_shape(o, &e.t, &ef, 0) : -1, img_pool_dead(o) ? " (pool dead)" : ""); } }
    pthread_mutex_unlock(&g_tmu);
    unsigned pf = 0; int sp = 0; uint64_t plive = e.t.pool ? nvn_pool_live(e.t.pool, &pf, &sp) : 0;
    size_t ls = (size_t)snprintf(b, n, "storage %p+%#llx pool flags %#x%s, first content mode %d%s; ", (const void *)e.t.mem, (unsigned long long)e.t.L.size, pf,
                                 e.t.pool ? (plive ? "" : " (pool finalized)") : " (no pool)", mode, wt ? " (WriteTexels)" : "");   // mode: ST_ZERO 0, ST_FILL 1, ST_TRACK 2, ST_SPARSE 3
    if (ls >= n) return;
    b += ls; n -= ls;
    const view_t *v = e.has_v ? &e.v : NULL;
    size_t l0 = (size_t)snprintf(b, n, "slot holds image serial %llu, registration's image serial %llu%s; ", (unsigned long long)held, (unsigned long long)ims, held != ims ? " (DIFFERENT)" : "");
    if (l0 >= n) return;
    b += l0; n -= l0;
    snprintf(b, n, "serial %llu target %d format %#x %ux%ux%u levels %u flags %#x%s; view target %d layers %u+%u format %#x; image %s %ux%ux%u layers %u usage %#x",
             (unsigned long long)e.t.serial, e.t.d.target, e.t.d.format, e.t.d.width, e.t.d.height, e.t.d.depth, e.t.d.levels, e.t.d.flags, e.img ? " (image slot)" : "",
             v && v->set_target ? v->target : -1, v && v->set_layers ? v->min_layer : 0, v && v->set_layers ? v->nlayers : 0, v && v->set_format ? v->format : 0,
             im ? "made" : m ? "refused" : "not made", im ? im->w : 0, im ? im->h : 0, im ? im->depth : 0, im ? im->layers : 0, im ? im->usage : 0);
    if (oth[0]) VLOG("tex id %d serial %llu storage %p: other images over this storage:%s", id, (unsigned long long)e.t.serial, (const void *)e.t.mem, oth);   // (own line: the caller's buffer is short)
}
// DM_VK_TEX_PEEK (vka_draw.c): a texture ID and what it stands for, with the guest storage and the image, to tell which textures share an image
void vka_tex_id_peek(int id, char *b, size_t n) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    if (id <= 0 || !te || !te->t.serial) { snprintf(b, n, "not registered"); pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = *te; smap_ent *m = map_get(e.t.serial); vka_img *im = m ? m->im : NULL;
    uint64_t ims = im ? im->serial : 0; const void *imm = im ? im->mem : NULL; uint32_t iw = im ? im->w : 0, ih = im ? im->h : 0, il = im ? im->layers : 0, iv = im ? im->levels : 0; int fv = im ? (int)im->f.vk : 0;
    pthread_mutex_unlock(&g_tmu);
    const view_t *v = e.has_v ? &e.v : NULL;
    snprintf(b, n, "serial %llu target %d format %#x %ux%ux%u levels %u mem %p; view target %d levels %u+%u layers %u+%u; image %s serial %llu mem %p %ux%u layers %u levels %u vk %d",
             (unsigned long long)e.t.serial, e.t.d.target, e.t.d.format, e.t.d.width, e.t.d.height, e.t.d.depth, e.t.d.levels, (void *)e.t.mem,
             v && v->set_target ? v->target : -1, v && v->set_levels ? v->base_level : 0, v && v->set_levels ? v->nlevels : 0, v && v->set_layers ? v->min_layer : 0, v && v->set_layers ? v->nlayers : 0,
             im ? "made" : m ? "refused" : "not made", (unsigned long long)ims, imm, iw, ih, il, iv, fv);
}
int vka_tex_id_target(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    int t = id > 0 && te && te->t.serial ? (te->has_v && te->v.set_target ? te->v.target : te->t.d.target) : -1;
    pthread_mutex_unlock(&g_tmu);
    return t;
}
// The image's own dimensionality decides, also when the registration names a target
int vka_tex_id_3d_mismatch(int id, uint32_t dim) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *e = direct_texture(id);
    int mismatch = id > 0 && e && e->t.serial && ((e->t.d.target == NVN_TEXTURE_TARGET_3D) != ((dim & DMSH_VK_DIM_MASK) == 2));
    pthread_mutex_unlock(&g_tmu);
    return mismatch;
}
// 1 when texture ID id's image (or registration) can form a Vulkan cube / cube-array view (square, 6+ layers a multiple of 6, 1 sample, view layers >= 6); 0 otherwise
int vka_tex_id_can_cube(int id) {
    pthread_mutex_lock(&g_tmu);
    int ok = 1;
    const treg_ent *e = direct_texture(id);
    if (id > 0 && e && e->t.serial) { smap_ent *m = map_get(e->t.serial); const vka_img *im = m ? m->im : NULL;
        uint32_t w = im ? im->w : e->t.d.width, h = im ? im->h : e->t.d.height;
        uint32_t layers = im ? im->layers : (e->t.d.target == NVN_TEXTURE_TARGET_CUBEMAP ? 6 : e->t.d.target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY || e->t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY ? e->t.d.depth : 1);
        uint32_t samples = im ? im->samples : e->t.d.samples;
        uint32_t a0 = e->has_v && e->v.set_layers ? e->v.min_layer : 0;
        uint32_t na = e->has_v && e->v.set_layers && e->v.nlayers ? e->v.nlayers : (layers > a0 ? layers - a0 : 0);
        if (im && im->d.target == NVN_TEXTURE_TARGET_3D) na = 1;
        ok = w == h && layers >= 6 && !(layers % 6) && samples <= 1 && na >= 6;
    }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
// A buffer texture (NVN_TEXTURE_TARGET_BUFFER, as the texture or its view names it) of texture ID id: its storage's guest address, its element count and its NVN format (the
// view's when it sets one). 0 = not a live buffer texture (vka_tbuf.c, which binds them: images are not made of them, img_create_)
int vka_tex_id_buffer(int id, uint64_t *addr, uint32_t *elems, int *format) {
    pthread_mutex_lock(&g_tmu);
    int r = 0;
    const treg_ent *e = direct_texture(id);
    if (id > 0 && e && e->t.serial) {
        int target = e->has_v && e->v.set_target ? e->v.target : e->t.d.target;
        if (target == NVN_TEXTURE_TARGET_BUFFER && e->t.mem && !treg_dead(id, e)) {
            *addr = (uint64_t)(uintptr_t)e->t.mem; *elems = e->t.d.width; *format = e->has_v && e->v.set_format ? e->v.format : e->t.d.format; r = 1;
        }
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
int vka_tex_id_storage_pending(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    smap_ent *e = id > 0 && te && te->t.serial ? map_get(te->t.serial) : NULL;
    int r = e && e->im && ((!(e->im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && storage_able(e->im, VK_FORMAT_UNDEFINED) && !e->im->holds) || e->im->m.z || e->im->rsc);   // PEANUTS (350): rsc (a scaled image is made 1x for the binding: outside the pass too)   // (a zero-shared image gets memory of its own: outside the pass too)
    pthread_mutex_unlock(&g_tmu);
    return r;
}
static int tex_id_pending(int id, uint8_t dim) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = direct_texture(id);
    int r = 0;
    if (id > 0 && te && te->t.serial && (te->t.d.target != NVN_TEXTURE_TARGET_BUFFER || !VKA_ENV("DM_VK_TBUF", 1))) {
        smap_ent *e = map_get(te->t.serial);
        r = !e;
        if (e && e->im && !e->im->no_relist && e->im->f.kind <= 2 && (te->has_v || te->t.d.format != e->im->d.format || (dim & (DMSH_VK_DIM_SINT | DMSH_VK_DIM_UINT)))
            && dim_view_type(dim) >= 0 && ((dim & DMSH_VK_DIM_MS) != 0) == (e->im->samples > 1) && (e->im->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && !vka_r64_image(dim)) {
            vkrl_in q = relist_in(e->im, sampled_fmt(te, e->im, dim), VK_NULL_HANDLE, 0); r = vkrl_ends_pass(&q) && !treg_dead(id, te);   // (img_relist copies: outside the pass)
        }
        // A first wide binding can remake even an existing storage image. Its copy must precede the render pass.
        if (vka_r64_image(dim) && V.image_atomic64 && e && e->im) {
            vka_img *im = e->im;
            r = !img_lists(im, VK_FORMAT_R64_UINT) && im->f.bpb == 8 && !compressed(&im->f) &&
                !im->par && !im->nkids && storage_able(im, VK_FORMAT_R64_UINT);
        }
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
int vka_tex_id_pending(int id) { return tex_id_pending(id, 0); }
VkSampler vka_samp_id(int id) {
    pthread_mutex_lock(&g_tmu);
    VkSampler s = VK_NULL_HANDLE;
    if (id > 0 && id < g_nsreg) {
        if (id >= g_nsres) { int n = g_nsreg; g_sres = realloc(g_sres, (size_t)n * sizeof *g_sres); memset(g_sres + g_nsres, 0, (size_t)(n - g_nsres) * sizeof *g_sres); g_nsres = n; }
        if (!(s = g_sres[id])) s = g_sres[id] = sampler_of(&g_sreg[id], 0);
    } else if (id >= SAMP_IDS) {
        const samp_par *entry = direct_sampler(id);
        if (entry) s = sampler_of(entry, 0);
    }
    pthread_mutex_unlock(&g_tmu);
    return s;
}
// DM_VK_REUP_LOG=<n> (diagnostic, live, 0 = off): the first n re-uploads of a tracked image because the CPU wrote its pages since its last upload, one line each: the image,
// the written range, how many frames ago a draw, binding or pool read last used it and how many registered texture IDs name it now (0: no ID names it any more). Caller holds g_tmu
static void reup_log(const vka_img *im, size_t lo, size_t hi) {
    static int logged; int lim = VKA_ENV("DM_VK_REUP_LOG", 0);
    if (logged >= lim) return;
    logged++;
    unsigned nid = 0;
    for (int id = 1; id < g_ntreg; id++) { if (!g_treg[id].t.serial) continue; smap_ent *e = map_get(g_treg[id].t.serial); if (e && e->im == im) nid++; }
    uint64_t f = vka_frame();
    VLOG("reup log: frame %llu texture serial %llu %ux%ux%u layers %u format %#x target %d storage %p+%#llx: CPU-written bytes +%#zx..+%#zx re-uploaded; last used %llu frames ago; %u texture IDs name it; refs %d",
         (unsigned long long)f, (unsigned long long)im->serial, im->w, im->h, im->depth, im->layers, im->d.format, im->d.target, (const void *)im->mem, (unsigned long long)im->L.size,
         lo, hi, (unsigned long long)(f > im->last_frame ? f - im->last_frame : 0), nid, im->refs);
}
// Host writes into guest memory (file reads straight into a buffer, decompression, WriteTexels: dm_guest_write_prepare) over the storage of a GPU-drawn image. On the console
// that memory is the texture, so its content is what was written; here the image kept the GPU's content, since a GPU-drawn image does not follow its pages (Kirby Air Riders:
// the menu's vertex lighting images, 4096x36 and 64x17-21 R11G11B10, are baked in place by a compute pass each time the menu loads; without the reset the bake built on the last
// one and the menu went over-lit, then white). Ranges are queued from any thread and matched one prepare later (the hook runs before the write lands).
// DM_VK_GW_HOSTWRITE (live): 0 = nothing (log only with DM_VK_GW_HOSTWRITE_LOG), 1 = re-upload an image the write covers whole, 2 = re-upload on any overlap (diagnostic)
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len));
#define HW_Q 256
typedef struct { uintptr_t a; size_t n; } hw_rng;
static pthread_mutex_t g_hwq_mu = PTHREAD_MUTEX_INITIALIZER; static hw_rng g_hwq[HW_Q], g_hwr[HW_Q]; static int g_nhwq, g_nhwr; static _Atomic int g_hwq_any;
static void hostwrite_note(void *addr, size_t len) {
    if (len < 4096) return;   // ponytail: small host writes (IPC replies, single words) are not texture loads; a smaller texture written that way is not seen
    pthread_mutex_lock(&g_hwq_mu);
    if (g_nhwq < HW_Q) g_hwq[g_nhwq++] = (hw_rng){(uintptr_t)addr, len};
    pthread_mutex_unlock(&g_hwq_mu); atomic_store_explicit(&g_hwq_any, 1, memory_order_release);
}
static void hostwrite_hook_once(void) { dm_guest_write_prep_register(hostwrite_note); }
static void hostwrite_match_locked(VkCommandBuffer cb) {   // (g_tmu held) the ranges queued at the previous prepare against the GPU-drawn images; this prepare's queued for the next
    static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, hostwrite_hook_once);
    int nr = g_nhwr;
    int mode = VKA_ENV("DM_VK_GW_HOSTWRITE", 0), lines = VKA_ENV("DM_VK_GW_HOSTWRITE_LOG", 0); static int nl;
    if (nr && (mode || nl < lines)) {   // (by default nothing is asked for: this walked every live image after each file read, for a log nobody read. Asterwake b4872708)
        for (int i = 0; i < g_nlive; i++) {
            vka_img *im = g_live[i];
            if (!im->gpu_owned || !im->mem || im->par || im->vpool || img_pool_dead(im)) continue;
            uintptr_t lo = (uintptr_t)im->mem, hi = lo + im->L.size;
            for (int k = 0; k < nr; k++) {
                uintptr_t a = g_hwr[k].a, b = a + g_hwr[k].n; if (b <= lo || a >= hi) continue;
                int full = a <= lo && b >= hi, up = mode >= 2 || (mode == 1 && full);
                if (nl < lines) { nl++; VLOGQ(tex, "host write %#lx+%#zx over GPU-drawn image serial %llu format %#x %ux%u storage %p+%#llx (%s): %s", (unsigned long)a, g_hwr[k].n, (unsigned long long)im->serial, im->d.format, im->w, im->h, (void *)im->mem, (unsigned long long)im->L.size, full ? "whole" : "part", up ? "uploaded from its storage" : "kept (DM_VK_GW_HOSTWRITE)"); }
                if (up) { tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem; nvn_tex_layout(&t.d, &t.L); im->gpu_owned = 0; upload_fill(im, &t, cb); }
                break;
            }
        }
    }
    g_nhwr = 0;
    if (!atomic_exchange_explicit(&g_hwq_any, 0, memory_order_acquire)) return;
    pthread_mutex_lock(&g_hwq_mu); memcpy(g_hwr, g_hwq, (size_t)g_nhwq * sizeof *g_hwq); g_nhwr = g_nhwq; g_nhwq = 0; pthread_mutex_unlock(&g_hwq_mu);
}
static int u64_cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void rel_rewrite_locked(void) {   // the IDs whose slot names a released image (g_rel; g_rel_over: any image not in the maps), written again now (caller holds g_tmu)
    qsort(g_rel, (size_t)g_nrel, sizeof *g_rel, u64_cmp);
    unsigned n = 0, lim = g_ntreg < (int)g_ntex_slots ? (unsigned)g_ntreg : g_ntex_slots;
    for (unsigned id = 1; id < lim; id++) {
        uint64_t ss = vkps_serial(&g_sv[0], id); if (!ss || g_treg[id].img) continue;
        int hit = g_nrel && bsearch(&ss, g_rel, (size_t)g_nrel, sizeof *g_rel, u64_cmp);
        if (!hit && g_rel_over) { smap_ent *se = map_get(ss); hit = !se || !se->im; }
        if (!hit) continue;
        // (named only, not made again here: an ID with no live image gets the null view and a pool read of it asks for its image, "Texture pool reads". Made again at
        // once, Ocarina of Time's pool-only lightmaps, evicted while unused by draws, were remade thousands at a time: 6,700 live images, out of memory, the field froze)
        if (g_tver) atomic_fetch_add_explicit(&g_tver[id], 1, memory_order_release);
        dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, (int)id);
        n++;
    }
    g_rel_n += (uint64_t)g_nrel; g_rel_ids += n;
    static int nl; if (n && nl < 16) { nl++; VLOGQ(pool, "pool slots: %u slots named %d released images%s: written again (%llu images, %llu slots so far; DM_VK_POOL_REL_REWRITE)",
                                                   n, g_nrel, g_rel_over ? " (and more)" : "", (unsigned long long)g_rel_n, (unsigned long long)g_rel_ids); }
    g_nrel = 0; g_rel_over = 0;
}
// A tracked image's written part (bytes lo..hi of its storage) uploaded again. Caller holds g_tmu
static uint64_t g_wbf_up, g_wbf_waits;
static void reup_img_(vka_img *im, VkCommandBuffer cb, size_t lo, size_t hi, uint64_t stamp) {
    int wbf = im->gpu_owned;   // (counted once its pages were found written: DM_VK_WB_FOLLOW's line)
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
    reup_log(im, lo, hi);
    if (wbf) { uint64_t k = ++g_wbf_up; if (k <= 4 || !(k & (k - 1))) VLOGQ(tex, "texture serial %llu %ux%u format %#x: the CPU wrote it after its copy-back, its written part uploaded (%llu so far; %llu scans waited for a copy-back; DM_VK_WB_FOLLOW=0 turns this off)",
                                                                 (unsigned long long)im->serial, im->w, im->h, im->d.format, (unsigned long long)k, (unsigned long long)g_wbf_waits); }
    int rows = VKA_ENV("DM_VK_ROWS", 1);
    if (rows && upload_rows_tracked(im, &t, cb, lo, hi, stamp)) return;
    if (upload_bands_tracked(im, &t, cb, lo, hi, stamp)) { if (g_reup++ < 8) VLOGQ(tex, "texture serial %llu %ux%u format %#x: the bands of its storage that changed re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format); return; }
    upload_tracked(im, &t, cb, 0);
    if (g_reup++ < 8) VLOGQ(tex, "texture serial %llu %ux%u format %#x flags %#x target %d: its storage changed, re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format, im->d.flags, im->d.target);
}
// Only a write confined to shared pages could have been skipped. Without the old hashes a write to the
// texture itself on those pages counts too: an upper bound. This test never supplies a clean verdict.
static void reup_img(vka_img *im, VkCommandBuffer cb) {
    if (img_edges_clean(im)) return;
    // A write outside the bounds during or after the scan must stay dirty for the next prepare.
    uint64_t stamp = nvn_dirty_now();
    size_t lo, hi;
    if (!nvn_dirty_bounds_since(im->span, im->mem, im->L.size, im->stamp, &lo, &hi)) return;
    if (!im->edge_skipped || im->gpu_owned) { reup_img_(im, cb, lo, hi, stamp); return; }
    uintptr_t pg = nvn_dirty_block_bytes(); if (!pg) pg = (uintptr_t)getpagesize();
    uintptr_t a = (uintptr_t)im->mem, ia = (a + pg - 1) & ~(pg - 1), ie = (a + im->L.size) & ~(pg - 1);
    int edge = ie <= ia || !nvn_dirty_since_span(im->span, (const void *)ia, ie - ia, im->stamp);
    uint64_t t = now_ns();
    reup_img_(im, cb, lo, hi, stamp);
    uint64_t dt = now_ns() - t;
    g_edge.dirty++; g_edge.ns += dt;
    if (edge) { g_edge.edge++; g_edge.edge_ns += dt; }
}
// Written images nothing can draw: an image of a texture object the game never finalized, over memory it uses for something else now. A game that streams its areas leaves
// hundreds, and each write into that memory uploaded them again whole: in Ocarina of Time 8 GB of uploads in 12 minutes, up to 550 MB and 9,000 write faults in one frame, of
// which four fifths were such images and parked ones (no texture object at all). One not used for REUP_UNUSED_FRAMES, that only the cache holds and no texture ID names, is
// let go instead; used again, its texture makes a new one from the storage, as after any eviction. A parked one goes at once: its storage is another texture's
enum { REUP_UNUSED_FRAMES = 120, REUP_UNUSED_MAX = 256 };   // (more than REUP_UNUSED_MAX in one scan: the rest upload as before; one an ID names is asked about again as many frames later)
static int reup_unused(const vka_img *im, uint64_t done) {
    return im->smap_n && im->refs == (int)im->smap_n && !im->nkids && !im->par && vka_frame() > im->last_frame + REUP_UNUSED_FRAMES && vka_frame() > im->named_frame + REUP_UNUSED_FRAMES
           && vktl_evictable(vka_frame(), im->last_frame, im->holds, 0, im->is_video, im->last_fence && done < im->last_fence, 0);
}
void vka_tex_prepare(VkCommandBuffer cb) {
    probe_frame();   // on replay: a memo hit can advance last_frame outside g_tmu
    nvn_pool_use(1);   // the re-uploads below read guest storage: no pool is finalized (and unmapped) under them. Taken before g_tmu, as write_tex does
    pthread_mutex_lock(&g_tmu);
    pfb_consume_locked();   // completed pool reads protect their images before either eviction pass
    if (vka_atlas_on() && now_ns() >= g_ao.end) atlas_finish();
    img_drain_blocks(vka_frame(), cb);   // first: its moves' copies come before every upload below, which then write the moved images' new memory
    {   // DM_VK_POOL_REWRITE=<n> (diagnostic, live): each new nonzero value forgets what the pool slots hold and marks every registered texture ID dirty, so this prepare writes every slot again
        static int last; int rw = VKA_ENV("DM_VK_POOL_REWRITE", 0);
        if (rw && rw != last) {
            g_slots_incomplete = 1;   // diagnostic forgets even slots without a current registration
            vkps_free(&g_sv[0]); vkps_free(&g_sv[2]); int n = 0;
            for (int id = 1; id < g_ntreg; id++) if (g_treg[id].t.serial) { dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); n++; }
            VLOG("pool rewrite %d: frame %llu, %d texture IDs written again", rw, (unsigned long long)vka_frame(), n);
        }
        last = rw;
    }
    {   // DM_VK_TEX_RELOAD=<id>[,<id>…] (diagnostic, live): each new value uploads those texture IDs' images again from their guest storage and gives their content back to the storage
        static char last[256]; char v[256];
        if (vka_env_str("DM_VK_TEX_RELOAD", v, sizeof v) && strcmp(v, last)) {
            snprintf(last, sizeof last, "%s", v);
            for (char *q = v; *q;) {
                char *e; long id = strtol(q, &e, 10); if (e == q) break; q = *e == ',' ? e + 1 : e;
                if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) continue;
                smap_ent *se = map_get(g_treg[id].t.serial); vka_img *im = se ? se->im : NULL;
                if (!im || !im->mem || img_pool_dead(im)) { VLOG("tex reload: texture ID %ld has no live image", id); continue; }
                int was = im->gpu_owned; im->gpu_owned = 0;
                tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
                nvn_tex_layout(&t.d, &t.L);
                upload_fill(im, &t, cb);
                VLOG("tex reload: frame %llu texture ID %ld serial %llu format %#x %ux%u storage %p uploaded again from guest storage (was GPU-drawn %d)",
                     (unsigned long long)vka_frame(), id, (unsigned long long)im->serial, im->d.format, im->w, im->h, (const void *)im->mem, was);
            }
        }
    }
    hostwrite_match_locked(cb);
    vka_img *retired = NULL;
    int ordered = g_set && prune_ordered();
    if (ordered) g_prune_hold = &retired;
    vka_tex_prune_locked(1, ordered);
    g_prune_hold = NULL;
    for (int k = 0; k < g_nnp;) { int id = g_np[k]; if (id <= 0 || id >= g_ntreg || !g_pfb_st || !(g_pfb_st[id] & PFB_NULL)) g_np[k] = g_np[--g_nnp]; else k++; }   // (named since: vka_tex_null_flush)
    int n_up = 0;
    for (int i = 0; i < g_nredo; i++) {   // CPU writes to textures that already have an image (WriteTexels): from now on they follow their storage
        smap_ent *e = map_get(g_redo[i]); vka_img *im = e ? e->im : NULL;
        if (!im || !im->cpu_dirty) continue;
        im->cpu_dirty = 0;
        if (im->gpu_owned || img_pool_dead(im)) continue;
        tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
        nvn_tex_layout(&t.d, &t.L);
        if (im->vtrack) { sparse_refresh(im, cb); g_reup++; n_up++; continue; }
        if (!im->wt && !im->track && (im->span = nvn_dirty_span(t.mem, t.L.size))) im->track = 1;
        if (im->track) upload_tracked(im, &t, cb, 0); else upload_fill(im, &t, cb);
        g_reup++; n_up++;
    }
    g_nredo = 0;
    int any_rw = 0;
    if (n_up && g_nreg_writes) vka_barrier(cb);   // the whole-image uploads above before the region copies below, which may write the same texels
    for (int i = 0; i < g_nreg_writes; i++) {
        tex_region_write_t *w = &g_reg_writes[i];
        vka_img *im = w->im;
        if (!im->gpu_owned && !img_pool_dead(im) && !im->rsc) {   // PEANUTS (350): rsc (a region in the texture's pixels: never into a scaled image)
            vka_span s;
            if (vka_scratch(w->size, 16, &s)) {
                for (int j = 0; j < i; j++) if (reg_write_overlap(&g_reg_writes[j], w)) { vka_barrier(cb); break; }
                memcpy(s.ptr, w->data, w->size);
                VkBufferImageCopy c = {
                    .bufferOffset = s.off,
                    .bufferRowLength = 0,
                    .bufferImageHeight = 0,
                    .imageSubresource = {
                        .aspectMask = im->aspect,
                        .mipLevel = w->level,
                        .baseArrayLayer = w->layer,
                        .layerCount = 1,
                    },
                    .imageOffset = {w->x, w->y, w->z},
                    .imageExtent = {w->w, w->h, 1},
                };
                block_changed(im);
                vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
                if (vka_atlas_on()) atlas_event(im->serial, AO_UPLOAD);
                w->copied = 1;
                any_rw = 1;
                atomic_fetch_add_explicit(&g_up_bytes, w->size, memory_order_relaxed);
                g_reup++;
                static int n_rw_log;
                if (n_rw_log++ < 16) VLOGQ(tex, "region write serial %llu: %ux%u at [%d,%d] level %u layer %u (%zu bytes copied to image)",
                                         (unsigned long long)im->serial, w->w, w->h, w->x, w->y, w->level, w->layer, w->size);
            } else redo_add_locked(im);   // no staging: the storage holds the write, read it again at the next prepare
        }
        free(w->data);
        unref_locked(im);
    }
    g_nreg_writes = 0;
    if (any_rw) vka_barrier(cb);
    // GPU writes whose submission is done: the images over them that did not get their bytes are uploaded again (see gw_t above)
    gml_poll();
    if (vka_nan_on()) watch_scan(cb);
    static uint64_t nprep, kinds[4], ntake; nprep++;
    if (vka_nan_on()) { for (int i = 0; i < g_ngw; i++) if (g_gw[i].fence && g_gw[i].fence <= vka_done()) kinds[g_gw[i].kind]++;
        if (nprep % 600 == 0) VLOG("NaN scan: GPU writes into guest memory done so far: %llu copies, %llu fills, %llu inline updates, %llu stores / texture → buffer copies (%llu pages from raw global memory logs, %llu logs full, %llu without a log); textures re-uploaded after them %llu", (unsigned long long)kinds[0], (unsigned long long)kinds[1], (unsigned long long)kinds[2], (unsigned long long)kinds[3], (unsigned long long)g_gml_pages, (unsigned long long)g_gml_full, (unsigned long long)g_gml_none, (unsigned long long)g_gw_late); }
    (void)ntake;
    if (g_ngw) {
        // The images whose content comes from their storage, by start address, searched for each done write (hundreds a frame, thousands of images). The live images with
        // storage are kept sorted by address while none joins or leaves (g_live_gen; an image's storage address never changes): each submission with a done write sorted
        // all of them again (DM_VK_GW_SORT_KEEP, live, default 1; 0: filtered and sorted at each, as before). Which of them take part (from_mem, gpu_owned, vpool, a dead
        // pool can change) is checked at each use, and the scan's reach (maxsz) is the largest of those that take part, as before; images at one address keep an order qsort
        // does not promise either way
        static vka_img **by; static int bycap, nall; static uint64_t by_gen = ~0ull; int nby = 0; uint64_t maxsz = 0, done = vka_done(); int k = 0, any = 0;
        int keep = VKA_ENV("DM_VK_GW_SORT_KEEP", 1) != 0, diag = rc_on();
        #define GW_TAKES(im) ((im)->from_mem && (!(im)->gpu_owned || (im)->mip_pgen) && (im)->mem && !(im)->vpool && !img_pool_dead(im))
        for (int i = 0; i < g_ngw && !any; i++) any = g_gw[i].fence && g_gw[i].fence <= done;
        if (any) {
            if (bycap < g_nlive) { bycap = g_nlive + 256; by = realloc(by, (size_t)bycap * sizeof *by); by_gen = ~0ull; }
            if (keep) {
                if (by_gen != g_live_gen) { nall = 0; for (int j = 0; j < g_nlive; j++) if (g_live[j]->mem) by[nall++] = g_live[j]; qsort(by, (size_t)nall, sizeof *by, img_by_mem); by_gen = g_live_gen; }
                nby = nall; for (int j = 0; j < nby; j++) if (GW_TAKES(by[j]) && by[j]->L.size > maxsz) maxsz = by[j]->L.size;
            } else {
                by_gen = ~0ull;
                for (int j = 0; j < g_nlive; j++) { vka_img *im = g_live[j]; if (GW_TAKES(im)) { by[nby++] = im; if (im->L.size > maxsz) maxsz = im->L.size; } }
                qsort(by, (size_t)nby, sizeof *by, img_by_mem);
            }
        }
        for (int i = 0; i < g_ngw; i++) {
            gw_t *w = &g_gw[i];
            if (!w->fence || w->fence > done) { g_gw[k++] = *w; continue; }
#ifdef NX_VK_MALI
            if (VKA_MALI_ON && !w->back) vka_mali_from_gpu(w->lo, w->hi - w->lo);   // (shadow buffers: the GPU's bytes reach guest memory before the images over it read it)
#endif
            if (diag) rc_writes(w->lo, w->hi, w->seq);
            // A guessed range is not marked for the sparse textures (DM_VK_SPARSE_GW=2 marks it too). Resident Evil 4 binds ~80 such buffers a frame, 130 MiB each on
            // average: every one unprotected its pages in the tracker and had ~500 streamed textures nothing wrote gathered and uploaded again, 121 ms of the replay
            // thread's time in a frame against 15 (354v1's log). Its texture data arrives by buffer copies, whose ranges are exact and are marked as before
            if (!w->guess || VKA_ENV("DM_VK_SPARSE_GW", 1) >= 2) sp_gpu_landed(w->lo, w->hi);
            else if (!(g_gw_guess++ & 0xffff)) VLOG("sparse textures: %llu shader stores of unknown extent not marked for the textures (DM_VK_SPARSE_GW=2 marks them)", (unsigned long long)g_gw_guess);
            int lo = 0, hi = nby;   // the first image starting at or after the write's end
            while (lo < hi) { int m = (lo + hi) / 2; if ((uint64_t)(uintptr_t)by[m]->mem < w->hi) lo = m + 1; else hi = m; }
            for (int j = lo - 1; j >= 0 && (uint64_t)(uintptr_t)by[j]->mem + maxsz > w->lo; j--) {
                vka_img *im = by[j]; uint64_t a = (uint64_t)(uintptr_t)im->mem;
                if (w->lo >= a + im->L.size || im->gw_seen >= w->seq) continue;
                // Keep GPU ownership, but a newer buffer write now supplies any future byte copy.
                if (im->gpu_owned) { im->mip_pgen = 0; continue; }
                if (keep && !GW_TAKES(im)) continue;
                tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
                if (im->track) upload_tracked(im, &t, cb, 0); else upload_fill(im, &t, cb);
                g_gw_late++; if (g_gw_late <= 8 || !(g_gw_late & (g_gw_late - 1))) VLOGQ(tex, "textures re-uploaded after a GPU write into their storage: %llu (uploads that applied pending GPU writes: %llu; pages raw global memory stores wrote: %llu)", (unsigned long long)g_gw_late, (unsigned long long)g_gw_over, (unsigned long long)g_gml_pages);
                if (g_gw_late <= 8) VLOGQ(tex, "texture serial %llu %ux%u format %#x: a GPU write into its storage (%s %#llx+%#llx) is done, re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format,
                                          w->kind == GW_COPY ? "copy" : w->kind == GW_FILL ? "fill" : w->kind == GW_UPDATE ? "inline update" : "store", (unsigned long long)w->lo, (unsigned long long)(w->hi - w->lo));
            }
            free(w->data);
        }
        #undef GW_TAKES
        if (k != g_ngw) gw_index_reset(&g_gwix);
        g_ngw = k;
    }
    { void vka_mem_sink_fill(VkCommandBuffer cb); vka_mem_sink_fill(cb); }   // DM_VK_SINK_FILL (diagnostic, vka_mem.c)
    {   // DM_VK_REUP_ALL=<n> (live, diagnostic): each time n changes, every live sampled image that guest memory backs is uploaded again from what its storage holds now
        // (sparse pools' through their page table). A picture that comes back means images kept bytes their storage no longer holds (a GPU or CPU write the trackers missed)
        static int last; int v = VKA_ENV("DM_VK_REUP_ALL", 0);
        if (v != last) {
            last = v;
            if (v) {
                unsigned nd = 0, ns = 0, nskip = 0;
                for (int i = 0; i < g_nlive; i++) {
                    vka_img *im = g_live[i];
                    if (!im->mem || !im->from_mem || im->gpu_owned || im->is_video || img_pool_dead(im) || im->f.kind >= 3) { nskip++; continue; }
                    if (im->vpool) { upload_sparse(im, cb, 1); ns++; continue; }
                    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
                    upload_fill(im, &t, cb); nd++;
                }
                VLOG("reup all (DM_VK_REUP_ALL=%d): %u images uploaded again from guest memory, %u of them through sparse pools' page tables; %u skipped (GPU-owned, render targets, video, no storage)", v, nd + ns, ns, nskip);
            }
        }
    }
    // Tracked images whose pages the CPU wrote since their last upload (a write to a protected page moves the dirty clock, so nothing is scanned while it stands still)
    // Sparse pools' textures also when a mapping request came since (the page table's generation moved)
    // Video pictures: the scan below runs when a picture was written into a video pool or a pool came or went since the last one (before 2026-11-10 every live image
    // was asked dm_codec_is_video_mem, a lock and 64 slots, at every submission to find that out, and again in the scan: "Live images" above); an image is asked again
    // only after a pool came or went (vka_img.vep). The counts are read before the scan, so a picture written during it moves them for the next submission
    static uint64_t seen, vseen, vw_seen, ve_seen; uint64_t now = nvn_dirty_now(), vnow = nvn_sparse_gen(), vw = dm_codec_video_writes(), ve = dm_codec_video_epoch();
    int vid_new = vw != vw_seen || ve != ve_seen;
    static int g_wbf_wait; int g_wbf_on = VKA_ENV("DM_VK_WB_FOLLOW", 1) != 0; uint64_t done = vka_done();   // g_wbf_wait: a GPU-written linear texture waited for its copy-back in the last scan
    int full_scan = now != seen || vnow != vseen || vid_new;   // (else the scan runs only for the images that waited for a copy-back: vka_wbfollow.h wbf_visit)
    if (full_scan || g_wbf_wait) {
        seen = now; vseen = vnow; vw_seen = vw; ve_seen = ve; g_wbf_wait = 0;
        static prune_ent unused[REUP_UNUSED_MAX]; int nunused = 0;
        for (int i = 0; i < g_nlive; i++) {
            vka_img *im = g_live[i];
            if (!wbf_visit(full_scan, im->wbf_waiting)) continue;
            im->wbf_waiting = 0;   // (set again below while it still waits)
            if (img_pool_dead(im)) continue;
            if (!im->is_video && im->mem && im->vep != ve) {
                uint32_t vs = 0; im->vep = ve;
                if (dm_codec_is_video_mem(im->mem, im->L.size, &vs)) {
                    im->is_video = 1;
                    im->d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
                    if (!im->d.stride) im->d.stride = vs;
                    im->track = 1;
                    im->gpu_owned = 0;
                    video_registrations(im->serial, vs);
                    VLOGQ(tex, "texture serial %llu: late video pool detection in prepare, marked linear (stride %u)", (unsigned long long)im->serial, vs);
                }
            }
            if (im->is_video && im->mem) {
                uint64_t vg = dm_codec_video_gen(im->mem);
                if (vg != im->vgen) {
                    im->vgen = vg;
                    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
                    upload(im, &t, cb);
                    g_reup++;
                    continue;
                }
            }
            if (im->vbind && im->mem) { if (nvn_sparse_since(im->vpool, (uint64_t)(uintptr_t)im->mem, im->L.size, im->vgen, im->stamp)) sparse_bind(im, cb, 0); continue; }   // (GPU-written: binds only)
            // 350: GPU-written too (nxnative "GPU copies into a sparse pool's textures"): before, the first copy into such a texture stopped its refresh for good, so the levels
            // the game mapped after it were never uploaded nor the image made again with them, and the copies into those left-out levels were dropped (vka_img_lv). A rebase
            // copies the GPU's levels over (img_rebase) and uploads only the levels the image did not have: the storage never goes over what the GPU wrote (vka_sparse_follow.h)
            if (im->vtrack && im->mem && (!im->gpu_owned || VKA_ENV("DM_VK_SPARSE_GPU_FOLLOW", 1))) {
                if (!nvn_sparse_since(im->vpool, (uint64_t)(uintptr_t)im->mem, im->L.size, im->vgen, im->stamp)) continue;
                sparse_refresh(im, cb);
                if (g_reup++ < 8) VLOGQ(tex, "sparse texture serial %llu %ux%u format %#x: its mappings or pages changed, re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format);
                continue;
            }
            if (!im->track || !im->mem) continue;
            // A GPU-written image's content is the GPU's, except a linear one's once its copy-back has run: then the CPU's later writes to the storage are uploaded (vka_wbfollow.h:
            // Mario Tennis Fever clears its 8192x2048 R8 glyph cache on the GPU and rasterizes glyphs into it on the CPU; skipped, every text box was blank). While the copy-back
            // is queued or on the GPU the image waits, and the scan runs again at the next prepare even if the CPU writes nothing more (g_wbf_wait)
            if (!wbf_follows(im->gpu_owned, img_wb_kind(im) && g_wbf_on, im->wb_pending, im->wb_fence, done)) {
                if (g_wbf_on && im->gpu_owned && img_wb_kind(im) && (im->wb_pending || done < im->wb_fence)) { g_wbf_wait = 1; im->wbf_waiting = 1; g_wbf_waits++; }
                continue;
            }
            int wbf = im->gpu_owned;   // (counted below once its pages were found written: DM_VK_WB_FOLLOW's line)
            uint64_t size = im->L.size;
            if (!im->span) im->span = nvn_dirty_span(im->mem, size);
            if (!nvn_dirty_since_span(im->span, im->mem, size, im->stamp)) continue;
            // Written storage of an image nothing can draw ("Written images nothing can draw", reup_unused). Asked before img_edges_clean, which protects the pages again
            if (!wbf && !im->refs) { reup_dropped(im); if (park_drop_locked(im)) { g_park_stale++; i--; continue; } }   // (i--: the live list moved another image into this place)
            if (!wbf && nunused < REUP_UNUSED_MAX && reup_unused(im, done)) { unused[nunused++] = (prune_ent){.im = im}; continue; }
            reup_img(im, cb);
        }
        if (nunused) {
            int ok = prune_ids_gather(unused, nunused);
            for (uint32_t r = 0; r < g_nrdp; r++) unused[g_rdp[r].k].gpu = 1;   // (a texture ID names it: a shader may read it through the pool, so it is kept and uploaded)
            for (int k = 0; k < nunused; k++) {
                vka_img *im = unused[k].im;
                if (ok && !unused[k].gpu) { reup_dropped(im); cpuw_take(im->serial, 1); img_evict_(im, 0, RC_RELEASE); g_unused_n++; continue; }   // (cpuw: made again, its content is the storage's)
                im->named_frame = vka_frame();
                reup_img(im, cb);
            }
        }
    }
    nvn_pool_use(0);   // (write_tex takes it again for each ID, after letting g_tmu go: never twice on one thread)
    if (!g_set) { g_ntd = g_nsd = 0; if (g_tdflag) memset(g_tdflag, 0, 1 << 20); if (g_sdflag) memset(g_sdflag, 0, 4096 * 4); pthread_mutex_unlock(&g_tmu); return; }
    if (g_nrel || g_rel_over) rel_rewrite_locked();
    enum { BATCH = 64 }; VkWriteDescriptorSet w[BATCH]; VkDescriptorImageInfo ii[BATCH]; int nw = 0;
    int late[64], nlate = 0; g_prep_n++;   // (slot_late_locked: at most 64 put off at a time)
    for (int k = 0; k < g_ntd; k++) {
        int id = g_tdirty[k]; g_tdflag[id] = 0;
        if (id >= (int)(g_treg[id].img ? g_nimg_slots : g_ntex_slots)) { VRED_ONCE("texture ID %d beyond the table", id); continue; }
        uint64_t ser = 0; write_tex(id, cb, &w[nw], &ii[nw], &ser);
        if (!w[nw].dstBinding && ser) { int l = slot_late_locked(id, ser, w[nw].pImageInfo->imageView); if (l == 1) late[nlate++] = id; if (l) continue; }   // (its slot keeps the image it names until the next prepare)
        if (slot_put_locked((int)w[nw].dstBinding, id, w[nw].pImageInfo->imageView, ser, 2)) nw++;   // (a slot that holds that view already: not written again)
        if (nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
    }
    g_ntd = 0;
    for (int k = 0; k < nlate; k++) dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, late[k]);
    zomb_poll_locked();
    for (int k = 0; k < g_nsd; k++) {
        int id = g_sdirty[k]; g_sdflag[id] = 0;
        if (id >= (int)g_nsamp_slots) { VRED_ONCE("sampler ID %d beyond the table (%u)", id, g_nsamp_slots); continue; }
        VkSampler s = sampler_of(&g_sreg[id], vka_samp_filter);
        if (!s) continue;
        ii[nw] = (VkDescriptorImageInfo){s, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = 1, .dstArrayElement = (uint32_t)id, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii[nw]};
        if (++nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
    }
    g_nsd = 0;
    if (nw) vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL);
    prune_after_writes_locked(retired, vka_rp_fence() ? vka_rp_fence() : vka_fence_last() + 1);
    pthread_mutex_unlock(&g_tmu);
}

// ---------- The frame capture (vka_capture.c, DM_NVN_CAPTURE) and its replayer (vka_replay.c) ----------
// Read under the texture lock: a registry entry (0 = none registered at id; *n = the table's size), a sampler entry, whether the CPU wrote a serial before its image existed,
// and an image a texture would share at its first use (same storage and shape: vka_tex_get), with a reference the caller drops (vka_tex_drop)
// Capture ordinals stay stable as either registry grows. The stream carries the actual ID.
static int capture_id(const reg_pages *pages, int low_count, int high, int index, int *count) {
    int size = high ? pages->count * REG_PAGE : low_count;
    if (count) *count = size;
    if ((unsigned)index >= (unsigned)size) return -1;
    return high ? pages->order[index / REG_PAGE]->base + index % REG_PAGE : index;
}
int vka_cap_treg(int high, int index, int *actual, tex_t *t, view_t *v, uint8_t *has_v, uint8_t *img, int *n) {
    pthread_mutex_lock(&g_tmu);
    int id = capture_id(&g_high_tex, g_ntreg, high, index, n);
    const treg_ent *e = id < 0 ? NULL : high ? page_entry(&g_high_tex, id, sizeof *e, 0) : &g_treg[id];
    if (actual) *actual = id;
    int ok = e && e->t.serial;
    if (ok) { *t = e->t; *v = e->v; *has_v = e->has_v; *img = e->img; }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
int vka_cap_sreg(int high, int index, int *actual, samp_par *p, int *n) {
    static const samp_par zero;
    pthread_mutex_lock(&g_tmu);
    int id = capture_id(&g_high_samp, g_nsreg, high, index, n);
    if (actual) *actual = id;
    const samp_par *entry = NULL;
    if (id >= 0 && high) {
        const high_sampler *e = page_entry(&g_high_samp, id, sizeof *e, 0);
        if (e && e->registered) entry = &e->p;
    } else if (id >= 0 && memcmp(&g_sreg[id], &zero, sizeof zero)) entry = &g_sreg[id];
    int ok = entry != NULL;
    if (ok) *p = *entry;
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
int vka_cap_cpuw(uint64_t serial) {
    pthread_mutex_lock(&g_tmu);
    int r = vksm_get(&g_cpuw, serial) != NULL;
    pthread_mutex_unlock(&g_tmu);
    return r;
}
vka_img *vka_cap_shared(const tex_t *t) {
    vka_fmt f; vka_img *im = NULL;
    if (!t || !t->mem || !vka_fmt_of(t->d.format, &f)) return NULL;
    pthread_mutex_lock(&g_tmu);
    for (int i = 0; i < g_nlive && !im; i++) if (same_shape(g_live[i], t, &f, 0)) { im = g_live[i]; im->refs++; }
    pthread_mutex_unlock(&g_tmu);
    return im;
}
// ---------- CPU texel reads (nvnTextureReadTexels; the Mac's is mtl_read_texels in nvn_mtl.m) ----------
// The game reads a texture's texels into its own memory. Two sources:
// - the GPU never wrote it: its guest storage holds the content, read (and de-swizzled) there;
// - the GPU wrote it (render target, copy destination, shader image): copied back from its Vulkan image.
// Android used to leave the destination unwritten: Pokémon Pokopia's sky was black (it reads back a GPU-written 30x16 texture). DM_VK_READTEXELS=0: the old behaviour
static pthread_mutex_t g_rtmu = PTHREAD_MUTEX_INITIALIZER;
static VkCommandPool g_rtpool; static VkCommandBuffer g_rtcb; static VkFence g_rtfe; static VkBuffer g_rtbuf; static VkDeviceMemory g_rtmem; static void *g_rtmap; static VkDeviceSize g_rtsize;
static int rt_buf(VkDeviceSize n) {   // the host-visible buffer the GPU copies into, grown to n bytes (under g_rtmu)
    if (g_rtsize >= n) return 1;
    if (g_rtbuf) { vk.vkDestroyBuffer(V.dev, g_rtbuf, NULL); vk.vkFreeMemory(V.dev, g_rtmem, NULL); g_rtbuf = VK_NULL_HANDLE; g_rtmem = VK_NULL_HANDLE; g_rtsize = 0; }
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &g_rtbuf)) { g_rtbuf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, g_rtbuf, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
    if (t == UINT32_MAX) t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &g_rtmem) || vk.vkBindBufferMemory(V.dev, g_rtbuf, g_rtmem, 0) || vk.vkMapMemory(V.dev, g_rtmem, 0, VK_WHOLE_SIZE, 0, &g_rtmap)) {
        if (g_rtmem) vk.vkFreeMemory(V.dev, g_rtmem, NULL);
        vk.vkDestroyBuffer(V.dev, g_rtbuf, NULL); g_rtbuf = VK_NULL_HANDLE; g_rtmem = VK_NULL_HANDLE; return 0;
    }
    g_rtsize = n; return 1;
}
// Copies region r of the image's level / layers into dst: one copy submitted once the queue is idle (so the GPU's writes are done), then waited for. 0 = not done
static int rt_gpu(vka_img *im, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img, size_t wb, size_t hb, int nz) {
    uint32_t lv = level;
    if (!vka_img_lv(im, &lv) || im->samples > 1 || (im->aspect & ~(VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    int bw, bh, gbpb = nvn_fmt_bpb(im->d.format, &bw, &bh);
    if (gbpb != im->f.bpb || bw != im->f.bw || bh != im->f.bh) return 0;   // the image is not in the guest's bytes (a substituted format)
    int is3d = im->d.target == NVN_TEXTURE_TARGET_3D;
    VkDeviceSize n = (VkDeviceSize)wb * hb * nz;
    pthread_mutex_lock(&g_rtmu);
    int ok = 0;
    if (!g_rtpool) { VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
                     if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &g_rtpool)) g_rtpool = VK_NULL_HANDLE; }
    if (g_rtpool && !g_rtcb) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_rtpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
                               if (vk.vkAllocateCommandBuffers(V.dev, &ai, &g_rtcb)) g_rtcb = VK_NULL_HANDLE; }
    if (!g_rtfe) { VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; if (vk.vkCreateFence(V.dev, &fi, NULL, &g_rtfe)) g_rtfe = VK_NULL_HANDLE; }
    VkCommandBuffer cb = g_rtcb; VkFence fe = g_rtfe;
    if (cb && fe && rt_buf(n) && vka_queue_idle()) {
        if (!vk.vkResetCommandBuffer(cb, 0) && !vk.vkResetFences(V.dev, 1, &fe)) {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk.vkBeginCommandBuffer(cb, &bi);
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
            vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            VkBufferImageCopy c[64]; int nc = 0;
            for (int z = 0; z < nz && nc < 64; z++) {
                uint32_t sl = is3d ? 0 : layer0 + (uint32_t)r->zoffset + (uint32_t)z;
                if (!is3d && sl >= im->layers) break;
                c[nc++] = (VkBufferImageCopy){(VkDeviceSize)z * wb * hb, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, lv, sl, 1},
                                              {r->xoffset, r->yoffset, is3d ? r->zoffset + z : 0}, {(uint32_t)r->width, (uint32_t)(r->height > 0 ? r->height : 1), 1}};
            }
            // PEANUTS begin (350): a scaled image (vka_resscale.inc: one level, one layer) is read through a 1x scratch image: the region blitted to the texture's size, then
            // copied as before. Its size, scale and handle are read under vka_rs_mu, which a change of scale on the recording thread only tries to take
            int rs_lock = vka_rs_on(); VkImage rsrc = VK_NULL_HANDLE;
            if (rs_lock) pthread_mutex_lock(&vka_rs_mu);
            if (im->rsc) {
                int32_t sx = r->xoffset, sy = r->yoffset, sw = r->width, sh = r->height > 0 ? r->height : 1, rw = sw, rh = sh;
                VkImage si = nc == 1 && nz == 1 && vka_rs_rect(im, &sx, &sy, &sw, &sh) ? rs_rt_scratch(im->f.vk, (uint32_t)rw, (uint32_t)rh) : VK_NULL_HANDLE;
                if (si) {
                    VkImageSubresourceLayers l0 = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    VkImageBlit bl = {l0, {{sx, sy, 0}, {sx + sw, sy + sh, 1}}, l0, {{0, 0, 0}, {rw, rh, 1}}};
                    vka_img_barrier(cb, si, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                    vk.vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, si, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, feats(im->f.vk) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
                    VkMemoryBarrier sb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
                    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &sb, 0, NULL, 0, NULL);
                    c[0].imageSubresource = l0; c[0].imageOffset = (VkOffset3D){0, 0, 0};
                    rsrc = si;
                } else nc = 0;   // (no scratch image, or nothing of the region inside: the read falls back to the storage)
            }
            if (nc) vk.vkCmdCopyImageToBuffer(cb, rsrc ? rsrc : im->img, VK_IMAGE_LAYOUT_GENERAL, g_rtbuf, (uint32_t)nc, c);
            if (rs_lock) pthread_mutex_unlock(&vka_rs_mu);
            // PEANUTS end
            VkMemoryBarrier hb_ = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
            vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb_, 0, NULL, 0, NULL);
            vk.vkEndCommandBuffer(cb);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            pthread_mutex_lock(&V.qmu); VkResult sr = vk.vkQueueSubmit(V.q, 1, &si, fe); pthread_mutex_unlock(&V.qmu);
            if (nc == nz && !sr && !vk.vkWaitForFences(V.dev, 1, &fe, VK_TRUE, vka_hang_ns())) {
                for (int z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memcpy(dst + z * img + y * row, (uint8_t *)g_rtmap + ((size_t)z * hb + y) * wb, wb);
                ok = 1;
            }
        }
    }
    pthread_mutex_unlock(&g_rtmu);
    return ok;
}
// (hle_nvn.c read_texels: the game has waited for the GPU, as NVN requires; row and img are dst's pitches)
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    if (!t || !r || !dst || !VKA_ENV("DM_VK_READTEXELS", 1)) return;
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    int nz = r->depth > 0 ? r->depth : 1, is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    if (!bpb || r->width <= 0) return;
    size_t wb = (size_t)((r->width + bw - 1) / bw) * bpb, hb = (size_t)((r->height > 0 ? r->height : 1) + bh - 1) / bh, x0 = (size_t)(r->xoffset / bw) * bpb, y0 = (size_t)r->yoffset / bh;
    vka_img *im = vka_ok() ? vka_tex_acquire(t->serial) : NULL;
    int gpu = im && im->gpu_owned, done = 0; const char *how = "storage";
    if (gpu) { done = rt_gpu(im, level, layer0, r, dst, row, img, wb, hb, nz); how = done ? "image (GPU-written)" : "storage (the GPU-written image could not be copied back)"; }
    if (!done && t->mem) {   // from guest storage
        const uint8_t *mem = t->mem; uint8_t *part = NULL;
        if (t->pool && pool_sparse(t->pool)) {   // through the page table, unmapped pages as 0 (the range itself may be inaccessible)
            if ((part = malloc(t->L.size ? t->L.size : 1))) { nvn_sparse_copy(t->pool, part, (uint64_t)(uintptr_t)t->mem, t->L.size); mem = part; }
        }
        uint32_t lw = t->d.width >> level ? t->d.width >> level : 1, lh = t->d.height >> level ? t->d.height >> level : 1, lz = is3d ? (t->d.depth >> level ? t->d.depth >> level : 1) : 1;
        size_t lp = (size_t)((lw + bw - 1) / bw) * bpb, lr = (lh + bh - 1) / bh;
        if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) {   // rows at the texture's pitch (level 0, as the uploads take it)
            size_t pitch = t->d.stride ? t->d.stride : lp;
            if (level == 0 && !is3d) {
                for (int z = 0; z < nz; z++) { uint64_t lo = (uint64_t)(layer0 + r->zoffset + z) * t->L.layer_size;
                    for (size_t y = 0; y < hb; y++) { uint64_t so = lo + (y0 + y) * pitch + x0; if (so + wb <= t->L.size) memcpy(dst + z * img + y * row, mem + so, wb); else memset(dst + z * img + y * row, 0, wb); } }
                done = 1;
            }
        } else if (mem) {   // block-linear: the whole level de-swizzled, then the region's rows copied
            uint8_t *lin = malloc(lp * lr * lz); done = lin != NULL;
            for (int z = 0; z < nz && lin; z++) {
                unsigned layer = is3d ? 0 : layer0 + (unsigned)r->zoffset + (unsigned)z;
                if ((is3d && z == 0) || !is3d) if (nvn_deswizzle(&t->d, level, layer, mem, lin, lp)) { done = 0; break; }
                const uint8_t *src = lin + (is3d ? (size_t)(r->zoffset + z) * lp * lr : 0);
                for (size_t y = 0; y < hb && y0 + y < lr; y++) memcpy(dst + z * img + y * row, src + (y0 + y) * lp + x0, wb);
            }
            free(lin);
        }
        free(part);
    }
    if (!done) memset(dst, 0, img * (size_t)(nz - 1) + row * (hb - 1) + wb);   // zeros rather than whatever dst held
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 8)
        if (!done || LOG_ON(tex)) VLOG("%sReadTexels: texture serial %llu %ux%ux%u target %d format %#x flags %#x level %u layer %u, region %d,%d,%d %dx%dx%d: read from its %s%s", done ? "" : "[RED] ",
             (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.target, t->d.format, t->d.flags, level, layer0, r->xoffset, r->yoffset, r->zoffset, r->width, r->height, r->depth,
             done ? how : "nothing readable", done ? "" : ": zeros");
    if (im) vka_tex_drop(im);
}
#endif
