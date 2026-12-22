// SPDX-FileCopyrightText: Copyright 2026 Hokkaido contributors (the compute mesh emulation: pavelgajdo/Hokkaido #569, #642)
// SPDX-FileCopyrightText: Copyright 2026 Banana Native (this port)
// SPDX-License-Identifier: GPL-3.0-or-later
// NVN2 task and mesh draws through compute (vka_memu.c, the draws in vka_draw.c's memu batch, the look-ahead in vka_exec.c memu_scan). See vka_memu_abi.h for the licence.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include "vka_memu_spv.h"
#include "../nvn/dmsh_abi_vk.h"
struct vka_shader;
// A task or mesh shader's emulation: its layout and, made at first use, its compute forms (by GL depth) and the vertex shader of its output
typedef struct vka_memu_sh {
    int state;                       // 1 usable, -1 refused (logged once)
    vka_memu_layout L;
    uint32_t nsb;                    // its storage buffer descriptors (with the emulation's two: within maxPerStageDescriptorStorageBuffers)
    dmsh_vk_entry ve[2];             // vertex shader entries by vertex order
    struct vka_shader *cs[2][2], *vs[2];   // by GL depth, then vertex order (DM_VK_MESH_EMU_SOA: 1 component-major); the vertex shaders by vertex order
} vka_memu_sh;
#define VKA_MEMU_KEY_CS 0x4d454d555f43535full   // a compute form's key: the shader's key XOR this (XOR VKA_MEMU_KEY_GL for GL depth): no library key
#define VKA_MEMU_KEY_GL 0x00000000474c3130ull
#define VKA_MEMU_KEY_VS 0x4d454d555f56535full
#define VKA_MEMU_KEY_SOA 0x0000000000534f41ull   // XORed into a mesh shader's compute form and vertex shader made component-major (vka_memu_spv.h vka_memu_vword)
// The derived forms by key tag: the compute form (GL depth 0, 1) and the vertex shader, each vertex-major, then component-major (prewarm: vka_memu_by_key, vka_pwshader.inc)
#define VKA_MEMU_NTAG 6
// (form i: i % 3 is 0 compute, 1 compute with GL depth, 2 vertex shader; i / 3 the vertex order)
// With the primitive ID stored (vka_memu_pid's pid, 1-64): form i + VKA_MEMU_NTAG x pid, the compute form always as pid 1 (it does not depend on the location)
#define VKA_MEMU_NFORM (VKA_MEMU_NTAG * 65)
#define VKA_MEMU_KEY_PID 0x5049440000000000ull   // XORed into those, with pid - 1 in bits 32-37
#define VKA_MEMU_KEY_FS 0x4d454d555f46535full    // a pixel shader that reads the primitive ID at a location (vka_memu_fs_of): its key XOR this, the location in bits 32-36
static inline int vka_memu_tag_vs(int i) { return i % 3 == 2; }
static inline int vka_memu_tag_gl(int i) { return i % 3 == 1; }
static inline int vka_memu_tag_soa(int i) { return i % VKA_MEMU_NTAG >= 3; }
static inline int vka_memu_tag_pid(int i) { return i / VKA_MEMU_NTAG; }
static inline uint64_t vka_memu_tag(int i) {
    return (vka_memu_tag_vs(i) ? VKA_MEMU_KEY_VS : VKA_MEMU_KEY_CS ^ (vka_memu_tag_gl(i) ? VKA_MEMU_KEY_GL : 0)) ^ (vka_memu_tag_soa(i) ? VKA_MEMU_KEY_SOA : 0)
        ^ (vka_memu_tag_pid(i) ? VKA_MEMU_KEY_PID ^ (uint64_t)(vka_memu_tag_pid(i) - 1) << 32 : 0);
}
static inline uint64_t vka_memu_tag_fs(int loc) { return VKA_MEMU_KEY_FS ^ (uint64_t)loc << 32; }
vka_memu_sh *vka_memu_of(struct vka_shader *s);                 // NULL: s cannot be drawn through compute (logged)
struct vka_shader *vka_memu_cs_of(struct vka_shader *s, int gl, int soa, int pid);   // its compute form (soa: component-major, a mesh shader's only), NULL = not made (logged)
struct vka_lyh;
struct vka_shader *vka_memu_parent_open(uint64_t key, struct vka_lyh **held);
void vka_memu_parent_close(struct vka_shader *s, struct vka_lyh *held);
unsigned vka_memu_orders(struct vka_shader *s);   // feasible arena orders for prediction (bit 0 vertex-major, bit 1 component-major)
struct vka_shader *vka_memu_trial_cs(struct vka_shader *s, int form);   // private to one prediction
void vka_memu_free_cs(struct vka_shader *s);
struct vka_shader *vka_memu_vs_of(struct vka_shader *s, int soa, int pid);   // its vertex shader (a mesh shader's), NULL = not made
// The primitive ID (BuiltIn PrimitiveId) mesh shader ms writes, as pixel shader fs reads it: 0 when it does not (ms does not write it, or fs does not read it: both are
// drawn as they are); else 1 + the location it is handed on at (+ 32: as a uint), for vka_memu_cs_of, vka_memu_vs_of and vka_memu_fs_of; -1 when it cannot be (logged)
int vka_memu_pid(struct vka_shader *ms, struct vka_shader *fs);
static inline int vka_memu_pid_at(int pid) { return (pid - 1) & 31; }
struct vka_shader *vka_memu_fs_of(struct vka_shader *fs, int loc);          // pixel shader fs reading its primitive ID at loc: a shader and key of its own, NULL = not made
struct vka_shader *vka_memu_by_key(uint64_t key);                // a compute form or vertex shader by its key (the prewarm list), NULL = none
// 0 when the generated vertex shader vs (vka_memu_vs_of) leaves an input of pixel shader fs unwritten, a pipeline Vulkan does not allow (VUID-RuntimeSpirv-OpEntryPoint-08743;
// Qualcomm's driver answers VK_ERROR_UNKNOWN): no mesh draw pairs them, so a prewarm record of the pair is stale (vka_pso.c). 1 otherwise, or when it cannot tell
int vka_memu_vs_feeds(struct vka_shader *vs, struct vka_shader *fs);
// The arena of the submission being recorded (acquired at its first emulated draw: its control words cleared in cb), the records of a batch, the helper passes
int vka_memu_arena(VkCommandBuffer cb, VkBuffer *buf, VkBuffer *ctl, uint32_t *cap_words);   // 0 = none (logged), 2 = taken now (its control words cleared), 1 = the submission's
int vka_memu_batch_cap(void);                                    // the most mesh draws a batch takes now (vka_exec.c memu_walk; 128 unless a batch outgrew the arena's limit)
const volatile uint32_t *vka_memu_prof_word(VkDeviceSize *off);   // DM_VK_GPUPROF: a control buffer word for a record's count (vka_memu.c), NULL none
void vka_memu_retire(uint64_t fence);                            // the arena used since the last call belongs to the submission of fence
int vka_memu_helpers(VkPipeline *setup, VkPipeline *dist, VkPipelineLayout *layout);   // the setup and distribution pipelines, their layout (push descriptors: records, control, arena)
int vka_memu_occ_pipe(VkPipeline *pipe, VkPipelineLayout *layout);   // the occlusion test's depth pyramid pipeline and layout (push descriptors: depth image, levels), 0 = none (logged)
void vka_memu_stats(char *b, size_t n);                          // the replay's statistics line part
extern uint64_t vka_memu_n_batches, vka_memu_n_draws, vka_memu_n_splits, vka_memu_n_skip;
void vka_memu_bench(void);                                       // DM_VK_MEMU_BENCH: the compute benchmark (vka_memu.c), run once by vka_init
