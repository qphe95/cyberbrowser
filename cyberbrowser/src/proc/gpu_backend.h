#ifndef GPU_BACKEND_H
#define GPU_BACKEND_H

/* The GPU process's rasterizer (SANDBOX_DESIGN.md section 5.3): Vulkan
 * (gpu_vk.c); there is no other (a machine without a usable Vulkan device
 * draws nothing).  It draws a tab's decoded display list into that tab's
 * own target, and only compositing puts a target in a window. */

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>
#include "display_list.h"
#include "proto.h"

typedef struct GpuTarget GpuTarget;         /* a tab's rendered content */
typedef struct GpuTexture GpuTexture;       /* an atlas (8-bit) or an image (RGBA) */

/* A layer shown over a tab's (render_layer's, premultiplied): its pixels
 * taken to the window's by affine xf (a b c d e f), at opacity alpha;
 * smooth: sampled bilinearly (it moves), else texel for pixel. */
typedef struct GpuOverlay {
    GpuTarget *t;
    float xf[6];
    float alpha;
    bool smooth;
    /* (its backdrop-filters, in its pixels: what is under each rect filtered
     * before the layer goes over it, as the page's own list would have it) */
    const DisplayMask *bf;
    uint32_t nbf;
} GpuOverlay;

typedef struct GpuBackend {
    const char *name;
    /* Textures for a tab's resources. */
    GpuTexture *(*texture_new)(bool rgba, uint32_t w, uint32_t h);
    void (*texture_update)(GpuTexture *t, uint32_t y0, uint32_t rows, const uint8_t *pixels);
    void (*texture_free)(GpuTexture *t);
    /* Draw dl into *t (made or resized to w x h, an image's texture), over
     * transparency: an image the GPU draws (TG_IMAGE_DL), sampled as any
     * other image, its colors premultiplied. */
    bool (*texture_draw)(GpuTexture **t, uint32_t w, uint32_t h, const DisplayList *dl,
                         GpuTexture *const *atlases, GpuTexture *const *images);
    /* Make *t (w x h, an image's texture) from source and images[] through
     * a filter's ops (TG_IMAGE_FX: checked by gpu_fx_parse; its numbers the
     * backend keeps in range), tab its table. */
    bool (*texture_fx)(GpuTexture **t, uint32_t w, uint32_t h, const TgFxOp *ops, uint32_t nops, const float *tab, uint32_t ntab,
                       GpuTexture *source, GpuTexture *const *images, uint32_t flags);
    /* Make *t (w x h, an image's texture) by drawing a vector recording
     * (TG_IMAGE_VEC: checked by gpu_vec_parse; the rest the backend checks),
     * layers[] its layers' sizes, images[] the tab's images by id.  rect (x0 y0 x1 y1 in
     * its pixels; NULL: all of it): only that part drawn again, the rest of *t kept as it
     * was (the whole drawn when *t isn't one of this size, or the recording has more than
     * one layer: a layer read by another may be read beside the pixel). */
    bool (*texture_vec)(GpuTexture **t, uint32_t w, uint32_t h, const uint32_t (*layers)[2], uint32_t nlayers, uint32_t nclips,
                        const TgVecOp *ops, uint32_t nops, const float *tab, uint32_t ntab, GpuTexture *const *images, const int32_t *rect);
    /* An image's texture's pixels, straight RGBA, into out (cap bytes; false
     * if its w * h * 4 don't fit or it isn't an image's). */
    bool (*texture_read)(GpuTexture *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h);
    /* 2D canvases' drawing (TG_CANVAS, the message's shape checked by gpu_canvas_parse; the rest
     * the backend checks): targets[] the targets by id (made, replaced, dropped here), images[]
     * the tab's images by id (what a paint draws from). */
    bool (*canvas_run)(const TgCanOp *ops, uint32_t nops, const float *tab, uint32_t ntab, const uint8_t *bytes, uint32_t nbytes,
                       GpuTexture **targets, GpuTexture *const *images);
    /* A texture's size (a canvas target's, what canvas_run made it). */
    void (*texture_size)(const GpuTexture *t, uint32_t *w, uint32_t *h);
    /* Draw dl into *target (made or resized to w x h): textures[] by font
     * slot and images[] by image id. */
    bool (*render)(GpuTarget **target, uint32_t w, uint32_t h, const DisplayList *dl,
                   GpuTexture *const *atlases, GpuTexture *const *images);
    /* The same over transparency (a tab's layer of what stays put): its
     * pixels' colors premultiplied by their alpha. */
    bool (*render_layer)(GpuTarget **target, uint32_t w, uint32_t h, const DisplayList *dl,
                         GpuTexture *const *atlases, GpuTexture *const *images);
    void (*target_free)(GpuTarget *t);
    /* Show target rows [src_y, src_y + h) in window hwnd (its client area:
     * w x h), white where the target has none; and over them, in order,
     * overlays ov[0 .. nov) (a tab's animations the compositor runs, what
     * stays put while the content scrolls). */
    bool (*present)(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov);
    /* What present shows, into *out (made or resized to w x h) instead of a
     * window: rows [src_y, src_y + h) of t, white where it has none, the
     * overlays over them (a screenshot's, read back). */
    bool (*composite)(GpuTarget **out, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov);
    /* The target's pixels, BGRX top-down, into out (cap bytes; false if its
     * w * h * 4 don't fit); alpha: BGRA, as a layer has them. */
    bool (*readback)(GpuTarget *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h, bool alpha);
    /* Window hwnd shows nothing any more: drop what presenting to it took. */
    void (*window_gone)(HWND hwnd);
    /* The next render draws only rectangle r (x0 y0 x1 y1) of its target,
     * the rest kept as the last render left it; NULL: all of it.  (NULL
     * here: the backend always draws all.) */
    void (*set_damage)(const int32_t *r);
    /* Until every window's last present is on the screen (timeout ms);
     * false if the backend can't tell (NULL: never can). */
    bool (*wait_presented)(double timeout_ms);
    /* (as HarmonyOS's render service draws from the buffers its apps fill)
     * A tab's transfer arena (bytes at ptr, this process's mapping of it) made
     * a buffer the GPU copies from itself, with no copy of the CPU's; NULL
     * where the device can't (VK_EXT_external_memory_host). */
    void *(*host_import)(const void *ptr, size_t bytes);
    void (*host_free)(void *h);
    /* An image's rows [0, rows) from offset off of an imported arena, every
     * pixel opaque (nothing to premultiply): copied by the GPU into its
     * texture and its mipmaps' first level; false where it can't be. */
    bool (*texture_update_host)(GpuTexture *t, void *h, size_t off, uint32_t rows);
    /* Whether the last texture_update_host has been carried out (wait: once it has). */
    bool (*host_poll)(bool wait);
    /* Make *t (w x h, an image's texture; made or made again here) a video's frame from its 8-bit 4:2:0 planes
     * (proto.h TG_IMAGE_YUV): Y w x h at off[0], U and V (w + 1) / 2 x (h + 1) / 2 at off[1], off[2], a row each
     * stride[p] bytes, taken to RGB by the matrix m (12 floats), opaque.  From an imported buffer h (an arena, a
     * frame pool) at offset at (the GPU reads them after this returns: host_poll), or with h NULL from cpu (taken
     * before this returns).  False where it can't. */
    bool (*texture_yuv)(GpuTexture **t, uint32_t w, uint32_t h, void *host, size_t at, const uint32_t *off, const uint32_t *stride,
                        const uint8_t *cpu, const float *m);
} GpuBackend;

/* The Vulkan backend, or NULL if Vulkan can't be used here. */
const GpuBackend *gpu_vk_backend(void);

#endif
