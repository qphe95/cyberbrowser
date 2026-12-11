/* jsmt.c - several JS runtimes at once, one per thread (WORKER_THREADS_DESIGN.md).
 *
 *   cb_jsmt [threads] [rounds] [runtimes-per-thread]
 *
 * The main thread runs a workload once to get its expected results, then
 * runs it again while `threads` other threads each run it `rounds` times in
 * runtimes of their own (GC domains), each thread making
 * `runtimes-per-thread` runtimes one after another.  Every result must match
 * the main thread's.  Exit status 0 when all do. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <windows.h>
#include "quickjs.h"
#include "quickjs_gc_unified.h"

static const char *k_work =
    "function work(seed) {\n"
    "  let a = [], m = new Map(), s = '', sum = 0;\n"
    "  for (let i = 0; i < 20000; i++) {\n"
    "    const o = { i, s: 'x' + (i * seed % 997), arr: [i, i + 1] };\n"
    "    a.push(o);\n"
    "    if (i % 3 == 0) m.set('k' + i, o);\n"
    "    if (i % 100 == 0) s += o.s;\n"
    "  }\n"
    "  for (const o of a) sum = (sum + o.i * 7 + o.arr[1] + o.s.length) | 0;\n"
    "  for (const [k, v] of m) sum = (sum + k.length + v.i) | 0;\n"
    "  const j = JSON.parse(JSON.stringify(a.slice(0, 500)));\n"
    "  for (const o of j) sum = (sum + o.arr[0]) | 0;\n"
    "  const re = /x(\\d+)/g; let mm, n = 0;\n"
    "  while ((mm = re.exec(s)) && n < 1000) { sum = (sum + +mm[1]) | 0; n++; }\n"
    "  class P { constructor(v) { this.v = v; } get d() { return this.v * 2; } }\n"
    "  const ps = []; for (let i = 0; i < 5000; i++) ps.push(new P(i));\n"
    "  for (const p of ps) sum = (sum + p.d) | 0;\n"
    "  const fs = []; for (let i = 0; i < 3000; i++) fs.push(() => i * seed);\n"
    "  for (const f of fs) sum = (sum + f()) | 0;\n"
    "  const w = new WeakMap(); for (const p of ps.slice(0, 1000)) w.set(p, p.v);\n"
    "  for (const p of ps.slice(0, 1000)) sum = (sum + w.get(p)) | 0;\n"
    "  const ta = new Float64Array(4096); for (let i = 0; i < ta.length; i++) ta[i] = i / 3;\n"
    "  for (let i = 0; i < ta.length; i++) sum = (sum + (ta[i] * 3 | 0)) | 0;\n"
    "  sum = (sum + [5, 3, 9, 1].sort((x, y) => x - y).join('').length) | 0;\n"
    "  return (sum ^ s.length) | 0;\n"
    "}\n";

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    extern char __ImageBase;
    void *fr[48];
    USHORT n = RtlCaptureStackBackTrace(0, 48, fr, NULL);
    fprintf(stderr, "CRASH code %lx at rva 0x%llx addr %p thread %lu\n", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)((char *)ep->ExceptionRecord->ExceptionAddress - &__ImageBase),
            ep->ExceptionRecord->NumberParameters > 1 ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : NULL, GetCurrentThreadId());
    CONTEXT *c = ep->ContextRecord;
    uint64_t *sp = (uint64_t *)c->Rsp;
    fprintf(stderr, "stack words that are code:");
    for (int i = 0; i < 400; i++) { uint64_t w = sp[i]; if (w > (uint64_t)&__ImageBase && w < (uint64_t)&__ImageBase + 0x4000000) fprintf(stderr, " 0x%llx", (unsigned long long)(w - (uint64_t)&__ImageBase)); }
    fprintf(stderr, "\n");
    (void)fr; (void)n;
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

#define SEEDS 4
static int g_expected[SEEDS];
static int g_rounds = 20, g_rts = 2;
static volatile LONG g_bad, g_done;

static bool run_seed(JSContextHandle ctx, int seed, int *out) {
    char src[64];
    snprintf(src, sizeof src, "work(%d)", seed);
    GCValue r = JS_Eval(ctx, src, strlen(src), "<work>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        GCValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);
        fprintf(stderr, "exception: %s\n", s ? s : "?");
        return false;
    }
    int32_t v = 0;
    JS_ToInt32(ctx, &v, r);
    *out = v;
    return true;
}

static JSContextHandle make_ctx(JSRuntimeHandle rt) {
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
    GCValue r = JS_Eval(ctx, k_work, strlen(k_work), "<work.js>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) { const char *m = JS_ToCString(ctx, JS_GetException(ctx)); fprintf(stderr, "setup failed: %s\n", m ? m : "?"); exit(3); }
    return ctx;
}

static DWORD WINAPI thread_main(LPVOID arg) {
    int id = (int)(intptr_t)arg;
    for (int k = 0; k < g_rts; k++) {
        struct GCDomain *d = gc_domain_new();
        if (!d) { fprintf(stderr, "[t%d] no domain\n", id); InterlockedIncrement(&g_bad); return 1; }
        JS_SetWorkerThread();
        JSRuntimeHandle rt = JS_NewRuntime();
        JSContextHandle ctx = make_ctx(rt);
        for (int i = 0; i < g_rounds; i++) {
            int seed = (id + i) % SEEDS, v;
            if (!run_seed(ctx, seed + 1, &v) || v != g_expected[seed]) {
                fprintf(stderr, "[t%d rt%d round %d] seed %d: got %d want %d\n", id, k, i, seed + 1, v, g_expected[seed]);
                InterlockedIncrement(&g_bad);
            }
            gc_tick();
        }
        (void)ctx;   /* (contexts are freed by the collector) */
        JS_FreeRuntime(rt);
        gc_domain_free(d);
    }
    InterlockedIncrement(&g_done);
    return 0;
}

int main(int argc, char **argv) {
    int nthreads = argc > 1 ? atoi(argv[1]) : 4;
    if (argc > 2) g_rounds = atoi(argv[2]);
    if (argc > 3) g_rts = atoi(argv[3]);
    SetUnhandledExceptionFilter(crash_filter);
    if (!gc_init()) { fprintf(stderr, "gc_init failed\n"); return 2; }
    JSRuntimeHandle rt = JS_NewRuntime();
    JSContextHandle ctx = make_ctx(rt);
    DWORD t0 = GetTickCount();
    for (int s = 0; s < SEEDS; s++)
        if (!run_seed(ctx, s + 1, &g_expected[s])) return 3;
    DWORD t_one = GetTickCount() - t0;
    printf("expected:");
    for (int s = 0; s < SEEDS; s++) printf(" %d", g_expected[s]);
    printf("  (%lu ms for %d runs on one thread)\n", t_one, SEEDS);
    fflush(stdout);

    HANDLE *th = calloc(nthreads, sizeof(HANDLE));
    t0 = GetTickCount();
    for (int i = 0; i < nthreads; i++)
        th[i] = CreateThread(NULL, 64 << 20, thread_main, (LPVOID)(intptr_t)i, 0, NULL);
    /* the main thread keeps working meanwhile */
    int main_runs = 0;
    int min_main = argc > 4 ? atoi(argv[4]) : 0;
    if (getenv("JSMT_MAIN_IDLE")) while (g_done < nthreads) Sleep(5);
    while (g_done < nthreads || main_runs < min_main) {
        int seed = main_runs % SEEDS, v;
        if (!run_seed(ctx, seed + 1, &v) || v != g_expected[seed]) {
            fprintf(stderr, "[main run %d] seed %d: got %d want %d\n", main_runs, seed + 1, v, g_expected[seed]);
            InterlockedIncrement(&g_bad);
        }
        gc_tick();
        main_runs++;
        if (g_bad > 20) break;
    }
    WaitForMultipleObjects(nthreads, th, TRUE, 120000);
    DWORD t_all = GetTickCount() - t0;
    printf("%d threads x %d runtimes x %d rounds + %d main runs: %lu ms, %ld bad, domains alive %d\n",
           nthreads, g_rts, g_rounds, main_runs, t_all, (long)g_bad, gc_domains_alive());
    return g_bad ? 1 : 0;
}
