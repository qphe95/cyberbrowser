/* code_cache.c - the bytecode cache (code_cache.h). */
#include "code_cache.h"
#include "quickjs/js_struct_index.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char *output, int is224);

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
/* A source's SHA-256 by CNG, which uses the CPU's SHA instructions: a
 * script's key hashed its whole source in software, ~4.5 ms a MB (github.com:
 * ~14 ms of its modules', landing-pages' 2.5 MB more).  The same digest, so
 * the same keys.  mbedtls when CNG isn't there; CYBER_CC_SOFT_SHA=1 always. */
static int src_sha256(const unsigned char *in, size_t n, unsigned char out[32]) {
    static BCRYPT_ALG_HANDLE alg;
    static volatile LONG state;   /* 0 not tried, 1 opening, 2 open, 3 none */
    LONG s = state;
    if (s == 0 && InterlockedCompareExchange(&state, 1, 0) == 0) {
        const char *e = getenv("CYBER_CC_SOFT_SHA");
        bool ok = !(e && e[0] == '1') && BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0;
        InterlockedExchange(&state, ok ? 2 : 3);
    }
    while ((s = state) == 1) Sleep(0);
    if (s == 2 && n <= 0xFFFFFFFFu) {
        BCRYPT_HASH_HANDLE h = NULL;
        bool ok = BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0;
        ok = ok && BCryptHashData(h, (PUCHAR)in, (ULONG)n, 0) == 0;
        ok = ok && BCryptFinishHash(h, out, 32, 0) == 0;
        if (h) BCryptDestroyHash(h);
        if (ok) return 0;
    }
    return mbedtls_sha256(in, n, out, 0);
}
#else
static int src_sha256(const unsigned char *in, size_t n, unsigned char out[32]) { return mbedtls_sha256(in, n, out, 0); }
#endif

/* Scripts smaller than this parse about as fast as their entry reads. */
#define CC_MIN_SOURCE 4096
#define CC_MAX_SOURCE (32u << 20)
#define CC_MAX_PENDING 64

/* An entry: magic, the engine build (NUL-terminated), the source's SHA-256,
 * the bytecode's length, the bytecode. */
static const char k_magic[8] = "CBCODE2";   /* 2: functions' source shared with the script's */

static const CodeCacheStore *g_store;
static CodeCacheStats g_stats;

typedef struct Pending {
    char key[33];
    uint8_t sha[32];
    char *src;
    size_t len;
    char *url;          /* (a module's: its name; NULL a classic script) */
    bool wasm;          /* (a wasm module's factory: key and sha its bytes', the entry k_wfac_magic's) */
} Pending;
static Pending g_pending[CC_MAX_PENDING];
static int g_npending;

/* The keys the site's cache had at the process's start (the "index" entry, sorted 16-byte prefixes, read-only
 * after code_cache_set_store), and those this process saved or found since (the next index's).  A fetched script
 * whose key is there is not scanned or compiled ahead on the fetch worker: its bytecode will come from the cache.
 * (YouTube's watch page compiled ~34,000 function bodies ahead and dropped them on the cache hits: ~90 MB at the
 * load's peak, ~0.5 s of worker time.)  CYBER_CC_INDEX=0: every script compiled ahead, as before. */
#define CC_INDEX_MAX 4096
static uint8_t (*g_known)[16];
static size_t g_nknown;
static uint8_t (*g_seen)[16];
static size_t g_nseen, g_seen_cap;
static bool g_seen_dirty;

static int key16_cmp(const void *a, const void *b) { return memcmp(a, b, 16); }

static bool known_has(const uint8_t sha[32]) {
    return g_nknown && bsearch(sha, g_known, g_nknown, 16, key16_cmp) != NULL;
}

static void seen_add(const uint8_t sha[32]) {
    for (size_t i = 0; i < g_nseen; i++)
        if (!memcmp(g_seen[i], sha, 16)) return;
    if (g_nseen == g_seen_cap) {
        size_t cap = g_seen_cap ? g_seen_cap * 2 : 64;
        uint8_t (*n)[16] = (uint8_t (*)[16])realloc(g_seen, cap * 16);
        if (!n) return;
        g_seen = n;
        g_seen_cap = cap;
    }
    memcpy(g_seen[g_nseen++], sha, 16);
    if (!known_has(sha)) g_seen_dirty = true;
}

/* Fetch worker: is this fetched script's entry (a classic script's, or a module's from url) in the index? */
static int src_sha256(const unsigned char *in, size_t n, unsigned char out[32]);
static int cc_known(const char *url, const char *data, size_t len) {
    uint8_t sha[32];
    if (!g_nknown || len < CC_MIN_SOURCE || len > CC_MAX_SOURCE || src_sha256((const unsigned char *)data, len, sha) != 0) return 0;
    if (known_has(sha)) return 1;
    if (!url) return 0;
    size_t ul = strlen(url);
    unsigned char *m = ul <= 4000 ? (unsigned char *)malloc(ul + 40) : NULL;
    if (!m) return 0;
    memcpy(m, "module|", 7);
    memcpy(m + 7, sha, 32);
    memcpy(m + 39, url, ul);
    int r = mbedtls_sha256(m, ul + 39, sha, 0);
    free(m);
    return r == 0 && known_has(sha);
}

void code_cache_set_store(const CodeCacheStore *store) {
    g_store = store;
    const char *e = getenv("CYBER_CC_INDEX");
    if (!store || (e && e[0] == '0')) return;
    uint8_t *data = NULL;
    size_t len = 0;
    /* (the engine build, NUL-terminated, then the keys: another build's entries are all stale) */
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1;
    if (store->load("index", &data, &len) && len >= blen + 16 && (len - blen) % 16 == 0 && !memcmp(data, build, blen) &&
        (g_known = (uint8_t (*)[16])malloc(len - blen))) {
        memcpy(g_known, data + blen, len - blen);
        g_nknown = (len - blen) / 16;
        qsort(g_known, g_nknown, 16, key16_cmp);
    }
    free(data);
    js_struct_index_set_known(cc_known);
}

/* (with the store's: the index, the keys seen this time first, then the old ones, up to CC_INDEX_MAX) */
static void index_save(void) {
    if (!g_seen_dirty) return;
    size_t cap = CC_INDEX_MAX, n = 0;
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1;
    uint8_t *buf = (uint8_t *)malloc(blen + cap * 16);
    if (!buf) return;
    memcpy(buf, build, blen);
    uint8_t (*out)[16] = (uint8_t (*)[16])(buf + blen);
    for (size_t i = 0; i < g_nseen && n < cap; i++) memcpy(out[n++], g_seen[i], 16);
    for (size_t i = 0; i < g_nknown && n < cap; i++) {
        bool dup = false;
        for (size_t j = 0; j < g_nseen && !dup; j++) dup = !memcmp(g_known[i], g_seen[j], 16);
        if (!dup) memcpy(out[n++], g_known[i], 16);
    }
    g_store->save("index", buf, blen + n * 16);
    free(buf);
    g_seen_dirty = false;
}

void code_cache_stats(CodeCacheStats *out) {
    *out = g_stats;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static void key_of(const uint8_t sha[32], char key[33]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        key[2 * i] = hex[sha[i] >> 4];
        key[2 * i + 1] = hex[sha[i] & 15];
    }
    key[32] = 0;
}

static void note_url(const uint8_t sha[32], const char *key, const char *src, size_t len, const char *url);
static void note(const uint8_t sha[32], const char *key, const char *src, size_t len) {
    note_url(sha, key, src, len, NULL);
}
static void note_url(const uint8_t sha[32], const char *key, const char *src, size_t len, const char *url) {
    if (g_npending >= CC_MAX_PENDING) return;
    for (int i = 0; i < g_npending; i++)
        if (!memcmp(g_pending[i].sha, sha, 32)) return;
    char *copy = (char *)malloc(len + 1);
    if (!copy) return;
    memcpy(copy, src, len);
    copy[len] = 0;
    char *ucopy = url ? strdup(url) : NULL;
    if (url && !ucopy) { free(copy); return; }
    Pending *p = &g_pending[g_npending++];
    memcpy(p->sha, sha, 32);
    memcpy(p->key, key, 33);
    p->src = copy;
    p->len = len;
    p->url = ucopy;
    p->wasm = false;
}

/* ---- entries read ahead (any thread) ----
 * A script's entry loaded as soon as its fetch is in (dom_fetch.c's worker: the source hashed before the response is
 * handed out, the entry read from the store after), so the read is done by the time the script runs.  Google Docs'
 * load spent ~100 ms of its main thread in the store's reads, its later scripts arriving while the first ran.
 * Classic scripts only (a module's key has its URL).  CYBER_CC_WARM=0: off. */
#define WARM_MAX 64
typedef struct Warm { uint8_t sha[32]; int state; uint8_t *data; size_t len; uint64_t serial; } Warm;   /* state: 0 free, 1 loading, 2 found, 3 none */
static Warm g_warm[WARM_MAX];
static uint64_t g_warm_serial;
static CRITICAL_SECTION g_warm_cs;
static CONDITION_VARIABLE g_warm_cv;
static INIT_ONCE g_warm_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK warm_init(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_warm_cs);
    InitializeConditionVariable(&g_warm_cv);
    return TRUE;
}
static bool warm_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_CC_WARM"); on = !(e && e[0] == '0'); }
    return on;
}
int code_cache_warm_begin(const char *src, size_t len) {
    const CodeCacheStore *st = g_store;
    if (!st || !warm_on() || !src || len < CC_MIN_SOURCE || len > CC_MAX_SOURCE) return -1;
    uint8_t sha[32];
    if (src_sha256((const unsigned char *)src, len, sha) != 0) return -1;
    InitOnceExecuteOnce(&g_warm_once, warm_init, NULL, NULL);
    EnterCriticalSection(&g_warm_cs);
    int slot = -1;
    for (int i = 0; i < WARM_MAX; i++) if (g_warm[i].state && !memcmp(g_warm[i].sha, sha, 32)) { LeaveCriticalSection(&g_warm_cs); return -1; }
    for (int i = 0; i < WARM_MAX && slot < 0; i++) if (!g_warm[i].state) slot = i;
    if (slot < 0) {   /* (full: the oldest one read and not taken goes) */
        for (int i = 0; i < WARM_MAX; i++)
            if (g_warm[i].state >= 2 && (slot < 0 || g_warm[i].serial < g_warm[slot].serial)) slot = i;
        if (slot >= 0) { free(g_warm[slot].data); g_warm[slot].data = NULL; }
    }
    if (slot >= 0) {
        memcpy(g_warm[slot].sha, sha, 32);
        g_warm[slot].state = 1;
        g_warm[slot].len = 0;
        g_warm[slot].serial = ++g_warm_serial;
    }
    LeaveCriticalSection(&g_warm_cs);
    return slot;
}
void code_cache_warm_finish(int slot) {
    if (slot < 0 || slot >= WARM_MAX) return;
    const CodeCacheStore *st = g_store;
    char key[33];
    EnterCriticalSection(&g_warm_cs);
    key_of(g_warm[slot].sha, key);
    LeaveCriticalSection(&g_warm_cs);
    uint8_t *data = NULL;
    size_t dlen = 0;
    bool found = st && st->load(key, &data, &dlen);
    EnterCriticalSection(&g_warm_cs);
    g_warm[slot].data = found ? data : NULL;
    g_warm[slot].len = found ? dlen : 0;
    g_warm[slot].state = found ? 2 : 3;
    WakeAllConditionVariable(&g_warm_cv);
    LeaveCriticalSection(&g_warm_cs);
    {
        extern double page_load_trace_clock(void);
        double t_ = page_load_trace_clock();
        if (t_ > 0.0) fprintf(stderr, "[load-trace] %.1f code cache entry ready: %zu KB%s\n", t_, dlen >> 10, found ? "" : " (none)");
    }
    if (!found) free(data);
}
/* ---- inline scripts read ahead ----
 * The document's bytes scanned as they arrive (page_engine.c's early fetch thread): each complete inline classic
 * <script> long enough to be cached copied out (newlines as the HTML parser leaves them) and its entry read on a
 * thread of its own, as a fetched script's is.  Docs' second load spent ~77 ms of its main thread before
 * DOMContentLoaded in the store's round trips for its inline scripts, 3.5-19 ms each.  A copy whose text differs
 * from the parser's only misses (the entry is matched by its source's hash).  CYBER_CC_WARM_INLINE=0: off. */
typedef struct IwJob { char *src; size_t len; struct IwJob *next; } IwJob;
static CRITICAL_SECTION g_iw_cs;
static CONDITION_VARIABLE g_iw_cv;
static INIT_ONCE g_iw_once = INIT_ONCE_STATIC_INIT;
static IwJob *g_iw_head, *g_iw_tail;
static bool g_iw_thread;
static size_t g_iw_pos;                    /* (the document's bytes scanned so far: the fetch thread's) */
static BOOL CALLBACK iw_init(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_iw_cs);
    InitializeConditionVariable(&g_iw_cv);
    return TRUE;
}
static DWORD WINAPI iw_thread(void *arg) {
    (void)arg;
    for (;;) {
        EnterCriticalSection(&g_iw_cs);
        while (!g_iw_head) SleepConditionVariableCS(&g_iw_cv, &g_iw_cs, INFINITE);
        IwJob *j = g_iw_head;
        g_iw_head = j->next;
        if (!g_iw_head) g_iw_tail = NULL;
        LeaveCriticalSection(&g_iw_cs);
        int slot = code_cache_warm_begin(j->src, j->len);
        free(j->src);
        free(j);
        code_cache_warm_finish(slot);
    }
    return 0;
}
static bool iw_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_CC_WARM_INLINE"); on = !(e && e[0] == 0x30); }
    return on && warm_on();
}
void code_cache_inline_warm_reset(void) { g_iw_pos = 0; }
static const char *iw_find_ci(const char *p, const char *end, const char *pat, size_t pl) {
    for (; p + pl <= end; p++) {
        const char *q = (const char *)memchr(p, pat[0], (size_t)(end - p));
        if (!q || q + pl > end) return NULL;
        size_t i = 1;
        while (i < pl && (q[i] | 0x20) == pat[i]) i++;
        if (i == pl) return q;
        p = q;
    }
    return NULL;
}
/* (whether a <script> tag's attributes, [a, b), name an inline classic script: no src, no type but a JS one) */
static bool iw_classic_inline(const char *a, const char *b) {
    char t[512];
    size_t n = (size_t)(b - a) < sizeof t - 1 ? (size_t)(b - a) : sizeof t - 1;
    for (size_t i = 0; i < n; i++) t[i] = (char)(a[i] >= 0x41 && a[i] <= 0x5a ? a[i] + 32 : a[i]);
    t[n] = 0;
    for (const char *q = t; (q = strstr(q, "src")); q += 3) {
        bool start = q == t || q[-1] == 0x20 || q[-1] == 0x09 || q[-1] == 0x0a || q[-1] == 0x0d || q[-1] == 0x2f;
        const char *r = q + 3;
        while (*r == 0x20 || *r == 0x09 || *r == 0x0a || *r == 0x0d) r++;
        if (start && (*r == 0x3d || *r == 0 || *r == 0x20 || *r == 0x3e)) return false;
    }
    const char *ty = strstr(t, "type");
    if (ty) {
        const char *r = ty + 4;
        while (*r == 0x20 || *r == 0x09) r++;
        if (*r == 0x3d) {
            r++;
            while (*r == 0x20 || *r == 0x09 || *r == 0x22 || *r == 0x27) r++;
            if (*r && *r != 0x22 && *r != 0x27 && *r != 0x20 && *r != 0x3e && !strstr(r, "javascript") && !strstr(r, "ecmascript")) return false;
            if (strstr(r, "module")) return false;
        }
    }
    return true;
}
/* The document's bytes so far, [0, n) (the fetch thread, as each piece arrives): its new complete inline scripts
 * read ahead. */
void code_cache_inline_warm_feed(const char *buf, size_t n) {
    if (!g_store || !iw_on() || !buf) return;
    const char *end = buf + n;
    for (;;) {
        if (g_iw_pos >= n) return;
        const char *s = iw_find_ci(buf + g_iw_pos, end, "<script", 7);
        if (!s) { g_iw_pos = n > 8 ? n - 8 : 0; return; }
        if (s + 7 >= end) { g_iw_pos = (size_t)(s - buf); return; }
        char c = s[7];
        if (!(c == 0x20 || c == 0x09 || c == 0x0a || c == 0x0d || c == 0x3e || c == 0x2f)) { g_iw_pos = (size_t)(s - buf) + 7; continue; }
        const char *gt = (const char *)memchr(s + 7, 0x3e, (size_t)(end - s - 7));
        if (!gt) { g_iw_pos = (size_t)(s - buf); return; }
        const char *close = iw_find_ci(gt + 1, end, "</script", 8);
        if (!close) { g_iw_pos = (size_t)(s - buf); return; }
        g_iw_pos = (size_t)(close - buf) + 8;
        size_t len = (size_t)(close - gt - 1);
        if (len < CC_MIN_SOURCE || len > CC_MAX_SOURCE || !iw_classic_inline(s + 7, gt)) continue;
        char *src = (char *)malloc(len + 1);
        IwJob *j = (IwJob *)malloc(sizeof *j);
        if (!src || !j) { free(src); free(j); return; }
        size_t k = 0;
        for (const char *q = gt + 1; q < close; q++) {
            if (*q == 0x0d) { src[k++] = 0x0a; if (q + 1 < close && q[1] == 0x0a) q++; }
            else src[k++] = *q;
        }
        if (k < CC_MIN_SOURCE) { free(src); free(j); continue; }
        j->src = src;
        j->len = k;
        j->next = NULL;
        InitOnceExecuteOnce(&g_iw_once, iw_init, NULL, NULL);
        EnterCriticalSection(&g_iw_cs);
        if (g_iw_tail) g_iw_tail->next = j; else g_iw_head = j;
        g_iw_tail = j;
        if (!g_iw_thread) {
            HANDLE th = CreateThread(NULL, 64 * 1024, iw_thread, NULL, 0, NULL);
            if (th) { CloseHandle(th); g_iw_thread = true; }
        }
        WakeConditionVariable(&g_iw_cv);
        LeaveCriticalSection(&g_iw_cs);
    }
}

/* (an entry read ahead for sha: 1 found (*data taken), 0 none in the store, -1 not read ahead) */
static int warm_take(const uint8_t sha[32], uint8_t **data, size_t *len) {
    if (!warm_on()) return -1;
    InitOnceExecuteOnce(&g_warm_once, warm_init, NULL, NULL);
    EnterCriticalSection(&g_warm_cs);
    int r = -1;
    for (int i = 0; i < WARM_MAX; i++) {
        if (!g_warm[i].state || memcmp(g_warm[i].sha, sha, 32)) continue;
        while (g_warm[i].state == 1) SleepConditionVariableCS(&g_warm_cv, &g_warm_cs, INFINITE);
        if (g_warm[i].state == 2) { *data = g_warm[i].data; *len = g_warm[i].len; r = 1; }
        else r = 0;
        g_warm[i].data = NULL;
        g_warm[i].state = 0;
        break;
    }
    LeaveCriticalSection(&g_warm_cs);
    return r;
}

static GCValue lookup_as(JSContextHandle ctx, const char *src, size_t len, const char *url);
GCValue code_cache_lookup(JSContextHandle ctx, const char *src, size_t len) {
    return lookup_as(ctx, src, len, NULL);
}
/* (CYBER_CODE_CACHE_MODULES=0: modules compiled each load, as before) */
GCValue code_cache_lookup_module(JSContextHandle ctx, const char *src, size_t len, const char *url) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_CODE_CACHE_MODULES"); on = !(e && e[0] == '0'); }
    if (!on || !url || strlen(url) > 4000) return JS_UNDEFINED;
    return lookup_as(ctx, src, len, url);
}
static GCValue lookup_as(JSContextHandle ctx, const char *src, size_t len, const char *url) {
    if (!g_store || len < CC_MIN_SOURCE || len > CC_MAX_SOURCE) return JS_UNDEFINED;
    double t0 = now_ms();
    uint8_t sha[32];
    if (src_sha256((const unsigned char *)src, len, sha) != 0) return JS_UNDEFINED;
    if (url) {
        /* (a module's entry: its URL with its source's hash, the URL being its name in the bytecode) */
        size_t ul = strlen(url);
        unsigned char *m = (unsigned char *)malloc(ul + 40);
        if (!m) return JS_UNDEFINED;
        memcpy(m, "module|", 7);
        memcpy(m + 7, sha, 32);
        memcpy(m + 39, url, ul);
        int r = mbedtls_sha256(m, ul + 39, sha, 0);
        free(m);
        if (r != 0) return JS_UNDEFINED;
    }
    char key[33];
    key_of(sha, key);
    {   /* (CYBER_CC_DUMP=dir: each script's source saved as dir/<length>_<key>.js, to map a JS profile's
         *  "<cached>@offset" frames to code) */
        static const char *dd = (const char *)1;
        if (dd == (const char *)1) dd = getenv("CYBER_CC_DUMP");
        if (dd) {
            char pth[1024];
            snprintf(pth, sizeof pth, "%s/%zu_%s.js", dd, len, key);
            FILE *df = fopen(pth, "wb");
            if (df) { fwrite(src, 1, len, df); fclose(df); }
        }
    }
    double t1 = now_ms();
    g_stats.hash_ms += t1 - t0;
    uint8_t *data = NULL;
    size_t dlen = 0;
    int warm = url ? -1 : warm_take(sha, &data, &dlen);
    if (warm == 0 || (warm < 0 && !g_store->load(key, &data, &dlen))) {
        g_stats.misses++;
        if (getenv("CYBER_CODE_CACHE_LOG")) fprintf(stderr, "[code-cache] miss %s %zu KB %.120s\n", url ? "module" : "script", len >> 10, url ? url : "");
        note_url(sha, key, src, len, url);
        return JS_UNDEFINED;
    }
    double t_loaded = now_ms();
    /* Checked before a byte of bytecode is read: this build, this source. */
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1, head = sizeof(k_magic) + blen + 32 + 4;
    GCValue fn = JS_UNDEFINED;
    uint32_t bclen = 0;
    if (dlen >= head) memcpy(&bclen, data + head - 4, 4);
    if (dlen >= head && !memcmp(data, k_magic, sizeof(k_magic)) && !memcmp(data + sizeof(k_magic), build, blen) &&
        !memcmp(data + sizeof(k_magic) + blen, sha, 32) && bclen == dlen - head) {
        fn = JS_ReadObjectWithSource(ctx, data + head, bclen, JS_READ_OBJ_BYTECODE, src, len);
        if (JS_IsException(fn)) {
            JS_GetException(ctx);
            fn = JS_UNDEFINED;
        }
        /* (a module where a script was asked for, or the other way: not this entry) */
        if (!JS_IsUndefined(fn) && (JS_VALUE_GET_TAG(fn) == JS_TAG_MODULE) != (url != NULL)) {
            if (JS_VALUE_GET_TAG(fn) == JS_TAG_MODULE) JS_DropModule(ctx, fn);
            fn = JS_UNDEFINED;
        }
    }
    free(data);
    {
        static int lg = -1;
        if (lg < 0) lg = getenv("CYBER_CODE_CACHE_LOG") != NULL;
        if (lg) fprintf(stderr, "[code-cache] %s %zu KB src %zu KB: load %.2f ms, read %.2f ms, hash %.2f ms\n", url ? "module" : "script",
                        dlen >> 10, len >> 10, t_loaded - t1, now_ms() - t_loaded, t1 - t0);
    }
    g_stats.read_ms += now_ms() - t1;
    if (JS_IsUndefined(fn)) {
        g_stats.rejected++;
        note_url(sha, key, src, len, url);      /* (written anew: a stale or foreign entry) */
    } else {
        g_stats.hits++;
        seen_add(sha);
        JS_DiscardScriptStencil(src, len);   /* (compiled ahead from its fetch: not needed now) */
    }
    return fn;
}

/* ---- blobs: magic, the engine build (NUL-terminated), the key's SHA-256, the value's length, the value ---- */
static const char k_blob_magic[8] = "CBBLOB1";

static bool blob_sha(const char *tag, const void *data, size_t n, uint8_t sha[32]) {
    uint8_t d[32];
    if (src_sha256((const unsigned char *)data, n, d) != 0) return false;
    size_t tl = strlen(tag);
    unsigned char *m = (unsigned char *)malloc(tl + 38);
    if (!m) return false;
    memcpy(m, "blob|", 5);
    memcpy(m + 5, tag, tl);
    m[5 + tl] = '|';
    memcpy(m + 6 + tl, d, 32);
    int r = mbedtls_sha256(m, tl + 38, sha, 0);
    free(m);
    return r == 0;
}

bool code_cache_blob_get(const char *tag, const void *data, size_t n, uint8_t **out, size_t *out_len) {
    if (!g_store || !tag || !data) return false;
    uint8_t sha[32];
    if (!blob_sha(tag, data, n, sha)) return false;
    char key[33];
    key_of(sha, key);
    uint8_t *e = NULL;
    size_t el = 0;
    if (!g_store->load(key, &e, &el)) return false;
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1, head = sizeof(k_blob_magic) + blen + 32 + 4;
    uint32_t vl = 0;
    if (el >= head) memcpy(&vl, e + head - 4, 4);
    bool ok = el >= head && !memcmp(e, k_blob_magic, sizeof(k_blob_magic)) && !memcmp(e + sizeof(k_blob_magic), build, blen) &&
              !memcmp(e + sizeof(k_blob_magic) + blen, sha, 32) && vl == el - head;
    if (!ok) { free(e); return false; }
    memmove(e, e + head, vl);
    *out = e;
    *out_len = vl;
    return true;
}

void code_cache_blob_put(const char *tag, const void *data, size_t n, const void *val, size_t val_len) {
    if (!g_store || !tag || !data || !val || val_len > 0xffffffffu) return;
    uint8_t sha[32];
    if (!blob_sha(tag, data, n, sha)) return;
    char key[33];
    key_of(sha, key);
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1, head = sizeof(k_blob_magic) + blen + 32 + 4;
    uint8_t *e = (uint8_t *)malloc(head + val_len);
    if (!e) return;
    uint32_t vl = (uint32_t)val_len;
    memcpy(e, k_blob_magic, sizeof(k_blob_magic));
    memcpy(e + sizeof(k_blob_magic), build, blen);
    memcpy(e + sizeof(k_blob_magic) + blen, sha, 32);
    memcpy(e + head - 4, &vl, 4);
    memcpy(e + head, val, val_len);
    g_store->save(key, e, head + val_len);
    free(e);
}

/* ---- a wasm module's instance factory, by its bytes: magic, the engine build (NUL-terminated), the key's SHA-256,
 * the source's length and the bytecode's (u32 each), the source, the bytecode.  Gemini's three modules read their
 * functions' text as JSON (~12 MB), joined it into the factory's source, hashed it and read its bytecode: ~150 ms of
 * its load, ~55 of it here ---- */
static const char k_wfac_magic[8] = "CBWFAC1";

GCValue code_cache_lookup_wasm(JSContextHandle ctx, const void *bytes, size_t n) {
    if (!g_store || !bytes) return JS_UNDEFINED;
    double t0 = now_ms();
    uint8_t sha[32];
    if (!blob_sha("wasm-factory", bytes, n, sha)) return JS_UNDEFINED;
    char key[33];
    key_of(sha, key);
    double t1 = now_ms();
    g_stats.hash_ms += t1 - t0;
    uint8_t *e = NULL;
    size_t el = 0;
    if (!g_store->load(key, &e, &el)) { g_stats.misses++; return JS_UNDEFINED; }
    double t_loaded = now_ms();
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1, head = sizeof(k_wfac_magic) + blen + 32 + 8;
    uint32_t sl = 0, bl = 0;
    if (el >= head) { memcpy(&sl, e + head - 8, 4); memcpy(&bl, e + head - 4, 4); }
    GCValue fn = JS_UNDEFINED;
    if (el >= head && !memcmp(e, k_wfac_magic, sizeof(k_wfac_magic)) && !memcmp(e + sizeof(k_wfac_magic), build, blen) &&
        !memcmp(e + sizeof(k_wfac_magic) + blen, sha, 32) && (uint64_t)sl + bl == el - head) {
        fn = JS_ReadObjectWithSource(ctx, e + head + sl, bl, JS_READ_OBJ_BYTECODE, (const char *)e + head, sl);
        if (JS_IsException(fn)) { JS_GetException(ctx); fn = JS_UNDEFINED; }
        if (JS_VALUE_GET_TAG(fn) == JS_TAG_MODULE) { JS_DropModule(ctx, fn); fn = JS_UNDEFINED; }
    }
    free(e);
    {
        static int lg = -1;
        if (lg < 0) lg = getenv("CYBER_CODE_CACHE_LOG") != NULL;
        if (lg) fprintf(stderr, "[code-cache] wasm factory %zu KB src %u KB: load %.2f ms, read %.2f ms, hash %.2f ms\n",
                        el >> 10, sl >> 10, t_loaded - t1, now_ms() - t_loaded, t1 - t0);
    }
    g_stats.read_ms += now_ms() - t1;
    if (JS_IsUndefined(fn)) g_stats.rejected++;
    else g_stats.hits++;
    return fn;
}

void code_cache_note_wasm(const void *bytes, size_t n, const char *src, size_t len) {
    if (!g_store || !bytes || !src || len > CC_MAX_SOURCE) return;
    uint8_t sha[32];
    if (!blob_sha("wasm-factory", bytes, n, sha)) return;
    char key[33];
    key_of(sha, key);
    int was = g_npending;
    note_url(sha, key, src, len, NULL);
    if (g_npending > was) g_pending[g_npending - 1].wasm = true;
}

/* (a built-in script's key: its name, length and FNV-1a hash, through SHA-256 for the entry's 32 bytes) */
static void builtin_sha(const char *src, size_t len, const char *name, uint8_t sha[32]) {
    uint64_t h = 1469598103934665603ull;
    const uint64_t *w = (const uint64_t *)(const void *)src;
    size_t nw = len / 8;
    for (size_t i = 0; i < nw; i++) { uint64_t v; memcpy(&v, w + i, 8); h = (h ^ v) * 1099511628211ull; }
    for (size_t i = nw * 8; i < len; i++) h = (h ^ (uint8_t)src[i]) * 1099511628211ull;
    char m[300];
    int n = snprintf(m, sizeof(m), "builtin|%s|%zu|%016llx", name ? name : "", len, (unsigned long long)h);
    mbedtls_sha256((const unsigned char *)m, (size_t)(n > 0 ? n : 0), sha, 0);
}

/* The built-in scripts' bytecode is one entry, the pack (one read at a
 * process's start, not one each): magic, the engine build, a count, then
 * each script's key (builtin_sha) and bytecode (a u32 length and bytes).
 * Written again when this process compiled one it didn't have, with just
 * the ones it ran (another build's scripts don't pile up). */
static const char k_pack_magic[8] = "CBPACK1";
typedef struct PackItem { uint8_t sha[32]; uint8_t *bc; uint32_t len; bool used; } PackItem;
static PackItem *g_pack;
static int g_pack_n, g_pack_cap;
static bool g_pack_loaded, g_pack_dirty;
static uint8_t *g_pack_data;            /* (the entry as read: items point into it) */

static void pack_key(char key[33]) {
    char m[200];
    int n = snprintf(m, sizeof(m), "builtin-pack|%s", JS_GetBuildId());
    uint8_t sha[32];
    mbedtls_sha256((const unsigned char *)m, (size_t)(n > 0 ? n : 0), sha, 0);
    key_of(sha, key);
}

static PackItem *pack_add(const uint8_t sha[32], uint8_t *bc, uint32_t len) {
    if (g_pack_n == g_pack_cap) {
        int cap = g_pack_cap ? g_pack_cap * 2 : 64;
        PackItem *p = (PackItem *)realloc(g_pack, (size_t)cap * sizeof(PackItem));
        if (!p) return NULL;
        g_pack = p;
        g_pack_cap = cap;
    }
    PackItem *it = &g_pack[g_pack_n++];
    memcpy(it->sha, sha, 32);
    it->bc = bc;
    it->len = len;
    it->used = false;
    return it;
}

static void pack_load(void) {
    if (g_pack_loaded || !g_store) return;
    g_pack_loaded = true;
    char key[33];
    pack_key(key);
    uint8_t *d = NULL;
    size_t dl = 0;
    if (!g_store->load(key, &d, &dl)) return;
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1, at = sizeof(k_pack_magic) + blen + 4;
    uint32_t count = 0;
    if (dl < at || memcmp(d, k_pack_magic, sizeof(k_pack_magic)) || memcmp(d + sizeof(k_pack_magic), build, blen)) { free(d); return; }
    memcpy(&count, d + at - 4, 4);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t len;
        if (dl - at < 36) break;
        memcpy(&len, d + at + 32, 4);
        if (dl - at - 36 < len) break;
        if (!pack_add(d + at, d + at + 36, len)) break;
        at += 36 + (size_t)len;
    }
    g_pack_data = d;
}

GCValue code_cache_lookup_builtin(JSContextHandle ctx, const char *src, size_t len, const char *name,
                                  uint8_t **bc_out, size_t *bc_len) {
    if (bc_out) *bc_out = NULL;
    if (bc_len) *bc_len = 0;
    if (!g_store || len > CC_MAX_SOURCE) return JS_UNDEFINED;
    double t0 = now_ms();
    pack_load();
    uint8_t sha[32];
    builtin_sha(src, len, name, sha);
    double t1 = now_ms();
    g_stats.hash_ms += t1 - t0;
    PackItem *it = NULL;
    for (int i = 0; i < g_pack_n && !it; i++)
        if (!memcmp(g_pack[i].sha, sha, 32)) it = &g_pack[i];
    if (!it) { g_stats.misses++; return JS_UNDEFINED; }
    GCValue fn = JS_ReadObjectWithSource(ctx, it->bc, it->len, JS_READ_OBJ_BYTECODE, src, len);
    if (JS_IsException(fn)) { JS_GetException(ctx); fn = JS_UNDEFINED; }
    g_stats.read_ms += now_ms() - t1;
    if (JS_IsUndefined(fn)) { g_stats.rejected++; return fn; }
    it->used = true;
    g_stats.hits++;
    if (bc_out && (*bc_out = (uint8_t *)malloc(it->len ? it->len : 1))) { memcpy(*bc_out, it->bc, it->len); *bc_len = it->len; }
    return fn;
}

void code_cache_note_builtin(const char *src, size_t len, const char *name, const uint8_t *bc, size_t bclen) {
    if (!g_store || !bc || len > CC_MAX_SOURCE || bclen > 0xffffffffu) return;
    pack_load();
    uint8_t sha[32];
    builtin_sha(src, len, name, sha);
    for (int i = 0; i < g_pack_n; i++)
        if (!memcmp(g_pack[i].sha, sha, 32)) { g_pack[i].used = true; return; }
    uint8_t *copy = (uint8_t *)malloc(bclen ? bclen : 1);
    if (!copy) return;
    memcpy(copy, bc, bclen);
    PackItem *it = pack_add(sha, copy, (uint32_t)bclen);
    if (!it) { free(copy); return; }
    it->used = true;
    g_pack_dirty = true;
}

/* (the pack written, with the scripts this process ran) */
static void pack_save(void) {
    g_pack_dirty = false;
    const char *build = JS_GetBuildId();
    size_t blen = strlen(build) + 1, total = sizeof(k_pack_magic) + blen + 4;
    uint32_t count = 0;
    for (int i = 0; i < g_pack_n; i++) if (g_pack[i].used) { total += 36 + g_pack[i].len; count++; }
    uint8_t *e = (uint8_t *)malloc(total), *p = e;
    if (!e) return;
    memcpy(p, k_pack_magic, sizeof(k_pack_magic)); p += sizeof(k_pack_magic);
    memcpy(p, build, blen); p += blen;
    memcpy(p, &count, 4); p += 4;
    for (int i = 0; i < g_pack_n; i++) {
        if (!g_pack[i].used) continue;
        memcpy(p, g_pack[i].sha, 32);
        memcpy(p + 32, &g_pack[i].len, 4);
        memcpy(p + 36, g_pack[i].bc, g_pack[i].len);
        p += 36 + g_pack[i].len;
    }
    char key[33];
    pack_key(key);
    g_store->save(key, e, total);
    g_stats.saved++;
    free(e);
}

bool code_cache_flush(JSContextHandle ctx, int max) {
    if (g_store && g_pack_dirty && max-- > 0) pack_save();
    while (g_store && g_npending > 0 && max-- > 0) {
        Pending p = g_pending[--g_npending];
        /* (a module: compiled under its URL, its name in the bytecode, then
         *  out of the module map, where the page's own is; its imports not
         *  resolved: resolving loads them, in this realm (the page's) -- a
         *  frame's, by the page's import map, fetched as URLs that 404) */
        /* (CYBER_CODE_CACHE_NAMED=1, for profiles: a classic script's functions named by its length, "<cached:N>",
         *  so samples tell the scripts apart) */
        static int named_ = -1;
        if (named_ < 0) { const char *e_ = getenv("CYBER_CODE_CACHE_NAMED"); named_ = e_ && e_[0] == '1'; }
        char nm_[32];
        snprintf(nm_, sizeof nm_, "<cached:%zu>", (size_t)p.len);
        GCValue fn = JS_Eval(ctx, p.src, p.len, p.url ? p.url : named_ ? nm_ : "<cached>",
                             (p.url ? JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_NO_RESOLVE : JS_EVAL_TYPE_GLOBAL) |
                             JS_EVAL_FLAG_COMPILE_ONLY | JS_EVAL_FLAG_NO_LAZY);
        free(p.url);
        if (JS_IsException(fn)) {
            JS_GetException(ctx);
            free(p.src);
            continue;
        }
        size_t bclen = 0;
        uint8_t *bc = JS_WriteObject(ctx, &bclen, fn, JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_SHARE_SOURCE);
        if (JS_VALUE_GET_TAG(fn) == JS_TAG_MODULE) JS_DropModule(ctx, fn);
        if (!bc) {
            if (JS_HasException(ctx)) JS_GetException(ctx);
            free(p.src);
            continue;
        }
        if (p.wasm) {
            /* (k_wfac_magic's: the source with the bytecode) */
            const char *build = JS_GetBuildId();
            size_t blen = strlen(build) + 1, head = sizeof(k_wfac_magic) + blen + 32 + 8;
            uint8_t *entry = bclen <= 0xffffffffu ? (uint8_t *)malloc(head + p.len + bclen) : NULL;
            if (entry) {
                uint32_t sl = (uint32_t)p.len, bl = (uint32_t)bclen;
                memcpy(entry, k_wfac_magic, sizeof(k_wfac_magic));
                memcpy(entry + sizeof(k_wfac_magic), build, blen);
                memcpy(entry + sizeof(k_wfac_magic) + blen, p.sha, 32);
                memcpy(entry + head - 8, &sl, 4);
                memcpy(entry + head - 4, &bl, 4);
                memcpy(entry + head, p.src, p.len);
                memcpy(entry + head + p.len, bc, bclen);
                g_store->save(p.key, entry, head + p.len + bclen);
                g_stats.saved++;
                free(entry);
            }
            free(bc);
            free(p.src);
            continue;
        }
        free(p.src);
        const char *build = JS_GetBuildId();
        size_t blen = strlen(build) + 1, head = sizeof(k_magic) + blen + 32 + 4;
        uint8_t *entry = bclen <= 0xffffffffu ? (uint8_t *)malloc(head + bclen) : NULL;
        if (entry) {
            uint32_t n = (uint32_t)bclen;
            memcpy(entry, k_magic, sizeof(k_magic));
            memcpy(entry + sizeof(k_magic), build, blen);
            memcpy(entry + sizeof(k_magic) + blen, p.sha, 32);
            memcpy(entry + head - 4, &n, 4);
            memcpy(entry + head, bc, bclen);
            g_store->save(p.key, entry, head + bclen);
            g_stats.saved++;
            seen_add(p.sha);
            free(entry);
        }
        free(bc);
    }
    if (g_store && !g_npending && max > 0) index_save();
    return g_store && (g_npending > 0 || g_pack_dirty);
}
