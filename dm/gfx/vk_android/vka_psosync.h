#pragma once
#include "../nvn/dmsh_abi_vk.h"

// A single invocation may initialise a counter for CPU readback or a later
// indirect dispatch. Only direct dispatches have a known group count here.
static inline int vkps_single_buffer_writer(const dmsh_vk_entry *e, const dmsh_vk_bind *b, int x, int y, int z, uint64_t indirect) {
    if (indirect || x != 1 || y != 1 || z != 1 || e->local[0] != 1 || e->local[1] != 1 || e->local[2] != 1) return 0;
    enum { VKPS_STORAGE_TEXEL_BUFFER = 5 };   // VkDescriptorType in dmsh_vk_bind.desc
    for (unsigned i = 0; i < e->bind_count; i++) {
        if (!(b[i].flags & DMSH_VK_BF_RW)) continue;
        if (b[i].kind == DMSH_VK_KIND_SBUF || b[i].kind == DMSH_VK_KIND_SBUF_UBO || b[i].desc == VKPS_STORAGE_TEXEL_BUFFER) return 1;
    }
    return 0;
}
