/* The parts of the web platform written in JS: NodeList, HTMLCollection
 * and the User Timing marks and measures (browser/platform_api.js); DOM
 * events (browser/dom_events.js); the form controls' IDL attributes
 * (browser/form_controls.js); <canvas> and its 2D context
 * (browser/canvas_api.js), then its WebGL and WebGPU contexts
 * (browser/webgpu_api.c); XPath (browser/xpath.js); execCommand
 * (browser/editing.js); Streams (browser/streams.js); WebAssembly (browser/wasm.js, made from browser/wasm/). */
#include <windows.h>
#include <string.h>
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "code_cache.h"
#include "browser_api_impl_internal.h"
#include "platform.h"

static const char *platform_api_js =
#include "platform_api_js.inc"
;

static const char *dom_events_js =
#include "dom_events_js.inc"
;

static const char *web_animations_js =
#include "web_animations_js.inc"
;

static const char *form_controls_js =
#include "form_controls_js.inc"
;
static const char *reflect_table_js =
#include "reflect_table_js.inc"
;
static const char *reflect_js =
#include "reflect_js.inc"
;

static const char *cssom_js =
#include "cssom_js.inc"
;
static const char *geometry_js =
#include "geometry_js.inc"
;
static const char *typed_om_js =
#include "typed_om_js.inc"
;

static const char *canvas_api_js =
#include "canvas_api_js.inc"
;

static const char *xpath_js =
#include "xpath_js.inc"
;

static const char *xslt_js =
#include "xslt_js.inc"
;

static const char *editing_js =
#include "editing_js.inc"
;

static const char *streams_js =
#include "streams_js.inc"
;

/* ---- the wasm compiler's caches (wasm/10_module.js, 50_api.js): a module's compiled functions kept for its bytes,
 * in the site's code cache; its instance factory through the bytecode cache. Gemini's LiteRT module took ~1.5 s
 * of its load to compile, every load ---- */
static const uint8_t *wasm_bytes_of(JSContextHandle ctx, GCValue v, size_t *n) {
    size_t off = 0, len = 0, bpe = 0, bl = 0;
    GCValue buf = JS_GetTypedArrayBuffer(ctx, v, &off, &len, &bpe);
    if (JS_IsException(buf)) { JS_GetException(ctx); return NULL; }
    uint8_t *d = JS_GetArrayBuffer(ctx, &bl, buf);
    if (!d || off + len > bl) return NULL;
    *n = len;
    return d + off;
}

static GCValue js_wasm_codes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t n = 0;
    const uint8_t *b = argc > 0 ? wasm_bytes_of(ctx, argv[0], &n) : NULL;
    if (!b || n < 4096) return JS_UNDEFINED;
    uint8_t *v = NULL;
    size_t vl = 0;
    if (!code_cache_blob_get("wasm-codes", b, n, &v, &vl)) return JS_UNDEFINED;
    GCValue s = JS_NewStringLen(ctx, (const char *)v, vl);
    free(v);
    return s;
}

static GCValue js_wasm_codes_put(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t n = 0, sl = 0;
    const uint8_t *b = argc > 1 ? wasm_bytes_of(ctx, argv[0], &n) : NULL;
    if (!b || n < 4096) return JS_UNDEFINED;
    const char *s = JS_ToCStringLen(ctx, &sl, argv[1]);
    if (!s) { JS_GetException(ctx); return JS_UNDEFINED; }
    code_cache_blob_put("wasm-codes", b, n, s, sl);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

/* (the factory a module's bytes made on an earlier load, compiled: code_cache_lookup_wasm) */
static GCValue js_wasm_cached_factory(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t n = 0;
    const uint8_t *b = argc > 0 ? wasm_bytes_of(ctx, argv[0], &n) : NULL;
    if (!b || n < 4096) return JS_UNDEFINED;
    GCValue fn = code_cache_lookup_wasm(ctx, b, n);
    return JS_IsUndefined(fn) ? fn : JS_EvalFunction(ctx, fn);
}

/* (src: "(function (R, I) {...})", the factory as a script's value; with the module's bytes, its bytecode kept under
 * them (code_cache_note_wasm), else cached as a page script's is) */
static GCValue js_wasm_factory(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t sl = 0, n = 0;
    const char *s = argc > 0 ? JS_ToCStringLen(ctx, &sl, argv[0]) : NULL;
    if (!s) return JS_EXCEPTION;
    const uint8_t *b = argc > 1 && JS_IsObject(argv[1]) ? wasm_bytes_of(ctx, argv[1], &n) : NULL;
    if (b && n >= 4096) {
        code_cache_note_wasm(b, n, s, sl);
        GCValue r = JS_Eval(ctx, s, sl, "<wasm-module>", JS_EVAL_TYPE_GLOBAL);
        JS_FreeCString(ctx, s);
        return r;
    }
    GCValue fn = code_cache_lookup(ctx, s, sl);
    GCValue r = JS_IsUndefined(fn) ? JS_Eval(ctx, s, sl, "<wasm-module>", JS_EVAL_TYPE_GLOBAL) : JS_EvalFunction(ctx, fn);
    JS_FreeCString(ctx, s);
    return r;
}

static const char *wasm_js =
#include "wasm_js.inc"
;
/* (wasm.js's text: a threaded worker's WebAssembly, worker_thread.c, compiled in its own runtime) */
const char *platform_wasm_js(void) { return wasm_js; }

static const char *webcrypto_js =
#include "webcrypto_js.inc"
;
static const char *csp_js =
#include "csp_js.inc"
;
static const char *fetch_js =
#include "fetch_js.inc"
;
static const char *svg_dom_js =
#include "svg_dom_js.inc"
;
static const char *idl_fixups_js =
#include "idl_fixups_js.inc"
;
static const char *websocketstream_js =
#include "websocketstream_js.inc"
;
static const char *compression_js =
#include "compression_js.inc"
;
static const char *indexeddb_js =
#include "indexeddb_js.inc"
;
static const char *sanitizer_js =
#include "sanitizer_js.inc"
;
static const char *webcodecs_js =
#include "webcodecs_js.inc"
;
static const char *webaudio_js =
#include "webaudio_js.inc"
;
static const char *webrtc_js =
#include "webrtc_js.inc"
;
static const char *idl_apis3_js =
#include "idl_apis3_js.inc"
;
static const char *idl_apis2_js =
#include "idl_apis2_js.inc"
;
static const char *idl_apis_js =
#include "idl_apis_js.inc"
;
static const char *weblocks_js =
#include "weblocks_js.inc"
;
static const char *cache_storage_js =
#include "cache_storage_js.inc"
;
static const char *sw_js =
#include "sw_js.inc"
;
static const char *cookie_store_js =
#include "cookie_store_js.inc"
;
static const char *smil_js =
#include "smil_js.inc"
;
static const char *importmap_js =
#include "importmap_js.inc"
;
static const char *es_extras_js =
#include "es_extras_js.inc"
;
static const char *intl_js =
#include "intl_js.inc"
;
static const char *temporal_js =
#include "temporal_js.inc"
;
static const char *ai_js =
#include "ai_js.inc"
;
static const char *storage_buckets_js =
#include "storage_buckets_js.inc"
;
static const char *webmcp_js =
#include "webmcp_js.inc"
;
static const char *scheduler_js =
#include "scheduler_js.inc"
;
static const char *misc_apis_js =
#include "misc_apis_js.inc"
;
static const char *reporting_js =
#include "reporting_js.inc"
;
static const char *permissions_policy_js =
#include "permissions_policy_js.inc"
;
static const char *trusted_types_js =
#include "trusted_types_js.inc"
;
static const char *fs_js =
#include "fs_js.inc"
;
static const char *webnn_js =
#include "webnn_js.inc"
;
static const char *urlpattern_js =
#include "urlpattern_js.inc"
;
void webcrypto_install(JSContextHandle ctx, GCValue global);   /* (browser/webcrypto.c) */

static void platform_api_report(JSContextHandle ctx, const char *name)
{
    GCValue e = JS_GetException(ctx);
    const char *m = JS_ToCString(ctx, e);
    GCValue st = JS_IsObject(e) ? JS_GetPropertyStr(ctx, e, "stack") : JS_UNDEFINED;
    const char *sm = JS_IsString(st) ? JS_ToCString(ctx, st) : NULL;
    platform_log(LOG_LEVEL_ERROR, "platform_api", "platform API setup failed (%s): %s %s", name, m ? m : "?", sm ? sm : "");
}

/* A built-in script (the engine's own, compiled in), run in ctx: compiled
 * the first time in this process, its bytecode kept and read into every
 * runtime after that (a same-site navigation makes a new one,
 * page_engine_reset) rather than parsed again. */
/* (each script's bytecode as read into the page's heap, kept and run again in every realm made in it: an
 * iframe's realm read them all anew, ~10 ms of its ~40 ms; a closure runs in the realm it was made in, not
 * its bytecode's.  Read in the page's main realm only (a frame's would be kept alive by it), gone with the
 * heap (platform_api_reset_shared), saved and put back with the engine snapshot.  CYBER_BUILTIN_SHARE=0: off) */
#define BI_MAX 48
static GCHandle g_bi_bc[BI_MAX];
static JSRuntimeHandle g_bi_rt;
static bool bi_share_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_BUILTIN_SHARE"); on = !(e && e[0] == '0') && !getenv("QJS_CLOSURE_REALM"); }
    return on;
}
void platform_api_bi_get(GCHandle *out, int n, JSRuntimeHandle *rt) { memcpy(out, g_bi_bc, sizeof(GCHandle) * (size_t)(n < BI_MAX ? n : BI_MAX)); *rt = g_bi_rt; }
void platform_api_bi_set(const GCHandle *in, int n, JSRuntimeHandle rt) { memcpy(g_bi_bc, in, sizeof(GCHandle) * (size_t)(n < BI_MAX ? n : BI_MAX)); g_bi_rt = rt; }
static void bi_reset(void) { memset(g_bi_bc, 0, sizeof g_bi_bc); g_bi_rt = GC_HANDLE_NULL; }
static void bi_keep(bool share, JSContextHandle ctx, int i, GCValue fn) {
    extern JSContextHandle g_js_context;
    if (!share || ctx != g_js_context || i < 0 || i >= BI_MAX || g_bi_bc[i] != GC_HANDLE_NULL || JS_VALUE_GET_TAG(fn) != JS_TAG_FUNCTION_BYTECODE) return;
    g_bi_bc[i] = GC_VALUE_GET_HANDLE(fn);
    gc_add_root(g_bi_bc[i]);
}

GCValue builtin_eval(JSContextHandle ctx, const char *src, const char *name)
{
    JS_MarkBuiltinScript(name);
    static struct { const char *src; uint8_t *bc; size_t len; } cache[BI_MAX];
    static int n;
    size_t slen = strlen(src);
    extern JSContextHandle g_js_context;
    JSRuntimeHandle rt_ = JS_GetRuntime(ctx);
    bool share = bi_share_on() && SAFE_VALID(g_js_context) && JS_GetRuntime(g_js_context) == rt_;
    if (share && g_bi_rt != rt_) { bi_reset(); g_bi_rt = rt_; }
    for (int i = 0; i < n; i++) {
        if (cache[i].src != src) continue;
        if (share && g_bi_bc[i] != GC_HANDLE_NULL)
            return JS_EvalFunction(ctx, GC_MKHANDLE(JS_TAG_FUNCTION_BYTECODE, g_bi_bc[i]));
        GCValue fn = JS_ReadObjectWithSource(ctx, cache[i].bc, cache[i].len, JS_READ_OBJ_BYTECODE, src, slen);
        if (JS_IsException(fn)) break;
        bi_keep(share, ctx, i, fn);
        return JS_EvalFunction(ctx, fn);
    }
    /* (and the first time in this process: what an earlier one saved, the
     * tab's code cache, rather than compiled again; CYBER_BUILTIN_CACHE=0 off) */
    static int disk = -1;
    if (disk < 0) { const char *e = getenv("CYBER_BUILTIN_CACHE"); disk = !(e && e[0] == '0'); }
    bool known_ = false;
    for (int i = 0; i < n; i++) known_ |= cache[i].src == src;
    if (disk && !known_) {
        uint8_t *dbc = NULL;
        size_t dlen = 0;
        GCValue dfn = code_cache_lookup_builtin(ctx, src, slen, name, &dbc, &dlen);
        if (!JS_IsUndefined(dfn)) {
            if (dbc && n < (int)(sizeof(cache) / sizeof(cache[0]))) {
                cache[n].src = src;
                cache[n].bc = dbc;
                cache[n].len = dlen;
                bi_keep(share, ctx, n, dfn);
                n++;
            } else {
                free(dbc);
            }
            return JS_EvalFunction(ctx, dfn);
        }
    }
    GCValue fn = JS_Eval(ctx, src, slen, name, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY | JS_EVAL_FLAG_NO_LAZY);
    if (JS_IsException(fn)) return fn;
    bool known = false;
    for (int i = 0; i < n; i++) known |= cache[i].src == src;
    if (!known && n < (int)(sizeof(cache) / sizeof(cache[0]))) {
        size_t len = 0;
        uint8_t *bc = JS_WriteObject(ctx, &len, fn, JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_SHARE_SOURCE);
        if (bc) {
            cache[n].src = src;
            cache[n].bc = bc;
            cache[n].len = len;
            bi_keep(share, ctx, n, fn);
            n++;
            if (disk) code_cache_note_builtin(src, slen, name, bc, len);
        } else if (JS_HasException(ctx)) {
            JS_GetException(ctx);
        }
    }
    return JS_EvalFunction(ctx, fn);
}

/* (__cyberFnScripted(f): f made from script, the engine's or the page's, not a C function: platform_api.js's
 * accessor checks, which had told them apart by "[native code]" in their text) */
static GCValue js_fn_scripted(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)ctx; (void)this_val;
    return JS_NewBool(ctx, argc > 0 && JS_FunctionHasBytecode(argv[0]));
}

static void platform_api_run(JSContextHandle ctx, const char *src, const char *name,
                             GCValue global, GCValue window)
{
    /* (CYBER_SHIM_TIME=1: each script's read and run, per realm) */
    static int tm_ = -1;
    if (tm_ < 0) tm_ = getenv("CYBER_SHIM_TIME") != NULL;
    LARGE_INTEGER q0, q1, q2, qf;
    if (tm_) QueryPerformanceCounter(&q0);
    GCValue fn = builtin_eval(ctx, src, name);
    if (tm_) QueryPerformanceCounter(&q1);
    if (JS_IsException(fn)) { platform_api_report(ctx, name); return; }
    if (!JS_IsFunction(ctx, fn)) return;    /* (a bundle that runs itself: nothing to call) */
    GCValue args[2] = { global, window };
    if (JS_IsException(JS_Call(ctx, fn, JS_UNDEFINED, 2, args))) platform_api_report(ctx, name);
    if (tm_) {
        QueryPerformanceCounter(&q2);
        QueryPerformanceFrequency(&qf);
        fprintf(stderr, "[shim] %s read %.3f run %.3f ms\n", name, (q1.QuadPart - q0.QuadPart) * 1e3 / qf.QuadPart,
                (q2.QuadPart - q1.QuadPart) * 1e3 / qf.QuadPart);
    }
}

/* (eval and new Function under a Content Security Policy: csp.js __cyberCspEval, which throws the EvalError) */
extern int (*js_host_can_compile)(JSContextHandle ctx, GCValue source);
extern __thread int js_host_compile_trusted, js_host_compile_function;
static int csp_can_compile(JSContextHandle ctx, GCValue source)
{
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue fn = JS_GetPropertyStr(ctx, g, "__cyberCspEval");
    if (!JS_IsFunction(ctx, fn)) return 1;
    GCValue args[3] = { source, JS_NewBool(ctx, js_host_compile_trusted), JS_NewBool(ctx, js_host_compile_function) };
    js_host_compile_function = 0;
    GCValue r = JS_Call(ctx, fn, g, 3, args);
    return JS_IsException(r) ? 0 : 1;
}

/* (eval of a TrustedScript: its text, trusted_types.js) */
extern GCValue (*js_host_code_like)(JSContextHandle ctx, GCValue obj);
static GCValue tt_code_like(JSContextHandle ctx, GCValue obj)
{
    GCValue tt = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberTrustedTypes");
    GCValue ty = JS_IsObject(tt) ? JS_GetPropertyStr(ctx, tt, "typeOf") : JS_UNDEFINED;
    if (!JS_IsFunction(ctx, ty)) return JS_UNDEFINED;
    GCValue t = JS_Call(ctx, ty, tt, 1, &obj);
    if (JS_IsException(t)) { JS_GetException(ctx); return JS_UNDEFINED; }
    const char *ts = JS_IsString(t) ? JS_ToCString(ctx, t) : NULL;
    bool script = ts && !strcmp(ts, "TrustedScript");
    if (ts) JS_FreeCString(ctx, ts);
    if (!script) return JS_UNDEFINED;
    GCValue vf = JS_GetPropertyStr(ctx, tt, "valueOf");
    GCValue v = JS_IsFunction(ctx, vf) ? JS_Call(ctx, vf, tt, 1, &obj) : JS_UNDEFINED;
    if (JS_IsException(v)) { JS_GetException(ctx); return JS_UNDEFINED; }
    return v;
}

/* (what the realms of this heap share: the origin private file systems, fs.js; gone with the heap) */
static GCValue g_shared_store;
static bool g_shared_made;
void platform_api_reset_shared(void) { g_shared_made = false; bi_reset(); }
/* (the engine snapshot's: the store its realms hold, back with it on a restore, page_engine.c) */
GCValue platform_api_shared_get(void) { return g_shared_made ? g_shared_store : JS_UNDEFINED; }
void platform_api_shared_set(GCValue v) { if (GC_IS_REFERENCE(v)) { g_shared_store = v; g_shared_made = true; } }
int g_idl_worker_shared;     /* (worker_api.c: the worker realm being made is a shared worker's) */
int g_idl_worker_insecure;   /* (and its script's URL no secure context's) */
static void platform_shared_install(JSContextHandle ctx, GCValue global) {
    extern bool g_idl_worker_realm;
    if (!g_shared_made) {
        g_shared_store = JS_NewObject(ctx);
        if (GC_IS_REFERENCE(g_shared_store) && GC_VALUE_GET_HANDLE(g_shared_store) != GC_HANDLE_NULL) gc_add_root(GC_VALUE_GET_HANDLE(g_shared_store));
        g_shared_made = true;
    }
    JS_DefinePropertyValueStr(ctx, global, "__cyberShared", g_shared_store, JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberRealmKind", JS_NewInt32(ctx, !g_idl_worker_realm ? 0 : g_idl_worker_shared == 2 ? 3 : g_idl_worker_shared ? 2 : 1), JS_PROP_CONFIGURABLE);
    if (g_idl_worker_realm && g_idl_worker_insecure) JS_DefinePropertyValueStr(ctx, global, "__cyberWorkerInsecure", JS_TRUE, JS_PROP_CONFIGURABLE);
}

/* ---- lazily installed parts: each a script of interfaces a page seldom uses (WebNN, Web Audio, the IDL bundles).
 * A window gets accessors for their names; the first touch of one runs its script, which puts the real interfaces
 * in their place.  (A cold process otherwise parses and runs them all for every realm: ~2% of a YouTube load.)
 * "nav:x" is navigator.x (on Navigator.prototype); "-x" a stand-in deleted. ---- */
typedef struct { const char **src; const char *label; const char *names; } LazyPart;
static const char *webnn_names_ = "ML MLContext MLGraph MLGraphBuilder MLOperand MLTensor nav:ml";
static const char *idl_apis_names_ =
#include "idl_apis_names.inc"
;
static const char *idl_apis2_names_ =
#include "idl_apis2_names.inc"
;
static const char *idl_apis3_names_ =
#include "idl_apis3_names.inc"
;
static const char *webaudio_names_ =
#include "webaudio_names.inc"
;
static const char *webrtc_names_ =
#include "webrtc_names.inc"
;
static const LazyPart g_lazy[] = {
    { &webnn_js, "<webnn>", NULL }, { &idl_apis_js, "<idl_apis>", NULL }, { &idl_apis2_js, "<idl_apis2>", NULL },
    { &idl_apis3_js, "<idl_apis3>", NULL }, { &webaudio_js, "<webaudio>", NULL },
    { &webrtc_js, "<webrtc>", NULL },
};
static const char *lazy_names(int b) {
    switch (b) { case 0: return webnn_names_; case 1: return idl_apis_names_; case 2: return idl_apis2_names_; case 3: return idl_apis3_names_; case 4: return webaudio_names_; default: return webrtc_names_; }
}
/* (the k-th name of a list, into buf) */
static bool lazy_nth(const char *list, int k, char *buf, size_t cap) {
    const char *p = list;
    for (int i = 0; *p; i++) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if (i == k) { size_t n = (size_t)(e - p); if (n >= cap) n = cap - 1; memcpy(buf, p, n); buf[n] = 0; return n > 0; }
        p = e;
    }
    return false;
}
static GCValue lazy_nav_proto(JSContextHandle ctx, GCValue g) {
    GCValue nav = JS_GetPropertyStr(ctx, g, "navigator");
    return JS_IsObject(nav) ? JS_GetPrototype(ctx, nav) : JS_UNDEFINED;
}
static void lazy_run(JSContextHandle ctx, int b) {
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue done = JS_GetPropertyStr(ctx, g, "__cyberLazyDone");
    int32_t mask = 0;
    if (JS_IsNumber(done)) JS_ToInt32(ctx, &mask, done);
    if (mask & (1 << b)) return;
    JS_DefinePropertyValueStr(ctx, g, "__cyberLazyDone", JS_NewInt32(ctx, mask | (1 << b)), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    /* (the accessors go, then the script defines what they stood for) */
    char nm[96];
    const char *list = lazy_names(b);
    GCValue np = lazy_nav_proto(ctx, g);
    for (int k = 0; lazy_nth(list, k, nm, sizeof nm); k++) {
        if (nm[0] == '-') continue;
        bool nav = !strncmp(nm, "nav:", 4);
        GCValue obj = nav ? np : g;
        if (!JS_IsObject(obj)) continue;
        JSAtom a = JS_NewAtom(ctx, nav ? nm + 4 : nm);
        JS_DeleteProperty(ctx, obj, a, 0);
        JS_FreeAtom(ctx, a);
    }
    if (getenv("CYBER_LAZY_LOG")) fprintf(stderr, "[lazy] %s\n", g_lazy[b].label);
    platform_api_run(ctx, *g_lazy[b].src, g_lazy[b].label, g, g);
}
static GCValue lazy_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int magic) {
    (void)this_val; (void)argc; (void)argv;
    int b = magic >> 12, k = magic & 4095;
    char nm[96];
    if (!lazy_nth(lazy_names(b), k, nm, sizeof nm)) return JS_UNDEFINED;
    if (getenv("CYBER_LAZY_LOG")) fprintf(stderr, "[lazy] get %s\n", nm);
    lazy_run(ctx, b);
    GCValue g = JS_GetGlobalObject(ctx);
    if (!strncmp(nm, "nav:", 4)) { GCValue nav = JS_GetPropertyStr(ctx, g, "navigator"); return JS_IsObject(nav) ? JS_GetPropertyStr(ctx, nav, nm + 4) : JS_UNDEFINED; }
    return JS_GetPropertyStr(ctx, g, nm);
}
static GCValue lazy_set(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int magic) {
    (void)this_val;
    int b = magic >> 12, k = magic & 4095;
    char nm[96];
    if (!lazy_nth(lazy_names(b), k, nm, sizeof nm) || !strncmp(nm, "nav:", 4)) return JS_UNDEFINED;
    lazy_run(ctx, b);
    GCValue g = JS_GetGlobalObject(ctx);
    JS_DefinePropertyValueStr(ctx, g, nm, argc > 0 ? argv[0] : JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    return JS_UNDEFINED;
}
static void lazy_install(JSContextHandle ctx, GCValue global, int b) {
    char nm[96];
    const char *list = lazy_names(b);
    GCValue np = lazy_nav_proto(ctx, global);
    for (int k = 0; lazy_nth(list, k, nm, sizeof nm); k++) {
        bool del = nm[0] == '-', nav = !strncmp(nm, "nav:", 4);
        const char *n = del ? nm + 1 : nav ? nm + 4 : nm;
        GCValue obj = nav ? np : global;
        if (!JS_IsObject(obj)) continue;
        JSAtom a = JS_NewAtom(ctx, n);
        JS_DeleteProperty(ctx, obj, a, 0);
        if (nav) {
            GCValue nv = JS_GetPropertyStr(ctx, global, "navigator");
            if (JS_IsObject(nv)) JS_DeleteProperty(ctx, nv, a, 0);
        }
        if (!del) {
            GCValue get = JS_NewCFunctionMagic(ctx, lazy_get, n, 0, JS_CFUNC_generic_magic, (b << 12) | k);
            GCValue set = nav ? JS_UNDEFINED : JS_NewCFunctionMagic(ctx, lazy_set, n, 1, JS_CFUNC_generic_magic, (b << 12) | k);
            JS_DefinePropertyGetSet(ctx, obj, a, get, set, JS_PROP_CONFIGURABLE | (nav ? JS_PROP_ENUMERABLE : 0));
        }
        JS_FreeAtom(ctx, a);
    }
}
/* __cyberLazyAll(): every lazy part run now (an insecure document: its [SecureContext] names to go, platform_api.js) */
static GCValue js_lazy_all(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    for (int b = 0; b < (int)(sizeof g_lazy / sizeof g_lazy[0]); b++) lazy_run(ctx, b);
    return JS_UNDEFINED;
}
static void lazy_part(JSContextHandle ctx, GCValue global, GCValue window, int b) {
    extern bool g_idl_worker_realm;
    /* (a worker's: at once, its navigator not made yet) */
    if (g_idl_worker_realm || getenv("CYBER_EAGER_APIS")) platform_api_run(ctx, *g_lazy[b].src, g_lazy[b].label, global, window);
    else {
        lazy_install(ctx, global, b);
        if (!b) JS_DefinePropertyValueStr(ctx, global, "__cyberLazyAll", JS_NewCFunction(ctx, js_lazy_all, "__cyberLazyAll", 0), JS_PROP_CONFIGURABLE);
    }
}

/* ---- WebSockets through the network process (http_ws_remote): natives for platform_api.js's WebSocket ---- */
#include "http_download.h"
/* __cyberWsOpen(url, protocols, origin): an id, 0 when there is no network process to ask */
static GCValue js_ws_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const HttpWsRemote *ws = http_ws_remote();
    if (!ws || argc < 3) return JS_NewInt32(ctx, 0);
    const char *u = JS_ToCString(ctx, argv[0]), *p = JS_ToCString(ctx, argv[1]), *o = JS_ToCString(ctx, argv[2]);
    uint32_t id = u && p && o ? ws->open(u, p, o) : 0;
    if (id) http_ws_live_add(1);
    if (u) JS_FreeCString(ctx, u);
    if (p) JS_FreeCString(ctx, p);
    if (o) JS_FreeCString(ctx, o);
    return JS_NewUint32(ctx, id);
}
/* __cyberWsSend(id, opcode, data): data a string (UTF-8) or bytes */
static GCValue js_ws_send(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const HttpWsRemote *ws = http_ws_remote();
    if (!ws || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0; int32_t op = 1;
    http_ws_touch();
    JS_ToUint32(ctx, &id, argv[0]); JS_ToInt32(ctx, &op, argv[1]);
    if (JS_IsString(argv[2])) {
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, argv[2]);
        if (s) { ws->send(id, op, s, n); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    size_t n = 0;
    const uint8_t *b = JS_GetArrayBuffer(ctx, &n, argv[2]);
    if (!b) {
        JS_GetException(ctx);
        size_t off = 0, l = 0, el = 0;
        GCValue ab = JS_GetTypedArrayBuffer(ctx, argv[2], &off, &l, &el);
        if (JS_IsException(ab)) { JS_GetException(ctx); return JS_UNDEFINED; }
        size_t all = 0;
        const uint8_t *p = JS_GetArrayBuffer(ctx, &all, ab);
        if (p && off + l <= all) { b = p + off; n = l; }
    }
    if (b || !n) ws->send(id, op, b ? b : (const uint8_t *)"", n);
    return JS_UNDEFINED;
}
/* __cyberWsClose(id, code (-1: none), reason) */
static GCValue js_ws_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const HttpWsRemote *ws = http_ws_remote();
    if (!ws || argc < 3) return JS_UNDEFINED;
    uint32_t id = 0; int32_t code = -1;
    JS_ToUint32(ctx, &id, argv[0]); JS_ToInt32(ctx, &code, argv[1]);
    size_t n = 0;
    const char *r = JS_ToCStringLen(ctx, &n, argv[2]);
    ws->close(id, code, r ? r : "", r ? n : 0);
    if (r) JS_FreeCString(ctx, r);
    return JS_UNDEFINED;
}
/* __cyberWsPoll(id): its events so far, [kind, code, clean, payload, ...]: open [protocol, extensions], text a string,
 * binary an ArrayBuffer, close and error the reason */
static GCValue js_ws_poll(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const HttpWsRemote *ws = http_ws_remote();
    GCValue out = JS_NewArray(ctx);
    if (!ws || argc < 1) return out;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    int kind, code, clean;
    uint8_t *data;
    size_t n;
    uint32_t k = 0;
    while (k < 4000 && ws->poll(id, &kind, &code, &clean, &data, &n)) {
        GCValue payload;
        if (kind == 1) {
            payload = JS_NewArray(ctx);
            size_t pl = strnlen((const char *)data, n);
            JS_SetPropertyUint32(ctx, payload, 0, JS_NewStringLen(ctx, (const char *)data, pl));
            JS_SetPropertyUint32(ctx, payload, 1, pl < n ? JS_NewStringLen(ctx, (const char *)data + pl + 1, n - pl - 1) : JS_NewString(ctx, ""));
        } else if (kind == 3) payload = JS_NewArrayBufferCopy(ctx, data, n);
        else payload = JS_NewStringLen(ctx, (const char *)data, n);
        free(data);
        JS_SetPropertyUint32(ctx, out, k++, JS_NewInt32(ctx, kind));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewInt32(ctx, code));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewBool(ctx, clean));
        JS_SetPropertyUint32(ctx, out, k++, payload);
    }
    return out;
}
/* __cyberSetCont(v) / __cyberGetCont(): the continuation-preserved value (quickjs.c JS_SetContinuationValue): what
 * the promise jobs made while it is set carry, scheduler.js's task state for scheduler.yield */
static GCValue js_set_cont(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    JS_SetContinuationValue(ctx, argc > 0 ? argv[0] : JS_UNDEFINED);
    return JS_UNDEFINED;
}
static GCValue js_get_cont(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_GetContinuationValue(ctx);
}
/* __cyberNoteUIR(origin): a document of that origin has upgrade-insecure-requests (csp.js) */
static GCValue js_note_uir(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const char *o = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (o) { http_note_uir_origin(o); JS_FreeCString(ctx, o); }
    return JS_UNDEFINED;
}
/* __cyberWsDone(): a socket closed (its close event delivered): no longer pending */
static GCValue js_ws_done(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    if (http_ws_live() > 0) http_ws_live_add(-1);
    return JS_UNDEFINED;
}
/* __cyberCookieList(url): the cookies script at url sees, each field of each (http_download.c "cyber-detail:"), for
 * cookie_store.js; __cyberCookieWrite(url, line): a cookie line from script, as document.cookie writes one */
static GCValue js_cookie_list(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const char *u = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (!u) return JS_NewString(ctx, "");
    size_t ul = strlen(u);
    char *d = (char *)malloc(ul + 14);
    const char *s = NULL;
    if (d) { memcpy(d, "cyber-detail:", 13); memcpy(d + 13, u, ul + 1); s = platform_http_get_cookies_for_document(d); free(d); }
    JS_FreeCString(ctx, u);
    return JS_NewString(ctx, s ? s : "");
}
/* __cyberCookieGen(): http_download.c's count of the jar changes this process knows of */
static GCValue js_cookie_gen(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    extern unsigned long http_doc_cookie_gen(void);
    return JS_NewFloat64(ctx, (double)http_doc_cookie_gen());
}
static GCValue js_cookie_write(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    const char *u = JS_ToCString(ctx, argv[0]);
    const char *l = JS_ToCString(ctx, argv[1]);
    if (u && l) platform_http_set_cookie_for_document(u, l);
    if (u) JS_FreeCString(ctx, u);
    if (l) JS_FreeCString(ctx, l);
    return JS_UNDEFINED;
}
/* __cyberBrotliDecode(ArrayBuffer): [status, ArrayBuffer out, bytes used] (http_download.c http_brotli_decode) */
static GCValue js_brotli_decode(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    extern int http_brotli_decode(const uint8_t *p, size_t n, uint8_t **out, size_t *out_len, size_t *used);
    size_t n = 0;
    uint8_t *p = argc > 0 ? JS_GetArrayBuffer(ctx, &n, argv[0]) : NULL;
    if (!p && JS_HasException(ctx)) JS_GetException(ctx);
    uint8_t *o = NULL;
    size_t ol = 0, used = 0;
    int st = http_brotli_decode(p ? p : (const uint8_t *)"", p ? n : 0, &o, &ol, &used);
    GCValue a = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, a, 0, JS_NewInt32(ctx, st));
    JS_SetPropertyUint32(ctx, a, 1, JS_NewArrayBufferCopy(ctx, o ? o : (const uint8_t *)"", ol));
    JS_SetPropertyUint32(ctx, a, 2, JS_NewFloat64(ctx, (double)used));
    free(o);
    return a;
}
/* __cyberDeflateEncode(format, ArrayBuffer): the whole input compressed, an ArrayBuffer; format 0 deflate-raw,
 * 1 deflate (zlib), 2 gzip.  compression.js's encoder (LZ77 over a 32 KiB window, chains of 64, the fixed
 * Huffman codes) in C, its output byte for byte: Gemini compresses its logs with CompressionStream at each
 * click, ~130 ms of a chat switch's click handler in the JS one. */
typedef struct { uint8_t *out; size_t n, cap; uint32_t buf; int nb; bool fail; } DfW;
static void dfw_byte(DfW *w, uint8_t b) {
    if (w->n == w->cap) {
        size_t nc = w->cap ? w->cap * 2 : 4096;
        uint8_t *no = (uint8_t *)realloc(w->out, nc);
        if (!no) { w->fail = true; return; }
        w->out = no;
        w->cap = nc;
    }
    w->out[w->n++] = b;
}
static void dfw_bits(DfW *w, uint32_t v, int n) {
    w->buf |= v << w->nb;
    w->nb += n;
    while (w->nb >= 8) { dfw_byte(w, (uint8_t)(w->buf & 0xff)); w->buf >>= 8; w->nb -= 8; }
}
static void dfw_rev(DfW *w, uint32_t code, int len) {
    uint32_t r = 0;
    for (int i = 0; i < len; i++) { r = (r << 1) | (code & 1); code >>= 1; }
    dfw_bits(w, r, len);
}
static void dfw_lit(DfW *w, int sym) {
    if (sym < 144) dfw_rev(w, 0x30 + sym, 8);
    else if (sym < 256) dfw_rev(w, 0x190 + sym - 144, 9);
    else if (sym < 280) dfw_rev(w, sym - 256, 7);
    else dfw_rev(w, 0xC0 + sym - 280, 8);
}
static void deflate_raw_fixed(DfW *w, const uint8_t *d, size_t n) {
    static const int LB[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const int LE[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const int DB[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const int DE[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    enum { HASH = 1 << 15 };
    dfw_bits(w, 1, 1);
    dfw_bits(w, 1, 2);
    int32_t *head = (int32_t *)malloc(HASH * sizeof(int32_t));
    int32_t *prev = (int32_t *)calloc(n ? n : 1, sizeof(int32_t));
    if (!head || !prev) { free(head); free(prev); w->fail = true; return; }
    for (int i = 0; i < HASH; i++) head[i] = -1;
#define DF_HASH(i) ((((uint32_t)d[(i)] << 10) ^ ((uint32_t)d[(i) + 1] << 5) ^ d[(i) + 2]) & (HASH - 1))
    size_t i = 0;
    while (i < n && !w->fail) {
        int best = 0, bdist = 0;
        if (i + 2 < n) {
            uint32_t h = DF_HASH(i);
            int32_t j = head[h];
            int chain = 64;
            while (j >= 0 && (int64_t)i - j <= 32768 && chain-- > 0) {
                int l = 0, max = n - i < 258 ? (int)(n - i) : 258;
                while (l < max && d[j + l] == d[i + l]) l++;
                if (l > best) { best = l; bdist = (int)(i - (size_t)j); if (l == max) break; }
                j = prev[j];
            }
            prev[i] = head[h];
            head[h] = (int32_t)i;
        }
        if (best >= 3) {
            int li = 0;
            while (li < 28 && LB[li + 1] <= best) li++;
            dfw_lit(w, 257 + li);
            if (LE[li]) dfw_bits(w, (uint32_t)(best - LB[li]), LE[li]);
            int di = 0;
            while (di < 29 && DB[di + 1] <= bdist) di++;
            dfw_rev(w, (uint32_t)di, 5);
            if (DE[di]) dfw_bits(w, (uint32_t)(bdist - DB[di]), DE[di]);
            for (int k = 1; k < best; k++) {
                size_t p = i + (size_t)k;
                if (p + 2 < n) { uint32_t hh = DF_HASH(p); prev[p] = head[hh]; head[hh] = (int32_t)p; }
            }
            i += (size_t)best;
        } else {
            dfw_lit(w, d[i]);
            i++;
        }
    }
#undef DF_HASH
    dfw_lit(w, 256);
    if (w->nb > 0) dfw_byte(w, (uint8_t)(w->buf & 0xff));
    w->buf = 0; w->nb = 0;
    free(head);
    free(prev);
}
static uint32_t df_crc32(const uint8_t *b, size_t n) {
    static uint32_t t[256];
    static int init;
    if (!init) {
        for (uint32_t k = 0; k < 256; k++) { uint32_t c = k; for (int j = 0; j < 8; j++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[k] = c; }
        init = 1;
    }
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) c = t[(c ^ b[i]) & 0xff] ^ (c >> 8);
    return ~c;
}
static uint32_t df_adler32(const uint8_t *b, size_t n) {
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < n;) {
        size_t m = n - i < 3800 ? n - i : 3800;
        for (; m > 0; m--, i++) { s1 += b[i]; s2 += s1; }
        s1 %= 65521; s2 %= 65521;
    }
    return (s2 << 16) | s1;
}
static GCValue js_deflate_encode(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t fmt = 0;
    if (argc < 2 || JS_ToInt32(ctx, &fmt, argv[0]) < 0) return JS_NULL;
    size_t n = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &n, argv[1]);
    if (!p) { JS_GetException(ctx); if (n) return JS_NULL; p = (uint8_t *)""; n = 0; }
    DfW w = { 0 };
    if (fmt == 1) { dfw_byte(&w, 0x78); dfw_byte(&w, 0x9c); }
    else if (fmt == 2) { static const uint8_t gh[10] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 255 }; for (int i = 0; i < 10; i++) dfw_byte(&w, gh[i]); }
    deflate_raw_fixed(&w, p, n);
    if (fmt == 1) {
        uint32_t a = df_adler32(p, n);
        dfw_byte(&w, (uint8_t)(a >> 24)); dfw_byte(&w, (uint8_t)(a >> 16)); dfw_byte(&w, (uint8_t)(a >> 8)); dfw_byte(&w, (uint8_t)a);
    } else if (fmt == 2) {
        uint32_t c = df_crc32(p, n), sz = (uint32_t)n;
        for (int i = 0; i < 4; i++) dfw_byte(&w, (uint8_t)(c >> (8 * i)));
        for (int i = 0; i < 4; i++) dfw_byte(&w, (uint8_t)(sz >> (8 * i)));
    }
    if (w.fail) { free(w.out); return JS_NULL; }
    GCValue r = JS_NewArrayBufferCopy(ctx, w.out ? w.out : (const uint8_t *)"", w.n);
    free(w.out);
    return r;
}
/* ---- WebCodecs' decoders (webcodecs.js): __cyberCodecSupported(video, codec); __cyberCodecOpen(video, codec,
 * description ArrayBuffer or null, sampleRate, channels): an id, -1 none; __cyberCodecDecode(id, ArrayBuffer or null
 * (flush), pts, duration): its outputs [{pts, duration, width, height | rate, channels, frames, data}], null an error;
 * __cyberCodecClose(id) ---- */
#include "media/media_buffer.h"
#define CODEC_MAX 128
static MediaCodec *g_codecs[CODEC_MAX];
static int g_codec_rr;
static GCValue js_codec_supported(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_FALSE;
    int32_t v = 0;
    JS_ToInt32(ctx, &v, argv[0]);
    const char *c = JS_ToCString(ctx, argv[1]);
    if (!c) { JS_GetException(ctx); return JS_FALSE; }
    bool ok = media_codec_supported(v, c);
    JS_FreeCString(ctx, c);
    return ok ? JS_TRUE : JS_FALSE;
}
static GCValue js_codec_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 5) return JS_NewInt32(ctx, -1);
    int32_t v = 0, rate = 0, ch = 0;
    JS_ToInt32(ctx, &v, argv[0]);
    JS_ToInt32(ctx, &rate, argv[3]);
    JS_ToInt32(ctx, &ch, argv[4]);
    const char *c = JS_ToCString(ctx, argv[1]);
    if (!c) { JS_GetException(ctx); return JS_NewInt32(ctx, -1); }
    size_t n = 0;
    uint8_t *x = JS_IsObject(argv[2]) ? JS_GetArrayBuffer(ctx, &n, argv[2]) : NULL;
    if (!x) { if (JS_IsObject(argv[2])) JS_GetException(ctx); n = 0; }
    int slot = -1;
    for (int i = 0; i < CODEC_MAX && slot < 0; i++) if (!g_codecs[i]) slot = i;
    /* (all taken, by codecs pages never closed: the oldest one goes) */
    if (slot < 0) { slot = g_codec_rr; g_codec_rr = (g_codec_rr + 1) % CODEC_MAX; media_codec_close(g_codecs[slot]); g_codecs[slot] = NULL; }
    MediaCodec *m = slot >= 0 ? media_codec_open(v, c, x, n, rate, ch) : NULL;
    JS_FreeCString(ctx, c);
    if (!m) return JS_NewInt32(ctx, -1);
    g_codecs[slot] = m;
    return JS_NewInt32(ctx, slot);
}
static GCValue js_codec_decode(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t id = -1;
    if (argc < 4 || JS_ToInt32(ctx, &id, argv[0]) || id < 0 || id >= CODEC_MAX || !g_codecs[id]) return JS_NULL;
    double pts = 0, dur = 0;
    JS_ToFloat64(ctx, &pts, argv[2]);
    JS_ToFloat64(ctx, &dur, argv[3]);
    size_t n = 0;
    uint8_t *d = JS_IsObject(argv[1]) ? JS_GetArrayBuffer(ctx, &n, argv[1]) : NULL;
    if (JS_IsObject(argv[1]) && !d) { JS_GetException(ctx); return JS_NULL; }
    static MediaCodecFrame out[32];
    int k = media_codec_decode(g_codecs[id], d ? d : NULL, d ? n : 0, (int64_t)pts, (int64_t)dur, out, 32);
    if (k < 0) return JS_NULL;
    GCValue arr = JS_NewArray(ctx);
    for (int i = 0; i < k; i++) {
        GCValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "pts", JS_NewFloat64(ctx, (double)out[i].pts));
        JS_SetPropertyStr(ctx, o, "duration", JS_NewFloat64(ctx, (double)out[i].duration));
        if (out[i].video) {
            JS_SetPropertyStr(ctx, o, "width", JS_NewInt32(ctx, out[i].width));
            JS_SetPropertyStr(ctx, o, "height", JS_NewInt32(ctx, out[i].height));
        } else {
            JS_SetPropertyStr(ctx, o, "rate", JS_NewInt32(ctx, out[i].rate));
            JS_SetPropertyStr(ctx, o, "channels", JS_NewInt32(ctx, out[i].channels));
            JS_SetPropertyStr(ctx, o, "frames", JS_NewInt32(ctx, out[i].frames));
        }
        JS_SetPropertyStr(ctx, o, "data", JS_NewArrayBufferCopy(ctx, out[i].data ? out[i].data : (const uint8_t *)"", out[i].size));
        media_codec_frame_free(&out[i]);
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i, o);
    }
    return arr;
}
static GCValue js_codec_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t id = -1;
    if (argc < 1 || JS_ToInt32(ctx, &id, argv[0]) || id < 0 || id >= CODEC_MAX || !g_codecs[id]) return JS_UNDEFINED;
    media_codec_close(g_codecs[id]);
    g_codecs[id] = NULL;
    return JS_UNDEFINED;
}
static void ws_natives_install(JSContextHandle ctx, GCValue global) {
    JS_DefinePropertyValueStr(ctx, global, "__cyberCodecSupported", JS_NewCFunction(ctx, js_codec_supported, "__cyberCodecSupported", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCodecOpen", JS_NewCFunction(ctx, js_codec_open, "__cyberCodecOpen", 5), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCodecDecode", JS_NewCFunction(ctx, js_codec_decode, "__cyberCodecDecode", 4), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCodecClose", JS_NewCFunction(ctx, js_codec_close, "__cyberCodecClose", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberBrotliDecode", JS_NewCFunction(ctx, js_brotli_decode, "__cyberBrotliDecode", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberDeflateEncode", JS_NewCFunction(ctx, js_deflate_encode, "__cyberDeflateEncode", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCookieList", JS_NewCFunction(ctx, js_cookie_list, "__cyberCookieList", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCookieGen", JS_NewCFunction(ctx, js_cookie_gen, "__cyberCookieGen", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCookieWrite", JS_NewCFunction(ctx, js_cookie_write, "__cyberCookieWrite", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWsDone", JS_NewCFunction(ctx, js_ws_done, "__cyberWsDone", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberNoteUIR", JS_NewCFunction(ctx, js_note_uir, "__cyberNoteUIR", 1), JS_PROP_CONFIGURABLE);
    /* (installed always: the network process may be set up after this realm; each asks for it when called) */
    JS_DefinePropertyValueStr(ctx, global, "__cyberWsOpen", JS_NewCFunction(ctx, js_ws_open, "__cyberWsOpen", 3), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWsSend", JS_NewCFunction(ctx, js_ws_send, "__cyberWsSend", 3), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWsClose", JS_NewCFunction(ctx, js_ws_close, "__cyberWsClose", 3), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWsPoll", JS_NewCFunction(ctx, js_ws_poll, "__cyberWsPoll", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberSetCont", JS_NewCFunction(ctx, js_set_cont, "__cyberSetCont", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberGetCont", JS_NewCFunction(ctx, js_get_cont, "__cyberGetCont", 0), JS_PROP_CONFIGURABLE);
}

void platform_api_install(JSContextHandle ctx, GCValue global, GCValue window)
{
    ws_natives_install(ctx, global);
    platform_shared_install(ctx, global);
    js_host_can_compile = csp_can_compile;
    js_host_code_like = tt_code_like;
    /* (the engine's own scripts compiled outside builtin_eval: built-ins too, Function.prototype.toString) */
    {
        static const char *const own_[] = { "<frame_window>", "<dom_methods>", "<event-helpers>", "<ce_upgrade>", "<document-all>",
            "<intersection-observer-entry>", "<promise-rejection-event>", "<cross_window>", "<lifecycle>", "<frame_lifecycle>",
            "<object_shown>", "<object_load>", "<ensure_body>", "<fetch-polyfill>", "<image_api>", "<event_path>", "<frame>",
            "<page_transition>", "<wrap_ce>", "<dom_normalize>", "<csp_uir>", "<lq>", "<extract_expr>", "<diag_populated>" };
        for (size_t i_ = 0; i_ < sizeof own_ / sizeof own_[0]; i_++) JS_MarkBuiltinScript(own_[i_]);
    }
    JS_DefinePropertyValueStr(ctx, global, "__cyberFnScripted", JS_NewCFunction(ctx, js_fn_scripted, "__cyberFnScripted", 1), JS_PROP_CONFIGURABLE);
    platform_api_run(ctx, platform_api_js, "<platform_api>", global, window);
    platform_api_run(ctx, streams_js, "<streams>", global, window);
    live_list_install(ctx, global);
    dom_string_map_install(ctx, global);
    traversal_install(ctx, global);
    document_api_install(ctx, global);
    node_namespaces_install(ctx, global);
    event_path_install(ctx, global);
    platform_api_run(ctx, dom_events_js, "<dom_events>", global, window);
    platform_api_run(ctx, form_controls_js, "<form_controls>", global, window);
    platform_api_run(ctx, editing_js, "<editing>", global, window);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWasmCodes", JS_NewCFunction(ctx, js_wasm_codes, "__cyberWasmCodes", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWasmCodesPut", JS_NewCFunction(ctx, js_wasm_codes_put, "__cyberWasmCodesPut", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWasmFactory", JS_NewCFunction(ctx, js_wasm_factory, "__cyberWasmFactory", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWasmCachedFactory", JS_NewCFunction(ctx, js_wasm_cached_factory, "__cyberWasmCachedFactory", 1), JS_PROP_CONFIGURABLE);
    platform_api_run(ctx, wasm_js, "<wasm>", global, window);
    webcrypto_install(ctx, global);
    platform_api_run(ctx, csp_js, "<csp>", global, window);   /* (before webcrypto.js takes __cyberWC: its digests) */
    platform_api_run(ctx, webcrypto_js, "<webcrypto>", global, window);
    platform_api_run(ctx, fetch_js, "<fetch>", global, window);
    platform_api_run(ctx, urlpattern_js, "<urlpattern>", global, window);
    platform_api_run(ctx, sanitizer_js, "<sanitizer>", global, window);
    platform_api_run(ctx, indexeddb_js, "<indexeddb>", global, window);
    platform_api_run(ctx, compression_js, "<compression>", global, window);
    platform_api_run(ctx, websocketstream_js, "<websocketstream>", global, window);
    platform_api_run(ctx, cssom_js, "<cssom>", global, window);
    platform_api_run(ctx, geometry_js, "<geometry>", global, window);
    platform_api_run(ctx, typed_om_js, "<typed_om>", global, window);
    platform_api_run(ctx, svg_dom_js, "<svg_dom>", global, window);
    anim_api_install(ctx, global);
    platform_api_run(ctx, web_animations_js, "<web_animations>", global, window);
    platform_api_run(ctx, canvas_api_js, "<canvas_api>", global, window);
    platform_api_run(ctx, reflect_table_js, "<reflect_table>", global, window);
    platform_api_run(ctx, reflect_js, "<reflect>", global, window);
    platform_api_run(ctx, xpath_js, "<xpath>", global, window);
    platform_api_run(ctx, xslt_js, "<xslt>", global, window);
    platform_api_run(ctx, webcodecs_js, "<webcodecs>", global, window);
    lazy_part(ctx, global, window, 0);
    platform_api_run(ctx, fs_js, "<fs>", global, window);
    platform_api_run(ctx, trusted_types_js, "<trusted_types>", global, window);
    platform_api_run(ctx, weblocks_js, "<weblocks>", global, window);
    platform_api_run(ctx, cache_storage_js, "<cache_storage>", global, window);
    platform_api_run(ctx, sw_js, "<sw>", global, window);
    platform_api_run(ctx, cookie_store_js, "<cookie_store>", global, window);
    platform_api_run(ctx, smil_js, "<smil>", global, window);
    platform_api_run(ctx, importmap_js, "<importmap>", global, window);
    { extern void using_api_install(JSContextHandle ctx, GCValue global); using_api_install(ctx, global); }
    { extern void realm_api_install(JSContextHandle ctx, GCValue global); realm_api_install(ctx, global); }
    platform_api_run(ctx, es_extras_js, "<es_extras>", global, window);
    { extern void icu_api_install(JSContextHandle ctx, GCValue global); icu_api_install(ctx, global); }
    platform_api_run(ctx, intl_js, "<intl>", global, window);
    platform_api_run(ctx, temporal_js, "<temporal>", global, window);
    platform_api_run(ctx, ai_js, "<ai>", global, window);
    platform_api_run(ctx, storage_buckets_js, "<storage_buckets>", global, window);
    platform_api_run(ctx, webmcp_js, "<webmcp>", global, window);
    platform_api_run(ctx, scheduler_js, "<scheduler>", global, window);
    platform_api_run(ctx, misc_apis_js, "<misc_apis>", global, window);
    platform_api_run(ctx, reporting_js, "<reporting>", global, window);
    platform_api_run(ctx, permissions_policy_js, "<permissions_policy>", global, window);
    lazy_part(ctx, global, window, 1);
    lazy_part(ctx, global, window, 2);
    lazy_part(ctx, global, window, 3);
    lazy_part(ctx, global, window, 4);
    lazy_part(ctx, global, window, 5);
    dom_token_list_install(ctx, global, window);
    url_hyperlinks_install(ctx, global);
    webgpu_api_install(ctx, global, window);
    worker_api_install(ctx, global);
    /* (last: the shapes of what the rest installed) */
    idl_shape_apply(ctx, global);
    platform_api_run(ctx, idl_fixups_js, "<idl_fixups>", global, window);
}
