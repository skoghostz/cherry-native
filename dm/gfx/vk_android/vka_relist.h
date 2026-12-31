// When an image whose format list lacks the format of a view asked of it is made again with that format in the list (vka_tex.c "Images made again with a view's
// format"; dm/host/tests/t_android_relist.c). Pure decision, no Vulkan
#pragma once
enum { VKRL_LISTED, VKRL_NOW, VKRL_LATER, VKRL_NEVER };
typedef struct {
    int listed;    // the list has the format already
    int off;       // switched off (DM_VK_VIEW_REMAKE, DM_VK_VIEW_LEARN or DM_VK_UBWC at 0)
    int pair;      // both formats are uncompressed colour formats of one texel size (vl_pair_ok)
    int special;   // a sparse residency image or one decoded on the CPU: its tiles, or its texels, are not the storage's
    int refused;   // tried before and not possible (img_create failed, or the learned formats of its size are full)
    int cb, pass;  // a command buffer to record the copy into, and whether a render pass is open in it (no copy there)
    int held;      // another thread reads its VkImage without the lock (the present, frame generation, a capture)
} vkrl_in;
static inline int vkrl_when(const vkrl_in *s) {
    if (s->listed) return VKRL_LISTED;
    if (s->off || !s->pair || s->special || s->refused) return VKRL_NEVER;
    return !s->cb || s->pass || s->held ? VKRL_LATER : VKRL_NOW;
}
// Whether a draw ends its render pass so that the image can be made again: only when that is all that stands in the way (else every draw that binds it would end its pass)
static inline int vkrl_ends_pass(const vkrl_in *s) { vkrl_in t = *s; t.cb = 1; t.pass = 0; return vkrl_when(&t) == VKRL_NOW; }
