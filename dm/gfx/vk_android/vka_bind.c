// The binding walker (vka_bind.h): nvn_mtl.m encode_args' sources for each binding kind, written once for the Vulkan replay and its Mac test
#include "vka_bind.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

_Static_assert(DMSH_C2_TEX + DMSH_C2_ROW * DMSH_C2_TEX_SLOTS == DMSH_C2_SEPTEX && DMSH_C2_SEPTEX + DMSH_C2_ROW * DMSH_C2_SEP_SLOTS == DMSH_C2_SAMP
               && DMSH_C2_SAMP + DMSH_C2_ROW * DMSH_C2_SEP_SLOTS <= DMSH_DRV_SIZE, "NVN driver handle tables");

uint64_t vka_tex_slot(const vka_bstate *s, int st, unsigned reg) {
    return reg >= 32 && reg - 32 < DMSH_C2_IMG_SLOTS && s->img[st][reg - 32] ? s->img[st][reg - 32] : reg < VKA_NTEX ? s->tex[st][reg] : 0;
}
uint64_t vka_c2_handle(const vka_bstate *s, int st, unsigned b) {
    if (b >= DMSH_C2_TEX && b < DMSH_C2_SEPTEX && !((b - DMSH_C2_TEX) % DMSH_C2_ROW)) return vka_tex_slot(s, st, (b - DMSH_C2_TEX) / DMSH_C2_ROW);
    if (b >= DMSH_C2_SEPTEX && b < DMSH_C2_SAMP && !((b - DMSH_C2_SEPTEX) % DMSH_C2_ROW)) return s->tex[st][DMSH_SEPTEX_SLOT0 + (b - DMSH_C2_SEPTEX) / DMSH_C2_ROW];
    if (b >= DMSH_C2_SAMP && b < DMSH_C2_SAMP + DMSH_C2_ROW * DMSH_C2_SEP_SLOTS && !((b - DMSH_C2_SAMP) % DMSH_C2_ROW)) return s->samp[st][(b - DMSH_C2_SAMP) / DMSH_C2_ROW];
    return 0;
}
static uint64_t ubo_word(const vka_bstate *s, int st, int reg, unsigned off, unsigned n, vka_read_fn rd, void *ctx) {
    uint64_t v = 0;
    // Handle offsets use the same c[3 + slot] numbering for pushed tables.
    if (reg == DMSH_PUSH_BANK - 3) {
        unsigned size = nvn_push_size(st == 5);
        if (off <= size && n <= size - off && n <= sizeof v)
            memcpy(&v, (st == 5 ? s->push.compute : s->push.graphics) + off, n);
        return v;
    }
    if (reg < 0 || reg >= 16 || !s->ubo[st][reg].addr || !rd) return 0;
    if (s->ubo[st][reg].size && off + n > s->ubo[st][reg].size) return 0;
    if (!rd(ctx, s->ubo[st][reg].addr + off, &v, n)) return 0;
    return v;
}
int vka_texu_elem = 1;
// Element k's byte offset past an array's base: a uniform buffer's array of 64-bit NVN handles that the shader indexes (BindlessToArray: the host fills element k from base + 8k)
static unsigned ubo_elem(const dmsh_vk_bind *b, unsigned k) { return b->count > 1 && vka_texu_elem ? 8u * k : 0; }
static int ubo_tex_id(const vka_bstate *s, uint32_t h) { int t = (int)(h & 0xfffff); return t ? t + s->tex_base : 0; }
static int ubo_samp_id(const vka_bstate *s, uint32_t h) { int x = (int)(h >> 20); return x ? x + s->samp_base : 0; }

int vka_direct_pools = 1;
int vka_samp_raw = 1;

// A zero-base stage of local binds already has both IDs in its upper word. Recorded-only
// playback uses the lower word. A rotated pool needs two full host IDs, one per 32-bit half.
enum direct_layout { RECORDED, LOCAL, RESOLVED };
static inline int texture_id(uint64_t h, enum direct_layout layout) {
    return layout == RESOLVED ? (int)(uint32_t)h : (int)((h >> (layout == LOCAL ? 32 : 0)) & 0xfffff);
}
static inline int sampler_id(uint64_t h, enum direct_layout layout) {
    return layout == RESOLVED ? (int)(h >> 32) : (int)((h >> (layout == LOCAL ? 52 : 20)) & 0xfff);
}

static void resolve_handles(const vka_bstate *s, const uint64_t *src, uint64_t *dst, int n) {
    for (int i = 0; i < n; i++) {
        uint32_t local = src[i] >> 32, recorded = (uint32_t)src[i];
        unsigned tid = local ? ubo_tex_id(s, local) : recorded & 0xfffff;
        unsigned sid = local ? ubo_samp_id(s, local) : recorded >> 20;
        dst[i] = (uint64_t)sid << 32 | tid;
    }
}

// A slot in a saved command list can predate local handle recording. Its packed ID already
// includes a pool base. Mixed c2 words must be combined in the local sampler namespace.
static unsigned local_sampler(const vka_bstate *s, uint64_t h) {
    if (h >> 32) return h >> 52;
    unsigned sid = (uint32_t)h >> 20;
    return sid ? (sid - (unsigned)s->samp_base) & 0xfff : 0;
}

static inline __attribute__((always_inline)) int samp_of(const vka_bstate *s, const vka_bstate *ids, enum direct_layout layout,
        int st, const dmsh_vk_bind *b, unsigned k, int standalone, unsigned *raw_sampler, vka_read_fn rd, void *ctx) {
    int reg = standalone ? b->reg : b->sreg;
    switch (standalone ? b->kind : b->skind) {
    case DMSH_VK_KIND_SAMP_TEX: return (unsigned)reg < VKA_NTEX ? sampler_id(ids->tex[st][reg], layout) : 0;
    case DMSH_VK_KIND_SAMP: return (unsigned)reg < 128 ? sampler_id(ids->samp[st][reg], layout) : 0;
    case DMSH_VK_KIND_SAMP_ID: return reg > 0 ? reg : 0;
    case DMSH_VK_KIND_SAMP_UBO: {
        unsigned off = standalone ? b->off : b->soff;
        if (b->flags & DMSH_VK_BF_SAMP_RAW) {
            if (!vka_samp_raw) return 0;
            if (!k) *raw_sampler = ubo_word(s, st, reg, off, 4, rd, ctx) & 0xfff;
            uint64_t h = standalone ? (b->soff == 0xffff ? 0 : vka_c2_handle(s, st, b->soff + 8u * k)) :
                         b->kind == DMSH_VK_KIND_TEX_C2A ? vka_c2_handle(s, st, b->off + 8u * k) : vka_tex_slot(s, st, (unsigned)b->reg);
            unsigned local = *raw_sampler | local_sampler(s, h);
            return local ? (int)local + s->samp_base : 0;
        }
        return ubo_samp_id(s, (uint32_t)ubo_word(s, st, reg, off + ubo_elem(b, k), 4, rd, ctx)); }
    case DMSH_VK_KIND_SAMP_C2A: {
        unsigned off = b->off + 8u * k;
        uint64_t tw = vka_c2_handle(ids, st, off);
        if (b->soff == 0xffff) return sampler_id(tw, layout);
        uint64_t sw = vka_c2_handle(ids, st, b->soff);
        if (layout != RESOLVED || !sw || !tw) return sampler_id(tw | sw, layout);
        tw = vka_c2_handle(s, st, off); sw = vka_c2_handle(s, st, b->soff);
        if (!((tw | sw) >> 32)) return sampler_id(tw | sw, RECORDED);
        unsigned id = local_sampler(s, tw) | local_sampler(s, sw);
        return id ? (int)id + s->samp_base : 0; }
    default: return 0;
    }
}

static int refuse(char *why, size_t n, const char *fmt, ...) {
    if (why && n) { va_list ap; va_start(ap, fmt); vsnprintf(why, n, fmt, ap); va_end(ap); }
    return VKA_WALK_REFUSE;
}

static inline __attribute__((always_inline)) int walk(const vka_bstate *s, const vka_bstate *ids, enum direct_layout layout, int st, const dmsh_vk_entry *e, const dmsh_vk_bind *bs, uint32_t ssbo_align, uint64_t dev_align, vka_read_fn rd, void *ctx,
             vka_res *out, int max, int *uses_pool, char *why, size_t whyn) {
    int n = 0;
    for (unsigned i = 0; i < e->bind_count; i++) {
        const dmsh_vk_bind *b = &bs[i];
        if (b->kind == DMSH_VK_KIND_UNKNOWN) return refuse(why, whyn, "binding %u has no placed kind", b->binding);
        if (b->set == DMSH_VK_SET_POOL || b->kind == DMSH_VK_KIND_TEX_POOL || b->kind == DMSH_VK_KIND_SAMP_POOL) {
            if (uses_pool) *uses_pool |= b->kind == DMSH_VK_KIND_IMG_POOL ? VKA_USES_POOL | VKA_USES_IMG_POOL : VKA_USES_POOL;
            continue; }
        unsigned cnt = b->count ? b->count : 1;
        unsigned raw_sampler = 0;
        for (unsigned k = 0; k < cnt; k++) {
            if (n >= max) return refuse(why, whyn, "more than %d descriptors", max);
            vka_res r = {.what = VKA_R_NULL, .desc = b->desc, .flags = b->flags, .dim = b->dim, .binding = b->binding, .elem = (uint16_t)k, .kind = b->kind};
            int reg = b->reg;
            int noslot = (b->flags & DMSH_VK_BF_NOSLOT) || reg < 0;
            switch (b->kind) {
            case DMSH_VK_KIND_CBUF:
                if (!noslot && reg < 16 && s->ubo[st][reg].addr) { r.what = VKA_R_BUF; r.addr = s->ubo[st][reg].addr; r.size = s->ubo[st][reg].size; }
                break;
            case DMSH_VK_KIND_C1: r.what = VKA_R_C1; break;
            case DMSH_VK_KIND_SUPPORT: r.what = VKA_R_SUPPORT; break;
            case DMSH_VK_KIND_DRVCB: r.what = VKA_R_DRV; r.bank = (int16_t)reg; break;
            case DMSH_VK_KIND_SBUF: case DMSH_VK_KIND_UBO_PTR: {
                const vka_range *u = noslot || reg >= 16 ? NULL : b->kind == DMSH_VK_KIND_SBUF ? &s->ssbo[st][reg] : &s->ubo[st][reg];
                if (u && u->addr) { r.what = VKA_R_BUF; r.addr = u->addr; r.size = u->size; }
                break; }
            case DMSH_VK_KIND_SBUF_UBO: {
                uint64_t a = noslot ? 0 : ubo_word(s, st, reg, b->off, 8, rd, ctx);
                if (a) { r.what = VKA_R_BUF; r.addr = a; r.size = 0; }   // the size is not known: to the end of the chunk
                break; }
            case DMSH_VK_KIND_TEX: case DMSH_VK_KIND_TBUF: case DMSH_VK_KIND_TEX_UBO: case DMSH_VK_KIND_TEX_C2A: {
                uint32_t word = b->kind == DMSH_VK_KIND_TEX_UBO && !noslot ? (uint32_t)ubo_word(s, st, reg, b->off + ubo_elem(b, k), 4, rd, ctx) : 0;
                int tid = b->kind == DMSH_VK_KIND_TEX_UBO ? ubo_tex_id(s, word)
                        : b->kind == DMSH_VK_KIND_TEX_C2A ? texture_id(vka_c2_handle(ids, st, b->off + 8u * k), layout)
                        : noslot ? 0 : texture_id(vka_tex_slot(ids, st, (unsigned)reg), layout);
                int sid = b->skind ? samp_of(s, ids, layout, st, b, k, 0, &raw_sampler, rd, ctx) : 0;
                if ((word >> 20) && b->skind == DMSH_VK_KIND_SAMP) {
                    // SeparateSamplerHandle ORs the two guest words (TextureHandle.ReadPackedId).
                    // The separate sampler already carries its host pool base. Combine local IDs first.
                    uint32_t local = sid ? (uint32_t)(sid - s->samp_base) & 0xfffu : 0;
                    sid = ubo_samp_id(s, word | (local << 20));
                }
                if (tid) { r.what = VKA_R_TEX; r.tid = tid; r.sid = sid; }
                break; }
            case DMSH_VK_KIND_IMG: {
                int tid = noslot || reg >= 32 ? 0 : texture_id(ids->img[st][reg], layout);
                if (tid) { r.what = VKA_R_IMG; r.tid = tid; }
                break; }
            case DMSH_VK_KIND_IMG_UBO: {   // the image handle the game keeps in its uniform buffer (Unreal Engine 5 on the Switch 2: c[3]), read at bind time as tex_ubo's
                int tid = noslot ? 0 : ubo_tex_id(s, (uint32_t)ubo_word(s, st, reg, b->off + ubo_elem(b, k), 4, rd, ctx));
                if (tid) { r.what = VKA_R_IMG; r.tid = tid; }
                break; }
            case DMSH_VK_KIND_SAMP: case DMSH_VK_KIND_SAMP_TEX: case DMSH_VK_KIND_SAMP_ID: case DMSH_VK_KIND_SAMP_UBO: case DMSH_VK_KIND_SAMP_C2A: {
                int sid = noslot && b->kind != DMSH_VK_KIND_SAMP_C2A ? 0 : samp_of(s, ids, layout, st, b, k, 1, &raw_sampler, rd, ctx);
                if (sid) { r.what = VKA_R_TEX; r.sid = sid; }
                break; }
            case DMSH_VK_KIND_GMEM_MAP: r.what = VKA_R_GMEM_MAP; break;
            case DMSH_VK_KIND_GMEM_LOG: r.what = VKA_R_GMEM_LOG; break;
            case DMSH_VK_KIND_SHARED_SPILL:
                if (!b->bytes || b->bytes % 4) return refuse(why, whyn, "binding %u: shared memory spill of %u bytes a slice", b->binding, b->bytes);
                r.what = VKA_R_SHARED_SPILL; r.size = b->bytes; break;
            default: return refuse(why, whyn, "binding %u: kind %u", b->binding, b->kind);
            }
            if (r.what == VKA_R_BUF && r.desc == 7 /* VK_DESCRIPTOR_TYPE_STORAGE_BUFFER */) {
                if (ssbo_align) { uint64_t d = r.addr & (ssbo_align - 1); r.addr -= d; if (r.size) r.size += d; }   // the shader adds the difference back
                else if (dev_align && (r.addr & (dev_align - 1)))
                    return refuse(why, whyn, "storage buffer (binding %u, slot %d) at %#llx is not %llu-byte aligned (a library built before ssbo_align)", b->binding, reg, (unsigned long long)r.addr, (unsigned long long)dev_align);
            }
            out[n++] = r;
        }
    }
    return n;
}

static void resolve_stage(const vka_bstate *s, int st, vka_bstate *ids) {
    resolve_handles(s, s->tex[st], ids->tex[st], VKA_NTEX);
    resolve_handles(s, s->samp[st], ids->samp[st], 128);
    resolve_handles(s, s->img[st], ids->img[st], 32);
}

// Queue switches and saved prepasses copy state by value. Stage stamps identify those copies
// as well as binds, so a cached row can only be used with the handles and bases that made it.
static vka_bstate resolved;
static struct { uint64_t stamp; int tex_base, samp_base; } cached[VKA_NSTAGE];

void vka_update_direct(const vka_bstate *s, int st, uint64_t before, uint64_t after, int kind, int first, int count) {
    if (!before || cached[st].stamp != before || cached[st].tex_base != s->tex_base || cached[st].samp_base != s->samp_base) return;
    const uint64_t *src = kind == DMSH_VK_KIND_TEX ? s->tex[st] : kind == DMSH_VK_KIND_SAMP ? s->samp[st] : s->img[st];
    uint64_t *dst = kind == DMSH_VK_KIND_TEX ? resolved.tex[st] : kind == DMSH_VK_KIND_SAMP ? resolved.samp[st] : resolved.img[st];
    resolve_handles(s, src + first, dst + first, count);
    cached[st].stamp = after;
}

int vka_walk_stage(const vka_bstate *s, int st, const dmsh_vk_entry *e, const dmsh_vk_bind *bs, uint32_t ssbo_align, uint64_t dev_align, vka_read_fn rd, void *ctx,
                   vka_res *out, int max, int *uses_pool, char *why, size_t whyn, uint64_t stamp, int all_local) {
    if ((unsigned)st >= VKA_NSTAGE) return refuse(why, whyn, "NVN stage %d", st);
    if (!vka_direct_pools)
        return walk(s, s, RECORDED, st, e, bs, ssbo_align, dev_align, rd, ctx, out, max, uses_pool, why, whyn);
    if (all_local && !(s->tex_base | s->samp_base))
        return walk(s, s, LOCAL, st, e, bs, ssbo_align, dev_align, rd, ctx, out, max, uses_pool, why, whyn);
    if (!stamp || cached[st].stamp != stamp || cached[st].tex_base != s->tex_base || cached[st].samp_base != s->samp_base) {
        resolve_stage(s, st, &resolved);
        cached[st] = (__typeof__(cached[st])){stamp, s->tex_base, s->samp_base};
    }
    return walk(s, &resolved, RESOLVED, st, e, bs, ssbo_align, dev_align, rd, ctx, out, max, uses_pool, why, whyn);
}

int vka_walk(const vka_bstate *s, int st, const dmsh_vk_entry *e, const dmsh_vk_bind *bs, uint32_t ssbo_align, uint64_t dev_align, vka_read_fn rd, void *ctx,
             vka_res *out, int max, int *uses_pool, char *why, size_t whyn) {
    if ((unsigned)st >= VKA_NSTAGE) return refuse(why, whyn, "NVN stage %d", st);
    if (!vka_direct_pools)
        return walk(s, s, RECORDED, st, e, bs, ssbo_align, dev_align, rd, ctx, out, max, uses_pool, why, whyn);
    vka_bstate ids;
    resolve_stage(s, st, &ids);
    return walk(s, &ids, RESOLVED, st, e, bs, ssbo_align, dev_align, rd, ctx, out, max, uses_pool, why, whyn);
}

static uint32_t driver_handle(const vka_bstate *s, uint64_t h, int pool, enum direct_layout layout) {
    if (layout == LOCAL || (layout == RESOLVED && h >> 32)) return (uint32_t)(h >> 32);
    uint32_t word = (uint32_t)h;
    if (!pool) return word;
    uint32_t t = word & 0xfffff, p = word >> 20;
    return (t ? t - s->tex_base : 0) | ((p ? p - s->samp_base : 0) << 20);
}

static int c0_ssbo_base(int st) { return st == 0 ? DMSH_C0_SSBO_VS : st == 1 ? DMSH_C0_SSBO_PS : st == 2 ? DMSH_C0_SSBO_GS : st == 4 ? DMSH_C0_SSBO_DS : st == 5 ? DMSH_C0_SSBO_CS : st == 6 ? DMSH_C0_SSBO_TS : st == 7 ? DMSH_C0_SSBO_MS : -1; }

// The pixel stage's sample table (nvn_mtl.m c0_sample_rows): one byte per sample, x in the low nibble and y in the high one in 1/16 pixel, at Vulkan's standard sample locations.
// NVN2's table holds each nibble as a signed offset from the pixel centre: the corner form with bit 3 flipped, 0x00 for one sample. Its shaders flip it back ((byte ^ 0x88) nibbles / 16 - 0.5),
// so the corner form put every sample position, and the motion the materials write from it, half a pixel off (Swap2-Native, from nxnative 224ecb18; Resident Evil 4 has the same readers)
static void c0_sample_rows(uint8_t *d, uint32_t samples, int nvn2) {
    static const uint8_t pos[5][16] = {
        {0x88},
        {0xCC, 0x44},
        {0x26, 0x6E, 0xA2, 0xEA},
        {0x59, 0xB7, 0x9D, 0x35, 0xD3, 0x71, 0xFB, 0x1F},
        {0x99, 0x57, 0xA5, 0x7C, 0x63, 0xDA, 0xBD, 0x3B, 0xE6, 0x18, 0x24, 0xC2, 0x80, 0x4F, 0xFE, 0x01},
    };
    if (samples < 1 || samples > 16 || (samples & (samples - 1))) samples = 1;
    int l = __builtin_ctz(samples);
    uint32_t info[4] = {samples - 1, (uint32_t)l, 0, 0};
    _Static_assert(DMSH_C0_SAMPLE_BYTES == sizeof pos[0], "the sample table's size");
    for (int i = 0; i < DMSH_C0_SAMPLE_BYTES; i++) d[DMSH_C0_SAMPLE_TABLE + i] = (uint8_t)(pos[l][i] ^ (nvn2 && i < (int)samples ? 0x88 : 0));
    memcpy(d + DMSH_C0_SAMPLE_INFO, info, sizeof info);
}

size_t vka_drv_size(int st, int bank) { return bank == DMSH_PUSH_BANK ? nvn_push_size(st == 5) : DMSH_DRV_SIZE; }
static inline __attribute__((always_inline)) void driver_c2(const vka_bstate *s, int st, int pool, uint8_t *d, enum direct_layout layout) {
    // A shader that reads the pools indexes them with the IDs it reads, which are the bound pool's own: its c2 holds the handles as the game bound them, without the bases
    const uint64_t *tx = s->tex[st], *im = s->img[st];
    for (int r = 0; r < DMSH_C2_IMG_SLOTS; r++) { uint32_t ih = driver_handle(s, im[r], 0, layout); memcpy(d + DMSH_C2_IMG + DMSH_C2_ROW * r, &ih, 4); }
    for (int r = 0; r < DMSH_C2_TEX_SLOTS; r++) {   // a combined slot past 31 is written when it is bound and the image slot it shares is not
        if (r >= 32 && (!tx[r] || (r - 32 < DMSH_C2_IMG_SLOTS && im[r - 32]))) continue;
        uint32_t v = driver_handle(s, tx[r], pool, layout); memcpy(d + DMSH_C2_TEX + DMSH_C2_ROW * r, &v, 4);
    }
    for (int r = 0; r < DMSH_C2_SEP_SLOTS; r++) { uint64_t h = tx[DMSH_SEPTEX_SLOT0 + r]; uint32_t v = driver_handle(s, h, pool, layout); memcpy(d + DMSH_C2_SEPTEX + DMSH_C2_ROW * r, &v, 4); }
    for (int r = 0; r < DMSH_C2_SEP_SLOTS; r++) { uint64_t h = s->samp[st][r]; uint32_t v = driver_handle(s, h, pool, layout); memcpy(d + DMSH_C2_SAMP + DMSH_C2_ROW * r, &v, 4); }
}
void vka_drv_fill_stage(const vka_bstate *s, int st, int bank, int pool, uint8_t *d, int all_local) {
    if (bank == DMSH_PUSH_BANK) { memcpy(d, st == 5 ? s->push.compute : s->push.graphics, nvn_push_size(st == 5)); return; }
    memset(d, 0, DMSH_DRV_SIZE);
    if (bank == 0) {
        int base = c0_ssbo_base(st);
        if (base >= 0) for (int r = 0; r < DMSH_C0_SSBO_SLOTS; r++) {
            uint64_t a = s->ssbo[st][r].addr; uint32_t n = (uint32_t)s->ssbo[st][r].size;
            memcpy(d + base + DMSH_C0_ROW * r, &a, 8); memcpy(d + base + DMSH_C0_ROW * r + 8, &n, 4);
        }
        if (st != 5) { const float max_point = 2047.0f; memcpy(d + DMSH_C0_POINT_SIZE, &max_point, 4); memcpy(d + DMSH_C0_BASE_INSTANCE, &s->base_instance, 4); }
        if (st == 7) {
            _Static_assert(VKA_C0_MESH_GROUPS_X + 4 <= DMSH_DRV_SIZE, "the 3D mesh draw's count lies in the driver segment");
            memcpy(d + VKA_C0_MESH_GROUPS_X, &s->mesh_x, 4);
        }
        if (st == 1) c0_sample_rows(d, s->samples, s->nvn2 != 0);
        if (st == 5) {
            memcpy(d + DMSH_C0_DISPATCH, s->dispatch, 12);
            // NVN2's compute driver segment keeps the counts at c0 + 4 too (x, y, z), below the per-shader layout the translator remaps from 0x10 (InstEmitAmpere.AMapC0):
            // a shader that indexes by them reads 0 otherwise and every workgroup of a column writes the same entry (upstream nxnative 0a759de7: nvn_mtl.m encode_args_; Fire Emblem Fortune's Weave's light culling)
            if (s->nvn2) memcpy(d + DMSH_C0_DISPATCH_NVN2, s->dispatch, 12);
            for (int r = 0; r < DMSH_C0_CS_UBO_SLOTS; r++) {
                uint64_t a = s->ubo[5][r].addr; uint32_t n = (uint32_t)s->ubo[5][r].size;
                memcpy(d + DMSH_C0_CS_UBO + DMSH_C0_ROW * r, &a, 8); memcpy(d + DMSH_C0_CS_UBO + DMSH_C0_ROW * r + 8, &n, 4);
            }
        }
    } else if (bank == 2) {
        if (!vka_direct_pools) driver_c2(s, st, pool, d, RECORDED);
        else if (all_local) driver_c2(s, st, pool, d, LOCAL);
        else driver_c2(s, st, pool, d, RESOLVED);
    }
}

void vka_drv_fill(const vka_bstate *s, int st, int bank, int pool, uint8_t *d) {
    vka_drv_fill_stage(s, st, bank, pool, d, 0);
}

void vka_support_fill(uint8_t *d, size_t n) {
    memset(d, 0, n);
    for (size_t o = 192; o + 4 <= n && o < 192 + 16 * 73; o += 16) { const float one = 1.0f; memcpy(d + o, &one, 4); }   // render_scale[73] (nvn_mtl.m support_buf)
}
