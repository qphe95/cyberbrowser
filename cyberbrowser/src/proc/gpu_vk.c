/* gpu_vk.c - the GPU process's Vulkan backend (gpu_backend.h).
 *
 * Vulkan is loaded at run time (vulkan-1.dll, from System32); without it
 * the GPU process draws nothing (there is no other rasterizer).  Every
 * record of a decoded display list is one instanced quad over the pixels it
 * covers; gpu.frag computes its coverage and the hardware blends it.  A mask's begin copies the region under it aside;
 * its end draws mask.frag over the region, mixing what was saved with what
 * was drawn since by the mask's alpha.  Each tab has its own target image;
 * presenting copies the viewport's part of it into the swap chain of each
 * window that shows it.  Simple and synchronous: one command buffer, waited
 * for after each submit. */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include "gpu_backend.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <psapi.h>
#include <vulkan/vulkan.h>

#include "gpu_decode.h"

static const uint32_t g_vert_spv[] =
#include "gpu.vert.inc"
;
static const uint32_t g_frag_spv[] =
#include "gpu.frag.inc"
;
static const uint32_t g_fxv_spv[] =
#include "fx.vert.inc"
;
static const uint32_t g_fxf_spv[] =
#include "fx.frag.inc"
;
static const uint32_t g_vecf_spv[] =
#include "vec.frag.inc"
;
static const uint32_t g_mask_spv[] =
#include "mask.frag.inc"
;
static const uint32_t g_yuv_spv[] =
#include "yuv.comp.inc"
;
static const uint32_t g_yuvb_spv[] =
#include "yuvb.comp.inc"
;

/* ---- the functions, loaded from vulkan-1.dll ------------------------------------- */

#define VK_FUNCS(X) \
    X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) \
    X(vkGetDeviceQueue) X(vkCreateWin32SurfaceKHR) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkCreateCommandPool) \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkQueueSubmit) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkDestroySemaphore) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkCreateSampler) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateDescriptorPool) \
    X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateRenderPass) \
    X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateShaderModule) X(vkCreateGraphicsPipelines) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdCopyImageToBuffer) X(vkCmdClearAttachments) \
    X(vkCmdClearColorImage) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDraw) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkDeviceWaitIdle) X(vkCmdBlitImage) X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkCreateComputePipelines) X(vkCmdDispatch)

#define DECLARE(f) static PFN_##f f;
VK_FUNCS(DECLARE)

static PFN_vkGetInstanceProcAddr g_gipa;

/* ---- the device ---------------------------------------------------------------------- */

static VkInstance g_inst;
static VkPhysicalDevice g_pd;
static VkPhysicalDeviceMemoryProperties g_mem;
static VkDevice g_dev;
static VkQueue g_queue;
static uint32_t g_qfam;
static VkCommandPool g_pool;
static VkCommandBuffer g_cb;
static VkFence g_fence;
static VkSemaphore g_acquired;
static VkSampler g_sampler;
static VkSampler g_sampler_mip;     /* (an image's mipmaps: trilinear) */
static VkDescriptorSetLayout g_l0, g_l1, g_l2, g_l3;   /* (g_l3: a layered mask's eight layers) */
static VkPipelineLayout g_draw_layout, g_mask_layout;
static VkRenderPass g_rp_clear, g_rp_load;
static VkPipeline g_draw_pipe, g_mask_pipe;
static VkImage g_dummy_img;
static VkImageView g_dummy_view;

static const VkFormat FMT = VK_FORMAT_B8G8R8A8_UNORM;

static bool ok(VkResult r, const char *what) {
    if (r == VK_SUCCESS) return true;
    fprintf(stderr, "[gpu] %s: %d\n", what, (int)r);
    return false;
}

static int32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & want) == want) return (int32_t)i;
    return -1;
}

typedef struct Buf {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    VkDeviceSize size;
    VkDeviceSize alloc;             /* (what its memory took: CYBER_GPU_MEM_LOG) */
} Buf;

/* What this process holds of the device's memory, by kind (CYBER_GPU_MEM_LOG=1). */
static uint64_t g_mem_host, g_mem_dev;
static uint32_t g_mem_host_n, g_mem_dev_n;

static void buf_free(Buf *b) {
    if (b->mem) { g_mem_host -= b->alloc < g_mem_host ? b->alloc : g_mem_host; g_mem_host_n--; }
    if (b->map) vkUnmapMemory(g_dev, b->mem);
    if (b->buf) vkDestroyBuffer(g_dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(g_dev, b->mem, NULL);
    memset(b, 0, sizeof(*b));
}

/* A host-visible buffer of at least size bytes (kept if big enough). */
static bool buf_need(Buf *b, VkDeviceSize size, VkBufferUsageFlags usage) {
    if (b->buf && b->size >= size) return true;
    buf_free(b);
    VkDeviceSize sz = size < 65536 ? 65536 : size + size / 2;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = sz;
    bi.usage = usage;
    if (!ok(vkCreateBuffer(g_dev, &bi, NULL, &b->buf), "vkCreateBuffer")) return false;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_dev, b->buf, &mr);
    int32_t t = -1;
    /* (one the CPU reads, a readback: cached memory where there is some;
     * reading write-combined memory took 15 ms a screenshot) */
    if (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)
        t = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                               VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t < 0)
        t = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = (uint32_t)t;
    if (t < 0 || !ok(vkAllocateMemory(g_dev, &ai, NULL, &b->mem), "vkAllocateMemory") ||
        !ok(vkBindBufferMemory(g_dev, b->buf, b->mem, 0), "vkBindBufferMemory") ||
        !ok(vkMapMemory(g_dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map), "vkMapMemory")) {
        buf_free(b);
        return false;
    }
    b->size = sz;
    b->alloc = mr.size;
    g_mem_host += mr.size;
    g_mem_host_n++;
    return true;
}

typedef struct Img {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageLayout layout;
    uint32_t w, h;
    VkFormat fmt;                   /* (canvas scratch images: theirs; else 0) */
    VkDeviceSize alloc;             /* (what its memory took: CYBER_GPU_MEM_LOG) */
    int32_t ox, oy;                 /* (a target's mask copy: where in the target its pixel 0, 0 is) */
    int32_t pool;                   /* (its memory a piece of a pool block's, img_pool: the block + 1; 0 its own) */
    VkDeviceSize off;
} Img;

/* Small images' memory, pieces of IMG_POOL_BLOCK blocks: a vkAllocateMemory and vkFreeMemory each cost Google Docs'
 * first frame ~1 ms an icon (~200 of them).  Only optimal-tiled images are put there, so they may sit side by side.
 * CYBER_GPU_IMG_POOL=0: each its own, as before. */
#define IMG_POOL_BLOCK ((VkDeviceSize)32 << 20)
#define IMG_POOL_MAX_PIECE ((VkDeviceSize)1 << 20)
#define IMG_POOL_BLOCKS 64
#define IMG_POOL_FREE 4096
typedef struct PoolBlock {
    VkDeviceMemory mem;
    uint32_t type;
    struct { VkDeviceSize off, size; } *fr;   /* (its free ranges, by offset) */
    int nfr, used;
} PoolBlock;
static PoolBlock g_ipool[IMG_POOL_BLOCKS];
static int pool_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_GPU_IMG_POOL"); on = !(e && e[0] == '0'); }
    return on;
}
/* (a piece of size, aligned, of a block of memory type t: the block + 1, its offset; 0 none) */
static int pool_take(uint32_t t, VkDeviceSize size, VkDeviceSize align, VkDeviceSize *off);
static void pool_give(int pool, VkDeviceSize off, VkDeviceSize size);

static void fence_settle(void);
static void img_free(Img *i) {
    if (i->img) fence_settle();   /* (an async submit may still read or write it) */
    if (i->mem) { g_mem_dev -= i->alloc < g_mem_dev ? i->alloc : g_mem_dev; g_mem_dev_n--; }
    if (i->view) vkDestroyImageView(g_dev, i->view, NULL);
    if (i->img) vkDestroyImage(g_dev, i->img, NULL);
    if (i->mem && i->pool) pool_give(i->pool, i->off, i->alloc);
    else if (i->mem) vkFreeMemory(g_dev, i->mem, NULL);
    memset(i, 0, sizeof(*i));
}

static int pool_take(uint32_t t, VkDeviceSize size, VkDeviceSize align, VkDeviceSize *off) {
    if (align == 0) align = 1;
    for (int pass = 0; pass < 2; pass++) {
        for (int b = 0; b < IMG_POOL_BLOCKS; b++) {
            PoolBlock *p = &g_ipool[b];
            if (!p->mem) {
                if (pass == 0) continue;
                VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                ai.allocationSize = IMG_POOL_BLOCK;
                ai.memoryTypeIndex = t;
                p->fr = calloc(IMG_POOL_FREE, sizeof(*p->fr));
                if (!p->fr || vkAllocateMemory(g_dev, &ai, NULL, &p->mem) != VK_SUCCESS) { free(p->fr); p->fr = NULL; p->mem = VK_NULL_HANDLE; return 0; }
                p->type = t;
                p->fr[0].off = 0;
                p->fr[0].size = IMG_POOL_BLOCK;
                p->nfr = 1;
                p->used = 0;
            }
            if (p->type != t) continue;
            for (int k = 0; k < p->nfr; k++) {
                VkDeviceSize o = (p->fr[k].off + align - 1) / align * align, end = p->fr[k].off + p->fr[k].size;
                if (o + size > end) continue;
                VkDeviceSize lead = o - p->fr[k].off, tail = end - (o + size);
                if (lead && tail) {   /* (split in two: one more range) */
                    if (p->nfr >= IMG_POOL_FREE) continue;
                    memmove(&p->fr[k + 2], &p->fr[k + 1], (size_t)(p->nfr - k - 1) * sizeof(*p->fr));
                    p->nfr++;
                    p->fr[k].size = lead;
                    p->fr[k + 1].off = o + size;
                    p->fr[k + 1].size = tail;
                } else if (lead) {
                    p->fr[k].size = lead;
                } else if (tail) {
                    p->fr[k].off = o + size;
                    p->fr[k].size = tail;
                } else {
                    memmove(&p->fr[k], &p->fr[k + 1], (size_t)(p->nfr - k - 1) * sizeof(*p->fr));
                    p->nfr--;
                }
                p->used++;
                *off = o;
                return b + 1;
            }
        }
    }
    return 0;
}

static void pool_give(int pool, VkDeviceSize off, VkDeviceSize size) {
    PoolBlock *p = &g_ipool[pool - 1];
    int k = 0;
    while (k < p->nfr && p->fr[k].off < off) k++;
    bool prev = k > 0 && p->fr[k - 1].off + p->fr[k - 1].size == off;
    bool next = k < p->nfr && off + size == p->fr[k].off;
    if (prev && next) {
        p->fr[k - 1].size += size + p->fr[k].size;
        memmove(&p->fr[k], &p->fr[k + 1], (size_t)(p->nfr - k - 1) * sizeof(*p->fr));
        p->nfr--;
    } else if (prev) {
        p->fr[k - 1].size += size;
    } else if (next) {
        p->fr[k].off = off;
        p->fr[k].size += size;
    } else if (p->nfr < IMG_POOL_FREE) {
        memmove(&p->fr[k + 1], &p->fr[k], (size_t)(p->nfr - k) * sizeof(*p->fr));
        p->fr[k].off = off;
        p->fr[k].size = size;
        p->nfr++;
    }   /* (else lost until the block is: its free list full) */
    p->used--;
}

static bool img_new_levels(Img *i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t levels);
static bool img_new(Img *i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    return img_new_levels(i, fmt, w, h, usage, 1);
}
static bool img_new_levels(Img *i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t levels) {
    memset(i, 0, sizeof(*i));
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = levels;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!ok(vkCreateImage(g_dev, &ci, NULL, &i->img), "vkCreateImage")) return false;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_dev, i->img, &mr);
    int32_t t = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t >= 0 && mr.size <= IMG_POOL_MAX_PIECE && pool_on()) {
        VkDeviceSize off = 0;
        int pb = pool_take((uint32_t)t, mr.size, mr.alignment, &off);
        if (pb) {
            if (vkBindImageMemory(g_dev, i->img, g_ipool[pb - 1].mem, off) != VK_SUCCESS) {
                pool_give(pb, off, mr.size);
            } else {
                i->mem = g_ipool[pb - 1].mem;
                i->pool = pb;
                i->off = off;
                goto bound;
            }
        }
    }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = (uint32_t)t;
    if (t < 0 || !ok(vkAllocateMemory(g_dev, &ai, NULL, &i->mem), "vkAllocateMemory (image)") ||
        !ok(vkBindImageMemory(g_dev, i->img, i->mem, 0), "vkBindImageMemory")) {
        if (i->mem) { i->alloc = mr.size; g_mem_dev += mr.size; g_mem_dev_n++; }
        img_free(i);
        return false;
    }
bound:
    i->alloc = mr.size;
    g_mem_dev += mr.size;
    g_mem_dev_n++;
    {
        static int mem_log = -1;
        if (mem_log < 0) mem_log = getenv("CYBER_GPU_MEM_LOG") ? 1 : 0;
        if (mem_log && mr.size >= (2u << 20)) {
            PROCESS_MEMORY_COUNTERS_EX pm;
            memset(&pm, 0, sizeof pm);
            K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof(pm));
            fprintf(stderr, "[gpu-mem] image %ux%u fmt %d levels %u usage 0x%x: %.1f MB (private now %.1f MB)\n", w, h, (int)fmt, levels,
                    (unsigned)usage, mr.size / 1048576.0, pm.PrivateUsage / 1048576.0);
        }
    }
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = i->img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = 1;
    if (!ok(vkCreateImageView(g_dev, &vi, NULL, &i->view), "vkCreateImageView")) {
        img_free(i);
        return false;
    }
    i->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    i->w = w;
    i->h = h;
    return true;
}

/* Move image i to layout `to` (all earlier work done before anything after). */
static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout *layout, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.oldLayout = *layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                         NULL, 1, &b);
    *layout = to;
}

/* (a submit of g_cb not waited for: a vector image made, which the queue's later work sees in order) */
static bool g_fence_pending;
/* Image work batched (CYBER_GPU_BATCH=0: each submitted and waited for at its next begin): what TG_IMAGE_FX,
 * _VEC, uploads and canvases record stays in the main command buffer, open, until something else is submitted
 * or waited for -- one submit for a tab's images instead of one each (Google Docs' first frame waited behind
 * 209 submits and waits, ~105 ms).  Buffers they write are bump-allocated (batch_alloc), pools filled before
 * reset, so nothing recorded is overwritten. */
static VkCommandBuffer g_main_cb;
static bool g_open;
static int batch_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("CYBER_GPU_BATCH"); on = !(e && e[0] == '0'); } return on; }
static void batch_flush(void);
/* (time waited for g_fence and submits, and how many: CYBER_TRACE_STEPS says, per tab's messages taken) */
double g_vk_wait_ms; unsigned g_vk_waits;
static double vk_qpc_ms(void) { static LARGE_INTEGER f_; LARGE_INTEGER c_; if (!f_.QuadPart) QueryPerformanceFrequency(&f_); QueryPerformanceCounter(&c_); return c_.QuadPart * 1000.0 / f_.QuadPart; }
/* Scratch images given up while the batch may still use them (a filter's or a vector image's of another size):
 * freed once it has run, not after a wait for the device each (Google Docs' filters, of many sizes, waited ~70 ms
 * that way before its first frame). */
typedef struct { Img img; VkFramebuffer fb; } Retired;
static Retired g_retired[512];
static int g_nretired;
static bool g_freeing;
static void retired_free(void);
static void fence_settle(void) {
    if (g_freeing) return;
    batch_flush();
    if (!g_fence_pending) { if (g_nretired) retired_free(); return; }
    g_fence_pending = false;
    double w0_ = vk_qpc_ms();
    vkWaitForFences(g_dev, 1, &g_fence, VK_TRUE, 10000000000ull);
    g_vk_wait_ms += vk_qpc_ms() - w0_; g_vk_waits++;
    vkResetFences(g_dev, 1, &g_fence);
    if (g_nretired) retired_free();
}

static bool begin(void) {
    if (g_open && g_cb == g_main_cb) return true;   /* (the batch open: recorded on) */
    fence_settle();
    vkResetCommandBuffer(g_cb, 0);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return ok(vkBeginCommandBuffer(g_cb, &bi), "vkBeginCommandBuffer");
}

/* End and submit g_cb, not waiting: the next begin() (or fence_settle()) does. */
static bool submit_async(void) {
    if (batch_on() && g_cb == g_main_cb && g_main_cb) { g_open = true; return true; }   /* (submitted with what follows) */
    if (!ok(vkEndCommandBuffer(g_cb), "vkEndCommandBuffer")) return false;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    if (!ok(vkQueueSubmit(g_queue, 1, &si, g_fence), "vkQueueSubmit")) return false;
    g_fence_pending = true;
    return true;
}

/* End, submit (after `wait`, if any) and wait for it. */
static bool submit(VkSemaphore wait) {
    if (g_cb == g_main_cb) g_open = false;   /* (the batch, if open, in this one) */
    if (!ok(vkEndCommandBuffer(g_cb), "vkEndCommandBuffer")) return false;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    if (wait) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &wait;
        si.pWaitDstStageMask = &stage;
    }
    if (!ok(vkQueueSubmit(g_queue, 1, &si, g_fence), "vkQueueSubmit")) return false;
    double w0_ = vk_qpc_ms();
    bool done = ok(vkWaitForFences(g_dev, 1, &g_fence, VK_TRUE, 10000000000ull), "vkWaitForFences");
    g_vk_wait_ms += vk_qpc_ms() - w0_; g_vk_waits++;
    vkResetFences(g_dev, 1, &g_fence);
    return done;
}
static void img_free(Img *i);
/* (the main command buffer's work all run, as fence_settle leaves it; the render slots don't read these) */
static void retired_free(void) {
    g_freeing = true;
    for (int k = 0; k < g_nretired; k++) {
        if (g_retired[k].fb) vkDestroyFramebuffer(g_dev, g_retired[k].fb, NULL);
        img_free(&g_retired[k].img);
    }
    g_nretired = 0;
    g_freeing = false;
}
static void retire(Img *img, VkFramebuffer fb) {
    if (g_nretired == (int)(sizeof g_retired / sizeof g_retired[0])) fence_settle();
    g_retired[g_nretired].img = *img;
    g_retired[g_nretired].fb = fb;
    g_nretired++;
}
/* The open batch submitted, not waited for (fence_settle waits). */
static void batch_flush(void) {
    if (!g_open) return;
    g_open = false;
    if (!ok(vkEndCommandBuffer(g_main_cb), "vkEndCommandBuffer (batch)")) return;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_main_cb;
    if (ok(vkQueueSubmit(g_queue, 1, &si, g_fence), "vkQueueSubmit (batch)")) g_fence_pending = true;
}
/* A part of b for n bytes, past what the open batch's work uses (*cur): the buffer's start, after all of it has run,
 * when it doesn't fit.  Several for one op: batch_room first, so the second doesn't move the first's. */
static VkDeviceSize g_ssbo_align;
static bool batch_room(const Buf *b, VkDeviceSize cur, VkDeviceSize n) {
    VkDeviceSize a = g_ssbo_align ? g_ssbo_align : 256, o = (cur + a - 1) / a * a;
    return b->buf && o + n <= b->size;
}
static bool batch_alloc(Buf *b, VkDeviceSize *cur, VkDeviceSize n, VkBufferUsageFlags usage, VkDeviceSize *off) {
    VkDeviceSize a = g_ssbo_align ? g_ssbo_align : 256, o = (*cur + a - 1) / a * a;
    if (!b->buf || o + n > b->size) {
        fence_settle();
        o = 0;
        if (!buf_need(b, n < (16u << 20) ? (16u << 20) : n, usage)) return false;   /* (16 MB: Docs' 2 MB icon sprite fit past the batch's others) */
    }
    *cur = o + n;
    *off = o;
    return true;
}

/* ---- textures --------------------------------------------------------------------------- */

/* An image's texture is its pixels as they came (straight alpha), which
 * drawing it at its own size, or pixelated, reads texel for pixel; and the
 * same premultiplied with its mipmaps (mips), which drawing it shrunk
 * samples trilinearly, as Skia draws a scaled-down image: an average over
 * the texels a pixel covers for the price of eight. */
struct GpuTexture {
    Img img;
    bool rgba;
    Img mips;
    uint32_t levels;                /* (mips': 0 none) */
    bool premul;                    /* (drawn by the GPU, texture_draw: its colors premultiplied, as its mips') */
    GpuTarget *target;              /* (texture_draw's: what it is drawn in first) */
    bool canvas, opaque;            /* (a 2D canvas's bitmap (TG_CANVAS): drawn into, its framebuffer fb) */
    VkFramebuffer fb;
    bool yuv;                       /* (a video's frame, vk_texture_yuv's: img a storage image, its planes yp) */
    Img yp[3];
    /* (a video's: img has the mipmaps itself, ylevels of them, made in place (no mips copy of it, 4 bytes a pixel
     * read and written each frame, and no second image); yview its first level, which the pass writes) */
    uint32_t ylevels;
    VkImageView yview;
};

/* (one level's barrier: a mip chain is made a level at a time) */
static void level_barrier(VkImage img, uint32_t level, uint32_t count, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = level;
    b.subresourceRange.levelCount = count;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                         NULL, 1, &b);
}

static Buf g_staging;

static GpuTexture *vk_texture_new(bool rgba, uint32_t w, uint32_t h) {
    GpuTexture *t = (GpuTexture *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->rgba = rgba;
    if (!img_new(&t->img, rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8_UNORM, w, h,
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        free(t);
        return NULL;
    }
    uint32_t levels = 1;
    for (uint32_t m = w > h ? w : h; m > 1; m >>= 1) levels++;
    if (rgba && levels > 1 &&
        img_new_levels(&t->mips, VK_FORMAT_R8G8B8A8_UNORM, w, h,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, levels))
        t->levels = levels;
    return t;
}

static void vk_texture_update(GpuTexture *t, uint32_t y0, uint32_t rows, const uint8_t *pixels) {
    if (!t || rows == 0 || y0 >= t->img.h) return;
    if (rows > t->img.h - y0) rows = t->img.h - y0;
    VkDeviceSize bytes = (VkDeviceSize)t->img.w * rows * (t->rgba ? 4 : 1);
    /* One submit, not waited for (CYBER_UPLOAD_SYNC=1: two, each waited): the pixels, then the premultiplied
     * ones the mipmaps start from, side by side in the staging buffer (Google Docs' 840 KB image took 28 ms
     * of the GPU process ahead of its first frame) */
    static int sync_env = -1;
    if (sync_env < 0) { const char *e_ = getenv("CYBER_UPLOAD_SYNC"); sync_env = e_ && e_[0] == '1'; }
    VkDeviceSize moff = sync_env || !t->levels ? 0 : (bytes + 255) & ~(VkDeviceSize)255;
    static int ut_ = -1; if (ut_ < 0) ut_ = getenv("CYBER_UPLOAD_TIME") != NULL;
    LARGE_INTEGER uq_[6], uf_; if (ut_) { QueryPerformanceFrequency(&uf_); QueryPerformanceCounter(&uq_[0]); }
    /* (a part of the staging buffer the open batch doesn't read) */
    static VkDeviceSize st_cur;
    VkDeviceSize so = 0;
    if (!batch_on() || sync_env) { fence_settle(); st_cur = 0; }
    if (!batch_room(&g_staging, st_cur, moff + bytes)) { fence_settle(); st_cur = 0; }
    if (ut_) QueryPerformanceCounter(&uq_[1]);
    if (!batch_alloc(&g_staging, &st_cur, moff + bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &so) || !begin()) return;
    if (ut_) QueryPerformanceCounter(&uq_[2]);
    memcpy((uint8_t *)g_staging.map + so, pixels, (size_t)bytes);
    if (ut_) QueryPerformanceCounter(&uq_[3]);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageOffset.y = (int32_t)y0;
    c.imageExtent.width = t->img.w;
    c.imageExtent.height = rows;
    c.imageExtent.depth = 1;
    c.bufferOffset = so;
    vkCmdCopyBufferToImage(g_cb, g_staging.buf, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!t->levels) { if (sync_env) submit(VK_NULL_HANDLE); else submit_async(); return; }
    if (sync_env) {
        if (!submit(VK_NULL_HANDLE)) return;
    /* The mipmaps: the rows premultiplied into level 0, each level after
     * halved from the one before (a whole image comes at once; a part, the
     * levels from all of level 0 as it is). */
        if (!begin()) return;
    }
    c.bufferOffset = so + moff;
    /* (read from the caller's pixels, written to the staging buffer only: it
     * is mapped write-combined, where reading back each byte to premultiply it
     * in place took ~300 ms for a 1600x1000 image) */
    uint8_t *px = (uint8_t *)g_staging.map + so + moff;
    for (VkDeviceSize i = 0; i < bytes; i += 4) {
        uint32_t v;
        memcpy(&v, pixels + i, 4);
        unsigned a = v >> 24;
        if (a != 255) {
            unsigned r = v & 255, g = (v >> 8) & 255, b = (v >> 16) & 255;
            v = ((r * a + 127) / 255) | (((g * a + 127) / 255) << 8) | (((b * a + 127) / 255) << 16) | (a << 24);
        }
        memcpy(px + i, &v, 4);
    }
    barrier(g_cb, t->mips.img, &t->mips.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(g_cb, g_staging.buf, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    int32_t mw = (int32_t)t->img.w, mh = (int32_t)t->img.h;
    for (uint32_t l = 1; l < t->levels; l++) {
        level_barrier(t->mips.img, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageBlit b;
        memset(&b, 0, sizeof(b));
        b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.srcSubresource.mipLevel = l - 1;
        b.dstSubresource.mipLevel = l;
        b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
        b.srcOffsets[1].x = mw; b.srcOffsets[1].y = mh; b.srcOffsets[1].z = 1;
        mw = mw > 1 ? mw / 2 : 1;
        mh = mh > 1 ? mh / 2 : 1;
        b.dstOffsets[1].x = mw; b.dstOffsets[1].y = mh; b.dstOffsets[1].z = 1;
        vkCmdBlitImage(g_cb, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &b, VK_FILTER_LINEAR);
    }
    level_barrier(t->mips.img, 0, t->levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    level_barrier(t->mips.img, t->levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    t->mips.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (ut_) QueryPerformanceCounter(&uq_[4]);
    if (sync_env) submit(VK_NULL_HANDLE); else submit_async();
    if (ut_ && bytes > 100000) { QueryPerformanceCounter(&uq_[5]); double k_ = 1000.0 / uf_.QuadPart; fprintf(stderr, "[gpu] upload %ux%u: settle %.1f, staging %.1f, copy %.1f, premul+record %.1f, submit %.1f ms\n", t->img.w, rows, (uq_[1].QuadPart - uq_[0].QuadPart) * k_, (uq_[2].QuadPart - uq_[1].QuadPart) * k_, (uq_[3].QuadPart - uq_[2].QuadPart) * k_, (uq_[4].QuadPart - uq_[3].QuadPart) * k_, (uq_[5].QuadPart - uq_[4].QuadPart) * k_); }
}

/* ---- a tab's arena, imported (VK_EXT_external_memory_host) ---- */
static bool g_host_ext;          /* (below: VK_EXT_external_memory_host on the device) */
typedef struct HostBuf {
    VkBuffer buf;
    VkDeviceMemory mem;
    size_t skew;                    /* (the arena's start past the 64 KB boundary the import starts at) */
    size_t usable;                  /* (bytes of the arena from its start it covers) */
    bool storage;                   /* (a storage buffer too: a video's planes read from it by the YUV pass) */
} HostBuf;
/* (a storage buffer's binding: where its range may start, and how long it may be) */
static VkDeviceSize g_ssbo_align = 256;
static uint32_t g_ssbo_max;

static void *vk_host_import(const void *ptr, size_t bytes) {
    if (!g_host_ext || !ptr || !bytes) return NULL;
    PFN_vkGetMemoryHostPointerPropertiesEXT hpp = (PFN_vkGetMemoryHostPointerPropertiesEXT)g_gipa(g_inst, "vkGetMemoryHostPointerPropertiesEXT");
    if (!hpp) return NULL;
    /* (from the 64 KB boundary at or before it, a mapping's granularity, so in the mapping; to the last whole
     * 64 KB in it, past which an image goes the old way) */
    uintptr_t p0 = (uintptr_t)ptr & ~(uintptr_t)0xFFFF;
    size_t skew = (uintptr_t)ptr - p0, sz = (skew + bytes) & ~(size_t)0xFFFF;
    if (sz <= skew) return NULL;
    VkMemoryHostPointerPropertiesEXT hp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    if (hpp(g_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (const void *)p0, &hp) != VK_SUCCESS) return NULL;
    HostBuf *h = (HostBuf *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    VkExternalMemoryBufferCreateInfo eb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.pNext = &eb;
    bi.size = sz;
    VkMemoryRequirements mr;
    int32_t t = -1;
    /* (a storage buffer as well where the device takes one so, for the YUV pass to read; else copied from) */
    for (int k = 0; k < 2 && t < 0; k++) {
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | (k == 0 ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0);
        if (h->buf) { vkDestroyBuffer(g_dev, h->buf, NULL); h->buf = VK_NULL_HANDLE; }
        if (vkCreateBuffer(g_dev, &bi, NULL, &h->buf) != VK_SUCCESS) { h->buf = VK_NULL_HANDLE; continue; }
        vkGetBufferMemoryRequirements(g_dev, h->buf, &mr);
        t = memory_type(hp.memoryTypeBits & mr.memoryTypeBits, 0);
        h->storage = k == 0;
    }
    if (!h->buf) { free(h); return NULL; }
    VkImportMemoryHostPointerInfoEXT imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT };
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = (void *)p0;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.pNext = &imp;
    ai.allocationSize = sz;
    ai.memoryTypeIndex = (uint32_t)t;
    if (t < 0 || vkAllocateMemory(g_dev, &ai, NULL, &h->mem) != VK_SUCCESS || vkBindBufferMemory(g_dev, h->buf, h->mem, 0) != VK_SUCCESS) {
        fprintf(stderr, "[gpu] a tab's arena couldn't be imported (memory type %d)\n", t);
        if (h->mem) vkFreeMemory(g_dev, h->mem, NULL);
        vkDestroyBuffer(g_dev, h->buf, NULL);
        free(h);
        return NULL;
    }
    h->skew = skew;
    h->usable = sz - skew;
    return h;
}

static void vk_host_free(void *hv) {
    HostBuf *h = (HostBuf *)hv;
    if (!h) return;
    fence_settle();
    vkDeviceWaitIdle(g_dev);
    vkDestroyBuffer(g_dev, h->buf, NULL);
    vkFreeMemory(g_dev, h->mem, NULL);
    free(h);
}

/* (uploads from an imported arena: a command buffer and fence of their own, not waited for: the queue
 * runs what draws the texture after them; the one before waited for only when the next comes) */
static VkCommandBuffer g_ucb;
static VkFence g_ufence;
static bool g_upending;
static bool upload_cb_ready(void) {
    if (!g_ucb) {
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (vkAllocateCommandBuffers(g_dev, &ai, &g_ucb) != VK_SUCCESS) { g_ucb = VK_NULL_HANDLE; return false; }
        if (vkCreateFence(g_dev, &fi, NULL, &g_ufence) != VK_SUCCESS) return false;
    }
    if (g_upending) {
        vkWaitForFences(g_dev, 1, &g_ufence, VK_TRUE, 10000000000ull);
        vkResetFences(g_dev, 1, &g_ufence);
        g_upending = false;
    }
    return true;
}

static bool vk_host_poll(bool wait) {
    if (!g_upending) return true;
    if (vkWaitForFences(g_dev, 1, &g_ufence, VK_TRUE, wait ? 10000000000ull : 0) != VK_SUCCESS) return false;
    vkResetFences(g_dev, 1, &g_ufence);
    g_upending = false;
    return true;
}

static void mips_from_img(GpuTexture *t, uint32_t rows);
static bool vk_texture_update_host(GpuTexture *t, void *hv, size_t off, uint32_t rows) {
    HostBuf *h = (HostBuf *)hv;
    if (!t || !h || !t->rgba || rows == 0 || rows > t->img.h) return false;
    VkDeviceSize bytes = (VkDeviceSize)t->img.w * rows * 4;
    if (off % 4 || off + bytes > h->usable || !upload_cb_ready()) return false;
    VkCommandBuffer keep = g_cb;
    g_cb = g_ucb;   /* (the helpers record into g_cb) */
    if (!begin()) { g_cb = keep; return false; }
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.bufferOffset = h->skew + off;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = t->img.w;
    c.imageExtent.height = rows;
    c.imageExtent.depth = 1;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(g_cb, h->buf, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    mips_from_img(t, rows);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    bool done = vkEndCommandBuffer(g_cb) == VK_SUCCESS;
    g_cb = keep;
    if (!done) return false;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_ucb;
    if (vkQueueSubmit(g_queue, 1, &si, g_ufence) != VK_SUCCESS) return false;
    g_upending = true;
    return true;
}

/* (an opaque image's mipmaps from its texture's rows [0, rows), recorded into g_cb) */
static void mips_from_img(GpuTexture *t, uint32_t rows) {
    if (t->ylevels > 1) {
        /* (a video's: its own levels, each halved from the one before; whatever wrote the first) */
        (void)rows;
        barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        int32_t mw = (int32_t)t->img.w, mh = (int32_t)t->img.h;
        for (uint32_t l = 1; l < t->ylevels; l++) {
            level_barrier(t->img.img, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit b;
            memset(&b, 0, sizeof(b));
            b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            b.srcSubresource.mipLevel = l - 1;
            b.dstSubresource.mipLevel = l;
            b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
            b.srcOffsets[1].x = mw; b.srcOffsets[1].y = mh; b.srcOffsets[1].z = 1;
            mw = mw > 1 ? mw / 2 : 1;
            mh = mh > 1 ? mh / 2 : 1;
            b.dstOffsets[1].x = mw; b.dstOffsets[1].y = mh; b.dstOffsets[1].z = 1;
            vkCmdBlitImage(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &b, VK_FILTER_LINEAR);
        }
        level_barrier(t->img.img, 0, t->ylevels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        level_barrier(t->img.img, t->ylevels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        return;
    }
    if (t->levels) {
        /* (opaque: premultiplied is as it came; the first level copied from the texture on the GPU, not read
         * over the bus again; the rest halved from it) */
        barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(g_cb, t->mips.img, &t->mips.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy ic;
        memset(&ic, 0, sizeof(ic));
        ic.srcSubresource.aspectMask = ic.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = ic.dstSubresource.layerCount = 1;
        ic.extent.width = t->img.w;
        ic.extent.height = rows;
        ic.extent.depth = 1;
        vkCmdCopyImage(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        int32_t mw = (int32_t)t->img.w, mh = (int32_t)t->img.h;
        for (uint32_t l = 1; l < t->levels; l++) {
            level_barrier(t->mips.img, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit b;
            memset(&b, 0, sizeof(b));
            b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            b.srcSubresource.mipLevel = l - 1;
            b.dstSubresource.mipLevel = l;
            b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
            b.srcOffsets[1].x = mw; b.srcOffsets[1].y = mh; b.srcOffsets[1].z = 1;
            mw = mw > 1 ? mw / 2 : 1;
            mh = mh > 1 ? mh / 2 : 1;
            b.dstOffsets[1].x = mw; b.dstOffsets[1].y = mh; b.dstOffsets[1].z = 1;
            vkCmdBlitImage(g_cb, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &b, VK_FILTER_LINEAR);
        }
        level_barrier(t->mips.img, 0, t->levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        level_barrier(t->mips.img, t->levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->mips.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}

/* ---- a video's frame from its YUV planes (TG_IMAGE_YUV): a compute pass into a storage image ---- */
static void vk_texture_free(GpuTexture *t);
static VkShaderModule shader(const uint32_t *code, size_t bytes);
static VkDescriptorSetLayout g_yuv_dl;
static VkPipelineLayout g_yuv_layout;
static VkPipeline g_yuv_pipe;
static VkDescriptorPool g_yuv_pool;
static VkDescriptorSet g_yuv_set;
static int g_yuv_state;             /* (0 not tried, 1 made, -1 can't) */
typedef struct YuvPush { float r[4], g[4], b[4]; int32_t size[2]; } YuvPush;

static bool yuv_init(void) {
    if (g_yuv_state) return g_yuv_state > 0;
    g_yuv_state = -1;
    VkFormatProperties fp;
    PFN_vkGetPhysicalDeviceFormatProperties gfp = (PFN_vkGetPhysicalDeviceFormatProperties)g_gipa(g_inst, "vkGetPhysicalDeviceFormatProperties");
    if (!gfp) return false;
    gfp(g_pd, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return false;
    VkDescriptorSetLayoutBinding b[4];
    memset(b, 0, sizeof(b));
    for (uint32_t i = 0; i < 4; i++) {
        b[i].binding = i;
        b[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 4;
    lci.pBindings = b;
    if (!ok(vkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_yuv_dl), "vkCreateDescriptorSetLayout (yuv)")) return false;
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(YuvPush) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 1;
    li.pSetLayouts = &g_yuv_dl;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    if (!ok(vkCreatePipelineLayout(g_dev, &li, NULL, &g_yuv_layout), "vkCreatePipelineLayout (yuv)")) return false;
    VkShaderModule cs = shader(g_yuv_spv, sizeof(g_yuv_spv));
    if (!cs) return false;
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = cs;
    ci.stage.pName = "main";
    ci.layout = g_yuv_layout;
    if (!ok(vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_yuv_pipe), "vkCreateComputePipelines (yuv)")) return false;
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = 1;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    if (!ok(vkCreateDescriptorPool(g_dev, &dp, NULL, &g_yuv_pool), "descriptor pool (yuv)")) return false;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_yuv_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_yuv_dl;
    if (!ok(vkAllocateDescriptorSets(g_dev, &ai, &g_yuv_set), "descriptor set (yuv)")) return false;
    g_yuv_state = 1;
    return true;
}

/* (the pass that reads the planes from an imported buffer, yuvb.comp: CYBER_VIDEO_PLANE_COPY=1 copies them to
 * images first as before) */
static VkDescriptorSetLayout g_yuvb_dl;
static VkPipelineLayout g_yuvb_layout;
static VkPipeline g_yuvb_pipe;
static VkDescriptorPool g_yuvb_pool;
static VkDescriptorSet g_yuvb_set;
static int g_yuvb_state;
typedef struct YuvbPush { float r[4], g[4], b[4]; int32_t size[2], pad[2]; uint32_t off[4], stride[4]; } YuvbPush;

static bool yuvb_init(void) {
    if (g_yuvb_state) return g_yuvb_state > 0;
    g_yuvb_state = -1;
    const char *e = getenv("CYBER_VIDEO_PLANE_COPY");
    if ((e && e[0] == '1') || !yuv_init() || !g_ssbo_max) return false;
    VkDescriptorSetLayoutBinding b[2];
    memset(b, 0, sizeof(b));
    for (uint32_t i = 0; i < 2; i++) {
        b[i].binding = i;
        b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 2;
    lci.pBindings = b;
    if (!ok(vkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_yuvb_dl), "vkCreateDescriptorSetLayout (yuvb)")) return false;
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(YuvbPush) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 1;
    li.pSetLayouts = &g_yuvb_dl;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    if (!ok(vkCreatePipelineLayout(g_dev, &li, NULL, &g_yuvb_layout), "vkCreatePipelineLayout (yuvb)")) return false;
    VkShaderModule cs = shader(g_yuvb_spv, sizeof(g_yuvb_spv));
    if (!cs) return false;
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = cs;
    ci.stage.pName = "main";
    ci.layout = g_yuvb_layout;
    if (!ok(vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_yuvb_pipe), "vkCreateComputePipelines (yuvb)")) return false;
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = 1;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    if (!ok(vkCreateDescriptorPool(g_dev, &dp, NULL, &g_yuvb_pool), "descriptor pool (yuvb)")) return false;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_yuvb_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_yuvb_dl;
    if (!ok(vkAllocateDescriptorSets(g_dev, &ai, &g_yuvb_set), "descriptor set (yuvb)")) return false;
    g_yuvb_state = 1;
    return true;
}

/* (a video texture's plane images, for a frame whose planes are copied to them: made the first time) */
static bool yuv_planes(GpuTexture *t) {
    if (t->yp[0].img) return true;
    uint32_t w = t->img.w, h = t->img.h, cw = (w + 1) / 2, ch = (h + 1) / 2;
    const VkImageUsageFlags pu = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (img_new(&t->yp[0], VK_FORMAT_R8_UNORM, w, h, pu) && img_new(&t->yp[1], VK_FORMAT_R8_UNORM, cw, ch, pu) &&
        img_new(&t->yp[2], VK_FORMAT_R8_UNORM, cw, ch, pu))
        return true;
    for (int p = 0; p < 3; p++) if (t->yp[p].img) img_free(&t->yp[p]);
    return false;
}

/* (a video's texture: one image the pass writes the first level of, its mipmaps its own levels (a draw's
 * nearest sampler reads the first alone, its mipmap sampler all: tex_set), its planes) */
static GpuTexture *yuv_texture_new(uint32_t w, uint32_t h) {
    GpuTexture *t = (GpuTexture *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->rgba = true;
    t->yuv = true;
    uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    uint32_t levels = 1;
    for (uint32_t m = w > h ? w : h; m > 1; m >>= 1) levels++;
    (void)cw; (void)ch;
    if (!img_new_levels(&t->img, VK_FORMAT_R8G8B8A8_UNORM, w, h,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_STORAGE_BIT, levels)) {
        vk_texture_free(t);
        return NULL;
    }
    t->ylevels = levels;
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t->img.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (!ok(vkCreateImageView(g_dev, &vi, NULL, &t->yview), "vkCreateImageView (video)")) {
        vk_texture_free(t);
        return NULL;
    }
    return t;
}

static bool vk_texture_yuv(GpuTexture **tp, uint32_t w, uint32_t h, void *hv, size_t at, const uint32_t *off, const uint32_t *stride,
                           const uint8_t *cpu, const float *m) {
    HostBuf *hb = (HostBuf *)hv;
    if (!tp || w == 0 || h == 0 || (!hb && !cpu) || !yuv_init() || !upload_cb_ready()) return false;
    uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    uint32_t pw[3] = { w, cw, cw }, ph[3] = { h, ch, ch };
    VkDeviceSize span[3], poff[3];
    for (int p = 0; p < 3; p++) {
        if (stride[p] < pw[p]) return false;
        span[p] = (VkDeviceSize)stride[p] * (ph[p] - 1) + pw[p];
    }
    VkBuffer src;
    if (hb) {
        for (int p = 0; p < 3; p++) {
            if (at + off[p] + span[p] > hb->usable) return false;
            poff[p] = hb->skew + at + off[p];
        }
        src = hb->buf;
    } else {
        /* (the staging buffer, which only g_cb's work uses besides: this waited for before it returns) */
        VkDeviceSize total = 0;
        for (int p = 0; p < 3; p++) { poff[p] = total; total += (span[p] + 15) & ~(VkDeviceSize)15; }
        fence_settle();
        if (!buf_need(&g_staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return false;
        for (int p = 0; p < 3; p++) memcpy((uint8_t *)g_staging.map + poff[p], cpu + off[p], (size_t)span[p]);
        src = g_staging.buf;
    }
    GpuTexture *t = *tp;
    if (t && (!t->yuv || t->img.w != w || t->img.h != h)) { vk_texture_free(t); *tp = t = NULL; }
    if (!t && !(t = *tp = yuv_texture_new(w, h))) return false;
    /* (the planes read where they are, in the imported buffer: a range of it bound from an offset the device
     * takes, a whole number of words; the copies to plane images, and those images, not needed) */
    VkDeviceSize lo = ~(VkDeviceSize)0, hi = 0;
    for (int p = 0; p < 3; p++) {
        if (poff[p] < lo) lo = poff[p];
        if (poff[p] + span[p] > hi) hi = poff[p] + span[p];
    }
    VkDeviceSize b0 = lo / g_ssbo_align * g_ssbo_align, b1 = (hi + 3) & ~(VkDeviceSize)3;
    if (hb && hb->storage && b1 - b0 <= g_ssbo_max && b1 <= hb->skew + hb->usable && yuvb_init()) {
        VkDescriptorBufferInfo bi = { hb->buf, b0, b1 - b0 };
        VkDescriptorImageInfo oi = { VK_NULL_HANDLE, t->yview, VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet bw[2];
        memset(bw, 0, sizeof(bw));
        for (int i = 0; i < 2; i++) {
            bw[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            bw[i].dstSet = g_yuvb_set;
            bw[i].dstBinding = (uint32_t)i;
            bw[i].descriptorCount = 1;
        }
        bw[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bw[0].pBufferInfo = &bi;
        bw[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bw[1].pImageInfo = &oi;
        vkUpdateDescriptorSets(g_dev, 2, bw, 0, NULL);
        YuvbPush pb;
        memset(&pb, 0, sizeof(pb));
        for (int i = 0; i < 4; i++) {
            float v[3] = { m[i], m[4 + i], m[8 + i] };
            for (int k = 0; k < 3; k++) if (!(v[k] > -64.0f && v[k] < 64.0f)) v[k] = 0.0f;
            pb.r[i] = v[0]; pb.g[i] = v[1]; pb.b[i] = v[2];
        }
        pb.size[0] = (int32_t)w;
        pb.size[1] = (int32_t)h;
        for (int p = 0; p < 3; p++) { pb.off[p] = (uint32_t)(poff[p] - b0); pb.stride[p] = stride[p]; }
        VkCommandBuffer keep = g_cb;
        g_cb = g_ucb;
        if (!begin()) { g_cb = keep; return false; }
        barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_yuvb_pipe);
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_yuvb_layout, 0, 1, &g_yuvb_set, 0, NULL);
        vkCmdPushConstants(g_cb, g_yuvb_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pb), &pb);
        vkCmdDispatch(g_cb, (w + 15) / 16, (h + 15) / 16, 1);
        mips_from_img(t, h);
        barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        bool done_ = vkEndCommandBuffer(g_cb) == VK_SUCCESS;
        g_cb = keep;
        if (!done_) return false;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &g_ucb;
        if (vkQueueSubmit(g_queue, 1, &si, g_ufence) != VK_SUCCESS) return false;
        g_upending = true;
        return true;
    }
    if (!yuv_planes(t)) return false;
    /* (the set names this texture's images: no submit still reads it, upload_cb_ready waited for the last) */
    VkDescriptorImageInfo ii[4];
    memset(ii, 0, sizeof(ii));
    VkWriteDescriptorSet wr[4];
    memset(wr, 0, sizeof(wr));
    for (int i = 0; i < 4; i++) {
        ii[i].sampler = i == 0 ? g_sampler : g_sampler_mip;
        ii[i].imageView = i < 3 ? t->yp[i].view : t->yview;
        ii[i].imageLayout = i < 3 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = g_yuv_set;
        wr[i].dstBinding = (uint32_t)i;
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(g_dev, 4, wr, 0, NULL);
    VkCommandBuffer keep = g_cb;
    g_cb = g_ucb;
    if (!begin()) { g_cb = keep; return false; }
    for (int p = 0; p < 3; p++) {
        VkBufferImageCopy c;
        memset(&c, 0, sizeof(c));
        c.bufferOffset = poff[p];
        c.bufferRowLength = stride[p];
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = t->yp[p].w;
        c.imageExtent.height = t->yp[p].h;
        c.imageExtent.depth = 1;
        barrier(g_cb, t->yp[p].img, &t->yp[p].layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(g_cb, src, t->yp[p].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(g_cb, t->yp[p].img, &t->yp[p].layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_GENERAL);
    YuvPush pc;
    for (int i = 0; i < 4; i++) {
        /* (the tab's numbers: kept finite and in reach; the result is clamped in the shader) */
        float v[3] = { m[i], m[4 + i], m[8 + i] };
        for (int k = 0; k < 3; k++) if (!(v[k] > -64.0f && v[k] < 64.0f)) v[k] = 0.0f;
        pc.r[i] = v[0]; pc.g[i] = v[1]; pc.b[i] = v[2];
    }
    pc.size[0] = (int32_t)w;
    pc.size[1] = (int32_t)h;
    vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_yuv_pipe);
    vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_yuv_layout, 0, 1, &g_yuv_set, 0, NULL);
    vkCmdPushConstants(g_cb, g_yuv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(g_cb, (w + 15) / 16, (h + 15) / 16, 1);
    mips_from_img(t, h);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    bool done = vkEndCommandBuffer(g_cb) == VK_SUCCESS;
    g_cb = keep;
    if (!done) return false;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_ucb;
    if (vkQueueSubmit(g_queue, 1, &si, g_ufence) != VK_SUCCESS) return false;
    g_upending = true;
    if (!hb) vk_host_poll(true);   /* (the staging buffer's: done before it is used again) */
    return true;
}

static void vk_target_free(GpuTarget *t);
static void vk_texture_free(GpuTexture *t) {
    if (!t) return;
    fence_settle();
    vkDeviceWaitIdle(g_dev);
    if (t->yview) vkDestroyImageView(g_dev, t->yview, NULL);
    img_free(&t->img);
    if (t->levels) img_free(&t->mips);
    if (t->target) vk_target_free(t->target);
    if (t->fb) vkDestroyFramebuffer(g_dev, t->fb, NULL);
    for (int p = 0; p < 3; p++) if (t->yp[p].img) img_free(&t->yp[p]);
    free(t);
}

/* ---- targets ------------------------------------------------------------------------------ */

struct GpuTarget {
    Img img;                        /* the tab's content */
    VkFramebuffer fb;
    Img current;                    /* a copy of img, for a mask's end, made when first needed */
    Img saved[GPU_MAX_DEPTH];       /* what was under each open mask, made when first needed */
    /* (which of those the render used: one it didn't goes before the next, each
     * the target's size, 12 MB for a wide window's three screens) */
    uint64_t used_saved;
    bool used_current;
    /* (copies outgrown during a render: what it recorded still reads them, so
     * they go once it has run, at the next one's start or with the target) */
    Img *retired;
    uint32_t nretired, cap_retired;
};

static void target_free_retired(GpuTarget *t) {
    for (uint32_t i = 0; i < t->nretired; i++) img_free(&t->retired[i]);
    t->nretired = 0;
}

/* Free what the target's last render didn't use of its mask copies. */
static void target_trim(GpuTarget *t) {
    target_free_retired(t);
    for (int i = 0; i < GPU_MAX_DEPTH; i++)
        if (t->saved[i].img && !(i < 64 && (t->used_saved >> i) & 1)) img_free(&t->saved[i]);
    if (t->current.img && !t->used_current) img_free(&t->current);
    t->used_saved = 0;
    t->used_current = false;
}

static void vk_target_free(GpuTarget *t) {
    if (!t) return;
    fence_settle();
    vkDeviceWaitIdle(g_dev);
    if (t->fb) vkDestroyFramebuffer(g_dev, t->fb, NULL);
    img_free(&t->img);
    img_free(&t->current);
    for (int i = 0; i < GPU_MAX_DEPTH; i++) img_free(&t->saved[i]);
    target_free_retired(t);
    free(t->retired);
    free(t);
}

static const VkImageUsageFlags TARGET_USE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

static GpuTarget *target_new(uint32_t w, uint32_t h) {
    GpuTarget *t = (GpuTarget *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    if (!img_new(&t->img, FMT, w, h, TARGET_USE)) {
        vk_target_free(t);
        return NULL;
    }
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = g_rp_load;
    fi.attachmentCount = 1;
    fi.pAttachments = &t->img.view;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (!ok(vkCreateFramebuffer(g_dev, &fi, NULL, &t->fb), "vkCreateFramebuffer")) {
        vk_target_free(t);
        return NULL;
    }
    return t;
}

/* ---- the records ---------------------------------------------------------------------------- */

typedef struct Item {
    float rect[4];
    float color[4];
    float uv[4];
    int32_t quad[4];
    int32_t info[4];
    float extra[4];
    float xf0[4], xf1[4];           /* under a transform: its inverse (a b c d, e f), xf1[2] 1 */
    int32_t lquad[4];               /* (and the pixels before it) */
} Item;

/* (an affine's inverse; false when it has none) */
static bool xf_invert(const float m[6], float r[6]) {
    double det = (double)m[0] * m[3] - (double)m[1] * m[2];
    if (fabs(det) < 1e-12) return false;
    r[0] = (float)(m[3] / det); r[1] = (float)(-m[1] / det);
    r[2] = (float)(-m[2] / det); r[3] = (float)(m[0] / det);
    r[4] = (float)(-(r[0] * m[4] + r[2] * m[5]));
    r[5] = (float)(-(r[1] * m[4] + r[3] * m[5]));
    return true;
}

/* (box x0 y0 x1 y1 under m: the pixels its corners span) */
static void xf_bounds(const float m[6], double x0, double y0, double x1, double y1, double out[4]) {
    double xs[2] = { x0, x1 }, ys[2] = { y0, y1 };
    out[0] = out[1] = 1e30; out[2] = out[3] = -1e30;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            double X = m[0] * xs[i] + m[2] * ys[j] + m[4], Y = m[1] * xs[i] + m[3] * ys[j] + m[5];
            if (X < out[0]) out[0] = X;
            if (Y < out[1]) out[1] = Y;
            if (X > out[2]) out[2] = X;
            if (Y > out[3]) out[3] = Y;
        }
    out[0] = floor(out[0]); out[1] = floor(out[1]); out[2] = ceil(out[2]); out[3] = ceil(out[3]);
}

typedef struct Mask {
    float box[4], img[4], rx[4], ry[4], border[4], ex_rx[4], ex_ry[4];
    float stop_pos[8], stop_alpha[8];
    float misc[4];
    int32_t kind[4];
} Mask;

/* What one step of the frame does. */
typedef enum { OP_DRAW, OP_SAVE, OP_BLEND } OpKind;
typedef struct Op {
    OpKind kind;
    uint32_t first, count;          /* OP_DRAW: items; OP_BLEND: the blend's item */
    GpuTexture *tex;                /* OP_DRAW, OP_BLEND: the texture (NULL: the stand-in) */
    int level;                      /* OP_SAVE, OP_BLEND */
    int32_t box[4];                 /* OP_SAVE, OP_BLEND: x0, y0, x1, y1 */
    int clear;                      /* OP_SAVE: the region then cleared (a blend's: its subtree apart) */
    int mask;                       /* OP_BLEND: its mask */
} Op;

static Buf g_items, g_masks;
static Op *g_ops;
static uint32_t g_ops_cap;

static int32_t clampi(double v, int32_t lo, int32_t hi) {
    return v < lo ? lo : v > hi ? hi : (int32_t)v;
}

static bool op_push(uint32_t *n, Op op) {
    if (*n == g_ops_cap) {
        uint32_t cap = g_ops_cap ? g_ops_cap * 2 : 1024;
        Op *o = (Op *)realloc(g_ops, cap * sizeof(Op));
        if (!o) return false;
        g_ops = o;
        g_ops_cap = cap;
    }
    g_ops[(*n)++] = op;
    return true;
}

/* A render's descriptor sets, from pools made as it needs them: the first
 * 4096 sets, each next twice the last's, all reset before each render.  (One
 * pool of 2^17 sets up front took 116 MB of the process's memory, on a driver
 * that commits a pool's whole size.) */
#define DPOOL_MAX 12
static VkDescriptorPool g_dpools[DPOOL_MAX];
static int g_dpool_n, g_dpool_cur;

static bool dpool_make(int k) {
    uint32_t sets = 4096u << k;
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64 },
                                      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * sets } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = sets;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    return ok(vkCreateDescriptorPool(g_dev, &dp, NULL, &g_dpools[k]), "descriptor pool");
}

static void dpool_reset(void) {
    for (int k = 0; k < g_dpool_n; k++) vkResetDescriptorPool(g_dev, g_dpools[k], 0);
    g_dpool_cur = 0;
}

static bool dpool_alloc(const VkDescriptorSetLayout *layout, VkDescriptorSet *out) {
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = layout;
    for (;;) {
        if (g_dpool_cur >= g_dpool_n) {
            if (g_dpool_n >= DPOOL_MAX || !dpool_make(g_dpool_n)) return false;
            g_dpool_n++;
        }
        ai.descriptorPool = g_dpools[g_dpool_cur];
        VkResult r = vkAllocateDescriptorSets(g_dev, &ai, out);
        if (r == VK_SUCCESS) return true;
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) return false;
        g_dpool_cur++;
    }
}

static VkDescriptorSet tex_set(GpuTexture *t) {
    VkDescriptorSet s = VK_NULL_HANDLE;
    if (!dpool_alloc(&g_l1, &s)) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii[2] = {
        { g_sampler, t ? t->img.view : g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { g_sampler_mip, t && t->levels ? t->mips.view : t ? t->img.view : g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
    };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w.dstSet = s;
    w.descriptorCount = 2;      /* (bindings 0 and 1: a write runs on into the next) */
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = ii;
    vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
    return s;
}

/* A layered mask's textures (kind 12 at mi: the kind 13 masks after it), eight
 * of them, the stand-in where there's none; mi < 0: all the stand-in. */
static VkDescriptorSet layer_set(const DisplayList *dl, int mi, GpuTexture *const *images) {
    VkDescriptorSet s = VK_NULL_HANDLE;
    if (!dpool_alloc(&g_l3, &s)) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii[8];
    int n = mi >= 0 && dl->masks[mi].kind == 12 ? dl->masks[mi].nstops : 0;
    for (int k = 0; k < 8; k++) {
        const DisplayMask *m = k < n && mi + 1 + k < dl->mask_count ? &dl->masks[mi + 1 + k] : NULL;
        GpuTexture *t = m && m->kind == 13 && m->image_handle >= 0 && m->image_handle < GPU_MAX_IMAGES
                            ? images[m->image_handle] : NULL;
        ii[k] = (VkDescriptorImageInfo){ g_sampler, t ? t->img.view : g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    }
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w.dstSet = s;
    w.descriptorCount = 8;   /* (bindings 0 .. 7, one each: a write runs on into the next) */
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = ii;
    vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
    return s;
}

static float g_clear_alpha = 1.0f;     /* (0: a layer's, render_layer) */
/* (set_damage: the next render's only rectangle, x0 y0 x1 y1) */
static int32_t g_dmg[4];
static bool g_dmg_on;
static void vk_set_damage(const int32_t *r) {
    g_dmg_on = r != NULL;
    if (r) memcpy(g_dmg, r, sizeof(g_dmg));
}
static double rt_now(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
/* ---- renders in flight ----
 * A render is recorded into one of two slots, each with its command buffer, fence, items and masks buffers
 * and descriptor pools, and submitted without waiting: the GPU process goes on (presents, the tab's next
 * messages) while the GPU draws, as a compositor keeps frames in flight.  A slot is waited for when it comes
 * round again, two renders on; everything else on the queue (uploads, presents, readbacks) runs after what
 * was submitted before it, its barriers over all commands.  CYBER_GPU_SYNC_RENDER=1: each waited for, as
 * before. */
#define RS_N 2
typedef struct RenderSlot {
    VkCommandBuffer cb;
    VkFence fence;
    bool pending, made;
    Buf items, masks;
    VkDescriptorPool dpools[DPOOL_MAX];
    int dpool_n;
} RenderSlot;
static RenderSlot g_rs[RS_N];
static int g_rs_cur = -1;
static int g_rs_sync = -1;

static void rs_wait(RenderSlot *sl) {
    if (!sl->pending) return;
    vkWaitForFences(g_dev, 1, &sl->fence, VK_TRUE, 10000000000ull);
    vkResetFences(g_dev, 1, &sl->fence);
    sl->pending = false;
}
/* (every render in flight done: what they read can go) */
static void rs_drain(void) {
    for (int k = 0; k < RS_N; k++) if (g_rs[k].made) rs_wait(&g_rs[k]);
}
/* The next slot made current: its buffers and pools the globals the render uses. */
static bool rs_next(void) {
    int nx = (g_rs_cur + 1) % RS_N;
    RenderSlot *sl = &g_rs[nx];
    if (!sl->made) {
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (vkAllocateCommandBuffers(g_dev, &ai, &sl->cb) != VK_SUCCESS) return false;
        if (vkCreateFence(g_dev, &fi, NULL, &sl->fence) != VK_SUCCESS) return false;
        sl->made = true;
    }
    if (g_rs_cur >= 0) {
        RenderSlot *cur = &g_rs[g_rs_cur];
        cur->items = g_items;
        cur->masks = g_masks;
        memcpy(cur->dpools, g_dpools, sizeof(g_dpools));
        cur->dpool_n = g_dpool_n;
    }
    rs_wait(sl);
    g_items = sl->items;
    g_masks = sl->masks;
    memcpy(g_dpools, sl->dpools, sizeof(g_dpools));
    g_dpool_n = sl->dpool_n;
    g_dpool_cur = 0;
    g_rs_cur = nx;
    return true;
}
static bool submit_render(void) {
    if (g_rs_sync) return submit(VK_NULL_HANDLE);
    if (!ok(vkEndCommandBuffer(g_cb), "vkEndCommandBuffer")) return false;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    RenderSlot *sl = &g_rs[g_rs_cur];
    if (!ok(vkQueueSubmit(g_queue, 1, &si, sl->fence), "vkQueueSubmit")) return false;
    sl->pending = true;
    return true;
}

static bool vk_render_body(GpuTarget **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                           GpuTexture *const *images);
/* (images the next render reads made textures first, in its commands: vk_composite's) */
static Img *g_pre_img[16];   /* (VK_OVERLAYS_MAX + 1 at most) */
static int g_pre_n;
static int g_comp_sync = -1;   /* (CYBER_COMPOSITE_SYNC=1: the old, a submit of their own, waited for) */
static bool vk_render(GpuTarget **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                      GpuTexture *const *images) {
    if (g_rs_sync < 0) g_rs_sync = getenv("CYBER_GPU_SYNC_RENDER") ? 1 : 0;
    if (g_rs_sync) return vk_render_body(tp, w, h, dl, atlases, images);
    /* (copies a render in flight still reads, its target's retired ones: it done first) */
    if (*tp && (*tp)->nretired) rs_drain();
    if (!rs_next()) return false;
    VkCommandBuffer keep = g_cb;
    g_cb = g_rs[g_rs_cur].cb;
    bool r = vk_render_body(tp, w, h, dl, atlases, images);
    g_cb = keep;
    return r;
}

static bool vk_render_body(GpuTarget **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                           GpuTexture *const *images) {
    GpuTarget *t = *tp;
    if (!t || t->img.w != w || t->img.h != h) {
        vk_target_free(t);
        t = *tp = target_new(w, h);
        if (!t) return false;
    }
    /* (a partial render keeps what it doesn't draw: what the masks it skips
     * held stays, as a whole one makes them again) */
    double rt_start = rt_now();
    target_free_retired(t);   /* (the last render has run: what it outgrew goes) */
    if (!g_dmg_on) target_trim(t);
    /* The records: one item each, and the steps that draw them. */
    uint32_t nitems = 0, nops = 0;
    if (!buf_need(&g_items, (VkDeviceSize)(dl->count + 1) * sizeof(Item), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !buf_need(&g_masks, (VkDeviceSize)(dl->mask_count + 1) * sizeof(Mask), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        return false;
    Mask *mk = (Mask *)g_masks.map;
    for (int i = 0; i < dl->mask_count; i++) {
        const DisplayMask *m = &dl->masks[i];
        Mask *o = &mk[i];
        memset(o, 0, sizeof(*o));
        o->box[0] = m->x; o->box[1] = m->y; o->box[2] = m->w; o->box[3] = m->h;
        o->img[0] = m->ix; o->img[1] = m->iy; o->img[2] = m->iw; o->img[3] = m->ih;
        for (int k = 0; k < 4; k++) {
            o->rx[k] = m->rx[k]; o->ry[k] = m->ry[k]; o->border[k] = m->border[k];
            o->ex_rx[k] = m->ex_rx[k]; o->ex_ry[k] = m->ex_ry[k];
        }
        for (int k = 0; k < 8; k++) { o->stop_pos[k] = m->stop_pos[k]; o->stop_alpha[k] = m->stop_alpha[k]; }
        o->misc[0] = m->angle_deg; o->misc[1] = m->blur; o->misc[2] = (float)(m->repeat & 3);
        o->misc[3] = (float)m->nstops;
        o->kind[0] = m->kind;
        o->kind[1] = (m->kind == 1 || m->kind == 13) && m->image_handle >= 0 && m->image_handle < GPU_MAX_IMAGES &&
                     images[m->image_handle] ? (images[m->image_handle]->premul ? 2 : 1) : 0;
    }
    Item *it = (Item *)g_items.map;
    int level = 0;
    int32_t W = (int32_t)w, H = (int32_t)h;
    /* By mask level: its begin's mask, its save's step (lvl_op), the items
     * before it (lvl_items); lvl_skip: its box is off the target, so nothing
     * is saved or blended (what it draws stays as drawn, as it would). */
    static int lvl_mask[GPU_MAX_DEPTH + 1];
    static uint32_t lvl_op[GPU_MAX_DEPTH + 1], lvl_items[GPU_MAX_DEPTH + 1];
    static bool lvl_skip[GPU_MAX_DEPTH + 1];
    /* (the transform in force at each level's begin: its end's blend takes the mask through it, not through
     * whatever a transformed child left in force, the list writing transforms only before what draws: a
     * rotated control in YouTube's player turned the player's rounded clip, the video shown as a triangle) */
    static float lvl_xfi[GPU_MAX_DEPTH + 1][6];
    static bool lvl_xf_on[GPU_MAX_DEPTH + 1];
    /* (a rounded rectangle's clip over a few records that don't overlap, at
     * no transform: drawn with each record, its coverage times the rounded
     * rectangle's in the shader (info[1], the mask + 1), not saved and
     * blended; the same pixels but at the edges' rounding, a pass less a
     * clip: a page's rounded buttons and chips were a thousand passes) */
    int inline_clip = 0, inline_level = -1;
    /* (the transform in force: its matrix and inverse; xf_on when not the identity) */
    float xfm[6] = { 1, 0, 0, 1, 0, 0 }, xfi[6] = { 1, 0, 0, 1, 0, 0 };
    bool xf_on = false, xf_flat = false;   /* (flat: a transform with no inverse, nothing drawn under it) */
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        if (c->type == DL_XFORM) {
            memcpy(xfm, c->u.xf, sizeof xfm);
            bool ident = xfm[0] == 1.0f && xfm[1] == 0.0f && xfm[2] == 0.0f && xfm[3] == 1.0f && xfm[4] == 0.0f && xfm[5] == 0.0f;
            xf_on = !ident && xf_invert(xfm, xfi);
            xf_flat = !ident && !xf_on;
            continue;
        }
        static int skip_inline = -1;
        if (skip_inline < 0) skip_inline = getenv("CYBER_NO_INLINE_CLIP") ? 1 : 0;
        if (c->type == DL_MASK_BEGIN && !skip_inline && !xf_on && !inline_clip && level < GPU_MAX_DEPTH && c->u.mask_index >= 0 && c->u.mask_index < dl->mask_count) {
            const DisplayMask *m = &dl->masks[c->u.mask_index];
            bool simple = m->kind == 3 && !(m->iw > 0.0f && m->ih > 0.0f) &&
                          m->nstops <= 1 && m->blur == 0.0f;
            for (int q = 0; simple && q < 8; q++) simple = m->stop_pos[q] == 0.0f && m->stop_alpha[q] == 0.0f;
            for (int q = 0; simple && q < 4; q++) simple = m->border[q] == 0.0f;   /* (a plain rounded rectangle: no corner shapes, no ring) */
            /* (and the same at every corner, as a rounded button's or avatar's: a lone rounded corner's edge came out apart from the mask pass's) */
            if (simple) { simple = m->rx[0] > 0.0f; for (int q = 0; q < 4; q++) simple = simple && m->rx[q] == m->rx[0] && m->ry[q] == m->rx[0]; }
            int end = -1, n = 0;
            float qs[8][4];
            for (int k = i + 1; simple && k < dl->count; k++) {
                const DisplayListCmd *q = &dl->cmds[k];
                if (q->type == DL_MASK_END) { end = k; break; }
                if (q->type != DL_RECT && q->type != DL_BORDER && q->type != DL_GLYPH && q->type != DL_IMAGE) { simple = false; break; }
                if (n == 8) { simple = false; break; }
                float r[4] = { floorf(q->x), floorf(q->y), ceilf(q->x + q->w), ceilf(q->y + q->h) };
                for (int j = 0; j < n && simple; j++)
                    if (r[0] < qs[j][2] && r[2] > qs[j][0] && r[1] < qs[j][3] && r[3] > qs[j][1]) simple = false;
                memcpy(qs[n++], r, sizeof(r));
            }
            if (simple && end > i) {
                lvl_skip[level] = true;
                inline_clip = c->u.mask_index + 1;
                inline_level = level;
                level++;
                continue;
            }
        }
        if (c->type == DL_MASK_BEGIN) {
            const DisplayMask *m = &dl->masks[c->u.mask_index];
            double mb[4] = { floor(m->x), floor(m->y), ceil(m->x + m->w), ceil(m->y + m->h) };
            /* (a rounded rectangle with a region of its own: what it clips is all of that) */
            if ((m->kind == 3 || m->kind == 7) && m->iw > 0.0f && m->ih > 0.0f) {
                mb[0] = floor(m->ix); mb[1] = floor(m->iy); mb[2] = ceil(m->ix + m->iw); mb[3] = ceil(m->iy + m->ih);
            }
            double g = 0.0;
            if (m->kind == 9) {
                /* (a filter's drop-shadow reaches past the box) */
                g = fabs(m->ix) + fabs(m->iy) + 3.0 * m->blur + 2.0;
                /* (and a blur() by three deviations) */
                for (int k = 0; k < m->nstops && k < 8; k++)
                    if ((int)(m->stop_pos[k] * 32.0f + 0.5f) == 9) g += 3.0 * (k < 4 ? m->rx[k] : m->ry[k - 4]);
                mb[0] -= g; mb[1] -= g; mb[2] += g; mb[3] += g;
            }
            /* (under a transform: the box's bounds through it, with the filter's reach in its space) */
            if (xf_on) xf_bounds(xfm, m->x - g, m->y - g, m->x + m->w + g, m->y + m->h + g, mb);
            if (m->kind == 9) {
                /* (and what its subtree draws past its box, the filter's reach around that too: the rest
                 * went straight onto the target, through neither the filter nor the clip after it (ex_rx),
                 * as YouTube's volume knob's track, its pseudo-elements, past the slider's overflow: hidden) */
                float lx[6];
                memcpy(lx, xfm, sizeof lx);
                bool lon = xf_on;
                double ub[4] = { 1e30, 1e30, -1e30, -1e30 };
                int depth = 0;
                for (int k = i + 1; k < dl->count; k++) {
                    const DisplayListCmd *q = &dl->cmds[k];
                    if (q->type == DL_XFORM) {
                        memcpy(lx, q->u.xf, sizeof lx);
                        lon = !(lx[0] == 1.0f && lx[1] == 0.0f && lx[2] == 0.0f && lx[3] == 1.0f && lx[4] == 0.0f && lx[5] == 0.0f);
                        continue;
                    }
                    if (q->type == DL_MASK_END) { if (depth-- == 0) break; continue; }
                    double qb[4] = { q->x - g, q->y - g, q->x + q->w + g, q->y + q->h + g };
                    if (q->type == DL_MASK_BEGIN) {
                        depth++;
                        /* (a nested filter's own reach: its box, as its begin grows it) */
                        const DisplayMask *qm = q->u.mask_index >= 0 && q->u.mask_index < dl->mask_count ? &dl->masks[q->u.mask_index] : NULL;
                        if (!qm || qm->kind != 9) continue;
                        double qg = g + fabs(qm->ix) + fabs(qm->iy) + 3.0 * qm->blur + 2.0;
                        qb[0] = qm->x - qg; qb[1] = qm->y - qg; qb[2] = qm->x + qm->w + qg; qb[3] = qm->y + qm->h + qg;
                    } else if (q->w <= 0.0f || q->h <= 0.0f) continue;
                    if (lon) xf_bounds(lx, qb[0], qb[1], qb[2], qb[3], qb);
                    if (qb[0] < ub[0]) ub[0] = qb[0];
                    if (qb[1] < ub[1]) ub[1] = qb[1];
                    if (qb[2] > ub[2]) ub[2] = qb[2];
                    if (qb[3] > ub[3]) ub[3] = qb[3];
                }
                /* (all of it, the clip outside it (ex_rx) too: what is past that the blend puts back as it was) */
                if (ub[2] > ub[0] && ub[3] > ub[1]) {
                    if (floor(ub[0]) < mb[0]) mb[0] = floor(ub[0]);
                    if (floor(ub[1]) < mb[1]) mb[1] = floor(ub[1]);
                    if (ceil(ub[2]) > mb[2]) mb[2] = ceil(ub[2]);
                    if (ceil(ub[3]) > mb[3]) mb[3] = ceil(ub[3]);
                }
            }
            Op op = { OP_SAVE, 0, 0, NULL, level,
                      { clampi(mb[0], 0, W), clampi(mb[1], 0, H), clampi(mb[2], 0, W), clampi(mb[3], 0, H) }, m->kind == 8 || m->kind == 9 || m->kind == 10 };
            if (level >= GPU_MAX_DEPTH) return false;
            lvl_mask[level] = c->u.mask_index;
            lvl_items[level] = nitems;
            memcpy(lvl_xfi[level], xfi, sizeof(xfi));
            lvl_xf_on[level] = xf_on;
            lvl_op[level] = nops;
            lvl_skip[level] = op.box[2] <= op.box[0] || op.box[3] <= op.box[1];
            if (!lvl_skip[level] && !op_push(&nops, op)) return false;
            level++;
            continue;
        }
        if (c->type == DL_MASK_END) {
            if (level == 0) continue;
            level--;
            if (lvl_skip[level]) {
                if (level == inline_level) { inline_clip = 0; inline_level = -1; }
                continue;
            }
            /* (nothing drawn under it, and not one that works on what is behind it
             * (a blend, a filter, a backdrop: clear): its save, and those of any empty ones
             * in it, are dropped; a layer's list keeps the brackets of what
             * lies outside it, a page's thousands) */
            if (nitems == lvl_items[level] && !g_ops[lvl_op[level]].clear) { nops = lvl_op[level]; continue; }
            /* Its begin's op: the save at this level. */
            const Op *save = &g_ops[lvl_op[level]];
            int32_t box[4] = { save->box[0], save->box[1], save->box[2], save->box[3] };
            Item *o = &it[nitems];
            memset(o, 0, sizeof(*o));
            memcpy(o->quad, box, sizeof(box));
            /* The mask is the one the begin named. */
            int mi = lvl_mask[level];
            if (mi < 0 || mi >= dl->mask_count) continue;
            o->info[1] = mi;
            o->info[3] = level;
            if (lvl_xf_on[level]) {
                const float *bx = lvl_xfi[level];
                memcpy(o->xf0, bx, 4 * sizeof(float));
                o->xf1[0] = bx[4]; o->xf1[1] = bx[5]; o->xf1[2] = 1.0f;
            }
            const DisplayMask *m = &dl->masks[mi];
            GpuTexture *mt = m->kind == 1 && m->image_handle >= 0 && m->image_handle < GPU_MAX_IMAGES
                                 ? images[m->image_handle] : NULL;
            Op op = { OP_BLEND, nitems, 1, mt, level, { box[0], box[1], box[2], box[3] }, 0, mi };
            if (!op_push(&nops, op)) return false;
            nitems++;
            continue;
        }
        if (xf_flat) continue;
        Item *o = &it[nitems];
        memset(o, 0, sizeof(*o));
        o->rect[0] = c->x; o->rect[1] = c->y; o->rect[2] = c->w; o->rect[3] = c->h;
        o->color[0] = c->r; o->color[1] = c->g; o->color[2] = c->b; o->color[3] = c->a;
        o->info[0] = (int32_t)c->type;
        if (inline_clip && c->type != DL_SHADOW) o->info[1] = inline_clip;
        GpuTexture *tex = NULL;
        double x0 = floor(c->x), y0 = floor(c->y), x1, y1;
        switch (c->type) {
        case DL_RECT:
        case DL_BORDER:
            /* The pixels [floor(x), ceil(x + w)): the same a mask over the
             * box covers, so a rounded box clips its whole fill (one more
             * row and column leaked past its corners). */
            x1 = ceil(c->x + c->w);
            y1 = ceil(c->y + c->h);
            if (c->type == DL_BORDER) {
                float th = c->u.border.thickness > 0 ? c->u.border.thickness : 1.0f;
                o->info[2] = (int32_t)ceilf(th);
                if (o->info[2] > 4096) o->info[2] = 4096;
            }
            break;
        case DL_GLYPH:
            if (c->w <= 0 || c->h <= 0) continue;
            x1 = ceil(c->x + c->w);
            y1 = ceil(c->y + c->h);
            tex = atlases[c->u.glyph.font_slot];
            o->uv[0] = c->u.glyph.u0; o->uv[1] = c->u.glyph.v0; o->uv[2] = c->u.glyph.u1; o->uv[3] = c->u.glyph.v1;
            o->info[3] = c->u.glyph.rot;   /* (turned a quarter: 1 clockwise, 2 the other way) */
            break;
        case DL_IMAGE:
            x1 = floor(c->x + c->w + 0.5);   /* (the pixels whose centres it covers) */
            y1 = floor(c->y + c->h + 0.5);
            tex = c->u.image.image_handle >= 0 && c->u.image.image_handle < GPU_MAX_IMAGES
                      ? images[c->u.image.image_handle] : NULL;
            o->uv[0] = c->u.image.u0; o->uv[1] = c->u.image.v0; o->uv[2] = c->u.image.u1; o->uv[3] = c->u.image.v1;
            if (tex && tex->premul) o->info[2] = 1;   /* (its texels premultiplied: gpu.frag) */
            break;
        case DL_SHADOW:
            x1 = ceil(c->x + c->w);
            y1 = ceil(c->y + c->h);
            o->info[1] = c->u.mask_index;
            break;
        default:
            continue;
        }
        if ((c->type == DL_GLYPH || c->type == DL_IMAGE) && !tex) continue;
        if (xf_on) {
            /* (its pixels as they were, those they land on after the transform) */
            o->lquad[0] = clampi(x0, -GPU_COORD_MAX, GPU_COORD_MAX); o->lquad[1] = clampi(y0, -GPU_COORD_MAX, GPU_COORD_MAX);
            o->lquad[2] = clampi(x1, -GPU_COORD_MAX, GPU_COORD_MAX); o->lquad[3] = clampi(y1, -GPU_COORD_MAX, GPU_COORD_MAX);
            memcpy(o->xf0, xfi, 4 * sizeof(float));
            o->xf1[0] = xfi[4]; o->xf1[1] = xfi[5]; o->xf1[2] = 1.0f;
            double bb[4];
            xf_bounds(xfm, x0, y0, x1, y1, bb);
            x0 = bb[0]; y0 = bb[1]; x1 = bb[2]; y1 = bb[3];
        }
        o->quad[0] = clampi(x0, 0, W); o->quad[1] = clampi(y0, 0, H);
        o->quad[2] = clampi(x1, 0, W); o->quad[3] = clampi(y1, 0, H);
        if (o->quad[2] <= o->quad[0] || o->quad[3] <= o->quad[1]) continue;
        /* (only the damage drawn: what lies wholly outside it, not) */
        if (g_dmg_on && (o->quad[2] <= g_dmg[0] || o->quad[0] >= g_dmg[2] || o->quad[3] <= g_dmg[1] || o->quad[1] >= g_dmg[3])) continue;
        /* Into the current run if it draws with the same texture, or with
         * none (a rectangle, a border, a shadow: it samples nothing, so any
         * run's texture does; a page's text and its boxes interleave, and
         * each was a draw of its own). */
        Op *last = nops ? &g_ops[nops - 1] : NULL;
        bool samples = c->type == DL_GLYPH || c->type == DL_IMAGE;
        if (last && last->kind == OP_DRAW && last->first + last->count == nitems &&
            (!samples || !last->tex || last->tex == tex)) {
            if (samples) last->tex = tex;
            last->count++;
        } else {
            Op op = { OP_DRAW, nitems, 1, tex, 0, { 0, 0, 0, 0 } };
            if (!op_push(&nops, op)) return false;
        }
        nitems++;
    }

    /* Record and run them. */
    dpool_reset();
    VkDescriptorSet s0;
    VkDescriptorSet s3_none = VK_NULL_HANDLE;   /* (set 3 of a blend that isn't a layered mask's: one a frame) */
    if (!dpool_alloc(&g_l0, &s0)) return false;
    VkDescriptorBufferInfo bis[2] = { { g_items.buf, 0, VK_WHOLE_SIZE }, { g_masks.buf, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet wr[2];
    for (int k = 0; k < 2; k++) {
        VkWriteDescriptorSet x = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        x.dstSet = s0;
        x.dstBinding = (uint32_t)k;
        x.descriptorCount = 1;
        x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        x.pBufferInfo = &bis[k];
        wr[k] = x;
    }
    vkUpdateDescriptorSets(g_dev, 2, wr, 0, NULL);

    double rt_items = rt_now();
    if (!begin()) return false;
    for (int k = 0; k < g_pre_n; k++) barrier(g_cb, g_pre_img[k]->img, &g_pre_img[k]->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_pre_n = 0;
    VkClearValue white = { { { g_clear_alpha, g_clear_alpha, g_clear_alpha, g_clear_alpha } } };
    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rb.framebuffer = t->fb;
    rb.renderArea.extent.width = w;
    rb.renderArea.extent.height = h;
    int32_t dm[4] = { 0, 0, (int32_t)w, (int32_t)h };
    if (g_dmg_on) {
        dm[0] = g_dmg[0] < 0 ? 0 : g_dmg[0] > (int32_t)w ? (int32_t)w : g_dmg[0];
        dm[1] = g_dmg[1] < 0 ? 0 : g_dmg[1] > (int32_t)h ? (int32_t)h : g_dmg[1];
        dm[2] = g_dmg[2] < dm[0] ? dm[0] : g_dmg[2] > (int32_t)w ? (int32_t)w : g_dmg[2];
        dm[3] = g_dmg[3] < dm[1] ? dm[1] : g_dmg[3] > (int32_t)h ? (int32_t)h : g_dmg[3];
        /* (the render pass clears, and draws, only there) */
        rb.renderArea.offset.x = dm[0];
        rb.renderArea.offset.y = dm[1];
        rb.renderArea.extent.width = (uint32_t)(dm[2] - dm[0]);
        rb.renderArea.extent.height = (uint32_t)(dm[3] - dm[1]);
    }
    rb.clearValueCount = 1;
    rb.pClearValues = &white;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    rb.renderPass = g_rp_clear;
    vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    rb.renderPass = g_rp_load;
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
    VkRect2D sc = { { dm[0], dm[1] }, { (uint32_t)(dm[2] - dm[0]), (uint32_t)(dm[3] - dm[1]) } };
    float size[2] = { (float)w, (float)h };
    bool in_pass = true;
    VkPipeline bound = VK_NULL_HANDLE;
    for (uint32_t k = 0; k < nops; k++) {
        Op *op = &g_ops[k];
        if (op->kind == OP_SAVE || op->kind == OP_BLEND) {
            if (in_pass) vkCmdEndRenderPass(g_cb);
            in_pass = false;
            bound = VK_NULL_HANDLE;
            int32_t bw = op->box[2] - op->box[0], bh = op->box[3] - op->box[1];
            Img *dst = op->kind == OP_SAVE ? &t->saved[op->level] : &t->current;
            /* (the box alone, rounded up to 256 so the next box near its size fits:
             * a copy the target's size each, 12 MB for a wide window's three
             * screens, held four deep on a page of nested masks) */
            {
                uint32_t nw = bw > 0 ? ((uint32_t)bw + 255u) & ~255u : 256u, nh = bh > 0 ? ((uint32_t)bh + 255u) & ~255u : 256u;
                if (nw > w) nw = w;
                if (nh > h) nh = h;
                if (dst->img && (dst->w < nw || dst->h < nh)) {
                    if (t->nretired == t->cap_retired) {
                        uint32_t nc = t->cap_retired ? t->cap_retired * 2 : 8;
                        Img *nr = (Img *)realloc(t->retired, nc * sizeof(Img));
                        if (!nr) return false;
                        t->retired = nr;
                        t->cap_retired = nc;
                    }
                    t->retired[t->nretired++] = *dst;
                    memset(dst, 0, sizeof(*dst));
                }
                if (!dst->img && !img_new(dst, FMT, nw, nh, TARGET_USE)) return false;
                dst->ox = op->box[0];
                dst->oy = op->box[1];
            }
            if (op->kind == OP_SAVE) { if (op->level < 64) t->used_saved |= 1ull << op->level; }
            else t->used_current = true;
            if (bw > 0 && bh > 0) {
                VkImageLayout tl = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                barrier(g_cb, t->img.img, &tl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                barrier(g_cb, dst->img, &dst->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkImageCopy cp;
                memset(&cp, 0, sizeof(cp));
                cp.srcSubresource.aspectMask = cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                cp.srcSubresource.layerCount = cp.dstSubresource.layerCount = 1;
                cp.srcOffset.x = op->box[0];
                cp.srcOffset.y = op->box[1];
                cp.dstOffset.x = op->box[0] - dst->ox;
                cp.dstOffset.y = op->box[1] - dst->oy;
                cp.extent.width = (uint32_t)bw < dst->w ? (uint32_t)bw : dst->w;
                cp.extent.height = (uint32_t)bh < dst->h ? (uint32_t)bh : dst->h;
                cp.extent.depth = 1;
                vkCmdCopyImage(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
                barrier(g_cb, dst->img, &dst->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                barrier(g_cb, t->img.img, &tl, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            }
            if (op->kind == OP_SAVE && op->clear && bw > 0 && bh > 0) {
                /* (a blend's: cleared, its subtree drawn there apart) */
                vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
                in_pass = true;
                VkClearAttachment ca;
                memset(&ca, 0, sizeof ca);
                ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ca.colorAttachment = 0;
                VkClearRect cr;
                memset(&cr, 0, sizeof cr);
                /* (no further than the damage: what lies outside it isn't drawn again) */
                int32_t cx0 = op->box[0] > dm[0] ? op->box[0] : dm[0], cy0 = op->box[1] > dm[1] ? op->box[1] : dm[1];
                int32_t cx1 = op->box[2] < dm[2] ? op->box[2] : dm[2], cy1 = op->box[3] < dm[3] ? op->box[3] : dm[3];
                cr.rect.offset.x = cx0; cr.rect.offset.y = cy0;
                cr.rect.extent.width = (uint32_t)(cx1 > cx0 ? cx1 - cx0 : 0); cr.rect.extent.height = (uint32_t)(cy1 > cy0 ? cy1 - cy0 : 0);
                cr.layerCount = 1;
                if (cx1 > cx0 && cy1 > cy0) vkCmdClearAttachments(g_cb, 1, &ca, 1, &cr);
                continue;
            }
            if (op->kind == OP_SAVE || bw <= 0 || bh <= 0) continue;
            /* The blend: saved and current mixed by the mask. */
            Img *saved = &t->saved[op->level];
            if (!saved->img) continue;
            VkDescriptorSet s2;
            if (!dpool_alloc(&g_l2, &s2)) return false;
            VkDescriptorImageInfo ii[2] = { { g_sampler, saved->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                            { g_sampler, t->current.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
            VkWriteDescriptorSet w2 = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w2.dstSet = s2;
            w2.descriptorCount = 2;
            w2.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w2.pImageInfo = ii;
            vkUpdateDescriptorSets(g_dev, 1, &w2, 0, NULL);
            VkDescriptorSet s1 = tex_set(op->tex);
            if (!s1) return false;
            VkDescriptorSet s3;
            if (op->mask >= 0 && op->mask < dl->mask_count && dl->masks[op->mask].kind == 12) s3 = layer_set(dl, op->mask, images);
            else {
                if (!s3_none) s3_none = layer_set(dl, -1, images);
                s3 = s3_none;
            }
            if (!s3) return false;
            vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
            in_pass = true;
            vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_mask_pipe);
            bound = g_mask_pipe;
            vkCmdSetViewport(g_cb, 0, 1, &vp);
            vkCmdSetScissor(g_cb, 0, 1, &sc);
            VkDescriptorSet sets[4] = { s0, s1, s2, s3 };
            vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_mask_layout, 0, 4, sets, 0, NULL);
            vkCmdPushConstants(g_cb, g_mask_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(size), size);
            int32_t mpc[6] = { saved->ox, saved->oy, t->current.ox, t->current.oy, (int32_t)w, (int32_t)h };
            vkCmdPushConstants(g_cb, g_mask_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 8, sizeof(mpc), mpc);
            vkCmdDraw(g_cb, 6, 1, 0, op->first);
            continue;
        }
        if (!in_pass) {
            vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
            in_pass = true;
        }
        if (bound != g_draw_pipe) {
            vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_draw_pipe);
            bound = g_draw_pipe;
            vkCmdSetViewport(g_cb, 0, 1, &vp);
            vkCmdSetScissor(g_cb, 0, 1, &sc);
            vkCmdPushConstants(g_cb, g_draw_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(size), size);
        }
        VkDescriptorSet s1 = tex_set(op->tex);
        if (!s1) return false;
        VkDescriptorSet sets[2] = { s0, s1 };
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_draw_layout, 0, 2, sets, 0, NULL);
        vkCmdDraw(g_cb, 6, op->count, 0, op->first);
    }
    if (in_pass) vkCmdEndRenderPass(g_cb);
    /* (CYBER_TRACE_STEPS=1: what a frame took of the GPU, and in how many steps) */
    double rt_rec = rt_now();
    static int trace = -1;
    if (trace < 0) trace = getenv("CYBER_TRACE_STEPS") ? 1 : 0;
    if (trace) {
        static LARGE_INTEGER f;
        LARGE_INTEGER a, b;
        if (!f.QuadPart) QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        bool r = submit_render();
        QueryPerformanceCounter(&b);
        fprintf(stderr, "[gpu] render: %u items, %u steps; items %.1f ms, recording %.1f ms, waited %.1f ms for the GPU (of %d records)\n", nitems, nops,
                rt_items - rt_start, rt_rec - rt_items, (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart, dl->count);
        return r;
    }
    return submit_render();
}

/* ---- presenting and reading back ------------------------------------------------------------- */

/* A window's swap chain: one per UI window that shows a tab. */
typedef struct Chain {
    HWND hwnd;
    VkSurfaceKHR surface;
    VkSwapchainKHR chain;
    VkImage img[8];
    uint32_t n, w, h;
    uint64_t present_id, shown_id;      /* (VK_KHR_present_id: the last present's, the last waited to the screen) */
    VkSemaphore done[8];                /* (an image's copy done, which its present waits for) */
} Chain;

/* VK_KHR_present_wait, where the driver has it: a present's id, and a wait
 * until it is on the screen (wait_presented). */
static bool g_present_wait;
static bool g_host_ext;          /* (VK_EXT_external_memory_host on the device) */
static PFN_vkWaitForPresentKHR p_vkWaitForPresentKHR;

#define MAX_CHAINS 16
static Chain g_chains[MAX_CHAINS];

static void chain_free(Chain *c) {
    fence_settle();
    vkDeviceWaitIdle(g_dev);
    fence_settle();
    if (c->chain) vkDestroySwapchainKHR(g_dev, c->chain, NULL);
    c->chain = VK_NULL_HANDLE;
    /* (made again when next wanted: one an out-of-date present left signaled can't be signaled again) */
    for (int k = 0; k < 8; k++)
        if (c->done[k]) { vkDestroySemaphore(g_dev, c->done[k], NULL); c->done[k] = VK_NULL_HANDLE; }
    c->w = c->h = 0;
}

static void vk_window_gone(HWND hwnd) {
    for (int i = 0; i < MAX_CHAINS; i++) {
        Chain *c = &g_chains[i];
        if (!c->hwnd || c->hwnd != hwnd) continue;
        chain_free(c);
        if (c->surface) vkDestroySurfaceKHR(g_inst, c->surface, NULL);
        memset(c, 0, sizeof(*c));
    }
}

/* hwnd's chain, made (or remade at its window's size) if need be. */
static Chain *chain_make(HWND hwnd) {
    Chain *c = NULL;
    for (int i = 0; i < MAX_CHAINS && !c; i++)
        if (g_chains[i].hwnd == hwnd) c = &g_chains[i];
    if (!c) {
        for (int i = 0; i < MAX_CHAINS && !c; i++)
            if (!g_chains[i].hwnd) c = &g_chains[i];
        if (!c) {
            fprintf(stderr, "[gpu] too many windows\n");
            return NULL;
        }
        VkWin32SurfaceCreateInfoKHR si = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        si.hinstance = GetModuleHandleW(NULL);
        si.hwnd = hwnd;
        if (!ok(vkCreateWin32SurfaceKHR(g_inst, &si, NULL, &c->surface), "vkCreateWin32SurfaceKHR")) return NULL;
        c->hwnd = hwnd;
        VkBool32 can = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_pd, g_qfam, c->surface, &can);
        if (!can) {
            fprintf(stderr, "[gpu] the queue can't present to that window\n");
            vk_window_gone(hwnd);
            return NULL;
        }
    }
    VkSurfaceCapabilitiesKHR caps;
    if (!ok(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_pd, c->surface, &caps), "surface capabilities")) return NULL;
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) return NULL;      /* minimized */
    if (c->chain && caps.currentExtent.width == c->w && caps.currentExtent.height == c->h) return c;
    VkSwapchainKHR old = c->chain;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = c->surface;
    ci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = FMT;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = caps.currentExtent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    /* (mailbox where there is one: a present replaces the one waiting, never
     * blocks, and is shown at the next vsync, so a frame drawn for that vsync
     * is the one shown then; else FIFO, always there) */
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t fifo_count = ci.minImageCount;
    static bool no_mailbox;     /* (a driver that lists mailbox and then won't make one: FIFO from then on) */
    if (getenv("CYBER_NO_MAILBOX")) no_mailbox = true;
    if (!no_mailbox) {
        VkPresentModeKHR modes[16];
        uint32_t nm = 16;
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(g_pd, c->surface, &nm, modes) == VK_SUCCESS)
            for (uint32_t k = 0; k < nm; k++) if (modes[k] == VK_PRESENT_MODE_MAILBOX_KHR) ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        if (ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR && ci.minImageCount < 3) ci.minImageCount = caps.maxImageCount && caps.maxImageCount < 3 ? caps.maxImageCount : 3;
    }
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    fence_settle();
    vkDeviceWaitIdle(g_dev);
    VkResult r = vkCreateSwapchainKHR(g_dev, &ci, NULL, &c->chain);
    if (r != VK_SUCCESS && ci.presentMode != VK_PRESENT_MODE_FIFO_KHR) {
        fprintf(stderr, "[gpu] no mailbox swap chain (%d): FIFO\n", (int)r);
        no_mailbox = true;
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        ci.minImageCount = fifo_count;
        r = vkCreateSwapchainKHR(g_dev, &ci, NULL, &c->chain);
    }
    if (old) vkDestroySwapchainKHR(g_dev, old, NULL);
    if (!ok(r, "vkCreateSwapchainKHR")) {
        c->chain = VK_NULL_HANDLE;
        c->w = c->h = 0;
        return NULL;
    }
    c->n = 8;
    c->present_id = c->shown_id = 0;
    vkGetSwapchainImagesKHR(g_dev, c->chain, &c->n, c->img);
    c->w = caps.currentExtent.width;
    c->h = caps.currentExtent.height;
    return c;
}

/* Over transparency: what blending onto it leaves is premultiplied (the
 * pipeline's alpha: one, one minus source alpha). */
static bool vk_render_layer(GpuTarget **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                            GpuTexture *const *images) {
    g_clear_alpha = 0.0f;
    bool r = vk_render(tp, w, h, dl, atlases, images);
    g_clear_alpha = 1.0f;
    return r;
}

static bool vk_present(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov);

/* An image the GPU draws (TG_IMAGE_DL): dl over transparency into the
 * texture's own target, then blitted into the texture (the target's B G R
 * order to the texture's R G B) and its mipmaps, all premultiplied. */
static bool vk_texture_draw(GpuTexture **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                            GpuTexture *const *images) {
    GpuTexture *t = *tp;
    if (t && (t->img.w != w || t->img.h != h || !t->premul)) { vk_texture_free(t); t = *tp = NULL; }
    if (!t) {
        t = vk_texture_new(true, w, h);
        if (!t) return false;
        t->premul = true;
        *tp = t;
    }
    if (!vk_render_layer(&t->target, w, h, dl, atlases, images)) return false;
    Img *src = &t->target->img;
    if (!begin()) return false;
    barrier(g_cb, src->img, &src->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageBlit b;
    memset(&b, 0, sizeof(b));
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = b.dstOffsets[1].x = (int32_t)w;
    b.srcOffsets[1].y = b.dstOffsets[1].y = (int32_t)h;
    b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdBlitImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (t->levels) {
        /* (level 0 as the image, each after halved from the one before) */
        barrier(g_cb, t->mips.img, &t->mips.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdBlitImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        int32_t mw = (int32_t)w, mh = (int32_t)h;
        for (uint32_t l = 1; l < t->levels; l++) {
            level_barrier(t->mips.img, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit m;
            memset(&m, 0, sizeof(m));
            m.srcSubresource.aspectMask = m.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            m.srcSubresource.mipLevel = l - 1;
            m.dstSubresource.mipLevel = l;
            m.srcSubresource.layerCount = m.dstSubresource.layerCount = 1;
            m.srcOffsets[1].x = mw; m.srcOffsets[1].y = mh; m.srcOffsets[1].z = 1;
            mw = mw > 1 ? mw / 2 : 1;
            mh = mh > 1 ? mh / 2 : 1;
            m.dstOffsets[1].x = mw; m.dstOffsets[1].y = mh; m.dstOffsets[1].z = 1;
            vkCmdBlitImage(g_cb, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &m, VK_FILTER_LINEAR);
        }
        level_barrier(t->mips.img, 0, t->levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        level_barrier(t->mips.img, t->levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->mips.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return submit(VK_NULL_HANDLE);
}

/* ---- filters (TG_IMAGE_FX) ----------------------------------------------------------------- */

static VkShaderModule shader(const uint32_t *code, size_t bytes);
static VkPipeline pipeline_in(VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, bool blend, VkRenderPass rp);
#define FX_FMT VK_FORMAT_R32G32B32A32_SFLOAT   /* (float as the CPU's filters were: a 16-bit one rounds a result toward zero) */
static VkRenderPass g_rp_fx;
static VkPipelineLayout g_fx_layout;
static VkPipeline g_fx_pipe, g_fx_pipe8;   /* (8: into an RGBA8 image, the last op's: its colors rounded as a render pass rounds them) */
static VkDescriptorPool g_fx_dpool;
#define FX_POOL_MUL 32   /* (images whose sets the pool holds before a reset: a batch's) */
static Buf g_fx_ops, g_fx_tab;
typedef struct FxImg { Img img; VkFramebuffer fb; } FxImg;
/* A filter's scratch images (each op's result, a two-pass op's middle, the image's; out8 the image made, RGBA8), kept
 * per size: one set, remade at each new size after vkDeviceWaitIdle, cost Google Docs' icons -- 76 filters of a few
 * sizes before its first frame -- ~3.3 ms each, the stall and the allocations.  Small sizes (each side <= FX_BANK_SIDE)
 * have FX_BANKS sets, the least used remade; larger ones bank 0, as before. */
#define FX_BANKS 16
#define FX_BANK_SIDE 256
typedef struct FxBank { uint32_t w, h; uint64_t used; FxImg img[TG_FX_MAX_OPS + 3]; FxImg out8; } FxBank;
static FxBank g_fx_banks[FX_BANKS + 1];
static FxBank *g_fx_cur = &g_fx_banks[0];
static uint64_t g_fx_tick;
#define g_fx_img (g_fx_cur->img)
#define g_fx_out8 (g_fx_cur->out8)
static void fx_bank_pick(uint32_t w, uint32_t h) {
    if (w > FX_BANK_SIDE || h > FX_BANK_SIDE || getenv("CYBER_FX_ONE_BANK")) { g_fx_cur = &g_fx_banks[0]; return; }
    FxBank *best = NULL;
    for (int i = 1; i <= FX_BANKS; i++) {
        FxBank *b = &g_fx_banks[i];
        if (b->w == w && b->h == h) { best = b; break; }
        if (!best || b->used < best->used) best = b;
    }
    best->w = w;
    best->h = h;
    best->used = ++g_fx_tick;
    g_fx_cur = best;
}
typedef struct FxPush { int32_t op, pass, k1, k2, s1, s2, a1, a2; } FxPush;

static bool fx_setup(void) {
    VkAttachmentDescription a;
    memset(&a, 0, sizeof(a));
    a.format = FX_FMT;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof(sp));
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    ci.attachmentCount = 1;
    ci.pAttachments = &a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    if (!ok(vkCreateRenderPass(g_dev, &ci, NULL, &g_rp_fx), "vkCreateRenderPass (fx)")) return false;
    VkDescriptorSetLayout sets[2] = { g_l0, g_l2 };
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FxPush) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 2;
    li.pSetLayouts = sets;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    if (!ok(vkCreatePipelineLayout(g_dev, &li, NULL, &g_fx_layout), "vkCreatePipelineLayout (fx)")) return false;
    VkShaderModule vs = shader(g_fxv_spv, sizeof(g_fxv_spv)), fs = shader(g_fxf_spv, sizeof(g_fxf_spv));
    if (!vs || !fs) return false;
    g_fx_pipe = pipeline_in(g_fx_layout, vs, fs, false, g_rp_fx);
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8 * FX_POOL_MUL },
                                      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * (2 * TG_FX_MAX_OPS + 4) * FX_POOL_MUL } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = (2 * TG_FX_MAX_OPS + 8) * FX_POOL_MUL;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    return g_fx_pipe && ok(vkCreateDescriptorPool(g_dev, &dp, NULL, &g_fx_dpool), "descriptor pool (fx)");
}

/* (image k of the pool, w x h: made again if its size differs) */
static FxImg *fx_img(int k, uint32_t w, uint32_t h) {
    FxImg *f = &g_fx_img[k];
    if (f->img.img && f->img.w == w && f->img.h == h) return f;
    if (f->img.img) {
        if (batch_on()) retire(&f->img, f->fb);
        else {
            fence_settle();
            vkDeviceWaitIdle(g_dev);
            if (f->fb) vkDestroyFramebuffer(g_dev, f->fb, NULL);
            img_free(&f->img);
        }
        memset(f, 0, sizeof(*f));
    }
    if (!img_new(&f->img, FX_FMT, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return NULL;
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = g_rp_fx;
    fi.attachmentCount = 1;
    fi.pAttachments = &f->img.view;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (!ok(vkCreateFramebuffer(g_dev, &fi, NULL, &f->fb), "vkCreateFramebuffer (fx)")) { img_free(&f->img); memset(f, 0, sizeof(*f)); return NULL; }
    return f;
}

/* (an op's numbers in range: finite, bounded; its table part what it reads;
 * one that can't be run is transparent) */
static void fx_sanitize(TgFxOp *o, uint32_t ntab) {
    for (int i = 0; i < 4; i++) if (!isfinite(o->sub[i])) o->sub[i] = 0.0f;
    for (int i = 0; i < TG_FX_PARAMS; i++) {
        float v = o->p[i];
        o->p[i] = !isfinite(v) ? 0.0f : v > 1e7f ? 1e7f : v < -1e7f ? -1e7f : v;
    }
    (void)ntab;
    bool none = false;
    switch (o->op) {
    case TG_FX_BLUR:
        for (int i = 0; i < 2; i++) o->p[i] = o->p[i] < 0.0f ? 0.0f : o->p[i] > 1000.0f ? 1000.0f : o->p[i];
        break;
    case TG_FX_MORPH:
        for (int i = 0; i < 2; i++) o->p[i] = o->p[i] < 0.0f ? 0.0f : o->p[i] > 512.0f ? 512.0f : floorf(o->p[i]);
        break;
    case TG_FX_TRANSFER:
        none = o->tab_n < 4096;
        break;
    case TG_FX_CONVOLVE: {
        float ow = o->p[0], oh = o->p[1];
        none = ow < 1.0f || oh < 1.0f || ow > 64.0f || oh > 64.0f || ow * oh > (float)o->tab_n || o->p[4] == 0.0f ||
               o->p[10] <= o->p[8] || o->p[11] <= o->p[9];
        break;
    }
    case TG_FX_TURBULENCE:
        none = o->tab_n < 514 + 4 * 514 * 2;
        o->p[2] = o->p[2] < 0.0f ? 0.0f : o->p[2] > 24.0f ? 24.0f : o->p[2];
        break;
    case TG_FX_DISPLACE:
        for (int i = 2; i < 4; i++) o->p[i] = o->p[i] < 0.0f ? 0.0f : o->p[i] > 3.0f ? 3.0f : floorf(o->p[i]);
        break;
    case TG_FX_IMAGE:
        none = o->in1 < TG_FX_IN_IMAGE;
        break;
    case TG_FX_GRADIENT: {
        /* (its stops, and the method's table when it has one, in its part of the table) */
        float n = floorf(o->p[2]), lutn = floorf(o->p[4]);
        bool lut = o->p[3] >= 0.5f;
        o->p[2] = n;
        o->p[4] = lutn;
        if (o->p[10] < 1e-6f) o->p[10] = 1e-6f;
        if (o->p[11] < 1e-6f) o->p[11] = 1e-6f;
        double need = (double)n * 5.0 + (lut ? (double)(n - 1.0f) * (lutn + 1.0f) * 4.0 : 0.0);
        none = n < 1.0f || n > 64.0f || (lut && (lutn < 1.0f || lutn > 1024.0f)) || need > (double)o->tab_n;
        break;
    }
    default:
        break;
    }
    if (none) {
        o->op = TG_FX_FLOOD;
        o->p[0] = o->p[1] = o->p[2] = o->p[3] = 0.0f;
    }
}

static VkRenderPass g_rp_vec8;
static FxImg *vec_img(FxImg *f, uint32_t w, uint32_t h, bool eight);
static bool vk_texture_fx(GpuTexture **tp, uint32_t w, uint32_t h, const TgFxOp *ops_in, uint32_t nops, const float *tab, uint32_t ntab,
                          GpuTexture *source, GpuTexture *const *images, uint32_t flags) {
    bool straight = (flags & TG_FX_STRAIGHT) != 0;
    if (!source || nops == 0 || nops > TG_FX_MAX_OPS) return false;
    /* (the ops, then one more: the last result in sRGB, the image's space) */
    static TgFxOp ops[TG_FX_MAX_OPS + 1];
    memcpy(ops, ops_in, nops * sizeof(TgFxOp));
    for (uint32_t k = 0; k < nops; k++) fx_sanitize(&ops[k], ntab);
    TgFxOp *last = &ops[nops];
    memset(last, 0, sizeof(*last));
    last->op = TG_FX_COPY;
    last->in1 = TG_FX_IN_RESULT + nops - 1;
    last->in2 = TG_FX_IN_NONE;
    last->sub[2] = (float)w;
    last->sub[3] = (float)h;
    if (straight) last->p[0] = 1.0f;   /* (fx.frag: the colors unpremultiplied) */
    if (straight && (flags & TG_FX_TIES_UP)) last->p[1] = 1.0f;
    uint32_t n = nops + 1;
    VkDeviceSize ob = (VkDeviceSize)n * sizeof(TgFxOp), tb = (VkDeviceSize)(ntab ? ntab : 1) * sizeof(float);
    /* (the ops and table in parts of their buffers the batch's earlier work doesn't read; the pool's sets
     * likewise, reset only once that work has run) */
    static VkDeviceSize cur_o, cur_t;
    static uint32_t pool_used;
    if (!batch_on()) { fence_settle(); cur_o = cur_t = 0; pool_used = FX_POOL_MUL; }
    if (!batch_room(&g_fx_ops, cur_o, ob) || !batch_room(&g_fx_tab, cur_t, tb) || pool_used >= FX_POOL_MUL) {
        fence_settle();
        cur_o = cur_t = 0;
        vkResetDescriptorPool(g_dev, g_fx_dpool, 0);
        pool_used = 0;
    }
    VkDeviceSize oo, to;
    if (!batch_alloc(&g_fx_ops, &cur_o, ob, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &oo) ||
        !batch_alloc(&g_fx_tab, &cur_t, tb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &to))
        return false;
    pool_used++;
    memcpy((uint8_t *)g_fx_ops.map + oo, ops, (size_t)ob);
    if (ntab) memcpy((uint8_t *)g_fx_tab.map + to, tab, (size_t)ntab * sizeof(float));
    else memset((uint8_t *)g_fx_tab.map + to, 0, sizeof(float));
    /* (each op's result's space) */
    static uint8_t space[TG_FX_MAX_OPS + 1];
    for (uint32_t k = 0; k < n; k++) space[k] = ops[k].lin ? 1 : 0;
    GpuTexture *t = *tp;
    if (t && (t->img.w != w || t->img.h != h || t->premul == straight)) { vk_texture_free(t); t = *tp = NULL; }
    if (!t) {
        t = vk_texture_new(true, w, h);
        if (!t) return false;
        t->premul = !straight;
        *tp = t;
    }
    fx_bank_pick(w, h);
    for (uint32_t k = 0; k < n; k++) if (!fx_img((int)k, w, h)) return false;
    if (!vec_img(&g_fx_out8, w, h, true)) return false;
    FxImg *mid = fx_img(TG_FX_MAX_OPS + 1, w, h);
    if (!mid) return false;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_fx_dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_l0;
    VkDescriptorSet s0;
    if (vkAllocateDescriptorSets(g_dev, &ai, &s0) != VK_SUCCESS) return false;
    {
        VkDescriptorBufferInfo bi[2] = { { g_fx_ops.buf, oo, ob }, { g_fx_tab.buf, to, tb } };
        VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr.dstSet = s0;
        wr.descriptorCount = 2;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wr.pBufferInfo = bi;
        vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
    }
    if (!begin()) return false;
    /* (what is sampled, readable) */
    barrier(g_cb, source->img.img, &source->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    for (uint32_t k = 0; k < n; k++) {
        TgFxOp *o = &ops[k];
        bool two = o->op == TG_FX_BLUR || o->op == TG_FX_MORPH;
        for (int pass = 0; pass < (two ? 2 : 1); pass++) {
            bool last = k == n - 1;
            FxImg *out = two && pass == 0 ? mid : last ? &g_fx_out8 : &g_fx_img[k];
            FxPush pu;
            memset(&pu, 0, sizeof(pu));
            pu.op = (int32_t)k;
            pu.pass = pass;
            VkImageView v[2] = { g_dummy_view, g_dummy_view };
            uint32_t ins[2] = { o->in1, o->in2 };
            int32_t *kinds[2] = { &pu.k1, &pu.k2 }, *spaces[2] = { &pu.s1, &pu.s2 }, *alphas[2] = { &pu.a1, &pu.a2 };
            for (int q = 0; q < 2; q++) {
                uint32_t in = ins[q];
                if (two && pass == 1) {
                    if (q == 0) { v[0] = mid->img.view; *kinds[0] = 0; *spaces[0] = space[k]; }
                    else *kinds[1] = 3;
                    continue;
                }
                if (in == TG_FX_IN_SOURCE || in == TG_FX_IN_SOURCE_ALPHA) {
                    v[q] = source->img.view;
                    *kinds[q] = source->premul ? 1 : 2;
                    *alphas[q] = in == TG_FX_IN_SOURCE_ALPHA;
                } else if (in >= TG_FX_IN_IMAGE) {
                    GpuTexture *im = in - TG_FX_IN_IMAGE < GPU_MAX_IMAGES ? images[in - TG_FX_IN_IMAGE] : NULL;
                    if (!im || !im->rgba) { *kinds[q] = 3; continue; }
                    barrier(g_cb, im->img.img, &im->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    v[q] = im->img.view;
                    *kinds[q] = im->premul ? 1 : 2;
                } else if (in >= TG_FX_IN_RESULT && in - TG_FX_IN_RESULT < k) {
                    v[q] = g_fx_img[in - TG_FX_IN_RESULT].img.view;
                    *kinds[q] = 0;
                    *spaces[q] = space[in - TG_FX_IN_RESULT];
                } else {
                    *kinds[q] = 3;
                }
            }
            /* (an op that keeps its input's space: copy, offset, tile take it) */
            if ((o->op == TG_FX_COPY || o->op == TG_FX_OFFSET || o->op == TG_FX_TILE) && k < nops && pu.k1 != 3) {
                space[k] = pu.k1 == 0 ? (uint8_t)pu.s1 : 0;
                pu.s1 = pu.k1 == 0 ? pu.s1 : 0;
                o->lin = space[k];
                ((TgFxOp *)g_fx_ops.map)[k].lin = o->lin;
            }
            ai.pSetLayouts = &g_l2;
            VkDescriptorSet s1;
            if (vkAllocateDescriptorSets(g_dev, &ai, &s1) != VK_SUCCESS) return false;
            VkDescriptorImageInfo ii[2] = { { g_sampler, v[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                            { g_sampler, v[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
            VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            wr.dstSet = s1;
            wr.descriptorCount = 2;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr.pImageInfo = ii;
            vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
            barrier(g_cb, out->img.img, &out->img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
            rb.renderPass = last ? g_rp_vec8 : g_rp_fx;
            rb.framebuffer = out->fb;
            rb.renderArea.extent.width = w;
            rb.renderArea.extent.height = h;
            vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, last ? g_fx_pipe8 : g_fx_pipe);
            VkDescriptorSet sets[2] = { s0, s1 };
            vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fx_layout, 0, 2, sets, 0, NULL);
            vkCmdPushConstants(g_cb, g_fx_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pu), &pu);
            vkCmdSetViewport(g_cb, 0, 1, &vp);
            vkCmdSetScissor(g_cb, 0, 1, &sc);
            vkCmdDraw(g_cb, 3, 1, 0, 0);
            vkCmdEndRenderPass(g_cb);
            barrier(g_cb, out->img.img, &out->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    /* (the last, in sRGB, into the image's texture and its mipmaps) */
    Img *src = &g_fx_out8.img;
    /* (straight: the mipmaps from the last op's result, premultiplied, as an image's are) */
    Img *msrc = straight ? &g_fx_img[nops - 1].img : src;
    barrier(g_cb, src->img, &src->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageBlit b;
    memset(&b, 0, sizeof(b));
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = b.dstOffsets[1].x = (int32_t)w;
    b.srcOffsets[1].y = b.dstOffsets[1].y = (int32_t)h;
    b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdBlitImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (t->levels) {
        barrier(g_cb, msrc->img, &msrc->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(g_cb, t->mips.img, &t->mips.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdBlitImage(g_cb, msrc->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        int32_t mw = (int32_t)w, mh = (int32_t)h;
        for (uint32_t l = 1; l < t->levels; l++) {
            level_barrier(t->mips.img, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit m;
            memset(&m, 0, sizeof(m));
            m.srcSubresource.aspectMask = m.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            m.srcSubresource.mipLevel = l - 1;
            m.dstSubresource.mipLevel = l;
            m.srcSubresource.layerCount = m.dstSubresource.layerCount = 1;
            m.srcOffsets[1].x = mw; m.srcOffsets[1].y = mh; m.srcOffsets[1].z = 1;
            mw = mw > 1 ? mw / 2 : 1;
            mh = mh > 1 ? mh / 2 : 1;
            m.dstOffsets[1].x = mw; m.dstOffsets[1].y = mh; m.dstOffsets[1].z = 1;
            vkCmdBlitImage(g_cb, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &m, VK_FILTER_LINEAR);
        }
        level_barrier(t->mips.img, 0, t->levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        level_barrier(t->mips.img, t->levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->mips.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    barrier(g_cb, src->img, &src->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (msrc != src) barrier(g_cb, msrc->img, &msrc->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    /* not waited for, as vector images: the queue's later work sees it in order (CYBER_FX_SYNC=1: waited) */
    static int sync_env = -1;
    if (sync_env < 0) { const char *e_ = getenv("CYBER_FX_SYNC"); sync_env = e_ && e_[0] == '1'; }
    return sync_env ? submit(VK_NULL_HANDLE) : submit_async();
}

/* ---- vector drawing (TG_IMAGE_VEC) ------------------------------------------------------- */

#define VEC_FMT VK_FORMAT_R16G16B16A16_SFLOAT   /* (layers and clips: an edge's colors kept, unpremultiplied exactly at the end) */
#define VEC_FMT8 VK_FORMAT_R8G8B8A8_UNORM
#define VEC_CHUNK 4096  /* (ops a submit: the descriptor sets one pool holds; at 256 Google Docs' icon sprite waited on ~20 submits) */
static VkRenderPass g_rp_vec, g_rp_vec8;
static VkPipelineLayout g_vec_layout;
static VkPipeline g_vec_fill_pipe, g_vec_clip_pipe, g_vec_out_pipe;
static VkDescriptorPool g_vec_dpool;
static Buf g_vec_ops, g_vec_tab;
static VkDeviceSize g_vec_cur_o, g_vec_cur_t, g_vec_oo, g_vec_to;   /* (the batch's ends; this image's parts) */
static uint32_t g_vec_sets;
static double g_vec_t0, g_vec_w0;   /* (the pool's sets the open batch uses) */
static FxImg g_vec_lay[TG_VEC_MAX_LAYERS];
static FxImg *g_vec_clip;   /* (TG_VEC_MAX_CLIPS of them, made as they are used) */
static FxImg g_vec_out;     /* (the image made, its colors unpremultiplied) */
typedef struct VecPush { int32_t op, tex, clip, mode; } VecPush;

static bool vec_rp(VkFormat fmt, VkRenderPass *rp) {
    VkAttachmentDescription a;
    memset(&a, 0, sizeof(a));
    a.format = fmt;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof(sp));
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    ci.attachmentCount = 1;
    ci.pAttachments = &a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    return ok(vkCreateRenderPass(g_dev, &ci, NULL, rp), "vkCreateRenderPass (vec)");
}
static bool vec_setup(void) {
    if (!vec_rp(VEC_FMT, &g_rp_vec) || !vec_rp(VEC_FMT8, &g_rp_vec8)) return false;
    VkDescriptorSetLayout sets[2] = { g_l0, g_l2 };
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(VecPush) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 2;
    li.pSetLayouts = sets;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    if (!ok(vkCreatePipelineLayout(g_dev, &li, NULL, &g_vec_layout), "vkCreatePipelineLayout (vec)")) return false;
    VkShaderModule vs = shader(g_fxv_spv, sizeof(g_fxv_spv)), fs = shader(g_vecf_spv, sizeof(g_vecf_spv));
    if (!vs || !fs) return false;
    g_vec_fill_pipe = pipeline_in(g_vec_layout, vs, fs, true, g_rp_vec);
    g_vec_clip_pipe = pipeline_in(g_vec_layout, vs, fs, false, g_rp_vec);
    g_vec_out_pipe = pipeline_in(g_vec_layout, vs, fs, false, g_rp_vec8);
    {
        VkShaderModule fxv = shader(g_fxv_spv, sizeof(g_fxv_spv)), fxf = shader(g_fxf_spv, sizeof(g_fxf_spv));
        if (!fxv || !fxf) return false;
        g_fx_pipe8 = pipeline_in(g_fx_layout, fxv, fxf, false, g_rp_vec8);
    }
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 },
                                      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * VEC_CHUNK + 4 } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = VEC_CHUNK + 2;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    g_vec_clip = (FxImg *)calloc(TG_VEC_MAX_CLIPS, sizeof(FxImg));
    return g_vec_fill_pipe && g_vec_clip_pipe && g_vec_out_pipe && g_fx_pipe8 && g_vec_clip && ok(vkCreateDescriptorPool(g_dev, &dp, NULL, &g_vec_dpool), "descriptor pool (vec)");
}

/* (a pool image, w x h, VEC_FMT (RGBA8: eight): made again if its size differs) */
static FxImg *vec_img(FxImg *f, uint32_t w, uint32_t h, bool eight) {
    if (f->img.img && f->img.w == w && f->img.h == h) return f;
    if (f->img.img) {
        if (batch_on()) retire(&f->img, f->fb);
        else {
            fence_settle();
            vkDeviceWaitIdle(g_dev);
            if (f->fb) vkDestroyFramebuffer(g_dev, f->fb, NULL);
            img_free(&f->img);
        }
        memset(f, 0, sizeof(*f));
    }
    if (!img_new(&f->img, eight ? VEC_FMT8 : VEC_FMT, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return NULL;
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = eight ? g_rp_vec8 : g_rp_vec;
    fi.attachmentCount = 1;
    fi.pAttachments = &f->img.view;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (!ok(vkCreateFramebuffer(g_dev, &fi, NULL, &f->fb), "vkCreateFramebuffer (vec)")) { img_free(&f->img); memset(f, 0, sizeof(*f)); return NULL; }
    return f;
}
/* (vec_img; fit: one at least w x h will do, a larger one made when not) */
static FxImg *vec_img_fit(FxImg *f, uint32_t w, uint32_t h, bool eight, bool fit) {
    if (!fit) return vec_img(f, w, h, eight);
    if (f->img.img && f->img.w >= w && f->img.h >= h) return f;
    /* (grown to both sizes only within GPU_MAX_VEC_PX: a 10000 x 338 sprite's after a 4096 x 4096 image's would be a
     * 10000 x 4096 half-float image, 330 MB) */
    if (f->img.img && (uint64_t)(f->img.w > w ? f->img.w : w) * (f->img.h > h ? f->img.h : h) <= GPU_MAX_VEC_PX) {
        if (f->img.w > w) w = f->img.w;
        if (f->img.h > h) h = f->img.h;
    }
    return vec_img(f, w, h, eight);
}
static void vec_clear(FxImg *f) {
    barrier(g_cb, f->img.img, &f->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue z;
    memset(&z, 0, sizeof(z));
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(g_cb, f->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
}
static VkDescriptorSet vec_set0(VkDeviceSize ob, VkDeviceSize tb) {
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_vec_dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_l0;
    VkDescriptorSet s0 = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(g_dev, &ai, &s0) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorBufferInfo bi[2] = { { g_vec_ops.buf, g_vec_oo, ob }, { g_vec_tab.buf, g_vec_to, tb } };
    VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = s0;
    wr.descriptorCount = 2;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr.pBufferInfo = bi;
    vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
    return s0;
}

/* (src's part R (x0 y0 x1 y1) of w x h into the texture t, msrc's into its mipmaps (each level made
 * again whole from the one above); in the command buffer begun) */
static void vec_blit_into(Img *src, Img *msrc, GpuTexture *t, uint32_t w, uint32_t h, const int32_t *R) {
    barrier(g_cb, src->img, &src->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageBlit b;
    memset(&b, 0, sizeof(b));
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[0].x = b.dstOffsets[0].x = R[0];
    b.srcOffsets[0].y = b.dstOffsets[0].y = R[1];
    b.srcOffsets[1].x = b.dstOffsets[1].x = R[2];
    b.srcOffsets[1].y = b.dstOffsets[1].y = R[3];
    b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdBlitImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (t->levels) {
        barrier(g_cb, msrc->img, &msrc->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(g_cb, t->mips.img, &t->mips.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdBlitImage(g_cb, msrc->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        int32_t mw = (int32_t)w, mh = (int32_t)h;
        for (uint32_t l = 1; l < t->levels; l++) {
            level_barrier(t->mips.img, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit m;
            memset(&m, 0, sizeof(m));
            m.srcSubresource.aspectMask = m.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            m.srcSubresource.mipLevel = l - 1;
            m.dstSubresource.mipLevel = l;
            m.srcSubresource.layerCount = m.dstSubresource.layerCount = 1;
            m.srcOffsets[1].x = mw; m.srcOffsets[1].y = mh; m.srcOffsets[1].z = 1;
            mw = mw > 1 ? mw / 2 : 1;
            mh = mh > 1 ? mh / 2 : 1;
            m.dstOffsets[1].x = mw; m.dstOffsets[1].y = mh; m.dstOffsets[1].z = 1;
            vkCmdBlitImage(g_cb, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &m, VK_FILTER_LINEAR);
        }
        level_barrier(t->mips.img, 0, t->levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        level_barrier(t->mips.img, t->levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->mips.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}

static float vec_fin(float v, float lo, float hi) { return !isfinite(v) ? lo : v < lo ? lo : v > hi ? hi : v; }

static bool vk_texture_vec(GpuTexture **tp, uint32_t w, uint32_t h, const uint32_t (*layers)[2], uint32_t nlayers, uint32_t nclips,
                           const TgVecOp *ops_in, uint32_t nops, const float *tab, uint32_t ntab, GpuTexture *const *images, const int32_t *rect) {
    if (nops == 0 || nops > TG_VEC_MAX_OPS || nlayers == 0 || nlayers > TG_VEC_MAX_LAYERS || nclips > TG_VEC_MAX_CLIPS ||
        layers[0][0] != w || layers[0][1] != h)
        return false;
    g_vec_t0 = vk_qpc_ms();
    g_vec_w0 = g_vk_wait_ms;
    VkDeviceSize ob = (VkDeviceSize)nops * sizeof(TgVecOp), tb = (VkDeviceSize)(ntab ? ntab : 1) * sizeof(float);
    /* (as TG_IMAGE_FX's: parts of the buffers the open batch doesn't read, the pool's sets past its) */
    if (!batch_on()) { fence_settle(); g_vec_cur_o = g_vec_cur_t = 0; g_vec_sets = VEC_CHUNK + 2; }
    if (!batch_room(&g_vec_ops, g_vec_cur_o, ob) || !batch_room(&g_vec_tab, g_vec_cur_t, tb) ||
        g_vec_sets + (nops < VEC_CHUNK ? nops : VEC_CHUNK) + 2 > VEC_CHUNK + 2) {
        fence_settle();
        g_vec_cur_o = g_vec_cur_t = 0;
        vkResetDescriptorPool(g_dev, g_vec_dpool, 0);
        g_vec_sets = 0;
    }
    VkDeviceSize vo, vt;
    if (!batch_alloc(&g_vec_ops, &g_vec_cur_o, ob, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &vo) ||
        !batch_alloc(&g_vec_tab, &g_vec_cur_t, tb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &vt))
        return false;
    g_vec_oo = vo;
    g_vec_to = vt;
    TgVecOp *ops = (TgVecOp *)((uint8_t *)g_vec_ops.map + vo);
    memcpy(ops, ops_in, (size_t)ob);
    if (ntab) memcpy((uint8_t *)g_vec_tab.map + vt, tab, (size_t)ntab * sizeof(float));
    else memset((uint8_t *)g_vec_tab.map + vt, 0, sizeof(float));
    /* (numbers in range, boxes in their layers) */
    for (uint32_t k = 0; k < nops; k++) {
        TgVecOp *o = &ops[k];
        float lw = (float)layers[o->layer][0], lh = (float)layers[o->layer][1];
        o->box[0] = floorf(vec_fin(o->box[0], 0.0f, lw));
        o->box[1] = floorf(vec_fin(o->box[1], 0.0f, lh));
        o->box[2] = ceilf(vec_fin(o->box[2], 0.0f, lw));
        o->box[3] = ceilf(vec_fin(o->box[3], 0.0f, lh));
        for (int i = 0; i < 16; i++) o->p[i] = vec_fin(o->p[i], -1e9f, 1e9f);
    }
    /* (its texture straight, as a decoded image's (its mipmaps premultiplied): drawn over
     * the page as one, the colors at its edges the same as the CPU's drawing of it gave) */
    GpuTexture *t = *tp;
    if (t && (t->img.w != w || t->img.h != h || t->premul)) { vk_texture_free(t); t = *tp = NULL; }
    /* (the part drawn again: R, x0 y0 x1 y1; all of it unless the texture is kept and one layer drawn) */
    int32_t R[4] = { 0, 0, (int32_t)w, (int32_t)h };
    /* (a part asked for of one not made yet: made empty first, the part drawn into it -- gpu_main.c's
     * vector images drawn where frames use them) */
    bool fresh = false;
    if (rect && !t && nlayers == 1) {
        t = vk_texture_new(true, w, h);
        if (!t) return false;
        t->premul = false;
        *tp = t;
        fresh = true;
    }
    if (rect && t && nlayers == 1) {
        R[0] = rect[0] < 0 ? 0 : rect[0];
        R[1] = rect[1] < 0 ? 0 : rect[1];
        R[2] = rect[2] > (int32_t)w ? (int32_t)w : rect[2];
        R[3] = rect[3] > (int32_t)h ? (int32_t)h : rect[3];
        if (R[2] <= R[0] || R[3] <= R[1]) { if (!fresh) return true; R[0] = R[1] = 0; R[2] = R[3] = 1; }
    }
    if (!t) {
        t = vk_texture_new(true, w, h);
        if (!t) return false;
        t->premul = false;
        *tp = t;
    }
    /* (one layer: none read as another's paint, every read at its own pixel, so the pool's images may be larger:
     * kept as they are for images of other sizes, not made again at each, a wait for the device and an allocation) */
    bool fit = nlayers == 1;
    double vf0_ = vk_qpc_ms();
    for (uint32_t k = 0; k < nlayers; k++) if (!vec_img_fit(&g_vec_lay[k], layers[k][0], layers[k][1], false, fit)) return false;
    if (!vec_img_fit(&g_vec_out, w, h, true, fit)) return false;
    if (getenv("CYBER_VEC_TIME") && nops > 1000) fprintf(stderr, "[gpu] vector image %ux%u: checks %.1f ms (waited %.1f), layers made %.1f ms\n", w, h, vf0_ - g_vec_t0, g_vk_wait_ms - g_vec_w0, vk_qpc_ms() - vf0_);
    static uint8_t made[TG_VEC_MAX_CLIPS];
    static uint16_t clip_layer[TG_VEC_MAX_CLIPS];
    memset(made, 0, nclips ? nclips : 1);
    /* (clips' images, each its layer's size, made first: not while the command buffer is recorded) */
    for (uint32_t k = 0; k < nops; k++) {
        const TgVecOp *o = &ops[k];
        if (o->op == TG_VEC_CLIP && o->out < nclips && !vec_img_fit(&g_vec_clip[o->out], layers[o->layer][0], layers[o->layer][1], false, fit)) return false;
    }
    double vb0_ = vk_qpc_ms();
    if (!begin()) return false;
    if (fresh) {
        VkClearColorValue z_;
        memset(&z_, 0, sizeof(z_));
        VkImageSubresourceRange all_ = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1 };
        barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z_, 1, &all_);
        if (t->levels) {
            barrier(g_cb, t->mips.img, &t->mips.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdClearColorImage(g_cb, t->mips.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z_, 1, &all_);
        }
    }
    if (getenv("CYBER_VEC_TIME") && nops > 1000) fprintf(stderr, "[gpu] vector image %ux%u: before recording %.1f ms (begin %.1f)\n", w, h, vk_qpc_ms() - g_vec_t0, vk_qpc_ms() - vb0_);
    for (uint32_t k = 0; k < nlayers; k++) {
        vec_clear(&g_vec_lay[k]);
        barrier(g_cb, g_vec_lay[k].img.img, &g_vec_lay[k].img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    VkDescriptorSet s0 = vec_set0(ob, tb);
    if (!s0) { submit(VK_NULL_HANDLE); return false; }
    uint32_t in_chunk = g_vec_sets + 1;
    /* Plain fills (no clip read, no texture) one after another into the same layer: drawn in one render pass,
     * blended in their order, without a pass and a barrier each (Google Docs' 10000x338 icon sprite, 2319 fills,
     * took ~67 ms of the GPU that way).  CYBER_VEC_MERGE=0: a pass each. */
    static int merge_on = -1;
    if (merge_on < 0) { const char *e_ = getenv("CYBER_VEC_MERGE"); merge_on = !(e_ && e_[0] == '0'); }
    FxImg *open_t = NULL;
    for (uint32_t k = 0; k < nops; k++) {
        const TgVecOp *o = &ops[k];
        FxImg *target;
        VecPush pu = { (int32_t)k, 0, 0, o->op == TG_VEC_CLIP ? 1 : 0 };
        VkImageView v[2] = { g_dummy_view, g_dummy_view };
        uint32_t L = o->layer;
        uint32_t lw = layers[L][0], lh = layers[L][1];
        bool plain = merge_on && o->op == TG_VEC_FILL && o->clip == TG_VEC_NO_CLIP && o->paint != TG_VEC_TEXTURE && L < nlayers;
        if (open_t && !(plain && open_t == &g_vec_lay[L])) { vkCmdEndRenderPass(g_cb); open_t = NULL; }
        /* (the clip read: one made before, over a layer of this size) */
        if (o->clip != TG_VEC_NO_CLIP && o->clip < nclips && made[o->clip] && layers[clip_layer[o->clip]][0] == lw &&
            layers[clip_layer[o->clip]][1] == lh) {
            FxImg *c = &g_vec_clip[o->clip];
            barrier(g_cb, c->img.img, &c->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            v[1] = c->img.view;
            pu.clip = 1;
        } else if (o->clip != TG_VEC_NO_CLIP) {
            /* (one not made, or of another size: nothing drawn through it) */
            if (o->op == TG_VEC_FILL) continue;
        }
        if (o->op == TG_VEC_CLIP) {
            if (o->out >= nclips) continue;
            target = &g_vec_clip[o->out];
            made[o->out] = 1;
            clip_layer[o->out] = (uint16_t)L;
        } else {
            target = &g_vec_lay[L];
            if (o->box[2] <= o->box[0] || o->box[3] <= o->box[1]) continue;
            if (o->paint == TG_VEC_TEXTURE) {
                GpuTexture *im = NULL;
                Img *si = NULL;
                if (o->src >= TG_VEC_SRC_LAYER) {
                    uint32_t sl = o->src - TG_VEC_SRC_LAYER;
                    if (sl >= nlayers || sl == L) continue;
                    si = &g_vec_lay[sl].img;
                    pu.tex = 1;
                } else {
                    im = o->src < GPU_MAX_IMAGES ? images[o->src] : NULL;
                    if (!im || !im->rgba) continue;
                    si = &im->img;
                    pu.tex = im->premul ? 1 : 2;
                }
                barrier(g_cb, si->img, &si->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                v[0] = si->view;
            }
        }
        if (in_chunk >= VEC_CHUNK) {
            /* (the pool's sets used: what is recorded so far run, a new pool's worth) */
            if (open_t) { vkCmdEndRenderPass(g_cb); open_t = NULL; }
            if (!submit(VK_NULL_HANDLE) || !begin()) return false;
            vkResetDescriptorPool(g_dev, g_vec_dpool, 0);
            s0 = vec_set0(ob, tb);
            if (!s0) { submit(VK_NULL_HANDLE); return false; }
            in_chunk = 0;
        }
        if (plain) {
            int32_t a0 = (int32_t)o->box[0], a1 = (int32_t)o->box[1], a2 = (int32_t)o->box[2], a3 = (int32_t)o->box[3];
            if (L == 0) {
                if (a0 < R[0]) a0 = R[0];
                if (a1 < R[1]) a1 = R[1];
                if (a2 > R[2]) a2 = R[2];
                if (a3 > R[3]) a3 = R[3];
            }
            if (a0 < 0) a0 = 0;
            if (a1 < 0) a1 = 0;
            if (a2 > (int32_t)lw) a2 = (int32_t)lw;
            if (a3 > (int32_t)lh) a3 = (int32_t)lh;
            if (a2 <= a0 || a3 <= a1) continue;
            if (!open_t) {
                in_chunk++;
                VkDescriptorSetAllocateInfo pai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
                pai.descriptorPool = g_vec_dpool;
                pai.descriptorSetCount = 1;
                pai.pSetLayouts = &g_l2;
                VkDescriptorSet ps1;
                if (vkAllocateDescriptorSets(g_dev, &pai, &ps1) != VK_SUCCESS) { submit(VK_NULL_HANDLE); return false; }
                VkDescriptorImageInfo pii[2] = { { g_sampler, g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                                 { g_sampler, g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
                VkWriteDescriptorSet pwr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                pwr.dstSet = ps1;
                pwr.descriptorCount = 2;
                pwr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                pwr.pImageInfo = pii;
                vkUpdateDescriptorSets(g_dev, 1, &pwr, 0, NULL);
                barrier(g_cb, target->img.img, &target->img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                VkRenderPassBeginInfo prb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
                prb.renderPass = g_rp_vec;
                prb.framebuffer = target->fb;
                prb.renderArea.extent.width = lw;
                prb.renderArea.extent.height = lh;
                vkCmdBeginRenderPass(g_cb, &prb, VK_SUBPASS_CONTENTS_INLINE);
                vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vec_fill_pipe);
                VkDescriptorSet psets[2] = { s0, ps1 };
                vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vec_layout, 0, 2, psets, 0, NULL);
                VkViewport pvp = { 0, 0, (float)lw, (float)lh, 0, 1 };
                vkCmdSetViewport(g_cb, 0, 1, &pvp);
                open_t = target;
            }
            vkCmdPushConstants(g_cb, g_vec_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pu), &pu);
            VkRect2D psc = { { a0, a1 }, { (uint32_t)(a2 - a0), (uint32_t)(a3 - a1) } };
            vkCmdSetScissor(g_cb, 0, 1, &psc);
            vkCmdDraw(g_cb, 3, 1, 0, 0);
            continue;
        }
        in_chunk++;
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = g_vec_dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_l2;
        VkDescriptorSet s1;
        if (vkAllocateDescriptorSets(g_dev, &ai, &s1) != VK_SUCCESS) { submit(VK_NULL_HANDLE); return false; }
        VkDescriptorImageInfo ii[2] = { { g_sampler, v[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                        { g_sampler, v[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
        VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr.dstSet = s1;
        wr.descriptorCount = 2;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = ii;
        vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
        barrier(g_cb, target->img.img, &target->img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rb.renderPass = g_rp_vec;
        rb.framebuffer = target->fb;
        rb.renderArea.extent.width = lw;
        rb.renderArea.extent.height = lh;
        /* (the pass over the op's box only, CYBER_VEC_FULL_AREA=1 the layer's: Google Docs' 10000x338 icon
         * sprite, 2319 ops, took ~95 ms of the GPU with a pass over the whole layer each) */
        static int full_area = -1;
        if (full_area < 0) { const char *e_ = getenv("CYBER_VEC_FULL_AREA"); full_area = e_ && e_[0] == '1'; }
        if (!full_area && o->op == TG_VEC_FILL) {
            int32_t a0 = (int32_t)o->box[0], a1 = (int32_t)o->box[1], a2 = (int32_t)o->box[2], a3 = (int32_t)o->box[3];
            if (L == 0) {
                if (a0 < R[0]) a0 = R[0];
                if (a1 < R[1]) a1 = R[1];
                if (a2 > R[2]) a2 = R[2];
                if (a3 > R[3]) a3 = R[3];
            }
            if (a0 < 0) a0 = 0;
            if (a1 < 0) a1 = 0;
            if (a2 > (int32_t)lw) a2 = (int32_t)lw;
            if (a3 > (int32_t)lh) a3 = (int32_t)lh;
            if (a2 > a0 && a3 > a1) {
                rb.renderArea.offset.x = a0;
                rb.renderArea.offset.y = a1;
                rb.renderArea.extent.width = (uint32_t)(a2 - a0);
                rb.renderArea.extent.height = (uint32_t)(a3 - a1);
            }
        }
        vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, o->op == TG_VEC_CLIP ? g_vec_clip_pipe : g_vec_fill_pipe);
        VkDescriptorSet sets[2] = { s0, s1 };
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vec_layout, 0, 2, sets, 0, NULL);
        vkCmdPushConstants(g_cb, g_vec_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pu), &pu);
        VkViewport vp = { 0, 0, (float)lw, (float)lh, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { lw, lh } };
        {
            /* (its box, or the layer's, inside the part drawn again) */
            int32_t s0_ = 0, s1_ = 0, s2_ = (int32_t)lw, s3_ = (int32_t)lh;
            if (o->op == TG_VEC_FILL) { s0_ = (int32_t)o->box[0]; s1_ = (int32_t)o->box[1]; s2_ = (int32_t)o->box[2]; s3_ = (int32_t)o->box[3]; }
            if (L == 0) {
                if (s0_ < R[0]) s0_ = R[0];
                if (s1_ < R[1]) s1_ = R[1];
                if (s2_ > R[2]) s2_ = R[2];
                if (s3_ > R[3]) s3_ = R[3];
            }
            if (s2_ <= s0_ || s3_ <= s1_) { vkCmdEndRenderPass(g_cb); continue; }
            sc.offset.x = s0_;
            sc.offset.y = s1_;
            sc.extent.width = (uint32_t)(s2_ - s0_);
            sc.extent.height = (uint32_t)(s3_ - s1_);
        }
        vkCmdSetViewport(g_cb, 0, 1, &vp);
        vkCmdSetScissor(g_cb, 0, 1, &sc);
        vkCmdDraw(g_cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(g_cb);
    }
    if (open_t) { vkCmdEndRenderPass(g_cb); open_t = NULL; }
    /* (layer 0 unpremultiplied into the image made) */
    if (in_chunk >= VEC_CHUNK) {
        if (!submit(VK_NULL_HANDLE) || !begin()) return false;
        vkResetDescriptorPool(g_dev, g_vec_dpool, 0);
        s0 = vec_set0(ob, tb);
        if (!s0) { submit(VK_NULL_HANDLE); return false; }
        in_chunk = 1;
    }
    g_vec_sets = in_chunk + 1;   /* (and the pass below's) */
    {
        Img *l0 = &g_vec_lay[0].img;
        barrier(g_cb, l0->img, &l0->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = g_vec_dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_l2;
        VkDescriptorSet s1;
        if (vkAllocateDescriptorSets(g_dev, &ai, &s1) != VK_SUCCESS) { submit(VK_NULL_HANDLE); return false; }
        VkDescriptorImageInfo ii[2] = { { g_sampler, l0->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                        { g_sampler, g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
        VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr.dstSet = s1;
        wr.descriptorCount = 2;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = ii;
        vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
        barrier(g_cb, g_vec_out.img.img, &g_vec_out.img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rb.renderPass = g_rp_vec8;
        rb.framebuffer = g_vec_out.fb;
        rb.renderArea.extent.width = w;
        rb.renderArea.extent.height = h;
        vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vec_out_pipe);
        VkDescriptorSet sets[2] = { s0, s1 };
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vec_layout, 0, 2, sets, 0, NULL);
        VecPush pu = { 0, 1, 0, 2 };
        vkCmdPushConstants(g_cb, g_vec_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pu), &pu);
        VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
        VkRect2D sc = { { R[0], R[1] }, { (uint32_t)(R[2] - R[0]), (uint32_t)(R[3] - R[1]) } };
        vkCmdSetViewport(g_cb, 0, 1, &vp);
        vkCmdSetScissor(g_cb, 0, 1, &sc);
        vkCmdDraw(g_cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(g_cb);
    }
    vec_blit_into(&g_vec_out.img, &g_vec_lay[0].img, t, w, h, R);
    barrier(g_cb, g_vec_lay[0].img.img, &g_vec_lay[0].img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    barrier(g_cb, g_vec_out.img.img, &g_vec_out.img.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    /* (not waited for: what draws it is submitted after it, to the same queue, past its barriers) */
    static int sync_env = -1;
    if (sync_env < 0) { const char *e_ = getenv("CYBER_VEC_SYNC"); sync_env = e_ && e_[0] == '1'; }
    if (sync_env && getenv("CYBER_VEC_TIME")) { LARGE_INTEGER q0_, q1_, fq_; QueryPerformanceFrequency(&fq_); QueryPerformanceCounter(&q0_); bool r_ = submit(VK_NULL_HANDLE); QueryPerformanceCounter(&q1_); fprintf(stderr, "[gpu] vector image %ux%u, %u ops: GPU wait %.1f ms\n", w, h, nops, (q1_.QuadPart - q0_.QuadPart) * 1000.0 / fq_.QuadPart); return r_; }
    return sync_env ? submit(VK_NULL_HANDLE) : submit_async();
}

/* ---- 2D canvases (TG_CANVAS) ----------------------------------------------------------- */
/* What browser/canvas2d.c did on the CPU, pass by pass (shaders/can.frag): a
 * drawing operation's source image made in a float image (coverage in the
 * paint), its filter and shadow, then composited onto the target (a canvas's
 * bitmap, straight RGBA bytes) with the operator inside the clip.  The
 * arithmetic is canvas2d.c's, its rounding the bitmap's. */

static VkDescriptorSetLayout g_l4;
static VkPipelineLayout g_can_layout;
static VkPipeline g_can_f, g_can_8;
static VkDescriptorPool g_can_dpool;
static Buf g_can_ops, g_can_tab;
static FxImg g_can_img[5];   /* (S, T: the source and its ping-pong; SH, SH2: a shadow's; DST: the target as it was) */
#define CS (&g_can_img[0])
#define CT (&g_can_img[1])
#define CSH (&g_can_img[2])
#define CSH2 (&g_can_img[3])
#define CDST (&g_can_img[4])
typedef struct CanPush { int32_t op, mode, a, b, c, d; float f0, f1, f2, f3; } CanPush;
enum { CM_SRC, CM_PRE, CM_BLUR, CM_MATRIX, CM_TRANSFER, CM_QUANT, CM_SHADOW, CM_OVER, CM_COMPOSITE, CM_CLEAR, CM_CLIP,
       CM_PUT, CM_COPY, CM_ZERO, CM_TWIN, CM_SCALE };
#define CAN_SETS 1024
static uint32_t g_can_nsets;
static VkDescriptorSet g_can_s0;
static VkDeviceSize g_can_ob, g_can_tb;
static const uint32_t g_canf_spv[] =
#include "can.frag.inc"
;

/* (the canvas executor's own begin and submit: whether a command buffer records, so a scratch image
 * remade mid-op first runs what is recorded) */
static bool g_can_rec;
static bool can_begin(void) { g_can_rec = begin(); return g_can_rec; }
static bool can_submit(void) { g_can_rec = false; return submit(VK_NULL_HANDLE); }
static bool can_chunk(bool first);
static FxImg *can_img_make(FxImg *f, VkFormat fmt, bool eight, uint32_t w, uint32_t h);

static bool can_setup(void) {
    VkDescriptorSetLayoutBinding b[4];
    memset(b, 0, sizeof(b));
    for (int i = 0; i < 4; i++) {
        b[i].binding = (uint32_t)i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    li.bindingCount = 4;
    li.pBindings = b;
    if (!ok(vkCreateDescriptorSetLayout(g_dev, &li, NULL, &g_l4), "descriptor set layout (canvas)")) return false;
    VkDescriptorSetLayout sets[2] = { g_l0, g_l4 };
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(CanPush) };
    VkPipelineLayoutCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pi.setLayoutCount = 2;
    pi.pSetLayouts = sets;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (!ok(vkCreatePipelineLayout(g_dev, &pi, NULL, &g_can_layout), "vkCreatePipelineLayout (canvas)")) return false;
    VkShaderModule vs = shader(g_fxv_spv, sizeof(g_fxv_spv)), fs = shader(g_canf_spv, sizeof(g_canf_spv));
    if (!vs || !fs) return false;
    g_can_f = pipeline_in(g_can_layout, vs, fs, false, g_rp_fx);
    g_can_8 = pipeline_in(g_can_layout, vs, fs, false, g_rp_vec8);
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 },
                                      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * CAN_SETS + 4 } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = CAN_SETS + 2;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    return g_can_f && g_can_8 && ok(vkCreateDescriptorPool(g_dev, &dp, NULL, &g_can_dpool), "descriptor pool (canvas)");
}

/* (a scratch image: float (the fx render pass's) or RGBA8 (eight), w x h, made again at another size) */
static FxImg *can_img(FxImg *f, bool eight, uint32_t w, uint32_t h) {
    VkFormat fmt = eight ? VEC_FMT8 : FX_FMT;
    if (f->img.img && f->img.w == w && f->img.h == h && f->img.fmt == fmt) return f;
    if (f->img.img && !f->img.fmt) return NULL;   /* (never: every scratch image here says its format) */
    /* (recording: what is recorded may use it; that run first, recording again after) */
    bool rec = g_can_rec;
    if (rec && !can_submit()) return NULL;
    FxImg *r = can_img_make(f, fmt, eight, w, h);
    if (rec && (!can_begin() || !can_chunk(true))) return NULL;
    return r;
}
static FxImg *can_img_make(FxImg *f, VkFormat fmt, bool eight, uint32_t w, uint32_t h) {
    if (f->img.img) {
        fence_settle();
        vkDeviceWaitIdle(g_dev);
        if (f->fb) vkDestroyFramebuffer(g_dev, f->fb, NULL);
        img_free(&f->img);
        memset(f, 0, sizeof(*f));
    }
    if (!img_new(&f->img, fmt, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return NULL;
    f->img.fmt = fmt;
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = eight ? g_rp_vec8 : g_rp_fx;
    fi.attachmentCount = 1;
    fi.pAttachments = &f->img.view;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (!ok(vkCreateFramebuffer(g_dev, &fi, NULL, &f->fb), "vkCreateFramebuffer (canvas)")) { img_free(&f->img); memset(f, 0, sizeof(*f)); return NULL; }
    return f;
}

/* (a canvas's target: an image's texture that is also drawn into) */
static GpuTexture *can_target(GpuTexture **slot, uint32_t w, uint32_t h, bool opaque) {
    GpuTexture *t = *slot;
    if (t && (!t->canvas || t->img.w != w || t->img.h != h)) { vk_texture_free(t); t = *slot = NULL; }
    if (!t) {
        t = (GpuTexture *)calloc(1, sizeof(*t));
        if (!t) return NULL;
        t->rgba = true;
        t->canvas = true;
        if (!img_new(&t->img, VEC_FMT8, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) { free(t); return NULL; }
        VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fi.renderPass = g_rp_vec8;
        fi.attachmentCount = 1;
        fi.pAttachments = &t->img.view;
        fi.width = w;
        fi.height = h;
        fi.layers = 1;
        if (!ok(vkCreateFramebuffer(g_dev, &fi, NULL, &t->fb), "vkCreateFramebuffer (canvas target)")) { img_free(&t->img); free(t); return NULL; }
        *slot = t;
    }
    t->opaque = opaque;
    return t;
}
static void can_clear(Img *i, bool opaque) {
    barrier(g_cb, i->img, &i->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue z;
    memset(&z, 0, sizeof(z));
    if (opaque) z.float32[3] = 1.0f;   /* (an opaque canvas: black) */
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(g_cb, i->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
}

typedef struct { int x0, y0, x1, y1; } CanBox;
static int can_pack(int x, int y) { return (x < 0 ? 0 : x > 65535 ? 65535 : x) | ((y < 0 ? 0 : y > 32767 ? 32767 : y) << 16); }

/* (a new chunk: the sets used up, what is recorded run, the pool reset) */
static bool can_chunk(bool first) {
    if (!first) {
        if (!can_submit() || !can_begin()) return false;
    }
    vkResetDescriptorPool(g_dev, g_can_dpool, 0);
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_can_dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_l0;
    if (vkAllocateDescriptorSets(g_dev, &ai, &g_can_s0) != VK_SUCCESS) return false;
    VkDescriptorBufferInfo bi[2] = { { g_can_ops.buf, 0, g_can_ob }, { g_can_tab.buf, 0, g_can_tb } };
    VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = g_can_s0;
    wr.descriptorCount = 2;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr.pBufferInfo = bi;
    vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
    g_can_nsets = 0;
    return true;
}

/* One pass: mode over op k, into out (its framebuffer fb, RGBA8 or float), inside scissor sc; its
 * region (packed), in0's origin, numbers; inputs in[0..3] (NULL: the stand-in). */
/* (the table past the op's own: scratch matrices and kernels a run adds, from g_can_tab0 on) */
static unsigned g_can_remakes;
static float *g_can_scr;
static uint32_t g_can_nscr, g_can_tab0;
static uint32_t can_scratch(const float *v, int n);
static bool can_pass(uint32_t k, int mode, CanBox reg, int ox, int oy, float f0, float f1, float f2, float f3, Img *const in[4],
                     Img *out, VkFramebuffer fb, bool eight, CanBox sc) {
    if (sc.x1 <= sc.x0 || sc.y1 <= sc.y0) return true;
    if (g_can_nsets >= CAN_SETS && !can_chunk(false)) return false;
    /* (a blur: its kernel as c2d_blur made it, in doubles, normalized, then floats: in the table, f2 its place) */
    if (mode == CM_BLUR && f0 > 0) {
        double sg = f0, kd[1025], sum = 0;
        int r = (int)ceil(sg * 3.0);
        if (r > 512) r = 512;
        for (int i = -r; i <= r; i++) { kd[i + r] = exp(-0.5 * i * i / (sg * sg)); sum += kd[i + r]; }
        float kf[1025];
        for (int i = 0; i <= 2 * r; i++) kf[i] = (float)(kd[i] / sum);
        uint32_t before = g_can_nscr, at = can_scratch(kf, 2 * r + 1);
        if (g_can_nscr != before) { f2 = (float)at; f3 = 1.0f; }
    }
    VkImageView v[4];
    for (int i = 0; i < 4; i++) {
        if (in[i] && in[i] != out) {
            barrier(g_cb, in[i]->img, &in[i]->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            v[i] = in[i]->view;
        } else v[i] = g_dummy_view;
    }
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_can_dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_l4;
    VkDescriptorSet s1;
    if (vkAllocateDescriptorSets(g_dev, &ai, &s1) != VK_SUCCESS) return false;
    g_can_nsets++;
    VkDescriptorImageInfo ii[4];
    for (int i = 0; i < 4; i++) ii[i] = (VkDescriptorImageInfo){ g_sampler, v[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = s1;
    wr.descriptorCount = 4;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = ii;
    vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
    barrier(g_cb, out->img, &out->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rb.renderPass = eight ? g_rp_vec8 : g_rp_fx;
    rb.framebuffer = fb;
    rb.renderArea.extent.width = out->w;
    rb.renderArea.extent.height = out->h;
    vkCmdBeginRenderPass(g_cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, eight ? g_can_8 : g_can_f);
    VkDescriptorSet sets[2] = { g_can_s0, s1 };
    vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_can_layout, 0, 2, sets, 0, NULL);
    CanPush pu = { (int32_t)k, mode, can_pack(reg.x0, reg.y0), can_pack(reg.x1, reg.y1), ox, oy, f0, f1, f2, f3 };
    vkCmdPushConstants(g_cb, g_can_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pu), &pu);
    VkViewport vp = { 0, 0, (float)out->w, (float)out->h, 0, 1 };
    if (sc.x0 < 0) sc.x0 = 0;
    if (sc.y0 < 0) sc.y0 = 0;
    if (sc.x1 > (int)out->w) sc.x1 = (int)out->w;
    if (sc.y1 > (int)out->h) sc.y1 = (int)out->h;
    VkRect2D r = { { sc.x0, sc.y0 }, { (uint32_t)(sc.x1 > sc.x0 ? sc.x1 - sc.x0 : 0), (uint32_t)(sc.y1 > sc.y0 ? sc.y1 - sc.y0 : 0) } };
    vkCmdSetViewport(g_cb, 0, 1, &vp);
    vkCmdSetScissor(g_cb, 0, 1, &r);
    if (r.extent.width && r.extent.height) vkCmdDraw(g_cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(g_cb);
    return true;
}
static CanBox can_all(const Img *i) { CanBox b = { 0, 0, (int)i->w, (int)i->h }; return b; }

/* (the region of src copied into dst at the same place) */
static void can_copy(Img *src, Img *dst, CanBox r) {
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > (int)src->w) r.x1 = (int)src->w;
    if (r.y1 > (int)src->h) r.y1 = (int)src->h;
    if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
    barrier(g_cb, src->img, &src->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(g_cb, dst->img, &dst->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy c;
    memset(&c, 0, sizeof(c));
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.srcOffset.x = c.dstOffset.x = r.x0;
    c.srcOffset.y = c.dstOffset.y = r.y0;
    c.extent.width = (uint32_t)(r.x1 - r.x0);
    c.extent.height = (uint32_t)(r.y1 - r.y0);
    c.extent.depth = 1;
    vkCmdCopyImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}

/* src (a float image, its pixel (0, 0) at (ox, oy); transparent past sreg) by op onto target t over region,
 * inside clip (c2d_composite) */
static bool can_composite(uint32_t k, GpuTexture *t, Img *src, int ox, int oy, CanBox sreg, int op, GpuTexture *clip, CanBox region) {
    if (!can_img(CDST, true, t->img.w, t->img.h)) return false;
    can_copy(&t->img, &CDST->img, region);
    Img *in[4] = { src, &CDST->img, clip ? &clip->img : NULL, NULL };
    return can_pass(k, CM_COMPOSITE, sreg, ox, oy, (float)op, clip ? 1.0f : 0.0f, t->opaque ? 1.0f : 0.0f, 0, in, &t->img, t->fb, true, region);
}

static bool can_unbounded(int op) { return op == 1 || op == 2 || op == 5 || op == 7 || op == 9; }

/* (how far a filter list reaches: c2d_filter_reach) */
static int can_reach(const float *f, int n) {
    int i = 0, reach = 0;
    while (i + 2 <= n) {
        int kd = (int)f[i], c = (int)f[i + 1];
        if (c < 0 || i + 2 + c > n) break;
        const float *v = f + i + 2;
        if (kd == 1 && c >= 1) reach += (int)ceil(v[0] * 3) + 1;
        if (kd == 12 && c >= 2) reach += (int)ceil(fmax(v[0], v[1]) * 3) + 1;
        if (kd == 10 && c >= 3) reach += (int)ceil(fabs(v[0]) + fabs(v[1]) + fmax(v[2], c >= 8 ? v[3] : 0) * 3) + 1;
        i += 2 + c;
    }
    return reach > 4096 ? 4096 : reach;
}
static int can_sharp(const float *f, int n) {
    for (int j = 0; j + 2 <= n; j += 2 + (int)f[j + 1]) {
        int kd = (int)f[j], c = (int)f[j + 1];
        if (c < 0 || j + 2 + c > n) break;
        if ((kd == 1 && c >= 1 && f[j + 2] > 0) || (kd == 12 && c >= 2 && (f[j + 2] > 0 || f[j + 3] > 0)) ||
            (kd == 10 && c >= 3 && (f[j + 4] > 0 || (c >= 8 && f[j + 5] > 0))))
            return 0;
    }
    return 1;
}
/* (a filter function's color matrix: c2d_func_matrix) */
static void can_func_matrix(int kind, double v, float *m) {
    memset(m, 0, sizeof(float) * 20);
    m[0] = m[6] = m[12] = m[18] = 1;
    float s = (float)v;
    switch (kind) {
    case 2: m[0] = m[6] = m[12] = s; break;
    case 3: m[0] = m[6] = m[12] = s; m[4] = m[9] = m[14] = 0.5f - 0.5f * s; break;
    case 4: { if (s > 1) s = 1; float a = 1 - s;
        m[0] = 0.2126f + 0.7874f * a; m[1] = 0.7152f - 0.7152f * a; m[2] = 0.0722f - 0.0722f * a;
        m[5] = 0.2126f - 0.2126f * a; m[6] = 0.7152f + 0.2848f * a; m[7] = 0.0722f - 0.0722f * a;
        m[10] = 0.2126f - 0.2126f * a; m[11] = 0.7152f - 0.7152f * a; m[12] = 0.0722f + 0.9278f * a; break; }
    case 5: { double r = v * M_PI / 180; float c = (float)cos(r), n = (float)sin(r);
        m[0] = 0.213f + c * 0.787f - n * 0.213f; m[1] = 0.715f - c * 0.715f - n * 0.715f; m[2] = 0.072f - c * 0.072f + n * 0.928f;
        m[5] = 0.213f - c * 0.213f + n * 0.143f; m[6] = 0.715f + c * 0.285f + n * 0.140f; m[7] = 0.072f - c * 0.072f - n * 0.283f;
        m[10] = 0.213f - c * 0.213f - n * 0.787f; m[11] = 0.715f - c * 0.715f + n * 0.715f; m[12] = 0.072f + c * 0.928f + n * 0.072f; break; }
    case 6: { if (s > 1) s = 1; m[0] = m[6] = m[12] = 1 - 2 * s; m[4] = m[9] = m[14] = s; break; }
    case 7: { if (s > 1) s = 1; m[18] = s; break; }
    case 8: m[0] = 0.213f + 0.787f * s; m[1] = 0.715f - 0.715f * s; m[2] = 0.072f - 0.072f * s;
        m[5] = 0.213f - 0.213f * s; m[6] = 0.715f + 0.285f * s; m[7] = 0.072f - 0.072f * s;
        m[10] = 0.213f - 0.213f * s; m[11] = 0.715f - 0.715f * s; m[12] = 0.072f + 0.928f * s; break;
    case 9: { if (s > 1) s = 1; float a = 1 - s;
        m[0] = 0.393f + 0.607f * a; m[1] = 0.769f - 0.769f * a; m[2] = 0.189f - 0.189f * a;
        m[5] = 0.349f - 0.349f * a; m[6] = 0.686f + 0.314f * a; m[7] = 0.168f - 0.168f * a;
        m[10] = 0.272f - 0.272f * a; m[11] = 0.534f - 0.534f * a; m[12] = 0.131f + 0.869f * a; break; }
    }
}

/* (the scratch part of the table: matrices worked out here) */
static uint32_t can_scratch(const float *v, int n) {
    if (g_can_nscr + (uint32_t)n > 65536) return 0;
    memcpy(g_can_scr + g_can_nscr, v, (size_t)n * sizeof(float));
    uint32_t at = g_can_tab0 + g_can_nscr;
    g_can_nscr += (uint32_t)n;
    return at;
}

/* (S <-> T) */
static void can_swap(void) { FxImg t = *CS; *CS = *CT; *CT = t; }

/* The filter list (from the table at fo, n floats) over S inside region r (c2d_filter_apply). */
static bool can_filter(uint32_t k, uint32_t fo, int n, const float *f, CanBox r, bool layer) {
    (void)layer;
    int qt = can_sharp(f, n);
    int i = 0;
    CanBox all = can_all(&CS->img);
    while (i + 2 <= n) {
        int kd = (int)f[i], c = (int)f[i + 1];
        if (c < 0 || i + 2 + c > n) break;
        const float *v = f + i + 2;
        uint32_t vo = fo + (uint32_t)i + 2;
        Img *in1[4] = { &CS->img, NULL, NULL, NULL };
        if ((kd == 1 && c >= 1) || (kd == 12 && c >= 2)) {
            float sx = v[0], sy = kd == 12 ? v[1] : v[0];
            if (sx > 0) { if (!can_pass(k, CM_BLUR, r, 0, 0, sx, 0, 0, 0, in1, &CT->img, CT->fb, false, all)) return false; can_swap(); in1[0] = &CS->img; }
            if (sy > 0) { if (!can_pass(k, CM_BLUR, r, 0, 0, sy, 1, 0, 0, in1, &CT->img, CT->fb, false, all)) return false; can_swap(); }
        } else if ((kd >= 2 && kd <= 9 && c >= 1) || (kd == 11 && c >= 20)) {
            float m[20];
            uint32_t mo;
            if (kd == 11) mo = vo;
            else { can_func_matrix(kd, v[0], m); mo = can_scratch(m, 20); }
            if (!can_pass(k, CM_MATRIX, r, 0, 0, (float)mo, 0, 0, 0, in1, &CT->img, CT->fb, false, all)) return false;
            can_swap();
        } else if (kd == 13) {
            if (!can_pass(k, CM_TRANSFER, r, 0, 0, (float)vo, (float)c, 0, 0, in1, &CT->img, CT->fb, false, all)) return false;
            can_swap();
        } else if (kd == 10 && c >= 7) {
            /* (a drop shadow: the alpha moved, in its color, blurred, under) */
            uint32_t co = c >= 8 ? vo + 4 : vo + 3;
            float bsx = v[2], bsy = c >= 8 ? v[3] : v[2];
            if (!can_img(CSH, false, CS->img.w, CS->img.h) || !can_img(CSH2, false, CS->img.w, CS->img.h)) return false;
            if (!can_pass(k, CM_SHADOW, r, 0, 0, (float)lround(v[0]), (float)lround(v[1]), (float)co, 0, in1, &CSH->img, CSH->fb, false, all)) return false;
            Img *ish[4] = { &CSH->img, NULL, NULL, NULL };
            if (bsx > 0) {
                if (!can_pass(k, CM_BLUR, r, 0, 0, bsx, 0, 0, 0, ish, &CSH2->img, CSH2->fb, false, all)) return false;
                FxImg t = *CSH; *CSH = *CSH2; *CSH2 = t;
                ish[0] = &CSH->img;
            }
            if (bsy > 0) {
                if (!can_pass(k, CM_BLUR, r, 0, 0, bsy, 1, 0, 0, ish, &CSH2->img, CSH2->fb, false, all)) return false;
                FxImg t = *CSH; *CSH = *CSH2; *CSH2 = t;
            }
            Img *io[4] = { &CS->img, &CSH->img, NULL, NULL };
            if (!can_pass(k, CM_OVER, r, 0, 0, 0, 0, 0, 0, io, &CT->img, CT->fb, false, all)) return false;
            can_swap();
        }
        i += 2 + c;
    }
    if (n > 0) {
        Img *in1[4] = { &CS->img, NULL, NULL, NULL };
        if (!can_pass(k, CM_QUANT, all, 0, 0, qt ? 1.0f : 0.0f, 0, 0, 0, in1, &CT->img, CT->fb, false, all)) return false;
        can_swap();
    }
    return true;
}

/* c2d_finish: S (made: the source over b, or a layer's) through the filter, its shadow and onto t. */
static bool can_finish(uint32_t k, const TgCanOp *o, GpuTexture *t, GpuTexture *clip, CanBox b, CanBox sb, const float *tab, bool part_shadow,
                       bool part_shape, bool filtered) {
    (void)b;
    int op = (int)o->op_;
    const float *f = tab + o->filt_off;
    int nf = filtered ? (int)o->filt_n : 0;
    bool shadow = o->sh[3] > 0 && (o->sh[4] != 0 || o->sh[5] != 0 || o->sh[6] > 0 || part_shadow);
    if (part_shape) shadow = false;
    CanBox all = can_all(&t->img);
    /* (one sharp drop shadow of a color, drawn over: the shadow first, then the shape, each stored) */
    bool split_ds = false;
    if (nf >= 9 && (int)f[0] == 10 && (int)f[1] + 2 == nf && (int)f[1] >= 7 && f[4] == 0.0f && ((int)f[1] < 8 || f[5] == 0.0f) &&
        op == 0 && !shadow && !part_shadow && !part_shape && o->op == TG_CAN_FILL && o->paint == 0) {
        uint32_t co = (int)f[1] >= 8 ? o->filt_off + 6 : o->filt_off + 5;
        if (!can_img(CSH, false, t->img.w, t->img.h)) return false;
        Img *in1[4] = { &CS->img, NULL, NULL, NULL };
        if (!can_pass(k, CM_SHADOW, sb, 0, 0, (float)lround(f[2]), (float)lround(f[3]), (float)co, 0, in1, &CSH->img, CSH->fb, false, all)) return false;
        if (!can_composite(k, t, &CSH->img, 0, 0, sb, op, clip, can_unbounded(op) ? all : sb)) return false;
        split_ds = true;
    }
    if (nf && !split_ds && !can_filter(k, o->filt_off, nf, f, sb, false)) return false;
    if (shadow) {
        double sg = o->sh[6] / 2;
        int sox = (int)lround(o->sh[4]), soy = (int)lround(o->sh[5]), pad = (int)ceil(sg * 3) + 2;
        CanBox hb = { sb.x0 + sox - pad, sb.y0 + soy - pad, sb.x1 + sox + pad, sb.y1 + soy + pad };
        int hw = hb.x1 - hb.x0, hh = hb.y1 - hb.y0;
        if (hw > 0 && hh > 0 && hw <= 16384 && hh <= 16384) {
            if (!can_img(CSH, false, (uint32_t)hw, (uint32_t)hh) || !can_img(CSH2, false, (uint32_t)hw, (uint32_t)hh)) return false;
            CanBox hall = { 0, 0, hw, hh };
            Img *in1[4] = { &CS->img, NULL, NULL, NULL };
            /* (in the shadow's image, pixel p is the target's p + hb's corner) */
            if (!can_pass(k, CM_SHADOW, hall, -hb.x0, -hb.y0, (float)sox, (float)soy, -1.0f, 0, in1, &CSH->img, CSH->fb, false, hall)) return false;
            if (sg > 0) {
                Img *ish[4] = { &CSH->img, NULL, NULL, NULL };
                if (!can_pass(k, CM_BLUR, hall, 0, 0, (float)sg, 0, 0, 0, ish, &CSH2->img, CSH2->fb, false, hall)) return false;
                Img *ish2[4] = { &CSH2->img, NULL, NULL, NULL };
                if (!can_pass(k, CM_BLUR, hall, 0, 0, (float)sg, 1, 0, 0, ish2, &CSH->img, CSH->fb, false, hall)) return false;
            }
            CanBox cb = hb;
            if (cb.x0 < 0) cb.x0 = 0;
            if (cb.y0 < 0) cb.y0 = 0;
            if (cb.x1 > (int)t->img.w) cb.x1 = (int)t->img.w;
            if (cb.y1 > (int)t->img.h) cb.y1 = (int)t->img.h;
            if (cb.x1 > cb.x0 && cb.y1 > cb.y0 &&
                !can_composite(k, t, &CSH->img, hb.x0, hb.y0, cb, op, clip, can_unbounded(op) ? all : cb)) return false;
        }
    }
    if (part_shadow) return true;
    return can_composite(k, t, &CS->img, 0, 0, sb, op, clip, can_unbounded(op) ? all : sb);
}

static void vk_texture_size(const GpuTexture *t, uint32_t *w, uint32_t *h) {
    *w = t ? t->img.w : 0;
    *h = t ? t->img.h : 0;
}
static GpuTexture *can_get(GpuTexture **targets, uint32_t id) { return id < TG_CAN_MAX_TARGETS ? targets[id] : NULL; }

static bool vk_canvas_run(const TgCanOp *ops_in, uint32_t nops, const float *tab, uint32_t ntab, const uint8_t *bytes, uint32_t nbytes,
                          GpuTexture **targets, GpuTexture *const *images) {
    if (!nops || nops > TG_CAN_MAX_OPS || ntab > TG_CAN_MAX_TAB) return true;
    fence_settle();   /* (the ops and table buffers: the last run, not waited for, may still read them) */
    g_can_rec = false;
    g_can_ob = (VkDeviceSize)nops * sizeof(TgCanOp);
    g_can_tab0 = ntab;
    g_can_tb = (VkDeviceSize)(ntab + 65536) * sizeof(float);
    if (!buf_need(&g_can_ops, g_can_ob, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !buf_need(&g_can_tab, g_can_tb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        return false;
    TgCanOp *ops = (TgCanOp *)g_can_ops.map;
    memcpy(ops, ops_in, (size_t)g_can_ob);
    if (ntab) memcpy(g_can_tab.map, tab, (size_t)ntab * sizeof(float));
    g_can_scr = (float *)g_can_tab.map + ntab;
    g_can_nscr = 0;
    /* (sizes the scratch images need first: no images made while a command buffer records) */
    for (uint32_t k = 0; k < nops; k++) {
        TgCanOp *o = &ops[k];
        for (int i = 0; i < 4; i++) if (!isfinite(o->col[i])) o->col[i] = 0;
        for (int i = 0; i < 6; i++) { if (!isfinite(o->inv[i])) o->inv[i] = 0; if (!isfinite(o->g[i])) o->g[i] = 0; }
        for (int i = 0; i < 7; i++) if (!isfinite(o->sh[i])) o->sh[i] = 0;
        if (!isfinite(o->alpha)) o->alpha = 0;
        if (o->sh[6] < 0 || o->sh[6] > 2000) o->sh[6] = o->sh[6] < 0 ? 0 : 2000;
    }
    if (!can_begin()) return false;
    if (!can_chunk(true)) { can_submit(); return false; }
    static int can_log = -1;
    if (can_log < 0) can_log = getenv("CYBER_CAN_LOG") ? atoi(getenv("CYBER_CAN_LOG")) : 0;
    uint32_t nfill_ = 0;
    g_can_remakes = 0;
    double ct0_ = vk_qpc_ms(), cw0_ = g_vk_wait_ms;
    for (uint32_t k = 0; k < nops; k++) {
        TgCanOp *o = &ops[k];
        if (o->op == TG_CAN_FILL) { nfill_++; if (can_log > 1) fprintf(stderr, "[gpu]   fill %u: box %dx%d, %u segs, %u glyphs, paint %u, op %u, filt %u, sh %.0f, clip %d, alpha %.2f\n", k, o->box[2]-o->box[0], o->box[3]-o->box[1], o->seg_n, o->grp_n, o->paint, o->op_, o->filt_n, o->sh[3], o->clip != TG_CAN_NONE, o->alpha); }
        GpuTexture *t = can_get(targets, o->target);
        GpuTexture *clip = o->clip != TG_CAN_NONE ? can_get(targets, o->clip) : NULL;
        if (o->op == TG_CAN_RESET) {
            if (o->target >= TG_CAN_MAX_TARGETS || !o->w || !o->h || o->w > 16384 || o->h > 16384 || (uint64_t)o->w * o->h > (64u << 20)) continue;
            /* (made outside the command buffer: what is recorded so far run first) */
            if (!targets[o->target] || targets[o->target]->img.w != o->w || targets[o->target]->img.h != o->h) {
                if (!can_submit()) return false;
                t = can_target(&targets[o->target], o->w, o->h, (o->flags & TG_CAN_OPAQUE) != 0);
                if (!can_begin() || !can_chunk(true)) return false;
            } else t = can_target(&targets[o->target], o->w, o->h, (o->flags & TG_CAN_OPAQUE) != 0);
            if (t) can_clear(&t->img, t->opaque);
            continue;
        }
        if (o->op == TG_CAN_FREE) {
            if (o->target < TG_CAN_MAX_TARGETS && targets[o->target]) {
                if (!can_submit()) return false;
                vk_texture_free(targets[o->target]);
                targets[o->target] = NULL;
                if (!can_begin() || !can_chunk(true)) return false;
            }
            continue;
        }
        if (!t || !t->canvas) continue;
        uint32_t W = t->img.w, H = t->img.h;
        CanBox all = { 0, 0, (int)W, (int)H };
        CanBox b = { o->box[0], o->box[1], o->box[2], o->box[3] };
        if (b.x0 < 0) b.x0 = 0;
        if (b.y0 < 0) b.y0 = 0;
        if (b.x1 > (int)W) b.x1 = (int)W;
        if (b.y1 > (int)H) b.y1 = (int)H;
        /* (scratch images the size of this target: made outside the command buffer) */
        bool need = !CS->img.img || CS->img.w != W || CS->img.h != H || !CT->img.img || CT->img.w != W || CT->img.h != H ||
                    !CDST->img.img || CDST->img.w != W || CDST->img.h != H;
        if (need) {
            g_can_remakes++;
            if (!can_submit()) return false;
            if (!can_img(CS, false, W, H) || !can_img(CT, false, W, H) || !can_img(CDST, true, W, H)) return false;
            if (!can_begin() || !can_chunk(true)) return false;
        }
        if (clip && (clip->img.w != W || clip->img.h != H)) clip = NULL;
        if (o->op == TG_CAN_FILL) {
            int reach = o->filt_n ? can_reach(tab + o->filt_off, (int)o->filt_n) : 0;
            CanBox sb = { b.x0 - reach, b.y0 - reach, b.x1 + reach, b.y1 + reach };
            if (sb.x0 < 0) sb.x0 = 0;
            if (sb.y0 < 0) sb.y0 = 0;
            if (sb.x1 > (int)W) sb.x1 = (int)W;
            if (sb.y1 > (int)H) sb.y1 = (int)H;
            if (sb.x1 <= sb.x0 || sb.y1 <= sb.y0) {
                /* (nothing covered: an unbounded operator still clears) */
                if (can_unbounded((int)o->op_)) {
                    Img *in[4] = { NULL, NULL, NULL, NULL };
                    if (!can_pass(k, CM_ZERO, all, 0, 0, 0, 0, 0, 0, in, &CS->img, CS->fb, false, all)) return false;
                    CanBox z = { 0, 0, 0, 0 };
                    if (!can_composite(k, t, &CS->img, 0, 0, z, (int)o->op_, clip, all)) return false;
                }
                continue;
            }
            /* (the paint's image: an image of the tab's, or a canvas's target) */
            Img *pimg = NULL;
            if (o->paint == 4) {
                GpuTexture *pt = o->src < TG_CAN_MAX_TARGETS ? targets[o->src] : NULL;
                if (!pt && o->src < GPU_MAX_IMAGES) pt = images[o->src];
                if (!pt || !pt->rgba) continue;
                pimg = &pt->img;
            }
            Img *in[4] = { NULL, pimg, NULL, NULL };
            /* (with no filter or shadow only the box is read from CS (composite reads it inside sb): drawn there,
             * not over the whole target -- a line of Docs' text drew its 816x1056 canvas each) */
            static int full_src = -1;
            if (full_src < 0) full_src = getenv("CYBER_CAN_FULL_SRC") != NULL;
            bool plain = !full_src && !o->filt_n && o->sh[3] <= 0 && !(o->flags & (TG_CAN_PART_SHADOW | TG_CAN_PART_SHAPE));
            if (!can_pass(k, CM_SRC, all, 0, 0, 0, 0, 0, 0, in, &CS->img, CS->fb, false, plain ? sb : all)) return false;
            if (!can_finish(k, o, t, clip, b, sb, tab, (o->flags & TG_CAN_PART_SHADOW) != 0, (o->flags & TG_CAN_PART_SHAPE) != 0, true)) return false;
        } else if (o->op == TG_CAN_CLIP) {
            GpuTexture *in_clip = clip;
            if (o->out >= TG_CAN_MAX_TARGETS || o->out == o->target || o->out == o->clip) continue;
            if (!targets[o->out] || targets[o->out]->img.w != W || targets[o->out]->img.h != H) {
                if (!can_submit()) return false;
                if (!can_target(&targets[o->out], W, H, false)) return false;
                if (!can_begin() || !can_chunk(true)) return false;
            }
            GpuTexture *oc = targets[o->out];
            Img *in[4] = { NULL, NULL, in_clip ? &in_clip->img : NULL, NULL };
            if (!can_pass(k, CM_CLIP, b, 0, 0, b.x1 > b.x0 && b.y1 > b.y0 ? 1.0f : 0.0f, in_clip ? 1.0f : 0.0f, 0, 0, in, &oc->img, oc->fb, true, can_all(&oc->img)))
                return false;
        } else if (o->op == TG_CAN_CLEAR) {
            if (b.x1 <= b.x0 || b.y1 <= b.y0) continue;
            can_copy(&t->img, &CDST->img, b);
            Img *in[4] = { NULL, &CDST->img, clip ? &clip->img : NULL, NULL };
            if (!can_pass(k, CM_CLEAR, b, 0, 0, 0, clip ? 1.0f : 0.0f, t->opaque ? 1.0f : 0.0f, 0, in, &t->img, t->fb, true, b)) return false;
        } else if (o->op == TG_CAN_PUT) {
            uint32_t iw = o->w, ih = o->h;
            if (!iw || !ih || iw > 16384 || ih > 16384 || o->byte_off > nbytes || (uint64_t)iw * ih * 4 > nbytes - o->byte_off) continue;
            /* (its pixels a texture of their own: made, filled, outside the command buffer) */
            if (!can_submit()) return false;
            GpuTexture *pi = vk_texture_new(true, iw, ih);
            if (pi) vk_texture_update(pi, 0, ih, bytes + o->byte_off);
            if (!can_begin() || !can_chunk(true)) { vk_texture_free(pi); return false; }
            if (!pi) continue;
            CanBox r = { (int)o->dx + o->box[0], (int)o->dy + o->box[1], (int)o->dx + o->box[2], (int)o->dy + o->box[3] };
            can_copy(&t->img, &CDST->img, all);
            Img *in[4] = { &pi->img, &CDST->img, NULL, NULL };
            bool okp = can_pass(k, CM_PUT, all, 0, 0, 0, 0, t->opaque ? 1.0f : 0.0f, 0, in, &t->img, t->fb, true, r);
            if (!can_submit()) { vk_texture_free(pi); return false; }
            vk_texture_free(pi);
            if (!okp || !can_begin() || !can_chunk(true)) return false;
        } else if (o->op == TG_CAN_COPY) {
            GpuTexture *st = o->src < TG_CAN_MAX_TARGETS ? targets[o->src] : NULL;
            if (!st && o->src < GPU_MAX_IMAGES) st = images[o->src];
            if (!st || !st->rgba || !o->w || !o->h || o->w > 16384 || o->h > 16384) continue;
            /* (src may be the target itself: its pixels kept aside first) */
            if (!can_submit()) return false;
            FxImg *keep = NULL;
            if (st == t) {
                if (!can_img(CDST, true, st->img.w, st->img.h)) return false;
                keep = CDST;
            }
            if (!can_begin() || !can_chunk(true)) return false;
            if (keep) can_copy(&st->img, &keep->img, can_all(&st->img));
            if (!can_submit()) return false;
            if (!can_target(&targets[o->target], o->w, o->h, false)) return false;
            t = targets[o->target];
            if (!can_begin() || !can_chunk(true)) return false;
            Img *in[4] = { keep ? &keep->img : &st->img, NULL, NULL, NULL };
            if (!can_pass(k, CM_COPY, can_all(&t->img), 0, 0, 0, 0, 0, 0, in, &t->img, t->fb, true, can_all(&t->img))) return false;
        } else if (o->op == TG_CAN_LAYER_END) {
            GpuTexture *L = o->src < TG_CAN_MAX_TARGETS ? targets[o->src] : NULL;
            if (!L || (o->flags & TG_CAN_DISCARD)) continue;
            uint32_t LW = L->img.w, LH = L->img.h;
            /* (the layer's own float images: its size, with its margin) */
            if (!can_submit()) return false;
            if (!can_img(CS, false, LW, LH) || !can_img(CT, false, LW, LH)) return false;
            if (!can_begin() || !can_chunk(true)) return false;
            float la = o->alpha < 0 ? 0 : o->alpha > 1 ? 1 : o->alpha;
            bool own = (o->flags & TG_CAN_OWN_FILTER) != 0;
            Img *in[4] = { &L->img, NULL, NULL, NULL };
            CanBox lall = { 0, 0, (int)LW, (int)LH };
            if (!can_pass(k, CM_PRE, lall, 0, 0, la < 1 && !own ? la : 1.0f, 0, 0, 0, in, &CS->img, CS->fb, false, lall)) return false;
            int nf = (int)o->filt_n;
            const float *f = tab + o->filt_off;
            int k1 = own && o->nown >= 0 && (int)o->nown < nf ? (int)o->nown : nf;
            GpuTexture *tw = (o->flags & TG_CAN_TWIN) && o->src2 < TG_CAN_MAX_TARGETS ? targets[o->src2] : NULL;
            if (tw && nf >= 9) {
                int c = (int)f[1];
                uint32_t co = c >= 8 ? o->filt_off + 6 : o->filt_off + 5;
                const float *cv = tab + co;
                Img *it[4] = { &CS->img, &tw->img, NULL, NULL };
                if (!can_pass(k, CM_TWIN, lall, (int)(co + 3), 0, la < 1 && !own ? la : 1.0f, cv[0], cv[1], cv[2], it, &CT->img, CT->fb, false, lall)) return false;
                can_swap();
                Img *iq[4] = { &CS->img, NULL, NULL, NULL };
                if (!can_pass(k, CM_QUANT, lall, 0, 0, 0, 0, 0, 0, iq, &CT->img, CT->fb, false, lall)) return false;
                can_swap();
                k1 = 0;
                nf = 0;
            }
            if (k1 && !can_filter(k, o->filt_off, k1, f, lall, true)) return false;
            if (la < 1 && own) {
                Img *is[4] = { &CS->img, NULL, NULL, NULL };
                if (!can_pass(k, CM_SCALE, lall, 0, 0, la, 0, 0, 0, is, &CT->img, CT->fb, false, lall)) return false;
                can_swap();
            }
            if (k1 < nf && !can_filter(k, o->filt_off + (uint32_t)k1, nf - k1, f + k1, lall, true)) return false;
            /* (cut to the bitmap under it: the layer's pixel (mx, my) is its (0, 0)) */
            if (!can_submit()) return false;
            FxImg big = *CS;
            memset(CS, 0, sizeof(*CS));
            if (!can_img(CS, false, W, H) || !can_img(CT, false, W, H)) { *CT = big; return false; }
            if (!can_begin() || !can_chunk(true)) return false;
            Img *ib[4] = { &big.img, NULL, NULL, NULL };
            if (!can_pass(k, CM_SCALE, all, -(int)o->dx, -(int)o->dy, 1.0f, 0, 0, 0, ib, &CS->img, CS->fb, false, all)) return false;
            if (!can_finish(k, o, t, clip, all, all, tab, false, false, false)) return false;
            if (!can_submit()) return false;
            fence_settle();
            vkDeviceWaitIdle(g_dev);
            if (big.fb) vkDestroyFramebuffer(g_dev, big.fb, NULL);
            img_free(&big.img);
            if (!can_begin() || !can_chunk(true)) return false;
        }
    }
    /* not waited for (CYBER_CAN_SYNC=1: waited): the frames after draw the canvases in the queue order (Google
     * Docs' text canvas held the GPU process 28 ms ahead of its first frame) */
    static int sync_env = -1;
    if (sync_env < 0) { const char *e_ = getenv("CYBER_CAN_SYNC"); sync_env = e_ && e_[0] == '1'; }
    if (can_log) fprintf(stderr, "[gpu] canvas run: %u ops (%u fills), %u scratch remakes, %.1f ms, %.1f of it waiting\n", nops, nfill_, g_can_remakes, vk_qpc_ms() - ct0_, g_vk_wait_ms - cw0_);
    if (sync_env) return can_submit();
    g_can_rec = false;
    return submit_async();
}

#define VK_OVERLAYS_MAX 8
/* Rows [src_y, src_y + h) of t with the overlays on them, into *out (drawn
 * as images, each under its affine and at its opacity: the shader's
 * compositing flags); w 0: t's width. */
static bool vk_composite(GpuTarget **out, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov) {
    if (nov > VK_OVERLAYS_MAX) nov = VK_OVERLAYS_MAX;
    /* (the page and its layers made textures in the render's own commands,
     * only those not one already: a submit of their own here, waited for,
     * waited for all the queue had too, the last present's copy and the
     * tab's draws, 3 to 13 ms of a scroll's frames on electrek) */
    g_pre_n = 0;
    if (g_comp_sync < 0) g_comp_sync = getenv("CYBER_COMPOSITE_SYNC") ? 1 : 0;
    if (g_comp_sync) {
        if (!begin()) return false;
        barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        for (uint32_t k = 0; k < nov; k++) barrier(g_cb, ov[k].t->img.img, &ov[k].t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!submit(VK_NULL_HANDLE)) return false;
    } else {
        if (t->img.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { g_pre_img[g_pre_n] = &t->img; g_pre_n++; }
        for (uint32_t k = 0; k < nov; k++)
            if (ov[k].t->img.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { g_pre_img[g_pre_n] = &ov[k].t->img; g_pre_n++; }
    }
    GpuTexture tex[VK_OVERLAYS_MAX + 1];
    GpuTexture *imgs[VK_OVERLAYS_MAX + 1];
    memset(tex, 0, sizeof(tex));
    tex[0].img = t->img;
    tex[0].rgba = true;
    imgs[0] = &tex[0];
    DisplayListCmd cmds[1 + 3 * VK_OVERLAYS_MAX + 8 * VK_OVERLAYS_MAX];
    DisplayMask bfm[4 * VK_OVERLAYS_MAX];
    int nbfm = 0;
    memset(cmds, 0, sizeof(cmds));
    int n = 0;
    DisplayListCmd *c = &cmds[n++];
    c->type = DL_IMAGE;
    c->y = (float)-src_y;
    c->w = (float)t->img.w;
    c->h = (float)t->img.h;
    c->r = 1.0f;                /* (texel for pixel) */
    c->b = 1.0f;                /* (opaque) */
    c->a = 1.0f;
    c->u.image.u1 = c->u.image.v1 = 1.0f;
    c->u.image.image_handle = 0;
    for (uint32_t k = 0; k < nov; k++) {
        tex[k + 1].img = ov[k].t->img;
        tex[k + 1].rgba = true;
        imgs[k + 1] = &tex[k + 1];
        const float *f = ov[k].xf;
        bool ident = f[0] == 1.0f && f[1] == 0.0f && f[2] == 0.0f && f[3] == 1.0f && f[4] == 0.0f && f[5] == 0.0f;
        /* (its backdrop-filters: the page under each rect filtered, an empty group of
         * mask kind 10, the layer then over it; only where it is not moved) */
        for (uint32_t b = 0; ident && ov[k].alpha >= 1.0f && b < ov[k].nbf && b < 4; b++) {
            bfm[nbfm] = ov[k].bf[b];
            for (int e = 0; e < 2; e++) {
                c = &cmds[n++];
                c->type = e ? DL_MASK_END : DL_MASK_BEGIN;
                c->x = bfm[nbfm].x; c->y = bfm[nbfm].y; c->w = bfm[nbfm].w; c->h = bfm[nbfm].h;
                c->a = 1.0f;
                c->u.mask_index = nbfm;
            }
            nbfm++;
        }
        if (!ident) {
            c = &cmds[n++];
            c->type = DL_XFORM;
            memcpy(c->u.xf, f, 6 * sizeof(float));
        }
        c = &cmds[n++];
        c->type = DL_IMAGE;
        c->w = (float)ov[k].t->img.w;
        c->h = (float)ov[k].t->img.h;
        c->r = ov[k].smooth ? 0.0f : 1.0f;
        c->g = 1.0f;            /* (premultiplied) */
        c->a = ov[k].alpha;
        c->u.image.u1 = c->u.image.v1 = 1.0f;
        c->u.image.image_handle = (int)k + 1;
        if (!ident) {
            c = &cmds[n++];
            c->type = DL_XFORM;
            c->u.xf[0] = c->u.xf[3] = 1.0f;
        }
    }
    DisplayList dl;
    memset(&dl, 0, sizeof(dl));
    dl.cmds = cmds;
    dl.count = dl.capacity = n;
    dl.masks = bfm;
    dl.mask_count = dl.mask_capacity = nbfm;
    uint32_t cw = w ? w : t->img.w, ch = h ? h : t->img.h;
    if (cw > t->img.w) cw = t->img.w;
    bool r_ = vk_render(out, cw, ch, &dl, imgs, imgs);
    g_pre_n = 0;
    return r_;
}

/* (the same into a window-sized target of their own, presented) */
static bool vk_present_over(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov) {
    static GpuTarget *comp;
    if (!vk_composite(&comp, w, h, t, src_y, ov, nov)) return false;
    return vk_present(hwnd, w, h, comp, 0, NULL, 0);
}

static bool vk_present(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov) {
    {
        static int mem_log = -1;
        static uint64_t seen_h, seen_d;
        if (mem_log < 0) mem_log = getenv("CYBER_GPU_MEM_LOG") ? 1 : 0;
        if (mem_log && (g_mem_host != seen_h || g_mem_dev != seen_d)) {
            seen_h = g_mem_host; seen_d = g_mem_dev;
            fprintf(stderr, "[gpu-mem] host-visible %.1f MB in %u buffers (staging %.1f MB), device-local %.1f MB in %u images\n",
                    g_mem_host / 1048576.0, g_mem_host_n, g_staging.alloc / 1048576.0, g_mem_dev / 1048576.0, g_mem_dev_n);
        }
    }
    if (nov) return vk_present_over(hwnd, w, h, t, src_y, ov, nov);
    static int sync_env = -1;
    if (sync_env < 0) { const char *e_ = getenv("CYBER_PRESENT_SYNC"); sync_env = e_ && e_[0] == '1'; }
    /* (the last present's copy done: g_acquired and the command buffer free again; a frame later, mostly at once) */
    static int ptr_ = -1;
    if (ptr_ < 0) ptr_ = getenv("CYBER_TRACE_STEPS") ? 1 : 0;
    double pt0_ = ptr_ ? rt_now() : 0.0;
    /* (a window whose images the desktop compositor holds on to -- the display asleep or the screen locked: no
     * image comes back, and an acquire waited its whole timeout each frame, the process deaf to the rest the while
     * (the browser's animated UI presents all the time).  Such a window is left a second before it is tried again.) */
    enum { STALL_N = 16 };
    static struct { HWND h; double until; } stall_[STALL_N];
    double now_ = rt_now();
    for (int k = 0; k < STALL_N; k++)
        if (stall_[k].h == hwnd && now_ < stall_[k].until) return false;
    fence_settle();
    double pt1_ = ptr_ ? rt_now() : 0.0;
    for (int attempt = 0; attempt < 2; attempt++) {
        Chain *c = chain_make(hwnd);
        if (!c) return false;
        uint32_t idx = 0;
        double aq0_ = rt_now();
        VkResult r = vkAcquireNextImageKHR(g_dev, c->chain, 100000000ull, g_acquired, VK_NULL_HANDLE, &idx);
        double pt2_ = ptr_ ? rt_now() : 0.0;
        if (r == VK_TIMEOUT || r == VK_NOT_READY || rt_now() - aq0_ > 90.0) {
            int k_ = 0;
            for (int k = 0; k < STALL_N; k++) { if (stall_[k].h == hwnd) { k_ = k; break; } if (stall_[k].until < stall_[k_].until) k_ = k; }
            stall_[k_].h = hwnd;
            stall_[k_].until = rt_now() + 1000.0;
            if (r == VK_TIMEOUT || r == VK_NOT_READY) return false;
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { chain_free(c); continue; }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return ok(r, "vkAcquireNextImageKHR");
        if (!begin()) return false;
        VkImageLayout cl = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier(g_cb, c->img[idx], &cl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue white = { { 1.0f, 1.0f, 1.0f, 1.0f } };
        VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(g_cb, c->img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &all);
        /* Rows [src_y, src_y + window height) of the target; what lies
         * outside it stays white. */
        int64_t top = src_y < 0 ? 0 : src_y, bottom = (int64_t)src_y + c->h;
        if (bottom > t->img.h) bottom = t->img.h;
        uint32_t cw = t->img.w < c->w ? t->img.w : c->w;
        if (bottom > top && cw) {
            barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageCopy cp;
            memset(&cp, 0, sizeof(cp));
            cp.srcSubresource.aspectMask = cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            cp.srcSubresource.layerCount = cp.dstSubresource.layerCount = 1;
            cp.srcOffset.y = (int32_t)top;
            cp.dstOffset.y = (int32_t)(top - src_y);
            cp.extent.width = cw;
            cp.extent.height = (uint32_t)(bottom - top);
            cp.extent.depth = 1;
            vkCmdCopyImage(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->img[idx],
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        }
        barrier(g_cb, c->img[idx], &cl, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        /* (not waited for here: the present waits on the GPU for the copy, which waits for what the queue had before it,
         * the tab's draws among them; waited, the frame loop stood still while the GPU caught up) */
        VkSemaphore done = VK_NULL_HANDLE;
        if (!sync_env && idx < 8) {
            if (!c->done[idx]) {
                VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
                if (!ok(vkCreateSemaphore(g_dev, &sci, NULL, &c->done[idx]), "vkCreateSemaphore (present)")) c->done[idx] = VK_NULL_HANDLE;
            }
            done = c->done[idx];
        }
        if (done) {
            if (g_cb == g_main_cb) g_open = false;   /* (the batch, if open, submitted with it) */
            if (!ok(vkEndCommandBuffer(g_cb), "vkEndCommandBuffer")) return false;
            VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
            si.commandBufferCount = 1;
            si.pCommandBuffers = &g_cb;
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &g_acquired;
            si.pWaitDstStageMask = &stage;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &done;
            if (!ok(vkQueueSubmit(g_queue, 1, &si, g_fence), "vkQueueSubmit (present)")) return false;
            g_fence_pending = true;
        } else if (!submit(g_acquired)) return false;
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        if (done) { pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &done; }
        pi.swapchainCount = 1;
        pi.pSwapchains = &c->chain;
        pi.pImageIndices = &idx;
        VkPresentIdKHR pid = { VK_STRUCTURE_TYPE_PRESENT_ID_KHR };
        uint64_t id = c->present_id + 1;
        if (g_present_wait) {
            pid.swapchainCount = 1;
            pid.pPresentIds = &id;
            pi.pNext = &pid;
        }
        double pt3_ = ptr_ ? rt_now() : 0.0;
        r = vkQueuePresentKHR(g_queue, &pi);
        if (ptr_ && rt_now() - pt0_ > 3.0) fprintf(stderr, "[gpu] slow present: settle %.2f, acquire %.2f, copy %.2f, present %.2f ms\n", pt1_ - pt0_, pt2_ - pt1_, pt3_ - pt2_, rt_now() - pt3_);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { chain_free(c); continue; }
        if (g_present_wait && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) c->present_id = id;
        return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    }
    return false;
}

static bool vk_wait_presented(double timeout_ms) {
    if (!g_present_wait || !p_vkWaitForPresentKHR) return false;
    for (int i = 0; i < MAX_CHAINS; i++) {
        Chain *c = &g_chains[i];
        /* (the one before the last: two in flight at most, one shown while
         * the next waits, as a compositor's pipeline keeps them; waiting for
         * the last itself left a frame's whole way to the screen unused) */
        uint64_t want = c->present_id > 1 ? c->present_id - 1 : 0;
        if (!c->chain || !want || c->shown_id >= want) continue;
        VkResult r = p_vkWaitForPresentKHR(g_dev, c->chain, want, (uint64_t)(timeout_ms * 1e6));
        if (r == VK_SUCCESS) c->shown_id = want;
        else if (r != VK_TIMEOUT) return false;
    }
    return true;
}

static Buf g_readback;

static bool vk_readback(GpuTarget *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h, bool alpha) {
    VkDeviceSize bytes = (VkDeviceSize)t->img.w * t->img.h * 4;
    if (bytes > cap) return false;
    if (!buf_need(&g_readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT) || !begin()) return false;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = t->img.w;
    c.imageExtent.height = t->img.h;
    c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_readback.buf, 1, &c);
    if (!submit(VK_NULL_HANDLE)) return false;
    memcpy(out, g_readback.map, (size_t)bytes);
    for (size_t i = 3; i < (size_t)bytes && !alpha; i += 4) out[i] = 255;
    *w = t->img.w;
    *h = t->img.h;
    return true;
}

/* (an image's texture back: its level 0, straight) */
static bool vk_texture_read(GpuTexture *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h) {
    if (!t || !t->rgba) return false;
    VkDeviceSize bytes = (VkDeviceSize)t->img.w * t->img.h * 4;
    if (bytes > cap) return false;
    if (!buf_need(&g_readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT) || !begin()) return false;
    VkImageLayout keep = t->img.layout;
    barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = t->img.w;
    c.imageExtent.height = t->img.h;
    c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(g_cb, t->img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_readback.buf, 1, &c);
    if (keep == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) barrier(g_cb, t->img.img, &t->img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!submit(VK_NULL_HANDLE)) return false;
    memcpy(out, g_readback.map, (size_t)bytes);
    if (t->premul)
        /* (its colors over its alpha, to the nearest, as an image's are kept) */
        for (size_t i = 0; i < (size_t)bytes; i += 4) {
            unsigned a = out[i + 3];
            for (int k = 0; k < 3; k++) {
                unsigned v = a ? ((unsigned)out[i + k] * 255u + a / 2) / a : 0;
                out[i + k] = (uint8_t)(v > 255 ? 255 : v);
            }
        }
    *w = t->img.w;
    *h = t->img.h;
    return true;
}

/* ---- setting up ---------------------------------------------------------------------------- */

static VkShaderModule shader(const uint32_t *code, size_t bytes) {
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    ok(vkCreateShaderModule(g_dev, &ci, NULL, &m), "vkCreateShaderModule");
    return m;
}

static VkRenderPass render_pass(bool clear) {
    VkAttachmentDescription a;
    memset(&a, 0, sizeof(a));
    a.format = FMT;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof(sp));
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    ci.attachmentCount = 1;
    ci.pAttachments = &a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    ok(vkCreateRenderPass(g_dev, &ci, NULL, &rp), "vkCreateRenderPass");
    return rp;
}

static VkPipeline pipeline_in(VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, bool blend, VkRenderPass rp);
static VkPipeline pipeline(VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, bool blend) {
    return pipeline_in(layout, vs, fs, blend, g_rp_load);
}
static VkPipeline pipeline_in(VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, bool blend, VkRenderPass rp) {
    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof(st));
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba;
    memset(&ba, 0, sizeof(ba));
    ba.colorWriteMask = 0xf;
    if (blend) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &ds;
    ci.layout = layout;
    ci.renderPass = rp;
    VkPipeline p = VK_NULL_HANDLE;
    ok(vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &ci, NULL, &p), "vkCreateGraphicsPipelines");
    return p;
}

static VkDescriptorSetLayout set_layout(VkDescriptorType type, uint32_t n, VkShaderStageFlags stages) {
    VkDescriptorSetLayoutBinding b[8];
    memset(b, 0, sizeof(b));
    for (uint32_t i = 0; i < n; i++) {
        b[i].binding = i;
        b[i].descriptorType = type;
        b[i].descriptorCount = 1;
        b[i].stageFlags = stages;
    }
    VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    ci.bindingCount = n;
    ci.pBindings = b;
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    ok(vkCreateDescriptorSetLayout(g_dev, &ci, NULL, &l), "vkCreateDescriptorSetLayout");
    return l;
}

/* (CYBER_GPU_MEM_LOG: the process's private bytes at a step of setting up) */
static void mem_mark(const char *what) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_GPU_MEM_LOG") ? 1 : 0;
    if (!on) return;
    PROCESS_MEMORY_COUNTERS_EX pm;
    memset(&pm, 0, sizeof pm);
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof(pm));
    fprintf(stderr, "[gpu-mem] %s: private %.1f MB\n", what, pm.PrivateUsage / 1048576.0);
}

static VkPipelineLayout pipeline_layout(const VkDescriptorSetLayout *sets, uint32_t n) {
    /* (the vertex stage's size; the mask stage's copies' origins and the target's size after it) */
    VkPushConstantRange pr[2] = { { VK_SHADER_STAGE_VERTEX_BIT, 0, 2 * sizeof(float) },
                                  { VK_SHADER_STAGE_FRAGMENT_BIT, 8, 6 * sizeof(int32_t) } };
    VkPipelineLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    ci.setLayoutCount = n;
    ci.pSetLayouts = sets;
    ci.pushConstantRangeCount = 2;
    ci.pPushConstantRanges = pr;
    VkPipelineLayout l = VK_NULL_HANDLE;
    ok(vkCreatePipelineLayout(g_dev, &ci, NULL, &l), "vkCreatePipelineLayout");
    return l;
}

static bool load(void) {
    HMODULE dll = LoadLibraryW(L"vulkan-1.dll");
    if (!dll) {
        fprintf(stderr, "[gpu] no vulkan-1.dll\n");
        return false;
    }
    g_gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(dll, "vkGetInstanceProcAddr");
    if (!g_gipa) return false;
    vkCreateInstance = (PFN_vkCreateInstance)g_gipa(NULL, "vkCreateInstance");
    if (!vkCreateInstance) return false;
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "cb_gpu";
    app.apiVersion = VK_API_VERSION_1_1;
    const char *exts[2] = { "VK_KHR_surface", "VK_KHR_win32_surface" };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ii.pApplicationInfo = &app;
    ii.enabledExtensionCount = 2;
    ii.ppEnabledExtensionNames = exts;
    if (!ok(vkCreateInstance(&ii, NULL, &g_inst), "vkCreateInstance")) return false;
#define LOAD(f) f = (PFN_##f)g_gipa(g_inst, #f); if (!f) { fprintf(stderr, "[gpu] no %s\n", #f); return false; }
    VK_FUNCS(LOAD)
#undef LOAD
    return true;
}

static bool device(void) {
    uint32_t n = 8;
    VkPhysicalDevice pds[8];
    if (vkEnumeratePhysicalDevices(g_inst, &n, pds) < 0 || n == 0) return false;
    /* A discrete GPU first, with a graphics queue. */
    int best = -1, best_score = -1;
    uint32_t best_q = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pds[i], &p);
        uint32_t nq = 16;
        VkQueueFamilyProperties q[16];
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, q);
        for (uint32_t k = 0; k < nq; k++) {
            if (!(q[k].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2
                      : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
            if (score > best_score) { best = (int)i; best_score = score; best_q = k; }
            break;
        }
    }
    if (best < 0) return false;
    g_pd = pds[best];
    g_qfam = best_q;
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(g_pd, &p);
    fprintf(stderr, "[gpu] %s\n", p.deviceName);
    g_ssbo_align = p.limits.minStorageBufferOffsetAlignment ? p.limits.minStorageBufferOffsetAlignment : 256;
    g_ssbo_max = p.limits.maxStorageBufferRange;
    vkGetPhysicalDeviceMemoryProperties(g_pd, &g_mem);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = g_qfam;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    const char *dexts[4] = { "VK_KHR_swapchain", NULL, NULL, NULL };
    uint32_t nbase = 1;
    {
        /* (an arena of the tab's imported as a buffer the GPU copies frames from: VK_EXT_external_memory_host) */
        PFN_vkEnumerateDeviceExtensionProperties enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)g_gipa(g_inst, "vkEnumerateDeviceExtensionProperties");
        VkExtensionProperties ep[512];
        uint32_t ne = 512;
        if (enum_ext && enum_ext(g_pd, NULL, &ne, ep) >= 0 && !getenv("CYBER_NO_HOST_IMPORT"))
            for (uint32_t k = 0; k < ne; k++)
                if (!strcmp(ep[k].extensionName, "VK_EXT_external_memory_host")) { dexts[nbase++] = "VK_EXT_external_memory_host"; g_host_ext = true; }
    }
    dexts[nbase] = "VK_KHR_present_id";
    dexts[nbase + 1] = "VK_KHR_present_wait";
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = nbase;
    di.ppEnabledExtensionNames = dexts;
    /* (present_id and present_wait where the driver has them: frames paced
     * by when the last is on the screen, wait_presented) */
    VkPhysicalDevicePresentIdFeaturesKHR fid = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR };
    VkPhysicalDevicePresentWaitFeaturesKHR fwait = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR };
    fid.presentId = VK_TRUE;
    fwait.presentWait = VK_TRUE;
    fid.pNext = &fwait;
    {
        PFN_vkEnumerateDeviceExtensionProperties enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)g_gipa(g_inst, "vkEnumerateDeviceExtensionProperties");
        VkExtensionProperties ep[512];
        uint32_t ne = 512;
        bool has_id = false, has_wait = false;
        if (enum_ext && enum_ext(g_pd, NULL, &ne, ep) >= 0)
            for (uint32_t k = 0; k < ne; k++) {
                if (!strcmp(ep[k].extensionName, "VK_KHR_present_id")) has_id = true;
                if (!strcmp(ep[k].extensionName, "VK_KHR_present_wait")) has_wait = true;
            }
        if (has_id && has_wait && !getenv("CYBER_NO_PRESENT_WAIT")) {
            di.enabledExtensionCount = nbase + 2;
            di.pNext = &fid;
            if (vkCreateDevice(g_pd, &di, NULL, &g_dev) == VK_SUCCESS) g_present_wait = true;
            else { di.enabledExtensionCount = nbase; di.pNext = NULL; g_dev = VK_NULL_HANDLE; }
        }
    }
    if (!g_dev && g_host_ext && vkCreateDevice(g_pd, &di, NULL, &g_dev) != VK_SUCCESS) {
        /* (without the import: frames copied as before) */
        g_dev = VK_NULL_HANDLE;
        g_host_ext = false;
        dexts[1] = dexts[0];
        di.ppEnabledExtensionNames = dexts + 1;
        di.enabledExtensionCount = 1;
    }
    if (!g_dev && !ok(vkCreateDevice(g_pd, &di, NULL, &g_dev), "vkCreateDevice")) return false;
    if (g_host_ext) fprintf(stderr, "[gpu] tabs' arenas imported as buffers (VK_EXT_external_memory_host)\n");
    mem_mark("device");
    if (g_present_wait) {
        p_vkWaitForPresentKHR = (PFN_vkWaitForPresentKHR)g_gipa(g_inst, "vkWaitForPresentKHR");
        if (!p_vkWaitForPresentKHR) g_present_wait = false;
    }
    fprintf(stderr, "[gpu] frames paced by %s\n", g_present_wait ? "when each is shown (VK_KHR_present_wait)" : "the display's vblanks");
    vkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = g_qfam;
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandBufferCount = 1;
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (!ok(vkCreateCommandPool(g_dev, &pi, NULL, &g_pool), "vkCreateCommandPool")) return false;
    ai.commandPool = g_pool;
    return ok(vkAllocateCommandBuffers(g_dev, &ai, &g_cb), "vkAllocateCommandBuffers") && (g_main_cb = g_cb) &&
           ok(vkCreateFence(g_dev, &fi, NULL, &g_fence), "vkCreateFence") &&
           ok(vkCreateSemaphore(g_dev, &si, NULL, &g_acquired), "vkCreateSemaphore");
}

static bool pipelines(void) {
    VkSamplerCreateInfo sc = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
    sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (!ok(vkCreateSampler(g_dev, &sc, NULL, &g_sampler), "vkCreateSampler")) return false;
    sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
    sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sc.maxLod = VK_LOD_CLAMP_NONE;
    if (!ok(vkCreateSampler(g_dev, &sc, NULL, &g_sampler_mip), "vkCreateSampler")) return false;
    g_l0 = set_layout(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
    g_l1 = set_layout(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2, VK_SHADER_STAGE_FRAGMENT_BIT);
    g_l2 = set_layout(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2, VK_SHADER_STAGE_FRAGMENT_BIT);
    g_l3 = set_layout(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8, VK_SHADER_STAGE_FRAGMENT_BIT);
    VkDescriptorSetLayout draw_sets[2] = { g_l0, g_l1 }, mask_sets[4] = { g_l0, g_l1, g_l2, g_l3 };
    g_draw_layout = pipeline_layout(draw_sets, 2);
    g_mask_layout = pipeline_layout(mask_sets, 4);
    g_rp_clear = render_pass(true);
    g_rp_load = render_pass(false);
    VkShaderModule vs = shader(g_vert_spv, sizeof(g_vert_spv)), fs = shader(g_frag_spv, sizeof(g_frag_spv)),
                   ms = shader(g_mask_spv, sizeof(g_mask_spv));
    if (!g_l0 || !g_l1 || !g_l2 || !g_l3 || !g_draw_layout || !g_mask_layout || !g_rp_clear || !g_rp_load || !vs || !fs || !ms)
        return false;
    mem_mark("before the pipelines");
    g_draw_pipe = pipeline(g_draw_layout, vs, fs, true);
    g_mask_pipe = pipeline(g_mask_layout, vs, ms, false);
    mem_mark("draw and mask pipelines");
    if (!g_draw_pipe || !g_mask_pipe || !dpool_make(0)) return false;
    g_dpool_n = 1;
    mem_mark("descriptor pool");
    if (!fx_setup()) return false;
    mem_mark("fx");
    if (!vec_setup()) return false;
    mem_mark("vec");
    if (!can_setup()) return false;
    mem_mark("canvas");
    /* The stand-in texture for records that sample none. */
    Img dummy;
    if (!img_new(&dummy, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !begin())
        return false;
    barrier(g_cb, dummy.img, &dummy.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue zero = { { 0, 0, 0, 0 } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(g_cb, dummy.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    barrier(g_cb, dummy.img, &dummy.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!submit(VK_NULL_HANDLE)) return false;
    g_dummy_img = dummy.img;
    g_dummy_view = dummy.view;
    return true;
}

static const GpuBackend g_vk = {
    "Vulkan", vk_texture_new, vk_texture_update, vk_texture_free, vk_texture_draw, vk_texture_fx, vk_texture_vec, vk_texture_read, vk_canvas_run, vk_texture_size, vk_render, vk_render_layer, vk_target_free, vk_present, vk_composite, vk_readback,
    vk_window_gone, vk_set_damage, vk_wait_presented, vk_host_import, vk_host_free, vk_texture_update_host, vk_host_poll,
    vk_texture_yuv,
};

const GpuBackend *gpu_vk_backend(void) {
    if (!load() || !device() || !pipelines()) {
        fprintf(stderr, "[gpu] Vulkan can't be used here\n");
        return NULL;
    }
    return &g_vk;
}
