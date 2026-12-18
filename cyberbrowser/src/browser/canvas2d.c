/*
 * canvas2d.c - 2D canvases (HTML 4.12.5.1), drawn by the GPU.
 *
 * Each <canvas> with a 2D context (keyed by its NodeId) and each
 * OffscreenCanvas / ImageBitmap (keyed by ids from C2D_OFF_BASE up) owns a
 * bitmap of straight (unpremultiplied) RGBA bytes, kept in the GPU process
 * (an image cache entry, image_cache_put_canvas: its handle the bitmap's
 * target there).  canvas_api.js keeps the drawing state and hands each
 * drawing operation over: a path already in device pixels, its paint, and
 * the state that matters for it.
 *
 * Nothing is drawn here.  A drawing operation is recorded (TG_CANVAS,
 * ipc/proto.h) as the standard describes it: the shape's outline as line
 * segments (plutovg flattens and strokes it), the paint (color, linear /
 * radial / conic gradient, pattern or image, an image the GPU process has),
 * the shadow, filter, global alpha and composite operation (every
 * Porter-Duff operator and blend mode) inside the clipping region, which is
 * a target of its own; layers are targets too.  The GPU process covers,
 * paints and composites it (proc/shaders/can.frag), its arithmetic this
 * file's CPU drawing's was: premultiplied floats, rounded once on the way
 * back.  What is recorded goes there (canvas2d_flush) before a frame shows
 * a canvas and before anything reads one back (getImageData, toDataURL).
 *
 * display_list.c asks canvas2d_paint_key for a canvas's image: its key,
 * "cyber-c2d:<epoch>", an image the GPU process draws from as it is then.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include <plutovg.h>

#include "dom_js.h"
#include "dom_store.h"
#include "display_list.h"
#include "image_cache.h"
#include "font_registry.h"
#include "text_shaper.h"
#include "browser_api_impl_types.h"
#include "canvas2d.h"
#include "bidi.h"
#include "ipc/proto.h"

#define C2D_MAX_PX (16u * 1024u * 1024u)

typedef struct C2dLayer {
    uint32_t tgt;           /* (the target drawn on before this layer began) */
    uint32_t clip;          /* (its clip then) */
    int depth;              /* (the save depth it began at) */
    double alpha;           /* (how it is composited back: global alpha, operator, shadow, filter) */
    int op;
    double sh[7];
    double *filter; int nfilter;
    bool discard;           /* (opened with a non-invertible transform: never drawn) */
    bool own_filter;        /* (the filter given to beginLayer: global alpha after it; ctx.filter: before) */
    int nown;               /* (how much of the filter is its own: the rest, the context's, after the alpha) */
    int w, h, ox, oy;       /* (the bitmap under it: size and origin) */
    /* (a drop shadow offset farther than a margin can reach: what is drawn, drawn again into twin moved by
     * (tdx, tdy), the shadow's source where the shadow lands; TG_CAN_NONE none) */
    uint32_t twin; int tdx, tdy;
} C2dLayer;

typedef struct C2dSurf {
    uint64_t id;
    int w, h;
    bool live;              /* (it has a bitmap) */
    uint32_t base;          /* the canvas's bitmap: its image's handle, the GPU process's target */
    uint32_t tgt;           /* what is drawn on: base, or the open layer's */
    uint32_t clip;          /* the clip's target (TG_CAN_NONE: none) */
    uint32_t *stack;        /* clips saved */
    int nstack, capstack;
    C2dLayer *layers;
    int nlayers, caplayers;
    bool opaque, dirty, shown;
    int ox, oy;             /* (inside a filtered layer: where the canvas origin is in it, which has a margin round it) */
    uint32_t gen;
    uint64_t epoch;
    /* (drawElementImage: the children drawn, where, in bitmap pixels) */
    struct { uint32_t el; float x, y, w, h, a, sx, sy, sw, sh; unsigned char fn, ft[8], op; float fv[8], ds[7]; } *ed;   /* (s*: the part of it drawn, CSS px from its border box; sw 0 the box; f*: its filter as CSS filter's, ds a drop shadow) */
    int ned, caped;         /* (unique over the process: its image cache key) */
    /* (a CPU copy of its bitmap while it holds only solid text drawn over a cleared bitmap: getImageData read from it,
     * not the GPU process; cpu NULL with cpu_ok: all transparent) */
    plutovg_surface_t *cpu;
    bool cpu_ok;
} C2dSurf;

static void c2d_cpu_fresh(C2dSurf *s);
static void c2d_cpu_drop(C2dSurf *s);
static C2dSurf *g_s;
static int g_n, g_cap;
static uint64_t g_next_off = C2D_OFF_BASE;
static uint64_t g_epoch;

/* ---- what is drawn, recorded for the GPU process (TG_CANVAS) ---- */
static TgCanOp *g_q;
static int g_nq, g_capq;
static float *g_qt;
static size_t g_nqt, g_capqt;
static uint8_t *g_qb;
static size_t g_nqb, g_capqb;
static bool g_qbad;
static bool (*g_flusher)(const uint8_t *msg, size_t n);

void canvas2d_set_flusher(bool (*fn)(const uint8_t *msg, size_t n)) { g_flusher = fn; }

/* What is recorded, to the GPU process (before what reads or shows a canvas). */
void canvas2d_flush(void)
{
    if (!g_nq) { g_nqt = g_nqb = 0; g_qbad = false; return; }
    if (g_nq > (int)TG_CAN_MAX_OPS || g_nqt > TG_CAN_MAX_TAB || g_nqb > TG_CAN_MAX_BYTES) g_qbad = true;   /* (more than a message may hold: dropped) */
    if (g_flusher && !g_qbad) {
        TgCanvas h = { (uint32_t)g_nq, (uint32_t)g_nqt, (uint32_t)g_nqb, 0 };
        size_t n = sizeof h + (size_t)g_nq * sizeof(TgCanOp) + g_nqt * sizeof(float) + g_nqb;
        uint8_t *m = (uint8_t *)malloc(n);
        if (m) {
            uint8_t *p = m;
            memcpy(p, &h, sizeof h); p += sizeof h;
            memcpy(p, g_q, (size_t)g_nq * sizeof(TgCanOp)); p += (size_t)g_nq * sizeof(TgCanOp);
            if (g_nqt) memcpy(p, g_qt, g_nqt * sizeof(float));
            p += g_nqt * sizeof(float);
            if (g_nqb) memcpy(p, g_qb, g_nqb);
            g_flusher(m, n);
            free(m);
        }
    }
    g_nq = 0;
    g_nqt = g_nqb = 0;
    g_qbad = false;
}

static TgCanOp *c2d_op(uint32_t kind, uint32_t tgt)
{
    /* (a long recording: sent in parts, in order) */
    if (g_nq >= 8192 || g_nqt >= (4u << 20) || g_nqb >= (32u << 20)) canvas2d_flush();
    if (g_nq == g_capq) {
        int nc = g_capq ? g_capq * 2 : 256;
        TgCanOp *nv = (TgCanOp *)realloc(g_q, (size_t)nc * sizeof *nv);
        if (!nv) { g_qbad = true; return NULL; }
        g_q = nv; g_capq = nc;
    }
    TgCanOp *o = &g_q[g_nq++];
    memset(o, 0, sizeof *o);
    o->op = kind;
    o->target = tgt;
    o->clip = TG_CAN_NONE;
    o->src = o->src2 = o->out = TG_CAN_NONE;
    o->alpha = 1;
    return o;
}
static uint32_t c2d_tab(const float *v, size_t n)
{
    if (g_nqt + n > g_capqt) {
        size_t nc = g_capqt ? g_capqt : 4096;
        while (nc < g_nqt + n) nc *= 2;
        float *nv = (float *)realloc(g_qt, nc * sizeof(float));
        if (!nv) { g_qbad = true; return 0; }
        g_qt = nv; g_capqt = nc;
    }
    uint32_t at = (uint32_t)g_nqt;
    if (n) memcpy(g_qt + g_nqt, v, n * sizeof(float));
    g_nqt += n;
    return at;
}
static uint32_t c2d_tabd(const double *v, size_t n)
{
    uint32_t at = 0;
    for (size_t i = 0; i < n; i++) { float f = (float)v[i]; uint32_t k = c2d_tab(&f, 1); if (!i) at = k; }
    return n ? at : (uint32_t)g_nqt;
}
static uint32_t c2d_bytes(const uint8_t *v, size_t n)
{
    if (g_nqb + n > g_capqb) {
        size_t nc = g_capqb ? g_capqb : 65536;
        while (nc < g_nqb + n) nc *= 2;
        uint8_t *nv = (uint8_t *)realloc(g_qb, nc);
        if (!nv) { g_qbad = true; return 0; }
        g_qb = nv; g_capqb = nc;
    }
    uint32_t at = (uint32_t)g_nqb;
    memcpy(g_qb + g_nqb, v, n);
    g_nqb += n;
    return at;
}

/* ---- targets of the canvases' own (layers, clips): ids, counted ---- */
static uint16_t g_ref[TG_CAN_MAX_TARGETS];
static uint32_t g_next_priv = TG_CAN_PRIVATE;
static uint32_t c2d_alloc(void)
{
    for (uint32_t k = 0; k < TG_CAN_MAX_TARGETS - TG_CAN_PRIVATE; k++) {
        uint32_t id = g_next_priv++;
        if (g_next_priv >= TG_CAN_MAX_TARGETS) g_next_priv = TG_CAN_PRIVATE;
        if (!g_ref[id]) { g_ref[id] = 1; return id; }
    }
    return TG_CAN_NONE;
}
static void c2d_ref(uint32_t id) { if (id >= TG_CAN_PRIVATE && id < TG_CAN_MAX_TARGETS && g_ref[id] < 65535) g_ref[id]++; }
static void c2d_unref(uint32_t id)
{
    if (id < TG_CAN_PRIVATE || id >= TG_CAN_MAX_TARGETS || !g_ref[id]) return;
    if (!--g_ref[id]) c2d_op(TG_CAN_FREE, id);
}

static C2dSurf *c2d_find(uint64_t id)
{
    for (int i = 0; i < g_n; i++) if (g_s[i].id == id) return &g_s[i];
    return NULL;
}

static void c2d_free_state(C2dSurf *s)
{
    for (int i = 0; i < s->nstack; i++) c2d_unref(s->stack[i]);
    s->nstack = 0;
    for (int i = s->nlayers - 1; i >= 0; i--) {
        C2dLayer *L = &s->layers[i];
        c2d_unref(L->clip);
        if (i == 0) s->tgt = L->tgt;
        free(L->filter);
        c2d_unref(L->twin);
    }
    /* (the open layers' targets: each the target drawn on above the one before) */
    if (s->nlayers) {
        for (int i = 1; i < s->nlayers; i++) c2d_unref(s->layers[i].tgt);
    }
    s->nlayers = 0;
    if (s->tgt != s->base) c2d_unref(s->tgt);
    s->tgt = s->base;
    c2d_unref(s->clip);
    s->clip = TG_CAN_NONE;
}

static C2dSurf *c2d_make(uint64_t id, int w, int h, bool opaque)
{
    C2dSurf *s = c2d_find(id);
    if (!s) {
        if (g_n == g_cap) {
            int nc = g_cap ? g_cap * 2 : 16;
            C2dSurf *nv = (C2dSurf *)realloc(g_s, (size_t)nc * sizeof *nv);
            if (!nv) return NULL;
            g_s = nv; g_cap = nc;
        }
        s = &g_s[g_n++];
        memset(s, 0, sizeof *s);
        s->id = id;
        s->base = s->tgt = s->clip = TG_CAN_NONE;
    }
    c2d_free_state(s);
    s->ned = 0;
    s->ox = s->oy = 0;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    if ((uint64_t)w * (uint64_t)h > C2D_MAX_PX || w > 16384 || h > 16384) w = h = 0;
    /* (a new bitmap: a new image, the GPU process's target under its handle; the old one dropped) */
    if (s->live && s->base != TG_CAN_NONE) c2d_op(TG_CAN_FREE, s->base);
    s->live = false;
    s->base = s->tgt = TG_CAN_NONE;
    s->epoch = ++g_epoch;
    ImageCache *ic = display_list_get_image_cache();
    if (w && h && ic) {
        char key[64];
        snprintf(key, sizeof key, "cyber-c2d:%llu", (unsigned long long)s->epoch);
        int hd = image_cache_put_canvas(ic, key, w, h);
        if (hd >= 0 && (uint32_t)hd < TG_CAN_PRIVATE) {
            TgCanOp *o = c2d_op(TG_CAN_RESET, (uint32_t)hd);
            if (o) { o->w = (uint32_t)w; o->h = (uint32_t)h; o->flags = opaque ? TG_CAN_OPAQUE : 0; }
            s->base = s->tgt = (uint32_t)hd;
            s->live = true;
        }
    }
    s->w = s->live ? w : 0; s->h = s->live ? h : 0;
    s->opaque = opaque;
    s->dirty = true;
    s->gen++;
    c2d_cpu_fresh(s);
    return s;
}

/* ---- the CPU copy: Google Maps draws each label on a small canvas (clearRect, fillText) and reads it back with
 * getImageData, hundreds a second while the map moves; each read from the GPU process waits ~2 ms for it ---- */
#define C2D_CPU_MAX_PX (1024u * 1024u)
static int g_cpu_mode = -1;     /* CYBER_C2D_CPU: 0 off, 1 on, 2 on and each read compared with the GPU process's */
static bool g_cpu_keep;         /* (the op just done kept the copy: c2d_changed leaves it) */
static int c2d_cpu_mode(void)
{
    if (g_cpu_mode < 0) { const char *e = getenv("CYBER_C2D_CPU"); g_cpu_mode = e ? atoi(e) : 1; }
    return g_cpu_mode;
}
static void c2d_cpu_drop(C2dSurf *s)
{
    if (s->cpu) plutovg_surface_destroy(s->cpu);
    s->cpu = NULL;
    s->cpu_ok = false;
}
/* (a new bitmap, all transparent: the copy too, if it can have one) */
static void c2d_cpu_fresh(C2dSurf *s)
{
    if (s->cpu && (plutovg_surface_get_width(s->cpu) != s->w || plutovg_surface_get_height(s->cpu) != s->h)) c2d_cpu_drop(s);
    if (s->cpu) memset(plutovg_surface_get_data(s->cpu), 0, (size_t)plutovg_surface_get_stride(s->cpu) * s->h);
    s->cpu_ok = c2d_cpu_mode() > 0 && s->live && !s->opaque && s->w > 0 && s->h > 0 && (uint64_t)s->w * s->h <= C2D_CPU_MAX_PX;
}
/* (drawing on s now lands on its bitmap as it is: no layer, clip or offset) */
static bool c2d_cpu_plain(const C2dSurf *s)
{
    return s->nlayers == 0 && s->tgt == s->base && s->clip == TG_CAN_NONE && !s->ox && !s->oy;
}
static plutovg_canvas_t *g_cpu_cv;
static plutovg_surface_t *g_cpu_cv_on;
/* (a canvas drawing on s's copy, made on first use) */
static plutovg_canvas_t *c2d_cpu_canvas(C2dSurf *s)
{
    if (!s->cpu) {
        s->cpu = plutovg_surface_create(s->w, s->h);
        if (!s->cpu) { s->cpu_ok = false; return NULL; }
    }
    if (g_cpu_cv_on != s->cpu) {
        if (g_cpu_cv) plutovg_canvas_destroy(g_cpu_cv);
        g_cpu_cv = plutovg_canvas_create(s->cpu);
        g_cpu_cv_on = g_cpu_cv ? s->cpu : NULL;
        if (!g_cpu_cv) { s->cpu_ok = false; return NULL; }
    }
    return g_cpu_cv;
}

/* (a <canvas>'s bitmap drawn on: counted, for the frames of a page still loading, canvas2d_changes) */
static uint64_t g_changes;
uint64_t canvas2d_changes(void) { return g_changes; }

static void c2d_changed(C2dSurf *s)
{
    if (!g_cpu_keep) s->cpu_ok = false;
    s->dirty = true;
    if (s->id < C2D_OFF_BASE && s->id) {
        g_changes++;
        dom_mark_dirty((NodeId)s->id, DOMF_DIRTY_ATTR);
        dom_request_layout();
    }
}

void canvas2d_reset_all(void)
{
    for (int i = 0; i < g_n; i++) {
        c2d_free_state(&g_s[i]);
        if (g_s[i].live && g_s[i].base != TG_CAN_NONE) c2d_op(TG_CAN_FREE, g_s[i].base);
        free(g_s[i].stack); free(g_s[i].layers); free(g_s[i].ed);
    }
    canvas2d_flush();
    g_n = 0;
    g_next_off = C2D_OFF_BASE;
}

bool canvas2d_has(uint32_t id)
{
    C2dSurf *s = c2d_find(id);
    return s && s->live && s->shown;
}

bool canvas2d_paint_key(uint32_t id, char *key, size_t cap)
{
    C2dSurf *s = c2d_find(id);
    if (!s || !s->live || !s->shown) return false;
    /* (what was drawn, to the GPU process first: the frame shows the target as it is then) */
    canvas2d_flush();
    snprintf(key, cap, "cyber-c2d:%llu", (unsigned long long)s->epoch);
    s->dirty = false;
    return true;
}

/* ---- outlines ---- */
static plutovg_surface_t *g_sc;
static plutovg_canvas_t *g_cv;
static float *g_seg;
static int g_segcap;

typedef struct { int x0, y0, x1, y1; } C2dBox;

/* The stroke settings in a state array. */
typedef struct {
    double alpha; int op;
    double lw; int cap, join; double miter, dash_off; int ndash; const double *dash;
    double sh[7];           /* shadow r, g, b (0..255), a (0..1), offset x, y, blur */
    int rule; int smooth;
    double m[6];
    const double *filter; int nfilter;
    int quality;
} C2dState;

static bool c2d_state(const double *st, int n, C2dState *o)
{
    memset(o, 0, sizeof *o);
    if (n < 8) return false;
    o->alpha = st[0]; o->op = (int)st[1];
    o->lw = st[2]; o->cap = (int)st[3]; o->join = (int)st[4]; o->miter = st[5]; o->dash_off = st[6];
    o->ndash = (int)st[7];
    if (o->ndash < 0 || 8 + o->ndash + 16 > n) return false;
    o->dash = st + 8;
    int b = 8 + o->ndash;
    for (int i = 0; i < 7; i++) o->sh[i] = st[b + i];
    o->rule = (int)st[b + 7]; o->smooth = (int)st[b + 8];
    for (int i = 0; i < 6; i++) o->m[i] = st[b + 9 + i];
    o->nfilter = (int)st[b + 15];
    if (o->nfilter < 0 || b + 16 + o->nfilter > n) o->nfilter = 0;
    o->filter = st + b + 16;
    if (b + 16 + o->nfilter < n) o->quality = (int)st[b + 16 + o->nfilter];
    return true;
}

static void c2d_path_build(plutovg_path_t *p, const double *a, int n)
{
    int i = 0;
    while (i < n) {
        int op = (int)a[i++];
        if (op == 0 && i + 2 <= n) { plutovg_path_move_to(p, (float)a[i], (float)a[i + 1]); i += 2; }
        else if (op == 1 && i + 2 <= n) { plutovg_path_line_to(p, (float)a[i], (float)a[i + 1]); i += 2; }
        else if (op == 2 && i + 6 <= n) { plutovg_path_cubic_to(p, (float)a[i], (float)a[i + 1], (float)a[i + 2], (float)a[i + 3], (float)a[i + 4], (float)a[i + 5]); i += 6; }
        else if (op == 3) plutovg_path_close(p);
        else break;
    }
}

/* The outline of path p (in the space matrix m maps to device pixels), filled or stroked
 * with st's line settings, into g_seg: its segments' count (0 none); the box it covers
 * (inside w x h) in *bx.  Nothing is drawn here: the GPU process covers it. */
static int g_cover_ext[4];   /* (the last outline's extents, before cutting to the bitmap) */
static bool g_last_stroke;   /* (the last outline a stroke's: covered nonzero) */
static int c2d_outline(const plutovg_path_t *p, const plutovg_matrix_t *m, bool stroke, const C2dState *st, int w, int h, C2dBox *bx)
{
    if (!g_cv) {
        g_sc = plutovg_surface_create(1, 1);
        g_cv = g_sc ? plutovg_canvas_create(g_sc) : NULL;
        if (!g_cv) return 0;
    }
    plutovg_canvas_save(g_cv);
    plutovg_canvas_set_matrix(g_cv, m);
    plutovg_canvas_new_path(g_cv);
    plutovg_canvas_add_path(g_cv, p);
    if (stroke) {
        plutovg_canvas_set_line_width(g_cv, (float)st->lw);
        plutovg_canvas_set_line_cap(g_cv, st->cap == 1 ? PLUTOVG_LINE_CAP_ROUND : st->cap == 2 ? PLUTOVG_LINE_CAP_SQUARE : PLUTOVG_LINE_CAP_BUTT);
        plutovg_canvas_set_line_join(g_cv, st->join == 1 ? PLUTOVG_LINE_JOIN_ROUND : st->join == 2 ? PLUTOVG_LINE_JOIN_BEVEL : PLUTOVG_LINE_JOIN_MITER);
        plutovg_canvas_set_miter_limit(g_cv, (float)st->miter);
        float dd[64];
        int nd = st->ndash > 64 ? 64 : st->ndash;
        double tot = 0;
        for (int i = 0; i < nd; i++) { dd[i] = (float)st->dash[i]; tot += st->dash[i]; }
        plutovg_canvas_set_dash(g_cv, (float)st->dash_off, dd, tot > 0 ? nd : 0);
    }
    float r[4] = { 0, 0, 0, 0 };
    int n = plutovg_canvas_outline(g_cv, stroke, &g_seg, &g_segcap, r);
    g_last_stroke = stroke;
    plutovg_canvas_new_path(g_cv);
    plutovg_canvas_restore(g_cv);
    if (n <= 0) return 0;
    int x0 = (int)floorf(r[0]), y0 = (int)floorf(r[1]), x1 = (int)ceilf(r[2]), y1 = (int)ceilf(r[3]);
    g_cover_ext[0] = x0; g_cover_ext[1] = y0; g_cover_ext[2] = x1; g_cover_ext[3] = y1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0 || !(r[2] > r[0]) || !(r[3] > r[1])) return 0;
    bx->x0 = x0; bx->y0 = y0; bx->x1 = x1; bx->y1 = y1;
    return n;
}

/* (the coverage of one pixel (x, y) by g_seg's n segments, of 255: as the GPU process
 * finds it (shaders/can.frag), for isPointInPath) */
static double c2d_area_r(double u) { return u <= 0 ? u : u >= 1 ? 0.5 : u - 0.5 * u * u; }
static int c2d_cov_px(int n, int px, int py, bool eo)
{
    double acc = 0;
    for (int i = 0; i < n; i++) {
        const float *s = g_seg + i * 4;
        double x0 = s[0], y0 = s[1], x1 = s[2], y1 = s[3], dir = 1;
        if (y0 == y1) continue;
        if (y0 > y1) { double t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; dir = -1; }
        double ya = fmax(y0, py), yb = fmin(y1, py + 1.0);
        if (yb <= ya) continue;
        double k = (x1 - x0) / (y1 - y0);
        double ua = x0 + (ya - y0) * k - px, ub = x0 + (yb - y0) * k - px;
        double avg = fabs(ub - ua) < 1e-9 ? fmin(fmax(1.0 - 0.5 * (ua + ub), 0.0), 1.0) : fmin(fmax((c2d_area_r(ub) - c2d_area_r(ua)) / (ub - ua), 0.0), 1.0);
        acc += dir * (yb - ya) * avg;
    }
    acc = fabs(acc);
    double c;
    if (eo) { c = acc - 2 * floor(acc * 0.5); if (c > 1) c = 2 - c; }
    else c = acc < 1 ? acc : 1;
    int v = (int)(c * 256.0 + 1e-3);
    return v > 255 ? 255 : v;
}

/* ---- paints ---- */
static bool c2d_invert(const double *m, double *o)
{
    double det = m[0] * m[3] - m[1] * m[2];
    if (!isfinite(det) || fabs(det) < 1e-12) return false;
    o[0] = m[3] / det; o[1] = -m[1] / det; o[2] = -m[2] / det; o[3] = m[0] / det;
    o[4] = -(o[0] * m[4] + o[2] * m[5]); o[5] = -(o[1] * m[4] + o[3] * m[5]);
    return true;
}

/* (an image source: what a paint or a copy draws from, as the GPU process knows it: one of the tab's
 * images or a canvas's target, and its size) */
typedef struct { uint32_t id; int w, h; } C2dImg;
static void c2d_img_of(JSContextHandle ctx, GCValue src, C2dImg *o);

/* paint array: [kind, m0..m5, ...] where m maps paint space to device pixels; into o's paint fields
 * (paint 5: none) */
static bool c2d_paint(JSContextHandle ctx, const double *a, int n, GCValue src, int smooth, TgCanOp *o)
{
    o->paint = 5;
    if (smooth) o->flags |= TG_CAN_SMOOTH;
    if (n < 1) return false;
    int kind = (int)a[0];
    if (kind == 0) {
        if (n < 5) return false;
        double al = a[4] < 0 ? 0 : a[4] > 1 ? 1 : a[4];
        o->paint = 0;
        o->col[3] = (float)al;
        for (int q = 0; q < 3; q++) o->col[q] = (float)(a[1 + q] / 255.0 * al);
        return true;
    }
    if (n < 7) return false;
    double inv[6];
    if (!c2d_invert(a + 1, inv)) return true;   /* (none) */
    for (int i = 0; i < 6; i++) o->inv[i] = (float)inv[i];
    if (kind >= 1 && kind <= 3) {
        int ng = kind == 2 ? 6 : kind == 1 ? 4 : 3;
        if (n < 7 + ng + 1) return false;
        double g[6] = { 0, 0, 0, 0, 0, 0 };
        for (int i = 0; i < ng; i++) g[i] = a[7 + i];
        int ns = (int)a[7 + ng];
        if (ns < 0 || 8 + ng + ns * 5 > n) return false;
        if (ns == 0) return true;
        if (kind == 1 && g[0] == g[2] && g[1] == g[3]) return true;
        if (kind == 2 && g[0] == g[3] && g[1] == g[4] && g[2] == g[5]) return true;
        for (int i = 0; i < 6; i++) o->g[i] = (float)g[i];
        /* (stops: (offset, r, g, b, a), r g b 0..255, a 0..1, in order) */
        int nk = ns > 65536 ? 65536 : ns;
        o->stop_off = c2d_tabd(a + 8 + ng, (size_t)nk * 5);
        o->stop_n = (uint32_t)nk;
        o->paint = (uint32_t)kind;
        return true;
    }
    if (kind == 4) {
        if (n < 13) return false;
        int rep = (int)a[7];
        if (rep == 0 || rep == 1) o->flags |= TG_CAN_REPX;
        if (rep == 0 || rep == 2) o->flags |= TG_CAN_REPY;
        if (rep == 4) o->flags |= TG_CAN_CLAMP;
        for (int i = 0; i < 4; i++) o->cl[i] = (float)a[8 + i];
        if (n > 12) { if ((int)a[12]) o->flags |= TG_CAN_SMOOTH; else o->flags &= ~TG_CAN_SMOOTH; }
        C2dImg im;
        c2d_img_of(ctx, src, &im);
        if (im.id == TG_CAN_NONE || im.w <= 0 || im.h <= 0) return true;
        o->src = im.id;
        o->paint = 4;
        return true;
    }
    return false;
}

/* ---- one drawing operation ---- */
/* (the operators that touch the whole bitmap) */
static bool c2d_unbounded(int op) { return op == 1 || op == 2 || op == 5 || op == 7 || op == 9; }

/* A fill: g_seg's n segments covered in the paint (pt's paint fields), with st's alpha, operator,
 * shadow and filter, on s's target inside its clip (the GPU process does c2d_finish). */
static void c2d_fill(C2dSurf *s, int n, const C2dBox *b, const TgCanOp *pt, const C2dState *st, uint32_t part, int pox, int poy)
{
    TgCanOp *o = c2d_op(TG_CAN_FILL, s->tgt);
    if (!o) return;
    o->paint = pt->paint; o->src = pt->src; o->stop_off = pt->stop_off; o->stop_n = pt->stop_n;
    memcpy(o->col, pt->col, sizeof o->col); memcpy(o->inv, pt->inv, sizeof o->inv);
    memcpy(o->g, pt->g, sizeof o->g); memcpy(o->cl, pt->cl, sizeof o->cl);
    o->flags = (pt->flags & (TG_CAN_SMOOTH | TG_CAN_REPX | TG_CAN_REPY | TG_CAN_CLAMP)) | part | (st->rule && !g_last_stroke ? TG_CAN_EVENODD : 0);
    o->clip = s->clip;
    if (n > 0) { o->seg_off = c2d_tab(g_seg, (size_t)n * 4); o->seg_n = (uint32_t)n; }
    o->box[0] = b->x0; o->box[1] = b->y0; o->box[2] = b->x1; o->box[3] = b->y1;
    o->alpha = (float)st->alpha;
    o->op_ = (float)st->op;
    for (int i = 0; i < 7; i++) o->sh[i] = (float)st->sh[i];
    if (st->nfilter > 0) { o->filt_off = c2d_tabd(st->filter, (size_t)st->nfilter); o->filt_n = (uint32_t)st->nfilter; }
    o->ox = (float)pox; o->oy = (float)poy;
}

/* How far a filter list reaches past what it filters (blur, drop-shadow). */
static int c2d_filter_reach(const double *f, int n)
{
    int i = 0, reach = 0;
    while (i + 2 <= n) {
        int k = (int)f[i], c = (int)f[i + 1];
        if (i + 2 + c > n) break;
        const double *v = f + i + 2;
        if (k == 1 && c >= 1) reach += (int)ceil(v[0] * 3) + 1;
        if (k == 12 && c >= 2) reach += (int)ceil(fmax(v[0], v[1]) * 3) + 1;
        if (k == 10 && c >= 3) reach += (int)ceil(fabs(v[0]) + fabs(v[1]) + fmax(v[2], c >= 8 ? v[3] : 0) * 3) + 1;
        i += 2 + c;
    }
    return reach;
}

/* ---- JS: argument helpers ---- */
static double *c2d_f64(JSContextHandle ctx, GCValue v, int *n)
{
    *n = 0;
    if (!JS_IsObject(v)) return NULL;
    size_t off = 0, len = 0, bpe = 0;
    GCValue buf = JS_GetTypedArrayBuffer(ctx, v, &off, &len, &bpe);
    if (JS_IsException(buf) || bpe != 8) return NULL;
    size_t sz = 0;
    uint8_t *d = JS_GetArrayBuffer(ctx, &sz, buf);
    if (!d || off + len > sz) return NULL;
    *n = (int)(len / 8);
    return (double *)(d + off);
}

static uint64_t c2d_id(JSContextHandle ctx, GCValue v)
{
    if (JS_IsNumber(v)) { double d = 0; JS_ToFloat64(ctx, &d, v); return d > 0 ? (uint64_t)d : 0; }
    if (JS_IsObject(v)) return (uint64_t)dom_node_of(v);
    return 0;
}

/* (the surface for id at w x h: made, or remade at another size) */
static C2dSurf *c2d_get(JSContextHandle ctx, GCValue idv, GCValue wv, GCValue hv)
{
    uint64_t id = c2d_id(ctx, idv);
    if (!id) return NULL;
    int32_t w = 0, h = 0;
    JS_ToInt32(ctx, &w, wv);
    JS_ToInt32(ctx, &h, hv);
    C2dSurf *s = c2d_find(id);
    int cw_ = s && s->nlayers ? s->layers[0].w : s ? s->w : 0, ch_ = s && s->nlayers ? s->layers[0].h : s ? s->h : 0;
    if (!s || cw_ != w || ch_ != h) s = c2d_make(id, w, h, s ? s->opaque : false);
    if (s && id < C2D_OFF_BASE) s->shown = true;
    return s && s->live ? s : NULL;
}

/* (a video's frames: each put in the image cache as it is drawn from, under its node's key) */
static struct { uint32_t node; uint64_t frame; } g_vid[16];
static void c2d_img_of(JSContextHandle ctx, GCValue src, C2dImg *o)
{
    o->id = TG_CAN_NONE; o->w = o->h = 0;
    ImageCache *ic = display_list_get_image_cache();
    if (JS_IsNumber(src) || JS_IsObject(src)) {
        C2dSurf *s = c2d_find(c2d_id(ctx, src));
        if (s && s->live) {
            o->id = s->base;
            o->w = s->nlayers ? s->layers[0].w : s->w;
            o->h = s->nlayers ? s->layers[0].h : s->h;
            return;
        }
        /* (a video element: the frame it shows now) */
        if (JS_IsObject(src) && ic) {
            extern bool media_video_frame_for_node(uint32_t node, const uint8_t **rgba, int *w, int *h, uint64_t *frame_id);
            uint32_t vn = (uint32_t)dom_node_of(src);
            const uint8_t *vp = NULL;
            int vw = 0, vh = 0;
            uint64_t fid = 0;
            if (vn && media_video_frame_for_node(vn, &vp, &vw, &vh, &fid) && vp && vw > 0 && vh > 0) {
                char key[64];
                snprintf(key, sizeof key, "cyber-c2d-video:%u", vn);
                int k = 0;
                while (k < 16 && g_vid[k].node && g_vid[k].node != vn) k++;
                if (k == 16) k = (int)(vn % 16);
                int hd = -1;
                if (g_vid[k].node == vn && g_vid[k].frame == fid) hd = image_cache_request(ic, key, vw, vh);
                if (hd < 0) {
                    /* (what drew the frame before, drawn before it changes) */
                    canvas2d_flush();
                    hd = image_cache_put_rgba(ic, key, vw, vh, vp);
                    g_vid[k].node = vn; g_vid[k].frame = fid;
                }
                if (hd >= 0 && (uint32_t)hd < TG_CAN_PRIVATE) { o->id = (uint32_t)hd; o->w = vw; o->h = vh; }
            }
        }
        return;
    }
    if (!JS_IsString(src)) return;
    const char *url = JS_ToCString(ctx, src);
    if (!url || !ic) return;
    /* (at its natural size when known: asking for no size re-decodes a vector image) */
    int nw0 = 0, nh0 = 0;
    image_cache_natural_size_paint(ic, url, &nw0, &nh0);
    int hd = image_cache_request(ic, url, nw0, nh0);
    if (hd < 0) return;
    int w = 0, h = 0;
    if (!image_cache_ready(ic, hd, &w, &h)) {
        for (int k = 0; k < 100 && !image_cache_ready(ic, hd, &w, &h); k++) {
            image_cache_wait_pending_ms(ic, 50);
            image_cache_process_pending(ic);
            hd = image_cache_request(ic, url, nw0, nh0);
            if (hd < 0) return;
        }
        if (!image_cache_ready(ic, hd, &w, &h)) return;
    }
    if ((uint32_t)hd >= TG_CAN_PRIVATE || w <= 0 || h <= 0) return;
    o->id = (uint32_t)hd; o->w = w; o->h = h;
}

/* __c2dReset(id, w, h, opaque): a new, cleared bitmap; its clips and layers gone */
static GCValue js_c2d_reset(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 3) return JS_UNDEFINED;
    uint64_t id = c2d_id(ctx, argv[0]);
    int32_t w = 0, h = 0;
    JS_ToInt32(ctx, &w, argv[1]);
    JS_ToInt32(ctx, &h, argv[2]);
    bool opq = argc > 3 && JS_ToBool(ctx, argv[3]);
    if (!id) return JS_UNDEFINED;
    /* (a placeholder's bitmap resized from a worker: the element's size attributes follow) */
    if (id < C2D_OFF_BASE && JS_IsNumber(argv[0])) {
        char buf[16];
        const char *nm[2] = { "width", "height" };
        int32_t v[2] = { w, h };
        for (int k = 0; k < 2; k++) {
            snprintf(buf, sizeof buf, "%d", (int)v[k]);
            const char *cur = dom_get_attr_str((NodeId)id, nm[k]);
            if (!cur || strcmp(cur, buf)) dom_set_attr_str((NodeId)id, nm[k], buf);
        }
    }
    C2dSurf *s = c2d_make(id, w, h, opq);
    if (s) { s->shown = true; g_cpu_keep = true; c2d_changed(s); g_cpu_keep = false; }
    return JS_UNDEFINED;
}

/* __c2dNodeId(el): an element's id as canvas2d.c keys its bitmap (for another realm of this thread) */
static GCValue js_c2d_node_id(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    return JS_NewFloat64(ctx, argc > 0 ? (double)c2d_id(ctx, argv[0]) : 0.0);
}

/* __c2dNew(): an id for an offscreen bitmap */
static GCValue js_c2d_new(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewFloat64(ctx, (double)g_next_off++);
}

static GCValue js_c2d_free(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    if (s) {
        c2d_free_state(s);
        if (s->live && s->base != TG_CAN_NONE) c2d_op(TG_CAN_FREE, s->base);
        s->live = false;
        s->base = s->tgt = TG_CAN_NONE;
        s->w = s->h = 0;
        if (s->cpu == g_cpu_cv_on && g_cpu_cv) { plutovg_canvas_destroy(g_cpu_cv); g_cpu_cv = NULL; g_cpu_cv_on = NULL; }
        c2d_cpu_drop(s);
    }
    return JS_UNDEFINED;
}

/* (draw, text, elem on the open layer's twin as well: what is drawn there moved by its offset) */
static C2dLayer *c2d_twin_of(C2dSurf *s)
{
    C2dLayer *L = s && s->nlayers ? &s->layers[s->nlayers - 1] : NULL;
    return L && L->twin != TG_CAN_NONE && s->clip == TG_CAN_NONE ? L : NULL;
}
typedef GCValue (*C2dFn)(JSContextHandle, GCValue, int, GCValue *);
static GCValue c2d_with_twin(C2dFn fn, JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue r = fn(ctx, this_val, argc, argv);
    if (argc > 0) {
        C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
        C2dLayer *L = c2d_twin_of(s);
        if (L) {
            uint32_t keep = s->tgt, twin = L->twin;
            int dx = L->tdx, dy = L->tdy;
            s->tgt = twin; s->ox += dx; s->oy += dy;
            fn(ctx, this_val, argc, argv);
            /* (the surface again: drawing may have remade it) */
            s = c2d_find(c2d_id(ctx, argv[0]));
            if (s && s->tgt == twin) { s->tgt = keep; s->ox -= dx; s->oy -= dy; }
        }
    }
    return r;
}

/* (clearRect's device rectangle, path pa, on s's copy: whether the copy is still right after it; one covering the
 * bitmap makes a copy) */
static bool c2d_cpu_clear(C2dSurf *s, const double *pa, int pn)
{
    if (c2d_cpu_mode() <= 0 || s->opaque || !c2d_cpu_plain(s)) return false;
    if (pn != 13 || pa[0] != 0 || pa[3] != 1 || pa[6] != 1 || pa[9] != 1 || pa[12] != 3) return false;
    const double X[4] = { pa[1], pa[4], pa[7], pa[10] }, Y[4] = { pa[2], pa[5], pa[8], pa[11] };
    bool axis = (Y[0] == Y[1] && X[1] == X[2] && Y[2] == Y[3] && X[3] == X[0]) || (X[0] == X[1] && Y[1] == Y[2] && X[2] == X[3] && Y[3] == Y[0]);
    if (!axis) return false;
    double x0 = fmin(fmin(X[0], X[1]), X[2]), x1 = fmax(fmax(X[0], X[1]), X[2]);
    double y0 = fmin(fmin(Y[0], Y[1]), Y[2]), y1 = fmax(fmax(Y[0], Y[1]), Y[2]);
    if (x0 <= 0 && y0 <= 0 && x1 >= s->w && y1 >= s->h) { c2d_cpu_fresh(s); return s->cpu_ok; }
    if (!s->cpu_ok) return false;
    /* (part of it: whole pixels only, as the GPU process covers them) */
    if (x0 != floor(x0) || x1 != floor(x1) || y0 != floor(y0) || y1 != floor(y1)) return false;
    int ix0 = x0 < 0 ? 0 : (int)x0, iy0 = y0 < 0 ? 0 : (int)y0, ix1 = x1 > s->w ? s->w : (int)x1, iy1 = y1 > s->h ? s->h : (int)y1;
    if (s->cpu && ix1 > ix0 && iy1 > iy0) {
        unsigned char *d = plutovg_surface_get_data(s->cpu);
        int st = plutovg_surface_get_stride(s->cpu);
        for (int y = iy0; y < iy1; y++) memset(d + (size_t)y * st + (size_t)ix0 * 4, 0, (size_t)(ix1 - ix0) * 4);
    }
    return true;
}

/* __c2dDraw(id, w, h, mode, path, paint, state, src): mode 0 fill, 1 stroke, 2 clip, 3 clear */
static GCValue js_c2d_draw0(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 7) return JS_UNDEFINED;
    C2dSurf *s = c2d_get(ctx, argv[0], argv[1], argv[2]);
    if (!s) return JS_UNDEFINED;
    int32_t mode = 0;
    JS_ToInt32(ctx, &mode, argv[3]);
    int pn = 0, qn = 0, sn = 0;
    double *pa = c2d_f64(ctx, argv[4], &pn), *qa = c2d_f64(ctx, argv[5], &qn), *sa = c2d_f64(ctx, argv[6], &sn);
    C2dState st;
    if (!pa || !c2d_state(sa, sn, &st)) return JS_UNDEFINED;
    /* (the paint first: fetching an image can run script (load events), which may draw on canvases) */
    TgCanOp pt;
    memset(&pt, 0, sizeof pt);
    bool pt_ok = mode <= 1 && c2d_paint(ctx, qa, qn, argc > 7 ? argv[7] : JS_UNDEFINED, st.smooth, &pt);
    s = c2d_get(ctx, argv[0], argv[1], argv[2]);
    if (!s) return JS_UNDEFINED;
    plutovg_path_t *p = plutovg_path_create();
    if (!p) return JS_UNDEFINED;
    c2d_path_build(p, pa, pn);
    if (s->ox || s->oy) { st.m[4] += s->ox; st.m[5] += s->oy; plutovg_matrix_t tm; plutovg_matrix_init_translate(&tm, (float)s->ox, (float)s->oy); plutovg_path_transform(p, &tm); }
    plutovg_matrix_t m;
    plutovg_matrix_init_identity(&m);
    if (mode == 1) {
        /* (a stroke: its path taken back to user space, stroked with the line width there) */
        double inv[6];
        if (!c2d_invert(st.m, inv)) { plutovg_path_destroy(p); return JS_UNDEFINED; }
        plutovg_matrix_t im;
        plutovg_matrix_init(&im, (float)inv[0], (float)inv[1], (float)inv[2], (float)inv[3], (float)inv[4], (float)inv[5]);
        plutovg_path_transform(p, &im);
        plutovg_matrix_init(&m, (float)st.m[0], (float)st.m[1], (float)st.m[2], (float)st.m[3], (float)st.m[4], (float)st.m[5]);
    }
    C2dBox b = { 0, 0, 0, 0 };
    int n = c2d_outline(p, &m, mode == 1, &st, s->w, s->h, &b);
    /* (a shadow of a shape reaching off the bitmap: the shadow made from the shape moved by its offset, and
     * painted with the paint moved too, before the shape itself) */
    bool split = false;
    if (mode <= 1 && pt_ok && !st.nfilter && st.sh[3] > 0 && (st.sh[4] != 0 || st.sh[5] != 0) &&
        (g_cover_ext[0] < 0 || g_cover_ext[1] < 0 || g_cover_ext[2] > s->w || g_cover_ext[3] > s->h)) {
        int sox = (int)lround(st.sh[4]), soy = (int)lround(st.sh[5]);
        plutovg_matrix_t m2 = m;
        m2.e += (float)sox; m2.f += (float)soy;
        C2dBox b2;
        int n2 = c2d_outline(p, &m2, mode == 1, &st, s->w, s->h, &b2);
        if (n2 > 0) {
            C2dState s2 = st;
            s2.sh[4] = s2.sh[5] = 0;
            c2d_fill(s, n2, &b2, &pt, &s2, TG_CAN_PART_SHADOW, s->ox + sox, s->oy + soy);
            c2d_changed(s);
        }
        split = true;
        n = c2d_outline(p, &m, mode == 1, &st, s->w, s->h, &b);
    }
    plutovg_path_destroy(p);
    if (mode == 2) {
        uint32_t out = c2d_alloc();
        if (out == TG_CAN_NONE) return JS_UNDEFINED;
        TgCanOp *o = c2d_op(TG_CAN_CLIP, s->tgt);
        if (!o) { c2d_unref(out); return JS_UNDEFINED; }
        o->out = out;
        o->clip = s->clip;
        o->flags = st.rule ? TG_CAN_EVENODD : 0;
        if (n > 0) {
            o->seg_off = c2d_tab(g_seg, (size_t)n * 4); o->seg_n = (uint32_t)n;
            o->box[0] = b.x0; o->box[1] = b.y0; o->box[2] = b.x1; o->box[3] = b.y1;
        }
        c2d_unref(s->clip);
        s->clip = out;
        return JS_UNDEFINED;
    }
    if (n <= 0) {
        /* (nothing covered: an unbounded operator still clears) */
        if (mode <= 1 && c2d_unbounded(st.op)) {
            C2dBox z = { 0, 0, 0, 0 };
            c2d_fill(s, 0, &z, &pt, &st, 0, s->ox, s->oy);
            c2d_changed(s);
        }
        return JS_UNDEFINED;
    }
    if (mode == 3) {
        g_cpu_keep = c2d_cpu_clear(s, pa, pn);
        TgCanOp *o = c2d_op(TG_CAN_CLEAR, s->tgt);
        if (o) {
            o->clip = s->clip;
            o->flags = st.rule ? TG_CAN_EVENODD : 0;
            o->seg_off = c2d_tab(g_seg, (size_t)n * 4); o->seg_n = (uint32_t)n;
            o->box[0] = b.x0; o->box[1] = b.y0; o->box[2] = b.x1; o->box[3] = b.y1;
        }
        c2d_changed(s);
        g_cpu_keep = false;
        return JS_UNDEFINED;
    }
    if (pt_ok) c2d_fill(s, n, &b, &pt, &st, split ? TG_CAN_PART_SHAPE : 0, s->ox, s->oy);
    c2d_changed(s);
    return JS_UNDEFINED;
}
static GCValue js_c2d_draw(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    return c2d_with_twin(js_c2d_draw0, ctx, this_val, argc, argv);
}

static GCValue js_c2d_save(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    if (!s || !s->live) return JS_UNDEFINED;
    if (s->nstack == s->capstack) {
        int nc = s->capstack ? s->capstack * 2 : 8;
        uint32_t *nv = (uint32_t *)realloc(s->stack, (size_t)nc * sizeof *nv);
        if (!nv) return JS_UNDEFINED;
        s->stack = nv; s->capstack = nc;
    }
    c2d_ref(s->clip);
    s->stack[s->nstack++] = s->clip;
    return JS_UNDEFINED;
}

static GCValue js_c2d_restore(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    if (!s || !s->nstack) return JS_UNDEFINED;
    c2d_unref(s->clip);
    s->clip = s->stack[--s->nstack];
    return JS_UNDEFINED;
}

/* __c2dBeginLayer(id, alpha, op, shadow[7], filter): what follows drawn on a new transparent bitmap */
static GCValue js_c2d_begin_layer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 4) return JS_UNDEFINED;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    if (!s || !s->live) return JS_UNDEFINED;
    if (s->nlayers == s->caplayers) {
        int nc = s->caplayers ? s->caplayers * 2 : 4;
        C2dLayer *nv = (C2dLayer *)realloc(s->layers, (size_t)nc * sizeof *nv);
        if (!nv) return JS_UNDEFINED;
        s->layers = nv; s->caplayers = nc;
    }
    int fn0 = 0;
    double *f0 = argc > 4 ? c2d_f64(ctx, argv[4], &fn0) : NULL;
    /* (a filter reaching out: a margin round the canvas, so what is drawn past its edges can still reach in) */
    int M = f0 && fn0 > 0 ? c2d_filter_reach(f0, fn0) : 0;
    /* (one sharp drop shadow, offset past what a margin holds: a twin bitmap instead) */
    bool twin_ = false;
    int tdx_ = 0, tdy_ = 0;
    if (M > 1024 && f0 && fn0 >= 9 && (int)f0[0] == 10 && (int)f0[1] + 2 == fn0 && (int)f0[1] >= 7 &&
        f0[4] == 0.0 && ((int)f0[1] < 8 || f0[5] == 0.0)) {
        twin_ = true; tdx_ = (int)lround(f0[2]); tdy_ = (int)lround(f0[3]); M = 0;
    }
    if (M > 1024) M = 1024;
    if ((uint64_t)(s->w + 2 * M) * (uint64_t)(s->h + 2 * M) > C2D_MAX_PX || s->w + 2 * M > 16384 || s->h + 2 * M > 16384) M = 0;
    uint32_t fresh = c2d_alloc();
    if (fresh == TG_CAN_NONE) return JS_UNDEFINED;
    TgCanOp *o = c2d_op(TG_CAN_RESET, fresh);
    if (!o) { g_ref[fresh] = 0; return JS_UNDEFINED; }
    o->w = (uint32_t)(s->w + 2 * M); o->h = (uint32_t)(s->h + 2 * M);
    C2dLayer *L = &s->layers[s->nlayers++];
    memset(L, 0, sizeof *L);
    L->twin = TG_CAN_NONE;
    if (twin_) {
        uint32_t tw = c2d_alloc();
        TgCanOp *ot = tw != TG_CAN_NONE ? c2d_op(TG_CAN_RESET, tw) : NULL;
        if (ot) { ot->w = (uint32_t)s->w; ot->h = (uint32_t)s->h; L->twin = tw; L->tdx = tdx_; L->tdy = tdy_; }
        else if (tw != TG_CAN_NONE) g_ref[tw] = 0;
    }
    L->w = s->w; L->h = s->h; L->ox = s->ox; L->oy = s->oy;
    s->w += 2 * M; s->h += 2 * M; s->ox += M; s->oy += M;
    L->tgt = s->tgt;
    L->clip = s->clip;
    s->clip = TG_CAN_NONE;
    L->depth = s->nstack;
    JS_ToFloat64(ctx, &L->alpha, argv[1]);
    int32_t op = 0;
    JS_ToInt32(ctx, &op, argv[2]);
    L->op = op;
    int sn = 0, fn = 0;
    double *sh = c2d_f64(ctx, argv[3], &sn);
    for (int i = 0; i < 7 && i < sn; i++) L->sh[i] = sh[i];
    double *f = argc > 4 ? c2d_f64(ctx, argv[4], &fn) : NULL;
    if (argc > 5) L->discard = JS_ToBool(ctx, argv[5]) > 0;
    if (argc > 6) L->own_filter = JS_ToBool(ctx, argv[6]) > 0;
    int32_t nown = -1;
    if (argc > 7) JS_ToInt32(ctx, &nown, argv[7]);
    L->nown = nown;
    if (f && fn > 0) { L->filter = (double *)malloc(sizeof(double) * fn); if (L->filter) { memcpy(L->filter, f, sizeof(double) * fn); L->nfilter = fn; } }
    s->tgt = fresh;
    return JS_UNDEFINED;
}

static GCValue js_c2d_end_layer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    if (!s || !s->nlayers) return JS_UNDEFINED;
    C2dLayer L = s->layers[--s->nlayers];
    uint32_t layer = s->tgt;
    int mx = s->ox - L.ox, my = s->oy - L.oy;
    /* (clips saved inside the layer dropped) */
    while (s->nstack > L.depth) c2d_unref(s->stack[--s->nstack]);
    c2d_unref(s->clip);
    s->tgt = L.tgt;
    s->clip = L.clip;
    s->w = L.w; s->h = L.h; s->ox = L.ox; s->oy = L.oy;
    if (!L.discard) {
        TgCanOp *o = c2d_op(TG_CAN_LAYER_END, s->tgt);
        if (o) {
            o->src = layer;
            o->clip = s->clip;
            o->alpha = (float)L.alpha;
            o->op_ = (float)L.op;
            for (int i = 0; i < 7; i++) o->sh[i] = (float)L.sh[i];
            if (L.nfilter > 0) { o->filt_off = c2d_tabd(L.filter, (size_t)L.nfilter); o->filt_n = (uint32_t)L.nfilter; }
            o->nown = (float)L.nown;
            if (L.own_filter) o->flags |= TG_CAN_OWN_FILTER;
            if (L.twin != TG_CAN_NONE) { o->flags |= TG_CAN_TWIN; o->src2 = L.twin; }
            o->dx = (float)mx; o->dy = (float)my;
        }
    }
    c2d_unref(layer);
    c2d_unref(L.twin);
    free(L.filter);
    c2d_changed(s);
    return JS_UNDEFINED;
}

/* (the canvas's bitmap as the GPU process has it now: straight RGBA, its size; NULL none) */
static uint8_t *c2d_read(C2dSurf *s, int *w, int *h)
{
    *w = *h = 0;
    if (!s || !s->live || s->base == TG_CAN_NONE) return NULL;
    canvas2d_flush();
    uint8_t *px = NULL;
    if (!image_cache_read_now((int)s->base, w, h, &px)) { free(px); *w = *h = 0; return NULL; }
    return px;
}

/* __c2dGet(id, x, y, w, h): an ArrayBuffer of unpremultiplied RGBA (outside: transparent) */
static GCValue js_c2d_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 5) return JS_UNDEFINED;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    int32_t x = 0, y = 0, w = 0, h = 0;
    JS_ToInt32(ctx, &x, argv[1]); JS_ToInt32(ctx, &y, argv[2]); JS_ToInt32(ctx, &w, argv[3]); JS_ToInt32(ctx, &h, argv[4]);
    if (w <= 0 || h <= 0 || (uint64_t)w * h > C2D_MAX_PX) return JS_UNDEFINED;
    uint8_t *o = (uint8_t *)calloc((size_t)w * h, 4);
    if (!o) return JS_UNDEFINED;
    int bw = 0, bh = 0;
    uint8_t *px = NULL;
    if (s && s->live && s->cpu_ok && s->nlayers == 0 && c2d_cpu_mode() > 0) {
        /* (from the copy: premultiplied ARGB words to straight RGBA, as the GPU process's read gives) */
        bw = s->w; bh = s->h;
        px = (uint8_t *)calloc((size_t)bw * bh, 4);
        if (px && s->cpu) {
            const unsigned char *d = plutovg_surface_get_data(s->cpu);
            int st = plutovg_surface_get_stride(s->cpu);
            int y0 = y < 0 ? 0 : y, y1 = y + h > bh ? bh : y + h, x0 = x < 0 ? 0 : x, x1 = x + w > bw ? bw : x + w;
            for (int yy = y0; yy < y1; yy++) {
                const uint32_t *row = (const uint32_t *)(d + (size_t)yy * st);
                uint8_t *q = px + ((size_t)yy * bw + x0) * 4;
                for (int xx = x0; xx < x1; xx++, q += 4) {
                    uint32_t v = row[xx], a = v >> 24;
                    if (!a) continue;
                    uint32_t r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
                    if (a < 255) { r = (r * 255 + a / 2) / a; g = (g * 255 + a / 2) / a; b = (b * 255 + a / 2) / a; }
                    q[0] = (uint8_t)(r > 255 ? 255 : r); q[1] = (uint8_t)(g > 255 ? 255 : g); q[2] = (uint8_t)(b > 255 ? 255 : b); q[3] = (uint8_t)a;
                }
            }
        }
        if (c2d_cpu_mode() == 2 && px) {
            /* (checked: the GPU process's pixels beside the copy's, the largest difference logged) */
            int gw = 0, gh = 0;
            uint8_t *gp = c2d_read(s, &gw, &gh);
            if (gp && gw == bw && gh == bh) {
                int worst = 0; long nd = 0;
                for (int yy = y < 0 ? 0 : y; yy < y + h && yy < bh; yy++)
                    for (int xx = x < 0 ? 0 : x; xx < x + w && xx < bw; xx++)
                        for (int e = 0; e < 4; e++) {
                            int dd = abs((int)px[((size_t)yy * bw + xx) * 4 + e] - (int)gp[((size_t)yy * bw + xx) * 4 + e]);
                            if (e < 3 && px[((size_t)yy * bw + xx) * 4 + 3] < 32) dd = 0;   /* (color under faint alpha: rounding) */
                            if (dd > worst) worst = dd;
                            if (dd > 8) nd++;
                        }
                fprintf(stderr, "[c2d-cpu] read %dx%d of %dx%d: largest difference %d, %ld values off by more than 8\n", w, h, bw, bh, worst, nd);
            }
            free(gp);
        }
    } else px = c2d_read(s, &bw, &bh);
    if (px) {
        for (int j = 0; j < h; j++) {
            int sy = y + j;
            if (sy < 0 || sy >= bh) continue;
            for (int i = 0; i < w; i++) {
                int sx = x + i;
                if (sx < 0 || sx >= bw) continue;
                const uint8_t *p = px + ((size_t)sy * bw + sx) * 4;
                uint8_t *q = o + ((size_t)j * w + i) * 4;
                if (s->opaque) { for (int e = 0; e < 3; e++) q[e] = (uint8_t)((p[e] * p[3] + 127) / 255); q[3] = 255; continue; }
                memcpy(q, p, 4);
            }
        }
        free(px);
    }
    GCValue r = JS_NewArrayBufferCopy(ctx, o, (size_t)w * h * 4);
    free(o);
    return r;
}

/* __c2dPut(id, cw, ch, data, iw, ih, dx, dy, x0, y0, x1, y1): ImageData's pixels written as they are */
static GCValue js_c2d_put(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 12) return JS_UNDEFINED;
    C2dSurf *s = c2d_get(ctx, argv[0], argv[1], argv[2]);
    if (!s) return JS_UNDEFINED;
    size_t off = 0, len = 0, bpe = 0;
    GCValue buf = JS_GetTypedArrayBuffer(ctx, argv[3], &off, &len, &bpe);
    if (JS_IsException(buf)) return JS_UNDEFINED;
    size_t sz = 0;
    uint8_t *d = JS_GetArrayBuffer(ctx, &sz, buf);
    int32_t v[8];
    for (int i = 0; i < 8; i++) JS_ToInt32(ctx, &v[i], argv[4 + i]);
    int iw = v[0], ih = v[1], dx = v[2], dy = v[3];
    if (!d || iw <= 0 || ih <= 0 || iw > 16384 || ih > 16384 || (size_t)iw * ih * 4 > len || off + len > sz) return JS_UNDEFINED;
    size_t nb = (size_t)iw * ih * 4;
    if (nb > TG_CAN_MAX_BYTES) return JS_UNDEFINED;
    /* (only the rows written, as an image of their own) */
    int y0 = v[5] < 0 ? 0 : v[5], y1 = v[7] > ih ? ih : v[7];
    int x0 = v[4] < 0 ? 0 : v[4], x1 = v[6] > iw ? iw : v[6];
    if (y1 <= y0 || x1 <= x0) return JS_UNDEFINED;
    d += off;
    size_t rows = (size_t)(y1 - y0) * iw * 4;
    if (g_nqb + rows > TG_CAN_MAX_BYTES) canvas2d_flush();
    TgCanOp *o = c2d_op(TG_CAN_PUT, s->tgt);
    if (!o) return JS_UNDEFINED;
    o->byte_off = c2d_bytes(d + (size_t)y0 * iw * 4, rows);
    o->byte_n = (uint32_t)rows;
    o->w = (uint32_t)iw; o->h = (uint32_t)(y1 - y0);
    o->box[0] = x0; o->box[1] = 0; o->box[2] = x1; o->box[3] = y1 - y0;
    o->dx = (float)dx; o->dy = (float)(dy + y0);
    c2d_changed(s);
    return JS_UNDEFINED;
}

/* __c2dCopy(dst, src[, sx, sy, sw, sh]): dst a copy of src's bitmap (or a part); returns its size or null */
static GCValue js_c2d_copy(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2) return JS_NULL;
    uint64_t did = c2d_id(ctx, argv[0]);
    C2dImg im;
    c2d_img_of(ctx, argv[1], &im);
    if (!did || im.id == TG_CAN_NONE) return JS_NULL;
    int32_t sx = 0, sy = 0, sw = im.w, sh = im.h;
    if (argc >= 6) { JS_ToInt32(ctx, &sx, argv[2]); JS_ToInt32(ctx, &sy, argv[3]); JS_ToInt32(ctx, &sw, argv[4]); JS_ToInt32(ctx, &sh, argv[5]); }
    if (sw <= 0 || sh <= 0 || sw > 16384 || sh > 16384 || (uint64_t)sw * sh > C2D_MAX_PX) return JS_NULL;
    /* (a canvas copied into itself: the part kept aside first, its bitmap about to be dropped) */
    C2dSurf *d0 = c2d_find(did);
    uint32_t src = im.id, tmp = TG_CAN_NONE;
    if (d0 && d0->live && d0->base == im.id) {
        tmp = c2d_alloc();
        TgCanOp *r0 = tmp != TG_CAN_NONE ? c2d_op(TG_CAN_RESET, tmp) : NULL;
        if (r0) { r0->w = (uint32_t)sw; r0->h = (uint32_t)sh; }
        TgCanOp *o = r0 ? c2d_op(TG_CAN_COPY, tmp) : NULL;
        if (!o) { if (tmp != TG_CAN_NONE) g_ref[tmp] = 0; return JS_NULL; }
        o->src = im.id; o->w = (uint32_t)sw; o->h = (uint32_t)sh; o->sx = (float)sx; o->sy = (float)sy;
        src = tmp; sx = sy = 0;
    }
    C2dSurf *s = c2d_make(did, sw, sh, false);
    if (!s || !s->live) { c2d_unref(tmp); return JS_NULL; }
    s->cpu_ok = false;   /* (the copy's pixels: the GPU process's) */
    if (did < C2D_OFF_BASE) { s->shown = true; c2d_changed(s); }
    TgCanOp *o = c2d_op(TG_CAN_COPY, s->base);
    if (o) { o->src = src; o->w = (uint32_t)sw; o->h = (uint32_t)sh; o->sx = (float)sx; o->sy = (float)sy; }
    c2d_unref(tmp);
    GCValue r = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, r, 0, JS_NewInt32(ctx, sw));
    JS_SetPropertyUint32(ctx, r, 1, JS_NewInt32(ctx, sh));
    return r;
}

/* __c2dSize(src): [w, h] of an image source's pixels, or null */
static GCValue js_c2d_size(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    C2dImg im;
    c2d_img_of(ctx, argv[0], &im);
    if (im.id == TG_CAN_NONE) return JS_NULL;
    GCValue r = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, r, 0, JS_NewInt32(ctx, im.w));
    JS_SetPropertyUint32(ctx, r, 1, JS_NewInt32(ctx, im.h));
    return r;
}

typedef struct { uint8_t *d; size_t n, cap; } C2dBuf;
static void c2d_png_write(void *closure, void *data, int size)
{
    C2dBuf *b = (C2dBuf *)closure;
    if (b->n + (size_t)size > b->cap) {
        size_t nc = (b->cap ? b->cap * 2 : 4096);
        while (nc < b->n + (size_t)size) nc *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->d, nc);
        if (!nd) return;
        b->d = nd; b->cap = nc;
    }
    memcpy(b->d + b->n, data, (size_t)size);
    b->n += (size_t)size;
}

/* __c2dPng(id[, jpegQuality]): the bitmap encoded (PNG, or JPEG when a quality is given), an ArrayBuffer */
static GCValue js_c2d_png(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    int bw = 0, bh = 0;
    uint8_t *px = c2d_read(s, &bw, &bh);
    if (!px) return JS_NULL;
    plutovg_surface_t *sf = plutovg_surface_create(bw, bh);
    if (!sf) { free(px); return JS_NULL; }
    uint8_t *d = plutovg_surface_get_data(sf);
    int stride = plutovg_surface_get_stride(sf);
    for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++) {
        const uint8_t *p = px + ((size_t)y * bw + x) * 4;
        uint32_t a = s->opaque ? 255 : p[3], A = p[3];
        uint32_t v = a << 24 | (p[0] * A + 127) / 255 << 16 | (p[1] * A + 127) / 255 << 8 | (p[2] * A + 127) / 255;
        memcpy(d + (size_t)y * stride + (size_t)x * 4, &v, 4);
    }
    free(px);
    C2dBuf b = { 0 };
    double q = -1;
    if (argc > 1 && JS_IsNumber(argv[1])) JS_ToFloat64(ctx, &q, argv[1]);
    bool ok = q >= 0 ? plutovg_surface_write_to_jpg_stream(sf, c2d_png_write, &b, (int)(q * 100)) : plutovg_surface_write_to_png_stream(sf, c2d_png_write, &b);
    plutovg_surface_destroy(sf);
    GCValue r = ok && b.d ? JS_NewArrayBufferCopy(ctx, b.d, b.n) : JS_NULL;
    free(b.d);
    return r;
}

/* ---- text ---- */
/* (weight: + 1000 x the stretch in tenths of a percent; italic 1, oblique 2) */
static int c2d_font(JSContextHandle ctx, GCValue fam, int32_t weight, int italic)
{
    const char *f = JS_ToCString(ctx, fam);
    int stretch = weight / 1000;   /* (tenths) */
    weight %= 1000;
    const char *fl = f && *f ? f : "sans-serif";
    int q0 = font_registry_queued_count();
    int slot = font_registry_resolve_style(fl, weight > 0 ? weight : 400, italic == 1, italic == 2, 14.0f, stretch > 0 ? (float)stretch / 10.0f : 100.0f);
    /* (a web face it asked for now, not loaded: loaded, the script waited on the face set's ready for it) */
    if (font_registry_queued_count() > q0 && font_registry_load_pending() > 0)
        slot = font_registry_resolve_style(fl, weight > 0 ? weight : 400, italic == 1, italic == 2, 14.0f, stretch > 0 ? (float)stretch / 10.0f : 100.0f);
    if (slot < 0) slot = font_registry_default_slot();
    return slot;
}

/* __c2dSpanW(text, family, weight, italic, size, [a0, b0, a1, b1, ...]): the advance of each UTF-16 range [a, b) of text,
 * with what is around it counted (fullwidth punctuation side by side), as the page's text is measured */
static GCValue js_c2d_span_w(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 6) return JS_NULL;
    int pn = 0;
    double *pa0 = c2d_f64(ctx, argv[5], &pn);
    /* (a copy: the typed array's own storage is not ours to keep) */
    double *pa = pa0 && pn > 0 ? (double *)malloc((size_t)pn * sizeof(double)) : NULL;
    if (pa) memcpy(pa, pa0, (size_t)pn * sizeof(double));
    size_t n = 0;
    const char *txt = JS_ToCStringLen(ctx, &n, argv[0]);
    int32_t weight = 400, italic = 0;
    double size = 10;
    JS_ToInt32(ctx, &weight, argv[2]);
    JS_ToInt32(ctx, &italic, argv[3]);
    JS_ToFloat64(ctx, &size, argv[4]);
    int slot = c2d_font(ctx, argv[1], weight, italic);
    TextShaper *sh = slot >= 0 ? font_registry_slot(slot) : NULL;
    if (!txt || !sh || !(size > 0) || !pa) { free(pa); return JS_NULL; }
    char *t = (char *)malloc(n + 1);
    size_t *b16 = (size_t *)malloc((n + 2) * sizeof(size_t));   /* (the byte each UTF-16 offset is at) */
    if (!t || !b16) { free(t); free(b16); free(pa); return JS_NULL; }
    for (size_t i = 0; i < n; i++) { char c = txt[i]; t[i] = (c == '\t' || c == '\n' || c == '\f' || c == '\r') ? ' ' : c; }
    t[n] = 0;
    size_t u = 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)t[i];
        size_t l = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        b16[u++] = i;
        if (l == 4) b16[u++] = i + l;   /* (a surrogate pair: its second unit, past it) */
        i += l;
    }
    b16[u] = n;
    /* (the scale: the page's measure of all of it to the outline's advance) */
    char *out = NULL;
    size_t len = 0, cap = 0;
    double adv = text_shaper_outline_path(sh, t, n, size, 0, 0, &out, &len, &cap);
    free(out);
    double full = text_shaper_span_width(sh, t, 0, n, 1.0f);
    double k = full > 0 ? adv / full : 0;
    GCValue r = JS_NewArray(ctx);
    for (int q = 0; q + 1 < pn; q += 2) {
        size_t a = (size_t)pa[q], b = (size_t)pa[q + 1];
        if (a > u) a = u;
        if (b > u) b = u;
        double w = b > a ? text_shaper_span_width(sh, t, b16[a], b16[b], 1.0f) * k : 0;
        JS_SetPropertyUint32(ctx, r, (uint32_t)(q / 2), JS_NewFloat64(ctx, w));
    }
    free(t); free(b16); free(pa);
    return r;
}

/* __c2dBidi(text, rtl): the bidi embedding level of each UTF-16 unit of text, a paragraph of base direction rtl (UAX #9, L1 applied) */
static GCValue js_c2d_bidi(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    GCValue len_v = JS_GetPropertyStr(ctx, argv[0], "length");
    int32_t n = 0;
    JS_ToInt32(ctx, &n, len_v);
    if (n <= 0 || n > 100000) return JS_NewArray(ctx);
    int32_t rtl = 0;
    if (argc > 1) JS_ToInt32(ctx, &rtl, argv[1]);
    uint32_t *cp = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
    int *unit = (int *)malloc((size_t)n * sizeof(int));
    uint8_t *lv = (uint8_t *)malloc((size_t)n);
    if (!cp || !unit || !lv) { free(cp); free(unit); free(lv); return JS_NULL; }
    GCValue cca = JS_GetPropertyStr(ctx, argv[0], "charCodeAt");
    int k = 0;
    uint32_t *cu = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
    if (!cu) { free(cp); free(unit); free(lv); return JS_NULL; }
    for (int i = 0; i < n; i++) {
        GCValue a = JS_NewInt32(ctx, i);
        GCValue r = JS_Call(ctx, cca, argv[0], 1, &a);
        int32_t c = 0;
        JS_ToInt32(ctx, &c, r);
        cu[i] = (uint32_t)c;
    }
    for (int i = 0; i < n; i++) {
        uint32_t c = cu[i];
        unit[i] = k;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && cu[i + 1] >= 0xDC00 && cu[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (cu[i + 1] - 0xDC00);
            unit[i + 1] = k;
            i++;
        }
        cp[k++] = c;
    }
    int pl = bidi_resolve(cp, k, rtl ? 1 : 0, lv);
    if (pl < 0) pl = rtl ? 1 : 0;
    bidi_line_levels(cp, 0, k, pl, lv);
    GCValue out = JS_NewArray(ctx);
    for (int i = 0; i < n; i++) JS_SetPropertyUint32(ctx, out, (uint32_t)i, JS_NewInt32(ctx, lv[unit[i]]));
    free(cp); free(unit); free(lv); free(cu);
    return out;
}

/* __c2dFontScan(css, base): @font-face rules a script made (a FontFace added to a set), known to text drawing at once */
static GCValue js_c2d_font_scan(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    size_t n = 0;
    const char *css = JS_ToCStringLen(ctx, &n, argv[0]), *base = JS_ToCString(ctx, argv[1]);
    if (css && base) font_registry_scan_css(css, n, base);
    return JS_UNDEFINED;
}

/* (utf8 in visual order: the bidi algorithm with paragraph level rtl, mirrored glyphs at odd levels; malloc'ed) */
static char *c2d_visual(const char *t, size_t n, int rtl)
{
    uint32_t *cp = (uint32_t *)malloc((n + 1) * sizeof(uint32_t));
    uint8_t *lv = (uint8_t *)malloc(n + 1);
    int *ord = (int *)malloc((n + 1) * sizeof(int));
    char *out = (char *)malloc(n * 4 + 1);
    if (!cp || !lv || !ord || !out) { free(cp); free(lv); free(ord); free(out); return NULL; }
    int k = 0;
    const unsigned char *p = (const unsigned char *)t, *e = p + n;
    while (p < e) {
        uint32_t c = *p++;
        if (c >= 0xF0 && p + 2 < e + 0) { c = (c & 7) << 18 | (uint32_t)(p[0] & 63) << 12 | (uint32_t)(p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if (c >= 0xF0 && p + 3 <= e) { c = (c & 7) << 18 | (uint32_t)(p[0] & 63) << 12 | (uint32_t)(p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if (c >= 0xE0 && p + 2 <= e) { c = (c & 15) << 12 | (uint32_t)(p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (c >= 0xC0 && p + 1 <= e) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
        cp[k++] = c;
    }
    int pl = bidi_resolve(cp, k, rtl ? 1 : 0, lv);
    if (pl < 0) pl = rtl ? 1 : 0;
    bidi_line_levels(cp, 0, k, pl, lv);
    bidi_reorder(lv, k, ord);
    size_t o = 0;
    for (int i = 0; i < k; i++) {
        uint32_t c = cp[ord[i]];
        if (lv[ord[i]] & 1) c = bidi_mirror(c);
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | ((c >> 6) & 63)); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xF0 | c >> 18); out[o++] = (char)(0x80 | ((c >> 12) & 63)); out[o++] = (char)(0x80 | ((c >> 6) & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
    free(cp); free(lv); free(ord);
    return out;
}

/* __c2dText(id, w, h, text, family, weight, italic, size, x, y, align, baseline, maxw, stroke, paint, state, src, letter, word)
 * align: 0 left, 1 right, 2 center; baseline: 0 alphabetic, 1 top, 2 hanging, 3 middle, 4 ideographic, 5 bottom */
/* (t_text_x/y: where the pen starts, baked into the outline: text drawn in pieces rounds as the whole does) */
static __thread double t_text_x, t_text_y;
extern _Thread_local bool text_shaper_outline_glyph_sep;
extern _Thread_local bool text_shaper_outline_no_kern;
/* __c2dNoKern(on): the text drawn and measured from now on without kerning (font-kerning: none) */
static GCValue js_c2d_nokern(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    text_shaper_outline_no_kern = argc > 0 && JS_ToBool(ctx, argv[0]) > 0;
    return JS_UNDEFINED;
}
static __thread char *t_text_raw;   /* (set: the outline's SVG data kept here, glyphs apart, as well) */
static __thread int t_text_slot = -1;   /* (>= 0: the face already resolved, c2d_text_path's to use) */
extern _Thread_local bool text_shaper_outline_skip;
static __thread bool t_text_want_raw;
static void c2d_sk_move(void *c, float x, float y) { plutovg_path_move_to((plutovg_path_t *)c, x, y); }
static void c2d_sk_line(void *c, float x, float y) { plutovg_path_line_to((plutovg_path_t *)c, x, y); }
static void c2d_sk_quad(void *c, float x1, float y1, float x2, float y2) { plutovg_path_quad_to((plutovg_path_t *)c, x1, y1, x2, y2); }
static void c2d_sk_cubic(void *c, float x1, float y1, float x2, float y2, float x3, float y3) { plutovg_path_cubic_to((plutovg_path_t *)c, x1, y1, x2, y2, x3, y3); }
static void c2d_sk_close(void *c) { plutovg_path_close((plutovg_path_t *)c); }
static bool c2d_text_path(JSContextHandle ctx, GCValue *argv, plutovg_path_t *p, double *adv_out, double *asc, double *desc, int rtl)
{
    const char *txt = JS_ToCString(ctx, argv[0]);
    int32_t weight = 400, italic = 0;
    double size = 10;
    JS_ToInt32(ctx, &weight, argv[2]);
    JS_ToInt32(ctx, &italic, argv[3]);
    JS_ToFloat64(ctx, &size, argv[4]);
    int slot = t_text_slot >= 0 ? t_text_slot : c2d_font(ctx, argv[1], weight, italic);
    TextShaper *sh = slot >= 0 ? font_registry_slot(slot) : NULL;
    if (!txt || !sh || !(size > 0)) return false;
    float a = 0.8f, d = 0.2f, g = 0;
    text_shaper_vmetrics(sh, &a, &d, &g);
    *asc = a * size; *desc = d * size;
    /* (white space other than a space: as spaces) */
    size_t n = strlen(txt);
    char *t = (char *)malloc(n + 1);
    if (!t) return false;
    for (size_t i = 0; i < n; i++) { char c = txt[i]; t[i] = (c == '\t' || c == '\n' || c == '\f' || c == '\r') ? ' ' : c; }
    t[n] = 0;
    char *vis = c2d_visual(t, n, rtl);
    if (vis) { free(t); t = vis; n = strlen(t); }
    char *out = NULL;
    size_t len = 0, cap = 0;
    text_shaper_outline_glyph_sep = t_text_want_raw;
    /* (the outline put in p as it is made: it was printed as SVG path text and parsed back, ~half of Docs canvas
     * text cost.  CYBER_C2D_TEXT_SINK=0: as before) */
    static int sink_on = -1;
    if (sink_on < 0) { const char *e_ = getenv("CYBER_C2D_TEXT_SINK"); sink_on = !(e_ && e_[0] == 0x30); }
    TsPathSink sk = { p, c2d_sk_move, c2d_sk_line, c2d_sk_quad, c2d_sk_cubic, c2d_sk_close };
    if (sink_on && !t_text_want_raw) text_shaper_outline_sink = &sk;
    double adv = text_shaper_outline_path(sh, t, n, size, t_text_x, t_text_y, &out, &len, &cap) - t_text_x;
    text_shaper_outline_sink = NULL;
    /* (CYBER_C2D_SINK_CHECK=1: the old way too, into another path, and the two compared point by point) */
    static int chk_ = -1;
    if (chk_ < 0) chk_ = getenv("CYBER_C2D_SINK_CHECK") != NULL;
    if (chk_ && sink_on && !t_text_want_raw) {
        char *o2 = NULL; size_t l2 = 0, c2 = 0;
        text_shaper_outline_path(sh, t, n, size, t_text_x, t_text_y, &o2, &l2, &c2);
        plutovg_path_t *q = plutovg_path_create();
        if (o2 && l2) plutovg_path_parse(q, o2, (int)l2);
        const plutovg_path_element_t *e1, *e2;
        int n1 = plutovg_path_get_elements(p, &e1), n2 = plutovg_path_get_elements(q, &e2);
        static long chk_n, chk_bad;
        chk_n++;
        if (n1 != n2 || memcmp(e1, e2, (size_t)n1 * sizeof(*e1))) { if (++chk_bad < 10) fprintf(stderr, "[c2d-sink] MISMATCH %d vs %d elements: %s\n", n1, n2, t); }
        if ((chk_n & 1023) == 0) fprintf(stderr, "[c2d-sink] %ld checked, %ld differ\n", chk_n, chk_bad);
        plutovg_path_destroy(q); free(o2);
    }
    text_shaper_outline_glyph_sep = false;
    free(t);
    *adv_out = adv;
    if (t_text_want_raw) {
        /* (the path without the separators; the data with them kept) */
        if (out && len) {
            char *clean = (char *)malloc(len + 1);
            size_t cl = 0;
            if (clean) { for (size_t i = 0; i < len; i++) if (out[i] != '|') clean[cl++] = out[i]; clean[cl] = 0; plutovg_path_parse(p, clean, (int)cl); free(clean); }
        }
        free(t_text_raw);
        t_text_raw = out;
        return true;
    }
    if (out && len) plutovg_path_parse(p, out, (int)len);
    free(out);
    return true;
}

/* __c2dMeasure(text, family, weight, italic, size): [width, ascent, descent] */
static GCValue js_c2d_measure(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 5) return JS_NULL;
    int32_t rtl = 0;
    if (argc > 5) JS_ToInt32(ctx, &rtl, argv[5]);
    /* (the answers kept by text and resolved face: Google Docs measures the same words over and over, each a walk of
     * every glyph's outline for its ink bounds.  CYBER_C2D_MEASURE_MEMO=0: each measured anew) */
    static int memo_on = -1;
    if (memo_on < 0) { const char *e_ = getenv("CYBER_C2D_MEASURE_MEMO"); memo_on = !(e_ && e_[0] == '0'); }
    enum { MM_N = 4096 };
    typedef struct { uint64_t h; char *txt; size_t n; double v[7]; } C2dMemo;
    static __thread C2dMemo *t_mm;
    size_t tn_ = 0;
    const char *tx_ = memo_on ? JS_ToCStringLen(ctx, &tn_, argv[0]) : NULL;
    uint64_t mh = 0;
    C2dMemo *me = NULL;
    if (tx_ && (t_mm || (t_mm = (C2dMemo *)calloc(MM_N, sizeof(C2dMemo))))) {
        int32_t w_ = 400, it_ = 0;
        double sz_ = 10;
        JS_ToInt32(ctx, &w_, argv[2]); JS_ToInt32(ctx, &it_, argv[3]); JS_ToFloat64(ctx, &sz_, argv[4]);
        int slot_ = c2d_font(ctx, argv[1], w_, it_);
        uint64_t sb_;
        memcpy(&sb_, &sz_, 8);
        mh = 1469598103934665603ull;
        for (size_t i = 0; i < tn_; i++) mh = (mh ^ (unsigned char)tx_[i]) * 1099511628211ull;
        uint64_t parts[6] = { (uint64_t)(uint32_t)slot_, sb_, (uint64_t)(uint32_t)w_ << 8 | (uint32_t)(it_ & 255),
                              (uint64_t)rtl << 1 | (text_shaper_outline_no_kern ? 1 : 0), font_registry_face_generation(), tn_ };
        for (int i = 0; i < 6; i++) { mh ^= parts[i] + 0x9e3779b97f4a7c15ull + (mh << 6) + (mh >> 2); mh *= 0xff51afd7ed558ccdull; }
        mh |= 1;
        me = &t_mm[(mh >> 17) & (MM_N - 1)];
        if (me->h == mh && me->n == tn_ && me->txt && !memcmp(me->txt, tx_, tn_)) {
            GCValue r = JS_NewArray(ctx);
            for (int i = 0; i < 7; i++) JS_SetPropertyUint32(ctx, r, (uint32_t)i, JS_NewFloat64(ctx, me->v[i]));
            return r;
        }
        t_text_slot = slot_;
    }
    plutovg_path_t *p = plutovg_path_create();
    double adv = 0, asc = 0, desc = 0;
    /* (the ink's bounds grown as the outline is walked: no path text printed and parsed back) */
    extern _Thread_local double *text_shaper_outline_bbox;
    double bb[4] = { 1e300, 1e300, -1e300, -1e300 };
    bool raw_ = t_text_want_raw;
    t_text_want_raw = false;
    text_shaper_outline_bbox = bb;
    bool ok = c2d_text_path(ctx, argv, p, &adv, &asc, &desc, rtl);
    text_shaper_outline_bbox = NULL;
    t_text_want_raw = raw_;
    t_text_slot = -1;
    plutovg_rect_t ext = { 0, 0, 0, 0 };
    if (ok && bb[0] <= bb[2]) { ext.x = (float)bb[0]; ext.y = (float)bb[1]; ext.w = (float)(bb[2] - bb[0]); ext.h = (float)(bb[3] - bb[1]); }
    plutovg_path_destroy(p);
    if (!ok) return JS_NULL;
    GCValue r = JS_NewArray(ctx);
    double v[7] = { adv, asc, desc, ext.x, ext.y, ext.x + ext.w, ext.y + ext.h };
    for (int i = 0; i < 7; i++) JS_SetPropertyUint32(ctx, r, (uint32_t)i, JS_NewFloat64(ctx, v[i]));
    if (me && tn_ < 4096) {
        char *c_ = (char *)malloc(tn_ + 1);
        if (c_) {
            memcpy(c_, tx_, tn_); c_[tn_] = 0;
            free(me->txt);
            me->txt = c_; me->n = tn_; me->h = mh;
            memcpy(me->v, v, sizeof v);
        }
    }
    return r;
}

/* (glyphs filled apart, each covered over the others, as glyph masks are drawn: their segments and groups) */
static float *g_gseg;
static size_t g_ngseg, g_capgseg;
static float *g_grp;
static size_t g_ngrp, g_capgrp;
static bool c2d_push(float **v, size_t *n, size_t *cap, const float *a, size_t k)
{
    if (*n + k > *cap) {
        size_t nc = *cap ? *cap : 4096;
        while (nc < *n + k) nc *= 2;
        float *nv = (float *)realloc(*v, nc * sizeof(float));
        if (!nv) return false;
        *v = nv; *cap = nc;
    }
    memcpy(*v + *n, a, k * sizeof(float));
    *n += k;
    return true;
}

static GCValue js_c2d_text0(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 17) return JS_UNDEFINED;
    C2dSurf *s = c2d_get(ctx, argv[0], argv[1], argv[2]);
    if (!s) return JS_UNDEFINED;
    plutovg_path_t *p = plutovg_path_create();
    double adv = 0, asc = 0, desc = 0;
    int32_t rtl = 0;
    if (argc > 17) JS_ToInt32(ctx, &rtl, argv[17]);
    /* (the advance alone first: the outline is made once, at its place, unless the text is squeezed.  Both were
     * made at each fillText, Google Docs' canvas text.  CYBER_C2D_ONE_OUTLINE=0: made twice) */
    static int one_on = -1;
    if (one_on < 0) { const char *e_ = getenv("CYBER_C2D_ONE_OUTLINE"); one_on = !(e_ && e_[0] == '0'); }
    text_shaper_outline_skip = one_on != 0;
    bool ok0 = c2d_text_path(ctx, argv + 3, p, &adv, &asc, &desc, rtl);
    text_shaper_outline_skip = false;
    if (!ok0) { plutovg_path_destroy(p); return JS_UNDEFINED; }
    bool p_empty = one_on != 0;   /* (p has no outline yet) */
    double x = 0, y = 0, maxw = -1;
    int32_t align = 0, base = 0, stroke = 0;
    JS_ToFloat64(ctx, &x, argv[8]); JS_ToFloat64(ctx, &y, argv[9]);
    JS_ToInt32(ctx, &align, argv[10]); JS_ToInt32(ctx, &base, argv[11]);
    JS_ToFloat64(ctx, &maxw, argv[12]);
    JS_ToInt32(ctx, &stroke, argv[13]);
    int qn = 0, sn = 0;
    double *qa = c2d_f64(ctx, argv[14], &qn), *sa = c2d_f64(ctx, argv[15], &sn);
    C2dState st;
    if (!c2d_state(sa, sn, &st)) { plutovg_path_destroy(p); return JS_UNDEFINED; }
    double kx = 1;
    if (maxw >= 0 && adv > maxw) kx = adv > 0 ? maxw / adv : 0;
    if (maxw == 0) { plutovg_path_destroy(p); return JS_UNDEFINED; }
    double w = adv * kx;
    double ox = align == 1 ? -w : align == 2 ? -w / 2 : 0;
    double tot = asc + desc, na = tot > 0 ? asc / tot * (asc + desc) : asc;
    double em = 0;
    JS_ToFloat64(ctx, &em, argv[7]);
    if (tot > 0) na = asc / tot * em;
    double nd = tot > 0 ? desc / tot * em : desc;
    double oy = base == 1 ? na : base == 2 ? asc * 0.8 : base == 3 ? (na - nd) / 2 : base == 4 ? -desc : base == 5 ? -nd : 0;
    /* (user space: text at (x + ox, y + oy), squeezed along x) */
    double t[6] = { kx, 0, 0, 1, x + ox, y + oy };
    char *fraw = NULL;   /* (filled: the glyphs apart, each covered over the others, as glyph masks are drawn) */
    char *sraw = NULL;   /* (stroked: each glyph's outline stroked and painted on its own) */
    if (kx == 1) {
        /* (not squeezed: the outline made again with its pen at the place) */
        plutovg_path_t *p2 = plutovg_path_create();
        double a2 = 0, s2 = 0, d2 = 0;
        t_text_x = x + ox; t_text_y = y + oy;
        t_text_want_raw = true;
        bool ok2 = p2 && c2d_text_path(ctx, argv + 3, p2, &a2, &s2, &d2, rtl);
        t_text_want_raw = false;
        t_text_x = t_text_y = 0;
        if (ok2) { plutovg_path_destroy(p); p = p2; t[4] = 0; t[5] = 0; p_empty = false; }
        else if (p2) plutovg_path_destroy(p2);
        char *raw = t_text_raw;
        t_text_raw = NULL;
        if (ok2 && raw && strchr(raw, '|')) { if (stroke) sraw = raw; else fraw = raw; }
        else free(raw);
    }
    if (p_empty) {   /* (squeezed, or the placed outline failed: the outline at the origin, as before) */
        double a3 = 0, s3 = 0, d3 = 0;
        c2d_text_path(ctx, argv + 3, p, &a3, &s3, &d3, rtl);
    }
    /* (the paint: fetching an image can run script, so before the surface is used) */
    TgCanOp pt;
    memset(&pt, 0, sizeof pt);
    bool pt_ok = c2d_paint(ctx, qa, qn, argv[16], st.smooth, &pt);
    s = c2d_get(ctx, argv[0], argv[1], argv[2]);
    if (!s || !pt_ok) { plutovg_path_destroy(p); free(fraw); free(sraw); return JS_UNDEFINED; }
    st.m[4] += s->ox; st.m[5] += s->oy;
    if (sraw) {
        plutovg_matrix_t gm;
        plutovg_matrix_init(&gm, (float)st.m[0], (float)st.m[1], (float)st.m[2], (float)st.m[3], (float)st.m[4], (float)st.m[5]);
        for (char *seg = sraw; seg && *seg; ) {
            char *bar = strchr(seg, '|');
            if (bar) *bar = 0;
            if (*seg) {
                plutovg_path_t *gp = plutovg_path_create();
                if (gp) {
                    plutovg_path_parse(gp, seg, (int)strlen(seg));
                    C2dBox gb;
                    int gn = c2d_outline(gp, &gm, true, &st, s->w, s->h, &gb);
                    if (gn > 0) c2d_fill(s, gn, &gb, &pt, &st, 0, s->ox, s->oy);
                    plutovg_path_destroy(gp);
                }
            }
            seg = bar ? bar + 1 : NULL;
        }
        free(sraw);
        plutovg_path_destroy(p);
        c2d_changed(s);
        return JS_UNDEFINED;
    }
    double *M = st.m;
    double mm[6] = { M[0] * t[0] + M[2] * t[1], M[1] * t[0] + M[3] * t[1], M[0] * t[2] + M[2] * t[3], M[1] * t[2] + M[3] * t[3],
                     M[0] * t[4] + M[2] * t[5] + M[4], M[1] * t[4] + M[3] * t[5] + M[5] };
    plutovg_matrix_t m;
    C2dBox b = { 0, 0, 0, 0 };
    int n = 0;
    if (stroke) {
        /* (the outline in user space, stroked with the user space's line width) */
        plutovg_matrix_t tm;
        plutovg_matrix_init(&tm, (float)t[0], (float)t[1], (float)t[2], (float)t[3], (float)t[4], (float)t[5]);
        plutovg_path_transform(p, &tm);
        plutovg_matrix_init(&m, (float)M[0], (float)M[1], (float)M[2], (float)M[3], (float)M[4], (float)M[5]);
        n = c2d_outline(p, &m, true, &st, s->w, s->h, &b);
        plutovg_path_destroy(p);
        if (n > 0) c2d_fill(s, n, &b, &pt, &st, 0, s->ox, s->oy);
        c2d_changed(s);
        return JS_UNDEFINED;
    }
    plutovg_matrix_init(&m, (float)mm[0], (float)mm[1], (float)mm[2], (float)mm[3], (float)mm[4], (float)mm[5]);
    st.rule = 0;
    /* (solid text, source-over, no shadow or filter, on a bitmap with a copy: drawn on the copy too) */
    plutovg_canvas_t *ccv = NULL;
    if (s->cpu_ok && c2d_cpu_plain(s) && pt.paint == 0 && st.op == 0 && !(st.sh[3] > 0) && st.nfilter == 0) {
        ccv = c2d_cpu_canvas(s);
        if (ccv) {
            double ca = pt.col[3];
            plutovg_canvas_set_matrix(ccv, &m);
            plutovg_canvas_set_fill_rule(ccv, PLUTOVG_FILL_RULE_NON_ZERO);
            plutovg_canvas_set_operator(ccv, PLUTOVG_OPERATOR_SRC_OVER);
            plutovg_canvas_set_opacity(ccv, (float)(st.alpha < 0 ? 0 : st.alpha > 1 ? 1 : st.alpha));
            plutovg_canvas_set_rgba(ccv, ca > 0 ? (float)(pt.col[0] / ca) : 0, ca > 0 ? (float)(pt.col[1] / ca) : 0,
                                    ca > 0 ? (float)(pt.col[2] / ca) : 0, (float)ca);
        }
    }
    if (fraw) {
        bool have = false;
        g_ngseg = g_ngrp = 0;
        for (char *seg = fraw; seg && *seg; ) {
            char *bar = strchr(seg, '|');
            if (bar) *bar = 0;
            if (*seg) {
                plutovg_path_t *gp = plutovg_path_create();
                C2dBox gb;
                if (gp) {
                    plutovg_path_parse(gp, seg, (int)strlen(seg));
                    if (ccv) plutovg_canvas_fill_path(ccv, gp);
                    int gn = c2d_outline(gp, &m, false, &st, s->w, s->h, &gb);
                    if (gn > 0) {
                        /* (its first segment, by its place among the floats, its count, and its box in the target:
                         * outside it the glyph covers nothing, so the GPU skips it there -- a line of Docs' text
                         * had each pixel go through every glyph's outline) */
                        float g2[6] = { (float)g_ngseg, (float)gn, (float)gb.x0, (float)gb.y0, (float)gb.x1, (float)gb.y1 };
                        if (c2d_push(&g_gseg, &g_ngseg, &g_capgseg, g_seg, (size_t)gn * 4) && c2d_push(&g_grp, &g_ngrp, &g_capgrp, g2, 6)) {
                            if (!have) b = gb;
                            else { if (gb.x0 < b.x0) b.x0 = gb.x0; if (gb.y0 < b.y0) b.y0 = gb.y0; if (gb.x1 > b.x1) b.x1 = gb.x1; if (gb.y1 > b.y1) b.y1 = gb.y1; }
                            have = true;
                        }
                    }
                    plutovg_path_destroy(gp);
                }
            }
            seg = bar ? bar + 1 : NULL;
        }
        free(fraw);
        plutovg_path_destroy(p);
        if (have) {
            /* (one fill: its segments, then the groups naming them by their place in the table) */
            c2d_fill(s, 0, &b, &pt, &st, 0, s->ox, s->oy);
            TgCanOp *o = g_nq ? &g_q[g_nq - 1] : NULL;
            if (o && o->op == TG_CAN_FILL) {
                uint32_t so = c2d_tab(g_gseg, g_ngseg);
                for (size_t i = 0; i < g_ngrp; i += 6) g_grp[i] += (float)so;
                o = &g_q[g_nq - 1];
                o->seg_off = so; o->seg_n = (uint32_t)(g_ngseg / 4);
                o->grp_off = c2d_tab(g_grp, g_ngrp); o->grp_n = (uint32_t)(g_ngrp / 6);
            }
        }
        g_cpu_keep = ccv != NULL;
        c2d_changed(s);
        g_cpu_keep = false;
        return JS_UNDEFINED;
    }
    if (ccv) plutovg_canvas_fill_path(ccv, p);
    n = c2d_outline(p, &m, false, &st, s->w, s->h, &b);
    plutovg_path_destroy(p);
    if (n > 0) c2d_fill(s, n, &b, &pt, &st, 0, s->ox, s->oy);
    g_cpu_keep = ccv != NULL;
    c2d_changed(s);
    g_cpu_keep = false;
    return JS_UNDEFINED;
}
static GCValue js_c2d_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    return c2d_with_twin(js_c2d_text0, ctx, this_val, argc, argv);
}

/* __c2dHit(w, h, path, rule, x, y, stroke, state): whether device point (x, y) is in the path's fill (or stroke) */
static GCValue js_c2d_hit(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 8) return JS_FALSE;
    int pn = 0, sn = 0;
    double *pa = c2d_f64(ctx, argv[2], &pn), *sa = c2d_f64(ctx, argv[7], &sn);
    int32_t rule = 0, stroke = 0;
    double x = 0, y = 0;
    JS_ToInt32(ctx, &rule, argv[3]);
    JS_ToFloat64(ctx, &x, argv[4]); JS_ToFloat64(ctx, &y, argv[5]);
    JS_ToInt32(ctx, &stroke, argv[6]);
    if (!pa || !isfinite(x) || !isfinite(y)) return JS_FALSE;
    plutovg_path_t *p = plutovg_path_create();
    c2d_path_build(p, pa, pn);
    C2dState st;
    if (!c2d_state(sa, sn, &st)) memset(&st, 0, sizeof st);
    st.rule = rule;
    /* (a small canvas round the point: the path moved so the point is at its centre) */
    plutovg_matrix_t m;
    plutovg_matrix_init_identity(&m);
    if (stroke) {
        double inv[6];
        if (!c2d_invert(st.m, inv)) { plutovg_path_destroy(p); return JS_FALSE; }
        plutovg_matrix_t im;
        plutovg_matrix_init(&im, (float)inv[0], (float)inv[1], (float)inv[2], (float)inv[3], (float)inv[4], (float)inv[5]);
        plutovg_path_transform(p, &im);
        plutovg_matrix_init(&m, (float)st.m[0], (float)st.m[1], (float)st.m[2], (float)st.m[3], (float)(st.m[4] - floor(x) + 8), (float)(st.m[5] - floor(y) + 8));
    } else plutovg_matrix_init_translate(&m, (float)(-floor(x) + 8), (float)(-floor(y) + 8));
    C2dBox b;
    int n = c2d_outline(p, &m, stroke != 0, &st, 17, 17, &b);
    plutovg_path_destroy(p);
    if (n <= 0) return JS_FALSE;
    return c2d_cov_px(n, 8, 8, !stroke && st.rule) >= 128 ? JS_TRUE : JS_FALSE;
}

/* __c2dElem(id, w, h, el, x, y, dw, dh): a child element drawn at (x, y) (dw, dh <= 0: its own size) */
static GCValue js_c2d_elem0(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 8) return JS_UNDEFINED;
    C2dSurf *s = c2d_get(ctx, argv[0], argv[1], argv[2]);
    NodeId el = 0;
    if (JS_IsNumber(argv[3])) { double nd_ = 0; JS_ToFloat64(ctx, &nd_, argv[3]); el = (NodeId)nd_; }   /* (a worker's: by node id) */
    else el = dom_node_of(argv[3]);
    if (!s || !el) return JS_UNDEFINED;
    double v[4];
    for (int i = 0; i < 4; i++) if (JS_ToFloat64(ctx, &v[i], argv[4 + i])) return JS_UNDEFINED;
    int k = 0;
    while (k < s->ned && s->ed[k].el != (uint32_t)el) k++;
    if (k == s->ned) {
        if (s->ned == s->caped) {
            int nc = s->caped ? s->caped * 2 : 4;
            void *nv = realloc(s->ed, (size_t)nc * sizeof *s->ed);
            if (!nv) return JS_UNDEFINED;
            s->ed = nv; s->caped = nc;
        }
        s->ned++;
    }
    s->ed[k].el = (uint32_t)el; s->ed[k].x = (float)v[0]; s->ed[k].y = (float)v[1]; s->ed[k].w = (float)v[2]; s->ed[k].h = (float)v[3];
    { double ga = 1.0; if (argc > 8) JS_ToFloat64(ctx, &ga, argv[8]); s->ed[k].a = (float)(ga < 0 ? 0 : ga > 1 ? 1 : ga); }   /* (its global alpha then) */
    { int32_t op_ = 0; if (argc > 14) JS_ToInt32(ctx, &op_, argv[14]); s->ed[k].op = (unsigned char)(op_ < 0 ? 0 : op_); }   /* (its composite operation then) */
    {
        double sr[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < 4 && argc > 9 + i; i++) if (JS_ToFloat64(ctx, &sr[i], argv[9 + i])) sr[i] = 0;
        s->ed[k].sx = (float)sr[0]; s->ed[k].sy = (float)sr[1]; s->ed[k].sw = (float)sr[2]; s->ed[k].sh = (float)sr[3];
    }
    /* (the context's filter and shadow then: "t:v,t:v|dx,dy,blur,r,g,b,a" in CSS filter's kinds) */
    s->ed[k].fn = 0;
    memset(s->ed[k].ds, 0, sizeof s->ed[k].ds);
    if (argc > 13 && JS_IsString(argv[13])) {
        const char *fx = JS_ToCString(ctx, argv[13]);
        if (fx) {
            const char *p = fx;
            while (*p && *p != '|' && s->ed[k].fn < 8) {
                int t = 0; double v = 0; int used = 0;
                if (sscanf(p, "%d:%lf%n", &t, &v, &used) < 2 || used <= 0) break;
                s->ed[k].ft[s->ed[k].fn] = (unsigned char)t; s->ed[k].fv[s->ed[k].fn] = (float)v; s->ed[k].fn++;
                p += used;
                if (*p == ',') p++;
            }
            const char *bar = strchr(p, '|');
            if (bar) {
                double d[7];
                if (sscanf(bar + 1, "%lf,%lf,%lf,%lf,%lf,%lf,%lf", &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6]) == 7)
                    for (int i = 0; i < 7; i++) s->ed[k].ds[i] = (float)d[i];
            }
        }
    }
    c2d_changed(s);
    return JS_UNDEFINED;
}
static GCValue js_c2d_elem(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    return c2d_with_twin(js_c2d_elem0, ctx, this_val, argc, argv);
}

/* (the composite operation a child element was drawn with, as globalCompositeOperation's index; 0 when not drawn) */
int canvas2d_elem_op(uint32_t canvas, uint32_t el)
{
    C2dSurf *s = c2d_find(canvas);
    for (int k = 0; s && k < s->ned; k++) if (s->ed[k].el == el) return s->ed[k].op;
    return 0;
}

/* (the global alpha a child element was drawn with; 1 when not drawn) */
float canvas2d_elem_alpha(uint32_t canvas, uint32_t el)
{
    C2dSurf *s = c2d_find(canvas);
    for (int k = 0; s && k < s->ned; k++) if (s->ed[k].el == el) return s->ed[k].a;
    return 1.0f;
}

/* (the part of a child drawn: CSS px from its border box's corner; false the whole border box) */
bool canvas2d_elem_src(uint32_t canvas, uint32_t el, float out[4])
{
    C2dSurf *s = c2d_find(canvas);
    for (int k = 0; s && k < s->ned; k++)
        if (s->ed[k].el == el) {
            if (!(s->ed[k].sw > 0) || !(s->ed[k].sh > 0)) return false;
            out[0] = s->ed[k].sx; out[1] = s->ed[k].sy; out[2] = s->ed[k].sw; out[3] = s->ed[k].sh;
            return true;
        }
    return false;
}

/* (the filter a child was drawn through, as CSS filter's (t, v, n) with its drop shadow in ds; false none) */
bool canvas2d_elem_fx(uint32_t canvas, uint32_t el, unsigned char *n, unsigned char t[8], float v[8], float ds[7])
{
    C2dSurf *s = c2d_find(canvas);
    for (int k = 0; s && k < s->ned; k++)
        if (s->ed[k].el == el) {
            if (!s->ed[k].fn) return false;
            *n = s->ed[k].fn;
            memcpy(t, s->ed[k].ft, 8); memcpy(v, s->ed[k].fv, 8 * sizeof(float)); memcpy(ds, s->ed[k].ds, 7 * sizeof(float));
            return true;
        }
    return false;
}

bool canvas2d_elem_draw(uint32_t canvas, uint32_t el, float out[4], int *bw, int *bh)
{
    C2dSurf *s = c2d_find(canvas);
    if (!s) return false;
    for (int k = 0; k < s->ned; k++)
        if (s->ed[k].el == el) {
            out[0] = s->ed[k].x; out[1] = s->ed[k].y; out[2] = s->ed[k].w; out[3] = s->ed[k].h;
            *bw = s->nlayers ? s->layers[0].w : s->w; *bh = s->nlayers ? s->layers[0].h : s->h;
            return true;
        }
    return false;
}

/* __c2dGrad(css, w, h): a CSS gradient as an image of that size, its key (null: none) */
static GCValue js_c2d_grad(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 3) return JS_NULL;
    const char *css = JS_ToCString(ctx, argv[0]);
    int32_t w = 0, h = 0;
    JS_ToInt32(ctx, &w, argv[1]); JS_ToInt32(ctx, &h, argv[2]);
    char key[256];
    if (!css || !display_list_gradient_image(css, w, h, key, sizeof key)) return JS_NULL;
    return JS_NewString(ctx, key);
}

/* __c2dKey(id): the bitmap as an image (a paint worklet's, drawn as an image); its key, or null */
static GCValue js_c2d_key(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    C2dSurf *s = c2d_find(c2d_id(ctx, argv[0]));
    if (!s || !s->live) return JS_NULL;
    canvas2d_flush();
    char key[64];
    snprintf(key, sizeof key, "cyber-c2d:%llu", (unsigned long long)s->epoch);
    return JS_NewString(ctx, key);
}

void canvas2d_api_install(JSContextHandle ctx)
{
    GCValue g = JS_GetGlobalObject(ctx);
    struct { const char *n; JSCFunction *f; int a; } fns[] = {
        { "__c2dReset", js_c2d_reset, 4 }, { "__c2dNew", js_c2d_new, 0 }, { "__c2dNodeId", js_c2d_node_id, 1 }, { "__c2dFree", js_c2d_free, 1 },
        { "__c2dDraw", js_c2d_draw, 8 }, { "__c2dSave", js_c2d_save, 1 }, { "__c2dRestore", js_c2d_restore, 1 },
        { "__c2dBeginLayer", js_c2d_begin_layer, 8 }, { "__c2dEndLayer", js_c2d_end_layer, 1 },
        { "__c2dGet", js_c2d_get, 5 }, { "__c2dPut", js_c2d_put, 12 }, { "__c2dCopy", js_c2d_copy, 6 },
        { "__c2dSize", js_c2d_size, 1 }, { "__c2dPng", js_c2d_png, 2 }, { "__c2dMeasure", js_c2d_measure, 6 },
        { "__c2dText", js_c2d_text, 18 }, { "__c2dHit", js_c2d_hit, 8 }, { "__c2dKey", js_c2d_key, 1 }, { "__c2dElem", js_c2d_elem, 14 }, { "__c2dNoKern", js_c2d_nokern, 1 }, { "__c2dGrad", js_c2d_grad, 3 },
        { "__c2dFontScan", js_c2d_font_scan, 2 }, { "__c2dBidi", js_c2d_bidi, 2 }, { "__c2dSpanW", js_c2d_span_w, 6 },
    };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++)
        JS_DefinePropertyValueStr(ctx, g, fns[i].n, JS_NewCFunction(ctx, fns[i].f, fns[i].n, fns[i].a), JS_PROP_CONFIGURABLE);
}
