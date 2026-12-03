/* The filter property's reference filters (Filter Effects 1): a <filter> element's
 * primitives, and the CSS filter functions, compiled to the ops the GPU process
 * runs (TG_IMAGE_FX, shaders/fx.frag) over what the box and its subtree painted:
 * each primitive's numbers worked out here, its pixels there. */
#include "svg_filter.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#define CB_STRTOD_MACRO
#include "cb_strtod.h"
#include <string.h>
#include <strings.h>

typedef struct {
    int ax, ay, aw, ah;   /* the area */
    float box[4];         /* the reference box: x y w h */
    float region[4];      /* the filter's region: x0 y0 x1 y1 */
    bool prim_bbox;       /* primitiveUnits = objectBoundingBox */
    float fs;
    const SvgFilterEnv *env;
} FCtx;

static float srgb_to_lin(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }


/* ---- attributes ---- */
static const char *attr(const FCtx *C, HtmlNode *n, const char *name, char *buf, size_t bn)
{
    return C->env->prop(C->env->ud, n, name, buf, bn);
}
static bool attr_num(const FCtx *C, HtmlNode *n, const char *name, double *v)
{
    char b[128];
    const char *s = attr(C, n, name, b, sizeof b);
    if (!s) return false;
    char *e;
    double d = strtod(s, &e);
    if (e == s) return false;
    *v = d;
    return true;
}
/* (one or two numbers) */
static int attr_nums2(const FCtx *C, HtmlNode *n, const char *name, double *a, double *b)
{
    char bf[128];
    const char *s = attr(C, n, name, bf, sizeof bf);
    if (!s) return 0;
    char *e;
    double d = strtod(s, &e);
    if (e == s) return -1;
    *a = d; *b = d;
    while (*e && (isspace((unsigned char)*e) || *e == ',')) e++;
    if (!*e) return 1;
    char *e2;
    double d2 = strtod(e, &e2);
    if (e2 == e) return -1;
    *b = d2;
    return 2;
}
static int attr_list(const FCtx *C, HtmlNode *n, const char *name, float *out, int cap)
{
    char bf[2048];
    const char *s = attr(C, n, name, bf, sizeof bf);
    if (!s) return -1;
    int k = 0;
    for (;;) {
        while (*s && (isspace((unsigned char)*s) || *s == ',')) s++;
        if (!*s || k >= cap) break;
        char *e;
        double d = strtod(s, &e);
        if (e == s) return -1;
        out[k++] = (float)d;
        s = e;
    }
    return k;
}
/* (a length of the filter's: number, or percent of base) */
static __thread double t_fl_fs = 16.0;   /* (the filter element's font size: its em) */
static bool frac_or_len(const char *s, double base, bool bbox_units, double *out)
{
    if (!s) return false;
    while (*s == ' ') s++;
    /* (calc() of a sum: each term as one alone) */
    if (!strncasecmp(s, "calc(", 5)) {
        const char *p = s + 5;
        double sum = 0.0;
        int sign = 1;
        for (;;) {
            while (*p == ' ') p++;
            char *e2;
            double d2 = strtod(p, &e2);
            if (e2 == p) return false;
            double v2;
            if (*e2 == '%') { v2 = d2 / 100.0 * base; e2++; }
            else {
                if (!strncasecmp(e2, "em", 2)) { d2 *= t_fl_fs; e2 += 2; }
                else if (!strncasecmp(e2, "px", 2)) e2 += 2;
                v2 = bbox_units ? d2 * base : d2;
            }
            sum += sign * v2;
            p = e2;
            while (*p == ' ') p++;
            if (*p == '+') sign = 1;
            else if (*p == '-') sign = -1;
            else break;
            p++;
        }
        if (*p != ')') return false;
        *out = sum;
        return true;
    }
    char *e;
    double d = strtod(s, &e);
    if (e == s) return false;
    if (*e == '%') { *out = d / 100.0 * base; return true; }
    /* (a length with a unit: resolved, then as any number) */
    if (!strncasecmp(e, "em", 2)) d *= t_fl_fs;
    *out = bbox_units ? d * base : d;
    return true;
}

/* (user space's percentages: of the viewport, an SVG element's surface; 0: the box's) */
static __thread double t_vpw, t_vph;
static bool color_interp_linear(const FCtx *C, HtmlNode *n, HtmlNode *filter)
{
    char b[64];
    const char *s = attr(C, n, "color-interpolation-filters", b, sizeof b);
    if ((!s || !strcasecmp(s, "auto") || !strcasecmp(s, "inherit")) && filter) s = attr(C, filter, "color-interpolation-filters", b, sizeof b);
    return !(s && !strcasecmp(s, "sRGB"));
}

static int blend_mode_of(const char *s)
{
    static const char *const nm[] = { "normal", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn",
                                      "hard-light", "soft-light", "difference", "exclusion", "hue", "saturation", "color", "luminosity" };
    if (s) for (int k = 0; k < 16; k++) if (!strcasecmp(s, nm[k])) return k;
    return 0;
}

static void hue_matrix(float deg, float *m)
{
    float r = deg * 3.14159265f / 180.0f, cs = cosf(r), sn = sinf(r);
    float v[20] = { 0.213f + cs * 0.787f - sn * 0.213f, 0.715f - cs * 0.715f - sn * 0.715f, 0.072f - cs * 0.072f + sn * 0.928f, 0, 0,
                    0.213f - cs * 0.213f + sn * 0.143f, 0.715f + cs * 0.285f + sn * 0.140f, 0.072f - cs * 0.072f - sn * 0.283f, 0, 0,
                    0.213f - cs * 0.213f - sn * 0.787f, 0.715f - cs * 0.715f + sn * 0.715f, 0.072f + cs * 0.928f + sn * 0.072f, 0, 0,
                    0, 0, 0, 1, 0 };
    memcpy(m, v, sizeof v);
}
static void sat_matrix(float s, float *m)
{
    float v[20] = { 0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0, 0,
                    0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s, 0, 0,
                    0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s, 0, 0,
                    0, 0, 0, 1, 0 };
    memcpy(m, v, sizeof v);
}

/* (feComponentTransfer: a channel's function as a 1024 entry table) */
static void transfer_table(const FCtx *C, HtmlNode *fn, float *lut)
{
    char b[64];
    const char *ty = attr(C, fn, "type", b, sizeof b);
    int kind = !ty ? 0 : !strcasecmp(ty, "table") ? 1 : !strcasecmp(ty, "discrete") ? 2 : !strcasecmp(ty, "linear") ? 3 : !strcasecmp(ty, "gamma") ? 4 : 0;
    float tv[256];
    int tn = attr_list(C, fn, "tableValues", tv, 256);
    double slope = 1, inter = 0, amp = 1, exp_ = 1, off = 0;
    attr_num(C, fn, "slope", &slope); attr_num(C, fn, "intercept", &inter);
    attr_num(C, fn, "amplitude", &amp); attr_num(C, fn, "exponent", &exp_); attr_num(C, fn, "offset", &off);
    for (int i = 0; i < 1024; i++) {
        float c = (float)i / 1023.0f, o = c;
        if (kind == 1 && tn > 0) {
            if (tn == 1) o = tv[0];
            else {
                float f = c * (tn - 1);
                int k = (int)f;
                if (k >= tn - 1) o = tv[tn - 1];
                else o = tv[k] + (f - k) * (tv[k + 1] - tv[k]);
            }
        } else if (kind == 2 && tn > 0) {
            int k = (int)(c * tn);
            if (k >= tn) k = tn - 1;
            o = tv[k];
        } else if (kind == 3) o = (float)(slope * c + inter);
        else if (kind == 4) o = (float)(amp * pow(c, exp_) + off);
        lut[i] = clamp01(o);
    }
}

/* (Perlin noise, the specification's reference code) */
#define T_BSIZE 0x100
#define T_BM 0xff
#define T_PERLIN_N 0x1000
typedef struct { int lat[T_BSIZE + T_BSIZE + 2]; double grad[4][T_BSIZE + T_BSIZE + 2][2]; } TurbT;
static long t_random(long seed)
{
    long result = 16807 * (seed % 127773) - 2836 * (seed / 127773);
    if (result <= 0) result += 2147483647;
    return result;
}
static void t_init(TurbT *T, long seed)
{
    double s;
    int i, j, k;
    if (seed <= 0) seed = -(seed % (2147483647 - 1)) + 1;
    if (seed > 2147483646) seed = 2147483646;
    for (k = 0; k < 4; k++)
        for (i = 0; i < T_BSIZE; i++) {
            T->lat[i] = i;
            for (j = 0; j < 2; j++) {
                seed = t_random(seed);
                T->grad[k][i][j] = (double)(((seed) % (T_BSIZE + T_BSIZE)) - T_BSIZE) / T_BSIZE;
            }
            s = sqrt(T->grad[k][i][0] * T->grad[k][i][0] + T->grad[k][i][1] * T->grad[k][i][1]);
            T->grad[k][i][0] /= s;
            T->grad[k][i][1] /= s;
        }
    while (--i) {
        k = T->lat[i];
        seed = t_random(seed);
        T->lat[i] = T->lat[j = seed % T_BSIZE];
        T->lat[j] = k;
    }
    for (i = 0; i < T_BSIZE + 2; i++) {
        T->lat[T_BSIZE + i] = T->lat[i];
        for (k = 0; k < 4; k++)
            for (j = 0; j < 2; j++) T->grad[k][T_BSIZE + i][j] = T->grad[k][i][j];
    }
}
/* ---- the graph ---- */
#define FMAX_NAMED 128

static __thread bool t_flood_taint;
static void flood_of(const FCtx *C, HtmlNode *n, const char *cprop, const char *oprop, bool lin, float *out)
{
    char b[128];
    double rgba[4] = { 0, 0, 0, 1 };
    const char *cs = attr(C, n, cprop, b, sizeof b);
    /* (currentcolor: the element's color, the box's without one; marks it tainted) */
    bool cc_in = false;
    if (cs) {
        size_t nl = strlen(cs);
        for (size_t q = 0; q + 12 <= nl && !cc_in; q++) cc_in = !strncasecmp(cs + q, "currentcolor", 12);
    }
    if (cc_in) t_flood_taint = true;
    if (cs && !strcasecmp(cs, "currentcolor")) {
        char c2[128];
        const char *own = attr(C, n, "color", c2, sizeof c2);
        memcpy(rgba, C->env->current, sizeof rgba);
        if (own && C->env->color) C->env->color(C->env->ud, own, rgba);
        t_flood_taint = true;
    } else if (cs && C->env->color) C->env->color(C->env->ud, cs, rgba);
    double op = 1.0;
    {
        char ob[64];
        const char *os = attr(C, n, oprop, ob, sizeof ob);
        if (os) { char *e; double d = strtod(os, &e); if (e != os) op = *e == '%' ? d / 100.0 : d; }
    }
    float a = clamp01((float)(rgba[3] * op));
    for (int k = 0; k < 3; k++) {
        float c = clamp01((float)rgba[k]);
        if (lin) c = srgb_to_lin(c);
        out[k] = c * a;
    }
    out[3] = a;
}

/* ---- the function list ---- */
void svg_filter_region(const SvgFilterEnv *env, HtmlNode *flt, const float box[4], float out[4])
{
    char b[64];
    FCtx C0;
    memset(&C0, 0, sizeof C0);
    C0.env = env;
    const char *fu = attr(&C0, flt, "filterUnits", b, sizeof b);
    bool user = fu && !strcasecmp(fu, "userSpaceOnUse");
    double x = -0.1, y = -0.1, w = 1.2, h = 1.2;
    if (user) {
        x = -0.1 * box[2]; y = -0.1 * box[3]; w = 1.2 * box[2]; h = 1.2 * box[3];
    } else { x *= box[2]; y *= box[3]; w *= box[2]; h *= box[3]; }
    char xb[64];
    double v;
    const char *a;
    t_fl_fs = 16.0;
    a = attr(&C0, flt, "font-size", xb, sizeof xb);
    if (a) { double f_ = strtod(a, NULL); if (f_ > 0.0) t_fl_fs = f_; }
    double pw = user && env->user_zero && t_vpw > 0 ? t_vpw : box[2], ph = user && env->user_zero && t_vph > 0 ? t_vph : box[3];
    a = attr(&C0, flt, "x", xb, sizeof xb); if (a && frac_or_len(a, user ? pw : box[2], !user, &v)) x = v;
    a = attr(&C0, flt, "y", xb, sizeof xb); if (a && frac_or_len(a, user ? ph : box[3], !user, &v)) y = v;
    a = attr(&C0, flt, "width", xb, sizeof xb); if (a && frac_or_len(a, user ? pw : box[2], !user, &v)) w = v;
    a = attr(&C0, flt, "height", xb, sizeof xb); if (a && frac_or_len(a, user ? ph : box[3], !user, &v)) h = v;
    /* (lengths in user space: from its origin; fractions of the box from the box) */
    if (user && env->user_zero) { out[0] = (float)x + env->origin[0]; out[1] = (float)y + env->origin[1]; }
    else { out[0] = (float)(box[0] + x); out[1] = (float)(box[1] + y); }
    out[2] = out[0] + (float)w; out[3] = out[1] + (float)h;
}

static float parse_amt(const char *s, const char *e, double dflt)
{
    (void)e;
    char *end;
    double d = strtod(s, &end);
    if (end == s) return (float)dflt;
    if (*end == '%') d /= 100.0;
    return (float)d;
}
static void fn_matrix_of(const char *name, float a, float *m)
{
    float id[20] = { 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0 };
    memcpy(m, id, sizeof id);
    if (!strcmp(name, "grayscale")) {
        if (a > 1) a = 1;
        float s = 1 - a;
        float v[20] = { 0.2126f + 0.7874f * s, 0.7152f - 0.7152f * s, 0.0722f - 0.0722f * s, 0, 0,
                        0.2126f - 0.2126f * s, 0.7152f + 0.2848f * s, 0.0722f - 0.0722f * s, 0, 0,
                        0.2126f - 0.2126f * s, 0.7152f - 0.7152f * s, 0.0722f + 0.9278f * s, 0, 0,
                        0, 0, 0, 1, 0 };
        memcpy(m, v, sizeof v);
    } else if (!strcmp(name, "sepia")) {
        if (a > 1) a = 1;
        float s = 1 - a;
        float v[20] = { 0.393f + 0.607f * s, 0.769f - 0.769f * s, 0.189f - 0.189f * s, 0, 0,
                        0.349f - 0.349f * s, 0.686f + 0.314f * s, 0.168f - 0.168f * s, 0, 0,
                        0.272f - 0.272f * s, 0.534f - 0.534f * s, 0.131f + 0.869f * s, 0, 0,
                        0, 0, 0, 1, 0 };
        memcpy(m, v, sizeof v);
    } else if (!strcmp(name, "saturate")) sat_matrix(a, m);
    else if (!strcmp(name, "hue-rotate")) hue_matrix(a, m);
    else if (!strcmp(name, "invert")) {
        if (a > 1) a = 1;
        float k = 1 - 2 * a;
        m[0] = k; m[4] = a; m[6] = k; m[9] = a; m[12] = k; m[14] = a;
    } else if (!strcmp(name, "opacity")) { if (a > 1) a = 1; m[18] = a; }
    else if (!strcmp(name, "brightness")) { m[0] = a; m[6] = a; m[12] = a; }
    else if (!strcmp(name, "contrast")) { float i = 0.5f * (1 - a); m[0] = a; m[4] = i; m[6] = a; m[9] = i; m[12] = a; m[14] = i; }
}

/* The next function of a filter list: name (lowercase, up to '(') and its argument text. */
static const char *next_fn(const char *p, char *name, size_t nn, char *arg, size_t an)
{
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return NULL;
    const char *op = strchr(p, '(');
    if (!op) return NULL;
    size_t l = (size_t)(op - p);
    if (l >= nn) l = nn - 1;
    for (size_t i = 0; i < l; i++) name[i] = (char)tolower((unsigned char)p[i]);
    name[l] = 0;
    const char *c = op + 1;
    int d = 1;
    while (*c && d) { if (*c == '(') d++; else if (*c == ')') d--; if (d) c++; }
    l = (size_t)(c - op - 1);
    if (l >= an) l = an - 1;
    memcpy(arg, op + 1, l);
    arg[l] = 0;
    return *c ? c + 1 : c;
}

_Thread_local bool svg_filter_in_ext;

/* ---- the filter as ops the GPU runs (TG_IMAGE_FX) ----
 * The same graph as run_filter and svg_filter_apply above, each primitive's
 * numbers worked out the same way, but as ops over references: an op's
 * result, the source, or one of the tab's images; the GPU process runs them
 * (gpu_vk.c vk_texture_fx, shaders/fx.frag). */

typedef struct { uint32_t in; bool lin; float sr[4]; bool taint; } FRef;

static int fx_emit(SvgFxProg *P, uint32_t op, uint32_t in1, uint32_t in2, bool lin, const float sub[4])
{
    if (P->nops >= TG_FX_MAX_OPS) { P->overflow = true; return -1; }
    TgFxOp *o = &P->ops[P->nops];
    memset(o, 0, sizeof(*o));
    o->op = op;
    o->in1 = in1;
    o->in2 = in2;
    o->lin = lin ? 1 : 0;
    memcpy(o->sub, sub, 4 * sizeof(float));
    return P->nops++;
}
static uint32_t fx_res(int k) { return k >= 0 ? TG_FX_IN_RESULT + (uint32_t)k : TG_FX_IN_NONE; }
static bool fx_tab(SvgFxProg *P, TgFxOp *o, const float *v, int n)
{
    if (!o || n <= 0) return false;
    if (P->ntab + n > TG_FX_MAX_TAB) { P->overflow = true; return false; }
    if (P->ntab + n > P->tabcap) {
        int nc = P->tabcap ? P->tabcap : 4096;
        while (nc < P->ntab + n) nc *= 2;
        float *nt = (float *)realloc(P->tab, (size_t)nc * sizeof(float));
        if (!nt) { P->overflow = true; return false; }
        P->tab = nt;
        P->tabcap = nc;
    }
    o->tab_off = (uint32_t)P->ntab;
    o->tab_n = (uint32_t)n;
    memcpy(P->tab + P->ntab, v, (size_t)n * sizeof(float));
    P->ntab += n;
    return true;
}
/* (a color matrix op over in) */
static int fx_matrix(SvgFxProg *P, uint32_t in, bool lin, const float sub[4], const float m[20])
{
    int k = fx_emit(P, TG_FX_MATRIX, in, TG_FX_IN_NONE, lin, sub);
    if (k >= 0) memcpy(P->ops[k].p, m, 20 * sizeof(float));
    return k;
}
/* (only its alpha: as SourceAlpha is of the source) */
static int fx_alpha_of(SvgFxProg *P, uint32_t in, bool lin, const float sub[4])
{
    static const float m[20] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
    if (in == TG_FX_IN_SOURCE) return -2;   /* (the source's own: an input of its own) */
    return fx_matrix(P, in, lin, sub, m);
}
/* (a shadow of in: offset, its alpha alone, blurred, colored c (straight), over which in) */
static int fx_shadow(SvgFxProg *P, FRef I, bool lin, const float sub[4], double dx, double dy, double sx, double sy, const float c[4])
{
    int o1 = fx_emit(P, TG_FX_OFFSET, I.in, TG_FX_IN_NONE, I.lin, sub);
    if (o1 < 0) return -1;
    P->ops[o1].p[0] = (float)lround(dx);
    P->ops[o1].p[1] = (float)lround(dy);
    static const float am[20] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
    int o2 = fx_matrix(P, fx_res(o1), lin, sub, am);
    int o3 = fx_emit(P, TG_FX_BLUR, fx_res(o2), TG_FX_IN_NONE, lin, sub);
    if (o3 < 0) return -1;
    P->ops[o3].p[0] = (float)(sx > 0 ? sx : 0);
    P->ops[o3].p[1] = (float)(sy > 0 ? sy : 0);
    float cm[20] = { 0, 0, 0, 0, c[0], 0, 0, 0, 0, c[1], 0, 0, 0, 0, c[2], 0, 0, 0, c[3], 0 };
    int o4 = fx_matrix(P, fx_res(o3), lin, sub, cm);
    return fx_emit(P, TG_FX_OVER, I.in, fx_res(o4), lin, sub);
}

/* The filter element's graph on input src (its result in *out; false: no such filter, as if none). */
static bool compile_filter(FCtx *C0, HtmlNode *flt, const FRef *src, FRef *out, SvgFxProg *P)
{
    FCtx CC = *C0, *C = &CC;
    const SvgFilterEnv *env = C->env;
    char b2[64];
    const char *pu = attr(C, flt, "primitiveUnits", b2, sizeof b2);
    C->prim_bbox = pu && !strcasecmp(pu, "objectBoundingBox");
    svg_filter_region(env, flt, C->box, C->region);
    struct { const char *name; FRef r; } named[FMAX_NAMED];
    int nnamed = 0;
    FRef prev = *src, alpha_src = { 0 };
    bool have_prev = false, have_alpha = false, any = false;
    HtmlDocument *doc = env->doc;
    float whole[4] = { 0, 0, (float)C->aw, (float)C->ah };
#define FIN_OF(attrname, var)                                                                                           \
    FRef var = have_prev ? prev : *src;                                                                                 \
    {                                                                                                                   \
        char inb[128];                                                                                                  \
        const char *ins = attr(C, n, attrname, inb, sizeof inb);                                                        \
        if (ins) {                                                                                                      \
            if (!strcmp(ins, "SourceGraphic")) var = *src;                                                              \
            else if (!strcmp(ins, "SourceAlpha")) {                                                                     \
                if (!have_alpha) {                                                                                      \
                    alpha_src = *src;                                                                                   \
                    int ka = fx_alpha_of(P, src->in, src->lin, whole);                                                   \
                    alpha_src.in = ka == -2 ? TG_FX_IN_SOURCE_ALPHA : fx_res(ka);                                       \
                    memcpy(alpha_src.sr, C->region, sizeof C->region);                                                  \
                    have_alpha = true;                                                                                  \
                }                                                                                                       \
                var = alpha_src;                                                                                        \
            } else if (!strcmp(ins, "BackgroundImage") || !strcmp(ins, "BackgroundAlpha") || !strcmp(ins, "FillPaint") || !strcmp(ins, "StrokePaint")) { \
                var.in = TG_FX_IN_NONE; var.lin = false; var.taint = true;                                              \
                memcpy(var.sr, C->region, sizeof C->region);                                                            \
            } else {                                                                                                    \
                for (int q = nnamed - 1; q >= 0; q--)                                                                   \
                    if (!strcmp(named[q].name, ins)) { var = named[q].r; break; }                                       \
            }                                                                                                           \
        }                                                                                                               \
    }                                                                                                                   \
    prim_taint = prim_taint || var.taint;
    for (HtmlNode *n = html_node_first_child(doc, flt); n && !P->overflow; n = html_node_next_sibling(doc, n)) {
        if (n->type != HTML_NODE_ELEMENT || !n->tag_name) continue;
        const char *tag = n->tag_name;
        if (strncasecmp(tag, "fe", 2)) continue;
        bool lin = color_interp_linear(C, n, flt);
        float sr[4] = { C->region[0], C->region[1], C->region[2], C->region[3] };
        {
            char xb[64];
            double bx = C->prim_bbox || !env->user_zero ? C->box[0] : env->origin[0], by = C->prim_bbox || !env->user_zero ? C->box[1] : env->origin[1], bw = C->box[2], bh = C->box[3], v;
            const char *a;
            double fw = env->user_zero && t_vpw > 0 ? t_vpw : bw, fh = env->user_zero && t_vph > 0 ? t_vph : bh;
            a = attr(C, n, "x", xb, sizeof xb);
            if (a && frac_or_len(a, C->prim_bbox ? bw : fw, C->prim_bbox, &v)) sr[0] = (float)(bx + v);
            double x0set = sr[0];
            a = attr(C, n, "y", xb, sizeof xb);
            if (a && frac_or_len(a, C->prim_bbox ? bh : fh, C->prim_bbox, &v)) sr[1] = (float)(by + v);
            double y0set = sr[1];
            a = attr(C, n, "width", xb, sizeof xb);
            if (a && frac_or_len(a, C->prim_bbox ? bw : fw, C->prim_bbox, &v)) sr[2] = (float)(x0set + v);
            a = attr(C, n, "height", xb, sizeof xb);
            if (a && frac_or_len(a, C->prim_bbox ? bh : fh, C->prim_bbox, &v)) sr[3] = (float)(y0set + v);
        }
        /* (what it draws: its subregion within the filter's region) */
        float sub[4] = { fmaxf(sr[0], C->region[0]), fmaxf(sr[1], C->region[1]), fminf(sr[2], C->region[2]), fminf(sr[3], C->region[3]) };
        double sb = C->prim_bbox ? 1.0 : 0.0;
        double uw = sb ? C->box[2] : 1.0, uh = sb ? C->box[3] : 1.0;
        bool lin_out = lin, prim_taint = false;
        t_flood_taint = false;
        int k = -1;
        if (!strcasecmp(tag, "feFlood")) {
            float c[4];
            flood_of(C, n, "flood-color", "flood-opacity", lin, c);
            k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
            if (k >= 0) memcpy(P->ops[k].p, c, sizeof c);
        } else if (!strcasecmp(tag, "feOffset")) {
            FIN_OF("in", I);
            double dx = 0, dy = 0;
            attr_num(C, n, "dx", &dx); attr_num(C, n, "dy", &dy);
            k = fx_emit(P, TG_FX_OFFSET, I.in, TG_FX_IN_NONE, I.lin, sub);
            if (k >= 0) { P->ops[k].p[0] = (float)lround(dx * uw); P->ops[k].p[1] = (float)lround(dy * uh); }
            lin_out = I.lin;
        } else if (!strcasecmp(tag, "feGaussianBlur")) {
            FIN_OF("in", I);
            double sx = 0, sy = 0;
            int got = attr_nums2(C, n, "stdDeviation", &sx, &sy);
            if (got >= 0 && sx >= 0 && sy >= 0 && got > 0) {
                k = fx_emit(P, TG_FX_BLUR, I.in, TG_FX_IN_NONE, lin, sub);
                if (k >= 0) { P->ops[k].p[0] = (float)(sx * uw); P->ops[k].p[1] = (float)(sy * uh); }
            } else if (got < 0 || sx < 0 || sy < 0) k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
            else { k = fx_emit(P, TG_FX_COPY, I.in, TG_FX_IN_NONE, I.lin, sub); lin_out = I.lin; }
        } else if (!strcasecmp(tag, "feColorMatrix")) {
            FIN_OF("in", I);
            char tb[64];
            const char *ty = attr(C, n, "type", tb, sizeof tb);
            float m[20] = { 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0 };
            float vals[20];
            int nv = attr_list(C, n, "values", vals, 20);
            if (ty && !strcasecmp(ty, "saturate")) sat_matrix(nv >= 1 ? vals[0] : 1.0f, m);
            else if (ty && !strcasecmp(ty, "hueRotate")) hue_matrix(nv >= 1 ? vals[0] : 0.0f, m);
            else if (ty && !strcasecmp(ty, "luminanceToAlpha")) {
                float v[20] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.2125f, 0.7154f, 0.0721f, 0, 0 };
                memcpy(m, v, sizeof v);
            } else if (nv == 20) memcpy(m, vals, sizeof m);
            k = fx_matrix(P, I.in, lin, sub, m);
        } else if (!strcasecmp(tag, "feComponentTransfer")) {
            FIN_OF("in", I);
            static __thread float lut[4][1024];
            for (int q = 0; q < 4; q++) for (int i = 0; i < 1024; i++) lut[q][i] = (float)i / 1023.0f;
            for (HtmlNode *f = html_node_first_child(doc, n); f; f = html_node_next_sibling(doc, f)) {
                if (!f->tag_name) continue;
                int ch = !strcasecmp(f->tag_name, "feFuncR") ? 0 : !strcasecmp(f->tag_name, "feFuncG") ? 1 : !strcasecmp(f->tag_name, "feFuncB") ? 2 : !strcasecmp(f->tag_name, "feFuncA") ? 3 : -1;
                if (ch >= 0) transfer_table(C, f, lut[ch]);
            }
            k = fx_emit(P, TG_FX_TRANSFER, I.in, TG_FX_IN_NONE, lin, sub);
            if (k >= 0) fx_tab(P, &P->ops[k], &lut[0][0], 4 * 1024);
        } else if (!strcasecmp(tag, "feBlend") || !strcasecmp(tag, "feComposite")) {
            FIN_OF("in", I1);
            FIN_OF("in2", I2);
            char mb[64];
            bool is_blend = !strcasecmp(tag, "feBlend");
            int mode = is_blend ? blend_mode_of(attr(C, n, "mode", mb, sizeof mb)) : 0;
            const char *ops = is_blend ? NULL : attr(C, n, "operator", mb, sizeof mb);
            int op = !ops ? 0 : !strcasecmp(ops, "in") ? 1 : !strcasecmp(ops, "out") ? 2 : !strcasecmp(ops, "atop") ? 3 : !strcasecmp(ops, "xor") ? 4 :
                     !strcasecmp(ops, "lighter") ? 5 : !strcasecmp(ops, "arithmetic") ? 6 : 0;
            double k1 = 0, k2 = 0, k3 = 0, k4 = 0;
            if (op == 6) { attr_num(C, n, "k1", &k1); attr_num(C, n, "k2", &k2); attr_num(C, n, "k3", &k3); attr_num(C, n, "k4", &k4); }
            k = fx_emit(P, is_blend ? TG_FX_BLEND : TG_FX_COMPOSITE, I1.in, I2.in, lin, sub);
            if (k >= 0) {
                P->ops[k].p[0] = (float)(is_blend ? mode : op);
                P->ops[k].p[1] = (float)k1; P->ops[k].p[2] = (float)k2; P->ops[k].p[3] = (float)k3; P->ops[k].p[4] = (float)k4;
            }
        } else if (!strcasecmp(tag, "feMerge")) {
            int acc = -1;
            for (HtmlNode *mn = html_node_first_child(doc, n); mn && !P->overflow; mn = html_node_next_sibling(doc, mn)) {
                if (!mn->tag_name || strcasecmp(mn->tag_name, "feMergeNode")) continue;
                HtmlNode *keep = n;
                n = mn;
                FIN_OF("in", I);
                n = keep;
                acc = fx_emit(P, TG_FX_OVER, I.in, fx_res(acc), lin, whole);
            }
            if (acc < 0) k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
            else { k = acc; memcpy(P->ops[k].sub, sub, sizeof sub); }
        } else if (!strcasecmp(tag, "feMorphology")) {
            FIN_OF("in", I);
            double rx = 0, ry = 0;
            int got = attr_nums2(C, n, "radius", &rx, &ry);
            char ob[32];
            const char *ops = attr(C, n, "operator", ob, sizeof ob);
            bool dil = ops && !strcasecmp(ops, "dilate");
            int rxi = (int)(rx * uw + 0.5), ryi = (int)(ry * uh + 0.5);
            if (got >= 0 && rx >= 0 && ry >= 0 && (rxi > 0 || ryi > 0)) {
                k = fx_emit(P, TG_FX_MORPH, I.in, TG_FX_IN_NONE, lin, sub);
                if (k >= 0) { P->ops[k].p[0] = (float)rxi; P->ops[k].p[1] = (float)ryi; P->ops[k].p[2] = dil ? 1.0f : 0.0f; }
            } else if (got >= 0 && rx >= 0 && ry >= 0) { k = fx_emit(P, TG_FX_COPY, I.in, TG_FX_IN_NONE, I.lin, sub); lin_out = I.lin; }
            else k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
        } else if (!strcasecmp(tag, "feTile")) {
            FIN_OF("in", I);
            k = fx_emit(P, TG_FX_TILE, I.in, TG_FX_IN_NONE, I.lin, sub);
            if (k >= 0) {
                P->ops[k].p[0] = I.sr[0] - (float)C->ax; P->ops[k].p[1] = I.sr[1] - (float)C->ay;
                P->ops[k].p[2] = I.sr[2] - I.sr[0]; P->ops[k].p[3] = I.sr[3] - I.sr[1];
            }
            lin_out = I.lin;
        } else if (!strcasecmp(tag, "feDropShadow")) {
            FIN_OF("in", I);
            double dx = 2, dy = 2, sx = 2, sy = 2;
            attr_num(C, n, "dx", &dx); attr_num(C, n, "dy", &dy);
            attr_nums2(C, n, "stdDeviation", &sx, &sy);
            float c[4];
            flood_of(C, n, "flood-color", "flood-opacity", lin, c);
            float cs[4] = { c[3] > 0 ? c[0] / c[3] : 0, c[3] > 0 ? c[1] / c[3] : 0, c[3] > 0 ? c[2] / c[3] : 0, c[3] };
            k = fx_shadow(P, I, lin, sub, dx * uw, dy * uh, sx * uw, sy * uh, cs);
        } else if (!strcasecmp(tag, "feDisplacementMap")) {
            FIN_OF("in", I1);
            FIN_OF("in2", I2);
            double scale = 0;
            attr_num(C, n, "scale", &scale);
            char cb[16];
            const char *xs = attr(C, n, "xChannelSelector", cb, sizeof cb);
            int xc = !xs ? 3 : *xs == 'R' ? 0 : *xs == 'G' ? 1 : *xs == 'B' ? 2 : 3;
            const char *ys = attr(C, n, "yChannelSelector", cb, sizeof cb);
            int yc = !ys ? 3 : *ys == 'R' ? 0 : *ys == 'G' ? 1 : *ys == 'B' ? 2 : 3;
            if (I2.taint) k = fx_emit(P, TG_FX_COPY, I1.in, TG_FX_IN_NONE, lin, sub);   /* (a tainted map: no displacement) */
            else {
                k = fx_emit(P, TG_FX_DISPLACE, I1.in, I2.in, lin, sub);
                if (k >= 0) { P->ops[k].p[0] = (float)(scale * uw); P->ops[k].p[1] = (float)(scale * uh); P->ops[k].p[2] = (float)xc; P->ops[k].p[3] = (float)yc; }
            }
        } else if (!strcasecmp(tag, "feConvolveMatrix")) {
            FIN_OF("in", I);
            double ox = 3, oy = 3;
            attr_nums2(C, n, "order", &ox, &oy);
            int ow = (int)ox, oh = (int)oy;
            float km[256];
            int kn = attr_list(C, n, "kernelMatrix", km, 256);
            double div = 0, bias = 0, tx = ow / 2, ty = oh / 2;
            bool hasdiv = attr_num(C, n, "divisor", &div);
            attr_num(C, n, "bias", &bias);
            attr_num(C, n, "targetX", &tx); attr_num(C, n, "targetY", &ty);
            char eb[32], pb[32];
            const char *em = attr(C, n, "edgeMode", eb, sizeof eb), *pa = attr(C, n, "preserveAlpha", pb, sizeof pb);
            bool preserve = pa && !strcasecmp(pa, "true");
            int edge = !em ? 0 : !strcasecmp(em, "wrap") ? 1 : !strcasecmp(em, "none") ? 2 : 0;
            if (!hasdiv || div == 0) { div = 0; for (int q = 0; q < kn; q++) div += km[q]; if (div == 0) div = 1; }
            if (kn == ow * oh && ow > 0 && oh > 0) {
                int ex0 = (int)ceilf(sr[0] - (float)C->ax - 0.5f), ey0 = (int)ceilf(sr[1] - (float)C->ay - 0.5f);
                int ex1 = (int)ceilf(sr[2] - (float)C->ax - 0.5f), ey1 = (int)ceilf(sr[3] - (float)C->ay - 0.5f);
                if (ex0 < 0) ex0 = 0;
                if (ey0 < 0) ey0 = 0;
                if (ex1 > C->aw) ex1 = C->aw;
                if (ey1 > C->ah) ey1 = C->ah;
                if (ex1 <= ex0 || ey1 <= ey0) { ex0 = 0; ey0 = 0; ex1 = C->aw; ey1 = C->ah; }
                k = fx_emit(P, TG_FX_CONVOLVE, I.in, TG_FX_IN_NONE, lin, sub);
                if (k >= 0) {
                    float *pp = P->ops[k].p;
                    pp[0] = (float)ow; pp[1] = (float)oh; pp[2] = (float)(int)tx; pp[3] = (float)(int)ty; pp[4] = (float)div; pp[5] = (float)bias;
                    pp[6] = (float)edge; pp[7] = preserve ? 1.0f : 0.0f; pp[8] = (float)ex0; pp[9] = (float)ey0; pp[10] = (float)ex1; pp[11] = (float)ey1;
                    fx_tab(P, &P->ops[k], km, kn);
                }
            } else k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
        } else if (!strcasecmp(tag, "feTurbulence")) {
            double fx = 0, fy = 0, oct = 1, seed = 0;
            attr_nums2(C, n, "baseFrequency", &fx, &fy);
            if (fx < 0 || fy < 0) fx = fy = 0;
            attr_num(C, n, "numOctaves", &oct);
            attr_num(C, n, "seed", &seed);
            char tb[32], sb2[32];
            const char *ty = attr(C, n, "type", tb, sizeof tb), *st = attr(C, n, "stitchTiles", sb2, sizeof sb2);
            bool fractal = ty && !strcasecmp(ty, "fractalNoise"), stitch = st && !strcasecmp(st, "stitch");
            TurbT *T = (TurbT *)malloc(sizeof(TurbT));
            float *tv = (float *)malloc((size_t)(514 + 4 * 514 * 2) * sizeof(float));
            k = fx_emit(P, TG_FX_TURBULENCE, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
            if (T && tv && k >= 0) {
                /* (the lattice and gradients of the seed, the specification's: the GPU looks them up) */
                t_init(T, (long)floor(seed + 0.5));
                for (int i = 0; i < 514; i++) tv[i] = (float)T->lat[i];
                for (int ch = 0; ch < 4; ch++)
                    for (int i = 0; i < 514; i++) { tv[514 + (ch * 514 + i) * 2] = (float)T->grad[ch][i][0]; tv[514 + (ch * 514 + i) * 2 + 1] = (float)T->grad[ch][i][1]; }
                float *pp = P->ops[k].p;
                pp[0] = (float)fx; pp[1] = (float)fy; pp[2] = (float)oct; pp[3] = fractal ? 1.0f : 0.0f; pp[4] = stitch ? 1.0f : 0.0f;
                pp[5] = sr[0] - C->box[0]; pp[6] = sr[1] - C->box[1]; pp[7] = sr[2] - sr[0]; pp[8] = sr[3] - sr[1];
                pp[9] = (float)C->ax - C->box[0]; pp[10] = (float)C->ay - C->box[1];
                fx_tab(P, &P->ops[k], tv, 514 + 4 * 514 * 2);
            }
            free(T);
            free(tv);
        } else if (!strcasecmp(tag, "feDiffuseLighting") || !strcasecmp(tag, "feSpecularLighting")) {
            FIN_OF("in", I);
            float c[4];
            flood_of(C, n, "lighting-color", "lighting-opacity-none", lin, c);
            { char lb[64]; if (!attr(C, n, "lighting-color", lb, sizeof lb)) { c[0] = c[1] = c[2] = 1.0f; } }
            bool specular = !strcasecmp(tag, "feSpecularLighting");
            k = fx_emit(P, TG_FX_LIGHTING, I.in, TG_FX_IN_NONE, lin, sub);
            if (k >= 0) {
                float *pp = P->ops[k].p;
                double surf = 1, kd = 1, ks = 1, spec = 1;
                attr_num(C, n, "surfaceScale", &surf);
                attr_num(C, n, "diffuseConstant", &kd);
                attr_num(C, n, "specularConstant", &ks);
                attr_num(C, n, "specularExponent", &spec);
                pp[0] = (float)surf; pp[1] = (float)kd; pp[2] = (float)ks; pp[3] = (float)spec; pp[4] = specular ? 1.0f : 0.0f;
                pp[5] = -1.0f;
                HtmlNode *lt = NULL;
                for (HtmlNode *q = html_node_first_child(doc, n); q; q = html_node_next_sibling(doc, q))
                    if (q->tag_name && (!strcasecmp(q->tag_name, "feDistantLight") || !strcasecmp(q->tag_name, "fePointLight") || !strcasecmp(q->tag_name, "feSpotLight"))) { lt = q; break; }
                if (lt) {
                    int lk = !strcasecmp(lt->tag_name, "feDistantLight") ? 0 : !strcasecmp(lt->tag_name, "fePointLight") ? 1 : 2;
                    double az = 0, el = 0, lx = 0, ly = 0, lz = 0, px = 0, py = 0, pz = 0, spx = 1, cone = -1;
                    attr_num(C, lt, "azimuth", &az); attr_num(C, lt, "elevation", &el);
                    attr_num(C, lt, "x", &lx); attr_num(C, lt, "y", &ly); attr_num(C, lt, "z", &lz);
                    attr_num(C, lt, "pointsAtX", &px); attr_num(C, lt, "pointsAtY", &py); attr_num(C, lt, "pointsAtZ", &pz);
                    attr_num(C, lt, "specularExponent", &spx);
                    bool has_cone = attr_num(C, lt, "limitingConeAngle", &cone);
                    if (!env->user_zero) { lx += C->box[0]; ly += C->box[1]; px += C->box[0]; py += C->box[1]; }
                    else { lx += env->origin[0]; ly += env->origin[1]; px += env->origin[0]; py += env->origin[1]; }
                    pp[5] = (float)lk;
                    pp[6] = (float)(cos(az * M_PI / 180) * cos(el * M_PI / 180));
                    pp[7] = (float)(sin(az * M_PI / 180) * cos(el * M_PI / 180));
                    pp[8] = (float)sin(el * M_PI / 180);
                    pp[9] = (float)lx - (float)C->ax; pp[10] = (float)ly - (float)C->ay; pp[11] = (float)lz;
                    pp[12] = (float)px - (float)C->ax; pp[13] = (float)py - (float)C->ay; pp[14] = (float)pz;
                    pp[15] = (float)spx; pp[16] = has_cone ? 1.0f : 0.0f; pp[17] = (float)cos(cone * M_PI / 180);
                }
                pp[18] = c[0]; pp[19] = c[1]; pp[20] = c[2];
            }
        } else if (!strcasecmp(tag, "feImage")) {
            char hb[1024];
            const char *h = attr(C, n, "href", hb, sizeof hb);
            if (!h) h = attr(C, n, "xlink:href", hb, sizeof hb);
            int hd = -1, iw = 0, ih = 0;
            float dst[4] = { 0, 0, 0, 0 };
            if (h && h[0] == '#' && env->element_handle) {
                /* (an element: as if used, in user space, the size of the area) */
                float ux = env->user_zero ? env->origin[0] : C->box[0], uy = env->user_zero ? env->origin[1] : C->box[1];
                hd = env->element_handle(env->ud, h + 1, C->aw, C->ah);
                dst[0] = (float)((int)floorf(ux) - C->ax); dst[1] = (float)((int)floorf(uy) - C->ay); dst[2] = (float)C->aw; dst[3] = (float)C->ah;
            } else if (h && env->image_handle && (hd = env->image_handle(env->ud, h, &iw, &ih)) >= 0 && iw > 0 && ih > 0) {
                char pb[64];
                const char *pa = attr(C, n, "preserveAspectRatio", pb, sizeof pb);
                bool none = pa && !strncasecmp(pa, "none", 4), slice = pa && strstr(pa, "slice");
                float rw = sr[2] - sr[0], rh = sr[3] - sr[1], sxx = rw / iw, syy = rh / ih;
                if (!none) { float s = slice ? fmaxf(sxx, syy) : fminf(sxx, syy); sxx = syy = s; }
                float dw = iw * sxx, dh = ih * syy, ox = sr[0], oy = sr[1];
                if (!none) {
                    int ax = !pa || strstr(pa, "xMid") ? 1 : strstr(pa, "xMax") ? 2 : 0, ay = !pa || strstr(pa, "YMid") ? 1 : strstr(pa, "YMax") ? 2 : 0;
                    ox += (rw - dw) * ax * 0.5f; oy += (rh - dh) * ay * 0.5f;
                }
                dst[0] = ox - (float)C->ax; dst[1] = oy - (float)C->ay; dst[2] = dw; dst[3] = dh;
            } else if (h && h[0] != '#') P->pending = true;   /* (still loading, perhaps) */
            if (hd >= 0) {
                k = fx_emit(P, TG_FX_IMAGE, TG_FX_IN_IMAGE | (uint32_t)hd, TG_FX_IN_NONE, lin, sub);
                if (k >= 0) memcpy(P->ops[k].p, dst, sizeof dst);
            } else k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, lin, sub);
        } else {
            continue;
        }
        if (k < 0) break;
        /* (what it made: clipped to its subregion, in the filter's region) */
        memcpy(P->ops[k].sub, sub, sizeof sub);
        FRef res = { fx_res(k), lin_out, { sr[0], sr[1], sr[2], sr[3] }, prim_taint || t_flood_taint };
        char rb[128];
        const char *rs = attr(C, n, "result", rb, sizeof rb);
        if (rs && nnamed < FMAX_NAMED) {
            const HtmlAttribute *ra = NULL;
            for (const HtmlAttribute *aa = n->attributes; aa; aa = aa->next) if (!strcasecmp(aa->name, "result")) ra = aa;
            if (ra) { named[nnamed].name = ra->value; named[nnamed].r = res; nnamed++; }
        }
        prev = res;
        have_prev = true;
        any = true;
    }
#undef FIN_OF
    if (P->overflow) return false;
    if (any) *out = prev;
    else {
        /* (no primitives: nothing is painted) */
        int k = fx_emit(P, TG_FX_FLOOD, TG_FX_IN_NONE, TG_FX_IN_NONE, false, whole);
        FRef none = { fx_res(k), false, { 0, 0, (float)C->aw, (float)C->ah }, false };
        *out = none;
    }
    memcpy(out->sr, C->region, sizeof C->region);
    return true;
}

bool svg_filter_compile(const SvgFilterEnv *env, const char *list, const float box[4], float fs, int W, int H, SvgFxProg *P)
{
    memset(P, 0, sizeof(*P));
    FCtx C;
    memset(&C, 0, sizeof C);
    C.env = env;
    C.ax = 0; C.ay = 0; C.aw = W; C.ah = H;
    memcpy(C.box, box, sizeof C.box);
    t_vpw = env->user_zero ? W - 2 * env->origin[0] : 0; t_vph = env->user_zero ? H - 2 * env->origin[1] : 0;
    C.fs = fs;
    float whole[4] = { 0, 0, (float)W, (float)H };
    FRef cur = { TG_FX_IN_SOURCE, false, { 0, 0, (float)W, (float)H }, true };
    char name[32], arg[256];
    const char *p = list;
    while ((p = next_fn(p, name, sizeof name, arg, sizeof arg)) != NULL && !P->overflow) {
        if (!strcmp(name, "url")) {
            char *q = arg;
            while (*q && (isspace((unsigned char)*q) || *q == '"' || *q == '\'')) q++;
            size_t l = strlen(q);
            while (l > 0 && (isspace((unsigned char)q[l - 1]) || q[l - 1] == '"' || q[l - 1] == '\'')) l--;
            q[l] = 0;
            const char *mods = "";
            for (char *e = q; *e; e++) if (*e == '"' || *e == '\'' || isspace((unsigned char)*e)) { *e = 0; mods = e + 1; break; }
            const char *hash = strchr(q, '#');
            HtmlDocument *xd = NULL;
            if (hash && hash != q && env->ext_doc && hash - q < 2000) {
                char u[2048];
                memcpy(u, q, (size_t)(hash - q));
                u[hash - q] = 0;
                xd = env->ext_doc(env->ud, u, mods);
                if (!xd) continue;
            }
            HtmlNode *flt = hash ? html_document_get_element_by_id(xd ? xd : env->doc, hash + 1) : NULL;
            if (!flt || !flt->tag_name || strcasecmp(flt->tag_name, "filter")) continue;
            FRef o = { 0 };
            HtmlDocument *doc0 = env->doc;
            bool ran;
            if (xd) { ((SvgFilterEnv *)env)->doc = xd; svg_filter_in_ext = true; }
            ran = compile_filter(&C, flt, &cur, &o, P);
            if (xd) { ((SvgFilterEnv *)env)->doc = doc0; svg_filter_in_ext = false; }
            if (ran) {
                cur = o;
                cur.taint = true;
                memcpy(cur.sr, whole, sizeof whole);
            }
            continue;
        }
        /* (functions work in sRGB) */
        int k = -1;
        if (!strcmp(name, "blur")) {
            char *e;
            double v = strtod(arg, &e);
            if (e != arg) {
                if (!strncasecmp(e, "em", 2)) v *= fs;
                k = fx_emit(P, TG_FX_BLUR, cur.in, TG_FX_IN_NONE, false, whole);
                if (k >= 0) { P->ops[k].p[0] = (float)v; P->ops[k].p[1] = (float)v; }
            } else k = fx_emit(P, TG_FX_COPY, cur.in, TG_FX_IN_NONE, false, whole);
        } else if (!strcmp(name, "drop-shadow")) {
            double len[3] = { 0, 0, 0 };
            int nl = 0;
            double rgba[4] = { env->current[0], env->current[1], env->current[2], env->current[3] };
            char *q = arg;
            while (*q) {
                while (isspace((unsigned char)*q)) q++;
                if (!*q) break;
                char *w0 = q;
                int d2 = 0;
                while (*q && (d2 > 0 || !isspace((unsigned char)*q))) { if (*q == '(') d2++; else if (*q == ')') d2--; q++; }
                char word[96];
                size_t wl = (size_t)(q - w0) < 95 ? (size_t)(q - w0) : 95;
                memcpy(word, w0, wl);
                word[wl] = 0;
                if ((isdigit((unsigned char)word[0]) || word[0] == '-' || word[0] == '.') && nl < 3) len[nl++] = strtod(word, NULL);
                else if (strcasecmp(word, "currentcolor") && env->color) env->color(env->ud, word, rgba);
            }
            float c[4] = { (float)rgba[0], (float)rgba[1], (float)rgba[2], (float)rgba[3] };
            k = fx_shadow(P, cur, false, whole, len[0], len[1], len[2], len[2], c);
        } else {
            float m[20];
            float amt = !strcmp(name, "hue-rotate") ? 0.0f : 1.0f;
            if (arg[0]) {
                amt = parse_amt(arg, NULL, amt);
                if (!strcmp(name, "hue-rotate")) {
                    char *e;
                    double d0 = strtod(arg, &e);
                    if (!strncasecmp(e, "turn", 4)) d0 *= 360.0;
                    else if (!strncasecmp(e, "rad", 3)) d0 *= 180.0 / M_PI;
                    else if (!strncasecmp(e, "grad", 4)) d0 *= 0.9;
                    amt = (float)d0;
                }
            }
            fn_matrix_of(name, amt, m);
            k = fx_matrix(P, cur.in, false, whole, m);
        }
        if (k < 0) break;
        cur.in = fx_res(k);
        cur.lin = false;
    }
    if (P->overflow) return false;
    /* (nothing in the list that did anything: the source itself) */
    if (P->nops == 0) fx_emit(P, TG_FX_COPY, TG_FX_IN_SOURCE, TG_FX_IN_NONE, false, whole);
    /* (the result: cur, the last op's) */
    else if (cur.in != fx_res(P->nops - 1)) fx_emit(P, TG_FX_COPY, cur.in, TG_FX_IN_NONE, cur.lin, whole);
    return !P->overflow;
}

void svg_filter_prog_free(SvgFxProg *P)
{
    free(P->tab);
    memset(P, 0, sizeof(*P));
}
