/* gpu_main.c - cb_gpu.exe: the GPU process (SANDBOX_DESIGN.md section 5),
 * the shim around the verified decoder (gpu_decode.c) and the verified
 * reading of a tab's uploads and frame headers (gpu_input.c).
 *
 * Started by the coordinator with its control channel:
 *   cb_gpu.exe --chan S E0 E1
 *
 * The coordinator grants it a draw channel per tab (GRANT_TAB, the tab's id
 * and site) and one to the UI (GRANT_UI).  A tab uploads glyph atlas bands
 * and images into its own namespace and sends display lists; each is copied
 * out of the channel, decoded against that tab's namespace alone, drawn into
 * that tab's target, and presented in each of the UI's content windows that
 * shows that tab.  Nothing is ever read back to a tab.  The UI says which
 * tab each of its windows shows, and asks for their pixels for screenshots.
 *
 * Compositor scrolling: a tab draws a layer reaching past its viewport, and
 * says where the viewport lay in it (GpuFrame).  The UI sends each scroll to
 * the tab and here at once (UG_SCROLL), numbered; until a frame says the tab
 * has seen a scroll, its windows show the layer moved by it, so scrolling
 * keeps up however busy the tab is.  A smooth scroll (a wheel's, a key's)
 * comes as its curve (UG_SCROLL_CURVE, scroll_curve.h), which this process
 * follows at every vsync, as Chrome's compositor animates one, the tab's
 * frames catching up by the steps the UI sends it.  What stays put as the
 * viewport scrolls (fixed boxes, sticky ones stuck) comes as a layer of its
 * own (TG_LAYER), shown over the frame's at the viewport's top.
 *
 * It draws with Vulkan (gpu_vk.c) when it can, else with the CPU rasterizer
 * (raster_cpu.c), presenting with GDI; CYBER_GPU=cpu asks for the CPU.
 *
 * CYBER_GPU_CRASH_TEST=N (tests): exit after drawing N frames, as a crashing
 * driver would, so the coordinator's restart can be watched. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <dwmapi.h>

#include "chan.h"
#include "bigmsg.h"
#include "proto.h"
#include "spawn.h"
#include "site.h"
#include "gpu_wire.h"
#include "gpu_decode.h"
#include "gpu_input.h"
#include "gpu_backend.h"
#include "scroll_curve.h"

#define MAX_CLIENTS 61                  /* + the control and UI channels: 63 waits */

typedef struct Res {
    GpuPixels p;                        /* the CPU copy: w * h (atlas) or w * h * 4 (image) */
    GpuTexture *tex;
} Res;

/* A smooth scroll's steps a tab hasn't seen, kept (eight seconds of them). */
#define GPU_MAX_STEPS 1024

typedef struct Client {
    uint32_t tab;
    char site[SITE_MAX];
    Chan chan;                          /* side 1: the GPU process */
    BigRx rx;
    GpuClientRes ns;                    /* what it uploaded: the decoder's view */
    Res atlas[GPU_FONT_SLOTS];
    Res *images;                        /* GPU_MAX_IMAGES */
    uint64_t bytes;
    GpuTarget *target;
    uint32_t width, height;
    GpuFrame at;                        /* the last frame's place in the page */
    GpuScroll scrolls[GPU_MAX_SCROLLS]; /* the UI's, since the last frame's */
    uint32_t nscrolls;
    /* What stays put (TG_LAYER): two targets, the one shown (layer_shown 1
     * or 2; 0 none) and the next frame's; their frames. */
    GpuTarget *layer[2];
    uint32_t layer_frame[2];
    bool layer_ok[2];
    int layer_shown;
    /* The smooth scroll the viewport is on (UG_SCROLL_CURVE), and how far
     * along it the last frame is (seen_cum: the offset of the last of its
     * steps that frame had; steps, those it hadn't). */
    ScrollCurve curve;
    bool has_curve, seen_valid;
    int64_t seen_cum;
    struct { uint32_t seq; int64_t cum; } steps[GPU_MAX_STEPS];
    uint32_t nsteps;
    /* Animations the compositor runs (TG_ANIM, TG_ANIM_LIST): two sets, the
     * shown one (anim_cur) and the next frame's; the last TG_ANIM's id, for
     * the list after it. */
    struct AnimLayer {
        TgAnim a;
        float s[TG_ANIM_SAMPLES][7];
        GpuTarget *t;
        bool live;
    } anims[2][TG_ANIM_MAX];
    int anim_cur;
    double anim_shown_at;               /* (when its animations were last presented) */
    uint32_t anim_next_frame;
    uint32_t anim_pending;
    TgKeep keep;                        /* (TG_KEEP: the next frame's layers kept as they are) */
    /* The last frame's list, kept (rows of the page from at.origin_y, at.height
     * of them): what is drawn of it is a window, target's rows ras_y ..
     * ras_y + height of it, moved as the page scrolls without the tab, a
     * band at a time into back (Chrome's compositor rasters tiles of the
     * display list it has, ahead of the scroll, while the page's thread
     * lays out). */
    DisplayList kept;
    int kept_cap, kept_mcap;
    bool kept_ok;
    int32_t ras_y;
    GpuTarget *back;
    int32_t back_y;
    uint32_t back_done;
    bool back_on;
    TgDamage damage;                    /* (TG_DAMAGE: the next frame's changed part) */
    bool images_changed;                /* (an image or atlas replaced since the last frame: its pixels, not in the list, differ) */
    bool has_damage;
    double defer_since;                 /* (frames left waiting while a smooth scroll runs: since when) */
} Client;

/* One of the UI's content windows. */
typedef struct Window {
    HWND hwnd;
    uint32_t tab;                       /* what it shows, 0 none */
    uint32_t w, h;
    bool shown;                         /* the UI heard it shows tab (GU_SHOWN) */
    bool dirty;                         /* to present again */
} Window;

#define MAX_WINDOWS 16

static Chan g_ctl, g_ui;
static bool g_have_ui;
static BigRx g_ui_rx;
static Client *g_clients[MAX_CLIENTS];
static const GpuBackend *g_be;
static Window g_windows[MAX_WINDOWS];

/* ---- the CPU backend ----------------------------------------------------------- */

struct GpuTarget {
    uint32_t w, h;
    uint8_t *bgrx;
};

static bool cpu_render(GpuTarget **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                       GpuTexture *const *images, const RasterResources *res) {
    (void)atlases;
    (void)images;
    GpuTarget *t = *tp;
    if (!t || t->w != w || t->h != h) {
        if (t) free(t->bgrx);
        free(t);
        t = (GpuTarget *)calloc(1, sizeof(*t));
        if (t) t->bgrx = (uint8_t *)malloc((size_t)w * h * 4);
        if (!t || !t->bgrx) {
            free(t);
            *tp = NULL;
            return false;
        }
        t->w = w;
        t->h = h;
        *tp = t;
    }
    static uint8_t *rgb;
    static size_t rgb_bytes;
    if (rgb_bytes < (size_t)w * h * 3) {
        free(rgb);
        rgb_bytes = (size_t)w * h * 3;
        rgb = (uint8_t *)malloc(rgb_bytes);
        if (!rgb) { rgb_bytes = 0; return false; }
    }
    raster_display_list_with(dl, res, rgb, (int)w, (int)h);
    const uint8_t *in = rgb;
    uint8_t *out = t->bgrx;
    for (size_t i = 0, n = (size_t)w * h; i < n; i++, in += 3, out += 4) {
        out[0] = in[2];
        out[1] = in[1];
        out[2] = in[0];
        out[3] = 255;
    }
    return true;
}

static void cpu_target_free(GpuTarget *t) {
    if (t) free(t->bgrx);
    free(t);
}

/* A layer over transparency: drawn on black and on white, which give each
 * pixel's alpha (what the white showed through) and its premultiplied color
 * (what it put on the black); BGRA. */
static bool cpu_render_layer(GpuTarget **tp, uint32_t w, uint32_t h, const DisplayList *dl, GpuTexture *const *atlases,
                             GpuTexture *const *images, const RasterResources *res) {
    (void)atlases;
    (void)images;
    static uint8_t *on_black, *on_white;
    static size_t have;
    size_t need = (size_t)w * h * 3;
    if (have < need) {
        free(on_black);
        free(on_white);
        on_black = (uint8_t *)malloc(need);
        on_white = (uint8_t *)malloc(need);
        have = on_black && on_white ? need : 0;
        if (!have) return false;
    }
    GpuTarget *t = *tp;
    if (!t || t->w != w || t->h != h) {
        if (t) free(t->bgrx);
        free(t);
        t = (GpuTarget *)calloc(1, sizeof(*t));
        if (t) t->bgrx = (uint8_t *)malloc((size_t)w * h * 4);
        if (!t || !t->bgrx) {
            free(t);
            *tp = NULL;
            return false;
        }
        t->w = w;
        t->h = h;
        *tp = t;
    }
    raster_set_background(0);
    raster_display_list_with(dl, res, on_black, (int)w, (int)h);
    raster_set_background(255);
    raster_display_list_with(dl, res, on_white, (int)w, (int)h);
    uint8_t *out = t->bgrx;
    for (size_t i = 0, n = (size_t)w * h; i < n; i++, out += 4) {
        const uint8_t *b = on_black + i * 3, *wt = on_white + i * 3;
        int through = ((int)wt[0] - b[0] + (int)wt[1] - b[1] + (int)wt[2] - b[2]) / 3;
        int a = 255 - (through < 0 ? 0 : through > 255 ? 255 : through);
        out[0] = b[2] < a ? b[2] : (uint8_t)a;
        out[1] = b[1] < a ? b[1] : (uint8_t)a;
        out[2] = b[0] < a ? b[0] : (uint8_t)a;
        out[3] = (uint8_t)a;
    }
    return true;
}

/* BGRA layer pixels (premultiplied) over a row of BGRX ones. */
static void blend_row(uint8_t *row, const uint8_t *over, uint32_t n) {
    for (uint32_t x = 0; x < n; x++, row += 4, over += 4) {
        unsigned a = over[3];
        if (!a) continue;
        for (int k = 0; k < 3; k++) row[k] = (uint8_t)(over[k] + (row[k] * (255u - a) + 127u) / 255u);
    }
}

/* Layer pixels (BGRA, premultiplied; sw x sh) over BGRX ones (dw x dh) where
 * affine f takes them, at opacity alpha: each covered pixel takes the layer's
 * texel its centre maps back to. */
static void blit_affine(uint8_t *dst, uint32_t dw, uint32_t dh, const uint8_t *src, uint32_t sw, uint32_t sh,
                        const float *f, float alpha) {
    bool ident = f[0] == 1.0f && f[1] == 0.0f && f[2] == 0.0f && f[3] == 1.0f && f[4] == 0.0f && f[5] == 0.0f;
    if (ident && alpha >= 1.0f) {
        for (uint32_t y = 0; y < dh && y < sh; y++) blend_row(dst + (size_t)y * dw * 4, src + (size_t)y * sw * 4, dw < sw ? dw : sw);
        return;
    }
    double det = (double)f[0] * f[3] - (double)f[1] * f[2];
    if (fabs(det) < 1e-9 || alpha <= 0.0f) return;
    double i0 = f[3] / det, i1 = -f[1] / det, i2 = -f[2] / det, i3 = f[0] / det;
    double i4 = -(i0 * f[4] + i2 * f[5]), i5 = -(i1 * f[4] + i3 * f[5]);
    double xs[2] = { 0, (double)sw }, ys[2] = { 0, (double)sh }, b[4] = { 1e30, 1e30, -1e30, -1e30 };
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            double X = f[0] * xs[i] + f[2] * ys[j] + f[4], Y = f[1] * xs[i] + f[3] * ys[j] + f[5];
            if (X < b[0]) b[0] = X;
            if (Y < b[1]) b[1] = Y;
            if (X > b[2]) b[2] = X;
            if (Y > b[3]) b[3] = Y;
        }
    int x0 = b[0] < 0 ? 0 : (int)b[0], y0 = b[1] < 0 ? 0 : (int)b[1];
    int x1 = b[2] > dw ? (int)dw : (int)ceil(b[2]), y1 = b[3] > dh ? (int)dh : (int)ceil(b[3]);
    unsigned al = (unsigned)(alpha * 255.0f + 0.5f);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            double u = i0 * (x + 0.5) + i2 * (y + 0.5) + i4, v = i1 * (x + 0.5) + i3 * (y + 0.5) + i5;
            if (u < 0 || v < 0 || u >= sw || v >= sh) continue;
            const uint8_t *s = src + ((size_t)(int)v * sw + (size_t)(int)u) * 4;
            unsigned a = s[3] * al / 255u;
            if (!a) continue;
            uint8_t *d = dst + ((size_t)y * dw + (size_t)x) * 4;
            for (int k = 0; k < 3; k++) d[k] = (uint8_t)(s[k] * al / 255u + (d[k] * (255u - a) + 127u) / 255u);
        }
}

static bool cpu_present(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, const GpuOverlay *ov, uint32_t nov) {
    HDC dc = GetDC(hwnd);
    if (!dc) return false;
    if (nov) {
        /* (the rows with the layer on them, put up at once) */
        static uint8_t *comp;
        static size_t have;
        size_t need = (size_t)t->w * h * 4;
        if (have < need) { free(comp); comp = (uint8_t *)malloc(need); have = comp ? need : 0; }
        if (comp) {
            for (uint32_t y = 0; y < h; y++) {
                int64_t sy = (int64_t)src_y + y;
                uint8_t *row = comp + (size_t)y * t->w * 4;
                if (sy >= 0 && sy < t->h) memcpy(row, t->bgrx + (size_t)sy * t->w * 4, (size_t)t->w * 4);
                else memset(row, 255, (size_t)t->w * 4);
            }
            for (uint32_t k = 0; k < nov; k++) blit_affine(comp, t->w, h, ov[k].t->bgrx, ov[k].t->w, ov[k].t->h, ov[k].xf, ov[k].alpha);
            BITMAPINFO bi;
            memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
            bi.bmiHeader.biWidth = (LONG)t->w;
            bi.bmiHeader.biHeight = -(LONG)h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetDIBitsToDevice(dc, 0, 0, t->w, h, 0, 0, 0, h, comp, &bi, DIB_RGB_COLORS);
            if (t->w < w) { RECT r = { (LONG)t->w, 0, (LONG)w, (LONG)h }; FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH)); }
            ReleaseDC(hwnd, dc);
            return true;
        }
    }
    int64_t top = src_y < 0 ? 0 : src_y, bottom = (int64_t)src_y + h;
    if (bottom > t->h) bottom = t->h;
    HBRUSH white = (HBRUSH)GetStockObject(WHITE_BRUSH);
    if (bottom > top) {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = (LONG)t->w;
        bi.bmiHeader.biHeight = -(LONG)(bottom - top);
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, (int)(top - src_y), t->w, (DWORD)(bottom - top), 0, 0, 0, (UINT)(bottom - top),
                          t->bgrx + (size_t)top * t->w * 4, &bi, DIB_RGB_COLORS);
    } else {
        top = bottom = src_y;
    }
    /* What the target doesn't cover. */
    if (top > src_y) { RECT r = { 0, 0, (LONG)w, (LONG)(top - src_y) }; FillRect(dc, &r, white); }
    if (t->w < w) { RECT r = { (LONG)t->w, 0, (LONG)w, (LONG)h }; FillRect(dc, &r, white); }
    if (bottom - src_y < h) { RECT r = { 0, (LONG)(bottom - src_y), (LONG)w, (LONG)h }; FillRect(dc, &r, white); }
    ReleaseDC(hwnd, dc);
    return true;
}

static bool cpu_readback(GpuTarget *t, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h, bool alpha) {
    (void)alpha;
    if ((size_t)t->w * t->h * 4 > cap) return false;
    memcpy(out, t->bgrx, (size_t)t->w * t->h * 4);
    *w = t->w;
    *h = t->h;
    return true;
}

static const GpuBackend g_cpu = {
    "cpu", NULL, NULL, NULL, cpu_render, cpu_render_layer, cpu_target_free, cpu_present, cpu_readback, NULL, NULL, NULL,
};

/* ---- a tab's resources --------------------------------------------------------- */

static bool client_atlas(void *user, int slot, const uint8_t **pixels, int *w, int *h) {
    Client *c = (Client *)user;
    if (slot < 0 || slot >= GPU_FONT_SLOTS || !c->ns.font[slot]) return false;
    *pixels = c->atlas[slot].p.px;
    *w = (int)c->atlas[slot].p.w;
    *h = (int)c->atlas[slot].p.h;
    return true;
}

static bool client_image(void *user, int id, const uint8_t **pixels, int *w, int *h, int *ch) {
    Client *c = (Client *)user;
    if (id < 0 || id >= GPU_MAX_IMAGES || !c->ns.image[id]) return false;
    *pixels = c->images[id].p.px;
    *w = (int)c->images[id].p.w;
    *h = (int)c->images[id].p.h;
    *ch = 4;
    return true;
}

static void res_free(Res *r) {
    if (r->tex && g_be->texture_free) g_be->texture_free(r->tex);
    free(r->p.px);
    memset(r, 0, sizeof(*r));
}

/* Allocate r for w x h at bpp bytes a pixel (gpu_upload_plan said so),
 * counting it in c's bytes.  On failure r holds nothing, and the slot or
 * id stays unmarked. */
static void res_new(Client *c, Res *r, uint32_t w, uint32_t h, uint32_t bpp) {
    uint64_t bytes = (uint64_t)w * h * bpp;
    res_free(r);
    r->p.px = (uint8_t *)(bpp == 1 ? calloc(1, bytes) : malloc(bytes));
    if (!r->p.px) {
        fprintf(stderr, "[gpu] tab %u: out of memory for a %ux%u %s\n", c->tab, w, h, bpp == 1 ? "atlas" : "image");
        return;
    }
    r->p.w = w;
    r->p.h = h;
    c->bytes += bytes;
    if (g_be->texture_new) r->tex = g_be->texture_new(bpp == 4, w, h);
}

/* TG_ATLAS: rows of a font slot's atlas.  gpu_input.c (proved) reads it,
 * decides whether to replace the atlas, and marks the slot once the rows
 * are in place. */
static void upload_atlas(Client *c, const uint8_t *m, uint32_t len) {
    TgAtlas a;
    if (!gpu_atlas_parse(m, len, &a)) return;
    Res *r = &c->atlas[a.slot];
    int plan = gpu_upload_plan(&c->ns.font[a.slot], &c->bytes, &r->p, a.width, a.height, 1, true);
    if (plan == GPU_UP_DROP) return;
    if (plan == GPU_UP_NEW) { res_new(c, r, a.width, a.height, 1); c->images_changed = true; }
    if (!gpu_atlas_put(&c->ns, &r->p, &a, m, len)) return;
    if (r->tex) g_be->texture_update(r->tex, a.y0, a.rows, r->p.px + (size_t)a.y0 * a.width);
}

/* TG_IMAGE: an image, new or replaced, the same way. */
static void upload_image(Client *c, const uint8_t *m, uint32_t len) {
    TgImage t;
    if (!gpu_image_parse(m, len, &t)) return;
    Res *r = &c->images[t.id];
    int plan = gpu_upload_plan(&c->ns.image[t.id], &c->bytes, &r->p, t.width, t.height, 4, false);
    if (plan == GPU_UP_DROP) {
        fprintf(stderr, "[gpu] tab %u: over its %llu MB for resources, image %u dropped\n", c->tab,
                GPU_CLIENT_BYTES >> 20, t.id);
        return;
    }
    if (plan == GPU_UP_NEW) res_new(c, r, t.width, t.height, 4);
    if (!gpu_image_put(&c->ns, &r->p, &t, m, len)) return;
    if (r->tex) g_be->texture_update(r->tex, 0, t.height, r->p.px);
    c->images_changed = true;
}

/* ---- frames -------------------------------------------------------------------- */

static float len_px(int32_t v) { return (float)v / (float)WIRE_UNIT; }
static float unit(uint16_t v) { return (float)v / 65535.0f; }
static float uvf(uint32_t v) { return (float)((double)v / WIRE_UV_ONE); }

/* The decoded records as the rasterizers' DisplayList. */
static void to_display_list(const WireCmd *cmds, uint32_t n, const WireMask *masks, uint32_t nm, DisplayList *dl) {
    for (uint32_t i = 0; i < n; i++) {
        const WireCmd *w = &cmds[i];
        DisplayListCmd *c = &dl->cmds[i];
        memset(c, 0, sizeof(*c));
        c->type = (DisplayListCmdType)w->type;
        c->x = len_px(w->x);
        c->y = len_px(w->y);
        c->w = len_px(w->w);
        c->h = len_px(w->h);
        c->r = unit(w->r);
        c->g = unit(w->g);
        c->b = unit(w->b);
        c->a = unit(w->a);
        switch (w->type) {
        case WIRE_BORDER:
            c->u.border.x = c->x;
            c->u.border.y = c->y;
            c->u.border.w = c->w;
            c->u.border.h = c->h;
            c->u.border.thickness = len_px(w->thickness);
            break;
        case WIRE_GLYPH:
            c->u.glyph.font_slot = (uint8_t)w->ref;
            c->u.glyph.rot = (uint8_t)(w->ref >> 8 & 3);
            c->u.glyph.u0 = uvf(w->u0);
            c->u.glyph.v0 = uvf(w->v0);
            c->u.glyph.u1 = uvf(w->u1);
            c->u.glyph.v1 = uvf(w->v1);
            break;
        case WIRE_IMAGE:
            c->u.image.image_handle = (int)w->ref;
            c->u.image.u0 = uvf(w->u0);
            c->u.image.v0 = uvf(w->v0);
            c->u.image.u1 = uvf(w->u1);
            c->u.image.v1 = uvf(w->v1);
            break;
        case WIRE_MASK_BEGIN:
        case WIRE_SHADOW:
            c->u.mask_index = (int)w->ref;
            break;
        case WIRE_XFORM:
            c->u.xf[0] = uvf(w->u0) * 256.0f - 128.0f;
            c->u.xf[1] = uvf(w->v0) * 256.0f - 128.0f;
            c->u.xf[2] = uvf(w->u1) * 256.0f - 128.0f;
            c->u.xf[3] = uvf(w->v1) * 256.0f - 128.0f;
            c->u.xf[4] = c->x;
            c->u.xf[5] = c->y;
            c->x = c->y = c->w = c->h = 0.0f;
            break;
        default:
            break;
        }
    }
    for (uint32_t i = 0; i < nm; i++) {
        const WireMask *w = &masks[i];
        DisplayMask *m = &dl->masks[i];
        memset(m, 0, sizeof(*m));
        m->kind = (int)w->kind;
        m->image_handle = w->image == GPU_NO_IMAGE ? -1 : (int)w->image;
        m->x = len_px(w->x);
        m->y = len_px(w->y);
        m->w = len_px(w->w);
        m->h = len_px(w->h);
        m->ix = len_px(w->ix);
        m->iy = len_px(w->iy);
        m->iw = len_px(w->iw);
        m->ih = len_px(w->ih);
        m->repeat = (int)w->repeat;
        m->angle_deg = len_px(w->angle);
        m->nstops = (int)w->nstops;
        for (int k = 0; k < WIRE_MASK_STOPS && k < DL_MASK_STOPS; k++) {
            m->stop_pos[k] = unit(w->stop_pos[k]);
            m->stop_alpha[k] = unit(w->stop_alpha[k]);
        }
        for (int k = 0; k < 4; k++) {
            m->rx[k] = len_px(w->rx[k]);
            m->ry[k] = len_px(w->ry[k]);
            m->border[k] = len_px(w->border[k]);
            m->ex_rx[k] = len_px(w->ex_rx[k]);
            m->ex_ry[k] = len_px(w->ex_ry[k]);
        }
        m->blur = len_px(w->blur);
    }
    dl->count = (int)n;
    dl->mask_count = (int)nm;
}

static Client *client_of(uint32_t tab);

/* How far ahead of its last frame c's smooth scroll has the viewport at
 * time t (ms): where the curve is, less where that frame was along it. */
static int64_t curve_ahead(const Client *c, double t) {
    if (!c->has_curve || !c->seen_valid) return 0;
    double d = sc_at(&c->curve, t) - (double)c->seen_cum;
    return d > GPU_MAX_LIST_H ? GPU_MAX_LIST_H : d < -GPU_MAX_LIST_H ? -GPU_MAX_LIST_H : (int64_t)llround(d);
}

/* The row of c's layer at the top of its viewport at time t: where its last
 * frame put the viewport, moved by the scrolls the tab hadn't seen
 * (gpu_input.c) and by its smooth scroll's curve, in the page. */
static int32_t layer_row(const Client *c, double t) {
    int64_t y = gpu_view_y(&c->at, c->scrolls, c->nscrolls);
    int64_t ahead = curve_ahead(c, t);
    if (ahead) {
        int64_t max = c->at.content_h > c->at.view_h ? (int64_t)c->at.content_h - c->at.view_h : 0;
        y += ahead;
        y = y < 0 ? 0 : y > max ? max : y;
    }
    int64_t r = y - (int64_t)c->at.origin_y;
    return r < -GPU_MAX_LIST_H ? -GPU_MAX_LIST_H : r > GPU_MAX_LIST_H ? GPU_MAX_LIST_H : (int32_t)r;
}

/* CYBER_TAB_CPU=1: where this process's time goes (wall ms, by kind of
 * work), printed when it quits. */
enum { ST_FRAME, ST_ATLAS, ST_IMAGE, ST_PRESENT, ST_SHOT, ST_N };
static double g_stat_ms[ST_N];
static unsigned g_stat_n[ST_N];
static double stat_now(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
static void stat_add(int k, double t0) { g_stat_ms[k] += stat_now() - t0; g_stat_n[k]++; }
/* CYBER_TRACE_STEPS=1: a timestamped line for each frame and present. */
static bool gpu_trace(void) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_TRACE_STEPS") ? 1 : 0;
    return on;
}
static void stat_print(void) {
    static const char *names[ST_N] = { "frames", "atlases", "images", "presents", "shots" };
    if (!getenv("CYBER_TAB_CPU")) return;
    for (int k = 0; k < ST_N; k++)
        fprintf(stderr, "[gpu] %s: %u, %.0f ms\n", names[k], g_stat_n[k], g_stat_ms[k]);
    fflush(stderr);
}

/* The row of c's layer a window h high shows now: scrolled ahead of the
 * tab, no further than its layer goes (what it hasn't drawn yet not shown
 * blank). */
static int32_t shown_row(const Client *c, uint32_t h, double t) {
    /* (in the window of the list drawn: no further than it, what it hasn't
     * drawn yet not shown blank) */
    int32_t row = layer_row(c, t) - c->ras_y;
    int64_t most = (int64_t)c->height - (int64_t)h;
    if (most < 0) most = 0;
    if (row > most) row = (int32_t)most;
    if (row < 0) row = 0;
    return row;
}

static void mark_dirty(uint32_t tab) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].hwnd && g_windows[i].tab == tab) g_windows[i].dirty = true;
}

/* What c shows over its layer now, at time t with its viewport at page row
 * view_y: its animations, each where its samples have it, then what stays
 * put; how many. */
static uint32_t overlays(Client *c, double t, int64_t view_y, GpuOverlay *ov, uint32_t cap) {
    uint32_t n = 0;
    for (int k = 0; k < TG_ANIM_MAX && n < cap; k++) {
        struct AnimLayer *L = &c->anims[c->anim_cur][k];
        if (!L->live || !L->t) continue;
        double ph = fmod(t - L->a.t0, L->a.cycle_ms);
        if (ph < 0) ph += L->a.cycle_ms;
        double pos = ph / L->a.cycle_ms * L->a.n;
        uint32_t i0 = (uint32_t)pos % L->a.n, i1 = (i0 + 1) % L->a.n;
        float fr = (float)(pos - floor(pos)), m[7];
        for (int q = 0; q < 7; q++) m[q] = L->s[i0][q] + (L->s[i1][q] - L->s[i0][q]) * fr;
        /* (the layer's pixels to the page, where the animation has them then, to the window) */
        GpuOverlay *o = &ov[n++];
        o->t = L->t;
        o->xf[0] = m[0]; o->xf[1] = m[1]; o->xf[2] = m[2]; o->xf[3] = m[3];
        o->xf[4] = m[0] * (float)L->a.x + m[2] * (float)L->a.y + m[4];
        o->xf[5] = m[1] * (float)L->a.x + m[3] * (float)L->a.y + m[5] - (float)view_y;
        o->alpha = m[6] < 0 ? 0.0f : m[6] > 1 ? 1.0f : m[6];
        o->smooth = true;
    }
    if (c->layer_shown && n < cap) {
        GpuOverlay *o = &ov[n++];
        memset(o, 0, sizeof(*o));
        o->t = c->layer[c->layer_shown - 1];
        o->xf[0] = o->xf[3] = 1.0f;
        o->alpha = 1.0f;
    }
    return n;
}

/* While the page scrolls ahead of the tab: the window drawn moved before
 * the viewport reaches its edge, the next one drawn into back a band at a
 * time (a sixth of it a frame), then the two swapped; true while one is
 * being drawn.  (As Chrome's compositor rasters the tiles a scroll is
 * coming to from the display list it has, whatever the page's thread is
 * doing.) */
static GpuTexture **g_atlases, **g_images;
static const DisplayList *window_list(const Client *c, int32_t dy, uint32_t h, uint32_t from);
static int32_t window_top(const Client *c, int64_t y, uint32_t h, int dir);
static bool raster_ahead(Client *c, double now) {
    if (!c->kept_ok || !c->target || !c->height || c->height >= c->at.height) return false;
    uint32_t wh = c->height, vh = c->at.view_h;
    int64_t at = layer_row(c, now);
    /* (where the scroll is going: its curve's end) */
    int64_t to = at;
    int dir = 0;
    if (c->has_curve && c->seen_valid) {
        int64_t max = c->at.content_h > c->at.view_h ? (int64_t)c->at.content_h - c->at.view_h : 0;
        int64_t y = gpu_view_y(&c->at, c->scrolls, c->nscrolls) + llround(c->curve.to - (double)c->seen_cum);
        y = y < 0 ? 0 : y > max ? max : y;
        to = y - (int64_t)c->at.origin_y;
        dir = to > at ? 1 : to < at ? -1 : 0;
    }
    if (!c->back_on) {
        int64_t lo = to < at ? to : at, hi = (to > at ? to : at) + vh;
        /* (a viewport to spare the way it is going; the other way, only what
         * is shown now) */
        int64_t margin = vh;
        bool at_top = c->ras_y == 0, at_end = c->ras_y + (int64_t)wh >= (int64_t)c->at.height;
        bool top_ok = at_top || lo >= c->ras_y + (dir < 0 ? margin : 0);
        bool bottom_ok = at_end || hi <= c->ras_y + (int64_t)wh - (dir > 0 ? margin : 0);
        if (top_ok && bottom_ok) return false;
        /* (the next: what is shown now in it, as much as it holds the way it goes) */
        int32_t ny = window_top(c, dir > 0 ? at : dir < 0 ? to : at, wh, dir);
        if (dir > 0 && ny > at) ny = (int32_t)at;
        if (dir < 0 && ny + (int64_t)wh < at + vh) ny = (int32_t)(at + vh - wh);
        if (ny < 0) ny = 0;
        if (ny == c->ras_y) return false;
        c->back_y = ny;
        c->back_done = 0;
        c->back_on = true;
    }
    if (!g_be->set_damage) { c->back_on = false; return false; }
    /* (about 600 rows a frame: a wide window's half was 5 ms, a frame lost each) */
    uint32_t band = wh / 6 + 1;
    if (band < 256) band = 256;
    /* (the band's records alone: the rest of the window's cost as much to pass over as to draw) */
    uint32_t bend = c->back_done + band > wh ? wh : c->back_done + band;
    const DisplayList *wl = window_list(c, c->back_y, bend, c->back_done);
    if (!wl) { c->back_on = false; return false; }
    int32_t r[4] = { 0, (int32_t)c->back_done, (int32_t)c->width, (int32_t)(c->back_done + band > wh ? wh : c->back_done + band) };
    RasterResources res = { client_atlas, client_image, c };
    double t0 = stat_now();
    /* (the first band makes it, the size the window is) */
    bool ok;
    if (c->back_done == 0) {
        g_be->set_damage(r);
        ok = g_be->render(&c->back, c->width, wh, wl, g_atlases, g_images, &res);
        g_be->set_damage(NULL);
    } else {
        g_be->set_damage(r);
        ok = g_be->render(&c->back, c->width, wh, wl, g_atlases, g_images, &res);
        g_be->set_damage(NULL);
    }
    if (!ok) { c->back_on = false; return false; }
    c->back_done += band;
    if (gpu_trace()) fprintf(stderr, "[gpu] window at row %d: band to %u of %u drawn in %.1f ms\n", c->back_y, c->back_done > wh ? wh : c->back_done, wh, stat_now() - t0);
    if (c->back_done >= wh) {
        GpuTarget *t = c->target;
        c->target = c->back;
        c->back = t;
        c->ras_y = c->back_y;
        c->back_on = false;
        mark_dirty(c->tab);
    }
    return true;
}

static bool anims_live(const Client *c) {
    for (int k = 0; k < TG_ANIM_MAX; k++) if (c->anims[c->anim_cur][k].live) return true;
    return false;
}

static double g_show_at;           /* (wait_vsync: when the next presented frame is shown) */
static double g_last_vsync, g_period = 1000.0 / 60.0;   /* (wait_vsync's: when it last returned, the display's refresh) */
static bool g_moving;               /* (something moved at vsync the last time round) */

/* Present every window with something new to show. */
static void present_dirty(void) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Window *w = &g_windows[i];
        if (!w->hwnd || !w->dirty) continue;
        w->dirty = false;
        Client *c = client_of(w->tab);
        if (!c || !c->target) continue;
        double t0 = stat_now();
        /* (what moves, where it is when this frame is shown: paced at vsync, the
         * vblank wait_vsync found; else now) */
        double ts = g_show_at >= t0 ? g_show_at : t0;
        int32_t row = shown_row(c, w->h, ts);
        GpuOverlay ov[TG_ANIM_MAX + 1];
        uint32_t nov = overlays(c, ts, (int64_t)row + c->ras_y + c->at.origin_y, ov, TG_ANIM_MAX + 1);
        bool over = nov > 0;
        bool presented = g_be->present(w->hwnd, w->w, w->h, c->target, row, ov, nov);
        stat_add(ST_PRESENT, t0);
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f present row %d (page y %d; %u scrolls ahead, curve %lld ahead [frame y %u seq %u, seen %lld, to %.0f, %u steps]%s): %.1f ms\n", t0, row, (int)(row + (int64_t)c->ras_y + (int64_t)c->at.origin_y), c->nscrolls, (long long)curve_ahead(c, t0), c->at.scroll_y, c->at.scroll_seq, (long long)c->seen_cum, c->curve.to, c->nsteps, over ? ", overlays" : "", stat_now() - t0);
        if (presented && !w->shown) {
            w->shown = true;
            GuShown s = { c->tab, (uint64_t)(uintptr_t)w->hwnd };
            if (g_have_ui) big_send(&g_ui, GU_SHOWN, &s, sizeof(s), NULL, 0, NULL, 0, 100);
        }
    }
}

/* A TG_FRAME's (or TG_LAYER's) list, decoded against this tab's namespace,
 * into *dl; its header as it came (head, for placing) and as decoded (f).
 * The textures the list's resources have, by font slot and image id. */
static GpuTexture **g_atlases, **g_images;
static bool decode_list(Client *c, const uint8_t *m, uint32_t len, GpuFrame *head_out, GpuFrame *f_out, DisplayList **dl_out) {
    static WireCmd *cmds;
    static uint8_t *levels;
    static WireMask *masks;
    static uint32_t cmd_cap, mask_cap;
    static DisplayList dl;
    GpuFrame head;                      /* the header as it came (gpu_input.c), for allocating and placing */
    if (!gpu_frame_header(m, len, &head)) {
        if (len < WIRE_FRAME_BYTES) fprintf(stderr, "[gpu] tab %u: malformed frame (%u bytes)\n", c->tab, len);
        return false;
    }
    uint32_t in_cmds = head.ncmds, in_masks = head.nmasks;
    if (cmd_cap < in_cmds + GPU_MAX_DEPTH) {
        cmd_cap = in_cmds + GPU_MAX_DEPTH;
        cmds = (WireCmd *)realloc(cmds, (size_t)cmd_cap * sizeof(WireCmd));
        levels = (uint8_t *)realloc(levels, cmd_cap);
        dl.cmds = (DisplayListCmd *)realloc(dl.cmds, (size_t)cmd_cap * sizeof(DisplayListCmd));
        if (!cmds || !levels || !dl.cmds) { cmd_cap = 0; return false; }
    }
    if (mask_cap < in_masks || !masks) {
        mask_cap = in_masks ? in_masks : 1;
        masks = (WireMask *)realloc(masks, (size_t)mask_cap * sizeof(WireMask));
        dl.masks = (DisplayMask *)realloc(dl.masks, (size_t)mask_cap * sizeof(DisplayMask));
        if (!masks || !dl.masks) { mask_cap = 0; return false; }
    }
    GpuFrame f;
    uint32_t n = 0, nm = 0;
    if (!gpu_decode(m, len, &c->ns, &f, cmds, levels, cmd_cap, &n, masks, mask_cap, &nm)) {
        fprintf(stderr, "[gpu] tab %u: malformed frame (%u bytes)\n", c->tab, len);
        return false;
    }
    to_display_list(cmds, n, masks, nm, &dl);
    if (!g_atlases) {
        g_atlases = (GpuTexture **)calloc(GPU_FONT_SLOTS, sizeof(*g_atlases));
        g_images = (GpuTexture **)calloc(GPU_MAX_IMAGES, sizeof(*g_images));
        if (!g_atlases || !g_images) return false;
    }
    for (int i = 0; i < GPU_FONT_SLOTS; i++) g_atlases[i] = c->ns.font[i] ? c->atlas[i].tex : NULL;
    for (int i = 0; i < GPU_MAX_IMAGES; i++) g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
    *head_out = head;
    *f_out = f;
    *dl_out = &dl;
    return true;
}

/* TG_LAYER: drawn into the target the next frame takes. */
static void layer(Client *c, const uint8_t *m, uint32_t len) {
    GpuFrame head, f;
    DisplayList *dl;
    if (!decode_list(c, m, len, &head, &f, &dl)) return;
    int nx = c->layer_shown == 1 ? 1 : 0;
    RasterResources res = { client_atlas, client_image, c };
    if (f.height > GPU_MAX_H) return;
    c->layer_ok[nx] = g_be->render_layer(&c->layer[nx], f.width, f.height, dl, g_atlases, g_images, &res);
    c->layer_frame[nx] = f.frame;
}

/* TG_ANIM: an animation the compositor runs, for the next frame (in range,
 * or nothing: its numbers are the tab's to choose, not ours to trust). */
static void anim_header(Client *c, const uint8_t *m, uint32_t len) {
    c->anim_pending = 0;
    if (len < sizeof(TgAnim)) return;
    TgAnim a;
    memcpy(&a, m, sizeof(a));
    if (a.id < 1 || a.id > TG_ANIM_MAX || a.n < 2 || a.n > TG_ANIM_SAMPLES || len != sizeof(TgAnim) + a.n * 7 * sizeof(float) ||
        a.w < 1 || a.h < 1 || a.w > 4096 || a.h > 4096 || !(a.cycle_ms >= 16.0 && a.cycle_ms <= 1e7) || !(a.t0 == a.t0))
        return;
    int nx = 1 - c->anim_cur;
    if (c->anim_next_frame != a.frame) {
        for (int k = 0; k < TG_ANIM_MAX; k++) c->anims[nx][k].live = false;
        c->anim_next_frame = a.frame;
    }
    struct AnimLayer *L = &c->anims[nx][a.id - 1];
    L->a = a;
    memcpy(L->s, m + sizeof(TgAnim), a.n * 7 * sizeof(float));
    for (uint32_t j = 0; j < a.n; j++)
        for (int q = 0; q < 7; q++) {
            float v = L->s[j][q];
            if (!(v == v) || v > 1e6f || v < -1e6f) return;
        }
    L->live = false;
    c->anim_pending = a.id;
}

/* TG_ANIM_LIST: the last TG_ANIM's layer, drawn. */
static void anim_list(Client *c, const uint8_t *m, uint32_t len) {
    uint32_t id = c->anim_pending;
    c->anim_pending = 0;
    if (!id) return;
    GpuFrame head, f;
    DisplayList *dl;
    if (!decode_list(c, m, len, &head, &f, &dl)) return;
    struct AnimLayer *L = &c->anims[1 - c->anim_cur][id - 1];
    if (f.width != L->a.w || f.height != L->a.h || f.height > GPU_MAX_H) return;
    RasterResources res = { client_atlas, client_image, c };
    L->live = g_be->render_layer(&L->t, f.width, f.height, dl, g_atlases, g_images, &res);
}

/* (the kept list moved up by dy, without what lies wholly outside rows
 * [0, h): what draws a window of it, as the tab's shift_frame moves its
 * page's; one at a time, for the client and row it was last made for) */
static DisplayList g_win;
static int g_win_cap, g_win_mcap;
static const Client *g_win_for;
static int32_t g_win_y;
static uint32_t g_win_h, g_win_from, g_win_gen, g_kept_gen;
/* (from: rows before it left out too, a band's list) */
static const DisplayList *window_list(const Client *c, int32_t dy, uint32_t h, uint32_t from) {
    if (g_win_for == c && g_win_y == dy && g_win_h == h && g_win_from == from && g_win_gen == g_kept_gen) return &g_win;
    const DisplayList *dl = &c->kept;
    if (g_win_cap < dl->count) {
        DisplayListCmd *n = (DisplayListCmd *)realloc(g_win.cmds, (size_t)dl->count * sizeof(*n));
        if (!n) return NULL;
        g_win.cmds = n;
        g_win_cap = dl->count;
    }
    if (g_win_mcap < dl->mask_count) {
        DisplayMask *n = (DisplayMask *)realloc(g_win.masks, (size_t)dl->mask_count * sizeof(*n));
        if (!n) return NULL;
        g_win.masks = n;
        g_win_mcap = dl->mask_count;
    }
    static unsigned char *xf_keep;
    static int xf_keep_cap;
    if (xf_keep_cap < dl->mask_count) {
        unsigned char *n = (unsigned char *)realloc(xf_keep, (size_t)dl->mask_count);
        if (!n) return NULL;
        xf_keep = n;
        xf_keep_cap = dl->mask_count;
    }
    if (dl->mask_count) memset(xf_keep, 0, (size_t)dl->mask_count);
    float fy = (float)dy;
    bool xf_on = false;
    int n = 0;
    for (int i = 0; i < dl->count; i++) {
        DisplayListCmd q = dl->cmds[i];
        if (q.type == DL_XFORM) {
            const float *f = q.u.xf;
            xf_on = !(f[0] == 1.0f && f[1] == 0.0f && f[2] == 0.0f && f[3] == 1.0f && f[4] == 0.0f && f[5] == 0.0f);
            if (xf_on) q.u.xf[5] -= fy;
            g_win.cmds[n++] = q;
            continue;
        }
        if (xf_on) {
            if ((q.type == DL_MASK_BEGIN || q.type == DL_SHADOW) && q.u.mask_index >= 0 && q.u.mask_index < dl->mask_count) {
                xf_keep[q.u.mask_index] = 1;
                const DisplayMask *hm = &dl->masks[q.u.mask_index];
                for (int k = 1; hm->kind == 12 && k <= hm->nstops && q.u.mask_index + k < dl->mask_count; k++) xf_keep[q.u.mask_index + k] = 1;
            }
            g_win.cmds[n++] = q;
            continue;
        }
        q.y -= fy;
        bool bracket = q.type == DL_MASK_BEGIN || q.type == DL_MASK_END;
        if (!bracket && (q.y + q.h < (float)from - 2.0f || q.y > (float)h)) continue;
        if (q.type == DL_BORDER) q.u.border.y -= fy;
        g_win.cmds[n++] = q;
    }
    for (int i = 0; i < dl->mask_count; i++) {
        DisplayMask mk = dl->masks[i];
        if (!xf_keep[i]) { mk.y -= fy; mk.iy -= fy; }
        g_win.masks[i] = mk;
    }
    g_win.count = n;
    g_win.capacity = g_win_cap;
    g_win.mask_count = dl->mask_count;
    g_win.mask_capacity = g_win_mcap;
    g_win_for = c;
    g_win_y = dy;
    g_win_h = h;
    g_win_from = from;
    g_win_gen = g_kept_gen;
    return &g_win;
}

static bool keep_list(Client *c, const DisplayList *dl) {
    if (c->kept_cap < dl->count) {
        DisplayListCmd *n = (DisplayListCmd *)realloc(c->kept.cmds, (size_t)dl->count * sizeof(*n));
        if (!n) return c->kept_ok = false;
        c->kept.cmds = n;
        c->kept_cap = dl->count;
    }
    if (c->kept_mcap < dl->mask_count) {
        DisplayMask *n = (DisplayMask *)realloc(c->kept.masks, (size_t)dl->mask_count * sizeof(*n));
        if (!n) return c->kept_ok = false;
        c->kept.masks = n;
        c->kept_mcap = dl->mask_count;
    }
    if (dl->count) memcpy(c->kept.cmds, dl->cmds, (size_t)dl->count * sizeof(*dl->cmds));
    if (dl->mask_count) memcpy(c->kept.masks, dl->masks, (size_t)dl->mask_count * sizeof(*dl->masks));
    c->kept.count = dl->count;
    c->kept.capacity = c->kept_cap;
    c->kept.mask_count = dl->mask_count;
    c->kept.mask_capacity = c->kept_mcap;
    g_kept_gen++;
    return c->kept_ok = true;
}

/* How many rows of the list a window draws (three viewports, the GPU's
 * largest image at most, the list's all if less). */
static uint32_t window_rows(uint32_t list_h, uint32_t view_h) {
    uint32_t h = view_h * 3;
    if (h > GPU_MAX_H) h = GPU_MAX_H;
    if (h < view_h) h = view_h;
    return h > list_h ? list_h : h;
}

/* The window's top for a viewport at list row y, the way it is going:
 * most of the rest ahead. */
static int32_t window_top(const Client *c, int64_t y, uint32_t h, int dir) {
    int64_t vh = c->at.view_h, spare = (int64_t)h - vh;
    if (spare < 0) spare = 0;
    int64_t top = dir > 0 ? y - spare / 10 : dir < 0 ? y - spare * 9 / 10 : y - spare / 2;
    int64_t max = (int64_t)c->at.height - h;
    if (top > max) top = max;
    if (top < 0) top = 0;
    return (int32_t)top;
}

/* TG_FRAME: decode against this tab's namespace, draw, present, answer. */
static void frame(Client *c, const uint8_t *m, uint32_t len) {
    GpuFrame head, f;
    DisplayList *dl;
    double td = stat_now();
    if (!decode_list(c, m, len, &head, &f, &dl)) return;
    RasterResources res = { client_atlas, client_image, c };
    double tr = stat_now();
    /* (only what changed since the last frame, when the tab says what that
     * is and the layer is where and as big as it was) */
    /* (the window drawn of it: where the last was, if the list is where it
     * was and the window still holds the viewport; else around it) */
    uint32_t wh = window_rows(f.height, head.view_h ? head.view_h : f.height);
    bool same_place = c->kept_ok && c->target && c->width == f.width && c->at.origin_y == head.origin_y && c->at.height == f.height && c->height == wh;
    c->at.view_h = head.view_h;
    c->at.height = f.height;
    /* (around what is shown: where this frame has the viewport, moved by as
     * much of the smooth scroll as it hasn't had yet; the tab can be far
     * behind the screen) */
    int64_t vrow = (int64_t)head.scroll_y - head.origin_y;
    if (c->has_curve && c->seen_valid) {
        int64_t seen = c->seen_cum;
        for (uint32_t i = 0; i < c->nsteps; i++) {
            uint32_t d = c->steps[i].seq - head.scroll_seq;
            if (!(d != 0 && d < 0x80000000u)) seen = c->steps[i].cum;
        }
        vrow += llround(sc_at(&c->curve, stat_now()) - (double)seen);
        if (vrow > (int64_t)f.height - (int64_t)head.view_h) vrow = (int64_t)f.height - (int64_t)head.view_h;
        if (vrow < 0) vrow = 0;
    }
    int32_t ry = same_place ? c->ras_y : window_top(c, vrow, wh, 0);
    if (same_place && (vrow < ry || vrow + head.view_h > (int64_t)ry + wh)) { ry = window_top(c, vrow, wh, 0); same_place = false; }
    bool partial = c->has_damage && c->damage.frame == f.frame && same_place && g_be->set_damage && !c->images_changed;
    c->has_damage = false;
    c->images_changed = false;
    keep_list(c, dl);
    c->back_on = false;                 /* (a new list: the next window is drawn from it) */
    const DisplayList *wl = c->kept_ok ? window_list(c, ry, wh, 0) : NULL;
    if (!wl) { ry = 0; wh = f.height > GPU_MAX_H ? GPU_MAX_H : f.height; wl = dl; }
    bool drawn;
    if (partial && (c->damage.x1 <= c->damage.x0 || c->damage.y1 <= c->damage.y0 || c->damage.y1 <= ry || c->damage.y0 >= ry + (int32_t)wh)) {
        drawn = true;                   /* (nothing changed in the window) */
    } else if (partial) {
        int32_t r[4] = { c->damage.x0, c->damage.y0 - ry, c->damage.x1, c->damage.y1 - ry };
        g_be->set_damage(r);
        drawn = g_be->render(&c->target, f.width, wh, wl, g_atlases, g_images, &res);
        g_be->set_damage(NULL);
    } else {
        drawn = g_be->render(&c->target, f.width, wh, wl, g_atlases, g_images, &res);
    }
    if (drawn) c->ras_y = ry;
    if (gpu_trace() && partial) fprintf(stderr, "[gpu] frame %u: only %d,%d - %d,%d drawn\n", f.frame, c->damage.x0, c->damage.y0, c->damage.x1, c->damage.y1);
    if (gpu_trace()) fprintf(stderr, "[gpu] frame %u: decoded %d records in %.1f ms, drawn %ux%u in %.1f ms\n", f.frame, dl->count, tr - td, f.width, f.height, stat_now() - tr);
    if (drawn) {
        c->width = f.width;
        c->height = wh;                 /* (the window's rows; the list's, at.height) */
        /* The layer's place: the header's last five numbers, which the
         * decoder leaves alone (they are only clamped where they are used,
         * gpu_layer_row). */
        c->at = head;
        c->at.width = f.width;
        c->at.height = f.height;
        /* (what stays put in it: its layer, if the tab sent one just before) */
        bool keep_fixed = c->keep.frame == f.frame && (c->keep.what & TG_KEEP_FIXED);
        bool keep_anims = c->keep.frame == f.frame && (c->keep.what & TG_KEEP_ANIMS);
        int nx = c->layer_shown == 1 ? 1 : 0;
        if (!keep_fixed) c->layer_shown = c->layer_ok[nx] && c->layer_frame[nx] == f.frame ? nx + 1 : 0;
        c->layer_ok[nx] = false;
        /* (its animations: those the tab sent just before it, or the last
         * frame's kept, else none) */
        if (keep_anims) { }
        else if (c->anim_next_frame == f.frame) c->anim_cur = 1 - c->anim_cur;
        else for (int k = 0; k < TG_ANIM_MAX; k++) c->anims[c->anim_cur][k].live = false;
        for (int k = 0; k < TG_ANIM_MAX; k++) c->anims[1 - c->anim_cur][k].live = false;
        c->anim_next_frame = 0;
        /* The scrolls this frame has seen are in its scroll_y; so is the
         * smooth scroll as far as the last of its steps it had. */
        c->nscrolls = gpu_scrolls_seen(c->scrolls, c->nscrolls, head.scroll_seq);
        uint32_t keep = 0;
        for (uint32_t i = 0; i < c->nsteps; i++) {
            uint32_t d = c->steps[i].seq - head.scroll_seq;
            if (d != 0 && d < 0x80000000u) c->steps[keep++] = c->steps[i];
            else c->seen_cum = c->steps[i].cum;
        }
        c->nsteps = keep;
        mark_dirty(c->tab);
    }
    static int crash_after = -1;
    if (crash_after < 0) crash_after = getenv("CYBER_GPU_CRASH_TEST") ? atoi(getenv("CYBER_GPU_CRASH_TEST")) : 0;
    static int frames;
    if (crash_after > 0 && ++frames >= crash_after) {
        fprintf(stderr, "[gpu] CYBER_GPU_CRASH_TEST: ending after %d frames\n", frames);
        fflush(stderr);
        ExitProcess(3);
    }
    GtFrameDone d = { f.frame };
    big_send(&c->chan, GT_FRAME_DONE, &d, sizeof(d), NULL, 0, NULL, 0, 1000);
}

static void client_message(Client *c) {
    switch (c->rx.type) {
    case TG_FRAME: {
        double t0 = stat_now();
        frame(c, c->rx.buf, c->rx.total);
        stat_add(ST_FRAME, t0);
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f frame %u (%u bytes): %.1f ms\n", t0, c->at.frame, c->rx.total, stat_now() - t0);
        break;
    }
    case TG_ATLAS: { double t0 = stat_now(); upload_atlas(c, c->rx.buf, c->rx.total); stat_add(ST_ATLAS, t0); break; }
    case TG_IMAGE: { double t0 = stat_now(); upload_image(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); break; }
    case TG_LAYER: layer(c, c->rx.buf, c->rx.total); break;
    case TG_ANIM: anim_header(c, c->rx.buf, c->rx.total); break;
    case TG_ANIM_LIST: anim_list(c, c->rx.buf, c->rx.total); break;
    case TG_KEEP:
        if (c->rx.total == sizeof(TgKeep)) memcpy(&c->keep, c->rx.buf, sizeof(TgKeep));
        break;
    case TG_DAMAGE:
        if (c->rx.total == sizeof(TgDamage)) {
            memcpy(&c->damage, c->rx.buf, sizeof(TgDamage));
            c->has_damage = true;
        }
        break;
    default: break;
    }
}

static Client *client_of(uint32_t tab) {
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_clients[i] && g_clients[i]->tab == tab) return g_clients[i];
    return NULL;
}

/* ---- the UI ---------------------------------------------------------------------- */

static Window *window_of(HWND hwnd) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (hwnd && g_windows[i].hwnd == hwnd) return &g_windows[i];
    return NULL;
}

static void ui_message(void) {
    if (g_ui_rx.type == UG_WINDOW && g_ui_rx.total == sizeof(UgWindow)) {
        UgWindow u;
        memcpy(&u, g_ui_rx.buf, sizeof(u));
        HWND hwnd = (HWND)(uintptr_t)u.hwnd;
        Window *w = window_of(hwnd);
        if (u.width == 0 && u.height == 0) {
            /* The window is gone. */
            if (w) {
                if (g_be->window_gone) g_be->window_gone(hwnd);
                memset(w, 0, sizeof(*w));
            }
            return;
        }
        if (!hwnd || !IsWindow(hwnd)) return;
        for (int i = 0; i < MAX_WINDOWS && !w; i++)
            if (!g_windows[i].hwnd) {
                w = &g_windows[i];
                memset(w, 0, sizeof(*w));
                w->hwnd = hwnd;
            }
        if (!w) return;
        if (u.tab != w->tab) w->shown = false;
        w->tab = u.tab;
        w->w = u.width < GPU_MAX_W ? u.width : GPU_MAX_W;
        w->h = u.height < GPU_MAX_H ? u.height : GPU_MAX_H;
        w->dirty = true;
    } else if (g_ui_rx.type == UG_SCROLL && g_ui_rx.total == sizeof(UgScroll)) {
        UgScroll q;
        memcpy(&q, g_ui_rx.buf, sizeof(q));
        Client *c = client_of(q.tab);
        if (!c) return;
        if (q.anim) {
            /* (a step of the smooth scroll: the curve moves the content; it
             * says how far along it the tab will be once it has it) */
            if (!c->seen_valid) { c->seen_cum = q.cum - q.dy; c->seen_valid = true; }
            if (c->nsteps == GPU_MAX_STEPS) {
                /* (the tab far behind: the oldest forgotten, but not taken as
                 * seen, which put the screen back by it: the next frame that
                 * has a later one says where the tab is) */
                memmove(&c->steps[0], &c->steps[1], (GPU_MAX_STEPS - 1) * sizeof(c->steps[0]));
                c->nsteps--;
            }
            c->steps[c->nsteps].seq = q.seq;
            c->steps[c->nsteps].cum = q.cum;
            c->nsteps++;
            return;
        }
        uint32_t cap = (uint32_t)(sizeof(c->scrolls) / sizeof(c->scrolls[0]));
        if (c->nscrolls == cap) {
            /* The tab is far behind: forget the oldest (its next frame
             * puts the viewport right). */
            memmove(&c->scrolls[0], &c->scrolls[1], (cap - 1) * sizeof(c->scrolls[0]));
            c->nscrolls--;
        }
        c->scrolls[c->nscrolls].seq = q.seq;
        c->scrolls[c->nscrolls].dy = q.dy < -GPU_COORD_MAX ? -GPU_COORD_MAX : q.dy > GPU_COORD_MAX ? GPU_COORD_MAX : q.dy;
        c->nscrolls++;
        mark_dirty(c->tab);
    } else if (g_ui_rx.type == UG_SCROLL_CURVE && g_ui_rx.total == sizeof(UgScrollCurve)) {
        UgScrollCurve q;
        memcpy(&q, g_ui_rx.buf, sizeof(q));
        Client *c = client_of(q.tab);
        if (!c) return;
        ScrollCurve k = { q.t0, q.dur, q.from, q.to, q.x1, q.y1, q.x2, q.y2 };
        /* (in range: a curve's numbers are the UI's to choose, not ours to trust) */
        if (!(k.dur >= 0.0 && k.dur <= 10000.0 && fabs(k.from) < 1e15 && fabs(k.to) < 1e15 && fabs(k.x1) <= 100.0 && k.y1 > 0.0 &&
              k.x2 >= 0.0 && k.x2 <= 1.0 && fabs(k.y1) <= 10.0 && fabs(k.y2) <= 10.0 && k.t0 == k.t0))
            return;
        if (!c->seen_valid) { c->seen_cum = llround(k.from); c->seen_valid = true; }   /* (what came before it, the tab has) */
        c->curve = k;
        c->has_curve = true;
        mark_dirty(c->tab);
    } else if (g_ui_rx.type == UG_SHOT && g_ui_rx.total == sizeof(UgShot)) {
        /* What the window shows: its rows of the layer, white where it has none. */
        UgShot q;
        memcpy(&q, g_ui_rx.buf, sizeof(q));
        Window *w = window_of((HWND)(uintptr_t)q.hwnd);
        Client *c = w ? client_of(w->tab) : NULL;
        /* (the frames the tab sent first: it may have sent its last one
         * before what made the UI ask, on its own channel) */
        while (c && big_recv(&c->chan, &c->rx) > 0) client_message(c);
        /* (kept from shot to shot: fresh buffers were a thousand page faults each) */
        static uint8_t *px, *out, *rle;
        static size_t px_have, out_have, rle_have;
        double t0 = stat_now();
        GuShot s = { 0, 0 };
        if (c && c->target && w->h) {
            size_t px_cap = (size_t)c->width * c->height * 4, out_cap = (size_t)c->width * w->h * 4;
            if (px_have < px_cap) { free(px); px = (uint8_t *)malloc(px_cap); px_have = px ? px_cap : 0; }
            if (out_have < out_cap) { free(out); out = (uint8_t *)malloc(out_cap); out_have = out ? out_cap : 0; }
            uint32_t tw = 0, th = 0;
            /* (The target can differ from the tab's size, if a resize was
             * made and its render failed: the readback is refused then, and
             * out is only ever written c->width wide.) */
            if (px && out && g_be->readback(c->target, px, px_cap, &tw, &th, false) && tw == c->width) {
                int32_t row = shown_row(c, w->h, stat_now());
                memset(out, 255, (size_t)tw * w->h * 4);
                for (uint32_t y = 0; y < w->h; y++) {
                    int64_t sy = (int64_t)row + y;
                    if (sy >= 0 && sy < th) memcpy(out + (size_t)y * tw * 4, px + (size_t)sy * tw * 4, (size_t)tw * 4);
                }
                /* (what is over it, as presenting shows it) */
                GpuOverlay ov[TG_ANIM_MAX + 1];
                uint32_t nov = overlays(c, stat_now(), (int64_t)row + c->ras_y + c->at.origin_y, ov, TG_ANIM_MAX + 1);
                for (uint32_t k = 0; k < nov; k++) {
                    uint32_t lw = 0, lh = 0;
                    if (g_be->readback(ov[k].t, px, px_cap, &lw, &lh, true)) blit_affine(out, tw, w->h, px, lw, lh, ov[k].xf, ov[k].alpha);
                }
                s.width = tw;
                s.height = w->h;
            }
        }
        if (q.rle && s.width) {
            /* (as the .rle file: "CBRL", width, height, then runs of a uint16 count and B, G, R;
             * a reftest's page is mostly flat color, so kilobytes cross, not megabytes) */
            size_t n = (size_t)s.width * s.height, cap = 12 + n * 5, k = 12;
            if (rle_have < cap) { free(rle); rle = (uint8_t *)malloc(cap); rle_have = rle ? cap : 0; }
            if (rle) {
                memcpy(rle, "CBRL", 4);
                memcpy(rle + 4, &s.width, 4);
                memcpy(rle + 8, &s.height, 4);
                const uint32_t *p = (const uint32_t *)out;
                for (size_t i = 0; i < n;) {
                    uint32_t col = p[i] & 0xFFFFFFu;
                    size_t j = i + 1;
                    while (j < n && j - i < 65535 && (p[j] & 0xFFFFFFu) == col) j++;
                    uint16_t count = (uint16_t)(j - i);
                    memcpy(rle + k, &count, 2);
                    memcpy(rle + k + 2, out + i * 4, 3);
                    k += 5;
                    i = j;
                }
                big_send(&g_ui, GU_SHOT, &s, sizeof(s), rle, (uint32_t)k, NULL, 0, 5000);
            } else {
                GuShot none = { 0, 0 };
                big_send(&g_ui, GU_SHOT, &none, sizeof(none), NULL, 0, NULL, 0, 5000);
            }
        } else {
            big_send(&g_ui, GU_SHOT, &s, sizeof(s), out, s.width * s.height * 4, NULL, 0, 5000);
        }
        stat_add(ST_SHOT, t0);
    }
}

/* ---- the coordinator's grants ------------------------------------------------------ */

static void client_free(Client *c) {
    for (int i = 0; i < GPU_FONT_SLOTS; i++) res_free(&c->atlas[i]);
    for (int i = 0; c->images && i < GPU_MAX_IMAGES; i++)
        if (c->images[i].p.px) res_free(&c->images[i]);
    free(c->images);
    if (c->target) g_be->target_free(c->target);
    for (int k = 0; k < 2; k++)
        if (c->layer[k]) g_be->target_free(c->layer[k]);
    if (c->back) g_be->target_free(c->back);
    if (g_win_for == c) g_win_for = NULL;
    free(c->kept.cmds);
    free(c->kept.masks);
    for (int s = 0; s < 2; s++)
        for (int k = 0; k < TG_ANIM_MAX; k++)
            if (c->anims[s][k].t) g_be->target_free(c->anims[s][k].t);
    big_free(&c->rx);
    chan_close(&c->chan);
    free(c);
}

static void grant(const CsGrant *g) {
    HANDLE s = (HANDLE)(uintptr_t)g->chan_section, e0 = (HANDLE)(uintptr_t)g->chan_ev0,
           e1 = (HANDLE)(uintptr_t)g->chan_ev1;
    if (g->kind == GRANT_UI) {
        if (g_have_ui) chan_close(&g_ui);
        g_have_ui = chan_attach(&g_ui, s, e0, e1, 1);
        return;
    }
    if (g->kind != GRANT_TAB || g->site[PROTO_SITE_MAX - 1]) return;
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS && slot < 0; i++)
        if (!g_clients[i]) slot = i;
    Client *c = (Client *)calloc(1, sizeof(Client));
    if (c) c->images = (Res *)calloc(GPU_MAX_IMAGES, sizeof(Res));
    if (slot < 0 || !c || !c->images || !chan_attach(&c->chan, s, e0, e1, 1)) {
        if (c) free(c->images);
        free(c);
        CloseHandle(s); CloseHandle(e0); CloseHandle(e1);
        return;
    }
    c->tab = g->client;
    c->rx.limit = BIG_MAX;  /* images (16384^2 RGBA) and frames (~64 MB) can be large; CLIENT_BYTES bounds what stays */
    memcpy(c->site, g->site, SITE_MAX);
    g_clients[slot] = c;
}

static void revoke(uint32_t tab) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *c = g_clients[i];
        if (!c || c->tab != tab) continue;
        g_clients[i] = NULL;
        client_free(c);
    }
}

/* Until the next vsync: the desktop compositor's next frame (DwmFlush), as
 * Chrome's compositor begins its frames at vsync; else a 60 Hz frame's time. */
/* (dwmapi.h's, packed as it declares it) */
typedef DWM_TIMING_INFO CbDwmTiming;

/* The display's refresh: its period and the time of its last vblank, ms on
 * the performance counter (stat_now's clock); false if DWM doesn't say. */
static bool vsync_timing(double *period, double *vblank) {
    static HRESULT (WINAPI *timing)(HWND, CbDwmTiming *);
    static bool looked;
    if (!looked) {
        looked = true;
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        if (m) timing = (HRESULT (WINAPI *)(HWND, CbDwmTiming *))(void *)GetProcAddress(m, "DwmGetCompositionTimingInfo");
    }
    if (!timing) return false;
    CbDwmTiming t;
    memset(&t, 0, sizeof(t));
    t.cbSize = sizeof(t);
    if (FAILED(timing(NULL, &t)) || !t.qpcRefreshPeriod) return false;
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    *period = (double)t.qpcRefreshPeriod * 1000.0 / (double)f.QuadPart;
    *vblank = (double)t.qpcVBlank * 1000.0 / (double)f.QuadPart;
    return *period > 2.0 && *period < 100.0;
}

/* When the frame presented now reaches the screen (the curve and the
 * animations are sampled for then, as Chrome's compositor draws for the
 * vsync its frame will be shown at): the vblank after the next. */

/* Until the next vsync, once per refresh: the desktop compositor's next
 * frame (DwmFlush), again if that came back within half a refresh of the
 * last present (it can return at once, and presenting faster than the
 * display queues frames whose showing then lags unevenly); else a 60 Hz
 * frame's time. */
/* The frame cadence while something moves: every vblank, or every few at a
 * display faster than this (a 500 Hz one: every other, 250 a second), so
 * that each frame comes the same time after the last. */
#define FRAME_MIN_MS 3.5

/* Until the vblank the next frame is for, as Chrome's compositor begins its
 * frames on the display's own vsync, not the desktop compositor's (DwmFlush
 * came back 2 to 10 ms late whenever DWM was busy, and the frames with it):
 * the display's refresh and its last vblank from DWM's timing, slept to on a
 * high-resolution timer, just past it.  Without DWM's timing, DwmFlush. */
static void wait_vsync(void) {
    static HRESULT (WINAPI *flush)(void);
    static HANDLE timer;
    static bool looked;
    static double last_target;
    if (!looked) {
        looked = true;
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        if (m) flush = (HRESULT (WINAPI *)(void))(void *)GetProcAddress(m, "DwmFlush");
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
    double period = 1000.0 / 60.0, vblank = 0.0;
    bool timed = vsync_timing(&period, &vblank);
    {
        static int told;
        if (told < 1 && gpu_trace()) { told++; fprintf(stderr, "[gpu] display refresh: %s %.3f ms (%.1f Hz)\n", timed ? "DWM says" : "assumed", period, 1000.0 / period); }
    }
    g_period = period;
    if (!timed || !timer) {
        if (!flush || FAILED(flush())) Sleep((DWORD)(period + 0.5));
        g_last_vsync = stat_now();
        g_show_at = g_last_vsync + period;
        return;
    }
    /* (the last frame on the screen first, where the driver can say: no
     * frame waits in the present queue behind another, the next drawn for
     * the vblank it will be shown at) */
    if (g_be->wait_presented) g_be->wait_presented(50.0);
    int every = (int)ceil(FRAME_MIN_MS / period - 0.01);
    if (every < 1) every = 1;
    double step = period * every;
    /* (the vblank a step after the last frame's, or the next one if that has
     * gone by: on the display's grid) */
    double now = stat_now();
    /* (the first vblank on the display's grid, which DWM's last vblank, past or
     * a prediction, fixes, both after now and a step after the last frame's) */
    double t_min = now + 0.2;
    if (last_target + step - period * 0.5 > t_min && last_target + step - period * 0.5 < now + step + period) t_min = last_target + step - period * 0.5;
    double target = vblank + ceil((t_min - vblank) / period) * period;
    /* (the timer to a little before it, then the counter: timers wake late) */
    double wait_ms = target + 0.25 - 1.2 - stat_now();
    if (wait_ms > 0.0) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(wait_ms * 10000.0);
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, (DWORD)(wait_ms + 50.0));
        else Sleep((DWORD)(wait_ms + 0.5));
    }
    while (stat_now() < target + 0.25) YieldProcessor();
    last_target = target;
    g_last_vsync = stat_now();
    /* (presented now, after the vblank at target: shown at the next one, or
     * the one after with a frame ahead of it) */
    g_show_at = target + (g_be->wait_presented ? 2.0 : 1.0) * period;
}

int main(int argc, char **argv) {
    if (argc < 5 || strcmp(argv[1], "--chan") ||
        !chan_attach(&g_ctl, spawn_handle_from_arg(argv[2]), spawn_handle_from_arg(argv[3]),
                     spawn_handle_from_arg(argv[4]), 1)) {
        fprintf(stderr, "cb_gpu: bad arguments\n");
        return 1;
    }
    const char *want = getenv("CYBER_GPU");
    g_be = want && !strcmp(want, "cpu") ? NULL : gpu_vk_backend();
    if (!g_be) g_be = &g_cpu;
    fprintf(stderr, "[gpu] drawing with %s\n", g_be->name);
    if (getenv("CYBER_GPU_CRASH_TEST")) fprintf(stderr, "[gpu] CYBER_GPU_CRASH_TEST=%s\n", getenv("CYBER_GPU_CRASH_TEST"));
    static ChanMsg m;
    for (;;) {
        int r;
        while ((r = chan_recv(&g_ctl, &m)) > 0) {
            if (m.type == CS_GRANT && m.len == sizeof(CsGrant)) {
                CsGrant g;
                memcpy(&g, m.data, sizeof(g));
                grant(&g);
            } else if (m.type == CS_REVOKE && m.len == sizeof(CsRevoke)) {
                CsRevoke v;
                memcpy(&v, m.data, sizeof(v));
                revoke(v.client);
            } else if (m.type == CS_QUIT) {
                stat_print();
                return 0;
            }
        }
        if (r < 0) return 1;
        if (g_have_ui) {
            int got;
            while ((got = big_recv(&g_ui, &g_ui_rx)) > 0) ui_message();
            if (got < 0) {
                fprintf(stderr, "[gpu] the UI broke its channel\n");
                chan_close(&g_ui);
                g_have_ui = false;
            }
        }
        double t_in = stat_now();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = g_clients[i];
            int got;
            /* (no tab's frames held back while scrolling: one draws only the window,
             * mostly only what changed, and a present due goes first; held, the
             * page's own changes, its sidebar's, waited behind the scroll) */
            /* (while something moves at vsync: a present due comes before the
             * rest of a tab's messages, each of which can take milliseconds) */
            while (c && (got = big_recv(&c->chan, &c->rx)) > 0) {
                client_message(c);
                if (g_moving && stat_now() - g_last_vsync >= g_period * 0.6) break;
            }
            if (gpu_trace() && c && stat_now() - t_in > 1.0) fprintf(stderr, "[gpu] %.1f took tab %u's messages: %.1f ms\n", t_in, c->tab, stat_now() - t_in);
            if (c && got < 0) {
                fprintf(stderr, "[gpu] tab %u broke its channel\n", c->tab);
                revoke(c->tab);
            }
        }
        /* (a smooth scroll running: its windows shown again at the next
         * vsync, the curve where it is then; a little past its end, so its
         * last place is shown) */
        bool animating = false;
        double now = stat_now();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = g_clients[i];
            /* (an animation the compositor runs: shown again at vsync, at 120
             * frames a second at most when nothing scrolls: a pulsing dot needs
             * no more, and a display's 500 would keep the GPU busy for it) */
            if (c && anims_live(c)) {
                bool scrolling = c->has_curve && now < c->curve.t0 + c->curve.dur + 50.0;
                for (int k = 0; k < MAX_WINDOWS; k++)
                    if (g_windows[k].hwnd && g_windows[k].tab == c->tab && g_windows[k].shown) {
                        animating = true;
                        if (scrolling || now - c->anim_shown_at >= 1000.0 / 120.0 - 2.5) { g_windows[k].dirty = true; c->anim_shown_at = now; }
                    }
            }
            if (!c || !c->has_curve) continue;
            if (now < c->curve.t0 + c->curve.dur + 50.0) {
                animating = true;
                mark_dirty(c->tab);
            } else {
                c->has_curve = c->nsteps > 0;   /* (kept while the tab hasn't the last of it) */
            }
        }
        /* (the window the scroll is coming to, a band of it a round) */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = g_clients[i];
            if (c && raster_ahead(c, now)) animating = true;
        }
        g_moving = animating;
        if (animating) {
            double tw = stat_now();
            wait_vsync();
            if (gpu_trace() && stat_now() - tw > 3.0) fprintf(stderr, "[gpu] %.1f waited for vsync %.1f ms\n", tw, stat_now() - tw);
        }
        present_dirty();
        fflush(stderr);
        HANDLE waits[MAX_CLIENTS + 2];
        int n = 0;
        bool ready = !chan_arm(&g_ctl);
        waits[n++] = chan_event(&g_ctl);
        if (g_have_ui) {
            if (!chan_arm(&g_ui)) ready = true;
            waits[n++] = chan_event(&g_ui);
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!g_clients[i]) continue;
            if (!chan_arm(&g_clients[i]->chan)) ready = true;
            waits[n++] = chan_event(&g_clients[i]->chan);
        }
        if (!ready && !animating) WaitForMultipleObjects((DWORD)n, waits, FALSE, INFINITE);
        chan_disarm(&g_ctl);
        if (g_have_ui) chan_disarm(&g_ui);
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (g_clients[i]) chan_disarm(&g_clients[i]->chan);
    }
}
