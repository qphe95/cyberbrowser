/*
 * css_style_decl.c - CSSStyleDeclaration (CSSOM 6.7) for element.style:
 * an ordered list of declarations (property, value, !important), read and
 * written through the property table (css_props.h).
 *
 *   - setProperty / the IDL attributes check a value against its property's
 *     grammar and keep its canonical serialization; a shorthand sets its
 *     longhands, and reads back from them;
 *   - cssText serializes the block, shorthands where all their longhands
 *     are there ("serialize a CSS declaration block");
 *   - every change is written back to the owner element's style attribute
 *     (CSSOM "update style attribute"), which the layout mirror reads, and
 *     marks it for layout.
 *
 * The IDL attributes (camelCase, dashed, webkitCased, cssFloat) are magic
 * accessors on CSSStyleDeclaration.prototype, one entry list for all realms.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_internal.h"
#include "css_parser.h"
#include "cyber_env.h"
#include "dom_store.h"
#include "dom_wrap.h"
#include "html_dom.h"
#include "css_props.h"
#include "dom_js.h"
#include "layout_api.h"
#include "css_style_decl.h"
#include "computed_style.h"

typedef struct StyleDecl {
    const CssPropDef *prop;     /* NULL for a custom property */
    char *name;                 /* custom property name (--x) */
    char *value;
    bool important;
    /* (a shorthand given with var(): its longhands wait, and this is its text) */
    char *sh;
    const CssPropDef *sh_of;
} StyleDecl;

typedef struct StyleBlock {
    StyleDecl *d;
    int n, cap;
    NodeId owner;
    bool syncing;               /* applying the style attribute: no write-back */
    ComputedStyle *cs;          /* getComputedStyle's (read-only): its values */
    bool readonly;              /* (read-only with no values) */
} StyleBlock;

/* The GC cell the object's opaque handle points at. */
typedef struct StyleCell { StyleBlock *b; } StyleCell;

/* The realm a computed style's reads lay out in (set by each JS entry). */
static JSContextHandle g_ctx_for_get;

JSClassID js_css_style_decl_class_id;

static StyleBlock *block_of(JSContextHandle ctx, GCValue obj) {
    GCHandle h = JS_GetOpaqueHandle2(ctx, obj, js_css_style_decl_class_id);
    if (h == GC_HANDLE_NULL) return NULL;
    StyleCell *c = (StyleCell *)gc_deref(h);
    return c ? c->b : NULL;
}

static void block_clear(StyleBlock *b) {
    for (int i = 0; i < b->n; i++) { free(b->d[i].name); free(b->d[i].value); free(b->d[i].sh); }
    b->n = 0;
}

static void css_style_decl_finalizer(JSRuntimeHandle rt, GCValue val) {
    (void)rt;
    GCHandle h = JS_GetOpaqueHandle(val, js_css_style_decl_class_id);
    if (h == GC_HANDLE_NULL) return;
    StyleCell *c = (StyleCell *)gc_deref(h);
    if (!c || !c->b) return;
    block_clear(c->b);
    computed_style_free(c->b->cs);
    free(c->b->d);
    free(c->b);
    c->b = NULL;
}

static void css_style_decl_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle h = JS_GetOpaqueHandle(val, js_css_style_decl_class_id);
    if (h != GC_HANDLE_NULL) mark_func(rt, h);
}

/* style[i]: the property names in order (tagged integer atoms only, so that
 * style.width doesn't look at its own name). */
#define STYLE_ATOM_INT (1u << 31)
static int style_decl_count(StyleBlock *b) { return b->cs ? computed_style_length(b->cs) : b->n; }

static int css_style_decl_get_own(JSContextHandle ctx, JSPropertyDescriptor *desc, GCValue obj, JSAtom prop) {
    if (!(prop & STYLE_ATOM_INT)) return 0;
    uint32_t i = prop & ~STYLE_ATOM_INT;
    StyleBlock *b = block_of(ctx, obj);
    if (!b || i >= (uint32_t)style_decl_count(b)) return 0;
    if (desc) {
        const char *nm = b->cs ? computed_style_item(b->cs, (int)i) : b->d[i].prop ? b->d[i].prop->name : b->d[i].name;
        desc->flags = JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE;
        desc->value = JS_NewString(ctx, nm ? nm : "");
        desc->getter = JS_UNDEFINED;
        desc->setter = JS_UNDEFINED;
    }
    return 1;
}

static int css_style_decl_get_names(JSContextHandle ctx, JSPropertyEnum **ptab, uint32_t *plen, GCValue obj) {
    StyleBlock *b = block_of(ctx, obj);
    int count = b ? style_decl_count(b) : 0;
    GCHandle h = gc_allocz(sizeof(JSPropertyEnum) * (size_t)(count + 1), JS_GC_OBJ_TYPE_DATA);
    JSPropertyEnum *tab = h != GC_HANDLE_NULL ? (JSPropertyEnum *)gc_deref(h) : NULL;
    if (!tab) return -1;
    for (int i = 0; i < count; i++) tab[i].atom = JS_NewAtomUInt32(ctx, (uint32_t)i);
    *ptab = tab;
    *plen = (uint32_t)count;
    return 0;
}

static JSClassExoticMethods css_style_decl_exotic = {
    .get_own_property = css_style_decl_get_own,
    .get_own_property_names = css_style_decl_get_names,
};

JSClassDef js_css_style_decl_class_def = {
    .class_name = "CSSStyleDeclaration",
    .finalizer = css_style_decl_finalizer,
    .gc_mark = css_style_decl_mark,
    .exotic = &css_style_decl_exotic,
};

/* ---- the block ---- */

static StyleDecl *find_decl(StyleBlock *b, const CssPropDef *p, const char *custom) {
    for (int i = 0; i < b->n; i++) {
        if (p ? b->d[i].prop == p : (b->d[i].name && strcmp(b->d[i].name, custom) == 0)) return &b->d[i];
    }
    return NULL;
}

/* Set one longhand (or custom property): updated in place, else appended. */
static void put_decl(StyleBlock *b, const CssPropDef *p, const char *custom, const char *value, bool important) {
    StyleDecl *d = find_decl(b, p, custom);
    if (d) {
        free(d->value);
        d->value = strdup(value);
        d->important = important;
        free(d->sh);
        d->sh = NULL;
        d->sh_of = NULL;
        return;
    }
    if (b->n == b->cap) {
        int cap = b->cap ? b->cap * 2 : 8;
        StyleDecl *nd = realloc(b->d, (size_t)cap * sizeof(StyleDecl));
        if (!nd) return;
        b->d = nd;
        b->cap = cap;
    }
    d = &b->d[b->n++];
    d->prop = p;
    d->name = custom ? strdup(custom) : NULL;
    d->value = strdup(value);
    d->important = important;
    d->sh = NULL;
    d->sh_of = NULL;
}

static bool remove_decl(StyleBlock *b, const CssPropDef *p, const char *custom) {
    StyleDecl *d = find_decl(b, p, custom);
    if (!d) return false;
    int i = (int)(d - b->d);
    free(d->name);
    free(d->value);
    free(d->sh);
    memmove(&b->d[i], &b->d[i + 1], (size_t)(b->n - i - 1) * sizeof(StyleDecl));
    b->n--;
    return true;
}

static const CssPropDef *lookup(const char *name, size_t len) {
    return css_prop_find(name, len);
}

/* (all covers everything but the two that say how text runs, and custom properties) */
static bool all_covers(const CssPropDef *p)
{
    return p && strcmp(p->name, "direction") && strcmp(p->name, "unicode-bidi") && strcmp(p->name, "all");
}
static StyleDecl *all_decl(StyleBlock *b)
{
    static const CssPropDef *ap;
    if (!ap) ap = css_prop_find("all", 3);
    return ap ? find_decl(b, ap, NULL) : NULL;
}

/* The value of a shorthand from the block's longhands ("" when it has not
 * all of them, or they differ in importance); *important their priority. */
static char *shorthand_value(StyleBlock *b, const CssPropDef *p, bool *important) {
    const char **names;
    int n = css_prop_longhands(p, &names);
    const char *vals[64];
    int imp = -1;
    const char *waiting = NULL;
    for (int i = 0; i < n && i < 64; i++) {
        const CssPropDef *lp = css_prop_find(names[i], strlen(names[i]));
        StyleDecl *d = lp ? find_decl(b, lp, NULL) : NULL;
        if (!d && all_covers(lp)) d = all_decl(b);
        if (!d) return NULL;
        if (imp >= 0 && imp != d->important) return NULL;
        imp = d->important;
        vals[i] = d->value;
        if (i == 0 && d->sh_of == p) waiting = d->sh;
        else if (waiting && (d->sh_of != p || strcmp(waiting, d->sh))) waiting = NULL;
    }
    if (important) *important = imp == 1;
    if (waiting) return strdup(waiting);
    return css_prop_shorthand_serialize(p, vals);
}

/* CSSOM "serialize a CSS declaration block". */
static char *block_text(StyleBlock *b) {
    size_t cap = 64, len = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    out[0] = '\0';
    bool *done = calloc((size_t)(b->n ? b->n : 1), sizeof(bool));
#define APPEND(s) do { size_t l_ = strlen(s); \
        if (len + l_ + 1 > cap) { while (len + l_ + 1 > cap) cap *= 2; out = realloc(out, cap); } \
        memcpy(out + len, s, l_ + 1); len += l_; } while (0)
    for (int i = 0; i < b->n; i++) {
        if (done[i]) continue;
        StyleDecl *d = &b->d[i];
        const char *name = d->prop ? d->prop->name : d->name;
        const char *value = d->value;
        char *sh_value = NULL;
        bool important = d->important;
        if (d->prop) {
            /* the first shorthand (in preferred order: more longhands first,
             * then the table's) that has this longhand and whose longhands
             * are all here */
            const CssPropDef *const *shs;
            int nsh = css_prop_shorthands_of(d->prop, &shs);
            const CssPropDef *ord[32];
            int nord = 0, cnt[32];
            for (int k = 0; k < nsh && nord < 32; k++) {
                const char **nm_;
                int c = css_prop_longhands(shs[k], &nm_), at = nord;
                while (at > 0 && cnt[at - 1] < c) { ord[at] = ord[at - 1]; cnt[at] = cnt[at - 1]; at--; }
                ord[at] = shs[k]; cnt[at] = c; nord++;
            }
            for (int k = 0; k < nord && !sh_value; k++) {
                const CssPropDef *s = ord[k];
                /* (a corner's or a side's radii: never what the whole list is written as) */
                size_t snl = strlen(s->name);
                /* (nor a legacy shorthand) */
                if (!strncmp(s->name, "page-break-", 11)) continue;
                if ((snl > 7 && !strcmp(s->name + snl - 7, "-radius") && strcmp(s->name, "border-radius")) ||
                    (!strncmp(s->name, "corner", 6) && (snl < 6 || strcmp(s->name + snl - 6, "-shape")))) continue;
                const char **names;
                int n = css_prop_longhands(s, &names);
                bool all_undone = true;
                for (int j = 0; j < n && all_undone; j++) {
                    const CssPropDef *lp = css_prop_find(names[j], strlen(names[j]));
                    StyleDecl *ld = lp ? find_decl(b, lp, NULL) : NULL;
                    if (!ld || done[ld - b->d]) all_undone = false;
                }
                if (!all_undone) continue;
                bool imp = false;
                char *v = shorthand_value(b, s, &imp);
                if (!v) continue;
                sh_value = v;
                name = s->name;
                value = v;
                important = imp;
                for (int j = 0; j < n; j++) {
                    const CssPropDef *lp = css_prop_find(names[j], strlen(names[j]));
                    StyleDecl *ld = find_decl(b, lp, NULL);
                    if (ld) done[ld - b->d] = true;
                }
            }
        }
        done[i] = true;
        if (!value[0] && d->prop) continue;     /* (waiting for what's no longer here) */
        if (len) APPEND(" ");
        APPEND(name);
        APPEND(": ");
        APPEND(value);
        if (important) APPEND(" !important");
        APPEND(";");
        free(sh_value);
    }
#undef APPEND
    free(done);
    return out;
}

/* (a browser's tab, proc/tab_main.c: a change of transform and opacity alone on an element the tab's
 * compositor moves (an inline slot), given to it; true: no frame for it, the page's next takes it in) */
bool (*g_inline_slot_hook)(NodeId el, const char *old, const char *now);

/* After a change: the owner's style attribute and its layout. */
static void block_changed(JSContextHandle ctx, GCValue obj, StyleBlock *b) {
    if (b->syncing) return;
    /* a rule's declarations (CSSStyleRule.style): the callback cssom.js
     * gave __cyberStyleDecl marks its sheet changed */
    if (!b->owner && !b->cs) {
        GCValue cb = JS_GetPropertyStr(ctx, obj, "__onchange");
        if (JS_IsFunction(ctx, cb)) JS_Call(ctx, cb, JS_UNDEFINED, 0, NULL);
        else dom_request_relayout();
        return;
    }
    if (!b->owner || !dom_valid(b->owner)) return;
    char *text = block_text(b);
    bool hooked = false;
    if (text) {
        /* (it gains a transition) */
        const char *was_style = dom_get_attr_str(b->owner, "style");
        if (strstr(text, "transition") && !(was_style && strstr(was_style, "transition"))) layout_query_anim_seed(b->owner);
        char *old = was_style ? strdup(was_style) : NULL;
        bool changed = !old || strcmp(old, text) != 0;
        if (text[0] || was_style) dom_set_attr_str(b->owner, "style", text);
        /* (the CSSOM's: no policy stops it) */
        if (g_csp_style_blocked_n) dom_csp_style_block(b->owner, false);
        /* (the attribute changed: an observer hears of it, and a custom element that watches it) */
        if (changed && g_inline_slot_hook) hooked = g_inline_slot_hook(b->owner, old, text);
        if (changed && (text[0] || old)) {
            extern void dom_api_attribute_changed(JSContextHandle ctx, GCValue elem, const char *name, const char *old_val, const char *new_val);
            extern bool g_ce_observes_style;
            GCValue el = dom_js(ctx, b->owner);
            /* (only when some definition watches style: most pages' writes skip the lookup) */
            if (g_ce_observes_style) {
                const char *now = dom_get_attr_str(b->owner, "style");
                char *nowc = now ? strdup(now) : NULL;
                dom_api_attribute_changed(ctx, el, "style", old, nowc);
                free(nowc);
            }
            mo_notify_attribute(ctx, el, "style", old);
        }
        free(old);
        free(text);
    }
    dom_mark_dirty(b->owner, DOMF_DIRTY_ATTR);
    if (!hooked) dom_request_layout();   /* (the tab's compositor moved it: no frame; queries see the change by the dirty mark) */
}

/* setProperty's steps: false when nothing was set (unknown property,
 * invalid value or priority). */
static bool block_set(StyleBlock *b, const char *prop, size_t plen, const char *value, const char *priority) {
    bool important = false;
    /* (a scroll-driven timeline set from script: web_animations.js drives CSS animations from now on) */
    if (plen == 18 && !strncasecmp(prop, "animation-timeline", 18) && value && value[0] && strcasecmp(value, "auto")) { extern bool g_css_saw_timeline, g_tl_any; g_css_saw_timeline = true; g_tl_any = true; }
    if (priority && priority[0]) {
        if (strcasecmp(priority, "important") != 0) return false;
        important = true;
    }
    if (css_prop_is_custom(prop, plen)) {
        char *name = strndup(prop, plen);
        if (!value[0]) remove_decl(b, NULL, name);
        else {
            /* the value as written, without leading/trailing white space */
            const char *v = value;
            while (*v && isspace((unsigned char)*v)) v++;
            size_t vl = strlen(v);
            while (vl && isspace((unsigned char)v[vl - 1])) vl--;
            char *tv = strndup(v, vl);
            put_decl(b, NULL, name, tv, important);
            free(tv);
        }
        free(name);
        return true;
    }
    const CssPropDef *p = lookup(prop, plen);
    if (!p) return false;
    /* (an element's size: its width and height, one or two of them; a page's is its own) */
    if (b->owner != DOM_NULL && !strcmp(p->name, "size")) {
        const CssPropDef *wp = css_prop_find("width", 5), *hp = css_prop_find("height", 6);
        if (!wp || !hp) return false;
        if (!value[0]) { remove_decl(b, wp, NULL); remove_decl(b, hp, NULL); return true; }
        const char *s = value;
        while (isspace((unsigned char)*s)) s++;
        if (css_is_wide_keyword(s, strcspn(s, " \t\n"))) {
            char *v = css_prop_parse(wp, value);
            if (!v) return false;
            put_decl(b, wp, NULL, v, important);
            put_decl(b, hp, NULL, v, important);
            free(v);
            return true;
        }
        /* (two values at the top level, split at the space between them) */
        char one[256], two[256];
        int depth = 0;
        const char *sp = NULL;
        for (const char *c = s; *c; c++) {
            if (*c == '(') depth++;
            else if (*c == ')') depth--;
            else if (!depth && isspace((unsigned char)*c)) {
                const char *n2 = c;
                while (isspace((unsigned char)*n2)) n2++;
                if (*n2) { if (sp) return false; sp = c; c = n2 - 1; }
            }
        }
        size_t l1 = sp ? (size_t)(sp - s) : strlen(s);
        if (l1 >= sizeof one) return false;
        memcpy(one, s, l1); one[l1] = 0;
        two[0] = 0;
        if (sp) {
            while (isspace((unsigned char)*sp)) sp++;
            size_t l2 = strlen(sp);
            while (l2 && isspace((unsigned char)sp[l2 - 1])) l2--;
            if (l2 >= sizeof two) return false;
            memcpy(two, sp, l2); two[l2] = 0;
        }
        char *w = css_prop_parse(wp, one), *h = css_prop_parse(hp, two[0] ? two : one);
        if (!w || !h) { free(w); free(h); return false; }
        put_decl(b, wp, NULL, w, important);
        put_decl(b, hp, NULL, h, important);
        free(w);
        free(h);
        return true;
    }
    /* (all takes the place of what it covers) */
    if (!strcmp(p->name, "all")) {
        for (int i = b->n - 1; i >= 0; i--)
            if (all_covers(b->d[i].prop)) remove_decl(b, b->d[i].prop, NULL);
    }
    if (!value[0]) {
        /* removeProperty */
        if (p->longhands) {
            const char **names;
            int n = css_prop_longhands(p, &names);
            for (int i = 0; i < n; i++) remove_decl(b, css_prop_find(names[i], strlen(names[i])), NULL);
        } else remove_decl(b, p, NULL);
        return true;
    }
    if (p->longhands) {
        char **vals = NULL;
        int n = css_prop_expand(p, value, &vals);
        if (n < 0) return false;
        const char **names;
        css_prop_longhands(p, &names);
        for (int i = 0; i < n; i++) {
            const CssPropDef *lp = css_prop_find(names[i], strlen(names[i]));
            if (lp) {
                put_decl(b, lp, NULL, vals[i], important);
                if (!vals[i][0]) {
                    StyleDecl *ld = find_decl(b, lp, NULL);
                    if (ld) {
                        const char *t = value;
                        while (*t && isspace((unsigned char)*t)) t++;
                        size_t tl = strlen(t);
                        while (tl && isspace((unsigned char)t[tl - 1])) tl--;
                        ld->sh = strndup(t, tl);
                        ld->sh_of = p;
                    }
                }
            }
            free(vals[i]);
        }
        free(vals);
        return true;
    }
    char *v = css_prop_parse(p, value);
    if (!v) return false;
    put_decl(b, p, NULL, v, important);
    free(v);
    return true;
}

static char *block_get(StyleBlock *b, const char *prop, size_t plen, bool *important) {
    if (important) *important = false;
    if (b->cs) return computed_style_value(g_ctx_for_get, b->cs, prop, plen);
    if (css_prop_is_custom(prop, plen)) {
        char *name = strndup(prop, plen);
        StyleDecl *d = find_decl(b, NULL, name);
        free(name);
        if (!d) return strdup("");
        if (important) *important = d->important;
        return strdup(d->value);
    }
    const CssPropDef *p = lookup(prop, plen);
    if (!p) return strdup("");
    if (b->owner != DOM_NULL && !strcmp(p->name, "size")) {
        StyleDecl *wd = find_decl(b, css_prop_find("width", 5), NULL), *hd = find_decl(b, css_prop_find("height", 6), NULL);
        if (!wd || !hd || wd->important != hd->important) return strdup("");
        if (important) *important = wd->important;
        if (!strcmp(wd->value, hd->value)) return strdup(wd->value);
        size_t n = strlen(wd->value) + strlen(hd->value) + 2;
        char *r = malloc(n);
        if (r) snprintf(r, n, "%s %s", wd->value, hd->value);
        return r ? r : strdup("");
    }
    if (p->longhands) {
        char *v = shorthand_value(b, p, important);
        return v ? v : strdup("");
    }
    StyleDecl *d = find_decl(b, p, NULL);
    /* (all: as long as nothing it covers has been set since) */
    if (d && !strcmp(p->name, "all")) {
        for (int i = 0; i < b->n; i++) if (all_covers(b->d[i].prop)) return strdup("");
    }
    if (!d && all_covers(p)) d = all_decl(b);
    if (!d) return strdup("");
    if (important) *important = d->important;
    return strdup(d->value);
}

/* Replace the block with the declarations of text (cssText / the style
 * attribute); invalid ones are dropped. */
static void block_set_text(StyleBlock *b, const char *text) {
    block_clear(b);
    int count = 0;
    CssDeclaration *decls = css_parse_inline_style(text ? text : "", &count);
    for (int i = 0; decls && i < count; i++) {
        if (!decls[i].property || !decls[i].value) continue;
        /* (what's important stands against what comes later without it) */
        if (!decls[i].important) {
            const char *pn = decls[i].property;
            const CssPropDef *lp = css_prop_is_custom(pn, strlen(pn)) ? NULL : lookup(pn, strlen(pn));
            StyleDecl *had = lp ? (lp->longhands ? NULL : find_decl(b, lp, NULL)) : css_prop_is_custom(pn, strlen(pn)) ? find_decl(b, NULL, pn) : NULL;
            if (had && had->important) continue;
        }
        block_set(b, decls[i].property, strlen(decls[i].property), decls[i].value,
                  decls[i].important ? "important" : "");
        /* (written with nothing but space, it's a value of one space) */
        if (css_prop_is_custom(decls[i].property, strlen(decls[i].property)) && !decls[i].value[strspn(decls[i].value, " \t\r\n\f")]) {
            StyleDecl *sp = find_decl(b, NULL, decls[i].property);
            if (sp) { free(sp->value); sp->value = strdup(" "); }
        }
    }
    if (decls) css_declarations_free(decls, count);
}

/* ---- C API (css_style_decl.h) ---- */

GCValue css_style_decl_new_computed(JSContextHandle ctx, NodeId el) {
    GCValue obj = css_style_decl_new(ctx, DOM_NULL, NULL);
    StyleBlock *b = block_of(ctx, obj);
    if (b) b->cs = computed_style_new(el);
    return obj;
}

GCValue css_style_decl_new_computed_pseudo(JSContextHandle ctx, NodeId el, int ps) {
    GCValue obj = css_style_decl_new_computed(ctx, el);
    StyleBlock *b = block_of(ctx, obj);
    if (b) computed_style_set_pseudo(b->cs, ps);
    return obj;
}

GCValue css_style_decl_new(JSContextHandle ctx, NodeId owner, const char *text) {
    GCValue proto = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__CSSStyleDeclarationProto");
    GCValue obj = JS_IsObject(proto) ? JS_NewObjectProtoClass(ctx, proto, js_css_style_decl_class_id)
                                     : JS_NewObjectClass(ctx, js_css_style_decl_class_id);
    if (JS_IsException(obj)) return obj;
    GCHandle h = gc_allocz(sizeof(StyleCell), JS_GC_OBJ_TYPE_DATA);
    StyleBlock *b = calloc(1, sizeof(StyleBlock));
    if (h == GC_HANDLE_NULL || !b) { free(b); return obj; }
    ((StyleCell *)gc_deref(h))->b = b;
    JS_SetOpaqueHandle(obj, h);
    b->owner = owner;
    if (text && text[0]) {
        b->syncing = true;
        block_set_text(b, text);
        b->syncing = false;
    }
    return obj;
}

GCValue css_style_decl_new_empty_readonly(JSContextHandle ctx) {
    GCValue obj = css_style_decl_new(ctx, DOM_NULL, NULL);
    StyleBlock *b = block_of(ctx, obj);
    if (b) b->readonly = true;
    return obj;
}

/* (a question: nothing thrown for what isn't one, as block_of's check does; a
 * TypeError left pending made a later step of whatever asked fail with it, as
 * focusing what a click pressed: its getComputedStyle's first call) */
bool css_style_decl_is(JSContextHandle ctx, GCValue obj) {
    (void)ctx;
    GCHandle h = JS_GetOpaqueHandle(obj, js_css_style_decl_class_id);
    StyleCell *c = h != GC_HANDLE_NULL ? (StyleCell *)gc_deref(h) : NULL;
    return c && c->b;
}

void css_style_decl_set_owner(JSContextHandle ctx, GCValue obj, NodeId owner) {
    StyleBlock *b = block_of(ctx, obj);
    if (b) b->owner = owner;
}

char *css_style_decl_text(JSContextHandle ctx, GCValue obj) {
    StyleBlock *b = block_of(ctx, obj);
    return b ? block_text(b) : NULL;
}

void css_style_decl_sync_from_attr(JSContextHandle ctx, GCValue obj, const char *text) {
    StyleBlock *b = block_of(ctx, obj);
    if (!b) return;
    b->syncing = true;
    block_set_text(b, text);
    b->syncing = false;
    if (b->owner) { dom_mark_dirty(b->owner, DOMF_DIRTY_ATTR); dom_request_layout(); }
}

int css_style_decl_count(JSContextHandle ctx, GCValue obj) {
    StyleBlock *b = block_of(ctx, obj);
    return b ? b->n : 0;
}

bool css_style_decl_at(JSContextHandle ctx, GCValue obj, int i, const char **name, const char **value, bool *important) {
    StyleBlock *b = block_of(ctx, obj);
    if (!b || i < 0 || i >= b->n) return false;
    StyleDecl *d = &b->d[i];
    if (name) *name = d->prop ? d->prop->name : d->name;
    if (value) *value = d->value;
    if (important) *important = d->important;
    return true;
}

bool css_style_decl_set(JSContextHandle ctx, GCValue obj, const char *prop, const char *value, const char *priority) {
    StyleBlock *b = block_of(ctx, obj);
    if (!b || !prop || !value) return false;
    css_note_property(prop);
    bool ok = block_set(b, prop, strlen(prop), value, priority);
    if (ok) block_changed(ctx, obj, b);
    return ok;
}

/* ---- JS ---- */

static StyleBlock *this_block(JSContextHandle ctx, GCValue this_val) {
    StyleBlock *b = block_of(ctx, this_val);
    if (!b) JS_ThrowTypeError(ctx, "Illegal invocation");
    g_ctx_for_get = ctx;
    return b;
}

/* For a write: a computed style is read-only. */
static StyleBlock *writable_block(JSContextHandle ctx, GCValue this_val) {
    StyleBlock *b = this_block(ctx, this_val);
    if (b && (b->cs || b->readonly)) {
        throw_dom_exception(ctx, "NoModificationAllowedError", "These styles are computed, and therefore read-only.");
        return NULL;
    }
    return b;
}

static GCValue js_set_property(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    StyleBlock *b = writable_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "Failed to execute 'setProperty': 2 arguments required");
    size_t pl = 0;
    const char *prop = JS_ToCStringLen(ctx, &pl, argv[0]);
    /* [LegacyNullToEmptyString] value */
    const char *value = JS_IsNull(argv[1]) ? "" : JS_ToCString(ctx, argv[1]);
    const char *prio = argc > 2 && !JS_IsUndefined(argv[2]) ? JS_ToCString(ctx, argv[2]) : "";
    if (!prop || !value || !prio) return JS_EXCEPTION;
    b = block_of(ctx, this_val);    /* (conversions may run script) */
    if (b && block_set(b, prop, pl, value, prio)) block_changed(ctx, this_val, b);
    return JS_UNDEFINED;
}

static GCValue js_remove_property(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    StyleBlock *b = writable_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    size_t pl = 0;
    const char *prop = argc > 0 ? JS_ToCStringLen(ctx, &pl, argv[0]) : "";
    if (!prop) return JS_EXCEPTION;
    b = block_of(ctx, this_val);
    if (!b) return JS_NewString(ctx, "");
    char *old = block_get(b, prop, pl, NULL);
    bool had = old && old[0];
    if (had && block_set(b, prop, pl, "", "")) block_changed(ctx, this_val, b);
    GCValue r = JS_NewString(ctx, old ? old : "");
    free(old);
    return r;
}

static GCValue js_get_property_value(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    StyleBlock *b = this_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    size_t pl = 0;
    const char *prop = argc > 0 ? JS_ToCStringLen(ctx, &pl, argv[0]) : "";
    if (!prop) return JS_EXCEPTION;
    b = block_of(ctx, this_val);
    char *v = b ? block_get(b, prop, pl, NULL) : NULL;
    GCValue r = JS_NewString(ctx, v ? v : "");
    free(v);
    return r;
}

static GCValue js_get_property_priority(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    StyleBlock *b = this_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    size_t pl = 0;
    const char *prop = argc > 0 ? JS_ToCStringLen(ctx, &pl, argv[0]) : "";
    if (!prop) return JS_EXCEPTION;
    b = block_of(ctx, this_val);
    bool imp = false;
    char *v = b ? block_get(b, prop, pl, &imp) : NULL;
    bool set = v && v[0];
    free(v);
    return JS_NewString(ctx, set && imp ? "important" : "");
}

static GCValue js_item(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    StyleBlock *b = this_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    uint32_t i = 0;
    if (argc > 0 && JS_ToUint32(ctx, &i, argv[0]) < 0) return JS_EXCEPTION;
    b = block_of(ctx, this_val);
    if (b && b->cs) {
        const char *nm = computed_style_item(b->cs, (int)i);
        return JS_NewString(ctx, nm ? nm : "");
    }
    if (!b || i >= (uint32_t)b->n) return JS_NewString(ctx, "");
    StyleDecl *d = &b->d[i];
    return JS_NewString(ctx, d->prop ? d->prop->name : d->name);
}

static GCValue js_get_length(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    StyleBlock *b = this_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    return JS_NewInt32(ctx, b->cs ? computed_style_length(b->cs) : b->n);
}

static GCValue js_get_css_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    StyleBlock *b = this_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    if (b->cs) return JS_NewString(ctx, "");
    char *t = block_text(b);
    GCValue r = JS_NewString(ctx, t ? t : "");
    free(t);
    return r;
}

static GCValue js_set_css_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    StyleBlock *b = writable_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    const char *text = argc > 0 && !JS_IsNull(argv[0]) ? JS_ToCString(ctx, argv[0]) : "";
    if (!text) return JS_EXCEPTION;
    b = block_of(ctx, this_val);
    if (!b) return JS_UNDEFINED;
    block_set_text(b, text);
    block_changed(ctx, this_val, b);
    return JS_UNDEFINED;
}

static GCValue js_get_parent_rule(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_NULL;
}

/* The IDL attributes: magic = index into g_attr_props. */
static const CssPropDef **g_attr_props;
static JSCFunctionListEntry *g_attr_entries;
static int g_attr_count;

static GCValue js_attr_get(JSContextHandle ctx, GCValue this_val, int magic) {
    StyleBlock *b = this_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    const CssPropDef *p = g_attr_props[magic];
    char *v = block_get(b, p->name, strlen(p->name), NULL);
    GCValue r = JS_NewString(ctx, v ? v : "");
    free(v);
    return r;
}

static GCValue js_attr_set(JSContextHandle ctx, GCValue this_val, GCValue val, int magic) {
    StyleBlock *b = writable_block(ctx, this_val);
    if (!b) return JS_EXCEPTION;
    const char *value = JS_IsNull(val) ? "" : JS_ToCString(ctx, val);
    if (!value) return JS_EXCEPTION;
    b = block_of(ctx, this_val);
    const CssPropDef *p = g_attr_props[magic];
    if (b && block_set(b, p->name, strlen(p->name), value, "")) block_changed(ctx, this_val, b);
    return JS_UNDEFINED;
}

static void add_attr(int *cap, const char *name, const CssPropDef *p) {
    if (g_attr_count == *cap) {
        *cap = *cap ? *cap * 2 : 1024;
        g_attr_props = realloc(g_attr_props, (size_t)*cap * sizeof(*g_attr_props));
        g_attr_entries = realloc(g_attr_entries, (size_t)*cap * sizeof(*g_attr_entries));
    }
    JSCFunctionListEntry e = JS_CGETSET_MAGIC_DEF(name, js_attr_get, js_attr_set, g_attr_count);
    e.prop_flags = JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE;
    g_attr_props[g_attr_count] = p;
    g_attr_entries[g_attr_count] = e;
    g_attr_count++;
}

static void build_attrs(void) {
    if (g_attr_entries) return;
    int cap = 0;
    for (int i = 0; i < css_prop_count(); i++) {
        const CssPropDef *p = css_prop_at(i);
        /* (a -webkit- one of its own: webkitX and WebkitX, as its aliases have) */
        if (!strncmp(p->name, "-webkit-", 8)) {
            char *wc = css_prop_camel(p->name + 1);
            add_attr(&cap, wc, p);
            char *up = strdup(wc);
            up[0] = (char)toupper((unsigned char)up[0]);
            add_attr(&cap, up, p);
            add_attr(&cap, p->name, p);
            continue;
        }
        char *camel = css_prop_camel(p->name);
        add_attr(&cap, camel, p);                   /* (kept: the entries point at the names) */
        if (strchr(p->name, '-')) add_attr(&cap, p->name, p);
        if (strcmp(p->name, "float") == 0) add_attr(&cap, "cssFloat", p);
    }
    /* aliases: -webkit-x as itself, webkitX and WebkitX; grid-gap, gridGap */
    const CssPropDef *p;
    const char *alias;
    for (int i = 0; (alias = css_prop_alias_at(i, &p)); i++) {
        if (!p) continue;
        add_attr(&cap, alias, p);
        bool webkit = strncmp(alias, "-webkit-", 8) == 0;
        char *camel = css_prop_camel(webkit ? alias + 1 : alias);
        add_attr(&cap, camel, p);
        if (webkit) {
            char *upper = strdup(camel);
            upper[0] = (char)toupper((unsigned char)upper[0]);
            add_attr(&cap, upper, p);
        }
    }
}

/* __cyberStyleDecl(text): a declaration block of no element (a CSS rule's). */
static GCValue js_new_style_decl(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const char *text = argc > 0 && JS_IsString(argv[0]) ? JS_ToCString(ctx, argv[0]) : "";
    GCValue obj = css_style_decl_new(ctx, DOM_NULL, text ? text : "");
    /* __cyberStyleDecl(text, onchange): onchange runs after each change */
    if (argc > 1 && JS_IsFunction(ctx, argv[1]) && JS_IsObject(obj))
        JS_DefinePropertyValueStr(ctx, obj, "__onchange", argv[1], 0);
    return obj;
}

/* __cyberRelayout(): a style sheet changed through the CSSOM.  A relayout request as before, and counted as a sheet
 * edit: the mirror logs it as a SHEETS change (html_dom.c), which a forced layout bounds as a <style>'s
 * (layout_api.c's lq_relayout_asked) where a request left nothing of the last layout. */
static GCValue js_relayout(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    extern uint64_t g_dom_cssom_relayouts, g_dom_cssom_inert;
    /* (true: an edit no element matches now, cssom.js ruleInert: counted, no relayout asked.  CYBER_SHEET_INERT=0 off) */
    static int inert_env = -1;
    if (inert_env < 0) { const char *e_ = cyber_getenv("CYBER_SHEET_INERT"); inert_env = !(e_ && e_[0] == '0'); }
    /* (argv[0]: the subjects of the rules inserted, a string, when inert; "=" and them when they match an element,
     * a relayout asked as before but the edit known to restyle only those elements, html_dom.c keyed sheets) */
    const char *keys = inert_env && argc > 0 && JS_IsString(argv[0]) ? JS_ToCString(ctx, argv[0]) : NULL;
    bool inert = keys && keys[0] != '=';
    g_dom_cssom_relayouts++;
    /* (the owner element: a <style>'s sheet then has rules its text does not show, html_dom.c mir_note_sheets) */
    if (argc > 1 && JS_IsObject(argv[1])) {
        NodeId own = dom_node_of(argv[1]);
        if (own && dom_valid(own) && dom_kind(own) == DOM_K_ELEMENT) {
            html_sheet_note_edit((uint32_t)own, inert, keys);
            /* (an edit restyling only elements with its keys: the mirror's SHEETS record for it can say so) */
            if (keys && keys[0] == '=') { extern void html_cssom_note_keyed(const char *keys); html_cssom_note_keyed(keys + 1); }
        }
    }
    if (keys) JS_FreeCString(ctx, keys);
    if (inert) g_dom_cssom_inert++;
    else dom_request_relayout();
    return JS_UNDEFINED;
}

/* __cyberMatchContainer(element, query) */
static GCValue js_match_container(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_FALSE;
    const char *q = JS_ToCString(ctx, argv[1]);
    if (!q) return JS_EXCEPTION;
    bool r = layout_query_container_match(ctx, argv[0], q);
    JS_FreeCString(ctx, q);
    return JS_NewBool(ctx, r);
}

static const JSCFunctionListEntry g_methods[] = {
    JS_CFUNC_DEF("setProperty", 2, js_set_property),
    JS_CFUNC_DEF("removeProperty", 1, js_remove_property),
    JS_CFUNC_DEF("getPropertyValue", 1, js_get_property_value),
    JS_CFUNC_DEF("getPropertyPriority", 1, js_get_property_priority),
    JS_CFUNC_DEF("item", 1, js_item),
};

/* __cyberSplitRules(text): cssom.js splitRules' scan, here: a sheet's rules (or a block's), each as four
 * UTF-16 offsets into text: its prelude's start and end (-1: to the end) and its block's start and end
 * (-1, -1: none, an at-rule ended by ';' or by the text).  cssom.js slices, trims and names them, as it
 * did.  (A script reading every rule of YouTube's 3.2 MB sheet, rrweb's snapshot: ~100 ms of the scan in JS.) */
static bool ssr_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
/* (the "*" of the first "*" "/" at or after from, NULL if none) */
static const char *ssr_comment_end(const char *t, size_t from, size_t n) {
    for (size_t p = from; p + 1 < n;) {
        const char *s = memchr(t + p, '*', n - p - 1);
        if (!s) return NULL;
        if (s[1] == '/') return s;
        p = (size_t)(s - t) + 1;
    }
    return NULL;
}
static GCValue js_split_rules(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t n = 0;
    const char *t = argc > 0 ? JS_ToCStringLen(ctx, &n, argv[0]) : NULL;
    if (!t) return JS_EXCEPTION;
    size_t cap = 64, k = 0;
    long long *pos = (long long *)malloc(cap * sizeof *pos);   /* byte offsets, 4 a rule; -1 kept */
    size_t i = 0;
    while (i < n && pos) {
        for (;;) {
            if (i < n && ssr_ws(t[i])) { i++; continue; }
            if (i + 1 < n && t[i] == '/' && t[i + 1] == '*') {
                const char *e = ssr_comment_end(t, i + 2, n);
                i = e ? (size_t)(e - t) + 2 : n;
                if (i < n && ssr_ws(t[i])) i++;
                continue;
            }
            break;
        }
        if (i >= n) break;
        if (n - i >= 4 && !memcmp(t + i, "<!--", 4)) { i += 4; continue; }
        if (n - i >= 3 && !memcmp(t + i, "-->", 3)) { i += 3; continue; }
        size_t start = i;
        int depth = 0;
        char q = 0;
        long long pe = -2, bs = -1, be = -1;   /* (pe -2: no prelude end found) */
        while (i < n) {
            char c = t[i];
            if (q) {
                if (c == '\\') { i += 2; continue; }
                if (c == q || c == '\n') q = 0;
                i++;
                continue;
            }
            if (c == '/' && i + 1 < n && t[i + 1] == '*') {
                const char *e = ssr_comment_end(t, i + 2, n);
                i = e ? (size_t)(e - t) + 2 : n;
                continue;
            }
            if (c == '\\') { i += 2; continue; }
            if (c == '"' || c == '\'') { q = c; i++; continue; }
            if (c == '(' || c == '[') depth++;
            else if ((c == ')' || c == ']') && depth) depth--;
            else if (!depth && c == ';' && t[start] == '@') { pe = (long long)i; i++; break; }
            else if (!depth && c == '{') {
                pe = (long long)i;
                size_t b0 = ++i;
                int bd = 1;
                char bq = 0;
                while (i < n && bd) {
                    char d = t[i];
                    if (bq) {
                        if (d == '\\') { i += 2; continue; }
                        if (d == bq || d == '\n') bq = 0;
                        i++;
                        continue;
                    }
                    if (d == '/' && i + 1 < n && t[i + 1] == '*') {
                        const char *e = ssr_comment_end(t, i + 2, n);
                        i = e ? (size_t)(e - t) + 2 : n;
                        continue;
                    }
                    if (d == '\\') { i += 2; continue; }
                    if (d == '"' || d == '\'') bq = d;
                    else if (d == '{') bd++;
                    else if (d == '}') bd--;
                    i++;
                }
                size_t e2 = bd ? (i < n ? i : n) : i - 1;
                bs = (long long)b0;
                be = (long long)e2;
                break;
            }
            i++;
        }
        if (pe == -2) {
            if (t[start] != '@') break;
            pe = -1;
        }
        if (k + 4 > cap) { cap *= 2; long long *np = (long long *)realloc(pos, cap * sizeof *pos); if (!np) break; pos = np; }
        pos[k++] = (long long)start; pos[k++] = pe; pos[k++] = bs; pos[k++] = be;
    }
    /* (byte offsets to UTF-16 ones: they only grow) */
    size_t b = 0, u = 0;
    GCValue arr = JS_NewArray(ctx);
    for (size_t j = 0; pos && j < k; j++) {
        long long v = pos[j];
        if (v >= 0) {
            size_t to = (size_t)v;
            for (; b < to && b < n; b++) {
                unsigned char ch = (unsigned char)t[b];
                if ((ch & 0xC0) != 0x80) u += ch >= 0xF0 ? 2 : 1;
            }
            v = (long long)u;
        }
        JS_SetPropertyUint32(ctx, arr, (uint32_t)j, JS_NewInt32(ctx, (int32_t)v));
    }
    free(pos);
    JS_FreeCString(ctx, t);
    return arr;
}

void css_style_decl_install(JSContextHandle ctx, GCValue proto) {
    JSRuntimeHandle rt = JS_GetRuntime(ctx);
    if (!js_css_style_decl_class_id) JS_NewClassID(&js_css_style_decl_class_id);
    if (!JS_IsRegisteredClass(rt, js_css_style_decl_class_id))
        JS_NewClass(rt, js_css_style_decl_class_id, &js_css_style_decl_class_def);
    build_attrs();
    JS_SetPropertyFunctionList(ctx, proto, g_methods, (int)(sizeof g_methods / sizeof g_methods[0]));
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberStyleDecl",
                              JS_NewCFunction(ctx, js_new_style_decl, "__cyberStyleDecl", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberSplitRules",
                              JS_NewCFunction(ctx, js_split_rules, "__cyberSplitRules", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberRelayout",
                              JS_NewCFunction(ctx, js_relayout, "__cyberRelayout", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberMatchContainer",
                              JS_NewCFunction(ctx, js_match_container, "__cyberMatchContainer", 2), JS_PROP_CONFIGURABLE);
    JS_SetPropertyFunctionList(ctx, proto, g_attr_entries, g_attr_count);
    static const struct { const char *name; JSCFunction *get, *set; } acc[] = {
        { "cssText", js_get_css_text, js_set_css_text },
        { "length", js_get_length, NULL },
        { "parentRule", js_get_parent_rule, NULL },
    };
    for (size_t i = 0; i < sizeof acc / sizeof acc[0]; i++) {
        JSAtom a = JS_NewAtom(ctx, acc[i].name);
        JS_DefinePropertyGetSet(ctx, proto, a, JS_NewCFunction(ctx, acc[i].get, acc[i].name, 0),
                                acc[i].set ? JS_NewCFunction(ctx, acc[i].set, acc[i].name, 1) : JS_UNDEFINED,
                                JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, a);
    }
}
