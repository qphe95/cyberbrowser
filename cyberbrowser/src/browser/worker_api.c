/*
 * worker_api.c - dedicated workers (HTML 10.2), run on the page's thread.
 *
 * new Worker(url) (and new SharedWorker(url), its port the one it talks
 * through) gets a realm of its own in the page's runtime, set up as
 * a window's is and then made a worker's: the DOM interfaces not exposed to
 * workers (idl_table.inc) and the document go, and its global is a
 * DedicatedWorkerGlobalScope with postMessage, importScripts and a
 * WorkerLocation.  Its script runs, and the messages both ways are
 * delivered, as tasks of the event loop (worker_api_tick); a message is
 * cloned through JSON.
 *
 * The workers are rows of flat arrays; the tasks a queue of them.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_internal.h"
#include "dom_store.h"
#include "http_download.h"
#include "worker_thread.h"

extern NodeId g_dom_document;

enum { WT_START, WT_TO_WORKER, WT_TO_OWNER, WT_ERROR, WT_ERROR_EVENT };

/* (Content Security Policy: browser/dom_api.c, browser/frame_api.c) */
int dom_csp_check(JSContextHandle ctx, const char *kind, const char *url, GCValue el, int flags);
bool dom_csp_fetch(JSContextHandle ctx, const char *kind, GCValue el, int flags, const char *url, HttpBuffer *out, char *err, size_t errlen);
void csp_of_headers(const char *h, size_t n, bool ro, char *out, size_t cap);

typedef struct WorkerTask {
    int kind, w;
    char *json;                 /* a message, as JSON ("null" for undefined) */
} WorkerTask;

static struct {
    int n, cap;
    JSContextHandle *owner, *ctx;   /* the realm that made it, its own (0 until started) */
    GCValue *obj;               /* the Worker object (rooted) */
    char **url, **src;          /* src: the script of a blob: URL */
    char **csp;                 /* the policies its creator's (csp.js serialize) for a local-scheme URL; NULL none */
    unsigned char *closed, *shared, *module;   /* module: { type: 'module' }, its script a module */
    unsigned char *csecure;                     /* (its creator a secure context: a data: URL worker's own secureness) */
    WThread **thr;              /* a worker on a thread of its own (worker_thread.c); NULL one on this thread */
} W;

static char *prefetch_thread_script(JSContextHandle owner, const char *url);
static WorkerTask *g_tasks;
static int g_ntasks, g_captasks;

static void task_push(int kind, int w, char *json) {
    if (g_ntasks == g_captasks) {
        g_captasks = g_captasks ? g_captasks * 2 : 16;
        g_tasks = (WorkerTask *)realloc(g_tasks, (size_t)g_captasks * sizeof(WorkerTask));
    }
    g_tasks[g_ntasks++] = (WorkerTask){ kind, w, json };
}

static int worker_new(JSContextHandle owner, GCValue obj, const char *url, bool shared) {
    if (W.n == W.cap) {
        int cap = W.cap ? W.cap * 2 : 8;
#define G(f) W.f = realloc(W.f, (size_t)cap * sizeof(*W.f))
        G(owner); G(ctx); G(obj); G(url); G(src); G(csp); G(closed); G(shared); G(module); G(csecure); G(thr);
#undef G
        W.cap = cap;
    }
    int w = W.n++;
    W.owner[w] = owner;
    W.ctx[w] = GC_HANDLE_NULL;
    W.obj[w] = obj;
    gc_add_root(GC_VALUE_GET_HANDLE(obj));
    W.url[w] = strdup(url);
    W.src[w] = NULL;
    W.csp[w] = NULL;
    W.closed[w] = 0;
    W.shared[w] = shared;
    W.module[w] = 0;
    W.csecure[w] = 0;
    W.thr[w] = NULL;
    if (SAFE_VALID(owner)) {
        GCValue sc = JS_GetPropertyStr(owner, JS_GetGlobalObject(owner), "isSecureContext");
        if (JS_IsException(sc)) JS_GetException(owner);
        else W.csecure[w] = JS_ToBool(owner, sc) > 0;
        /* (its creator's upgrade-insecure-requests: the worker's too, UIR 4.1 "insecure requests policy" inherited) */
        GCValue csp = JS_GetPropertyStr(owner, JS_GetGlobalObject(owner), "__cyberCsp");
        GCValue uf = JS_IsObject(csp) ? JS_GetPropertyStr(owner, csp, "uir") : JS_UNDEFINED;
        if (JS_IsFunction(owner, uf)) {
            GCValue u = JS_Call(owner, uf, csp, 0, NULL);
            if (JS_IsException(u)) JS_GetException(owner);
            else if (JS_ToBool(owner, u) > 0) W.csecure[w] |= 2;
        }
    }
    return w;
}

/* The worker a realm is (-1: a window's). */
static int worker_of(JSContextHandle ctx) {
    for (int w = 0; w < W.n; w++)
        if (W.ctx[w] == ctx) return w;
    return -1;
}

static char *json_of(JSContextHandle ctx, GCValue v) {
    GCValue s = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    if (JS_IsException(s)) {
        JS_GetException(ctx);
        return strdup("null");
    }
    if (!JS_IsString(s)) return strdup("null");
    const char *c = JS_ToCString(ctx, s);
    char *r = strdup(c ? c : "null");
    if (c) JS_FreeCString(ctx, c);
    return r;
}

/* ---- the natives ---- */

/* __cyberWorkerStart(target, url, shared): its row (target: the Worker, or a
 * SharedWorker's port, what its messages go to); the script starts as a task. */
static GCValue js_worker_start(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2 || !JS_IsObject(argv[0])) return JS_ThrowTypeError(ctx, "bad worker");
    const char *url = JS_ToCString(ctx, argv[1]);
    if (!url) return JS_EXCEPTION;
    int32_t kind = 0;
    if (argc > 2 && JS_IsNumber(argv[2])) JS_ToInt32(ctx, &kind, argv[2]); else if (argc > 2) kind = JS_ToBool(ctx, argv[2]) > 0;
    int w = worker_new(ctx, argv[0], url, false);
    W.shared[w] = (unsigned char)(kind == 2 ? 2 : kind ? 1 : 0);   /* (2: a service worker's, sw.js) */
    JS_FreeCString(ctx, url);
    if (argc > 3 && JS_IsString(argv[3])) {
        const char *src = JS_ToCString(ctx, argv[3]);
        if (src) { W.src[w] = strdup(src); JS_FreeCString(ctx, src); }
    }
    if (argc > 4) {
        int32_t m_ = 0;
        if (JS_IsNumber(argv[4])) JS_ToInt32(ctx, &m_, argv[4]); else m_ = JS_ToBool(ctx, argv[4]) > 0;
        W.module[w] = (unsigned char)(m_ < 0 ? 0 : m_ > 3 ? 1 : m_);
    }
    if (argc > 5 && JS_IsString(argv[5])) {
        const char *c = JS_ToCString(ctx, argv[5]);
        if (c) { W.csp[w] = strdup(c); JS_FreeCString(ctx, c); }
    }
    /* (a dedicated classic worker of an http(s) script: fetched now, so that one needing only what worker_thread.js has
     * runs on a thread of its own from its first message on) */
    if (!W.shared[w] && !W.module[w] && !W.src[w] && !strncasecmp(W.url[w], "http", 4) && worker_thread_eligible(""))
        W.src[w] = prefetch_thread_script(ctx, W.url[w]);
    /* (a dedicated classic worker whose script needs only what worker_thread.js has: a thread of its own) */
    if (!W.shared[w] && !W.module[w] && W.src[w] && worker_thread_eligible(W.src[w])) {
        GCValue nm = argc > 6 ? argv[6] : JS_UNDEFINED;
        const char *nms = JS_IsString(nm) ? JS_ToCString(ctx, nm) : NULL;
        W.thr[w] = worker_thread_start(w, W.url[w], W.src[w], nms);
        if (nms) JS_FreeCString(ctx, nms);
        if (W.thr[w]) return JS_NewInt32(ctx, w);
    }
    task_push(WT_START, w, NULL);
    return JS_NewInt32(ctx, w);
}

/* __cyberWorkerThreaded(row): its messages carry their buffers beside them (worker_thread.c) */
static GCValue js_worker_threaded(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t w = -1;
    if (argc < 1 || JS_ToInt32(ctx, &w, argv[0]) || w < 0 || w >= W.n) return JS_FALSE;
    return JS_NewBool(ctx, W.thr[w] != NULL);
}

/* __cyberWorkerPost(row, message): to the worker, as a task. */
static GCValue js_worker_post(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t w = -1;
    if (argc < 2 || JS_ToInt32(ctx, &w, argv[0]) || w < 0 || w >= W.n) return JS_UNDEFINED;
    if (W.closed[w]) return JS_UNDEFINED;
    if (W.thr[w]) {
        char *j = json_of(ctx, argv[1]);
        WTMsg *m = worker_thread_msg(ctx, WTM_MESSAGE, j, argc > 2 ? argv[2] : JS_UNDEFINED);
        free(j);
        worker_thread_post(W.thr[w], m);
        return JS_UNDEFINED;
    }
    task_push(WT_TO_WORKER, w, json_of(ctx, argv[1]));
    return JS_UNDEFINED;
}

static GCValue js_worker_terminate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t w = -1;
    if (argc > 0 && JS_ToInt32(ctx, &w, argv[0]) == 0 && w >= 0 && w < W.n) { W.closed[w] = 1; if (W.thr[w]) worker_thread_terminate(W.thr[w]); }
    return JS_UNDEFINED;
}

/* (in a worker) __cyberWorkerOut(message): to its Worker object, as a task. */
static GCValue js_worker_out(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int w = worker_of(ctx);
    if (w >= 0 && !W.closed[w]) task_push(WT_TO_OWNER, w, json_of(ctx, argc > 0 ? argv[0] : JS_UNDEFINED));
    return JS_UNDEFINED;
}

/* (the worker's script's fetch: through its creator's policy (owner), redirects asked of it too; its response's
 * Content-Security-Policy the worker's own, CSP 4.2.1) */
static bool worker_fetch(JSContextHandle ctx, JSContextHandle owner, const char *url, HttpBuffer *buf, char *err, size_t errlen) {
    bool ok;
    int wk = worker_of(ctx);
    /* (a classic worker's script: same-origin mode; a module one's cors, HTML "fetch a module worker script graph") */
    {
        char dn_[48];
        snprintf(dn_, sizeof dn_, "%s:%s", wk >= 0 && W.shared[wk] == 2 ? "serviceworker" : wk >= 0 && W.shared[wk] ? "sharedworker" : "worker",
                 wk >= 0 && W.module[wk] ? "cors" : "same-origin");
        http_note_url_destination(url, dn_);
    }
    if (!strncasecmp(url, "data:", 5)) {
        /* (a data: URL's script: its own bytes, its MIME type as the response's) */
        extern uint8_t *data_url_decode(const char *url, size_t *out_len);
        size_t n = 0;
        uint8_t *d = data_url_decode(url, &n);
        if (!d) { if (err && errlen) snprintf(err, errlen, "bad data: URL"); return false; }
        char *bd = (char *)realloc(d, n + 1);
        if (!bd) { free(d); return false; }
        bd[n] = 0;
        char mime[128] = "text/plain";
        size_t k = 0;
        for (const char *p = url + 5; *p && *p != ';' && *p != ',' && k + 1 < sizeof mime; p++) mime[k++] = *p;
        if (k) mime[k] = 0;
        char hd[200];
        snprintf(hd, sizeof hd, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n", mime);
        memset(buf, 0, sizeof *buf);
        buf->data = bd;
        buf->size = n;
        buf->headers = strdup(hd);
        buf->headers_size = strlen(hd);
        return true;
    }
    if (SAFE_VALID(owner) && dom_csp_check(owner, "worker", url, JS_NULL, 4) == 2) ok = dom_csp_fetch(owner, "worker", JS_NULL, 4, url, buf, err, errlen);
    else {
        /* (a module worker's credentials mode: omit, or same-origin for another origin's script: no cookies) */
        bool nocred = false;
        if (wk >= 0 && W.module[wk] == 2) nocred = true;
        else if (wk >= 0 && W.module[wk] == 1 && SAFE_VALID(owner)) {
            GCValue lo = JS_GetPropertyStr(owner, JS_GetGlobalObject(owner), "location");
            GCValue org = JS_IsObject(lo) ? JS_GetPropertyStr(owner, lo, "origin") : JS_UNDEFINED;
            const char *os = JS_IsString(org) ? JS_ToCString(owner, org) : NULL;
            if (os) { size_t ol = strlen(os); nocred = strncmp(url, os, ol) || (url[ol] && url[ol] != '/'); JS_FreeCString(owner, os); }
        }
        if (nocred) { const char *hs_[1] = { "Cookie:" }; ok = http_get_to_memory_with_headers(url, hs_, 1, buf, err, errlen); }
        else ok = http_get_to_memory(url, buf, err, errlen);
    }
    if (!ok || !buf->data) return false;
    if (SAFE_VALID(owner)) {
        char c[2][4096];
        csp_of_headers(buf->headers, buf->headers ? buf->headers_size : 0, false, c[0], sizeof c[0]);
        csp_of_headers(buf->headers, buf->headers ? buf->headers_size : 0, true, c[1], sizeof c[1]);
        GCValue a = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, a, 0, JS_NewString(ctx, c[0]));
        JS_SetPropertyUint32(ctx, a, 1, JS_NewString(ctx, c[1]));
        GCValue g = JS_GetGlobalObject(ctx);
        if (!JS_IsString(JS_GetPropertyStr(ctx, g, "__cyberCspInherited")))
            JS_DefinePropertyValueStr(ctx, g, "__cyberWorkerCspHeaders", a, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    }
    /* (its response's Referrer-Policy: the worker's referrer policy, its fetches' default; fetch.js docPolicyOf) */
    {
        extern void frame_refpol_of_headers(const char *h, size_t n, char *out, size_t cap);
        char rp[64] = "";
        frame_refpol_of_headers(buf->headers, buf->headers ? buf->headers_size : 0, rp, sizeof rp);
        JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberWorkerReferrerPolicy", JS_NewString(ctx, rp), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    }
    return true;
}
static bool g_fetch_failed;     /* (the last run_script / run_module could not fetch its script) */

/* (a module worker's module graph: whether url goes without cookies, by the worker's credentials mode: omit, or
 * same-origin for another origin's; page_engine.c's module fetches ask) */
bool worker_module_nocred(JSContextHandle ctx, const char *url) {
    int wk = worker_of(ctx);
    if (wk < 0 || !W.module[wk] || !url) return false;
    if (W.module[wk] == 2) return true;
    if (W.module[wk] != 1) return false;
    GCValue lo = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "location");
    GCValue org = JS_IsObject(lo) ? JS_GetPropertyStr(ctx, lo, "origin") : JS_UNDEFINED;
    const char *os = JS_IsString(org) ? JS_ToCString(ctx, org) : NULL;
    bool other = false;
    if (os) { size_t ol = strlen(os); other = strncmp(url, os, ol) || (url[ol] && url[ol] != '/'); JS_FreeCString(ctx, os); }
    return other;
}

/* (in a worker) __cyberWorkerOutError(message, filename, lineno, colno): an error it did not handle, to its Worker object */
static GCValue js_worker_out_error(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int w = worker_of(ctx);
    if (w < 0 || W.closed[w] || W.shared[w]) return JS_FALSE;
    GCValue o = JS_NewObject(ctx);
    static const char *const k[] = { "message", "filename", "lineno", "colno" };
    for (int i = 0; i < 4 && i < argc; i++) JS_SetPropertyStr(ctx, o, k[i], argv[i]);
    task_push(WT_ERROR_EVENT, w, json_of(ctx, o));
    /* (ahead of the messages this worker posted since its last turn: the error report is its own channel to the
     * parent, not the port's queue; as browsers order them, a harness's done() posted from an error listener) */
    {
        int i = g_ntasks - 1;
        while (i > 0 && g_tasks[i - 1].kind == WT_TO_OWNER && g_tasks[i - 1].w == w) {
            WorkerTask tmp = g_tasks[i - 1]; g_tasks[i - 1] = g_tasks[i]; g_tasks[i] = tmp; i--;
        }
    }
    return JS_TRUE;
}

/* (a response's Content-Type a JavaScript MIME type's essence, MIME Sniffing 4.6; none given: let through) */
static bool js_mime_ok(const char *headers, size_t n) {
    for (size_t i = 0; headers && i + 13 <= n; ) {
        size_t e = i;
        while (e < n && headers[e] != '\n') e++;
        if (!strncasecmp(headers + i, "content-type:", 13)) {
            const char *v = headers + i + 13, *ve = headers + e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            const char *se = v;
            while (se < ve && *se != ';' && *se != '\r' && *se != ' ' && *se != '\t') se++;
            size_t l = (size_t)(se - v);
            static const char *const ok[] = { "text/javascript", "application/javascript", "application/ecmascript", "application/x-ecmascript",
                "application/x-javascript", "text/ecmascript", "text/javascript1.0", "text/javascript1.1", "text/javascript1.2", "text/javascript1.3",
                "text/javascript1.4", "text/javascript1.5", "text/jscript", "text/livescript", "text/x-ecmascript", "text/x-javascript", NULL };
            for (int k = 0; ok[k]; k++) if (strlen(ok[k]) == l && !strncasecmp(v, ok[k], l)) return true;
            return false;
        }
        i = e + 1;
    }
    return true;
}
/* (a dedicated classic worker's http(s) script, fetched when it is made: its text, for a thread of its own when it needs
 * only what worker_thread.js has (else run here from it, not fetched again); NULL leaves the fetch, and its errors, to
 * the start task: another origin's after redirects, not a JavaScript type, or a policy of its own to apply) */
static char *prefetch_thread_script(JSContextHandle owner, const char *url) {
    int csp = SAFE_VALID(owner) ? dom_csp_check(owner, "worker", url, JS_NULL, 4) : 0;
    bool log = getenv("CYBER_WORKER_LOG") != NULL;
    if (!csp) return NULL;
    http_note_url_destination(url, "worker:same-origin");
    HttpBuffer buf = { 0 };
    char err[256] = "";
    bool got = csp == 2 ? dom_csp_fetch(owner, "worker", JS_NULL, 4, url, &buf, err, sizeof err) : http_get_to_memory(url, &buf, err, sizeof err);
    if (!got || !buf.data) { if (log) fprintf(stderr, "[worker] prefetch of %s failed: %s\n", url, err); http_free_buffer(&buf); return NULL; }
    bool ok = !buf.headers || js_mime_ok(buf.headers, buf.headers_size);
    if (!ok && log) fprintf(stderr, "[worker] prefetch of %s: not a JavaScript type\n", url);
    for (size_t i = 0; ok && buf.headers && i + 25 <= buf.headers_size; i++)
        if ((i == 0 || buf.headers[i - 1] == '\n') && !strncasecmp(buf.headers + i, "content-security-policy:", 24)) {   /* (an enforced one; -report-only enforces nothing) */
            ok = false;
            if (log) fprintf(stderr, "[worker] prefetch of %s: has a policy of its own\n", url);
        }
    if (ok && http_last_url()[0]) {
        GCValue lo = JS_GetPropertyStr(owner, JS_GetGlobalObject(owner), "location");
        GCValue org = JS_IsObject(lo) ? JS_GetPropertyStr(owner, lo, "origin") : JS_UNDEFINED;
        const char *os = JS_IsString(org) ? JS_ToCString(owner, org) : NULL;
        const char *fin = http_last_url();
        size_t ol = os ? strlen(os) : 0;
        ok = os && strcmp(os, "null") && !strncmp(fin, os, ol) && (fin[ol] == '/' || !fin[ol]);
        if (!ok && log) fprintf(stderr, "[worker] prefetch of %s: ended at %s, another origin\n", url, fin);
        if (os) JS_FreeCString(owner, os);
    }
    char *s = ok ? (char *)malloc(buf.size + 1) : NULL;
    if (s) { memcpy(s, buf.data, buf.size); s[buf.size] = 0; }
    http_free_buffer(&buf);
    return s;
}

/* A script fetched and run in realm ctx (importScripts, the worker's own: owner its creator, else GC_HANDLE_NULL);
 * false with an exception thrown. */
static bool run_script_of(JSContextHandle ctx, JSContextHandle owner, const char *url) {
    HttpBuffer buf = { 0 };
    char err[256] = "";
    g_fetch_failed = false;
    if (!SAFE_VALID(owner)) http_next_destination("script");
    /* (a data: URL's script, importScripts' too: decoded here, worker_fetch's) */
    bool data_ = !strncasecmp(url, "data:", 5);
    if (!(SAFE_VALID(owner) || data_ ? worker_fetch(ctx, owner, url, &buf, err, sizeof err) : (http_get_to_memory(url, &buf, err, sizeof err) && buf.data))) {
        http_free_buffer(&buf);
        g_fetch_failed = true;
        throw_dom_exception(ctx, "NetworkError", "The script could not be loaded.");
        return false;
    }
    /* (a worker's own script redirected to another origin: a network error, HTML "fetch a classic worker script" mode same-origin) */
    if (SAFE_VALID(owner) && !strncmp(url, "http", 4) && http_last_url()[0]) {
        char *oo = NULL;
        {
            GCValue lo = JS_GetPropertyStr(owner, JS_GetGlobalObject(owner), "location");
            GCValue org = JS_IsObject(lo) ? JS_GetPropertyStr(owner, lo, "origin") : JS_UNDEFINED;
            const char *os = JS_IsString(org) ? JS_ToCString(owner, org) : NULL;
            if (os) { oo = strdup(os); JS_FreeCString(owner, os); }
        }
        const char *fin = http_last_url();
        size_t ol = oo ? strlen(oo) : 0;
        bool same = !oo || !strcmp(oo, "null") || (!strncmp(fin, oo, ol) && (fin[ol] == '/' || !fin[ol]));
        free(oo);
        if (!same) {
            http_free_buffer(&buf);
            g_fetch_failed = true;
            throw_dom_exception(ctx, "NetworkError", "The script could not be loaded: it was redirected to another origin.");
            return false;
        }
    }
    /* (a classic worker script, importScripts' too: of a JavaScript MIME type, HTML "fetch a classic worker(-imported) script") */
    /* (a worker's own data: script is let through whatever its type; importScripts' is not) */
    if ((!strncmp(url, "http", 4) || (data_ && !SAFE_VALID(owner))) && buf.headers && !js_mime_ok(buf.headers, buf.headers_size)) {
        http_free_buffer(&buf);
        g_fetch_failed = true;
        throw_dom_exception(ctx, "NetworkError", "The script could not be loaded: its MIME type is not JavaScript's.");
        return false;
    }
    /* (importScripts' script from another origin (its response's URL, redirects followed): its errors muted, a
     * NetworkError in their place, HTML "run a classic script" with muted errors) */
    bool muted = false;
    if (!SAFE_VALID(owner) && !strncmp(url, "http", 4)) {
        const char *fin = http_last_url()[0] ? http_last_url() : url;
        GCValue lo = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "location");
        GCValue org = JS_IsObject(lo) ? JS_GetPropertyStr(ctx, lo, "origin") : JS_UNDEFINED;
        const char *os = JS_IsString(org) ? JS_ToCString(ctx, org) : NULL;
        if (os) {
            size_t ol = strlen(os);
            muted = strcmp(os, "null") && !(!strncmp(fin, os, ol) && (fin[ol] == '/' || !fin[ol]));
            JS_FreeCString(ctx, os);
        }
    }
    GCValue r = JS_Eval(ctx, buf.data, buf.size, url, JS_EVAL_TYPE_GLOBAL);
    http_free_buffer(&buf);
    if (JS_IsException(r) && muted) {
        JS_GetException(ctx);
        throw_dom_exception(ctx, "NetworkError", "The script could not be run: an error in a script of another origin.");
    }
    return !JS_IsException(r);
}
static bool run_script(JSContextHandle ctx, const char *url) { return run_script_of(ctx, GC_HANDLE_NULL, url); }

/* (while a module worker's graph is fetched: its fetches are its creator's, HTML "fetch a module worker script graph"
 * with the outside settings, through the creator's policy as worker-src's) */
static JSContextHandle g_outer_owner;
static GCValue js_csp_outer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (!SAFE_VALID(g_outer_owner) || argc < 1) return JS_NewInt32(ctx, 1);
    const char *u = JS_ToCString(ctx, argv[0]);
    if (!u) return JS_EXCEPTION;
    int32_t fl = 0;
    if (argc > 1) JS_ToInt32(ctx, &fl, argv[1]);
    int r = dom_csp_check(g_outer_owner, "worker", u, JS_NULL, fl);
    JS_FreeCString(ctx, u);
    return JS_NewInt32(ctx, r);
}
/* A module worker's script: fetched and run as a module (its imports through the page's module loader). */
static bool run_module(JSContextHandle ctx, JSContextHandle owner, const char *url, const char *src) {
    HttpBuffer buf = { 0 };
    char err[256] = "";
    const char *text = src;
    size_t n = src ? strlen(src) : 0;
    g_fetch_failed = false;
    if (!src) {
        if (!worker_fetch(ctx, owner, url, &buf, err, sizeof err)) {
            http_free_buffer(&buf);
            g_fetch_failed = true;
            throw_dom_exception(ctx, "NetworkError", "The script could not be loaded.");
            return false;
        }
        text = buf.data;
        n = buf.size;
    }
    GCValue g = JS_GetGlobalObject(ctx);
    JSContextHandle was = g_outer_owner;
    g_outer_owner = owner;
    JS_DefinePropertyValueStr(ctx, g, "__cyberCspOuter", JS_NewCFunction(ctx, js_csp_outer, "__cyberCspOuter", 2), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    GCValue r = JS_Eval(ctx, text, n, url, JS_EVAL_TYPE_MODULE);
    g_outer_owner = was;
    JS_DeleteProperty(ctx, g, JS_NewAtom(ctx, "__cyberCspOuter"), 0);
    http_free_buffer(&buf);
    /* (an import that could not be fetched: the graph's, as the script's own) */
    if (JS_IsException(r)) g_fetch_failed = true;
    return !JS_IsException(r);
}

/* (in a worker) __cyberImport(url): importScripts' one script. */
static GCValue js_worker_import(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const char *url = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (!url) return JS_EXCEPTION;
    /* (its own policy's script-src: a URL it blocks is a NetworkError) */
    if (!dom_csp_check(ctx, "script", url, JS_NULL, 0)) {
        JS_FreeCString(ctx, url);
        return throw_dom_exception(ctx, "NetworkError", "The script could not be loaded: blocked by Content Security Policy."), JS_EXCEPTION;
    }
    bool ok = run_script(ctx, url);
    JS_FreeCString(ctx, url);
    return ok ? JS_UNDEFINED : JS_EXCEPTION;
}

/* ---- realms ---- */

/* What a worker's global becomes (window's made a worker's). */
static const char k_worker_setup[] =
    "(function (g, url, windowOnly, shared) {\n"
    "  var service = shared === 2; shared = shared === 1;\n"
    "  for (var i = 0; i < windowOnly.length; i++) delete g[windowOnly[i]];\n"
    "  delete g.document; delete g.Window; delete g.window; delete g.event;\n"
    /* (a window's members, own or on the global's prototypes: none of a worker's, HTML 10.2.1.1) */
    "  ['open', 'print', 'stop', 'getComputedStyle', 'getSelection', 'alert', 'confirm', 'prompt', 'Image', 'frames', 'Audio', 'closed', 'history', 'innerHeight', 'innerWidth', 'opener', 'outerHeight', 'outerWidth', 'pageXOffset', 'pageYOffset', 'parent', 'screen', 'screenLeft', 'screenTop', 'screenX', 'screenY', 'status', 'top', 'length', 'Option', 'blur', 'focus', 'scroll', 'scrollTo', 'scrollBy', 'moveTo', 'moveBy', 'resizeTo', 'resizeBy', 'matchMedia', 'frameElement', 'locationbar', 'menubar', 'personalbar', 'scrollbars', 'statusbar', 'toolbar', 'visualViewport', 'devicePixelRatio', 'scrollX', 'scrollY'].forEach(function (k) { for (var o = g; o && o !== Object.prototype; o = Object.getPrototypeOf(o)) { try { if (Object.prototype.hasOwnProperty.call(o, k)) delete o[k]; } catch (e) {} } });\n"
    /* (the window's interfaces made in script: none in a worker) */
    "  ['MediaError', 'AudioTrackList', 'AudioTrack', 'VideoTrackList', 'VideoTrack', 'TextTrackList', 'TextTrack', 'TextTrackCueList',\n"
    "   'TextTrackCue', 'TimeRanges', 'ValidityState', 'BarProp', 'HTMLOptionsCollection', 'HTMLFormControlsCollection', 'RadioNodeList',\n"
    "   'History', 'Location', 'Navigator', 'Option', 'CommandEvent', 'clientInformation', 'locationbar', 'menubar', 'personalbar',\n"
    "   'scrollbars', 'statusbar', 'toolbar', 'Storage', 'HTMLDocument', 'localStorage', 'sessionStorage', 'VTTCue',\n"
    "   'NavigationTransition', 'NavigationActivation', 'NavigationPrecommitController', 'NavigationCurrentEntryChangeEvent', 'SharedWorker',\n"
    "   'StorageEvent', 'External'].forEach(function (k) { try { delete g[k]; } catch (e) {} });\n"
    /* (SVG's interfaces: a document's, none in a worker) */
    "  Object.getOwnPropertyNames(g).forEach(function (k) { if (/^SVG[A-Z]/.test(k) || /^HTML[A-Z]/.test(k)) { try { delete g[k]; } catch (e) {} } });\n"
    "  ['DOMStringMap', 'SubmitEvent', 'FormDataEvent', 'CanvasRenderingContext2D', 'CustomElementRegistry', 'UserActivation', 'ToggleEvent', 'DataTransfer', 'DataTransferItemList', 'DataTransferItem', 'DragEvent', 'Navigation', 'NavigationHistoryEntry', 'NavigateEvent', 'NavigationDestination', 'PopStateEvent', 'HashChangeEvent', 'PageSwapEvent', 'PageRevealEvent', 'PageTransitionEvent', 'BeforeUnloadEvent', 'DOMParser', 'XMLSerializer', 'TrackEvent', 'ElementInternals', 'CustomStateSet', 'CloseWatcher', 'PluginArray', 'MimeTypeArray', 'Plugin', 'MimeType', 'Sanitizer', 'NotRestoredReasons', 'NotRestoredReasonDetails', 'VisibilityStateEntry', 'MathMLElement', 'SVGAnimatedString', 'InstallResultEvent'].forEach(function (k) { try { delete g[k]; } catch (e) {} });\n"
    /* (FontFaceSet in a worker: what it refuses; no faces here to wait for) */
    "  function fontError(spec) {\n"
    "    spec = String(spec);\n"
    "    return /var\\(/i.test(spec) || /^\\s*(initial|inherit|unset|revert|revert-layer|default)\\s*$/i.test(spec)\n"
    "      ? new DOMException(\"Could not parse the font list '\" + spec + \"'\", 'SyntaxError') : null;\n"
    "  }\n"
    "  var faces = new Set();\n"
    "  g.fonts = { status: 'loaded', ready: Promise.resolve(),\n"
    "    load: function (spec) { var e = fontError(spec); return e ? Promise.reject(e) : Promise.resolve([]); },\n"
    "    check: function (spec) { var e = fontError(spec); if (e) throw e; return true; },\n"
    /* (the faces added: waited for by ready) */
    "    add: function (face) { faces.add(face);\n"
    "      try { var fsrc = face && face[Symbol.for('cyber.ffsrc')]; if (fsrc && typeof g.__c2dFontScan === 'function') g.__c2dFontScan('@font-face { font-family: ' + JSON.stringify(String(face.family)) + '; src: ' + fsrc + ' }', String(g.location.href)); } catch (e) { }\n"
    "      var all = Array.from(faces).map(function (x) { return x && x.loaded ? x.loaded.catch(function () {}) : null; });\n"
    "      g.fonts.ready = Promise.all(all).then(function () { return g.fonts; }); return g.fonts; },\n"
    "    delete: function (face) { return faces.delete(face); }, has: function (face) { return faces.has(face); }, clear: function () { faces.clear(); },\n"
    "    forEach: function (cb, t) { faces.forEach(function (x) { cb.call(t, x, x, g.fonts); }); },\n"
    "    values: function () { return faces.values(); }, keys: function () { return faces.values(); }, entries: function () { return faces.entries(); },\n"
    "    addEventListener: function () {}, removeEventListener: function () {} };\n"
    "  Object.defineProperty(g.fonts, 'size', { get: function () { return faces.size; } });\n"
    "  g.fonts[Symbol.iterator] = function () { return faces.values(); };\n"
    "  g.fonts.ready = Promise.resolve(g.fonts);\n"
    "  function scope(name, parent) {\n"
    "    var c = function () { throw new TypeError('Illegal constructor'); };\n"
    "    Object.defineProperty(c, 'name', { value: name });\n"
    "    Object.defineProperty(c, 'prototype', { value: Object.create(parent.prototype), writable: false });\n"
    "    Object.setPrototypeOf(c, parent);\n"
    "    Object.defineProperty(c.prototype, 'constructor', { value: c, writable: true, configurable: true });\n"
    "    Object.defineProperty(c.prototype, Symbol.toStringTag, { value: name, configurable: true });\n"
    "    Object.defineProperty(g, name, { value: c, writable: true, configurable: true });\n"
    "    return c;\n"
    "  }\n"
    "  var WGS = scope('WorkerGlobalScope', g.EventTarget);\n"
    "  var GS = scope(service ? 'ServiceWorkerGlobalScope' : shared ? 'SharedWorkerGlobalScope' : 'DedicatedWorkerGlobalScope', WGS);\n"
    "  Object.setPrototypeOf(g, GS.prototype);\n"
    "  var loc = new URL(url);\n"
    "  var wl = { href: loc.href, origin: loc.origin, protocol: loc.protocol, host: loc.host, hostname: loc.hostname,\n"
    "             port: loc.port, pathname: loc.pathname, search: loc.search, hash: loc.hash,\n"
    "             toString: function () { return loc.href; } };\n"
    "  Object.defineProperty(g, 'location', { value: wl, configurable: true });\n"
    "  Object.defineProperty(g, 'self', { value: g, writable: true, configurable: true });\n"
    "  if (!shared && !service) g.postMessage = function postMessage(m) { var tr_ = g.__cyberTransferList ? g.__cyberTransferList(arguments[1]) : []; g.__cyberWorkerOut(g.__cyberWire(m)); if (g.__cyberTransferDone) g.__cyberTransferDone(tr_); };\n"
    "  else delete g.postMessage;\n"
    "  g.importScripts = function importScripts() {\n"
    "    var list = Array.prototype.slice.call(arguments);\n"
    "    if (typeof g.__cyberTTCompliant === 'function') list = list.map(function (u) { return g.__cyberTTCompliant('TrustedScriptURL', u, 'WorkerGlobalScope importScripts', g); });\n"
    /* (a DOMException it throws: where importScripts was called, its stack, for the error event's filename and lineno) */
    "    for (var i = 0; i < list.length; i++) {\n"
    /* (a blob: URL's script: its Blob's text, of a JavaScript MIME type, HTML "fetch a classic worker-imported script") */
    "      var abs_ = new URL(String(list[i]), url).href, reg_ = g.__blobRegistry, bl_ = /^blob:/i.test(abs_) && reg_ ? reg_[abs_] : null;\n"
    "      if (bl_ && typeof g.__cyberBlobText === 'function') {\n"
    "        var ty_ = String(bl_.type || '').toLowerCase().split(';')[0].trim();\n"
    "        if (!/^(text\\/(javascript(1\\.[0-5])?|ecmascript|jscript|livescript|x-ecmascript|x-javascript)|application\\/(javascript|ecmascript|x-ecmascript|x-javascript))$/.test(ty_))\n"
    "          throw new g.DOMException(\"Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '\" + abs_ + \"' has a MIME type that is not JavaScript's.\", 'NetworkError');\n"
    "        (0, eval)(g.__cyberBlobText(abs_));\n"
    "        continue;\n"
    "      }\n"
    "      try { g.__cyberImport(new URL(String(list[i]), url).href); }\n"
    "      catch (e) { if (e instanceof g.DOMException && !Object.prototype.hasOwnProperty.call(e, 'stack')) { try { Object.defineProperty(e, 'stack', { value: new Error().stack, writable: true, configurable: true }); } catch (x) { } } throw e; }\n"
    "    }\n"
    "  };\n"
    /* (close(): its closing flag; the task running now finishes and what it posts goes out, nothing timed or
     * delivered runs after it, HTML 10.2.4 "close a worker") */
    "  g.close = function close() {\n"
    "    if (g.__cyberClosing) return;\n"
    "    Object.defineProperty(g, '__cyberClosing', { value: true, configurable: true });\n"
    "    var st = g.setTimeout, ct = g.clearTimeout, ci = g.clearInterval;\n"
    "    var top = typeof st === 'function' ? st(function () {}, 0) : 0;\n"
    "    for (var i = 1; i <= top; i++) { try { ct(i); ci(i); } catch (e) {} }\n"
    "    var n = top;\n"
    "    g.setTimeout = function setTimeout() { return ++n; };\n"
    "    g.setInterval = function setInterval() { return ++n; };\n"
    "  };\n"
    "  var handlers = {};\n"
    "  ['message', 'error', 'messageerror', 'connect'].forEach(function (t) {\n"
    "    Object.defineProperty(g, 'on' + t, { configurable: true, get: function () { return handlers[t] || null; },\n"
    "      set: function (f) { handlers[t] = typeof f === 'function' ? f : null; } });\n"
    "  });\n"
    "  var to = g;\n"
    "  if (shared) {\n"
    "    /* (its end of the port: a connect event brings it) */\n"
    "    class Port extends g.EventTarget {\n"
    "      postMessage(m) { var tr_ = g.__cyberTransferList ? g.__cyberTransferList(arguments[1]) : []; g.__cyberWorkerOut(g.__cyberWire(m)); if (g.__cyberTransferDone) g.__cyberTransferDone(tr_); }\n"
    "      start() {}\n"
    "      close() {}\n"
    "    }\n"
    "    Object.defineProperty(Port.prototype, Symbol.toStringTag, { value: 'MessagePort', configurable: true });\n"
    "    to = new Port();\n"
    "    g.__cyberConnect = function () { g.dispatchEvent(new MessageEvent('connect', { source: to, ports: [to] })); };\n"
    "  }\n"
    "  /* (WorkerLocation and WorkerNavigator: interfaces, their members accessors on their prototypes) */\n"
    "  (function () {\n"
    "    var iface = function (name, members, src) {\n"
    "      var C = function () { throw new TypeError('Illegal constructor'); };\n"
    "      Object.defineProperty(C, 'name', { value: name });\n"
    "      var P = {};\n"
    "      Object.defineProperty(C, 'prototype', { value: P, writable: false });\n"
    "      Object.defineProperty(P, 'constructor', { value: C, writable: true, configurable: true });\n"
    "      Object.defineProperty(P, Symbol.toStringTag, { value: name, configurable: true });\n"
    "      var inst = Object.create(P), K = Symbol(name);\n"
    "      Object.defineProperty(inst, K, { value: src });\n"
    "      members.forEach(function (k) {\n"
    "        var get = { [k]: function () { if (!this || !this[K]) throw new TypeError('Illegal invocation'); var v = this[K][k]; return typeof v === 'function' ? v.call(this[K]) : v; } }[k];\n"
    "        Object.defineProperty(get, 'name', { value: 'get ' + k });\n"
    "        Object.defineProperty(P, k, { get: get, enumerable: true, configurable: true });\n"
    "      });\n"
    "      Object.defineProperty(g, name, { value: C, writable: true, configurable: true });\n"
    "      return { C: C, P: P, inst: inst, K: K };\n"
    "    };\n"
    "    try {\n"
    "      var lo = iface('WorkerLocation', ['href', 'origin', 'protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash'], wl);\n"
    "      var lts = { toString: function () { if (!this || !this[lo.K]) throw new TypeError('Illegal invocation'); return this[lo.K].href; } }.toString;\n"
    "      Object.defineProperty(lo.P, 'toString', { value: lts, writable: true, enumerable: true, configurable: true });\n"
    "      wl = lo.inst;\n"
    "      Object.defineProperty(g, 'location', { value: wl, configurable: true });\n"
    "      var nv = g.navigator;\n"
    "      if (nv && typeof nv === 'object') {\n"
    "        var no = iface('WorkerNavigator', ['appCodeName', 'appName', 'appVersion', 'platform', 'product', 'userAgent', 'language', 'languages', 'onLine', 'hardwareConcurrency'], nv);\n"
    "        Object.getOwnPropertyNames(nv).concat(Object.getOwnPropertyNames(Object.getPrototypeOf(nv) || {})).forEach(function (k) {\n"
    "          if (k === 'constructor' || Object.prototype.hasOwnProperty.call(no.P, k)) return;\n"
    "          if (k === 'productSub' || k === 'vendor' || k === 'vendorSub') return;   /* (a Window's NavigatorID only) */\n"
    /* (serviceWorker: sw.js's container, an attribute of WorkerNavigator.prototype) */
    "          if (k === 'serviceWorker' && typeof g.__cyberSwContainer === 'function') {\n"
    "            var sg = { serviceWorker: function () { if (!this || !this[no.K]) throw new TypeError('Illegal invocation'); return g.__cyberSwContainer(); } }.serviceWorker;\n"
    "            Object.defineProperty(sg, 'name', { value: 'get serviceWorker' });\n"
    "            Object.defineProperty(no.P, k, { get: sg, enumerable: true, configurable: true });\n"
    "            return;\n"
    "          }\n"
    "          var d = Object.getOwnPropertyDescriptor(nv, k) || Object.getOwnPropertyDescriptor(Object.getPrototypeOf(nv), k);\n"
    "          if (!d) return;\n"
    "          if ('value' in d && typeof d.value !== 'function') Object.defineProperty(no.inst, k, { value: d.value, writable: true, configurable: true });\n"
    "          else if ('value' in d) Object.defineProperty(no.inst, k, { value: d.value.bind(nv), writable: true, configurable: true });\n"
    "          else if (!Object.getOwnPropertyDescriptor(nv, k) && /^(locks|storage|ml|mediaCapabilities)$/.test(k)) {\n"
    "            /* (an interface's attribute, the platform's (locks, storage, ml): on WorkerNavigator.prototype) */\n"
    "            var pg = { [k]: function () { if (!this || !this[no.K]) throw new TypeError('Illegal invocation'); return d.get.call(nv); } }[k];\n"
    "            Object.defineProperty(pg, 'name', { value: 'get ' + k });\n"
    "            Object.defineProperty(no.P, k, { get: pg, enumerable: true, configurable: true });\n"
    "          }\n"
    "          else Object.defineProperty(no.inst, k, { get: function () { return d.get.call(nv); }, configurable: true });\n"
    "        });\n"
    "        /* (languages: a frozen array, the same one each time) */\n"
    "        var langs = null, lget = { languages: function () { if (!this || !this[no.K]) throw new TypeError('Illegal invocation'); if (!langs) { var v = nv.languages; langs = Object.freeze(Array.prototype.slice.call(v || [])); } return langs; } }.languages;\n"
    "        Object.defineProperty(lget, 'name', { value: 'get languages' });\n"
    "        Object.defineProperty(no.P, 'languages', { get: lget, enumerable: true, configurable: true });\n"
    "        Object.defineProperty(g, 'navigator', { value: no.inst, writable: true, configurable: true });\n"
    "      }\n"
    "    } catch (e) { }\n"
    "  })();\n"
    "  /* (the scope interfaces' members on their prototypes, not the global: brand checked, with their arities) */\n"
    "  (function () {\n"
    "    var bad = function (t) { return t !== undefined && t !== null && t !== g; };\n"
    "    var move = function (proto, ops, attrs) {\n"
    "      Object.keys(ops).forEach(function (k) {\n"
    "        var d = Object.getOwnPropertyDescriptor(g, k);\n"
    "        if (!d || typeof d.value !== 'function') return;\n"
    "        var f = d.value, n = ops[k];\n"
    "        var w = { [k]: function () {\n"
    "          if (bad(this)) throw new TypeError('Illegal invocation');\n"
    "          if (arguments.length < n) throw new TypeError(\"Failed to execute '\" + k + \"': \" + n + ' argument required, but only ' + arguments.length + ' present.');\n"
    "          return f.apply(g, arguments);\n"
    "        } }[k];\n"
    "        Object.defineProperty(w, 'length', { value: n });\n"
    "        delete g[k];\n"
    "        Object.defineProperty(proto, k, { value: w, writable: true, enumerable: true, configurable: true });\n"
    "      });\n"
    "      attrs.forEach(function (k) {\n"
    "        var d = Object.getOwnPropertyDescriptor(g, k), held;\n"
    "        if (!d) {\n"
    "          if (k === 'isSecureContext') d = { value: /^(https:|wss:)/.test(String(url)) || /^https?:\\/\\/(127\\.0\\.0\\.1|localhost|\\[::1\\])(:|\\/)/.test(String(url)) || (/^(data|blob):/.test(String(url)) && g.__cyberCreatorSecure === true) };\n"
    "          else if (k === 'crossOriginIsolated') d = { value: false };\n"
    "          else if (k.slice(0, 2) !== 'on' && k !== 'name') return;\n"
    "          else d = { value: k === 'name' ? (g.__cyberWorkerName || '') : null, writable: true };\n"
    "        }\n"
    "        var gf = d.get, sf = d.set, isv = 'value' in d;\n"
    "        if (isv) held = d.value;\n"
    "        var get = { get: function () { if (bad(this)) throw new TypeError('Illegal invocation'); return gf ? gf.call(g) : held; } }.get;\n"
    "        Object.defineProperty(get, 'name', { value: 'get ' + k });\n"
    "        var set;\n"
    "        if (k.slice(0, 2) === 'on') set = { set: function (v) { if (bad(this)) throw new TypeError('Illegal invocation'); if (sf) sf.call(g, v); else held = typeof v === 'function' || (v && typeof v === 'object') ? v : null; } }.set;\n"
    "        /* ([Replaceable]: a set puts a plain value of that name on the global) */\n"
    "        else if (k === 'origin' || k === 'name') set = { set: function (v) { if (bad(this)) throw new TypeError('Illegal invocation'); Object.defineProperty(g, k, { value: v, writable: true, enumerable: true, configurable: true }); } }.set;\n"
    "        if (set) Object.defineProperty(set, 'name', { value: 'set ' + k });\n"
    "        delete g[k];\n"
    "        Object.defineProperty(proto, k, { get: get, set: set, enumerable: true, configurable: true });\n"
    "      });\n"
    "    };\n"
    "    try { if (Object.prototype.hasOwnProperty.call(g, Symbol.toStringTag)) delete g[Symbol.toStringTag]; } catch (e) { }\n"
    "    try {\n"
    "      move(WGS.prototype, { atob: 1, btoa: 1, clearInterval: 0, clearTimeout: 0, createImageBitmap: 1, queueMicrotask: 1, reportError: 1,\n"
    "                            setInterval: 1, setTimeout: 1, structuredClone: 1, importScripts: 0 },\n"
    "           ['self', 'location', 'navigator', 'origin', 'isSecureContext', 'crossOriginIsolated', 'caches', 'onerror', 'onlanguagechange', 'onoffline', 'ononline',\n"
    "            'onrejectionhandled', 'onunhandledrejection']);\n"
    "      if (service) { delete g.close; delete g.onmessage; delete g.onmessageerror; delete g.onconnect; delete g.requestAnimationFrame; delete g.cancelAnimationFrame; delete g.name; }\n"
    "      else if (!shared) move(g, { postMessage: 1, close: 0, requestAnimationFrame: 1, cancelAnimationFrame: 1 }, ['name', 'onmessage', 'onmessageerror']);\n"
    "      else move(g, { close: 0 }, ['name', 'onconnect']);\n"
    "    } catch (e) { }\n"
    "  })();\n"
    "  g.__cyberDeliver = function (data) { if (g.__cyberClosing) return; var d = g.__cyberUnwire(data);\n"
    "    if (d && typeof d === 'object' && d.__cyberEncT !== undefined && typeof g.__cyberEncTransformIn === 'function') { g.__cyberEncTransformIn(d.__cyberEncT, d.options); return; }\n"
    "    to.dispatchEvent(new MessageEvent('message', { data: d, ports: g.__cyberTakePorts ? g.__cyberTakePorts() : [] })); };\n"
    "  if (service && typeof g.__cyberSwSetup === 'function') g.__cyberSwSetup();\n"
    "})";

/* The DOM interfaces a worker does not have (idl_shape.c's table). */
GCValue idl_window_only_names(JSContextHandle ctx);

static void worker_start(int w) {
    JSContextHandle owner = W.owner[w];
    if (getenv("CYBER_WORKER_LOG")) fprintf(stderr, "[worker] start %d kind %d owner %d %s\n", w, W.shared[w], SAFE_VALID(owner) ? 1 : 0, W.url[w]);
    JSRuntimeHandle rt = JS_GetRuntime(owner);
    JSContextHandle ctx = JS_NewContext(rt);
    if (!SAFE_VALID(ctx)) return;
    gc_add_root((GCHandle)ctx);
    JS_AddIntrinsicBaseObjects(ctx);
    JS_AddIntrinsicEval(ctx);
    JS_AddIntrinsicRegExp(ctx);
    JS_AddIntrinsicJSON(ctx);
    JS_AddIntrinsicPromise(ctx);
    JS_AddIntrinsicMapSet(ctx);
    JS_AddIntrinsicTypedArrays(ctx);
    JS_AddIntrinsicProxy(ctx);
    JS_AddIntrinsicWeakRef(ctx);
    /* (the API installs a new document as the main one: keep the page's) */
    NodeId main_doc = g_dom_document;
    extern bool g_idl_worker_realm;
    g_idl_worker_realm = true;   /* (idl_shape.c: a worker's realm being made) */
    extern int g_idl_worker_shared, g_idl_worker_insecure;
    g_idl_worker_shared = W.shared[w];
    /* (a worker's secure context: an https: (or localhost) script's, platform_api.c tells its realm) */
    g_idl_worker_insecure = !strncmp(W.url[w], "http://", 7) && strncmp(W.url[w], "http://localhost", 16) && strncmp(W.url[w], "http://127.0.0.1", 16);
    init_browser_api_impl(ctx, JS_GetGlobalObject(ctx));
    g_idl_worker_realm = false;
    g_idl_worker_shared = 0;
    g_dom_document = main_doc;
    W.ctx[w] = ctx;
    GCValue g = JS_GetGlobalObject(ctx);
    JS_DefinePropertyValueStr(ctx, g, "__cyberCreatorSecure", JS_NewBool(ctx, (W.csecure[w] & 1) != 0), JS_PROP_CONFIGURABLE);
    if (W.csecure[w] & 2) JS_DefinePropertyValueStr(ctx, g, "__cyberCreatorUIR", JS_NewBool(ctx, true), JS_PROP_CONFIGURABLE);
    GCValue setup = JS_Eval(ctx, k_worker_setup, sizeof k_worker_setup - 1, "<worker setup>", JS_EVAL_TYPE_GLOBAL);
    GCValue args[4] = { g, JS_NewString(ctx, W.url[w]), idl_window_only_names(ctx), JS_NewInt32(ctx, W.shared[w]) };
    GCValue r = JS_IsException(setup) ? setup : JS_Call(ctx, setup, JS_UNDEFINED, 4, args);
    if (JS_IsException(r)) {
        GCValue ex = JS_GetException(ctx);
        const char *es = JS_ToCString(ctx, ex);
        fprintf(stderr, "[worker] setup of %s failed: %s\n", W.url[w], es ? es : "?");
        if (es) JS_FreeCString(ctx, es);
        return;
    }
    /* (a local-scheme URL's worker: its creator's policies) */
    if (W.csp[w]) JS_DefinePropertyValueStr(ctx, g, "__cyberCspInherited", JS_NewString(ctx, W.csp[w]), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    /* (a blob: URL: its text came with the constructor) */
    g_fetch_failed = false;
    bool ran = W.module[w] ? run_module(ctx, owner, W.url[w], W.src[w])
             : W.src[w] ? !JS_IsException(JS_Eval(ctx, W.src[w], strlen(W.src[w]), W.url[w], JS_EVAL_TYPE_GLOBAL)) : run_script_of(ctx, owner, W.url[w]);
    if (!ran && g_fetch_failed) {
        /* (its script, or a module of its graph, could not be fetched: an error event at the Worker, HTML "run a worker") */
        JS_GetException(ctx);
        task_push(WT_ERROR, w, NULL);
        W.closed[w] = 2;
        return;
    }
    if (!ran) {
        /* (an uncaught error: reported in the worker, as a window's would be) */
        GCValue exc = JS_GetException(ctx);
        GCValue report = JS_GetPropertyStr(ctx, g, "reportError");
        if (JS_IsFunction(ctx, report)) {
            GCValue rr = JS_Call(ctx, report, g, 1, &exc);
            if (JS_IsException(rr)) JS_GetException(ctx);
        }
    }
    /* (a service worker's: its script has run (or thrown), sw.js goes on with its installation) */
    if (W.shared[w] == 2) {
        GCValue c = JS_GetPropertyStr(ctx, g, "__cyberSwEvaluated");
        if (getenv("CYBER_WORKER_LOG")) fprintf(stderr, "[worker] %d evaluated ran=%d hook=%d\n", w, ran ? 1 : 0, JS_IsFunction(ctx, c) ? 1 : 0);
        if (JS_IsFunction(ctx, c)) {
            GCValue ok = JS_NewBool(ctx, ran);
            GCValue rr = JS_Call(ctx, c, g, 1, &ok);
            if (JS_IsException(rr)) JS_GetException(ctx);
        }
        timer_microtask_checkpoint(ctx);
    }
    if (W.shared[w] == 1) {
        GCValue c = JS_GetPropertyStr(ctx, g, "__cyberConnect");
        if (JS_IsFunction(ctx, c)) {
            GCValue rr = JS_Call(ctx, c, g, 0, NULL);
            if (JS_IsException(rr)) JS_GetException(ctx);
        }
    }
}

static void deliver(JSContextHandle ctx, GCValue fn, GCValue this_val, int argc, GCValue *argv) {
    if (!JS_IsFunction(ctx, fn)) return;
    GCValue r = JS_Call(ctx, fn, this_val, argc, argv);
    if (JS_IsException(r)) JS_GetException(ctx);
}

/* The heap is about to go: the workers and what was queued for them with it. */
void worker_api_reset(void) {
    worker_thread_stop_all();
    for (int i = 0; i < g_ntasks; i++) free(g_tasks[i].json);
    g_ntasks = 0;
    for (int w = 0; w < W.n; w++) { free(W.url[w]); free(W.src[w]); free(W.csp[w]); }
    W.n = 0;
}

/* What the workers on threads of their own sent: to their Worker objects, each a task. */
static int thread_tick(void) {
    WTMsg *list = worker_thread_take_out();
    int n = 0;
    for (WTMsg *m = list, *nx; m; m = nx) {
        nx = m->next;
        int w = m->row;
        n++;
        if (w < 0 || w >= W.n || !W.thr[w] || W.closed[w] == 1) { worker_thread_msg_free(m); continue; }
        JSContextHandle oc = W.owner[w];
        if (!SAFE_VALID(oc)) { worker_thread_msg_free(m); continue; }
        GCValue og = JS_GetGlobalObject(oc);
        if (m->kind == WTM_MESSAGE) {
            GCValue data = JS_ParseJSON(oc, m->json, strlen(m->json), "<message>");
            if (JS_IsException(data)) { JS_GetException(oc); data = JS_NULL; }
            GCValue args[3] = { W.obj[w], data, worker_thread_msg_bufs(oc, m) };
            deliver(oc, JS_GetPropertyStr(oc, og, "__cyberWorkerDeliver"), JS_UNDEFINED, 3, args);
        } else if (m->kind == WTM_ERROR_EVENT) {
            GCValue data = JS_ParseJSON(oc, m->json, strlen(m->json), "<error>");
            if (JS_IsException(data)) { JS_GetException(oc); data = JS_NULL; }
            GCValue args[2] = { W.obj[w], data };
            deliver(oc, JS_GetPropertyStr(oc, og, "__cyberWorkerErrorEvent"), JS_UNDEFINED, 2, args);
        } else if (m->kind == WTM_FAILED) {
            W.closed[w] = 1;
            GCValue arg = W.obj[w];
            deliver(oc, JS_GetPropertyStr(oc, og, "__cyberWorkerError"), JS_UNDEFINED, 1, &arg);
        }
        timer_microtask_checkpoint(oc);
        worker_thread_msg_free(m);
    }
    return n;
}

int worker_api_tick(JSContextHandle ctx) {
    (void)ctx;
    int nt = thread_tick();
    if (!g_ntasks) return nt;
    /* (taken first: running them queues more, for the next turn) */
    int n = g_ntasks;
    WorkerTask *t = (WorkerTask *)malloc((size_t)n * sizeof(WorkerTask));
    if (!t) return 0;
    memcpy(t, g_tasks, (size_t)n * sizeof(WorkerTask));
    g_ntasks = 0;
    for (int i = 0; i < n; i++) {
        int w = t[i].w;
        if (W.closed[w] && !(W.closed[w] == 2 && t[i].kind == WT_ERROR)) { free(t[i].json); continue; }
        if (t[i].kind == WT_ERROR_EVENT) {
            JSContextHandle oc = W.owner[w];
            if (SAFE_VALID(oc)) {
                GCValue data = JS_ParseJSON(oc, t[i].json, strlen(t[i].json), "<error>");
                if (JS_IsException(data)) { JS_GetException(oc); data = JS_NULL; }
                GCValue args[2] = { W.obj[w], data };
                deliver(oc, JS_GetPropertyStr(oc, JS_GetGlobalObject(oc), "__cyberWorkerErrorEvent"), JS_UNDEFINED, 2, args);
                timer_microtask_checkpoint(oc);
            }
            free(t[i].json);
            continue;
        }
        if (t[i].kind == WT_ERROR) {
            JSContextHandle oc = W.owner[w];
            W.closed[w] = 1;
            if (SAFE_VALID(oc)) {
                GCValue arg = W.obj[w];
                deliver(oc, JS_GetPropertyStr(oc, JS_GetGlobalObject(oc), "__cyberWorkerError"), JS_UNDEFINED, 1, &arg);
                timer_microtask_checkpoint(oc);
            }
            free(t[i].json);
            continue;
        }
        if (t[i].kind == WT_START) {
            worker_start(w);
        } else if (t[i].kind == WT_TO_WORKER && SAFE_VALID(W.ctx[w])) {
            JSContextHandle wc = W.ctx[w];
            GCValue data = JS_ParseJSON(wc, t[i].json, strlen(t[i].json), "<message>");
            if (JS_IsException(data)) { JS_GetException(wc); data = JS_NULL; }
            GCValue g = JS_GetGlobalObject(wc);
            deliver(wc, JS_GetPropertyStr(wc, g, "__cyberDeliver"), g, 1, &data);
            timer_microtask_checkpoint(wc);
        } else if (t[i].kind == WT_TO_OWNER) {
            JSContextHandle oc = W.owner[w];
            GCValue data = JS_ParseJSON(oc, t[i].json, strlen(t[i].json), "<message>");
            if (JS_IsException(data)) { JS_GetException(oc); data = JS_NULL; }
            GCValue args[2] = { W.obj[w], data };
            deliver(oc, JS_GetPropertyStr(oc, JS_GetGlobalObject(oc), "__cyberWorkerDeliver"), JS_UNDEFINED, 2, args);
            timer_microtask_checkpoint(oc);
        }
        free(t[i].json);
    }
    free(t);
    return n + nt;
}

/* The Worker interface of a window realm (and the natives of a worker's). */
static const char k_worker_class[] =
    "(function (g) {\n"
    "  var start = g.__cyberWorkerStart, post = g.__cyberWorkerPost, stop = g.__cyberWorkerTerminate;\n"
    "  class Worker extends g.EventTarget {\n"
    "    constructor(url, options) {\n"
    "      if (arguments.length < 1) throw new TypeError(\"Failed to construct 'Worker': 1 argument required.\");\n"
    "      super();\n"
    "      var abs; try { abs = new URL(String(url), g.location.href).href; } catch (e) { throw new DOMException(\"Failed to construct the worker: The URL '\" + url + \"' is invalid.\", 'SyntaxError'); }\n"
    /* (upgrade-insecure-requests: an http script URL made https first, before its origin is compared; Fetch's main fetch) */
    "      if (/^http:/i.test(abs) && g.__cyberCsp && typeof g.__cyberCsp.uir === 'function' && g.__cyberCsp.uir() && !(typeof g.__cyberCsp.exempted === 'function' && g.__cyberCsp.exempted(abs))) { var up_ = new URL('https:' + abs.slice(5)); if (up_.port === '80') up_.port = ''; abs = up_.href; }\n"
    "      var xo = !/^(data|blob):/i.test(abs) && new URL(abs).origin !== (g.origin || (g.location && g.location.origin));\n"
    "      if (xo) { Object.defineProperty(this, '__w', { value: -1 }); var sx = this; g.setTimeout(function () { var e = new g.Event('error'); if (g.__cyberDispatchTrusted) g.__cyberDispatchTrusted(sx, e); else sx.dispatchEvent(e); }, 0); return; }\n"
    "      var mod = options !== undefined && options !== null && typeof options === 'object' && String(options.type) === 'module';\n"
    "      if (mod) { var cr_ = options.credentials === undefined ? 'same-origin' : String(options.credentials); mod = cr_ === 'omit' ? 2 : cr_ === 'include' ? 3 : 1; }\n"
    "      if (options !== undefined && options !== null && typeof options === 'object' && options.type !== undefined && ['classic', 'module'].indexOf(String(options.type)) < 0) throw new TypeError(\"Failed to construct 'Worker': The provided value '\" + options.type + \"' is not a valid enum value of type WorkerType.\");\n"
    "      if (g.__cyberCsp && !g.__cyberCsp.allow('worker', abs, null, 0)) { Object.defineProperty(this, '__w', { value: -1 }); g.__cyberCsp.errorLater(this); return; }\n"
    "      Object.defineProperty(this, '__w', { value: start(this, abs, false, g.__cyberBlobText(abs), mod, /^(blob|data):/i.test(abs) && g.__cyberCsp ? g.__cyberCsp.serialize() : undefined, options !== undefined && options !== null && typeof options === 'object' && options.name !== undefined ? String(options.name) : '') });\n"
    "      Object.defineProperty(this, '__wt', { value: !!(g.__cyberWorkerThreaded && g.__cyberWorkerThreaded(this.__w)) });\n"
    "    }\n"
    "    postMessage(m) {\n"
    "      if (!(this instanceof Worker)) throw new TypeError(\"Failed to execute 'postMessage' on 'Worker': Illegal invocation\");\n"
    "      if (arguments.length < 1) throw new TypeError(\"Failed to execute 'postMessage' on 'Worker': 1 argument required, but only 0 present.\");\n"
    "      var tr_ = g.__cyberTransferList ? g.__cyberTransferList(arguments[1]) : []; var bufs_ = this.__wt ? [] : undefined; post(this.__w, g.__cyberWire(m, bufs_), bufs_); if (g.__cyberTransferDone) g.__cyberTransferDone(tr_);\n"
    "      var tl = arguments[1], tr = Array.isArray(tl) ? tl : (tl && typeof tl === 'object' && Array.isArray(tl.transfer) ? tl.transfer : null);\n"
    "      if (tr && g.ImageBitmap) for (var ti = 0; ti < tr.length; ti++) if (tr[ti] instanceof g.ImageBitmap) { try { g.__cyberDetachBitmap(tr[ti]); } catch (e) {} }\n"
    "    }\n"
    "    terminate() { if (!(this instanceof Worker)) throw new TypeError(\"Failed to execute 'terminate' on 'Worker': Illegal invocation\"); stop(this.__w); }\n"
    "  }\n"
    "  ['message', 'error', 'messageerror'].forEach(function (t) {\n"
    "    Object.defineProperty(Worker.prototype, 'on' + t, { configurable: true, enumerable: true,\n"
    "      get: function () { return (this.__h && this.__h[t]) || null; },\n"
    "      set: function (f) { var h = this.__h || (this.__h = {}); h[t] = typeof f === 'function' ? f : null; } });\n"
    "  });\n"
    "  Object.defineProperty(g, 'Worker', { value: Worker, writable: true, configurable: true });\n"
    "  class MessagePortOf extends g.EventTarget {\n"
    "    postMessage(m) { var tr_ = g.__cyberTransferList ? g.__cyberTransferList(arguments[1]) : []; post(this.__w, g.__cyberWire(m)); if (g.__cyberTransferDone) g.__cyberTransferDone(tr_); }\n"
    "    start() {}\n"
    "    close() { stop(this.__w); }\n"
    "  }\n"
    "  Object.defineProperty(MessagePortOf.prototype, Symbol.toStringTag, { value: 'MessagePort', configurable: true });\n"
    "  Object.defineProperty(MessagePortOf.prototype, 'onmessage', { configurable: true, enumerable: true,\n"
    "    get: function () { return this.__om || null; },\n"
    "    set: function (f) { this.__om = typeof f === 'function' ? f : null; } });\n"
    "  class SharedWorker extends g.EventTarget {\n"
    "    constructor(url, options) {\n"
    "      if (arguments.length < 1) throw new TypeError(\"Failed to construct 'SharedWorker': 1 argument required.\");\n"
    "      super();\n"
    "      var port = new MessagePortOf();\n"
    "      var abs; try { abs = new URL(String(url), g.location.href).href; } catch (e) { throw new DOMException(\"Failed to construct the worker: The URL '\" + url + \"' is invalid.\", 'SyntaxError'); }\n"
    /* (upgrade-insecure-requests: an http script URL made https first, before its origin is compared; Fetch's main fetch) */
    "      if (/^http:/i.test(abs) && g.__cyberCsp && typeof g.__cyberCsp.uir === 'function' && g.__cyberCsp.uir() && !(typeof g.__cyberCsp.exempted === 'function' && g.__cyberCsp.exempted(abs))) { var up_ = new URL('https:' + abs.slice(5)); if (up_.port === '80') up_.port = ''; abs = up_.href; }\n"
    "      if (!/^(data|blob):/i.test(abs) && new URL(abs).origin !== (g.origin || (g.location && g.location.origin))) { Object.defineProperty(this, '__port', { value: port }); Object.defineProperty(port, '__w', { value: -1 }); var sy = this; g.setTimeout(function () { var e = new g.Event('error'); if (g.__cyberDispatchTrusted) g.__cyberDispatchTrusted(sy, e); else sy.dispatchEvent(e); }, 0); return; }\n"
    "      var o = options !== undefined && options !== null && typeof options === 'object' ? options : null;\n"
    "      if (o && o.type !== undefined && ['classic', 'module'].indexOf(String(o.type)) < 0) throw new TypeError(\"Failed to construct 'SharedWorker': The provided value '\" + o.type + \"' is not a valid enum value of type WorkerType.\");\n"
    "      var mod = !!o && String(o.type) === 'module';\n"
    "      if (mod) { var cr2_ = o.credentials === undefined ? 'same-origin' : String(o.credentials); mod = cr2_ === 'omit' ? 2 : cr2_ === 'include' ? 3 : 1; }\n"
    "      Object.defineProperty(this, '__port', { value: port });\n"
    "      Object.defineProperty(port, '__sw', { value: this });\n"
    "      if (g.__cyberCsp && !g.__cyberCsp.allow('worker', abs, null, 0)) { Object.defineProperty(port, '__w', { value: -1 }); g.__cyberCsp.errorLater(this); return; }\n"
    /* (a shared worker of this URL and name already, of another type or credentials mode: an error, HTML 10.2.6.4) */
    "      var nm = typeof options === 'string' ? options : o && o.name !== undefined ? String(o.name) : '';\n"
    "      var cred = o && o.credentials !== undefined ? String(o.credentials) : 'same-origin';\n"
    "      var reg = g.__cyberShared ? (g.__cyberShared.sharedWorkers || (g.__cyberShared.sharedWorkers = {})) : {};\n"
    "      var key = abs + '\\n' + nm, was = reg[key];\n"
    "      if (was && (was.mod !== mod || was.cred !== cred)) {\n"
    "        Object.defineProperty(port, '__w', { value: -1 });\n"
    "        var self_ = this;\n"
    "        g.setTimeout(function () { var e = new g.Event('error'); if (g.__cyberDispatchTrusted) g.__cyberDispatchTrusted(self_, e); else self_.dispatchEvent(e); }, 0);\n"
    "        return;\n"
    "      }\n"
    "      if (!was) reg[key] = { mod: mod, cred: cred };\n"
    "      Object.defineProperty(port, '__w', { value: start(port, abs, true, g.__cyberBlobText(abs), mod, /^(blob|data):/i.test(abs) && g.__cyberCsp ? g.__cyberCsp.serialize() : undefined) });\n"
    "    }\n"
    "  }\n"
    "  Object.defineProperty(SharedWorker.prototype, 'port', { configurable: true, enumerable: true,\n"
    "    get: { port: function () { if (!(this instanceof SharedWorker)) throw new TypeError('Illegal invocation'); return this.__port; } }.port });\n"
    "  Object.defineProperty(SharedWorker.prototype, 'onerror', { configurable: true, enumerable: true,\n"
    "    get: function () { if (!(this instanceof SharedWorker)) throw new TypeError('Illegal invocation'); return this.__oe || null; },\n"
    "    set: function (f) { if (!(this instanceof SharedWorker)) throw new TypeError('Illegal invocation'); this.__oe = typeof f === 'function' ? f : null; } });\n"
    "  Object.defineProperty(g, 'SharedWorker', { value: SharedWorker, writable: true, configurable: true });\n"
    "  g.__cyberWorkerError = function (w) { var t = w.__sw || w; t.dispatchEvent(new Event('error')); };\n"
    "  g.__cyberWorkerErrorEvent = function (w, d) {\n"
    "    if (w.__sw || !d) return;\n"
    "    var init = { message: String(d.message || ''), filename: String(d.filename || ''), lineno: d.lineno | 0, colno: d.colno | 0, cancelable: true };\n"
    "    if (!w.dispatchEvent(new ErrorEvent('error', init))) return;\n"
    "    if (g.dispatchEvent(new ErrorEvent('error', Object.assign({ error: null }, init))) && typeof g.__cyberWorkerOutError === 'function') g.__cyberWorkerOutError(init.message, init.filename, init.lineno, init.colno);\n"
    "  };\n"
    "  g.__cyberWorkerDeliver = function (w, data, bufs) { var d = g.__cyberUnwire(data, bufs); w.dispatchEvent(new MessageEvent('message', { data: d, ports: g.__cyberTakePorts ? g.__cyberTakePorts() : [] })); };\n"
    "})";

void worker_api_install(JSContextHandle ctx, GCValue global) {
    static const struct { const char *name; JSCFunction *fn; int len; } natives[] = {
        { "__cyberWorkerStart", js_worker_start, 2 }, { "__cyberWorkerPost", js_worker_post, 2 },
        { "__cyberWorkerTerminate", js_worker_terminate, 1 }, { "__cyberWorkerOut", js_worker_out, 1 },
        { "__cyberImport", js_worker_import, 1 }, { "__cyberWorkerOutError", js_worker_out_error, 4 },
        { "__cyberWorkerThreaded", js_worker_threaded, 1 },
    };
    for (size_t i = 0; i < sizeof natives / sizeof natives[0]; i++)
        JS_DefinePropertyValueStr(ctx, global, natives[i].name, JS_NewCFunction(ctx, natives[i].fn, natives[i].name, natives[i].len),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    GCValue fn = JS_Eval(ctx, k_worker_class, sizeof k_worker_class - 1, "<worker>", JS_EVAL_TYPE_GLOBAL);
    GCValue r = JS_IsException(fn) ? fn : JS_Call(ctx, fn, JS_UNDEFINED, 1, &global);
    if (JS_IsException(r)) JS_GetException(ctx);
}
