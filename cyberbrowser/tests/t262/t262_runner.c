/*
 * cb_t262: runs test262 tests on the engine.
 *
 *   cb_t262 <test262 root> <list file> [out file]
 *
 * The list file names one test per line, relative to <root>/test.  For each,
 * one line goes to the output: "PASS <path>" or "FAIL <path>: <why>".  Each
 * test runs in its strict and sloppy modes as its flags say (both must pass),
 * in a fresh context of one runtime per process, with the harness files it
 * includes, $262 (createRealm, evalScript, detachArrayBuffer, gc, global,
 * IsHTMLDDA), print, and the browser's Intl (browser/intl.js).  Module tests
 * load their imports from the test's directory.  tests/t262/run.js shards a
 * full run over processes and restarts one after a crash.  Lazy function compilation is off (see main;
 * T262_LAZY=1 keeps it on, as the browser has it).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <windows.h>
#include "quickjs.h"
#include "quickjs_gc_unified.h"
#include "cyber_sampler.h"

static const char *es_extras_js =
#include "browser/es_extras_js.inc"
;
static const char *intl_js =
#include "browser/intl_js.inc"
;
static const char *temporal_js =
#include "browser/temporal_js.inc"
;

static char g_root[1024];
static JSRuntimeHandle g_rt;
static char g_async_msg[1024];
static bool g_async_done;
static clock_t g_deadline;

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = (char *)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    size_t r = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[r] = 0;
    if (len) *len = r;
    return b;
}

/* ---- a growable string ---- */
typedef struct { char *p; size_t n, cap; } Buf;
static void buf_put(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        b->p = (char *)realloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void buf_str(Buf *b, const char *s) { buf_put(b, s, strlen(s)); }

/* ---- the frontmatter ---- */
typedef struct {
    bool strict_only, no_strict, module, raw, async, can_block_false;
    char includes[32][128];
    int n_includes;
    char neg_phase[32], neg_type[64];
} Meta;

static void parse_list(const char *s, const char *end, Meta *m, bool flags) {
    /* "[a, b]" on one line, or "- a" lines */
    const char *p = s;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '[' || *p == ',' || *p == '\n' || *p == '\r' || *p == '-' || *p == ']')) p++;
        const char *q = p;
        while (q < end && *q != ',' && *q != ']' && *q != '\n' && *q != '\r' && *q != ' ') q++;
        if (q > p) {
            size_t n = (size_t)(q - p);
            char w[128];
            if (n >= sizeof w) n = sizeof w - 1;
            memcpy(w, p, n); w[n] = 0;
            if (flags) {
                if (!strcmp(w, "onlyStrict")) m->strict_only = true;
                else if (!strcmp(w, "noStrict")) m->no_strict = true;
                else if (!strcmp(w, "module")) m->module = true;
                else if (!strcmp(w, "raw")) m->raw = true;
                else if (!strcmp(w, "async")) m->async = true;
                else if (!strcmp(w, "CanBlockIsFalse")) m->can_block_false = true;
            } else if (m->n_includes < 32) {
                strcpy(m->includes[m->n_includes++], w);
            }
        }
        p = q;
    }
}

static void parse_meta(const char *src, Meta *m) {
    memset(m, 0, sizeof *m);
    const char *a = strstr(src, "/*---");
    const char *z = a ? strstr(a, "---*/") : NULL;
    if (!a || !z) return;
    const char *p = a + 5;
    while (p < z) {
        const char *eol = p;
        while (eol < z && *eol != '\n') eol++;
        const char *t = p;
        while (t < eol && (*t == ' ' || *t == '\t')) t++;
        bool top = t == p;
        if (top && !strncmp(t, "flags:", 6)) {
            const char *s = t + 6, *e = eol;
            /* (a block list: the indented "- x" lines after it) */
            const char *nx = eol;
            while (nx < z) {
                const char *l = nx + 1, *le = l;
                while (le < z && *le != '\n') le++;
                const char *lt = l;
                while (lt < le && (*lt == ' ' || *lt == '\t')) lt++;
                if (lt == l || *lt != '-') break;
                e = le; nx = le;
            }
            parse_list(s, e, m, true);
        } else if (top && !strncmp(t, "includes:", 9)) {
            const char *s = t + 9, *e = eol;
            const char *nx = eol;
            while (nx < z) {
                const char *l = nx + 1, *le = l;
                while (le < z && *le != '\n') le++;
                const char *lt = l;
                while (lt < le && (*lt == ' ' || *lt == '\t')) lt++;
                if (lt == l || *lt != '-') break;
                e = le; nx = le;
            }
            parse_list(s, e, m, false);
        } else if (!top && !strncmp(t, "phase:", 6)) {
            sscanf(t + 6, " %31s", m->neg_phase);
        } else if (!top && !strncmp(t, "type:", 5)) {
            sscanf(t + 5, " %63s", m->neg_type);
        }
        p = eol + 1;
    }
}

/* ---- host functions ---- */
static GCValue exc_string(JSContextHandle ctx, GCValue e, char *out, size_t cap, char *type, size_t tcap);

static GCValue js_print(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    for (int i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (!s) continue;
        if (!strncmp(s, "Test262:AsyncTestComplete", 25)) g_async_done = true;
        else if (!strncmp(s, "Test262:AsyncTestFailure:", 25)) { g_async_done = true; snprintf(g_async_msg, sizeof g_async_msg, "%s", s + 25); }
    }
    return JS_UNDEFINED;
}

static GCValue js_gc(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    JS_RunGC(JS_GetRuntime(ctx));
    return JS_UNDEFINED;
}

static GCValue js_detach(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc > 0) JS_DetachArrayBuffer(ctx, argv[0]);
    return JS_NULL;
}

static GCValue js_eval_script(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    size_t len;
    const char *s = argc > 0 ? JS_ToCStringLen(ctx, &len, argv[0]) : NULL;
    if (!s) return JS_EXCEPTION;
    return JS_Eval(ctx, s, len, "<evalScript>", JS_EVAL_TYPE_GLOBAL);
}

static GCValue js_htmldda(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_NULL;
}

static GCValue make_262(JSContextHandle ctx);

static JSContextHandle new_realm(void);

static GCValue js_create_realm(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    JSContextHandle c = new_realm();
    if (!SAFE_VALID(c)) return JS_ThrowInternalError(ctx, "no realm");
    GCValue g = JS_GetGlobalObject(c);
    return JS_GetPropertyStr(c, g, "$262");
}

static GCValue js_agent_none(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "$262.agent is not supported");
}

static GCValue js_agent_now(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return JS_NewFloat64(ctx, (double)c.QuadPart * 1000.0 / (double)f.QuadPart);
}

static GCValue js_agent_sleep(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    double ms = 0;
    if (argc > 0 && JS_ToFloat64(ctx, &ms, argv[0])) return JS_EXCEPTION;
    if (ms > 0) Sleep((DWORD)ms);
    return JS_UNDEFINED;
}

static GCValue make_262(JSContextHandle ctx) {
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "global", g);
    JS_SetPropertyStr(ctx, o, "gc", JS_NewCFunction(ctx, js_gc, "gc", 0));
    JS_SetPropertyStr(ctx, o, "detachArrayBuffer", JS_NewCFunction(ctx, js_detach, "detachArrayBuffer", 1));
    JS_SetPropertyStr(ctx, o, "evalScript", JS_NewCFunction(ctx, js_eval_script, "evalScript", 1));
    JS_SetPropertyStr(ctx, o, "createRealm", JS_NewCFunction(ctx, js_create_realm, "createRealm", 0));
    GCValue dda = JS_NewCFunction(ctx, js_htmldda, "IsHTMLDDA", 0);
    JS_SetIsHTMLDDA(ctx, dda);
    JS_SetPropertyStr(ctx, o, "IsHTMLDDA", dda);
    GCValue agent = JS_NewObject(ctx);
    const char *an[] = { "start", "broadcast", "getReport" };
    for (int i = 0; i < 3; i++) JS_SetPropertyStr(ctx, agent, an[i], JS_NewCFunction(ctx, js_agent_none, an[i], 1));
    JS_SetPropertyStr(ctx, agent, "sleep", JS_NewCFunction(ctx, js_agent_sleep, "sleep", 1));
    JS_SetPropertyStr(ctx, agent, "monotonicNow", JS_NewCFunction(ctx, js_agent_now, "monotonicNow", 0));
    JS_SetPropertyStr(ctx, o, "agent", agent);
    return o;
}

static JSContextHandle new_realm(void) {
    JSContextHandle ctx = JS_NewContext(g_rt);
    if (!SAFE_VALID(ctx)) return ctx;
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
    JS_SetPropertyStr(ctx, g, "print", JS_NewCFunction(ctx, js_print, "print", 1));
    JS_SetPropertyStr(ctx, g, "$262", make_262(ctx));
    /* (the browser's Intl and Temporal, as pages get them, over the system ICU) */
    { extern void icu_api_install(JSContextHandle ctx, GCValue global); icu_api_install(ctx, g); }
    { extern void using_api_install(JSContextHandle ctx, GCValue global); using_api_install(ctx, g); }
    { extern void realm_api_install(JSContextHandle ctx, GCValue global); realm_api_install(ctx, g); }
    const char *srcs[3] = { es_extras_js, intl_js, temporal_js }, *names[3] = { "<es_extras>", "<intl>", "<temporal>" };
    for (int i = 0; i < 3; i++) {
        GCValue f = JS_Eval(ctx, srcs[i], strlen(srcs[i]), names[i], JS_EVAL_TYPE_GLOBAL);
        if (JS_IsFunction(ctx, f)) {
            GCValue args[2] = { g, g };
            JS_Call(ctx, f, JS_UNDEFINED, 2, args);
        }
        if (JS_HasException(ctx)) { const char *e = JS_ToCString(ctx, JS_GetException(ctx)); fprintf(stderr, "%s: %s\n", names[i], e ? e : "?"); }
    }
    return ctx;
}

/* ---- modules: imports resolved against the importing file's directory ---- */
static GCValue t262_normalize(JSContextHandle ctx, const char *base, const char *name, void *opaque) {
    (void)opaque;
    char out[2048];
    if (name[0] != '.') { snprintf(out, sizeof out, "%s", name); return JS_NewString(ctx, out); }
    snprintf(out, sizeof out, "%s", base);
    char *slash = strrchr(out, '/');
    if (slash) slash[1] = 0; else out[0] = 0;
    const char *n = name;
    for (;;) {
        if (!strncmp(n, "./", 2)) { n += 2; continue; }
        if (!strncmp(n, "../", 3)) {
            n += 3;
            size_t l = strlen(out);
            if (l) out[l - 1] = 0;
            slash = strrchr(out, '/');
            if (slash) slash[1] = 0; else out[0] = 0;
            continue;
        }
        break;
    }
    strncat(out, n, sizeof out - strlen(out) - 1);
    return JS_NewString(ctx, out);
}

static JSModuleDefHandle t262_loader(JSContextHandle ctx, const char *name, const char *attrs, void *opaque) {
    (void)opaque;
    char path[2048];
    const char *sep = strchr(name, '\x01');
    char nm[2048];
    snprintf(nm, sizeof nm, "%s", name);
    if (sep) nm[sep - name] = 0;
    snprintf(path, sizeof path, "%s/test/%s", g_root, nm);
    size_t len;
    char *src = read_file(path, &len);
    if (!src) { JS_ThrowReferenceError(ctx, "could not load module '%s'", nm); return (JSModuleDefHandle)(GC_HANDLE_NULL); }
    bool json = attrs && strstr(attrs, "\"json\"");
    bool text = attrs && strstr(attrs, "\"text\"");
    bool bytes = attrs && strstr(attrs, "\"bytes\"");
    GCValue mv;
    if (text || bytes) {
        /* import text / import bytes: a synthetic module whose default export is
           the file as a string, or as a Uint8Array over an immutable buffer */
        Buf b = {0};
        char esc[16];
        if (text) {
            buf_str(&b, "export default \"");
            for (size_t i = 0; i < len; i++) {
                unsigned char ch = (unsigned char)src[i];
                if (ch < 0x20 || ch == '"' || ch == '\\') {
                    snprintf(esc, sizeof esc, "\\u%04x", ch);
                    buf_str(&b, esc);
                } else {
                    buf_put(&b, (const char *)&src[i], 1);
                }
            }
            buf_str(&b, "\";");
        } else {
            buf_str(&b, "export default new Uint8Array(new Uint8Array([");
            for (size_t i = 0; i < len; i++) {
                snprintf(esc, sizeof esc, "%s%u", i ? "," : "", (unsigned char)src[i]);
                buf_str(&b, esc);
            }
            buf_str(&b, "]).buffer.transferToImmutable());");
        }
        mv = JS_Eval(ctx, b.p, b.n, name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        free(b.p);
    } else if (json) {
        Buf b = {0};
        buf_str(&b, "export default ");
        buf_put(&b, src, len);
        buf_str(&b, ";");
        GCValue chk = JS_ParseJSON(ctx, src, len, nm);
        if (JS_IsException(chk)) { free(src); free(b.p); return (JSModuleDefHandle)(GC_HANDLE_NULL); }
        mv = JS_Eval(ctx, b.p, b.n, name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        free(b.p);
    } else {
        mv = JS_Eval(ctx, src, len, name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    }
    free(src);
    if (JS_IsException(mv)) return (JSModuleDefHandle)(GC_HANDLE_NULL);
    return JS_VALUE_GET_MODULE_HANDLE(mv);
}

static int t262_interrupt(JSRuntimeHandle rt, void *opaque) {
    (void)rt; (void)opaque;
    return clock() > g_deadline;
}

/* ---- results ---- */
/* the exception's constructor name in type, its message in out */
static GCValue exc_string(JSContextHandle ctx, GCValue e, char *out, size_t cap, char *type, size_t tcap) {
    type[0] = 0;
    if (JS_IsObject(e)) {
        GCValue c = JS_GetPropertyStr(ctx, e, "constructor");
        if (JS_HasException(ctx)) JS_GetException(ctx);
        if (JS_IsObject(c)) {
            const char *n = JS_ToCString(ctx, JS_GetPropertyStr(ctx, c, "name"));
            if (JS_HasException(ctx)) JS_GetException(ctx);
            if (n) snprintf(type, tcap, "%s", n);
        }
    }
    const char *s = JS_ToCString(ctx, e);
    if (JS_HasException(ctx)) JS_GetException(ctx);
    snprintf(out, cap, "%s", s ? s : "?");
    for (char *p = out; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    return JS_UNDEFINED;
}

static void run_jobs(JSContextHandle ctx) {
    JSContextHandle c;
    for (;;) {
        int r = JS_ExecutePendingJob(g_rt, &c);
        if (r <= 0) break;
        if (clock() > g_deadline) break;
    }
    (void)ctx;
}

/* one mode of one test: NULL when it passed, else why not (in why) */
static const char *run_mode(const char *path, const char *src, size_t src_len, const Meta *m, bool strict, char *why, size_t wcap) {
    g_deadline = clock() + 20 * CLOCKS_PER_SEC;
    g_async_done = false;
    g_async_msg[0] = 0;
    JSContextHandle ctx = new_realm();
    if (!SAFE_VALID(ctx)) { snprintf(why, wcap, "no context"); return why; }
    char type[64], msg[900];
    /* the harness */
    if (!m->raw) {
        static const char *base[] = { "assert.js", "sta.js" };
        Buf h = {0};
        for (int i = 0; i < 2 + m->n_includes + (m->async ? 1 : 0); i++) {
            const char *name = i < 2 ? base[i] : i < 2 + m->n_includes ? m->includes[i - 2] : "doneprintHandle.js";
            char hp[2048];
            snprintf(hp, sizeof hp, "%s/harness/%s", g_root, name);
            size_t hl;
            char *hs = read_file(hp, &hl);
            if (!hs) { snprintf(why, wcap, "missing harness %s", name); return why; }
            buf_put(&h, hs, hl);
            buf_str(&h, "\n");
            free(hs);
        }
        GCValue r = JS_Eval(ctx, h.p, h.n, "<harness>", JS_EVAL_TYPE_GLOBAL | (strict ? JS_EVAL_FLAG_STRICT : 0));
        free(h.p);
        if (JS_IsException(r)) {
            exc_string(ctx, JS_GetException(ctx), msg, sizeof msg, type, sizeof type);
            snprintf(why, wcap, "harness threw %s", msg);
            return why;
        }
    }
    bool neg = m->neg_phase[0] != 0;
    GCValue r;
    if (m->module) {
        char rel[2048];
        snprintf(rel, sizeof rel, "%s", path);
        r = JS_Eval(ctx, src, src_len, rel, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (!JS_IsException(r)) {
            if (JS_ResolveModule(ctx, r) < 0) r = JS_EXCEPTION;
            else r = JS_EvalFunction(ctx, r);
        }
    } else {
        Buf b = {0};
        if (strict) buf_str(&b, "\"use strict\";\n");
        buf_put(&b, src, src_len);
        r = JS_Eval(ctx, b.p, b.n, path, JS_EVAL_TYPE_GLOBAL);
        free(b.p);
    }
    GCValue exc = JS_UNDEFINED;
    bool threw = JS_IsException(r);
    if (threw) exc = JS_GetException(ctx);
    run_jobs(ctx);
    if (!threw && m->module && JS_IsObject(r) && JS_PromiseState(ctx, r) == JS_PROMISE_REJECTED) {
        threw = true;
        exc = JS_PromiseResult(ctx, r);
    }
    if (clock() > g_deadline) { snprintf(why, wcap, "timeout"); return why; }
    if (neg) {
        if (!threw) { snprintf(why, wcap, "expected %s %s, nothing thrown", m->neg_phase, m->neg_type); return why; }
        exc_string(ctx, exc, msg, sizeof msg, type, sizeof type);
        if (strcmp(type, m->neg_type)) { snprintf(why, wcap, "expected %s %s, got %s: %s", m->neg_phase, m->neg_type, type, msg); return why; }
        return NULL;
    }
    if (threw) {
        exc_string(ctx, exc, msg, sizeof msg, type, sizeof type);
        snprintf(why, wcap, "threw %s", msg);
        return why;
    }
    if (m->async) {
        if (!g_async_done) { snprintf(why, wcap, "async: $DONE never called"); return why; }
        if (g_async_msg[0]) { snprintf(why, wcap, "async: %s", g_async_msg); return why; }
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: cb_t262 <test262 root> <list> [out]\n"); return 2; }
    snprintf(g_root, sizeof g_root, "%s", argv[1]);
    FILE *out = argc > 3 ? fopen(argv[3], "a") : stdout;
    if (!out) return 2;
    /* Full parsing: the browser compiles function bodies lazily (a syntax error in a body is reported at the
     * function's first call, not when the script loads); test262's early errors need the whole script parsed
     * up front.  T262_LAZY=1 measures the browser's default instead. */
    if (!getenv("T262_LAZY")) _putenv("CYBER_NO_LAZY=1");
    if (!gc_init()) { fprintf(stderr, "gc_init failed\n"); return 2; }
    g_rt = JS_NewRuntime();
    JS_SetMaxStackSize(g_rt, 32 * 1024 * 1024);
    JS_SetModuleLoaderFunc2(g_rt, t262_normalize, t262_loader, NULL, NULL);
    JS_SetInterruptHandler(g_rt, t262_interrupt, NULL);
    cyber_sampler_start();      /* (CYBER_SAMPLE=<file>: profiles the run, as the browser's) */
    JS_SetCanBlock(g_rt, true);
    size_t ll;
    char *list = read_file(argv[2], &ll);
    if (!list) return 2;
    int n_since_gc = 0;
    for (char *line = strtok(list, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        if (!*line) continue;
        char path[2048];
        snprintf(path, sizeof path, "%s/test/%s", g_root, line);
        size_t len;
        char *src = read_file(path, &len);
        if (!src) { fprintf(out, "FAIL %s: unreadable\n", line); fflush(out); continue; }
        Meta m;
        parse_meta(src, &m);
        char why[1200];
        const char *bad = NULL;
        bool modes[2] = { false, false };   /* sloppy, strict */
        if (m.module || m.raw || m.no_strict) modes[0] = true;
        else if (m.strict_only) modes[1] = true;
        else modes[0] = modes[1] = true;
        if (m.can_block_false) JS_SetCanBlock(g_rt, false);
        for (int k = 0; k < 2 && !bad; k++) {
            if (!modes[k]) continue;
            bad = run_mode(line, src, len, &m, k == 1, why, sizeof why);
            if (bad && modes[0] && modes[1]) {
                char tmp[1300];
                snprintf(tmp, sizeof tmp, "%s%s", k ? "[strict] " : "[sloppy] ", why);
                snprintf(why, sizeof why, "%s", tmp);
            }
        }
        if (m.can_block_false) JS_SetCanBlock(g_rt, true);
        if (bad) fprintf(out, "FAIL %s: %s\n", line, why);
        else fprintf(out, "PASS %s\n", line);
        fflush(out);
        free(src);
        if (++n_since_gc >= 50) { JS_RunGC(g_rt); n_since_gc = 0; }
    }
    cyber_sampler_stop();
    return 0;
}
