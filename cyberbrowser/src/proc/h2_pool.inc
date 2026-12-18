/* h2_pool.inc - HTTP/2 for the web's requests (http_download.c): one connection to an origin carries many requests
 * at once, each a stream.  A session's thread reads the connection and sorts its frames into the streams; a
 * request's thread writes its own HEADERS and DATA frames.
 *
 * mbedTLS takes one call at a time on a connection: every read and write holds the session's io lock.  Frames the
 * reader must answer (SETTINGS and PING acks, window updates) are queued under the state lock (mu) and written once
 * that is let go; the lock order is io, then mu.
 *
 * A stream reads as an HTTP/1.1 response -- a status line, the fields, the body as it comes, its end as EOF -- so the
 * response handling after it (redirects, cookies, content coding, streamed bodies) is HTTP/1.1's as before.
 *
 * Why: YouTube's playlist switch in Chrome takes ~1.1 s on HTTP/2 and ~2.1 s with HTTP/2 turned off (the switch's
 * data request alone 150-180 ms against 400-600 ms here on HTTP/1.1).
 * Off by default (CYBER_H2=1 on): A/B on that switch here 2259 vs 2336 ms median, the switch CPU-bound on the page
 * thread (CPU ~2.1 of 2.3 s), not network-bound as in Chrome.  Off: HTTP/2 offered to test servers only. */

#define H2_IDLE_MS 60000

typedef struct H2Sess H2Sess;
typedef struct H2Strm {
    H2Sess *s;
    uint32_t id;
    uint8_t *buf; size_t n, off, cap;       /* (the response as HTTP/1.1 bytes, not yet read) */
    char *hdr; size_t hdr_n, hdr_cap;       /* (the response's fields, as lines) */
    int64_t send_win;
    bool head_done, ended, failed, released, counted, ended_logged_;
    double t_open, t_sent, t_head, t_data, t_lock; /* (CYBER_H2_LOG: QPC ms) */
    char path[96];
    CONDITION_VARIABLE cv;
    struct H2Strm *next;
} H2Strm;

struct H2Sess {
    TlsClient *tc;
    char key[280];
    CRITICAL_SECTION io, mu;
    CONDITION_VARIABLE cv_win;
    H2 h;                                    /* (frame input, HPACK decoding, the peer's settings, the send window) */
    uint8_t *ctl; size_t ctl_n, ctl_cap;     /* (frames the reader must send, queued under mu) */
    uint32_t next_id, hb_stream;
    bool hb_end;
    int active, max_streams, refs;
    bool dead, goaway;
    uint64_t recv_unacked;
    ULONGLONG last_used;
    H2Strm *streams;
    H2Sess *next;
};

static CRITICAL_SECTION g_h2_mu;
static INIT_ONCE g_h2_once = INIT_ONCE_STATIC_INIT;
static H2Sess *g_h2_list;
static BOOL CALLBACK h2_once_init(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&g_h2_mu); return TRUE; }
static void h2_pool_init(void) { InitOnceExecuteOnce(&g_h2_once, h2_once_init, NULL, NULL); }

static int h2_web_on(void) {
    static int on = -1;
    /* (on by default since 2026-12-18: Google Docs' document came ~40 ms later than Chrome's over HTTP/1.1 -- its first
     * text ~50 ms later.  CYBER_H2=0: HTTP/1.1 to the web) */
    if (on < 0) { const char *e = getenv("CYBER_H2"); on = !(e && e[0] == '0'); }
    return on;
}
static int h2_log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_H2_LOG") ? 1 : 0;
    return on;
}

/* (a frame onto the connection; the caller holds io) */
static bool h2s_raw_frame(H2Sess *s, int type, int flags, uint32_t stream, const uint8_t *payload, size_t n) {
    if (!s->tc) return false;
    uint8_t hd[9] = { (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)type, (uint8_t)flags,
                      (uint8_t)(stream >> 24 & 0x7f), (uint8_t)(stream >> 16), (uint8_t)(stream >> 8), (uint8_t)stream };
    if (!n) return h2_write_all(s->tc, hd, 9);
    /* (header and payload in one write: one TLS record for a small frame) */
    uint8_t small[9 + 1024];
    if (n <= 1024) { memcpy(small, hd, 9); memcpy(small + 9, payload, n); return h2_write_all(s->tc, small, 9 + n); }
    return h2_write_all(s->tc, hd, 9) && h2_write_all(s->tc, payload, n);
}
/* (a frame for the reader's queue; the caller holds mu) */
static void h2s_queue(H2Sess *s, int type, int flags, uint32_t stream, const uint8_t *payload, size_t n) {
    if (!h2_grow(&s->ctl, &s->ctl_cap, s->ctl_n + 9 + n)) return;
    uint8_t *o = s->ctl + s->ctl_n;
    o[0] = (uint8_t)(n >> 16); o[1] = (uint8_t)(n >> 8); o[2] = (uint8_t)n; o[3] = (uint8_t)type; o[4] = (uint8_t)flags;
    o[5] = (uint8_t)(stream >> 24 & 0x7f); o[6] = (uint8_t)(stream >> 16); o[7] = (uint8_t)(stream >> 8); o[8] = (uint8_t)stream;
    if (n) memcpy(o + 9, payload, n);
    s->ctl_n += 9 + n;
}
static void h2s_queue_window(H2Sess *s, uint32_t stream, uint32_t inc) {
    uint8_t b[4] = { (uint8_t)(inc >> 24 & 0x7f), (uint8_t)(inc >> 16), (uint8_t)(inc >> 8), (uint8_t)inc };
    h2s_queue(s, 8, 0, stream, b, 4);
}
/* (the queued frames written) */
static bool h2s_flush(H2Sess *s) {
    bool ok = true;
    EnterCriticalSection(&s->io);
    EnterCriticalSection(&s->mu);
    uint8_t *q = s->ctl;
    size_t qn = s->ctl_n;
    s->ctl = NULL; s->ctl_n = s->ctl_cap = 0;
    LeaveCriticalSection(&s->mu);
    if (qn && s->tc) ok = h2_write_all(s->tc, q, qn);
    LeaveCriticalSection(&s->io);
    free(q);
    return ok;
}

static H2Strm *h2s_find(H2Sess *s, uint32_t id) {
    for (H2Strm *t = s->streams; t; t = t->next) if (t->id == id) return t;
    return NULL;
}
/* (a stream over, ended or failed: no longer counted against the peer's limit; mu held) */
static double h2_qpc_ms(void) {
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (double)q.QuadPart * 1000.0 / (double)f.QuadPart;
}
static int h2_log_on(void);
static void h2s_done(H2Sess *s, H2Strm *t) {
    if (h2_log_on() && t->t_open && !t->ended_logged_) {
        t->ended_logged_ = true;
        double e = h2_qpc_ms();
        fprintf(stderr, "[h2] %s stream %u at %.1f: io lock %.1f, sent %.1f, head %.1f, data %.1f, end %.1f ms%s %s\n", s->key, t->id, t->t_open, t->t_lock - t->t_open, t->t_sent - t->t_open, t->t_head ? t->t_head - t->t_open : -1, t->t_data ? t->t_data - t->t_open : -1, e - t->t_open, t->failed ? " failed" : "", t->path);
    }
    if (t->counted) { t->counted = false; s->active--; }
    s->last_used = GetTickCount64();
    WakeAllConditionVariable(&t->cv);
}
static void h2s_put(H2Strm *t, const void *p, size_t n) {
    if (!n) return;
    if (t->off && t->off == t->n) t->off = t->n = 0;
    else if (t->off > 65536 && t->off * 2 > t->n) { memmove(t->buf, t->buf + t->off, t->n - t->off); t->n -= t->off; t->off = 0; }
    if (!h2_grow(&t->buf, &t->cap, t->n + n)) { t->failed = true; return; }
    memcpy(t->buf + t->n, p, n);
    t->n += n;
}
static void h2s_field(void *ud, const char *name, const char *value) {
    H2Strm *t = (H2Strm *)ud;
    if (!t || t->head_done) return;     /* (trailers, or a stream gone) */
    size_t nl = strlen(name), vl = strlen(value);
    if (!h2_grow((uint8_t **)&t->hdr, &t->hdr_cap, t->hdr_n + nl + vl + 5)) return;
    memcpy(t->hdr + t->hdr_n, name, nl); t->hdr_n += nl;
    memcpy(t->hdr + t->hdr_n, ": ", 2); t->hdr_n += 2;
    memcpy(t->hdr + t->hdr_n, value, vl); t->hdr_n += vl;
    memcpy(t->hdr + t->hdr_n, "\r\n", 2); t->hdr_n += 2;
}

/* (one whole frame; mu held.  false: the connection is to fail) */
static bool h2s_handle(H2Sess *s, int type, int flags, uint32_t sid, const uint8_t *p, size_t len) {
    H2 *h = &s->h;
    switch (type) {
    case 0: {   /* DATA */
        size_t pad = 0, whole = len;
        if (flags & 8) { if (!len) return false; pad = p[0]; p++; len--; if (pad > len) return false; }
        size_t dl = len - pad;
        H2Strm *t = h2s_find(s, sid);
        if (t && !t->t_data && h2_log_on()) t->t_data = h2_qpc_ms();
        if (t && !t->released && !t->failed && dl) { h2s_put(t, p, dl); WakeAllConditionVariable(&t->cv); }
        s->recv_unacked += whole;
        if (s->recv_unacked >= (1u << 20)) { h2s_queue_window(s, 0, (uint32_t)s->recv_unacked); s->recv_unacked = 0; }
        if (t && (flags & 1) && !t->ended) { t->ended = true; h2s_done(s, t); }
        return true;
    }
    case 1: case 9: {   /* HEADERS, CONTINUATION */
        if (type == 1) {
            size_t pad = 0;
            if (flags & 8) { if (!len) return false; pad = p[0]; p++; len--; }
            if (flags & 0x20) { if (len < 5) return false; p += 5; len -= 5; }
            if (pad > len) return false;
            len -= pad;
            h->hblock_n = 0;
            s->hb_stream = sid;
            s->hb_end = (flags & 1) != 0;
        } else if (sid != s->hb_stream) return false;
        if (!h2_grow(&h->hblock, &h->hblock_cap, h->hblock_n + len)) return false;
        memcpy(h->hblock + h->hblock_n, p, len);
        h->hblock_n += len;
        if (flags & 4) {
            H2Strm *t = h2s_find(s, s->hb_stream);
            if (t && (t->released || t->failed)) t = NULL;
            /* (decoded whatever the stream: the table is the connection's) */
            h->status = 0;
            h->on_field = h2s_field;
            h->ud = t && !t->head_done ? t : NULL;
            if (!hp_decode(h, h->hblock, h->hblock_n)) return false;
            h->on_field = NULL;
            h->ud = NULL;
            if (t && !t->head_done) {
                if (h->status >= 200) {
                    char sl[48];
                    int k = snprintf(sl, sizeof sl, "HTTP/1.1 %d \r\n", h->status);
                    h2s_put(t, sl, (size_t)k);
                    if (t->hdr_n) h2s_put(t, t->hdr, t->hdr_n);
                    h2s_put(t, "\r\n", 2);
                    t->head_done = true;
                    if (h2_log_on()) t->t_head = h2_qpc_ms();
                    WakeAllConditionVariable(&t->cv);
                } else t->hdr_n = 0;    /* (an interim response's fields: not the response's) */
            }
            if (t && s->hb_end && !t->ended) { t->ended = true; h2s_done(s, t); }
            else if (!t && s->hb_end) {
                H2Strm *t2 = h2s_find(s, s->hb_stream);
                if (t2 && !t2->ended) { t2->ended = true; h2s_done(s, t2); }
            }
        }
        return true;
    }
    case 3: {   /* RST_STREAM */
        H2Strm *t = h2s_find(s, sid);
        if (t && !t->ended) { t->failed = true; h2s_done(s, t); }
        return true;
    }
    case 4:     /* SETTINGS */
        if (sid) return false;
        if (flags & 1) return true;
        for (size_t i = 0; i + 6 <= len; i += 6) {
            uint32_t id = (uint32_t)p[i] << 8 | p[i + 1];
            uint32_t v = (uint32_t)p[i + 2] << 24 | (uint32_t)p[i + 3] << 16 | (uint32_t)p[i + 4] << 8 | p[i + 5];
            if (id == 3) s->max_streams = v > 1000 ? 1000 : (int)v;
            else if (id == 4) {
                int64_t d = (int64_t)v - h->peer_init_win;
                for (H2Strm *t = s->streams; t; t = t->next) t->send_win += d;
                h->peer_init_win = v;
            } else if (id == 5) h->peer_max_frame = v;
        }
        h->settings_seen = true;
        h2s_queue(s, 4, 1, 0, NULL, 0);
        WakeAllConditionVariable(&s->cv_win);
        return true;
    case 5:     /* PUSH_PROMISE: push is off (our settings) */
        return false;
    case 6:     /* PING */
        if (!(flags & 1) && len == 8) h2s_queue(s, 6, 1, 0, p, 8);
        return true;
    case 7: {   /* GOAWAY: the streams past the last it took were not seen, and fail (a request retries) */
        if (len < 8) return false;
        uint32_t last = ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) & 0x7fffffffu;
        s->goaway = true;
        for (H2Strm *t = s->streams; t; t = t->next) if (t->id > last && !t->ended && !t->failed) { t->failed = true; h2s_done(s, t); }
        return true;
    }
    case 8:     /* WINDOW_UPDATE */
        if (len == 4) {
            uint32_t inc = ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) & 0x7fffffffu;
            if (sid == 0) h->win_conn += inc;
            else { H2Strm *t = h2s_find(s, sid); if (t) t->send_win += inc; }
            WakeAllConditionVariable(&s->cv_win);
        }
        return true;
    default:
        return true;
    }
}

static void h2s_unref(H2Sess *s) {
    EnterCriticalSection(&s->mu);
    bool last = --s->refs == 0;
    LeaveCriticalSection(&s->mu);
    if (!last) return;
    DeleteCriticalSection(&s->io);
    DeleteCriticalSection(&s->mu);
    h2_free(&s->h);
    free(s->ctl);
    free(s);
}

static DWORD WINAPI h2s_thread(void *arg) {
    H2Sess *s = (H2Sess *)arg;
    for (;;) {
        EnterCriticalSection(&s->mu);
        bool stop = s->dead || (s->goaway && !s->active) || (!s->active && GetTickCount64() - s->last_used > H2_IDLE_MS);
        if (stop) s->dead = true;
        LeaveCriticalSection(&s->mu);
        if (stop) break;
        if (!tls_client_readable(s->tc, 200)) continue;
        EnterCriticalSection(&s->io);
        ssize_t k = -1;
        if (h2_grow(&s->h.in, &s->h.in_cap, s->h.in_n + 65536)) k = tls_client_read(s->tc, s->h.in + s->h.in_n, 65536);
        LeaveCriticalSection(&s->io);
        if (k < 0) break;
        if (k == 0) continue;
        s->h.in_n += (size_t)k;
        bool bad = false;
        EnterCriticalSection(&s->mu);
        size_t off = 0;
        while (s->h.in_n - off >= 9) {
            const uint8_t *f = s->h.in + off;
            size_t len = (size_t)f[0] << 16 | (size_t)f[1] << 8 | f[2];
            if (s->h.in_n - off < 9 + len) break;
            uint32_t sid = ((uint32_t)f[5] << 24 | (uint32_t)f[6] << 16 | (uint32_t)f[7] << 8 | f[8]) & 0x7fffffffu;
            if (!h2s_handle(s, f[3], f[4], sid, f + 9, len)) { bad = true; break; }
            off += 9 + len;
        }
        if (!bad) { memmove(s->h.in, s->h.in + off, s->h.in_n - off); s->h.in_n -= off; }
        LeaveCriticalSection(&s->mu);
        if (bad || !h2s_flush(s)) break;
    }
    if (h2_log_on()) fprintf(stderr, "[h2] %s: connection over\n", s->key);
    /* (off the list; the streams still open fail; the connection closed once no writer holds it) */
    EnterCriticalSection(&g_h2_mu);
    for (H2Sess **pp = &g_h2_list; *pp; pp = &(*pp)->next) if (*pp == s) { *pp = s->next; break; }
    LeaveCriticalSection(&g_h2_mu);
    EnterCriticalSection(&s->io);
    EnterCriticalSection(&s->mu);
    s->dead = true;
    for (H2Strm *t = s->streams; t; t = t->next) if (!t->ended && !t->failed) { t->failed = true; h2s_done(s, t); }
    WakeAllConditionVariable(&s->cv_win);
    TlsClient *tc = s->tc;
    s->tc = NULL;
    LeaveCriticalSection(&s->mu);
    LeaveCriticalSection(&s->io);
    conn_pool_release(tc, false);
    h2s_unref(s);
    return 0;
}

/* ---- a stream, as a TlsClient (tls_client.c's vops) ---- */
static ssize_t h2v_read(void *ud, unsigned char *buf, size_t len, unsigned ms) {
    H2Strm *t = (H2Strm *)ud;
    H2Sess *s = t->s;
    EnterCriticalSection(&s->mu);
    while (t->off == t->n && !t->ended && !t->failed) {
        if (!SleepConditionVariableCS(&t->cv, &s->mu, ms ? ms : 60000)) { LeaveCriticalSection(&s->mu); return 0; }
    }
    if (t->off < t->n) {
        size_t k = t->n - t->off < len ? t->n - t->off : len;
        memcpy(buf, t->buf + t->off, k);
        t->off += k;
        LeaveCriticalSection(&s->mu);
        return (ssize_t)k;
    }
    LeaveCriticalSection(&s->mu);
    return -1;
}
static bool h2v_readable(void *ud, unsigned ms) {
    H2Strm *t = (H2Strm *)ud;
    H2Sess *s = t->s;
    EnterCriticalSection(&s->mu);
    if (t->off == t->n && !t->ended && !t->failed) SleepConditionVariableCS(&t->cv, &s->mu, ms);
    bool r = t->off < t->n || t->ended || t->failed;
    LeaveCriticalSection(&s->mu);
    return r;
}
static void h2v_release(void *ud) {
    H2Strm *t = (H2Strm *)ud;
    H2Sess *s = t->s;
    EnterCriticalSection(&s->io);
    EnterCriticalSection(&s->mu);
    bool live = !t->ended && !t->failed && !s->dead;
    t->released = true;
    if (t->counted) h2s_done(s, t);
    for (H2Strm **pp = &s->streams; *pp; pp = &(*pp)->next) if (*pp == t) { *pp = t->next; break; }
    LeaveCriticalSection(&s->mu);
    if (live && s->tc) {    /* (given up before its end: RST_STREAM, CANCEL) */
        uint8_t code[4] = { 0, 0, 0, 8 };
        h2s_raw_frame(s, 3, 0, t->id, code, 4);
    }
    LeaveCriticalSection(&s->io);
    free(t->buf);
    free(t->hdr);
    free(t);
    h2s_unref(s);
}
static const TlsVirtOps g_h2v_ops = { h2v_read, h2v_readable, h2v_release };

/* (an HTTP/1.1 request head as an HTTP/2 header block) */
static bool h2_req_block(const char *req, uint8_t **hb, size_t *hn) {
    size_t hc = 0;
    *hb = NULL; *hn = 0;
    const char *e = strstr(req, "\r\n");
    if (!e) return false;
    char method[32] = "", path[8192] = "", authority[512] = "";
    const char *sp1 = memchr(req, ' ', (size_t)(e - req));
    const char *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(e - sp1 - 1)) : NULL;
    if (!sp1 || !sp2 || (size_t)(sp1 - req) >= sizeof method || (size_t)(sp2 - sp1 - 1) >= sizeof path) return false;
    memcpy(method, req, (size_t)(sp1 - req));
    memcpy(path, sp1 + 1, (size_t)(sp2 - sp1 - 1));
    for (const char *l = e + 2; *l && strncmp(l, "\r\n", 2); ) {
        const char *le = strstr(l, "\r\n");
        if (!le) break;
        const char *col = memchr(l, ':', (size_t)(le - l));
        if (col && (size_t)(col - l) == 4 && !_strnicmp(l, "host", 4)) {
            const char *v = col + 1;
            while (*v == ' ') v++;
            snprintf(authority, sizeof authority, "%.*s", (int)(le - v), v);
        }
        l = le + 2;
    }
    hp_field(hb, hn, &hc, ":method", method);
    hp_field(hb, hn, &hc, ":scheme", "https");
    hp_field(hb, hn, &hc, ":authority", authority);
    hp_field(hb, hn, &hc, ":path", path);
    for (const char *l = e + 2; *l && strncmp(l, "\r\n", 2); ) {
        const char *le = strstr(l, "\r\n");
        if (!le) break;
        const char *col = memchr(l, ':', (size_t)(le - l));
        if (col) {
            char name[128];
            size_t nl = (size_t)(col - l);
            const char *v = col + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = (size_t)(le - v);
            if (nl < sizeof name) {
                memcpy(name, l, nl); name[nl] = 0;
                /* (HTTP/1.1's connection-specific fields have no place in HTTP/2, RFC 9113 8.2.2) */
                static const char *skip[] = { "host", "connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade", "te", NULL };
                bool drop = false;
                for (int k = 0; skip[k]; k++) if (!_stricmp(name, skip[k])) drop = true;
                if (!drop) {
                    char *val = (char *)malloc(vl + 1);
                    if (!val) { free(*hb); *hb = NULL; return false; }
                    memcpy(val, v, vl); val[vl] = 0;
                    hp_field(hb, hn, &hc, name, val);
                    free(val);
                }
            }
        }
        l = le + 2;
    }
    return *hb != NULL;
}

/* A request on the session: its stream as a TlsClient, or NULL (the session is full or over; nothing sent). */
static TlsClient *h2s_open(H2Sess *s, const char *req, const uint8_t *body, size_t body_n) {
    uint8_t *hb = NULL;
    size_t hn = 0;
    if (!h2_req_block(req, &hb, &hn)) return NULL;
    H2Strm *t = (H2Strm *)calloc(1, sizeof *t);
    TlsClient *v = (TlsClient *)calloc(1, sizeof *v);
    if (!t || !v) { free(t); free(v); free(hb); return NULL; }
    InitializeConditionVariable(&t->cv);
    t->s = s;
    if (h2_log_on()) {
        t->t_open = h2_qpc_ms();
        const char *pp = strstr(req, " ");
        if (pp) { size_t k = strcspn(pp + 1, " \r\n"); if (k > sizeof t->path - 1) k = sizeof t->path - 1; memcpy(t->path, pp + 1, k); t->path[k] = 0; }
    }
    EnterCriticalSection(&s->io);
    if (t->t_open) t->t_lock = h2_qpc_ms();
    EnterCriticalSection(&s->mu);
    if (s->dead || s->goaway || !s->tc || s->active >= s->max_streams || s->next_id > 0x7ffffff0u) {
        LeaveCriticalSection(&s->mu);
        LeaveCriticalSection(&s->io);
        free(t); free(v); free(hb);
        return NULL;
    }
    t->id = s->next_id;
    s->next_id += 2;
    t->send_win = s->h.peer_init_win;
    t->counted = true;
    s->active++;
    s->refs++;
    s->last_used = GetTickCount64();
    t->next = s->streams;
    s->streams = t;
    size_t maxf = s->h.peer_max_frame ? s->h.peer_max_frame : 16384;
    LeaveCriticalSection(&s->mu);
    bool ok = true;
    size_t off = 0;
    do {
        size_t k = hn - off > maxf ? maxf : hn - off;
        bool last = off + k == hn;
        int flags = (last ? 4 : 0) | (off == 0 && !body_n ? 1 : 0);
        if (!h2s_raw_frame(s, off == 0 ? 1 : 9, flags, t->id, hb + off, k)) { ok = false; break; }
        off += k;
    } while (off < hn);
    if (t->t_open) t->t_sent = h2_qpc_ms();
    LeaveCriticalSection(&s->io);
    free(hb);
    /* (the body, as the peer's windows allow) */
    while (ok && body_n) {
        EnterCriticalSection(&s->mu);
        ULONGLONG t0 = GetTickCount64();
        int64_t room = 0;
        for (;;) {
            if (s->dead || t->failed || t->ended) { ok = false; break; }
            room = s->h.win_conn < t->send_win ? s->h.win_conn : t->send_win;
            if (room > (int64_t)maxf) room = (int64_t)maxf;
            if (room > 0) break;
            if (GetTickCount64() - t0 > 30000) { ok = false; break; }
            SleepConditionVariableCS(&s->cv_win, &s->mu, 1000);
        }
        size_t k = 0;
        if (ok) {
            k = body_n < (size_t)room ? body_n : (size_t)room;
            s->h.win_conn -= (int64_t)k;
            t->send_win -= (int64_t)k;
        }
        LeaveCriticalSection(&s->mu);
        if (!ok) break;
        EnterCriticalSection(&s->io);
        ok = h2s_raw_frame(s, 0, k == body_n ? 1 : 0, t->id, body, k);
        LeaveCriticalSection(&s->io);
        body += k;
        body_n -= k;
    }
    if (!ok) {
        EnterCriticalSection(&s->mu);
        if (!t->ended && !t->failed) { t->failed = true; h2s_done(s, t); }
        LeaveCriticalSection(&s->mu);
    }
    v->vops = &g_h2v_ops;
    v->vud = t;
    v->connected = true;
    v->space = -1;
    if (s->tc) v->space = s->tc->space;
    snprintf(v->host, sizeof v->host, "%s", s->key);
    v->recv_timeout_ms = 60000;
    return v;
}

/* (a live session to the origin with room for a request: a reference taken) */
static H2Sess *h2_pool_find(const char *key) {
    h2_pool_init();
    H2Sess *best = NULL;
    EnterCriticalSection(&g_h2_mu);
    for (H2Sess *s = g_h2_list; s; s = s->next) {
        if (strcmp(s->key, key)) continue;
        EnterCriticalSection(&s->mu);
        bool ok = !s->dead && !s->goaway && s->active < s->max_streams;
        if (ok && (!best || s->active < best->active)) best = s;
        LeaveCriticalSection(&s->mu);
    }
    if (best) { EnterCriticalSection(&best->mu); best->refs++; LeaveCriticalSection(&best->mu); }
    LeaveCriticalSection(&g_h2_mu);
    return best;
}

/* A request to host:port on an HTTP/2 connection already open: its stream as a TlsClient, or NULL. */
static TlsClient *h2_pool_stream(const char *host, const char *port, const char *req, const uint8_t *body, size_t body_n,
                                 char *err, size_t errLen, bool *refused) {
    *refused = false;
    char key[280];
    snprintf(key, sizeof key, "%s|%s", host, port);
    H2Sess *s = h2_pool_find(key);
    if (!s) return NULL;
    TlsClient *v = NULL;
    if (s->tc && !conn_space_check(s->tc, host, port, err, errLen)) *refused = true;
    else v = h2s_open(s, req, body, body_n);
    h2s_unref(s);
    return v;
}

/* A connection whose server chose h2: made a session (the preface and settings sent, its reader started) and put on
 * the pool's list.  The session holds the connection (still counted in the pool) until it is over.  NULL: closed. */
static H2Sess *h2_pool_adopt(TlsClient *tc, const char *host, const char *port) {
    h2_pool_init();
    H2Sess *s = (H2Sess *)calloc(1, sizeof *s);
    if (!s) { conn_pool_release(tc, false); return NULL; }
    s->tc = tc;
    snprintf(s->key, sizeof s->key, "%s|%s", host, port);
    InitializeCriticalSection(&s->io);
    InitializeCriticalSection(&s->mu);
    InitializeConditionVariable(&s->cv_win);
    s->h.tc = tc;
    s->h.win_conn = s->h.win_stream = s->h.peer_init_win = 65535;
    s->h.peer_max_frame = 16384;
    s->h.dyn_max = 4096;
    s->next_id = 1;
    s->max_streams = 100;
    s->refs = 2;            /* (its reader; the caller, until h2_pool_put) */
    s->last_used = GetTickCount64();
    tls_client_set_timeouts(tc, 10000, 10000);
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* (our settings: no push, a big window for what comes) */
    uint8_t st[12] = { 0, 2, 0, 0, 0, 0, 0, 4, 0x3f, 0xff, 0xff, 0xff };
    uint8_t wu[4] = { 0x3f, 0xff, 0x00, 0x00 };
    bool ok = h2_write_all(tc, (const uint8_t *)preface, sizeof preface - 1) && h2s_raw_frame(s, 4, 0, 0, st, sizeof st) &&
              h2s_raw_frame(s, 8, 0, 0, wu, 4);
    HANDLE th = ok ? CreateThread(NULL, 256 * 1024, h2s_thread, s, 0, NULL) : NULL;
    if (!th) {
        conn_pool_release(tc, false);
        DeleteCriticalSection(&s->io);
        DeleteCriticalSection(&s->mu);
        free(s);
        return NULL;
    }
    CloseHandle(th);
    EnterCriticalSection(&g_h2_mu);
    s->next = g_h2_list;
    g_h2_list = s;
    LeaveCriticalSection(&g_h2_mu);
    if (h2_log_on()) fprintf(stderr, "[h2] %s: connection made\n", s->key);
    return s;
}
static void h2_pool_put(H2Sess *s) { if (s) h2s_unref(s); }
