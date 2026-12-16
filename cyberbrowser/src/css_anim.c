/*
 * css_anim.c - the store of running transitions and animations (css_anim.h).
 *
 * One row per thing that runs, its fields in flat arrays (a structure of
 * arrays), found from its element through a list per store slot:
 * head[slot] is the first row + 1, next[row] the one after.  Kinds:
 *   BASE   the last value layout saw of a property a transition covers
 *          (a, the value): where a change starts a transition;
 *   TRANS  a transition of property prop from a to b;
 *   ANIM   an animation (its timing and events, name);
 *   TRACK  the keyframes of one property of ANIM row owner (kfo/kfv; a, the
 *          value without it, for frames at 0% / 100% not given).
 * What happened to a row (events sent, seen by this layout) is in bitsets.
 * Freed rows go on a free list (through next) and are taken again.
 */
#include "css_anim.h"
#include "tls_lazy.h"
#include "dom_store.h"
#include "css_parser.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#define CB_STRTOD_MACRO
#include "cb_strtod.h"
#include <string.h>
#include <strings.h>

#include "css_props.h"
#include "ascii_case.h"

enum { K_BASE, K_TRANS, K_ANIM, K_TRACK };
enum { E_LINEAR, E_CUBIC, E_STEPS };
enum { D_NORMAL, D_REVERSE, D_ALTERNATE, D_ALT_REVERSE };
enum { F_NONE = 0, F_FORWARDS = 1, F_BACKWARDS = 2, F_BOTH = 3 };

#define ANIM_KF 8           /* keyframes per property a track keeps */
#define ANIM_LIST 16        /* items per list in a specification */

static struct {
    int n, cap, free_head;  /* rows used (high water), allocated, first free + 1 */
    NodeId *el;
    uint8_t *ps, *kind, *prop, *ease, *dir, *fill, *kfn, *comp;   /* (comp: animation-composition, 0 replace, 1 add, 2 accumulate) */
    float (*ep)[4];         /* the timing function's parameters */
    double *start, *delay, *dur, *iters, *pause_at;
    char (*name)[64];
    int *owner, *next, *iter;
    uint32_t *gen;
    AnimVal *a, *b;
    char **own;             /* (a transition's from value's list, its own copy: a's tf when it was one mixed (below)) */
    float (*kfo)[ANIM_KF];
    AnimVal (*kfv)[ANIM_KF];
    uint8_t (*kfe)[ANIM_KF];          /* (a keyframe's own timing function: kind + 1, 0 the animation's) */
    float (*kfp)[ANIM_KF][4];
    uint64_t *alive, *ev_run, *ev_start, *ev_end, *seen, *paused, *held, *killed;   /* (killed: cancelled by script) */
    uint64_t *t_dur, *t_delay, *t_iter;   /* (set by script's updateTiming: the style's not over it) */
    int *head;              /* per store slot */
    uint32_t head_n;
    int live_n;             /* rows alive */
} A;

/* (bumped as a row comes or goes: a transition ended, an animation started) */
static uint64_t g_anim_rows_gen;
uint64_t anim_rows_gen(void) { return g_anim_rows_gen; }
/* (the element of each row that came or went, by generation: a style that can see it is that element's or
 * one inside it, inheriting) */
#define ROWS_RING 64
static uint32_t g_rows_el[ROWS_RING];
static void rows_bump(uint32_t el)
{
    g_anim_rows_gen++;
    g_rows_el[g_anim_rows_gen % ROWS_RING] = el;
}
/* Can the rows that came or went since generation `since` change element `who`'s style (its own or an ancestor's
 * row)?  CYBER_ANIM_ROWS_RING=0: any. */
bool anim_rows_style_moved_since(uint64_t since, uint32_t who)
{
    if (g_anim_rows_gen == since) return false;
    static int env = -1;
    if (env < 0) { extern const char *cyber_getenv(const char *); const char *e = cyber_getenv("CYBER_ANIM_ROWS_RING"); env = !(e && e[0] == 0x30); }
    if (!env || g_anim_rows_gen - since > ROWS_RING || !who || !dom_valid(who)) return true;
    for (uint64_t g = since + 1; g <= g_anim_rows_gen; g++) {
        uint32_t e = g_rows_el[g % ROWS_RING];
        if (!e || !dom_valid(e)) return true;
        for (uint32_t p = who; p; p = dom_parent(p)) if (p == e) return true;
    }
    return false;
}
/* (of those, the rows whose coming or going can move a box: not a track or
 * transition of a property that only paints (transform, opacity, filters,
 * colors), nor an animation's own row, whose tracks carry its values) */
static uint64_t g_anim_rows_layout_gen;
uint64_t anim_rows_layout_gen(void) { return g_anim_rows_layout_gen; }
static bool row_paint_only(int r);
/* (and those whose coming or going can move a box where it is drawn: all but
 * a property that only colors what is there, opacity, colors, a clip-path;
 * a transform's does) */
static uint64_t g_anim_rows_place_gen;
uint64_t anim_rows_place_gen(void) { return g_anim_rows_place_gen; }
/* (the element of each row that moved the place generation, by generation: what a place change since a
 * layout can move is that element and what is inside it) */
#define PLACE_RING 64
static uint32_t g_place_el[PLACE_RING];
static void place_bump(uint32_t el)
{
    g_anim_rows_place_gen++;
    g_place_el[g_anim_rows_place_gen % PLACE_RING] = el;
}
/* Can the rows that came or went since place generation `since` move what a query of kind `ask` reads of
 * element `who` (0: none, a hit test or the viewport's)?  CYBER_ANIM_PLACE_RING=0: any. */
bool anim_place_moved_since(uint64_t since, uint32_t who, int ask)
{
    if (g_anim_rows_place_gen == since) return false;
    static int env = -1;
    if (env < 0) { extern const char *cyber_getenv(const char *); const char *e = cyber_getenv("CYBER_ANIM_PLACE_RING"); env = !(e && e[0] == '0'); }
    if (!env || g_anim_rows_place_gen - since > PLACE_RING || !who || !dom_valid(who)) return true;
    for (uint64_t g = since + 1; g <= g_anim_rows_place_gen; g++) {
        uint32_t e = g_place_el[g % PLACE_RING];
        if (!e || !dom_valid(e)) return true;
        if (ask == ANIM_ASK_STYLE) { if (e == who) return true; continue; }   /* (its own transform, filter) */
        for (uint32_t p = who; p; p = dom_parent(p)) if (p == e) return true;   /* (who in it) */
        if (ask == ANIM_ASK_EXTENT) for (uint32_t p = e; p; p = dom_parent(p)) if (p == who) return true;   /* (it in who) */
    }
    return false;
}
static bool row_color_only(int r);

static double (*g_clock)(void);

void anim_set_clock(double (*now)(void)) { g_clock = now; }
double anim_now(void) { return g_clock ? g_clock() : 0.0; }

static inline bool bit(const uint64_t *b, int i) { return (b[i >> 6] >> (i & 63)) & 1; }
static inline void bset(uint64_t *b, int i, bool on)
{
    if (on) b[i >> 6] |= 1ull << (i & 63);
    else b[i >> 6] &= ~(1ull << (i & 63));
}

/* ---- Properties ---- */

static const char *const k_props[ANIM_NPROP] = { "left", "top", "right", "bottom", "opacity", "transform", "width",
                                                  "height", "color", "background-color",
                                                  "padding-top", "padding-right", "padding-bottom", "padding-left",
                                                  "margin-top", "margin-right", "margin-bottom", "margin-left",
                                                  "border-top-width", "border-right-width", "border-bottom-width",
                                                  "border-left-width", "font-size", "letter-spacing", "word-spacing", "font-weight", "font-style",
                                                  "rotate", "scale", "clip-path", "filter", "backdrop-filter",
                                                  "border-top-color", "border-right-color", "border-bottom-color", "border-left-color",
                                                  "grid-template-columns", "grid-template-rows", "list-style-type", "offset-distance", "offset-rotate", "offset-path" };

const char *anim_prop_name(int p) { return p >= 0 && p < ANIM_NPROP ? k_props[p] : ""; }

static __thread int t_flow_wm;
static __thread bool t_flow_rtl;

void anim_flow_set(int writing_mode, bool rtl)
{
    t_flow_wm = writing_mode;
    t_flow_rtl = rtl;
}

int anim_prop_of(const char *name)
{
    for (int p = 0; p < ANIM_NPROP; p++)
        if (!strcasecmp(name, k_props[p])) return p;
    /* (a translation: as the transform's) */
    if (!strcasecmp(name, "translate")) return ANIM_TRANSFORM;
    char phys[64];
    if (css_logical_physical(name, t_flow_wm, t_flow_rtl, phys, sizeof phys))
        for (int p = 0; p < ANIM_NPROP; p++)
            if (!strcasecmp(phys, k_props[p])) return p;
    return -1;
}

/* ---- transform lists: interpolated function by function (CSS Transforms 1
 * 9: lists of the same functions, each argument between; none as each
 * function's identity), else at once at the middle ---- */
/* (a function: its name and arguments, each a number with its unit or a
 * word (word[k]), sep[k] what came before it; bare: a word alone, no
 * parentheses, as a clip-path's reference box) */
#define TF_ARGS 48
typedef struct {
    char name[24];
    int n;
    double v[TF_ARGS];
    char unit[TF_ARGS][16];
    unsigned char word[TF_ARGS];
    char sep[TF_ARGS];
    unsigned char bare;
    /* (a calc() argument: a sum of lengths, cn of them; unit "calc") */
    unsigned char cn[TF_ARGS];
    double cv[TF_ARGS][3];
    char cu[TF_ARGS][3][6];
} TfFn;

/* (an argument's terms, a plain length as one; their count) */
static int tf_terms(const TfFn *f, int k, double *v, const char **u)
{
    if (!f->cn[k]) { v[0] = f->v[k]; u[0] = f->unit[k][0] ? f->unit[k] : "px"; return 1; }
    for (int i = 0; i < f->cn[k]; i++) { v[i] = f->cv[k][i]; u[i] = f->cu[k][i]; }
    return f->cn[k];
}

static int tf_fns(const char *s, TfFn *out, int cap)
{
    int n = 0;
    if (!s || !strcasecmp(s, "none")) return 0;
    const char *p = s;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        if (n >= cap) return -1;
        TfFn *f = &out[n];
        memset(f, 0, sizeof *f);
        int k = 0;
        while (*p && *p != '(' && !isspace((unsigned char)*p) && k < 23) f->name[k++] = (char)tolower((unsigned char)*p++);
        if (*p != '(') {
            if (!k) return -1;
            while (*p && !isspace((unsigned char)*p) && *p != '(') p++;
            f->bare = 1;
            n++;
            continue;
        }
        p++;
        while (*p && *p != ')') {
            char sep = ' ';
            while (*p && (isspace((unsigned char)*p) || *p == ',')) { if (*p == ',') sep = ','; p++; }
            if (*p == ')') break;
            if (f->n >= TF_ARGS) return -1;
            f->sep[f->n] = f->n ? sep : 0;
            char *e = NULL;
            if (!strncasecmp(p, "calc(", 5)) {
                /* (calc(): lengths added and taken away) */
                const char *q = p + 5;
                int sign = 1, c = 0;
                for (;;) {
                    while (isspace((unsigned char)*q)) q++;
                    double tv = strtod(q, &e);
                    if (e == q || c >= 3) return -1;
                    int u = 0;
                    while (*e && (isalpha((unsigned char)*e) || *e == '%') && u < 5) f->cu[f->n][c][u++] = *e++;
                    f->cu[f->n][c][u] = 0;
                    if (!u) return -1;
                    f->cv[f->n][c++] = sign * tv;
                    q = e;
                    while (isspace((unsigned char)*q)) q++;
                    if (*q == ')') { q++; break; }
                    if (*q == '+') sign = 1;
                    else if (*q == '-') sign = -1;
                    else return -1;
                    q++;
                }
                f->cn[f->n] = (unsigned char)c;
                strcpy(f->unit[f->n], "calc");
                f->n++;
                p = q;
                continue;
            }
            double v = strtod(p, &e);
            if (e == p) {
                /* (a word: kept as it is, the same on both sides to go between) */
                int u = 0;
                while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ')' && *p != '(' && u < 15)
                    f->unit[f->n][u++] = *p++;
                if (!u) return -1;
                f->word[f->n] = 1;
                f->n++;
                continue;
            }
            f->v[f->n] = v;
            int u = 0;
            while (*e && (isalpha((unsigned char)*e) || *e == '%') && u < 15) f->unit[f->n][u++] = *e++;
            f->n++;
            p = e;
        }
        if (*p == ')') p++;
        n++;
    }
    return n;
}

/* (the identity of function f's kind, its shape kept) */
static void tf_identity(const TfFn *f, TfFn *o)
{
    *o = *f;
    /* (a filter's: 1 for those that scale, as 100% when a percent) */
    bool sc = !strncmp(f->name, "scale", 5) || !strcmp(f->name, "brightness") || !strcmp(f->name, "contrast") ||
              !strcmp(f->name, "opacity") || !strcmp(f->name, "saturate");
    for (int i = 0; i < f->n; i++) {
        o->v[i] = sc ? (f->unit[i][0] == '%' ? 100.0 : 1.0) : 0.0;
        /* (a calc()'s terms nothing too: kept, translate(calc(-100% + 28px)) was its own identity, and none to it
         * stood still at its start) */
        if (!sc) for (int c = 0; c < f->cn[i]; c++) o->cv[i][c] = 0.0;
        if (!strcmp(f->name, "matrix")) o->v[i] = i == 0 || i == 3 ? 1.0 : 0.0;
        if (!strcmp(f->name, "matrix3d")) o->v[i] = i % 5 == 0 ? 1.0 : 0.0;
        if (!strcmp(f->name, "rotate3d") && i < 3) o->v[i] = f->v[i];
    }
}

static __thread char t_tf_ring[8][1536];
static __thread int t_tf_at;

/* (a path's data as absolute commands: each segment's letter and numbers; -1 when it doesn't parse) */
typedef struct { char c; double a[7]; } PathSeg;
static int path_abs(const char *p, char quote, PathSeg *out, int cap)
{
    static const char *const cmds = "MLHVCSQTAZ";
    static const int nargs[] = { 2, 2, 1, 1, 6, 4, 4, 2, 7, 0 };
    int n = 0;
    double cx = 0, cy = 0, sx = 0, sy = 0;
    for (;;) {
        while (*p && *p != quote && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p || *p == quote) break;
        if (!isalpha((unsigned char)*p)) return -1;
        char c = *p++, up = (char)toupper((unsigned char)c);
        const char *w = strchr(cmds, up);
        if (!w) return -1;
        int na = nargs[w - cmds];
        bool rel = c != up, first = true;
        if (!na) {
            if (n >= cap) return -1;
            out[n].c = 'Z'; n++;
            cx = sx; cy = sy;
            continue;
        }
        for (;;) {
            while (*p && *p != quote && (isspace((unsigned char)*p) || *p == ',')) p++;
            if (!first && (!*p || *p == quote || isalpha((unsigned char)*p))) break;
            if (n >= cap) return -1;
            PathSeg *sg = &out[n];
            for (int k = 0; k < na; k++) {
                while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
                char *e = NULL;
                double v = strtod(p, &e);
                if (e == p) return -1;
                sg->a[k] = v;
                p = e;
            }
            char cmd = first ? up : (up == 'M' ? 'L' : up);
            first = false;
            if (rel) {
                if (cmd == 'H') sg->a[0] += cx;
                else if (cmd == 'V') sg->a[0] += cy;
                else if (cmd == 'A') { sg->a[5] += cx; sg->a[6] += cy; }
                else for (int k = 0; k + 1 < na; k += 2) { sg->a[k] += cx; sg->a[k + 1] += cy; }
            }
            if (cmd == 'H') cx = sg->a[0];
            else if (cmd == 'V') cy = sg->a[0];
            else { cx = sg->a[na - 2]; cy = sg->a[na - 1]; }
            if (cmd == 'M') { sx = cx; sy = cy; }
            sg->c = cmd;
            n++;
        }
    }
    return n;
}
static int path_nargs(char c) { switch (c) { case 'M': case 'L': case 'T': return 2; case 'H': case 'V': return 1; case 'C': return 6; case 'S': case 'Q': return 4; case 'A': return 7; default: return 0; } }
/* (path()s of the same commands: as absolute ones, their numbers between; NULL when not, CSS Shapes path() interpolation) */
static const char *path_mix_text(const char *a, const char *b, double t)
{
    const char *pa = strchr(a, '('), *pb = strchr(b, '(');
    if (!pa || !pb) return NULL;
    pa++; pb++;
    while (isspace((unsigned char)*pa)) pa++;
    while (isspace((unsigned char)*pb)) pb++;
    /* (the fill rules the same) */
    char ra[16] = "", rb[16] = "";
    if (isalpha((unsigned char)*pa)) { int k = 0; while (isalpha((unsigned char)*pa) && k < 15) ra[k++] = *pa++; ra[k] = 0; while (*pa == ',' || isspace((unsigned char)*pa)) pa++; }
    if (isalpha((unsigned char)*pb)) { int k = 0; while (isalpha((unsigned char)*pb) && k < 15) rb[k++] = *pb++; rb[k] = 0; while (*pb == ',' || isspace((unsigned char)*pb)) pb++; }
    if (strcasecmp(ra[0] ? ra : "nonzero", rb[0] ? rb : "nonzero")) return NULL;
    if ((*pa != '"' && *pa != '\'') || (*pb != '"' && *pb != '\'')) return NULL;
    char qa = *pa++, qb = *pb++;
    static __thread PathSeg sa[160], sb[160];
    int na = path_abs(pa, qa, sa, 160), nb = path_abs(pb, qb, sb, 160);
    if (na < 0 || nb < 0 || na != nb) return NULL;
    char *o = t_tf_ring[t_tf_at++ & 7];
    size_t at = 0, cap = sizeof t_tf_ring[0];
    if (ra[0] && !strcasecmp(ra, "nonzero")) ra[0] = 0;
    for (char *q = ra; *q; q++) *q = (char)tolower((unsigned char)*q);
    at += (size_t)snprintf(o, cap, "path(%s%s\"", ra, ra[0] ? ", " : "");
    for (int i = 0; i < na; i++) {
        if (sa[i].c != sb[i].c) return NULL;
        at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%c", i ? " " : "", sa[i].c);
        int k = path_nargs(sa[i].c);
        for (int j = 0; j < k; j++) {
            double v = sa[i].a[j] + (sb[i].a[j] - sa[i].a[j]) * t;
            /* (an arc's flags: set where they aren't both clear) */
            if (sa[i].c == 'A' && (j == 3 || j == 4)) v = v > 0 ? 1 : 0;
            if (fabs(v) < 5e-7) v = 0;
            at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, " %.6g", v);
        }
        if (at >= cap) return NULL;
    }
    at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "\")");
    return at < cap ? o : NULL;
}

/* (a path() as the shape() it equals, to go between it and a shape(); false
 * when it can't) */
static bool path_as_shape(const char *s, char *o, size_t cap)
{
    const char *p = strchr(s, '(');
    if (!p) return false;
    p++;
    while (isspace((unsigned char)*p)) p++;
    char rule[16] = "nonzero";
    if (isalpha((unsigned char)*p)) {
        int k = 0;
        while (isalpha((unsigned char)*p) && k < 15) rule[k++] = *p++;
        rule[k] = 0;
        while (*p == ',' || isspace((unsigned char)*p)) p++;
    }
    if (*p != '"' && *p != '\'') return false;
    char qt = *p++;
    size_t at = 0;
    bool first = true;
    char cmd = 0;
#define PS(...) do { int r_ = snprintf(o + at, cap - at, __VA_ARGS__); if (r_ < 0 || (size_t)r_ >= cap - at) return false; at += (size_t)r_; } while (0)
    PS("shape(%s ", rule);
    for (;;) {
        while (*p && *p != qt && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p || *p == qt) break;
        if (isalpha((unsigned char)*p)) cmd = *p++;
        else if (!cmd) return false;
        char C = (char)toupper((unsigned char)cmd);
        bool rel = C != cmd;
        int need = C == 'Z' ? 0 : C == 'H' || C == 'V' ? 1 : C == 'M' || C == 'L' || C == 'T' ? 2 : C == 'S' || C == 'Q' ? 4 : C == 'C' ? 6 : C == 'A' ? 7 : -1;
        if (need < 0) return false;
        double a[7];
        for (int i = 0; i < need; i++) {
            while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
            char *e = NULL;
            a[i] = strtod(p, &e);
            if (e == p) return false;
            p = e;
        }
        const char *tb = rel ? "by" : "to";
        if (first) {
            if (C != 'M') return false;
            PS("from %.6gpx %.6gpx", a[0], a[1]);
            first = false;
            cmd = rel ? 'l' : 'L';
            continue;
        }
        if (C == 'Z') { PS(", close"); cmd = 0; }
        else if (C == 'M') { PS(", move %s %.6gpx %.6gpx", tb, a[0], a[1]); cmd = rel ? 'l' : 'L'; }
        else if (C == 'L') PS(", line %s %.6gpx %.6gpx", tb, a[0], a[1]);
        else if (C == 'H') PS(", hline %s %.6gpx", tb, a[0]);
        else if (C == 'V') PS(", vline %s %.6gpx", tb, a[0]);
        else if (C == 'C') PS(", curve %s %.6gpx %.6gpx with %.6gpx %.6gpx / %.6gpx %.6gpx", tb, a[4], a[5], a[0], a[1], a[2], a[3]);
        else if (C == 'Q') PS(", curve %s %.6gpx %.6gpx with %.6gpx %.6gpx", tb, a[2], a[3], a[0], a[1]);
        else if (C == 'S') PS(", smooth %s %.6gpx %.6gpx with %.6gpx %.6gpx", tb, a[2], a[3], a[0], a[1]);
        else if (C == 'T') PS(", smooth %s %.6gpx %.6gpx", tb, a[0], a[1]);
        else PS(", arc %s %.6gpx %.6gpx of %.6gpx %.6gpx%s%s rotate %.6gdeg", tb, a[5], a[6], a[0], a[1], a[4] != 0.0 ? " cw" : " ccw",
                a[3] != 0.0 ? " large" : " small", a[2]);
    }
    PS(")");
#undef PS
    return !first;
}

/* (a matrix() or matrix3d() that can't be inverted) */
static bool tf_singular(const TfFn *f)
{
    if (!strcmp(f->name, "matrix") && f->n == 6) return fabs(f->v[0] * f->v[3] - f->v[1] * f->v[2]) < 1e-12;
    if (strcmp(f->name, "matrix3d") || f->n != 16) return false;
    const double *a = f->v;
    double s0 = a[0] * a[5] - a[4] * a[1], s1 = a[0] * a[6] - a[4] * a[2], s2 = a[0] * a[7] - a[4] * a[3];
    double s3 = a[1] * a[6] - a[5] * a[2], s4 = a[1] * a[7] - a[5] * a[3], s5 = a[2] * a[7] - a[6] * a[3];
    double c5 = a[10] * a[15] - a[14] * a[11], c4 = a[9] * a[15] - a[13] * a[11], c3 = a[9] * a[14] - a[13] * a[10];
    double c2 = a[8] * a[15] - a[12] * a[11], c1 = a[8] * a[14] - a[12] * a[10], c0 = a[8] * a[13] - a[12] * a[9];
    return fabs(s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0) < 1e-12;
}

/* a's and b's lists at t, or NULL when they don't go between */
static const char *tf_mix_text(const char *a, const char *b, double t)
{
    if (!strncasecmp(a, "path(", 5) && !strncasecmp(b, "path(", 5)) return path_mix_text(a, b, t);
    /* (a path() and a shape(): the path as a shape) */
    static __thread char sa[1024], sb[1024];
    if (!strncasecmp(a, "path(", 5) && !strncasecmp(b, "shape(", 6)) { if (!path_as_shape(a, sa, sizeof sa)) return NULL; a = sa; }
    if (!strncasecmp(b, "path(", 5) && !strncasecmp(a, "shape(", 6)) { if (!path_as_shape(b, sb, sizeof sb)) return NULL; b = sb; }
    TLS_LAZY(TfFn, A, 12);
    TLS_LAZY(TfFn, B, 12);
    TLS_LAZY(TfFn, I, 12);
    int na = tf_fns(a, A, 12), nb = tf_fns(b, B, 12);
    if (na < 0 || nb < 0) return NULL;
    for (int i = 0; i < na; i++) if (tf_singular(&A[i])) return NULL;
    for (int i = 0; i < nb; i++) if (tf_singular(&B[i])) return NULL;
    if (na == 0 && nb == 0) return NULL;
    /* (inset()'s sides as the box shorthand gives them, all four: inset(0 100% 0 0) to inset(0) flipped halfway) */
    for (int s_ = 0; s_ < 2; s_++) {
        TfFn *F = s_ ? B : A;
        int nf = s_ ? nb : na;
        for (int i = 0; i < nf; i++) {
            TfFn *f = &F[i];
            if (strcmp(f->name, "inset") || f->n < 1 || f->n > 3) continue;
            bool words_ = false;
            for (int k = 0; k < f->n; k++) words_ = words_ || f->word[k];
            if (words_) continue;
            static const int map_[4][4] = { { 0 }, { 0, 0, 0, 0 }, { 0, 1, 0, 1 }, { 0, 1, 2, 1 } };
            TfFn g = *f;
            for (int k = 0; k < 4; k++) {
                int from = map_[f->n][k];
                g.v[k] = f->v[from];
                memcpy(g.unit[k], f->unit[from], sizeof g.unit[k]);
                g.word[k] = 0;
                g.sep[k] = k ? ' ' : 0;
                g.cn[k] = f->cn[from];
                memcpy(g.cv[k], f->cv[from], sizeof g.cv[k]);
                memcpy(g.cu[k], f->cu[from], sizeof g.cu[k]);
            }
            g.n = 4;
            *f = g;
        }
    }
    if (na == 0) { for (int i = 0; i < nb; i++) tf_identity(&B[i], &I[i]); memcpy(A, I, sizeof(TfFn) * (size_t)nb); na = nb; }
    if (nb == 0) { for (int i = 0; i < na; i++) tf_identity(&A[i], &I[i]); memcpy(B, I, sizeof(TfFn) * (size_t)na); nb = na; }
    if (na != nb) return NULL;
    char *o = t_tf_ring[t_tf_at++ & 7];
    size_t at = 0, cap = sizeof t_tf_ring[0];
    o[0] = 0;
    for (int i = 0; i < na; i++) {
        if (strcmp(A[i].name, B[i].name) || A[i].n != B[i].n || A[i].bare != B[i].bare) return NULL;
        if (A[i].bare) { at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%s", i ? " " : "", A[i].name); continue; }
        at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%s(", i ? " " : "", A[i].name);
        for (int k = 0; k < A[i].n; k++) {
            const char *ua = A[i].unit[k], *ub = B[i].unit[k];
            const char *sep = !k ? "" : A[i].sep[k] == ',' ? ", " : " ";
            if (A[i].word[k] || B[i].word[k]) {
                if (!A[i].word[k] || !B[i].word[k] || strcasecmp(ua, ub)) return NULL;
                at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%s", sep, ua);
                continue;
            }
            /* (a bare 0 takes the other's unit) */
            const char *u = ua[0] ? ua : ub;
            if (A[i].cn[k] || B[i].cn[k]) {   /* (two calc()s, or one and a length or bare 0: the same way, before units are compared (a calc()'s is "calc"; translateX(calc(-100% + 28px)) to none went nowhere)) */
                double tv[6], xv[3];
                const char *tu[6], *xu[3];
                int tn = tf_terms(&A[i], k, tv, tu);
                for (int z = 0; z < tn; z++) tv[z] *= 1.0 - t;
                int xn = tf_terms(&B[i], k, xv, xu);
                for (int z = 0; z < xn; z++) {
                    int w = 0;
                    while (w < tn && strcasecmp(tu[w], xu[z])) w++;
                    if (w < tn) tv[w] += xv[z] * t;
                    else { tv[tn] = xv[z] * t; tu[tn++] = xu[z]; }
                }
                at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%scalc(", sep);
                for (int z = 0; z < tn; z++)
                    at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%.6g%s", z ? " + " : "", tv[z], tu[z]);
                at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, ")");
                continue;
            }
            if (ua[0] && ub[0] && strcasecmp(ua, ub)) {
                /* (a shape's px and %: as calc() between them) */
                bool shape = !strcmp(A[i].name, "shape") || !strcmp(A[i].name, "polygon") || !strcmp(A[i].name, "inset") ||
                             !strcmp(A[i].name, "xywh") || !strcmp(A[i].name, "circle") || !strcmp(A[i].name, "ellipse");
                if (!shape && strcmp(A[i].name, "rect")) return NULL;
                /* (every term of both, the same units together) */
                double tv[6], xv[3];
                const char *tu[6], *xu[3];
                int tn = tf_terms(&A[i], k, tv, tu);
                for (int z = 0; z < tn; z++) tv[z] *= 1.0 - t;
                int xn = tf_terms(&B[i], k, xv, xu);
                for (int z = 0; z < xn; z++) {
                    int w = 0;
                    while (w < tn && strcasecmp(tu[w], xu[z])) w++;
                    if (w < tn) tv[w] += xv[z] * t;
                    else { tv[tn] = xv[z] * t; tu[tn++] = xu[z]; }
                }
                at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%scalc(", sep);
                for (int z = 0; z < tn; z++)
                    at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%.6g%s", z ? " + " : "", tv[z], tu[z]);
                at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, ")");
                continue;
            }
            double v = A[i].v[k] + (B[i].v[k] - A[i].v[k]) * t;
            at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, "%s%.6g%s", sep, v, u);
        }
        at += (size_t)snprintf(o + at, at < cap ? cap - at : 0, ")");
        if (at >= cap) return NULL;
    }
    return o;
}

/* (a transform value's list: its text, or its translation as one) */
static const char *tf_text_of(const AnimVal *v, char *buf, size_t cap)
{
    if (v->tf) return v->tf;
    if (v->x == 0.0f && v->y == 0.0f) return "none";
    snprintf(buf, cap, "translate(%.6gpx, %.6gpx)", v->x, v->y);
    return buf;
}

static AnimVal tf_mix(const AnimVal *x, const AnimVal *y, double t)
{
    /* (a clip-path, z 2: none and a shape don't go between) */
    if ((x->z == 2.0f || y->z == 2.0f || x->z == 3.0f || y->z == 3.0f) && (!x->tf || !y->tf)) return t < 0.5 ? *x : *y;
    if (x->z == 4.0f || y->z == 4.0f) return t < 0.5 ? *x : *y;   /* (a discrete value: flips halfway) */
    char ba[96], bb[96];
    const char *ta = tf_text_of(x, ba, sizeof ba), *tb = tf_text_of(y, bb, sizeof bb);
    const char *m = tf_mix_text(ta, tb, t);
    if (!m) {
        AnimVal r = t < 0.5 ? *x : *y;
        return r;
    }
    AnimVal r = { (float)(x->x + (y->x - x->x) * t), (float)(x->y + (y->y - x->y) * t), 1, x->z == 3.0f ? 3.0f : 0.0f, 0, m };
    return r;
}

static bool val_same(const AnimVal *x, const AnimVal *y)
{
    if ((x->tf || y->tf) && (!x->tf || !y->tf || strcmp(x->tf, y->tf))) return false;
    return x->ok == y->ok && (!x->ok || (fabsf(x->x - y->x) < 1e-4f && fabsf(x->y - y->y) < 1e-4f &&
                                         fabsf(x->z - y->z) < 1e-4f && fabsf(x->w - y->w) < 1e-4f));
}

/* (sRGB 0..1 to oklab and back) */
static double srgb_lin(double c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
static double srgb_gam(double c) { return c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
static void to_oklab(double r, double g, double b, double o[3])
{
    r = srgb_lin(r); g = srgb_lin(g); b = srgb_lin(b);
    double l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    double m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    double s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    o[0] = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    o[1] = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    o[2] = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
}
static void from_oklab(const double c[3], double o[3])
{
    double l = c[0] + 0.3963377774 * c[1] + 0.2158037573 * c[2];
    double m = c[0] - 0.1055613458 * c[1] - 0.0638541728 * c[2];
    double s = c[0] - 0.0894841775 * c[1] - 1.2914855480 * c[2];
    l = l * l * l; m = m * m * m; s = s * s * s;
    double r = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    double g = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    double b = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    o[0] = srgb_gam(r); o[1] = srgb_gam(g); o[2] = srgb_gam(b);
    for (int k = 0; k < 3; k++) o[k] = o[k] < 0.0 ? 0.0 : o[k] > 1.0 ? 1.0 : o[k];
}

/* (colors: premultiplied, the alpha then kept to what alpha can be; ok 2: one in a modern syntax, so in oklab) */
static AnimVal color_mix(const AnimVal *x, const AnimVal *y, double t)
{
    if (!x->ok || !y->ok) return t < 0.5 ? *x : *y;
    if (x->ok == 2 || y->ok == 2) {
        double p[3], q[3], m[3], c[3];
        to_oklab(x->x, x->y, x->z, p);
        to_oklab(y->x, y->y, y->z, q);
        double a = x->w + (y->w - x->w) * t;
        AnimVal o = { 0, 0, 1, 0, 0 };
        if (a <= 0) return o;
        for (int k = 0; k < 3; k++) m[k] = (p[k] * x->w + (q[k] * y->w - p[k] * x->w) * t) / a;
        from_oklab(m, c);
        o.x = (float)c[0]; o.y = (float)c[1]; o.z = (float)c[2]; o.w = (float)(a > 1 ? 1 : a);
        return o;
    }
    double a = x->w + (y->w - x->w) * t;
    double r = x->x * x->w + (y->x * y->w - x->x * x->w) * t;
    double g = x->y * x->w + (y->y * y->w - x->y * x->w) * t;
    double b = x->z * x->w + (y->z * y->w - x->z * x->w) * t;
    AnimVal o = { 0, 0, 1, 0, 0 };
    if (a > 0) {
        if (a > 1) a = 1;
        o.x = (float)(r / a); o.y = (float)(g / a); o.z = (float)(b / a);
        o.w = (float)a;
    }
    return o;
}

static AnimVal val_mix(const AnimVal *x, const AnimVal *y, double t)
{
    if (x->tf || y->tf) return tf_mix(x, y, t);
    if (!x->ok || !y->ok) return t < 0.5 ? *x : *y;
    /* (offset-distance: a percentage and a length don't go between here) */
    if ((x->z == 5.0f || y->z == 5.0f) && x->w != y->w) return t < 0.5 ? *x : *y;
    AnimVal r = { (float)(x->x + (y->x - x->x) * t), (float)(x->y + (y->y - x->y) * t), 1,
                  (float)(x->z + (y->z - x->z) * t), (float)(x->w + (y->w - x->w) * t) };
    return r;
}

void anim_val_css(int prop, const AnimVal *v, char *buf, size_t cap)
{
    if (ANIM_IS_COLOR(prop)) {
        #define ANIM_C8(c) ((c) < 0.0f ? 0 : (c) > 1.0f ? 255 : (int)lround((c) * 255.0f + 0.002f))
        int r = ANIM_C8(v->x), g = ANIM_C8(v->y), b = (int)lround((v->z < 0.0f ? 0.0f : v->z > 1.0f ? 1.0f : v->z) * 255.0f);
        if (v->w >= 1.0f) snprintf(buf, cap, "rgb(%d, %d, %d)", r, g, b);
        else snprintf(buf, cap, "rgba(%d, %d, %d, %.6g)", r, g, b, v->w < 0.0f ? 0.0 : (double)v->w);
        return;
    }
    if (prop == ANIM_FONT_STYLE) {
        /* (x: the angle, y: italic) */
        double deg = v->x < -90 ? -90 : v->x > 90 ? 90 : v->x;
        if (v->y > 0.5f) snprintf(buf, cap, "italic");
        else if (fabs(deg) < 1e-4) snprintf(buf, cap, "normal");
        else snprintf(buf, cap, "oblique %.6gdeg", deg);
        return;
    }
    /* (what can't be below nothing) */
    bool floor0 = prop == ANIM_WIDTH || prop == ANIM_HEIGHT || prop == ANIM_FONT_SIZE ||
                  (prop >= ANIM_PADDING_TOP && prop <= ANIM_PADDING_LEFT) || (prop >= ANIM_BORDER_TOP && prop <= ANIM_BORDER_LEFT);
    if (prop == ANIM_OFFROT) {
        if (v->w > 0.5f) snprintf(buf, cap, v->x != 0.0f ? "auto %.6gdeg" : "auto", v->x);
        else snprintf(buf, cap, "%.6gdeg", v->x);
        return;
    }
    if (prop == ANIM_OFFDIST) {
        if (v->w > 0.5f && v->y != 0.0f) snprintf(buf, cap, "calc(%.6g%% + %.6gpx)", v->x * 100.0, v->y);
        else if (v->w > 0.5f) snprintf(buf, cap, "%.6g%%", v->x * 100.0);
        else snprintf(buf, cap, "%.6gpx", v->x);
        return;
    }
    if (prop == ANIM_CLIP_PATH || prop == ANIM_FILTER || prop == ANIM_BACKDROP || prop == ANIM_LST || prop == ANIM_OFFPATH) snprintf(buf, cap, "%s", v->tf ? v->tf : "none");
    else if (prop == ANIM_GTC || prop == ANIM_GTR) {
        /* (the list inside g( )) */
        const char *q = v->tf && !strncmp(v->tf, "g(", 2) ? v->tf + 2 : v->tf ? v->tf : "none";
        size_t L = strlen(q);
        if (v->tf && !strncmp(v->tf, "g(", 2) && L && q[L - 1] == ')') L--;
        snprintf(buf, cap, "%.*s", (int)L, q);
    }
    else if (prop == ANIM_TRANSFORM && v->tf) snprintf(buf, cap, "%s", v->tf);
    else if (prop == ANIM_TRANSFORM) snprintf(buf, cap, "matrix(1, 0, 0, 1, %.6g, %.6g)", v->x, v->y);
    else if (prop == ANIM_ROTATE && (v->y != 0.0f || v->z != 0.0f || v->w != 0.0f)) snprintf(buf, cap, "%.6g %.6g %.6g %.6gdeg", v->y, v->z, v->w, v->x);   /* (about an axis) */
    else if (prop == ANIM_ROTATE) snprintf(buf, cap, "%.6gdeg", v->x);
    else if (prop == ANIM_SCALE) snprintf(buf, cap, "%.6g %.6g", v->x, v->y);
    else if (floor0 && v->x < 0) snprintf(buf, cap, "0px");
    else if (prop == ANIM_FONT_WEIGHT) snprintf(buf, cap, "%.6g", v->x < 1 ? 1.0 : v->x > 1000 ? 1000.0 : (double)v->x);
    else if (prop == ANIM_OPACITY || prop == ANIM_FONT_WEIGHT) snprintf(buf, cap, "%.6g", v->x);
    else snprintf(buf, cap, "%.6gpx", v->x);
}

/* ---- The specification ---- */

static const char *const k_fields[ANIM_NFIELD] = {
    "transition-property", "transition-duration", "transition-timing-function", "transition-delay",
    "animation-name", "animation-duration", "animation-timing-function", "animation-delay",
    "animation-iteration-count", "animation-direction", "animation-fill-mode", "animation-play-state",
    "animation-composition",
};

int anim_spec_field(const char *prop)
{
    if (!strncasecmp(prop, "-webkit-", 8)) prop += 8;
    for (int f = 0; f < ANIM_NFIELD; f++)
        if (!strcasecmp(prop, k_fields[f])) return f;
    return -1;
}

/* The fields of spec: [start, end) of each (an empty one when spec is NULL). */
static void spec_split(const char *spec, const char *at[ANIM_NFIELD], const char *end[ANIM_NFIELD])
{
    const char *p = spec ? spec : "";
    for (int f = 0; f < ANIM_NFIELD; f++) {
        const char *q = p;
        while (*q && *q != 0x1F) q++;
        at[f] = p;
        end[f] = q;
        p = *q ? q + 1 : q;
    }
}

char *anim_spec_with(const char *spec, int field, const char *value)
{
    const char *at[ANIM_NFIELD], *end[ANIM_NFIELD];
    spec_split(spec, at, end);
    size_t vl = value ? strlen(value) : 0;
    /* (the initial value as "") */
    if (value && (!strcasecmp(value, "initial") || !strcasecmp(value, "unset") || !strcasecmp(value, "revert")))
        vl = 0;
    size_t total = vl + ANIM_NFIELD;
    for (int f = 0; f < ANIM_NFIELD; f++) total += (size_t)(end[f] - at[f]);
    char *r = (char *)malloc(total + 1), *w = r;
    if (!r) return NULL;
    for (int f = 0; f < ANIM_NFIELD; f++) {
        if (f) *w++ = 0x1F;
        const char *s = f == field ? value : at[f];
        size_t l = f == field ? vl : (size_t)(end[f] - at[f]);
        for (size_t i = 0; i < l; i++) w[i] = s[i] == 0x1F ? ' ' : s[i];
        w += l;
    }
    *w = 0;
    return r;
}

/* A field's comma-separated items (at most ANIM_LIST): their spans. */
typedef struct SpecList {
    int n;
    const char *at[ANIM_LIST];
    int len[ANIM_LIST];
} SpecList;

static void list_split(const char *s, const char *e, SpecList *L)
{
    L->n = 0;
    while (s < e && L->n < ANIM_LIST) {
        int depth = 0;
        const char *q = s;
        while (q < e && (depth || *q != ',')) {
            if (*q == '(') depth++;
            else if (*q == ')' && depth) depth--;
            q++;
        }
        const char *a = s, *b = q;
        while (a < b && (*a == ' ' || *a == '\t' || *a == '\n' || *a == '\r')) a++;
        while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\n' || b[-1] == '\r')) b--;
        L->at[L->n] = a;
        L->len[L->n] = (int)(b - a);
        L->n++;
        s = q < e ? q + 1 : q;
    }
}

/* Item j of L (repeated as the list is short), into buf; def when empty. */
static const char *list_item(const SpecList *L, int j, const char *def, char *buf, size_t cap)
{
    if (!L->n) return def;
    int k = j % L->n;
    size_t l = (size_t)L->len[k] < cap - 1 ? (size_t)L->len[k] : cap - 1;
    memcpy(buf, L->at[k], l);
    buf[l] = 0;
    return l ? buf : def;
}

static double parse_time(const char *s)
{
    /* (math: as far as it resolves) */
    if (strchr(s, '(')) {
        double ms;
        return css_calc_time(s, &ms) ? ms : 0;
    }
    char *e = NULL;
    double v = strtod(s, &e);
    if (e == s) return 0;
    if (!strncasecmp(e, "ms", 2)) return v;
    if (*e == 's' || *e == 'S') return v * 1000.0;
    return 0;
}

/* A timing function (CSS Easing 1): its kind and parameters. */
static void parse_ease(const char *s, uint8_t *kind, float p[4])
{
    *kind = E_CUBIC;
    p[0] = 0.25f; p[1] = 0.1f; p[2] = 0.25f; p[3] = 1.0f;
    if (!strcasecmp(s, "linear") || !strncasecmp(s, "linear(", 7)) { *kind = E_LINEAR; return; }
    if (!strcasecmp(s, "ease-in")) { p[0] = 0.42f; p[1] = 0; p[2] = 1; p[3] = 1; return; }
    if (!strcasecmp(s, "ease-out")) { p[0] = 0; p[1] = 0; p[2] = 0.58f; p[3] = 1; return; }
    if (!strcasecmp(s, "ease-in-out")) { p[0] = 0.42f; p[1] = 0; p[2] = 0.58f; p[3] = 1; return; }
    if (!strcasecmp(s, "step-start")) { *kind = E_STEPS; p[0] = 1; p[1] = 0; return; }
    if (!strcasecmp(s, "step-end")) { *kind = E_STEPS; p[0] = 1; p[1] = 1; return; }
    if (!strncasecmp(s, "cubic-bezier(", 13)) {
        float v[4];
        if (sscanf(s + 13, "%f , %f , %f , %f", &v[0], &v[1], &v[2], &v[3]) == 4) memcpy(p, v, sizeof v);
        return;
    }
    if (!strncasecmp(s, "steps(", 6)) {
        *kind = E_STEPS;
        p[0] = (float)atoi(s + 6);
        if (p[0] < 1) p[0] = 1;
        p[1] = 1;   /* jump-end */
        const char *c = strchr(s, ',');
        if (c) {
            c++;
            while (*c == ' ') c++;
            if (!strncasecmp(c, "jump-start", 10) || !strncasecmp(c, "start", 5)) p[1] = 0;
            else if (!strncasecmp(c, "jump-none", 9)) p[1] = 2;
            else if (!strncasecmp(c, "jump-both", 9)) p[1] = 3;
        }
    }
}

static double bezier(double a, double b, double t)
{
    /* (one coordinate of a cubic Bezier from 0 to 1 with control points a, b) */
    double u = 1 - t;
    return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
}

static __thread bool t_anim_before;   /* (the animation in its before phase: CSS Easing's before flag) */

static double ease_apply(uint8_t kind, const float p[4], double x)
{
    if (kind == E_LINEAR) return x;
    if (kind == E_STEPS) {
        int steps = (int)p[0], pos = (int)p[1];
        /* (a step's edge reached through clock rounding counts as reached) */
        double cur = floor(x * steps + 1e-6);
        if (pos == 0 || pos == 3) cur += 1;
        /* (before the start, at a step's edge: the step before it) */
        if (t_anim_before && fabs(x * steps - floor(x * steps + 1e-6)) < 1e-6) cur -= 1;
        int jumps = pos == 3 ? steps + 1 : pos == 2 ? steps - 1 : steps;
        if (jumps < 1) jumps = 1;
        if (x >= 0 && cur < 0) cur = 0;
        if (x <= 1 && cur > jumps) cur = jumps;
        return cur / jumps;
    }
    if (x <= 0 || x >= 1) return x <= 0 ? 0 : 1;
    /* t for x by bisection, then y at it */
    double lo = 0, hi = 1, t = x;
    for (int i = 0; i < 64; i++) {
        double bx = bezier(p[0], p[2], t);
        if (fabs(bx - x) < 1e-13) break;
        if (bx < x) lo = t;
        else hi = t;
        t = (lo + hi) / 2;
    }
    return bezier(p[1], p[3], t);
}

/* ---- Rows ---- */

static bool rows_grow(void)
{
    int cap = A.cap ? A.cap * 2 : 64;
#define G(f) do { void *q = realloc((void *)A.f, (size_t)cap * sizeof(*A.f)); if (!q) return false; A.f = q; } while (0)
    G(el); G(ps); G(kind); G(prop); G(ease); G(dir); G(fill); G(kfn); G(comp); G(ep); G(start); G(delay); G(dur);
    G(iters); G(pause_at); G(name); G(owner); G(next); G(iter); G(gen); G(a); G(b); G(own); G(kfo); G(kfv); G(kfe); G(kfp);
#undef G
    memset(A.own + A.cap, 0, (size_t)(cap - A.cap) * sizeof(*A.own));
    size_t words = (size_t)cap / 64, old = (size_t)A.cap / 64;
    uint64_t **bits[] = { &A.alive, &A.ev_run, &A.ev_start, &A.ev_end, &A.seen, &A.paused, &A.held, &A.killed, &A.t_dur, &A.t_delay, &A.t_iter };
    for (size_t i = 0; i < sizeof bits / sizeof bits[0]; i++) {
        uint64_t *q = (uint64_t *)realloc(*bits[i], words * sizeof(uint64_t));
        if (!q) return false;
        memset(q + old, 0, (words - old) * sizeof(uint64_t));
        *bits[i] = q;
    }
    memset(A.gen + A.cap, 0, (size_t)(cap - A.cap) * sizeof(uint32_t));
    A.cap = cap;
    return true;
}

static int row_new(NodeId el, int ps, int kind, int prop)
{
    int r;
    if (A.free_head) {
        r = A.free_head - 1;
        A.free_head = A.next[r];
    } else {
        if (A.n == A.cap && !rows_grow()) return -1;
        r = A.n++;
    }
    uint32_t s = dom_slot(el);
    if (s >= A.head_n) {
        uint32_t n = A.head_n ? A.head_n : 1024;
        while (n <= s) n *= 2;
        int *h = (int *)realloc(A.head, (size_t)n * sizeof(int));
        if (!h) { A.next[r] = A.free_head; A.free_head = r + 1; return -1; }
        memset(h + A.head_n, 0, (size_t)(n - A.head_n) * sizeof(int));
        A.head = h;
        A.head_n = n;
    }
    A.el[r] = el;
    A.ps[r] = (uint8_t)ps;
    A.kind[r] = (uint8_t)kind;
    A.prop[r] = (uint8_t)prop;
    A.ease[r] = E_LINEAR;
    A.dir[r] = D_NORMAL;
    A.comp[r] = 0;
    A.fill[r] = F_NONE;
    A.kfn[r] = 0;
    A.start[r] = A.delay[r] = A.dur[r] = 0;
    A.iters[r] = 1;
    A.name[r][0] = 0;
    A.owner[r] = -1;
    A.iter[r] = 0;
    A.a[r] = A.b[r] = (AnimVal){ 0, 0, 0 };
    bset(A.alive, r, true);
    bset(A.ev_run, r, false);
    bset(A.ev_start, r, false);
    bset(A.ev_end, r, false);
    bset(A.seen, r, false);
    bset(A.paused, r, false);
    bset(A.held, r, false);
    bset(A.killed, r, false);
    bset(A.t_dur, r, false); bset(A.t_delay, r, false); bset(A.t_iter, r, false);
    A.next[r] = A.head[s];
    A.head[s] = r + 1;
    A.live_n++;
    rows_bump(A.el[r]);
    if (!row_paint_only(r)) g_anim_rows_layout_gen++;
    if (!row_color_only(r)) place_bump(A.el[r]);
    return r;
}

static void row_free(int r)
{
    if (r < 0 || !bit(A.alive, r)) return;
    free(A.own[r]);
    A.own[r] = NULL;
    uint32_t s = dom_slot(A.el[r]);
    for (int *link = &A.head[s]; *link; link = &A.next[*link - 1])
        if (*link - 1 == r) { *link = A.next[r]; break; }
    bset(A.alive, r, false);
    A.gen[r]++;
    A.next[r] = A.free_head;
    A.free_head = r + 1;
    A.live_n--;
    rows_bump(A.el[r]);
    if (!row_paint_only(r)) g_anim_rows_layout_gen++;
    if (!row_color_only(r)) place_bump(A.el[r]);
}

/* An animation row and its tracks. */
static void anim_free(int r)
{
    uint32_t s = dom_slot(A.el[r]);
    for (int i = A.head[s]; i;) {
        int t = i - 1;
        i = A.next[t];
        if (A.kind[t] == K_TRACK && A.owner[t] == r) row_free(t);
    }
    row_free(r);
}

#define FOR_ROWS(r, id)                                                                         \
    for (int _i = dom_slot(id) < A.head_n ? A.head[dom_slot(id)] : 0, r; _i && ((r = _i - 1), (_i = A.next[r]), 1);) \
        if (A.el[r] == (id))

static int row_find(NodeId el, int ps, int kind, int prop, const char *name)
{
    FOR_ROWS(r, el)
        if (A.ps[r] == ps && A.kind[r] == kind && (prop < 0 || A.prop[r] == prop) && (!name || !strcmp(A.name[r], name)))
            return r;
    return -1;
}

bool anim_has(NodeId el, int ps)
{
    FOR_ROWS(r, el) if (A.ps[r] == ps) return true;
    return false;
}

/* (a transition or animation on el: not only the rows an element with a transition keeps of its values
 * while none runs, which change nothing it shows) */
bool anim_has_running(NodeId el, int ps)
{
    FOR_ROWS(r, el) if (A.ps[r] == ps && (A.kind[r] == K_TRANS || A.kind[r] == K_ANIM)) return true;
    return false;
}

/* (something running or waiting to on el of a property that makes a stacking context: a transform, rotate, scale, opacity) */
bool anim_makes_context(NodeId el, int ps)
{
    FOR_ROWS(r, el) if (A.ps[r] == ps && (A.prop[r] == ANIM_TRANSFORM || A.prop[r] == ANIM_ROTATE || A.prop[r] == ANIM_SCALE || A.prop[r] == ANIM_OPACITY)) return true;
    return false;
}

/* Cancellations since the last tick (once it has been seen to run). */
static AnimEvent g_cancels[32];
static int g_ncancels;
bool anim_any(void) { return A.live_n > 0 || g_ncancels > 0; }
bool anim_cancels_due(void) { return g_ncancels > 0; }

/* ---- Values at a time ---- */

static double row_time(int r, double now);

static AnimVal trans_value(int r, double now)
{
    double t = row_time(r, now) - A.start[r] - A.delay[r];
    double x = A.dur[r] > 0 ? t / A.dur[r] : t < 0 ? 0 : 1;   /* (no duration: the old value through the delay) */
    if (x < 0) x = 0;
    if (x > 1) x = 1;
    t_anim_before = false;
    double ex = ease_apply(A.ease[r], A.ep[r], x);
    if (A.prop[r] == ANIM_FONT_STYLE && (A.a[r].y > 0.5f) != (A.b[r].y > 0.5f)) return ex < 0.5 ? A.a[r] : A.b[r];
    if (ANIM_IS_COLOR(A.prop[r])) return color_mix(&A.a[r], &A.b[r], ex);
    return val_mix(&A.a[r], &A.b[r], ex);
}

/* The time row r's animation has reached: a paused one's stays. */
static double row_time(int r, double now) { return bit(A.paused, r) ? A.pause_at[r] : now; }

/* The progress of animation row r at now (0 .. 1, eased), or false when it
 * has no effect then. */
static bool anim_progress_x(int r, double now, double *out, bool eased);
static bool anim_progress(int r, double now, double *out) { return anim_progress_x(r, now, out, true); }

/* (eased false: the progress itself, for keyframes to ease each interval) */
static bool anim_progress_x(int r, double now, double *out, bool eased)
{
    if (bit(A.killed, r)) return false;
    double t = row_time(r, now) - A.start[r] - A.delay[r];
    double dur = A.dur[r], iters = A.iters[r];
    double active = isinf(iters) ? INFINITY : dur * iters;
    double it, x;
    t_anim_before = t < 0;
    if (t < 0) {
        if (!(A.fill[r] & F_BACKWARDS)) return false;
        it = 0;
        x = 0;
    } else if (t >= active) {
        if (!(A.fill[r] & F_FORWARDS)) return false;
        double whole = floor(iters);
        it = iters == whole && iters > 0 ? iters - 1 : whole;
        x = iters == whole && iters > 0 ? 1 : iters - whole;
    } else if (dur <= 0) {
        it = 0;
        x = 1;
    } else {
        it = floor(t / dur);
        x = (t - it * dur) / dur;
        /* (a hair before an iteration's end, a scroll timeline's inclusive end: its end) */
        if (x > 1 - 1e-7) x = 1;
    }
    bool rev = A.dir[r] == D_REVERSE || (A.dir[r] == D_ALTERNATE && fmod(it, 2) == 1) ||
               (A.dir[r] == D_ALT_REVERSE && fmod(it, 2) == 0);
    if (rev) x = 1 - x;
    *out = eased ? ease_apply(A.ease[r], A.ep[r], x) : x;
    return true;
}

int anim_running_ps(NodeId el, int ps, const char **names, double *progress, int cap, double now)
{
    int n = 0;
    FOR_ROWS(r, el) {
        double p;
        if (n < cap && A.ps[r] == ps && A.kind[r] == K_ANIM && anim_progress(r, now, &p)) {
            names[n] = A.name[r];
            progress[n++] = p;
        }
    }
    return n;
}

int anim_running(NodeId el, const char **names, double *progress, int cap, double now)
{
    return anim_running_ps(el, 0, names, progress, cap, now);
}

static bool track_value(int r, double now, AnimVal *out)
{
    int o = A.owner[r];
    double p;
    if (o < 0 || !bit(A.alive, o) || !anim_progress_x(o, now, &p, false)) return false;
    /* (frames at 0% and 100% not given: the value without the animation) */
    float off[ANIM_KF + 2];
    AnimVal v[ANIM_KF + 2];
    int n = 0;
    int src[ANIM_KF + 2];   /* (each point's keyframe, -1 none) */
    if (!A.kfn[r] || A.kfo[r][0] > 0) { src[n] = -1; off[n] = 0; v[n++] = A.a[r]; }
    for (int i = 0; i < A.kfn[r]; i++) { src[n] = i; off[n] = A.kfo[r][i]; v[n++] = A.kfv[r][i]; }
    if (off[n - 1] < 1) { src[n] = -1; off[n] = 1; v[n++] = A.a[r]; }
    int i = 0;
    while (i + 2 < n && off[i + 1] <= p) i++;
    double span = off[i + 1] - off[i];
    double local = span > 0 ? (p - off[i]) / span : 1;
    /* (the timing function over each keyframe interval, CSS Animations 3.8) */
    if (src[i] >= 0 && A.kfe[r][src[i]]) local = ease_apply((uint8_t)(A.kfe[r][src[i]] - 1), A.kfp[r][src[i]], local);   /* (the keyframe's own) */
    else local = ease_apply(A.ease[o], A.ep[o], local);
    t_anim_before = false;
    /* (italic doesn't go between) */
    if (A.prop[r] == ANIM_FONT_STYLE && (v[i].y > 0.5f) != (v[i + 1].y > 0.5f)) *out = local < 0.5 ? v[i] : v[i + 1];
    else *out = ANIM_IS_COLOR(A.prop[r]) ? color_mix(&v[i], &v[i + 1], local) : val_mix(&v[i], &v[i + 1], local);
    if (ANIM_IS_COLOR(A.prop[r]) && out->ok && (v[i].ok == 2 || v[i + 1].ok == 2)) out->ok = 2;   /* (keyframes mixed in oklab: written out that way, by script) */
    /* (composited onto the underlying value: a transform list after it) */
    if (out->ok && A.comp[o] && A.prop[r] == ANIM_TRANSFORM && out->tf && strcasecmp(out->tf, "none") && out->tf != A.a[r].tf) {
        static __thread char ring[16][512];
        static __thread unsigned ri;
        char bt[96] = "";
        const char *base = A.a[r].tf;
        if (!base && (A.a[r].x != 0.0f || A.a[r].y != 0.0f)) { snprintf(bt, sizeof bt, "translate(%gpx, %gpx)", A.a[r].x, A.a[r].y); base = bt; }   /* (a translation alone: kept as its lengths) */
        char *w = ring[ri++ & 15];
        if (base && strcasecmp(base, "none") && strlen(base) + strlen(out->tf) + 2 < 512) { snprintf(w, 512, "%s %s", base, out->tf); out->tf = w; }
    }
    return out->ok;
}

/* The parent's transition of a property that is going where this box's value is. */
/* (two values the same but for the rounding of a frame's) */
static bool val_near(const AnimVal *x, const AnimVal *y)
{
    if (x->tf || y->tf) return val_same(x, y);
    if (x->ok != y->ok) return false;
    const float a[4] = { x->x, x->y, x->z, x->w }, b[4] = { y->x, y->y, y->z, y->w };
    for (int k = 0; k < 4; k++) if (fabsf(a[k] - b[k]) > 1e-3f * (1.0f + fabsf(a[k]))) return false;
    return true;
}

static AnimVal trans_value(int r, double now);
static int inherited_run(NodeId el, int ps, int p, const AnimVal *v, double now)
{
    /* (a property not inherited: only an explicit inherit of a child's, not a pseudo-element's own) */
    if (ps && p != ANIM_COLOR && !(p >= ANIM_FONT_SIZE && p <= ANIM_FONT_STYLE) && p != ANIM_LST) return -1;
    NodeId up = ps ? el : dom_parent(el);
    if (!up) return -1;
    int r = row_find(up, 0, K_TRANS, p, NULL);
    if (r < 0) return -1;
    /* (going where it is, or where it is now: what this box got from it while it moved) */
    if (val_same(&A.b[r], v)) return r;
    AnimVal at = trans_value(r, now);
    return val_near(&at, v) ? r : -1;
}

extern bool g_anim_no_transitions;
bool anim_value(NodeId el, int ps, int prop, double now, AnimVal *out)
{
    bool got = false;
    FOR_ROWS(r, el) {
        if (A.ps[r] != ps || A.prop[r] != prop) continue;
        AnimVal v;
        if (A.kind[r] == K_TRACK && !got && track_value(r, now, &v)) { *out = v; got = true; }
    }
    if (g_anim_no_transitions) return got;   /* (printing: the transitions' ends) */
    /* (transitions over animations: the cascade's transition origin) */
    FOR_ROWS(r, el)
        if (A.ps[r] == ps && A.prop[r] == prop && A.kind[r] == K_TRANS) { *out = trans_value(r, now); return true; }
    /* (what it inherits is moving) */
    if (!got) {
        int b = row_find(el, ps, K_BASE, prop, NULL);
        int up = b >= 0 ? inherited_run(el, ps, prop, &A.a[b], now) : -1;
        if (up >= 0) { *out = trans_value(up, now); return true; }
    }
    return got;
}

/* ---- Layout ---- */

static void anim_timing(int r, const SpecList L[ANIM_NFIELD], int j, double now)
{
    char buf[128];
    bool paused = !strcasecmp(list_item(&L[ANIM_F_PLAY], j, "running", buf, sizeof buf), "paused");
    /* (script's pause() or play() has the say over the style's, Animations 2) */
    if (!bit(A.held, r)) {
        if (paused && !bit(A.paused, r)) A.pause_at[r] = now;
        /* (resumed: from where it stopped) */
        else if (!paused && bit(A.paused, r)) A.start[r] += now - A.pause_at[r];
        bset(A.paused, r, paused);
    }
    if (!bit(A.t_dur, r)) A.dur[r] = parse_time(list_item(&L[ANIM_F_DUR], j, "0s", buf, sizeof buf));
    if (!bit(A.t_delay, r)) A.delay[r] = parse_time(list_item(&L[ANIM_F_DELAY], j, "0s", buf, sizeof buf));
    parse_ease(list_item(&L[ANIM_F_EASE], j, "ease", buf, sizeof buf), &A.ease[r], A.ep[r]);
    const char *it = list_item(&L[ANIM_F_ITER], j, "1", buf, sizeof buf);
    if (!bit(A.t_iter, r)) {
        A.iters[r] = !strcasecmp(it, "infinite") ? INFINITY : atof(it);
        if (A.iters[r] < 0) A.iters[r] = 1;
    }
    const char *d = list_item(&L[ANIM_F_DIR], j, "normal", buf, sizeof buf);
    A.dir[r] = !strcasecmp(d, "reverse") ? D_REVERSE : !strcasecmp(d, "alternate") ? D_ALTERNATE :
               !strcasecmp(d, "alternate-reverse") ? D_ALT_REVERSE : D_NORMAL;
    const char *cm = list_item(&L[ANIM_F_COMP], j, "replace", buf, sizeof buf);
    A.comp[r] = !strcasecmp(cm, "add") ? 1 : !strcasecmp(cm, "accumulate") ? 2 : 0;
    const char *f = list_item(&L[ANIM_F_FILL], j, "none", buf, sizeof buf);
    A.fill[r] = !strcasecmp(f, "forwards") ? F_FORWARDS : !strcasecmp(f, "backwards") ? F_BACKWARDS :
                !strcasecmp(f, "both") ? F_BOTH : F_NONE;
    /* (over, and the new timing has it going again: its events begin again, animationstart first) */
    if (A.kind[r] == K_ANIM && bit(A.ev_end, r) && !bit(A.killed, r)) {
        double t = row_time(r, now) - A.start[r] - A.delay[r];
        double active = isinf(A.iters[r]) ? INFINITY : A.dur[r] * A.iters[r];
        if (t < active) { bset(A.ev_end, r, false); if (t < 0 || t >= 0) bset(A.ev_start, r, false); }
    }
}

static void note_cancel(int r, int type, double now)
{
    if (g_ncancels == (int)(sizeof g_cancels / sizeof g_cancels[0])) return;
    /* (only one whose run or start event has gone) */
    if (type == ANIM_EV_TCANCEL ? !bit(A.ev_run, r) : !bit(A.ev_start, r)) return;
    AnimEvent *e = &g_cancels[g_ncancels++];
    e->el = A.el[r];
    e->ps = A.ps[r];
    e->type = (uint8_t)type;
    snprintf(e->name, sizeof e->name, "%s", A.name[r]);
    double t = now - A.start[r] - A.delay[r];
    e->elapsed = (t > 0 ? t : 0) / 1000.0;
}

static void row_cancel_noted(int r, double now)
{
    if (A.kind[r] == K_TRANS) { note_cancel(r, ANIM_EV_TCANCEL, now); row_free(r); }
    else if (A.kind[r] == K_ANIM) {
        if (!bit(A.ev_end, r)) note_cancel(r, ANIM_EV_ACANCEL, now);
        anim_free(r);
    }
}

void anim_reset(void)
{
    for (int r = 0; r < A.n; r++) if (bit(A.alive, r)) row_free(r);
    g_ncancels = 0;
}

void anim_node_removed(NodeId root)
{
    if (A.live_n <= 0 || !dom_valid(root)) return;
    uint32_t top = dom_slot(root);
    double now = anim_now();
    for (int r = 0; r < A.n; r++) {
        /* (base and track rows stay: their kind first, before the walk up from each) */
        if (!bit(A.alive, r) || A.kind[r] == K_BASE || A.kind[r] == K_TRACK || !dom_valid(A.el[r])) continue;
        uint32_t s = dom_slot(A.el[r]);
        while (s && s != top) s = g_dom.parent[s] ? g_dom.parent[s] : g_dom.host[s];
        if (s) row_cancel_noted(r, now);
    }
}

void anim_pseudo_gone(NodeId el, int ps, double now)
{
    int cancel[ANIM_LIST], n = 0;
    FOR_ROWS(r, el)
        if (A.ps[r] == ps && (A.kind[r] == K_TRANS || A.kind[r] == K_ANIM) && n < ANIM_LIST) cancel[n++] = r;
    for (int i = 0; i < n; i++) row_cancel_noted(cancel[i], now);
}

void anim_seed(NodeId el, int ps, const AnimVal base[ANIM_NPROP])
{
    for (int p = 0; p < ANIM_NPROP; p++) {
        if (row_find(el, ps, K_BASE, p, NULL) >= 0) continue;
        int b = row_new(el, ps, K_BASE, p);
        if (b >= 0) A.a[b] = base[p];
    }
}

bool g_anim_no_transitions;   /* (printing: no transition starts from the screen's style to the page's) */
const char *anim_api_web_style(uint32_t el);
/* (a property a script animation gives the element: no transition of it starts, the animation covers it) */
static bool web_animated(NodeId el, int ps, const char *name)
{
    if (ps || !el) return false;
    const char *w = anim_api_web_style(el);
    if (!w) return false;
    size_t n = strlen(name);
    for (const char *q = w; (q = strstr(q, name)) != NULL; q += n)
        if ((q == w || q[-1] == ' ' || q[-1] == ';') && q[n] == ':') return true;
    return false;
}
void anim_box(NodeId el, int ps, const char *spec, const AnimVal base[ANIM_NPROP], bool detect, double now,
              AnimKeyframesFn kf, AnimFrameFn frame, void *ud, AnimVal cur[ANIM_NPROP], bool set[ANIM_NPROP])
{
    const char *at[ANIM_NFIELD], *end[ANIM_NFIELD];
    SpecList L[ANIM_NFIELD];
    if (detect && !g_anim_no_transitions) {   /* (only what looks for new ones reads the lists) */
        spec_split(spec, at, end);
        for (int f = 0; f < ANIM_NFIELD; f++) list_split(at[f], end[f], &L[f]);
    }
    char buf[128];

    if (detect && !g_anim_no_transitions) {
        /* Transitions: the list item covering each property (-1: none). */
        int cover[ANIM_NPROP];
        for (int p = 0; p < ANIM_NPROP; p++) cover[p] = -1;
        int tn = L[ANIM_F_TPROP].n ? L[ANIM_F_TPROP].n : 1;
        for (int j = 0; j < tn; j++) {
            const char *nm = list_item(&L[ANIM_F_TPROP], j, "all", buf, sizeof buf);
            if (!strcasecmp(nm, "all")) for (int p = 0; p < ANIM_NPROP; p++) cover[p] = j;
            else if (anim_prop_of(nm) >= 0) cover[anim_prop_of(nm)] = j;
            /* (a shorthand: its longhands) */
            else if (!strcasecmp(nm, "padding")) for (int p = ANIM_PADDING_TOP; p <= ANIM_PADDING_LEFT; p++) cover[p] = j;
            else if (!strcasecmp(nm, "margin")) for (int p = ANIM_MARGIN_TOP; p <= ANIM_MARGIN_LEFT; p++) cover[p] = j;
            else if (!strcasecmp(nm, "border-width") || !strcasecmp(nm, "border")) {
                for (int p = ANIM_BORDER_TOP; p <= ANIM_BORDER_LEFT; p++) cover[p] = j;
                if (!strcasecmp(nm, "border")) for (int p = ANIM_BC_TOP; p <= ANIM_BC_LEFT; p++) cover[p] = j;   /* (border: its colors too) */
            }
            else if (!strcasecmp(nm, "border-color")) for (int p = ANIM_BC_TOP; p <= ANIM_BC_LEFT; p++) cover[p] = j;
            else if (!strcasecmp(nm, "background")) cover[ANIM_BGCOLOR] = j;
            else if (!strcasecmp(nm, "grid-template") || !strcasecmp(nm, "grid")) { cover[ANIM_GTC] = j; cover[ANIM_GTR] = j; }
            else if (!strcasecmp(nm, "offset")) { cover[ANIM_OFFDIST] = j; cover[ANIM_OFFROT] = j; cover[ANIM_OFFPATH] = j; }
            else if (!strcasecmp(nm, "list-style")) cover[ANIM_LST] = j;
            else if (!strcasecmp(nm, "inset")) for (int p = ANIM_LEFT; p <= ANIM_BOTTOM; p++) cover[p] = j;
            /* (the logical pairs, in a horizontal flow) */
            else if (!strcasecmp(nm, "margin-block")) { cover[ANIM_MARGIN_TOP] = j; cover[ANIM_MARGIN_BOTTOM] = j; }
            else if (!strcasecmp(nm, "margin-inline")) { cover[ANIM_MARGIN_LEFT] = j; cover[ANIM_MARGIN_RIGHT] = j; }
            else if (!strcasecmp(nm, "padding-block")) { cover[ANIM_PADDING_TOP] = j; cover[ANIM_PADDING_BOTTOM] = j; }
            else if (!strcasecmp(nm, "padding-inline")) { cover[ANIM_PADDING_LEFT] = j; cover[ANIM_PADDING_RIGHT] = j; }
            else if (!strcasecmp(nm, "inset-block")) { cover[ANIM_TOP] = j; cover[ANIM_BOTTOM] = j; }
            else if (!strcasecmp(nm, "inset-inline")) { cover[ANIM_LEFT] = j; cover[ANIM_RIGHT] = j; }
        }
        /* (its base and transition rows by property, from one walk of its rows,
         * each the first as row_find has it: a row_find of each kind for each
         * property walked them all, every layout, for every element with a
         * transition: "all" makes a base row per property) */
        int brow[ANIM_NPROP], trow[ANIM_NPROP];
        for (int p = 0; p < ANIM_NPROP; p++) brow[p] = trow[p] = -1;
        FOR_ROWS(r, el) {
            if (A.ps[r] != ps || A.prop[r] >= ANIM_NPROP) continue;
            if (A.kind[r] == K_BASE && brow[A.prop[r]] < 0) brow[A.prop[r]] = r;
            else if (A.kind[r] == K_TRANS && trow[A.prop[r]] < 0) trow[A.prop[r]] = r;
        }
        /* (each list entry's duration and delay parsed once: "all" has every property ask for the same one,
         * and parsing them per property per element was most of a layout's animate step) */
        enum { JT_N = 16 };
        double jt_dur[JT_N], jt_delay[JT_N];
        unsigned jt_have = 0;
        for (int p = 0; p < ANIM_NPROP; p++) {
            int b = brow[p], t = trow[p];
            int j = cover[p];
            double dur = 0, delay = 0;
            if (j >= 0 && j < JT_N && (jt_have >> j & 1u)) { dur = jt_dur[j]; delay = jt_delay[j]; }
            else if (j >= 0) {
                dur = parse_time(list_item(&L[ANIM_F_TDUR], j, "0s", buf, sizeof buf));
                delay = parse_time(list_item(&L[ANIM_F_TDELAY], j, "0s", buf, sizeof buf));
                if (j < JT_N) { jt_dur[j] = dur; jt_delay[j] = delay; jt_have |= 1u << j; }
            }
            if (j < 0 || dur + (delay > 0 ? delay : 0) <= 0) {
                /* (not transitioned: what ran is cancelled) */
                if (t >= 0) { note_cancel(t, ANIM_EV_TCANCEL, now); row_free(t); }
                if (b >= 0) row_free(b);
                continue;
            }
            if (b < 0) {
                b = row_new(el, ps, K_BASE, p);
                if (b >= 0) A.a[b] = base[p];
                continue;
            }
            if (val_same(&A.a[b], &base[p])) continue;
            AnimVal from = t >= 0 ? trans_value(t, now) : A.a[b];
            /* (a running one's value now: a transform's list mixed into one of the ring's eight buffers, or the
             * row's own copy, freed with it below; kept here, and the new row given its own.  Kept as it was,
             * eight mixes later it was another element's: the loading bar retargeted as a page's first frame
             * showed was drawn with the tab spinner's rotate() for a moment, or not at all, and its list
             * matching nothing, flipped to the end halfway instead of going there) */
            char from_tf_[sizeof t_tf_ring[0]];
            if (from.tf) { snprintf(from_tf_, sizeof from_tf_, "%s", from.tf); from.tf = from_tf_; }
            bool cur_both = A.a[b].ok == 3 && base[p].ok == 3;   /* (a border color that is currentcolor before and after: the color's transition, not one of its own) */
            if (t >= 0) { note_cancel(t, ANIM_EV_TCANCEL, now); row_free(t); }
            A.a[b] = base[p];
            if (cur_both && t < 0) continue;
            if ((dur <= 0 && delay <= 0) || !from.ok || !base[p].ok || val_same(&from, &base[p])) continue;
            /* (italic doesn't transition) */
            if (p == ANIM_FONT_STYLE && (from.y > 0.5f || base[p].y > 0.5f)) continue;
            /* (what comes down from a parent that is transitioning it doesn't start one) */
            if (inherited_run(el, ps, p, &base[p], now) >= 0) continue;
            /* (nor a length in em that moves with the font size a parent is transitioning) */
            bool len_ = p <= ANIM_BOTTOM || p == ANIM_WIDTH || p == ANIM_HEIGHT || (p >= ANIM_PADDING_TOP && p <= ANIM_BORDER_LEFT) || p == ANIM_LETTER_SPACING || p == ANIM_WORD_SPACING;
            if (len_ && !ps && dom_parent(el) && row_find(dom_parent(el), 0, K_TRANS, ANIM_FONT_SIZE, NULL) >= 0) continue;
            if (web_animated(el, ps, k_props[p])) continue;
            t = row_new(el, ps, K_TRANS, p);
            if (t < 0) continue;
            A.a[t] = from;
            if (from.tf) { A.own[t] = strdup(from.tf); A.a[t].tf = A.own[t]; }
            A.b[t] = base[p];
            A.start[t] = now;
            A.dur[t] = dur;
            A.delay[t] = delay;
            parse_ease(list_item(&L[ANIM_F_TEASE], j, "ease", buf, sizeof buf), &A.ease[t], A.ep[t]);
            snprintf(A.name[t], sizeof A.name[t], "%s", k_props[p]);
        }

        /* Animations: those animation-name names, started when new. */
        for (int j = 0; j < L[ANIM_F_NAME].n; j++) {
            const char *nm = list_item(&L[ANIM_F_NAME], j, "none", buf, sizeof buf);
            char name[64];
            snprintf(name, sizeof name, "%s", nm);
            size_t nl = strlen(name);
            bool quoted_ = false;   /* (a string: whatever it says, a name) */
            if (nl >= 2 && (name[0] == '"' || name[0] == '\'') && name[nl - 1] == name[0]) {
                memmove(name, name + 1, nl - 2);
                name[nl - 2] = 0;
                quoted_ = true;
            }
            if (!name[0] || (!quoted_ && !strcasecmp(name, "none"))) continue;
            int r = row_find(el, ps, K_ANIM, -1, name);
            if (r >= 0) {
                anim_timing(r, L, j, now);
                bset(A.seen, r, true);
                /* (frames with var() in them: their values again, the element's custom properties may have changed) */
                const float *offs0;
                const void *const *decls0;
                const int *counts0;
                int fn0 = kf && frame ? kf(ud, name, &offs0, &decls0, &counts0) : -1;
                bool hv = false;
                for (int i = 0; i < fn0 && !hv; i++) {
                    const CssDeclaration *fd = (const CssDeclaration *)decls0[i];
                    for (int q = 0; q < counts0[i] && !hv; q++) hv = fd[q].value && strstr(fd[q].value, "var(");
                }
                for (int i = 0; hv && i < fn0; i++) {
                    AnimVal v[ANIM_NPROP];
                    bool has[ANIM_NPROP] = { 0 };
                    frame(ud, decls0[i], counts0[i], v, has);
                    for (int t = 0; t < A.n; t++) {
                        if (!bit(A.alive, t) || A.kind[t] != K_TRACK || A.owner[t] != r || !has[A.prop[t]]) continue;
                        for (int k = 0; k < A.kfn[t]; k++) if (A.kfo[t][k] == offs0[i]) A.kfv[t][k] = v[A.prop[t]];
                    }
                }
                continue;
            }
            const float *offs;
            const void *const *decls;
            const int *counts;
            int fn = kf ? kf(ud, name, &offs, &decls, &counts) : -1;
            if (fn < 0) continue;
            r = row_new(el, ps, K_ANIM, ANIM_NPROP);
            if (r < 0) continue;
            snprintf(A.name[r], sizeof A.name[r], "%s", name);
            A.start[r] = now;
            anim_timing(r, L, j, now);
            bset(A.seen, r, true);
            /* (a track per property the frames set) */
            int track[ANIM_NPROP];
            for (int p = 0; p < ANIM_NPROP; p++) track[p] = -1;
            for (int i = 0; i < fn; i++) {
                AnimVal v[ANIM_NPROP];
                bool has[ANIM_NPROP] = { 0 };
                frame(ud, decls[i], counts[i], v, has);
                for (int p = 0; p < ANIM_NPROP; p++) {
                    if (!has[p]) continue;
                    if (track[p] < 0) {
                        track[p] = row_new(el, ps, K_TRACK, p);
                        if (track[p] < 0) continue;
                        A.owner[track[p]] = r;
                        A.a[track[p]] = base[p];
                    }
                    int t = track[p], k = A.kfn[t];
                    /* (frames at one offset: the last) */
                    if (k && A.kfo[t][k - 1] == offs[i]) k--;
                    if (k >= ANIM_KF) continue;
                    A.kfo[t][k] = offs[i];
                    A.kfv[t][k] = v[p];
                    A.kfe[t][k] = 0;
                    {
                        /* (its own animation-timing-function) */
                        const CssDeclaration *fd = (const CssDeclaration *)decls[i];
                        for (int q = 0; q < counts[i]; q++)
                            if (fd[q].property && fd[q].value && !strcasecmp(fd[q].property, "animation-timing-function")) {
                                uint8_t ek = 0;
                                parse_ease(fd[q].value, &ek, A.kfp[t][k]);
                                A.kfe[t][k] = (uint8_t)(ek + 1);
                            }
                    }
                    A.kfn[t] = (uint8_t)(k + 1);
                }
            }
        }
        /* (the animations it no longer names stop; freed after the walk,
         * which their tracks are in) */
        int gone[ANIM_LIST], ng = 0;
        FOR_ROWS(r, el) {
            if (A.ps[r] != ps || A.kind[r] != K_ANIM) continue;
            if (!bit(A.seen, r)) { if (ng < ANIM_LIST) gone[ng++] = r; }
            else bset(A.seen, r, false);
        }
        for (int i = 0; i < ng; i++) {
            if (!bit(A.ev_end, gone[i])) note_cancel(gone[i], ANIM_EV_ACANCEL, now);
            anim_free(gone[i]);
        }
    }

    /* (which properties anything moves, from one walk of its rows and one of
     * its parent's: anim_value walked them three times for each property) */
    int tr0[ANIM_NPROP];
    unsigned char has_tr[ANIM_NPROP], has_trans[ANIM_NPROP], has_base[ANIM_NPROP], up_trans[ANIM_NPROP];
    for (int p = 0; p < ANIM_NPROP; p++) { tr0[p] = -1; has_tr[p] = has_trans[p] = has_base[p] = up_trans[p] = 0; }
    FOR_ROWS(r, el) {
        if (A.ps[r] != ps || A.prop[r] >= ANIM_NPROP) continue;
        int p = A.prop[r];
        if (A.kind[r] == K_TRACK) { has_tr[p] = 1; if (tr0[p] < 0) tr0[p] = r; }
        else if (A.kind[r] == K_TRANS) has_trans[p] = 1;
        else if (A.kind[r] == K_BASE) has_base[p] = 1;
    }
    {
        NodeId up = ps ? el : dom_parent(el);
        if (up) FOR_ROWS(r, up) if (A.ps[r] == 0 && A.kind[r] == K_TRANS && A.prop[r] < ANIM_NPROP) up_trans[A.prop[r]] = 1;
    }
    for (int p = 0; p < ANIM_NPROP; p++) {
        set[p] = false;
        int tr = tr0[p];
        if (tr >= 0) A.a[tr] = base[p];
        if (!has_tr[p] && !has_trans[p] && !(has_base[p] && up_trans[p])) continue;   /* (nothing moves it: anim_value says so) */
        if (anim_value(el, ps, p, now, &cur[p])) set[p] = cur[p].ok;
    }
}

/* ---- Events ---- */

static int emit(AnimEvent *out, int n, int r, int type, double elapsed_ms)
{
    AnimEvent *e = &out[n];
    e->el = A.el[r];
    e->ps = A.ps[r];
    e->type = (uint8_t)type;
    snprintf(e->name, sizeof e->name, "%s", A.name[r]);
    e->elapsed = elapsed_ms / 1000.0;
    e->row = r;
    e->gen = A.gen[r];
    return n + 1;
}

/* The alive transition and animation rows, found again when rows came or went (a row's kind is set when it is
 * made): a page keeps thousands of idle transition bases, and the tick and the moving-documents scan walked
 * them all at every timer turn (~3% of YouTube's watch replay).  CYBER_ANIM_ACTIVE_LIST=0: walked */
static int *g_act, g_act_n, g_act_cap;
static uint64_t g_act_gen = ~0ull;
static int anim_active_list_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_ANIM_ACTIVE_LIST"); on = !(e && e[0] == '0'); }
    return on;
}
static bool anim_active_refresh(void)
{
    if (g_act_gen == g_anim_rows_gen) return true;
    if (g_act_cap < A.n) {
        int nc = A.cap > A.n ? A.cap : A.n;
        int *na = (int *)realloc(g_act, sizeof(int) * (size_t)nc);
        if (!na) return false;
        g_act = na;
        g_act_cap = nc;
    }
    g_act_n = 0;
    for (int r = 0; r < A.n; r++)
        if ((A.kind[r] == K_TRANS || A.kind[r] == K_ANIM) && bit(A.alive, r)) g_act[g_act_n++] = r;
    g_act_gen = g_anim_rows_gen;
    return true;
}

int anim_tick(double now, AnimEvent *out, int cap, bool *live)
{
    int n = 0;
    *live = false;
    (void)now;
    /* (idle rows -- bases, tracks -- only matter here when their element left the document: while neither the
     * tree nor the rows changed since a whole walk, the transition and animation rows alone) */
    static uint64_t full_sv = ~0ull, full_rg = ~0ull;
    bool act_ = anim_active_list_on() && full_sv == g_dom.structure_version && full_rg == g_anim_rows_gen &&
                anim_active_refresh();
    int ln_ = act_ ? g_act_n : A.n;
    bool broke_ = false;
    while (g_ncancels > 0 && n + 4 < cap) out[n++] = g_cancels[--g_ncancels];
    /* (an element's rows are mostly together: "transition: all" keeps one per property, and walking up
     * to the document for each was most of a tick) */
    NodeId last_el = 0;
    bool last_in = false;
    /* (and each row's answer kept while the tree has not changed: a page with hundreds of animated elements
     * walked to the document for each, every tick.  CYBER_ANIM_CONN_CACHE=0: walked) */
    static int cc_env = -1;
    if (cc_env < 0) { const char *e_ = getenv("CYBER_ANIM_CONN_CACHE"); cc_env = !(e_ && e_[0] == '0'); }
    static NodeId *cc_el;
    static int cc_cap;
    static uint64_t cc_ver = ~0ull;
    bool cc_ = cc_env;
    if (cc_ && cc_cap < A.n) {
        int nc_ = A.cap > A.n ? A.cap : A.n;
        NodeId *ne_ = (NodeId *)realloc(cc_el, sizeof(NodeId) * (size_t)nc_);
        if (ne_) { memset(ne_ + cc_cap, 0, sizeof(NodeId) * (size_t)(nc_ - cc_cap)); cc_el = ne_; cc_cap = nc_; }
        else cc_ = false;
    }
    if (cc_ && cc_ver != g_dom.structure_version) {
        memset(cc_el, 0, sizeof(NodeId) * (size_t)cc_cap);
        cc_ver = g_dom.structure_version;
    }
    for (int k_ = 0; k_ < ln_; k_++) {
        int r = act_ ? g_act[k_] : k_;
        if (!bit(A.alive, r)) continue;
        NodeId el = A.el[r];
        bool in_;
        if (el && el == last_el) in_ = last_in;
        else if (cc_ && el && r < cc_cap && cc_el[r] == el && dom_valid(el)) { in_ = true; last_el = el; last_in = in_; }
        else {
            in_ = dom_valid(el) && dom_is_connected(el); last_el = el; last_in = in_;
            if (cc_ && r < cc_cap) cc_el[r] = in_ ? el : 0;
        }
        if (!in_) {
            /* (the element left: what ran is cancelled, and says so) */
            if (dom_valid(el)) {
                if (A.kind[r] == K_TRANS) note_cancel(r, ANIM_EV_TCANCEL, now);
                else if (A.kind[r] == K_ANIM && !bit(A.ev_end, r)) note_cancel(r, ANIM_EV_ACANCEL, now);
            }
            if (A.kind[r] == K_ANIM) anim_free(r);
            else if (A.kind[r] != K_TRACK) row_free(r);
            continue;
        }
        if (n + 3 > cap) { *live = true; broke_ = true; break; }
        if (A.kind[r] == K_TRANS) {
            double t = row_time(r, now) - A.start[r];
            double el0 = A.delay[r] < 0 ? -A.delay[r] : 0;
            if (el0 > A.dur[r]) el0 = A.dur[r];
            if (!bit(A.ev_run, r)) { n = emit(out, n, r, ANIM_EV_TRUN, el0); bset(A.ev_run, r, true); }
            if (t >= A.delay[r] && !bit(A.ev_start, r)) { n = emit(out, n, r, ANIM_EV_TSTART, el0); bset(A.ev_start, r, true); }
            if (t >= A.delay[r] + A.dur[r]) {
                n = emit(out, n, r, ANIM_EV_TEND, A.dur[r]);
                row_free(r);
                continue;
            }
            *live = true;
        } else if (A.kind[r] == K_ANIM) {
            if (bit(A.ev_end, r)) continue;
            double t = row_time(r, now) - A.start[r] - A.delay[r];
            double active = isinf(A.iters[r]) ? INFINITY : A.dur[r] * A.iters[r];
            *live = true;
            if (t < 0) continue;
            if (!bit(A.ev_start, r)) {
                n = emit(out, n, r, ANIM_EV_ASTART, A.delay[r] < 0 ? -A.delay[r] : 0);
                bset(A.ev_start, r, true);
                /* (it starts in the iteration a negative delay puts it in) */
                if (A.dur[r] > 0) A.iter[r] = (int)floor((t < active ? t : 0) / A.dur[r]);
            }
            if (t >= active) {
                n = emit(out, n, r, ANIM_EV_AEND, active);
                bset(A.ev_end, r, true);
                continue;
            }
            if (A.dur[r] > 0) {
                int it = (int)floor(t / A.dur[r]);
                if (it > A.iter[r]) {
                    A.iter[r] = it;
                    n = emit(out, n, r, ANIM_EV_AITER, it * A.dur[r]);
                }
            }
        }
    }
    if (!act_ && !broke_) { full_sv = g_dom.structure_version; full_rg = g_anim_rows_gen; }
    while (g_ncancels > 0 && n + 4 < cap) out[n++] = g_cancels[--g_ncancels];
    return n;
}

/* (the documents found again only after rows or the tree changed: each frame walked every row, a page's thousands of
 * idle transition bases included.  CYBER_ANIM_DOCS_MEMO=0: each time) */
int anim_docs(NodeId *out, int cap)
{
    static int memo_env = -1;
    if (memo_env < 0) { const char *e = getenv("CYBER_ANIM_DOCS_MEMO"); memo_env = !(e && e[0] == '0'); }
    enum { MEMO_MAX = 16 };
    static NodeId m_docs[MEMO_MAX];
    static int m_n = -1, m_cap;
    static uint64_t m_rows, m_sv;
    if (memo_env && m_n >= 0 && m_cap == cap && m_rows == g_anim_rows_gen && m_sv == g_dom.structure_version) {
        int n = 0;
        for (int i = 0; i < m_n; i++) if (dom_valid(m_docs[i])) out[n++] = m_docs[i];
        return n;
    }
    int n = 0;
    for (int r = 0; r < A.n; r++) {
        if (!bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        NodeId d = dom_owner(A.el[r]);
        int i = 0;
        while (i < n && out[i] != d) i++;
        if (i == n && n < cap) out[n++] = d;
    }
    if (cap <= MEMO_MAX) {
        for (int i = 0; i < n; i++) m_docs[i] = out[i];
        m_n = n; m_cap = cap; m_rows = g_anim_rows_gen; m_sv = g_dom.structure_version;
    } else m_n = -1;
    return n;
}

static bool row_still(int r, double now);
int anim_moving_docs(NodeId *out, int cap)
{
    int n = 0;
    double now_ = anim_now();
    bool act_ = anim_active_list_on() && anim_active_refresh();
    int ln_ = act_ ? g_act_n : A.n;
    for (int k_ = 0; k_ < ln_; k_++) {
        int r = act_ ? g_act[k_] : k_;
        if (A.kind[r] == K_BASE || A.kind[r] == K_TRACK || !bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        if (A.kind[r] != K_TRANS && row_still(r, now_)) continue;
        NodeId d = dom_owner(A.el[r]);
        int i = 0;
        while (i < n && out[i] != d) i++;
        if (i == n && n < cap) out[n++] = d;
    }
    return n;
}

/* ---- getAnimations() ---- */

/* (all: the ended ones that fill nothing too, not cancelled ones: a scroll-driven animation's driver brings them back) */
int anim_list_all(NodeId el, int *rows, int cap, bool all)
{
    int n = 0;
    /* (transitions first, then animations: CSS Transitions 2 / Animations 2
     * composite order) */
    for (int kind = K_TRANS; kind <= K_ANIM; kind++)
        FOR_ROWS(r, el)
            if (A.kind[r] == kind && !(kind == K_ANIM && bit(A.ev_end, r) && (bit(A.killed, r) || (!all && !(A.fill[r] & F_FORWARDS)))) && n < cap)
                rows[n++] = r;
    /* (the list runs newest first) */
    for (int i = 0, j = n - 1; i < j; i++, j--) {
        if (A.kind[rows[i]] != A.kind[rows[j]]) continue;
        int t = rows[i]; rows[i] = rows[j]; rows[j] = t;
    }
    return n;
}

int anim_list(NodeId el, int *rows, int cap) { return anim_list_all(el, rows, cap, false); }

/* The elements with CSS animations (ended ones too), each once, in no order: up to cap. */
int anim_elements(NodeId *out, int cap)
{
    int n = 0;
    for (int r = 0; r < A.n && n < cap; r++) {
        if (!bit(A.alive, r) || A.kind[r] != K_ANIM) continue;
        NodeId e = A.el[r];
        bool dup = false;
        /* (an element's rows are usually next to each other: the last few are enough to look back at) */
        for (int k = n - 1; k >= 0 && k >= n - 8; k--) if (out[k] == e) { dup = true; break; }
        if (!dup) out[n++] = e;
    }
    return n;
}

uint32_t anim_row_gen(int r) { return r >= 0 && r < A.n ? A.gen[r] : 0; }

bool anim_row_info(int r, uint32_t gen, int *kind, const char **name, NodeId *el, int *ps)
{
    if (r < 0 || r >= A.n || !bit(A.alive, r) || A.gen[r] != gen) return false;
    if (kind) *kind = A.kind[r] == K_TRANS ? 1 : 2;
    if (name) *name = A.name[r];
    if (el) *el = A.el[r];
    if (ps) *ps = A.ps[r];
    return true;
}

void anim_row_values(int r, double now, void (*fn)(void *ud, const char *prop, const char *value), void *ud)
{
    if (r < 0 || r >= A.n || !bit(A.alive, r)) return;
    char buf[96];
    if (A.kind[r] == K_TRANS) {
        AnimVal v = trans_value(r, now);
        anim_val_css(A.prop[r], &v, buf, sizeof buf);
        fn(ud, k_props[A.prop[r]], buf);
        return;
    }
    FOR_ROWS(t, A.el[r]) {
        AnimVal v;
        if (A.kind[t] != K_TRACK || A.owner[t] != r || !track_value(t, now, &v)) continue;
        anim_val_css(A.prop[t], &v, buf, sizeof buf);
        fn(ud, k_props[A.prop[t]], buf);
    }
}

bool anim_row_ends(int r, uint32_t gen, char *from, char *to, size_t cap, const char **prop)
{
    if (r < 0 || r >= A.n || !bit(A.alive, r) || A.gen[r] != gen || A.kind[r] != K_TRANS) return false;
    anim_val_css(A.prop[r], &A.a[r], from, cap);
    anim_val_css(A.prop[r], &A.b[r], to, cap);
    *prop = k_props[A.prop[r]];
    return true;
}

bool anim_row_timing(int r, uint32_t gen, double now, AnimRowTiming *out)
{
    if (!anim_row_info(r, gen, NULL, NULL, NULL, NULL)) return false;
    out->start = A.start[r];
    out->delay = A.delay[r];
    out->duration = A.dur[r];
    out->iterations = A.kind[r] == K_TRANS ? 1 : A.iters[r];
    out->current = row_time(r, now) - A.start[r];
    out->paused = bit(A.paused, r);
    out->ended = A.kind[r] == K_ANIM && bit(A.ev_end, r);
    out->fill = A.fill[r];
    out->direction = A.dir[r];
    return true;
}

void anim_row_set_time(int r, uint32_t gen, double now, double t)
{
    if (!anim_row_info(r, gen, NULL, NULL, NULL, NULL)) return;
    A.start[r] = row_time(r, now) - t;
    if (A.kind[r] != K_ANIM) return;
    /* (back before its end or start: those can come again) */
    double local = t - A.delay[r], active = isinf(A.iters[r]) ? INFINITY : A.dur[r] * A.iters[r];
    if (local < active) bset(A.ev_end, r, false);
    if (local < 0) { bset(A.ev_start, r, false); A.iter[r] = 0; }
    /* (forward over an iteration's end: the next frame's event is for it; back: none) */
    else if (A.dur[r] > 0) {
        int it = (int)floor((local < active ? local : 0) / A.dur[r]);
        if (it < A.iter[r] || !bit(A.ev_start, r)) A.iter[r] = it;
    }
}

void anim_row_set_timing(int r, uint32_t gen, int which, double v)
{
    if (!anim_row_info(r, gen, NULL, NULL, NULL, NULL) || A.kind[r] != K_ANIM) return;
    if (which == 0 && v >= 0.0) { A.dur[r] = v; bset(A.t_dur, r, true); }
    else if (which == 1) { A.delay[r] = v; bset(A.t_delay, r, true); }
    else if (which == 2 && v >= 0.0) { A.iters[r] = v; bset(A.t_iter, r, true); }
}

void anim_row_set_start(int r, uint32_t gen, double start)
{
    if (anim_row_info(r, gen, NULL, NULL, NULL, NULL)) A.start[r] = start;
}

void anim_row_pause(int r, uint32_t gen, double now, bool paused)
{
    if (!anim_row_info(r, gen, NULL, NULL, NULL, NULL)) return;
    if (paused && !bit(A.paused, r)) A.pause_at[r] = now;
    else if (!paused && bit(A.paused, r)) A.start[r] += now - A.pause_at[r];
    bset(A.paused, r, paused);
    bset(A.held, r, true);
}

void anim_row_cancel(int r)
{
    if (r < 0 || r >= A.n || !bit(A.alive, r)) return;
    if (A.kind[r] == K_ANIM) {
        /* (kept, inert: the style naming it doesn't start it again) */
        bset(A.killed, r, true);
        bset(A.ev_run, r, true); bset(A.ev_start, r, true); bset(A.ev_end, r, true);
        dom_mark_dirty(A.el[r], DOMF_DIRTY_ATTR);
    } else {
        /* (a transition cancelled by script: its transitioncancel) */
        if (A.kind[r] == K_TRANS) note_cancel(r, ANIM_EV_TCANCEL, anim_now());
        row_free(r);
    }
}

/* (debugging: the live rows, CYBER_FRAME_LOG) */
void anim_debug_live(void)
{
    for (int r = 0; r < A.n; r++) {
        if (!bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        if (A.kind[r] == K_ANIM && bit(A.ev_end, r)) continue;
        if (A.kind[r] != K_ANIM && A.kind[r] != K_TRANS) continue;
        const char *c = dom_get_attr_str(A.el[r], "class"), *id = dom_get_attr_str(A.el[r], "id");
        fprintf(stderr, "[anim] %s <%s#%s.%.50s> %s dur %.0f iters %g\n", A.kind[r] == K_ANIM ? "anim" : "trans",
                dom_tag_name(A.el[r]), id ? id : "", c ? c : "", A.kind[r] == K_ANIM ? (A.name[r] ? A.name[r] : "?") : k_props[A.prop[r]],
                A.dur[r], A.kind[r] == K_ANIM ? A.iters[r] : 1.0);
    }
}

/* Whether a frame of what runs now can change what a layout query on `who`
 * reads: anything that moves a property the layout of others reads (a size,
 * an inset, a font), or a paint-only one (transform, opacity, colors,
 * filters) on who or above it (its box, its inherited style), or below it
 * for an ask of its scroll extent (`extent`). */
static bool row_paint_only(int r)
{
    if (A.kind[r] == K_ANIM) return true;
    /* (a base row only remembers a value for a transition to start from: no box or color sees it come or go --
     * counted as a layout's, every thumbnail YouTube adds with transition: all made ~40, and each forced the
     * next layout query to lay the page out anew) */
    if (A.kind[r] == K_BASE) return true;
    if (A.kind[r] != K_TRACK && A.kind[r] != K_TRANS) return false;
    int p = A.prop[r];
    /* (a transform moves what is anchored to the box, once a page positions by anchors) */
    extern bool layout_anchor_moved_by(uint32_t e);
    return p == ANIM_OPACITY || p == ANIM_CLIP_PATH || p == ANIM_FILTER || p == ANIM_BACKDROP || ANIM_IS_COLOR(p) ||
           ((p == ANIM_TRANSFORM || p == ANIM_ROTATE || p == ANIM_SCALE) && !layout_anchor_moved_by(A.el[r]));
}

void anim_debug_layout_rows(void)
{
    for (int r = 0; r < A.n; r++) {
        if (!bit(A.alive, r) || row_paint_only(r) || !dom_valid(A.el[r])) continue;
        const char *cl = dom_get_attr_str(A.el[r], "class");
        fprintf(stderr, "[LQ]   layout row %d: kind %d prop %s on <%s.%.40s>\n", r, (int)A.kind[r], A.prop[r] >= 0 && A.prop[r] < ANIM_NPROP ? k_props[A.prop[r]] : "?",
                dom_tag_name(A.el[r]), cl ? cl : "");
    }
}

static bool row_color_only(int r)
{
    if (A.kind[r] == K_BASE) return true;   /* (nothing seen: row_paint_only) */
    if (A.kind[r] != K_TRACK && A.kind[r] != K_TRANS) return false;
    int p = A.prop[r];
    /* (not a filter: one makes a containing block for fixed boxes in it) */
    return p == ANIM_OPACITY || p == ANIM_CLIP_PATH || ANIM_IS_COLOR(p);
}

bool anim_live_affects(NodeId who, int ask) { return anim_live_affects_ex(who, ask, NULL); }
/* (opacity, filters, clip-path and colors that don't inherit: no box
 * moves, and the animated element's own computed value is read live) */
static bool row_query_blind(int r)
{
    if (A.kind[r] != K_TRACK && A.kind[r] != K_TRANS) return true;
    int p = A.prop[r];
    return p == ANIM_OPACITY || p == ANIM_CLIP_PATH || p == ANIM_FILTER || p == ANIM_BACKDROP || (ANIM_IS_COLOR(p) && p != ANIM_COLOR);
}
bool anim_live_affects_ex(NodeId who, int ask, bool (*skip)(NodeId el))
{
    /* (no element asked about (the viewport's, every observed size): what
     * moves a box, and for what isn't a size, a transform or color anywhere) */
    bool nowho = !dom_valid(who);
    static int dbg = -1;
    if (dbg < 0) { extern const char *cyber_getenv(const char *); dbg = cyber_getenv("CYBER_ANIM_WHY") ? 1 : 0; }
    /* (the rows a query can see, found again only after rows came or went: each layout query of an
     * intersection observer walked every row, YouTube's thousands of idle transition bases included --
     * 15% of the watch page's load.  A row's kind, property and element never change.
     * CYBER_ANIM_LQ_MEMO=0: every row each time) */
    static int memo_env = -1;
    if (memo_env < 0) { const char *e_ = getenv("CYBER_ANIM_LQ_MEMO"); memo_env = !(e_ && e_[0] == '0'); }
    static int *m_rows, m_n, m_cap;
    static uint64_t m_gen = ~0ull;
    if (memo_env && m_gen != g_anim_rows_gen) {
        m_n = 0;
        for (int r = 0; r < A.n; r++) {
            if (!bit(A.alive, r) || row_query_blind(r)) continue;
            if (m_n == m_cap) {
                int c = m_cap ? m_cap * 2 : 64;
                int *q = (int *)realloc(m_rows, (size_t)c * sizeof(int));
                if (!q) { m_gen = ~0ull; memo_env = 0; break; }
                m_rows = q; m_cap = c;
            }
            m_rows[m_n++] = r;
        }
        if (memo_env) m_gen = g_anim_rows_gen;
    }
    int lim = memo_env ? m_n : A.n;
    for (int i = 0; i < lim; i++) {
        int r = memo_env ? m_rows[i] : i;
        if (!bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        if (row_query_blind(r)) continue;
        int p = A.prop[r];
        NodeId e = A.el[r];
        bool moves = p == ANIM_TRANSFORM || p == ANIM_ROTATE || p == ANIM_SCALE;   /* (the box and those inside it) */
        { extern bool layout_anchor_moved_by(uint32_t e);
          if (moves && layout_anchor_moved_by(e)) {
              if (dbg) { const char *cl_ = dom_get_attr_str(e, "class"); fprintf(stderr, "[anim-why] anchor moved by %s on <%s.%.40s>\n", k_props[p], dom_tag_name(e), cl_ ? cl_ : ""); }
              return true;
          } }   /* (and what is anchored to them, its size too: position-area) */
        if (!moves && p != ANIM_COLOR) { if (dbg) fprintf(stderr, "[anim-why] prop %s on <%s>\n", k_props[p], dom_tag_name(e)); return true; }
        /* (a size: neither a transform nor a color changes one) */
        if (ask == ANIM_ASK_SIZE) continue;
        if (nowho && skip && moves && skip(e)) continue;   /* (a hit test: nothing of it can be hit) */
        if (nowho) {
            if (dbg) { const char *cl_ = dom_get_attr_str(e, "class"); fprintf(stderr, "[anim-why] nowho: %s on <%s.%.40s> kind %d\n", k_props[p], dom_tag_name(e), cl_ ? cl_ : "", (int)A.kind[r]); }
            return true;
        }
        /* (a transform: the geometry of its box and those inside it; color: the
         * style that inherits it) */
        if (moves ? ask == ANIM_ASK_STYLE : ask != ANIM_ASK_STYLE) continue;
        for (NodeId n = moves ? who : dom_parent(who); dom_valid(n); n = dom_parent(n))   /* (color: who's own is read live) */
            if (n == e) { if (dbg) fprintf(stderr, "[anim-why] %s on <%s> above\n", k_props[p], dom_tag_name(e)); return true; }
        /* (a transform under the asked box: its scroll extent) */
        if (moves && ask == ANIM_ASK_EXTENT)
            for (NodeId n = e; dom_valid(n); n = dom_parent(n)) if (n == who) { if (dbg) fprintf(stderr, "[anim-why] extent\n"); return true; }
    }
    return false;
}

/* Whether what runs now is only animations that loop for ever (a spinner, a
 * pulse): no transition, nothing that ends. */
bool anim_live_loops_only(void)
{
    bool any = false;
    for (int r = 0; r < A.n; r++) {
        if (!bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        if (A.kind[r] == K_TRANS) return false;
        if (A.kind[r] != K_ANIM || bit(A.ev_end, r)) continue;
        if (!isinf(A.iters[r]) || bit(A.paused, r)) return false;
        any = true;
    }
    return any;
}

/* ---- Animations the compositor runs (a browser's tab: css_layout.c) ---- */

/* Whether what runs on el (pseudo ps) is one animation the compositor can run
 * on its own, as Chrome runs one off the main thread: it loops for ever, is
 * playing, and moves only transform and opacity (no transition beside it);
 * the length of one cycle of it (both ways, alternating), ms. */
bool anim_compositable(NodeId el, int ps, double *cycle)
{
    int anims = 0, tracks = 0;
    double cyc = 0.0;
    FOR_ROWS(r, el) {
        if (A.ps[r] != ps || !bit(A.alive, r)) continue;
        if (A.kind[r] == K_TRANS) return false;
        if (A.kind[r] == K_ANIM) {
            if (++anims > 1 || !isinf(A.iters[r]) || bit(A.paused, r) || !(A.dur[r] > 0.0) || A.comp[r]) return false;
            cyc = A.dur[r] * (A.dir[r] == D_ALTERNATE || A.dir[r] == D_ALT_REVERSE ? 2.0 : 1.0);
        } else if (A.kind[r] == K_TRACK) {
            if (A.prop[r] != ANIM_TRANSFORM && A.prop[r] != ANIM_OPACITY) return false;
            tracks++;
        }
    }
    if (anims != 1 || !tracks || cyc < 16.0 || (ps == 0 && anim_api_web_style(el))) return false;   /* (no script animation over it) */
    if (cycle) *cycle = cyc;
    return true;
}

/* Whether what runs on el (pseudo ps) is one animation the GPU process can
 * draw on its own in the page's list (a slot, tab_main.c): playing, on
 * transform and opacity alone (no transition beside it, no script's), on the
 * document's clock; loops for ever (*loop, *span one cycle) or ends within
 * half a minute of now (*span to its end, after which it holds); started
 * (out of its delay). */
bool anim_slottable(NodeId el, int ps, double now, double *span, bool *loop)
{
    int anims = 0, tracks = 0, trans = 0;
    double sp = 0.0;
    bool lp = false;
    /* (or transitions alone, of transform and opacity: to their last end, held there after (their end is the
     * style's own).  CYBER_SLOT_TRANS=0: none, laid out each frame as before -- Gemini's input box faded in for
     * 100 ms as a chat scrolled, the whole page laid out at every display frame of it, 300 a second) */
    static int trans_env = -1;
    if (trans_env < 0) { const char *e = getenv("CYBER_SLOT_TRANS"); trans_env = !(e && e[0] == '0'); }
    FOR_ROWS(r, el) {
        if (A.ps[r] != ps || !bit(A.alive, r)) continue;
        if (A.kind[r] == K_TRANS) {
            if (!trans_env || (A.prop[r] != ANIM_TRANSFORM && A.prop[r] != ANIM_OPACITY) || bit(A.paused, r) || bit(A.killed, r)) return false;
            double end = A.start[r] + A.delay[r] + A.dur[r];
            if (!(end - now > 0.0)) return false;
            if (end - now > sp) sp = end - now;
            trans++;
            continue;
        }
        if (A.kind[r] == K_ANIM) {
            if (++anims > 1 || bit(A.paused, r) || !(A.dur[r] > 0.0) || A.comp[r] || bit(A.killed, r)) return false;
            /* (in its delay: not yet; its samples are its values in effect, held past its end) */
            if (now < A.start[r] + A.delay[r]) return false;
            if (isinf(A.iters[r])) {
                lp = true;
                sp = A.dur[r] * (A.dir[r] == D_ALTERNATE || A.dir[r] == D_ALT_REVERSE ? 2.0 : 1.0);
            } else {
                double end = A.start[r] + A.delay[r] + A.dur[r] * A.iters[r];
                sp = end - now;
                if (!(sp > 0.0) || sp > 30000.0) return false;
            }
        } else if (A.kind[r] == K_TRACK) {
            if (A.prop[r] != ANIM_TRANSFORM && A.prop[r] != ANIM_OPACITY) return false;
            tracks++;
        }
    }
    if (trans ? anims || sp < 16.0 || sp > 30000.0 : anims != 1 || !tracks || sp < 16.0) return false;
    if (ps == 0 && anim_api_web_style(el)) return false;
    *span = sp;
    *loop = lp;
    return true;
}

/* The elements whose animation the compositor runs now (the last layout's). */
#define ANIM_COMP_MAX 96
static NodeId g_comp_el[ANIM_COMP_MAX];
static int g_comp_ps[ANIM_COMP_MAX], g_comp_n;
void anim_comp_clear(void) { g_comp_n = 0; }
void anim_comp_add(NodeId el, int ps)
{
    if (g_comp_n < ANIM_COMP_MAX) { g_comp_el[g_comp_n] = el; g_comp_ps[g_comp_n] = ps; g_comp_n++; }
}

/* Whether all that runs now is run by the compositor: a frame of it needs no
 * layout. */
/* (a row whose values stand still now: its animation paused, ended (held by its fill), or in
 * its delay (the tick after it starts finds it moving, and lays out)) */
static bool row_still(int r, double now)
{
    int a = A.kind[r] == K_ANIM ? r : A.kind[r] == K_TRACK ? A.owner[r] : -1;
    if (a < 0 || a >= A.n || A.kind[a] != K_ANIM || !bit(A.alive, a)) return false;
    return bit(A.paused, a) || bit(A.ev_end, a) || now < A.start[a] + A.delay[a];
}

/* (a transition, or an animation whose values move now, on el: not one paused, held past its end, or in its
 * delay, whose values stand still from frame to frame (an SVG's text kept then, display_list.c)) */
bool anim_has_moving(NodeId el, int ps, double now)
{
    FOR_ROWS(r, el) {
        if (A.ps[r] != ps) continue;
        if (A.kind[r] == K_TRANS) return true;
        if (A.kind[r] == K_ANIM && !row_still(r, now)) return true;
    }
    return false;
}

/* Whether a change of property `prop` on an element with this spec can start a transition (its
 * transition-property list names it, all or a shorthand of it, with a duration or delay past 0), or the spec
 * names an animation at all.  (YouTube's scrub tooltip transitions its opacity alone; it moves by left.) */
bool anim_spec_may_transition(const char *spec, const char *prop)
{
    if (!spec) return false;
    const char *at[ANIM_NFIELD], *end[ANIM_NFIELD];
    SpecList L[ANIM_NFIELD];
    spec_split(spec, at, end);
    for (int f = 0; f < ANIM_NFIELD; f++) list_split(at[f], end[f], &L[f]);
    char buf[128];
    for (int j = 0; j < L[ANIM_F_NAME].n; j++)
        if (strcasecmp(list_item(&L[ANIM_F_NAME], j, "none", buf, sizeof buf), "none")) return true;
    int p = anim_prop_of(prop);
    int tn = L[ANIM_F_TPROP].n ? L[ANIM_F_TPROP].n : 1;
    for (int j = 0; j < tn; j++) {
        const char *nm = list_item(&L[ANIM_F_TPROP], j, "all", buf, sizeof buf);
        bool cov = !strcasecmp(nm, "all") || !strcasecmp(nm, prop) || (p >= 0 && anim_prop_of(nm) == p);
        if (!cov && p >= ANIM_LEFT && p <= ANIM_BOTTOM)
            cov = !strcasecmp(nm, "inset") || (!strcasecmp(nm, "inset-block") && (p == ANIM_TOP || p == ANIM_BOTTOM)) ||
                  (!strcasecmp(nm, "inset-inline") && (p == ANIM_LEFT || p == ANIM_RIGHT));
        /* (a shorthand not known here: it may.  Not a longhand the property table knows, nor a custom property: each
         *  only itself; Gemini's input area, "transition: opacity, visibility", had its animated bottom refused the
         *  paint-only path every frame, visibility unknown here) */
        if (!cov && strcasecmp(nm, "none") && anim_prop_of(nm) < 0 && strcasecmp(nm, "inset") && strncasecmp(nm, "inset-", 6)) {
            const CssPropDef *pd_ = nm[0] == '-' && nm[1] == '-' ? NULL : css_prop_find(nm, strlen(nm));
            cov = !(nm[0] == '-' && nm[1] == '-') && !(pd_ && !pd_->longhands);
        }
        if (!cov) continue;
        char b2[64];
        double dur = parse_time(list_item(&L[ANIM_F_TDUR], j, "0s", b2, sizeof b2));
        double del = parse_time(list_item(&L[ANIM_F_TDELAY], j, "0s", b2, sizeof b2));
        if ((dur > 0 ? dur : 0) + del > 0) return true;
    }
    return false;
}

bool anim_spec_compositor_only(const char *spec)
{
    if (!spec) return false;
    const char *at[ANIM_NFIELD], *end[ANIM_NFIELD];
    SpecList L[ANIM_NFIELD];
    spec_split(spec, at, end);
    for (int f = 0; f < ANIM_NFIELD; f++) list_split(at[f], end[f], &L[f]);
    char buf[128];
    for (int j = 0; j < L[ANIM_F_NAME].n; j++)
        if (strcasecmp(list_item(&L[ANIM_F_NAME], j, "none", buf, sizeof buf), "none")) return false;
    int tn = L[ANIM_F_TPROP].n ? L[ANIM_F_TPROP].n : 1;
    for (int j = 0; j < tn; j++) {
        const char *nm = list_item(&L[ANIM_F_TPROP], j, "all", buf, sizeof buf);
        if (!strcasecmp(nm, "none") || !strcasecmp(nm, "transform") || !strcasecmp(nm, "opacity")) continue;
        char b2[64];
        double dur = parse_time(list_item(&L[ANIM_F_TDUR], j, "0s", b2, sizeof b2));
        double del = parse_time(list_item(&L[ANIM_F_TDELAY], j, "0s", b2, sizeof b2));
        if ((dur > 0 ? dur : 0) + del > 0) return false;   /* (all, or another property, that transitions) */
    }
    return true;
}

/* (anything whose values move from frame to frame: a transition, an animation not paused, ended or in its
 * delay; not the idle transitions' base rows, which anim_any counts: a page with transitions has those always) */
bool anim_moving_any(void)
{
    if (g_ncancels > 0) return true;
    double now_ = anim_now();
    for (int r = 0; r < A.n; r++) {
        if (A.kind[r] == K_BASE || A.kind[r] == K_TRACK || !bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        if (A.kind[r] == K_TRANS || !row_still(r, now_)) return true;
    }
    return false;
}

bool anim_live_composited_only(void)
{
    bool any = false;
    double now_ = anim_now();
    for (int r = 0; r < A.n; r++) {
        /* (the kind first: most rows are idle transition bases, and the others' checks each a cache miss) */
        if (A.kind[r] == K_BASE || !bit(A.alive, r) || !dom_valid(A.el[r])) continue;
        bool in = false;
        for (int k = 0; k < g_comp_n && !in; k++) in = g_comp_el[k] == A.el[r] && g_comp_ps[k] == A.ps[r];
        /* (one standing still the last layout left to the compositor, painted at rest there: laid out
         * once more to paint where it holds (an ended slot's, at rest on the GPU, showed its element
         * again at opacity 1)) */
        if (row_still(r, now_)) { if (in) return false; any = true; continue; }
        if (!in) return false;
        any = true;
    }
    return any;
}
