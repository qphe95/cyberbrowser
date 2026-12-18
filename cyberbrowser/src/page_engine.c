/*
 * page_engine.c - the page engine (page_engine.h): the JS runtime and the
 * browser APIs, loading a page and running its scripts and event loop, and
 * laying it out into frames.
 */
#include "cyber_env.h"
#include "det_clock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

#include "platform.h"
#include "quickjs.h"
#include "quickjs_gc_unified.h"
#include "browser_api_impl.h"
#include "browser_api_impl_types.h"
#include "browser_api_impl_internal.h"
#include "js_quickjs.h"
#include "http_download.h"
#include "url_utils.h"
#include "html_dom.h"
#include "css_parser.h"
#include "css_layout.h"
#include "display_list.h"
#include "font_registry.h"
#include "css_props.h"
#include "text_shaper.h"
#include "image_cache.h"
#include "browser/image_api.h"
#include "browser/layout_api.h"
#include "css_anim.h"
#include "cyber_profile.h"
#include "cyber_sampler.h"
#include "dom_store.h"
#include "dom_snapshot.h"
#include "dom_js.h"
#include "code_cache.h"


#include "session_state.h"
#include "html_media_extract.h"
#include "dom_fetch.h"
#include "url_whatwg.h"
#include "import_map.h"

int timer_process_due(JSContextHandle ctx);
int scheduler_process_tasks(JSContextHandle ctx);
void timer_set_idle_deadline(unsigned long long deadline_ms);
unsigned long long timer_next_due_ms(void);
void platform_sleep_ms(unsigned int ms);

#include "page_engine.h"
#include "browser/canvas2d.h"

extern const char *g_cyber_start_url;

static PageHooks g_hooks;

static void page_mark(const char *what) {
    if (g_hooks.mark) g_hooks.mark(what);
}

/* ============================================================================
 * ES module loader
 *
 * YouTube's modern app lazy-loads page-specific component modules via dynamic
 * import() of chunk URLs.  QuickJS calls the host module normalize/loader
 * hooks registered here to resolve and fetch those chunks.  Without them
 * every import() fails with "could not load module", so watch-page components
 * (ytd-watch-flexy, yt-formatted-string, ...) are never registered.
 * ============================================================================ */

/* Resolve a module specifier against the page origin into an absolute URL.
 * Handles absolute URLs, scheme-relative (//host), root-absolute (/path), and
 * relative (path) specifiers.  Returns a malloc'd string (caller frees). */
static char *cyber_module_resolve(const char *base, const char *specifier)
{
    if (!specifier || !specifier[0]) return NULL;
    /* (a data: URL script: the document's URL is the base, a data: URL being no base for a path) */
    if (base && !strncasecmp(base, "data:", 5)) base = g_cyber_start_url;

    /* The page's <script type="importmap"> mappings come first. */
    char *mapped = import_map_resolve(specifier, (base && url_has_scheme(base)) ? base : g_cyber_start_url);
    if (mapped) return mapped;

    /* Absolute URL (http://, https://, or any scheme:) — use as-is. */
    if (url_has_scheme(specifier)) return strdup(specifier);

    /* "./x", "../x" and "/x" resolve against the importing module's URL. */
    if (specifier[0] == '.' || (specifier[0] == '/' && specifier[1] != '/')) {
        const char *b = (base && url_has_scheme(base)) ? base : g_cyber_start_url;
        char *abs = b ? wurl_resolve(b, specifier) : NULL;
        if (abs) return abs;
    }

    /* Determine the origin from the base URL. */
    char origin[512] = "";
    const char *src = (base && base[0]) ? base : g_cyber_start_url;
    if (src) {
        const char *scheme = strstr(src, "://");
        if (scheme) {
            const char *host = scheme + 3;
            const char *slash = strchr(host, '/');
            size_t origin_len = slash ? (size_t)(slash - src) : strlen(src);
            if (origin_len >= sizeof(origin)) origin_len = sizeof(origin) - 1;
            memcpy(origin, src, origin_len);
            origin[origin_len] = '\0';
        }
    }
    if (!origin[0]) {
        /* No origin discoverable; fall back to the specifier verbatim. */
        return strdup(specifier);
    }

    /* Scheme-relative (//host/...) → prepend "https:". */
    if (specifier[0] == '/' && specifier[1] == '/') {
        size_t n = strlen(specifier) + 8;
        char *out = (char *)malloc(n);
        if (out) snprintf(out, n, "https:%s", specifier);
        return out;
    }
    /* Root-absolute (/path) → origin + path. */
    if (specifier[0] == '/') {
        size_t n = strlen(origin) + strlen(specifier) + 1;
        char *out = (char *)malloc(n);
        if (out) snprintf(out, n, "%s%s", origin, specifier);
        return out;
    }
    /* Relative (path) → origin + "/" + path.  (Coarse but adequate for
     * chunk specifiers that are already effectively absolute.) */
    size_t n = strlen(origin) + strlen(specifier) + 2;
    char *out = (char *)malloc(n);
    if (out) snprintf(out, n, "%s/%s", origin, specifier);
    return out;
}

/* JSModuleNormalizeFunc: return the canonical (absolute URL) module name as a
 * GCValue string. */
static GCValue cyber_module_normalize(JSContextHandle ctx, const char *module_base_name,
                                      const char *module_name, void *opaque)
{
    (void)opaque;
    /* A frame's import: through the frame's own import map (importmap.js, the realm's), the
     * C one (import_map.c) being the page's only -- a frame's <script type="importmap"> is
     * not in it, and the newsletter form electrek.co frames (beehiiv's, Rails importmap)
     * fetched "/application" for its import "application", a 404. */
    extern bool frame_api_is_frame_realm(JSContextHandle ctx);
    if (module_name && module_name[0] && frame_api_is_frame_realm(ctx)) {
        GCValue g = JS_GetGlobalObject(ctx);
        GCValue fn = JS_GetPropertyStr(ctx, g, "__cyberResolveModule");
        if (JS_IsFunction(ctx, fn)) {
            GCValue base = JS_UNDEFINED;
            if (module_base_name && url_has_scheme(module_base_name) && strncasecmp(module_base_name, "data:", 5))
                base = JS_NewString(ctx, module_base_name);
            else {
                GCValue doc = JS_GetPropertyStr(ctx, g, "document");
                if (JS_IsObject(doc)) base = JS_GetPropertyStr(ctx, doc, "baseURI");
                if (JS_IsException(base)) { JS_GetException(ctx); base = JS_UNDEFINED; }
            }
            if (JS_IsString(base)) {
                GCValue args[2] = { JS_NewString(ctx, module_name), base };
                GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
                if (JS_IsString(r)) return r;
                if (JS_IsException(r)) JS_GetException(ctx);   /* (no mapping it knows: resolved as before) */
            }
        }
    }
    char *resolved = cyber_module_resolve(module_base_name, module_name);
    if (!resolved) {
        JS_ThrowTypeError(ctx, "could not normalize module '%s'", module_name);
        return JS_EXCEPTION;
    }
    GCValue ret = JS_NewString(ctx, resolved);
    free(resolved);
    return ret;
}

/* (an import's type attribute, from the attributes as JSON: "" none, else its value in buf) */
static const char *module_attr_type(const char *json, char *buf, size_t cap)
{
    buf[0] = 0;
    const char *t = json ? strstr(json, "\"type\"") : NULL;
    if (!t) return buf;
    t = strchr(t + 6, ':');
    if (!t) return buf;
    t++;
    while (*t == ' ') t++;
    if (*t != '"') return buf;
    t++;
    size_t n = 0;
    while (t[n] && t[n] != '"' && n + 1 < cap) { buf[n] = t[n]; n++; }
    buf[n] = 0;
    return buf;
}

/* JSModuleCheckSupportedImportAttributes: only "type", and only json, css or text */
static BOOL cyber_module_check_attrs(JSContextHandle ctx, const char *json)
{
    if (!json) return 0;
    int keys = 0;
    for (const char *p = json; (p = strchr(p, '"')); ) {
        const char *e = strchr(p + 1, '"');
        if (!e) break;
        const char *after = e + 1;
        while (*after == ' ') after++;
        if (*after == ':') { keys++; if (e - p - 1 != 4 || strncmp(p + 1, "type", 4)) { JS_ThrowSyntaxError(ctx, "Unsupported import attribute"); return -1; } }
        p = e + 1;
    }
    char ty[32];
    module_attr_type(json, ty, sizeof ty);
    if (!keys || !ty[0]) return 0;
    if (!strcmp(ty, "json") || !strcmp(ty, "css") || !strcmp(ty, "text")) return 0;
    JS_ThrowTypeError(ctx, "\"%s\" is not a valid module type.", ty);
    return -1;
}

static JSModuleDefHandle cyber_module_loader(JSContextHandle ctx, const char *module_name, void *opaque);
int dom_csp_check(JSContextHandle ctx, const char *kind, const char *url, GCValue el, int flags);
bool dom_csp_fetch(JSContextHandle ctx, const char *kind, GCValue el, int flags, const char *url, HttpBuffer *out, char *err, size_t errlen);

/* (an HTTP token code point) */
static bool mime_token_char(unsigned char c)
{
    return c > 0x20 && c < 0x7f && !strchr("\"(),/:;<=>?@[\\]{}", c);
}
/* (a response's MIME type essence, lowercased, from its header block: "" none, "?" one that doesn't parse) */
static void module_mime(const HttpBuffer *b, char *out, size_t cap)
{
    out[0] = 0;
    const char *h = b->headers;
    if (!h) return;
    for (const char *p = h; *p; ) {
        const char *eol = strstr(p, "\n");
        size_t L = eol ? (size_t)(eol - p) : strlen(p);
        if (L > 13 && !strncasecmp(p, "content-type:", 13)) {
            const char *v = p + 13;
            while (*v == ' ' || *v == '\t') v++;
            size_t n = 0;
            while (v < p + L && *v != ';' && *v != '\r' && n + 1 < cap) { out[n++] = (char)tolower((unsigned char)*v); v++; }
            while (n && (out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
            out[n] = 0;
            /* (type "/" subtype, both tokens) */
            char *sl = strchr(out, '/');
            bool ok = sl && sl > out && sl[1];
            for (char *c = out; ok && *c; c++) if (c != sl && !mime_token_char((unsigned char)*c)) ok = false;
            if (!ok && cap > 1) { out[0] = '?'; out[1] = 0; }
        }
        if (!eol) break;
        p = eol + 1;
    }
}
/* (JSON MIME type: application/json, text/json, or a subtype ending +json) */
static bool module_mime_json(const char *m)
{
    if (!strcmp(m, "application/json") || !strcmp(m, "text/json")) return true;
    size_t n = strlen(m);
    const char *sl = strchr(m, '/');
    return sl && sl > m && n > 5 && !strcmp(m + n - 5, "+json") && (size_t)(m + n - 5 - sl) > 1;
}

/* (bytes as a JS string literal: quoted, escaped) */
static char *module_js_string(const char *s, size_t n)
{
    char *o = (char *)malloc(n * 6 + 3);
    if (!o) return NULL;
    size_t k = 0;
    o[k++] = '"';
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { o[k++] = '\\'; o[k++] = (char)c; }
        else if (c < 0x20) { k += (size_t)sprintf(o + k, "\\u%04x", c); }
        else if (c == 0xE2 && i + 2 < n && (unsigned char)s[i + 1] == 0x80 && ((unsigned char)s[i + 2] == 0xA8 || (unsigned char)s[i + 2] == 0xA9)) {
            k += (size_t)sprintf(o + k, "\\u%04x", (unsigned char)s[i + 2] == 0xA8 ? 0x2028 : 0x2029); i += 2;
        }
        else o[k++] = (char)c;
    }
    o[k++] = '"';
    o[k] = 0;
    return o;
}

/* (a blob: URL's bytes for a module, while it is registered: as a fetch's body, no headers) */
static bool module_blob_fetch(JSContextHandle ctx, const char *url, HttpBuffer *buffer)
{
    if (strncmp(url, "blob:", 5)) return false;
    GCValue reg = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__blobRegistry");
    if (!JS_IsObject(reg)) return false;
    GCValue have = JS_GetPropertyStr(ctx, reg, url);
    if (JS_IsUndefined(have) || JS_IsNull(have)) return false;
    extern bool image_cache_blob_bytes(const char *url, uint8_t **out, size_t *n);
    uint8_t *b = NULL;
    size_t n = 0;
    if (!image_cache_blob_bytes(url, &b, &n) || !b) return false;
    memset(buffer, 0, sizeof *buffer);
    buffer->data = (char *)realloc(b, n + 1);
    if (!buffer->data) { free(b); return false; }
    buffer->data[n] = 0;
    buffer->size = n;
    return true;
}

/* (a module's fetch: a module worker's credentials mode decides its cookies, worker_api.c) */
extern bool worker_module_nocred(JSContextHandle ctx, const char *url);
static bool module_get(JSContextHandle ctx, const char *url, HttpBuffer *buf, char *err, size_t errlen) {
    if (worker_module_nocred(ctx, url)) { const char *hs[1] = { "Cookie:" }; return http_get_to_memory_with_headers(url, hs, 1, buf, err, errlen); }
    return http_get_to_memory(url, buf, err, errlen);
}

/* JSModuleLoaderFunc2: a JSON, CSS or text module (import ... with { type }) made a module whose
 * default export is the parsed value, a constructed style sheet or the text; the rest as before. */
static JSModuleDefHandle cyber_module_loader2(JSContextHandle ctx, const char *module_name, const char *attrs, void *opaque)
{
    char ty[32];
    module_attr_type(attrs, ty, sizeof ty);
    if (!ty[0]) return cyber_module_loader(ctx, module_name, opaque);
    /* (its module map entry's name, URL \x01 type (quickjs.c): the URL to fetch is before it) */
    static __thread char urlb[8192];
    const char *url = module_name, *sep = strchr(module_name, '\x01');
    if (sep && (size_t)(sep - module_name) < sizeof urlb) { memcpy(urlb, module_name, (size_t)(sep - module_name)); urlb[sep - module_name] = 0; url = urlb; }
    HttpBuffer buffer = {0};
    char err[256] = {0};
    bool blob_ = !strncmp(url, "blob:", 5);
    if (blob_ && !module_blob_fetch(ctx, url, &buffer)) {
        JS_ThrowTypeError(ctx, "Failed to fetch dynamically imported module: %s", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    if (!blob_ && !url_is_network_url(url)) {
        JS_ThrowReferenceError(ctx, "module '%s' is not a network URL", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    /* (the Accept header the module type asks for, HTML "fetch a single module script") */
    const char *acc = !strcmp(ty, "json") ? "Accept: application/json,*/*;q=0.5" : !strcmp(ty, "css") ? "Accept: text/css,*/*;q=0.1" :
                      "Accept: text/plain,*/*;q=0.5";
    extern void http_next_accept(const char *a);
    /* (Content Security Policy: a JSON module is connect-src's, a CSS one style-src's) */
    int csp = blob_ ? 1 : dom_csp_check(ctx, !strcmp(ty, "css") ? "style" : !strcmp(ty, "json") ? "connect" : "script", url, JS_NULL, 0);
    if (!csp) {
        JS_ThrowTypeError(ctx, "Failed to fetch module '%s': blocked by Content Security Policy", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    if (!blob_) { http_next_accept(acc); http_note_url_destination(url, !strcmp(ty, "css") ? "style:cors" : !strcmp(ty, "json") ? "json:cors" : "script:cors"); }
    if (!blob_ && csp == 2) {
        if (!dom_csp_fetch(ctx, !strcmp(ty, "css") ? "style" : !strcmp(ty, "json") ? "connect" : "script", JS_NULL, 0, url, &buffer, err, sizeof err) || !buffer.data) {
            http_free_buffer(&buffer);
            JS_ThrowTypeError(ctx, "could not fetch module '%s'", url);
            return (JSModuleDefHandle)(GC_HANDLE_NULL);
        }
    } else if (!blob_ && (!module_get(ctx, url, &buffer, err, sizeof(err)) || !buffer.data)) {
        if (buffer.data) free(buffer.data);
        JS_ThrowTypeError(ctx, "could not fetch module '%s'", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    {
        char mime[128];
        module_mime(&buffer, mime, sizeof mime);
        bool bad = mime[0] && ((!strcmp(ty, "json") && !module_mime_json(mime)) || (!strcmp(ty, "css") && strcmp(mime, "text/css")));
        if (bad) {
            free(buffer.data);
            if (buffer.headers) free(buffer.headers);
            JS_ThrowTypeError(ctx, "Failed to load module script: the server responded with a MIME type of \"%s\".", mime);
            return (JSModuleDefHandle)(GC_HANDLE_NULL);
        }
        if (buffer.headers) { free(buffer.headers); buffer.headers = NULL; }
    }
    const char *body = buffer.data;
    size_t len = buffer.size;
    if (len >= 3 && (unsigned char)body[0] == 0xEF && (unsigned char)body[1] == 0xBB && (unsigned char)body[2] == 0xBF) { body += 3; len -= 3; }   /* (UTF-8 decoding drops a BOM) */
    char *lit = module_js_string(body, len);
    free(buffer.data);
    if (!lit) { JS_ThrowOutOfMemory(ctx); return (JSModuleDefHandle)(GC_HANDLE_NULL); }
    size_t cap = strlen(lit) + 128;
    char *src = (char *)malloc(cap);
    if (!src) { free(lit); JS_ThrowOutOfMemory(ctx); return (JSModuleDefHandle)(GC_HANDLE_NULL); }
    if (!strcmp(ty, "json")) snprintf(src, cap, "export default JSON.parse(%s);", lit);
    else if (!strcmp(ty, "css")) snprintf(src, cap, "const s = new CSSStyleSheet(); s.replaceSync(%s); export default s;", lit);
    else snprintf(src, cap, "export default %s;", lit);
    free(lit);
    GCValue mv = JS_Eval(ctx, src, strlen(src), module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    free(src);
    if (JS_IsException(mv)) return (JSModuleDefHandle)(GC_HANDLE_NULL);
    JSModuleDefHandle m = JS_VALUE_GET_MODULE_HANDLE(mv);
    if (SAFE_VALID(m)) js_quickjs_set_module_url(ctx, m, url);
    return m;
}

/* JSModuleLoaderFunc: fetch the module source over HTTP and compile it as an
 * ES module.  Returns the module definition handle (or null on failure). */
/* (CYBER_LOAD_TRACE: each module's fetch and compile) */
static JSModuleDefHandle cyber_module_loader_traced(JSContextHandle ctx, const char *module_name, const char *attrs, void *opaque)
{
    extern double page_load_trace_clock(void);
    double t0 = page_load_trace_clock();
    JSModuleDefHandle m = cyber_module_loader2(ctx, module_name, attrs, opaque);
    if (t0 > 0.0) fprintf(stderr, "[load-trace] %.1f module %.100s: %.1f ms\n", t0, module_name, page_load_trace_clock() - t0);
    return m;
}

static JSModuleDefHandle cyber_module_loader(JSContextHandle ctx, const char *module_name,
                                             void *opaque)
{
    (void)opaque;
    const char *url = module_name;

    HttpBuffer buffer = {0};
    char err[256] = {0};
    /* (a blob: URL, while registered: its bytes) */
    bool blob_ = !strncmp(url, "blob:", 5);
    if (blob_ && !module_blob_fetch(ctx, url, &buffer)) {
        JS_ThrowTypeError(ctx, "Failed to fetch dynamically imported module: %s", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    /* Only http(s) URLs can be fetched; bare names can't be loaded. */
    if (!blob_ && !url_is_network_url(url)) {
        JS_ThrowReferenceError(ctx, "module '%s' is not a network URL", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }

    /* (Content Security Policy: a URL it blocks is not fetched, a TypeError as a failed fetch) */
    int csp = blob_ ? 1 : dom_csp_check(ctx, "script", url, JS_NULL, 0);
    if (!csp) {
        JS_ThrowTypeError(ctx, "Failed to fetch module '%s': blocked by Content Security Policy", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    if (!blob_) http_note_url_destination(url, "script:cors");
    bool ok = blob_ || (csp == 2 ? dom_csp_fetch(ctx, "script", JS_NULL, 0, url, &buffer, err, sizeof err)
                                 : module_get(ctx, url, &buffer, err, sizeof(err)));
    /* (an empty module is one) */
    if (ok && !buffer.data) { buffer.data = (char *)calloc(1, 1); buffer.size = 0; }
    if (!ok || !buffer.data) {
        platform_log(LOG_LEVEL_WARN, "module_loader", "Failed to fetch module %s: %s",
                     url, err[0] ? err : "unknown");
        if (buffer.data) free(buffer.data);
        /* (a fetch that failed: a TypeError, HTML 8.1.4.2's "fetch a single module script" null) */
        JS_ThrowTypeError(ctx, "could not fetch module '%s'", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }

    platform_log(LOG_LEVEL_INFO, "module_loader", "Loaded module %s (%zu bytes)", url, buffer.size);
    /* (a module script: a JavaScript MIME type, strictly) */
    {
        extern int html_script_type_kind(const char *type, const char *lang);
        char mime[128];
        module_mime(&buffer, mime, sizeof mime);
        if (buffer.headers) { free(buffer.headers); buffer.headers = NULL; }
        if (mime[0] && html_script_type_kind(mime, NULL) != 1) {
            free(buffer.data);
            JS_ThrowTypeError(ctx, "Failed to load module script: the server responded with a non-JavaScript MIME type of \"%s\".", mime);
            return (JSModuleDefHandle)(GC_HANDLE_NULL);
        }
    }

    if (CYBER_ENV(CYBER_T_DUMP_SCRIPTS)) {
        static int module_dump_idx = 0;
        char dump_name[64];
        snprintf(dump_name, sizeof(dump_name), "exec_module_%d.js", module_dump_idx++);
        FILE *df = fopen(dump_name, "wb");
        if (df) {
            fwrite(buffer.data, 1, buffer.size, df);
            fclose(df);
        }
        platform_log(LOG_LEVEL_INFO, "module_loader", "Dumped module to %s url=%s", dump_name, url);
    }

    /* Compile the source as a module (only: the importer links and evaluates
     * the whole graph).  JS_Eval registers it and returns a JS_TAG_MODULE
     * value whose handle we extract and return. */
    /* (the bytecode an earlier load saved, of this URL and source: code_cache.h) */
    GCValue mv = blob_ ? JS_UNDEFINED : code_cache_lookup_module(ctx, buffer.data, buffer.size, url);
    if (JS_IsUndefined(mv))
        mv = JS_Eval(ctx, buffer.data, buffer.size, url,
                     JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY |
                     (cyber_getenv("CYBER_LAZY") && cyber_getenv("CYBER_LAZY")[0] == '0' ? JS_EVAL_FLAG_NO_LAZY : 0));
    free(buffer.data);
    if (JS_IsException(mv)) {
        GCValue exc = JS_GetException(ctx);
        const char *es = JS_ToCString(ctx, exc);
        platform_log(LOG_LEVEL_WARN, "module_loader", "Module eval error for %s: %s",
                     url, es ? es : "?");
        if (es) JS_FreeCString(ctx, es);
        /* (its parse error, as it is: the module script's error to rethrow) */
        JS_Throw(ctx, exc);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }

    JSModuleDefHandle m = JS_VALUE_GET_MODULE_HANDLE(mv);
    if (SAFE_VALID(m)) js_quickjs_set_module_url(ctx, m, url);
    if (!SAFE_VALID(m)) {
        platform_log(LOG_LEVEL_WARN, "module_loader", "Module %s did not produce a def", url);
        JS_ThrowReferenceError(ctx, "module '%s' produced no definition", url);
        return (JSModuleDefHandle)(GC_HANDLE_NULL);
    }
    return m;
}

static JSRuntimeHandle g_rt = GC_HANDLE_NULL;
static JSContextHandle g_ctx = GC_HANDLE_NULL;
static GCValue g_global = GC_UNDEFINED_INIT;

/* Interrupt handler for the bounded customElements.upgrade pass. */
struct upgrade_timeout_state { struct timespec start; double limit; };
static int upgrade_timeout_handler(JSRuntimeHandle rt, void *opaque) {
    (void)rt;
    struct upgrade_timeout_state *uts = (struct upgrade_timeout_state *)opaque;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double elapsed = (now.tv_sec - uts->start.tv_sec) +
                     (now.tv_nsec - uts->start.tv_nsec) / 1e9;
    return elapsed > uts->limit ? 1 : 0;
}

static bool page_quiet(void);
uint64_t gc_os_now_ns(void);

/* ---- Engine snapshot ----
 * The runtime and context a setup makes (init_browser_api_impl: the browser
 * APIs, about 7 ms) are the same for every document of an origin: the third
 * setup in a process is kept (JS_SnapshotTake, with the DOM store's nodes it
 * made and the few statics it sets), and each later reset for the same origin
 * puts it back (JS_SnapshotRestore) in place of freeing the runtime and
 * making another.  CYBER_SNAPSHOT=0: off. */
NodeId frame_api_main_doc(void);
void frame_api_set_main_doc(NodeId doc);
extern NodeId g_dom_document;
extern NodeId g_dom_index_root;
extern uint64_t g_dom_layout_requests;
uint64_t g_frame_built_n, g_frame_built_req;   /* (frame_api_resize_tick: page_frame_box_info) */
static unsigned g_inits;            /* init_browser_context calls */
static bool g_snap_taking, g_snap_failed;
static char g_next_origin[256], g_snap_origin[256];
static struct {
    bool have;
    GCValue global;
    NodeId doc, index_root, main_doc;
    int needs_layout;
    GCValue shared;             /* (platform_api.c: the realms' shared store) */
    GCHandle bi[48];            /* (platform_api.c: the engine scripts' bytecode, read once a heap) */
} g_esnap;

static bool snap_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CYBER_SNAPSHOT");
        on = !(e && e[0] == '0');
    }
    return on;
}

void page_engine_set_next_url(const char *url) {
    /* (the origin: scheme://host:port, or the scheme alone) */
    size_t n = 0;
    const char *p = url ? strstr(url, "://") : NULL;
    if (p) {
        const char *e = strchr(p + 3, '/');
        n = e ? (size_t)(e - url) : strlen(url);
    } else if (url && (p = strchr(url, ':'))) {
        n = (size_t)(p - url) + 1;
    }
    if (n >= sizeof g_next_origin) n = sizeof g_next_origin - 1;
    memcpy(g_next_origin, url ? url : "", n);
    g_next_origin[n] = 0;
}

static void engine_snap_take(void) {
    if (!JS_SnapshotTake(g_rt, g_ctx) || (!dom_store_snap_take() && (fprintf(stderr, "[snapshot] not taken: DOM nodes\n"), 1))) {
        g_snap_failed = true;
        fprintf(stderr, "[engine] snapshot not kept\n");
        return;
    }
    g_esnap.global = g_global;
    g_esnap.doc = g_dom_document;
    g_esnap.index_root = g_dom_index_root;
    g_esnap.main_doc = frame_api_main_doc();
    g_esnap.needs_layout = g_dom_needs_layout;
    { extern GCValue platform_api_shared_get(void); g_esnap.shared = platform_api_shared_get(); }
    { extern void platform_api_bi_get(GCHandle *out, int n, JSRuntimeHandle *rt); JSRuntimeHandle bi_rt_; platform_api_bi_get(g_esnap.bi, 48, &bi_rt_); }
    snprintf(g_snap_origin, sizeof g_snap_origin, "%s", g_next_origin);
    g_esnap.have = true;
    if (getenv("CYBER_TAB_CPU")) fprintf(stderr, "[engine] snapshot kept for %s\n", g_snap_origin);
}

/* After JS_SnapshotRestore: what a setup leaves outside the heap. */
static void engine_snap_restored(JSRuntimeHandle rt, JSContextHandle ctx) {
    extern JSRuntimeHandle g_js_runtime;
    extern JSContextHandle g_js_context;
    extern void anim_api_init(void);
    g_rt = rt;
    g_ctx = ctx;
    g_global = g_esnap.global;
    g_js_runtime = rt;
    g_js_context = ctx;
    { extern int (*cyber_sampler_js_frames)(char *buf, int n); extern int js_sample_frames_hook(char *buf, int n);
      if (getenv("CYBER_SAMPLE_JS")) cyber_sampler_js_frames = js_sample_frames_hook; }
    { extern void dom_wrap_engine_reset(JSContextHandle ctx); dom_wrap_engine_reset(ctx); }
    dom_store_snap_restore();
    g_dom_document = g_esnap.doc;
    g_dom_index_root = g_esnap.index_root;
    frame_api_set_main_doc(g_esnap.main_doc);
    g_dom_needs_layout = g_esnap.needs_layout;
    { extern void platform_api_shared_set(GCValue v); platform_api_shared_set(g_esnap.shared); }
    { extern void platform_api_bi_set(const GCHandle *in, int n, JSRuntimeHandle rt); platform_api_bi_set(g_esnap.bi, 48, rt); }
    g_dom_layout_requests++;
    display_list_highlights_set(NULL, NULL, 0, NULL, 0);
    html_mirror_forget();   /* (its root's id may be the last document's) */
    { extern NodeId g_dom_focused; g_dom_focused = DOM_NULL; }   /* (the last page's focused node: an id that aliases) */
    anim_api_init();
    g_inits++;
}

static bool init_browser_context(void) {
    g_inits++;
    if (snap_enabled() && !g_esnap.have && !g_snap_failed && g_inits >= 3) {
        g_snap_taking = true;
        JS_SnapshotPrepare(1);
    }
    if (!gc_init()) {
        printf("FATAL: gc_init() failed\n");
        return false;
    }

    g_rt = JS_NewRuntime();
    if (!SAFE_VALID(g_rt)) {
        printf("FATAL: JS_NewRuntime() failed\n");
        return false;
    }
    /* QuickJS defaults to a 1 MB JS stack (about 760 nested calls here);
     * real pages (YouTube's Polymer) recurse deeper than that. */
    JS_SetMaxStackSize(g_rt, js_stack_budget());

    /* Register the ES module loader so dynamic import() can fetch YouTube's
     * lazily-loaded component chunks over HTTP. */
    JS_SetModuleLoaderFunc2(g_rt, cyber_module_normalize, cyber_module_loader_traced, cyber_module_check_attrs, NULL);
    /* (import(): a task, as a browser's fetch is; CYBER_IMPORT_TASK=0: a job of the script that asked) */
    {
        extern bool (*js_host_queue_task)(JSContextHandle ctx, GCValue fn);
        extern bool timer_queue_task(JSContextHandle ctx, GCValue fn);
        const char *it = cyber_getenv("CYBER_IMPORT_TASK");
        extern JSRuntimeHandle js_host_queue_task_rt;
        js_host_queue_task = it && it[0] == '0' ? NULL : timer_queue_task;
        js_host_queue_task_rt = g_rt;
    }

    g_ctx = JS_NewContext(g_rt);
    if (!SAFE_VALID(g_ctx)) {
        printf("FATAL: JS_NewContext() failed\n");
        JS_FreeRuntime(g_rt);
        return false;
    }
    { extern void dom_wrap_engine_reset(JSContextHandle ctx); dom_wrap_engine_reset(g_ctx); }

    JS_AddIntrinsicBaseObjects(g_ctx);
    JS_AddIntrinsicEval(g_ctx);
    JS_AddIntrinsicRegExp(g_ctx);
    JS_AddIntrinsicJSON(g_ctx);
    JS_AddIntrinsicPromise(g_ctx);
    JS_AddIntrinsicMapSet(g_ctx);
    JS_AddIntrinsicTypedArrays(g_ctx);
    JS_AddIntrinsicProxy(g_ctx);
    JS_AddIntrinsicWeakRef(g_ctx);

    g_global = JS_GetGlobalObject(g_ctx);
    if (JS_IsException(g_global)) {
        printf("FATAL: JS_GetGlobalObject() failed\n");
        JS_FreeRuntime(g_rt);
        return false;
    }

    extern JSRuntimeHandle g_js_runtime;
    extern JSContextHandle g_js_context;
    g_js_runtime = g_rt;
    g_js_context = g_ctx;
    { extern int (*cyber_sampler_js_frames)(char *buf, int n); extern int js_sample_frames_hook(char *buf, int n);
      if (getenv("CYBER_SAMPLE_JS")) cyber_sampler_js_frames = js_sample_frames_hook; }
    JS_EnableScriptPrecompile(g_ctx);

    init_browser_api_impl(g_ctx, g_global);
    if (g_snap_taking) {
        JS_SnapshotPrepare(0);
        g_snap_taking = false;
        engine_snap_take();
    }
    js_quickjs_setup_initial_dom();
    return true;
}

static void cleanup_browser_context(void) {
    extern JSRuntimeHandle g_js_runtime;
    extern JSContextHandle g_js_context;
    g_js_runtime = GC_HANDLE_NULL;
    g_js_context = GC_HANDLE_NULL;
    if (SAFE_VALID(g_rt)) {
        if (getenv("QJS_GC_CENSUS")) {
            extern void gc_census_dump(void);
            gc_census_dump();
        }
        JS_FreeRuntime(g_rt);
    }
}

/* At the end of a successful run: the OS reclaims the heap at exit, and
 * freeing a YouTube-sized runtime object by object took 0.3 s.  Only the
 * GC thread is stopped, so nothing runs during process exit.
 * CYBER_FULL_CLEANUP=1 tears everything down (leak and teardown checks). */
static void finish_browser_context(void) {
    if (cyber_getenv("CYBER_FULL_CLEANUP")) {
        cleanup_browser_context();
        return;
    }
    if (SAFE_VALID(g_rt) && getenv("QJS_GC_CENSUS")) {
        extern void gc_census_dump(void);
        gc_census_dump();
    }
    extern void gc_core_stop_thread(void);
    gc_core_stop_thread();
}

/* Reflect url in window.location and document.baseURI (document.domain is its getter's, from the location).
 * (The URL goes in as a string value, never as script text.) */
static void reflect_location(const char *url) {
    static const char js[] =
        "if (window.location) { window.__cyberLocationInit = true; window.location.href = globalThis.__cyber_doc_url; window.__cyberLocationInit = false; "
        "if (document) { "
        "document.baseURI = window.location.href; } } "
        "delete globalThis.__cyber_doc_url;";
    JS_SetPropertyStr(g_ctx, JS_GetGlobalObject(g_ctx), "__cyber_doc_url", JS_NewString(g_ctx, url));
    GCValue r = JS_Eval(g_ctx, js, sizeof(js) - 1, "<set_location>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) JS_GetException(g_ctx);
}

/* The document's URL is where its request ended, after redirects
 * (http_last_url): its location, and the base of its relative URLs
 * (g_cyber_start_url).  Set before any of it is parsed. */
static void set_document_url(const char *url) {
    if (!url || !url[0] || (g_cyber_start_url && !strcmp(url, g_cyber_start_url))) return;
    char *u = strdup(url);              /* (never freed: other threads may hold it) */
    if (!u) return;
    printf("Redirected to %s\n", u);
    g_cyber_start_url = u;
    extern void http_set_page_origin(const char *url);
    http_set_page_origin(u);
    reflect_location(u);
}

typedef struct PageObserver {
    HtmlPreloadScan *scan;
    HtmlPageStream *page;
    bool url_set;                       /* set_document_url done */
    HttpRequestContext outer;           /* the thread's mode before the navigation */
} PageObserver;

static void (*g_load_progress)(void);
static double load_trace_now(void);
double page_load_trace_cpu(void);   /* (CYBER_LOAD_TRACE's clock: the tab's [trace] one, in ms) */
/* CYBER_LOAD_TRACE: its clock now (0 when off), for others' lines */
double page_load_trace_clock(void) {
    static int on = -1;
    if (on < 0) on = cyber_getenv("CYBER_LOAD_TRACE") ? 1 : 0;
    return on ? load_trace_now() : 0.0;
}

void page_set_load_progress(void (*fn)(void)) {
    g_load_progress = fn;
    dom_fetch_set_wait_hook(fn);        /* (a script holding the parser up) */
}

/* (the hook called between the page's tasks, not from inside a script's
 * wait: where the embedder may give the page the user's input too) */
static bool g_load_input;
bool page_load_input_ok(void) { return g_load_input; }
static void load_point(void) {
    if (!g_load_progress) return;
    g_load_input = true;
    g_load_progress();
    g_load_input = false;
}

/* The page as it arrives: first what it will fetch, then parse and run. */
/* Between tasks while the page loads (a parser script has run): the
 * embedder may render, under its own policy. */
void page_rendering_opportunity(void) {
    load_point();
}

/* The page document's response: when its first bytes and its last came, ms since the Unix epoch (0: not known) --
 * Navigation Timing's responseStart and responseEnd (platform_api.js, __cyberDocResponse) */
static double g_doc_resp_start, g_doc_resp_end;
static double doc_epoch_ms(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (double)t / 10000.0 - 11644473600000.0;
}
void page_doc_response_times(double *start, double *end) { *start = g_doc_resp_start; *end = g_doc_resp_end; }
static void page_observe(void *user, const char *data, size_t len) {
    PageObserver *o = (PageObserver *)user;
    if (!g_doc_resp_start && len) g_doc_resp_start = doc_epoch_ms();   /* (a request not made early: as its bytes come) */
    if (!o->url_set) {
        /* (Before its scripts make requests of their own on this thread.) */
        o->url_set = true;
        set_document_url(http_last_url());
        http_set_doc_language(http_last_content_language());
        /* (its policies (COOP, Referrer-Policy, CSP: frame_api.c) before its scripts run) */
        {
            extern const char *http_last_headers(size_t *n);
            extern void frame_api_set_page_coop(const char *headers, size_t n);
            size_t hn = 0;
            const char *hh = http_last_headers(&hn);
            frame_api_set_page_coop(hh, hn);
        }
        /* An XML document (XHTML, SVG, ...) is parsed whole, as XML. */
        const char *type = http_last_content_type();
        size_t tl = strlen(type);
        if (o->page && (!strcmp(type, "text/xml") || !strcmp(type, "application/xml") ||
                        (tl > 4 && !strcmp(type + tl - 4, "+xml"))))
            html_page_stream_set_xml(o->page, type);
        /* (its bytes: an encoding to sniff, the transport's charset first) */
        else if (o->page) html_page_stream_set_bytes(o->page, http_last_content_charset(), NULL);
    }
    /* The parser runs inside the navigation's request, on its thread: what
     * its scripts fetch is theirs, not the navigation's (whose mode would
     * make each a document of its own). */
    HttpRequestContext nav;
    http_request_context_get(&nav);
    http_request_context_set(o->outer.mode, o->outer.initiator);
    /* CYBER_LOAD_TRACE=1: each chunk of the page as it comes, and what parsing it took */
    static int trace_env = -1;
    if (trace_env < 0) trace_env = cyber_getenv("CYBER_LOAD_TRACE") ? 1 : 0;
    double t0_ = trace_env ? load_trace_now() : 0.0;
    if (o->scan) html_preload_scan_feed(o->scan, data, len);
    if (o->page) html_page_stream_feed(o->page, data, len);
    double t1_ = trace_env ? load_trace_now() : 0.0;
    if (o->page) load_point();
    if (o->page) html_page_stream_run_async(o->page);   /* (after the chunk was shown) */
    if (trace_env)
        fprintf(stderr, "[load-trace] %.1f chunk %zu bytes: parse+scripts %.1f ms, load point %.1f ms, cpu %.1f\n",
                t0_, len, t1_ - t0_, load_trace_now() - t1_, page_load_trace_cpu());
    http_request_context_set(nav.mode, nav.initiator);
}

/* The browser's own UI page (tab_main.c, PROTO_UI_PAGE_URL): its document, in place of about:blank's. */
static const char *g_builtin_page;
void page_set_builtin_page(const char *html) { g_builtin_page = html; }

/* The next start page's POST (UT_NAV_POST: a TuNavPost message), used when that page's URL is the one fetched. */
typedef struct { uint32_t url_len, type_len, origin_len, ref_len, body_len; } NavPostHdr;   /* (proto.h's TuNavPost) */
static uint8_t *g_nav_post;
static uint32_t g_nav_post_len;
/* (whether a POST waits for the next start page: then nothing is fetched for it early) */
bool page_has_navigation_post(void) { return g_nav_post != NULL; }
void page_set_navigation_post(const uint8_t *msg, uint32_t len) {
    free(g_nav_post);
    g_nav_post = NULL;
    g_nav_post_len = 0;
    NavPostHdr np;
    if (len < sizeof(np)) return;
    memcpy(&np, msg, sizeof(np));
    if ((uint64_t)sizeof(np) + np.url_len + np.type_len + np.origin_len + np.ref_len + np.body_len != len ||
        np.type_len > 256 || np.origin_len > 1024 || np.ref_len > 16384) return;
    g_nav_post = (uint8_t *)malloc(len);
    if (!g_nav_post) return;
    memcpy(g_nav_post, msg, len);
    g_nav_post_len = len;
}

#include <windows.h>   /* (the early request's thread and lock, below) */
/* A navigation's request headers (a GET's): into headers, their count. */
static int nav_headers(const char **headers) {
    int n = 0;
    /* (an error status's page shown, as browsers do: a 404's, a 400 answering a form) */
    headers[n++] = "X-Cyber-Flags: keep-errors";
    headers[n++] = cyber_user_agent_header();
    headers[n++] = "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8";
    headers[n++] = "Accept-Language: en-US,en;q=0.9";
    headers[n++] = cyber_sec_ch_ua_header();
    headers[n++] = CYBER_UA_MOBILE[0] ? "sec-ch-ua-mobile: ?1" : "sec-ch-ua-mobile: ?0";
    headers[n++] = "sec-ch-ua-platform: \"" CYBER_CH_PLATFORM "\"";
    headers[n++] = "sec-fetch-dest: document";
    headers[n++] = "sec-fetch-mode: navigate";
    headers[n++] = "sec-fetch-site: none";
    headers[n++] = "sec-fetch-user: ?1";
    headers[n++] = "upgrade-insecure-requests: 1";
    return n;
}

/* The document requested as the tab's process starts (page_prefetch_document), on a thread of its own, while
 * the engine is set up: its pieces kept as they come, then handed to the page's observer as if they came then
 * (Chrome's browser process fetches the navigation before the renderer has it; ours waited ~60 ms for the
 * engine first).  A GET only: a form's POST goes to a spare process, which fetches nothing early. */
typedef struct {
    char *url;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    char *data;
    size_t n, cap;
    bool seen;                  /* (the response's first piece came: what follows set) */
    char *last_url, *type, *hdrs;
    size_t hdrs_n;
    bool done, ok;
    HttpBuffer buf;
    char err[512];
    double t_first, t_end;      /* (wall-clock ms: its first bytes in, its last) */
} EarlyDoc;
static EarlyDoc *g_early;

static char *early_dup(const char *s, size_t n) {
    char *d = (char *)malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}
/* (this thread's response: its URL, type (type, language and charset, as http_set_last_content_type takes
 * them) and headers, noted) */
static void early_note(EarlyDoc *e) {
    if (e->seen) return;
    e->seen = true;
    const char *u = http_last_url();
    e->last_url = early_dup(u, strlen(u));
    char t[512];
    snprintf(t, sizeof t, "%s\t%s\t%s", http_last_content_type(), http_last_content_language(), http_last_content_charset());
    e->type = early_dup(t, strlen(t));
    extern const char *http_last_headers(size_t *n);
    size_t hn = 0;
    const char *h = http_last_headers(&hn);
    e->hdrs = early_dup(h ? h : "", h ? hn : 0);
    e->hdrs_n = h ? hn : 0;
}
static void early_observe(void *user, const char *data, size_t len) {
    EarlyDoc *e = (EarlyDoc *)user;
    EnterCriticalSection(&e->cs);
    early_note(e);
    if (e->n + len > e->cap) {
        size_t c = e->cap ? e->cap : 65536;
        while (c < e->n + len) c *= 2;
        char *d = (char *)realloc(e->data, c);
        if (!d) { LeaveCriticalSection(&e->cs); return; }
        e->data = d;
        e->cap = c;
    }
    memcpy(e->data + e->n, data, len);
    if (!e->n) e->t_first = doc_epoch_ms();
    if (!e->n) { double t_ = page_load_trace_clock(); if (t_ > 0.0) fprintf(stderr, "[load-trace] %.1f early document: first %zu bytes in\n", t_, len); }
    e->n += len;
    { extern void code_cache_inline_warm_feed(const char *buf, size_t n); code_cache_inline_warm_feed(e->data, e->n); }
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->cs);
}
static DWORD WINAPI early_thread(void *arg) {
    EarlyDoc *e = (EarlyDoc *)arg;
    const char *headers[20];
    int nh = nav_headers(headers);
    http_request_context_set(HTTP_MODE_NAVIGATE, "");
    { extern void http_set_last_headers(const char *h, size_t n); http_set_last_headers("", 0); }
    HttpBuffer b = {0};
    char err[512] = {0};
    { extern void code_cache_inline_warm_reset(void); code_cache_inline_warm_reset(); }
    bool ok = http_get_to_memory_observed(e->url, headers, (size_t)nh, &b, err, sizeof err, early_observe, e);
    EnterCriticalSection(&e->cs);
    if (ok) early_note(e);   /* (no piece observed: noted from the response) */
    e->ok = ok;
    e->t_end = doc_epoch_ms();
    e->buf = b;
    snprintf(e->err, sizeof e->err, "%s", err);
    e->done = true;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->cs);
    return 0;
}
void page_prefetch_document(const char *url) {
    const char *ev = getenv("CYBER_EARLY_DOC");
    if ((ev && ev[0] == '0') || g_early || !url || (strncmp(url, "https://", 8) && strncmp(url, "http://", 7))) return;
    EarlyDoc *e = (EarlyDoc *)calloc(1, sizeof(*e));
    if (!e) return;
    e->url = early_dup(url, strlen(url));
    if (!e->url) { free(e); return; }
    InitializeCriticalSection(&e->cs);
    InitializeConditionVariable(&e->cv);
    HANDLE h = CreateThread(NULL, 0, early_thread, e, 0, NULL);
    if (!h) { free(e->url); free(e); return; }
    CloseHandle(h);
    g_early = e;
}
/* The early request's answer for url, if it was url's: its pieces to observe as they come (on this thread),
 * then its buffer.  -1: none for url. */
/* What the main thread does while the early request keeps it waiting (tab_main.c: the work its own network
 * waits do -- the document's sheets readied, spare frame realms made), with how long this wait has been. */
void (*page_early_idle)(unsigned waited_ms);

static int early_take(const char *url, HttpBuffer *out, char *error, size_t elen, HttpBodyObserver observe, void *user) {
    EarlyDoc *e = g_early;
    if (!e || strcmp(e->url, url)) return -1;
    g_early = NULL;
    size_t at = 0;
    bool told = false;
    char *piece = NULL;
    for (;;) {
        EnterCriticalSection(&e->cs);
        ULONGLONG w0 = GetTickCount64();
        while (at == e->n && !e->done) {
            if (!page_early_idle) { SleepConditionVariableCS(&e->cv, &e->cs, INFINITE); continue; }
            if (SleepConditionVariableCS(&e->cv, &e->cs, 10) || at != e->n || e->done) continue;
            LeaveCriticalSection(&e->cs);
            page_early_idle((unsigned)(GetTickCount64() - w0));
            EnterCriticalSection(&e->cs);
        }
        size_t n = e->n - at;
        bool done = e->done;
        if (n) {
            free(piece);
            piece = (char *)malloc(n);
            if (piece) memcpy(piece, e->data + at, n);
        }
        if (!told && e->seen) {
            /* (this thread's response noted as the early one's: page_observe and what follows read them) */
            http_set_last_url(e->last_url);
            http_set_last_content_type(e->type);
            extern void http_set_last_headers(const char *h, size_t n);
            http_set_last_headers(e->hdrs ? e->hdrs : "", e->hdrs ? e->hdrs_n : 0);
            told = true;
        }
        LeaveCriticalSection(&e->cs);
        if (n && piece && observe) observe(user, piece, n);
        at += n;
        if (done && at == e->n) break;
    }
    free(piece);
    bool ok = e->ok;
    g_doc_resp_start = e->t_first ? e->t_first : e->t_end;
    g_doc_resp_end = e->t_end;
    *out = e->buf;
    snprintf(error, elen, "%s", e->err);
    free(e->data); free(e->last_url); free(e->type); free(e->hdrs); free(e->url);
    DeleteCriticalSection(&e->cs);
    free(e);
    return ok ? 1 : 0;
}

static char *fetch_start_page(const char *url, size_t *out_size, HtmlPageStream *page) {
    if (g_builtin_page && !strcmp(url, "about:blank")) {
        size_t n = strlen(g_builtin_page);
        char *html = (char *)malloc(n + 1);
        if (!html) return NULL;
        memcpy(html, g_builtin_page, n + 1);
        set_document_url(url);
        if (page) {
            html_page_stream_set_bytes(page, "utf-8", NULL);
            html_page_stream_feed(page, html, n);
        }
        if (out_size) *out_size = n;
        return html;
    }
    if (!page_quiet()) printf("Fetching %s ...\n", url);

    HttpBuffer buffer = {0};
    char error[512] = {0};
    const char *headers[20];
    int nheaders = nav_headers(headers);
    /* (a form's POST to it: its body, Content-Type, Origin and Referer) */
    char post_type[300], post_origin[1100], post_ref[16400];
    const uint8_t *post_body = NULL;
    size_t post_len = 0;
    bool post = false;
    if (g_nav_post) {
        NavPostHdr np;
        memcpy(&np, g_nav_post, sizeof(np));
        const uint8_t *p = g_nav_post + sizeof(np);
        if (np.url_len == strlen(url) && !memcmp(p, url, np.url_len)) {
            p += np.url_len;
            snprintf(post_type, sizeof post_type, "Content-Type: %.*s", (int)np.type_len, (const char *)p); p += np.type_len;
            snprintf(post_origin, sizeof post_origin, "Origin: %.*s", (int)np.origin_len, (const char *)p);
            /* (sec-fetch-site: the submitting origin against the page's) */
            size_t ol = np.origin_len;
            bool same = ol && !strncmp(url, (const char *)p, ol) && (url[ol] == '/' || url[ol] == 0 || url[ol] == '?' || url[ol] == '#');
            p += np.origin_len;
            snprintf(post_ref, sizeof post_ref, "Referer: %.*s", (int)np.ref_len, (const char *)p);
            bool has_ref = np.ref_len > 0;
            p += np.ref_len;
            post_body = p;
            post_len = np.body_len;
            post = true;
            for (int i = 0; i < nheaders; i++)
                if (!strcmp(headers[i], "sec-fetch-site: none")) headers[i] = same ? "sec-fetch-site: same-origin" : "sec-fetch-site: cross-site";
            headers[nheaders++] = "Cache-Control: max-age=0";
            headers[nheaders++] = post_type;
            if (ol) headers[nheaders++] = post_origin;
            if (has_ref) headers[nheaders++] = post_ref;
            if (!page_quiet()) printf("(by POST: %zu bytes)\n", post_len);
        }
        free(g_nav_post);
        g_nav_post = NULL;
        g_nav_post_len = 0;
    }

    /* Scan the page as it arrives: its scripts and stylesheets start
     * downloading while the rest of it does (CYBER_PRELOAD_SCAN=0: once it
     * is all here, as before). */
    const char *ps = cyber_getenv("CYBER_PRELOAD_SCAN");
    PageObserver obs = { ps && ps[0] == '0' ? NULL : html_preload_scan_begin(), page, false };
    HttpRequestContext was;
    http_request_context_get(&was);
    obs.outer = was;
    http_request_context_set(HTTP_MODE_NAVIGATE, "");
    /* (the headers page_observe reads are this response's, not a previous one's) */
    { extern void http_set_last_headers(const char *h, size_t n); http_set_last_headers("", 0); }
    g_doc_resp_start = g_doc_resp_end = 0;
    int early = post ? -1 : early_take(url, &buffer, error, sizeof(error), obs.scan || obs.page ? page_observe : NULL, &obs);
    if (early < 0 && g_early) {
        /* (another page than the one requested early: that one's answer let go) */
        if (!page_quiet()) fprintf(stderr, "[page] the early request was for %s, not %s\n", g_early->url, url);
        g_early = NULL;
    }
    bool ok = early >= 0 ? early == 1 : post ? http_post_to_memory_observed(url, (const char *)post_body, post_len, headers, nheaders, &buffer, error, sizeof(error),
                                                  obs.scan || obs.page ? page_observe : NULL, &obs)
            : obs.scan || obs.page
        ? http_get_to_memory_observed(url, headers, nheaders, &buffer, error, sizeof(error), page_observe, &obs)
        : http_get_to_memory_with_headers(url, headers, nheaders, &buffer, error, sizeof(error));
    http_request_context_set(was.mode, was.initiator);
    if (early < 0) { if (!g_doc_resp_start) g_doc_resp_start = doc_epoch_ms(); g_doc_resp_end = doc_epoch_ms(); }
    if (ok && !obs.url_set) set_document_url(http_last_url());     /* (nothing observed: no script ran) */
    /* (its Cross-Origin-Opener-Policy, for the popups it opens: frame_api.c) */
    {
        extern void frame_api_set_page_coop(const char *headers, size_t n);
        frame_api_set_page_coop(ok ? buffer.headers : NULL, ok ? buffer.headers_size : 0);
    }
    html_preload_scan_end(obs.scan);
    if (!ok || !buffer.data || buffer.size == 0) {
        fprintf(stderr, "[page] failed to fetch %s%s: %s\n", url, post ? " (by POST)" : "", ok ? "an empty response" : error);
        http_free_buffer(&buffer);
        return NULL;
    }

    char *html = (char *)malloc(buffer.size + 1);
    if (!html) {
        http_free_buffer(&buffer);
        return NULL;
    }
    memcpy(html, buffer.data, buffer.size);
    html[buffer.size] = '\0';
    if (out_size) *out_size = buffer.size;
    http_free_buffer(&buffer);
    return html;
}

static const char *get_title_text(HtmlDocument *doc) {
    HtmlNode *title = html_document_get_element_by_tag(doc, "title");
    if (title) {
        HtmlNode *child = html_node_first_child(doc, title);
        if (child && child->type == HTML_NODE_TEXT && child->text_content && child->text_content[0]) {
            return child->text_content;
        }
        if (title->text_content && title->text_content[0]) {
            return title->text_content;
        }
    }
    return NULL;
}

/* CYBER_QUIET: no running commentary (a test run's many pages: each line a
 * write to a file, thousands a page where a script forces layouts). */
static bool page_quiet(void)
{
    static int q = -1;
    if (q < 0) q = getenv("CYBER_QUIET") != NULL;
    return q != 0;
}

static void print_body_snippet(HtmlDocument *doc) {
    if (page_quiet()) return;
    HtmlNode *body = html_document_body(doc);
    if (!body) return;

    HtmlNode *child = html_node_first_child(doc, body);
    int chars = 0;
    printf("Body snippet: \"");
    while (child && chars < 200) {
        if (child->type == HTML_NODE_TEXT && child->text_content) {
            const char *p = child->text_content;
            while (*p && chars < 200) {
                if (isprint((unsigned char)*p) && *p != '\n' && *p != '\r') {
                    putchar(*p);
                    chars++;
                } else if (*p == ' ' || *p == '\t') {
                    putchar(' ');
                    chars++;
                }
                p++;
            }
        }
        child = html_node_next_sibling(doc, child);
    }
    printf("\"\n");
}

/* ------------------------------------------------------------------------- */
/* Phase 3 event loop helpers                                                */
/* ------------------------------------------------------------------------- */

/* Virtual time (CYBER_REAL_TIME=1: off).  When the page is idle, waiting
 * only for its own timers, the event loop advances the page clock to the
 * next one instead of sleeping (as headless Chrome's virtual time does).
 * Never while a fetch or an image is in flight: page timeouts that race the
 * network must not fire early. */
static ImageCache *g_loop_images;

static bool virtual_time_idle(void) {
    static int real = -1;
    if (real < 0) real = cyber_getenv("CYBER_REAL_TIME") ? 1 : 0;
    if (real) return false;
    if (js_quickjs_network_pending() > 0) return false;
    /* Images being fetched or decoded; finished ones are delivered at the
     * top of each event-loop turn. */
    if (g_loop_images && image_cache_has_work(g_loop_images)) return false;
    return true;
}

bool page_virtual_time_idle(void) {
    extern bool media_any_player(void);
    /* (a media element's data comes on threads of its own, in real time) */
    return virtual_time_idle() && !media_any_player();
}

/* CYBER_LOOP_LOG=1: log every real wait of the event loop (what it waits
 * for, the timer delay, what the image cache has in flight), with totals
 * at exit. */
static unsigned long long g_loop_wait_ms[2];   /* sleeps, network waits */
static void loop_log_total(void) {
    fprintf(stderr, "[loop] waited %llu ms sleeping (images in flight), %llu ms on the network\n",
            g_loop_wait_ms[0], g_loop_wait_ms[1]);
}
static void loop_log_wait(const char *what, unsigned long long wait) {
    static int on = -1;
    if (on < 0) {
        on = cyber_getenv("CYBER_LOOP_LOG") ? 1 : 0;
        if (on) atexit(loop_log_total);
    }
    if (!on || !what) return;
    int working = 0, undelivered = 0;
    image_cache_pending_counts(g_loop_images, &working, &undelivered);
    g_loop_wait_ms[what[0] == 'n'] += wait ? wait : 1;
    fprintf(stderr, "[loop] %s %llu ms at page time %llu: images working %d, undelivered %d, fetches %d\n",
            what, wait, page_time_ms(), working, undelivered, js_quickjs_network_pending());
}

/* CYBER_DET_TIME (det_clock.h): at the top of each event-loop turn, wait
 * until no fetch, stylesheet or image is in flight, so the page receives
 * each at the same point of its run every time.  The waits are real time,
 * which the deterministic clock does not see. */
static void det_drain_in_flight(void) {
    if (!det_clock_on()) return;
    bool net = js_quickjs_net_wait_all(2000);
    bool sheets = dom_fetch_wait_all(2000);
    bool images = !g_loop_images || image_cache_wait_pending_ms(g_loop_images, 2000);
    if (!net || !sheets || !images)
        fprintf(stderr, "[det] still in flight after 2 s:%s%s%s\n", net ? "" : " fetches",
                sheets ? "" : " prefetches", images ? "" : " images");
}

static double g_last_layout_ms;   /* (the last frame's layout, ms: page_turn) */
static int g_pump_iterations;     /* (the last drain's turns: CYBER_TURN_LOG) */

/* One event-loop drain: due timers, scheduler tasks and promise jobs, again
 * until nothing is due.  With `wait`, also wait (bounded) for timers due
 * soon and for fetches in flight. */
static bool pump_event_loop(JSContextHandle ctx, bool wait) {
    if (!SAFE_VALID(ctx)) return false;
    JSRuntimeHandle rt = JS_GetRuntime(ctx);
    bool did_work = false;
    int iterations = 0;
    /* Budgets in page time: with virtual time they bound what a pump skips
     * ahead exactly as they bounded what it slept. */
    unsigned long long pump_start = page_time_ms();
    /* (not waiting, in real time: ~50 ms of turns.  A page whose animation
     * frames each lay it out is never without due work, and a drain of 100
     * turns between two boot steps (DOMContentLoaded, load) held them up by
     * seconds; the settle loop runs the rest.  The virtual or deterministic
     * clock drains as before.) */
    /* (and at least as long as the last frame took to build: tasks get the
     * main thread about as much as rendering does) */
    double budget_ = g_last_layout_ms > 50.0 ? (g_last_layout_ms < 250.0 ? g_last_layout_ms : 250.0) : 50.0;
    unsigned long long real_end = wait || page_clock_virtual() || det_clock_on() ? 0 : platform_get_time_ms() + (unsigned long long)budget_;
    /* (and its animation frame callbacks once, in its first turn, as a
     * frame's rendering runs them: a frame callback that lays the page out
     * was due again at every turn after a slow one, and took them all) */
    extern bool timer_raf_paused(void);
    extern void timer_set_raf_paused(bool paused);
    bool raf_was = timer_raf_paused();
    while (iterations < 100) {
        if (real_end && iterations > 0 && platform_get_time_ms() >= real_end) break;
        if (real_end && iterations == 1 && !raf_was) timer_set_raf_paused(true);
        /* (a task starts no earlier than here: what came before was waiting, Long Tasks, timer_api.c) */
        { extern void timer_task_mark(void); timer_task_mark(); }
        // Give idle callbacks a real, per-iteration idle budget.
        unsigned long long idle_deadline = page_time_ms() + 8;
        timer_set_idle_deadline(idle_deadline);

        /* Top of an event-loop turn: a tick boundary, and where the
         * buffered diagnostics go out. */
        det_drain_in_flight();
        gc_tick();
        fflush(stdout);
        fflush(stderr);
        /* Images that finished loading: their load events are tasks of
         * this turn (before the timers, which are due later). */
        int images = g_loop_images && image_cache_process_pending(g_loop_images) ? 1 : 0;
        extern unsigned long long g_task_deadline_ms;
        extern double page_load_trace_clock(void);
        double lt0_ = page_load_trace_clock();
        g_task_deadline_ms = real_end;
        int processed = timer_process_due(ctx);
        g_task_deadline_ms = 0;
        double lt1_ = page_load_trace_clock();
        int sched = scheduler_process_tasks(ctx);
        double lt2_ = page_load_trace_clock();
        int jobs = 0;
        JSContextHandle pctx = GC_HANDLE_NULL;
        int ret;
        while ((ret = JS_ExecutePendingJob(rt, &pctx)) > 0) {
            jobs++;
        }
        if (lt0_ > 0.0 && page_load_trace_clock() - lt0_ > 20.0)
            fprintf(stderr, "[load-trace] %.1f turn %d: timers and ticks %.1f ms (%d), scheduler %.1f ms (%d), jobs %.1f ms (%d)\n", lt0_, iterations,
                    lt1_ - lt0_, processed, lt2_ - lt1_, sched, page_load_trace_clock() - lt2_, jobs);
        (void)ret;
        if (processed == 0 && sched == 0 && jobs == 0 && images == 0) {
            if (!wait) break;
            /* Nothing immediately due.  Lifecycle callbacks (e.g. the monomer
             * "initialized" job set) are scheduled via setTimeout with a small
             * delay, and YouTube's app never reaches its "rendering" phase if
             * those never fire.  Wait for the earliest pending timer within a
             * bounded window instead of dropping it, so delayed callbacks run. */
            unsigned long long next = timer_next_due_ms();
            if (next != (unsigned long long)-1) {
                unsigned long long now = page_time_ms();
                unsigned long long wait = next > now ? next - now : 0;
                unsigned long long elapsed = now - pump_start;
                if (wait <= 200 && elapsed + wait <= 3000) {
                    loop_log_wait(js_quickjs_network_pending() > 0 ? "net" :
                                  virtual_time_idle() ? NULL : "sleep", wait);
                    unsigned long long begun = page_clock_wait_begin();
                    if (js_quickjs_network_pending() > 0)
                        js_quickjs_net_wait((unsigned int)(wait ? wait : 1));
                    else if (virtual_time_idle())
                        page_time_advance(wait ? wait : 1);
                    else if (g_loop_images)
                        /* Until the timer is due or an image finishes (the
                         * page is then idle and time can skip ahead). */
                        image_cache_wait_progress(g_loop_images, (int)(wait ? wait : 1));
                    else
                        platform_sleep_ms((unsigned int)(wait ? wait : 1));
                    page_clock_wait_end(begun);
                    continue;
                }
            }
            /* A fetch() in flight: wait for its response like for a timer. */
            if (js_quickjs_network_pending() > 0 &&
                page_time_ms() - pump_start <= 3000) {
                loop_log_wait("net (no timer)", 50);
                unsigned long long begun = page_clock_wait_begin();
                js_quickjs_net_wait(50);
                page_clock_wait_end(begun);
                continue;
            }
            /* (an image loading, nothing else due: its load event is this loop's next task) */
            if (g_loop_images && image_cache_has_work(g_loop_images) && page_time_ms() - pump_start <= 3000) {
                loop_log_wait("images (no timer)", 50);
                unsigned long long begun = page_clock_wait_begin();
                image_cache_wait_progress(g_loop_images, 50);
                page_clock_wait_end(begun);
                continue;
            }
            break;
        }
        did_work = true;
        iterations++;
    }
    g_pump_iterations = iterations;
    {
        extern double page_load_trace_clock(void);
        static double pt0_;
        (void)pt0_;
        if (page_load_trace_clock() > 0.0 && page_time_ms() - pump_start > 100)
            fprintf(stderr, "[load-trace] %.1f drain: %d turns, %llu ms (budget %.0f ms, wait %d)\n", page_load_trace_clock(), iterations,
                    page_time_ms() - pump_start, budget_, (int)wait);
    }
    if (real_end) timer_set_raf_paused(raf_was);
    timer_set_idle_deadline(0);
    return did_work;
}

static bool pump_timers_and_jobs(JSContextHandle ctx) {
    return pump_event_loop(ctx, true);
}

/* Between the boot steps (scripts, DOMContentLoaded/load, element upgrade)
 * a browser does not hold the page for timers that are not due yet: they
 * fire later, in the settle loop.  CYBER_PREBOOT_WAIT=1 waits for them
 * here as well (the old behaviour). */
static bool pump_due_work(JSContextHandle ctx) {
    static int wait = -1;
    if (wait < 0) wait = cyber_getenv("CYBER_PREBOOT_WAIT") ? 1 : 0;
    return pump_event_loop(ctx, wait != 0);
}

static bool pump_due_work(JSContextHandle ctx);
uint64_t gc_os_now_ns(void);

/* DOMContentLoaded, then load once the document's images are in (HTML: an
 * img being fetched delays the load event), the event loop running in
 * between; at most 10 s. */
/* (the document parsed and its deferred scripts run: DOMContentLoaded's turn come; false from page_load's start) */
static bool g_parsed;
bool page_parsed(void) { return g_parsed; }

/* (DOMContentLoaded straight after parsing, its due timers after it: real time only,
 * the page's virtual or deterministic clock keeps the old order; CYBER_DCL_PUMP=1 too) */
void timer_microtask_checkpoint(JSContextHandle ctx);
bool page_dcl_now(void) {
    static int off = -1;
    if (off < 0) off = getenv("CYBER_DCL_PUMP") ? 1 : 0;
    return !off && !page_clock_virtual() && !det_clock_on();
}

/* (when the load event's listeners were done: loadEventEnd, the load time tab_main logs; the due work
 * page_load runs after it is not the load's) */
static unsigned long long g_load_end_tick;
static unsigned g_load_end_inits = ~0u;   /* (the document whose load event that was: g_inits then) */
unsigned long long page_load_end_tick(void) { return g_load_end_tick; }
static unsigned long long page_tick_now(void);
static void dispatch_page_lifecycle_events(JSContextHandle ctx) {
    g_parsed = true;
    const char *dcl_js =
        "if (window.__cyberDetailsParsed) __cyberDetailsParsed(document);"
        "(window.__cyberDocSet ? __cyberDocSet(document, 'readyState', 'interactive') : (document.readyState = 'interactive'));"
        "__cyberDispatchTrusted(document, new Event('DOMContentLoaded', { bubbles: true }));";
    double tr0_ = page_load_trace_clock();
    JS_Eval(ctx, dcl_js, strlen(dcl_js), "<lifecycle>", JS_EVAL_TYPE_GLOBAL);
    double tr1_ = page_load_trace_clock();
    pump_due_work(ctx);
    double tr2_ = page_load_trace_clock();
    image_api_scan(ctx);
    if (tr0_) fprintf(stderr, "[load-trace] %.1f DOMContentLoaded dispatched (%.1f ms: listeners %.1f, due work %.1f, images %.1f)\n", page_load_trace_clock(),
                      page_load_trace_clock() - tr0_, tr1_ - tr0_, tr2_ - tr1_, page_load_trace_clock() - tr2_);
    unsigned long long until = gc_os_now_ns() / 1000000ull + 10000ull;
    if (tr0_ && g_loop_images && image_cache_has_pending_load(g_loop_images)) image_cache_log_pending_load(g_loop_images);
    while (g_loop_images && image_cache_has_pending_load(g_loop_images) && gc_os_now_ns() / 1000000ull < until) {
        image_cache_wait_pending_ms(g_loop_images, 5);
        pump_due_work(ctx);
        load_point();       /* (the page shown, and the user's input taken, while its images come) */
    }
    if (g_loop_images && gc_os_now_ns() / 1000000ull >= until) image_cache_log_pending_load(g_loop_images);
    if (g_loop_images) image_cache_process_pending(g_loop_images);
    if (tr0_) fprintf(stderr, "[load-trace] %.1f images in\n", page_load_trace_clock());
    /* (media fetching for its first frame: the load event after it) */
    {
        extern bool media_delays_load(void);
        /* (an image a timer started meanwhile holds it too: one "delay the load event" check, HTML's) */
        extern void media_select_pending_now(JSContextHandle ctx);
        media_select_pending_now(ctx);
        if (tr0_) { extern void media_log_delays(void); media_log_delays(); }
        while ((media_delays_load() || (g_loop_images && image_cache_has_pending_load(g_loop_images))) &&
               gc_os_now_ns() / 1000000ull < until) {
            if (g_loop_images) image_cache_wait_pending_ms(g_loop_images, 5);
            pump_due_work(ctx);
            load_point();
            media_select_pending_now(ctx);
        }
        /* (async scripts still downloading when parsing ended: run as they come, the load event after them) */
        extern int html_late_async_pending(void);
        extern void html_late_async_poll(JSContextHandle ctx);
        /* (and iframes whose documents are still coming, frame_api.c frame_fetch_start: an iframe delays its parent's load) */
        extern int frame_api_fetches_pending(void);
        unsigned long long until_s = gc_os_now_ns() / 1000000ull + 20000ull;
        extern bool frame_api_pending(void);
        if (tr0_) fprintf(stderr, "[load-trace] %.1f media and late images in; async %d, frame fetches %d, frames %d\n", page_load_trace_clock(),
                          html_late_async_pending(), frame_api_fetches_pending(), (int)frame_api_pending());
        while ((html_late_async_pending() || frame_api_fetches_pending() || frame_api_pending()) && gc_os_now_ns() / 1000000ull < until_s) {
            html_late_async_poll(ctx);
            if (!html_late_async_pending() && !frame_api_fetches_pending() && !frame_api_pending()) break;
            platform_sleep_ms(2);
            pump_due_work(ctx);
            load_point();
        }
        if (tr0_) fprintf(stderr, "[load-trace] %.1f media, async scripts and frames in (async %d, frame fetches %d)\n", page_load_trace_clock(), html_late_async_pending(), frame_api_fetches_pending());
    }
    {
        extern void dom_fire_parsed_preloads(JSContextHandle ctx);
        dom_fire_parsed_preloads(ctx);
        extern void dom_csp_parsed_styles(JSContextHandle ctx);
        dom_csp_parsed_styles(ctx);
        /* (real time: the load event now, the page's due timers after it (the pump after the lifecycle
         * events): its next turn of timers came first, YouTube's scheduler tick, 50-90 ms before the
         * watch page's load event; the virtual and deterministic clocks keep the old order) */
        if (page_dcl_now()) timer_microtask_checkpoint(ctx);
        else pump_due_work(ctx);
    }
    if (tr0_) fprintf(stderr, "[load-trace] %.1f media in, load next\n", page_load_trace_clock());
    const char *load_js =
        "(window.__cyberDocSet ? __cyberDocSet(document, 'readyState', 'complete') : (document.readyState = 'complete'));"
        "if (window.__cyberPageReveal) __cyberPageReveal();"
        "var loadEvt = new Event('load');"
        "window.dispatchEvent(loadEvt);"
        "document.dispatchEvent(loadEvt);";
    JS_Eval(ctx, load_js, strlen(load_js), "<lifecycle>", JS_EVAL_TYPE_GLOBAL);
    g_load_end_tick = page_tick_now();
    g_load_end_inits = g_inits;
}

static GCValue get_global_document(JSContextHandle ctx) {
    if (!SAFE_VALID(ctx)) return JS_NULL;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue doc = JS_GetPropertyStr(ctx, global, "document");
    return doc;
}

static void on_image_progress(const char *url, void *user_data)
{
    (void)user_data;
    image_api_notify(g_ctx, url);
    /* (a frame again; forced layouts see new sizes through
     * image_cache_size_generation, and errors through image_api_notify) */
    dom_request_layout();
}

/* Fonts come from the OS font folders and the page's @font-face rules
 * (font_registry.c); index the system fonts up front. */
static void register_font_table(void)
{
    font_registry_init();
    if (!display_list_get_default_font())
        printf("WARNING: no system font found; text will not be measured or drawn\n");
}

/* CYBER_LAYOUT_DUMP=1 (or a path): write the final layout's boxes to
 * layout_dump.txt (or that path; %p in it: the process id, each process
 * its own, as the browser's UI page writes one too).  Off by default: 40 ms a write. */
static const char *layout_dump_path(void) {
    const char *e = cyber_getenv("CYBER_LAYOUT_DUMP");
    if (!e || !e[0] || strcmp(e, "0") == 0) return NULL;
    if (strcmp(e, "1") == 0) return "layout_dump.txt";
    const char *p = strstr(e, "%p");
    if (!p) return e;
    static char buf[1024];
    extern int _getpid(void);
    snprintf(buf, sizeof buf, "%.*s%d%s", (int)(p - e), e, _getpid(), p + 2);
    return buf;
}

/* ------------------------------------------------------------------------- */
/* Frames                                                                    */
/* ------------------------------------------------------------------------- */

void page_frame_free(PageFrame *f) {
    if (!f->valid) return;
    display_list_free(&f->dl);
    { extern void layout_api_shared_freed(void); if (f == page_frame()) layout_api_shared_freed(); }
    css_layout_tree_free(&f->layout);
    f->valid = false;
}

uint64_t gc_os_now_ns(void);

/* CYBER_FRAME_LOG=1: each frame's stages and their times. */
uint64_t g_frame_dup_last_version;  /* (CYBER_DUP_LOG) */
static bool frame_log(void) {
    static int on = -1;
    if (on < 0) on = cyber_getenv("CYBER_FRAME_LOG") ? 1 : 0;
    return on;
}

static bool g_frame_image_wait = true;
void page_set_frame_image_wait(bool on) { g_frame_image_wait = on; }
/* CYBER_FRAME_IMAGE_WAIT=1 (reftests): images a frame asked for that came
 * while it waited are in that frame (it is built again at once), not only
 * in the next one, which a page could say it is ready before. */
static bool frame_images_in_same_frame(void) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_FRAME_IMAGE_WAIT") ? 1 : 0;
    return on;
}

uint64_t g_frame_layouts;
/* (a browser's tab: intersection observers look once a frame, as "update the rendering" has them, not every turn) */
bool g_io_per_frame;
static PageFrame g_frame;           /* (below) */
static uint64_t g_frame_dl_gen;     /* (below) */
static bool g_page_comp_anims;      /* (page_set_comp_anims) */

/* (whether a frame's size differs from what its list was made at, remembering it) */
static bool page_frame_size_changed(uint32_t node, double w, double h)
{
    static struct { uint32_t node; double w, h; } seen[64];
    static int n;
    for (int k = 0; k < n; k++)
        if (seen[k].node == node) {
            if (seen[k].w == w && seen[k].h == h) return false;
            seen[k].w = w; seen[k].h = h;
            return true;
        }
    if (n == 64) n = 0;
    seen[n].node = node; seen[n].w = w; seen[n].h = h; n++;
    return true;
}

/* The frames' documents, each laid out and listed on its own, for the page's list to
 * take in at their <iframe>s.  Before the page's layout: a layout's tables are for the
 * display list built right after it. */
/* (the meta color-scheme under node n: "light", "dark", or NULL for none or both) */
static const char *page_meta_scheme(NodeId n, int depth) {
    for (NodeId c = dom_first_child(n); c && depth < 64; c = dom_next_sibling(c)) {
        const char *ln = dom_local_name(c);
        if (ln && !strcasecmp(ln, "meta")) {
            const char *nm = dom_get_attr_str(c, "name"), *ct = dom_get_attr_str(c, "content");
            if (nm && ct && !strcasecmp(nm, "color-scheme")) {
                bool dk = strstr(ct, "dark") != NULL, lt = strstr(ct, "light") != NULL;
                return dk && !lt ? "dark" : lt && !dk ? "light" : NULL;
            }
        }
        if (ln && (!strcasecmp(ln, "html") || !strcasecmp(ln, "head"))) {
            const char *r = page_meta_scheme(c, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

static void page_frames_build(void) {
    extern int frame_api_paint_list(NodeId *iframes, NodeId *docs, JSContextHandle *ctxs, double *ws, double *hs, int cap);
    enum { MAXF = 32 };
    static NodeId iframes[MAXF], docs[MAXF];
    static JSContextHandle ctxs[MAXF];
    static double ws[MAXF], hs[MAXF];
    display_list_frames_clear();
    /* (CYBER_PAINT_FRAMES=0: frames not painted, to compare) */
    { const char *pf = cyber_getenv("CYBER_PAINT_FRAMES"); if (pf && pf[0] == '0') return; }
    int n = frame_api_paint_list(iframes, docs, ctxs, ws, hs, MAXF);
    for (int k = 0; k < n; k++) {
        HtmlDocument *fd = dom_snapshot_parsed(docs[k]);
        if (!fd) continue;
        html_document_find_roots(fd);
        LayoutContext *lc = (LayoutContext *)calloc(1, sizeof(LayoutContext));
        if (lc) {
            lc->js_ctx = ctxs[k];
            /* (print mode is the page's, not its frames') */
            bool held_print = g_css_print.on;
            g_css_print.on = false;
            /* (its iframe's color-scheme: what it prefers) */
            const char *held_cs = css_media_color_scheme();
            {
                const char *st = dom_get_attr_str(iframes[k], "style");
                const char *cs = st ? strstr(st, "color-scheme") : NULL;
                if (cs) {
                    const char *v = strchr(cs, ':');
                    char w[64] = "";
                    if (v) { size_t L = strcspn(v + 1, ";"); if (L > 63) L = 63; memcpy(w, v + 1, L); w[L] = 0; }
                    bool dk = strstr(w, "dark") != NULL, lt = strstr(w, "light") != NULL;
                    if (dk && !lt) css_media_set_color_scheme("dark");
                    else if (lt && !dk) css_media_set_color_scheme("light");
                    else cs = NULL;
                }
                if (!cs) {
                    /* (normal: the page's own, as its meta gives it) */
                    NodeId doc = dom_owner(iframes[k]);
                    const char *ms = doc ? page_meta_scheme(doc, 0) : NULL;
                    if (ms) css_media_set_color_scheme(ms);
                }
            }
            extern double frame_api_frame_zoom(NodeId iframe);
            double fz = frame_api_frame_zoom(iframes[k]);   /* (a zoomed iframe: its document in CSS pixels, scaled when painted) */
            if (!(fz > 0.0)) fz = 1.0;
            bool frame_laid = css_layout_run(lc, fd, NULL, ws[k] / fz, hs[k] / fz);
            css_media_set_color_scheme(held_cs);
            if (frame_laid) {
                css_layout_frame_content_note((uint32_t)iframes[k], lc);
                DisplayList dl;
                display_list_init(&dl);
                /* (its window's scroll) */
                double fsx = 0.0, fsy = 0.0;
                if (ctxs[k]) {
                    GCValue fg = JS_GetGlobalObject(ctxs[k]);
                    JS_ToFloat64(ctxs[k], &fsx, JS_GetPropertyStr(ctxs[k], fg, "scrollX"));
                    JS_ToFloat64(ctxs[k], &fsy, JS_GetPropertyStr(ctxs[k], fg, "scrollY"));
                    if (!(fsx == fsx)) fsx = 0.0;   /* (negative: a right-to-left or vertical-rl document) */
                    if (!(fsy == fsy) || fsy < 0.0) fsy = 0.0;
                }
                if (css_layout_build_display_list(lc, &dl)) display_list_frame_set((uint32_t)iframes[k], &dl, (float)fsx, (float)fsy, (float)fz);
                display_list_free(&dl);
            }
            /* (print mode back only now: a frame's display list not moved onto the page as the top document's is) */
            g_css_print.on = held_print;
            css_layout_tree_free(lc);
            free(lc);
        }
        html_document_free(fd);
    }
}

/* ---- Scroll anchoring of the page's own layouts (CSS Scroll Anchoring 1) ----
 * The forced layouts keep what the viewport shows in place (layout_api.c
 * lq_anchors_*); the page's frame layouts did not, so content growing above
 * the viewport (ads, images, embeds arriving) pushed what the user was reading
 * down under the scroll, as Chrome's anchoring doesn't.  Before a frame
 * layout: the first element the viewport shows, on the last layout's boxes,
 * and how far below the viewport's top it is; after: the viewport scrolled as
 * far as it moved (the tab hands the new scroll to the GPU process with the
 * frame).  CYBER_FRAME_ANCHOR=0 turns it off. */
static struct { NodeId node; double off; float scroll; bool on; } g_fanchor;

static int fanchor_select(const LayoutContext *lc, int p, double sy, double vw, double vh, int depth) {
    if (depth > 200) return -1;
    for (int c = lc->tree.nodes[p].first_child_idx; c >= 0; c = lc->tree.nodes[c].next_sibling_idx) {
        const LayoutBox *b = &lc->boxes[c];
        if (!b->s || b->s->display == CSS_DISPLAY_NONE || b->s->overflow_anchor_none || b->s->skipped) continue;
        if (b->s->position == CSS_POSITION_FIXED || b->s->position == CSS_POSITION_STICKY || b->s->position == CSS_POSITION_ABSOLUTE) continue;
        const HtmlNode *hn = css_layout_box_node((LayoutContext *)lc, c);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id) continue;
        double l = b->x, t = b->y, r = l + b->width, bm = t + b->height;
        bool has_kids = lc->tree.nodes[c].first_child_idx >= 0;
        bool empty = b->width <= 0.0 || b->height <= 0.0;
        if (empty || b->s->display == CSS_DISPLAY_INLINE) {
            if (!has_kids) continue;
            int in = fanchor_select(lc, c, sy, vw, vh, depth + 1);
            if (in >= 0) return in;
            continue;
        }
        if (r <= 0.0 || l >= vw || bm <= sy || t >= sy + vh) continue;
        if (t >= sy && bm <= sy + vh) return c;
        if (b->s->overflow != 0 && b->s->overflow_clip == 0) return c;
        int in = fanchor_select(lc, c, sy, vw, vh, depth + 1);
        return in >= 0 ? in : c;
    }
    return -1;
}

static bool fanchor_enabled(void) {
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_FRAME_ANCHOR"); env = !(e && e[0] == '0'); }
    return env != 0;
}

/* (before the layout: on its boxes as they are) */
static void fanchor_note(const LayoutContext *lc, int width, int height) {
    g_fanchor.on = false;
    if (!fanchor_enabled() || !g_ctx || lc->tree.count <= 0 || lc->tree.root_idx < 0) return;
    float y = (float)page_viewport_scroll();
    if (y <= 0.0f) return;              /* (at the very top nothing is being kept in view) */
    int root = lc->tree.root_idx;
    for (int c = lc->tree.nodes[root].first_child_idx; c >= 0; c = lc->tree.nodes[c].next_sibling_idx) {
        const HtmlNode *cn = css_layout_box_node((LayoutContext *)lc, c);
        if (cn && cn->type == HTML_NODE_ELEMENT && cn->tag_name && !strcasecmp(cn->tag_name, "body") && lc->boxes[c].s && lc->boxes[c].s->overflow_anchor_none) return;
    }
    if (lc->boxes[root].s && lc->boxes[root].s->overflow_anchor_none) return;
    int a = fanchor_select(lc, root, (double)y, (double)width, (double)height, 0);
    if (a < 0) return;
    g_fanchor.node = (NodeId)css_layout_box_node((LayoutContext *)lc, a)->store_id;
    g_fanchor.off = lc->boxes[a].y - (double)y;
    g_fanchor.scroll = y;
    g_fanchor.on = true;
}

/* (after it: the viewport moved with its anchor) */
static void fanchor_apply(const LayoutContext *lc) {
    if (!g_fanchor.on) return;
    g_fanchor.on = false;
    if (!g_ctx || !dom_valid(g_fanchor.node) || (float)page_viewport_scroll() != g_fanchor.scroll) return;
    for (int i = 0; i < lc->tree.count; i++) {
        const HtmlNode *hn = css_layout_box_node((LayoutContext *)lc, i);
        if (!hn || (NodeId)hn->store_id != g_fanchor.node) continue;
        const LayoutBox *b = &lc->boxes[i];
        if (!b->s || b->s->display == CSS_DISPLAY_NONE || b->s->overflow_anchor_none) return;
        double ny = b->y - g_fanchor.off;
        if (ny < 0.0) ny = 0.0;
        uint32_t to = (uint32_t)llround(ny);
        if (to != (uint32_t)g_fanchor.scroll) {
            static int log_ = -1;
            if (log_ < 0) log_ = cyber_getenv("CYBER_FRAME_ANCHOR_LOG") ? 1 : 0;
            if (log_) fprintf(stderr, "[anchor] frame layout moved node %u by %.1f: scroll %.0f -> %u\n", (unsigned)g_fanchor.node, ny - g_fanchor.scroll, g_fanchor.scroll, to);
            page_viewport_scroll_to(to);
        }
        return;
    }
}

void page_frame_build(PageFrame *f, HtmlDocument *doc, ImageCache *images, int width, int height) {
    /* (CYBER_LAYOUT_PHASES=n: every layout's phase times kept, their medians printed each n layouts) */
    {
        static int ph_ = -1;
        static uint64_t ph_at_;
        if (ph_ < 0) { const char *e_ = cyber_getenv("CYBER_LAYOUT_PHASES"); ph_ = e_ ? atoi(e_) : 0; if (ph_ > 0) { css_layout_bench_record(true); ph_at_ = g_layout_runs; } }
        if (ph_ > 0 && g_layout_runs - ph_at_ >= (uint64_t)ph_) { css_layout_bench_report("tab"); css_layout_bench_record(true); ph_at_ = g_layout_runs; }
    }
    extern void dom_validity_refresh(void);
    dom_validity_refresh();
    page_frames_build();
    /* (only repainting changes, a script's tween of opacity, color or transform, and no animation to sample:
     * no layout, the list drawn again) */
    bool po_ = false;
    {
        extern bool anim_any(void);
        extern bool anim_live_composited_only(void);
        /* (nothing moving: not the idle transitions' rows anim_any counts, which YouTube always has.  CYBER_PO_MOVING=0: those too) */
        static int pom_env_ = -1;
        if (pom_env_ < 0) { const char *e_ = cyber_getenv("CYBER_PO_MOVING"); pom_env_ = !(e_ && e_[0] == '0'); }
        /* (not over styles a flip freed: css_layout_styles_gone) */
        if (f->valid && f->layout.doc == doc && f == page_frame() && !css_layout_styles_gone(&f->layout) &&
            !((pom_env_ ? anim_moving_any() : anim_any()) && !anim_live_composited_only()))
            po_ = css_layout_paint_only(&f->layout, doc, (double)width, (double)height);
    }
    /* (only transforms that move, or nothing: the last list patched, css_layout_paint_only_moved;
     * CYBER_DL_PATCH_CHECK=1: built again too, and the two compared) */
    if (po_ && f == &g_frame && f->valid) {
        const int *mv_;
        int nmv_ = css_layout_paint_only_moved(&f->layout, &mv_);
        unsigned long long p0_ = gc_os_now_ns() / 1000;
        if (nmv_ >= 0 && display_list_patch(&f->layout, &f->dl, mv_, nmv_)) {
            g_frame_dl_gen = f->layout.layout_gen;
            { extern void webgpu_present_flush(void); webgpu_present_flush(); }
            static int chk_ = -1;
            if (chk_ < 0) chk_ = cyber_getenv("CYBER_DL_PATCH_CHECK") ? 1 : 0;
            if (chk_) {
                DisplayList ref_;
                display_list_init(&ref_);
                display_list_patch_target(&f->layout);
                bool rok_ = css_layout_build_display_list(&f->layout, &ref_);
                int bad_ = -1;
                if (rok_ && ref_.count == f->dl.count) {
                    for (int q = 0; q < ref_.count && bad_ < 0; q++) if (memcmp(&ref_.cmds[q], &f->dl.cmds[q], sizeof ref_.cmds[q])) bad_ = q;
                } else bad_ = -2;
                if (bad_ == -1 && ref_.mask_count != f->dl.mask_count) bad_ = -3;
                for (int q = 0; bad_ == -1 && q < ref_.mask_count; q++) if (memcmp(&ref_.masks[q], &f->dl.masks[q], sizeof ref_.masks[q])) bad_ = -4;
                if (bad_ != -1) {
                    fprintf(stderr, "[dl-patch] CHECK differs: %d (counts %d / %d, masks %d / %d)", bad_, f->dl.count, ref_.count, f->dl.mask_count, ref_.mask_count);
                    if (bad_ >= 0) {
                        const DisplayListCmd *a_ = &f->dl.cmds[bad_], *b_ = &ref_.cmds[bad_];
                        fprintf(stderr, ": type %d / %d, at %.2f,%.2f / %.2f,%.2f", a_->type, b_->type, a_->x, a_->y, b_->x, b_->y);
                        if (a_->type == DL_XFORM && b_->type == DL_XFORM) fprintf(stderr, ", xf e,f %.3f,%.3f / %.3f,%.3f", a_->u.xf[4], a_->u.xf[5], b_->u.xf[4], b_->u.xf[5]);
                        int nd_ = 0, last_ = bad_;
                        for (int q = bad_; q < ref_.count; q++) if (memcmp(&ref_.cmds[q], &f->dl.cmds[q], sizeof ref_.cmds[q])) { nd_++; last_ = q; }
                        fprintf(stderr, ", size %.1fx%.1f rgba %.2f,%.2f,%.2f,%.2f slot %d comp %d fix %d; %d differ, to %d", a_->w, a_->h, a_->r, a_->g, a_->b, a_->a, a_->slot, a_->comp, a_->fix, nd_, last_);
                    }
                    fprintf(stderr, "\n");
                } else fprintf(stderr, "[dl-patch] CHECK same (%d commands)\n", ref_.count);
                /* (the list built: what is drawn, and what is recorded for the next) */
                display_list_free(&f->dl);
                f->dl = ref_;
                if (!rok_) { f->valid = false; return; }
            }
            if (frame_log()) fprintf(stderr, "[frame] layout 0.0 ms, display list patched %.2f ms (%d commands)\n", (double)(gc_os_now_ns() / 1000 - p0_) / 1000.0, f->dl.count);
            return;
        }
    }
    /* The same document again (the layout mirror, updated in place): the
     * layout keeps its tree, restyles what changed and reuses the subtrees
     * that did not (css_layout_run); only the display list starts over. */
    if (f->valid && f->layout.doc == doc) {
        if (f == page_frame()) fanchor_note(&f->layout, width, height);
        display_list_free(&f->dl);
        f->valid = false;
    } else {
        g_fanchor.on = false;
        page_frame_free(f);
        memset(&f->layout, 0, sizeof(f->layout));
    }
    if (!page_quiet()) printf("Running CSS layout (%dx%d) ...\n", width, height);
    g_frame_layouts++;
    f->layout.js_ctx = g_ctx;
    f->layout.dump_path = layout_dump_path();
    bool ok;
    unsigned long long t0 = gc_os_now_ns() / 1000;
    {
        CP_SCOPE("css-layout");
        /* (a browser's tab: animations the compositor can run, given to it) */
        css_layout_comp_target(g_page_comp_anims && f == &g_frame ? &f->layout : NULL);
        {
            static int slots_env = -1;
            if (slots_env < 0) { const char *e_ = cyber_getenv("CYBER_GPU_SLOTS"); slots_env = e_ && e_[0] == '0' ? 0 : 1; css_layout_slots_enable(slots_env != 0); }
        }
        /* (laid out of this DOM already, by a query: taken as it is) */
        extern bool page_shared_current(int by, const HtmlDocument *doc, double vw, double vh);
        extern void page_shared_note(int by, const HtmlDocument *doc, double vw, double vh);
        bool adopt_ = f == page_frame() && page_shared_current(2, doc, (double)width, (double)height);
        if (adopt_) {
            ok = true;
        } else {
            /* (CYBER_DUP_LOG: each layout's DOM version, the forced layouts' too, layout_api.c) */
            extern uint64_t page_dom_version(void);
            extern uint64_t g_lq_dup_last_version;
            if (cyber_getenv("CYBER_DUP_LOG")) {
                uint64_t t0_ = gc_os_now_ns();
                ok = css_layout_run(&f->layout, doc, NULL, (double)width, (double)height);
                g_frame_dup_last_version = page_dom_version();
                fprintf(stderr, "[dup] frame layout at version %llu (forced layout's last %llu%s), %dx%d, %.1f ms\n",
                        (unsigned long long)page_dom_version(), (unsigned long long)g_lq_dup_last_version,
                        page_dom_version() == g_lq_dup_last_version ? ": the same DOM" : "", (int)width, (int)height, (double)(gc_os_now_ns() - t0_) / 1e6);
            } else if (po_) {
                ok = true;   /* (only repainting changes: their boxes' styles made again in place, css_layout_paint_only) */
            } else {
                /* (CYBER_FRAME_FLOW_REC=1: a frame's first layout keeps its flow for the next; multicol, line-clamp and subgrid gap reftests then come out wrong) */
                static int frec_ = -1;
                if (frec_ < 0) { const char *e_ = cyber_getenv("CYBER_FRAME_FLOW_REC"); frec_ = e_ && e_[0] == '1'; }
                if (frec_ && f == page_frame()) f->layout.flow_rec_built = true;
                ok = css_layout_run(&f->layout, doc, NULL, (double)width, (double)height);
            }
            /* (the page's layout, the queries' too: what they knew of it is of the one before) */
            if (f == page_frame() && !po_) { extern void layout_api_shared_relaid(void); layout_api_shared_relaid(); page_shared_note(1, doc, (double)width, (double)height); }
        }
    }
    unsigned long long t1 = gc_os_now_ns() / 1000;
    if (!ok) {
        printf("WARNING: css_layout_run() failed\n");
        css_layout_tree_free(&f->layout);
        return;
    }
    if (!page_quiet()) printf("Layout boxes: %d\n", f->layout.tree.count);
    if (!po_) css_layout_paint_only_note(&f->layout);
    /* (the frames at the sizes this layout gives their elements: once more if that's new) */
    {
        extern int frame_api_paint_list(NodeId *iframes, NodeId *docs, JSContextHandle *ctxs, double *ws, double *hs, int cap);
        extern void frame_api_note_box(NodeId iframe, double w, double h, double zoom);
        static int depth;
        bool moved = false;
        for (int i = 0; i < f->layout.tree.count && depth == 0; i++) {
            HtmlNode *n = css_layout_box_node(&f->layout, i);
            if (!n || n->type != HTML_NODE_ELEMENT || !n->store_id || !n->tag_name) continue;
            if (strcasecmp(n->tag_name, "iframe") && strcasecmp(n->tag_name, "object") && strcasecmp(n->tag_name, "embed") && strcasecmp(n->tag_name, "frame")) continue;
            const LayoutBox *b = &f->layout.boxes[i];
            if (b->s->display == CSS_DISPLAY_NONE) continue;
            if (page_frame_size_changed((uint32_t)n->store_id, b->content_width, b->content_height)) {
                frame_api_note_box((NodeId)n->store_id, b->content_width, b->content_height, b->s->zoom > 0.0f ? b->s->zoom : 1.0);
                moved = true;
            }
        }
        if (moved) {
            depth++;
            page_frames_build();
            ok = css_layout_run(&f->layout, doc, NULL, (double)width, (double)height);
            if (f == page_frame()) {
                extern void layout_api_shared_relaid(void);
                extern void page_shared_note(int by, const HtmlDocument *doc, double vw, double vh);
                layout_api_shared_relaid();
                page_shared_note(1, doc, (double)width, (double)height);
            }
            depth--;
            if (!ok) { css_layout_tree_free(&f->layout); return; }
        }
    }
    if (f == page_frame()) fanchor_apply(&f->layout);
    /* (the canvases' presented frames, sent off while the page ran on and laid out: here before it is drawn) */
    { extern void webgpu_present_flush(void); webgpu_present_flush(); }
    display_list_init(&f->dl);
    {
        CP_SCOPE("build-display-list");
        display_list_patch_target(f == &g_frame ? &f->layout : NULL);
        ok = css_layout_build_display_list(&f->layout, &f->dl);
        if (f == &g_frame) g_frame_dl_gen = f->layout.layout_gen;
    }
    /* (CYBER_DL_REPEAT=n, for profiling: the list built n times more) */
    {
        static int rep = -1;
        if (rep < 0) rep = cyber_getenv("CYBER_DL_REPEAT") ? atoi(cyber_getenv("CYBER_DL_REPEAT")) : 0;
        for (int k = 0; k < rep && ok; k++) {
            unsigned long long r0 = gc_os_now_ns();
            display_list_free(&f->dl);
            display_list_init(&f->dl);
            ok = css_layout_build_display_list(&f->layout, &f->dl);
            if (k == rep - 1) fprintf(stderr, "[dl-repeat] %d commands, %.2f ms a build\n", f->dl.count, (double)(gc_os_now_ns() - r0) / 1e6);
        }
    }
    if (frame_log()) {
        static uint64_t was_sub, was_box;
        uint64_t sub = 0, box = 0;
        unsigned rs_re = 0, rs_new = 0;
        css_layout_flow_stats(&sub, &box);
        css_layout_restyle_stats(&rs_re, &rs_new);
        fprintf(stderr, "[frame] layout %.1f ms (%d boxes; styles %u kept %u new; %llu subtrees of %llu boxes reused), display list %.1f ms (%d commands)\n",
                (double)(t1 - t0) / 1000.0, f->layout.tree.count, rs_re, rs_new,
                (unsigned long long)(sub - was_sub), (unsigned long long)(box - was_box),
                (double)(gc_os_now_ns() / 1000 - t1) / 1000.0, f->dl.count);
        was_sub = sub; was_box = box;
    }
    if (!ok) {
        printf("WARNING: css_layout_build_display_list() failed\n");
        display_list_free(&f->dl);
        css_layout_tree_free(&f->layout);
        return;
    }
    f->valid = true;
    g_frame_built_n++;
    g_frame_built_req = g_dom_layout_requests;
    /* Images first requested while building the list (mask images,
     * backgrounds) finish loading here, within a bound (a slow CDN must not
     * hold the frame): taken one turn at a time, each arrival laid the page
     * out again.  One that arrives later requests a layout
     * (on_image_progress), and the next turn builds the frame again.  An
     * interactive embedder paints now instead (page_set_frame_image_wait):
     * the page's thread does not wait on the network. */
    bool pending = g_frame_image_wait && image_cache_has_pending(images);
    if (g_frame_image_wait && !image_cache_wait_pending_ms(images, 1500)) {
        printf("Images still loading; painting without them for now\n");
    } else if (pending && frame_images_in_same_frame()) {
        static int depth;
        if (depth < 5) {
            depth++;
            page_frame_build(f, doc, images, width, height);
            depth--;
        }
    }
}

/* Before the page's first script: engine polyfills, diagnostics and the
 * CYBER_PRELUDE_JS hook. */
static void prepare_page_scripts(void) {
    /* Developer hook: CYBER_PRELUDE_JS=<file> is evaluated in the page
     * realm before any page script (instrumentation, polyfill tests). */
    {
        const char *prelude = cyber_getenv("CYBER_PRELUDE_JS");
        if (prelude && *prelude) {
            FILE *pf = fopen(prelude, "rb");
            if (pf) {
                fseek(pf, 0, SEEK_END);
                long psz = ftell(pf);
                fseek(pf, 0, SEEK_SET);
                char *pbuf = psz >= 0 ? (char *)malloc((size_t)psz + 1) : NULL;
                if (pbuf && fread(pbuf, 1, (size_t)psz, pf) == (size_t)psz) {
                    pbuf[psz] = 0;
                    GCValue pr = JS_Eval(g_ctx, pbuf, (size_t)psz, "<prelude>", JS_EVAL_TYPE_GLOBAL);
                    if (JS_IsException(pr)) {
                        GCValue exc = JS_GetException(g_ctx);
                        const char *es = JS_ToCString(g_ctx, exc);
                        fprintf(stderr, "[PRELUDE] exception: %s\n", es ? es : "?");
                    }
                }
                free(pbuf);
                fclose(pf);
            } else {
                fprintf(stderr, "[PRELUDE] cannot open %s\n", prelude);
            }
        }
    }
    js_quickjs_clear_captured_urls();
}

/* ------------------------------------------------------------------------- */
/* The page                                                                  */
/* ------------------------------------------------------------------------- */

static char *g_html;                /* the page as fetched */
static HtmlDocument *g_doc;         /* the native document of the JS DOM */
static PageFrame g_frame;           /* g_doc laid out */
void page_set_comp_anims(bool on) { g_page_comp_anims = on; }
/* (g_frame_dl_gen: the layout its list was built from; a query's since, of the same context, put its boxes elsewhere) */
/* A script animation's values on el at t, the page's animation clock (anim_now), as declarations into buf
 * (web_animations.js __cyberWebAnimSampleAt, which reads the timeline at performance time; t less the
 * time origin is that clock's moment, the same for every call); false none.  CYBER_SLOT_SAMPLE_ABS=0: at
 * the frame's time plus t's distance from now (the curve shifted by however far the two clocks sit apart). */
bool page_web_anim_sample(uint32_t el, double at, char *buf, size_t cap) {
    if (!g_ctx || !cap) return false;
    static int abs_ = -1;
    if (abs_ < 0) { const char *e_ = cyber_getenv("CYBER_SLOT_SAMPLE_ABS"); abs_ = !(e_ && e_[0] == '0'); }
    extern double timer_frame_now(void);
    extern double g_performance_time_origin;
    double dt = abs_ ? (at - g_performance_time_origin) - timer_frame_now() : at - anim_now();
    GCValue fn = JS_GetPropertyStr(g_ctx, JS_GetGlobalObject(g_ctx), "__cyberWebAnimSampleAt");
    if (!JS_IsFunction(g_ctx, fn)) return false;
    extern GCValue dom_js(JSContextHandle ctx, NodeId id);
    GCValue args[2] = { dom_js(g_ctx, (NodeId)el), JS_NewFloat64(g_ctx, dt) };
    GCValue r = JS_Call(g_ctx, fn, JS_UNDEFINED, 2, args);
    if (JS_IsException(r)) { JS_GetException(g_ctx); return false; }
    if (!JS_IsString(r)) return false;
    const char *t = JS_ToCString(g_ctx, r);
    if (!t) return false;
    snprintf(buf, cap, "%s", t);
    JS_FreeCString(g_ctx, t);
    return true;
}

/* The same at n times (at[k], the page's animation clock), each's declarations into buf + k * cap; ok[k]
 * whether it has them; false: none made (each asked alone then).  CYBER_SLOT_SAMPLE_MANY=0: false. */
bool page_web_anim_sample_many(uint32_t el, const double *at, int n, char *buf, size_t cap, bool *ok) {
    static int env = -1;
    if (env < 0) { const char *e_ = cyber_getenv("CYBER_SLOT_SAMPLE_MANY"); env = !(e_ && e_[0] == '0'); }
    if (!env || !g_ctx || !cap || n <= 0) return false;
    static int abs_ = -1;
    if (abs_ < 0) { const char *e_ = cyber_getenv("CYBER_SLOT_SAMPLE_ABS"); abs_ = !(e_ && e_[0] == '0'); }
    GCValue fn = JS_GetPropertyStr(g_ctx, JS_GetGlobalObject(g_ctx), "__cyberWebAnimSampleMany");
    if (!JS_IsFunction(g_ctx, fn)) return false;
    extern double timer_frame_now(void);
    extern double g_performance_time_origin;
    extern GCValue dom_js(JSContextHandle ctx, NodeId id);
    double fnow = timer_frame_now(), anow = anim_now();
    GCValue arr = JS_NewArray(g_ctx);
    for (int k = 0; k < n; k++)
        JS_SetPropertyUint32(g_ctx, arr, (uint32_t)k, JS_NewFloat64(g_ctx, abs_ ? (at[k] - g_performance_time_origin) - fnow : at[k] - anow));
    GCValue args[2] = { dom_js(g_ctx, (NodeId)el), arr };
    GCValue r = JS_Call(g_ctx, fn, JS_UNDEFINED, 2, args);
    if (JS_IsException(r)) { JS_GetException(g_ctx); return false; }
    if (!JS_IsArray(g_ctx, r)) return false;
    for (int k = 0; k < n; k++) {
        GCValue s = JS_GetPropertyUint32(g_ctx, r, (uint32_t)k);
        ok[k] = false;
        if (!JS_IsString(s)) continue;
        const char *t = JS_ToCString(g_ctx, s);
        if (!t) continue;
        snprintf(buf + (size_t)k * cap, cap, "%s", t);
        JS_FreeCString(g_ctx, t);
        ok[k] = true;
    }
    return true;
}

LayoutContext *page_comp_layout(void) {
    return g_page_comp_anims && g_frame.valid && g_frame.layout.layout_gen == g_frame_dl_gen && g_frame.layout.tree.count > 0 ? &g_frame.layout : NULL;
}
/* (the layout script queries read: the page's for its main document, layout_api.c) */
LayoutContext *page_shared_layout(JSContextHandle ctx) {
    return ctx && ctx == g_ctx ? &g_frame.layout : NULL;
}

/* Who laid the shared layout out last, and of what: a frame (1) or a query
 * (2) finding it laid out of the DOM as it is now, nothing else changed
 * and no animation running (a frame paints the compositor's at rest, a
 * query reads them as they are), takes it as it is.  CYBER_SHARED_ADOPT=0:
 * each lays it out. */
static struct { uint64_t gen, version, img_gen, relayouts; const HtmlDocument *doc; double vw, vh; int by; } g_shared_laid;
static int mv_env_ = -1;
void page_shared_note(int by, const HtmlDocument *doc, double vw, double vh) {
    extern uint64_t page_dom_version(void);
    extern uint64_t g_dom_relayout_requests;
    g_shared_laid.gen = g_frame.layout.layout_gen;
    g_shared_laid.version = page_dom_version();
    /* (as of its layout's start: a size that came in while it ran is not in it) */
    g_shared_laid.img_gen = g_frame.layout.run_gens ? g_frame.layout.run_img_gen : image_cache_size_generation();
    g_shared_laid.relayouts = g_dom_relayout_requests;
    g_shared_laid.doc = doc;
    g_shared_laid.vw = vw;
    g_shared_laid.vh = vh;
    /* (laid out with something moving: what it is depends on who laid it out, a frame paints the compositor's at rest.
     * Not the idle transitions' rows anim_any counts, which YouTube always has.  CYBER_SHARED_MOVING=0: those too) */
    if (mv_env_ < 0) { const char *e_ = cyber_getenv("CYBER_SHARED_MOVING"); mv_env_ = !(e_ && e_[0] == '0'); }
    g_shared_laid.by = (mv_env_ ? anim_moving_any() : g_frame.layout.laid_anims) ? 0 : by;
}
bool page_shared_current(int by, const HtmlDocument *doc, double vw, double vh) {
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_SHARED_ADOPT"); env = !(e && e[0] == '0'); }
    if (mv_env_ < 0) { const char *e_ = cyber_getenv("CYBER_SHARED_MOVING"); mv_env_ = !(e_ && e_[0] == '0'); }
    extern uint64_t page_dom_version(void);
    extern uint64_t g_dom_relayout_requests;
    static int slog_ = -1;
    if (slog_ < 0) slog_ = cyber_getenv("CYBER_SHARED_LOG") != NULL;
    if (slog_)
        fprintf(stderr, "[shared] ask %d: laid by %d, gen %d, version %d, img %d, relayouts %d, doc %d, vp %d, anims %d\n", by, g_shared_laid.by,
                g_shared_laid.gen == g_frame.layout.layout_gen, g_shared_laid.version == page_dom_version(), g_shared_laid.img_gen == image_cache_size_generation(),
                g_shared_laid.relayouts == g_dom_relayout_requests, g_shared_laid.doc == doc, g_shared_laid.vw == vw && g_shared_laid.vh == vh, (int)anim_moving_any());
    { static int dl_; if (slog_ && anim_any() && ++dl_ % 20 == 0) { extern void anim_debug_live(void); anim_debug_live(); } }
    return env && g_shared_laid.by == by && g_shared_laid.gen == g_frame.layout.layout_gen && g_frame.layout.tree.count > 0 &&
           g_shared_laid.version == page_dom_version() && g_shared_laid.img_gen == image_cache_size_generation() &&
           g_shared_laid.relayouts == g_dom_relayout_requests && g_shared_laid.doc == doc && g_shared_laid.vw == vw && g_shared_laid.vh == vh &&
           !(mv_env_ ? anim_moving_any() : anim_any());
}
const HtmlDocument *page_shared_doc(void) { return g_doc; }
static bool g_page_is_youtube;

bool page_engine_init(const PageHooks *hooks) {
    if (hooks) g_hooks = *hooks;
    return init_browser_context();
}

void page_engine_load_fonts(void) {
    register_font_table();
}

JSContextHandle page_engine_context(void) {
    return g_ctx;
}

void page_engine_finish(void) {
    finish_browser_context();
}

void page_engine_cleanup(void) {
    cleanup_browser_context();
}

bool page_pump(bool wait) {
    return pump_event_loop(g_ctx, wait);
}

ImageCache *page_image_cache(void) {
    return g_loop_images;
}

PageFrame *page_frame(void) {
    return &g_frame;
}

/* (g_frame_built_n/_req, above: frames whose layout was built, and the document's change count then;
 * frame_api_resize_tick reads its frames' sizes from that layout instead of forcing one of its own) */

/* Element id's box in the last frame's layout: rendered (it and no ancestor display: none; no box: not), its content
 * box's size and its zoom, as layout_api.c's layout_query_rendered/_content_size/_zoom read the query layout's.
 * False: no frame layout of the page's document. */
bool page_frame_box_info(uint32_t id, bool *rendered, double *w, double *h, double *zoom)
{
    PageFrame *f = &g_frame;
    LayoutContext *lc = &f->layout;
    *rendered = false; *w = *h = 0.0; *zoom = 1.0;
    if (!f->valid || !lc->ids || lc->tree.count <= 0 || !id) return false;
    int n = lc->base_count > 0 && lc->base_count < lc->tree.count ? lc->base_count : lc->tree.count;
    int idx = -1;
    for (int i = 0; i < n; i++) if (lc->ids[i] == id) { idx = i; break; }
    if (idx < 0) return true;
    bool shown = true;
    for (int i = idx; i >= 0; i = lc->tree.nodes[i].parent_idx)
        if (lc->boxes[i].s && lc->boxes[i].s->display == CSS_DISPLAY_NONE) { shown = false; break; }
    *rendered = shown;
    const LayoutBox *b = &lc->boxes[idx];
    if (!b->s) return true;
    *w = floor(b->width - b->s->border_left - b->s->border_right - b->s->padding_left - b->s->padding_right + 0.5);
    *h = floor(b->height - b->s->border_top - b->s->border_bottom - b->s->padding_top - b->s->padding_bottom + 0.5);
    *zoom = b->s->zoom > 0.0f ? (double)b->s->zoom : 1.0;
    return true;
}

char *page_serialize(void) {
    GCValue js_doc = get_global_document(g_ctx);
    GCValue doc_elem = JS_GetPropertyStr(g_ctx, js_doc, "documentElement");
    return html_serialize_js_node(g_ctx, doc_elem);
}

void page_prepare(const char *url) {
    const char *start_url = url;
    /* Make the start URL available to the DOM / URL resolution code. */
    g_cyber_start_url = start_url;
    { extern void http_set_page_origin(const char *url); http_set_page_origin(start_url); }
    g_page_is_youtube = strstr(start_url, "youtube.") != NULL;

    /* The image cache exists from the start so scripts reading
     * img.naturalWidth / img.complete start fetches early. */
    ImageCache *image_cache = image_cache_create();
    g_loop_images = image_cache;
    display_list_set_image_cache(image_cache);
    /* Image fetched/failed: fire load/error on its <img> elements and re-render. */
    image_cache_set_notify(image_cache, on_image_progress, NULL);

    /* Reflect the start URL in window.location so the engine reports the
     * correct origin, host, and pathname instead of a hardcoded default.
     * Also sync document.domain and document.baseURI to the resolved URL. */
    reflect_location(start_url);

    /* Enable dynamic <script src> loading before the initial page scripts run.
     * YouTube lazy-loads modules (including player modules and the masthead
     * bootstrap) by creating script elements from JS.  Parser-inserted scripts
     * are marked so they are not executed twice. */
    dom_enable_dynamic_script_loading();
}

bool page_load(void) {
    const char *start_url = g_cyber_start_url;
    const bool page_is_youtube = g_page_is_youtube;
    g_parsed = false;
    /* Parse the page into the document as it arrives and run each script
     * where the parser reaches it (HTML's model).  CYBER_STREAM_PARSE=0: parse
     * the whole page, then run every script (the old path). */
    bool scripts_prepared = false;
    HtmlPageStream *page_stream = NULL;
    {
        const char *sp = cyber_getenv("CYBER_STREAM_PARSE");
        if (!(sp && sp[0] == '0')) {
            prepare_page_scripts();
            scripts_prepared = true;
            html_page_stream_abandon();
            page_stream = html_page_stream_begin();
        }
    }
    size_t html_size = 0;
    char *html = NULL;
    {
        CP_SCOPE("fetch-start-page");
        html = fetch_start_page(start_url, &html_size, page_stream);
    }
    if (!html) {
        /* (the stream ends with the page: left open, it would keep the
         * next document in this process from streaming, and from being
         * parsed as XML) */
        if (page_stream) html_page_stream_finish(page_stream, NULL);
        return false;
    }
    g_html = html;

    /* Phase 3: execute page scripts, drain timers, dispatch lifecycle events,
     * and upgrade any custom elements defined during script execution. */
    {
        if (!page_quiet()) printf("Executing page scripts ...\n");
        if (!scripts_prepared) prepare_page_scripts();
        JsExecResult js_result;
        bool exec_ok = false;
        if (page_stream) {
            exec_ok = html_page_stream_finish(page_stream, &js_result);
            page_stream = NULL;
        } else {
            CP_SCOPE("execute-page-scripts");
            exec_ok = html_execute_page_scripts(html, &js_result);
        }
        if (exec_ok) {
            if (!page_quiet()) printf("Scripts executed: %d captured URLs\n", js_result.captured_url_count);
        } else {
            printf("WARNING: page script execution did not complete successfully\n");
        }

        if (cyber_getenv("CYBER_HOOK_BOOT")) {
            /* Instrument the kevlar boot chain: log ytsignals, the consumption
             * of window.getInitialData, and ytd-app's connectedCallback. */
            const char *hook_js =
                "(function(){"
                "  try {"
                "    var L = window.default_kevlar_base;"
                "    var app0 = document.querySelector('ytd-app');"
                "    console.error('[SIG] hook-time: dkb=' + typeof L + ' LU=' + (L ? typeof L.LU : '-')"
                "      + ' app=' + (app0 ? 'found' : 'NULL')"
                "      + ' gid=' + typeof window.getInitialData);"
                "    if (L) {"
                "      ['jJ','JC'].forEach(function(nm){"
                "        if (typeof L[nm] === 'function') {"
                "          var orig = L[nm];"
                "          L[nm] = function(e) {"
                "            try { console.error('[YTERR:' + nm + '] ' + (e && e.message ? e.message : e) + ' | ' + (e && e.stack ? String(e.stack).split('\\n').slice(0,4).join(' | ') : '')); } catch(x) {}"
                "            try { return orig.apply(this, arguments); } catch(x2) { console.error('[YTERR:' + nm + '] orig threw: ' + (x2 && x2.message)); }"
                "          };"
                "        }"
                "      });"
                "    }"
                "    if (L && L.LU) {"
                "      var inst = L.LU();"
                "      var ps = inst.processSignal;"
                "      inst.processSignal = function(s) {"
                "        console.error('[SIG] processSignal ' + s);"
                "        try { return ps.apply(this, arguments); } catch(e) { console.error('[SIG] ' + s + ' threw: ' + (e && e.message)); throw e; }"
                "      };"
                "    }"
                "    var gid = window.getInitialData;"
                "    Object.defineProperty(window, 'getInitialData', {"
                "      configurable: true,"
                "      get: function() { return gid; },"
                "      set: function(v) { console.error('[SIG] getInitialData set to ' + typeof v); gid = v; }"
                "    });"
                "    var app = document.querySelector('ytd-app');"
                "    if (app) {"
                "      var ccb = app.connectedCallback;"
                "      if (typeof ccb === 'function') {"
                "        app.connectedCallback = function() {"
                "          console.error('[SIG] ytd-app connectedCallback');"
                "          try { return ccb.apply(this, arguments); } catch(e) { console.error('[SIG] ytd-app ccb threw: ' + (e && e.message)); throw e; }"
                "        };"
                "      } else console.error('[SIG] ytd-app has no connectedCallback fn at hook time');"
                "    }"
                "  } catch(e) { console.error('[SIG] hook install failed: ' + (e && e.message)); }"
                "})();";
            GCValue hook_res = JS_Eval(g_ctx, hook_js, strlen(hook_js), "<boot_hook>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(hook_res)) {
                GCValue exc = JS_GetException(g_ctx);
                const char *es = JS_ToCString(g_ctx, exc);
                fprintf(stderr, "[SIG] hook eval EXCEPTION: %s\n", es ? es : "?");
            } else {
                fprintf(stderr, "[SIG] hook eval ok\n");
            }
        }
        if (page_dcl_now()) timer_microtask_checkpoint(g_ctx);
        else pump_due_work(g_ctx);

        /* Neutralise YouTube's error-logging paths before lifecycle timers fire.
         * The helper g.En("yt.logging.errors.log") creates empty objects along
         * the path if it is missing and then calls the result, which throws
         * "not a function" and aborts the app loader.  YouTube-only. */
        if (page_is_youtube) {
            const char *neutralise_log_js2 =
                "(function(){"
                "  try {"
                "    var yt = window.yt || (window.yt = {});"
                "    var logging = yt.logging || (yt.logging = {});"
                "    var errors = logging.errors || (logging.errors = {});"
                "    if (typeof errors.log !== 'function') { errors.log = function(){}; console.error('[NEUTRAL-EARLY] yt.logging.errors.log'); }"
                "    if (typeof errors.warn !== 'function') { errors.warn = function(){}; }"
                "  } catch(e) {}"
                "  if (window.ytcsi && typeof window.ytcsi.tick === 'function') { window.ytcsi.tick = function(){}; console.error('[NEUTRAL-EARLY] ytcsi.tick'); }"
                "})();";
            JS_Eval(g_ctx, neutralise_log_js2, strlen(neutralise_log_js2), "<neutralise_log_early>", JS_EVAL_TYPE_GLOBAL);
        }

        // Reclaim handles allocated by script execution before dispatching
        // lifecycle events.
        {
            CP_SCOPE("run-gc");
            /* (in the background: once the pages since the last one have
             * allocated 8 MB; a major cycle marks the whole platform heap,
             * some 9 ms of a core, more than a small page's own load) */
            static uint64_t s_at;
            uint64_t now = gc_allocated_bytes();
            if (!gc_is_background()) JS_RunGC(JS_GetRuntime(g_ctx));
            else if (now - s_at >= (8u << 20)) { s_at = now; gc_request_cycle(true); }
        }

        if (!page_quiet()) printf("Dispatching DOMContentLoaded and load events ...\n");
        page_mark("scripts done");
        {
            CP_SCOPE("lifecycle-events");
            /* (a script sent the page elsewhere as it loaded: its load won't come) */
            extern bool frame_api_nav_pending(void);
            if (!frame_api_nav_pending()) dispatch_page_lifecycle_events(g_ctx);
        }
        {
            CP_SCOPE("pump-after-lifecycle");
            pump_due_work(g_ctx);
        }

        // Upgrade any custom elements that were defined during script execution.
        // This lets Polymer run connectedCallback and stamp shadow-DOM content
        // on the existing server-rendered skeleton.
        {
            CP_SCOPE("upgrade-custom-elements");
            if (!page_quiet()) fprintf(stderr, "[UPGRADE-DOC] invoking customElements.upgrade\n");
            fflush(stderr);

            const char *upgrade_doc_js =
                "if (window.customElements && typeof window.customElements.upgrade === 'function' && document) {"
                "  var app = document.querySelector('ytd-app');"
                "  try { window.customElements.upgrade(app || document.documentElement); } catch(e) {}"
                "} else {"
                "  var log = (typeof __bgmdwnldr_log !== 'undefined') ? __bgmdwnldr_log : null;"
                "  if (log) try { log('[UPGRADE-DOC] no upgrade function'); } catch(x) {}"
                "}";
            {
                /* Bound the upgrade pass: it can hard-loop on pathological DOMs;
                 * on timeout, log the stack to find the loop. */
                struct upgrade_timeout_state uts;
                clock_gettime(CLOCK_MONOTONIC, &uts.start);
                uts.limit = 60.0;
                JS_SetInterruptHandler(JS_GetRuntime(g_ctx), upgrade_timeout_handler, &uts);
                GCValue ures = JS_Eval(g_ctx, upgrade_doc_js, strlen(upgrade_doc_js), "<upgrade_doc>", JS_EVAL_TYPE_GLOBAL);
                JS_SetInterruptHandler(JS_GetRuntime(g_ctx), NULL, NULL);
                if (JS_IsException(ures)) {
                    GCValue exc = JS_GetException(g_ctx);
                    const char *es = JS_ToCString(g_ctx, exc);
                    fprintf(stderr, "[UPGRADE-DOC] eval EXCEPTION: %s\n", es ? es : "?");
                    GCValue stk = JS_GetPropertyStr(g_ctx, exc, "stack");
                    const char *ss = JS_ToCString(g_ctx, stk);
                    if (ss) fprintf(stderr, "[UPGRADE-DOC] stack:\n%s\n", ss);
                    fflush(stderr);
                }
            }
            if (!page_quiet()) fprintf(stderr, "[UPGRADE-DOC] done\n");
            fflush(stderr);

            /* Everything from here to the end of this scope is YouTube-app
             * bootstrapping: neutralising yt.logging.errors, triggering the
             * 'script-load-dpj' app loader, re-upgrading ytd-app, and firing
             * the ytsignals "ci" signal.  Skip it entirely for non-YouTube
             * pages. */
            if (page_is_youtube) {
            /* YouTube's error-logging wrappers (_.JC) catch exceptions and forward
             * them to yt.logging.errors.log.  In the emulator the logging path
             * itself throws ("not a function"), so real errors get lost and
             * timers/appLoad abort.  Neutralise the global loggers so wrapped
             * callbacks fail gracefully. */
            {
                const char *neutralise_log_js =
                    "(function(){"
                    "  var ytle = window.yt && window.yt.logging && window.yt.logging.errors;"
                    "  if (ytle) {"
                    "    if (typeof ytle.log === 'function') { ytle.log = function(){}; console.error('[NEUTRAL] yt.logging.errors.log'); }"
                    "    if (typeof ytle.warn === 'function') { ytle.warn = function(){}; }"
                    "  }"
                    "  if (window.ytcsi && typeof window.ytcsi.tick === 'function') {"
                    "    window.ytcsi.tick = function(){}; console.error('[NEUTRAL] ytcsi.tick');"
                    "  }"
                    "})();";
                JS_Eval(g_ctx, neutralise_log_js, strlen(neutralise_log_js), "<neutralise_log>", JS_EVAL_TYPE_GLOBAL);
            }

            /* YouTube's app loader normally fires on a 'script-load-dpj' event
             * or ytsignals callback.  In our emulator those signals are missing,
             * so the app stays in its disable-upgrade skeleton state.  Manually
             * run the loader to remove disable-upgrade and let ytd-app stamp. */
            const char *app_load_js =
                "console.error('[APP-LOAD] typeof=' + typeof appLoad + ' window=' + typeof window.appLoad + ' schedule=' + typeof scheduleAppLoad);"
                "var cp = window.yt && window.yt.player && window.yt.player.Application && (window.yt.player.Application.createAlternate || window.yt.player.Application.create);"
                "console.error('[APP-LOAD] createPlayer typeof=' + typeof cp);"
                "var __cyber_old_yterr = window.yterr; window.yterr = false;"
                "if (typeof appLoad === 'function') { try { appLoad(); console.error('[APP-LOAD] triggered'); } catch(e) { console.error('[APP-LOAD] err', e.message, e.stack); } }"
                "else if (window.appLoad && typeof window.appLoad === 'function') { try { window.appLoad(); console.error('[APP-LOAD] triggered via window'); } catch(e) { console.error('[APP-LOAD] err', e.message, e.stack); } }"
                "else { console.error('[APP-LOAD] not found'); }"
                "window.yterr = __cyber_old_yterr;";
            JS_Eval(g_ctx, app_load_js, strlen(app_load_js), "<app_load>", JS_EVAL_TYPE_GLOBAL);

            /* Re-upgrade now that disable-upgrade has been removed. */
            {
                const char *reupgrade_js =
                    "if (window.customElements && typeof window.customElements.upgrade === 'function') {"
                    "  var app = document.querySelector('ytd-app');"
                    "  try { window.customElements.upgrade(app || document.documentElement); } catch(e) {}"
                    "}";
                JS_Eval(g_ctx, reupgrade_js, strlen(reupgrade_js), "<reupgrade>", JS_EVAL_TYPE_GLOBAL);
            }

            /* The app's rendering phase is gated on the ytsignals "ci" signal,
             * fired by the app element's Polymer attached() callback, which is
             * delivered now.  Firing it from here as well came too early: when
             * it worked (it usually threw), the watch page stopped half built
             * (~2,200 nodes).  CYBER_FIRE_CI=1 still fires it. */
            if (cyber_getenv("CYBER_FIRE_CI")) {
                const char *fire_ci_js =
                    "(function(){"
                    "  try {"
                    "    var L = window.default_kevlar_base;"
                    "    if (L && L.LU) { L.LU().processSignal('ci'); console.error('[CI] fired via dkb'); }"
                    "    else if (window.ytsignals && typeof window.ytsignals.getInstance === 'function') {"
                    "      var inst = window.ytsignals.getInstance();"
                    "      if (inst && typeof inst.processSignal === 'function') { inst.processSignal('ci'); console.error('[CI] fired via ytsignals'); }"
                    "      else console.error('[CI] no processSignal');"
                    "    } else console.error('[CI] no signals API');"
                    "  } catch(e) { console.error('[CI] fire failed: ' + (e && e.message)); }"
                    "})();";
                JS_Eval(g_ctx, fire_ci_js, strlen(fire_ci_js), "<fire_ci>", JS_EVAL_TYPE_GLOBAL);
                pump_due_work(g_ctx);
            }
            }
            }

        if (cyber_getenv("CYBER_DIAG_SIGNALS")) {
            const char *diag_js =
                "(function(){"
                "  var pm = document.querySelector('ytd-page-manager');"
                "  console.error('[DIAG] pm children=' + (pm ? pm.childElementCount : -1));"
                "  var ytdapp = document.querySelector('ytd-app');"
                "  console.error('[DIAG] ytd-app inst=' + (ytdapp && ytdapp.inst ? 'yes' : 'no'));"
                "  if (ytdapp) { try { console.error('[DIAG] ytd-app ownProps=' + Object.getOwnPropertyNames(ytdapp).filter(function(n){return n[0]!='_';}).slice(0,40).join(',')); } catch(e){console.error('[DIAG] ownProps err');} }"
                "  if (ytdapp) { console.error('[DIAG] polymerController=' + (ytdapp.polymerController ? 'yes' : 'no') + ' controllerProxy=' + (ytdapp.controllerProxy ? 'yes' : 'no')); }"
                "  var sig = (window.ytsignals && window.ytsignals.getInstance) ? window.ytsignals.getInstance() : null;"
                "  console.error('[DIAG] ytsignals inst=' + (sig ? 'yes' : 'no'));"
                "  try { console.error('[DIAG] Promise native=' + (function(){ var s = ''+Promise.resolve; return s.indexOf('native') >= 0; })() + ' Promise.name=' + Promise.name + ' mm?=' + (window.default_kevlar_base && window.default_kevlar_base.mm ? 'y' : '?')); } catch(e) { console.error('[DIAG] promise check err'); }"
                "  try { var rid = window.requestAnimationFrame(function(){}); console.error('[DIAG] RAF src=' + (''+window.requestAnimationFrame).slice(0,90) + ' returnedId=' + rid); } catch(e) { console.error('[DIAG] RAF check err ' + e.message); }"
                "  try { console.error('[DIAG] Promise str=' + (''+Promise).slice(0,120)); console.error('[DIAG] Promise===mm:' + (window.default_kevlar_base && window.default_kevlar_base.mm ? (Promise === window.default_kevlar_base.mm) : 'n/a')); } catch(e) {}"
                "  if (sig && sig.processSignal) { sig.processSignal('ci'); console.error('[DIAG] fired ci via ytsignals'); }"
                "})();";
            JS_Eval(g_ctx, diag_js, strlen(diag_js), "<diag_signals>", JS_EVAL_TYPE_GLOBAL);
            pump_timers_and_jobs(g_ctx);
            const char *diag2_js =
                "(function(){"
                "  var pm = document.querySelector('ytd-page-manager');"
                "  console.error('[DIAG] after ci: pm children=' + (pm ? pm.childElementCount : -1));"
                "  var w = document.querySelectorAll('ytd-watch-flexy');"
                "  console.error('[DIAG] ytd-watch-flexy count=' + w.length);"
                "})();";
            JS_Eval(g_ctx, diag2_js, strlen(diag2_js), "<diag_signals2>", JS_EVAL_TYPE_GLOBAL);
            pump_timers_and_jobs(g_ctx);
            const char *diag3_js =
                "(function(){"
                "  var sig = (window.ytsignals && window.ytsignals.getInstance) ? window.ytsignals.getInstance() : null;"
                "  if (sig && sig.processSignal) { sig.processSignal('eocs'); sig.processSignal('eor'); console.error('[DIAG] fired eocs+eor via ytsignals'); }"
                "})();";
            JS_Eval(g_ctx, diag3_js, strlen(diag3_js), "<diag_signals3>", JS_EVAL_TYPE_GLOBAL);
            pump_timers_and_jobs(g_ctx);
            const char *diag4_js =
                "(function(){"
                "  console.error('[DIAG4] loadInitialData=' + typeof window.loadInitialData + ' getInitialData=' + typeof window.getInitialData + ' getDataPromise=' + typeof window.getDataPromise);"
                "  var app = document.querySelector('ytd-app');"
                "  var pc = app && app.polymerController;"
                "  console.error('[DIAG4] pc.data=' + (pc && pc.data ? 'yes' : 'no') + ' pc.root=' + (pc && pc.root ? 'yes' : 'no') + ' pc.loadData=' + (pc ? typeof pc.loadData : 'n/a'));"
                "  console.error('[DIAG4] pm pc=' + (pm && pm.polymerController ? 'yes' : 'no') + ' pm.isConnected=' + (pm && pm.isConnected) + ' pm.shadowRoot=' + (pm && pm.shadowRoot ? 'yes' : 'no') + ' pm.__shady=' + (pm && pm.__shady ? 'yes' : 'no'));"
                "  var allpm = document.querySelectorAll('ytd-page-manager');"
                "  console.error('[DIAG4] pm count=' + allpm.length);"
                "  var realpm = allpm[0];"
                "  if (realpm) { var pp = window.__cyber_eventComposedPath ? window.__cyber_eventComposedPath(realpm) : []; console.error('[DIAG4] pm path len=' + pp.length + ' tags=' + pp.map(function(n){return n.tagName||('#'+n.nodeType);}).slice(0,12).join('>')); }"
                "  var app2 = document.querySelector('ytd-app');"
                "  if (app2) { var la = app2['__listeners_attached']; console.error('[DIAG4] app listeners_attached=' + (la ? la.length : 'none')); }"
                "  for (var pmi = 0; pmi < allpm.length && pmi < 6; pmi++) { var pX = allpm[pmi]; console.error('[DIAG4] pm['+pmi+'] parent=' + (pX.parentNode ? pX.parentNode.tagName : 'null') + ' conn=' + pX.isConnected + ' pc=' + (pX.polymerController?'yes':'no') + ' kids=' + pX.childElementCount); }"
                "  console.error('[DIAG4] pm parent=' + (pm && pm.parentNode && pm.parentNode.tagName) + ' rootNode=' + (pm && pm.getRootNode && pm.getRootNode().nodeType));"
                "  var pm = document.querySelector('ytd-page-manager');"
                "  if (pm && pm.pagePool) {"
                "    try { var r = pm.preparePage('watch'); console.error('[DIAG4] preparePage ran'); } catch(e){ console.error('[DIAG4] preparePage threw: ' + (e && e.message)); }"
                "    var w = pm.pagePool.pageNameToElement.get('watch');"
                "    console.error('[DIAG4] after preparePage: watch el=' + (w ? 'yes' : 'no') + ' isAttached=' + (w && w.isAttached));"
                "  }"
                "})();";
            GCValue d4 = JS_Eval(g_ctx, diag4_js, strlen(diag4_js), "<diag_signals4>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(d4)) {
                GCValue exc = JS_GetException(g_ctx);
                const char *es = JS_ToCString(g_ctx, exc);
                fprintf(stderr, "[DIAG4] eval exception: %s\n", es ? es : "?");
                fflush(stderr);
            }
            pump_timers_and_jobs(g_ctx);
        }

        // ytInitialData injection removed: the page is expected to fetch its
        // own initial data through standard fetch/XHR now.
    }

    /* The JS DOM populated by html_execute_page_scripts is now the source of
     * truth.  Mark it dirty so the quiescence loop performs an initial layout. */
    dom_request_layout();

    if (g_hooks.loaded) g_hooks.loaded();
    image_api_scan(g_ctx);
    return true;
}

void page_close(void) {
    page_frame_free(&g_frame);
    if (g_doc) html_document_free(g_doc);
    g_doc = NULL;
    display_list_set_image_cache(NULL);
    image_cache_destroy(g_loop_images);
    g_loop_images = NULL;
    free(g_html);
    g_html = NULL;
}

void timer_api_reset(void);
void scheduler_reset(void);
void dom_fetch_reset(void);
void import_map_reset(void);
void dom_store_reset(void);

void dom_api_reset(void);
void frame_api_reset(void);
void media_api_reset(void);
void gc_cleanup(void);

/* Ready the engine for another document in this process (a same-site
 * navigation): the last one's frame, document and images go (page_close),
 * the state its scripts left on the native side (timers, scheduled tasks,
 * fetches, the import map, frames, media, the DOM), its JS runtime, and then
 * the whole JS heap at once (the runtime keeps its shapes, and so what they
 * reach, as roots): a new runtime holds nothing the last page made. */
#ifdef _WIN32
#include <windows.h>
static unsigned long long page_tick_now(void) { static LARGE_INTEGER f_; LARGE_INTEGER c_; if (!f_.QuadPart) QueryPerformanceFrequency(&f_); QueryPerformanceCounter(&c_); return (unsigned long long)(c_.QuadPart * 1000 / f_.QuadPart); }   /* (the tab's load_ms clock: the load event to the millisecond, not the 15.6 ms tick) */
static double load_trace_now(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t = { .LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime };
    return (double)(t.QuadPart % 1000000000ull) / 1e4;
}
/* (the same clock, for other files' logs: CYBER_MEDIA_LOG) */
double cyber_wall_ms_now(void) { return load_trace_now(); }
/* CYBER_STATIC_DIFF=<file> (diagnostic): the image's writable sections before
 * and after a reset's init_browser_context, and the words it changed, as
 * "<rva hex> <before hex> <after hex>" lines appended to the file. */
typedef struct { uint8_t *at; size_t n; uint8_t *copy; } StaticSect;
static int static_sections(StaticSect *out, int max) {
    HMODULE mod = GetModuleHandleA(NULL);
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)mod + dos->e_lfanew);
    IMAGE_SECTION_HEADER *sh = IMAGE_FIRST_SECTION(nt);
    int n = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && n < max; i++) {
        if (!(sh[i].Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
        out[n].at = (uint8_t *)mod + sh[i].VirtualAddress;
        out[n].n = sh[i].Misc.VirtualSize & ~(size_t)7;
        out[n].copy = NULL;
        n++;
    }
    return n;
}
static uint8_t *g_sd_after[8];   /* (each section after the last init) */
static void static_diff_write(StaticSect *ss, int n, const char *path0) {
    char path[600];
    snprintf(path, sizeof path, "%s.%lu", path0, (unsigned long)GetCurrentProcessId());   /* (a file per process) */
    FILE *f = fopen(path, "a");
    if (!f) return;
    uint8_t *base = (uint8_t *)GetModuleHandleA(NULL);
    fprintf(f, "# reset\n");
    for (int k = 0; k < n; k++) {
        if (!ss[k].copy) continue;
        for (size_t i = 0; g_sd_after[k] && i < ss[k].n; i += 8) {
            uint64_t pre, post, last;
            memcpy(&pre, ss[k].copy + i, 8);
            memcpy(&post, ss[k].at + i, 8);
            memcpy(&last, g_sd_after[k] + i, 8);
            unsigned long long rva = (unsigned long long)(ss[k].at + i - base);
            if (pre != last && post == last) fprintf(f, "R %llx %llx %llx\n", rva, (unsigned long long)pre, (unsigned long long)last);
            else if (post != last && post != pre) fprintf(f, "V %llx %llx %llx\n", rva, (unsigned long long)last, (unsigned long long)post);
        }
        free(ss[k].copy);
        if (!g_sd_after[k]) g_sd_after[k] = (uint8_t *)malloc(ss[k].n);
        if (g_sd_after[k]) memcpy(g_sd_after[k], ss[k].at, ss[k].n);
    }
    fclose(f);
}
#else
static unsigned long long page_tick_now(void) { return 0; }
#endif

/* CYBER_HEAP_DIFF=<file> (diagnostic): the process heaps' busy blocks before
 * and after a reset's init: those init changed (same place and size, other
 * bytes) or made, each with the image's words that point into it. */
typedef struct { uintptr_t a; size_t n; uint64_t h; } HBlk;
static int hblk_cmp(const void *x, const void *y) {
    uintptr_t a = ((const HBlk *)x)->a, b = ((const HBlk *)y)->a;
    return a < b ? -1 : a > b;
}
static HBlk *heap_blocks(size_t *pn) {
    HANDLE heaps[64];
    DWORD nh = GetProcessHeaps(64, heaps);
    size_t n = 0, cap = 1 << 16;
    HBlk *v = (HBlk *)VirtualAlloc(NULL, cap * sizeof(HBlk) * 64, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!v) return NULL;
    for (DWORD k = 0; k < nh && k < 64; k++) {
        if (!HeapLock(heaps[k])) continue;
        PROCESS_HEAP_ENTRY e;
        e.lpData = NULL;
        while (HeapWalk(heaps[k], &e)) {
            if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY)) continue;
            if (n >= cap * 64) break;
            uint64_t h = 1469598103934665603ull;
            const uint8_t *p = (const uint8_t *)e.lpData;
            for (size_t i = 0; i < e.cbData; i++) { h ^= p[i]; h *= 1099511628211ull; }
            v[n].a = (uintptr_t)e.lpData; v[n].n = e.cbData; v[n].h = h; n++;
        }
        HeapUnlock(heaps[k]);
    }
    qsort(v, n, sizeof(HBlk), hblk_cmp);
    *pn = n;
    return v;
}
static void heap_diff_write(HBlk *b, size_t nb, HBlk *a, size_t na, const char *path) {
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "# reset\n");
    StaticSect ss[8];
    int nss = static_sections(ss, 8);
    uint8_t *base = (uint8_t *)GetModuleHandleA(NULL);
    size_t j = 0;
    for (size_t i = 0; i < na; i++) {
        while (j < nb && b[j].a < a[i].a) j++;
        const char *what = NULL;
        if (j < nb && b[j].a == a[i].a && b[j].n == a[i].n) { if (b[j].h != a[i].h) what = "changed"; }
        else what = "new";
        if (!what) continue;
        fprintf(f, "%s %zu", what, a[i].n);
        int refs = 0;
        for (int k = 0; k < nss && refs < 4; k++)
            for (size_t w = 0; w + 8 <= ss[k].n && refs < 4; w += 8) {
                uintptr_t v;
                memcpy(&v, ss[k].at + w, 8);
                if (v >= a[i].a && v < a[i].a + a[i].n) { fprintf(f, " %llx", (unsigned long long)(ss[k].at + w - base)); refs++; }
            }
        if (!refs) {
            /* (the GC heap's words, then the other blocks') */
            extern int gc_snap_find_pointer(uintptr_t lo, uintptr_t hi, char *out, size_t cap);
            char where[160];
            if (gc_snap_find_pointer(a[i].a, a[i].a + a[i].n, where, sizeof where)) fprintf(f, " gc:%s", where);
            else
                for (size_t q = 0; q < na && !refs; q++) {
                    if (a[q].n > (1u << 22)) continue;
                    const uintptr_t *w = (const uintptr_t *)a[q].a;
                    for (size_t t = 0; t < a[q].n / 8; t++)
                        if (w[t] >= a[i].a && w[t] < a[i].a + a[i].n) { fprintf(f, " blk:%zu+%zu", a[q].n, t * 8); refs++; break; }
                }
        }
        fputc('\n', f);
    }
    fclose(f);
}

/* The last document's runtime freed and its heap wiped (kept for the next). */
static void engine_teardown(void) {
    extern JSRuntimeHandle g_js_runtime;
    extern JSContextHandle g_js_context;
    g_js_runtime = GC_HANDLE_NULL;
    g_js_context = GC_HANDLE_NULL;
    if (SAFE_VALID(g_rt)) JS_FreeRuntimeBeforeWipe(g_rt);
    g_rt = GC_HANDLE_NULL;
    g_ctx = GC_HANDLE_NULL;
    g_global = JS_UNDEFINED;
    {
        extern void gc_keep_heap_once(void);
        if (!getenv("CYBER_GC_NOKEEP")) gc_keep_heap_once();    /* (the next heap takes this one's memory: no page faults) */
    }
    gc_cleanup();
}

bool page_engine_reset(void) {
    uint64_t t0 = gc_os_now_ns();
    page_close();
    html_page_stream_abandon();
    {
        extern void js_quickjs_net_forget(void);
        extern void worker_api_reset(void);
        js_quickjs_net_forget();
        worker_api_reset();
        { extern void image_api_reset_pending(void); image_api_reset_pending(); }
        { extern void platform_api_reset_shared(void); platform_api_reset_shared(); }
        anim_reset();
    }
    timer_api_reset();
    scheduler_reset();
    dom_fetch_reset();
    import_map_reset();
    extern JSRuntimeHandle g_js_runtime;
    css_document_state_destroy(g_js_runtime);
    /* (the snapshot back, for this origin: the runtime stays until then, the
     * native side's resets below seeing the last heap as they would its wipe) */
    bool restore = g_esnap.have && JS_SnapshotHave() && !strcmp(g_snap_origin, g_next_origin) && !getenv("CYBER_GC_NOKEEP");
    if (!restore) engine_teardown();
    else {
        /* (the resets below see no runtime, as after a teardown) */
        extern JSContextHandle g_js_context;
        g_js_runtime = GC_HANDLE_NULL;
        g_js_context = GC_HANDLE_NULL;
    }
    uint64_t t1 = gc_os_now_ns();
    uint64_t t2 = t1;
    dom_store_reset();
    { extern void dom_parse_dsd_sheets_reset(void); dom_parse_dsd_sheets_reset(); }
    display_list_canvas_reset();
    canvas2d_reset_all();
    font_feature_values_reset();
    /* (the next document's store ids are the last one's again) */
    css_layout_forget_document();
    layout_api_invalidate();
    dom_api_reset();
    frame_api_reset();
    media_api_reset();
    anim_api_reset();
    { extern void http_preloads_reset(void); http_preloads_reset(); }
    { extern long g_rt_realm_floor; g_rt_realm_floor = -1; }   /* (a page's preloads are its own) */
    layout_scroll_reset();
    {
        extern void computed_style_reset(void);
        computed_style_reset();
        font_registry_forget_faces();
        css_reg_reset();
    }
    g_css_render_features = 0;
    css_media_set_color_scheme(NULL);
    g_css_print.on = false;   /* (print mode is one document's) */
    g_dom_needs_layout = 0;
    if (restore) {
        JSRuntimeHandle rt;
        JSContextHandle ctx;
        if (JS_SnapshotRestore(&rt, &ctx)) {
            engine_snap_restored(rt, ctx);
            js_quickjs_setup_initial_dom();
            if (getenv("CYBER_TAB_CPU"))
                fprintf(stderr, "[engine] reset: restored, %.1f ms\n", (gc_os_now_ns() - t0) / 1e6);
            return true;
        }
        /* (it could not be: the last runtime goes, and a setup makes another) */
        engine_teardown();
        (void)0;
    }
#ifdef _WIN32
    StaticSect ss[8];
    int nss = 0;
    const char *sd = getenv("CYBER_STATIC_DIFF");
    if (sd) {
        nss = static_sections(ss, 8);
        for (int k = 0; k < nss; k++) { ss[k].copy = (uint8_t *)malloc(ss[k].n); if (ss[k].copy) memcpy(ss[k].copy, ss[k].at, ss[k].n); }
    }
#endif
    const char *hd = getenv("CYBER_HEAP_DIFF");
    size_t hb_n = 0, ha_n = 0;
    HBlk *hb = hd ? heap_blocks(&hb_n) : NULL;
    bool ok = init_browser_context();
    if (hb) {
        HBlk *ha = heap_blocks(&ha_n);
        if (ha) { heap_diff_write(hb, hb_n, ha, ha_n, hd); VirtualFree(ha, 0, MEM_RELEASE); }
        VirtualFree(hb, 0, MEM_RELEASE);
    }
#ifdef _WIN32
    if (sd) static_diff_write(ss, nss, sd);
#endif
    if (getenv("CYBER_TAB_CPU"))
        fprintf(stderr, "[engine] reset: free %.1f ms, heap %.1f ms, new %.1f ms\n", (t1 - t0) / 1e6, (t2 - t1) / 1e6,
                (gc_os_now_ns() - t2) / 1e6);
    return ok;
}

/* The window's size as scripts and layout queries see it: the size frames
 * are laid out at.  A change fires "resize" at the window. */
void page_set_viewport(int width, int height) {
    if (!SAFE_VALID(g_ctx) || width <= 0 || height <= 0) return;
    GCValue global = JS_GetGlobalObject(g_ctx);
    GCValue win = JS_GetPropertyStr(g_ctx, global, "window");
    if (!JS_IsObject(win)) return;
    int32_t w = 0, h = 0;
    JS_ToInt32(g_ctx, &w, JS_GetPropertyStr(g_ctx, win, "innerWidth"));
    JS_ToInt32(g_ctx, &h, JS_GetPropertyStr(g_ctx, win, "innerHeight"));
    if (w == width && h == height) return;
    JS_SetPropertyStr(g_ctx, win, "innerWidth", JS_NewInt32(g_ctx, width));
    JS_SetPropertyStr(g_ctx, win, "innerHeight", JS_NewInt32(g_ctx, height));
    JS_SetPropertyStr(g_ctx, win, "outerWidth", JS_NewInt32(g_ctx, width));
    JS_SetPropertyStr(g_ctx, win, "outerHeight", JS_NewInt32(g_ctx, height));
    dom_request_relayout();
    /* (the images whose srcset or <picture> pick may differ now: looked at after the next layout) */
    { extern void image_api_env_changed(void); image_api_env_changed(); }
    if (g_css_print.on) return;   /* (printing: the page box, no resize of the window) */
    static const char fire[] = "window.dispatchEvent(new Event('resize'))";
    GCValue r = JS_Eval(g_ctx, fire, sizeof(fire) - 1, "<resize>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) JS_GetException(g_ctx);
}

/* Off for a hidden tab: page_turn lays nothing out (what changed waits). */
static bool g_rendering = true;
void timer_set_raf_paused(bool paused);
void page_set_rendering(bool on) {
    g_rendering = on;
    timer_set_raf_paused(!on);
}

static unsigned g_frames_built;
static unsigned long long g_frames_wall_us, g_frames_cpu_us;

void page_frame_stats(unsigned *frames, double *wall_ms, double *cpu_ms) {
    if (frames) *frames = g_frames_built;
    if (wall_ms) *wall_ms = (double)g_frames_wall_us / 1000.0;
    if (cpu_ms) *cpu_ms = (double)g_frames_cpu_us / 1000.0;
}

/* The boxes this layout leaves with less to scroll: at what's left, with
 * their events (CSSOM View). */
static void page_scroll_clamp(void) {
    if (!g_dom_scrolls.n || !g_frame.valid) return;
    const LayoutContext *l = &g_frame.layout;
    for (int i = 0; i < l->tree.count; i++) {
        float x, y, ox, oy;
        if (l->boxes[i].s->overflow == 0 || !css_layout_box_offset(l, i, &x, &y)) continue;
        NodeId id = css_layout_box_node(l, i)->store_id;
        dom_scroll_get(id, &ox, &oy);
        if (x == ox && y == oy) continue;
        dom_scroll_set(id, x, y);
        layout_scroll_queue(g_ctx, id);
    }
}

/* (CYBER_LAYOUT_WHO=1: also the frames the turn lays out for animations, and scroll frames laid out
 * again for styles a flip freed (dom_request_layout names the rest)) */
static int layout_who_env(void)
{
    static int v = -1;
    if (v < 0) v = getenv("CYBER_LAYOUT_WHO") ? 1 : 0;
    return v;
}

/* Animations that loop for ever (a spinner, a pulse) lay the page out again
 * at every frame, which a large page can't afford (Wikipedia's article page:
 * 130 ms a frame for a pulsing dot).  In a browser's tab their frames come as
 * the page can afford them: spaced half as long as the last one took to
 * build (16 ms to 1 s; two thirds of the main thread at most), and none while the user's input
 * is coming in (half a second after the last), so a scroll's frame never
 * waits behind one.  The GPU process draws only what such a frame changed
 * (TG_DAMAGE). */
bool g_page_anim_throttle;
bool g_dom_anim_layout;                 /* (such a frame wanted: anim_api_tick) */
bool g_dom_anim_frame_due;              /* (an animation's frame wanted, at the frame interval: anim_api_tick) */
static double g_last_layout_ms;
static unsigned long long g_anim_layout_at, g_input_at, g_anim_due_at;
void page_set_anim_throttle(bool on) { g_page_anim_throttle = on; }
void page_note_input(void) { g_input_at = gc_os_now_ns() / 1000000ull; }
/* (ms since the last input the page was given; huge before any) */
/* (a same-document navigation: history.pushState of the top document, dom_events.js via __cyberNavNote) */
static unsigned long long g_nav_at;
void page_note_nav(void) { g_nav_at = gc_os_now_ns() / 1000000ull; }
unsigned long long page_ms_since_nav(void) { return g_nav_at ? gc_os_now_ns() / 1000000ull - g_nav_at : ~0ull >> 1; }
unsigned long long page_ms_since_input(void) { return g_input_at ? gc_os_now_ns() / 1000000ull - g_input_at : ~0ull >> 1; }

void page_turn(bool run_timers, bool wait, int width, int height, PageTurn *out) {
    { extern void timer_task_mark(void); timer_task_mark(); }
    /* (the size its frames lay out at: for the style set compiled while the document comes) */
    { extern void css_layout_warm_viewport(double vw, double vh); css_layout_warm_viewport((double)width, (double)height); }
    bool had_timers = false;
    bool had_images = false;
    out->new_frame = false;
    /* CYBER_TURN_LOG=1: each turn's tasks and frame, ms */
    static int turn_log = -1;
    if (turn_log < 0) turn_log = cyber_getenv("CYBER_TURN_LOG") ? atoi(cyber_getenv("CYBER_TURN_LOG")) : 0;
    uint64_t tl0_ = turn_log ? gc_os_now_ns() : 0, tl1_ = 0;
    unsigned long long pump_cpu0_ = platform_thread_cpu_us();
    {
        CP_SCOPE("pump-timers");
        if (run_timers) had_timers = pump_event_loop(g_ctx, wait);
    }
    unsigned long long pump_cpu_ = platform_thread_cpu_us() - pump_cpu0_;
    if (turn_log) tl1_ = gc_os_now_ns();
    {
        CP_SCOPE("process-images");
        had_images = image_cache_process_pending(g_loop_images);
    }
    if (g_dom_anim_layout && !g_dom_needs_layout && g_rendering) {
        unsigned long long now = gc_os_now_ns() / 1000000ull;
        double gap = g_last_layout_ms * 0.5;
        gap = gap < 16.0 ? 16.0 : gap > 1000.0 ? 1000.0 : gap;
        if (now - g_input_at >= 500 && (double)(now - g_anim_layout_at) >= gap) {
            g_dom_needs_layout = 1;
            if (layout_who_env()) fprintf(stderr, "[layout-who] anim-layout\n");
            g_anim_layout_at = now;
            { extern uint64_t g_anim_frame; g_anim_frame++; }
        }
    }
    /* (an animation that isn't only loops nor only the compositor's: laid out once a frame, the
     * display's (requestAnimationFrame's) -- the values it samples are that frame's, as a browser's) */
    if (g_dom_anim_frame_due && g_rendering) {
        extern unsigned long long timer_frame_ms(void);
        unsigned long long now = gc_os_now_ns() / 1000000ull;
        if (g_dom_needs_layout || now - g_anim_due_at + 1 >= timer_frame_ms()) {
            if (layout_who_env()) fprintf(stderr, "[layout-who] anim-frame-due%s\n", g_dom_needs_layout ? " (already)" : "");
            g_dom_needs_layout = 1;
            g_anim_due_at = now;
            g_dom_anim_frame_due = false;
            { extern uint64_t g_anim_frame; g_anim_frame++; }
        }
    }
    if (g_dom_needs_layout) g_dom_anim_layout = false;   /* (any layout samples them) */
    {
        /* (CYBER_ANIM_LIVE_LOG: the running animations, once a second) */
        static int alog = -1;
        static unsigned long long alog_at;
        if (alog < 0) alog = cyber_getenv("CYBER_ANIM_LIVE_LOG") ? 1 : 0;
        unsigned long long now_ = gc_os_now_ns() / 1000000ull;
        if (alog && now_ - alog_at >= 1000) {
            alog_at = now_;
            extern void anim_debug_live(void);
            fprintf(stderr, "[anim-live] %llu\n", now_);
            anim_debug_live();
        }
    }
    if (g_dom_needs_layout && !g_rendering) {
        /* Not rendered (a hidden tab): its images load all the same, as a
         * browser's do in a background tab (laid out once it is shown). */
        static uint64_t scanned;
        uint64_t stamp = dom_change_stamp();
        if (stamp != scanned) {
            scanned = stamp;
            image_api_scan(g_ctx);
        }
    }
    /* (a page busy with script, turn after turn: its frames at most every CYBER_BUSY_FRAME_MS (100 ms, as Chrome's
     * rendering-starvation threshold), the script going on in between; with input in the last 500 ms, or a turn
     * that ran under 30 ms of script, each as before.  A YouTube playlist switch drew ~45 frames, each ~8 ms of
     * layout and display list on the page thread, between the jobs that start the next video.  0: off) */
    static int busy_ms_ = -1;
    static unsigned long long busy_frame_at_;
    if (busy_ms_ < 0) { const char *e_ = cyber_getenv("CYBER_BUSY_FRAME_MS"); busy_ms_ = e_ ? atoi(e_) : 100; }
    unsigned long long bnow_ = gc_os_now_ns() / 1000000ull;
    /* (only after the document's load event: its load's frames as they were -- held, YouTube's watch page loaded
     * ~75-170 ms later; and a document's first frames never) */
    static unsigned long long busy_inits_ = ~0ull;
    static int busy_doc_frames_;
    if (busy_inits_ != (unsigned long long)g_inits) { busy_inits_ = (unsigned long long)g_inits; busy_doc_frames_ = 0; }
    /* (CYBER_BUSY_ACCUM=1: the script of every turn since the last frame counts, not the one turn's -- YouTube's
     * scheduler runs its jobs in slices under 30 ms) */
    static int busy_acc_env_ = -1;
    static unsigned long long busy_acc_;
    if (busy_acc_env_ < 0) { const char *e_ = cyber_getenv("CYBER_BUSY_ACCUM"); busy_acc_env_ = e_ && e_[0] == '1'; }
    busy_acc_ += pump_cpu_;
    unsigned long long busy_cpu_ = busy_acc_env_ ? busy_acc_ : pump_cpu_;
    bool busy_hold_ = busy_ms_ > 0 && g_load_end_inits == g_inits && busy_doc_frames_ >= 3 && busy_cpu_ >= 30000 && bnow_ - g_input_at >= 500 &&
                      bnow_ - busy_frame_at_ < (unsigned long long)busy_ms_;
    /* (CYBER_FRAME_SHARE=<percent>: frames at most that share of the page thread -- after one that took C ms, the next
     * waits until the rest has had its part.  YouTube's video switch spent 40-80% of its first 1.5 s building
     * frames, each a whole layout and display list, while the jobs that start the next video waited.  Not with
     * input in the last 500 ms, before the load event, nor after a frame under 4 ms (a patched one); and only with
     * other work waiting (a timer due, a network reply or piece to hand over): a page drawing with rAF alone, a game,
     * draws as before.  0: off) */
    static int share_ = -1;
    if (share_ < 0) { const char *e_ = cyber_getenv("CYBER_FRAME_SHARE"); share_ = e_ ? atoi(e_) : 0; if (share_ >= 100) share_ = 0; }
    extern bool js_quickjs_net_ready(void);
    /* (and in the 2.5 s after a same-document navigation, CYBER_NAV_FRAME_SHARE (33) whether or not other work waits:
     * an SPA's switch to new content -- YouTube's next video built ~16% of its first 0.75 s as frames of a page half
     * changed, the jobs that start the video waiting.  A game draws as before: it doesn't navigate.  0: off) */
    static int nav_share_ = -1;
    if (nav_share_ < 0) { const char *e_ = cyber_getenv("CYBER_NAV_FRAME_SHARE"); nav_share_ = e_ ? atoi(e_) : 33; if (nav_share_ >= 100) nav_share_ = 0; }
    bool in_nav_ = nav_share_ > 0 && g_nav_at && bnow_ - g_nav_at < 2500;
    int eff_share_ = in_nav_ ? nav_share_ : share_;
    /* (the click that navigated doesn't count as input here; input after the navigation does) */
    if (!busy_hold_ && eff_share_ > 0 && g_load_end_inits == g_inits && busy_doc_frames_ >= 3 &&
        (bnow_ - g_input_at >= 500 || (in_nav_ && g_input_at <= g_nav_at)) && g_last_layout_ms >= 4.0 &&
        (in_nav_ || timer_next_due_ms() <= page_time_ms() || js_quickjs_net_ready())) {
        double since_end_ = (double)(bnow_ - busy_frame_at_) - g_last_layout_ms;
        if (since_end_ < g_last_layout_ms * (100 - eff_share_) / eff_share_) busy_hold_ = true;
    }
    /* (held: its images found all the same, as a frame would, their loads not waiting for the next one) */
    if (busy_hold_ && g_dom_needs_layout && g_rendering) image_api_scan(g_ctx);
    if (g_dom_needs_layout && g_rendering && !busy_hold_) {
        busy_frame_at_ = bnow_;
        busy_acc_ = 0;
        busy_doc_frames_++;
        g_dom_needs_layout = 0;
        unsigned long long wall0 = gc_os_now_ns() / 1000, cpu0 = platform_thread_cpu_us();

        GCValue js_doc = get_global_document(g_ctx);
        image_api_scan(g_ctx);
        unsigned long long scanned = gc_os_now_ns() / 1000;

        HtmlDocument *new_doc = NULL;
        {
            CP_SCOPE("rebuild-doc");
            new_doc = html_document_from_js_dom_frame(g_ctx, js_doc);
        }
        if (frame_log()) {
            fprintf(stderr, "[frame] at %llu ms: image scan %.1f ms, mirror update %.1f ms\n",
                    (unsigned long long)page_clock_now_ms(), (double)(scanned - wall0) / 1000.0,
                    (double)(gc_os_now_ns() / 1000 - scanned) / 1000.0);
            /* What changed since the last frame (CYBER_FRAME_LOG=2: the elements). */
            static uint64_t seen;
            const HtmlMirrorChange *ch = NULL;
            size_t nch = 0;
            if (new_doc && html_mirror_changes(new_doc, seen, &ch, &nch)) {
                unsigned kinds[4] = { 0 };
                for (size_t i = 0; i < nch; i++) if (ch[i].kind < 4) kinds[ch[i].kind]++;
                fprintf(stderr, "[frame] changes: %u attrs, %u children, %u sheets\n", kinds[1], kinds[2], kinds[3]);
                if (atoi(cyber_getenv("CYBER_FRAME_LOG")) >= 2)
                    for (size_t i = 0; i < nch && i < 6; i++) {
                        NodeId id = ch[i].id;
                        const char *cls = id ? dom_get_attr_str(id, "class") : NULL;
                        const char *idv = id ? dom_get_attr_str(id, "id") : NULL;
                        fprintf(stderr, "[frame]   %s <%s#%s.%.60s>\n", ch[i].kind == 1 ? "attrs" : ch[i].kind == 2 ? "children" : "sheets",
                                id ? dom_tag_name(id) : "?", idv ? idv : "", cls ? cls : "");
                    }
            }
            seen = html_mirror_change_seq();
        }
        /* (its title and the start of its body printed for a new document only: the same one again each frame
         * searched the whole tree for its title) */
        bool doc_fresh = new_doc && new_doc != g_doc;
        if (new_doc && new_doc == g_doc) {
            html_document_free(new_doc);   /* (the same document: one reference is enough) */
        } else if (new_doc) {
            if (frame_log()) fprintf(stderr, "[frame] a new document (was %p): the frame's layout starts over\n", (void *)g_doc);
            page_frame_free(&g_frame);   /* it refers into the old document */
            if (g_doc) html_document_free(g_doc);
            g_doc = new_doc;
        }
        if (new_doc) {

            /* Print metadata from the rebuilt native document. */
            if (!page_quiet() && doc_fresh) {
                const char *title = get_title_text(g_doc);
                printf("Title: %s\n", title ? title : "(none)");
                printf("DOM nodes: %d\n", g_doc->array.count);
                print_body_snippet(g_doc);
            }

            /* CSS is applied by the layout engine (css_layout_run) which
             * has its own complete stylesheet collection + selector matching
             * pipeline.  No separate CSS application step is needed here. */

            page_frame_build(&g_frame, g_doc, g_loop_images, width, height);
            out->new_frame = g_frame.valid;
            page_scroll_clamp();
            { extern void image_api_env_scan(JSContextHandle ctx); image_api_env_scan(g_ctx); }
            /* (their events want a turn) */
            if (anim_cancels_due()) timer_anim_wake(g_ctx);
        } else {
            printf("WARNING: failed to rebuild native document from JS DOM\n");
        }
        g_frames_built++;
        g_last_layout_ms = (double)(gc_os_now_ns() / 1000 - wall0) / 1000.0;
        g_frames_wall_us += gc_os_now_ns() / 1000 - wall0;
        g_frames_cpu_us += platform_thread_cpu_us() - cpu0;
    }
    /* (only scrolled: the same layout, a new list) */
    if (g_dom_scrolls.paint && g_rendering && g_frame.valid) {
        { extern void webgpu_present_flush(void); webgpu_present_flush(); }
        display_list_free(&g_frame.dl);
        /* (a layout whose styles a flip freed since, by the query layouts' passes: laid out again, not read;
         * Gemini's chat, scrolled, read a list item's freed ::marker record) */
        if (layout_who_env() && css_layout_styles_gone(&g_frame.layout)) fprintf(stderr, "[layout-who] styles-gone\n");
        if (css_layout_styles_gone(&g_frame.layout)) page_frame_build(&g_frame, g_doc, g_loop_images, width, height);
        else
        g_frame.valid = css_layout_build_display_list(&g_frame.layout, &g_frame.dl);
        g_frame_dl_gen = g_frame.layout.layout_gen;
        out->new_frame = g_frame.valid;
    }
    out->had_timers = had_timers;
    out->had_images = had_images;
    if (turn_log) {
        uint64_t tl2_ = gc_os_now_ns();
        if (tl2_ - tl0_ > 20000000ull || turn_log > 1)
            fprintf(stderr, "[turn] %.1f ms: tasks %.1f ms (%d turns), frame %.1f ms%s at %.1f\n", (double)(tl2_ - tl0_) / 1e6, (double)(tl1_ - tl0_) / 1e6,
                    g_pump_iterations, (double)(tl2_ - tl1_) / 1e6, out->new_frame ? " (built)" : "", (double)tl0_ / 1e6);
    }
}

void page_request_layout(void) {
    dom_request_layout();
}

GCValue dom_element_at(JSContextHandle ctx, LayoutContext *layout, double x, double y);

void page_wheel(double x, double y, int dy) {
    GCValue input = JS_GetPropertyStr(g_ctx, JS_GetGlobalObject(g_ctx), "__cyberInput");
    GCValue fn = JS_IsObject(input) ? JS_GetPropertyStr(g_ctx, input, "wheel") : JS_UNDEFINED;
    if (!JS_IsFunction(g_ctx, fn)) return;
    GCValue args[4] = { JS_NewFloat64(g_ctx, x), JS_NewFloat64(g_ctx, y), JS_NewInt32(g_ctx, 0), JS_NewInt32(g_ctx, dy) };
    if (JS_IsException(JS_Call(g_ctx, fn, input, 4, args))) JS_GetException(g_ctx);
}

/* (a box's overflow down: 0 visible, 1 hidden, 2 auto, 3 scroll, 4 clip) */
static int box_overflow_y(const LayoutBox *b) {
    if (!b->s) return 0;
    if (b->s->ovf_axv) return b->s->ovf_axv >> 4;
    return b->s->overflow_clip ? 4 : b->s->overflow;
}

uint32_t page_wheel_boxes(int32_t (*out)[4], uint32_t max) {
    if (!g_frame.valid) return 0;
    const LayoutContext *l = &g_frame.layout;
    uint32_t n = 0;
    /* (a viewport the user can't scroll, its overflow hidden or clip down (the root's, or the body's when the root's is
     *  visible): all of it the page's to judge, so the GPU process never scrolls it by itself (Gemini's root is
     *  overflow hidden, its content taller)) */
    int root = l->tree.root_idx;
    if (root >= 0 && max > 0) {
        int oy = box_overflow_y(&l->boxes[root]);
        if (oy == 0) {
            int c = l->tree.nodes[root].first_child_idx;
            if (c >= 0) oy = box_overflow_y(&l->boxes[c]);
        }
        if (oy == 1 || oy == 4) {
            out[0][0] = out[0][1] = 0;
            out[0][2] = out[0][3] = INT32_MAX;
            return 1;
        }
    }
    for (int i = 0; i < l->tree.count; i++) {
        const LayoutBox *b = &l->boxes[i];
        if (b->s->overflow < 2 || !css_layout_box_scrolls(l, i)) continue;
        /* (one the wheel can't move down: overflow-y hidden or clip -- Apple's galleries, overflow: scroll hidden,
         * took every wheel over them to the tab, the page scrolled at its frame rate there) */
        int oy_ = box_overflow_y(b);
        if (oy_ != 2 && oy_ != 3) continue;
        double mx, my, dx, dy;
        bool fixed;
        css_layout_box_max(l, i, &mx, &my);
        if (my <= 0.0) continue;
        if (n == max) {
            /* (too many to say: the whole page) */
            out[0][0] = out[0][1] = 0;
            out[0][2] = out[0][3] = INT32_MAX;
            return 1;
        }
        css_layout_box_scrolled(l, i, &dx, &dy, &fixed);
        out[n][0] = (int32_t)(b->x - dx);
        out[n][1] = (int32_t)(b->y - dy + (fixed ? page_viewport_scroll() : 0));
        out[n][2] = (int32_t)(b->x - dx + b->width);
        out[n][3] = (int32_t)(b->y - dy + b->height + (fixed ? page_viewport_scroll() : 0));
        n++;
    }
    return n;
}

GCValue page_element_at(double x, double y) {
    if (!g_frame.valid) return JS_NULL;
    return dom_element_at(g_ctx, &g_frame.layout, x, y);
}

uint32_t page_content_height(void) {
    if (!g_frame.valid || g_frame.layout.tree.root_idx < 0) return 0;
    double right = 0.0, bottom = 0.0;
    int root = g_frame.layout.tree.root_idx;
    const LayoutBox *b = &g_frame.layout.boxes[root];
    if (b->y + b->height > bottom) bottom = b->y + b->height;
    css_layout_extent(&g_frame.layout, root, &right, &bottom);
    return bottom > 1e6 ? 1000000u : (uint32_t)ceil(bottom);
}

uint32_t page_viewport_scroll(void) {
    float x = 0.0f, y = 0.0f;
    if (g_dom_scrolls.n && g_ctx) dom_scroll_get(dom_node_of(get_global_document(g_ctx)), &x, &y);
    return (uint32_t)y;
}

void page_viewport_scroll_to(uint32_t y) {
    if (!g_ctx || y == page_viewport_scroll()) return;
    NodeId d = dom_node_of(get_global_document(g_ctx));
    float x = 0.0f, oy;
    dom_scroll_get(d, &x, &oy);
    dom_scroll_set(d, x, (float)y);
    layout_scroll_queue(g_ctx, d);
}

const char *page_title(void) {
    return g_doc ? get_title_text(g_doc) : NULL;
}

/* The page's address as its location has it now (history.pushState and fragments change it in place). */
const char *page_url(void) {
    static char buf[16384 + 1];
    if (!SAFE_VALID(g_ctx)) return NULL;
    GCValue loc = JS_GetPropertyStr(g_ctx, JS_GetGlobalObject(g_ctx), "location");
    GCValue h = JS_IsObject(loc) ? JS_GetPropertyStr(g_ctx, loc, "href") : JS_UNDEFINED;
    const char *s = JS_IsString(h) ? JS_ToCString(g_ctx, h) : NULL;
    if (JS_HasException(g_ctx)) JS_GetException(g_ctx);
    if (!s) return NULL;
    snprintf(buf, sizeof buf, "%s", s);
    JS_FreeCString(g_ctx, s);
    return buf;
}

bool page_needs_layout(void) {
    return g_dom_needs_layout != 0;
}

/* Something to show yet: the page's stylesheets are here, and the
 * document's <body> holds an element or text that is not white space
 * (what browsers hold the first paint for). */
bool page_first_paint_ready(void) {
    if (css_layout_stylesheets_pending()) return false;     /* (render-blocking sheets) */
    NodeId html = DOM_NULL, body = DOM_NULL;
    for (NodeId c = dom_first_child(g_dom_document); c && !html; c = dom_next_sibling(c))
        if (dom_kind(c) == DOM_K_ELEMENT) html = c;
    for (NodeId c = html ? dom_first_child(html) : DOM_NULL; c && !body; c = dom_next_sibling(c))
        if (dom_kind(c) == DOM_K_ELEMENT && dom_tag_name(c) && !strcmp(dom_tag_name(c), "body")) body = c;
    for (NodeId c = body ? dom_first_child(body) : DOM_NULL; c; c = dom_next_sibling(c)) {
        if (dom_kind(c) == DOM_K_ELEMENT) return true;
        if (dom_kind(c) == DOM_K_TEXT) {
            uint32_t n = 0;
            const char *t = dom_text(c, &n);
            for (uint32_t i = 0; t && i < n; i++)
                if (!isspace((unsigned char)t[i])) return true;
        }
    }
    return false;
}

/* A number that changes with every DOM mutation (tree, attribute, text). */
uint64_t page_dom_version(void) {
    return g_dom.structure_version + g_dom.attr_version + g_dom.text_version;
}

bool page_refresh_videos(void) {
    return g_loop_images && media_refresh_video_frames(g_loop_images);
}

bool page_video_playing(void) {
    return media_video_playing();
}

void page_wait_for_work(unsigned long long quiet_from, unsigned long long quiet_ms) {
    CP_SCOPE("wait-images");
    unsigned long long begun = page_clock_wait_begin();
    if (js_quickjs_network_pending() > 0) js_quickjs_net_wait(50);
    else if (virtual_time_idle()) {
        /* Nothing in flight: skip ahead to the next timer, or to the end
         * of the quiet window. */
        unsigned long long now = page_time_ms();
        unsigned long long target = quiet_ms ? quiet_from + quiet_ms : now + 100;
        unsigned long long next = timer_next_due_ms();
        if (next != (unsigned long long)-1 && next < target) target = next;
        page_time_advance(target > now ? target - now : 1);
    } else image_cache_wait_progress(g_loop_images, 100);
    page_clock_wait_end(begun);
}

/* (CYBER_LOAD_TRACE: the calling thread's CPU time, ms: what a load cost
 * the main thread whatever the network did) */
double page_load_trace_cpu(void)
{
#ifdef _WIN32
    FILETIME c_, e_, k_, u_;
    if (!GetThreadTimes(GetCurrentThread(), &c_, &e_, &k_, &u_)) return 0.0;
    unsigned long long k = ((unsigned long long)k_.dwHighDateTime << 32) | k_.dwLowDateTime;
    unsigned long long u = ((unsigned long long)u_.dwHighDateTime << 32) | u_.dwLowDateTime;
    return (double)(k + u) / 10000.0;
#else
    return 0.0;
#endif
}
