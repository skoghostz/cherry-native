// A render pass's renderArea bound to viewport 0 intersected with the scissor (vka_draw.c rp_begin, rp_area_fits; DM_VK_RP_AREA=2). On a tiler every pixel of the
// renderArea is loaded into tile memory and stored back for each pass that loads its attachments, drawn or not: a game that renders at a dynamic resolution into the corner
// of a larger target (ELDEN RING Tarnished Edition's 1152x648 inside 1920x1080) or into one tile of a shadow atlas pays for the whole target. Such games leave the scissor
// open and bound their drawing with the viewport. The area keeps its origin at {0, 0} (its far corner moves in), so every consumer of the area's offset is unchanged.
// Free of Vulkan, so the unit test builds it on any host (dm/host/tests/t_android_rp_area.c)
#ifndef VKA_RP_AREA_H
#define VKA_RP_AREA_H
#include <math.h>
#include <stdint.h>
#include <string.h>

// What a draw can reach. vp: viewport 0 as NVN set it ({x, y, width, height}; a Y flip covers the same [min(y, y + h), max(y, y + h)], so it is taken unflipped, and a zero
// width or height is 1 as the draw sets it); has_vp 0: no viewport, or fragments that can land outside it (points, lines, native mesh, GS / TES, a vertex hook). sc: the scissor
typedef struct { int has_vp; float vp[4]; int has_sc; int32_t sc[4]; } vka_rpa_draw;

// v as an integer in [0, hi]; NaN is 0 (a float past the integer's range converted is undefined behaviour)
static inline int64_t vka_rpa_clampd(double v, uint32_t hi) { return !(v > 0) ? 0 : v >= (double)hi ? (int64_t)hi : (int64_t)v; }
static inline int64_t vka_rpa_clampi(int64_t v, uint32_t hi) { return v < 0 ? 0 : v > (int64_t)hi ? (int64_t)hi : v; }

// The pixels d can reach in a full_w x full_h target, r = {x0, y0, x1, y1} (empty when x1 <= x0 or y1 <= y0): the viewport's covering pixels intersected with the scissor,
// clamped to the target. A NaN far edge reaches nothing (0: empty), a NaN or infinite near one the target's edge (more than the draw reaches: safe either way)
static inline void vka_rpa_rect(const vka_rpa_draw *d, uint32_t full_w, uint32_t full_h, int64_t r[4]) {
    r[0] = 0; r[1] = 0; r[2] = full_w; r[3] = full_h;
    if (d->has_vp) {
        double x = d->vp[0], y = d->vp[1], w = d->vp[2] ? d->vp[2] : 1, h = d->vp[3] ? d->vp[3] : 1;
        double x0 = w < 0 ? x + w : x, x1 = w < 0 ? x : x + w, y0 = h < 0 ? y + h : y, y1 = h < 0 ? y : y + h;
        r[0] = vka_rpa_clampd(floor(x0), full_w); r[1] = vka_rpa_clampd(floor(y0), full_h);
        r[2] = vka_rpa_clampd(ceil(x1), full_w); r[3] = vka_rpa_clampd(ceil(y1), full_h);
    }
    if (d->has_sc) {
        int64_t sx0 = vka_rpa_clampi(d->sc[0], full_w), sy0 = vka_rpa_clampi(d->sc[1], full_h);
        int64_t sx1 = vka_rpa_clampi((int64_t)d->sc[0] + d->sc[2], full_w), sy1 = vka_rpa_clampi((int64_t)d->sc[1] + d->sc[3], full_h);
        r[0] = sx0 > r[0] ? sx0 : r[0]; r[1] = sy0 > r[1] ? sy0 : r[1];
        r[2] = sx1 < r[2] ? sx1 : r[2]; r[3] = sy1 < r[3] ? sy1 : r[3];
    }
}

// The area a pass d opens over a full_w x full_h target takes: 1 and {*aw, *ah} = the far corner of what d reaches when that is not empty and covers at most three
// quarters of the target, else 0 (the whole target)
static inline int vka_rpa_cut(const vka_rpa_draw *d, uint32_t full_w, uint32_t full_h, uint32_t *aw, uint32_t *ah) {
    int64_t r[4]; vka_rpa_rect(d, full_w, full_h, r);
    if (r[2] <= r[0] || r[3] <= r[1] || (uint64_t)r[2] * (uint64_t)r[3] * 4 > (uint64_t)full_w * full_h * 3) return 0;
    *aw = (uint32_t)r[2]; *ah = (uint32_t)r[3];
    return 1;
}

// Whether d stays inside an area {aw, ah} vka_rpa_cut narrowed. A draw that reaches nothing does not fit either: the pass ends and the next one opens over the whole target,
// so the draw's scissor is not clamped to an empty one and its vertex work (storage writes, transform feedback) still runs
static inline int vka_rpa_fits(const vka_rpa_draw *d, uint32_t full_w, uint32_t full_h, uint32_t aw, uint32_t ah) {
    int64_t r[4]; vka_rpa_rect(d, full_w, full_h, r);
    return r[2] > r[0] && r[3] > r[1] && r[2] <= (int64_t)aw && r[3] <= (int64_t)ah;
}

// Which targets a submission keeps at the whole target (vka_draw.c g_miss, which holds each slot's targets): a draw or clear outside a narrowed area is a miss on its targets,
// and from their 2nd miss they are held until the submission ends (vka_rpa_miss_reset). Up to VKA_RPA_MISS_MAX distinct target sets are tracked; if another set misses once
// all slots are in use, every target is held for the rest of the submission (hold_all), so no target's miss count is ever evicted
enum { VKA_RPA_MISS_MAX = 16 };
typedef struct { uint8_t n[VKA_RPA_MISS_MAX]; int hold_all; } vka_rpa_miss;   // n: 0 empty, 1 one miss, 2 held
static inline void vka_rpa_miss_reset(vka_rpa_miss *m) { memset(m, 0, sizeof *m); }
// Whether the targets in slot (-1: in none) keep the whole target
static inline int vka_rpa_miss_held(const vka_rpa_miss *m, int slot) { return m->hold_all || (slot >= 0 && slot < VKA_RPA_MISS_MAX && m->n[slot] >= 2); }
// A miss on the targets in slot (-1: in none). Returns the slot that now counts them (the caller stores the targets there when it is a new one), or -1 when hold_all is set
static inline int vka_rpa_miss_note(vka_rpa_miss *m, int slot) {
    if (m->hold_all) return -1;
    if (slot >= 0 && slot < VKA_RPA_MISS_MAX) { if (m->n[slot] < 2) m->n[slot]++; return slot; }
    for (int i = 0; i < VKA_RPA_MISS_MAX; i++) if (!m->n[i]) { m->n[i] = 1; return i; }
    m->hold_all = 1;
    return -1;
}
#endif
