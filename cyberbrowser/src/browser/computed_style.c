/*
 * computed_style.c - getComputedStyle's values (CSSOM 9 "resolved value"):
 * a live snapshot of one element's style, from the layout's cascade.
 *
 * The snapshot is refreshed when the document changed since it was taken
 * (dom_change_stamp): the cascaded declarations of the element
 * (layout_query_cascade) give each longhand's specified value, shorthands
 * expanded and invalid declarations dropped.  A value is computed when it
 * is read: CSS-wide keywords and inheritance (through a snapshot of the
 * parent, taken when needed), then css_prop_compute and the rules of the
 * properties whose computed values depend on others (font-weight, border
 * widths, display, ...); a rendered element's sizes, margins and paddings
 * are their used values.
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <quickjs.h>
#include "css_props.h"
#include "font_registry.h"
#include "text_shaper.h"
#include "css_parser.h"
#include "dom_js.h"
#include "layout_api.h"
#include "computed_style.h"
#include "css_anim.h"
#include "js_quickjs.h"

uint64_t dom_change_stamp(void);
/* (read once: a call for every declaration otherwise, and each one walks the environment) */
static int g_cs_trace = -1;
#define CST(...) do { if (g_cs_trace < 0) g_cs_trace = getenv("CS_TRACE") != NULL; if (g_cs_trace) { fprintf(stderr, "[cs] " __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } } while (0)

typedef struct Custom { char *name, *value; } Custom;

struct ComputedStyle {
    NodeId el;
    uint64_t stamp;
    bool taken, styled;
    char **spec;        /* [css_prop_count()] the cascaded value, or NULL */
    char **comp;        /* [css_prop_count()] computed values read so far */
    Custom *custom;
    int ncustom;
    LayoutQueryUsed used;
    double root_font_size, vw, vh;
    struct ComputedStyle *parent;
    int pseudo;
    int refs;           /* its holders: whoever made it, children sharing it as their parent, the parent cache */
    double anim_t;      /* (the animation time it was taken at, for the parent cache) */
    uint64_t lay_gen;   /* (and the layout it was taken from) */
    uint64_t key;       /* (layout_query_style_key when taken: the same again, its declarations kept) */
};

ComputedStyle *computed_style_new(NodeId el) {
    ComputedStyle *cs = calloc(1, sizeof *cs);
    if (cs) { cs->el = el; cs->refs = 1; }
    return cs;
}

void computed_style_set_pseudo(ComputedStyle *cs, int ps) {
    if (cs) cs->pseudo = ps;
}

static void snapshot_clear(ComputedStyle *cs) {
    int n = css_prop_count();
    for (int i = 0; cs->spec && i < n; i++) if (cs->spec[i] || cs->comp[i]) { free(cs->spec[i]); free(cs->comp[i]); cs->spec[i] = cs->comp[i] = NULL; }
    for (int i = 0; i < cs->ncustom; i++) { free(cs->custom[i].name); free(cs->custom[i].value); }
    free(cs->custom);
    cs->custom = NULL;
    cs->ncustom = 0;
    if (cs->parent) { computed_style_free(cs->parent); cs->parent = NULL; }
    cs->taken = cs->styled = false;
}

void computed_style_free(ComputedStyle *cs) {
    if (!cs) return;
    if (--cs->refs > 0) return;
    snapshot_clear(cs);
    free(cs->spec);
    free(cs->comp);
    free(cs);
}

static int prop_idx(const CssPropDef *p) { return (int)(p - css_prop_at(0)); }

static void set_spec(ComputedStyle *cs, const CssPropDef *p, const char *v) {
    /* (logical: kept as the physical property it is here) */
    char phys[64];
    if (p->name && css_logical_physical(p->name, cs->used.writing_mode, cs->used.rtl, phys, sizeof phys)) {
        const CssPropDef *pp = css_prop_find(phys, strlen(phys));
        if (pp) p = pp;
    }
    int i = prop_idx(p);
    free(cs->spec[i]);
    /* (the sum it is) */
    if (strstr(v, "calc-mix(")) {
        extern char *css_calc_mix_expand(const char *value);
        char *sum = css_calc_mix_expand(v);
        if (sum) {
            cs->spec[i] = sum;
            return;
        }
    }
    cs->spec[i] = strdup(v);
}

/* One cascaded declaration (in cascade order: the last one wins). */
static bool marker_allows(const char *prop) {
    static const char *const pre[] = { "font", "animation", "transition", "text-emphasis", "color", "content", "cursor", "direction", "hyphens", "letter-spacing",
                                       "line-break", "line-height", "overflow-wrap", "quotes", "tab-size", "text-combine-upright", "text-decoration-skip-ink",
                                       "text-shadow", "text-transform", "unicode-bidi", "white-space", "word-break", "word-spacing", "text-wrap" };
    for (size_t k = 0; k < sizeof pre / sizeof pre[0]; k++)
        if (!strncmp(prop, pre[k], strlen(pre[k]))) return true;
    return false;
}

static bool first_line_allows(const char *prop) {
    static const char *const pre[] = { "background", "color", "font", "letter-spacing", "word-spacing", "opacity", "text-", "line-height",
                                       "vertical-align", "ruby-", "-webkit-text", "white-space" };
    for (size_t k = 0; k < sizeof pre / sizeof pre[0]; k++)
        if (!strncmp(prop, pre[k], strlen(pre[k]))) return true;
    return false;
}

/* (a declaration's longhands, and a longhand's parsed value, by property and
 * text: the same rules' declarations come again at each cascade, every
 * getComputedStyle after a change; the parser's state here is always its
 * default one, so what it gives is the text's alone; CYBER_CS_MEMO=0 off) */
typedef struct { const CssPropDef *p; char *val; int n; char **vals; char *parsed; bool parse; } CsMemo;
static CsMemo g_csm[2048];
static int g_csm_on = -1;
static CsMemo *csm_slot(const CssPropDef *p, const char *value, bool parse) {
    if (g_csm_on < 0) { const char *e = getenv("CYBER_CS_MEMO"); g_csm_on = !(e && e[0] == '0'); }
    if (!g_csm_on) return NULL;
    uint32_t h = 2166136261u ^ (uint32_t)(uintptr_t)p ^ (parse ? 0x9e3779b9u : 0u);
    for (const unsigned char *s = (const unsigned char *)value; *s; s++) h = (h ^ *s) * 16777619u;
    return &g_csm[(h ^ (h >> 15)) & 2047];
}
static bool csm_hit(const CsMemo *m, const CssPropDef *p, const char *value, bool parse) {
    return m && m->val && m->p == p && m->parse == parse && !strcmp(m->val, value);
}
static void csm_clear(CsMemo *m) {
    for (int i = 0; m->vals && i < m->n; i++) free(m->vals[i]);
    free(m->vals); free(m->val); free(m->parsed);
    memset(m, 0, sizeof *m);
}
/* (css_prop_expand, through the memo: its count, the values copies) */
static int csm_expand(const CssPropDef *p, const char *value, char ***out) {
    CsMemo *m = csm_slot(p, value, false);
    if (!csm_hit(m, p, value, false)) {
        char **v = NULL;
        int n = css_prop_expand(p, value, &v);
        if (!m) { *out = v; return n; }
        csm_clear(m);
        m->p = p; m->parse = false; m->val = strdup(value); m->n = n; m->vals = n > 0 ? v : NULL;
        if (n <= 0) { for (int i = 0; v && i < n; i++) free(v[i]); if (v && m->vals != v) free(v); }
    }
    *out = NULL;
    if (m->n <= 0) return m->n;
    char **c = calloc((size_t)m->n, sizeof(char *));
    if (!c) return -1;
    for (int i = 0; i < m->n; i++) c[i] = strdup(m->vals[i] ? m->vals[i] : "");
    *out = c;
    return m->n;
}
/* (css_prop_parse of a substituted value, through the memo: a copy, or NULL) */
static char *csm_parse(const CssPropDef *p, const char *value) {
    extern bool g_css_parse_substituted;
    CsMemo *m = csm_slot(p, value, true);
    if (!csm_hit(m, p, value, true)) {
        g_css_parse_substituted = true;
        char *v = css_prop_parse(p, value);
        g_css_parse_substituted = false;
        if (!m) return v;
        csm_clear(m);
        m->p = p; m->parse = true; m->val = strdup(value); m->parsed = v;
    }
    return m->parsed ? strdup(m->parsed) : NULL;
}

static void collect(void *ud, const char *prop, const char *value, bool important) {
    CST("decl %s: %s", prop, value);
    (void)important;
    ComputedStyle *cs = ud;
    size_t pl = strlen(prop);
    if (css_prop_is_custom(prop, pl)) return;      /* (read from the layout when asked for) */
    /* (what a first line or first letter can have) */
    if (cs->pseudo == 4 && !first_line_allows(prop)) return;
    if (cs->pseudo == 5 && !marker_allows(prop)) return;
    if (cs->pseudo == 3 && (!strcmp(prop, "position") || !strncmp(prop, "transition", 10) || !strcmp(prop, "transform") || !strcmp(prop, "word-break"))) return;
    const CssPropDef *p = css_prop_find(prop, pl);
    if (!p) return;
    /* (all: every longhand but the two that say how text runs) */
    if (!strcmp(p->name, "all")) {
        for (int i = 0; i < css_prop_count(); i++) {
            const CssPropDef *lp = css_prop_at(i);
            if (lp->longhands || lp == p || !strcmp(lp->name, "direction") || !strcmp(lp->name, "unicode-bidi")) continue;
            set_spec(cs, lp, value);
        }
        return;
    }
    /* var() that did not resolve: invalid at computed-value time (unset) */
    bool unresolved = strstr(value, "var(") != NULL;
    if (p->longhands) {
        const char **names;
        int n = css_prop_longhands(p, &names);
        if (unresolved) {
            for (int i = 0; i < n; i++) set_spec(cs, css_prop_find(names[i], strlen(names[i])), "unset");
            return;
        }
        char **vals = NULL;
        if (csm_expand(p, value, &vals) != n) {
            /* (border-color in a quirks-mode document: its hashless hex colors) */
            extern char *layout_quirk_hashless(const char *prop, const char *v);
            char *q = cs->el && dom_valid(cs->el) ? layout_quirk_hashless(p->name, value) : NULL;
            bool ok = false;
            if (q) {
                NodeId d = dom_owner(cs->el);
                bool quirks = d && dom_is_html_document(d);
                for (NodeId c = d ? dom_first_child(d) : 0; quirks && c; c = dom_next_sibling(c))
                    if (dom_kind(c) == DOM_K_DOCTYPE) quirks = false;
                vals = NULL;
                ok = quirks && css_prop_expand(p, q, &vals) == n;
                free(q);
            }
            if (!ok) return;
        }
        for (int i = 0; i < n; i++) {
            const CssPropDef *lp = css_prop_find(names[i], strlen(names[i]));
            if (lp) set_spec(cs, lp, vals[i][0] ? vals[i] : "unset");
            free(vals[i]);
        }
        free(vals);
        return;
    }
    if (unresolved) { set_spec(cs, p, "unset"); return; }
    char *v = csm_parse(p, value);
    /* (a quirks-mode document's hashless hex color, css_layout.c's quirk) */
    if (!v && cs->el && dom_valid(cs->el)) {
        extern char *layout_quirk_hashless(const char *prop, const char *v);
        char *q = layout_quirk_hashless(p->name, value);
        if (q) {
            NodeId d = dom_owner(cs->el);
            bool quirks = d && dom_is_html_document(d);
            for (NodeId c = d ? dom_first_child(d) : 0; quirks && c; c = dom_next_sibling(c))
                if (dom_kind(c) == DOM_K_DOCTYPE) quirks = false;
            if (quirks) v = css_prop_parse(p, q);
            free(q);
        }
    }
    if (!v) return;                 /* invalid: the declaration is ignored */
    set_spec(cs, p, v);
    free(v);
}

/* Take the snapshot again when the document changed since. */
static double root_fs_of(JSContextHandle ctx, ComputedStyle *cs);
static void refresh(JSContextHandle ctx, ComputedStyle *cs) {
    CST("refresh %u", (unsigned)cs->el);
    uint64_t stamp = dom_change_stamp();
    if (cs->taken && cs->stamp == stamp) return;
    int n = css_prop_count();
    if (!cs->spec) {
        cs->spec = calloc((size_t)n, sizeof(char *));
        cs->comp = calloc((size_t)n, sizeof(char *));
        if (!cs->spec || !cs->comp) return;
    }
    GCValue el = dom_js(ctx, cs->el);
    /* (its declarations as when last taken, the document changed elsewhere: kept, the used values and the
     * computed ones taken again.  YouTube's scrubbing read the tooltip's display and transition-property
     * at each move, every declaration of it cascaded each time.  CYBER_CS_KEEP=0: always taken again) */
    static int keep_env = -1;
    if (keep_env < 0) { const char *e_ = getenv("CYBER_CS_KEEP"); keep_env = !(e_ && e_[0] == '0'); }
    uint64_t key = 0;
    if (keep_env && !cs->pseudo && JS_IsObject(el) && dom_kind(cs->el) == DOM_K_ELEMENT && dom_is_connected(cs->el)) {
        extern uint64_t layout_query_style_key(JSContextHandle ctx, GCValue element);
        key = layout_query_style_key(ctx, el);
        if (key && cs->taken && cs->styled && cs->key == key && layout_query_cascade(ctx, el, NULL, NULL, &cs->used)) {
            for (int i = 0; i < n; i++) if (cs->comp[i]) { free(cs->comp[i]); cs->comp[i] = NULL; }
            if (cs->parent) { computed_style_free(cs->parent); cs->parent = NULL; }   /* (what it inherits: taken again) */
            CST("kept %u", (unsigned)cs->el);
            goto taken;
        }
    }
    snapshot_clear(cs);
    cs->taken = true;
    cs->key = key;
    CST("query");
    if (cs->pseudo) {
        memset(&cs->used, 0, sizeof cs->used);
        cs->styled = JS_IsObject(el) && dom_kind(cs->el) == DOM_K_ELEMENT;
        /* (a marker's own defaults) */
        if (cs->styled && cs->pseudo == 5) {
            static const char *const md[][2] = { { "unicode-bidi", "isolate" }, { "font-variant-numeric", "tabular-nums" }, { "text-transform", "none" }, { "text-indent", "0px" } };
            for (size_t k = 0; k < sizeof md / sizeof md[0]; k++) set_spec(cs, css_prop_find(md[k][0], strlen(md[k][0])), md[k][1]);
        }
        if (cs->styled) layout_query_pseudo_cascade(ctx, el, cs->pseudo, collect, cs);
    } else {
        cs->styled = JS_IsObject(el) && dom_kind(cs->el) == DOM_K_ELEMENT && dom_is_connected(cs->el) &&
                     layout_query_cascade(ctx, el, collect, cs, &cs->used);
    }
    CST("queried %d", cs->styled);
    if (!cs->styled) cs->key = 0;
taken:
    cs->stamp = dom_change_stamp();     /* (the query may have laid out) */
    GCValue win = JS_GetGlobalObject(ctx);
    double v = 0;
    if (JS_ToFloat64(ctx, &v, JS_GetPropertyStr(ctx, win, "innerWidth")) == 0) cs->vw = v;
    if (JS_ToFloat64(ctx, &v, JS_GetPropertyStr(ctx, win, "innerHeight")) == 0) cs->vh = v;
    /* (the root's font size: asked when a value needs it (root_fs_of), rem's alone. Asked here, every refresh
     * of a style read laid the document out for it, YouTube's getComputedStyle reads ~15 ms a playlist switch.
     * CYBER_CS_LAZY_ROOT=0: here, as before) */
    cs->root_font_size = -1.0;
    static int lazy_env = -1;
    if (lazy_env < 0) { const char *e_ = getenv("CYBER_CS_LAZY_ROOT"); lazy_env = !(e_ && e_[0] == '0'); }
    if (!lazy_env) root_fs_of(ctx, cs);
}

/* (the root's font size, px: asked once a refresh) */
static double root_fs_of(JSContextHandle ctx, ComputedStyle *cs)
{
    if (cs->root_font_size >= 0.0) return cs->root_font_size;
    cs->root_font_size = 16;
    GCValue win = JS_GetGlobalObject(ctx);
    NodeId root = dom_node_of(JS_GetPropertyStr(ctx, JS_GetPropertyStr(ctx, win, "document"), "documentElement"));
    double rfs = 0;
    if (root && root != cs->el && layout_query_font_size(ctx, dom_js(ctx, root), &rfs) && rfs > 0) cs->root_font_size = rfs;
    else if (root == cs->el && cs->used.font_size > 0) cs->root_font_size = cs->used.font_size;
    return cs->root_font_size;
}

/* (the slot in host's shadow tree el is assigned to: the first slot in tree order of its slot name) */
static NodeId assigned_slot_of(NodeId host, NodeId el) {
    NodeId root = dom_shadow_root(host);
    if (!root) return DOM_NULL;
    const char *want = dom_kind(el) == DOM_K_ELEMENT ? dom_attr(el, "slot") : NULL;
    if (!want) want = "";
    NodeId n = dom_first_child(root);
    int guard = 0;
    while (n && guard++ < 100000) {
        if (dom_kind(n) == DOM_K_ELEMENT) {
            const char *ln = dom_local_name(n);
            if (ln && !strcmp(ln, "slot")) {
                const char *nm = dom_attr(n, "name");
                if (!strcmp(nm ? nm : "", want)) return n;
            }
        }
        NodeId c = dom_first_child(n);
        if (c) { n = c; continue; }
        while (n && n != root && !dom_next_sibling(n)) n = dom_parent(n);
        if (!n || n == root) break;
        n = dom_next_sibling(n);
    }
    return DOM_NULL;
}

/* (flags of the value being asked for: Typed OM's computed value, an animation's base; set further down) */
static bool g_cs_typed;
static int g_comp_base;
static ComputedStyle *parent_of(JSContextHandle ctx, ComputedStyle *cs) {
    if (cs->parent) return cs->parent;
    NodeId p = cs->pseudo ? cs->el : dom_parent(cs->el);
    /* (a host's child assigned to a slot: the slot is its parent for inheritance, the flat tree's) */
    if (!cs->pseudo && p && dom_kind(p) == DOM_K_ELEMENT && dom_shadow_root(p)) {
        NodeId sl = assigned_slot_of(p, cs->el);
        if (sl) p = sl;
    }
    /* (a shadow root's host is its children's parent for inheritance) */
    if (p && dom_kind(p) != DOM_K_ELEMENT) p = dom_host(p);
    if (p && dom_kind(p) != DOM_K_ELEMENT) p = DOM_NULL;
    if (!p) return NULL;
    /* (one snapshot of a parent for all its children's styles while nothing changes: getComputedStyle on many
       siblings, or down a subtree, cascades each ancestor once, not once a child) */
    if (!g_cs_typed && !g_comp_base) {
        enum { PC_N = 4096 };
        static ComputedStyle *pc[PC_N];
        uint32_t h = ((uint32_t)p * 2654435761u) >> 20;
        ComputedStyle *e = pc[h & (PC_N - 1)];
        double now = (double)anim_time_ms();
        extern uint64_t g_lq_layouts;
        if (e && e->el == p && e->taken && e->stamp == dom_change_stamp() && e->anim_t == now && e->lay_gen == g_lq_layouts) {
            e->refs++;
            cs->parent = e;
            return e;
        }
        /* (the same parent's, taken before: taken again in place, its declarations kept where its key is the same.
         * CYBER_CS_KEEP=0: a new one) */
        static int keep_env = -1;
        if (keep_env < 0) { const char *e_ = getenv("CYBER_CS_KEEP"); keep_env = !(e_ && e_[0] == '0'); }
        if (keep_env && e && e->el == p && e->taken && !e->pseudo) {
            e->stamp = ~(uint64_t)0;   /* (stale whatever changed: the animation time, the layout) */
            refresh(ctx, e);
            e->anim_t = now;
            e->lay_gen = g_lq_layouts;
            e->refs++;
            cs->parent = e;
            return e;
        }
        ComputedStyle *n = computed_style_new(p);
        if (!n) return NULL;
        refresh(ctx, n);
        n->anim_t = now;
        n->lay_gen = g_lq_layouts;
        if (e) computed_style_free(e);
        pc[h & (PC_N - 1)] = n;
        n->refs++;              /* (the cache's) */
        cs->parent = n;
        return n;
    }
    cs->parent = computed_style_new(p);
    if (cs->parent) refresh(ctx, cs->parent);
    return cs->parent;
}

extern double css_length_value(const char *value, double base, double viewport, double font_size);
static char *compute(JSContextHandle ctx, ComputedStyle *cs, const CssPropDef *p);

/* One percentage of a random(): a number, maybe times another. */
static bool random_pct(const char *a, const char *b, double *out) {
    char *t = strndup(a, (size_t)(b - a)), *e = NULL;
    double x = strtod(t, &e), y = 1.0;
    while (*e == ' ') e++;
    if (*e == '*') { char *e2 = NULL; y = strtod(e + 1, &e2); e = e2; while (*e == ' ') e++; }
    bool ok = *e == '%' && e[1 + strspn(e + 1, " ")] == 0;
    free(t);
    *out = x * y;
    return ok;
}

/* random(a%, b%) as it computes: random(fixed where-it-fell, a%, b%). */
static char *random_fixed(const char *spec, const char *now) {
    const char *r = strstr(spec, "random(");
    if (r != spec) return NULL;
    size_t sl = strlen(spec);
    if (spec[sl - 1] != ')') return NULL;
    const char *a = r + 7, *e = spec + sl - 1;
    const char *c1 = memchr(a, ',', (size_t)(e - a));
    if (!c1) return NULL;
    const char *first = a;
    while (*first == ' ') first++;
    if (isalpha((unsigned char)*first) || *first == '-') { a = c1 + 1; c1 = memchr(a, ',', (size_t)(e - a)); if (!c1) return NULL; }
    if (memchr(c1 + 1, ',', (size_t)(e - c1 - 1))) return NULL;
    double lo, hi;
    if (!random_pct(a, c1, &lo) || !random_pct(c1 + 1, e, &hi)) return NULL;
    double v = strtod(now, NULL), f = hi > lo ? (v - lo) / (hi - lo) : 0.0;
    if (f < 0.0) f = 0.0;
    if (f > 0.999999) f = 0.999999;
    char out[128];
    snprintf(out, sizeof out, "random(fixed %.6g, %.6g%%, %.6g%%)", f, lo, hi);
    return strdup(out);
}

/* A computed value's url()s made absolute against the document's base (a
 * fragment alone stays as it is); NULL when there's nothing to resolve. */
static char *urls_absolute(JSContextHandle ctx, const char *v) {
    extern char *wurl_resolve(const char *base, const char *href);
    if (!strstr(v, "url(\"")) return NULL;
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    GCValue bu = JS_IsObject(doc) ? JS_GetPropertyStr(ctx, doc, "baseURI") : JS_UNDEFINED;
    const char *base = JS_IsString(bu) ? JS_ToCString(ctx, bu) : NULL;
    if (!base || !*base) return NULL;
    size_t cap = strlen(v) * 2 + strlen(base) * 4 + 64, on = 0;
    char *o = (char *)malloc(cap);
    if (!o) return NULL;
    bool changed = false;
    for (const char *p = v; *p; ) {
        if (!strncmp(p, "url(\"", 5)) {
            const char *s = p + 5, *e = s;
            while (*e && *e != '"') { if (*e == '\\' && e[1]) e++; e++; }
            if (*e == '"') {
                size_t ul = (size_t)(e - s);
                char *u = strndup(s, ul);
                const char *colon = strchr(u, ':'), *slash = strpbrk(u, "/?#");
                bool absolute = colon && (!slash || colon < slash);
                char *abs = !absolute && u[0] && u[0] != '#' && !strchr(u, '\\') ? wurl_resolve(base, u) : NULL;
                const char *put = abs ? abs : u;
                size_t pl = strlen(put);
                if (on + pl + 16 >= cap) { cap = (on + pl) * 2 + 64; char *n2 = (char *)realloc(o, cap); if (!n2) { free(abs); free(u); free(o); return NULL; } o = n2; }
                memcpy(o + on, "url(\"", 5); on += 5;
                memcpy(o + on, put, pl); on += pl;
                o[on++] = '"';
                if (abs) changed = true;
                free(abs);
                free(u);
                p = e + 1;
                continue;
            }
        }
        if (on + 2 >= cap) { cap *= 2; char *n2 = (char *)realloc(o, cap); if (!n2) { free(o); return NULL; } o = n2; }
        o[on++] = *p++;
    }
    o[on] = 0;
    if (!changed) { free(o); return NULL; }
    return o;
}

/* (d's computed value: path("...") with each segment absolute, its command written, numbers as CSS serializes them
 * (six significant digits); path data that does not parse: as it was) */
static void dc_num(char *out, size_t cap, size_t *n, double v) {
    char b[48];
    if (fabs(v) < 5e-7) v = 0.0;
    snprintf(b, sizeof b, "%.6g", v);
    size_t l = strlen(b);
    if (*n + l + 2 < cap) { if (*n && out[*n - 1] != ' ') out[(*n)++] = ' '; memcpy(out + *n, b, l); *n += l; out[*n] = 0; }
}
static char *d_canonical(const char *v) {
    const char *p = strstr(v, "path(");
    if (p != v) return NULL;
    p += 5;
    while (*p == ' ') p++;
    char q = *p;
    if (q != '"' && q != '\'') return NULL;
    const char *a = p + 1, *e = strchr(a, q);
    if (!e) return NULL;
    size_t cap = (size_t)(e - a) * 4 + 64, n = 0;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    out[0] = 0;
    static const char cmds[] = "MLHVCSQTAZ";
    static const int nargs[] = { 2, 2, 1, 1, 6, 4, 4, 2, 7, 0 };
    double x = 0, y = 0, sx = 0, sy = 0;
    const char *t = a;
    char cmd = 0;
    bool first = true;
    for (;;) {
        while (t < e && (*t == ' ' || *t == ',' || *t == '\t' || *t == '\n' || *t == '\r' || *t == '\f')) t++;
        if (t >= e) break;
        if (isalpha((unsigned char)*t)) { cmd = *t++; if (!strchr(cmds, toupper((unsigned char)cmd))) { free(out); return NULL; } }
        else if (!cmd) { free(out); return NULL; }
        else if (toupper((unsigned char)cmd) == 'Z') { free(out); return NULL; }
        char up = (char)toupper((unsigned char)cmd);
        bool rel = cmd != up;
        int k = (int)(strchr(cmds, up) - cmds), na = nargs[k];
        if (first && up != 'M') { free(out); return NULL; }
        first = false;
        double v[7];
        for (int i = 0; i < na; i++) {
            while (t < e && (*t == ' ' || *t == ',' || *t == '\t' || *t == '\n' || *t == '\r' || *t == '\f')) t++;
            if (up == 'A' && (i == 3 || i == 4)) {
                if (t < e && (*t == '0' || *t == '1')) { v[i] = *t - '0'; t++; continue; }
                free(out); return NULL;
            }
            char *end = NULL;
            v[i] = strtod(t, &end);
            if (end == t || end > e) { free(out); return NULL; }
            t = end;
        }
        if (n + 4 < cap) { if (n) out[n++] = ' '; out[n++] = up; out[n] = 0; }
        if (up == 'Z') { x = sx; y = sy; cmd = 0; continue; }
        if (up == 'H') { x = rel ? x + v[0] : v[0]; dc_num(out, cap, &n, x); }
        else if (up == 'V') { y = rel ? y + v[0] : v[0]; dc_num(out, cap, &n, y); }
        else {
            for (int i = 0; i < na; i++) {
                double w = v[i];
                if (rel && !(up == 'A' && i < 5)) w += (((up == 'A' ? i - 5 : i) & 1) ? y : x);
                v[i] = w;
                dc_num(out, cap, &n, w);
            }
            x = v[na - 2]; y = v[na - 1];
            if (up == 'M') { sx = x; sy = y; cmd = rel ? 'l' : 'L'; }
        }
    }
    size_t tl = n + 10;
    char *r = (char *)malloc(tl);
    if (r) snprintf(r, tl, "path(\"%s\")", out);
    free(out);
    return r;
}

static const char *computed_of(JSContextHandle ctx, ComputedStyle *cs, const char *name) {
    const CssPropDef *p = css_prop_find(name, strlen(name));
    if (!p) return "";
    int i = prop_idx(p);
    if (!cs->comp[i]) {
        cs->comp[i] = compute(ctx, cs, p);
        if (cs->comp[i] && name[0] == 'd' && !name[1]) {
            char *dc = d_canonical(cs->comp[i]);
            if (dc) { free(cs->comp[i]); cs->comp[i] = dc; }
        }
        /* (flex-start and flex-end compute to flow-start and flow-end) */
        char *fx = cs->comp[i] && (name[0] == 'a' || name[0] == 'j') && (!strncmp(name, "align-", 6) || !strncmp(name, "justify-", 8)) ? strstr(cs->comp[i], "flex-") : NULL;
        if (fx && (!strcmp(fx, "flex-start") || !strcmp(fx, "flex-end"))) { fx[1] = 'l'; fx[2] = 'o'; fx[3] = 'w'; }
        /* (a track's lengths don't go below nothing) */
        if (cs->comp[i] && name[0] == 'g' && (!strcmp(name, "grid-auto-rows") || !strcmp(name, "grid-auto-columns") ||
                                              !strcmp(name, "grid-template-rows") || !strcmp(name, "grid-template-columns"))) {
            char *c = cs->comp[i];
            for (char *m = strchr(c, '-'); m; m = strchr(m + 1, '-')) {
                if (!(m == c || m[-1] == ' ' || m[-1] == '(') || !(isdigit((unsigned char)m[1]) || m[1] == '.')) continue;
                char *e = NULL;
                strtod(m, &e);
                if (strncmp(e, "px", 2)) continue;
                *m = '0';
                memmove(m + 1, e, strlen(e) + 1);
            }
        }
        /* (a control of base appearance with no cursor of its own: text for what's typed in,
         * default for the rest, not-allowed when disabled) */
        if (cs->comp[i] && name[0] == 'c' && !strcmp(name, "cursor") && !cs->pseudo && cs->spec && !cs->spec[i]) {
            const char *tg = dom_valid(cs->el) ? dom_tag_name(cs->el) : NULL;
            if (tg && (!strcasecmp(tg, "button") || !strcasecmp(tg, "select") || !strcasecmp(tg, "textarea") || !strcasecmp(tg, "input"))) {
                const char *ap = computed_of(ctx, cs, "appearance");
                if (ap && !strncmp(ap, "base", 4)) {
                    const char *ty = !strcasecmp(tg, "input") ? dom_get_attr_str(cs->el, "type") : NULL;
                    bool typed = !strcasecmp(tg, "textarea") || (!strcasecmp(tg, "input") && (!ty || !*ty || !strcasecmp(ty, "text") ||
                                 !strcasecmp(ty, "search") || !strcasecmp(ty, "tel") || !strcasecmp(ty, "url") || !strcasecmp(ty, "email") ||
                                 !strcasecmp(ty, "password") || !strcasecmp(ty, "number")));
                    const char *v = dom_get_attr_str(cs->el, "disabled") ? "not-allowed" : typed ? "text" : "default";
                    free(cs->comp[i]);
                    cs->comp[i] = strdup(v);
                }
            }
        }
        /* (gaps don't go below nothing, however they're worked out) */
        if (cs->comp[i] && cs->comp[i][0] == '-' && (!strcmp(name, "row-gap") || !strcmp(name, "column-gap")) && !strchr(cs->comp[i], '%')) {
            free(cs->comp[i]);
            cs->comp[i] = strdup("0px");
        }
        /* (a calc() of one value: that value) */
        if (cs->comp[i] && !strncmp(cs->comp[i], "calc(", 5)) {
            char *c = cs->comp[i], *e = NULL;
            strtod(c + 5, &e);
            if (e && e != c + 5) {
                const char *u = e;
                while (isalpha((unsigned char)*u) || *u == '%') u++;
                if (*u == ')' && !u[1]) {
                    size_t l = (size_t)(u - (c + 5));
                    memmove(c, c + 5, l);
                    c[l] = 0;
                }
            }
        }
        /* (a url: absolute) */
        if (cs->comp[i] && strstr(cs->comp[i], "url(\"")) {
            char *ab = urls_absolute(ctx, cs->comp[i]);
            if (ab) { free(cs->comp[i]); cs->comp[i] = ab; }
        }
        /* (a percentage left as it is: its random() stays, with where it fell) */
        if (cs->comp[i] && cs->spec && cs->spec[i] && strstr(cs->spec[i], "random(") && strchr(cs->comp[i], '%') && !strstr(cs->comp[i], "random(")) {
            char *fx2 = random_fixed(cs->spec[i], cs->comp[i]);
            if (fx2) { free(cs->comp[i]); cs->comp[i] = fx2; }
        } else if (cs->comp[i] && cs->spec && cs->spec[i] && strchr(cs->spec[i], '%') && !strchr(cs->spec[i], 32) && !strchr(cs->comp[i], 32) && fabs(strtod(cs->spec[i], NULL) - strtod(cs->comp[i], NULL)) < 1e-4) {
            /* (one that the cascade already drew: as it was drawn) */
            extern bool css_random_pct_origin(const char *val, double *r, double *lo, double *hi);
            double r, lo, hi;
            if (css_random_pct_origin(cs->spec[i], &r, &lo, &hi)) {
                char out[128];
                snprintf(out, sizeof out, "random(fixed %.6g, %.6g%%, %.6g%%)", r, lo, hi);
                free(cs->comp[i]);
                cs->comp[i] = strdup(out);
            }
        }
        /* (the same shape and box twice: once; each's default box goes without saying) */
        if (cs->comp[i] && name[0] == 'b' && !strcmp(name, "border-shape")) {
            char *v = cs->comp[i];
            size_t cl = strlen(v);
            if (strstr(v, "-box") && cl % 2 && v[cl / 2] == ' ' && !strncmp(v, v + cl / 2 + 1, cl / 2)) v[cl / 2] = 0;
            else {
                char *bb = strstr(v, ") border-box ");
                if (bb) memmove(bb + 1, bb + 12, strlen(bb + 12) + 1);
                cl = strlen(v);
                if (cl > 13 && !strcmp(v + cl - 13, ") padding-box")) v[cl - 12] = 0;
            }
            for (char *hb; (hb = strstr(v, " half-border-box")) != NULL; ) memmove(hb, hb + 16, strlen(hb + 16) + 1);
        }
        /* (a percentage in calc() and nothing else: the percentage) */
        if (cs->comp[i] && !strncmp(cs->comp[i], "calc(", 5)) {
            char *pe = NULL;
            strtod(cs->comp[i] + 5, &pe);
            if (pe != cs->comp[i] + 5 && pe[0] == '%' && pe[1] == ')' && !pe[2]) {
                size_t pl = (size_t)(pe + 1 - (cs->comp[i] + 5));
                memmove(cs->comp[i], cs->comp[i] + 5, pl);
                cs->comp[i][pl] = 0;
            }
        }
        /* (zoom: a number; none at all is normal) */
        if (cs->comp[i] && name[0] == 'z' && !strcmp(name, "zoom")) {
            char *e = NULL;
            double z = strtod(cs->comp[i], &e);
            if (e == cs->comp[i]) z = 1.0;
            else if (*e == '%') z /= 100.0;
            if (z <= 0.0) z = 1.0;
            char zb[32];
            snprintf(zb, sizeof zb, "%.6g", z);
            free(cs->comp[i]);
            cs->comp[i] = strdup(zb);
        }
        /* (the size a font of no size is kept at) */
        if (cs->comp[i] && name[0] == 'f' && !strcmp(name, "font-size") && !strcmp(cs->comp[i], "0.01px")) {
            free(cs->comp[i]);
            cs->comp[i] = strdup("0px");
        }
        /* (legacy: the parent's, if that's legacy with a direction) */
        if (cs->comp[i] && name[0] == 'j' && !strcmp(cs->comp[i], "legacy") && !strcmp(name, "justify-items")) {
            ComputedStyle *t = parent_of(ctx, cs);
            const char *pv = t && t->styled && t->spec ? computed_of(ctx, t, name) : NULL;
            char *got = pv && !strncmp(pv, "legacy ", 7) ? strdup(pv) : NULL;
            free(cs->comp[i]);
            cs->comp[i] = got ? got : strdup("normal");
        }
    }
    return cs->comp[i] ? cs->comp[i] : "";
}

static char *px(double v) {
    char tmp[64];
    /* (a hair off a 64th, as unit conversions leave it: the 64th) */
    double sn = round(v * 64.0) / 64.0;
    if (fabs(v - sn) < 2e-6 && fabs(v - sn) > 0.0) v = sn;
    if (v == (long long)v) snprintf(tmp, sizeof tmp, "%lldpx", (long long)v);
    else {
        snprintf(tmp, sizeof tmp, "%.6f", v);
        char *e = tmp + strlen(tmp) - 1;
        while (*e == '0') *e-- = '\0';
        if (*e == '.') *e = '\0';
        strcat(tmp, "px");
    }
    return strdup(tmp);
}

/* Does v contain word (ASCII case-insensitive)? */
static bool mentions(const char *v, const char *word) {
    size_t n = strlen(word);
    for (const char *p = v; *p; p++) if (!strncasecmp(p, word, n)) return true;
    return false;
}

static const char *computed_of(JSContextHandle ctx, ComputedStyle *cs, const char *name);

/* The element's font size in px: the layout's, or (without a styled box)
 * its computed font-size. */
static double font_px(JSContextHandle ctx, ComputedStyle *cs) {
    if (cs->used.font_size > 0) return cs->used.font_size;
    if (!cs->styled) return 16;
    double v = atof(computed_of(ctx, cs, "font-size"));
    return v > 0 ? v : 16;
}

static void env_of(JSContextHandle ctx, ComputedStyle *cs, const CssPropDef *p, const char *v, CssComputeEnv *env) {
    memset(env, 0, sizeof *env);
    /* (the font's own properties: of the parent's font) */
    bool is_fs = !strncmp(p->name, "font", 4), is_color = !strcmp(p->name, "color");
    ComputedStyle *par = (is_fs || is_color) ? parent_of(ctx, cs) : NULL;
    env->font_size = is_fs ? (par ? font_px(ctx, par) : 16) : font_px(ctx, cs);
    /* (a font of no size: its em is nothing, whatever layout keeps it at) */
    if (env->font_size > 0.0 && env->font_size < 0.0101 && !is_fs && strcmp(p->name, "line-height")) {
        ComputedStyle *fc = is_fs ? par : cs;
        if (fc && fc->styled && !strcmp(computed_of(ctx, fc, "font-size"), "0px")) env->font_size = 0.0;
    }
    {
        /* (rem in it, any case, or an escape that may spell it) */
        bool rem_ = !v || strchr(v, '\\') || strchr(v, '(');   /* (var(), env(), attr(), calc(): may hold one) */
        for (const char *q = v; q && *q && !rem_; q++)
            if ((q[0] | 0x20) == 'r' && (q[1] | 0x20) == 'e' && (q[2] | 0x20) == 'm') rem_ = true;
        env->root_font_size = rem_ ? root_fs_of(ctx, cs) : 16.0;
    }
    /* (ch and ex: of the font it has; in font-size, of the parent's, a pseudo-element's its originating element's) */
    if (v && (strstr(v, "ch") || strstr(v, "ex")) && (!is_fs || strchr(v, '(') || cs->pseudo)) {
        const char *fam = computed_of(ctx, is_fs && par ? par : cs, "font-family");
        TextShaper *f = fam && fam[0] ? font_registry_slot(font_registry_resolve(fam, 400, false)) : NULL;
        if (f) {
            float za = text_shaper_zero_advance(f);
            env->ch_ratio = za >= 0.0f ? za : 0.0f;
            env->ex_ratio = text_shaper_x_height(f);
        }
    }
    env->vw = cs->vw;
    env->vh = cs->vh;
    /* (a system color: of the color scheme it's used in) */
    {
        static __thread int in_scheme;
        /* (only a value that names one: the scheme is read for nothing else) */
        bool letters = false;
        static const char *const sysw[] = { "canvas", "field", "button", "menu", "window", "graytext", "infotext", "infobackground",
                                            "threed", "visitedtext", "activetext", "linktext", "scrollbar", "background", "caption", "border", NULL };
        char lowv[256];
        size_t lv = 0;
        for (const char *q = v; q && *q && lv + 1 < sizeof lowv; q++) lowv[lv++] = (char)tolower((unsigned char)*q);
        lowv[lv] = 0;
        for (int k = 0; v && sysw[k] && !letters; k++) letters = strstr(lowv, sysw[k]) != NULL;
        const char *pn = p->name;
        bool colorish = strstr(pn, "color") || strstr(pn, "shadow") || !strcmp(pn, "fill") || !strcmp(pn, "stroke") || !strncmp(pn, "border", 6) || !strncmp(pn, "background", 10) || !strncmp(pn, "outline", 7) || !strncmp(pn, "column-rule", 11) || !strncmp(pn, "text-decoration", 15);
        if (letters && colorish && !in_scheme && strcmp(pn, "color-scheme")) {
            in_scheme++;
            const char *scheme = computed_of(ctx, cs, "color-scheme");
            in_scheme--;
            env->dark = scheme && strstr(scheme, "dark") && !strstr(scheme, "light");
        }
    }
    if (v && (strstr(v, "vi") || strstr(v, "vb")) && strcmp(p->name, "writing-mode")) {
        const char *wm = computed_of(ctx, cs, "writing-mode");
        env->vertical = wm && strncmp(wm, "horizontal", 10) != 0;
    }
    env->color[3] = 1;
    /* (container units: the nearest size container's content box, each axis its own) */
    if (v && strstr(v, "cq") && dom_valid(cs->el)) {
        for (NodeId a = dom_parent(cs->el); a && dom_kind(a) == DOM_K_ELEMENT && (!env->cq_w || !env->cq_h); a = dom_parent(a)) {
            ComputedStyle *as = computed_style_new(a);
            if (!as) break;
            refresh(ctx, as);
            const char *ct = as->styled ? computed_of(ctx, as, "container-type") : NULL;
            bool inl = ct && strstr(ct, "inline-size"), both = ct && !inl && strstr(ct, "size");
            double w = 0, h = 0;
            if ((inl || both) && layout_query_content_size(a, &w, &h)) {
                if (!env->cq_w) env->cq_w = w > 0 ? w : 0.0001;
                if (both && !env->cq_h) env->cq_h = h > 0 ? h : 0.0001;
            }
            computed_style_free(as);
        }
    }
    /* currentcolor: the color (for color itself, the parent's; a shadow with none
     * has it too) */
    if (!mentions(v, "currentcolor") && strcmp(p->name, "box-shadow") && strcmp(p->name, "text-shadow")) return;
    const char *c = is_color ? (par ? computed_of(ctx, par, "color") : "rgb(0, 0, 0)") : computed_of(ctx, cs, "color");
    double rgba[4];
    if (css_color_parse(c, rgba)) memcpy(env->color, rgba, sizeof rgba);
    if (c && strlen(c) < sizeof env->color_text) strcpy(env->color_text, c);
}

static int weight_num(const char *w) {
    if (!strcmp(w, "normal")) return 400;
    if (!strcmp(w, "bold")) return 700;
    return atoi(w);
}

/* The computed value of v for p (not a CSS-wide keyword). */
/* Each drop-shadow() in filter list r, its color first (none: the color). */
static char *filter_shadows(JSContextHandle ctx, ComputedStyle *cs, char *r)
{
    if (!strstr(r, "drop-shadow(")) return r;
    size_t cap = strlen(r) * 2 + 128, n = 0;
    char *out = malloc(cap);
    if (!out) return r;
    const char *cur = computed_of(ctx, cs, "color");
    const char *q = r;
    for (const char *h; (h = strstr(q, "drop-shadow(")); ) {
        size_t lead = (size_t)(h - q) + 12;
        memcpy(out + n, q, lead);
        n += lead;
        const char *a = h + 12, *e = a;
        for (int d = 0; *e && (d > 0 || *e != ')'); e++) d += *e == '(' ? 1 : *e == ')' ? -1 : 0;
        /* (the words at the top level: what starts like a number is a length) */
        const char *col = NULL, *col_e = NULL;
        size_t lens = 0;
        char lenbuf[256];
        for (const char *w = a; w < e; ) {
            while (w < e && *w == ' ') w++;
            const char *x = w;
            for (int d = 0; x < e && (d > 0 || *x != ' '); x++) d += *x == '(' ? 1 : *x == ')' ? -1 : 0;
            if (x == w) break;
            bool len = strchr("0123456789+-.", *w) || !strncmp(w, "calc(", 5);
            if (len && lens + (size_t)(x - w) + 2 < sizeof lenbuf) {
                if (lens) lenbuf[lens++] = ' ';
                memcpy(lenbuf + lens, w, (size_t)(x - w));
                lens += (size_t)(x - w);
            } else if (!len) { col = w; col_e = x; }
            w = x;
        }
        lenbuf[lens] = 0;
        size_t cl = col ? (size_t)(col_e - col) : (cur ? strlen(cur) : 0);
        if (n + cl + lens + (size_t)strlen(e) + 8 > cap) { free(out); return r; }
        if (cl) { memcpy(out + n, col ? col : cur, cl); n += cl; out[n++] = ' '; }
        memcpy(out + n, lenbuf, lens);
        n += lens;
        q = e;
    }
    size_t rest = strlen(q);
    if (n + rest + 1 > cap) { free(out); return r; }
    memcpy(out + n, q, rest + 1);
    free(r);
    return out;
}

/* A position's x- and y- words as sides, on this box's flow. */
static char *position_xy_sides(JSContextHandle ctx, ComputedStyle *cs, const char *v)
{
    const char *wm = computed_of(ctx, cs, "writing-mode"), *dir = computed_of(ctx, cs, "direction");
    bool rtl = dir && !strcmp(dir, "rtl");
    bool horiz = !wm || !strcmp(wm, "horizontal-tb");
    bool lr = wm && (!strcmp(wm, "vertical-lr") || !strcmp(wm, "sideways-lr"));
    bool slr = wm && !strcmp(wm, "sideways-lr");
    /* (the block axis starts where the mode says; the inline axis by direction) */
    bool x_rev = horiz ? rtl : !lr;
    bool y_rev = horiz ? false : (slr ? !rtl : rtl);
    size_t cap = strlen(v) * 2 + 16, o = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    for (const char *q = v; *q; ) {
        const char *rep = NULL;
        size_t skip = 0;
        if (!strncmp(q, "x-start", 7)) { rep = x_rev ? "right" : "left"; skip = 7; }
        else if (!strncmp(q, "x-end", 5)) { rep = x_rev ? "left" : "right"; skip = 5; }
        else if (!strncmp(q, "y-start", 7)) { rep = y_rev ? "bottom" : "top"; skip = 7; }
        else if (!strncmp(q, "y-end", 5)) { rep = y_rev ? "top" : "bottom"; skip = 5; }
        if (rep) { size_t l = strlen(rep); memcpy(out + o, rep, l); o += l; q += skip; }
        else out[o++] = *q++;
    }
    out[o] = 0;
    return out;
}

static char *compute_value(JSContextHandle ctx, ComputedStyle *cs, const CssPropDef *p, const char *v) {
    const char *n = p->name;
    /* (math-depth: an integer, auto-add and add() against the parent's, CSS MathML 3.1.1) */
    if (n[0] == 'm' && !strcmp(n, "math-depth")) {
        const char *q = v;
        while (*q == ' ') q++;
        bool aa = !strcmp(q, "auto-add"), ad = !strncmp(q, "add(", 4);
        char *end = NULL;
        long lit = (!aa && !ad) ? strtol(q, &end, 10) : 0;
        if (aa || ad || (end && end != q && !*end)) {
            long d = lit;
            if (aa || ad) {
                ComputedStyle *par = parent_of(ctx, cs);
                long pd = par ? atol(computed_of(ctx, par, "math-depth")) : 0;
                if (aa) { const char *ms = par ? computed_of(ctx, par, "math-style") : NULL; d = pd + (ms && !strcmp(ms, "compact") ? 1 : 0); }
                else d = pd + strtol(q + 4, NULL, 10);
            }
            char b[24];
            snprintf(b, sizeof b, "%ld", d);
            return strdup(b);
        }
    }
    /* (a native drop-down select: its line-height its own, normal, as the UA has it, whatever the page's) */
    if (!strcmp(n, "line-height") && dom_valid(cs->el) && dom_kind(cs->el) == DOM_K_ELEMENT) {
        const char *tg = dom_tag_name(cs->el);
        if (tg && !strcasecmp(tg, "select") && !dom_attr(cs->el, "multiple") && !dom_attr(cs->el, "data-cyber-base")) {
            const char *sz = dom_attr(cs->el, "size");
            if (!sz || atoi(sz) <= 1) return strdup("normal");
        }
    }
    if (!strcmp(n, "object-position") && (strstr(v, "x-start") || strstr(v, "x-end") || strstr(v, "y-start") || strstr(v, "y-end"))) {
        char *sides = position_xy_sides(ctx, cs, v);
        if (sides) {
            char *r = compute_value(ctx, cs, p, sides);
            free(sides);
            return r;
        }
    }
    if (!strcmp(n, "font-size")) {
        if (cs->used.font_size > 0) return px(cs->used.font_size);
        /* no styled box: from the declaration and the parent's size */
        ComputedStyle *par = parent_of(ctx, cs);
        double pf = par ? font_px(ctx, par) : 16;
        static const struct { const char *k; double px; } sizes[] = {
            { "xx-small", 9 }, { "x-small", 10 }, { "small", 13 }, { "medium", 16 }, { "large", 18 },
            { "x-large", 24 }, { "xx-large", 32 }, { "xxx-large", 48 },
        };
        for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++)
            if (!strcmp(v, sizes[k].k)) return px(sizes[k].px);
        if (!strcmp(v, "larger")) return px(pf * 1.2);
        if (!strcmp(v, "smaller")) return px(pf / 1.2);
        if (!strcmp(v, "math")) return px(pf);
        if (strchr(v, '%') && !strchr(v, '(')) return px(pf * atof(v) / 100);
    }
    if (!strcmp(n, "font-weight")) {
        int w;
        if (!strcmp(v, "bolder") || !strcmp(v, "lighter")) {
            ComputedStyle *par = parent_of(ctx, cs);
            int pw = par ? atoi(computed_of(ctx, par, "font-weight")) : 400;
            if (!strcmp(v, "bolder")) w = pw < 350 ? 400 : pw < 550 ? 700 : pw < 900 ? 900 : pw;
            else w = pw < 100 ? pw : pw < 550 ? 100 : pw < 750 ? 400 : 700;
        } else if (strchr(v, '(')) {
            CssComputeEnv we;
            env_of(ctx, cs, p, v, &we);
            char *wr = css_prop_compute(p, v, &we);
            if (wr) return wr;
            w = 400;
        } else w = weight_num(v);
        char tmp[16];
        snprintf(tmp, sizeof tmp, "%d", w);
        return strdup(tmp);
    }
    if (!strcmp(n, "line-height") && strchr(v, '%') && !strchr(v, '(')) {
        double pct = atof(v);
        return px(pct / 100 * font_px(ctx, cs));
    }
    CssComputeEnv env;
    env_of(ctx, cs, p, v, &env);
    char *r = css_prop_compute(p, v, &env);
    if (!r) return strdup(v);
    if (!strcmp(n, "filter") || !strcmp(n, "backdrop-filter")) return filter_shadows(ctx, cs, r);
    if (!strcmp(n, "overflow-clip-margin") && strchr(r, '-')) {
        /* (the box first; padding-box is where it starts anyway; no margin needn't be said) */
        char a[64] = "", c[64] = "";
        sscanf(r, "%63s %63s", a, c);
        const char *box = !strcmp(a, "content-box") || !strcmp(a, "border-box") || !strcmp(a, "padding-box") ? a : c;
        const char *len = box == a ? c : a;
        char t[140];
        bool none = !len[0] || !strcmp(len, "0px");
        bool pb = !strcmp(box, "padding-box") || !box[0];
        snprintf(t, sizeof t, "%s%s%s", pb ? "" : box, !pb && !none ? " " : "", none ? (pb ? "0px" : "") : len);
        free(r);
        return strdup(t);
    }
    /* (a list of them, as in gap decorations) */
    if ((!strcmp(n, "column-rule-width") || !strcmp(n, "row-rule-width")) && (strchr(r, ',') || strchr(r, '('))) {
        static const struct { const char *kw, *px; } lw[] = { { "thin", "1px" }, { "medium", "3px" }, { "thick", "5px" } };
        for (size_t k = 0; k < 3; k++) {
            size_t kl = strlen(lw[k].kw);
            for (char *q; (q = strstr(r, lw[k].kw)); ) {
                char *t = malloc(strlen(r) + 8);
                memcpy(t, r, (size_t)(q - r));
                strcpy(t + (q - r), lw[k].px);
                strcat(t, q + kl);
                free(r);
                r = t;
            }
        }
    }
    /* line widths: thin, medium, thick */
    if (strstr(n, "-width") && (strstr(n, "border") || strstr(n, "outline") || strstr(n, "rule-width"))) {
        const char *kw = !strcmp(r, "thin") || !strcmp(r, "hairline") ? "1px" : !strcmp(r, "medium") ? "3px" : !strcmp(r, "thick") ? "5px" : NULL;
        if (kw) { free(r); r = strdup(kw); }
    }
    return r;
}

/* (a replaced element: no ::before or ::after box; checkboxes and radios
 * with appearance: none aren't) */
static bool gcs_replaced(JSContextHandle ctx, NodeId el) {
    static const char *const tags[] = { "input", "video", "audio", "img", "progress", "meter", "select", "textarea", "iframe",
                                         "canvas", "embed", "object" };
    const char *t = dom_valid(el) ? dom_tag_name(el) : NULL;
    if (!t) return false;
    bool rep = false;
    for (size_t i = 0; i < sizeof tags / sizeof tags[0] && !rep; i++) rep = !strcasecmp(t, tags[i]);
    if (!rep || strcasecmp(t, "input")) return rep;
    const char *ty = dom_get_attr_str(el, "type");
    if (ty && (!strcasecmp(ty, "checkbox") || !strcasecmp(ty, "radio"))) {
        ComputedStyle *s = computed_style_new(el);
        bool none = false;
        if (s) { refresh(ctx, s); const char *a = s->styled ? computed_of(ctx, s, "appearance") : NULL; none = a && !strcmp(a, "none"); computed_style_free(s); }
        return !none;
    }
    return true;
}

/* (computing for Typed OM: js_computed_unresolved) */
static bool g_cs_typed;

static bool display_blockified(JSContextHandle ctx, ComputedStyle *cs) {
    const char *pos = computed_of(ctx, cs, "position");
    if (!strcmp(pos, "absolute") || !strcmp(pos, "fixed")) return true;
    if (strcmp(computed_of(ctx, cs, "float"), "none")) return true;
    NodeId p = dom_parent(cs->el);
    if (p && dom_kind(p) == DOM_K_DOCUMENT) return true;     /* the root element */
    /* (a flex or grid container's item; display: contents ones see through to theirs; the ancestors' styles
     * kept on the chain, taken once, not again for each element and each time display is asked for) */
    if (cs->pseudo) {
        for (int d = 0; p && dom_kind(p) == DOM_K_ELEMENT && d < 8; d++, p = dom_parent(p)) {
            ComputedStyle *ps = computed_style_new(p);
            if (!ps) return false;
            refresh(ctx, ps);
            const char *pd = ps->styled ? computed_of(ctx, ps, "display") : NULL;
            bool contents = pd && !strcmp(pd, "contents");
            bool fg = pd && (strstr(pd, "flex") || strstr(pd, "grid")) && !strstr(pd, "-webkit");
            computed_style_free(ps);
            if (contents) continue;
            return fg;
        }
        return false;
    }
    ComputedStyle *at = cs;
    for (int d = 0; d < 8; d++) {
        ComputedStyle *ps = parent_of(ctx, at);
        if (!ps || !dom_valid(ps->el) || dom_kind(ps->el) != DOM_K_ELEMENT) return false;
        refresh(ctx, ps);
        const char *pd = ps->styled ? computed_of(ctx, ps, "display") : NULL;
        bool contents = pd && !strcmp(pd, "contents");
        bool fg = pd && (strstr(pd, "flex") || strstr(pd, "grid")) && !strstr(pd, "-webkit");
        if (contents) { at = ps; continue; }
        return fg;
    }
    return false;
}

/* ---- a transform list as the matrix it comes to (CSSOM: its resolved value) ---- */
static void m4_mul(double a[16], const double b[16])
{
    double r[16];
    for (int c = 0; c < 4; c++)
        for (int w = 0; w < 4; w++) {
            double v = 0.0;
            for (int k = 0; k < 4; k++) v += a[k * 4 + w] * b[c * 4 + k];
            r[c * 4 + w] = v;
        }
    memcpy(a, r, sizeof r);
}

static double tf_len(const char *t, double base)
{
    /* (a sum, as calc() computes to: each part of it) */
    if (!strncmp(t, "calc(", 5)) {
        double sum = 0.0, sign = 1.0;
        for (const char *q = t + 5; *q && *q != ')'; ) {
            if (*q == ' ') { q++; continue; }
            if ((*q == '-' || *q == '+') && q[1] == ' ') { sign = *q == '-' ? -1.0 : 1.0; q += 2; continue; }
            char *e = NULL;
            double v = strtod(q, &e);
            if (e == q) break;
            sum += sign * (*e == '%' ? v * base / 100.0 : v);
            sign = 1.0;
            q = e;
            while (*q && *q != ' ' && *q != ')') q++;
        }
        return sum;
    }
    char *e = NULL;
    double v = strtod(t, &e);
    if (e && *e == '%') return v * base / 100.0;
    return v;
}

static double tf_ang(const char *t)
{
    char *e = NULL;
    double v = strtod(t, &e);
    /* (an angle with no end is none) */
    if (!isfinite(v) || fabs(v) >= 1e30) return 0.0;
    if (!e) return v * 3.14159265358979323846 / 180.0;
    if (!strncmp(e, "rad", 3)) return v;
    if (!strncmp(e, "grad", 4)) return v * 3.14159265358979323846 / 200.0;
    if (!strncmp(e, "turn", 4)) return v * 2.0 * 3.14159265358979323846;
    return v * 3.14159265358979323846 / 180.0;
}

/* NULL when it can't be read (calc() left in it, say). */
static char *transform_matrix(const char *list, double w, double h)
{
    double m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const char *p = list;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *open = strchr(p, '(');
        if (!open) return NULL;
        char name[24];
        size_t nl = (size_t)(open - p);
        if (nl >= sizeof name) return NULL;
        for (size_t i = 0; i < nl; i++) name[i] = (char)tolower((unsigned char)p[i]);
        name[nl] = 0;
        const char *close = open + 1;
        for (int d = 0; *close && (d > 0 || *close != ')'); close++) d += *close == '(' ? 1 : *close == ')' ? -1 : 0;
        if (!*close) return NULL;
        /* (inside only the translations take sums of lengths and percentages) */
        const char *nest = memchr(open + 1, '(', (size_t)(close - open - 1));
        if (nest && (strncmp(name, "translate", 9) || strncmp(nest - 4, "calc", 4))) return NULL;
        char args[16][96];
        int na = 0;
        for (const char *a = open + 1; a < close && na < 16; ) {
            while (a < close && (*a == ' ' || *a == ',')) a++;
            const char *e = a;
            for (int d = 0; e < close && (d > 0 || (*e != ' ' && *e != ',')); e++) d += *e == '(' ? 1 : *e == ')' ? -1 : 0;
            if (e > a) {
                if ((size_t)(e - a) >= sizeof args[0]) return NULL;
                memcpy(args[na], a, (size_t)(e - a));
                args[na++][e - a] = 0;
            }
            a = e;
        }
        double f[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        #define ARG(i) (i < na ? args[i] : "0")
        if (!strcmp(name, "matrix") && na == 6) {
            f[0] = atof(args[0]); f[1] = atof(args[1]); f[4] = atof(args[2]); f[5] = atof(args[3]); f[12] = atof(args[4]); f[13] = atof(args[5]);
        } else if (!strcmp(name, "matrix3d") && na == 16) {
            for (int i = 0; i < 16; i++) f[i] = atof(args[i]);
        } else if (!strcmp(name, "translate")) { f[12] = tf_len(ARG(0), w); f[13] = na > 1 ? tf_len(args[1], h) : 0.0; }
        else if (!strcmp(name, "translatex")) f[12] = tf_len(ARG(0), w);
        else if (!strcmp(name, "translatey")) f[13] = tf_len(ARG(0), h);
        else if (!strcmp(name, "translatez")) f[14] = tf_len(ARG(0), 0.0);
        else if (!strcmp(name, "translate3d")) { f[12] = tf_len(ARG(0), w); f[13] = tf_len(ARG(1), h); f[14] = tf_len(ARG(2), 0.0); }
        else if (!strcmp(name, "scale")) { f[0] = atof(ARG(0)); f[5] = na > 1 ? atof(args[1]) : f[0]; }
        else if (!strcmp(name, "scalex")) f[0] = atof(ARG(0));
        else if (!strcmp(name, "scaley")) f[5] = atof(ARG(0));
        else if (!strcmp(name, "scalez")) f[10] = atof(ARG(0));
        else if (!strcmp(name, "scale3d")) { f[0] = atof(ARG(0)); f[5] = atof(ARG(1)); f[10] = atof(ARG(2)); }
        else if (!strcmp(name, "rotate") || !strcmp(name, "rotatez")) { double a = tf_ang(ARG(0)); f[0] = cos(a); f[1] = sin(a); f[4] = -sin(a); f[5] = cos(a); }
        else if (!strcmp(name, "rotatex")) { double a = tf_ang(ARG(0)); f[5] = cos(a); f[6] = sin(a); f[9] = -sin(a); f[10] = cos(a); }
        else if (!strcmp(name, "rotatey")) { double a = tf_ang(ARG(0)); f[0] = cos(a); f[2] = -sin(a); f[8] = sin(a); f[10] = cos(a); }
        else if (!strcmp(name, "rotate3d") && na == 4) {
            double x = atof(args[0]), y = atof(args[1]), z = atof(args[2]), a = tf_ang(args[3]), l = sqrt(x * x + y * y + z * z);
            if (l > 0.0) {
                x /= l; y /= l; z /= l;
                double c = cos(a), s = sin(a), t = 1.0 - c;
                f[0] = t * x * x + c; f[1] = t * x * y + s * z; f[2] = t * x * z - s * y;
                f[4] = t * x * y - s * z; f[5] = t * y * y + c; f[6] = t * y * z + s * x;
                f[8] = t * x * z + s * y; f[9] = t * y * z - s * x; f[10] = t * z * z + c;
            }
        } else if (!strcmp(name, "skew")) { f[4] = tan(tf_ang(ARG(0))); f[1] = na > 1 ? tan(tf_ang(args[1])) : 0.0; }
        else if (!strcmp(name, "skewx")) f[4] = tan(tf_ang(ARG(0)));
        else if (!strcmp(name, "skewy")) f[1] = tan(tf_ang(ARG(0)));
        else if (!strcmp(name, "perspective")) {
            if (!(na > 0 && !strcmp(args[0], "none"))) {
                double d = tf_len(ARG(0), 0.0);
                f[11] = -1.0 / (d < 1.0 ? 1.0 : d);
            }
        } else return NULL;
        #undef ARG
        m4_mul(m, f);
        p = close + 1;
    }
    char out[400];
    bool flat = m[2] == 0 && m[3] == 0 && m[6] == 0 && m[7] == 0 && m[8] == 0 && m[9] == 0 && m[10] == 1 && m[11] == 0 && m[14] == 0 && m[15] == 1;
    for (int i = 0; i < 16; i++) if (fabs(m[i]) < 1e-9) m[i] = 0.0;
    if (flat) snprintf(out, sizeof out, "matrix(%.6g, %.6g, %.6g, %.6g, %.6g, %.6g)", m[0], m[1], m[4], m[5], m[12], m[13]);
    else {
        size_t n = (size_t)snprintf(out, sizeof out, "matrix3d(");
        for (int i = 0; i < 16; i++) n += (size_t)snprintf(out + n, sizeof out - n, "%.6g%s", m[i], i < 15 ? ", " : ")");
    }
    return strdup(out);
}

/* What the properties script animates last read as, by element: a transition
 * starts from it, when the change comes before the element has one. */
#define BEFORE_N 8192
#define BEFORE_WAYS 4
static struct { NodeId el; const CssPropDef *p; char *v, *spec; bool held; uint32_t used; } g_before[BEFORE_N];
static uint32_t g_before_tick;

/* (its slot: in a set of BEFORE_WAYS by the element and the property's index, the one it has, else an
 * empty one, else the one used longest ago (create).  Was one slot by the property's address: which
 * element and property collided moved with every build, and a collision lost the value a transition
 * starts from) */
static int before_slot(NodeId el, const CssPropDef *p, bool create)
{
    size_t set = ((((size_t)el * 2654435761u) ^ ((size_t)prop_idx(p) * 40503u)) % (BEFORE_N / BEFORE_WAYS)) * BEFORE_WAYS;
    int empty = -1, old = (int)set;
    for (int w = 0; w < BEFORE_WAYS; w++) {
        int k = (int)set + w;
        if (g_before[k].el == el && g_before[k].p == p) { g_before[k].used = ++g_before_tick; return k; }
        if (!g_before[k].p) { if (empty < 0) empty = k; }
        else if ((int32_t)(g_before[k].used - g_before[old].used) < 0) old = k;
    }
    if (!create) return -1;
    int k = empty >= 0 ? empty : old;
    g_before[k].used = ++g_before_tick;
    return k;
}

/* (and what it was declared as: sizes interpolate by that) */
static char *before_swap(NodeId el, const CssPropDef *p, const char *now, const char *spec, char **old_spec)
{
    int k = before_slot(el, p, true);
    bool same = g_before[k].el == el && g_before[k].p == p;
    char *old = same ? g_before[k].v : NULL;
    if (!old) free(g_before[k].v);
    if (old_spec && same) *old_spec = g_before[k].spec;
    else free(g_before[k].spec);
    if (!same) g_before[k].held = false;
    g_before[k].el = el;
    g_before[k].p = p;
    g_before[k].v = strdup(now ? now : "");
    g_before[k].spec = spec ? strdup(spec) : NULL;
    return old;
}

/* (script is running this one: it stays with script until that's over, whatever
 * the last read saw) */
static bool before_held(NodeId el, const CssPropDef *p)
{
    int k = before_slot(el, p, false);
    return k >= 0 && g_before[k].held;
}
static void before_hold(NodeId el, const CssPropDef *p, bool on)
{
    int k = before_slot(el, p, false);
    if (k >= 0) g_before[k].held = on;
}

/* A size that takes more than a number to interpolate. */
static bool size_spec_special(const char *s)
{
    if (!s) return true;
    if (strstr(s, "calc-size(")) return true;
    /* (a percentage: what it comes to is the layout's) */
    if (strchr(s, '%')) return true;
    static const char *const kw[] = { "auto", "none", "min-content", "max-content", "fit-content", "stretch", "initial", "unset", "inherit", "revert", "revert-layer" };
    for (size_t i = 0; i < sizeof(kw) / sizeof(kw[0]); i++) if (!strcasecmp(s, kw[i])) return true;
    return false;
}

/* A color that isn't rgb(), rgba(), hsl(), hwb() or a name. */
static bool color_spec_wide(const char *s)
{
    return s && (strstr(s, "color(") || strstr(s, "lab(") || strstr(s, "lch(") || strstr(s, "color-mix(") || strstr(s, "color-layers("));
}

static bool before_color_wide(NodeId el, const CssPropDef *p)
{
    int k = before_slot(el, p, false);
    return k >= 0 && color_spec_wide(g_before[k].spec);
}

/* Whether what el's size was last read as was such a size. */
/* (an animation of an inset to or from a percentage or auto: what script makes of it is one) */
static int g_in_hook;   /* (and g_in_calc below) */
static bool inset_anim_pct(JSContextHandle ctx, NodeId el, const char *n, const char *under)
{
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberGenericAnim");
    if (!JS_IsFunction(ctx, fn)) return false;
    GCValue args[7] = { dom_js(ctx, el), JS_NewString(ctx, n), JS_NewString(ctx, under ? under : "auto"), JS_UNDEFINED, JS_FALSE, JS_NULL, JS_NULL };
    g_in_hook++;
    GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 7, args);
    g_in_hook--;
    bool pct = false;
    if (JS_IsException(got)) JS_GetException(ctx);
    else if (JS_IsString(got)) { const char *t = JS_ToCString(ctx, got); { double sp_ = 0.0; pct = t && (strchr(t, '%') || ((!strcmp(t, "auto") || !strcmp(t, "initial") || !strcmp(t, "unset")) && layout_query_used_inset(el, 4, false, false, &sp_))); } }   /* (auto: only on a box it positions) */
    return pct;
}

static bool before_pct(NodeId el, const CssPropDef *p)
{
    int k = before_slot(el, p, false);
    return k >= 0 && g_before[k].spec &&
           (strchr(g_before[k].spec, '%') || !strcasecmp(g_before[k].spec, "auto"));
}

static bool before_size_special(NodeId el, const CssPropDef *p)
{
    int k = before_slot(el, p, false);
    return k >= 0 && size_spec_special(g_before[k].spec);
}

static int g_in_calc;

/* A new document: nothing read of the last one's elements counts. */
static ComputedStyle *g_ar_keep[1024];
void computed_style_reset(void)
{
    for (int i = 0; i < 1024; i++) if (g_ar_keep[i]) { computed_style_free(g_ar_keep[i]); g_ar_keep[i] = NULL; }
    extern int css_layout_take_restyled(NodeId *out, int cap);
    extern bool g_css_saw_transition;
    NodeId none[1];
    css_layout_take_restyled(none, 0);
    g_css_saw_transition = false;
    for (int i = 0; i < BEFORE_N; i++) {
        free(g_before[i].v);
        g_before[i].v = NULL;
        free(g_before[i].spec);
        g_before[i].spec = NULL;
        g_before[i].el = 0;
        g_before[i].p = NULL;
    }
}

static bool g_frame_pass;
void computed_style_after_restyle(JSContextHandle ctx);

/* (an element's style for computed_style_after_restyle: kept by element, taken again in place, its declarations
 * kept where its style key is the same (refresh).  A new one each pass cascaded every element read before that
 * a restyle touched: ~100 ms of a Gemini chat switch.  The caller frees it as one of its own.  CYBER_AR_KEEP=0:
 * a new one each time) */
static ComputedStyle *g_ar_keep[1024];
static ComputedStyle *after_restyle_style(JSContextHandle ctx, NodeId el)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_AR_KEEP"); env = !(e && e[0] == '0'); }
    if (!env) {
        ComputedStyle *t = computed_style_new(el);
        if (t) refresh(ctx, t);
        return t;
    }
    uint32_t h = ((uint32_t)el * 2654435761u) >> 22;
    ComputedStyle *e = g_ar_keep[h];
    if (e && e->el == el && !e->pseudo) {
        e->stamp = ~(uint64_t)0;
        refresh(ctx, e);
        e->refs++;
        return e;
    }
    ComputedStyle *t = computed_style_new(el);
    if (!t) return NULL;
    refresh(ctx, t);
    if (e) computed_style_free(e);
    g_ar_keep[h] = t;
    t->refs++;
    return t;
}

/* A style pass styled these elements: of what was read of them, what it comes
 * to now, and a transition from what it was (that is when they start). */
/* A frame's own style pass: only of what the engine doesn't run itself, and the
 * list stays for the forced layout that sees to the rest. */
void computed_style_after_frame(JSContextHandle ctx)
{
    extern unsigned g_anim_restyled_gen;
    extern uint64_t g_anim_restyled_stamp;
    static unsigned seen_gen;
    if (seen_gen == g_anim_restyled_gen) return;
    /* (the document has moved on: reading it would lay out at this point) */
    if (dom_change_stamp() != g_anim_restyled_stamp) return;
    seen_gen = g_anim_restyled_gen;
    g_frame_pass = true;
    computed_style_after_restyle(ctx);
    g_frame_pass = false;
}

void computed_style_after_restyle(JSContextHandle ctx)
{
    extern int css_layout_take_restyled(NodeId *out, int cap);
    extern int css_layout_peek_restyled(NodeId *out, int cap);
    static NodeId els[4096];
    static uint64_t seen[64];
    int n = g_frame_pass ? css_layout_peek_restyled(els, 4096) : css_layout_take_restyled(els, 4096);
    if (!n || g_in_hook || g_in_calc) return;
    /* (a whole page restyled: as many as is reasonable, of those with transitions) */
    static int rot;
    int budget = n < 0 ? 48 : BEFORE_N;
    memset(seen, 0, sizeof seen);
    for (int k = 0; k < n; k++) seen[((uint32_t)els[k] * 2654435761u >> 20) >> 6] |= 1ull << (((uint32_t)els[k] * 2654435761u >> 20) & 63);
    GCValue hook = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberGenericAnim");
    g_in_hook++;
    /* (parents first: what comes down from a parent's transition starts none of its own) */
    static struct { int i, depth; } todo[BEFORE_N];
    int nt = 0;
    for (int w = 0; w < BEFORE_N && budget > 0; w++) {
        int i = (rot + w) % BEFORE_N;
        NodeId el = g_before[i].el;
        if (!el || !g_before[i].v) continue;
        if (g_frame_pass && anim_prop_of(g_before[i].p->name) >= 0) continue;
        bool hit = n < 0 && dom_valid(el) && layout_query_has_anim_spec(el);
        if (!hit && n >= 0) {
            uint32_t h = (uint32_t)el * 2654435761u >> 20;
            if (!(seen[h >> 6] & (1ull << (h & 63)))) continue;
            for (int k = 0; k < n && !hit; k++) hit = els[k] == el;
        }
        if (!hit || !dom_valid(el)) continue;
        /* (one with no transition or animation now: nothing starts from what it was; the value read before is
         * kept as it was (the same, unless this restyle changed it) rather than its style taken again.  Gemini
         * reads visibility, display, line-height of a dozen elements a restyle, none with a transition: each
         * cascaded again, ~100 ms of a chat switch.  CYBER_AR_ALL=1: taken all the same) */
        static int ar_all = -1;
        if (ar_all < 0) { const char *e_ = getenv("CYBER_AR_ALL"); ar_all = e_ && e_[0] == '1'; }
        if (!ar_all && n >= 0 && !g_before[i].held && !anim_has(el, 0) && !layout_query_has_anim_spec(el)) {
            continue;
        }
        budget--;
        if (n < 0) rot = (i + 1) % BEFORE_N;
        int depth = 0;
        for (NodeId a = dom_parent(el); a && depth < 4096; a = dom_parent(a)) depth++;
        int at = nt++;
        /* (an element's together: they share a style) */
        while (at > 0 && (todo[at - 1].depth > depth || (todo[at - 1].depth == depth && g_before[todo[at - 1].i].el > el))) { todo[at] = todo[at - 1]; at--; }
        todo[at].i = i;
        todo[at].depth = depth;
    }
    ComputedStyle *t = NULL;
    NodeId t_el = 0;
    static int blog = -1;
    if (blog < 0) blog = getenv("CYBER_BEFORE_LOG") ? 1 : 0;
    if (blog) {
        int specs = 0, els_ = 0;
        NodeId last = 0;
        for (int w = 0; w < nt; w++) {
            NodeId el = g_before[todo[w].i].el;
            if (el == last) continue;
            last = el;
            els_++;
            if (anim_has(el, 0) || layout_query_has_anim_spec(el)) specs++;
        }
        fprintf(stderr, "[before] %s: %d restyled, %d entries, %d elements, %d with transitions or animations\n", g_frame_pass ? "frame" : "layout", n, nt, els_, specs);
        for (int w = 0; w < nt && w < 3; w++) {
            NodeId el = g_before[todo[w].i].el;
            const char *cl = dom_get_attr_str(el, "class");
            fprintf(stderr, "[before]   <%s.%.50s> %s\n", dom_tag_name(el), cl ? cl : "", g_before[todo[w].i].p->name);
        }
    }
    for (int w = 0; w < nt; w++) {
        int i = todo[w].i;
        NodeId el = g_before[i].el;
        /* (a style of its own: a script's holds no values that skipped the transition) */
        if (t_el != el) {
            if (t) computed_style_free(t);
            t = after_restyle_style(ctx, el);
            t_el = t ? el : 0;
            if (!t) continue;
        }
        const char *now = t->styled && t->spec ? computed_of(ctx, t, g_before[i].p->name) : NULL;
        if (now && strcmp(now, g_before[i].v)) {
            if (JS_IsFunction(ctx, hook) && (anim_has(el, 0) || layout_query_has_anim_spec(el))) {
                const char *spec_now = t->spec[prop_idx(g_before[i].p)];
                GCValue args[7] = { dom_js(ctx, el), JS_NewString(ctx, g_before[i].p->name), JS_NewString(ctx, now), JS_NewString(ctx, g_before[i].v), JS_FALSE,
                                    spec_now ? JS_NewString(ctx, spec_now) : JS_NULL,
                                    g_before[i].spec ? JS_NewString(ctx, g_before[i].spec) : JS_NULL };
                GCValue r = JS_Call(ctx, hook, JS_UNDEFINED, 7, args);
                if (JS_IsException(r)) JS_GetException(ctx);
            }
            free(g_before[i].v);
            g_before[i].v = strdup(now);
            free(g_before[i].spec);
            g_before[i].spec = t->spec[prop_idx(g_before[i].p)] ? strdup(t->spec[prop_idx(g_before[i].p)]) : NULL;
        }
    }
    if (t) computed_style_free(t);
    /* (what a transition names the engine doesn't run: from now on, what it
     * comes to is kept, for the next change to start from) */
    /* (a whole page restyled: those of them with a transition) */
    /* (on a page of modest size: a style each isn't for free) */
    int nreg = layout_query_box_count() > 600 ? 0 : n < 0 ? layout_query_anim_elements(els, 1024) : n;
    for (int k = 0, left = 64; k < nreg && left > 0; k++) {
        NodeId el = els[k];
        if (!dom_valid(el) || dom_kind(el) != DOM_K_ELEMENT) continue;
        const char *aspec = layout_query_anim_spec(el);
        if (!aspec) continue;
        /* (once for an element's list of them) */
        static struct { NodeId el; const char *spec; } looked[2048];
        size_t lk = ((size_t)el * 2654435761u) % 2048;
        if (looked[lk].el == el && looked[lk].spec == aspec) continue;
        looked[lk].el = el;
        looked[lk].spec = aspec;
        left--;
        t = computed_style_new(el);
        refresh(ctx, t);
        const char *names = t->styled && t->spec ? computed_of(ctx, t, "transition-property") : NULL;
        char word[64];
        /* (all: of what script runs, those that tend to be given) */
        static const char all_names[] = "min-width min-height max-width max-height line-height text-indent vertical-align "
            "outline-offset outline-width outline-color background-position-x background-position-y background-size "
            "border-top-left-radius border-top-right-radius border-bottom-left-radius border-bottom-right-radius "
            "border-top-color border-right-color border-bottom-color border-left-color column-gap row-gap column-width "
            "column-count column-rule-width column-rule-color column-height box-shadow text-shadow text-decoration-color "
            "text-decoration-inset object-view-box font-size-adjust font-stretch z-index flex-basis flex-grow flex-shrink order";
        if (names && !strcmp(names, "all")) names = all_names;
        for (const char *q = names; q && *q; ) {
            while (*q == ' ' || *q == ',') q++;
            size_t l = strcspn(q, " ,");
            if (!l) break;
            if (l < sizeof word) {
                memcpy(word, q, l);
                word[l] = 0;
                const CssPropDef *p = css_prop_find(word, l);
                /* (a shorthand names its longhands) */
                const char **lnames = NULL;
                const char *one = word;
                int ln = p && p->longhands ? css_prop_longhands(p, &lnames) : 1;
                for (int li = 0; p && li < ln; li++) {
                    const char *wn = p->longhands ? lnames[li] : one;
                    const CssPropDef *lp = p->longhands ? css_prop_find(wn, strlen(wn)) : p;
                    if (!lp || lp->longhands || anim_prop_of(wn) >= 0) continue;
                    if (before_slot(el, lp, false) < 0) {
                        const char *cur = computed_of(ctx, t, wn);
                        char *old_spec = NULL;
                        free(before_swap(el, lp, cur, t->spec[prop_idx(lp)], &old_spec));
                        free(old_spec);
                    }
                }
            }
            q += l;
        }
        computed_style_free(t);
    }
    g_in_hook--;
}

/* How many tracks [s, e) of a track list says outright (no auto repeat in it). */
static int grid_tracks_said(const char *s, const char *e)
{
    int n = 0;
    while (s < e) {
        while (s < e && isspace((unsigned char)*s)) s++;
        if (s >= e) break;
        const char *q = s;
        int d = 0;
        while (q < e) {
            if (*q == '(' || *q == '[') d++;
            else if (*q == ')' || *q == ']') d--;
            else if (!d && isspace((unsigned char)*q)) break;
            q++;
        }
        if (!strncasecmp(s, "repeat(", 7)) {
            const char *c = memchr(s, ',', (size_t)(q - s));
            if (c) n += atoi(s + 7) * grid_tracks_said(c + 1, q - 1);
        } else if (*s != '[') n++;
        s = q;
    }
    return n;
}

/* grid-template-*: the used tracks, with the line names written. */
static void grid_tracks_walk(const char *s, const char *e, const double *tr, int nt, int *at, char *out, size_t cap, size_t *o, bool *sp)
{
    #define GT_PUT(txt, len) do { size_t l_ = (len); if (*o + l_ + 2 < cap) { if (*sp) out[(*o)++] = ' '; memcpy(out + *o, (txt), l_); *o += l_; *sp = true; } } while (0)
    while (s < e) {
        while (s < e && isspace((unsigned char)*s)) s++;
        if (s >= e) break;
        const char *q = s;
        int d = 0;
        while (q < e) {
            if (*q == '(' || *q == '[') d++;
            else if (*q == ')' || *q == ']') d--;
            else if (!d && isspace((unsigned char)*q)) break;
            q++;
        }
        if (*s == '[') {
            /* (no names: nothing to show) */
            const char *ne = s + 1;
            while (ne < q && (isspace((unsigned char)*ne))) ne++;
            if (*ne != ']') GT_PUT(s, (size_t)(q - s));
        } else if (!strncasecmp(s, "repeat(", 7)) {
            const char *c = memchr(s, ',', (size_t)(q - s));
            if (c) {
                int times = atoi(s + 7);
                bool aut = !times;
                /* (an auto repeat leaves the tracks after it for what says them) */
                int after = aut ? grid_tracks_said(q, e) : 0;
                for (int k = 0; (aut ? *at + after < nt : k < times) && k < 2000; k++) {
                    int was = *at;
                    grid_tracks_walk(c + 1, q - 1, tr, nt, at, out, cap, o, sp);
                    if (*at == was) break;
                }
            }
        } else if (*at < nt) {
            char b[40];
            snprintf(b, sizeof b, "%.6gpx", tr[(*at)++]);
            GT_PUT(b, strlen(b));
        }
        s = q;
    }
    #undef GT_PUT
}

/* A subgrid's resolved template: "subgrid" and a line-name list for each of
 * its nl lines, the given lists first, repeat(auto-fill, ...) filling what
 * the lists after it leave, the lists past the last line dropped. */
static char *subgrid_resolved(const char *spec, int nl)
{
    enum { NMAX = 512 };
    const char *ps[NMAX], *qs[NMAX], *rs[NMAX];
    size_t pl[NMAX], ql[NMAX], rl[NMAX];
    int npre = 0, npost = 0, nrep = 0;
    bool fill = false;
    const char *q = spec + 7;
    while (*q) {
        while (isspace((unsigned char)*q)) q++;
        if (*q == '[') {
            const char *e = strchr(q, ']');
            if (!e) break;
            if (!fill && npre < NMAX) { ps[npre] = q; pl[npre++] = (size_t)(e - q + 1); }
            else if (fill && npost < NMAX) { qs[npost] = q; ql[npost++] = (size_t)(e - q + 1); }
            q = e + 1;
        } else if (!strncasecmp(q, "repeat(", 7)) {
            const char *a = q + 7;
            while (isspace((unsigned char)*a)) a++;
            bool af = !strncasecmp(a, "auto-fill", 9);
            int count = af ? 0 : atoi(a);
            const char *c = strchr(a, ',');
            const char *close = c ? strchr(c, ')') : NULL;
            if (!c || !close) break;
            const char *g[NMAX];
            size_t gl[NMAX];
            int ng = 0;
            for (const char *b = c + 1; b < close && ng < NMAX;) {
                const char *o = memchr(b, '[', (size_t)(close - b));
                if (!o) break;
                const char *e = memchr(o, ']', (size_t)(close - o));
                if (!e) break;
                g[ng] = o;
                gl[ng++] = (size_t)(e - o + 1);
                b = e + 1;
            }
            if (af && !fill) {
                fill = true;
                for (int k = 0; k < ng && nrep < NMAX; k++) { rs[nrep] = g[k]; rl[nrep++] = gl[k]; }
            } else {
                for (int t = 0; t < count && t < NMAX; t++)
                    for (int k = 0; k < ng; k++) {
                        if (!fill && npre < NMAX) { ps[npre] = g[k]; pl[npre++] = gl[k]; }
                        else if (fill && npost < NMAX) { qs[npost] = g[k]; ql[npost++] = gl[k]; }
                    }
            }
            q = close + 1;
        } else break;
    }
    char out[8192];
    size_t o = (size_t)snprintf(out, sizeof out, "subgrid");
    int n = 0;
    for (int k = 0; k < npre && n < nl && o + 64 < sizeof out; k++, n++) o += (size_t)snprintf(out + o, sizeof out - o, " %.*s", (int)pl[k], ps[k]);
    if (fill && nrep > 0) {
        int room = nl - n - npost;
        int reps = room > 0 ? room / nrep : 0;
        for (int t = 0; t < reps; t++)
            for (int k = 0; k < nrep && n < nl && o + 64 < sizeof out; k++, n++) o += (size_t)snprintf(out + o, sizeof out - o, " %.*s", (int)rl[k], rs[k]);
    }
    for (int k = 0; k < npost && n < nl && o + 64 < sizeof out; k++, n++) o += (size_t)snprintf(out + o, sizeof out - o, " %.*s", (int)ql[k], qs[k]);
    for (; n < nl && o + 8 < sizeof out; n++) o += (size_t)snprintf(out + o, sizeof out - o, " []");
    out[o] = 0;
    return strdup(out);
}

static char *grid_tracks_resolved(const char *spec, const double *tr, int nt, int lead)
{
    char out[4096];
    size_t o = 0;
    bool sp = false;
    int at = 0;
    /* (implicit tracks before the explicit ones) */
    while (at < lead && at < nt && o + 48 < sizeof out) {
        if (sp) out[o++] = ' ';
        o += (size_t)snprintf(out + o, sizeof out - o, "%.6gpx", tr[at++]);
        sp = true;
    }
    tr += at;
    nt -= at;
    at = 0;
    if (strcasecmp(spec, "none")) grid_tracks_walk(spec, spec + strlen(spec), tr, nt, &at, out, sizeof out, &o, &sp);
    while (at < nt && o + 48 < sizeof out) {
        if (sp) out[o++] = ' ';
        o += (size_t)snprintf(out + o, sizeof out - o, "%.6gpx", tr[at++]);
        sp = true;
    }
    out[o] = 0;
    /* (names side by side are one list) */
    for (char *q; (q = strstr(out, "] [")); ) memmove(q, q + 2, strlen(q + 2) + 1), *q = ' ';
    return strdup(o ? out : "none");
}

static int g_comp_base;
/* Whether s's anchor functions can find an anchor here: only an absolutely
 * positioned box has one, and without a name, only by its position-anchor. */
static bool anchor_fns_valid(JSContextHandle ctx, ComputedStyle *cs, const char *s)
{
    const char *pos = computed_of(ctx, cs, "position");
    if (strcmp(pos, "absolute") && strcmp(pos, "fixed")) return false;
    const char *pa = computed_of(ctx, cs, "position-anchor");
    bool has_default = pa && strcmp(pa, "auto") && strcmp(pa, "none") && pa[0];
    for (const char *f = s; (f = strstr(f, "anchor")); f++) {
        const char *open = strchr(f, '(');
        if (!open || (f > s && (isalnum((unsigned char)f[-1]) || f[-1] == '-'))) continue;
        const char *a = open + 1;
        while (*a == ' ') a++;
        /* (a side or size without a name of its own) */
        bool named = a[0] == '-' && a[1] == '-';
        if (!named && !has_default) return false;
    }
    return true;
}

/* s with each anchor function as its fallback (malloc'd); NULL if one has none. */
static char *anchor_fallbacks(const char *s)
{
    size_t n = strlen(s);
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        bool fn = (!strncmp(s + i, "anchor(", 7) || !strncmp(s + i, "anchor-size(", 12)) &&
                  (i == 0 || !(isalnum((unsigned char)s[i - 1]) || s[i - 1] == '-'));
        if (!fn) { out[o++] = s[i++]; continue; }
        const char *open = strchr(s + i, '(');
        int depth = 0;
        const char *comma = NULL, *close = NULL;
        for (const char *c = open; *c; c++) {
            if (*c == '(') depth++;
            else if (*c == ')' && --depth == 0) { close = c; break; }
            else if (*c == ',' && depth == 1 && !comma) comma = c;
        }
        if (!close || !comma) { free(out); return NULL; }
        const char *fb = comma + 1;
        while (*fb == ' ') fb++;
        size_t fl = (size_t)(close - fb);
        while (fl && fb[fl - 1] == ' ') fl--;
        memcpy(out + o, fb, fl);
        o += fl;
        i = (size_t)(close - s) + 1;
    }
    out[o] = 0;
    return out;
}

/* One word of an origin against its span: a keyword, a length, a percentage
 * or calc(A% +/- Bpx); false when it's none of these. */
static bool origin_word_px(const char *t, double span, double *v) {
    if (!strcmp(t, "center")) { *v = span / 2.0; return true; }
    if (!strcmp(t, "left") || !strcmp(t, "top")) { *v = 0.0; return true; }
    if (!strcmp(t, "right") || !strcmp(t, "bottom")) { *v = span; return true; }
    double a = 0.0, b = 0.0;
    char op = 0;
    if (sscanf(t, "calc(%lf%% %c %lfpx)", &a, &op, &b) == 3 && (op == '+' || op == '-')) { *v = a * span / 100.0 + (op == '-' ? -b : b); return true; }
    if (strchr(t, '(')) return false;
    *v = strchr(t, '%') ? atof(t) * span / 100.0 : atof(t);
    return true;
}

/* An origin in pixels, where there is a box (r is taken). */
static char *origin_px(ComputedStyle *cs, const char *n, char *r) {
    if (!r || !cs->used.rendered || cs->pseudo || (strcmp(n, "transform-origin") && strcmp(n, "perspective-origin"))) return r;
    if (!strchr(r, '%') && !strstr(r, "left") && !strstr(r, "right") && !strstr(r, "top") && !strstr(r, "bottom") && !strstr(r, "center")) return r;
    double w = cs->used.content_width + cs->used.padding[1] + cs->used.padding[3] + cs->used.border[1] + cs->used.border[3];
    double h = cs->used.content_height + cs->used.padding[0] + cs->used.padding[2] + cs->used.border[0] + cs->used.border[2];
    /* (words at the top level: a calc()'s spaces are its own) */
    char a[3][64] = { "", "", "" };
    int got = 0, depth = 0;
    size_t l = 0;
    for (const char *q = r; ; q++) {
        if (*q == '(') depth++;
        else if (*q == ')') depth--;
        if (!*q || (*q == ' ' && depth == 0)) {
            if (l) { a[got][l] = 0; if (++got == 3) break; l = 0; }
            if (!*q) break;
            continue;
        }
        if (l < 63) a[got][l++] = *q;
    }
    if (!got) return r;
    double v[2] = { 0.5 * w, 0.5 * h };
    const char *word[2] = { a[0], got > 1 ? a[1] : "center" };
    /* (a vertical keyword first: the other way round) */
    if (!strcmp(a[0], "top") || !strcmp(a[0], "bottom") || !strcmp(a[1], "left") || !strcmp(a[1], "right")) { word[0] = got > 1 ? a[1] : "center"; word[1] = a[0]; }
    for (int k = 0; k < 2; k++)
        if (!origin_word_px(word[k], k ? h : w, &v[k])) return r;
    char out[160];
    if (got > 2 && atof(a[2]) != 0.0) snprintf(out, sizeof out, "%.6gpx %.6gpx %s", v[0], v[1], a[2]);
    else snprintf(out, sizeof out, "%.6gpx %.6gpx", v[0], v[1]);
    free(r);
    return strdup(out);
}

int dom_query_directionality(NodeId id);
uint32_t dom_element_state(NodeId el);
/* HTML's rules for parsing dimension values: true with the number and whether a percentage */
static bool hint_dimension_value(const char *v, double *out, bool *pct) {
    if (!v) return false;
    while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\f' || *v == '\r') v++;
    if (*v < '0' || *v > '9') return false;
    double n = 0;
    while (*v >= '0' && *v <= '9') n = n * 10 + (*v++ - '0');
    if (*v == '.' && v[1] >= '0' && v[1] <= '9') {
        double f = 0.1;
        for (v++; *v >= '0' && *v <= '9'; v++, f /= 10) n += (*v - '0') * f;
    } else if (*v == '.') v++;
    *pct = *v == '%';
    *out = n;
    return true;
}

/* (a presentational hint for prop from el's dimension attributes, HTML 15.x: what the cascade
 * leaves unset; malloc'd, or NULL) */
static char *dimension_hint(NodeId el, const char *prop) {
    if (!dom_valid(el) || g_dom.ns[dom_slot(el)] != DOM_NS_HTML) return NULL;
    const char *tg = dom_tag_name(el);
    if (!tg) return NULL;
    bool w = !strcmp(prop, "width"), h = !strcmp(prop, "height");
    bool ml = !strcmp(prop, "margin-left") || !strcmp(prop, "margin-right"), mt = !strcmp(prop, "margin-top") || !strcmp(prop, "margin-bottom");
    /* (<ol type>, <ul type>, <li type>: the list style they map to, HTML 15.3.8, as css_layout.c's hint) */
    if (!strcmp(prop, "list-style-type") && (!strcmp(tg, "ol") || !strcmp(tg, "ul") || !strcmp(tg, "li"))) {
        const char *v = dom_attr(el, "type");
        if (!v) return NULL;
        const char *ls = NULL;
        if (strcmp(tg, "ul")) {
            if (!strcmp(v, "1")) ls = "decimal";
            else if (!strcmp(v, "a")) ls = "lower-alpha";
            else if (!strcmp(v, "A")) ls = "upper-alpha";
            else if (!strcmp(v, "i")) ls = "lower-roman";
            else if (!strcmp(v, "I")) ls = "upper-roman";
        }
        if (!ls && strcmp(tg, "ol")) {
            if (!strcasecmp(v, "disc")) ls = "disc";
            else if (!strcasecmp(v, "circle")) ls = "circle";
            else if (!strcasecmp(v, "square")) ls = "square";
            else if (!strcasecmp(v, "none")) ls = "none";
        }
        if (!ls && !strcmp(tg, "ol")) ls = "decimal";
        if (!ls && !strcmp(tg, "ul")) ls = "disc";
        return ls ? strdup(ls) : NULL;
    }
    /* (tables' and their parts' legacy attributes, HTML 15.3.x: bgcolor, background, bordercolor, align; cellpadding on cells) */
    {
        bool tpart = !strcmp(tg, "table") || !strcmp(tg, "thead") || !strcmp(tg, "tbody") || !strcmp(tg, "tfoot") || !strcmp(tg, "tr") ||
                     !strcmp(tg, "td") || !strcmp(tg, "th");
        extern bool css_layout_legacy_color_rgb(const char *v, char *out, size_t cap);
        char cb[64];
        bool bgok = tpart || !strcmp(tg, "body");
        if (bgok && !strcmp(prop, "background-color")) {
            const char *bc = dom_attr(el, "bgcolor");
            if (bc && css_layout_legacy_color_rgb(bc, cb, sizeof cb)) return strdup(cb);
            return NULL;
        }
        if (bgok && !strcmp(prop, "background-image")) {
            const char *bg = dom_attr(el, "background");
            if (!bg || !*bg) return NULL;
            extern const char *g_cyber_start_url;
            extern char *wurl_resolve(const char *base, const char *href);
            char *abs = g_cyber_start_url ? wurl_resolve(g_cyber_start_url, bg) : NULL;
            const char *u = abs ? abs : bg;
            size_t ul = strlen(u);
            char *o = malloc(ul + 8);
            if (o) snprintf(o, ul + 8, "url(\"%s\")", u);
            free(abs);
            return o;
        }
        if (!strcmp(tg, "table") && !strncmp(prop, "border-", 7) && strstr(prop, "-color") && strcmp(prop, "border-color")) {
            const char *bc = dom_attr(el, "bordercolor");
            if (bc && css_layout_legacy_color_rgb(bc, cb, sizeof cb)) return strdup(cb);
            return NULL;
        }
        if (!strcmp(prop, "text-align") && tpart && strcmp(tg, "table")) {
            const char *al = dom_attr(el, "align");
            if (al) {
                if (!strcasecmp(al, "center") || !strcasecmp(al, "middle")) return strdup("center");
                if (!strcasecmp(al, "left")) return strdup("left");
                if (!strcasecmp(al, "right")) return strdup("right");
                if (!strcasecmp(al, "justify")) return strdup("justify");
            }
            if (!al && !strcmp(tg, "th")) return strdup("center");
            return NULL;
        }
        if ((!strcmp(tg, "td") || !strcmp(tg, "th")) && !strncmp(prop, "padding-", 8)) {
            NodeId t = dom_parent(el);
            while (t && !(dom_kind(t) == DOM_K_ELEMENT && !strcmp(dom_tag_name(t), "table"))) t = dom_parent(t);
            const char *cp = t ? dom_attr(t, "cellpadding") : NULL;
            if (!cp) return NULL;
            while (*cp == ' ' || *cp == '\t' || *cp == '\n' || *cp == '\f' || *cp == '\r') cp++;
            if (*cp == '+') cp++;
            if (*cp < '0' || *cp > '9') return NULL;
            char pb[32];
            snprintf(pb, sizeof pb, "%ldpx", strtol(cp, NULL, 10));
            return strdup(pb);
        }
    }
    /* (img and object border: a non-negative integer, a solid border that wide) */
    if (!strncmp(prop, "border-", 7) && (!strcmp(tg, "img") || !strcmp(tg, "object") ||
                                         (!strcmp(tg, "input") && dom_attr(el, "type") && !strcasecmp(dom_attr(el, "type"), "image")))) {
        bool bw = strstr(prop, "-width") != NULL, bs = strstr(prop, "-style") != NULL;
        const char *bv = dom_attr(el, "border");
        if ((!bw && !bs) || !bv) return NULL;
        if (strcmp(prop, "border-top-width") && strcmp(prop, "border-right-width") && strcmp(prop, "border-bottom-width") && strcmp(prop, "border-left-width") &&
            strcmp(prop, "border-top-style") && strcmp(prop, "border-right-style") && strcmp(prop, "border-bottom-style") && strcmp(prop, "border-left-style")) return NULL;
        while (*bv == ' ' || *bv == '\t' || *bv == '\n' || *bv == '\f' || *bv == '\r') bv++;
        bool negb = *bv == '-';
        if (*bv == '+' || *bv == '-') bv++;
        if (*bv < '0' || *bv > '9') return NULL;
        long nb = 0;
        while (*bv >= '0' && *bv <= '9' && nb < 100000) nb = nb * 10 + (*bv++ - '0');
        if (negb && nb) return NULL;   /* (a minus sign before anything but zero: not a non-negative integer) */
        if (bs) return strdup("solid");
        char bb[32];
        snprintf(bb, sizeof bb, "%ldpx", nb);
        return strdup(bb);
    }
    /* (li value: counter-set list-item N; ol start: counter-reset list-item N-1, or reversed(list-item) N+1, HTML 15.3.8) */
    if ((!strcmp(prop, "counter-set") && !strcmp(tg, "li")) || (!strcmp(prop, "counter-reset") && !strcmp(tg, "ol"))) {
        const char *av = dom_attr(el, !strcmp(tg, "li") ? "value" : "start");
        if (!av) return NULL;
        while (*av == ' ' || *av == '\t' || *av == '\n' || *av == '\f' || *av == '\r') av++;
        bool neg = *av == '-';
        if (*av == '-' || *av == '+') av++;
        if (*av < '0' || *av > '9') return NULL;
        long long v = 0;
        while (*av >= '0' && *av <= '9' && v < 3000000000LL) v = v * 10 + (*av++ - '0');
        if (neg) v = -v;
        if (v > 2147483647LL) v = 2147483647LL;
        if (v < -2147483648LL) v = -2147483648LL;
        char cb2[64];
        if (!strcmp(tg, "li")) snprintf(cb2, sizeof cb2, "list-item %lld", v);
        else if (dom_attr(el, "reversed")) snprintf(cb2, sizeof cb2, "reversed(list-item) %lld", v + 1);
        else snprintf(cb2, sizeof cb2, "list-item %lld", v - 1);
        return strdup(cb2);
    }
    if (!w && !h && !ml && !mt && strcmp(prop, "aspect-ratio")) return NULL;
    bool image_input = !strcmp(tg, "input") && dom_attr(el, "type") && !strcasecmp(dom_attr(el, "type"), "image");
    bool media = !strcmp(tg, "iframe") || !strcmp(tg, "marquee") || !strcmp(tg, "video") || !strcmp(tg, "object") ||
                 !strcmp(tg, "embed") || !strcmp(tg, "img") || image_input;
    /* (img, video and image buttons: width and height attributes, numbers both, map to aspect-ratio: auto w / h; an img's
     * chosen <source>'s when that has them) */
    if (!strcmp(prop, "aspect-ratio") && (!strcmp(tg, "img") || !strcmp(tg, "video") || image_input)) {
        NodeId from = el;
        if (!strcmp(tg, "img")) {
            extern NodeId display_list_picture_source(uint32_t img);
            NodeId src = display_list_picture_source(el);
            if (src && dom_attr(src, "width") && dom_attr(src, "height")) from = src;
        }
        double aw, ah;
        bool ap, hp;
        if (!hint_dimension_value(dom_attr(from, "width"), &aw, &ap) || !hint_dimension_value(dom_attr(from, "height"), &ah, &hp) || ap || hp) return NULL;
        char ab[96];
        snprintf(ab, sizeof ab, "auto %.10g / %.10g", aw, ah);
        return strdup(ab);
    }
    const char *attr = NULL;
    bool zero_ok = true;
    /* (an img in a picture: its chosen source's width and height, when that has them) */
    if ((w || h) && !strcmp(tg, "img")) {
        extern NodeId display_list_picture_source(uint32_t img);
        NodeId src = display_list_picture_source(el);
        const char *sv = src ? dom_attr(src, w ? "width" : "height") : NULL;
        double sn;
        bool spct;
        if (sv && hint_dimension_value(sv, &sn, &spct)) {
            char sb[64];
            snprintf(sb, sizeof sb, "%.10g%s", sn, spct ? "%" : "px");
            return strdup(sb);
        }
    }
    if (w || h) {
        if (media) attr = w ? "width" : "height";
        else if (w && (!strcmp(tg, "hr") || !strcmp(tg, "col"))) attr = "width";
        else if (!strcmp(tg, "td") || !strcmp(tg, "th")) { attr = w ? "width" : "height"; zero_ok = false; }
        else if (!strcmp(tg, "table")) { attr = w ? "width" : "height"; zero_ok = !w; }
        else if (h && !strcmp(tg, "tr")) attr = "height";
    } else if (!strcmp(tg, "embed") || !strcmp(tg, "img") || !strcmp(tg, "object") || image_input || !strcmp(tg, "marquee")) {
        attr = ml ? "hspace" : "vspace";
    }
    if (!attr) return NULL;
    double n;
    bool pct;
    if (!hint_dimension_value(dom_attr(el, attr), &n, &pct) || (!zero_ok && n == 0)) return NULL;
    char buf[64];
    snprintf(buf, sizeof buf, "%.10g%s", n, pct ? "%" : "px");
    return strdup(buf);
}

static char *compute(JSContextHandle ctx, ComputedStyle *cs, const CssPropDef *p) {
    CST("compute %s", p->name);
    if (!cs->styled) return strdup("");
    if (!strcmp(p->name, "direction") && cs->el && !cs->pseudo) {
        const char *d = dom_attr(cs->el, "dir");
        if (d && !strcasecmp(d, "auto")) return strdup(dom_query_directionality(cs->el) ? "rtl" : "ltr");
    }
    {
        char phys[64];
        if (css_logical_physical(p->name, cs->used.writing_mode, cs->used.rtl, phys, sizeof phys))
            return strdup(computed_of(ctx, cs, phys));
    }
    int i = prop_idx(p);
    const char *s = cs->spec[i];
    const char *n = p->name;
    /* (aspect-ratio auto, as the initial value is: the width and height attributes' ratio over it) */
    /* (an ol's start over the UA's list-item reset) */
    if (!cs->pseudo && cs->el && !strcmp(n, "counter-reset") && (!s || !strcmp(s, "list-item") || !strcmp(s, "reversed(list-item)") || !strcmp(s, "list-item 0"))) {
        char *ch = dimension_hint(cs->el, n);
        if (ch) return ch;
    }
    if (!cs->pseudo && cs->el && !strcmp(n, "aspect-ratio") && (!s || !strcmp(s, "auto"))) {
        char *ah = dimension_hint(cs->el, n);
        if (ah) return ah;
    }
    /* (nothing in the cascade: a dimension attribute's presentational hint) */
    if (!s && !cs->pseudo && cs->el) {
        char *dh = dimension_hint(cs->el, n);
        /* (a percentage width or height of a rendered box: its resolved value is what it is used as, below) */
        if (dh && strchr(dh, '%') && (!strcmp(n, "width") || !strcmp(n, "height")) && cs->used.display && strcmp(cs->used.display, "none")) {
            s = cs->spec[i] = dh;
        } else if (dh) return dh;
    }
    /* (<font size>: its legacy font size, HTML 15.3.4, the keyword's size) */
    if (!s && !cs->pseudo && cs->el && !strcmp(n, "font-size") && !strcmp(dom_tag_name(cs->el), "font") && dom_attr(cs->el, "size")) {
        const char *q = dom_attr(cs->el, "size");
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\f' || *q == '\r') q++;
        int mode = 0;
        if (*q == '+') { mode = 1; q++; } else if (*q == '-') { mode = -1; q++; }
        if (*q >= '0' && *q <= '9') {
            long v = 0;
            while (*q >= '0' && *q <= '9' && v < 1000) v = v * 10 + (*q++ - '0');
            if (mode == 1) v = 3 + v; else if (mode == -1) v = 3 - v;
            if (v > 7) v = 7;
            if (v < 1) v = 1;
            static const int px[] = { 0, 10, 13, 16, 18, 24, 32, 48 };
            char b[16];
            snprintf(b, sizeof b, "%dpx", px[v]);
            return strdup(b);
        }
    }
    /* (an image button's border attribute: over the user agent's input border, as a presentational hint is) */
    if (s && !cs->pseudo && cs->el && !strncmp(n, "border-", 7) && dom_attr(cs->el, "border") && !strcmp(dom_tag_name(cs->el), "input") &&
        dom_attr(cs->el, "type") && !strcasecmp(dom_attr(cs->el, "type"), "image") && (!strcmp(s, "2px") || !strcmp(s, "solid"))) {
        char *dh = dimension_hint(cs->el, n);
        if (dh) return dh;
    }
    /* (an element's default display is the user agent's: what layout gave it) */
    if (!s && !strcmp(n, "display") && cs->used.display) s = cs->used.display;
    /* (::before's and ::after's content: normal is none, CSS Content 3) */
    if ((cs->pseudo == 1 || cs->pseudo == 2) && !strcmp(n, "content") && (!s || !strcmp(s, "normal"))) s = "none";
    /* (<table>'s border-spacing: the user agent's 2px) */
    if (!s && !strcmp(n, "border-spacing") && dom_valid(cs->el) && !cs->pseudo && g_dom.ns[dom_slot(cs->el)] == DOM_NS_HTML) {
        const char *tg = dom_tag_name(cs->el);
        if (tg && !strcasecmp(tg, "table")) s = "2px 2px";
    }
    /* (anchor(): the number it came to; none: auto) */
    if (s && !cs->pseudo && strstr(s, "anchor") && (!strcmp(n, "top") || !strcmp(n, "right") || !strcmp(n, "bottom") || !strcmp(n, "left"))) {
        double v = 0.0;
        static __thread char anchor_px[48];
        int side = n[0] == 't' ? 0 : n[0] == 'r' ? 1 : n[0] == 'b' ? 2 : 3;
        if (layout_query_anchor_inset(cs->el, side, &v)) {
            snprintf(anchor_px, sizeof anchor_px, "%.6gpx", v);
            s = anchor_px;
        } else {
            s = "auto";
        }
    }
    /* (a pseudo-element's math is flow: only math elements have its layout) */
    if (s && cs->pseudo && !strcmp(n, "display") && strstr(s, "math")) s = strstr(s, "block") ? "block" : "inline";
    if (!s || !strcmp(s, "unset") || !strcmp(s, "revert") || !strcmp(s, "revert-layer") || !strcmp(s, "revert-rule"))
        s = p->inherited ? "inherit" : "initial";
    char *r;
    if (!strcmp(s, "inherit")) {
        ComputedStyle *par = parent_of(ctx, cs);
        r = par && par->styled ? strdup(computed_of(ctx, par, n)) : compute_value(ctx, cs, p, p->initial);
        /* (an inherited font-weight etc. is the parent's computed value) */
    } else {
        /* (anchor functions with nothing to anchor to: their fallbacks, or the property's start) */
        char *swapped = NULL;
        if ((strstr(s, "anchor(") || strstr(s, "anchor-size(")) && !anchor_fns_valid(ctx, cs, s)) {
            swapped = anchor_fallbacks(s);
            if (!swapped) s = "initial";
        }
        r = compute_value(ctx, cs, p, !strcmp(s, "initial") ? p->initial : swapped ? swapped : s);
        free(swapped);
        /* (Typed OM's computed value: currentcolor stays itself) */
        if (g_cs_typed && r && !strcasecmp(s, "currentcolor") && strcmp(n, "color")) { free(r); r = strdup("currentcolor"); }
    }
    /* the properties whose computed value depends on another one (not Typed OM's) */
    if (strstr(n, "-width") && !strncmp(n, "border-", 7) && !strstr(n, "image")) {
        char style[64];
        snprintf(style, sizeof style, "%.*sstyle", (int)(strlen(n) - 5), n);
        const char *st = g_cs_typed ? "" : computed_of(ctx, cs, style);
        if (!strcmp(st, "none") || !strcmp(st, "hidden")) { free(r); r = strdup("0px"); }
    }
    /* (an outline's and a column rule's width: as given, whatever their style) */
    /* (a line's width, and outline-offset's size, in whole device pixels: one at least) */
    if ((strstr(n, "-width") && (!strncmp(n, "border-", 7) || !strncmp(n, "outline", 7) || !strcmp(n, "column-rule-width") || !strcmp(n, "row-rule-width")) &&
         !strstr(n, "image")) || !strcmp(n, "outline-offset")) {
        char *e = NULL;
        double v = r ? strtod(r, &e) : 0.0;
        if (r && e != r && !strcmp(e, "px") && v != 0.0 && !anim_has(cs->el, 0)) {
            double m = fabs(v), snapped = m < 1e-6 ? 0.0 : m < 1.0 ? 1.0 : floor(m);
            if (snapped != m) {
                char b[48];
                snprintf(b, sizeof b, "%gpx", v < 0 ? -snapped : snapped);
                free(r);
                r = strdup(b);
            }
        }
    }
    /* (a block ruby inside a ruby or one of its internal boxes: inlinified) */
    if (r && !strcmp(n, "display") && !strcmp(r, "block ruby")) {
        NodeId p = dom_parent(cs->el);
        for (int d = 0; p && dom_kind(p) == DOM_K_ELEMENT && d < 8; d++, p = dom_parent(p)) {
            ComputedStyle *ps = computed_style_new(p);
            if (!ps) break;
            refresh(ctx, ps);
            const char *pd = ps->styled ? computed_of(ctx, ps, "display") : NULL;
            bool contents = pd && !strcmp(pd, "contents");
            bool rb = pd && (!strcmp(pd, "ruby") || !strncmp(pd, "ruby-", 5));
            computed_style_free(ps);
            if (contents) continue;
            if (rb) { free(r); r = strdup("ruby"); }
            break;
        }
    }
    if (0) {
    } else if (!strcmp(n, "float")) {
        const char *pos = computed_of(ctx, cs, "position");
        if (!strcmp(pos, "absolute") || !strcmp(pos, "fixed")) { free(r); r = strdup("none"); }
    } else if (!strcmp(n, "display") && display_blockified(ctx, cs)) {
        static const char *const map[][2] = {
            { "inline", "block" }, { "inline-block", "block" }, { "run-in", "block" }, { "inline-flex", "flex" },
            { "inline-grid", "grid" }, { "inline-table", "table" }, { "table-row-group", "block" },
            { "table-column", "block" }, { "table-column-group", "block" }, { "table-header-group", "block" },
            { "table-footer-group", "block" }, { "table-row", "block" }, { "table-cell", "block" },
            { "table-caption", "block" }, { "inline list-item", "block list-item" }, { "-webkit-inline-box", "-webkit-box" },
            { "ruby-base", "block" }, { "ruby-text", "block" }, { "ruby-base-container", "block" }, { "ruby-text-container", "block" },
            { "ruby", "block ruby" },
        };
        for (size_t k = 0; k < sizeof map / sizeof map[0]; k++)
            if (!strcmp(r, map[k][0])) { free(r); r = strdup(map[k][1]); break; }
    }
    /* (a ::before or ::after's percentage width: of the box it's in, the nearest that has one) */
    if (r && (cs->pseudo == 1 || cs->pseudo == 2) && !strcmp(n, "width") && strchr(r, '%') && !strchr(r, '(') && !gcs_replaced(ctx, cs->el)) {
        double pct = strtod(r, NULL), w = 0, h = 0;
        for (NodeId a = cs->el; a && dom_kind(a) == DOM_K_ELEMENT; a = dom_parent(a)) {
            /* (display: contents has no box to be in) */
            ComputedStyle *as = computed_style_new(a);
            bool contents = false;
            if (as) { refresh(ctx, as); const char *d = as->styled ? computed_of(ctx, as, "display") : NULL; contents = d && !strcmp(d, "contents"); computed_style_free(as); }
            if (contents) continue;
            if (layout_query_content_size(a, &w, &h) && w > 0) {
                char b[48];
                snprintf(b, sizeof b, "%gpx", pct * w / 100);
                free(r);
                r = strdup(b);
                break;
            }
        }
    }
    /* (an axis that scrolls makes the other one scroll too: visible as auto, clip as hidden) */
    if (r && (!strcmp(n, "overflow-x") || !strcmp(n, "overflow-y")) && !strcmp(r, "visible")) {
        static __thread int ov_depth;
        ov_depth++;
        const char *o = ov_depth == 1 ? computed_of(ctx, cs, n[9] == 'x' ? "overflow-y" : "overflow-x") : NULL;
        ov_depth--;
        if (o && (!strcmp(o, "hidden") || !strcmp(o, "scroll") || !strcmp(o, "auto"))) {
            bool vis = !strcmp(r, "visible");
            free(r);
            r = strdup(vis ? "auto" : "hidden");
        }
    }
    if (r && !strcmp(n, "display") && !strcmp(r, "contents") && dom_valid(cs->el) && (dom_element_state(cs->el) & ((1u << 29) | (1u << 30)))) {
        /* (in the top layer: contents is block) */
        free(r);
        r = strdup("block");
    }
    if (r && !strcmp(n, "display")) {
        /* (math outside MathML: flow) */
        if (strstr(r, "math") && dom_valid(cs->el) && g_dom.ns[dom_slot(cs->el)] != DOM_NS_MATHML) {
            const char *to = strstr(r, "block") ? "block" : "inline";
            free(r);
            r = strdup(to);
        }
        /* (the prefixed flex names: flex's) */
        else if (!strcmp(r, "-webkit-flex")) { free(r); r = strdup("flex"); }
        else if (!strcmp(r, "-webkit-inline-flex")) { free(r); r = strdup("inline-flex"); }
        /* (a vertical box clamped to lines: a block of its own) */
        else if (!strcmp(r, "-webkit-box") || !strcmp(r, "-webkit-inline-box")) {
            const char *orient = computed_of(ctx, cs, "-webkit-box-orient"), *clamp = computed_of(ctx, cs, "-webkit-line-clamp");
            const char *lc = computed_of(ctx, cs, "line-clamp"), *cont = computed_of(ctx, cs, "continue");
            bool clamped = (clamp && *clamp && strcmp(clamp, "none")) || (lc && *lc && strcmp(lc, "none")) || (cont && !strcmp(cont, "discard"));
            if (orient && !strcmp(orient, "vertical") && clamped) {
                bool inl = !strcmp(r, "-webkit-inline-box");
                free(r);
                r = strdup(inl ? "inline-block" : "flow-root");
            }
        }
    }
    /* (a length in em of a font size that is moving, a parent's transition or animation carrying it: of that size, not the laid-out one) */
    bool em_moving = false;
    if (cs->used.rendered && s && anim_any() && (!strncmp(n, "margin-", 7) || !strncmp(n, "padding-", 8) || !strcmp(n, "width") || !strcmp(n, "height"))) {
        char *e_ = NULL;
        double num_ = strtod(s, &e_);
        /* (rem: of the root's, moving) */
        AnimVal rav_;
        NodeId rt_ = cs->el;
        while (rt_ && dom_parent(rt_) && dom_kind(dom_parent(rt_)) == DOM_K_ELEMENT) rt_ = dom_parent(rt_);
        if (e_ && e_ != s && !strcmp(e_, "rem") && rt_ && anim_value(rt_, 0, ANIM_FONT_SIZE, (double)anim_time_ms(), &rav_) && rav_.x > 0.0f) { free(r); r = px(num_ * rav_.x); em_moving = true; }
        else if (e_ && e_ != s && !strcmp(e_, "em")) {
            double fs_ = atof(computed_of(ctx, cs, "font-size"));
            AnimVal fav_;
            bool mv_ = false;
            for (NodeId up_ = cs->el; up_ && !mv_ && dom_kind(up_) == DOM_K_ELEMENT; up_ = dom_parent(up_)) mv_ = anim_value(up_, 0, ANIM_FONT_SIZE, (double)anim_time_ms(), &fav_);
            if (fs_ > 0.0 && !cs->pseudo && mv_) { free(r); r = px(num_ * fs_); em_moving = true; }
        }
    }
    /* resolved values: a rendered box's used sizes, margins and paddings */
    if (cs->used.rendered && !em_moving) {
        static const char *const sides[] = { "top", "right", "bottom", "left" };
        bool size = !strcmp(n, "width") || !strcmp(n, "height");
        bool inline_box = size && !strcmp(computed_of(ctx, cs, "display"), "inline");
        bool bbx = size && !inline_box && !strcmp(computed_of(ctx, cs, "box-sizing"), "border-box");   /* (border-box: the border box's) */
        if (!strcmp(n, "width") && !inline_box) { free(r); r = px(cs->used.content_width + (bbx ? cs->used.padding[1] + cs->used.padding[3] + cs->used.border[1] + cs->used.border[3] : 0.0)); }
        else if (!strcmp(n, "height") && !inline_box) { free(r); r = px(cs->used.content_height + (bbx ? cs->used.padding[0] + cs->used.padding[2] + cs->used.border[0] + cs->used.border[2] : 0.0)); }
        for (int k = 0; k < 4; k++) {
            char m[32], pd[32];
            snprintf(m, sizeof m, "margin-%s", sides[k]);
            snprintf(pd, sizeof pd, "padding-%s", sides[k]);
            if (!strcmp(n, m)) { free(r); r = px(cs->used.margin[k]); }
            else if (!strcmp(n, pd)) { free(r); r = px(cs->used.padding[k]); }
        }
    }
    /* (subgrid on a grid with no grid around it, and intrinsic auto-repeat
     * anywhere but grid lanes: as good as none) */
    bool gt_none = false;
    if (cs->used.rendered && !cs->pseudo && r && (!strcmp(n, "grid-template-columns") || !strcmp(n, "grid-template-rows"))) {
        const char *dsp = computed_of(ctx, cs, "display");
        bool lanes = strstr(dsp, "grid-lanes") != NULL, grid = !strcmp(dsp, "grid") || !strcmp(dsp, "inline-grid");
        if (!strncmp(r, "subgrid", 7) && (grid || lanes)) {
            ComputedStyle *par = parent_of(ctx, cs);
            const char *pd = par ? computed_of(ctx, par, "display") : "block";
            if (!strstr(pd, "grid")) { free(r); r = strdup("none"); gt_none = true; }
        } else if (!lanes && strstr(r, "repeat(auto-")) {
            bool intrinsic = false;
            for (const char *q = r; !intrinsic && (q = strstr(q, "repeat(auto-")); q++) {
                int d = 0;
                const char *e = strchr(q, '(');
                for (const char *w = e; *w; w++) {
                    if (*w == '(') d++;
                    else if (*w == ')' && !--d) break;
                    /* (a word at the repeat's own level, minmax()'s aside) */
                    if (d == 1 && (w[-1] == ' ' || w[-1] == ',' || w[-1] == '(') &&
                        (!strncmp(w, "auto", 4) && !isalpha((unsigned char)w[4]) && w[4] != '-' ? true :
                         !strncmp(w, "min-content", 11) || !strncmp(w, "max-content", 11) || !strncmp(w, "fit-content(", 12))) intrinsic = true;
                }
            }
            if (intrinsic) { free(r); r = strdup("none"); gt_none = true; }
        }
    }
    /* (a subgrid: a name list per line of the tracks it spans) */
    if (cs->used.rendered && !cs->pseudo && r && (!strcmp(n, "grid-template-columns") || !strcmp(n, "grid-template-rows")) &&
        !strncasecmp(r, "subgrid", 7) && (!r[7] || isspace((unsigned char)r[7]))) {
        const char *dsp = computed_of(ctx, cs, "display");
        if (!strcmp(dsp, "grid") || !strcmp(dsp, "inline-grid")) {
            static double sgt[2000];
            bool rows_asked = n[14] == 'r';
            if (cs->used.writing_mode != 0) rows_asked = !rows_asked;
            int nt = layout_query_grid_tracks(cs->el, rows_asked, sgt, 2000);
            if (nt >= 0) {
                char *g = subgrid_resolved(r, nt + 1);
                if (g) { free(r); r = g; }
            }
        }
    }
    /* (a grid's tracks: as they came out) */
    /* (none stays none, implicit tracks or not) */
    if (cs->used.rendered && !cs->pseudo && r && (!strcmp(n, "grid-template-columns") || !strcmp(n, "grid-template-rows")) &&
        !strstr(r, "subgrid") && s && strcmp(s, "none") && !gt_none) {
        const char *dsp = computed_of(ctx, cs, "display");
        if (!strcmp(dsp, "grid") || !strcmp(dsp, "inline-grid") || strstr(dsp, "grid-lanes")) {
            static double tracks[2000];
            /* (its tracks are in its flow's axes) */
            bool rows_asked = n[14] == 'r';
            if (cs->used.writing_mode != 0) rows_asked = !rows_asked;
            int nt = layout_query_grid_tracks(cs->el, rows_asked, tracks, 2000);
            /* (no tracks but the one an empty grid has: none) */
            if (nt >= 0 && !(!strcmp(r, "none") && (nt == 0 || (nt == 1 && tracks[0] == 0.0)))) {
                char *g = grid_tracks_resolved(r, tracks, nt, layout_query_grid_lead(cs->el, rows_asked));
                free(r);
                r = g;
            }
        }
    }
    /* (a background's position along one axis: a length or percentage) */
    if (r && !strchr(r, '(') && (!strcmp(n, "background-position-x") || !strcmp(n, "background-position-y") ||
                                 !strcmp(n, "mask-position-x") || !strcmp(n, "mask-position-y")) &&
        (strstr(r, "left") || strstr(r, "right") || strstr(r, "top") || strstr(r, "bottom") || strstr(r, "center") || strstr(r, "x-") || strstr(r, "y-"))) {
        char out[512], *o = out;
        const char *q = r;
        while (*q && o < out + sizeof out - 48) {
            const char *e = strchr(q, ',');
            size_t l = e ? (size_t)(e - q) : strlen(q);
            char item[96];
            snprintf(item, sizeof item, "%.*s", (int)l, q);
            char kw[24] = "", len[48] = "";
            sscanf(item, " %23s %47s", kw, len);
            bool end = !strcmp(kw, "right") || !strcmp(kw, "bottom") || !strcmp(kw, "x-end") || !strcmp(kw, "y-end");
            bool start = !strcmp(kw, "left") || !strcmp(kw, "top") || !strcmp(kw, "x-start") || !strcmp(kw, "y-start");
            if (!strcmp(kw, "center")) o += sprintf(o, "50%%");
            else if (start && len[0]) o += sprintf(o, "%s", len);
            else if (start) o += sprintf(o, "0%%");
            else if (end && !len[0]) o += sprintf(o, "100%%");
            else if (end) o += sprintf(o, "calc(100%% - %s)", len);
            else o += sprintf(o, "%s", kw);
            q = e ? e + 1 : q + l;
            if (e) o += sprintf(o, ", ");
        }
        *o = 0;
        free(r);
        r = strdup(out);
    }
    r = origin_px(cs, n, r);
    /* (a font's width: the percentage its keyword stands for) */
    if (r && (!strcmp(n, "font-stretch") || !strcmp(n, "font-width"))) {
        static const char *const fw[][2] = { { "ultra-condensed", "50%" }, { "extra-condensed", "62.5%" }, { "condensed", "75%" },
            { "semi-condensed", "87.5%" }, { "normal", "100%" }, { "semi-expanded", "112.5%" }, { "expanded", "125%" },
            { "extra-expanded", "150%" }, { "ultra-expanded", "200%" } };
        for (size_t k = 0; k < 9; k++) if (!strcmp(r, fw[k][0])) { free(r); r = strdup(fw[k][1]); break; }
    }
    /* (keywords of a corner's shape: the superellipse they are) */
    if (r && !strncmp(n, "corner-", 7) && strstr(n, "-shape")) {
        static const char *const kw[][2] = { { "round", "superellipse(1)" }, { "scoop", "superellipse(-1)" }, { "bevel", "superellipse(0)" },
            { "notch", "superellipse(-infinity)" }, { "square", "superellipse(infinity)" }, { "squircle", "superellipse(2)" } };
        for (size_t k = 0; k < 6; k++) if (!strcmp(r, kw[k][0])) { free(r); r = strdup(kw[k][1]); break; }
    }
    /* (a threshold is 0 to 1) */
    if (r && !strcmp(n, "shape-image-threshold")) {
        double t = atof(r);
        if (t < 0.0 || t > 1.0) { free(r); r = strdup(t < 0.0 ? "0" : "1"); }
    }
    /* (a caret's second color, auto: the first's) */
    if (r && !strcmp(n, "caret-color")) {
        size_t rl = strlen(r);
        if (rl > 5 && !strcmp(r + rl - 5, " auto") && strcmp(r, "auto auto")) r[rl - 5] = 0;
    }
    /* (an emphasis mark's fill and shape, both: the shape by the writing mode when not given) */
    if (r && !strcmp(n, "text-emphasis-style") && r[0] != '"' && strcmp(r, "none")) {
        bool filled = !strncmp(r, "filled", 6), open = !strncmp(r, "open", 4);
        const char *shape = filled ? r + 6 : open ? r + 4 : r;
        while (*shape == ' ') shape++;
        if (!*shape) shape = strncmp(computed_of(ctx, cs, "writing-mode"), "horizontal", 10) ? "sesame" : "circle";
        char b[96];
        snprintf(b, sizeof b, "%s%s", open ? "open " : "", shape);
        free(r);
        r = strdup(b);
    }
    /* (a margin is never below nothing) */
    if (r && !strcmp(n, "shape-margin") && r[0] == '-' && isdigit((unsigned char)r[1]) && !strchr(r, '%')) { free(r); r = strdup("0px"); }
    /* (lengths that can't be less than nothing: none, each one) */
    if (r && strchr(r, '-') && !strchr(r, '(') &&
        ((strstr(n, "-width") && (!strncmp(n, "border-", 7) || !strncmp(n, "outline", 7) || !strncmp(n, "column-", 7) || !strncmp(n, "row-rule", 8))) ||
         (!strncmp(n, "border-", 7) && strstr(n, "-radius")) || !strcmp(n, "border-image-width") || !strcmp(n, "border-image-outset") ||
         !strcmp(n, "background-size") || !strcmp(n, "mask-size") || !strcmp(n, "column-width"))) {
        char *o = (char *)malloc(strlen(r) * 3 + 4);
        size_t on = 0;
        for (const char *q = r; o && *q; ) {
            if (*q == '-' && (q == r || q[-1] == ' ' || q[-1] == ',') && (isdigit((unsigned char)q[1]) || q[1] == '.')) {
                char *e = NULL;
                strtod(q, &e);
                if (e && !strncmp(e, "px", 2) && (!e[2] || e[2] == ' ' || e[2] == ',')) { memcpy(o + on, "0px", 3); on += 3; q = e + 2; continue; }
            }
            o[on++] = *q++;
        }
        if (o) { o[on] = 0; free(r); r = o; }
    }
    /* (calc-size(): what it comes to, from what its basis would) */
    bool has_calc_size = s && strstr(s, "calc-size(");
    {
        #define in_calc g_in_calc
        bool sized = !strcmp(n, "width") || !strcmp(n, "height") || !strcmp(n, "min-width") || !strcmp(n, "min-height") ||
                     !strcmp(n, "max-width") || !strcmp(n, "max-height");
        /* (read in the middle of another's: its basis has none, so it doesn't go round) */
        if (sized && in_calc < 4 && !cs->pseudo && s && strstr(s, "calc-size(") && cs->used.rendered) {
            GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberCalcSize");
            if (JS_IsFunction(ctx, fn)) {
                GCValue args[3] = { dom_js(ctx, cs->el), JS_NewString(ctx, n), JS_NewString(ctx, s) };
                in_calc++;
                GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 3, args);
                in_calc--;
                /* (reading it there took the snapshot again, with what it tried in force:
                 * once more, now that's gone) */
                refresh(ctx, cs);
                s = cs->spec ? cs->spec[i] : NULL;
                if (JS_IsException(got)) JS_GetException(ctx);
                else if (JS_IsString(got)) {
                    const char *t = JS_ToCString(ctx, got);
                    if (t) { free(r); r = strdup(t); }
                }
            }
        }
        #undef in_calc
    }
    /* (scale in percentages: as the numbers they are, the last ones if they add nothing) */
    if (r && !strcmp(n, "scale") && strcmp(r, "none") && !strstr(r, "calc(")) {
        double v[3];
        int nv = 0;
        char *q = r, *e;
        while (nv < 3 && *q) {
            v[nv] = strtod(q, &e);
            if (e == q) { nv = -1; break; }
            if (*e == '%') { v[nv] /= 100.0; e++; }
            nv++;
            q = e;
            while (*q == ' ') q++;
        }
        if (nv > 0 && !*q) {
            if (nv == 3 && v[2] == 1.0) nv = 2;
            if (nv == 2 && v[0] == v[1]) nv = 1;
            char t[96];
            int o = 0;
            for (int k = 0; k < nv; k++) o += snprintf(t + o, sizeof t - (size_t)o, "%s%.6g", k ? " " : "", v[k]);
            free(r);
            r = strdup(t);
        }
    }
    /* (filter: amounts as the numbers they come to, each in its range) */
    if (r && (!strcmp(n, "filter") || !strcmp(n, "backdrop-filter")) && strcmp(r, "none")) {
        /* (left out: what does nothing) */
        static const struct { const char *e, *full; } empties[] = { { "blur()", "blur(0px)" }, { "hue-rotate()", "hue-rotate(0deg)" } };
        for (size_t k = 0; k < 2; k++) {
            char *at = strstr(r, empties[k].e);
            if (!at) continue;
            size_t pre = (size_t)(at - r), el = strlen(empties[k].e), fl = strlen(empties[k].full), tail = strlen(at + el);
            char *nr = (char *)malloc(pre + fl + tail + 1);
            if (!nr) break;
            memcpy(nr, r, pre);
            memcpy(nr + pre, empties[k].full, fl);
            memcpy(nr + pre + fl, at + el, tail + 1);
            free(r);
            r = nr;
        }
        static const struct { const char *f; bool capped; } am[] = {
            { "brightness(", false }, { "contrast(", false }, { "saturate(", false },
            { "grayscale(", true }, { "invert(", true }, { "opacity(", true }, { "sepia(", true } };
        for (size_t k = 0; k < sizeof am / sizeof am[0]; k++) {
            size_t fl = strlen(am[k].f);
            for (char *at = strstr(r, am[k].f); at; at = strstr(at + 1, am[k].f)) {
                char *open = at + fl, *close = open;
                int d = 1;
                while (*close && d) { if (*close == '(') d++; else if (*close == ')') d--; if (d) close++; }
                if (!*close) break;
                char arg[160];
                size_t al = (size_t)(close - open);
                if (al >= sizeof arg) continue;
                memcpy(arg, open, al);
                arg[al] = 0;
                double val = al ? css_length_value(arg, 1.0, 0.0, 16.0) : 1.0;
                if (al && strchr(arg, '%') && !strchr(arg, '(')) val = atof(arg) / 100.0;
                else if (al && !strchr(arg, '(') && !strchr(arg, '%')) val = atof(arg);
                if (val < 0.0) val = 0.0;
                if (am[k].capped && val > 1.0) val = 1.0;
                char num[48];
                int nl = snprintf(num, sizeof num, "%.6g", val);
                size_t pre = (size_t)(open - r), tail = strlen(close);
                char *nr = (char *)malloc(pre + (size_t)nl + tail + 1);
                if (!nr) break;
                memcpy(nr, r, pre);
                memcpy(nr + pre, num, (size_t)nl);
                memcpy(nr + pre + (size_t)nl, close, tail + 1);
                at = nr + (at - r);
                free(r);
                r = nr;
            }
        }
    }
    /* (shape(): the defaults of an arc go without saying) */
    if (r && strstr(r, "shape(") && (!strcmp(n, "clip-path") || !strcmp(n, "offset-path") || !strcmp(n, "shape-outside"))) {
        static const char *const words[] = { " ccw", " small" };
        for (int k = 0; k < 2; k++) {
            size_t wl = strlen(words[k]);
            for (char *w = strstr(r, words[k]); w; w = strstr(w, words[k])) {
                if (w[wl] == ',' || w[wl] == ' ' || w[wl] == ')') memmove(w, w + wl, strlen(w + wl) + 1);
                else w += wl;
            }
        }
    }
    /* (position-area: logical words short when there are two; beside span-all
     * a word of either axis says which) */
    if (r && !strcmp(n, "position-area") && strchr(r, ' ')) {
        char a[40] = "", b[40] = "", o[90];
        if (sscanf(r, "%39s %39s", a, b) == 2) {
            bool all0 = !strcmp(a, "span-all"), all1 = !strcmp(b, "span-all");
            if (all0 || all1) {
                /* (start: block first, inline after) */
                char *w = all0 ? b : a;
                const char *axis = all0 ? "inline-" : "block-";
                char *st = strstr(w, "start"), *en = strstr(w, "end");
                char *at = st ? st : en;
                if (at) {
                    size_t pre = (size_t)(at - w);
                    snprintf(o, sizeof o, "%.*s%s%s", (int)pre, w, axis, at);
                    free(r);
                    r = strdup(o);
                }
            } else {
                for (int k = 0; k < 2; k++) {
                    char *w = k ? b : a;
                    char *c;
                    if ((c = strstr(w, "block-")) || (c = strstr(w, "inline-"))) memmove(c, strchr(c, '-') + 1, strlen(strchr(c, '-') + 1) + 1);
                }
                if (!strcmp(a, b)) snprintf(o, sizeof o, "%s", a);
                else snprintf(o, sizeof o, "%s %s", a, b);
                free(r);
                r = strdup(o);
            }
        }
    }
    /* (a positioned box's insets: what they came to) */
    if (cs->used.rendered && !cs->pseudo && r) {
        int side = !strcmp(n, "top") ? 0 : !strcmp(n, "right") ? 1 : !strcmp(n, "bottom") ? 2 : !strcmp(n, "left") ? 3 : -1;
        if (side >= 0 && (!strcmp(r, "auto") || strchr(r, '%'))) {
            static const char *const opp[] = { "bottom", "left", "top", "right" };
            const CssPropDef *od = css_prop_find(opp[side], strlen(opp[side]));
            const char *os = od ? cs->spec[prop_idx(od)] : NULL;
            double v = 0.0;
            layout_query_flush(ctx);
            if (layout_query_used_inset(cs->el, side, !strcmp(r, "auto"), !os || !strcmp(os, "auto") || !strcmp(os, "initial") || !strcmp(os, "unset"), &v)) {
                free(r);
                r = px(v);
            }
        }
    }
    /* (clip's old form without commas: as the one with) */
    if (r && !strcmp(n, "clip") && !strncmp(r, "rect(", 5) && !strchr(r, ',')) {
        char t[160], *o = t;
        const char *q = r;
        while (*q && o < t + sizeof t - 2) {
            if (*q == ' ' && q[-1] != '(' && q[1] != ')') *o++ = ',';
            *o++ = *q++;
        }
        *o = 0;
        free(r);
        r = strdup(t);
    }
    /* a running transition or animation's value (css_anim.h) */
    bool is_transform = !strcmp(n, "transform");
    bool individual = !strcmp(n, "translate") || !strcmp(n, "rotate") || !strcmp(n, "scale");
    /* (sizes between keywords or calc-size()s: over their lengths, in script) */
    bool sized_prop = !strcmp(n, "width") || !strcmp(n, "height") || !strcmp(n, "min-width") || !strcmp(n, "min-height") ||
                      !strcmp(n, "max-width") || !strcmp(n, "max-height");
    /* (colors that interpolate in oklab: over what script works out) */
    bool color_prop = !strcmp(n, "color") || !strcmp(n, "background-color");
    bool wide_color = color_prop && !cs->pseudo && ((s && color_spec_wide(s)) || before_color_wide(cs->el, p));
    /* (a margin, padding or inset by percentage: the store has no length for it) */
    bool box_prop = !strncmp(n, "margin-", 7) || !strncmp(n, "padding-", 8) || !strcmp(n, "top") || !strcmp(n, "right") || !strcmp(n, "bottom") || !strcmp(n, "left");
    bool inset_ = !strcmp(n, "top") || !strcmp(n, "right") || !strcmp(n, "bottom") || !strcmp(n, "left");
    /* (inherit, of a parent's percentage: a percentage here too, the engine not running it) */
    const char *s_inh = NULL;
    if (s && (sized_prop || box_prop) && !cs->pseudo && !strcasecmp(s, "inherit")) {
        ComputedStyle *pp_ = parent_of(ctx, cs);
        const char *ps_ = pp_ && pp_->spec ? pp_->spec[prop_idx(p)] : NULL;
        if (ps_ && strchr(ps_, '%')) s_inh = ps_;
    }
    bool box_pct = box_prop && !cs->pseudo && (s_inh || (s && (strchr(s, '%') || !strcasecmp(s, "auto"))) || (inset_ && anim_has(cs->el, 0) && !g_in_hook && !g_in_calc && inset_anim_pct(ctx, cs->el, n, r)) || before_pct(cs->el, p) || before_held(cs->el, p));   /* (an inset not set, animated: auto) */
    bool generic_size = sized_prop && !cs->pseudo && (has_calc_size || s_inh || before_held(cs->el, p) || (s && (size_spec_special(s) || before_size_special(cs->el, p))) ||
                        !strcmp(computed_of(ctx, cs, "interpolate-size"), "allow-keywords"));
    /* (script working out what a declaration comes to: the declaration alone) */
    int ap = is_transform || individual || !strncmp(n, "offset-", 7) || !strcmp(n, "clip-path") || !strcmp(n, "filter") || !strcmp(n, "backdrop-filter") || !strncmp(n, "grid-template-", 14) || generic_size || box_pct || wide_color || (sized_prop && (g_in_calc || g_in_hook)) ? -1 : anim_prop_of(n);
    AnimVal av;
    /* (what composition builds on is the value under the animation; the script works it out) */
    extern bool g_css_saw_composition;
    bool comp_path = g_css_saw_composition && !g_comp_base && ap >= 0 && !g_in_hook && !g_in_calc && !cs->pseudo && anim_has(cs->el, 0) && strncmp(n, "animation", 9);
    bool comp_used = false;
    if (comp_path) {
        bool held = cs->used.rendered;
        cs->used.rendered = false;
        g_comp_base++;
        char *under = compute(ctx, cs, p);
        g_comp_base--;
        /* (a font size is read from the box) */
        if (!strcmp(n, "font-size") && s && strstr(s, "px") && !strchr(s, '(')) { free(under); under = strdup(s); }
        cs->used.rendered = held;
        GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberGenericAnim");
        if (under && JS_IsFunction(ctx, fn)) {
            GCValue args[7] = { dom_js(ctx, cs->el), JS_NewString(ctx, n), JS_NewString(ctx, under), JS_UNDEFINED, JS_TRUE, s ? JS_NewString(ctx, s) : JS_NULL, JS_NULL };
            g_in_hook++;
            GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 7, args);
            g_in_hook--;
            if (JS_IsException(got)) JS_GetException(ctx);
            else if (JS_IsString(got)) {
                const char *t = JS_ToCString(ctx, got);
                if (t) { free(r); r = strdup(t); comp_used = true; }
            }
        }
        free(under);
    }
    /* (one mixed in oklab: script writes it out, over the value under it) */
    if (!g_comp_base && !comp_used && ap >= 0 && anim_value(cs->el, cs->pseudo, ap, (double)anim_time_ms(), &av) &&
        !(color_prop && av.ok == 2 && !g_in_hook && !g_in_calc && !cs->pseudo && anim_has(cs->el, 0))) {
        char b[96];
        anim_val_css(ap, &av, b, sizeof b);
        /* (translate: its numbers on their own) */
        if (!strcmp(n, "translate")) {
            double tx = 0.0, ty = 0.0;
            if (sscanf(b, "matrix(1, 0, 0, 1, %lf, %lf)", &tx, &ty) == 2) {
                if (ty != 0.0) snprintf(b, sizeof b, "%.6gpx %.6gpx", tx, ty);
                else snprintf(b, sizeof b, "%.6gpx", tx);
            }
        }
        free(r);
        r = strdup(b);
    }
    /* (one the engine doesn't animate itself: over what it comes to, in script) */
    #define in_hook g_in_hook
    bool generic = ap < 0 && !in_hook && !g_comp_base && !g_in_calc && !cs->pseudo && strncmp(n, "animation", 9) && strncmp(n, "transition", 10);
    /* (one the engine animates, with nothing of its own on it: keyframes it can't read) */
    bool keyframes_only = false;
    if (!generic && (sized_prop || color_prop) && !in_hook && !g_in_calc && !cs->pseudo && anim_has(cs->el, 0) &&
        (!anim_value(cs->el, cs->pseudo, ap, (double)anim_time_ms(), &av) || (color_prop && av.ok == 2))) {
        generic = true;
        keyframes_only = true;
    }
    char *before_spec = NULL;
    char *now_spec = (sized_prop || color_prop || box_prop) && s ? strdup(s_inh ? s_inh : s) : NULL;
    char *before = generic && !keyframes_only ? before_swap(cs->el, p, r, now_spec, &before_spec) : NULL;
    /* (a size read now may be what a later change transitions from) */
    if (!generic && (sized_prop || color_prop || box_prop) && !in_hook && !g_in_calc && !g_comp_base && !cs->pseudo) {
        char *old_spec = NULL;
        free(before_swap(cs->el, p, r, now_spec, &old_spec));
        free(old_spec);
    }
    /* (a calc() of one value: that value, as transitions compare it) */
    if (r && !strncmp(r, "calc(", 5)) {
        char *e = NULL;
        strtod(r + 5, &e);
        if (e && e != r + 5) {
            const char *u = e;
            while (isalpha((unsigned char)*u) || *u == '%') u++;
            if (*u == ')' && !u[1]) {
                size_t l = (size_t)(u - (r + 5));
                memmove(r, r + 5, l);
                r[l] = 0;
            }
        }
    }
    /* (a size with a transition declared, the layout's record of it not caught up: by its computed style) */
    bool tr_decl_ = generic && sized_prop && !anim_has(cs->el, 0) && !layout_query_has_anim_spec(cs->el) && cs->styled &&
                    strcmp(computed_of(ctx, cs, "transition-property"), "none") && strcmp(computed_of(ctx, cs, "transition-duration"), "0s");
    if (generic && (anim_has(cs->el, 0) || layout_query_has_anim_spec(cs->el) || tr_decl_)) {
        GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberGenericAnim");
        if (JS_IsFunction(ctx, fn)) {
            GCValue args[7] = { dom_js(ctx, cs->el), JS_NewString(ctx, n), JS_NewString(ctx, r ? r : ""),
                                before ? JS_NewString(ctx, before) : JS_UNDEFINED, JS_NewBool(ctx, keyframes_only),
                                now_spec ? JS_NewString(ctx, now_spec) : JS_NULL,
                                before_spec ? JS_NewString(ctx, before_spec) : JS_NULL };
            in_hook++;
            GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 7, args);
            in_hook--;
            if (JS_IsException(got)) JS_GetException(ctx);
            else if (JS_IsString(got)) {
                const char *t = JS_ToCString(ctx, got);
                if (t) {
                    if (!keyframes_only && (sized_prop || box_prop)) before_hold(cs->el, p, !r || strcmp(r, t));
                    free(r);
                    r = strdup(t);
                }
            }
        }
    }
    /* (a marker's @keyframes, of what the engine doesn't run on it: in script) */
    if (r && cs->pseudo == 5 && !in_hook && !g_in_calc && anim_has(cs->el, 5) && (ap < 0 || !anim_value(cs->el, 5, ap, (double)anim_time_ms(), &av))) {
        GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberPseudoCssAnim");
        if (JS_IsFunction(ctx, fn)) {
            GCValue a4[4] = { dom_js(ctx, cs->el), JS_NewInt32(ctx, 5), JS_NewString(ctx, n), JS_NewString(ctx, r) };
            in_hook++;
            GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 4, a4);
            in_hook--;
            if (JS_IsException(got)) JS_GetException(ctx);
            else if (JS_IsString(got)) {
                const char *t = JS_ToCString(ctx, got);
                if (t) { free(r); r = strdup(t); }
            }
        }
    }
    /* (an animated origin too) */
    if (!in_hook) r = origin_px(cs, n, r);
    /* (an image an animation stepped to: its gradients as computed) */
    if (r && !in_hook && strstr(r, "gradient(") && (!strcmp(n, "background-image") || !strcmp(n, "list-style-image") || !strcmp(n, "mask-image") ||
                                                     !strcmp(n, "border-image-source") || !strcmp(n, "mask-border-source"))) {
        CssComputeEnv ev;
        env_of(ctx, cs, p, r, &ev);
        char *cv = css_prop_compute(p, r, &ev);
        if (cv) { free(r); r = cv; }
        char *gc = css_gradient_computed(r);
        if (gc) { free(r); r = gc; }
    }
    /* (an animated margin that came to auto: what layout made of it) */
    if (r && !in_hook && cs->used.rendered && !cs->pseudo && !strcmp(r, "auto") && !strncmp(n, "margin-", 7)) {
        static const char *const ms[] = { "margin-top", "margin-right", "margin-bottom", "margin-left" };
        for (int k = 0; k < 4; k++) if (!strcmp(n, ms[k])) { free(r); r = px(cs->used.margin[k]); break; }
    }
    /* (an animated margin or padding with a percentage: in px, of what the parent's content box is) */
    if (r && !in_hook && cs->used.rendered && !cs->pseudo && strchr(r, '%') && (!strncmp(n, "margin-", 7) || !strncmp(n, "padding-", 8))) {
        ComputedStyle *par = parent_of(ctx, cs);
        if (par) {
            refresh(ctx, par);
            double base = par->used.rendered ? par->used.content_width : 0.0, a = 0.0, b = 0.0, v = 0.0;
            char op = 0;
            bool ok = false;
            if (sscanf(r, "calc(%lf%% %c %lfpx)", &a, &op, &b) == 3 && (op == '+' || op == '-')) { v = a * base / 100.0 + (op == '-' ? -b : b); ok = true; }
            else if (sscanf(r, "calc(%lfpx %c %lf%%)", &b, &op, &a) == 3 && (op == '+' || op == '-')) { v = b + (op == '-' ? -a : a) * base / 100.0; ok = true; }
            else { char *e = NULL; a = strtod(r, &e); if (e && e != r && e[0] == '%' && !e[1]) { v = a * base / 100.0; ok = true; } }
            if (ok && par->used.rendered) { free(r); r = px(v); }
        }
    }
    /* (an inset a script-run animation left at a percentage: in px, of the containing block) */
    if (r && generic && strchr(r, '%') && !cs->pseudo && !in_hook) {
        int side = !strcmp(n, "top") ? 0 : !strcmp(n, "right") ? 1 : !strcmp(n, "bottom") ? 2 : !strcmp(n, "left") ? 3 : -1;
        double base = 0.0, a = 0.0, b = 0.0, v = 0.0;
        char op = 0;
        bool ok = false;
        if (side >= 0) layout_query_flush(ctx);
        if (side >= 0 && layout_query_used_inset(cs->el, side + 4, false, false, &base)) {
            if (sscanf(r, "calc(%lf%% %c %lfpx)", &a, &op, &b) == 3 && (op == '+' || op == '-')) { v = a * base / 100.0 + (op == '-' ? -b : b); ok = true; }
            else if (sscanf(r, "calc(%lfpx %c %lf%%)", &b, &op, &a) == 3 && (op == '+' || op == '-')) { v = b + (op == '-' ? -a : a) * base / 100.0; ok = true; }
            else { char *e = NULL; a = strtod(r, &e); if (e && e != r && e[0] == '%' && !e[1]) { v = a * base / 100.0; ok = true; } }
        }
        if (ok) { free(r); r = px(v); }
    }
    /* (an inset an animation left at auto: what it comes to on the box, as unanimated) */
    if (r && !strcmp(r, "auto") && cs->used.rendered && !cs->pseudo && !in_hook) {
        int side = !strcmp(n, "top") ? 0 : !strcmp(n, "right") ? 1 : !strcmp(n, "bottom") ? 2 : !strcmp(n, "left") ? 3 : -1;
        double v = 0.0;
        if (side >= 0 && layout_query_used_inset(cs->el, side, true, true, &v)) { free(r); r = px(v); }
    }
    free(before);
    free(before_spec);
    free(now_spec);
    /* (an opacity comes to a number from 0 to 1, however it was reached) */
    if (r && strstr(n, "opacity") && !g_in_calc) {
        const char *q = r;
        bool pct = strchr(q, '%') != NULL;
        if (!strncmp(q, "calc(", 5)) q += 5;
        char *e = NULL;
        double v = strtod(q, &e);
        if (e != q) {
            if (pct) v /= 100.0;
            v = v < 0 ? 0 : v > 1 ? 1 : v;
            char b[48];
            snprintf(b, sizeof b, "%.6g", v);
            free(r);
            r = strdup(b);
        }
    }
    /* (read from script's own interpolating, it stays a list) */
    if (is_transform && !in_hook && !g_in_calc && r && strcmp(r, "none")) {
        double w = cs->used.rendered ? cs->used.content_width + cs->used.padding[1] + cs->used.padding[3] + cs->used.border[1] + cs->used.border[3] : 0.0;
        double h = cs->used.rendered ? cs->used.content_height + cs->used.padding[0] + cs->used.padding[2] + cs->used.border[0] + cs->used.border[2] : 0.0;
        char *mx = transform_matrix(r, w, h);
        if (mx) { free(r); r = mx; }
    }
    #undef in_hook
    /* (light-dark() of images: the one the used color scheme picks) */
    if (r && strstr(r, "light-dark(") && (!strcmp(n, "background-image") || !strcmp(n, "list-style-image") ||
                                          !strcmp(n, "border-image-source") || !strcmp(n, "mask-image") || !strcmp(n, "content"))) {
        const char *scheme = computed_of(ctx, cs, "color-scheme");
        bool dark = scheme && strstr(scheme, "dark") && !strstr(scheme, "light");
        for (int round = 0; round < 4 && strstr(r, "light-dark("); round++) do {
            static const char clear[] = "image(rgba(0, 0, 0, 0))";
            size_t cap = strlen(r) * 2 + sizeof clear, o = 0;
            char *out = (char *)malloc(cap);
            if (!out) break;
            for (const char *p = r; *p; ) {
                if (strncmp(p, "light-dark(", 11) || (p > r && (isalnum((unsigned char)p[-1]) || p[-1] == '-'))) { out[o++] = *p++; continue; }
                const char *a = p + 11, *comma = NULL, *e = a;
                int d = 1;
                for (; *e && d; e++) {
                    if (*e == '(') d++;
                    else if (*e == ')') { if (--d == 0) break; }
                    else if (*e == ',' && d == 1 && !comma) comma = e;
                }
                if (!comma || !*e) { out[o++] = *p++; continue; }
                const char *x = dark ? comma + 1 : a, *y = dark ? e : comma;
                while (x < y && isspace((unsigned char)*x)) x++;
                while (y > x && isspace((unsigned char)y[-1])) y--;
                /* (none, picked: an image of nothing) */
                if (y - x == 4 && !strncmp(x, "none", 4)) { memcpy(out + o, clear, sizeof clear - 1); o += sizeof clear - 1; }
                else { memcpy(out + o, x, (size_t)(y - x)); o += (size_t)(y - x); }
                p = e + 1;
            }
            out[o] = 0;
            free(r);
            r = out;
        } while (0);
    }
    /* (gradients: what goes without saying, unsaid) */
    if (r && strstr(r, "gradient(") && (!strcmp(n, "background-image") || !strcmp(n, "list-style-image") || !strcmp(n, "border-image-source"))) {
        char *gc = css_gradient_computed(r);
        if (gc) { free(r); r = gc; }
    }
    /* (a shape in its computed form, an animated one too) */
    if (r && strchr(r, '(') && (!strcmp(n, "clip-path") || !strcmp(n, "shape-outside") || (!strcmp(n, "offset-path") && !strstr(r, "ray(")))) {
        /* (animations work from the commands as written) */
        g_css_shape_path_normal = !g_in_hook;
        char *sc = css_shape_computed(n, r);
        g_css_shape_path_normal = false;
        if (sc) { free(r); r = sc; }
    }
    return r;
}

/* A length as computed on an element, without touching its style or laying out. */
/* __cyberHasAnimSpec(el): as of the last layout, it declares a transition or animation. */
GCValue js_has_anim_spec(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)ctx; (void)this_val;
    NodeId id = argc > 0 && JS_IsObject(argv[0]) ? dom_node_of(argv[0]) : DOM_NULL;
    return JS_NewBool(ctx, id && layout_query_has_anim_spec(id));
}

/* __cyberComputedValue(el, prop): a value as computed, before any layout has
 * its say (percentages stay percentages). */
GCValue js_computed_unresolved(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    NodeId id = argc > 1 && JS_IsObject(argv[0]) ? dom_node_of(argv[0]) : DOM_NULL;
    if (!id || dom_kind(id) != DOM_K_ELEMENT) return JS_NULL;
    const char *prop = JS_ToCString(ctx, argv[1]);
    if (!prop) return JS_EXCEPTION;
    ComputedStyle *cs = computed_style_new(id);
    GCValue out = JS_NULL;
    if (cs) {
        refresh(ctx, cs);
        /* (a fourth: the resolved value, as it is with no animation on it) */
        bool base = argc > 3 && JS_ToBool(ctx, argv[3]);
        if (!base) cs->used.rendered = false;
        /* (a third argument: Typed OM's computed value, not the resolved one) */
        g_cs_typed = argc > 2 && JS_ToBool(ctx, argv[2]);
        if (base) g_comp_base++;
        char *v = computed_style_value(ctx, cs, prop, strlen(prop));
        if (base) g_comp_base--;
        g_cs_typed = false;
        if (v) { out = JS_NewString(ctx, v); free(v); }
        computed_style_free(cs);
    }
    return out;
}

/* __cyberComputedText(el, props): "p:v;p:v" of the element's values for each
 * property in props (an array), as getComputedStyle(el).getPropertyValue(p)
 * gives them, empty ones left out: a view transition's snapshot reads ~300
 * properties of each of hundreds of elements, one call each before. */
GCValue js_computed_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    NodeId id = argc > 1 && JS_IsObject(argv[0]) ? dom_node_of(argv[0]) : DOM_NULL;
    if (!id || dom_kind(id) != DOM_K_ELEMENT || !JS_IsObject(argv[1])) return JS_NULL;
    int64_t n = 0;
    GCValue lv = JS_GetPropertyStr(ctx, argv[1], "length");
    JS_ToInt64(ctx, &n, lv);
    ComputedStyle *cs = computed_style_new(id);
    if (!cs) return JS_NULL;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) { computed_style_free(cs); return JS_NULL; }
    buf[0] = 0;
    for (int64_t i = 0; i < n; i++) {
        GCValue pv = JS_GetPropertyUint32(ctx, argv[1], (uint32_t)i);
        size_t pl = 0;
        const char *p = JS_ToCStringLen(ctx, &pl, pv);
        if (!p) continue;
        char *v = computed_style_value(ctx, cs, p, pl);
        if (v && v[0]) {
            size_t need = pl + strlen(v) + 3;
            if (len + need >= cap) {
                while (len + need >= cap) cap *= 2;
                char *g = realloc(buf, cap);
                if (!g) { free(v); break; }
                buf = g;
            }
            if (len) buf[len++] = ';';
            memcpy(buf + len, p, pl); len += pl;
            buf[len++] = ':';
            size_t vl = strlen(v);
            memcpy(buf + len, v, vl); len += vl;
            buf[len] = 0;
        }
        free(v);
    }
    computed_style_free(cs);
    GCValue out = JS_NewStringLen(ctx, buf, len);
    free(buf);
    return out;
}

GCValue js_compute_length(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    NodeId id = argc > 1 ? dom_node_of(argv[0]) : 0;
    const char *v = argc > 1 ? JS_ToCString(ctx, argv[1]) : NULL;
    const char *as = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : "width";
    GCValue out = JS_NULL;
    if (id && v) {
        ComputedStyle *t = computed_style_new(id);
        refresh(ctx, t);
        const CssPropDef *p = css_prop_find(as, strlen(as));
        char *c = t->styled && p ? compute_value(ctx, t, p, v) : NULL;
        if (c) { out = JS_NewString(ctx, c); free(c); }
        computed_style_free(t);
    }
    return out;
}

/* One value of a registered property's <type>, as the property that takes that
 * type computes it. */
static char *registered_item(JSContextHandle ctx, ComputedStyle *cs, const char *type, const char *v) {
    const char *as = !strcmp(type, "length") ? "width" : !strcmp(type, "length-percentage") ? "width"
                   : !strcmp(type, "color") ? "background-color" : !strcmp(type, "transform-function") ? "transform"
                   : !strcmp(type, "transform-list") ? "transform" : !strcmp(type, "time") ? "transition-duration"
                   : !strcmp(type, "angle") ? "rotate"
                   : !strcmp(type, "percentage") && strchr(v, '(') ? "width"
                   : !strcmp(type, "url") ? "background-image" : NULL;
    if (!strcmp(type, "integer") || !strcmp(type, "number")) {
        const char *b = v;
        while (*b && isspace((unsigned char)*b)) b++;
        if (strncasecmp(b, "calc(", 5)) return strdup(v);
        double d;
        if (!css_calc_number(v, &d)) {
            /* (with units in its math: under this element's) */
            const CssPropDef *fg = css_prop_find("flex-grow", 9);
            CssComputeEnv ne;
            if (fg) env_of(ctx, cs, fg, v, &ne);
            char *nr = fg ? css_prop_compute(fg, v, &ne) : NULL;
            char *ne2 = NULL;
            d = nr ? strtod(nr, &ne2) : 0;
            bool got = nr && ne2 != nr && !*ne2;
            free(nr);
            if (!got) return strdup(v);
        }
        char tmp[64];
        if (!strcmp(type, "integer")) snprintf(tmp, sizeof tmp, "%lld", (long long)floor(d + 0.5));
        else snprintf(tmp, sizeof tmp, "%.6g", d);
        return strdup(tmp);
    }
    /* (a resolution in dppx) */
    if (!strcmp(type, "resolution")) {
        char *e = NULL;
        double d = strtod(v, &e);
        if (e && e != v) {
            double k = !strcasecmp(e, "dpi") ? 1.0 / 96 : !strcasecmp(e, "dpcm") ? 2.54 / 96 : (!strcasecmp(e, "dppx") || !strcasecmp(e, "x")) ? 1 : 0;
            if (k) { char tmp[64]; snprintf(tmp, sizeof tmp, "%.6gdppx", d * k); return strdup(tmp); }
        }
        return strdup(v);
    }
    /* (a string in double quotes) */
    if (!strcmp(type, "string")) {
        const char *s = v;
        while (isspace((unsigned char)*s)) s++;
        size_t n = strlen(s);
        while (n && isspace((unsigned char)s[n - 1])) n--;
        if (n >= 2 && s[0] == '\'' && s[n - 1] == '\'') {
            char *o = malloc(n * 2 + 3);
            size_t k = 0;
            o[k++] = '"';
            for (size_t i = 1; i + 1 < n; i++) {
                if (s[i] == '\\' && i + 2 < n) { o[k++] = s[i++]; o[k++] = s[i]; continue; }
                if (s[i] == '"') o[k++] = '\\';
                o[k++] = s[i];
            }
            o[k++] = '"';
            o[k] = 0;
            return o;
        }
        return strdup(v);
    }
    if (!as) return strdup(v);
    const CssPropDef *p = css_prop_find(as, strlen(as));
    if (!p) return strdup(v);
    char *c = compute_value(ctx, cs, p, v);
    if (!c) return strdup(v);
    /* (a percentage: the one it comes to, not a calc() of it) */
    if (!strcmp(type, "percentage") && !strncmp(c, "calc(", 5)) {
        char *e = NULL;
        double d = strtod(c + 5, &e);
        if (e && e != c + 5 && e[0] == '%' && e[1] == ')' && !e[2]) { char tmp[64]; snprintf(tmp, sizeof tmp, "%.6g%%", d); free(c); c = strdup(tmp); }
    }
    /* (a function's name as written in the specs: the property's value has it folded) */
    if (!strcmp(as, "transform")) {
        static const char *const names[] = { "translateX", "translateY", "translateZ", "translate3d", "scaleX", "scaleY",
            "scaleZ", "scale3d", "rotateX", "rotateY", "rotateZ", "rotate3d", "skewX", "skewY", "matrix3d" };
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            size_t n = strlen(names[i]);
            for (char *q = c; *q; q++) if (!strncasecmp(q, names[i], n)) memcpy(q, names[i], n);
        }
    }
    return c;
}

/* A registered custom property's value as computed: each of its values by type. */
static char *registered_computed(JSContextHandle ctx, ComputedStyle *cs, int reg, const char *v) {
    const char *syntax = css_reg_syntax(reg);
    char type[64], mult = 0;
    if (!v[0] || !css_syntax_component(syntax, v, type, sizeof type, &mult)) return NULL;
    refresh(ctx, cs);
    if (!mult) return registered_item(ctx, cs, type, v);
    /* (the list, each item computed; ", " or " " between) */
    size_t cap = strlen(v) * 4 + 64, used = 0;
    char *out = calloc(1, cap);
    const char *s = v;
    for (;;) {
        while (*s && (isspace((unsigned char)*s) || (mult == '#' && *s == ','))) s++;
        if (!*s) break;
        const char *e = s;
        int depth = 0;
        for (; *e; e++) {
            if (*e == '(') depth++;
            else if (*e == ')') depth--;
            else if (!depth && (mult == '#' ? *e == ',' : isspace((unsigned char)*e))) break;
        }
        char *item = strndup(s, (size_t)(e - s));
        size_t il = strlen(item);
        while (il && isspace((unsigned char)item[il - 1])) item[--il] = 0;
        char *c = registered_item(ctx, cs, type, item);
        used += (size_t)snprintf(out + used, used < cap ? cap - used : 0, "%s%s", used ? (mult == '#' ? ", " : " ") : "", c ? c : item);
        free(c);
        free(item);
        s = e;
    }
    return out;
}

char *computed_style_value(JSContextHandle ctx, ComputedStyle *cs, const char *prop, size_t len) {
    if (css_prop_is_custom(prop, len)) {
        /* straight from the layout's map (no snapshot: elements carry
         * hundreds of custom properties) */
        GCValue el = dom_js(ctx, cs->el);
        char *name = strndup(prop, len);
        char *v = JS_IsObject(el) ? layout_query_custom(ctx, el, name) : NULL;
        free(name);
        if (!v) v = strdup("");   /* (none: what a transition from or to it starts with) */
        /* (the computed value: without leading and trailing white space) */
        char *b = v;
        while (*b && isspace((unsigned char)*b)) b++;
        size_t n = strlen(b);
        while (n && isspace((unsigned char)b[n - 1])) n--;
        char *r = strndup(b, n);
        free(v);
        name = strndup(prop, len);
        int reg = css_reg_count() ? css_reg_find(name) : -1;
        free(name);
        if (reg >= 0 && r[0]) {
            char *c = registered_computed(ctx, cs, reg, r);
            if (c) { free(r); r = c; }
        }
        /* (an unregistered one's random(): drawn for its own name, read here) */
        if (reg < 0 && strstr(r, "random(")) {
            extern char *layout_query_custom_resolve(JSContextHandle ctx, GCValue element, const char *name, const char *value);
            char nm_[128] = "";
            if (len < sizeof nm_) { memcpy(nm_, prop, len); nm_[len] = 0; }
            char *rr = nm_[0] ? layout_query_custom_resolve(ctx, el, nm_, r) : NULL;
            if (rr) { free(r); r = rr; }
        }
        /* (a registered one under a transition: the transition's value) */
        if (!g_in_hook && (reg >= 0 || anim_any() || layout_query_has_anim_spec(cs->el))) {
            /* (the element's own computed values, ready to be read) */
            refresh(ctx, cs);
            const char *tp = cs->styled && cs->spec && cs->comp ? computed_of(ctx, cs, "transition-property") : NULL;
            char pn[128] = "";
            if (len < sizeof pn) { memcpy(pn, prop, len); pn[len] = 0; }
            bool covered = tp && (strstr(tp, "all") || (pn[0] && strstr(tp, pn)));
            /* (an unregistered one: only as a discrete flip, allowed) */
            if (covered && reg < 0) { const char *tb_ = computed_of(ctx, cs, "transition-behavior"); covered = tb_ && strstr(tb_, "allow-discrete"); }
            if (covered) {
                GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberCustomTransition");
                if (JS_IsFunction(ctx, fn)) {
                    g_in_hook = true;
                    GCValue a[3] = { el, JS_NewStringLen(ctx, prop, len), JS_NewString(ctx, r) };
                    GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 3, a);
                    g_in_hook = false;
                    const char *t = JS_IsString(got) ? JS_ToCString(ctx, got) : NULL;
                    if (t) { free(r); r = strdup(t); }
                }
            }
        }
        /* (under an animation from @keyframes) */
        if (anim_has(cs->el, 0) && !g_in_hook) {
            GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberCustomCssAnim");
            if (JS_IsFunction(ctx, fn)) {
                g_in_hook = true;
                GCValue a[3] = { el, JS_NewStringLen(ctx, prop, len), JS_NewString(ctx, r) };
                GCValue got = JS_Call(ctx, fn, JS_UNDEFINED, 3, a);
                g_in_hook = false;
                const char *t = JS_IsString(got) ? JS_ToCString(ctx, got) : NULL;
                if (t) { free(r); r = strdup(t); }
            }
        }
        return r;
    }
    /* (display or visibility of an element's own box, from a layout current for its own style: a change elsewhere
     * lays nothing out.  YouTube's annotations ask goog.style.getSize, getComputedStyle(el).display first, for each
     * card at each switch.  Not under a transition or animation, nor a pseudo element.  CYBER_CS_DISPLAY_FAST=0: off) */
    {
        static int fd_env = -1;
        if (fd_env < 0) { const char *e_ = getenv("CYBER_CS_DISPLAY_FAST"); fd_env = !(e_ && e_[0] == '0'); }
        int which = len == 7 && !memcmp(prop, "display", 7) ? 0 : len == 10 && !memcmp(prop, "visibility", 10) ? 1 :
                    len == 17 && !memcmp(prop, "image-orientation", 17) ? 4 : -1;
        if (fd_env && which >= 0 && !cs->pseudo && !(anim_any() && (anim_has(cs->el, 0) || layout_query_has_anim_spec(cs->el)))) {
            extern bool layout_query_text_names(JSContextHandle ctx, NodeId id, const char *out[5]);
            const char *nm[5];
            if (layout_query_text_names(ctx, cs->el, nm)) {
                static int vf_env = -1;
                if (vf_env < 0) vf_env = getenv("CYBER_CS_DISPLAY_VERIFY") ? 1 : 0;
                if (!vf_env) return strdup(nm[which]);
                refresh(ctx, cs);
                const char *pn_ = which == 4 ? "image-orientation" : which ? "visibility" : "display";
                const char *slow = cs->styled && cs->spec ? computed_of(ctx, cs, pn_) : NULL;
                if (!slow || strcmp(slow, nm[which]))
                    fprintf(stderr, "[cs-display-verify] <%s.%.40s> %s: fast %s, slow %s\n", dom_tag_name(cs->el),
                            dom_get_attr_str(cs->el, "class") ? dom_get_attr_str(cs->el, "class") : "", pn_, nm[which], slow ? slow : "(none)");
                return strdup(slow ? slow : nm[which]);
            }
        }
    }
    refresh(ctx, cs);
    if (!cs->styled || !cs->spec) return strdup("");
    const CssPropDef *p = css_prop_find(prop, len);
    if (!p) return strdup("");
    if (p->longhands) {
        const char **names;
        int n = css_prop_longhands(p, &names);
        const char **vals = calloc((size_t)(n ? n : 1), sizeof(char *));
        /* (a copy: reading the next may style again, under an animation) */
        for (int i = 0; i < n; i++) {
            const char *v = computed_of(ctx, cs, names[i]);
            vals[i] = v ? strdup(v) : NULL;
        }
        /* (a text decoration's color that is the color: as it was, currentcolor) */
        if (!strcmp(p->name, "text-decoration")) {
            const char *col = computed_of(ctx, cs, "color");
            for (int i = 0; i < n; i++)
                if (!strcmp(names[i], "text-decoration-color") && vals[i] && col && !strcmp(vals[i], col)) {
                    free((char *)vals[i]);
                    vals[i] = strdup("currentcolor");
                }
        }
        char *s = css_prop_shorthand_serialize(p, vals);
        for (int i = 0; i < n; i++) free((char *)vals[i]);
        free(vals);
        return s ? s : strdup("");
    }
    return strdup(computed_of(ctx, cs, p->name));
}

/* The longhands, in order: the declarations of a computed style. */
static const CssPropDef **g_longhands;
static int g_nlonghands;

static void longhands_init(void) {
    if (g_longhands) return;
    g_longhands = calloc((size_t)css_prop_count(), sizeof(*g_longhands));
    for (int i = 0; i < css_prop_count(); i++)
        if (!css_prop_at(i)->longhands && strcmp(css_prop_at(i)->name, "all")) g_longhands[g_nlonghands++] = css_prop_at(i);
}

int computed_style_length(ComputedStyle *cs) {
    /* (nothing to compute outside the document) */
    if (!cs->pseudo && !dom_is_connected(cs->el)) return 0;
    longhands_init();
    return g_nlonghands;
}

const char *computed_style_item(ComputedStyle *cs, int i) {
    if (!cs->pseudo && !dom_is_connected(cs->el)) return NULL;
    longhands_init();
    return i >= 0 && i < g_nlonghands ? g_longhands[i]->name : NULL;
}

/* Whether el's computed display is none, memoized per element while the DOM,
 * the animation time and the query layout stay the same (the parent cache's
 * rule): the SVG geometry helpers in platform_api.js and svg_dom.js ask it of
 * an element and each of its ancestors, thousands of times on github.com,
 * where a getComputedStyle each cascaded every property. */
bool computed_display_none(JSContextHandle ctx, NodeId el) {
    enum { DN_N = 4096 };
    static struct { NodeId el; uint64_t stamp, lay_gen; double anim_t; bool none; } memo[DN_N];
    extern uint64_t g_lq_layouts;
    uint32_t h = (((uint32_t)el * 2654435761u) >> 20) & (DN_N - 1);
    double now = (double)anim_time_ms();
    if (memo[h].el == el && memo[h].stamp == dom_change_stamp() && memo[h].anim_t == now && memo[h].lay_gen == g_lq_layouts)
        return memo[h].none;
    ComputedStyle *cs = computed_style_new(el);
    if (!cs) return false;
    refresh(ctx, cs);
    const char *d = cs->styled ? computed_of(ctx, cs, "display") : NULL;
    bool none = d && !strcmp(d, "none");
    computed_style_free(cs);
    memo[h].el = el;
    memo[h].stamp = dom_change_stamp();
    memo[h].anim_t = now;
    memo[h].lay_gen = g_lq_layouts;
    memo[h].none = none;
    return none;
}
