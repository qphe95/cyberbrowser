/* lib_gpu.c - a model of what cb_gpu.exe links outside M9 (SANDBOX_DESIGN.md
 * 8.7.1): the Vulkan backend (gpu_vk.c), the only one there is.  TRUSTED,
 * like the Windows contracts: each operation states what the code needs
 * from the shim (valid buffers of the stated sizes, as preconditions Eva
 * checks at the calls) and does what the shim may observe of it (reads the
 * pixels and records it is given, writes the buffers it is given,
 * allocates its targets and textures), and nothing about how it draws. */
#include <stdlib.h>
#include <windows.h>
#include "gpu_backend.h"
#include "__fc_builtin.h"

/* Reads w * h * ch bytes. */
static void read_pixels(const uint8_t *px, int w, int h, int ch) {
    if (!px || w <= 0 || h <= 0) return;
    uint8_t first = px[0], last = px[(size_t)w * h * ch - 1];
    (void)first;
    (void)last;
}

typedef struct FcTexture { bool rgba; uint32_t w, h; } FcTexture;
typedef struct FcTarget { uint32_t w, h; } FcTarget;

/*@ requires size: 0 < w <= 16384 && 0 < h <= 16384; */
static GpuTexture *vk_texture_new(bool rgba, uint32_t w, uint32_t h) {
    FcTexture *t = (FcTexture *)malloc(sizeof(FcTexture));
    if (t && Frama_C_nondet(0, 1)) { free(t); t = NULL; }     /* no device memory */
    if (!t) return NULL;
    t->rgba = rgba;
    t->w = w;
    t->h = h;
    return (GpuTexture *)(void *)t;
}

/* Rows y0 .. y0 + rows - 1 of the texture, from pixels (rows of its width,
 * 4 or 1 bytes a pixel). */
/*@ requires tex: \valid_read((FcTexture *)(void *)t);
    requires rows: y0 + (uint64_t)rows <= ((FcTexture *)(void *)t)->h;
    requires pixels: rows > 0 ==> \valid_read(pixels + (0 .. (size_t)rows * ((FcTexture *)(void *)t)->w *
                                                             (((FcTexture *)(void *)t)->rgba ? 4 : 1) - 1)); */
static void vk_texture_update(GpuTexture *t, uint32_t y0, uint32_t rows, const uint8_t *pixels) {
    FcTexture *x = (FcTexture *)(void *)t;
    (void)y0;
    if (rows) read_pixels(pixels, (int)x->w, (int)rows, x->rgba ? 4 : 1);
}

/*@ requires tex: t == \null || \freeable(t); */
static void vk_texture_free(GpuTexture *t) { free(t); }

/* (*t made or resized to w x h, an image's) */
static bool texture_make(GpuTexture **t, uint32_t w, uint32_t h) {
    FcTexture *x = (FcTexture *)(void *)*t;
    if (!x || x->w != w || x->h != h) {
        free(x);
        *t = vk_texture_new(true, w, h);
    }
    return *t != NULL && Frama_C_nondet(0, 1);
}

/*@ requires t: \valid(t);
    requires size: 0 < w <= 16384 && 0 < h <= 16384;
    requires dl: \valid_read(dl);
    requires textures: \valid_read(atlases) && \valid_read(images); */
static bool vk_texture_draw(GpuTexture **t, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                            GpuTexture *const *images) {
    (void)dl; (void)atlases; (void)images;
    return texture_make(t, w, h);
}

/* Reads the ops and the table. */
/*@ requires t: \valid(t);
    requires size: 0 < w <= 16384 && 0 < h <= 16384;
    requires ops: 0 < nops && \valid_read(ops + (0 .. nops - 1));
    requires tab: ntab > 0 ==> \valid_read(tab + (0 .. ntab - 1));
    requires images: \valid_read(images); */
static bool vk_texture_fx(GpuTexture **t, uint32_t w, uint32_t h, const TgFxOp *ops, uint32_t nops, const float *tab, uint32_t ntab,
                          GpuTexture *source, GpuTexture *const *images, uint32_t flags) {
    TgFxOp first = ops[0], last = ops[nops - 1];
    (void)first; (void)last; (void)source; (void)images; (void)flags;
    if (ntab) { float a = tab[0], b = tab[ntab - 1]; (void)a; (void)b; }
    return texture_make(t, w, h);
}

/*@ requires t: \valid(t);
    requires size: 0 < w <= 16384 && 0 < h <= 16384;
    requires layers: 0 < nlayers && \valid_read(layers + (0 .. nlayers - 1));
    requires ops: 0 < nops && \valid_read(ops + (0 .. nops - 1));
    requires tab: ntab > 0 ==> \valid_read(tab + (0 .. ntab - 1));
    requires images: \valid_read(images); */
static bool vk_texture_vec(GpuTexture **t, uint32_t w, uint32_t h, const uint32_t (*layers)[2], uint32_t nlayers, uint32_t nclips,
                           const TgVecOp *ops, uint32_t nops, const float *tab, uint32_t ntab, GpuTexture *const *images) {
    uint32_t lw = layers[nlayers - 1][0];
    TgVecOp first = ops[0], last = ops[nops - 1];
    (void)lw; (void)first; (void)last; (void)nclips; (void)images;
    if (ntab) { float a = tab[0], b = tab[ntab - 1]; (void)a; (void)b; }
    return texture_make(t, w, h);
}

/*@ requires t: \valid_read((FcTexture *)(void *)t);
    requires out: cap > 0 ==> \valid(out + (0 .. cap - 1));
    requires wh: \valid(w) && \valid(h); */
static bool vk_texture_read(GpuTexture *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h) {
    FcTexture *x = (FcTexture *)(void *)t;
    size_t n = (size_t)x->w * x->h * 4;
    if (!x->rgba || n > cap) return false;
    if (n) { out[0] = 0; out[n - 1] = 0; }
    *w = x->w;
    *h = x->h;
    return Frama_C_nondet(0, 1);
}

/* Canvases' drawing: reads the ops, the table and the bytes it is given;
 * makes, replaces or drops the targets its ops name (RESET, COPY, CLIP's
 * out, FREE). */
/*@ requires ops: 0 < nops && \valid_read(ops + (0 .. nops - 1));
    requires tab: ntab > 0 ==> \valid_read(tab + (0 .. ntab - 1));
    requires bytes: nbytes > 0 ==> \valid_read(bytes + (0 .. nbytes - 1));
    requires targets: \valid(targets + (0 .. TG_CAN_MAX_TARGETS - 1));
    requires images: \valid_read(images); */
static bool vk_canvas_run(const TgCanOp *ops, uint32_t nops, const float *tab, uint32_t ntab, const uint8_t *bytes, uint32_t nbytes,
                          GpuTexture **targets, GpuTexture *const *images) {
    (void)images;
    if (ntab) { float a = tab[0], b = tab[ntab - 1]; (void)a; (void)b; }
    if (nbytes) { uint8_t a = bytes[0], b = bytes[nbytes - 1]; (void)a; (void)b; }
    for (uint32_t k = 0; k < nops; k++) {
        TgCanOp o = ops[k];
        uint32_t id = o.op == TG_CAN_CLIP ? o.out : o.target;
        if (id >= TG_CAN_MAX_TARGETS) continue;
        if (o.op == TG_CAN_FREE) { free(targets[id]); targets[id] = NULL; }
        else if ((o.op == TG_CAN_RESET || o.op == TG_CAN_COPY || o.op == TG_CAN_CLIP) && o.w && o.h && o.w <= 16384 && o.h <= 16384)
            (void)texture_make(&targets[id], o.w, o.h);
    }
    return Frama_C_nondet(0, 1);
}

/*@ requires t: \valid_read((FcTexture *)(void *)t);
    requires wh: \valid(w) && \valid(h); */
static void vk_texture_size(const GpuTexture *t, uint32_t *w, uint32_t *h) {
    const FcTexture *x = (const FcTexture *)(const void *)t;
    *w = x->w;
    *h = x->h;
}

/* Makes or resizes *target to w x h; draws the list with the textures. */
/*@ requires target: \valid(target);
    requires size: 0 < w && 0 < h;
    requires dl: \valid_read(dl);
    requires textures: \valid_read(atlases) && \valid_read(images); */
static bool vk_render(GpuTarget **target, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                      GpuTexture *const *images) {
    (void)atlases;
    (void)images;
    (void)dl;
    FcTarget *t = (FcTarget *)(void *)*target;
    if (!t || t->w != w || t->h != h) {
        free(t);
        *target = NULL;
        t = (FcTarget *)malloc(sizeof(FcTarget));
        if (!t) return false;
        t->w = w;
        t->h = h;
        *target = (GpuTarget *)(void *)t;
    }
    return Frama_C_nondet(0, 1);
}

/*@ requires target: \valid(target);
    requires size: 0 < w && 0 < h;
    requires dl: \valid_read(dl);
    requires textures: \valid_read(atlases) && \valid_read(images); */
static bool vk_render_layer(GpuTarget **target, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                            GpuTexture *const *images) {
    return vk_render(target, w, h, dl, atlases, images);
}

/*@ requires t: t == \null || \freeable(t); */
static void vk_target_free(GpuTarget *t) { free(t); }

/*@ requires t: \valid_read((FcTarget *)(void *)t);
    requires ov: nov > 0 ==> \valid_read(ov + (0 .. nov - 1)); */
static bool vk_present(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov) {
    (void)hwnd; (void)w; (void)h; (void)t; (void)src_y; (void)ov; (void)nov;
    return Frama_C_nondet(0, 1);
}

/*@ requires out: \valid(out);
    requires size: 0 < w && 0 < h;
    requires t: \valid_read((FcTarget *)(void *)t);
    requires ov: nov > 0 ==> \valid_read(ov + (0 .. nov - 1)); */
static bool vk_composite(GpuTarget **out, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov) {
    (void)src_y; (void)ov; (void)nov;
    FcTarget *x = (FcTarget *)(void *)t;
    if (!w) w = x->w;
    FcTarget *o = (FcTarget *)(void *)*out;
    if (!o || o->w != w || o->h != h) {
        free(o);
        *out = NULL;
        o = (FcTarget *)malloc(sizeof(FcTarget));
        if (!o) return false;
        o->w = w;
        o->h = h;
        *out = (GpuTarget *)(void *)o;
    }
    return Frama_C_nondet(0, 1);
}

/* The target's pixels into out, its w * h * 4 bytes if cap holds them. */
/*@ requires t: \valid_read((FcTarget *)(void *)t);
    requires out: cap > 0 ==> \valid(out + (0 .. cap - 1));
    requires wh: \valid(w) && \valid(h); */
static bool vk_readback(GpuTarget *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h, bool alpha) {
    (void)alpha;
    FcTarget *x = (FcTarget *)(void *)t;
    size_t n = (size_t)x->w * x->h * 4;
    if (n > cap) return false;
    if (n) {
        out[0] = 0;
        out[n - 1] = 0;
    }
    *w = x->w;
    *h = x->h;
    return Frama_C_nondet(0, 1);
}

static void vk_window_gone(HWND hwnd) { (void)hwnd; }

/*@ requires r: r == \null || \valid_read(r + (0 .. 3)); */
static void vk_set_damage(const int32_t *r) {
    if (r) { int32_t a = r[0], b = r[3]; (void)a; (void)b; }
}

static bool vk_wait_presented(double timeout_ms) {
    (void)timeout_ms;
    return Frama_C_nondet(0, 1);
}

static const GpuBackend g_vk = {
    "Vulkan", vk_texture_new, vk_texture_update, vk_texture_free, vk_texture_draw, vk_texture_fx, vk_texture_vec, vk_texture_read, vk_canvas_run, vk_texture_size, vk_render,
    vk_render_layer, vk_target_free, vk_present, vk_composite, vk_readback, vk_window_gone, vk_set_damage, vk_wait_presented,
};

/* NULL when there is no usable Vulkan. */
const GpuBackend *gpu_vk_backend(void) {
    return Frama_C_nondet(0, 1) ? &g_vk : NULL;
}
