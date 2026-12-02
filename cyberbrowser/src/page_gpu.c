/*
 * page_gpu.c - the harness's screenshots (cb_harness) drawn by the GPU: the
 * Vulkan backend (proc/gpu_vk.c) in this process, with the page engine's
 * resources as the GPU process has a tab's: the glyph atlas's pages by
 * slot, the image cache's images by handle (pixels uploaded; an image the
 * GPU draws, filters or draws from vector paths made the same way the GPU
 * process makes it).  There is no CPU rasterizer behind it: without Vulkan
 * there is no screenshot.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "page_gpu.h"
#include "gpu_backend.h"
#include "gpu_decode.h"
#include "display_list.h"
#include "image_cache.h"
#include "text_shaper.h"
#include "glyph_atlas.h"
#include "stb_image_write.h"

static const GpuBackend *g_be;
static bool g_tried;
static GpuTexture *g_atl[GPU_FONT_SLOTS];
static uint32_t g_atl_size[GPU_FONT_SLOTS];
static GpuTexture **g_img;
static uint64_t *g_gen;

static bool pg_image(int handle, int depth);

/* (what dl draws from, there first) */
static bool pg_res(const DisplayList *dl, int depth) {
    GlyphAtlas *atlas = text_shaper_glyph_atlas();
    bool seen[GPU_FONT_SLOTS];
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        if (c->type == DL_GLYPH && c->u.glyph.font_slot < GPU_FONT_SLOTS && !seen[c->u.glyph.font_slot]) {
            int page = c->u.glyph.font_slot;
            seen[page] = true;
            const uint8_t *px = glyph_atlas_page_pixels(atlas, page);
            uint32_t sz = (uint32_t)glyph_atlas_page_size(atlas);
            if (!px || !sz) continue;
            if (!g_atl[page] || g_atl_size[page] != sz) {
                if (g_atl[page]) g_be->texture_free(g_atl[page]);
                g_atl[page] = g_be->texture_new(false, sz, sz);
                g_atl_size[page] = sz;
            }
            if (g_atl[page]) g_be->texture_update(g_atl[page], 0, sz, px);
        } else if (c->type == DL_IMAGE) pg_image(c->u.image.image_handle, depth);
    }
    for (int i = 0; i < dl->mask_count; i++)
        if (dl->masks[i].kind == 1 || dl->masks[i].kind == 13) pg_image(dl->masks[i].image_handle, depth);
    return true;
}

static bool pg_image(int handle, int depth) {
    if (handle < 0 || handle >= GPU_MAX_IMAGES || depth > 8) return false;
    ImageCache *cache = display_list_get_image_cache();
    uint64_t gen = cache ? image_cache_generation(cache, handle) : 0;
    if (!gen || gen == g_gen[handle]) return g_img[handle] != NULL;
    g_gen[handle] = gen;   /* (first: one naming itself is made once) */
    const DisplayList *sub = NULL;
    int w = 0, h = 0;
    if (image_cache_get_dl(cache, handle, &w, &h, &sub)) {
        if (w > GPU_MAX_W || h > GPU_MAX_H) return false;
        pg_res(sub, depth + 1);
        return g_be->texture_draw(&g_img[handle], (uint32_t)w, (uint32_t)h, sub, g_atl, g_img);
    }
    const uint8_t *fx = NULL;
    size_t n = 0;
    int type = 0;
    if (image_cache_get_fx(cache, handle, &w, &h, &fx, &n, &type)) {
        if (w > GPU_MAX_W || h > GPU_MAX_H) return false;
        if (type == TG_IMAGE_FX) {
            TgFx f;
            if (n < sizeof f) return false;
            memcpy(&f, fx, sizeof f);
            if (f.nops == 0 || f.nops > TG_FX_MAX_OPS || n != sizeof f + (size_t)f.nops * sizeof(TgFxOp) + (size_t)f.ntab * sizeof(float)) return false;
            if ((int)f.source == handle || !pg_image((int)f.source, depth + 1)) return false;
            TgFxOp *ops = (TgFxOp *)malloc((size_t)f.nops * sizeof(TgFxOp));
            float *tab = (float *)malloc((size_t)(f.ntab ? f.ntab : 1) * sizeof(float));
            bool ok = false;
            if (ops && tab) {
                memcpy(ops, fx + sizeof f, (size_t)f.nops * sizeof(TgFxOp));
                if (f.ntab) memcpy(tab, fx + sizeof f + (size_t)f.nops * sizeof(TgFxOp), (size_t)f.ntab * sizeof(float));
                for (uint32_t k = 0; k < f.nops; k++) {
                    uint32_t ins[2] = { ops[k].in1, ops[k].in2 };
                    for (int q = 0; q < 2; q++)
                        if (ins[q] >= TG_FX_IN_IMAGE && (int)(ins[q] - TG_FX_IN_IMAGE) != handle) pg_image((int)(ins[q] - TG_FX_IN_IMAGE), depth + 1);
                }
                ok = g_be->texture_fx(&g_img[handle], (uint32_t)w, (uint32_t)h, ops, f.nops, tab, f.ntab, g_img[f.source], g_img, f.flags & (TG_FX_STRAIGHT | TG_FX_TIES_UP));
            }
            free(ops);
            free(tab);
            return ok;
        }
        if (type == TG_IMAGE_VEC) {
            TgVec v;
            if (n < sizeof v) return false;
            memcpy(&v, fx, sizeof v);
            size_t opo = sizeof v + (size_t)v.nlayers * 8;
            if (v.nops == 0 || v.nops > TG_VEC_MAX_OPS || v.nlayers == 0 || v.nlayers > TG_VEC_MAX_LAYERS || v.nclips > TG_VEC_MAX_CLIPS ||
                n != opo + (size_t)v.nops * sizeof(TgVecOp) + (size_t)v.ntab * sizeof(float))
                return false;
            uint32_t (*lay)[2] = (uint32_t (*)[2])malloc((size_t)v.nlayers * 8);
            TgVecOp *ops = (TgVecOp *)malloc((size_t)v.nops * sizeof(TgVecOp));
            float *tab = (float *)malloc((size_t)(v.ntab ? v.ntab : 1) * sizeof(float));
            bool ok = false;
            if (lay && ops && tab) {
                memcpy(lay, fx + sizeof v, (size_t)v.nlayers * 8);
                memcpy(ops, fx + opo, (size_t)v.nops * sizeof(TgVecOp));
                if (v.ntab) memcpy(tab, fx + opo + (size_t)v.nops * sizeof(TgVecOp), (size_t)v.ntab * sizeof(float));
                /* (what the parser checks in the GPU process: layers and ops in range) */
                bool good = lay[0][0] == (uint32_t)w && lay[0][1] == (uint32_t)h;
                for (uint32_t k = 0; good && k < v.nlayers; k++) good = lay[k][0] >= 1 && lay[k][1] >= 1 && lay[k][0] <= GPU_MAX_W && lay[k][1] <= GPU_MAX_H;
                for (uint32_t k = 0; good && k < v.nops; k++) {
                    const TgVecOp *o = &ops[k];
                    good = o->op < TG_VEC_NOPS && o->layer < v.nlayers && (o->clip == TG_VEC_NO_CLIP || o->clip < v.nclips) &&
                           o->seg_off <= v.ntab && (uint64_t)o->seg_n * 4 <= v.ntab - o->seg_off &&
                           (o->op != TG_VEC_CLIP || o->out < v.nclips);
                    if (good && o->op == TG_VEC_FILL) {
                        if (o->paint > TG_VEC_TEXTURE) good = false;
                        else if ((o->paint == TG_VEC_LINEAR || o->paint == TG_VEC_RADIAL) && (o->src > v.ntab || 1024 > v.ntab - o->src)) good = false;
                        else if (o->paint == TG_VEC_TEXTURE) {
                            if (o->src >= TG_VEC_SRC_LAYER) good = o->src - TG_VEC_SRC_LAYER < v.nlayers;
                            else good = (int)o->src != handle && pg_image((int)o->src, depth + 1);
                        }
                    }
                }
                if (good) ok = g_be->texture_vec(&g_img[handle], (uint32_t)w, (uint32_t)h, (const uint32_t (*)[2])lay, v.nlayers, v.nclips,
                                                 ops, v.nops, tab, v.ntab, g_img, NULL);
            }
            free(lay);
            free(ops);
            free(tab);
            return ok;
        }
        return false;
    }
    int ch = 0;
    uint8_t *px = NULL;
    if (!image_cache_get(cache, handle, &w, &h, &ch, &px) || !px || ch != 4 || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    if (g_img[handle]) { g_be->texture_free(g_img[handle]); g_img[handle] = NULL; }
    g_img[handle] = g_be->texture_new(true, (uint32_t)w, (uint32_t)h);
    if (!g_img[handle]) return false;
    g_be->texture_update(g_img[handle], 0, (uint32_t)h, px);
    return true;
}

static bool pg_init(void) {
    if (!g_tried) {
        g_tried = true;
        g_be = gpu_vk_backend();
        g_img = (GpuTexture **)calloc(TG_CAN_MAX_TARGETS, sizeof(*g_img));   /* (past GPU_MAX_IMAGES: canvases' own targets) */
        g_gen = (uint64_t *)calloc(GPU_MAX_IMAGES, sizeof(*g_gen));
        if (!g_be) fprintf(stderr, "[harness] no usable Vulkan device: no screenshot\n");
    }
    return g_be && g_img && g_gen;
}

bool page_gpu_canvas(const uint8_t *msg, size_t n) {
    if (!pg_init() || !g_be->canvas_run || n < sizeof(TgCanvas)) return false;
    TgCanvas hd;
    memcpy(&hd, msg, sizeof hd);
    if (!hd.nops || hd.nops > TG_CAN_MAX_OPS || hd.ntab > TG_CAN_MAX_TAB || hd.nbytes > TG_CAN_MAX_BYTES ||
        n != sizeof hd + (size_t)hd.nops * sizeof(TgCanOp) + (size_t)hd.ntab * 4 + hd.nbytes)
        return false;
    TgCanOp *ops = (TgCanOp *)malloc((size_t)hd.nops * sizeof(TgCanOp));
    float *tab = (float *)malloc((size_t)hd.ntab * 4 + 4);
    if (!ops || !tab) { free(ops); free(tab); return false; }
    memcpy(ops, msg + sizeof hd, (size_t)hd.nops * sizeof(TgCanOp));
    memcpy(tab, msg + sizeof hd + (size_t)hd.nops * sizeof(TgCanOp), (size_t)hd.ntab * 4);
    const uint8_t *bytes = msg + sizeof hd + (size_t)hd.nops * sizeof(TgCanOp) + (size_t)hd.ntab * 4;
    /* (the images it draws from, here first) */
    for (uint32_t k = 0; k < hd.nops; k++)
        if (((ops[k].op == TG_CAN_FILL && ops[k].paint == 4) || ops[k].op == TG_CAN_COPY) && ops[k].src < GPU_MAX_IMAGES)
            pg_image((int)ops[k].src, 0);
    bool ok = g_be->canvas_run(ops, hd.nops, tab, hd.ntab, bytes, hd.nbytes, g_img, g_img);
    free(ops);
    free(tab);
    return ok;
}

bool page_gpu_read_image(int handle, int *w, int *h, uint8_t **rgba) {
    *rgba = NULL;
    if (!pg_init() || handle < 0 || handle >= GPU_MAX_IMAGES) return false;
    pg_image(handle, 0);
    if (!g_img[handle]) return false;
    ImageCache *cache = display_list_get_image_cache();
    int iw = 0, ih = 0;
    if (!cache || !image_cache_ready(cache, handle, &iw, &ih) || iw <= 0 || ih <= 0) return false;
    size_t cap = (size_t)iw * ih * 4;
    uint8_t *px = (uint8_t *)malloc(cap);
    uint32_t rw = 0, rh = 0;
    if (!px || !g_be->texture_read(g_img[handle], px, cap, &rw, &rh)) { free(px); return false; }
    *w = (int)rw;
    *h = (int)rh;
    *rgba = px;
    return true;
}

bool page_gpu_render(const DisplayList *dl, int w, int h, uint8_t *rgb) {
    if (!g_tried) {
        g_tried = true;
        g_be = gpu_vk_backend();
        g_img = (GpuTexture **)calloc(TG_CAN_MAX_TARGETS, sizeof(*g_img));   /* (past GPU_MAX_IMAGES: canvases' own targets) */
        g_gen = (uint64_t *)calloc(GPU_MAX_IMAGES, sizeof(*g_gen));
        if (!g_be) fprintf(stderr, "[harness] no usable Vulkan device: no screenshot\n");
    }
    if (!g_be || !g_img || !g_gen || w <= 0 || h <= 0 || w > GPU_MAX_W || h > GPU_MAX_LIST_H) return false;
    pg_res(dl, 0);
    static GpuTarget *target;
    if (!g_be->render(&target, (uint32_t)w, (uint32_t)h, dl, g_atl, g_img)) return false;
    size_t cap = (size_t)w * h * 4;
    uint8_t *bgrx = (uint8_t *)malloc(cap);
    uint32_t rw = 0, rh = 0;
    bool ok = bgrx && g_be->readback(target, bgrx, cap, &rw, &rh, false) && rw == (uint32_t)w && rh == (uint32_t)h;
    if (ok)
        for (size_t i = 0; i < (size_t)w * h; i++) {
            rgb[i * 3] = bgrx[i * 4 + 2];
            rgb[i * 3 + 1] = bgrx[i * 4 + 1];
            rgb[i * 3 + 2] = bgrx[i * 4];
        }
    free(bgrx);
    text_shaper_frame_sent(dl);
    return ok;
}

bool page_gpu_jpg(const DisplayList *dl, const char *path, int w, int h) {
    uint8_t *rgb = (uint8_t *)malloc((size_t)w * h * 3);
    if (!rgb) return false;
    /* (CYBER_SHOT_PNG: as a PNG beside it, every pixel as drawn) */
    bool ok = page_gpu_render(dl, w, h, rgb) && stbi_write_jpg(path, w, h, 3, rgb, 95) != 0;
    if (ok && getenv("CYBER_SHOT_PNG")) {
        char png[1024];
        snprintf(png, sizeof png, "%s.png", path);
        stbi_write_png(png, w, h, 3, rgb, w * 3);
    }
    free(rgb);
    return ok;
}
