/* gpu_client.c - a tab's side of the GPU process (gpu_client.h). */
#include "gpu_client.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bigmsg.h"
#include "proto.h"
#include "gpu_wire.h"
#include "gpu_decode.h"
#include "text_shaper.h"
#include "image_cache.h"

_Static_assert(sizeof(GpuFrame) == WIRE_FRAME_BYTES, "the decoder reads GpuFrame byte by byte");
_Static_assert(sizeof(WireCmd) == WIRE_CMD_BYTES, "the decoder reads WireCmd byte by byte");
_Static_assert(sizeof(WireMask) == WIRE_MASK_BYTES, "the decoder reads WireMask byte by byte");

static Chan g_ch;
static BigRx g_rx;
static bool g_attached;
static bool g_font_sent[GPU_FONT_SLOTS];
static uint64_t g_image_gen[GPU_MAX_IMAGES];        /* the generation the GPU process has */

bool gpu_client_attach(HANDLE section, HANDLE ev0, HANDLE ev1) {
    if (g_attached) chan_close(&g_ch);
    big_free(&g_rx);
    memset(&g_rx, 0, sizeof(g_rx));
    g_attached = chan_attach(&g_ch, section, ev0, ev1, 0);
    gpu_client_reset();
    return g_attached;
}

void gpu_client_reset(void) {
    memset(g_font_sent, 0, sizeof(g_font_sent));
    memset(g_image_gen, 0, sizeof(g_image_gen));
}

HANDLE gpu_client_event(void) { return chan_event(&g_ch); }
static int g_ndone;   /* (frames drawn while a read waited: gpu_client_poll gives them first) */
bool gpu_client_arm(void) { return g_ndone == 0 && chan_arm(&g_ch); }
void gpu_client_disarm(void) { chan_disarm(&g_ch); }

/* ---- encoding ------------------------------------------------------------------ */

static int32_t fx(float v) {
    double d = (double)v * WIRE_UNIT;
    if (!(d == d)) return 0;                        /* NaN */
    if (d > 2147483520.0) return 2147483520;
    if (d < -2147483520.0) return -2147483520;
    return (int32_t)llround(d);
}

static uint16_t unit16(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 65535;
    return (uint16_t)lroundf(v * 65535.0f);
}

static uint32_t uv(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return WIRE_UV_ONE;
    return (uint32_t)llround((double)v * WIRE_UV_ONE);
}

uint32_t gpu_encode_frame(const DisplayList *dl, const GpuFrame *hdr, uint8_t **out) {
    size_t bytes = WIRE_FRAME_BYTES + (size_t)dl->count * WIRE_CMD_BYTES + (size_t)dl->mask_count * WIRE_MASK_BYTES;
    if (bytes > BIG_MAX) return 0;
    uint8_t *buf = (uint8_t *)malloc(bytes);
    if (!buf) return 0;
    GpuFrame f = *hdr;
    f.ncmds = (uint32_t)dl->count;
    f.nmasks = (uint32_t)dl->mask_count;
    memcpy(buf, &f, sizeof(f));
    WireCmd *wc = (WireCmd *)(buf + WIRE_FRAME_BYTES);
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        WireCmd w;
        memset(&w, 0, sizeof(w));
        w.type = (uint32_t)c->type;
        w.x = fx(c->x);
        w.y = fx(c->y);
        w.w = fx(c->w);
        w.h = fx(c->h);
        w.r = unit16(c->r);
        w.g = unit16(c->g);
        w.b = unit16(c->b);
        w.a = unit16(c->a);
        switch (c->type) {
        case DL_BORDER:
            w.thickness = fx(c->u.border.thickness);
            break;
        case DL_GLYPH:
            w.ref = c->u.glyph.font_slot | (uint32_t)c->u.glyph.rot << 8;   /* (turned: above the slot) */
            w.u0 = uv(c->u.glyph.u0);
            w.v0 = uv(c->u.glyph.v0);
            w.u1 = uv(c->u.glyph.u1);
            w.v1 = uv(c->u.glyph.v1);
            break;
        case DL_IMAGE:
            w.ref = (uint32_t)c->u.image.image_handle;
            w.u0 = uv(c->u.image.u0);
            w.v0 = uv(c->u.image.v0);
            w.u1 = uv(c->u.image.u1);
            w.v1 = uv(c->u.image.v1);
            break;
        case DL_MASK_BEGIN:
        case DL_SHADOW:
            w.ref = (uint32_t)c->u.mask_index;
            break;
        case DL_XFORM:
            w.x = fx(c->u.xf[4]);
            w.y = fx(c->u.xf[5]);
            w.w = w.h = 0;
            w.u0 = uv((c->u.xf[0] + 128.0f) / 256.0f);
            w.v0 = uv((c->u.xf[1] + 128.0f) / 256.0f);
            w.u1 = uv((c->u.xf[2] + 128.0f) / 256.0f);
            w.v1 = uv((c->u.xf[3] + 128.0f) / 256.0f);
            break;
        default:
            break;
        }
        memcpy(&wc[i], &w, sizeof(w));
    }
    WireMask *wm = (WireMask *)(buf + WIRE_FRAME_BYTES + (size_t)dl->count * WIRE_CMD_BYTES);
    for (int i = 0; i < dl->mask_count; i++) {
        const DisplayMask *m = &dl->masks[i];
        WireMask w;
        memset(&w, 0, sizeof(w));
        w.kind = (uint32_t)m->kind;
        w.image = (uint32_t)m->image_handle;
        w.x = fx(m->x);
        w.y = fx(m->y);
        w.w = fx(m->w);
        w.h = fx(m->h);
        w.ix = fx(m->ix);
        w.iy = fx(m->iy);
        w.iw = fx(m->iw);
        w.ih = fx(m->ih);
        w.repeat = (uint32_t)(m->repeat & 3);
        w.angle = fx(m->angle_deg);
        w.nstops = (uint32_t)(m->nstops < 0 ? 0 : m->nstops);
        for (int k = 0; k < WIRE_MASK_STOPS && k < DL_MASK_STOPS; k++) {
            w.stop_pos[k] = unit16(m->stop_pos[k]);
            w.stop_alpha[k] = unit16(m->stop_alpha[k]);
        }
        for (int k = 0; k < 4; k++) {
            w.rx[k] = fx(m->rx[k]);
            w.ry[k] = fx(m->ry[k]);
            w.border[k] = fx(m->border[k]);
            w.ex_rx[k] = fx(m->ex_rx[k]);
            w.ex_ry[k] = fx(m->ex_ry[k]);
        }
        w.blur = fx(m->blur);
        memcpy(&wm[i], &w, sizeof(w));
    }
    *out = buf;
    return (uint32_t)bytes;
}

/* ---- resources ------------------------------------------------------------------ */

/* Rows [y0, y1) of glyph atlas page `page`, sent as the font slot of that
 * number (FONT_PIPELINE_DESIGN.md step 1: pages travel as slots). */
static bool send_atlas(int page, int y0, int y1) {
    GlyphAtlas *atlas = text_shaper_glyph_atlas();
    const uint8_t *px = glyph_atlas_page_pixels(atlas, page);
    int w = glyph_atlas_page_size(atlas), h = w;
    if (!px || w <= 0 || h <= 0) return true;
    if (y1 > h) y1 = h;
    if (y0 < 0) y0 = 0;
    if (y1 <= y0) y1 = y0 + 1 <= h ? y0 + 1 : h;   /* at least a row, so the slot exists there */
    TgAtlas a = { (uint32_t)page, (uint32_t)w, (uint32_t)h, (uint32_t)y0, (uint32_t)(y1 - y0) };
    return big_send(&g_ch, TG_ATLAS, &a, sizeof(a), px + (size_t)y0 * w, (uint32_t)((size_t)(y1 - y0) * w), NULL, 0,
                    5000);
}

static bool send_page(int page) {
    if (page < 0 || page >= GPU_FONT_SLOTS) return true;
    GlyphAtlas *atlas = text_shaper_glyph_atlas();
    if (!glyph_atlas_page_pixels(atlas, page)) return true;
    int x0, y0, x1, y1;
    if (!g_font_sent[page]) {
        /* Everything drawn so far; what is drawn after goes as dirty rows. */
        glyph_atlas_take_dirty(atlas, page, &x0, &y0, &x1, &y1);
        g_font_sent[page] = true;
        return send_atlas(page, 0, glyph_atlas_page_used_rows(atlas, page));
    }
    if (glyph_atlas_take_dirty(atlas, page, &x0, &y0, &x1, &y1)) return send_atlas(page, y0, y1);
    return true;
}

static bool send_resources(const DisplayList *dl, int depth);

static bool send_image(int handle, int depth) {
    if (handle < 0 || handle >= GPU_MAX_IMAGES) return true;
    ImageCache *cache = display_list_get_image_cache();
    uint64_t gen = cache ? image_cache_generation(cache, handle) : 0;
    if (!gen || gen == g_image_gen[handle]) return true;
    /* (one the GPU draws: what its list names first, then the list as
     * TG_IMAGE_DL; its generation taken first, so a list naming itself
     * goes once, and the GPU process draws nothing of it from itself) */
    const DisplayList *sub = NULL;
    int dw = 0, dh = 0;
    if (image_cache_get_dl(cache, handle, &dw, &dh, &sub)) {
        g_image_gen[handle] = gen;
        if (depth > 8 || dw > GPU_MAX_W || dh > GPU_MAX_H) return true;
        if (!send_resources(sub, depth + 1)) return false;
        GpuFrame hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.width = (uint32_t)dw;
        hdr.height = (uint32_t)dh;
        hdr.view_h = (uint32_t)dh;
        hdr.content_h = (uint32_t)dh;
        uint8_t *msg = NULL;
        uint32_t n = gpu_encode_frame(sub, &hdr, &msg);
        if (!n) { g_image_gen[handle] = 0; return false; }
        TgImage t = { (uint32_t)handle, (uint32_t)dw, (uint32_t)dh };
        bool ok = big_send(&g_ch, TG_IMAGE_DL, &t, sizeof(t), msg, n, NULL, 0, 5000);
        free(msg);
        if (!ok) { g_image_gen[handle] = 0; return false; }
        text_shaper_frame_sent(sub);
        return true;
    }
    /* (one the GPU makes through a filter: its source and the images its
     * ops name first, then the ops as TG_IMAGE_FX) */
    const uint8_t *fx = NULL;
    size_t fxn = 0;
    int fxt = 0;
    if (image_cache_get_fx(cache, handle, &dw, &dh, &fx, &fxn, &fxt) && fxt == TG_IMAGE_VEC) {
        /* (one the GPU draws from vector paths: the images it draws from first) */
        g_image_gen[handle] = gen;
        TgVec v;
        if (depth > 8 || dw > GPU_MAX_W || dh > GPU_MAX_H || fxn < sizeof(v)) return true;
        memcpy(&v, fx, sizeof(v));
        size_t opo = sizeof(v) + (size_t)v.nlayers * 8;
        if (v.nops == 0 || v.nops > TG_VEC_MAX_OPS || v.nlayers == 0 || v.nlayers > TG_VEC_MAX_LAYERS ||
            fxn != opo + (size_t)v.nops * sizeof(TgVecOp) + (size_t)v.ntab * sizeof(float))
            return true;
        for (uint32_t k = 0; k < v.nops; k++) {
            TgVecOp o;
            memcpy(&o, fx + opo + (size_t)k * sizeof(TgVecOp), sizeof(o));
            if (o.op == TG_VEC_FILL && o.paint == TG_VEC_TEXTURE && o.src < TG_VEC_SRC_LAYER && (int)o.src != handle &&
                !send_image((int)o.src, depth + 1))
                return false;
        }
        TgImage t = { (uint32_t)handle, (uint32_t)dw, (uint32_t)dh };
        if (!big_send(&g_ch, TG_IMAGE_VEC, &t, sizeof(t), fx, (uint32_t)fxn, NULL, 0, 5000)) { g_image_gen[handle] = 0; return false; }
        return true;
    }
    if (fx && fxt == TG_IMAGE_FX) {
        g_image_gen[handle] = gen;
        TgFx f;
        if (depth > 8 || dw > GPU_MAX_W || dh > GPU_MAX_H || fxn < sizeof(f)) return true;
        memcpy(&f, fx, sizeof(f));
        if (f.nops == 0 || f.nops > TG_FX_MAX_OPS || fxn != sizeof(f) + (size_t)f.nops * sizeof(TgFxOp) + (size_t)f.ntab * sizeof(float)) return true;
        if ((int)f.source == handle || !send_image((int)f.source, depth + 1)) return (int)f.source == handle;
        for (uint32_t k = 0; k < f.nops; k++) {
            TgFxOp o;
            memcpy(&o, fx + sizeof(f) + (size_t)k * sizeof(TgFxOp), sizeof(o));
            uint32_t ins[2] = { o.in1, o.in2 };
            for (int q = 0; q < 2; q++)
                if (ins[q] >= TG_FX_IN_IMAGE && (int)(ins[q] - TG_FX_IN_IMAGE) != handle && !send_image((int)(ins[q] - TG_FX_IN_IMAGE), depth + 1)) return false;
        }
        TgImage t = { (uint32_t)handle, (uint32_t)dw, (uint32_t)dh };
        if (!big_send(&g_ch, TG_IMAGE_FX, &t, sizeof(t), fx, (uint32_t)fxn, NULL, 0, 5000)) { g_image_gen[handle] = 0; return false; }
        return true;
    }
    int w = 0, h = 0, ch = 0;
    uint8_t *px = NULL;
    if (!image_cache_get(cache, handle, &w, &h, &ch, &px) || !px || ch != 4 || w <= 0 || h <= 0) return true;
    uint64_t bytes = (uint64_t)w * h * 4;
    if (bytes + sizeof(TgImage) > BIG_MAX) return true;
    TgImage t = { (uint32_t)handle, (uint32_t)w, (uint32_t)h };
    if (!big_send(&g_ch, TG_IMAGE, &t, sizeof(t), px, (uint32_t)bytes, NULL, 0, 5000)) return false;
    g_image_gen[handle] = gen;
    return true;
}

/* The glyph atlas bands and images dl names that the GPU process doesn't
 * have yet (an image the GPU draws: its own, first). */
static bool send_resources(const DisplayList *dl, int depth) {
    bool slot_used[GPU_FONT_SLOTS];
    memset(slot_used, 0, sizeof(slot_used));
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        if (c->type == DL_GLYPH && c->u.glyph.font_slot < GPU_FONT_SLOTS && !slot_used[c->u.glyph.font_slot]) {
            slot_used[c->u.glyph.font_slot] = true;
            if (!send_page(c->u.glyph.font_slot)) return false;
        } else if (c->type == DL_IMAGE) {
            if (!send_image(c->u.image.image_handle, depth)) return false;
        }
    }
    for (int i = 0; i < dl->mask_count; i++)
        if ((dl->masks[i].kind == 1 || dl->masks[i].kind == 13) && !send_image(dl->masks[i].image_handle, depth)) return false;   /* (13: a layer of a layered mask) */
    return true;
}

static bool send_list(const DisplayList *dl, const GpuFrame *hdr, uint32_t type) {
    if (!g_attached) return false;
    if (!send_resources(dl, 0)) return false;
    uint8_t *msg = NULL;
    uint32_t n = gpu_encode_frame(dl, hdr, &msg);
    if (!n) return false;
    bool ok = big_send(&g_ch, type, msg, n, NULL, 0, NULL, 0, 5000);
    free(msg);
    if (ok) text_shaper_frame_sent(dl);
    return ok;
}

bool gpu_client_send(const DisplayList *dl, const GpuFrame *hdr) { return send_list(dl, hdr, TG_FRAME); }
bool gpu_client_send_layer(const DisplayList *dl, const GpuFrame *hdr) { return send_list(dl, hdr, TG_LAYER); }
bool gpu_client_send_anim(const TgAnim *a, const float (*samples)[7], const DisplayList *dl, const GpuFrame *hdr) {
    if (!g_attached) return false;
    if (!big_send(&g_ch, TG_ANIM, a, sizeof(*a), samples, a->n * 7 * sizeof(float), NULL, 0, 1000)) return false;
    return send_list(dl, hdr, TG_ANIM_LIST);
}
bool gpu_client_send_keep(const TgKeep *k) {
    if (!g_attached) return false;
    return big_send(&g_ch, TG_KEEP, k, sizeof(*k), NULL, 0, NULL, 0, 1000);
}
bool gpu_client_send_damage(const TgDamage *d) {
    if (!g_attached) return false;
    return big_send(&g_ch, TG_DAMAGE, d, sizeof(*d), NULL, 0, NULL, 0, 1000);
}

/* What canvases drew (TG_CANVAS, browser/canvas2d.c's recording): the
 * images it draws from first. */
bool gpu_client_send_canvas(const uint8_t *msg, size_t n) {
    if (!g_attached || n < sizeof(TgCanvas) || n > BIG_MAX) return false;
    TgCanvas h;
    memcpy(&h, msg, sizeof(h));
    if ((uint64_t)h.nops * sizeof(TgCanOp) > n - sizeof(h)) return false;
    for (uint32_t k = 0; k < h.nops; k++) {
        TgCanOp o;
        memcpy(&o, msg + sizeof(h) + (size_t)k * sizeof(TgCanOp), sizeof(o));
        if (((o.op == TG_CAN_FILL && o.paint == 4) || o.op == TG_CAN_COPY) && o.src < GPU_MAX_IMAGES && !send_image((int)o.src, 0))
            return false;
    }
    return big_send(&g_ch, TG_CANVAS, msg, (uint32_t)n, NULL, 0, NULL, 0, 5000);
}

/* (frames drawn while a read waited for its pixels: gpu_client_poll's next) */
static uint32_t g_done[64];

bool gpu_client_read_image(int handle, int *w, int *h, uint8_t **rgba, int timeout_ms) {
    *rgba = NULL;
    *w = *h = 0;
    if (!g_attached || handle < 0 || handle >= GPU_MAX_IMAGES) return false;
    if (!send_image(handle, 0)) return false;
    static uint32_t next_req;
    TgRead q = { ++next_req, (uint32_t)handle };
    if (!big_send(&g_ch, TG_READ, &q, sizeof(q), NULL, 0, NULL, 0, 1000)) return false;
    ULONGLONG until = GetTickCount64() + (ULONGLONG)timeout_ms;
    for (;;) {
        int r;
        while ((r = big_recv(&g_ch, &g_rx)) > 0) {
            if (g_rx.type == GT_FRAME_DONE && g_rx.total == sizeof(GtFrameDone)) {
                GtFrameDone d;
                memcpy(&d, g_rx.buf, sizeof(d));
                if (g_ndone < (int)(sizeof g_done / sizeof g_done[0])) g_done[g_ndone++] = d.frame;
                else g_done[g_ndone - 1] = d.frame;
            } else if (g_rx.type == GT_PIXELS && g_rx.total >= sizeof(GtPixels)) {
                GtPixels g;
                memcpy(&g, g_rx.buf, sizeof(g));
                if (g.req != q.req) continue;
                uint64_t n = (uint64_t)g.width * g.height * 4;
                if (!g.width || !g.height || g_rx.total != sizeof(g) + n) return false;
                *rgba = (uint8_t *)malloc((size_t)n);
                if (!*rgba) return false;
                memcpy(*rgba, g_rx.buf + sizeof(g), (size_t)n);
                *w = (int)g.width;
                *h = (int)g.height;
                return true;
            }
        }
        if (r < 0) return false;
        ULONGLONG now = GetTickCount64();
        if (now >= until) return false;
        if (gpu_client_arm()) {
            WaitForSingleObject(gpu_client_event(), (DWORD)(until - now));
            gpu_client_disarm();
        }
    }
}

int gpu_client_poll(uint32_t *frame) {
    if (!g_attached) return -1;
    if (g_ndone > 0) {
        *frame = g_done[0];
        memmove(g_done, g_done + 1, (size_t)(g_ndone - 1) * sizeof(g_done[0]));
        g_ndone--;
        return 1;
    }
    int r;
    while ((r = big_recv(&g_ch, &g_rx)) > 0) {
        if (g_rx.type == GT_FRAME_DONE && g_rx.total == sizeof(GtFrameDone)) {
            GtFrameDone d;
            memcpy(&d, g_rx.buf, sizeof(d));
            *frame = d.frame;
            return 1;
        }
    }
    return r < 0 ? -1 : 0;
}
