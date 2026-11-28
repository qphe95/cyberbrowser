/* SVG rasterization through PlutoSVG (svg_render.h). */
#include "svg_render.h"

#include "css_props.h"

#include <plutosvg.h>
#include "html_dom.h"
#include "svg_filter.h"
#include "css_layout.h"
#include "image_cache.h"
#include "display_list.h"
#include <ctype.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* PlutoSVG keeps pointers into the source, so documents parse a copy.  The
 * document owns it from here: a failed parse destroys the document, which
 * frees the copy. */
/* (cw, ch: the size its percentages are of; -1: none) */
static plutosvg_document_t *load_in(const char *data, size_t len, float cw, float ch);
static plutosvg_document_t *load(const char *data, size_t len) { return load_in(data, len, -1.0f, -1.0f); }
static plutosvg_document_t *load_in(const char *data, size_t len, float cw, float ch)
{
    if (!data || !len || len > 0x7fffffff) return NULL;
    char *copy = (char *)malloc(len);
    if (!copy) return NULL;
    memcpy(copy, data, len);
    return plutosvg_document_load_from_data(copy, (int)len, cw, ch, free, copy);
}

bool svg_intrinsic_size(const char *data, size_t len, float *w, float *h)
{
    *w = *h = 0.0f;
    plutosvg_document_t *doc = load(data, len);
    if (!doc) return false;
    *w = plutosvg_document_get_width(doc);
    *h = plutosvg_document_get_height(doc);
    plutosvg_document_destroy(doc);
    return true;
}

/* (a background or background-color declaration's color in [b, e): false, none) */
static bool decl_background(const char *v, const char *ve, double rgba[4])
{
    for (const char *b = v; b + 10 < ve; b++) {
        if (strncasecmp(b, "background", 10)) continue;
        const char *c = b + 10;
        if (!strncasecmp(c, "-color", 6)) c += 6;
        while (c < ve && isspace((unsigned char)*c)) c++;
        if (c >= ve || *c != ':') continue;
        c++;
        const char *ce = c;
        while (ce < ve && *ce != ';' && *ce != '}') ce++;
        char buf[128];
        size_t n = (size_t)(ce - c) < sizeof buf - 1 ? (size_t)(ce - c) : sizeof buf - 1;
        memcpy(buf, c, n);
        buf[n] = 0;
        char *t = buf;
        while (isspace((unsigned char)*t)) t++;
        size_t tl = strlen(t);
        while (tl && isspace((unsigned char)t[tl - 1])) t[--tl] = 0;
        if (css_color_parse(t, rgba) && rgba[3] > 0.0) return true;
    }
    return false;
}

/* (the root's background from the image's own <style> sheets: a :root or svg rule's; never a linked sheet's,
 * which an image does not load) */
static bool sheet_root_background(const char *data, size_t len, double rgba[4])
{
    const char *end = data + len;
    bool got = false;
    for (const char *p = data; p + 6 < end; p++) {
        if (p[0] != '<' || strncasecmp(p + 1, "style", 5) || !(isspace((unsigned char)p[6]) || p[6] == '>')) continue;
        const char *gt = memchr(p, '>', (size_t)(end - p));
        if (!gt) break;
        const char *se = gt + 1;
        while (se + 7 < end && !(se[0] == '<' && se[1] == '/' && !strncasecmp(se + 2, "style", 5))) se++;
        for (const char *r = gt + 1; r < se;) {
            const char *ob = memchr(r, '{', (size_t)(se - r));
            if (!ob) break;
            const char *cb = memchr(ob, '}', (size_t)(se - ob));
            if (!cb) break;
            /* (its selector list: :root or svg on its own among them) */
            bool hit = false;
            const char *a = r;
            while (a < ob) {
                while (a < ob && (isspace((unsigned char)*a) || *a == ',')) a++;
                const char *ae = a;
                while (ae < ob && *ae != ',') ae++;
                const char *te = ae;
                while (te > a && isspace((unsigned char)te[-1])) te--;
                size_t sl = (size_t)(te - a);
                if ((sl == 5 && !strncasecmp(a, ":root", 5)) || (sl == 3 && !strncasecmp(a, "svg", 3))) hit = true;
                a = ae;
            }
            double c4[4];
            if (hit && decl_background(ob + 1, cb, c4)) { memcpy(rgba, c4, sizeof c4); got = true; }
            r = cb + 1;
        }
        p = se;
    }
    return got;
}

/* (the root <svg>'s background color from its style attribute, the CSS
 * background an image's root element paints under it; false: none) */
static bool root_attr_background(const char *data, size_t len, double rgba[4])
{
    const char *end = data + len, *p = data;
    for (; p + 4 < end; p++)
        if (p[0] == '<' && !strncasecmp(p + 1, "svg", 3) && (isspace((unsigned char)p[4]) || p[4] == '>')) break;
    if (p + 4 >= end) return false;
    const char *gt = memchr(p, '>', (size_t)(end - p));
    if (!gt) return false;
    for (const char *q = p; q + 6 < gt; q++) {
        if (strncasecmp(q, "style", 5) || !(q == p || isspace((unsigned char)q[-1]))) continue;
        const char *v = q + 5;
        while (v < gt && isspace((unsigned char)*v)) v++;
        if (v >= gt || *v != '=') continue;
        v++;
        while (v < gt && isspace((unsigned char)*v)) v++;
        char quote = *v == '"' || *v == '\'' ? *v++ : 0;
        const char *ve = v;
        while (ve < gt && (quote ? *ve != quote : !isspace((unsigned char)*ve))) ve++;
        for (const char *b = v; b + 10 < ve; b++) {
            if (strncasecmp(b, "background", 10)) continue;
            const char *c = b + 10;
            if (!strncasecmp(c, "-color", 6)) c += 6;
            while (c < ve && isspace((unsigned char)*c)) c++;
            if (c >= ve || *c != ':') continue;
            c++;
            const char *ce = c;
            while (ce < ve && *ce != ';') ce++;
            char buf[128];
            size_t n = (size_t)(ce - c) < sizeof buf - 1 ? (size_t)(ce - c) : sizeof buf - 1;
            memcpy(buf, c, n);
            buf[n] = 0;
            char *t = buf;
            while (isspace((unsigned char)*t)) t++;
            size_t tl = strlen(t);
            while (tl && isspace((unsigned char)t[tl - 1])) t[--tl] = 0;
            return css_color_parse(t, rgba) && rgba[3] > 0.0;
        }
        return false;
    }
    return false;
}

static bool root_background(const char *data, size_t len, double rgba[4])
{
    /* (its style attribute's, else its own sheets') */
    return root_attr_background(data, len, rgba) || sheet_root_background(data, len, rgba);
}

/* (the root <svg>'s viewBox giving no area, a zero width or height: it renders nothing) */
static bool root_viewbox_empty(const char *data, size_t len)
{
    const char *end = data + len, *p = data;
    for (; p + 4 < end; p++)
        if (p[0] == '<' && !strncasecmp(p + 1, "svg", 3) && (isspace((unsigned char)p[4]) || p[4] == '>')) break;
    if (p + 4 >= end) return false;
    const char *gt = memchr(p, '>', (size_t)(end - p));
    if (!gt) return false;
    for (const char *q = p; q + 8 < gt; q++) {
        if (strncmp(q, "viewBox", 7)) continue;
        const char *v = q + 7;
        while (v < gt && (isspace((unsigned char)*v) || *v == '=' || *v == '"' || *v == '\'')) v++;
        double n[4];
        int k = 0;
        while (k < 4 && v < gt) {
            char *e;
            n[k] = strtod(v, &e);
            if (e == v) break;
            k++;
            v = e;
            while (v < gt && (isspace((unsigned char)*v) || *v == ',')) v++;
        }
        return k == 4 && (n[2] <= 0.0 || n[3] <= 0.0);
    }
    return false;
}

/* ---- filters in an SVG image: its own document's <filter>s, attributes only ---- */
static __thread HtmlDocument *t_img_doc;
static __thread char t_img_cif[16];   /* (the root <svg>'s color-interpolation-filters: inherited) */
static bool svg_has(const char *d, size_t n, const char *needle)
{
    size_t k = strlen(needle);
    for (size_t i = 0; i + k <= n; i++) if (d[i] == needle[0] && !memcmp(d + i, needle, k)) return true;
    return false;
}
static const char *img_flt_prop(void *ud, HtmlNode *n, const char *name, char *buf, size_t bufn)
{
    (void)ud;
    if (!n) return NULL;
    const char *v = NULL, *style = NULL;
    for (const HtmlAttribute *a = n->attributes; a; a = a->next) {
        if (!strcasecmp(a->name, name)) v = a->value;
        else if (!strcasecmp(a->name, "style")) style = a->value;
    }
    size_t nl = strlen(name);
    for (const char *q = style; q && (q = strstr(q, name)) != NULL; q += nl) {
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
    if (!v && !strcmp(name, "color-interpolation-filters") && t_img_cif[0]) v = t_img_cif;
    return v;
}
static bool img_flt_color(void *ud, const char *text, double *rgba) { (void)ud; return css_layout_parse_color_text(text, rgba); }
static void img_filter_hook(const char *value, const float box[4], unsigned char *rgba, int w, int h)
{
    if (!t_img_doc) return;
    SvgFilterEnv env = { t_img_doc, img_flt_prop, img_flt_color, NULL, NULL, NULL, { 0, 0, 0, 1 }, true, NULL, { plutosvg_filter_origin[0], plutosvg_filter_origin[1] } };
    svg_filter_apply(&env, value, box, 16.0f, rgba, w, h);
}

static plutosvg_filter_hook_t flt_begin(const char *data, size_t len, HtmlDocument **fdoc_out);
static void flt_end(plutosvg_filter_hook_t keep_hook, HtmlDocument *fdoc);
static bool surface_rgba(const char *data, size_t len, plutovg_surface_t *s, uint8_t **out, int *out_w, int *out_h);
bool svg_render_rgba(const char *data, size_t len, int w, int h, uint32_t current_color,
                     uint8_t **out, int *out_w, int *out_h)
{
    *out = NULL;
    *out_w = *out_h = 0;
    if (root_viewbox_empty(data, len)) return false;
    /* (drawn at a size: its root's percentages of that) */
    plutosvg_document_t *doc = w > 0 && h > 0 ? load_in(data, len, (float)w, (float)h) : load(data, len);
    if (!doc) return false;
    plutovg_color_t cc;
    plutovg_color_init_rgba8(&cc, (int)(current_color >> 24), (int)(current_color >> 16 & 0xFF),
                             (int)(current_color >> 8 & 0xFF), (int)(current_color & 0xFF));
    HtmlDocument *fdoc = NULL;
    plutosvg_filter_hook_t keep_hook = flt_begin(data, len, &fdoc);
    plutovg_surface_t *s = plutosvg_document_render_to_surface(doc, NULL, w > 0 ? w : -1, h > 0 ? h : -1,
                                                               &cc, NULL, NULL);
    flt_end(keep_hook, fdoc);
    plutosvg_document_destroy(doc);
    if (!s) return false;
    return surface_rgba(data, len, s, out, out_w, out_h);
}

/* (filters: the hook runs them against the image's own document; the hook as it was) */
static plutosvg_filter_hook_t flt_begin(const char *data, size_t len, HtmlDocument **fdoc_out)
{
    plutosvg_filter_hook_t keep_hook = plutosvg_filter_hook;
    HtmlDocument *fdoc = NULL;
    if (!keep_hook && len < (4u << 20) && svg_has(data, len, "<filter")) fdoc = html_parse(data, len);   /* (a hook already set: the document's own, for inline SVG) */
    if (fdoc) {
        t_img_doc = fdoc;
        plutosvg_filter_hook = img_filter_hook;
        plutosvg_filter_margin = 128;   /* (an image: what is drawn past its edges can blur in, as browsers draw it) */
        t_img_cif[0] = 0;
        const char *rt = NULL;
        for (size_t i = 0; i + 4 < len; i++) if (data[i] == '<' && !strncmp(data + i + 1, "svg", 3)) { rt = data + i; break; }
        const char *gt = rt ? memchr(rt, '>', len - (size_t)(rt - data)) : NULL;
        for (const char *q = rt; q && gt && q + 27 < gt; q++) {
            if (strncmp(q, "color-interpolation-filters", 27)) continue;
            const char *v = q + 27;
            while (v < gt && (*v == '=' || *v == '"' || *v == '\'' || *v == ' ')) v++;
            size_t k = 0;
            while (v + k < gt && k + 1 < sizeof t_img_cif && isalnum((unsigned char)v[k])) { t_img_cif[k] = v[k]; k++; }
            t_img_cif[k] = 0;
            break;
        }
    }
    *fdoc_out = fdoc;
    return keep_hook;
}
static void flt_end(plutosvg_filter_hook_t keep_hook, HtmlDocument *fdoc)
{
    if (fdoc) { plutosvg_filter_hook = keep_hook; plutosvg_filter_margin = 0; t_img_doc = NULL; html_document_free(fdoc); }
}

/* (a surface drawn to straight RGBA, the root's background under it) */
static bool surface_rgba(const char *data, size_t len, plutovg_surface_t *s, uint8_t **out, int *out_w, int *out_h)
{
    int sw = plutovg_surface_get_width(s), sh = plutovg_surface_get_height(s);
    int stride = plutovg_surface_get_stride(s);
    uint8_t *px = (sw > 0 && sh > 0) ? (uint8_t *)malloc((size_t)sw * (size_t)sh * 4) : NULL;
    if (px) {
        /* Rows to a tight RGBA buffer, then un-premultiply in place. */
        const uint8_t *src = plutovg_surface_get_data(s);
        for (int y = 0; y < sh; y++) memcpy(px + (size_t)y * sw * 4, src + (size_t)y * stride, (size_t)sw * 4);
        plutovg_convert_argb_to_rgba(px, px, sw, sh, sw * 4);
        /* (the root's background under what it draws) */
        double bg[4];
        if (root_background(data, len, bg)) {
            double ba = bg[3] > 1.0 ? 1.0 : bg[3];
            for (size_t k = 0; k < (size_t)sw * (size_t)sh; k++) {
                uint8_t *q = px + k * 4;
                double sa = q[3] / 255.0, oa = sa + ba * (1.0 - sa);
                for (int ch = 0; ch < 3; ch++) {
                    double c = oa > 0.0 ? (q[ch] * sa + bg[ch] * ba * (1.0 - sa)) / oa : 0.0;
                    q[ch] = (uint8_t)(c < 0.0 ? 0 : c > 255.0 ? 255 : c + 0.5);
                }
                q[3] = (uint8_t)(oa * 255.0 + 0.5);
            }
        }
        *out = px;
        *out_w = sw;
        *out_h = sh;
    }
    plutovg_surface_destroy(s);
    return px != NULL;
}

/* ---- the drawing recorded for the GPU (TG_IMAGE_VEC) ---- */
#include "ipc/proto.h"
typedef struct {
    TgVecOp *ops;
    int nops, opcap;
    float *tab;
    size_t ntab, tabcap;
    uint32_t lay[TG_VEC_MAX_LAYERS][2];
    int nlayers, nclips;
    bool bad;
    int (*put_image)(void *ud, const uint8_t *rgba, int w, int h);
    void *ud;
    bool has_bg;
    double bg[4];   /* (the root's background: 0..255 colors, alpha 0..1) */
} VecRec;
static void vr_fill(void *ud, int layer, int clip, const float *segs, int nsegs, int even_odd, const plutovg_rec_paint_t *pt, const float box[4]);
static TgVecOp *vr_op(VecRec *R)
{
    if (R->bad) return NULL;
    if (R->nops >= TG_VEC_MAX_OPS) { R->bad = true; return NULL; }
    if (R->nops == R->opcap) {
        int nc = R->opcap ? R->opcap * 2 : 64;
        TgVecOp *no = (TgVecOp *)realloc(R->ops, (size_t)nc * sizeof(TgVecOp));
        if (!no) { R->bad = true; return NULL; }
        R->ops = no;
        R->opcap = nc;
    }
    TgVecOp *o = &R->ops[R->nops++];
    memset(o, 0, sizeof(*o));
    return o;
}
static uint32_t vr_tab(VecRec *R, const void *v, size_t n)
{
    if (R->bad) return 0;
    if (R->ntab + n > TG_VEC_MAX_TAB) { R->bad = true; return 0; }
    if (R->ntab + n > R->tabcap) {
        size_t nc = R->tabcap ? R->tabcap : 4096;
        while (nc < R->ntab + n) nc *= 2;
        float *nt = (float *)realloc(R->tab, nc * sizeof(float));
        if (!nt) { R->bad = true; return 0; }
        R->tab = nt;
        R->tabcap = nc;
    }
    uint32_t off = (uint32_t)R->ntab;
    memcpy(R->tab + R->ntab, v, n * sizeof(float));
    R->ntab += n;
    return off;
}
static void vr_box(VecRec *R, int layer, const float box[4], float out[4])
{
    float lw = (float)R->lay[layer][0], lh = (float)R->lay[layer][1];
    out[0] = fmaxf(floorf(box[0]), 0.0f);
    out[1] = fmaxf(floorf(box[1]), 0.0f);
    out[2] = fminf(ceilf(box[2]), lw);
    out[3] = fminf(ceilf(box[3]), lh);
}
static int vr_layer(void *ud, int w, int h)
{
    VecRec *R = (VecRec *)ud;
    if (R->nlayers >= TG_VEC_MAX_LAYERS || w <= 0 || h <= 0 || w > 4096 || h > 4096) { R->bad = true; return -1; }
    R->lay[R->nlayers][0] = (uint32_t)w;
    R->lay[R->nlayers][1] = (uint32_t)h;
    int k = R->nlayers++;
    if (k == 0 && R->has_bg) {
        /* (the root's background under what it draws: a fill of all of it first) */
        float a = (float)(R->bg[3] > 1.0 ? 1.0 : R->bg[3] < 0.0 ? 0.0 : R->bg[3]);
        float sg[16] = { 0, 0, (float)w, 0, (float)w, 0, (float)w, (float)h, (float)w, (float)h, 0, (float)h, 0, (float)h, 0, 0 };
        float bx[4] = { 0, 0, (float)w, (float)h };
        plutovg_rec_paint_t pt;
        memset(&pt, 0, sizeof pt);
        uint32_t A = (uint32_t)lroundf(a * 255.0f);
        pt.color = (A << 24) | ((uint32_t)lround(R->bg[0] / 255.0 * A) << 16) | ((uint32_t)lround(R->bg[1] / 255.0 * A) << 8) | (uint32_t)lround(R->bg[2] / 255.0 * A);
        if (A) vr_fill(R, 0, -1, sg, 4, 0, &pt, bx);
    }
    return k;
}
static void vr_fill(void *ud, int layer, int clip, const float *segs, int nsegs, int even_odd, const plutovg_rec_paint_t *pt, const float box[4])
{
    VecRec *R = (VecRec *)ud;
    if (layer < 0 || layer >= R->nlayers || nsegs <= 0) return;
    float b[4];
    vr_box(R, layer, box, b);
    if (b[2] <= b[0] || b[3] <= b[1]) return;
    TgVecOp *o = vr_op(R);
    if (!o) return;
    o->op = TG_VEC_FILL;
    o->layer = (uint32_t)layer;
    o->clip = clip < 0 ? TG_VEC_NO_CLIP : (uint32_t)clip;
    o->rule = even_odd ? 1 : 0;
    o->seg_off = vr_tab(R, segs, (size_t)nsegs * 4);
    o->seg_n = (uint32_t)nsegs;
    memcpy(o->box, b, sizeof b);
    if (pt->kind == 0) {
        o->paint = TG_VEC_SOLID;
        uint32_t c = pt->color;
        o->p[0] = (float)((c >> 16) & 255) / 255.0f;
        o->p[1] = (float)((c >> 8) & 255) / 255.0f;
        o->p[2] = (float)(c & 255) / 255.0f;
        o->p[3] = (float)(c >> 24) / 255.0f;
    } else if (pt->kind == 1 || pt->kind == 2) {
        o->paint = pt->kind == 1 ? TG_VEC_LINEAR : TG_VEC_RADIAL;
        o->src = vr_tab(R, pt->table, 1024);
        o->flags = (uint32_t)pt->spread | (pt->extended ? TG_VEC_EXTENDED : 0);
        memcpy(o->p, pt->m, 6 * sizeof(float));
        memcpy(o->p + 6, pt->v, 8 * sizeof(float));
    } else {
        o->paint = TG_VEC_TEXTURE;
        if (pt->layer >= 0) {
            if (pt->layer == layer || pt->layer >= R->nlayers) { R->nops--; return; }
            o->src = TG_VEC_SRC_LAYER | (uint32_t)pt->layer;
        } else o->src = (uint32_t)pt->image;
        o->flags = pt->tiled ? TG_VEC_TILED : 0;
        memcpy(o->p, pt->m, 6 * sizeof(float));
        o->p[6] = (float)pt->const_alpha;
    }
}
static int vr_clip(void *ud, int layer, int parent, const float *segs, int nsegs, int even_odd, const float box[4])
{
    VecRec *R = (VecRec *)ud;
    if (layer < 0 || layer >= R->nlayers || R->nclips >= TG_VEC_MAX_CLIPS) { R->bad = true; return -1; }
    TgVecOp *o = vr_op(R);
    if (!o) return -1;
    o->op = TG_VEC_CLIP;
    o->layer = (uint32_t)layer;
    o->clip = parent < 0 ? TG_VEC_NO_CLIP : (uint32_t)parent;
    o->rule = even_odd ? 1 : 0;
    o->out = (uint32_t)R->nclips;
    if (nsegs > 0) {
        o->seg_off = vr_tab(R, segs, (size_t)nsegs * 4);
        o->seg_n = (uint32_t)nsegs;
        vr_box(R, layer, box, o->box);
    }
    return R->nclips++;
}
static int vr_image(void *ud, const unsigned char *argb, int w, int h, int stride)
{
    VecRec *R = (VecRec *)ud;
    if (!R->put_image || !argb || w <= 0 || h <= 0) return -1;
    uint8_t *px = (uint8_t *)malloc((size_t)w * h * 4);
    if (!px) return -1;
    plutovg_convert_argb_to_rgba(px, argb, w, h, stride);
    int hd = R->put_image(R->ud, px, w, h);
    free(px);
    return hd;
}

/* (the recording's bytes: TgVec, the layers' sizes, the ops, the table; malloc'ed) */
static uint8_t *vr_blob(const VecRec *R, size_t *n_out)
{
    TgVec v = { (uint32_t)R->nops, (uint32_t)R->ntab, (uint32_t)R->nlayers, (uint32_t)R->nclips };
    size_t n = sizeof v + (size_t)R->nlayers * 8 + (size_t)R->nops * sizeof(TgVecOp) + R->ntab * sizeof(float);
    uint8_t *b = R->nops > 0 ? (uint8_t *)malloc(n) : NULL;
    if (!b) return NULL;
    uint8_t *p = b;
    memcpy(p, &v, sizeof v); p += sizeof v;
    memcpy(p, R->lay, (size_t)R->nlayers * 8); p += (size_t)R->nlayers * 8;
    memcpy(p, R->ops, (size_t)R->nops * sizeof(TgVecOp)); p += (size_t)R->nops * sizeof(TgVecOp);
    if (R->ntab) memcpy(p, R->tab, R->ntab * sizeof(float));
    *n_out = n;
    return b;
}
static uint64_t vr_hash(const uint8_t *b, size_t n)
{
    uint64_t hs = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { hs ^= b[i]; hs *= 1099511628211ull; }
    return hs;
}

__thread svg_vec_filter_fn svg_vec_filter_hook;
__thread svg_vec_mask_fn svg_vec_mask_hook;

int svg_render_put_fx(const SvgFxProg *P, int src, int w, int h)
{
    ImageCache *c = display_list_get_image_cache();
    if (!c || !P || P->nops <= 0 || src < 0) return -1;
    size_t len = sizeof(TgFx) + (size_t)P->nops * sizeof(TgFxOp) + (size_t)P->ntab * sizeof(float);
    uint8_t *blob = (uint8_t *)malloc(len);
    if (!blob) return -1;
    TgFx f = { (uint32_t)src, (uint32_t)P->nops, (uint32_t)P->ntab, 0 };
    memcpy(blob, &f, sizeof f);
    memcpy(blob + sizeof f, P->ops, (size_t)P->nops * sizeof(TgFxOp));
    if (P->ntab) memcpy(blob + sizeof f + (size_t)P->nops * sizeof(TgFxOp), P->tab, (size_t)P->ntab * sizeof(float));
    char key[80];
    snprintf(key, sizeof key, "cyber-svgfx:%016llx:%dx%d", (unsigned long long)vr_hash(blob, len), w, h);
    int hd = image_cache_put_fx(c, key, w, h, blob, len);
    free(blob);
    return hd;
}

/* (an element with a filter or a mask, recorded apart: plutosvg_rec_group) */
typedef struct { VecRec *R; plutovg_recorder_t rec; const plutovg_recorder_t *keep; } RecGroup;
static void *grp_begin(int w, int h)
{
    (void)w; (void)h;
    const VecRec *outer = plutovg_recorder ? (const VecRec *)plutovg_recorder->ud : NULL;
    RecGroup *g = (RecGroup *)calloc(1, sizeof(RecGroup));
    VecRec *R = g ? (VecRec *)calloc(1, sizeof(VecRec)) : NULL;
    if (!R) { free(g); return NULL; }
    R->put_image = outer ? outer->put_image : NULL;
    R->ud = outer ? outer->ud : NULL;
    g->R = R;
    plutovg_recorder_t rec = { R, vr_layer, vr_fill, vr_clip, vr_image };
    g->rec = rec;
    g->keep = plutovg_recorder;
    plutovg_recorder = &g->rec;
    return g;
}
static int grp_end(void *tok, const char *filter, const float box[4], int margin, const char *mask, const float fill[4],
                   const float stroke[4], const float view[4], const float space[4], int w, int h)
{
    RecGroup *g = (RecGroup *)tok;
    VecRec *R = g->R;
    plutovg_recorder = g->keep;
    int hd = -1;
    ImageCache *c = display_list_get_image_cache();
    if (c && w > 0 && h > 0 && !R->bad && R->nlayers > 0 && R->lay[0][0] == (uint32_t)w && R->lay[0][1] == (uint32_t)h) {
        /* (nothing drawn: an empty image still, for a filter that draws of itself) */
        if (R->nops == 0) {
            TgVecOp *o = vr_op(R);
            if (o) { o->op = TG_VEC_CLIP; o->layer = 0; o->clip = TG_VEC_NO_CLIP; o->out = (uint32_t)R->nclips++; }
        }
        size_t n = 0;
        uint8_t *b = R->bad ? NULL : vr_blob(R, &n);
        if (b) {
            char key[80];
            snprintf(key, sizeof key, "cyber-svggrp:%016llx:%dx%d", (unsigned long long)vr_hash(b, n), w, h);
            hd = image_cache_put_vec(c, key, w, h, b, n);
            free(b);
        }
        if (hd >= 0 && filter && svg_vec_filter_hook) { int h2 = svg_vec_filter_hook(filter, box, margin, w, h, hd); if (h2 >= 0) hd = h2; }
        if (hd >= 0 && mask && svg_vec_mask_hook) { int h2 = svg_vec_mask_hook(mask, fill, stroke, view, space, w, h, hd); if (h2 >= 0) hd = h2; }
    }
    free(R->ops);
    free(R->tab);
    free(R);
    free(g);
    return hd;
}
static const plutosvg_rec_group_t g_rec_group = { grp_begin, grp_end };

/* (an SVG image's own filters, as the GPU's ops: img_filter_hook's) */
static int img_vec_filter(const char *value, const float box[4], int margin, int w, int h, int src)
{
    if (!t_img_doc) return -1;
    SvgFilterEnv env = { t_img_doc, img_flt_prop, img_flt_color, NULL, NULL, NULL, { 0, 0, 0, 1 }, true, NULL, { (float)margin, (float)margin }, NULL, NULL };
    SvgFxProg *P = (SvgFxProg *)malloc(sizeof(SvgFxProg));
    if (!P) return -1;
    int hd = svg_filter_compile(&env, value, box, 16.0f, w, h, P) ? svg_render_put_fx(P, src, w, h) : -1;
    svg_filter_prog_free(P);
    free(P);
    return hd;
}

bool svg_render_vec(const char *data, size_t len, int w, int h, uint32_t current_color,
                    int (*put_image)(void *ud, const uint8_t *rgba, int w, int h), void *ud,
                    uint8_t **out, size_t *out_len, int *out_w, int *out_h)
{
    *out = NULL;
    *out_len = 0;
    *out_w = *out_h = 0;
    if (root_viewbox_empty(data, len)) return false;
    plutosvg_document_t *doc = w > 0 && h > 0 ? load_in(data, len, (float)w, (float)h) : load(data, len);
    if (!doc) return false;
    plutovg_color_t cc;
    plutovg_color_init_rgba8(&cc, (int)(current_color >> 24), (int)(current_color >> 16 & 0xFF),
                             (int)(current_color >> 8 & 0xFF), (int)(current_color & 0xFF));
    VecRec *R = (VecRec *)calloc(1, sizeof(VecRec));
    if (!R) { plutosvg_document_destroy(doc); return false; }
    R->put_image = put_image;
    R->ud = ud;
    plutovg_recorder_t rec = { R, vr_layer, vr_fill, vr_clip, vr_image };
    /* (the root's background first, under what it draws) */
    R->has_bg = root_background(data, len, R->bg);
    HtmlDocument *fdoc = NULL;
    plutosvg_filter_hook_t keep_hook = flt_begin(data, len, &fdoc);
    const plutovg_recorder_t *keep_rec = plutovg_recorder;
    plutovg_recorder = &rec;
    const plutosvg_rec_group_t *keep_grp = plutosvg_rec_group;
    plutosvg_rec_group = &g_rec_group;
    svg_vec_filter_fn keep_vf = svg_vec_filter_hook;
    if (fdoc) svg_vec_filter_hook = img_vec_filter;
    plutovg_surface_t *s = plutosvg_document_render_to_surface(doc, NULL, w > 0 ? w : -1, h > 0 ? h : -1,
                                                               &cc, NULL, NULL);
    plutovg_recorder = keep_rec;
    plutosvg_rec_group = keep_grp;
    svg_vec_filter_hook = keep_vf;
    flt_end(keep_hook, fdoc);
    plutosvg_document_destroy(doc);
    bool ok = s && !R->bad && R->nlayers > 0 && plutovg_surface_get_layer(s) == 0;
    int sw = s ? plutovg_surface_get_width(s) : 0, sh = s ? plutovg_surface_get_height(s) : 0;
    if (s) plutovg_surface_destroy(s);
    if (ok) {
        size_t n = 0;
        uint8_t *b = vr_blob(R, &n);
        if (b) {
            *out = b;
            *out_len = n;
            *out_w = sw;
            *out_h = sh;
        }
        ok = b != NULL;
    }
    free(R->ops);
    free(R->tab);
    free(R);
    return ok;
}
