// PEANUTS: which draws are not skipped while their pipeline is made in the background (DM_VK_PSO_ASYNC; vka_draw.c draw_body, vka_pso.c vka_gfx_pipeline_now), as pure
// logic, free of Android and Vulkan so a unit test on Linux can check it (dm/host/tests/t_android_psosync.c).
// With the asynchronous threads on, a draw whose pipeline the cache lacks is skipped until a background thread has made it. That costs the draw in a few frames, which
// is the point, except where the game keeps what the draw made: then the picture stays wrong after every pipeline is there. Super Mario Odyssey on an AYN Thor (Adreno
// 740, Turnip), first run (no pipeline cache, no prewarm list): black with only the HUD for the whole session, `7 % of draws skipped ... pipelines not made 11521`,
// ~650 pipelines made in the background in the first minute and still black with none waiting; right with DM_VK_PSO_ASYNC=0, and right once the cache existed.
// So three kinds of draw get their pipeline on the frame path, as with DM_VK_PSO_ASYNC=0. The rule is fixed: no switch, on whenever the asynchronous threads are:
//   a draw into a small target, at most 64x64 texels in the game's own pixels, whatever its geometry: luminance, exposure and lookup tables (a tiny float target
//   blended with its own last value each frame never recovers from an undefined start). This kind alone makes Odyssey's first launch right. PEANUTS: a
//   layered target (more than one layer: a cube map or an array) counts as small up to 128x128 a layer. That is a capture, a sky light or reflection cube an
//   engine draws once, at a level load, and only reads from then on (128 is Unreal Engine 4's default size for both), so a skipped draw is never made again.
//   2D targets keep the 64 limit: a 128x128 2D target is a downsample or bloom step, drawn every frame. Crisis Core Reunion on an AYN Thor (Turnip), first
//   run: the station white for the whole session; its three draws into two 128x128x6 RGBA16F cubes at the level load were skipped, and the 1x1 brightness
//   the game derives from them (3332 instead of 0.00036) was never made again. A 128 limit for every target made it right, 107 did not, and those cubes
//   were the only skipped targets between the two;
//   a draw whose result is memory, not a picture: its shaders write storage buffers, images or raw memory, or the rasterizer is off (transform feedback, a
//   geometry shader's writes). Nothing redraws those next frame unless the game does.
//   a draw into a block-compressed target that the engine draws through its uncompressed shadow and copies back into the texture at the pass end (bcrt_attach): a
//   block encoder. Mario Golf: Super Rush on a Retroid Pocket 6 (Turnip) draws its Mii face and mask textures once, when the Mii model is built, with
//   /42/shader/mii/texturecompressorshader (vs 2162edb6e2e6974d fs 0a2f479fdfa09eaa) into BC3 256x512 and 512x512 targets through 64x128 and 128x128 RGBA32UI
//   shadows (serial 1077 and 1078-1080); the first draw was skipped on a cold cache, its pipeline was made in the background 52.7 ms later, and the face stayed
//   black for the rest of the screen; right with DM_VK_PSO_ASYNC=0 or a warm cache. A depth texture drawn through a colour shadow (zrt_attach) does not count yet.
// Everything else is skipped: that is where the long compiles are.
// Tried on 2026-11-15 and dropped: a direct draw of at most 6 vertices (full-screen passes), since a 2D game draws its whole scene that way (OCTOPATH TRAVELER 0 on
// the AYN Thor: 99 pipelines held on the frame by it, frames up to 564 ms); and a draw into a target the game does not draw into every frame (a cube map drawn
// once), which no game was found to need then and which held 36 more there (3.2 s of frame time for the two together); PEANUTS: the layered kind above is far narrower.
#ifndef VKA_PSOSYNC_H
#define VKA_PSOSYNC_H
#include <stdint.h>
#include "vka_gkey.h"
#include "../nvn/dmsh_abi_vk.h"

// A single invocation can initialise counters for CPU readback (Unravel Two, #3098) or write the group counts
// of a later indirect dispatch through a storage texel buffer (Princess Peach: Showtime!). Skipping it leaves stale data.
static inline int vkps_single_buffer_writer(const dmsh_vk_entry *e, const dmsh_vk_bind *b, int x, int y, int z, uint64_t indirect) {
    if (indirect || x != 1 || y != 1 || z != 1 || e->local[0] != 1 || e->local[1] != 1 || e->local[2] != 1) return 0;
    enum { VKPS_STORAGE_TEXEL_BUFFER = 5 };   // VkDescriptorType, as stored in dmsh_vk_bind.desc
    for (unsigned i = 0; i < e->bind_count; i++) {
        if (!(b[i].flags & DMSH_VK_BF_RW)) continue;
        if (b[i].kind == DMSH_VK_KIND_SBUF || b[i].kind == DMSH_VK_KIND_SBUF_UBO || b[i].desc == VKPS_STORAGE_TEXEL_BUFFER) return 1;
    }
    return 0;
}

enum { VKPS_SMALL = 1, VKPS_WRITES = 2, VKPS_COPYBACK = 3, VKPS_TILE = 4,   // the reason vkps_why returns
       VKPS_SMALL_PX = 64,                // a small target's side at most
       VKPS_LAYERED_PX = 128 };           // a small layered target's side at most (more than one layer; PEANUTS)

// 3DECKER-NX: from Peanuts Native #4140 (Filip722, GPL-3.0). A small 2D fill can initialise a table the game keeps (Hogwarts Legacy, a 16x16 table of where the ground's texture tiles
// are: skipped once, the ground stayed black). The dispatch's own size counts: the same shader also clears full-size targets. Only one writable image and uniform inputs: no filters
static inline int vkps_small_image_writer(const dmsh_vk_entry *e, const dmsh_vk_bind *b, int x, int y, int z, uint64_t indirect) {
    if (indirect || x <= 0 || y <= 0 || z != 1 || !e->local[0] || !e->local[1] || e->local[2] != 1) return 0;
    if ((uint64_t)x * e->local[0] > VKPS_SMALL_PX || (uint64_t)y * e->local[1] > VKPS_SMALL_PX) return 0;
    enum { VKPS_STORAGE_IMAGE = 3, VKPS_UNIFORM_BUFFER = 6, VKPS_DIM_2D = 1 };   // VkDescriptorType and SPIR-V Dim
    int image = 0;
    for (unsigned i = 0; i < e->bind_count; i++) {
        if (b[i].desc == VKPS_UNIFORM_BUFFER) continue;
        if (image || b[i].desc != VKPS_STORAGE_IMAGE || b[i].count != 1 || b[i].flags != DMSH_VK_BF_RW) return 0;
        if ((b[i].dim & ~(DMSH_VK_DIM_SINT | DMSH_VK_DIM_UINT)) != VKPS_DIM_2D) return 0;
        image = 1;
    }
    return image;
}

// The draw as draw_body knows it where the pipeline is looked up. w, h: the pass's target in the game's own pixels (0: not known); layers: the pass's layers
// (0 or 1: one); writes: the shaders write memory, or the rasterizer is off
// 3DECKER-NX: copyback: its colour target is block-compressed, drawn through a shadow copied back at the pass end (R.bc with no staging buffer, vka_draw.c bcrt_attach). After peanuts-native #3918 (GPL-3.0)
typedef struct { int writes, copyback; uint32_t w, h, layers; const vka_gkey *key; } vkps_draw;   // key: the pipeline's, NULL: not looked at

// 3DECKER-NX: from Peanuts Native #4141 (Filip722, GPL-3.0). A virtual texture tile gathers colour (sRGB) and surface data (linear) in one pass, blended, without depth; the game then
// compresses and keeps it. A draw missed there leaves a hole in the ground even once its pipeline is there (Hogwarts Legacy: three 136x136 targets)
static inline int vkps_material_tile(const vkps_draw *d) {
    const vka_gkey *k = d->key;
    if (!k || !d->w || d->w != d->h || d->layers > 1 || k->samples != 1 || k->dfmt || k->sfmt || k->ncolor < 2) return 0;
    enum { RGBA8_UNORM = 37, RGBA8_SRGB = 43, BGRA8_UNORM = 44, BGRA8_SRGB = 50 };   // VkFormat
    int colour = 0, data = 0;
    for (unsigned i = 0; i < k->ncolor && i < 8; i++) {
        if (!k->att[i].en || k->att[i].mask != 15) continue;
        if (k->cfmt[i] == RGBA8_SRGB || k->cfmt[i] == BGRA8_SRGB) colour = 1;
        if (k->cfmt[i] == RGBA8_UNORM || k->cfmt[i] == BGRA8_UNORM) data = 1;
    }
    return colour && data;
}

// The reason this draw's pipeline is made on the frame path (VKPS_SMALL before VKPS_WRITES), 0 = none: the draw is skipped until the pipeline is made
static inline int vkps_why(const vkps_draw *d) {
    uint32_t px = d->layers > 1 ? VKPS_LAYERED_PX : VKPS_SMALL_PX;   // PEANUTS: a cube map or array keeps its capture
    if (d->w && d->h && d->w <= px && d->h <= px) return VKPS_SMALL;
    if (d->writes) return VKPS_WRITES;
    if (d->copyback) return VKPS_COPYBACK;
    if (vkps_material_tile(d)) return VKPS_TILE;
    return 0;
}
static inline const char *vkps_name(int why) { return why == VKPS_SMALL ? "a small target" : why == VKPS_WRITES ? "it writes memory" : why == VKPS_COPYBACK ? "its target is copied back" : why == VKPS_TILE ? "a material tile" : "none"; }
#endif
