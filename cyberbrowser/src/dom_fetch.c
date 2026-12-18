/* Script fetch pool.  See dom_fetch.h. */
#include "dom_fetch.h"
#include "cyber_env.h"
#include "js_struct_index.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

typedef struct FetchEntry {
    char *url;
    HttpBuffer buf;
    char err[256];
    bool ok;
    int state;                  /* 0 queued, 1 running, 2 done, 3 claimed */
    struct FetchEntry *next;    /* all entries */
    struct FetchEntry *qnext;   /* work queue */
} FetchEntry;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER;
static FetchEntry *g_all;
static FetchEntry *g_qhead, *g_qtail;
static int g_threads = -1;      /* -1: pool not started */
static int g_idle;              /* workers waiting for work */
static int g_urgent_threads;    /* workers added for fetches that may not wait (prefetch first) */
#define URGENT_THREADS_MAX 4
static DomFetchFn g_fetcher = http_get_to_memory;
static DomFetchStats g_stats;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

void dom_fetch_set_fetcher(DomFetchFn fn) {
    pthread_mutex_lock(&g_mu);
    g_fetcher = fn ? fn : http_get_to_memory;
    pthread_mutex_unlock(&g_mu);
}

typedef struct FetchDone {
    FetchEntry *e;
    HttpBuffer *b;
    bool ok;
    const char *err;
} FetchDone;

/* Hand a finished fetch to the executor (takes and releases g_mu). */
static void fetch_publish(void *arg) {
    FetchDone *d = (FetchDone *)arg;
    pthread_mutex_lock(&g_mu);
    d->e->buf = *d->b;
    d->e->ok = d->ok;
    memcpy(d->e->err, d->err, sizeof(d->e->err));
    d->e->state = 2;
    g_stats.completed++;
    pthread_cond_broadcast(&g_done);
    pthread_mutex_unlock(&g_mu);
}

extern int code_cache_warm_begin(const char *src, size_t len);
extern void code_cache_warm_finish(int slot);

/* (a JavaScript response's code cache entry: hashed before it is handed out, read after, code_cache.h) */
static int warm_begin(const HttpBuffer *b) {
    if (!b->data || b->size < 4096 || !b->headers) return -1;
    char ct[96] = "";
    for (const char *p = b->headers, *end = b->headers + b->headers_size; p < end; ) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t n = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (n > 13 && !strncasecmp(p, "content-type:", 13)) {
            size_t k = n - 13 < sizeof ct - 1 ? n - 13 : sizeof ct - 1;
            memcpy(ct, p + 13, k);
            ct[k] = 0;
            break;
        }
        p += n + 1;
    }
    for (char *c = ct; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
    if (!strstr(ct, "javascript") && !strstr(ct, "ecmascript")) return -1;
    return code_cache_warm_begin(b->data, b->size);
}

/* (one entry's fetch, as a worker does it: e->state 1, g_mu not held) */
static void fetch_run(FetchEntry *e, DomFetchFn fn) {
    HttpBuffer b = { 0 };
    char err[256] = { 0 };
    bool ok = fn(e->url, &b, err, sizeof(err));
    FetchDone d = { e, &b, ok, err };
    int warm = ok ? warm_begin(&b) : -1;
    if (ok && b.data && b.size)
        js_struct_index_scan_fetched(e->url, b.data, b.size, fetch_publish, &d);
    else
        fetch_publish(&d);
    code_cache_warm_finish(warm);
}
static void *fetch_one(void *arg) {
    FetchEntry *e = (FetchEntry *)arg;
    pthread_mutex_lock(&g_mu);
    DomFetchFn fn = g_fetcher;
    pthread_mutex_unlock(&g_mu);
    fetch_run(e, fn);
    return NULL;
}

static void *fetch_worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        while (!g_qhead) {
            g_idle++;
            pthread_cond_wait(&g_work, &g_mu);
            g_idle--;
        }
        FetchEntry *e = g_qhead;
        g_qhead = e->qnext;
        if (!g_qhead) g_qtail = NULL;
        e->state = 1;
        DomFetchFn fn = g_fetcher;
        pthread_mutex_unlock(&g_mu);
        HttpBuffer b = { 0 };
        char err[256] = { 0 };
        bool ok = fn(e->url, &b, err, sizeof(err));
        FetchDone d = { e, &b, ok, err };
        /* A script is scanned for its structure index here, on a copy, after
         * the result is handed out (js_struct_index.h). */
        int warm = ok ? warm_begin(&b) : -1;
        if (ok && b.data && b.size)
            js_struct_index_scan_fetched(e->url, b.data, b.size, fetch_publish, &d);
        else
            fetch_publish(&d);
        code_cache_warm_finish(warm);
        pthread_mutex_lock(&g_mu);
    }
    return NULL;
}

/* Start the pool (called with g_mu held). */
static void pool_start(void) {
    if (g_threads >= 0) return;
    int n = 6;
    const char *v = cyber_getenv("CYBER_FETCH_THREADS");
    if (v) n = atoi(v);
    if (n < 0) n = 0;
    if (n > 32) n = 32;
    g_threads = 0;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, fetch_worker, NULL) != 0) break;
        pthread_detach(t);
        g_threads++;
    }
}

static FetchEntry *find_entry(const char *url) {
    for (FetchEntry *e = g_all; e; e = e->next)
        if (e->state != 3 && strcmp(e->url, url) == 0) return e;
    return NULL;
}

static void prefetch(const char *url, bool first) {
    if (!url || !url[0]) return;
    pthread_mutex_lock(&g_mu);
    pool_start();
    if (g_threads > 0 && !find_entry(url)) {
        FetchEntry *e = calloc(1, sizeof(FetchEntry));
        e->url = strdup(url);
        e->next = g_all;
        g_all = e;
        if (first) {
            e->qnext = g_qhead;
            g_qhead = e;
            if (!g_qtail) g_qtail = e;
            /* (a render-blocking stylesheet: every worker may be on a large
             * script; one more starts it now) */
            pthread_t t;
            if (g_idle == 0 && g_urgent_threads < URGENT_THREADS_MAX &&
                pthread_create(&t, NULL, fetch_worker, NULL) == 0) {
                pthread_detach(t);
                g_threads++;
                g_urgent_threads++;
            }
        } else {
            if (g_qtail) g_qtail->qnext = e; else g_qhead = e;
            g_qtail = e;
        }
        g_stats.queued++;
        pthread_cond_signal(&g_work);
    }
    pthread_mutex_unlock(&g_mu);
}

void dom_fetch_prefetch(const char *url) { prefetch(url, false); }
void dom_fetch_prefetch_first(const char *url) { prefetch(url, true); }

static void (*g_wait_hook)(void);

void dom_fetch_set_wait_hook(void (*fn)(void)) {
    g_wait_hook = fn;
}

bool dom_fetch_script(const char *url, HttpBuffer *out, char *err, size_t err_len) {
    memset(out, 0, sizeof(*out));
    if (!url) return false;
    /* (a data: URL's script: its own bytes) */
    if (!strncasecmp(url, "data:", 5)) {
        extern uint8_t *data_url_decode(const char *url, size_t *out_len);
        size_t n = 0;
        uint8_t *d = data_url_decode(url, &n);
        if (!d) { if (err && err_len) snprintf(err, err_len, "bad data: URL"); return false; }
        char *b = (char *)realloc(d, n + 1);
        if (!b) { free(d); return false; }
        b[n] = 0;
        out->data = b;
        out->size = n;
        return true;
    }
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    if (!e) {
        DomFetchFn fn = g_fetcher;
        g_stats.sync_fetches++;
        pthread_mutex_unlock(&g_mu);
        return fn(url, out, err, err_len);
    }
    if (e->state == 0) {
        /* (still queued, behind others' slow fetches, a frame's ad scripts say, that hold every worker: started now,
         * on a thread of its own) */
        FetchEntry **pp = &g_qhead, *prev = NULL;
        while (*pp && *pp != e) { prev = *pp; pp = &(*pp)->qnext; }
        if (*pp == e) {
            *pp = e->qnext;
            if (g_qtail == e) g_qtail = prev;
            e->qnext = NULL;
            e->state = 1;
            pthread_t t;
            if (pthread_create(&t, NULL, fetch_one, e) == 0) pthread_detach(t);
            else {
                DomFetchFn fn = g_fetcher;
                pthread_mutex_unlock(&g_mu);
                fetch_run(e, fn);
                pthread_mutex_lock(&g_mu);
            }
        }
    }
    if (e->state < 2) {
        double t0 = now_ms();
        g_stats.waits++;
        /* With a wait hook (the page engine's, while the page loads), it runs
         * every 100 ms meanwhile, unlocked: the page is painted so far. */
        while (e->state < 2) {
            if (!g_wait_hook) {
                pthread_cond_wait(&g_done, &g_mu);
                continue;
            }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_done, &g_mu, &ts);
            if (e->state < 2) {
                void (*hook)(void) = g_wait_hook;
                pthread_mutex_unlock(&g_mu);
                hook();
                pthread_mutex_lock(&g_mu);
            }
        }
        g_stats.wait_ms += now_ms() - t0;
    } else {
        g_stats.hits++;
    }
    *out = e->buf;
    memset(&e->buf, 0, sizeof(e->buf));
    if (err && err_len) snprintf(err, err_len, "%s", e->err);
    bool ok = e->ok;
    e->state = 3;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

/* ---- Subresource Integrity (SRI 3.3.5 "Does response match metadataList?") ---- */
int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char *output, int is224);
int mbedtls_sha512(const unsigned char *input, size_t ilen, unsigned char *output, int is384);
static void sri_b64(const unsigned char *in, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t k = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[k++] = T[v >> 18 & 63];
        out[k++] = T[v >> 12 & 63];
        out[k++] = i + 1 < n ? T[v >> 6 & 63] : '=';
        out[k++] = i + 2 < n ? T[v & 63] : '=';
    }
    out[k] = 0;
}
static bool sri_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
/* The base64 digest of data by alg ("sha256", "sha384", "sha512") into out (at least 90 bytes); false for another alg. */
bool dom_digest_b64(const char *alg, const void *data, size_t n, char *out) {
    unsigned char h[64];
    size_t hl;
    if (!strcmp(alg, "sha256")) { mbedtls_sha256((const unsigned char *)data, n, h, 0); hl = 32; }
    else if (!strcmp(alg, "sha384")) { mbedtls_sha512((const unsigned char *)data, n, h, 1); hl = 48; }
    else if (!strcmp(alg, "sha512")) { mbedtls_sha512((const unsigned char *)data, n, h, 0); hl = 64; }
    else return false;
    sri_b64(h, hl, out);
    return true;
}
bool dom_sri_match(const char *meta, const void *data, size_t n) {
    if (!meta) return true;
    /* (the tokens: alg-digest[?options]; the strongest algorithm among the valid ones decides) */
    int best = 0;
    char tok[256];
    for (int pass = 0; pass < 2; pass++) {
        const char *p = meta;
        bool any = false;
        while (*p) {
            while (sri_ws(*p)) p++;
            if (!*p) break;
            size_t l = 0;
            while (p[l] && !sri_ws(p[l])) l++;
            if (l >= sizeof tok) { p += l; continue; }
            memcpy(tok, p, l);
            tok[l] = 0;
            p += l;
            char *q = strchr(tok, '?');
            if (q) *q = 0;
            int alg = !strncasecmp(tok, "sha256-", 7) ? 1 : !strncasecmp(tok, "sha384-", 7) ? 2 : !strncasecmp(tok, "sha512-", 7) ? 3 : 0;
            if (!alg) continue;
            /* (a digest that is not base64 or base64url, or none: the token is ignored) */
            {
                const char *c = tok + 7;
                if (!*c) continue;
                while (*c && (isalnum((unsigned char)*c) || *c == '+' || *c == '/' || *c == '-' || *c == '_')) c++;
                while (*c == '=') c++;
                if (*c) continue;
            }
            if (pass == 0) { if (alg > best) best = alg; continue; }
            if (alg != best) continue;
            any = true;
            unsigned char h[64];
            size_t hl = alg == 1 ? 32 : alg == 2 ? 48 : 64;
            if (alg == 1) mbedtls_sha256((const unsigned char *)data, n, h, 0);
            else mbedtls_sha512((const unsigned char *)data, n, h, alg == 2);
            char enc[100];
            sri_b64(h, hl, enc);
            /* (the digest as given: base64 or base64url, padding optional) */
            char want[128];
            snprintf(want, sizeof want, "%s", tok + 7);
            for (char *c = want; *c; c++) { if (*c == '-') *c = '+'; else if (*c == '_') *c = '/'; }
            size_t wl = strlen(want), el = strlen(enc);
            while (el && enc[el - 1] == '=') el--;
            while (wl && want[wl - 1] == '=') wl--;
            if (wl == el && !strncmp(want, enc, el)) return true;
        }
        if (pass == 1) return !any;
        if (!best) return true;
    }
    return true;
}
/* (url's prefetched response matches meta: without taking it) */
bool dom_fetch_sri_ok(const char *url, const char *meta) {
    if (!url || !meta || !meta[0]) return true;
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    bool ok = e && e->state == 2 ? (e->ok && dom_sri_match(meta, e->buf.data ? e->buf.data : "", e->buf.size)) : true;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

bool dom_fetch_ready(const char *url) {
    if (!url) return false;
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    bool ready = e && e->state == 2;
    pthread_mutex_unlock(&g_mu);
    return ready;
}

/* (a prefetch of url: -1 none (never queued, or handed out and gone), 0 still going, 1 fetched, 2 failed) */
int dom_fetch_outcome(const char *url) {
    if (!url) return -1;
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    int r = !e ? -1 : e->state < 2 ? 0 : e->ok ? 1 : 2;
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* (a finished fetch that failed with an HTTP status: a response all the same, not a network error) */
bool dom_fetch_http_error(const char *url) {
    if (!url) return false;
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    bool r = e && e->state >= 2 && !e->ok && !strncmp(e->err, "HTTP error", 10);
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* (a finished fetch's response header, its first value; false without one) */
bool dom_fetch_response_header(const char *url, const char *name, char *out, size_t cap) {
    if (!url || !name || !cap) return false;
    out[0] = 0;
    bool found = false;
    size_t nl = strlen(name);
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    const char *h = e && e->state >= 2 ? e->buf.headers : NULL;
    size_t hn = h ? e->buf.headers_size : 0;
    for (size_t i = 0; h && i < hn && !found;) {
        size_t j = i;
        while (j < hn && h[j] != '\n') j++;
        if (j - i > nl && !strncasecmp(h + i, name, nl) && h[i + nl] == ':') {
            size_t v = i + nl + 1;
            while (v < j && (h[v] == ' ' || h[v] == '\t')) v++;
            size_t ve = j;
            while (ve > v && (h[ve - 1] == '\r' || h[ve - 1] == ' ')) ve--;
            snprintf(out, cap, "%.*s", (int)(ve - v), h + v);
            found = true;
        }
        i = j + 1;
    }
    pthread_mutex_unlock(&g_mu);
    return found;
}

bool dom_fetch_in_flight(const char *url) {
    if (!url) return false;
    pthread_mutex_lock(&g_mu);
    FetchEntry *e = find_entry(url);
    bool busy = e && e->state < 2;
    pthread_mutex_unlock(&g_mu);
    return busy;
}

bool dom_fetch_wait_all(int timeout_ms) {
    double deadline = now_ms() + timeout_ms;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        bool busy = false;
        for (FetchEntry *e = g_all; e && !busy; e = e->next)
            busy = e->state < 2;
        if (!busy || now_ms() >= deadline) {
            pthread_mutex_unlock(&g_mu);
            return !busy;
        }
        /* Woken by each download finishing; timed, in case none does. */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 10000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_done, &g_mu, &ts);
    }
}

void dom_fetch_stats(DomFetchStats *out) {
    pthread_mutex_lock(&g_mu);
    *out = g_stats;
    pthread_mutex_unlock(&g_mu);
}

void dom_fetch_reset(void) {
    pthread_mutex_lock(&g_mu);
    for (FetchEntry *e = g_all; e; e = e->next)
        while (e->state < 2) pthread_cond_wait(&g_done, &g_mu);
    FetchEntry *e = g_all;
    while (e) {
        FetchEntry *n = e->next;
        if (e->state != 3) http_free_buffer(&e->buf);
        free(e->url);
        free(e);
        e = n;
    }
    g_all = NULL;
    g_qhead = g_qtail = NULL;
    memset(&g_stats, 0, sizeof(g_stats));
    pthread_mutex_unlock(&g_mu);
}
