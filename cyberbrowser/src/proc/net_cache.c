/* net_cache.c - the network process's HTTP cache (net_cache.h). */
#include "net_cache.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>

int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char *output, int is224);

static const char k_magic[8] = "CBHTTP3";
static const NetCacheIo *g_io;

void net_cache_init(const NetCacheIo *io) {
    g_io = io;
}

void net_cached_free(NetCached *c) {
    http_free_buffer(&c->b);
    memset(c, 0, sizeof(*c));
}

/* (the request being served, this thread's: its page's clock (0: this one's) and whether it goes without credentials,
 * net_cache_context) */
static __thread int64_t t_now;
static __thread bool t_anon;
static __thread char t_site[256];
/* (an origin's cache generation in a site's cache, cache/http/g<origin's hash>: Clear-Site-Data's "cache" makes a new
 * one, so that origin's entries there are keyed anew) */
static struct { char key[600]; uint32_t gen; } g_gens[256];
static int g_ngens;
static SRWLOCK g_gen_lock = SRWLOCK_INIT;
static void origin_of(const char *url, char *o, size_t cap) {
    const char *s = strstr(url, "://");
    const char *e = s ? s + 3 + strcspn(s + 3, "/?#") : url + strlen(url);
    snprintf(o, cap, "%.*s", (int)(e - url), url);
}
static void gen_path(const char *origin, char path[40]) {
    uint8_t sha[32];
    mbedtls_sha256((const unsigned char *)origin, strlen(origin), sha, 0);
    static const char hex[] = "0123456789abcdef";
    memcpy(path, "cache/http/g", 12);
    for (int i = 0; i < 8; i++) { path[12 + 2 * i] = hex[sha[i] >> 4]; path[13 + 2 * i] = hex[sha[i] & 15]; }
    path[28] = 0;
}
static uint32_t origin_gen(const char *site, const char *origin) {
    char key[600];
    snprintf(key, sizeof key, "%s\n%s", site, origin);
    AcquireSRWLockShared(&g_gen_lock);
    for (int i = 0; i < g_ngens; i++)
        if (!strcmp(g_gens[i].key, key)) { uint32_t g = g_gens[i].gen; ReleaseSRWLockShared(&g_gen_lock); return g; }
    ReleaseSRWLockShared(&g_gen_lock);
    uint32_t g = 0;
    uint8_t *d = NULL;
    uint32_t n = 0;
    char path[40];
    gen_path(origin, path);
    if (g_io && g_io->read(site, path, &d, &n) && n == 4) memcpy(&g, d, 4);
    free(d);
    AcquireSRWLockExclusive(&g_gen_lock);
    int slot = g_ngens < 256 ? g_ngens++ : (int)(GetTickCount64() % 256);
    snprintf(g_gens[slot].key, sizeof g_gens[0].key, "%s", key);
    g_gens[slot].gen = g;
    ReleaseSRWLockExclusive(&g_gen_lock);
    return g;
}
void net_cache_clear_origin(const char *site, const char *url) {
    if (!g_io || !site[0]) return;
    char origin[300], key[600], path[40];
    origin_of(url, origin, sizeof origin);
    uint32_t g = origin_gen(site, origin) + 1;
    snprintf(key, sizeof key, "%s\n%s", site, origin);
    AcquireSRWLockExclusive(&g_gen_lock);
    for (int i = 0; i < g_ngens; i++) if (!strcmp(g_gens[i].key, key)) g_gens[i].gen = g;
    ReleaseSRWLockExclusive(&g_gen_lock);
    gen_path(origin, path);
    g_io->write(site, path, &g, 4);
}
void net_cache_context(const char *site, int64_t page_now_ms, bool anonymous) {
    t_now = page_now_ms;
    t_anon = anonymous;
    snprintf(t_site, sizeof t_site, "%s", site ? site : "");
}

/* Now, ms since 1970: the page's clock when it said (a page's timers run on its own, which a response's age is by). */
static int64_t now_ms(void) {
    if (t_now > 0) return t_now;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)((t - 116444736000000000ULL) / 10000ULL);
}

/* A header's value from a raw header block ("" if none). */
static bool header(const char *h, size_t len, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    out[0] = 0;
    for (size_t i = 0; i + nl + 1 < len;) {
        size_t e = i;
        while (e < len && h[e] != '\n') e++;
        if (e - i > nl && !_strnicmp(h + i, name, nl) && h[i + nl] == ':') {
            size_t v = i + nl + 1;
            while (v < e && (h[v] == ' ' || h[v] == '\t')) v++;
            size_t ve = e;
            while (ve > v && (h[ve - 1] == '\r' || h[ve - 1] == ' ' || h[ve - 1] == '\t')) ve--;
            snprintf(out, cap, "%.*s", (int)(ve - v), h + v);
            return true;
        }
        i = e + 1;
    }
    return false;
}

/* (a header's values, each of its lines, joined with ", ") */
static void header_all(const char *h, size_t len, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name), n = 0;
    out[0] = 0;
    for (size_t i = 0; i + nl + 1 < len;) {
        size_t e = i;
        while (e < len && h[e] != '\n') e++;
        if (e - i > nl && !_strnicmp(h + i, name, nl) && h[i + nl] == ':') {
            size_t v = i + nl + 1;
            while (v < e && (h[v] == ' ' || h[v] == '\t')) v++;
            size_t ve = e;
            while (ve > v && (h[ve - 1] == '\r' || h[ve - 1] == ' ' || h[ve - 1] == '\t')) ve--;
            int w = snprintf(out + n, cap - n, "%s%.*s", n ? ", " : "", (int)(ve - v), h + v);
            if (w > 0 && (size_t)w < cap - n) n += (size_t)w;
        }
        i = e + 1;
    }
}
/* A Cache-Control directive's presence, and its number (or -1). */
static bool directive(const char *cc, const char *name, long long *value) {
    size_t nl = strlen(name);
    for (const char *p = cc; *p;) {
        while (*p == ' ' || *p == ',') p++;
        const char *e = p;
        while (*e && *e != ',') e++;
        if ((size_t)(e - p) >= nl && !_strnicmp(p, name, nl) && (p + nl == e || p[nl] == '=' || p[nl] == ' ')) {
            if (value) {
                *value = -1;
                if (p[nl] == '=') {
                    const char *v = p + nl + 1;
                    if (*v == '"') v++;
                    if (isdigit((unsigned char)*v)) *value = strtoll(v, NULL, 10);
                }
            }
            return true;
        }
        p = e;
    }
    return false;
}

/* An IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT") as ms since 1970; -1 if
 * it isn't one. */
static int64_t http_date(const char *s) {
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = "";
    int d, y, h, mi, se;
    const char *comma = strchr(s, ',');
    if (!comma || sscanf(comma + 1, " %d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &se) != 6) return -1;
    const char *m = strstr(months, mon);
    if (!m || strlen(mon) != 3 || (m - months) % 3) return -1;
    int month = (int)(m - months) / 3;
    /* Days from 1970-01-01 (proleptic Gregorian). */
    int yy = y - (month < 2), era = (yy >= 0 ? yy : yy - 399) / 400;
    int yoe = yy - era * 400, mp = (month + 9) % 12, doy = (153 * mp + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = (long long)era * 146097 + doe - 719468;
    return ((days * 24 + h) * 60 + mi) * 60000LL + se * 1000LL;
}

bool net_cache_request_ok(const char *method, const char *const *headers, uint32_t nheaders) {
    if (!g_io || strcmp(method, "GET")) return false;
    for (uint32_t i = 0; i < nheaders; i++) {
        const char *h = headers[i];
        if (!_strnicmp(h, "Range:", 6) || !_strnicmp(h, "Authorization:", 14)) return false;
        if (!_strnicmp(h, "Cache-Control:", 14) &&
            (directive(h + 14, "no-store", NULL) || directive(h + 14, "no-cache", NULL)))
            return false;
        if (!_strnicmp(h, "Pragma:", 7) && strstr(h, "no-cache")) return false;
    }
    return true;
}

/* (an entry's file: by its URL, whether its request went without credentials (those are kept apart), and for one of a
 * response's Vary variants, the request's side of it) */
/* A request that would use the cache but for its Range (a GET with one, no Authorization, no Cache-Control: no-store /
 * no-cache): its Range value in range. */
bool net_cache_range_request(const char *method, const char *const *headers, uint32_t nheaders, char *range, size_t cap) {
    range[0] = 0;
    if (!g_io || strcmp(method, "GET")) return false;
    for (uint32_t i = 0; i < nheaders; i++) {
        const char *h = headers[i];
        if (!_strnicmp(h, "Range:", 6)) { const char *v = h + 6; while (*v == ' ' || *v == '\t') v++; snprintf(range, cap, "%s", v); }
        else if (!_strnicmp(h, "Authorization:", 14)) return false;
        else if (!_strnicmp(h, "Cache-Control:", 14) && (directive(h + 14, "no-store", NULL) || directive(h + 14, "no-cache", NULL))) return false;
        else if (!_strnicmp(h, "Pragma:", 7) && strstr(h, "no-cache")) return false;
    }
    return range[0] != 0;
}

/* A stored response's bytes as a 206 for a request's Range (one range: first-last, first-, -suffix), when it has them all:
 * a whole response's, or a partial one's (its Content-Range: first-last/complete) */
bool net_cache_range(const NetCached *c, const char *range, HttpBuffer *out, int *status) {
    memset(out, 0, sizeof *out);
    if (!c->found || !c->b.headers || _strnicmp(range, "bytes=", 6) || strchr(range, ',')) return false;
    long long have0 = 0, complete = (long long)c->b.size;
    if (c->status == 206) {
        char cr[128];
        long long a, b2, t;
        if (!header(c->b.headers, c->b.headers_size, "Content-Range", cr, sizeof cr) || sscanf(cr, "bytes %lld-%lld/%lld", &a, &b2, &t) != 3)
            return false;
        have0 = a;
        complete = t;
    } else if (c->status != 200) return false;
    long long have1 = have0 + (long long)c->b.size - 1;   /* (the last byte there is) */
    const char *r = range + 6;
    while (*r == ' ') r++;
    long long first, last;
    if (*r == '-') {
        long long n = strtoll(r + 1, NULL, 10);
        if (n <= 0) return false;
        /* (a suffix: of the bytes there are) */
        last = have1;
        first = last - n + 1;
        if (first < have0) first = have0;
    } else {
        char *e;
        first = strtoll(r, &e, 10);
        if (e == r || *e != '-') return false;
        last = e[1] ? strtoll(e + 1, NULL, 10) : have1;
        if (last > have1) last = have1;
    }
    if (first < have0 || first > last || last > have1) return false;
    size_t off = (size_t)(first - have0), n = (size_t)(last - first + 1);
    /* (its headers, Content-Range and Content-Length anew) */
    const char *h = c->b.headers;
    size_t hl = c->b.headers_size;
    char *m = (char *)malloc(hl + 200);
    if (!m) return false;
    size_t mn = (size_t)snprintf(m, 200, "HTTP/1.1 206 Partial Content\r\n");
    size_t i = 0;
    while (i < hl && h[i] != '\n') i++;
    i++;
    while (i < hl) {
        size_t e = i;
        while (e < hl && h[e] != '\n') e++;
        size_t ln = e - i;
        if (ln == 0 || (ln == 1 && h[i] == '\r')) break;
        if (_strnicmp(h + i, "Content-Range:", 14) && _strnicmp(h + i, "Content-Length:", 15)) {
            memcpy(m + mn, h + i, ln);
            mn += ln;
            if (m[mn - 1] != '\r') m[mn++] = '\r';
            m[mn++] = '\n';
        }
        i = e + 1;
    }
    mn += (size_t)snprintf(m + mn, 160, "Content-Range: bytes %lld-%lld/%lld\r\nContent-Length: %zu\r\n\r\n", first, last, complete, n);
    out->headers = m;
    out->headers_size = mn;
    out->data = (char *)malloc(n + 1);
    if (!out->data) { free(m); out->headers = NULL; return false; }
    memcpy(out->data, c->b.data + off, n);
    out->data[n] = 0;
    out->size = n;
    *status = 206;
    return true;
}

static void path_for(const char *url, const char *vary, char path[64]) {
    uint8_t sha[32];
    size_t ul = strlen(url), vl = vary ? strlen(vary) : 0;
    char *k = (char *)malloc(ul + vl + 24);
    if (!k) { memset(path, 0, 64); return; }
    size_t kn = 0;
    if (t_anon) { memcpy(k, "anon\n", 5); kn = 5; }
    if (t_site[0] && g_io) {
        char origin[300];
        origin_of(url, origin, sizeof origin);
        uint32_t g = origin_gen(t_site, origin);
        if (g) kn += (size_t)snprintf(k + kn, 12, "g%u\n", g);
    }
    memcpy(k + kn, url, ul); kn += ul;
    if (vl) { k[kn++] = '\n'; memcpy(k + kn, vary, vl); kn += vl; }
    mbedtls_sha256((const unsigned char *)k, kn, sha, 0);
    free(k);
    static const char hex[] = "0123456789abcdef";
    memcpy(path, "cache/http/", 11);
    for (int i = 0; i < 16; i++) {
        path[11 + 2 * i] = hex[sha[i] >> 4];
        path[12 + 2 * i] = hex[sha[i] & 15];
    }
    path[43] = 0;
}

/* The request's side of a response's Vary (RFC 9111 4.1): each header it
 * names, with the value the request had ("name:value\n" each, "" when it
 * had none).  False if the response may not be kept: Vary: *, or a header
 * this client sets anew per request (Cookie).  The ones it sends the same on
 * every request match always and are left out. */
static bool vary_key(const char *h, size_t hl, const char *const *req, uint32_t nreq, char *out, size_t cap) {
    static const char *const constant[] = { "accept-encoding", "user-agent", "accept", "accept-language" };
    char v[512];
    size_t n = 0;
    out[0] = 0;
    if (!header(h, hl, "Vary", v, sizeof(v))) return true;
    for (char *p = v; *p;) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        char *e = p;
        while (*e && *e != ',') e++;
        char *ne = e;
        while (ne > p && (ne[-1] == ' ' || ne[-1] == '\t')) ne--;
        size_t nl = (size_t)(ne - p);
        if (nl) {
            if ((nl == 1 && *p == '*') || (nl == 6 && !_strnicmp(p, "cookie", 6))) return false;
            bool same = false;
            for (size_t k = 0; k < sizeof(constant) / sizeof(constant[0]) && !same; k++)
                same = strlen(constant[k]) == nl && !_strnicmp(p, constant[k], nl);
            if (!same) {
                const char *val = "";
                for (uint32_t i = 0; i < nreq; i++)
                    if (!_strnicmp(req[i], p, nl) && req[i][nl] == ':') {
                        val = req[i] + nl + 1;
                        while (*val == ' ' || *val == '\t') val++;
                        break;
                    }
                int w = snprintf(out + n, cap - n, "%.*s:%s\n", (int)nl, p, val);
                if (w < 0 || (size_t)w >= cap - n) return false;    /* (too long to keep) */
                for (size_t k = n; k < n + nl; k++) out[k] = (char)tolower((unsigned char)out[k]);
                n += (size_t)w;
            }
        }
        p = *e ? e + 1 : e;
    }
    return true;
}

/* Until when a response with these headers is fresh (ms since 1970; 0: it
 * must be revalidated); false if it may not be kept at all. */
static bool freshness(const char *h, size_t hl, int64_t now, int64_t *until) {
    char cc[512], v[256];
    header_all(h, hl, "Cache-Control", cc, sizeof(cc));
    /* (a Set-Cookie doesn't keep it out: the cookie was set as it arrived, and the entry is stored without it, put_entry,
     * as Chromium's cache persists headers "sans cookies") */
    if (directive(cc, "no-store", NULL)) return false;
    char etag[8], lm[64];
    bool validators = header(h, hl, "ETag", etag, sizeof(etag)) | header(h, hl, "Last-Modified", lm, sizeof(lm));
    long long n;
    *until = 0;
    bool explicit_stale = false;
    char pragma[128];
    if (directive(cc, "no-cache", NULL) || directive(cc, "must-revalidate", NULL) ||
        (header(h, hl, "Pragma", pragma, sizeof pragma) && strstr(pragma, "no-cache") && !directive(cc, "immutable", NULL))) {
        /* (must-revalidate: kept, but asked again once stale; here at once; Pragma: no-cache as no-cache unless immutable, as browsers do) */
    } else if (directive(cc, "max-age", &n) && n >= 0) {
        long long age = header(h, hl, "Age", v, sizeof(v)) ? strtoll(v, NULL, 10) : 0;
        /* (stale already: kept stale, for a request's max-stale) */
        *until = now + (n - age) * 1000LL;
        if (*until <= now) { explicit_stale = true; if (*until <= 0) *until = 1; }
    } else if (header(h, hl, "Expires", v, sizeof(v))) {
        int64_t exp = http_date(v), date = header(h, hl, "Date", v, sizeof(v)) ? http_date(v) : -1;
        if (exp > 0) *until = now + (exp - (date > 0 ? date : now));
        if (*until < now) *until = 0;
    } else if (header(h, hl, "Last-Modified", v, sizeof(v))) {
        int64_t last = http_date(v), date = header(h, hl, "Date", v, sizeof(v)) ? http_date(v) : now;
        if (last > 0 && date > last) {
            int64_t heuristic = (date - last) / 10;
            if (heuristic > 86400000LL) heuristic = 86400000LL;
            *until = now + heuristic;
        }
    }
    return *until > now || validators || explicit_stale;
}

/* An entry: magic, fresh until (i64), status (u32), url, headers, the
 * request's side of Vary (vary_key), body (each a u32 length and its bytes). */
static void put_entry(const char *site, const char *url, int64_t until, int status, const char *h0, size_t hl0,
                      const char *vary, const char *body, size_t bl) {
    /* (without its Set-Cookie lines: a cookie is the response's as it came, not each later use's) */
    char *hs = (char *)malloc(hl0 + 1);
    if (!hs) return;
    size_t hl = 0;
    for (size_t i = 0; i < hl0;) {
        size_t e = i;
        while (e < hl0 && h0[e] != '\n') e++;
        size_t ln = e - i + (e < hl0 ? 1 : 0);
        bool cookie = (ln > 11 && !_strnicmp(h0 + i, "Set-Cookie:", 11)) || (ln > 12 && !_strnicmp(h0 + i, "Set-Cookie2:", 12));
        if (!cookie) { memcpy(hs + hl, h0 + i, ln); hl += ln; }
        i = e + 1;
    }
    hs[hl] = 0;
    const char *h = hs;
    size_t ul = strlen(url), vl = strlen(vary), n = 8 + 8 + 8 + 8 + 4 + 4 + ul + 4 + hl + 4 + vl + 4 + bl;
    if (n > NET_CACHE_ENTRY_MAX) { free(hs); return; }
    uint8_t *e = (uint8_t *)malloc(n), *p = e;
    if (!e) { free(hs); return; }
    uint32_t u32;
    /* (when it was stored and its Age then: its current age, for a request's max-age / min-fresh / max-stale) */
    int64_t stored = now_ms(), age0 = 0;
    {
        char av[64];
        if (header(h, hl, "Age", av, sizeof(av))) age0 = strtoll(av, NULL, 10);
    }
    memcpy(p, k_magic, 8); p += 8;
    memcpy(p, &until, 8); p += 8;
    memcpy(p, &stored, 8); p += 8;
    memcpy(p, &age0, 8); p += 8;
    u32 = (uint32_t)status; memcpy(p, &u32, 4); p += 4;
    u32 = (uint32_t)ul; memcpy(p, &u32, 4); p += 4; memcpy(p, url, ul); p += ul;
    u32 = (uint32_t)hl; memcpy(p, &u32, 4); p += 4; memcpy(p, h, hl); p += hl;
    u32 = (uint32_t)vl; memcpy(p, &u32, 4); p += 4; memcpy(p, vary, vl); p += vl;
    u32 = (uint32_t)bl; memcpy(p, &u32, 4); p += 4; if (bl) memcpy(p, body, bl);
    char path[64];
    path_for(url, NULL, path);
    g_io->write(site, path, e, (uint32_t)n);
    /* (and as its Vary variant: another request's variant stored later leaves this one) */
    if (vl) {
        path_for(url, vary, path);
        g_io->write(site, path, e, (uint32_t)n);
    }
    free(e);
    free(hs);
}

/* (an entry's file read: 1 if it is url's for this request; -1 if it is url's for another request of its Vary (want:
 * this one's side of it); 0 if none) */
static int read_entry(const char *site, const char *path, const char *url, const char *const *req, uint32_t nreq,
                      NetCached *out, char *want_out);
bool net_cache_lookup(const char *site, const char *url, const char *const *req, uint32_t nreq, NetCached *out) {
    memset(out, 0, sizeof(*out));
    if (!g_io || !site[0]) return false;
    char path[64], want[sizeof(out->vary)] = "";
    path_for(url, NULL, path);
    int r = read_entry(site, path, url, req, nreq, out, want);
    /* (the latest response's Vary has this request's another variant: that one, if kept) */
    if (r < 0 && want[0]) {
        path_for(url, want, path);
        r = read_entry(site, path, url, req, nreq, out, want);
    }
    return r > 0;
}
static int read_entry(const char *site, const char *path, const char *url, const char *const *req, uint32_t nreq,
                      NetCached *out, char *want_out) {
    memset(out, 0, sizeof(*out));
    uint8_t *d = NULL;
    uint32_t n = 0;
    bool vary_miss = false;
    if (!g_io->read(site, path, &d, &n)) return 0;
    /* Each length is checked against what is left before it is used. */
    const uint8_t *p = d, *end = d + n;
    int64_t until, stored = 0, age0 = 0;
    uint32_t status, ul, hl, vl = 0, bl;
    bool ok = n >= 40 && !memcmp(p, k_magic, 8);
    if (ok) { p += 8; memcpy(&until, p, 8); p += 8; memcpy(&stored, p, 8); p += 8; memcpy(&age0, p, 8); p += 8;
              memcpy(&status, p, 4); p += 4; memcpy(&ul, p, 4); p += 4; }
    ok = ok && (size_t)(end - p) >= (size_t)ul + 4 && ul == strlen(url) && !memcmp(p, url, ul);
    if (ok) { p += ul; memcpy(&hl, p, 4); p += 4; }
    ok = ok && (size_t)(end - p) >= (size_t)hl + 4;
    const uint8_t *h = p;
    if (ok) { p += hl; memcpy(&vl, p, 4); p += 4; }
    ok = ok && vl < sizeof(out->vary) && (size_t)(end - p) >= (size_t)vl + 4;
    const uint8_t *vary = p;
    if (ok) { p += vl; memcpy(&bl, p, 4); p += 4; }
    ok = ok && (size_t)(end - p) == bl;
    /* (stored for a request whose Vary headers had other values: not this one's) */
    if (ok) {
        char want[sizeof(out->vary)];
        bool keyed = vary_key((const char *)h, hl, req, nreq, want, sizeof(want));
        ok = keyed && strlen(want) == vl && !memcmp(want, vary, vl);
        if (ok) memcpy(out->vary, want, (size_t)vl + 1);
        else if (keyed) { vary_miss = true; snprintf(want_out, sizeof(out->vary), "%s", want); }
    }
    if (ok) {
        out->b.headers = (char *)malloc((size_t)hl + 1);
        out->b.data = (char *)malloc((size_t)bl + 1);
        ok = out->b.headers && out->b.data;
    }
    if (ok) {
        memcpy(out->b.headers, h, hl);
        out->b.headers[hl] = 0;
        out->b.headers_size = hl;
        memcpy(out->b.data, p, bl);
        out->b.data[bl] = 0;
        out->b.size = bl;
        out->status = (int)status;
        out->found = true;
        out->until = until;
        out->stored = stored;
        out->age0 = age0;
        int64_t now = now_ms();
        out->fresh = until > now;
        {
            char cc[512];
            header_all(out->b.headers, hl, "Cache-Control", cc, sizeof(cc));
            out->must_revalidate = directive(cc, "must-revalidate", NULL) || directive(cc, "no-cache", NULL);
        }
        /* (the request's Cache-Control: max-age, min-fresh, max-stale, RFC 9111 5.2.1) */
        char rcc[512] = "";
        size_t rn = 0;
        for (uint32_t i = 0; i < nreq; i++)
            if (!_strnicmp(req[i], "Cache-Control:", 14)) {
                int w = snprintf(rcc + rn, sizeof rcc - rn, "%s%s", rn ? ", " : "", req[i] + 14);
                if (w > 0 && (size_t)w < sizeof rcc - rn) rn += (size_t)w;
            }
        if (rcc[0]) {
            long long v;
            long long cur_age = age0 + (now - stored) / 1000;
            /* (max-age=0: asked again, whatever its age, as browsers do) */
            if (directive(rcc, "max-age", &v) && v >= 0 && (v == 0 || cur_age > v)) out->fresh = false;
            if (directive(rcc, "min-fresh", &v) && v >= 0 && (until - now) / 1000 < v) out->fresh = false;
            if (!out->fresh && !out->must_revalidate && directive(rcc, "max-stale", &v) && (v < 0 || (until > 0 && (now - until) / 1000 <= v)))
                out->fresh = true;
        }
        header(out->b.headers, hl, "ETag", out->etag, sizeof(out->etag));
        header(out->b.headers, hl, "Last-Modified", out->last_modified, sizeof(out->last_modified));
    } else {
        net_cached_free(out);
    }
    free(d);
    return out->found ? 1 : vary_miss ? -1 : 0;
}

/* (a status a cache may keep without explicit freshness, RFC 9110 15.1 "heuristically cacheable") */
static bool heuristic_status(int s) {
    return s == 200 || s == 203 || s == 204 || s == 206 || s == 300 || s == 301 || s == 308 || s == 404 || s == 405 ||
           s == 410 || s == 414 || s == 501;
}
void net_cache_store(const char *site, const char *url, const char *const *req, uint32_t nreq, int status,
                     const HttpBuffer *b) {
    if (!g_io || !site[0] || !b->headers || status < 200 || status >= 600) return;
    /* (a partial response: kept with its Content-Range) */
    if (status == 206) {
        char cr[128];
        long long a, e, t;
        if (!header(b->headers, b->headers_size, "Content-Range", cr, sizeof cr) || sscanf(cr, "bytes %lld-%lld/%lld", &a, &e, &t) != 3) return;
    }
    /* (another status: kept only with explicit freshness or public) */
    if (!heuristic_status(status)) {
        char cc[512], v[64];
        header_all(b->headers, b->headers_size, "Cache-Control", cc, sizeof(cc));
        if (!directive(cc, "max-age", NULL) && !directive(cc, "public", NULL) && !header(b->headers, b->headers_size, "Expires", v, sizeof v)) return;
    }
    int64_t until;
    char vary[sizeof(((NetCached *)0)->vary)];
    if (!freshness(b->headers, b->headers_size, now_ms(), &until) ||
        !vary_key(b->headers, b->headers_size, req, nreq, vary, sizeof(vary)))
        return;
    put_entry(site, url, until, status, b->headers, b->headers_size, vary, b->data ? b->data : "",
              b->data ? b->size : 0);
}

bool net_cache_revalidated(const char *site, const char *url, const HttpBuffer *b304, NetCached *old) {
    if (!g_io || !old->found || !b304->headers) return false;
    /* The 304's headers over the stored ones' (RFC 9111 3.2, 4.3.4): each it has replaces the stored one of that name
     * (Content-Length and the hop-by-hop ones aside); the merged headers' freshness decides. */
    const char *oh = old->b.headers, *nh = b304->headers;
    size_t ol = old->b.headers_size, nl = b304->headers_size;
    char *m = (char *)malloc(ol + nl + 4);
    if (!m) return false;
    size_t mn = 0;
    static const char *const keep[] = { "content-length", "transfer-encoding", "connection", "keep-alive", "te", "trailer", "upgrade" };
    #define HNAME_IS(line, len, nm) ((len) > strlen(nm) && !_strnicmp((line), (nm), strlen(nm)) && (line)[strlen(nm)] == ':')
    /* (the new ones' names: a stored line of one of them dropped) */
    for (size_t i = 0; i < ol;) {
        size_t e = i;
        while (e < ol && oh[e] != '\n') e++;
        size_t ln = e - i;
        bool drop = false;
        const char *colon = memchr(oh + i, ':', ln);
        if (colon && i > 0) {
            size_t hn = (size_t)(colon - (oh + i));
            bool kept = false;
            for (size_t k = 0; k < sizeof keep / sizeof keep[0]; k++) if (strlen(keep[k]) == hn && !_strnicmp(oh + i, keep[k], hn)) kept = true;
            if (!kept)
                for (size_t j = 0; j < nl && !drop;) {
                    size_t f = j;
                    while (f < nl && nh[f] != '\n') f++;
                    if (j > 0 && f - j > hn && !_strnicmp(nh + j, oh + i, hn) && nh[j + hn] == ':') drop = true;
                    j = f + 1;
                }
        }
        /* (the blank line ending them: the new ones go before it) */
        bool blank = ln == 0 || (ln == 1 && oh[i] == '\r');
        if (blank) break;
        if (!drop) { memcpy(m + mn, oh + i, ln + (e < ol ? 1 : 0)); mn += ln + (e < ol ? 1 : 0); }
        i = e + 1;
    }
    for (size_t j = 0; j < nl;) {
        size_t f = j;
        while (f < nl && nh[f] != '\n') f++;
        size_t ln = f - j;
        bool blank = ln == 0 || (ln == 1 && nh[j] == '\r');
        if (j > 0 && !blank) {
            bool skip = false;
            for (size_t k = 0; k < sizeof keep / sizeof keep[0]; k++) if (HNAME_IS(nh + j, ln, keep[k])) skip = true;
            if (!skip) { memcpy(m + mn, nh + j, ln); mn += ln; m[mn++] = '\n'; }
        }
        j = f + 1;
    }
    #undef HNAME_IS
    memcpy(m + mn, "\r\n", 2); mn += 2;
    m[mn] = 0;
    int64_t until;
    if (!freshness(m, mn, now_ms(), &until)) { free(m); return false; }
    put_entry(site, url, until, old->status, m, mn, old->vary, old->b.data, old->b.size);
    free(old->b.headers);
    old->b.headers = m;
    old->b.headers_size = mn;
    old->fresh = true;
    return true;
}

bool net_cache_only_if_cached(const char *const *headers, uint32_t nheaders) {
    for (uint32_t i = 0; i < nheaders; i++)
        if (!_strnicmp(headers[i], "Cache-Control:", 14) && directive(headers[i] + 14, "only-if-cached", NULL)) return true;
    return false;
}

/* (a Location or Content-Location value, of url's origin, as an absolute URL; false if another origin's) */
static bool same_origin_ref(const char *url, const char *v, char *abs, size_t cap) {
    const char *se = strstr(url, "://");
    if (!se) return false;
    const char *pe = se + 3 + strcspn(se + 3, "/?#");
    if (!strncmp(v, "http://", 7) || !strncmp(v, "https://", 8)) {
        if (strncmp(v, url, (size_t)(pe - url)) || (v[pe - url] && v[pe - url] != '/' && v[pe - url] != '?')) return false;
        snprintf(abs, cap, "%s", v);
    } else if (!v[0]) snprintf(abs, cap, "%.*s", (int)strcspn(url, "#"), url);
    else if (v[0] == '/') snprintf(abs, cap, "%.*s%s", (int)(pe - url), url, v);
    else {
        const char *q = url + strcspn(url, "?#"), *sl = q;
        while (sl > pe && sl[-1] != '/') sl--;
        snprintf(abs, cap, "%.*s%s", (int)(sl - url), url, v);
    }
    return true;
}

/* (an entry dropped: with credentials or without) */
static void drop_entry(const char *site, const char *url) {
    char path[64];
    bool anon = t_anon;
    t_anon = false;
    path_for(url, NULL, path);
    g_io->write(site, path, "", 0);
    t_anon = true;
    path_for(url, NULL, path);
    g_io->write(site, path, "", 0);
    t_anon = anon;
}

void net_cache_store_unsafe(const char *site, const char *url, const char *const *req, uint32_t nreq, int status,
                            const HttpBuffer *b) {
    if (!g_io || !site[0] || !b->headers || status != 200) return;
    char v[2048], abs[4096], cc[512];
    if (!header(b->headers, b->headers_size, "Content-Location", v, sizeof v) || !same_origin_ref(url, v, abs, sizeof abs) ||
        strcmp(abs, url))
        return;
    header_all(b->headers, b->headers_size, "Cache-Control", cc, sizeof(cc));
    if (!directive(cc, "max-age", NULL) && !header(b->headers, b->headers_size, "Expires", v, sizeof v)) return;
    net_cache_store(site, url, req, nreq, status, b);
}

void net_cache_invalidate(const char *site, const char *url, const HttpBuffer *b) {
    if (!g_io || !site[0]) return;
    drop_entry(site, url);
    /* (and the URLs its Location and Content-Location name, of the same origin) */
    static const char *const names[] = { "Location", "Content-Location" };
    for (int k = 0; k < 2 && b && b->headers; k++) {
        char v[2048];
        if (!header(b->headers, b->headers_size, names[k], v, sizeof v) || !v[0]) continue;
        char abs[4096];
        if (!same_origin_ref(url, v, abs, sizeof abs)) continue;
        drop_entry(site, abs);
    }
}
