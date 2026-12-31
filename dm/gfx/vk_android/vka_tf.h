// Maxwell transform feedback, captured by pre-raster shader stores.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint16_t stride[4];
    uint8_t count[4], location[4][128], components[4][128];
} vka_tf_layout;

// Optional Android capture chunk, one per keyed stage with a feedback layout.
#define CAP_TFL1 CAP_TAG('T', 'F', 'L', '1')
typedef struct { uint8_t key[8]; vka_tf_layout layout; } vka_tf_record;
_Static_assert(sizeof(vka_tf_record) == 1044, "TFL1 capture format");
// nxreplay keeps the aligned chunk alive through all warm replays.
int vka_tf_restore_layout(void *data, size_t size);
int vka_tf_stage_layout(const uint8_t key[8], const uint8_t *ctl, size_t size, vka_tf_layout *layout);

// Set 0, beyond the translated stages. The job contains the snapshot and live NVN
// control blocks (8 words each), then the draw parameters below.
enum {
    TF_JOB_BINDING = 640,   // (past the five stage ranges of DMSH_VK_STAGE_BINDINGS)
    TF_FIRST = 16, TF_PER_INSTANCE, TF_BASE_INSTANCE, TF_REQUESTED, TF_PRIMITIVE,
    TF_CAPACITY, TF_PREFIX = TF_CAPACITY + 4, TF_JOB_WORDS = TF_PREFIX + 4
};
int vka_tf_layout_read(const uint8_t *ctl, size_t size, vka_tf_layout *layout);
uint32_t *vka_tf_spv(const uint32_t *w, size_t words, const vka_tf_layout *layout,
                     size_t *out_words, char *err, size_t err_size);

typedef struct { uint32_t input, primitive, max_vertices; } vka_tf_geometry;
uint32_t *vka_tf_gs_spv(const uint32_t *w, size_t words, const vka_tf_layout *layout,
                        vka_tf_geometry *geometry, size_t *out_words, char *err, size_t err_size);

#ifdef __ANDROID__
#include "vka.h"
typedef struct { p_tf_bind stream[4]; vka_span job; int initialized; } vka_tf_queue;
vka_tf_queue *vka_tf_current(void);
int vka_tf_enabled(void);
void vka_tf_state(vka_tf_queue *q, VkCommandBuffer cb, const p_tf_state *s);
typedef struct { VkBuffer buf; VkDeviceSize off; uint32_t count; VkIndexType type; } vka_tf_indices;
vka_shader *vka_tf_prepare(const vka_dstate *d, vka_shader *const sh[], const p_draw *draw, const p_draw_idx *di,
                           vka_tf_indices *indices, unsigned *over_limit);
const char *vka_tf_why(void);   // why the last vka_tf_prepare on this thread returned NULL (empty when variant() hit the resource limit)
#define VKA_TF_KEY_XOR UINT64_C(0x54465f53544f5245)
static inline int vka_tf_shader(const vka_shader *s) {
    return s && s->own_mod && s->e && (s->key ^ s->e->key) == VKA_TF_KEY_XOR;
}
uint32_t vka_tf_bindings(const vka_shader *s);  // bit 0 = job, bits 1..4 = streams
int vka_tf_descriptors(VkWriteDescriptorSet writes[5], VkDescriptorBufferInfo buffers[5]);
VkShaderModule vka_tf_module(vka_shader *s, const vka_gkey *k);
int vka_tf_geometry_active(void);
int vka_tf_written(void);   // a recorded draw needs the compute pass at tf_close
void vka_tf_gather(void);   // after a recorded indexed-vertex or geometry capture pass has ended
#endif
