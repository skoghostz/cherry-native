// The pool tables' slots on the Android replay (dm/gfx/vk_android/vka_poolslot.h): a slot is written only when the view it would get is another than it holds, judged by
// the view handle and its image's serial, and a write over a known view counts as a change (a slot rewritten while parts that may read it are on the GPU)
#include "../../gfx/vk_android/vka_poolslot.h"
#include <stdio.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    vkps t = {0}; const void *old = (const void *)1;
    int a, b; const void *va = &a, *vb = &b;
    CHECK(vkps_put(&t, 5, va, 10, &old) == 1 && old == NULL && t.writes == 1 && t.changes == 0, "a first write: written, no change");
    CHECK(vkps_put(&t, 5, va, 10, &old) == 0 && t.writes == 1, "the same view again: not written");
    CHECK(vkps_put(&t, 5, vb, 10, &old) == 1 && old == va && t.changes == 1, "another view of the same image: written, a change");
    CHECK(vkps_put(&t, 5, vb, 11, &old) == 1 && old == vb && t.changes == 2, "the same handle of a new image (a handle reused after its image went): written");
    CHECK(vkps_put(&t, 5, NULL, 0, &old) == 0 && t.e[5].v == vb, "no view: nothing written, the slot keeps what it holds");
    CHECK(vkps_put(&t, 3000000, va, 1, &old) == 1 && t.n > 3000000 && t.e[5].v == vb && t.e[5].serial == 11, "a high ID: the table grows, earlier slots kept");
    CHECK(vkps_put(&t, 4096, va, 1, NULL) == 1 && vkps_put(&t, 4096, va, 1, NULL) == 0, "without old");
    // A slot's image replaced by a new one (vkps_late): put off only while parts older than the new image's first content are on the GPU
    CHECK(vkps_serial(&t, 5) == 11 && vkps_serial(&t, 6) == 0 && vkps_serial(&t, 0x7fffffff) == 0, "a slot's serial; 0 for a slot never written or beyond the table");
    CHECK(vkps_late(11, 12, 100, 98) == 1, "another image whose first content is in part 100 while part 99 is not done: put off");
    CHECK(vkps_late(11, 12, 100, 99) == 0 && vkps_late(11, 12, 100, 150) == 0, "every older part done: written at once");
    CHECK(vkps_late(0, 12, 100, 98) == 0 && vkps_late(11, 0, 100, 98) == 0, "from or to the null view: written at once");
    CHECK(vkps_late(11, 11, 100, 98) == 0 && vkps_late(11, 12, 0, 98) == 0, "the same image, or a first content not known: written at once");
    // The same texture through another view (a streamed texture's finer levels)
    CHECK(vkps_late_view(&t, 5, va, 11, 100, 98) == 1, "new levels filled in part 100 while part 99 is not done: put off");
    CHECK(!vkps_late_view(&t, 5, va, 11, 100, 99) && !vkps_late_view(&t, 5, va, 11, 0, 98), "every older part done, or no new levels: written at once");
    CHECK(!vkps_late_view(&t, 5, vb, 11, 100, 98) && !vkps_late_view(&t, 5, va, 12, 100, 98), "the view it holds, or another texture (vkps_late)");
    CHECK(!vkps_late_view(&t, 6, va, 11, 100, 98) && !vkps_late_view(&t, 0x7fffffff, va, 11, 100, 98), "a slot that names nothing: written at once");
    uint64_t writes = t.writes, changes = t.changes;
    CHECK(!vkps_clear(&t, 4000000, &old) && !old, "unknown slot: no allocation or write");
    CHECK(vkps_clear(&t, 5, &old) && old == vb && !t.e[5].v && !t.e[5].serial, "clear a previously bound view");
    CHECK(!vkps_clear(&t, 5, &old) && !old && t.writes == writes + 1 && t.changes == changes + 1, "null already: no second write");
    CHECK(vkps_put(&t, 5, vb, 11, &old) && !old, "recycled handle and same guest serial after clear: must rebind");
    CHECK(vkps_clear(&t, 5, NULL) && t.e[4096].v == va, "clear without old, other slots unchanged");
    vkps_free(&t);
    if (g_fail) { printf("t_android_poolslot: %d FAILED\n", g_fail); return 1; }
    printf("PASS: pool table slots (vka_poolslot.h): written only when their view changes, changes counted\n");
    return 0;
}
