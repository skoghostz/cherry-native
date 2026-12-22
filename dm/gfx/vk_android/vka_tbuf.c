// Buffer textures (NVN_TEXTURE_TARGET_BUFFER) on the Vulkan replay. On NVN a buffer texture is a typed view of a pool's memory, read through a texture handle; the library's
// binding records say how a shader takes one:
//   - a texel buffer descriptor (UNIFORM_TEXEL_BUFFER, or STORAGE_TEXEL_BUFFER for an image slot): a VkBufferView over the placed guest memory, the segment's own buffer
//     (vka_mem.c), so it reads and writes the memory itself, in GPU order. Views are kept per (buffer, offset, range, format) and made again once a segment's buffer is
//     destroyed (vka_seg_gen); a view that goes is destroyed when the GPU is past the submission recorded then (vka_after)
//   - a sampled image: the translator reads a 1D fetch it cannot tell from a buffer read as 2D at (x & 0x3FFF, x >> 14) (dm/third_party/ryujinx/README.md, the Mac host's
//     tbuf_as_2d), or as a 1D image. Vulkan cannot sample a buffer through an image descriptor, so the buffer is copied into an image of 16384-texel rows (or a 1D image) on
//     the GPU, from the same guest memory, outside the render pass and between full barriers: at its first use in a frame and again after a GPU write into its memory was
//     recorded since its last copy (vka_tbuf_wrote, from the texture code's write tracking, vka_tex.c gw_add), so it reads what the work before it wrote
// Unreal Engine 5 reads its per-object data in vertex shaders this way (Orbitals: the title screen's one plane read zeros and was never drawn, the background stayed black).
// Not done: a buffer texture bound as a storage image (its writes would have to go back to the memory); it reads and writes nothing (logged)
#include "vka.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

uint64_t vka_frame(void);
void vka_mem_describe(uint64_t addr, char *out, size_t n);   // (vka_mem.c, diagnostics)
VkResult vka_imem_bind_kind(VkImage img, uint32_t type, const VkMemoryRequirements *mr, int kind, vka_imem *m);   // (vka_imgmem.c)
enum { ROW = 16384, NVIEW = 256, NIMG = 4096, NBUCKET = 4096, IDLE = 300 };

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct { int id, format; uint64_t addr, bytes; uint32_t elems; vka_fmt f; } tb_t;
static int tb_of(int id, tb_t *t) {
    if (!vka_tex_id_buffer(id, &t->addr, &t->elems, &t->format) || !t->elems) return 0;
    if (!vka_fmt_of(t->format, &t->f)) return 0;   // (logged by vka_fmt_of)
    if (t->f.bw != 1 || t->f.bh != 1 || t->f.kind >= 3 || !t->f.bpb) { VRED_ONCE("buffer texture of NVN format %#x: not a plain colour format, not bound", t->format); return 0; }
    t->id = id; t->bytes = (uint64_t)t->elems * t->f.bpb;
    return 1;
}
static int not_placed(const tb_t *t, const char *as) {
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) { char seg[400]; vka_mem_describe(t->addr, seg, sizeof seg);
        VRED("buffer texture ID %d (%u elements, format %#x) at %#llx: its %llu bytes are not in placed guest memory, it is not bound as a %s (%s)", t->id, t->elems, t->format,
             (unsigned long long)t->addr, (unsigned long long)t->bytes, as, seg); }
    return 0;
}

// ---------- Texel buffer views ----------
typedef struct { VkBuffer buf; VkDeviceSize off, range; VkFormat fmt; VkBufferView v; uint64_t last; } tview;
static tview g_v[NVIEW]; static int g_nv; static uint32_t g_vgen;
static void destroy_view(void *a) { vk.vkDestroyBufferView(V.dev, (VkBufferView)a, NULL); }
static void retire_view(VkBufferView v) { if (v) vka_after(vka_fence_last() + 1, destroy_view, (void *)v); }   // (after the submission being recorded, as vka_tex.c)
// DM_VK_TBUF (live; A/B): 1 (default) binds buffer textures as above, 2 leaves the storage texel buffers unbound (shaders read buffer textures but write none), 0 binds none (as before)
static int tbuf_mode(void) { return VKA_ENV("DM_VK_TBUF", 1); }
// The offset a view of texels of bpb bytes may start at. The segment buffers have both texel buffer usages (vka_mem.c), so both rules apply: minTexelBufferOffsetAlignment, or
// with texelBufferAlignment (vka_dev.c) each usage's Vulkan 1.3 alignment, or one texel where the device allows it (one component for a texel of 3n bytes)
static VkDeviceSize view_align(uint32_t bpb) {
    if (!V.tb_align || !bpb) return V.props.limits.minTexelBufferOffsetAlignment;
    VkDeviceSize texel = bpb % 3 ? bpb : bpb / 3;
    VkDeviceSize u = V.tb_align_u1 && texel < V.tb_align_u ? texel : V.tb_align_u, st = V.tb_align_s1 && texel < V.tb_align_s ? texel : V.tb_align_s;
    return u > st ? u : st;   // (powers of two: the larger is a multiple of the smaller)
}
VkBufferView vka_tbuf_view(int id, int writes) {
    int mode = tbuf_mode(); if (!mode || (writes && mode == 2)) return VK_NULL_HANDLE;
    tb_t t; if (!tb_of(id, &t)) return VK_NULL_HANDLE;
    uint64_t max = V.props.limits.maxTexelBufferElements, n = t.elems < max ? t.elems : max;
    if (n < t.elems) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("buffer texture ID %d: %u elements, the device's texel buffers hold %llu: the rest reads as zero", id, t.elems, (unsigned long long)max); }
    VkDeviceSize range = (VkDeviceSize)n * t.f.bpb, off = 0; VkBuffer buf = VK_NULL_HANDLE;
    if (vka_addr_run(t.addr, range, &buf, &off) < range) { not_placed(&t, "texel buffer"); return VK_NULL_HANDLE; }
    VkDeviceSize al = view_align(t.f.bpb);
    if (al > 1 && off % al) {
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8)
            VRED("buffer texture ID %d at %#llx: offset %#llx in its segment is not a multiple of the device's texel buffer alignment %llu: not bound", id, (unsigned long long)t.addr, (unsigned long long)off, (unsigned long long)al);
        return VK_NULL_HANDLE;
    }
    VkFormat fmt = t.f.vk;   // (an sRGB format's raw twin: a texel buffer has no sRGB decode)
    VkFormatProperties fp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, fmt, &fp);
    VkFormatFeatureFlags need = writes ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
    if (!(fp.bufferFeatures & need)) {
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8)
            VRED("buffer texture ID %d: VkFormat %d is not a %s texel buffer format on this device: not bound", id, fmt, writes ? "storage" : "uniform");
        return VK_NULL_HANDLE;
    }
    if (writes) vka_tex_gw_opaque(t.addr, range);   // the shader may store into the memory: images over it are uploaded again (vka_tex.c)
    uint64_t now = vka_frame();
    pthread_mutex_lock(&g_mu);
    uint32_t gen = atomic_load(&vka_seg_gen);
    if (gen != g_vgen) { for (int i = 0; i < g_nv; i++) retire_view(g_v[i].v); g_nv = 0; g_vgen = gen; }
    for (int i = 0; i < g_nv; i++) if (g_v[i].buf == buf && g_v[i].off == off && g_v[i].range == range && g_v[i].fmt == fmt) { g_v[i].last = now; VkBufferView v = g_v[i].v; pthread_mutex_unlock(&g_mu); return v; }
    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buf, .format = fmt, .offset = off, .range = range};
    VkBufferView v = VK_NULL_HANDLE; VkResult r = vk.vkCreateBufferView(V.dev, &ci, NULL, &v);
    if (r) { pthread_mutex_unlock(&g_mu); static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("buffer texture ID %d: vkCreateBufferView (VkFormat %d, %llu bytes) failed (%d): not bound", id, fmt, (unsigned long long)range, r); return VK_NULL_HANDLE; }
    int slot = g_nv < NVIEW ? g_nv++ : 0;
    if (slot == 0 && g_nv == NVIEW) { for (int i = 1; i < NVIEW; i++) if (g_v[i].last < g_v[slot].last) slot = i; retire_view(g_v[slot].v); }
    g_v[slot] = (tview){buf, off, range, fmt, v, now};
    static int noted; if (!noted++) VLOGQ(tex, "buffer textures: bound as texel buffers over guest memory (first: texture ID %d, %u elements, VkFormat %d)", id, t.elems, fmt);
    pthread_mutex_unlock(&g_mu);
    return v;
}

// ---------- Images of buffer textures ----------
// Kept by address, size, format and shape. A frame can read hundreds of buffer textures (Unreal's vertex shaders read each mesh's data this way): with fewer images than it
// reads, every draw made one again, in the place of another. Over the count none read in this frame is dropped (img_fit): with the list full of those a new image is
// not made. The ones not read for IDLE frames go at the sweep as a frame begins (vka_tbuf_frame), with or without a new one to make. Their
// memory is the shared image memory's (vka_imgmem.c), in the blocks of the images made from the game's storage, which an area change lets go together: 4,096
// allocations of their own beside the textures' would run into the device's maxMemoryAllocationCount
typedef struct { uint64_t addr, bytes, last, copied_frame; uint32_t elems, w, h; int format, is2d, laid, dirty, next; VkImage img; vka_imem m; VkImageView v; } timg;
static timg g_i[NIMG]; static _Atomic int g_ni;
static uint64_t g_ibytes;   // (g_mu held) the images' memory: the sum of img_mem
// What an image's memory holds: its run's 256-byte units in a shared block, or its own allocation (one that held another image before can be an eighth larger than asked)
static uint64_t img_mem(const vka_imem *m) { return m->blk ? (uint64_t)m->units * 256 : m->size; }
static struct { uint64_t lo, hi; } g_ir[NIMG];   // each image's memory, for vka_tbuf_wrote
static int g_ih[NBUCKET];   // index + 1 of a bucket's first image, 0 = none
static int *bucket(uint64_t addr, uint32_t elems, int format, int is2d) {
    uint64_t h = (addr ^ (uint64_t)elems << 40 ^ (uint64_t)(uint32_t)format << 8 ^ (uint64_t)is2d) * 0x9E3779B97F4A7C15ull;
    return &g_ih[h >> 52];
}
static void img_link(int i) { int *b = bucket(g_i[i].addr, g_i[i].elems, g_i[i].format, g_i[i].is2d); g_i[i].next = *b; *b = i + 1; g_ir[i].lo = g_i[i].addr; g_ir[i].hi = g_i[i].addr + g_i[i].bytes; }
static void img_unlink(int i) { int *b = bucket(g_i[i].addr, g_i[i].elems, g_i[i].format, g_i[i].is2d); while (*b && *b != i + 1) b = &g_i[*b - 1].next; if (*b) *b = g_i[i].next; }
void vka_tbuf_wrote(uint64_t addr, uint64_t n) {
    if (!atomic_load_explicit(&g_ni, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_mu);
    for (int i = 0, k = g_ni; i < k; i++) if (addr < g_ir[i].hi && g_ir[i].lo < addr + n) g_i[i].dirty = 1;
    pthread_mutex_unlock(&g_mu);
}
static void img_free(timg *x) {
    if (x->v) vk.vkDestroyImageView(V.dev, x->v, NULL);
    if (x->img) vk.vkDestroyImage(V.dev, x->img, NULL);
    vka_imem_free(&x->m);   // after the image (vka_after: the GPU is done with it)
}
static void destroy_img(void *a) { img_free(a); free(a); }
static int img_drop(int i) {   // (g_mu held; the last image takes its place) 0 = no memory for the record its destruction waits in: it stays
    timg *c = malloc(sizeof *c); if (!c) return 0;
    int e = g_ni - 1;
    *c = g_i[i]; img_unlink(i); g_ibytes -= img_mem(&c->m);
    vka_after(vka_fence_last() + 1, destroy_img, c);   // (after the submission being recorded, which may hold commands that read it: as vka_tex.c)
    if (i != e) { img_unlink(e); g_i[i] = g_i[e]; img_link(i); }
    g_ni = e; return 1;
}
// DM_VK_TBUF_IMAGES (live): the most images kept, 1 to NIMG
static int img_max(void) { int n = VKA_ENV("DM_VK_TBUF_IMAGES", 4096); return n < 1 ? 1 : n > NIMG ? NIMG : n; }
// DM_VK_TBUF_IMAGES_MB (live): the most the images' memory holds (img_mem), in MiB: 256, 128 with RAM saver, 64 with Strong (the default on 8 GB or less)
static uint64_t img_max_bytes(void) { int s = VKA_ENV("DM_VK_RAM_SAVER", 0), mb = VKA_ENV("DM_VK_TBUF_IMAGES_MB", s >= 2 ? 64 : s > 0 ? 128 : 256); return (uint64_t)(mb < 1 ? 1 : mb) << 20; }
// Room under both limits for n more images and need more bytes: the longest unread go. Over the count, any not read in this frame: a frame whose buffer textures are
// all at new addresses gets as many images as the list holds (half, were the frame before kept too). Over the bytes alone, none read in this frame or the one before
// (as the texture cache, vka_texlimit.h): a frame over that limit does not make its images again every frame, and the total stays over it. The frame is the one
// presented (vka_frame), which can move on while the replay thread is in a draw: over the count, an image that draw took before can then go for its next one
static void img_fit(int n, uint64_t need, uint64_t fr) {   // (g_mu held)
    static uint64_t none[2];   // for each rule ([1]: over the count) the frame that found none to go: none can before the next (the list is not searched again at every image)
    int max = img_max(), cnt; uint64_t maxb = img_max_bytes();
    while ((cnt = g_ni + n > max) || g_ibytes + need > maxb) {
        int o = -1; if (none[cnt] != fr) for (int i = 0; i < g_ni; i++) if (g_i[i].last + !cnt < fr && (o < 0 || g_i[i].last < g_i[o].last)) o = i;
        if (o < 0 || !img_drop(o)) { none[cnt] = fr; return; }
    }
}
// As frame fr begins (vka_exec.c mtl_set_frame), every 60 frames: the images not read for IDLE frames go, and the longest unread over a limit
void vka_tbuf_frame(uint64_t fr) {
    static uint64_t swept;
    if (!atomic_load_explicit(&g_ni, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_mu);
    if (fr - swept >= 60) { swept = fr; for (int i = g_ni - 1; i >= 0; i--) if (g_i[i].last + IDLE < fr) img_drop(i); img_fit(0, 0, fr); }
    pthread_mutex_unlock(&g_mu);
}
// The image shapes a buffer texture can be read as: 2D (rows of ROW texels) or 1D, no array, multisample or depth compare
static int shape(uint8_t dim, int *is2d) {
    if (dim & (DMSH_VK_DIM_ARRAY | DMSH_VK_DIM_MS | DMSH_VK_DIM_DEPTH)) return 0;
    int d = dim & DMSH_VK_DIM_MASK;
    if (d == 0 || d == 1) { *is2d = d == 1; return 1; }
    return 0;
}
static timg *img_find(const tb_t *t, int is2d) {   // (g_mu held)
    for (int i = *bucket(t->addr, t->elems, t->format, is2d); i; i = g_i[i - 1].next) { timg *x = &g_i[i - 1]; if (x->addr == t->addr && x->elems == t->elems && x->format == t->format && x->is2d == is2d) return x; }
    return NULL;
}
static timg *img_make(const tb_t *t, int is2d) {   // (g_mu held)
    uint32_t w, h;
    if (is2d) {
        w = t->elems < ROW ? t->elems : ROW; h = (t->elems + ROW - 1) / ROW;
        if (w > V.props.limits.maxImageDimension2D || h > V.props.limits.maxImageDimension2D) { VRED_ONCE("buffer texture of %u elements read as 2D rows of %d: larger than the device's 2D images, not bound", t->elems, ROW); return NULL; }
    } else {
        w = t->elems; h = 1;
        if (w > V.props.limits.maxImageDimension1D) { w = V.props.limits.maxImageDimension1D; VRED_ONCE("buffer texture of %u elements read as a 1D image: only its first %u (the device's 1D images)", t->elems, w); }
    }
    uint64_t fr = vka_frame();
    img_fit(1, 0, fr);   // (before the new image's memory is taken)
    if (g_ni >= img_max()) { VRED_ONCE("buffer texture ID %d: the %d images kept (DM_VK_TBUF_IMAGES) are all read in this frame: no image for it, not bound", t->id, (int)g_ni); return NULL; }
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = t->f.vk != t->f.view ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, .imageType = is2d ? VK_IMAGE_TYPE_2D : VK_IMAGE_TYPE_1D,
                            .format = t->f.vk, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    timg x = {t->addr, t->bytes, 0, 0, t->elems, w, h, t->format, is2d, 0, 1, 0, VK_NULL_HANDLE, {0}, VK_NULL_HANDLE};
    VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &x.img);
    if (!r) {
        VkMemoryRequirements mr; vk.vkGetImageMemoryRequirements(V.dev, x.img, &mr);
        uint32_t ty = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (ty == UINT32_MAX) ty = vka_mem_type(mr.memoryTypeBits, 0, 0);
        r = ty == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vka_imem_bind_kind(x.img, ty, &mr, 0, &x.m);   // kind 0: its content is a copy of the game's memory, as a texture's
    }
    if (!r) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = x.img, .viewType = is2d ? VK_IMAGE_VIEW_TYPE_2D : VK_IMAGE_VIEW_TYPE_1D, .format = t->f.view,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        r = vk.vkCreateImageView(V.dev, &vi, NULL, &x.v);
    }
    if (r) {
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("buffer texture ID %d (%u elements, VkFormat %d): its %s image %ux%u could not be made (%d): not bound", t->id, t->elems, t->f.vk, is2d ? "2D" : "1D", w, h, r);
        img_free(&x);
        return NULL;
    }
    uint64_t mem = img_mem(&x.m);
    img_fit(0, mem, fr);
    if (g_ibytes + mem > img_max_bytes()) VRED_ONCE("buffer textures: the %d images read in this frame or the one before (%.1f MiB) and %.1f MiB more are over DM_VK_TBUF_IMAGES_MB: they stay",
                                                    (int)g_ni, g_ibytes / 1048576.0, mem / 1048576.0);
    int slot = g_ni++;
    g_i[slot] = x; img_link(slot); g_ibytes += mem;
    return &g_i[slot];
}
// DM_VK_TBUF_RECOPY=1 (diagnostic, live): each dispatch copies the memory again (vka_tbuf_recopy, from vka_draw.c), to tell a copy that missed a write from a wrong read
int vka_tbuf_recopy(void) { return VKA_ENV("DM_VK_TBUF_RECOPY", 0) != 0; }
static int g_force;   // (the replay thread: a refresh from a dispatch under DM_VK_TBUF_RECOPY)
void vka_tbuf_refresh_force(int id, uint8_t dim, VkCommandBuffer cb) { g_force = 1; vka_tbuf_refresh(id, dim, cb); g_force = 0; }
int vka_tbuf_pending(int id, uint8_t dim) {
    tb_t t; int is2d;
    if (!vka_tex_id_is_buffer(id) || !tbuf_mode() || !tb_of(id, &t)) return 0;
    if (vka_ub_overlaps(t.addr, t.bytes)) return 1;  // make_images checks again after the deferred copies reach the command buffer
    if (!shape(dim, &is2d)) return 0;
    pthread_mutex_lock(&g_mu);
    const timg *x = img_find(&t, is2d);
    int p = !x || x->copied_frame != vka_frame() || x->dirty;
    pthread_mutex_unlock(&g_mu);
    return p;
}
void vka_tbuf_refresh(int id, uint8_t dim, VkCommandBuffer cb) {
    tb_t t; int is2d;
    if (!cb || !tb_of(id, &t)) return;
    if (!shape(dim, &is2d)) { VRED_ONCE("buffer texture ID %d read as an image of shape %#x (not 1D or 2D): not bound", id, dim); return; }
    pthread_mutex_lock(&g_mu);
    img_fit(0, 0, vka_frame());   // (a limit lowered live)
    timg *x = img_find(&t, is2d); if (!x) x = img_make(&t, is2d);
    uint64_t fr = vka_frame();
    if (!x || (x->copied_frame == fr && !x->dirty && !g_force)) { pthread_mutex_unlock(&g_mu); return; }
    uint64_t n = is2d ? t.elems : x->w, bytes = n * t.f.bpb;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceSize off = 0;
    if (vka_addr_run(t.addr, bytes, &buf, &off) < bytes) { pthread_mutex_unlock(&g_mu); not_placed(&t, "sampled image"); return; }
    if (off % t.f.bpb) {
        pthread_mutex_unlock(&g_mu); static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8)
            VRED("buffer texture ID %d at %#llx: offset %#llx in its segment is not a multiple of its texel size (%u): not copied into its image", id, (unsigned long long)t.addr, (unsigned long long)off, t.f.bpb);
        return;
    }
    vka_barrier(cb);   // the work recorded before (stores into the memory) before the copy reads it
    if (!x->laid) {
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                  .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = x->img,
                                  .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        x->laid = 1;
    }
    VkBufferImageCopy rg[2]; uint32_t nr = 0;
    if (is2d) {
        uint32_t full = t.elems / ROW, rem = t.elems % ROW;
        if (full) rg[nr++] = (VkBufferImageCopy){off, ROW, full, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {ROW, full, 1}};
        if (rem) rg[nr++] = (VkBufferImageCopy){off + (VkDeviceSize)full * ROW * t.f.bpb, rem, 1, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, (int32_t)full, 0}, {rem, 1, 1}};
    } else rg[nr++] = (VkBufferImageCopy){off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {x->w, 1, 1}};
    vk.vkCmdCopyBufferToImage(cb, buf, x->img, VK_IMAGE_LAYOUT_GENERAL, nr, rg);
    vka_barrier(cb);   // the copy before the reads
    x->copied_frame = fr; x->dirty = 0; x->last = fr;
    static int noted; if (!noted++) VLOGQ(tex, "buffer textures: read as %s images, copied from guest memory on the GPU at their first use in a frame and after GPU writes (first: texture ID %d, %u elements, VkFormat %d)",
                                         is2d ? "2D (16384-texel rows)" : "1D", id, t.elems, t.f.vk);
    pthread_mutex_unlock(&g_mu);
}
VkImageView vka_tbuf_image_view_format(int id, uint8_t dim, VkFormat *fmt) {
    tb_t t; int is2d;
    if (fmt) *fmt = VK_FORMAT_UNDEFINED;
    if (!shape(dim, &is2d) || !tb_of(id, &t)) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mu);
    timg *x = img_find(&t, is2d); VkImageView v = VK_NULL_HANDLE;
    if (x && x->copied_frame) { x->last = vka_frame(); v = x->v; if (fmt) *fmt = t.f.view; }
    pthread_mutex_unlock(&g_mu);
    return v;
}
VkImageView vka_tbuf_image_view(int id, uint8_t dim) { return vka_tbuf_image_view_format(id, dim, NULL); }
