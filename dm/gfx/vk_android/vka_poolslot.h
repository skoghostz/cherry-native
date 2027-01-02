// What each slot of the pool tables holds (vka_tex.c "What each slot of the pool tables holds"): a slot is written only when the view it would get differs from the one it
// holds, judged by the view handle and its image's serial (a recreated backing can reuse both, so clear stale slots explicitly). Pure C, no Vulkan: the unit test
// dm/host/tests/t_android_poolslot.c checks it
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const void *v; uint64_t serial; } vkps_ent;
typedef struct { vkps_ent *e; uint32_t n; uint64_t writes, changes; } vkps;   // one table (a binding of the pool set)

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
// Explicit null update for a known populated slot. The caller must submit this write.
static inline int vkps_clear(vkps *t, uint32_t id, const void **old) {
    if (old) *old = NULL;
    if (id >= t->n || !t->e[id].v) return 0;
    if (old) *old = t->e[id].v;
    t->e[id] = (vkps_ent){0};
    t->writes++; t->changes++;
    return 1;
}
static inline void vkps_free(vkps *t) { free(t->e); memset(t, 0, sizeof *t); }
// The serial of the image slot id names (0: the null view, or nothing written yet)
static inline uint64_t vkps_serial(const vkps *t, uint32_t id) { return id < t->n ? t->e[id].serial : 0; }
// A slot that names an image is about to name another one (a texture ID registered again with a new texture). Every part already handed to the GPU reads the slot when it
// runs, not when it was recorded, so a part older than the one that holds the new image's first content would sample it before that content. 1 = put the write off until
// such parts are done (fence first - 1). old, serial: the slot's image and the new one (0: the null view); first: the fence of the part that holds the new image's first
// content (0: not known); done: the newest fence done. A slot that held the null view, or gets it, is written at once: it read 0 before or reads 0 after
static inline int vkps_late(uint64_t old, uint64_t serial, uint64_t first, uint64_t done) { return old && serial && old != serial && first && done + 1 < first; }
// The same for a texture that keeps its serial while its image or its finest level changes (a streamed texture whose pages the game mapped): v: the view the slot would get,
// swap: the fence of the part that holds the new levels' content (0: none). Written at once, the parts before that one sampled levels still empty: black for a frame
static inline int vkps_late_view(const vkps *t, uint32_t id, const void *v, uint64_t serial, uint64_t swap, uint64_t done) {
    return id < t->n && v && t->e[id].v && t->e[id].v != v && serial && t->e[id].serial == serial && swap && done + 1 < swap;
}
