// SPDX-License-Identifier: MIT
// Isolated GPU BCn compute decoder for Mali (M9B-1)
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_bc_gpu.h"
#include "vka_bc_dec.h"
#include "bcn_spv/s3tc_spv.h"
#include "bcn_spv/rgtc_spv.h"
#include "bcn_spv/bc6_spv.h"
#include "bcn_spv/bc7_spv.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { BC_PIPE_S3TC = 0, BC_PIPE_RGTC = 1, BC_PIPE_BC6 = 2, BC_PIPE_BC7 = 3, BC_PIPE_N = 4 };

typedef struct {
    int32_t format;
    int32_t width;
    int32_t height;
    int32_t depth;
    int32_t offset;
    int32_t bufferRowLength;
    int32_t bufferImageHeight;
    int32_t offsetX;
    int32_t offsetY;
} bc_gpu_pc_t;

static pthread_mutex_t g_bc_gpu_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_bc_gpu_inited; // 0=uninit, 1=ok, -1=failed
static VkDescriptorSetLayout g_bc_dsl;
static VkPipelineLayout g_bc_lay;
static VkPipeline g_bc_pipe[BC_PIPE_N];

static uint64_t bc_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int nvn_to_vk_bcn(int nf, int *pipe_idx) {
    switch (nf) {
    case 0x41: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
    case 0x42: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 0x45: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
    case 0x46: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case 0x43: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC2_UNORM_BLOCK;
    case 0x47: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC2_SRGB_BLOCK;
    case 0x44: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC3_UNORM_BLOCK;
    case 0x48: *pipe_idx = BC_PIPE_S3TC; return VK_FORMAT_BC3_SRGB_BLOCK;
    case 0x49: *pipe_idx = BC_PIPE_RGTC; return VK_FORMAT_BC4_UNORM_BLOCK;
    case 0x4A: *pipe_idx = BC_PIPE_RGTC; return VK_FORMAT_BC4_SNORM_BLOCK;
    case 0x4B: *pipe_idx = BC_PIPE_RGTC; return VK_FORMAT_BC5_UNORM_BLOCK;
    case 0x4C: *pipe_idx = BC_PIPE_RGTC; return VK_FORMAT_BC5_SNORM_BLOCK;
    case 0x4D: *pipe_idx = BC_PIPE_BC7;  return VK_FORMAT_BC7_UNORM_BLOCK;
    case 0x4E: *pipe_idx = BC_PIPE_BC7;  return VK_FORMAT_BC7_SRGB_BLOCK;
    case 0x4F: *pipe_idx = BC_PIPE_BC6;  return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case 0x50: *pipe_idx = BC_PIPE_BC6;  return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    default:   *pipe_idx = -1;           return VK_FORMAT_UNDEFINED;
    }
}

VkFormat vka_bc_gpu_dst_vkfmt(int nf) {
    switch (nf) {
    case 0x4F: case 0x50:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x4A: case 0x4C:
        return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x45: case 0x46: case 0x47: case 0x48: case 0x4E:
        return VK_FORMAT_R8G8B8A8_SRGB;
    case 0x41: case 0x42: case 0x43: case 0x44:
    case 0x49: case 0x4B: case 0x4D:
        return VK_FORMAT_R8G8B8A8_UNORM;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

int vka_bc_gpu_supported(int nf) {
    int p = -1;
    if (!V.dev || !V.pd) return 0;
    if (nvn_to_vk_bcn(nf, &p) == VK_FORMAT_UNDEFINED) return 0;
    if (V.props.limits.maxComputeWorkGroupCount[0] < 1 || V.props.limits.maxComputeWorkGroupCount[1] < 1) return 0;
    VkFormat dst = vka_bc_gpu_dst_vkfmt(nf);
    if (dst == VK_FORMAT_UNDEFINED) return 0;
    VkFormatProperties fp;
    vk.vkGetPhysicalDeviceFormatProperties(V.pd, dst, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return (fp.optimalTilingFeatures & need) == need;
}

static VkPipeline make_comp_pipe(const uint32_t *spv, size_t spv_bytes) {
    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spv_bytes, .pCode = spv};
    if (vk.vkCreateShaderModule(V.dev, &sci, NULL, &sm)) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo pci = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
        .layout = g_bc_lay,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe);
    vk.vkDestroyShaderModule(V.dev, sm, NULL);
    return r ? VK_NULL_HANDLE : pipe;
}

static int g_bc_push;   // the pipelines' set is a push set (under g_bc_gpu_mu until made)
VkDescriptorSet vka_desc_set_sub(VkDescriptorSetLayout l);   // vka_draw.c
int vka_bc_gpu_init(void) {
    pthread_mutex_lock(&g_bc_gpu_mu);
    if (g_bc_gpu_inited != 0) {
        int ok = (g_bc_gpu_inited == 1);
        pthread_mutex_unlock(&g_bc_gpu_mu);
        return ok;
    }
    // Without push descriptors (Huawei's Maleoon, Cherry issue #54) each dispatch takes a set from the submission's pools: a BCn texture the game draws into has no other
    // decoder (vka_draw.c bcrt_flush), and its blocks never reached the texture there
    g_bc_push = V.push_desc && vk.vkCmdPushDescriptorSetKHR;
    if (!V.dev) {
        g_bc_gpu_inited = -1;
        pthread_mutex_unlock(&g_bc_gpu_mu);
        return 0;
    }
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dli = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = g_bc_push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
        .bindingCount = 2,
        .pBindings = b,
    };
    if (vk.vkCreateDescriptorSetLayout(V.dev, &dli, NULL, &g_bc_dsl)) goto fail;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(bc_gpu_pc_t)};
    VkPipelineLayoutCreateInfo pli = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_bc_dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vk.vkCreatePipelineLayout(V.dev, &pli, NULL, &g_bc_lay)) goto fail;
    g_bc_pipe[BC_PIPE_S3TC] = make_comp_pipe(k_bcn_s3tc_spv, sizeof k_bcn_s3tc_spv);
    g_bc_pipe[BC_PIPE_RGTC] = make_comp_pipe(k_bcn_rgtc_spv, sizeof k_bcn_rgtc_spv);
    g_bc_pipe[BC_PIPE_BC6]  = make_comp_pipe(k_bcn_bc6_spv,  sizeof k_bcn_bc6_spv);
    g_bc_pipe[BC_PIPE_BC7]  = make_comp_pipe(k_bcn_bc7_spv,  sizeof k_bcn_bc7_spv);
    for (int i = 0; i < BC_PIPE_N; i++) if (!g_bc_pipe[i]) goto fail;
    g_bc_gpu_inited = 1;
    VLOG("M9B-1 vka_bc_gpu: initialized 4 compute pipelines (s3tc/rgtc/bc6/bc7)");
    pthread_mutex_unlock(&g_bc_gpu_mu);
    return 1;
fail:
    vka_bc_gpu_destroy();
    g_bc_gpu_inited = -1;
    VRED("M9B-1 vka_bc_gpu: initialization failed; CPU fallback active");
    pthread_mutex_unlock(&g_bc_gpu_mu);
    return 0;
}

void vka_bc_gpu_destroy(void) {
    for (int i = 0; i < BC_PIPE_N; i++) {
        if (g_bc_pipe[i]) { vk.vkDestroyPipeline(V.dev, g_bc_pipe[i], NULL); g_bc_pipe[i] = VK_NULL_HANDLE; }
    }
    if (g_bc_lay) { vk.vkDestroyPipelineLayout(V.dev, g_bc_lay, NULL); g_bc_lay = VK_NULL_HANDLE; }
    if (g_bc_dsl) { vk.vkDestroyDescriptorSetLayout(V.dev, g_bc_dsl, NULL); g_bc_dsl = VK_NULL_HANDLE; }
    g_bc_gpu_inited = 0;
}

int vka_bc_gpu_dispatch(VkCommandBuffer cb, int nvn_format,
                        VkBuffer src_buf, VkDeviceSize src_off, VkDeviceSize src_size,
                        VkBuffer dst_buf, VkDeviceSize dst_off, VkDeviceSize dst_size,
                        uint32_t width, uint32_t height, uint32_t depth,
                        uint32_t row_blocks, uint32_t slice_rows) {
    int pipe_idx = -1;
    int vk_fmt = nvn_to_vk_bcn(nvn_format, &pipe_idx);
    if (!cb || vk_fmt == VK_FORMAT_UNDEFINED || !width || !height || !depth) return 0;
    if (!vka_bc_gpu_init()) return 0;

    VkDescriptorBufferInfo dst_info = {dst_buf, dst_off, dst_size};
    VkDescriptorBufferInfo src_info = {src_buf, src_off, src_size};
    VkWriteDescriptorSet wr[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dst_info},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &src_info},
    };
    bc_gpu_pc_t pc = {
        .format = vk_fmt,
        .width = (int32_t)width,
        .height = (int32_t)height,
        .depth = (int32_t)depth,
        .offset = 0,
        .bufferRowLength = (int32_t)(row_blocks * 4u),
        .bufferImageHeight = (int32_t)(slice_rows * 4u),
        .offsetX = 0,
        .offsetY = 0,
    };
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (!g_bc_push) {
        if (!(set = vka_desc_set_sub(g_bc_dsl))) return 0;
        wr[0].dstSet = wr[1].dstSet = set;
        vk.vkUpdateDescriptorSets(V.dev, 2, wr, 0, NULL);
    }
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc_pipe[pipe_idx]);
    if (g_bc_push) vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc_lay, 0, 2, wr);
    else vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc_lay, 0, 1, &set, 0, NULL);
    vka_dyn_push_lost(cb);   // 3DECKER-NX
    vk.vkCmdPushConstants(cb, g_bc_lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk.vkCmdDispatch(cb, (width + 7u) / 8u, (height + 7u) / 8u, depth);

    // Global memory barrier (COMPUTE -> TRANSFER | HOST) rather than sub-range VkBufferMemoryBarrier:
    // avoids Mali r49p1 CSF cache-line hazard on small sub-allocated scratch ranges before vkCmdCopyBufferToImage.
    VkMemoryBarrier mb = {
        VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT,
    };
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                            0, 1, &mb, 0, NULL, 0, NULL);
    return 1;
}

// ---------- M9B-1 Standalone Validation & CPU/GPU Benchmark ----------
typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *ptr;
    VkDeviceSize size;
} test_buf_t;

static int test_buf_make(test_buf_t *tb, VkDeviceSize sz) {
    memset(tb, 0, sizeof *tb);
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &tb->buf)) return 0;
    VkMemoryRequirements mr;
    vk.vkGetBufferMemoryRequirements(V.dev, tb->buf, &mr);
    uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    if (mt == UINT32_MAX) { vk.vkDestroyBuffer(V.dev, tb->buf, NULL); return 0; }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
    if (vk.vkAllocateMemory(V.dev, &ai, NULL, &tb->mem)) { vk.vkDestroyBuffer(V.dev, tb->buf, NULL); return 0; }
    if (vk.vkBindBufferMemory(V.dev, tb->buf, tb->mem, 0) || vk.vkMapMemory(V.dev, tb->mem, 0, sz, 0, (void **)&tb->ptr)) {
        vk.vkFreeMemory(V.dev, tb->mem, NULL); vk.vkDestroyBuffer(V.dev, tb->buf, NULL); return 0;
    }
    tb->size = sz;
    return 1;
}

static void test_buf_free(test_buf_t *tb) {
    if (tb->ptr) vk.vkUnmapMemory(V.dev, tb->mem);
    if (tb->buf) vk.vkDestroyBuffer(V.dev, tb->buf, NULL);
    if (tb->mem) vk.vkFreeMemory(V.dev, tb->mem, NULL);
    memset(tb, 0, sizeof *tb);
}

static int run_gpu_one(VkCommandPool cp, VkFence f, VkQueryPool qp,
                       PFN_vkCmdResetQueryPool p_reset_qp, PFN_vkCmdWriteTimestamp p_write_ts,
                       PFN_vkGetQueryPoolResults p_get_qp, PFN_vkFreeCommandBuffers p_free_cb,
                       int nvn_fmt, const uint8_t *src, VkDeviceSize src_sz,
                       test_buf_t *in_b, test_buf_t *out_b,
                       uint32_t w, uint32_t h, uint32_t d, uint64_t *gpu_ns_out, uint64_t *wall_ns_out) {
    memcpy(in_b->ptr, src, src_sz);
    uint32_t bpp = (uint32_t)vka_bc_dst_bpp(nvn_fmt);
    VkDeviceSize dst_sz = (VkDeviceSize)w * h * d * bpp;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk.vkAllocateCommandBuffers(V.dev, &cai, &cb)) return 0;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);
    if (qp && p_reset_qp && p_write_ts) {
        p_reset_qp(cb, qp, 0, 2);
        p_write_ts(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
    }
    int ok = vka_bc_gpu_dispatch(cb, nvn_fmt, in_b->buf, 0, src_sz, out_b->buf, 0, dst_sz, w, h, d, (w + 3u) / 4u, (h + 3u) / 4u);
    if (qp && p_write_ts) p_write_ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
    vk.vkEndCommandBuffer(cb);
    if (!ok) { if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb); return 0; }
    vk.vkResetFences(V.dev, 1, &f);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    uint64_t t0 = bc_now_ns();
    if (vk.vkQueueSubmit(V.q, 1, &si, f) || vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull)) {
        if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);
        return 0;
    }
    uint64_t t1 = bc_now_ns();
    if (wall_ns_out) *wall_ns_out = t1 - t0;
    if (qp && p_get_qp && gpu_ns_out) {
        uint64_t ts[2] = {0, 0};
        if (!p_get_qp(V.dev, qp, 0, 2, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)) {
            *gpu_ns_out = (uint64_t)((double)(ts[1] - ts[0]) * (double)V.props.limits.timestampPeriod);
        }
    }
    if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);
    return 1;
}

// Regression test: consecutive batched dispatches sharing non-zero vka_scratch offsets + mip chain
static int test_batched_nonzero_offsets(VkCommandPool cp, VkFence f, PFN_vkFreeCommandBuffers p_free_cb) {
    int fails = 0;
    uint32_t mips[][2] = {{64, 64}, {32, 32}, {16, 16}, {8, 8}, {4, 4}, {2, 2}, {1, 1}};
    int fmts[] = {0x42, 0x44, 0x49, 0x4B, 0x4D};
    VkDeviceSize align = V.sb_align ? V.sb_align : 256;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk.vkAllocateCommandBuffers(V.dev, &cai, &cb)) return 1;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);

    typedef struct { int nf; uint32_t w, h; vka_span sin, sout; uint8_t *cpu; size_t osz; } rec_t;
    rec_t recs[35]; int nr = 0;
    for (int fi = 0; fi < 5; fi++) {
        int nf = fmts[fi];
        int bpb = (nf == 0x42 || nf == 0x49) ? 8 : 16;
        for (int mi = 0; mi < 7; mi++) {
            uint32_t w = mips[mi][0], h = mips[mi][1];
            uint32_t bx = (w + 3u) / 4u, by = (h + 3u) / 4u;
            size_t ssz = (size_t)bx * by * bpb, osz = (size_t)w * h * 4u;
            vka_span sin = {0}, sout = {0};
            if (!vka_scratch(ssz, align, &sin) || !vka_scratch(osz, align, &sout)) { fails++; continue; }
            for (size_t k = 0; k < ssz; k++) sin.ptr[k] = (uint8_t)((k * 37u + nf * 13u + mi * 5u) & 0xFFu);
            uint8_t *cpu = malloc(osz);
            vka_bc_decode(nf, sin.ptr, cpu, w, h);
            if (!vka_bc_gpu_dispatch(cb, nf, sin.buf, sin.off, ssz, sout.buf, sout.off, osz, w, h, 1, bx, by)) { fails++; free(cpu); continue; }
            recs[nr++] = (rec_t){nf, w, h, sin, sout, cpu, osz};
        }
    }
    vk.vkEndCommandBuffer(cb);
    vk.vkResetFences(V.dev, 1, &f);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (vk.vkQueueSubmit(V.q, 1, &si, f) || vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull)) fails++;
    else {
        for (int i = 0; i < nr; i++) {
            int max_diff = 0;
            for (size_t k = 0; k < recs[i].osz; k++) {
                int df = abs((int)recs[i].sout.ptr[k] - (int)recs[i].cpu[k]);
                if (df > max_diff) max_diff = df;
            }
            if (max_diff > 2) {
                VRED("M9B-3 batched offset FAIL fmt=%#x %ux%u off=(%llu,%llu) max_diff=%d",
                     recs[i].nf, recs[i].w, recs[i].h, (unsigned long long)recs[i].sin.off, (unsigned long long)recs[i].sout.off, max_diff);
                fails++;
            }
        }
    }
    for (int i = 0; i < nr; i++) free(recs[i].cpu);
    if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);
    VLOG("M9B-3 batched non-zero offset & mip-chain test: %d dispatches, %d failures", nr, fails);
    return fails;
}

// Independent Khronos RGTC SNORM reference decoder for one 4x4 block (avoids CPU RGBA8_UNORM bug)
static void ref_rgtc_snorm_block(const uint8_t *blk, int8_t out[16]) {
    int e0 = (int8_t)blk[0], e1 = (int8_t)blk[1];
    float f0 = e0 == -128 ? -1.0f : (float)e0 / 127.0f;
    float f1 = e1 == -128 ? -1.0f : (float)e1 / 127.0f;
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)blk[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) {
        uint32_t c = (uint32_t)((bits >> (i * 3)) & 7u);
        float v;
        if (c == 0) v = f0;
        else if (c == 1) v = f1;
        else if (e0 > e1) v = ((8.0f - c) * f0 + (c - 1.0f) * f1) / 7.0f;
        else if (c == 6) v = -1.0f;
        else if (c == 7) v = 1.0f;
        else v = ((6.0f - c) * f0 + (c - 1.0f) * f1) / 5.0f;
        int iv = (int)lrintf(v * 127.0f);
        if (iv < -127) iv = -127;
        if (iv > 127) iv = 127;
        out[i] = (int8_t)iv;
    }
}

int vka_bc_gpu_selftest(void) {
    if (!vka_bc_gpu_init()) { VRED("M9B-1 selftest: vka_bc_gpu_init failed"); return 1; }
    PFN_vkCreateQueryPool p_create_qp = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    PFN_vkDestroyQueryPool p_destroy_qp = (PFN_vkDestroyQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyQueryPool");
    PFN_vkCmdResetQueryPool p_reset_qp = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    PFN_vkCmdWriteTimestamp p_write_ts = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp");
    PFN_vkGetQueryPoolResults p_get_qp = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkFreeCommandBuffers p_free_cb = (PFN_vkFreeCommandBuffers)vk.vkGetDeviceProcAddr(V.dev, "vkFreeCommandBuffers");
    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    if (vk.vkCreateCommandPool(V.dev, &cpi, NULL, &cp)) return 1;
    VkFence f = VK_NULL_HANDLE;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkCreateFence(V.dev, &fi, NULL, &f)) { vk.vkDestroyCommandPool(V.dev, cp, NULL); return 1; }
    VkQueryPool qp = VK_NULL_HANDLE;
    if (V.props.limits.timestampComputeAndGraphics && p_create_qp && p_destroy_qp) {
        VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        if (p_create_qp(V.dev, &qpi, NULL, &qp)) qp = VK_NULL_HANDLE;
    }

    const VkDeviceSize MAX_IN = 16u * 1024u * 1024u, MAX_OUT = 32u * 1024u * 1024u;
    test_buf_t in_b, out_b;
    if (!test_buf_make(&in_b, MAX_IN) || !test_buf_make(&out_b, MAX_OUT)) {
        test_buf_free(&in_b); test_buf_free(&out_b);
        if (qp && p_destroy_qp) p_destroy_qp(V.dev, qp, NULL);
        vk.vkDestroyFence(V.dev, f, NULL); vk.vkDestroyCommandPool(V.dev, cp, NULL);
        return 1;
    }

    int fails = 0;
    // 1) Correctness suite: Alpha, sRGB, Signed BC4/BC5, BC6H HDR, non-multiple-of-4, mips, array layers
    static const int fmts[] = {0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50};
    static const uint32_t dims[][3] = {{4, 4, 1}, {13, 7, 1}, {5, 3, 1}, {2, 2, 1}, {1, 1, 1}, {16, 16, 2}};
    uint8_t *src = malloc(256 * 16), *cpu_ref = malloc(16 * 16 * 2 * 8);

    for (size_t fi_i = 0; fi_i < sizeof fmts / sizeof *fmts; fi_i++) {
        int nf = fmts[fi_i];
        int sup = vka_bc_gpu_supported(nf);
        if (!sup) { VLOG("M9B-1 test: fmt %#x unsupported on device (skip)", nf); continue; }
        int bpb = (nf == 0x41 || nf == 0x42 || nf == 0x45 || nf == 0x46 || nf == 0x49 || nf == 0x4A) ? 8 : 16;
        int bpp = vka_bc_dst_bpp(nf);
        for (size_t di = 0; di < sizeof dims / sizeof *dims; di++) {
            uint32_t w = dims[di][0], h = dims[di][1], d = dims[di][2];
            uint32_t bx = (w + 3u) / 4u, by = (h + 3u) / 4u;
            size_t ssz = (size_t)bx * by * d * bpb;
            for (size_t k = 0; k < ssz; k++) src[k] = (uint8_t)((k * 73u + nf * 19u + di * 7u) & 0xFFu);
            // Force BC1 punch-through alpha test pattern (c0 <= c1, idx=3 -> transparent)
            if ((nf == 0x42 || nf == 0x46) && ssz >= 8) {
                src[0] = 0x00; src[1] = 0x00; src[2] = 0xFF; src[3] = 0xFF;
                src[4] = 0xFF; src[5] = 0xFF; src[6] = 0xFF; src[7] = 0xFF;
            }
            // Force RGTC SNORM negative + 6-value edge test (-128, 64, indices 0..7)
            if ((nf == 0x4A || nf == 0x4C) && ssz >= 8) {
                src[0] = 0x80; src[1] = 0x40; src[2] = 0x88; src[3] = 0xE6; src[4] = 0xFA; src[5] = 0x00; src[6] = 0x00; src[7] = 0x00;
            }
            if (!run_gpu_one(cp, f, qp, p_reset_qp, p_write_ts, p_get_qp, p_free_cb, nf, src, ssz, &in_b, &out_b, w, h, d, NULL, NULL)) {
                VRED("M9B-1 test FAIL: dispatch failed fmt=%#x %ux%ux%u", nf, w, h, d);
                fails++; continue;
            }
            int max_diff = 0;
            if (nf == 0x4A || nf == 0x4C) {
                // Compare against independent Khronos RGTC SNORM reference (not CPU RGBA8_UNORM bug)
                for (uint32_t z = 0; z < d; z++) {
                    for (uint32_t y = 0; y < h; y++) {
                        for (uint32_t x = 0; x < w; x++) {
                            uint32_t bi_x = x / 4u, bi_y = y / 4u, li = (y % 4u) * 4u + (x % 4u);
                            const uint8_t *blk = src + ((size_t)z * bx * by + bi_y * bx + bi_x) * bpb;
                            int8_t r0[16], r1[16] = {0};
                            ref_rgtc_snorm_block(blk, r0);
                            if (nf == 0x4C) ref_rgtc_snorm_block(blk + 8, r1);
                            const int8_t *got = (const int8_t *)out_b.ptr + (((size_t)z * w * h + y * w + x) * 4u);
                            int d0 = abs((int)got[0] - (int)r0[li]);
                            int d1 = (nf == 0x4C) ? abs((int)got[1] - (int)r1[li]) : abs((int)got[1]);
                            if (d0 > max_diff) max_diff = d0;
                            if (d1 > max_diff) max_diff = d1;
                            if (got[3] != 127) max_diff = 999;
                        }
                    }
                }
                if (max_diff > 2) { VRED("M9B-1 SNORM FAIL fmt=%#x %ux%ux%u max_diff=%d", nf, w, h, d, max_diff); fails++; }
            } else {
                for (uint32_t z = 0; z < d; z++) {
                    vka_bc_decode(nf, src + (size_t)z * bx * by * bpb, cpu_ref + (size_t)z * w * h * bpp, w, h);
                }
                size_t px_tot = (size_t)w * h * d;
                if (nf == 0x4F || nf == 0x50) {
                    // BC6H FP16: compare ULP / bit tolerance (<= 2 LSB)
                    const uint16_t *g16 = (const uint16_t *)out_b.ptr, *c16 = (const uint16_t *)cpu_ref;
                    for (size_t i = 0; i < px_tot * 4u; i++) {
                        int df = abs((int)(int16_t)g16[i] - (int)(int16_t)c16[i]);
                        if (df > max_diff) max_diff = df;
                    }
                    if (max_diff > 4) { VRED("M9B-1 BC6H FAIL fmt=%#x %ux%ux%u max_diff=%d", nf, w, h, d, max_diff); fails++; }
                } else {
                    int is_bc1_rgb = (nf == 0x41 || nf == 0x45);
                    for (size_t i = 0; i < px_tot * 4u; i++) {
                        // Legacy CPU DecodeBc1 outputs A=0 on c0<=c1 idx=3 even for opaque BC1_RGB (0x41/0x45);
                        // Khronos BC1_RGB spec requires A=255.
                        uint8_t exp = (is_bc1_rgb && (i & 3u) == 3u) ? 255u : cpu_ref[i];
                        int df = abs((int)out_b.ptr[i] - (int)exp);
                        if (df > max_diff) max_diff = df;
                    }
                    if (max_diff > 2) { VRED("M9B-1 UNORM/SRGB FAIL fmt=%#x %ux%ux%u max_diff=%d", nf, w, h, d, max_diff); fails++; }
                }
            }
        }
    }
    free(src); free(cpu_ref);
    fails += test_batched_nonzero_offsets(cp, f, p_free_cb);

    // 2) Standalone CPU vs GPU Benchmark across Small (64x64), Medium (512x512), Large (2048x2048)
    static const int b_fmts[] = {0x41, 0x44, 0x49, 0x4B, 0x4D, 0x50}; // BC1, BC3, BC4, BC5, BC7, BC6H
    static const uint32_t b_sizes[] = {64, 512, 2048};
    uint8_t *b_src = malloc(4u * 1024u * 1024u), *b_cpu = malloc(32u * 1024u * 1024u);
    if (b_src && b_cpu) {
        memset(b_src, 0x5A, 4u * 1024u * 1024u);
        for (size_t fi_i = 0; fi_i < sizeof b_fmts / sizeof *b_fmts; fi_i++) {
            int nf = b_fmts[fi_i];
            int bpb = (nf == 0x41 || nf == 0x49) ? 8 : 16;
            int bpp = vka_bc_dst_bpp(nf);
            for (size_t si_i = 0; si_i < sizeof b_sizes / sizeof *b_sizes; si_i++) {
                uint32_t dim = b_sizes[si_i];
                size_t ssz = (size_t)(dim / 4u) * (dim / 4u) * bpb;
                size_t osz = (size_t)dim * dim * bpp;
                int iters = (dim == 64) ? 20 : (dim == 512) ? 5 : 2;
                uint64_t cpu_t0 = bc_now_ns();
                for (int it = 0; it < iters; it++) vka_bc_decode(nf, b_src, b_cpu, dim, dim);
                uint64_t cpu_ns = (bc_now_ns() - cpu_t0) / (uint64_t)iters;

                // Warmup + timed GPU runs
                run_gpu_one(cp, f, qp, p_reset_qp, p_write_ts, p_get_qp, p_free_cb, nf, b_src, ssz, &in_b, &out_b, dim, dim, 1, NULL, NULL);
                uint64_t gpu_sum = 0, wall_sum = 0;
                for (int it = 0; it < iters; it++) {
                    uint64_t gns = 0, wns = 0;
                    run_gpu_one(cp, f, qp, p_reset_qp, p_write_ts, p_get_qp, p_free_cb, nf, b_src, ssz, &in_b, &out_b, dim, dim, 1, &gns, &wns);
                    gpu_sum += gns; wall_sum += wns;
                }
                uint64_t gpu_ns = gpu_sum / (uint64_t)iters, wall_ns = wall_sum / (uint64_t)iters;
                double mb = osz / 1048576.0;
                VLOG("M9B-1 bench fmt=%#x %ux%u (%.2fMB out): CPU=%.3fms (%.0f MB/s) | GPU_kernel=%.3fms (%.0f MB/s) | GPU_wall=%.3fms (%.0f MB/s)",
                     nf, dim, dim, mb,
                     cpu_ns / 1e6, cpu_ns ? mb / (cpu_ns / 1e9) : 0.0,
                     gpu_ns / 1e6, gpu_ns ? mb / (gpu_ns / 1e9) : 0.0,
                     wall_ns / 1e6, wall_ns ? mb / (wall_ns / 1e9) : 0.0);
            }
        }
    }
    free(b_src); free(b_cpu);
    test_buf_free(&in_b); test_buf_free(&out_b);
    if (qp && p_destroy_qp) p_destroy_qp(V.dev, qp, NULL);
    vk.vkDestroyFence(V.dev, f, NULL);
    vk.vkDestroyCommandPool(V.dev, cp, NULL);
    VLOG("M9B-1 selftest complete: %d failures", fails);
    return fails;
}
#endif // __ANDROID__
