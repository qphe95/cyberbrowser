#include <stdatomic.h>
#include <time.h>
#include <sys/time.h>
#include "http_download.h"
#include "tls_client.h"
#include "url_whatwg.h"
#include "utf8_filename.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#ifndef _WIN32
#include <unistd.h>
#include <sys/time.h>
#include <sys/socket.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <brotli/decode.h>
#include "inflate_stream.h"
#include "platform.h"


#define LOG_TAG "http_download"
#define LOGI(...) platform_log(LOG_LEVEL_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) platform_log(LOG_LEVEL_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) platform_log(LOG_LEVEL_ERROR, LOG_TAG, __VA_ARGS__)

/* (HTTP/2, proc/ws_h2.inc: a request on a connection whose server chose h2) */
#ifdef _WIN32
#include <windows.h>
#endif
#include <ctype.h>
void tls_next_alpn(const char **list);
const char *tls_client_alpn(TlsClient *client);
#include "proc/ws_h2.inc"
#include "proc/h2_pool.inc"
static double net_log_clock(void);
static int net_log_on(void);

#ifdef _MSC_VER
#include <windows.h>
static inline void atomic_store_size(size_t *ptr, size_t val) {
    InterlockedExchange64((LONG64*)ptr, (LONG64)val);
}
static inline void atomic_store_int(int *ptr, int val) {
    InterlockedExchange((LONG*)ptr, (LONG)val);
}
static inline void atomic_add_size(size_t *ptr, size_t val) {
    InterlockedAdd64((LONG64*)ptr, (LONG64)val);
}
static inline size_t atomic_load_size(size_t *ptr) {
    return *ptr;
}
#define __atomic_store_n(ptr, val, order) \
    (sizeof(*(ptr)) == 8 ? (void)atomic_store_size((size_t*)(ptr), (size_t)(val)) : \
     sizeof(*(ptr)) == 4 ? (void)atomic_store_int((int*)(ptr), (int)(val)) : \
     (void)(*(ptr) = (val)))
#define __atomic_add_fetch(ptr, val, order) \
    (sizeof(*(ptr)) == 8 ? (atomic_add_size((size_t*)(ptr), (size_t)(val)), *(ptr)) : \
     sizeof(*(ptr)) == 4 ? (atomic_add_size((size_t*)(ptr), (size_t)(val)), *(ptr)) : \
     (*(ptr) += (val)))
#define __atomic_sub_fetch(ptr, val, order) \
    (sizeof(*(ptr)) == 8 ? (atomic_add_size((size_t*)(ptr), -(size_t)(val)), *(ptr)) : \
     sizeof(*(ptr)) == 4 ? (atomic_add_size((size_t*)(ptr), -(size_t)(val)), *(ptr)) : \
     (*(ptr) -= (val)))
#define __atomic_load_n(ptr, order) (*(ptr))
#endif

#define CHUNK_SIZE 8192

/* (CYBER_NET_LOG: this thread's last response, as read: first byte after the
 * request went, reads, empty reads, bytes on the wire) */
static __thread struct { double first_ms, obs_ms; int reads, zero; size_t wire; bool reused; } t_dl_stats;

/* ============================================================================
 * DownloadState helpers (atomic, no mutex)
 * ============================================================================ */

void download_state_init(DownloadState *state) {
    memset(state, 0, sizeof(DownloadState));
}

void download_state_reset(DownloadState *state) {
    __atomic_store_n(&state->bytes_downloaded, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&state->bytes_total, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&state->state, 0, __ATOMIC_SEQ_CST);
    state->status[0] = '\0';
}

static void download_state_set(DownloadState *state, int new_state, const char *fmt, ...) {
    __atomic_store_n(&state->state, new_state, __ATOMIC_SEQ_CST);
    if (fmt) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(state->status, sizeof(state->status), fmt, args);
        va_end(args);
    }
}

static void download_state_set_progress(DownloadState *state, size_t downloaded, size_t total) {
    __atomic_store_n(&state->bytes_downloaded, downloaded, __ATOMIC_RELAXED);
    __atomic_store_n(&state->bytes_total, total, __ATOMIC_RELAXED);
}
#define MAX_REDIRECTS 5
#define MAX_RESUME_CHUNKS 50

/* Simple HTTP response parser */
typedef struct HttpResponse {
    int status_code;
    char *body;
    size_t body_len;
    size_t body_capacity;
    char location[8192];
    char cookies[4096];  /* Store cookies from response */
} HttpResponse;

/* Forward declarations */
static bool http_request_with_method_internal(const char *url, const char *method,
                                               const char *postData, size_t postDataLen,
                                               const char **custom_headers, size_t custom_header_count,
                                               HttpBuffer *outBuffer, int *outStatus,
                                               char *err, size_t errLen, const char *cookies,
                                               DownloadState *state,
                                               FILE *bodyStream, size_t *outTotalSize);
static bool http_request_with_method(const char *url, const char *method,
                                     const char *postData, size_t postDataLen,
                                     const char **custom_headers, size_t custom_header_count,
                                     HttpBuffer *outBuffer, int *outStatus,
                                     char *err, size_t errLen, const char *cookies,
                                     DownloadState *state,
                                     FILE *bodyStream);
static bool http_request_with_cookies(const char *url, HttpBuffer *outBuffer,
                                      char *err, size_t errLen, const char *cookies,
                                      DownloadState *state,
                                      FILE *bodyStream);
static bool http_request(const char *url, HttpBuffer *outBuffer,
                         char *err, size_t errLen,
                         DownloadState *state,
                         FILE *bodyStream);
static bool http_get_to_memory_resumable(const char *url, HttpBuffer *outBuffer,
                                         char *err, size_t errLen);

/* Split an absolute http(s) URL (WHATWG parsing) into the connect host
 * (IPv6 without brackets), the port (explicit or the scheme default) and the
 * request target (path + query, no fragment).  Optional outputs: *is_tls,
 * and host_hdr = the Host header value (host[:port] for a non-default port). */
static bool parse_url_ex(const char *url, char *host, size_t host_len,
                         char *path, size_t path_len, char *port, size_t port_len,
                         bool *is_tls, char *host_hdr, size_t host_hdr_len) {
    WUrl u;
    if (!url || wurl_parse(url, strlen(url), NULL, &u) != 0) return false;
    bool ok = false;
    bool tls = strcmp(u.scheme, "https") == 0 || strcmp(u.scheme, "wss") == 0;
    bool plain = strcmp(u.scheme, "http") == 0 || strcmp(u.scheme, "ws") == 0;
    if ((tls || plain) && u.host && u.host[0]) {
        const char *h = u.host;
        size_t hl = strlen(h);
        if (h[0] == '[' && hl >= 2 && h[hl - 1] == ']') { h++; hl -= 2; }
        if (hl < host_len) {
            memcpy(host, h, hl);
            host[hl] = '\0';
            snprintf(port, port_len, "%d", u.port >= 0 ? u.port : (tls ? 443 : 80));
            char *pn = wurl_pathname(&u), *se = wurl_search(&u);
            if (pn && se) {
                snprintf(path, path_len, "%s%s", pn[0] ? pn : "/", se);
                ok = true;
            }
            free(pn);
            free(se);
            if (ok && host_hdr && host_hdr_len) {
                char *hh = wurl_host(&u);
                snprintf(host_hdr, host_hdr_len, "%s", hh ? hh : host);
                free(hh);
            }
            if (is_tls) *is_tls = tls;
        }
    }
    wurl_free(&u);
    return ok;
}

static bool parse_url(const char *url, char *host, size_t host_len,
                      char *path, size_t path_len, char *port, size_t port_len) {
    return parse_url_ex(url, host, host_len, path, path_len, port, port_len, NULL, NULL, 0);
}

/* ============================================================================
 * Domain/path-scoped cookie jar
 * ============================================================================ */

typedef struct HttpCookie {
    char name[4100];    /* (name and value: 4096 bytes together at most) */
    char value[4100];
    char domain[256];
    char path[1024];
    time_t expires;   /* 0 = session cookie */
    bool http_only;
    bool secure;
    bool host_only;   /* true if no Domain attribute was given */
    int samesite;     /* 0 unset, 1 Lax, 2 Strict, 3 None */
    uint64_t created; /* (its creation, for the order cookies are listed in: kept when it is replaced) */
    struct HttpCookie *next;
} HttpCookie;
static uint64_t g_cookie_seq;

/* A jar: the process's, or (in the network process) one per site, chosen
 * per thread by http_cookie_jar_use. */
struct HttpCookieJar {
    HttpCookie *head;
    uint64_t version;           /* bumped by every Set-Cookie and document.cookie write */
};
static HttpCookieJar g_process_jar;
static __thread HttpCookieJar *t_jar;
#define g_cookie_jar ((t_jar ? t_jar : &g_process_jar)->head)
/* Requests may run on several threads (the script fetch pool): the jar is
 * guarded by a mutex and each thread builds its Cookie header in its own
 * buffer. */
static pthread_mutex_t g_cookie_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local char g_cookie_buffer[20000];

static void cookie_trim(char *s) {
    char *start = s;
    while (*start == ' ' || *start == '\t') start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[len - 1] = '\0';
        len--;
    }
}

static bool cookie_domain_match(const char *host, const char *domain, bool host_only) {
    if (host_only) return strcasecmp(host, domain) == 0;
    if (strcasecmp(host, domain) == 0) return true;
    size_t dl = strlen(domain);
    size_t hl = strlen(host);
    if (hl < dl) return false;
    if (strcasecmp(host + hl - dl, domain) != 0) return false;
    if (hl > dl && host[hl - dl - 1] != '.') return false;
    return true;
}

static bool cookie_path_match(const char *request_path, const char *cookie_path) {
    size_t pl = strlen(cookie_path);
    if (strncmp(request_path, cookie_path, pl) != 0) return false;
    if (cookie_path[pl - 1] == '/') return true;
    char next = request_path[pl];
    return next == '\0' || next == '/';
}

/* (RFC 6265bis 5.1.4 default-path: up to, not including, the path's last "/"; "/" when that is its first) */
static void cookie_default_path(const char *request_path, char *out, size_t out_len) {
    char pb[16384];
    snprintf(pb, sizeof pb, "%s", request_path);
    pb[strcspn(pb, "?#")] = 0;
    request_path = pb;
    const char *last_slash = strrchr(request_path, '/');
    if (!last_slash || last_slash == request_path || request_path[0] != '/') {
        strncpy(out, "/", out_len - 1);
    } else {
        size_t len = (size_t)(last_slash - request_path);
        if (len >= out_len) len = out_len - 1;
        memcpy(out, request_path, len);
        out[len] = '\0';
    }
    out[out_len - 1] = '\0';
}

static time_t cookie_parse_max_age(const char *val) {
    char *end = NULL;
    long ma = strtol(val, &end, 10);
    if (end == val) return 0;
    if (ma <= 0) return 1; /* in the past => delete */
    return time(NULL) + (time_t)ma;
}

/* An Expires date (RFC 6265 5.1.1, the cookie-date algorithm): tokens
 * split by delimiters, the first of each kind taken (time, day of month,
 * month, year), in any order and form ("Thu, 29-Apr-2027 01:10:12 GMT",
 * "Sun Nov  6 08:49:37 1994", ...).  Seconds since 1970 (UTC; at least 1),
 * or 0 when it does not parse. */
static time_t cookie_parse_expires(const char *val) {
    static const char months[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    int hour = -1, minute = 0, second = 0, day = -1, month = -1, year = -1;
    const char *p = val;
    while (*p) {
        /* delimiter: %x09 / %x20-2F / %x3B-40 / %x5B-60 / %x7B-7E */
        while (*p && !((*p >= '0' && *p <= ':') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                       (unsigned char)*p >= 0x7F || (*p >= 0 && *p < 0x09) || (*p > 0x09 && *p < 0x20)))
            p++;
        const char *t = p;
        while (*p && ((*p >= '0' && *p <= ':') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                      (unsigned char)*p >= 0x7F || (*p >= 0 && *p < 0x09) || (*p > 0x09 && *p < 0x20)))
            p++;
        size_t n = (size_t)(p - t);
        if (!n) continue;
        /* (each production: so many digits, then the token's end or a non-digit) */
        size_t d = 0;
        while (d < n && isdigit((unsigned char)t[d])) d++;
        if (hour < 0 && d >= 1 && d <= 2 && d < n && t[d] == ':') {
            int a, b, c;
            size_t e1 = d + 1, e2, e3;
            for (e2 = e1; e2 < n && isdigit((unsigned char)t[e2]); e2++) {}
            if (e2 - e1 >= 1 && e2 - e1 <= 2 && e2 < n && t[e2] == ':') {
                for (e3 = e2 + 1; e3 < n && isdigit((unsigned char)t[e3]); e3++) {}
                if (e3 - e2 - 1 >= 1 && e3 - e2 - 1 <= 2) {
                    a = atoi(t); b = atoi(t + e1); c = atoi(t + e2 + 1);
                    hour = a; minute = b; second = c;
                    continue;
                }
            }
        }
        if (day < 0 && d >= 1 && d <= 2) { day = atoi(t); continue; }
        if (month < 0 && n >= 3) {
            char m[4] = { (char)tolower((unsigned char)t[0]), (char)tolower((unsigned char)t[1]),
                          (char)tolower((unsigned char)t[2]), 0 };
            const char *f = strstr(months, m);
            if (f && (f - months) % 3 == 0) { month = (int)(f - months) / 3 + 1; continue; }
        }
        if (year < 0 && d >= 2 && d <= 4) { year = atoi(t); continue; }
    }
    if (year >= 70 && year <= 99) year += 1900;
    else if (year >= 0 && year <= 69) year += 2000;
    if (hour < 0 || day < 1 || day > 31 || month < 1 || year < 1601 || hour > 23 || minute > 59 || second > 59)
        return 0;
    /* days from 1970-01-01 (the civil-calendar formula) */
    int y = year - (month <= 2);
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097 + doe - 719468;
    long long t = days * 86400 + hour * 3600 + minute * 60 + second;
    return t > 0 ? (time_t)t : 1;   /* (before 1970: in the past, deleted) */
}

static void cookie_remove_expired(void) {
    time_t now = time(NULL);
    HttpCookie **pp = &g_cookie_jar;
    while (*pp) {
        HttpCookie *c = *pp;
        if (c->expires > 0 && c->expires <= now) {
            *pp = c->next;
            free(c);
        } else {
            pp = &c->next;
        }
    }
}

static __thread int t_set_ss;   /* (the request's context, for its response's Set-Cookie: cross-site ones set only SameSite=None) */
static void cookie_set_internal_unlocked(const char *url, const char *header, bool from_document) {
    char host[256] = {0}, path[16384] = {0}, port[8] = {0};
    if (!parse_url(url, host, sizeof(host), path, sizeof(path), port, sizeof(port))) return;

    char header_copy[12288];
    strncpy(header_copy, header, sizeof(header_copy) - 1);
    header_copy[sizeof(header_copy) - 1] = '\0';
    char *p = header_copy;
    cookie_trim(p);

    char *first_semi = strchr(p, ';');
    char nv[8400] = {0};
    if (first_semi) {
        size_t len = (size_t)(first_semi - p);
        if (len >= sizeof(nv)) len = sizeof(nv) - 1;
        memcpy(nv, p, len);
        nv[len] = '\0';
    } else {
        strncpy(nv, p, sizeof(nv) - 1);
    }
    cookie_trim(nv);

    /* (RFC 6265bis 5.7: no "=": a nameless cookie of that value; name and value trimmed, both empty or together over
     * 4096 bytes: ignored) */
    char name[4100] = {0}, value[4100] = {0};
    char *eq = strchr(nv, '=');
    if (eq) {
        *eq = '\0';
        if (strlen(nv) > 4096 || strlen(eq + 1) > 4096) return;
        strcpy(name, nv);
        strcpy(value, eq + 1);
        cookie_trim(name);
        cookie_trim(value);
    } else {
        if (strlen(nv) > 4096) return;
        strcpy(value, nv);
    }
    bool nameless_empty = !name[0] && !value[0];   /* (only to expire one: the Cookie Store API's delete of a nameless one) */
    if (strlen(name) + strlen(value) > 4096) return;

    char domain[256] = {0};
    char path_attr[1024] = {0};
    time_t expires = 0;
    bool has_max_age = false;
    bool secure = false, http_only = false;
    bool has_domain = false, has_path = false;
    int samesite = 0;

    char *attr_start = first_semi ? first_semi + 1 : NULL;
    while (attr_start && *attr_start) {
        char *next_semi = strchr(attr_start, ';');
        if (next_semi) *next_semi = '\0';
        cookie_trim(attr_start);
        char *aeq = strchr(attr_start, '=');
        char attr_name[128] = {0}, attr_val[1024] = {0};
        if (aeq) {
            *aeq = '\0';
            strncpy(attr_name, attr_start, sizeof(attr_name) - 1);
            strncpy(attr_val, aeq + 1, sizeof(attr_val) - 1);
            cookie_trim(attr_val);
        } else {
            strncpy(attr_name, attr_start, sizeof(attr_name) - 1);
        }
        cookie_trim(attr_name);

        if (strcasecmp(attr_name, "Domain") == 0 && attr_val[0]) {
            has_domain = true;
            if (attr_val[0] == '.') memmove(attr_val, attr_val + 1, strlen(attr_val));
            strncpy(domain, attr_val, sizeof(domain) - 1);
        } else if (strcasecmp(attr_name, "Path") == 0 && attr_val[0]) {
            has_path = true;
            strncpy(path_attr, attr_val, sizeof(path_attr) - 1);
        } else if (strcasecmp(attr_name, "Max-Age") == 0) {
            expires = cookie_parse_max_age(attr_val);
            has_max_age = true;
        } else if (strcasecmp(attr_name, "Expires") == 0) {
            time_t e = cookie_parse_expires(attr_val);
            if (e && !has_max_age) expires = e;       /* (Max-Age wins, wherever it is) */
        } else if (strcasecmp(attr_name, "Secure") == 0) {
            secure = true;
        } else if (strcasecmp(attr_name, "HttpOnly") == 0) {
            if (from_document) return;      /* (RFC 6265bis 5.7 step 21: script may not set one) */
            http_only = true;
        } else if (strcasecmp(attr_name, "SameSite") == 0) {
            samesite = !strcasecmp(attr_val, "Strict") ? 2 : !strcasecmp(attr_val, "Lax") ? 1 : !strcasecmp(attr_val, "None") ? 3 : 0;
            /* (an unknown value: as none given, Lax by default) */
        }
        if (!next_semi) break;
        attr_start = next_semi + 1;
    }

    /* (RFC 6265bis 5.7 steps 14-20: a Secure cookie only from a secure URL; the name's prefixes and what they ask) */
    {
        bool secure_url = !strncasecmp(url, "https://", 8) || !strncasecmp(url, "wss://", 6);
        if (secure && !secure_url) return;
        const char *pn = name[0] ? name : value;    /* (a nameless cookie: its value may not look like a prefix either) */
        bool p_secure = !strncasecmp(pn, "__Secure-", 9), p_host = !strncasecmp(pn, "__Host-", 7);
        bool p_http = !strncasecmp(pn, "__Http-", 7), p_hosthttp = !strncasecmp(pn, "__Host-Http-", 12);
        if (!name[0] && (p_secure || p_host || p_http)) return;
        if ((p_secure || p_host || p_http) && (!secure || !secure_url)) return;
        if (p_host && (has_domain || !has_path || strcmp(path_attr, "/"))) return;
        if ((p_http || p_hosthttp) && (from_document || !http_only)) return;
    }
    /* (a Domain of one label, a top-level domain, other than the host itself: a public suffix, ignored, RFC 6265bis 5.7 step 9) */
    if (has_domain && !strchr(domain, '.') && strcasecmp(domain, host)) return;
    char cookie_domain[256] = {0};
    bool host_only_flag;
    if (has_domain) {
        strncpy(cookie_domain, domain, sizeof(cookie_domain) - 1);
        cookie_domain[sizeof(cookie_domain) - 1] = '\0';
        host_only_flag = false;
        if (from_document) {
            /* document.cookie may only set a domain that is a suffix of the host. */
            if (!cookie_domain_match(host, cookie_domain, false)) return;
        }
    } else {
        strncpy(cookie_domain, host, sizeof(cookie_domain) - 1);
        host_only_flag = true;
    }

    char cookie_path[1024] = {0};
    if (has_path) {
        strncpy(cookie_path, path_attr, sizeof(cookie_path) - 1);
        cookie_path[sizeof(cookie_path) - 1] = '\0';
    } else {
        cookie_default_path(path, cookie_path, sizeof(cookie_path));
    }

    cookie_remove_expired();
    /* (an expiry at most 400 days on, RFC 6265bis 5.6.1-2) */
    if (expires > 0 && expires > time(NULL) + 400 * 86400) expires = time(NULL) + 400 * 86400;
    if (nameless_empty && !(expires > 0 && expires <= time(NULL))) return;
    /* (SameSite=None without Secure: ignored, RFC 6265bis 5.7 step 18) */
    if (samesite == 3 && !secure) return;
    /* (from a cross-site request's response: only a SameSite=None one, RFC 6265bis 5.7 step 19) */
    if (!from_document && t_set_ss >= 2 && samesite != 3) return;

    /* (the one it replaces: same name, domain, host-only flag and path, RFC 6265bis 5.7 step 23; an HttpOnly one not from
     * script) */
    for (HttpCookie *o = g_cookie_jar; o; o = o->next)
        if (strcmp(o->name, name) == 0 && strcasecmp(o->domain, cookie_domain) == 0 && o->host_only == host_only_flag &&
            strcmp(o->path, cookie_path) == 0 && o->http_only && from_document) return;

    /* If the cookie is already expired, delete it instead of storing. */
    if (expires > 0 && expires <= time(NULL)) {
        HttpCookie **pp = &g_cookie_jar;
        while (*pp) {
            HttpCookie *c = *pp;
            if (strcmp(c->name, name) == 0 && c->host_only == host_only_flag &&
                strcasecmp(c->domain, cookie_domain) == 0 &&
                strcmp(c->path, cookie_path) == 0) {
                *pp = c->next;
                free(c);
                return;
            }
            pp = &c->next;
        }
        return;
    }

    /* Update existing cookie if same name/domain/path. */
    HttpCookie *c = g_cookie_jar;
    while (c) {
        if (strcmp(c->name, name) == 0 && c->host_only == host_only_flag &&
            strcasecmp(c->domain, cookie_domain) == 0 &&
            strcmp(c->path, cookie_path) == 0) {
            strncpy(c->value, value, sizeof(c->value) - 1);
            c->value[sizeof(c->value) - 1] = 0;
            c->samesite = samesite;
            c->expires = expires;
            c->secure = secure;
            c->http_only = http_only;
            c->host_only = host_only_flag;
            return;
        }
        c = c->next;
    }

    HttpCookie *newc = (HttpCookie*)calloc(1, sizeof(HttpCookie));
    if (!newc) return;
    strncpy(newc->name, name, sizeof(newc->name) - 1);
    strncpy(newc->value, value, sizeof(newc->value) - 1);
    strncpy(newc->domain, cookie_domain, sizeof(newc->domain) - 1);
    strncpy(newc->path, cookie_path, sizeof(newc->path) - 1);
    newc->expires = expires;
    newc->secure = secure;
    newc->http_only = http_only;
    newc->host_only = host_only_flag;
    newc->samesite = samesite;
    newc->created = ++g_cookie_seq;
    newc->next = g_cookie_jar;
    g_cookie_jar = newc;
}

static void cookie_set_internal(const char *url, const char *header, bool from_document) {
    /* (RFC 6265bis 5.6 step 1: a control character other than tab, anywhere: the whole cookie ignored) */
    for (const unsigned char *p = (const unsigned char *)header; *p; p++)
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f) return;
    pthread_mutex_lock(&g_cookie_mutex);
    cookie_set_internal_unlocked(url, header, from_document);
    (t_jar ? t_jar : &g_process_jar)->version++;
    pthread_mutex_unlock(&g_cookie_mutex);
}

/* A process that fetches through another (a tab, SANDBOX_DESIGN.md
 * section 2.4): requests and document.cookie go to g_remote, and the
 * network code refuses to run. */
static const HttpRemote *g_remote;

static const HttpWsRemote *g_ws_remote;
static volatile int g_ws_live;
static volatile double g_ws_last;      /* (wall ms of the sockets' last open, send or event) */
static double wall_ms(void);
void http_ws_touch(void) { g_ws_last = wall_ms(); }
void http_ws_live_add(int d) { __atomic_add_fetch(&g_ws_live, d, __ATOMIC_SEQ_CST); http_ws_touch(); }
int http_ws_live(void) { return __atomic_load_n(&g_ws_live, __ATOMIC_SEQ_CST); }
/* (open sockets as pending work only while they were busy lately: one left open and quiet holds no clock back) */
int http_ws_pending(void) { int n = http_ws_live(); return n > 0 && wall_ms() - g_ws_last < 1500.0 ? n : 0; }
void http_set_ws_remote(const HttpWsRemote *ws) { g_ws_remote = ws; }
const HttpWsRemote *http_ws_remote(void) { return g_ws_remote; }
void http_set_remote(const HttpRemote *remote) {
    g_remote = remote;
}

static __thread HttpRequestContext t_req_ctx;
static __thread char t_last_url[8192];

void http_request_context_set(int mode, const char *initiator) {
    t_req_ctx.mode = mode;
    snprintf(t_req_ctx.initiator, sizeof(t_req_ctx.initiator), "%s", initiator ? initiator : "");
}

void http_request_context_get(HttpRequestContext *out) {
    *out = t_req_ctx;
}

const char *http_last_url(void) {
    return t_last_url;
}

static __thread char t_last_type[128];

const char *http_last_content_type(void) {
    return t_last_type;
}

/* (the response's Content-Language, its first tag; and the document's, kept from its own response) */
static __thread char t_last_lang[64];
static __thread char t_last_charset[64];   /* (the Content-Type's charset parameter, as written) */
const char *http_last_content_charset(void) { return t_last_charset; }
static char g_doc_lang[64];
const char *http_last_content_language(void) { return t_last_lang; }
const char *http_doc_language(void) { return g_doc_lang; }
void http_set_doc_language(const char *l) { snprintf(g_doc_lang, sizeof g_doc_lang, "%s", l ? l : ""); }

/* (from another process: "type", or "type<TAB>language") */
void http_set_last_content_type(const char *type) {
    snprintf(t_last_type, sizeof(t_last_type), "%s", type ? type : "");
    char *tb = strchr(t_last_type, '\t');
    t_last_lang[0] = 0;
    t_last_charset[0] = 0;
    if (tb) {
        *tb = 0;
        char *tb2 = strchr(tb + 1, '\t');
        if (tb2) { *tb2 = 0; snprintf(t_last_charset, sizeof t_last_charset, "%s", tb2 + 1); }
        snprintf(t_last_lang, sizeof t_last_lang, "%s", tb + 1);
    }
}

/* t_last_type from a response's header block. */
/* (the last response's header block, as noted with its content type: a streamed page's, before its body is observed) */
static __thread char *t_last_headers;
static __thread size_t t_last_headers_n;
const char *http_last_headers(size_t *n) { *n = t_last_headers ? t_last_headers_n : 0; return t_last_headers; }
/* (from another process: proc/tab_main.c) */
void http_set_last_headers(const char *h, size_t n) {
    free(t_last_headers);
    t_last_headers = (char *)malloc(n + 1);
    if (t_last_headers) { memcpy(t_last_headers, h, n); t_last_headers[n] = 0; t_last_headers_n = n; }
}
static void note_content_type(const char *hdrs, size_t len) {
    free(t_last_headers);
    t_last_headers = (char *)malloc(len + 1);
    if (t_last_headers) { memcpy(t_last_headers, hdrs, len); t_last_headers[len] = 0; t_last_headers_n = len; }
    t_last_type[0] = 0;
    t_last_lang[0] = 0;
    t_last_charset[0] = 0;
    for (size_t i = 0; i + 17 <= len; i++) {
        if ((i && hdrs[i - 1] != '\n') || strncasecmp(hdrs + i, "content-language:", 17)) continue;
        const char *p = hdrs + i + 17, *e = hdrs + len;
        while (p < e && (*p == ' ' || *p == '\t')) p++;
        size_t n = 0;
        while (p + n < e && (isalnum((unsigned char)p[n]) || p[n] == '-') && n + 1 < sizeof t_last_lang) { t_last_lang[n] = p[n]; n++; }
        t_last_lang[n] = 0;
        break;
    }
    for (size_t i = 0; i + 13 <= len; i++) {
        if ((i && hdrs[i - 1] != '\n') || strncasecmp(hdrs + i, "content-type:", 13)) continue;
        const char *p = hdrs + i + 13, *e = hdrs + len;
        while (p < e && (*p == ' ' || *p == '\t')) p++;
        size_t n = 0;
        while (p + n < e && p[n] != ';' && p[n] != '\r' && p[n] != '\n' && p[n] != ' ' && n + 1 < sizeof t_last_type) {
            t_last_type[n] = (char)(p[n] >= 'A' && p[n] <= 'Z' ? p[n] + 32 : p[n]);
            n++;
        }
        t_last_type[n] = 0;
        /* (its charset parameter) */
        const char *le = p;
        while (le < e && *le != '\r' && *le != '\n') le++;
        for (const char *q = p + n; q + 8 <= le; q++) {
            if (strncasecmp(q, "charset=", 8)) continue;
            const char *v = q + 8;
            size_t l = 0;
            if (v < le && *v == '"') { v++; while (v + l < le && v[l] != '"') l++; }
            else while (v + l < le && v[l] != ';' && v[l] != ' ' && v[l] != '\t') l++;
            if (l >= sizeof t_last_charset) l = sizeof t_last_charset - 1;
            memcpy(t_last_charset, v, l);
            t_last_charset[l] = 0;
            break;
        }
        return;
    }
}

void http_set_last_url(const char *url) {
    snprintf(t_last_url, sizeof(t_last_url), "%s", url ? url : "");
}

#define HTTP_REDIRECTS_MAX 20
static __thread int t_redirects;            /* hops followed so far in this request */
static __thread char t_hop_ref[2100];       /* (the referrer as the last hop left it, "" none: a redirect can only strip it further) */
static int fetch_site_rank(const char *origin, const char *url);
static bool url_trustworthy(const char *url);
static __thread int t_fetch_rank;
static __thread int t_err_status;      /* (an error response's status, its headers gone: Resource Timing's) */
static __thread char t_err_acao[320];   /* (an error response's Access-Control-Allow-Origin: its headers go, Resource Timing's status needs it) */           /* (Fetch Metadata: the worst site of the hops so far) */
static __thread HttpRedirectFilter t_redirect_filter;
static __thread void *t_redirect_filter_user;

void http_set_redirect_filter(HttpRedirectFilter filter, void *user) {
    t_redirect_filter = filter;
    t_redirect_filter_user = user;
}

void http_cookie_set_for_request(const char *url, const char *set_cookie_header) {
    if (!url || !set_cookie_header || g_remote) return;
    cookie_set_internal(url, set_cookie_header, false);
}

/* (document.cookie through the network process, kept: what this process did
 * since that could change it (a document.cookie set, a response, which may
 * set cookies) starts it afresh, and so does a second gone by (another tab's
 * changes, an expiry, a response read elsewhere); a page reading it many
 * times a task (YouTube's watch page, ~40 ms of round trips while loading)
 * asks once.  Was 100 ms: YouTube's home page still spent ~95 ms on round
 * trips; a fetch's response that sets cookies says so (http_doc_cookies_changed)) */
static atomic_ulong g_doc_cookie_gen;
static _Thread_local struct { char url[2048]; char *val; unsigned long gen; uint64_t at_ms; bool ok; } t_doc_cookies[2];
/* (one for document.cookie, one for the Cookie Store's detailed list ("cyber-detail:"): a page reading both
 * in turn (YouTube's watch page) went to the network process for each) */
static uint64_t doc_cookie_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void http_doc_cookies_changed(void) { atomic_fetch_add(&g_doc_cookie_gen, 1); }
/* (what this process knows changed the jar: its writes, responses that set cookies) */
unsigned long http_doc_cookie_gen(void) { return atomic_load(&g_doc_cookie_gen); }

/* (raw response headers that set a cookie) */
bool http_headers_set_cookie(const char *h, size_t n) {
    for (size_t i = 0; h && i + 11 <= n; i++)
        if ((i == 0 || h[i - 1] == '\n') && (h[i] == 's' || h[i] == 'S') && !strncasecmp(h + i, "set-cookie", 10) &&
            (h[i + 10] == ':' || h[i + 10] == '2')) return true;
    return false;
}

void http_cookie_set_for_document(const char *url, const char *cookie_line) {
    if (!url || !cookie_line) return;
    atomic_fetch_add(&g_doc_cookie_gen, 1);
    if (g_remote) { g_remote->cookie_set_for_document(url, cookie_line); atomic_fetch_add(&g_doc_cookie_gen, 1); return; }
    cookie_set_internal(url, cookie_line, true);
}

/* (SameSite, RFC 6265bis 5.2: the tab's site, whose requests these are (net_main.c http_cookie_site), and the
 * request's context: 0 same-site, 1 a cross-site top-level navigation by a safe method (Lax ones go, Strict not),
 * 2 cross-site (only SameSite=None ones); a cookie without SameSite counts as Lax) */
static bool url_parts(const char *u, char *scheme, size_t sc, char *host, size_t hc, int *port);
static const char *site_of(const char *host);
static __thread char t_cookie_site[256];
static __thread int t_cookie_ss;
void http_cookie_site(const char *site) { snprintf(t_cookie_site, sizeof t_cookie_site, "%s", site ? site : ""); }
static const char* cookie_build_string_unlocked(const char *url, bool for_http) {
    /* ("cyber-detail:" before the URL: every field of each, for the Cookie Store API, cookie_store.js: records split by
     * 0x1e, fields by 0x1f: name value domain path expires secure host-only samesite) */
    bool detail = !strncmp(url, "cyber-detail:", 13);
    if (detail) url += 13;
    char host[256] = {0}, path[16384] = {0}, port[8] = {0};
    if (!parse_url(url, host, sizeof(host), path, sizeof(path), port, sizeof(port))) return NULL;
    bool is_https = (strncasecmp(url, "https://", 8) == 0);
    time_t now = time(NULL);

    cookie_remove_expired();

    HttpCookie *matches[256];
    int count = 0;
    for (HttpCookie *c = g_cookie_jar; c && count < 256; c = c->next) {
        if (c->expires > 0 && c->expires <= now) continue;
        if (c->secure && !is_https) continue;
        if (!for_http && c->http_only) continue;
        if (!cookie_domain_match(host, c->domain, c->host_only)) continue;
        if (!cookie_path_match(path, c->path)) continue;
        if (for_http && !detail && t_cookie_ss) {
            if (c->samesite == 2) continue;
            if (t_cookie_ss >= 2 && c->samesite != 3) continue;
        }
        matches[count++] = c;
    }

    /* Sort by path length descending (longest first), then by creation (earliest first). */
    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j < count; j++) {
            size_t li = strlen(matches[i]->path), lj = strlen(matches[j]->path);
            if (lj > li || (lj == li && matches[j]->created < matches[i]->created)) {
                HttpCookie *tmp = matches[i];
                matches[i] = matches[j];
                matches[j] = tmp;
            }
        }
    }

    g_cookie_buffer[0] = '\0';
    size_t len = 0;
    if (detail) {
        for (int i = 0; i < count; i++) {
            const HttpCookie *c = matches[i];
            int w = snprintf(g_cookie_buffer + len, sizeof(g_cookie_buffer) - len, "%s%s\x1f%s\x1f%s\x1f%s\x1f%lld\x1f%d\x1f%d\x1f%d",
                             len ? "\x1e" : "", c->name, c->value, c->domain, c->path, (long long)c->expires, c->secure,
                             c->host_only, c->samesite);
            if (w < 0 || len + (size_t)w >= sizeof(g_cookie_buffer)) { g_cookie_buffer[len] = 0; break; }
            len += (size_t)w;
        }
        return g_cookie_buffer[0] ? g_cookie_buffer : NULL;
    }
    for (int i = 0; i < count; i++) {
        if (len > 0) {
            strncat(g_cookie_buffer, "; ", sizeof(g_cookie_buffer) - len - 1);
            len += 2;
        }
        size_t nl = strlen(matches[i]->name);
        size_t vl = strlen(matches[i]->value);
        if (len + nl + 1 + vl >= sizeof(g_cookie_buffer)) break;
        if (len > 0) {
            /* already added separator above */
        }
        /* (a nameless cookie: its value alone) */
        if (nl) {
            strncat(g_cookie_buffer, matches[i]->name, sizeof(g_cookie_buffer) - len - 1);
            len += nl;
            strncat(g_cookie_buffer, "=", sizeof(g_cookie_buffer) - len - 1);
            len += 1;
        }
        strncat(g_cookie_buffer, matches[i]->value, sizeof(g_cookie_buffer) - len - 1);
        len += vl;
    }
    return g_cookie_buffer[0] ? g_cookie_buffer : NULL;
}

static const char* cookie_build_string(const char *url, bool for_http) {
    pthread_mutex_lock(&g_cookie_mutex);
    const char *r = cookie_build_string_unlocked(url, for_http);
    pthread_mutex_unlock(&g_cookie_mutex);
    return r;
}

const char* http_cookie_get_for_request(const char *url) {
    /* Through the network process: it adds the cookies (HttpOnly ones
     * never reach this process). */
    if (!url || g_remote) return NULL;
    return cookie_build_string(url, true);
}

const char* http_cookie_get_for_document(const char *url) {
    if (!url) return NULL;
    if (g_remote) {
        unsigned long gen = atomic_load(&g_doc_cookie_gen);
        uint64_t now = doc_cookie_now_ms();
#define t_doc_cookie t_doc_cookies[strncmp(url, "cyber-detail:", 13) == 0]
        if (t_doc_cookie.ok && t_doc_cookie.gen == gen && now - t_doc_cookie.at_ms < 1000 && !strcmp(t_doc_cookie.url, url)) {
            snprintf(g_cookie_buffer, sizeof(g_cookie_buffer), "%s", t_doc_cookie.val ? t_doc_cookie.val : "");
            return g_cookie_buffer[0] ? g_cookie_buffer : NULL;
        }
        char *s = g_remote->cookie_get_for_document(url);
        free(t_doc_cookie.val);
        t_doc_cookie.val = s ? strdup(s) : NULL;
        t_doc_cookie.ok = strlen(url) < sizeof t_doc_cookie.url;
        if (t_doc_cookie.ok) memcpy(t_doc_cookie.url, url, strlen(url) + 1);
        t_doc_cookie.gen = gen;
        t_doc_cookie.at_ms = now;
        if (!s) return NULL;
        snprintf(g_cookie_buffer, sizeof(g_cookie_buffer), "%s", s);
        free(s);
        return g_cookie_buffer[0] ? g_cookie_buffer : NULL;
#undef t_doc_cookie
    }
    return cookie_build_string(url, false);
}

HttpCookieJar *http_cookie_jar_new(void) {
    return (HttpCookieJar *)calloc(1, sizeof(HttpCookieJar));
}

void http_cookie_jar_use(HttpCookieJar *jar) {
    t_jar = jar;
}

uint64_t http_cookie_jar_version(HttpCookieJar *jar) {
    pthread_mutex_lock(&g_cookie_mutex);
    uint64_t v = jar->version;
    pthread_mutex_unlock(&g_cookie_mutex);
    return v;
}

/* One line per persistent cookie: name, value, domain, path, expires and
 * flags (h HttpOnly, s Secure, o host-only), tab-separated. */
char *http_cookie_jar_save(HttpCookieJar *jar, size_t *len) {
    pthread_mutex_lock(&g_cookie_mutex);
    size_t cap = 1, n = 0;
    for (HttpCookie *c = jar->head; c; c = c->next) cap += sizeof(*c) + 64;
    char *out = (char *)malloc(cap);
    time_t now = time(NULL);
    for (HttpCookie *c = jar->head; out && c; c = c->next) {
        if (c->expires <= now) continue;            /* session or expired: not kept */
        if (strpbrk(c->name, "\t\n") || strpbrk(c->value, "\t\n") || strpbrk(c->domain, "\t\n") || strpbrk(c->path, "\t\n"))
            continue;
        n += (size_t)snprintf(out + n, cap - n, "%s\t%s\t%s\t%s\t%lld\t%s%s%s\n", c->name, c->value, c->domain,
                              c->path, (long long)c->expires, c->http_only ? "h" : "", c->secure ? "s" : "",
                              c->host_only ? "o" : "");
    }
    if (out) out[n] = 0;
    pthread_mutex_unlock(&g_cookie_mutex);
    *len = out ? n : 0;
    return out;
}

void http_cookie_jar_load(HttpCookieJar *jar, const char *data, size_t len) {
    pthread_mutex_lock(&g_cookie_mutex);
    time_t now = time(NULL);
    const char *p = data, *end = data + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        char line[sizeof(HttpCookie)];
        size_t ln = (size_t)(eol - p);
        if (ln < sizeof(line)) {
            memcpy(line, p, ln);
            line[ln] = 0;
            char *f[6];
            int nf = 0;
            for (char *q = line; nf < 6; ) {
                f[nf++] = q;
                char *t = strchr(q, '\t');
                if (!t) break;
                *t = 0;
                q = t + 1;
            }
            long long exp = nf == 6 ? atoll(f[4]) : 0;
            if (nf == 6 && (f[0][0] || f[1][0]) && exp > now && strlen(f[0]) < 4100 && strlen(f[1]) < 4100 &&
                strlen(f[2]) < 256 && strlen(f[3]) < 1024) {
                HttpCookie *c = (HttpCookie *)calloc(1, sizeof(HttpCookie));
                if (c) {
                    strcpy(c->name, f[0]);
                    strcpy(c->value, f[1]);
                    strcpy(c->domain, f[2]);
                    strcpy(c->path, f[3]);
                    c->expires = (time_t)exp;
                    c->http_only = strchr(f[5], 'h') != NULL;
                    c->secure = strchr(f[5], 's') != NULL;
                    c->host_only = strchr(f[5], 'o') != NULL;
                    c->created = ++g_cookie_seq;
                    c->next = jar->head;
                    jar->head = c;
                }
            }
        }
        p = eol + 1;
    }
    pthread_mutex_unlock(&g_cookie_mutex);
}

void http_cookie_clear(void) {
    pthread_mutex_lock(&g_cookie_mutex);
    HttpCookie *c = g_cookie_jar;
    while (c) {
        HttpCookie *next = c->next;
        free(c);
        c = next;
    }
    g_cookie_jar = NULL;
    g_cookie_buffer[0] = '\0';
    pthread_mutex_unlock(&g_cookie_mutex);
}


/* Find the value of response header `name` (e.g. "location:") at or after
 * `from`, within the header block [data, hdr_end).  Header names are
 * case-insensitive (RFC 9110 5.1); servers such as Wikipedia send them in
 * lower case.  Returns a pointer to the value (leading blanks skipped) or
 * NULL. */
static char *find_response_header(char *data, char *from, const char *hdr_end, const char *name) {
    size_t nlen = strlen(name);
    for (char *p = from; p && p < hdr_end; ) {
        if ((p == data || p[-1] == '\n') && (size_t)(hdr_end - p) >= nlen &&
            strncasecmp(p, name, nlen) == 0) {
            p += nlen;
            while (p < hdr_end && (*p == ' ' || *p == '\t')) p++;
            return p;
        }
        char *nl = memchr(p, '\n', (size_t)(hdr_end - p));
        p = nl ? nl + 1 : NULL;
    }
    return NULL;
}

static size_t parse_content_length_from_headers(const char *data, size_t data_len) {
    const char *p = data;
    const char *end = data + data_len;
    while (p < end) {
        if ((p == data || p[-1] == '\n') &&
            strncasecmp(p, "content-length:", 15) == 0) {
            const char *val = p + 15;
            while (val < end && (*val == ' ' || *val == '\t')) val++;
            size_t len = 0;
            while (val < end && *val >= '0' && *val <= '9') {
                len = len * 10 + (size_t)(*val - '0');
                val++;
            }
            return len;
        }
        p++;
    }
    return 0;
}

/* Fetch "extract a length": every Content-Length header's values (comma-separated, white space around each stripped)
 * must be one and the same; 1 and *out that, all digits; 0 none (or not digits: no length); -1 they differ, a network
 * error. */
static int cl_extract(const char *data, size_t data_len, size_t *out) {
    const char *p = data, *end = data + data_len, *cand = NULL;
    size_t cand_n = 0;
    bool any = false;
    while (p < end) {
        if ((p == data || p[-1] == '\n') && end - p >= 15 && strncasecmp(p, "content-length:", 15) == 0) {
            const char *v = p + 15, *le = v;
            while (le < end && *le != '\r' && *le != '\n') le++;
            /* (each value of the list) */
            const char *q = v;
            for (;;) {
                const char *c = q;
                while (c < le && *c != ',') c++;
                const char *a = q, *b = c;
                while (a < b && (*a == ' ' || *a == '\t')) a++;
                while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
                if (!any) { cand = a; cand_n = (size_t)(b - a); any = true; }
                else if ((size_t)(b - a) != cand_n || memcmp(a, cand, cand_n)) return -1;
                if (c >= le) break;
                q = c + 1;
            }
            p = le;
            continue;
        }
        p++;
    }
    if (!any || !cand_n) return 0;
    size_t len = 0;
    for (size_t i = 0; i < cand_n; i++) {
        if (cand[i] < '0' || cand[i] > '9') return 0;
        len = len * 10 + (size_t)(cand[i] - '0');
    }
    *out = len;
    return 1;
}

/* (RFC 9112's response header section, as browsers take it: a status line "HTTP/d.d SP ddd [SP reason]" (the reason
 * SP, HTAB, VCHAR but ':', obs-text), then field lines "token:value" (the value no NUL); a line ends at LF, an optional
 * CR before it; a bare CR, a NUL, a line that starts with white space or has no colon after a token: invalid, a network
 * error) */
static bool h1_tchar(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c && strchr("!#$%&'*+-.^_`|~", c));
}
static bool h1_header_valid(const char *h, size_t n) {
    size_t i = 0;
    int line = 0;
    while (i < n) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        size_t le = e;
        if (le > i && h[le - 1] == '\r') le--;
        if (le == i) return line > 0;           /* (the empty line: the end of the section) */
        /* (a NUL anywhere, a bare CR before a field's colon: invalid; one in a field value is taken as SP, RFC 9110 5.5) */
        bool in_value_ = false;
        for (size_t k = i; k < le; k++) {
            if (h[k] == 0) return false;
            if (line > 0 && h[k] == ':') in_value_ = true;
            if (h[k] == '\r' && !in_value_) return false;
        }
        if (line == 0) {
            const unsigned char *p = (const unsigned char *)h + i;
            size_t L = le - i;
            if (L < 12 || memcmp(p, "HTTP/", 5) || p[5] < '0' || p[5] > '9' || p[6] != '.' || p[7] < '0' || p[7] > '9' || p[8] != ' ' ||
                p[9] < '0' || p[9] > '9' || p[10] < '0' || p[10] > '9' || p[11] < '0' || p[11] > '9') return false;
            if (L > 12) {
                if (p[12] != ' ') return false;
                for (size_t k = 13; k < L; k++) if (p[k] == ':' || (p[k] < 0x20 && p[k] != '\t') || p[k] == 0x7f) return false;
            }
        } else {
            /* (white space before the first field line: invalid; a later one, an obsolete fold, kept as it was) */
            if (h[i] == ' ' || h[i] == '\t') { if (line == 1) return false; line++; i = e + 1; continue; }
            size_t k = i;
            while (k < le && h1_tchar((unsigned char)h[k])) k++;
            if (k == i || k >= le || h[k] != ':') return false;
        }
        line++;
        i = e + 1;
    }
    return true;
}

static size_t parse_content_range_total_size(const char *data, size_t data_len) {
    const char *p = data;
    const char *end = data + data_len;
    while (p < end) {
        if ((p == data || p[-1] == '\n') &&
            strncasecmp(p, "content-range:", 14) == 0) {
            const char *val = p + 14;
            while (val < end && (*val == ' ' || *val == '\t')) val++;
            /* Format: bytes X-Y/Z  or  bytes X-Y/* */
            const char *slash = NULL;
            for (const char *q = val; q < end && *q != '\r' && *q != '\n'; q++) {
                if (*q == '/') slash = q;
            }
            if (slash && slash + 1 < end) {
                if (slash[1] == '*') return 0; /* unknown total */
                size_t total = 0;
                const char *num = slash + 1;
                while (num < end && *num >= '0' && *num <= '9') {
                    total = total * 10 + (size_t)(*num - '0');
                    num++;
                }
                return total;
            }
        }
        p++;
    }
    return 0;
}

/* Content codings (RFC 9110 section 8.4.1): requests made into memory
 * accept gzip, deflate and br; the body is decoded here, as a browser does
 * before handing it to the page. The inflater is stb_image's (implemented in
 * image_cache.c), Brotli the bundled decoder. */
static int64_t g_coded_responses, g_coded_bytes, g_decoded_bytes;   /* for http_net_log_stats */

extern char *stbi_zlib_decode_malloc_guesssize_headerflag(const char *buffer, int len, int initial_size,
                                                          int *outlen, int parse_header);

static char *http_gunzip(const char *p, size_t n, size_t *out_len) {
    /* RFC 1952 member header, then raw deflate. */
    if (n < 18 || (unsigned char)p[0] != 0x1f || (unsigned char)p[1] != 0x8b || p[2] != 8) return NULL;
    unsigned char flg = (unsigned char)p[3];
    size_t i = 10;
    if (flg & 4) {                                  /* FEXTRA */
        if (i + 2 > n) return NULL;
        i += 2 + ((unsigned char)p[i] | ((size_t)(unsigned char)p[i + 1] << 8));
    }
    if (flg & 8) { while (i < n && p[i]) i++; i++; }   /* FNAME */
    if (flg & 16) { while (i < n && p[i]) i++; i++; }  /* FCOMMENT */
    if (flg & 2) i += 2;                               /* FHCRC */
    if (i >= n || n - i > 0x7fffffff) return NULL;
    int guess = (int)((n - i) * 4 < 0x7fffffff ? (n - i) * 4 + 1024 : 0x7fffffff);
    int len = 0;
    char *out = stbi_zlib_decode_malloc_guesssize_headerflag(p + i, (int)(n - i), guess, &len, 0);
    if (!out) return NULL;
    *out_len = (size_t)len;
    return out;
}

static char *http_inflate(const char *p, size_t n, size_t *out_len) {
    /* "deflate" is the zlib format (RFC 1950); some servers send raw deflate. */
    if (n > 0x7fffffff) return NULL;
    int guess = (int)(n * 4 < 0x7fffffff ? n * 4 + 1024 : 0x7fffffff);
    int len = 0;
    char *out = stbi_zlib_decode_malloc_guesssize_headerflag(p, (int)n, guess, &len, 1);
    if (!out) out = stbi_zlib_decode_malloc_guesssize_headerflag(p, (int)n, guess, &len, 0);
    if (!out) return NULL;
    *out_len = (size_t)len;
    return out;
}

/* (a brotli stream's decoding for compression.js: 0 done (*used: the bytes it took), 1 it needs more, 2 not brotli) */
int http_brotli_decode(const uint8_t *p, size_t n, uint8_t **out, size_t *out_len, size_t *used) {
    *out = NULL; *out_len = 0; *used = 0;
    BrotliDecoderState *s = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    if (!s) return 2;
    size_t cap = n * 4 + 4096, len = 0;
    uint8_t *o = (uint8_t *)malloc(cap);
    const uint8_t *in = p;
    size_t avail_in = n;
    BrotliDecoderResult r = BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
    while (o && r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
        if (len == cap) {
            uint8_t *g = (uint8_t *)realloc(o, cap * 2);
            if (!g) { free(o); o = NULL; break; }
            o = g;
            cap *= 2;
        }
        size_t avail_out = cap - len;
        uint8_t *next_out = o + len;
        r = BrotliDecoderDecompressStream(s, &avail_in, &in, &avail_out, &next_out, NULL);
        len = cap - avail_out;
    }
    BrotliDecoderDestroyInstance(s);
    if (!o) return 2;
    if (r == BROTLI_DECODER_RESULT_SUCCESS) { *out = o; *out_len = len; *used = n - avail_in; return 0; }
    free(o);
    return r == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT ? 1 : 2;
}
/* (where a response's header block ends: the first CRLF CRLF, else LF LF, over all n bytes, a NUL in a header (a value
 * no response should have) no end of the search) */
static char *http_header_end(char *d, size_t n) {
    for (size_t i = 0; i + 3 < n; i++)
        if (d[i] == '\r' && d[i + 1] == '\n' && d[i + 2] == '\r' && d[i + 3] == '\n') return d + i;
    for (size_t i = 0; i + 1 < n; i++)
        if (d[i] == '\n' && d[i + 1] == '\n') return d + i;
    return NULL;
}
static char *http_unbrotli(const char *p, size_t n, size_t *out_len) {
    BrotliDecoderState *s = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    if (!s) return NULL;
    size_t cap = n * 4 + 4096, len = 0;
    char *out = (char *)malloc(cap);
    const uint8_t *in = (const uint8_t *)p;
    size_t avail_in = n;
    BrotliDecoderResult r = BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
    while (out && r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
        if (len == cap) {
            char *grown = (char *)realloc(out, cap * 2);
            if (!grown) { free(out); out = NULL; break; }
            out = grown;
            cap *= 2;
        }
        size_t avail_out = cap - len;
        uint8_t *next_out = (uint8_t *)out + len;
        r = BrotliDecoderDecompressStream(s, &avail_in, &in, &avail_out, &next_out, NULL);
        len = cap - avail_out;
    }
    BrotliDecoderDestroyInstance(s);
    if (out && r != BROTLI_DECODER_RESULT_SUCCESS) { free(out); out = NULL; }
    if (!out) return NULL;
    *out_len = len;
    return out;
}

/* ---- Compression Dictionary Transport (RFC 9842): a response with Use-As-Dictionary is kept, its SHA-256, the
 * URL pattern it matches (match, against its own URL), the destinations (match-dest) and its id; a later GET of
 * the same origin that matches it says Available-Dictionary (and Dictionary-ID), and a "dcb" response is brotli
 * with it as the shared dictionary ---- */
int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char *output, int is224);
typedef struct { char origin[300]; char pattern[1024]; char dests[256]; char id[1024]; unsigned char hash[32]; uint8_t *body; size_t n; bool used; } HttpDict;
static HttpDict g_dicts[32];
static unsigned g_dict_next;
static pthread_mutex_t g_dict_mu = PTHREAD_MUTEX_INITIALIZER;
static void url_origin_of(const char *url, char *o, size_t cap) {
    const char *s = strstr(url, "://");
    if (!s) { snprintf(o, cap, "%s", url); return; }
    const char *e = s + 3;
    while (*e && *e != '/' && *e != '?' && *e != '#') e++;
    snprintf(o, cap, "%.*s", (int)(e - url), url);
}
/* (a URL pattern's glob: '*' any run; the rest literal; matched against the path and query) */
static bool dict_glob(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') { for (;; s++) { if (dict_glob(p + 1, s)) return true; if (!*s) return false; } }
    if (*p == '\\' && p[1]) p++;
    return *s && *p == *s && dict_glob(p + 1, s + 1);
}
/* (an sf-string member's value: name="value"; "" when none) */
static bool sf_member(const char *h, size_t n, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    for (size_t i = 0; i + nl < n; i++) {
        if ((i == 0 || h[i - 1] == ' ' || h[i - 1] == ',' || h[i - 1] == '\t' || h[i - 1] == ';') && !strncasecmp(h + i, name, nl) && h[i + nl] == '=') {
            const char *v = h + i + nl + 1, *e = h + n;
            size_t o = 0;
            if (*v == '"') {
                v++;
                while (v < e && *v != '"' && o + 1 < cap) { if (*v == '\\' && v + 1 < e) v++; out[o++] = *v++; }
                out[o] = 0;
                return true;
            }
            if (*v == '(') {
                const char *c = memchr(v, ')', (size_t)(e - v));
                size_t l = c ? (size_t)(c - v + 1) : (size_t)(e - v);
                snprintf(out, cap, "%.*s", (int)l, v);
                return true;
            }
            while (v < e && *v != ',' && *v != ';' && *v != ' ' && o + 1 < cap) out[o++] = *v++;
            out[o] = 0;
            return true;
        }
    }
    return false;
}
static void http_dict_register(const char *url, const char *hdrs, size_t hn, const uint8_t *body, size_t n) {
    const char *h = find_response_header((char *)hdrs, (char *)hdrs, (char *)hdrs + hn, "use-as-dictionary:");
    if (!h || !url || strncmp(url, "https://", 8)) return;
    size_t hl = strcspn(h, "\r\n");
    char match[1024] = "", dests[256] = "", id[1024] = "", type[32] = "";
    if (!sf_member(h, hl, "match", match, sizeof match) || !match[0]) return;
    sf_member(h, hl, "match-dest", dests, sizeof dests);
    sf_member(h, hl, "id", id, sizeof id);
    if (sf_member(h, hl, "type", type, sizeof type) && type[0] && strcmp(type, "raw")) return;
    /* (the pattern: a path, or a URL of the same origin) */
    char origin[300];
    url_origin_of(url, origin, sizeof origin);
    const char *pat = match;
    if (strstr(match, "://")) {
        char mo[300];
        url_origin_of(match, mo, sizeof mo);
        if (strcmp(mo, origin)) return;
        pat = match + strlen(mo);
    } else if (match[0] != '/') {
        /* (relative: against the dictionary's directory) */
        static __thread char rel[1100];
        const char *ps = strstr(url, "://");
        const char *pp = ps ? strchr(ps + 3, '/') : NULL;
        const char *q = pp ? pp + strcspn(pp, "?#") : NULL;
        const char *slash = pp;
        for (const char *k = pp; k && k < q; k++) if (*k == '/') slash = k;
        snprintf(rel, sizeof rel, "%.*s%s", slash ? (int)(slash - pp + 1) : 1, slash ? pp : "/", match);
        pat = rel;
    }
    pthread_mutex_lock(&g_dict_mu);
    HttpDict *d = NULL;
    for (int i = 0; i < 32; i++) if (g_dicts[i].used && !strcmp(g_dicts[i].origin, origin) && !strcmp(g_dicts[i].pattern, pat)) d = &g_dicts[i];
    if (!d) d = &g_dicts[g_dict_next++ % 32];
    free(d->body);
    memset(d, 0, sizeof *d);
    snprintf(d->origin, sizeof d->origin, "%s", origin);
    snprintf(d->pattern, sizeof d->pattern, "%s", pat);
    snprintf(d->dests, sizeof d->dests, "%s", dests);
    snprintf(d->id, sizeof d->id, "%s", id);
    mbedtls_sha256(body ? body : (const uint8_t *)"", n, d->hash, 0);
    d->body = (uint8_t *)malloc(n ? n : 1);
    if (d->body && n) memcpy(d->body, body, n);
    d->n = n;
    d->used = true;
    pthread_mutex_unlock(&g_dict_mu);
}

/* Clear-Site-Data's "cache", "cookies" or "*": the response's origin's dictionaries dropped (RFC 9842 9.2). */
bool http_clear_site_data_cache(const char *url, const char *hdrs, size_t hn) {
    const char *h = hdrs ? find_response_header((char *)hdrs, (char *)hdrs, (char *)hdrs + hn, "clear-site-data:") : NULL;
    if (!h || !url) return false;
    size_t hl = strcspn(h, "\r\n");
    char v[256];
    snprintf(v, sizeof v, "%.*s", (int)(hl < 255 ? hl : 255), h);
    if (!strstr(v, "\"cache\"") && !strstr(v, "\"cookies\"") && !strstr(v, "\"*\"")) return false;
    char origin[300];
    url_origin_of(url, origin, sizeof origin);
    pthread_mutex_lock(&g_dict_mu);
    for (int i = 0; i < 32; i++)
        if (g_dicts[i].used && !strcmp(g_dicts[i].origin, origin)) {
            free(g_dicts[i].body);
            memset(&g_dicts[i], 0, sizeof g_dicts[i]);
        }
    pthread_mutex_unlock(&g_dict_mu);
    return strstr(v, "\"cache\"") || strstr(v, "\"*\"");
}

/* (a response from the HTTP cache: its Use-As-Dictionary as a fetched one's) */
void http_dict_register_cached(const char *url, const HttpBuffer *b) {
    if (b && b->headers && b->data) http_dict_register(url, b->headers, b->headers_size, (const uint8_t *)b->data, b->size);
}
/* (the dictionary for a request: the longest matching pattern of its origin, its destination in match-dest when that
 * names any; its Available-Dictionary and Dictionary-ID lines into out) */
static bool http_dict_headers(const char *url, const char *dest, char *out, size_t cap) {
    if (!url || strncmp(url, "https://", 8)) return false;
    char origin[300];
    url_origin_of(url, origin, sizeof origin);
    const char *ps = strstr(url, "://"), *pp = ps ? strchr(ps + 3, '/') : NULL;
    char pq[16384];
    snprintf(pq, sizeof pq, "%.*s", pp ? (int)strcspn(pp, "#") : 1, pp ? pp : "/");
    pthread_mutex_lock(&g_dict_mu);
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < 32; i++) {
        HttpDict *d = &g_dicts[i];
        if (!d->used || strcmp(d->origin, origin)) continue;
        if (d->dests[0] && strcmp(d->dests, "()")) {
            char q[64];
            snprintf(q, sizeof q, "\"%s\"", dest && dest[0] ? dest : "empty");
            if (!strstr(d->dests, q)) continue;
        }
        if (!dict_glob(d->pattern, pq)) continue;
        size_t l = strlen(d->pattern);
        if (best < 0 || l > best_len) { best = i; best_len = l; }
    }
    bool got = false;
    if (best >= 0) {
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        char enc[48];
        size_t o = 0;
        const unsigned char *hh = g_dicts[best].hash;
        for (int i = 0; i < 32; i += 3) {
            unsigned v = (unsigned)hh[i] << 16 | (i + 1 < 32 ? (unsigned)hh[i + 1] << 8 : 0) | (i + 2 < 32 ? hh[i + 2] : 0);
            enc[o++] = b64[(v >> 18) & 63];
            enc[o++] = b64[(v >> 12) & 63];
            enc[o++] = i + 1 < 32 ? b64[(v >> 6) & 63] : '=';
            enc[o++] = i + 2 < 32 ? b64[v & 63] : '=';
        }
        enc[o] = 0;
        int w = snprintf(out, cap, "Available-Dictionary: :%s:\r\n", enc);
        if (g_dicts[best].id[0] && w > 0 && (size_t)w < cap) {
            char idq[1100];
            size_t k = 0;
            for (const char *c = g_dicts[best].id; *c && k + 2 < sizeof idq; c++) { if (*c == '"' || *c == '\\') idq[k++] = '\\'; idq[k++] = *c; }
            idq[k] = 0;
            snprintf(out + w, cap - (size_t)w, "Dictionary-ID: \"%s\"\r\n", idq);
        }
        got = true;
    }
    pthread_mutex_unlock(&g_dict_mu);
    return got;
}
/* (a "dcb" body: 0xff 'D' 'C' 'B', the dictionary's SHA-256, then brotli with it attached) */
static char *http_undcb(const char *p, size_t n, size_t *out_len) {
    if (n < 36 || (unsigned char)p[0] != 0xff || p[1] != 'D' || p[2] != 'C' || p[3] != 'B') return NULL;
    pthread_mutex_lock(&g_dict_mu);
    uint8_t *dict = NULL;
    size_t dn = 0;
    for (int i = 0; i < 32 && !dict; i++)
        if (g_dicts[i].used && !memcmp(g_dicts[i].hash, p + 4, 32)) { dn = g_dicts[i].n; dict = (uint8_t *)malloc(dn ? dn : 1); if (dict && dn) memcpy(dict, g_dicts[i].body, dn); }
    pthread_mutex_unlock(&g_dict_mu);
    if (!dict) return NULL;
    BrotliDecoderState *s = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    if (!s) { free(dict); return NULL; }
    if (!BrotliDecoderAttachDictionary(s, BROTLI_SHARED_DICTIONARY_RAW, dn, dict)) { BrotliDecoderDestroyInstance(s); free(dict); return NULL; }
    size_t cap = n * 4 + 4096, len = 0;
    char *out = (char *)malloc(cap);
    const uint8_t *in = (const uint8_t *)p + 36;
    size_t avail_in = n - 36;
    BrotliDecoderResult r = BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
    while (out && r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
        if (len == cap) { char *g = (char *)realloc(out, cap * 2); if (!g) { free(out); out = NULL; break; } out = g; cap *= 2; }
        size_t avail_out = cap - len;
        uint8_t *next_out = (uint8_t *)out + len;
        r = BrotliDecoderDecompressStream(s, &avail_in, &in, &avail_out, &next_out, NULL);
        len = cap - avail_out;
    }
    BrotliDecoderDestroyInstance(s);
    free(dict);
    if (out && r != BROTLI_DECODER_RESULT_SUCCESS) { free(out); out = NULL; }
    if (!out) return NULL;
    *out_len = len;
    return out;
}

/* Replaces buf's body (data[0..size)) by its decoding per the response's
 * Content-Encoding; false when a coding is unknown or the data is corrupt. */
static bool http_decode_content(HttpBuffer *buf, const char *coding, size_t coding_len) {
    /* Codings apply in the listed order, so decode from the last. */
    while (coding_len > 0) {
        size_t end = coding_len;
        while (end > 0 && (coding[end - 1] == ' ' || coding[end - 1] == '\t' || coding[end - 1] == ',')) end--;
        size_t start = end;
        while (start > 0 && coding[start - 1] != ',') start--;
        const char *c = coding + start;
        while (c < coding + end && (*c == ' ' || *c == '\t')) c++;
        size_t cl = (size_t)(coding + end - c);
        coding_len = start > 0 ? start - 1 : 0;
        if (cl == 0 || (cl == 8 && strncasecmp(c, "identity", 8) == 0)) continue;
        char *dec = NULL;
        size_t dec_len = 0;
        if ((cl == 4 && strncasecmp(c, "gzip", 4) == 0) || (cl == 6 && strncasecmp(c, "x-gzip", 6) == 0))
            dec = http_gunzip(buf->data, buf->size, &dec_len);
        else if (cl == 7 && strncasecmp(c, "deflate", 7) == 0)
            dec = http_inflate(buf->data, buf->size, &dec_len);
        else if (cl == 2 && strncasecmp(c, "br", 2) == 0)
            dec = http_unbrotli(buf->data, buf->size, &dec_len);
        else if (cl == 3 && strncasecmp(c, "dcb", 3) == 0)
            dec = http_undcb(buf->data, buf->size, &dec_len);
        else
            return false;
        if (!dec) return false;
        /* Callers treat the body as NUL-terminated text. */
        char *term = (char *)realloc(dec, dec_len + 1);
        if (!term) { free(dec); return false; }
        term[dec_len] = '\0';
        free(buf->data);
        buf->data = term;
        buf->size = dec_len;
    }
    return true;
}

/* Incremental chunked-body end detection (RFC 9112 section 7.1).
 * body[0..len) is what has arrived; *cursor is where the next chunk-size
 * line starts (advanced past complete chunks so each byte is scanned once).
 * Returns 1 when the last chunk and the trailer section are complete
 * (*end = body length of the whole message), 0 when more bytes are needed,
 * -1 on malformed framing. */
static int http_chunked_scan(const char *body, size_t len, size_t *cursor, size_t *end) {
    size_t p = *cursor;
    for (;;) {
        const char *line = body + p;
        const char *nl = p < len ? memchr(line, '\n', len - p) : NULL;
        if (!nl) return 0;
        size_t size = 0;
        int digits = 0;
        for (const char *q = line; q < nl && *q != ';' && *q != '\r' && *q != ' ' && *q != '\t'; q++) {
            int v;
            if (*q >= '0' && *q <= '9') v = *q - '0';
            else if (*q >= 'a' && *q <= 'f') v = *q - 'a' + 10;
            else if (*q >= 'A' && *q <= 'F') v = *q - 'A' + 10;
            else return -1;
            if (size > ((size_t)-1 >> 4)) return -1;
            size = size * 16 + (size_t)v;
            digits++;
        }
        if (!digits) return -1;
        size_t data = (size_t)(nl - body) + 1;
        if (size == 0) {
            /* Trailer fields, then an empty line. */
            size_t t = data;
            for (;;) {
                const char *tl = t < len ? memchr(body + t, '\n', len - t) : NULL;
                if (!tl) return 0;
                size_t line_len = (size_t)(tl - (body + t));
                t = (size_t)(tl - body) + 1;
                if (line_len == 0 || (line_len == 1 && body[t - 2] == '\r')) {
                    *end = t;
                    *cursor = p;
                    return 1;
                }
            }
        }
        size_t next = data + size;                 /* chunk data, then CRLF */
        if (next + 1 > len) return 0;
        if (body[next] == '\r') next++;
        if (next + 1 > len) return 0;
        if (body[next] != '\n') return -1;
        p = next + 1;
        *cursor = p;
    }
}

/* Testing: record and replay every in-memory request.  CYBER_RECORD=<dir>
 * saves each response to <dir> (index.txt: "METHOD\tURL\tN" lines, N.hdr and
 * N.body); CYBER_REPLAY=<dir> answers requests from such a recording, the
 * k-th request for a method and URL with its k-th recorded response (the
 * last one once they run out), so a page load sees the same network every
 * time.  Requests the recording lacks go to the network, logged. */
typedef struct { char *method, *url; int id, used; } ReplayEntry;
static ReplayEntry *g_replay;
static int g_replay_n = -1;
static int g_record_next;
static pthread_mutex_t g_replay_mu = PTHREAD_MUTEX_INITIALIZER;

static char *replay_read_file(const char *path, size_t *len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char *data = (char *)malloc((size_t)(n > 0 ? n : 0) + 1);
    size_t got = data && n > 0 ? fread(data, 1, (size_t)n, fp) : 0;
    fclose(fp);
    if (!data) return NULL;
    data[got] = '\0';
    *len = got;
    return data;
}

static int replay_entry_cmp(const void *a, const void *b) {
    int x = ((const ReplayEntry *)a)->id, y = ((const ReplayEntry *)b)->id;
    return x < y ? -1 : x > y;
}

static void replay_load_locked(const char *dir) {
    g_replay_n = 0;
    char path[1024];
    snprintf(path, sizeof(path), "%s/index.txt", dir);
    FILE *fp = fopen(path, "rb");
    static char line[65536];
    while (fp && fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strrchr(t1 + 1, '\t') : NULL;
        if (!t1 || !t2) continue;
        *t1 = *t2 = '\0';
        ReplayEntry *ne = (ReplayEntry *)realloc(g_replay, (size_t)(g_replay_n + 1) * sizeof(*ne));
        if (!ne) break;
        g_replay = ne;
        g_replay[g_replay_n].method = strdup(line);
        g_replay[g_replay_n].url = strdup(t1 + 1);
        g_replay[g_replay_n].id = atoi(t2 + 1);
        g_replay[g_replay_n].used = 0;
        g_replay_n++;
    }
    if (fp) fclose(fp);
    /* The index lists responses as they finished; serve each URL's in the
     * order they were asked for (their numbers). */
    qsort(g_replay, (size_t)g_replay_n, sizeof(*g_replay), replay_entry_cmp);
}

/* Answer from CYBER_REPLAY; false when not replaying or not recorded. */
static bool replay_serve(const char *method, const char *url, HttpBuffer *out, int *outStatus) {
    const char *dir = getenv("CYBER_REPLAY");
    if (!dir || !*dir) return false;
    int id = -1;
    pthread_mutex_lock(&g_replay_mu);
    if (g_replay_n < 0) replay_load_locked(dir);
    int last = -1;
    for (int i = 0; i < g_replay_n; i++) {
        if (strcmp(g_replay[i].method, method) != 0 || strcmp(g_replay[i].url, url) != 0) continue;
        last = i;
        if (!g_replay[i].used) { g_replay[i].used = 1; id = g_replay[i].id; break; }
    }
    if (id < 0 && last >= 0) id = g_replay[last].id;
    pthread_mutex_unlock(&g_replay_mu);
    if (id < 0) {
        fprintf(stderr, "[replay] miss %s %.300s\n", method, url);
        return false;
    }
    char path[1024];
    size_t blen = 0, hlen = 0;
    snprintf(path, sizeof(path), "%s/%d.body", dir, id);
    char *body = replay_read_file(path, &blen);
    snprintf(path, sizeof(path), "%s/%d.hdr", dir, id);
    char *hdr = replay_read_file(path, &hlen);
    if (!body || !hdr) { free(body); free(hdr); return false; }
    out->data = body;
    out->size = blen;
    out->headers = hdr;
    out->headers_size = hlen;
    int status = 200;
    if (strncmp(hdr, "HTTP/", 5) == 0) {
        const char *sp = strchr(hdr, ' ');
        if (sp) status = atoi(sp + 1);
    }
    if (outStatus) *outStatus = status;
    return true;
}

/* Save a response under CYBER_RECORD.  The body is already decoded, so the
 * saved headers drop Content-Encoding. */
/* A response's number under CYBER_RECORD, taken when its request starts
 * (-1: not recording), so that the responses of one URL are numbered, and
 * replayed, in the order the page asked for them, whichever finished first. */
static int record_reserve(void) {
    const char *dir = getenv("CYBER_RECORD");
    if (!dir || !*dir) return -1;
    pthread_mutex_lock(&g_replay_mu);
    int id = g_record_next++;
    pthread_mutex_unlock(&g_replay_mu);
    return id;
}

/* Save a response under CYBER_RECORD as number id (record_reserve). */
static void record_save(int id, const char *method, const char *url, const HttpBuffer *out, int status) {
    const char *dir = getenv("CYBER_RECORD");
    if (!dir || !*dir || !out || id < 0) return;
    pthread_mutex_lock(&g_replay_mu);
    char path[1024];
    snprintf(path, sizeof(path), "%s/%d.body", dir, id);
    FILE *fp = fopen(path, "wb");
    if (fp) { if (out->data && out->size) fwrite(out->data, 1, out->size, fp); fclose(fp); }
    snprintf(path, sizeof(path), "%s/%d.hdr", dir, id);
    fp = fopen(path, "wb");
    if (fp) {
        const char *h = out->headers ? out->headers : "";
        if (strncmp(h, "HTTP/", 5) != 0) fprintf(fp, "HTTP/1.1 %d OK\r\n", status ? status : 200);
        while (*h) {
            const char *e = strstr(h, "\r\n");
            size_t n = e ? (size_t)(e - h) + 2 : strlen(h);
            if (strncasecmp(h, "Content-Encoding:", 17) != 0) fwrite(h, 1, n, fp);
            h += n;
        }
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/index.txt", dir);
    fp = fopen(path, "ab");
    if (fp) { fprintf(fp, "%s\t%s\t%d\n", method, url, id); fclose(fp); }
    pthread_mutex_unlock(&g_replay_mu);
}

static bool http_request_net(const char *url, const char *method,
                             const char *postData, size_t postDataLen,
                             const char **custom_headers, size_t custom_header_count,
                             HttpBuffer *outBuffer, int *outStatus,
                             char *err, size_t errLen, const char *cookies,
                             DownloadState *state,
                             FILE *bodyStream, size_t *outTotalSize);

/* The observer of http_get_to_memory_observed, for the request this thread
 * is making (redirects included: only a 2xx body is observed). */
static __thread HttpBodyObserver g_body_observer;
static __thread void *g_body_observer_user;
/* Decoded bytes the observer has had: a prefix of the final body. */
static __thread size_t g_body_observed;

/* Hand the observer a piece of the body.  It may itself make requests on
 * this thread (a page script fetching): those are not observed. */
static void body_observe(const char *data, size_t len) {
    HttpBodyObserver fn = g_body_observer;
    void *user = g_body_observer_user;
    g_body_observer = NULL;
    g_body_observed += len;
    fn(user, data, len);
    g_body_observer = fn;
    g_body_observer_user = user;
}

/* Incremental de-chunking and decoding of an observed body. */
typedef struct BodyObs {
    bool on;
    bool chunked;
    BrotliDecoderState *br;     /* NULL: identity (or gz) */
    InflateStream *gz;          /* gzip / deflate, decoded a block at a time (inflate_stream.c) */
    size_t gz_emitted;          /* of gz->out, observed */
    size_t fed;                 /* raw body bytes consumed */
    int cstate;                 /* 0 size, 1 extension, 2 LF after size, 3 data, 4 CR after data, 5 LF after data, 6 done */
    size_t chunk_left;
} BodyObs;

static void body_obs_emit(BodyObs *o, const uint8_t *p, size_t n) {
    if (o->gz) {
        if (!inflate_stream_feed(o->gz, p, n)) { o->on = false; return; }
        if (o->gz->out_len > o->gz_emitted) {
            size_t k = o->gz->out_len - o->gz_emitted;
            const char *at = (const char *)o->gz->out + o->gz_emitted;
            o->gz_emitted = o->gz->out_len;
            body_observe(at, k);
        }
        return;
    }
    if (!o->br) {
        if (n) body_observe((const char *)p, n);
        return;
    }
    uint8_t out[16384];
    for (;;) {
        size_t avail_out = sizeof(out);
        uint8_t *next_out = out;
        BrotliDecoderResult r = BrotliDecoderDecompressStream(o->br, &n, &p, &avail_out, &next_out, NULL);
        if (next_out > out) body_observe((const char *)out, (size_t)(next_out - out));
        if (r == BROTLI_DECODER_RESULT_ERROR) { o->on = false; return; }
        if (r != BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) return;
    }
}

static void body_obs_feed(BodyObs *o, const uint8_t *p, size_t n) {
    o->fed += n;
    if (!o->chunked) { body_obs_emit(o, p, n); return; }
    while (n && o->on && o->cstate != 6) {
        if (o->cstate == 3) {
            size_t k = n < o->chunk_left ? n : o->chunk_left;
            body_obs_emit(o, p, k);
            p += k; n -= k; o->chunk_left -= k;
            if (!o->chunk_left) o->cstate = 4;
            continue;
        }
        int c = *p++; n--;
        switch (o->cstate) {
        case 0:
            if (isxdigit(c)) o->chunk_left = o->chunk_left * 16 + (size_t)(isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
            else if (c == '\r') o->cstate = 2;
            else if (c == '\n') o->cstate = o->chunk_left ? 3 : 6;
            else o->cstate = 1;
            break;
        case 1:
            if (c == '\r') o->cstate = 2;
            else if (c == '\n') o->cstate = o->chunk_left ? 3 : 6;
            break;
        case 2:
            o->cstate = o->chunk_left ? 3 : 6;
            break;
        case 4:
            if (c == '\r') o->cstate = 5;
            else if (c == '\n') o->cstate = 0;
            else o->on = false;          /* not chunk framing after all */
            break;
        case 5:
            o->cstate = 0;
            break;
        }
    }
}

/* At the end of the headers: observe this body? */
static void body_obs_start(BodyObs *o, const char *data, size_t header_len, int status, bool chunked) {
    memset(o, 0, sizeof(*o));
    if (!g_body_observer || status < 200 || status >= 300) return;
    note_content_type(data, header_len);
    char *ce = find_response_header((char *)data, (char *)data, (char *)data + header_len, "content-encoding:");
    size_t cl = ce ? strcspn(ce, "\r\n") : 0;
    while (cl && (*ce == ' ' || *ce == '\t')) { ce++; cl--; }
    while (cl && (ce[cl - 1] == ' ' || ce[cl - 1] == '\t')) cl--;
    if (cl == 2 && strncasecmp(ce, "br", 2) == 0) {
        o->br = BrotliDecoderCreateInstance(NULL, NULL, NULL);
        if (!o->br) return;
    } else if ((cl == 4 && strncasecmp(ce, "gzip", 4) == 0) || (cl == 6 && strncasecmp(ce, "x-gzip", 6) == 0) ||
               (cl == 7 && strncasecmp(ce, "deflate", 7) == 0)) {
        static int off = -1;
        if (off < 0) off = getenv("CYBER_NO_GZ_STREAM") != NULL;    /* (A/B tests: the whole body at the end) */
        if (off) return;
        /* (as it arrives too: most servers send pages gzipped, Wikipedia's whatever is offered) */
        o->gz = (InflateStream *)malloc(sizeof(InflateStream));
        if (!o->gz) return;
        inflate_stream_init(o->gz, ce[0] == 'd' || ce[0] == 'D' ? INFLATE_ZLIB : INFLATE_GZIP);
    } else if (cl && !(cl == 8 && strncasecmp(ce, "identity", 8) == 0)) {
        return;
    }
    o->on = true;
    o->chunked = chunked;
}

static void body_obs_end(BodyObs *o) {
    if (o->br) BrotliDecoderDestroyInstance(o->br);
    o->br = NULL;
    if (o->gz) { inflate_stream_free(o->gz); free(o->gz); }
    o->gz = NULL;
    o->on = false;
}

/* X-Cyber-Flags: <flag>, ... (the engine's own fetch, browser/fetch.js; never sent): "manual-redirect" answers with
 * a redirect response as it is, not following it; "keep-errors" keeps a non-2xx response's body and headers. */
#define HTTP_FLAG_MANUAL_REDIRECT 1
#define HTTP_FLAG_KEEP_ERRORS 2
static __thread int t_http_flags;
static bool http_request_with_method_internal0(const char *url, const char *method,
                                               const char *postData, size_t postDataLen,
                                               const char **custom_headers, size_t custom_header_count,
                                               HttpBuffer *outBuffer, int *outStatus,
                                               char *err, size_t errLen, const char *cookies,
                                               DownloadState *state,
                                               FILE *bodyStream, size_t *outTotalSize);
static bool http_request_with_method_internal(const char *url, const char *method,
                                               const char *postData, size_t postDataLen,
                                               const char **custom_headers, size_t custom_header_count,
                                               HttpBuffer *outBuffer, int *outStatus,
                                               char *err, size_t errLen, const char *cookies,
                                               DownloadState *state,
                                               FILE *bodyStream, size_t *outTotalSize) {
    int flags = 0;
    const char *kept[64];
    size_t nk = 0;
    bool any = false;
    for (size_t i = 0; i < custom_header_count; i++) {
        const char *h = custom_headers[i];
        if (h && !strncasecmp(h, "X-Cyber-Flags:", 14)) {
            any = true;
            if (strstr(h, "manual-redirect")) flags |= HTTP_FLAG_MANUAL_REDIRECT;
            if (strstr(h, "keep-errors")) flags |= HTTP_FLAG_KEEP_ERRORS;
        } else if (nk < 64) kept[nk++] = h;
    }
    if (!any)
        return http_request_with_method_internal0(url, method, postData, postDataLen, custom_headers, custom_header_count,
                                                  outBuffer, outStatus, err, errLen, cookies, state, bodyStream, outTotalSize);
    int was = t_http_flags;
    t_http_flags = flags;
    bool ok = http_request_with_method_internal0(url, method, postData, postDataLen, kept, nk,
                                                 outBuffer, outStatus, err, errLen, cookies, state, bodyStream, outTotalSize);
    t_http_flags = was;
    return ok;
}
static bool url_trustworthy(const char *url);
static bool http_request_with_method_internal0(const char *url, const char *method,
                                               const char *postData, size_t postDataLen,
                                               const char **custom_headers, size_t custom_header_count,
                                               HttpBuffer *outBuffer, int *outStatus,
                                               char *err, size_t errLen, const char *cookies,
                                               DownloadState *state,
                                               FILE *bodyStream, size_t *outTotalSize) {
    if (g_remote) {
        if (err && errLen) snprintf(err, errLen, "this process has no network");
        return false;
    }
    /* (Mixed Content 2: each hop of a request an https document makes; an http one: an image's, audio's or video's
     * upgraded to https, anything else's blocked.  X-Cyber-Fetch says what it is and whose: "dest mode origin ...") */
    if (url && !strncmp(url, "http://", 7) && !url_trustworthy(url)) {
        for (size_t i = 0; i < custom_header_count; i++) {
            if (!custom_headers[i] || strncasecmp(custom_headers[i], "X-Cyber-Fetch:", 14)) continue;
            char fd[24] = "", fm[24] = "", fo[520] = "";
            sscanf(custom_headers[i] + 14, " %23s %23s %519s", fd, fm, fo);
            if (strncmp(fo, "https://", 8) || !strcmp(fd, "document")) break;
            bool upgradeable = !strcmp(fd, "image") || !strcmp(fd, "audio") || !strcmp(fd, "video");   /* (whatever its mode) */
            if (!upgradeable) {
                if (err && errLen) snprintf(err, errLen, "blocked: mixed content (%s)", url);
                if (outStatus) *outStatus = 0;
                return false;
            }
            char up[8192];
            snprintf(up, sizeof up, "https://%s", url + 7);
            return http_request_with_method_internal0(up, method, postData, postDataLen, custom_headers, custom_header_count, outBuffer,
                                                      outStatus, err, errLen, cookies, state, bodyStream, outTotalSize);
        }
    }
    bool in_memory = outBuffer && !bodyStream && url && method;
    if (url) snprintf(t_last_url, sizeof(t_last_url), "%s", url);       /* each hop of a redirect */
    if (in_memory && replay_serve(method, url, outBuffer, outStatus)) {
        if (outTotalSize) *outTotalSize = outBuffer->size;
        /* (A recorded body is decoded and whole: observed in one piece.) */
        if (g_body_observer && outBuffer->data && (!outStatus || (*outStatus >= 200 && *outStatus < 300))) {
            if (outBuffer->headers) note_content_type(outBuffer->headers, outBuffer->headers_size);
            body_observe(outBuffer->data, outBuffer->size);
        }
        return true;
    }
    /* CYBER_REPLAY_OFFLINE=1 (benchmark replays): a request the recording
     * lacks fails at once rather than going to the network, so every run
     * sees the same responses and none waits on a slow or hanging fetch. */
    static int offline = -1;
    if (offline < 0) offline = getenv("CYBER_REPLAY") && getenv("CYBER_REPLAY_OFFLINE") ? 1 : 0;
    if (offline) {
        if (err && errLen) snprintf(err, errLen, "not in the recording (CYBER_REPLAY_OFFLINE)");
        if (outStatus) *outStatus = 0;
        return false;
    }
    int record_id = in_memory ? record_reserve() : -1;
    /* CYBER_NET_LOG=1: each request's start, duration, size and thread. */
    static int net_log = -1;
    if (net_log < 0) net_log = getenv("CYBER_NET_LOG") ? 1 : 0;
    struct timespec t0;
    if (net_log) clock_gettime(CLOCK_MONOTONIC, &t0);
    bool ok = http_request_net(url, method, postData, postDataLen, custom_headers, custom_header_count,
                               outBuffer, outStatus, err, errLen, cookies,
                               state, bodyStream, outTotalSize);
    if (net_log) {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double s = t0.tv_sec * 1e3 + t0.tv_nsec / 1e6, e = t1.tv_sec * 1e3 + t1.tv_nsec / 1e6;
        size_t bytes = outBuffer ? outBuffer->size : (outTotalSize ? *outTotalSize : 0);
        fprintf(stderr, "[net-log] start %.1f dur %.1f status %d bytes %zu tid %lu ttfb %.1f obs %.1f reads %d zero %d wire %zu%s %s %.200s\n", s, e - s,
                outStatus ? *outStatus : 0, bytes, (unsigned long)GetCurrentThreadId(), t_dl_stats.first_ms, t_dl_stats.obs_ms,
                t_dl_stats.reads, t_dl_stats.zero, t_dl_stats.wire, t_dl_stats.reused ? " reused" : "", method ? method : "GET",
                url ? url : "");
    }
    if (ok && in_memory)
        record_save(record_id, method, url, outBuffer, outStatus ? *outStatus : 0);
    return ok;
}

static bool http_request_net(const char *url, const char *method,
                             const char *postData, size_t postDataLen,
                             const char **custom_headers, size_t custom_header_count,
                             HttpBuffer *outBuffer, int *outStatus,
                             char *err, size_t errLen, const char *cookies,
                             DownloadState *state,
                             FILE *bodyStream, size_t *outTotalSize) {
    char host[256] = {0};
    char path[16384] = {0};
    char port[8] = {0};
    char host_hdr[300] = {0};
    bool is_tls = true;
    
    if (!parse_url_ex(url, host, sizeof(host), path, sizeof(path), port, sizeof(port),
                      &is_tls, host_hdr, sizeof(host_hdr))) {
        snprintf(err, errLen, "Failed to parse URL");
        return false;
    }
    
    /* Bodies read into memory may come compressed (decoded below); streamed
     * file downloads and byte ranges stay identity, as does a request that
     * names its own Accept-Encoding. */
    bool want_coding = !bodyStream && strcasecmp(method, "HEAD") != 0;
    for (size_t i = 0; i < custom_header_count && want_coding; i++) {
        if (custom_headers[i] && (strncasecmp(custom_headers[i], "Range:", 6) == 0 ||
                                  strncasecmp(custom_headers[i], "Accept-Encoding:", 16) == 0))
            want_coding = false;
    }
    bool own_coding = false, own_accept = false, own_lang = false, own_ua = false;
    for (size_t i = 0; i < custom_header_count; i++) {
        if (custom_headers[i] && strncasecmp(custom_headers[i], "Accept-Encoding:", 16) == 0) own_coding = true;
        if (custom_headers[i] && strncasecmp(custom_headers[i], "Accept:", 7) == 0) own_accept = true;
        if (custom_headers[i] && strncasecmp(custom_headers[i], "Accept-Language:", 16) == 0) own_lang = true;
        if (custom_headers[i] && strncasecmp(custom_headers[i], "User-Agent:", 11) == 0) own_ua = true;
    }

    /* (a dictionary this GET may use: its headers, and dcb accepted) */
    char dict_hdrs_[1300] = "";
    if (want_coding && !own_coding && !strcasecmp(method, "GET")) {
        char dd_[24] = "";
        for (size_t i = 0; i < custom_header_count; i++)
            if (custom_headers[i] && !strncasecmp(custom_headers[i], "X-Cyber-Fetch:", 14)) sscanf(custom_headers[i] + 14, " %23s", dd_);
        if (!http_dict_headers(url, dd_, dict_hdrs_, sizeof dict_hdrs_)) dict_hdrs_[0] = 0;
    }
    /* Build HTTP request */
    char request[65536];
    int req_len = snprintf(request, sizeof(request),
             "%s %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "%s%s"
             "%s"
             "%s"
             "%s"
             "Connection: keep-alive\r\n",
             method, path, host_hdr,
             own_ua ? "" : cyber_user_agent_header(), own_ua ? "" : "\r\n",
             own_accept ? "" : "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,image/apng,image/*,*/*;q=0.8\r\n",
             own_lang ? "" : "Accept-Language: en-US,en;q=0.9\r\n",
             own_coding ? "" : want_coding ? (dict_hdrs_[0] ? "Accept-Encoding: gzip, deflate, br, dcb\r\n" : "Accept-Encoding: gzip, deflate, br\r\n") : "Accept-Encoding: identity\r\n");
    if (dict_hdrs_[0]) req_len += snprintf(request + req_len, sizeof(request) - req_len, "%s", dict_hdrs_);

    /* Add custom headers */
    const char *xfetch = NULL;
    bool own_sfd = false, own_sfm = false, own_sfs = false, own_referer = false;
    for (size_t i = 0; i < custom_header_count; i++) {
        if (custom_headers[i]) {
            if (!strncasecmp(custom_headers[i], "X-Cyber-Fetch:", 14)) { xfetch = custom_headers[i] + 14; continue; }
            if (!strncasecmp(custom_headers[i], "X-Cyber-Cache:", 14) || !strncasecmp(custom_headers[i], "X-Cyber-UIR:", 12) ||
                !strncasecmp(custom_headers[i], "X-Cyber-Stream:", 15)) continue;
            /* (an empty Cookie: the no-credentials mark, above; not sent) */
            if (!strncasecmp(custom_headers[i], "Cookie:", 7) && !custom_headers[i][7 + strspn(custom_headers[i] + 7, " 	")]) continue;
            /* (Fetch Metadata goes to potentially trustworthy URLs only, whoever wrote it) */
            if (!strncasecmp(custom_headers[i], "Sec-Fetch-", 10) && !url_trustworthy(url)) continue;
            if (!strncasecmp(custom_headers[i], "Sec-Fetch-Dest:", 15)) own_sfd = true;
            if (!strncasecmp(custom_headers[i], "Sec-Fetch-Mode:", 15)) own_sfm = true;
            if (!strncasecmp(custom_headers[i], "Sec-Fetch-Site:", 15)) own_sfs = true;
            if (!strncasecmp(custom_headers[i], "Referer:", 8)) own_referer = true;
            req_len += snprintf(request + req_len, sizeof(request) - req_len,
                               "%s\r\n", custom_headers[i]);
        }
    }
    /* (Fetch Metadata: X-Cyber-Fetch's, at http_request_with_method) */
    if (xfetch) {
        char fd[24] = "", fm[24] = "", fo[520] = "", fp[40] = "", fr[2100] = "";
        sscanf(xfetch, " %23s %23s %519s %39s %2099s", fd, fm, fo, fp, fr);
        /* (Referer, Referrer Policy 8.3 "determine request's referrer", this hop's URL against the referrer) */
        /* (each hop after the first starts from what the one before made of it, Fetch "main fetch" step 8 again) */
        if (t_redirects > 0 && fr[0] && strcmp(fr, "-")) snprintf(fr, sizeof fr, "%s", t_hop_ref[0] ? t_hop_ref : "-");
        if (!own_referer && fr[0] && strcmp(fr, "-")) {
            char ro[520];
            const char *se = strstr(fr, "://"), *pe = se ? se + 3 : NULL;
            while (pe && *pe && *pe != '/' && *pe != '?' && *pe != '#') pe++;
            size_t ol = pe ? (size_t)(pe - fr) : 0;
            if (ol >= sizeof ro - 1) ol = 0;
            memcpy(ro, fr, ol);
            ro[ol] = '/';
            ro[ol + 1] = 0;
            /* (no user info in either) */
            const char *at = se ? strchr(se + 3, '@') : NULL;
            char full[2100];
            if (at && at < pe) { snprintf(full, sizeof full, "%.*s%s", (int)(se + 3 - fr), fr, at + 1); }
            else snprintf(full, sizeof full, "%s", fr);
            if (at && at < pe) { char t[520]; snprintf(t, sizeof t, "%.*s%.*s/", (int)(se + 3 - fr), fr, (int)(pe - at - 1), at + 1); snprintf(ro, sizeof ro, "%s", t); }
            if (strlen(full) > 4096) snprintf(full, sizeof full, "%s", ro);
            bool same = ol && fetch_site_rank(ro, url) == 0;
            bool down = url_trustworthy(fr) && !url_trustworthy(url);
            const char *val = NULL;
            if (!strcmp(fp, "no-referrer")) val = NULL;
            else if (!strcmp(fp, "no-referrer-when-downgrade")) val = down ? NULL : full;
            else if (!strcmp(fp, "same-origin")) val = same ? full : NULL;
            else if (!strcmp(fp, "origin")) val = ro;
            else if (!strcmp(fp, "strict-origin")) val = down ? NULL : ro;
            else if (!strcmp(fp, "origin-when-cross-origin")) val = same ? full : ro;
            else if (!strcmp(fp, "unsafe-url")) val = full;
            else val = same ? full : down ? NULL : ro;
            if (val && ol && (!strncmp(fr, "http", 4)))
                req_len += snprintf(request + req_len, sizeof(request) - req_len, "Referer: %s\r\n", val);
            snprintf(t_hop_ref, sizeof t_hop_ref, "%s", val && ol ? val : "");
        }
        int r = fetch_site_rank(fo, url);
        if (t_redirects == 0 || r > t_fetch_rank) t_fetch_rank = r;
        if (url_trustworthy(url) && fd[0]) {
            if (!own_sfd) req_len += snprintf(request + req_len, sizeof(request) - req_len, "Sec-Fetch-Dest: %s\r\n", fd);
            if (!own_sfm && fm[0] && strcmp(fm, "-"))
                req_len += snprintf(request + req_len, sizeof(request) - req_len, "Sec-Fetch-Mode: %s\r\n", fm);
            if (!own_sfs)
                req_len += snprintf(request + req_len, sizeof(request) - req_len, "Sec-Fetch-Site: %s\r\n",
                                    t_fetch_rank == 0 ? "same-origin" : t_fetch_rank == 1 ? "same-site" : "cross-site");
        }
    }
    
    /* Add Content-Length for POST.  HTTP/1.1 servers (e.g. YouTube's analytics
     * endpoints) reject POST requests that carry no Content-Length header with
     * 411 Length Required, so send it even for an empty body. */
    if (postData && postDataLen > 0) {
        req_len += snprintf(request + req_len, sizeof(request) - req_len,
                           "Content-Length: %zu\r\n", postDataLen);
    } else if (strcasecmp(method, "POST") == 0) {
        req_len += snprintf(request + req_len, sizeof(request) - req_len,
                           "Content-Length: 0\r\n");
    }
    
    /* Add cookies scoped to this request URL.
       - OPTIONS preflight requests must not carry credentials.
       - If the caller supplied a non-empty Cookie header, use it as-is.
       - If the caller supplied an empty Cookie header, suppress cookie sending entirely. */
    const char *custom_cookie_value = NULL;
    bool custom_cookie_empty = false;
    for (size_t i = 0; i < custom_header_count; i++) {
        if (custom_headers[i] && strncasecmp(custom_headers[i], "Cookie:", 7) == 0) {
            const char *v = custom_headers[i] + 7;
            while (*v == ' ' || *v == '\t') v++;
            if (*v) {
                custom_cookie_value = v;
            } else {
                custom_cookie_empty = true;
            }
            break;
        }
    }
    bool is_options_preflight = (strcasecmp(method, "OPTIONS") == 0);
    t_set_ss = 0;
    if (!custom_cookie_value && !custom_cookie_empty && !is_options_preflight) {
        /* (its SameSite context: cross-site when its site is not the tab's or what started it is cross-site; a
         * top-level navigation's own site is the tab's, only what started it counts) */
        t_cookie_ss = 0;
        if (t_cookie_site[0]) {
            char us_[16], uh_[256];
            int up_;
            /* (the tab's site is schemeful, "https+example.com" (site.h): scheme and registrable domain both the same) */
            const char *tsep = strchr(t_cookie_site, '+');
            bool cross_top = !url_parts(url, us_, sizeof us_, uh_, sizeof uh_, &up_) ||
                             (tsep ? (strlen(us_) != (size_t)(tsep - t_cookie_site) || strncasecmp(us_, t_cookie_site, (size_t)(tsep - t_cookie_site)) ||
                                      strcasecmp(site_of(uh_), tsep + 1))
                                   : strcasecmp(site_of(uh_), t_cookie_site) != 0);
            char sfd_[24] = "", sfm_[24] = "";
            if (xfetch) sscanf(xfetch, " %23s %23s", sfd_, sfm_);
            bool cross_init = xfetch && t_fetch_rank >= 2;
            bool safe = !strcasecmp(method, "GET") || !strcasecmp(method, "HEAD");
            if (!strcmp(sfm_, "navigate") && !strcmp(sfd_, "document")) t_cookie_ss = cross_init ? (safe ? 1 : 2) : 0;
            else t_cookie_ss = cross_top || cross_init ? 2 : 0;
        }
        const char *request_cookies = http_cookie_get_for_request(url);
        t_set_ss = t_cookie_ss;
        t_cookie_ss = 0;
        if (request_cookies && request_cookies[0]) {
            req_len += snprintf(request + req_len, sizeof(request) - req_len,
                               "Cookie: %s\r\n", request_cookies);
            LOGI("Adding cookies to request for %s", host);
        }
    }
    (void)cookies;
    
    (void)cookies;
    /* (Storage Access Headers: a cross-site request that may carry credentials, no storage access granted: "none") */
    if (url_trustworthy(url) && !custom_cookie_empty && !is_options_preflight && (xfetch || own_sfs)) {
        bool cross_ = xfetch ? t_fetch_rank >= 2 : false;
        for (size_t i = 0; !xfetch && i < custom_header_count; i++)
            if (custom_headers[i] && !strncasecmp(custom_headers[i], "Sec-Fetch-Site:", 15) && strstr(custom_headers[i] + 15, "cross-site")) cross_ = true;
        bool own_sfsa_ = false;
        for (size_t i = 0; i < custom_header_count; i++)
            if (custom_headers[i] && !strncasecmp(custom_headers[i], "Sec-Fetch-Storage-Access:", 25)) own_sfsa_ = true;
        if (cross_ && !own_sfsa_) req_len += snprintf(request + req_len, sizeof(request) - req_len, "Sec-Fetch-Storage-Access: none\r\n");
    }

    /* Add final CRLF */
    req_len += snprintf(request + req_len, sizeof(request) - req_len, "\r\n");
    
    /* Connection from the shared keep-alive pool.  A pooled connection the
     * server has meanwhile closed shows up as a failed write or an EOF before
     * any response byte: retry once on a fresh connection (as Chromium does
     * for errors on a reused socket). */
    bool is_head = strcasecmp(method, "HEAD") == 0;
    int conn_attempt = 0;
    bool conn_reused = false;
    TlsClient *client = NULL;
retry_connection:
    /* (HTTP/2 offered on a TLS connection: the web's on a session of h2_pool.inc, a test server's -- a port other than
     *  443 -- one request to a connection) */
    static const char *alpn_h2_[] = { "h2", "http/1.1", NULL };
    bool h2_web_ = is_tls && !strcmp(port, "443") && h2_web_on();
    if (h2_web_ && conn_attempt == 0) {
        bool refused_ = false;
        TlsClient *v_ = h2_pool_stream(host, port, request, (const uint8_t *)postData, postData ? postDataLen : 0, err, errLen, &refused_);
        if (refused_) return false;
        if (v_) { client = v_; conn_reused = true; goto h2_stream_sent; }
    }
    if (is_tls && (strcmp(port, "443") || h2_web_)) tls_next_alpn(alpn_h2_);
    double ca0_ = net_log_on() ? net_log_clock() : 0.0;
    client = conn_pool_acquire(is_tls, host, port, conn_attempt > 0, &conn_reused, err, errLen);
    if (ca0_ > 0.0 && !strcmp(path, "/")) fprintf(stderr, "[net-log] %.1f connection for %s%s: %.1f ms%s\n", ca0_, host, path, net_log_clock() - ca0_, conn_reused ? " (pooled)" : " (new)");
    tls_next_alpn(NULL);
    if (!client) return false;
    {
        const char *al_ = is_tls ? tls_client_alpn(client) : NULL;
        if (al_ && !strcmp(al_, "h2") && h2_web_) {
            H2Sess *s_ = h2_pool_adopt(client, host, port);
            client = NULL;
            TlsClient *v_ = s_ ? h2s_open(s_, request, (const uint8_t *)postData, postData ? postDataLen : 0) : NULL;
            h2_pool_put(s_);
            if (!v_) {
                if (conn_attempt == 0) { conn_attempt++; goto retry_connection; }
                snprintf(err, errLen, "HTTP/2 connection failed");
                return false;
            }
            client = v_;
            goto h2_stream_sent;
        }
        if (al_ && !strcmp(al_, "h2")) {
            char *h2out = NULL;
            size_t h2n = 0;
            tls_client_set_timeouts(client, 60000, 10000);
            bool h2ok = h2_http_exchange(client, request, (const uint8_t *)postData, postData ? postDataLen : 0, &h2out, &h2n, err, errLen);
            conn_pool_release(client, false);
            client = NULL;
            if (!h2ok) return false;
            outBuffer->data = h2out;
            outBuffer->size = h2n;
            if (bodyStream) {
                char *he_ = strstr(h2out, "\r\n\r\n");
                if (he_) {
                    size_t hl_ = (size_t)(he_ - h2out) + 4;
                    if (h2n > hl_ && fwrite(h2out + hl_, 1, h2n - hl_, bodyStream) != h2n - hl_) { snprintf(err, errLen, "Failed to write to file"); free(h2out); outBuffer->data = NULL; return false; }
                    outBuffer->size = hl_;
                    h2out[hl_] = 0;
                }
            }
            goto h2_received;
        }
    }

    ssize_t sent = tls_client_write(client, (unsigned char *)request, strlen(request));
    if (sent < 0) {
        conn_pool_release(client, false);
        if (conn_reused && conn_attempt == 0) { conn_attempt++; goto retry_connection; }
        snprintf(err, errLen, "Failed to send request");
        return false;
    }
    LOGI("HTTP request sent: %zd bytes", sent);
    LOGI("Request headers:\n%.500s", request);
    
    /* Send POST body if present */
    if (postData && postDataLen > 0) {
        sent = tls_client_write(client, (unsigned char *)postData, postDataLen);
        if (sent < 0) {
            conn_pool_release(client, false);
            if (conn_reused && conn_attempt == 0) { conn_attempt++; goto retry_connection; }
            snprintf(err, errLen, "Failed to send POST body");
            return false;
        }
        LOGI("POST body sent: %zd bytes", sent);
    }
    
    /* Set socket timeout */
h2_stream_sent:
    tls_client_set_timeouts(client, 60000, 10000);
    LOGI("Set socket timeout (read=60s, write=10s)");

    /* Read response */
    size_t capacity = CHUNK_SIZE;
    outBuffer->data = malloc(capacity);
    outBuffer->size = 0;
    if (!outBuffer->data) {
        snprintf(err, errLen, "Out of memory");
        conn_pool_release(client, false);
        return false;
    }
    outBuffer->data[0] = '\0';

    unsigned char buf[CHUNK_SIZE];
    ssize_t n = 0;
    time_t start_time = time(NULL);
    const int max_header_time = 30;
    int max_body_time = 300;
    int zero_reads = 0;
    const int max_zero_reads = 6000;
    bool headers_parsed = false;
    size_t header_len_val = 0;
    size_t content_length_val = 0;
    size_t total_size_val = 0;
    bool body_streaming = false;
    size_t body_written = 0;
    /* Message framing (RFC 9112 section 6.3): where this response ends, so
     * the connection can carry the next request.  Without a length (no
     * Content-Length, not chunked) the body runs to EOF and the connection
     * is not reused. */
    bool body_len_known = false;   /* Content-Length present, or no body */
    size_t body_expected = 0;
    bool resp_chunked = false;
    size_t chunk_cursor = 0;       /* body offset of the next chunk-size line */
    bool message_complete = false;
    int cl_state = 0;
    bool conn_keep = true;
    const char *fail_msg = NULL;
    BodyObs obs = { 0 };

    LOGI("Starting to read HTTP response...");
    size_t last_size = 0;
    struct timespec rd_t0_;
    clock_gettime(CLOCK_MONOTONIC, &rd_t0_);
    t_dl_stats.first_ms = -1;
    t_dl_stats.obs_ms = 0;
    t_dl_stats.reads = t_dl_stats.zero = 0;
    t_dl_stats.wire = 0;
    t_dl_stats.reused = conn_reused;
    while (!message_complete) {
        n = tls_client_read(client, buf, sizeof(buf));
        if (n > 0) {
            t_dl_stats.reads++;
            t_dl_stats.wire += (size_t)n;
            if (t_dl_stats.first_ms < 0) {
                struct timespec t1_;
                clock_gettime(CLOCK_MONOTONIC, &t1_);
                t_dl_stats.first_ms = (t1_.tv_sec - rd_t0_.tv_sec) * 1e3 + (t1_.tv_nsec - rd_t0_.tv_nsec) / 1e6;
            }
        }
        if (n < 0) break;                       /* EOF or error */
        if (n == 0) {
            t_dl_stats.zero++;
            if (++zero_reads >= max_zero_reads) break;
            platform_sleep_ms(10);
            int current_max_time = headers_parsed ? max_body_time : max_header_time;
            if (time(NULL) - start_time > current_max_time) {
                LOGE("HTTP read timeout after %d seconds", current_max_time);
                fail_msg = "Download timeout";
                break;
            }
            continue;
        }
        zero_reads = 0;
        if (outBuffer->size > last_size + 1024*1024) {
            LOGE("[DL] Received %zu bytes so far", outBuffer->size);
            last_size = outBuffer->size;
        }
        if (body_streaming) {
            size_t w = fwrite(buf, 1, (size_t)n, bodyStream);
            if (w != (size_t)n) { fail_msg = "Failed to write to file"; break; }
            body_written += w;
        } else {
            if (outBuffer->size + (size_t)n + 1 > capacity) {
                while (outBuffer->size + (size_t)n + 1 > capacity) capacity *= 2;
                char *new_data = realloc(outBuffer->data, capacity);
                if (!new_data) { fail_msg = "Out of memory"; break; }
                outBuffer->data = new_data;
            }
            memcpy(outBuffer->data + outBuffer->size, buf, (size_t)n);
            outBuffer->size += (size_t)n;
            outBuffer->data[outBuffer->size] = '\0';
        }

        if (!headers_parsed) {
            char *header_end = http_header_end(outBuffer->data, outBuffer->size);
            if (header_end) {
                size_t delimiter_len = 4;
                if (strncmp(header_end, "\r\n\r\n", 4) != 0) {   /* (a bare "\n\n" ends the headers: 2 bytes) */
                    delimiter_len = 2;
                }
                header_len_val = (size_t)(header_end - outBuffer->data) + delimiter_len;
                content_length_val = 0;
                cl_state = cl_extract(outBuffer->data, header_len_val, &content_length_val);
                if (cl_state < 0) { fail_msg = "Content-Length values differ"; break; }
                total_size_val = parse_content_range_total_size(outBuffer->data, header_len_val);
                if (total_size_val == 0 && content_length_val > 0) {
                    total_size_val = content_length_val;
                }
                headers_parsed = true;

                /* Framing and connection persistence. */
                char *hdr_end = outBuffer->data + header_len_val;
                int st = 0;
                sscanf(outBuffer->data, "HTTP/%*s %d", &st);
                bool http10 = strncmp(outBuffer->data, "HTTP/1.0", 8) == 0;
                char *conn_hdr = find_response_header(outBuffer->data, outBuffer->data, hdr_end, "connection:");
                size_t conn_len = conn_hdr ? strcspn(conn_hdr, "\r\n") : 0;
                bool says_close = false, says_keep = false;
                for (size_t k = 0; k < conn_len; k++) {
                    if (conn_len - k >= 5 && strncasecmp(conn_hdr + k, "close", 5) == 0) says_close = true;
                    if (conn_len - k >= 10 && strncasecmp(conn_hdr + k, "keep-alive", 10) == 0) says_keep = true;
                }
                if (says_close || (http10 && !says_keep)) conn_keep = false;
                char *te = find_response_header(outBuffer->data, outBuffer->data, hdr_end, "transfer-encoding:");
                size_t te_len = te ? strcspn(te, "\r\n") : 0;
                for (size_t k = 0; te && k + 7 <= te_len; k++)
                    if (strncasecmp(te + k, "chunked", 7) == 0) resp_chunked = true;
                bool has_cl = cl_state > 0;
                if (is_head || (st >= 100 && st < 200) || st == 204 || st == 304) {
                    body_len_known = true;
                    body_expected = 0;
                    resp_chunked = false;
                } else if (resp_chunked) {
                    /* Streamed to a file the chunk framing is kept as is and
                     * the body runs to EOF, as before. */
                    if (bodyStream) { resp_chunked = false; conn_keep = false; }
                } else if (has_cl) {
                    body_len_known = true;
                    body_expected = content_length_val;
                } else {
                    conn_keep = false;                  /* body ends at EOF */
                }
                if (!bodyStream && !is_head) body_obs_start(&obs, outBuffer->data, header_len_val, st, resp_chunked);

                if (content_length_val > 0) {
                    max_body_time = 30 + (int)((content_length_val / (1024ULL * 1024ULL)) * 120);
                    if (max_body_time < 300) max_body_time = 300;
                    if (max_body_time > 7200) max_body_time = 7200;
                    LOGI("Content-Length: %zu bytes, body timeout: %d seconds",
                         content_length_val, max_body_time);
                }
                if (bodyStream) {
                    size_t body_so_far = outBuffer->size > header_len_val ? outBuffer->size - header_len_val : 0;
                    if (body_so_far > 0) {
                        size_t w = fwrite(outBuffer->data + header_len_val, 1, body_so_far, bodyStream);
                        if (w != body_so_far) { fail_msg = "Failed to write to file"; break; }
                        body_written += w;
                    }
                    outBuffer->size = header_len_val;
                    outBuffer->data[outBuffer->size] = '\0';
                    body_streaming = true;
                }
            }
        }

        if (headers_parsed) {
            size_t body_received = body_streaming ? body_written
                                 : (outBuffer->size > header_len_val ? outBuffer->size - header_len_val : 0);
            if (obs.on) {
                size_t lim = body_len_known && body_received > body_expected ? body_expected : body_received;
                if (lim > obs.fed) {
                    struct timespec a_, b_;
                    clock_gettime(CLOCK_MONOTONIC, &a_);
                    body_obs_feed(&obs, (const uint8_t *)outBuffer->data + header_len_val + obs.fed, lim - obs.fed);
                    clock_gettime(CLOCK_MONOTONIC, &b_);
                    t_dl_stats.obs_ms += (b_.tv_sec - a_.tv_sec) * 1e3 + (b_.tv_nsec - a_.tv_nsec) / 1e6;
                }
            }
            if (body_len_known) {
                if (body_received >= body_expected) {
                    message_complete = true;
                    if (body_received > body_expected) conn_keep = false;   /* stray bytes */
                }
            } else if (resp_chunked) {
                size_t end = 0;
                int r = http_chunked_scan(outBuffer->data + header_len_val, body_received, &chunk_cursor, &end);
                if (r > 0) {
                    message_complete = true;
                    if (end < body_received) conn_keep = false;
                } else if (r < 0) {
                    /* malformed framing: a network error (Fetch; Chrome's ERR_INVALID_CHUNKED_ENCODING),
                     * not a wait for an EOF a server keeping the connection never sends */
                    conn_keep = false;
                    fail_msg = "Invalid chunked encoding";
                    break;
                }
            }
            if (state && content_length_val > 0) {
                size_t downloaded = body_received;
                if (downloaded > content_length_val) downloaded = content_length_val;
                download_state_set_progress(state, downloaded, content_length_val);
            }
        }

        int current_max_time = headers_parsed ? max_body_time : max_header_time;
        if (!message_complete && time(NULL) - start_time > current_max_time) {
            LOGE("HTTP read timeout after %d seconds", current_max_time);
            fail_msg = "Download timeout";
            break;
        }
    }

    body_obs_end(&obs);
    if (fail_msg) {
        snprintf(err, errLen, "%s", fail_msg);
        free(outBuffer->data);
        free(outBuffer->headers);
        outBuffer->headers = NULL;
        outBuffer->headers_size = 0;
        outBuffer->data = NULL;
        outBuffer->size = 0;
        conn_pool_release(client, false);
        return false;
    }
    if (outBuffer->size == 0 && body_written == 0 && conn_reused && conn_attempt == 0) {
        /* The pooled connection was closed by the server: retry on a new one. */
        LOGI("Reused connection to %s closed before a response; retrying", host);
        free(outBuffer->data);
        outBuffer->data = NULL;
        conn_pool_release(client, false);
        conn_attempt++;
        goto retry_connection;
    }

    LOGI("Finished reading response: %zu bytes total", outBuffer->size);
    conn_pool_release(client, conn_keep && message_complete);
    client = NULL;
    /* (a body longer than its Content-Length: what follows is not the response's) */
    if (headers_parsed && body_len_known && !body_streaming && outBuffer->data && outBuffer->size > header_len_val + body_expected) {
        outBuffer->size = header_len_val + body_expected;
        outBuffer->data[outBuffer->size] = '\0';
    }
    
h2_received:
    LOGI("Received %zu bytes response", outBuffer->size);
    if (outBuffer->size > 0) {
        char debug_buf[256];
        size_t debug_len = outBuffer->size < 100 ? outBuffer->size : 100;
        for (size_t i = 0; i < debug_len && i < sizeof(debug_buf)-4; i++) {
            unsigned char c = (unsigned char)outBuffer->data[i];
            if (c >= 32 && c < 127) {
                debug_buf[i] = c;
            } else {
                debug_buf[i] = '.';
            }
        }
        debug_buf[debug_len] = '\0';
        LOGI("Response start: [%s]", debug_buf);
    }
    
    char *header_end = http_header_end(outBuffer->data, outBuffer->size);
    /* (a response that ended in its header block, no empty line: those headers and no body, as browsers take it) */
    if (!header_end && outBuffer->data && outBuffer->size >= 5 && outBuffer->size < (1u << 20) && !strncmp(outBuffer->data, "HTTP/", 5) &&
        !memchr(outBuffer->data, 0, outBuffer->size)) {
        bool cr_ = memchr(outBuffer->data, '\r', outBuffer->size) != NULL, lone_ = false;
        /* (a lone CR: no response, as before) */
        for (size_t q_ = 0; q_ < outBuffer->size && !lone_; q_++)
            if (outBuffer->data[q_] == '\r' && (q_ + 1 >= outBuffer->size || outBuffer->data[q_ + 1] != '\n')) lone_ = true;
        const char *tail_ = cr_ ? (outBuffer->data[outBuffer->size - 1] == '\n' ? "\r\n" : "\r\n\r\n") : (outBuffer->data[outBuffer->size - 1] == '\n' ? "\n" : "\n\n");
        size_t tl_ = strlen(tail_);
        char *nd_ = lone_ ? NULL : (char *)realloc(outBuffer->data, outBuffer->size + tl_ + 1);
        if (nd_) {
            memcpy(nd_ + outBuffer->size, tail_, tl_ + 1);
            outBuffer->data = nd_;
            outBuffer->size += tl_;
            header_end = http_header_end(outBuffer->data, outBuffer->size);
        }
    }
    /* (a NUL in the header block: no response, Fetch's "header value" has none) */
    if (header_end && memchr(outBuffer->data, 0, (size_t)(header_end - outBuffer->data))) header_end = NULL;
    /* (a header section that isn't HTTP/1's: a network error) */
    /* (no status line first: no HTTP/1 response, a network error; a byte before it too, RFC 9112 2.2 as browsers apply it) */
    if (header_end && strncmp(outBuffer->data, "HTTP/", 5)) header_end = NULL;
    if (header_end && !strncmp(outBuffer->data, "HTTP/1", 6) && !h1_header_valid(outBuffer->data, (size_t)(header_end - outBuffer->data) + 4 <= outBuffer->size ? (size_t)(header_end - outBuffer->data) + 4 : outBuffer->size)) header_end = NULL;
    if (!header_end) {
        snprintf(err, errLen, "Invalid HTTP response (received %zu bytes)", outBuffer->size);
        free(outBuffer->data);
        free(outBuffer->headers);
        outBuffer->headers = NULL;
        outBuffer->headers_size = 0;
        outBuffer->data = NULL;
        return false;
    }
    
    /* Extract status code */
    int status = 0;
    sscanf(outBuffer->data, "HTTP/%*s %d", &status);
    if (outStatus) *outStatus = status;
    
    LOGI("HTTP status: %d", status);
    
    if (cookies && cookies[0]) {
        LOGI("Sending cookies: %.200s...", cookies);
    }
    
    /* Extract cookies from response headers and store them with domain/path scope
     * (Fetch 4.6: only a credentialed request's; not one without credentials,
     * its empty Cookie header, nor a preflight). */
    char *set_cookie = custom_cookie_empty || is_options_preflight
        ? NULL : find_response_header(outBuffer->data, outBuffer->data, header_end, "set-cookie:");
    while (set_cookie) {

        /* (to the line's end by bytes: a NUL in the value doesn't end it) */
        char *line_end = set_cookie;
        while (line_end < header_end && *line_end != '\r' && *line_end != '\n') line_end++;

        size_t val_len = (size_t)(line_end - set_cookie);
        char val[4096];
        /* (a NUL in it: the cookie ignored, as one with any control character is) */
        if (val_len > 0 && val_len < sizeof(val) && !memchr(set_cookie, 0, val_len)) {
            memcpy(val, set_cookie, val_len);
            val[val_len] = '\0';
            http_cookie_set_for_request(url, val);
            LOGI("Captured cookie from %s", host);
        }
        set_cookie = find_response_header(outBuffer->data, line_end, header_end, "set-cookie:");
    }
    
    /* Handle redirects */
    if (status >= 300 && status < 400 && !(t_http_flags & HTTP_FLAG_MANUAL_REDIRECT)) {
        char *location = find_response_header(outBuffer->data, outBuffer->data, header_end, "location:");
        if (location) {
            char redirect_url[8192];
            size_t i = 0;
            while (*location && *location != '\r' && *location != '\n' && i < sizeof(redirect_url) - 1) {
                redirect_url[i++] = *location++;
            }
            redirect_url[i] = '\0';
            /* A relative Location is relative to this hop's URL. */
            char *abs = wurl_resolve(url, redirect_url);
            if (!abs || strlen(abs) >= sizeof(redirect_url)) {
                snprintf(err, errLen, "Bad redirect to %.200s", redirect_url);
                free(abs);
                free(outBuffer->data);
                free(outBuffer->headers);
                memset(outBuffer, 0, sizeof(*outBuffer));
                return false;
            }
            snprintf(redirect_url, sizeof(redirect_url), "%s", abs);
            free(abs);
            /* (a hop to another origin than the page's: the response tainted, its status not for the page, resource timing) */
            {
                extern void http_rt_note_hop(const char *u);
                http_rt_note_hop(redirect_url);
            }
            /* (upgrade-insecure-requests: a redirect's http URL made https too, Fetch's main fetch for each hop) */
            {
                extern void http_uir_upgrade_redirect(char *u, size_t cap, const char **h, size_t n);
                http_uir_upgrade_redirect(redirect_url, sizeof redirect_url, custom_headers, custom_header_count);
            }

            /* (a Location without a fragment keeps the current URL's, hop by hop, Fetch "HTTP-redirect fetch" step 11;
             * the request lines leave it out) */
            {
                const char *cf = strchr(url, '#');
                if (cf && !strchr(redirect_url, '#') && strlen(redirect_url) + strlen(cf) < sizeof redirect_url)
                    strcat(redirect_url, cf);
            }
            LOGI("Redirect to: %s", redirect_url);
            /* A loop, or the thread's filter (the network process: a page's
             * document doesn't follow a redirect to another site), stops it. */
            bool refused = t_redirects >= HTTP_REDIRECTS_MAX ||
                           (t_redirect_filter && !t_redirect_filter(redirect_url, t_redirect_filter_user));
            if (refused) {
                if (t_redirects >= HTTP_REDIRECTS_MAX) snprintf(err, errLen, "Too many redirects");
                else snprintf(err, errLen, "Redirect to %.200s not followed", redirect_url);
                free(outBuffer->data);
                free(outBuffer->headers);
                memset(outBuffer, 0, sizeof(*outBuffer));
                return false;
            }

            free(outBuffer->data);
        free(outBuffer->headers);
        outBuffer->headers = NULL;
        outBuffer->headers_size = 0;
            outBuffer->data = NULL;
            t_redirects++;
            /* (Fetch "HTTP-redirect fetch" step 12: a 301 or 302 of a POST, a 303 of anything but GET or HEAD, goes on
             * as a GET without its body and its body's headers) */
            bool to_get = method && ((status == 303 && strcasecmp(method, "GET") && strcasecmp(method, "HEAD")) ||
                                     ((status == 301 || status == 302) && !strcasecmp(method, "POST")));
            const char *kept_h[64];
            size_t nk_h = 0;
            if (to_get) {
                for (size_t q = 0; q < custom_header_count && nk_h < 64; q++) {
                    const char *h = custom_headers[q];
                    if (h && (!strncasecmp(h, "Content-Type:", 13) || !strncasecmp(h, "Content-Length:", 15) || !strncasecmp(h, "Content-Encoding:", 17) ||
                              !strncasecmp(h, "Content-Language:", 17) || !strncasecmp(h, "Content-Location:", 17))) continue;
                    kept_h[nk_h++] = h;
                }
            }
            /* (a redirect to another origin than the current URL's, of a request whose origin isn't the current URL's
             * either: its origin tainted, Origin: null from then on, Fetch "HTTP-redirect fetch" step 13) */
            char null_or_[] = "Origin: null";
            const char *tainted_h[64];
            if (!to_get && custom_header_count <= 64) {
                char cur_o[512], loc_o[512];
                url_origin_of(url, cur_o, sizeof cur_o);
                url_origin_of(redirect_url, loc_o, sizeof loc_o);
                bool repl = false;
                for (size_t q = 0; q < custom_header_count; q++) {
                    const char *h = custom_headers[q];
                    tainted_h[q] = h;
                    if (h && !strncasecmp(h, "Origin:", 7)) {
                        const char *v = h + 7;
                        while (*v == ' ') v++;
                        if (strcmp(v, "null") && strcasecmp(cur_o, loc_o) && strcasecmp(v, cur_o)) { tainted_h[q] = null_or_; repl = true; }
                    }
                }
                if (repl) custom_headers = tainted_h;
            }
            bool ok = to_get ? http_request_with_method(redirect_url, "GET", NULL, 0, kept_h, nk_h,
                                                        outBuffer, outStatus, err, errLen, cookies, state, bodyStream)
                             : http_request_with_method(redirect_url, method, postData, postDataLen,
                                                        custom_headers, custom_header_count,
                                                        outBuffer, outStatus, err, errLen, cookies, state, bodyStream);
            t_redirects--;
            return ok;
        }
    }
    
    size_t delimiter_len = 4;
    if ((status < 200 || status >= 300) && !(t_http_flags & HTTP_FLAG_KEEP_ERRORS)) {
        /* Rate limits name when to come back (seconds form): callers that
         * retry read it from the message ("retry-after N"). */
        char *ra = (status == 429 || status == 503)
                       ? find_response_header(outBuffer->data, outBuffer->data, header_end, "retry-after:")
                       : NULL;
        int ra_s = ra && *ra >= '0' && *ra <= '9' ? atoi(ra) : -1;
        if (ra_s >= 0) snprintf(err, errLen, "HTTP error %d (retry-after %d)", status, ra_s);
        else snprintf(err, errLen, "HTTP error %d", status);
        {
            char *ac = find_response_header(outBuffer->data, outBuffer->data, header_end, "access-control-allow-origin:");
            size_t k = 0;
            if (ac) { while (*ac == ' ' || *ac == '\t') ac++; while (ac[k] && ac[k] != '\r' && ac[k] != '\n' && k + 1 < sizeof t_err_acao) { t_err_acao[k] = ac[k]; k++; } }
            t_err_acao[k] = 0;
            t_err_status = status;
            /* (and in the message, for the tab process this answer goes back to: its Resource Timing status) */
            if (k) { size_t el = strlen(err); snprintf(err + el, errLen > el ? errLen - el : 0, " [acao %s]", t_err_acao); }
        }
        /* (a 304's headers kept: the cache merges them into the stored
         * response's, its freshness renewed, RFC 9111 4.3.4) */
        char *keep_h = NULL;
        size_t keep_n = 0;
        if (status == 304) {
            keep_n = (size_t)(header_end - outBuffer->data) + (strncmp(header_end, "\r\n\r\n", 4) ? 2 : 4);
            keep_h = (char *)malloc(keep_n + 1);
            if (keep_h) { memcpy(keep_h, outBuffer->data, keep_n); keep_h[keep_n] = 0; }
            else keep_n = 0;
        }
        free(outBuffer->data);
        free(outBuffer->headers);
        outBuffer->headers = keep_h;
        outBuffer->headers_size = keep_n;
        outBuffer->data = NULL;
        return false;
    }

    /* Capture response headers for callers that need them (CORS, etc.) */
    {
        size_t delimiter_len = 4;
        if (strncmp(header_end, "\r\n\r\n", 4) != 0) {   /* (a bare "\n\n" ends the headers: 2 bytes) */
            delimiter_len = 2;
        }
        size_t header_len = (size_t)(header_end - outBuffer->data) + delimiter_len;
        free(outBuffer->headers);
        outBuffer->headers = (char*)malloc(header_len + 1);
        if (outBuffer->headers) {
            memcpy(outBuffer->headers, outBuffer->data, header_len);
            outBuffer->headers[header_len] = '\0';
            outBuffer->headers_size = header_len;
        }
    }

    if (bodyStream) {
        /* Keep headers in outBuffer so callers can inspect them (e.g., for Content-Range) */
        if (outBuffer->data && outBuffer->size > 0) {
            outBuffer->data[outBuffer->size] = '\0';
        }
        if (outTotalSize) *outTotalSize = total_size_val;
        return true;
    }
    
    if (strncmp(header_end, "\r\n\r\n", 4) != 0) {   /* (a bare "\n\n" ends the headers: 2 bytes) */
        delimiter_len = 2;
    }
    size_t header_len = (size_t)(header_end - outBuffer->data) + delimiter_len;
    if (header_len > outBuffer->size) header_len = outBuffer->size;
    size_t body_len = outBuffer->size - header_len;
    
    char *te_header = find_response_header(outBuffer->data, outBuffer->data, header_end, "transfer-encoding:");
    bool is_chunked = false;
    if (te_header) {
        if (strncasecmp(te_header, "chunked", 7) == 0) {
            is_chunked = true;
            LOGI("Detected chunked transfer encoding");
        }
    }
    
    if (is_chunked) {
        char *src = outBuffer->data + header_len;
        char *dst = outBuffer->data;
        size_t decoded_len = 0;
        
        while (true) {
            char *chunk_start = src;
            char *line_end = strstr(chunk_start, "\r\n");
            if (!line_end) line_end = strchr(chunk_start, '\n');
            if (!line_end) break;
            
            size_t chunk_size = 0;
            for (char *p = chunk_start; p < line_end && *p != ';' && *p != '\r' && *p != '\n'; p++) {
                if (*p >= '0' && *p <= '9') {
                    chunk_size = chunk_size * 16 + (*p - '0');
                } else if (*p >= 'a' && *p <= 'f') {
                    chunk_size = chunk_size * 16 + (*p - 'a' + 10);
                } else if (*p >= 'A' && *p <= 'F') {
                    chunk_size = chunk_size * 16 + (*p - 'A' + 10);
                } else {
                    break;
                }
            }
            
            src = line_end;
            if (*src == '\r') src++;
            if (*src == '\n') src++;
            
            if (chunk_size == 0) {
                break;
            }
            
            if (decoded_len + chunk_size > outBuffer->size - header_len) {
                LOGE("Chunk size %zu would overflow buffer", chunk_size);
                break;
            }
            memmove(dst + decoded_len, src, chunk_size);
            decoded_len += chunk_size;
            src += chunk_size;
            
            if (*src == '\r') src++;
            if (*src == '\n') src++;
        }
        
        dst[decoded_len] = '\0';
        outBuffer->size = decoded_len;
        LOGI("Decoded chunked response: %zu bytes -> %zu bytes", body_len, decoded_len);
    } else {
        memmove(outBuffer->data, outBuffer->data + header_len, body_len);
        outBuffer->data[body_len] = '\0';
        outBuffer->size = body_len;
    }

    bool dict_reg_ = outBuffer->headers && status == 200;
    if (outBuffer->headers && outBuffer->size > 0) {
        char *hdrs = outBuffer->headers;
        char *ce = find_response_header(hdrs, hdrs, hdrs + outBuffer->headers_size, "content-encoding:");
        if (ce) {
            size_t ce_len = strcspn(ce, "\r\n");
            size_t coded = outBuffer->size;
            if (!http_decode_content(outBuffer, ce, ce_len)) {
                /* (the response as it came, its body unreadable: Fetch resolves with the headers, reading the body is what
                 * fails; X-Cyber-Body-Error after the status line says so to fetch.js) */
                LOGI("Failed to decode Content-Encoding: %.*s", (int)(ce_len < 40 ? ce_len : 40), ce);
                const char *mark = "X-Cyber-Body-Error: decode\r\n";
                size_t ml = strlen(mark), hs = outBuffer->headers_size;
                char *eol = memchr(outBuffer->headers, '\n', hs);
                char *nh = eol ? (char *)malloc(hs + ml + 1) : NULL;
                if (nh) {
                    size_t at = (size_t)(eol - outBuffer->headers) + 1;
                    memcpy(nh, outBuffer->headers, at);
                    memcpy(nh + at, mark, ml);
                    memcpy(nh + at + ml, outBuffer->headers + at, hs - at);
                    nh[hs + ml] = 0;
                    free(outBuffer->headers);
                    outBuffer->headers = nh;
                    outBuffer->headers_size = hs + ml;
                    outBuffer->size = 0;
                    if (outBuffer->data) outBuffer->data[0] = 0;
                    return true;
                }
                snprintf(err, errLen, "Failed to decode Content-Encoding: %.*s", (int)(ce_len < 40 ? ce_len : 40), ce);
                free(outBuffer->data);
                free(outBuffer->headers);
                outBuffer->headers = NULL;
                outBuffer->headers_size = 0;
                outBuffer->data = NULL;
                outBuffer->size = 0;
                return false;
            }
            LOGI("Decoded %.*s body: %zu -> %zu bytes", (int)ce_len, ce, coded, outBuffer->size);
            __atomic_add_fetch(&g_coded_responses, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_coded_bytes, (int64_t)coded, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_decoded_bytes, (int64_t)outBuffer->size, __ATOMIC_RELAXED);
        }
    }
    if (outBuffer->headers) http_clear_site_data_cache(url, outBuffer->headers, outBuffer->headers_size);
    /* (Use-As-Dictionary: the decoded body kept as a dictionary for later requests) */
    if (dict_reg_ && outBuffer->headers && outBuffer->data)
        http_dict_register(url, outBuffer->headers, outBuffer->headers_size, (const uint8_t *)outBuffer->data, outBuffer->size);

    if (outTotalSize) *outTotalSize = total_size_val;
    return true;
}

/* Testing: CYBER_URL_MAP names a file of "url-substring|local-path" lines;
 * a GET whose URL contains a substring is answered from that file, so a
 * recorded page (and the scripts it needs) can be replayed exactly. */
typedef struct { char *needle, *path; } UrlMapEntry;
static UrlMapEntry *g_url_map;
static int g_url_map_n = -1;
static pthread_mutex_t g_url_map_mu = PTHREAD_MUTEX_INITIALIZER;

static const char *url_map_lookup(const char *url) {
    pthread_mutex_lock(&g_url_map_mu);
    if (g_url_map_n < 0) {
        g_url_map_n = 0;
        const char *f = getenv("CYBER_URL_MAP");
        FILE *fp = f ? fopen(f, "rb") : NULL;
        char line[4096];
        while (fp && fgets(line, sizeof(line), fp)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *bar = strchr(line, '|');
            if (!bar || bar == line) continue;
            *bar = '\0';
            UrlMapEntry *nm = (UrlMapEntry *)realloc(g_url_map, (size_t)(g_url_map_n + 1) * sizeof(*nm));
            if (!nm) break;
            g_url_map = nm;
            g_url_map[g_url_map_n].needle = strdup(line);
            g_url_map[g_url_map_n].path = strdup(bar + 1);
            g_url_map_n++;
        }
        if (fp) fclose(fp);
    }
    const char *path = NULL;
    for (int i = 0; i < g_url_map_n && !path; i++)
        if (strstr(url, g_url_map[i].needle)) path = g_url_map[i].path;
    pthread_mutex_unlock(&g_url_map_mu);
    return path;
}

static bool url_map_serve(const char *path, HttpBuffer *out, int *outStatus, char *err, size_t errLen) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { if (err && errLen) snprintf(err, errLen, "CYBER_URL_MAP: cannot open %s", path); return false; }
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char *data = (char *)malloc((size_t)(n > 0 ? n : 0) + 1);
    size_t got = data && n > 0 ? fread(data, 1, (size_t)n, fp) : 0;
    fclose(fp);
    if (!data) return false;
    data[got] = '\0';
    out->data = data;
    out->size = got;
    const char *hdr = "HTTP/1.1 200 OK\r\n\r\n";
    out->headers = strdup(hdr);
    out->headers_size = strlen(hdr);
    if (outStatus) *outStatus = 200;
    return true;
}

/* ---- Fetch Metadata (Sec-Fetch-Dest, -Mode, -Site): what a request is for goes with it as
 * "X-Cyber-Fetch: <destination> <mode or -> <initiator origin>" (never sent); each hop writes the headers
 * (http_request_net), to a potentially trustworthy URL only, the site the worst of the hops so far. ---- */
static char g_http_page_origin[512];
static char g_http_page_url[8192];      /* (the document's URL, a subresource request's referrer; no fragment) */
static char g_http_page_refpol[40];     /* (its referrer policy, "" the default) */
void http_set_page_referrer_policy(const char *p) { snprintf(g_http_page_refpol, sizeof g_http_page_refpol, "%s", p ? p : ""); }
/* (upgrade-insecure-requests, CSP: the origins whose documents' policies have it; the page's set anew with each page) */
static char g_uir_origins[16][256];
static int g_uir_n;
void http_note_uir_origin(const char *origin) {
    if (!origin || !origin[0]) return;
    for (int i = 0; i < g_uir_n; i++) if (!strcmp(g_uir_origins[i], origin)) return;
    if (g_uir_n < 16) snprintf(g_uir_origins[g_uir_n++], sizeof g_uir_origins[0], "%s", origin);
}
void http_note_uir_page(void) { http_note_uir_origin(g_http_page_origin); }
const char *http_page_origin(void) { return g_http_page_origin; }
static bool uir_applies(void) {
    const char *o = t_req_ctx.initiator[0] ? t_req_ctx.initiator : g_http_page_origin;
    for (int i = 0; i < g_uir_n; i++) if (!strcmp(g_uir_origins[i], o)) return true;
    return false;
}
static bool hdr_has(const char **h, size_t n, const char *name);
static __thread bool t_rt_crossed;
void http_rt_note_hop(const char *u) {
    size_t olen = strlen(g_http_page_origin);
    if (!olen || strncmp(u, g_http_page_origin, olen) || (u[olen] != '/' && u[olen])) t_rt_crossed = true;
}
void http_uir_upgrade_redirect(char *u, size_t cap, const char **h, size_t n) {
    /* (the network process knows a page's upgrade-insecure-requests by its request's X-Cyber-UIR) */
    if (strncmp(u, "http://", 7) || t_req_ctx.mode == HTTP_MODE_NAVIGATE) return;
    if (!hdr_has(h, n, "X-Cyber-UIR:") && (!g_uir_n || !uir_applies())) return;
    if (hdr_has(h, n, "X-Cyber-Flags:") || strlen(u) + 2 > cap) return;
    memmove(u + 8, u + 7, strlen(u + 7) + 1);
    memcpy(u, "https://", 8);
}
void http_set_page_origin(const char *url) {
    g_uir_n = 0;
    const char *se = url ? strstr(url, "://") : NULL;
    if (!se) { g_http_page_origin[0] = 0; g_http_page_url[0] = 0; return; }
    snprintf(g_http_page_url, sizeof g_http_page_url, "%s", url);
    g_http_page_url[strcspn(g_http_page_url, "#")] = 0;
    const char *pe = se + 3;
    while (*pe && *pe != '/' && *pe != '?' && *pe != '#') pe++;
    size_t n = (size_t)(pe - url);
    if (n >= sizeof g_http_page_origin) n = sizeof g_http_page_origin - 1;
    memcpy(g_http_page_origin, url, n);
    g_http_page_origin[n] = 0;
}
static struct { char url[600]; char dest[2400]; } g_dest_notes[256];
static unsigned g_dest_next;
static void res_lock(void);
static void res_unlock(void);
void http_note_url_destination(const char *url, const char *dest) {
    if (!url || !dest || strlen(url) >= sizeof g_dest_notes[0].url) return;
    res_lock();
    /* (a destination alone, "font": the referrer an earlier note gave kept, the
     * sheet's URL its url() noted.  Replacing it sent no Referer, and
     * apple.com's fonts answer 404 without one) */
    const char *keep = NULL;
    if (!strchr(dest, '|')) {
        unsigned n = g_dest_next < 256 ? g_dest_next : 256;
        for (unsigned k = 0; k < n && !keep; k++) {
            unsigned j = (g_dest_next - 1 - k) % 256;
            if (!strcmp(g_dest_notes[j].url, url)) { keep = strchr(g_dest_notes[j].dest, '|'); if (!keep) break; }
        }
    }
    char merged[sizeof g_dest_notes[0].dest];
    if (keep) { snprintf(merged, sizeof merged, "%s%s", dest, keep); dest = merged; }
    unsigned i = g_dest_next++ % (sizeof g_dest_notes / sizeof g_dest_notes[0]);
    snprintf(g_dest_notes[i].url, sizeof g_dest_notes[i].url, "%s", url);
    snprintf(g_dest_notes[i].dest, sizeof g_dest_notes[i].dest, "%s", dest);
    res_unlock();
}
static bool dest_lookup(const char *url, char *out, size_t cap) {
    bool got = false;
    res_lock();
    unsigned n = g_dest_next < 256 ? g_dest_next : 256;
    for (unsigned k = 0; k < n && !got; k++) {
        unsigned i = (g_dest_next - 1 - k) % 256;
        if (!strcmp(g_dest_notes[i].url, url)) { snprintf(out, cap, "%s", g_dest_notes[i].dest); got = true; }
    }
    res_unlock();
    return got;
}
static __thread const char *t_next_dest;
void http_next_destination(const char *d) { t_next_dest = d; }
/* (a document's own style's subresource: its referrer the document's URL, by the document's policy, unless something
 * noted it already, a sheet's url() say) */
void http_note_style_subresource(const char *url, const char *pol) {
    if (!url || strncmp(url, "http", 4) || !g_http_page_url[0]) return;
    char d[64];
    if (dest_lookup(url, d, sizeof d)) return;
    char note[2200];
    snprintf(note, sizeof note, "|%s|%s", pol && pol[0] ? pol : "-", g_http_page_url);
    http_note_url_destination(url, note);
}
/* (a stylesheet about to be fetched: its destination "style", the referrer its <link> or @import noted
 * kept, else the document's URL by the document's policy.  Noting a bare "style" dropped the referrer:
 * apple.com's /wss/fonts answers 404 without one, and the sheet was fetched again at every layout) */
void http_note_style_sheet(const char *url) {
    if (!url) return;
    char d[2400];
    if (dest_lookup(url, d, sizeof d) && !strncmp(d, "style", 5) && strchr(d, '|')) return;
    if (strncmp(url, "http", 4) || !g_http_page_url[0]) { http_note_url_destination(url, "style"); return; }
    char note[2200];
    snprintf(note, sizeof note, "style|-|%s", g_http_page_url);
    http_note_url_destination(url, note);
}
/* (one more header for the thread's next request, as "Name: value": a frame's Sec-Required-CSP) */
static __thread char t_next_extra[1200];
void http_next_extra_header(const char *h) { snprintf(t_next_extra, sizeof t_next_extra, "%s", h ? h : ""); }
static bool hdr_has(const char **h, size_t n, const char *name) {
    size_t l = strlen(name);
    for (size_t i = 0; i < n; i++) if (h[i] && !strncasecmp(h[i], name, l)) return true;
    return false;
}
/* (scheme, host, port of an origin or URL; false when it has none) */
static bool url_parts(const char *u, char *scheme, size_t sc, char *host, size_t hc, int *port) {
    const char *se = u ? strstr(u, "://") : NULL;
    if (!se || (size_t)(se - u) >= sc) return false;
    memcpy(scheme, u, (size_t)(se - u));
    scheme[se - u] = 0;
    for (char *p = scheme; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char *h = se + 3, *at = h;
    while (*at && *at != '/' && *at != '?' && *at != '#') { if (*at == '@') h = at + 1; at++; }
    const char *he = h, *pp = NULL;
    if (*he == '[') { while (*he && *he != ']') he++; if (*he) he++; }
    else while (*he && *he != ':' && *he != '/' && *he != '?' && *he != '#') he++;
    if (*he == ':') pp = he + 1;
    size_t hl = (size_t)(he - h);
    if (hl >= hc) return false;
    for (size_t i = 0; i < hl; i++) host[i] = (char)tolower((unsigned char)h[i]);
    host[hl] = 0;
    *port = pp && isdigit((unsigned char)*pp) ? atoi(pp) : (!strcmp(scheme, "https") || !strcmp(scheme, "wss") ? 443 : 80);
    return true;
}
static const char *site_of(const char *host) {
    /* (the registrable domain, as its last two labels; an IP address is its own) */
    size_t n = strlen(host);
    if (!n || host[0] == '[' || isdigit((unsigned char)host[n - 1])) return host;
    const char *last = strrchr(host, '.');
    if (!last) return host;
    const char *p = last;
    while (p > host && p[-1] != '.') p--;
    return p == host ? host : p;
    (void)last;
}
/* 0 same-origin, 1 same-site, 2 cross-site (Fetch Metadata's, schemeful) */
static int fetch_site_rank(const char *origin, const char *url) {
    char s1[16], h1[256], s2[16], h2[256];
    int p1, p2;
    if (!url_parts(origin, s1, sizeof s1, h1, sizeof h1, &p1) || !url_parts(url, s2, sizeof s2, h2, sizeof h2, &p2)) return 2;
    if (!strcmp(s1, s2) && !strcmp(h1, h2) && p1 == p2) return 0;
    if (strcmp(s1, s2)) return 2;
    return !strcmp(site_of(h1), site_of(h2)) ? 1 : 2;
}
static bool url_trustworthy(const char *url) {
    char s[16], h[256];
    int p;
    if (!url_parts(url, s, sizeof s, h, sizeof h, &p)) return false;
    if (!strcmp(s, "https") || !strcmp(s, "wss")) return true;
    size_t hl = strlen(h);
    return !strcmp(h, "127.0.0.1") || !strcmp(h, "[::1]") || !strcmp(h, "localhost") ||
           (hl > 10 && !strcmp(h + hl - 10, ".localhost"));
}

static bool http_request_with_method0(const char *url, const char *method,
                                      const char *postData, size_t postDataLen,
                                      const char **custom_headers, size_t custom_header_count,
                                      HttpBuffer *outBuffer, int *outStatus,
                                      char *err, size_t errLen, const char *cookies,
                                      DownloadState *state,
                                      FILE *bodyStream);
static __thread int t_res_depth;
static double wall_ms(void);
static __thread char t_res_dest[24];
static bool raw_header(const char *headers, const char *name, char *out, size_t cap);
static bool http_request_with_method(const char *url, const char *method,
                                     const char *postData, size_t postDataLen,
                                     const char **custom_headers, size_t custom_header_count,
                                     HttpBuffer *outBuffer, int *outStatus,
                                     char *err, size_t errLen, const char *cookies,
                                     DownloadState *state,
                                     FILE *bodyStream) {
    /* (upgrade-insecure-requests: an http request of such a document's, not its own navigation, made https first) */
    char uir_url[8192];
    /* (fetch.js's one-hop requests (X-Cyber-Flags) upgraded there, each hop) */
    if (t_res_depth == 0 && url && !strncmp(url, "http://", 7) && t_req_ctx.mode != HTTP_MODE_NAVIGATE && g_uir_n && uir_applies() &&
        !hdr_has(custom_headers, custom_header_count, "X-Cyber-Flags:")) {
        snprintf(uir_url, sizeof uir_url, "https://%s", url + 7);
        url = uir_url;
    }
    bool outer = t_res_depth == 0 && url && (!strncmp(url, "http", 4)) && t_redirects == 0 &&
                 !hdr_has(custom_headers, custom_header_count, "X-Cyber-Flags:") && t_req_ctx.mode != HTTP_MODE_NAVIGATE;
    double t0 = outer ? wall_ms() : 0;
    int st_ = 0;
    if (outer) { t_res_dest[0] = 0; t_rt_crossed = false; t_err_acao[0] = 0; t_err_status = 0; }
    t_res_depth++;
    bool ok = http_request_with_method0(url, method, postData, postDataLen, custom_headers, custom_header_count, outBuffer,
                                        outStatus ? outStatus : &st_, err, errLen, cookies, state, bodyStream);
    t_res_depth--;
    if (outer) {
        int status = outStatus ? *outStatus : st_;
        const char *h = outBuffer ? outBuffer->headers : NULL;
        if (!status && h && !strncmp(h, "HTTP/", 5)) { const char *sp = strchr(h, ' '); if (sp) status = atoi(sp + 1); }
        if (!status && !h) status = t_err_status;
        /* (an error from the network process: its status and ACAO in the message) */
        if (!h && !ok && err) {
            const char *he = strstr(err, "HTTP error ");
            if (!status && he) status = atoi(he + 11);
            const char *ae = strstr(err, "[acao ");
            if (!t_err_acao[0] && ae) { size_t k = 0; ae += 6; while (ae[k] && ae[k] != ']' && k + 1 < sizeof t_err_acao) { t_err_acao[k] = ae[k]; k++; } t_err_acao[k] = 0; }
        }
        char mime[64] = "", tao_v[320] = "";
        if (h && raw_header(h, "Content-Type", mime, sizeof mime)) { char *semi = strchr(mime, ';'); if (semi) *semi = 0; for (char *q = mime; *q; q++) *q = (char)tolower((unsigned char)*q); }
        size_t olen = strlen(g_http_page_origin);
        bool same = olen && !strncmp(url, g_http_page_origin, olen) && (url[olen] == '/' || !url[olen]);
        bool tao = same || (h && raw_header(h, "Timing-Allow-Origin", tao_v, sizeof tao_v) && (strstr(tao_v, "*") || (olen && strstr(tao_v, g_http_page_origin))));
        const char *dest = t_res_dest[0] ? t_res_dest : t_req_ctx.mode == HTTP_MODE_FRAME ? "iframe" : "other";
        /* (responseStatus: the response's, an error's too, where the page may see it: the final URL of its origin, or a
         * response a CORS check lets through; an opaque one's 0) */
        const char *fin_ = t_last_url[0] ? t_last_url : url;
        bool fsame = olen && !strncmp(fin_, g_http_page_origin, olen) && (fin_[olen] == '/' || !fin_[olen]);
        char acao_[320] = "";
        /* (a CORS check passed: the response's ACAO, or an error response's kept; never a frame's document, no CORS there) */
        bool have_acao = h ? raw_header(h, "Access-Control-Allow-Origin", acao_, sizeof acao_) : (t_err_acao[0] ? (snprintf(acao_, sizeof acao_, "%s", t_err_acao), true) : false);
        bool cors_ok = t_req_ctx.mode != HTTP_MODE_FRAME && have_acao && (!strcmp(acao_, "*") || (olen && !strncmp(acao_, g_http_page_origin, olen)));
        bool expose = (fsame && !t_rt_crossed) || cors_ok;
        http_resource_log_add(url, t0, wall_ms(), expose && status >= 100 && status < 600 ? status : 0, ok && outBuffer ? outBuffer->size : 0, mime, dest, tao);
    }
    return ok;
}
static bool http_request_with_method0(const char *url, const char *method,
                                      const char *postData, size_t postDataLen,
                                      const char **custom_headers, size_t custom_header_count,
                                      HttpBuffer *outBuffer, int *outStatus,
                                      char *err, size_t errLen, const char *cookies,
                                      DownloadState *state,
                                      FILE *bodyStream) {
    /* (what the request is for, unless it says itself: Fetch Metadata) */
    const char *dest_ = t_next_dest;
    t_next_dest = NULL;
    char extra_[1200];
    snprintf(extra_, sizeof extra_, "%s", t_next_extra);
    t_next_extra[0] = 0;
    if (url && t_redirects == 0 && custom_header_count < 60 && !hdr_has(custom_headers, custom_header_count, "X-Cyber-Fetch:") &&
        !hdr_has(custom_headers, custom_header_count, "Sec-Fetch-Dest:") && !hdr_has(custom_headers, custom_header_count, "X-Cyber-Flags:") &&
        (!strncmp(url, "http", 4) || !strncmp(url, "ws", 2))) {
        char d[2400];
        bool cors_note = false, so_note = false;
        const char *el_pol = NULL, *el_ref = NULL;
        if (dest_lookup(url, d, sizeof d)) {
            /* ("<dest>[:cors]|<referrer policy>|<referrer URL or ->": the element's document's, dom_note_request) */
            char *bar = strchr(d, '|');
            if (bar) {
                *bar = 0;
                el_pol = bar + 1;
                char *b2 = strchr(el_pol, '|');
                if (b2) { *b2 = 0; el_ref = b2[1] ? b2 + 1 : NULL; }
            }
            static const char *const pols[] = { "no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
                                                "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url" };
            bool known = false;
            for (int q = 0; el_pol && q < 8; q++) if (!strcasecmp(el_pol, pols[q])) { el_pol = pols[q]; known = true; }
            if (!known) el_pol = NULL;
            /* ("<dest>:cors": a cors-mode request, a module script's or one with crossorigin; its mode taken too when the
             * request names the same destination itself, an image cache's) */
            char *c_ = strchr(d, ':');
            if (dest_) {
                if (c_ && (size_t)(c_ - d) == strlen(dest_) && !strncmp(d, dest_, strlen(dest_))) { cors_note = !strcmp(c_ + 1, "cors"); so_note = !strcmp(c_ + 1, "same-origin"); }
                goto have_dest;
            }
            if (c_) { *c_ = 0; cors_note = !strcmp(c_ + 1, "cors"); so_note = !strcmp(c_ + 1, "same-origin"); }
            /* (no destination: a navigation's note, its referrer only) */
            if (d[0]) dest_ = d;
        }
        have_dest:;
        int mode = t_req_ctx.mode;
        if (!dest_) dest_ = mode == HTTP_MODE_NAVIGATE ? "document" : mode == HTTP_MODE_FRAME ? "iframe" : "empty";
        snprintf(t_res_dest, sizeof t_res_dest, "%s", dest_);
        const char *m = hdr_has(custom_headers, custom_header_count, "Sec-Fetch-Mode:") ? "-" :
                        (mode == HTTP_MODE_NAVIGATE || mode == HTTP_MODE_FRAME) ? "navigate" : so_note ? "same-origin" :
                        mode == HTTP_MODE_CORS || cors_note ? "cors" : "no-cors";
        const char *origin = t_req_ctx.initiator[0] ? t_req_ctx.initiator : g_http_page_origin[0] ? g_http_page_origin : "null";
        /* (the referrer, for each hop to make its Referer of: a subresource's, the document's URL by its policy) */
        bool own_ref = hdr_has(custom_headers, custom_header_count, "Referer:");
        bool nav = mode == HTTP_MODE_NAVIGATE || mode == HTTP_MODE_FRAME;
        const char *pol = el_pol ? el_pol : g_http_page_refpol[0] ? g_http_page_refpol : "strict-origin-when-cross-origin";
        /* (no referrer noted: a subresource's is its document's URL, by the policy, as Chrome sends it) */
        const char *ref = own_ref ? "-" : el_ref ? el_ref : !nav && g_http_page_url[0] ? g_http_page_url : "-";
        char xf[2900];
        snprintf(xf, sizeof xf, "X-Cyber-Fetch: %s %s %s %s %s", dest_, m, origin, pol, ref);
        const char *hs2[64];
        for (size_t i = 0; i < custom_header_count; i++) hs2[i] = custom_headers[i];
        hs2[custom_header_count] = xf;
        size_t nh2 = custom_header_count + 1;
        if (extra_[0]) hs2[nh2++] = extra_;
        /* (the page's upgrade-insecure-requests, for the hops the network process follows) */
        if (g_uir_n && uir_applies() && nh2 < 64) hs2[nh2++] = "X-Cyber-UIR: 1";
        return http_request_with_method(url, method, postData, postDataLen, hs2, nh2, outBuffer, outStatus,
                                        err, errLen, cookies, state, bodyStream);
    }
    if (g_remote) {
        if (!outBuffer || bodyStream || !url) {
            if (err && errLen) snprintf(err, errLen, "not available through the network process");
            return false;
        }
        (void)cookies;
        (void)state;
        /* (The remote sets where it ended: http_set_last_url.) */
        snprintf(t_last_url, sizeof(t_last_url), "%s", url);
        /* (a response may set cookies: document.cookie asked afresh after it, and while it comes) */
        atomic_fetch_add(&g_doc_cookie_gen, 1);
        bool rok = g_remote->request(url, method ? method : "GET", postData, postDataLen,
                                     custom_headers, custom_header_count, outBuffer, outStatus, err, errLen);
        atomic_fetch_add(&g_doc_cookie_gen, 1);
        return rok;
    }
    if (url) snprintf(t_last_url, sizeof(t_last_url), "%s", url);   /* (also when url_map serves it) */
    if (outBuffer && !bodyStream && url && (!method || strcmp(method, "GET") == 0)) {
        const char *path = url_map_lookup(url);
        if (path) return url_map_serve(path, outBuffer, outStatus, err, errLen);
    }
    return http_request_with_method_internal(url, method, postData, postDataLen,
                                             custom_headers, custom_header_count,
                                             outBuffer, outStatus, err, errLen, cookies,
                                             state, bodyStream, NULL);
}

static bool http_request_with_cookies(const char *url, HttpBuffer *outBuffer,
                                      char *err, size_t errLen, const char *cookies,
                                      DownloadState *state,
                                      FILE *bodyStream) {
    return http_request_with_method(url, "GET", NULL, 0, NULL, 0, outBuffer, NULL, err, errLen, cookies, state, bodyStream);
}

static bool http_request(const char *url, HttpBuffer *outBuffer,
                         char *err, size_t errLen,
                         DownloadState *state,
                         FILE *bodyStream) {
    return http_request_with_cookies(url, outBuffer, err, errLen, NULL, state, bodyStream);
}

/* ---- Resource Timing's log, and URLs fetched in cors mode (any thread) ---- */
#define HTTP_RES_MAX 4096
#define HTTP_CORS_MAX 256
typedef struct { char *url; double start, end; int status; size_t size; char mime[64], dest[24]; bool tao; } HttpResRec;
static HttpResRec g_res_log[HTTP_RES_MAX];
static size_t g_res_n;
static char *g_cors_urls[HTTP_CORS_MAX];
static size_t g_cors_n;
static atomic_flag g_res_lock = ATOMIC_FLAG_INIT;
static void res_lock(void) { while (atomic_flag_test_and_set(&g_res_lock)) { } }
static void res_unlock(void) { atomic_flag_clear(&g_res_lock); }

static double wall_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

size_t http_resource_log_count(void)
{
    res_lock();
    size_t n = g_res_n;
    res_unlock();
    return n;
}

bool http_resource_log_read(size_t index, char *url, size_t url_cap, double *start, double *end)
{
    return http_resource_log_read2(index, url, url_cap, start, end, NULL, NULL, NULL, 0, NULL, 0, NULL);
}
bool http_resource_log_read2(size_t index, char *url, size_t url_cap, double *start, double *end, int *status, size_t *size,
                             char *mime, size_t mime_cap, char *dest, size_t dest_cap, bool *tao)
{
    res_lock();
    bool ok = index < g_res_n && index + HTTP_RES_MAX >= g_res_n;
    if (ok) {
        size_t k = index % HTTP_RES_MAX;
        snprintf(url, url_cap, "%s", g_res_log[k].url);
        *start = g_res_log[k].start;
        *end = g_res_log[k].end;
        if (status) *status = g_res_log[k].status;
        if (size) *size = g_res_log[k].size;
        if (mime) snprintf(mime, mime_cap, "%s", g_res_log[k].mime);
        if (dest) snprintf(dest, dest_cap, "%s", g_res_log[k].dest);
        if (tao) *tao = g_res_log[k].tao;
    }
    res_unlock();
    return ok;
}
/* (a fetched resource for Resource Timing: its URL, times (ms since the epoch), status, body size, content type,
 * destination (or the initiator, "fetch"), and whether its timing is the page's to see) */
/* (preloads: a URL <link rel=preload> fetched; its consumer's fetch of it is the same one for Resource Timing, one entry) */
#define HTTP_PRELOAD_MAX 1024
static struct { char *url; int logged; char *integ; bool failed; } g_preloads[HTTP_PRELOAD_MAX];
void http_mark_preload(const char *url)
{
    if (!url) return;
    res_lock();
    int k = -1;
    for (int i = 0; i < HTTP_PRELOAD_MAX && k < 0; i++) if (!g_preloads[i].url) k = i;
    if (k < 0) { k = 0; free(g_preloads[0].url); memmove(&g_preloads[0], &g_preloads[1], sizeof g_preloads[0] * (HTTP_PRELOAD_MAX - 1)); k = HTTP_PRELOAD_MAX - 1; }
    g_preloads[k].url = strdup(url);
    g_preloads[k].logged = 0;
    g_preloads[k].failed = false;
    free(g_preloads[k].integ);
    g_preloads[k].integ = NULL;
    res_unlock();
}
/* (the integrity metadata the preload of url was made with: its consumer's must be the same to use it) */
void http_mark_preload_integrity(const char *url, const char *integ)
{
    if (!url) return;
    res_lock();
    for (int i = HTTP_PRELOAD_MAX - 1; i >= 0; i--)
        if (g_preloads[i].url && !strcmp(g_preloads[i].url, url)) { free(g_preloads[i].integ); g_preloads[i].integ = integ && integ[0] ? strdup(integ) : NULL; break; }
    res_unlock();
}
/* (a preload that came to nothing (its integrity check, its CORS check): a consumer that takes it fails too) */
void http_mark_preload_failed(const char *url)
{
    if (!url) return;
    res_lock();
    for (int i = HTTP_PRELOAD_MAX - 1; i >= 0; i--)
        if (g_preloads[i].url && !strcmp(g_preloads[i].url, url)) { g_preloads[i].failed = true; break; }
    res_unlock();
}
/* (a consumer of url with integrity metadata integ: 0 no preload for it, 1 one to use, 2 one that failed; taken
 * when take, or when it failed) */
int http_take_preload_state(const char *url, const char *integ, bool take)
{
    if (!url) return 0;
    int got = 0;
    if (integ && !integ[0]) integ = NULL;
    res_lock();
    for (int i = 0; i < HTTP_PRELOAD_MAX && !got; i++)
        if (g_preloads[i].url && !strcmp(g_preloads[i].url, url)) {
            const char *pi = g_preloads[i].integ;
            /* (HTML "consume a preloaded resource": a consumer's own integrity metadata, if any, must be the preload's) */
            if (integ && (!pi || strcmp(pi, integ))) break;
            got = g_preloads[i].failed ? 2 : 1;
            if (got == 1 && !take) break;
            free(g_preloads[i].url); g_preloads[i].url = NULL; free(g_preloads[i].integ); g_preloads[i].integ = NULL;
        }
    res_unlock();
    return got;
}
void http_preloads_reset(void)
{
    res_lock();
    for (int i = 0; i < HTTP_PRELOAD_MAX; i++) { free(g_preloads[i].url); g_preloads[i].url = NULL; free(g_preloads[i].integ); g_preloads[i].integ = NULL; }
    res_unlock();
}
/* (url a preload fetched: taken by its consumer, which uses that response, HTML "consume a preloaded resource") */
bool http_take_preload(const char *url, const char *integ)
{
    if (!url) return false;
    bool got = false;
    if (integ && !integ[0]) integ = NULL;
    res_lock();
    for (int i = 0; i < HTTP_PRELOAD_MAX && !got; i++)
        if (g_preloads[i].url && !strcmp(g_preloads[i].url, url)) {
            const char *pi = g_preloads[i].integ;
            if ((pi == NULL) != (integ == NULL) || (pi && strcmp(pi, integ))) break;
            free(g_preloads[i].url); g_preloads[i].url = NULL; free(g_preloads[i].integ); g_preloads[i].integ = NULL; got = true;
        }
    res_unlock();
    return got;
}
void http_resource_log_add(const char *url, double t0, double t1, int status, size_t size, const char *mime, const char *dest, bool tao)
{
    char *c = url ? strdup(url) : NULL;
    if (!c) return;
    res_lock();
    for (int i = 0; i < HTTP_PRELOAD_MAX; i++) {
        if (!g_preloads[i].url || strcmp(g_preloads[i].url, url)) continue;
        if (g_preloads[i].logged++) {
            /* (the consumer's: the preload's entry stands for it) */
            free(g_preloads[i].url);
            g_preloads[i].url = NULL;
            res_unlock();
            free(c);
            return;
        }
        break;
    }
    size_t k = g_res_n++ % HTTP_RES_MAX;
    char *old = g_res_log[k].url;
    g_res_log[k].url = c;
    g_res_log[k].start = t0;
    g_res_log[k].end = t1;
    g_res_log[k].status = status;
    g_res_log[k].size = size;
    snprintf(g_res_log[k].mime, sizeof g_res_log[k].mime, "%s", mime ? mime : "");
    snprintf(g_res_log[k].dest, sizeof g_res_log[k].dest, "%s", dest ? dest : "");
    g_res_log[k].tao = tao;
    res_unlock();
    free(old);
}

void http_mark_cors_url(const char *url)
{
    char *c = url ? strdup(url) : NULL;
    if (!c) return;
    res_lock();
    char **slot = &g_cors_urls[g_cors_n++ % HTTP_CORS_MAX];
    char *old = *slot;
    *slot = c;
    res_unlock();
    free(old);
}

/* ---- what url() request modifiers asked of a URL's fetch ---- */
#define HTTP_NOTE_MAX 128
typedef struct HttpUrlNote { char *url, *origin, *referer, *integrity; int cors; } HttpUrlNote;
static HttpUrlNote g_notes[HTTP_NOTE_MAX];
static size_t g_notes_n;

static bool note_same(const char *a, const char *b) { return a ? (b && !strcmp(a, b)) : !b; }

void http_note_url_request(const char *url, int cors, const char *origin, const char *referer, const char *integrity)
{
    if (!url) return;
    res_lock();
    HttpUrlNote *n = NULL;
    for (size_t i = 0; i < g_notes_n && i < HTTP_NOTE_MAX && !n; i++) if (!strcmp(g_notes[i].url, url)) n = &g_notes[i];
    if (n && n->cors == cors && note_same(n->origin, origin) && note_same(n->referer, referer) && note_same(n->integrity, integrity)) {
        res_unlock();
        return;
    }
    if (!n) {
        n = &g_notes[g_notes_n++ % HTTP_NOTE_MAX];
        free(n->url);
        n->url = strdup(url);
    }
    free(n->origin); free(n->referer); free(n->integrity);
    n->origin = origin ? strdup(origin) : NULL;
    n->referer = referer ? strdup(referer) : NULL;
    n->integrity = integrity ? strdup(integrity) : NULL;
    n->cors = cors;
    if (!n->url) n->url = strdup("");
    res_unlock();
}

int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char *output, int is224);
int mbedtls_sha512(const unsigned char *input, size_t ilen, unsigned char *output, int is384);

/* Whether a body is what integrity metadata says: one of the digests of its strongest algorithm. */
static bool integrity_holds(const char *meta, const unsigned char *body, size_t len)
{
    static const char *const alg[] = { "sha256-", "sha384-", "sha512-" };
    int best = -1;
    for (const char *p = meta; *p; ) {
        while (*p == ' ') p++;
        for (int a = 0; a < 3; a++) if (!strncasecmp(p, alg[a], 7) && a > best) best = a;
        while (*p && *p != ' ') p++;
    }
    if (best < 0) return true;   /* (nothing it knows: nothing asked) */
    unsigned char dg[64];
    size_t dn = best == 0 ? 32 : best == 1 ? 48 : 64;
    if (best == 0 ? mbedtls_sha256(body, len, dg, 0) : mbedtls_sha512(body, len, dg, best == 1)) return false;
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char enc[96];
    size_t o = 0;
    for (size_t i = 0; i < dn; i += 3) {
        unsigned v = (unsigned)dg[i] << 16 | (i + 1 < dn ? (unsigned)dg[i + 1] << 8 : 0) | (i + 2 < dn ? dg[i + 2] : 0);
        enc[o++] = b64[v >> 18];
        enc[o++] = b64[(v >> 12) & 63];
        enc[o++] = i + 1 < dn ? b64[(v >> 6) & 63] : '=';
        enc[o++] = i + 2 < dn ? b64[v & 63] : '=';
    }
    enc[o] = 0;
    for (const char *p = meta; *p; ) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ' && *e != '?') e++;
        if (!strncasecmp(p, alg[best], 7) && (size_t)(e - p - 7) == o && !strncmp(p + 7, enc, o)) return true;
        while (*e && *e != ' ') e++;
        p = e;
    }
    return false;
}

/* A response header's value in a raw header block. */
static bool raw_header(const char *headers, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = headers; p && *p; ) {
        const char *e = strchr(p, '\n');
        if (!strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t k = 0;
            while (*v && *v != '\r' && *v != '\n' && k + 1 < cap) out[k++] = *v++;
            while (k && out[k - 1] == ' ') k--;
            out[k] = 0;
            return true;
        }
        p = e ? e + 1 : NULL;
    }
    return false;
}

/* (the next fetch's Accept header, this thread's: a module's type asks for its own) */
static __thread const char *t_next_accept;
void http_next_accept(const char *a) { t_next_accept = a; }
bool http_get_to_memory(const char *url, HttpBuffer *outBuffer,
                        char *err, size_t errLen) {
    double t0 = wall_ms();
    const char *acc_ = t_next_accept;
    t_next_accept = NULL;
    bool cors = false;
    int n_cors = 0;
    bool noted = false;
    char n_origin[300] = "", n_integ[600] = "", h_origin[320], h_ref[2200];
    const char *hs[6];
    size_t hn = 0;
    res_lock();
    for (size_t i = 0; i < g_cors_n && i < HTTP_CORS_MAX && !cors; i++) cors = !strcmp(g_cors_urls[i], url);
    for (size_t i = 0; i < g_notes_n && i < HTTP_NOTE_MAX && !noted; i++) {
        const HttpUrlNote *n = &g_notes[i];
        if (strcmp(n->url, url)) continue;
        noted = true;
        n_cors = n->cors;
        if (n->origin) snprintf(n_origin, sizeof n_origin, "%s", n->origin);
        if (n->integrity) snprintf(n_integ, sizeof n_integ, "%s", n->integrity);
        if (n->referer && n->referer[0]) { snprintf(h_ref, sizeof h_ref, "Referer: %s", n->referer); hs[hn++] = h_ref; }
    }
    res_unlock();
    /* (cors across origins only; its mode cors whichever) */
    bool cors_mode = cors || n_cors;
    if (n_cors && (!n_origin[0] || (!strncmp(url, n_origin, strlen(n_origin)) && url[strlen(n_origin)] == '/'))) n_cors = 0;
    if (cors_mode) hs[hn++] = "Sec-Fetch-Mode: cors";
    if (n_cors) { snprintf(h_origin, sizeof h_origin, "Origin: %s", n_origin); hs[hn++] = h_origin; }
    /* (a font's or shape image's cors fetch to another origin names the page's origin, as Fetch does: a CDN that
     *  sends Access-Control-Allow-Origin only when asked (Excalidraw's fonts on DigitalOcean Spaces) sends none
     *  otherwise, and the font is refused) */
    else if (cors && g_http_page_origin[0]) {
        size_t olen = strlen(g_http_page_origin);
        if (strncmp(url, g_http_page_origin, olen) || (url[olen] != '/' && url[olen])) {
            snprintf(h_origin, sizeof h_origin, "Origin: %s", g_http_page_origin);
            hs[hn++] = h_origin;
        }
    }
    if (acc_) hs[hn++] = acc_;
    /* (a cors-mode fetch is one to the network process too, which then asks the response for CORS, not ORB: a font
     *  Google serves as text/html with nosniff (Gemini's icons) is a CORS response there, as in Chrome. Another
     *  origin's goes without cookies (a font's credentials mode, same-origin) unless its note asks for them) */
    bool ctx_swap = cors_mode && t_req_ctx.mode == HTTP_MODE_NO_CORS;
    HttpRequestContext ctx_was = t_req_ctx;
    if (ctx_swap) {
        size_t olen = strlen(g_http_page_origin);
        bool same = olen && !strncmp(url, g_http_page_origin, olen) && (url[olen] == '/' || !url[olen]);
        if (!same && n_cors != 2) hs[hn++] = "Cookie:";
        t_req_ctx.mode = HTTP_MODE_CORS;
    }
    bool ok = hn ? http_get_to_memory_with_headers(url, hs, hn, outBuffer, err, errLen)
                 : http_request(url, outBuffer, err, errLen, NULL, NULL);
    if (ctx_swap) t_req_ctx = ctx_was;
    if (ok && noted) {
        const char *why = NULL;
        char acao[320] = "", acac[16] = "";
        if (n_cors) {
            if (!outBuffer->headers || !raw_header(outBuffer->headers, "Access-Control-Allow-Origin", acao, sizeof acao)) why = "no Access-Control-Allow-Origin";
            else if (strcmp(acao, n_origin) && (n_cors == 2 || strcmp(acao, "*"))) why = "Access-Control-Allow-Origin is another origin's";
            else if (n_cors == 2 && (!raw_header(outBuffer->headers, "Access-Control-Allow-Credentials", acac, sizeof acac) || strcmp(acac, "true")))
                why = "no Access-Control-Allow-Credentials";
        }
        if (!why && n_integ[0] && !integrity_holds(n_integ, (const unsigned char *)(outBuffer->data ? outBuffer->data : ""), outBuffer->size))
            why = "integrity mismatch";
        if (why) {
            snprintf(err, errLen, "blocked: %s", why);
            http_free_buffer(outBuffer);
            ok = false;
        }
    }
    (void)t0;
    return ok;
}

bool http_get_to_memory_with_headers(const char *url, const char **headers, size_t headerCount,
                                     HttpBuffer *outBuffer, char *err, size_t errLen) {
    return http_request_with_method(url, "GET", NULL, 0, headers, headerCount,
                                    outBuffer, NULL, err, errLen, NULL, NULL, NULL);
}

bool http_get_to_memory_observed(const char *url, const char **headers, size_t headerCount,
                                 HttpBuffer *outBuffer, char *err, size_t errLen,
                                 HttpBodyObserver observe, void *user) {
    HttpBodyObserver prev = g_body_observer;
    void *prev_user = g_body_observer_user;
    size_t prev_observed = g_body_observed;
    g_body_observer = observe;
    g_body_observer_user = user;
    g_body_observed = 0;
    bool ok = http_get_to_memory_with_headers(url, headers, headerCount, outBuffer, err, errLen);
    /* What could not be observed as it arrived (a gzip body, or framing the
     * incremental decoder gave up on) is observed now, decoded and whole. */
    if (ok && outBuffer->data && g_body_observed < outBuffer->size)
        body_observe(outBuffer->data + g_body_observed, outBuffer->size - g_body_observed);
    g_body_observed = prev_observed;
    g_body_observer = prev;
    g_body_observer_user = prev_user;
    return ok;
}

/* (a navigation's POST, its body observed as it arrives as http_get_to_memory_observed's; observe NULL: none) */
bool http_post_to_memory_observed(const char *url, const char *postData, size_t postDataLen,
                                  const char **headers, size_t headerCount,
                                  HttpBuffer *outBuffer, char *err, size_t errLen,
                                  HttpBodyObserver observe, void *user) {
    HttpBodyObserver prev = g_body_observer;
    void *prev_user = g_body_observer_user;
    size_t prev_observed = g_body_observed;
    g_body_observer = observe;
    g_body_observer_user = user;
    g_body_observed = 0;
    int st = 0;
    bool ok = http_request_with_method(url, "POST", postData, postDataLen, headers, headerCount,
                                       outBuffer, &st, err, errLen, NULL, NULL, NULL);
    if (ok && observe && outBuffer->data && g_body_observed < outBuffer->size)
        body_observe(outBuffer->data + g_body_observed, outBuffer->size - g_body_observed);
    g_body_observed = prev_observed;
    g_body_observer = prev;
    g_body_observer_user = prev_user;
    return ok;
}

bool http_post_to_memory(const char *url, const char *postData, size_t postDataLen,
                         const char **headers, size_t headerCount,
                         HttpBuffer *outBuffer, int *outStatus,
                         char *err, size_t errLen) {
    return http_request_with_method(url, "POST", postData, postDataLen, headers, headerCount,
                                    outBuffer, outStatus, err, errLen, NULL, NULL, NULL);
}

bool http_request_to_memory(const char *url, const char *method,
                            const char *postData, size_t postDataLen,
                            const char **headers, size_t headerCount,
                            HttpBuffer *outBuffer, int *outStatus,
                            char *err, size_t errLen) {
    /* Generic request with no automatic cookies; caller controls credentials. */
    return http_request_with_method(url, method, postData, postDataLen, headers, headerCount,
                                    outBuffer, outStatus, err, errLen, NULL, NULL, NULL);
}

bool http_request_to_memory_observed(const char *url, const char *method,
                                     const char *postData, size_t postDataLen,
                                     const char **headers, size_t headerCount,
                                     HttpBuffer *outBuffer, int *outStatus,
                                     char *err, size_t errLen,
                                     HttpBodyObserver observe, void *user) {
    HttpBodyObserver prev = g_body_observer;
    void *prev_user = g_body_observer_user;
    size_t prev_observed = g_body_observed;
    g_body_observer = observe;
    g_body_observer_user = user;
    g_body_observed = 0;
    bool ok = http_request_with_method(url, method, postData, postDataLen, headers, headerCount,
                                       outBuffer, outStatus, err, errLen, NULL, NULL, NULL);
    g_body_observed = prev_observed;
    g_body_observer = prev;
    g_body_observer_user = prev_user;
    return ok;
}

/* (this thread's response is the observed one, the document streaming in) */
bool http_body_observing(void) { return g_body_observer != NULL; }
/* (the observer set aside while this thread does other work in the observed
 *  request's wait - a frame, whose requests are not the observed body) */
void http_body_observer_pause(void **saved_fn, void **saved_user) {
    *saved_fn = (void *)g_body_observer;
    *saved_user = g_body_observer_user;
    g_body_observer = NULL;
}
void http_body_observer_resume(void *saved_fn, void *saved_user) {
    g_body_observer = (HttpBodyObserver)saved_fn;
    g_body_observer_user = saved_user;
}

void http_body_observe(const char *data, size_t len) {
    if (g_body_observer && len) body_observe(data, len);
}

void http_net_log_stats(void) {
    ConnPoolStats st;
    conn_pool_get_stats(&st);
    long requests = st.connects + st.reuses;
    fprintf(stderr, "[net] %ld requests: %ld new connections, %ld reused (%.0f%%), "
                    "%ld stale, %ld connect failures, %ld waited for the per-host cap\n",
            requests, st.connects, st.reuses,
            requests ? 100.0 * (double)st.reuses / (double)requests : 0.0,
            st.stale, st.connect_failures, st.waits);
    long long coded = (long long)__atomic_load_n(&g_coded_responses, __ATOMIC_RELAXED);
    if (coded)
        fprintf(stderr, "[net] %lld compressed responses: %.1f KB on the wire, %.1f KB decoded\n", coded,
                (double)__atomic_load_n(&g_coded_bytes, __ATOMIC_RELAXED) / 1024.0,
                (double)__atomic_load_n(&g_decoded_bytes, __ATOMIC_RELAXED) / 1024.0);
}

/* n connections to url's origin opened now, in parallel, and parked in the
 * pool: the navigation about to ask for url, and its first subresources,
 * then skip DNS, TCP and TLS (Chrome preconnects for a navigation it is
 * starting while its renderer gets ready).  https only; not in a replay. */
typedef struct PreconnectArg { char host[256], port[8]; } PreconnectArg;
/* (CYBER_NET_LOG's clock for connection lines: the tab's load-trace one) */
static double net_log_clock(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u = { .LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime };
    return (double)(u.QuadPart % 1000000000ull) / 1e4;
}
static int net_log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_NET_LOG") ? 1 : 0;
    return on;
}
static DWORD WINAPI preconnect_one(void *arg) {
    PreconnectArg *a = (PreconnectArg *)arg;
    bool reused = false;
    char err[256];
    double pc0_ = net_log_on() ? net_log_clock() : 0.0;
    static const char *alpn_pc_[] = { "h2", "http/1.1", NULL };
    if (!strcmp(a->port, "443") && h2_web_on()) tls_next_alpn(alpn_pc_);
    TlsClient *c = conn_pool_acquire(true, a->host, a->port, true, &reused, err, sizeof(err));
    tls_next_alpn(NULL);
    if (pc0_ > 0.0) fprintf(stderr, "[net-log] %.1f preconnect %s: %s in %.1f ms\n", pc0_, a->host, c ? "open" : "failed", net_log_clock() - pc0_);
    /* (straight to a request waiting for it; else parked once the server's
     *  post-handshake messages are in, unless one came to wait meanwhile) */
    const char *pal_ = c ? tls_client_alpn(c) : NULL;
    if (!c) conn_pool_preconnected(true, a->host, a->port, NULL, 0);
    else if (pal_ && !strcmp(pal_, "h2")) {
        /* (an HTTP/2 connection: to a request waiting for it, else a session of its own; not parked, whose settling
         *  would read the server's SETTINGS as a stray byte and close it) */
        if (!conn_pool_preconnected(true, a->host, a->port, c, -1)) {
            h2_pool_put(h2_pool_adopt(c, a->host, a->port));
            conn_pool_preconnected(true, a->host, a->port, NULL, 0);
        }
    }
    else if (!conn_pool_preconnected(true, a->host, a->port, c, -1)) {
        bool keep = tls_client_settle(c, 150, 40);
        conn_pool_preconnected(true, a->host, a->port, c, keep ? 1 : 0);
    }
    free(a);
    return 0;
}

void http_preconnect(const char *url, int n) {
    if (getenv("CYBER_REPLAY") || getenv("CYBER_NO_PRECONNECT")) return;
    char host[256], path[64], port[8];
    bool tls = false;
    if (!parse_url_ex(url, host, sizeof(host), path, sizeof(path), port, sizeof(port), &tls, NULL, 0) || !tls) return;
    if (n > 6) n = 6;
    conn_pool_connecting(true, host, port, n);
    for (int i = 0; i < n; i++) {
        PreconnectArg *a = (PreconnectArg *)malloc(sizeof(PreconnectArg));
        HANDLE h = NULL;
        if (a) {
            snprintf(a->host, sizeof(a->host), "%s", host);
            snprintf(a->port, sizeof(a->port), "%s", port);
            h = CreateThread(NULL, 0, preconnect_one, a, 0, NULL);
        }
        if (h) CloseHandle(h);
        else { free(a); conn_pool_preconnected(true, host, port, NULL, 0); }
    }
}

void http_net_close_idle(void) {
    conn_pool_close_idle();
}

void http_free_buffer(HttpBuffer *buffer) {
    if (buffer) {
        if (buffer->data) {
            free(buffer->data);
            buffer->data = NULL;
            buffer->size = 0;
        }
        if (buffer->headers) {
            free(buffer->headers);
            buffer->headers = NULL;
            buffer->headers_size = 0;
        }
    }
}

static bool http_get_to_memory_resumable(const char *url, HttpBuffer *outBuffer,
                                         char *err, size_t errLen) {
    size_t total_expected = 0;
    size_t downloaded = 0;
    int chunks = 0;

    outBuffer->data = NULL;
    outBuffer->size = 0;

    LOGE("[RESUME] Starting resumable download from %s", url);

    while (chunks < MAX_RESUME_CHUNKS) {
        char range_header[64];
        snprintf(range_header, sizeof(range_header), "Range: bytes=%zu-", downloaded);
        const char *headers[] = { range_header };

        HttpBuffer chunk_buffer = {0};
        int status = 0;
        size_t chunk_total_size = 0;

        LOGE("[RESUME] Chunk %d: Range bytes=%zu-", chunks, downloaded);
        bool req_success = http_request_with_method_internal(url, "GET", NULL, 0,
                                                              headers, 1, &chunk_buffer, &status,
                                                              err, errLen, NULL,
                                                              NULL, NULL, &chunk_total_size);
        LOGE("[RESUME] Chunk %d: req_success=%d status=%d chunk_size=%zu total=%zu", chunks, req_success, status, chunk_buffer.size, chunk_total_size);

        if (!req_success) {
            LOGE("[RESUME] Chunk %d: request failed: %s", chunks, err);
            if (downloaded > 0 && chunks > 0) {
                LOGI("Request failed after %zu bytes, assuming EOF", downloaded);
                break;
            }
            http_free_buffer(outBuffer);
            return false;
        }

        if (status == 416) {
            LOGI("Range Not Satisfiable after %zu bytes, download complete", downloaded);
            break;
        }

        if (status != 200 && status != 206) {
            snprintf(err, errLen, "HTTP error %d", status);
            LOGE("[RESUME] Chunk %d: HTTP error %d", chunks, status);
            http_free_buffer(outBuffer);
            return false;
        }

        if (total_expected == 0) {
            total_expected = chunk_total_size;
            if (total_expected == 0 && chunk_buffer.headers) {
                total_expected = parse_content_length_from_headers(chunk_buffer.headers, chunk_buffer.headers_size);
            }
            LOGI("Expected total size: %zu bytes", total_expected);
        }

        /* chunk_buffer.data contains only body data (headers are in chunk_buffer.headers) */
        if (chunk_buffer.size == 0) {
            if (downloaded > 0) {
                LOGI("Empty chunk after %zu bytes, assuming complete", downloaded);
            } else {
                snprintf(err, errLen, "Empty response");
                http_free_buffer(outBuffer);
                return false;
            }
            break;
        }

        /* Append chunk to outBuffer */
        char *new_data = realloc(outBuffer->data, outBuffer->size + chunk_buffer.size + 1);
        if (!new_data) {
            snprintf(err, errLen, "Out of memory");
            http_free_buffer(&chunk_buffer);
            http_free_buffer(outBuffer);
            return false;
        }
        outBuffer->data = new_data;
        memcpy(outBuffer->data + outBuffer->size, chunk_buffer.data, chunk_buffer.size);
        outBuffer->size += chunk_buffer.size;
        outBuffer->data[outBuffer->size] = '\0';

        http_free_buffer(&chunk_buffer);

        downloaded = outBuffer->size;
        LOGE("[RESUME] Chunk %d: appended, downloaded=%zu total_expected=%zu", chunks, downloaded, total_expected);

        if (total_expected > 0 && downloaded >= total_expected) {
            LOGI("Download complete: %zu / %zu bytes", downloaded, total_expected);
            break;
        }

        chunks++;
    }
    LOGE("[RESUME] Download loop exited: chunks=%d downloaded=%zu", chunks, downloaded);

    if (outBuffer->size == 0) {
        snprintf(err, errLen, "No data downloaded");
        return false;
    }

    return true;
}

/* ============================================================================
 * Public API: callback-free file download with shared-state progress
 * ============================================================================ */

static bool http_download_parallel_state(const char *url, const char *filePath,
                                          int num_connections,
                                          DownloadState *state,
                                          char *err, size_t errLen);

bool http_download_to_file(const char *url, const char *filePath,
                           DownloadState *state,
                           char *err, size_t errLen) {
    if (!filePath || !filePath[0]) {
        LOGI("Download to file: no file path specified");
        return true;
    }

    FILE *file = fopen_utf8(filePath, "wb");
    if (!file) {
        if (err && errLen > 0) {
            snprintf(err, errLen, "Failed to open file for writing: %s", filePath);
        }
        return false;
    }

    HttpBuffer buffer = {0};
    bool result = http_request(url, &buffer, err, errLen, state, file);
    
    fflush(file);
    fclose(file);
    http_free_buffer(&buffer);
    
    if (!result) {
        remove_utf8(filePath);
        if (state) download_state_set(state, 5, "Download failed");
        return false;
    }
    
    if (state) {
        download_state_set(state, 4, "Download complete");
    }
    LOGI("Downloaded and saved to %s", filePath);
    return true;
}

/* ============================================================================
 * Parallel range download using pthreads (native TLS stack)
 * ============================================================================ */

#define MAX_PARALLEL_CONNECTIONS 32
#define MIN_CHUNK_SIZE (1024 * 1024)

typedef struct {
    size_t start;
    size_t end;
    char temp_path[512];
    bool success;
    char err[256];
} ChunkInfo;

typedef struct {
    DownloadState *state;
    size_t total_expected;
    PlatformMutex *mutex;
} ParallelState;

typedef struct {
    const char *url;
    const char *cookies;
    ChunkInfo *chunk;
    ParallelState *shared;
} ThreadArgs;

static void* parallel_download_thread(void *arg) {
    ThreadArgs *args = (ThreadArgs *)arg;
    ChunkInfo *chunk = args->chunk;

    FILE *file = fopen_utf8(chunk->temp_path, "wb");
    if (!file) {
        snprintf(chunk->err, sizeof(chunk->err), "Failed to open temp file");
        chunk->success = false;
        return NULL;
    }

    char range_header[64];
    snprintf(range_header, sizeof(range_header), "Range: bytes=%zu-%zu", chunk->start, chunk->end);
    const char *headers[] = { range_header };

    HttpBuffer buffer = {0};
    int status = 0;
    size_t chunk_total_size = 0;

    bool ok = http_request_with_method_internal(args->url, "GET", NULL, 0,
                                                 headers, 1, &buffer, &status,
                                                 chunk->err, sizeof(chunk->err),
                                                 args->cookies,
                                                 NULL, file, &chunk_total_size);

    long actual_size = ftell(file);
    fclose(file);
    http_free_buffer(&buffer);

    if (ok && (status == 200 || status == 206) && actual_size > 0) {
        chunk->success = true;
        platform_mutex_lock(args->shared->mutex);
        if (args->shared->state) {
            args->shared->state->bytes_downloaded += (size_t)actual_size;
        }
        platform_mutex_unlock(args->shared->mutex);
        LOGI("Chunk %zu-%zu downloaded: %ld bytes", chunk->start, chunk->end, actual_size);
    } else {
        chunk->success = false;
        if (actual_size <= 0 && chunk->err[0] == '\0') {
            snprintf(chunk->err, sizeof(chunk->err), "Chunk download failed (HTTP %d)", status);
        }
        LOGE("Chunk %zu-%zu failed: ok=%d status=%d size=%ld err=%s",
             chunk->start, chunk->end, ok, status, actual_size,
             chunk->err[0] ? chunk->err : "unknown");
    }
    return NULL;
}

static bool http_download_parallel_state(const char *url, const char *filePath,
                                          int num_connections,
                                          DownloadState *state,
                                          char *err, size_t errLen) {
    if (!url || !filePath || num_connections < 1) {
        snprintf(err, errLen, "Invalid arguments");
        return false;
    }
    if (num_connections > MAX_PARALLEL_CONNECTIONS) {
        num_connections = MAX_PARALLEL_CONNECTIONS;
    }

    if (state) download_state_set(state, 1, "Getting file size...");
    size_t total_size = 0;
    {
        HttpBuffer buffer = {0};
        int status = 0;
        const char *headers[] = { "Range: bytes=0-0" };
        if (!http_request_with_method_internal(url, "GET", NULL, 0,
                                                headers, 1, &buffer, &status,
                                                err, errLen, NULL,
                                                NULL, NULL, &total_size)) {
            http_free_buffer(&buffer);
            snprintf(err, errLen, "Failed to get file size");
            if (state) download_state_set(state, 5, "Failed to get file size");
            return false;
        }
        http_free_buffer(&buffer);
        if (status != 200 && status != 206) {
            snprintf(err, errLen, "Server returned HTTP %d", status);
            if (state) download_state_set(state, 5, "Range requests not supported");
            return false;
        }
        if (total_size == 0) {
            snprintf(err, errLen, "Could not determine file size");
            if (state) download_state_set(state, 5, "Could not determine file size");
            return false;
        }
    }

    if (state) {
        download_state_set(state, 2, "Downloading...");
        download_state_set_progress(state, 0, total_size);
    }

    ChunkInfo chunks[MAX_PARALLEL_CONNECTIONS];
    int num_chunks = num_connections;
    size_t chunk_size = total_size / num_chunks;
    if (chunk_size < MIN_CHUNK_SIZE) {
        chunk_size = MIN_CHUNK_SIZE;
        num_chunks = (int)((total_size + chunk_size - 1) / chunk_size);
        if (num_chunks > MAX_PARALLEL_CONNECTIONS) {
            num_chunks = MAX_PARALLEL_CONNECTIONS;
            chunk_size = total_size / num_chunks;
        }
    }

    for (int i = 0; i < num_chunks; i++) {
        chunks[i].start = (size_t)i * chunk_size;
        chunks[i].end = (i == num_chunks - 1) ? total_size - 1 : chunks[i].start + chunk_size - 1;
        snprintf(chunks[i].temp_path, sizeof(chunks[i].temp_path), "%s.part_%03d", filePath, i);
        chunks[i].success = false;
        chunks[i].err[0] = '\0';
    }

    ParallelState shared = {
        .state = state,
        .total_expected = total_size,
        .mutex = platform_mutex_create()
    };
    if (!shared.mutex) {
        snprintf(err, errLen, "Failed to create mutex");
        return false;
    }

    pthread_t threads[MAX_PARALLEL_CONNECTIONS];
    ThreadArgs thread_args[MAX_PARALLEL_CONNECTIONS];
    for (int i = 0; i < num_chunks; i++) {
        thread_args[i].url = url;
        thread_args[i].cookies = NULL;
        thread_args[i].chunk = &chunks[i];
        thread_args[i].shared = &shared;
        if (pthread_create(&threads[i], NULL, parallel_download_thread, &thread_args[i]) != 0) {
            for (int j = 0; j < i; j++) pthread_join(threads[j], NULL);
            platform_mutex_destroy(shared.mutex);
            for (int j = 0; j < i; j++) remove_utf8(chunks[j].temp_path);
            snprintf(err, errLen, "Failed to create thread %d", i);
            return false;
        }
        if (i < num_chunks - 1) platform_sleep_ms(num_chunks > 16 ? 50 : 150);
    }

    for (int i = 0; i < num_chunks; i++) {
        pthread_join(threads[i], NULL);
    }

    bool all_success = true;
    for (int i = 0; i < num_chunks; i++) {
        if (!chunks[i].success) all_success = false;
    }

    if (!all_success) {
        for (int retry = 0; retry < 2; retry++) {
            bool any_failed = false;
            for (int i = 0; i < num_chunks; i++) {
                if (!chunks[i].success) {
                    LOGI("Retrying chunk %d (attempt %d)", i, retry + 1);
                    ThreadArgs args = { .url = url, .cookies = NULL,
                                        .chunk = &chunks[i], .shared = &shared };
                    parallel_download_thread(&args);
                    if (!chunks[i].success) any_failed = true;
                }
            }
            if (!any_failed) { all_success = true; break; }
        }
    }

    platform_mutex_destroy(shared.mutex);

    if (!all_success) {
        for (int i = 0; i < num_chunks; i++) remove_utf8(chunks[i].temp_path);
        snprintf(err, errLen, "Some chunks failed to download");
        if (state) download_state_set(state, 5, "Some chunks failed to download");
        return false;
    }

    if (state) download_state_set(state, 3, "Finishing...");
    FILE *out = fopen_utf8(filePath, "wb");
    if (!out) {
        for (int i = 0; i < num_chunks; i++) remove_utf8(chunks[i].temp_path);
        snprintf(err, errLen, "Failed to open output file");
        if (state) download_state_set(state, 5, "Failed to open output file");
        return false;
    }

    for (int i = 0; i < num_chunks; i++) {
        FILE *in = fopen_utf8(chunks[i].temp_path, "rb");
        if (!in) {
            fclose(out); remove_utf8(filePath);
            for (int j = 0; j < num_chunks; j++) remove_utf8(chunks[j].temp_path);
            snprintf(err, errLen, "Failed to open temp file %d", i);
            if (state) download_state_set(state, 5, "Failed to open temp file");
            return false;
        }
        char buf[CHUNK_SIZE];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
            if (fwrite(buf, 1, n, out) != n) {
                fclose(in); fclose(out); remove_utf8(filePath);
                for (int j = 0; j < num_chunks; j++) remove_utf8(chunks[j].temp_path);
                snprintf(err, errLen, "Failed to write to output file");
                if (state) download_state_set(state, 5, "Failed to write to output file");
                return false;
            }
        }
        fclose(in);
        remove_utf8(chunks[i].temp_path);
    }
    fclose(out);

    if (state) {
        download_state_set_progress(state, total_size, total_size);
        download_state_set(state, 4, "Download complete");
    }
    LOGI("Parallel download complete: %s (%zu bytes)", filePath, total_size);
    return true;
}

/* Legacy WebView functions - now no-ops */
void http_download_via_webview(const char *url, void *app) {
    (void)url;
    (void)app;
    LOGI("WebView mode disabled - using native HTTP");
}

#ifdef BE_PLATFORM_ANDROID
void http_download_set_jni_refs(JavaVM *vm, jobject activity) {
    (void)vm;
    (void)activity;
}
#endif

void http_download_load_page(const char *url) {
    (void)url;
}

void http_download_set_cookies(const char *cookies) {
    (void)cookies;
}

void http_download_set_js_session_data(const char *session) {
    (void)session;
}
