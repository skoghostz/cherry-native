// What each slot of the pool tables holds (vka_tex.c "What each slot of the pool tables holds"): a slot is written only when the view it would get differs from the one it
// holds, judged by the view handle and its image's serial (a view handle may be reused once its image is gone; a serial never is). Pure C, no Vulkan: the unit test
// dm/host/tests/t_android_poolslot.c checks it
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const void *v; uint64_t serial; } vkps_ent;
// own, next, prev: the slots that hold a view of one image, as a chain from the image's own field (vkps_link; 0 ends it): when the image goes, its slots are found without a
// walk of the tables (vkps_let). full: the set's slot was written with a view and not with a placeholder since; dim: the includer's, its shape. Kept apart from the entries and
// made at the first link: a device that links none (DM_VK_POOL_SLOT_RETIRE=0) has no memory for them
typedef struct { uint32_t *own, next, prev; uint8_t full, dim; } vkps_lnk;
typedef struct { vkps_ent *e; uint32_t n; uint64_t writes, changes; vkps_lnk *x; uint32_t nx; } vkps;   // one table (a binding of the pool set)

// Slot id will hold view v of the image with serial: 1 = write it (another view than it holds, or nothing known), 0 = it holds that view already. *old: the view it held
// (NULL: none known); a write over a known view counts as a change (a slot rewritten under parts that may read it)
static inline int vkps_put(vkps *t, uint32_t id, const void *v, uint64_t serial, const void **old) {
    if (old) *old = NULL;
    if (!v) return 0;
    if (id >= t->n) {
        uint32_t n = t->n ? t->n : 1024; while (n <= id) n *= 2;
        vkps_ent *a = realloc(t->e, (size_t)n * sizeof *a); if (!a) return 1;
        memset(a + t->n, 0, (size_t)(n - t->n) * sizeof *a); t->e = a; t->n = n;
    }
    vkps_ent *s = &t->e[id];
    if (s->v == v && s->serial == serial) return 0;
    if (old) *old = s->v;
    if (s->v) t->changes++;
    s->v = v; s->serial = serial; t->writes++;
    return 1;
}
// 3DECKER-NX: a slot's number in a chain: its table (0-3) in the low two bits
static inline vkps_lnk *vkps_at(vkps *t, uint32_t ref) { return ref && (ref >> 2) < t[ref & 3].nx ? &t[ref & 3].x[ref >> 2] : NULL; }
static inline void vkps_unlink(vkps *t, uint32_t ref) {
    vkps_lnk *s = vkps_at(t, ref); if (!s || !s->own) return;
    vkps_lnk *p = vkps_at(t, s->prev), *n = vkps_at(t, s->next);
    if (p) p->next = s->next; else *s->own = s->next;
    if (n) n->prev = s->prev;
    s->own = NULL; s->next = s->prev = 0;
}
// Slot id of table b (t: the tables) holds a view of the image whose chain starts at *head (NULL: the null view, no image's, or no chains are kept)
static inline void vkps_link(vkps *t, uint32_t b, uint32_t id, uint32_t *head) {
    uint32_t ref = id << 2 | b;
    if (head && id < t[b].n && id >= t[b].nx) {   // (as many as the table has entries; without memory the slot is in no chain)
        vkps_lnk *a = realloc(t[b].x, (size_t)t[b].n * sizeof *a); if (!a) return;
        memset(a + t[b].nx, 0, (size_t)(t[b].n - t[b].nx) * sizeof *a); t[b].x = a; t[b].nx = t[b].n;
    }
    vkps_lnk *s = vkps_at(t, ref); if (!s || s->own == head) return;
    vkps_unlink(t, ref);
    if (!head) return;
    s->own = head; s->next = *head; s->prev = 0; s->full = 1;
    vkps_lnk *n = vkps_at(t, *head); if (n) n->prev = ref;
    *head = ref;
}
// The slots of the chain at *from are the chain at *to's now, which is empty (an image's views given to another holder)
static inline void vkps_give(vkps *t, uint32_t *from, uint32_t *to) {
    vkps_lnk *s; for (uint32_t ref = *from; (s = vkps_at(t, ref)); ref = s->next) s->own = to;
    *to = *from; *from = 0;
}
static inline void vkps_each(vkps *t, uint32_t ref, void (*fn)(uint32_t b, uint32_t id)) { for (vkps_lnk *s; (s = vkps_at(t, ref)); ref = s->next) fn(ref & 3, ref >> 2); }
// The image goes: what each of its slots holds is forgotten (the next write is never left out, even with the same handle: a new image of the same texture has the same
// serial and may get the freed handle) and the slot is given to fn, which has it written again. Returns how many
static inline unsigned vkps_let(vkps *t, uint32_t *head, void (*fn)(uint32_t b, uint32_t id)) {
    unsigned k = 0;
    for (uint32_t ref; (ref = *head); k++) {
        if (!vkps_at(t, ref)) { *head = 0; break; }
        vkps_ent *s = &t[ref & 3].e[ref >> 2]; vkps_unlink(t, ref); s->v = NULL; s->serial = 0; fn(ref & 3, ref >> 2);
    }
    return k;
}
static inline void vkps_free(vkps *t) { free(t->e); free(t->x); memset(t, 0, sizeof *t); }
