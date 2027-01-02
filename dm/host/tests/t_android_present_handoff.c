// The queue lock given back inside vkQueuePresentKHR (dm/gfx/vk_android/vka_present_handoff.h): the window's queueBuffer goes through ours and ours reaches the window's own;
// a window with another magic number or size, or with another queueBuffer than the first one's, is left as it is
#include <stdio.h>
#include <string.h>
#include "../../gfx/vk_android/vka_present_handoff.h"

static int fails, locked, seen;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static vkaho_queue_fn real;
static int android(void *w, void *b, int fd) { (void)w; (void)b; seen = locked ? -1 : fd; return 7; }   // (waits for the GPU: the lock must be free here)
static int other(void *w, void *b, int fd) { (void)w; (void)b; (void)fd; return 0; }
static int mine(void *w, void *b, int fd) { locked = 0; return real(w, b, fd); }
static vkaho_window window(vkaho_queue_fn q) { vkaho_window w; memset(&w, 0, sizeof w); w.magic = 0x5f776e64; w.version = 192; w.queue = q; return w; }

int main(void) {
    vkaho_window a = window(android);
    CHECK(vkaho_hook(&a, mine, &real) && a.queue == mine && real == android);
    locked = 1; CHECK(a.queue(&a, NULL, 42) == 7 && seen == 42 && !locked);
    CHECK(vkaho_hook(&a, mine, &real) && real == android);            // the same window again: not chained to itself
    vkaho_window b = window(android); CHECK(vkaho_hook(&b, mine, &real) && b.queue == mine);
    vkaho_window c = window(other); CHECK(!vkaho_hook(&c, mine, &real) && c.queue == other && real == android);
    vkaho_window d = window(android); d.magic++; CHECK(!vkaho_hook(&d, mine, &real) && d.queue == android);
    vkaho_window e = window(android); e.version += 8; CHECK(!vkaho_hook(&e, mine, &real) && e.queue == android);
    CHECK(!vkaho_hook(NULL, mine, &real));
    if (!fails) printf("t_android_present_handoff: ok\n");
    return fails != 0;
}
