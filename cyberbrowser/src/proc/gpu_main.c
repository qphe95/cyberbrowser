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

static bool cpu_present(HWND hwnd, uint32_t w, uint32_t h, GpuTarget *t, int32_t src_y, GpuTarget *over) {
    HDC dc = GetDC(hwnd);
    if (!dc) return false;
    if (over) {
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
                if (y < over->h) blend_row(row, over->bgrx + (size_t)y * over->w * 4, t->w < over->w ? t->w : over->w);
            }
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
    "cpu", NULL, NULL, NULL, cpu_render, cpu_render_layer, cpu_target_free, cpu_present, cpu_readback, NULL, NULL,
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
    return d > GPU_MAX_H ? GPU_MAX_H : d < -GPU_MAX_H ? -GPU_MAX_H : (int64_t)llround(d);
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
    return r < -GPU_MAX_H ? -GPU_MAX_H : r > GPU_MAX_H ? GPU_MAX_H : (int32_t)r;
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
    int32_t row = layer_row(c, t);
    if (c->nscrolls || curve_ahead(c, t)) {
        int64_t most = (int64_t)c->at.height - (int64_t)h;
        if (most < 0) most = 0;
        if (row > most) row = (int32_t)most;
        if (row < 0) row = 0;
    }
    return row;
}

static void mark_dirty(uint32_t tab) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].hwnd && g_windows[i].tab == tab) g_windows[i].dirty = true;
}

/* Present every window with something new to show. */
static void present_dirty(void) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Window *w = &g_windows[i];
        if (!w->hwnd || !w->dirty) continue;
        w->dirty = false;
        Client *c = client_of(w->tab);
        if (!c || !c->target) continue;
        double t0 = stat_now();
        int32_t row = shown_row(c, w->h, t0);
        GpuTarget *over = c->layer_shown ? c->layer[c->layer_shown - 1] : NULL;
        bool presented = g_be->present(w->hwnd, w->w, w->h, c->target, row, over);
        stat_add(ST_PRESENT, t0);
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f present row %d (page y %d; %u scrolls ahead, curve %lld ahead [frame y %u seq %u, seen %lld, to %.0f, %u steps]%s): %.1f ms\n", t0, row, (int)(row + (int64_t)c->at.origin_y), c->nscrolls, (long long)curve_ahead(c, t0), c->at.scroll_y, c->at.scroll_seq, (long long)c->seen_cum, c->curve.to, c->nsteps, over ? ", fixed layer" : "", stat_now() - t0);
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
    c->layer_ok[nx] = g_be->render_layer(&c->layer[nx], f.width, f.height, dl, g_atlases, g_images, &res);
    c->layer_frame[nx] = f.frame;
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
    bool partial = c->has_damage && c->damage.frame == f.frame && c->target && g_be->set_damage &&
                   c->width == f.width && c->height == f.height && !c->images_changed;
    c->has_damage = false;
    c->images_changed = false;
    bool drawn;
    if (partial && (c->damage.x1 <= c->damage.x0 || c->damage.y1 <= c->damage.y0)) {
        drawn = true;                   /* (nothing changed) */
    } else if (partial) {
        int32_t r[4] = { c->damage.x0, c->damage.y0, c->damage.x1, c->damage.y1 };
        g_be->set_damage(r);
        drawn = g_be->render(&c->target, f.width, f.height, dl, g_atlases, g_images, &res);
        g_be->set_damage(NULL);
    } else {
        drawn = g_be->render(&c->target, f.width, f.height, dl, g_atlases, g_images, &res);
    }
    if (gpu_trace() && partial) fprintf(stderr, "[gpu] frame %u: only %d,%d - %d,%d drawn\n", f.frame, c->damage.x0, c->damage.y0, c->damage.x1, c->damage.y1);
    if (gpu_trace()) fprintf(stderr, "[gpu] frame %u: decoded %d records in %.1f ms, drawn %ux%u in %.1f ms\n", f.frame, dl->count, tr - td, f.width, f.height, stat_now() - tr);
    if (drawn) {
        c->width = f.width;
        c->height = f.height;
        /* The layer's place: the header's last five numbers, which the
         * decoder leaves alone (they are only clamped where they are used,
         * gpu_layer_row). */
        c->at = head;
        c->at.width = f.width;
        c->at.height = f.height;
        /* (what stays put in it: its layer, if the tab sent one just before) */
        int nx = c->layer_shown == 1 ? 1 : 0;
        c->layer_shown = c->layer_ok[nx] && c->layer_frame[nx] == f.frame ? nx + 1 : 0;
        c->layer_ok[nx] = false;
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
        if (!(k.dur >= 0.0 && k.dur <= 10000.0 && fabs(k.from) < 1e15 && fabs(k.to) < 1e15 && k.x1 >= 0.0 && k.x1 <= 1.0 &&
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
                /* (what stays put, as presenting shows it) */
                GpuTarget *over = c->layer_shown ? c->layer[c->layer_shown - 1] : NULL;
                uint32_t lw = 0, lh = 0;
                if (over && g_be->readback(over, px, px_cap, &lw, &lh, true))
                    for (uint32_t y = 0; y < w->h && y < lh; y++)
                        blend_row(out + (size_t)y * tw * 4, px + (size_t)y * lw * 4, lw < tw ? lw : tw);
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

/* While a smooth scroll runs and the layer drawn already reaches where it
 * is going, a tab's next frame waits (its channel not read, 400 ms at most):
 * drawing it would hold up the vsyncs the scroll is shown at, as Chrome's
 * compositor keeps scrolling with the tiles it has while new ones raster. */
static bool defer_frames(Client *c, double now) {
    if (!c->has_curve || !c->seen_valid || !c->target || !sc_running(&c->curve, now)) {
        c->defer_since = 0.0;
        return false;
    }
    if (c->defer_since == 0.0) c->defer_since = now;
    if (now - c->defer_since > 400.0) return false;
    int64_t y = gpu_view_y(&c->at, c->scrolls, c->nscrolls) + llround(c->curve.to - (double)c->seen_cum);
    int64_t max = c->at.content_h > c->at.view_h ? (int64_t)c->at.content_h - c->at.view_h : 0;
    y = y < 0 ? 0 : y > max ? max : y;
    return y >= (int64_t)c->at.origin_y && y + c->at.view_h <= (int64_t)c->at.origin_y + c->at.height;
}

/* Until the next vsync: the desktop compositor's next frame (DwmFlush), as
 * Chrome's compositor begins its frames at vsync; else a 60 Hz frame's time. */
static void wait_vsync(void) {
    static HRESULT (WINAPI *flush)(void);
    static bool looked;
    if (!looked) {
        looked = true;
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        if (m) flush = (HRESULT (WINAPI *)(void))(void *)GetProcAddress(m, "DwmFlush");
    }
    if (!flush || FAILED(flush())) Sleep(16);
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
            if (c && defer_frames(c, t_in)) continue;
            while (c && (got = big_recv(&c->chan, &c->rx)) > 0) client_message(c);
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
            if (!c || !c->has_curve) continue;
            if (now < c->curve.t0 + c->curve.dur + 50.0) {
                animating = true;
                mark_dirty(c->tab);
            } else {
                c->has_curve = c->nsteps > 0;   /* (kept while the tab hasn't the last of it) */
            }
        }
        if (animating) wait_vsync();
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
