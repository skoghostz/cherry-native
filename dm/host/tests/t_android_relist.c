// When an image whose format list lacks a view's format is made again with it (dm/gfx/vk_android/vka_relist.h; vka_tex.c img_relist and vka_tex_id_relist_pending): now, at a
// later binding, or never, and when a draw ends its render pass for it (never for an image that could not be made again anyway: every draw that binds it would end its pass)
#include <stdio.h>
#include "../../gfx/vk_android/vka_relist.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    const vkrl_in ok = {.pair = 1, .cb = 1}; vkrl_in s = ok;
    CHECK(vkrl_when(&s) == VKRL_NOW && vkrl_ends_pass(&s), "a pair, a command buffer, no pass: now");
    s = ok; s.pass = 1; CHECK(vkrl_when(&s) == VKRL_LATER && vkrl_ends_pass(&s), "an open pass: later, and the draw ends it");
    s = ok; s.cb = 0; CHECK(vkrl_when(&s) == VKRL_LATER && vkrl_ends_pass(&s), "no command buffer known: later");
    s = ok; s.held = 1; CHECK(vkrl_when(&s) == VKRL_LATER && !vkrl_ends_pass(&s), "held by another thread: later, no pass ended for it");
    s = ok; s.held = 1; s.pass = 1; CHECK(vkrl_when(&s) == VKRL_LATER && !vkrl_ends_pass(&s), "held, in a pass: the pass goes on");
    s = ok; s.listed = 1; CHECK(vkrl_when(&s) == VKRL_LISTED && !vkrl_ends_pass(&s), "in the list already");
    s.off = s.refused = s.special = s.pass = s.held = 1; s.pair = s.cb = 0; CHECK(vkrl_when(&s) == VKRL_LISTED && !vkrl_ends_pass(&s), "in the list already, whatever the rest");
    for (int i = 0; i < 4; i++) for (int pass = 0; pass < 2; pass++) {
        s = ok; s.pass = pass;
        if (i == 0) s.off = 1; else if (i == 1) s.pair = 0; else if (i == 2) s.special = 1; else s.refused = 1;
        CHECK(vkrl_when(&s) == VKRL_NEVER && !vkrl_ends_pass(&s), "reason %d, pass %d: never, no pass ended", i, pass);
    }
    if (!fails) printf("t_android_relist: ok\n");
    return fails != 0;
}
