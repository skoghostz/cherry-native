//     (x%64/32)·256 + (y%8/2)·64 + (x%32/16)·32 + (y%2)·16 + x%16
// Tegra X1 block-linear layout (public descriptions: deko3d / Ryujinx BlockLinearLayout):
//   GOB = 64 bytes × 8 rows = 512 bytes; offset of (x byte, y row) within a GOB =
//     (x%64/32)·256 + (y%8/2)·64 + (x%32/16)·32 + (y%2)·16 + x%16
//   The Switch 2 (NVN2) orders a GOB's 16-byte pieces otherwise: (x%64/32)·256 + (y%8/4)·128 + (x%32/16)·64 + (y%4/2)·32 + (y%2)·16 + x%16 (nvn_gob_switch2)
//   block = 1 GOB wide × 2^tileH GOBs high × 2^tileD GOBs deep, ordered y first then z within a block; blocks fill the level in x → y → z row-major order.
// Level / layer start offsets and the actual block height and block depth of this level come from nvn_tex.c; here we only do intra-level addressing and copying.
#include "nvn_deswizzle.h"
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

int nvn_gob_switch2;   // see nvn_deswizzle.h

static uint32_t gob_off(uint32_t x, uint32_t y) {
    if (nvn_gob_switch2) return (x % 64 / 32) * 256 + (y % 8 / 4) * 128 + (x % 32 / 16) * 64 + (y % 4 / 2) * 32 + (y % 2) * 16 + x % 16;
    return (x % 64 / 32) * 256 + (y % 8 / 2) * 64 + (x % 32 / 16) * 32 + (y % 2) * 16 + x % 16;
}

uint64_t nvn_bl_offset(uint32_t x, uint32_t y, uint32_t z, uint32_t row_bytes, uint32_t rows, unsigned th, unsigned td) {
    uint32_t bh = 1u << th, bd = 1u << td;
    uint64_t gobs_x = (row_bytes + 63) / 64, blocks_y = (rows + 8 * bh - 1) / (8 * bh);
    uint64_t block = 512ull * bh * bd;                                  // bytes in one block
    return (z / bd) * gobs_x * blocks_y * block                        // which block layer (along depth)
         + (y / (8 * bh)) * gobs_x * block                             // which block row
         + (x / 64) * block                                            // which block column
         + ((z % bd) * bh + (y % (8 * bh)) / 8) * 512ull               // which GOB within the block
         + gob_off(x, y);
}

static uint32_t mip(uint32_t s, unsigned l) { s >>= l; return s ? s : 1; }

// Geometry of this level: width-in-blocks byte count, block row count, slice count, and where this level and layer starts in storage; returns -1 for unsupported textures
int nvn_deswizzle_geom(const nvn_texdesc *d, unsigned level, unsigned layer,
                       uint32_t *row_bytes, uint32_t *rows, uint32_t *slices, uint64_t *base, unsigned *th, unsigned *td, uint32_t *bpb) {
    if (d->target == 5 || d->target == 6 || d->target == 10 || (d->flags & 0x50) || d->samples > 1) return -1;   // MS / BUFFER / LINEAR / LINEAR_RENDER_TARGET
    int bw, bh; *bpb = (uint32_t)nvn_fmt_bpb(d->format, &bw, &bh);
    if (!*bpb || level >= (d->levels ? d->levels : 1)) return -1;
    nvn_texlayout L; nvn_tex_layout(d, &L);
    if (layer >= L.layers) return -1;
    int one_d = d->target == 0 || d->target == 3;
    uint32_t w = mip(d->width, level), h = one_d ? 1 : mip(d->height, level);
    *slices = d->target == 2 ? mip(d->depth ? d->depth : 1, level) : 1;
    *row_bytes = (w + bw - 1) / bw * *bpb; *rows = (h + bh - 1) / bh;
    *base = (uint64_t)layer * L.layer_size + nvn_tex_level_offset(d, level);
    nvn_tex_level_tiles(d, level, th, td);
    return 0;
}

// box: slices [z0, z1) and block rows [y0, y1) only, packed in lin (the box's first row of its first slice at lin); else every slice, each row at its place in the level
static int move(const nvn_texdesc *d, unsigned level, unsigned layer, uint8_t *bl, uint8_t *lin, size_t pitch, int to_linear, uint32_t y0, uint32_t y1, uint32_t z0, uint32_t z1, int box) {
    uint32_t row_bytes, rows, slices, bpb; uint64_t base; unsigned th, td;
    if (nvn_deswizzle_geom(d, level, layer, &row_bytes, &rows, &slices, &base, &th, &td, &bpb)) return -1;
    if (pitch < row_bytes) return -1;
    bl += base; uint32_t lb = nvn_tex_level_gobs(d, level) * 64;   // the row as laid out (padded in the tiled levels of a sparse texture or a packaged layout with width alignment)
    if (lb < row_bytes) lb = row_bytes;
    // Hoist nvn_bl_offset's slice and row terms out of the segment loop. The block height and depth are powers of two,
    // so their division / remainder become shifts and masks. At x = 16*j the block column is j >> 2, and the segment
    // has one of four positions inside the GOB (x%64 = 0/16/32/48 -> 0/32/256/288); the y part depends only on y%8.
    static const uint16_t kox1[4] = {0, 32, 256, 288};                        // x%16 is always 0 here: segments start at multiples of 16
    static const uint16_t koy1[8] = {0, 16, 64, 80, 128, 144, 192, 208};      // (y%8/2)*64 + (y%2)*16
    static const uint16_t kox2[4] = {0, 64, 256, 320};                        // the Switch 2's order (gob_off): x%32/16 at 64
    static const uint16_t koy2[8] = {0, 16, 32, 48, 128, 144, 160, 176};      // (y%8/4)*128 + (y%4/2)*32 + (y%2)*16
    const uint16_t *kox = nvn_gob_switch2 ? kox2 : kox1, *koy = nvn_gob_switch2 ? koy2 : koy1;
    uint32_t bh = 1u << th, bd = 1u << td;
    uint64_t block = 512ull * bh * bd, gobs_x = (uint64_t)(lb + 63) >> 6, blocks_y = ((uint64_t)rows + 8 * bh - 1) >> (3 + th);
    uint32_t ye = y1 < rows ? y1 : rows, brows = ye > y0 ? ye - y0 : 0;
    // One GOB row (8 block rows) at a time, its GOB columns in order: each GOB's 512 bytes are read through and its rows' 64-byte runs written straight along up to 8 rows.
    // The row-by-row walk took each 16-byte piece from another GOB a block apart (8 KiB for a 2048-wide BC7 level); on the Thor this order runs 1.3-4.4 times as fast with
    // the same bytes (dsbench, 2026-12-07). A row's last GOB column may be partial: its 16-byte pieces up to the row's end, the last one cut (an R8 or RGB row's tail)
    uint32_t full_gx = row_bytes >> 6, left = row_bytes & 63;
    for (uint32_t z = z0; z < slices && z < z1; z++) {
        uint64_t zb = (uint64_t)(z >> td) * gobs_x * blocks_y * block + (uint64_t)(z & (bd - 1)) * bh * 512;
        uint8_t *zl = box ? lin + (size_t)(z - z0) * brows * pitch : lin + (size_t)z * rows * pitch;   // row r of this slice: zl + (r - yo) * pitch
        uint32_t yo = box ? y0 : 0;
        for (uint32_t y = y0; y < ye;) {
            uint32_t g8 = y & ~7u, ya = y - g8, yb = ye - g8 < 8 ? ye - g8 : 8;   // rows [g8 + ya, g8 + yb) of the GOB row starting at g8
            uint8_t *g = bl + zb + (uint64_t)(g8 >> (3 + th)) * gobs_x * block + (uint64_t)((g8 & (8 * bh - 1)) >> 3) * 512;
            for (uint32_t gx = 0; gx < full_gx; gx++) {
                uint8_t *gob = g + (size_t)gx * block;
                if (to_linear) {
                    if (gx + 4 < full_gx) __builtin_prefetch(gob + block * 4, 0, 0);
                    for (uint32_t k = ya; k < yb; k++) {
                        uint8_t *o = zl + (size_t)(g8 + k - yo) * pitch + ((size_t)gx << 6), *s = gob + koy[k];
#if defined(__aarch64__)
                        uint8x16_t v0 = vld1q_u8(s + kox[0]);
                        uint8x16_t v1 = vld1q_u8(s + kox[1]);
                        uint8x16_t v2 = vld1q_u8(s + kox[2]);
                        uint8x16_t v3 = vld1q_u8(s + kox[3]);
                        vst1q_u8(o + 0, v0); vst1q_u8(o + 16, v1); vst1q_u8(o + 32, v2); vst1q_u8(o + 48, v3);
#else
                        memcpy(o, s + kox[0], 16); memcpy(o + 16, s + kox[1], 16); memcpy(o + 32, s + kox[2], 16); memcpy(o + 48, s + kox[3], 16);
#endif
                    }
                } else {
                    if (gx + 4 < full_gx) __builtin_prefetch(gob + block * 4, 1, 0);
                    for (uint32_t k = ya; k < yb; k++) {
                        uint8_t *o = zl + (size_t)(g8 + k - yo) * pitch + ((size_t)gx << 6), *s = gob + koy[k];
#if defined(__aarch64__)
                        uint8x16_t v0 = vld1q_u8(o + 0);
                        uint8x16_t v1 = vld1q_u8(o + 16);
                        uint8x16_t v2 = vld1q_u8(o + 32);
                        uint8x16_t v3 = vld1q_u8(o + 48);
                        vst1q_u8(s + kox[0], v0); vst1q_u8(s + kox[1], v1); vst1q_u8(s + kox[2], v2); vst1q_u8(s + kox[3], v3);
#else
                        memcpy(s + kox[0], o, 16); memcpy(s + kox[1], o + 16, 16); memcpy(s + kox[2], o + 32, 16); memcpy(s + kox[3], o + 48, 16);
#endif
                    }
                }
            }
            if (left)
                for (uint32_t k = ya; k < yb; k++)
                    for (uint32_t q = 0; q * 16 < left; q++) {
                        uint8_t *o = zl + (size_t)(g8 + k - yo) * pitch + ((size_t)full_gx << 6) + q * 16, *s = g + (size_t)full_gx * block + koy[k] + kox[q];
                        size_t n = left - q * 16 < 16 ? left - q * 16 : 16;
                        if (to_linear) memcpy(o, s, n); else memcpy(s, o, n);
                    }
            y = g8 + yb;
        }
    }
    return 0;
}

int nvn_deswizzle(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, void *dst, size_t dst_pitch) {
    return move(d, level, layer, (uint8_t *)src, (uint8_t *)dst, dst_pitch, 1, 0, UINT32_MAX, 0, UINT32_MAX, 0);
}
int nvn_deswizzle_rows(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, void *dst, size_t dst_pitch, uint32_t y0, uint32_t y1) {
    return move(d, level, layer, (uint8_t *)src, (uint8_t *)dst, dst_pitch, 1, y0, y1, 0, UINT32_MAX, 0);
}
int nvn_deswizzle_box(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, void *dst, size_t dst_pitch, uint32_t y0, uint32_t y1, uint32_t z0, uint32_t z1) {
    return move(d, level, layer, (uint8_t *)src, (uint8_t *)dst, dst_pitch, 1, y0, y1, z0, z1, 1);
}
int nvn_deswizzle_block_rows(const nvn_texdesc *d, unsigned level) {
    uint32_t row_bytes, rows, slices, bpb; uint64_t base; unsigned th, td;
    return nvn_deswizzle_geom(d, level, 0, &row_bytes, &rows, &slices, &base, &th, &td, &bpb) ? -1 : (int)rows;
}
int nvn_deswizzle_bands(const nvn_texdesc *d, unsigned level, uint32_t *band_rows, uint64_t *band_bytes) {
    uint32_t row_bytes, rows, slices, bpb; uint64_t base; unsigned th, td;
    if (d->target == 2 || nvn_deswizzle_geom(d, level, 0, &row_bytes, &rows, &slices, &base, &th, &td, &bpb)) return -1;
    uint32_t lb = nvn_tex_level_gobs(d, level) * 64; if (lb < row_bytes) lb = row_bytes;   // as move() lays rows out
    *band_rows = 8u << th; *band_bytes = (uint64_t)((lb + 63) / 64) * (512ull << th);
    return 0;
}
int nvn_deswizzle_bands3d(const nvn_texdesc *d, unsigned level, uint32_t *band_rows, uint32_t *band_slices, uint64_t *band_bytes) {
    uint32_t row_bytes, rows, slices, bpb; uint64_t base; unsigned th, td;
    if (d->target != 2 || nvn_deswizzle_geom(d, level, 0, &row_bytes, &rows, &slices, &base, &th, &td, &bpb)) return -1;
    uint32_t lb = nvn_tex_level_gobs(d, level) * 64; if (lb < row_bytes) lb = row_bytes;   // as move() lays rows out
    *band_rows = 8u << th; *band_slices = 1u << td; *band_bytes = (uint64_t)((lb + 63) / 64) * (512ull << th << td);
    return 0;
}
int nvn_swizzle(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, size_t src_pitch, void *dst) {
    return move(d, level, layer, (uint8_t *)dst, (uint8_t *)src, src_pitch, 0, 0, UINT32_MAX, 0, UINT32_MAX, 0);
}
