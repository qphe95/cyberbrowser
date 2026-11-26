/* ws_h2.inc - WebSockets over HTTP/2 (RFC 8441) for net_main.c's ws_thread: one connection, one stream (1), the
 * extended CONNECT handshake, then the WebSocket's frames in DATA frames.  HPACK (RFC 7541): requests sent as literals
 * without indexing and without Huffman coding; responses decoded in full (indexed fields, the dynamic table, Huffman).
 * Flow control: what is received is given back at once (WINDOW_UPDATE); what is sent waits for the peer's windows. */

#include "hpack_tables.inc"

/* (whole writes on the connection) */
static bool h2_write_all(TlsClient *tc, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t k = tls_client_write(tc, p, n);
        if (k <= 0) return false;
        p += k; n -= (size_t)k;
    }
    return true;
}

typedef struct H2Field { char *name, *value; } H2Field;
typedef struct H2 {
    TlsClient *tc;
    uint8_t *in; size_t in_n, in_cap;           /* raw bytes from the peer, not yet a whole frame */
    uint8_t *data; size_t data_n, data_cap;     /* the stream's DATA payload, not yet taken */
    int64_t win_conn, win_stream;               /* what the peer lets us send */
    int64_t peer_init_win;                      /* its SETTINGS_INITIAL_WINDOW_SIZE */
    uint32_t peer_max_frame;
    bool settings_seen, connect_protocol, remote_closed, failed, headers_done;
    int status;
    char proto[256], ext[256];
    /* (HPACK decoding state) */
    H2Field *dyn; size_t dyn_n, dyn_cap, dyn_size, dyn_max;
    uint8_t *hblock; size_t hblock_n, hblock_cap;   /* a header block across CONTINUATION frames */
    void (*on_cookie)(void *ud, const char *v);
    void (*on_field)(void *ud, const char *name, const char *value);   /* (each response field, pseudo-headers aside) */
    void (*on_block)(void *ud, int status);                            /* (a header block ended) */
    void *ud;
} H2;

static bool h2_grow(uint8_t **p, size_t *cap, size_t need) {
    if (need <= *cap) return true;
    size_t nc = *cap ? *cap : 4096;
    while (nc < need) nc *= 2;
    uint8_t *n = (uint8_t *)realloc(*p, nc);
    if (!n) return false;
    *p = n; *cap = nc;
    return true;
}
static bool h2_frame(H2 *h, int type, int flags, uint32_t stream, const uint8_t *payload, size_t n) {
    uint8_t hd[9] = { (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)type, (uint8_t)flags,
                      (uint8_t)(stream >> 24 & 0x7f), (uint8_t)(stream >> 16), (uint8_t)(stream >> 8), (uint8_t)stream };
    if (!h2_write_all(h->tc, hd, 9)) return false;
    return !n || h2_write_all(h->tc, payload, n);
}
static void h2_window_update(H2 *h, uint32_t stream, uint32_t inc) {
    uint8_t b[4] = { (uint8_t)(inc >> 24 & 0x7f), (uint8_t)(inc >> 16), (uint8_t)(inc >> 8), (uint8_t)inc };
    h2_frame(h, 8, 0, stream, b, 4);
}

/* ---- HPACK ---- */
static void hp_put_int(uint8_t **o, size_t *n, size_t *cap, int prefix_bits, uint8_t first, size_t v) {
    size_t max = ((size_t)1 << prefix_bits) - 1;
    h2_grow(o, cap, *n + 16);
    if (v < max) { (*o)[(*n)++] = (uint8_t)(first | v); return; }
    (*o)[(*n)++] = (uint8_t)(first | max);
    v -= max;
    while (v >= 128) { (*o)[(*n)++] = (uint8_t)(v % 128 + 128); v /= 128; }
    (*o)[(*n)++] = (uint8_t)v;
}
static void hp_put_str(uint8_t **o, size_t *n, size_t *cap, const char *s, size_t l) {
    hp_put_int(o, n, cap, 7, 0, l);
    h2_grow(o, cap, *n + l);
    memcpy(*o + *n, s, l);
    *n += l;
}
/* (a field, a literal not indexed, its name lowercase) */
static void hp_field(uint8_t **o, size_t *n, size_t *cap, const char *name, const char *value) {
    h2_grow(o, cap, *n + 1);
    (*o)[(*n)++] = 0x00;
    char lname[128];
    size_t nl = strlen(name);
    if (nl >= sizeof lname) nl = sizeof lname - 1;
    for (size_t i = 0; i < nl; i++) lname[i] = (char)tolower((unsigned char)name[i]);
    hp_put_str(o, n, cap, lname, nl);
    hp_put_str(o, n, cap, value, strlen(value));
}
static bool hp_get_int(const uint8_t **p, const uint8_t *end, int prefix_bits, size_t *out) {
    if (*p >= end) return false;
    size_t max = ((size_t)1 << prefix_bits) - 1, v = **p & max;
    (*p)++;
    if (v < max) { *out = v; return true; }
    int shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        v += (size_t)(b & 127) << shift;
        shift += 7;
        if (!(b & 128)) { *out = v; return true; }
        if (shift > 28) return false;
    }
    return false;
}
/* (a Huffman-coded string, RFC 7541 5.2 and Appendix B) */
static char *hp_huffman(const uint8_t *s, size_t n) {
    char *out = (char *)malloc(n * 2 + 1);
    if (!out) return NULL;
    size_t o = 0;
    uint32_t cur = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        for (int b = 7; b >= 0; b--) {
            cur = cur << 1 | (uint32_t)(s[i] >> b & 1);
            bits++;
            if (bits < 5) continue;
            int sym = -1;
            for (int k = 0; k < 257; k++) if (g_hpack_huff_len[k] == bits && g_hpack_huff_code[k] == cur) { sym = k; break; }
            if (sym == 256) { free(out); return NULL; }     /* (EOS in a string: an error) */
            if (sym >= 0) { out[o++] = (char)sym; cur = 0; bits = 0; }
            else if (bits > 30) { free(out); return NULL; }
        }
    }
    /* (padding: at most 7 bits, all ones) */
    if (bits > 7 || (bits && cur != ((1u << bits) - 1))) { free(out); return NULL; }
    out[o] = 0;
    return out;
}
static char *hp_get_str(const uint8_t **p, const uint8_t *end) {
    if (*p >= end) return NULL;
    bool huff = (**p & 0x80) != 0;
    size_t l;
    if (!hp_get_int(p, end, 7, &l) || (size_t)(end - *p) < l) return NULL;
    char *r;
    if (huff) r = hp_huffman(*p, l);
    else { r = (char *)malloc(l + 1); if (r) { memcpy(r, *p, l); r[l] = 0; } }
    *p += l;
    return r;
}
static void hp_dyn_evict(H2 *h) {
    while (h->dyn_n && h->dyn_size > h->dyn_max) {
        H2Field *f = &h->dyn[h->dyn_n - 1];     /* (the oldest: the end) */
        h->dyn_size -= strlen(f->name) + strlen(f->value) + 32;
        free(f->name); free(f->value);
        h->dyn_n--;
    }
}
static void hp_dyn_add(H2 *h, const char *name, const char *value) {
    size_t sz = strlen(name) + strlen(value) + 32;
    if (sz > h->dyn_max) {
        /* (bigger than the table: the table emptied, RFC 7541 4.4) */
        for (size_t i = 0; i < h->dyn_n; i++) { free(h->dyn[i].name); free(h->dyn[i].value); }
        h->dyn_n = 0; h->dyn_size = 0;
        return;
    }
    if (h->dyn_n == h->dyn_cap) {
        size_t nc = h->dyn_cap ? h->dyn_cap * 2 : 16;
        H2Field *n = (H2Field *)realloc(h->dyn, nc * sizeof *n);
        if (!n) return;
        h->dyn = n; h->dyn_cap = nc;
    }
    memmove(h->dyn + 1, h->dyn, h->dyn_n * sizeof *h->dyn);   /* (newest first) */
    h->dyn[0].name = strdup(name); h->dyn[0].value = strdup(value);
    h->dyn_n++;
    h->dyn_size += sz;
    hp_dyn_evict(h);
}
static bool hp_index(H2 *h, size_t i, const char **name, const char **value) {
    if (i == 0) return false;
    if (i <= 61) { *name = g_hpack_static[i - 1][0]; *value = g_hpack_static[i - 1][1]; return true; }
    i -= 62;
    if (i >= h->dyn_n) return false;
    *name = h->dyn[i].name; *value = h->dyn[i].value;
    return true;
}
static void h2_got_field(H2 *h, const char *name, const char *value) {
    if (!strcmp(name, ":status")) h->status = atoi(value);
    else if (!strcmp(name, "sec-websocket-protocol")) snprintf(h->proto, sizeof h->proto, "%s", value);
    else if (!strcmp(name, "sec-websocket-extensions")) snprintf(h->ext, sizeof h->ext, "%s", value);
    else if (!strcmp(name, "set-cookie") && h->on_cookie) h->on_cookie(h->ud, value);
    if (name[0] != ':' && h->on_field) h->on_field(h->ud, name, value);
}
static bool hp_decode(H2 *h, const uint8_t *p, size_t n) {
    const uint8_t *end = p + n;
    while (p < end) {
        uint8_t b = *p;
        if (b & 0x80) {
            size_t i; const char *nm, *v;
            if (!hp_get_int(&p, end, 7, &i) || !hp_index(h, i, &nm, &v)) return false;
            h2_got_field(h, nm, v);
        } else if ((b & 0xE0) == 0x20) {
            size_t sz;
            if (!hp_get_int(&p, end, 5, &sz)) return false;
            h->dyn_max = sz;
            hp_dyn_evict(h);
        } else {
            bool incr = (b & 0xC0) == 0x40;
            int prefix = incr ? 6 : 4;
            size_t i;
            if (!hp_get_int(&p, end, prefix, &i)) return false;
            char *name = NULL, *value = NULL;
            if (i) { const char *nm, *v; if (!hp_index(h, i, &nm, &v)) return false; name = strdup(nm); }
            else name = hp_get_str(&p, end);
            value = name ? hp_get_str(&p, end) : NULL;
            if (!name || !value) { free(name); free(value); return false; }
            h2_got_field(h, name, value);
            if (incr) hp_dyn_add(h, name, value);
            free(name); free(value);
        }
    }
    return true;
}

/* ---- frames ---- */
/* (one whole frame in h->in: handled; false when the connection is to fail) */
static bool h2_handle(H2 *h, int type, int flags, uint32_t stream, const uint8_t *p, size_t len) {
    switch (type) {
    case 0: {   /* DATA */
        size_t pad = 0;
        if (flags & 8) { if (!len) return false; pad = p[0]; p++; len--; if (pad > len) return false; }
        size_t dl = len - pad;
        if (stream == 1 && dl) {
            if (!h2_grow(&h->data, &h->data_cap, h->data_n + dl)) return false;
            memcpy(h->data + h->data_n, p, dl);
            h->data_n += dl;
        }
        size_t used = len + ((flags & 8) ? 1 : 0);
        if (used) { h2_window_update(h, 0, (uint32_t)used); if (stream == 1 && !(flags & 1)) h2_window_update(h, 1, (uint32_t)used); }
        if (stream == 1 && (flags & 1)) h->remote_closed = true;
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
        }
        if (!h2_grow(&h->hblock, &h->hblock_cap, h->hblock_n + len)) return false;
        memcpy(h->hblock + h->hblock_n, p, len);
        h->hblock_n += len;
        if (flags & 4) {
            if (!hp_decode(h, h->hblock, h->hblock_n)) return false;
            if (stream == 1) h->headers_done = true;
            if (stream == 1 && h->on_block) h->on_block(h->ud, h->status);
        }
        if (stream == 1 && (flags & 1)) h->remote_closed = true;
        return true;
    }
    case 3:     /* RST_STREAM */
        if (stream == 1) { h->remote_closed = true; h->failed = true; }
        return true;
    case 4:     /* SETTINGS */
        if (flags & 1) return true;     /* (our settings acknowledged) */
        for (size_t i = 0; i + 6 <= len; i += 6) {
            uint32_t id = (uint32_t)p[i] << 8 | p[i + 1];
            uint32_t v = (uint32_t)p[i + 2] << 24 | (uint32_t)p[i + 3] << 16 | (uint32_t)p[i + 4] << 8 | p[i + 5];
            if (id == 4) { h->win_stream += (int64_t)v - h->peer_init_win; h->peer_init_win = v; }
            else if (id == 5) h->peer_max_frame = v;
            else if (id == 8) h->connect_protocol = v == 1;
        }
        h->settings_seen = true;
        return h2_frame(h, 4, 1, 0, NULL, 0);
    case 6:     /* PING */
        if (!(flags & 1) && len == 8) return h2_frame(h, 6, 1, 0, p, 8);
        return true;
    case 7:     /* GOAWAY */
        h->remote_closed = true;
        if (!h->headers_done) h->failed = true;
        return true;
    case 8:     /* WINDOW_UPDATE */
        if (len == 4) {
            uint32_t inc = ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) & 0x7fffffffu;
            if (stream == 0) h->win_conn += inc; else if (stream == 1) h->win_stream += inc;
        }
        return true;
    default:
        return true;
    }
}
/* (read what is there, within ms, and handle the whole frames; false: the connection failed or closed) */
static bool h2_pump(H2 *h, unsigned ms) {
    if (!tls_client_readable(h->tc, ms)) return true;
    if (!h2_grow(&h->in, &h->in_cap, h->in_n + 65536)) return false;
    ssize_t k = tls_client_read(h->tc, h->in + h->in_n, 65536);
    if (k < 0) { h->remote_closed = true; return false; }
    if (k == 0) return true;    /* (nothing for the application: a TLS record of its own) */
    h->in_n += (size_t)k;
    size_t off = 0;
    while (h->in_n - off >= 9) {
        const uint8_t *f = h->in + off;
        size_t len = (size_t)f[0] << 16 | (size_t)f[1] << 8 | f[2];
        if (h->in_n - off < 9 + len) break;
        uint32_t stream = ((uint32_t)f[5] << 24 | (uint32_t)f[6] << 16 | (uint32_t)f[7] << 8 | f[8]) & 0x7fffffffu;
        if (!h2_handle(h, f[3], f[4], stream, f + 9, len)) { h->failed = true; return false; }
        off += 9 + len;
    }
    memmove(h->in, h->in + off, h->in_n - off);
    h->in_n -= off;
    return true;
}

static void h2_free(H2 *h) {
    free(h->in); free(h->data); free(h->hblock);
    for (size_t i = 0; i < h->dyn_n; i++) { free(h->dyn[i].name); free(h->dyn[i].value); }
    free(h->dyn);
    memset(h, 0, sizeof *h);
}

/* The handshake: the preface and settings, the peer's settings (SETTINGS_ENABLE_CONNECT_PROTOCOL needed), the extended
 * CONNECT and its answer.  false with err set when it is not a WebSocket; *no_ws: the server has no extended CONNECT
 * (an HTTP/1.1 connection may do instead). */
static bool h2_ws_open(H2 *h, TlsClient *tc, const char *authority, const char *path, const char *origin, const char *protos,
                       const char *cookie, volatile LONG *stop, char *err, size_t errlen, bool *no_ws) {
    memset(h, 0, sizeof *h);
    h->tc = tc;
    h->win_conn = h->win_stream = h->peer_init_win = 65535;
    h->peer_max_frame = 16384;
    h->dyn_max = 4096;
    *no_ws = false;
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* (our settings: no push, a big window for what comes) */
    uint8_t st[12] = { 0, 2, 0, 0, 0, 0, 0, 4, 0x3f, 0xff, 0xff, 0xff };
    if (!h2_write_all(tc, (const uint8_t *)preface, sizeof preface - 1) || !h2_frame(h, 4, 0, 0, st, sizeof st)) {
        snprintf(err, errlen, "h2: write failed"); return false;
    }
    h2_window_update(h, 0, 0x3fff0000u);
    ULONGLONG t0 = GetTickCount64();
    while (!h->settings_seen && !*stop && GetTickCount64() - t0 < 15000) {
        if (!h2_pump(h, 50)) { snprintf(err, errlen, "h2: no settings"); return false; }
    }
    if (!h->settings_seen) { snprintf(err, errlen, "h2: no settings"); return false; }
    if (!h->connect_protocol) { *no_ws = true; snprintf(err, errlen, "h2: no extended CONNECT"); return false; }
    uint8_t *hb = NULL;
    size_t hn = 0, hc = 0;
    hp_field(&hb, &hn, &hc, ":method", "CONNECT");
    hp_field(&hb, &hn, &hc, ":protocol", "websocket");
    hp_field(&hb, &hn, &hc, ":scheme", "https");
    hp_field(&hb, &hn, &hc, ":path", path);
    hp_field(&hb, &hn, &hc, ":authority", authority);
    hp_field(&hb, &hn, &hc, "sec-websocket-version", "13");
    if (origin && origin[0]) hp_field(&hb, &hn, &hc, "origin", origin);
    if (protos && protos[0]) hp_field(&hb, &hn, &hc, "sec-websocket-protocol", protos);
    if (cookie && cookie[0]) hp_field(&hb, &hn, &hc, "cookie", cookie);
    bool ok = hb && h2_frame(h, 1, 4, 1, hb, hn);
    free(hb);
    if (!ok) { snprintf(err, errlen, "h2: write failed"); return false; }
    t0 = GetTickCount64();
    while (!h->headers_done && !*stop && !h->failed && GetTickCount64() - t0 < 15000) {
        if (!h2_pump(h, 50)) break;
        if (h->remote_closed && !h->headers_done) break;
    }
    if (!h->headers_done || h->failed) { snprintf(err, errlen, "h2: no answer"); return false; }
    if (h->status != 200) { snprintf(err, errlen, "handshake failed (%d)", h->status); return false; }
    return true;
}

/* The stream's bytes (WebSocket frames) into dst, waiting up to ms: how many, 0 for none yet, -1 when the stream is over. */
static ssize_t h2_ws_read(H2 *h, uint8_t *dst, size_t cap, unsigned ms) {
    if (!h->data_n) {
        if (h->remote_closed) return -1;
        if (!h2_pump(h, ms) && !h->data_n) return -1;
    }
    size_t n = h->data_n < cap ? h->data_n : cap;
    if (!n) return h->remote_closed ? -1 : 0;
    memcpy(dst, h->data, n);
    memmove(h->data, h->data + n, h->data_n - n);
    h->data_n -= n;
    return (ssize_t)n;
}
/* Bytes onto the stream, as the peer's windows allow (handling its frames meanwhile, what comes for the stream kept). */
static bool h2_ws_write(H2 *h, const uint8_t *p, size_t n, bool end_stream) {
    ULONGLONG t0 = GetTickCount64();
    do {
        int64_t room = h->win_conn < h->win_stream ? h->win_conn : h->win_stream;
        if (room > (int64_t)h->peer_max_frame) room = h->peer_max_frame;
        if (n && room <= 0) {
            if (h->remote_closed || h->failed || GetTickCount64() - t0 > 30000) return false;
            if (!h2_pump(h, 20)) return false;
            continue;
        }
        size_t k = n < (size_t)room ? n : (size_t)room;
        if (!h2_frame(h, 0, end_stream && k == n ? 1 : 0, 1, p, k)) return false;
        h->win_conn -= (int64_t)k; h->win_stream -= (int64_t)k;
        p += k; n -= k;
        t0 = GetTickCount64();
    } while (n);
    return true;
}

/* ---- an HTTP request on an HTTP/2 connection (http_download.c) ---- */
typedef struct H2Resp { char *hdr; size_t hdr_n, hdr_cap; bool final_; } H2Resp;
static void h2r_field(void *ud, const char *name, const char *value) {
    H2Resp *r = (H2Resp *)ud;
    if (r->final_) return;      /* (trailers) */
    size_t nl = strlen(name), vl = strlen(value);
    if (!h2_grow((uint8_t **)&r->hdr, &r->hdr_cap, r->hdr_n + nl + vl + 5)) return;
    memcpy(r->hdr + r->hdr_n, name, nl); r->hdr_n += nl;
    memcpy(r->hdr + r->hdr_n, ": ", 2); r->hdr_n += 2;
    memcpy(r->hdr + r->hdr_n, value, vl); r->hdr_n += vl;
    memcpy(r->hdr + r->hdr_n, "\r\n", 2); r->hdr_n += 2;
}
static void h2r_block(void *ud, int status) {
    H2Resp *r = (H2Resp *)ud;
    if (r->final_) return;
    if (status >= 200) r->final_ = true;
    else r->hdr_n = 0;          /* (an interim response's fields: not the response's) */
}
/* req: an HTTP/1.1 request's head (request line, fields, empty line); body after it.  The response, as HTTP/1.1 text
 * (status line with an empty reason, fields, content-length, the body), into *out. */
static bool h2_http_exchange(TlsClient *tc, const char *req, const uint8_t *body, size_t body_n, char **out, size_t *out_n,
                             char *err, size_t errlen) {
    H2 hh, *h = &hh;
    H2Resp rr;
    memset(&rr, 0, sizeof rr);
    memset(h, 0, sizeof *h);
    h->tc = tc;
    h->win_conn = h->win_stream = h->peer_init_win = 65535;
    h->peer_max_frame = 16384;
    h->dyn_max = 4096;
    h->on_field = h2r_field;
    h->on_block = h2r_block;
    h->ud = &rr;
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    uint8_t st[12] = { 0, 2, 0, 0, 0, 0, 0, 4, 0x3f, 0xff, 0xff, 0xff };
    bool ok = h2_write_all(tc, (const uint8_t *)preface, sizeof preface - 1) && h2_frame(h, 4, 0, 0, st, sizeof st);
    if (ok) h2_window_update(h, 0, 0x3fff0000u);
    /* (the request's head as fields) */
    const char *e = strstr(req, "\r\n");
    char method[32] = "", path[8192] = "";
    if (ok && e) {
        const char *sp1 = memchr(req, ' ', (size_t)(e - req));
        const char *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(e - sp1 - 1)) : NULL;
        if (sp1 && sp2 && (size_t)(sp1 - req) < sizeof method && (size_t)(sp2 - sp1 - 1) < sizeof path) {
            memcpy(method, req, (size_t)(sp1 - req));
            memcpy(path, sp1 + 1, (size_t)(sp2 - sp1 - 1));
        } else ok = false;
    } else ok = false;
    uint8_t *hb = NULL;
    size_t hn = 0, hc = 0;
    char authority[512] = "";
    if (ok) {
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
        hp_field(&hb, &hn, &hc, ":method", method);
        hp_field(&hb, &hn, &hc, ":scheme", "https");
        hp_field(&hb, &hn, &hc, ":authority", authority);
        hp_field(&hb, &hn, &hc, ":path", path);
        for (const char *l = e + 2; *l && strncmp(l, "\r\n", 2); ) {
            const char *le = strstr(l, "\r\n");
            if (!le) break;
            const char *col = memchr(l, ':', (size_t)(le - l));
            if (col) {
                char name[128], value[8192];
                size_t nl = (size_t)(col - l);
                const char *v = col + 1;
                while (*v == ' ' || *v == '\t') v++;
                size_t vl = (size_t)(le - v);
                if (nl < sizeof name && vl < sizeof value) {
                    memcpy(name, l, nl); name[nl] = 0;
                    memcpy(value, v, vl); value[vl] = 0;
                    /* (HTTP/1.1's connection-specific fields have no place in HTTP/2, RFC 9113 8.2.2) */
                    static const char *skip[] = { "host", "connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade", "te", NULL };
                    bool drop = false;
                    for (int k = 0; skip[k]; k++) if (!_stricmp(name, skip[k])) drop = true;
                    if (!drop) hp_field(&hb, &hn, &hc, name, value);
                }
            }
            l = le + 2;
        }
        /* (the header block: HEADERS then CONTINUATION frames as the frame size allows) */
        size_t off = 0;
        do {
            size_t k = hn - off > 16384 ? 16384 : hn - off;
            bool last = off + k == hn;
            int flags = (last ? 4 : 0) | (off == 0 && !body_n ? 1 : 0);
            if (!h2_frame(h, off == 0 ? 1 : 9, flags, 1, hb + off, k)) { ok = false; break; }
            off += k;
        } while (off < hn);
    }
    free(hb);
    if (ok && body_n) ok = h2_ws_write(h, body, body_n, true);
    ULONGLONG t0 = GetTickCount64();
    while (ok && !(rr.final_ && h->remote_closed) && !h->failed && GetTickCount64() - t0 < 60000) {
        if (!h2_pump(h, 50) && !h->remote_closed) { ok = false; break; }
        if (h->remote_closed && !rr.final_) { ok = false; break; }
    }
    if (!ok || !rr.final_ || h->failed) {
        snprintf(err, errlen, "HTTP/2 request failed");
        free(rr.hdr);
        h2_free(h);
        return false;
    }
    bool has_cl = false;
    for (size_t i = 0; i + 15 <= rr.hdr_n; i++) if ((i == 0 || rr.hdr[i - 1] == '\n') && !_strnicmp(rr.hdr + i, "content-length:", 15)) has_cl = true;
    size_t cap = rr.hdr_n + h->data_n + 128;
    char *o = (char *)malloc(cap + 1);
    if (!o) { free(rr.hdr); h2_free(h); snprintf(err, errlen, "Out of memory"); return false; }
    size_t n = (size_t)snprintf(o, cap, "HTTP/1.1 %d \r\n", h->status);
    if (rr.hdr_n) { memcpy(o + n, rr.hdr, rr.hdr_n); n += rr.hdr_n; }
    if (!has_cl) n += (size_t)snprintf(o + n, cap - n, "content-length: %zu\r\n", h->data_n);
    memcpy(o + n, "\r\n", 2); n += 2;
    if (h->data_n) { memcpy(o + n, h->data, h->data_n); n += h->data_n; }
    o[n] = 0;
    *out = o;
    *out_n = n;
    free(rr.hdr);
    h2_free(h);
    return true;
}
