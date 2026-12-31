// SPDX-License-Identifier: MIT
// Standalone GPU ASTC 4x4 LDR compute encoder prototype for ARM Mali (M9C-C)
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_astc_gpu.h"
#include "vka_bc_dec.h"
#include "astc_ref_dec.h"
#include "astc_spv/astc_4x4_spv.h"
#include "astc_spv/astc_sample_test_spv.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t src_stride_px;
    uint32_t flags;
} astc_gpu_pc_t;

typedef struct {
    uint32_t width;
    uint32_t height;
} astc_sample_pc_t;

static pthread_mutex_t g_astc_gpu_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_astc_gpu_inited; // 0=uninit, 1=ok, -1=failed
static VkDescriptorSetLayout g_astc_dsl;
static VkPipelineLayout g_astc_lay;
static VkPipeline g_astc_pipe;
static VkDescriptorSetLayout g_dec_dsl;
static VkPipelineLayout g_dec_lay;
static VkSampler g_dec_samp;
static VkPipeline g_dec_pipe;

static uint64_t astc_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

int vka_astc_gpu_supported(void) {
    if (!V.dev || !V.pd || !V.push_desc || !vk.vkCmdPushDescriptorSetKHR) return 0;
    if (!V.astc_ldr || !(V.astc_caps & VKA_ASTC_4X4)) return 0;
    if (V.props.limits.maxComputeWorkGroupCount[0] < 1 || V.props.limits.maxComputeWorkGroupCount[1] < 1) return 0;
    return 1;
}

static VkPipeline make_comp_pipe(const uint32_t *spv, size_t spv_bytes, VkPipelineLayout lay) {
    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spv_bytes, .pCode = spv};
    if (vk.vkCreateShaderModule(V.dev, &sci, NULL, &sm)) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo pci = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
        .layout = lay,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe);
    vk.vkDestroyShaderModule(V.dev, sm, NULL);
    return r ? VK_NULL_HANDLE : pipe;
}

int vka_astc_gpu_init(void) {
    pthread_mutex_lock(&g_astc_gpu_mu);
    if (g_astc_gpu_inited != 0) {
        int ok = (g_astc_gpu_inited == 1);
        pthread_mutex_unlock(&g_astc_gpu_mu);
        return ok;
    }
    if (!vka_astc_gpu_supported()) {
        g_astc_gpu_inited = -1;
        pthread_mutex_unlock(&g_astc_gpu_mu);
        return 0;
    }
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dli = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = 2,
        .pBindings = b,
    };
    if (vk.vkCreateDescriptorSetLayout(V.dev, &dli, NULL, &g_astc_dsl)) goto fail;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(astc_gpu_pc_t)};
    VkPipelineLayoutCreateInfo pli = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_astc_dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vk.vkCreatePipelineLayout(V.dev, &pli, NULL, &g_astc_lay)) goto fail;
    g_astc_pipe = make_comp_pipe(k_astc_4x4_spv, sizeof k_astc_4x4_spv, g_astc_lay);
    if (!g_astc_pipe) goto fail;
    if (vk.vkCreateSampler) {
        VkDescriptorSetLayoutBinding db[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo ddli = {
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = 2,
            .pBindings = db,
        };
        VkPushConstantRange dpcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(astc_sample_pc_t)};
        VkSamplerCreateInfo sci = {
            VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = VK_FILTER_NEAREST,
            .minFilter = VK_FILTER_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        };
        if (!vk.vkCreateDescriptorSetLayout(V.dev, &ddli, NULL, &g_dec_dsl)) {
            VkPipelineLayoutCreateInfo dpli = {
                VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1,
                .pSetLayouts = &g_dec_dsl,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &dpcr,
            };
            if (!vk.vkCreatePipelineLayout(V.dev, &dpli, NULL, &g_dec_lay) &&
                !vk.vkCreateSampler(V.dev, &sci, NULL, &g_dec_samp)) {
                g_dec_pipe = make_comp_pipe(k_astc_sample_test_spv, sizeof k_astc_sample_test_spv, g_dec_lay);
            }
        }
        if (!g_dec_pipe) VRED_ONCE("M9C-D++ vka_astc_gpu: ASTC decode pipeline init failed");
    }
    g_astc_gpu_inited = 1;
    VLOG("M9C-C vka_astc_gpu: initialized standalone ASTC 4x4 compute pipeline");
    pthread_mutex_unlock(&g_astc_gpu_mu);
    return 1;
fail:
    vka_astc_gpu_destroy();
    g_astc_gpu_inited = -1;
    VRED("M9C-C vka_astc_gpu: initialization failed");
    pthread_mutex_unlock(&g_astc_gpu_mu);
    return 0;
}

void vka_astc_gpu_destroy(void) {
    if (g_dec_pipe)  { vk.vkDestroyPipeline(V.dev, g_dec_pipe, NULL); g_dec_pipe = VK_NULL_HANDLE; }
    if (g_dec_samp)  { vk.vkDestroySampler(V.dev, g_dec_samp, NULL); g_dec_samp = VK_NULL_HANDLE; }
    if (g_dec_lay)   { vk.vkDestroyPipelineLayout(V.dev, g_dec_lay, NULL); g_dec_lay = VK_NULL_HANDLE; }
    if (g_dec_dsl)   { vk.vkDestroyDescriptorSetLayout(V.dev, g_dec_dsl, NULL); g_dec_dsl = VK_NULL_HANDLE; }
    if (g_astc_pipe) { vk.vkDestroyPipeline(V.dev, g_astc_pipe, NULL); g_astc_pipe = VK_NULL_HANDLE; }
    if (g_astc_lay)  { vk.vkDestroyPipelineLayout(V.dev, g_astc_lay, NULL); g_astc_lay = VK_NULL_HANDLE; }
    if (g_astc_dsl)  { vk.vkDestroyDescriptorSetLayout(V.dev, g_astc_dsl, NULL); g_astc_dsl = VK_NULL_HANDLE; }
    g_astc_gpu_inited = 0;
}

int vka_astc_gpu_encode_4x4(VkCommandBuffer cb,
                            VkBuffer src_buf, VkDeviceSize src_off, VkDeviceSize src_size,
                            VkBuffer dst_buf, VkDeviceSize dst_off, VkDeviceSize dst_size,
                            uint32_t width, uint32_t height, uint32_t src_stride_px) {
    if (!cb || !src_buf || !dst_buf || !width || !height) return 0;
    uint32_t stride = src_stride_px ? src_stride_px : width;
    if (stride < width) return 0;
    VkDeviceSize sb_align = V.sb_align ? V.sb_align : 16u;
    if ((src_off % sb_align) != 0 || (dst_off % sb_align) != 0 || (dst_off % 16u) != 0) return 0;

    uint32_t bx = (width + 3u) >> 2u;
    uint32_t by = (height + 3u) >> 2u;
    VkDeviceSize need_src = ((VkDeviceSize)(height - 1u) * stride + width) * 4u;
    VkDeviceSize need_dst = (VkDeviceSize)bx * by * 16u;
    if (src_size < need_src || dst_size < need_dst) return 0;
    if (!vka_astc_gpu_init()) return 0;

    VkDescriptorBufferInfo dst_info = {dst_buf, dst_off, dst_size};
    VkDescriptorBufferInfo src_info = {src_buf, src_off, src_size};
    VkWriteDescriptorSet wr[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dst_info},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &src_info},
    };
    astc_gpu_pc_t pc = {width, height, stride, 0u};
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc_pipe);
    vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc_lay, 0, 2, wr);
    vka_dyn_push_lost(cb);   // 3DECKER-NX
    vk.vkCmdPushConstants(cb, g_astc_lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk.vkCmdDispatch(cb, (bx + 7u) >> 3u, (by + 7u) >> 3u, 1u);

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

int vka_astc_gpu_decode_2d(VkCommandBuffer cb,
                           VkImageView src_astc_unorm_view,
                           VkBuffer dst_buf, VkDeviceSize dst_off, VkDeviceSize dst_size,
                           uint32_t width, uint32_t height) {
    if (!cb || !src_astc_unorm_view || !dst_buf || !width || !height) return 0;
    VkDeviceSize sb_align = V.sb_align ? V.sb_align : 16u;
    if ((dst_off % sb_align) != 0 || (dst_off % 4u) != 0) return 0;
    VkDeviceSize need = (VkDeviceSize)width * height * 4u;
    if (dst_size < need) return 0;
    if (!vka_astc_gpu_init() || !g_dec_pipe || !g_dec_samp) return 0;

    VkDescriptorImageInfo ii = {g_dec_samp, src_astc_unorm_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi = {dst_buf, dst_off, dst_size};
    VkWriteDescriptorSet wr[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi},
    };
    astc_sample_pc_t pc = {width, height};
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dec_pipe);
    vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dec_lay, 0, 2, wr);
    vka_dyn_push_lost(cb);   // 3DECKER-NX
    vk.vkCmdPushConstants(cb, g_dec_lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk.vkCmdDispatch(cb, (width + 7u) >> 3u, (height + 7u) >> 3u, 1u);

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

// ---------- M9C-C Standalone Validation & Hardware Sampling Benchmark ----------
typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *ptr;
    VkDeviceSize size;
} astc_test_buf_t;

static int tbuf_make(astc_test_buf_t *tb, VkDeviceSize sz) {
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

static void tbuf_free(astc_test_buf_t *tb) {
    if (tb->ptr) vk.vkUnmapMemory(V.dev, tb->mem);
    if (tb->buf) vk.vkDestroyBuffer(V.dev, tb->buf, NULL);
    if (tb->mem) vk.vkFreeMemory(V.dev, tb->mem, NULL);
    memset(tb, 0, sizeof *tb);
}

typedef struct {
    double psnr_db;
    double ssim;
    double mae;
    int max_err;
    double alpha_mae;
    int alpha_max_err;
    int invalid_blocks;
} astc_metrics_t;

static void compute_metrics(const uint8_t *ref, const uint8_t *dec, uint32_t w, uint32_t h, astc_metrics_t *m) {
    uint64_t n_px = (uint64_t)w * h;
    double sse = 0.0, sae = 0.0, a_sae = 0.0;
    int max_e = 0, a_max_e = 0;
    double mean_x = 0.0, mean_y = 0.0;
    for (uint64_t i = 0; i < n_px; i++) {
        for (int c = 0; c < 4; c++) {
            int r = ref[i * 4 + c], d = dec[i * 4 + c];
            int e = abs(r - d);
            sse += (double)e * e;
            sae += (double)e;
            if (e > max_e) max_e = e;
            if (c == 3) {
                a_sae += (double)e;
                if (e > a_max_e) a_max_e = e;
            }
            if (c < 3) {
                mean_x += (double)r;
                mean_y += (double)d;
            }
        }
    }
    double n_ch = (double)(n_px * 4u);
    double mse = sse / n_ch;
    m->psnr_db = (mse <= 1e-12) ? 99.99 : (10.0 * log10((255.0 * 255.0) / mse));
    m->mae = sae / n_ch;
    m->max_err = max_e;
    m->alpha_mae = a_sae / (double)n_px;
    m->alpha_max_err = a_max_e;

    // Global RGB SSIM across luminance-averaged channels
    double n3 = (double)(n_px * 3u);
    mean_x /= n3;
    mean_y /= n3;
    double var_x = 0.0, var_y = 0.0, cov = 0.0;
    for (uint64_t i = 0; i < n_px; i++) {
        for (int c = 0; c < 3; c++) {
            double dx = (double)ref[i * 4 + c] - mean_x;
            double dy = (double)dec[i * 4 + c] - mean_y;
            var_x += dx * dx;
            var_y += dy * dy;
            cov += dx * dy;
        }
    }
    var_x /= n3;
    var_y /= n3;
    cov /= n3;
    const double C1 = 6.5025, C2 = 58.5225;
    m->ssim = ((2.0 * mean_x * mean_y + C1) * (2.0 * cov + C2)) /
              ((mean_x * mean_x + mean_y * mean_y + C1) * (var_x + var_y + C2));
}

static void fill_pattern(uint8_t *rgba, uint32_t w, uint32_t h, uint32_t stride, int pat) {
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = rgba + ((size_t)y * stride + x) * 4u;
            switch (pat) {
            case 0: p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 255; break; // solid black
            case 1: p[0] = 255; p[1] = 255; p[2] = 255; p[3] = 255; break; // solid white
            case 2: p[0] = 200; p[1] = 45; p[2] = 90; p[3] = 128; break; // solid RGBA
            case 3: // smooth RGB gradient
                p[0] = (uint8_t)((x * 255u) / (w > 1u ? w - 1u : 1u));
                p[1] = (uint8_t)((y * 255u) / (h > 1u ? h - 1u : 1u));
                p[2] = (uint8_t)(((x + y) * 255u) / ((w + h > 2u) ? (w + h - 2u) : 1u));
                p[3] = 255;
                break;
            case 4: // smooth RGBA gradient + alpha ramp
                p[0] = (uint8_t)((x * 255u) / (w > 1u ? w - 1u : 1u));
                p[1] = (uint8_t)((y * 255u) / (h > 1u ? h - 1u : 1u));
                p[2] = (uint8_t)(255u - p[0]);
                p[3] = (uint8_t)(((x ^ y) & 1u) ? ((y * 255u) / (h > 1u ? h - 1u : 1u)) : 255u);
                break;
            case 5: { // high-freq checkerboard + sharp edge
                int chk = ((x >> 1) ^ (y >> 1)) & 1;
                p[0] = chk ? 240 : 20;
                p[1] = chk ? 30 : 220;
                p[2] = ((x < w / 2) ? 200 : 40);
                p[3] = (x == y) ? 0 : 255;
                break;
            }
            case 6: { // deterministic uncorrelated noise texture
                uint32_t h32 = (x * 73856093u) ^ (y * 19349663u) ^ 0x9e3779b9u;
                p[0] = (uint8_t)(64 + ((x * 127u) / (w ? w : 1u)) + (h32 & 31u));
                p[1] = (uint8_t)(48 + ((y * 159u) / (h ? h : 1u)) + ((h32 >> 8) & 31u));
                p[2] = (uint8_t)(80 + (((x + y) * 95u) / (w + h ? w + h : 1u)) + ((h32 >> 16) & 31u));
                p[3] = ((h32 >> 24) & 3u) ? 255 : (uint8_t)(64 + ((h32 >> 20) & 127u));
                break;
            }
            default: { // correlated natural-like surface (smooth shading + macro/micro detail)
                float fx = (float)x / (float)(w > 1u ? w - 1u : 1u);
                float fy = (float)y / (float)(h > 1u ? h - 1u : 1u);
                float wave = 0.5f + 0.35f * sinf(fx * 18.0f + fy * 12.0f) + 0.15f * cosf(fx * 42.0f - fy * 31.0f);
                p[0] = (uint8_t)(40.0f + 170.0f * wave * (0.4f + 0.6f * fx));
                p[1] = (uint8_t)(60.0f + 165.0f * wave * (0.3f + 0.7f * fy));
                p[2] = (uint8_t)(30.0f + 140.0f * (1.0f - 0.5f * wave));
                p[3] = 255;
                break;
            }
            }
        }
    }
}

typedef struct {
    VkDescriptorSetLayout dsl;
    VkPipelineLayout lay;
    VkPipeline pipe;
    VkSampler samp;
} hw_samp_ctx_t;

static uint8_t srgb_to_lin_u8(uint8_t v) {
    float s = (float)v / 255.0f;
    float l = (s <= 0.04045f) ? (s / 12.92f) : powf((s + 0.055f) / 1.055f, 2.4f);
    int out = (int)lroundf(l * 255.0f);
    return (uint8_t)(out < 0 ? 0 : (out > 255 ? 255 : out));
}

static int cmp_dbl(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static int hw_sample_astc_verify(VkCommandPool cp, VkFence f, PFN_vkFreeCommandBuffers p_free_cb,
                                 hw_samp_ctx_t *hs, VkBuffer astc_buf, VkDeviceSize astc_sz,
                                 uint32_t w, uint32_t h, int srgb, const uint8_t *sw_dec, int *max_diff_out) {
    *max_diff_out = -1;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory imem = VK_NULL_HANDLE;
    VkImageView iv = VK_NULL_HANDLE;
    astc_test_buf_t out_b = {0};
    int ok = 0;
    VkFormat vk_fmt = srgb ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;

    VkImageCreateInfo ici = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vk_fmt,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vk.vkCreateImage(V.dev, &ici, NULL, &img)) goto done;
    VkMemoryRequirements mr;
    vk.vkGetImageMemoryRequirements(V.dev, img, &mr);
    uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (mt == UINT32_MAX) mt = vka_mem_type(mr.memoryTypeBits, 0, 0);
    if (mt == UINT32_MAX) goto done;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
    if (vk.vkAllocateMemory(V.dev, &ai, NULL, &imem)) goto done;
    if (vk.vkBindImageMemory(V.dev, img, imem, 0)) goto done;

    VkImageViewCreateInfo ivci = {
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = vk_fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vk.vkCreateImageView(V.dev, &ivci, NULL, &iv)) goto done;

    VkDeviceSize out_sz = (VkDeviceSize)w * h * 4u;
    if (!tbuf_make(&out_b, out_sz)) goto done;

    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk.vkAllocateCommandBuffers(V.dev, &cai, &cb)) goto done;
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &cbi);

    VkImageMemoryBarrier b1 = {
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);

    VkBufferImageCopy bic = {
        .bufferOffset = 0,
        .bufferRowLength = ((w + 3u) & ~3u),
        .bufferImageHeight = ((h + 3u) & ~3u),
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {w, h, 1},
    };
    (void)astc_sz;
    vk.vkCmdCopyBufferToImage(cb, astc_buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

    VkImageMemoryBarrier b2 = {
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b2);

    VkDescriptorImageInfo dii = {hs->samp, iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo dbi = {out_b.buf, 0, out_sz};
    VkWriteDescriptorSet wr[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi},
    };
    astc_sample_pc_t pc = {w, h};
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, hs->pipe);
    vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, hs->lay, 0, 2, wr);
    vk.vkCmdPushConstants(cb, hs->lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk.vkCmdDispatch(cb, (w + 7u) >> 3u, (h + 7u) >> 3u, 1u);

    VkMemoryBarrier mb = {
        VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vk.vkEndCommandBuffer(cb);

    vk.vkResetFences(V.dev, 1, &f);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (!vk.vkQueueSubmit(V.q, 1, &si, f) && !vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull)) {
        int max_d = 0;
        size_t n_bytes = (size_t)w * h * 4u;
        for (size_t i = 0; i < n_bytes; i++) {
            uint8_t ref_v = (srgb && (i & 3u) != 3u) ? srgb_to_lin_u8(sw_dec[i]) : sw_dec[i];
            int d = abs((int)out_b.ptr[i] - (int)ref_v);
            if (d > max_d) max_d = d;
        }
        *max_diff_out = max_d;
        ok = (max_d <= (srgb ? 2 : 1));
    }
    if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);

done:
    tbuf_free(&out_b);
    if (iv) vk.vkDestroyImageView(V.dev, iv, NULL);
    if (imem) vk.vkFreeMemory(V.dev, imem, NULL);
    if (img) vk.vkDestroyImage(V.dev, img, NULL);
    return ok;
}

int vka_astc_gpu_selftest(void) {
    if (!vka_astc_gpu_init()) {
        VRED("M9C-C ASTC_SELFTEST: vka_astc_gpu_init failed (astc_ldr=%d astc_caps=0x%x)", V.astc_ldr, V.astc_caps);
        return 1;
    }

    PFN_vkCreateCommandPool p_create_cp = (PFN_vkCreateCommandPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool p_destroy_cp = (PFN_vkDestroyCommandPool)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyCommandPool");
    PFN_vkFreeCommandBuffers p_free_cb = (PFN_vkFreeCommandBuffers)vk.vkGetDeviceProcAddr(V.dev, "vkFreeCommandBuffers");
    PFN_vkCreateQueryPool p_create_qp = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    PFN_vkDestroyQueryPool p_destroy_qp = (PFN_vkDestroyQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyQueryPool");
    PFN_vkCmdResetQueryPool p_reset_qp = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    PFN_vkCmdWriteTimestamp p_write_ts = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp");
    PFN_vkGetQueryPoolResults p_get_qp = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkCreateSampler p_create_samp = (PFN_vkCreateSampler)vk.vkGetDeviceProcAddr(V.dev, "vkCreateSampler");
    PFN_vkDestroySampler p_destroy_samp = (PFN_vkDestroySampler)vk.vkGetDeviceProcAddr(V.dev, "vkDestroySampler");
    if (!p_create_cp || !p_destroy_cp) return 2;

    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    if (p_create_cp(V.dev, &cpi, NULL, &cp)) return 3;

    VkFence f = VK_NULL_HANDLE;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkCreateFence(V.dev, &fi, NULL, &f)) { p_destroy_cp(V.dev, cp, NULL); return 4; }

    VkQueryPool qp = VK_NULL_HANDLE;
    uint32_t ts_valid_bits = 0;
    if (vk.vkGetPhysicalDeviceQueueFamilyProperties) {
        uint32_t qfc = 0;
        vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qfc, NULL);
        if (qfc > 0 && V.qf < qfc) {
            VkQueueFamilyProperties *qfp = (VkQueueFamilyProperties *)calloc(qfc, sizeof *qfp);
            if (qfp) {
                vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qfc, qfp);
                ts_valid_bits = qfp[V.qf].timestampValidBits;
                free(qfp);
            }
        }
    }
    if (p_create_qp && V.props.limits.timestampPeriod > 0.0f && ts_valid_bits > 0) {
        VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        p_create_qp(V.dev, &qpi, NULL, &qp);
    }
    VLOG("M9C-D ASTC_TIMER: timestampPeriod=%.4fns timestampValidBits=%u queryPool=%d",
         V.props.limits.timestampPeriod, ts_valid_bits, qp != VK_NULL_HANDLE);

    // Initialize hardware ASTC sampler pipeline
    hw_samp_ctx_t hs = {0};
    int hs_ok = 0;
    if (p_create_samp) {
        VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                             .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                             .bindingCount = 2, .pBindings = b};
        VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(astc_sample_pc_t)};
        VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                   .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        if (!vk.vkCreateDescriptorSetLayout(V.dev, &dli, NULL, &hs.dsl)) {
            VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &hs.dsl,
                                              .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
            if (!vk.vkCreatePipelineLayout(V.dev, &pli, NULL, &hs.lay) && !p_create_samp(V.dev, &sci, NULL, &hs.samp)) {
                hs.pipe = make_comp_pipe(k_astc_sample_test_spv, sizeof k_astc_sample_test_spv, hs.lay);
                hs_ok = (hs.pipe != VK_NULL_HANDLE);
            }
        }
    }

    typedef struct {
        const char *name;
        uint32_t w, h, stride;
        int pat;
        int srgb;
        int hw_verify;
    } test_case_t;
    const test_case_t cases[] = {
        {"solid_black_64",  64,  64,  64,  0, 0, 1},
        {"solid_white_64",  64,  64,  64,  1, 0, 1},
        {"solid_rgba_64",   64,  64,  64,  2, 0, 1},
        {"grad_rgb_128",    128, 128, 128, 3, 0, 1},
        {"grad_rgba_128",   128, 128, 128, 4, 0, 1},
        {"checker_128",     128, 128, 128, 5, 0, 1},
        {"natural_256",     256, 256, 256, 6, 0, 1},
        {"corr_natural_256",256, 256, 256, 7, 0, 1},
        {"srgb_grad_64",    64,  64,  64,  3, 1, 1},
        {"odd_1x1",         1,   1,   1,   6, 0, 1},
        {"odd_2x2",         2,   2,   2,   4, 0, 1},
        {"odd_3x3",         3,   3,   3,   5, 0, 1},
        {"odd_5x5",         5,   5,   5,   6, 0, 1},
        {"odd_7x9",         7,   9,   7,   4, 0, 1},
        {"odd_13x17",       13,  17,  13,  6, 0, 1},
        {"odd_257x129",     257, 129, 257, 6, 0, 1},
        {"strided_13x11",   13,  11,  32,  6, 0, 1},
    };

    int fails = 0;
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        const test_case_t *tc = &cases[ci];
        uint32_t bx = (tc->w + 3u) >> 2u, by = (tc->h + 3u) >> 2u;
        VkDeviceSize src_sz = (VkDeviceSize)tc->h * tc->stride * 4u;
        VkDeviceSize dst_sz = (VkDeviceSize)bx * by * 16u;
        astc_test_buf_t in_b = {0}, out_b = {0};
        if (!tbuf_make(&in_b, src_sz) || !tbuf_make(&out_b, dst_sz)) {
            tbuf_free(&in_b); tbuf_free(&out_b); fails++; continue;
        }
        fill_pattern(in_b.ptr, tc->w, tc->h, tc->stride, tc->pat);

        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        vk.vkAllocateCommandBuffers(V.dev, &cai, &cb);
        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vk.vkBeginCommandBuffer(cb, &cbi);
        int ok = vka_astc_gpu_encode_4x4(cb, in_b.buf, 0, src_sz, out_b.buf, 0, dst_sz, tc->w, tc->h, tc->stride);
        vk.vkEndCommandBuffer(cb);
        vk.vkResetFences(V.dev, 1, &f);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        if (!ok || vk.vkQueueSubmit(V.q, 1, &si, f) || vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull)) {
            if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);
            tbuf_free(&in_b); tbuf_free(&out_b); fails++; continue;
        }
        if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);

        // Independent software ASTC decode + block syntax check
        int invalid = 0;
        uint8_t blk_rgba[64];
        for (uint32_t b = 0; b < bx * by; b++) {
            if (!astc_decode_block(out_b.ptr + (size_t)b * 16u, 4, 4, tc->srgb != 0, blk_rgba)) {
                invalid++;
            }
        }
        uint8_t *tight_ref = (uint8_t *)malloc((size_t)tc->w * tc->h * 4u);
        uint8_t *sw_dec = (uint8_t *)malloc((size_t)tc->w * tc->h * 4u);
        for (uint32_t y = 0; y < tc->h; y++) {
            memcpy(tight_ref + (size_t)y * tc->w * 4u, in_b.ptr + (size_t)y * tc->stride * 4u, (size_t)tc->w * 4u);
        }
        astc_decode_ldr(out_b.ptr, tc->w, tc->h, 4, 4, tc->srgb != 0, sw_dec);

        astc_metrics_t m = {0};
        compute_metrics(tight_ref, sw_dec, tc->w, tc->h, &m);
        m.invalid_blocks = invalid;

        int hw_diff = -1;
        int hw_pass = 1;
        if (tc->hw_verify && hs_ok) {
            hw_pass = hw_sample_astc_verify(cp, f, p_free_cb, &hs, out_b.buf, dst_sz, tc->w, tc->h, tc->srgb, sw_dec, &hw_diff);
        }

        int pass = (invalid == 0) && hw_pass;
        if (!pass) fails++;
        VLOG("M9C-C ASTC_SELFTEST [%s] %ux%u (stride=%u srgb=%d): %s invalid=%d PSNR=%.2fdB SSIM=%.4f MAE=%.2f maxErr=%d aMAE=%.2f aMax=%d hwDiff=%d",
             tc->name, tc->w, tc->h, tc->stride, tc->srgb, pass ? "PASS" : "FAIL",
             invalid, m.psnr_db, m.ssim, m.mae, m.max_err, m.alpha_mae, m.alpha_max_err, hw_diff);

        free(tight_ref);
        free(sw_dec);
        tbuf_free(&in_b);
        tbuf_free(&out_b);
    }

    // Synthetic BC1/BC2/BC3/BC7 -> RGBA8 -> ASTC 4x4 pipeline verification (64x64)
    const int bc_fmts[] = {0x42, 0x43, 0x44, 0x4D};
    const char *bc_names[] = {"BC1_RGBA", "BC2", "BC3", "BC7"};
    for (int bi = 0; bi < 4; bi++) {
        uint32_t w = 64, h = 64;
        uint32_t bpp_blk = (bc_fmts[bi] == 0x42) ? 8u : 16u;
        size_t bc_sz = (size_t)(w / 4u) * (h / 4u) * bpp_blk;
        uint8_t *bc_src = (uint8_t *)malloc(bc_sz);
        for (size_t i = 0; i < bc_sz; i++) bc_src[i] = (uint8_t)((i * 37u + bi * 73u) & 0xFFu);

        VkDeviceSize src_sz = (VkDeviceSize)w * h * 4u;
        VkDeviceSize dst_sz = (VkDeviceSize)(w / 4u) * (h / 4u) * 16u;
        astc_test_buf_t in_b = {0}, out_b = {0};
        if (tbuf_make(&in_b, src_sz) && tbuf_make(&out_b, dst_sz) && !vka_bc_decode(bc_fmts[bi], bc_src, in_b.ptr, w, h)) {
            VkCommandBuffer cb = VK_NULL_HANDLE;
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            vk.vkAllocateCommandBuffers(V.dev, &cai, &cb);
            VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk.vkBeginCommandBuffer(cb, &cbi);
            int ok = vka_astc_gpu_encode_4x4(cb, in_b.buf, 0, src_sz, out_b.buf, 0, dst_sz, w, h, w);
            vk.vkEndCommandBuffer(cb);
            vk.vkResetFences(V.dev, 1, &f);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            if (ok && !vk.vkQueueSubmit(V.q, 1, &si, f) && !vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull)) {
                uint8_t *sw_dec = (uint8_t *)malloc(src_sz);
                int inv = 0;
                uint8_t blk_rgba[64];
                for (uint32_t b = 0; b < (w / 4u) * (h / 4u); b++) {
                    if (!astc_decode_block(out_b.ptr + (size_t)b * 16u, 4, 4, false, blk_rgba)) inv++;
                }
                astc_decode_ldr(out_b.ptr, w, h, 4, 4, false, sw_dec);
                astc_metrics_t m = {0};
                compute_metrics(in_b.ptr, sw_dec, w, h, &m);
                int hw_diff = -1;
                int hw_ok = hs_ok ? hw_sample_astc_verify(cp, f, p_free_cb, &hs, out_b.buf, dst_sz, w, h, 0, sw_dec, &hw_diff) : 1;
                if (inv || !hw_ok) fails++;
                VLOG("M9C-C ASTC_SELFTEST [bcn_%s->ASTC4x4] 64x64: %s invalid=%d PSNR=%.2fdB SSIM=%.4f MAE=%.2f maxErr=%d hwDiff=%d",
                     bc_names[bi], (inv == 0 && hw_ok) ? "PASS" : "FAIL", inv, m.psnr_db, m.ssim, m.mae, m.max_err, hw_diff);
                free(sw_dec);
            } else {
                fails++;
            }
            if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);
        } else {
            fails++;
        }
        tbuf_free(&in_b);
        tbuf_free(&out_b);
        free(bc_src);
    }

    // Performance benchmark across 64x64 .. 4096x4096
    const uint32_t bench_dims[] = {64u, 256u, 512u, 1024u, 2048u, 4096u};
    for (size_t bi = 0; bi < sizeof(bench_dims) / sizeof(bench_dims[0]); bi++) {
        uint32_t dim = bench_dims[bi];
        VkDeviceSize src_sz = (VkDeviceSize)dim * dim * 4u;
        VkDeviceSize dst_sz = (VkDeviceSize)(dim / 4u) * (dim / 4u) * 16u;
        astc_test_buf_t in_b = {0}, out_b = {0};
        if (!tbuf_make(&in_b, src_sz) || !tbuf_make(&out_b, dst_sz)) {
            VLOG("M9C-C ASTC_BENCH %ux%u: skipped (alloc failed: src=%lluMB dst=%lluMB)",
                 dim, dim, (unsigned long long)(src_sz >> 20), (unsigned long long)(dst_sz >> 20));
            tbuf_free(&in_b); tbuf_free(&out_b);
            continue;
        }
        fill_pattern(in_b.ptr, dim, dim, dim, 7);

        enum { BENCH_ITERS = 11 };
        double rec_ms[BENCH_ITERS], gpu_ms_arr[BENCH_ITERS], e2e_ms_arr[BENCH_ITERS];
        int ts_ok_cnt = 0;
        for (int it = -1; it < BENCH_ITERS; it++) {
            memset(out_b.ptr, 0, (size_t)dst_sz);
            VkCommandBuffer cb = VK_NULL_HANDLE;
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            vk.vkAllocateCommandBuffers(V.dev, &cai, &cb);
            VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            uint64_t r0 = astc_now_ns();
            vk.vkBeginCommandBuffer(cb, &cbi);
            if (qp && p_reset_qp && p_write_ts) {
                p_reset_qp(cb, qp, 0, 2);
                p_write_ts(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
            }
            vka_astc_gpu_encode_4x4(cb, in_b.buf, 0, src_sz, out_b.buf, 0, dst_sz, dim, dim, dim);
            if (qp && p_write_ts) p_write_ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
            vk.vkEndCommandBuffer(cb);
            uint64_t r1 = astc_now_ns();

            vk.vkResetFences(V.dev, 1, &f);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            uint64_t w0 = astc_now_ns();
            vk.vkQueueSubmit(V.q, 1, &si, f);
            vk.vkWaitForFences(V.dev, 1, &f, VK_TRUE, 5000000000ull);
            uint64_t w1 = astc_now_ns();

            double e2e_ms = (double)(w1 - r0) / 1e6;
            double gpu_ms = (double)(w1 - w0) / 1e6;
            if (qp && p_get_qp) {
                uint64_t ts[2] = {0, 0};
                if (!p_get_qp(V.dev, qp, 0, 2, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)) {
                    uint64_t mask = (ts_valid_bits >= 64) ? ~0ull : ((1ull << ts_valid_bits) - 1ull);
                    uint64_t dt = (ts[1] - ts[0]) & mask;
                    gpu_ms = ((double)dt * (double)V.props.limits.timestampPeriod) / 1e6;
                    if (it >= 0) ts_ok_cnt++;
                }
            }
            if (it >= 0) {
                rec_ms[it] = (double)(r1 - r0) / 1e6;
                gpu_ms_arr[it] = gpu_ms;
                e2e_ms_arr[it] = e2e_ms;
            }
            if (p_free_cb) p_free_cb(V.dev, cp, 1, &cb);
        }
        // Verify all output blocks were actually written & are valid ASTC blocks
        uint32_t total_blks = (dim / 4u) * (dim / 4u);
        uint32_t inv_blks = 0, zero_blks = 0;
        uint8_t blk_rgba[64];
        for (uint32_t k = 0; k < total_blks; k++) {
            const uint8_t *bp = out_b.ptr + (size_t)k * 16u;
            uint64_t lo = *(const uint64_t *)bp, hi = *(const uint64_t *)(bp + 8);
            if (lo == 0 && hi == 0) zero_blks++;
            if (!astc_decode_block(bp, 4, 4, false, blk_rgba)) inv_blks++;
        }
        if (inv_blks || zero_blks) fails++;

        qsort(rec_ms, BENCH_ITERS, sizeof(double), cmp_dbl);
        qsort(gpu_ms_arr, BENCH_ITERS, sizeof(double), cmp_dbl);
        qsort(e2e_ms_arr, BENCH_ITERS, sizeof(double), cmp_dbl);
        double gpu_med = gpu_ms_arr[BENCH_ITERS / 2];
        double gpu_p95 = gpu_ms_arr[BENCH_ITERS - 1]; // 11 samples: max ~ p95+
        double gpu_max = gpu_ms_arr[BENCH_ITERS - 1];
        double rec_med = rec_ms[BENCH_ITERS / 2];
        double e2e_med = e2e_ms_arr[BENCH_ITERS / 2];
        double mib_in = (double)src_sz / (1024.0 * 1024.0);
        double gpu_mibs = (gpu_med > 0.0) ? (mib_in / (gpu_med / 1000.0)) : 0.0;
        double e2e_mibs = (e2e_med > 0.0) ? (mib_in / (e2e_med / 1000.0)) : 0.0;
        VLOG("M9C-D ASTC_BENCH %ux%u (ts=%d/%d blks=%u inv=%u zero=%u): cpuRecMed=%.3fms gpuMed=%.3fms gpuP95=%.3fms gpuMax=%.3fms e2eMed=%.3fms gpu=%.1fMiB/s e2e=%.1fMiB/s temp=%.2f+%.2fMiB",
             dim, dim, ts_ok_cnt, BENCH_ITERS, total_blks, inv_blks, zero_blks,
             rec_med, gpu_med, gpu_p95, gpu_max, e2e_med, gpu_mibs, e2e_mibs,
             mib_in, (double)dst_sz / (1024.0 * 1024.0));
        tbuf_free(&in_b);
        tbuf_free(&out_b);
    }

    if (hs.pipe) vk.vkDestroyPipeline(V.dev, hs.pipe, NULL);
    if (hs.samp && p_destroy_samp) p_destroy_samp(V.dev, hs.samp, NULL);
    if (hs.lay) vk.vkDestroyPipelineLayout(V.dev, hs.lay, NULL);
    if (hs.dsl) vk.vkDestroyDescriptorSetLayout(V.dev, hs.dsl, NULL);
    if (qp && p_destroy_qp) p_destroy_qp(V.dev, qp, NULL);
    vk.vkDestroyFence(V.dev, f, NULL);
    p_destroy_cp(V.dev, cp, NULL);

    VLOG("M9C-C ASTC_SELFTEST SUMMARY: fails=%d", fails);
    return fails;
}
#endif // __ANDROID__
