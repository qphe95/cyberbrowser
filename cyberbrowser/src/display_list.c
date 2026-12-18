/*
 * Display List - Implementation
 */

#include "http_download.h"
#include "tls_lazy.h"
#include "display_list.h"
#include "css_anim.h"
#include "platform.h"
#include "url_utils.h"
#include "text_shaper.h"
#include "glyph_atlas.h"
#include "font_registry.h"
#include "url_whatwg.h"
#include "image_cache.h"
#include "svg_filter.h"
#include "third_party/plutosvg/plutosvg.h"
#include "svg_render.h"
#include "browser_api_impl_types.h"
#include "dom_store.h"
#include "css_parser.h"
#include "dom_query.h"
#include "browser/webgpu_bridge.h"
#include "browser/canvas2d.h"

/* The frame a <video> shows now (browser/media_source_api.c). */
bool media_poster_shown(uint32_t node);
bool media_video_frame_for_node(uint32_t node, const uint8_t **rgba, int *w, int *h,
                                uint64_t *frame_id);
bool media_video_thread_has(uint32_t node);   /* (its frames the video thread's: in the cache already) */
bool media_video_frame_ready_for_node(uint32_t node, const uint8_t **rgba, int *w, int *h, uint64_t *frame_id);   /* (decoded already, no wait) */
bool media_video_last_frame_current(uint32_t node);   /* (the frame put last: of the media playing now) */

#include <stdlib.h>
#define CB_STRTOD_MACRO
#include "cb_strtod.h"
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include "css_props.h"
#include "bidi.h"
static unsigned g_hl_gen;   /* (highlights set: display_list_patch) */
static void dlp_dyn(const char *why);

#define LOG_TAG "display_list"
#define LOG_ERROR(...) platform_log(LOG_LEVEL_ERROR, LOG_TAG, __VA_ARGS__)

void display_list_init(DisplayList *dl)
{
    if (!dl) return;
    dl->cmds = NULL;
    dl->count = 0;
    dl->capacity = 0;
    dl->masks = NULL;
    dl->mask_count = dl->mask_capacity = 0;
    dl->stk_n = dl->stk_k0 = 0;
    dl->stk_s0 = 0.0f;
}

static bool g_dl_stk_on;
void display_list_set_sticky_layers(bool on) { g_dl_stk_on = on; }

float display_list_sticky_at(const DisplayListSticky *g, float y)
{
    if (!g || g->n < 1) return 0.0f;
    if (y <= g->s[0]) return g->d[0];
    for (int k = 1; k < g->n; k++)
        if (y <= g->s[k]) {
            float w = g->s[k] - g->s[k - 1];
            return w > 0.0f ? g->d[k - 1] + (g->d[k] - g->d[k - 1]) * (y - g->s[k - 1]) / w : g->d[k];
        }
    return g->d[g->n - 1];
}

void display_list_free(DisplayList *dl)
{
    if (!dl) return;
    free(dl->cmds);
    dl->cmds = NULL;
    dl->count = 0;
    dl->capacity = 0;
    free(dl->masks);
    dl->masks = NULL;
    dl->mask_count = dl->mask_capacity = 0;
}

static void dl_fix_clear(DisplayList *dl, int extra);
bool display_list_reserve(DisplayList *dl, int extra)
{
    if (!dl) return false;
    int needed = dl->count + extra;
    if (needed <= dl->capacity) { dl_fix_clear(dl, extra); return true; }

    int new_capacity = dl->capacity ? dl->capacity * 2 : 64;
    while (new_capacity < needed) new_capacity *= 2;

    DisplayListCmd *new_cmds = (DisplayListCmd*)realloc(dl->cmds, new_capacity * sizeof(DisplayListCmd));
    if (!new_cmds) {
        LOG_ERROR("Out of memory growing display list");
        return false;
    }
    dl->cmds = new_cmds;
    dl->capacity = new_capacity;
    dl_fix_clear(dl, extra);
    return true;
}
/* (what a new command doesn't set itself: not one that stays put; every list
 * grows through display_list_reserve, which clears that for what it hands out) */
static void dl_fix_clear(DisplayList *dl, int extra)
{
    for (int k = dl->count; k < dl->count + extra && k < dl->capacity; k++) dl->cmds[k].fix = dl->cmds[k].comp = dl->cmds[k].slot = 0;
}

/* (the last rectangle snapped to whole pixels: where it was put, and how far each edge moved to get there) */
#define DL_SNAP_MARK 7777.0f
/* (a subtree in tree order by its links, not by index: the box after k in root's subtree, or -1;
 *  dl_skip_in: the one after k's own subtree) */
static inline int dl_skip_in(const LayoutContext *ctx, int k, int root)
{
    const LayoutNodeRef *nd = ctx->tree.nodes;
    while (k >= 0 && k != root) {
        if (nd[k].next_sibling_idx >= 0) return nd[k].next_sibling_idx;
        k = nd[k].parent_idx;
    }
    return -1;
}
static inline int dl_next_in(const LayoutContext *ctx, int k, int root)
{
    int c = ctx->tree.nodes[k].first_child_idx;
    return c >= 0 ? c : dl_skip_in(ctx, k, root);
}
static __thread float t_snap_at[4], t_snap_by[4];
static __thread bool t_snap_on;
bool display_list_add_rect(DisplayList *dl, float x, float y, float w, float h,
                           float r, float g, float b, float a)
{
    if (!display_list_reserve(dl, 1)) return false;
    DisplayListCmd *cmd = &dl->cmds[dl->count++];
    memset(cmd, 0, sizeof(*cmd));
    cmd->type = DL_RECT;
    cmd->x = x; cmd->y = y; cmd->w = w; cmd->h = h;
    cmd->r = r; cmd->g = g; cmd->b = b; cmd->a = a;
    /* (a snapped fill: its true edges with it, for what moves it by a fraction of a pixel) */
    if (t_snap_on && x == t_snap_at[0] && y == t_snap_at[1] && w == t_snap_at[2] && h == t_snap_at[3]) {
        memcpy(cmd->u.xf, t_snap_by, sizeof t_snap_by);
        cmd->u.xf[5] = DL_SNAP_MARK;
    }
    return true;
}

bool display_list_add_border(DisplayList *dl, float x, float y, float w, float h,
                             float thickness, float r, float g, float b, float a)
{
    if (!display_list_reserve(dl, 1)) return false;
    DisplayListCmd *cmd = &dl->cmds[dl->count++];
    memset(cmd, 0, sizeof(*cmd));
    cmd->type = DL_BORDER;
    cmd->x = x; cmd->y = y; cmd->w = w; cmd->h = h;
    cmd->r = r; cmd->g = g; cmd->b = b; cmd->a = a;
    cmd->u.border.thickness = thickness;
    return true;
}

/* (font-palette: the palette and override colors this box's color glyphs use) */
static void dl_apply_font_palette(const LayoutStyle *st)
{
    const char *v = st->font_palette;
    if (!v) { text_shaper_set_palette(0, 0, NULL, NULL, 0); return; }
    if (!strcasecmp(v, "light")) { text_shaper_set_palette(1, 0, NULL, NULL, 0); return; }
    if (!strcasecmp(v, "dark")) { text_shaper_set_palette(2, 0, NULL, NULL, 0); return; }
    int kind = 0, index = 0, n = 0, oi[16];
    float oc[16][4];
    char over[512];
    over[0] = 0;
    if (strncmp(v, "--", 2) || !font_palette_values_get(st->font_family, v, &kind, &index, over, sizeof over)) {
        text_shaper_set_palette(0, 0, NULL, NULL, 0);
        return;
    }
    /* (index color, index color, ...) */
    for (const char *p = over; *p && n < 16;) {
        while (isspace((unsigned char)*p) || *p == ',') p++;
        long ix;
        if (isalpha((unsigned char)*p)) {
            /* (a math function: to its closing parenthesis) */
            const char *e = p;
            int dp = 0;
            while (*e && !(dp == 0 && e > p && e[-1] == ')' && (isspace((unsigned char)*e) || *e == ','))) { if (*e == '(') dp++; else if (*e == ')') dp--; e++; if (dp == 0 && e[-1] == ')') break; }
            char ex[160];
            snprintf(ex, sizeof ex, "%.*s", (int)(e - p), p);
            double dv;
            if (!css_calc_number(ex, &dv)) break;
            ix = (long)floor(dv + 0.5);
            p = e;
        } else {
            if (!isdigit((unsigned char)*p)) break;
            char *e;
            ix = strtol(p, &e, 10);
            p = e;
        }
        while (isspace((unsigned char)*p)) p++;
        const char *ce = p;
        int depth = 0;
        while (*ce && (depth || *ce != ',')) { if (*ce == '(') depth++; else if (*ce == ')') depth--; ce++; }
        char col[64];
        snprintf(col, sizeof col, "%.*s", (int)(ce - p), p);
        double rgba[4];
        if (css_layout_parse_color_text(col, rgba)) {
            oi[n] = (int)ix;
            for (int k = 0; k < 4; k++) oc[n][k] = (float)rgba[k];
            n++;
        }
        p = ce;
    }
    text_shaper_set_palette(kind, index, oi, (const float (*)[4])oc, n);
    /* (each family of the list with a rule of its own for the name: its font that palette) */
    for (const char *fam = st->font_family; fam && *fam;) {
        while (*fam == ' ' || *fam == ',' || *fam == '"' || *fam == '\'') fam++;
        char fn[96];
        size_t fl = 0;
        while (*fam && *fam != ',' && *fam != '"' && *fam != '\'' && fl + 1 < sizeof fn) fn[fl++] = *fam++;
        while (fl > 0 && fn[fl - 1] == ' ') fl--;
        fn[fl] = 0;
        while (*fam == '"' || *fam == '\'') fam++;
        if (!fl) continue;
        int k2 = 0, i2 = 0;
        char ov2[8];
        if (!font_palette_values_get(fn, v, &k2, &i2, ov2, sizeof ov2)) continue;
        int sl = display_list_resolve_font_slot(fn, st->font_weight, st->font_italic ? 1 : 0);
        TextShaper *ff = sl >= 0 ? display_list_get_font(sl) : NULL;
        if (ff) text_shaper_set_palette_font(ff, k2, i2);
    }
}

bool display_list_add_glyph(DisplayList *dl, float x, float y, float w, float h,
                            float u0, float v0, float u1, float v1,
                            uint32_t glyph_index,
                            float r, float g, float b, float a)
{
    if (!display_list_reserve(dl, 1)) return false;
    DisplayListCmd *cmd = &dl->cmds[dl->count++];
    memset(cmd, 0, sizeof(*cmd));
    cmd->type = DL_GLYPH;
    cmd->x = x; cmd->y = y; cmd->w = w; cmd->h = h;
    cmd->r = r; cmd->g = g; cmd->b = b; cmd->a = a;
    cmd->u.glyph.u0 = u0; cmd->u.glyph.v0 = v0;
    cmd->u.glyph.u1 = u1; cmd->u.glyph.v1 = v1;
    cmd->u.glyph.glyph_index = glyph_index;
    return true;
}

bool display_list_add_image(DisplayList *dl, float x, float y, float w, float h,
                            int image_handle,
                            float u0, float v0, float u1, float v1)
{
    if (!display_list_reserve(dl, 1)) return false;
    DisplayListCmd *cmd = &dl->cmds[dl->count++];
    memset(cmd, 0, sizeof(*cmd));
    cmd->type = DL_IMAGE;
    cmd->x = x; cmd->y = y; cmd->w = w; cmd->h = h;
    cmd->u.image.image_handle = image_handle;
    cmd->u.image.u0 = u0; cmd->u.image.v0 = v0;
    cmd->u.image.u1 = u1; cmd->u.image.v1 = v1;
    return true;
}

static ImageCache *g_image_cache = NULL;

static void emit_image(DisplayList *dl, float x, float y, float w, float h, int handle);
static bool grad_image_key(const char *g, int w, int h, char *key, size_t kn);
static __thread double t_grad_em = 16.0;   /* (an em in a gradient's stops: the box's font size) */
static __thread double t_grad_rem = 16.0, t_grad_vw = 800.0, t_grad_vh = 600.0, t_grad_cw = 800.0, t_grad_ch = 600.0;   /* (rem, the viewport, the size container) */
static __thread double t_grad_lh = 19.2, t_grad_rlh = 19.2;   /* (the box's line height, the root's) */

/* (the units of a gradient's lengths past px, em and %: v in px, *e past the unit) */
static double grad_unit(double v, const char **e)
{
    static const struct { const char *u; int k; } us[] = {
        { "cqmin", 6 }, { "cqmax", 7 }, { "cqw", 4 }, { "cqh", 5 }, { "cqi", 4 }, { "cqb", 5 },
        { "vmin", 8 }, { "vmax", 9 }, { "rem", 1 }, { "vw", 2 }, { "vh", 3 }, { "vi", 2 }, { "vb", 3 },
        { "rlh", 11 }, { "lh", 10 }, { "ex", 12 }, { "ch", 12 },
    };
    for (size_t i = 0; i < sizeof us / sizeof us[0]; i++) {
        size_t n = strlen(us[i].u);
        if (strncasecmp(*e, us[i].u, n)) continue;
        *e += n;
        double cw = t_grad_cw / 100.0, ch = t_grad_ch / 100.0, w = t_grad_vw / 100.0, h = t_grad_vh / 100.0;
        switch (us[i].k) {
        case 1: return v * t_grad_rem;
        case 2: return v * w;
        case 3: return v * h;
        case 4: return v * cw;
        case 5: return v * ch;
        case 6: return v * (cw < ch ? cw : ch);
        case 7: return v * (cw > ch ? cw : ch);
        case 8: return v * (w < h ? w : h);
        case 10: return v * t_grad_lh;
        case 11: return v * t_grad_rlh;
        case 12: return v * t_grad_em * 0.5;
        default: return v * (w > h ? w : h);
        }
    }
    return v;
}

/* (the box's units for its gradients: the root's font size, the viewport, its nearest size container) */
static void grad_units_for(const LayoutContext *ctx, const LayoutBox *box)
{
    g_css_ld_dark = box && box->s ? box->s->cs_dark : 0;   /* (light-dark() in its stops: the box's color scheme) */
    t_grad_vw = ctx->viewport_width > 0 ? ctx->viewport_width : 800.0;
    t_grad_vh = ctx->viewport_height > 0 ? ctx->viewport_height : 600.0;
    t_grad_cw = t_grad_vw;
    t_grad_ch = t_grad_vh;
    t_grad_rem = 16.0;
    if (ctx->tree.root_idx >= 0 && ctx->boxes[ctx->tree.root_idx].s && ctx->boxes[ctx->tree.root_idx].s->font_size > 0.0)
        t_grad_rem = ctx->boxes[ctx->tree.root_idx].s->font_size;
    /* (line heights: a length, a ratio of the font size, else normal's 1.2) */
    #define GLH(st) ((st)->line_height > 0.0 ? (st)->line_height : (st)->line_height_ratio > 0.0 ? (st)->line_height_ratio * (st)->font_size : 1.2 * (st)->font_size)
    t_grad_lh = box->s ? GLH(box->s) : 1.2 * t_grad_em;
    t_grad_rlh = ctx->tree.root_idx >= 0 && ctx->boxes[ctx->tree.root_idx].s ? GLH(ctx->boxes[ctx->tree.root_idx].s) : 19.2;
    #undef GLH
    int bi = (int)(box - ctx->boxes);
    if (bi < 0 || bi >= ctx->tree.count) return;
    bool gw = false, gh = false;
    for (int p = ctx->tree.nodes[bi].parent_idx; p >= 0 && !(gw && gh); p = ctx->tree.nodes[p].parent_idx) {
        const LayoutBox *pb = &ctx->boxes[p];
        if (!pb->s || !pb->s->container_type) continue;
        double cw = pb->width - pb->s->border_left - pb->s->border_right - pb->padding_left - pb->padding_right;
        double chh = pb->height - pb->s->border_top - pb->s->border_bottom - pb->padding_top - pb->padding_bottom;
        if (!gw) { t_grad_cw = cw; gw = true; }
        if (!gh && pb->s->container_type == 2) { t_grad_ch = chh; gh = true; }
    }
}
static bool dl_paint_contained(const LayoutBox *b);
static void dl_clip_range(DisplayList *dl, int from, const float c[4]);

/* A box's background image (CSS Backgrounds §3): sized (background-size),
 * placed in the padding box (or the viewport, fixed) by background-position
 * and repeated per background-repeat, clipped to the border box (to area,
 * when given: the canvas, for the root's). */
/* How far table box i's captions (outside the table box) reach below its
 * top (*bot: above its bottom). */
static float table_caption_top(const LayoutContext *ctx, int i, const LayoutBox *box, float *bot)
{
    double ext = 0.0, ebot = 0.0;
    for (int c = ctx->tree.nodes[i].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
        const LayoutBox *cb = &ctx->boxes[c];
        if (!(cb->s->table_caption || cb->s->table_role == 5) || cb->s->display == CSS_DISPLAY_NONE) continue;
        if (css_layout_caption_bottom(ctx, c)) {
            double e = box->y + box->height - (cb->y - cb->margin_top);
            if (e > ebot) ebot = e;
            continue;
        }
        double e = cb->y + cb->height + cb->margin_bottom - box->y;
        if (e > ext) ext = e;
    }
    *bot = (float)ebot;
    return (float)ext;
}

static void dl_viewport_scroll(LayoutContext *ctx, float *x, float *y);
static __thread int t_bg_area_clip;   /* (the next call's area is the box's background-clip box) */
/* (the box a background layer of style ls is clipped to: false, the border box) */
static bool bg_clip_rect(const LayoutContext *ctx, const LayoutBox *box, const LayoutStyle *ls, int clip, float o[4])
{
    const LayoutStyle *s = box->s;
    int bi = (int)(box - ctx->boxes);
    bool local = ls->bg_fixed == 2 && bi >= 0 && bi < ctx->tree.count && css_layout_box_scrolls(ctx, bi);
    if (clip > 2 || (!clip && !local)) return false;
    double x0 = box->x + s->border_left, y0 = box->y + s->border_top;
    double x1 = box->x + box->width - s->border_right, y1 = box->y + box->height - s->border_bottom;
    o[0] = (float)x0; o[1] = (float)y0; o[2] = (float)x1; o[3] = (float)y1;
    if (clip != 2) return true;
    if (!local) {
        o[0] += (float)box->padding_left; o[1] += (float)box->padding_top;
        o[2] -= (float)box->padding_right; o[3] -= (float)box->padding_bottom;
        return true;
    }
    /* (local: the content box of what scrolls, moved as it is scrolled, within the padding box) */
    double right = x0, bottom = y0;
    css_layout_extent(ctx, bi, &right, &bottom);
    double sw = right - x0, sh = bottom - y0;   /* (the extent has the end padding in it already) */
    if (sw < x1 - x0) sw = x1 - x0;
    if (sh < y1 - y0) sh = y1 - y0;
    float sx = 0.0f, sy = 0.0f;
    if (!css_layout_box_offset(ctx, bi, &sx, &sy)) sx = sy = 0.0f;
    float c0 = (float)(x0 - sx + box->padding_left), c1 = (float)(y0 - sy + box->padding_top);
    float c2 = (float)(x0 - sx + sw - box->padding_right), c3 = (float)(y0 - sy + sh - box->padding_bottom);
    if (c0 > o[0]) o[0] = c0;
    if (c1 > o[1]) o[1] = c1;
    if (c2 < o[2]) o[2] = c2;
    if (c3 < o[3]) o[3] = c3;
    return true;
}
/* (the clip of the background colour: the last layer's) */
static int bg_color_clip(const LayoutContext *ctx, const LayoutBox *box)
{
    int c = box->s->bg_clip;
    if (box->s->bg_nl < 2 || c > 2) return c;
    LayoutStyle *ls = (LayoutStyle *)malloc(sizeof *ls);
    if (ls && css_layout_bg_layer(ctx, box, box->s->bg_nl - 1, ls) && ls->bg_clip <= 2) c = ls->bg_clip;
    free(ls);
    return c;
}
static char *dl_anim_frame_url(char *url, uint32_t node, unsigned char mode);
static __thread int t_bg_owner = -1;   /* (the box whose background a copy of it paints: the canvas's the root) */
static int dl_add_mask(DisplayList *dl, const DisplayMask *m);
static bool dl_add_mask_cmd(DisplayList *dl, DisplayListCmdType type, int mask_index, const DisplayMask *m);
static void emit_background_image_one(const LayoutContext *ctx, DisplayList *dl, const LayoutBox *box, const float *area);
static __thread int t_bgb_k;   /* (the layer being drawn, for its background-blend-mode) */
static __thread int t_bg_phase;   /* (1: only the layers under the first; 2: only the first) */
static void emit_background_image(const LayoutContext *ctx, DisplayList *dl, const LayoutBox *box,
                                  const float *area)
{
    /* (background-blend-mode: the layer painted apart, then blended over the layers and color under it) */
    const LayoutStyle *s0 = box->s;
    int bm = s0->bgb_n ? s0->bgb[t_bgb_k % s0->bgb_n] : 0;
    int mi = -1;
    DisplayMask m;
    if (bm && t_bgb_k < (s0->bg_nl > 1 ? s0->bg_nl : 1)) {
        /* (the first layer: the ones under it drawn first, outside its group) */
        if (t_bgb_k == 0 && s0->bg_nl > 1 && !t_bg_phase) {
            t_bg_phase = 1;
            emit_background_image_one(ctx, dl, box, area);
            t_bg_phase = 2;
        }
        memset(&m, 0, sizeof m);
        m.kind = 8;
        m.image_handle = -1;
        m.x = (float)box->x; m.y = (float)box->y; m.w = (float)box->width; m.h = (float)box->height;
        m.ix = -400000.0f; m.iy = -400000.0f; m.iw = 800000.0f; m.ih = 800000.0f;
        m.angle_deg = (float)bm;
        mi = dl_add_mask(dl, &m);
        if (mi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) mi = -1;
    }
    int ph = t_bg_phase;
    emit_background_image_one(ctx, dl, box, area);
    if (ph == 2) t_bg_phase = 0;
    if (mi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, mi, &m);
}
static void emit_background_image_one(const LayoutContext *ctx, DisplayList *dl, const LayoutBox *box,
                                  const float *area)
{
    const LayoutStyle *s = box->s;
    static __thread int t_bg_layer;
    bool own_clip = t_bg_area_clip != 0;
    if (t_bg_phase != 1) t_bg_area_clip = 0;
    if (s->bg_nl > 1 && !t_bg_layer && t_bg_phase != 2) {
        /* (the layers past the first: under it, the last lowest) */
        LayoutStyle *ls = (LayoutStyle *)malloc(sizeof *ls);
        t_bg_layer = 1;
        for (int k = s->bg_nl - 1; ls && k >= 1; k--) {
            if (!css_layout_bg_layer(ctx, box, k, ls) || !(ls->background_image_url[0] || ls->bg_grad) || ls->bg_clip == 3) continue;
            LayoutBox lb = *box;
            lb.s = ls;
            float la[4];
            const float *lap = area;
            if (own_clip && ls->bg_clip <= 2) {
                /* (the layer's own clip box) */
                lap = bg_clip_rect(ctx, box, ls, ls->bg_clip, la) ? la : NULL;
                if (lap && !(la[2] > la[0] && la[3] > la[1])) continue;
            }
            t_bgb_k = k;
            int ph_ = t_bg_phase;
            t_bg_phase = 0;
            emit_background_image(ctx, dl, &lb, lap);
            t_bg_phase = ph_;
            t_bgb_k = 0;
        }
        t_bg_layer = 0;
        free(ls);
    }
    if (t_bg_phase == 1) return;
    if (!s->background_image_url[0] && !s->bg_grad) return;
    if (area && !(area[2] > area[0] && area[3] > area[1])) return;
    t_grad_em = s->font_size > 0.0 ? s->font_size : 16.0;
    grad_units_for(ctx, box);
    int nw = 0, nh = 0;
    const char *grad = s->bg_grad;
    if (grad) nw = nh = 1;   /* (a gradient: no size of its own, the tile's) */
    else if (!image_cache_natural_size_paint(g_image_cache, s->background_image_url, &nw, &nh) || nw <= 0 || nh <= 0) {
        image_cache_request(g_image_cache, s->background_image_url, 0, 0);
        return;
    }
    double bx = box->x, by = box->y, bw = box->width, bh = box->height;
    /* positioning area: background-origin's box, the padding box at first
     * (the viewport when fixed) */
    double ax = bx + s->border_left, ay = by + s->border_top;
    double aw = bw - s->border_left - s->border_right, ah = bh - s->border_top - s->border_bottom;
    if (s->bg_origin == 1) { ax = bx; ay = by; aw = bw; ah = bh; }
    else if (s->bg_origin == 2) {
        ax += box->padding_left; ay += box->padding_top;
        aw -= box->padding_left + box->padding_right; ah -= box->padding_top + box->padding_bottom;
    }
    /* (fixed, but in a transformed box or under one: as scroll, CSS Transforms 1 6) */
    bool fixed_vp = s->bg_fixed == 1;
    for (int p = (int)(box - ctx->boxes); fixed_vp && p >= 0 && p < ctx->tree.count; p = ctx->tree.nodes[p].parent_idx) {
        const LayoutStyle *ps = ctx->boxes[p].s;
        if (ps && (ps->tf_text || ps->tf_rotate || ps->tf_scale || ps->has_translate || ps->tf_raw)) fixed_vp = false;
    }
    if (fixed_vp) {
        /* (where the viewport is: the scroll the box's painting is moved back by) */
        float vx_ = 0.0f, vy_ = 0.0f;
        if (g_dom_scrolls.n) dl_viewport_scroll((LayoutContext *)ctx, &vx_, &vy_);
        ax = vx_; ay = vy_; aw = ctx->viewport_width; ah = ctx->viewport_height;
    }
    else if (s->bg_fixed == 2) {
        /* (local, on a scroller: the area its content scrolls over, moved as it is scrolled) */
        int bi = (int)(box - ctx->boxes);
        if (bi >= 0 && bi < ctx->tree.count && css_layout_box_scrolls(ctx, bi)) {
            double ax0_ = ax, aw0_ = aw;   /* (the box's own, before what overflows) */
            double right = ax + aw, bottom = ay + ah;
            css_layout_extent(ctx, bi, &right, &bottom);
            double sw = right - ax + (s->bg_origin == 2 ? 0.0 : box->padding_right), sh = bottom - ay + (s->bg_origin == 2 ? 0.0 : box->padding_bottom);
            if (sw > aw) aw = sw;
            if (sh > ah) ah = sh;
            /* (content overflowing at the start, right-to-left or reversed: the area out that way too) */
            float sx = 0.0f, sy = 0.0f;
            bool scrolled_ = css_layout_box_offset(ctx, bi, &sx, &sy);
            {
                double mnx = ax, mny = ay;
                for (int k = dl_next_in(ctx, bi, bi); k >= 0; k = dl_next_in(ctx, k, bi)) {
                    if (k >= ctx->base_count) continue;
                    const LayoutBox *kb = &ctx->boxes[k];
                    if (kb->s->display == CSS_DISPLAY_NONE || kb->s->position == CSS_POSITION_FIXED || (kb->width <= 0.0 && kb->height <= 0.0)) continue;
                    const HtmlNode *kn_ = css_layout_box_node(ctx, k);
                    if (!kn_ || kn_->type != HTML_NODE_ELEMENT || kb->s->position == CSS_POSITION_ABSOLUTE) continue;   /* (elements: text boxes are no measure) */
                    if (kb->x - kb->margin_left < mnx) mnx = kb->x - kb->margin_left;
                    if (kb->y - kb->margin_top < mny) mny = kb->y - kb->margin_top;
                }
                /* (a reversed flex container's; a right-to-left block's scroll offsets have it already) */
                if (box->s->display == CSS_DISPLAY_FLEX || box->s->direction == 1) {   /* (right to left too: what overflows out to the left) */
                    if (box->s->direction == 1 && mnx < ax - 0.5) { aw = ax0_ + aw0_ - mnx; ax = mnx; }   /* (right to left: from them to its own right edge) */
                    else if (mnx < ax - 0.5) { aw += ax - mnx; ax = mnx; }
                    if (mny < ay - 0.5) { ah += ay - mny; ay = mny; }
                }
            }
            if (scrolled_) { ax -= sx; ay -= sy; }
        }
    }
    if ((aw <= 0.0 || ah <= 0.0) && !(s->bg_size_kind == 1 && (aw > 0.0 || ah > 0.0))) return;   /* (cover: one side of it is enough) */
    /* (an image without a size or ratio of its own, an SVG: CSS
     * Backgrounds 3 section 3.9, the area's for what it lacks) */
    unsigned dims = 7;
    float ratio = 0.0f;
    if (grad) dims = 0;
    else image_cache_intrinsic(g_image_cache, s->background_image_url, &dims, &ratio);
    bool has_r = (dims & 4) && ratio > 0.0f;
    double tw = nw, th = nh;
    if (!grad && s->bg_res > 0.0f && s->bg_res != 1.0f) { tw /= s->bg_res; th /= s->bg_res; }   /* (image-set(): at its resolution) */
    if (!grad && s->zoom > 0.0f && s->zoom != 1.0f) { tw *= s->zoom; th *= s->zoom; }   /* (in its zoom's pixels) */
    if (s->bg_size_kind == 1 || s->bg_size_kind == 2) {
        if (!has_r) { tw = aw; th = ah; }
        else {
            double rw = ratio, rh = 1.0;
            double sx = aw / rw, sy = ah / rh;
            double k = s->bg_size_kind == 1 ? (sx > sy ? sx : sy) : (sx < sy ? sx : sy);
            tw = rw * k;
            th = rh * k;
        }
    } else if (s->bg_size_kind == 3) {
        double w = s->bg_size_w, hgt = s->bg_size_h;
        /* (calc() of a percentage and a length: both, no less than 0) */
        extern double css_layout_len_px_at(const char *v, double font_size, double pct_base);
        if ((s->bg_size_pct & 16) && s->bg_size_raw[0]) { w = css_layout_len_px_at(s->bg_size_raw[0], s->font_size, aw); if (w < 0.0) w = 0.0; }
        else if (s->bg_size_pct & 4) { w = w * aw + s->bg_size_cpx[0]; if (w < 0.0) w = 0.0; }
        else if (w >= 0.0 && (s->bg_size_pct & 1)) w *= aw;
        if ((s->bg_size_pct & 32) && s->bg_size_raw[1]) { hgt = css_layout_len_px_at(s->bg_size_raw[1], s->font_size, ah); if (hgt < 0.0) hgt = 0.0; }
        else if (s->bg_size_pct & 8) { hgt = hgt * ah + s->bg_size_cpx[1]; if (hgt < 0.0) hgt = 0.0; }
        else if (hgt >= 0.0 && (s->bg_size_pct & 2)) hgt *= ah;
        if (w >= 0.0 && hgt >= 0.0) { tw = w; th = hgt; }
        else if (w >= 0.0) { tw = w; th = has_r ? w / ratio : (dims & 2) ? nh : ah; }
        else if (hgt >= 0.0) { th = hgt; tw = has_r ? hgt * ratio : (dims & 1) ? nw : aw; }
    } else if ((dims & 3) != 3) {
        /* (auto: a size of one's own where it has one, the ratio for the
         * other, else the area's; neither and a ratio: contain) */
        if (dims & 1) { tw = nw; th = has_r ? nw / ratio : ah; }
        else if (dims & 2) { th = nh; tw = has_r ? nh * ratio : aw; }
        else if (has_r) {
            double k = aw / ratio < ah ? aw / ratio : ah;
            th = k;
            tw = k * ratio;
        } else { tw = aw; th = ah; }
    }
    if (tw <= 0.0 || th <= 0.0) return;
    /* (round: as many whole tiles as fit best, sized to fill the area; one
     * axis rounded and the other auto keeps the ratio) */
    if (s->bg_round) {
        double otw = tw, oth = th;
        if (s->bg_round & 1) { double n = floor(aw / tw + 0.5); if (n < 1.0) n = 1.0; tw = aw / n; }
        if (s->bg_round & 2) { double n = floor(ah / th + 0.5); if (n < 1.0) n = 1.0; th = ah / n; }
        bool hauto = s->bg_size_kind == 0 || (s->bg_size_kind == 3 && s->bg_size_h < 0.0 && !(s->bg_size_pct & 8));
        bool wauto = s->bg_size_kind == 0 || (s->bg_size_kind == 3 && s->bg_size_w < 0.0 && !(s->bg_size_pct & 4));
        if ((s->bg_round & 3) == 1 && hauto && otw > 0.0) th = oth * tw / otw;
        if ((s->bg_round & 3) == 2 && wauto && oth > 0.0) tw = otw * th / oth;
    }
    char gkey[192];
    const char *src = s->background_image_url;
    char gsub[2048];
    bool has_cc = false;
    for (const char *q = grad; q && *q && !has_cc; q++) has_cc = !strncasecmp(q, "currentcolor", 12);
    if (grad && has_cc) {
        /* (currentcolor: the box's color, written in) */
        char col[64];
        snprintf(col, sizeof col, "rgba(%d, %d, %d, %.4f)", (int)lround(s->color_r * 255.0), (int)lround(s->color_g * 255.0),
                 (int)lround(s->color_b * 255.0), s->color_a);
        /* (an inline whose color comes from a ::first-line, its text on that line: the line's color) */
        int bi_ = (int)(box - ctx->boxes);
        if (s->display == CSS_DISPLAY_INLINE && !s->color_set && bi_ >= 0 && bi_ < ctx->tree.count && ctx->text_frags)
            for (int c = ctx->tree.nodes[bi_].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
                if (c >= ctx->text_frags_n || ctx->text_frags[c].n <= 0 || !ctx->text_frags[c].f[0].fl) continue;
                uint32_t v = ctx->text_frags[c].f[0].fl_rgba;
                snprintf(col, sizeof col, "rgba(%u, %u, %u, %.4f)", v >> 24, (v >> 16) & 255, (v >> 8) & 255, (double)(v & 255) / 255.0);
                break;
            }
        size_t o = 0;
        for (const char *q = grad; *q && o + 64 < sizeof gsub;) {
            if (!strncasecmp(q, "currentcolor", 12)) { o += (size_t)snprintf(gsub + o, sizeof gsub - o, "%s", col); q += 12; }
            else gsub[o++] = *q++;
        }
        gsub[o] = 0;
        grad = gsub;
    }
    if (grad) {
        int gw = (int)lround(tw), gh = (int)lround(th);
        if (gw < 1) gw = 1;
        if (gh < 1) gh = 1;
        if (!grad_image_key(grad, gw, gh, gkey, sizeof gkey)) return;
        src = gkey;
    }
    /* (an animated image: the frame its box's image-animation and time say) */
    char *anim_src = NULL;
    if (!grad && src && src[0]) {
        int bi = box >= ctx->boxes && box < ctx->boxes + ctx->tree.count ? (int)(box - ctx->boxes) : t_bg_owner;
        const HtmlNode *bn = bi >= 0 ? css_layout_box_node(ctx, bi) : NULL;
        if (bn && bn->store_id) {
            char *u = strdup(src);
            if (u) {
                anim_src = dl_anim_frame_url(u, bn->store_id, s->img_anim);
                src = anim_src;
            }
        }
    }
    int handle = image_cache_request(g_image_cache, src, (int)ceil(tw), (int)ceil(th));
    free(anim_src);
    if (handle < 0) return;
    /* (min()/max() of percentages: another fraction where the basis is negative) */
    double pfx = (s->bg_pos_neg & 1) && aw - tw < 0.0 ? s->bg_pos_xfn : s->bg_pos_xf;
    double pfy = (s->bg_pos_neg & 2) && ah - th < 0.0 ? s->bg_pos_yfn : s->bg_pos_yf;
    double ox = ax + pfx * (aw - tw) + s->bg_pos_xpx;
    double oy = ay + pfy * (ah - th) + s->bg_pos_ypx;
    /* clip: the border box (and the viewport for a fixed one) */
    float c[4] = { (float)bx, (float)by, (float)(bx + bw), (float)(by + bh) };
    if (!s->bg_grad) for (int k = 0; k < 4; k++) c[k] = roundf(c[k]);   /* (an image's: on whole pixels, as a color is; a gradient's fills edge to edge) */
    if (area) {
        memcpy(c, area, sizeof(c));
        bx = c[0]; by = c[1]; bw = c[2] - c[0]; bh = c[3] - c[1];
    }
    double x0 = ox, x1 = ox + tw, y0 = oy, y1 = oy + th;
    double stx = tw, sty = th;   /* (the step between tiles) */
    bool rx = !s->bg_no_repeat_x, ry = !s->bg_no_repeat_y;
    if (rx && (s->bg_space & 1)) {
        /* (space: the whole tiles that fit, first and last at the area's edges,
         * the room between them; fewer than two: one placed as no-repeat) */
        double n = floor(aw / tw + 1e-6);
        if (n >= 2.0) { stx = tw + (aw - n * tw) / (n - 1.0); ox = ax; }
        else rx = false;   /* (one, or no room for one: one placed, as no-repeat) */
    }
    if (ry && (s->bg_space & 2)) {
        double n = floor(ah / th + 1e-6);
        if (n >= 2.0) { sty = th + (ah - n * th) / (n - 1.0); oy = ay; }
        else ry = false;
    }
    x0 = ox; x1 = ox + tw; y0 = oy; y1 = oy + th;
    if (rx) {
        x0 = ox - ceil((ox - bx) / stx) * stx;
        x1 = bx + bw;
    }
    if (ry) {
        y0 = oy - ceil((oy - by) / sty) * sty;
        y1 = by + bh;
    }
    double ntiles = ceil((x1 - x0) / stx) * ceil((y1 - y0) / sty);
    /* (a tiny image over a huge box: tiles too many to draw; repeated both
     * ways, smaller than a pixel, the image stretched over it, as it averages out) */
    bool smear = ntiles > 20000.0 && rx && ry && tw < 1.0 && th < 1.0;
    if (ntiles > 20000.0 && !smear && rx && ry && stx == tw && sty == th && g_image_cache) {
        /* (too many: the image repeated into a tile some 64 px across, drawn as tiles of that) */
        int iw = 0, ih = 0;
        if (image_cache_ready(g_image_cache, handle, &iw, &ih) && iw > 0 && ih > 0 && iw <= 64 && ih <= 64) {
            int kx = (int)ceil(64.0 / tw), ky = (int)ceil(64.0 / th);
            if (kx < 1) kx = 1;
            if (ky < 1) ky = 1;
            int bw2 = iw * kx, bh2 = ih * ky;
            char key[96];
            snprintf(key, sizeof key, "cyber-tile:%d:%dx%d", handle, kx, ky);
            if (bw2 <= 2048 && bh2 <= 2048) {
                int nh = image_cache_status(g_image_cache, key) == 1 ? image_cache_request(g_image_cache, key, bw2, bh2) : -1;
                if (nh < 0) {
                    /* (the tile drawn by the GPU: the image kx x ky times, texel for texel) */
                    DisplayList tl;
                    display_list_init(&tl);
                    bool ok = true;
                    for (int ty = 0; ty < ky && ok; ty++)
                        for (int tx = 0; tx < kx && ok; tx++)
                            ok = display_list_add_image(&tl, (float)(tx * iw), (float)(ty * ih), (float)iw, (float)ih, handle, 0.0f, 0.0f, 1.0f, 1.0f);
                    if (ok) nh = image_cache_put_dl(g_image_cache, key, bw2, bh2, &tl);
                    display_list_free(&tl);
                }
                if (nh >= 0) { handle = nh; tw *= kx; th *= ky; stx = tw; sty = th; ntiles = ceil((x1 - x0) / stx) * ceil((y1 - y0) / sty); }
            }
        }
    }
    if (ntiles > 20000.0 && !smear) return;
    int from = dl->count;
    if (smear) emit_image(dl, (float)x0, (float)y0, (float)(x1 - x0), (float)(y1 - y0), handle);
    for (double y = y0; !smear && y < y1 - 0.001; y += sty)
        for (double x = x0; x < x1 - 0.001; x += stx)
            if (x + tw > c[0] && x < c[2] && y + th > c[1] && y < c[3])
                emit_image(dl, (float)x, (float)y, (float)tw, (float)th, handle);
    dl_clip_range(dl, from, c);
}

/* A box's border-image (CSS Backgrounds 3 section 6): the image cut in
 * nine by its slices, the corners into the corners of the border image
 * area (the border box grown by the outsets), the edges along them
 * stretched, repeated, rounded or spaced, the middle when fill; false
 * when it has none to paint (the border as usual then). */
static void dl_clip_range(DisplayList *dl, int from, const float c[4]);
static void bi_piece(DisplayList *dl, int handle, int nw, int nh, double sx0, double sy0, double sx1, double sy1,
                     double dx, double dy, double dw, double dh, int repx, int repy, double tw, double th, float op)
{
    if (dw <= 0.0 || dh <= 0.0 || sx1 <= sx0 || sy1 <= sy0) return;
    if (repx == 0 || tw <= 0.0) tw = dw;
    if (repy == 0 || th <= 0.0) th = dh;
    double gx = 0.0, gy = 0.0, x0 = dx, y0 = dy;
    if (repx == 2) { double n = floor(dw / tw + 0.5); if (n < 1.0) n = 1.0; tw = dw / n; }
    if (repy == 2) { double n = floor(dh / th + 0.5); if (n < 1.0) n = 1.0; th = dh / n; }
    if (repx == 1) x0 = dx + dw / 2.0 - tw / 2.0 - ceil((dw / 2.0 - tw / 2.0) / tw) * tw;
    if (repy == 1) y0 = dy + dh / 2.0 - th / 2.0 - ceil((dh / 2.0 - th / 2.0) / th) * th;
    if (repx == 3) { double n = floor(dw / tw + 1e-6); if (n < 1.0) return; gx = (dw - n * tw) / (n + 1.0); x0 = dx + gx; }
    if (repy == 3) { double n = floor(dh / th + 1e-6); if (n < 1.0) return; gy = (dh - n * th) / (n + 1.0); y0 = dy + gy; }
    double nt = ceil((dw - (x0 - dx)) / (tw + gx) + 1.0) * ceil((dh - (y0 - dy)) / (th + gy) + 1.0);
    if (nt > 4000.0) return;
    int from = dl->count;
    float u0 = (float)(sx0 / nw), v0 = (float)(sy0 / nh), u1 = (float)(sx1 / nw), v1 = (float)(sy1 / nh);
    for (double y = y0; y < dy + dh - 0.001; y += th + gy)
        for (double x = x0; x < dx + dw - 0.001; x += tw + gx) {
            display_list_add_image(dl, (float)x, (float)y, (float)tw, (float)th, handle, u0, v0, u1, v1);
            if (op < 0.999f) dl->cmds[dl->count - 1].a = op;
        }
    float c[4] = { (float)dx, (float)dy, (float)(dx + dw), (float)(dy + dh) };
    dl_clip_range(dl, from, c);
}

static bool emit_border_image(DisplayList *dl, const LayoutBox *box, float op)
{
    const LayoutStyle *s = box->s;
    if ((!s->bi_src || !s->bi_src[0]) && !s->bi_grad) return false;
    if (s->bi_src && !strncmp(s->bi_src, "cyber-paint:", 12)) return true;   /* (a worklet's, drawn by it) */
    t_grad_em = s->font_size > 0.0 ? s->font_size : 16.0;
    if (!g_image_cache) return false;
    const double bwd[4] = { s->border_style[2] >= CSS_BORDER_SOLID ? s->border_top : 0.0, s->border_style[1] >= CSS_BORDER_SOLID ? s->border_right : 0.0,
                            s->border_style[3] >= CSS_BORDER_SOLID ? s->border_bottom : 0.0, s->border_style[0] >= CSS_BORDER_SOLID ? s->border_left : 0.0 };
    double out[4], W[4], S[4];
    for (int k = 0; k < 4; k++) out[k] = (s->bi_out_num >> k & 1) ? s->bi_out[k] * bwd[k] : s->bi_out[k];
    double ax = box->x - out[3], ay = box->y - out[0];
    double aw = box->width + out[1] + out[3], ah = box->height + out[0] + out[2];
    int nw = 0, nh = 0, handle = -1;
    if (s->bi_grad) {
        /* (a gradient: an image the border image area's size) */
        char key[192];
        nw = (int)lround(aw); nh = (int)lround(ah);
        if (nw < 1 || nh < 1 || !grad_image_key(s->bi_grad, nw, nh, key, sizeof key)) return true;
        handle = image_cache_request(g_image_cache, key, nw, nh);
    } else {
        if (!image_cache_natural_size_paint(g_image_cache, s->bi_src, &nw, &nh) || nw <= 0 || nh <= 0) {
            image_cache_request(g_image_cache, s->bi_src, 0, 0);
            return true;   /* (loading: no border meanwhile) */
        }
        handle = image_cache_request(g_image_cache, s->bi_src, nw, nh);
    }
    if (handle < 0) return true;
    for (int k = 0; k < 4; k++) {
        double dim = (k & 1) ? nw : nh;
        S[k] = (s->bi_slice_pct >> k & 1) ? s->bi_slice[k] / 100.0 * dim : s->bi_slice[k];
        if (S[k] > dim) S[k] = dim;
        if (S[k] < 0.0) S[k] = 0.0;
    }
    for (int k = 0; k < 4; k++) {
        double adim = (k & 1) ? aw : ah;
        switch (s->bi_w_kind[k]) {
        case 1: W[k] = s->bi_w[k]; break;
        case 2: W[k] = s->bi_w[k] / 100.0 * adim; break;
        case 3: W[k] = S[k]; break;
        default: W[k] = s->bi_w[k] * bwd[k]; break;
        }
        if (W[k] < 0.0) W[k] = 0.0;
    }
    /* (widths that overlap: all scaled down alike) */
    double f = 1.0;
    if (W[1] + W[3] > aw && W[1] + W[3] > 0.0) f = fmin(f, aw / (W[1] + W[3]));
    if (W[0] + W[2] > ah && W[0] + W[2] > 0.0) f = fmin(f, ah / (W[0] + W[2]));
    for (int k = 0; k < 4; k++) W[k] *= f;
    double mx0 = ax + W[3], mx1 = ax + aw - W[1], my0 = ay + W[0], my1 = ay + ah - W[2];
    double sx0 = S[3], sx1 = nw - S[1], sy0 = S[0], sy1 = nh - S[2];
    int rx = s->bi_rep[0], ry = s->bi_rep[1];
    /* corners */
    bi_piece(dl, handle, nw, nh, 0, 0, S[3], S[0], ax, ay, W[3], W[0], 0, 0, 0, 0, op);
    bi_piece(dl, handle, nw, nh, sx1, 0, nw, S[0], mx1, ay, W[1], W[0], 0, 0, 0, 0, op);
    bi_piece(dl, handle, nw, nh, sx1, sy1, nw, nh, mx1, my1, W[1], W[2], 0, 0, 0, 0, op);
    bi_piece(dl, handle, nw, nh, 0, sy1, S[3], nh, ax, my1, W[3], W[2], 0, 0, 0, 0, op);
    /* edges: tiles keep the slice's ratio at the edge's width */
    double tmid = sx1 - sx0, lmid = sy1 - sy0;
    if (S[0] > 0.0) bi_piece(dl, handle, nw, nh, sx0, 0, sx1, S[0], mx0, ay, mx1 - mx0, W[0], rx, 0, tmid * W[0] / S[0], 0, op);
    if (S[2] > 0.0) bi_piece(dl, handle, nw, nh, sx0, sy1, sx1, nh, mx0, my1, mx1 - mx0, W[2], rx, 0, tmid * W[2] / S[2], 0, op);
    if (S[3] > 0.0) bi_piece(dl, handle, nw, nh, 0, sy0, S[3], sy1, ax, my0, W[3], my1 - my0, 0, ry, 0, lmid * W[3] / S[3], op);
    if (S[1] > 0.0) bi_piece(dl, handle, nw, nh, sx1, sy0, nw, sy1, mx1, my0, W[1], my1 - my0, 0, ry, 0, lmid * W[1] / S[1], op);
    if (s->bi_fill) {
        double kx = S[0] > 0.0 ? W[0] / S[0] : (S[2] > 0.0 ? W[2] / S[2] : 1.0);
        double ky = S[3] > 0.0 ? W[3] / S[3] : (S[1] > 0.0 ? W[1] / S[1] : 1.0);
        if (!(kx > 0.0) && ky > 0.0) kx = ky;
        else if (!(ky > 0.0) && kx > 0.0) ky = kx;
        else if (!(kx > 0.0) && !(ky > 0.0)) kx = ky = 1.0;
        bi_piece(dl, handle, nw, nh, sx0, sy0, sx1, sy1, mx0, my0, mx1 - mx0, my1 - my0, rx, ry, tmid * kx, lmid * ky, op);
    }
    return true;
}

/* (a gradient all of one color: that color, rgb 0..1 and alpha; false otherwise) */
static bool grad_solid(const char *g, float out[4])
{
    const char *p = g ? strchr(g, '(') : NULL;
    if (!p) return false;
    p++;
    int n = 0;
    double first[4] = { 0, 0, 0, 0 };
    for (int item = 0; *p && *p != ')'; item++) {
        while (isspace((unsigned char)*p)) p++;
        const char *a = p;
        int d = 0;
        while (*p && (d > 0 || (*p != ',' && *p != ')'))) { if (*p == '(') d++; else if (*p == ')') d--; p++; }
        /* (its first word: the color) */
        const char *w = a;
        int wd = 0;
        while (w < p && (wd > 0 || !isspace((unsigned char)*w))) { if (*w == '(') wd++; else if (*w == ')') wd--; w++; }
        char word[128];
        size_t wl = (size_t)(w - a);
        if (wl == 0 || wl >= sizeof word) return false;
        memcpy(word, a, wl);
        word[wl] = 0;
        double c[4];
        if (css_color_parse(word, c)) {
            if (n == 0) memcpy(first, c, sizeof c);
            else if (memcmp(first, c, sizeof c)) return false;
            n++;
        } else if (item != 0) return false;   /* (a hint, or something else: not one color) */
        if (*p == ',') p++;
    }
    if (n == 0) return false;
    out[0] = (float)(first[0] / 255.0); out[1] = (float)(first[1] / 255.0); out[2] = (float)(first[2] / 255.0); out[3] = (float)first[3];
    return true;
}

/* ---- CSS gradients, rasterized (linear, radial, conic, repeating) ---- */
typedef struct { double pos; double c[4]; char txt[96]; } GradStop;   /* (c: premultiplied 0..1; txt the color as written) */

/* (calc() in a stop position: + - * / over numbers, px, em and percents of len) */
static double grad_calc_expr(const char **p, double len);
static double grad_calc_factor(const char **p, double len)
{
    while (isspace((unsigned char)**p)) (*p)++;
    if (!strncasecmp(*p, "calc(", 5)) *p += 4;
    if (**p == '(') {
        (*p)++;
        double v = grad_calc_expr(p, len);
        while (isspace((unsigned char)**p)) (*p)++;
        if (**p == ')') (*p)++;
        return v;
    }
    char *e;
    double v = strtod(*p, &e);
    if (e == *p) { (*p)++; return 0.0; }
    if (*e == '%') { v = v / 100.0 * len; e++; }
    else if (!strncasecmp(e, "px", 2)) e += 2;
    else if (!strncasecmp(e, "em", 2)) { v *= t_grad_em; e += 2; }
    /* (angles, for conic stops: degrees) */
    else if (!strncasecmp(e, "deg", 3)) e += 3;
    else if (!strncasecmp(e, "grad", 4)) { v *= 0.9; e += 4; }
    else if (!strncasecmp(e, "rad", 3)) { v *= 180.0 / 3.14159265358979; e += 3; }
    else if (!strncasecmp(e, "turn", 4)) { v *= 360.0; e += 4; }
    else { const char *ce = e; v = grad_unit(v, &ce); e = (char *)ce; }
    *p = e;
    return v;
}
static double grad_calc_term(const char **p, double len)
{
    double v = grad_calc_factor(p, len);
    for (;;) {
        while (isspace((unsigned char)**p)) (*p)++;
        if (**p == '*') { (*p)++; v *= grad_calc_factor(p, len); }
        else if (**p == '/') { (*p)++; double d = grad_calc_factor(p, len); v = d != 0.0 ? v / d : v == 0.0 ? 0.0 : copysign(INFINITY, v); }   /* (by zero: no end to it) */
        else return v;
    }
}
static double grad_calc_expr(const char **p, double len)
{
    double v = grad_calc_term(p, len);
    for (;;) {
        while (isspace((unsigned char)**p)) (*p)++;
        if (**p == '+') { (*p)++; v += grad_calc_term(p, len); }
        else if (**p == '-') { (*p)++; v -= grad_calc_term(p, len); }
        else return v;
    }
}

/* (a stop list from the arguments after the first, positions in px of a
 * line of length len; deg for conic, of 360 then) */
static int grad_parse_stops(const char *s, double len, bool conic, GradStop *st, int cap)
{
    int n = 0;
    const char *p = s;
    while (*p && n < cap) {
        while (isspace((unsigned char)*p) || *p == ',') p++;
        if (!*p || *p == ')') break;
        const char *a = p;
        int dp = 0;
        while (*p && (dp > 0 || (*p != ',' && *p != ')'))) { if (*p == '(') dp++; else if (*p == ')') dp--; p++; }
        char item[256];
        size_t l = (size_t)(p - a) < sizeof item - 1 ? (size_t)(p - a) : sizeof item - 1;
        memcpy(item, a, l);
        while (l && isspace((unsigned char)item[l - 1])) l--;
        item[l] = 0;
        /* (words: the color, then up to two positions) */
        char words[4][128];
        int nw = 0;
        for (const char *q = item; *q && nw < 4;) {
            while (isspace((unsigned char)*q)) q++;
            if (!*q) break;
            const char *w0 = q;
            int d2 = 0;
            while (*q && (d2 > 0 || !isspace((unsigned char)*q))) { if (*q == '(') d2++; else if (*q == ')') d2--; q++; }
            size_t wl = (size_t)(q - w0) < 127 ? (size_t)(q - w0) : 127;
            memcpy(words[nw], w0, wl);
            words[nw][wl] = 0;
            nw++;
        }
        if (!nw) continue;
        double rgba[4];
        int ci = -1;
        for (int k = 0; k < nw; k++) if (css_color_parse(words[k], rgba)) { ci = k; break; }
        if (ci < 0) continue;   /* (a hint alone: not read) */
        double pp[2];
        int npos = 0;
        for (int k = 0; k < nw && npos < 2; k++) {
            if (k == ci) continue;
            if (!strncasecmp(words[k], "calc(", 5)) {
                const char *q = words[k];
                double cv = grad_calc_expr(&q, len);
                pp[npos++] = conic && isinf(cv) ? (cv > 0.0 ? 1e7 : -1e7) : cv;   /* (a conic one infinite: as far round as can be) */
                continue;
            }
            char *e;
            double v = strtod(words[k], &e);
            if (e == words[k]) continue;
            if (*e == '%') v = v / 100.0 * len;
            else if (!strncasecmp(e, "turn", 4)) v *= 360.0;
            else if (!strncasecmp(e, "rad", 3)) v *= 180.0 / 3.14159265358979;
            else if (!strncasecmp(e, "em", 2)) v *= t_grad_em;
            else { const char *ce = e; v = grad_unit(v, &ce); }
            pp[npos++] = v;
        }
        double a8 = rgba[3];
        double c[4] = { rgba[0] / 255.0 * a8, rgba[1] / 255.0 * a8, rgba[2] / 255.0 * a8, a8 };
        if (npos == 0) { st[n].pos = NAN; memcpy(st[n].c, c, sizeof c); snprintf(st[n].txt, sizeof st[n].txt, "%s", words[ci]); n++; }
        for (int k = 0; k < npos && n < cap; k++) { st[n].pos = pp[k]; memcpy(st[n].c, c, sizeof c); snprintf(st[n].txt, sizeof st[n].txt, "%s", words[ci]); n++; }
    }
    (void)conic;
    if (!n) return 0;
    if (isnan(st[0].pos)) st[0].pos = 0.0;
    if (isnan(st[n - 1].pos)) st[n - 1].pos = len;
    for (int i = 1; i < n; i++) if (!isnan(st[i].pos) && st[i].pos < st[i - 1].pos) st[i].pos = st[i - 1].pos;
    for (int i = 1; i < n - 1; i++) {
        if (!isnan(st[i].pos)) continue;
        int j = i;
        while (j < n && isnan(st[j].pos)) j++;
        for (int k = i; k < j; k++) st[k].pos = st[i - 1].pos + (st[j].pos - st[i - 1].pos) * (k - i + 1) / (j - i + 1);
    }
    return n;
}


/* (a position's offset on an axis of size sz: keywords, percents, px) */
static double grad_pos_val(const char *w, double sz, bool *ok)
{
    *ok = true;
    if (!strcasecmp(w, "left") || !strcasecmp(w, "top")) return 0.0;
    if (!strcasecmp(w, "right") || !strcasecmp(w, "bottom")) return sz;
    if (!strcasecmp(w, "center")) return sz / 2.0;
    if (!strncasecmp(w, "calc(", 5)) { const char *cp = w; double cv = grad_calc_factor(&cp, sz); return isnan(cv) ? 0.0 : fmax(-33554428.0, fmin(33554428.0, cv)); }   /* (calc(): its percentages of the size) */
    char *e;
    double v = strtod(w, &e);
    if (e == w) { *ok = false; return sz / 2.0; }
    if (*e == '%') return v / 100.0 * sz;
    if (!strncasecmp(e, "em", 2)) return v * t_grad_em;
    const char *ce = e;
    return grad_unit(v, &ce);
}

/* The gradient g rasterized at w x h, RGBA (straight); NULL when not read. */
/* (h holding n, case aside) */
static const char *strcasestr_dl(const char *h, const char *n)
{
    size_t l = strlen(n);
    for (; *h; h++) if (!strncasecmp(h, n, l)) return h;
    return NULL;
}

/* (the GPU's drawing of a gradient (TG_FX_GRADIENT): what grad_raster works out for
 * it, into *t_grad_fx; nothing is drawn here) */
typedef struct { TgFxOp op; float *tab; int ntab; bool ok; } GradFx;
static __thread GradFx *t_grad_fx;
static uint8_t *grad_raster(const char *g, int w, int h)
{
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return NULL;
    bool rep = !strncasecmp(g, "repeating-", 10);
    int kind = strstr(g, "radial-gradient(") ? 1 : strstr(g, "conic-gradient(") ? 2 : 0;
    const char *args = strchr(g, '(');
    if (!args) return NULL;
    args++;
    /* (the first argument: the direction / shape / angle, when it is one) */
    const char *p = args;
    int dp = 0;
    while (*p && (dp > 0 || (*p != ',' && *p != ')'))) { if (*p == '(') dp++; else if (*p == ')') dp--; p++; }
    char first[256];
    size_t fl = (size_t)(p - args) < sizeof first - 1 ? (size_t)(p - args) : sizeof first - 1;
    memcpy(first, args, fl);
    first[fl] = 0;
    double rgba_probe[4];
    char fw[8][64];
    int nfw = 0;
    for (char *q = first; *q && nfw < 8;) {
        while (isspace((unsigned char)*q)) q++;
        if (!*q) break;
        char *w0 = q;
        int d2 = 0;
        while (*q && (d2 > 0 || !isspace((unsigned char)*q))) { if (*q == '(') d2++; else if (*q == ')') d2--; q++; }
        size_t wl = (size_t)(q - w0) < 63 ? (size_t)(q - w0) : 63;
        memcpy(fw[nfw], w0, wl);
        fw[nfw][wl] = 0;
        nfw++;
    }
    bool has_dir = nfw > 0 && !css_color_parse(fw[0], rgba_probe);
    if (nfw > 0 && has_dir) {
        /* (a color with a position first, as "red 10%": still a stop) */
        char *e;
        strtod(fw[0], &e);
        if (e != fw[0] && kind != 2 && kind != 1 && !strstr(fw[0], "deg") && !strstr(fw[0], "turn") && !strstr(fw[0], "rad")) has_dir = false;
    }
    const char *stops = has_dir ? (*p == ',' ? p + 1 : p) : args;
    double cx = w / 2.0, cy = h / 2.0;
    /* linear */
    double dx = 0.0, dy = 1.0, len = h;
    /* radial */
    double rx = 0.0, ry = 0.0;
    bool circle = false;
    /* conic */
    double from = 0.0;
    if (kind == 0) {
        double ang = 180.0;
        /* (the direction: after an interpolation method when that comes first, "in <space> [<hue> hue]") */
        int d0 = 0;
        if (nfw > 0 && !strcasecmp(fw[0], "in")) d0 = nfw > 3 && !strcasecmp(fw[3], "hue") ? 4 : 2;
        if (has_dir && d0 < nfw) {
            if (!strcasecmp(fw[d0], "to")) {
                int sx = 0, sy = 0;
                for (int k = d0 + 1; k < nfw; k++) {
                    if (!strcasecmp(fw[k], "left")) sx = -1; else if (!strcasecmp(fw[k], "right")) sx = 1;
                    else if (!strcasecmp(fw[k], "top")) sy = -1; else if (!strcasecmp(fw[k], "bottom")) sy = 1;
                }
                if (sx && sy) {
                    double vx = sx * (double)h, vy = sy * (double)w;
                    ang = atan2(vx, -vy) * 180.0 / 3.14159265358979;
                } else ang = sx > 0 ? 90.0 : sx < 0 ? 270.0 : sy < 0 ? 0.0 : 180.0;
            } else {
                char *e;
                double v = strtod(fw[d0], &e);
                if (!strncasecmp(e, "turn", 4)) v *= 360.0;
                else if (!strncasecmp(e, "grad", 4)) v *= 0.9;
                else if (!strncasecmp(e, "rad", 3)) v *= 180.0 / 3.14159265358979;
                if (e != fw[d0]) ang = v;
            }
        }
        double th = ang * 3.14159265358979 / 180.0;
        dx = sin(th); dy = -cos(th);
        len = fabs(w * dx) + fabs(h * dy);
    } else {
        /* (radial: shape, size, at position; conic: from angle, at position) */
        int at = -1;
        for (int k = 0; k < nfw; k++) if (!strcasecmp(fw[k], "at")) at = k;
        if (has_dir && at >= 0 && at + 1 < nfw) {
            bool ok;
            const char *a1 = fw[at + 1], *a2 = at + 2 < nfw ? fw[at + 2] : "center";
            bool swap = !strcasecmp(a1, "top") || !strcasecmp(a1, "bottom") || ((!strcasecmp(a2, "left") || !strcasecmp(a2, "right")));
            if (swap) { const char *t = a1; a1 = a2; a2 = t; }
            cx = grad_pos_val(a1, w, &ok);
            cy = grad_pos_val(a2, h, &ok);
        }
        int lim = at >= 0 ? at : nfw;
        if (kind == 2) {
            for (int k = 0; k + 1 < lim; k++)
                if (!strcasecmp(fw[k], "from")) {
                    char *e;
                    double v = strtod(fw[k + 1], &e);
                    if (!strncasecmp(e, "turn", 4)) v *= 360.0;
                    else if (!strncasecmp(e, "rad", 3)) v *= 180.0 / 3.14159265358979;
                    from = v;
                }
            len = 360.0;
        } else {
            int sizek = 3;   /* (farthest-corner) */
            double l1 = -1.0, l2 = -1.0;
            bool ell_said = false;
            for (int k = 0; k < (has_dir ? lim : 0); k++) {
                if (!strcasecmp(fw[k], "circle")) circle = true;
                else if (!strcasecmp(fw[k], "ellipse")) ell_said = true;
                else if (!strcasecmp(fw[k], "closest-side")) sizek = 0;
                else if (!strcasecmp(fw[k], "farthest-side")) sizek = 2;
                else if (!strcasecmp(fw[k], "closest-corner")) sizek = 1;
                else if (!strcasecmp(fw[k], "farthest-corner")) sizek = 3;
                else {
                    char *e;
                    double v = strtod(fw[k], &e);
                    if (e != fw[k]) {
                        double base = l1 < 0.0 ? w : h;
                        if (*e == '%') v = v / 100.0 * base;
                        if (l1 < 0.0) l1 = v; else l2 = v;
                        sizek = -1;
                    }
                }
            }
            if (sizek == -1 && l2 < 0.0 && !ell_said) circle = true;
            double sl = fmin(fabs(cx), fabs(w - cx)), sr = fmax(fabs(cx), fabs(w - cx));
            double st2 = fmin(fabs(cy), fabs(h - cy)), sb = fmax(fabs(cy), fabs(h - cy));
            if (sizek == -1) { rx = l1; ry = l2 >= 0.0 ? l2 : l1; }
            else if (circle) {
                if (sizek == 0) rx = fmin(sl, st2);
                else if (sizek == 2) rx = fmax(sr, sb);
                else if (sizek == 1) rx = sqrt(sl * sl + st2 * st2);
                else rx = sqrt(sr * sr + sb * sb);
                ry = rx;
            } else {
                double ax = sizek <= 1 ? sl : sr, ay = sizek <= 1 ? st2 : sb;
                if (sizek == 0 || sizek == 2) { rx = ax; ry = ay; }
                else { rx = ax * 1.41421356; ry = ay * 1.41421356; }
            }
            if (rx <= 0.0) rx = 1e-6;
            if (ry <= 0.0) ry = 1e-6;
            len = rx;
        }
    }
    GradStop st[64];
    int n = grad_parse_stops(stops, len, kind == 2, st, 64);
    if (!n) return NULL;
    /* (an interpolation method, "in <space> [<hue> hue]": each segment's
     * colors by color-mix, 64 steps) */
    char method[96] = "";
    for (int k = 0; k + 1 < nfw && has_dir; k++)
        if (!strcasecmp(fw[k], "in")) {
            size_t ml = 0;
            ml += (size_t)snprintf(method + ml, sizeof method - ml, "in %s", fw[k + 1]);
            if (k + 3 < nfw && !strcasecmp(fw[k + 3], "hue")) snprintf(method + ml, sizeof method - ml, " %s hue", fw[k + 2]);
            break;
        }
    /* (no method: oklab when a stop is in a color syntax past the legacy ones,
     * CSS Images 4; missing components, none, through color-mix even in sRGB) */
    bool modern = false, has_none = false;
    for (int i = 0; i < n; i++) {
        const char *tx = st[i].txt;
        while (*tx == ' ') tx++;
        if (!strncasecmp(tx, "color(", 6) || !strncasecmp(tx, "lab(", 4) || !strncasecmp(tx, "lch(", 4) ||
            !strncasecmp(tx, "oklab(", 6) || !strncasecmp(tx, "oklch(", 6)) modern = true;
        if (strcasestr_dl(tx, "none")) { has_none = true; if (strchr(tx, '(')) modern = true; }   /* (none: only in the modern syntax) */
    }
    if (!method[0] && modern) snprintf(method, sizeof method, "in oklab");
    enum { LUTN = 1024 };
    bool use_lut = method[0] && n <= 64 && (strcasecmp(method, "in srgb") || has_none);   /* (srgb-linear too) */
    /* (on the heap for the call: as a static __thread table, 2 MB, it was in every thread's TLS block, ~40
     * threads' worth of committed memory in a tab, ~115 MB) */
    double (*lut)[LUTN + 1][4] = NULL;
    if (use_lut && !(lut = (double (*)[LUTN + 1][4])malloc(sizeof(*lut) * (size_t)(n > 1 ? (n - 1 < 63 ? n - 1 : 63) : 1))))
        use_lut = false;
    if (use_lut)
        for (int i = 1; i < n && i <= 63; i++)
            for (int k = 0; k <= LUTN; k++) {
                char expr[320];
                double f = (double)k / LUTN, r4[4];
                snprintf(expr, sizeof expr, "color-mix(%s, %s %.4f%%, %s)", method, st[i - 1].txt, (1.0 - f) * 100.0, st[i].txt);
                if (css_color_parse(expr, r4)) {
                    lut[i - 1][k][0] = r4[0] / 255.0 * r4[3]; lut[i - 1][k][1] = r4[1] / 255.0 * r4[3];
                    lut[i - 1][k][2] = r4[2] / 255.0 * r4[3]; lut[i - 1][k][3] = r4[3];
                } else {
                    for (int q = 0; q < 4; q++) lut[i - 1][k][q] = st[i - 1].c[q] + (st[i].c[q] - st[i - 1].c[q]) * f;
                }
            }
    if (t_grad_fx) {
        GradFx *G = t_grad_fx;
        int lutn = LUTN, nseg = n - 1 < 63 ? n - 1 : 63;
        G->ntab = n * 5 + (use_lut ? nseg * (lutn + 1) * 4 : 0);
        G->tab = (float *)malloc((size_t)G->ntab * sizeof(float));
        if (!G->tab) { free(lut); return NULL; }
        for (int i = 0; i < n; i++) {
            G->tab[i * 5] = (float)st[i].pos;
            for (int q = 0; q < 4; q++) G->tab[i * 5 + 1 + q] = (float)st[i].c[q];
        }
        if (use_lut)
            for (int i = 0; i < nseg; i++)
                for (int k = 0; k <= lutn; k++)
                    for (int q = 0; q < 4; q++) G->tab[n * 5 + (i * (lutn + 1) + k) * 4 + q] = (float)lut[i][k][q];
        TgFxOp *o = &G->op;
        memset(o, 0, sizeof *o);
        o->op = TG_FX_GRADIENT;
        o->in1 = o->in2 = TG_FX_IN_NONE;
        o->tab_off = 0;
        o->tab_n = (uint32_t)G->ntab;
        o->sub[2] = (float)w; o->sub[3] = (float)h;
        float pp[13] = { (float)kind, rep ? 1.0f : 0.0f, (float)n, use_lut ? 1.0f : 0.0f, (float)lutn, (float)cx, (float)cy, (float)dx, (float)dy,
                         (float)len, (float)rx, (float)ry, (float)from };
        memcpy(o->p, pp, sizeof pp);
        G->ok = true;
    }
    free(lut);
    return NULL;
}

static bool grad_put_gpu(const char *g, int w, int h, const char *key);
/* (gradient g as an image of w x h in the image cache, drawn by the GPU: its key) */
static bool grad_image_key(const char *g, int w, int h, char *key, size_t kn)
{
    uint64_t hs = 1469598103934665603ull;
    for (const char *q = g; *q; q++) { hs ^= (unsigned char)*q; hs *= 1099511628211ull; }
    /* (the units its stops may be in: the viewport's, the container's, rem) */
    snprintf(key, kn, "cyber-grad:%016llx:%dx%d:%g:%g:%g:%g:%g:%g:%g:%g:%d", (unsigned long long)hs, w, h, t_grad_em, t_grad_rem, t_grad_vw, t_grad_vh, t_grad_cw, t_grad_ch, t_grad_lh, t_grad_rlh, g_css_ld_dark);
    if (image_cache_status(g_image_cache, key) == 1) return true;
    return grad_put_gpu(g, w, h, key);
}
/* (gradient g drawn by the GPU at w x h, into the cache under key: its op, over a pixel of nothing as the program's source) */
static bool grad_put_gpu(const char *g, int w, int h, const char *key)
{
    {
        GradFx G;
        memset(&G, 0, sizeof G);
        t_grad_fx = &G;
        grad_raster(g, w, h);
        t_grad_fx = NULL;
        if (!G.ok) { free(G.tab); return false; }
        static const uint8_t none[4] = { 0, 0, 0, 0 };
        int src = image_cache_status(g_image_cache, "cyber-1px") == 1 ? image_cache_request(g_image_cache, "cyber-1px", 1, 1)
                                                                       : image_cache_put_rgba(g_image_cache, "cyber-1px", 1, 1, none);
        size_t len = sizeof(TgFx) + sizeof(TgFxOp) + (size_t)G.ntab * sizeof(float);
        uint8_t *blob = src >= 0 ? (uint8_t *)malloc(len) : NULL;
        bool ok = false;
        if (blob) {
            TgFx f = { (uint32_t)src, 1, (uint32_t)G.ntab, TG_FX_STRAIGHT | (G.op.p[3] >= 0.5f ? TG_FX_TIES_UP : 0u) };
            memcpy(blob, &f, sizeof f);
            memcpy(blob + sizeof f, &G.op, sizeof G.op);
            memcpy(blob + sizeof f + sizeof G.op, G.tab, (size_t)G.ntab * sizeof(float));
            ok = image_cache_put_fx(g_image_cache, key, w, h, blob, len) >= 0;
            free(blob);
        }
        free(G.tab);
        return ok;
    }
}

/* (a CSS gradient rastered w x h into the image cache: its key (a canvas gradient in another color space)) */
bool display_list_gradient_image(const char *css, int w, int h, char *key, size_t kn)
{
    if (!g_image_cache || !css || w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    return grad_image_key(css, w, h, key, kn);   /* (a canvas reads its pixels back from the GPU, image_cache_get) */
}

static void on_async_image_loaded(const char *url, void *user_data);

/* ---- reference filters ---- */
/* (a filter run on the CPU: with a url(), or a blur on a box that isn't huge, no transforms about) */
/* (CYBER_CPU_LAYERS=0: blur and masks on the GPU path only, to compare) */
static bool dl_cpu_layers_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_CPU_LAYERS"); on = !(e && e[0] == '0'); }
    return on != 0;
}
/* (the filter as the CPU path reads it: as written, else for a zoomed box its functions from the zoomed values) */
static const char *dl_filt_text(const LayoutBox *box, char *buf, size_t cap)
{
    const LayoutStyle *s = box->s;
    bool math_ = s->filt_text && (strstr(s->filt_text, "calc(") || strstr(s->filt_text, "min(") || strstr(s->filt_text, "max(") || strstr(s->filt_text, "clamp("));
    if (s->filt_url || !s->filt_n || (!math_ && (!(s->zoom > 0.0f) || fabsf(s->zoom - 1.0f) < 1e-4f))) return s->filt_text;
    static const char *const fn[] = { "", "grayscale", "sepia", "saturate", "hue-rotate", "invert", "opacity", "brightness", "contrast", "blur", "drop-shadow" };
    size_t o = 0;
    buf[0] = 0;
    for (int k = 0; k < s->filt_n && k < 8 && o + 96 < cap; k++) {
        int t = s->filt_t[k];
        if (t < 1 || t > 10) return s->filt_text;
        if (t == 10) {
            if (s->filt_ds[6] < 0.0f) o += (size_t)snprintf(buf + o, cap - o, "%sdrop-shadow(%gpx %gpx %gpx) ", "", s->filt_ds[0], s->filt_ds[1], s->filt_ds[2]);
            else o += (size_t)snprintf(buf + o, cap - o, "drop-shadow(%gpx %gpx %gpx rgba(%d,%d,%d,%g)) ", s->filt_ds[0], s->filt_ds[1], s->filt_ds[2],
                                       (int)lround(s->filt_ds[3] * 255.0f), (int)lround(s->filt_ds[4] * 255.0f), (int)lround(s->filt_ds[5] * 255.0f), s->filt_ds[6]);
        }
        else if (t == 9) o += (size_t)snprintf(buf + o, cap - o, "blur(%gpx) ", s->filt_v[k]);
        else if (t == 4) o += (size_t)snprintf(buf + o, cap - o, "hue-rotate(%gdeg) ", s->filt_v[k]);
        else o += (size_t)snprintf(buf + o, cap - o, "%s(%g) ", fn[t], s->filt_v[k]);
    }
    return buf[0] ? buf : s->filt_text;
}
static bool dl_box_filter_cpu(const LayoutBox *box, bool any_tf)
{
    if (!dl_cpu_layers_on() && !box->s->filt_url) return false;
    if (box->s->filt_url) return box->s->filt_text != NULL;
    if (any_tf || !box->s->filt_n || !box->s->filt_text || box->width * box->height > 1000000.0) return false;
    for (int k = 0; k < box->s->filt_n && k < 8; k++)
        if (box->s->filt_t[k] == 9 || (box->s->filt_t[k] == 10 && box->s->filt_ds[2] > 0.0f)) return true;
    return false;
}
/* (a GPU filter that moves or spreads what it holds: a drop-shadow, a blur; its output clipped, not what goes in) */
static bool dl_box_filter_moves_gpu(const LayoutBox *box, bool any_tf)
{
    if (!box->s->filt_n || dl_box_filter_cpu(box, any_tf)) return false;
    for (int k = 0; k < box->s->filt_n && k < 8; k++)
        if (box->s->filt_t[k] == 9 || box->s->filt_t[k] == 10) return true;
    return false;
}
/* (what clips a CPU filtered box's output, per box; its subtree painted free of that) */
static __thread float (*t_flt_clip)[4];
/* What stays put on the screen when the viewport scrolls (a fixed box, a
 * sticky one stuck to the viewport, and their subtrees): t_vfix by box, while
 * a list is built; their commands marked (DisplayListCmd.fix), so a browser's
 * tab can draw them as a layer of their own that a compositor scrolling ahead
 * of the next frame keeps in place. */
static __thread unsigned char *t_vfix;
/* (by box: the sticky group its commands go to, comp's number; 0 none) */
static __thread unsigned char *t_stk;

/* Commands [from, count) of a box that stays put, marked (under a transform,
 * its own space: not marked, the compositor moves them with the rest until
 * the next frame). */
/* Commands [from, count) of box b: the layer of the compositor's animation
 * it is in, if any (its own, or its nearest ancestor's). */
/* (by box, this build: its layer + 1, 0 none, 0xff not yet known; each box's
 * found once, from its parent's, not by a walk of its ancestors for each) */
static __thread unsigned char *t_comp;
static __thread int t_comp_n;
static __thread const LayoutContext *t_comp_ctx;

static int dl_comp_of(const LayoutContext *ctx, int b)
{
    if (!t_comp || ctx != t_comp_ctx || b < 0 || b >= t_comp_n) {
        int k = 0;
        for (int p = b, d = 0; p >= 0 && d < 512 && !k; p = ctx->tree.nodes[p].parent_idx, d++) k = css_layout_comp_of_box(ctx, p);
        return k;
    }
    int chain[512], m = 0, k = 0, p;
    for (p = b; p >= 0 && p < t_comp_n && t_comp[p] == 0xff && m < 512; p = ctx->tree.nodes[p].parent_idx) chain[m++] = p;
    if (p >= 0 && p < t_comp_n && t_comp[p] != 0xff) k = t_comp[p];
    while (m > 0) {
        int q = chain[--m];
        if (!k) k = css_layout_comp_of_box(ctx, q);
        t_comp[q] = (unsigned char)k;
    }
    return k;
}

/* (the same for the slots: by box, its slot + 1, 0 none, 0xff not yet known) */
static __thread unsigned char *t_slot;
static __thread int t_slot_n;
static void dl_slot_note(const LayoutContext *ctx, DisplayList *dl, int from, int b)
{
    if (!t_slot || b < 0 || b >= t_slot_n) return;
    int chain[512], m = 0, k = 0, p;
    for (p = b; p >= 0 && p < t_slot_n && t_slot[p] == 0xff && m < 512; p = ctx->tree.nodes[p].parent_idx) chain[m++] = p;
    if (p >= 0 && p < t_slot_n && t_slot[p] != 0xff) k = t_slot[p];
    while (m > 0) {
        int q = chain[--m];
        if (!k) {
            /* (its parent's slot is known, 0: only what is between their DOM nodes looked at) */
            int pq = ctx->tree.nodes[q].parent_idx;
            int stop = pq >= 0 && pq < t_slot_n && t_slot[pq] != 0xff ? ctx->tree.nodes[pq].dom_node_idx : -1;
            extern int css_layout_slot_of_box_upto(const LayoutContext *ctx, int idx, int stop_di);
            k = css_layout_slot_of_box_upto(ctx, q, stop);
        }
        t_slot[q] = (unsigned char)k;
    }
    if (!k) return;
    for (int q = from; q < dl->count; q++) dl->cmds[q].slot = (unsigned char)k;
}

static void dl_comp_note(const LayoutContext *ctx, DisplayList *dl, int from, int b)
{
    dl_slot_note(ctx, dl, from, b);
    const LayoutCompAnim *ca;
    if (!css_layout_comp_anims(ctx, &ca)) return;
    int k = dl_comp_of(ctx, b);
    if (!k) return;
    for (int q = from; q < dl->count; q++) dl->cmds[q].comp = (unsigned char)k;
}

/* (transformed or not: the layer is drawn with its transforms, and only
 * moved as a whole) */
static void dl_stk_note(DisplayList *dl, int from, const float *xf, unsigned char k)
{
    (void)xf;
    for (int q = from; q < dl->count; q++)
        if (!dl->cmds[q].comp) dl->cmds[q].comp = k;
}

/* (a viewport-fixed box's commands to the fixed layer, transformed or not: the layer
 * moves its transforms as it moves the rest (shift_frame).  Left on the page's layer,
 * one drawn under its fixed ancestors' backgrounds: X's scaled Google button) */
static void dl_fix_note(DisplayList *dl, int from, const float *xf)
{
    (void)xf;
    for (int k = from; k < dl->count; k++) dl->cmds[k].fix = 1;
}

/* (image-rendering: pixelated or crisp-edges: a box's images [from, count) scaled by
 * whole texels; red, which an image doesn't use, says so to the rasterizers) */
static void dl_mark_pixelated(DisplayList *dl, int from, bool all)
{
    /* (and an SVG image: rasterized for the size it is drawn at, so smoothing would only blur its edges) */
    for (int k = from; k < dl->count; k++)
        if (dl->cmds[k].type == DL_IMAGE && (all || image_cache_is_vector(g_image_cache, dl->cmds[k].u.image.image_handle))) dl->cmds[k].r = 1.0f;
}

static bool dl_abs_cb(const LayoutContext *ctx, int p);
/* Whether sticky box a sticks to the viewport (no scroller nearer, and not
 * in a fixed box), as dl_sticky_shift finds its scroller. */
static bool dl_sticky_on_viewport(LayoutContext *ctx, int a)
{
    bool esc = false;
    for (int p = ctx->tree.nodes[a].parent_idx; p >= 0; p = ctx->tree.nodes[p].parent_idx) {
        if (ctx->boxes[p].s->position == CSS_POSITION_FIXED) return false;
        if (esc) {
            if (ctx->boxes[p].s->position == CSS_POSITION_STATIC && !dl_abs_cb(ctx, p)) continue;
            esc = false;
        }
        bool abs_ = ctx->boxes[p].s->position == CSS_POSITION_ABSOLUTE;
        if (!ctx->boxes[p].s->overflow || ctx->boxes[p].s->overflow_clip) { esc = abs_; continue; }
        HtmlNode *pn = ctx->doc ? css_layout_box_node(ctx, p) : NULL;
        return pn && pn->type == HTML_NODE_ELEMENT && pn->tag_name &&
               (!strcasecmp(pn->tag_name, "html") || !strcasecmp(pn->tag_name, "body"));
    }
    return true;
}
typedef struct { LayoutContext *ctx; const char *want; char *buf; size_t bufn; bool got; } DlFltCasc;
static const char *node_attribute_value(HtmlNode *node, const char *name);
static void dl_flt_casc(void *ud, const char *prop, const char *value, bool important)
{
    DlFltCasc *c = (DlFltCasc *)ud;
    (void)important;
    if (!strcasecmp(prop, c->want)) { snprintf(c->buf, c->bufn, "%s", value); c->got = true; }
}
static const char *dl_flt_prop(void *ud, HtmlNode *n, const char *name, char *buf, size_t bufn)
{
    LayoutContext *ctx = (LayoutContext *)ud;
    const char *v = node_attribute_value(n, name);
    /* (a presentation attribute may go by style: its declarations, then the sheets') */
    if (!strcmp(name, "flood-color") || !strcmp(name, "flood-opacity") || !strcmp(name, "lighting-color") || !strcmp(name, "color-interpolation-filters")) {
        const char *st = node_attribute_value(n, "style");
        size_t nl = strlen(name);
        for (const char *q = st; q && (q = strcasestr_dl(q, name)) != NULL; q += nl) {
            const char *r = q + nl;
            while (*r == ' ') r++;
            if (*r != ':') continue;
            r++;
            while (*r == ' ') r++;
            size_t l = strcspn(r, ";");
            while (l > 0 && r[l - 1] == ' ') l--;
            if (l >= bufn) l = bufn - 1;
            memcpy(buf, r, l);
            buf[l] = 0;
            return buf;
        }
        if (ctx && ctx->doc && !svg_filter_in_ext) {
            DlFltCasc c = { ctx, name, buf, bufn, false };
            int di = po_array_index_from_payload(&ctx->doc->array, n);
            if (di >= 0) css_layout_dom_cascade(ctx, di, -1, dl_flt_casc, &c);
            if (c.got) return buf;
            /* (color-interpolation-filters inherits: an ancestor's, the <svg>'s say) */
            if (!v && di >= 0 && !strcmp(name, "color-interpolation-filters")) {
                int p = n->array_node.parent;
                if (p >= 0) {
                    HtmlNode *pn = (HtmlNode *)po_array_payload(&ctx->doc->array, p);
                    if (pn && pn->type == HTML_NODE_ELEMENT) return dl_flt_prop(ud, pn, name, buf, bufn);
                }
            }
        }
    }
    return v;
}
static bool dl_flt_color(void *ud, const char *text, double *rgba) { (void)ud; return css_layout_parse_color_text(text, rgba); }
static char* dl_resolve_url(const char *base_url, const char *href);
static __thread bool t_flt_img_pend;
/* (filter: url(file.svg#id): that document, fetched as an image is, then parsed; kept for the next) */
static __thread char *t_flt_ext_url;
static __thread HtmlDocument *t_flt_ext_doc;
int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char *output, int is224);
/* (the origin of an absolute URL: scheme://host[:port], into o) */
static void dl_url_origin(const char *u, char *o, size_t cap)
{
    const char *s = strstr(u ? u : "", "://");
    if (!s) { snprintf(o, cap, "%s", u ? u : ""); return; }
    const char *e = s + 3;
    while (*e && *e != '/' && *e != '?' && *e != '#') e++;
    snprintf(o, cap, "%.*s", (int)(e - u), u);
}
/* (url() modifiers: cross-origin() needs the response's CORS headers to allow it, integrity() its digest) */
static bool dl_url_mods_ok(const LayoutContext *fc, const char *key, const char *mods, const uint8_t *by, size_t nb)
{
    if (!mods || !*mods) return true;
    const char *co = strstr(mods, "cross-origin(");
    if (co) {
        bool cred = !strncmp(co + 13, "use-credentials", 15);
        char d[512], r[512], acao[512];
        bool acac = false;
        dl_url_origin(fc ? fc->base_url : "", d, sizeof d);
        dl_url_origin(key, r, sizeof r);
        if (strcmp(d, r)) {
            if (!image_cache_cors(g_image_cache, key, acao, sizeof acao, &acac)) return false;
            if (cred ? !(acac && !strcmp(acao, d)) : !(!strcmp(acao, "*") || !strcmp(acao, d))) return false;
        }
    }
    const char *in = strstr(mods, "integrity(");
    if (in) {
        const char *q = in + 10;
        while (*q == ' ' || *q == '"' || *q == '\'') q++;
        if (strncmp(q, "sha256-", 7)) return true;   /* (another algorithm: not checked) */
        q += 7;
        unsigned char h[32];
        if (mbedtls_sha256(by, nb, h, 0) != 0) return false;
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        char enc[48];
        int o = 0;
        for (int i = 0; i < 32; i += 3) {
            uint32_t v = (uint32_t)h[i] << 16 | (i + 1 < 32 ? (uint32_t)h[i + 1] << 8 : 0) | (i + 2 < 32 ? h[i + 2] : 0);
            enc[o++] = b64[v >> 18 & 63]; enc[o++] = b64[v >> 12 & 63];
            enc[o++] = i + 1 < 32 ? b64[v >> 6 & 63] : '=';
            enc[o++] = i + 2 < 32 ? b64[v & 63] : '=';
        }
        enc[o] = 0;
        if (strncmp(q, enc, (size_t)o)) return false;
    }
    return true;
}
static HtmlDocument *dl_flt_ext_doc(void *ud, const char *url, const char *mods)
{
    const LayoutContext *fc = (const LayoutContext *)ud;
    if (!g_image_cache || !url || !url[0]) return NULL;
    char *abs = dl_resolve_url(fc ? fc->base_url : NULL, url);
    const char *key = abs ? abs : url;
    {
        const uint8_t *by0 = NULL;
        size_t nb0 = 0;
        if (mods && *mods && image_cache_bytes(g_image_cache, key, &by0, &nb0) && !dl_url_mods_ok(fc, key, mods, by0, nb0)) { free(abs); return NULL; }
    }
    if (!t_flt_ext_url || strcmp(t_flt_ext_url, key)) {
        const uint8_t *by = NULL;
        size_t nb = 0;
        if (!image_cache_bytes(g_image_cache, key, &by, &nb)) {
            image_cache_request(g_image_cache, key, 0, 0);
            t_flt_img_pend = true;
            free(abs);
            return NULL;
        }
        if (t_flt_ext_doc) html_document_free(t_flt_ext_doc);
        free(t_flt_ext_url);
        t_flt_ext_doc = html_parse((const char *)by, nb);
        t_flt_ext_url = strdup(key);
    }
    free(abs);
    return t_flt_ext_doc;
}
static int dl_vec_filter(const char *value, const float box[4], int margin, int w, int h, int src);
static int dl_vec_mask(const char *value, const float fb0[4], const float sb0[4], const float vb0[4], const float sp[4], int w0, int h0, int src);
/* (an image an inline SVG draws from, for the GPU's drawing of it: into the cache) */
static int dl_svg_put_image(void *ud, const uint8_t *rgba, int w, int h)
{
    (void)ud;
    if (!g_image_cache) return -1;
    uint64_t hs = 1469598103934665603ull;
    size_t n = (size_t)w * h * 4;
    for (size_t i = 0; i < n; i++) { hs ^= rgba[i]; hs *= 1099511628211ull; }
    char key[80];
    snprintf(key, sizeof key, "cyber-svgimg:%016llx:%dx%d", (unsigned long long)hs, w, h);
    return image_cache_put_rgba(g_image_cache, key, w, h, rgba);
}
/* (for the GPU's filters: an feImage's image by its handle) */
static int dl_flt_image_handle(void *ud, const char *href, int *w, int *h)
{
    const LayoutContext *fc = (const LayoutContext *)ud;
    if (!g_image_cache || !href || href[0] == '#') return -1;
    char *abs = dl_resolve_url(fc ? fc->base_url : NULL, href);
    int hd = image_cache_request(g_image_cache, abs ? abs : href, 0, 0);
    free(abs);
    bool got = hd >= 0 && image_cache_ready(g_image_cache, hd, w, h);
    if (!got) { t_flt_img_pend = true; return -1; }
    return hd;
}
/* (and an element, drawn as an image of the cache's) */
static char *dl_flt_element_svg(void *ud, const char *id, int w, int h, size_t *n);
static int dl_svg_put_image(void *ud, const uint8_t *rgba, int w, int h);
static int dl_flt_element_handle(void *ud, const char *id, int w, int h)
{
    /* (drawn by the GPU: the element's svg recorded, kept by what it is) */
    size_t n = 0;
    char *s = dl_flt_element_svg(ud, id, w, h, &n);
    if (!s) return -1;
    uint64_t hs = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { hs ^= (unsigned char)s[i]; hs *= 1099511628211ull; }
    char key[80];
    snprintf(key, sizeof key, "cyber-fimg:%016llx:%dx%d", (unsigned long long)hs, w, h);
    int hd = -1;
    if (image_cache_status(g_image_cache, key) == 1) hd = image_cache_request(g_image_cache, key, w, h);
    else {
        uint8_t *vec = NULL;
        size_t vn = 0;
        int pw = 0, ph = 0;
        bool ok = svg_render_vec(s, n, w, h, 0x000000ff, dl_svg_put_image, NULL, &vec, &vn, &pw, &ph) && pw == w && ph == h;
        hd = ok ? image_cache_put_vec(g_image_cache, key, w, h, vec, vn) : -1;
        free(vec);
    }
    free(s);
    return hd;
}
static __thread LayoutContext *t_flt_ctx;
static __thread double t_flt_color[4];
static __thread bool t_svg_noexif;   /* (the svg being drawn: image-orientation none) */
/* (an svg <image> of a URL: the image cache's image, by its handle, drawn as it is by the GPU) */
static int dl_svg_image_hook(const char *href, int len, int *w, int *h)
{
    char u[2048];
    if (len <= 0 || len >= (int)sizeof u || !g_image_cache) return -1;
    memcpy(u, href, (size_t)len);
    u[len] = 0;
    if (u[0] == '#') return -1;
    const char *base = t_flt_ctx ? t_flt_ctx->base_url : NULL;
    /* (image-orientation: none on the svg: its pixels as stored) */
    char *abs = t_svg_noexif ? display_list_noexif(dl_resolve_url(base, u), base) : dl_resolve_url(base, u);
    int hd = image_cache_request(g_image_cache, abs ? abs : u, 0, 0);
    free(abs);
    if (hd < 0 || !image_cache_ready(g_image_cache, hd, w, h)) { t_flt_img_pend = true; return -1; }
    return hd;
}
/* The commands since `from` (the box and its subtree) become an image of them filtered. */
static int mc_owner(const LayoutContext *ctx, int i, int *child);
/* (background-clip: text with a gradient or an image: the glyph runs of transparent text under it, by command range) */
static __thread int t_ctm_s[256], t_ctm_e[256], t_ctm_o[256], t_ctm_n;
/* (each background painted at [P, E) shown only through its box's marked glyphs, which go) */
static void dl_clip_text_all(LayoutContext *ctx, DisplayList *dl, const int *Ps, const int *Es, const int *boxes, int n)
{
    int VW = (int)ctx->viewport_width, VH = (int)ctx->viewport_height;
    if (n <= 0 || !g_image_cache || VW < 1 || VH < 1 || VW > 8192 || VH > 8192) { t_ctm_n = 0; return; }
    int *img = (int *)malloc((size_t)n * sizeof(int)), *ix = (int *)malloc((size_t)n * 4 * sizeof(int));
    DisplayListCmd *glyphs = (DisplayListCmd *)malloc((size_t)(dl->count + 1) * sizeof(DisplayListCmd));
    if (!img || !ix || !glyphs) { free(img); free(ix); free(glyphs); t_ctm_n = 0; return; }
    for (int e = 0; e < n; e++) {
        img[e] = -1;
        int P = Ps[e], E = Es[e];
        if (P < 0 || E <= P || E > dl->count) continue;
        int ng = 0;
        for (int q = 0; q < t_ctm_n; q++) {
            if (t_ctm_o[q] != boxes[e]) continue;
            for (int k = t_ctm_s[q]; k < t_ctm_e[q] && k < dl->count; k++) if (k >= E && dl->cmds[k].type != DL_XFORM) glyphs[ng++] = dl->cmds[k];
        }
        double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
        for (int k = P; k < E; k++) {
            const DisplayListCmd *c = &dl->cmds[k];
            if (c->type == DL_XFORM || c->type == DL_MASK_BEGIN || c->type == DL_MASK_END || c->w <= 0.0f || c->h <= 0.0f) continue;
            if (c->x < x0) x0 = c->x;
            if (c->y < y0) y0 = c->y;
            if (c->x + c->w > x1) x1 = c->x + c->w;
            if (c->y + c->h > y1) y1 = c->y + c->h;
        }
        int ax = (int)floor(x0 < 0 ? 0 : x0), ay = (int)floor(y0 < 0 ? 0 : y0);
        int bx = (int)ceil(x1 > VW ? VW : x1), by = (int)ceil(y1 > VH ? VH : y1);
        int W = bx - ax, H = by - ay;
        if (W <= 0 || H <= 0 || ng <= 0) continue;
        uint64_t hs = 1469598103934665603ull;
        const unsigned char *hp = (const unsigned char *)(dl->cmds + P);
        for (size_t q = 0; q < (size_t)(E - P) * sizeof(DisplayListCmd); q++) { hs ^= hp[q]; hs *= 1099511628211ull; }
        hp = (const unsigned char *)glyphs;
        for (size_t q = 0; q < (size_t)ng * sizeof(DisplayListCmd); q++) { hs ^= hp[q]; hs *= 1099511628211ull; }
        char key[64];
        snprintf(key, sizeof key, "cyber-ctext:%016llx:%dx%d", (unsigned long long)hs, W, H);
        /* (the glyphs, as an image the GPU draws: their coverage is its alpha,
         * through which the backgrounds show, a mask over them) */
        if (image_cache_status(g_image_cache, key) != 1) {
            DisplayList sub;
            memset(&sub, 0, sizeof(sub));
            sub.cmds = (DisplayListCmd *)malloc((size_t)ng * sizeof(DisplayListCmd));
            if (sub.cmds) {
                for (int q = 0; q < ng; q++) {
                    sub.cmds[q] = glyphs[q];
                    sub.cmds[q].x -= (float)ax;
                    sub.cmds[q].y -= (float)ay;
                }
                sub.count = sub.capacity = ng;
                image_cache_put_dl(g_image_cache, key, W, H, &sub);
                free(sub.cmds);
            }
        }
        img[e] = image_cache_request(g_image_cache, key, W, H);
        ix[e * 4] = ax; ix[e * 4 + 1] = ay; ix[e * 4 + 2] = W; ix[e * 4 + 3] = H;
    }
    /* (the list again: each background's range inside its mask, the marked glyphs gone) */
    int N0 = dl->count, w = 0;
    DisplayListCmd *out = (DisplayListCmd *)malloc(((size_t)N0 + 2 * (size_t)n + 1) * sizeof(DisplayListCmd));
    if (!out) { t_ctm_n = 0; free(img); free(ix); free(glyphs); return; }
    int *mi = (int *)malloc((size_t)n * sizeof(int));
    for (int e = 0; mi && e < n; e++) {
        mi[e] = -1;
        if (img[e] < 0) continue;
        DisplayMask m;
        memset(&m, 0, sizeof(m));
        m.kind = 1;
        m.x = m.ix = (float)ix[e * 4]; m.y = m.iy = (float)ix[e * 4 + 1];
        m.w = m.iw = (float)ix[e * 4 + 2]; m.h = m.ih = (float)ix[e * 4 + 3];
        m.image_handle = img[e];
        m.nstops = 1;
        m.stop_alpha[0] = 1.0f;
        mi[e] = dl_add_mask(dl, &m);
    }
    for (int k = 0; k < N0; k++) {
        bool drop = false;
        for (int e = 0; mi && e < n; e++) {
            if (mi[e] < 0 || k != Ps[e]) continue;
            DisplayListCmd *c = &out[w++];
            memset(c, 0, sizeof(*c));
            c->type = DL_MASK_BEGIN;
            c->x = (float)ix[e * 4]; c->y = (float)ix[e * 4 + 1]; c->w = (float)ix[e * 4 + 2]; c->h = (float)ix[e * 4 + 3];
            c->a = 1.0f;
            c->u.mask_index = mi[e];
        }
        for (int q = 0; q < t_ctm_n && !drop; q++) {
            bool own = false;
            for (int e = 0; e < n && !own; e++) own = boxes[e] == t_ctm_o[q] && img[e] >= 0;
            drop = own && k >= t_ctm_s[q] && k < t_ctm_e[q] && dl->cmds[k].type != DL_XFORM;
        }
        if (!drop) out[w++] = dl->cmds[k];
        for (int e = n - 1; mi && e >= 0; e--) {
            if (mi[e] < 0 || k != Es[e] - 1) continue;
            DisplayListCmd *c = &out[w++];
            memset(c, 0, sizeof(*c));
            c->type = DL_MASK_END;
            c->x = (float)ix[e * 4]; c->y = (float)ix[e * 4 + 1]; c->w = (float)ix[e * 4 + 2]; c->h = (float)ix[e * 4 + 3];
            c->a = 1.0f;
            c->u.mask_index = mi[e];
        }
    }
    free(dl->cmds);
    dl->cmds = out;
    dl->capacity = N0 + 2 * n + 1;
    dl->count = w;
    t_ctm_n = 0;
    free(mi); free(img); free(ix); free(glyphs);
}
static void dl_ref_filter_end(LayoutContext *ctx, DisplayList *dl, int box_i, int from)
{
    const LayoutBox *box = &ctx->boxes[box_i];
    int W = (int)ctx->viewport_width, H = (int)ctx->viewport_height, ncmd = dl->count - from;
    if (W < 1 || H < 1 || W > 8192 || H > 8192 || from < 0 || ncmd < 0 || !g_image_cache) return;
    /* a key: the commands, the list, the filter elements' attributes, the box */
    uint64_t hs = 1469598103934665603ull;
#define DLF_MIX(ptr, len) do { const unsigned char *hp = (const unsigned char *)(ptr); for (size_t hi = 0; hi < (size_t)(len); hi++) { hs ^= hp[hi]; hs *= 1099511628211ull; } } while (0)
    if (ncmd) DLF_MIX(dl->cmds + from, (size_t)ncmd * sizeof(DisplayListCmd));
    char ztext_[512];
    const char *ftext_ = dl_filt_text(box, ztext_, sizeof ztext_);
    DLF_MIX(ftext_, strlen(ftext_));
    {
        float bx[4] = { (float)box->x, (float)box->y, (float)box->width, (float)box->height };
        DLF_MIX(bx, sizeof bx);
        int stack[64], sp = 0;
        const char *p = box->s->filt_text;
        while (ctx->doc && (p = strstr(p, "url(")) != NULL) {
            p += 4;
            const char *h = strchr(p, '#');
            const char *e = strchr(p, ')');
            if (!h || !e || h > e) continue;
            char id[128];
            size_t l = (size_t)(e - h - 1);
            if (l >= sizeof id) l = sizeof id - 1;
            memcpy(id, h + 1, l);
            id[l] = 0;
            while (l > 0 && (id[l - 1] == '"' || id[l - 1] == '\'' || id[l - 1] == ' ')) id[--l] = 0;
            HtmlNode *f = html_document_get_element_by_id(ctx->doc, id);
            /* (its descendants' attributes) */
            HtmlNode *walk[64];
            int w = 0;
            if (f) walk[w++] = f;
            while (w > 0) {
                HtmlNode *n = walk[--w];
                for (HtmlAttribute *a = n->attributes; a; a = a->next) { DLF_MIX(a->name, strlen(a->name)); DLF_MIX(a->value, strlen(a->value)); }
                for (HtmlNode *k = html_node_first_child(ctx->doc, n); k; k = html_node_next_sibling(ctx->doc, k))
                    if (k->type == HTML_NODE_ELEMENT && w < 64) walk[w++] = k;
            }
        }
        (void)stack; (void)sp;
    }
#undef DLF_MIX
    /* (with a margin past the viewport: a blur draws in what's beyond it) */
    int M = 64;
    if (!box->s->filt_url || strstr(box->s->filt_text, "blur(")) {
        M = 8;
        for (int k = 0; k < box->s->filt_n && k < 8; k++) if (box->s->filt_t[k] == 9) { int q = (int)ceil(box->s->filt_v[k] * 3.0) + 2; if (q > M) M = q; }
        { int q = (int)ceil(box->s->filt_ds[2] * 3.0 + fabs(box->s->filt_ds[0]) + fabs(box->s->filt_ds[1])) + 2; if (q > M) M = q; }
        if (box->s->filt_url && M < 64) M = 64;
    }
    if (M > 512) M = 512;
    /* the area: all of it for a filter element (its regions go anywhere); else what the
     * box and its subtree paint, as far as the filter reaches */
    int ax = -M, ay = -M, WM = W + 2 * M, HM = H + 2 * M;
    /* (in columns: its strip is cut and moved after this, so what shows is not what is in the viewport now) */
    int px0 = 0, py0 = 0, px1 = W, py1 = H;
    { int mch = -1; if (!box->s->filt_url && mc_owner(ctx, box_i, &mch) >= 0) { px0 = py0 = -4096; px1 = W + 4096; py1 = H + 8192; } }
    if (!box->s->filt_url) {
        double x0 = box->x, y0 = box->y, x1 = box->x + box->width, y1 = box->y + box->height;
        for (int k = from; k < dl->count; k++) {
            const DisplayListCmd *c = &dl->cmds[k];
            if (c->type == DL_XFORM || c->type == DL_MASK_BEGIN || c->type == DL_MASK_END || c->w <= 0.0f || c->h <= 0.0f) continue;
            if (c->x < x0) x0 = c->x;
            if (c->y < y0) y0 = c->y;
            if (c->x + c->w > x1) x1 = c->x + c->w;
            if (c->y + c->h > y1) y1 = c->y + c->h;
        }
        int ix0 = (int)floor(x0) - M, iy0 = (int)floor(y0) - M, ix1 = (int)ceil(x1) + M, iy1 = (int)ceil(y1) + M;
        if (ix0 < px0 - M) ix0 = px0 - M;
        if (iy0 < py0 - M) iy0 = py0 - M;
        if (ix1 > px1 + M) ix1 = px1 + M;
        if (iy1 > py1 + M) iy1 = py1 + M;
        if (ix1 <= ix0 || iy1 <= iy0) { dl->count = from; return; }
        ax = ix0; ay = iy0; WM = ix1 - ix0; HM = iy1 - iy0;
    }
    /* (what of it shows) */
    int vx0 = ax > px0 ? ax : px0, vy0 = ay > py0 ? ay : py0, vx1 = ax + WM < px1 ? ax + WM : px1, vy1 = ay + HM < py1 ? ay + HM : py1;
    if (vx1 <= vx0 || vy1 <= vy0) { dl->count = from; return; }
    int VW = vx1 - vx0, VH = vy1 - vy0;
    char key[96];
    snprintf(key, sizeof key, "cyber-filt:%016llx:%d,%d,%dx%d", (unsigned long long)hs, ax, ay, WM, HM);
    if (image_cache_status(g_image_cache, key) != 1) {
        /* what the box and its subtree painted, an image the GPU draws; the
         * filter, ops the GPU runs over it (TG_IMAGE_FX) */
        DisplayListCmd *cmds = (DisplayListCmd *)malloc((size_t)(ncmd + 1) * sizeof(DisplayListCmd));
        DisplayMask *mcopy = dl->mask_count > 0 ? (DisplayMask *)malloc((size_t)dl->mask_count * sizeof(DisplayMask)) : NULL;
        SvgFxProg *P = (SvgFxProg *)malloc(sizeof(SvgFxProg));
        if (cmds && P && (mcopy || !dl->mask_count)) {
            if (ncmd) memcpy(cmds, dl->cmds + from, (size_t)ncmd * sizeof(DisplayListCmd));
            for (int k = 0; k < ncmd; k++) {
                cmds[k].x -= (float)ax; cmds[k].y -= (float)ay;
                if (cmds[k].type == DL_BORDER) { cmds[k].u.border.x -= (float)ax; cmds[k].u.border.y -= (float)ay; }
            }
            if (dl->mask_count) {
                memcpy(mcopy, dl->masks, (size_t)dl->mask_count * sizeof(DisplayMask));
                for (int k = 0; k < dl->mask_count; k++) {
                    mcopy[k].x -= (float)ax; mcopy[k].y -= (float)ay;
                    if (mcopy[k].kind == 1 || mcopy[k].iw > 0.0f) { mcopy[k].ix -= (float)ax; mcopy[k].iy -= (float)ay; }
                    dl_mask_move_clip(&mcopy[k], -(float)ax, -(float)ay);
                }
            }
            DisplayList tmp = *dl;
            tmp.masks = mcopy;
            tmp.cmds = cmds; tmp.count = ncmd; tmp.capacity = ncmd;
            char skey[112];
            snprintf(skey, sizeof skey, "%s:src", key);
            int sh = image_cache_put_dl(g_image_cache, skey, WM, HM, &tmp);
            float bx[4] = { (float)box->x - ax, (float)box->y - ay, (float)box->width, (float)box->height };
            SvgFilterEnv env = { ctx->doc, dl_flt_prop, dl_flt_color, (void *)ctx, { box->s->color_r, box->s->color_g, box->s->color_b, box->s->color_a }, false, dl_flt_ext_doc, { 0, 0 },
                                 dl_flt_image_handle, dl_flt_element_handle };
            t_flt_img_pend = false;
            if (!svg_filter_compile(&env, ftext_, bx, (float)box->s->font_size, WM, HM, P)) {
                /* (one the GPU can't run: what it painted, unfiltered) */
                svg_filter_prog_free(P);
                P->nops = 1;
                P->ops[0].op = TG_FX_COPY;
                P->ops[0].in1 = TG_FX_IN_SOURCE;
                P->ops[0].in2 = TG_FX_IN_NONE;
                P->ops[0].sub[2] = (float)WM;
                P->ops[0].sub[3] = (float)HM;
            }
            if (P->pending || t_flt_img_pend) { size_t kl = strlen(key); if (kl + 3 < sizeof key) memcpy(key + kl, ":p", 3); }   /* (an image yet to come: kept apart) */
            size_t len = sizeof(TgFx) + (size_t)P->nops * sizeof(TgFxOp) + (size_t)P->ntab * sizeof(float);
            uint8_t *blob = sh >= 0 ? (uint8_t *)malloc(len) : NULL;
            if (blob) {
                TgFx f = { (uint32_t)sh, (uint32_t)P->nops, (uint32_t)P->ntab, 0 };
                memcpy(blob, &f, sizeof f);
                memcpy(blob + sizeof f, P->ops, (size_t)P->nops * sizeof(TgFxOp));
                if (P->ntab) memcpy(blob + sizeof f + (size_t)P->nops * sizeof(TgFxOp), P->tab, (size_t)P->ntab * sizeof(float));
                image_cache_put_fx(g_image_cache, key, WM, HM, blob, len);
                free(blob);
            }
            svg_filter_prog_free(P);
        }
        free(cmds); free(mcopy); free(P);
    }
    /* the last transform set in there stays in force for what follows */
    DisplayListCmd lastx;
    bool has_x = false;
    for (int k = from; k < dl->count; k++) if (dl->cmds[k].type == DL_XFORM) { lastx = dl->cmds[k]; has_x = true; }
    dl->count = from;
    int handle = image_cache_request(g_image_cache, key, WM, HM);
    if (handle >= 0) {
        /* (the viewport's part of it) */
        display_list_add_image(dl, (float)vx0, (float)vy0, (float)VW, (float)VH, handle, (float)(vx0 - ax) / WM, (float)(vy0 - ay) / HM,
                               (float)(vx1 - ax) / WM, (float)(vy1 - ay) / HM);
        if (t_flt_clip && t_flt_clip[box_i][2] > t_flt_clip[box_i][0]) dl_clip_range(dl, from, t_flt_clip[box_i]);
    }
    if (has_x && display_list_reserve(dl, 1)) dl->cmds[dl->count++] = lastx;
}

void display_list_set_image_cache(ImageCache *cache)
{
    g_image_cache = cache;
    /* Any image becoming sized (layout) or decoded (paint) re-renders. */
    if (cache) image_cache_set_notify(cache, on_async_image_loaded, NULL);
}

ImageCache *display_list_get_image_cache(void)
{
    return g_image_cache;
}

bool display_list_set_default_font(const char *ttf_path, float size_pixels)
{
    (void)size_pixels;
    return ttf_path && font_registry_set_default_file(ttf_path);
}

struct TextShaper *display_list_get_default_font(void)
{
    return font_registry_slot(font_registry_default_slot());
}

struct TextShaper *display_list_get_font(int slot)
{
    TextShaper *s = font_registry_slot(slot);
    return s ? s : display_list_get_default_font();
}

int display_list_set_font_chain(const char *font_family, int font_weight, int font_italic)
{
    /* (per thread, by the interned list, its weight and style; again when web fonts change) */
    static __thread struct { const char *fam; size_t len; uint32_t fh; int w, it; uint32_t gen; int n; TextShaper *f[6]; } cache[32];
    if (!font_family || !strchr(font_family, ',')) { text_shaper_set_chain(NULL, 0); return 0; }
    uint32_t gen = font_registry_face_generation();
    unsigned h = (unsigned)(((uintptr_t)font_family >> 4) ^ (unsigned)font_weight * 7u ^ (unsigned)font_italic) & 31u;
    /* (the pointer and the text both: a string freed with one page may be another's on the next; the text by its
     * length and hash, all of it: a list longer than the 95 bytes once kept of it never matched, and every run
     * resolved its chain again) */
    size_t flen = 0;
    uint32_t fh = 2166136261u;
    for (const char *c = font_family; *c; c++, flen++) fh = (fh ^ (unsigned char)*c) * 16777619u;
    if (cache[h].fam != font_family || cache[h].len != flen || cache[h].fh != fh || cache[h].w != font_weight ||
        cache[h].it != font_italic || cache[h].gen != gen) {
        int slots[6];
        int n = font_registry_resolve_chain(font_family, font_weight, font_italic != 0, slots, 6);
        cache[h].n = 0;
        for (int k = 0; k < n; k++) {
            TextShaper *f = font_registry_slot(slots[k]);
            if (f) cache[h].f[cache[h].n++] = f;
        }
        cache[h].fam = font_family; cache[h].w = font_weight; cache[h].it = font_italic; cache[h].gen = gen;
        cache[h].len = flen;
        cache[h].fh = fh;
    }
    int n = cache[h].n > 1 ? cache[h].n : 0;   /* (one font: the registry's fallbacks as before) */
    text_shaper_set_chain(cache[h].f, n);
    return n;
}

int display_list_resolve_font_slot(const char *font_family, int font_weight,
                                   int font_italic)
{
    return font_registry_resolve(font_family, font_weight, font_italic != 0);
}

static bool text_is_whitespace(const char *s)
{
    for (; *s; s++) {
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') return false;   /* (not isspace: vertical tab and form feed are shown) */
    }
    return true;
}

static bool node_class_contains_any(HtmlNode *node, const char **needles)
{
    if (!node || node->type != HTML_NODE_ELEMENT || !needles) return false;
    for (HtmlAttribute *a = node->attributes; a; a = a->next) {
        if (strcasecmp(a->name, "class") != 0 || !a->value[0]) continue;
        const char *cls = a->value;
        for (const char **n = needles; *n; n++) {
            if (strstr(cls, *n) != NULL) return true;
        }
    }
    return false;
}

/* True when the node or any ancestor is display:none or visibility:hidden.
 * Emissions that bypass the size filters (text glyphs, <img>, background
 * images) must check this so hidden subtrees (scripts, off-screen menus,
 * head content) do not leak onto the page at the origin. */
/* A box's rectangle on whole pixels, as browsers paint backgrounds and
 * borders: each edge rounded (a 1.33 px wide box is a 1 px line, not 2 px
 * with a faint one), and never less than a pixel when it has any size. */
static void snap_rect(float *x, float *y, float *w, float *h)
{
    float x0 = roundf(*x), y0 = roundf(*y), x1 = roundf(*x + *w), y1 = roundf(*y + *h);
    if (*w > 0.01f && x1 <= x0) x1 = x0 + 1.0f;   /* (less than a hundredth: nothing, as a zero font's text) */
    if (*h > 0.01f && y1 <= y0) y1 = y0 + 1.0f;
    t_snap_by[0] = *x - x0; t_snap_by[1] = *y - y0; t_snap_by[2] = *x + *w - x1; t_snap_by[3] = *y + *h - y1;
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
    t_snap_at[0] = *x; t_snap_at[1] = *y; t_snap_at[2] = *w; t_snap_at[3] = *h;
    t_snap_on = true;
}

/* The backgrounds and borders of the pieces of split inline el (the left
 * edge on its first, the right on its last) that are placed against child
 * anchor (-1: those placed against el itself). */
/* Border side k's color (k: 0 left, 1 right, 2 top, 3 bottom): its own,
 * else currentColor; alpha times op. */
static void border_side_color(const LayoutBox *box, int k, float op, float c[4])
{
    if (box->s->border_color_set & (1 << k)) {
        uint32_t v = box->s->border_rgba[k];
        c[0] = (float)((v >> 24) & 0xFF) / 255.0f;
        c[1] = (float)((v >> 16) & 0xFF) / 255.0f;
        c[2] = (float)((v >> 8) & 0xFF) / 255.0f;
        /* (the alpha as it was written, in hundredths, when the byte is one of those) */
        float al = (float)(v & 0xFF) / 255.0f, ah = roundf(al * 100.0f) / 100.0f;
        if (fabsf(al - ah) < 0.002f) al = ah;
        c[3] = al * op;
    } else {
        c[0] = (float)box->s->color_r;
        c[1] = (float)box->s->color_g;
        c[2] = (float)box->s->color_b;
        c[3] = (float)box->s->color_a * op;
    }
}

static int dl_add_mask(DisplayList *dl, const DisplayMask *m);
static bool dl_add_mask_cmd(DisplayList *dl, DisplayListCmdType type, int mask_index, const DisplayMask *m);

/* Blink's Color::Dark(): the shade of a 3D border style's darker sides
 * (black's is a light gray, so it still shows). */
static void border_dark(const float c[4], float out[4])
{
    if (c[0] == 0.0f && c[1] == 0.0f && c[2] == 0.0f) {
        out[0] = out[1] = out[2] = (float)0xAB / 255.0f;
    } else {
        float v = c[0] > c[1] ? c[0] : c[1];
        if (c[2] > v) v = c[2];
        float k = v > 0.0f ? (v - 0.33f) / v : 0.0f;
        if (k < 0.0f) k = 0.0f;
        out[0] = c[0] * k;
        out[1] = c[1] * k;
        out[2] = c[2] * k;
    }
    out[3] = c[3];
}

/* One band of border side `side` (0 top 1 right 2 bottom 3 left) of the
 * border box (bx, by, bw, bh) with widths bwid (top, right, bottom, left):
 * f0..f1 of its width from the outer edge, in color c, its corners joined
 * to the neighbouring sides along the diagonals (mask kind 6) at the ends
 * cuts names (1 its first going clockwise, 2 its second); at the others it
 * fills the corner.  A wedge (a whole side of a rounded border, inside
 * its ring): the side's mask the whole border box, the side going on inward
 * between its diagonals, so the ring's rounded corners are all filled. */
static void border_band(DisplayList *dl, float bx, float by, float bw, float bh, const float bwid[4], int side,
                        float f0, float f1, const float c[4], unsigned cuts, bool wedge)
{
    float t = bwid[side];
    if (t <= 0.0f || f1 <= f0 || c[3] <= 0.0f) return;
    DisplayMask m;
    memset(&m, 0, sizeof(m));
    m.kind = 6;
    m.x = side == 1 ? bx + bw - t : bx;
    m.y = side == 2 ? by + bh - t : by;
    m.w = side == 0 || side == 2 ? bw : t;
    m.h = side == 0 || side == 2 ? t : bh;
    if (wedge) { m.x = bx; m.y = by; m.w = bw; m.h = bh; }
    for (int k = 0; k < 4; k++) m.border[k] = bwid[k];
    m.angle_deg = (float)(side + (wedge ? 4 : 0));
    m.nstops = 2;
    m.stop_pos[0] = f0;
    m.stop_pos[1] = f1;
    m.stop_alpha[0] = (cuts & 1) ? 1.0f : 0.0f;
    m.stop_alpha[1] = (cuts & 2) ? 1.0f : 0.0f;
    int mi = dl_add_mask(dl, &m);
    if (mi < 0 || !dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) return;
    display_list_add_rect(dl, m.x, m.y, m.w, m.h, c[0], c[1], c[2], c[3]);
    dl_add_mask_cmd(dl, DL_MASK_END, mi, &m);
}

/* A dashed or dotted side (side as border_band's), inside its side mask so
 * its corners join the neighbours: dashes 2 widths long with 1 width gaps
 * (3 and 2 under 3px), dots a width across a width apart, as Blink draws
 * them, the gaps stretched or shrunk so the side starts and ends with one;
 * dots 3px and over round (a rounded-rectangle mask each). */
static void border_dashes(DisplayList *dl, float bx, float by, float bw, float bh, const float bwid[4], int side,
                          const float c[4], bool dotted, unsigned cuts)
{
    float t = bwid[side];
    if (t <= 0.0f || c[3] <= 0.0f) return;
    bool horiz = side == 0 || side == 2;
    float sx = side == 1 ? bx + bw - t : bx, sy = side == 2 ? by + bh - t : by;
    float len = horiz ? bw : bh;
    float dash = dotted ? t : t * (t >= 3.0f ? 2.0f : 3.0f);
    float gap = dotted ? t : t * (t >= 3.0f ? 1.0f : 2.0f);
    int n = (int)floorf((len + gap) / (dash + gap) + 0.5f);
    if (n < 1) n = 1;
    float g = n > 1 ? (len - (float)n * dash) / (float)(n - 1) : 0.0f;
    if (n == 1 || g < 0.0f) { n = 1; dash = len; g = 0.0f; }
    DisplayMask m;
    memset(&m, 0, sizeof(m));
    m.kind = 6;
    m.x = sx;
    m.y = sy;
    m.w = horiz ? bw : t;
    m.h = horiz ? t : bh;
    for (int k = 0; k < 4; k++) m.border[k] = bwid[k];
    m.angle_deg = (float)side;
    m.nstops = 2;
    m.stop_pos[0] = 0.0f;
    m.stop_pos[1] = 1.0f;
    m.stop_alpha[0] = (cuts & 1) ? 1.0f : 0.0f;
    m.stop_alpha[1] = (cuts & 2) ? 1.0f : 0.0f;
    int mi = dl_add_mask(dl, &m);
    if (mi < 0 || !dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) return;
    bool round = dotted && t >= 3.0f && n > 1;
    for (int i = 0; i < n; i++) {
        float at = (float)i * (dash + g);
        float x = horiz ? sx + at : sx, y = horiz ? sy : sy + at;
        float w = horiz ? dash : t, h = horiz ? t : dash;
        if (!round) {
            display_list_add_rect(dl, x, y, w, h, c[0], c[1], c[2], c[3]);
            continue;
        }
        DisplayMask d;
        memset(&d, 0, sizeof(d));
        d.kind = 3;
        d.x = x;
        d.y = y;
        d.w = w;
        d.h = h;
        for (int k = 0; k < 4; k++) d.rx[k] = d.ry[k] = t * 0.5f;
        int di = dl_add_mask(dl, &d);
        if (di < 0 || !dl_add_mask_cmd(dl, DL_MASK_BEGIN, di, &d)) break;
        display_list_add_rect(dl, x, y, w, h, c[0], c[1], c[2], c[3]);
        dl_add_mask_cmd(dl, DL_MASK_END, di, &d);
    }
    dl_add_mask_cmd(dl, DL_MASK_END, mi, &m);
}

/* A border whose sides differ (in color or style) or are not solid: each
 * side through its own mask, in its style (CSS 2.1 section 8.5.3; double's
 * thirds and the 3D styles' shades as Blink draws them).  Sides indexed as
 * the style's (0 left, 1 right, 2 top, 3 bottom). */
static void paint_border_sides(DisplayList *dl, const LayoutBox *box, float bx, float by, float bw, float bh,
                               const float col[4][4], const float bwid[4], bool rounded)
{
    static const int style_k[4] = { 2, 1, 3, 0 };   /* top, right, bottom, left -> style index */
    for (int side = 0; side < 4; side++) {
        int k = style_k[side];
        float t = bwid[side];
        if (t <= 0.0f) continue;
        const float *c = col[k];
        int st = box->s->border_style[k];
        /* A solid side drawn first at a corner it shares with another
         * solid side fills it, the later one is cut along the diagonal (no
         * seam of the background between them, as Blink draws them); a
         * corner with another style is cut on both sides. */
        unsigned cuts = 0;
        int ends[2] = { (side + 3) & 3, (side + 1) & 3 };
        for (int e = 0; e < 2; e++) {
            int n = ends[e];
            /* (two solid sides of one color share it; of two colors, cut on the diagonal) */
            bool solid = st == CSS_BORDER_SOLID && box->s->border_style[style_k[n]] == CSS_BORDER_SOLID &&
                         (bwid[n] <= 0.0f || !memcmp(col[k], col[style_k[n]], 4 * sizeof(float)));
            /* (or two filled styles, both opaque: the same, in two colors) */
            int sn = box->s->border_style[style_k[n]];
            bool filled = (st == CSS_BORDER_SOLID || st == CSS_BORDER_INSET || st == CSS_BORDER_OUTSET || st == CSS_BORDER_GROOVE || st == CSS_BORDER_RIDGE) &&
                          (sn == CSS_BORDER_SOLID || sn == CSS_BORDER_INSET || sn == CSS_BORDER_OUTSET || sn == CSS_BORDER_GROOVE || sn == CSS_BORDER_RIDGE) &&
                          bwid[n] > 0.0f && col[k][3] >= 1.0f && col[style_k[n]][3] >= 1.0f;
            if (!(solid || filled) || n < side) cuts |= 1u << e;
        }
        bool top_left = side == 0 || side == 3;
        float dark[4];
        border_dark(c, dark);
        if (st == CSS_BORDER_DOUBLE && t >= 3.0f) {
            float third = floorf((t + 1.0f) / 3.0f);
            border_band(dl, bx, by, bw, bh, bwid, side, 0.0f, third / t, c, cuts, false);
            border_band(dl, bx, by, bw, bh, bwid, side, (t - third) / t, 1.0f, c, cuts, false);
        } else if (st == CSS_BORDER_DASHED || st == CSS_BORDER_DOTTED) {
            border_dashes(dl, bx, by, bw, bh, bwid, side, c, st == CSS_BORDER_DOTTED, cuts);
        } else if (st == CSS_BORDER_INSET || st == CSS_BORDER_OUTSET) {
            bool darker = top_left == (st == CSS_BORDER_INSET);
            border_band(dl, bx, by, bw, bh, bwid, side, 0.0f, 1.0f, darker ? dark : c, cuts, rounded);
        } else if (st == CSS_BORDER_GROOVE || st == CSS_BORDER_RIDGE) {
            /* (the outer half as inset for groove, outset for ridge; the
             * inner half the other) */
            bool outer_dark = top_left == (st == CSS_BORDER_GROOVE);
            border_band(dl, bx, by, bw, bh, bwid, side, 0.0f, 0.5f, outer_dark ? dark : c, cuts, false);
            border_band(dl, bx, by, bw, bh, bwid, side, 0.5f, 1.0f, outer_dark ? c : dark, cuts, false);
        } else {
            border_band(dl, bx, by, bw, bh, bwid, side, 0.0f, 1.0f, c, cuts, rounded);
        }
    }
}

/* Whether a box's border can be drawn as four plain rectangles: every side
 * with a width solid (or double too thin to show its gap) and one color. */
static bool border_uniform(const LayoutBox *box, const float col[4][4], const float bwid[4])
{
    const float w[4] = { bwid[3], bwid[1], bwid[0], bwid[2] };   /* (as the style's: left, right, top, bottom) */
    int first = -1;
    for (int k = 0; k < 4; k++) {
        if (w[k] <= 0.0f) continue;
        int st = box->s->border_style[k];
        if (st != CSS_BORDER_SOLID && !(st == CSS_BORDER_DOUBLE && w[k] < 3.0f)) return false;
        if (first < 0) first = k;
        else if (memcmp(col[k], col[first], sizeof(col[k])) != 0) return false;
    }
    return true;
}

static void emit_background_image(const LayoutContext *ctx, DisplayList *dl, const LayoutBox *box, const float *area);
static bool box_round_mask(const LayoutBox *box, DisplayMask *m);
static void paint_pieces(LayoutContext *ctx, DisplayList *dl, int el, int anchor, float op)
{
    double run = 0.0, total = 0.0;   /* (the pieces end to end: where each starts, how long they are) */
    for (int q = 0; q < ctx->pieces[el].n; q++) total += ctx->pieces[el].p[q].w;
    const LayoutBox *box = &ctx->boxes[el];
    const LayoutPieceList *pieces = &ctx->pieces[el];
    float cl[4], cr[4], ct[4], cb[4];
    border_side_color(box, 0, op, cl);
    border_side_color(box, 1, op, cr);
    border_side_color(box, 2, op, ct);
    border_side_color(box, 3, op, cb);
    for (int q = 0; q < pieces->n; q++) {
        const LayoutPiece *pc = &pieces->p[q];
        double at = run;
        run += pc->w;
        if (pc->anchor != anchor) continue;
        const LayoutBox *ab = pc->anchor >= 0 ? &ctx->boxes[pc->anchor] : box;
        float px = (float)(ab->x + pc->dx), py = (float)(ab->y + pc->dy);
        float pw = (float)pc->w, ph = (float)pc->h;
        if (pw <= 0.0f || ph <= 0.0f) continue;
        snap_rect(&px, &py, &pw, &ph);
        /* (its slice of the shadow: none past a side the line cut, slice) */
        if (box->s->shadow_set && !box->s->shadow_multi && !box->s->shadow_inset) {
            const LayoutStyle *ss = box->s;
            float sp = ss->shadow_spread;
            bool cl_ = !(pc->sides & 1) && !box->s->bdb_clone, cr_ = !(pc->sides & 2) && !box->s->bdb_clone;
            float x0 = px + ss->shadow_x - sp, x1 = px + pw + ss->shadow_x + sp;
            if (cl_) x0 = px;
            if (cr_) x1 = px + pw;
            DisplayMask sm;
            memset(&sm, 0, sizeof(sm));
            sm.kind = 5;
            sm.image_handle = -1;
            sm.x = x0; sm.y = py + ss->shadow_y - sp; sm.w = x1 - x0; sm.h = ph + 2.0f * sp;
            sm.blur = ss->shadow_blur;
            sm.ix = px; sm.iy = py; sm.iw = pw; sm.ih = ph;
            if (sm.w > 0.0f && sm.h > 0.0f) {
                int mi = dl_add_mask(dl, &sm);
                if (mi >= 0 && display_list_reserve(dl, 1)) {
                    DisplayListCmd *cmd = &dl->cmds[dl->count++];
                    memset(cmd, 0, sizeof(*cmd));
                    cmd->type = DL_SHADOW;
                    float pad = sm.blur;
                    cmd->x = sm.x - pad; cmd->y = sm.y - pad;
                    cmd->w = sm.w + 2.0f * pad; cmd->h = sm.h + 2.0f * pad;
                    cmd->r = ss->shadow_r; cmd->g = ss->shadow_g; cmd->b = ss->shadow_b;
                    cmd->a = ss->shadow_a * op;
                    if (ss->shadow_cc) { cmd->r = (float)box->s->color_r; cmd->g = (float)box->s->color_g; cmd->b = (float)box->s->color_b; cmd->a = (float)box->s->color_a * op; }
                    cmd->u.mask_index = mi;
                }
            }
        }
        /* (rounded: the corners of the sides it has) */
        DisplayMask pm;
        int pmi = -1;
        {
            LayoutBox fb = *box;
            fb.x = px; fb.y = py; fb.width = pw; fb.height = ph;
            LayoutStyle *fst = (box->s->radius[0] > 0.0f || box->s->radius[1] > 0.0f || box->s->radius[2] > 0.0f || box->s->radius[3] > 0.0f) ? (LayoutStyle *)malloc(sizeof *fst) : NULL;
            if (fst) {
                *fst = *box->s;
                if (!(pc->sides & 1) && !box->s->bdb_clone) fst->radius[0] = fst->radius[3] = 0.0f;
                if (!(pc->sides & 2) && !box->s->bdb_clone) fst->radius[1] = fst->radius[2] = 0.0f;
                fb.s = fst;
            }
            bool fr = fst && box_round_mask(&fb, &pm);
            free(fst);
            if (fr) {
                if (!(pc->sides & 1) && !box->s->bdb_clone) pm.rx[0] = pm.ry[0] = pm.rx[3] = pm.ry[3] = 0.0f;
                if (!(pc->sides & 2) && !box->s->bdb_clone) pm.rx[1] = pm.ry[1] = pm.rx[2] = pm.ry[2] = 0.0f;
                if (pm.rx[0] > 0.0f || pm.rx[1] > 0.0f || pm.rx[2] > 0.0f || pm.rx[3] > 0.0f) {
                    pmi = dl_add_mask(dl, &pm);
                    if (pmi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, pmi, &pm)) pmi = -1;
                }
            }
        }
        /* (border-area: through the piece's border ring) */
        int bami = -1;
        DisplayMask bam;
        if (box->s->bg_clip == 4 && box->s->writing_mode == 0) {
            memset(&bam, 0, sizeof bam);
            bam.kind = 4;
            bam.image_handle = -1;
            bam.x = px; bam.y = py; bam.w = pw; bam.h = ph;
            bam.border[0] = (float)box->s->border_top; bam.border[2] = (float)box->s->border_bottom;
            bam.border[1] = (pc->sides & 2) ? (float)box->s->border_right : 0.0f;
            bam.border[3] = (pc->sides & 1) ? (float)box->s->border_left : 0.0f;
            bami = dl_add_mask(dl, &bam);
            if (bami >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, bami, &bam)) bami = -1;
        }
        if (box->s->background_color_a > 0.0f && box->s->bg_clip != 3)   /* (clipped to the text: through its glyphs) */
            display_list_add_rect(dl, px, py, pw, ph, (float)box->s->background_color_r,
                                  (float)box->s->background_color_g, (float)box->s->background_color_b,
                                  (float)box->s->background_color_a * op);
        if (g_image_cache && (box->s->background_image_url[0] || box->s->bg_grad || box->s->bg_nl > 1) && box->s->bg_clip != 3 && pw >= 1.0f && ph >= 1.0f) {
            /* (its image: over the pieces end to end, each clipped to its own; clone: over each) */
            LayoutBox ib = *box;
            float area[4] = { roundf(px), roundf(py), roundf(px + pw), roundf(py + ph) };   /* (on whole pixels, as its color is) */
            ib.y = py; ib.height = ph;
            if (box->s->bdb_clone) { ib.x = px; ib.width = pw; }
            else { ib.x = px - at; ib.width = total; }
            emit_background_image(ctx, dl, &ib, area);
        }
        if (bami >= 0) dl_add_mask_cmd(dl, DL_MASK_END, bami, &bam);
        if (pmi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, pmi, &pm);
        float bt = (float)box->s->border_top, bb = (float)box->s->border_bottom;
        float bl = (pc->sides & 1) ? (float)box->s->border_left : 0.0f;
        float brr = (pc->sides & 2) ? (float)box->s->border_right : 0.0f;
        if (box->s->writing_mode != 0) {
            /* (a vertical flow: its start and end the top and bottom; running up, bottom first) */
            bool up_ = false;   /* (the pieces in physical order already: the first one the top) */
            bool st_ = pc->sides & 1, en_ = pc->sides & 2;
            bl = (float)box->s->border_left; brr = (float)box->s->border_right;
            bt = (up_ ? en_ : st_) ? (float)box->s->border_top : 0.0f;
            bb = (up_ ? st_ : en_) ? (float)box->s->border_bottom : 0.0f;
        }
        if (pmi >= 0 && !memcmp(ct, cb, sizeof ct) && !memcmp(ct, cl, sizeof ct) && !memcmp(ct, cr, sizeof ct)) {
            /* (rounded, one colour: the ring between the curve and its inner one) */
            DisplayMask rg = pm;
            rg.kind = 4;
            rg.border[0] = bt; rg.border[1] = brr; rg.border[2] = bb; rg.border[3] = bl;
            int rmi = (bt > 0.0f || bb > 0.0f || bl > 0.0f || brr > 0.0f) && ct[3] > 0.0f ? dl_add_mask(dl, &rg) : -1;
            if (rmi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, rmi, &rg)) {
                display_list_add_rect(dl, px, py, pw, ph, ct[0], ct[1], ct[2], ct[3]);
                dl_add_mask_cmd(dl, DL_MASK_END, rmi, &rg);
            }
            continue;
        }
        float mid = ph - bt - bb;
        if (mid < 0.0f) mid = 0.0f;
        if (bt > 0.0f) display_list_add_rect(dl, px, py, pw, bt, ct[0], ct[1], ct[2], ct[3]);
        if (bb > 0.0f) display_list_add_rect(dl, px, py + ph - bb, pw, bb, cb[0], cb[1], cb[2], cb[3]);
        if (bl > 0.0f) display_list_add_rect(dl, px, py + bt, bl, mid, cl[0], cl[1], cl[2], cl[3]);
        if (brr > 0.0f) display_list_add_rect(dl, px + pw - brr, py + bt, brr, mid, cr[0], cr[1], cr[2], cr[3]);
    }
}

/* A table cell empty-cells: hide leaves unpainted (its background and
 * borders, in the separated borders model): one with no content but
 * collapsible white space (CSS 2.1 section 17.6.1.1). */
static bool cell_hidden_empty(LayoutContext *ctx, int i)
{
    const LayoutBox *b = &ctx->boxes[i];
    if (b->s->table_role != 4 || !b->s->empty_cells_hide || b->s->border_collapse) return false;
    for (int c = ctx->tree.nodes[i].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
        const LayoutBox *cb = &ctx->boxes[c];
        if (cb->s->display == CSS_DISPLAY_NONE) continue;
        HtmlNode *n = css_layout_box_node(ctx, c);
        if (!n) return false;
        if (n->type == HTML_NODE_TEXT) {
            const char *t = css_layout_box_text(ctx, c, n->text_content ? n->text_content : "");
            for (; t && *t; t++)
                if (!(*t == ' ' || *t == '\t' || *t == '\n' || *t == '\r' || *t == '\f')) return false;
            continue;
        }
        return false;
    }
    return true;
}

/* (during a build: each box's answer from its parent's, not a walk to the
 * root for every box.  Per box: bit 1 known; bit 2 display:none or under an
 * object showing its image (not counting itself); bits 4/8 visibility
 * decided hidden / visible by it or the nearest ancestor that sets it) */
static __thread const LayoutContext *t_hid_ctx;
static __thread unsigned char *t_hid;
static __thread int t_hid_n, t_hid_cap;

static __thread const LayoutContext *t_hsvg_ctx;
static __thread int t_hsvg_any;
static void hid_begin(const LayoutContext *ctx)
{
    t_hsvg_ctx = NULL;   /* (dl_layout_has_svg: asked again in this build) */
    t_hsvg_any = -1;
    int n = ctx->tree.count;
    t_hid_ctx = NULL;
    if (n > t_hid_cap) {
        unsigned char *nv = (unsigned char *)realloc(t_hid, (size_t)n);
        if (!nv) return;
        t_hid = nv;
        t_hid_cap = n;
    }
    memset(t_hid, 0, (size_t)n);
    t_hid_n = n;
    t_hid_ctx = ctx;
}

static void hid_end(void) { t_hid_ctx = NULL; }

static unsigned char hid_of(LayoutContext *ctx, int idx);
static unsigned char hid_compute(LayoutContext *ctx, int idx)
{
    const LayoutBox *b = &ctx->boxes[idx];
    int p = ctx->tree.nodes[idx].parent_idx;
    unsigned char pv = p >= 0 ? hid_of(ctx, p) : 0;
    unsigned char v = 1;
    if (b->s->display == CSS_DISPLAY_NONE) v |= 2;
    else if (p >= 0 && (pv & (2 | 16))) v |= 2;
    /* (16: an object showing its image, its children not shown; asked once per box, not by each child) */
    if (ctx->doc && ctx->tree.nodes[idx].first_child_idx >= 0 && display_list_object_image(css_layout_box_node(ctx, idx))) v |= 16;
    if (b->s->visibility_set || b->s->visibility != CSS_VISIBILITY_VISIBLE) v |= b->s->visibility != CSS_VISIBILITY_VISIBLE ? 4 : 8;
    else v |= pv & 12;
    return v;
}

static unsigned char hid_of(LayoutContext *ctx, int idx)
{
    if (!t_hid[idx]) {
        /* (the chain up to the nearest known ancestor, then down: no deep recursion) */
        int chain[256], nc = 0;
        for (int a = idx; a >= 0 && !t_hid[a] && nc < 256; a = ctx->tree.nodes[a].parent_idx) chain[nc++] = a;
        for (int k = nc - 1; k >= 0; k--) t_hid[chain[k]] = hid_compute(ctx, chain[k]);
    }
    return t_hid[idx];
}

static bool box_or_ancestor_hidden(LayoutContext *ctx, int node_idx)
{
    if (t_hid_ctx == ctx && node_idx >= 0 && node_idx < t_hid_n) {
        unsigned char v = hid_of(ctx, node_idx);
        return (v & 2) || (v & 4);
    }
    int idx = node_idx;
    /* (visibility inherits, and a descendant can be visible again: the
     * nearest box that sets it decides) */
    bool decided = false, hidden = false;
    while (idx >= 0) {
        LayoutBox *b = &ctx->boxes[idx];
        if (b->s->display == CSS_DISPLAY_NONE) return true;
        /* (an object showing its image: its fallback content is not shown) */
        if (idx != node_idx && ctx->doc && display_list_object_image(css_layout_box_node(ctx, idx))) return true;
        if (!decided && (b->s->visibility_set || b->s->visibility != CSS_VISIBILITY_VISIBLE)) {
            decided = true;
            hidden = b->s->visibility != CSS_VISIBILITY_VISIBLE;
        }
        idx = ctx->tree.nodes[idx].parent_idx;
    }
    return hidden;
}

static const char* node_attribute_value(HtmlNode *node, const char *name)
{
    if (!node || node->type != HTML_NODE_ELEMENT) return NULL;
    for (HtmlAttribute *a = node->attributes; a; a = a->next) {
        if (strcasecmp(a->name, name) == 0) return a->value;
    }
    return NULL;
}

/* Pick the best candidate from an <img srcset> for the box's CSS width.
 * Width descriptors (300w): smallest candidate >= css width, else the
 * largest.  Density descriptors (1.5x): smallest >= 1x, else the largest.
 * Returns a malloc'd URL string (caller frees) or NULL. */
static __thread double t_srcset_x = 1.0;   /* (the last picked candidate's density: 1 for a w one or none) */
double display_list_image_density(void) { return t_srcset_x; }
/* (HTML's "parse a srcset attribute": its next image candidate from *pp, url and descriptors; false at the end) */
static bool srcset_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }
static __thread double t_srcset_h;   /* (the last candidate's h descriptor, or -1) */
static __thread int t_sz_mode;       /* (sizes_source_size: 1 contain, 2 cover, with t_sz_h a height) */
static __thread double t_sz_h;
static bool srcset_next(const char **pp, char **url_out, double *w_out, double *x_out, bool *ok_out)
{
    const char *p = *pp;
    while (*p && (srcset_ws(*p) || *p == ',')) p++;
    if (!*p) { *pp = p; return false; }
    const char *u0 = p;
    while (*p && !srcset_ws(*p)) p++;
    const char *u1 = p;
    bool desc_none = false;
    if (u1 > u0 && u1[-1] == ',') { while (u1 > u0 && u1[-1] == ',') u1--; desc_none = true; }
    *url_out = (char *)malloc((size_t)(u1 - u0) + 1);
    if (*url_out) { memcpy(*url_out, u0, (size_t)(u1 - u0)); (*url_out)[u1 - u0] = 0; }
    double w = -1.0, x = -1.0, h = -1.0;
    bool ok = u1 > u0;
    if (!desc_none) {
        /* (the descriptors: tokens up to a comma outside parentheses) */
        while (*p && srcset_ws(*p)) p++;
        char tok[64];
        size_t tn = 0;
        int depth = 0;
        for (;;) {
            char c = *p;
            bool endtok = !c || (depth == 0 && (srcset_ws(c) || c == ','));
            if (endtok) {
                if (tn) {
                    tok[tn] = 0;
                    char last = tok[tn - 1];
                    char *e = NULL;
                    tok[tn - 1] = 0;
                    if (last == 'w') {
                        bool digits = tn > 1;
                        for (size_t k = 0; k + 1 < tn; k++) if (tok[k] < '0' || tok[k] > '9') digits = false;
                        long v = digits ? strtol(tok, &e, 10) : 0;
                        if (!digits || w >= 0 || x >= 0 || v <= 0) ok = false; else w = (double)v;
                    } else if (last == 'x') {
                        double v = strtod(tok, &e);
                        bool num = tn > 1 && e && *e == 0 && (tok[0] == '-' || tok[0] == '.' || (tok[0] >= '0' && tok[0] <= '9'));
                        if (tn > 1 && (tok[tn - 2] == '.' )) num = false;
                        if (!num || w >= 0 || x >= 0 || h >= 0 || v < 0) ok = false; else x = v;
                    } else if (last == 'h') {
                        bool digits = tn > 1;
                        for (size_t k = 0; k + 1 < tn; k++) if (tok[k] < '0' || tok[k] > '9') digits = false;
                        long v = digits ? strtol(tok, &e, 10) : 0;
                        if (!digits || h >= 0 || x >= 0 || v <= 0) ok = false; else h = (double)v;
                    } else ok = false;
                    tn = 0;
                }
                if (!c) break;
                if (c == ',') { p++; break; }
                p++;
                continue;
            }
            if (c == '(') depth++;
            else if (c == ')' && depth) depth--;
            if (tn + 1 < sizeof tok) tok[tn++] = c; else ok = false;
            p++;
        }
    }
    if (h >= 0 && w < 0) ok = false;
    t_srcset_h = h;
    *pp = p;
    *w_out = w;
    *x_out = x < 0 && w < 0 ? 1.0 : x;
    *ok_out = ok;
    return true;
}

/* (HTML "parse a sizes attribute": the first source size whose media condition matches, in CSS px; 100vw without one) */
extern void css_layout_viewport_size(double *w, double *h);
static double sz_unit(const char *u, double vw, double vh) {
    double vmin = vw < vh ? vw : vh, vmax = vw > vh ? vw : vh;
    static const struct { const char *u; int k; double f; } t[] = {
        { "px", 0, 1 }, { "em", 0, 16 }, { "rem", 0, 16 }, { "ex", 0, 8 }, { "rex", 0, 8 }, { "ch", 0, 8 }, { "rch", 0, 8 },
        { "ic", 0, 16 }, { "ric", 0, 16 }, { "cap", 0, 11 }, { "rcap", 0, 11 }, { "lh", 0, 19.2 }, { "rlh", 0, 19.2 },
        { "in", 0, 96 }, { "cm", 0, 96 / 2.54 }, { "mm", 0, 96 / 25.4 }, { "q", 0, 96 / 101.6 }, { "pt", 0, 96 / 72.0 }, { "pc", 0, 16 },
        { "vw", 1, 1 }, { "svw", 1, 1 }, { "lvw", 1, 1 }, { "dvw", 1, 1 }, { "vi", 1, 1 }, { "svi", 1, 1 }, { "lvi", 1, 1 }, { "dvi", 1, 1 },
        { "cqw", 1, 1 }, { "cqi", 1, 1 },
        { "vh", 2, 1 }, { "svh", 2, 1 }, { "lvh", 2, 1 }, { "dvh", 2, 1 }, { "vb", 2, 1 }, { "svb", 2, 1 }, { "lvb", 2, 1 }, { "dvb", 2, 1 },
        { "cqh", 2, 1 }, { "cqb", 2, 1 },
        { "vmin", 3, 1 }, { "svmin", 3, 1 }, { "lvmin", 3, 1 }, { "dvmin", 3, 1 }, { "cqmin", 3, 1 },
        { "vmax", 4, 1 }, { "svmax", 4, 1 }, { "lvmax", 4, 1 }, { "dvmax", 4, 1 }, { "cqmax", 4, 1 },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        if (strcasecmp(u, t[i].u)) continue;
        switch (t[i].k) {
        case 1: return vw / 100.0;
        case 2: return vh / 100.0;
        case 3: return vmin / 100.0;
        case 4: return vmax / 100.0;
        default: return t[i].f;
        }
    }
    return -1;
}
/* (a cleaned entry: comments out, escapes resolved to their characters, blocks closed) */
static bool sz_len(const char **pp, const char *end, double vw, double vh, double *out, bool math);
static bool sz_math(const char *name, const char **pp, const char *end, double vw, double vh, double *out) {
    double v[8];
    int n = 0;
    const char *p = *pp;
    for (;;) {
        while (p < end && srcset_ws(*p)) p++;
        if (n >= 8 || !sz_len(&p, end, vw, vh, &v[n], true)) return false;
        n++;
        while (p < end && srcset_ws(*p)) p++;
        if (p < end && *p == ',') { p++; continue; }
        if (p < end && *p == ')') { p++; break; }
        if (p >= end) break;   /* (closed by the end) */
        return false;
    }
    double r;
    if (!strcasecmp(name, "calc")) { if (n != 1) return false; r = v[0]; }
    else if (!strcasecmp(name, "min")) { r = v[0]; for (int i = 1; i < n; i++) if (v[i] < r) r = v[i]; }
    else if (!strcasecmp(name, "max")) { r = v[0]; for (int i = 1; i < n; i++) if (v[i] > r) r = v[i]; }
    else if (!strcasecmp(name, "clamp")) { if (n != 3) return false; r = v[1] < v[0] ? v[0] : v[1]; if (r > v[2]) r = v[2] < v[0] ? v[0] : v[2]; }
    else return false;
    *out = r;
    *pp = p;
    return true;
}
static bool sz_len(const char **pp, const char *end, double vw, double vh, double *out, bool math) {
    const char *p = *pp;
    /* (a math function) */
    const char *q = p;
    while (q < end && ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z'))) q++;
    if (q > p && q < end && *q == '(') {
        char name[8];
        size_t nl = (size_t)(q - p);
        if (nl >= sizeof name) return false;
        memcpy(name, p, nl); name[nl] = 0;
        const char *r = q + 1;
        double v;
        if (!sz_math(name, &r, end, vw, vh, &v)) return false;
        if (!math && v < 0) v = 0;
        *out = v;
        *pp = r;
        return true;
    }
    char buf[48];
    size_t k = 0;
    while (p < end && k + 1 < sizeof buf && !srcset_ws(*p) && *p != ',' && *p != ')' && *p != '(') buf[k++] = *p++;
    buf[k] = 0;
    if (!k) return false;
    char *e = NULL;
    double v = strtod(buf, &e);
    if (e == buf) return false;
    if (!*e) { if (v != 0) return false; *out = 0; *pp = p; return true; }
    double f = sz_unit(e, vw, vh);
    if (f < 0) return false;
    if (!math && v < 0) return false;
    *out = v * f;
    *pp = p;
    return true;
}
/* (an <img>'s sizes for the srcset chosen: its <source>'s, or its own; and its width for sizes=auto, when lazy) */
static __thread NodeId t_pic_source;
static const char *img_sizes_of(NodeId img, bool pic, double *autow) {
    *autow = -1;
    const char *lz = dom_get_attr_str(img, "loading");
    if (lz && !strcasecmp(lz, "lazy")) {
        const char *w = dom_get_attr_str(img, "width");
        *autow = w && atof(w) >= 0 && (w[0] >= '0' && w[0] <= '9') ? atof(w) : 300.0;
    }
    const char *own = dom_get_attr_str(img, "sizes");
    if (pic && t_pic_source) {
        const char *ss = dom_get_attr_str(t_pic_source, "sizes");
        /* (a source without sizes: the img's auto, if it has one) */
        if (!ss && own && !strncasecmp(own, "auto", 4)) return own;
        return ss;
    }
    return own;
}
/* (a pick made for script, of an <img> in a frame: its window's viewport, not the last laid out document's) */
static __thread double t_pick_vw, t_pick_vh;
void display_list_pick_viewport(double w, double h) { t_pick_vw = w; t_pick_vh = h; }
static double sizes_source_size(const char *sizes, double autow) {
    t_sz_mode = 0;
    double vw = 1024.0, vh = 768.0;
    css_layout_viewport_size(&vw, &vh);
    if (t_pick_vw > 0 && t_pick_vh > 0) { vw = t_pick_vw; vh = t_pick_vh; }
    if (!sizes) return vw;
    /* (CSS-tokenized: comments go, escapes their characters, a block's commas its own) */
    size_t n = strlen(sizes);
    char *c = (char *)malloc(n * 2 + 8);
    if (!c) return vw;
    size_t k = 0;
    for (size_t i = 0; i < n; ) {
        if (sizes[i] == '/' && i + 1 < n && sizes[i + 1] == '*') {
            const char *e = strstr(sizes + i + 2, "*/");
            i = e ? (size_t)(e - sizes) + 2 : n;
            c[k++] = ' ';
            continue;
        }
        if (sizes[i] == '\\' && i + 1 < n) {
            /* (escaped: \x01 then it; a hex escape, a code point that is nothing here) */
            char e = sizes[i + 1];
            bool hex = (e >= '0' && e <= '9') || (e >= 'a' && e <= 'f') || (e >= 'A' && e <= 'F');
            c[k++] = '\x01'; c[k++] = hex ? '\x02' : e; i += 2;
            if (hex) { while (i < n && ((sizes[i] >= '0' && sizes[i] <= '9') || (sizes[i] >= 'a' && sizes[i] <= 'f') || (sizes[i] >= 'A' && sizes[i] <= 'F'))) i++; if (i < n && srcset_ws(sizes[i])) i++; }
            continue;
        }
        c[k++] = sizes[i++];
    }
    c[k] = 0;
    double result = vw;
    char stack[64];
    size_t i = 0;
    bool done = false;
    while (i <= k && !done) {
        /* (one entry: to a comma outside blocks) */
        size_t st = i;
        int sp = 0;
        bool bad = false;
        while (i < k) {
            char ch = c[i];
            if (ch == '\x01') { i += 2; continue; }
            if (ch == ',' && sp == 0) break;
            if (ch == '(' || ch == '[' || ch == '{') { if (sp < 64) stack[sp++] = ch == '(' ? ')' : ch == '[' ? ']' : '}'; }
            else if (ch == ')' || ch == ']' || ch == '}') { if (sp && stack[sp - 1] == ch) sp--; else bad = true; }
            i++;
        }
        size_t en = i;
        i++;
        /* (its last component value: a token, or a function or block to its end) */
        size_t b = en;
        while (b > st && srcset_ws(c[b - 1])) b--;
        if (b == st) continue;
        /* (auto: the image's width, where it is lazily loaded; else not a size) */
        {
            size_t a0 = st;
            while (a0 < b && srcset_ws(c[a0])) a0++;
            if (b - a0 == 4 && !strncasecmp(c + a0, "auto", 4)) {
                if (autow >= 0) { result = autow; done = true; break; }
                continue;
            }
        }
        size_t lv;
        if (sp > 0 || c[b - 1] == ')' || c[b - 1] == ']' || c[b - 1] == '}') {
            /* (from where the last top-level block opens, with its function name) */
            int d = 0;
            size_t j = st, open = st;
            bool found = false;
            for (; j < b; j++) {
                char ch = c[j];
                if (ch == '\x01') { j++; continue; }
                if (ch == '(' || ch == '[' || ch == '{') { if (d == 0) { open = j; found = true; } d++; }
                else if (ch == ')' || ch == ']' || ch == '}') { if (d) d--; }
            }
            if (!found) continue;
            lv = open;
            while (lv > st && ((c[lv - 1] >= 'a' && c[lv - 1] <= 'z') || (c[lv - 1] >= 'A' && c[lv - 1] <= 'Z') || c[lv - 1] == '-')) lv--;
            if (c[open] != '(') bad = true;
        } else {
            lv = b;
            while (lv > st && !srcset_ws(c[lv - 1])) lv--;
        }
        if (bad) continue;
        /* (the value, escapes as their characters) */
        char val[128];
        size_t vk = 0;
        for (size_t j = lv; j < b && vk + 1 < sizeof val; j++) { if (c[j] == '\x01') continue; val[vk++] = c[j]; }
        val[vk] = 0;
        const char *vp = val;
        double v;
        if (!sz_len(&vp, val + vk, vw, vh, &v, false) || vp != val + vk) continue;
        /* (the rest: nothing, or a media condition: "(" or "not (" first, and none of ] } loose) */
        size_t c0 = st, c1 = lv;
        while (c0 < c1 && srcset_ws(c[c0])) c0++;
        while (c1 > c0 && srcset_ws(c[c1 - 1])) c1--;
        if (c1 == c0) { result = v; done = true; break; }
        /* (a two-dimensional size, contain or cover with a width and a height, last: its width; a media condition before it, maybe) */
        int mode2 = 0;
        double wv2 = 0;
        {
            size_t w1 = c1, w0 = c1;
            while (w0 > c0 && !srcset_ws(c[w0 - 1])) w0--;
            size_t k1 = w0;
            while (k1 > c0 && srcset_ws(c[k1 - 1])) k1--;
            size_t k0 = k1;
            while (k0 > c0 && !srcset_ws(c[k0 - 1])) k0--;
            size_t kl = k1 - k0;
            int km = kl == 7 && !strncasecmp(c + k0, "contain", 7) ? 1 : kl == 5 && !strncasecmp(c + k0, "cover", 5) ? 2 : 0;
            if (km && w0 < w1 && k1 < w0) {
                char w2[64];
                size_t wk = 0;
                for (size_t j = w0; j < w1 && wk + 1 < sizeof w2; j++) w2[wk++] = c[j];
                w2[wk] = 0;
                const char *wp = w2;
                if (!sz_len(&wp, w2 + wk, vw, vh, &wv2, false) || wp != w2 + wk) continue;
                mode2 = km;
                c1 = k0;
                while (c1 > c0 && srcset_ws(c[c1 - 1])) c1--;
                if (c1 == c0) { result = wv2; t_sz_mode = mode2; t_sz_h = v; done = true; break; }
            }
        }
        char cond[512];
        size_t ck = 0;
        for (size_t j = c0; j < c1 && ck + 1 < sizeof cond; j++) { if (c[j] == '\x01') { cond[ck++] = 'x'; j++; continue; } cond[ck++] = c[j]; }
        cond[ck] = 0;
        bool okc = cond[0] == '(' || (!strncasecmp(cond, "not", 3) && srcset_ws(cond[3]));
        if (okc && cond[0] != '(') { const char *x = cond + 3; while (srcset_ws(*x)) x++; okc = *x == '('; }
        /* (in its parentheses: nothing unmatched) */
        int dd = 0;
        for (size_t j = 0; j < ck && okc; j++) {
            char ch = cond[j];
            if (ch == '(' || ch == '[' || ch == '{') dd++;
            else if (ch == ')' || ch == ']' || ch == '}') { if (!dd) okc = false; else dd--; }
            if (ch == ']' || ch == '}') { /* (a ] or } in a ( block: not <any-value>) */ int pd = 0; for (size_t z = 0; z < j; z++) { if (cond[z] == '(') pd++; else if (cond[z] == ')') pd--; } if (pd > 0) okc = false; }
        }
        if (!okc) continue;
        if (css_media_query_matches(cond, vw, vh)) {
            if (mode2) { result = wv2; t_sz_mode = mode2; t_sz_h = v; }
            else result = v;
            done = true;
            break;
        }
    }
    free(c);
    return result;
}
/* (HTML "select an image source": the candidates as densities, w ones over the source size, the src a 1x one
 * when nothing else is; the smallest density of at least 1, else the largest; its URL (NULL for the src) and density) */
static char *source_select(const char *srcset, const char *src, const char *sizes, double autow, double *dens_out) {
    *dens_out = 1.0;
    if (!srcset || !srcset[0]) return NULL;
    char *urls[64];
    double dens[64];
    int n = 0;
    bool have_w = false, have_1x = false;
    const char *p = srcset;
    char *cand = NULL;
    double w, x, size = -1.0;
    bool ok;
    while (srcset_next(&p, &cand, &w, &x, &ok)) {
        if (!cand || !ok || n >= 64) { free(cand); cand = NULL; continue; }
        double d;
        if (w > 0.0) {
            if (size < 0) size = sizes_source_size(sizes, autow);
            d = size > 0 ? w / size : 1e300;
            /* (a 2D size and an h: contain, the larger of the two ratios; cover, the smaller) */
            if (t_sz_mode && t_srcset_h > 0 && t_sz_h > 0 && size > 0) {
                double dw = w / size, dh = t_srcset_h / t_sz_h;
                d = t_sz_mode == 1 ? (dw > dh ? dw : dh) : (dw < dh ? dw : dh);
            }
            have_w = true;
        } else { d = x; if (d == 1.0) have_1x = true; }
        bool dup = false;
        for (int i = 0; i < n && !dup; i++) dup = dens[i] == d;
        if (dup) { free(cand); cand = NULL; continue; }
        urls[n] = cand; dens[n] = d; n++;
        cand = NULL;
    }
    if (src && src[0] && !have_1x && !have_w && n < 64) {
        bool dup = false;
        for (int i = 0; i < n && !dup; i++) dup = dens[i] == 1.0;
        if (!dup) { urls[n] = strdup(src); dens[n] = 1.0; n++; }
    }
    if (!n) return NULL;
    int best = -1;
    for (int i = 0; i < n; i++) if (dens[i] >= 1.0 && (best < 0 || dens[i] < dens[best])) best = i;
    if (best < 0) for (int i = 0; i < n; i++) if (best < 0 || dens[i] > dens[best]) best = i;
    for (int i = 0; i < n; i++) if (i != best) free(urls[i]);
    *dens_out = dens[best] > 0 && dens[best] < 1e300 ? dens[best] : 1.0;
    return urls[best];
}

/* (a srcset and sizes's pick, as an <img> without a src makes it: a preload's imagesrcset and imagesizes) */
char *display_list_select_srcset(const char *srcset, const char *sizes) {
    double d = 1.0;
    return source_select(srcset, NULL, sizes, -1.0, &d);
}

/* (an <img>'s chosen source, raw, and its density: srcset (or its <picture>'s source), sizes and src) */
char *display_list_pick_source(NodeId id, double *dens_out) {
    *dens_out = 1.0;
    const char *src = dom_get_attr_str(id, "src");
    const char *pic = display_list_picture_srcset(id);
    const char *srcset = pic ? pic : dom_get_attr_str(id, "srcset");
    double autow;
    const char *sizes = img_sizes_of(id, pic != NULL, &autow);
    char *picked = srcset && srcset[0] ? source_select(srcset, pic ? NULL : src, sizes, autow, dens_out) : NULL;
    if (picked) return picked;
    *dens_out = 1.0;
    return src ? strdup(src) : NULL;
}

static char *srcset_pick(const char *srcset, float css_width)
{
    if (!srcset || !srcset[0]) return NULL;
    char *best_w_ge = NULL;  double best_w_ge_v = 0.0;  /* smallest w >= target */
    char *best_any = NULL;   double best_any_v = 0.0;   /* largest overall */
    char *best_x_ge = NULL;  double best_x_ge_v = 0.0;  /* smallest x >= 1 */
    char *best_x = NULL;     double best_x_v = 0.0;     /* largest x */
    const char *p = srcset;
    char *cand = NULL;
    double w, x;
    bool ok;
    while (srcset_next(&p, &cand, &w, &x, &ok)) {
        if (!cand || !ok) { free(cand); cand = NULL; continue; }
        if (w > 0.0) {
            if (css_width > 0.0f && w >= css_width &&
                (best_w_ge == NULL || w < best_w_ge_v)) {
                free(best_w_ge); best_w_ge = strdup(cand); best_w_ge_v = w;
            }
            if (best_any == NULL || w > best_any_v) {
                free(best_any); best_any = strdup(cand); best_any_v = w;
            }
        } else {
            if (x >= 1.0 && (best_x_ge == NULL || x < best_x_ge_v)) {
                free(best_x_ge); best_x_ge = strdup(cand); best_x_ge_v = x;
            }
            if (best_x == NULL || x > best_x_v) {
                free(best_x); best_x = strdup(cand); best_x_v = x;
            }
        }
        free(cand);
        cand = NULL;
    }

    char *out = NULL;
    if (best_w_ge || best_any) out = best_w_ge ? best_w_ge : best_any;
    else { out = best_x_ge ? best_x_ge : best_x; t_srcset_x = out == best_x_ge ? best_x_ge_v : best_x_v; }
    if (best_w_ge && out != best_w_ge) free(best_w_ge);
    if (best_any && out != best_any) free(best_any);
    if (best_x_ge && out != best_x_ge) free(best_x_ge);
    if (best_x && out != best_x) free(best_x);
    return out;
}

static char* dl_resolve_url(const char *base_url, const char *href)
{
    if (!href || !href[0]) return NULL;
    if (!strncmp(href, "cbfilter:", 9)) {
        /* (a filter() image: the url after the list is the one to resolve) */
        const char *bar = strchr(href, '|');
        char *in = bar ? dl_resolve_url(base_url, bar + 1) : NULL;
        if (!in) return strdup(href);
        size_t pl = (size_t)(bar + 1 - href), il = strlen(in);
        char *out = (char *)malloc(pl + il + 1);
        if (out) { memcpy(out, href, pl); memcpy(out + pl, in, il + 1); }
        free(in);
        return out;
    }
    if (url_has_scheme(href))
        return strdup(href);
    if (base_url && url_has_scheme(base_url)) {
        char *abs = wurl_resolve(base_url, href);
        if (abs) return abs;
    }
    if (strncmp(href, "//", 2) == 0) {
        char buf[2048];
        snprintf(buf, sizeof(buf), "https:%s", href);
        return strdup(buf);
    }
    if (href[0] == '/')
        return strdup(href);
    if (!base_url || !base_url[0])
        return strdup(href);

    const char *base = base_url;
    if (href[0] == '/') {
        char buf[2048];
        if (base[strlen(base) - 1] == '/') {
            snprintf(buf, sizeof(buf), "%s%s", base, href + 1);
        } else {
            snprintf(buf, sizeof(buf), "%s%s", base, href);
        }
        return strdup(buf);
    }
    char buf[2048];
    if (base[strlen(base) - 1] == '/') {
        snprintf(buf, sizeof(buf), "%s%s", base, href);
    } else {
        const char *last_slash = strrchr(base, '/');
        if (last_slash) {
            size_t base_len = (size_t)(last_slash - base) + 1;
            snprintf(buf, sizeof(buf), "%.*s%s", (int)base_len, base, href);
        } else {
            snprintf(buf, sizeof(buf), "%s/%s", base, href);
        }
    }
    return strdup(buf);
}

double anim_now(void);   /* (css_anim.c: the page clock, ms) */
/* (an animated image of element node: the url of the frame its image-animation and time say; url itself for the first) */
static char *dl_anim_frame_url(char *url, uint32_t node, unsigned char mode)
{
    if (!g_image_cache || !url || !node) return url;
    int d[64];
    int n = image_cache_anim_frames(g_image_cache, url, d, 64);
    if (n <= 1) return url;
    dlp_dyn("animated image");
    enum { NS = 256 };
    static struct { uint32_t node; double acc, start; unsigned char mode, run; unsigned gen; const void *bctx; } st[NS];
    static int nst;
    double now = anim_now();
    extern unsigned g_dl_build_gen;
    extern const void *g_dl_build_ctx;
    int k = -1;
    for (int q = 0; q < nst; q++) if (st[q].node == node) { k = q; break; }
    if (k < 0) {
        if (nst >= NS) return url;
        k = nst++;
        st[k].node = node; st[k].acc = 0.0; st[k].start = now; st[k].run = mode <= 1; st[k].mode = mode;
    }

    st[k].gen = g_dl_build_gen;
    st[k].bctx = g_dl_build_ctx;
    bool run = mode <= 1;
    if (mode == 3) { st[k].acc = 0.0; st[k].run = 0; }
    else if (run && !st[k].run) { st[k].start = now; st[k].run = 1; }
    else if (!run && st[k].run) { st[k].acc += now - st[k].start; st[k].run = 0; }
    st[k].mode = mode;
    double t = st[k].acc + (st[k].run ? now - st[k].start : 0.0);
    int total = 0;
    for (int q = 0; q < n; q++) total += d[q];
    if (total <= 0) return url;
    t = fmod(t, (double)total);
    int f = 0;
    for (double acc = 0.0; f < n - 1; f++) { acc += d[f]; if (t < acc) break; }
    if (f == 0) return url;
    char *key = (char *)malloc(strlen(url) + 24);
    if (!key) return url;
    sprintf(key, "cbgif%d:%s", f, url);
    free(url);
    return key;
}

/* (a video's frame into the image cache, unless the cache has it already) */
static void dl_video_put(const LayoutContext *ctx, uint32_t node, const uint8_t *px, int vw, int vh, uint64_t frame_id)
{
    char key[48];
    snprintf(key, sizeof(key), "cyber-video-frame:%u", node);
    /* (the frame the cache has already, by its id: a page frame between video frames copied the
     * whole frame again, ~1.5 ms a build for github.com's 1080p ones) */
    enum { VF_N = 64 };
    /* (and by the document and the frame's pixels: ids start again with each player, node ids with
     * each page) */
    static __thread struct { uint32_t node; uint64_t id; int w, h; const void *doc, *px; } vf_last[VF_N];
    unsigned vs_ = (node * 2654435761u >> 8) % VF_N;
    bool have_ = frame_id && vf_last[vs_].node == node && vf_last[vs_].id == frame_id &&
                 vf_last[vs_].doc == (const void *)ctx->doc && vf_last[vs_].px == (const void *)px &&
                 vf_last[vs_].w == vw && vf_last[vs_].h == vh && image_cache_status(g_image_cache, key) == 1 &&
                 !image_cache_gpu_only(g_image_cache, key);   /* (the video thread's last, no pixels here: put once) */
    {
        static int vlg_ = -1;
        static unsigned vput_, vskip_;
        if (vlg_ < 0) vlg_ = getenv("CYBER_VF_LOG") ? 1 : 0;
        if (vlg_ && (have_ ? ++vskip_ : ++vput_) % 50 == 0)
            fprintf(stderr, "[video-frame] put %u, kept %u (id %llu, %dx%d)\n", vput_, vskip_, (unsigned long long)frame_id, vw, vh);
    }
    if (!have_) {
        image_cache_put_rgba(g_image_cache, key, vw, vh, px);
        vf_last[vs_].node = node; vf_last[vs_].id = frame_id; vf_last[vs_].w = vw; vf_last[vs_].h = vh;
        vf_last[vs_].doc = ctx->doc; vf_last[vs_].px = px;
    }
}

static void emit_image(DisplayList *dl, float x, float y, float w, float h, int handle)
{
    if (handle < 0) return;
    int img_w = 0, img_h = 0;
    if (!image_cache_ready(g_image_cache, handle, &img_w, &img_h)) return;
    if (w <= 0.0f) w = (float)img_w;
    if (h <= 0.0f) h = (float)img_h;
    if (w <= 0.0f || h <= 0.0f) return;
    display_list_add_image(dl, x, y, w, h, handle, 0.0f, 0.0f, 1.0f, 1.0f);
}

static void on_async_image_loaded(const char *url, void *user_data)
{
    (void)url;
    (void)user_data;
    dom_request_relayout();
}

/* Paint an <img> (or other replaced image) into its content box once its
 * pixels are decoded; the decode is requested at the painted size.  While
 * loading nothing is painted (like browsers); the cache notification
 * triggers a re-render when the pixels arrive.  object-fit maps the image
 * into the box: fill (stretch), contain, cover (crop), none, scale-down. */
static void emit_image_async(DisplayList *dl, const LayoutBox *box, const char *url, float op)
{
    if (!g_image_cache || !url || !url[0]) return;
    float cx = (float)(box->x + box->s->border_left + box->padding_left);
    float cy = (float)(box->y + box->s->border_top + box->padding_top);
    float cw = (float)(box->width - box->s->border_left - box->s->border_right - box->padding_left - box->padding_right);
    float ch = (float)(box->height - box->s->border_top - box->s->border_bottom - box->padding_top - box->padding_bottom);
    if (cw <= 0.0f || ch <= 0.0f) return;
    snap_rect(&cx, &cy, &cw, &ch);      /* (on whole pixels, as a background is) */
    int handle = image_cache_request(g_image_cache, url, (int)ceilf(cw), (int)ceilf(ch));
    if (handle < 0) return;
    int img_w = 0, img_h = 0;
    bool rdy_ = image_cache_ready(g_image_cache, handle, &img_w, &img_h);
    {   /* (CYBER_IMG_EMIT_LOG=1: each replaced image asked for, its handle, readiness and size) */
        static int el_ = -1;
        if (el_ < 0) { const char *e_ = getenv("CYBER_IMG_EMIT_LOG"); el_ = e_ && e_[0] == '1'; }
        if (el_) fprintf(stderr, "[img-emit] %.80s box %.0fx%.0f at %.0f,%.0f hd %d ready %d %dx%d\n", url, cw, ch, cx, cy, handle, (int)rdy_, img_w, img_h);
    }
    if (!rdy_) return;
    if (img_w <= 0 || img_h <= 0) return;
    int nw = img_w, nh = img_h;
    image_cache_get_natural(g_image_cache, handle, &nw, &nh);
    if (nw <= 0 || nh <= 0) { nw = img_w; nh = img_h; }
    /* (object-view-box: the view box stands for the image, fitted and placed;
     * the whole image around it, cut to the content box) */
    double vbx = 0.0, vby = 0.0, vbw = nw, vbh = nh;
    int fullw = nw, fullh = nh;
    unsigned vdims = 7;
    float vr = 0.0f;
    if (box->s->ovb_kind) image_cache_intrinsic(g_image_cache, url, &vdims, &vr);
    if ((vdims & 3) == 3 && css_layout_view_box(box->s, nw, nh, &vbx, &vby, &vbw, &vbh)) {
        nw = (int)lround(vbw); nh = (int)lround(vbh);
        if (nw <= 0) nw = 1;
        if (nh <= 0) nh = 1;
    } else { vbx = vby = 0.0; vbw = nw; vbh = nh; }

    float dw = cw, dh = ch;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    int fit = box->s->object_fit;
    /* (none or scale-down without a natural width and height: the concrete size by the
     * default sizing algorithm, the content box the default object size, CSS Images 3 5.5) */
    if ((fit == 3 || fit == 4) && !box->s->ovb_kind) {
        unsigned idims = 7;
        float ir = 0.0f;
        image_cache_intrinsic(g_image_cache, url, &idims, &ir);
        if ((idims & 3) != 3) {
            float r = ir > 0.0f ? ir : (float)nw / (float)nh;   /* (width over height) */
            if (!(idims & 4) && !(idims & 3)) { nw = (int)lroundf(cw); nh = (int)lroundf(ch); }   /* (no ratio either: the box) */
            else if (idims & 1) { nh = (int)lroundf((float)nw / r); }
            else if (idims & 2) { nw = (int)lroundf((float)nh * r); }
            else if (cw / ch > r) { nh = (int)lroundf(ch); nw = (int)lroundf(ch * r); }
            else { nw = (int)lroundf(cw); nh = (int)lroundf(cw / r); }
            if (nw <= 0) nw = 1;
            if (nh <= 0) nh = 1;
        }
    }
    if (fit == 4) {   /* scale-down: none or contain, whichever is smaller */
        fit = ((float)nw <= cw && (float)nh <= ch) ? 3 : 1;
    }
    if (fit == 1 || fit == 2 || fit == 3) {
        float s = fit == 1 ? fminf(cw / (float)nw, ch / (float)nh) : fit == 2 ? fmaxf(cw / (float)nw, ch / (float)nh) : 1.0f;
        dw = (float)nw * s;
        dh = (float)nh * s;
    }
    /* (object-position: in the room left over, then cut to the content box) */
    const LayoutStyle *ps = box->s;
    float xf = ps->obj_pos_set ? ps->obj_xf : 0.5f, yf = ps->obj_pos_set ? ps->obj_yf : 0.5f;
    float xpx = ps->obj_pos_set ? ps->obj_xpx : 0.0f, ypx = ps->obj_pos_set ? ps->obj_ypx : 0.0f;
    float dx = cx + (cw - dw) * xf + xpx, dy = cy + (ch - dh) * yf + ypx;
    if (vbw != fullw || vbh != fullh || vbx != 0.0 || vby != 0.0) {
        /* (from the view box's place to the whole image's) */
        float sx = dw / (float)vbw, sy = dh / (float)vbh;
        dx -= (float)vbx * sx; dy -= (float)vby * sy;
        dw = (float)fullw * sx; dh = (float)fullh * sy;
    }
    /* (overflow: visible given: what is past the content box painted too) */
    bool img_vis = box->s->ovf_visible_given && box->s->overflow == 0 && !box->s->overflow_clip;
    if (!img_vis && dw > 0.0f && dh > 0.0f && (dx < cx - 0.01f || dy < cy - 0.01f || dx + dw > cx + cw + 0.01f || dy + dh > cy + ch + 0.01f)) {
        float vx0 = fmaxf(dx, cx), vy0 = fmaxf(dy, cy);
        float vx1 = fminf(dx + dw, cx + cw), vy1 = fminf(dy + dh, cy + ch);
        if (vx1 <= vx0 || vy1 <= vy0) return;
        u0 = (vx0 - dx) / dw; u1 = (vx1 - dx) / dw;
        v0 = (vy0 - dy) / dh; v1 = (vy1 - dy) / dh;
        dx = vx0; dy = vy0; dw = vx1 - vx0; dh = vy1 - vy0;
    }
    if (dw <= 0.0f || dh <= 0.0f) return;
    int from = dl->count;
    display_list_add_image(dl, dx, dy, dw, dh, handle, u0, v0, u1, v1);
    if (op < 0.999f && dl->count > from) dl->cmds[from].a = op;
}

/* ---- inline <svg> ---- */

typedef struct { char *s; size_t n, cap; } SvgBuf;

static void sb_put(SvgBuf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 1024;
        while (nc < b->n + n + 1) nc *= 2;
        char *t = (char *)realloc(b->s, nc);
        if (!t) return;
        b->s = t;
        b->cap = nc;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = '\0';
}
static void sb_puts(SvgBuf *b, const char *s) { sb_put(b, s, strlen(s)); }

static void sb_escaped(SvgBuf *b, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        switch (s[i]) {
        case '&': sb_puts(b, "&amp;"); break;
        case '<': sb_puts(b, "&lt;"); break;
        case '>': sb_puts(b, "&gt;"); break;
        case '"': sb_puts(b, "&quot;"); break;
        default: sb_put(b, s + i, 1);
        }
    }
}

/* SVG names are case-sensitive; the HTML parser lower-cased them. */
static const char *svg_case(const char *lower)
{
    static const char *const names[] = {
        "viewBox", "preserveAspectRatio", "gradientUnits", "gradientTransform", "spreadMethod",
        "patternUnits", "patternContentUnits", "patternTransform", "clipPathUnits", "maskUnits",
        "maskContentUnits", "markerUnits", "markerWidth", "markerHeight", "refX", "refY",
        "stdDeviation", "textLength", "lengthAdjust", "startOffset", "pathLength",
        "linearGradient", "radialGradient", "clipPath", "foreignObject", "textPath",
        "feGaussianBlur", "feOffset", "feBlend", "feColorMatrix", "feComposite", "feFlood",
        "feMerge", "feMergeNode", NULL
    };
    for (int i = 0; names[i]; i++)
        if (strcasecmp(lower, names[i]) == 0) return names[i];
    return lower;
}

/* (the layout the inline <svg> being serialized is in: its elements' CSS
 * transform-origin and transform-box go along as attributes) */
static __thread LayoutContext *t_svg_ctx;
static __thread const LayoutBox *t_svg_root_box;   /* (the root svg's box, while it is serialized: its perspective) */
void css_layout_tf4(const char *v, double w, double h, double fs, double m[16]);
/* (an SVG element's CSS transform in three dimensions, or under its root's perspective: projected to the
 * 2D matrix it comes to on the root's plane, about the element's transform-origin (ox, oy) as the rasterizer applies it;
 * false: leave it as written) */
static bool svg_tf_projected(const LayoutBox *eb, const char *tf, double ox, double oy, double out[6])
{
    bool three = false;
    for (const char *p = tf; *p; p++)
        if (!strncasecmp(p, "perspective", 11) || !strncasecmp(p, "translatez", 10) || !strncasecmp(p, "translate3d", 11) ||
            !strncasecmp(p, "rotatex", 7) || !strncasecmp(p, "rotatey", 7) || !strncasecmp(p, "rotate3d", 8) || !strncasecmp(p, "matrix3d", 8) ||
            !strncasecmp(p, "scalez", 6) || !strncasecmp(p, "scale3d", 7)) three = true;
    const LayoutBox *rb = t_svg_root_box;
    double rp = rb && rb->s ? rb->s->persp : 0.0;
    if (!three) return false;
    double L[16];
    css_layout_tf4(tf, eb->width, eb->height, eb->s->font_size, L);
    /* (about its origin, in user units) */
    double T[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, ox,oy,0,1 }, Ti[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, -ox,-oy,0,1 };
    double M[16];
    /* M = T * L * Ti */
    double tmp[16];
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) { double v = 0; for (int k = 0; k < 4; k++) v += L[k * 4 + r] * Ti[c * 4 + k]; tmp[c * 4 + r] = v; }
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) { double v = 0; for (int k = 0; k < 4; k++) v += T[k * 4 + r] * tmp[c * 4 + k]; M[c * 4 + r] = v; }
    if (rp > 0.0 && rb) {
        /* (the root's perspective about its perspective-origin, the centre unless written) */
        double px = rb->width / 2.0, py = rb->height / 2.0;
        if (rb->s->persp_origin) {
            double a = 0, b2 = 0; char ua[8] = "", ub[8] = "";
            if (sscanf(rb->s->persp_origin, "%lf%7[a-z%%] %lf%7[a-z%%]", &a, ua, &b2, ub) == 4) {
                px = !strcmp(ua, "%") ? rb->width * a / 100.0 : a;
                py = !strcmp(ub, "%") ? rb->height * b2 / 100.0 : b2;
            } else return false;
        }
        double P[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,-1.0 / rp, 0,0,0,1 };
        double Tp[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, px,py,0,1 }, Tpi[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, -px,-py,0,1 };
        double A[16], B[16];
        for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) { double v = 0; for (int k = 0; k < 4; k++) v += Tpi[k * 4 + r] * M[c * 4 + k]; A[c * 4 + r] = v; }
        for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) { double v = 0; for (int k = 0; k < 4; k++) v += P[k * 4 + r] * A[c * 4 + k]; B[c * 4 + r] = v; }
        for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) { double v = 0; for (int k = 0; k < 4; k++) v += Tp[k * 4 + r] * B[c * 4 + k]; M[c * 4 + r] = v; }
    }
    /* (three points of its plane, z 0, projected: exact while w is the same across it) */
    double pt[3][2], q[3][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 } };
    for (int i = 0; i < 3; i++) {
        double x = q[i][0], y = q[i][1];
        double X = M[0] * x + M[4] * y + M[12], Y = M[1] * x + M[5] * y + M[13], W = M[3] * x + M[7] * y + M[15];
        if (!(W > 1e-9)) return false;
        pt[i][0] = X / W; pt[i][1] = Y / W;
    }
    double a = pt[1][0] - pt[0][0], b = pt[1][1] - pt[0][1], c = pt[2][0] - pt[0][0], d = pt[2][1] - pt[0][1], e = pt[0][0], f = pt[0][1];
    /* (as the rasterizer applies it about the origin: T(o) N T(-o) = that, so N = T(-o) that T(o)) */
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
    out[4] = e + a * ox + c * oy - ox;
    out[5] = f + b * ox + d * oy - oy;
    return true;
}
static __thread double t_svg_vw = -1.0;   /* (the root svg's width in user units, no viewBox; -1 unknown) */

static bool svg_clip_shape(HtmlNode *n, const char *v, char *out, size_t cap);
static __thread int t_svg_clip_n;
static __thread bool t_svg_clip_rules;   /* (the clip-path is the style rules': polygon() and inset() made elements too) */

/* (an element's clip-path: its attribute, else its style's) */
static const char *svg_clip_value(HtmlNode *n, char *buf, size_t cap)
{
    const char *v = node_attribute_value(n, "clip-path");
    if (v) return v;
    const char *st = node_attribute_value(n, "style");
    const char *p = st ? strstr(st, "clip-path") : NULL;
    if (!p) return NULL;
    p += 9;
    while (*p == ' ') p++;
    if (*p != ':') return NULL;
    p++;
    size_t k = 0;
    while (*p && *p != ';' && k + 1 < cap) buf[k++] = *p++;
    buf[k] = 0;
    return buf;
}

/* (the page's style rules for an SVG element: its presentation properties as
 * the cascade gives them, collected as a style text, later ones last) */
/* (inh_only: the properties that inherit only; geometry ones (x, y, width, ...) apart, as attributes) */
typedef struct { char *t; size_t n, cap; bool inh_only; int ng; char gname[10][8]; char gval[10][64]; } SvgCasc;
/* (the box whose custom properties a dom element's var()s take: its own, else its nearest styled ancestor's) */
static int svg_var_holder(LayoutContext *ctx, PreOrderCompactionArray *arr, int dom)
{
    for (int p = dom, g = 0; p >= 0 && g < 256; p = po_array_parent(arr, p), g++) {
        LayoutBox *b = css_layout_box_for_node(ctx, p);
        if (b) return (int)(b - ctx->boxes);
    }
    return -1;
}
/* (a presentation attribute's var()s put in, from the custom properties of box holder: the renderer
 * reads the attributes as they are; false: one unresolved and no fallback) */
static bool svg_attr_subst(LayoutContext *ctx, int holder, const char *in, char *out, size_t cap, int depth)
{
    size_t o = 0;
    for (const char *p = in; *p; ) {
        if (!strncasecmp(p, "var(", 4) && depth < 8) {
            const char *q = p + 4;
            while (*q == ' ') q++;
            const char *n0 = q;
            while (*q && *q != ',' && *q != ')' && *q != ' ') q++;
            char name[96];
            snprintf(name, sizeof name, "%.*s", (int)(q - n0), n0);
            while (*q == ' ') q++;
            const char *fb = *q == ',' ? q + 1 : NULL, *end;
            int dp = 0;
            for (end = q; *end; end++) {
                if (*end == '(') dp++;
                else if (*end == ')') { if (!dp) break; dp--; }
            }
            char rep[256] = "";
            const char *ev = holder >= 0 ? css_layout_custom_prop(ctx, holder, name) : NULL;
            if (ev) {
                if (!svg_attr_subst(ctx, holder, ev, rep, sizeof rep, depth + 1)) return false;
            } else if (fb) {
                char fv[256];
                snprintf(fv, sizeof fv, "%.*s", (int)(end - fb), fb);
                if (!svg_attr_subst(ctx, holder, fv, rep, sizeof rep, depth + 1)) return false;
            } else return false;
            for (const char *r = rep; *r && o + 1 < cap; r++) out[o++] = *r;
            p = *end ? end + 1 : end;
            continue;
        }
        if (o + 1 < cap) out[o++] = *p;
        p++;
    }
    out[o] = 0;
    return true;
}
static void svg_casc_decl(void *ud, const char *prop, const char *value, bool important)
{
    (void)important;
    static const char *const keep[] = { "filter", "fill", "fill-opacity", "fill-rule", "stroke", "stroke-width", "stroke-opacity",
        "stroke-dasharray", "stroke-dashoffset", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "opacity",
        "stop-color", "stop-opacity", "visibility", "color", "font-family", "font-size", "font-weight", "font-style",
        "text-anchor", "clip-rule", "paint-order", "vector-effect", "x", "y", "width", "height", "r", "cx", "cy", "rx",
        "ry", "d", "dominant-baseline", "letter-spacing", "word-spacing", "flood-color", "flood-opacity", "lighting-color",
        "marker-start", "marker-mid", "marker-end", "mix-blend-mode", "display", "clip-path" };
    SvgCasc *c = (SvgCasc *)ud;
    if (!prop || !value || prop[0] == 1) return;
    bool ok = false;
    for (size_t k = 0; k < sizeof keep / sizeof keep[0] && !ok; k++) ok = !strcasecmp(prop, keep[k]);
    if (ok && c->inh_only) {
        static const char *const inh[] = { "fill", "fill-opacity", "fill-rule", "stroke", "stroke-width", "stroke-opacity",
            "stroke-dasharray", "stroke-dashoffset", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "visibility",
            "color", "font-family", "font-size", "font-weight", "font-style", "text-anchor", "clip-rule", "paint-order",
            "dominant-baseline", "letter-spacing", "word-spacing", "marker-start", "marker-mid", "marker-end" };
        ok = false;
        for (size_t k = 0; k < sizeof inh / sizeof inh[0] && !ok; k++) ok = !strcasecmp(prop, inh[k]);
    }
    if (!ok || strchr(value, '"') || strstr(value, "var(")) return;
    /* (calc(): its computed value) */
    char *calc_v = NULL;
    if (strstr(value, "calc(") && strcasecmp(prop, "d") && strcasecmp(prop, "clip-path")) {
        const CssPropDef *pd = css_prop_find(prop, strlen(prop));
        CssComputeEnv env;
        memset(&env, 0, sizeof env);
        env.font_size = env.root_font_size = 16.0;
        env.vw = 800.0; env.vh = 600.0;
        calc_v = pd ? css_prop_compute(pd, value, &env) : NULL;
        if (calc_v && !strstr(calc_v, "calc(")) value = calc_v;
    }
    /* (clip-path from the rules: path() only, the rest drawn as the box's clip) */
    if (!strcasecmp(prop, "clip-path")) { const char *cv_ = value; while (*cv_ == ' ') cv_++; if (strncasecmp(cv_, "path(", 5)) return; }
    static const char *const geo[] = { "x", "y", "width", "height", "r", "cx", "cy", "rx", "ry" };
    for (size_t k = 0; k < sizeof geo / sizeof geo[0]; k++) {
        if (strcasecmp(prop, geo[k])) continue;
        if (c->inh_only || !strcasecmp(value, "auto")) { free(calc_v); return; }
        int at = -1;
        for (int q = 0; q < c->ng; q++) if (!strcmp(c->gname[q], geo[k])) at = q;
        if (at < 0 && c->ng < 10) at = c->ng++;
        if (at >= 0) { snprintf(c->gname[at], sizeof c->gname[at], "%s", geo[k]); snprintf(c->gval[at], sizeof c->gval[at], "%s", value); }
        free(calc_v);
        return;
    }
    size_t need = strlen(prop) + strlen(value) + 4;
    if (c->n + need + 1 > c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 256;
        while (nc < c->n + need + 1) nc *= 2;
        char *t = (char *)realloc(c->t, nc);
        if (!t) { free(calc_v); return; }
        c->t = t;
        c->cap = nc;
    }
    c->n += (size_t)snprintf(c->t + c->n, c->cap - c->n, "%s:%s;", prop, value);
    free(calc_v);
}

static bool svg_text_paths(PreOrderCompactionArray *arr, int idx, SvgBuf *b);
static bool dl_hl_node_has(uint32_t sid);
static int g_hl_nseg;
/* (an SVG <text> drawn as its glyphs' outlines: not zoomed, not along a textPath, none of it highlighted;
 * else as before, its text laid out as text) */
static bool svg_text_as_paths(LayoutContext *ctx, PreOrderCompactionArray *arr, int idx)
{
    LayoutBox *eb = ctx ? css_layout_box_for_node(ctx, idx) : NULL;
    if (!eb || !eb->s) return false;
    for (int c = po_array_first_child(arr, idx); c >= 0; c = po_array_next_sibling(arr, c)) {
        HtmlNode *cn = (HtmlNode *)po_array_payload(arr, c);
        if (cn && cn->type == HTML_NODE_ELEMENT && cn->tag_name && !strcasecmp(cn->tag_name, "textPath")) return false;
    }
    return true;
}
static bool dl_svg_text_hl(LayoutContext *ctx, int dom_el, HtmlNode *tn, double rgba[4], char *tsh, size_t tcap);
static __thread char t_hl_fill[96], t_hl_stroke[96];   /* (the highlight's fill and stroke, "" none) */
/* (a shape whose geometry draws nothing: rendering disabled, SVG 2 9.x) */
static bool svg_shape_empty(HtmlNode *n)
{
    const char *t = n->tag_name;
    if (!t) return false;
    #define SVA(nm) node_attribute_value(n, nm)
    #define SVZ(nm) (SVA(nm) && strtod(SVA(nm), NULL) <= 0.0)
    if (!strcasecmp(t, "rect") || !strcasecmp(t, "image")) return SVZ("width") || SVZ("height");   /* (sizes from CSS not looked at: only a zero attribute) */
    if (!strcasecmp(t, "circle")) return SVZ("r");
    if (!strcasecmp(t, "ellipse")) return SVZ("rx") || SVZ("ry");
    if (!strcasecmp(t, "path")) { const char *d = SVA("d"); if (!d) return true; while (*d == ' ' || *d == '\t' || *d == '\n' || *d == '\r') d++; return !*d || !strcasecmp(d, "none"); }
    if (!strcasecmp(t, "polygon") || !strcasecmp(t, "polyline")) { const char *p = SVA("points"); if (!p) return true; while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++; return !*p; }
    #undef SVZ
    #undef SVA
    return false;
}
/* (a geometry attribute of em, rem or viewport units: its user units written instead) */
static bool svg_font_len_attr(LayoutContext *ctx, int idx, const char *name, const char *v, SvgBuf *b)
{
    static const char *const geo[] = { "x", "y", "width", "height", "x1", "y1", "x2", "y2", "cx", "cy", "r", "rx", "ry", "dx", "dy", NULL };
    bool g = false;
    for (int k = 0; geo[k] && !g; k++) g = !strcasecmp(name, geo[k]);
    if (!g) return false;
    char *e;
    double n = strtod(v, &e);
    if (e == v) return false;
    while (*e == ' ') e++;
    LayoutBox *eb = css_layout_box_for_node(ctx, idx);
    if (!eb || !eb->s) return false;
    double u;
    static const char *const fu[] = { "em", "ex", "cap", "ch", "ic", "lh" };
    int k = -1;
    bool rt = false;
    for (int q = 0; q < 6 && k < 0; q++) {
        if (!strcasecmp(e, fu[q])) k = q;
        else if ((e[0] == 'r' || e[0] == 'R') && !strcasecmp(e + 1, fu[q])) { k = q; rt = true; }
    }
    if (k >= 0) {
        const LayoutBox *fb = eb;
        if (rt) {
            int r = (int)(eb - ctx->boxes);
            while (r >= 0 && ctx->tree.nodes[r].parent_idx >= 0) r = ctx->tree.nodes[r].parent_idx;
            fb = r >= 0 ? &ctx->boxes[r] : NULL;
            if (!fb || !fb->s) return false;
        }
        double z = fb->s->zoom > 0.0f ? fb->s->zoom : 1.0, em = fb->s->font_size / z;
        TextShaper *f = display_list_get_font(fb->font_slot >= 0 ? fb->font_slot : 0);
        double m = 1.0;
        if (k == 1) { m = f ? text_shaper_x_height(f) : 0.0; if (!(m > 0.0)) m = 0.5; }
        else if (k == 2) { m = f ? text_shaper_cap_height(f) : 0.0; if (!(m > 0.0)) m = 0.7; }
        else if (k == 3) { m = f ? text_shaper_zero_advance(f) : 0.0; if (!(m > 0.0)) m = 0.5; }
        u = em * m;
        if (k == 5) u = fb->s->line_height > 0.0 ? fb->s->line_height / z : em * 1.2;
    }
    else if (!strcasecmp(e, "vw")) u = ctx->viewport_width / 100.0;
    else if (!strcasecmp(e, "vh")) u = ctx->viewport_height / 100.0;
    else if (!strcasecmp(e, "vmin")) u = fmin(ctx->viewport_width, ctx->viewport_height) / 100.0;
    else if (!strcasecmp(e, "vmax")) u = fmax(ctx->viewport_width, ctx->viewport_height) / 100.0;
    else return false;
    if (!(u > 0.0)) return false;
    char t[48];
    snprintf(t, sizeof t, "%g", n * u);
    sb_puts(b, t);
    return true;
}
static void svg_outside_refs(PreOrderCompactionArray *arr, int root, SvgBuf *b);
static void svg_serialize(PreOrderCompactionArray *arr, int idx, SvgBuf *b, bool root,
                          int w, int h, const char *root_style)
{
    HtmlNode *n = (HtmlNode *)po_array_payload(arr, idx);
    if (!n) return;
    if (n->type == HTML_NODE_TEXT) {
        if (n->text_content) sb_escaped(b, n->text_content, n->text_len);
        return;
    }
    if (n->type != HTML_NODE_ELEMENT || !n->tag_name) return;
    const char *tag = svg_case(n->tag_name);
    /* (text: its glyphs' outlines, a path in a group with its attributes and style) */
    if (root) t_svg_vw = node_attribute_value(n, "viewBox") || node_attribute_value(n, "viewbox") ? -1.0 : (double)w;
    if (!root && t_svg_ctx && !strcasecmp(n->tag_name, "text") && svg_text_paths(arr, idx, b)) return;
    /* (an empty shape renders nothing, nor its filter: left out) */
    if (!root && svg_shape_empty(n)) return;
    /* (a mask-image that can't be had: all masked away) */
    if (!root && t_svg_ctx && g_image_cache) {
        LayoutBox *mb_ = css_layout_box_for_node(t_svg_ctx, idx);
        const char *mi_ = mb_ && mb_->s && mb_->s->mask_kind == 1 ? mb_->s->mask_image : NULL;
        if (mi_ && mi_[0] && !strchr(mi_, '#') && mb_->s->mask_multi) {   /* (one layer alone: ignored) */
            bool ok_ = !strncasecmp(mi_, "http:", 5) || !strncasecmp(mi_, "https:", 6) || !strncasecmp(mi_, "data:", 5) ||
                       !strncasecmp(mi_, "file:", 5) || !strncasecmp(mi_, "blob:", 5) || !strstr(mi_, "://");
            if (!ok_ || image_cache_status(g_image_cache, mi_) < 0) return;
        }
    }
    /* (a CSS basic shape for clip-path on a shape: a <clipPath> of it made first) */
    char cpv[1024], cps[4096], cpid[32];
    cpid[0] = 0;
    const char *cv = root ? NULL : svg_clip_value(n, cpv, sizeof cpv);
    if (!cv && !root && t_svg_ctx) {   /* (else the style rules': its box's) */
        LayoutBox *cb_ = css_layout_box_for_node(t_svg_ctx, idx);
        if (cb_ && cb_->s && cb_->s->clip_path && strncasecmp(cb_->s->clip_path, "url(", 4)) { cv = cb_->s->clip_path; t_svg_clip_rules = true; }
    }
    bool cp_made = cv && svg_clip_shape(n, cv, cps, sizeof cps);
    t_svg_clip_rules = false;
    if (cp_made) {
        snprintf(cpid, sizeof cpid, "cbclip%d", t_svg_clip_n++);
        if (!strncmp(cps, "<clipPath", 9)) sb_puts(b, cps);   /* (another document's, whole) */
        else {
            sb_puts(b, "<clipPath id=\"");
            sb_puts(b, cpid);
            sb_puts(b, "\">");
            sb_puts(b, cps);
            sb_puts(b, "</clipPath>");
        }
    }
    sb_puts(b, "<");
    sb_puts(b, tag);
    /* (a slot's: marked for the ops it draws (svg_render.c), drawn at rest: its opacity the GPU process's) */
    int slot_k_ = !root && t_svg_ctx && n->store_id ? css_layout_slot_of_el(t_svg_ctx, n->store_id) : 0;
    bool slot_op_ = false;
    if (slot_k_) {
        char sk_[32];
        snprintf(sk_, sizeof sk_, " cb-slot=\"%d\"", slot_k_);
        sb_puts(b, sk_);
        AnimVal av_;
        slot_op_ = anim_value(n->store_id, 0, ANIM_OPACITY, anim_now(), &av_);
    }
    /* (an animation's opacity on one not a slot: its value now, the box's (the rules' cascade below has none of it;
     * left out, an ended one's held opacity 0 showed the element at 1)) */
    char anim_op_[40];
    anim_op_[0] = 0;
    if (!slot_k_ && !root && t_svg_ctx && n->store_id) {
        AnimVal ov_;
        if (anim_value(n->store_id, 0, ANIM_OPACITY, anim_now(), &ov_)) {
            LayoutBox *ob_ = css_layout_box_for_node(t_svg_ctx, idx);
            double o_ = ob_ && ob_->s && ob_->s->opacity_set ? ob_->s->opacity : ov_.x;
            o_ = o_ < 0.0 ? 0.0 : o_ > 1.0 ? 1.0 : o_;
            snprintf(anim_op_, sizeof anim_op_, "opacity:%g", o_);
        }
    }
    if (cpid[0]) {
        sb_puts(b, " clip-path=\"url(#");
        sb_puts(b, cpid);
        sb_puts(b, ")\"");
    }
    bool has_xmlns = false;
    /* (the style rules' presentation properties, then its own style attribute over them) */
    SvgCasc casc = { NULL, 0, 0, false, 0, { { 0 } }, { { 0 } } };
    if (!root && t_svg_ctx) css_layout_dom_cascade(t_svg_ctx, idx, svg_var_holder(t_svg_ctx, arr, idx), svg_casc_decl, &casc);
    bool styled_ = casc.n || slot_op_ || anim_op_[0];
    if (styled_) {
        const char *own = node_attribute_value(n, "style");
        sb_puts(b, " style=\"");
        if (casc.n) sb_escaped(b, casc.t, casc.n);
        if (own && *own && !cpid[0]) { if (casc.n) sb_puts(b, ";"); sb_escaped(b, own, strlen(own)); }   /* (its clip-path made an element: not the one in its style) */
        if (slot_op_) sb_puts(b, casc.n || (own && *own) ? ";opacity:1" : "opacity:1");
        /* (after a ';' already there none more: plutosvg's style parser stops at an empty declaration) */
        if (anim_op_[0]) { if (b->n && b->s[b->n - 1] != ';' && b->s[b->n - 1] != '"') sb_puts(b, ";"); sb_puts(b, anim_op_); }
        sb_puts(b, "\"");
    }
    free(casc.t);
    /* (geometry the style rules give: attributes, over the element's own) */
    for (int q = 0; q < casc.ng; q++) {
        sb_puts(b, " ");
        sb_puts(b, casc.gname[q]);
        sb_puts(b, "=\"");
        sb_escaped(b, casc.gval[q], strlen(casc.gval[q]));
        sb_puts(b, "\"");
    }
    for (HtmlAttribute *a = n->attributes; a; a = a->next) {
        if (!a->name) continue;
        if (styled_ && !strcasecmp(a->name, "style")) continue;
        bool over = false;
        for (int q = 0; q < casc.ng && !over; q++) over = !strcasecmp(a->name, casc.gname[q]);
        if (over) continue;
        if (cpid[0] && (!strcasecmp(a->name, "clip-path") || !strcasecmp(a->name, "style"))) continue;
        if (root && (strcasecmp(a->name, "width") == 0 || strcasecmp(a->name, "height") == 0 ||
                     strcasecmp(a->name, "style") == 0)) continue;
        if (strcasecmp(a->name, "xmlns") == 0) has_xmlns = true;
        sb_puts(b, " ");
        sb_puts(b, svg_case(a->name));
        sb_puts(b, "=\"");
        if (a->value && t_svg_ctx && svg_font_len_attr(t_svg_ctx, idx, a->name, a->value, b)) { sb_puts(b, "\""); continue; }
        /* (a presentation attribute with var()s: as they resolve, CSS's value) */
        if (a->value && t_svg_ctx && strstr(a->value, "var(")) {
            char sv[512];
            if (svg_attr_subst(t_svg_ctx, svg_var_holder(t_svg_ctx, arr, idx), a->value, sv, sizeof sv, 0)) {
                sb_escaped(b, sv, strlen(sv));
                sb_puts(b, "\"");
                continue;
            }
        }
        if (a->value) sb_escaped(b, a->value, strlen(a->value));
        sb_puts(b, "\"");
    }
    /* (an image of auto width or height: its natural size, the other through its ratio) */
    if (!root && t_svg_ctx && g_image_cache && !strcasecmp(n->tag_name, "image")) {
        const char *ws = node_attribute_value(n, "width"), *hs = node_attribute_value(n, "height");
        const char *hr = node_attribute_value(n, "href");
        if (!hr) hr = node_attribute_value(n, "xlink:href");
        if (hr && (!ws || !hs)) {
            char *abs = dl_resolve_url(t_svg_ctx->base_url, hr);
            LayoutBox *ib_ = css_layout_box_for_node(t_svg_ctx, idx);
            if (abs && ib_ && ib_->s && ib_->s->img_orient_none) abs = display_list_noexif(abs, t_svg_ctx->base_url);   /* (its stored size) */
            int iw = 0, ih = 0;
            if (image_cache_natural_size(g_image_cache, abs ? abs : hr, &iw, &ih) && iw > 0 && ih > 0) {
                double W = ws ? strtod(ws, NULL) : 0.0, H = hs ? strtod(hs, NULL) : 0.0;
                if (!ws && !hs) { W = iw; H = ih; }
                else if (!ws) W = H * iw / ih;
                else H = W * ih / iw;
                char t2[96];
                if (!ws) { snprintf(t2, sizeof t2, " width=\"%g\"", W); sb_puts(b, t2); }
                if (!hs) { snprintf(t2, sizeof t2, " height=\"%g\"", H); sb_puts(b, t2); }
            } else image_cache_request(g_image_cache, abs ? abs : hr, 0, 0);   /* (loading: its size once it is in) */
            free(abs);
        }
    }
    if (!root && t_svg_ctx) {
        LayoutBox *eb = css_layout_box_for_node(t_svg_ctx, idx);
        if (eb && eb->s) {
            bool own = false;
            for (HtmlAttribute *a = n->attributes; a; a = a->next)
                if (a->name && !strcasecmp(a->name, "transform-origin")) own = true;
            if (!own && eb->s->tf_origin) {
                sb_puts(b, " transform-origin=\"");
                sb_escaped(b, eb->s->tf_origin, strlen(eb->s->tf_origin));
                sb_puts(b, "\"");
            }
            /* (the translate property first, then transform: as CSS composes them) */
            /* (only with no transform text: a transform's own translation shares those fields) */
            /* (the translate property; with no transform list, the transform's translation too: it is only in the sums) */
            bool sum_ = !eb->s->tf_raw;
            double trx = sum_ ? eb->s->translate_x : eb->s->tpr_x, try_ = sum_ ? eb->s->translate_y : eb->s->tpr_y;
            double trxp = sum_ ? eb->s->translate_xpct : eb->s->tpr_xpct, tryp = sum_ ? eb->s->translate_ypct : eb->s->tpr_ypct;
            bool tr = eb->s->has_translate && (trx != 0.0 || try_ != 0.0 || trxp != 0.0 || tryp != 0.0);
            bool rot = eb->s->tf_rotate && !strchr(eb->s->tf_rotate, ' '), scl = eb->s->tf_scale != NULL;
            if (eb->s->tf_raw || tr || rot || scl) {
                sb_puts(b, " css-transform=\"");
                if (tr) {
                    char tt[160];
                    if (trxp != 0.0 || tryp != 0.0)
                        snprintf(tt, sizeof tt, "translate(%gpx, %gpx) translate(%g%%, %g%%) ", trx, try_, trxp * 100.0, tryp * 100.0);
                    else snprintf(tt, sizeof tt, "translate(%gpx, %gpx) ", trx, try_);
                    sb_puts(b, tt);
                }
                if (rot) { sb_puts(b, "rotate("); sb_escaped(b, eb->s->tf_rotate, strlen(eb->s->tf_rotate)); sb_puts(b, ") "); }
                if (scl) {
                    char sc[96];
                    snprintf(sc, sizeof sc, "%s", eb->s->tf_scale);
                    for (char *z = sc; *z; z++) if (*z == ' ') *z = ',';   /* (scale(x, y)) */
                    sb_puts(b, "scale(");
                    sb_puts(b, sc);
                    sb_puts(b, ") ");
                }
                double pm_[6];
                double tox_ = 0.0, toy_ = 0.0;
                bool o_ok_ = true;
                if (eb->s->tf_origin) { char u1[8] = "", u2[8] = ""; if (sscanf(eb->s->tf_origin, "%lf%7[a-z%%] %lf%7[a-z%%]", &tox_, u1, &toy_, u2) < 4 || strcmp(u1, "px") || strcmp(u2, "px")) o_ok_ = false; }
                if (eb->s->tf_raw && !tr && !rot && !scl && o_ok_ && svg_tf_projected(eb, eb->s->tf_raw, tox_, toy_, pm_)) {
                    char mm[200];
                    snprintf(mm, sizeof mm, "matrix(%g, %g, %g, %g, %g, %g)", pm_[0], pm_[1], pm_[2], pm_[3], pm_[4], pm_[5]);
                    sb_puts(b, mm);
                } else if (eb->s->tf_raw) sb_escaped(b, eb->s->tf_raw, strlen(eb->s->tf_raw));
                else {   /* (no transform property: the transform attribute after the translate, as they compose) */
                    const char *ta_ = node_attribute_value(n, "transform");
                    if (ta_) sb_escaped(b, ta_, strlen(ta_));
                }
                sb_puts(b, "\"");
            }
            /* (offset-path: the motion, for the rasterizer to place about the anchor) */
            {
                double mpx, mpy, mrot;
                if (css_layout_motion_point(eb->s, &mpx, &mpy, &mrot)) {
                    char mt[160];
                    if (eb->s->op_anchor)
                        snprintf(mt, sizeof mt, " cyber-motion=\"%g %g %g %g %g %g %g\"", mpx, mpy, mrot,
                                 (double)eb->s->op_axp, (double)eb->s->op_axl, (double)eb->s->op_ayp, (double)eb->s->op_ayl);
                    else snprintf(mt, sizeof mt, " cyber-motion=\"%g %g %g\"", mpx, mpy, mrot);
                    sb_puts(b, mt);
                }
            }
            /* (a CSS mask: the element's own index, the hook finds its layers by it) */
            if ((eb->s->mk_text[0] || eb->s->mk_text[8]) && strcasecmp(n->tag_name, "svg")) {
                char mt[48];
                snprintf(mt, sizeof mt, " cb-mask=\"%d\"", idx);
                sb_puts(b, mt);
            }
            static const char *const boxes[] = { NULL, "fill-box", "stroke-box", "content-box", "border-box" };
            if (eb->s->tf_box > 0 && eb->s->tf_box <= 4) {
                sb_puts(b, " transform-box=\"");
                sb_puts(b, boxes[eb->s->tf_box]);
                sb_puts(b, "\"");
            }
        }
    }
    if (root && t_svg_ctx) t_svg_root_box = css_layout_box_for_node(t_svg_ctx, idx);
    if (root) {
        char t[64];
        if (!has_xmlns) sb_puts(b, " xmlns=\"http://www.w3.org/2000/svg\"");
        snprintf(t, sizeof(t), " width=\"%d\" height=\"%d\"", w, h);
        sb_puts(b, t);
        /* (what it inherits from the page around it: the style rules' inherited
         * presentation properties of its ancestors, the outermost first, then its own) */
        SvgCasc rc = { NULL, 0, 0, true, 0, { { 0 } }, { { 0 } } };
        if (t_svg_ctx) {
            int chain[64], nch = 0;
            for (int p = po_array_parent(arr, idx); p >= 0 && nch < 64; p = po_array_parent(arr, p)) {
                HtmlNode *pn = (HtmlNode *)po_array_payload(arr, p);
                if (pn && pn->type == HTML_NODE_ELEMENT) chain[nch++] = p;
            }
            /* (what its ancestors and it give, as last time while their styles are the same ones: each
             * serialization cascaded every ancestor again, YouTube's volume icon each frame of a drag.
             * Keyed by each one's interned style and custom properties.  CYBER_SVG_ROOT_MEMO=0: always) */
            extern unsigned css_layout_cq_gen(void);
            static int rm_env = -1;
            if (rm_env < 0) { const char *e_ = getenv("CYBER_SVG_ROOT_MEMO"); rm_env = !(e_ && e_[0] == '0'); }
            enum { RM_N = 64 };
            static __thread struct { uint64_t key; uint32_t node; char *t; size_t n; } rm_[RM_N];
            HtmlNode *rn_ = (HtmlNode *)po_array_payload(arr, idx);
            uint64_t key_ = 1469598103934665603ull;
            bool keyed_ = rm_env && rn_ && rn_->store_id && nch < 64;
            LayoutContext *xc_ = t_svg_ctx;
            key_ = (key_ ^ (uint64_t)xc_->style_gen) * 1099511628211ull;
            key_ = (key_ ^ (uint64_t)css_layout_cq_gen()) * 1099511628211ull;
            key_ = (key_ ^ (uint64_t)(uintptr_t)xc_->doc) * 1099511628211ull;
            for (int k = -1; keyed_ && k < nch; k++) {
                int d_ = k < 0 ? idx : chain[k];
                HtmlNode *dn_ = (HtmlNode *)po_array_payload(arr, d_);
                LayoutBox *eb_ = css_layout_box_for_node(xc_, d_);
                if (!dn_ || !eb_ || (eb_->flags & LAYOUT_STYLE_SKIPPED) || !eb_->s || eb_->s->skipped) { keyed_ = false; break; }
                int bi_ = (int)(eb_ - xc_->boxes);
                key_ = (key_ ^ (uint64_t)dn_->store_id) * 1099511628211ull;
                key_ = (key_ ^ (uint64_t)(uintptr_t)eb_->s) * 1099511628211ull;
                if (xc_->custom_props && bi_ >= 0 && bi_ < xc_->tree.count) key_ = (key_ ^ (uint64_t)(uintptr_t)xc_->custom_props[bi_]) * 1099511628211ull;
            }
            unsigned rs_ = keyed_ ? (rn_->store_id * 2654435761u >> 8) % RM_N : 0;
            if (keyed_ && rm_[rs_].node == rn_->store_id && rm_[rs_].key == key_) {
                if (rm_[rs_].n) {
                    rc.t = (char *)malloc(rm_[rs_].n + 1);
                    if (rc.t) { memcpy(rc.t, rm_[rs_].t, rm_[rs_].n + 1); rc.n = rm_[rs_].n; rc.cap = rm_[rs_].n + 1; }
                }
            } else {
                for (int k = nch - 1; k >= 0; k--) css_layout_dom_cascade(t_svg_ctx, chain[k], svg_var_holder(t_svg_ctx, arr, chain[k]), svg_casc_decl, &rc);
                css_layout_dom_cascade(t_svg_ctx, idx, svg_var_holder(t_svg_ctx, arr, idx), svg_casc_decl, &rc);
                if (keyed_) {
                    char *c_ = rc.n ? (char *)malloc(rc.n + 1) : NULL;
                    if (!rc.n || c_) {
                        if (c_) { memcpy(c_, rc.t, rc.n); c_[rc.n] = 0; }
                        free(rm_[rs_].t);
                        rm_[rs_].t = c_; rm_[rs_].n = rc.n; rm_[rs_].node = rn_->store_id; rm_[rs_].key = key_;
                    }
                }
            }
        }
        if ((root_style && root_style[0]) || rc.n) {
            sb_puts(b, " style=\"");
            if (rc.n) sb_escaped(b, rc.t, rc.n);
            if (root_style && root_style[0]) sb_escaped(b, root_style, strlen(root_style));
            sb_puts(b, "\"");
        }
        free(rc.t);
    }
    sb_puts(b, ">");
    for (int c = po_array_first_child(arr, idx); c >= 0; c = po_array_next_sibling(arr, c))
        svg_serialize(arr, c, b, false, 0, 0, NULL);
    if (root && t_svg_ctx && t_svg_ctx->doc && arr == &t_svg_ctx->doc->array) svg_outside_refs(arr, idx, b);
    sb_puts(b, "</");
    sb_puts(b, tag);
    sb_puts(b, ">");
}

/* (what a <use> or a url(#id) in an inline <svg> points at outside it, in another <svg> of the page (a sprite
 * sheet's <symbol>s: wccftech.com's header icons were blank): copied into a <defs> at its end, as the renderer
 * finds ids in its own text only; what those copies point at too) */
static bool svg_po_within(PreOrderCompactionArray *arr, int i, int top) {
    for (int k = 0; i >= 0 && k < 4096; k++, i = po_array_parent(arr, i)) if (i == top) return true;
    return false;
}
static void svg_outside_refs(PreOrderCompactionArray *arr, int root, SvgBuf *b)
{
    enum { MAXR = 32 };
    int scan[MAXR + 1], ns = 0;
    bool open = false;
    scan[ns++] = root;
    for (int si = 0; si < ns; si++) {
        int top = scan[si], stack[256], sp = 0;
        stack[sp++] = top;
        while (sp > 0) {
            int e = stack[--sp];
            HtmlNode *n = (HtmlNode *)po_array_payload(arr, e);
            if (!n || n->type != HTML_NODE_ELEMENT) continue;
            for (int c = po_array_last_child(arr, e); c >= 0 && sp < 256; c = po_array_prev_sibling(arr, c)) stack[sp++] = c;
            for (HtmlAttribute *a = n->attributes; a; a = a->next) {
                if (!a->name || !a->value) continue;
                char id[128];
                const char *v = a->value, *p = NULL;
                if ((!strcasecmp(a->name, "href") || !strcasecmp(a->name, "xlink:href")) && v[0] == '#') p = v + 1;
                else if ((p = strstr(v, "url(")) != NULL) {
                    p += 4;
                    while (*p == ' ' || *p == '"' || *p == '\'') p++;
                    p = *p == '#' ? p + 1 : NULL;
                }
                if (!p) continue;
                size_t l = 0;
                while (p[l] && p[l] != ')' && p[l] != '"' && p[l] != '\'' && p[l] != ' ' && l + 1 < sizeof id) { id[l] = p[l]; l++; }
                id[l] = 0;
                if (!l) continue;
                HtmlNode *t = html_document_get_element_by_id(t_svg_ctx->doc, id);
                int di = t ? po_array_index_from_payload(arr, t) : -1;
                if (di < 0 || !t->store_id || dom_ns(t->store_id) != DOM_NS_SVG) continue;
                bool have = false;
                for (int k = 0; k < ns && !have; k++) have = svg_po_within(arr, di, scan[k]);
                if (have || ns > MAXR) continue;
                if (!open) { sb_puts(b, "<defs>"); open = true; }
                svg_serialize(arr, di, b, false, 0, 0, NULL);
                scan[ns++] = di;
            }
        }
    }
    if (open) sb_puts(b, "</defs>");
}

/* (an SVG <text>: its characters, white space collapsed, as one run of glyph outlines from x, y
 * (text-anchor placing it), in a <g> carrying the element's attributes and its style rules) */
static bool svg_text_paths(PreOrderCompactionArray *arr, int idx, SvgBuf *b)
{
    HtmlNode *n = (HtmlNode *)po_array_payload(arr, idx);
    LayoutBox *eb = t_svg_ctx ? css_layout_box_for_node(t_svg_ctx, idx) : NULL;
    if (!n || !eb || !eb->s) return false;
    if (!svg_text_as_paths(t_svg_ctx, arr, idx)) return false;
    /* (its text, descendants' too, in order; runs of white space one space, none at the ends) */
    char txt[2048];
    size_t tl = 0;
    bool sp = true;
    int stack[64], sn = 0;
    for (int c = po_array_first_child(arr, idx); c >= 0 || sn > 0;) {
        if (c < 0) { c = po_array_next_sibling(arr, stack[--sn]); continue; }
        HtmlNode *cn = (HtmlNode *)po_array_payload(arr, c);
        if (cn && cn->type == HTML_NODE_TEXT && cn->text_content) {
            for (uint32_t q = 0; q < cn->text_len && tl + 4 < sizeof txt; q++) {
                char ch = cn->text_content[q];
                if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') { if (!sp) { txt[tl++] = ' '; sp = true; } }
                else { txt[tl++] = ch; sp = false; }
            }
        } else if (cn && cn->type == HTML_NODE_ELEMENT && po_array_first_child(arr, c) >= 0 && sn < 64) {
            stack[sn++] = c;
            c = po_array_first_child(arr, c);
            continue;
        }
        c = po_array_next_sibling(arr, c);
    }
    while (tl > 0 && txt[tl - 1] == ' ') tl--;
    txt[tl] = 0;
    TextShaper *f = display_list_get_font(eb->font_slot >= 0 ? eb->font_slot : 0);
    if (!f) f = display_list_get_default_font();
    double px = eb->s->font_size > 0.0 ? eb->s->font_size : 16.0;
    if (eb->s->zoom > 0.0f) px /= eb->s->zoom;   /* (in user units: the root's viewBox zooms them) */
    /* (a font-size presentation attribute, its own or an ancestor's in the svg) */
    for (int p = idx; p >= 0; p = po_array_parent(arr, p)) {
        HtmlNode *pn = (HtmlNode *)po_array_payload(arr, p);
        if (!pn || pn->type != HTML_NODE_ELEMENT || !pn->tag_name) continue;
        const char *fsz = node_attribute_value(pn, "font-size");
        if (fsz) { char *e; double v = strtod(fsz, &e); if (e != fsz && v > 0.0 && (!*e || !strncasecmp(e, "px", 2))) px = v; break; }
        if (!strcasecmp(pn->tag_name, "svg")) break;
    }
    if (!f) return false;
    const char *xs = node_attribute_value(n, "x"), *ys = node_attribute_value(n, "y");
    double x = xs ? strtod(xs, NULL) : 0.0, y = ys ? strtod(ys, NULL) : 0.0;
    /* (a highlight over all of a text node of it: the highlight's color) */
    double hc[4];
    char htsh[256] = "";
    bool hl = false;
    t_hl_fill[0] = t_hl_stroke[0] = 0;
    for (int c = po_array_first_child(arr, idx); c >= 0 && !hl; c = po_array_next_sibling(arr, c)) {
        HtmlNode *cn = (HtmlNode *)po_array_payload(arr, c);
        if (cn && cn->type == HTML_NODE_TEXT && g_hl_nseg && cn->store_id) hl = dl_svg_text_hl(t_svg_ctx, idx, cn, hc, htsh, sizeof htsh);
    }
    char *d = NULL;
    size_t dl = 0, dc = 0;
    /* (start-anchored in a root of no viewBox: what starts past its right edge left out) */
    { const char *ta0 = node_attribute_value(n, "text-anchor"); text_shaper_outline_cull = t_svg_vw > 0.0 && !ta0 ? t_svg_vw - x : -1.0; }
    double adv = tl ? text_shaper_outline_path(f, txt, tl, px, 0.0, 0.0, &d, &dl, &dc) : 0.0;
    text_shaper_outline_cull = -1.0;
    /* (text-anchor: the attribute, else the style rules') */
    const char *ta = node_attribute_value(n, "text-anchor");
    double ax = ta && !strcasecmp(ta, "middle") ? -adv / 2.0 : ta && !strcasecmp(ta, "end") ? -adv : 0.0;
    sb_puts(b, "<g");
    SvgCasc casc = { NULL, 0, 0, false, 0, { { 0 } }, { { 0 } } };
    css_layout_dom_cascade(t_svg_ctx, idx, svg_var_holder(t_svg_ctx, arr, idx), svg_casc_decl, &casc);
    /* (what it paints, for its shadows: a fill unless none, a stroke if any) */
    const char *fa = node_attribute_value(n, "fill"), *sa = node_attribute_value(n, "stroke");
    bool fill_none = (fa && !strcasecmp(fa, "none")) || (casc.t && casc.n && strstr(casc.t, "fill:none"));
    bool has_stroke = (sa && strcasecmp(sa, "none")) || (casc.t && casc.n && strstr(casc.t, "stroke:") && !strstr(casc.t, "stroke:none"));
    if (casc.n) {
        const char *own = node_attribute_value(n, "style");
        sb_puts(b, " style=\"");
        sb_escaped(b, casc.t, casc.n);
        if (own && *own) { sb_puts(b, ";"); sb_escaped(b, own, strlen(own)); }
        sb_puts(b, "\"");
    }
    free(casc.t);
    for (HtmlAttribute *a = n->attributes; a; a = a->next) {
        if (!a->name || !strcasecmp(a->name, "x") || !strcasecmp(a->name, "y") || !strcasecmp(a->name, "dx") || !strcasecmp(a->name, "dy") ||
            (casc.n && !strcasecmp(a->name, "style"))) continue;
        sb_puts(b, " ");
        sb_puts(b, svg_case(a->name));
        sb_puts(b, "=\"");
        if (a->value) sb_escaped(b, a->value, strlen(a->value));
        sb_puts(b, "\"");
    }
    sb_puts(b, ">");
    /* (text-shadow: the last one lowest) */
    double fa_a = 1.0;   /* (a fill of its own alpha: its shadows that much too) */
    { double fc[4]; if (fa && strcasecmp(fa, "none") && css_color_parse(fa, fc)) fa_a = fc[3]; }
    /* (a highlight's own, beneath: the last first) */
    if (htsh[0] && d && strcasecmp(htsh, "none")) {
        char pc[4][160];
        int np = 0, dp = 0;
        size_t k = 0;
        for (const char *p = htsh;; p++) {
            if (*p == '(') dp++;
            else if (*p == ')') dp--;
            if (!*p || (*p == ',' && dp == 0)) { if (np < 4) { pc[np][k] = 0; np++; } k = 0; if (!*p) break; continue; }
            if (np < 4 && k < 159) pc[np][k++] = *p;
        }
        for (int q = np - 1; q >= 0; q--) {
            double ln[3] = { 0, 0, 0 }, c4[4];
            int nl = 0;
            bool cs = false;
            if (hl) memcpy(c4, hc, sizeof c4);
            else { c4[0] = eb->s->color_r * 255.0; c4[1] = eb->s->color_g * 255.0; c4[2] = eb->s->color_b * 255.0; c4[3] = eb->s->color_a; }
            for (const char *t = pc[q]; *t;) {
                while (*t == ' ') t++;
                if (!*t) break;
                char tok[96];
                size_t tl = 0;
                int d2 = 0;
                while (*t && (d2 > 0 || *t != ' ')) { if (*t == '(') d2++; else if (*t == ')') d2--; if (tl < 95) tok[tl++] = *t; t++; }
                tok[tl] = 0;
                char *e = NULL;
                double v = strtod(tok, &e);
                if (e != tok && nl < 3) ln[nl++] = v;
                else if (!cs && css_color_parse(tok, c4)) cs = true;
            }
            if (nl < 2) continue;
            char col[64], sh[256];
            snprintf(col, sizeof col, "rgb(%d,%d,%d)", (int)lround(c4[0]), (int)lround(c4[1]), (int)lround(c4[2]));
            snprintf(sh, sizeof sh, "<path fill=\"%s\" stroke=\"%s\" opacity=\"%g\" transform=\"translate(%g %g)\" d=\"",
                     fill_none ? "none" : col, has_stroke ? col : "none", c4[3] * fa_a, x + ax + ln[0], y + ln[1]);
            sb_puts(b, sh);
            sb_puts(b, d);
            sb_puts(b, "\"/>");
        }
    }
    for (int sk = eb->s->tsh_n - 1; sk >= 0 && d; sk--) {
        double c4[4];
        if ((eb->s->tsh_cur >> sk) & 1) { c4[0] = eb->s->color_r * 255.0; c4[1] = eb->s->color_g * 255.0; c4[2] = eb->s->color_b * 255.0; c4[3] = eb->s->color_a; }
        else { uint32_t v = eb->s->tsh_rgba[sk]; c4[0] = (double)(v >> 24); c4[1] = (double)((v >> 16) & 255); c4[2] = (double)((v >> 8) & 255); c4[3] = (double)(v & 255) / 255.0; }
        char col[64], sh[256];
        snprintf(col, sizeof col, "rgb(%d,%d,%d)", (int)lround(c4[0]), (int)lround(c4[1]), (int)lround(c4[2]));
        snprintf(sh, sizeof sh, "<path fill=\"%s\" stroke=\"%s\" opacity=\"%g\" transform=\"translate(%g %g)\" d=\"",
                 fill_none ? "none" : col, has_stroke ? col : "none", c4[3] * fa_a, x + ax + eb->s->tsh_x[sk], y + eb->s->tsh_y[sk]);
        sb_puts(b, sh);
        sb_puts(b, d);
        sb_puts(b, "\"/>");
    }
    /* (tspans with a baseline-shift: a run each, of its size and fill, shifted against the line
     * the runs make: from the tallest one's ascent above the baseline to the deepest descent below) */
    {
        bool any_bs = false;
        for (int c = po_array_first_child(arr, idx); c >= 0 && !any_bs; c = po_array_next_sibling(arr, c)) {
            HtmlNode *cn = (HtmlNode *)po_array_payload(arr, c);
            any_bs = cn && cn->type == HTML_NODE_ELEMENT && cn->tag_name && !strcasecmp(cn->tag_name, "tspan") && node_attribute_value(cn, "baseline-shift");
        }
        if (any_bs && !hl && !t_hl_fill[0]) {
            enum { SG = 16 };
            static __thread struct { char t[256]; size_t n; double px; const char *fill, *bs; } sg[SG];
            int ns = 0;
            bool sp2 = true;
            for (int c = po_array_first_child(arr, idx); c >= 0 && ns < SG; c = po_array_next_sibling(arr, c)) {
                HtmlNode *cn = (HtmlNode *)po_array_payload(arr, c);
                if (!cn) continue;
                HtmlNode *tn = NULL;
                const char *fill = NULL, *bs = NULL;
                double spx = px;
                if (cn->type == HTML_NODE_TEXT) tn = cn;
                else if (cn->type == HTML_NODE_ELEMENT && cn->tag_name && !strcasecmp(cn->tag_name, "tspan")) {
                    int tc = po_array_first_child(arr, c);
                    tn = tc >= 0 ? (HtmlNode *)po_array_payload(arr, tc) : NULL;
                    if (tn && tn->type != HTML_NODE_TEXT) tn = NULL;
                    fill = node_attribute_value(cn, "fill");
                    bs = node_attribute_value(cn, "baseline-shift");
                    const char *fz = node_attribute_value(cn, "font-size");
                    if (fz) { char *e; double v = strtod(fz, &e); if (e != fz && v > 0.0) spx = v; }
                }
                if (!tn || !tn->text_content) continue;
                sg[ns].n = 0; sg[ns].px = spx; sg[ns].fill = fill; sg[ns].bs = bs;
                for (uint32_t q = 0; q < tn->text_len && sg[ns].n + 2 < sizeof sg[ns].t; q++) {
                    char ch = tn->text_content[q];
                    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') { if (!sp2) { sg[ns].t[sg[ns].n++] = ' '; sp2 = true; } }
                    else { sg[ns].t[sg[ns].n++] = ch; sp2 = false; }
                }
                if (sg[ns].n) ns++;
            }
            while (ns > 0 && sg[ns - 1].n && sg[ns - 1].t[sg[ns - 1].n - 1] == ' ') { sg[ns - 1].n--; if (!sg[ns - 1].n) ns--; }
            float ma = 0.8f, md = 0.2f, mg = 0.0f;
            text_shaper_vmetrics(f, &ma, &md, &mg);
            double A = 0.0, D = 0.0;
            for (int k = 0; k < ns; k++) { if (ma * sg[k].px > A) A = ma * sg[k].px; if (md * sg[k].px > D) D = md * sg[k].px; }
            double ltop = y - A, lbot = y + D, lh = eb->s->line_height > 0.0 ? eb->s->line_height : px * 1.2;
            double cx = 0.0;
            char tr2[200];
            for (int k = 0; k < ns; k++) {
                char *sd = NULL;
                size_t sl = 0, sc = 0;
                sg[k].t[sg[k].n] = 0;
                double a2 = text_shaper_outline_path(f, sg[k].t, sg[k].n, sg[k].px, 0.0, 0.0, &sd, &sl, &sc);
                double by = y;
                const char *v = sg[k].bs;
                if (v && !strcasecmp(v, "top")) by = ltop + ma * sg[k].px;
                else if (v && !strcasecmp(v, "bottom")) by = lbot - md * sg[k].px;
                else if (v && !strcasecmp(v, "center")) by = (ltop + lbot) / 2.0 + (ma - md) * sg[k].px / 2.0;
                else if (v) {
                    char *e = NULL;
                    double q = strtod(v, &e);
                    if (e != v) {
                        if (*e == '%') q = q / 100.0 * lh;
                        else if (!strncasecmp(e, "em", 2)) q *= sg[k].px;
                        by = y - q;   /* (a length raises it) */
                    }
                }
                sb_puts(b, "<path");
                if (sg[k].fill) { sb_puts(b, " fill=\""); sb_escaped(b, sg[k].fill, strlen(sg[k].fill)); sb_puts(b, "\""); }
                snprintf(tr2, sizeof tr2, " transform=\"translate(%g %g)\" d=\"", x + ax + cx, by);
                sb_puts(b, tr2);
                if (sd) sb_puts(b, sd);
                sb_puts(b, "\"/>");
                free(sd);
                cx += a2;
            }
            sb_puts(b, "</g>");
            free(d);
            return true;
        }
    }
    char tr[160];
    sb_puts(b, "<path");
    /* (the highlight's fill, else its color; its stroke) */
    if (t_hl_fill[0]) { sb_puts(b, " fill=\""); sb_escaped(b, t_hl_fill, strlen(t_hl_fill)); sb_puts(b, "\""); }
    else if (hl) {
        snprintf(tr, sizeof tr, " fill=\"rgb(%d,%d,%d)\" fill-opacity=\"%g\"", (int)lround(hc[0]), (int)lround(hc[1]), (int)lround(hc[2]), hc[3]);
        sb_puts(b, tr);
    }
    if (t_hl_stroke[0]) { sb_puts(b, " stroke=\""); sb_escaped(b, t_hl_stroke, strlen(t_hl_stroke)); sb_puts(b, "\""); }
    double zs = eb->s->zoom > 0.0f && fabs(eb->s->zoom - 1.0f) > 1e-3f && !has_stroke ? eb->s->zoom : 1.0;
    if (zs != 1.0 && tl) { free(d); d = NULL; dl = dc = 0; text_shaper_outline_path(f, txt, tl, px * zs, 0.0, 0.0, &d, &dl, &dc); }   /* (at the device size) */
    if (zs != 1.0) snprintf(tr, sizeof tr, " transform=\"translate(%g %g) scale(%g)\" d=\"", x + ax, y, 1.0 / zs);
    else snprintf(tr, sizeof tr, " transform=\"translate(%g %g)\" d=\"", x + ax, y);
    sb_puts(b, tr);
    if (d) sb_puts(b, d);
    sb_puts(b, "\"/></g>");
    free(d);
    return true;
}

static uint64_t svg_hash(const char *s, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ull; }
    return h;
}

static uint8_t to_byte(double v)
{
    v = v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v;
    return (uint8_t)lround(v * 255.0);
}

/* Paint an outermost inline <svg> into its content box: its subtree is
 * serialized as a standalone document (with the CSS fill it inherits, and
 * the text color for currentColor), rasterized at the painted size, and
 * kept in the image cache under a key naming the markup, size and colors. */
/* An inline <svg>'s text as svg_serialize makes it, kept while nothing it
 * reads has changed: the same element and size, its box's style (interned:
 * the same pointer for the same values, what it inherits from the page
 * included) and custom properties, nothing a selector sees changed
 * (g_html_match_epoch: attributes, children, :hover and the like), the same
 * rules, containers, fonts and image sizes, and the same style attributes in
 * it. Serializing cascades each of its ancestors and its elements, every
 * frame: on github.com most of a frame's display list. Not kept: one with
 * animations, SMIL or <use> in it (what it shows moves, or lies elsewhere).
 * CYBER_SVG_TEXT_CACHE=0: none. */
typedef struct SvgTextKey {
    uint32_t node;
    int w, h;
    uint32_t color;
    const void *style, *props;
    uint64_t epoch, style_gen, img_gen, attrs;
    uint32_t cq_gen, font_gen;
    uint64_t root_style;
    uint64_t slots;             /* (css_layout_slots_hash: its slots marked in the text) */
} SvgTextKey;
/* (and what emit_inline_svg made of the text: its hash after the viewBox was zoomed and grown, for a size,
 * margin and zoom; pp_valid 0 once the text is made again) */
typedef struct SvgTextEntry {
    SvgTextKey k; char *s; size_t n; uint32_t used;
    int pp_cw, pp_ch, pp_mx, pp_my; double pp_z; uint64_t pp_sh; unsigned char pp_valid;
} SvgTextEntry;
enum { SVG_TEXT_N = 4096 };   /* (a page of a few hundred icons evicted one another from 512) */
static __thread SvgTextEntry *t_svg_text;
static __thread uint32_t t_svg_text_clock;
/* (node's entry: two ways, so two elements in one set no longer take turns evicting each other, each one
 * serialized and drawn again every frame (github.com's play icon and hero background); else the one to
 * replace, the less recently used) */
static SvgTextEntry *svg_text_slot(uint32_t node)
{
    uint32_t set = ((node * 2654435761u >> 7) % SVG_TEXT_N) & ~1u;
    SvgTextEntry *a = &t_svg_text[set], *b = &t_svg_text[set + 1];
    if (a->s && a->k.node == node) return a;
    if (b->s && b->k.node == node) return b;
    if (!a->s) return a;
    if (!b->s) return b;
    return a->used <= b->used ? a : b;
}

/* (whether text refers to another document by url(): what it gives comes when that loads, which no key
 * here sees) */
static bool svg_ext_url(const char *v)
{
    for (const char *p = v ? strstr(v, "url(") : NULL; p; p = strstr(p + 4, "url(")) {
        const char *q = p + 4;
        while (*q == ' ' || *q == '"' || *q == '\'') q++;
        if (*q && *q != '#') return true;
    }
    return false;
}
/* (a hash of all its subtree says: its elements' attributes, its text, each element's style and custom
 * properties as the layout has them (what rules over it from outside give it), its slots; false: not to be
 * kept) */
static bool svg_text_cacheable_in(LayoutContext *ctx, PreOrderCompactionArray *arr, int idx, uint64_t *attrs, int *why);
static bool svg_text_cacheable(LayoutContext *ctx, PreOrderCompactionArray *arr, int idx, uint64_t *attrs)
{
    static int lg = -1;
    static unsigned nr[8], tot;
    if (lg < 0) lg = getenv("CYBER_SVG_TEXT_LOG") ? 1 : 0;
    int why = 0;
    bool ok = svg_text_cacheable_in(ctx, arr, idx, attrs, &why);
    if (!ok && (why == 1 || why == 2)) dlp_dyn("svg animating");
    if (!ok && (why == 1 || why == 2) && getenv("CYBER_DLP_SVG_LOG")) {
        HtmlNode *n_ = (HtmlNode *)po_array_payload(arr, idx);
        int p_ = po_array_parent(arr, idx);
        HtmlNode *pn_ = p_ >= 0 ? (HtmlNode *)po_array_payload(arr, p_) : NULL;
        const char *cl_ = NULL;
        for (HtmlAttribute *a_ = pn_ && pn_->type == HTML_NODE_ELEMENT ? pn_->attributes : NULL; a_; a_ = a_->next) if (a_->name && !strcmp(a_->name, "class")) cl_ = a_->value;
        fprintf(stderr, "[dlp-svg] why %d node %d parent <%s.%.50s>\n", why, n_ ? (int)n_->store_id : -1, pn_ && pn_->tag_name ? pn_->tag_name : "?", cl_ ? cl_ : "");
    }
    if (lg && !ok) {
        nr[why & 7]++;
        if (++tot % 200 == 0) {
            HtmlNode *n = (HtmlNode *)po_array_payload(arr, idx);
            const char *cl = NULL;
            for (HtmlAttribute *a = n ? n->attributes : NULL; a; a = a->next) if (a->name && !strcmp(a->name, "class")) cl = a->value;
            fprintf(stderr, "[svg-text] not kept %u: tag %u, anim %u, ext %u, wide %u (last: class %.60s)\n", tot, nr[1], nr[2], nr[3], nr[4], cl ? cl : "");
        }
    }
    return ok;
}
/* (whether the subtree last walked has an image in it, an <image>, an <feImage> or a url(): what an image's size
 * coming in can change; the rest's text doesn't depend on any) */
static __thread bool t_svg_img;
static bool svg_text_cacheable_in(LayoutContext *ctx, PreOrderCompactionArray *arr, int idx, uint64_t *attrs, int *why)
{
    LayoutContext *comp_ = css_layout_comp_target_get();
    t_svg_img = false;
    extern bool anim_has_running(NodeId el, int ps);
    extern const char *anim_api_web_style(uint32_t el);
    uint64_t h = 1469598103934665603ull;
    int stack[512], sn = 0, guard = 0;
    stack[sn++] = idx;
    while (sn > 0) {
        if (guard++ > 20000) return false;
        int c = stack[--sn];
        HtmlNode *n = (HtmlNode *)po_array_payload(arr, c);
        if (n && n->type == HTML_NODE_ELEMENT) {
            const char *t = n->tag_name ? n->tag_name : "";
            /* (a <use> or foreignObject: not kept, but still with no DOM change -- what it shows changes only with the DOM,
             * which a patched list never sees (css_layout_paint_only refuses SVG attributes); SMIL's elements move by
             * themselves.  YouTube's like button, a lottie <use>, had every frame's list made again) */
            if (!strcasecmp(t, "use") || !strcasecmp(t, "foreignObject")) { *why = 5; return false; }
            if (!strcasecmp(t, "animate") || !strcasecmp(t, "set") || !strcasecmp(t, "animateTransform") ||
                !strcasecmp(t, "animateMotion") || !strcasecmp(t, "animateColor"))
                { *why = 1; return false; }
            if (!strcasecmp(t, "image") || !strcasecmp(t, "feImage")) t_svg_img = true;
            int sk_ = n->store_id ? css_layout_slot_of_el(comp_, n->store_id) : 0;
            /* (one still now: in its delay, held at its end: its values the same each frame, in its style's hash.
             * CYBER_SVG_CACHE_STILL=0: any refuses) */
            static int still_ = -1;
            if (still_ < 0) { const char *e_ = getenv("CYBER_SVG_CACHE_STILL"); still_ = !(e_ && e_[0] == '0'); }
            extern bool anim_has_moving(NodeId el, int ps, double now);
            bool run_ = n->store_id && (still_ ? anim_has_moving(n->store_id, 0, anim_now()) : anim_has_running(n->store_id, 0));
            if (n->store_id && (run_ || anim_api_web_style(n->store_id)) && !sk_) {
                static int lg2_ = -1;
                if (lg2_ < 0) { const char *e_ = getenv("CYBER_SVG_TEXT_LOG"); lg2_ = e_ && e_[0] == '2'; }
                if (lg2_) {
                    const char *cl_ = NULL;
                    for (HtmlAttribute *a = n->attributes; a; a = a->next) if (a->name && !strcmp(a->name, "class")) cl_ = a->value;
                    const char *ws_ = anim_api_web_style(n->store_id);
                    fprintf(stderr, "[svg-text] anim <%s class=%.40s> running %d web %.80s props:", t, cl_ ? cl_ : "", (int)anim_has_running(n->store_id, 0), ws_ ? ws_ : "-");
                    for (int p_ = 0; p_ < ANIM_NPROP; p_++) {
                        AnimVal av_;
                        if (anim_value(n->store_id, 0, p_, anim_now(), &av_)) fprintf(stderr, " %d=(%g,%g,%g,%g,%s)", p_, av_.x, av_.y, av_.z, av_.w, av_.tf ? av_.tf : "");
                    }
                    fprintf(stderr, "\n");
                }
                *why = 2; return false;
            }   /* (a slot's: painted at rest) */
            for (HtmlAttribute *a = n->attributes; a; a = a->next) {
                if (svg_ext_url(a->value)) { *why = 3; return false; }   /* (another document's: not kept) */
                if (a->value && strstr(a->value, "url(")) t_svg_img = true;
                for (const char *v = a->name ? a->name : "";; v++) { h = (h ^ (unsigned char)*v) * 1099511628211ull; if (!*v) break; }
                for (const char *v = a->value ? a->value : "";; v++) { h = (h ^ (unsigned char)*v) * 1099511628211ull; if (!*v) break; }
            }
            /* (its place in the subtree, not in the document: nodes put in
             *  before the SVG move every index after them, and the SVG's
             *  text was made again for nothing; github.com's icons, each
             *  frame of its load.  CYBER_SVG_ABS_INDEX=1: the document's) */
            static int abs_ = -1;
            if (abs_ < 0) { const char *e_ = getenv("CYBER_SVG_ABS_INDEX"); abs_ = e_ && e_[0] == '1'; }
            h = (h ^ (uint64_t)(abs_ ? c : c - idx)) * 1099511628211ull;
            h = (h ^ (uint64_t)(unsigned)sk_) * 1099511628211ull;
            LayoutBox *eb_ = ctx ? css_layout_box_for_node(ctx, c) : NULL;
            /* (a box under a display:none one, not styled: its style the placeholder's two fields, the rest stale
             * bytes, no strings to read) */
            bool unstyled_ = eb_ && ((eb_->flags & LAYOUT_STYLE_SKIPPED) || !eb_->s || eb_->s->skipped);
            if (eb_ && !unstyled_ && (svg_ext_url(eb_->s->clip_path) || svg_ext_url(eb_->s->mask_image))) { *why = 3; return false; }
            if (eb_) {
                int bi_ = (int)(eb_ - ctx->boxes);
                h = (h ^ (uint64_t)(uintptr_t)eb_->s) * 1099511628211ull;
                if (ctx->custom_props && bi_ >= 0 && bi_ < ctx->tree.count) h = (h ^ (uint64_t)(uintptr_t)ctx->custom_props[bi_]) * 1099511628211ull;
            }
        } else if (n && n->type == HTML_NODE_TEXT) {
            for (size_t q = 0; q < n->text_len && n->text_content; q++) h = (h ^ (unsigned char)n->text_content[q]) * 1099511628211ull;
            h = (h ^ 0x9e3779b97f4a7c15ull) * 1099511628211ull;
        }
        for (int ch = po_array_first_child(arr, c); ch >= 0; ch = po_array_next_sibling(arr, ch)) {
            if (sn >= 512) { *why = 4; return false; }   /* (too wide to walk: not kept) */
            stack[sn++] = ch;
        }
    }
    *attrs = h;
    return true;
}

/* (its entry, the text in b; peek: the entry if it holds the text as it is now, nothing made) */
static SvgTextEntry *svg_serialize_kept(LayoutContext *ctx, const LayoutBox *box, int dom_idx, SvgBuf *b, int w, int h,
                               const char *root_style, uint32_t color, bool peek)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_SVG_TEXT_CACHE"); on = !(e && e[0] == '0'); }
    extern uint64_t g_html_match_epoch;
    extern unsigned css_layout_cq_gen(void);
    HtmlNode *rn = (HtmlNode *)po_array_payload(&ctx->doc->array, dom_idx);
    SvgTextKey k;
    memset(&k, 0, sizeof k);
    bool can = on && rn && rn->store_id && svg_text_cacheable(ctx, &ctx->doc->array, dom_idx, &k.attrs);
    if (can) {
        int bi = (int)(box - ctx->boxes);
        k.node = rn->store_id; k.w = w; k.h = h; k.color = color;
        k.style = box->s;
        k.props = ctx->custom_props && bi >= 0 && bi < ctx->tree.count ? ctx->custom_props[bi] : NULL;
        /* (not the document's match epoch: any change anywhere moved it, and an SVG's text with it; what can
         * change this one's is in its subtree's hash) */
        (void)g_html_match_epoch;
        k.style_gen = ctx->style_gen;
        /* (an image's size come in: only for one with an image in it.  Any image sized anywhere made every icon's
         * text again: YouTube's scrubber thumbnails, ~23 player icons serialized each frame of a drag) */
        k.img_gen = t_svg_img ? image_cache_size_generation() : 0; k.cq_gen = css_layout_cq_gen(); k.font_gen = font_registry_face_generation();
        k.slots = 0;   /* (its own slots: in the subtree's hash) */
        for (const char *p = root_style ? root_style : ""; *p; p++) k.root_style = (k.root_style ^ (unsigned char)*p) * 1099511628211ull;
        if (!t_svg_text) t_svg_text = (SvgTextEntry *)calloc(SVG_TEXT_N, sizeof(SvgTextEntry));
        if (t_svg_text) {
            SvgTextEntry *e = svg_text_slot(k.node);
            static int lg = -1;
            static unsigned nh, nm[16];
            if (lg < 0) lg = getenv("CYBER_SVG_TEXT_LOG") ? 1 : 0;
            if (lg) {
                int why = !e->s || e->k.node != k.node ? 1 : e->k.epoch != k.epoch ? 2 : e->k.style != k.style ? 3 : e->k.props != k.props ? 4 :
                          e->k.attrs != k.attrs ? 5 : e->k.style_gen != k.style_gen ? 7 : e->k.img_gen != k.img_gen ? 8 : e->k.cq_gen != k.cq_gen ? 9 :
                          e->k.font_gen != k.font_gen ? 10 : e->k.slots != k.slots ? 11 : memcmp(&e->k, &k, sizeof k) ? 6 : 0;
                if (why) nm[why]++; else nh++;
                if (why == 4 || why == 5 || (why == 1 && lg)) {
                    const char *cl_ = NULL;
                    for (HtmlAttribute *a = rn->attributes; a; a = a->next) if (a->name && !strcmp(a->name, "class")) cl_ = a->value;
                    HtmlNode *pn_ = (HtmlNode *)po_array_payload(&ctx->doc->array, po_array_parent(&ctx->doc->array, dom_idx));
                    const char *pc_ = NULL;
                    for (HtmlAttribute *a = pn_ ? pn_->attributes : NULL; a; a = a->next) if (a->name && !strcmp(a->name, "class")) pc_ = a->value;
                    fprintf(stderr, "[svg-text] miss %s node %u %dx%d class %.40s parent %.60s\n", why == 4 ? "props" : why == 1 ? "new" : "attrs", k.node, w, h,
                            cl_ ? cl_ : "", pc_ ? pc_ : "");
                }
                unsigned tot_ = nh;
                for (int q_ = 1; q_ < 16; q_++) tot_ += nm[q_];
                if (tot_ % 500 == 0)
                    fprintf(stderr, "[svg-text] kept %u; new %u, epoch %u, style %u, props %u, attrs %u, style_gen %u, img_gen %u, cq_gen %u, font_gen %u, slots %u, other %u\n", nh, nm[1], nm[2], nm[3], nm[4], nm[5], nm[7], nm[8], nm[9], nm[10], nm[11], nm[6]);
            }
            /* (or made with the style set this one extends, its new rules matching nothing in it) */
            bool ext_ = false;
            if (e->s && e->k.style_gen != k.style_gen) {
                extern bool css_layout_svg_ext_ok(LayoutContext *ctx, uint64_t old_gen, uint64_t gen, int dom);
                SvgTextKey k2 = e->k;
                k2.style_gen = k.style_gen;
                ext_ = !memcmp(&k2, &k, sizeof k) && css_layout_svg_ext_ok(ctx, e->k.style_gen, k.style_gen, dom_idx);
                if (ext_) e->k.style_gen = k.style_gen;
            }
            if (e->s && (ext_ || !memcmp(&e->k, &k, sizeof k))) {
                e->used = ++t_svg_text_clock;
                if (peek) return e;
                b->s = (char *)malloc(e->n + 1);
                if (b->s) { memcpy(b->s, e->s, e->n + 1); b->n = e->n; b->cap = e->n + 1; }
                return e;
            }
        }
    }
    if (peek) return NULL;
    t_svg_ctx = ctx;
    svg_serialize(&ctx->doc->array, dom_idx, b, true, w, h, root_style);
    t_svg_ctx = NULL;
    if (can && t_svg_text && b->s) {
        SvgTextEntry *e = svg_text_slot(k.node);
        char *c = (char *)malloc(b->n + 1);
        if (c) {
            memcpy(c, b->s, b->n + 1);
            free(e->s);
            e->s = c;
            e->n = b->n;
            e->k = k;
            e->used = ++t_svg_text_clock;
            e->pp_valid = 0;
            return e;
        }
    }
    return NULL;
}

static void emit_inline_svg(LayoutContext *ctx, DisplayList *dl, const LayoutBox *box, int dom_idx, float op)
{
    int cw = (int)lround(box->width - box->s->border_left - box->s->border_right - box->padding_left - box->padding_right);
    int ch = (int)lround(box->height - box->s->border_top - box->s->border_bottom - box->padding_top - box->padding_bottom);
    if (cw <= 0 || ch <= 0 || cw > 4096 || ch > 4096) return;
    char style[96] = "";
    if (box->s->fill_kind == 1) snprintf(style, sizeof(style), "fill:currentColor");
    else if (box->s->fill_kind == 3) snprintf(style, sizeof(style), "fill:none");
    else if (box->s->fill_kind == 2)
        snprintf(style, sizeof(style), "fill:#%02x%02x%02x;fill-opacity:%.3f", to_byte(box->s->fill_r),
                 to_byte(box->s->fill_g), to_byte(box->s->fill_b), box->s->fill_a);
    uint32_t color = (uint32_t)to_byte(box->s->color_r) << 24 | (uint32_t)to_byte(box->s->color_g) << 16 |
                     (uint32_t)to_byte(box->s->color_b) << 8 | to_byte(box->s->color_a);

    /* (overflow: visible: what it draws past its viewport too, so far) */
    /* (each axis: visible said, or the other one alone clipped) */
    const LayoutStyle *vs_ = box->s;
    bool vis_all = vs_->ovf_visible_given && vs_->overflow == 0;
    bool one = vs_->overflow_clip && vs_->ovf_clip_axes && vs_->ovf_clip_axes != 3;
    int Mx = (vis_all || (one && !(vs_->ovf_clip_axes & 1))) && cw + 128 <= 4096 ? 64 : 0;
    int My = (vis_all || (one && !(vs_->ovf_clip_axes & 2))) && ch + 128 <= 4096 ? 64 : 0;
    {
        /* (overflow-clip-margin: clipped that far out; paint containment clips visible overflow there) */
        int om = vs_->overflow_clip_margin > 0.0f ? (int)lround(vs_->overflow_clip_margin < 64.0f ? vs_->overflow_clip_margin : 64.0f) : 0;
        if (cw + 2 * om > 4096 || ch + 2 * om > 4096) om = 0;
        bool pc = box->s->contain_paint;   /* (a replaced inline box: it applies) */
        if (vis_all && pc) Mx = My = om;
        else if (!vis_all && !one && om) Mx = My = om;
    }
    int M = Mx > My ? Mx : My;
    /* (one whose viewBox could not be grown by the margin: drawn without it, its text serialized again each
     * frame uncached; remembered by element and size, it goes there first.  CYBER_SVG_NOGROW_MEMO=0: not) */
    enum { NG_N = 256 };
    static __thread struct { uint32_t node; int w, h; uint64_t va; } ng_[NG_N];
    static int ng_env = -1;
    if (ng_env < 0) { const char *e_ = getenv("CYBER_SVG_NOGROW_MEMO"); ng_env = !(e_ && e_[0] == '0'); }
    HtmlNode *ngn_ = (HtmlNode *)po_array_payload(&ctx->doc->array, dom_idx);
    uint32_t ngid_ = ngn_ ? ngn_->store_id : 0;
    unsigned ngs_ = (ngid_ * 2654435761u >> 8) % NG_N;
    uint64_t ngva_ = 1469598103934665603ull;   /* (its viewBox and preserveAspectRatio, which decide it) */
    for (HtmlAttribute *a = ngn_ ? ngn_->attributes : NULL; a; a = a->next)
        if (a->name && (!strcasecmp(a->name, "viewBox") || !strcasecmp(a->name, "preserveAspectRatio")))
            for (const char *v = a->value ? a->value : "";; v++) { ngva_ = (ngva_ ^ (unsigned char)*v) * 1099511628211ull; if (!*v) break; }
    if (M > 0 && ng_env && ngid_ && ng_[ngs_].node == ngid_ && ng_[ngs_].w == cw && ng_[ngs_].h == ch && ng_[ngs_].va == ngva_) M = Mx = My = 0;
    SvgBuf b = { 0 };
    uint64_t sh_ = 0;
    /* (its text as last time, made into the same: the hash it had, no text made, copied or hashed; the
     * text only if it is to be drawn again.  CYBER_SVG_PP_MEMO=0: made each time) */
    static int pp_env = -1;
    if (pp_env < 0) { const char *e_ = getenv("CYBER_SVG_PP_MEMO"); pp_env = !(e_ && e_[0] == '0'); }
    const double ppz_ = box->s->zoom > 0.0f ? box->s->zoom : 1.0;
    const int ppmx_ = Mx, ppmy_ = My;
    if (pp_env) {
        SvgTextEntry *pe_ = svg_serialize_kept(ctx, box, dom_idx, NULL, cw + 2 * Mx, ch + 2 * My, style, color, true);
        if (pe_ && pe_->pp_valid && pe_->pp_cw == cw && pe_->pp_ch == ch && pe_->pp_mx == Mx && pe_->pp_my == My && pe_->pp_z == ppz_) {
            sh_ = pe_->pp_sh;
            goto svg_have_hash;
        }
    }
svg_text_again:;
    bool fell_ = false;
    SvgTextEntry *ke_ = svg_serialize_kept(ctx, box, dom_idx, &b, cw + 2 * Mx, ch + 2 * My, style, color, false);
    if (!b.s) return;
    {
        /* (zoomed: user units as CSS pixels zoomed, a viewBox of the box over the zoom) */
        double z = box->s->zoom > 0.0f ? box->s->zoom : 1.0;
        char *end = strchr(b.s, '>');
        char *vb = strstr(b.s, " viewBox=\"");
        if (fabs(z - 1.0) > 1e-6 && end && (!vb || vb > end)) {
            char nv[160];
            int nl = snprintf(nv, sizeof nv, " viewBox=\"0 0 %g %g\"", cw / z, ch / z);
            size_t pre = (size_t)(end - b.s), nn = b.n + (size_t)nl;
            if (pre > 0 && b.s[pre - 1] == '/') pre--;
            char *ns = (char *)malloc(nn + 1);
            if (ns) {
                memcpy(ns, b.s, pre); memcpy(ns + pre, nv, (size_t)nl); memcpy(ns + pre + nl, b.s + pre, b.n - pre);
                ns[nn] = 0;
                free(b.s);
                b.s = ns;
                b.n = nn;
            }
        }
    }
    if (M > 0) {
        /* (its viewBox grown by as much, in its units; none: one of the viewport's) */
        char *end = strchr(b.s, '>');
        char *vb = strstr(b.s, " viewBox=\"");
        if (vb && end && vb > end) vb = NULL;
        double vx = 0.0, vy = 0.0, vw = cw, vh = ch;
        bool ok = true;
        char *vbe = NULL;
        if (vb) {
            ok = sscanf(vb + 10, "%lf%*[ ,]%lf%*[ ,]%lf%*[ ,]%lf", &vx, &vy, &vw, &vh) == 4 && vw > 0.0 && vh > 0.0;
            vbe = strchr(vb + 10, '"');
            /* (a uniform scale only: preserveAspectRatio none, or the same ratio) */
            const char *par = strstr(b.s, "preserveAspectRatio=\"none");
            if (ok && !(par && par < end) && fabs(vw / cw - vh / ch) > 1e-6 * (vw / cw)) ok = false;
        }
        if (ok && (!vb || vbe)) {
            double sx = vw / cw, sy = vh / ch;
            char nv[160];
            snprintf(nv, sizeof nv, " viewBox=\"%g %g %g %g\"", vx - Mx * sx, vy - My * sy, vw + 2 * Mx * sx, vh + 2 * My * sy);
            size_t pre = vb ? (size_t)(vb - b.s) : (size_t)(end - b.s), post = vb ? (size_t)(vbe + 1 - b.s) : pre;
            size_t nl = strlen(nv), nn = pre + nl + (b.n - post);
            char *ns = (char *)malloc(nn + 1);
            if (ns) {
                memcpy(ns, b.s, pre); memcpy(ns + pre, nv, nl); memcpy(ns + pre + nl, b.s + post, b.n - post);
                ns[nn] = 0;
                free(b.s);
                b.s = ns;
                b.n = nn;
            }
        } else {
            free(b.s);
            b = (SvgBuf){ 0 };
            M = Mx = My = 0;
            fell_ = true;
            if (ng_env && ngid_) {
                ng_[ngs_].node = ngid_; ng_[ngs_].w = cw; ng_[ngs_].h = ch; ng_[ngs_].va = ngva_;
                svg_serialize_kept(ctx, box, dom_idx, &b, cw, ch, style, color, false);
            } else {
                t_svg_ctx = ctx;
                svg_serialize(&ctx->doc->array, dom_idx, &b, true, cw, ch, style);
                t_svg_ctx = NULL;
            }
            if (!b.s) return;
        }
    }
    sh_ = svg_hash(b.s, b.n);
    if (pp_env && ke_ && !fell_ && ke_->k.node == (ngn_ ? ngn_->store_id : 0)) {
        ke_->pp_valid = 1;
        ke_->pp_cw = cw; ke_->pp_ch = ch; ke_->pp_mx = ppmx_; ke_->pp_my = ppmy_; ke_->pp_z = ppz_;
        ke_->pp_sh = sh_;
    }
svg_have_hash:;
    char key[96];
    /* (by its element, as a video's frames are, its image replaced as its drawing changes: keyed by what it
     * drew, an SVG an animation redraws every frame was a new image every frame, each kept (the GPU process's
     * texture too), until the tab's 1 GB there was used and every new one dropped: the SVG gone.
     * CYBER_SVG_EL_KEY=0: by its text, the old way) */
    static int elk_ = -1;
    if (elk_ < 0) { const char *e_ = getenv("CYBER_SVG_EL_KEY"); elk_ = !(e_ && e_[0] == '0'); }
    HtmlNode *rn_ = elk_ ? (HtmlNode *)po_array_payload(&ctx->doc->array, dom_idx) : NULL;
    bool fresh_ = false;
    /* (two ways of 4096: at 256 direct a page's few hundred SVGs took turns, each drawn again every frame) */
    enum { SE_N = 4096 };
    typedef struct { uint32_t node; const void *doc; uint64_t h; uint32_t color, used; } SeLast;
    TLS_LAZY(SeLast, se_last, SE_N);
    static __thread uint32_t se_clock;
    int ss_ = -1;
    if (rn_ && rn_->store_id) {
        snprintf(key, sizeof(key), "cyber-svg-el:%u:%p%s", rn_->store_id, (const void *)ctx->doc, box->s->img_orient_none ? ":n" : "");
        int s0_ = (int)(((rn_->store_id * 2654435761u >> 8) % SE_N) & ~1u);
        ss_ = se_last[s0_].node == rn_->store_id ? s0_ : se_last[s0_ + 1].node == rn_->store_id ? s0_ + 1 :
              !se_last[s0_].node ? s0_ : !se_last[s0_ + 1].node ? s0_ + 1 : se_last[s0_].used <= se_last[s0_ + 1].used ? s0_ : s0_ + 1;
        se_last[ss_].used = ++se_clock;
        fresh_ = !(se_last[ss_].node == rn_->store_id && se_last[ss_].doc == (const void *)ctx->doc && se_last[ss_].h == sh_ &&
                   se_last[ss_].color == color && image_cache_status(g_image_cache, key) == 1);
        if (fresh_) se_last[ss_].node = 0;   /* (what it has now: set once it is recorded) */
    } else {
        snprintf(key, sizeof(key), "cyber-svg:%016llx:%08x%s", (unsigned long long)sh_, color, box->s->img_orient_none ? ":n" : "");
        fresh_ = image_cache_status(g_image_cache, key) != 1;
    }
    if (fresh_ && !b.s) goto svg_text_again;   /* (to be drawn: its text after all) */
    if (fresh_) {
        int pw = 0, ph = 0;
        t_flt_ctx = ctx;
        t_flt_color[0] = box->s->color_r; t_flt_color[1] = box->s->color_g; t_flt_color[2] = box->s->color_b; t_flt_color[3] = box->s->color_a;
        plutosvg_image_hook = dl_svg_image_hook;
        t_svg_noexif = box->s->img_orient_none;
        bool was_pend = t_flt_img_pend;
        t_flt_img_pend = false;
        /* (drawn by the GPU, recorded) */
        uint8_t *vec = NULL;
        size_t vn = 0;
        svg_vec_filter_hook = dl_vec_filter;
        svg_vec_mask_hook = dl_vec_mask;
        bool vec_ok = svg_render_vec(b.s, b.n, cw + 2 * Mx, ch + 2 * My, color, dl_svg_put_image, NULL, &vec, &vn, &pw, &ph);
        svg_vec_filter_hook = NULL;
        svg_vec_mask_hook = NULL;
        bool svg_ok = vec_ok;
        plutosvg_image_hook = NULL;
        t_flt_ctx = NULL;
        if (svg_ok && t_flt_img_pend) svg_ok = false;   /* (an image still loading: not kept, drawn again once it is in) */
        t_flt_img_pend = t_flt_img_pend || was_pend;
        if (svg_ok && image_cache_put_vec(g_image_cache, key, pw, ph, vec, vn) >= 0 && ss_ >= 0) {
            se_last[ss_].node = rn_->store_id; se_last[ss_].doc = ctx->doc; se_last[ss_].h = sh_; se_last[ss_].color = color;
        }
        free(vec);
    }
    free(b.s);
    LayoutBox fill_box = *box;
    LayoutStyle fill_style = *box->s;
    fill_box.s = &fill_style;
    fill_style.object_fit = 0;
    fill_box.x -= Mx; fill_box.y -= My; fill_box.width += 2 * Mx; fill_box.height += 2 * My;
    emit_image_async(dl, &fill_box, key, op);
}

static int dl_layered_mask(LayoutContext *ctx, DisplayList *dl, const LayoutBox *box);
static __thread bool t_mk_svg;   /* (an SVG element's mask: border box its stroke box, content its fill box, margin its view box) */

/* (recording an inline SVG: an element's filter, as the GPU's ops over the image of it) */
static int dl_vec_filter(const char *value, const float box[4], int margin, int w, int h, int src)
{
    LayoutContext *ctx = t_flt_ctx;
    if (!ctx || !ctx->doc) return -1;
    SvgFilterEnv env = { ctx->doc, dl_flt_prop, dl_flt_color, (void *)ctx, { t_flt_color[0], t_flt_color[1], t_flt_color[2], t_flt_color[3] }, true, dl_flt_ext_doc,
                         { (float)margin, (float)margin }, dl_flt_image_handle, dl_flt_element_handle };
    SvgFxProg *P = (SvgFxProg *)malloc(sizeof(SvgFxProg));
    if (!P) return -1;
    int hd = svg_filter_compile(&env, value, box, 16.0f, w, h, P) ? svg_render_put_fx(P, src, w, h) : -1;
    if (P->pending) t_flt_img_pend = true;
    svg_filter_prog_free(P);
    free(P);
    return hd;
}
/* (and its CSS mask on it: the mask's layers over the surface drawn by the GPU, the image of it in their coverage) */
static int dl_vec_mask(const char *value, const float fb0[4], const float sb0[4], const float vb0[4], const float sp[4], int w0, int h0, int src)
{
    LayoutContext *ctx = t_flt_ctx;
    int di = atoi(value);
    LayoutBox *eb = ctx ? css_layout_box_for_node(ctx, di) : NULL;
    if (!eb || !eb->s || w0 <= 0 || h0 <= 0 || !g_image_cache) return -1;
    float fb[4], sb[4], vb[4];
    for (int k = 0; k < 2; k++) {
        fb[k] = (fb0[k] - sp[2 + k]) / sp[k]; fb[2 + k] = fb0[2 + k] / sp[k];
        sb[k] = (sb0[k] - sp[2 + k]) / sp[k]; sb[2 + k] = sb0[2 + k] / sp[k];
        vb[k] = (vb0[k] - sp[2 + k]) / sp[k]; vb[2 + k] = vb0[2 + k] / sp[k];
    }
    float ux0 = -sp[2] / sp[0], uy0 = -sp[3] / sp[1];
    fb[0] -= ux0; sb[0] -= ux0; vb[0] -= ux0;
    fb[1] -= uy0; sb[1] -= uy0; vb[1] -= uy0;
    int w = (int)ceilf((float)w0 / sp[0]), h = (int)ceilf((float)h0 / sp[1]);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return -1;
    LayoutBox mb = *eb;
    LayoutStyle ms = *eb->s;
    mb.s = &ms;
    mb.x = sb[0]; mb.y = sb[1]; mb.width = sb[2]; mb.height = sb[3];
    ms.border_left = fb[0] - sb[0] > 0.0f ? fb[0] - sb[0] : 0.0;
    ms.border_top = fb[1] - sb[1] > 0.0f ? fb[1] - sb[1] : 0.0;
    ms.border_right = sb[0] + sb[2] - fb[0] - fb[2] > 0.0f ? sb[0] + sb[2] - fb[0] - fb[2] : 0.0;
    ms.border_bottom = sb[1] + sb[3] - fb[1] - fb[3] > 0.0f ? sb[1] + sb[3] - fb[1] - fb[3] : 0.0;
    mb.padding_left = mb.padding_top = mb.padding_right = mb.padding_bottom = 0.0;
    mb.margin_left = sb[0] - vb[0]; mb.margin_top = sb[1] - vb[1];
    mb.margin_right = vb[0] + vb[2] - sb[0] - sb[2]; mb.margin_bottom = vb[1] + vb[3] - sb[1] - sb[3];
    DisplayList dl;
    display_list_init(&dl);
    t_mk_svg = true;
    int hi = dl_layered_mask(ctx, &dl, &mb);
    t_mk_svg = false;
    bool any_img = false;
    for (int k = 0; hi >= 0 && k < dl.masks[hi].nstops && hi + 1 + k < dl.mask_count; k++) any_img |= dl.masks[hi + 1 + k].image_handle >= 0;
    if (hi < 0 || !any_img) {
        if (hi >= 0 && image_cache_has_pending(g_image_cache)) t_flt_img_pend = true;
        display_list_free(&dl);
        return -1;   /* (the mask ignored) */
    }
    int hd = -1;
    /* (its coverage: white through it, over transparency, drawn by the GPU) */
    if (dl_add_mask_cmd(&dl, DL_MASK_BEGIN, hi, &dl.masks[hi])) {
        DisplayMask hm = dl.masks[hi];
        display_list_add_rect(&dl, 0.0f, 0.0f, (float)w, (float)h, 1.0f, 1.0f, 1.0f, 1.0f);
        dl_add_mask_cmd(&dl, DL_MASK_END, hi, &hm);
        uint64_t hs = 1469598103934665603ull;
        const unsigned char *bp = (const unsigned char *)dl.cmds;
        for (size_t i = 0; i < (size_t)dl.count * sizeof(DisplayListCmd); i++) { hs ^= bp[i]; hs *= 1099511628211ull; }
        bp = (const unsigned char *)dl.masks;
        for (size_t i = 0; i < (size_t)dl.mask_count * sizeof(DisplayMask); i++) { hs ^= bp[i]; hs *= 1099511628211ull; }
        char key[80];
        snprintf(key, sizeof key, "cyber-svgmask:%016llx:%dx%d", (unsigned long long)hs, w, h);
        int mh = image_cache_put_dl(g_image_cache, key, w, h, &dl);
        if (mh >= 0) {
            /* (the image in the mask's coverage, the mask by user unit over the image's pixels) */
            SvgFxProg *P = (SvgFxProg *)calloc(1, sizeof(SvgFxProg));
            if (P) {
                P->nops = 2;
                TgFxOp *o = &P->ops[0];
                o->op = TG_FX_IMAGE;
                o->in1 = TG_FX_IN_IMAGE | (uint32_t)mh;
                o->in2 = TG_FX_IN_NONE;
                o->sub[2] = (float)w0; o->sub[3] = (float)h0;
                o->p[0] = 0.0f; o->p[1] = 0.0f; o->p[2] = (float)w * sp[0]; o->p[3] = (float)h * sp[1];
                o = &P->ops[1];
                o->op = TG_FX_COMPOSITE;
                o->in1 = TG_FX_IN_SOURCE;
                o->in2 = TG_FX_IN_RESULT + 0;
                o->sub[2] = (float)w0; o->sub[3] = (float)h0;
                o->p[0] = 1.0f;   /* (in) */
                hd = svg_render_put_fx(P, src, w0, h0);
                free(P);
            }
        }
    }
    if (image_cache_has_pending(g_image_cache)) t_flt_img_pend = true;
    display_list_free(&dl);
    return hd;
}

/* (the element `id` as an svg document of its own, in user space over w x h; malloc'ed, *n bytes) */
static char *dl_flt_element_svg(void *ud, const char *id, int w, int h, size_t *nout)
{
    LayoutContext *ctx = (LayoutContext *)ud;
    HtmlNode *n = ctx && ctx->doc ? html_document_get_element_by_id(ctx->doc, id) : NULL;
    if (!n) return NULL;
    int di = po_array_index_from_payload(&ctx->doc->array, n);
    if (di < 0) return NULL;
    SvgBuf b = { 0 };
    char head[160];
    snprintf(head, sizeof head, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\">", w, h);
    sb_puts(&b, head);
    LayoutContext *keep = t_svg_ctx;
    t_svg_ctx = ctx;
    svg_serialize(&ctx->doc->array, di, &b, false, (double)w, (double)h, NULL);
    t_svg_ctx = keep;
    sb_puts(&b, "</svg>");
    *nout = b.n;
    return b.s;
}

/* ---- CSS masks of several layers (composites, modes, mask elements) ----
 * A mask of kind 12 heads them: nstops its layers, each a mask of kind 13 right
 * after it, the top one first.  The rasterizers fold them per pixel. */
#define MK_LAYERS 8
typedef struct {
    char image[1024], mode[24], repeat[32], position[96], clip[24], origin[24], size[64], composite[16];
} MkLayer;
/* (the top level pieces of a comma list) */
static int mk_split(const char *v, char out[][1024], int cap)
{
    int n = 0, d = 0;
    size_t l = 0;
    char q = 0;
    for (const char *p = v; p && n < cap; p++) {
        char c = *p;
        if (q) { if (c == q) q = 0; }
        else if (c == '"' || c == '\'') q = c;
        else if (c == '(') d++;
        else if (c == ')') d--;
        if (c == 0 || (c == ',' && d == 0 && !q)) {
            out[n][l] = 0;
            n++;
            l = 0;
            if (!c) break;
            continue;
        }
        if (l + 1 < 1024) out[n][l++] = c;
    }
    return n;
}
static bool mk_is_box(const char *w)
{
    static const char *const b[] = { "border-box", "padding-box", "content-box", "fill-box", "stroke-box", "view-box", "margin-box", "border", "padding", "content" };
    for (size_t k = 0; k < sizeof b / sizeof b[0]; k++) if (!strcasecmp(w, b[k])) return true;
    return false;
}
/* (a layer's piece of the shorthand) */
static void mk_shorthand(const char *t, MkLayer *L)
{
    char word[1024];
    bool slash = false;
    int nbox = 0;
    for (const char *p = t; *p;) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        size_t l = 0;
        int d = 0;
        if (*p == '/') { slash = true; p++; continue; }
        while (*p && (d > 0 || (!isspace((unsigned char)*p) && *p != '/'))) {
            if (*p == '(') d++;
            else if (*p == ')') d--;
            if (l + 1 < sizeof word) word[l++] = *p;
            p++;
        }
        word[l] = 0;
        if (!strcasecmp(word, "none") || strchr(word, '(')) {
            /* (a position's calc() is rare in this shorthand: a function is the image) */
            snprintf(L->image, sizeof L->image, "%s", word);
        }
        else if (!strcasecmp(word, "alpha") || !strcasecmp(word, "luminance") || !strcasecmp(word, "match-source")) snprintf(L->mode, sizeof L->mode, "%s", word);
        else if (!strcasecmp(word, "add") || !strcasecmp(word, "subtract") || !strcasecmp(word, "intersect") || !strcasecmp(word, "exclude")) snprintf(L->composite, sizeof L->composite, "%s", word);
        else if (!strcasecmp(word, "repeat") || !strcasecmp(word, "no-repeat") || !strcasecmp(word, "repeat-x") || !strcasecmp(word, "repeat-y") || !strcasecmp(word, "space") || !strcasecmp(word, "round")) {
            size_t rl = strlen(L->repeat);
            snprintf(L->repeat + rl, sizeof L->repeat - rl, "%s%s", rl ? " " : "", word);
        }
        else if (!strcasecmp(word, "no-clip")) snprintf(L->clip, sizeof L->clip, "no-clip");
        else if (mk_is_box(word)) {
            if (nbox == 0) { snprintf(L->origin, sizeof L->origin, "%s", word); if (!L->clip[0]) snprintf(L->clip, sizeof L->clip, "%s", word); }
            else snprintf(L->clip, sizeof L->clip, "%s", word);
            nbox++;
        }
        else if (slash) { size_t rl = strlen(L->size); snprintf(L->size + rl, sizeof L->size - rl, "%s%s", rl ? " " : "", word); }
        else { size_t rl = strlen(L->position); snprintf(L->position + rl, sizeof L->position - rl, "%s%s", rl ? " " : "", word); }
    }
}
static int mk_layers(const LayoutStyle *s, MkLayer *out)
{
    static __thread char parts[MK_LAYERS][1024];
    memset(out, 0, sizeof(MkLayer) * MK_LAYERS);
    int n = 0;
    if (s->mk_text[8]) {
        n = mk_split(s->mk_text[8], parts, MK_LAYERS);
        for (int k = 0; k < n; k++) mk_shorthand(parts[k], &out[k]);
    }
    if (s->mk_text[0]) {
        int ni = mk_split(s->mk_text[0], parts, MK_LAYERS);
        n = ni;
        for (int k = 0; k < ni; k++) { char *q = parts[k]; while (isspace((unsigned char)*q)) q++; snprintf(out[k].image, sizeof out[k].image, "%s", q); }
    }
    /* the longhands, cycled over the images */
#define MK_LONG(idx, field)                                                                                 \
    if (s->mk_text[idx]) {                                                                                  \
        int nv = mk_split(s->mk_text[idx], parts, MK_LAYERS);                                               \
        for (int k = 0; nv > 0 && k < n; k++) { char *q = parts[k % nv]; while (isspace((unsigned char)*q)) q++; snprintf(out[k].field, sizeof out[k].field, "%s", q); } \
    }
    MK_LONG(1, mode) MK_LONG(2, repeat) MK_LONG(3, position) MK_LONG(4, clip) MK_LONG(5, origin) MK_LONG(6, size) MK_LONG(7, composite)
#undef MK_LONG
    return n;
}
/* (a comma outside parentheses: more than one layer) */
static bool mk_top_comma(const char *t)
{
    int d = 0;
    for (; *t; t++) {
        if (*t == '(') d++;
        else if (*t == ')') d--;
        else if (*t == ',' && d <= 0) return true;
    }
    return false;
}
/* (a layered mask for this box: an image of its own that isn't none) */
static bool dl_mask_is_layered(const LayoutBox *box)
{
    const LayoutStyle *s = box->s;
    /* (one plain layer is a mask of kind 1 or 2, far cheaper on real pages: YouTube has
     * them in numbers.  Several layers, a composite or mode, a mask element: only here) */
    {
        const char *im = s->mk_text[0] ? s->mk_text[0] : s->mk_text[8];
        bool hard = !im || mk_top_comma(im) || strstr(im, "url(#") != NULL || strstr(im, ".svg#") != NULL || s->mk_text[7] || s->mk_text[1] || s->mk_text[4] || s->mk_text[5];
        if (im && !s->mk_text[0] && (strstr(im, "luminance") || strstr(im, "subtract") || strstr(im, "intersect") || strstr(im, "exclude"))) hard = true;
        /* (a gradient's own commas are not layers) */
        if (im && !s->mk_text[0] && (strstr(im, "-box") || strstr(im, "no-clip"))) hard = true;
        if (s->mk_text[2] && (strstr(s->mk_text[2], "space") || strstr(s->mk_text[2], "round"))) hard = true;
        /* (a gradient other than a plain linear one: rasterized here) */
        if (im && (strstr(im, "radial-gradient(") || strstr(im, "conic-gradient(") || strstr(im, "repeating-"))) hard = true;
        if (s->mk_text[6] && strstr(s->mk_text[6], "auto") && strchr(s->mk_text[6] + strspn(s->mk_text[6], " "), ' ')) hard = true;
        if (!hard) return false;
    }
    return (s->mk_text[0] || s->mk_text[8]) && (s->mask_kind || (s->mk_text[0] && strchr(s->mk_text[0], '(')) || (s->mk_text[8] && strchr(s->mk_text[8], '(')));
}
static __thread bool t_area_vb_on;   /* (view-box: a foreignObject's svg viewport, t_area_vb) */
static __thread float t_area_vb[4];
static void mk_box_rect(const LayoutBox *b, const char *name, double dflt_border, double r[4])
{
    (void)dflt_border;
    if (t_area_vb_on && name && !strcasecmp(name, "view-box")) { for (int k = 0; k < 4; k++) r[k] = t_area_vb[k]; return; }
    if (t_mk_svg && name && name[0]) {
        if (!strcasecmp(name, "view-box")) name = "margin-box";
        else if (!strcasecmp(name, "fill-box") || !strcasecmp(name, "content-box") || !strcasecmp(name, "padding-box")) name = "content-box";
        else name = "border-box";
    }
    double bl = b->s->border_left, bt = b->s->border_top, br = b->s->border_right, bb = b->s->border_bottom;
    r[0] = b->x; r[1] = b->y; r[2] = b->width; r[3] = b->height;
    if (!name || !name[0] || !strcasecmp(name, "border-box") || !strcasecmp(name, "stroke-box") || !strcasecmp(name, "view-box") || !strcasecmp(name, "border")) return;
    if (!strcasecmp(name, "margin-box")) { r[0] -= b->margin_left; r[1] -= b->margin_top; r[2] += b->margin_left + b->margin_right; r[3] += b->margin_top + b->margin_bottom; return; }
    r[0] += bl; r[1] += bt; r[2] -= bl + br; r[3] -= bt + bb;
    if (!strcasecmp(name, "padding-box") || !strcasecmp(name, "padding")) return;
    r[0] += b->padding_left; r[1] += b->padding_top; r[2] -= b->padding_left + b->padding_right; r[3] -= b->padding_top + b->padding_bottom;
}
static double mk_len(const char *w, double base, double fs)
{
    char *e;
    double d = strtod(w, &e);
    if (e == w) return 0.0;
    if (*e == '%') return d / 100.0 * base;
    if (!strncasecmp(e, "em", 2)) return d * fs;
    return d;
}
/* (background-position's grammar: one to four words: where the image's corner goes) */
static void mk_position(const char *t, double aw, double ah, double tw, double th, double fs, double *ox, double *oy)
{
    char w[4][32];
    int n = 0;
    const char *p = t;
    while (n < 4) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        size_t l = 0;
        while (*p && !isspace((unsigned char)*p)) { if (l < 31) w[n][l++] = *p; p++; }
        w[n++][l] = 0;
    }
    double x = 0.0, y = 0.0;
    double fx = aw - tw, fy = ah - th;
    #define ISX(s) (!strcasecmp(s, "left") || !strcasecmp(s, "right"))
    #define ISY(s) (!strcasecmp(s, "top") || !strcasecmp(s, "bottom"))
    #define ISC(s) (!strcasecmp(s, "center"))
    #define KWV(s, f) (!strcasecmp(s, "left") || !strcasecmp(s, "top") ? 0.0 : !strcasecmp(s, "right") || !strcasecmp(s, "bottom") ? (f) : (f) / 2.0)
    #define LENV(s, f) (s[strlen(s) - 1] == '%' ? strtod(s, NULL) / 100.0 * (f) : mk_len(s, 0.0, fs))
    if (n == 1) {
        if (ISY(w[0])) { y = KWV(w[0], fy); x = fx / 2.0; }
        else if (ISX(w[0]) || ISC(w[0])) { x = KWV(w[0], fx); y = fy / 2.0; }
        else { x = LENV(w[0], fx); y = fy / 2.0; }
    } else if (n == 2) {
        const char *a = w[0], *b = w[1];
        if (ISY(a) || ISX(b)) { const char *t2 = a; a = b; b = t2; }
        x = ISX(a) || ISC(a) ? KWV(a, fx) : LENV(a, fx);
        y = ISY(b) || ISC(b) ? KWV(b, fy) : LENV(b, fy);
    } else if (n >= 3) {
        /* (edge offset pairs) */
        int k = 0;
        for (int side = 0; side < 2 && k < n; side++) {
            const char *kw = w[k++];
            const char *off = k < n && !ISX(w[k]) && !ISY(w[k]) && !ISC(w[k]) ? w[k++] : NULL;
            bool horiz = ISX(kw) || (ISC(kw) && side == 0);
            double f = horiz ? fx : fy, v = KWV(kw, f);
            if (off) {
                double o = LENV(off, f);
                v += !strcasecmp(kw, "right") || !strcasecmp(kw, "bottom") ? -o : o;
            }
            if (horiz) x = v; else y = v;
        }
    }
    *ox = x; *oy = y;
}
/* A mask element's content over w x h (user space from the box's corner), straight RGBA;
 * vec: recorded for the GPU instead (*vec, *vn: svg_render_vec's), NULL returned. */
static __thread bool t_mk_ext;   /* (the mask element in another document) */
static __thread double t_mk_ux, t_mk_uy;   /* (user space content: its origin's offset from the box's corner, t_mk_svg's) */
static uint8_t *mk_mask_element(LayoutContext *ctx, HtmlNode *mn, const LayoutBox *box, int w, int h, uint8_t **vec, size_t *vn)
{
    SvgBuf b = { 0 };
    char head[256];
    const char *cu = node_attribute_value(mn, "maskContentUnits");
    bool obb = cu && !strcasecmp(cu, "objectBoundingBox");
    {
        double kx = obb ? 1.0 / (box->width > 0 ? box->width : 1.0) : 1.0, ky = obb ? 1.0 / (box->height > 0 ? box->height : 1.0) : 1.0;
        double ox = obb ? 0.0 : t_mk_ux, oy = obb ? 0.0 : t_mk_uy;
        snprintf(head, sizeof head, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"%f %f %f %f\">", w, h, (-256.0 + ox) * kx, (-256.0 + oy) * ky, w * kx, h * ky);
    }
    sb_puts(&b, head);
    LayoutContext *keep = t_svg_ctx;
    t_svg_ctx = t_mk_ext ? NULL : ctx;   /* (another document's: its nodes not the layout's) */
    for (HtmlNode *k = html_node_first_child(ctx->doc, mn); k; k = html_node_next_sibling(ctx->doc, k)) {
        if (k->type != HTML_NODE_ELEMENT) continue;
        svg_serialize(&ctx->doc->array, po_array_index_from_payload(&ctx->doc->array, k), &b, false, w, h, NULL);
    }
    t_svg_ctx = keep;
    sb_puts(&b, "</svg>");
    if (!b.s) return NULL;
    int pw = 0, ph = 0;
    bool vok = svg_render_vec(b.s, b.n, w, h, 0x000000ff, dl_svg_put_image, NULL, vec, vn, &pw, &ph) && pw == w && ph == h;
    if (!vok) { free(*vec); *vec = NULL; }
    free(b.s);
    return NULL;
}
#define MK_FAR 400000.0f
/* (a mask element's mask-type from the style rules: the last said) */
static void mk_type_decl(void *ud, const char *prop, const char *value, bool important)
{
    (void)important;
    if (prop && value && !strcasecmp(prop, "mask-type")) snprintf((char *)ud, 16, "%s", value);
}
static uint64_t mk_mix(uint64_t h, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
/* (the image cache's pixels under key: their handle, -1 while there are none) */
static int mk_texture(const char *key, int w, int h)
{
    int iw = 0, ih = 0, ich = 0;
    uint8_t *px = NULL;
    int hd = image_cache_request(g_image_cache, key, w, h);
    (void)ich; (void)px;
    return hd >= 0 && image_cache_ready(g_image_cache, hd, &iw, &ih) ? hd : -1;
}
/* One layer as a mask of kind 13: its image's handle (-1: transparent), the first
 * tile's place in ix.., the step from tile to tile in rx[0], rx[1] (repeat: bit 1
 * across, bit 2 down), what it is clipped to in x.., angle_deg 1 for luminance,
 * nstops its operator (1 add, 2 subtract, 3 intersect, 4 exclude). */
static void mk_layer_mask(LayoutContext *ctx, const LayoutBox *box, const MkLayer *L, DisplayMask *m)
{
    memset(m, 0, sizeof *m);
    m->kind = 13;
    m->image_handle = -1;
    m->nstops = !strcasecmp(L->composite, "subtract") ? 2 : !strcasecmp(L->composite, "intersect") ? 3 : !strcasecmp(L->composite, "exclude") ? 4 : 1;
    const char *img = L->image;
    while (isspace((unsigned char)*img)) img++;
    if (!*img || !strcasecmp(img, "none")) return;   /* (transparent) */
    double org[4], clp[4];
    mk_box_rect(box, L->origin, 1, org);
    bool no_clip = !strcasecmp(L->clip, "no-clip");
    mk_box_rect(box, L->clip[0] && !no_clip ? L->clip : "border-box", 1, clp);
    double fs = box->s->font_size > 0 ? box->s->font_size : 16.0;
    /* url(#id): a mask element, drawn once to a texture over the box and 256 px around */
    if (!strncasecmp(img, "url(", 4)) {
        const char *q = img + 4;
        while (*q == ' ' || *q == '"' || *q == '\'') q++;
        /* (url(file.svg#id): that document's mask element) */
        HtmlDocument *doc0_ = ctx->doc;
        char extid_[160] = "";
        {
            const char *h_ = strchr(q, '#'), *c_ = strchr(q, ')');
            if (*q != '#' && h_ && (!c_ || h_ < c_) && h_ - q < 900) {
                char u_[1024];
                memcpy(u_, q, (size_t)(h_ - q));
                u_[h_ - q] = 0;
                HtmlDocument *xd_ = dl_flt_ext_doc((void *)ctx, u_, "");
                if (!xd_) return;
                snprintf(extid_, sizeof extid_, "%s", h_);
                {
                    /* (only a mask element: anything else, the file as an image) */
                    char id2_[160];
                    size_t l2_ = 0;
                    for (const char *z = extid_ + 1; *z && *z != ')' && *z != '"' && *z != '\'' && *z != ' ' && l2_ + 1 < sizeof id2_; z++) id2_[l2_++] = *z;
                    id2_[l2_] = 0;
                    HtmlNode *xm_ = html_document_get_element_by_id(xd_, id2_);
                    if (xm_ && xm_->tag_name && !strcasecmp(xm_->tag_name, "mask")) { ctx->doc = xd_; q = extid_; }
                }
            }
        }
        if (*q == '#') {
            char id[128];
            size_t l = 0;
            q++;
            while (*q && *q != ')' && *q != '"' && *q != '\'' && *q != ' ' && l + 1 < sizeof id) id[l++] = *q++;
            id[l] = 0;
            HtmlNode *mn = ctx->doc ? html_document_get_element_by_id(ctx->doc, id) : NULL;
            if (!mn || !mn->tag_name || strcasecmp(mn->tag_name, "mask")) { ctx->doc = doc0_; return; }
            int bw = (int)ceil(box->width), bh = (int)ceil(box->height);
            /* (an SVG element's user space: its viewport's, the margin box's corner (dl_vec_mask), not its box's -- Electrek's
             * logo, a gradient path from -246 masked to the letters, was masked off the picture) */
            double usx = t_mk_svg ? box->x - box->margin_left : box->x, usy = t_mk_svg ? box->y - box->margin_top : box->y;
            /* (its region: -10%, 120% of the box unless it says, in the box's terms or user space) */
            const char *mu = node_attribute_value(mn, "maskUnits");
            bool user = mu && !strcasecmp(mu, "userSpaceOnUse");
            double rx = -0.1 * box->width, ry = -0.1 * box->height, rw = 1.2 * box->width, rh = 1.2 * box->height;
            const char *v;
            #define MKR(name, var, base2) if ((v = node_attribute_value(mn, name)) != NULL) { char *e; double d = strtod(v, &e); if (e != v) var = *e == '%' ? d / 100.0 * (base2) : user ? d : d * (base2); }
            MKR("x", rx, box->width) MKR("y", ry, box->height) MKR("width", rw, box->width) MKR("height", rh, box->height)
            #undef MKR
            int mw = bw + 512, mh = bh + 512;
            if (mw > 8192 || mh > 8192 || rw <= 0.0 || rh <= 0.0) { ctx->doc = doc0_; return; }
            /* (the texture's name: the element's subtree and the box's size) */
            uint64_t hs = 1469598103934665603ull;
            {
                float bx[4] = { (float)box->width, (float)box->height, (float)(box->x - usx), (float)(box->y - usy) };
                hs = mk_mix(hs, bx, sizeof bx);
                HtmlNode *walk[64];
                int w = 0;
                walk[w++] = mn;
                while (w > 0) {
                    HtmlNode *e = walk[--w];
                    if (e->tag_name) hs = mk_mix(hs, e->tag_name, strlen(e->tag_name));
                    for (HtmlAttribute *a = e->attributes; a; a = a->next) {
                        if (a->name) hs = mk_mix(hs, a->name, strlen(a->name));
                        if (a->value) hs = mk_mix(hs, a->value, strlen(a->value));
                    }
                    for (HtmlNode *c = html_node_first_child(ctx->doc, e); c; c = html_node_next_sibling(ctx->doc, c))
                        if (c->type == HTML_NODE_ELEMENT && w < 64) walk[w++] = c;
                }
            }
            char key[80];
            snprintf(key, sizeof key, "cyber-mke:%016llx:%dx%d", (unsigned long long)hs, mw, mh);
            /* (images on their way: this frame's, not to be kept; the build after they're in keeps it) */
            bool busy = image_cache_has_pending(g_image_cache);
            if (busy) { static unsigned mk_seq; size_t kl = strlen(key); snprintf(key + kl, sizeof key - kl, "p%u", ++mk_seq); }
            if (busy || image_cache_status(g_image_cache, key) != 1) {
                t_mk_ext = ctx->doc != doc0_;
                uint8_t *vec = NULL;
                size_t vn = 0;
                t_mk_ux = box->x - usx; t_mk_uy = box->y - usy;
                uint8_t *px = mk_mask_element(ctx, mn, box, mw, mh, &vec, &vn);
                t_mk_ux = t_mk_uy = 0.0;
                t_mk_ext = false;
                if (!px && !vec) { ctx->doc = doc0_; return; }
                if (vec) image_cache_put_vec(g_image_cache, key, mw, mh, vec, vn);
                else image_cache_put_rgba(g_image_cache, key, mw, mh, px);
                free(px);
                free(vec);
            }
            const char *mt = node_attribute_value(mn, "mask-type");
            char mtc[16] = "";
            if (ctx->doc == doc0_) css_layout_dom_cascade(ctx, po_array_index_from_payload(&ctx->doc->array, mn), -1, mk_type_decl, mtc);
            if (mtc[0]) { char *e = mtc + strlen(mtc); while (e > mtc && isspace((unsigned char)e[-1])) *--e = 0; mt = mtc; }
            bool alpha = (mt && !strcasecmp(mt, "alpha")) || !strcasecmp(L->mode, "alpha");
            if (!strcasecmp(L->mode, "luminance")) alpha = false;
            m->image_handle = mk_texture(key, mw, mh);
            m->ix = (float)(box->x - 256.0); m->iy = (float)(box->y - 256.0); m->iw = (float)mw; m->ih = (float)mh;
            m->x = (float)((user ? usx : box->x) + rx); m->y = (float)((user ? usy : box->y) + ry); m->w = (float)rw; m->h = (float)rh;
            m->angle_deg = alpha ? 0.0f : 1.0f;
            { ctx->doc = doc0_; return; }
        }
        ctx->doc = doc0_;
    }
    /* the size: natural, or by mask-size */
    double aw0 = org[2], ah0 = org[3];
    double nw = 0.0, nh = 0.0, ratio = 0.0;
    bool is_grad = !strncasecmp(img, "linear-gradient", 15) || !strncasecmp(img, "radial-gradient", 15) || !strncasecmp(img, "conic-gradient", 14) || !strncasecmp(img, "repeating-", 10);
    char url[1024] = "";
    if (!is_grad) {
        if (strncasecmp(img, "url(", 4)) return;
        const char *q = img + 4;
        while (*q == ' ' || *q == '"' || *q == '\'') q++;
        size_t l = 0;
        while (*q && *q != ')' && *q != '"' && *q != '\'' && l + 1 < sizeof url) url[l++] = *q++;
        url[l] = 0;
        unsigned dims = 0;
        float rt = 0.0f;
        int iw = 0, ih = 0;
        if (image_cache_natural_size(g_image_cache, url, &iw, &ih) && iw > 0 && ih > 0) { nw = iw; nh = ih; }
        if (image_cache_intrinsic(g_image_cache, url, &dims, &rt)) {
            if ((dims & 4) && rt > 0.0f) ratio = rt;
            if (!(dims & 1)) nw = 0.0;
            if (!(dims & 2)) nh = 0.0;
        }
        if (ratio <= 0.0 && nw > 0.0 && nh > 0.0) ratio = nw / nh;
    }
    /* mask-size */
    double tw = -1.0, th = -1.0;
    {
        char a[32] = "", b[32] = "";
        sscanf(L->size, "%31s %31s", a, b);
        if (!strcasecmp(a, "cover") || !strcasecmp(a, "contain")) {
            bool cover = !strcasecmp(a, "cover");
            if (ratio <= 0.0) { tw = aw0; th = ah0; }
            else if ((aw0 / ratio > ah0) == cover) { tw = aw0; th = aw0 / ratio; }
            else { th = ah0; tw = ah0 * ratio; }
        } else {
            if (a[0] && strcasecmp(a, "auto")) tw = mk_len(a, aw0, fs);
            if (b[0] && strcasecmp(b, "auto")) th = mk_len(b, ah0, fs);
            if (tw < 0.0 && th < 0.0) {
                tw = nw > 0.0 ? nw : (nh > 0.0 && ratio > 0.0 ? nh * ratio : -1.0);
                th = nh > 0.0 ? nh : (nw > 0.0 && ratio > 0.0 ? nw / ratio : -1.0);
                if (tw < 0.0 && th < 0.0) {
                    if (ratio > 0.0) { if (aw0 / ratio > ah0) { th = ah0; tw = ah0 * ratio; } else { tw = aw0; th = aw0 / ratio; } }
                    else { tw = aw0; th = ah0; }
                }
            } else if (tw < 0.0) tw = ratio > 0.0 ? th * ratio : nw > 0.0 ? nw : aw0;
            else if (th < 0.0) th = ratio > 0.0 ? tw / ratio : nh > 0.0 ? nh : ah0;
        }
    }
    if (tw <= 0.0 || th <= 0.0) return;
    /* mask-repeat */
    int rx = 1, ry = 1;   /* 0 no, 1 repeat, 2 space, 3 round */
    {
        char a[16] = "", b[16] = "";
        sscanf(L->repeat, "%15s %15s", a, b);
        if (!strcasecmp(a, "repeat-x")) { rx = 1; ry = 0; }
        else if (!strcasecmp(a, "repeat-y")) { rx = 0; ry = 1; }
        else if (a[0]) {
            rx = !strcasecmp(a, "no-repeat") ? 0 : !strcasecmp(a, "space") ? 2 : !strcasecmp(a, "round") ? 3 : 1;
            const char *bb = b[0] ? b : a;
            ry = !strcasecmp(bb, "no-repeat") ? 0 : !strcasecmp(bb, "space") ? 2 : !strcasecmp(bb, "round") ? 3 : 1;
        }
    }
    if (rx == 3) { double c = fmax(1.0, round(aw0 / tw)); double was = tw; tw = aw0 / c; if (ry != 3 && !L->size[0] && ratio > 0.0) th = th * tw / was; }
    if (ry == 3) { double c = fmax(1.0, round(ah0 / th)); th = ah0 / c; }
    double ox = 0.0, oy = 0.0;
    mk_position(L->position[0] ? L->position : "0 0", aw0, ah0, tw, th, fs, &ox, &oy);
    double sx = tw, sy = th;
    if (rx == 2) { int c = (int)floor(aw0 / tw); if (c >= 2) { sx = (aw0 - c * tw) / (c - 1) + tw; ox = 0.0; } else rx = 0; }
    if (ry == 2) { int c = (int)floor(ah0 / th); if (c >= 2) { sy = (ah0 - c * th) / (c - 1) + th; oy = 0.0; } else ry = 0; }
    ox += org[0]; oy += org[1];
    int pw = (int)ceil(tw), ph = (int)ceil(th);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > 8192 || ph > 8192) return;
    if (is_grad) {
        /* (a gradient: drawn once at the tile's size, kept under its text's name) */
        char key[200];
        t_grad_em = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
        grad_units_for(ctx, box);
        snprintf(key, sizeof key, "cyber-mkg:%016llx:%dx%d:%g:%g:%g:%g:%g", (unsigned long long)mk_mix(1469598103934665603ull, img, strlen(img)), pw, ph,
                 t_grad_em, t_grad_lh, t_grad_vw, t_grad_vh, t_grad_cw);
        if (image_cache_status(g_image_cache, key) != 1) {
            if (!grad_put_gpu(img, pw, ph, key)) return;
        }
        m->image_handle = mk_texture(key, pw, ph);
    } else {
        m->image_handle = mk_texture(url, pw, ph);
    }
    m->ix = (float)ox; m->iy = (float)oy; m->iw = (float)tw; m->ih = (float)th;
    m->repeat = (rx ? 1 : 0) | (ry ? 2 : 0);
    m->rx[0] = (float)sx; m->rx[1] = (float)sy;
    if (no_clip) { m->x = -MK_FAR; m->y = -MK_FAR; m->w = 2.0f * MK_FAR; m->h = 2.0f * MK_FAR; }
    else { m->x = (float)clp[0]; m->y = (float)clp[1]; m->w = (float)(clp[2] > 0.0 ? clp[2] : 0.0); m->h = (float)(clp[3] > 0.0 ? clp[3] : 0.0); }
    m->angle_deg = !strcasecmp(L->mode, "luminance") ? 1.0f : 0.0f;
}
/* The box's mask as a header and its layers: the header's index, -1 none.  (Its
 * region is everything: what the subtree paints outside every layer's clip is gone.) */
static int dl_layered_mask(LayoutContext *ctx, DisplayList *dl, const LayoutBox *box)
{
    static __thread MkLayer L[MK_LAYERS];
    if (!g_image_cache) return -1;
    int nl = mk_layers(box->s, L);
    if (nl <= 0) return -1;
    /* (a layer's image still loading: the whole element hidden until it comes, as browsers do) */
    for (int k = 0; k < nl; k++) {
        const char *u0 = strstr(L[k].image, "url(");
        if (!u0 || L[k].image != u0) continue;
        char u[1024];
        const char *p = u0 + 4;
        while (*p == ' ') p++;
        char qc = (*p == '"' || *p == '\'') ? *p++ : 0;
        size_t ul = 0;
        while (p[ul] && (qc ? p[ul] != qc : p[ul] != ')') && ul + 1 < sizeof u) { u[ul] = p[ul]; ul++; }
        u[ul] = 0;
        if (!ul || u[0] == '#' || strchr(u, '#')) continue;
        char *abs = dl_resolve_url(ctx->base_url, u);
        int st = image_cache_status(g_image_cache, abs ? abs : u);
        free(abs);
        if (st == 0) {
            DisplayMask t;
            memset(&t, 0, sizeof t);
            t.kind = 1;
            t.image_handle = -1;
            t.x = (float)box->x; t.y = (float)box->y; t.w = (float)box->width; t.h = (float)box->height;
            return dl_add_mask(dl, &t);
        }
    }
    DisplayMask h;
    memset(&h, 0, sizeof h);
    h.kind = 12;
    h.image_handle = -1;
    h.x = -MK_FAR; h.y = -MK_FAR; h.w = 2.0f * MK_FAR; h.h = 2.0f * MK_FAR;
    h.nstops = nl;
    int hi = dl_add_mask(dl, &h);
    for (int k = 0; hi >= 0 && k < nl; k++) {
        DisplayMask m;
        mk_layer_mask(ctx, box, &L[k], &m);
        if (dl_add_mask(dl, &m) < 0) { dl->mask_count = hi; hi = -1; }
    }
    return hi;
}

/* ---- frames' display lists, by their <iframe> ---- */
typedef struct { uint32_t node; DisplayList dl; float sx, sy, z; } DlFrameEntry;   /* (sx, sy: the frame's window scrolled that far) */
static DlFrameEntry g_dl_frames[64];
static int g_dl_nframes;
void display_list_frames_clear(void)
{
    for (int k = 0; k < g_dl_nframes; k++) display_list_free(&g_dl_frames[k].dl);
    g_dl_nframes = 0;
}
void display_list_frame_set(uint32_t node, const DisplayList *src, float sx, float sy, float zoom)
{
    if (!src || g_dl_nframes >= 64) return;
    DlFrameEntry *e = &g_dl_frames[g_dl_nframes];
    display_list_init(&e->dl);
    e->node = node;
    e->sx = sx;
    e->sy = sy;
    e->z = zoom > 0.0f ? zoom : 1.0f;
    if (src->count > 0 && !display_list_reserve(&e->dl, src->count)) return;
    if (src->count > 0) memcpy(e->dl.cmds, src->cmds, (size_t)src->count * sizeof(DisplayListCmd));
    e->dl.count = src->count;
    /* (its layers' marks are the frame's own: fixed to the frame's viewport, which scrolls with the
     * page, and its animations' and slots' numbers in the frame's tables, not the page's; left on,
     * the tab moved a YouTube embed's fixed player into the page's fixed layer, pinned to the
     * window while theverge.com scrolled) */
    for (int k = 0; k < e->dl.count; k++) e->dl.cmds[k].fix = e->dl.cmds[k].comp = e->dl.cmds[k].slot = 0;
    for (int k = 0; k < src->mask_count; k++) dl_add_mask(&e->dl, &src->masks[k]);
    g_dl_nframes++;
}
static bool dl_frame_has(uint32_t node)
{
    for (int k = 0; k < g_dl_nframes; k++) if (g_dl_frames[k].node == node) { dlp_dyn("frame"); return true; }
    return false;
}
static bool dl_put_xform(DisplayList *dl, const float xf[6]);
static void dl_clip_range(DisplayList *dl, int from, const float clip[4]);
/* (a zoomed iframe's frame: its commands in its own CSS pixels from the content box's
 * corner, under a scale about that corner; the transform around them put back after) */
static void dl_emit_frame_zoomed(DisplayList *dl, const LayoutBox *box, const DlFrameEntry *e, float cx0, float cy0)
{
    float z = e->z, ox = cx0 - e->sx, oy = cy0 - e->sy;
    float outer[6] = { 1, 0, 0, 1, 0, 0 };
    for (int k = dl->count - 1; k >= 0; k--) if (dl->cmds[k].type == DL_XFORM) { memcpy(outer, dl->cmds[k].u.xf, sizeof outer); break; }
    /* (S: p -> z (p - c) + c; then the outer transform) */
    float S[6] = { z, 0, 0, z, cx0 - z * cx0, cy0 - z * cy0 };
#define XMUL(A, B, O) do { float o_[6] = { A[0] * B[0] + A[2] * B[1], A[1] * B[0] + A[3] * B[1], A[0] * B[2] + A[2] * B[3], A[1] * B[2] + A[3] * B[3], \
                                           A[0] * B[4] + A[2] * B[5] + A[4], A[1] * B[4] + A[3] * B[5] + A[5] }; memcpy(O, o_, sizeof o_); } while (0)
    float OS[6];
    XMUL(outer, S, OS);
    int from = dl->count, mbase = dl->mask_count;
    for (int k = 0; k < e->dl.mask_count; k++) {
        DisplayMask m = e->dl.masks[k];
        m.x += ox; m.y += oy;
        if (m.kind == 1 || m.iw > 0.0f) { m.ix += ox; m.iy += oy; }
        dl_mask_move_clip(&m, ox, oy);
        dl_add_mask(dl, &m);
    }
    if (!display_list_reserve(dl, e->dl.count + 2)) return;
    dl_put_xform(dl, OS);
    for (int k = 0; k < e->dl.count; k++) {
        DisplayListCmd c = e->dl.cmds[k];
        if (c.type == DL_MASK_BEGIN || c.type == DL_MASK_END) c.u.mask_index += mbase;
        if (c.type == DL_XFORM) {
            float *m = c.u.xf;
            m[4] += ox - (m[0] * ox + m[2] * oy);
            m[5] += oy - (m[1] * ox + m[3] * oy);
            float r[6];
            XMUL(OS, m, r);
            memcpy(m, r, sizeof r);
        } else {
            c.x += ox; c.y += oy;
            if (c.type == DL_BORDER) { c.u.border.x += ox; c.u.border.y += oy; }
        }
        if (!display_list_reserve(dl, 2)) return;
        dl->cmds[dl->count++] = c;
    }
#undef XMUL
    float clip[4] = { cx0, cy0, cx0 + (float)box->content_width / z, cy0 + (float)box->content_height / z };
    dl_clip_range(dl, from + 1, clip);
    dl_put_xform(dl, outer);
}
/* (the frame's commands at the iframe's content box, within it) */
static void dl_emit_frame(DisplayList *dl, const LayoutBox *box, uint32_t node)
{
    const DlFrameEntry *e = NULL;
    for (int k = 0; k < g_dl_nframes && !e; k++) if (g_dl_frames[k].node == node) e = &g_dl_frames[k];
    if (!e || !e->dl.count) return;
    float cx0 = (float)(box->x + box->s->border_left + box->padding_left), cy0 = (float)(box->y + box->s->border_top + box->padding_top);
    float ox = cx0 - e->sx, oy = cy0 - e->sy;   /* (scrolled: its content that much up and left) */
    float z = e->z;
    if (z != 1.0f) { dl_emit_frame_zoomed(dl, box, e, cx0, cy0); return; }
    int from = dl->count, mbase = dl->mask_count;
    for (int k = 0; k < e->dl.mask_count; k++) {
        DisplayMask m = e->dl.masks[k];
        m.x += ox; m.y += oy;
        if (m.kind == 1 || m.iw > 0.0f) { m.ix += ox; m.iy += oy; }
        dl_mask_move_clip(&m, ox, oy);
        dl_add_mask(dl, &m);
    }
    if (!display_list_reserve(dl, e->dl.count)) return;
    for (int k = 0; k < e->dl.count; k++) {
        DisplayListCmd c = e->dl.cmds[k];
        if (c.type == DL_MASK_BEGIN || c.type == DL_MASK_END) c.u.mask_index += mbase;
        if (c.type == DL_XFORM) {
            /* (about the frame's origin: p -> M(p - o) + o) */
            float *m = c.u.xf;
            m[4] += ox - (m[0] * ox + m[2] * oy);
            m[5] += oy - (m[1] * ox + m[3] * oy);
        } else {
            c.x += ox; c.y += oy;
            if (c.type == DL_BORDER) { c.u.border.x += ox; c.u.border.y += oy; }
        }
        dl->cmds[dl->count++] = c;
    }
    float clip[4] = { cx0, cy0, cx0 + (float)box->content_width, cy0 + (float)box->content_height };
    dl_clip_range(dl, from, clip);
}

static bool dl_cv_applies(const LayoutContext *ctx, int i);
/* (a space separator (Zs) or tab at s: its length in bytes; 0: not one) */
static size_t dl_zs_len(const char *s, size_t n, bool ascii)
{
    const unsigned char *p = (const unsigned char *)s;
    if (n >= 1 && (p[0] == ' ' || p[0] == '\t')) return ascii ? 1 : 0;
    if (n >= 2 && p[0] == 0xC2 && p[1] == 0xA0) return 2;
    if (n >= 3 && p[0] == 0xE1 && p[1] == 0x9A && p[2] == 0x80) return 3;   /* (U+1680) */
    if (n >= 3 && p[0] == 0xE2 && p[1] == 0x80 && (p[2] <= 0x8A || p[2] == 0xAF)) return 3;   /* (U+2000-200A, 202F) */
    if (n >= 3 && p[0] == 0xE2 && p[1] == 0x81 && p[2] == 0x9F) return 3;   /* (U+205F) */
    if (n >= 3 && p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x80) return 3;   /* (U+3000) */
    return 0;
}
static __thread int t_caret_box = -1;   /* (a block caret's text: its box, its first character's length, the color) */
static __thread size_t t_caret_len, t_caret_at;
static __thread float t_caret_col[4];
/* (a text node that is a canvas's, video's, audio's or iframe's fallback content: not rendered) */
static bool dl_fallback_text(const HtmlNode *node)
{
    if (!node->store_id || !dom_valid(node->store_id)) return false;
    NodeId pn = dom_parent(node->store_id);
    if (!pn || dom_kind(pn) != DOM_K_ELEMENT || dom_ns(pn) != DOM_NS_HTML) return false;
    static CssAtom a_canvas, a_video, a_audio, a_iframe, a_geo, a_um, a_perm, a_inst;
    if (!a_canvas) {
        css_atom_reserve(8);
        a_canvas = css_atom_intern("canvas", 6); a_video = css_atom_intern("video", 5);
        a_audio = css_atom_intern("audio", 5); a_iframe = css_atom_intern("iframe", 6);
        a_geo = css_atom_intern("geolocation", 11); a_um = css_atom_intern("usermedia", 9);
        a_perm = css_atom_intern("permission", 10); a_inst = css_atom_intern("install", 7);
    }
    CssAtom pt = g_dom.tag[dom_slot(pn)];
    return (pt == a_canvas && !dom_get_attr_str(pn, "content") && !dom_get_attr_str(pn, "layoutsubtree")) || pt == a_video || pt == a_audio || pt == a_iframe || pt == a_geo || pt == a_um || pt == a_perm || pt == a_inst;
}
/* (a text node an SVG <text> draws: inside an svg, no foreignObject between) */
/* (whether this build's layout has an svg at all: else no text node is an
 * SVG <text>'s, and none walks its ancestors to find out; -1 not known) */
static bool dl_layout_has_svg(const LayoutContext *ctx)
{
    if (t_hsvg_ctx == ctx && t_hsvg_any >= 0) return t_hsvg_any != 0;
    bool any = false;
    for (int k = 0; k < ctx->tree.count && !any; k++) {
        const HtmlNode *n = css_layout_box_node((LayoutContext *)ctx, k);
        any = n && n->type == HTML_NODE_ELEMENT && n->tag_name && !strcasecmp(n->tag_name, "svg");
    }
    t_hsvg_ctx = ctx;
    t_hsvg_any = any;
    return any;
}

static bool dl_svg_text_node(const LayoutContext *ctx, int i)
{
    if (!ctx->doc) return false;
    if (!dl_layout_has_svg(ctx)) return false;
    PreOrderCompactionArray *arr = &ctx->doc->array;
    bool in_text = false;
    for (int p = po_array_parent(arr, ctx->tree.nodes[i].dom_node_idx); p >= 0; p = po_array_parent(arr, p)) {
        HtmlNode *pn = (HtmlNode *)po_array_payload(arr, p);
        if (!pn || pn->type != HTML_NODE_ELEMENT || !pn->tag_name) continue;
        if (!strcasecmp(pn->tag_name, "foreignObject")) return false;
        if (!strcasecmp(pn->tag_name, "text") && !in_text) { in_text = true; if (!svg_text_as_paths((LayoutContext *)ctx, arr, p)) return false; }
        if (!strcasecmp(pn->tag_name, "svg")) return in_text;
    }
    return false;
}
/* (a text node in an svg with no foreignObject between: the svg paints it or nothing does -- a <desc>'s,
 * a <title>'s, stray text in a <g>; The Verge's logo drew "The Verge logo." over itself) */
static bool dl_svg_owned_text(const LayoutContext *ctx, int i)
{
    if (!ctx->doc || !dl_layout_has_svg(ctx)) return false;
    PreOrderCompactionArray *arr = &ctx->doc->array;
    for (int p = po_array_parent(arr, ctx->tree.nodes[i].dom_node_idx); p >= 0; p = po_array_parent(arr, p)) {
        HtmlNode *pn = (HtmlNode *)po_array_payload(arr, p);
        if (!pn || pn->type != HTML_NODE_ELEMENT || !pn->tag_name) continue;
        /* (a <text>'s is dl_svg_text_node's to decide: drawn as paths, or here when it cannot be) */
        if (!strcasecmp(pn->tag_name, "foreignObject") || !strcasecmp(pn->tag_name, "text")) return false;
        if (!strcasecmp(pn->tag_name, "svg")) return true;
    }
    return false;
}
static bool inside_svg(PreOrderCompactionArray *arr, int dom_idx)
{
    for (int p = po_array_parent(arr, dom_idx); p >= 0; p = po_array_parent(arr, p)) {
        HtmlNode *n = (HtmlNode *)po_array_payload(arr, p);
        if (n && n->type == HTML_NODE_ELEMENT && n->tag_name && strcasecmp(n->tag_name, "svg") == 0) return true;
    }
    return false;
}

/* (the attribute an image-showing element takes its image from: <object>'s
 * data, <embed>'s src, a source-less <video>'s poster; NULL none) */
static __thread bool t_dl_poster;   /* (a video's poster wanted, its source or not) */
/* (a video's poster URL, resolved: NULL none) */
char *display_list_poster_source(const char *base_url, struct HtmlNode *node)
{
    t_dl_poster = true;
    char *u = display_list_image_source(base_url, node, 0.0f);
    t_dl_poster = false;
    return u;
}
static const char *dl_image_attr(const HtmlNode *node)
{
    if (!node || node->type != HTML_NODE_ELEMENT || !node->tag_name) return NULL;
    if (!strcasecmp(node->tag_name, "object")) return "data";
    if (!strcasecmp(node->tag_name, "embed")) return "src";
    /* (an image button: its src) */
    if (!strcasecmp(node->tag_name, "input")) {
        const char *ty = node_attribute_value((HtmlNode *)node, "type");
        return ty && !strcasecmp(ty, "image") ? "src" : NULL;
    }
    if (!strcasecmp(node->tag_name, "video")) {
        if (t_dl_poster) return "poster";
        const char *src = node_attribute_value((HtmlNode *)node, "src");
        if (src && src[0]) return NULL;
        for (NodeId c = node->store_id ? dom_first_child(node->store_id) : 0; c; c = dom_next_sibling(c))
            if (dom_kind(c) == DOM_K_ELEMENT && !strcmp(css_atom_str(dom_tag(c)), "source")) return NULL;
        return "poster";
    }
    return NULL;
}

bool display_list_object_image(const HtmlNode *node)
{
    if (node && node->type == HTML_NODE_ELEMENT && node->content_img) return true;   /* (replaced by content: url()) */
    const char *attr = dl_image_attr(node);
    if (!attr) return false;
    const char *data = node_attribute_value((HtmlNode *)node, attr);
    if (data && data[0] && attr[0] == 'p') return true;   /* (a poster is an image) */
    if (!data || !data[0]) return false;
    /* (an image button: its src an image, whatever its name) */
    if (node->tag_name && !strcasecmp(node->tag_name, "input")) return true;
    const char *type = node_attribute_value((HtmlNode *)node, "type");
    if (type && type[0]) return strncasecmp(type, "image/", 6) == 0;
    if (!strncasecmp(data, "data:image/", 11)) return true;   /* (an image's data inline) */
    const char *dot = strrchr(data, '.');
    static const char *const ext[] = { ".png", ".jpg", ".jpeg", ".gif", ".svg", ".webp", ".bmp", NULL };
    for (int i = 0; dot && ext[i]; i++)
        if (!strcasecmp(dot, ext[i])) return true;
    return false;
}

static double g_media_vw = 1024.0, g_media_vh = 768.0;

void display_list_set_media_viewport(double vw, double vh)
{
    g_media_vw = vw;
    g_media_vh = vh;
}

static __thread NodeId t_pic_source;   /* (the <source> display_list_picture_srcset last chose) */
/* (an <img>'s chosen <source> in its <picture>, or 0) */
NodeId display_list_picture_source(uint32_t img) { return display_list_picture_srcset(img) ? t_pic_source : DOM_NULL; }
/* (a <source> type= this engine can decode: its MIME essence, parameters dropped.  AVIF only with an AV1
 * decoder linked (avif_decode.c): without one Amazon's <picture> would pick its AVIF source over the JPEG one) */
#include "avif_decode.h"
static bool pic_type_decodable(const char *type)
{
    static const char *const ok[] = { "image/png", "image/jpeg", "image/jpg", "image/pjpeg", "image/gif", "image/webp", "image/svg+xml",
                                      "image/bmp", "image/x-icon", "image/vnd.microsoft.icon", "image/apng", "image/x-png", NULL };
    char ess[64];
    size_t k = 0;
    for (const char *p = type; *p && *p != ';' && !srcset_ws(*p) && k + 1 < sizeof ess; p++) ess[k++] = (char)tolower((unsigned char)*p);
    ess[k] = 0;
    for (int i = 0; ok[i]; i++) if (!strcmp(ok[i], ess)) return true;
    if (!strcmp(ess, "image/avif")) return avif_decoder_available();
    return false;
}

const char *display_list_picture_srcset(uint32_t img)
{
    t_pic_source = DOM_NULL;
    NodeId p = dom_parent(img);
    const char *pt = p && dom_kind(p) == DOM_K_ELEMENT ? css_atom_str(dom_tag(p)) : NULL;
    if (!pt || strcmp(pt, "picture")) return NULL;
    for (NodeId c = dom_first_child(p); c && c != img; c = dom_next_sibling(c)) {
        if (dom_kind(c) != DOM_K_ELEMENT || strcmp(css_atom_str(dom_tag(c)), "source")) continue;
        const char *ss = dom_get_attr_str(c, "srcset");
        if (!ss || !ss[0]) continue;
        const char *media = dom_get_attr_str(c, "media");
        if (media && media[0] && !(t_pick_vw > 0 && t_pick_vh > 0 ? css_media_query_matches(media, t_pick_vw, t_pick_vh)
                                                                    : css_media_query_matches(media, g_media_vw, g_media_vh))) continue;
        const char *type = dom_get_attr_str(c, "type");
        while (type && srcset_ws(*type)) type++;
        if (type && type[0] && !pic_type_decodable(type)) continue;
        t_pic_source = c;
        return ss;
    }
    return NULL;
}

/* (an element's image: one with a crossorigin attribute as its own origin's) */
char *display_list_noexif_node(char *url, const char *base_url, HtmlNode *node)
{
    if (url && node && node->type == HTML_NODE_ELEMENT && node_attribute_value(node, "crossorigin")) return display_list_noexif(url, NULL);
    return display_list_noexif(url, base_url);
}

char *display_list_noexif(char *url, const char *base_url)
{
    if (!url) return NULL;
    /* (another origin's image keeps its orientation) */
    if (!strncmp(url, "http", 4) && base_url) {
        const char *h = strstr(base_url, "://");
        const char *e = h ? strchr(h + 3, '/') : NULL;
        size_t ol = e ? (size_t)(e - base_url) : (base_url ? strlen(base_url) : 0);
        if (!ol || strncmp(url, base_url, ol)) return url;
    }
    size_t n = strlen(url);
    char *o = (char *)malloc(n + 8);
    if (!o) return url;
    memcpy(o, "noexif:", 7);
    memcpy(o + 7, url, n + 1);
    free(url);
    return o;
}

/* wurl_resolve, remembered per thread: layout asks for an image's URL on every
 * pass, and parsing Amazon's long image URLs again and again was ~10% of the
 * Whole Foods page's main thread while scrolling. */
enum { IMG_URL_MEMO = 512 };
typedef struct { uint64_t h; char *base, *href, *out; } ImgUrlMemo;
static __thread ImgUrlMemo *t_img_url_memo;

static char *img_url_resolve(const char *base, const char *href)
{
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)base; *p; p++) h = (h ^ *p) * 1099511628211ull;
    h = (h ^ 0xff) * 1099511628211ull;
    for (const unsigned char *p = (const unsigned char *)href; *p; p++) h = (h ^ *p) * 1099511628211ull;
    if (!t_img_url_memo) t_img_url_memo = (ImgUrlMemo *)calloc(IMG_URL_MEMO, sizeof(ImgUrlMemo));
    ImgUrlMemo *m = t_img_url_memo ? &t_img_url_memo[(h * 11400714819323198485ull) >> 55] : NULL;
    if (m && m->out && m->h == h && !strcmp(m->href, href) && !strcmp(m->base, base)) return strdup(m->out);
    char *out = wurl_resolve(base, href);
    if (m && out) {
        free(m->base); free(m->href); free(m->out);
        m->h = h; m->base = strdup(base); m->href = strdup(href); m->out = strdup(out);
        if (!m->base || !m->href || !m->out) { free(m->base); free(m->href); free(m->out); m->base = m->href = m->out = NULL; }
    }
    return out;
}

char *display_list_image_source(const char *base_url, HtmlNode *node, float css_width)
{
    if (!node || node->type != HTML_NODE_ELEMENT) return NULL;
    if (node->content_img) return strdup(node->content_img);
    const char *src = node_attribute_value(node, display_list_object_image(node) ? dl_image_attr(node) : "src");
    /* srcset, when present, overrides src with the candidate that best
     * matches the laid-out width (or the 1x candidate); a <picture>'s
     * <source> overrides both. */
    const char *pic = node->store_id ? display_list_picture_srcset(node->store_id) : NULL;
    const char *srcset = pic ? pic : node_attribute_value(node, "srcset");
    t_srcset_x = 1.0;
    (void)css_width;
    double dens_ = 1.0;
    double autow_ = -1;
    const char *sizes_ = node->store_id ? img_sizes_of(node->store_id, pic != NULL, &autow_) : node_attribute_value(node, "sizes");
    if (autow_ >= 0 && css_width > 0.0f) autow_ = css_width;   /* (sizes=auto: the width it is laid out at, once it is) */
    char *picked = srcset ? source_select(srcset, pic ? NULL : src, sizes_, autow_, &dens_) : NULL;
    if (picked) { src = picked; t_srcset_x = dens_; }
    else t_srcset_x = 1.0;
    char *url = NULL;
    if (src && src[0]) {
        /* Resolve against the document URL (relative paths need its
         * directory, not just the origin layout carries). */
        extern const char *g_cyber_start_url;
        const char *doc_url = (g_cyber_start_url && g_cyber_start_url[0]) ? g_cyber_start_url : base_url;
        /* (the layout's base a document's own, past its origin (a <base href>, a frame's location): that) */
        /* (a <base href> in the element's document head: its URL, resolved against the document's) */
        char *bu_ = NULL;
        if (node->store_id) {
            NodeId d_ = dom_owner(node->store_id), he_ = 0, hd_ = 0;
            for (NodeId c_ = d_ ? dom_first_child(d_) : 0; c_ && !he_; c_ = dom_next_sibling(c_)) if (dom_kind(c_) == DOM_K_ELEMENT) he_ = c_;
            for (NodeId c_ = he_ ? dom_first_child(he_) : 0; c_ && !hd_; c_ = dom_next_sibling(c_)) if (dom_kind(c_) == DOM_K_ELEMENT && !strcmp(css_atom_str(dom_tag(c_)), "head")) hd_ = c_;
            for (NodeId c_ = hd_ ? dom_first_child(hd_) : 0; c_; c_ = dom_next_sibling(c_)) {
                if (dom_kind(c_) != DOM_K_ELEMENT || strcmp(css_atom_str(dom_tag(c_)), "base") || dom_ns(c_) != DOM_NS_HTML) continue;
                const char *bh_ = dom_get_attr_str(c_, "href");
                if (!bh_) continue;
                bu_ = (doc_url && doc_url[0]) ? wurl_resolve(doc_url, bh_) : NULL;
                break;
            }
        }
        if (bu_) doc_url = bu_;
        url = (doc_url && doc_url[0]) ? img_url_resolve(doc_url, src) : NULL;
        if (!url) url = dl_resolve_url(base_url, src);
        free(bu_);
    }
    free(picked);
    return url;
}

char *display_list_pick_srcset(const char *srcset, float css_width)
{
    return srcset_pick(srcset, css_width);
}

/* Emit underline / line-through rects for the glyph commands emitted since
 * `from_cmd`.  Glyphs are grouped into lines by y proximity so wrapped runs
 * get one decoration segment per line. */
static void emit_text_decorations(DisplayList *dl, int from_cmd, double fs,
                                  unsigned char deco, float r, float g, float b, float a)
{
    if (!deco || from_cmd >= dl->count) return;
    float tol = (float)(fs * 0.5);
    if (tol < 1.0f) tol = 1.0f;
    /* Collect line extents first (add_rect may realloc dl->cmds). */
    typedef struct { float y, x0, x1; } DecoLine;
    int cap = 16, n = 0;
    DecoLine *lines = (DecoLine *)malloc((size_t)cap * sizeof(DecoLine));
    if (!lines) return;
    for (int i = from_cmd; i < dl->count; i++) {
        DisplayListCmd *c = &dl->cmds[i];
        if (c->type != DL_GLYPH) continue;
        float ly = c->y;
        int found = -1;
        for (int k = 0; k < n; k++) {
            if (fabsf(lines[k].y - ly) <= tol) { found = k; break; }
        }
        if (found < 0) {
            if (n >= cap) {
                cap *= 2;
                DecoLine *nl = (DecoLine *)realloc(lines, (size_t)cap * sizeof(DecoLine));
                if (!nl) { free(lines); return; }
                lines = nl;
            }
            found = n++;
            lines[found].y = ly;
            lines[found].x0 = c->x;
            lines[found].x1 = c->x + c->w;
        } else {
            if (c->x < lines[found].x0) lines[found].x0 = c->x;
            if (c->x + c->w > lines[found].x1) lines[found].x1 = c->x + c->w;
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        float yoff, thick;
        if (pass == 0) {
            if (!(deco & 1)) continue; /* underline */
            yoff = (float)(fs * 0.92);
        } else {
            if (!(deco & 2)) continue; /* line-through */
            yoff = (float)(fs * 0.32);
        }
        thick = (float)(fs / 14.0);
        if (thick < 1.0f) thick = 1.0f;
        for (int k = 0; k < n; k++) {
            float w = lines[k].x1 - lines[k].x0;
            if (w <= 0.0f) continue;
            display_list_add_rect(dl, lines[k].x0, lines[k].y + yoff, w, thick,
                                  r, g, b, a);
        }
    }
    free(lines);
}

/* (one decoration line from x0 to x1, its top at y, t thick, in its style) */
static void dl_deco_line(DisplayList *dl, float x0, float x1, float y, float t, int style, const float c[4])
{
    if (x1 <= x0 || c[3] <= 0.0f) return;
    if (style == 1) {   /* (double: two lines a thickness apart) */
        display_list_add_rect(dl, x0, y, x1 - x0, t, c[0], c[1], c[2], c[3]);
        display_list_add_rect(dl, x0, y + 2.0f * t, x1 - x0, t, c[0], c[1], c[2], c[3]);
    } else if (style == 2 || style == 3) {   /* (dotted: squares; dashed: three thicknesses long) */
        float on = style == 2 ? t : 3.0f * t, step = on + (style == 2 ? t : 2.0f * t);
        if (step < 1.0f) step = 1.0f;
        /* (in phase across the page, so pieces of one line join up) */
        for (float x = floorf(x0 / step) * step; x < x1; x += step) {
            float l = x < x0 ? x0 : x, r = x + on < x1 ? x + on : x1;
            l = roundf(l); r = roundf(r);   /* (on whole pixels: a dot split between pieces joins without a seam) */
            if (r > l) display_list_add_rect(dl, l, y, r - l, t, c[0], c[1], c[2], c[3]);
        }
    } else if (style == 4) {   /* (wavy: a sine a thickness and a half high, eight thicknesses long) */
        float amp = 1.5f * t, len = 8.0f * t;
        if (len < 4.0f) len = 4.0f;
        for (float x = x0; x < x1; x += 1.0f) {
            float yy = y + amp + amp * sinf(x * 6.2831853f / len);
            display_list_add_rect(dl, x, yy, (x + 1.0f < x1 ? 1.0f : x1 - x), t, c[0], c[1], c[2], c[3]);
        }
    } else {
        display_list_add_rect(dl, x0, y, x1 - x0, t, c[0], c[1], c[2], c[3]);
    }
}

/* (no document text box with fragments in root's subtree from box a (tree order) up to box b, -1 its end:
 *  nothing of a box painted there) */
static bool dl_no_text_between(const LayoutContext *ctx, int root, int a, int b)
{
    for (int j = a; j >= 0 && j != b; j = dl_next_in(ctx, j, root))
        if (ctx->text_frags && j < ctx->text_frags_n && j < ctx->base_count && ctx->text_frags[j].n > 0) return false;
    return true;
}

/* Text decorations (CSS Text Decoration) on fragment q of nq of text box i,
 * [x, x + w) with its baseline at by: the lines its decorating ancestors
 * propagate to it (not out of floats, absolutely positioned or atomic
 * inline boxes), each in that box's color, style and thickness; the text's
 * own font places them.  The innermost box's last; pass 0 the underlines
 * and overlines (under the text), 1 the line-throughs (over it). */
/* (text-decoration-skip-ink: the under- and overline rects [a, b) cut where
 * the glyphs [ga, gb) drawn after them reach into them, a gap either side) */
static __thread const DisplayList *t_si_dl;   /* (the last fragment's lines and glyphs: its neighbour's cut them too) */
static __thread int t_si_a, t_si_b, t_si_ga, t_si_gb;
static __thread float t_si_end, t_si_by;   /* (where it ended, its baseline) */
static __thread bool t_si_cross;   /* (cutting a neighbour's lines: glyphs within the gap of them count) */
static void dl_skip_ink(DisplayList *dl, int a, int b, int ga, int gb)
{
    for (int k = a; k < b; k++) {
        if (dl->cmds[k].type != DL_RECT) continue;
        float rx = dl->cmds[k].x, ry = dl->cmds[k].y, rw = dl->cmds[k].w, rh = dl->cmds[k].h;
        if (rw <= 0.0f || rh <= 0.0f) continue;
        float pad = rh > 1.0f ? (rh < 13.0f ? rh : 13.0f) : 1.0f;   /* (the line's thickness, no more than 13px, either side) */
        float cut[64][2];
        int nc = 0;
        for (int g = ga; g < gb && nc < 64; g++) {
            const DisplayListCmd *gc = &dl->cmds[g];
            if (gc->type != DL_GLYPH) continue;
            if (gc->y >= ry + rh - 0.5f || gc->y + gc->h <= ry + 0.5f) continue;
            float gp_ = t_si_cross ? pad : 0.0f;
            if (gc->x - gp_ >= rx + rw || gc->x + gc->w + gp_ <= rx) continue;
            cut[nc][0] = gc->x - pad;
            cut[nc][1] = gc->x + gc->w + pad;
            nc++;
        }
        if (!nc) continue;
        /* (the cuts in order, overlaps merged) */
        for (int u = 1; u < nc; u++)
            for (int v = u; v > 0 && cut[v][0] < cut[v - 1][0]; v--) { float t0 = cut[v][0], t1 = cut[v][1]; cut[v][0] = cut[v - 1][0]; cut[v][1] = cut[v - 1][1]; cut[v - 1][0] = t0; cut[v - 1][1] = t1; }
        float cr = dl->cmds[k].r, cg = dl->cmds[k].g, cbl = dl->cmds[k].b, ca = dl->cmds[k].a;
        float x0 = rx, end = rx + rw;
        bool first = true;
        for (int u = 0; u <= nc; u++) {
            float x1 = u < nc ? cut[u][0] : end;
            if (x1 > end) x1 = end;
            if (x1 > x0 + 0.01f) {
                if (first) { dl->cmds[k].x = x0; dl->cmds[k].w = x1 - x0; first = false; }
                else display_list_add_rect(dl, x0, ry, x1 - x0, rh, cr, cg, cbl, ca);
            }
            if (u < nc && cut[u][1] > x0) x0 = cut[u][1];
        }
        if (first) dl->cmds[k].w = 0.0f;
    }
}

/* (the stretches of this fragment a highlight with a color covers, and that color: its decorations' there) */
static __thread float t_hls_x0[32], t_hls_x1[32], t_hls_c[32][4];
static __thread int t_hls_n;
static __thread bool t_hl_probe;
static void dl_deco_line(DisplayList *dl, float x0, float x1, float y, float t, int style, const float c[4]);
static void dl_deco_line_hl(DisplayList *dl, float x0, float x1, float y, float t, int style, const float c[4])
{
    if (t_hls_n == 0 || style == 1 || style >= 4) dl_deco_line(dl, x0, x1, y, t, style, c);   /* (double, wavy: whole) */
    else {
        /* (solid, dotted, dashed (in phase across the page): the pieces between the highlighted stretches only) */
        float a = x0;
        while (a < x1 - 0.01f) {
            float nb = x1, skip_to = -1.0f;
            for (int k = 0; k < t_hls_n; k++) {
                if (t_hls_x1[k] <= a + 0.01f || t_hls_x0[k] >= x1) continue;
                if (t_hls_x0[k] <= a + 0.01f) { if (t_hls_x1[k] > skip_to) skip_to = t_hls_x1[k]; }
                else if (t_hls_x0[k] < nb) nb = t_hls_x0[k];
            }
            if (skip_to > a) { a = skip_to; continue; }
            dl_deco_line(dl, a, nb, y, t, style, c);
            a = nb;
        }
    }
    for (int k = 0; k < t_hls_n; k++) {
        float a = x0 > t_hls_x0[k] ? x0 : t_hls_x0[k], b = x1 < t_hls_x1[k] ? x1 : t_hls_x1[k];
        if (b > a) dl_deco_line(dl, a, b, y, t, style, t_hls_c[k]);
    }
}
static void dl_text_decorations(DisplayList *dl, const LayoutContext *ctx, int i, int q, int nq, const TextShaper *font,
                                double fs, float x, float w, float by, float op, int pass)
{
    if (fs < 0.5) return;
    int recs[8], nr = 0;
    const LayoutStyle *last = NULL;
    for (int c = i, p = ctx->tree.nodes[i].parent_idx; p >= 0; c = p, p = ctx->tree.nodes[p].parent_idx) {
        const LayoutStyle *cs = ctx->boxes[c].s;
        if (c != i && (cs->float_side || cs->position == CSS_POSITION_ABSOLUTE || cs->position == CSS_POSITION_FIXED ||
                       (cs->display == CSS_DISPLAY_INLINE_BLOCK && !cs->inl_ctl) || cs->inline_level)) break;
        const LayoutStyle *ps = ctx->boxes[p].s;
        if (ps->text_decoration_set && ps->text_decoration && ps != last && nr < 8) { recs[nr++] = p; last = ps; }
    }
    if (!nr) return;
    float a0 = 0.8f, d0 = 0.2f, g0 = 0.0f;
    text_shaper_vmetrics(font, &a0, &d0, &g0);
    float ul_pos = 0.1f, ul_th = 0.05f, st_pos = 0.3f, st_th = 0.05f;
    text_shaper_deco_metrics(font, &ul_pos, &ul_th, &st_pos, &st_th);
    const LayoutStyle *ts = ctx->boxes[i].s;
    for (int k = nr - 1; k >= 0; k--) {
        int o = recs[k];
        const LayoutStyle *rs = ctx->boxes[o].s;
        float c[4];
        if (rs->td_cset) {
            c[0] = (float)(rs->td_rgba >> 24) / 255.0f; c[1] = (float)((rs->td_rgba >> 16) & 255) / 255.0f;
            c[2] = (float)((rs->td_rgba >> 8) & 255) / 255.0f; c[3] = (float)(rs->td_rgba & 255) / 255.0f;
        } else {
            c[0] = (float)rs->color_r; c[1] = (float)rs->color_g; c[2] = (float)rs->color_b; c[3] = (float)rs->color_a;
            /* (transparent, its background clipped to the text: that background's color through the line too) */
            if (c[3] <= 0.0f && rs->bg_clip == 3 && rs->background_color_a > 0.0f && !rs->bg_grad && !rs->background_image_url[0]) {
                c[0] = (float)rs->background_color_r; c[1] = (float)rs->background_color_g; c[2] = (float)rs->background_color_b; c[3] = (float)rs->background_color_a;
            }
        }
        c[3] *= op;
        /* (em and % thickness of the font size before font-size-adjust) */
        double rfs = rs->fs_unadj > 0.0 ? rs->fs_unadj : rs->font_size > 0.0 ? rs->font_size : fs;
        float t = rs->td_tk >= 2 ? rs->td_t + (float)(rs->td_te * rfs) : (float)(ul_th * fs);
        t = rs->td_tk >= 2 ? floorf(t + 0.001f) : roundf(t);   /* (a length: whole pixels down, as browsers snap it) */
        if (t < 1.0f) t = 1.0f;
        float x0 = x, x1 = x + w;
        /* (the inset at the decorating box's own start and end) */
        if ((rs->td_in[0] != 0.0f || rs->td_in[1] != 0.0f || rs->td_in_auto || rs->td_in_cpct[0] != 0.0f || rs->td_in_cpct[1] != 0.0f) && o != i) {
            float in0 = rs->td_in_auto ? (float)(rfs / 16.0) : rs->td_in[0], in1 = rs->td_in_auto ? (float)(rfs / 16.0) : rs->td_in[1];
            /* (a percentage of the decorating box's length: sliced, all its lines' together; cloned, this line's) */
            float base = w;
            if (((rs->td_in_pct & 3) || rs->td_in_cpct[0] != 0.0f || rs->td_in_cpct[1] != 0.0f) && !rs->bdb_clone && ctx->text_frags) {
                double tot = 0.0;
                for (int j = dl_next_in(ctx, o, o); j >= 0; j = dl_next_in(ctx, j, o))
                    if (j < ctx->text_frags_n && j < ctx->base_count) for (int fq = 0; fq < ctx->text_frags[j].n; fq++) tot += ctx->text_frags[j].f[fq].w;
                if (tot > 0.0) base = (float)tot;
            }
            if (rs->td_in_pct & 1) in0 *= base;
            if (rs->td_in_pct & 2) in1 *= base;
            in0 += rs->td_in_cpct[0] * base;   /* (a calc()'s percentage part) */
            in1 += rs->td_in_cpct[1] * base;
            bool at0 = q == 0 && dl_no_text_between(ctx, o, dl_next_in(ctx, o, o), i), at1 = q == nq - 1 && dl_no_text_between(ctx, o, dl_next_in(ctx, i, o), -1);
            if (rs->bdb_clone && ctx->text_frags && i < ctx->text_frags_n && ctx->text_frags[i].n == nq) {
                /* (cloned: at each line's start and end) */
                const LayoutTextFrag *f = ctx->text_frags[i].f;
                if (q > 0 && fabs(f[q].dy - f[q - 1].dy) > 0.5) at0 = true;
                if (q < nq - 1 && fabs(f[q + 1].dy - f[q].dy) > 0.5) at1 = true;
            }
            if (rs->direction == 1) {   /* (rtl: the start is the right end) */
                if (at0) x1 -= in0;
                if (at1) x0 += in1;
            } else {
                if (at0) x0 += in0;
                if (at1) x1 -= in1;
            }
        }
        unsigned char lines = rs->text_decoration & (pass ? 2 : 5);
        /* (the decorating box's baseline: the text's, less the shifts of the inline boxes between) */
        float by0 = by;
        bool shifted_ = false, own_ = false;
        for (int c = ctx->tree.nodes[i].parent_idx; c >= 0 && c != o; c = ctx->tree.nodes[c].parent_idx) {
            const LayoutStyle *cs = ctx->boxes[c].s;
            if (cs->display != CSS_DISPLAY_INLINE) continue;
            /* (super and sub: by their parent's font size, as the line set them) */
            int pp_ = ctx->tree.nodes[c].parent_idx;
            double pfs_ = pp_ >= 0 ? ctx->boxes[pp_].s->font_size : cs->font_size;
            if (cs->text_decoration_set && cs->text_decoration) own_ = true;   /* (one decorating on its own between: its size its lines') */
            if (cs->vertical_align == 5) { by += (float)(pfs_ / 3.0 + 1.0); shifted_ = true; continue; }
            if (cs->vertical_align == 4) { by -= (float)(pfs_ / 5.0 + 1.0); shifted_ = true; continue; }
            if (cs->vertical_align != 8) continue;
            double lh = cs->line_height > 0.0 ? cs->line_height : cs->font_size * 1.2;
            by += (float)(cs->va_len + cs->va_pct * lh);
        }
        /* (in a super- or subscript: the decorating box's size for the line, one line across them) */
        if (own_) shifted_ = false;
        double lfs = shifted_ && rs->font_size > 0.0 ? rs->font_size : fs;
        if (shifted_ && rs->td_tk < 2) { t = roundf((float)(ul_th * lfs)); if (t < 1.0f) t = 1.0f; }
        if (lines & 1) {
            /* (its offset the decorating box's, whatever a box between says) */
            float off = rs->ul_k ? rs->ul_v + (float)(rs->ul_e * fs) : 0.0f;
            if (ctx->boxes[i].s->writing_mode == 2 && ctx->boxes[i].s->text_orient != 2 && !ts->ul_under && !ts->ul_right) off = -off;   /* (vertical-lr: its lines mirrored, the offset toward the left still) */
            /* (under in vertical typographic mode: as auto, no alphabetic baseline to be under) */
            bool und_ = ts->ul_under && !((ctx->boxes[i].s->writing_mode == 1 || ctx->boxes[i].s->writing_mode == 2) && ctx->boxes[i].s->text_orient != 2);
            float y = und_ ? by + d0 * (float)lfs + off : by + (rs->ul_k ? (ts->ul_ff ? ul_pos * (float)lfs + off : off) : ul_pos * (float)lfs);
            dl_deco_line_hl(dl, x0, x1, roundf(y), t, rs->td_style, c);
        }
        float thin = roundf(ul_th * fs);   /* (the font's own thickness: a thicker one grows from it) */
        if (thin < 1.0f) thin = 1.0f;
        float grow = t > thin ? t - thin : 0.0f;
        /* (vertical, the underline put on the right: the overline across from it, on the left) */
        bool ov_under = ctx->boxes[i].s->writing_mode != 0 && (ts->ul_right || (!ts->ul_pos_set && css_layout_box_lang(ctx, i) != 0));   /* (Chinese or Japanese: the underline on the right by itself) */
        if (lines & 4) dl_deco_line_hl(dl, x0, x1, ov_under ? roundf(by + ul_pos * (float)lfs) : roundf(by - a0 * (float)fs - grow), t, rs->td_style, c);
        if (lines & 2) dl_deco_line_hl(dl, x0, x1, roundf(by - st_pos * (float)fs - grow / 2.0f), t, rs->td_style, c);
        by = by0;
    }
}

/* Clip the commands [from, dl->count) to rect c (x0,y0,x1,y1): quads are
 * cropped (texture coordinates follow), fully clipped ones collapse. */
/* (a glyph or image cut from (x0, y0, w, h) to (nx0, ny0)-(nx1, ny1): its part of the texture, turned or not) */
static void dl_uv_cut(DisplayListCmd *cmd, float *u0, float *v0, float *u1, float *v1, float x0, float y0, float nx0, float ny0, float nx1, float ny1)
{
    float du = *u1 - *u0, dv = *v1 - *v0;
    float fx0 = (nx0 - x0) / cmd->w, fx1 = (nx1 - x0) / cmd->w, fy0 = (ny0 - y0) / cmd->h, fy1 = (ny1 - y0) / cmd->h;
    int rot = cmd->type == DL_GLYPH ? cmd->u.glyph.rot : 0;
    if (rot == 1) {   /* (u down, v from the right) */
        float nu0 = *u0 + du * fy0, nu1 = *u0 + du * fy1, nv0 = *v0 + dv * (1.0f - fx1), nv1 = *v0 + dv * (1.0f - fx0);
        *u0 = nu0; *u1 = nu1; *v0 = nv0; *v1 = nv1;
    } else if (rot == 2) {   /* (u up, v from the left) */
        float nu0 = *u0 + du * (1.0f - fy1), nu1 = *u0 + du * (1.0f - fy0), nv0 = *v0 + dv * fx0, nv1 = *v0 + dv * fx1;
        *u0 = nu0; *u1 = nu1; *v0 = nv0; *v1 = nv1;
    } else {
        float nu0 = *u0 + du * fx0, nu1 = *u0 + du * fx1, nv0 = *v0 + dv * fy0, nv1 = *v0 + dv * fy1;
        *u0 = nu0; *u1 = nu1; *v0 = nv0; *v1 = nv1;
    }
}

static void dl_clip_range(DisplayList *dl, int from, const float c[4]);
/* (what was painted from 'from' on, but not in [gx0, gx1] above gy1: three copies, each clipped to a side of that hole) */
static void dl_fieldset_gap(DisplayList *dl, int from, float gx0, float gx1, float gy1)
{
    int to = dl->count, n = to - from;
    if (n <= 0 || !display_list_reserve(dl, 2 * n)) return;
    memcpy(dl->cmds + to, dl->cmds + from, (size_t)n * sizeof *dl->cmds);
    memcpy(dl->cmds + to + n, dl->cmds + from, (size_t)n * sizeof *dl->cmds);
    const float big = 1e7f;
    const float a[4] = { -big, -big, gx0, big }, b[4] = { gx1, -big, big, big }, c[4] = { gx0, gy1, gx1, big };
    dl->count = to;
    dl_clip_range(dl, from, a);
    dl->count = to + n;
    dl_clip_range(dl, to, b);
    dl->count = to + 2 * n;
    dl_clip_range(dl, to + n, c);
}

/* (a filter that moves or spreads what it holds: a drop-shadow, a blur) */
static bool dl_filter_moves(const DisplayMask *fm)
{
    if (fm->kind != 9) return false;
    for (int k = 0; k < fm->nstops && k < 8; k++) {
        int t = (int)(fm->stop_pos[k] * 32.0f + 0.5f);
        if (t == 9 || t == 10) return true;
    }
    return false;
}

static void dl_clip_range(DisplayList *dl, int from, const float c[4])
{
    int skip = 0;   /* (inside a filter that moves its content: that is clipped after it, by ex_rx, not before) */
    for (int k = from; k < dl->count; k++) {
        DisplayListCmd *cmd = &dl->cmds[k];
        if (skip > 0) {
            if (cmd->type == DL_MASK_BEGIN) skip++;
            else if (cmd->type == DL_MASK_END) skip--;
            continue;
        }
        /* (a filter's output is clipped too, not only what goes into it: in ex_rx) */
        if (cmd->type == DL_MASK_BEGIN) {
            DisplayMask *fm = &dl->masks[cmd->u.mask_index];
            if (dl_filter_moves(fm)) skip = 1;
            if (fm->kind == 9 || fm->kind == 10) {
                bool had = fm->ex_rx[2] > fm->ex_rx[0] || fm->ex_rx[3] > fm->ex_rx[1];
                fm->ex_rx[0] = had && fm->ex_rx[0] > c[0] ? fm->ex_rx[0] : c[0];
                fm->ex_rx[1] = had && fm->ex_rx[1] > c[1] ? fm->ex_rx[1] : c[1];
                fm->ex_rx[2] = had && fm->ex_rx[2] < c[2] ? fm->ex_rx[2] : c[2];
                fm->ex_rx[3] = had && fm->ex_rx[3] < c[3] ? fm->ex_rx[3] : c[3];
                if (fm->ex_rx[2] <= fm->ex_rx[0]) fm->ex_rx[2] = fm->ex_rx[0] + 0.001f;
                if (fm->ex_rx[3] <= fm->ex_rx[1]) fm->ex_rx[3] = fm->ex_rx[1] + 0.001f;
            }
            continue;
        }
        if (cmd->type == DL_MASK_END) continue;
        float x0 = cmd->x, y0 = cmd->y, x1 = cmd->x + cmd->w, y1 = cmd->y + cmd->h;
        if (x0 >= c[0] && y0 >= c[1] && x1 <= c[2] && y1 <= c[3]) continue;
        float nx0 = x0 > c[0] ? x0 : c[0], ny0 = y0 > c[1] ? y0 : c[1];
        float nx1 = x1 < c[2] ? x1 : c[2], ny1 = y1 < c[3] ? y1 : c[3];
        if (nx1 <= nx0 || ny1 <= ny0) {
            cmd->w = 0.0f; cmd->h = 0.0f; cmd->a = 0.0f;
            if (cmd->type == DL_BORDER) { cmd->u.border.w = 0.0f; cmd->u.border.h = 0.0f; }
            continue;
        }
        float *u0 = NULL, *v0 = NULL, *u1 = NULL, *v1 = NULL;
        if (cmd->type == DL_GLYPH) { u0 = &cmd->u.glyph.u0; v0 = &cmd->u.glyph.v0; u1 = &cmd->u.glyph.u1; v1 = &cmd->u.glyph.v1; }
        else if (cmd->type == DL_IMAGE) { u0 = &cmd->u.image.u0; v0 = &cmd->u.image.v0; u1 = &cmd->u.image.u1; v1 = &cmd->u.image.v1; }
        else if (cmd->type == DL_BORDER) continue;   /* outlines: keep whole */
        if (u0 && cmd->w > 0.0f && cmd->h > 0.0f) dl_uv_cut(cmd, u0, v0, u1, v1, x0, y0, nx0, ny0, nx1, ny1);
        cmd->x = nx0; cmd->y = ny0; cmd->w = nx1 - nx0; cmd->h = ny1 - ny0;
    }
}

/* ---- Columns ----
 * A multi-column container's content is laid out as one column (css_layout.c
 * layout_multicol): what each box in it paints is cut into column-high
 * strips, each moved into its column (the column's slice of what crosses
 * from one to the next, as box-decoration-break: slice does). */

/* (the multi-column container a box is in, -1: none; *child: its child the box is in) */
static int mc_owner(const LayoutContext *ctx, int i, int *child)
{
    int below = i, spanner = -1;
    bool fixed_seen = false;
    /* (an out-of-flow box whose containing block is the container or above it is
     * outside its fragmentation: not cut into columns) */
    bool oof = false;
    for (int p = ctx->tree.nodes[i].parent_idx, q = i, d = 0; p >= 0 && d < 1024; q = p, p = ctx->tree.nodes[p].parent_idx, d++) {
        const LayoutStyle *qs = ctx->boxes[q].s;
        if (qs->position == CSS_POSITION_ABSOLUTE || qs->position == CSS_POSITION_FIXED) oof = true;
        else if (oof && qs->position != CSS_POSITION_STATIC) oof = false;   /* (its containing block inside) */
        if (qs->position == CSS_POSITION_FIXED) fixed_seen = true;
        else if (fixed_seen && q != i && qs->abs_cb && qs->abs_cb != 1024 && qs->display != CSS_DISPLAY_INLINE) { fixed_seen = false; oof = false; }   /* (its containing block a transform's...: inside) */
        if (ctx->boxes[q].mc_span && spanner < 0) spanner = q;   /* (in a spanner, however deep: where it is) */
        if (ctx->boxes[p].mc_n > 0) {
            /* (rows of columns: their markers over the whole; print: only what is fixed stays out of the pages) */
            if (oof && ctx->boxes[p].mc_rgap >= 0.0f && (!g_css_print.on || fixed_seen)) {
                /* (its containing block the container itself: the columns outside cut it) */
                if (!fixed_seen && !g_css_print.on && ctx->boxes[p].s->position != CSS_POSITION_STATIC) { below = p; continue; }
                return -1;
            }
            *child = spanner >= 0 ? spanner : below;
            return p;
        }
        below = p;
    }
    return -1;
}

/* (one command cut to c (x0, y0, x1, y1): false when nothing is left) */
static bool dl_clip_cmd(DisplayListCmd *cmd, const float c[4])
{
    float x0 = cmd->x, y0 = cmd->y, x1 = cmd->x + cmd->w, y1 = cmd->y + cmd->h;
    if (x0 >= c[0] && y0 >= c[1] && x1 <= c[2] && y1 <= c[3]) return true;
    float nx0 = x0 > c[0] ? x0 : c[0], ny0 = y0 > c[1] ? y0 : c[1];
    float nx1 = x1 < c[2] ? x1 : c[2], ny1 = y1 < c[3] ? y1 : c[3];
    if (nx1 <= nx0 || ny1 <= ny0) return false;
    float *u0 = NULL, *v0 = NULL, *u1 = NULL, *v1 = NULL;
    if (cmd->type == DL_GLYPH) { u0 = &cmd->u.glyph.u0; v0 = &cmd->u.glyph.v0; u1 = &cmd->u.glyph.u1; v1 = &cmd->u.glyph.v1; }
    else if (cmd->type == DL_IMAGE) { u0 = &cmd->u.image.u0; v0 = &cmd->u.image.v0; u1 = &cmd->u.image.u1; v1 = &cmd->u.image.v1; }
    else if (cmd->type == DL_BORDER) return true;
    if (u0 && cmd->w > 0.0f && cmd->h > 0.0f) dl_uv_cut(cmd, u0, v0, u1, v1, x0, y0, nx0, ny0, nx1, ny1);
    cmd->x = nx0; cmd->y = ny0; cmd->w = nx1 - nx0; cmd->h = ny1 - ny0;
    return true;
}

bool display_list_clip_cmd(DisplayListCmd *cmd, const float c[4])
{
    return dl_clip_cmd(cmd, c);
}

/* Gap decorations (CSS Gaps 1): the value of a rule list for gap gi of N
 * (n values, a repeat(auto, ...) run at [as, as + an): the values before it
 * the first gaps', those after it the last gaps', it the ones between;
 * none: they cycle).  -1: the list is the initial one. */
static int gap_pick(int n, int as, int an, int gi, int N)
{
    if (n <= 0) return -1;
    if (an <= 0) return gi % n;
    int lead = as, trail = n - as - an;
    if (gi < lead) return gi;
    if (lead + trail >= N) { int k = as + an + (gi - lead); return k < n ? k : n - 1; }   /* (no room for the repetition) */
    if (gi >= N - trail && trail > 0) {
        int k = as + an + (gi - (N - trail));
        return k < n ? k : n - 1;
    }
    return as + (gi - lead) % an;
}

/* (a rule's style, width and color for gap gi of N in axis a; false: none painted) */
static bool gap_rule_of(const LayoutStyle *s, int a, int gi, int N, float op, int *style, float *w, float c[4])
{
    int k = gap_pick(s->gr[a].ns, s->gr[a].sas, s->gr[a].san, gi, N);
    *style = k < 0 ? CSS_BORDER_NONE : s->gr[a].style[k];
    k = gap_pick(s->gr[a].nw, s->gr[a].was, s->gr[a].wan, gi, N);
    *w = k < 0 ? (s->zoom > 0.0f ? 3.0f * s->zoom : 3.0f) : s->gr[a].w[k];
    k = gap_pick(s->gr[a].nc, s->gr[a].cas, s->gr[a].can, gi, N);
    if (k >= 0 && s->gr[a].cset[k]) {
        uint32_t v = s->gr[a].rgba[k];
        c[0] = (float)((v >> 24) & 0xFF) / 255.0f;
        c[1] = (float)((v >> 16) & 0xFF) / 255.0f;
        c[2] = (float)((v >> 8) & 0xFF) / 255.0f;
        float al = (float)(v & 0xFF) / 255.0f, ah = roundf(al * 100.0f) / 100.0f;
        if (fabsf(al - ah) < 0.0021f) al = ah;   /* (a byte of alpha back to the hundredth it was written as) */
        c[3] = al * op;
    } else {
        c[0] = (float)s->color_r; c[1] = (float)s->color_g; c[2] = (float)s->color_b; c[3] = (float)s->color_a * op;
    }
    return *style != CSS_BORDER_NONE && *style != CSS_BORDER_HIDDEN && *w > 0.0f;
}

/* One rule's piece: across x, y, w, h in its style (as a box's one border side). */
/* (rule pieces ending at a column break whose cap reaches past it: x, width, the break, how far; the column slicing
 * lengthens them there, in their own column) */
typedef struct { float x, w, bnd, ext; } GapHang;
static __thread GapHang t_gap_hang[32];
static __thread int t_gap_hang_n;
static void gap_rule_piece(DisplayList *dl, const LayoutBox *box, int axis, int style, float x, float y, float w, float h,
                           const float c[4])
{
    /* (on whole pixels, as a border's edges are; the true ones kept, for a column's move) */
    if (roundf(x + w) <= roundf(x) || roundf(y + h) <= roundf(y)) return;
    snap_rect(&x, &y, &w, &h);
    /* (as Blink paints rules: inset as ridge, outset as groove; a column
     * rule a left border, a row rule a bottom one) */
    if (style == CSS_BORDER_INSET) style = CSS_BORDER_RIDGE;
    else if (style == CSS_BORDER_OUTSET) style = CSS_BORDER_GROOVE;
    if (style == CSS_BORDER_SOLID) { display_list_add_rect(dl, x, y, w, h, c[0], c[1], c[2], c[3]); return; }
    LayoutStyle rs = *box->s;
    LayoutBox rb = *box;
    rb.s = &rs;
    for (int k = 0; k < 4; k++) rs.border_style[k] = CSS_BORDER_NONE;
    float col[4][4] = { { 0 } };
    float bwid[4] = { 0.0f, 0.0f, 0.0f, 0.0f };   /* (top, right, bottom, left) */
    if (axis == 0) { rs.border_style[0] = (unsigned char)style; memcpy(col[0], c, 4 * sizeof(float)); bwid[3] = w; }
    else { rs.border_style[3] = (unsigned char)style; memcpy(col[3], c, 4 * sizeof(float)); bwid[2] = h; }
    paint_border_sides(dl, &rb, x, y, w, h, (const float (*)[4])col, bwid, false);
}

/* A grid's or flex container's gap decorations, column rules then row rules
 * (or the other way, column-over-row): each gap's segments joined as its
 * break says (none: all of it; normal: through crossings, ending at Ts;
 * intersection: through spanning items only; never over an item across
 * it), the painted ones as visibility-items says, each end moved by its
 * cap or junction inset. */
/* (whether the crossing gap ci of axis ca has its rule painted next to pos
 * along it: a segment of it that ends or starts there, shown by its
 * visibility; true when that can't be told) */
static bool gap_cross_on(const CssGapLine *lines, int nl, const CssGapSeg *segs, int ca, int ci, float pos, int vis)
{
    if (ci == -2) return true;   /* (a crossing gap of no index: a lane's own) */
    if (ci < 0) return false;
    if (vis == 1) return true;
    for (int i = 0; i < nl; i++) {
        const CssGapLine *L = &lines[i];
        if (L->axis != ca || L->gi != ci) continue;
        const CssGapSeg *G = segs + L->at;
        bool any = false;
        for (int k = 0; k < L->n; k++) {
            /* (the segments on either side of the junction at pos) */
            float lo = G[k].s - 1.0f, hi = G[k].e + 1.0f;
            float gapw = G[k].jw > 0.0f ? G[k].jw : 0.0f;
            if (k > 0 && G[k - 1].jw > gapw) gapw = G[k - 1].jw;   /* (the junction before it too) */
            if (pos < lo - gapw - 1.0f || pos > hi + gapw + 1.0f) continue;
            any = true;
            if (G[k].disc) continue;
            if ((vis == 2 && G[k].occ) || (vis == 3 && G[k].occ == 3)) return true;
        }
        if (any) return false;   /* (else: another stretch of that gap) */
    }
    return true;
}

static int mc_owner(const LayoutContext *ctx, int i, int *child);
static void mc_rule_piece(DisplayList *dl, const LayoutBox *mb, int axis, int style, float x, float y, float w, float h, const float c[4]);
/* (a row gap of a box in columns split by a column break, or right before or after one: no rule there, CSS Gaps 1) */
static bool gap_row_cut(const LayoutContext *ctx, int idx, float oy, const CssGapLine *L)
{
    int mch_ = -1, mo_ = mc_owner(ctx, idx, &mch_);
    if (mo_ < 0 || ctx->boxes[mo_].mc_vert) return false;
    const LayoutBox *mb_ = &ctx->boxes[mo_], *cb_ = &ctx->boxes[mch_];
    double H_ = cb_->mc_seg_h > 0.0f ? cb_->mc_seg_h : mb_->mc_h;
    double top_ = cb_->mc_seg_h > 0.0f ? cb_->mc_src : mb_->y + mb_->padding_top + mb_->s->border_top;
    double g0 = oy + L->pos - L->w * 0.5 - top_, g1 = oy + L->pos + L->w * 0.5 - top_;
    if (H_ <= 1.0) return false;
    double f1 = fmod(g1, H_), f0 = fmod(g0, H_);
    return floor((g0 + 0.01) / H_) != floor((g1 - 0.01) / H_) || (g1 > 0.5 && (f1 < 0.5 || f1 > H_ - 0.5)) || (g0 > 0.5 && f0 < 0.5);
}
/* (the row gap gi starting a column, right at its top: where it starts, else NaN) */
static float gap_row_top_at(const LayoutContext *ctx, int idx, float oy, const CssGapLine *lines, int nl, int gi)
{
    for (int i = 0; i < nl; i++) if (lines[i].axis == 1 && lines[i].gi == gi) {
        const CssGapLine *L = &lines[i];
        int mch_ = -1, mo_ = mc_owner(ctx, idx, &mch_);
        if (mo_ < 0 || ctx->boxes[mo_].mc_vert) return NAN;
        const LayoutBox *mb_ = &ctx->boxes[mo_], *cb_ = &ctx->boxes[mch_];
        double H_ = cb_->mc_seg_h > 0.0f ? cb_->mc_seg_h : mb_->mc_h;
        double top_ = cb_->mc_seg_h > 0.0f ? cb_->mc_src : mb_->y + mb_->padding_top + mb_->s->border_top;
        double g0 = oy + L->pos - L->w * 0.5 - top_;
        if (H_ <= 1.0 || g0 <= 0.5) return NAN;
        double f0 = fmod(g0, H_);
        return f0 < 0.5 || f0 > H_ - 0.5 ? L->pos - L->w * 0.5f : NAN;
    }
    return NAN;
}
static bool gap_row_cut_at(const LayoutContext *ctx, int idx, float oy, const CssGapLine *lines, int nl, int gi)
{
    for (int i = 0; i < nl; i++) if (lines[i].axis == 1 && lines[i].gi == gi) return gap_row_cut(ctx, idx, oy, &lines[i]);
    return false;
}
/* (kind 2: a multi-column container's rows of columns, ox and oy its columns' origin along their axes) */
static void paint_gap_lines(const LayoutContext *ctx, DisplayList *dl, const LayoutBox *box, int idx, float op, unsigned char kind,
                            const CssGapLine *lines, int nl, const CssGapSeg *segs, float ox, float oy)
{
    const LayoutStyle *s = box->s;
    /* (a vertical flow's: its geometry along the flow's axes from the content corner, turned as painted) */
    int wv = kind & 0x10 ? (s->writing_mode == 1 || s->writing_mode == 3 ? 2 : 1) : 0;
    kind &= 0xF;
    int N[2] = { 0, 0 };
    for (int i = 0; i < nl; i++) N[lines[i].axis]++;
    for (int pass = 0; pass < 2; pass++) {
        int a = s->gr_overlap ? 1 - pass : pass;
        for (int i = 0; i < nl; i++) {
            const CssGapLine *L = &lines[i];
            if (L->axis != a) continue;
            int style;
            float rw, c[4];
            if (!gap_rule_of(s, a, L->gi, L->nn ? L->nn : N[a], op, &style, &rw, c)) continue;
            /* (a row gap split by a column break, or the last thing before one: no rule, CSS Gaps 1) */
            if (a == 1 && kind != 2 && !wv) {
                int mch_ = -1, mo_ = mc_owner(ctx, idx, &mch_);
                if (mo_ >= 0 && !ctx->boxes[mo_].mc_vert) {
                    const LayoutBox *mb_ = &ctx->boxes[mo_], *cb_ = &ctx->boxes[mch_];
                    double H_ = cb_->mc_seg_h > 0.0f ? cb_->mc_seg_h : mb_->mc_h;
                    double top_ = cb_->mc_seg_h > 0.0f ? cb_->mc_src : mb_->y + mb_->padding_top + mb_->s->border_top;
                    double g0 = oy + L->pos - L->w * 0.5 - top_, g1 = oy + L->pos + L->w * 0.5 - top_;
                    if (H_ > 1.0) {
                        double f1 = fmod(g1, H_);
                        double f0 = fmod(g0, H_);   /* (or the first thing after one) */
                        if (floor((g0 + 0.01) / H_) != floor((g1 - 0.01) / H_) || (g1 > 0.5 && (f1 < 0.5 || f1 > H_ - 0.5)) || (g0 > 0.5 && f0 < 0.5)) continue;
                    }
                }
            }
            int brk = s->gr[a].brk;
            if (kind == 1 && brk == 0) brk = 1;            /* (flex: normal is none) */
            if (kind == 2 && brk == 0) brk = a == 0 ? 2 : 1;   /* (columns: each row its own rules, a row gap's all the way) */
            int vis = kind == 1 ? 1 : s->gr[a].vis;
            if (vis == 0) vis = kind == 2 && a == 0 ? 3 : 1;   /* (column rules: between columns with content) */
            const CssGapSeg *G = segs + L->at;
            int n = L->n;
            /* (the crossing rule's width, for overlap-join) */
            #define CROSS_W(ci) ({ int st_; float w_, c_[4]; \
                (ci) >= 0 || (ci) == -2 ? (gap_rule_of(s, 1 - a, (ci) >= 0 ? (ci) : 0, N[1 - a], op, &st_, &w_, c_), w_) : 0.0f; })   /* (its width, painted or not; -2 a lane's own: the first) */
            float done = -1e30f;   /* (how far this gap's rule is painted: pieces joined over a crossing cover it once) */
            for (int d0 = 0; d0 < n;) {
                int d1 = d0;
                if (brk == 1) d1 = n - 1;
                else {
                    if (G[d0].disc) { d0++; continue; }
                    while (d1 + 1 < n && !G[d1 + 1].disc &&
                           !(brk == 2 && G[d1].jt != 0))   /* (normal: broken only where an item spans it) */
                        d1++;
                }
                /* The painted runs of [d0, d1]. */
                for (int p = d0; p <= d1;) {
                    bool on = vis == 1 || (vis == 2 && G[p].occ) || (vis == 3 && G[p].occ == 3);
                    if (!on) { p++; continue; }
                    int q = p;
                    while (q + 1 <= d1 && (vis == 1 || (vis == 2 && G[q + 1].occ) || (vis == 3 && G[q + 1].occ == 3))) q++;
                    float st = G[p].s, en = G[q].e;
                    /* (start: a cap at the gap's start, else the junction before) */
                    float jw = p == 0 ? L->jw0 : G[p - 1].jw;
                    int ci = p == 0 ? L->ci0 : G[p - 1].ci;
                    bool junc = p > 0 || L->jw0 > 0.0f;
                    {
                        int cvis0 = kind == 1 ? 1 : s->gr[1 - a].vis;
                        if (cvis0 == 0) cvis0 = 1;
                        if (junc && !gap_cross_on(lines, nl, segs, 1 - a, ci, L->pos, cvis0)) junc = false;   /* (a cap: its percentage still of the crossing gap) */
                        if (junc && a == 0 && kind != 2 && !wv && ci >= 0 && gap_row_cut_at(ctx, idx, oy, lines, nl, ci)) {
                            junc = false;   /* (the row gap cut at a column break: a cap) */
                            float t_ = gap_row_top_at(ctx, idx, oy, lines, nl, ci);
                            if (t_ == t_ && t_ < st) st = t_;   /* (a gap starting a column: the rule from the column's top) */
                        }
                    }
                    /* (right to left: a row gap's start is at its far end as laid out) */
                    int rv = a == 1 && s->direction == 1;
                    const __typeof__(s->gr[a].inset[0]) *in = &s->gr[a].inset[(junc ? 2 : 0) + rv];
                    bool ojs = in->oj && junc;
                    if (in->oj) st -= junc ? jw * 0.5f + CROSS_W(ci) * 0.5f : 0.0f;
                    else st += in->px + in->pct * jw;
                    jw = q == n - 1 ? L->jw1 : G[q].jw;
                    ci = q == n - 1 ? L->ci1 : G[q].ci;
                    junc = q < n - 1 || L->jw1 > 0.0f;
                    {
                        /* (a junction whose crossing rule isn't painted there ends it as a cap) */
                        int cvis = kind == 1 ? 1 : s->gr[1 - a].vis;
                        if (cvis == 0) cvis = 1;
                        if (junc && !gap_cross_on(lines, nl, segs, 1 - a, ci, L->pos, cvis)) junc = false;
                        if (junc && a == 0 && kind != 2 && !wv && ci >= 0 && gap_row_cut_at(ctx, idx, oy, lines, nl, ci)) junc = false;
                    }
                    in = &s->gr[a].inset[(junc ? 3 : 1) - rv];
                    if (in->oj) en += junc ? jw * 0.5f + CROSS_W(ci) * 0.5f : 0.0f;
                    else en -= in->px + in->pct * jw;
                    /* (a flex or multicol row gap's pieces joined over a crossing: it's covered once) */
                    if (ojs && a == 1 && kind != 0 && st < done) st = done;
                    done = en;
                    if (en > st) {
                        float across = L->pos - rw * 0.5f;
                        if (wv) {
                            float x_ = a == 0 ? across : st, y_ = a == 0 ? st : across, w_ = a == 0 ? rw : en - st, h_ = a == 0 ? en - st : rw;
                            float cl_ = (float)(box->x + box->padding_left + s->border_left), ct_ = (float)(box->y + box->padding_top + s->border_top);
                            gap_rule_piece(dl, box, 1 - a, style, wv == 1 ? cl_ + y_ : cl_ + (float)box->content_width - y_ - h_,
                                           s->writing_mode == 4 ? ct_ + (float)box->content_height - x_ - w_ : ct_ + x_, h_, w_, c);
                        } else if (kind == 2) {
                            if (a == 0) mc_rule_piece(dl, box, 0, style, ox + across, oy + st, rw, en - st, c);
                            else mc_rule_piece(dl, box, 1, style, ox + st, oy + across, en - st, rw, c);
                        } else if (a == 0) {
                            /* (in columns: broken at each column break it crosses, capped on both sides of it) */
                            float y0 = oy + st, y1 = oy + en;
                            int mch_ = -1, mo_ = mc_owner(ctx, idx, &mch_);
                            if (mo_ >= 0 && !ctx->boxes[mo_].mc_vert) {
                                const LayoutBox *mb_ = &ctx->boxes[mo_], *cb_ = &ctx->boxes[mch_];
                                double H_ = cb_->mc_seg_h > 0.0f ? cb_->mc_seg_h : mb_->mc_h;
                                double top_ = cb_->mc_seg_h > 0.0f ? cb_->mc_src : mb_->y + mb_->padding_top + mb_->s->border_top;
                                if (H_ > 1.0) {
                                    float ce = s->gr[0].inset[1].oj ? 0.0f : s->gr[0].inset[1].px, cs = s->gr[0].inset[0].oj ? 0.0f : s->gr[0].inset[0].px;
                                    for (int g = 0; g < 64; g++) {
                                        double k = floor((y0 - top_) / H_ + 1e-6) + 1.0, bnd = top_ + k * H_;
                                        if (bnd >= y1 - 0.01) break;
                                        float e_ = (float)bnd - ce;
                                        /* (past the break: to its own column's end there, hanging below it by the rest) */
                                        if (ce < 0.0f && style == CSS_BORDER_SOLID && t_gap_hang_n < 32 && (float)bnd > y0) {
                                            e_ = (float)bnd;
                                            t_gap_hang[t_gap_hang_n++] = (GapHang){ roundf(ox + across), roundf(ox + across + rw) - roundf(ox + across), roundf((float)bnd), -ce };
                                        }
                                        if (e_ > y0) gap_rule_piece(dl, box, 0, style, ox + across, y0, rw, e_ - y0, c);
                                        y0 = (float)bnd + cs;
                                        if (kind == 1 && (s->flex_direction == CSS_FLEX_DIRECTION_ROW || s->flex_direction == CSS_FLEX_DIRECTION_ROW_REVERSE)) {
                                            /* (an item beside it hanging past the column's end, whole there: its line ends there) */
                                            float gl_ = ox + L->pos - L->w * 0.5f, gr_ = ox + L->pos + L->w * 0.5f;
                                            for (int k_ = ctx->tree.nodes[idx].first_child_idx; k_ >= 0; k_ = ctx->tree.nodes[k_].next_sibling_idx) {
                                                const LayoutBox *kb_ = &ctx->boxes[k_];
                                                if (!kb_->s || (kb_->mc_hang != 1 && kb_->mc_hang != 3) || kb_->s->position == CSS_POSITION_ABSOLUTE || kb_->s->position == CSS_POSITION_FIXED) continue;
                                                float kt_ = (float)kb_->y, kbm_ = (float)(kb_->y + kb_->height);
                                                float kl_ = (float)(kb_->x - kb_->margin_left), kr_ = (float)(kb_->x + kb_->width + kb_->margin_right);
                                                if (kt_ < bnd - 0.01 && kbm_ > bnd + 0.01 && (fabsf(kr_ - gl_) < 0.6f || fabsf(kl_ - gr_) < 0.6f) && kbm_ > y0) y0 = kbm_;
                                            }
                                        }
                                    }
                                }
                            }
                            if (y1 > y0) gap_rule_piece(dl, box, 0, style, ox + across, y0, rw, y1 - y0, c);
                        }
                        else gap_rule_piece(dl, box, 1, style, ox + st, oy + across, en - st, rw, c);
                    }
                    p = q + 1;
                }
                d0 = d1 + 1;
            }
            #undef CROSS_W
        }
    }
}

static void paint_gap_rules(const LayoutContext *ctx, DisplayList *dl, const LayoutBox *box, int idx, float op)
{
    unsigned char kind = 0;
    const CssGapLine *lines;
    const CssGapSeg *segs;
    int nl = css_layout_gap_lines(ctx, idx, &kind, &lines, &segs);
    if (nl <= 0) return;
    if (box->s->writing_mode != 0) { paint_gap_lines(ctx, dl, box, idx, op, kind | 0x10, lines, nl, segs, 0.0f, 0.0f); return; }
    paint_gap_lines(ctx, dl, box, idx, op, kind, lines, nl, segs, (float)(box->x + box->padding_left + box->s->border_left),
                    (float)(box->y + box->padding_top + box->s->border_top));
}

/* A multi-column container's column rules (CSS Multicol 1 4): in the middle
 * of each gap between columns with content, as high as the columns, in the
 * rule's style (a left border of that width, painted as one). */
/* (a piece of a rule given along the column's axes: in a vertical flow, x
 * along the inline axis and y along the block axis, from the content start) */
static void mc_rule_piece(DisplayList *dl, const LayoutBox *mb, int axis, int style, float x, float y, float w, float h, const float c[4])
{
    if (!mb->mc_vert) { gap_rule_piece(dl, mb, axis, style, x, y, w, h, c); return; }
    float cl = (float)(mb->x + mb->padding_left + mb->s->border_left), ct = (float)(mb->y + mb->padding_top + mb->s->border_top);
    float px = mb->mc_vert == 1 ? cl + y : cl + (float)mb->content_width - y - h;
    gap_rule_piece(dl, mb, 1 - axis, style, px, ct + x, h, w, c);
}

/* (how far down the absolutely positioned boxes in k reach, those whose containing block is in k too) */
static float mc_oof_most(const LayoutContext *ctx, int k, bool pos, int depth)
{
    float most = -1e30f;
    if (depth > 64) return most;
    const LayoutBox *kb = &ctx->boxes[k];
    if (kb->s->position != CSS_POSITION_STATIC || kb->s->tf_text) pos = true;
    for (int c = ctx->tree.nodes[k].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
        const LayoutBox *b = &ctx->boxes[c];
        if (b->s->display == CSS_DISPLAY_NONE || b->s->position == CSS_POSITION_FIXED || b->mc_n > 0) continue;
        if (b->s->position == CSS_POSITION_ABSOLUTE) {
            if (pos && (float)(b->y + b->height) > most) most = (float)(b->y + b->height);
            continue;
        }
        float v = mc_oof_most(ctx, c, pos, depth + 1);
        if (v > most) most = v;
    }
    return most;
}

static void paint_column_rules(const LayoutContext *ctx, int idx, DisplayList *dl, const LayoutBox *mb, float op)
{
    const LayoutStyle *s = mb->s;
    if (mb->mc_n <= 0 || mb->mc_used < 1) return;
    int vm = mb->mc_vert;
    float cl0 = (float)(mb->x + mb->padding_left + s->border_left);
    float left = vm ? 0.0f : cl0;
    float top = vm ? 0.0f : (float)(mb->y + mb->padding_top + s->border_top) + mb->fs_cofs;   /* (a fieldset: below its legend) */
    bool rtl = (s->direction == 1) != (vm && s->writing_mode == 4);
    float U = vm ? (float)mb->content_height : (float)mb->content_width, W = mb->mc_w, G = mb->mc_gap, H = mb->mc_h;
    bool wrap = mb->mc_rgap >= 0.0f;
    /* (runs by place in the one column) */
    if (mb->mc_nseg > 0) {
        int Nr = mb->mc_n - 1 > 0 ? mb->mc_n - 1 : 0;
        /* (rows of columns between spanners: each run of rows a grid of gaps) */
        const LayoutMcSeg *SG = &ctx->mc_segs[mb->mc_seg0];
        int ns_ = mb->mc_nseg, per_ = mb->mc_n, nrow = 0;
        for (int sg = 1; sg < ns_; sg++) if (SG[sg].rgap >= 0.0f) nrow++;
        if (nrow > 0 && per_ <= 32 && ns_ <= 256 && !vm) {
            CssGapLine *L = (CssGapLine *)calloc((size_t)ns_ * (size_t)per_ + 1, sizeof *L);
            CssGapSeg *Sg = (CssGapSeg *)calloc((size_t)ns_ * (size_t)per_ * 2 + 1, sizeof *Sg);
            int nl = 0, ns = 0, ri = 0;
            for (int a = 0; L && Sg && a < ns_;) {
                int b = a;
                while (b + 1 < ns_ && SG[b + 1].rgap >= 0.0f) b++;
                /* (column-rule-break: none: one rule through the runs, behind the spanners) */
                int ca = a, cb = b;
                if (s->gr[0].brk == 1) { ca = 0; cb = a == 0 ? ns_ - 1 : -1; }
                for (int g = 0; g + 1 < per_ && cb >= ca; g++) {
                    CssGapLine *l = &L[nl++];
                    float mid = (g + 1) * (W + G) - G * 0.5f;
                    l->axis = 0; l->gi = g; l->nn = Nr; l->pos = rtl ? U - mid : mid; l->w = G; l->ci0 = l->ci1 = -1; l->at = ns; l->n = cb - ca + 1;
                    for (int r = ca, rj = ri; r <= cb; r++) {
                        CssGapSeg *q = &Sg[ns++];
                        bool jn = r < cb && SG[r + 1].rgap >= 0.0f;
                        q->s = SG[r].dst - top; q->e = q->s + SG[r].h; q->jw = jn ? SG[r + 1].rgap : 0.0f; q->ci = jn ? rj++ : -1; q->jt = 2;
                        q->occ = (unsigned char)((g < SG[r].used ? 1 : 0) | (g + 1 < SG[r].used ? 2 : 0));
                    }
                }
                for (int r = a; r < b; r++) {
                    CssGapLine *l = &L[nl++];
                    float rgp = SG[r + 1].rgap;
                    l->axis = 1; l->gi = ri + (r - a); l->nn = nrow; l->pos = SG[r].dst + SG[r].h + rgp * 0.5f - top; l->w = rgp; l->ci0 = l->ci1 = -1; l->at = ns; l->n = per_;
                    for (int k = 0; k < per_; k++) {
                        int col = rtl ? per_ - 1 - k : k;
                        CssGapSeg *q = &Sg[ns++];
                        q->s = rtl ? U - (col + 1) * (W + G) + G : col * (W + G); q->e = q->s + W;
                        q->jw = k < per_ - 1 ? G : 0.0f; q->ci = k < per_ - 1 ? (rtl ? per_ - 2 - k : k) : -1; q->jt = 2;
                        q->occ = (unsigned char)((col < SG[r].used ? 1 : 0) | (col < SG[r + 1].used ? 2 : 0));
                    }
                    /* (at a break of the columns around it: none) */
                    int och_ = -1, oo_ = mc_owner(ctx, idx, &och_);
                    if (oo_ >= 0 && !ctx->boxes[oo_].mc_vert && ctx->boxes[oo_].mc_h > 1.0f) {
                        const LayoutBox *ob_ = &ctx->boxes[oo_];
                        float otop_ = (float)(ob_->y + ob_->s->border_top + ob_->padding_top), oh_ = ob_->mc_h;
                        float g0_ = SG[r].dst + SG[r].h - otop_, g1_ = g0_ + rgp;
                        float kb_ = floorf(g1_ / oh_ + 0.001f) * oh_;
                        if (kb_ > 0.5f && kb_ >= g0_ - 0.01f && kb_ <= g1_ + 0.01f) l->n = 0;
                    }
                }
                ri += b - a;
                a = b + 1;
            }
            if (L && Sg) paint_gap_lines(ctx, dl, mb, idx, op, 2, L, nl, Sg, left, top);
            free(L);
            free(Sg);
            return;
        }
        for (int sg = 0; sg < mb->mc_nseg; sg++) {
            const LayoutMcSeg *S = &ctx->mc_segs[mb->mc_seg0 + sg];
            float base = vm ? S->dst - (float)(mb->y + mb->padding_top + s->border_top) * 0.0f : S->dst;
            for (int g = 0; g + 1 < S->used; g++) {
                int style;
                float rw, c[4];
                if (!gap_rule_of(s, 0, g, Nr, op, &style, &rw, c)) continue;
                float mid = (g + 1) * (W + G) - G * 0.5f;
                if (rtl) mid = U - mid;
                mc_rule_piece(dl, mb, 0, style, left + mid - rw * 0.5f, base, rw, S->h, c);
            }
        }
        return;
    }
    /* (spanners: each run of columns between them its rules, as tall as it is,
     * between the columns it has content in) */
    if (!wrap) {
        bool any_span = false;
        for (int c = ctx->tree.nodes[idx].first_child_idx; c >= 0 && !any_span; c = ctx->tree.nodes[c].next_sibling_idx)
            any_span = ctx->boxes[c].mc_span && ctx->boxes[c].s->display != CSS_DISPLAY_NONE;
        if (any_span) {
            int k = ctx->tree.nodes[idx].first_child_idx;
            /* (the runs: where each is painted, how tall, its columns with content, those overflowing too) */
            enum { MR = 64, MG = 63 };
            float rd[MR], rh[MR];
            int rc[MR], nr = 0, maxc = 0;
            while (k >= 0 && nr < MR) {
                if (ctx->boxes[k].mc_span) { k = ctx->tree.nodes[k].next_sibling_idx; continue; }
                float dst = ctx->boxes[k].mc_dst, src = ctx->boxes[k].mc_src, h = ctx->boxes[k].mc_seg_h, most = src;
                for (; k >= 0 && !ctx->boxes[k].mc_span; k = ctx->tree.nodes[k].next_sibling_idx) {
                    const LayoutBox *kb = &ctx->boxes[k];
                    if (kb->s->display == CSS_DISPLAY_NONE || kb->s->position == CSS_POSITION_ABSOLUTE || kb->s->position == CSS_POSITION_FIXED) continue;
                    float e = vm == 1 ? (float)(kb->x + kb->width) - cl0 : vm == 2 ? cl0 + (float)mb->content_width - (float)kb->x : (float)(kb->y + kb->height);
                    if (e > most) most = e;
                    if (!vm) { e = mc_oof_most(ctx, k, false, 0); if (e > most) most = e; }
                }
                if (h <= 0.5f || most <= src + 0.01f) continue;
                int used = (int)ceilf((most - src - 0.01f) / h);
                /* (the last run of a container of a height, balanced: its columns to the content edge, every one) */
                if (k < 0 && s->height_set && s->column_fill == 0 && used < mb->mc_n && s->gr[0].vis == 0) used = mb->mc_n;
                if (k < 0 && s->height_set && s->column_fill == 0 && !vm && top + (float)mb->content_height - dst > h) h = top + (float)mb->content_height - dst;
                if (used > maxc) maxc = used;
                rd[nr] = dst; rh[nr] = h; rc[nr] = used; nr++;
            }
            /* (each gap a line through the runs: broken where a spanner crosses it, the overflowing columns' not) */
            if (s->gr[0].vis == 1 && s->column_count > 0 && maxc < mb->mc_n) maxc = mb->mc_n;   /* (all: a count's every gap) */
            int ng = maxc - 1 < MG ? maxc - 1 : MG;
            if (ng > 0 && nr > 0) {
                CssGapLine *L = (CssGapLine *)calloc((size_t)ng, sizeof *L);
                CssGapSeg *Sg = (CssGapSeg *)calloc((size_t)ng * (size_t)nr * 2, sizeof *Sg);
                int ns = 0;
                for (int g = 0; L && Sg && g < ng; g++) {
                    CssGapLine *l = &L[g];
                    float mid = (g + 1) * (W + G) - G * 0.5f;
                    l->axis = 0; l->gi = g; l->nn = mb->mc_n - 1 > 0 ? mb->mc_n - 1 : 0; l->pos = rtl ? U - mid : mid; l->w = G; l->ci0 = l->ci1 = -1; l->at = ns; l->n = 0;
                    for (int r = 0; r < nr; r++) {
                        CssGapSeg *q = &Sg[ns++];
                        /* (a rule through the spanners: over each it's wanted, the spanner on both its sides) */
                        if (r > 0 && s->gr[0].brk == 1 && g + 1 < mb->mc_n && rd[r] > rd[r - 1] + rh[r - 1]) {
                            q->s = rd[r - 1] + rh[r - 1] - top; q->e = rd[r] - top; q->ci = -1; q->jt = 2; q->occ = 3;
                            q = &Sg[ns++];
                            l->n++;
                        }
                        l->n++;
                        q->s = rd[r] - top; q->e = q->s + rh[r]; q->jw = 0.0f; q->ci = -1; q->jt = g + 1 < mb->mc_n ? 2 : 0;
                        q->occ = (unsigned char)((g < rc[r] ? 1 : 0) | (g + 1 < rc[r] ? 2 : 0));
                    }
                }
                if (L && Sg) paint_gap_lines(ctx, dl, mb, idx, op, 2, L, ng, Sg, left, top);
                free(L);
                free(Sg);
            }
            return;
        }
    }
    int per = wrap ? mb->mc_n : mb->mc_used;      /* (columns in a row) */
    int used = mb->mc_used;
    if (!wrap && s->gr[0].vis == 1 && per < mb->mc_n) per = used = mb->mc_n;   /* (rule-visibility-items: all, the empty columns' gaps too) */
    int rows = wrap ? (used + per - 1) / per : 1;
    float RG = wrap ? mb->mc_rgap : 0.0f;
    /* (balanced in a container of a height: its columns to the content edge) */
    if (rows == 1 && !vm && s->height_set && s->column_fill == 0 && !mb->mc_nested && (float)mb->content_height > H) H = (float)mb->content_height;
    /* (nested: to its content edge or its outer column's end, not on into the outer columns after) */
    if (rows == 1 && !vm && s->height_set && s->column_fill == 0 && mb->mc_nested && (float)mb->content_height > H) {
        int och_ = -1, oo_ = mc_owner(ctx, idx, &och_);
        if (oo_ >= 0 && !ctx->boxes[oo_].mc_vert && ctx->boxes[oo_].mc_h > 1.0f) {
            const LayoutBox *ob_ = &ctx->boxes[oo_];
            float otop_ = (float)(ob_->y + ob_->s->border_top + ob_->padding_top), oh_ = ob_->mc_h;
            float cend_ = otop_ + (floorf((top - otop_) / oh_ + 0.001f) + 1.0f) * oh_;
            float lim_ = fminf((float)mb->content_height, cend_ - top);
            if (lim_ > H) H = lim_;
        }
    }
    int Nc = per - 1 > 0 ? per - 1 : 0;
    /* (nested, balanced, of a height: the last row cut short by that, what it holds balanced in it) */
    float lastH = H;
    int lastUsed = used;
    if (wrap && rows > 1 && mb->mc_nested && !vm && s->height_set && s->column_fill == 0 && RG <= 0.0f) {
        float room = (float)mb->content_height - (rows - 1) * (H + RG);
        int inlast = used - (rows - 1) * per;
        if (room > 0.5f && room < H - 0.5f && inlast > 0) {
            int k = (int)ceilf(inlast * H / room - 0.01f);
            if (k > per) k = per;
            lastH = room;
            lastUsed = (rows - 1) * per + k;
        }
    }
    /* (rows of columns: a grid of them, its gaps' segments by cell) */
    if (wrap && rows > 1 && per <= 32 && rows <= 64) {
        enum { ML = 96, MS = 32 * 64 * 2 };
        CssGapLine *L = (CssGapLine *)calloc(ML, sizeof *L);
        CssGapSeg *Sg = (CssGapSeg *)calloc(MS, sizeof *Sg);
        int nl = 0, ns = 0;
        if (L && Sg) {
            for (int g = 0; g + 1 < per; g++) {
                CssGapLine *l = &L[nl++];
                float mid = (g + 1) * (W + G) - G * 0.5f;
                l->axis = 0; l->gi = g; l->pos = rtl ? U - mid : mid; l->w = G; l->ci0 = l->ci1 = -1; l->at = ns; l->n = rows;
                for (int r = 0; r < rows; r++) {
                    CssGapSeg *q = &Sg[ns++];
                    int u_ = r == rows - 1 ? lastUsed : used;
                    q->s = r * (H + RG); q->e = q->s + (r == rows - 1 ? lastH : H); q->jw = r < rows - 1 ? RG : 0.0f; q->ci = r < rows - 1 ? r : -1; q->jt = 2;
                    q->occ = (unsigned char)((r * per + g < u_ ? 1 : 0) | (r * per + g + 1 < u_ ? 2 : 0));
                }
            }
            for (int r = 0; r + 1 < rows; r++) {
                CssGapLine *l = &L[nl++];
                l->axis = 1; l->gi = r; l->pos = (r + 1) * (H + RG) - RG * 0.5f; l->w = RG; l->ci0 = l->ci1 = -1; l->at = ns; l->n = per;
                for (int k = 0; k < per; k++) {
                    int col = rtl ? per - 1 - k : k;
                    CssGapSeg *q = &Sg[ns++];
                    q->s = rtl ? U - (col + 1) * (W + G) + G : col * (W + G); q->e = q->s + W;
                    q->jw = k < per - 1 ? G : 0.0f; q->ci = k < per - 1 ? (rtl ? per - 2 - k : k) : -1; q->jt = 2;
                    q->occ = (unsigned char)((r * per + col < used ? 1 : 0) | ((r + 1) * per + col < used ? 2 : 0));
                }
                /* (at a break of the columns around it: none) */
                int och_ = -1, oo_ = mc_owner(ctx, idx, &och_);
                if (oo_ >= 0 && !ctx->boxes[oo_].mc_vert && ctx->boxes[oo_].mc_h > 1.0f) {
                    const LayoutBox *ob_ = &ctx->boxes[oo_];
                    float otop_ = (float)(ob_->y + ob_->s->border_top + ob_->padding_top), oh_ = ob_->mc_h;
                    float g0_ = top + (r + 1) * H + r * RG - otop_, g1_ = g0_ + RG;
                    float kb_ = floorf(g1_ / oh_ + 0.001f) * oh_;   /* (the break at or before its end) */
                    if (kb_ > 0.5f && kb_ >= g0_ - 0.01f && kb_ <= g1_ + 0.01f) l->n = 0;
                }
            }
            paint_gap_lines(ctx, dl, mb, idx, op, 2, L, nl, Sg, left, top);
        }
        free(L);
        free(Sg);
        return;
    }
    /* (rules between columns with content: in each row, each its row's height) */
    for (int pass = 0; pass < 2; pass++) {
        int a = s->gr_overlap ? 1 - pass : pass;
        if (a == 0) {
            for (int r = 0; r < rows; r++) {
                int incol = r == rows - 1 ? used - r * per : per;
                for (int g = 0; g + 1 < incol; g++) {
                    int style;
                    float rw, c[4];
                    if (!gap_rule_of(s, 0, g, Nc, op, &style, &rw, c)) continue;
                    float mid = (g + 1) * (W + G) - G * 0.5f;
                    if (rtl) mid = U - mid;
                    float st = r * (H + RG), en = st + H;
                    /* (ends: caps at the container's edges, junctions at row gaps) */
                    bool j0 = r > 0, j1 = r < rows - 1;
                    const __typeof__(s->gr[0].inset[0]) *in = &s->gr[0].inset[j0 ? 2 : 0];
                    st += in->oj ? (j0 ? -RG * 0.5f : 0.0f) : in->px + in->pct * (j0 ? RG : 0.0f);
                    in = &s->gr[0].inset[j1 ? 3 : 1];
                    en -= in->oj ? (j1 ? -RG * 0.5f : 0.0f) : in->px + in->pct * (j1 ? RG : 0.0f);
                    if (en > st) mc_rule_piece(dl, mb, 0, style, left + mid - rw * 0.5f, top + st, rw, en - st, c);
                }
            }
        } else {
            for (int r = 0; r + 1 < rows; r++) {
                int style;
                float rw, c[4];
                if (!gap_rule_of(s, 1, r, rows - 1, op, &style, &rw, c)) continue;
                float mid = (r + 1) * (H + RG) - RG * 0.5f;
                float st = 0.0f, en = U;
                const __typeof__(s->gr[1].inset[0]) *in = &s->gr[1].inset[0];
                if (!in->oj) st += in->px;
                in = &s->gr[1].inset[1];
                if (!in->oj) en -= in->px;
                if (en > st) mc_rule_piece(dl, mb, 1, style, left + st, top + mid - rw * 0.5f, en - st, rw, c);
            }
        }
    }
}

/* box-decoration-break: clone in columns: what [from, count) painted, of box
 * i, its decorations again at each break when i is the box (a border band
 * each side of it), its content moved into the fragments past them when i is
 * in it. */
static bool dl_box_under(const LayoutContext *ctx, int i, int t);
static void dlp_touched(int from);
static __thread const int *t_tfa;   /* (build_display_list_impl: each box's nearest transformed box, itself or an ancestor; -1 none) */
static __thread int t_tfa_n;
static void dl_bdb_clone(const LayoutContext *ctx, DisplayList *dl, int from, int i, float op)
{
    int a = -1;
    for (int p = i, d = 0; p >= 0 && d < 256; p = ctx->tree.nodes[p].parent_idx, d++) {
        if (p != i && ctx->boxes[p].mc_n > 0) break;
        if (ctx->boxes[p].bdb_n > 0 && (ctx->boxes[p].s->bdb_clone || (ctx->boxes[p].s->table_role == 1 && (ctx->boxes[p].rep_h >= 0 || ctx->boxes[p].rep_f >= 0)))) { a = p; break; }
    }
    if (a < 0 || dl->count <= from) return;
    int mch = -1, mo = mc_owner(ctx, a, &mch);
    if (mo < 0) return;
    dlp_touched(from);
    const LayoutBox *mb = &ctx->boxes[mo], *chb = &ctx->boxes[mch], *A = &ctx->boxes[a];
    float top = (float)(mb->y + mb->padding_top + mb->s->border_top) + mb->fs_cofs, H = mb->mc_h;
    if (chb->mc_seg_h > 0.0f) { top = chb->mc_src; H = chb->mc_seg_h; }
    if (H <= 1.0f) return;
    float bt = (float)A->s->border_top, bb = (float)A->s->border_bottom;
    float dt = bt + (float)A->padding_top, db = (float)A->padding_bottom + bb;
    float B1 = top + (floorf(((float)A->y - top) / H + 1e-4f) + 1.0f) * H;
    int n = A->bdb_n;
    bool rep = !A->s->bdb_clone && A->s->table_role == 1 && (A->rep_h >= 0 || A->rep_f >= 0);
    float S0r = 0.0f;
    if (rep) {
        /* (a table's repeated groups: the header atop each later fragment, the footer at the foot of each earlier one) */
        const LayoutBox *hb = A->rep_h >= 0 ? &ctx->boxes[A->rep_h] : NULL, *fb = A->rep_f >= 0 ? &ctx->boxes[A->rep_f] : NULL;
        dt = hb ? (float)hb->height : 0.0f;
        db = fb ? (float)fb->height : 0.0f;
        if (a == i) return;
        bool in_h = hb && dl_box_under(ctx, i, A->rep_h), in_f = fb && dl_box_under(ctx, i, A->rep_f);
        /* (positioned out of the group, its containing block outside it: drawn once, as it is) */
        int grp_ = in_h ? A->rep_h : in_f ? A->rep_f : -1;
        for (int p = i; grp_ >= 0 && p >= 0 && p != grp_; p = ctx->tree.nodes[p].parent_idx) {
            const LayoutStyle *ps_ = ctx->boxes[p].s;
            if (ps_->position != CSS_POSITION_ABSOLUTE && ps_->position != CSS_POSITION_FIXED) continue;
            bool held_ = false;
            for (int q = ctx->tree.nodes[p].parent_idx; q >= 0 && !held_; q = ctx->tree.nodes[q].parent_idx) {
                if (ctx->boxes[q].s->position != CSS_POSITION_STATIC) held_ = true;
                if (q == grp_) break;
            }
            if (!held_) return;
        }
        if (in_h || in_f) {
            int n0 = dl->count - from;
            DisplayListCmd *src = (DisplayListCmd *)malloc((size_t)n0 * sizeof(DisplayListCmd));
            if (!src) return;
            memcpy(src, dl->cmds + from, (size_t)n0 * sizeof(DisplayListCmd));
            if (in_f) dl->count = from;   /* (the footer itself after the last piece of the body, moved there) */
            for (int j = in_h ? 1 : 0; j <= n; j++) {
                float dy = in_h ? B1 + (j - 1) * H - (float)hb->y : (j < n ? B1 + j * H - db : 0.0f) - (float)fb->y;
                if (in_f && j == n) dy = (float)(n * (dt + db));
                if (!display_list_reserve(dl, n0)) break;
                for (int k = 0; k < n0; k++) {
                    DisplayListCmd cmd = src[k];
                    cmd.y += dy;
                    if (cmd.type == DL_BORDER) cmd.u.border.y += dy;
                    dl->cmds[dl->count++] = cmd;
                }
            }
            free(src);
            return;
        }
        S0r = hb ? (float)(hb->y + hb->height) : (float)(A->y + A->s->border_top + A->padding_top);
    }
    if (a == i) {
        for (int j = 0; j < n; j++) {
            float Bj = B1 + j * H, c[4];
            if (bb > 0.0f && A->s->border_style[3]) { border_side_color(A, 3, op, c); display_list_add_rect(dl, (float)A->x, Bj - bb, (float)A->width, bb, c[0], c[1], c[2], c[3]); }
            if (bt > 0.0f && A->s->border_style[2]) { border_side_color(A, 2, op, c); display_list_add_rect(dl, (float)A->x, Bj, (float)A->width, bt, c[0], c[1], c[2], c[3]); }
        }
        return;
    }
    /* (repeated groups: the border-spacing between them and the body's pieces too) */
    if (rep) {
        HtmlNode *an = css_layout_box_node(ctx, a);
        bool tbl = an && an->type == HTML_NODE_ELEMENT && an->tag_name && !strcasecmp(an->tag_name, "table");   /* (a <table>: 2px unless said; display: table none) */
        float sp = A->s->border_collapse ? 0.0f : A->s->border_spacing_set ? (float)A->s->border_spacing_v : tbl ? 2.0f : 0.0f;
        if (A->rep_h >= 0) dt += sp;
        if (A->rep_f >= 0) db += sp;
        if (A->rep_h >= 0) S0r += sp;
    }
    float S0 = rep ? S0r : (float)A->y + dt, c1 = B1 - db - S0, ck = H - dt - db;
    if (ck <= 0.5f) return;
    int n0 = dl->count - from;
    DisplayListCmd *src = (DisplayListCmd *)malloc((size_t)n0 * sizeof(DisplayListCmd));
    if (!src) return;
    memcpy(src, dl->cmds + from, (size_t)n0 * sizeof(DisplayListCmd));
    dl->count = from;
    for (int j = 0; j <= n; j++) {
        float lo = j == 0 ? -1e9f : S0 + c1 + (j - 1) * ck, hi = j == n ? 1e9f : S0 + c1 + j * ck;
        float clipr[4] = { -1e9f, lo, 1e9f, hi }, dy = j * (dt + db);
        if (!display_list_reserve(dl, n0)) break;
        for (int k = 0; k < n0; k++) {
            DisplayListCmd cmd = src[k];
            if (!dl_clip_cmd(&cmd, clipr)) continue;
            cmd.y += dy;
            if (cmd.type == DL_BORDER) cmd.u.border.y += dy;
            dl->cmds[dl->count++] = cmd;
        }
    }
    free(src);
}

/* What [from, count) painted, in container m's columns (the run of child's). */
/* (the transform xf with what it applies to moved by (dx, dy)) */
static void xf_moved(float out[6], const float xf[6], float dx, float dy)
{
    memcpy(out, xf, 6 * sizeof(float));
    out[4] = xf[4] + dx - (xf[0] * dx + xf[2] * dy);
    out[5] = xf[5] + dy - (xf[1] * dx + xf[3] * dy);
}

static bool dl_put_xform(DisplayList *dl, const float xf[6])
{
    if (!display_list_reserve(dl, 1)) return false;
    DisplayListCmd *xc = &dl->cmds[dl->count++];
    memset(xc, 0, sizeof *xc);
    xc->type = DL_XFORM;
    memcpy(xc->u.xf, xf, 6 * sizeof(float));
    return true;
}

static int dl_add_mask(DisplayList *dl, const DisplayMask *m);

/* (a copy of mask mi moved by (dx, dy): its index) */
static int dl_mask_moved(DisplayList *dl, int mi, float dx, float dy)
{
    /* (a layered mask's layers, a polygon's further corners: after it there, and here) */
    int n = 1, first = -1;
    if (dl->masks[mi].kind == 12) n += dl->masks[mi].nstops;
    else if (dl->masks[mi].kind == 7) while (mi + n < dl->mask_count && dl->masks[mi + n].kind == 11) n++;
    if (mi + n > dl->mask_count) n = dl->mask_count - mi;
    for (int k = 0; k < n; k++) {
        DisplayMask m = dl->masks[mi + k];
        m.x += dx;
        m.y += dy;
        if (m.kind != 9) { m.ix += dx; m.iy += dy; }   /* (a filter's: a drop-shadow's offsets) */
        dl_mask_move_clip(&m, dx, dy);
        int ni = dl_add_mask(dl, &m);
        if (ni < 0) return -1;
        if (!k) first = ni;
    }
    return first;
}

static __thread int t_seg_pick = -1;
static __thread int t_mc_box = -1;   /* (the box whose painting is being put in columns) */
static __thread bool t_mc_flat;   /* (no transform of the page is in three dimensions) */
static float (*g_mc_clip)[4];   /* (each box's clip from its ancestors, while a list is built) */
static void dl_columns_range(const LayoutContext *ctx, DisplayList *dl, int from, int m, int child, const float *xf0)
{
    const LayoutBox *chb = &ctx->boxes[child];
    if (chb->mc_span) return;
    if (ctx->boxes[m].s->is_fieldset && ctx->boxes[m].fs_legend == child + 1) return;   /* (a fieldset's rendered legend: outside its columns) */
    int n0 = dl->count - from;
    if (n0 <= 0) return;
    dlp_touched(from);
    /* (masks, shadows and transforms move with the column they are in; a mask
     * that opens or closes outside the range: left whole) */
    bool has_x = false;
    float xf_end[6] = { 1, 0, 0, 1, 0, 0 };
    if (xf0) memcpy(xf_end, xf0, sizeof xf_end);
    {
        int bal = 0;
        for (int k = from; k < dl->count; k++) {
            DisplayListCmdType t = dl->cmds[k].type;
            if (t == DL_MASK_BEGIN) bal++;
            else if (t == DL_MASK_END) { if (--bal < 0) return; }
            else if (t == DL_XFORM) { has_x = true; memcpy(xf_end, dl->cmds[k].u.xf, sizeof xf_end); }
        }
        if (bal) return;
    }
    bool xf_linear = xf0 && (xf0[0] != 1.0f || xf0[1] != 0.0f || xf0[2] != 0.0f || xf0[3] != 1.0f);
    bool need_x = has_x || xf_linear;
    const LayoutBox *mb = &ctx->boxes[m];
    float left = (float)(mb->x + mb->padding_left + mb->s->border_left);
    float top = (float)(mb->y + mb->padding_top + mb->s->border_top) + mb->fs_cofs;
    float W = mb->mc_w, G = mb->mc_gap, H = mb->mc_h, dst = top;
    float seg_end = 1e9f;
    /* (runs by place in the one column: each has the part of the range in it) */
    if (mb->mc_nseg > 0 && t_seg_pick < 0) {
        DisplayListCmd *all = (DisplayListCmd *)malloc((size_t)n0 * sizeof(DisplayListCmd));
        if (!all) return;
        memcpy(all, dl->cmds + from, (size_t)n0 * sizeof(DisplayListCmd));
        dl->count = from;
        for (int sg = 0; sg < mb->mc_nseg; sg++) {
            int f2 = dl->count;
            const LayoutMcSeg *S = &ctx->mc_segs[mb->mc_seg0 + sg];
            if (S->h <= 0.5f) continue;
            if (!display_list_reserve(dl, n0)) break;
            for (int k = 0; k < n0; k++) {
                DisplayListCmd cmd = all[k];
                if (cmd.type != DL_MASK_BEGIN && cmd.type != DL_MASK_END && cmd.type != DL_XFORM) {
                    float cl_[4] = { -1e9f, sg == 0 ? -1e9f : S->src, 1e9f, sg == mb->mc_nseg - 1 ? 1e9f : S->end };
                    if (cmd.type == DL_SHADOW ? (cmd.y >= cl_[3] || cmd.y + cmd.h <= cl_[1]) : !dl_clip_cmd(&cmd, cl_)) continue;
                }
                dl->cmds[dl->count++] = cmd;
            }
            t_seg_pick = sg;
            dl_columns_range(ctx, dl, f2, m, child, xf0);
            t_seg_pick = -1;
        }
        free(all);
        return;
    }
    /* (a vertical flow: the block axis along x, the inline axis along y; below,
     * top, dst and H are block offsets from the content start) */
    int vm = mb->mc_vert;
    float cl = left, cr = left + (float)mb->content_width, ctop = top;
    if (vm) { dst = top = 0.0f; }
    bool first_run = true, last_run = true;
    if (mb->mc_nseg > 0 && t_seg_pick >= 0) {
        const LayoutMcSeg *S = &ctx->mc_segs[mb->mc_seg0 + t_seg_pick];
        first_run = t_seg_pick == 0;
        last_run = t_seg_pick == mb->mc_nseg - 1;
        dst = S->dst;
        top = S->src;
        H = S->h;
        seg_end = S->end;
    } else if (chb->mc_seg_h > 0.0f) {
        first_run = chb->mc_src <= top + 0.01f;
        last_run = chb->mc_seg_last;
        dst = chb->mc_dst;
        top = chb->mc_src;
        H = chb->mc_seg_h;
    }
    (void)seg_end;
    if (H <= 0.5f) return;
    /* (in what can't break and hangs over its column's end: whole in that
     * column, in no other; a box around such: longer there by what went with it) */
    int hang_col = -1, next = 0;
    int ext_col[16];
    float ext_v[16];
    bool whole_ = false;
    if (!vm && t_mc_box >= 0 && t_mc_box != m && mb->mc_rgap < 0.0f && mb->mc_nseg <= 0 && !g_css_print.on) {
        /* (out of flow at its static position, its containing block not inside the columns: not cut, whole in the column
         * that position is in; one at a column's end in that column) */
        int cand = -1;
        for (int p = t_mc_box, d = 0; p >= 0 && p != m && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) {
            const LayoutStyle *ps = ctx->boxes[p].s;
            if (ps->position != CSS_POSITION_ABSOLUTE && ps->position != CSS_POSITION_FIXED) continue;
            bool fx = ps->position == CSS_POSITION_FIXED, out = true;
            for (int q = ctx->tree.nodes[p].parent_idx, e = 0; q >= 0 && q != m && e < 1024 && out; q = ctx->tree.nodes[q].parent_idx, e++) {
                const LayoutStyle *qs = ctx->boxes[q].s;
                if ((!fx && qs->position != CSS_POSITION_STATIC) || (qs->abs_cb && qs->abs_cb != 1024 && qs->display != CSS_DISPLAY_INLINE)) out = false;
            }
            if (out) cand = p;   /* (the outermost such) */
        }
        if (cand >= 0 && ctx->boxes[cand].s->positioned_sides == 0) {
            const LayoutBox *cbx = &ctx->boxes[cand];
            double py = cbx->y - cbx->margin_top - top;
            int wc = py > 0.0 ? (int)floor((py + 0.01) / H) : 0;
            int par_ = ctx->tree.nodes[cand].parent_idx;
            double pend_ = par_ >= 0 ? ctx->boxes[par_].y + ctx->boxes[par_].height - top : py;
            if (wc > 0 && py - wc * H < 0.02 && pend_ <= wc * H + 0.02) wc--;   /* (at a column's end, the box it is in ending there: that column) */
            hang_col = wc;
            whole_ = true;
        }
        else if (cand >= 0 && (ctx->boxes[cand].s->positioned_sides & (LAYOUT_SIDE_TOP | LAYOUT_SIDE_BOTTOM))) {
            /* (nested columns, placed down by its insets from a containing block outside these: the outer ones' to cut, not these) */
            bool outer_ = false;
            for (int q = ctx->tree.nodes[m].parent_idx, e = 0; q >= 0 && e < 1024 && !outer_; q = ctx->tree.nodes[q].parent_idx, e++) outer_ = ctx->boxes[q].mc_n > 0;
            if (outer_) { hang_col = 0; whole_ = true; }
        }
    }
    if (!whole_ && !vm && t_mc_box >= 0 && t_mc_box != m) {
        int hb = -1;
        bool ours = false;
        for (int p = t_mc_box, d = 0; p >= 0 && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) {
            if (p == m) { ours = true; break; }
            if (ctx->boxes[p].mc_n > 0) break;
            if (ctx->boxes[p].mc_hang == 1 || ctx->boxes[p].mc_hang == 3 || ctx->boxes[p].mc_hang == 4) hb = p;
        }
        if (ours && hb >= 0) {
            hang_col = (int)floorf(((float)ctx->boxes[hb].y - top + 0.01f) / H);
            /* (nothing of it, at a column's end: the last thing in that column) */
            if (ctx->boxes[hb].height <= 0.0 && hang_col > 0 && (float)ctx->boxes[hb].y - top - hang_col * H < 0.02f) hang_col--;
            if (ctx->boxes[hb].mc_hang == 4) hang_col++;   /* (above the next column's top: that column's) */
        }
        else if (ours && ctx->boxes[t_mc_box].mc_hang == 2) {
            float rem = ctx->boxes[t_mc_box].mc_cut;
            int q = ctx->tree.nodes[t_mc_box].first_child_idx;
            for (int guard = 0; q >= 0 && guard < 100000 && next < 16 && rem > 0.0f; guard++) {
                const LayoutBox *qb = &ctx->boxes[q];
                bool is = qb->mc_hang == 1;
                if (is) {
                    int hc = (int)floorf(((float)qb->y - top + 0.01f) / H);
                    float o = (float)(qb->y + qb->height) - (top + (hc + 1) * H);
                    if (o > rem) o = rem;
                    if (o > 0.0f) { ext_col[next] = hc; ext_v[next] = o; next++; rem -= o; }
                }
                if (!is && qb->mc_hang == 2 && ctx->tree.nodes[q].first_child_idx >= 0) { q = ctx->tree.nodes[q].first_child_idx; continue; }
                while (q >= 0 && q != t_mc_box && ctx->tree.nodes[q].next_sibling_idx < 0) q = ctx->tree.nodes[q].parent_idx;
                if (q < 0 || q == t_mc_box) break;
                q = ctx->tree.nodes[q].next_sibling_idx;
            }
        }
    }
    float bottom = top;
    for (int k = from; k < dl->count; k++) {
        const DisplayListCmd *q = &dl->cmds[k];
        if (!(q->w > 0.0f && q->h > 0.0f) || q->type == DL_MASK_BEGIN || q->type == DL_MASK_END || q->type == DL_XFORM) continue;
        float e = vm == 1 ? q->x + q->w - cl : vm == 2 ? cr - q->x : q->y + q->h;
        if (e > bottom) bottom = e;
    }
    /* (more columns than the count when its height holds the content short; a
     * hair over a column's end is that column's) */
    int ncols = (int)ceilf((bottom - top - 0.01f) / H);
    if (ncols < 1) ncols = 1;
    if (ncols > 1000) ncols = 1000;
    if (ncols == 1 && mb->mc_n <= 1 && dst == top && hang_col < 0 && !next) return;
    bool rtl = (mb->s->direction == 1) != (vm && mb->s->writing_mode == 4);
    float U = vm ? (float)mb->content_height : (float)mb->content_width;
    DisplayListCmd *src = (DisplayListCmd *)malloc((size_t)n0 * sizeof(DisplayListCmd));
    if (!src) return;
    memcpy(src, dl->cmds + from, (size_t)n0 * sizeof(DisplayListCmd));
    dl->count = from;
    bool wrap = mb->mc_rgap >= 0.0f && mb->mc_n > 0;
    (void)ctop;
    float pclip[4] = { (float)(mb->x + mb->s->border_left), (float)(mb->y + mb->s->border_top),
                       (float)(mb->x + mb->width - mb->s->border_right), (float)(mb->y + mb->height - mb->s->border_bottom) };
    bool disc_ = mb->s->cont_discard && !wrap && mb->mc_n > 0 && ncols > mb->mc_n;
    if (disc_) ncols = mb->mc_n;   /* (continue: discard: no columns past its count, the last cut at its end) */
    for (int c = 0; c < ncols; c++) {
        /* (a column cuts only along the block axis: what overflows it sideways stays visible) */
        float clipr[4] = { -1e9f, c == 0 && first_run ? -1e9f : top + c * H,
                           1e9f, c == ncols - 1 && last_run && !disc_ ? 1e9f : top + (c + 1) * H };
        if (vm) {
            float a = clipr[1], b = clipr[3];
            clipr[1] = -1e9f; clipr[3] = 1e9f;
            if (vm == 1) { clipr[0] = a <= -1e8f ? -1e9f : cl + a; clipr[2] = b >= 1e8f ? 1e9f : cl + b; }
            else { clipr[0] = b >= 1e8f ? -1e9f : cr - b; clipr[2] = a <= -1e8f ? 1e9f : cr - a; }
        }
        /* (cut on whole pixels, as what it cuts was painted) */
        if (!need_x) for (int q = 0; q < 4; q++) if (clipr[q] > -1e8f && clipr[q] < 1e8f) clipr[q] = roundf(clipr[q]);
        /* (right to left: the first column at the right; wrapping, rows of
         * mc_n columns, each overflowing only at the row's ends) */
        float ext = 0.0f, real_bd = top + (c + 1) * H;
        if (hang_col >= 0) {
            if (c != hang_col) continue;
            clipr[3] = 1e9f;
            if (whole_) clipr[1] = -1e9f;
        }
        for (int q = 0; q < next; q++) if (ext_col[q] == c) ext += ext_v[q];
        int row = wrap ? c / mb->mc_n : 0, col = wrap ? c % mb->mc_n : c;
        float dx = rtl ? (U - W) - col * (W + G) : col * (W + G), dy = dst - top - c * H + row * (H + mb->mc_rgap);
        if (g_css_print.on && wrap && m == ctx->tree.root_idx && row < 64) { dx += roundf(g_css_print.pdx[row]); dy = roundf(dy + roundf(g_css_print.pdy[row])); }   /* (a page's own margins; the page's move whole pixels) */
        if (vm) { float across = vm == 1 ? dy : -dy; dy = dx; dx = across; }
        if (!display_list_reserve(dl, n0 + 4)) break;
        /* (nothing of it in this column: no masks for nothing) */
        {
            bool any = false;
            for (int k = 0; k < n0 && !any; k++) {
                const DisplayListCmd *q = &src[k];
                if (q->type == DL_MASK_BEGIN || q->type == DL_MASK_END || q->type == DL_XFORM) continue;
                any = q->x < clipr[2] && q->x + q->w > clipr[0] && q->y < clipr[3] && q->y + q->h > clipr[1];
            }
            if (!any) continue;
        }
        if (need_x && xf0) {
            float mv[6], px[6];
            const float *bx = xf0;
            double pm[6];
            if (!has_x && !vm && !wrap && t_mc_flat && t_mc_box >= 0 && css_layout_box_map_col(ctx, t_mc_box, m, top, H, c, pm)) {
                for (int q = 0; q < 6; q++) px[q] = (float)pm[q];
                bx = px;
            }
            xf_moved(mv, bx, dx, dy);
            dl_put_xform(dl, mv);
        }
        int mstack[32], msp = 0;
        for (int k = 0; k < n0; k++) {
            DisplayListCmd cmd = src[k];
            if (!display_list_reserve(dl, 2)) break;
            if (cmd.type == DL_XFORM) {
                float mv[6];
                xf_moved(mv, cmd.u.xf, dx, dy);
                memcpy(cmd.u.xf, mv, sizeof mv);
                dl->cmds[dl->count++] = cmd;
                continue;
            }
            if (cmd.type == DL_MASK_BEGIN || cmd.type == DL_SHADOW) {
                /* (a shadow: the part in this column of the rectangle it is drawn over, its shape whole) */
                if (cmd.type == DL_SHADOW && !dl_clip_cmd(&cmd, clipr)) continue;
                int nm = dl_mask_moved(dl, cmd.u.mask_index, dx, dy);
                if (nm < 0) continue;
                if (cmd.type == DL_MASK_BEGIN && msp < 32) mstack[msp++] = nm;
                cmd.u.mask_index = nm;
                cmd.x += dx;
                cmd.y += dy;
                dl->cmds[dl->count++] = cmd;
                continue;
            }
            if (cmd.type == DL_MASK_END) {
                if (msp > 0) cmd.u.mask_index = mstack[--msp];
                cmd.x += dx;
                cmd.y += dy;
                dl->cmds[dl->count++] = cmd;
                continue;
            }
            if (!dl_clip_cmd(&cmd, clipr)) continue;
            if (ext > 0.0f && cmd.type == DL_RECT && cmd.y + cmd.h >= real_bd - 0.01f) cmd.h += ext;
            if (cmd.type == DL_RECT && !vm)
                for (int gh = 0; gh < t_gap_hang_n; gh++)
                    if (fabsf(t_gap_hang[gh].bnd - real_bd) < 0.6f && fabsf(cmd.y + cmd.h - real_bd) < 0.6f &&
                        fabsf(cmd.x - t_gap_hang[gh].x) < 0.6f && fabsf(cmd.w - t_gap_hang[gh].w) < 0.6f) { cmd.h += t_gap_hang[gh].ext; break; }
            cmd.x += dx;
            cmd.y += dy;
            if (cmd.type == DL_BORDER) { cmd.u.border.x += dx; cmd.u.border.y += dy; }
            /* (a fill on whole pixels, moved by a fraction: its true edges moved, on whole pixels again; an edge the strip cut is where the cut is) */
            if (cmd.type == DL_RECT && cmd.u.xf[5] == DL_SNAP_MARK && !need_x) {
                const DisplayListCmd *o = &src[k];
                float e0 = cmd.x, e1 = cmd.x + cmd.w, f0 = cmd.y, f1 = cmd.y + cmd.h;
                if (cmd.x - dx == o->x) e0 += cmd.u.xf[0];
                if (cmd.x - dx + cmd.w == o->x + o->w) e1 += cmd.u.xf[2];
                if (cmd.y - dy == o->y) f0 += cmd.u.xf[1];
                if (cmd.y - dy + cmd.h == o->y + o->h) f1 += cmd.u.xf[3];
                float x0 = roundf(e0), x1 = roundf(e1), y0 = roundf(f0), y1 = roundf(f1);
                /* (a sliver the strip cut, under half a pixel: none of it here) */
                bool cutx = cmd.x - dx != o->x || cmd.x - dx + cmd.w != o->x + o->w, cuty = cmd.y - dy != o->y || cmd.y - dy + cmd.h != o->y + o->h;
                if ((cutx && x1 <= x0) || (cuty && y1 <= y0)) continue;
                if (e1 > e0 && x1 <= x0) x1 = x0 + 1.0f;
                if (f1 > f0 && y1 <= y0) y1 = y0 + 1.0f;
                cmd.x = x0; cmd.y = y0; cmd.w = x1 - x0; cmd.h = y1 - y0;
                cmd.u.xf[0] = e0 - x0; cmd.u.xf[1] = f0 - y0; cmd.u.xf[2] = e1 - x1; cmd.u.xf[3] = f1 - y1;
                if (cmd.w <= 0.0f || cmd.h <= 0.0f) continue;
            }
            /* (overflow clipped: no overflow columns past its padding box) */
            if ((mb->s->overflow != 0 || dl_paint_contained(mb)) && ((mb->mc_n > 1 && !g_css_print.on) || (!wrap && c >= mb->mc_n)) && !dl_clip_cmd(&cmd, pclip)) continue;
            if (g_mc_clip && mb->mc_n > 1 && mb->mc_h > 0.5f && !g_css_print.on && g_mc_clip[m][0] <= g_mc_clip[m][2] &&
                (g_mc_clip[m][0] > -1e8f || g_mc_clip[m][1] > -1e8f || g_mc_clip[m][2] < 1e8f || g_mc_clip[m][3] < 1e8f) &&
                !dl_clip_cmd(&cmd, g_mc_clip[m])) continue;
            dl->cmds[dl->count++] = cmd;
        }
    }
    if (need_x) dl_put_xform(dl, xf_end);
    free(src);
}

/* (what [from, ...) painted moved by (dx, dy), masks and transforms with it) */
static void dl_shift_range(DisplayList *dl, int from, float dx, float dy)
{
    int st[32], sp = 0;
    for (int k = from; k < dl->count; k++) {
        DisplayListCmd *c = &dl->cmds[k];
        if (c->type == DL_XFORM) { float mv[6]; xf_moved(mv, c->u.xf, dx, dy); memcpy(c->u.xf, mv, sizeof mv); continue; }
        if (c->type == DL_MASK_BEGIN || c->type == DL_SHADOW) {
            int nm = dl_mask_moved(dl, c->u.mask_index, dx, dy);
            c = &dl->cmds[k];
            if (nm >= 0) {
                if (c->type == DL_MASK_BEGIN && sp < 32) st[sp++] = nm;
                c->u.mask_index = nm;
            }
        } else if (c->type == DL_MASK_END) { if (sp > 0) c->u.mask_index = st[--sp]; }
        else if (c->type == DL_BORDER) { c->u.border.x += dx; c->u.border.y += dy; }
        c->x += dx;
        c->y += dy;
    }
}

/* (what box painted, [from, ...): through the columns of the multicol
 * containers it is in, up to those around stop (-1: all)) */
static void dl_mc_chain(const LayoutContext *ctx, DisplayList *dl, int from, int box, int stop, const float *xf)
{
    /* (print: what is fixed is on every page) */
    if (g_css_print.on && ctx->tree.root_idx >= 0 && dl->count > from) {
        bool fx = false;
        for (int p = box, d = 0; p >= 0 && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) {
            const LayoutStyle *ps = ctx->boxes[p].s;
            if (ps->position == CSS_POSITION_FIXED) { fx = ps->z_index != 999999000 && ps->z_index != -999999000 && ps->z_index != -999999001; if (!fx) break; }
        }
        const LayoutBox *rb = &ctx->boxes[ctx->tree.root_idx];
        if (fx && rb->mc_n > 0 && rb->mc_used > 1) {
            dlp_touched(from);
            int n0 = dl->count - from, bal = 0;
            float step = rb->mc_h + (rb->mc_rgap > 0.0f ? rb->mc_rgap : 0.0f);
            DisplayListCmd *src = (DisplayListCmd *)malloc((size_t)n0 * sizeof(DisplayListCmd));
            if (src) {
                memcpy(src, dl->cmds + from, (size_t)n0 * sizeof(DisplayListCmd));
                for (int k = 0; k < n0; k++) { if (src[k].type == DL_MASK_BEGIN) bal++; else if (src[k].type == DL_MASK_END) bal--; }
                for (int pg = 1; pg < rb->mc_used && pg < 40 && bal == 0; pg++) {
                    int st[32], sp = 0;
                    float dy = pg * step;
                    for (int k = 0; k < n0; k++) {
                        if (!display_list_reserve(dl, 1)) break;
                        DisplayListCmd c = src[k];
                        if (c.type == DL_XFORM) { dl->cmds[dl->count++] = c; continue; }
                        if (c.type == DL_MASK_BEGIN || c.type == DL_SHADOW) {
                            int nm = dl_mask_moved(dl, c.u.mask_index, 0.0f, dy);
                            if (nm < 0) continue;
                            if (c.type == DL_MASK_BEGIN && sp < 32) st[sp++] = nm;
                            c.u.mask_index = nm;
                        } else if (c.type == DL_MASK_END) { if (sp > 0) c.u.mask_index = st[--sp]; }
                        else if (c.type == DL_BORDER) c.u.border.y += dy;
                        c.y += dy;
                        dl->cmds[dl->count++] = c;
                    }
                }
                free(src);
            }
        }
    }
    int mch = -1, mo = mc_owner(ctx, box, &mch);
    t_mc_box = box;
    for (int lv = 0; mo >= 0 && lv < 8; lv++) {
        if (stop >= 0) {
            bool inside = false;
            for (int p = mo, d = 0; p >= 0 && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) if (p == stop) { inside = true; break; }
            if (!inside) break;
        }
        /* (relative offsets inside these columns: the cut is where the boxes were, then they move) */
        float sx = 0.0f, sy = 0.0f;
        for (int p = box, d = 0; p >= 0 && p != mo && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) { sx += ctx->boxes[p].rel_dx; sy += ctx->boxes[p].rel_dy; }
        bool sh = (sx != 0.0f || sy != 0.0f) && dl->count > from;
        if (sh) dlp_touched(from);
        if (sh) dl_shift_range(dl, from, -sx, -sy);
        dl_columns_range(ctx, dl, from, mo, mch, xf);
        if (sh) dl_shift_range(dl, from, sx, sy);
        mo = mc_owner(ctx, mo, &mch);
    }
    t_gap_hang_n = 0;
}

/* ---- CSS masks ---- */

static int dl_add_mask(DisplayList *dl, const DisplayMask *m)
{
    if (dl->mask_count == dl->mask_capacity) {
        int nc = dl->mask_capacity ? dl->mask_capacity * 2 : 16;
        DisplayMask *nm = (DisplayMask *)realloc(dl->masks, (size_t)nc * sizeof(*nm));
        if (!nm) return -1;
        dl->masks = nm;
        dl->mask_capacity = nc;
    }
    dl->masks[dl->mask_count] = *m;
    return dl->mask_count++;
}

static bool dl_add_mask_cmd(DisplayList *dl, DisplayListCmdType type, int mask_index, const DisplayMask *m)
{
    if (!display_list_reserve(dl, 1)) return false;
    DisplayListCmd *cmd = &dl->cmds[dl->count++];
    memset(cmd, 0, sizeof(*cmd));
    cmd->type = type;
    cmd->x = m->x; cmd->y = m->y; cmd->w = m->w; cmd->h = m->h;
    cmd->a = 1.0f;
    cmd->u.mask_index = mask_index;
    return true;
}

/* Case-insensitive substring test over the first n bytes of s. */
static bool memmem_ci(const char *s, size_t n, const char *needle)
{
    size_t m = strlen(needle);
    for (size_t i = 0; i + m <= n; i++)
        if (strncasecmp(s + i, needle, m) == 0) return true;
    return false;
}

/* Alpha of a CSS color token (masks use only alpha). */
static float mask_color_alpha(const char *s, size_t n)
{
    while (n && isspace((unsigned char)*s)) { s++; n--; }
    if (n >= 11 && strncasecmp(s, "transparent", 11) == 0) return 0.0f;
    if (n >= 5 && strncasecmp(s, "rgba(", 5) == 0) {
        const char *last = NULL;
        for (const char *q = s; q < s + n; q++) if (*q == ',' || *q == '/') last = q;
        if (last) {
            float a = (float)atof(last + 1);
            for (const char *q = last + 1; q < s + n && *q != ')'; q++) if (*q == '%') { a /= 100.0f; break; }
            return a;
        }
        return 1.0f;
    }
    if (n >= 4 && strncasecmp(s, "rgb(", 4) == 0) {
        for (const char *q = s; q < s + n; q++) if (*q == '/') return (float)atof(q + 1);
        return 1.0f;
    }
    if (s[0] == '#') {
        size_t hl = 0;
        while (hl + 1 < n && isxdigit((unsigned char)s[hl + 1])) hl++;
        unsigned v = 0;
        if (hl == 8) { sscanf(s + 7, "%2x", &v); return (float)v / 255.0f; }
        if (hl == 4) { sscanf(s + 4, "%1x", &v); return (float)v / 15.0f; }
    }
    return 1.0f;
}

/* linear-gradient(<angle> | to <side>, <color> [<pos>], ...) into m's angle
 * and alpha stops (px positions over the gradient line of a w x h box). */
static bool parse_mask_gradient(const char *g, DisplayMask *m, float w, float h)
{
    const char *p = strchr(g, '(');
    if (!p) return false;
    p++;
    m->angle_deg = 180.0f;
    m->nstops = 0;
    float pos[DL_MASK_STOPS];
    bool has_pos[DL_MASK_STOPS];
    bool first = true;
    while (*p && *p != ')' && m->nstops < DL_MASK_STOPS) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        const char *st = p;
        int depth = 0;
        while (*p && (depth > 0 || (*p != ',' && *p != ')'))) {
            if (*p == '(') depth++;
            else if (*p == ')') depth--;
            p++;
        }
        size_t n = (size_t)(p - st);
        while (n && isspace((unsigned char)st[n - 1])) n--;
        if (!n) continue;
        if (first) {
            first = false;
            if (n > 3 && strncasecmp(st, "to ", 3) == 0) {
                bool r = memmem_ci(st, n, "right"), l = memmem_ci(st, n, "left");
                bool t = memmem_ci(st, n, "top"), b = memmem_ci(st, n, "bottom");
                float ax = r ? 1.0f : l ? -1.0f : 0.0f, ay = b ? 1.0f : t ? -1.0f : 0.0f;
                m->angle_deg = (float)(atan2(ax, -ay) * 180.0 / M_PI);
                if ((r || l) && (t || b) && w > 0 && h > 0)   /* corner: perpendicular to the diagonal */
                    m->angle_deg = (float)(atan2(ax * h, -ay * w) * 180.0 / M_PI);
                continue;
            }
            char *end = NULL;
            double v = strtod(st, &end);
            if (end && end > st && end < st + n) {
                if (strncasecmp(end, "deg", 3) == 0) { m->angle_deg = (float)v; continue; }
                if (strncasecmp(end, "turn", 4) == 0) { m->angle_deg = (float)(v * 360.0); continue; }
                if (strncasecmp(end, "rad", 3) == 0) { m->angle_deg = (float)(v * 180.0 / M_PI); continue; }
            }
        }
        /* color [position [position]]: the positions the space-separated
         * tokens outside parentheses after the color (two: the color held
         * between them, two stops) */
        const char *cuts[3];
        int ncut = 0;
        depth = 0;
        for (const char *q = st; q < st + n; q++) {
            if (*q == '(') depth++;
            else if (*q == ')') depth--;
            else if (depth == 0 && isspace((unsigned char)*q) && (q + 1 < st + n && !isspace((unsigned char)q[1])) && ncut < 3) cuts[ncut++] = q;
        }
        /* (the color: up to the first token that is a number) */
        int ci = 0;
        while (ci < ncut) {
            const char *t = cuts[ci] + 1;
            if (isdigit((unsigned char)*t) || *t == '-' || *t == '.' || *t == '+') break;
            ci++;
        }
        float a = mask_color_alpha(st, ci < ncut ? (size_t)(cuts[ci] - st) : n);
        int npos = ncut - ci;
        if (npos < 1) npos = 1;
        if (npos > 2) npos = 2;
        for (int pi = 0; pi < npos && m->nstops < DL_MASK_STOPS; pi++) {
            int k = m->nstops++;
            has_pos[k] = false;
            pos[k] = 0.0f;
            m->stop_alpha[k] = a;
            if (ci + pi < ncut) {
                const char *t0 = cuts[ci + pi] + 1, *t1 = ci + pi + 1 < ncut ? cuts[ci + pi + 1] : st + n;
                char tok[64];
                size_t tl = (size_t)(t1 - t0);
                if (tl >= sizeof(tok)) tl = sizeof(tok) - 1;
                memcpy(tok, t0, tl);
                tok[tl] = '\0';
                char *end = NULL;
                double v = strtod(tok, &end);
                if (end != tok) {
                    has_pos[k] = true;
                    double rad = m->angle_deg * M_PI / 180.0;
                    double line = fabs(w * sin(rad)) + fabs(h * cos(rad));
                    pos[k] = (float)(*end == '%' ? v / 100.0 : (line > 0 ? v / line : 0.0));
                }
            }
        }
    }
    if (m->nstops < 1) return false;
    /* Missing positions: first 0, last 1, others spread between neighbours;
     * positions never decrease. */
    if (!has_pos[0]) { pos[0] = 0.0f; has_pos[0] = true; }
    if (!has_pos[m->nstops - 1]) { pos[m->nstops - 1] = 1.0f; has_pos[m->nstops - 1] = true; }
    for (int i = 1; i < m->nstops; i++) {
        if (has_pos[i]) { if (pos[i] < pos[i - 1]) pos[i] = pos[i - 1]; continue; }
        int j = i;
        while (!has_pos[j]) j++;
        for (int k = i; k < j; k++) pos[k] = pos[i - 1] + (pos[j] - pos[i - 1]) * (float)(k - i + 1) / (float)(j - i + 1);
        i = j - 1;
    }
    memcpy(m->stop_pos, pos, sizeof(float) * (size_t)m->nstops);
    return true;
}

/* (box area k of a box: 0 border, 1 padding, 2 content, 3 margin box, from its border box) */
static void box_area_rect(const LayoutBox *box, int k, float *x, float *y, float *w, float *h)
{
    if (k == 4 && t_area_vb_on) { *x = t_area_vb[0]; *y = t_area_vb[1]; *w = t_area_vb[2]; *h = t_area_vb[3]; return; }
    double l = 0, t = 0, r = 0, b = 0;
    if (k == 3) { l = -box->margin_left; t = -box->margin_top; r = -box->margin_right; b = -box->margin_bottom; }
    if (k == 1 || k == 2) { l = box->s->border_left; t = box->s->border_top; r = box->s->border_right; b = box->s->border_bottom; }
    if (k == 2) { l += box->padding_left; t += box->padding_top; r += box->padding_right; b += box->padding_bottom; }
    *x = (float)(box->x + l); *y = (float)(box->y + t);
    *w = (float)(box->width - l - r); *h = (float)(box->height - t - b);
    if (*w < 0.0f) *w = 0.0f;
    if (*h < 0.0f) *h = 0.0f;
}

/* The mask for a box with mask-image, or false when it has none usable. */
static bool box_mask(const LayoutBox *box, DisplayMask *m)
{
    memset(m, 0, sizeof(*m));
    m->x = (float)box->x; m->y = (float)box->y;
    m->w = (float)box->width; m->h = (float)box->height;
    m->image_handle = -1;
    if (box->s->mask_kind == 2 && box->s->mask_image) {
        m->kind = 2;
        return parse_mask_gradient(box->s->mask_image, m, m->w, m->h);
    }
    if (box->s->mask_kind != 1 || !box->s->mask_image || !g_image_cache) return false;
    /* (an image that could not be had: a transparent layer, the whole box masked away) */
    const char *mi_ = box->s->mask_image;
    bool mi_scheme_ok = !strncasecmp(mi_, "http:", 5) || !strncasecmp(mi_, "https:", 6) || !strncasecmp(mi_, "data:", 5) ||
                        !strncasecmp(mi_, "file:", 5) || !strncasecmp(mi_, "blob:", 5) || !strncasecmp(mi_, "cyber", 5) || !strncasecmp(mi_, "cbfilter:", 9) ||
                        !strncasecmp(mi_, "noexif:", 7) || !strstr(mi_, "://");
    if (mi_[0] != '#' && !strstr(mi_, "#") && (!mi_scheme_ok || image_cache_status(g_image_cache, mi_) < 0)) {
        m->kind = 1;   /* (an image mask with no image: transparent, the box masked away) */
        m->image_handle = -1;
        return true;
    }
    m->kind = 1;
    m->repeat = ~box->s->mask_no_repeat & 3;
    /* (mask-origin: the box it is placed and sized in) */
    float ox = m->x, oy = m->y, ow = m->w, oh = m->h;
    box_area_rect(box, box->s->mask_origin, &ox, &oy, &ow, &oh);
    /* Size: auto = natural size (the box until the image is known). */
    float iw = ow, ih = oh;
    int nw = 0, nh = 0;
    int probe = image_cache_request(g_image_cache, box->s->mask_image, 0, 0);
    bool natural = probe >= 0 && image_cache_get_natural(g_image_cache, probe, &nw, &nh) && nw > 0 && nh > 0;
    unsigned mdims = 7u;
    float mratio = 0.0f;
    if (natural && !image_cache_intrinsic(g_image_cache, box->s->mask_image, &mdims, &mratio)) mdims = 7u;
    if (natural && (mdims & 3u) != 3u && box->s->mask_size_kind <= 2) {
        /* (no full size of its own: the area's, kept to its ratio) */
        bool hr = (mdims & 4u) && mratio > 0.0f;
        if (box->s->mask_size_kind == 0 && (mdims & 1u)) { iw = (float)nw; if (hr) ih = iw / mratio; }
        else if (box->s->mask_size_kind == 0 && (mdims & 2u)) { ih = (float)nh; if (hr) iw = ih * mratio; }
        else if (hr) {
            bool wide = ow / oh > mratio;   /* (the area wider than the image) */
            if ((box->s->mask_size_kind == 2) == wide) ih = iw / mratio; else iw = ih * mratio;
        }
    } else if (box->s->mask_size_kind == 0 && natural) { iw = (float)nw; ih = (float)nh; }
    else if ((box->s->mask_size_kind == 1 || box->s->mask_size_kind == 2) && natural) {
        float sx = ow / (float)nw, sy = oh / (float)nh;
        float s = box->s->mask_size_kind == 1 ? (sx < sy ? sx : sy) : (sx > sy ? sx : sy);
        iw = (float)nw * s; ih = (float)nh * s;
    } else if (box->s->mask_size_kind == 3) {
        iw = (float)((box->s->mask_size_pct & 1) ? box->s->mask_size_w * ow : box->s->mask_size_w);
        if (box->s->mask_size_h >= 0.0)
            ih = (float)((box->s->mask_size_pct & 2) ? box->s->mask_size_h * oh : box->s->mask_size_h);
        else
            ih = natural ? iw * (float)nh / (float)nw : iw;
    }
    if (iw < 1.0f || ih < 1.0f) return false;
    m->iw = iw; m->ih = ih;
    m->ix = ox + (float)((box->s->mask_pos_pct & 1) ? box->s->mask_pos_x * (ow - iw) : box->s->mask_pos_x) + (float)box->s->mask_pos_xpx;
    m->iy = oy + (float)((box->s->mask_pos_pct & 2) ? box->s->mask_pos_y * (oh - ih) : box->s->mask_pos_y) + (float)box->s->mask_pos_ypx;
    m->image_handle = image_cache_request(g_image_cache, box->s->mask_image, (int)ceilf(iw), (int)ceilf(ih));
    return m->image_handle >= 0;
}

/* ---- clip-path: basic shapes (CSS Masking 1 section 3.1) ----
 * inset(), rect(), xywh(), circle(), ellipse() and a reference box alone,
 * as a rounded-rectangle mask (kind 3) over the box and its subtree. */

static __thread double t_cp_vw = 800.0, t_cp_vh = 600.0;
static __thread double t_cp_ex = 0.5;      /* (the box's font's x-height, of its size) */
static __thread double t_cp_ch = 0.5;   /* (its "0"'s advance) */
static __thread double t_cp_rem = 16.0;   /* (the root's font size) */
static __thread double t_cp_zoom = 1.0;   /* (the box's zoom, while its clip-path is read: its px so many) */      /* (its "0"'s advance, of its size) */
/* (a clip-path polygon's corners past its mask's ten, from its box's corner:
 * the kind 11 masks after it carry them) */
#define CP_POLY_MAX 128
static __thread float t_cp_px[CP_POLY_MAX], t_cp_py[CP_POLY_MAX];
static __thread int t_cp_n;
static __thread int t_cp_sub;              /* (its subpaths: more than one, their joins drawn no edge) */
static __thread HtmlDocument *t_cp_doc;    /* (for url(#id)) */
static __thread bool t_cp_vb_on;           /* (SVG content: view-box its svg's viewport, t_cp_vb x y w h) */
static __thread double t_cp_vb[4];
static __thread double t_cp_fo[2];          /* (a foreignObject's x and y: user space from there, t_cp_vb_on) */
static __thread const char *t_cp_base;     /* (for url(file#id): the document's URL) */
static __thread char *t_cp_ext_url;        /* (the last external document parsed, kept) */
static __thread HtmlDocument *t_cp_ext_doc;
static __thread bool t_cp_ell;             /* (url(#id): its one shape an untransformed circle or ellipse) */

/* (a length: px, em, rem, %, vw/vh; a percentage of base; false: not one) */
static bool cp_len(const char **pp, double base, double fs, double *out)
{
    const char *p = *pp;
    while (*p == ' ' || *p == ',') p++;
    if (!strncasecmp(p, "calc(", 5)) {
        /* (calc(): lengths added and taken away) */
        const char *q = p + 5;
        double sum = 0.0;
        int sign = 1;
        for (;;) {
            while (*q == ' ') q++;
            double v;
            if (!cp_len(&q, base, fs, &v)) return false;
            sum += sign * v;
            while (*q == ' ') q++;
            if (*q == ')') { q++; break; }
            if (*q == '+') sign = 1;
            else if (*q == '-') sign = -1;
            else return false;
            q++;
        }
        *out = sum;
        *pp = q;
        return true;
    }
    char *e = NULL;
    double v = strtod(p, &e);
    if (e == p) return false;
    if (*e == '%') { v = v * base / 100.0; e++; }
    else if (!strncasecmp(e, "px", 2)) { v *= t_cp_zoom; e += 2; }
    else if (!strncasecmp(e, "rem", 3)) { v *= t_cp_rem; e += 3; }
    else if (!strncasecmp(e, "em", 2)) { v *= fs; e += 2; }
    else if (!strncasecmp(e, "ch", 2)) { v *= fs * t_cp_ch; e += 2; }
    else if (!strncasecmp(e, "ex", 2)) { v *= fs * t_cp_ex; e += 2; }
    else if (!strncasecmp(e, "vmin", 4)) { v *= fmin(t_cp_vw, t_cp_vh) / 100.0; e += 4; }
    else if (!strncasecmp(e, "vmax", 4)) { v *= fmax(t_cp_vw, t_cp_vh) / 100.0; e += 4; }
    else if (!strncasecmp(e, "vw", 2)) { v *= t_cp_vw / 100.0; e += 2; }
    else if (!strncasecmp(e, "vh", 2)) { v *= t_cp_vh / 100.0; e += 2; }
    else if (v != 0.0) return false;
    *out = v;
    *pp = e;
    return true;
}

static bool cp_word(const char **pp, const char *w)
{
    const char *p = *pp;
    while (*p == ' ' || *p == ',') p++;
    size_t n = strlen(w);
    if (strncasecmp(p, w, n) || (p[n] && (isalnum((unsigned char)p[n]) || p[n] == '-'))) return false;
    *pp = p + n;
    return true;
}

/* (a position: one or two keywords or lengths, against the box w by h) */
static void cp_position(const char *p, double w, double h, double fs, double *cx, double *cy)
{
    *cx = w / 2.0;
    *cy = h / 2.0;
    int kx = -1, ky = -1;   /* (keywords: 0 start, 1 center, 2 end) */
    bool x_given = false;
    for (int i = 0; i < 2; i++) {
        if (cp_word(&p, "left")) { kx = 0; x_given = true; }
        else if (cp_word(&p, "right")) { kx = 2; x_given = true; }
        else if (cp_word(&p, "top")) ky = 0;
        else if (cp_word(&p, "bottom")) ky = 2;
        else if (cp_word(&p, "center")) { if (!x_given && i == 0) { kx = 1; x_given = true; } else ky = 1; }
        else {
            double l;
            bool across = !x_given;
            if (!cp_len(&p, across ? w : h, fs, &l)) break;
            if (across) { *cx = l; kx = -3; x_given = true; } else { *cy = l; ky = -3; }
        }
    }
    if (kx >= 0) *cx = kx * w / 2.0;
    if (ky >= 0) *cy = ky * h / 2.0;
}

/* (an ellipse's radius on an axis: closest-side, farthest-side or a length) */
static __thread double t_cp_corner[2];   /* (the centre's distances to the closest and farthest corners) */
static bool cp_radius(const char **pp, double base, double fs, double d1, double d2, double *r)
{
    if (cp_word(pp, "closest-corner")) { *r = t_cp_corner[0]; return true; }
    if (cp_word(pp, "farthest-corner")) { *r = t_cp_corner[1]; return true; }
    if (cp_word(pp, "closest-side")) { *r = d1 < d2 ? d1 : d2; return true; }
    if (cp_word(pp, "farthest-side")) { *r = d1 > d2 ? d1 : d2; return true; }
    return cp_len(pp, base, fs, r);
}

/* (border-radius's syntax after round: one to four values, / and the vertical ones) */
static void cp_round(const char *rq, double w, double h, double fs, DisplayMask *m, double pw, double ph)
{   /* (pw, ph: what a percentage is of, the reference box; w, h the shape's, what overlapping radii scale to) */
    double hv[2][4];
    int nh[2] = { 0, 0 }, side = 0;
    const char *rq0 = rq;
    while (*rq && *rq != ')') {
        while (*rq == ' ') rq++;
        if (*rq == '/') { side = 1; rq++; continue; }
        double l;
        if (nh[side] >= 4 || !cp_len(&rq, side ? ph : pw, fs, &l)) break;
        hv[side][nh[side]++] = l;
    }
    if (nh[0] == 0) return;
    if (nh[1] == 0) {
        /* (no slash: the same values, a percentage of the height for the vertical radii) */
        for (const char *q = rq0; *q && *q != ')' && *q != '/' && nh[1] < 4;) {
            while (*q == ' ') q++;
            double l;
            if (!*q || *q == ')' || !cp_len(&q, ph, fs, &l)) break;
            hv[1][nh[1]++] = l;
        }
        if (nh[1] != nh[0]) { memcpy(hv[1], hv[0], sizeof hv[0]); nh[1] = nh[0]; }
    }
    for (int sd = 0; sd < 2; sd++) {
        int k = nh[sd];
        if (k == 1) hv[sd][1] = hv[sd][2] = hv[sd][3] = hv[sd][0];
        else if (k == 2) { hv[sd][2] = hv[sd][0]; hv[sd][3] = hv[sd][1]; }
        else if (k == 3) hv[sd][3] = hv[sd][1];
    }
    for (int c = 0; c < 4; c++) { m->rx[c] = (float)hv[0][c]; m->ry[c] = (float)hv[1][c]; }
    /* (overlapping radii scale down together) */
    float f = 1.0f;
    float sums[4] = { m->rx[0] + m->rx[1], m->ry[1] + m->ry[2], m->rx[2] + m->rx[3], m->ry[3] + m->ry[0] };
    float sides[4] = { (float)w, (float)h, (float)w, (float)h };
    for (int k = 0; k < 4; k++) if (sums[k] > sides[k] && sums[k] > 0.0f && sides[k] / sums[k] < f) f = sides[k] / sums[k];
    for (int c = 0; c < 4; c++) { m->rx[c] *= f; m->ry[c] *= f; }
}

/* (an SVG shape's clip-path circle() or ellipse() as an SVG element, of its
 * fill box, or its stroke box (the default) grown by half the stroke width) */
static bool svg_clip_shape(HtmlNode *n, const char *v, char *out, size_t cap)
{
    if (!n->tag_name) return false;
    /* (url(file#id): that file's clipPath element's text, its id ours) */
    {
        const char *p = v;
        while (*p == ' ') p++;
        if (!strncasecmp(p, "url(", 4)) {
            p += 4;
            while (*p == ' ' || *p == '"' || *p == '\'') p++;
            if (*p == '#' || !g_image_cache || !t_svg_ctx) return false;
            const char *h = strrchr(p, '#');
            if (!h || h - p >= 2000) return false;
            char u[2048], id[128];
            memcpy(u, p, (size_t)(h - p));
            u[h - p] = 0;
            size_t k = 0;
            for (const char *z = h + 1; *z && *z != ')' && *z != '"' && *z != '\'' && *z != ' ' && k + 1 < sizeof id; z++) id[k++] = *z;
            id[k] = 0;
            char *abs = dl_resolve_url(t_svg_ctx->base_url, u);
            const char *key = abs ? abs : u;
            const uint8_t *by = NULL;
            size_t nb = 0;
            if (!image_cache_bytes(g_image_cache, key, &by, &nb)) {
                image_cache_request(g_image_cache, key, 0, 0);
                free(abs);
                return false;
            }
            free(abs);
            const char *t = (const char *)by, *te = t + nb;
            char pat[160];
            snprintf(pat, sizeof pat, "id=\"%s\"", id);
            const char *at = NULL;
            for (const char *z = t; z + strlen(pat) <= te; z++) if (!memcmp(z, pat, strlen(pat))) { at = z; break; }
            if (!at) return false;
            const char *st = at;
            while (st > t && *st != '<') st--;
            if (te - st < 10 || memcmp(st, "<clipPath", 9)) return false;
            const char *en = NULL;
            for (const char *z = at; z + 11 <= te; z++) if (!memcmp(z, "</clipPath>", 11)) { en = z + 11; break; }
            if (!en) return false;
            char nid[48];
            snprintf(nid, sizeof nid, "id=\"cbclip%d\"", t_svg_clip_n);
            size_t a1 = (size_t)(at - st), a2 = (size_t)(en - (at + strlen(pat))), nl = strlen(nid);
            if (a1 + nl + a2 + 1 > cap) return false;
            memcpy(out, st, a1);
            memcpy(out + a1, nid, nl);
            memcpy(out + a1 + nl, at + strlen(pat), a2);
            out[a1 + nl + a2] = 0;
            return true;
        }
    }
    double x = 0, y = 0, w = 0, h = 0;
#define NUM(nm) (node_attribute_value(n, nm) ? strtod(node_attribute_value(n, nm), NULL) : 0.0)
    if (!strcasecmp(n->tag_name, "rect")) { x = NUM("x"); y = NUM("y"); w = NUM("width"); h = NUM("height"); }
    else if (!strcasecmp(n->tag_name, "circle")) { double r = NUM("r"); x = NUM("cx") - r; y = NUM("cy") - r; w = h = 2 * r; }
    else if (!strcasecmp(n->tag_name, "ellipse")) { double rx = NUM("rx"), ry = NUM("ry"); x = NUM("cx") - rx; y = NUM("cy") - ry; w = 2 * rx; h = 2 * ry; }
    else return false;
    if (w <= 0.0 || h <= 0.0) return false;
    const char *p = v;
    while (*p == ' ') p++;
    bool circ = !strncasecmp(p, "circle(", 7), ell = !strncasecmp(p, "ellipse(", 8);
    bool poly = t_svg_clip_rules && !strncasecmp(p, "polygon(", 8), ins = t_svg_clip_rules && !strncasecmp(p, "inset(", 6);
    if (!circ && !ell && !poly && !ins) return false;
    const char *args = p + (circ ? 7 : ell || poly ? 8 : 6), *close = strchr(args, ')');
    if (!close) return false;
    /* (the reference box: fill-box for content/padding/fill, else the stroke box) */
    const char *after = close + 1;
    bool fill = strstr(after, "fill-box") || strstr(after, "content-box") || strstr(after, "padding-box");
    if (strstr(after, "view-box")) return false;
    if (!fill) {
        const char *sk = node_attribute_value(n, "stroke");
        if (sk && strcasecmp(sk, "none")) {
            double sw = node_attribute_value(n, "stroke-width") ? NUM("stroke-width") : 1.0;
            x -= sw / 2; y -= sw / 2; w += sw; h += sw;
        }
    }
#undef NUM
    char a[128];
    size_t al = (size_t)(close - args);
    if (al >= sizeof a) return false;
    memcpy(a, args, al);
    a[al] = 0;
    if (poly) {
        /* (its points from the reference box's corner; nonzero unless evenodd) */
        const char *q = a;
        bool eo = false;
        if (cp_word(&q, "evenodd")) { eo = true; while (*q == ' ' || *q == ',') q++; }
        else if (cp_word(&q, "nonzero")) { while (*q == ' ' || *q == ',') q++; }
        size_t o = (size_t)snprintf(out, cap, "<polygon fill-rule=\"%s\" points=\"", eo ? "evenodd" : "nonzero");
        int k = 0;
        for (;;) {
            double px_, py_;
            while (*q == ' ' || *q == ',') q++;
            if (!*q) break;
            if (!cp_len(&q, w, 16.0, &px_)) return false;
            while (*q == ' ') q++;
            if (!cp_len(&q, h, 16.0, &py_)) return false;
            if (o + 64 >= cap) return false;
            o += (size_t)snprintf(out + o, cap - o, "%s%.4f,%.4f", k ? " " : "", x + px_, y + py_);
            k++;
        }
        if (k < 3 || o + 4 >= cap) return false;
        snprintf(out + o, cap - o, "\"/>");
        return true;
    }
    if (ins) {
        /* (one to four insets as margins go; a round part left square) */
        char *rd = strstr(a, "round");
        if (rd) *rd = 0;
        const char *q = a;
        double v[4];
        int k = 0;
        while (k < 4) {
            while (*q == ' ') q++;
            if (!*q) break;
            if (!cp_len(&q, (k & 1) ? w : h, 16.0, &v[k])) return false;
            k++;
        }
        if (!k) return false;
        if (k == 1) v[1] = v[0];
        if (k <= 2) v[2] = v[0];
        if (k <= 3) v[3] = v[1];
        double iw = w - v[1] - v[3], ih = h - v[0] - v[2];
        if (iw < 0.0) iw = 0.0;
        if (ih < 0.0) ih = 0.0;
        snprintf(out, cap, "<rect x=\"%.4f\" y=\"%.4f\" width=\"%.4f\" height=\"%.4f\"/>", x + v[3], y + v[0], iw, ih);
        return true;
    }
    char *at = strstr(a, "at ");
    double cx = w / 2, cy = h / 2;
    if (at) { cp_position(at + 3, w, h, 16.0, &cx, &cy); *at = 0; }
    double dx1 = cx, dx2 = w - cx, dy1 = cy, dy2 = h - cy;
    const char *q = a;
    {
        double c0 = 1e30, c1 = 0.0;
        double xs[2] = { dx1, dx2 }, ys[2] = { dy1, dy2 };
        for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) { double d = sqrt(xs[i] * xs[i] + ys[j] * ys[j]); if (d < c0) c0 = d; if (d > c1) c1 = d; }
        t_cp_corner[0] = c0; t_cp_corner[1] = c1;
    }
    if (circ) {
        double r = fmin(fmin(dx1, dx2), fmin(dy1, dy2));
        double diag = sqrt((w * w + h * h) / 2.0);
        if (cp_word(&q, "farthest-side")) r = fmax(fmax(dx1, dx2), fmax(dy1, dy2));
        else if (cp_word(&q, "closest-corner")) r = t_cp_corner[0];
        else if (cp_word(&q, "farthest-corner")) r = t_cp_corner[1];
        else if (!cp_word(&q, "closest-side")) { double rr; if (cp_len(&q, diag, 16.0, &rr)) r = rr; }
        snprintf(out, cap, "<circle cx=\"%.4f\" cy=\"%.4f\" r=\"%.4f\"/>", x + cx, y + cy, r);
    } else {
        double rx = fmin(dx1, dx2), ry = fmin(dy1, dy2);
        if (!cp_radius(&q, w, 16.0, dx1, dx2, &rx)) rx = fmin(dx1, dx2);
        if (!cp_radius(&q, h, 16.0, dy1, dy2, &ry)) ry = fmin(dy1, dy2);
        snprintf(out, cap, "<ellipse cx=\"%.4f\" cy=\"%.4f\" rx=\"%.4f\" ry=\"%.4f\"/>", x + cx, y + cy, rx, ry);
    }
    return true;
}

/* (path()'s data as a polygon from (bx, by): curves in short lines, a closed
 * subpath back to its start; its corners' count, -1 for too many or bad data) */
static int cp_path_points(const char *q, double bx, double by, double *px, double *py, int max)
{
    int n = 0;
    double cx = 0, cy = 0, sx = 0, sy = 0, lcx = 0, lcy = 0;   /* (current, subpath start, last control point) */
    char cmd = 0, prev = 0;
#define CP_PT(X, Y) do { if (n >= max) return -1; px[n] = bx + (X); py[n] = by + (Y); n++; } while (0)
    for (;;) {
        while (*q == ' ' || *q == ',' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (!*q || *q == '"' || *q == '\'') break;
        if (isalpha((unsigned char)*q)) cmd = *q++;
        else if (!cmd) return -1;
        char C = (char)toupper((unsigned char)cmd);
        bool rel = cmd != C;
        int need = C == 'Z' ? 0 : C == 'H' || C == 'V' ? 1 : C == 'M' || C == 'L' || C == 'T' ? 2 : C == 'S' || C == 'Q' ? 4 : C == 'C' ? 6 : C == 'A' ? 7 : -1;
        if (need < 0) return -1;
        double a[7];
        for (int i = 0; i < need; i++) {
            while (*q == ' ' || *q == ',' || *q == '\t' || *q == '\n' || *q == '\r') q++;
            char *e = NULL;
            a[i] = strtod(q, &e);
            if (e == q) return -1;
            q = e;
        }
        double ox = rel ? cx : 0, oy = rel ? cy : 0;
        if (C == 'Z') {
            if (n > 0 && (px[n - 1] != bx + sx || py[n - 1] != by + sy)) CP_PT(sx, sy);
            cx = sx; cy = sy;
            cmd = 0;
        } else if (C == 'M') {
            /* (the last subpath back to its start first, so the joins cancel) */
            if (n > 0 && (px[n - 1] != bx + sx || py[n - 1] != by + sy)) CP_PT(sx, sy);
            /* (and to the first one's start: joins all to it, there and back) */
            if (n > 0 && (px[n - 1] != px[0] || py[n - 1] != py[0])) CP_PT(px[0] - bx, py[0] - by);
            cx = a[0] + ox; cy = a[1] + oy; sx = cx; sy = cy;
            CP_PT(cx, cy);
            t_cp_sub++;
            cmd = rel ? 'l' : 'L';   /* (pairs after a move: lines) */
        } else if (C == 'L' || C == 'H' || C == 'V') {
            if (C == 'L') { cx = a[0] + ox; cy = a[1] + oy; }
            else if (C == 'H') cx = a[0] + ox;
            else cy = a[0] + oy;
            CP_PT(cx, cy);
        } else if (C == 'A') {
            /* (an elliptical arc, SVG 2 B.2.4: its centre, then short lines) */
            double x2 = a[5] + ox, y2 = a[6] + oy, rx = fabs(a[0]), ry = fabs(a[1]);
            double phi = a[2] * 3.14159265358979 / 180.0, cph = cos(phi), sph = sin(phi);
            bool fa = a[3] != 0.0, fsw = a[4] != 0.0;
            if (rx <= 0.0 || ry <= 0.0 || (x2 == cx && y2 == cy)) { cx = x2; cy = y2; CP_PT(cx, cy); prev = C; continue; }
            double dx = (cx - x2) / 2.0, dy = (cy - y2) / 2.0;
            double x1p = cph * dx + sph * dy, y1p = -sph * dx + cph * dy;
            double lam = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry);
            if (lam > 1.0) { rx *= sqrt(lam); ry *= sqrt(lam); }
            double num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
            double den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
            double co = den > 0.0 && num > 0.0 ? sqrt(num / den) : 0.0;
            if (fa == fsw) co = -co;
            double cxp = co * rx * y1p / ry, cyp = -co * ry * x1p / rx;
            double ccx = cph * cxp - sph * cyp + (cx + x2) / 2.0, ccy = sph * cxp + cph * cyp + (cy + y2) / 2.0;
            double t1 = atan2((y1p - cyp) / ry, (x1p - cxp) / rx);
            double t2 = atan2((-y1p - cyp) / ry, (-x1p - cxp) / rx);
            double dt = t2 - t1;
            if (fsw && dt < 0.0) dt += 2.0 * 3.14159265358979;
            if (!fsw && dt > 0.0) dt -= 2.0 * 3.14159265358979;
            int segs = (int)ceil(fabs(dt) / (3.14159265358979 / 12.0));
            if (segs < 2) segs = 2;
            for (int k = 1; k <= segs; k++) {
                double t = t1 + dt * k / segs;
                double X = k == segs ? x2 : ccx + rx * cos(t) * cph - ry * sin(t) * sph;
                double Y = k == segs ? y2 : ccy + rx * cos(t) * sph + ry * sin(t) * cph;
                CP_PT(X, Y);
            }
            cx = x2; cy = y2;
        } else {
            double x1, y1, x2, y2, x, y;
            bool cubic = C == 'C' || C == 'S';
            if (C == 'C') { x1 = a[0] + ox; y1 = a[1] + oy; x2 = a[2] + ox; y2 = a[3] + oy; x = a[4] + ox; y = a[5] + oy; }
            else if (C == 'S') {
                bool after = prev == 'C' || prev == 'S';
                x1 = after ? 2 * cx - lcx : cx; y1 = after ? 2 * cy - lcy : cy;
                x2 = a[0] + ox; y2 = a[1] + oy; x = a[2] + ox; y = a[3] + oy;
            } else if (C == 'Q') { x1 = a[0] + ox; y1 = a[1] + oy; x2 = x1; y2 = y1; x = a[2] + ox; y = a[3] + oy; }
            else {
                bool after = prev == 'Q' || prev == 'T';
                x1 = after ? 2 * cx - lcx : cx; y1 = after ? 2 * cy - lcy : cy; x2 = x1; y2 = y1;
                x = a[0] + ox; y = a[1] + oy;
            }
            const int segs = 8;
            for (int k = 1; k <= segs; k++) {
                double t = (double)k / segs, u = 1 - t, X, Y;
                if (cubic) {
                    X = u * u * u * cx + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x;
                    Y = u * u * u * cy + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y;
                } else {
                    X = u * u * cx + 2 * u * t * x1 + t * t * x;
                    Y = u * u * cy + 2 * u * t * y1 + t * t * y;
                }
                CP_PT(X, Y);
            }
            lcx = cubic ? x2 : x1; lcy = cubic ? y2 : y1;
            cx = x; cy = y;
        }
        prev = C;
    }
    if (n > 0 && (px[n - 1] != bx + sx || py[n - 1] != by + sy)) CP_PT(sx, sy);
#undef CP_PT
    return n;
}

/* (a position starting with a keyword, up to a comma, ")", " with" or " of":
 * false when it doesn't start with one) */
static bool cp_kw_pos(const char **pp, double w, double h, double fs, double *x, double *y)
{
    const char *q = *pp;
    while (*q == ' ') q++;
    if (!isalpha((unsigned char)*q)) return false;
    {
        /* (calc() and the like are lengths) */
        const char *e = q;
        while (isalnum((unsigned char)*e) || *e == '-') e++;
        if (*e == '(') return false;
    }
    char ps[96];
    size_t k = 0;
    while (*q && *q != ',' && *q != ')' && strncasecmp(q, " with", 5) && strncasecmp(q, " of ", 4) && k + 1 < sizeof ps) ps[k++] = *q++;
    ps[k] = 0;
    cp_position(ps, w, h, fs, x, y);
    *pp = q;
    return true;
}

/* (shape()'s commands as SVG path data, absolute, into out: false when it
 * can't) */
bool cp_shape_path(const char *q, double w, double h, double fs, char *out, size_t cap, bool *evenodd)
{
    size_t o = 0;
    double cx = 0, cy = 0, sx = 0, sy = 0;
#define SP(...) do { int r_ = snprintf(out + o, cap - o, __VA_ARGS__); if (r_ < 0 || (size_t)r_ >= cap - o) return false; o += (size_t)r_; } while (0)
    while (*q == ' ') q++;
    if (cp_word(&q, "evenodd")) *evenodd = true;
    else cp_word(&q, "nonzero");
    if (!cp_word(&q, "from")) return false;
    /* (the start: a position up to the comma) */
    char pos[96];
    size_t k = 0;
    while (*q == ' ') q++;
    for (int d_ = 0; *q && ((*q != ',' && *q != ')') || d_ > 0) && k + 1 < sizeof pos;) {   /* (a calc's parentheses its own) */
        if (*q == '(') d_++;
        else if (*q == ')') d_--;
        pos[k++] = *q++;
    }
    pos[k] = 0;
    cp_position(pos, w, h, fs, &cx, &cy);
    sx = cx; sy = cy;
    SP("M %.4f %.4f ", cx, cy);
    for (;;) {
        while (*q == ' ' || *q == ',') q++;
        if (!*q || *q == ')') break;
        bool by;
        double x, y;
        /* (a coordinate pair after to or by: by from the current point) */
#define PAIR(X, Y, REL) do { if (!(REL) && cp_kw_pos(&q, w, h, fs, &(X), &(Y))) break; double a_, b_; if (!cp_len(&q, w, fs, &a_) || !cp_len(&q, h, fs, &b_)) return false; X = (REL) ? cx + a_ : a_; Y = (REL) ? cy + b_ : b_; } while (0)
#define TOBY() do { if (cp_word(&q, "to")) by = false; else if (cp_word(&q, "by")) by = true; else return false; } while (0)
        if (cp_word(&q, "close")) { SP("Z "); cx = sx; cy = sy; continue; }
        if (cp_word(&q, "move")) { TOBY(); PAIR(x, y, by); SP("M %.4f %.4f ", x, y); cx = sx = x; cy = sy = y; continue; }
        if (cp_word(&q, "line")) { TOBY(); PAIR(x, y, by); SP("L %.4f %.4f ", x, y); cx = x; cy = y; continue; }
        if (cp_word(&q, "hline") || cp_word(&q, "vline")) {
            bool hz = q[-5] == 'h' || q[-5] == 'H';
            TOBY();
            double v;
            if (!by && (cp_word(&q, "left") || cp_word(&q, "top") || cp_word(&q, "x-start") || cp_word(&q, "y-start"))) v = 0.0;
            else if (!by && cp_word(&q, "center")) v = (hz ? w : h) / 2.0;
            else if (!by && (cp_word(&q, "right") || cp_word(&q, "bottom") || cp_word(&q, "x-end") || cp_word(&q, "y-end"))) v = hz ? w : h;
            else if (!cp_len(&q, hz ? w : h, fs, &v)) return false;
            if (hz) cx = by ? cx + v : v; else cy = by ? cy + v : v;
            SP("L %.4f %.4f ", cx, cy);
            continue;
        }
        bool curve = cp_word(&q, "curve"), smooth = !curve && cp_word(&q, "smooth");
        if (curve || smooth) {
            TOBY();
            if (!by && isalpha((unsigned char)(*q == ' ' ? q[1] : *q))) {
                /* (to a position given by keywords) */
                char ps[96];
                size_t k3 = 0;
                while (*q == ' ') q++;
                while (*q && *q != ',' && *q != ')' && strncasecmp(q, " with", 5) && k3 + 1 < sizeof ps) ps[k3++] = *q++;
                ps[k3] = 0;
                cp_position(ps, w, h, fs, &x, &y);
            } else
            PAIR(x, y, by);
            double c[4];
            int nc = 0;
            if (cp_word(&q, "with")) {
                for (;;) {
                    /* (a control point up to its / or comma: a position (to), or a pair from
                     * the start (by), or a pair from start, end or origin) */
                    char cpt[96];
                    size_t k2 = 0;
                    while (*q == ' ') q++;
                    while (*q && *q != '/' && *q != ',' && *q != ')' && k2 + 1 < sizeof cpt) cpt[k2++] = *q++;
                    cpt[k2] = 0;
                    while (k2 && cpt[k2 - 1] == ' ') cpt[--k2] = 0;
                    char *fr = strstr(cpt, " from ");
                    double a_ = 0.0, b_ = 0.0;
                    if (fr) {
                        *fr = 0;
                        const char *qq = cpt;
                        if (!cp_len(&qq, w, fs, &a_) || !cp_len(&qq, h, fs, &b_)) return false;
                        const char *wh = fr + 6;
                        while (*wh == ' ') wh++;
                        double ox = 0.0, oy = 0.0;
                        if (!strncasecmp(wh, "start", 5)) { ox = cx; oy = cy; }
                        else if (!strncasecmp(wh, "end", 3)) { ox = x; oy = y; }
                        c[2 * nc] = ox + a_; c[2 * nc + 1] = oy + b_;
                    } else if (!by) {
                        bool kw = false;
                        for (const char *z = cpt; *z; z++)
                            if (isalpha((unsigned char)*z) && (z == cpt || z[-1] == ' ')) kw = true;
                        if (kw) {
                            cp_position(cpt, w, h, fs, &a_, &b_);
                        } else {
                            const char *qq = cpt;
                            if (!cp_len(&qq, w, fs, &a_) || !cp_len(&qq, h, fs, &b_)) return false;
                        }
                        c[2 * nc] = a_; c[2 * nc + 1] = b_;
                    } else {
                        const char *qq = cpt;
                        if (!cp_len(&qq, w, fs, &a_) || !cp_len(&qq, h, fs, &b_)) return false;
                        c[2 * nc] = cx + a_; c[2 * nc + 1] = cy + b_;
                    }
                    nc++;
                    while (*q == ' ') q++;
                    if (nc < 2 && *q == '/') { q++; continue; }
                    break;
                }
            }
            if (curve && nc == 1) SP("Q %.4f %.4f %.4f %.4f ", c[0], c[1], x, y);
            else if (curve && nc == 2) SP("C %.4f %.4f %.4f %.4f %.4f %.4f ", c[0], c[1], c[2], c[3], x, y);
            else if (smooth && nc == 0) SP("T %.4f %.4f ", x, y);
            else if (smooth && nc == 1) SP("S %.4f %.4f %.4f %.4f ", c[0], c[1], x, y);
            else return false;
            cx = x; cy = y;
            continue;
        }
        if (cp_word(&q, "arc")) {
            TOBY();
            PAIR(x, y, by);
            if (!cp_word(&q, "of")) return false;
            double rx, ry;
            const char *q0 = q;
            if (!cp_len(&q, w, fs, &rx)) return false;
            const char *q2 = q;
            if (!cp_len(&q2, h, fs, &ry)) {
                /* (one radius: a percentage of the diagonal, normalized) */
                const char *q3 = q0;
                if (cp_len(&q3, sqrt((w * w + h * h) / 2.0), fs, &rx)) q = q3;
                ry = rx;
            } else q = q2;
            bool cw = false, large = false;
            double rot = 0.0;
            for (;;) {
                if (cp_word(&q, "cw")) cw = true;
                else if (cp_word(&q, "ccw")) cw = false;
                else if (cp_word(&q, "large")) large = true;
                else if (cp_word(&q, "small")) large = false;
                else if (cp_word(&q, "rotate")) {
                    while (*q == ' ') q++;
                    char *e = NULL;
                    rot = strtod(q, &e);
                    if (e == q) return false;
                    q = e;
                    if (!strncasecmp(q, "deg", 3)) q += 3;
                    else if (!strncasecmp(q, "turn", 4)) { rot *= 360.0; q += 4; }
                    else if (!strncasecmp(q, "rad", 3)) { rot *= 180.0 / 3.14159265358979; q += 3; }
                } else break;
            }
            SP("A %.4f %.4f %.4f %d %d %.4f %.4f ", rx, ry, rot, large ? 1 : 0, cw ? 1 : 0, x, y);
            cx = x; cy = y;
            continue;
        }
        return false;
#undef PAIR
#undef TOBY
    }
#undef SP
    return true;
}

/* (a number attribute of an SVG shape, a fraction of base when a percentage) */
static double cp_svg_num(HtmlNode *n, const char *name, double base)
{
    const char *v = node_attribute_value(n, name);
    if (!v) return 0.0;
    char *e = NULL;
    double d = strtod(v, &e);
    if (e && *e == '%') d = d * base / 100.0;
    return d;
}

/* (an SVG element's transform, its attribute or its style's, as the affine
 * m (a b c d e f); false for none) */
static bool cp_svg_xform(HtmlNode *n, double m[6])
{
    const char *v = node_attribute_value(n, "transform");
    const char *st = node_attribute_value(n, "style");
    const char *sv = st ? strstr(st, "transform") : NULL;
    if (sv) {
        sv += 9;
        while (*sv == ' ') sv++;
        if (*sv == ':') v = sv + 1;
    }
    m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = 0; m[5] = 0;
    if (!v) return false;
    bool any = false;
    for (const char *p = v; *p && *p != ';';) {
        while (*p == ' ' || *p == ',') p++;
        char fn[16];
        int k = 0;
        while (isalpha((unsigned char)*p) && k < 15) fn[k++] = (char)tolower((unsigned char)*p++);
        fn[k] = 0;
        while (*p == ' ') p++;
        if (!k || *p != '(') break;
        p++;
        double a[6] = { 0, 0, 0, 0, 0, 0 };
        int na = 0;
        while (*p && *p != ')') {
            while (*p == ' ' || *p == ',') p++;
            if (*p == ')') break;
            char *e = NULL;
            double d = strtod(p, &e);
            if (e == p) return any;
            p = e;
            if (!strncasecmp(p, "deg", 3)) p += 3;
            else if (!strncasecmp(p, "px", 2)) p += 2;
            if (na < 6) a[na++] = d;
        }
        if (*p == ')') p++;
        double f[6] = { 1, 0, 0, 1, 0, 0 };
        double r = 3.14159265358979 / 180.0;
        if (!strcmp(fn, "matrix") && na == 6) memcpy(f, a, sizeof f);
        else if (!strcmp(fn, "translate")) { f[4] = a[0]; f[5] = na > 1 ? a[1] : 0.0; }
        else if (!strcmp(fn, "scale")) { f[0] = a[0]; f[3] = na > 1 ? a[1] : a[0]; }
        else if (!strcmp(fn, "rotate")) {
            double c = cos(a[0] * r), s = sin(a[0] * r);
            f[0] = c; f[1] = s; f[2] = -s; f[3] = c;
            if (na == 3) { f[4] = a[1] - c * a[1] + s * a[2]; f[5] = a[2] - s * a[1] - c * a[2]; }
        } else if (!strcmp(fn, "skewx")) f[2] = tan(a[0] * r);
        else if (!strcmp(fn, "skewy")) f[1] = tan(a[0] * r);
        else return any;
        /* (m then f: m times f) */
        double o[6] = { m[0] * f[0] + m[2] * f[1], m[1] * f[0] + m[3] * f[1], m[0] * f[2] + m[2] * f[3],
                        m[1] * f[2] + m[3] * f[3], m[0] * f[4] + m[2] * f[5] + m[4], m[1] * f[4] + m[3] * f[5] + m[5] };
        memcpy(m, o, sizeof o);
        any = true;
    }
    return any;
}

/* (clip-path: url(#id) of an SVG <clipPath>: its shapes as one polygon from
 * (bx, by), its units the box's size for objectBoundingBox; -1 when none) */
static int cp_url_points(const char *args, double bx, double by, double bw, double bh, double *px, double *py, int max,
                         bool *evenodd)
{
    if (!t_cp_doc) return -1;
    const char *q = args;
    while (*q == ' ' || *q == '"' || *q == '\'') q++;
    HtmlDocument *doc = t_cp_doc;
    if (*q != '#') {
        /* (another document's: fetched as an image is, then parsed) */
        const char *h = q;
        while (*h && *h != '#' && *h != ')' && *h != '"' && *h != '\'') h++;
        if (*h != '#' || h == q || h - q >= 2000 || !g_image_cache) return -1;
        char u[2048];
        memcpy(u, q, (size_t)(h - q));
        u[h - q] = 0;
        char *abs = dl_resolve_url(t_cp_base, u);
        const char *key = abs ? abs : u;
        if (!t_cp_ext_url || strcmp(t_cp_ext_url, key)) {
            const uint8_t *by = NULL;
            size_t nb = 0;
            if (!image_cache_bytes(g_image_cache, key, &by, &nb)) {
                image_cache_request(g_image_cache, key, 0, 0);
                /* (in flight: an empty path; failed: none) */
                int st_ = image_cache_status(g_image_cache, key);
                free(abs);
                return st_ == 0 ? -2 : -1;
            }
            if (t_cp_ext_doc) html_document_free(t_cp_ext_doc);
            free(t_cp_ext_url);
            t_cp_ext_doc = html_parse((const char *)by, nb);
            t_cp_ext_url = strdup(key);
        }
        free(abs);
        if (!t_cp_ext_doc) return -1;
        doc = t_cp_ext_doc;
        q = h;
    }
    if (*q != '#') return -1;
    q++;
    char id[128];
    size_t k = 0;
    while (*q && *q != ')' && *q != '"' && *q != '\'' && *q != ' ' && k + 1 < sizeof id) id[k++] = *q++;
    id[k] = 0;
    HtmlNode *cp = html_document_get_element_by_id(doc, id);
    if (!cp || !cp->tag_name || strcasecmp(cp->tag_name, "clipPath")) return -1;
    const char *units = node_attribute_value(cp, "clipPathUnits");
    bool obb = units && !strcmp(units, "objectBoundingBox");
    double sx = obb ? bw : 1.0, sy = obb ? bh : 1.0;
    int n = 0, shapes = 0, ells = 0;
    bool xf_any = false;
    t_cp_sub = 0;
    t_cp_ell = false;
    for (HtmlNode *c = html_node_first_child(doc, cp); c; c = html_node_next_sibling(doc, c)) {
        if (c->type != HTML_NODE_ELEMENT || !c->tag_name) continue;
        const char *tg = c->tag_name;
        int n0 = n;
        if (!shapes) {
            const char *cr = node_attribute_value(c, "clip-rule");
            *evenodd = cr && !strcmp(cr, "evenodd");
        }
        if (!strcasecmp(tg, "path")) {
            const char *d = node_attribute_value(c, "d");
            if (!d) continue;
            int sub0 = t_cp_sub;
            int m = cp_path_points(d, 0.0, 0.0, px + n, py + n, max - n);
            if (m < 0) return -1;
            n += m;
            shapes += t_cp_sub - sub0;
        } else if (!strcasecmp(tg, "rect")) {
            /* (percentages: of the box in user space, of 1 for the bounding box) */
            double x = cp_svg_num(c, "x", obb ? 1.0 : bw), y = cp_svg_num(c, "y", obb ? 1.0 : bh);
            double w = cp_svg_num(c, "width", obb ? 1.0 : bw), h = cp_svg_num(c, "height", obb ? 1.0 : bh);
            if (w <= 0.0 || h <= 0.0 || n + 5 > max) continue;
            double X[5] = { x, x + w, x + w, x, x }, Y[5] = { y, y, y + h, y + h, y };
            for (int i = 0; i < 5; i++) { px[n] = X[i]; py[n] = Y[i]; n++; }
            shapes++;
        } else if (!strcasecmp(tg, "circle") || !strcasecmp(tg, "ellipse")) {
            bool circ = tg[0] == 'c' || tg[0] == 'C';
            double dg = obb ? 1.0 : sqrt((bw * bw + bh * bh) / 2.0);
            double cx = cp_svg_num(c, "cx", obb ? 1.0 : bw), cy = cp_svg_num(c, "cy", obb ? 1.0 : bh);
            double rx = cp_svg_num(c, circ ? "r" : "rx", circ ? dg : obb ? 1.0 : bw), ry = circ ? rx : cp_svg_num(c, "ry", obb ? 1.0 : bh);
            const int segs = 40;
            if (rx <= 0.0 || ry <= 0.0 || n + segs + 1 > max) continue;
            for (int i = 0; i <= segs; i++) {
                double t = 2.0 * 3.14159265358979 * i / segs;
                px[n] = cx + rx * cos(t); py[n] = cy + ry * sin(t); n++;
            }
            shapes++;
            ells++;
        } else if (!strcasecmp(tg, "polygon")) {
            const char *pts = node_attribute_value(c, "points");
            if (!pts) continue;
            int s0 = n;
            for (const char *p = pts;;) {
                while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t') p++;
                char *e1 = NULL, *e2 = NULL;
                double x = strtod(p, &e1);
                if (e1 == p) break;
                p = e1;
                while (*p == ' ' || *p == ',') p++;
                double y = strtod(p, &e2);
                if (e2 == p) break;
                p = e2;
                if (n + 1 >= max) return -1;
                px[n] = x; py[n] = y; n++;
            }
            if (n - s0 < 3) { n = s0; continue; }
            px[n] = px[s0]; py[n] = py[s0]; n++;
            shapes++;
        } else if (!strcasecmp(tg, "text")) {
            /* (in Ahem: each glyph its em square, 0.8em above the baseline; a space nothing) */
            const char *ff = node_attribute_value(c, "font-family");
            if (!ff) ff = node_attribute_value(cp, "font-family");
            const char *st = node_attribute_value(c, "style");
            bool ahem = (ff && strcasestr_dl(ff, "ahem")) || (st && strcasestr_dl(st, "ahem"));
            if (!ahem || obb) continue;
            const char *fz = node_attribute_value(c, "font-size");
            double fsz = fz ? strtod(fz, NULL) : 16.0;
            double x = cp_svg_num(c, "x", bw), y = cp_svg_num(c, "y", bh);
            if (fsz <= 0.0) continue;
            int run = 0;
            bool seen_ = false, prevsp_ = true;   /* (white space collapsed, none leading) */
            double pen = x;
            for (HtmlNode *tn = html_node_first_child(doc, c);; tn = tn ? html_node_next_sibling(doc, tn) : NULL) {
                const char *t = tn && tn->type == HTML_NODE_TEXT && tn->text_content ? tn->text_content : "";
                bool end = !tn;
                if (tn && tn->type != HTML_NODE_TEXT) return -1;   /* (tspans: not here) */
                for (const unsigned char *u = (const unsigned char *)t;; u++) {
                    bool sp = !*u || *u == ' ' || *u == '\n' || *u == '\t';
                    if (sp && run > 0) {
                        if (n + 6 > max) return -1;
                        double X[5] = { pen, pen + run * fsz, pen + run * fsz, pen, pen }, Y[5] = { y - 0.8 * fsz, y - 0.8 * fsz, y + 0.2 * fsz, y + 0.2 * fsz, y - 0.8 * fsz };
                        if (shapes) { px[n] = px[0]; py[n] = py[0]; n++; }
                        for (int i = 0; i < 5; i++) { px[n] = X[i]; py[n] = Y[i]; n++; }
                        shapes++;
                        pen += run * fsz;
                        run = 0;
                    }
                    if (!*u) break;
                    if (sp) { if (seen_ && !prevsp_) pen += fsz; prevsp_ = true; }
                    else { if ((*u & 0xC0) != 0x80) run++; seen_ = true; prevsp_ = false; }
                }
                if (end) break;
            }
        }
        /* (the shape's own transform) */
        double cm[6];
        if (n > n0 && cp_svg_xform(c, cm) && (xf_any = true))
            for (int i = n0; i < n; i++) {
                double X = px[i], Y = py[i];
                px[i] = cm[0] * X + cm[2] * Y + cm[4]; py[i] = cm[1] * X + cm[3] * Y + cm[5];
            }
        /* (back to the first shape's start: the joins there and back) */
        if (n0 > 0 && n > n0 && n < max && (px[n - 1] != px[0] || py[n - 1] != py[0])) { px[n] = px[0]; py[n] = py[0]; n++; }
    }
    if (n < 3) return n;
    if (!obb && t_cp_vb_on) for (int i = 0; i < n; i++) { px[i] -= t_cp_fo[0]; py[i] -= t_cp_fo[1]; }
    double pm[6];
    t_cp_ell = shapes == 1 && ells == 1 && !xf_any;
    if (cp_svg_xform(cp, pm) && !(t_cp_ell = false))
        for (int i = 0; i < n; i++) {
            double X = px[i], Y = py[i];
            px[i] = pm[0] * X + pm[2] * Y + pm[4]; py[i] = pm[1] * X + pm[3] * Y + pm[5];
        }
    for (int i = 0; i < n; i++) { px[i] = bx + px[i] * sx; py[i] = by + py[i] * sy; }
    t_cp_sub = shapes;
    return n;
}

static __thread bool t_cp_rect_swap;   /* (border-shape: a rect() the wrong way round as the right way) */
/* The box's clip-path as a mask; false: none it can draw. */
static bool box_clip_mask_in(const LayoutBox *box, DisplayMask *m);
static bool box_clip_mask(const LayoutBox *box, DisplayMask *m)
{
    double z0 = t_cp_zoom;
    t_cp_zoom = box->s->zoom > 0.0f ? box->s->zoom : 1.0;
    bool ok = box_clip_mask_in(box, m);
    t_cp_zoom = z0;
    return ok;
}
static bool box_clip_mask_in(const LayoutBox *box, DisplayMask *m)
{
    const char *v = box->s->clip_path;
    if (!v) return false;
    double fs = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
    const LayoutStyle *s = box->s;
    t_cp_ex = 0.5;
    if (strstr(v, "ex") && s->font_family && s->font_family[0]) {
        TextShaper *xf = font_registry_slot(font_registry_resolve_first(s->font_family, s->font_weight, s->font_italic != 0,
                                                                        s->font_is_oblique != 0, s->font_oblique_deg, s->font_stretch));
        if (xf && text_shaper_x_height(xf) > 0.0f) t_cp_ex = text_shaper_x_height(xf);
    }
    int ref = 1;   /* (the reference box: 0 margin, 1 border, 2 padding, 3 content) */
    char fn[16] = "";
    const char *args = NULL;
    const char *p = v;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (cp_word(&p, "margin-box")) ref = 0;
        else if (cp_word(&p, "view-box")) ref = t_cp_vb_on ? 4 : 1;
        else if (cp_word(&p, "border-box") || cp_word(&p, "stroke-box")) ref = 1;
        else if (cp_word(&p, "padding-box")) ref = 2;
        else if (cp_word(&p, "content-box") || cp_word(&p, "fill-box")) ref = 3;
        else {
            const char *q = p;
            size_t n = 0;
            while (*q && *q != '(' && *q != ' ' && n < sizeof fn - 1) fn[n++] = (char)tolower((unsigned char)*q++);
            fn[n] = 0;
            if (*q != '(') return false;
            args = q + 1;
            int d = 1;
            q++;
            while (*q && d > 0) { if (*q == '(') d++; else if (*q == ')') d--; q++; }
            p = q;
        }
    }
    if (fn[0] && strcmp(fn, "inset") && strcmp(fn, "rect") && strcmp(fn, "xywh") && strcmp(fn, "circle") && strcmp(fn, "ellipse") &&
        strcmp(fn, "polygon") && strcmp(fn, "path") && strcmp(fn, "url") && strcmp(fn, "shape"))
        return false;
    double ins[4] = { 0, 0, 0, 0 };   /* (the reference box's edges in from the border box: t r b l) */
    if (ref == 0) { ins[0] = -box->margin_top; ins[1] = -box->margin_right; ins[2] = -box->margin_bottom; ins[3] = -box->margin_left; }
    if (ref >= 2) { ins[0] = s->border_top; ins[1] = s->border_right; ins[2] = s->border_bottom; ins[3] = s->border_left; }
    if (ref == 3) { ins[0] += box->padding_top; ins[1] += box->padding_right; ins[2] += box->padding_bottom; ins[3] += box->padding_left; }
    double bx = box->x + ins[3], by = box->y + ins[0], bw = box->width - ins[1] - ins[3], bh = box->height - ins[0] - ins[2];
    if (ref == 4) { bx = t_cp_vb[0]; by = t_cp_vb[1]; bw = t_cp_vb[2]; bh = t_cp_vb[3]; }
    if (bw < 0.0) bw = 0.0;
    if (bh < 0.0) bh = 0.0;
    memset(m, 0, sizeof(*m));
    m->kind = 3;
    m->image_handle = -1;
    double x0 = bx, y0 = by, x1 = bx + bw, y1 = by + bh;
    if (!strcmp(fn, "polygon") || !strcmp(fn, "path") || !strcmp(fn, "url") || !strcmp(fn, "shape")) {
        /* (kind 7: its corners from their bounding box's corner, ten a mask) */
        const char *q = args;
        bool evenodd = false;
        while (*q == ' ') q++;
        if (cp_word(&q, "evenodd")) evenodd = true;
        else cp_word(&q, "nonzero");
        while (*q == ' ' || *q == ',') q++;
        /* (polygon(round r, ...): its corners rounded) */
        double round_r = 0.0;
        if (fn[0] == 'p' && fn[1] == 'o' && cp_word(&q, "round")) {
            while (*q == ' ') q++;
            if (!cp_len(&q, sqrt((bw * bw + bh * bh) / 2.0), fs, &round_r)) {
                /* (what the simple reader can't: calc() with functions, by the style's reader, up to the comma) */
                const char *e = q;
                int dep = 0;
                while (*e && (dep || *e != ',')) { if (*e == '(') dep++; else if (*e == ')') { if (!dep) break; dep--; } e++; }
                char rb[256];
                size_t rl = (size_t)(e - q) < sizeof rb - 1 ? (size_t)(e - q) : sizeof rb - 1;
                memcpy(rb, q, rl);
                rb[rl] = 0;
                extern double css_layout_len_px(const char *v, double font_size, double pct_base);
                round_r = css_layout_len_px(rb, fs, sqrt((bw * bw + bh * bh) / 2.0));
                q = e;
            }
            while (*q == ' ' || *q == ',') q++;
        }
        double px[CP_POLY_MAX], py[CP_POLY_MAX];
        int n = 0;
        t_cp_n = 0;
        t_cp_sub = 0;
        if (fn[0] == 's') {
            /* (shape(): as path data against the reference box) */
            char pd[2048];
            if (!cp_shape_path(args, bw, bh, fs, pd, sizeof pd, &evenodd)) return false;
            n = cp_path_points(pd, bx, by, px, py, CP_POLY_MAX);
            if (n < 0) return false;
            q = "";
        } else if (fn[0] == 'u') {
            /* (url(#id): an SVG clipPath's shapes, from the border box's corner) */
            n = cp_url_points(args, box->x, box->y, box->width, box->height, px, py, CP_POLY_MAX, &evenodd);
            if (n == -2) { m->kind = 3; m->x = (float)bx; m->y = (float)by; m->w = m->h = 0.0f; return true; }   /* (still loading: nothing shows) */
            if (n < 0) return false;
            if (t_cp_ell && n >= 3) {   /* (one ellipse: its box, the radii half of it) */
                double lx = px[0], ly = py[0], hx = px[0], hy = py[0];
                for (int k = 1; k < n; k++) { lx = fmin(lx, px[k]); ly = fmin(ly, py[k]); hx = fmax(hx, px[k]); hy = fmax(hy, py[k]); }
                m->kind = 3;
                m->x = (float)lx; m->y = (float)ly; m->w = (float)(hx - lx); m->h = (float)(hy - ly);
                for (int c = 0; c < 4; c++) { m->rx[c] = m->w / 2.0f; m->ry[c] = m->h / 2.0f; }
                return true;
            }
            q = "";
        } else if (fn[1] == 'a') {
            /* (path(): its data from the border box's corner) */
            if (*q != '"' && *q != '\'') return false;
            n = cp_path_points(q + 1, box->x, box->y, px, py, CP_POLY_MAX);
            if (n < 0) return false;
            /* (its numbers are px, zoomed as the box's lengths are) */
            double z = box->s->zoom > 0.0f ? box->s->zoom : 1.0;
            if (z != 1.0)
                for (int k = 0; k < n; k++) { px[k] = box->x + (px[k] - box->x) * z; py[k] = box->y + (py[k] - box->y) * z; }
            q = "";
        }
        while (*q && *q != ')') {
            double X, Y;
            if (!cp_len(&q, bw, fs, &X) || !cp_len(&q, bh, fs, &Y)) break;
            if (n >= CP_POLY_MAX) return false;
            px[n] = bx + X; py[n] = by + Y; n++;
            while (*q == ' ') q++;
            if (*q == ',') q++;
        }
        if (n < 3) { m->kind = 3; m->x = (float)bx; m->y = (float)by; m->w = m->h = 0.0f; return true; }
        if (round_r > 0.0 && n * 9 <= CP_POLY_MAX) {
            double qx[CP_POLY_MAX], qy[CP_POLY_MAX];
            int nq = 0;
            for (int k = 0; k < n; k++) {
                double ax = px[(k + n - 1) % n], ay = py[(k + n - 1) % n], cx = px[k], cy = py[k], ex = px[(k + 1) % n], ey = py[(k + 1) % n];
                double l1 = hypot(ax - cx, ay - cy), l2 = hypot(ex - cx, ey - cy);
                if (l1 < 1e-6 || l2 < 1e-6) { qx[nq] = cx; qy[nq++] = cy; continue; }
                double u1x = (ax - cx) / l1, u1y = (ay - cy) / l1, u2x = (ex - cx) / l2, u2y = (ey - cy) / l2;
                double dot = u1x * u2x + u1y * u2y;
                if (dot > 1.0) dot = 1.0;
                if (dot < -1.0) dot = -1.0;
                double th = acos(dot);
                if (th < 1e-3 || th > M_PI - 1e-3) { qx[nq] = cx; qy[nq++] = cy; continue; }
                double d = round_r / tan(th / 2.0);
                if (d > l1 / 2.0) d = l1 / 2.0;
                if (d > l2 / 2.0) d = l2 / 2.0;
                double r = d * tan(th / 2.0);
                double bxv = u1x + u2x, byv = u1y + u2y, bl = hypot(bxv, byv);
                double ccx = cx + bxv / bl * (r / sin(th / 2.0)), ccy = cy + byv / bl * (r / sin(th / 2.0));
                double t1x = cx + u1x * d, t1y = cy + u1y * d, t2x = cx + u2x * d, t2y = cy + u2y * d;
                double a0 = atan2(t1y - ccy, t1x - ccx), a1 = atan2(t2y - ccy, t2x - ccx);
                double da = a1 - a0;
                while (da > M_PI) da -= 2.0 * M_PI;
                while (da < -M_PI) da += 2.0 * M_PI;
                for (int j = 0; j <= 8; j++) {
                    double a = a0 + da * j / 8.0;
                    qx[nq] = ccx + r * cos(a);
                    qy[nq++] = ccy + r * sin(a);
                }
            }
            n = nq;
            for (int k = 0; k < n; k++) { px[k] = qx[k]; py[k] = qy[k]; }
        }
        double lx = px[0], ly = py[0], hx = px[0], hy = py[0];
        for (int k = 1; k < n; k++) { lx = fmin(lx, px[k]); ly = fmin(ly, py[k]); hx = fmax(hx, px[k]); hy = fmax(hy, py[k]); }
        m->kind = 7;
        m->x = (float)lx; m->y = (float)ly; m->w = (float)(hx - lx); m->h = (float)(hy - ly);
        float *slot[20];
        for (int k = 0; k < 4; k++) { slot[k] = &m->rx[k]; slot[4 + k] = &m->ry[k]; slot[8 + k] = &m->border[k]; slot[12 + k] = &m->ex_rx[k]; slot[16 + k] = &m->ex_ry[k]; }
        for (int k = 0; k < n && k < 10; k++) { *slot[2 * k] = (float)(px[k] - lx); *slot[2 * k + 1] = (float)(py[k] - ly); }
        for (int k = 0; k < n; k++) { t_cp_px[k] = (float)(px[k] - lx); t_cp_py[k] = (float)(py[k] - ly); }
        t_cp_n = n;
        m->blur = (float)n;
        m->angle_deg = evenodd ? 1.0f : 0.0f;
        m->repeat = t_cp_sub > 1 ? 1 : 0;   /* (subpaths: the edges joining them aren't edges) */
        m->nstops = 1;
        return true;
    }
    if (!fn[0]) {
        /* (the box alone: its border radii, grown or shrunk to that box) */
        for (int c = 0; c < 4; c++) {
            double rx = LAYOUT_RADIUS_X(s, c, box->width), ry = LAYOUT_RADIUS_Y(s, c, box->height);
            double ix = (c == 0 || c == 3) ? ins[3] : ins[1], iy = (c == 0 || c == 1) ? ins[0] : ins[2];
            /* (out past it, as the margin box: a radius small for its margin grows less, r + m (1 + (r / m - 1)^3)) */
            if (ix < 0.0 && rx > 0.0 && rx < -ix) { double q_ = rx / -ix - 1.0; ix = -(-ix * (1.0 + q_ * q_ * q_)); }
            if (iy < 0.0 && ry > 0.0 && ry < -iy) { double q_ = ry / -iy - 1.0; iy = -(-iy * (1.0 + q_ * q_ * q_)); }
            if (rx > 0.0) m->rx[c] = (float)(rx - ix > 0.0 ? rx - ix : 0.0);
            if (ry > 0.0) m->ry[c] = (float)(ry - iy > 0.0 ? ry - iy : 0.0);
        }
        /* (corners that would overlap on the box: all scaled down alike, as border-radius) */
        {
            double f_ = 1.0, sx_[2] = { m->rx[0] + m->rx[1], m->rx[3] + m->rx[2] }, sy_[2] = { m->ry[0] + m->ry[3], m->ry[1] + m->ry[2] };
            for (int k = 0; k < 2; k++) {
                if (sx_[k] > bw && sx_[k] > 0.0) f_ = fmin(f_, bw / sx_[k]);
                if (sy_[k] > bh && sy_[k] > 0.0) f_ = fmin(f_, bh / sy_[k]);
            }
            if (f_ < 1.0) for (int c = 0; c < 4; c++) { m->rx[c] = (float)(m->rx[c] * f_); m->ry[c] = (float)(m->ry[c] * f_); }
        }
    } else if (!strcmp(fn, "inset")) {
        double u[4];
        int k = 0;
        const char *q = args;
        while (k < 4) {
            const char *r = q;
            if (cp_word(&r, "round")) break;
            if (!cp_len(&q, (k % 2 == 0) ? bh : bw, fs, &u[k])) break;
            k++;
        }
        if (k == 0) return false;
        if (k == 1) {
            /* (one value: top and bottom of the height, left and right of the width) */
            const char *q2 = args;
            double ww;
            cp_len(&q2, bw, fs, &ww);
            u[1] = u[3] = ww;
            u[2] = u[0];
        } else if (k == 2) { u[2] = u[0]; u[3] = u[1]; }
        else if (k == 3) u[3] = u[1];
        x0 = bx + u[3]; y0 = by + u[0]; x1 = bx + bw - u[1]; y1 = by + bh - u[2];
    } else if (!strcmp(fn, "rect")) {
        /* rect(top right bottom left) from the box's top left; auto: its edge */
        double t[4] = { 0.0, bw, bh, 0.0 };
        const char *q = args;
        for (int k = 0; k < 4; k++) {
            if (cp_word(&q, "auto")) continue;
            if (!cp_len(&q, (k % 2 == 0) ? bh : bw, fs, &t[k])) return false;
        }
        x0 = bx + t[3]; y0 = by + t[0]; x1 = bx + t[1]; y1 = by + t[2];
        if (t_cp_rect_swap) { if (x1 < x0) { double t_ = x0; x0 = x1; x1 = t_; } if (y1 < y0) { double t_ = y0; y0 = y1; y1 = t_; } }
    } else if (!strcmp(fn, "xywh")) {
        double X, Y, W, H;
        const char *q = args;
        if (!cp_len(&q, bw, fs, &X) || !cp_len(&q, bh, fs, &Y) || !cp_len(&q, bw, fs, &W) || !cp_len(&q, bh, fs, &H)) return false;
        x0 = bx + X; y0 = by + Y; x1 = x0 + W; y1 = y0 + H;
    } else {
        bool circ = fn[0] == 'c';
        const char *at = NULL;
        int zd = 0;
        for (const char *z = args; *z && (*z != ')' || zd > 0); z++) {
            if (*z == '(') zd++;
            else if (*z == ')') zd--;
            if (!zd && (z == args || z[-1] == ' ') && !strncasecmp(z, "at ", 3)) { at = z + 3; break; }
        }
        double cx = bw / 2.0, cy = bh / 2.0;
        if (at) cp_position(at, bw, bh, fs, &cx, &cy);
        double dx1 = fabs(cx), dx2 = fabs(bw - cx), dy1 = fabs(cy), dy2 = fabs(bh - cy);
        double rx = -1.0, ry = -1.0;
        const char *q = args;
        double cxs = fmin(dx1, dx2), cys = fmin(dy1, dy2), fxs = fmax(dx1, dx2), fys = fmax(dy1, dy2);
        if (circ) {
            double diag = sqrt((bw * bw + bh * bh) / 2.0);
            if (cp_word(&q, "closest-side")) rx = fmin(cxs, cys);
            else if (cp_word(&q, "farthest-side")) rx = fmax(fxs, fys);
            else if (cp_word(&q, "closest-corner")) rx = sqrt(cxs * cxs + cys * cys);
            else if (cp_word(&q, "farthest-corner")) rx = sqrt(fxs * fxs + fys * fys);
            else if (!cp_len(&q, diag, fs, &rx)) rx = fmin(cxs, cys);
            ry = rx;
        } else if (cp_word(&q, "closest-corner")) { rx = ry = sqrt(cxs * cxs + cys * cys); }   /* (the corner's distance, both radii) */
        else if (cp_word(&q, "farthest-corner")) { rx = ry = sqrt(fxs * fxs + fys * fys); }
        else {
            if (!cp_radius(&q, bw, fs, dx1, dx2, &rx)) rx = cxs;
            if (!cp_radius(&q, bh, fs, dy1, dy2, &ry)) ry = cys;
        }
        if (rx < 0.0) rx = 0.0;
        if (ry < 0.0) ry = 0.0;
        x0 = bx + cx - rx; x1 = bx + cx + rx; y0 = by + cy - ry; y1 = by + cy + ry;
        for (int c = 0; c < 4; c++) { m->rx[c] = (float)rx; m->ry[c] = (float)ry; }
    }
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    if (fn[0] && strcmp(fn, "circle") && strcmp(fn, "ellipse") && args) {
        const char *rq = NULL;
        int zd_ = 0;   /* (inside a calc(): not the end) */
        for (const char *z = args; *z && (*z != ')' || zd_ > 0); z++) {
            if (*z == '(') zd_++;
            else if (*z == ')') zd_--;
            else if (!zd_ && (z == args || z[-1] == ' ') && !strncasecmp(z, "round", 5)) { rq = z + 5; break; }
        }
        if (rq) cp_round(rq, x1 - x0, y1 - y0, fs, m, bw, bh);
    }
    m->x = (float)x0; m->y = (float)y0; m->w = (float)(x1 - x0); m->h = (float)(y1 - y0);
    return true;
}

/* (border-shape: one shape's outline as points, in its reference box: 0 half-border, 1 border,
 * 2 padding, 3 content, 4 margin; its closed subpaths' starts in sub; false: none) */
static int bs_shape_points(const LayoutBox *box, const char *shape, size_t sl, int ref, double *px, double *py, int max, int *sub, int *nsub, DisplayMask *mo)
{
    LayoutBox tb = *box;
    const LayoutStyle *s = box->s;
    double bt = s->border_top, br = s->border_right, bb = s->border_bottom, bl = s->border_left;
    double ins[4] = { 0, 0, 0, 0 };
    if (ref == 0) { ins[0] = bt / 2.0; ins[1] = br / 2.0; ins[2] = bb / 2.0; ins[3] = bl / 2.0; }
    if (ref >= 2) { ins[0] = bt; ins[1] = br; ins[2] = bb; ins[3] = bl; }
    if (ref == 3) { ins[0] += box->padding_top; ins[1] += box->padding_right; ins[2] += box->padding_bottom; ins[3] += box->padding_left; }
    if (ref == 4) { ins[0] = -box->margin_top; ins[1] = -box->margin_right; ins[2] = -box->margin_bottom; ins[3] = -box->margin_left; }
    tb.x += ins[3]; tb.y += ins[0]; tb.width -= ins[1] + ins[3]; tb.height -= ins[0] + ins[2];
    if (tb.width < 0.0) tb.width = 0.0;
    if (tb.height < 0.0) tb.height = 0.0;
    char buf[1024];
    if (sl >= sizeof buf - 16) return 0;
    memcpy(buf, shape, sl);
    memcpy(buf + sl, " border-box", 12);
    LayoutStyle cs_ = *box->s;   /* (the shape as a clip-path, on a copy: styles are shared) */
    cs_.clip_path = buf;
    tb.s = &cs_;
    DisplayMask m;
    t_cp_n = 0;
    t_cp_rect_swap = true;
    bool ok = box_clip_mask(&tb, &m);
    t_cp_rect_swap = false;
    if (!ok) return 0;
    *mo = m;
    int n = 0;
    *nsub = 1;
    sub[0] = 0;
    if (m.kind == 7) {
        for (int k = 0; k < t_cp_n && n < max; k++) { px[n] = m.x + t_cp_px[k]; py[n] = m.y + t_cp_py[k]; n++; }
        return n;
    }
    /* (a rounded rectangle: its corners as arcs, clockwise from the top left's end) */
    static const double cxs[4] = { 0, 1, 1, 0 }, cys[4] = { 0, 0, 1, 1 };
    for (int c = 0; c < 4; c++) {
        double rx = m.rx[c], ry = m.ry[c];
        if (rx > m.w / 2.0) rx = m.w / 2.0;
        if (ry > m.h / 2.0) ry = m.h / 2.0;
        double ox = m.x + (cxs[c] ? m.w - rx : rx), oy = m.y + (cys[c] ? m.h - ry : ry);
        double a0 = M_PI + c * M_PI / 2.0;
        int steps = rx > 0.0 && ry > 0.0 ? 24 : 1;
        for (int k = 0; k <= steps && n < max; k++) {
            double a = a0 + (M_PI / 2.0) * k / (steps > 1 ? steps : 1);
            if (steps == 1 && k == 1) break;
            px[n] = rx > 0.0 && ry > 0.0 ? ox + rx * cos(a) : m.x + cxs[c] * m.w;
            py[n] = rx > 0.0 && ry > 0.0 ? oy + ry * sin(a) : m.y + cys[c] * m.h;
            n++;
        }
    }
    return n;
}

static void bs_path(char *out, size_t cap, size_t *o, const double *px, const double *py, int n, const DisplayMask *m)
{
    if (m && m->kind == 3 && *o + 512 < cap) {
        /* (a rounded rectangle or an ellipse: its arcs as arcs) */
        double x0 = m->x, y0 = m->y, x1 = m->x + m->w, y1 = m->y + m->h, rx[4], ry[4];
        for (int c = 0; c < 4; c++) { rx[c] = fmin(m->rx[c], m->w / 2.0); ry[c] = fmin(m->ry[c], m->h / 2.0); if (rx[c] <= 0.0 || ry[c] <= 0.0) rx[c] = ry[c] = 0.0; }
        /* (each corner an arc, or the corner itself where its radius is 0) */
        const double ex[4] = { x1, x1, x0, x0 }, ey[4] = { y0, y1, y1, y0 };   /* (the corners after the sides: tr, br, bl, tl) */
        const double ax[4] = { x1, x1 - rx[2], x0, x0 + rx[0] }, ay[4] = { y0 + ry[1], y1, y1 - ry[3], y0 };   /* (where each arc ends) */
        const double sx[4] = { x1 - rx[1], x1, x0 + rx[3], x0 }, sy[4] = { y0, y1 - ry[2], y1, y0 + ry[0] };   /* (where each side ends) */
        const int ci[4] = { 1, 2, 3, 0 };
        *o += (size_t)snprintf(out + *o, cap - *o, "M%.3f %.3f ", x0 + rx[0], y0);
        for (int q = 0; q < 4 && *o + 96 < cap; q++) {
            int k = ci[q];
            *o += (size_t)snprintf(out + *o, cap - *o, "L%.3f %.3f ", sx[q], sy[q]);
            if (rx[k] > 0.0 && ry[k] > 0.0) *o += (size_t)snprintf(out + *o, cap - *o, "A%.3f %.3f 0 0 1 %.3f %.3f ", rx[k], ry[k], ax[q], ay[q]);
            else *o += (size_t)snprintf(out + *o, cap - *o, "L%.3f %.3f ", ex[q], ey[q]);
        }
        if (*o + 2 < cap) { out[(*o)++] = 'Z'; out[*o] = 0; }
        return;
    }
    for (int k = 0; k < n && *o + 48 < cap; k++)
        *o += (size_t)snprintf(out + *o, cap - *o, "%c%.2f %.2f ", k ? 'L' : 'M', px[k], py[k]);
    if (*o + 2 < cap) { out[(*o)++] = 'Z'; out[*o] = 0; }
}

static bool g_round_outline = true;   /* (rounded outlines as svg images) */
/* (a stroke of width sw along the rounded rectangle g, an svg image) */
static void emit_round_stroke(DisplayList *dl, const DisplayMask *g, const float c[4], double sw)
{
    if (!g_image_cache || g->w <= 0.0f || g->h <= 0.0f || c[3] <= 0.0f) return;
    double lx = floor(g->x - sw - 2.0), ly = floor(g->y - sw - 2.0), hx = ceil(g->x + g->w + sw + 2.0), hy = ceil(g->y + g->h + sw + 2.0);
    int W = (int)(hx - lx), H = (int)(hy - ly);
    if (W < 1 || H < 1 || W > 8192 || H > 8192) return;
    char svg[2048];
    size_t o = (size_t)snprintf(svg, sizeof svg, "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='%d' height='%d' viewBox='%.0f %.0f %d %d'>"
                                "<path fill-rule='evenodd' fill='rgb(%d,%d,%d)' fill-opacity='%.3f' d='", W, H, lx, ly, W, H,
                                (int)lround(c[0] * 255.0), (int)lround(c[1] * 255.0), (int)lround(c[2] * 255.0), c[3]);
    /* (its outer edge, then its inner: the line's middle out and in by half its width; a stroke where no corner is tighter than it) */
    bool tight = false;
    for (int k = 0; k < 4; k++) if (g->rx[k] > 0.0f && g->ry[k] > 0.0f && (g->rx[k] < sw / 2.0 || g->ry[k] < sw / 2.0 || (g->rx[k] == g->ry[k] && g->rx[k] < sw))) tight = true;   /* (or a circle near it: a wide stroke's inner edge strays) */
    if (!tight) {
        o = (size_t)snprintf(svg, sizeof svg, "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='%d' height='%d' viewBox='%.0f %.0f %d %d'>"
                             "<path fill='none' stroke='rgb(%d,%d,%d)' stroke-opacity='%.3f' stroke-width='%.2f' d='", W, H, lx, ly, W, H,
                             (int)lround(c[0] * 255.0), (int)lround(c[1] * 255.0), (int)lround(c[2] * 255.0), c[3], sw);
        bs_path(svg, sizeof svg, &o, NULL, NULL, 0, g);
    }
    for (int side = 0; side < 2 && tight; side++) {
        double d = side ? -sw / 2.0 : sw / 2.0;
        DisplayMask e = *g;
        e.x -= (float)d; e.y -= (float)d; e.w += (float)(2.0 * d); e.h += (float)(2.0 * d);
        if (e.w <= 0.0f || e.h <= 0.0f) continue;
        for (int k = 0; k < 4; k++) {
            if (g->rx[k] > 0.0f && g->ry[k] > 0.0f) { e.rx[k] = fmaxf(g->rx[k] + (float)d, 0.0f); e.ry[k] = fmaxf(g->ry[k] + (float)d, 0.0f); }
            if (e.rx[k] <= 0.0f || e.ry[k] <= 0.0f) e.rx[k] = e.ry[k] = 0.0f;
        }
        if (side && o + 2 < sizeof svg) svg[o++] = ' ';
        bs_path(svg, sizeof svg, &o, NULL, NULL, 0, &e);
    }
    if (o + 16 >= sizeof svg) return;
    o += (size_t)snprintf(svg + o, sizeof svg - o, "'/></svg>");
    int handle = image_cache_request(g_image_cache, svg, W, H);
    if (handle >= 0) display_list_add_image(dl, (float)lx, (float)ly, (float)W, (float)H, handle, 0.0f, 0.0f, 1.0f, 1.0f);
}

/* (border-shape: the inner shape, the second or the one, in the padding box, as a mask: what its content is clipped to) */
static bool bs_clip_mask(const LayoutBox *box, DisplayMask *m)
{
    const char *v = box->s->border_shape, *last = NULL;
    size_t ll = 0;
    for (const char *p = v; p && *p;) {
        while (*p == ' ') p++;
        const char *q = p;
        while (*q && *q != '(' && *q != ' ') q++;
        if (*q != '(') { while (*q && *q != ' ') q++; p = q; continue; }
        int d = 0;
        do { if (*q == '(') d++; else if (*q == ')') d--; q++; } while (*q && d > 0);
        last = p; ll = (size_t)(q - p);
        p = q;
    }
    if (!last || ll > 1000) return false;
    char buf[1024];
    memcpy(buf, last, ll);
    memcpy(buf + ll, " padding-box", 13);
    LayoutBox tb2 = *box;   /* (on copies: styles are shared) */
    LayoutStyle cs2 = *box->s;
    cs2.clip_path = buf;
    tb2.s = &cs2;
    return box_clip_mask(&tb2, m);
}

static __thread bool t_bs_query;           /* (the outer edge alone, a rounded rectangle, into t_bs_edge: no drawing) */
static __thread DisplayMask t_bs_edge;
static __thread bool t_bs_ring;            /* (the ring alone, opaque, for a mask: its image in t_bs_ring_h at t_bs_ring_r) */
static __thread int t_bs_ring_h;
static __thread float t_bs_ring_r[4];
/* (border-shape: what the box paints of its background and border, an svg image; false: not drawn) */
static bool emit_border_shape(DisplayList *dl, const LayoutBox *box, float op)
{
    const char *v = box->s->border_shape;
    if (!v || !g_image_cache || (box->s->bg_clip == 4 && !t_bs_ring)) return false;   /* (border-area backgrounds: not this way) */
    /* (the shapes and the boxes after them) */
    const char *sh[2] = { NULL, NULL };
    size_t shl[2] = { 0, 0 };
    int ref[2] = { -1, -1 }, ns = 0;
    for (const char *p = v; *p && ns <= 2;) {
        while (*p == ' ') p++;
        if (!*p) break;
        static const struct { const char *w; int r; } boxes[] = { { "half-border-box", 0 }, { "border-box", 1 }, { "padding-box", 2 }, { "content-box", 3 },
                                                                  { "margin-box", 4 }, { "fill-box", 3 }, { "stroke-box", 1 }, { "view-box", 1 } };
        bool kw = false;
        for (size_t k = 0; k < sizeof boxes / sizeof boxes[0] && !kw; k++) {
            size_t l = strlen(boxes[k].w);
            if (!strncasecmp(p, boxes[k].w, l) && (!p[l] || p[l] == ' ')) { if (ns > 0) ref[ns - 1] = boxes[k].r; p += l; kw = true; }
        }
        if (kw) continue;
        const char *q = p;
        while (*q && *q != '(' && *q != ' ') q++;
        if (*q != '(' || ns >= 2) return false;
        int d = 0;
        do { if (*q == '(') d++; else if (*q == ')') d--; q++; } while (*q && d > 0);
        sh[ns] = p; shl[ns] = (size_t)(q - p); ns++;
        p = q;
    }
    if (ns == 0) return false;
    enum { BSN = 512 };
    static __thread double ox[BSN], oy[BSN], ix[BSN], iy[BSN];
    int sub[4], nsub = 0;
    DisplayMask om, im;
    memset(&om, 0, sizeof om); memset(&im, 0, sizeof im);
    int on = bs_shape_points(box, sh[0], shl[0], ref[0] >= 0 ? ref[0] : ns == 2 ? 1 : 0, ox, oy, BSN, sub, &nsub, &om);
    int in = ns == 2 ? bs_shape_points(box, sh[1], shl[1], ref[1] >= 0 ? ref[1] : 2, ix, iy, BSN, sub, &nsub, &im) : 0;
    if (on < 2 || (ns == 2 && in < 2)) return true;   /* (a shape of nothing: nothing drawn) */
    double w = box->s->border_top;
    if (t_bs_query) {
        if (om.kind != 3) return false;
        double d = ns == 1 && box->s->border_style[0] != 0 ? w / 2.0 : 0.0;
        t_bs_edge = om;
        t_bs_edge.x -= (float)d; t_bs_edge.y -= (float)d; t_bs_edge.w += (float)(2.0 * d); t_bs_edge.h += (float)(2.0 * d);
        for (int c = 0; c < 4; c++) if (t_bs_edge.rx[c] > 0.0f && t_bs_edge.ry[c] > 0.0f) { t_bs_edge.rx[c] += (float)d; t_bs_edge.ry[c] += (float)d; }
        return true;
    }
    float bc[4];
    border_side_color(box, 0, op, bc);
    bool stroke = ns == 1 && w > 0.0 && box->s->border_style[0] != 0 && bc[3] > 0.0f;
    if (ns == 2 && !(box->s->border_style[0] != 0)) bc[3] = 0.0f;
    if (t_bs_ring) { bc[0] = bc[1] = bc[2] = bc[3] = 1.0f; stroke = ns == 1 && w > 0.0; }
    double lx = ox[0], ly = oy[0], hx = ox[0], hy = oy[0];
    for (int k = 0; k < on; k++) { lx = fmin(lx, ox[k]); ly = fmin(ly, oy[k]); hx = fmax(hx, ox[k]); hy = fmax(hy, oy[k]); }
    /* (the outline: around the shape's outer edge, as far out as its offset) */
    const LayoutStyle *os = box->s;
    double ow = os->outline_wset ? os->outline_w : 3.0, oo = os->outline_off;
    if (os->outline_inh & 16) oo = -ow;
    if (ow >= 1.0) ow = floor(ow);
    bool outl = os->outline_style >= CSS_BORDER_SOLID && ow >= 1.0 && om.kind == 3 && os->visibility == CSS_VISIBILITY_VISIBLE;
    double pad = (stroke ? w * 4.0 : 0.0) + 2.0 + (outl ? fabs(oo) + ow + w : 0.0);
    lx = floor(lx - pad); ly = floor(ly - pad); hx = ceil(hx + pad); hy = ceil(hy + pad);
    if (t_bs_ring) { lx = fmin(lx, floor(box->x)); ly = fmin(ly, floor(box->y)); hx = fmax(hx, ceil(box->x + box->width)); hy = fmax(hy, ceil(box->y + box->height)); }   /* (a mask: none of the box outside it) */
    int W = (int)(hx - lx), H = (int)(hy - ly);
    if (W < 1 || H < 1 || W > 8192 || H > 8192) return true;
    size_t cap = 65536, o = 0;
    char *svg = (char *)malloc(cap);
    if (!svg) return true;
    o += (size_t)snprintf(svg + o, cap - o, "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='%d' height='%d' viewBox='%.0f %.0f %d %d'>", W, H, lx, ly, W, H);
    const LayoutStyle *s = box->s;
    float ba = (float)s->background_color_a * op;
    /* (the background: in the shape, or the inner one) */
    if (t_bs_ring) ba = 0.0f;
    if (ba > 0.0f) {
        o += (size_t)snprintf(svg + o, cap - o, "<path fill='rgb(%d,%d,%d)' fill-opacity='%.3f' d='", (int)lround(s->background_color_r * 255.0), (int)lround(s->background_color_g * 255.0),
                              (int)lround(s->background_color_b * 255.0), ba);
        if (ns == 2) bs_path(svg, cap, &o, ix, iy, in, &im); else bs_path(svg, cap, &o, ox, oy, on, &om);
        o += (size_t)snprintf(svg + o, cap - o, "'/>");
    }
    if (stroke) {
        o += (size_t)snprintf(svg + o, cap - o, "<path fill='none' stroke='rgb(%d,%d,%d)' stroke-opacity='%.3f' stroke-width='%.2f' stroke-linejoin='miter' d='",
                              (int)lround(bc[0] * 255.0), (int)lround(bc[1] * 255.0), (int)lround(bc[2] * 255.0), bc[3], w);
        bs_path(svg, cap, &o, ox, oy, on, &om);
        o += (size_t)snprintf(svg + o, cap - o, "'/>");
    } else if (ns == 2 && bc[3] > 0.0f) {
        o += (size_t)snprintf(svg + o, cap - o, "<path fill-rule='evenodd' fill='rgb(%d,%d,%d)' fill-opacity='%.3f' d='",
                              (int)lround(bc[0] * 255.0), (int)lround(bc[1] * 255.0), (int)lround(bc[2] * 255.0), bc[3]);
        bs_path(svg, cap, &o, ox, oy, on, &om);
        if (o + 2 < cap) svg[o++] = ' ';
        bs_path(svg, cap, &o, ix, iy, in, &im);
        o += (size_t)snprintf(svg + o, cap - o, "'/>");
    }
    if (outl && !t_bs_ring) {
        float oc[4];
        if (os->outline_cset) {
            uint32_t ov = os->outline_rgba;
            oc[0] = (float)((ov >> 24) & 0xFF) / 255.0f; oc[1] = (float)((ov >> 16) & 0xFF) / 255.0f; oc[2] = (float)((ov >> 8) & 0xFF) / 255.0f; oc[3] = (float)(ov & 0xFF) / 255.0f * op;
        } else { oc[0] = (float)os->color_r; oc[1] = (float)os->color_g; oc[2] = (float)os->color_b; oc[3] = (float)os->color_a * op; }
        bool dbl = os->outline_style == CSS_BORDER_DOUBLE && ow >= 3.0;
        for (int pass = 0; pass < (dbl ? 2 : 1); pass++) {
            double sw = dbl ? floor(ow / 3.0) : ow;
            double d = (ns == 1 && stroke ? w / 2.0 : 0.0) + oo + (dbl ? (pass ? ow - sw / 2.0 : sw / 2.0) : ow / 2.0);
            DisplayMask g = om;
            g.x -= (float)d; g.y -= (float)d; g.w += (float)(2.0 * d); g.h += (float)(2.0 * d);
            for (int c = 0; c < 4; c++) if (g.rx[c] > 0.0f && g.ry[c] > 0.0f) { g.rx[c] += (float)d; g.ry[c] += (float)d; }
            if (g.w <= 0.0f || g.h <= 0.0f) continue;
            o += (size_t)snprintf(svg + o, cap - o, "<path fill='none' stroke='rgb(%d,%d,%d)' stroke-opacity='%.3f' stroke-width='%.2f' d='",
                                  (int)lround(oc[0] * 255.0), (int)lround(oc[1] * 255.0), (int)lround(oc[2] * 255.0), oc[3], sw);
            bs_path(svg, cap, &o, NULL, NULL, 0, &g);
            o += (size_t)snprintf(svg + o, cap - o, "'/>");
        }
    }
    o += (size_t)snprintf(svg + o, cap - o, "</svg>");
    if (o < cap - 1) {
        static int bs_log_ = -1;
        if (bs_log_ < 0) bs_log_ = getenv("CB_BS_LOG") ? 1 : 0;
        if (bs_log_) { FILE *lf = fopen("C:/Users/qingping/AppData/Local/Temp/bs_log.txt", "a"); if (lf) { fprintf(lf, "%s\n", svg); fclose(lf); } }
        int handle = image_cache_request(g_image_cache, svg, W, H);
        if (t_bs_ring) { t_bs_ring_h = handle; t_bs_ring_r[0] = (float)lx; t_bs_ring_r[1] = (float)ly; t_bs_ring_r[2] = (float)W; t_bs_ring_r[3] = (float)H; }
        else if (handle >= 0) display_list_add_image(dl, (float)lx, (float)ly, (float)W, (float)H, handle, 0.0f, 0.0f, 1.0f, 1.0f);
    }
    free(svg);
    return true;
}

/* border-radius as a rounded-rectangle mask over the border box; false for
 * square corners.  Overlapping radii scale down together (CSS Backgrounds
 * §5.5). */
static bool box_round_mask(const LayoutBox *box, DisplayMask *m)
{
    if (box->s->radius[0] <= 0.0f && box->s->radius[1] <= 0.0f && box->s->radius[2] <= 0.0f && box->s->radius[3] <= 0.0f)
        return false;
    memset(m, 0, sizeof(*m));
    m->kind = 3;
    m->image_handle = -1;
    m->x = (float)box->x; m->y = (float)box->y;
    m->w = (float)box->width; m->h = (float)box->height;
    if (m->w <= 0.0f || m->h <= 0.0f) return false;
    for (int c = 0; c < 4; c++) {
        m->rx[c] = (float)LAYOUT_RADIUS_X(box->s, c, m->w);
        m->ry[c] = LAYOUT_RADIUS_Y(box->s, c, m->h);
    }
    float f = 1.0f;
    float sums[4] = { m->rx[0] + m->rx[1], m->ry[1] + m->ry[2], m->rx[2] + m->rx[3], m->ry[3] + m->ry[0] };
    float sides[4] = { m->w, m->h, m->w, m->h };
    for (int k = 0; k < 4; k++) if (sums[k] > sides[k] && sums[k] > 0.0f && sides[k] / sums[k] < f) f = sides[k] / sums[k];
    for (int c = 0; c < 4; c++) { m->rx[c] *= f; m->ry[c] *= f; }
    /* (corner-shape: K for each corner in stop_pos[4..7], (K + 16.5) / 33; 0 round) */
    if (box->s->corner_shaped)
        for (int c = 0; c < 4; c++)
            m->stop_pos[4 + c] = (box->s->corner_shaped >> c & 1) ? (box->s->corner_k[c] + 16.5f) / 33.0f : 0.0f;
    return true;
}

static bool is_replaced_tag(const HtmlNode *n)
{
    if (!n || n->type != HTML_NODE_ELEMENT || !n->tag_name) return false;
    return strcasecmp(n->tag_name, "img") == 0 || display_list_object_image(n) || strcasecmp(n->tag_name, "video") == 0 ||
           strcasecmp(n->tag_name, "svg") == 0 || strcasecmp(n->tag_name, "canvas") == 0 ||
           strcasecmp(n->tag_name, "iframe") == 0;
}

/* One past the last layout index in box i's subtree (preorder numbering of
 * the document-built boxes; pseudo-element boxes, numbered after them, are
 * in their element's subtree by mask_covers). */
/* The last document-built child of e, looking into added boxes (an
 * anonymous table box wraps document-built ones); -1 for none. */
static int last_base_child(const LayoutContext *ctx, int e, int base)
{
    int last = -1;
    for (int c = ctx->tree.nodes[e].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) last = c;
    for (int c = last; c >= 0; c = ctx->tree.nodes[c].prev_sibling_idx) {
        if (c < base) return c;
        int b = last_base_child(ctx, c, base);
        if (b >= 0) return b;
    }
    return -1;
}

/* (box positions in tree order, every box's (pseudo and anonymous ones too), and one past each box's subtree's last:
 * a subtree is the positions [t_pos[i], t_pend[i]).  Made at each build (dl_positions); NULL: the old numbering's,
 * a document-built box's subtree its indices after it (CYBER_DL_POS=0).  Ranges below hold a start box and an end
 * position) */
static __thread int *t_pos, *t_pend, *t_pre;
static __thread int *t_pos_buf, *t_pend_buf, t_pos_cap;
static __thread const LayoutContext *t_pos_ctx;
#define DL_ON(c) (t_pos && t_pos_ctx == (c))
#define DL_POS(i) (DL_ON(ctx) ? t_pos[i] : (i))
static void dl_positions(const LayoutContext *ctx)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_DL_POS"); env = !(e && e[0] == '0'); }
    t_pos = t_pend = t_pre = NULL;
    t_pos_ctx = NULL;
    int n = ctx->tree.count;
    if (!env || !ctx->tree.preorder || n <= 0) return;
    if (t_pos_cap < n) {
        int *na = (int *)realloc(t_pos_buf, (size_t)n * sizeof(int));
        if (!na) return;
        t_pos_buf = na;
        int *nb = (int *)realloc(t_pend_buf, (size_t)n * sizeof(int));
        if (!nb) return;
        t_pend_buf = nb;
        t_pos_cap = n;
    }
    int *pos = t_pos_buf, *pend = t_pend_buf;
    const int *pre = ctx->tree.preorder;
    for (int k = 0; k < n; k++) pos[k] = -1;
    for (int k = 0; k < n; k++) { int x = pre[k]; if (x < 0 || x >= n || pos[x] >= 0) return; pos[x] = k; }
    for (int k = 0; k < n; k++) if (pos[k] < 0) return;   /* (a box the order missed: the old numbering's ranges) */
    for (int k = n - 1; k >= 0; k--) {
        int x = pre[k], last = k + 1;
        for (int c = ctx->tree.nodes[x].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx)
            if (pend[c] > last) last = pend[c];
        pend[x] = last;
    }
    t_pos = pos; t_pend = pend; t_pre = (int *)pre;
    t_pos_ctx = ctx;
}

static int subtree_end(const LayoutContext *ctx, int i)
{
    if (DL_ON(ctx)) return t_pend[i];
    int base = ctx->base_count > 0 && ctx->base_count < ctx->tree.count ? ctx->base_count : ctx->tree.count;
    int e = i;
    if (i >= base) {
        for (;;) {
            int c = ctx->tree.nodes[e].first_child_idx, last = -1;
            for (; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) last = c;
            if (last < 0) break;
            e = last;
        }
        return e + 1;
    }
    for (int c; (c = last_base_child(ctx, e, base)) >= 0;) e = c;
    return e + 1;
}

/* (the boxes of box i's subtree together, its own rect grown to them: what a layer of it holds) */
static void dl_subtree_union(const LayoutContext *ctx, int i, float *x, float *y, float *w, float *h)
{
    int end = subtree_end(ctx, i), p0 = DL_POS(i);
    if (end - p0 > 4000) return;
    double x0 = *x, y0 = *y, x1 = *x + *w, y1 = *y + *h;
    for (int kp = p0 + 1; kp < end; kp++) {
        const LayoutBox *b = &ctx->boxes[DL_ON(ctx) ? t_pre[kp] : kp];
        if (!b->s || b->s->display == CSS_DISPLAY_NONE || !(b->width > 0.0) || !(b->height > 0.0)) continue;
        if (!isfinite(b->x) || !isfinite(b->y)) continue;
        if (b->x < x0) x0 = b->x;
        if (b->y < y0) y0 = b->y;
        if (b->x + b->width > x1) x1 = b->x + b->width;
        if (b->y + b->height > y1) y1 = b->y + b->height;
    }
    *x = (float)x0; *y = (float)y0; *w = (float)(x1 - x0); *h = (float)(y1 - y0);
}

/* (opacity on box i over paint that overlaps: two boxes of its subtree with a background or
 * border, or letters pulled together; a big subtree: no) */
static bool dl_opacity_overlaps(const LayoutContext *ctx, int i, int end)
{
    if (ctx->boxes[i].s->letter_spacing < -0.01) return true;
    if (end - DL_POS(i) > 400) return false;
    int n = 0, nb = 0;   /* (paints; of them backgrounds and borders) */
    for (int kp = DL_POS(i); kp < end; kp++) {
        int k = DL_ON(ctx) ? t_pre[kp] : kp;
        const LayoutStyle *ks = ctx->boxes[k].s;
        if (!ks || ks->display == CSS_DISPLAY_NONE) continue;
        if (ks->bf_n) return false;   /* (a backdrop filter in it: as it was) */
        if (ks->visibility != CSS_VISIBILITY_VISIBLE) continue;
        bool paints = ks->background_color_a > 0.0f || ks->background_image_url[0] || ks->border_top > 0.0 || ks->border_bottom > 0.0 ||
                      ks->border_left > 0.0 || ks->border_right > 0.0;
        if (paints && ctx->boxes[k].width > 0.0 && ctx->boxes[k].height > 0.0) nb++;
        if (!paints && k != i) {   /* (text painted over a background) */
            HtmlNode *tn = css_layout_box_node(ctx, k);
            paints = tn && tn->type == HTML_NODE_TEXT && tn->text_content && strspn(tn->text_content, " \t\n\r") < tn->text_len;
        }
        if (paints && ctx->boxes[k].width > 0.0 && ctx->boxes[k].height > 0.0 && ++n >= 2 && nb >= 1) return true;
    }
    return false;
}

/* Is box i in the subtree [start, end) of a mask (a pseudo-element box: by
 * the document-built box it hangs under)? */
static bool mask_covers(const LayoutContext *ctx, int i, int start, int end)
{
    if (DL_ON(ctx)) return t_pos[start] <= t_pos[i] && t_pos[i] < end;
    if (start <= i && i < end) return true;
    int base = ctx->base_count;
    if (base <= 0 || i < base || start >= base) return false;
    while (i >= base) i = ctx->tree.nodes[i].parent_idx;
    return start <= i && i < end;
}
/* (mask_covers with box i's document-built box, id, found once: for a loop over many masks) */
static int mask_doc_box(const LayoutContext *ctx, int i)
{
    if (DL_ON(ctx)) return i;
    int base = ctx->base_count;
    if (base <= 0 || i < base) return i;
    while (i >= base) i = ctx->tree.nodes[i].parent_idx;
    return i;
}
static inline bool mask_covers_at(const LayoutContext *ctx, int i, int id, int start, int end)
{
    if (DL_ON(ctx)) return t_pos[start] <= t_pos[i] && t_pos[i] < end;
    if (start <= i && i < end) return true;
    return i != id && start < ctx->base_count && start <= id && id < end;
}

/* Where scrolling pushes sticky box a (CSS Position 3 3.4): its insets kept
 * inside the nearest scrollport (the viewport's, scrolled by vx, vy, when
 * none), and itself kept inside its containing block (a table part's: the
 * table).  As layout_api.c's lq_sticky_one, at paint. */
static bool dl_abs_cb(const LayoutContext *ctx, int p);
/* (the last dl_sticky_shift: its top edge held at the scrollport's, or exactly at the point of it) */
static __thread bool t_sticky_held_top;
static void dl_sticky_shift(LayoutContext *ctx, int a, float vx, float vy, float *ox, float *oy)
{
    *ox = *oy = 0.0f;
    t_sticky_held_top = false;
    const LayoutBox *b = &ctx->boxes[a];
    unsigned sides = b->s->positioned_sides;
    if (!sides) return;
    int s = -1;
    bool in_fixed = false, esc = false;
    for (int p = ctx->tree.nodes[a].parent_idx; p >= 0; p = ctx->tree.nodes[p].parent_idx) {
        /* (inside a fixed box: the viewport's, which doesn't scroll it) */
        if (ctx->boxes[p].s->position == CSS_POSITION_FIXED) { in_fixed = true; break; }
        /* (past an abspos box: only its containing block on, what is between not scrolling it) */
        if (esc) {
            if (ctx->boxes[p].s->position == CSS_POSITION_STATIC && !dl_abs_cb(ctx, p)) continue;
            esc = false;
        }
        bool abs_ = ctx->boxes[p].s->position == CSS_POSITION_ABSOLUTE;
        if (!ctx->boxes[p].s->overflow || ctx->boxes[p].s->overflow_clip) { esc = abs_; continue; }   /* (clip: no scroller) */
        HtmlNode *pn = ctx->doc ? css_layout_box_node(ctx, p) : NULL;
        if (pn && pn->type == HTML_NODE_ELEMENT && pn->tag_name &&
            (!strcasecmp(pn->tag_name, "html") || !strcasecmp(pn->tag_name, "body"))) break;
        s = p;
        break;
    }
    double vx0, vy0, vw, vh;
    if (s >= 0) {
        const LayoutBox *S = &ctx->boxes[s];
        float sx = 0.0f, sy = 0.0f;
        css_layout_box_offset(ctx, s, &sx, &sy);
        vx0 = S->x + S->s->border_left + S->padding_left + sx;
        vy0 = S->y + S->s->border_top + S->padding_top + sy;
        vw = S->width - S->s->border_left - S->s->border_right - S->padding_left - S->padding_right;
        vh = S->height - S->s->border_top - S->s->border_bottom - S->padding_top - S->padding_bottom;
    } else {
        vx0 = in_fixed ? 0.0 : vx; vy0 = in_fixed ? 0.0 : vy; vw = ctx->viewport_width; vh = ctx->viewport_height;
    }
    int par = ctx->tree.nodes[a].parent_idx;
    /* (in a table or row not a cell: an anonymous cell around it, just its size) */
    if (par >= 0 && b->s->table_role == 0 && ctx->boxes[par].s->table_role >= 1 && ctx->boxes[par].s->table_role <= 3) return;
    if (b->s->table_role >= 2 && b->s->table_role <= 4)
        while (par >= 0 && ctx->boxes[par].s->table_role >= 2 && ctx->boxes[par].s->table_role <= 4 && ctx->tree.nodes[par].parent_idx >= 0)
            par = ctx->tree.nodes[par].parent_idx;
    /* (an inline around it: not its containing block, the block it is in) */
    while (par >= 0 && ctx->boxes[par].s->display == CSS_DISPLAY_INLINE && ctx->tree.nodes[par].parent_idx >= 0 && par != s) par = ctx->tree.nodes[par].parent_idx;
    if (par < 0) return;
    /* (a sticky box between it and its scroller: its shift already taking this one along, and the containing block when it is in that one) */
    double ax = 0.0, ay = 0.0, kx = 0.0, ky = 0.0;
    bool in_c = false;
    for (int q = ctx->tree.nodes[a].parent_idx; q >= 0 && q != s; q = ctx->tree.nodes[q].parent_idx) {
        if (ctx->boxes[q].s->position == CSS_POSITION_FIXED) break;
        if (q == par) in_c = true;
        if (ctx->boxes[q].s->position != CSS_POSITION_STICKY) continue;
        float px, py;
        dl_sticky_shift(ctx, q, vx, vy, &px, &py);
        ax += px; ay += py;
        if (in_c) { kx += px; ky += py; }
    }
    const LayoutBox *C = &ctx->boxes[par];
    double cx0 = C->x + kx + C->s->border_left + C->padding_left, cy0 = C->y + ky + C->s->border_top + C->padding_top;
    double cx1 = cx0 + C->content_width, cy1 = cy0 + C->content_height;
    if (par == s) {
        /* (the scroller itself: as far back as its content starts) */
        double l0 = C->x + C->s->border_left, t0 = C->y + C->s->border_top, l = l0, t = t0;
        css_layout_extent_start(ctx, s, &l, &t);
        cx0 += l - l0;
        cy0 += t - t0;
        /* (as far on as its content goes, its end padding off) */
        double r = cx1, bt = cy1;
        css_layout_extent(ctx, s, &r, &bt);
        if (r - C->padding_right > cx1) cx1 = r - C->padding_right;
        if (bt - C->padding_bottom > cy1) cy1 = bt - C->padding_bottom;
    }
    double bx0 = b->x + ax - b->margin_left, by0 = b->y + ay - b->margin_top;
    double bx1 = b->x + ax + b->width + b->margin_right, by1 = b->y + ay + b->height + b->margin_bottom;
    double dy = 0.0, dx = 0.0;
    /* (percentages: of the scrollport) */
    unsigned char pb = b->s->inset_pct_bits;
    double i_top = b->s->top + ((pb & 1) ? b->s->inset_pct[0] * vh : 0.0), i_right = b->s->right + ((pb & 2) ? b->s->inset_pct[1] * vw : 0.0);
    double i_bottom = b->s->bottom + ((pb & 4) ? b->s->inset_pct[2] * vh : 0.0), i_left = b->s->left + ((pb & 8) ? b->s->inset_pct[3] * vw : 0.0);
    if (sides & LAYOUT_SIDE_TOP) {
        double want = vy0 + i_top - (b->y + ay);
        if (want > dy) { dy = want; if (by1 + dy > cy1) dy = cy1 - by1 > 0.0 ? cy1 - by1 : 0.0; }
        t_sticky_held_top = want > -0.5 && by1 + (want > 0.0 ? want : 0.0) + 1.0 < cy1;
    }
    if (sides & LAYOUT_SIDE_BOTTOM) {
        double want = vy0 + vh - i_bottom - (b->y + ay + b->height);
        if (want < dy) { dy = want; if (by0 + dy < cy0) dy = cy0 - by0 < 0.0 ? cy0 - by0 : 0.0; }
    }
    if (sides & LAYOUT_SIDE_LEFT) {
        double want = vx0 + i_left - (b->x + ax);
        if (want > dx) { dx = want; if (bx1 + dx > cx1) dx = cx1 - bx1 > 0.0 ? cx1 - bx1 : 0.0; }
    }
    if (sides & LAYOUT_SIDE_RIGHT) {
        double want = vx0 + vw - i_right - (b->x + ax + b->width);
        if (want < dx) { dx = want; if (bx0 + dx < cx0) dx = cx0 - bx0 < 0.0 ? cx0 - bx0 : 0.0; }
    }
    *ox = (float)dx;
    *oy = (float)dy;
}

void display_list_sticky_shift(LayoutContext *ctx, int a, float *ox, float *oy) { dl_sticky_shift(ctx, a, 0.0f, 0.0f, ox, oy); }

/* text-emphasis: its mark at half the size over (or under) each character
 * of [start, end) drawn from x, y (its em box's top), centered on the
 * character's advance; spaces and punctuation get none.  Where a ruby
 * annotation would go: a line of the mark's own above the content area. */
/* Whether a character takes no emphasis mark (separators, controls, format
 * characters, noncharacters, common punctuation). */
static bool dl_no_emphasis(const char *t, size_t n)
{
    const unsigned char *u = (const unsigned char *)t;
    uint32_t cp = n == 2 ? ((u[0] & 0x1Fu) << 6) | (u[1] & 0x3Fu)
                : n == 3 ? ((u[0] & 0x0Fu) << 12) | ((u[1] & 0x3Fu) << 6) | (u[2] & 0x3Fu)
                : n == 4 ? ((u[0] & 0x07u) << 18) | ((u[1] & 0x3Fu) << 12) | ((u[2] & 0x3Fu) << 6) | (u[3] & 0x3Fu) : 0;
    static const uint32_t r[][2] = {
        {0x80, 0xA0}, {0xA1, 0xA1}, {0xA7, 0xA7}, {0xAB, 0xAB}, {0xAD, 0xAD}, {0xB6, 0xB7}, {0xBB, 0xBB}, {0xBF, 0xBF},
        {0x600, 0x605}, {0x61C, 0x61C}, {0x6DD, 0x6DD}, {0x70F, 0x70F}, {0x1680, 0x1680}, {0x180E, 0x180E},
        {0x2000, 0x206F}, {0x3000, 0x3003}, {0x3008, 0x3011}, {0x3014, 0x301F}, {0xFDD0, 0xFDEF}, {0xFEFF, 0xFEFF},
        {0xFF01, 0xFF03}, {0xFF05, 0xFF0A}, {0xFF0C, 0xFF0F}, {0xFF1A, 0xFF1B}, {0xFF1F, 0xFF20}, {0xFF3B, 0xFF3D},
        {0xFF3F, 0xFF3F}, {0xFF5B, 0xFF5B}, {0xFF5D, 0xFF5D}, {0xFF5F, 0xFF65}, {0xFFF9, 0xFFFB}, {0x110BD, 0x110BD},
        {0x1BCA0, 0x1BCA3}, {0x1D173, 0x1D17A}, {0xE0001, 0xE007F},
    };
    if ((cp & 0xFFFE) == 0xFFFE) return true;
    /* (the punctuation that does take one, css-text-decor: these and what they decompose from) */
    static const uint32_t yes[] = { 0xA7, 0xB6, 0x609, 0x60A, 0x66A, 0x2030, 0x2031, 0x204A, 0x204B, 0x2053, 0x303D,
                                    0xFE5F, 0xFE60, 0xFE6A, 0xFE6B, 0xFF03, 0xFF05, 0xFF06, 0xFF20 };
    for (size_t i = 0; i < sizeof yes / sizeof yes[0]; i++) if (cp == yes[i]) return false;
    for (size_t i = 0; i < sizeof r / sizeof r[0]; i++)
        if (cp >= r[i][0] && cp <= r[i][1]) return true;
    return false;
}

/* ---- custom highlights: the segments script set (display_list_highlights_set) ---- */
typedef struct { uint32_t hl, node, s16, e16; } DlHlSeg;
static pthread_mutex_t g_hl_mu = PTHREAD_MUTEX_INITIALIZER;
static DlHlSeg *g_hl_seg;
static int g_hl_nseg, g_hl_n;
static char (*g_hl_name)[96];
static int *g_hl_prio;

void display_list_highlights_set(const char *const *names, const int *prios, int nh, const uint32_t *seg, int nseg)
{
    pthread_mutex_lock(&g_hl_mu);
    {
        /* (what is set, not that it was: a page's selection is set again at each turn) */
        static uint64_t last_;
        uint64_t h_ = 1469598103934665603ull;
#define HL_MIX(p_, n_) do { const unsigned char *b_ = (const unsigned char *)(p_); for (size_t z_ = 0; z_ < (size_t)(n_); z_++) h_ = (h_ ^ b_[z_]) * 1099511628211ull; } while (0)
        HL_MIX(&nh, sizeof nh); HL_MIX(&nseg, sizeof nseg);
        for (int i = 0; i < nh; i++) { const char *nm_ = names && names[i] ? names[i] : ""; HL_MIX(nm_, strlen(nm_) + 1); int pr_ = prios ? prios[i] : 0; HL_MIX(&pr_, sizeof pr_); }
        if (seg && nseg > 0) HL_MIX(seg, (size_t)nseg * 4 * sizeof(uint32_t));
#undef HL_MIX
        if (h_ != last_) { last_ = h_; g_hl_gen++; }
    }
    free(g_hl_seg); free(g_hl_name); free(g_hl_prio);
    g_hl_seg = NULL; g_hl_name = NULL; g_hl_prio = NULL; g_hl_nseg = g_hl_n = 0;
    if (nh > 0 && nseg > 0) {
        g_hl_seg = (DlHlSeg *)malloc((size_t)nseg * sizeof(DlHlSeg));
        g_hl_name = (char (*)[96])calloc((size_t)nh, 96);
        g_hl_prio = (int *)calloc((size_t)nh, sizeof(int));
        if (g_hl_seg && g_hl_name && g_hl_prio) {
            for (int i = 0; i < nh; i++) { snprintf(g_hl_name[i], 96, "%s", names[i] ? names[i] : ""); g_hl_prio[i] = prios ? prios[i] : 0; }
            for (int i = 0; i < nseg; i++) {
                g_hl_seg[i].hl = seg[4 * i]; g_hl_seg[i].node = seg[4 * i + 1];
                g_hl_seg[i].s16 = seg[4 * i + 2]; g_hl_seg[i].e16 = seg[4 * i + 3];
            }
            g_hl_nseg = nseg; g_hl_n = nh;
        }
    }
    pthread_mutex_unlock(&g_hl_mu);
}

/* (a highlight's non-empty segment in text node store id sid) */
static bool dl_hl_node_has(uint32_t sid)
{
    bool got = false;
    pthread_mutex_lock(&g_hl_mu);
    for (int k = 0; k < g_hl_nseg && !got; k++) got = g_hl_seg[k].node == sid && g_hl_seg[k].e16 > g_hl_seg[k].s16;
    pthread_mutex_unlock(&g_hl_mu);
    return got;
}

/* (the caret script placed in text node store id sid: its UTF-16 offset; false: not there) */
static bool dl_caret_in(uint32_t sid, uint32_t *off16)
{
    bool got = false;
    pthread_mutex_lock(&g_hl_mu);
    for (int k = 0; k < g_hl_nseg && !got; k++) {
        const DlHlSeg *g = &g_hl_seg[k];
        if ((int)g->hl < g_hl_n && g->node == sid && !strcmp(g_hl_name[g->hl], "\001caret")) { *off16 = g->s16; got = true; }
    }
    pthread_mutex_unlock(&g_hl_mu);
    return got;
}

/* (the selection's caret in one of box i's text children) */
static bool dl_caret_child(LayoutContext *ctx, int i)
{
    for (int c = ctx->tree.nodes[i].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
        const HtmlNode *cn = css_layout_box_node(ctx, c);
        uint32_t o16;
        if (cn && cn->type == HTML_NODE_TEXT && cn->store_id && dl_caret_in(cn->store_id, &o16)) return true;
    }
    return false;
}

/* (a UTF-16 offset in a text node's own text as a byte offset in the text
 * the layout painted: white space it collapsed skipped) */
static size_t dl_hl_painted_at(const char *raw, const char *painted, uint32_t off16)
{
    size_t i = 0, j = 0, pn = strlen(painted);
    uint32_t u = 0;
    while (raw[i] && u < off16) {
        unsigned char c = (unsigned char)raw[i];
        size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        u += n == 4 ? 2 : 1;
        bool ws = c == ' ' || c == 9 || c == 10 || c == 13 || c == 12;
        if (j < pn && !memcmp(raw + i, painted + j, n)) { i += n; j += n; continue; }
        if (ws && j < pn && painted[j] == ' ') { i += n; j += 1; continue; }   /* (a newline or tab painted as a space) */
        if (ws) { i += n; continue; }   /* (collapsed away) */
        unsigned char pc = (unsigned char)painted[j];
        size_t pnn = pc < 0x80 ? 1 : pc < 0xE0 ? 2 : pc < 0xF0 ? 3 : 4;
        /* (a combining mark the casing dropped: none painted for it) */
        bool rmark = n == 2 && c >= 0xCC && c <= 0xCD;   /* (U+0300..U+036F) */
        bool pmark = pnn == 2 && pc >= 0xCC && pc <= 0xCD;
        if (rmark && !pmark) { i += n; continue; }
        /* (sharp s in capitals: two letters painted) */
        if (n == 2 && c == 0xC3 && (unsigned char)raw[i + 1] == 0x9F && j + 1 < pn && painted[j] == 'S' && painted[j + 1] == 'S') { i += n; j += 2; continue; }
        i += n;
        if (j < pn) j += pnn;
    }
    return j > pn ? pn : j;
}

typedef struct { int set_c, set_bg, bg_cur; double c[4], bg[4]; char rc[160], rbg[160]; int nv; char vn[8][48], vv[8][160];
                 const LayoutContext *ctx; int el;
                 char rtd[160];                      /* (text-decoration as declared) */
                 unsigned char td_lines, td_style;   /* (its lines and style; td_c its color, set when td_cset) */
                 int td_cset; double td_c[4];
                 char rtdc[160], rtds[32], rth[64], ruo[64];   /* (decoration color, style, thickness, underline offset as declared) */
                 int th_set, uo_set; double th, uo;
                 char rtsh[256];                     /* (text-shadow as declared) */
                 char rfill[96], rstroke[96];        /* (SVG fill and stroke as declared) */
                 char rborder[160]; } DlHlStyle;     /* (border or border-color as declared: a button pseudo's) */
static void dl_hl_decl(void *ud, const char *prop, const char *value, bool important)
{
    (void)important;
    DlHlStyle *st = (DlHlStyle *)ud;
    if (prop[0] == 1) { st->nv = 0; return; }   /* (custom properties: only the element's own pseudo's) */
    if (prop[0] == '-' && prop[1] == '-') {
        int k = 0;
        while (k < st->nv && strcmp(st->vn[k], prop)) k++;
        if (k == st->nv && st->nv < 8) st->nv++;
        if (k < 8) { snprintf(st->vn[k], sizeof st->vn[k], "%s", prop); snprintf(st->vv[k], sizeof st->vv[k], "%s", value); }
        return;
    }
    if (!strcasecmp(prop, "text-decoration") || !strcasecmp(prop, "text-decoration-line")) snprintf(st->rtd, sizeof st->rtd, "%s", value);
    else if (!strcasecmp(prop, "text-decoration-color")) snprintf(st->rtdc, sizeof st->rtdc, "%s", value);
    else if (!strcasecmp(prop, "text-decoration-style")) snprintf(st->rtds, sizeof st->rtds, "%s", value);
    else if (!strcasecmp(prop, "text-decoration-thickness")) snprintf(st->rth, sizeof st->rth, "%s", value);
    else if (!strcasecmp(prop, "text-underline-offset")) snprintf(st->ruo, sizeof st->ruo, "%s", value);
    else if (!strcasecmp(prop, "color")) snprintf(st->rc, sizeof st->rc, "%s", value);
    else if (!strcasecmp(prop, "background-color") || !strcasecmp(prop, "background")) snprintf(st->rbg, sizeof st->rbg, "%s", value);
    else if (!strcasecmp(prop, "text-shadow")) snprintf(st->rtsh, sizeof st->rtsh, "%s", value);
    else if (!strcasecmp(prop, "fill")) snprintf(st->rfill, sizeof st->rfill, "%s", value);
    else if (!strcasecmp(prop, "stroke")) snprintf(st->rstroke, sizeof st->rstroke, "%s", value);
    else if (!strncasecmp(prop, "border", 6) && (!prop[6] || strstr(prop, "color") || !strcasecmp(prop, "border-top"))) snprintf(st->rborder, sizeof st->rborder, "%s", value);   /* (its longhands too: a color among them) */
}

static bool dl_hl_subst(const DlHlStyle *st, const char *in, char *out, size_t cap, int depth);
/* (a highlight's text-shadow over the text [s, e) at px: the last shadow
 * first; currentColor the piece's color cc; blurred ones through a blur filter) */
static bool dl_hl_shadows(DisplayList *dl, const DlHlStyle *st, TextShaper *font, const char *run_text, size_t s, size_t e,
                          float px, float y, float scale, float w, double fs, const float cc[4], float op)
{
    char v[256];
    if (!dl_hl_subst(st, st->rtsh, v, sizeof v, 0)) return true;
    float sx[4], sy[4], sb[4], sc[4][4];
    int n = 0;
    for (const char *p = v; *p && n < 4;) {
        char sh[160];
        size_t k = 0;
        int depth = 0;
        while (*p && (depth > 0 || *p != ',')) {
            if (*p == '(') depth++;
            else if (*p == ')') depth--;
            if (k + 1 < sizeof sh) sh[k++] = *p;
            p++;
        }
        sh[k] = 0;
        if (*p == ',') p++;
        double len[3] = { 0, 0, 0 };
        int nl = 0;
        float col[4] = { cc[0], cc[1], cc[2], cc[3] };
        for (const char *q = sh; *q;) {
            while (isspace((unsigned char)*q)) q++;
            if (!*q) break;
            char tok[96];
            size_t tl = 0;
            int dp = 0;
            while (*q && (dp > 0 || !isspace((unsigned char)*q))) {
                if (*q == '(') dp++;
                else if (*q == ')') dp--;
                if (tl + 1 < sizeof tok) tok[tl++] = *q;
                q++;
            }
            tok[tl] = 0;
            double c[4];
            bool num = isdigit((unsigned char)tok[0]) || ((tok[0] == '-' || tok[0] == '+' || tok[0] == '.') && tok[1]) || !strncasecmp(tok, "calc(", 5);
            if (num && nl < 3) len[nl++] = css_layout_hl_length(st->ctx, st->el, tok, fs);
            else if (!strcasecmp(tok, "currentcolor")) { col[0] = cc[0]; col[1] = cc[1]; col[2] = cc[2]; col[3] = cc[3]; }
            else if (css_color_parse(tok, c)) { col[0] = (float)(c[0] / 255.0); col[1] = (float)(c[1] / 255.0); col[2] = (float)(c[2] / 255.0); col[3] = (float)c[3] * op; }
        }
        if (nl < 2) continue;
        sx[n] = (float)len[0]; sy[n] = (float)len[1]; sb[n] = nl > 2 && len[2] > 0.0 ? (float)len[2] : 0.0f;
        memcpy(sc[n], col, sizeof col);
        n++;
    }
    for (int k = n - 1; k >= 0; k--) {
        if (sc[k][3] <= 0.0f) continue;
        int smi = -1;
        DisplayMask sm;
        if (sb[k] > 0.0f) {
            memset(&sm, 0, sizeof sm);
            sm.kind = 9;
            sm.image_handle = -1;
            float pad = sb[k] * 2.0f + 2.0f;
            sm.x = px + sx[k] - pad; sm.y = y + sy[k] - pad;
            sm.w = w + 2.0f * pad; sm.h = (float)fs * 1.5f + 2.0f * pad;
            sm.nstops = 1;
            sm.stop_pos[0] = 9.0f / 32.0f;
            sm.rx[0] = sb[k] / 2.0f;
            smi = dl_add_mask(dl, &sm);
            if (smi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, smi, &sm)) smi = -1;
        }
        if (!text_shaper_shape_span(font, run_text, s, e, px + sx[k], y + sy[k], scale, false, sc[k][0], sc[k][1], sc[k][2], sc[k][3], dl))
            return false;
        if (smi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, smi, &sm);
    }
    return true;
}

/* (a declared value with its var()s put in: the pseudo's own custom
 * properties, else the fallback; false: one unresolved) */
static bool dl_hl_subst(const DlHlStyle *st, const char *in, char *out, size_t cap, int depth)
{
    size_t o = 0;
    for (const char *p = in; *p; ) {
        if (!strncasecmp(p, "var(", 4) && depth < 8) {
            const char *q = p + 4;
            while (*q == ' ') q++;
            const char *n0 = q;
            while (*q && *q != ',' && *q != ')' && *q != ' ') q++;
            char name[48];
            snprintf(name, sizeof name, "%.*s", (int)(q - n0), n0);
            while (*q == ' ') q++;
            const char *fb = NULL, *end = q;
            int dp = 0;
            if (*q == ',') { fb = q + 1; }
            for (end = q; *end; end++) {
                if (*end == '(') dp++;
                else if (*end == ')') { if (!dp) break; dp--; }
            }
            char rep[160] = "";
            int k = 0;
            while (k < st->nv && strcmp(st->vn[k], name)) k++;
            const char *ev = k < st->nv ? NULL : css_layout_custom_prop(st->ctx, st->el, name);
            if (k < st->nv) {
                if (!dl_hl_subst(st, st->vv[k], rep, sizeof rep, depth + 1)) return false;
            } else if (ev) {
                if (!dl_hl_subst(st, ev, rep, sizeof rep, depth + 1)) return false;
            } else if (fb) {
                char f[160];
                snprintf(f, sizeof f, "%.*s", (int)(end - fb), fb);
                if (!dl_hl_subst(st, f, rep, sizeof rep, depth + 1)) return false;
            } else return false;
            for (const char *r = rep; *r && o + 1 < cap; r++) out[o++] = *r;
            p = *end ? end + 1 : end;
            continue;
        }
        if (o + 1 < cap) out[o++] = *p;
        p++;
    }
    out[o] = 0;
    return true;
}

static void dl_hl_finish(DlHlStyle *st, double fs)
{
    char v[160];
    double c[4];
    /* (light-dark(): the originating element's color scheme) */
    g_css_ld_dark = st->ctx && st->el >= 0 && st->el < st->ctx->tree.count && st->ctx->boxes[st->el].s ? st->ctx->boxes[st->el].s->cs_dark : 0;
    if (st->rtdc[0] && dl_hl_subst(st, st->rtdc, v, sizeof v, 0) && css_color_parse(v, c)) { memcpy(st->td_c, c, sizeof c); st->td_cset = 1; }
    if (st->rtds[0] && dl_hl_subst(st, st->rtds, v, sizeof v, 0)) {
        static const char *const sk2[] = { "solid", "double", "dotted", "dashed", "wavy" };
        for (int k = 0; k < 5; k++) if (!strcasecmp(v, sk2[k])) st->td_style = (unsigned char)k;
    }
    if (st->rth[0] && dl_hl_subst(st, st->rth, v, sizeof v, 0) && strcasecmp(v, "auto") && strcasecmp(v, "from-font")) {
        st->th = css_layout_hl_length(st->ctx, st->el, v, fs);
        st->th_set = 1;
    }
    if (st->ruo[0] && dl_hl_subst(st, st->ruo, v, sizeof v, 0) && strcasecmp(v, "auto")) {
        st->uo = css_layout_hl_length(st->ctx, st->el, v, fs);
        st->uo_set = 1;
    }
    /* (currentcolor: the color the layers below come to, so none of its own) */
    /* (currentcolor: the color the layers below come to, so none of its own) */
    if (st->rc[0] && dl_hl_subst(st, st->rc, v, sizeof v, 0) && strcasecmp(v, "currentcolor") && css_color_parse(v, c)) { memcpy(st->c, c, sizeof c); st->set_c = 1; }
    else if (st->rc[0] && dl_hl_subst(st, st->rc, v, sizeof v, 0) && !strcasecmp(v, "initial")) { st->c[0] = st->c[1] = st->c[2] = 0.0; st->c[3] = 1.0; st->set_c = 1; }   /* (initial: CanvasText) */
    if (st->rbg[0] && dl_hl_subst(st, st->rbg, v, sizeof v, 0) && css_color_parse(v, c)) { memcpy(st->bg, c, sizeof c); st->set_bg = 1; }
    else if (st->rbg[0] && dl_hl_subst(st, st->rbg, v, sizeof v, 0) && !strcasecmp(v, "currentcolor")) { st->set_bg = 1; st->bg_cur = 1; }   /* (the color below it) */
    if (st->rtd[0] && dl_hl_subst(st, st->rtd, v, sizeof v, 0)) {
        /* (the lines, a style keyword, a color: the shorthand's tokens) */
        static const char *const sk[] = { "solid", "double", "dotted", "dashed", "wavy" };
        for (char *tok = strtok(v, " \t"); tok; tok = strtok(NULL, " \t")) {
            if (!strcasecmp(tok, "underline")) st->td_lines |= 1;
            else if (!strcasecmp(tok, "line-through")) st->td_lines |= 2;
            else if (!strcasecmp(tok, "overline")) st->td_lines |= 4;
            else {
                bool kw = false;
                for (int k = 0; k < 5; k++) if (!strcasecmp(tok, sk[k])) { st->td_style = (unsigned char)k; kw = true; }
                if (!kw && strcasecmp(tok, "none") && css_color_parse(tok, c)) { memcpy(st->td_c, c, sizeof c); st->td_cset = 1; }
                else if (!kw && (isdigit((unsigned char)tok[0]) || tok[0] == '.' || !strncasecmp(tok, "calc(", 5))) {   /* (a thickness) */
                    st->th = css_layout_hl_length(st->ctx, st->el, tok, fs);
                    st->th_set = 1;
                }
            }
        }
    }
}

/* (an SVG text node all under a highlight: its color, the highest priority one's that says one) */
static bool dl_svg_text_hl(LayoutContext *ctx, int dom_el, HtmlNode *tn, double rgba[4], char *tsh, size_t tcap)
{
    if (tsh && tcap) tsh[0] = 0;
    t_hl_fill[0] = t_hl_stroke[0] = 0;
    if (!ctx || !tn || !tn->store_id) return false;
    uint32_t len16 = 0;
    for (uint32_t q = 0; q < tn->text_len; q++) { unsigned char ch = (unsigned char)tn->text_content[q]; if ((ch & 0xC0) != 0x80) len16 += ch >= 0xF0 ? 2 : 1; }
    char name[104] = "";
    int best = -2147483647;
    pthread_mutex_lock(&g_hl_mu);
    for (int k = 0; k < g_hl_nseg; k++) {
        const DlHlSeg *g = &g_hl_seg[k];
        if (g->node != tn->store_id || g->hl >= (uint32_t)g_hl_n || g->s16 > 0 || g->e16 < len16) continue;
        const char *hn = g_hl_name[g->hl];
        if (hn[0] == 1 && strcmp(hn + 1, "selection")) continue;
        int pr = g_hl_prio[g->hl];
        if (pr < best) continue;
        best = pr;
        if (hn[0] == 1) snprintf(name, sizeof name, "selection");
        else snprintf(name, sizeof name, "highlight(%s)", hn);
    }
    pthread_mutex_unlock(&g_hl_mu);
    if (!name[0]) return false;
    DlHlStyle *st = (DlHlStyle *)calloc(1, sizeof *st);
    if (!st) return false;
    st->ctx = ctx;
    st->el = -1;
    css_hl_marks = true;
    css_layout_highlight_cascade(ctx, dom_el, name, dl_hl_decl, st);
    css_hl_marks = false;
    dl_hl_finish(st, 16.0);
    bool got = st->set_c;
    if (got) memcpy(rgba, st->c, sizeof st->c);
    if (tsh && tcap && st->rtsh[0] && !dl_hl_subst(st, st->rtsh, tsh, tcap, 0)) tsh[0] = 0;
    if (st->rfill[0] && !dl_hl_subst(st, st->rfill, t_hl_fill, sizeof t_hl_fill, 0)) t_hl_fill[0] = 0;
    if (st->rstroke[0] && !dl_hl_subst(st, st->rstroke, t_hl_stroke, sizeof t_hl_stroke, 0)) t_hl_stroke[0] = 0;
    free(st);
    return got;
}

/* (custom highlights over replaced box i: each one's background over it, the lowest priority first) */
static void dl_hl_replaced(DisplayList *dl, LayoutContext *ctx, int i, HtmlNode *node, float op)
{
    if (!g_hl_nseg || !node || !node->store_id) return;
    enum { MAXP = 16 };
    int prio[MAXP], np = 0;
    char names[MAXP][104];
    pthread_mutex_lock(&g_hl_mu);
    for (int k = 0; k < g_hl_nseg && np < MAXP; k++) {
        if (g_hl_seg[k].node != node->store_id || g_hl_seg[k].hl >= (uint32_t)g_hl_n || g_hl_seg[k].e16 <= g_hl_seg[k].s16) continue;
        const char *hn = g_hl_name[g_hl_seg[k].hl];
        if (hn[0] == 1 && strcmp(hn + 1, "selection")) continue;   /* (the caret: not here) */
        prio[np] = g_hl_prio[g_hl_seg[k].hl];
        if (hn[0] == 1) snprintf(names[np], sizeof names[np], "selection");   /* (selected whole: its ::selection over it) */
        else snprintf(names[np], sizeof names[np], "highlight(%s)", hn);
        np++;
    }
    pthread_mutex_unlock(&g_hl_mu);
    if (!np) return;
    for (int p = 1; p < np; p++)
        for (int q = p; q > 0 && prio[q - 1] > prio[q]; q--) {
            int t = prio[q]; prio[q] = prio[q - 1]; prio[q - 1] = t;
            char tn[104]; memcpy(tn, names[q], sizeof tn); memcpy(names[q], names[q - 1], sizeof tn); memcpy(names[q - 1], tn, sizeof tn);
        }
    const LayoutBox *box = &ctx->boxes[i];
    int dom = ctx->tree.nodes[i].dom_node_idx;
    if (dom < 0) return;
    /* (currentcolor: the color the layers below come to, the element's own at first) */
    double cur[4] = { box->s->color_r * 255.0, box->s->color_g * 255.0, box->s->color_b * 255.0, box->s->color_a };
    for (int k = 0; k < np; k++) {
        DlHlStyle *st = (DlHlStyle *)calloc(1, sizeof *st);
        if (!st) return;
        st->ctx = ctx;
        st->el = i;
        css_hl_marks = true;
        css_layout_highlight_cascade(ctx, dom, names[k], dl_hl_decl, st);
        css_hl_marks = false;
        dl_hl_finish(st, box->s->font_size > 0.0 ? box->s->font_size : 16.0);
        if (st->set_bg) {
            const double *bg = st->bg_cur ? cur : st->bg;
            display_list_add_rect(dl, (float)box->x, (float)box->y, (float)box->width, (float)box->height,
                                  (float)(bg[0] / 255.0), (float)(bg[1] / 255.0), (float)(bg[2] / 255.0), (float)bg[3] * op * (!strcmp(names[k], "selection") ? 0.5f : 1.0f));   /* (the selection: the content shining through, as browsers tint it) */
        }
        if (st->set_c) memcpy(cur, st->c, sizeof cur);
        free(st);
    }
}

/* (a text fragment [start, end) of box i's painted text, with the custom
 * highlights over it: the highlighted pieces' backgrounds, each piece in its
 * color; false: none over it, nothing drawn) */
/* (the display list indices of the highlight backgrounds painted for the line: no text-shadow copies them) */
static __thread int t_hlbg[64];
static __thread int t_hlbg_n;
static bool dl_highlight_frag(DisplayList *dl, LayoutContext *ctx, int i, HtmlNode *node, TextShaper *font, const char *run_text,
                              size_t start, size_t end, float x, float y, float scale, bool rtl, float r, float g, float b, float a,
                              float op, bool *ok)
{
    *ok = true;
    if (!g_hl_nseg || !node || !node->store_id || rtl) return false;
    enum { MAXP = 32 };
    size_t ps[MAXP], pe[MAXP];
    int ph[MAXP], prio[MAXP], np = 0;
    char names[MAXP][104];
    /* (case-transformed: offsets are in the DOM's own text) */
    const char *raw = (ctx->boxes[i].s->text_transform & 3) && node->text_content ? node->text_content : css_layout_node_text(ctx, node);
    /* (a pseudo-element's copy of a document text's start: offsets over the whole of that text) */
    if (ctx->tree.nodes[i].dom_node_idx >= LAYOUT_PSEUDO_DOM0) { static __thread char rb_[4096]; uint32_t dl_ = 0; const char *dt_ = dom_text(node->store_id, &dl_); if (dt_ && dl_ < sizeof rb_) { memcpy(rb_, dt_, dl_); rb_[dl_] = 0; raw = rb_; } }
    pthread_mutex_lock(&g_hl_mu);
    for (int k = 0; k < g_hl_nseg && np < MAXP; k++) {
        if (g_hl_seg[k].node != node->store_id || g_hl_seg[k].hl >= (uint32_t)g_hl_n) continue;
        size_t s = raw ? dl_hl_painted_at(raw, run_text, g_hl_seg[k].s16) : 0;
        size_t e = raw ? dl_hl_painted_at(raw, run_text, g_hl_seg[k].e16) : 0;
        if (s < start) s = start;
        if (e > end) e = end;
        if (e <= s) continue;
        ps[np] = s; pe[np] = e; ph[np] = (int)g_hl_seg[k].hl; prio[np] = g_hl_prio[g_hl_seg[k].hl];
        const char *hn = g_hl_name[g_hl_seg[k].hl];
        if (hn[0] == 1) snprintf(names[np], sizeof names[np], "%s", hn + 1);   /* (the selection: its own pseudo) */
        else snprintf(names[np], sizeof names[np], "highlight(%s)", hn);
        np++;
    }
    pthread_mutex_unlock(&g_hl_mu);
    if (!np) return false;
    /* (the element's highlight styles) */
    int par = ctx->tree.nodes[i].parent_idx;
    /* (past anonymous boxes: the element the text is in) */
    while (par >= 0) {
        const HtmlNode *pn = css_layout_box_node(ctx, par);
        if (pn && pn->type == HTML_NODE_ELEMENT && ctx->tree.nodes[par].dom_node_idx >= 0 && !(pn->tag_name && pn->tag_name[0] == ':' && pn->tag_name[1] == ':')) break;   /* (past a ::first-line box too) */
        par = ctx->tree.nodes[par].parent_idx;
    }
    int dom = par >= 0 ? ctx->tree.nodes[par].dom_node_idx : -1;
    DlHlStyle st[MAXP];
    for (int k = 0; k < np; k++) {
        memset(&st[k], 0, sizeof st[k]);
        st[k].ctx = ctx;
        st[k].el = par;
        css_hl_marks = true;
        if (dom >= 0) css_layout_highlight_cascade(ctx, dom, names[k], dl_hl_decl, &st[k]);
        css_hl_marks = false;
        dl_hl_finish(&st[k], ctx->boxes[i].s->font_size > 0.0 ? ctx->boxes[i].s->font_size : 16.0);
        /* (color: inherit: the parent element's same highlight's, up to one that says) */
        if (!st[k].set_c && !strcasecmp(st[k].rc, "inherit")) {
            for (int q = par >= 0 ? ctx->tree.nodes[par].parent_idx : -1, guard = 0; q >= 0 && guard < 64; q = ctx->tree.nodes[q].parent_idx, guard++) {
                const HtmlNode *qn = css_layout_box_node(ctx, q);
                int qd = ctx->tree.nodes[q].dom_node_idx;
                if (!qn || qn->type != HTML_NODE_ELEMENT || qd < 0) continue;
                DlHlStyle *t = (DlHlStyle *)calloc(1, sizeof *t);
                if (!t) break;
                t->ctx = ctx;
                t->el = q;
                css_hl_marks = true;
                css_layout_highlight_cascade(ctx, qd, names[k], dl_hl_decl, t);
                css_hl_marks = false;
                dl_hl_finish(t, ctx->boxes[q].s->font_size > 0.0 ? ctx->boxes[q].s->font_size : 16.0);
                bool done = t->set_c || (t->rc[0] && strcasecmp(t->rc, "inherit"));
                if (t->set_c) { memcpy(st[k].c, t->c, sizeof st[k].c); st[k].set_c = 1; }
                free(t);
                if (done) break;
            }
        }
        if (!strcmp(names[k], "selection") && !st[k].set_bg && !st[k].set_c) {
            /* (no ::selection: the system's Highlight and HighlightText) */
            st[k].set_bg = st[k].set_c = 1;
            st[k].bg[0] = 181; st[k].bg[1] = 213; st[k].bg[2] = 255; st[k].bg[3] = 1;
            st[k].c[0] = st[k].c[1] = st[k].c[2] = 0; st[k].c[3] = 1;
        }
        if (!strcmp(names[k], "target-text") && !st[k].set_bg && !st[k].set_c) {
            /* (no ::target-text: Mark and MarkText) */
            st[k].set_bg = st[k].set_c = 1;
            st[k].bg[0] = 255; st[k].bg[1] = 255; st[k].bg[2] = 0; st[k].bg[3] = 1;
            st[k].c[0] = st[k].c[1] = st[k].c[2] = 0; st[k].c[3] = 1;
        }
    }
    /* (cut points: every piece's ends) */
    size_t cut[2 * MAXP + 2];
    int nc = 0;
    cut[nc++] = start;
    for (int k = 0; k < np; k++) { cut[nc++] = ps[k]; cut[nc++] = pe[k]; }
    cut[nc++] = end;
    for (int p = 1; p < nc; p++)
        for (int q = p; q > 0 && cut[q - 1] > cut[q]; q--) { size_t t = cut[q]; cut[q] = cut[q - 1]; cut[q - 1] = t; }
    char buf[1024];
    float va = 0.8f, vd = 0.2f, vg = 0.0f;
    text_shaper_vmetrics(font, &va, &vd, &vg);
    double fs = scale * 16.0;
    float hh = roundf(va * (float)fs) + roundf(vd * (float)fs);
    float hy = y, ly = y, lh = hh;   /* (ly, lh: the line's, for the selection) */
    if (ctx->boxes[i].s->writing_mode == 0) {
        /* (y the em box's top, centred in the line: the content area's from it) */
        double adv = 0.0, ca = css_layout_content_area(ctx, i, &adv);
        hy = (float)(y - (adv - fs) * 0.5 + floor((adv - ca) / 2.0));
        ly = (float)(y - (adv - fs) * 0.5);
        lh = (float)adv;
        if (lh < hh) { ly = hy; lh = hh; }
    }
    {
        /* (in an inline box, on its first line: that box's content area, as its background is) */
        int pi = ctx->tree.nodes[i].parent_idx;
        const LayoutBox *pb = pi >= 0 ? &ctx->boxes[pi] : NULL;
        if (pb && pb->s->display == CSS_DISPLAY_INLINE && !pb->s->inline_level && pb->height > 0.0) {
            float ct = (float)(pb->y + pb->s->border_top + pb->padding_top);
            float ch = (float)(pb->height - pb->s->border_top - pb->padding_top - pb->s->border_bottom - pb->padding_bottom);
            if (fabsf(y - ct) <= 4.0f && ch > 0.0f && fabsf(ch - hh) <= 3.0f) { hy = ct; hh = ch; ly = ct; lh = ch; }
        }
    }
    bool hl_sh_ = false;   /* (a highlight with a text-shadow: the plain text after the shadows, as before) */
    for (int k = 0; k < np; k++) if (st[k].rtsh[0]) hl_sh_ = true;
    for (int pass = t_hl_probe ? 2 : hl_sh_ ? 0 : -1; pass < 3; pass++) {   /* (the text under no highlight, backgrounds, shadows, the rest of the text) */
        for (int c = 0; c + 1 < nc; c++) {
            size_t s = cut[c], e = cut[c + 1];
            if (e <= s) continue;
            bool any = false;
            for (int k = 0; k < np; k++) if (ps[k] <= s && pe[k] >= e) any = true;
            if (pass == -1 || (pass == 2 && !any && !t_hl_probe && !hl_sh_)) {
                /* (under no highlight: first, the highlights' backgrounds over what of it overhangs into them) */
                if (pass == 2 || any) continue;
                size_t lu = s - start < sizeof buf - 1 ? s - start : sizeof buf - 1;
                memcpy(buf, run_text + start, lu);
                buf[lu] = 0;
                float wu = 0.0f, hu;
                text_shaper_measure(font, buf, &wu, &hu);
                if (!text_shaper_shape_span(font, run_text, s, e, x + wu * scale, y, scale, false, r, g, b, a, dl)) { *ok = false; return true; }
                continue;
            }
            size_t l0 = s - start < sizeof buf - 1 ? s - start : sizeof buf - 1;
            memcpy(buf, run_text + start, l0);
            buf[l0] = 0;
            float w0 = 0.0f, w1 = 0.0f, hgt;
            text_shaper_measure(font, buf, &w0, &hgt);
            float px = x + w0 * scale;
            if (pass == 0) {
                /* (backgrounds first, every highlight's, in registry order) */
                if (!any) continue;
                size_t l1 = e - start < sizeof buf - 1 ? e - start : sizeof buf - 1;
                memcpy(buf, run_text + start, l1);
                buf[l1] = 0;
                text_shaper_measure(font, buf, &w1, &hgt);
                int ord[MAXP];
                for (int k = 0; k < np; k++) ord[k] = k;
                for (int p2 = 1; p2 < np; p2++)   /* (lowest priority first, then registry order) */
                    for (int q = p2; q > 0 && (prio[ord[q - 1]] > prio[ord[q]] || (prio[ord[q - 1]] == prio[ord[q]] && ph[ord[q - 1]] > ph[ord[q]])); q--) {
                        int t = ord[q]; ord[q] = ord[q - 1]; ord[q - 1] = t;
                    }
                float uc[4] = { r, g, b, a };   /* (the text's color as the layers so far leave it) */
                for (int kk = 0; kk < np; kk++) {
                    int k = ord[kk];
                    if (!(ps[k] <= s && pe[k] >= e)) continue;
                    if (st[k].set_bg && (ctx->boxes[i].s->writing_mode == 0 || !strcmp(names[k], "selection"))) {   /* (vertical: the selection's, in the run's turned frame; custom highlights not yet, the vertical caret isn't drawn either) */
                        /* (on whole pixels, as inline boxes' backgrounds are) */
                        bool sel_ = !strcmp(names[k], "selection");
                        float rx = px, ry = sel_ ? ly : hy, rw = (w1 - w0) * scale, rh = sel_ ? lh : hh;
                        if (ctx->boxes[i].s->writing_mode == 0) snap_rect(&rx, &ry, &rw, &rh);   /* (vertical: in the turned frame, not snapped there) */
                        if (t_hlbg_n < 64) t_hlbg[t_hlbg_n++] = dl->count;
                        if (st[k].bg_cur && st[k].set_c) display_list_add_rect(dl, rx, ry, rw, rh, (float)(st[k].c[0] / 255.0), (float)(st[k].c[1] / 255.0), (float)(st[k].c[2] / 255.0), (float)st[k].c[3] * op);   /* (its own color) */
                        else if (st[k].bg_cur) display_list_add_rect(dl, rx, ry, rw, rh, uc[0], uc[1], uc[2], uc[3]);
                        else display_list_add_rect(dl, rx, ry, rw, rh, (float)(st[k].bg[0] / 255.0), (float)(st[k].bg[1] / 255.0),
                                                   (float)(st[k].bg[2] / 255.0), (float)st[k].bg[3] * op);
                    }
                    if (st[k].set_c) { uc[0] = (float)(st[k].c[0] / 255.0); uc[1] = (float)(st[k].c[1] / 255.0); uc[2] = (float)(st[k].c[2] / 255.0); uc[3] = (float)st[k].c[3] * op; }
                }
                continue;
            }
            /* (the color of the topmost highlight that sets one: highest priority, then the later) */
            float cr = r, cg = g, cb = b, ca = a;
            int best = -1;
            for (int k = 0; k < np; k++)
                if (ps[k] <= s && pe[k] >= e && st[k].set_c && (best < 0 || prio[k] > prio[best] || (prio[k] == prio[best] && ph[k] >= ph[best]))) best = k;
            if (best >= 0) {
                cr = (float)(st[best].c[0] / 255.0); cg = (float)(st[best].c[1] / 255.0);
                cb = (float)(st[best].c[2] / 255.0); ca = (float)st[best].c[3] * op;
            }
            if (t_hl_probe) {
                /* (finding only: where a color covers the text, for its decorations) */
                if (best >= 0 && t_hls_n < 32) {
                    size_t l1 = e - start < sizeof buf - 1 ? e - start : sizeof buf - 1;
                    memcpy(buf, run_text + start, l1);
                    buf[l1] = 0;
                    text_shaper_measure(font, buf, &w1, &hgt);
                    t_hls_x0[t_hls_n] = px; t_hls_x1[t_hls_n] = x + w1 * scale;
                    t_hls_c[t_hls_n][0] = cr; t_hls_c[t_hls_n][1] = cg; t_hls_c[t_hls_n][2] = cb; t_hls_c[t_hls_n][3] = ca;
                    t_hls_n++;
                }
                continue;
            }
            if (pass == 1) {
                /* (each highlight's text-shadow that sets one, in their paint order: the lowest first) */
                int ord_[16], no_ = 0;
                for (int k = 0; k < np && no_ < 16; k++)
                    if (ps[k] <= s && pe[k] >= e && st[k].rtsh[0]) ord_[no_++] = k;
                if (!no_) continue;
                for (int u = 1; u < no_; u++)
                    for (int v = u; v > 0; v--) {
                        int a_ = ord_[v - 1], b_ = ord_[v];
                        if (prio[a_] < prio[b_] || (prio[a_] == prio[b_] && ph[a_] <= ph[b_])) break;
                        ord_[v - 1] = b_; ord_[v] = a_;
                    }
                size_t l1 = e - start < sizeof buf - 1 ? e - start : sizeof buf - 1;
                memcpy(buf, run_text + start, l1);
                buf[l1] = 0;
                text_shaper_measure(font, buf, &w1, &hgt);
                float cc[4] = { cr, cg, cb, ca };
                for (int u = 0; u < no_; u++)
                    if (!dl_hl_shadows(dl, &st[ord_[u]], font, run_text, s, e, px, y, scale, (w1 - w0) * scale, fs, cc, op)) { *ok = false; return true; }
                continue;
            }
            /* (the highlights' decorations: under- and overlines beneath the text, line-throughs over it) */
            float pw = 0.0f, ul_pos = 0.1f, ul_th = 0.05f, st_pos = 0.3f, st_th = 0.05f;
            bool any_td = false;
            for (int k = 0; k < np; k++) if (ps[k] <= s && pe[k] >= e && st[k].td_lines) any_td = true;
            if (any_td) {
                size_t l1 = e - start < sizeof buf - 1 ? e - start : sizeof buf - 1;
                memcpy(buf, run_text + start, l1);
                buf[l1] = 0;
                text_shaper_measure(font, buf, &w1, &hgt);
                pw = (w1 - w0) * scale;
                text_shaper_deco_metrics(font, &ul_pos, &ul_th, &st_pos, &st_th);
            }
            float by = y + va * (float)fs, th = roundf(ul_th * (float)fs);   /* (the baseline unrounded, as the plain decorations take it) */
            if (th < 1.0f) th = 1.0f;
            int hd_a = dl->count;   /* (its under- and overlines, for skip-ink) */
            for (int k = 0; any_td && k < np; k++) {
                if (!(ps[k] <= s && pe[k] >= e) || !(st[k].td_lines & 5)) continue;
                float dc[4] = { cr, cg, cb, ca };
                if (st[k].td_cset) { dc[0] = (float)(st[k].td_c[0] / 255.0); dc[1] = (float)(st[k].td_c[1] / 255.0); dc[2] = (float)(st[k].td_c[2] / 255.0); dc[3] = (float)st[k].td_c[3] * op; }
                float tk = st[k].th_set ? floorf((float)st[k].th + 0.001f) : th;   /* (a length: down to whole pixels, as the plain ones) */
                if (tk < 1.0f) tk = 1.0f;
                const LayoutStyle *hs_ = ctx->boxes[i].s;
                float uo_ = st[k].uo_set ? (float)st[k].uo : 0.0f;
                if (hs_->writing_mode == 2 && hs_->text_orient != 2 && !hs_->ul_under && !hs_->ul_right) uo_ = -uo_;   /* (vertical-lr: as the plain underline) */
                float uy = st[k].uo_set ? by + uo_ : by + ul_pos * (float)fs;
                if (st[k].td_lines & 1) dl_deco_line(dl, px, px + pw, roundf(uy), tk, st[k].td_style, dc);
                if (st[k].td_lines & 4) dl_deco_line(dl, px, px + pw, roundf(by - va * (float)fs - (tk > th ? tk - th : 0.0f)), tk, st[k].td_style, dc);   /* (a thicker one grows up) */
            }
            int hd_b = dl->count;
            if (!text_shaper_shape_span(font, run_text, s, e, px, y, scale, false, cr, cg, cb, ca, dl)) { *ok = false; return true; }
            if (hd_b > hd_a && ctx->boxes[i].s->tdsi != 1 && ctx->boxes[i].s->writing_mode == 0) dl_skip_ink(dl, hd_a, hd_b, hd_b, dl->count);
            for (int k = 0; any_td && k < np; k++) {
                if (!(ps[k] <= s && pe[k] >= e) || !(st[k].td_lines & 2)) continue;
                float dc[4] = { cr, cg, cb, ca };
                if (st[k].td_cset) { dc[0] = (float)(st[k].td_c[0] / 255.0); dc[1] = (float)(st[k].td_c[1] / 255.0); dc[2] = (float)(st[k].td_c[2] / 255.0); dc[3] = (float)st[k].td_c[3] * op; }
                float tk = st[k].th_set ? floorf((float)st[k].th + 0.001f) : th;   /* (a length: down to whole pixels, as the plain ones) */
                if (tk < 1.0f) tk = 1.0f;
                dl_deco_line(dl, px, px + pw, roundf(by - st_pos * (float)fs - (tk > th ? tk - th : 0.0f) / 2.0f), tk, st[k].td_style, dc);
            }
        }
    }
    return true;
}

/* (emphasis marks on a ruby's base go beyond its annotations on their side: how fside) */
static float dl_emph_ruby(const LayoutContext *ctx, int i)
{
    const LayoutStyle *s = ctx->boxes[i].s;
    bool vert = s->writing_mode != 0;
    bool fside = vert ? !s->te_left : css_layout_te_under(ctx, i);   /* (the side: right or bottom) */
    double best = 0.0;
    for (int p = ctx->tree.nodes[i].parent_idx, g = 0; p >= 0 && g < 32; p = ctx->tree.nodes[p].parent_idx, g++) {
        const LayoutBox *wb = &ctx->boxes[p];
        if (wb->s->display != CSS_DISPLAY_INLINE) break;
        if (wb->s->ruby_role != 6 || !wb->s->ruby_first) continue;
        double w0 = vert ? wb->x : wb->y, w1 = w0 + (vert ? wb->width : wb->height);
        int a = wb->s->ruby_first - 1;
        for (int k = 0; a >= 0 && a < ctx->tree.count && k < 16; a = ctx->boxes[a].s->ruby_next - 1, k++) {
            const LayoutBox *ab = &ctx->boxes[a];
            if (ab->s->display == CSS_DISPLAY_NONE) continue;
            double a0 = vert ? ab->x : ab->y, a1 = a0 + (vert ? ab->width : ab->height);
            if (fside ? (a0 + a1) / 2.0 <= (w0 + w1) / 2.0 : (a0 + a1) / 2.0 >= (w0 + w1) / 2.0) continue;
            double d = fside ? a1 - w1 : w0 - a0;
            if (d > best) best = d;
        }
    }
    return (float)best;
}

/* (an ellipsis string of mixed directions: its runs in visual order from x) */
static bool dl_ellipsis_span(TextShaper *f, const char *s, float x, float y, float scale, int base, float r, float g, float b,
                             float a, DisplayList *dl)
{
    uint32_t cps[48], off[49];
    uint8_t lv[48];
    int ord[48], n = 0;
    bool rl = false;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n < 48) {
        off[n] = (uint32_t)(p - (const unsigned char *)s);
        uint32_t c = *p;
        int k = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4, j = 1;
        c = k == 1 ? c : k == 2 ? (c & 0x1F) : k == 3 ? (c & 0x0F) : (c & 0x07);
        for (; j < k && (p[j] & 0xC0) == 0x80; j++) c = c << 6 | (p[j] & 0x3F);
        p += j;
        BidiClass bc = bidi_class(c);
        if (bc == BIDI_R || bc == BIDI_AL) rl = true;
        cps[n++] = c;
    }
    off[n] = (uint32_t)(p - (const unsigned char *)s);
    if (!rl || *p) return text_shaper_shape_span(f, s, 0, strlen(s), x, y, scale, false, r, g, b, a, dl);
    if (base < 0) base = bidi_first_strong_level(cps, n) > 0 ? 1 : 0;   /* (-1: its own, from its first strong character) */
    bidi_resolve(cps, n, base, lv);
    bidi_reorder(lv, n, ord);
    for (int k = 0; k < n;) {
        int j = k;   /* (a run: one level, neighbours in the text and on the line) */
        while (j + 1 < n && lv[ord[j + 1]] == lv[ord[k]] && ord[j + 1] == ord[j] + ((lv[ord[k]] & 1) ? -1 : 1)) j++;
        int lo = ord[k] < ord[j] ? ord[k] : ord[j], hi = ord[k] < ord[j] ? ord[j] : ord[k];
        if (!text_shaper_shape_span(f, s, off[lo], off[hi + 1], x, y, scale, (lv[ord[k]] & 1) != 0, r, g, b, a, dl)) return false;
        x += text_shaper_span_width(f, s, off[lo], off[hi + 1], scale);
        k = j + 1;
    }
    return true;
}
/* (a text box with fragments, under an inline box that draws a decoration line) */
static bool dl_frags_deco(const LayoutContext *ctx, int i)
{
    if (!ctx->text_frags || i >= ctx->text_frags_n || ctx->text_frags[i].n == 0) return false;
    for (int p = ctx->tree.nodes[i].parent_idx; p >= 0; p = ctx->tree.nodes[p].parent_idx) {
        const LayoutStyle *ps = ctx->boxes[p].s;
        if (ps->display != CSS_DISPLAY_INLINE) break;
        if (ps->text_decoration_set && ps->text_decoration) return true;
    }
    return false;
}
/* (a text box one of whose fragments an ellipsis follows) */
static bool dl_frags_ell(const LayoutContext *ctx, int i)
{
    const LayoutTextFragList *l = ctx->text_frags && i < ctx->text_frags_n ? &ctx->text_frags[i] : NULL;
    for (int q = 0; l && q < l->n; q++) if (l->f[q].ellipsis) return true;
    return false;
}
static __thread const LayoutStyle *t_te_clip;   /* (a box whose background is clipped to the text: transparent marks show its color) */
static void dl_emphasis_marks(DisplayList *dl, TextShaper *font, const LayoutBox *box, const char *text, size_t start,
                              size_t end, float x, float y, float scale, float op, float rs, bool under)
{
    const LayoutStyle *s = box->s;
    const char *mark = s->te_mark;
    if (s->te_shape && s->writing_mode != 0) mark = s->te_shape == 2 ? "\xEF\xB9\x86" : "\xEF\xB9\x85";
    double fs = s->font_size > 0.0 ? s->font_size : 16.0, mfs = fs / 2.0;
    float a = 0.8f, d = 0.2f, g = 0.0f;
    text_shaper_vmetrics(font, &a, &d, &g);
    double ra = round(a * mfs), rd = round(d * mfs), adv = text_shaper_normal_line_height(font, (float)mfs);
    if (!(adv > 0.5 * mfs)) adv = mfs * 1.2;
    double ca = round(a * fs) + round(d * fs);
    y -= (float)floor((ca - fs) / 4.0);   /* (from the em box's top to the content area's) */
    /* (vertical text, drawn in its line's axes: over the line is right in
     * vertical-rl and in vertical-lr, whose caller mirrors what is drawn;
     * left in sideways-lr; left or right says the side) */
    bool below = under;
    if (s->writing_mode != 0) {
        bool rl = s->writing_mode == 1 || s->writing_mode == 3 || s->writing_mode == 2;
        below = rl ? s->te_left : !s->te_left;
    }
    double my = below ? y + ca + rs + floor((adv - ra - rd) / 2.0) : y - rs - adv + floor((adv - ra - rd) / 2.0);
    float mw = 0.0f, mh = 0.0f;
    text_shaper_measure(font, mark, &mw, &mh);
    mw = (mw * scale - s->letter_spacing) / 2.0f;   /* (the mark alone, its spacing apart) */
    float c[4];
    if (s->te_color_set) {
        uint32_t v = s->te_rgba;
        c[0] = (float)((v >> 24) & 0xFF) / 255.0f; c[1] = (float)((v >> 16) & 0xFF) / 255.0f;
        c[2] = (float)((v >> 8) & 0xFF) / 255.0f; c[3] = (float)(v & 0xFF) / 255.0f * op;
    } else {
        c[0] = (float)s->color_r; c[1] = (float)s->color_g; c[2] = (float)s->color_b; c[3] = (float)s->color_a * op;
    }
    if (c[3] <= 0.0f && t_te_clip) {
        c[0] = (float)t_te_clip->background_color_r; c[1] = (float)t_te_clip->background_color_g; c[2] = (float)t_te_clip->background_color_b;
        c[3] = (float)t_te_clip->background_color_a * op;
    }
    char buf[512];
    size_t at = start;
    while (at < end) {
        size_t nx = at + 1;
        while (nx < end && ((unsigned char)text[nx] & 0xC0) == 0x80) nx++;
        unsigned char c0 = (unsigned char)text[at];
        bool skip = c0 < 0x80 && (c0 <= ' ' || c0 == 0x7F || (ispunct(c0) && !strchr("#%&@", c0)));   /* (those four take one) */
        if (!skip && c0 >= 0x80) skip = dl_no_emphasis(text + at, nx - at);
        if (!skip) {
            /* (the advance before it, and its own: in the text, what follows trimming a stop before it as drawn) */
            float w0 = at > start ? text_shaper_span_width(font, text, start, at, 1.0f) : 0.0f;
            float w1 = text_shaper_span_width(font, text, start, nx, 1.0f);
            (void)buf;
            float cx = x + (w0 + w1) * 0.5f * scale - s->letter_spacing * 0.5f;   /* (the spacing after it apart) */
            text_shaper_shape_to_display_list_scaled(font, mark, cx - mw * 0.5f, (float)my, scale / 2.0f, c[0], c[1], c[2], c[3], dl);
        }
        at = nx;
    }
}

static bool build_display_list_impl(LayoutContext *ctx, DisplayList *dl, float (*clip)[4], float (*off)[2]);
/* (box i is in the top layer: a modal dialog, a showing popover, or one's ::backdrop) */
static bool dl_top_layer_box(LayoutContext *ctx, int i)
{
    const HtmlNode *n = css_layout_box_node(ctx, i);
    if (!n) return false;
    if (n->tag_name && !strcmp(n->tag_name, "::backdrop")) return true;
    return n->type == HTML_NODE_ELEMENT && n->store_id && (dom_element_state(n->store_id) & (DOM_ST_POPOVER_OPEN | DOM_ST_MODAL));
}
/* (a containing block for what is positioned in it by a transform, filter, containment...: as layout_box_abs_cb has it) */
static bool dl_abs_cb(const LayoutContext *ctx, int p)
{
    const LayoutStyle *s = ctx->boxes[p].s;
    if (!s->abs_cb || ctx->tree.nodes[p].parent_idx < 0) return false;
    if (!(s->abs_cb & (unsigned short)~128u) && (s->table_role == 2 || s->table_role == 3 || s->table_role == 6 || s->ruby_int)) return false;
    if (s->display == CSS_DISPLAY_INLINE) return (s->abs_cb & (32 | 64 | 2048)) != 0;   /* (filters apply to an inline too, will-change: filter's too) */
    return s->display != CSS_DISPLAY_NONE;
}
static void dl_scroll_range(DisplayList *dl, int from, int mask_from, const float o[2]);

/* ---- Scrollers the GPU process moves (display_list.h DlScrollSlots) ----
 * As Chrome's compositor scrolls a scroller's layer: its content painted
 * past what shows, a slot of the frame's, the tab moving it at each step of
 * a scroll and the GPU process cutting it to the scroller, no list built
 * again for the step (a long Gemini chat's was 20 ms, the scroll 23 fps). */
DlScrollSlots g_dl_sslots;
static uint32_t g_dl_ss_block[16];
static int g_dl_ss_nblock;
void display_list_sslot_block(uint32_t el)
{
    for (int k = 0; k < g_dl_ss_nblock; k++) if (g_dl_ss_block[k] == el) return;
    if (g_dl_ss_nblock < 16) g_dl_ss_block[g_dl_ss_nblock++] = el;
}
int display_list_sslot_blocked(void) { return g_dl_ss_nblock; }
void display_list_sslot_unblock_all(void) { g_dl_ss_nblock = 0; }
static int dl_sslot_env(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("CYBER_SCROLL_SLOTS"); v = !(e && e[0] == '0'); }
    return v;
}
/* (a fixed box's containing block, as the paint walk finds it: -1 the viewport) */
static int dl_fixed_cb_box(LayoutContext *ctx, int i)
{
    if (dl_top_layer_box(ctx, i)) return -1;
    for (int q = ctx->tree.nodes[i].parent_idx; q >= 0; q = ctx->tree.nodes[q].parent_idx) {
        if (dl_paint_contained(&ctx->boxes[q]) || (ctx->boxes[q].s->abs_cb != 1024 && dl_abs_cb(ctx, q)) ||
            (ctx->tree.nodes[q].parent_idx < 0 && (ctx->boxes[q].s->abs_cb & 128u))) return q;
        if (dl_top_layer_box(ctx, q)) return -1;
    }
    return -1;
}
/* (CYBER_SSLOT_FIXED=1: a scroller with a fixed box in it a slot too, the box drawn apart.  Off: on Google Docs the
 * editor's slot was drawn but not moved, the document still until the scroll ended; unfinished) */
static int dl_sslot_fixed_env(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("CYBER_SSLOT_FIXED"); v = e && e[0] == '1'; }
    return v;
}
/* (the scrollers of ctx that can be: scrolling down, a scroller's size, outermost, nothing in them that
 * paints apart from their content (fixed, sticky, anchored, the top layer, positioned against what is
 * outside them, an animation's slot or layer); their boxes in out, how many) */
static int dl_sslots_pick(LayoutContext *ctx, const LayoutSlot *sl, int na, const int *cord, int *out, int **an_out)
{
    int n = ctx->tree.count, m = 0;
    *an_out = NULL;
    if (!dl_sslot_env() || !cord || na < 0 || na + 1 > 64) return 0;
    for (int i = 0; i < n && m < DL_SSLOT_MAX && na + m < 64; i++) {
        const LayoutBox *b = &ctx->boxes[i];
        if (!b->s || b->s->display == CSS_DISPLAY_NONE || i == ctx->tree.root_idx || ctx->tree.nodes[i].parent_idx < 0) continue;
        int oy = b->s->ovf_axv ? b->s->ovf_axv >> 4 : b->s->overflow_clip ? 4 : b->s->overflow;
        if ((oy != 2 && oy != 3) || b->height < 100.0 || b->width < 100.0 || b->mc_n > 0) continue;
        if (!css_layout_box_scrolls(ctx, i)) continue;
        double mx_, my_;
        css_layout_box_max(ctx, i, &mx_, &my_);
        { static int lg0 = -1; if (lg0 < 0) { const char *e_ = getenv("CYBER_SSLOT_LOG"); lg0 = e_ ? atoi(e_) : 0; } if (lg0 > 1) fprintf(stderr, "[sslot] candidate box %d %.0fx%.0f max %.0f\n", i, b->width, b->height, my_); }
        if (!(my_ > 0.0)) continue;
        const HtmlNode *hn = css_layout_box_node(ctx, i);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id || !hn->tag_name || !strcasecmp(hn->tag_name, "html") || !strcasecmp(hn->tag_name, "body")) continue;
        bool blk = false;
        for (int k = 0; k < g_dl_ss_nblock; k++) blk = blk || g_dl_ss_block[k] == hn->store_id;
        if (blk) continue;
        out[m++] = i;
    }
    if (!m) return 0;
    int *isS = (int *)malloc(((size_t)n + 1) * sizeof(int)), *an = (int *)malloc(((size_t)n + 1) * sizeof(int));
    if (!isS || !an) { free(isS); free(an); return 0; }
    for (int q = 0; q < n; q++) { isS[q] = -1; an[q] = -1; }
    for (int j = 0; j < m; j++) isS[out[j]] = j;
    for (int oi = 0; oi < n; oi++) {
        int q = cord[oi], p = ctx->tree.nodes[q].parent_idx;
        an[q] = p < 0 || p >= n ? -1 : isS[p] >= 0 ? isS[p] : an[p];
    }
    bool bad[DL_SSLOT_MAX];
    static int lg = -1;
    if (lg < 0) { const char *e_ = getenv("CYBER_SSLOT_LOG"); lg = e_ ? atoi(e_) : 0; }
    for (int j = 0; j < m; j++) bad[j] = an[out[j]] >= 0;   /* (in another: the outer one moves it) */
    for (int q = 0; q < n; q++) {
        int j = an[q];
        if (j < 0 || bad[j]) continue;
        const LayoutStyle *s = ctx->boxes[q].s;
        if (!s) continue;
        /* (a fixed box on the viewport: drawn where it is, apart from the slot (the walk); one whose containing block
         * is in the scroller: its content, moved with it; one contained outside it: not either) */
        bool fix_ok_ = false;
        if (s->position == CSS_POSITION_FIXED && dl_sslot_fixed_env() && !ctx->boxes[q].anc_used && !dl_top_layer_box(ctx, q)) {
            int cb_ = dl_fixed_cb_box(ctx, q);
            fix_ok_ = cb_ < 0 || an[cb_] == j || isS[cb_] == j;
        }
        if ((s->position == CSS_POSITION_FIXED && !fix_ok_) || ctx->boxes[q].anc_used || dl_top_layer_box(ctx, q)) {
            bad[j] = true;
            if (lg) { const HtmlNode *qn = css_layout_box_node(ctx, q); const char *qc_ = qn && qn->store_id ? dom_get_attr_str(qn->store_id, "class") : NULL; fprintf(stderr, "[sslot] box %d refused: <%s.%.50s> box %d pos %d anc %d %.0fx%.0f at %.0f,%.0f vis %d\n", out[j], qn && qn->tag_name ? qn->tag_name : "?", qc_ ? qc_ : "", q, (int)s->position, ctx->boxes[q].anc_used, ctx->boxes[q].width, ctx->boxes[q].height, ctx->boxes[q].x, ctx->boxes[q].y, (int)s->visibility); }
            continue;
        }
        if (s->position == CSS_POSITION_ABSOLUTE) {
            bool ok = false;
            for (int p = ctx->tree.nodes[q].parent_idx, d = 0; p >= 0 && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) {
                const LayoutBox *pb = &ctx->boxes[p];
                if (pb->s->position != CSS_POSITION_STATIC || dl_abs_cb(ctx, p) || dl_paint_contained(pb)) { ok = true; break; }
                if (p == out[j]) break;
            }
            if (!ok) { bad[j] = true; if (lg) fprintf(stderr, "[sslot] box %d refused: absolute box %d placed outside it\n", out[j], q); }
        }
    }
    for (int k = 0; k < na; k++) {
        int bx = sl[k].box;
        if (bx < 0 || bx >= n) continue;
        if (an[bx] >= 0) bad[an[bx]] = true;
        if (isS[bx] >= 0) bad[isS[bx]] = true;
    }
    const LayoutCompAnim *ca;
    int nca = css_layout_comp_anims(ctx, &ca);
    for (int k = 0; k < nca; k++) {
        int bx = ca[k].box;
        if (bx < 0 || bx >= n) continue;
        if (an[bx] >= 0) bad[an[bx]] = true;
        if (isS[bx] >= 0) bad[isS[bx]] = true;
    }
    free(isS);
    int w = 0, remap[DL_SSLOT_MAX];
    for (int j = 0; j < m; j++) {
        if (lg) { const HtmlNode *qn = css_layout_box_node(ctx, out[j]); const char *cl = qn && qn->store_id ? dom_get_attr_str(qn->store_id, "class") : NULL; fprintf(stderr, "[sslot] box %d <%s.%.40s> %s\n", out[j], qn && qn->tag_name ? qn->tag_name : "?", cl ? cl : "", bad[j] ? "refused" : "picked"); }
        remap[j] = bad[j] ? -1 : w;
        if (!bad[j]) out[w++] = out[j];
    }
    /* (by box: the picked scroller it is in, -1 none) */
    for (int q = 0; q < n; q++) an[q] = an[q] >= 0 ? remap[an[q]] : -1;
    if (w) *an_out = an;
    else free(an);
    return w;
}

/* (the sticky boxes in the picked scrollers, as the last list of the page's had them: where scrolling
 * pushed each; mode 1: stuck, drawn where it is whatever the scroller's offset (dy - the offset the same),
 * else moving with the content (dy the same); over: more than these) */
static struct { int box, j; float dx, dy; unsigned char mode; } g_dl_ss_stk[64];
static int g_dl_ss_nstk;
static bool g_dl_ss_stk_over;
static void dl_viewport_scroll(LayoutContext *ctx, float *x, float *y);
static void dl_sticky_shift(LayoutContext *ctx, int a, float vx, float vy, float *ox, float *oy);
bool display_list_sslot_still(uint32_t el)
{
    int j = -1;
    for (int k = 0; k < g_dl_sslots.n; k++) if (g_dl_sslots.el[k] == el) j = k;
    if (j < 0 || !g_dl_sslots.ctx) return false;
    if (g_dl_ss_stk_over) return false;
    LayoutContext *ctx = (LayoutContext *)g_dl_sslots.ctx;
    float vx = 0.0f, vy = 0.0f, sx = 0.0f, sy = 0.0f;
    bool any = false;
    for (int k = 0; k < g_dl_ss_nstk; k++) {
        if (g_dl_ss_stk[k].j != j) continue;
        if (!any) {
            any = true;
            dl_viewport_scroll(ctx, &vx, &vy);
            dom_scroll_get(el, &sx, &sy);
        }
        int bx = g_dl_ss_stk[k].box;
        if (bx < 0 || bx >= ctx->tree.count) return false;
        float dx = 0.0f, dy = 0.0f;
        dl_sticky_shift(ctx, bx, vx, vy, &dx, &dy);
        float ex = dx - g_dl_ss_stk[k].dx, ey = dy - g_dl_ss_stk[k].dy;
        if (g_dl_ss_stk[k].mode) { ex -= sx - g_dl_sslots.bx[j]; ey -= sy - g_dl_sslots.by[j]; }
        if (fabsf(ex) > 0.5f || fabsf(ey) > 0.5f) return false;
    }
    return true;
}

/* The viewport's scroll of box idx's document. */
static void dl_viewport_scroll(LayoutContext *ctx, float *x, float *y)
{
    *x = *y = 0.0f;
    HtmlNode *rn = ctx->tree.root_idx >= 0 && ctx->doc ? css_layout_box_node(ctx, ctx->tree.root_idx) : NULL;
    if (rn) dom_scroll_get(dom_owner(rn->store_id), x, y);
}

/* (builds of a layout context, counted: an animated image not in one or more began again) */
unsigned g_dl_build_gen;
const void *g_dl_build_ctx;
static bool build_display_list_once(LayoutContext *ctx, DisplayList *dl);

/* ---- A paint-only frame's list: the last one patched, not built again (CYBER_DL_PATCH=0: built) ----
 * The page's build records, for each entry of its paint order, its box, where its commands start, the
 * DL_XFORM it began with (-1 none) and the transform it was painted under.  A frame whose only changes
 * are transforms (css_layout_paint_only_moved) that move what they apply to and turn or scale nothing
 * gets the new transforms written into those DL_XFORMs, when everything moved is painted without a
 * clip, a mask of its place or other state of the walk that a transform reaches. */
typedef struct { int box, start, xfc; float f[6], adj[2]; unsigned char ok; } DlpEnt;
#define DLP_VID 8
static __thread struct {
    const LayoutContext *ctx;        /* (the layout recorded; NULL none) */
    const DisplayListCmd *cmds;
    int count, mask_count, end;
    DlpEnt *e;
    int n, cap;
    bool ok, dyn;                    /* (patchable at all; painted what changes with no DOM change) */
    const char *why;                 /* (CYBER_DL_PATCH_LOG: why not) */
    uint64_t px_gen, atlas_ev, size_gen, font_gen;
    unsigned hl_gen;
    int nvid;
    uint32_t vid[DLP_VID];
    int vw[DLP_VID], vh[DLP_VID];
    int ncv;                         /* (2D canvases: their bitmaps' keys, the same target drawn on since) */
    uint32_t cv[DLP_VID];
    char cvk[DLP_VID][40];
} t_dlp;
static __thread const LayoutContext *t_dlp_target;   /* (the page's layout: the one recorded) */
static __thread bool t_dlp_rec;
static void dlp_no(const char *why) { t_dlp.ok = false; if (!t_dlp.why) t_dlp.why = why; }
static DlpEnt *dlp_push(void)
{
    if (t_dlp.n == t_dlp.cap) {
        int nc = t_dlp.cap ? t_dlp.cap * 2 : 4096;
        DlpEnt *ne = (DlpEnt *)realloc(t_dlp.e, (size_t)nc * sizeof(DlpEnt));
        if (!ne) { dlp_no("memory"); return NULL; }
        t_dlp.e = ne; t_dlp.cap = nc;
    }
    return &t_dlp.e[t_dlp.n++];
}
/* (commands from `from` on rewritten in place, copied or moved, as columns and clones do: the entries
 * recorded there no longer say where theirs are; none of them may move) */
static void dlp_touched(int from)
{
    if (!t_dlp_rec) return;
    for (int k = t_dlp.n - 1; k >= 0 && (t_dlp.e[k].start >= from || t_dlp.e[k].xfc >= from); k--) t_dlp.e[k].ok = 0;
}
/* (CYBER_DL_PATCH_COLS=0: no patching on a page with columns anywhere, as before) */
static bool dlp_cols_env(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_DL_PATCH_COLS"); on = !(e && e[0] == '0'); }
    return on != 0;
}
void display_list_patch_target(const LayoutContext *ctx) { t_dlp_target = ctx; }
static bool dlp_env(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_DL_PATCH"); on = !(e && e[0] == '0'); }
    return on != 0;
}
static int dlp_log(void)
{
    static int lg = -1;
    if (lg < 0) { const char *e = getenv("CYBER_DL_PATCH_LOG"); lg = e ? atoi(e) > 0 ? atoi(e) : 1 : 0; }
    return lg;
}
static void dlp_dyn(const char *why) { if (t_dlp_rec) { t_dlp.dyn = true; if (!t_dlp.why) t_dlp.why = why; } }
static void dlp_note_video(uint32_t node, int w, int h)
{
    if (!t_dlp_rec) return;
    if (t_dlp.nvid >= DLP_VID) { dlp_dyn("videos"); return; }
    t_dlp.vid[t_dlp.nvid] = node; t_dlp.vw[t_dlp.nvid] = w; t_dlp.vh[t_dlp.nvid] = h; t_dlp.nvid++;
}
static void dlp_note_canvas(uint32_t node, const char *key)
{
    if (!t_dlp_rec) return;
    static int on_ = -1;
    if (on_ < 0) { const char *e_ = getenv("CYBER_DLP_CANVAS"); on_ = !(e_ && e_[0] == '0'); }
    if (!on_ || t_dlp.ncv >= DLP_VID || strlen(key) >= sizeof t_dlp.cvk[0]) { dlp_dyn("canvas"); return; }
    t_dlp.cv[t_dlp.ncv] = node;
    snprintf(t_dlp.cvk[t_dlp.ncv], sizeof t_dlp.cvk[0], "%s", key);
    t_dlp.ncv++;
}
static void dl_video_put(const LayoutContext *ctx, uint32_t node, const uint8_t *px, int vw, int vh, uint64_t frame_id);

static void dlt_begin(const LayoutContext *ctx);
static void dlt_end(const LayoutContext *ctx, bool ok);
static __thread const void *t_dl_last_ctx;   /* (the last build: its layout and how many commands it made) */
static __thread int t_dl_last_n;
/* (the text shaped by the last build copied where it is the same, text_shaper.c; built again without that
 * if the glyph atlas evicted some of what was copied) */
bool css_layout_build_display_list(LayoutContext *ctx, DisplayList *dl)
{
    text_shaper_span_cache_begin(false);
    bool ok = build_display_list_once(ctx, dl);
    if (text_shaper_span_cache_end()) {
        display_list_free(dl);
        text_shaper_span_cache_begin(true);
        ok = build_display_list_once(ctx, dl);
        text_shaper_span_cache_end();
    }
    /* (CYBER_DL_HASH=1: a hash of what was built, its commands and masks, for comparing two builds' lists) */
    {
        static int hash_env = -1;
        if (hash_env < 0) hash_env = getenv("CYBER_DL_HASH") ? 1 : 0;
        if (hash_env && ok) {
            uint64_t h_ = 1469598103934665603ull;
            const unsigned char *p_ = (const unsigned char *)dl->cmds;
            for (size_t k_ = 0; p_ && k_ < (size_t)dl->count * sizeof(DisplayListCmd); k_++) h_ = (h_ ^ p_[k_]) * 1099511628211ull;
            p_ = (const unsigned char *)dl->masks;
            for (size_t k_ = 0; p_ && k_ < (size_t)dl->mask_count * sizeof(DisplayMask); k_++) h_ = (h_ ^ p_[k_]) * 1099511628211ull;
            /* (and of the fields alone: type, place, color, flags -- no union, no padding) */
            uint64_t g_ = 1469598103934665603ull;
            for (int k_ = 0; k_ < dl->count; k_++) {
                const DisplayListCmd *c_ = &dl->cmds[k_];
                float v_[8] = { c_->x, c_->y, c_->w, c_->h, c_->r, c_->g, c_->b, c_->a };
                unsigned char t_[7] = { (unsigned char)c_->type, c_->fix, c_->comp, c_->slot };
                const unsigned char *q_ = (const unsigned char *)v_;
                for (size_t b_ = 0; b_ < sizeof v_; b_++) g_ = (g_ ^ q_[b_]) * 1099511628211ull;
                for (size_t b_ = 0; b_ < 4; b_++) g_ = (g_ ^ t_[b_]) * 1099511628211ull;
            }
            fprintf(stderr, "[dl-hash] %d boxes, %d commands, %d masks: %016llx fields %016llx\n", ctx->tree.count, dl->count, dl->mask_count,
                    (unsigned long long)h_, (unsigned long long)g_);
            /* (CYBER_DL_DUMP=<path>: the last list built, one line a command, then the masks) */
            const char *dp_ = getenv("CYBER_DL_DUMP");
            FILE *df_ = dp_ ? fopen(dp_, "w") : NULL;
            if (df_) {
                for (int k_ = 0; k_ < dl->count; k_++) {
                    const DisplayListCmd *c_ = &dl->cmds[k_];
                    fprintf(df_, "c %d %.2f %.2f %.2f %.2f %.3f %.3f %.3f %.3f m%d f%d\n", (int)c_->type, c_->x, c_->y, c_->w, c_->h,
                            c_->r, c_->g, c_->b, c_->a, c_->u.mask_index, c_->fix);
                }
                for (int k_ = 0; k_ < dl->mask_count; k_++) {
                    const DisplayMask *m_ = &dl->masks[k_];
                    fprintf(df_, "m %d %.2f %.2f %.2f %.2f\n", m_->kind, m_->x, m_->y, m_->w, m_->h);
                }
                fclose(df_);
            }
        }
    }
    t_dl_last_ctx = ctx;
    t_dl_last_n = dl->count;
    if (t_dlp_rec) {
        t_dlp_rec = false;
        t_dlp.ctx = ok && t_dlp.ok ? ctx : NULL;
        t_dlp.cmds = dl->cmds;
        t_dlp.count = dl->count;
        t_dlp.mask_count = dl->mask_count;
        t_dlp.px_gen = image_cache_shape_generation();
        GlyphAtlas *ga_ = text_shaper_glyph_atlas();
        t_dlp.atlas_ev = ga_ ? glyph_atlas_evictions(ga_) : 0;
        t_dlp.hl_gen = g_hl_gen;
        t_dlp.size_gen = image_cache_size_generation();
        t_dlp.font_gen = (uint64_t)font_registry_face_generation();
        t_dlp.end = dl->count;
        if (dlp_log() >= 2 && !t_dlp.ctx) fprintf(stderr, "[dl-patch] build not patchable: %s\n", t_dlp.why ? t_dlp.why : "?");
    }
    return ok;
}

/* (the transform of box i as the build finds it, there being no top layer, no 3D and no drawn canvas child) */
static bool dlp_ent_f(LayoutContext *ctx, const DlpEnt *e, float out[6])
{
    double m[6] = { 1, 0, 0, 1, 0, 0 };
    if (!css_layout_box_map(ctx, e->box, -1, m)) { m[0] = m[3] = 1.0; m[1] = m[2] = m[4] = m[5] = 0.0; }
    for (int q = 0; q < 6; q++) out[q] = (float)m[q];
    /* (moved, not turned or scaled: the scroll offset's share the same) */
    if (out[0] != e->f[0] || out[1] != e->f[1] || out[2] != e->f[2] || out[3] != e->f[3]) return false;
    out[4] += e->adj[0];
    out[5] += e->adj[1];
    return true;
}

/* The last list of ctx, dl, made right for a paint-only frame that moved boxes bx[0..nb) by their
 * transforms alone; false (dl as it was) when it can't be. */
bool display_list_patch(LayoutContext *ctx, DisplayList *dl, const int *bx, int nb)
{
    const char *why = NULL;
#define DLP_FAIL(w_) do { why = (w_); goto fail; } while (0)
    unsigned char *aff = NULL;
    float (*nf)[6] = NULL;
    int *wr = NULL;
    if (!dlp_env()) return false;
    if (!ctx || t_dlp.ctx != ctx || ctx != t_dlp_target) DLP_FAIL(t_dlp.ctx ? "another layout" : t_dlp.why ? t_dlp.why : "not recorded");
    if (t_dlp.dyn) DLP_FAIL(t_dlp.why ? t_dlp.why : "dynamic");
    if (dl->cmds != t_dlp.cmds || dl->count != t_dlp.count || dl->mask_count != t_dlp.mask_count) DLP_FAIL("list changed");
    if (nb < 0) DLP_FAIL("not transforms");
    if (g_dom_scrolls.paint) DLP_FAIL("scrolled");
    if (image_cache_shape_generation() != t_dlp.px_gen) DLP_FAIL("images");
    {
        GlyphAtlas *ga_ = text_shaper_glyph_atlas();
        if ((ga_ ? glyph_atlas_evictions(ga_) : 0) != t_dlp.atlas_ev) DLP_FAIL("glyphs");
    }
    if (g_hl_gen != t_dlp.hl_gen) DLP_FAIL("highlights");
    if (image_cache_size_generation() != t_dlp.size_gen || (uint64_t)font_registry_face_generation() != t_dlp.font_gen) DLP_FAIL("sizes or fonts");
    int n = ctx->tree.count;
    for (int k = 0; k < nb; k++) if (bx[k] < 0 || bx[k] >= n) DLP_FAIL("box");
    /* (videos: their frames now, the same size) */
    const uint8_t *vpx[DLP_VID];
    uint64_t vid_[DLP_VID];
    for (int v = 0; v < t_dlp.nvid; v++) {
        int w_ = 0, h_ = 0;
        vid_[v] = 0;
        vpx[v] = NULL;
        /* (one still decoding, a paused player's seek: the frame put last kept, not waited for) */
        if (media_poster_shown(t_dlp.vid[v])) DLP_FAIL("video");
        if (!media_video_frame_ready_for_node(t_dlp.vid[v], &vpx[v], &w_, &h_, &vid_[v])) {
            if (!media_video_last_frame_current(t_dlp.vid[v])) DLP_FAIL("video");
            vpx[v] = NULL;
            continue;
        }
        if (w_ != t_dlp.vw[v] || h_ != t_dlp.vh[v]) DLP_FAIL("video");
    }
    for (int v = 0; v < t_dlp.ncv; v++) {
        char k_[48];
        if (!canvas2d_paint_key(t_dlp.cv[v], k_, sizeof k_) || strcmp(k_, t_dlp.cvk[v])) DLP_FAIL("canvas bitmap");
    }
    int nw = 0;
    if (nb > 0) {
        /* (each box: 1 moved with one of them, 2 not, 0 not known yet) */
        aff = (unsigned char *)calloc((size_t)n + 1, 1);
        nf = (float (*)[6])malloc(((size_t)t_dlp.n + 1) * sizeof(*nf));
        wr = (int *)malloc(((size_t)t_dlp.n + 1) * sizeof(int));
        if (!aff || !nf || !wr) DLP_FAIL("memory");
        for (int k = 0; k < nb; k++) aff[bx[k]] = 1;
        float cur[6] = { 1, 0, 0, 1, 0, 0 };
        for (int k = 0; k < t_dlp.n; k++) {
            const DlpEnt *e = &t_dlp.e[k];
            int b = e->box;
            if (b < 0 || b >= n) DLP_FAIL("box");
            if (!aff[b]) {
                int chain[512], m = 0, p;
                for (p = b; p >= 0 && p < n && !aff[p] && m < 512; p = ctx->tree.nodes[p].parent_idx) chain[m++] = p;
                unsigned char v = p >= 0 && p < n && aff[p] ? aff[p] : 2;
                if (m == 512) v = 1;   /* (too deep to tell: as moved, checked) */
                while (m > 0) aff[chain[--m]] = v;
            }
            const float *f = e->f;
            if (aff[b] == 1) {
                if (!e->ok) DLP_FAIL("clipped or masked");
                if (!dlp_ent_f(ctx, e, nf[k])) DLP_FAIL("turned or scaled");
                f = nf[k];
                /* (what it paints: no transform of its own in it, no mask of a place) */
                int end_ = k + 1 < t_dlp.n ? t_dlp.e[k + 1].start : t_dlp.end;
                for (int q = e->start; q < end_ && q < dl->count; q++) {
                    const DisplayListCmd *c = &dl->cmds[q];
                    if (c->type == DL_XFORM && q != e->xfc) DLP_FAIL("transform inside");
                    if (c->type == DL_MASK_BEGIN && c->u.mask_index >= 0 && c->u.mask_index < dl->mask_count) {
                        const DisplayMask *mk = &dl->masks[c->u.mask_index];
                        if (!(mk->kind == 9 && mk->w >= 100000.0f && mk->h >= 100000.0f)) DLP_FAIL("mask inside");
                    }
                }
            }
            /* (where its transform differs from the one before: a DL_XFORM there to take it) */
            if (memcmp(f, cur, sizeof cur)) {
                if (e->xfc < 0) DLP_FAIL("no transform to take it");
                if (aff[b] == 1) wr[nw++] = k;
                memcpy(cur, f, sizeof cur);
            } else if (e->xfc >= 0 && aff[b] == 1) wr[nw++] = k;
        }
    }
    /* (nothing refused: written) */
    for (int v = 0; v < t_dlp.nvid; v++) if (vpx[v]) dl_video_put(ctx, t_dlp.vid[v], vpx[v], t_dlp.vw[v], t_dlp.vh[v], vid_[v]);
    for (int w = 0; w < nw; w++) {
        DlpEnt *e = &t_dlp.e[wr[w]];
        memcpy(dl->cmds[e->xfc].u.xf, nf[wr[w]], sizeof e->f);
        memcpy(e->f, nf[wr[w]], sizeof e->f);
    }
    /* (and the entries moved with no DL_XFORM of their own: their transform kept for the next) */
    if (aff) for (int k = 0; k < t_dlp.n; k++) if (aff[t_dlp.e[k].box] == 1 && t_dlp.e[k].xfc < 0) memcpy(t_dlp.e[k].f, nf[k], sizeof nf[k]);
    t_dlp.px_gen = image_cache_shape_generation();
    if (dlp_log()) fprintf(stderr, "[dl-patch] patched: %d boxes moved, %d transforms written, %d videos\n", nb, nw, t_dlp.nvid);
    free(aff); free(nf); free(wr);
    return true;
fail:
    if (dlp_log()) fprintf(stderr, "[dl-patch] no: %s (%d boxes)\n", why ? why : "?", nb);
    free(aff); free(nf); free(wr);
    return false;
#undef DLP_FAIL
}

/* Sticky box a on the viewport, its scrolling shift as a function of the
 * viewport's scroll s (dl_sticky_shift's, at view x vx), found as points
 * (it is piecewise linear, pushed along with the scroll or not), checked
 * between them; its group's comp number, a new one: 0 when it can't be
 * one (no room, no scrolling, a shift of another shape). */
typedef struct { LayoutContext *ctx; int a; float vx; int evals; } DlStkFn;
static float dl_stk_eval(DlStkFn *F, float y)
{
    float dx, dy;
    F->evals++;
    dl_sticky_shift(F->ctx, F->a, F->vx, y, &dx, &dy);
    return dy;
}
static int dl_stk_add(float *ps, float *pd, int n, float x, float v)
{
    if (n > 0 && x <= ps[n - 1]) return n;
    /* (the last point on the line from the one before to this: this one in its place) */
    if (n >= 2) {
        float w = x - ps[n - 2];
        float at = w > 0.0f ? pd[n - 2] + (v - pd[n - 2]) * (ps[n - 1] - ps[n - 2]) / w : pd[n - 1];
        if (fabsf(at - pd[n - 1]) < 0.01f) { ps[n - 1] = x; pd[n - 1] = v; return n; }
    }
    if (n >= 64) return n;
    ps[n] = x;
    pd[n] = v;
    return n + 1;
}
/* (points where the line from (a, fa) to (b, fb) isn't one segment, found by halving) */
static int dl_stk_split(DlStkFn *F, float a, float fa, float b, float fb, float *ps, float *pd, int n, int depth)
{
    float rise = fb - fa, run = b - a;
    if (fabsf(rise) < 0.01f || fabsf(rise - run) < 0.01f || depth > 24 || F->evals > 4000) return n;
    if (run <= 1.0f) return dl_stk_add(ps, pd, n, a, fa);
    float m = a + run * 0.5f, fm = dl_stk_eval(F, m);
    n = dl_stk_split(F, a, fa, m, fm, ps, pd, n, depth + 1);
    n = dl_stk_add(ps, pd, n, m, fm);
    return dl_stk_split(F, m, fm, b, fb, ps, pd, n, depth + 1);
}
static unsigned char dl_stk_group(LayoutContext *ctx, DisplayList *dl, int a, float vx, float vy)
{
    int root = ctx->tree.root_idx;
    if (root < 0) return 0;
    double r = 0.0, bt = 0.0;
    css_layout_extent(ctx, root, &r, &bt);
    float most = (float)(bt - ctx->viewport_height);
    if (!(most > 1.0f) || most > 1e6f) return 0;
    DlStkFn F = { ctx, a, vx, 0 };
    float ps[64], pd[64];
    int n = 0;
    enum { STEP = 256 };
    float prev = 0.0f, fprev = dl_stk_eval(&F, 0.0f);
    n = dl_stk_add(ps, pd, n, 0.0f, fprev);
    for (float y = STEP; ; y += STEP) {
        if (y > most) y = most;
        float fy = dl_stk_eval(&F, y);
        n = dl_stk_split(&F, prev, fprev, y, fy, ps, pd, n, 0);
        n = dl_stk_add(ps, pd, n, y, fy);
        prev = y;
        fprev = fy;
        if (y >= most || n >= 64 || F.evals > 4000) break;
    }
    if (n >= 64 || F.evals > 4000) return 0;
    /* (only where it bends) */
    float qs[DL_STK_PTS], qd[DL_STK_PTS];
    int m = 0;
    for (int k = 0; k < n; k++) {
        if (k > 0 && k + 1 < n) {
            float w = ps[k + 1] - ps[k - 1];
            float at = w > 0.0f ? pd[k - 1] + (pd[k + 1] - pd[k - 1]) * (ps[k] - ps[k - 1]) / w : pd[k];
            if (fabsf(at - pd[k]) < 0.01f) continue;
        }
        if (m >= DL_STK_PTS) return 0;
        qs[m] = ps[k];
        qd[m] = pd[k];
        m++;
    }
    if (m < 2) return 0;
    bool moves = false;
    for (int k = 1; k < m; k++) if (fabsf(qd[k] - qd[0]) > 0.01f) moves = true;
    if (!moves) return 0;
    DisplayListSticky g = { m, { 0 }, { 0 }, { 0 } };
    memcpy(g.s, qs, (size_t)m * sizeof(float));
    memcpy(g.d, qd, (size_t)m * sizeof(float));
    {
        const LayoutBox *bb = &ctx->boxes[a];
        float d0_ = display_list_sticky_at(&g, vy);
        g.box[0] = (float)bb->x; g.box[1] = (float)bb->y + d0_;
        g.box[2] = (float)(bb->x + bb->width); g.box[3] = (float)(bb->y + bb->height) + d0_;
    }
    /* (checked: halfway along each piece, and where the viewport is now) */
    for (int k = 0; k + 1 < m; k++) {
        float y = (qs[k] + qs[k + 1]) * 0.5f;
        if (fabsf(dl_stk_eval(&F, y) - display_list_sticky_at(&g, y)) > 0.5f) return 0;
    }
    if (fabsf(dl_stk_eval(&F, vy) - display_list_sticky_at(&g, vy)) > 0.5f) return 0;
    /* (a group of its own, not one with another's points: two apart, the left and the right
     * columns, made one layer as wide as both, everything between over it) */
    if (dl->stk_k0 + dl->stk_n + 1 >= DL_STK_MAX + 1 || dl->stk_n >= DL_STK_MAX) return 0;
    dl->stk[dl->stk_n] = g;
    return (unsigned char)(dl->stk_k0 + 1 + dl->stk_n++);
}

static bool build_display_list_once(LayoutContext *ctx, DisplayList *dl)
{
    if (!ctx || !dl) return false;
    {
        static struct { const void *ctx; unsigned gen; } bg[8];
        int k = 0;
        while (k < 8 && bg[k].ctx && bg[k].ctx != ctx) k++;
        if (k == 8) { k = 0; bg[0].gen = 0; }
        bg[k].ctx = ctx;
        g_dl_build_gen = ++bg[k].gen;
        g_dl_build_ctx = ctx;
    }
    display_list_init(dl);
    t_dlp_rec = dlp_env() && ctx == t_dlp_target;
    if (t_dlp_rec) {
        t_dlp.ctx = NULL; t_dlp.n = 0; t_dlp.ok = true; t_dlp.dyn = false; t_dlp.why = NULL; t_dlp.nvid = 0; t_dlp.ncv = 0; t_dlp.end = 0;
    }
    /* (the sticky groups numbered on from the page's compositor animations,
     * after the init, which starts them at 0: numbered from 1 they took the
     * animations' numbers, and Wikipedia's pulsing dot went into the sidebar's layer) */
    {
        const LayoutCompAnim *ca_;
        int nca_ = css_layout_comp_anims(ctx, &ca_);
        dl->stk_k0 = nca_ > 0 ? nca_ : 0;
    }
    /* (room for what the last build of this layout made: grown by doubling, a page's list was copied whole a dozen times) */
    if (t_dl_last_ctx == ctx && t_dl_last_n > 0) display_list_reserve(dl, t_dl_last_n + t_dl_last_n / 8);
    /* overflow != visible clips descendants to the padding box, and they
     * move by its scroll offset (off: only while something is scrolled). */
    int n = ctx->tree.count;
    float (*clip)[4] = (float (*)[4])malloc(((size_t)n + 1) * sizeof(*clip));
    /* (offsets: while something is scrolled, or a sticky box is there to place) */
    bool any_sticky = false;
    for (int k = 0; k < n && !any_sticky; k++) any_sticky = ctx->boxes[k].s && (ctx->boxes[k].s->position == CSS_POSITION_STICKY || ctx->boxes[k].anc_used);
    float (*off)[2] = g_dom_scrolls.n || any_sticky ? (float (*)[2])calloc((size_t)n + 1, sizeof(*off)) : NULL;
    float view_x = 0.0f, view_y = 0.0f;
    if (off) dl_viewport_scroll(ctx, &view_x, &view_y);
    dl->stk_s0 = view_y;
    bool fixed = false;
    g_dom_scrolls.paint = false;
    bool flt_tf = false, any_flt = false;
    for (int k = 0; k < n; k++) {
        const LayoutStyle *ks = ctx->boxes[k].s;
        if (!ks) continue;
        flt_tf = flt_tf || ks->tf_text || ks->tf_rotate || ks->tf_scale || ks->op_kind;
        any_flt = any_flt || ks->filt_url || ks->filt_n;
    }
    t_flt_clip = any_flt ? (float (*)[4])calloc((size_t)n + 1, sizeof(*t_flt_clip)) : NULL;
    free(t_vfix);
    t_vfix = clip ? (unsigned char *)calloc((size_t)n + 1, 1) : NULL;
    free(t_stk);
    t_stk = clip && g_dl_stk_on && ctx == css_layout_comp_target_get() ? (unsigned char *)calloc((size_t)n + 1, 1) : NULL;   /* (the page's own, not a frame's: its viewport the one the compositor scrolls) */
    free(t_slot);
    t_slot = NULL;
    t_slot_n = 0;
    const LayoutSlot *ss_sl = NULL;
    int ss_na = css_layout_slots(ctx, &ss_sl);
    {
        if (ss_na > 0 && (t_slot = (unsigned char *)malloc((size_t)n + 1))) {
            t_slot_n = n;
            memset(t_slot, 0xff, (size_t)n + 1);
        }
    }
    free(t_comp);
    t_comp = (unsigned char *)malloc((size_t)n + 1);
    t_comp_n = t_comp ? n : 0;
    t_comp_ctx = ctx;
    if (t_comp) memset(t_comp, 0xff, (size_t)n + 1);
    /* (the boxes in tree order, a parent before its children: anonymous ones come after them in the array) */
    int *cord = clip ? (int *)malloc(((size_t)n + 1) * sizeof(int)) : NULL;
    unsigned char *cdone = clip ? (unsigned char *)calloc((size_t)n + 1, 1) : NULL;
    if (cord && cdone) {
        int m = 0;
        for (int r = 0; r < n; r++) {
            if (ctx->tree.nodes[r].parent_idx >= 0 && ctx->tree.nodes[r].parent_idx < n) continue;
            int x = r;
            while (x >= 0 && m < n) {
                if (!cdone[x]) { cdone[x] = 1; cord[m++] = x; }
                int fc = ctx->tree.nodes[x].first_child_idx;
                if (fc >= 0 && fc < n && !cdone[fc]) { x = fc; continue; }
                while (x >= 0 && x != r && ctx->tree.nodes[x].next_sibling_idx < 0) x = ctx->tree.nodes[x].parent_idx;
                if (x < 0 || x == r) break;
                x = ctx->tree.nodes[x].next_sibling_idx;
            }
        }
        for (int r = 0; r < n && m < n; r++) if (!cdone[r]) { cdone[r] = 1; cord[m++] = r; }
        memset(cdone, 0, (size_t)n + 1);
    } else { free(cord); free(cdone); cord = NULL; cdone = NULL; }
    /* (scrollers the GPU process moves: their content a slot each, after the animations') */
    int *ss_of = NULL, ss_n = 0, ss_box[DL_SSLOT_MAX], *ss_in = NULL;
    unsigned char *ss_st = NULL;   /* (by box: drawn where it is, a stuck sticky box's subtree) */
    bool ss_have[DL_SSLOT_MAX];
    float ss_clip[DL_SSLOT_MAX][4], ss_m[DL_SSLOT_MAX];
    if (ctx == css_layout_comp_target_get()) { g_dl_ss_nstk = 0; g_dl_ss_stk_over = false; }
    if (clip && cord && ctx == css_layout_comp_target_get()) ss_n = dl_sslots_pick(ctx, ss_sl, ss_na, cord, ss_box, &ss_in);
    if (ss_n && !(ss_st = (unsigned char *)calloc((size_t)n + 1, 1))) ss_n = 0;
    if (ss_n && !t_slot && (t_slot = (unsigned char *)malloc((size_t)n + 1))) {
        t_slot_n = n;
        memset(t_slot, 0xff, (size_t)n + 1);
    }
    if (ss_n && t_slot && (ss_of = (int *)malloc(((size_t)n + 1) * sizeof(int)))) {
        for (int q = 0; q < n; q++) ss_of[q] = -1;
        for (int j = 0; j < ss_n; j++) { ss_of[ss_box[j]] = j; ss_have[j] = false; ss_m[j] = 0.0f; }
        for (int q = 0; q < n; q++) {
            int p = ctx->tree.nodes[q].parent_idx;
            if (p >= 0 && p < n && ss_of[p] >= 0) t_slot[q] = (unsigned char)(ss_na + ss_of[p] + 1);
        }
    } else ss_n = 0;
    if (!ss_n) { free(ss_in); ss_in = NULL; free(ss_st); ss_st = NULL; }
    if (clip) {
        for (int oi = 0; oi < n; oi++) {
            int i = cord ? cord[oi] : oi;
            if (cdone) cdone[i] = 1;
            if (ss_st) { int tp_ = ctx->tree.nodes[i].parent_idx; ss_st[i] = tp_ >= 0 && tp_ < n ? ss_st[tp_] : 0; }
#define CDONE(q) (cdone ? ((q) < n && cdone[q] != 0) : (q) < i)
            int p = ctx->tree.nodes[i].parent_idx;
            LayoutBox *b = &ctx->boxes[i];
            /* (an absolutely positioned box: clipped as its containing
             * block's content, not by the boxes between) */
            if (b->s->position == CSS_POSITION_ABSOLUTE)
                while (p >= 0 && ctx->tree.nodes[p].parent_idx >= 0 && ctx->boxes[p].s->position == CSS_POSITION_STATIC &&
                       !dl_paint_contained(&ctx->boxes[p]) && !dl_abs_cb(ctx, p))   /* (or a transform's: its containing block too) */
                    p = ctx->tree.nodes[p].parent_idx;
            /* (an absolute box in the top layer: on the initial containing block, nothing around it clipping) */
            if (b->s->position == CSS_POSITION_ABSOLUTE && dl_top_layer_box(ctx, i)) p = -1;
            /* (a drawable element deeper in a canvas's subtree: drawn on its own, clipped by none of the boxes between) */
            if (p >= 0) {
                HtmlNode *dn_ = css_layout_box_node(ctx, i);
                if (dn_ && dn_->type == HTML_NODE_ELEMENT && dn_->store_id && node_attribute_value(dn_, "drawable")) {
                    for (int a_ = p, d_ = 0; a_ >= 0 && d_ < 64; a_ = ctx->tree.nodes[a_].parent_idx, d_++) {
                        HtmlNode *an_ = css_layout_box_node(ctx, a_);
                        if (an_ && an_->type == HTML_NODE_ELEMENT && an_->tag_name && !strcasecmp(an_->tag_name, "canvas") &&
                            (node_attribute_value(an_, "content") || node_attribute_value(an_, "layoutsubtree"))) { p = a_; break; }
                    }
                }
            }
            /* (a fixed box under a paint-contained one: its containing block, clipping it) */
            bool fixed_contained = false;
            if (b->s->position == CSS_POSITION_FIXED && !dl_top_layer_box(ctx, i))   /* (the top layer: on the viewport, whatever is around it) */
                for (int q = p; q >= 0; q = ctx->tree.nodes[q].parent_idx) {
                    if (dl_paint_contained(&ctx->boxes[q]) || (ctx->boxes[q].s->abs_cb != 1024 && dl_abs_cb(ctx, q)) ||
                        (ctx->tree.nodes[q].parent_idx < 0 && (ctx->boxes[q].s->abs_cb & 128u))) { p = q; fixed_contained = true; break; }
                    if (dl_top_layer_box(ctx, q)) break;   /* (a top layer box: nothing around it containing) */
                }   /* (the root's containment too: its document scrolls it then) */
            float c[4] = { -1e30f, -1e30f, 1e30f, 1e30f };
            if (b->s->position == CSS_POSITION_FIXED && !fixed_contained) {
                fixed = true;
                if (t_vfix) t_vfix[i] = 1;
                if (t_stk) t_stk[i] = 0;
                /* (in a scroller the GPU process moves: not moved with it, drawn where it is, its subtree too) */
                if (ss_in && ss_in[i] >= 0 && ss_st) {
                    ss_st[i] = 1;
                    if (t_slot && i < t_slot_n) t_slot[i] = 0;
                }
                /* (the frame scrolls as a whole with the viewport: this stays) */
                if (off) { off[i][0] = -view_x; off[i][1] = -view_y; }
            }
            if (p >= 0 && CDONE(p) && (b->s->position != CSS_POSITION_FIXED || fixed_contained)) {
                memcpy(c, clip[p], sizeof(c));
                if (t_vfix) t_vfix[i] = t_vfix[p];
                if (t_stk) t_stk[i] = t_stk[p];
                float sx, sy;
                if (off) {
                    off[i][0] = off[p][0];
                    off[i][1] = off[p][1];
                    /* (a fieldset's rendered legend: in its border, not scrolled with its content) */
                    bool fs_leg_ = ctx->boxes[p].s->is_fieldset && ctx->boxes[p].fs_legend == i + 1;
                    if (!fs_leg_ && css_layout_box_offset(ctx, p, &sx, &sy)) { off[i][0] += sx; off[i][1] += sy; }
                }
                LayoutBox *pb = &ctx->boxes[p];
                /* overflow on <html>/<body> applies to the viewport. */
                HtmlNode *pn = ctx->doc ? css_layout_box_node(ctx, p) : NULL;
                /* (the body's own: what the root didn't take, as propagation leaves it on the body) */
                bool viewport_box = pn && pn->type == HTML_NODE_ELEMENT && pn->tag_name && strcasecmp(pn->tag_name, "html") == 0;
                /* (the body's goes to the viewport only with no containment on it or the root) */
                if (viewport_box && !strcasecmp(pn->tag_name, "body") &&
                    (pb->s->contain_any || (ctx->tree.root_idx >= 0 && ctx->boxes[ctx->tree.root_idx].s->contain_any)))
                    viewport_box = false;
                /* (what is in a multicol container's columns: cut once it is in them) */
                bool in_cols = pb->mc_n > 1 && pb->mc_h > 0.5f && !b->mc_span && !(pb->s->is_fieldset && pb->fs_legend == i + 1) && ctx->tree.nodes[i].parent_idx == p && !g_css_print.on &&
                               b->s->position != CSS_POSITION_ABSOLUTE && b->s->position != CSS_POSITION_FIXED;
                if (in_cols) { c[0] = c[1] = -1e30f; c[2] = c[3] = 1e30f; }
                if (((pb->s->overflow != 0 && pb->s->display != CSS_DISPLAY_INLINE) || dl_paint_contained(pb)) && !in_cols &&   /* (overflow: not an inline's) */
                    pb->s->display != CSS_DISPLAY_NONE && !viewport_box) {
                    { static int dclip_ = -1; if (dclip_ < 0) dclip_ = getenv("CYBER_DEBUG_CLIP") ? 1 : 0; if (dclip_ && ctx->tree.nodes[i].prev_sibling_idx < 0)
                        fprintf(stderr, "[CLIP] box %d by parent %d: %.0f,%.0f %.0fx%.0f\n", i, p,
                                pb->x, pb->y, pb->width, pb->height); }
                    float px0 = (float)(pb->x + pb->s->border_left), py0 = (float)(pb->y + pb->s->border_top);
                    float px1 = (float)(pb->x + pb->width - pb->s->border_right);
                    float py1 = (float)(pb->y + pb->height - pb->s->border_bottom);
                    if (off) {
                        px0 -= off[p][0]; px1 -= off[p][0];
                        py0 -= off[p][1]; py1 -= off[p][1];
                    }
                    if (pb->s->table_role == 1 && !(pb->s->overflow == 0 && dl_paint_contained(pb))) {   /* (paint containment: its wrapper's, captions and all) */
                        /* (a table's box, without its captions; they are
                         * outside it, not clipped by it) */
                        float cbot = 0.0f, ctop = table_caption_top(ctx, p, pb, &cbot);
                        py0 += ctop;
                        py1 -= cbot;
                        if (b->s->table_caption || b->s->table_role == 5) { px0 = c[0]; py0 = c[1]; px1 = c[2]; py1 = c[3]; }
                    }
                    if (pb->s->is_fieldset) {
                        /* (a fieldset's clip is its anonymous content box's, below the legend; the rendered legend: outside it) */
                        py0 += pb->fs_cofs;
                        if (pb->fs_legend == i + 1) { px0 = c[0]; py0 = c[1]; px1 = c[2]; py1 = c[3]; }
                    }
                    /* (overflow-clip-margin: overflow: clip and paint containment clip that far out) */
                    if ((pb->s->overflow_clip_margin != 0.0f || pb->s->ocm_box) && (pb->s->overflow_clip || (pb->s->overflow == 0 && dl_paint_contained(pb)) ||
                                                                             (pb->s->overflow != 0 && (pb->s->overflow_clip_margin < 0.0f || pb->s->ocm_box == 2)))) {   /* (a scroller: only inward) */
                        float om = pb->s->overflow_clip_margin;
                        float hx0 = px0, hy0 = py0, hx1 = px1, hy1 = py1;   /* (a scroller cut to nothing: its padding box as it was) */
                        /* (from its border box, or its content box) */
                        if (pb->s->ocm_box == 1) { px0 -= (float)pb->s->border_left; py0 -= (float)pb->s->border_top; px1 += (float)pb->s->border_right; py1 += (float)pb->s->border_bottom; }
                        else if (pb->s->ocm_box == 2) { px0 += (float)pb->padding_left; py0 += (float)pb->padding_top; px1 -= (float)pb->padding_right; py1 -= (float)pb->padding_bottom; }
                        px0 -= om; py0 -= om; px1 += om; py1 += om;
                        if (pb->s->overflow != 0 && !pb->s->overflow_clip && (px1 <= px0 || py1 <= py0)) { px0 = hx0; py0 = hy0; px1 = hx1; py1 = hy1; }
                    }
                    /* (overflow: clip on one axis alone: the other not clipped) */
                    unsigned char cax = pb->s->overflow_clip && pb->s->ovf_clip_axes ? pb->s->ovf_clip_axes : 3;
                    if (!(cax & 1)) { px0 = -1e9f; px1 = 1e9f; }
                    if (!(cax & 2)) { py0 = -1e9f; py1 = 1e9f; }
                    if (px0 > c[0]) c[0] = px0;
                    if (py0 > c[1]) c[1] = py0;
                    if (px1 < c[2]) c[2] = px1;
                    if (py1 < c[3]) c[3] = py1;
                }
                /* (a scroller the GPU process moves: its content cut by the GPU process to it, here only far
                 * outside it, what the steps until the next list can bring in kept) */
                if (ss_of && ss_of[p] >= 0) {
                    int j_ = ss_of[p];
                    if (!ss_have[j_]) {
                        memcpy(ss_clip[j_], c, sizeof(c));
                        ss_have[j_] = true;
                        float h_ = c[3] - c[1];
                        ss_m[j_] = (h_ > 0.0f && h_ < 4000.0f ? 2.0f * h_ : 2000.0f) + 1000.0f;
                    }
                    float M_ = ss_m[j_];
                    c[0] = ss_clip[j_][0] - M_; c[1] = ss_clip[j_][1] - M_;
                    c[2] = ss_clip[j_][2] + M_; c[3] = ss_clip[j_][3] + M_;
                }
            }
            /* (turned or scaled: its commands are in its own space, the clip from outside mapped into it) */
            if (flt_tf && !b->s->skipped && (b->s->tf_text || b->s->tf_rotate || b->s->tf_scale || b->s->op_kind) && c[0] <= c[2] && (c[0] > -1e29f || c[1] > -1e29f || c[2] < 1e29f || c[3] < 1e29f)) {
                double m[6];
                if (css_layout_box_map(ctx, i, ctx->tree.nodes[i].parent_idx, m)) {
                    double det = m[0] * m[3] - m[1] * m[2];
                    /* (a quarter turn or a scale: the rectangle stays one; others are cut in their own space still) */
                    bool axis = (fabs(m[1]) < 1e-6 && fabs(m[2]) < 1e-6) || (fabs(m[0]) < 1e-6 && fabs(m[3]) < 1e-6);
                    if (axis && fabs(det) > 1e-9 && (fabs(m[0] - 1.0) > 1e-9 || fabs(m[3] - 1.0) > 1e-9 || fabs(m[1]) > 1e-9 || fabs(m[2]) > 1e-9 || fabs(m[4]) > 1e-9 || fabs(m[5]) > 1e-9)) {
                        double v[6] = { m[3] / det, -m[1] / det, -m[2] / det, m[0] / det, 0, 0 };
                        v[4] = -(v[0] * m[4] + v[2] * m[5]);
                        v[5] = -(v[1] * m[4] + v[3] * m[5]);
                        double q[4];
                        for (int e = 0; e < 4; e++) q[e] = c[e] < -1e7f ? -1e7 : c[e] > 1e7f ? 1e7 : c[e];
                        double bx = q[0], by = q[1], bw = q[2] - q[0], bh = q[3] - q[1];
                        css_layout_map_bounds(v, &bx, &by, &bw, &bh);
                        c[0] = (float)bx; c[1] = (float)by; c[2] = (float)(bx + bw); c[3] = (float)(by + bh);
                    }
                }
            }
            /* (sticky: where scrolling pushes it, its subtree with it) */
            if (off && b->s->position == CSS_POSITION_STICKY) {
                float dx, dy;
                dl_sticky_shift(ctx, i, view_x, view_y, &dx, &dy);
                bool held_ = t_sticky_held_top;
                off[i][0] -= dx;
                off[i][1] -= dy;
                /* (in a scroller the GPU process moves: stuck, drawn where it is (no slot), cut to the scroller here;
                 * else moving with the content; the tab asks at each step whether either is still so) */
                if (ss_in && ss_in[i] >= 0) {
                    int j_ = ss_in[i];
                    bool self_ = dx != 0.0f || dy != 0.0f || held_;
                    unsigned char mode_ = self_ && !ss_st[i];
                    if (g_dl_ss_nstk < 64) {
                        g_dl_ss_stk[g_dl_ss_nstk].box = i; g_dl_ss_stk[g_dl_ss_nstk].j = j_;
                        g_dl_ss_stk[g_dl_ss_nstk].dx = dx; g_dl_ss_stk[g_dl_ss_nstk].dy = dy;
                        g_dl_ss_stk[g_dl_ss_nstk].mode = mode_;
                        g_dl_ss_nstk++;
                    } else g_dl_ss_stk_over = true;
                    if (mode_) {
                        ss_st[i] = 1;
                        if (t_slot && i < t_slot_n) t_slot[i] = 0;
                        if (ss_have[j_]) {
                            if (ss_clip[j_][0] > c[0]) c[0] = ss_clip[j_][0];
                            if (ss_clip[j_][1] > c[1]) c[1] = ss_clip[j_][1];
                            if (ss_clip[j_][2] < c[2]) c[2] = ss_clip[j_][2];
                            if (ss_clip[j_][3] < c[3]) c[3] = ss_clip[j_][3];
                        }
                    }
                }
                /* (a browser's tab: on the viewport, not in another sticky box or
                 * a fixed one, a layer the compositor moves with the scroll) */
                unsigned char g_ = 0;
                if (t_stk && !t_vfix[i] && dl_sticky_on_viewport(ctx, i)) {
                    bool nested_ = false;
                    for (int q = ctx->tree.nodes[i].parent_idx; q >= 0 && !nested_; q = ctx->tree.nodes[q].parent_idx)
                        nested_ = ctx->boxes[q].s->position == CSS_POSITION_STICKY || (t_stk[q] != 0);
                    if (!nested_) g_ = dl_stk_group(ctx, dl, i, view_x, view_y);
                }
                if (g_) t_stk[i] = g_;
                /* (stuck to the viewport: it stays put as it scrolls on) */
                else if (t_vfix && (dy != 0.0f || held_) && dl_sticky_on_viewport(ctx, i)) t_vfix[i] = 1;
            }
            /* (placed against an anchor before the scrolling: where the anchor's scrolling takes it) */
            if (off && b->anc_used > 0 && b->anc_used - 1 < n && ctx->boxes[b->anc_used - 1].s) {   /* (an anchor later in the tree too: its shift needs nothing of what is after) */
                int an = b->anc_used - 1;
                /* (layout has an anchor's element scrollers in its rect, not these) */
                if (b->s->position == CSS_POSITION_FIXED) {
                    bool an_fixed = false;
                    for (int q = an; q >= 0 && !an_fixed; q = ctx->tree.nodes[q].parent_idx) an_fixed = ctx->boxes[q].s->position == CSS_POSITION_FIXED;
                    if (!an_fixed) { off[i][0] += view_x; off[i][1] += view_y; }
                }
                for (int q = an; q >= 0; q = ctx->tree.nodes[q].parent_idx) {
                    if (ctx->boxes[q].s->position != CSS_POSITION_STICKY) continue;
                    bool mine = false;   /* (a sticky box the anchored one is in: its shift there already) */
                    for (int r = ctx->tree.nodes[i].parent_idx; r >= 0 && !mine; r = ctx->tree.nodes[r].parent_idx) mine = r == q;
                    if (mine) break;
                    float dx, dy;
                    dl_sticky_shift(ctx, q, view_x, view_y, &dx, &dy);
                    /* (under a transform: the shift as it maps out to the anchored box's parent) */
                    double mm[6];
                    if ((dx != 0.0f || dy != 0.0f) && css_layout_box_map(ctx, q, ctx->tree.nodes[i].parent_idx, mm)) {
                        float ex = (float)(mm[0] * dx + mm[2] * dy), ey = (float)(mm[1] * dx + mm[3] * dy);
                        dx = ex; dy = ey;
                    }
                    off[i][0] -= dx;
                    off[i][1] -= dy;
                }
            }
            /* (an object or embed showing a frame: its fallback content not) */
            {
                int op = ctx->tree.nodes[i].parent_idx;
                HtmlNode *on = op >= 0 && ctx->doc ? css_layout_box_node(ctx, op) : NULL;
                if (on && on->type == HTML_NODE_ELEMENT && on->tag_name && on->store_id && !strcasecmp(on->tag_name, "object") && dl_frame_has(on->store_id)) {
                    c[0] = c[1] = 1e30f;
                    c[2] = c[3] = -1e30f;
                }
            }
            /* (a line-clamp container that clamped: its content box's end, for what is in it) */
            {
                int cp = ctx->tree.nodes[i].parent_idx;
                bool inl_ok = ctx->boxes[cp >= 0 ? cp : 0].clamp_clip == 2 && b->s->display == CSS_DISPLAY_INLINE && !b->s->float_side;
                if (cp >= 0 && CDONE(cp) && ctx->boxes[cp].clamp_clip && (ctx->boxes[cp].clamp_clip != 3 || b->s->float_side) && !inl_ok && !b->clamp_keep && b->s->position != CSS_POSITION_ABSOLUTE && b->s->position != CSS_POSITION_FIXED) {
                    const LayoutBox *cb2 = &ctx->boxes[cp];
                    float cy = cb2->clamp_y - (off ? off[cp][1] : 0.0f);
                    if (cy < c[3]) c[3] = cy;
                }
            }
            /* (content-visibility: hidden: what is inside it not painted, positioned boxes too) */
            int tp = ctx->tree.nodes[i].parent_idx;
            bool pos_out = ctx->boxes[i].s->position == CSS_POSITION_ABSOLUTE || ctx->boxes[i].s->position == CSS_POSITION_FIXED;
            if (pos_out) {
                const HtmlNode *pn = css_layout_box_node(ctx, i);
                if (pn && pn->type == HTML_NODE_ELEMENT && ctx->boxes[i].s->ruby_col) pos_out = false;
            }
            if (tp >= 0 && CDONE(tp) && ((ctx->boxes[tp].s->cv_hidden && dl_cv_applies(ctx, tp)) ||
                                      (clip[tp][0] > clip[tp][2] && clip[tp][0] == 1e30f && !(pos_out && ctx->boxes[tp].clamp_gone && !ctx->boxes[i].clamp_gone)))) {
                c[0] = c[1] = 1e30f;
                c[2] = c[3] = -1e30f;
            }
            if (ctx->boxes[i].clamp_gone) {   /* (past a line-clamp's last line) */
                c[0] = c[1] = 1e30f;
                c[2] = c[3] = -1e30f;
            }
            /* (an iframe's children: its fallback, never shown) */
            if (tp >= 0) {
                const HtmlNode *fn_ = css_layout_box_node(ctx, tp);
                if (fn_ && fn_->type == HTML_NODE_ELEMENT && fn_->tag_name && !strcasecmp(fn_->tag_name, "iframe")) {
                    c[0] = c[1] = 1e30f;
                    c[2] = c[3] = -1e30f;
                }
            }
            /* (position-visibility: no-overflow that overflowed; anchors-visible (as initially)
             * with its anchor scrolled or clipped out of sight) */
            {
                const LayoutStyle *ps = ctx->boxes[i].s;
                int an = ctx->boxes[i].pv_anchor - 1;
                bool gone = ctx->boxes[i].pv_hidden != 0;
                if (!gone && an >= 0 && an < n && CDONE(an) && !(ps->pos_vis & 1) && (ps->pos_vis == 0 || (ps->pos_vis & 2))) {
                    const LayoutBox *ab = &ctx->boxes[an];
                    float ox = off ? off[an][0] : 0.0f, oy = off ? off[an][1] : 0.0f;
                    float ax0 = (float)ab->x - ox, ay0 = (float)ab->y - oy, ax1 = ax0 + (float)ab->width, ay1 = ay0 + (float)ab->height;
                    const float *ac = clip[an];
                    /* (the target's containing block an ancestor of the anchor: the clips between them alone) */
                    bool under = false;
                    for (int q = ctx->tree.nodes[an].parent_idx; q >= 0 && !under; q = ctx->tree.nodes[q].parent_idx) under = q == p;
                    bool gone_all = ac[0] > ac[2] || ax1 <= ac[0] || ax0 >= ac[2] || ay1 <= ac[1] || ay0 >= ac[3];   /* (by every clip on it) */
                    if (under && p >= 0 && ps->position == CSS_POSITION_ABSOLUTE && gone_all) {
                        gone = ac[0] > ac[2];   /* (an anchor hidden itself) */
                        for (int q = ctx->tree.nodes[an].parent_idx; q >= 0 && q != p && !gone; q = ctx->tree.nodes[q].parent_idx) {
                            const LayoutBox *qb = &ctx->boxes[q];
                            if (qb->s->overflow == 0 && !qb->s->overflow_clip && !dl_paint_contained(qb)) continue;
                            float qx = off ? off[q][0] : 0.0f, qy = off ? off[q][1] : 0.0f;
                            float q0 = (float)(qb->x + qb->s->border_left) - qx, q1 = (float)(qb->y + qb->s->border_top) - qy;
                            float q2 = (float)(qb->x + qb->width - qb->s->border_right) - qx, q3 = (float)(qb->y + qb->height - qb->s->border_bottom) - qy;
                            gone = ax1 <= q0 || ax0 >= q2 || ay1 <= q1 || ay0 >= q3;
                        }
                    } else gone = gone_all;
                }
                if (gone) {
                    c[0] = c[1] = 1e30f;
                    c[2] = c[3] = -1e30f;
                }
            }
            /* (a CPU filter: what clips it clips its result; into it, nothing yet.  A clip with
             * nothing in it stays the box's own, all it draws cut: the result's clip is used only
             * where it has width, so a zero-width one let all of it out, as YouTube's volume
             * slider, its track and knob in a 0px-wide overflow: hidden panel, a drop-shadow on the knob) */
            if (t_flt_clip && (dl_box_filter_cpu(b, flt_tf) || dl_box_filter_moves_gpu(b, flt_tf)) && c[0] < c[2] && c[1] < c[3]) {
                memcpy(t_flt_clip[i], c, sizeof(c));
                c[0] = c[1] = -1e30f;
                c[2] = c[3] = 1e30f;
            }
            memcpy(clip[i], c, sizeof(c));
#undef CDONE
        }
    }
    free(cord);
    free(cdone);
    g_dom_scrolls.fixed = fixed;
    if (ctx == css_layout_comp_target_get()) {
        g_dl_sslots.ctx = ctx;
        g_dl_sslots.n_anim = ss_na;
        g_dl_sslots.n = 0;
        g_dl_sslots.gen++;
        for (int j = 0; j < ss_n; j++) {
            const HtmlNode *hn = css_layout_box_node(ctx, ss_box[j]);
            float bx = 0.0f, by = 0.0f;
            css_layout_box_offset(ctx, ss_box[j], &bx, &by);
            g_dl_sslots.el[j] = hn ? hn->store_id : 0;
            g_dl_sslots.bx[j] = bx;
            g_dl_sslots.by[j] = by;
            if (ss_have[j]) memcpy(g_dl_sslots.clip[j], ss_clip[j], sizeof(ss_clip[j]));
            else { g_dl_sslots.clip[j][0] = g_dl_sslots.clip[j][1] = 0.0f; g_dl_sslots.clip[j][2] = g_dl_sslots.clip[j][3] = 0.0f; }
            g_dl_sslots.margin[j] = ss_have[j] ? ss_m[j] : 0.0f;
            double mx_ = 0.0, my_ = 0.0;
            css_layout_box_max(ctx, ss_box[j], &mx_, &my_);
            g_dl_sslots.maxy[j] = (float)my_;
        }
        g_dl_sslots.n = ss_n;
    }
    free(ss_of);
    free(ss_in);
    free(ss_st);
    /* (print mode: as many pages as the content, what is out of flow too, takes) */
    if (g_css_print.on && ctx->tree.root_idx >= 0) {
        LayoutBox *rb = &ctx->boxes[ctx->tree.root_idx];
        g_css_print.pages = 1;
        if (rb->mc_n > 0 && rb->mc_h > 0.5f) {
            double top = rb->y + rb->padding_top + rb->s->border_top, most = top;
            for (int k = 0; k < ctx->tree.count; k++) {
                const LayoutBox *b = &ctx->boxes[k];
                if (!b->s || b->s->display == CSS_DISPLAY_NONE || !(b->flags & LAYOUT_HAS_LAYOUT) || k == ctx->tree.root_idx) continue;
                bool fx = false;
                for (int p = k, d = 0; p >= 0 && d < 1024; p = ctx->tree.nodes[p].parent_idx, d++) if (ctx->boxes[p].s && ctx->boxes[p].s->position == CSS_POSITION_FIXED) { fx = true; break; }
                if (fx || b->height <= 0.0) continue;
                if (b->y + b->height > most) most = b->y + b->height;
            }
            int n = (int)ceil((most - top - 0.01) / rb->mc_h);
            if (n < 1) n = 1;
            if (n > 200) n = 200;
            g_css_print.pages = n;
            rb->mc_used = n;
            css_layout_print_names(ctx, n);
        }
    }
    g_mc_clip = clip;
    hid_begin(ctx);
    dlt_begin(ctx);
    bool ok = build_display_list_impl(ctx, dl, clip, off);
    dlt_end(ctx, ok);
    hid_end();
    g_mc_clip = NULL;
    /* (print mode: the first page's area where its margins put it) */
    if (ok && g_css_print.on) {
        const float o[2] = { -roundf((float)g_css_print.ml), -roundf((float)g_css_print.mt) + roundf((float)(g_css_print.skip * (g_css_print.h + g_css_print.gap))) };
        dl_scroll_range(dl, 0, 0, o);
        /* (page-orientation: the page box turned a quarter about its corner, then back onto the sheet) */
        if (g_css_print.rot && display_list_reserve(dl, 1)) {
            float pw = (float)g_css_print.pw, ph = (float)(g_css_print.h + g_css_print.gap);   /* (the page box) */
            float Rm[6] = { 0.0f, 1.0f, -1.0f, 0.0f, ph, 0.0f };   /* (clockwise: x' = ph - y, y' = x) */
            if (g_css_print.rot < 0) { Rm[1] = -1.0f; Rm[2] = 1.0f; Rm[4] = 0.0f; Rm[5] = pw; }   /* (back: x' = y, y' = pw - x) */
            const float pc_[4] = { 0.0f, 0.0f, pw, ph };
            dl_clip_range(dl, 0, pc_);   /* (the other pages: not turned onto this one) */
            for (int k = 0; k < dl->count; k++) {
                DisplayListCmd *c = &dl->cmds[k];
                if (c->type != DL_XFORM) continue;
                const float *M = c->u.xf;
                float N[6] = { Rm[0] * M[0] + Rm[2] * M[1], Rm[1] * M[0] + Rm[3] * M[1], Rm[0] * M[2] + Rm[2] * M[3], Rm[1] * M[2] + Rm[3] * M[3],
                               Rm[0] * M[4] + Rm[2] * M[5] + Rm[4], Rm[1] * M[4] + Rm[3] * M[5] + Rm[5] };
                memcpy(c->u.xf, N, sizeof N);
            }
            memmove(dl->cmds + 1, dl->cmds, (size_t)dl->count * sizeof dl->cmds[0]);
            memset(&dl->cmds[0], 0, sizeof dl->cmds[0]);
            dl->cmds[0].type = DL_XFORM;
            memcpy(dl->cmds[0].u.xf, Rm, sizeof Rm);
            dl->count++;
        }
    }
    free(t_flt_clip);
    t_flt_clip = NULL;
    free(clip);
    free(off);
    return ok;
}

/* (::placeholder's color, the last declared: into ud's, attr() of its element's attributes) */
typedef struct { double c[4]; HtmlNode *n; double own[4]; LayoutContext *ctx; int box; double op; } DlPh;
static void dl_ph_decl(void *ud, const char *prop, const char *value, bool important)
{
    (void)important;
    DlPh *ph = (DlPh *)ud;
    if (!prop || !value) return;
    /* (its var()s: its element's custom properties) */
    char sub_[512];
    if (strstr(value, "var(") && ph->ctx) {
        if (!svg_attr_subst(ph->ctx, ph->box, value, sub_, sizeof sub_, 0)) return;
        value = sub_;
    }
    if (!strcasecmp(prop, "opacity")) {
        /* (a number or a percentage; what it makes of the placeholder's color) */
        char *e_ = NULL;
        double o_ = strtod(value, &e_);
        if (e_ == value) return;
        while (*e_ == ' ') e_++;
        if (*e_ == '%') o_ /= 100.0;
        ph->op = o_ < 0.0 ? 0.0 : o_ > 1.0 ? 1.0 : o_;
        return;
    }
    if (strcasecmp(prop, "color")) return;
    /* (inherit, unset, currentcolor: its element's color) */
    {
        const char *v_ = value;
        while (*v_ == ' ') v_++;
        if (!strncasecmp(v_, "inherit", 7) || !strncasecmp(v_, "unset", 5) || !strncasecmp(v_, "currentcolor", 12)) { memcpy(ph->c, ph->own, sizeof ph->c); return; }
    }
    char buf[512];
    size_t o = 0;
    for (const char *p = value; *p && o + 1 < sizeof buf;) {
        if (strncasecmp(p, "attr(", 5)) { buf[o++] = *p++; continue; }
        const char *q = p + 5;
        while (*q == ' ') q++;
        char nm[64];
        size_t nl = 0;
        while (*q && *q != ' ' && *q != ',' && *q != ')' && nl + 1 < sizeof nm) nm[nl++] = *q++;
        nm[nl] = 0;
        const char *fb = NULL, *fe = NULL;
        while (*q && *q != ',' && *q != ')') q++;   /* (its type) */
        if (*q == ',') { fb = q + 1; while (*q && *q != ')') q++; fe = q; }
        if (*q == ')') q++;
        const char *av = ph->n ? node_attribute_value(ph->n, nm) : NULL;
        if (av) { for (; *av && o + 1 < sizeof buf; av++) buf[o++] = *av; }
        else if (fb) { for (; fb < fe && o + 1 < sizeof buf; fb++) buf[o++] = *fb; }
        p = q;
    }
    buf[o] = 0;
    double c[4];
    if (css_layout_parse_color_text(buf, c)) memcpy(ph->c, c, sizeof c);
}

/* A text input's text: its value (a password's as bullets), else its
 * placeholder in ::placeholder's color; one line from the content box's
 * start, centred in its height, clipped to the padding box. */
static void dl_hl_decl(void *ud, const char *prop, const char *val, bool important);
static void dl_hl_finish(DlHlStyle *st, double fs);
/* (input type=file: a button, ::file-selector-button's colors, its label; what is chosen after it) */
static void paint_file_input(LayoutContext *ctx, DisplayList *dl, int i, HtmlNode *node, float op)
{
    if (!node || node->type != HTML_NODE_ELEMENT || !node->tag_name || strcasecmp(node->tag_name, "input")) return;
    const char *t = node_attribute_value(node, "type");
    if (!t || strcasecmp(t, "file")) return;
    const LayoutBox *box = &ctx->boxes[i];
    const LayoutStyle *s = box->s;
    if (box->width <= 0.0 || box->height <= 0.0 || s->writing_mode != 0 || s->appearance_none) return;
    double fs = s->font_size > 0.0 ? s->font_size : 16.0;
    float scale = (float)(fs / 16.0);
    int fslot = box->font_slot >= 0 ? box->font_slot : display_list_resolve_font_slot(s->font_family, s->font_weight, s->font_italic ? 1 : 0);
    TextShaper *font = display_list_get_font(fslot);
    if (!font) font = display_list_get_default_font();
    if (!font) return;
    DlHlStyle *st = (DlHlStyle *)calloc(1, sizeof *st);
    if (!st) return;
    st->ctx = ctx;
    st->el = i;
    css_layout_highlight_cascade(ctx, ctx->tree.nodes[i].dom_node_idx, "file-selector-button", dl_hl_decl, st);
    dl_hl_finish(st, fs);
    display_list_set_font_chain(s->font_family, s->font_weight, s->font_italic ? 1 : 0);
    text_shaper_set_spacing(0.0f, 0.0f, scale);
    text_shaper_set_features(NULL, 0);
    double cx = box->x + s->border_left + box->padding_left, cy = box->y + s->border_top + box->padding_top;
    double ch = box->content_height;
    static const char lab[] = "Choose File", none_[] = "No file chosen";
    double lw = text_shaper_span_width(font, lab, 0, sizeof lab - 1, scale);
    float bw = (float)(lw + 12.0), bx = (float)cx, by = (float)cy, bh = (float)ch;
    float bg[4] = { 239.0f / 255.0f, 239.0f / 255.0f, 239.0f / 255.0f, 1.0f }, fg[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (st->set_bg && !st->bg_cur) { bg[0] = (float)(st->bg[0] / 255.0); bg[1] = (float)(st->bg[1] / 255.0); bg[2] = (float)(st->bg[2] / 255.0); bg[3] = (float)st->bg[3]; }
    if (st->set_c) { fg[0] = (float)(st->c[0] / 255.0); fg[1] = (float)(st->c[1] / 255.0); fg[2] = (float)(st->c[2] / 255.0); fg[3] = (float)st->c[3]; }
    display_list_add_rect(dl, bx, by, bw, bh, bg[0], bg[1], bg[2], bg[3] * op);
    float br_ = 118.0f / 255.0f, bg_ = br_, bb_ = br_, ba_ = 1.0f;
    /* (its border's color, as ::file-selector-button gives it: a word of the value that is one) */
    if (st->rborder[0]) {
        char w_[160];
        const char *p_ = st->rborder;
        while (*p_) {
            while (*p_ == ' ') p_++;
            size_t k_ = 0;
            int d_ = 0;
            while (*p_ && (d_ > 0 || *p_ != ' ') && k_ + 1 < sizeof w_) { if (*p_ == '(') d_++; else if (*p_ == ')') d_--; w_[k_++] = *p_++; }
            w_[k_] = 0;
            double c4[4];
            if (k_ && css_color_parse(w_, c4)) { br_ = (float)(c4[0] / 255.0); bg_ = (float)(c4[1] / 255.0); bb_ = (float)(c4[2] / 255.0); ba_ = (float)c4[3]; break; }
        }
    }
    display_list_add_rect(dl, bx, by, bw, 1.0f, br_, bg_, bb_, ba_ * op);
    display_list_add_rect(dl, bx, by + bh - 1.0f, bw, 1.0f, br_, bg_, bb_, ba_ * op);
    display_list_add_rect(dl, bx, by, 1.0f, bh, br_, bg_, bb_, ba_ * op);
    display_list_add_rect(dl, bx + bw - 1.0f, by, 1.0f, bh, br_, bg_, bb_, ba_ * op);
    double y = cy + (ch - fs) / 2.0;
    text_shaper_shape_span(font, lab, 0, sizeof lab - 1, bx + 6.0f, (float)y, scale, false, fg[0], fg[1], fg[2], fg[3] * op, dl);
    text_shaper_shape_span(font, none_, 0, sizeof none_ - 1, bx + bw + 4.0f, (float)y, scale, false,
                           (float)s->color_r, (float)s->color_g, (float)s->color_b, (float)s->color_a * op, dl);
    text_shaper_set_spacing(0.0f, 0.0f, 1.0f);
    free(st);
}

static void paint_input_text(LayoutContext *ctx, DisplayList *dl, int i, HtmlNode *node, float op)
{
    if (!node || node->type != HTML_NODE_ELEMENT || !node->tag_name || strcasecmp(node->tag_name, "input")) return;
    if (node->store_id && dom_ns(node->store_id) != DOM_NS_HTML) return;
    const char *t = node_attribute_value(node, "type");
    static const char *const texty[] = { "text", "search", "url", "tel", "email", "password", "number" };
    bool ok = !t || !t[0];
    for (size_t k = 0; !ok && k < sizeof texty / sizeof texty[0]; k++) ok = !strcasecmp(t, texty[k]);
    int btn = t ? (!strcasecmp(t, "button") ? 1 : !strcasecmp(t, "submit") ? 2 : !strcasecmp(t, "reset") ? 3 : 0) : 0;   /* (a button's label) */
    if (!ok && !btn) return;
    const LayoutBox *box = &ctx->boxes[i];
    const LayoutStyle *s = box->s;
    if (box->width <= 0.0 || box->height <= 0.0 || s->writing_mode != 0) return;
    const char *v = node_attribute_value(node, "-cb-value");   /* (as script set it) */
    if (!v || btn) v = node_attribute_value(node, "value");
    double rgba[4] = { s->color_r, s->color_g, s->color_b, s->color_a };
    if (btn && !v) v = btn == 2 ? "Submit" : btn == 3 ? "Reset" : NULL;
    if (btn && (!v || !v[0])) return;
    /* (empty and focused: its caret at the line's start, over the placeholder if it has one -- without it,
     * a new tab's empty address bar, or a page's search box clicked into, showed no caret until a key) */
    const double tc0_[4] = { rgba[0], rgba[1], rgba[2], rgba[3] };
    bool efoc_ = (!v || !v[0]) && node->store_id && (dom_element_state(node->store_id) & DOM_ST_FOCUS);
    const char *ph0_ = !v || !v[0] ? node_attribute_value(node, "placeholder") : NULL;
    if ((!v || !v[0]) && (!ph0_ || !ph0_[0])) {
        if (!efoc_) return;
        v = "";
    } else if (!v || !v[0]) {
        v = ph0_;
        DlPh ph = { { 117.0 / 255.0, 117.0 / 255.0, 117.0 / 255.0, 1.0 }, node, { s->color_r, s->color_g, s->color_b, s->color_a }, ctx, i, 1.0 };   /* (the UA's: #757575) */
        /* (what the ::placeholder rules came to, by the element, its style and variables, the rules and
         * anything a selector sees (g_html_match_epoch: attributes, children, :hover, :focus, not style
         * attributes): cascading them for each empty input at every frame was ~1/8 of github.com's builds) */
        extern uint64_t g_html_match_epoch;
        enum { PH_N = 64 };
        static __thread struct { uint32_t node; const void *style, *props; uint64_t gen, attrs; double c[4], op; bool set; } ph_memo[PH_N];
        uint64_t ah_ = g_html_match_epoch;
        const void *pp_ = ctx->custom_props && i < ctx->tree.count ? (const void *)ctx->custom_props[i] : NULL;
        unsigned pk_ = (node->store_id * 2654435761u >> 8) % PH_N;
        if (node->store_id && ph_memo[pk_].set && ph_memo[pk_].node == node->store_id && ph_memo[pk_].style == (const void *)s &&
            ph_memo[pk_].props == pp_ && ph_memo[pk_].gen == ctx->style_gen && ph_memo[pk_].attrs == ah_) {
            memcpy(ph.c, ph_memo[pk_].c, sizeof ph.c);
            ph.op = ph_memo[pk_].op;
        } else {
            css_layout_highlight_cascade(ctx, ctx->tree.nodes[i].dom_node_idx, "placeholder", dl_ph_decl, &ph);
            if (node->store_id) {
                ph_memo[pk_].node = node->store_id; ph_memo[pk_].style = s; ph_memo[pk_].props = pp_;
                ph_memo[pk_].gen = ctx->style_gen; ph_memo[pk_].attrs = ah_;
                memcpy(ph_memo[pk_].c, ph.c, sizeof ph.c);
                ph_memo[pk_].op = ph.op;
                ph_memo[pk_].set = true;
            }
        }
        memcpy(rgba, ph.c, sizeof rgba);
        rgba[3] *= ph.op;
        if (rgba[3] <= 0.0) { if (!efoc_) return; v = ""; }
    }
    char buf[1024];
    size_t n = 0;
    bool pw = t && !strcasecmp(t, "password") && v != node_attribute_value(node, "placeholder");
    for (const unsigned char *p = (const unsigned char *)v; *p && n + 4 < sizeof buf; p++) {
        if (*p == '\n' || *p == '\r') continue;   /* (one line) */
        if (pw) { if ((*p & 0xC0) != 0x80) { memcpy(buf + n, "\xE2\x80\xA2", 3); n += 3; } }
        else buf[n++] = (char)*p;
    }
    buf[n] = 0;
    if (!n && !efoc_) return;
    double fs = s->font_size > 0.0 ? s->font_size : 16.0;
    float scale = (float)(fs / 16.0);
    int fslot = box->font_slot >= 0 ? box->font_slot : display_list_resolve_font_slot(s->font_family, s->font_weight, s->font_italic ? 1 : 0);
    TextShaper *font = display_list_get_font(fslot);
    if (!font) font = display_list_get_default_font();
    if (!font) return;
    display_list_set_font_chain(s->font_family, s->font_weight, s->font_italic ? 1 : 0);
    text_shaper_set_spacing(s->letter_spacing, s->word_spacing, scale);
    text_shaper_set_features(s->ot_tags, s->ot_n);
    double cx = box->x + s->border_left + box->padding_left, cy = box->y + s->border_top + box->padding_top;
    double cw = box->content_width, ch = box->content_height;
    double lh = text_shaper_normal_line_height(font, (float)fs);
    if (lh <= 0.0) lh = fs * 1.15;
    double w = text_shaper_span_width(font, buf, 0, n, scale);
    float sx_ = 0.0f, sy_ = 0.0f;
    bool scr_ = node->store_id && dom_scroll_get(node->store_id, &sx_, &sy_) && sx_ != 0.0f;
    /* (text-overflow: cut where it and the marker fit) */
    bool foc_ = node->store_id && (dom_element_state(node->store_id) & DOM_ST_FOCUS);   /* (focused, being edited: none) */
    bool ell_ = false;
    if ((s->text_overflow_ellipsis || s->to_str) && w > cw + 0.01 && !scr_ && !foc_ && s->direction == 0) {
        const char *mk = s->to_str ? s->to_str : "\xE2\x80\xA6";
        size_t ml = strlen(mk);
        double mw = text_shaper_span_width(font, mk, 0, ml, scale);
        size_t cut = 0;
        for (size_t q = 0; q < n;) {
            size_t e = q + 1;
            while (e < n && ((unsigned char)buf[e] & 0xC0) == 0x80) e++;
            if (text_shaper_span_width(font, buf, 0, e, scale) + mw > cw + 0.01) break;
            cut = e;
            q = e;
        }
        if (cut + ml < sizeof buf) { memcpy(buf + cut, mk, ml); n = cut + ml; buf[n] = 0; w = text_shaper_span_width(font, buf, 0, n, scale); ell_ = true; }
    } else if ((s->text_overflow_ellipsis || s->to_str) && w > cw + 0.01 && !scr_ && !foc_ && s->direction == 1 && !btn) {
        /* (right to left: the line's end at its left, the marker there; what of the text's end fits after it) */
        const char *mk = s->to_str ? s->to_str : "\xE2\x80\xA6";
        size_t ml = strlen(mk);
        double mw = text_shaper_span_width(font, mk, 0, ml, scale);
        size_t st = n;
        for (size_t q = n; q > 0;) {
            size_t b = q - 1;
            while (b > 0 && ((unsigned char)buf[b] & 0xC0) == 0x80) b--;
            if (text_shaper_span_width(font, buf, b, n, scale) + mw > cw + 0.01) break;
            st = b;
            q = b;
        }
        if (ml + (n - st) < sizeof buf) {
            memmove(buf + ml, buf + st, n - st);
            memcpy(buf, mk, ml);
            n = ml + (n - st); buf[n] = 0;
            w = text_shaper_span_width(font, buf, 0, n, scale);
            ell_ = true;
        }
    }
    double x = cx;
    /* (text-indent: the line's start that much in, a text field's one line) */
    if (!btn) {
        double ti_ = (double)s->text_indent + (double)s->text_indent_pct / 100.0 * cw;
        if (ti_ != 0.0 && s->direction == 0 && s->text_align != CSS_TEXT_ALIGN_RIGHT && s->text_align != CSS_TEXT_ALIGN_CENTER) { cx += ti_; cw -= ti_; }
    } else {
        /* (a button's label: its line's start indented, the label centred in what is left -- Amazon's search
         * button hides its "Go" with text-indent: -1000px, the magnifier its background) */
        double ti_ = (double)s->text_indent + (double)s->text_indent_pct / 100.0 * cw;
        if (ti_ != 0.0) { if (s->direction == 1) cw -= ti_; else { cx += ti_; cw -= ti_; } }
    }
    x = cx;
    /* (cut short: an overflowing line, at its start whatever its alignment) */
    if (ell_ && s->direction == 1) x = cx + cw - w;
    else if (ell_) x = cx;
    else if (btn) x = cx + (cw - w) / 2.0;
    else if (s->direction == 1 || s->text_align == CSS_TEXT_ALIGN_RIGHT) x = cx + cw - w;
    else if (s->text_align == CSS_TEXT_ALIGN_CENTER) x = cx + (cw - w) / 2.0;
    /* (where a line of its content's height puts its text: the em box centred in it, as text fragments are) */
    double y = cy + (ch - fs) / 2.0;
    {
        /* (on the baseline layout gives it: its line centred in the content box, the ascent and descent whole
         * pixels with the leading split around them, as text fragments now are) */
        float a_ = 0.8f, d_ = 0.2f, g_ = 0.0f;
        if (s->writing_mode == 0 && text_shaper_vmetrics(font, &a_, &d_, &g_) && css_layout_text_y_far(a_ + d_) &&
            fabsf(a_ - text_shaper_raw_ascent(font)) <= 1e-4f && fabsf(text_shaper_get_size_adjust(font) - 1.0f) <= 1e-4f) {
            double adv_ = s->line_height > 0.0 ? s->line_height : lh;
            double ra = round(a_ * fs), rd = round(d_ * fs);
            y = cy + (ch - adv_) / 2.0 + ra + floor((adv_ - ra - rd) / 2.0) - (double)text_shaper_raw_ascent(font) * fs;
        }
    }
    /* (a button's label of lines: each centred, one under the other, the whole centred in the content box) */
    if (btn && (strchr(v, '\n') || strchr(v, '\r'))) {
        double lhl = s->line_height > 0.0 ? s->line_height : lh;
        int nl = 1;
        for (const char *p = v; *p; p++) { if (*p == '\r') { nl++; if (p[1] == '\n') p++; } else if (*p == '\n') nl++; }
        double y0 = cy + (ch - nl * lhl) / 2.0;
        int from_ = dl->count, k = 0;
        for (const char *p = v; ; k++) {
            size_t L = strcspn(p, "\r\n");
            if (L > 0) {
                double w1 = text_shaper_span_width(font, p, 0, L, scale);
                text_shaper_shape_span(font, p, 0, L, (float)(cx + (cw - w1) / 2.0), (float)(y0 + k * lhl + (lhl - fs) / 2.0), scale, false,
                                       (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] * op, dl);
            }
            p += L;
            if (!*p) break;
            if (*p == '\r' && p[1] == '\n') p++;
            p++;
        }
        text_shaper_set_spacing(0.0f, 0.0f, 1.0f);
        text_shaper_set_features(NULL, 0);
        const float c_[4] = { (float)(box->x + s->border_left), (float)(box->y + s->border_top),
                              (float)(box->x + box->width - s->border_right), (float)(box->y + box->height - s->border_bottom) };
        dl_clip_range(dl, from_, c_);
        return;
    }
    /* (align-content start or end: that line at the top or the bottom of the content box) */
    if ((s->content_set & 2) && s->align_content != CSS_JUSTIFY_CENTER) {
        double lh_ = s->line_height > 0.0 ? s->line_height : lh;
        y = (s->align_content == CSS_JUSTIFY_FLEX_END ? cy + ch - lh_ : cy) + (lh_ - fs) / 2.0;
    }
    (void)lh;
    x -= sx_;   /* (scrolled: as far as its scrollLeft) */
    int from = dl->count;
    /* (focused, with text selected: the selection's background behind it and its color on it -- the
     * field's ::selection, else the system's Highlight -- from script's selectionStart/End, -cb-sel) */
    size_t sb_ = 0, se_ = 0;
    DlHlStyle sst_;
    const char *sel_ = foc_ && !btn && !ell_ && v != node_attribute_value(node, "placeholder") ? node_attribute_value(node, "-cb-sel") : NULL;
    unsigned s16_ = 0, e16_ = 0;
    bool caret_ = false;
    if (sel_ && sscanf(sel_, "%u,%u", &s16_, &e16_) == 2 && e16_ >= s16_) {
        caret_ = e16_ == s16_;
        /* (UTF-16 offsets to bytes of buf, walked as buf was made: line breaks dropped, a password's bullets) */
        unsigned u16 = 0;
        size_t bi = 0;
        bool got_s = false;
        for (const unsigned char *p = (const unsigned char *)v; *p && bi < n;) {
            if (!got_s && u16 >= s16_) { sb_ = bi; got_s = true; }
            if (u16 >= e16_) break;
            size_t cl = (*p & 0x80) == 0 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : 4;
            unsigned units = cl == 4 ? 2 : 1;
            bool br = *p == '\n' || *p == '\r';
            for (size_t q = 1; q < cl; q++) if (!p[q]) { cl = 1; break; }
            p += cl;
            u16 += br ? 1 : units;
            if (!br) bi += pw ? 3 : cl;
        }
        if (!got_s) sb_ = bi;
        se_ = bi > n ? n : bi;
        if (sb_ > n) sb_ = n;
    }
    if (efoc_) { caret_ = true; sb_ = se_ = 0; }
    /* (collapsed: the caret there, steady, in caret-color -- else the text's (not the placeholder's)) */
    if (caret_) {
        double cr[4] = { tc0_[0], tc0_[1], tc0_[2], tc0_[3] };
        if (s->caret_color && strcasecmp(s->caret_color, "auto") && strcasecmp(s->caret_color, "transparent")) css_layout_parse_color_text(s->caret_color, cr);
        double cx_ = x + text_shaper_span_width(font, buf, 0, sb_, scale);
        /* (empty: where its text would start, by its alignment, on a whole pixel inside its box: one on the edge, cut by its clip, was drawn two wide) */
        if (efoc_) cx_ = s->direction == 1 || s->text_align == CSS_TEXT_ALIGN_RIGHT ? cx + cw - 1.0 : s->text_align == CSS_TEXT_ALIGN_CENTER ? cx + cw / 2.0 : ceil(cx);
        double lhc = s->line_height > 0.0 ? s->line_height : lh;
        if (lhc > ch) lhc = ch;
        if (s->caret_color == NULL || strcasecmp(s->caret_color, "transparent"))
            display_list_add_rect(dl, (float)floor(cx_), (float)(cy + (ch - lhc) / 2.0), 1.0f, (float)lhc, (float)cr[0], (float)cr[1], (float)cr[2], (float)cr[3] * op);
        se_ = sb_ = 0;
    }
    if (se_ > sb_) {
        memset(&sst_, 0, sizeof sst_);
        sst_.ctx = ctx;
        sst_.el = i;
        css_hl_marks = true;
        css_layout_highlight_cascade(ctx, ctx->tree.nodes[i].dom_node_idx, "selection", dl_hl_decl, &sst_);
        css_hl_marks = false;
        dl_hl_finish(&sst_, fs);
        if (!sst_.set_bg && !sst_.set_c) {
            sst_.set_bg = sst_.set_c = 1;
            sst_.bg[0] = 181; sst_.bg[1] = 213; sst_.bg[2] = 255; sst_.bg[3] = 1;
            sst_.c[0] = sst_.c[1] = sst_.c[2] = 0; sst_.c[3] = 1;
        }
        double x0 = x + text_shaper_span_width(font, buf, 0, sb_, scale), x1 = x + text_shaper_span_width(font, buf, 0, se_, scale);
        double lhs = s->line_height > 0.0 ? s->line_height : lh;
        if (lhs > ch) lhs = ch;
        if (sst_.set_bg)
            display_list_add_rect(dl, (float)x0, (float)(cy + (ch - lhs) / 2.0), (float)(x1 - x0), (float)lhs,
                                  (float)(sst_.bg[0] / 255.0), (float)(sst_.bg[1] / 255.0), (float)(sst_.bg[2] / 255.0), (float)sst_.bg[3] * op);
        float tc_[4] = { (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] };
        if (sst_.set_c) { tc_[0] = (float)(sst_.c[0] / 255.0); tc_[1] = (float)(sst_.c[1] / 255.0); tc_[2] = (float)(sst_.c[2] / 255.0); tc_[3] = (float)sst_.c[3]; }
        if (sb_ > 0) text_shaper_shape_span(font, buf, 0, sb_, (float)x, (float)y, scale, false, (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] * op, dl);
        text_shaper_shape_span(font, buf, sb_, se_, (float)x0, (float)y, scale, false, tc_[0], tc_[1], tc_[2], tc_[3] * op, dl);
        if (se_ < n) text_shaper_shape_span(font, buf, se_, n, (float)x1, (float)y, scale, false, (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] * op, dl);
    } else if (n)
    text_shaper_shape_span(font, buf, 0, n, (float)x, (float)y, scale, false, (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] * op, dl);
    /* (given display: inline, a control the line's decorations reach into: theirs over its text too) */
    if (s->inl_ctl && w > 0.0) {
        float a0_ = 0.8f, d0_ = 0.2f, g0_ = 0.0f;
        text_shaper_vmetrics(font, &a0_, &d0_, &g0_);
        dl_text_decorations(dl, ctx, i, 0, 1, font, fs, (float)x, (float)w, (float)y + a0_ * (float)fs, op, 0);
        dl_text_decorations(dl, ctx, i, 0, 1, font, fs, (float)x, (float)w, (float)y + a0_ * (float)fs, op, 1);
    }
    text_shaper_set_spacing(0.0f, 0.0f, 1.0f);
    text_shaper_set_features(NULL, 0);
    const float c[4] = { (float)(box->x + s->border_left), (float)(box->y + s->border_top),
                         (float)(box->x + box->width - s->border_right), (float)(box->y + box->height - s->border_bottom) };
    dl_clip_range(dl, from, c);
}

/* What a native form control has inside it: meter and progress bars, a range's
 * track and thumb, a check; along the writing mode's inline axis, from its start. */
static void paint_native_control(const LayoutContext *ctx, DisplayList *dl, int i, HtmlNode *node, float op)
{
    if (!node || node->type != HTML_NODE_ELEMENT || !node->tag_name) return;
    if (node->store_id && dom_ns(node->store_id) != DOM_NS_HTML) return;   /* (another namespace's element of the name: no control) */
    const LayoutBox *box = &ctx->boxes[i];
    const char *tag = node->tag_name;
    int kind = 0;   /* (1 meter, 2 progress, 3 range, 4 checkbox, 5 radio) */
    if (!strcasecmp(tag, "meter")) kind = 1;
    else if (!strcasecmp(tag, "progress")) kind = 2;
    else if (!strcasecmp(tag, "input")) {
        const char *t = node_attribute_value(node, "type");
        if (t && !strcasecmp(t, "range")) kind = 3;
        else if (t && !strcasecmp(t, "checkbox")) kind = 4;
        else if (t && !strcasecmp(t, "radio")) kind = 5;
    }
    if (!kind || box->width <= 0.0 || box->height <= 0.0) return;
    const LayoutStyle *s = box->s;
    bool none = s->appearance_none;
    if (none && kind >= 4) return;
    /* (CSS UI 4, author border or background on a bar: it falls back to what appearance: none shows) */
    if (kind <= 2 && (s->border_top > 0.0 || s->border_right > 0.0 || s->border_bottom > 0.0 || s->border_left > 0.0 ||
                      s->background_color_a > 0.0f || s->background_image_url[0] || box->padding_left > 0.0 || box->padding_top > 0.0)) none = true;
    /* (declared at all, even as what it already was) */
    if (kind <= 2 && !none) {
        const char *st = node_attribute_value(node, "style");
        if (st && (strstr(st, "background") || strstr(st, "border") || strstr(st, "padding"))) none = true;
    }
    float x = (float)(box->x + s->border_left + box->padding_left), y = (float)(box->y + s->border_top + box->padding_top);
    float w = (float)box->content_width, h = (float)box->content_height;
    if (kind >= 4) { x = roundf(x); y = roundf(y); w = roundf(w); h = roundf(h); }   /* (a checkbox or radio: the same size wherever it sits on the pixel grid) */
    if (w <= 0.0f || h <= 0.0f) return;
    float ac[3] = { 0.0f, 0.46f, 1.0f };
    for (int p = i, d = 0; p >= 0 && d < 256; p = ctx->tree.nodes[p].parent_idx, d++) {
        const LayoutStyle *ps = ctx->boxes[p].s;
        if (ps && ps->accent_set == 2) { ac[0] = (float)s->color_r; ac[1] = (float)s->color_g; ac[2] = (float)s->color_b; break; }
        if (ps && ps->accent_set) {
            memcpy(ac, ps->accent, sizeof ac);
            float aa_ = ps->accent_a, cv_ = s->cs_dark ? 18.0f / 255.0f : 1.0f;   /* (see-through: over the Canvas) */
            if (aa_ < 1.0f && aa_ >= 0.0f) for (int q_ = 0; q_ < 3; q_++) ac[q_] = aa_ * ac[q_] + (1.0f - aa_) * cv_;
            break;
        }
    }
    /* (a checkbox with the switch attribute: a track and a thumb, at the inline start until checked; indeterminate no matter) */
    if (kind == 4 && node_attribute_value(node, "switch") && w >= 3.0f && h >= 3.0f) {
        bool on_ = (dom_element_state(node->store_id) & DOM_ST_CHECKED) != 0, dk = s->cs_dark != 0;
        bool rev_ = (s->direction == 1);
        float ec = dk ? 0.522f : 0.463f, fcv = dk ? 0.231f : 1.0f;
        if (on_) display_list_add_rect(dl, x, y, w, h, ac[0], ac[1], ac[2], op);
        else {
            display_list_add_rect(dl, x, y, w, h, ec, ec, ec, op);
            display_list_add_rect(dl, x + 1.0f, y + 1.0f, w - 2.0f, h - 2.0f, fcv, fcv, fcv, op);
        }
        float th_ = h - 4.0f, tw_ = th_ < w / 2.0f ? th_ : w / 2.0f;
        if (th_ > 0.0f && tw_ > 0.0f) {
            bool end_ = on_ != rev_;   /* (the thumb at the right: checked in ltr, unchecked in rtl) */
            float tx_ = end_ ? x + w - 2.0f - tw_ : x + 2.0f;
            if (on_) display_list_add_rect(dl, tx_, y + 2.0f, tw_, th_, 1.0f, 1.0f, 1.0f, op);
            else display_list_add_rect(dl, tx_, y + 2.0f, tw_, th_, ec, ec, ec, op);
        }
        return;
    }
    if (kind >= 4) {
        if (!(dom_element_state(node->store_id) & DOM_ST_CHECKED)) {
            if (kind == 4 && w >= 3.0f && h >= 3.0f) {
                /* (unchecked: the field and its edge) */
                bool dk = s->cs_dark != 0;
                float fc = dk ? 0.231f : 1.0f, ec = dk ? 0.522f : 0.463f;
                display_list_add_rect(dl, x, y, w, h, ec, ec, ec, op);
                display_list_add_rect(dl, x + 1.0f, y + 1.0f, w - 2.0f, h - 2.0f, fc, fc, fc, op);
            }
            return;
        }
        if (kind == 4) {
            display_list_add_rect(dl, x, y, w, h, ac[0], ac[1], ac[2], op);
            display_list_add_rect(dl, x + w * 0.2f, y + h * 0.45f, w * 0.6f, h * 0.15f, 1.0f, 1.0f, 1.0f, op);
        } else display_list_add_rect(dl, x + w * 0.25f, y + h * 0.25f, w * 0.5f, h * 0.5f, ac[0], ac[1], ac[2], op);
        return;
    }
    double mn = 0.0, mx = kind == 3 ? 100.0 : 1.0, val = kind == 3 ? 50.0 : 0.0;
    const char *a;
    if (kind != 2 && (a = node_attribute_value(node, "min"))) mn = atof(a);
    if ((a = node_attribute_value(node, "max"))) mx = atof(a);
    if ((a = node_attribute_value(node, "value"))) val = atof(a);
    else if (kind == 2) val = -1.0;
    double f = mx > mn ? (val - mn) / (mx - mn) : 0.0;
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    bool vert = s->writing_mode != 0;
    /* (the inline axis runs against the physical one: right to left, or up) */
    bool rev = (s->direction == 1) != (s->writing_mode == 4);
    float L = vert ? h : w, B = vert ? w : h;
    /* (appearance: none: the parts as ::slider-track, -fill and -thumb style them, their backgrounds) */
    if (s->appearance_none) {
        float pc[3][4];
        bool have[3] = { false, false, false };
        for (int k = 0; k < 3; k++) {
            const CssDeclaration *const *ds = NULL;
            int n = css_layout_pseudo_decls(ctx, i, 14 + k, &ds);
            for (int d = 0; d < n && ds; d++) {
                if (!ds[d]->property || !ds[d]->value) continue;
                if (strcasecmp(ds[d]->property, "background-color") && strcasecmp(ds[d]->property, "background")) continue;
                double rgba[4];
                if (css_layout_parse_color_text(ds[d]->value, rgba)) { for (int c = 0; c < 4; c++) pc[k][c] = (float)rgba[c]; have[k] = true; }
            }
        }
        if (!have[0] && !have[1] && !have[2]) { if (kind == 3) return; }
        else {
            if (have[0]) display_list_add_rect(dl, x, y, w, h, pc[0][0], pc[0][1], pc[0][2], pc[0][3] * op);
            float e = (float)(f * L);
            if (have[1] && e > 0.0f && !(kind == 2 && val < 0.0)) {
                if (vert) display_list_add_rect(dl, x, rev ? y + h - e : y, w, e, pc[1][0], pc[1][1], pc[1][2], pc[1][3] * op);
                else display_list_add_rect(dl, rev ? x + w - e : x, y, e, h, pc[1][0], pc[1][1], pc[1][2], pc[1][3] * op);
            }
            if (have[2] && kind == 3) {
                float th = B, t0 = (float)(f * (L - th));
                if (rev) t0 = L - th - t0;
                if (vert) display_list_add_rect(dl, x, y + t0, w, th, pc[2][0], pc[2][1], pc[2][2], pc[2][3] * op);
                else display_list_add_rect(dl, x + t0, y, th, h, pc[2][0], pc[2][1], pc[2][2], pc[2][3] * op);
            }
            return;
        }
    }
    float tr[3] = { 0.93f, 0.93f, 0.93f }, fc[3] = { 0.0f, 0.46f, 1.0f };
    if (kind == 1) { fc[0] = 0.0f; fc[1] = 0.6f; fc[2] = 0.2f; }
    if (none) { tr[0] = tr[1] = tr[2] = 0.8f; fc[0] = fc[1] = fc[2] = 0.4f; }
    if (kind == 3) {
        /* (a track through the middle, the thumb along it) */
        float tb = 4.0f, th = 16.0f;
        float p0 = (B - tb) * 0.5f, t0 = (float)(f * (L - th));
        if (rev) t0 = L - th - t0;
        if (vert) {
            display_list_add_rect(dl, x + p0, y, tb, h, tr[0] * 0.8f, tr[1] * 0.8f, tr[2] * 0.8f, op);
            display_list_add_rect(dl, x + (B - th) * 0.5f, y + t0, th, th, ac[0], ac[1], ac[2], op);
        } else {
            display_list_add_rect(dl, x, y + p0, w, tb, tr[0] * 0.8f, tr[1] * 0.8f, tr[2] * 0.8f, op);
            /* (its list's datalist: a tick under the track at each option's value in its range) */
            const char *lid = node_attribute_value(node, "list");
            if (lid && lid[0] && node->store_id && mx > mn) {
                NodeId doc_ = dom_owner(node->store_id), dl_ = DOM_NULL;
                uint32_t r_ = doc_ ? dom_slot(doc_) : 0;
                for (uint32_t s_ = r_; s_ && !dl_; s_ = dom_next_in_subtree(s_, r_)) {
                    if (g_dom.kind[s_] != DOM_K_ELEMENT) continue;
                    NodeId c_ = dom_id_of(s_);
                    const char *iv = dom_get_attr_str(c_, "id");
                    if (iv && !strcmp(iv, lid)) dl_ = c_;
                }
                /* (its step: 1 unless said, any for none; ticks only where a value can be) */
                double stp_ = 1.0;
                const char *sa_ = node_attribute_value(node, "step");
                bool any_ = sa_ && !strcasecmp(sa_, "any");
                if (sa_ && !any_) { char *e2_ = NULL; double sv_ = strtod(sa_, &e2_); if (e2_ != sa_ && sv_ > 0) stp_ = sv_; }
                if (dl_ && dom_tag_name(dl_) && !strcmp(dom_tag_name(dl_), "datalist")) {
                    uint32_t dr_ = dom_slot(dl_);
                    for (uint32_t s_ = dom_next_in_subtree(dr_, dr_); s_; s_ = dom_next_in_subtree(s_, dr_)) {
                        if (g_dom.kind[s_] != DOM_K_ELEMENT) continue;
                        NodeId o_ = dom_id_of(s_);
                        if (!dom_tag_name(o_) || strcmp(dom_tag_name(o_), "option")) continue;
                        if (dom_get_attr_str(o_, "disabled")) continue;
                        const char *ov = dom_get_attr_str(o_, "value");
                        if (!ov || !ov[0]) continue;
                        char *end_ = NULL;
                        double v_ = strtod(ov, &end_);
                        if (end_ == ov || v_ < mn || v_ > mx) continue;
                        if (!any_) { double q_ = (v_ - mn) / stp_; if (fabs(q_ - floor(q_ + 0.5)) > 1e-7) continue; }
                        /* (on a whole pixel, mirrored as a whole pixel the other way) */
                        float tp = floorf((float)((v_ - mn) / (mx - mn) * (L - th) + th * 0.5f));
                        if (rev) tp = floorf(L) - 1.0f - tp;
                        display_list_add_rect(dl, x + tp, y + p0 + tb + 2.0f, 1.0f, 4.0f, 0.46f, 0.46f, 0.46f, op);
                    }
                }
            }
            display_list_add_rect(dl, x + t0, y + (B - th) * 0.5f, th, th, ac[0], ac[1], ac[2], op);
        }
        return;
    }
    display_list_add_rect(dl, x, y, w, h, tr[0], tr[1], tr[2], op);
    float e = (float)(f * L);
    if (kind == 2 && val < 0.0) return;   /* (indeterminate) */
    if (e <= 0.0f) return;
    if (vert) display_list_add_rect(dl, x, rev ? y + h - e : y, w, e, fc[0], fc[1], fc[2], op);
    else display_list_add_rect(dl, rev ? x + w - e : x, y, e, h, fc[0], fc[1], fc[2], op);
}

/* The canvas's background (CSS Backgrounds §2.11.2): the root element's
 * color, else (an HTML root without one) the body's, over the whole canvas,
 * the viewport and all the document's boxes.  Returns the box it came from
 * (its own background is not painted again), -1 for none, -2 on failure. */
/* (a color through a filter of color functions only, in sRGB as browsers apply them; false: one it can't, blur, a shadow, a url) */
static bool dl_filter_color(const LayoutStyle *fs, float c[4])
{
    if (fs->filt_url) return false;
    for (int k = 0; k < fs->filt_n && k < 8; k++) {
        int t = fs->filt_t[k];
        float a = fs->filt_v[k], r = c[0], g = c[1], b = c[2], s_ = 1.0f - a;
        float m[9];
        bool mat = false;
        if (t == 1) { float v[9] = { 0.2126f + 0.7874f * s_, 0.7152f - 0.7152f * s_, 0.0722f - 0.0722f * s_, 0.2126f - 0.2126f * s_, 0.7152f + 0.2848f * s_, 0.0722f - 0.0722f * s_, 0.2126f - 0.2126f * s_, 0.7152f - 0.7152f * s_, 0.0722f + 0.9278f * s_ }; memcpy(m, v, sizeof m); mat = true; }
        else if (t == 2) { float v[9] = { 0.393f + 0.607f * s_, 0.769f - 0.769f * s_, 0.189f - 0.189f * s_, 0.349f - 0.349f * s_, 0.686f + 0.314f * s_, 0.168f - 0.168f * s_, 0.272f - 0.272f * s_, 0.534f - 0.534f * s_, 0.131f + 0.869f * s_ }; memcpy(m, v, sizeof m); mat = true; }
        else if (t == 3) { float v[9] = { 0.213f + 0.787f * a, 0.715f - 0.715f * a, 0.072f - 0.072f * a, 0.213f - 0.213f * a, 0.715f + 0.285f * a, 0.072f - 0.072f * a, 0.213f - 0.213f * a, 0.715f - 0.715f * a, 0.072f + 0.928f * a }; memcpy(m, v, sizeof m); mat = true; }
        else if (t == 4) {
            float th = a * 3.14159265f / 180.0f, cs = cosf(th), sn = sinf(th);
            float v[9] = { 0.213f + cs * 0.787f - sn * 0.213f, 0.715f - cs * 0.715f - sn * 0.715f, 0.072f - cs * 0.072f + sn * 0.928f,
                           0.213f - cs * 0.213f + sn * 0.143f, 0.715f + cs * 0.285f + sn * 0.140f, 0.072f - cs * 0.072f - sn * 0.283f,
                           0.213f - cs * 0.213f - sn * 0.787f, 0.715f - cs * 0.715f + sn * 0.715f, 0.072f + cs * 0.928f + sn * 0.072f };
            memcpy(m, v, sizeof m); mat = true;
        }
        else if (t == 5) { c[0] = a * (1.0f - r) + s_ * r; c[1] = a * (1.0f - g) + s_ * g; c[2] = a * (1.0f - b) + s_ * b; }
        else if (t == 6) c[3] *= a;
        else if (t == 7) { c[0] = r * a; c[1] = g * a; c[2] = b * a; }
        else if (t == 8) { c[0] = (r - 0.5f) * a + 0.5f; c[1] = (g - 0.5f) * a + 0.5f; c[2] = (b - 0.5f) * a + 0.5f; }
        else return false;
        if (mat) { c[0] = m[0] * r + m[1] * g + m[2] * b; c[1] = m[3] * r + m[4] * g + m[5] * b; c[2] = m[6] * r + m[7] * g + m[8] * b; }
        for (int q = 0; q < 4; q++) c[q] = c[q] < 0.0f ? 0.0f : c[q] > 1.0f ? 1.0f : c[q];
    }
    return true;
}
static int canvas_background(LayoutContext *ctx, DisplayList *dl)
{
    int root = ctx->tree.root_idx;
    if (root < 0 || root >= ctx->tree.count || !ctx->doc || !ctx->boxes[root].s) return -1;
    /* (print: each sheet's page colour first, from the hidden boxes of the host at z-index -999999001) */
    if (g_css_print.on) {
        for (int c = ctx->tree.nodes[root].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
            const LayoutStyle *hs = ctx->boxes[c].s;
            if (!hs || hs->position != CSS_POSITION_FIXED || hs->z_index != -999999001) continue;
            for (int q = ctx->tree.nodes[c].first_child_idx; q >= 0; q = ctx->tree.nodes[q].next_sibling_idx) {
                const LayoutBox *b = &ctx->boxes[q];
                if (!b->s || !(b->flags & LAYOUT_HAS_LAYOUT) || b->s->background_color_a <= 0.0f) continue;
                if (!display_list_add_rect(dl, (float)b->x, (float)b->y, (float)b->width, (float)b->height, (float)b->s->background_color_r,
                                           (float)b->s->background_color_g, (float)b->s->background_color_b, (float)b->s->background_color_a))
                    return -2;
            }
        }
    }
    int src = -1;
    if (ctx->boxes[root].s->display == CSS_DISPLAY_NONE && !g_css_print.on) return -1;   /* (a root not rendered: no canvas background) */
    if (ctx->boxes[root].s->background_color_a > 0.0f || ctx->boxes[root].s->background_image_url[0] || ctx->boxes[root].s->bg_grad || ctx->boxes[root].s->bg_nl > 1) {
        src = root;
    } else if (ctx->boxes[root].s->display == CSS_DISPLAY_NONE) {
        /* (a root not rendered: no body's to propagate, its boxes not laid out
         * and their styles not to be read) */
        return -1;
    } else {
        HtmlNode *rn = css_layout_box_node(ctx, root);
        if (!rn || rn->type != HTML_NODE_ELEMENT || !rn->tag_name || strcasecmp(rn->tag_name, "html") != 0) return -1;
        for (int c = ctx->tree.nodes[root].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
            HtmlNode *n = css_layout_box_node(ctx, c);
            if (!n || n->type != HTML_NODE_ELEMENT || !n->tag_name || strcasecmp(n->tag_name, "body") != 0) continue;
            /* (containment on either: the body's stays its own) */
            if ((ctx->boxes[c].s->background_color_a > 0.0f || ctx->boxes[c].s->background_image_url[0] || ctx->boxes[c].s->bg_grad || ctx->boxes[c].s->bg_nl > 1) &&
                ctx->boxes[c].s->display != CSS_DISPLAY_NONE && !ctx->boxes[c].s->contain_any && !ctx->boxes[root].s->contain_any)
                src = c;
            break;
        }
    }
    if (src < 0) return -1;
    /* (the root clipped by a path: its background within the clip, each box painting its own) */
    if (ctx->boxes[root].s->clip_path && !g_css_print.on) return -1;
    double w = ctx->viewport_width, h = ctx->viewport_height;
    for (int i = 0; i < ctx->tree.count; i++) {
        const LayoutBox *b = &ctx->boxes[i];
        if (!(b->flags & LAYOUT_HAS_LAYOUT) || b->s->display == CSS_DISPLAY_NONE) continue;
        if (b->x + b->width > w) w = b->x + b->width;
        if (b->y + b->height > h) h = b->y + b->height;
    }
    const LayoutStyle *s = ctx->boxes[src].s;
    float pr0 = g_css_print.on ? (float)-(g_css_print.ml + 2000.0) : 0.0f, pr1 = g_css_print.on ? (float)-(g_css_print.mt + 2000.0) : 0.0f;
    /* (print: the sheets, not past them) */
    if (g_css_print.on) {
        pr0 = (float)-g_css_print.ml;
        pr1 = (float)-g_css_print.mt;
        w = g_css_print.pw;
        h = (g_css_print.pages > 0 ? g_css_print.pages : 1) * (g_css_print.h + g_css_print.gap);
    }
    if (g_css_print.on && s->background_color_a > 0.0f) {
        /* (each page's page area) */
        int np = g_css_print.pages > 0 ? g_css_print.pages : 1;
        for (int k = 0; k < np && k < 64; k++) {
            float py = (float)(k * (g_css_print.h + g_css_print.gap)) + roundf(g_css_print.pdy[k]), px = roundf(g_css_print.pdx[k]);
            /* (the page box's padding too) */
            px -= (float)g_css_print.pad[3]; py -= (float)g_css_print.pad[0];
            if (!display_list_add_rect(dl, px, py, (float)(g_css_print.w + g_css_print.pad[1] + g_css_print.pad[3]), (float)(g_css_print.h + g_css_print.pad[0] + g_css_print.pad[2]), (float)s->background_color_r,
                                       (float)s->background_color_g, (float)s->background_color_b,
                                       (float)s->background_color_a * (float)ctx->boxes[src].opacity_eff))
                return -2;
        }
    } else if (s->background_color_a > 0.0f) {
        float bc[4] = { (float)s->background_color_r, (float)s->background_color_g, (float)s->background_color_b, (float)s->background_color_a * (float)ctx->boxes[src].opacity_eff };
        /* (the root filtered: the canvas too, as the root's painting is) */
        if (ctx->boxes[root].s->filt_n && !dl_filter_color(ctx->boxes[root].s, bc)) { bc[0] = (float)s->background_color_r; bc[1] = (float)s->background_color_g; bc[2] = (float)s->background_color_b; }
        if (!display_list_add_rect(dl, pr0, pr1, (float)ceil(w), (float)ceil(h), bc[0], bc[1], bc[2], bc[3])) return -2;
    }
    if (g_image_cache && (s->background_image_url[0] || s->bg_grad || s->bg_nl > 1)) {
        float area[4] = { 0.0f, 0.0f, (float)ceil(w), (float)ceil(h) };
        /* (positioned against the root element's box, the body's too) */
        LayoutBox pb = ctx->boxes[root];
        LayoutStyle ps = *s;
        const LayoutStyle *rs = ctx->boxes[root].s;
        ps.border_left = rs->border_left;
        ps.border_right = rs->border_right;
        ps.border_top = rs->border_top;
        ps.border_bottom = rs->border_bottom;
        pb.s = &ps;
        /* (the root transformed: the canvas not, its images where the untransformed root is) */
        if (rs->tf_text || rs->tf_rotate || rs->tf_scale || rs->has_translate) { pb.x = ctx->boxes[root].margin_left; pb.y = ctx->boxes[root].margin_top; }
        /* (a root of no height: its images placed in the viewport, as browsers do, not nowhere) */
        if (pb.height < 1.0) { pb.y = 0.0; pb.height = ctx->viewport_height; }
        if (pb.width < 1.0) { pb.x = 0.0; pb.width = ctx->viewport_width; }
        ps.img_anim = rs->img_anim;   /* (the canvas's image-animation: the root element's) */
        /* (faded as its color is: an opacity group around it) */
        float cop = (float)ctx->boxes[src].opacity_eff;
        int omi = -1;
        DisplayMask om;
        if (cop < 0.999f && cop >= 0.0f && s->bg_grad && !s->background_image_url[0]) {   /* (a gradient: not faded with the rest) */
            memset(&om, 0, sizeof om);
            om.kind = 9;
            om.image_handle = -1;
            om.x = -100000.0f; om.y = -100000.0f; om.w = 200000.0f; om.h = 200000.0f;
            om.nstops = 1;
            om.stop_pos[0] = 6.0f / 32.0f;   /* (opacity()) */
            om.rx[0] = cop;
            omi = dl_add_mask(dl, &om);
            if (omi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, omi, &om)) omi = -1;
        }
        t_bg_owner = root;
        emit_background_image(ctx, dl, &pb, area);
        t_bg_owner = -1;
        if (omi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, omi, &om);
    }
    return src;
}

/* ---- Paint order (CSS 2.1 Appendix E, simplified) ----
 * Each stacking context paints its own box, then its negative z-index
 * stacking contexts, then its block-level descendants (backgrounds,
 * borders), its floats, its inline-level content (an inline-block whole),
 * then its positioned descendants with z-index auto or 0 in tree order, then
 * the positive z-index ones.  A float, an atomic inline or a positioned box
 * with z-index auto paints like a stacking context of its own, but its
 * positioned descendants (and the stacking contexts in it) belong to the
 * enclosing stacking context, and are painted with its own layers. */
typedef struct { int *v; int n, cap; } PaintVec;

static bool pv_push(PaintVec *p, int x)
{
    if (p->n == p->cap) {
        int nc = p->cap ? p->cap * 2 : 16;
        int *nv = (int *)realloc(p->v, (size_t)nc * sizeof(int));
        if (!nv) return false;
        p->v = nv;
        p->cap = nc;
    }
    p->v[p->n++] = x;
    return true;
}

/* (contain: paint where it applies: not inline boxes, nor ruby or table
 * internals but a cell) */
static bool dl_contain_applies(const LayoutBox *b)
{
    if (b->s->ruby_int) return false;
    CssDisplay d = b->s->display;
    if (d == CSS_DISPLAY_INLINE || d == CSS_DISPLAY_NONE) return false;
    if (d == CSS_DISPLAY_OTHER && b->s->table_role != 5 && b->s->table_role != 1 && b->s->table_role != 4) return false;
    if (b->s->table_role == 2 || b->s->table_role == 3 || b->s->table_role == 6) return false;
    return true;
}
static bool dl_paint_contained(const LayoutBox *b)
{
    return b->s->contain_paint && dl_contain_applies(b);
}

/* (content-visibility applies: a box with size containment, so not an inline,
 * display: contents, ruby or table internals, nor an SVG element inside one) */
static bool dl_cv_applies(const LayoutContext *ctx, int i)
{
    const LayoutStyle *s = ctx->boxes[i].s;
    CssDisplay d = s->display;
    if (s->disp_contents || d == CSS_DISPLAY_INLINE || d == CSS_DISPLAY_NONE) return false;
    if (d == CSS_DISPLAY_OTHER && s->table_role != 5 && s->table_role != 1) return false;
    if ((s->table_role >= 2 && s->table_role <= 4) || s->table_role == 1) return false;   /* (a table: not for it either) */
    HtmlNode *n = ctx->doc ? css_layout_box_node((LayoutContext *)ctx, i) : NULL;
    if (n && n->type == HTML_NODE_ELEMENT && n->tag_name && (inside_svg(&ctx->doc->array, ctx->tree.nodes[i].dom_node_idx) ||
        !strcasecmp(n->tag_name, "ruby") || !strcasecmp(n->tag_name, "rt"))) return false;
    return true;
}

/* (whether box i is t or inside it) */
static bool dl_box_under(const LayoutContext *ctx, int i, int t)
{
    for (int p = i; p >= 0; p = ctx->tree.nodes[p].parent_idx) if (p == t) return true;
    return false;
}

/* Collapsed table borders go over the table's block content (css-tables
 * #11570): each cell's border commands [a, b), held until the paint leaves
 * its table t (i outside it, or -1 at the end), then moved to the end. */
static void dl_cb_flush(const LayoutContext *ctx, DisplayList *dl, int *t, int *a, int *b, int *n, int i)
{
    if (*n <= 0) return;
    int *tofs = (int *)malloc((size_t)(*n + 1) * sizeof(int)), *dep = (int *)malloc((size_t)(*n + 1) * sizeof(int));
    unsigned char *sel = (unsigned char *)calloc((size_t)*n + 1, 1), *lay = (unsigned char *)calloc((size_t)*n + 1, 1);
    if (!tofs || !dep || !sel || !lay) { free(tofs); free(dep); free(sel); free(lay); return; }
    int maxd = 0;
    for (int k = 0; k < *n; k++) {
        int d = 0;
        for (int p = t[k]; p >= 0; p = ctx->tree.nodes[p].parent_idx) d++;
        /* (a positioned or inline-level table paints as a layer of its own: in order, after its outer table's) */
        const LayoutStyle *ts_ = ctx->boxes[t[k]].s;
        if (ts_->position != CSS_POSITION_STATIC || ts_->inline_level || ts_->display == CSS_DISPLAY_INLINE_BLOCK) { d = 0; lay[k] = 1; }
        dep[k] = d;
        if (d > maxd) maxd = d;
        sel[k] = i < 0 || !dl_box_under(ctx, i, t[k]);
    }
    /* (a layered table's held while an outer table of its is: they go together, the outer first) */
    for (int k = 0; k < *n; k++) {
        if (!sel[k] || !lay[k]) continue;
        for (int j = 0; j < *n; j++)
            if (!sel[j] && t[j] != t[k] && dl_box_under(ctx, t[k], t[j])) { sel[k] = 0; break; }
    }
    int total = 0;
    for (int k = 0; k < *n; k++) if (sel[k]) total += b[k] - a[k];
    DisplayListCmd *tmp = total ? (DisplayListCmd *)malloc((size_t)total * sizeof(DisplayListCmd)) : NULL;
    if (!total || !tmp) { free(tmp); free(tofs); free(dep); free(sel); free(lay); return; }
    {
        /* (an inner table's under its outer one's: the deepest first) */
        int off = 0;
        for (int d = maxd; d >= 0; d--)
            for (int k = 0; k < *n; k++)
                if (dep[k] == d && sel[k]) { tofs[k] = off; off += b[k] - a[k]; }
    }
    int removed = 0, keep = 0;
    for (int k = 0; k < *n; k++) {
        int ka = a[k] - removed, kb = b[k] - removed;
        if (sel[k]) {
            memcpy(tmp + tofs[k], &dl->cmds[ka], (size_t)(kb - ka) * sizeof(DisplayListCmd));
            memmove(&dl->cmds[ka], &dl->cmds[kb], (size_t)(dl->count - kb) * sizeof(DisplayListCmd));
            dl->count -= kb - ka;
            removed += kb - ka;
        } else {
            t[keep] = t[k]; a[keep] = ka; b[keep] = kb; keep++;
        }
    }
    memcpy(&dl->cmds[dl->count], tmp, (size_t)total * sizeof(DisplayListCmd));
    dl->count += total;
    free(tmp); free(tofs); free(dep); free(sel); free(lay);
    *n = keep;
}

/* ---- 2D canvases: the solid rectangles drawn on each, by NodeId ---- */
typedef struct { uint32_t node; int n, cap; float (*r)[4]; uint32_t *c; char **url; unsigned char *free_r; } DlCanvasOps;   /* (free_r: not cut to the box) */   /* (url: an image's, else NULL) */
static DlCanvasOps *g_cv;
static int g_cv_n, g_cv_cap;

static DlCanvasOps *dl_canvas_ops(uint32_t node, bool make)
{
    for (int i = 0; i < g_cv_n; i++) if (g_cv[i].node == node) return &g_cv[i];
    if (!make) return NULL;
    if (g_cv_n == g_cv_cap) {
        int nc = g_cv_cap ? g_cv_cap * 2 : 16;
        DlCanvasOps *nv = (DlCanvasOps *)realloc(g_cv, (size_t)nc * sizeof *nv);
        if (!nv) return NULL;
        g_cv = nv;
        g_cv_cap = nc;
    }
    DlCanvasOps *o = &g_cv[g_cv_n++];
    memset(o, 0, sizeof *o);
    o->node = node;
    return o;
}

void display_list_canvas_rect(uint32_t node, float x, float y, float w, float h, uint32_t rgba, int clear)
{
    if (w < 0.0f) { x += w; w = -w; }
    if (h < 0.0f) { y += h; h = -h; }
    bool unclipped = clear == 2;
    if (unclipped) clear = 0;
    DlCanvasOps *o = dl_canvas_ops(node, !clear);
    if (!o) return;
    if (clear) {
        /* (the rectangles it covers gone; one only partly under it kept) */
        int k = 0;
        for (int i = 0; i < o->n; i++) {
            float *r = o->r[i];
            bool under = r[0] >= x - 0.01f && r[1] >= y - 0.01f && r[0] + r[2] <= x + w + 0.01f && r[1] + r[3] <= y + h + 0.01f;
            if (under) { free(o->url[i]); continue; }
            memcpy(o->r[k], r, sizeof o->r[k]);
            o->c[k] = o->c[i];
            o->url[k] = o->url[i];
            o->free_r[k] = o->free_r[i];
            k++;
        }
        o->n = k;
        return;
    }
    if (w <= 0.0f || h <= 0.0f || o->n >= 65536) return;
    if (o->n == o->cap) {
        int nc = o->cap ? o->cap * 2 : 16;
        float (*nr)[4] = (float (*)[4])realloc(o->r, (size_t)nc * sizeof *nr);
        if (!nr) return;
        o->r = nr;
        uint32_t *ncl = (uint32_t *)realloc(o->c, (size_t)nc * sizeof *ncl);
        if (!ncl) return;
        o->c = ncl;
        char **nu = (char **)realloc(o->url, (size_t)nc * sizeof *nu);
        if (!nu) return;
        o->url = nu;
        unsigned char *nf = (unsigned char *)realloc(o->free_r, (size_t)nc);
        if (!nf) return;
        o->free_r = nf;
        o->cap = nc;
    }
    o->r[o->n][0] = x; o->r[o->n][1] = y; o->r[o->n][2] = w; o->r[o->n][3] = h;
    o->c[o->n] = rgba;
    o->url[o->n] = NULL;
    o->free_r[o->n] = unclipped;
    o->n++;
}

void display_list_canvas_reset(void)
{
    for (int i = 0; i < g_cv_n; i++) {
        for (int k = 0; k < g_cv[i].n; k++) free(g_cv[i].url[k]);
        free(g_cv[i].r); free(g_cv[i].c); free(g_cv[i].url); free(g_cv[i].free_r);
    }
    g_cv_n = 0;
}

void display_list_canvas_image(uint32_t node, const char *url, float x, float y, float w, float h)
{
    if (!url || !*url) return;
    /* (no size: its natural one, when it is known) */
    if (w == 0.0f && h == 0.0f) {
        int nw = 0, nh = 0;
        if (!g_image_cache || !image_cache_natural_size(g_image_cache, url, &nw, &nh) || nw <= 0 || nh <= 0) { if (g_image_cache) image_cache_request(g_image_cache, url, 0, 0); return; }
        w = (float)nw; h = (float)nh;
    }
    display_list_canvas_rect(node, x, y, w, h, 0u, 0);
    DlCanvasOps *o = dl_canvas_ops(node, false);
    if (o && o->n > 0 && !o->url[o->n - 1] && o->c[o->n - 1] == 0u) o->url[o->n - 1] = strdup(url);
}

static bool paint_is_context(const LayoutContext *ctx, int i)
{
    const LayoutBox *b = &ctx->boxes[i];
    if (b->s->position == CSS_POSITION_FIXED || b->s->position == CSS_POSITION_STICKY) return true;
    if (b->s->wc_sc == 1 || b->s->wc_sc == 3 || b->s->wc_sc == 4) return true;   /* (4: a view-transition-name) */   /* (will-change names what makes one; 3 a transform or opacity animation) */
    if (b->s->isolate && b->s->display != CSS_DISPLAY_INLINE) return true;   /* (isolation: isolate) */
    if ((b->s->abs_cb & (1 | 2 | 4 | 8 | 16 | 512)) && b->s->display != CSS_DISPLAY_INLINE) return true;   /* (transformed: one, were the transform the identity) */
    if (b->s->z_index_set || b->s->wc_sc == 2) {
        if (b->s->position != CSS_POSITION_STATIC) return true;
        int p = ctx->tree.nodes[i].parent_idx;   /* (a flex or grid item) */
        if (p >= 0 && (ctx->boxes[p].s->display == CSS_DISPLAY_FLEX || ctx->boxes[p].s->display == CSS_DISPLAY_GRID))
            return true;
    }
    if ((b->s->clip_path || b->s->mask_kind) && b->s->display != CSS_DISPLAY_INLINE) return true;   /* (clipped by a path, masked) */
    if (b->s->blend || b->s->filt_n || b->s->filt_url || b->s->bf_n || dl_paint_contained(b) || (b->s->contain_layout && dl_contain_applies(b))) return true;   /* (mix-blend-mode, filter, containment: a stacking context, painted as z-index 0) */
    return b->s->opacity_set && b->s->opacity < 1.0;
}

typedef struct { PaintVec negs, blocks, floats, inlines, zeros, pos; } PaintLayers;

/* (a block's outline put off to after its context's content: its entry in
 * the order with this bit; what it painted kept aside till then) */
enum { OL_LATER = 1 << 29 };
static __thread unsigned char *t_ol_def;   /* (by box: 1 its outline put off) */
static __thread int t_ol_def_n;
typedef struct { int box, from, n; } OlKept;
static __thread OlKept *t_olk;
static __thread int t_olk_n, t_olk_cap;
static __thread DisplayListCmd *t_olc;
static __thread int t_olc_n, t_olc_cap;

static bool ol_has(const LayoutBox *b)
{
    return b->s->outline_style >= CSS_BORDER_SOLID && b->s->visibility == CSS_VISIBILITY_VISIBLE && !b->s->border_shape &&
           b->s->table_role == 0 && (b->flags & LAYOUT_HAS_LAYOUT);
}

/* (what the outline of box painted, [from, dl->count): kept aside) */
static void ol_keep(DisplayList *dl, int box, int from)
{
    int n = dl->count - from;
    if (n <= 0) return;
    if (t_olc_n + n > t_olc_cap) {
        int nc = (t_olc_n + n) * 2 + 16;
        DisplayListCmd *nv = (DisplayListCmd *)realloc(t_olc, (size_t)nc * sizeof *nv);
        if (!nv) return;
        t_olc = nv;
        t_olc_cap = nc;
    }
    if (t_olk_n == t_olk_cap) {
        int nc = t_olk_cap ? t_olk_cap * 2 : 16;
        OlKept *nv = (OlKept *)realloc(t_olk, (size_t)nc * sizeof *nv);
        if (!nv) return;
        t_olk = nv;
        t_olk_cap = nc;
    }
    memcpy(t_olc + t_olc_n, dl->cmds + from, (size_t)n * sizeof *t_olc);
    t_olk[t_olk_n++] = (OlKept){ box, t_olc_n, n };
    t_olc_n += n;
    dl->count = from;
}

/* (box's outline, kept aside: painted now) */
static void ol_put(DisplayList *dl, int box)
{
    for (int k = 0; k < t_olk_n; k++) {
        if (t_olk[k].box != box || !display_list_reserve(dl, t_olk[k].n)) continue;
        memcpy(dl->cmds + dl->count, t_olc + t_olk[k].from, (size_t)t_olk[k].n * sizeof *t_olc);
        dl->count += t_olk[k].n;
    }
}

/* The z-index of a stacking context with a nonzero one (0: none). */
static int paint_hoisted_z(const LayoutContext *ctx, int c)
{
    const LayoutBox *b = &ctx->boxes[c];
    if (!b->s->z_index_set || !paint_is_context(ctx, c)) return 0;
    /* (z-index applies to the positioned and to flex and grid items) */
    if (b->s->position == CSS_POSITION_STATIC) {
        int p = ctx->tree.nodes[c].parent_idx;
        if (!(p >= 0 && (ctx->boxes[p].s->display == CSS_DISPLAY_FLEX || ctx->boxes[p].s->display == CSS_DISPLAY_GRID))) return 0;
    }
    return b->s->z_index;
}

/* The positioned boxes and stacking contexts inside what paints like a
 * stacking context of its own (n): the enclosing context's (L), in tree
 * order (each paints its own subtree, a positioned one with what is
 * positioned in it in turn). */
static void paint_hoist(const LayoutContext *ctx, int n, PaintLayers *L)
{
    /* (a flex or grid container's items: in order-modified document order) */
    int kbuf[64], nk = 0;
    bool fg = ctx->boxes[n].s->display == CSS_DISPLAY_FLEX || ctx->boxes[n].s->display == CSS_DISPLAY_GRID, reo = false;
    for (int c = ctx->tree.nodes[n].first_child_idx; fg && c >= 0 && nk < 64; c = ctx->tree.nodes[c].next_sibling_idx) {
        kbuf[nk++] = c;
        if (ctx->boxes[c].s->order != 0 && ctx->boxes[c].s->position != CSS_POSITION_ABSOLUTE && ctx->boxes[c].s->position != CSS_POSITION_FIXED) reo = true;
    }
    if (reo && nk < 64) {
        #define PH_ORD(x) (ctx->boxes[x].s->position == CSS_POSITION_ABSOLUTE || ctx->boxes[x].s->position == CSS_POSITION_FIXED ? 0 : ctx->boxes[x].s->order)
        for (int a = 1; a < nk; a++) {
            int x = kbuf[a], ox = PH_ORD(x), q = a - 1;
            while (q >= 0 && PH_ORD(kbuf[q]) > ox) { kbuf[q + 1] = kbuf[q]; q--; }
            kbuf[q + 1] = x;
        }
        #undef PH_ORD
    } else reo = false;
    for (int ki = 0, c = reo ? kbuf[0] : ctx->tree.nodes[n].first_child_idx; c >= 0;
         c = reo ? (++ki < nk ? kbuf[ki] : -1) : ctx->tree.nodes[c].next_sibling_idx) {
        const LayoutBox *b = &ctx->boxes[c];
        if (b->s->display == CSS_DISPLAY_NONE) continue;
        bool sc = paint_is_context(ctx, c);
        if (sc || b->s->position != CSS_POSITION_STATIC) {
            int z = paint_hoisted_z(ctx, c);
            if (z < 0) pv_push(&L->negs, c);
            else if (z > 0) pv_push(&L->pos, c);
            else {
                pv_push(&L->zeros, c);
                if (!sc) paint_hoist(ctx, c, L);
            }
            continue;
        }
        paint_hoist(ctx, c, L);
    }
}

/* A stacking context's descendants into its layers (an atomic inline in
 * inlines as -(index + 2)).  pseudo: n only paints like one (the contexts
 * with a nonzero z-index in it went to the enclosing one). */
static void paint_walk(const LayoutContext *ctx, int n, PaintLayers *L, bool pseudo)
{
    bool flex_or_grid = ctx->boxes[n].s->display == CSS_DISPLAY_FLEX || ctx->boxes[n].s->display == CSS_DISPLAY_GRID;
    /* (flex and grid items: in order-modified document order) */
    int kbuf[64], *kids = kbuf, nk = 0, kcap = 64;
    bool reorder = false;
    for (int c = ctx->tree.nodes[n].first_child_idx; c >= 0; c = ctx->tree.nodes[c].next_sibling_idx) {
        if (nk == kcap) {
            int *nv = (int *)malloc((size_t)kcap * 2 * sizeof(int));
            if (!nv) break;
            memcpy(nv, kids, (size_t)nk * sizeof(int));
            if (kids != kbuf) free(kids);
            kids = nv;
            kcap *= 2;
        }
        kids[nk++] = c;
        if (flex_or_grid && ctx->boxes[c].s->order != 0) reorder = true;
    }
    /* (an absolutely positioned child is no item: order means nothing to it) */
    #define PW_ORD(x) (ctx->boxes[x].s->position == CSS_POSITION_ABSOLUTE || ctx->boxes[x].s->position == CSS_POSITION_FIXED ? 0 : ctx->boxes[x].s->order)
    if (reorder)
        for (int a = 1; a < nk; a++) {
            int x = kids[a], ox = PW_ORD(x), q = a - 1;
            while (q >= 0 && PW_ORD(kids[q]) > ox) { kids[q + 1] = kids[q]; q--; }
            kids[q + 1] = x;
        }
    #undef PW_ORD
    for (int ki = 0; ki < nk; ki++) {
        int c = kids[ki];
        const LayoutBox *b = &ctx->boxes[c];
        if (b->s->display == CSS_DISPLAY_NONE) continue;
        bool sc = paint_is_context(ctx, c);
        if (b->s->position != CSS_POSITION_STATIC || sc) {
            int z = sc ? paint_hoisted_z(ctx, c) : 0;
            if (pseudo) continue;   /* (the enclosing context's, hoisted) */
            if (z < 0 && sc) pv_push(&L->negs, c);
            else if (z > 0 && sc) pv_push(&L->pos, c);
            else {
                pv_push(&L->zeros, c);
                if (!sc && !pseudo) paint_hoist(ctx, c, L);
            }
            continue;
        }
        if (b->s->float_side != 0) {
            pv_push(&L->floats, c);
            if (!pseudo) paint_hoist(ctx, c, L);
            continue;
        }
        HtmlNode *dn = ctx->doc ? css_layout_box_node(ctx, c) : NULL;
        bool text = dn && dn->type == HTML_NODE_TEXT;
        if (text || (b->s->display == CSS_DISPLAY_INLINE && !b->s->inline_level)) {
            pv_push(&L->inlines, c);
            paint_walk(ctx, c, L, pseudo);
        } else if (b->s->display == CSS_DISPLAY_INLINE_BLOCK || b->s->inline_level || flex_or_grid) {
            /* (flex and grid items paint as inline blocks do: each whole, in turn) */
            pv_push(&L->inlines, -(c + 2));
            if (!pseudo) paint_hoist(ctx, c, L);
        } else if (ctx->boxes[n].s->is_fieldset && !text && ctx->boxes[n].mc_n <= 1) {
            /* (a fieldset's rendered legend and its anonymous content box's blocks: each whole, in turn, as atomic inlines) */
            pv_push(&L->inlines, -(c + 2));
            if (!pseudo) paint_hoist(ctx, c, L);
        } else {
            pv_push(&L->blocks, c);
            paint_walk(ctx, c, L, pseudo);
        }
    }
    if (kids != kbuf) free(kids);
}

/* By z-index, tree order kept among equals. */
static void paint_sort_z(const LayoutContext *ctx, PaintVec *p)
{
    for (int a = 1; a < p->n; a++) {
        int x = p->v[a], zx = ctx->boxes[x].s->z_index, b = a - 1;
        while (b >= 0 && ctx->boxes[p->v[b]].s->z_index > zx) { p->v[b + 1] = p->v[b]; b--; }
        p->v[b + 1] = x;
    }
}

static void paint_context(const LayoutContext *ctx, int root, PaintVec *out, int depth)
{
    if (depth > 200) {   /* (pathologically deep: its subtree in tree order) */
        pv_push(out, root);
        int e = subtree_end(ctx, root);
        for (int kp = DL_POS(root) + 1; kp < e; kp++) pv_push(out, DL_ON(ctx) ? t_pre[kp] : kp);
        return;
    }
    PaintLayers L;
    memset(&L, 0, sizeof(L));
    paint_walk(ctx, root, &L, root != ctx->tree.root_idx && !paint_is_context(ctx, root));
    paint_sort_z(ctx, &L.negs);
    paint_sort_z(ctx, &L.pos);
    /* (in a 3D rendering context: by depth, the eye's nearest last) */
    if (css_layout_style_keeps3d(ctx->boxes[root].s)) {
        /* (its own children: what is deeper in is flattened into one of them, at no depth of its own) */
        #define PC_D3(x) (ctx->tree.nodes[x].parent_idx == root ? css_layout_box_depth3d(ctx, x) : 0.0)
        for (int a = 1; a < L.zeros.n; a++) {
            int x = L.zeros.v[a], b = a - 1;
            double zx = PC_D3(x);
            while (b >= 0 && PC_D3(L.zeros.v[b]) > zx) { L.zeros.v[b + 1] = L.zeros.v[b]; b--; }
            L.zeros.v[b + 1] = x;
        }
        /* (behind the plane of its content and its own background: under them both) */
        int nb = 0;
        while (nb < L.zeros.n && PC_D3(L.zeros.v[nb]) < 0.0) nb++;
        for (int k = 0; k < nb; k++) paint_context(ctx, L.zeros.v[k], out, depth + 1);
        if (nb) { memmove(L.zeros.v, L.zeros.v + nb, (size_t)(L.zeros.n - nb) * sizeof L.zeros.v[0]); L.zeros.n -= nb; }
        #undef PC_D3
    }
    pv_push(out, root);
    for (int k = 0; k < L.negs.n; k++) paint_context(ctx, L.negs.v[k], out, depth + 1);
    for (int k = 0; k < L.blocks.n; k++) { int x = L.blocks.v[k]; if (x >= 0) pv_push(out, x); else paint_context(ctx, -x - 2, out, depth + 1); }
    for (int k = 0; k < L.floats.n; k++) paint_context(ctx, L.floats.v[k], out, depth + 1);
    for (int k = 0; k < L.inlines.n; k++) {
        int x = L.inlines.v[k];
        if (x >= 0) pv_push(out, x);
        else paint_context(ctx, -x - 2, out, depth + 1);
    }
    /* (a block iframe's document: as replaced content, with the inline content, over the blocks after it) */
    if (t_ol_def && ctx->doc)
        for (int k = 0; k < L.blocks.n; k++) {
            int x = L.blocks.v[k];
            if (x < 0) continue;
            HtmlNode *fn_ = x < t_ol_def_n ? css_layout_box_node(ctx, x) : NULL;
            if (fn_ && fn_->type == HTML_NODE_ELEMENT && fn_->tag_name && (!strcasecmp(fn_->tag_name, "iframe") || !strcasecmp(fn_->tag_name, "frame")) &&
                k + 1 < L.blocks.n && pv_push(out, x | OL_LATER)) t_ol_def[x] |= 2;
        }
    /* (the blocks' outlines: over the floats and the inline content) */
    if (t_ol_def && (L.floats.n || L.inlines.n))
        for (int k = 0; k < L.blocks.n; k++) {
            int x = L.blocks.v[k];
            if (x < 0) continue;
            if (x < t_ol_def_n && ol_has(&ctx->boxes[x]) && ((t_ol_def[x] & 2) || pv_push(out, x | OL_LATER))) t_ol_def[x] |= 1;
        }
    /* (inline boxes' outlines too: over the text of the lines they are on) */
    if (t_ol_def)
        for (int k = 0; k < L.inlines.n; k++) {
            int x = L.inlines.v[k];
            if (x >= 0 && x < t_ol_def_n && ctx->boxes[x].s->display == CSS_DISPLAY_INLINE && ol_has(&ctx->boxes[x]) && pv_push(out, x | OL_LATER)) t_ol_def[x] = 1;
        }
    for (int k = 0; k < L.zeros.n; k++) paint_context(ctx, L.zeros.v[k], out, depth + 1);
    for (int k = 0; k < L.pos.n; k++) paint_context(ctx, L.pos.v[k], out, depth + 1);
    free(L.negs.v); free(L.blocks.v); free(L.floats.v); free(L.inlines.v); free(L.zeros.v); free(L.pos.v);
}

/* Move what a box painted, [from, dl->count) and masks [mask_from, ...), by
 * its scrolled ancestors' offsets. */
static void dl_scroll_range(DisplayList *dl, int from, int mask_from, const float o[2])
{
    if (o[0] == 0.0f && o[1] == 0.0f) return;
    for (int k = from; k < dl->count; k++) {
        DisplayListCmd *cmd = &dl->cmds[k];
        cmd->x -= o[0];
        cmd->y -= o[1];
        if (cmd->type == DL_BORDER) { cmd->u.border.x -= o[0]; cmd->u.border.y -= o[1]; }
    }
    for (int k = mask_from; k < dl->mask_count; k++) {
        DisplayMask *m = &dl->masks[k];
        m->x -= o[0];
        m->y -= o[1];
        if (m->kind != 9) { m->ix -= o[0]; m->iy -= o[1]; }   /* (a filter's: a drop-shadow's offsets) */
        dl_mask_move_clip(m, -o[0], -o[1]);
    }
}

/* ---- Text boxes' commands, kept from one build to the next ----
 *
 * What a text box painted (its glyphs, the rectangles of its shadows'
 * decorations), before the loop moves it by scroll offsets and clips it:
 * the next build, after one layout that carried the box over as it was
 * (flow_reused: its subtree copied, only moved), copies it moved by as much
 * as the box was, rather than painting the box again.  Only where nothing
 * from outside the box goes in: no decoration of an ancestor reaches it
 * (dl_deco_reach), no highlight on the page, no caret, autospace or
 * ::first-line in it, nothing painted for it before (a split inline's
 * pieces), and its painting left the loop as it found it (no mask, group,
 * outline or clip-text it opened) and made rectangles and glyphs alone.
 * The key: the box's style slot (style_left: as it was), size, opacity,
 * fragments and text.  CYBER_DL_TEXT_REUSE=0 turns it off. */
typedef struct DlTxt {
    uint64_t key;
    float x0, y0;
    int off, n;
    int si_a, si_b, si_ga, si_gb;   /* (its skip-ink state after it, from its first command) */
    float si_end, si_by;
    unsigned char si;               /* (0: left as it was; 1: its own) */
    unsigned char valid;
} DlTxt;
typedef struct DlTxtSet {
    DlTxt *e;
    int n;
    DisplayListCmd *pool;
    int pool_n, pool_cap;
} DlTxtSet;
static __thread DlTxtSet t_dlt_old, t_dlt_new;
static __thread const LayoutContext *t_dlt_ctx;
static __thread uint64_t t_dlt_gen;
static __thread bool t_dlt_on, t_dlt_reuse;
static __thread unsigned char *t_deco;
static __thread int t_deco_cap;
static __thread int t_dlt_hits, t_dlt_kept;

static bool dlt_set_size(DlTxtSet *s, int n)
{
    DlTxt *e = (DlTxt *)calloc((size_t)n + 1, sizeof(DlTxt));
    if (!e) return false;
    free(s->e);
    s->e = e;
    s->n = n;
    s->pool_n = 0;
    return true;
}

static bool dlt_pool_add(DlTxtSet *s, const DisplayListCmd *c, int n, int *off)
{
    if (s->pool_n + n > s->pool_cap) {
        int cap = s->pool_cap ? s->pool_cap : 4096;
        while (cap < s->pool_n + n) cap *= 2;
        DisplayListCmd *p = (DisplayListCmd *)realloc(s->pool, sizeof(DisplayListCmd) * (size_t)cap);
        if (!p) return false;
        s->pool = p;
        s->pool_cap = cap;
    }
    memcpy(s->pool + s->pool_n, c, sizeof(DisplayListCmd) * (size_t)n);
    *off = s->pool_n;
    s->pool_n += n;
    return true;
}

/* (whether an ancestor's text decoration reaches box i's text, as
 * dl_text_decorations walks up for it: per box, from its parent's) */
static void dl_deco_reach(const LayoutContext *ctx)
{
    int n = ctx->tree.count;
    if (t_deco_cap < n) {
        unsigned char *nv = (unsigned char *)realloc(t_deco, (size_t)n + 1);
        if (!nv) { t_dlt_on = false; return; }
        t_deco = nv;
        t_deco_cap = n;
    }
    for (int k = 0; k < n; k++) {
        int x = ctx->tree.preorder[k];
        int p = ctx->tree.nodes[x].parent_idx;
        unsigned char v = 0;
        if (p >= 0) {
            const LayoutStyle *ps = ctx->boxes[p].s;
            bool deco = ps->text_decoration_set && ps->text_decoration;
            bool blocker = ps->float_side || ps->position == CSS_POSITION_ABSOLUTE || ps->position == CSS_POSITION_FIXED ||
                           (ps->display == CSS_DISPLAY_INLINE_BLOCK && !ps->inl_ctl) || ps->inline_level;
            v = deco || (!blocker && t_deco[p]);
        }
        t_deco[x] = v;
    }
}

/* (once: getenv scans the whole environment, and the build asked at every frame) */
static int dlt_log(void)
{
    static int on = -1;
    if (on < 0) on = getenv("CYBER_DL_TEXT_LOG") ? 1 : 0;
    return on;
}
static void dlt_begin(const LayoutContext *ctx)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_DL_TEXT_REUSE"); env = !(e && e[0] == '0'); }
    t_dlt_hits = t_dlt_kept = 0;
    t_dlt_on = env && !g_hl_nseg && !g_css_print.on && ctx->flow_reused && ctx->style_left && ctx->doc;
    t_dlt_reuse = t_dlt_on && t_dlt_ctx == ctx && t_dlt_gen + 1 == ctx->layout_gen && t_dlt_old.e;
    if (t_dlt_on && !dlt_set_size(&t_dlt_new, ctx->tree.count)) t_dlt_on = false;
    if (t_dlt_on) dl_deco_reach(ctx);
    if (dlt_log()) {
        int fr_ = 0, sl_ = 0, both_ = 0;
        for (int k = 0; k < ctx->tree.count; k++) {
            bool a_ = ctx->flow_reused && k < ctx->flow_reused_n && ctx->flow_reused[k], b_ = ctx->style_left && ctx->style_left[k];
            fr_ += a_; sl_ += b_; both_ += a_ && b_;
        }
        fprintf(stderr, "[dl-text] begin: gen %llu (last %llu, same ctx %d), reused %d, style left %d, both %d\n", (unsigned long long)ctx->layout_gen, (unsigned long long)t_dlt_gen, t_dlt_ctx == ctx, fr_, sl_, both_);
    }
    if (!t_dlt_on) t_dlt_reuse = false;
}

static void dlt_end(const LayoutContext *ctx, bool ok)
{
    if (!t_dlt_on || !ok) { t_dlt_ctx = NULL; return; }
    DlTxtSet t = t_dlt_old;
    t_dlt_old = t_dlt_new;
    t_dlt_new = t;
    t_dlt_ctx = ctx;
    t_dlt_gen = ctx->layout_gen;
    if (dlt_log()) fprintf(stderr, "[dl-text] copied %d, kept %d\n", t_dlt_hits, t_dlt_kept);
}

/* Box i's key, 0 if it is not one to keep. */
static uint64_t dlt_key(const LayoutContext *ctx, int i, const HtmlNode *node, float op)
{
    const LayoutBox *box = &ctx->boxes[i];
    if (!t_dlt_on || t_deco[i] ||
        t_caret_box == i || box->s->autospace || box->s->writing_mode != 0 || box->s->text_decoration_set ||
        box->s->font_palette)   /* (a palette by name: its @font-palette-values rule may change, the style not) */
        return 0;
    if (ctx->pieces && i < ctx->pieces_n && ctx->pieces[i].n) return 0;
    const LayoutTextFragList *tfl = ctx->text_frags && i < ctx->text_frags_n ? &ctx->text_frags[i] : NULL;
    const char *t = css_layout_node_text((LayoutContext *)ctx, (HtmlNode *)node);
    if (!t) return 0;
    uint64_t h = 1469598103934665603ull;
    #define DLT_MIX(v) do { uint64_t w_ = 0; memcpy(&w_, &(v), sizeof(v) < 8 ? sizeof(v) : 8); h = (h ^ w_) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; } while (0)
    const void *sp = box->s;
    DLT_MIX(sp);
    DLT_MIX(box->width);
    DLT_MIX(box->height);
    DLT_MIX(op);
    int fn = tfl ? tfl->n : 0;
    DLT_MIX(fn);
    for (int q = 0; q < fn; q++) {
        const LayoutTextFrag *f = &tfl->f[q];
        if (f->fl) return 0;
        DLT_MIX(f->start); DLT_MIX(f->end); DLT_MIX(f->dx); DLT_MIX(f->dy); DLT_MIX(f->w);
        DLT_MIX(f->level); DLT_MIX(f->ellipsis); DLT_MIX(f->ell_by); DLT_MIX(f->ell_dir); DLT_MIX(f->ell_abs);
        DLT_MIX(f->ell_top); DLT_MIX(f->ell_dx); DLT_MIX(f->jls); DLT_MIX(f->ov);
    }
    size_t tl = strlen(t);
    for (size_t k = 0; k + 8 <= tl; k += 8) { uint64_t w_; memcpy(&w_, t + k, 8); DLT_MIX(w_); }
    for (size_t k = tl & ~(size_t)7; k < tl; k++) { unsigned char c_ = (unsigned char)t[k]; DLT_MIX(c_); }
    DLT_MIX(tl);
    #undef DLT_MIX
    return h ? h : 1;
}

static bool build_display_list_impl(LayoutContext *ctx, DisplayList *dl, float (*clip)[4], float (*off)[2])
{
    TextShaper *default_font = display_list_get_default_font();
    int pending_box = -1, pending_from = 0, pending_mask = 0;
    t_caret_box = -1;   /* (nothing of another page's caret) */
    /* Open masks: each covers its box's subtree, [start, end) of the layout
     * indices.  Every such mask is also noted (reg_*), so a descendant
     * painted after its subtree was left (a positioned one) opens it again. */
    int mask_start[64], mask_end[64], mask_idx[64], nmask = 0;
    int ct_P[16], ct_E[16], ct_m0[16], ct_box[16], ct_end[16], n_ct = 0;   /* (background-clip: text over gradients and images) */
    t_ctm_n = 0;
    int grp_s[64], grp_e[64], ngrp = 0;   /* (opacity groups: what they fade, faded once) */
    float grp_o[64];
    enum { REG_MAX = 512 };
    int reg_start[REG_MAX], reg_end[REG_MAX], reg_idx[REG_MAX], nreg = 0;
    dl_positions(ctx);
    int canvas_src = canvas_background(ctx, dl);
    if (canvas_src == -2) return false;

    /* (kept from build to build on this thread) */
    static __thread PaintVec order;
    order.n = 0;
    t_olk_n = t_olc_n = 0;
    if (t_ol_def_n < ctx->tree.count) {
        unsigned char *nv = (unsigned char *)realloc(t_ol_def, (size_t)ctx->tree.count);
        if (nv) { t_ol_def = nv; t_ol_def_n = ctx->tree.count; }
    }
    if (t_ol_def) memset(t_ol_def, 0, (size_t)t_ol_def_n);
    if (ctx->tree.root_idx >= 0) paint_context(ctx, ctx->tree.root_idx, &order, 0);
    /* (the top layer: an open popover or modal dialog, out of the flow, after everything, its subtree with it) */
    if (ctx->doc && order.n > 1) {
        int *tmp = NULL;
        /* (in the order they went in: the boxes sorted by it) */
        int tl[64], ntl = 0;
        for (int t = 0; t < ctx->tree.count; t++) {
            const LayoutStyle *ts = ctx->boxes[t].s;
            if (!ts || ts->display == CSS_DISPLAY_NONE || (ts->position != CSS_POSITION_FIXED && ts->position != CSS_POSITION_ABSOLUTE)) continue;
            const HtmlNode *tn = css_layout_box_node(ctx, t);
            if (!tn || tn->type != HTML_NODE_ELEMENT || !tn->store_id || !((dom_element_state(tn->store_id) & (DOM_ST_POPOVER_OPEN | DOM_ST_MODAL)) || node_attribute_value((HtmlNode *)tn, "popover"))) continue;
            if (ntl < 64) {
                uint32_t sq = dom_top_seq(tn->store_id);
                int at = ntl++;
                while (at > 0 && dom_top_seq(css_layout_box_node(ctx, tl[at - 1])->store_id) > sq) { tl[at] = tl[at - 1]; at--; }
                tl[at] = t;
            }
        }
        for (int ti = 0; ti < ntl; ti++) {
            int t = tl[ti];
            const LayoutStyle *ts = ctx->boxes[t].s;
            if (!ts || ts->display == CSS_DISPLAY_NONE || (ts->position != CSS_POSITION_FIXED && ts->position != CSS_POSITION_ABSOLUTE)) continue;
            const HtmlNode *tn = css_layout_box_node(ctx, t);
            if (!tn || tn->type != HTML_NODE_ELEMENT || !tn->store_id || !((dom_element_state(tn->store_id) & (DOM_ST_POPOVER_OPEN | DOM_ST_MODAL)) || node_attribute_value((HtmlNode *)tn, "popover"))) continue;   /* (a popover still shown: leaving the top layer as its overlay transition goes) */
            if (!tmp && !(tmp = (int *)malloc((size_t)order.n * sizeof(int)))) break;
            int a = 0, m = 0;
            for (int k = 0; k < order.n; k++) {
                int v = order.v[k], bi = v >= 0 ? (v & ~OL_LATER) : -1;
                bool bd_ = false;   /* (its ::backdrop, the sibling just before it: under it, in the top layer) */
                if (bi >= 0 && bi < ctx->tree.count && ctx->tree.nodes[bi].next_sibling_idx == t) {
                    const HtmlNode *bn_ = css_layout_box_node(ctx, bi);
                    bd_ = bn_ && bn_->tag_name && !strcmp(bn_->tag_name, "::backdrop");
                }
                bool mine_ = bi >= 0 && bi < ctx->tree.count && (bd_ || dl_box_under(ctx, bi, t));
                /* (not one of a top layer box nested in it, with a place of its own) */
                for (int tj = 0; mine_ && !bd_ && tj < ntl; tj++) {
                    int t2 = tl[tj];
                    if (t2 == t || !dl_box_under(ctx, t2, t)) continue;
                    if (bi == t2 || dl_box_under(ctx, bi, t2) || (ctx->tree.nodes[bi].next_sibling_idx == t2 && ctx->tree.nodes[t2].prev_sibling_idx == bi && css_layout_box_node(ctx, bi) && css_layout_box_node(ctx, bi)->tag_name && !strcmp(css_layout_box_node(ctx, bi)->tag_name, "::backdrop"))) mine_ = false;
                }
                if (mine_ && bd_) { memmove(tmp + 1, tmp, (size_t)m * sizeof(int)); tmp[0] = v; m++; }   /* (its backdrop first, whatever z-index says) */
                else if (mine_) tmp[m++] = v;
                else order.v[a++] = v;
            }
            if (m) memcpy(order.v + a, tmp, (size_t)m * sizeof(int));
        }
        free(tmp);
    }
    /* (each box's top layer root: a modal dialog, a showing popover or a backdrop above it, -1 none;
     * what its ancestors outside that do (transforms, opacity, filters, masks) does not reach it) */
    int *tl_root = NULL;
    for (int t = 0; t < ctx->tree.count; t++) {
        const LayoutStyle *ts = ctx->boxes[t].s;
        if (!ts || (ts->position != CSS_POSITION_FIXED && ts->position != CSS_POSITION_ABSOLUTE) || !dl_top_layer_box(ctx, t)) continue;
        if (!tl_root) {
            tl_root = (int *)malloc((size_t)ctx->tree.count * sizeof(int));
            if (!tl_root) break;
            for (int q = 0; q < ctx->tree.count; q++) tl_root[q] = -1;
        }
        for (int q = 0; q < ctx->tree.count; q++) if (q == t || dl_box_under(ctx, q, t)) { if (tl_root[q] < 0 || dl_box_under(ctx, t, tl_root[q])) tl_root[q] = t; }
    }
    /* (a canvas laid out for drawElementImage: each box's child of it, -1 none; where that child was drawn,
     * as a translation of what it paints; one not drawn paints nothing) */
    int *dc_root = NULL;
    float (*dc_t)[4] = NULL;   /* (scale x, y about the child's corner, then translation) */
    float (*dc_cv)[4] = NULL;  /* (the canvas's content box, on the page) */
    unsigned char *dc_drawn = NULL;
    bool dc_any = false;
    for (int c = 0; c < ctx->tree.count; c++) {
        int p = ctx->tree.nodes[c].parent_idx;
        if (p < 0) continue;
        HtmlNode *pn = css_layout_box_node(ctx, p), *cn = css_layout_box_node(ctx, c);
        /* (a display: contents child of it, a slot say: not a child of its own; its children the canvas's) */
        if (ctx->boxes[c].s && ctx->boxes[c].s->disp_contents) continue;
        for (int d_ = 0; d_ < 8 && p >= 0 && ctx->boxes[p].s && ctx->boxes[p].s->disp_contents && ctx->tree.nodes[p].parent_idx >= 0; d_++) {
            p = ctx->tree.nodes[p].parent_idx;
            pn = css_layout_box_node(ctx, p);
        }
        /* (a drawable element deeper in it: drawn on its own, not with the child it is in) */
        if (cn && cn->type == HTML_NODE_ELEMENT && cn->store_id && !(pn && pn->type == HTML_NODE_ELEMENT && pn->tag_name && !strcasecmp(pn->tag_name, "canvas")) &&
            node_attribute_value(cn, "drawable"))
            for (int a = ctx->tree.nodes[p].parent_idx, d = 0; a >= 0 && d < 64; a = ctx->tree.nodes[a].parent_idx, d++) {
                HtmlNode *an = css_layout_box_node(ctx, a);
                if (an && an->type == HTML_NODE_ELEMENT && an->tag_name && !strcasecmp(an->tag_name, "canvas")) { p = a; pn = an; break; }
            }
        if (!pn || pn->type != HTML_NODE_ELEMENT || !pn->tag_name || strcasecmp(pn->tag_name, "canvas") || !pn->store_id) continue;
        if (!node_attribute_value(pn, "content") && !node_attribute_value(pn, "layoutsubtree")) continue;
        if (!cn || cn->type != HTML_NODE_ELEMENT || !cn->store_id) continue;
        if (!dc_root) {
            dc_root = (int *)malloc((size_t)ctx->tree.count * sizeof(int));
            dc_t = (float (*)[4])calloc((size_t)ctx->tree.count, sizeof(*dc_t));
            dc_drawn = (unsigned char *)calloc((size_t)ctx->tree.count, 1);
            dc_cv = (float (*)[4])calloc((size_t)ctx->tree.count, sizeof(*dc_cv));
            if (!dc_root || !dc_t || !dc_drawn || !dc_cv) { free(dc_root); free(dc_t); free(dc_drawn); free(dc_cv); dc_root = NULL; dc_t = NULL; dc_drawn = NULL; dc_cv = NULL; break; }
            for (int q = 0; q < ctx->tree.count; q++) dc_root[q] = -1;
        }
        for (int q = 0; q < ctx->tree.count; q++) if (q == c || dl_box_under(ctx, q, c)) {
            /* (in the top layer, a modal dialog in it say: on the page, never in the canvas) */
            if (tl_root && tl_root[q] >= 0 && tl_root[q] != c && dl_box_under(ctx, tl_root[q], c)) { dc_root[q] = -1; continue; }
            dc_root[q] = c;
        }
        float d[4];
        int bw = 0, bh = 0;
        if (canvas2d_elem_draw(pn->store_id, cn->store_id, d, &bw, &bh) && bw > 0 && bh > 0) {
            const LayoutBox *cb = &ctx->boxes[p];
            double cx = cb->x + cb->s->border_left + cb->padding_left, cy = cb->y + cb->s->border_top + cb->padding_top;
            double cw = cb->width - cb->s->border_left - cb->s->border_right - cb->padding_left - cb->padding_right;
            double ch = cb->height - cb->s->border_top - cb->s->border_bottom - cb->padding_top - cb->padding_bottom;
            double kx = cw / bw, ky = ch / bh;
            /* (a size given: scaled to it from its border box) */
            double sx = 1.0, sy = 1.0, ew = ctx->boxes[c].width, eh = ctx->boxes[c].height;
            double ex = ctx->boxes[c].x, ey = ctx->boxes[c].y;
            /* (an inline: the boxes in it, together) */
            if (ctx->boxes[c].s->display == CSS_DISPLAY_INLINE) {
                double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
                for (int q = 0; q < ctx->tree.count; q++) {
                    if (dc_root[q] != c || q == c) continue;
                    const LayoutBox *qb = &ctx->boxes[q];
                    if (qb->width <= 0.0 || qb->height <= 0.0) continue;
                    if (qb->x < x0) x0 = qb->x;
                    if (qb->y < y0) y0 = qb->y;
                    if (qb->x + qb->width > x1) x1 = qb->x + qb->width;
                    if (qb->y + qb->height > y1) y1 = qb->y + qb->height;
                }
                if (x1 > x0 && y1 > y0) { ex = x0; ey = y0; ew = x1 - x0; eh = y1 - y0; }
            } else if (ctx->boxes[c].s->has_translate) {
                /* (its own translation: the element drawn where it was laid out, its content moved within that) */
                const LayoutStyle *es_ = ctx->boxes[c].s;
                ex -= es_->translate_x + es_->translate_xpct * ew;
                ey -= es_->translate_y + es_->translate_ypct * eh;
            }
            if (d[2] > 0 && ew > 0) sx = d[2] * kx / ew;
            if (d[3] > 0 && eh > 0) sy = d[3] * ky / eh;
            dc_t[c][0] = (float)sx; dc_t[c][1] = (float)sy;
            dc_t[c][2] = (float)(cx + d[0] * kx - ex * sx);
            dc_t[c][3] = (float)(cy + d[1] * ky - ey * sy);
            dc_drawn[c] = 1;
            dc_any = true;
            dc_cv[c][0] = (float)cx; dc_cv[c][1] = (float)cy; dc_cv[c][2] = (float)(cx + cw); dc_cv[c][3] = (float)(cy + ch);
            /* (cut to the canvas: its content box, back in the child's own coordinates; and to the part of the child
             * drawn, its border box when no part was given: no ink overflow) */
            float sr[4] = { 0, 0, (float)ew, (float)eh };
            canvas2d_elem_src(pn->store_id, cn->store_id, sr);
            if (ctx->boxes[c].s->display == CSS_DISPLAY_INLINE && sr[2] <= 0.0f && sr[3] <= 0.0f) { sr[2] = (float)ew; sr[3] = (float)eh; }
            float s0 = (float)ex + sr[0], s1 = (float)ey + sr[1], s2 = s0 + sr[2], s3 = s1 + sr[3];
            for (int q = 0; clip && q < ctx->tree.count; q++) {
                if (dc_root[q] != c) continue;
                float r0 = (float)((cx - dc_t[c][2]) / sx), r1 = (float)((cy - dc_t[c][3]) / sy);
                float r2 = (float)((cx + cw - dc_t[c][2]) / sx), r3 = (float)((cy + ch - dc_t[c][3]) / sy);
                if (r0 < s0) r0 = s0;
                if (r1 < s1) r1 = s1;
                if (r2 > s2) r2 = s2;
                if (r3 > s3) r3 = s3;
                if (clip[q][0] < r0) clip[q][0] = r0;
                if (clip[q][1] < r1) clip[q][1] = r1;
                if (clip[q][2] > r2) clip[q][2] = r2;
                if (clip[q][3] > r3) clip[q][3] = r3;
            }
        }
    }
    bool any_mc = false;
    for (int k = 0; k < ctx->tree.count && !any_mc; k++) any_mc = ctx->boxes[k].mc_n > 0;
    /* (transforms beyond a translation: each box's commands under its own
     * and its ancestors', a DL_XFORM where that changes) */
    bool any_tf = false;
    for (int k = 0; k < ctx->tree.count && !any_tf; k++) {
        const LayoutStyle *ks = ctx->boxes[k].s;
        any_tf = ks && (ks->tf_text || ks->tf_rotate || ks->tf_scale || ks->op_kind);
    }
    bool any3d = false;
    /* (only what paints: under display: none a box may never have been styled) */
    for (int k = 0; k < order.n && !any3d; k++) {
        const LayoutStyle *ks = ctx->boxes[order.v[k] & ~OL_LATER].s;
        if (ks && ks->display != CSS_DISPLAY_NONE) any3d = css_layout_style_3d(ks);
    }
    t_mc_flat = !any3d;
    if (t_dlp_rec) {
        if (!any_tf) dlp_no("no transforms");
        if (any3d) dlp_no("3D");
        if (dc_any || dc_root) dlp_no("canvas children");
        if (tl_root) dlp_no("top layer");
        if (any_mc && !dlp_cols_env()) dlp_no("columns");
    }
    /* (each box's nearest transformed box, itself or an ancestor, -1 none: a box under none maps as it is,
     * no walk to the root for each of them.  CYBER_DL_TFA=0: walked) */
    {
        static int tfa_env = -1;
        if (tfa_env < 0) { const char *e_ = getenv("CYBER_DL_TFA"); tfa_env = !(e_ && e_[0] == '0'); }
        static __thread int *tfa_v;
        static __thread int tfa_cap;
        int nb_ = ctx->tree.count;
        bool tfa_ok = false;
        if (tfa_env && any_tf && !any3d && ctx->tree.preorder && nb_ > 0) {
            if (tfa_cap < nb_) {
                int *nv_ = (int *)realloc(tfa_v, sizeof(int) * (size_t)nb_);
                if (nv_) { tfa_v = nv_; tfa_cap = nb_; }
            }
            if (tfa_cap >= nb_) {
                for (int k = 0; k < nb_; k++) tfa_v[k] = -2;   /* (-2: not reached in order, walked) */
                for (int k = 0; k < nb_; k++) {
                    int x = ctx->tree.preorder[k];
                    if (x < 0 || x >= nb_) continue;
                    const LayoutStyle *ks = ctx->boxes[x].s;
                    int p_ = ctx->tree.nodes[x].parent_idx;
                    tfa_v[x] = ks && (ks->tf_text || ks->tf_rotate || ks->tf_scale || ks->op_kind) ? x : p_ < 0 ? -1 : p_ < nb_ ? tfa_v[p_] : -2;
                }
                tfa_ok = true;
            }
        }
        t_tfa = tfa_ok ? tfa_v : NULL;
        t_tfa_n = tfa_ok ? nb_ : 0;
    }
    if (any3d) any_tf = true;
    if (dc_any) any_tf = true;
    bool pending_hidden = false;
    /* (a box in columns opened a mask over its subtree: what it and the subtree
     * paint goes through the columns as one, once the mask has closed) */
    bool mc_hold = false;
    int hold_from = 0, hold_box = -1, hold_level = 0;
    float hold_xf[6];
    float range_xf[6] = { 1, 0, 0, 1, 0, 0 };
    text_shaper_set_raster_scale(1.0f);
    float cur_xf[6] = { 1, 0, 0, 1, 0, 0 };
    enum { CBMAX = 256 };
    int cbt[CBMAX], cba[CBMAX], cbb[CBMAX], ncb = 0;   /* (collapsed cell borders waiting for their table's end) */

    /* (a text box whose painting is being kept: dlt_key; the loop's state as it began) */
    int rec_i = -1, rec_from = 0;
    uint64_t rec_key = 0;
    int rec_st[10];
    const DisplayList *rec_si_dl = NULL;
    int rec_si[4];
    float rec_sif[2];
    #define DLT_STATE(a_) do { (a_)[0] = nmask; (a_)[1] = ngrp; (a_)[2] = n_ct; (a_)[3] = ncb; (a_)[4] = nreg; (a_)[5] = dl->mask_count; \
                               (a_)[6] = t_olk_n; (a_)[7] = t_olc_n; (a_)[8] = t_ctm_n; (a_)[9] = (int)mc_hold; } while (0)
    #define DLT_FINISH() do { \
        if (rec_i >= 0) { \
            int st_[10]; DLT_STATE(st_); \
            bool ok_ = !pending_hidden && !memcmp(st_, rec_st, sizeof st_) && dl->count >= rec_from; \
            for (int q_ = rec_from; ok_ && q_ < dl->count; q_++) ok_ = dl->cmds[q_].type == DL_GLYPH || dl->cmds[q_].type == DL_RECT; \
            DlTxt *ne_ = &t_dlt_new.e[rec_i]; \
            ne_->si = 0; \
            bool si_moved_ = t_si_dl != rec_si_dl || t_si_a != rec_si[0] || t_si_b != rec_si[1] || t_si_ga != rec_si[2] || t_si_gb != rec_si[3] || \
                             t_si_end != rec_sif[0] || t_si_by != rec_sif[1]; \
            if (ok_ && si_moved_) { \
                ok_ = t_si_dl == dl && t_si_a >= rec_from && t_si_b >= rec_from && t_si_ga >= rec_from && t_si_gb >= rec_from; \
                if (ok_) { ne_->si = 1; ne_->si_a = t_si_a - rec_from; ne_->si_b = t_si_b - rec_from; ne_->si_ga = t_si_ga - rec_from; \
                           ne_->si_gb = t_si_gb - rec_from; ne_->si_end = t_si_end - (float)ctx->boxes[rec_i].x; ne_->si_by = t_si_by - (float)ctx->boxes[rec_i].y; } \
            } \
            if (ok_ && dlt_pool_add(&t_dlt_new, dl->cmds + rec_from, dl->count - rec_from, &ne_->off)) { \
                ne_->key = rec_key; ne_->n = dl->count - rec_from; ne_->x0 = (float)ctx->boxes[rec_i].x; ne_->y0 = (float)ctx->boxes[rec_i].y; \
                ne_->valid = 1; t_dlt_kept++; \
            } \
            rec_i = -1; \
        } \
    } while (0)
    for (int k = 0; k < order.n; k++) {
        int i = order.v[k] & ~OL_LATER;
        bool ol_later = (order.v[k] & OL_LATER) != 0;   /* (its outline only, kept aside) */
        text_shaper_base_shift = 0.0f;   /* (a text box's own, set with its fonts) */
        DLT_FINISH();
        /* (facing away, hidden: what it painted taken back) */
        if (pending_box >= 0 && pending_hidden) { dl->count = pending_from; dl->mask_count = pending_mask; }
        pending_hidden = false;
        if (pending_box >= 0 && off) dl_scroll_range(dl, pending_from, pending_mask, off[pending_box]);
        if (pending_box >= 0 && clip) dl_clip_range(dl, pending_from, clip[pending_box]);
        if (pending_box >= 0 && t_vfix && t_vfix[pending_box] && !pending_hidden) dl_fix_note(dl, pending_from, range_xf);
        if (pending_box >= 0 && t_stk && t_stk[pending_box] && !pending_hidden) dl_stk_note(dl, pending_from, range_xf, t_stk[pending_box]);
        if (pending_box >= 0 && !pending_hidden) dl_comp_note(ctx, dl, pending_from, pending_box);
        if (pending_box >= 0) dl_mark_pixelated(dl, pending_from, ctx->boxes[pending_box].s->img_px != 0);
        /* (a GPU filter moving its content: what clips it, on its output) */
        if (pending_box >= 0 && t_flt_clip && t_flt_clip[pending_box][2] > t_flt_clip[pending_box][0] &&
            dl_box_filter_moves_gpu(&ctx->boxes[pending_box], any_tf))
            dl_clip_range(dl, pending_from, t_flt_clip[pending_box]);
        if (pending_box >= 0 && any_mc) {
            dl_bdb_clone(ctx, dl, pending_from, pending_box, 1.0f);
            if (!mc_hold) {
                int ml = -1, mch0 = -1;
                for (int q = 0; q < nmask && ml < 0; q++) if (mask_start[q] == pending_box) ml = q;
                if (ml >= 0 && mc_owner(ctx, pending_box, &mch0) >= 0) {
                    mc_hold = true;
                    hold_from = pending_from;
                    hold_box = pending_box;
                    hold_level = ml;
                    memcpy(hold_xf, range_xf, sizeof hold_xf);
                }
            }
            /* (in a multicol container in another's columns: its columns, then those) */
            if (!(mc_hold && pending_box == hold_box)) dl_mc_chain(ctx, dl, pending_from, pending_box, mc_hold ? hold_box : -1, range_xf);
        }
        if (ncb) dl_cb_flush(ctx, dl, cbt, cba, cbb, &ncb, i);
        int cbr_from = -1;
        while (nmask > 0 && (!mask_covers(ctx, i, mask_start[nmask - 1], mask_end[nmask - 1]) ||
               (tl_root && tl_root[i] >= 0 && mask_start[nmask - 1] != tl_root[i] && mask_covers(ctx, tl_root[i], mask_start[nmask - 1], mask_end[nmask - 1])))) {   /* (or an ancestor's outside its top layer root) */
            nmask--;
            if (mask_idx[nmask] <= -1000) { dl_ref_filter_end(ctx, dl, mask_start[nmask], -1000 - mask_idx[nmask]); }
            else dl_add_mask_cmd(dl, DL_MASK_END, mask_idx[nmask], &dl->masks[mask_idx[nmask]]);
            if (mc_hold && nmask <= hold_level) {
                mc_hold = false;
                dl_mc_chain(ctx, dl, hold_from, hold_box, -1, hold_xf);
            }
        }
        int i_doc_ = nreg ? mask_doc_box(ctx, i) : i;
        for (int r = 0; r < nreg && nmask < 64; r++) {
            if (i == reg_start[r] || !mask_covers_at(ctx, i, i_doc_, reg_start[r], reg_end[r])) continue;
            if (tl_root && tl_root[i] >= 0 && reg_start[r] != tl_root[i] && mask_covers(ctx, tl_root[i], reg_start[r], reg_end[r])) continue;   /* (an ancestor's, outside its top layer root) */
            bool open = false;
            for (int m = 0; m < nmask && !open; m++) open = mask_idx[m] == reg_idx[r];
            if (open || !dl_add_mask_cmd(dl, DL_MASK_BEGIN, reg_idx[r], &dl->masks[reg_idx[r]])) continue;
            mask_start[nmask] = reg_start[r];
            mask_end[nmask] = reg_end[r];
            mask_idx[nmask] = reg_idx[r];
            nmask++;
        }
        int dlp_start_ = dl->count, dlp_xfc_ = -1;
        float dlp_adj_[2] = { 0.0f, 0.0f };
        if (any_tf) {
            double m[6] = { 1, 0, 0, 1, 0, 0 };
            if (any3d) css_layout_box_map3d(ctx, i, m, &pending_hidden);
            else if ((t_tfa && i < t_tfa_n && t_tfa[i] == -1) || !css_layout_box_map(ctx, i, tl_root && tl_root[i] >= 0 ? ctx->tree.nodes[tl_root[i]].parent_idx : -1, m)) { m[0] = m[3] = 1.0; m[1] = m[2] = m[4] = m[5] = 0.0; }
            if (dc_root && dc_root[i] >= 0 && dc_drawn[dc_root[i]]) {
                /* (its drawn place: scale, then the translation, after its own transforms) */
                const float *t_ = dc_t[dc_root[i]];
                m[0] *= t_[0]; m[2] *= t_[0]; m[4] = m[4] * t_[0] + t_[2];
                m[1] *= t_[1]; m[3] *= t_[1]; m[5] = m[5] * t_[1] + t_[3];
            }
            float f[6];
            for (int q = 0; q < 6; q++) f[q] = (float)m[q];
            /* Its commands are moved by its scroll and sticky offset in its own
             * frame (dl_scroll_range), but the offset is of the frame it came
             * from: the parent of the nearest box where it changes (a sticky
             * box, a scroller's child).  Turned or scaled from that frame, the
             * translation makes up the difference, Lx.o - Lb.o.  (A rotated
             * arrow in Wikipedia's sticky sidebar went sideways as the sidebar
             * came down, and its sticky layer grew with it.) */
            if (off && !any3d && (off[i][0] != 0.0f || off[i][1] != 0.0f) &&
                (f[0] != 1.0f || f[1] != 0.0f || f[2] != 0.0f || f[3] != 1.0f)) {
                int a = i;
                for (int p = ctx->tree.nodes[a].parent_idx; p >= 0 && off[p][0] == off[a][0] && off[p][1] == off[a][1];
                     p = ctx->tree.nodes[p].parent_idx)
                    a = p;
                int fp = ctx->tree.nodes[a].parent_idx;
                double b[6] = { 1, 0, 0, 1, 0, 0 };
                if (fp >= 0 && !css_layout_box_map(ctx, fp, tl_root && tl_root[i] >= 0 ? ctx->tree.nodes[tl_root[i]].parent_idx : -1, b)) {
                    b[0] = b[3] = 1.0; b[1] = b[2] = 0.0;
                }
                const float *o = off[i];
                dlp_adj_[0] = (float)((m[0] - b[0]) * o[0] + (m[2] - b[2]) * o[1]);
                dlp_adj_[1] = (float)((m[1] - b[1]) * o[0] + (m[3] - b[3]) * o[1]);
                f[4] += dlp_adj_[0];
                f[5] += dlp_adj_[1];
            }
            if (memcmp(f, cur_xf, sizeof f) && display_list_reserve(dl, 1)) {
                dlp_xfc_ = dl->count;
                DisplayListCmd *xc = &dl->cmds[dl->count++];
                memset(xc, 0, sizeof *xc);
                xc->type = DL_XFORM;
                memcpy(xc->u.xf, f, sizeof f);
                memcpy(cur_xf, f, sizeof f);
            }
        }
        memcpy(range_xf, cur_xf, sizeof range_xf);
        /* (its text rasterized at the scale it is shown at: the transform's, uniform enough) */
        {
            float sx_ = sqrtf(cur_xf[0] * cur_xf[0] + cur_xf[1] * cur_xf[1]), sy_ = sqrtf(cur_xf[2] * cur_xf[2] + cur_xf[3] * cur_xf[3]);
            text_shaper_set_raster_scale(fabsf(sx_ - sy_) < 0.02f * sx_ ? sx_ : 1.0f);
            text_shaper_set_raster_offset(cur_xf[1] == 0.0f && cur_xf[2] == 0.0f, cur_xf[4], cur_xf[5]);
        }
        if (t_dlp_rec && t_dlp.ok) {
            DlpEnt *pe_ = dlp_push();
            if (pe_) {
                pe_->box = i; pe_->start = dlp_start_; pe_->xfc = dlp_xfc_;
                memcpy(pe_->f, cur_xf, sizeof pe_->f);
                pe_->adj[0] = dlp_adj_[0]; pe_->adj[1] = dlp_adj_[1];
                bool ok_ = !pending_hidden && ncb == 0 && n_ct == 0 && !mc_hold && !(t_vfix && t_vfix[i]) &&
                           !(t_flt_clip && t_flt_clip[i][2] > t_flt_clip[i][0]) &&
                           (!clip || (clip[i][0] < -1e8f && clip[i][1] < -1e8f && clip[i][2] > 1e8f && clip[i][3] > 1e8f));
                /* (in columns, or columns itself: its commands go through them, copied and moved) */
                for (int p_ = i, d_ = 0; ok_ && any_mc && p_ >= 0 && d_ < 1024; p_ = ctx->tree.nodes[p_].parent_idx, d_++)
                    if (ctx->boxes[p_].mc_n > 0) ok_ = false;
                for (int q_ = 0; q_ < nmask && ok_; q_++) {
                    int mi_ = mask_idx[q_];
                    ok_ = mi_ >= 0 && mi_ < dl->mask_count && dl->masks[mi_].kind == 9 && dl->masks[mi_].w >= 100000.0f && dl->masks[mi_].h >= 100000.0f;
                }
                pe_->ok = ok_;
            }
        }
        if (dc_root && dc_root[i] >= 0 && !dc_drawn[dc_root[i]]) pending_hidden = true;   /* (a canvas child not drawn: nothing) */
        /* (a canvas child drawn through the context's filter or shadow: its subtree through that, outside its own) */
        /* (a canvas child drawn source-atop: only where the canvas has something, its bitmap's alpha a mask over it) */
        if (dc_root && dc_root[i] == i && dc_drawn[i] && !ol_later && nmask < 64 && g_image_cache) {
            int p_ = ctx->tree.nodes[i].parent_idx;
            HtmlNode *pn_ = p_ >= 0 ? css_layout_box_node(ctx, p_) : NULL, *cn_ = css_layout_box_node(ctx, i);
            char ck_[48];
            const float *t_ = dc_t[i];
            if (pn_ && cn_ && canvas2d_elem_op(pn_->store_id, cn_->store_id) == 3 && canvas2d_paint_key(pn_->store_id, ck_, sizeof ck_) && t_[0] > 0 && t_[1] > 0) {
                DisplayMask m;
                memset(&m, 0, sizeof m);
                m.kind = 1;
                m.x = (float)ctx->boxes[i].x; m.y = (float)ctx->boxes[i].y; m.w = (float)ctx->boxes[i].width; m.h = (float)ctx->boxes[i].height;
                dl_subtree_union(ctx, i, &m.x, &m.y, &m.w, &m.h);
                m.ix = (dc_cv[i][0] - t_[2]) / t_[0]; m.iy = (dc_cv[i][1] - t_[3]) / t_[1];
                m.iw = (dc_cv[i][2] - dc_cv[i][0]) / t_[0]; m.ih = (dc_cv[i][3] - dc_cv[i][1]) / t_[1];
                m.repeat = 0;
                m.image_handle = image_cache_request(g_image_cache, ck_, (int)ceilf(m.iw), (int)ceilf(m.ih));
                int mi = m.image_handle >= 0 ? dl_add_mask(dl, &m) : -1;
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                    mask_start[nmask] = i;
                    mask_end[nmask] = subtree_end(ctx, i);
                    mask_idx[nmask] = mi;
                    nmask++;
                }
            }
        }
        if (dc_root && dc_root[i] == i && dc_drawn[i] && !ol_later && nmask < 64) {
            int p_ = ctx->tree.nodes[i].parent_idx;
            HtmlNode *pn_ = p_ >= 0 ? css_layout_box_node(ctx, p_) : NULL, *cn_ = css_layout_box_node(ctx, i);
            unsigned char fn_ = 0, ft_[8];
            float fv_[8], ds_[7];
            if (pn_ && cn_ && canvas2d_elem_fx(pn_->store_id, cn_->store_id, &fn_, ft_, fv_, ds_)) {
                DisplayMask m;
                memset(&m, 0, sizeof m);
                m.kind = 9;
                m.image_handle = -1;
                m.x = (float)ctx->boxes[i].x; m.y = (float)ctx->boxes[i].y; m.w = (float)ctx->boxes[i].width; m.h = (float)ctx->boxes[i].height;
                dl_subtree_union(ctx, i, &m.x, &m.y, &m.w, &m.h);
                m.nstops = fn_;
                for (int k = 0; k < fn_ && k < 8; k++) {
                    m.stop_pos[k] = ft_[k] / 32.0f;
                    float v = fv_[k];
                    if (ft_[k] == 4) { v = fmodf(v, 360.0f); if (v < 0.0f) v += 360.0f; }
                    if (k < 4) m.rx[k] = v; else m.ry[k - 4] = v;
                }
                m.ix = ds_[0]; m.iy = ds_[1]; m.blur = ds_[2];
                m.border[0] = ds_[3]; m.border[1] = ds_[4]; m.border[2] = ds_[5]; m.border[3] = ds_[6] * 255.0f;
                /* (its output cut to the canvas, not to the child) */
                {
                    const float *t_ = dc_t[i];
                    if (t_[0] > 0 && t_[1] > 0) {
                        m.ex_rx[0] = (dc_cv[i][0] - t_[2]) / t_[0]; m.ex_rx[1] = (dc_cv[i][1] - t_[3]) / t_[1];
                        m.ex_rx[2] = (dc_cv[i][2] - t_[2]) / t_[0]; m.ex_rx[3] = (dc_cv[i][3] - t_[3]) / t_[1];
                    }
                }
                int mi = dl_add_mask(dl, &m);
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                    mask_start[nmask] = i;
                    mask_end[nmask] = subtree_end(ctx, i);
                    mask_idx[nmask] = mi;
                    nmask++;
                }
            }
        }
        pending_box = i;
        pending_from = dl->count;
        pending_mask = dl->mask_count;
        LayoutBox *box = &ctx->boxes[i];
        if (ol_later) { ol_put(dl, i); continue; }
        /* The pieces of a split inline that start with this box: where their
         * line is in the paint order. */
        /* (split inlines one in another: the outer ones' pieces anchored here too, outermost first) */
        {
            int chain_[16], nc_ = 0;
            for (int par = ctx->tree.nodes[i].parent_idx; par >= 0 && nc_ < 16 && ctx->pieces && par < ctx->pieces_n && ctx->boxes[par].block_in_inline == 2 &&
                 ctx->boxes[par].s->display == CSS_DISPLAY_INLINE; par = ctx->tree.nodes[par].parent_idx)
                chain_[nc_++] = par;
            for (int c_ = nc_ - 1; c_ >= 0; c_--) {
                int par = chain_[c_];
                if (ctx->pieces[par].n <= 0) continue;
                const LayoutBox *pb = &ctx->boxes[par];
                if ((pb->flags & LAYOUT_HAS_LAYOUT) && pb->s->display != CSS_DISPLAY_NONE &&
                    pb->s->visibility != CSS_VISIBILITY_HIDDEN && pb->opacity_eff >= 0.004 &&
                    !box_or_ancestor_hidden(ctx, par))
                    paint_pieces(ctx, dl, par, i, (float)pb->opacity_eff);
            }
        }
        if (!(box->flags & LAYOUT_HAS_LAYOUT)) continue;
        if (box->s->display == CSS_DISPLAY_NONE) continue;
        if (box->s->visibility == CSS_VISIBILITY_HIDDEN || box->s->visibility == CSS_VISIBILITY_COLLAPSE) {
            /* (a reference filter still makes what it makes: a flood, an image; nothing of the box's own goes in) */
            if (box->s->filt_url && box->s->filt_text && nmask < 64 && box->opacity_eff >= 0.004) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = -1000 - dl->count;
                nmask++;
            }
            continue;
        }
        /* Effective opacity (product over ancestors) scales every paint. */
        float op = (float)box->opacity_eff;
        if (op < 0.004f) continue;
        if (box_or_ancestor_hidden(ctx, i)) continue;
        /* (a text box as it was: what it painted, moved; else kept for the next build) */
        if (t_dlt_on && !ol_later && dl->count == pending_from && dl->mask_count == pending_mask) {
            HtmlNode *tn_ = css_layout_box_node(ctx, i);
            uint64_t key_ = tn_ && tn_->type == HTML_NODE_TEXT ? dlt_key(ctx, i, tn_, op) : 0;
            if (key_) {
                int o_ = ctx->flow_old ? ctx->flow_old[i] : i;
                /* (copied only for a box the layout carried over as it was, its style slot left) */
                bool same_ = t_dlt_reuse && i < ctx->flow_reused_n && ctx->flow_reused[i] && ctx->style_left[i];
                const DlTxt *pe_ = same_ && o_ >= 0 && o_ < t_dlt_old.n ? &t_dlt_old.e[o_] : NULL;
                if (pe_ && pe_->valid && pe_->key == key_ && display_list_reserve(dl, pe_->n)) {
                    float dx_ = (float)box->x - pe_->x0, dy_ = (float)box->y - pe_->y0;
                    int base_ = dl->count;
                    DisplayListCmd *out_ = dl->cmds + base_;
                    memcpy(out_, t_dlt_old.pool + pe_->off, sizeof(DisplayListCmd) * (size_t)pe_->n);
                    for (int q_ = 0; q_ < pe_->n; q_++) { out_[q_].x += dx_; out_[q_].y += dy_; }
                    dl->count += pe_->n;
                    if (pe_->si) {
                        t_si_dl = dl;
                        t_si_a = base_ + pe_->si_a; t_si_b = base_ + pe_->si_b; t_si_ga = base_ + pe_->si_ga; t_si_gb = base_ + pe_->si_gb;
                        t_si_end = (float)box->x + pe_->si_end; t_si_by = (float)box->y + pe_->si_by;
                    }
                    /* (and kept for the next build, as it is now) */
                    DlTxt *ne_ = &t_dlt_new.e[i];
                    *ne_ = *pe_;
                    ne_->x0 = (float)box->x;
                    ne_->y0 = (float)box->y;
                    if (!dlt_pool_add(&t_dlt_new, out_, pe_->n, &ne_->off)) ne_->valid = 0;
                    t_dlt_hits++;
                    continue;
                }
                rec_i = i;
                rec_key = key_;
                rec_from = dl->count;
                DLT_STATE(rec_st);
                rec_si_dl = t_si_dl;
                rec_si[0] = t_si_a; rec_si[1] = t_si_b; rec_si[2] = t_si_ga; rec_si[3] = t_si_gb;
                rec_sif[0] = t_si_end; rec_sif[1] = t_si_by;
            }
        }
        /* (opacity over content that overlaps itself: painted as one, faded as one) */
        bool ct_op_ = false;   /* (under a background clipped to its text: no opacity of its own) */
        /* (looked for only where it matters: a walk to the root for every box otherwise) */
        if ((box->s->opacity_set && box->s->opacity < 0.999) || box->s->blend)
            for (int q = ctx->tree.nodes[i].parent_idx; q >= 0 && !ct_op_; q = ctx->tree.nodes[q].parent_idx) ct_op_ = ctx->boxes[q].s->bg_clip == 3;
        if (box->s->opacity_set && box->s->opacity < 0.999 && !ct_op_ && !box->s->filt_n && !box->s->filt_url && !box->s->bf_n && !box->s->blend &&
            nmask < 64 && ngrp < 64 && dl_opacity_overlaps(ctx, i, subtree_end(ctx, i))) {
            DisplayMask m;
            memset(&m, 0, sizeof m);
            m.kind = 9;
            m.image_handle = -1;
            m.x = -100000.0f; m.y = -100000.0f; m.w = 200000.0f; m.h = 200000.0f;   /* (what overflows the box too) */
            m.nstops = 1;
            m.stop_pos[0] = 6.0f / 32.0f;   /* (opacity()) */
            m.rx[0] = (float)box->s->opacity;
            int mi = dl_add_mask(dl, &m);
            if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = mi;
                nmask++;
                grp_s[ngrp] = i; grp_e[ngrp] = subtree_end(ctx, i); grp_o[ngrp] = (float)box->s->opacity; ngrp++;
            }
        }
        /* (a stacking context over blended descendants (isolation: isolate, z-index, a transform, ...): a group of its own, what they blend with only its content) */
        else if (i != ctx->tree.root_idx && paint_is_context(ctx, i) && !box->s->blend && !box->s->filt_n && !box->s->filt_url && !(box->s->opacity_set && box->s->opacity < 0.999) && nmask < 64) {
            int se = subtree_end(ctx, i);
            bool blended = false;
            for (int qp = DL_POS(i) + 1; qp < se && !blended; qp++) {
                int q = DL_ON(ctx) ? t_pre[qp] : qp;
                blended = ctx->boxes[q].s && ctx->boxes[q].s->blend && ctx->boxes[q].s->display != CSS_DISPLAY_NONE;
            }
            if (blended) {
                DisplayMask m;
                memset(&m, 0, sizeof m);
                m.kind = 9;
                m.image_handle = -1;
                m.x = -100000.0f; m.y = -100000.0f; m.w = 200000.0f; m.h = 200000.0f;
                m.nstops = 1;
                m.stop_pos[0] = 6.0f / 32.0f;   /* (opacity(1)) */
                m.rx[0] = 1.0f;
                int mi = dl_add_mask(dl, &m);
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                    mask_start[nmask] = i;
                    mask_end[nmask] = se;
                    mask_idx[nmask] = mi;
                    nmask++;
                }
            }
        }
        for (int g = 0; g < ngrp; g++) if (grp_o[g] > 0.0f && mask_covers(ctx, i, grp_s[g], grp_e[g])) op /= grp_o[g];
        /* (images a box has though nothing shows of them: fetched all the same) */
        if (g_image_cache && box->s->shape_image_url) {
            http_mark_cors_url(box->s->shape_image_url);
            image_cache_request(g_image_cache, box->s->shape_image_url, 0, 0);
        }
        if (g_image_cache && box->s->background_image_url[0] && (box->width <= 0.0f || box->height <= 0.0f))
            image_cache_request(g_image_cache, box->s->background_image_url, 0, 0);

        HtmlNode *node = NULL;
        if (ctx->doc) {
            node = css_layout_box_node(ctx, i);
        }

        /* backdrop-filter: what is under the box filtered within its border box,
         * the box and its subtree then over it (a mask of kind 10, its functions
         * as a filter's) */
        bool bf_empty = false;
        if (box->s->bf_n) {
            for (int p = ctx->tree.nodes[i].parent_idx; p >= 0 && p != ctx->tree.root_idx; p = ctx->tree.nodes[p].parent_idx) {
                const LayoutBox *pb = &ctx->boxes[p];
                const LayoutStyle *ps = pb->s;
                bool broot = (ps->opacity_set && ps->opacity < 1.0) || ps->filt_n || ps->filt_url || ps->bf_n || ps->blend ||
                             (ps->mask_image && ps->mask_image[0]) || (ps->clip_path && ps->clip_path[0]) || ps->wc_sc == 1;
                if (!broot) continue;
                bf_empty = box->x >= pb->x + pb->width || box->x + box->width <= pb->x ||
                           box->y >= pb->y + pb->height || box->y + box->height <= pb->y;
                break;
            }
        }
        if (box->s->bf_n && nmask < 64 && !bf_empty) {
            DisplayMask m;
            memset(&m, 0, sizeof m);
            m.kind = 10;
            m.image_handle = -1;
            m.x = (float)box->x; m.y = (float)box->y; m.w = (float)box->width; m.h = (float)box->height;
            m.nstops = box->s->bf_n;
            m.angle_deg = box->opacity_eff < 1.0 && box->opacity_eff >= 0.0 ? (float)(1.0 - box->opacity_eff) : 0.0f;   /* (its opacity: the filtered backdrop that much see-through) */
            /* (its corners: horizontal in border, vertical in ex_ry) */
            for (int c = 0; c < 4; c++) {
                m.border[c] = (float)LAYOUT_RADIUS_X(box->s, c, box->width);
                m.ex_ry[c] = (float)LAYOUT_RADIUS_Y(box->s, c, box->height);
            }
            for (int k = 0; k < box->s->bf_n && k < 8; k++) {
                m.stop_pos[k] = box->s->bf_t[k] / 32.0f;
                float v = box->s->bf_v[k];
                if (box->s->bf_t[k] == 4) { v = fmodf(v, 360.0f); if (v < 0.0f) v += 360.0f; }
                if (k < 4) m.rx[k] = v; else m.ry[k - 4] = v;
            }
            int mi = dl_add_mask(dl, &m);
            if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = mi;
                nmask++;
            }
        }
        /* filter with a url(): the box and its subtree rasterized here, filtered
         * on the CPU, drawn as an image (mask_idx: where its commands begin) */
        /* (a mask of several layers: outside the filter; a header and its layers) */
        bool mask_cpu = dl_mask_is_layered(box);
        /* (a foreignObject's view-box: its svg's viewport) */
        t_area_vb_on = false;
        if ((box->s->mask_kind || mask_cpu) && node && node->type == HTML_NODE_ELEMENT && node->tag_name && !strcasecmp(node->tag_name, "foreignObject")) {
            int sp_ = ctx->tree.nodes[i].parent_idx;
            const HtmlNode *sn_ = sp_ >= 0 ? css_layout_box_node(ctx, sp_) : NULL;
            while (sp_ >= 0 && !(sn_ && sn_->type == HTML_NODE_ELEMENT && sn_->tag_name && !strcasecmp(sn_->tag_name, "svg"))) {
                sp_ = ctx->tree.nodes[sp_].parent_idx;
                sn_ = sp_ >= 0 ? css_layout_box_node(ctx, sp_) : NULL;
            }
            if (sp_ >= 0) {
                const LayoutBox *sb_ = &ctx->boxes[sp_];
                t_area_vb[0] = (float)(sb_->x + sb_->s->border_left + sb_->padding_left);
                t_area_vb[1] = (float)(sb_->y + sb_->s->border_top + sb_->padding_top);
                t_area_vb[2] = (float)sb_->content_width; t_area_vb[3] = (float)sb_->content_height;
                t_area_vb_on = true;
            }
        }
        if (mask_cpu && nmask < 64) {
            int mi = dl_layered_mask(ctx, dl, box);
            if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &dl->masks[mi])) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = mi;
                if (nreg < REG_MAX && mask_end[nmask] > DL_POS(i) + 1) {
                    reg_start[nreg] = i; reg_end[nreg] = mask_end[nmask]; reg_idx[nreg] = mi; nreg++;
                }
                nmask++;
            }
        }
        /* (clip and clip-path: after the filter, around what it makes) */
        /* clip: rect() on an absolutely positioned box: its subtree cut to the rectangle
         * (offsets from its border box's corner; auto the border box's edge) */
        if (box->s->clip_on && (box->s->position == CSS_POSITION_ABSOLUTE || box->s->position == CSS_POSITION_FIXED) && nmask < 64) {
            DisplayMask cm;
            memset(&cm, 0, sizeof cm);
            cm.kind = 3;
            cm.image_handle = -1;
            unsigned char au = box->s->clip_auto;
            float t = (au & 1) ? 0.0f : box->s->clip_v[0], r = (au & 2) ? (float)box->width : box->s->clip_v[1];
            float b = (au & 4) ? (float)box->height : box->s->clip_v[2], l = (au & 8) ? 0.0f : box->s->clip_v[3];
            cm.x = (float)box->x + l;
            cm.y = (float)box->y + t;
            cm.w = r - l > 0.0f ? r - l : 0.0f;
            cm.h = b - t > 0.0f ? b - t : 0.0f;
            cm.ix = -400000.0f; cm.iy = -400000.0f; cm.iw = 800000.0f; cm.ih = 800000.0f;
            int ci = dl_add_mask(dl, &cm);
            if (ci >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, ci, &cm)) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = ci;
                nmask++;
            }
        }
        /* clip-path: a shape over the box and its subtree, all outside it gone
         * (the mask's region far beyond its shape: ix.. kind 3's region) */
        if (box->s->clip_path && nmask < 64) {
            DisplayMask m;
            t_cp_vw = ctx->viewport_width;
            t_cp_vh = ctx->viewport_height;
            {
                /* (ch and ex of its font) */
                TextShaper *cf = box->font_slot >= 0 ? display_list_get_font(box->font_slot) : NULL;
                t_cp_ch = 0.5; t_cp_ex = 0.5;
                t_cp_rem = ctx->tree.root_idx >= 0 && ctx->boxes[ctx->tree.root_idx].s->font_size > 0.0 ? ctx->boxes[ctx->tree.root_idx].s->font_size : 16.0;
                if (cf) {
                    float zw = text_shaper_zero_advance(cf);
                    if (zw > 0.0f) t_cp_ch = zw;
                    float xh = text_shaper_x_height(cf);
                    if (xh > 0.0f) t_cp_ex = xh;
                }
            }
            t_cp_doc = ctx->doc;
            t_cp_base = ctx->base_url;
            t_cp_n = 0;
            /* (a foreignObject: view-box its svg's viewport) */
            t_cp_vb_on = false;
            if (node && node->type == HTML_NODE_ELEMENT && node->tag_name && !strcasecmp(node->tag_name, "foreignObject")) {
                int sp_ = ctx->tree.nodes[i].parent_idx;
                const HtmlNode *sn_ = sp_ >= 0 ? css_layout_box_node(ctx, sp_) : NULL;
                while (sp_ >= 0 && !(sn_ && sn_->type == HTML_NODE_ELEMENT && sn_->tag_name && !strcasecmp(sn_->tag_name, "svg"))) {
                    sp_ = ctx->tree.nodes[sp_].parent_idx;
                    sn_ = sp_ >= 0 ? css_layout_box_node(ctx, sp_) : NULL;
                }
                if (sp_ >= 0) {
                    const LayoutBox *sb_ = &ctx->boxes[sp_];
                    { const char *fx_ = node_attribute_value(node, "x"), *fy_ = node_attribute_value(node, "y"); t_cp_fo[0] = fx_ ? atof(fx_) : 0.0; t_cp_fo[1] = fy_ ? atof(fy_) : 0.0; }
                    t_cp_vb[0] = sb_->x + sb_->s->border_left + sb_->padding_left;
                    t_cp_vb[1] = sb_->y + sb_->s->border_top + sb_->padding_top;
                    t_cp_vb[2] = sb_->content_width;
                    t_cp_vb[3] = sb_->content_height;
                    const char *vbs_ = node_attribute_value((HtmlNode *)sn_, "viewBox");
                    double vb_[4];
                    if (vbs_ && sscanf(vbs_, " %lf%*[ ,]%lf%*[ ,]%lf%*[ ,]%lf", &vb_[0], &vb_[1], &vb_[2], &vb_[3]) == 4 && vb_[2] > 0.0 && vb_[3] > 0.0) {
                        t_cp_vb[2] = vb_[2]; t_cp_vb[3] = vb_[3];
                    }
                    t_cp_vb_on = true;
                }
            }
            /* (an inline on several lines: its first line's part the reference box) */
            LayoutBox first = *box;
            if (box->s->display == CSS_DISPLAY_INLINE && !box->s->inline_level) {
                double cr[16][4];
                int ncr = css_layout_client_rects(ctx, i, cr, 16);
                if (ncr >= 2) {
                    /* (the rects on the first one's line: across the line, the same place) */
                    bool vert_ = box->s->writing_mode != 0;
                    double x0 = cr[0][0], y0 = cr[0][1], x1 = cr[0][0] + cr[0][2], y1 = cr[0][1] + cr[0][3];
                    for (int q = 1; q < ncr && q < 16; q++) {
                        bool same = vert_ ? fabs(cr[q][0] - cr[0][0]) < 0.5 && fabs(cr[q][2] - cr[0][2]) < 0.5
                                          : fabs(cr[q][1] - cr[0][1]) < 0.5 && fabs(cr[q][3] - cr[0][3]) < 0.5;
                        if (!same) continue;
                        if (cr[q][0] < x0) x0 = cr[q][0];
                        if (cr[q][1] < y0) y0 = cr[q][1];
                        if (cr[q][0] + cr[q][2] > x1) x1 = cr[q][0] + cr[q][2];
                        if (cr[q][1] + cr[q][3] > y1) y1 = cr[q][1] + cr[q][3];
                    }
                    first.x = x0; first.y = y0; first.width = x1 - x0; first.height = y1 - y0;
                }
            }
            bool cpm_ = box_clip_mask(&first, &m);
            t_cp_vb_on = false;
            if (cpm_) {
                m.ix = -400000.0f; m.iy = -400000.0f; m.iw = 800000.0f; m.ih = 800000.0f;
                int mi = dl_add_mask(dl, &m);
                /* (a polygon of more than ten corners: ten more in each mask after it) */
                for (int k0 = 10; mi >= 0 && m.kind == 7 && k0 < t_cp_n; k0 += 10) {
                    DisplayMask c;
                    memset(&c, 0, sizeof c);
                    c.kind = 11;
                    c.image_handle = -1;
                    c.x = m.x; c.y = m.y; c.w = m.w; c.h = m.h;
                    c.nstops = 1;
                    float *slot[20];
                    for (int k = 0; k < 4; k++) { slot[k] = &c.rx[k]; slot[4 + k] = &c.ry[k]; slot[8 + k] = &c.border[k]; slot[12 + k] = &c.ex_rx[k]; slot[16 + k] = &c.ex_ry[k]; }
                    for (int k = k0; k < t_cp_n && k < k0 + 10; k++) { *slot[2 * (k - k0)] = t_cp_px[k]; *slot[2 * (k - k0) + 1] = t_cp_py[k]; }
                    if (dl_add_mask(dl, &c) < 0) break;
                }
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                    mask_start[nmask] = i;
                    mask_end[nmask] = subtree_end(ctx, i);
                    mask_idx[nmask] = mi;
                    if (nreg < REG_MAX && mask_end[nmask] > DL_POS(i) + 1) {
                        reg_start[nreg] = i; reg_end[nreg] = mask_end[nmask]; reg_idx[nreg] = mi; nreg++;
                    }
                    nmask++;
                }
            }
        }
        bool filt_cpu = dl_box_filter_cpu(box, any_tf);
        /* (an empty SVG shape: its filter draws nothing either) */
        if (filt_cpu && node && node->type == HTML_NODE_ELEMENT && node->tag_name && inside_svg(&ctx->doc->array, ctx->tree.nodes[i].dom_node_idx) && svg_shape_empty(node)) filt_cpu = false;
        if (filt_cpu && nmask < 64) {
            mask_start[nmask] = i;
            mask_end[nmask] = subtree_end(ctx, i);
            mask_idx[nmask] = -1000 - dl->count;
            nmask++;
        }
        /* mix-blend-mode (outside a filter of its own: what is filtered blended): the box and its subtree painted apart, then blended
         * over what is under them (a mask of kind 8) */
        if (box->s->blend && nmask < 64 && !ct_op_) {   /* (under a background clipped to text: only its glyphs' shape, no blending) */
            DisplayMask m;
            memset(&m, 0, sizeof m);
            m.kind = 8;
            m.image_handle = -1;
            m.x = (float)box->x; m.y = (float)box->y; m.w = (float)box->width; m.h = (float)box->height;
            m.ix = -400000.0f; m.iy = -400000.0f; m.iw = 800000.0f; m.ih = 800000.0f;
            m.angle_deg = (float)box->s->blend;
            int mi = dl_add_mask(dl, &m);
            if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = mi;
                nmask++;
            }
        }
        /* filter: the box and its subtree painted apart, then filtered over
         * what is under them (a mask of kind 9: the functions' kinds in
         * stop_pos (as kind / 32), amounts in rx / ry, a drop-shadow's
         * offsets in ix / iy, its blur in blur and color in border) */
        if (box->s->filt_n && !filt_cpu && nmask < 64) {
            DisplayMask m;
            memset(&m, 0, sizeof m);
            m.kind = 9;
            m.image_handle = -1;
            m.x = (float)box->x; m.y = (float)box->y; m.w = (float)box->width; m.h = (float)box->height;
            dl_subtree_union(ctx, i, &m.x, &m.y, &m.w, &m.h);   /* (descendants past the box: in the layer too) */
            m.nstops = box->s->filt_n;
            for (int k = 0; k < box->s->filt_n && k < 8; k++) {
                m.stop_pos[k] = box->s->filt_t[k] / 32.0f;
                float v = box->s->filt_v[k];
                if (box->s->filt_t[k] == 4) { v = fmodf(v, 360.0f); if (v < 0.0f) v += 360.0f; }
                if (k < 4) m.rx[k] = v; else m.ry[k - 4] = v;
            }
            m.ix = box->s->filt_ds[0]; m.iy = box->s->filt_ds[1]; m.blur = box->s->filt_ds[2];
            m.border[0] = box->s->filt_ds[3] * 255.0f; m.border[1] = box->s->filt_ds[4] * 255.0f;
            m.border[2] = box->s->filt_ds[5] * 255.0f; m.border[3] = box->s->filt_ds[6] * 255.0f;
            if (box->s->filt_ds[6] < 0.0f) {   /* (currentcolor) */
                m.border[0] = (float)box->s->color_r * 255.0f; m.border[1] = (float)box->s->color_g * 255.0f;
                m.border[2] = (float)box->s->color_b * 255.0f; m.border[3] = (float)box->s->color_a * 255.0f;
            }
            int mi = dl_add_mask(dl, &m);
            if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                mask_start[nmask] = i;
                mask_end[nmask] = subtree_end(ctx, i);
                mask_idx[nmask] = mi;
                nmask++;
            }
        }
        /* mask-image: everything the box and its subtree paint goes through
         * the mask (closed above once the subtree is done). */
        if (box->s->mask_kind && !mask_cpu && nmask < 64) {
            DisplayMask m;
            bool bm_ = box_mask(box, &m);
            t_area_vb_on = false;
            if (bm_) {
                int mi = dl_add_mask(dl, &m);
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &m)) {
                    mask_start[nmask] = i;
                    mask_end[nmask] = subtree_end(ctx, i);
                    mask_idx[nmask] = mi;
                    if (nreg < REG_MAX && mask_end[nmask] > DL_POS(i) + 1) {
                        reg_start[nreg] = i; reg_end[nreg] = mask_end[nmask]; reg_idx[nreg] = mi; nreg++;
                    }
                    nmask++;
                }
                /* (mask-clip: padding or content box: nothing painted outside it) */
                if (mi >= 0 && (box->s->mask_clip == 1 || box->s->mask_clip == 2) && nmask < 64) {
                    DisplayMask cm;
                    memset(&cm, 0, sizeof cm);
                    cm.kind = 3;
                    cm.image_handle = -1;
                    box_area_rect(box, box->s->mask_clip, &cm.x, &cm.y, &cm.w, &cm.h);
                    int ci = dl_add_mask(dl, &cm);
                    if (ci >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, ci, &cm)) {
                        mask_start[nmask] = i;
                        mask_end[nmask] = subtree_end(ctx, i);
                        mask_idx[nmask] = ci;
                        nmask++;
                    }
                }
            }
        }
        /* box-shadow (outer): below the box, outside its rounded rectangle. */
        /* (an empty box spread out casts one too) */
        {
        /* (each outer shadow of the list, the first on top) */
        int sh_n = box->s->shadow_multi ? box->s->shadow_n : 1;
        LayoutStyle *sh_tmp = box->s->shadow_multi ? (LayoutStyle *)malloc(sizeof *sh_tmp) : NULL;
        /* (a border-shape: the shadow of its outer edge, when that is a rounded rectangle) */
        bool bs_sh = false;
        if (box->s->border_shape && box->s->shadow_set) { t_bs_query = true; t_bs_edge.kind = 0; bs_sh = emit_border_shape(dl, box, 1.0f) && t_bs_edge.kind == 3; t_bs_query = false; }
        for (int shk = sh_n - 1; shk >= 0; shk--) {
        const LayoutStyle *ss = box->s;
        if (box->s->shadow_multi) {
            if (!sh_tmp || !css_layout_shadow_item(ctx, box, shk, sh_tmp) || sh_tmp->shadow_inset) continue;
            ss = sh_tmp;
        }
        /* (one the box covers whole -- no offset, spread or blur: Material's resting elevation, 0 0 0 0 -- casts
         * nothing; drawn, its antialiased edge outlined the box) */
        if (ss->shadow_set && ss->shadow_x == 0.0f && ss->shadow_y == 0.0f && ss->shadow_spread <= 0.0f && ss->shadow_blur <= 0.0f) continue;
        if (ss->shadow_set && !(ctx->pieces && i < ctx->pieces_n && ctx->pieces[i].n > 0 && !box->s->shadow_multi) &&
            ((box->width > 0.0 && box->height > 0.0) || (ss->shadow_spread > 0.0f && box->width >= 0.0 && box->height >= 0.0))) {
            DisplayMask sm, rr;
            memset(&sm, 0, sizeof(sm));
            sm.kind = 5;
            sm.image_handle = -1;
            float sp = ss->shadow_spread;
            float gx = (float)box->x, gy = (float)box->y, gw = (float)box->width, gh = (float)box->height;
            if (bs_sh) { gx = t_bs_edge.x; gy = t_bs_edge.y; gw = t_bs_edge.w; gh = t_bs_edge.h; }
            sm.x = gx + ss->shadow_x - sp;
            sm.y = gy + ss->shadow_y - sp;
            sm.w = gw + 2.0f * sp;
            sm.h = gh + 2.0f * sp;
            sm.blur = ss->shadow_blur;
            sm.ix = gx; sm.iy = gy;
            sm.iw = gw; sm.ih = gh;
            if (sm.blur <= 0.0f && !bs_sh) {
                /* (sharp: on whole pixels, edge by edge) */
                float x0 = roundf(sm.x), y0 = roundf(sm.y), x1 = roundf(sm.x + sm.w), y1 = roundf(sm.y + sm.h);
                sm.x = x0; sm.y = y0; sm.w = x1 - x0; sm.h = y1 - y0;
                float i0 = roundf(gx), j0 = roundf(gy), i1 = roundf(gx + gw), j1 = roundf(gy + gh);
                sm.ix = i0; sm.iy = j0; sm.iw = i1 - i0; sm.ih = j1 - j0;
            }
            bool rnd = bs_sh ? (rr = t_bs_edge, true) : box_round_mask(box, &rr);
            if (rnd) {
                for (int c = 0; c < 4; c++) {
                    sm.ex_rx[c] = rr.rx[c]; sm.ex_ry[c] = rr.ry[c];
                    float kx = sp > 0.0f && rr.rx[c] < sp ? rr.rx[c] / sp - 1.0f : 0.0f, ky = sp > 0.0f && rr.ry[c] < sp ? rr.ry[c] / sp - 1.0f : 0.0f;
                    sm.rx[c] = rr.rx[c] > 0.0f ? rr.rx[c] + sp * (1.0f + kx * kx * kx) : 0.0f;   /* (small against the spread: less) */
                    sm.ry[c] = rr.ry[c] > 0.0f ? rr.ry[c] + sp * (1.0f + ky * ky * ky) : 0.0f;
                    if (sm.rx[c] < 0.0f) sm.rx[c] = 0.0f;
                    if (sm.ry[c] < 0.0f) sm.ry[c] = 0.0f;
                }
            }
            if (sm.w > 0.0f && sm.h > 0.0f) {
                int mi = dl_add_mask(dl, &sm);
                if (mi >= 0 && display_list_reserve(dl, 1)) {
                    DisplayListCmd *cmd = &dl->cmds[dl->count++];
                    memset(cmd, 0, sizeof(*cmd));
                    cmd->type = DL_SHADOW;
                    float pad = sm.blur;
                    cmd->x = sm.x - pad; cmd->y = sm.y - pad;
                    cmd->w = sm.w + 2.0f * pad; cmd->h = sm.h + 2.0f * pad;
                    cmd->r = ss->shadow_r; cmd->g = ss->shadow_g; cmd->b = ss->shadow_b;
                    cmd->a = ss->shadow_a * op;
                    if (ss->shadow_cc) { cmd->r = (float)box->s->color_r; cmd->g = (float)box->s->color_g; cmd->b = (float)box->s->color_b; cmd->a = (float)box->s->color_a * op; }
                    cmd->u.mask_index = mi;
                }
            }
        }
        }
        free(sh_tmp);
        }
        /* border-radius: rounds the box's own background and border, and
         * clips the whole subtree when the box clips (overflow) or is a
         * replaced element (rounded thumbnails, avatars). */
        int round_mi = -1;   /* (the box's own round mask: a border image outside it) */
        if (nmask < 64) {
            DisplayMask rm;
            bool rep_one = is_replaced_tag(node) && box->s->overflow_clip && box->s->ovf_clip_axes && box->s->ovf_clip_axes != 3;   /* (a replaced box clipped on one axis: not rounded) */
            if (!rep_one && (box->s->border_shape ? (box->s->overflow != 0 || is_replaced_tag(node)) && bs_clip_mask(box, &rm) : box_round_mask(box, &rm))) {
                int mi = dl_add_mask(dl, &rm);
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &rm)) {
                    round_mi = mi;
                    mask_start[nmask] = i;
                    /* (clipped on one axis alone: no rounded clip, CSS Overflow 3) */
                    bool one_axis = box->s->overflow_clip && box->s->ovf_clip_axes && box->s->ovf_clip_axes != 3;
                    /* (an inline box: overflow does not apply) */
                    bool inl_box = box->s->display == CSS_DISPLAY_INLINE && !is_replaced_tag(node);
                    bool clip_sub_ = (box->s->overflow != 0 || box->s->overflow_clip || is_replaced_tag(node) || dl_paint_contained(box)) && !one_axis && !inl_box;
                    mask_end[nmask] = clip_sub_ ? subtree_end(ctx, i) : DL_POS(i) + 1;
                    /* (what it clips: its subtree, pseudo-elements alone too) */
                    bool kids_ = mask_end[nmask] > DL_POS(i) + 1 || (clip_sub_ && ctx->tree.nodes[i].first_child_idx >= 0);
                    mask_idx[nmask] = mi;
                    /* (overflow clipped by a box with borders: its content by the padding box's inner curve, opened from its first child on) */
                    float bw4[4] = { (float)box->s->border_top, (float)box->s->border_right, (float)box->s->border_bottom, (float)box->s->border_left };
                    /* (overflow: clip with a margin out: the curve at the clip edge, its radii that much bigger) */
                    bool ocb = box->s->overflow_clip && !box->s->border_shape && !is_replaced_tag(node) && kids_ && (box->s->overflow_clip_margin > 0.0f || box->s->ocm_box);
                    float ocm = ocb && box->s->overflow_clip_margin > 0.0f ? box->s->overflow_clip_margin : 0.0f;
                    bool inner = (box->s->overflow != 0 || box->s->overflow_clip || dl_paint_contained(box)) && !box->s->border_shape && !is_replaced_tag(node) && kids_ &&
                                 (bw4[0] > 0.0f || bw4[1] > 0.0f || bw4[2] > 0.0f || bw4[3] > 0.0f || ocb) && nreg < REG_MAX &&
                                 !(ocb && box->s->ocm_box == 1 && ocm <= 0.0f);   /* (the border box itself: the outer curve already, not twice) */
                    if (inner) {
                        DisplayMask im = rm;
                        static const unsigned char hs[4] = { 3, 1, 1, 3 }, vs[4] = { 0, 0, 2, 2 };
                        float in4[4] = { bw4[0], bw4[1], bw4[2], bw4[3] };
                        if (ocb && box->s->ocm_box == 1) in4[0] = in4[1] = in4[2] = in4[3] = 0.0f;
                        else if (ocb && box->s->ocm_box == 2) { in4[0] += (float)box->padding_top; in4[1] += (float)box->padding_right; in4[2] += (float)box->padding_bottom; in4[3] += (float)box->padding_left; }
                        im.x += in4[3]; im.y += in4[0]; im.w -= in4[1] + in4[3]; im.h -= in4[0] + in4[2];
                        if (!ocb) for (int c = 0; c < 4; c++) {
                            im.rx[c] -= in4[hs[c]]; im.ry[c] -= in4[vs[c]];
                            if (im.rx[c] <= 0.0f || im.ry[c] <= 0.0f) im.rx[c] = im.ry[c] = 0.0f;
                        }
                        else {
                            /* (the clip edge's offset from the border edge, each side: its curve as a spread that far) */
                            im.x -= ocm; im.y -= ocm; im.w += 2.0f * ocm; im.h += 2.0f * ocm;
                            for (int c = 0; c < 4; c++) {
                                /* (the padding box's radii, then spread by how far the clip edge is past the padding edge) */
                                float r[2] = { rm.rx[c] - bw4[hs[c]], rm.ry[c] - bw4[vs[c]] };
                                float o[2] = { ocm + bw4[hs[c]] - in4[hs[c]], ocm + bw4[vs[c]] - in4[vs[c]] };
                                if (r[0] <= 0.0f || r[1] <= 0.0f) r[0] = r[1] = 0.0f;
                                for (int a = 0; a < 2; a++) {
                                    if (r[a] <= 0.0f) continue;
                                    if (o[a] > 0.0f) { float k = r[a] < o[a] ? r[a] / o[a] - 1.0f : 0.0f; r[a] += o[a] * (1.0f + k * k * k); }
                                    else r[a] = r[a] + o[a] > 0.0f ? r[a] + o[a] : 0.0f;
                                }
                                if (r[0] <= 0.0f || r[1] <= 0.0f) r[0] = r[1] = 0.0f;
                                im.rx[c] = r[0]; im.ry[c] = r[1];
                            }
                        }
                        int mi2 = im.w > 0.0f && im.h > 0.0f ? dl_add_mask(dl, &im) : -1;
                        if (mi2 >= 0) {
                            reg_start[nreg] = i; reg_end[nreg] = mask_end[nmask]; reg_idx[nreg] = mi2; nreg++;
                            mask_end[nmask] = DL_POS(i) + 1;   /* (the outer curve: its own painting only) */
                        } else inner = false;
                    }
                    if (!inner && nreg < REG_MAX && kids_) {
                        reg_start[nreg] = i; reg_end[nreg] = mask_end[nmask]; reg_idx[nreg] = mi; nreg++;
                    }
                    nmask++;
                }
            }
        }

        /* An inline split around its blocks, or into pieces by bidi
         * reordering: its pieces' backgrounds and borders, not its own box's
         * (those with a child paint before it). */
        const LayoutPieceList *pieces = ctx->pieces && i < ctx->pieces_n &&
                                        (box->block_in_inline == 2 || ctx->pieces[i].n > 0)
                                        ? &ctx->pieces[i] : NULL;
        if (pieces) paint_pieces(ctx, dl, i, -1, op);

        /* (a table's captions above it are outside its box: its background
         * and border below them) */
        float cap_bot = 0.0f;
        float cap_top = box->s->table_role == 1 ? table_caption_top(ctx, i, box, &cap_bot) : box->s->is_fieldset ? box->fs_off : 0.0f;   /* (a fieldset: from its legend's middle) */
        bool hid_cell = cell_hidden_empty(ctx, i);

        /* Backgrounds paint first: under the borders, list marker and the
         * box's content. */
        /* (a color however thin: a 1px box is a line) */
        /* (background-clip: border-area: the backgrounds through the border's ring) */
        int ba_mi = -1;
        DisplayMask ba_m;
        /* (the color clipped to the border box, the first layer to the border area: the color first, on its own) */
        bool col_done = false;
        if (box->s->bg_clip == 4 && box->s->bg_clip_col == 1 && !pieces && box->s->background_color_a > 0.0f && box->width > 0.0f && box->height > 0.0f) {
            display_list_add_rect(dl, (float)box->x, (float)box->y + cap_top, (float)box->width, (float)box->height - cap_top - cap_bot,
                                  (float)box->s->background_color_r, (float)box->s->background_color_g, (float)box->s->background_color_b,
                                  (float)box->s->background_color_a * op);
            col_done = true;
        }
        /* (more layers, the first alone border-area: the color and the layers under it each with its own clip, outside the ring) */
        bool ba_split_ = false;
        if (box->s->bg_clip == 4 && box->s->bg_nl > 1 && !pieces && box->width > 0.0f && box->height > 0.0f && g_image_cache) {
            if (!col_done && box->s->background_color_a > 0.0f && box->s->bg_clip_col >= 1 && box->s->bg_clip_col <= 3) {
                float cx_, cy_, cw_, ch_;
                box_area_rect(box, box->s->bg_clip_col - 1, &cx_, &cy_, &cw_, &ch_);
                display_list_add_rect(dl, cx_, cy_, cw_, ch_, (float)box->s->background_color_r, (float)box->s->background_color_g,
                                      (float)box->s->background_color_b, (float)box->s->background_color_a * op);
                col_done = true;
            }
            if (col_done) {
                t_bg_area_clip = 1; t_bg_owner = i; t_bg_phase = 1;
                emit_background_image(ctx, dl, box, NULL);
                t_bg_phase = 2; t_bg_owner = -1; t_bg_area_clip = 0;
                ba_split_ = true;
            }
        }
        (void)ba_split_;
        if (box->s->bg_clip == 4 && !pieces && box->width > 0.0f && box->height > 0.0f) {
            if (!box_round_mask(box, &ba_m)) {
                memset(&ba_m, 0, sizeof ba_m);
                ba_m.image_handle = -1;
                ba_m.x = (float)box->x; ba_m.y = (float)box->y; ba_m.w = (float)box->width; ba_m.h = (float)box->height;
            }
            ba_m.kind = 4;
            ba_m.border[0] = (float)box->s->border_top; ba_m.border[1] = (float)box->s->border_right;
            ba_m.border[2] = (float)box->s->border_bottom; ba_m.border[3] = (float)box->s->border_left;
            if (box->s->border_shape) {
                /* (a border-shape: its ring, an image's alpha) */
                t_bs_ring = true;
                t_bs_ring_h = -1;
                emit_border_shape(dl, box, 1.0f);
                t_bs_ring = false;
                if (t_bs_ring_h >= 0) {
                    memset(&ba_m, 0, sizeof ba_m);
                    ba_m.kind = 1;
                    ba_m.image_handle = t_bs_ring_h;
                    ba_m.x = ba_m.ix = t_bs_ring_r[0]; ba_m.y = ba_m.iy = t_bs_ring_r[1];
                    ba_m.w = ba_m.iw = t_bs_ring_r[2]; ba_m.h = ba_m.ih = t_bs_ring_r[3];
                }
            } else if (g_image_cache) {
                /* (a side not solid: where its strokes go, drawn white on black, an image's alpha) */
                const float bwid_[4] = { (float)box->s->border_top, (float)box->s->border_right, (float)box->s->border_bottom, (float)box->s->border_left };
                static const int sk_[4] = { 2, 1, 3, 0 };
                bool styled_ = false;
                for (int sd = 0; sd < 4; sd++) {
                    int st_ = box->s->border_style[sk_[sd]];
                    if (bwid_[sd] > 0.0f && (st_ == CSS_BORDER_DASHED || st_ == CSS_BORDER_DOTTED || st_ == CSS_BORDER_DOUBLE)) styled_ = true;   /* (3D styles: the whole side, as solid) */
                }
                int W_ = (int)ceil(box->width), H_ = (int)ceil(box->height);
                if (styled_ && W_ > 0 && H_ > 0 && W_ <= 4096 && H_ <= 4096) {
                    char key_[200];
                    snprintf(key_, sizeof key_, "cyber-bam:%dx%d:%g,%g,%g,%g:%d%d%d%d:%g,%g,%g,%g,%g,%g,%g,%g", W_, H_, bwid_[0], bwid_[1], bwid_[2], bwid_[3],
                             box->s->border_style[0], box->s->border_style[1], box->s->border_style[2], box->s->border_style[3],
                             ba_m.rx[0], ba_m.rx[1], ba_m.rx[2], ba_m.rx[3], ba_m.ry[0], ba_m.ry[1], ba_m.ry[2], ba_m.ry[3]);
                    if (image_cache_status(g_image_cache, key_) != 1) {
                        /* (the sides drawn white over transparency, an image the GPU
                         * draws: their coverage its alpha, which the mask takes) */
                        DisplayList tl_;
                        display_list_init(&tl_);
                        float col_[4][4];
                        for (int k = 0; k < 4; k++) { col_[k][0] = col_[k][1] = col_[k][2] = col_[k][3] = 1.0f; }
                        LayoutBox lb_ = *box;
                        lb_.x = 0.0; lb_.y = 0.0;
                        paint_border_sides(&tl_, &lb_, 0.0f, 0.0f, (float)box->width, (float)box->height, (const float (*)[4])col_, bwid_, false);
                        image_cache_put_dl(g_image_cache, key_, W_, H_, &tl_);
                        display_list_free(&tl_);
                    }
                    int h_ = image_cache_request(g_image_cache, key_, W_, H_);
                    if (h_ >= 0) {
                        memset(&ba_m, 0, sizeof ba_m);
                        ba_m.kind = 1;
                        ba_m.image_handle = h_;
                        ba_m.x = ba_m.ix = (float)box->x; ba_m.y = ba_m.iy = (float)box->y;
                        ba_m.w = ba_m.iw = (float)W_; ba_m.h = ba_m.ih = (float)H_;
                    }
                }
            }
            ba_mi = dl_add_mask(dl, &ba_m);
            if (ba_mi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, ba_mi, &ba_m)) ba_mi = -1;
        }
        /* (clipped to the padding or content box of a rounded box: by the inner curve) */
        int cr_mi = -1;
        DisplayMask cr_m;
        float crr[4];
        bool loc_ = box->s->bg_fixed == 2 && css_layout_box_scrolls(ctx, i);   /* (local on a scroller: its padding box's curve) */
        if (ba_mi < 0 && !pieces && box->s->bg_nl <= 1 && (box->s->bg_clip == 1 || box->s->bg_clip == 2) && box_round_mask(box, &cr_m) &&
            bg_clip_rect(ctx, box, box->s, loc_ ? 1 : box->s->bg_clip, crr) && crr[2] > crr[0] && crr[3] > crr[1]) {
            float in[4] = { crr[1] - cr_m.y, cr_m.x + cr_m.w - crr[2], cr_m.y + cr_m.h - crr[3], crr[0] - cr_m.x };   /* (top, right, bottom, left) */
            static const unsigned char hs[4] = { 3, 1, 1, 3 }, vs[4] = { 0, 0, 2, 2 };
            for (int c = 0; c < 4; c++) {
                cr_m.rx[c] -= in[hs[c]]; cr_m.ry[c] -= in[vs[c]];
                if (cr_m.rx[c] <= 0.0f || cr_m.ry[c] <= 0.0f) cr_m.rx[c] = cr_m.ry[c] = 0.0f;
            }
            cr_m.x = crr[0]; cr_m.y = crr[1]; cr_m.w = crr[2] - crr[0]; cr_m.h = crr[3] - crr[1];
            memset(cr_m.stop_pos, 0, sizeof cr_m.stop_pos);
            /* (the same box: the box's own rounding does) */
            if (in[0] > 0.0f || in[1] > 0.0f || in[2] > 0.0f || in[3] > 0.0f) cr_mi = dl_add_mask(dl, &cr_m);
            if (cr_mi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, cr_mi, &cr_m)) cr_mi = -1;
        }
        bool row_cells = !pieces && (box->s->table_role == 3 || box->s->table_role == 2 || (box->s->table_role == 6 && box->width > 0.0)) && box->s->bg_nl <= 1 &&
                         box->s->bg_clip != 3 &&
                         (box->s->background_color_a > 0.0f || box->s->background_image_url[0] || box->s->bg_grad);
        if (row_cells) {
            /* (the cells: a row's own; a column's, those of its table starting in it) */
            int cells[512], ncell = 0;
            if (box->s->table_role == 3) {
                for (int c = ctx->tree.nodes[i].first_child_idx; c >= 0 && ncell < 512; c = ctx->tree.nodes[c].next_sibling_idx) cells[ncell++] = c;
            } else if (box->s->table_role == 2) {
                for (int r = ctx->tree.nodes[i].first_child_idx; r >= 0; r = ctx->tree.nodes[r].next_sibling_idx)
                    if (ctx->boxes[r].s->table_role == 3 && ctx->boxes[r].s->display != CSS_DISPLAY_NONE)
                        for (int c = ctx->tree.nodes[r].first_child_idx; c >= 0 && ncell < 512; c = ctx->tree.nodes[c].next_sibling_idx) cells[ncell++] = c;
            } else {
                int t = ctx->tree.nodes[i].parent_idx;
                while (t >= 0 && ctx->boxes[t].s->table_role != 1) t = ctx->tree.nodes[t].parent_idx;
                bool tv = t >= 0 && ctx->boxes[t].s->writing_mode != 0;
                double c0 = (tv ? box->y : box->x) - 0.5, c1 = (tv ? box->y + box->height : box->x + box->width) - 0.5;
                for (int g = t >= 0 ? ctx->tree.nodes[t].first_child_idx : -1; g >= 0; g = ctx->tree.nodes[g].next_sibling_idx) {
                    int rr[2] = { g, -1 };
                    bool grp = ctx->boxes[g].s->table_role == 2;
                    for (int r = grp ? ctx->tree.nodes[g].first_child_idx : rr[0]; r >= 0; r = grp ? ctx->tree.nodes[r].next_sibling_idx : rr[1]) {
                        if (ctx->boxes[r].s->table_role != 3) continue;
                        for (int c = ctx->tree.nodes[r].first_child_idx; c >= 0 && ncell < 512; c = ctx->tree.nodes[c].next_sibling_idx) {
                            const LayoutBox *cb = &ctx->boxes[c];
                            double sx = tv ? (cb->s->direction == 1 ? cb->y + cb->height - 1.0 : cb->y) : (cb->s->direction == 1 ? cb->x + cb->width - 1.0 : cb->x);
                            if (sx >= c0 && sx < c1) cells[ncell++] = c;
                        }
                    }
                }
            }
            for (int q = 0; q < ncell; q++) {
                int c = cells[q];
                const LayoutBox *cb = &ctx->boxes[c];
                if (cb->s->table_role != 4 || cb->s->display == CSS_DISPLAY_NONE || cb->width <= 0.0 || cb->height <= 0.0) continue;
                float cx = (float)cb->x, cy = (float)cb->y, cw = (float)cb->width, ch = (float)cb->height;
                /* (a group's or column's background where the cell would be without its row's translation: the row
                 * moves its cells, not what is painted under them from outside it) */
                if (box->s->table_role != 3) {
                    int rw_ = ctx->tree.nodes[c].parent_idx;
                    const LayoutBox *rb_ = rw_ >= 0 ? &ctx->boxes[rw_] : NULL;
                    if (rb_ && rb_->s->table_role == 3 && rb_->s->has_translate) {
                        cx -= (float)(rb_->s->translate_x + rb_->s->translate_xpct * rb_->width);
                        cy -= (float)(rb_->s->translate_y + rb_->s->translate_ypct * rb_->height);
                    }
                }
                snap_rect(&cx, &cy, &cw, &ch);
                if (box->s->background_color_a > 0.0f &&
                    !display_list_add_rect(dl, cx, cy, cw, ch, (float)box->s->background_color_r, (float)box->s->background_color_g,
                                           (float)box->s->background_color_b, (float)box->s->background_color_a * op))
                    return false;
                if (g_image_cache && (box->s->background_image_url[0] || box->s->bg_grad)) {
                    float ca[4] = { cx, cy, cx + cw, cy + ch };
                    emit_background_image(ctx, dl, box, ca);
                }
            }
        }
        /* (border-shape: background and border in the shape instead) */
        bool bs_on = false;
        if (box->s->border_shape && !pieces && !row_cells) {
            /* (outside the clip its content gets) */
            DisplayMask rmk;
            if (round_mi >= 0) { rmk = dl->masks[round_mi]; dl_add_mask_cmd(dl, DL_MASK_END, round_mi, &rmk); }
            bs_on = emit_border_shape(dl, box, op);
            if (round_mi >= 0) dl_add_mask_cmd(dl, DL_MASK_BEGIN, round_mi, &rmk);
        }
        /* (an opaque border all round a rounded box: its background a pixel in from the outer curve, the border's edge its own) */
        int bleed_mi = -1;
        DisplayMask bleed_m;
        if (!bs_on && !row_cells && !pieces && !hid_cell && i != canvas_src && box->s->bg_clip == 0 && !box->s->border_shape && !box->s->bi_src && !box->s->bi_grad &&
            (box->s->background_color_a > 0.0f || box->s->background_image_url[0] || box->s->bg_grad) && cap_top + cap_bot <= 0.0f && box_round_mask(box, &bleed_m) &&
            ({ int och_b = -1; mc_owner(ctx, i, &och_b) < 0; })) {   /* (not in columns: the mask isn't cut into them) */
            static const int sk_[4] = { 2, 1, 3, 0 };
            const double bw_[4] = { box->s->border_top, box->s->border_right, box->s->border_bottom, box->s->border_left };
            bool opaque_ = true;
            for (int q = 0; q < 4 && opaque_; q++) {
                int st_ = box->s->border_style[sk_[q]];
                float c_[4];
                border_side_color(box, q == 0 ? 2 : q == 1 ? 1 : q == 2 ? 3 : 0, 1.0f, c_);
                opaque_ = bw_[q] >= 1.0 && (st_ == CSS_BORDER_SOLID || st_ == CSS_BORDER_DOUBLE) && c_[3] >= 0.999f;
            }
            if (opaque_) {
                bleed_m.x += 1.0f; bleed_m.y += 1.0f; bleed_m.w -= 2.0f; bleed_m.h -= 2.0f;
                for (int c = 0; c < 4; c++) { bleed_m.rx[c] = bleed_m.rx[c] > 1.0f ? bleed_m.rx[c] - 1.0f : 0.0f; bleed_m.ry[c] = bleed_m.ry[c] > 1.0f ? bleed_m.ry[c] - 1.0f : 0.0f; }
                if (bleed_m.w > 0.0f && bleed_m.h > 0.0f) {
                    bleed_mi = dl_add_mask(dl, &bleed_m);
                    if (bleed_mi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, bleed_mi, &bleed_m)) bleed_mi = -1;
                }
            }
        }
        if (!bs_on && !row_cells && !pieces && !hid_cell && i != canvas_src && box->width > 0.0f && box->height > cap_top + cap_bot && box->s->background_color_a > 0.0f && !col_done &&
            box->s->bg_clip != 3) {
            float bgx = (float)box->x, bgy = (float)box->y + cap_top, bgw = (float)box->width, bgh = (float)box->height - cap_top - cap_bot;
            if (ba_mi >= 0 && box->s->border_shape && dl->masks[ba_mi].kind == 1) { const DisplayMask *bm = &dl->masks[ba_mi]; bgx = bm->x; bgy = bm->y; bgw = bm->w; bgh = bm->h; }
            int cclip = bg_color_clip(ctx, box);
            float ccr[4];
            if (bg_clip_rect(ctx, box, box->s, cclip, ccr)) {
                /* (background-clip: the padding or content box) */
                float yb = bgy + bgh;
                if (ccr[1] > bgy) bgy = ccr[1];
                if (ccr[3] < yb) yb = ccr[3];
                bgx = ccr[0]; bgw = ccr[2] - ccr[0]; bgh = yb - bgy;
            }
            snap_rect(&bgx, &bgy, &bgw, &bgh);
            if (bgw > 0.0f && bgh > 0.0f)
            if (!display_list_add_rect(dl, bgx, bgy, bgw, bgh, (float)box->s->background_color_r,
                                       (float)box->s->background_color_g, (float)box->s->background_color_b,
                                       (float)box->s->background_color_a * op))
                return false;
        }
        if (!bs_on && !row_cells && !pieces && box->width >= 2.0f && box->height >= 2.0f && box->width * box->height >= 6.0f) {
            if (g_image_cache && (box->s->background_image_url[0] || box->s->bg_grad || box->s->bg_nl > 1) && i != canvas_src && !hid_cell && box->s->bg_clip != 3) {
                float bca[4];
                const float *bcp = NULL;
                /* (a table's box without its captions) */
                LayoutBox tbx = *box;
                if (cap_top + cap_bot > 0.0f) { tbx.y += cap_top; tbx.height -= cap_top + cap_bot; }
                const LayoutBox *ebx = cap_top + cap_bot > 0.0f ? &tbx : box;   /* (else itself: its index is looked up) */
                if (bg_clip_rect(ctx, ebx, box->s, box->s->bg_clip, bca)) bcp = bca;   /* (clipped to the padding or content box) */
                /* (border-area of a border-shape: as far as its ring goes) */
                if (ba_mi >= 0 && box->s->border_shape && dl->masks[ba_mi].kind == 1) { const DisplayMask *bm = &dl->masks[ba_mi]; bca[0] = bm->x; bca[1] = bm->y; bca[2] = bm->x + bm->w; bca[3] = bm->y + bm->h; bcp = bca; }
                if (!bcp && cap_top + cap_bot > 0.0f) { bca[0] = (float)tbx.x; bca[1] = (float)tbx.y; bca[2] = (float)(tbx.x + tbx.width); bca[3] = (float)(tbx.y + tbx.height); bcp = bca; }
                int fmo_ = -1, fch_ = -1;
                if (box->s->bdb_clone && ebx == box) fmo_ = mc_owner(ctx, i, &fch_);
                if (fmo_ >= 0) {
                    /* (cloned: each fragment its own box, its images placed and clipped in it) */
                    const LayoutBox *mb_ = &ctx->boxes[fmo_], *chb_ = &ctx->boxes[fch_];
                    float ftop_ = (float)(mb_->y + mb_->padding_top + mb_->s->border_top), fH_ = mb_->mc_h;
                    if (chb_->mc_seg_h > 0.0f) { ftop_ = chb_->mc_src; fH_ = chb_->mc_seg_h; }
                    float y0_ = (float)box->y, yE_ = (float)(box->y + box->height);
                    float B1_ = ftop_ + (floorf((y0_ - ftop_) / (fH_ > 1.0f ? fH_ : 1.0f) + 1e-4f) + 1.0f) * fH_;
                    int nb_ = 0;
                    while (fH_ > 1.0f && nb_ < 64 && B1_ + nb_ * fH_ < yE_ - 0.5f) nb_++;
                    for (int j_ = 0; fH_ > 1.0f && j_ <= nb_; j_++) {
                        float a_ = j_ == 0 ? y0_ : B1_ + (j_ - 1) * fH_, b_ = B1_ + j_ * fH_;
                        if (b_ > yE_ || j_ == nb_) b_ = yE_;
                        if (b_ - a_ < 0.5f) continue;
                        LayoutBox fb_ = *box;
                        fb_.y = a_;
                        fb_.height = b_ - a_;
                        float fa_[4] = { (float)box->x, a_, (float)(box->x + box->width), b_ };
                        if (bcp) { fa_[0] = bca[0]; fa_[2] = bca[2]; fa_[1] = a_ + (bca[1] - y0_); fa_[3] = b_ - (yE_ - bca[3]); }
                        if (!(fa_[2] > fa_[0] && fa_[3] > fa_[1])) continue;
                        t_bg_area_clip = 1; t_bg_owner = -1; emit_background_image(ctx, dl, &fb_, fa_); t_bg_area_clip = 0;
                    }
                } else
                if (!bcp || (bca[2] > bca[0] && bca[3] > bca[1]) || box->s->bg_nl > 1) { t_bg_area_clip = 1; t_bg_owner = i; emit_background_image(ctx, dl, ebx, bcp); t_bg_owner = -1; t_bg_area_clip = 0; }
            }
        }
        if (bleed_mi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, bleed_mi, &bleed_m);
        /* (background-clip: text, a gradient or an image: painted, then cut to the glyphs after the subtree) */
        /* (an inline over several lines: over all its pieces) */
        float pu_[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
        if (pieces && box->s->display == CSS_DISPLAY_INLINE)
            for (int q = 0; q < pieces->n; q++) {
                const LayoutPiece *pc = &pieces->p[q];
                const LayoutBox *ab = pc->anchor >= 0 ? &ctx->boxes[pc->anchor] : box;
                float px = (float)(ab->x + pc->dx), py = (float)(ab->y + pc->dy);
                if (pc->w <= 0.0 || pc->h <= 0.0) continue;
                if (px < pu_[0]) pu_[0] = px;
                if (py < pu_[1]) pu_[1] = py;
                if (px + (float)pc->w > pu_[2]) pu_[2] = px + (float)pc->w;
                if (py + (float)pc->h > pu_[3]) pu_[3] = py + (float)pc->h;
            }
        bool pu_ok_ = pu_[2] > pu_[0] && pu_[3] > pu_[1];
        if (g_image_cache && box->s->bg_clip == 3 && box->s->bg_nl <= 1 && (box->s->background_image_url[0] || box->s->bg_grad) && n_ct < 16 &&
            (!pieces || pu_ok_) && ((box->width >= 1.0f && box->height >= 1.0f) || pu_ok_)) {
            float gs_[4];
            if (!(box->s->bg_grad && !box->s->background_image_url[0] && grad_solid(box->s->bg_grad, gs_))) {
                int P_ = dl->count;
                LayoutStyle cs_ = *box->s;
                cs_.bg_clip = 0;
                LayoutBox cb_ = *box;
                cb_.s = &cs_;
                if (pieces && pu_ok_) { cb_.x = pu_[0]; cb_.y = pu_[1]; cb_.width = pu_[2] - pu_[0]; cb_.height = pu_[3] - pu_[1]; }
                t_bg_owner = i;
                emit_background_image(ctx, dl, &cb_, pieces && pu_ok_ ? pu_ : NULL);
                t_bg_owner = -1;
                ct_P[n_ct] = P_; ct_E[n_ct] = dl->count; ct_m0[n_ct] = t_ctm_n; ct_box[n_ct] = i; ct_end[n_ct] = subtree_end(ctx, i);
                n_ct++;
            }
        }
        if (ba_mi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, ba_mi, &ba_m);
        if (cr_mi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, cr_mi, &cr_m);
        if (box->s->shadow_multi && !pieces && box->width > 0.0f && box->height > 0.0f) {
            /* (inset shadows: over the background, inside the padding box, around the hole moved and shrunk) */
            LayoutStyle *ss = (LayoutStyle *)malloc(sizeof *ss);
            for (int shk = box->s->shadow_n - 1; ss && shk >= 0; shk--) {
                if (!css_layout_shadow_item(ctx, box, shk, ss) || !ss->shadow_inset) continue;
                float p0 = (float)(box->x + box->s->border_left), p1 = (float)(box->y + box->s->border_top);
                float p2 = (float)(box->x + box->width - box->s->border_right), p3 = (float)(box->y + box->height - box->s->border_bottom);
                if (p2 <= p0 || p3 <= p1) continue;
                float sp = ss->shadow_spread;
                float h0 = p0 + ss->shadow_x + sp, h1 = p1 + ss->shadow_y + sp, h2 = p2 + ss->shadow_x - sp, h3 = p3 + ss->shadow_y - sp;
                DisplayMask irr;
                if (box_round_mask(box, &irr)) {
                    /* (rounded: the padding box's curve, the hole's its radii less the spread) */
                    static const unsigned char ihs[4] = { 3, 1, 1, 3 }, ivs[4] = { 0, 0, 2, 2 };
                    float bw[4] = { (float)box->s->border_top, (float)box->s->border_right, (float)box->s->border_bottom, (float)box->s->border_left };
                    DisplayMask sm;
                    memset(&sm, 0, sizeof sm);
                    sm.kind = 5;
                    sm.image_handle = -1;
                    sm.x = p0; sm.y = p1; sm.w = p2 - p0; sm.h = p3 - p1;
                    sm.ix = h0; sm.iy = h1; sm.iw = h2 > h0 ? h2 - h0 : 0.0f; sm.ih = h3 > h1 ? h3 - h1 : 0.0f;
                    for (int c = 0; c < 4; c++) {
                        float px = irr.rx[c] - bw[ihs[c]], py = irr.ry[c] - bw[ivs[c]];
                        if (px <= 0.0f || py <= 0.0f) px = py = 0.0f;
                        sm.rx[c] = px; sm.ry[c] = py;
                        float g = -sp, kx = g > 0.0f && px < g ? px / g - 1.0f : 0.0f, ky = g > 0.0f && py < g ? py / g - 1.0f : 0.0f;
                        sm.ex_rx[c] = px <= 0.0f ? 0.0f : g > 0.0f ? px + g * (1.0f + kx * kx * kx) : (px - sp > 0.0f ? px - sp : 0.0f);
                        sm.ex_ry[c] = py <= 0.0f ? 0.0f : g > 0.0f ? py + g * (1.0f + ky * ky * ky) : (py - sp > 0.0f ? py - sp : 0.0f);
                    }
                    int mi = sm.w > 0.0f && sm.h > 0.0f ? dl_add_mask(dl, &sm) : -1;
                    if (mi >= 0 && display_list_reserve(dl, 1)) {
                        DisplayListCmd *cmd = &dl->cmds[dl->count++];
                        memset(cmd, 0, sizeof(*cmd));
                        cmd->type = DL_SHADOW;
                        cmd->x = sm.x; cmd->y = sm.y; cmd->w = sm.w; cmd->h = sm.h;
                        cmd->r = ss->shadow_cc ? (float)box->s->color_r : ss->shadow_r; cmd->g = ss->shadow_cc ? (float)box->s->color_g : ss->shadow_g;
                        cmd->b = ss->shadow_cc ? (float)box->s->color_b : ss->shadow_b; cmd->a = (ss->shadow_cc ? (float)box->s->color_a : ss->shadow_a) * op;
                        cmd->u.mask_index = mi;
                    }
                    continue;
                }
                if (h0 < p0) h0 = p0;
                if (h1 < p1) h1 = p1;
                if (h2 > p2) h2 = p2;
                if (h3 > p3) h3 = p3;
                if (h2 <= h0 || h3 <= h1) { h0 = h2 = p0; h1 = h3 = p3; }   /* (no hole: all of it) */
                {   /* (on whole pixels, as the box; the bands each a whole number of them) */
                    float q0 = roundf(p0), q1 = roundf(p1), q2 = roundf(p2), q3 = roundf(p3);
                    h0 = q0 + roundf(h0 - p0); h1 = q1 + roundf(h1 - p1); h2 = q2 - roundf(p2 - h2); h3 = q3 - roundf(p3 - h3);
                    p0 = q0; p1 = q1; p2 = q2; p3 = q3;
                }
                float rc[4][4] = { { p0, p1, p2, h1 }, { p0, h3, p2, p3 }, { p0, h1, h0, h3 }, { h2, h1, p2, h3 } };
                for (int q = 0; q < 4; q++)
                    if (rc[q][2] > rc[q][0] && rc[q][3] > rc[q][1])
                        display_list_add_rect(dl, rc[q][0], rc[q][1], rc[q][2] - rc[q][0], rc[q][3] - rc[q][1],
                                              ss->shadow_cc ? (float)box->s->color_r : ss->shadow_r, ss->shadow_cc ? (float)box->s->color_g : ss->shadow_g,
                                              ss->shadow_cc ? (float)box->s->color_b : ss->shadow_b, (ss->shadow_cc ? (float)box->s->color_a : ss->shadow_a) * op);
            }
            free(ss);
        }

        /* Replaced images: <img src="..."> */
        if (node && node->type == HTML_NODE_ELEMENT &&
            (strcasecmp(node->tag_name, "img") == 0 || display_list_object_image(node)) && g_image_cache) {
            /* (content-visibility: hidden: its image is its content, skipped) */
            char *url = box->s->cv_hidden ? NULL : display_list_image_source(ctx->base_url, node, (float)box->width);
            if (url && box->s->img_orient_none) url = display_list_noexif_node(url, ctx->base_url, node);
            if (url && node->store_id) url = dl_anim_frame_url(url, node->store_id, box->s->img_anim);
            if (url) {
                /* (rounded, with a border or padding: the content box's curve too) */
                float in4[4] = { (float)(box->s->border_top + box->padding_top), (float)(box->s->border_right + box->padding_right),
                                 (float)(box->s->border_bottom + box->padding_bottom), (float)(box->s->border_left + box->padding_left) };
                int cmi = -1;
                DisplayMask cm;
                if (round_mi >= 0 && !box->s->border_shape && !box->s->corner_shaped && (in4[0] > 0.0f || in4[1] > 0.0f || in4[2] > 0.0f || in4[3] > 0.0f)) {
                    static const unsigned char hs[4] = { 3, 1, 1, 3 }, vs[4] = { 0, 0, 2, 2 };
                    cm = dl->masks[round_mi];
                    cm.x += in4[3]; cm.y += in4[0]; cm.w -= in4[1] + in4[3]; cm.h -= in4[0] + in4[2];
                    for (int c = 0; c < 4; c++) {
                        cm.rx[c] -= in4[hs[c]]; cm.ry[c] -= in4[vs[c]];
                        if (cm.rx[c] <= 0.0f || cm.ry[c] <= 0.0f) cm.rx[c] = cm.ry[c] = 0.0f;
                    }
                    if (cm.w > 0.0f && cm.h > 0.0f) {
                        cmi = dl_add_mask(dl, &cm);
                        if (cmi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, cmi, &cm)) cmi = -1;
                    }
                }
                /* (overflow: visible given: the image not clipped by the corners either, CSS Overflow 4) */
                bool unround = round_mi >= 0 && cmi < 0 && box->s->ovf_visible_given && box->s->overflow == 0 && !box->s->overflow_clip &&
                               !box->s->border_shape && dl->mask_count > 0 && dl->mask_count - 1 == round_mi;
                if (unround) dl_add_mask_cmd(dl, DL_MASK_END, round_mi, &dl->masks[round_mi]);
                emit_image_async(dl, box, url, op);
                if (unround) dl_add_mask_cmd(dl, DL_MASK_BEGIN, round_mi, &dl->masks[round_mi]);
                if (cmi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, cmi, &cm);
                free(url);
            }
            dl_hl_replaced(dl, ctx, i, node, op);
            /* (its border, which the rest of the loop paints) */
            goto replaced_border;
        }

        /* Inline <svg>: the outermost one paints its whole subtree. */
        if (node && node->type == HTML_NODE_ELEMENT && node->tag_name &&
            strcasecmp(node->tag_name, "svg") == 0 && g_image_cache && ctx->doc) {
            int di = ctx->tree.nodes[i].dom_node_idx;
            if (inside_svg(&ctx->doc->array, di)) continue;
            if (!box->s->cv_hidden) emit_inline_svg(ctx, dl, box, di, op);
            /* (its border, as an image's) */
            goto replaced_border;
        }

        /* <video>: the frame its player shows now, letterboxed (object-fit
         * defaults to contain for video). */
        if (node && node->type == HTML_NODE_ELEMENT && node->store_id &&
            strcasecmp(node->tag_name, "video") == 0 && g_image_cache) {
            const uint8_t *px = NULL;
            int vw = 0, vh = 0;
            uint64_t frame_id = 0;
            /* (its poster until it plays or seeks: the show-poster flag) */
            const char *pa_ = node_attribute_value(node, "poster");
            const char *lz_ = node_attribute_value(node, "loading");
            bool lzoff_ = lz_ && !strcasecmp(lz_, "lazy") && ctx->viewport_height > 0 && box->y > ctx->viewport_height;   /* (a lazy one far off: not fetched) */
            if (!box->s->cv_hidden && pa_ && pa_[0] && !lzoff_ && media_poster_shown(node->store_id)) {
                dlp_dyn("poster");
                t_dl_poster = true;
                char *pu_ = display_list_image_source(ctx->base_url, node, (float)box->width);
                t_dl_poster = false;
                if (pu_) {
                    LayoutBox pbox = *box;
                    LayoutStyle pstyle = *box->s;
                    pbox.s = &pstyle;
                    if (pstyle.object_fit == 0) pstyle.object_fit = 1;
                    emit_image_async(dl, &pbox, pu_, op);
                    free(pu_);
                }
            } else
            if (!box->s->cv_hidden && media_video_thread_has(node->store_id) && g_image_cache) {
                /* (playing, the video thread's: the frame it put last, drawn by the same handle as it sends more) */
                char key[48];
                snprintf(key, sizeof(key), "cyber-video-frame:%u", node->store_id);
                if (image_cache_status(g_image_cache, key) == 1) {
                    LayoutBox vbox = *box;
                    LayoutStyle vstyle = *box->s;
                    vbox.s = &vstyle;
                    if (vstyle.object_fit == 0) vstyle.object_fit = 1;
                    emit_image_async(dl, &vbox, key, op);
                }
            } else
            if (!box->s->cv_hidden) {
                char key[48];
                snprintf(key, sizeof(key), "cyber-video-frame:%u", node->store_id);
                /* (the frame decoded for now; one still decoding, a paused player's seek, not waited for: the
                 * last one put stays, its pixels replaced when it comes (media_refresh_video_frames).  Only the
                 * first waits, with nothing to show before it) */
                bool shown_ = image_cache_status(g_image_cache, key) == 1 && media_video_last_frame_current(node->store_id);
                if (media_video_frame_ready_for_node(node->store_id, &px, &vw, &vh, &frame_id) ||
                    (!shown_ && media_video_frame_for_node(node->store_id, &px, &vw, &vh, &frame_id))) {
                    dl_video_put(ctx, node->store_id, px, vw, vh, frame_id);
                    dlp_note_video(node->store_id, vw, vh);
                    shown_ = true;
                }
                if (shown_) {
                    LayoutBox vbox = *box;
                    LayoutStyle vstyle = *box->s;
                    vbox.s = &vstyle;
                    if (vstyle.object_fit == 0) vstyle.object_fit = 1;
                    emit_image_async(dl, &vbox, key, op);
                }
            }
            /* (its border, as an image's) */
            goto replaced_border;
        }

        /* (an <audio> with controls: its control bar, a light panel and a play button, as browsers draw one) */
        if (node && node->type == HTML_NODE_ELEMENT && node->tag_name && !strcasecmp(node->tag_name, "audio") &&
            node_attribute_value(node, "controls") && !box->s->cv_hidden && box->s->visibility != CSS_VISIBILITY_HIDDEN) {
            float ax = (float)(box->x + box->s->border_left + box->padding_left), ay = (float)(box->y + box->s->border_top + box->padding_top);
            float aw = (float)(box->width - box->s->border_left - box->s->border_right - box->padding_left - box->padding_right);
            float ah = (float)(box->height - box->s->border_top - box->s->border_bottom - box->padding_top - box->padding_bottom);
            if (aw > 0.0f && ah > 0.0f) {
                display_list_add_rect(dl, ax, ay, aw, ah, 0.945f, 0.953f, 0.957f, op);
                float bs = ah * 0.3f;
                if (bs > 1.0f && aw > ah) display_list_add_rect(dl, ax + ah * 0.35f, ay + (ah - bs) / 2.0f, bs * 0.8f, bs, 0.0f, 0.0f, 0.0f, op);
            }
        }
        /* (an iframe: its frame's document) */
        if (node && node->type == HTML_NODE_ELEMENT && node->store_id && node->tag_name && !box->s->cv_hidden && box->s->visibility != CSS_VISIBILITY_HIDDEN &&
            (!clip || clip[i][0] <= clip[i][2]) &&
            (!strcasecmp(node->tag_name, "iframe") || !strcasecmp(node->tag_name, "object") || !strcasecmp(node->tag_name, "embed") || !strcasecmp(node->tag_name, "frame")))
        {
            int ff_ = dl->count;
            dlp_dyn("frame");
            dl_emit_frame(dl, box, node->store_id);
            if (t_ol_def && i < t_ol_def_n && (t_ol_def[i] & 2)) ol_keep(dl, i, ff_);   /* (kept for later: over the blocks after it) */
        }
        /* (a 2D canvas with a bitmap (browser/canvas2d.c): that image, placed as an image is) */
        if (node && node->type == HTML_NODE_ELEMENT && node->store_id && g_image_cache && !box->s->cv_hidden &&
            strcasecmp(node->tag_name, "canvas") == 0 && canvas2d_has(node->store_id)) {
            /* (its bitmap a GPU target drawn on in place: the list patched while it keeps the same one, display_list_patch.
             * CYBER_DLP_CANVAS=0: the list made again each frame on a page with one, YouTube's ambient glow) */
            char key[48];
            if (!canvas2d_paint_key(node->store_id, key, sizeof key)) dlp_dyn("canvas");
            else {
                dlp_note_canvas(node->store_id, key);
                LayoutBox cbox = *box;
                LayoutStyle cstyle = *box->s;
                cbox.s = &cstyle;
                emit_image_async(dl, &cbox, key, op);
            }
            goto replaced_border;
        }
        /* (a 2D canvas: its solid rectangles, from its bitmap's pixels to its content box;
         * an element a paint worklet drew for: from its padding box's corner) */
        if (node && node->type == HTML_NODE_ELEMENT && node->store_id) {
            const DlCanvasOps *co = dl_canvas_ops(node->store_id, false);
            if (co && co->n > 0 && !box->s->cv_hidden) {   /* (content-visibility: hidden: its drawing is its content, not painted) */
                bool is_cv = strcasecmp(node->tag_name, "canvas") == 0;
                const char *wa = is_cv ? node_attribute_value(node, "width") : NULL, *ha = is_cv ? node_attribute_value(node, "height") : NULL;
                double bw = wa && *wa ? atof(wa) : 300.0, bh = ha && *ha ? atof(ha) : 150.0;
                double pd = is_cv ? 1.0 : 0.0;
                double cx = box->x + box->s->border_left + box->padding_left * pd, cy = box->y + box->s->border_top + box->padding_top * pd;
                double cw = box->width - box->s->border_left - box->s->border_right - (box->padding_left + box->padding_right) * pd;
                double ch = box->height - box->s->border_top - box->s->border_bottom - (box->padding_top + box->padding_bottom) * pd;
                if (!is_cv) { bw = cw; bh = ch; }
                if (bw > 0.0 && bh > 0.0 && cw > 0.0 && ch > 0.0) {
                    /* (the bitmap placed as object-fit and object-position say, clipped to the content box) */
                    int of = is_cv ? box->s->object_fit : 0;
                    /* (object-view-box: that part of the bitmap stands for it) */
                    double vbx = 0.0, vby = 0.0, vbw = bw, vbh = bh;
                    if (!(is_cv && box->s->ovb_kind && css_layout_view_box(box->s, bw, bh, &vbx, &vby, &vbw, &vbh) && vbw > 0.0 && vbh > 0.0)) {
                        vbx = vby = 0.0; vbw = bw; vbh = bh;
                    }
                    double sx = cw / vbw, sy = ch / vbh;
                    if (of == 1 || of == 2 || of == 4) {
                        double s = of == 2 ? fmax(sx, sy) : fmin(sx, sy);
                        if (of == 4 && s > 1.0) s = 1.0;
                        sx = sy = s;
                    } else if (of == 3) sx = sy = 1.0;
                    double pxf = !is_cv ? 0.0 : box->s->obj_pos_set ? box->s->obj_xf : 0.5, pyf = !is_cv ? 0.0 : box->s->obj_pos_set ? box->s->obj_yf : 0.5;
                    double pxp = is_cv && box->s->obj_pos_set ? box->s->obj_xpx : 0.0, pyp = is_cv && box->s->obj_pos_set ? box->s->obj_ypx : 0.0;
                    double bx0 = cx + (cw - vbw * sx) * pxf + pxp - vbx * sx, by0 = cy + (ch - vbh * sy) * pyf + pyp - vby * sy;
                    int from_c = dl->count;
                    for (int q = 0; q < co->n; q++) {
                        if (co->free_r && co->free_r[q]) continue;   /* (after the clip, below) */
                        double x0 = co->r[q][0], y0 = co->r[q][1], x1 = x0 + co->r[q][2], y1 = y0 + co->r[q][3];
                        if (co->url[q]) {
                            /* (an image: drawn whole, the bitmap's edges cutting it; a gradient: rastered at its size) */
                            int hd = -1;
                            if (!strncmp(co->url[q], "cyber-cvgrad:", 13)) {
                                char gk[320];
                                int gw = (int)lround((x1 - x0) * sx), gh = (int)lround((y1 - y0) * sy);
                                if (g_image_cache && gw > 0 && gh > 0 && gw <= 4096 && gh <= 4096 && grad_image_key(co->url[q] + 13, gw, gh, gk, sizeof gk))
                                    hd = image_cache_request(g_image_cache, gk, 0, 0);
                            } else if (!strncmp(co->url[q], "cyber-cvclip:", 13)) {
                                /* (a part of an image: drawn whole, cut to where the part goes) */
                                float ccl[4];
                                const char *bar = strchr(co->url[q], '|');
                                if (!bar || sscanf(co->url[q] + 13, "%f,%f,%f,%f", &ccl[0], &ccl[1], &ccl[2], &ccl[3]) != 4) continue;
                                hd = g_image_cache ? image_cache_request(g_image_cache, bar + 1, 0, 0) : -1;
                                int from_i = dl->count;
                                if (hd >= 0) emit_image(dl, (float)(bx0 + x0 * sx), (float)(by0 + y0 * sy), (float)((x1 - x0) * sx), (float)((y1 - y0) * sy), hd);
                                float cr_[4] = { (float)(bx0 + ccl[0] * sx), (float)(by0 + ccl[1] * sy), (float)(bx0 + (ccl[0] + ccl[2]) * sx), (float)(by0 + (ccl[1] + ccl[3]) * sy) };
                                if (dl->count > from_i) dl_clip_range(dl, from_i, cr_);
                                continue;
                            } else hd = g_image_cache ? image_cache_request(g_image_cache, co->url[q], 0, 0) : -1;
                            if (hd >= 0) emit_image(dl, (float)(bx0 + x0 * sx), (float)(by0 + y0 * sy), (float)((x1 - x0) * sx), (float)((y1 - y0) * sy), hd);
                            continue;
                        }
                        if (x0 < 0.0) x0 = 0.0;
                        if (y0 < 0.0) y0 = 0.0;
                        if (x1 > bw) x1 = bw;
                        if (y1 > bh) y1 = bh;
                        if (x1 <= x0 || y1 <= y0) continue;
                        uint32_t v = co->c[q];
                        display_list_add_rect(dl, (float)(bx0 + x0 * sx), (float)(by0 + y0 * sy), (float)((x1 - x0) * sx), (float)((y1 - y0) * sy),
                                              (float)(v >> 24) / 255.0f, (float)((v >> 16) & 255) / 255.0f, (float)((v >> 8) & 255) / 255.0f,
                                              (float)(v & 255) / 255.0f * op);
                    }
                    /* (inside the content box and the bitmap) */
                    float cc[4] = { (float)fmax(cx, bx0), (float)fmax(cy, by0), (float)fmin(cx + cw, bx0 + bw * sx), (float)fmin(cy + ch, by0 + bh * sy) };
                    /* (a canvas: overflow: visible shows what is past its box, the bitmap's edges still) */
                    if (is_cv && box->s->ovf_visible_given && box->s->overflow == 0) { cc[0] = (float)bx0; cc[1] = (float)by0; cc[2] = (float)(bx0 + bw * sx); cc[3] = (float)(by0 + bh * sy); }
                    if (dl->count > from_c) dl_clip_range(dl, from_c, cc);
                    /* (a worklet's border-image: wherever it reaches) */
                    for (int q = 0; !is_cv && co->free_r && q < co->n; q++) {
                        if (!co->free_r[q]) continue;
                        uint32_t v = co->c[q];
                        display_list_add_rect(dl, (float)(cx + co->r[q][0]), (float)(cy + co->r[q][1]), co->r[q][2], co->r[q][3],
                                              (float)(v >> 24) / 255.0f, (float)((v >> 16) & 255) / 255.0f, (float)((v >> 8) & 255) / 255.0f,
                                              (float)(v & 255) / 255.0f * op);
                    }
                }
            }
        }
        /* <canvas> with a WebGL or WebGPU context: its last presented frame
         * (browser/webgpu_api.c puts it in the image cache), stretched to
         * the content box as a canvas is. */
        if (node && node->type == HTML_NODE_ELEMENT && node->store_id &&
            strcasecmp(node->tag_name, "canvas") == 0 && g_image_cache && webgpu_canvas_has_frame(node->store_id)) {
            char key[48];
            snprintf(key, sizeof(key), "cyber-canvas:%u", node->store_id);
            LayoutBox cbox = *box;
            LayoutStyle cstyle = *box->s;
            cbox.s = &cstyle;
            /* (object-fit and object-position: of the canvas's bitmap, as for an image) */
            emit_image_async(dl, &cbox, key, op);
            continue;
        }

        /* Emit glyphs for text nodes when a default font is available.
         * Text nodes often have no measured box size in this layout engine,
         * so emit them before the visibility/size filters.
         * Skip nodes whose box has collapsed to the viewport root; they have
         * not been positioned and would all overlap at the origin. */
        if (default_font && ctx->doc) {
            if (node && node->type == HTML_NODE_TEXT && !dl_svg_text_node(ctx, i) && !dl_svg_owned_text(ctx, i) && !dl_fallback_text(node) &&
                css_layout_node_text(ctx, node) && css_layout_node_text(ctx, node)[0] &&
                (!text_is_whitespace(css_layout_node_text(ctx, node)) || dl_frags_ell(ctx, i) || dl_frags_deco(ctx, i) ||
                 (g_hl_nseg && node->store_id && dl_hl_node_has(node->store_id)))) {
                bool root_sized = (box->x == 0.0 && box->y == 0.0 &&
                                   box->width == ctx->viewport_width &&
                                   box->height == ctx->viewport_height);
                if (!root_sized) {
                    float tr = (float)box->s->color_r;
                    float tg = (float)box->s->color_g;
                    float tb = (float)box->s->color_b;
                    float ta = (float)box->s->color_a;
                    if (box->s->tfill_set) {   /* (-webkit-text-fill-color) */
                        uint32_t fv = box->s->tfill_rgba;
                        tr = (float)(fv >> 24) / 255.0f; tg = (float)((fv >> 16) & 255) / 255.0f; tb = (float)((fv >> 8) & 255) / 255.0f; ta = (float)(fv & 255) / 255.0f;
                    }
                    /* (transparent text paints nothing) */
                    ta *= op;
                    if (box->s->font_size < 0.5) ta = 0.0f;   /* (font-size 0) */
                    /* (transparent text under background-clip: text: drawn, decorations and all, in that background's color) */
                    bool clip_on = false;
                    if (ta <= 0.0f && box->s->font_size >= 0.5 && !box->s->tfill_set)
                        for (int pa = ctx->tree.nodes[i].parent_idx; pa >= 0; pa = ctx->tree.nodes[pa].parent_idx) {
                            const LayoutStyle *ps = ctx->boxes[pa].s;
                            if (ps->bg_clip != 3 && !(ps->bg_clip == 4 && ps->bg_clip_txt)) continue;   /* (border-area text too) */
                            float gs[4];
                            /* (layers of one color each, blended: the color they make, over the background color) */
                            if (ps->bg_nl > 1 && ps->bg_nl <= 8) {
                                LayoutStyle *ls_ = (LayoutStyle *)malloc(sizeof *ls_);
                                double cc[3] = { ps->background_color_r, ps->background_color_g, ps->background_color_b };
                                bool ok_ = ls_ != NULL && ps->background_color_a >= 0.999f;
                                for (int k = ps->bg_nl - 1; ok_ && k >= 0; k--) {
                                    float lc[4];
                                    const LayoutStyle *lk_ = k == 0 ? ps : (css_layout_bg_layer(ctx, &ctx->boxes[pa], k, ls_) ? ls_ : NULL);   /* (the first layer: the box's own) */
                                    if (!lk_ || lk_->background_image_url[0] || !lk_->bg_grad ||
                                        !grad_solid(lk_->bg_grad, lc) || lc[3] < 0.999f) { ok_ = false; break; }
                                    int bm = ps->bgb_n ? ps->bgb[k % ps->bgb_n] : 0;
                                    for (int q = 0; q < 3; q++) {
                                        double s_ = lc[q], d_ = cc[q], r_;
                                        switch (bm) {
                                            case 0: r_ = s_; break;
                                            case 1: r_ = s_ * d_; break;
                                            case 2: r_ = s_ + d_ - s_ * d_; break;
                                            case 4: r_ = s_ < d_ ? s_ : d_; break;
                                            case 5: r_ = s_ > d_ ? s_ : d_; break;
                                            case 10: r_ = fabs(s_ - d_); break;
                                            case 11: r_ = s_ + d_ - 2.0 * s_ * d_; break;
                                            default: ok_ = false; r_ = s_; break;
                                        }
                                        cc[q] = r_;
                                    }
                                }
                                free(ls_);
                                if (ok_) { tr = (float)cc[0]; tg = (float)cc[1]; tb = (float)cc[2]; ta = op; clip_on = true; break; }
                            }
                            if (ps->bg_grad && !ps->background_image_url[0] && grad_solid(ps->bg_grad, gs) && gs[3] > 0.0f) {
                                tr = gs[0]; tg = gs[1]; tb = gs[2]; ta = gs[3] * op; clip_on = true;
                            } else if (ps->background_color_a > 0.0f && !ps->bg_grad && !ps->background_image_url[0]) {
                                tr = (float)ps->background_color_r; tg = (float)ps->background_color_g; tb = (float)ps->background_color_b;
                                ta = (float)ps->background_color_a * op; clip_on = true;
                            }
                            break;
                        }
                    /* (transparent text under a gradient or image clipped to text: its glyphs marked, the background cut to them) */
                    bool ct_mark = false;
                    int ct_owner = -1;
                    if (!clip_on && ta <= 0.0f && box->s->font_size >= 0.5)
                        for (int pa = ctx->tree.nodes[i].parent_idx; pa >= 0; pa = ctx->tree.nodes[pa].parent_idx) {
                            const LayoutStyle *ps = ctx->boxes[pa].s;
                            if (ps->bg_clip != 3) continue;
                            float gs[4];
                            if ((ps->background_image_url[0] || ps->bg_grad) && ps->bg_nl <= 1 && !(ps->bg_grad && !ps->background_image_url[0] && grad_solid(ps->bg_grad, gs))) {
                                tr = tg = tb = 1.0f; ta = 1.0f; ct_mark = true; ct_owner = pa;
                            }
                            break;
                        }
                    /* Scale glyph metrics for the box's font size; the shaper
                     * itself was loaded at 16px. */
                    double fs = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
                    float scale = (float)(fs / 16.0);
                    /* Pick the font variant matching the box's typography
                     * (sans/serif/mono x bold x italic). */
                    int fslot = box->font_slot >= 0 ? box->font_slot : display_list_resolve_font_slot(
                        box->s->font_family, box->s->font_weight, box->s->font_italic ? 1 : 0);
                    TextShaper *font = display_list_get_font(fslot);
                    if (!font) font = default_font;
                    int from_cmd = dl->count;
                    /* (vertical text: drawn in its line's own axes from 0, 0, then each
                     * piece turned into the box, lines right to left (vertical-rl,
                     * sideways-rl) or left to right; glyphs kept upright in their place) */
                    bool vert_text = box->s->writing_mode != 0;
                    double box_x0 = box->x, box_y0 = box->y;
                    if (vert_text) { box->x = 0.0; box->y = 0.0; }
                    text_shaper_set_spacing(box->s->letter_spacing, box->s->word_spacing, scale);
                    text_shaper_set_upright((box->s->writing_mode == 1 || box->s->writing_mode == 2) && box->s->text_orient != 2 ? (box->s->text_orient == 1 ? 2 : 1) : 0);
                    text_shaper_set_autospace(((box->s->writing_mode == 1 || box->s->writing_mode == 2) && box->s->text_orient == 1 ? 0 : box->s->autospace) | (box->s->trim_off ? 4 : 0));   /* (upright: no autospace) */
                    text_shaper_set_features(box->s->ot_tags, box->s->ot_n);
                    dl_apply_font_palette(box->s);
                    display_list_set_font_chain(box->s->font_family, box->s->font_weight, box->s->font_italic ? 1 : 0);
                    text_shaper_set_emoji(box->s->fv_emoji);
                    text_shaper_base_shift = 0.0f;
                    if (box->s->font_family && strchr(box->s->font_family, ',') && !vert_text) {
                        /* (the first font that has a space: its baseline, when another draws first) */
                        TextShaper *mf_ = font_registry_slot(font_registry_resolve_first(box->s->font_family, box->s->font_weight, box->s->font_italic != 0,
                                                                                         box->s->font_is_oblique != 0, box->s->font_oblique_deg, box->s->font_stretch));
                        if (mf_ && mf_ != font) {
                            float a0 = 0.8f, d0 = 0.2f, g0 = 0.0f, a1 = 0.8f, d1 = 0.2f, g1 = 0.0f;
                            text_shaper_vmetrics(font, &a0, &d0, &g0);
                            text_shaper_vmetrics(mf_, &a1, &d1, &g1);
                            double fsz_ = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
                            text_shaper_base_shift = (float)((text_shaper_raw_ascent(mf_) - text_shaper_raw_ascent(font)) * fsz_);   /* (glyphs hang from the em box by the raw ascent) */
                        }
                    }
                    if ((box->s->fsa > 0.0f || box->s->fsa_from) && box->s->fsa_metric <= 1) text_shaper_chain_adjust(box->s->fsa_metric);
                    /* The white-space processed text the layout measured. */
                    const char *run_text = css_layout_box_text(ctx, i, css_layout_node_text(ctx, node));
                    /* The fragments its paragraph's layout placed, line by line
                     * (INLINE_LAYOUT_DESIGN.md), an ellipsis after one it cut. */
                    const LayoutTextFragList *tfl =
                        ctx->text_frags && i < ctx->text_frags_n ? &ctx->text_frags[i] : NULL;
                    /* (::first-line's background: the block whose first line it is, its declarations) */
                    float flbg[4] = { 0, 0, 0, 0 };
                    float fl_op = 1.0f;   /* (and its opacity) */
                    bool flbg_on = false;
                    for (int q = 0; tfl && q < tfl->n && !flbg_on; q++) {
                        if (!tfl->f[q].fl) continue;
                        int fb = ctx->tree.nodes[i].parent_idx;
                        while (fb >= 0 && ctx->boxes[fb].s->display == CSS_DISPLAY_INLINE) fb = ctx->tree.nodes[fb].parent_idx;
                        const CssDeclaration *const *fds = NULL;
                        int fn = fb >= 0 ? css_layout_pseudo_decls(ctx, fb, 4, &fds) : 0;
                        for (int d = 0; d < fn && fds; d++) {
                            if (!fds[d]->property || !fds[d]->value) continue;
                            if (!strcasecmp(fds[d]->property, "opacity")) {
                                char *oe = NULL;
                                double ov = strtod(fds[d]->value, &oe);
                                if (oe != fds[d]->value) { if (*oe == '%') ov /= 100.0; fl_op = (float)(ov < 0.0 ? 0.0 : ov > 1.0 ? 1.0 : ov); }
                                continue;
                            }
                            if (strcasecmp(fds[d]->property, "background-color") && strcasecmp(fds[d]->property, "background")) continue;
                            double rgba[4];
                            if (css_layout_parse_color_text(fds[d]->value, rgba)) for (int c = 0; c < 4; c++) flbg[c] = (float)rgba[c];
                        }
                        flbg_on = flbg[3] > 0.0f;
                        break;
                    }
                    if (tfl && tfl->n > 0) {
                        for (int q = 0; q < tfl->n; q++) {
                            const LayoutTextFrag *fr = &tfl->f[q];
                            text_shaper_set_spacing(box->s->letter_spacing + fr->jls, box->s->word_spacing, scale);
                            /* (text-autospace: the character before the fragment, here or in the text before) */
                            if (box->s->autospace)
                                text_shaper_set_autospace_prev(fr->start > 0 ? css_layout_cp_before(run_text, fr->start) : css_layout_text_prev_cp(ctx, i));
                            if (flbg_on && fr->fl && !vert_text) {
                                double adv_ = 0.0, ca_ = css_layout_content_area(ctx, i, &adv_);
                                double cy_ = box->y + fr->dy - (adv_ - fs) * 0.5 + floor((adv_ - ca_) / 2.0);   /* (as an inline box's background over the text) */
                                double fx0_ = round(box->x + fr->dx), fx1_ = round(box->x + fr->dx + fr->w);   /* (whole pixels: pieces side by side meet) */
                                display_list_add_rect(dl, (float)fx0_, (float)cy_, (float)(fx1_ - fx0_),
                                                      (float)ca_, flbg[0], flbg[1], flbg[2], flbg[3] * op * fl_op);
                            }
                            float fr_r = tr, fr_g = tg, fr_b = tb, fr_a = ta;
                            if (fr->fl) {   /* (on a ::first-line) */
                                fr_r = (float)(fr->fl_rgba >> 24) / 255.0f;
                                fr_g = (float)((fr->fl_rgba >> 16) & 255) / 255.0f;
                                fr_b = (float)((fr->fl_rgba >> 8) & 255) / 255.0f;
                                fr_a = (float)(fr->fl_rgba & 255) / 255.0f * op * fl_op;
                            }
                            /* (background-clip: text above it: that background's color through the glyphs, under them) */
                            for (int pa = clip_on || fr_a >= 0.999f ? -1 : ctx->tree.nodes[i].parent_idx; pa >= 0; pa = ctx->tree.nodes[pa].parent_idx) {   /* (opaque text: it covers all of it) */
                                const LayoutStyle *ps = ctx->boxes[pa].s;
                                if (ps->bg_clip != 3) continue;
                                /* (a one-color gradient over it: that color) */
                                float gs[4];
                                if (ps->bg_grad && !ps->background_image_url[0] && grad_solid(ps->bg_grad, gs) && gs[3] > 0.0f) {
                                    if (!text_shaper_shape_span(font, run_text, fr->start, fr->end, (float)(box->x + fr->dx), (float)(box->y + fr->dy + fr->ov), scale,
                                                                (fr->level & 1) != 0, gs[0], gs[1], gs[2], gs[3] * op, dl))
                                        return false;
                                    break;
                                }
                                if (ps->background_color_a > 0.0f &&
                                    !text_shaper_shape_span(font, run_text, fr->start, fr->end, (float)(box->x + fr->dx), (float)(box->y + fr->dy + fr->ov), scale,
                                                            (fr->level & 1) != 0, (float)ps->background_color_r, (float)ps->background_color_g,
                                                            (float)ps->background_color_b, (float)ps->background_color_a * op, dl))
                                    return false;
                                break;
                            }
                            bool hl_ok = true;
                            /* (text-shadow: beneath, the last first; blurred ones through a blur filter) */
                            for (int sk = (int)box->s->tsh_n - 1; sk >= 0 && !vert_text; sk--) {
                                float sc[4];
                                if (box->s->tsh_cur >> sk & 1) { sc[0] = (float)box->s->color_r; sc[1] = (float)box->s->color_g; sc[2] = (float)box->s->color_b; sc[3] = (float)box->s->color_a; }
                                else {
                                    uint32_t v = box->s->tsh_rgba[sk];
                                    sc[0] = (float)(v >> 24) / 255.0f; sc[1] = (float)((v >> 16) & 255) / 255.0f;
                                    sc[2] = (float)((v >> 8) & 255) / 255.0f; sc[3] = (float)(v & 255) / 255.0f;
                                }
                                sc[3] *= op;
                                if (sc[3] <= 0.0f) continue;
                                float sx = box->s->tsh_x[sk], sy = box->s->tsh_y[sk], sbl = box->s->tsh_b[sk];
                                int smi = -1;
                                DisplayMask sm;
                                if (sbl > 0.0f) {
                                    memset(&sm, 0, sizeof sm);
                                    sm.kind = 9;
                                    sm.image_handle = -1;
                                    float pad = sbl * 2.0f + 2.0f;
                                    sm.x = (float)(box->x + fr->dx) + sx - pad; sm.y = (float)(box->y + fr->dy + fr->ov) + sy - pad;
                                    sm.w = (float)fr->w + 2.0f * pad; sm.h = (float)fs * 1.5f + 2.0f * pad;
                                    sm.nstops = 1;
                                    sm.stop_pos[0] = 9.0f / 32.0f;
                                    sm.rx[0] = sbl / 2.0f;   /* (the radius is twice the deviation) */
                                    smi = dl_add_mask(dl, &sm);
                                    if (smi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, smi, &sm)) smi = -1;
                                }
                                text_shaper_shape_span(font, run_text, fr->start, fr->end, (float)(box->x + fr->dx) + sx,
                                                       (float)(box->y + fr->dy + fr->ov) + sy, scale, (fr->level & 1) != 0, sc[0], sc[1], sc[2], sc[3], dl);
                                if (smi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, smi, &sm);
                            }
                            int sh_from = dl->count;   /* (the fragment's own drawing from here: its shadows' decorations go before it) */
                            float deco_by = 0.0f;
                            int ul_a = 0, ul_b = 0;   /* (the under- and overlines drawn, for skip-ink) */
                            /* (text-decoration-skip-spaces: start end by default: not under
                             * the spaces a line starts or ends with) */
                            float dcx = (float)(box->x + fr->dx), dcw = (float)fr->w;
                            {
                                unsigned char sk = box->s->tds_set ? box->s->tds_bits : 3;
                                bool ws_kept = box->s->white_space == 2 || box->s->white_space == 3;   /* (spaces kept: pre, pre-wrap; else only the other separators) */

                                bool lfirst = q == 0 || fabs(tfl->f[q - 1].dy - fr->dy) > 0.5;
                                bool llast = q + 1 >= tfl->n || fabs(tfl->f[q + 1].dy - fr->dy) > 0.5;
                                char sb[256];
                                if ((sk & 1) && lfirst && fr->end > fr->start) {
                                    size_t a = fr->start;
                                    while (a < fr->end) { size_t l_ = dl_zs_len(run_text + a, fr->end - a, true); if (!l_) break; a += l_; }
                                    bool other_ = ws_kept;
                                    for (size_t z = fr->start; z < a && !other_; z++) other_ = (unsigned char)run_text[z] >= 0x80;
                                    if (!other_) a = fr->start;   /* (plain spaces only: the line edge's own, gone or not ours) */
                                    if (a > fr->start && a - fr->start < sizeof sb) {
                                        memcpy(sb, run_text + fr->start, a - fr->start);
                                        sb[a - fr->start] = 0;
                                        float sw = 0.0f, sh = 0.0f;
                                        text_shaper_measure(font, sb, &sw, &sh);
                                        sw *= scale;
                                        if (a >= fr->end) sw = dcw;
                                        dcx += sw; dcw -= sw;
                                    }
                                }
                                if ((sk & 2) && llast && fr->end > fr->start && dcw > 0.0f) {
                                    size_t e = fr->end;
                                    while (e > fr->start) {
                                        size_t b_ = e - 1;
                                        while (b_ > fr->start && ((unsigned char)run_text[b_] & 0xC0) == 0x80) b_--;
                                        if (dl_zs_len(run_text + b_, e - b_, true) != e - b_) break;
                                        e = b_;
                                    }
                                    bool other2_ = ws_kept;
                                    for (size_t z = e; z < fr->end && !other2_; z++) other2_ = (unsigned char)run_text[z] >= 0x80;
                                    if (!other2_) e = fr->end;
                                    if (e < fr->end && fr->end - e < sizeof sb) {
                                        memcpy(sb, run_text + e, fr->end - e);
                                        sb[fr->end - e] = 0;
                                        float sw = 0.0f, sh = 0.0f;
                                        text_shaper_measure(font, sb, &sw, &sh);
                                        dcw -= sw * scale;
                                    }
                                }
                                if (dcw < 0.0f) dcw = 0.0f;
                            }
                            {
                                float a0 = 0.8f, d0 = 0.2f, g0 = 0.0f;
                                text_shaper_vmetrics(font, &a0, &d0, &g0);
                                deco_by = (float)(box->y + fr->dy + fr->ov) + a0 * (float)fs;
                                ul_a = dl->count;
                                t_hls_n = 0;
                                if (g_hl_nseg && !vert_text) {
                                    bool okp_ = true;
                                    t_hl_probe = true;
                                    dl_highlight_frag(dl, ctx, i, node, font, run_text, fr->start, fr->end, (float)(box->x + fr->dx),
                                                      (float)(box->y + fr->dy + fr->ov), scale, (fr->level & 1) != 0, fr_r, fr_g, fr_b, fr_a, op, &okp_);
                                    t_hl_probe = false;
                                }
                                unsigned char sk_all = box->s->tds_set && (box->s->tds_bits & 4) && (box->s->white_space == 2 || box->s->white_space == 3);
                                size_t fn = fr->end - fr->start;
                                char *seg = sk_all && fn > 0 && fn < 4096 && memchr(run_text + fr->start, ' ', fn) ? (char *)malloc(fn + 1) : NULL;
                                if (seg) {
                                    /* (text-decoration-skip-spaces: all: under each run between the spaces) */
                                    size_t a = 0;
                                    while (a < fn) {
                                        while (a < fn && (run_text[fr->start + a] == ' ' || run_text[fr->start + a] == '\t')) a++;
                                        size_t b = a;
                                        while (b < fn && run_text[fr->start + b] != ' ' && run_text[fr->start + b] != '\t') b++;
                                        if (b > a) {
                                            float w0 = 0.0f, w1 = 0.0f, hh = 0.0f;
                                            memcpy(seg, run_text + fr->start, b);
                                            seg[a] = 0;
                                            if (a) text_shaper_measure(font, seg, &w0, &hh);
                                            memcpy(seg, run_text + fr->start, b);
                                            seg[b] = 0;
                                            text_shaper_measure(font, seg, &w1, &hh);
                                            dl_text_decorations(dl, ctx, i, q, tfl->n, font, fs, (float)(box->x + fr->dx) + w0 * scale,
                                                                (w1 - w0) * scale, deco_by, op, 0);
                                        }
                                        a = b;
                                    }
                                    free(seg);
                                } else {
                                    dl_text_decorations(dl, ctx, i, q, tfl->n, font, fs, dcx, dcw, deco_by, op, 0);
                                }
                                ul_b = dl->count;
                            }
                            if (box->s->autospace)
                                text_shaper_set_autospace_prev(fr->start > 0 ? css_layout_cp_before(run_text, fr->start) : css_layout_text_prev_cp(ctx, i));
                            float rj_dx = 0.0f;   /* (right to left, ending in a justified space: that room on the text's left) */
                            if ((fr->level & 1) && fr->end > fr->start && fr->end - fr->start < 1024 && run_text[fr->end - 1] == ' ' &&
                                box->s->letter_spacing == 0.0f && box->s->word_spacing == 0.0f && !fr->jls) {
                                char segb[1024];
                                size_t fn_ = fr->end - fr->start;
                                memcpy(segb, run_text + fr->start, fn_);
                                segb[fn_] = 0;
                                float mw_ = 0.0f, mh_ = 0.0f;
                                text_shaper_measure(font, segb, &mw_, &mh_);
                                float d_ = (float)fr->w - mw_ * scale;
                                if (d_ > 0.5f) rj_dx = d_;
                            }
                            if (dl_highlight_frag(dl, ctx, i, node, font, run_text, fr->start, fr->end, (float)(box->x + fr->dx) + rj_dx,
                                                  (float)(box->y + fr->dy + fr->ov), scale, (fr->level & 1) != 0, fr_r, fr_g, fr_b,
                                                  fr_a, op, &hl_ok)) {
                                if (!hl_ok) return false;
                            } else if (!text_shaper_shape_span(font, run_text, fr->start, fr->end, (float)(box->x + fr->dx) + rj_dx,
                                                        (float)(box->y + fr->dy + fr->ov), scale, (fr->level & 1) != 0, fr_r,
                                                        fr_g, fr_b, fr_a, dl))
                                return false;
                            /* (-webkit-text-stroke: the glyphs' outlines in its color, over their fill) */
                            if (box->s->tstroke_w > 0.0f && !vert_text) {
                                float sc_[4];
                                if (box->s->tstroke_cur) { sc_[0] = (float)box->s->color_r; sc_[1] = (float)box->s->color_g; sc_[2] = (float)box->s->color_b; sc_[3] = (float)box->s->color_a; }
                                else {
                                    uint32_t v = box->s->tstroke_rgba;
                                    sc_[0] = (float)(v >> 24) / 255.0f; sc_[1] = (float)((v >> 16) & 255) / 255.0f;
                                    sc_[2] = (float)((v >> 8) & 255) / 255.0f; sc_[3] = (float)(v & 255) / 255.0f;
                                }
                                sc_[3] *= op;
                                if (sc_[3] > 0.0f) {
                                    text_shaper_set_stroke(box->s->tstroke_w);
                                    text_shaper_shape_span(font, run_text, fr->start, fr->end, (float)(box->x + fr->dx) + rj_dx,
                                                           (float)(box->y + fr->dy + fr->ov), scale, (fr->level & 1) != 0, sc_[0], sc_[1], sc_[2], sc_[3], dl);
                                    text_shaper_set_stroke(0.0f);
                                }
                            }
                            if (t_caret_box == i && t_caret_at >= fr->start && t_caret_at + t_caret_len <= fr->end) {
                                /* (a block caret over a character: that character in the caret's text color) */
                                float px_ = (float)(box->x + fr->dx) + (t_caret_at > fr->start ? text_shaper_span_width(font, run_text, fr->start, t_caret_at, scale) : 0.0f);
                                text_shaper_shape_span(font, run_text, t_caret_at, t_caret_at + t_caret_len, px_, (float)(box->y + fr->dy + fr->ov), scale, false,
                                                       t_caret_col[0], t_caret_col[1], t_caret_col[2], t_caret_col[3], dl);
                                t_caret_box = -1;
                            }
                            /* (vertical-lr: the line's over side still to the right; what lies on its side mirrored across its em box's middle) */
                            float lr_mid = 0.0f;
                            if (vert_text && box->s->writing_mode == 2) {
                                float a1 = 0.8f, d1 = 0.2f, g1 = 0.0f;
                                text_shaper_vmetrics(font, &a1, &d1, &g1);
                                /* (about the middle of its line-height box: the content area layout placed, less the part of a pixel it sits off centre) */
                                double adv1 = 0.0, ca1 = css_layout_content_area(ctx, i, &adv1);
                                double off = fr->dy - (adv1 - ca1) * 0.5;
                                off -= floor(off + 0.5 - 1e-6);
                                float mid = (float)(box->y + fr->dy + ca1 * 0.5 - off);
                                lr_mid = mid;
                                for (int k = ul_b; k < dl->count; k++) {
                                    DisplayListCmd *c = &dl->cmds[k];
                                    if (c->type == DL_GLYPH) c->y = 2.0f * mid - c->y - c->h;   /* (upright ones too: centred as in vertical-rl) */
                                }
                            }
                            if (ul_b > ul_a && box->s->tdsi != 1 && (!vert_text || box->s->writing_mode >= 3)) dl_skip_ink(dl, ul_a, ul_b, ul_b, dl->count);   /* (sideways: glyphs and lines turned together) */
                            if (box->s->tsh_n > 0 || g_hl_nseg) t_si_dl = NULL;   /* (shadow copies move what is drawn; highlights paint their own) */
                            else if (box->s->tdsi != 1 && !vert_text) {
                                /* (the fragment before, its neighbour on the line: each one's glyphs cut the other's lines) */
                                int ge_ = dl->count;
                                float fx0_ = (float)(box->x + fr->dx), fx1_ = fx0_ + (float)fr->w;
                                bool touch_ = fabsf(t_si_by - deco_by) < 0.5f && (fabsf(t_si_end - fx0_) < 1.0f);   /* (on one line, end to start) */
                                if (t_si_dl == dl && touch_ && t_si_gb <= ul_a && t_si_gb <= dl->count) {
                                    t_si_cross = true;
                                    if (t_si_b > t_si_a) dl_skip_ink(dl, t_si_a, t_si_b, ul_b, ge_);
                                    /* (not the other way: a glyph before leaves the lines after it whole) */
                                    t_si_cross = false;
                                }
                                t_si_dl = dl; t_si_a = ul_a; t_si_b = ul_b; t_si_ga = ul_b > ul_a ? ul_b : ge_; t_si_gb = ge_;   /* (no lines: nothing known of its glyphs) */
                                t_si_end = fx1_; t_si_by = deco_by;
                            }
                            dl_text_decorations(dl, ctx, i, q, tfl->n, font, fs, dcx, dcw, deco_by, op, 1);
                            t_hls_n = 0;
                            /* (the shadows draw the decorations too: each line's copy, offset and in
                             * the shadow's color, under the text's own) */
                            if (box->s->tsh_n > 0 && !vert_text) {
                                int nr = 0;
                                #define HLBG_(k_) ({ bool h_ = false; for (int q_ = 0; q_ < t_hlbg_n && !h_; q_++) h_ = t_hlbg[q_] == (k_); h_; })
                                for (int k = sh_from; k < dl->count; k++) nr += dl->cmds[k].type == DL_RECT && !HLBG_(k);
                                int extra = nr * (int)box->s->tsh_n, n0 = dl->count - sh_from;
                                if (nr > 0 && display_list_reserve(dl, extra)) {
                                    memmove(&dl->cmds[sh_from + extra], &dl->cmds[sh_from], (size_t)n0 * sizeof(DisplayListCmd));
                                    int o = sh_from;
                                    for (int sk = (int)box->s->tsh_n - 1; sk >= 0; sk--) {
                                        float sc[4];
                                        if (box->s->tsh_cur >> sk & 1) { sc[0] = (float)box->s->color_r; sc[1] = (float)box->s->color_g; sc[2] = (float)box->s->color_b; sc[3] = (float)box->s->color_a; }
                                        else {
                                            uint32_t v = box->s->tsh_rgba[sk];
                                            sc[0] = (float)(v >> 24) / 255.0f; sc[1] = (float)((v >> 16) & 255) / 255.0f;
                                            sc[2] = (float)((v >> 8) & 255) / 255.0f; sc[3] = (float)(v & 255) / 255.0f;
                                        }
                                        for (int k = sh_from + extra; k < sh_from + extra + n0; k++) {
                                            if (dl->cmds[k].type != DL_RECT || HLBG_(k - extra)) continue;
                                            DisplayListCmd c2 = dl->cmds[k];
                                            c2.x += box->s->tsh_x[sk];
                                            c2.y += box->s->tsh_y[sk];
                                            c2.r = sc[0]; c2.g = sc[1]; c2.b = sc[2]; c2.a = sc[3] * op;
                                            dl->cmds[o++] = c2;
                                        }
                                    }
                                    dl->count += extra;
                                }
                                #undef HLBG_
                            }
                            t_hlbg_n = 0;
                            /* (a line broken at a soft hyphen: the hyphenate-character at its end) */
                            bool shy_brk = false;
                            float shy_adv = 0.0f;   /* (the hyphen's advance: an ellipsis goes after it) */
                            if (fr->end >= 2 && (unsigned char)run_text[fr->end - 2] == 0xC2 && (unsigned char)run_text[fr->end - 1] == 0xAD) {
                                if (fr->ellipsis && fr->ellipsis != 2) shy_brk = true;   /* (cut there for an ellipsis) */
                                else if (q + 1 < tfl->n) shy_brk = fabs(tfl->f[q + 1].dy - fr->dy) > 0.5;
                                else {
                                    /* (it ends its text: the text after it in the paragraph, on a later line) */
                                    int j = i;
                                    bool oof_ = false;   /* (an out-of-flow box: past it, not into it) */
                                    for (int st = 0; st < 64 && j >= 0; st++) {
                                        int nx = st && !oof_ ? ctx->tree.nodes[j].first_child_idx : -1;
                                        while (nx < 0 && j >= 0) {
                                            bool jo = ctx->boxes[j].s->float_side != 0 || ctx->boxes[j].s->position == CSS_POSITION_ABSOLUTE || ctx->boxes[j].s->position == CSS_POSITION_FIXED;
                                            if (j != i && !(jo && oof_) && ctx->boxes[j].s->display != CSS_DISPLAY_INLINE && ctx->tree.nodes[j].first_child_idx >= 0) { j = -1; break; }
                                            oof_ = false;
                                            nx = ctx->tree.nodes[j].next_sibling_idx;
                                            if (nx < 0) j = ctx->tree.nodes[j].parent_idx;
                                        }
                                        if (j < 0 || nx < 0) break;
                                        j = nx;
                                        oof_ = ctx->boxes[j].s->float_side != 0 || ctx->boxes[j].s->position == CSS_POSITION_ABSOLUTE || ctx->boxes[j].s->position == CSS_POSITION_FIXED;
                                        if (oof_) continue;
                                        if (ctx->boxes[j].s->display != CSS_DISPLAY_INLINE && ctx->tree.nodes[j].first_child_idx >= 0) break;
                                        const LayoutTextFragList *nf = j < ctx->text_frags_n ? &ctx->text_frags[j] : NULL;
                                        if (nf && nf->n > 0 && nf->f[0].end > nf->f[0].start) {
                                            shy_brk = ctx->boxes[j].y + nf->f[0].dy > box->y + fr->dy + 0.5;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (shy_brk) {
                                const char *hc = box->s->hyph_char ? box->s->hyph_char : (text_shaper_has_glyph(font, 0x2010) ? "\xE2\x80\x90" : "-");
                                size_t hl = strlen(hc);
                                if (hl && fr->ellipsis) { float hw_ = 0.0f, hh_ = 0.0f; text_shaper_measure(font, hc, &hw_, &hh_); shy_adv = hw_ * scale; }
                                /* (its shadows beneath it, as the text's) */
                                for (int sk = (int)box->s->tsh_n - 1; hl && sk >= 0 && !vert_text; sk--) {
                                    float sc[4];
                                    if (box->s->tsh_cur >> sk & 1) { sc[0] = (float)box->s->color_r; sc[1] = (float)box->s->color_g; sc[2] = (float)box->s->color_b; sc[3] = (float)box->s->color_a; }
                                    else {
                                        uint32_t v = box->s->tsh_rgba[sk];
                                        sc[0] = (float)(v >> 24) / 255.0f; sc[1] = (float)((v >> 16) & 255) / 255.0f;
                                        sc[2] = (float)((v >> 8) & 255) / 255.0f; sc[3] = (float)(v & 255) / 255.0f;
                                    }
                                    sc[3] *= op;
                                    if (sc[3] <= 0.0f) continue;
                                    float sx = box->s->tsh_x[sk], sy = box->s->tsh_y[sk], sbl = box->s->tsh_b[sk];
                                    float hw = 0.0f, hh = 0.0f;
                                    text_shaper_measure(font, hc, &hw, &hh);
                                    int smi = -1;
                                    DisplayMask sm;
                                    if (sbl > 0.0f) {
                                        memset(&sm, 0, sizeof sm);
                                        sm.kind = 9;
                                        sm.image_handle = -1;
                                        float pad = sbl * 2.0f + 2.0f;
                                        sm.x = (float)(box->x + fr->dx + fr->w) + sx - pad; sm.y = (float)(box->y + fr->dy + fr->ov) + sy - pad;
                                        sm.w = hw * scale + 2.0f * pad; sm.h = (float)fs * 1.5f + 2.0f * pad;
                                        sm.nstops = 1;
                                        sm.stop_pos[0] = 9.0f / 32.0f;
                                        sm.rx[0] = sbl / 2.0f;
                                        smi = dl_add_mask(dl, &sm);
                                        if (smi >= 0 && !dl_add_mask_cmd(dl, DL_MASK_BEGIN, smi, &sm)) smi = -1;
                                    }
                                    text_shaper_shape_span(font, hc, 0, hl, (float)(box->x + fr->dx + fr->w) + sx, (float)(box->y + fr->dy + fr->ov) + sy, scale,
                                                           false, sc[0], sc[1], sc[2], sc[3], dl);
                                    if (smi >= 0) dl_add_mask_cmd(dl, DL_MASK_END, smi, &sm);
                                }
                                /* (right to left: at the word's left, its own end, shaped that way) */
                                bool hrtl_ = (fr->level & 1) != 0;
                                float hx_ = (float)(box->x + fr->dx + fr->w);
                                if (hrtl_ && hl) { float hw_ = 0.0f, hh_ = 0.0f; text_shaper_measure(font, hc, &hw_, &hh_); hx_ = (float)(box->x + fr->dx) - hw_ * scale; }
                                if (hl && !text_shaper_shape_span(font, hc, 0, hl, hx_, (float)(box->y + fr->dy + fr->ov), scale,
                                                                  hrtl_, fr_r, fr_g, fr_b, fr_a, dl))
                                    return false;
                            }
                            if (box->s->te_mark[0]) {
                                int em0 = dl->count;
                                t_te_clip = NULL;
                                for (int p = i; p >= 0 && !t_te_clip; p = ctx->tree.nodes[p].parent_idx) {
                                    const LayoutStyle *ps_ = ctx->boxes[p].s;
                                    if (ps_->bg_clip == 3 && ps_->background_color_a > 0.0f && !ps_->bg_grad && !ps_->background_image_url[0]) t_te_clip = ps_;
                                    if (ps_->display != CSS_DISPLAY_INLINE) break;
                                }
                                dl_emphasis_marks(dl, font, box, run_text, fr->start, fr->end, (float)(box->x + fr->dx),
                                                  (float)(box->y + fr->dy + fr->ov), scale, op, dl_emph_ruby(ctx, i), css_layout_te_under(ctx, i));
                                /* (emphasis marks stay upright in vertical text) */
                                for (int k = em0; k < dl->count; k++) {
                                    if (dl->cmds[k].type != DL_GLYPH) continue;
                                    dl->cmds[k].u.glyph.vo_r = 0;
                                    if (vert_text && box->s->writing_mode == 2) dl->cmds[k].y = 2.0f * lr_mid - dl->cmds[k].y - dl->cmds[k].h;
                                }
                            }
                            if (fr->ellipsis) {
                                /* (in the block's font, color and size, on the text's baseline) */
                                int eb = i;
                                for (int p = ctx->tree.nodes[i].parent_idx; p >= 0; p = ctx->tree.nodes[p].parent_idx)
                                    if (ctx->boxes[p].s->display != CSS_DISPLAY_INLINE) {
                                        /* (the block hidden: its ellipsis too) */
                                        if (ctx->boxes[p].s->visibility == CSS_VISIBILITY_HIDDEN) eb = -1;
                                        break;
                                    }
                                if (eb < 0) continue;
                                for (int p = ctx->tree.nodes[i].parent_idx; p >= 0; p = ctx->tree.nodes[p].parent_idx) {
                                    eb = p;
                                    if (ctx->boxes[p].s->display != CSS_DISPLAY_INLINE) break;
                                }
                                const LayoutStyle *es = ctx->boxes[eb].s;
                                if (eb != i && es) {
                                    int eslot = ctx->boxes[eb].font_slot >= 0 ? ctx->boxes[eb].font_slot : display_list_resolve_font_slot(es->font_family, es->font_weight, es->font_italic ? 1 : 0);
                                    TextShaper *ef = display_list_get_font(eslot);
                                    if (!ef) ef = default_font;
                                    double efs = es->font_size > 0.0 ? es->font_size : 16.0;
                                    float a0 = 0.8f, d0 = 0.2f, g0 = 0.0f, a1 = 0.8f, d1 = 0.2f, g1 = 0.0f;
                                    text_shaper_vmetrics(font, &a0, &d0, &g0);
                                    text_shaper_vmetrics(ef, &a1, &d1, &g1);
                                    /* (on the block's baseline for the line) */
                                    /* (as the block's own text there: its font's paint offset, as layout gives text
                                     * of a font far from one em (LayoutTextFrag.ov), not the fragment's) */
                                    double eov = css_layout_text_y_far(a1 + d1) && fabsf(a1 - text_shaper_raw_ascent(ef)) <= 1e-4f
                                                 ? efs * (1.0 - (double)(a1 + d1)) * 0.5 : 0.0;
                                    float ey = fr->ell_abs ? (float)(box->y + fr->ell_top + eov) : (float)(box->y + fr->dy + fr->ov + (double)a0 * fs - (double)a1 * efs + (double)fr->ell_by);
                                    text_shaper_set_spacing(es->letter_spacing, es->word_spacing, (float)(efs / 16.0));
                                    display_list_set_font_chain(es->font_family, es->font_weight, es->font_italic ? 1 : 0);
                                    const char *etx = fr->ellipsis >= 2 ? css_layout_line_ellipsis(ctx, i) : css_layout_block_ellipsis(ctx, i);
                                    /* (right to left: before the text's left edge) */
                                    float ex = (float)(box->x + fr->dx + fr->w) + fr->ell_dx + shy_adv;
                                    if (etx[0] && fr->ellipsis != 2 && (fr->ell_dir ? fr->ell_dir == 1 : es->direction == 1)) {   /* (the block's end: its direction, whatever the text's) */
                                        float ew = 0.0f, eh = 0.0f;
                                        text_shaper_measure(ef, etx, &ew, &eh);
                                        ex = (float)(box->x + fr->dx) - ew * (float)(efs / 16.0);
                                    }
                                    /* (too wide for what is left of the line, text-overflow: ellipsis on the clipping block: itself cut with one) */
                                    char ecut[512];
                                    if (etx[0] && fr->ellipsis == 1 && es->text_overflow_ellipsis && !es->to_str && es->overflow != 0 && es->direction != 1 && strlen(etx) < sizeof ecut - 4) {
                                        const LayoutBox *ebx = &ctx->boxes[eb];
                                        float right = (float)(ebx->x + ebx->width - ebx->s->border_right - ebx->padding_right);
                                        float k = (float)(efs / 16.0), ew = 0.0f, eh = 0.0f;
                                        text_shaper_measure(ef, etx, &ew, &eh);
                                        if (ex + ew * k > right + 0.5f) {
                                            size_t n = strlen(etx);
                                            while (n > 0) {
                                                n--;
                                                while (n > 0 && ((unsigned char)etx[n] & 0xC0) == 0x80) n--;
                                                memcpy(ecut, etx, n);
                                                memcpy(ecut + n, "\xE2\x80\xA6", 4);
                                                text_shaper_measure(ef, ecut, &ew, &eh);
                                                if (ex + ew * k <= right + 0.5f) break;
                                            }
                                            if (n == 0) memcpy(ecut, "\xE2\x80\xA6", 4);
                                            etx = ecut;
                                        }
                                    }
                                    /* (the block's own text on its ::first-line: that line's color) */
                                    bool efl = (fr->fl && ctx->tree.nodes[i].parent_idx == eb) || clip_on;
                                    bool okp = !etx[0] || dl_ellipsis_span(ef, etx, ex, ey, (float)(efs / 16.0),
                                                                     fr->ellipsis == 1 ? -1 : fr->ellipsis != 2 && es->direction == 1, efl ? fr_r : (float)es->color_r, efl ? fr_g : (float)es->color_g,
                                                                     efl ? fr_b : (float)es->color_b, efl ? fr_a : (float)es->color_a * op, dl);
                                    text_shaper_set_spacing(box->s->letter_spacing, box->s->word_spacing, scale);
                                    display_list_set_font_chain(box->s->font_family, box->s->font_weight, box->s->font_italic ? 1 : 0);
                                    if (!okp) return false;
                                    continue;
                                }
                            }
                            float ex0 = (float)(box->x + fr->dx + fr->w);
                            if (fr->ellipsis && fr->ellipsis != 2 && (box->s->direction == 1 || (fr->level & 1))) {
                                float ew = 0.0f, eh = 0.0f;
                                text_shaper_measure(font, "\xE2\x80\xA6", &ew, &eh);
                                ex0 = (float)(box->x + fr->dx) - ew * scale;
                            }
                            if (fr->ellipsis &&
                                !text_shaper_shape_span(font, "\xE2\x80\xA6", 0, 3, ex0,
                                                        (float)(box->y + fr->dy + fr->ov), scale, false, tr, tg, tb, ta, dl))
                                return false;
                        }
                    } else {
                        /* CSS strut model: center the em box in the line box;
                         * the shaper adds the em ascent on top of this y. */
                        float nlh = text_shaper_normal_line_height(font, (float)fs);
                        if (!(nlh > 0.5f * fs && nlh <= 3.0f * fs + 0.01f)) nlh = (float)(fs * 1.5);
                        double lh = box->s->line_height > 0.0 ? box->s->line_height : nlh;
                        double half_leading = (lh - fs) * 0.5;
                        {
                            /* (its baseline where a line's is: the ascent and descent whole pixels, the leading split
                             * around them, the ascent side its floor -- a list marker on its item's text's baseline) */
                            float a_ = 0.8f, d_ = 0.2f, g_ = 0.0f;
                            if (!vert_text && text_shaper_vmetrics(font, &a_, &d_, &g_) && css_layout_text_y_far(a_ + d_) &&
                                fabsf(a_ - text_shaper_raw_ascent(font)) <= 1e-4f && fabsf(text_shaper_get_size_adjust(font) - 1.0f) <= 1e-4f) {
                                double ra = round(a_ * fs), rd = round(d_ * fs);
                                half_leading = ra + floor((lh - ra - rd) / 2.0) - (double)text_shaper_raw_ascent(font) * fs;
                            }
                        }
                        if (!text_shaper_shape_to_display_list_scaled(font,
                                                           run_text,
                                                           (float)box->x,
                                                           (float)(box->y + half_leading),
                                                           scale,
                                                           tr, tg, tb, ta,
                                                           dl)) {
                            return false;
                        }
                    }
                    text_shaper_set_spacing(0.0f, 0.0f, 1.0f);
                    text_shaper_set_upright(0);
                    text_shaper_set_autospace(0);
                    if (!(tfl && tfl->n > 0))
                        emit_text_decorations(dl, from_cmd, fs, box->s->text_decoration, tr, tg, tb, ta);
                    text_shaper_set_features(NULL, 0);
                    if (box->s->font_palette) text_shaper_set_palette(0, 0, NULL, NULL, 0);
                    text_shaper_set_chain(NULL, 0);
                    if (vert_text) {
                        box->x = box_x0;
                        box->y = box_y0;
                        bool rl = box->s->writing_mode == 1 || box->s->writing_mode == 3;
                        /* (sideways-lr: lines run up its block container, mirrored there) */
                        double up0 = 0.0, up1 = 0.0;
                        bool up = box->s->writing_mode == 4;
                        if (up) {
                            int cbk = ctx->tree.nodes[i].parent_idx;
                            while (cbk >= 0 && ctx->boxes[cbk].s->display == CSS_DISPLAY_INLINE) cbk = ctx->tree.nodes[cbk].parent_idx;
                            if (cbk < 0 || ctx->boxes[cbk].s->writing_mode != 4) up = false;
                            else {
                                const LayoutBox *cbb = &ctx->boxes[cbk];
                                up0 = cbb->y + cbb->s->border_top + cbb->padding_top;
                                up1 = cbb->y + cbb->height - cbb->s->border_bottom - cbb->padding_bottom;
                            }
                        }
                        /* (which glyphs lie on their side: all in sideways modes, R ones in mixed, none upright) */
                        int wm_ = box->s->writing_mode, to_ = box->s->text_orient;
                        for (int k = from_cmd; k < dl->count; k++) {
                            DisplayListCmd *cmd = &dl->cmds[k];
                            float gx = cmd->x, gy = cmd->y, gw = cmd->w, gh = cmd->h;
                            if (cmd->type == DL_GLYPH) {
                                bool side = wm_ >= 3 || (to_ == 2) || (to_ == 0 && cmd->u.glyph.vo_r) || cmd->u.glyph.vo_r == 2;
                                if (side) {
                                    float sx = rl ? (float)(box->x + box->width) - (gy + gh) : (float)box->x + gy;
                                    float sy = (float)box->y + gx;
                                    if (up) sy = (float)(up0 + up1) - sy - gw;
                                    cmd->x = sx; cmd->y = sy; cmd->w = gh; cmd->h = gw;
                                    cmd->u.glyph.rot = wm_ == 4 ? 2 : 1;
                                    continue;
                                }
                            }
                            /* (the line's block offset across the box; its inline offset down it) */
                            float cx = rl ? (float)(box->x + box->width) - (gy + gh) : (float)box->x + gy;
                            float cy = (float)box->y + gx;
                            if (up) cy = (float)(up0 + up1) - cy - gw;
                            if (cmd->type == DL_GLYPH || cmd->type == DL_IMAGE) {
                                /* (upright in the turned cell, at its centre) */
                                /* (on whole pixels, as the boxes around it are painted) */
                                cmd->x = floorf(cx + (gh - gw) * 0.5f + 0.01f);
                                cmd->y = floorf(cy + (gw - gh) * 0.5f + 0.01f);
                            } else {
                                cmd->x = cx;
                                cmd->y = cy;
                                cmd->w = gh;
                                cmd->h = gw;
                            }
                            if (cmd->type == DL_BORDER) { cmd->u.border.x = cmd->x; cmd->u.border.y = cmd->y; }
                        }
                        /* (text-shadow, its offsets physical: copies of the turned glyphs
                         * put beneath them, the last shadow first; unblurred) */
                        int ng = 0;
                        for (int k = from_cmd; k < dl->count; k++) ng += dl->cmds[k].type == DL_GLYPH;
                        int extra = ng * (int)box->s->tsh_n, n0 = dl->count - from_cmd;
                        if (extra > 0 && display_list_reserve(dl, extra)) {
                            memmove(&dl->cmds[from_cmd + extra], &dl->cmds[from_cmd], (size_t)n0 * sizeof(DisplayListCmd));
                            int o = from_cmd;
                            for (int sk = (int)box->s->tsh_n - 1; sk >= 0; sk--) {
                                float sc[4];
                                if (box->s->tsh_cur >> sk & 1) { sc[0] = (float)box->s->color_r; sc[1] = (float)box->s->color_g; sc[2] = (float)box->s->color_b; sc[3] = (float)box->s->color_a; }
                                else {
                                    uint32_t v = box->s->tsh_rgba[sk];
                                    sc[0] = (float)(v >> 24) / 255.0f; sc[1] = (float)((v >> 16) & 255) / 255.0f;
                                    sc[2] = (float)((v >> 8) & 255) / 255.0f; sc[3] = (float)(v & 255) / 255.0f;
                                }
                                for (int k = from_cmd + extra; k < from_cmd + extra + n0; k++) {
                                    if (dl->cmds[k].type != DL_GLYPH) continue;
                                    DisplayListCmd c = dl->cmds[k];
                                    c.x += box->s->tsh_x[sk];
                                    c.y += box->s->tsh_y[sk];
                                    c.r = sc[0]; c.g = sc[1]; c.b = sc[2]; c.a = sc[3] * op;
                                    dl->cmds[o++] = c;
                                }
                            }
                            dl->count += extra;
                        }
                    }
                    /* (italic or oblique of a face that is neither, upright in vertical text: its glyphs sheared down the column, a run per column) */
                    if ((box->s->font_italic || box->s->font_is_oblique) && font && !text_shaper_is_italic(font) && vert_text && box->s->text_orient == 1) {
                        double deg = box->s->font_is_oblique ? box->s->font_oblique_deg : 14.0, t = tan(deg * M_PI / 180.0);
                        for (int k = from_cmd; fabs(t) > 1e-6 && k < dl->count;) {
                            if (dl->cmds[k].type != DL_GLYPH) { k++; continue; }
                            double mid = dl->cmds[k].x + dl->cmds[k].w * 0.5;
                            int e = k + 1;
                            while (e < dl->count && dl->cmds[e].type == DL_GLYPH && fabs(dl->cmds[e].x + dl->cmds[e].w * 0.5 - mid) < 1.0) e++;
                            if (!display_list_reserve(dl, 2)) break;
                            double sk[6] = { 1, t, 0, 1, 0, -t * mid };   /* (y + t (x - mid)) */
                            float m[6];
                            m[0] = (float)(cur_xf[0] * sk[0] + cur_xf[2] * sk[1]); m[1] = (float)(cur_xf[1] * sk[0] + cur_xf[3] * sk[1]);
                            m[2] = (float)(cur_xf[0] * sk[2] + cur_xf[2] * sk[3]); m[3] = (float)(cur_xf[1] * sk[2] + cur_xf[3] * sk[3]);
                            m[4] = (float)(cur_xf[0] * sk[4] + cur_xf[2] * sk[5] + cur_xf[4]); m[5] = (float)(cur_xf[1] * sk[4] + cur_xf[3] * sk[5] + cur_xf[5]);
                            memmove(&dl->cmds[e + 2], &dl->cmds[e], (size_t)(dl->count - e) * sizeof(DisplayListCmd));
                            memmove(&dl->cmds[k + 1], &dl->cmds[k], (size_t)(e - k) * sizeof(DisplayListCmd));
                            DisplayListCmd *x0 = &dl->cmds[k], *x1 = &dl->cmds[e + 1];
                            memset(x0, 0, sizeof *x0); x0->type = DL_XFORM; memcpy(x0->u.xf, m, sizeof m);
                            memset(x1, 0, sizeof *x1); x1->type = DL_XFORM; memcpy(x1->u.xf, cur_xf, sizeof cur_xf);
                            dl->count += 2;
                            k = e + 2;
                        }
                    }
                    /* (italic or oblique of a face that is neither, horizontal: its glyphs sheared about each line's baseline) */
                    if (box->s->font_italic && !box->s->font_is_oblique && !box->s->fsyn_obl_only && !box->s->fsyn_nostyle && font && !text_shaper_is_italic(font) && !text_shaper_is_variable(font) && !vert_text && !font_registry_shaper_slanted(font) && tfl && tfl->n > 0) {
                        double deg = box->s->font_is_oblique ? box->s->font_oblique_deg : 14.0, t = tan(deg * M_PI / 180.0);
                        float a0 = 0.8f, d0 = 0.2f, g0 = 0.0f;
                        text_shaper_vmetrics(font, &a0, &d0, &g0);
                        double fs_ = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
                        for (int k = from_cmd; fabs(t) > 1e-6 && k < dl->count;) {
                            if (dl->cmds[k].type != DL_GLYPH) { k++; continue; }
                            /* (its line: the fragment whose rows hold the glyph's middle) */
                            double gm = dl->cmds[k].y + dl->cmds[k].h * 0.5, by = -1e30;
                            double bd_ = 1e30;
                            for (int q = 0; q < tfl->n; q++) {
                                double fy = box->y + tfl->f[q].dy, dd = fabs(gm - (fy + 0.5 * fs_));
                                if (dd < bd_ && dd < 1.5 * fs_) { bd_ = dd; by = fy + a0 * fs_; }   /* (the nearest line) */
                            }
                            if (by < -1e29) { k++; continue; }
                            int e = k + 1;
                            while (e < dl->count && dl->cmds[e].type == DL_GLYPH && fabs(dl->cmds[e].y + dl->cmds[e].h * 0.5 - gm) < fs_ * 0.75) e++;
                            if (!display_list_reserve(dl, 2)) break;
                            double sk[6] = { 1, 0, -t, 1, t * by, 0 };   /* (x - t (y - baseline)) */
                            float m[6];
                            m[0] = (float)(cur_xf[0] * sk[0] + cur_xf[2] * sk[1]); m[1] = (float)(cur_xf[1] * sk[0] + cur_xf[3] * sk[1]);
                            m[2] = (float)(cur_xf[0] * sk[2] + cur_xf[2] * sk[3]); m[3] = (float)(cur_xf[1] * sk[2] + cur_xf[3] * sk[3]);
                            m[4] = (float)(cur_xf[0] * sk[4] + cur_xf[2] * sk[5] + cur_xf[4]); m[5] = (float)(cur_xf[1] * sk[4] + cur_xf[3] * sk[5] + cur_xf[5]);
                            memmove(&dl->cmds[e + 2], &dl->cmds[e], (size_t)(dl->count - e) * sizeof(DisplayListCmd));
                            memmove(&dl->cmds[k + 1], &dl->cmds[k], (size_t)(e - k) * sizeof(DisplayListCmd));
                            DisplayListCmd *x0 = &dl->cmds[k], *x1 = &dl->cmds[e + 1];
                            memset(x0, 0, sizeof *x0); x0->type = DL_XFORM; memcpy(x0->u.xf, m, sizeof m);
                            memset(x1, 0, sizeof *x1); x1->type = DL_XFORM; memcpy(x1->u.xf, cur_xf, sizeof cur_xf);
                            dl->count += 2;
                            k = e + 2;
                        }
                    }
                    if (ct_mark && t_ctm_n < 256 && dl->count > from_cmd) { t_ctm_s[t_ctm_n] = from_cmd; t_ctm_e[t_ctm_n] = dl->count; t_ctm_o[t_ctm_n] = ct_owner; t_ctm_n++; }
                }
            }
        }

        /* display:list-item marker (bullet / ordinal) in the gutter to the
         * left of the item's first line. */
        /* (list-style-image: the image, when it has loaded, outside to the
         * left of the first line) */
        bool image_marker = false;
        extern const char *css_layout_marker_content_image(const LayoutContext *ctx, int idx);
        const char *mci_ = g_image_cache && node && node->type == HTML_NODE_ELEMENT && CSS_IS_LI(box->s) && !box->s->list_inside ? css_layout_marker_content_image(ctx, i) : NULL;   /* (its ::marker's content an image) */
        if (g_image_cache && node && node->type == HTML_NODE_ELEMENT && CSS_IS_LI(box->s) &&
            (mci_ || (box->s->list_image && box->s->list_image[0] && !css_layout_marker_none(ctx, i) &&
            !css_layout_marker_has_content(ctx, i)))) {   /* (a ::marker's own content wins over the image) */
            int iw = 0, ih = 0;
            const char *lurl = mci_ ? mci_ : box->s->list_image;
            char gkey[320];
            int em = (int)lround(box->s->font_size > 0.0 ? box->s->font_size : 16.0);
            if (!strncmp(lurl, "cyber-lgrad:", 12)) {
                /* (a gradient: an em square of it) */
                iw = ih = em;
                if (!grad_image_key(lurl + 12, iw, ih, gkey, sizeof gkey)) iw = ih = 0;
                lurl = gkey;
            } else if (image_cache_natural_size(g_image_cache, lurl, &iw, &ih) && iw > 0 && ih > 0) {
                /* (no natural size of its own: an em square) */
                unsigned dims = 0;
                float ratio = 0.0f;
                if (image_cache_intrinsic(g_image_cache, lurl, &dims, &ratio) && !(dims & 3)) iw = ih = em;
            }
            if (iw > 0 && ih > 0) {
                int handle = image_cache_request(g_image_cache, lurl, iw, ih);
                if (handle >= 0) {
                    double mb = css_layout_marker_baseline(ctx, i);   /* (its bottom on the baseline) */
                    emit_image(dl, (float)(box->s->direction == 1 ? box->x + box->width + (mci_ ? 0.0 : 7.0) : box->x + box->marker_dx - iw - (mci_ ? 0.0 : 7.0)), (float)(mb - ih), (float)iw, (float)ih, handle);
                    image_marker = true;
                }
            }
        }
        /* (a block or underscore caret in a focused, empty editing host: at its content start) */
        if (node && node->type == HTML_NODE_ELEMENT && box->s->caret_shape >= 2 && node->store_id &&
            (dom_element_state(node->store_id) & DOM_ST_FOCUS) && ctx->tree.nodes[i].first_child_idx < 0) {
            const char *ce = node_attribute_value(node, "contenteditable");
            if (ce && strcasecmp(ce, "false")) {
                double rgba[4] = { box->s->color_r, box->s->color_g, box->s->color_b, box->s->color_a };
                if (box->s->caret_color) css_layout_parse_color_text(box->s->caret_color, rgba);
                double fs = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
                TextShaper *cf = display_list_get_font(box->font_slot >= 0 ? box->font_slot : 0);
                float za = cf ? text_shaper_zero_advance(cf) : -1.0f;
                double cw = (za > 0.0f ? za : 0.5) * fs;
                double cx = box->x + box->s->border_left + box->padding_left, cy = box->y + box->s->border_top + box->padding_top;
                double ch = box->content_height > 0.0 ? box->content_height : fs;
                if (box->s->direction == 1) cx += box->content_width - cw;
                if (box->s->caret_shape == 3) { double t = fs * 0.1 < 1.0 ? 1.0 : fs * 0.1; cy += ch - t; ch = t; }
                display_list_add_rect(dl, (float)cx, (float)cy, (float)cw, (float)ch, (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] * op);
            }
        }
        /* (with text: the caret at its start, over the first character) */
        if (node && node->type == HTML_NODE_ELEMENT && box->s->caret_shape == 2 && box->s->writing_mode == 0 && box->s->direction == 0 && node->store_id &&
            ctx->tree.nodes[i].first_child_idx >= 0 && ((dom_element_state(node->store_id) & DOM_ST_FOCUS) || dl_caret_child(ctx, i))) {
            const char *ce = node_attribute_value(node, "contenteditable");
            int tc = ctx->tree.nodes[i].first_child_idx;
            /* (where the selection put it: a text child and an offset in it) */
            size_t cb_at = (size_t)-1;
            for (int c = ctx->tree.nodes[i].first_child_idx; c >= 0 && cb_at == (size_t)-1; c = ctx->tree.nodes[c].next_sibling_idx) {
                const HtmlNode *cn = css_layout_box_node(ctx, c);
                uint32_t o16;
                if (cn && cn->type == HTML_NODE_TEXT && cn->store_id && dl_caret_in(cn->store_id, &o16)) {
                    const char *raw = css_layout_node_text(ctx, (HtmlNode *)cn), *pt = css_layout_box_text(ctx, c, raw);
                    if (raw && pt) { tc = c; cb_at = dl_hl_painted_at(raw, pt, o16); dlp_dyn("caret"); }
                }
            }
            const HtmlNode *tn = css_layout_box_node(ctx, tc);
            if (ce && strcasecmp(ce, "false") && tn && tn->type == HTML_NODE_TEXT && ctx->text_frags && tc < ctx->text_frags_n &&
                ctx->text_frags[tc].n > 0) {
                const LayoutBox *tb = &ctx->boxes[tc];
                const LayoutTextFrag *fr = &ctx->text_frags[tc].f[0];
                const char *tx = css_layout_box_text(ctx, tc, css_layout_node_text(ctx, (HtmlNode *)tn));
                size_t at = fr->start;
                bool eol = false;
                if (tx && cb_at != (size_t)-1) {
                    /* (its fragment: the one it starts in, else the one it ends) */
                    const LayoutTextFragList *tl = &ctx->text_frags[tc];
                    int fq = -1;
                    for (int q = 0; q < tl->n && fq < 0; q++) if (cb_at >= tl->f[q].start && cb_at < tl->f[q].end) fq = q;
                    for (int q = tl->n - 1; q >= 0 && fq < 0; q--) if (cb_at == tl->f[q].end) { fq = q; eol = true; }
                    if (fq >= 0) { fr = &tl->f[fq]; at = cb_at; }
                }
                if (tx && (at < strlen(tx) || eol)) {
                    const unsigned char *p = (const unsigned char *)tx + at;
                    uint32_t cp = eol ? 0 : p[0];
                    if (cp >= 0xF0) cp = ((cp & 7) << 18) | ((p[1] & 63) << 12) | ((p[2] & 63) << 6) | (p[3] & 63);
                    else if (cp >= 0xE0) cp = ((cp & 15) << 12) | ((p[1] & 63) << 6) | (p[2] & 63);
                    else if (cp >= 0xC0) cp = ((cp & 31) << 6) | (p[1] & 63);
                    double rgba[4] = { box->s->color_r, box->s->color_g, box->s->color_b, box->s->color_a };
                    /* (two colors: the caret's, then that of the character under it) */
                    double tcol[4] = { -1.0, 0, 0, 0 };
                    if (box->s->caret_color) {
                        char c1[96], c2[96];
                        const char *cc = box->s->caret_color, *sp = NULL;
                        int d_ = 0;
                        for (const char *q = cc; *q && !sp; q++) {
                            if (*q == '(') d_++;
                            else if (*q == ')') d_--;
                            else if (*q == ' ' && d_ == 0) sp = q;
                        }
                        if (sp && (size_t)(sp - cc) < sizeof c1 && strlen(sp + 1) < sizeof c2) {
                            memcpy(c1, cc, (size_t)(sp - cc)); c1[sp - cc] = 0;
                            snprintf(c2, sizeof c2, "%s", sp + 1);
                            if (strcasecmp(c1, "auto")) css_layout_parse_color_text(c1, rgba);
                            if (strcasecmp(c2, "auto") && !css_layout_parse_color_text(c2, tcol)) tcol[0] = -1.0;
                        } else css_layout_parse_color_text(cc, rgba);
                    }
                    else if (box->s->caret_shape == 2) rgba[3] *= 0.5;   /* (auto: a block caret lets what it covers show) */
                    double fs = tb->s->font_size > 0.0 ? tb->s->font_size : 16.0;
                    TextShaper *cf = display_list_get_font(tb->font_slot >= 0 ? tb->font_slot : 0);
                    float adv = eol ? (cf ? text_shaper_zero_advance(cf) : 0.5f) : cf ? text_shaper_cp_advance(cf, cp, false) : 0.5f;
                    /* (past the characters before it on its line) */
                    double pre = at > fr->start && cf ? text_shaper_span_width(cf, tx, fr->start, at, (float)(fs / 16.0)) : 0.0;
                    float a0 = 0.8f, d0 = 0.2f, g0 = 0.0f;
                    if (cf) text_shaper_vmetrics(cf, &a0, &d0, &g0);
                    double cw = (adv > 0.0f ? adv : 0.5f) * fs, ch = (double)(roundf(a0 * (float)fs) + roundf(d0 * (float)fs));   /* (as a background over the text is) */
                    double cx = tb->x + fr->dx + pre, cy = tb->y + fr->dy;
                    { double adv_ = 0.0, ca_ = css_layout_content_area(ctx, tc, &adv_); cy = tb->y + fr->dy - (adv_ - fs) * 0.5 + floor((adv_ - ca_) / 2.0); }   /* (the content area, as a background over the text has it) */
                    if (box->s->caret_shape == 3) { double t = fs * 0.1 < 1.0 ? 1.0 : fs * 0.1; cy += ch - t; ch = t; }
                    { float sx = (float)cx, sy = (float)cy, sw = (float)cw, sh = (float)ch; snap_rect(&sx, &sy, &sw, &sh);   /* (on whole pixels, as a highlight there is) */
                      display_list_add_rect(dl, sx, sy, sw, sh, (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] * op); }
                    if (tcol[0] >= 0.0 && box->s->caret_shape == 2 && !eol) {
                        /* (the character under it in its own color: drawn after its text, by the text) */
                        t_caret_box = tc;
                        t_caret_at = at;
                        t_caret_len = p[0] >= 0xF0 ? 4 : p[0] >= 0xE0 ? 3 : p[0] >= 0xC0 ? 2 : 1;
                        for (int k = 0; k < 4; k++) t_caret_col[k] = (float)tcol[k];
                        t_caret_col[3] *= op;
                    }
                }
            }
        }
        if (default_font && node && node->type == HTML_NODE_ELEMENT && !image_marker && !box->s->list_inside &&
            CSS_IS_LI(box->s) && !css_layout_box_clips(ctx, i) && !dl_paint_contained(box) && (box->s->list_style_type != 0 || (!(node->tag_name && node->tag_name[0] == ':') && css_layout_marker_has_content(ctx, i))) && !css_layout_marker_none(ctx, i)) {   /* (::marker content: shown with list-style-type none too) */
            char marker[512];
            /* (its text from the counter pass: the list-item counter in its counter style; the
             * suffix's trailing space is the gap below) */
            bool m_trail = false;
            char m_tail[64] = "";   /* (the trailing spaces taken off: the gap's own width) */
            const char *mt = css_layout_marker_text(ctx, i);
            if (mt) {
                snprintf(marker, sizeof marker, "%s", mt);
                if (strchr(marker, '\t')) {
                    /* (a tab: tab-size spaces) */
                    int tn = css_layout_marker_tab(ctx, i);
                    char tmp[512];
                    size_t o = 0;
                    for (const char *q = marker; *q && o + 17 < sizeof tmp; q++) {
                        if (*q == '\t') for (int z = 0; z < tn; z++) tmp[o++] = ' ';
                        else tmp[o++] = *q;
                    }
                    tmp[o] = 0;
                    memcpy(marker, tmp, o + 1);
                    static __thread char mt_x[512];
                    memcpy(mt_x, tmp, o + 1);
                    mt = mt_x;   /* (what the gap is measured from: the same text) */
                }
                size_t ml = strlen(marker);
                size_t ml0 = ml;
                bool lstr = box->s->list_style_type == 5 && box->s->list_style && (box->s->list_style[0] == '"' || box->s->list_style[0] == '\'') &&
                            !css_layout_marker_has_content(ctx, i);
                if (lstr && box->s->direction == 1 && ml + 1 < sizeof marker) {
                    /* (right to left: the spaces at its ends trade sides) */
                    size_t lead = 0, trail = 0;
                    while (lead < ml && marker[lead] == ' ') lead++;
                    while (trail < ml - lead && marker[ml - 1 - trail] == ' ') trail++;
                    if (lead != trail && lead < ml) {
                        char tmp[512];
                        size_t mid = ml - lead - trail;
                        memset(tmp, ' ', trail);
                        memcpy(tmp + trail, marker + lead, mid);
                        memset(tmp + trail + mid, ' ', lead);
                        tmp[ml] = 0;
                        memcpy(marker, tmp, ml + 1);
                    }
                }
                /* (trailing spaces become the gap below; a <string> or content without them: no gap) */
                for (; !lstr;) {   /* (a no-break space too; a <string>: all of it, spaces too) */
                    if (ml && marker[ml - 1] == ' ') { marker[--ml] = 0; m_trail = true; }
                    else if (ml >= 2 && (unsigned char)marker[ml - 2] == 0xC2 && (unsigned char)marker[ml - 1] == 0xA0) { ml -= 2; marker[ml] = 0; m_trail = true; }
                    else break;
                }
                if (ml0 > ml && ml0 - ml < sizeof m_tail) { memcpy(m_tail, mt + ml, ml0 - ml); m_tail[ml0 - ml] = 0; }
            } else if (box->s->list_style_type == 4) {
                /* decimal: ordinal from preceding <li> element siblings. */
                int ordinal = 1;
                int dom_idx = ctx->tree.nodes[i].dom_node_idx;
                for (int s = po_array_prev_sibling(&ctx->doc->array, dom_idx);
                     s >= 0;
                     s = po_array_prev_sibling(&ctx->doc->array, s)) {
                    HtmlNode *sn = (HtmlNode *)po_array_payload(&ctx->doc->array, s);
                    if (sn && sn->type == HTML_NODE_ELEMENT &&
                        strcasecmp(sn->tag_name, "li") == 0) ordinal++;
                }
                snprintf(marker, sizeof(marker), "%d.", ordinal);
            } else if (box->s->list_style_type == 2) {
                snprintf(marker, sizeof(marker), "\xE2\x97\xA6"); /* U+25E6 white bullet */
            } else if (box->s->list_style_type == 3) {
                snprintf(marker, sizeof(marker), "\xE2\x96\xAA"); /* U+25AA black small square */
            } else {
                snprintf(marker, sizeof(marker), "\xE2\x80\xA2"); /* U+2022 bullet */
            }
            double mfs = box->s->font_size > 0.0 ? box->s->font_size : 16.0;
            /* (the ::marker's font, else the item's) */
            int mwt = box->s->font_weight, mit = box->s->font_italic ? 1 : 0;
            const char *mfam = NULL;
            css_layout_marker_font(ctx, i, &mfs, &mwt, &mit, &mfam);
            float mscale = (float)(mfs / 16.0);
            int mfslot = !mfam && mwt == box->s->font_weight && mit == (box->s->font_italic ? 1 : 0) && box->font_slot >= 0
                             ? box->font_slot
                             : display_list_resolve_font_slot(mfam ? mfam : box->s->font_family, mwt, mit);
            TextShaper *mfont = display_list_get_font(mfslot);
            if (!mfont) mfont = default_font;
            float mw = 0.0f, mh = 0.0f, mls = 0.0f, mws = 0.0f;
            css_layout_marker_spacing(ctx, i, mfs, &mls, &mws);
            /* (a disc, circle or square: drawn as a shape, no spacing in it) */
            if (!strcmp(marker, "•") || !strcmp(marker, "◦") || !strcmp(marker, "▪") || !strcmp(marker, "◾")) mls = mws = 0.0f;
            text_shaper_set_spacing(mls, mws, mscale);
            static const uint32_t k_tnum[1] = { 0x746e756du };   /* (the UA ::marker's font-variant-numeric: tabular-nums) */
            bool mnum_ = css_layout_marker_numeric_given(ctx, i);
            text_shaper_set_features(mnum_ ? NULL : k_tnum, mnum_ ? 0 : 1);
            text_shaper_measure(mfont, marker, &mw, &mh);
            /* (a <string> type: no suffix, so no gap, and free to overflow to the left) */
            bool mstr = ((box->s->list_style_type == 5 && box->s->list_style && (box->s->list_style[0] == '"' || box->s->list_style[0] == '\'')) || css_layout_marker_has_content(ctx, i)) && !m_trail;
            /* (the gap: the suffix's spaces' width; a suffix with none, none) */
            double mgap = mstr ? 0.0 : mfs * 0.4;
            if (!mstr && mt && m_tail[0]) {
                /* (between two letters: a lone trailing space measures as nothing) */
                char t3[80];
                float tw = 0.0f, t0 = 0.0f, th = 0.0f;
                snprintf(t3, sizeof t3, "x%sx", m_tail);
                text_shaper_measure(mfont, t3, &tw, &th);
                text_shaper_measure(mfont, "xx", &t0, &th);
                if (tw - t0 > 0.0f) mgap = (double)(tw - t0) * mscale;
            } else if (!mstr && mt && !m_trail && strcmp(marker, "\xE2\x80\xA2") && strcmp(marker, "\xE2\x97\xA6") && strcmp(marker, "\xE2\x96\xAA")) mgap = 0.0;
            double mx = box->x + box->marker_dx - (double)mw * mscale - mgap;
            if (box->s->direction == 1) mx = box->x + box->width + mgap;   /* (right to left: the start side, the right) */
            else if (mx < 0.0 && !mstr) mx = 0.0;
            /* (the ::marker's color, else the item's) */
            float mc[4] = { (float)box->s->color_r, (float)box->s->color_g, (float)box->s->color_b, (float)box->s->color_a };
            css_layout_marker_color(ctx, i, mc);
            if (box->s->tfill_set) {   /* (-webkit-text-fill-color: the item's, the marker inheriting it) */
                uint32_t fv = box->s->tfill_rgba;
                mc[0] = (float)(fv >> 24) / 255.0f; mc[1] = (float)((fv >> 16) & 255) / 255.0f; mc[2] = (float)((fv >> 8) & 255) / 255.0f; mc[3] = (float)(fv & 255) / 255.0f;
            }
            /* (on the first line's baseline, its own font's ascent above it) */
            float my = (float)box->y;
            {
                double mbl = css_layout_marker_baseline(ctx, i);
                float ma = 0.8f, md = 0.2f, mg = 0.0f;
                text_shaper_vmetrics(mfont, &ma, &md, &mg);
                /* (the marker on that line too: its own font's baseline in the line height, if deeper) */
                double mlh = box->s->line_height > 0.0 ? box->s->line_height : round((ma + md + mg) * mfs);
                double ta_ = ma * mfs;
                double own = box->y + box->s->border_top + box->padding_top + (mlh - mfs) / 2.0 + ta_;   /* (the em box centred, as the line's text) */
                /* (the line's baseline has its ascent in whole pixels, the text drawn from the exact one; its own: exact) */
                double sub_ = round(ta_);
                if (!isnan(mbl) && own > mbl) { mbl = own; sub_ = ta_; }
                if (!isnan(mbl) && mbl > box->y - 1.0) my = (float)(mbl - sub_);
                /* (its line's text of its size: that text's top exactly, on its baseline) */
                double tfs = 0.0, tt = css_layout_marker_text_top(ctx, i, &tfs);
                if (!isnan(tt) && !isnan(mbl) && fabs(tfs - mfs) < 0.01) {
                    if (fabs(tt + ta_ - mbl) < 0.6 * mfs) my = (float)tt;
                    else if (box->s->column_count > 0 || box->s->column_width > 0.0)   /* (its text in columns: the columns' shift, in whole pixels, the line's baseline above the text's) */
                        my = (float)(tt + round(mbl - tt - ta_ + 1.0));
                }
            }
            bool m_rtl_ = false;   /* (right-to-left letters in it: its runs in visual order, shaped, isolated in its own direction) */
            for (const unsigned char *q = (const unsigned char *)marker; *q && !m_rtl_; q++) m_rtl_ = *q == 0xD6 || *q == 0xD7 || *q == 0xD8 || *q == 0xD9 || *q == 0xDA || *q == 0xDB || *q == 0xDC || *q == 0xDD;
            /* (right to left, no letters of that direction: the punctuation that ends it goes to its left, as bidi places a neutral there) */
            if (!m_rtl_ && !mstr && box->s->direction == 1 && marker[0]) {
                size_t ml_ = strlen(marker), k_ = ml_;
                while (k_ > 0 && strchr(".,:;)]}-/ ", marker[k_ - 1])) k_--;
                if (k_ > 0 && k_ < ml_ && ml_ < sizeof marker) {
                    char rot_[512];
                    memcpy(rot_, marker + k_, ml_ - k_);
                    memcpy(rot_ + (ml_ - k_), marker, k_);
                    rot_[ml_] = 0;
                    memcpy(marker, rot_, ml_ + 1);
                }
            }
            if (m_rtl_) dl_ellipsis_span(mfont, marker, (float)mx, my, mscale, box->s->direction == 1 ? 1 : 0, mc[0], mc[1], mc[2], mc[3] * op, dl);
            else
            text_shaper_shape_to_display_list_scaled(mfont, marker,
                    (float)mx, my, mscale,
                    mc[0], mc[1], mc[2], mc[3] * op, dl);
            /* (the item's emphasis marks: the marker's too, as text of it) */
            if (box->s->te_mark[0] && box->s->writing_mode == 0 && fabs(mfs - box->s->font_size) < 0.01)
                dl_emphasis_marks(dl, mfont, box, marker, 0, strlen(marker), (float)mx, my, mscale, op, 0.0f, css_layout_te_under(ctx, i));
            text_shaper_set_spacing(0.0f, 0.0f, 1.0f);
            text_shaper_set_features(NULL, 0);
        }

        if (box->mc_n > 0 && !box->s->gr_any) paint_column_rules(ctx, i, dl, box, op);
    replaced_border:
        paint_native_control(ctx, dl, i, node, op);
        paint_input_text(ctx, dl, i, node, op);
        paint_file_input(ctx, dl, i, node, op);
        cbr_from = dl->count;
        /* Borders, painted as four filled edge rects so per-side widths work.
         * The color defaults to currentColor when no border-color was given.
         * Emitted before the small-box filter: a thin box (e.g. <hr>) still
         * needs its border painted. */
        if (round_mi >= 0 && !pieces && !hid_cell && (box->s->bi_src || box->s->bi_grad)) {
            DisplayMask rmk = dl->masks[round_mi];
            dl_add_mask_cmd(dl, DL_MASK_END, round_mi, &rmk);
            bool drawn = emit_border_image(dl, box, op);
            dl_add_mask_cmd(dl, DL_MASK_BEGIN, round_mi, &rmk);
            (void)drawn;
        } else if (box->s->border_shape && !pieces) {
            /* (border-shape: drawn with the background) */
        } else if (!pieces && !hid_cell && (box->s->bi_src || box->s->bi_grad) && emit_border_image(dl, box, op)) {
            /* (a border image instead) */
        } else if (!pieces && !hid_cell && (box->s->border_top > 0.0 || box->s->border_right > 0.0 ||
                        box->s->border_bottom > 0.0 || box->s->border_left > 0.0)) {
            float cl[4], cr[4], ct[4], cb[4];
            border_side_color(box, 0, op, cl);
            border_side_color(box, 1, op, cr);
            border_side_color(box, 2, op, ct);
            border_side_color(box, 3, op, cb);
            const float col[4][4] = { { cl[0], cl[1], cl[2], cl[3] }, { cr[0], cr[1], cr[2], cr[3] },
                                      { ct[0], ct[1], ct[2], ct[3] }, { cb[0], cb[1], cb[2], cb[3] } };
            float bx = (float)box->x, by = (float)box->y + cap_top;
            float bw = (float)box->width, bh = (float)box->height - cap_top - cap_bot;
            snap_rect(&bx, &by, &bw, &bh);
            /* The widths painted (top, right, bottom, left): none for a side
             * styled none or hidden (a collapsed table's own border is room
             * only), and a collapsed table's outer cells paint out past
             * their boxes (border_out). */
            static const int sk[4] = { 2, 1, 3, 0 };
            float bwid[4], out[4];
            const double used[4] = { box->s->border_top, box->s->border_right, box->s->border_bottom, box->s->border_left };
            bool outward = false;
            for (int q = 0; q < 4; q++) {
                /* (rows, row groups and columns of a separated-borders table: no borders of their own) */
                bool painted = box->s->border_style[sk[q]] >= CSS_BORDER_SOLID && (used[q] > 0.0 || (box->s->border_coll && box->s->border_out[sk[q]] > 0.0f)) &&
                               !((box->s->table_role == 2 || box->s->table_role == 3 || box->s->table_role == 6) && !box->s->border_collapse);
                bwid[q] = painted ? (float)used[q] : 0.0f;
                out[q] = painted ? box->s->border_out[sk[q]] : 0.0f;
                if (out[q] > 0.0f) { bwid[q] += out[q]; outward = true; }
            }
            if (outward) {
                bx -= out[3];
                by -= out[0];
                bw += out[1] + out[3];
                bh += out[0] + out[2];
            }
            DisplayMask ring;
            if (bwid[0] <= 0.0f && bwid[1] <= 0.0f && bwid[2] <= 0.0f && bwid[3] <= 0.0f) {
                /* (nothing painted) */
            } else if (box_round_mask(box, &ring)) {
                /* Rounded: the border is the ring between the outer and the
                 * inset rounded rectangles. */
                ring.kind = 4;
                ring.border[0] = (float)box->s->border_top;
                ring.border[1] = (float)box->s->border_right;
                ring.border[2] = (float)box->s->border_bottom;
                ring.border[3] = (float)box->s->border_left;
                int mi = dl_add_mask(dl, &ring);
                if (mi >= 0 && dl_add_mask_cmd(dl, DL_MASK_BEGIN, mi, &ring)) {
                    /* (painted sides alike: one fill; else each side its own, inside the ring) */
                    static const int cq[4] = { 2, 1, 3, 0 };
                    bool alike = true;
                    int first = -1;
                    for (int q = 0; q < 4; q++) {
                        if (bwid[q] <= 0.0f) continue;
                        if (first < 0) first = q;
                        else if (memcmp(col[cq[q]], col[cq[first]], sizeof col[0])) alike = false;
                    }
                    if (alike && first >= 0) display_list_add_rect(dl, bx, by, bw, bh, col[cq[first]][0], col[cq[first]][1], col[cq[first]][2], col[cq[first]][3]);
                    else if (first >= 0) paint_border_sides(dl, box, bx, by, bw, bh, col, bwid, true);
                    dl_add_mask_cmd(dl, DL_MASK_END, mi, &ring);
                }
            } else if (!border_uniform(box, col, bwid) && box->s->table_role == 4 && box->s->border_collapse &&
                       (bwid[0] <= 0.0f || box->s->border_style[2] == CSS_BORDER_SOLID) && (bwid[1] <= 0.0f || box->s->border_style[1] == CSS_BORDER_SOLID) &&
                       (bwid[2] <= 0.0f || box->s->border_style[3] == CSS_BORDER_SOLID) && (bwid[3] <= 0.0f || box->s->border_style[0] == CSS_BORDER_SOLID)) {
                /* (a collapsed cell: each edge square, the edges along its row over the corners unless the others are wider) */
                bool vert_rows = box->s->writing_mode != 0;
                /* (by the edges' whole widths: an inside one's other half the neighbour's, an outside one's all here) */
                float fw_[4];
                for (int q = 0; q < 4; q++) fw_[q] = bwid[q] <= 0.0f ? 0.0f : out[q] > 0.0f ? bwid[q] : 2.0f * bwid[q];
                float hmax = fmaxf(fw_[0], fw_[2]), vmax = fmaxf(fw_[1], fw_[3]);
                bool hown = vert_rows ? !(vmax > hmax) : hmax > vmax;
                /* (a tie: the edge an earlier cell won owns them, over this cell's own) */
                if (hmax == vmax && (box->s->coll_oth & 12) && !(box->s->coll_oth & 3)) hown = true;
                if (hmax == vmax && (box->s->coll_oth & 3) && !(box->s->coll_oth & 12)) hown = false;   /* (in its half of each edge, the sides along the rows own the corners) */
                if (hown) {
                    if (bwid[0] > 0.0f) display_list_add_rect(dl, bx, by, bw, bwid[0], ct[0], ct[1], ct[2], ct[3]);
                    if (bwid[2] > 0.0f) display_list_add_rect(dl, bx, by + bh - bwid[2], bw, bwid[2], cb[0], cb[1], cb[2], cb[3]);
                    float mh = fmaxf(0.0f, bh - bwid[0] - bwid[2]);
                    if (bwid[3] > 0.0f) display_list_add_rect(dl, bx, by + bwid[0], bwid[3], mh, cl[0], cl[1], cl[2], cl[3]);
                    if (bwid[1] > 0.0f) display_list_add_rect(dl, bx + bw - bwid[1], by + bwid[0], bwid[1], mh, cr[0], cr[1], cr[2], cr[3]);
                } else {
                    if (bwid[3] > 0.0f) display_list_add_rect(dl, bx, by, bwid[3], bh, cl[0], cl[1], cl[2], cl[3]);
                    if (bwid[1] > 0.0f) display_list_add_rect(dl, bx + bw - bwid[1], by, bwid[1], bh, cr[0], cr[1], cr[2], cr[3]);
                    float mw = fmaxf(0.0f, bw - bwid[1] - bwid[3]);
                    if (bwid[0] > 0.0f) display_list_add_rect(dl, bx + bwid[3], by, mw, bwid[0], ct[0], ct[1], ct[2], ct[3]);
                    if (bwid[2] > 0.0f) display_list_add_rect(dl, bx + bwid[3], by + bh - bwid[2], mw, bwid[2], cb[0], cb[1], cb[2], cb[3]);
                }
            } else if (!border_uniform(box, col, bwid)) {
                paint_border_sides(dl, box, bx, by, bw, bh, col, bwid, false);
            } else {
            if (bwid[0] > 0.0f) display_list_add_rect(dl, bx, by, bw, bwid[0], ct[0], ct[1], ct[2], ct[3]);
            if (bwid[2] > 0.0f) display_list_add_rect(dl, bx, by + bh - bwid[2], bw, bwid[2], cb[0], cb[1], cb[2], cb[3]);
            float mid_h = bh - bwid[0] - bwid[2];
            if (mid_h < 0.0f) mid_h = 0.0f;
            if (bwid[3] > 0.0f) display_list_add_rect(dl, bx, by + bwid[0], bwid[3], mid_h, cl[0], cl[1], cl[2], cl[3]);
            if (bwid[1] > 0.0f)
                display_list_add_rect(dl, bx + bw - bwid[1], by + bwid[0], bwid[1], mid_h, cr[0], cr[1], cr[2], cr[3]);
            }
            /* (a collapsed cell on the top or bottom: where an inside column edge meets the table's, that edge carried on out to it) */
            if (box->s->table_role == 4 && box->s->border_collapse && !box->s->writing_mode) {
                if (out[0] > 0.0f && bwid[1] > 0.0f && out[1] <= 0.0f)
                    display_list_add_rect(dl, bx + bw, by, bwid[1], out[0], cr[0], cr[1], cr[2], cr[3]);
                if (out[2] > 0.0f && bwid[1] > 0.0f && out[1] <= 0.0f)
                    display_list_add_rect(dl, bx + bw, by + bh - out[2], bwid[1], out[2], cr[0], cr[1], cr[2], cr[3]);
            }
        }

        /* (a fieldset's legend: its top border not painted behind it) */
        if (box->s->is_fieldset && box->fs_gx1 > box->fs_gx0 && cbr_from >= 0 && dl->count > cbr_from) {
            /* (as far down as the legend's margin box goes, past the top border: an inline-start border beside it too) */
            float gy_ = (float)box->y + box->fs_off + (float)box->s->border_top;
            int lg_ = box->fs_legend - 1;
            if (lg_ >= 0 && lg_ < ctx->tree.count && box->s->writing_mode == 0) {
                const LayoutBox *lb_ = &ctx->boxes[lg_];
                float lbot_ = (float)(lb_->y + lb_->height + lb_->margin_bottom);
                if (lbot_ > gy_ && lbot_ <= (float)(box->y + box->height)) gy_ = lbot_;
            }
            dl_fieldset_gap(dl, cbr_from, roundf((float)box->x + box->fs_gx0), roundf((float)box->x + box->fs_gx1), gy_);
        }
        if (box->s->table_role == 4 && box->s->border_collapse && cbr_from >= 0 && dl->count > cbr_from && ncb < CBMAX) {
            int tb = ctx->tree.nodes[i].parent_idx;
            while (tb >= 0 && ctx->boxes[tb].s->table_role != 1) tb = ctx->tree.nodes[tb].parent_idx;
            if (tb >= 0) { cbt[ncb] = tb; cba[ncb] = cbr_from; cbb[ncb] = dl->count; ncb++; }
        }
        /* (the outline: a border outside the border box, as far out as its offset) */
        int ol_from = dl->count;
        if (box->s->outline_style >= CSS_BORDER_SOLID && box->s->display != CSS_DISPLAY_NONE && !box->s->border_shape && !(box->s->outline_auto && box->s->corner_shaped) &&
            box->s->visibility == CSS_VISIBILITY_VISIBLE && box->s->table_role != 6) {
            float ow = box->s->outline_wset ? box->s->outline_w : 3.0f * (box->s->zoom > 0.0f ? box->s->zoom : 1.0f), oo = box->s->outline_off;
            if (box->s->outline_inh & 16) oo = -ow;   /* (outline-offset: inset) */
            if (ow >= 1.0f) ow = floorf(ow);
            /* (the rectangle it goes around: at least empty, centred, when the offset eats the box) */
            float iw = (float)box->width + 2.0f * oo, ih = (float)box->height + 2.0f * oo;
            float ix = (float)box->x - oo, iy = (float)box->y - oo;
            /* (auto: round what of its descendants spills out of it too) */
            if (box->s->outline_auto && box->s->overflow == 0 && ctx->tree.nodes[i].first_child_idx >= 0) {
                float x0 = (float)box->x, y0 = (float)box->y, x1 = x0 + (float)box->width, y1 = y0 + (float)box->height;
                int stk[64], sp = 0, seen = 0;
                for (int q = ctx->tree.nodes[i].first_child_idx; q >= 0 || sp > 0; ) {
                    if (q < 0) { q = stk[--sp]; continue; }
                    const LayoutBox *qb = &ctx->boxes[q];
                    int nx = ctx->tree.nodes[q].next_sibling_idx;
                    if (++seen > 4096) break;
                    if (qb->s->display != CSS_DISPLAY_NONE && qb->s->position != CSS_POSITION_ABSOLUTE && qb->s->position != CSS_POSITION_FIXED &&
                        qb->width > 0.0 && qb->height > 0.0 && css_layout_box_node(ctx, q)) {
                        if ((float)qb->x < x0) x0 = (float)qb->x;
                        if ((float)qb->y < y0) y0 = (float)qb->y;
                        if ((float)(qb->x + qb->width) > x1) x1 = (float)(qb->x + qb->width);
                        if ((float)(qb->y + qb->height) > y1) y1 = (float)(qb->y + qb->height);
                    }
                    if (qb->s->overflow == 0 && ctx->tree.nodes[q].first_child_idx >= 0 && sp < 64) {
                        stk[sp++] = nx;
                        q = ctx->tree.nodes[q].first_child_idx;
                    } else q = nx;
                }
                ix = x0 - oo; iy = y0 - oo; iw = x1 - x0 + 2.0f * oo; ih = y1 - y0 + 2.0f * oo;
            }
            if (iw < 0.0f) { ix += iw * 0.5f; iw = 0.0f; }
            if (ih < 0.0f) { iy += ih * 0.5f; ih = 0.0f; }
            float ox = ix - ow, oy = iy - ow;
            float oww = iw + 2.0f * ow, ohh = ih + 2.0f * ow;
            /* (an inline on several lines: round each line's piece) */
            bool ol_pcs = !box->s->outline_auto && ctx->pieces && i < ctx->pieces_n && ctx->pieces[i].n > 1 && box->s->display == CSS_DISPLAY_INLINE;
            if (ol_pcs && ow > 0.0f) {
                float oc2[4];
                if (box->s->outline_cset) {
                    uint32_t v = box->s->outline_rgba;
                    oc2[0] = (float)(v >> 24) / 255.0f; oc2[1] = (float)((v >> 16) & 255) / 255.0f;
                    oc2[2] = (float)((v >> 8) & 255) / 255.0f; oc2[3] = (float)(v & 255) / 255.0f * op;
                } else {
                    oc2[0] = (float)box->s->color_r; oc2[1] = (float)box->s->color_g; oc2[2] = (float)box->s->color_b; oc2[3] = (float)box->s->color_a * op;
                }
                const LayoutPieceList *pl_ = &ctx->pieces[i];
                for (int q = 0; q < pl_->n; q++) {
                    const LayoutPiece *pc = &pl_->p[q];
                    const LayoutBox *ab = pc->anchor >= 0 ? &ctx->boxes[pc->anchor] : box;
                    float qx = (float)(ab->x + pc->dx) - oo, qy = (float)(ab->y + pc->dy) - oo;
                    float qw = (float)pc->w + 2.0f * oo, qh = (float)pc->h + 2.0f * oo;
                    if (qw < 0.0f) { qx += qw * 0.5f; qw = 0.0f; }
                    if (qh < 0.0f) { qy += qh * 0.5f; qh = 0.0f; }
                    float px = qx - ow, py = qy - ow, pw = qw + 2.0f * ow, ph = qh + 2.0f * ow;
                    if (pw <= 0.0f || ph <= 0.0f) continue;
                    snap_rect(&px, &py, &pw, &ph);
                    display_list_add_rect(dl, px, py, pw, ow, oc2[0], oc2[1], oc2[2], oc2[3]);
                    display_list_add_rect(dl, px, py + ph - ow, pw, ow, oc2[0], oc2[1], oc2[2], oc2[3]);
                    display_list_add_rect(dl, px, py + ow, ow, ph - 2.0f * ow, oc2[0], oc2[1], oc2[2], oc2[3]);
                    display_list_add_rect(dl, px + pw - ow, py + ow, ow, ph - 2.0f * ow, oc2[0], oc2[1], oc2[2], oc2[3]);
                }
            }
            if (!ol_pcs && ow > 0.0f && oww > 0.0f && ohh > 0.0f) {
                float oc[4];
                if (box->s->outline_cset) {
                    uint32_t v = box->s->outline_rgba;
                    oc[0] = (float)(v >> 24) / 255.0f; oc[1] = (float)((v >> 16) & 255) / 255.0f;
                    oc[2] = (float)((v >> 8) & 255) / 255.0f; oc[3] = (float)(v & 255) / 255.0f * op;
                } else if (box->s->outline_auto && box->s->accent_set == 1) {   /* (auto: the accent color) */
                    oc[0] = box->s->accent[0]; oc[1] = box->s->accent[1]; oc[2] = box->s->accent[2]; oc[3] = op;
                } else {
                    oc[0] = (float)box->s->color_r; oc[1] = (float)box->s->color_g; oc[2] = (float)box->s->color_b; oc[3] = (float)box->s->color_a * op;
                }
                LayoutStyle os = *box->s;
                LayoutBox ob = *box;
                ob.s = &os;
                for (int k = 0; k < 4; k++) os.border_style[k] = box->s->outline_style;
                const float ocol[4][4] = { { oc[0], oc[1], oc[2], oc[3] }, { oc[0], oc[1], oc[2], oc[3] },
                                           { oc[0], oc[1], oc[2], oc[3] }, { oc[0], oc[1], oc[2], oc[3] } };
                const float obw[4] = { ow, ow, ow, ow };
                snap_rect(&ox, &oy, &oww, &ohh);
                DisplayMask orm;
                if (g_round_outline && box->s->outline_style == CSS_BORDER_SOLID && !box->s->corner_shaped && box_round_mask(box, &orm)) {
                    /* (rounded corners: it follows them, as far out as its offset) */
                    double d = oo + ow / 2.0;
                    orm.x -= (float)d; orm.y -= (float)d; orm.w += (float)(2.0 * d); orm.h += (float)(2.0 * d);
                    for (int c = 0; c < 4; c++) {
                        if (orm.rx[c] > 0.0f && orm.ry[c] > 0.0f) { orm.rx[c] = fmaxf(orm.rx[c] + (float)d, 0.0f); orm.ry[c] = fmaxf(orm.ry[c] + (float)d, 0.0f); }
                    }
                    DisplayMask rmk;
                    if (round_mi >= 0) { rmk = dl->masks[round_mi]; dl_add_mask_cmd(dl, DL_MASK_END, round_mi, &rmk); }
                    emit_round_stroke(dl, &orm, oc, ow);
                    if (round_mi >= 0) dl_add_mask_cmd(dl, DL_MASK_BEGIN, round_mi, &rmk);
                } else if (box->s->outline_style == CSS_BORDER_SOLID) {
                    display_list_add_rect(dl, ox, oy, oww, ow, oc[0], oc[1], oc[2], oc[3]);
                    display_list_add_rect(dl, ox, oy + ohh - ow, oww, ow, oc[0], oc[1], oc[2], oc[3]);
                    display_list_add_rect(dl, ox, oy + ow, ow, ohh - 2.0f * ow, oc[0], oc[1], oc[2], oc[3]);
                    display_list_add_rect(dl, ox + oww - ow, oy + ow, ow, ohh - 2.0f * ow, oc[0], oc[1], oc[2], oc[3]);
                } else {
                    paint_border_sides(dl, &ob, ox, oy, oww, ohh, ocol, obw, false);
                }
            }
            /* (put off: kept aside, unless it went round a rounded mask of the box's own) */
            if (t_ol_def && i < t_ol_def_n && t_ol_def[i] && round_mi < 0) ol_keep(dl, i, ol_from);
        }
        /* (gap decorations: just above the border) */
        if (box->s->gr_any) {
            int gfrom = dl->count, gmfrom = dl->mask_count;
            if (box->mc_n > 0) paint_column_rules(ctx, i, dl, box, op);   /* (with insets and the rest: over its border as a grid's) */
            paint_gap_rules(ctx, dl, box, i, op);
            /* (inside its own overflow clip: its padding box; scrolled with its content) */
            if (box->s->overflow != 0) {
                float gs_[2] = { 0.0f, 0.0f };
                float sx_ = 0.0f, sy_ = 0.0f;
                if (css_layout_box_scrolls(ctx, i) && css_layout_box_offset(ctx, i, &sx_, &sy_)) { gs_[0] = sx_; gs_[1] = sy_; dl_scroll_range(dl, gfrom, gmfrom, gs_); }
                float pc[4] = { (float)(box->x + box->s->border_left), (float)(box->y + box->s->border_top),
                                (float)(box->x + box->width - box->s->border_right), (float)(box->y + box->height - box->s->border_bottom) };
                dl_clip_range(dl, gfrom, pc);
            }
        }
        if (box->width < 2.0f || box->height < 2.0f) continue;
        if (box->width * box->height < 6.0f) continue;

        /* Placeholder fills for content shells injected without visible CSS in
         * our engine.  This makes skeleton thumbnails, avatars, and text shells
         * visible instead of transparent.  Colors are chosen to contrast with
         * dark backgrounds.  Only applies when the cascade did not provide a
         * background color — otherwise it would paint over the real (light)
         * skeleton color from the page's CSS.
         * YouTube-only: the class needles are YouTube skeleton classes, and
         * substring matching would otherwise misfire on classes like
         * MediaWiki's "vector-search-box-show-thumbnail". */
        /* Retired: the layout engine now renders YouTube's real content
         * (CYBER_YT_PLACEHOLDERS=1 re-enables the skeleton fill). */
        static int placeholders_env = -1;
        if (placeholders_env < 0) placeholders_env = getenv("CYBER_YT_PLACEHOLDERS") ? 1 : 0;
        bool placeholders_enabled = placeholders_env && ctx->base_url &&
                                    strstr(ctx->base_url, "youtube.") != NULL;
        if (placeholders_enabled && !box->s->background_image_url[0] && box->s->background_color_a <= 0.0f) {
            static const char *thumbnail_needles[] = {
                "rich-thumbnail", "video-thumbnail", "thumbnail", NULL
            };
            static const char *avatar_needles[] = {
                "channel-avatar", "avatar", NULL
            };
            static const char *title_needles[] = {
                "rich-video-title", "video-title", "text-shell", NULL
            };
            static const char *meta_needles[] = {
                "rich-video-meta", "video-meta", NULL
            };
            static const char *details_needles[] = {
                "details-text-shell", NULL
            };
            static const char *skeleton_needles[] = {
                "skeleton-bg-color", "video-skeleton",
                "skeleton-light-border-bottom", NULL
            };
            static const char *chip_needles[] = {
                "home-chips", "home-chips-ghost", NULL
            };
            static const char *guide_needles[] = {
                "guide-skeleton", "guide-ghost", "guide-ghost-icon",
                "guide-ghost-text", NULL
            };
            float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;
            if (node_class_contains_any(node, thumbnail_needles)) {
                pr = 0.25f; pg = 0.25f; pb = 0.32f; pa = 1.0f; /* slate thumbnail */
            } else if (node_class_contains_any(node, avatar_needles)) {
                pr = 0.50f; pg = 0.50f; pb = 0.50f; pa = 1.0f; /* #808080 */
            } else if (node_class_contains_any(node, title_needles)) {
                pr = 0.35f; pg = 0.35f; pb = 0.35f; pa = 1.0f; /* #595959 */
            } else if (node_class_contains_any(node, meta_needles)) {
                pr = 0.28f; pg = 0.28f; pb = 0.28f; pa = 1.0f; /* #474747 */
            } else if (node_class_contains_any(node, details_needles)) {
                pr = 0.22f; pg = 0.22f; pb = 0.22f; pa = 1.0f; /* #383838 */
            } else if (node_class_contains_any(node, skeleton_needles)) {
                pr = 0.40f; pg = 0.40f; pb = 0.40f; pa = 1.0f; /* #666666 */
            } else if (node_class_contains_any(node, chip_needles)) {
                pr = 0.45f; pg = 0.45f; pb = 0.45f; pa = 1.0f; /* chip pill */
            } else if (node_class_contains_any(node, guide_needles)) {
                pr = 0.18f; pg = 0.18f; pb = 0.18f; pa = 1.0f; /* guide sidebar */
            }
            if (pa > 0.0f) {
                if (!display_list_add_rect(dl,
                                           (float)box->x, (float)box->y,
                                           (float)box->width, (float)box->height,
                                           pr, pg, pb, pa)) {
                    return false;
                }
            }
        }

    }
    DLT_FINISH();
    text_shaper_set_raster_scale(1.0f);
    #undef DLT_FINISH
    #undef DLT_STATE
    if (pending_box >= 0 && pending_hidden) { dl->count = pending_from; dl->mask_count = pending_mask; }
    if (pending_box >= 0 && off) dl_scroll_range(dl, pending_from, pending_mask, off[pending_box]);
    if (pending_box >= 0 && clip) dl_clip_range(dl, pending_from, clip[pending_box]);
    if (pending_box >= 0 && t_vfix && t_vfix[pending_box] && !pending_hidden) dl_fix_note(dl, pending_from, range_xf);
    /* (the last box's too: a page's last painted box an animation's, its layer had nothing) */
    if (pending_box >= 0 && !pending_hidden) dl_comp_note(ctx, dl, pending_from, pending_box);
    if (pending_box >= 0 && t_stk && t_stk[pending_box] && !pending_hidden) dl_stk_note(dl, pending_from, range_xf, t_stk[pending_box]);
    if (pending_box >= 0) dl_mark_pixelated(dl, pending_from, ctx->boxes[pending_box].s->img_px != 0);
    if (pending_box >= 0 && any_mc) {
        dl_bdb_clone(ctx, dl, pending_from, pending_box, 1.0f);
        if (!mc_hold) {
            int ml = -1, mch0 = -1;
            for (int q = 0; q < nmask && ml < 0; q++) if (mask_start[q] == pending_box) ml = q;
            if (ml >= 0 && mc_owner(ctx, pending_box, &mch0) >= 0) {
                mc_hold = true;
                hold_from = pending_from;
                hold_box = pending_box;
                hold_level = ml;
                memcpy(hold_xf, range_xf, sizeof hold_xf);
            }
        }
        if (!(mc_hold && pending_box == hold_box)) dl_mc_chain(ctx, dl, pending_from, pending_box, mc_hold ? hold_box : -1, range_xf);
    }
    if (ncb) dl_cb_flush(ctx, dl, cbt, cba, cbb, &ncb, -1);
    dl_clip_text_all(ctx, dl, ct_P, ct_E, ct_box, n_ct);
    (void)ct_m0; (void)ct_end;
    while (nmask > 0) {
        nmask--;
        if (mask_idx[nmask] <= -1000) { dl_ref_filter_end(ctx, dl, mask_start[nmask], -1000 - mask_idx[nmask]); }
        else dl_add_mask_cmd(dl, DL_MASK_END, mask_idx[nmask], &dl->masks[mask_idx[nmask]]);
        if (mc_hold && nmask <= hold_level) {
            mc_hold = false;
            dl_mc_chain(ctx, dl, hold_from, hold_box, -1, hold_xf);
        }
    }
    /* (back to none, for what is drawn after) */
    if (any_tf && (cur_xf[0] != 1.0f || cur_xf[1] != 0.0f || cur_xf[2] != 0.0f || cur_xf[3] != 1.0f ||
                   cur_xf[4] != 0.0f || cur_xf[5] != 0.0f) && display_list_reserve(dl, 1)) {
        DisplayListCmd *xc = &dl->cmds[dl->count++];
        memset(xc, 0, sizeof *xc);
        xc->type = DL_XFORM;
        xc->u.xf[0] = xc->u.xf[3] = 1.0f;
    }

    free(tl_root);
    free(dc_root); free(dc_t); free(dc_drawn); free(dc_cv);
    return true;
}
