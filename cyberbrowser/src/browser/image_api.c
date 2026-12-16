/*
 * HTMLImageElement loading behaviour on top of the image cache.
 *
 * - naturalWidth / naturalHeight / complete / currentSrc getters read the
 *   image cache (and start the fetch, as reading them in a browser would
 *   only after the fetch began — harmless and it gets bytes moving early);
 * - decode() returns a promise (resolved immediately: decoding is not on
 *   the critical path of script);
 * - image_api_scan() starts fetches for every connected <img> with a
 *   source, so images load whether or not they are laid out (display:none,
 *   off-screen), like a browser's image loader;
 * - image_api_notify() runs on the main thread when the cache reports that
 *   an image was fetched (or failed): every connected <img> showing that URL
 *   gets a `load` (or `error`) event, once per URL.  Pages gate visibility on
 *   it (YouTube adds ytCoreImageLoaded in its load listener).
 */
#include "image_api.h"

#include <stdlib.h>
#include <string.h>
void dom_note_request(JSContextHandle ctx, GCValue el, const char *url, const char *dest);

#include "dom_store.h"
#include "dom_wrap.h"
#include "display_list.h"
#include "image_cache.h"
#include "url_whatwg.h"
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "css_style.h"
#include <stdio.h>

extern const char *g_cyber_start_url;
GCValue js_event_target_dispatchEvent(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
void dom_request_relayout(void);
void dom_request_layout(void);

/* Resolved URL an <img> node shows (its <picture>'s source, its srcset
 * candidate, else src). */
extern char *display_list_pick_source(NodeId id, double *dens_out);
static double g_img_dens = 1.0;   /* (the last img_url_of's candidate density) */
extern void display_list_pick_viewport(double w, double h);
static char *img_url_of(NodeId id)
{
    double dens = 1.0;
    /* (an <img> with a srcset or in a <picture>, in a frame: its window's size for sizes and media) */
    double fw = 0, fh = 0;
    if (dom_get_attr_str(id, "srcset") || display_list_picture_srcset(id)) {
        JSContextHandle rc = dom_realm_of_node(id);
        if (SAFE_VALID(rc)) {
            GCValue g = JS_GetGlobalObject(rc);
            GCValue fr = JS_GetPropertyStr(rc, g, "__cyberFrameResized");
            if (JS_IsFunction(rc, fr)) {
                if (JS_ToFloat64(rc, &fw, JS_GetPropertyStr(rc, g, "innerWidth"))) { JS_GetException(rc); fw = 0; }
                if (JS_ToFloat64(rc, &fh, JS_GetPropertyStr(rc, g, "innerHeight"))) { JS_GetException(rc); fh = 0; }
            }
        }
    }
    display_list_pick_viewport(fw, fh);
    char *picked = display_list_pick_source(id, &dens);
    display_list_pick_viewport(0, 0);
    g_img_dens = dens;
    const char *src = picked;
    char *url = NULL;
    if (src && src[0]) {
        const char *base = (g_cyber_start_url && g_cyber_start_url[0]) ? g_cyber_start_url : NULL;
        url = wurl_resolve(base, src);
        if (!url) url = strdup(src);
    }
    free(picked);
    return url;
}

/* (img-src, csp.js __cyberCspImg: may id's document load url?  0 no: reported, its error event queued, never fetched) */
static int img_csp(JSContextHandle ctx, NodeId id, const char *url, int fresh)
{
    JSContextHandle rc = dom_realm_of_node(id);
    if (SAFE_VALID(rc)) ctx = rc;
    if (!SAFE_VALID(ctx) || !url) return 1;
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue fn = JS_GetPropertyStr(ctx, g, "__cyberCspImg");
    if (!JS_IsFunction(ctx, fn)) return 1;
    GCValue a[3] = { JS_NewString(ctx, url), JS_NULL, JS_NewInt32(ctx, fresh) };
    int32_t v = 1;
    for (int pass = 0; pass < 2; pass++) {
        GCValue r = JS_Call(ctx, fn, g, 3, a);
        if (JS_IsException(r)) { JS_GetException(ctx); return 1; }
        if (JS_ToInt32(ctx, &v, r)) { JS_GetException(ctx); return 1; }
        if (v != -1) break;
        a[1] = dom_js(ctx, id);
        if (!JS_IsObject(a[1])) return 1;
    }
    return v != 0;
}

static bool is_img(NodeId id)
{
    static CssAtom img_atom = CSS_ATOM_NONE;
    if (img_atom == CSS_ATOM_NONE) img_atom = css_atom_find("img", 3);
    return dom_kind(id) == DOM_K_ELEMENT && img_atom != CSS_ATOM_NONE && dom_tag(id) == img_atom;
}

static GCValue img_natural(JSContextHandle ctx, GCValue this_val, bool height)
{
    NodeId id = dom_node_of(this_val);
    ImageCache *ic = display_list_get_image_cache();
    if (!id || !ic) return JS_NewInt32(ctx, 0);
    char *url = img_url_of(id);
    int w = 0, h = 0;
    if (url) image_cache_natural_size_paint(ic, url, &w, &h);
    /* (an image without a natural width or height of its own, an SVG's: 300 by 150, or by its ratio; a zero one, 0) */
    unsigned dims = 0;
    float ratio = 0.0f;
    double dens = g_img_dens > 0.0 ? g_img_dens : 1.0;
    if (url && (w || h) && image_cache_intrinsic(ic, url, &dims, &ratio)) {
        bool has_w = dims & 1u, has_h = dims & 2u, zw = dims & 16u, zh = dims & 32u;
        if (zw) w = 0;
        if (zh) h = 0;
        /* (its own sizes over the candidate's density; the 300 by 150 default as it is) */
        if (dens != 1.0) {
            if (has_w) w = (int)((double)w / dens + 0.5);
            if (has_h) h = (int)((double)h / dens + 0.5);
            dens = 1.0;
        }
        if ((dims & 3u) == 3u) { /* (both its own) */ }
        else if (!has_w && !has_h) {
            w = 300;
            h = (dims & 4u) && ratio > 0.0f ? (int)(300.0f / ratio + 0.5f) : 150;
        } else if (has_w && !has_h) {
            h = (dims & 4u) && ratio > 0.0f ? (int)((float)w / ratio + 0.5f) : 150;
        } else if (has_h && !has_w) {
            w = (dims & 4u) && ratio > 0.0f ? (int)((float)h * ratio + 0.5f) : 300;
        }
    }
    free(url);
    /* (in CSS pixels: over the chosen candidate's density) */
    if (dens != 1.0) { w = (int)((double)w / dens + 0.5); h = (int)((double)h / dens + 0.5); }
    return JS_NewInt32(ctx, height ? h : w);
}

static GCValue js_img_natural_width(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    return img_natural(ctx, this_val, false);
}

static GCValue js_img_natural_height(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    return img_natural(ctx, this_val, true);
}

/* (an image's origin, scheme://host[:port]) */
static void img_origin(const char *u, char *o, size_t cap)
{
    const char *s = strstr(u, "://");
    if (!s) { snprintf(o, cap, "%s", u); return; }
    const char *e = s + 3;
    while (*e && *e != '/' && *e != '?' && *e != '#') e++;
    snprintf(o, cap, "%.*s", (int)(e - u), u);
}
/* (an <img crossorigin>'s status: loaded from another origin, its response's CORS headers must allow the page, or
 * it is a network error; -1) */
static int img_cors_status(NodeId id, const char *url, int st)
{
    if (st <= 0 || !url || !id) return st;
    const char *co = dom_get_attr_str(id, "crossorigin");
    if (!co || strncmp(url, "http", 4)) return st;
    extern const char *http_page_origin(void);
    const char *mine = http_page_origin();
    if (!mine || !mine[0]) return st;
    char ro[512], acao[512];
    img_origin(url, ro, sizeof ro);
    if (!strcmp(ro, mine)) return st;
    ImageCache *ic = display_list_get_image_cache();
    bool acac = false;
    if (!ic || !image_cache_cors(ic, url, acao, sizeof acao, &acac)) return st;
    bool cred = !strcasecmp(co, "use-credentials");
    bool ok = cred ? (acac && !strcmp(acao, mine)) : (!strcmp(acao, "*") || !strcmp(acao, mine));
    return ok ? st : -1;
}

static GCValue js_img_complete(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    NodeId id = dom_node_of(this_val);
    if (!id) return JS_TRUE;
    char *url = img_url_of(id);
    if (!url) return JS_TRUE;               /* no source: complete */
    ImageCache *ic = display_list_get_image_cache();
    int st = ic ? image_cache_status(ic, url) : 0;
    free(url);
    return JS_NewBool(ctx, st != 0);
}

static GCValue js_img_current_src(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    NodeId id = dom_node_of(this_val);
    char *url = id ? img_url_of(id) : NULL;
    GCValue v = JS_NewString(ctx, url ? url : "");
    free(url);
    return v;
}

static void define_getter(JSContextHandle ctx, GCValue proto, const char *name, JSCFunction *fn)
{
    char gname[64];
    snprintf(gname, sizeof(gname), "get %s", name);
    GCValue getter = JS_NewCFunction(ctx, fn, gname, 0);
    JSAtom atom = JS_NewAtom(ctx, name);
    JS_DefinePropertyGetSet(ctx, proto, atom, getter, JS_UNDEFINED,
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, atom);
}

GCValue js_element_set_attribute(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);

/* src: reflects the attribute; reads give the resolved URL. */
static GCValue js_img_get_src(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    NodeId id = dom_node_of(this_val);
    const char *src = id ? dom_get_attr_str(id, "src") : NULL;
    if (!src || !src[0]) return JS_NewString(ctx, "");
    const char *base = (g_cyber_start_url && g_cyber_start_url[0]) ? g_cyber_start_url : NULL;
    char *url = wurl_resolve(base, src);
    GCValue v = JS_NewString(ctx, url ? url : src);
    free(url);
    return v;
}

static GCValue js_img_get_srcset(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    NodeId id = dom_node_of(this_val);
    const char *v = id ? dom_get_attr_str(id, "srcset") : NULL;
    return JS_NewString(ctx, v ? v : "");
}

static GCValue img_set_attr(JSContextHandle ctx, GCValue this_val, const char *name, GCValue value)
{
    GCValue args[2] = { JS_NewString(ctx, name), value };
    js_element_set_attribute(ctx, this_val, 2, args);
    /* Start the fetch right away (as the browser's image loader does). */
    NodeId id = dom_node_of(this_val);
    image_api_relevant(id);
    ImageCache *ic = display_list_get_image_cache();
    /* (connected or not: new Image().src loads) */
    if (id && ic) {
        char *url = img_url_of(id);
        if (url) {
            int w, h;
            if (img_csp(ctx, id, url, 1)) {
                /* (the request noted before the cache is asked of it: asking makes the entry and starts its fetch) */
                dom_note_request(ctx, this_val, url, dom_get_attr_str(id, "crossorigin") ? "image:cors" : "image");
                image_cache_retry_failed(ic, url);
                image_cache_natural_size_paint(ic, url, &w, &h);
            }
            free(url);
        }
    }
    return JS_UNDEFINED;
}

static GCValue js_img_set_src(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    return img_set_attr(ctx, this_val, "src", argc > 0 ? argv[0] : JS_UNDEFINED);
}

static GCValue js_img_set_srcset(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    return img_set_attr(ctx, this_val, "srcset", argc > 0 ? argv[0] : JS_UNDEFINED);
}

static void define_accessor(JSContextHandle ctx, GCValue proto, const char *name,
                            JSCFunction *get, JSCFunction *set)
{
    char gname[64], sname[64];
    snprintf(gname, sizeof(gname), "get %s", name);
    snprintf(sname, sizeof(sname), "set %s", name);
    JSAtom atom = JS_NewAtom(ctx, name);
    JS_DefinePropertyGetSet(ctx, proto, atom, JS_NewCFunction(ctx, get, gname, 0),
                            JS_NewCFunction(ctx, set, sname, 1),
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, atom);
}

void image_api_install(JSContextHandle ctx, GCValue img_proto)
{
    if (!JS_IsObject(img_proto)) return;
    define_accessor(ctx, img_proto, "src", js_img_get_src, js_img_set_src);
    define_accessor(ctx, img_proto, "srcset", js_img_get_srcset, js_img_set_srcset);
    define_getter(ctx, img_proto, "naturalWidth", js_img_natural_width);
    define_getter(ctx, img_proto, "naturalHeight", js_img_natural_height);
    define_getter(ctx, img_proto, "complete", js_img_complete);
    define_getter(ctx, img_proto, "currentSrc", js_img_current_src);
    /* decode(): resolved promise; `new Image(w, h)`. */
    static const char *js =
        "(function(P){"
        "  if (!P.decode) Object.defineProperty(P, 'decode', {configurable:true, writable:true,"
        "    value: function(){ return Promise.resolve(); }});"
        "  ['width', 'height'].forEach(function(n){ if (n in P) return;"
        "    var natural = n === 'width' ? 'naturalWidth' : 'naturalHeight', offset = n === 'width' ? 'offsetWidth' : 'offsetHeight';"
        "    Object.defineProperty(P, n, {configurable:true, enumerable:true,"
        "      get: function(){ if (this.isConnected && this.getClientRects().length) {"
        "          var cs = getComputedStyle(this), a = n === 'width' ? ['Left', 'Right'] : ['Top', 'Bottom'];"
        "          var v = this[offset] - (parseFloat(cs['border' + a[0] + 'Width']) || 0) - (parseFloat(cs['border' + a[1] + 'Width']) || 0)"
        "                  - (parseFloat(cs['padding' + a[0]]) || 0) - (parseFloat(cs['padding' + a[1]]) || 0);"
        "          return Math.max(0, Math.round(v)); }"
        "        var a = parseInt(this.getAttribute(n), 10); return a >= 0 ? a : this[natural]; },"
        "      set: function(v){ v = v >>> 0; this.setAttribute(n, String(v > 2147483647 ? 0 : v)); }}); });"
        "  var I = function Image(w, h){ var e = document.createElement('img');"
        "    if (w !== undefined) e.setAttribute('width', String(w));"
        "    if (h !== undefined) e.setAttribute('height', String(h)); return e; };"
        "  I.prototype = P; globalThis.Image = I;"
        "})";
    GCValue fn = JS_Eval(ctx, js, strlen(js), "<image_api>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsFunction(ctx, fn)) JS_Call(ctx, fn, JS_UNDEFINED, 1, &img_proto);
}

extern void dom_note_request(JSContextHandle ctx, GCValue el, const char *url, const char *dest);
static void scan_one(JSContextHandle ctx, ImageCache *ic, NodeId id)
{
    char *url = img_url_of(id);
    if (url) {
        int w, h;
        if (img_csp(ctx, id, url, 0)) {
            if (!image_cache_known(ic, url)) dom_note_request(ctx, dom_js(ctx, id), url, dom_get_attr_str(id, "crossorigin") ? "image:cors" : "image");
            image_cache_natural_size_paint(ic, url, &w, &h);   /* starts the fetch */
        }
        free(url);
    }
}

/* (an <img>'s source attributes, hashed: a plain one is looked at again only when they change) */
static uint64_t scan_key(NodeId id)
{
    static const char *const names[] = { "src", "srcset", "sizes", "crossorigin", "referrerpolicy" };
    uint64_t h = 1469598103934665603ull;
    for (size_t k = 0; k < sizeof names / sizeof names[0]; k++) {
        const char *v = dom_get_attr_str(id, names[k]);
        if (v) for (const unsigned char *p = (const unsigned char *)v; *p; p++) h = (h ^ *p) * 1099511628211ull;
        h = (h ^ (v ? 0x100u : 0x200u)) * 1099511628211ull;
    }
    return h;
}

/* The connected <img>s of the last whole scan, while the tree stays as it was: each frame scanned every node and
 * resolved every image's URL again (srcset picking and URL parsing included), every frame of an animation.  One with
 * a srcset or in a <picture> (the viewport picks its candidate) is looked at each time; a plain one when its source
 * attributes change.  CYBER_IMG_SCAN_MEMO=0: the whole store scanned each time. */
static struct { NodeId id; uint64_t key; bool dyn; } *g_scan;
static int g_scan_n, g_scan_cap;
static uint64_t g_scan_sv = ~0ull;
static const char *g_scan_base;
static bool g_scan_ok;
void image_api_scan(JSContextHandle ctx)
{
    ImageCache *ic = display_list_get_image_cache();
    if (!ic) return;
    static int memo_env = -1;
    if (memo_env < 0) { const char *e = getenv("CYBER_IMG_SCAN_MEMO"); memo_env = !(e && e[0] == '0'); }
    if (memo_env && g_scan_ok && g_scan_sv == g_dom.structure_version && g_scan_base == g_cyber_start_url) {
        for (int i = 0; i < g_scan_n; i++) {
            NodeId id = g_scan[i].id;
            if (!dom_valid(id)) continue;
            if (!g_scan[i].dyn) {
                uint64_t k = scan_key(id);
                if (k == g_scan[i].key) continue;
                g_scan[i].key = k;
            }
            scan_one(ctx, ic, id);
        }
        return;
    }
    g_scan_n = 0;
    g_scan_ok = true;
    for (uint32_t s = 1; s < g_dom.count; s++) {
        NodeId id = dom_id_of(s);
        if (!dom_valid(id) || !is_img(id) || !dom_is_connected(id)) continue;
        scan_one(ctx, ic, id);
        if (g_scan_n == g_scan_cap) {
            int nc = g_scan_cap ? g_scan_cap * 2 : 64;
            void *ne = realloc(g_scan, (size_t)nc * sizeof *g_scan);
            if (!ne) { g_scan_ok = false; continue; }
            g_scan = ne; g_scan_cap = nc;
        }
        g_scan[g_scan_n].id = id;
        g_scan[g_scan_n].key = scan_key(id);
        g_scan[g_scan_n].dyn = dom_get_attr_str(id, "srcset") || display_list_picture_srcset(id);
        g_scan_n++;
    }
    /* (the scan's own requests and fetches may change the tree: read after) */
    g_scan_sv = g_dom.structure_version;
    g_scan_base = g_cyber_start_url;
}

/* (:animated-image: an <img> whose image, in, has frames; a GIF's or an APNG's) */
static bool img_animated(NodeId id)
{
    if (!dom_valid(id) || !is_img(id)) return false;
    ImageCache *ic = display_list_get_image_cache();
    char *url = ic ? img_url_of(id) : NULL;
    if (!url) return false;
    bool r = false;
    if (image_cache_status(ic, url) > 0) {
        const uint8_t *b = NULL;
        size_t n = 0;
        if (image_cache_bytes(ic, url, &b, &n) && b) {
            if (n > 8 && !memcmp(b, "\x89PNG", 4)) {
                /* (an acTL chunk before the image data) */
                for (size_t p = 8; p + 8 <= n; ) {
                    uint32_t len = (uint32_t)b[p] << 24 | (uint32_t)b[p + 1] << 16 | (uint32_t)b[p + 2] << 8 | b[p + 3];
                    if (!memcmp(b + p + 4, "acTL", 4)) { r = true; break; }
                    if (!memcmp(b + p + 4, "IDAT", 4) || len > n) break;
                    p += 12 + (size_t)len;
                }
            } else if (n > 6 && !memcmp(b, "GIF8", 4)) {
                int d[2];
                r = image_cache_anim_frames(ic, url, d, 2) > 1;
            }
        }
    }
    free(url);
    return r;
}
__attribute__((constructor)) static void img_animated_hook(void)
{
    extern bool (*g_dom_animated_image)(NodeId el);
    g_dom_animated_image = img_animated;
}

static void fire(JSContextHandle ctx, GCValue el, const char *type)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue ctor = JS_GetPropertyStr(ctx, global, "Event");
    if (!JS_IsFunction(ctx, ctor)) return;
    GCValue tv = JS_NewString(ctx, type);
    GCValue ev = JS_CallConstructor(ctx, ctor, 1, &tv);
    if (JS_IsException(ev) || !JS_IsObject(ev)) return;
    js_event_target_dispatchEvent(ctx, el, 1, &ev);
}

/* <img> elements whose image is in flight: kept alive (their wrapper rooted) until it is in, HTML 4.8.4.3.4 (an
 * element with a pending load is not collected, a script's `new Image()` dropped at once included) */
static struct { NodeId id; char *url; GCValue el; } *g_pend;
static int g_pend_n, g_pend_cap;
static void pend_add(NodeId id, const char *url, GCValue el) {
    for (int i = 0; i < g_pend_n; i++) if (g_pend[i].id == id && !strcmp(g_pend[i].url, url)) return;
    if (!GC_IS_REFERENCE(el) || GC_VALUE_GET_HANDLE(el) == GC_HANDLE_NULL) return;
    if (g_pend_n == g_pend_cap) {
        int cap = g_pend_cap ? g_pend_cap * 2 : 16;
        void *a = realloc(g_pend, (size_t)cap * sizeof *g_pend);
        if (!a) return;
        g_pend = a;
        g_pend_cap = cap;
    }
    char *u = strdup(url);
    if (!u) return;
    gc_add_root(GC_VALUE_GET_HANDLE(el));
    g_pend[g_pend_n].id = id;
    g_pend[g_pend_n].url = u;
    g_pend[g_pend_n].el = el;
    g_pend_n++;
}
static void pend_release(const char *url) {
    for (int i = 0; i < g_pend_n; ) {
        if (strcmp(g_pend[i].url, url)) { i++; continue; }
        gc_remove_root(GC_VALUE_GET_HANDLE(g_pend[i].el));
        free(g_pend[i].url);
        g_pend[i] = g_pend[--g_pend_n];
    }
}
/* (the heap is going: its roots with it) */
void image_api_reset_pending(void) {
    for (int i = 0; i < g_pend_n; i++) free(g_pend[i].url);
    g_pend_n = 0;
}

/* The <img> elements with a relevant mutation since the last turn. */
static NodeId *g_relevant;
static int g_relevant_n, g_relevant_cap;

void image_api_relevant(uint32_t img)
{
    if (!is_img(img)) return;
    for (int i = 0; i < g_relevant_n; i++)
        if (g_relevant[i] == img) return;
    if (g_relevant_n == g_relevant_cap) {
        int cap = g_relevant_cap ? g_relevant_cap * 2 : 16;
        NodeId *a = (NodeId *)realloc(g_relevant, (size_t)cap * sizeof *a);
        if (!a) return;
        g_relevant = a;
        g_relevant_cap = cap;
    }
    g_relevant[g_relevant_n++] = img;
}

void image_api_picture_changed(uint32_t picture)
{
    for (NodeId c = dom_first_child(picture); c; c = dom_next_sibling(c))
        if (is_img(c)) image_api_relevant(c);
}

/* (a <source> of a <picture> changed, inserted or removed: the <img>s after it, from the one given on) */
void image_api_source_changed(uint32_t from)
{
    for (NodeId c = from; c; c = dom_next_sibling(c))
        if (is_img(c)) image_api_relevant(c);
}

/* (HTML 4.8.4.3.3 "relevant mutations": an attribute of an <img>, or of a <source> before one in a <picture>) */
static int cors_state(const char *v) { return !v ? 0 : !strcasecmp(v, "use-credentials") ? 2 : 1; }
static int refpol_state(const char *v) {
    static const char *const k[] = { "no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
                                     "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url" };
    for (int i = 0; v && i < 8; i++) if (!strcasecmp(v, k[i])) return i + 1;
    return 0;
}
void image_api_attr_changed(uint32_t n, const char *name, const char *old_value, const char *new_value)
{
    if (is_img(n)) {
        bool rel = !strcasecmp(name, "src") || !strcasecmp(name, "srcset") || !strcasecmp(name, "sizes") || !strcasecmp(name, "width");
        if (!strcasecmp(name, "crossorigin")) rel = cors_state(old_value) != cors_state(new_value);
        if (!strcasecmp(name, "referrerpolicy")) rel = refpol_state(old_value) != refpol_state(new_value);
        if (rel) image_api_relevant(n);
        return;
    }
    if (dom_kind(n) == DOM_K_ELEMENT && !strcmp(dom_tag_name(n), "source") && dom_parent(n) && !strcmp(dom_tag_name(dom_parent(n)), "picture") &&
        (!strcasecmp(name, "srcset") || !strcasecmp(name, "sizes") || !strcasecmp(name, "media") || !strcasecmp(name, "type")))
        image_api_source_changed(dom_next_sibling(n));
}

/* HTML 4.8.4.3.5 "react to environment changes": after the viewport changed, an <img> whose srcset (or its
 * <picture>'s sources) picks another URL than the one it loaded has its image data updated, a relevant mutation */
static bool g_img_env;
void image_api_env_changed(void) { g_img_env = true; }
void image_api_env_scan(JSContextHandle ctx)
{
    if (!g_img_env) return;
    g_img_env = false;
    for (uint32_t s = 1; s < g_dom.count; s++) {
        NodeId id = dom_id_of(s);
        if (!dom_valid(id) || !is_img(id) || !dom_has_wrapper(id)) continue;
        if (!display_list_picture_srcset(id) && !dom_get_attr_str(id, "srcset")) continue;
        GCValue el = dom_js_existing(id);
        if (!JS_IsObject(el)) continue;
        GCValue fired = JS_GetPropertyStr(ctx, el, "__cyber_img_fired");
        if (!JS_IsString(fired)) continue;
        const char *f = JS_ToCString(ctx, fired);
        char *u = img_url_of(id);
        bool moved = f && u && strcmp(f, u) != 0;

        free(u);
        if (moved) image_api_relevant(id);
    }
}

int image_api_tick(JSContextHandle ctx)
{
    if (!g_relevant_n) return 0;
    ImageCache *ic = display_list_get_image_cache();
    /* (taken first: the events may queue more, for the next turn) */
    NodeId local[64];
    int n = g_relevant_n < 64 ? g_relevant_n : 64;
    memcpy(local, g_relevant, (size_t)n * sizeof(NodeId));
    memmove(g_relevant, g_relevant + n, (size_t)(g_relevant_n - n) * sizeof(NodeId));
    g_relevant_n -= n;
    int fired = 0;
    for (int i = 0; i < n; i++) {
        NodeId id = local[i];
        if (!dom_valid(id) || !is_img(id) || !dom_has_wrapper(id)) continue;
        GCValue el = dom_js_existing(id);
        if (!JS_IsObject(el)) continue;
        JSAtom fa = JS_NewAtom(ctx, "__cyber_img_fired");
        JS_DeleteProperty(ctx, el, fa, 0);
        JS_FreeAtom(ctx, fa);
        char *url = img_url_of(id);
        /* (src="" : nothing to fetch, an error) */
        if (!url && ic && dom_get_attr_str(id, "src")) { fire(ctx, el, "error"); fired++; continue; }
        if (!url || !ic) { free(url); continue; }
        if (!img_csp(ctx, id, url, 0)) { free(url); continue; }
        /* (its request: an image's, cors with a crossorigin attribute, the element's referrer policy; noted before the
         * cache is asked, which starts the fetch) */
        if (!image_cache_known(ic, url)) dom_note_request(ctx, el, url, dom_get_attr_str(id, "crossorigin") ? "image:cors" : "image");
        int st = img_cors_status(id, url, image_cache_status(ic, url));
        if (st == 0) {
            /* (not here yet: its fetch's notify fires load; the element kept till then) */
            int w, h;
            /* (its request: an image's, cors with a crossorigin attribute, the element's referrer policy) */
            dom_note_request(ctx, el, url, dom_get_attr_str(id, "crossorigin") ? "image:cors" : "image");
            image_cache_natural_size_paint(ic, url, &w, &h);
            pend_add(id, url, el);
            free(url);
            continue;
        }
        JS_DefinePropertyValueStr(ctx, el, "__cyber_img_fired", JS_NewString(ctx, url),
                                  JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        free(url);
        fire(ctx, el, st > 0 ? "load" : "error");
        fired++;
    }
    return fired;
}

void image_api_notify(JSContextHandle ctx, const char *url)
{
    ImageCache *ic = display_list_get_image_cache();
    if (!ic || !url) return;
    int st = image_cache_status(ic, url);
    if (st == 0) return;                    /* still in flight */
    const char *type = st > 0 ? "load" : "error";
    /* (sizes change: a query after its load event must see them; a size a
     * layout asked for and lacked moves image_cache_size_generation, which a
     * forced layout checks; an error shows the broken image: all again) */
    /* (an error relayouts only where a connected <img> shows it, below: YouTube pings googlevideo
     * generate_204 with detached images to warm connections, a 204 is an error, and each relayout request made the
     * next forced layout start from nothing.  CYBER_IMG_ERR_ALL=1: every error, as before) */
    static int err_all = -1;
    if (err_all < 0) { const char *e_ = getenv("CYBER_IMG_ERR_ALL"); err_all = e_ && e_[0] == '1'; }
    bool err_shown = false;
    if (st < 0 && err_all) dom_request_relayout();
    else if (st > 0) dom_request_layout();
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("CYBER_DEBUG_IMG") ? 1 : 0;
    int nimg = 0, nmatch = 0, nfired = 0;
    /* (the URL's last path segment: an <img> whose src and srcset hold it
     * nowhere, in text resolving cannot change, shows another image; only
     * the rest have their URL resolved and compared) */
    const char *q = url + strcspn(url, "?#");
    const char *seg = q;
    while (seg > url && seg[-1] != '/') seg--;
    size_t seg_len = (size_t)(q - seg);
    for (uint32_t s = 1; s < g_dom.count; s++) {
        NodeId id = dom_id_of(s);
        if (!dom_valid(id) || !is_img(id)) continue;
        nimg++;
        if (seg_len) {
            bool maybe = false;
            const char *pic = display_list_picture_srcset(id);
            const char *raw[2] = { dom_get_attr_str(id, "src"), pic ? pic : dom_get_attr_str(id, "srcset") };
            for (int r = 0; r < 2 && !maybe; r++) {
                const char *t = raw[r];
                if (!t) continue;
                /* (text resolving may rewrite: non-ASCII, escapes, white
                 * space inside a src; srcset's spaces separate candidates) */
                for (const char *p = t; *p && !maybe; p++)
                    if ((unsigned char)*p >= 0x80 || *p == '\\' || *p == '%' || (r == 0 && (*p == ' ' || *p == '\t')))
                        maybe = true;
                for (const char *h = t; !maybe && (h = strchr(h, seg[0])) != NULL; h++)
                    if (strncmp(h, seg, seg_len) == 0) maybe = true;
            }
            if (!maybe) continue;
        }
        char *u = img_url_of(id);
        if (dbg == 1 && u) fprintf(stderr, "[IMG] cand w=%d c=%d %.100s\n", dom_has_wrapper(id), dom_is_connected(id), u);
        bool match = u && strcmp(u, url) == 0;
        free(u);
        if (!match) continue;
        if (st < 0 && !err_shown && dom_is_connected(id)) err_shown = true;
        if (!img_csp(ctx, id, url, 0)) continue;
        int st_ = img_cors_status(id, url, st);
        const char *type_ = st_ > 0 ? "load" : "error";
        /* (no wrapper: only a handler in its content attribute could hear it) */
        bool attr_h = dom_get_attr_str(id, st_ > 0 ? "onload" : "onerror") != NULL;
        if (!dom_has_wrapper(id) && !attr_h) continue;
        nmatch++;
        GCValue el = dom_has_wrapper(id) ? dom_js_existing(id) : dom_js(ctx, id);
        if (!JS_IsObject(el)) continue;
        /* Once per URL per element. */
        GCValue fired = JS_GetPropertyStr(ctx, el, "__cyber_img_fired");
        if (JS_IsString(fired)) {
            const char *f = JS_ToCString(ctx, fired);
            bool same = f && strcmp(f, url) == 0;
            if (same) continue;
        }
        JS_DefinePropertyValueStr(ctx, el, "__cyber_img_fired", JS_NewString(ctx, url),
                                  JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        fire(ctx, el, type_);
        nfired++;
    }
    if (st < 0 && !err_all) {
        if (err_shown) dom_request_relayout();
        else dom_request_layout();
    }
    if (dbg) fprintf(stderr, "[IMG] %s %.100s: imgs=%d match=%d fired=%d\n", type, url, nimg, nmatch, nfired);
    if (dbg == 1) dbg = 2;
    pend_release(url);
}
