/*
 * worker_thread.c - dedicated workers on threads of their own
 * (WORKER_THREADS_DESIGN.md; HTML 10.2: a worker has its own event loop,
 * run in parallel with the page's).
 *
 * Each worker gets a thread, a GC domain (a heap of its own in the
 * process's reservation, its own collector thread) and a runtime made on
 * that thread.  Its global scope is worker_thread.js's: nothing of the
 * page's realm is there, so no state of the page's thread is touched.  A
 * worker whose script needs more of the platform than that (WebAssembly,
 * URL, Blob ...) runs on the page's thread as before (worker_api.c);
 * worker_thread_eligible decides.  fetch and importScripts are the
 * worker's own: each request runs on a helper thread (importScripts's on
 * the worker's, which waits as the spec has it), js_quickjs_http_run.
 *
 * Messages go both ways as the wire format's JSON (platform_api.js) with
 * the ArrayBuffers beside it as bytes: a queue into each worker (its event
 * woken), and one out of all of them that the page's turn drains
 * (worker_api_tick), its event woken for the page's loop.
 *
 * CYBER_WORKER_THREADS=0: every worker on the page's thread.
 */
#define _CRT_RAND_S
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "worker_thread.h"
/* (strings from JS_ToCString are the GC's: nothing to free) */
static inline void JS_FreeCString(JSContextHandle ctx, const char *s) { (void)ctx; (void)s; }
#include "platform.h"
#include "js_quickjs.h"

static const char k_worker_thread_js[] =
#include "worker_thread_js.inc"
;

struct WThread {
    int row;
    char *url, *src, *name;
    HANDLE thread, ev;
    SRWLOCK lk;
    WTMsg *in_head, *in_tail;      /* to the worker (lk) */
    volatile LONG stop;            /* terminate(): the page's */
    volatile LONG closed;          /* close(): the worker's own */
    volatile LONG done;            /* its thread has ended */
    volatile LONG refs;            /* the list's, and one per fetch still out */
    struct WThread *next;
};

static SRWLOCK g_lk = SRWLOCK_INIT;
static WThread *g_all;             /* (g_lk) */
static WTMsg *g_out_head, *g_out_tail;   /* (g_lk) */
static HANDLE g_wake;
static volatile LONG g_running;

static __thread WThread *t_wt;

HANDLE worker_thread_wake_event(void) {
    if (!g_wake) {
        HANDLE e = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (InterlockedCompareExchangePointer((PVOID *)&g_wake, e, NULL)) CloseHandle(e);
    }
    return g_wake;
}

int worker_thread_running(void) { return (int)g_running; }

static int threads_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_WORKER_THREADS"); on = !(e && e[0] == '0'); }
    return on;
}

/* (a name the script uses, as a whole word) */
static bool uses(const char *s, const char *word) {
    size_t n = strlen(word);
    for (const char *p = strstr(s, word); p; p = strstr(p + 1, word)) {
        bool before = p == s || !(p[-1] == '_' || p[-1] == '$' || (p[-1] >= '0' && p[-1] <= '9') || ((p[-1] | 32) >= 'a' && (p[-1] | 32) <= 'z'));
        char c = p[n];
        bool after = !(c == '_' || c == '$' || (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z'));
        if (before && after) return true;
    }
    return false;
}

bool worker_thread_eligible(const char *src) {
    if (!threads_on() || !src) return false;
    if (!gc_is_initialized() || gc_domains_alive() >= 24) return false;
    /* (what worker_thread.js does not have: the page's thread runs these) */
    static const char *const k_needs[] = {
        /* (ports: a MessagePort given it by the page, which cannot cross to a thread) */
        "ports", "indexedDB", "IDBFactory", "caches",
        "WebSocket", "WebTransport", "BroadcastChannel",
        "FileReader", "FileReaderSync", "File", "URL", "URLSearchParams",
        "EventSource", "Notification", "locks", "SharedArrayBuffer", "Atomics", "ReadableStream", "WritableStream",
        "TransformStream", "CompressionStream", "DecompressionStream", "VideoFrame", "VideoDecoder", "VideoEncoder",
        "AudioData", "AudioDecoder", "EncodedVideoChunk", "FontFace", "fonts", "subtle", "storage",
        "AbortController", "AbortSignal", "CustomEvent", "Intl", "WorkerNavigator", "serviceWorker", "gpu",
        "RTCPeerConnection", "RTCRtpScriptTransformer", "onrtctransform", "PerformanceObserver",
        "Path2D", "DOMMatrix", "DOMPoint", "DOMRect", "DOMQuad", "CanvasGradient", "Temporal",
    };
    /* (an OffscreenCanvas there draws only images and rects, on the CPU: text, paths and other contexts are the page's) */
    static const char *const k_canvas_needs[] = {
        "fillText", "strokeText", "beginPath", "moveTo", "lineTo", "arc", "arcTo", "ellipse", "bezierCurveTo", "quadraticCurveTo",
        "createLinearGradient", "createRadialGradient", "createConicGradient", "createPattern", "strokeRect", "convertToBlob",
        "webgl", "webgl2", "bitmaprenderer", "transferControlToOffscreen",
    };
    bool ok = true, why = getenv("CYBER_WT_WHY") != NULL;
    for (size_t i = 0; i < sizeof k_needs / sizeof k_needs[0] && (ok || why); i++)
        if (uses(src, k_needs[i])) { ok = false; if (why) fprintf(stderr, "[wt-why] %zu bytes uses %s\n", strlen(src), k_needs[i]); }
    if (uses(src, "OffscreenCanvas"))
        for (size_t i = 0; i < sizeof k_canvas_needs / sizeof k_canvas_needs[0] && (ok || why); i++)
            if (uses(src, k_canvas_needs[i])) { ok = false; if (why) fprintf(stderr, "[wt-why] %zu bytes uses %s\n", strlen(src), k_canvas_needs[i]); }
    return ok;
}

static void msg_free(WTMsg *m) {
    if (!m) return;
    free(m->json);
    for (int i = 0; i < m->nbufs; i++) free(m->bufs[i]);
    free(m->bufs);
    free(m->lens);
    free(m);
}
void worker_thread_msg_free(WTMsg *m) { msg_free(m); }

/* A message of json and the ArrayBuffers of array bufs (copied). */
static WTMsg *msg_make(JSContextHandle ctx, int kind, const char *json, GCValue bufs) {
    WTMsg *m = (WTMsg *)calloc(1, sizeof *m);
    if (!m) return NULL;
    m->kind = kind;
    m->json = strdup(json ? json : "null");
    int32_t n = 0;
    if (JS_IsObject(bufs)) {
        GCValue lv = JS_GetPropertyStr(ctx, bufs, "length");
        JS_ToInt32(ctx, &n, lv);
    }
    if (n > 0) {
        m->bufs = (uint8_t **)calloc((size_t)n, sizeof(uint8_t *));
        m->lens = (size_t *)calloc((size_t)n, sizeof(size_t));
        if (!m->bufs || !m->lens) { msg_free(m); return NULL; }
        m->nbufs = n;
        for (int32_t i = 0; i < n; i++) {
            GCValue b = JS_GetPropertyUint32(ctx, bufs, (uint32_t)i);
            size_t len = 0;
            uint8_t *p = JS_GetArrayBuffer(ctx, &len, b);
            if (!p) { if (JS_HasException(ctx)) JS_GetException(ctx); len = 0; }
            m->bufs[i] = (uint8_t *)malloc(len ? len : 1);
            if (!m->bufs[i]) { msg_free(m); return NULL; }
            if (len) memcpy(m->bufs[i], p, len);
            m->lens[i] = len;
        }
    }
    return m;
}

WTMsg *worker_thread_msg(JSContextHandle ctx, int kind, const char *json, GCValue bufs) { return msg_make(ctx, kind, json, bufs); }

/* The ArrayBuffers of a message, made in ctx. */
GCValue worker_thread_msg_bufs(JSContextHandle ctx, const WTMsg *m) {
    GCValue a = JS_NewArray(ctx);
    for (int i = 0; i < m->nbufs; i++)
        JS_SetPropertyUint32(ctx, a, (uint32_t)i, JS_NewArrayBufferCopy(ctx, m->bufs[i], m->lens[i]));
    return a;
}

static void out_push(WTMsg *m) {
    if (!m) return;
    AcquireSRWLockExclusive(&g_lk);
    if (g_out_tail) g_out_tail->next = m; else g_out_head = m;
    g_out_tail = m;
    ReleaseSRWLockExclusive(&g_lk);
    SetEvent(worker_thread_wake_event());
}

WTMsg *worker_thread_take_out(void) {
    if (!g_out_head) return NULL;
    AcquireSRWLockExclusive(&g_lk);
    WTMsg *m = g_out_head;
    g_out_head = g_out_tail = NULL;
    ReleaseSRWLockExclusive(&g_lk);
    return m;
}

/* ---- the worker's natives ---- */

static GCValue n_post(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    WThread *t = t_wt;
    if (!t || t->closed || t->stop) return JS_UNDEFINED;
    const char *j = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (!j) return JS_EXCEPTION;
    WTMsg *m = msg_make(ctx, WTM_MESSAGE, j, argc > 1 ? argv[1] : JS_UNDEFINED);
    JS_FreeCString(ctx, j);
    if (!m) return JS_ThrowOutOfMemory(ctx);
    m->row = t->row;
    out_push(m);
    return JS_UNDEFINED;
}

static GCValue n_print(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t lv = 0;
    if (argc > 0) JS_ToInt32(ctx, &lv, argv[0]);
    const char *s = argc > 1 ? JS_ToCString(ctx, argv[1]) : NULL;
    fprintf(stderr, "[worker %d%s] %s\n", t_wt ? t_wt->row : -1, lv == 2 ? " error" : lv == 1 ? " warn" : "", s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static double now_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static GCValue n_now(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewFloat64(ctx, now_ms());
}

static GCValue n_random(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    size_t off = 0, len = 0, bpe = 0;
    GCValue ab = JS_GetTypedArrayBuffer(ctx, argv[0], &off, &len, &bpe);
    if (JS_IsException(ab)) return JS_EXCEPTION;
    size_t cap = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &cap, ab);
    if (!p || off + len > cap) return JS_UNDEFINED;
    for (size_t i = 0; i < len; i += 4) {
        unsigned int r = 0;
        rand_s(&r);
        for (size_t k = 0; k < 4 && i + k < len; k++) p[off + i + k] = (uint8_t)(r >> (8 * k));
    }
    return JS_UNDEFINED;
}

static GCValue n_error(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    WThread *t = t_wt;
    if (!t) return JS_UNDEFINED;
    GCValue o = JS_NewObject(ctx);
    static const char *const k[] = { "message", "filename", "lineno", "colno" };
    for (int i = 0; i < 4 && i < argc; i++) JS_SetPropertyStr(ctx, o, k[i], argv[i]);
    GCValue s = JS_JSONStringify(ctx, o, JS_UNDEFINED, JS_UNDEFINED);
    const char *j = JS_IsString(s) ? JS_ToCString(ctx, s) : NULL;
    WTMsg *m = (WTMsg *)calloc(1, sizeof *m);
    if (m) { m->kind = WTM_ERROR_EVENT; m->row = t->row; m->json = strdup(j ? j : "null"); out_push(m); }
    if (j) JS_FreeCString(ctx, j);
    return JS_UNDEFINED;
}

static GCValue n_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    if (t_wt) InterlockedExchange(&t_wt->closed, 1);
    return JS_UNDEFINED;
}

static void wt_free(WThread *t) {
    for (WTMsg *m = t->in_head, *n2; m; m = n2) { n2 = m->next; msg_free(m); }
    if (t->thread) CloseHandle(t->thread);
    if (t->ev) CloseHandle(t->ev);
    free(t->url); free(t->src); free(t->name); free(t);
}
static void wt_unref(WThread *t) { if (InterlockedDecrement(&t->refs) == 0) wt_free(t); }

/* ---- fetch and importScripts: js_quickjs_http_run ---- */

typedef struct HttpJob {
    WThread *t;
    int id;
    char *url, *method, *body;
    size_t body_len;
    char **hs;
    int nh, mode;
    char origin[512];
    HANDLE done_ev;                /* importScripts's: set when result is there (manual reset) */
    WTMsg *result;
    volatile LONG refs;            /* importScripts's: the worker's and the helper's */
} HttpJob;

static void job_free(HttpJob *j) {
    if (!j) return;
    if (j->done_ev) CloseHandle(j->done_ev);
    msg_free(j->result);
    free(j->url); free(j->method); free(j->body);
    for (int i = 0; i < j->nh; i++) free(j->hs[i]);
    free(j->hs);
    free(j);
}

/* (a JSON string of s, into b) */
static size_t json_str(char *b, size_t cap, const char *s) {
    size_t o = 0;
    if (o < cap) b[o++] = '"';
    for (; s && *s && o + 8 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { b[o++] = '\\'; b[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(b + o, cap - o, "\\u%04x", c);
        else b[o++] = (char)c;
    }
    if (o < cap) b[o++] = '"';
    if (o < cap) b[o] = 0; else b[cap - 1] = 0;
    return o;
}

/* The request of j, answered as a message: json { status, url, err }, bufs [head, body]. */
static WTMsg *job_run(HttpJob *j) {
    int status = 0;
    char *head = NULL, *body = NULL;
    size_t hl = 0, bl = 0;
    static __thread char fin[8192];
    char err[256];
    bool ok = js_quickjs_http_run(j->url, j->method, j->body, j->body_len, (const char **)j->hs, j->nh, j->mode, j->origin,
                                  &status, &head, &hl, &body, &bl, fin, sizeof fin, err, sizeof err);
    WTMsg *m = (WTMsg *)calloc(1, sizeof *m);
    size_t cap = strlen(fin) * 6 + sizeof err * 6 + 64;
    char *js = m ? (char *)malloc(cap) : NULL;
    if (m) { m->bufs = (uint8_t **)calloc(2, sizeof(uint8_t *)); m->lens = (size_t *)calloc(2, sizeof(size_t)); }
    if (!m || !js || !m->bufs || !m->lens) { free(js); free(head); free(body); msg_free(m); return NULL; }
    size_t o = (size_t)snprintf(js, cap, "{\"status\":%d,\"url\":", ok ? status : 0);
    o += json_str(js + o, cap - o, ok ? fin : "");
    o += (size_t)snprintf(js + o, cap - o, ",\"err\":");
    o += json_str(js + o, cap - o, ok ? "" : err);
    snprintf(js + o, cap - o, "}");
    m->kind = WTM_HTTP;
    m->row = j->id;
    m->json = js;
    m->nbufs = 2;
    m->bufs[0] = (uint8_t *)(head ? head : calloc(1, 1)); m->lens[0] = head ? hl : 0;
    m->bufs[1] = (uint8_t *)(body ? body : calloc(1, 1)); m->lens[1] = body ? bl : 0;
    return m;
}

static void job_unref(HttpJob *j) { if (InterlockedDecrement(&j->refs) == 0) job_free(j); }

static DWORD WINAPI job_main(LPVOID arg) {
    HttpJob *j = (HttpJob *)arg;
    WThread *t = j->t;
    if (j->done_ev) {
        /* (importScripts's: the answer to the worker waiting, unless terminate() let it go) */
        if (!t->stop) j->result = job_run(j);
        SetEvent(j->done_ev);
        job_unref(j);
        wt_unref(t);
        return 0;
    }
    WTMsg *m = t->stop || t->done ? NULL : job_run(j);
    job_free(j);
    if (m) {
        AcquireSRWLockExclusive(&t->lk);
        bool gone = t->stop || t->done;
        if (!gone) { m->next = NULL; if (t->in_tail) t->in_tail->next = m; else t->in_head = m; t->in_tail = m; }
        ReleaseSRWLockExclusive(&t->lk);
        if (gone) msg_free(m); else SetEvent(t->ev);
    }
    wt_unref(t);
    return 0;
}

/* __wtHttp(id, url, method, headers ["Name: value"], body ArrayBuffer|null, mode 0|1, origin): the answer comes as
 * __wtHttpDone(id, json, [head, body]); id < 0: here and now (importScripts), the record { status, url, err, head,
 * body } returned. */
static GCValue n_http(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    WThread *t = t_wt;
    if (!t || argc < 7) return JS_ThrowTypeError(ctx, "__wtHttp: arguments");
    int32_t id = 0, mode = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &mode, argv[5]);
    HttpJob *j = (HttpJob *)calloc(1, sizeof *j);
    if (!j) return JS_ThrowOutOfMemory(ctx);
    j->t = t; j->id = id; j->mode = mode;
    const char *u = JS_ToCString(ctx, argv[1]), *me = JS_ToCString(ctx, argv[2]), *o = JS_ToCString(ctx, argv[6]);
    j->url = strdup(u ? u : ""); j->method = strdup(me ? me : "GET");
    snprintf(j->origin, sizeof j->origin, "%s", o ? o : "");
    int32_t n = 0;
    if (JS_IsObject(argv[3])) JS_ToInt32(ctx, &n, JS_GetPropertyStr(ctx, argv[3], "length"));
    if (n > 60) n = 60;
    j->hs = (char **)calloc((size_t)(n > 0 ? n : 1), sizeof(char *));
    for (int32_t i = 0; j->hs && i < n; i++) {
        const char *h = JS_ToCString(ctx, JS_GetPropertyUint32(ctx, argv[3], (uint32_t)i));
        if (!h) { if (JS_HasException(ctx)) JS_GetException(ctx); continue; }
        /* (a ByteString: UTF-8 back to its bytes) */
        size_t hl = strlen(h), w = 0;
        char *b = (char *)malloc(hl + 1);
        if (!b) continue;
        for (size_t k = 0; k < hl; k++) {
            unsigned char ch = (unsigned char)h[k];
            if ((ch == 0xC2 || ch == 0xC3) && k + 1 < hl && ((unsigned char)h[k + 1] & 0xC0) == 0x80) { b[w++] = (char)(((ch & 3) << 6) | ((unsigned char)h[k + 1] & 0x3F)); k++; }
            else b[w++] = (char)ch;
        }
        b[w] = 0;
        j->hs[j->nh++] = b;
    }
    if (JS_IsObject(argv[4])) {
        size_t len = 0;
        uint8_t *p = JS_GetArrayBuffer(ctx, &len, argv[4]);
        if (!p) { if (JS_HasException(ctx)) JS_GetException(ctx); }
        else if (len) { j->body = (char *)malloc(len); if (j->body) { memcpy(j->body, p, len); j->body_len = len; } }
    }
    if (!j->url || !j->method || !j->hs) { job_free(j); return JS_ThrowOutOfMemory(ctx); }
    if (id < 0) {
        /* (on a helper too, the worker waiting for it or for terminate(): a script that never comes does not keep the
         * thread from ending) */
        WTMsg *m = NULL;
        j->done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        j->refs = 2;
        InterlockedIncrement(&t->refs);
        HANDLE h = j->done_ev ? CreateThread(NULL, 256u << 10, job_main, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL) : NULL;
        if (!h) {
            InterlockedDecrement(&t->refs);
            m = job_run(j);
            job_free(j);
        } else {
            CloseHandle(h);
            HANDLE ws[2] = { j->done_ev, t->ev };
            while (WaitForMultipleObjects(2, ws, FALSE, INFINITE) != WAIT_OBJECT_0)
                if (t->stop) { job_unref(j); return JS_ThrowInternalError(ctx, "terminated"); }
            m = j->result;
            j->result = NULL;
            job_unref(j);
        }
        if (!m) return JS_ThrowOutOfMemory(ctx);
        GCValue r = JS_ParseJSON(ctx, m->json, strlen(m->json), "<http>");
        if (JS_IsObject(r)) {
            JS_SetPropertyStr(ctx, r, "head", JS_NewArrayBufferCopy(ctx, m->bufs[0], m->lens[0]));
            JS_SetPropertyStr(ctx, r, "body", JS_NewArrayBufferCopy(ctx, m->bufs[1], m->lens[1]));
        }
        msg_free(m);
        return r;
    }
    InterlockedIncrement(&t->refs);
    HANDLE h = CreateThread(NULL, 256u << 10, job_main, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) { InterlockedDecrement(&t->refs); job_free(j); return JS_ThrowTypeError(ctx, "Failed to fetch"); }
    CloseHandle(h);
    return JS_UNDEFINED;
}

/* __wtEval(src, url): a classic script run in the global scope (importScripts); its exception thrown on */
static GCValue n_eval(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, argv[0]);
    const char *u = JS_ToCString(ctx, argv[1]);
    if (!s || !u) return JS_EXCEPTION;
    return JS_Eval(ctx, s, len, u, JS_EVAL_TYPE_GLOBAL);
}

/* __wtDecode(bytes): an image's [width, height, RGBA buffer] (straight alpha), null when undecodable
 * (createImageBitmap of a Blob, worker_thread.js; image_cache.c's decoders, safe on any thread) */
extern uint8_t *image_decode_rgba(const uint8_t *d, size_t n, int *ow, int *oh);
static GCValue n_decode(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t len = 0;
    uint8_t *p = argc > 0 && JS_IsObject(argv[0]) ? JS_GetArrayBuffer(ctx, &len, argv[0]) : NULL;
    if (!p) { if (JS_HasException(ctx)) JS_GetException(ctx); return JS_NULL; }
    int w = 0, h = 0;
    uint8_t *px = image_decode_rgba(p, len, &w, &h);
    if (!px || w <= 0 || h <= 0 || (size_t)w * (size_t)h > (size_t)1 << 28) { free(px); return JS_NULL; }
    GCValue a = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, a, 0, JS_NewInt32(ctx, w));
    JS_SetPropertyUint32(ctx, a, 1, JS_NewInt32(ctx, h));
    JS_SetPropertyUint32(ctx, a, 2, JS_NewArrayBufferCopy(ctx, px, (size_t)w * (size_t)h * 4));
    free(px);
    return a;
}

/* __wtWasm(): WebAssembly made in this realm, wasm.js (platform_api.c's text) run with this global as its window */
extern const char *platform_wasm_js(void);
static GCValue n_wasm(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    const char *src = platform_wasm_js();
    GCValue fn = JS_Eval(ctx, src, strlen(src), "<wasm>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(fn)) return fn;
    if (!JS_IsFunction(ctx, fn)) return JS_UNDEFINED;
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue args[2] = { g, g };
    return JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
}

/* (terminate(): a script that never yields is stopped too) */
static int wt_interrupt(JSRuntimeHandle rt, void *opaque) {
    (void)rt;
    WThread *t = (WThread *)opaque;
    return t && t->stop ? 1 : 0;
}

static void report(JSContextHandle ctx) {
    GCValue exc = JS_GetException(ctx);
    if (t_wt && t_wt->stop) return;   /* (terminate(): the interrupt is not the script's error) */
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue rf = JS_GetPropertyStr(ctx, g, "__wtReport");
    if (JS_IsFunction(ctx, rf)) {
        GCValue r = JS_Call(ctx, rf, g, 1, &exc);
        if (JS_IsException(r)) JS_GetException(ctx);
    }
}

static void run_jobs(JSRuntimeHandle rt) {
    JSContextHandle pc = GC_HANDLE_NULL;
    int n = 0;
    while (JS_ExecutePendingJob(rt, &pc) > 0 && ++n < 100000) { }
}

static DWORD WINAPI wt_main(LPVOID arg) {
    WThread *t = (WThread *)arg;
    t_wt = t;
    struct GCDomain *d = gc_domain_new();
    if (!d) {
        WTMsg *m = (WTMsg *)calloc(1, sizeof *m);
        if (m) { m->kind = WTM_FAILED; m->row = t->row; out_push(m); }
        InterlockedExchange(&t->done, 1);
        InterlockedDecrement(&g_running);
        return 0;
    }
    JS_SetWorkerThread();
    JSRuntimeHandle rt = JS_NewRuntime();
    JS_SetMaxStackSize(rt, 12u << 20);
    JS_SetInterruptHandler(rt, wt_interrupt, t);
    JSContextHandle ctx = JS_NewContext(rt);
    JS_AddIntrinsicBaseObjects(ctx);
    JS_AddIntrinsicEval(ctx);
    JS_AddIntrinsicRegExp(ctx);
    JS_AddIntrinsicJSON(ctx);
    JS_AddIntrinsicPromise(ctx);
    JS_AddIntrinsicMapSet(ctx);
    JS_AddIntrinsicTypedArrays(ctx);
    JS_AddIntrinsicProxy(ctx);
    JS_AddIntrinsicWeakRef(ctx);
    GCValue g = JS_GetGlobalObject(ctx);
    static const struct { const char *name; JSCFunction *fn; int len; } natives[] = {
        { "__wtPost", n_post, 2 }, { "__wtPrint", n_print, 2 }, { "__wtNow", n_now, 0 },
        { "__wtRandom", n_random, 1 }, { "__wtError", n_error, 4 }, { "__wtClose", n_close, 0 },
        { "__wtHttp", n_http, 7 }, { "__wtEval", n_eval, 2 },
        { "__wtDecode", n_decode, 1 }, { "__wtWasm", n_wasm, 0 },
    };
    for (size_t i = 0; i < sizeof natives / sizeof natives[0]; i++)
        JS_DefinePropertyValueStr(ctx, g, natives[i].name, JS_NewCFunction(ctx, natives[i].fn, natives[i].name, natives[i].len),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        JS_DefinePropertyValueStr(ctx, g, "__wtCores", JS_NewInt32(ctx, (int32_t)si.dwNumberOfProcessors), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        JS_DefinePropertyValueStr(ctx, g, "__wtUA", JS_NewString(ctx, CYBER_USER_AGENT), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    }
    bool ok = true;
    GCValue setup = JS_Eval(ctx, k_worker_thread_js, sizeof k_worker_thread_js - 1, "<worker scope>", JS_EVAL_TYPE_GLOBAL);
    GCValue args[3] = { g, JS_NewString(ctx, t->url), JS_NewString(ctx, t->name ? t->name : "") };
    GCValue r = JS_IsException(setup) ? setup : JS_Call(ctx, setup, JS_UNDEFINED, 3, args);
    if (JS_IsException(r)) {
        GCValue ex = JS_GetException(ctx);
        const char *es = JS_ToCString(ctx, ex);
        fprintf(stderr, "[worker %d] scope setup failed: %s\n", t->row, es ? es : "?");
        if (es) JS_FreeCString(ctx, es);
        ok = false;
    }
    if (ok && getenv("CYBER_WORKER_LOG")) fprintf(stderr, "[worker %d] on its own thread: %s\n", t->row, t->url);
    if (ok) {
        double t0 = now_ms();
        GCValue sr = JS_Eval(ctx, t->src, strlen(t->src), t->url, JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(sr)) report(ctx);
        run_jobs(rt);
        if (getenv("CYBER_WORKER_LOG")) fprintf(stderr, "[worker %d] script ran in %.1f ms\n", t->row, now_ms() - t0);
    }
    GCValue tick = ok ? JS_GetPropertyStr(ctx, g, "__wtTick") : JS_UNDEFINED;
    GCValue deliver = ok ? JS_GetPropertyStr(ctx, g, "__wtDeliver") : JS_UNDEFINED;
    GCValue http_done = ok ? JS_GetPropertyStr(ctx, g, "__wtHttpDone") : JS_UNDEFINED;
    while (ok && !t->stop && !t->closed) {
        /* One message, then one timer: each a task, its microtasks after it. */
        AcquireSRWLockExclusive(&t->lk);
        WTMsg *m = t->in_head;
        if (m) { t->in_head = m->next; if (!t->in_head) t->in_tail = NULL; }
        ReleaseSRWLockExclusive(&t->lk);
        if (m && m->kind == WTM_HTTP) {
            GCValue a[3] = { JS_NewInt32(ctx, m->row), JS_NewString(ctx, m->json), worker_thread_msg_bufs(ctx, m) };
            msg_free(m);
            GCValue dr = JS_Call(ctx, http_done, g, 3, a);
            if (JS_IsException(dr)) report(ctx);
            run_jobs(rt);
        } else if (m) {
            GCValue a[2] = { JS_NewString(ctx, m->json), worker_thread_msg_bufs(ctx, m) };
            msg_free(m);
            double m0 = now_ms();
            GCValue dr = JS_Call(ctx, deliver, g, 2, a);
            if (JS_IsException(dr)) report(ctx);
            run_jobs(rt);
            if (getenv("CYBER_WORKER_LOG")) fprintf(stderr, "[worker %d] message took %.1f ms\n", t->row, now_ms() - m0);
        }
        double next = -1;
        GCValue tr = JS_Call(ctx, tick, g, 0, NULL);
        if (JS_IsException(tr)) report(ctx);
        else JS_ToFloat64(ctx, &next, tr);
        run_jobs(rt);
        gc_tick();
        if (t->in_head || t->stop || t->closed) continue;
        DWORD ms = next < 0 ? INFINITE : next < 1 ? 0 : (DWORD)next;
        if (ms) WaitForSingleObject(t->ev, ms);
    }
    if (getenv("CYBER_WORKER_LOG")) fprintf(stderr, "[worker %d] ends (%s)\n", t->row, t->stop ? "terminated" : t->closed ? "closed" : "failed");
    JS_FreeRuntime(rt);
    gc_domain_free(d);
    JS_WorkerThreadEnd();
    {
        WTMsg *m = (WTMsg *)calloc(1, sizeof *m);
        if (m) { m->kind = ok ? WTM_ENDED : WTM_FAILED; m->row = t->row; out_push(m); }
    }
    AcquireSRWLockExclusive(&t->lk);
    InterlockedExchange(&t->done, 1);
    ReleaseSRWLockExclusive(&t->lk);
    InterlockedDecrement(&g_running);
    return 0;
}

WThread *worker_thread_start(int row, const char *url, const char *src, const char *name) {
    WThread *t = (WThread *)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->row = row;
    t->url = strdup(url);
    t->src = strdup(src);
    t->name = strdup(name ? name : "");
    t->refs = 1;
    InitializeSRWLock(&t->lk);
    t->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    InterlockedIncrement(&g_running);
    t->thread = CreateThread(NULL, 16u << 20, wt_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->thread) {
        InterlockedDecrement(&g_running);
        CloseHandle(t->ev);
        free(t->url); free(t->src); free(t->name); free(t);
        return NULL;
    }
    AcquireSRWLockExclusive(&g_lk);
    t->next = g_all;
    g_all = t;
    ReleaseSRWLockExclusive(&g_lk);
    return t;
}

void worker_thread_post(WThread *t, WTMsg *m) {
    if (!t || !m || t->stop || t->done) { msg_free(m); return; }
    m->next = NULL;
    AcquireSRWLockExclusive(&t->lk);
    if (t->in_tail) t->in_tail->next = m; else t->in_head = m;
    t->in_tail = m;
    ReleaseSRWLockExclusive(&t->lk);
    SetEvent(t->ev);
}

void worker_thread_terminate(WThread *t) {
    if (!t) return;
    InterlockedExchange(&t->stop, 1);
    SetEvent(t->ev);
}

/* The page's heap goes (navigation): every worker stopped, its thread waited for. */
void worker_thread_stop_all(void) {
    AcquireSRWLockExclusive(&g_lk);
    WThread *all = g_all;
    g_all = NULL;
    ReleaseSRWLockExclusive(&g_lk);
    for (WThread *t = all; t; t = t->next) worker_thread_terminate(t);
    for (WThread *t = all, *nx; t; t = nx) {
        nx = t->next;
        if (WaitForSingleObject(t->thread, 5000) != WAIT_OBJECT_0) {
            fprintf(stderr, "[worker %d] did not stop: left running\n", t->row);
            continue;   /* (its memory stays: the thread may still read it) */
        }
        wt_unref(t);   /* (a fetch still out frees it when it ends) */
    }
    for (WTMsg *m = worker_thread_take_out(), *n2; m; m = n2) { n2 = m->next; msg_free(m); }
}
