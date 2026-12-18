/* Sampling profiler (CYBER_SAMPLE=<path>): a thread suspends the main thread
 * every CYBER_SAMPLE_US microseconds (default 1000), records its instruction
 * pointer and the return addresses the x64 unwind tables give, and writes
 * one line per sample ("rva rva ..." leaf first, relative to the image
 * base) to <path> at exit.  tools/sample_report.js symbolizes them.
 * CYBER_SAMPLE_MAX_MS=<n> stops sampling and writes the file after n ms,
 * for a process that hangs and never exits (CYBER_SAMPLE_LOAD=1 stops at
 * the page load's "page settled" mark).  CYBER_SAMPLE_CPU=1 keeps only
 * samples where the thread ran since the previous one (an on-CPU profile).
 * A frame in the JIT's code region is written as its offset in the region
 * with bit 62 set; the JIT writes <path>.jit, its map of that region.  A
 * frame in another module (system and C runtime DLLs) is written as its
 * address with bit 61 set, and named at exit through DbgHelp in a table of
 * "# ext <address> <module>!<symbol>+<offset>" lines (exported names only:
 * a function a DLL does not export shows as the export before it). */
#include "cyber_sampler.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>

#define SAMPLE_DEPTH 24

static HANDLE g_target;
static HANDLE g_thread;
static volatile LONG g_stop;
static uint64_t *g_samples;     /* SAMPLE_DEPTH + 1 words per sample: depth, rvas */
static size_t g_n, g_cap;
static uint64_t g_base, g_end;
static unsigned g_interval_us = 1000;
static bool g_cpu_only;          /* CYBER_SAMPLE_CPU: skip samples where the thread did not run */
static ULONG64 g_last_cycles;
static size_t g_skipped;
static char *g_path;
static unsigned g_max_ms;
static unsigned g_start_ms;   /* (CYBER_SAMPLE_START_MS: no samples before this long after the start) */
/* (CYBER_SAMPLE_FROM=<prefix>: no samples until a console message starting with it, cyber_sampler_mark) */
static volatile LONG g_from_wait;
/* CYBER_SAMPLE_JS=1: each sample's JS frames too (js_quickjs.c sets the
 * hook), written to <path>.js, one line per sample. */
int (*cyber_sampler_js_frames)(char *buf, int n);
#define SAMPLE_JS_LEN 2048
static char *g_js;
static bool g_js_on;
/* The JIT's code region (quickjs_jit.c), 0 until it has one. */
void jit_region_bounds(uintptr_t *base, size_t *size);
extern volatile LONG g_jit_os_busy;
#define SAMPLE_JIT_FLAG ((uint64_t)1 << 62)
#define SAMPLE_EXT_FLAG ((uint64_t)1 << 61)
static volatile LONG g_written;   /* the file is written once */
/* CYBER_SAMPLE_WORKERS=1: the threads that register (the job pool's
 * workers) are sampled at each tick as well, into the same samples. */
#define SAMPLE_MAX_EXTRA 64
static HANDLE g_extra[SAMPLE_MAX_EXTRA];
static ULONG64 g_extra_cycles[SAMPLE_MAX_EXTRA];
static volatile LONG g_nextra;
static bool g_workers_on;

/* The names of the frames outside the image, through DbgHelp (loaded
 * here, at exit, so the build needs no import library and sampling does no
 * symbol work).  Each address once. */
typedef BOOL (WINAPI *SymInitializeFn)(HANDLE, PCSTR, BOOL);
typedef DWORD (WINAPI *SymSetOptionsFn)(DWORD);
typedef BOOL (WINAPI *SymFromAddrFn)(HANDLE, DWORD64, PDWORD64, void *);
typedef struct {                /* SYMBOL_INFO */
    ULONG SizeOfStruct, TypeIndex;
    ULONG64 Reserved[2];
    ULONG Index, Size;
    ULONG64 ModBase;
    ULONG Flags;
    ULONG64 Value, Address;
    ULONG Register, Scope, Tag, NameLen, MaxNameLen;
    CHAR Name[1];
} SamplerSymbolInfo;

static int ext_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void write_ext_symbols(FILE *f) {
    size_t n = 0;
    for (size_t i = 0; i < g_n; i++) {
        const uint64_t *rec = g_samples + i * (SAMPLE_DEPTH + 1);
        for (uint64_t d = 0; d < rec[0]; d++) n += (rec[1 + d] & SAMPLE_EXT_FLAG) != 0;
    }
    if (!n) return;
    uint64_t *addrs = (uint64_t *)malloc(n * sizeof(uint64_t));
    if (!addrs) return;
    n = 0;
    for (size_t i = 0; i < g_n; i++) {
        const uint64_t *rec = g_samples + i * (SAMPLE_DEPTH + 1);
        for (uint64_t d = 0; d < rec[0]; d++)
            if (rec[1 + d] & SAMPLE_EXT_FLAG) addrs[n++] = rec[1 + d] & ~SAMPLE_EXT_FLAG;
    }
    qsort(addrs, n, sizeof(uint64_t), ext_cmp);
    HMODULE dbghelp = LoadLibraryA("dbghelp.dll");
    SymInitializeFn sym_init = dbghelp ? (SymInitializeFn)(void *)GetProcAddress(dbghelp, "SymInitialize") : NULL;
    SymSetOptionsFn sym_opts = dbghelp ? (SymSetOptionsFn)(void *)GetProcAddress(dbghelp, "SymSetOptions") : NULL;
    SymFromAddrFn sym_from = dbghelp ? (SymFromAddrFn)(void *)GetProcAddress(dbghelp, "SymFromAddr") : NULL;
    HANDLE proc = GetCurrentProcess();
    if (sym_opts) sym_opts(0x2 /* SYMOPT_UNDNAME */ | 0x4 /* SYMOPT_DEFERRED_LOADS */);
    bool syms = sym_init && sym_from && sym_init(proc, NULL, TRUE);
    union { SamplerSymbolInfo info; char buf[sizeof(SamplerSymbolInfo) + 256]; } u;
    for (size_t i = 0; i < n; i++) {
        if (i && addrs[i] == addrs[i - 1]) continue;
        char module[MAX_PATH] = "?";
        HMODULE m = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(uintptr_t)addrs[i], &m) && m) {
            char full[MAX_PATH];
            if (GetModuleFileNameA(m, full, sizeof(full))) {
                const char *b = strrchr(full, '\\');
                snprintf(module, sizeof(module), "%s", b ? b + 1 : full);
            }
        }
        DWORD64 disp = 0;
        memset(&u, 0, sizeof(u));
        u.info.SizeOfStruct = sizeof(SamplerSymbolInfo);
        u.info.MaxNameLen = 255;
        if (syms && sym_from(proc, addrs[i], &disp, &u.info))
            fprintf(f, "# ext %llx %s!%s+%llx\n", (unsigned long long)addrs[i], module, u.info.Name,
                    (unsigned long long)disp);
        else
            fprintf(f, "# ext %llx %s!?\n", (unsigned long long)addrs[i], module);
    }
    free(addrs);
}

static void write_samples(void) {
    if (InterlockedExchange(&g_written, 1)) return;
    FILE *f = fopen(g_path, "w");
    if (!f) return;
    fprintf(f, "# interval_us %u samples %zu%s\n", g_interval_us, g_n, g_cpu_only ? " on-cpu" : "");
    if (g_cpu_only) fprintf(stderr, "[sampler] %zu samples skipped (thread not running)\n", g_skipped);
    for (size_t i = 0; i < g_n; i++) {
        const uint64_t *rec = g_samples + i * (SAMPLE_DEPTH + 1);
        for (uint64_t d = 0; d < rec[0]; d++) fprintf(f, d ? " %llx" : "%llx", (unsigned long long)rec[1 + d]);
        fputc('\n', f);
    }
    write_ext_symbols(f);
    fclose(f);
    if (g_js_on && g_js) {
        char p2[MAX_PATH + 8];
        snprintf(p2, sizeof p2, "%s.js", g_path);
        FILE *j = fopen(p2, "w");
        if (j) {
            fprintf(j, "# base %llx\n", (unsigned long long)g_base);
            for (size_t i = 0; i < g_n; i++) fprintf(j, "%s\n", g_js + i * SAMPLE_JS_LEN);
            fclose(j);
        }
    }
    fprintf(stderr, "[sampler] %zu samples written to %s\n", g_n, g_path);
}

/* The return addresses of a suspended thread, image-relative (0 outside the
 * image), leaf first; returns how many. */
static int walk(const CONTEXT *c0, uint64_t *out, int max) {
    CONTEXT c = *c0;
    int d = 0;
    uintptr_t jit_base = 0;
    size_t jit_size = 0;
    jit_region_bounds(&jit_base, &jit_size);
    while (d < max && c.Rip) {
        if (c.Rip >= g_base && c.Rip < g_end) out[d++] = c.Rip - g_base;
        else if (c.Rip - jit_base < jit_size) out[d++] = SAMPLE_JIT_FLAG | (c.Rip - jit_base);
        else out[d++] = SAMPLE_EXT_FLAG | c.Rip;
        DWORD64 image = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &image, NULL);
        if (!fn) {
            /* A leaf function (no unwind data): the return address is at
             * [rsp].  Deeper, missing data means the walk is lost. */
            if (d > 1 || !c.Rsp) break;
            c.Rip = *(DWORD64 *)c.Rsp;
            c.Rsp += 8;
            continue;
        }
        void *handler = NULL;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fn, &c, &handler, &frame, NULL);
    }
    return d;
}

/* Room for the next sample.  Called while the target runs: allocating while
 * it is suspended could wait forever for a heap lock it holds. */
static bool reserve_sample(void) {
    if (g_n < g_cap) return true;
    size_t nc = g_cap ? g_cap * 2 : 65536;
    uint64_t *ns = (uint64_t *)realloc(g_samples, nc * (SAMPLE_DEPTH + 1) * sizeof(uint64_t));
    if (!ns) return false;
    if (g_js_on) {
        char *nj = (char *)realloc(g_js, nc * SAMPLE_JS_LEN);
        if (!nj) return false;
        g_js = nj;
    }
    g_samples = ns;
    g_cap = nc;
    return true;
}

static void record_in(const CONTEXT *c0, bool main_) {
    if (g_n == g_cap) return;
    uint64_t *rec = g_samples + g_n * (SAMPLE_DEPTH + 1);
    rec[0] = (uint64_t)walk(c0, rec + 1, SAMPLE_DEPTH);
    if (g_js_on && g_js) {
        char *jb = g_js + g_n * SAMPLE_JS_LEN;
        jb[0] = '\0';
        if (main_ && cyber_sampler_js_frames) cyber_sampler_js_frames(jb, SAMPLE_JS_LEN);
    }
    g_n++;
}
static void record(const CONTEXT *c0) { record_in(c0, true); }

/* (each registered worker that ran since the last tick: a sample of it) */
static void sample_extra(void) {
    LONG n = g_nextra;
    for (LONG i = 0; i < n; i++) {
        if (!reserve_sample()) return;
        HANDLE h = g_extra[i];
        if (!h || SuspendThread(h) == (DWORD)-1) continue;
        if (g_jit_os_busy) { ResumeThread(h); continue; }
        ULONG64 cycles = 0;
        bool ran = true;
        if (QueryThreadCycleTime(h, &cycles)) {
            ran = cycles - g_extra_cycles[i] > (ULONG64)g_interval_us * 30;
            g_extra_cycles[i] = cycles;
        }
        CONTEXT c;
        memset(&c, 0, sizeof(c));
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (ran && GetThreadContext(h, &c)) record_in(&c, false);
        ResumeThread(h);
    }
}

void cyber_sampler_register_thread(void) {
    if (!g_workers_on || !g_thread) return;
    LONG i = InterlockedIncrement(&g_nextra) - 1;
    if (i >= SAMPLE_MAX_EXTRA) { InterlockedDecrement(&g_nextra); return; }
    HANDLE h = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) h = NULL;
    g_extra[i] = h;
}

static DWORD WINAPI sampler_main(LPVOID arg) {
    (void)arg;
    timeBeginPeriod(1);
    LARGE_INTEGER freq, start, next, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&next);
    start = next;
    while (!g_stop) {
        if (g_max_ms && (next.QuadPart - start.QuadPart) * 1000 / freq.QuadPart >= g_max_ms) {
            write_samples();
            break;
        }
        next.QuadPart += freq.QuadPart * g_interval_us / 1000000;
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= next.QuadPart) break;
            LONGLONG left_us = (next.QuadPart - now.QuadPart) * 1000000 / freq.QuadPart;
            Sleep(left_us > 1500 ? (DWORD)(left_us / 1000) : 0);
        }
        if (g_start_ms && (next.QuadPart - start.QuadPart) * 1000 / freq.QuadPart < g_start_ms) continue;
        if (g_from_wait) continue;
        if (!reserve_sample()) break;
        if (SuspendThread(g_target) == (DWORD)-1) break;
        if (g_jit_os_busy) {
            /* Unwinding now could wait forever for a lock the stopped
             * thread holds: skip this sample. */
            ResumeThread(g_target);
            continue;
        }
        CONTEXT c;
        memset(&c, 0, sizeof(c));
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        /* CYBER_SAMPLE_CPU=1: only samples where the thread ran since the
         * last one (its cycle count moved), so waits and descheduled time
         * do not show up as time in whatever code was interrupted. */
        ULONG64 cycles = 0;
        bool ran = true;
        if (g_cpu_only && QueryThreadCycleTime(g_target, &cycles)) {
            /* Suspending the thread charges it a little kernel work: count
             * it as running when it used about a hundredth of the interval
             * (30 of the 3000 cycles per microsecond of a 3 GHz core). */
            ran = cycles - g_last_cycles > (ULONG64)g_interval_us * 30;
            g_last_cycles = cycles;
        }
        if (ran && GetThreadContext(g_target, &c)) record(&c);
        else if (!ran) g_skipped++;
        ResumeThread(g_target);
        if (g_workers_on) sample_extra();
    }
    timeEndPeriod(1);
    return 0;
}

void cyber_sampler_start(void) {
    const char *p = getenv("CYBER_SAMPLE");
    if (!p || !p[0] || g_thread) return;
    const char *cpu = getenv("CYBER_SAMPLE_CPU");
    g_cpu_only = cpu && cpu[0] && cpu[0] != '0';
    const char *us = getenv("CYBER_SAMPLE_US");
    if (us && atoi(us) > 0) g_interval_us = (unsigned)atoi(us);
    const char *max_ms = getenv("CYBER_SAMPLE_MAX_MS");
    if (max_ms && atoi(max_ms) > 0) g_max_ms = (unsigned)atoi(max_ms);
    const char *st_ms = getenv("CYBER_SAMPLE_START_MS");
    if (st_ms && atoi(st_ms) > 0) g_start_ms = (unsigned)atoi(st_ms);
    { const char *fr = getenv("CYBER_SAMPLE_FROM"); if (fr && fr[0]) g_from_wait = 1; }
    g_path = strdup(p);
    g_js_on = getenv("CYBER_SAMPLE_JS") != NULL;
    g_workers_on = getenv("CYBER_SAMPLE_WORKERS") != NULL;
    if (getenv("CYBER_SAMPLE_ALL") && g_path) {
        /* (every process of a run samples: each to its own file, <path>.<pid>) */
        char *q = (char *)malloc(strlen(p) + 16);
        if (q) { sprintf(q, "%s.%lu", p, (unsigned long)GetCurrentProcessId()); free(g_path); g_path = q; }
    }
    HMODULE mod = GetModuleHandleA(NULL);
    g_base = (uint64_t)(uintptr_t)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)mod + dos->e_lfanew);
    g_end = g_base + nt->OptionalHeader.SizeOfImage;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_target,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
        return;
    g_thread = CreateThread(NULL, 0, sampler_main, NULL, 0, NULL);
}

/* CYBER_SAMPLE_UNTIL=<prefix>: a console message starting with it ends the
 * sampling there (console_api.c), so a profile covers the work up to a point
 * the page marks. */
void cyber_sampler_mark(const char *msg) {
    static const char *until, *from;
    static int init;
    {
        static const char *cm;
        static int ci;
        if (!ci) { ci = 1; cm = getenv("CYBER_COUNTERS_MARK"); }
        if (cm && cm[0] && msg && !strncmp(msg, cm, strlen(cm))) {
            extern void cyber_counters_dump_mark(const char *msg);
            cyber_counters_dump_mark(msg);
        }
    }
#if CYBER_PGO_GEN
    /* (a profiling build: CYBER_PGO_DUMP_AT=<prefix>, its profile written at that console message -- a tab
     * process is ended, not exited, so its atexit write never comes) */
    {
        static const char *pd;
        static int pi;
        if (!pi) { pi = 1; pd = getenv("CYBER_PGO_DUMP_AT"); }
        if (pd && pd[0] && msg && !strncmp(msg, pd, strlen(pd))) {
            extern void __gcov_dump(void);
            extern void __gcov_reset(void);
            __gcov_dump();
            __gcov_reset();
            fprintf(stderr, "[pgo] profile written\n");
        }
    }
#endif
    if (!init) { init = 1; until = getenv("CYBER_SAMPLE_UNTIL"); from = getenv("CYBER_SAMPLE_FROM"); }
    if (from && from[0] && msg && !strncmp(msg, from, strlen(from)) && g_from_wait) {
        InterlockedExchange(&g_from_wait, 0);
        /* (when, on the load trace clock: samples are a tick apart from here, for windows cut by time) */
        extern double page_load_trace_clock(void);
        double c_ = page_load_trace_clock();
        if (c_ > 0.0) fprintf(stderr, "[load-trace] %.1f sampler from\n", c_);
    }
    {
        static const char *cf, *cu;
        static int ci, seen;
        if (!ci) { ci = 1; cf = getenv("CYBER_CALLPROF_FROM"); cu = getenv("CYBER_CALLPROF_UNTIL"); }
        extern void JS_CallProfMark(int until);
        if (cf && cf[0] && msg && !strncmp(msg, cf, strlen(cf))) { JS_CallProfMark(0); seen = 1; }
        else if (seen && cu && cu[0] && msg && !strncmp(msg, cu, strlen(cu))) { JS_CallProfMark(1); cu = NULL; }
    }
    /* (CYBER_LPH_FROM / CYBER_LPH_UNTIL=<prefix>: each layout pass timed between two console messages, the
     * layout bench's per-pass report at the second -- what layouts cost in a page's own window, without CSS_LOG) */
    {
        static const char *lf, *lu;
        static int li;
        if (!li) { li = 1; lf = getenv("CYBER_LPH_FROM"); lu = getenv("CYBER_LPH_UNTIL"); }
        extern void css_layout_bench_record(bool on);
        extern void css_layout_bench_report(const char *label);
        if (lf && lf[0] && msg && !strncmp(msg, lf, strlen(lf))) css_layout_bench_record(true);
        if (lu && lu[0] && msg && !strncmp(msg, lu, strlen(lu))) { css_layout_bench_record(false); css_layout_bench_report("window"); }
    }
    /* (an UNTIL mark before the FROM mark is ignored: the window is the first FROM..UNTIL) */
    if (!until || !until[0] || !g_thread || !msg || g_from_wait || strncmp(msg, until, strlen(until))) return;
    InterlockedExchange(&g_stop, 1);
    write_samples();
}

void cyber_sampler_stop(void) {
    if (!g_thread) return;
    InterlockedExchange(&g_stop, 1);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
    g_thread = NULL;
    /* Unless the time limit already wrote it. */
    write_samples();
}

/* Heap checker (CYBER_HEAPCHECK=1): a thread validates the process heaps
 * about every millisecond and, at the first damage it finds, prints the
 * main thread's stack (rvas, for addr2line) and stops.  It tells when the
 * heap was damaged, not who did it: the stack shows what the main thread
 * was doing just after. */
static HANDLE g_hc_target;

static DWORD WINAPI heapcheck_main(LPVOID arg) {
    (void)arg;
    timeBeginPeriod(1);
    for (;;) {
        HANDLE heaps[64];
        DWORD n = GetProcessHeaps(64, heaps);
        for (DWORD i = 0; i < n && i < 64; i++) {
            if (HeapValidate(heaps[i], 0, NULL)) continue;
            uint64_t rvas[SAMPLE_DEPTH];
            int d = 0;
            if (SuspendThread(g_hc_target) != (DWORD)-1) {
                CONTEXT c;
                memset(&c, 0, sizeof(c));
                c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                if (GetThreadContext(g_hc_target, &c)) d = walk(&c, rvas, SAMPLE_DEPTH);
                ResumeThread(g_hc_target);
            }
            /* Print only now: the main thread may have held the heap lock. */
            fprintf(stderr, "[heapcheck] heap %lu is damaged; main thread:", (unsigned long)i);
            for (int k = 0; k < d; k++) fprintf(stderr, " %llx", (unsigned long long)rvas[k]);
            fputc('\n', stderr);
            fflush(stderr);
            timeEndPeriod(1);
            return 0;
        }
        Sleep(1);
    }
}

/* Heap damage found by the heap manager itself (a bad or double free) is
 * raised as STATUS_HEAP_CORRUPTION before the process ends: print where. */
static LONG CALLBACK heapcheck_veh(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != 0xC0000374) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t rvas[SAMPLE_DEPTH];
    int d = walk(ep->ContextRecord, rvas, SAMPLE_DEPTH);
    char line[1024];
    int len = snprintf(line, sizeof(line), "[heapcheck] heap corruption raised at:");
    for (int k = 0; k < d && len < (int)sizeof(line) - 20; k++)
        len += snprintf(line + len, sizeof(line) - (size_t)len, " %llx", (unsigned long long)rvas[k]);
    line[len++] = '\n';
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)len, &w, NULL);
    return EXCEPTION_CONTINUE_SEARCH;
}

void cyber_heapcheck_start(void) {
    const char *p = getenv("CYBER_HEAPCHECK");
    if (!p || !p[0] || p[0] == '0' || g_hc_target) return;
    HMODULE mod = GetModuleHandleA(NULL);
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)mod + dos->e_lfanew);
    g_base = (uint64_t)(uintptr_t)mod;
    g_end = g_base + nt->OptionalHeader.SizeOfImage;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_hc_target,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
        return;
    AddVectoredExceptionHandler(1, heapcheck_veh);
    HANDLE t = CreateThread(NULL, 0, heapcheck_main, NULL, 0, NULL);
    if (t) CloseHandle(t);
    fprintf(stderr, "[heapcheck] validating the process heaps\n");
}

#else
void cyber_sampler_start(void) {}
void cyber_sampler_stop(void) {}
void cyber_sampler_mark(const char *msg) { (void)msg; }
void cyber_sampler_register_thread(void) {}
void cyber_heapcheck_start(void) {}
#endif

/* (a profiling build: CYBER_PGO_DUMP_LOAD=1, the profile written at each load event as well -- tab_main.c is built
 * outside the instrumented library, so the call is made from here) */
void cyber_pgo_dump_load(void)
{
    {   /* (CYBER_COUNTERS_MARK=@load: the counters printed at each load event) */
        const char *cm = getenv("CYBER_COUNTERS_MARK");
        extern void cyber_counters_dump_mark(const char *msg);
        if (cm && !strcmp(cm, "@load")) cyber_counters_dump_mark("@load");
    }
    if (getenv("QJS_SHAPE_NEW_LOG")) {
        extern uint32_t g_js_context;
        extern void JS_ShapeNewLogDump(uint32_t ctx);
        JS_ShapeNewLogDump(g_js_context);
    }
#if CYBER_PGO_GEN
    if (getenv("CYBER_PGO_DUMP_LOAD")) {
        extern void __gcov_dump(void);
        extern void __gcov_reset(void);
        __gcov_dump();
        __gcov_reset();
        fprintf(stderr, "[pgo] profile written at the load event\n");
    }
#endif
}
