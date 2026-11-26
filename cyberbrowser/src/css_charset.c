/* A fetched stylesheet's bytes as UTF-8 (CSS Syntax 3, section 3.2: the
 * encoding from a BOM, else the HTTP charset, else @charset, else the
 * referrer's; decoded per the WHATWG Encoding standard). */
#include "css_charset.h"

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sjis_index.h"
#include "charset_tables.h"
#include "encoding_std.h"

const char *encoding_name_for_label(const char *s, size_t n);


typedef struct { char *p; size_t n, cap; } Out;

static bool g_keep_nul;   /* (an HTML document's: U+0000 as it is, for the tokenizer) */
static void put(Out *o, uint32_t cp)
{
    if (o->n + 4 >= o->cap) {
        size_t nc = o->cap * 2 + 64;
        char *np = (char *)realloc(o->p, nc);
        if (!np) return;
        o->p = np;
        o->cap = nc;
    }
    if ((cp == 0 && !g_keep_nul) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80) o->p[o->n++] = (char)cp;
    else if (cp < 0x800) {
        o->p[o->n++] = (char)(0xC0 | (cp >> 6));
        o->p[o->n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        o->p[o->n++] = (char)(0xE0 | (cp >> 12));
        o->p[o->n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o->p[o->n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        o->p[o->n++] = (char)(0xF0 | (cp >> 18));
        o->p[o->n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        o->p[o->n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o->p[o->n++] = (char)(0x80 | (cp & 0x3F));
    }
}

static void dec_utf16(const uint8_t *s, size_t n, bool be, Out *o)
{
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t u = be ? (uint32_t)(s[i] << 8 | s[i + 1]) : (uint32_t)(s[i + 1] << 8 | s[i]);
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < n) {
            uint32_t v = be ? (uint32_t)(s[i + 2] << 8 | s[i + 3]) : (uint32_t)(s[i + 3] << 8 | s[i + 2]);
            if (v >= 0xDC00 && v <= 0xDFFF) {
                put(o, 0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00));
                i += 2;
                continue;
            }
        }
        put(o, u);
    }
    if (n & 1) put(o, 0xFFFD);
}


/* A WHATWG single-byte encoding's table, NULL for none of them. */
static const SingleByteTable *single_byte(const char *enc)
{
    for (size_t i = 0; i < sizeof(k_single_byte) / sizeof(k_single_byte[0]); i++)
        if (!strcasecmp(k_single_byte[i].name, enc)) return &k_single_byte[i];
    return NULL;
}

static void dec_single(const SingleByteTable *t, const uint8_t *s, size_t n, Out *o)
{
    for (size_t i = 0; i < n; i++)
        put(o, s[i] < 0x80 ? s[i] : t->hi[s[i] - 0x80] ? t->hi[s[i] - 0x80] : 0xFFFD);
}

/* Big5 (WHATWG): two bytes, lead 0x81..0xFE, trail 0x40..0x7E or 0xA1..0xFE. */
static void dec_big5(const uint8_t *s, size_t n, Out *o)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b < 0x80) { put(o, b); continue; }
        if (b < 0x81 || b > 0xFE || i + 1 >= n) { put(o, 0xFFFD); continue; }
        uint8_t t = s[i + 1];
        if (!((t >= 0x40 && t <= 0x7E) || (t >= 0xA1 && t <= 0xFE))) {
            put(o, 0xFFFD);
            continue;   /* (the trail byte is read again on its own) */
        }
        i++;
        unsigned ptr = (unsigned)(b - 0x81) * 157u + (unsigned)(t - (t < 0x7F ? 0x40 : 0x62));
        bool two = false;
        for (size_t k = 0; k < sizeof(k_big5_pairs) / sizeof(k_big5_pairs[0]); k++)
            if (k_big5_pairs[k][0] == ptr) { put(o, k_big5_pairs[k][1]); put(o, k_big5_pairs[k][2]); two = true; }
        if (two) continue;
        uint32_t cp = ptr < sizeof(k_big5_index) / sizeof(k_big5_index[0]) ? k_big5_index[ptr] : 0;
        if (cp) put(o, cp);
        else {
            put(o, 0xFFFD);
            if (t < 0x80) put(o, t);
        }
    }
}

static void dec_sjis(const uint8_t *s, size_t n, Out *o)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b <= 0x80) { put(o, b); continue; }
        if (b >= 0xA1 && b <= 0xDF) { put(o, 0xFF61u + (b - 0xA1u)); continue; }
        if ((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC)) {
            if (i + 1 >= n) { put(o, 0xFFFD); break; }
            uint8_t t = s[i + 1];
            if ((t >= 0x40 && t <= 0x7E) || (t >= 0x80 && t <= 0xFC)) {
                unsigned ptr = (unsigned)(b - (b < 0xA0 ? 0x81 : 0xC1)) * 188u + (unsigned)(t - (t < 0x7F ? 0x40 : 0x41));
                uint32_t cp = ptr >= 8836 && ptr <= 10715 ? 0xE000u - 8836u + ptr
                              : ptr < sizeof(k_sjis_index) / sizeof(k_sjis_index[0]) ? k_sjis_index[ptr] : 0;
                i++;
                if (cp) { put(o, cp); continue; }
                put(o, 0xFFFD);
                if (t < 0x80) put(o, t);   /* (an ASCII trail byte is kept) */
                continue;
            }
            put(o, 0xFFFD);
            continue;
        }
        put(o, 0xFFFD);
    }
}

/* The charset parameter of a Content-Type header in a raw header block. */
static const char *header_charset(const char *h, size_t hn, size_t *len)
{
    for (size_t i = 0; h && i < hn;) {
        size_t e = i;
        while (e < hn && h[e] != '\n') e++;
        if (e - i > 13 && !strncasecmp(h + i, "content-type:", 13)) {
            for (size_t k = i + 13; k + 8 <= e; k++) {
                if (strncasecmp(h + k, "charset=", 8)) continue;
                const char *v = h + k + 8;
                size_t l = 0;
                if (*v == '"') {
                    v++;
                    while (v + l < h + e && v[l] != '"') l++;
                } else {
                    while (v + l < h + e && v[l] != ';' && v[l] != '\r' && v[l] != ' ') l++;
                }
                *len = l;
                return v;
            }
        }
        i = e + 1;
    }
    return NULL;
}

char *css_sheet_decode(const char *bytes, size_t n, const char *headers, size_t headers_size,
                       const char *fallback_label, size_t *out_len, const char **enc_out)
{
    const uint8_t *s = (const uint8_t *)bytes;
    const char *enc = NULL;
    /* A BOM. */
    if (n >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) { enc = "UTF-8"; s += 3; n -= 3; }
    else if (n >= 2 && s[0] == 0xFE && s[1] == 0xFF) { enc = "UTF-16BE"; s += 2; n -= 2; }
    else if (n >= 2 && s[0] == 0xFF && s[1] == 0xFE) { enc = "UTF-16LE"; s += 2; n -= 2; }
    /* The transport's. */
    if (!enc) {
        size_t l = 0;
        const char *v = header_charset(headers, headers_size, &l);
        if (v) enc = encoding_name_for_label(v, l);
    }
    /* @charset "x"; exactly, at the very start. */
    if (!enc && n > 10 && !memcmp(s, "@charset \"", 10)) {
        size_t e = 10;
        while (e < n && e < 64 && s[e] != '"') e++;
        if (e + 1 < n && s[e] == '"' && s[e + 1] == ';') {
            enc = encoding_name_for_label((const char *)s + 10, e - 10);
            if (enc && (!strcmp(enc, "UTF-16BE") || !strcmp(enc, "UTF-16LE"))) enc = "UTF-8";
        }
    }
    /* The referrer's. */
    if (!enc && fallback_label) enc = encoding_name_for_label(fallback_label, strlen(fallback_label));
    if (enc_out) *enc_out = enc;
    EncDecoder *ed = enc && strcmp(enc, "UTF-8") ? enc_decoder_new(enc, false) : NULL;
    if (!ed) {
        /* (UTF-8, and those without a decoder here, as they are) */
        char *p = (char *)malloc(n + 1);
        if (!p) return NULL;
        memcpy(p, s, n);
        p[n] = 0;
        *out_len = n;
        return p;
    }
    /* (every other encoding: its WHATWG decoder, encoding_std.c) */
    char *dp = enc_decode_utf8(ed, s, n, true, false, out_len);
    enc_decoder_free(ed);
    return dp;
}

/* ---- a URL's query in a document's encoding (URL Standard 4.4, encoding override) ---- */

/* (the next code point of UTF-8 at *p, past it) */
static uint32_t utf8_next(const unsigned char **p, const unsigned char *e)
{
    const unsigned char *s = *p;
    uint32_t c = *s++;
    if (c >= 0xF0 && s + 3 <= e) { c = (c & 7) << 18 | (uint32_t)(s[0] & 63) << 12 | (uint32_t)(s[1] & 63) << 6 | (s[2] & 63); s += 3; }
    else if (c >= 0xE0 && s + 2 <= e) { c = (c & 15) << 12 | (uint32_t)(s[0] & 63) << 6 | (s[1] & 63); s += 2; }
    else if (c >= 0xC0 && s + 1 <= e) { c = (c & 31) << 6 | (s[0] & 63); s += 1; }
    *p = s;
    return c;
}

/* A URL string whose query (after its first "?", before "#") has non-ASCII code points: those percent-encoded in the
 * single-byte encoding enc, a character it lacks as "&#N;" (percent-encoded), as the URL parser does with an encoding
 * override.  NULL: nothing to do (UTF-8 or another encoding, no such query, or a scheme that is always UTF-8). */
char *url_legacy_query_mode(const char *in, const char *enc, bool html);
char *url_legacy_query(const char *in, const char *enc) { return url_legacy_query_mode(in, enc, false); }
/* (html: a form's encoding, an encoding error's "&#N;" through the encoder as characters; else the URL Standard's,
 * "%26%23N%3B" as it is) */
char *url_legacy_query_mode(const char *in, const char *enc, bool html)
{
    if (enc) { const char *cn = encoding_name_for_label(enc, strlen(enc)); if (cn) enc = cn; }
    if (!in || !enc || !strcmp(enc, "UTF-8")) return NULL;
    EncEncoder *ee = enc_encoder_new(enc);
    if (!ee) return NULL;
    size_t n = strlen(in);
    const char *hash = memchr(in, '#', n);
    size_t pre = hash ? (size_t)(hash - in) : n;
    const char *q = memchr(in, '?', pre);
    if (!q) return NULL;
    bool wide = false, iso2022 = !strcmp(enc, "ISO-2022-JP");
    for (const char *c = q; c < in + pre; c++)
        if ((unsigned char)*c >= 0x80 || (iso2022 && (*c == 0x0E || *c == 0x0F || *c == 0x1B))) { wide = true; break; }
    if (!wide) { enc_encoder_free(ee); return NULL; }
    /* (a scheme of its own: only special ones but ws/wss take the override) */
    {
        size_t k = 0;
        while (k < pre && (isalnum((unsigned char)in[k]) || in[k] == '+' || in[k] == '-' || in[k] == '.')) k++;
        if (k < pre && in[k] == ':' && k > 0 && isalpha((unsigned char)in[0])) {
            bool special = (k == 4 && !strncasecmp(in, "http", 4)) || (k == 5 && !strncasecmp(in, "https", 5)) ||
                           (k == 3 && !strncasecmp(in, "ftp", 3)) || (k == 4 && !strncasecmp(in, "file", 4));
            if (!special) { enc_encoder_free(ee); return NULL; }
        }
    }
    size_t cap = n * 24 + 64, o = 0;
    char *out = (char *)malloc(cap);
    if (!out) { enc_encoder_free(ee); return NULL; }
    memcpy(out, in, (size_t)(q - in) + 1);
    o = (size_t)(q - in) + 1;
    const unsigned char *p = (const unsigned char *)q + 1, *e = (const unsigned char *)in + pre;
    /* (each code point through the encoder: its bytes, those not printable ASCII percent-encoded; one it lacks as
     * "&#N;", percent-encoded, through the encoder too, as the URL Standard's encoding errors are) */
    uint8_t bb[24];
    /* (an ASCII code point that is its own byte: as it was; the encoder's other bytes percent-encoded when in the query
     * percent-encode set: C0 controls, space, ", #, <, >, ' and anything past 0x7E) */
    #define PUT_BYTES(nb) for (int z_ = 0; z_ < (nb); z_++) { uint8_t c_ = bb[z_]; \
        if (c_ > 0x20 && c_ < 0x7F && c_ != '"' && c_ != '#' && c_ != '<' && c_ != '>' && c_ != '\'') out[o++] = (char)c_; \
        else o += (size_t)snprintf(out + o, cap - o, "%%%02X", c_); }
    while (p < e) {
        uint32_t cp = *p < 0x80 ? *p++ : utf8_next(&p, e);
        int r = enc_encode_cp(ee, cp, bb);
        if (r == 1 && cp < 0x80 && bb[0] == cp) { out[o++] = (char)cp; continue; }
        if (r >= 0) { PUT_BYTES(r) continue; }
        if (r == -103) { PUT_BYTES(3) }
        char ref[24];
        snprintf(ref, sizeof ref, "&#%u;", (unsigned)(r == -2 ? 0xFFFD : cp));
        if (!html) { o += (size_t)snprintf(out + o, cap - o, "%%26%%23%u%%3B", (unsigned)(r == -2 ? 0xFFFD : cp)); continue; }
        for (const char *q2 = ref; *q2; q2++) {
            int r2 = enc_encode_cp(ee, (uint32_t)(unsigned char)*q2, bb);
            for (int z = 0; z < r2; z++) o += (size_t)snprintf(out + o, cap - o, "%%%02X", bb[z]);
        }
    }
    {
        int r = enc_encode_end(ee, bb);
        PUT_BYTES(r)
    }
    #undef PUT_BYTES
    enc_encoder_free(ee);
    if (hash) { memcpy(out + o, hash, n - pre); o += n - pre; }
    out[o] = 0;
    return out;
}

/* ---- an HTML document's bytes (HTML 13.2.3) ---- */

/* Whether enc is one this decodes (not UTF-8, which passes as it is). */
bool charset_decodable(const char *enc)
{
    if (!enc || !strcmp(enc, "UTF-8")) return false;
    EncDecoder *d = enc_decoder_new(enc, false);
    enc_decoder_free(d);
    return d != NULL;
}

/* A chunk of a document in enc, as UTF-8 (malloc'd); *keep: how many bytes at its end were held back (half a character),
 * to come again before the next chunk. */
char *charset_decode_chunk(const char *enc, const char *bytes, size_t n, bool last, size_t *out_len, size_t *keep)
{
    /* (one chunk on its own: a decoder's pending bytes at its end held back, to come again with the next one; a page
     * keeps one decoder for its whole stream instead, html_media_extract.c) */
    *keep = 0;
    EncDecoder *d = enc_decoder_new(enc, false);
    if (!d) return NULL;
    char *o = enc_decode_utf8(d, (const uint8_t *)bytes, n, last, true, out_len);
    enc_decoder_free(d);
    return o;
}

/* (the prescan's "get an attribute": name and value at p, past it; false at a > or the end) */
static bool pre_attr(const uint8_t *s, size_t n, size_t *pp, char *name, size_t ncap, char *val, size_t vcap)
{
    size_t p = *pp, nl = 0, vl = 0;
    while (p < n && (s[p] == 9 || s[p] == 10 || s[p] == 12 || s[p] == 13 || s[p] == 32 || s[p] == '/')) p++;
    if (p >= n || s[p] == '>') { *pp = p; return false; }
    name[0] = val[0] = 0;
    for (;;) {
        if (p >= n) { *pp = p; return false; }
        uint8_t c = s[p];
        if (c == '=' && nl) { p++; break; }
        if (c == 9 || c == 10 || c == 12 || c == 13 || c == 32) {
            while (p < n && (s[p] == 9 || s[p] == 10 || s[p] == 12 || s[p] == 13 || s[p] == 32)) p++;
            if (p < n && s[p] == '=') { p++; break; }
            name[nl] = 0; *pp = p; return true;
        }
        if (c == '/' || c == '>') { name[nl] = 0; *pp = p; return true; }
        if (nl + 1 < ncap) name[nl++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        p++;
    }
    name[nl] = 0;
    while (p < n && (s[p] == 9 || s[p] == 10 || s[p] == 12 || s[p] == 13 || s[p] == 32)) p++;
    if (p >= n) { *pp = p; return false; }
    if (s[p] == '"' || s[p] == '\'') {
        uint8_t q = s[p++];
        while (p < n && s[p] != q) { if (vl + 1 < vcap) val[vl++] = (char)(s[p] >= 'A' && s[p] <= 'Z' ? s[p] + 32 : s[p]); p++; }
        if (p < n) p++;
    } else {
        while (p < n && !(s[p] == 9 || s[p] == 10 || s[p] == 12 || s[p] == 13 || s[p] == 32 || s[p] == '>')) {
            if (vl + 1 < vcap) val[vl++] = (char)(s[p] >= 'A' && s[p] <= 'Z' ? s[p] + 32 : s[p]);
            p++;
        }
    }
    val[vl] = 0;
    *pp = p;
    return true;
}

/* (a Content-Type's charset, HTML 2.6.? "algorithm for extracting a character encoding from a meta element") */
static const char *meta_content_charset(const char *v)
{
    for (const char *p = v; (p = strstr(p, "charset")) != NULL; p += 7) {
        const char *q = p + 7;
        while (*q == 9 || *q == 10 || *q == 12 || *q == 13 || *q == 32) q++;
        if (*q != '=') continue;
        q++;
        while (*q == 9 || *q == 10 || *q == 12 || *q == 13 || *q == 32) q++;
        size_t l = 0;
        if (*q == '"' || *q == '\'') {
            char c = *q++;
            while (q[l] && q[l] != c) l++;
            if (!q[l]) return NULL;
        } else while (q[l] && q[l] != ';' && q[l] != 9 && q[l] != 10 && q[l] != 12 && q[l] != 13 && q[l] != 32) l++;
        return l ? encoding_name_for_label(q, l) : NULL;
    }
    return NULL;
}

/* HTML 13.2.3.2: the prescan of a document's first bytes for a meta's encoding; NULL none.  As engines have it: a
 * tokenizer's, the text of script, style, title and the like skipped; any meta in the first 1024 bytes, and past them
 * only while still in the head (no </head>, no element a head does not hold).  *more: it needs bytes it does not have. */
static bool pre_ws(uint8_t c) { return c == 9 || c == 10 || c == 12 || c == 13 || c == 32; }
static const char *html_prescan(const uint8_t *s, size_t n, bool final, bool *more)
{
    size_t p = 0;
    bool in_head = true;
    *more = false;
#define NEED() do { if (!final) *more = true; return NULL; } while (0)
    while (p < n) {
        if (!in_head && p >= 1024) return NULL;
        if (s[p] != '<') { p++; continue; }
        if (p + 4 <= n && !memcmp(s + p, "<!--", 4)) {
            size_t k = p + 4;
            while (k + 3 <= n && !(s[k] == '-' && s[k + 1] == '-' && s[k + 2] == '>')) k++;
            if (k + 3 > n) NEED();
            p = k + 3;
            continue;
        }
        if (p + 1 >= n) NEED();
        bool end = s[p + 1] == '/';
        size_t q = p + (end ? 2 : 1);
        if (q < n && (((s[q] | 32) >= 'a' && (s[q] | 32) <= 'z'))) {
            char name[16];
            size_t nl = 0;
            while (q < n && !pre_ws(s[q]) && s[q] != '>' && s[q] != '/') { if (nl + 1 < sizeof name) name[nl++] = (char)(s[q] >= 'A' && s[q] <= 'Z' ? s[q] + 32 : s[q]); q++; }
            name[nl] = 0;
            if (q >= n) NEED();
            if (end) {
                while (q < n && s[q] != '>') q++;
                if (q >= n) NEED();
                if (!strcmp(name, "head")) in_head = false;
                p = q + 1;
                continue;
            }
            char an[64], av[256];
            bool got_pragma = false, seen_he = false, seen_ct = false, seen_cs = false;
            int need = 0;   /* 1 pragma, 2 charset */
            const char *cs = NULL;
            bool meta = !strcmp(name, "meta");
            while (pre_attr(s, n, &q, an, sizeof an, av, sizeof av)) {
                if (!meta) continue;
                if (!strcmp(an, "http-equiv") && !seen_he) { seen_he = true; if (!strcmp(av, "content-type")) got_pragma = true; }
                else if (!strcmp(an, "content") && !seen_ct && !cs) { seen_ct = true; const char *c = meta_content_charset(av); if (c) { cs = c; need = 1; } }
                else if (!strcmp(an, "charset") && !seen_cs) {
                    seen_cs = true; cs = encoding_name_for_label(av, strlen(av)); need = 2;
                    /* (character references in it: the tree builder's meta, its value decoded, changes the encoding the same way) */
                    if (!cs && strchr(av, '&')) {
                        char dv[256];
                        size_t o = 0;
                        for (size_t i = 0; av[i] && o + 1 < sizeof dv;) {
                            if (av[i] == '&' && av[i + 1] == '#') {
                                size_t j = i + 2;
                                bool hex = av[j] == 'x' || av[j] == 'X';
                                if (hex) j++;
                                unsigned long cp = 0;
                                size_t d0 = j;
                                while (av[j] && (hex ? isxdigit((unsigned char)av[j]) : isdigit((unsigned char)av[j]))) {
                                    cp = cp * (hex ? 16 : 10) + (unsigned long)(isdigit((unsigned char)av[j]) ? av[j] - '0' : (av[j] | 32) - 'a' + 10);
                                    if (cp > 0x10FFFF) cp = 0x110000;
                                    j++;
                                }
                                if (j > d0 && cp > 0 && cp < 0x80) { dv[o++] = (char)cp; i = av[j] == ';' ? j + 1 : j; continue; }
                            }
                            dv[o++] = av[i++];
                        }
                        dv[o] = 0;
                        cs = encoding_name_for_label(dv, o);
                    }
                }
            }
            if (q >= n) NEED();
            p = q + 1;
            if (meta && need && (need != 1 || got_pragma) && cs) {
                if (!strcmp(cs, "UTF-16BE") || !strcmp(cs, "UTF-16LE")) cs = "UTF-8";
                if (!strcmp(cs, "x-user-defined")) cs = "windows-1252";
                return cs;
            }
            /* (raw text: to its end tag) */
            static const char *const raw[] = { "script", "style", "title", "textarea", "xmp", "iframe", "noembed", "noframes", "noscript" };
            for (size_t r = 0; r < sizeof raw / sizeof raw[0]; r++) {
                if (strcmp(name, raw[r])) continue;
                size_t l = strlen(name), k = p;
                for (;; k++) {
                    if (k + 2 + l > n) NEED();
                    if (s[k] == '<' && s[k + 1] == '/' && !strncasecmp((const char *)s + k + 2, name, l)) break;
                }
                p = k;
                break;
            }
            static const char *const headish[] = { "html", "head", "script", "noscript", "style", "link", "meta", "object", "title", "base" };
            bool hd = false;
            for (size_t r = 0; r < sizeof headish / sizeof headish[0]; r++) if (!strcmp(name, headish[r])) hd = true;
            if (!hd) in_head = false;
            continue;
        }
        if (s[p + 1] == '!' || s[p + 1] == '/' || s[p + 1] == '?') {
            while (p < n && s[p] != '>') p++;
            if (p >= n) NEED();
            p++;
            continue;
        }
        p++;
    }
#undef NEED
    if (!final) *more = true;
    return NULL;
}

/* HTML 13.2.3.2 "get an XML encoding": a bogo-XML declaration's encoding; NULL none */
static const char *html_xml_decl(const uint8_t *s, size_t n)
{
    if (n < 5 || memcmp(s, "<?xml", 5)) return NULL;
    size_t gt = 5;
    while (gt < n && s[gt] != '>') gt++;
    if (gt >= n) return NULL;
    size_t e = 5;
    for (; e + 8 <= gt; e++) if (!memcmp(s + e, "encoding", 8)) break;
    if (e + 8 > gt) return NULL;
    e += 8;
    while (e < gt && s[e] <= 0x20) e++;
    if (e >= gt || s[e] != '=') return NULL;
    e++;
    while (e < gt && s[e] <= 0x20) e++;
    if (e >= gt || (s[e] != '"' && s[e] != '\'')) return NULL;
    uint8_t q = s[e++];
    size_t v = e;
    while (e < gt && s[e] != q) e++;
    if (e >= gt) return NULL;
    for (size_t k = v; k < e; k++) if (s[k] <= 0x20) return NULL;
    const char *enc = encoding_name_for_label((const char *)s + v, e - v);
    if (enc && (!strcmp(enc, "UTF-16BE") || !strcmp(enc, "UTF-16LE"))) enc = "UTF-8";
    return enc;
}

static const uint16_t k_det_w1252[] = { 0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xff, 0x153, 0xdf, 0xf0, 0xfe, 0xfd, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0x178, 0x152, 0xd0, 0xde, 0xdd, 0x20ac, 0xa9, 0xae, 0xaa, 0xba, 0xab, 0xbb, 0xbf, 0xa1, 0xb0, 0xb7, 0x2013, 0x2014, 0x2018, 0x2019, 0x201c, 0x201d, 0x2026, 0xa0, 0 };
static const uint16_t k_det_pl[] = { 0x105, 0x107, 0x119, 0x142, 0x144, 0xf3, 0x15b, 0x17a, 0x17c, 0x104, 0x106, 0x118, 0x141, 0x143, 0xd3, 0x15a, 0x179, 0x17b, 0 };
static const uint16_t k_det_cs[] = { 0xe1, 0x10d, 0x10f, 0xe9, 0x11b, 0xed, 0x148, 0xf3, 0x159, 0x161, 0x165, 0xfa, 0x16f, 0xfd, 0x17e, 0xc1, 0x10c, 0x10e, 0xc9, 0x11a, 0xcd, 0x147, 0xd3, 0x158, 0x160, 0x164, 0xda, 0x16e, 0xdd, 0x17d, 0 };
static const uint16_t k_det_hu[] = { 0xe1, 0xe9, 0xed, 0xf3, 0xf6, 0x151, 0xfa, 0xfc, 0x171, 0xc1, 0xc9, 0xcd, 0xd3, 0xd6, 0x150, 0xda, 0xdc, 0x170, 0 };
static const uint16_t k_det_tr[] = { 0xe7, 0x11f, 0x131, 0xf6, 0x15f, 0xfc, 0xe2, 0xee, 0xfb, 0xc7, 0x11e, 0x130, 0xd6, 0x15e, 0xdc, 0 };
static const uint16_t k_det_lt[] = { 0x105, 0x10d, 0x119, 0x117, 0x12f, 0x161, 0x173, 0x16b, 0x17e, 0x104, 0x10c, 0x118, 0x116, 0x12e, 0x160, 0x172, 0x16a, 0x17d, 0 };
static const uint16_t k_det_lv[] = { 0x101, 0x10d, 0x113, 0x123, 0x12b, 0x137, 0x13c, 0x146, 0x161, 0x16b, 0x17e, 0x100, 0x10c, 0x112, 0x122, 0x12a, 0x136, 0x13b, 0x145, 0x160, 0x16a, 0x17d, 0 };
static const uint16_t k_det_vi[] = { 0xe0, 0xe1, 0xe2, 0xe3, 0xe8, 0xe9, 0xea, 0xec, 0xed, 0xf2, 0xf3, 0xf4, 0xf5, 0xf9, 0xfa, 0xfd, 0x103, 0x111, 0x129, 0x169, 0x1a1, 0x1b0, 0xc0, 0xc1, 0xc2, 0xc3, 0xc8, 0xc9, 0xca, 0xcc, 0xcd, 0xd2, 0xd3, 0xd4, 0xd5, 0xd9, 0xda, 0xdd, 0x102, 0x110, 0x128, 0x168, 0x1a0, 0x1af, 0x300, 0x301, 0x303, 0x309, 0x323, 0 };
static const uint16_t k_det_punct[] = { 0xab, 0xbb, 0xbf, 0xa1, 0xb0, 0xb7, 0x2013, 0x2014, 0x2018, 0x2019, 0x201c, 0x201d, 0x2026, 0xa0, 0xa9, 0xae, 0x20ac, 0 };
static const uint32_t k_det_upper[] = { 0x7f7fffffu, 0x0u, 0x55555555u, 0xaa555555u, 0x555554aau, 0x2b555555u, 0xb1dbced6u, 0x11aed2d5u, 0x4aaaadb0u, 0x55d65555u, 0x55555555u, 0x6c055555u, 0x557au };  /* (U+00C0..U+024F: upper case) */

/* ---- an unlabelled document's encoding, guessed from its bytes (HTML 13.2.3.2's "frequency analysis" step) ---- */

static bool det_in(const uint16_t *set, uint32_t c)
{
    for (; *set; set++) if (*set == c) return true;
    return false;
}
static bool det_upper(uint32_t c) { return c >= 0xC0 && c < 0x250 && (k_det_upper[(c - 0xC0) >> 5] >> ((c - 0xC0) & 31) & 1); }
static bool det_alpha(uint32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool det_c1(uint32_t c) { return c >= 0x80 && c <= 0x9F; }

/* (a letter's weight in windows-1252 text: the rarer ones, less) */
static double det_w1252_weight(uint32_t c)
{
    switch (c) {
    case 0xF0: case 0xFE: case 0xF8: return 0.6;
    case 0xFD: case 0xDE: case 0xD2: case 0xD9: return 0.5;
    case 0xD0: case 0xDD: case 0xD8: case 0xCC: return 0.4;
    case 0xFF: return 0.3;
    default: return 1;
    }
}

/* Latin text in one language: one per letter of its own (an upper-case one after a lower-case letter, a letter after
 * another non-ASCII one: less), minus for a letter or symbol it does not use. */
static double det_latin(const uint32_t *t, size_t n, const uint16_t *set, int lang)
{
    double s = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = t[i];
        if (c < 0x80) continue;
        uint32_t prev = i ? t[i - 1] : 0x20;
        if (c == 0xFFFD || det_c1(c)) { s -= 5; continue; }
        if (c >= 0x300 && c <= 0x323) {
            if (lang == 'v') { s += det_alpha(prev) || (prev >= 0xC0 && prev < 0x250) ? 2 : -2; continue; }
            s -= 1;
            continue;
        }
        if (!det_in(k_det_punct, c) && !det_in(set, c)) { s -= 1; continue; }
        double w = lang == 'w' ? det_w1252_weight(c) : lang == 't' && c == 0x131 ? 1.2 : lang == 't' && c == 0x15F ? 1.1 : 1;
        if (det_upper(c) && ((prev >= 'a' && prev <= 'z') || (prev >= 0xDF && prev < 0x250 && !det_upper(prev)))) w -= 2;
        if (prev >= 0x80 && !det_in(k_det_punct, prev)) w -= 0.7;
        s += w;
    }
    return s;
}

static double det_cyrillic(const uint32_t *t, size_t n)
{
    double s = 0;
    bool prev_lower = false;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = t[i];
        if (c < 0x80) { prev_lower = false; continue; }
        if ((i && det_alpha(t[i - 1])) || (i + 1 < n && det_alpha(t[i + 1]))) s -= 2;
        if (c >= 0x430 && c <= 0x45F) { s += 1; prev_lower = true; continue; }
        if (c >= 0x400 && c <= 0x42F) { s += prev_lower ? -3 : 0.5; prev_lower = false; continue; }
        if (c == 0x491 || c == 0x454 || c == 0x456 || c == 0x457) { s += 1; prev_lower = true; continue; }
        s -= 3;
        prev_lower = false;
    }
    return s;
}

/* A script's letters (Greek, Hebrew, Arabic, Thai): one each, none next to an ASCII letter; final forms (finals: their
 * code points, 0-ended) at a word's end (its start, in visual order); a Thai vowel or tone mark after a consonant. */
static double det_script(const uint32_t *t, size_t n, uint32_t lo, uint32_t hi, const uint16_t *finals, bool visual)
{
    double s = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = t[i];
        if (c < 0x80) continue;
        if (c >= lo && c <= hi) {
            s += 1;
            if ((i && det_alpha(t[i - 1])) || (i + 1 < n && det_alpha(t[i + 1]))) s -= 2;
            if (lo == 0xE00 && (c == 0xE31 || (c >= 0xE34 && c <= 0xE3A) || (c >= 0xE47 && c <= 0xE4E))) {
                uint32_t p = i ? t[i - 1] : 0;
                if (!(p >= 0xE01 && p <= 0xE2E) && !(p >= 0xE31 && p <= 0xE4E)) s -= 3;
            }
            if (finals && det_in(finals, c)) {
                bool next_in = i + 1 < n && t[i + 1] >= lo && t[i + 1] <= hi, prev_in = i && t[i - 1] >= lo && t[i - 1] <= hi;
                s += (visual ? !prev_in : !next_in) ? 1 : -2;
            }
        } else if (c == 0xFFFD || det_c1(c)) s -= 5;
        else if (!det_in(k_det_punct, c)) s -= 1;
    }
    return s;
}

/* (CJK text's counts: CJK characters, Japanese kana, Hangul syllables, half-width katakana, other characters; bad: a
 * byte sequence the encoding does not have) */
typedef struct { int k, o, kana, hang, half; bool bad; size_t end; } DetCjk;
static void det_cjk_char(DetCjk *d, uint32_t c)
{
    if (c >= 0x3040 && c <= 0x30FF) { d->kana++; d->k++; }
    else if (c >= 0xFF61 && c <= 0xFF9F) d->half++;
    else if (c >= 0xAC00 && c <= 0xD7AF) { d->hang++; d->k++; }
    else if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xFF01 && c <= 0xFF60)) d->k++;
    else d->o++;
}
/* (a multi-byte character next to an ASCII letter: not CJK text's) */
static void det_cjk_adj(DetCjk *d, const uint8_t *s, size_t n, size_t i, size_t len)
{
    if ((i > d->end && det_alpha(s[i - 1])) || (i + len < n && det_alpha(s[i + len]))) d->o++;
    d->end = i + len;
}
static uint32_t det_jis0208(unsigned ptr)
{
    if (ptr >= 8836 && ptr <= 10715) return 0xE000u - 8836u + ptr;
    return ptr < sizeof(k_sjis_index) / sizeof(k_sjis_index[0]) ? k_sjis_index[ptr] : 0;
}
static DetCjk det_sjis(const uint8_t *s, size_t n)
{
    DetCjk d = { 0 };
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b < 0x80) continue;
        if (b == 0x80) { d.o++; continue; }
        if (b >= 0xA1 && b <= 0xDF) { d.half++; det_cjk_adj(&d, s, n, i, 1); continue; }
        if (!((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC)) || i + 1 >= n) { d.bad = true; break; }
        uint8_t t = s[i + 1];
        if (!((t >= 0x40 && t <= 0x7E) || (t >= 0x80 && t <= 0xFC))) { d.bad = true; break; }
        uint32_t cp = det_jis0208((unsigned)(b - (b < 0xA0 ? 0x81 : 0xC1)) * 188u + (unsigned)(t - (t < 0x7F ? 0x40 : 0x41)));
        if (!cp) { d.bad = true; break; }
        det_cjk_char(&d, cp);
        det_cjk_adj(&d, s, n, i, 2);
        i++;
    }
    return d;
}
static DetCjk det_eucjp(const uint8_t *s, size_t n)
{
    DetCjk d = { 0 };
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b < 0x80) continue;
        if (i + 1 >= n) { d.bad = true; break; }
        uint8_t t = s[i + 1];
        if (b == 0x8E && t >= 0xA1 && t <= 0xDF) { d.half++; det_cjk_adj(&d, s, n, i, 2); i++; continue; }
        if (b == 0x8F && i + 2 < n && t >= 0xA1 && t <= 0xFE && s[i + 2] >= 0xA1 && s[i + 2] <= 0xFE) {
            d.k++;   /* (JIS X 0212: kanji, mostly) */
            det_cjk_adj(&d, s, n, i, 3);
            i += 2;
            continue;
        }
        if (b < 0xA1 || b > 0xFE || t < 0xA1 || t > 0xFE) { d.bad = true; break; }
        uint32_t cp = det_jis0208((unsigned)(b - 0xA1) * 94u + (unsigned)(t - 0xA1));
        if (!cp) { d.bad = true; break; }
        det_cjk_char(&d, cp);
        det_cjk_adj(&d, s, n, i, 2);
        i++;
    }
    return d;
}
static DetCjk det_big5(const uint8_t *s, size_t n)
{
    DetCjk d = { 0 };
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b < 0x80) continue;
        if (b < 0x81 || b > 0xFE || i + 1 >= n) { d.bad = true; break; }
        uint8_t t = s[i + 1];
        if (!((t >= 0x40 && t <= 0x7E) || (t >= 0xA1 && t <= 0xFE))) { d.bad = true; break; }
        unsigned ptr = (unsigned)(b - 0x81) * 157u + (unsigned)(t - (t < 0x7F ? 0x40 : 0x62));
        uint32_t cp = ptr < sizeof(k_big5_index) / sizeof(k_big5_index[0]) ? k_big5_index[ptr] : 0;
        if (!cp) {
            bool pair = false;
            for (size_t k = 0; k < sizeof(k_big5_pairs) / sizeof(k_big5_pairs[0]); k++) if (k_big5_pairs[k][0] == ptr) pair = true;
            if (!pair) { d.bad = true; break; }
            d.o++;
        } else det_cjk_char(&d, cp);
        det_cjk_adj(&d, s, n, i, 2);
        i++;
    }
    return d;
}
/* (EUC-KR, GBK: no tables here, so their rows: EUC-KR's Hangul at B0..C8 and its extension's, hanja at CA..FD, kana at
 * AA/AB; GBK's hanzi at B0..F7 and its extension rows, kana at A4/A5) */
static DetCjk det_euckr(const uint8_t *s, size_t n)
{
    DetCjk d = { 0 };
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b < 0x80) continue;
        if (b < 0x81 || b > 0xFE || i + 1 >= n) { d.bad = true; break; }
        uint8_t t = s[i + 1];
        if (!((t >= 0x41 && t <= 0x5A) || (t >= 0x61 && t <= 0x7A) || (t >= 0x81 && t <= 0xFE))) { d.bad = true; break; }
        bool std = t >= 0xA1 && b >= 0xA1;
        if (std && b >= 0xB0 && b <= 0xC8) { d.k++; d.hang++; }
        else if (std && b >= 0xCA && b <= 0xFD) d.k++;
        else if (std && (b == 0xA1 || b == 0xA3)) d.k++;
        else if (std && (b == 0xAA || b == 0xAB)) { d.k++; d.kana++; }
        else if (!std && b <= 0xC6) d.k++;   /* (the extension's Hangul: rare in Korean text) */
        else d.o++;
        det_cjk_adj(&d, s, n, i, 2);
        i++;
    }
    return d;
}
static DetCjk det_gbk(const uint8_t *s, size_t n)
{
    DetCjk d = { 0 };
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b < 0x80) continue;
        if (b < 0x81 || b > 0xFE || i + 1 >= n) { d.bad = true; break; }
        uint8_t t = s[i + 1];
        if (t < 0x40 || t == 0x7F || t == 0xFF) { d.bad = true; break; }
        bool std = t >= 0xA1;
        if (std && b >= 0xB0 && b <= 0xF7) d.k++;
        else if (std && (b == 0xA1 || b == 0xA3)) d.k++;
        else if (std && (b == 0xA4 || b == 0xA5)) { d.k++; d.kana++; }
        else if (!std && ((b >= 0x81 && b <= 0xA0) || (b >= 0xAA && b <= 0xFE))) d.k++;
        else d.o++;
        det_cjk_adj(&d, s, n, i, 2);
        i++;
    }
    return d;
}

static const uint16_t k_det_sigma[] = { 0x3C2, 0 };
static const uint16_t k_det_heb_final[] = { 0x5DA, 0x5DD, 0x5DF, 0x5E3, 0x5E5, 0 };

static double det_decode_score(const char *enc, const uint8_t *s, size_t n, uint32_t *t)
{
    const SingleByteTable *tb = single_byte(enc);
    for (size_t i = 0; i < n; i++) t[i] = s[i] < 0x80 ? s[i] : tb->hi[s[i] - 0x80] ? tb->hi[s[i] - 0x80] : 0xFFFD;
    if (!strcmp(enc, "windows-1252")) return det_latin(t, n, k_det_w1252, 'w') + 0.5;
    if (!strcmp(enc, "windows-1250") || !strcmp(enc, "ISO-8859-2")) {
        double a = det_latin(t, n, k_det_pl, 'p'), b = det_latin(t, n, k_det_cs, 'c'), c = det_latin(t, n, k_det_hu, 'h');
        return a > b ? (a > c ? a : c) : (b > c ? b : c);
    }
    if (!strcmp(enc, "windows-1254")) return det_latin(t, n, k_det_tr, 't');
    if (!strcmp(enc, "windows-1257")) {
        double a = det_latin(t, n, k_det_lt, 'l'), b = det_latin(t, n, k_det_lv, 'l');
        return a > b ? a : b;
    }
    if (!strcmp(enc, "windows-1258")) return det_latin(t, n, k_det_vi, 'v');
    if (!strcmp(enc, "windows-1251") || !strcmp(enc, "KOI8-U") || !strcmp(enc, "ISO-8859-5") || !strcmp(enc, "IBM866")) return det_cyrillic(t, n);
    if (!strcmp(enc, "windows-1253")) return det_script(t, n, 0x370, 0x3FF, k_det_sigma, false) + 0.2;
    if (!strcmp(enc, "ISO-8859-7")) return det_script(t, n, 0x370, 0x3FF, k_det_sigma, false);
    if (!strcmp(enc, "windows-1255")) return det_script(t, n, 0x591, 0x5F4, k_det_heb_final, false);
    if (!strcmp(enc, "ISO-8859-8")) return det_script(t, n, 0x591, 0x5F4, k_det_heb_final, true);
    if (!strcmp(enc, "windows-1256")) return det_script(t, n, 0x600, 0x6FF, NULL, false) + 0.2;
    if (!strcmp(enc, "ISO-8859-6")) return det_script(t, n, 0x600, 0x6FF, NULL, false);
    return det_script(t, n, 0xE00, 0xE7F, NULL, false);   /* (windows-874) */
}

/* An unlabelled document's legacy encoding from its bytes; NULL when they are ASCII or valid UTF-8 (UTF-8, then). */
const char *html_detect_encoding(const unsigned char *s, size_t n)
{
    bool trunc = n > 65536;
    if (trunc) n = 65536;
    bool high = false;
    for (size_t i = 0; i < n; i++) if (s[i] >= 0x80) { high = true; break; }
    if (!high) {
        /* (ISO-2022-JP's escapes: not detected, so windows-1252) */
        for (size_t i = 0; i + 2 < n; i++) if (s[i] == 0x1B && (s[i + 1] == 0x24 || s[i + 1] == 0x28)) return "windows-1252";
        return NULL;
    }
    {
        const unsigned char *p = s, *e = s + n;
        bool ok = true;
        while (p < e && ok) {
            unsigned char c = *p;
            if (c < 0x80) { p++; continue; }
            int len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
            if (!len) { ok = false; break; }
            if (p + len > e) { ok = trunc; break; }
            for (int k = 1; k < len; k++) if ((p[k] & 0xC0) != 0x80) ok = false;
            if (ok && len == 3 && ((c == 0xE0 && p[1] < 0xA0) || (c == 0xED && p[1] >= 0xA0))) ok = false;
            if (ok && len == 4 && ((c == 0xF0 && p[1] < 0x90) || (c == 0xF4 && p[1] >= 0x90))) ok = false;
            p += len;
        }
        if (ok) return NULL;
    }
    static const char *const cjk_encs[] = { "Shift_JIS", "EUC-JP", "EUC-KR", "GBK", "Big5" };
    const char *cjk = NULL;
    double cjk_score = 0;
    for (int e = 0; e < 5; e++) {
        DetCjk d = e == 0 ? det_sjis(s, n) : e == 1 ? det_eucjp(s, n) : e == 2 ? det_euckr(s, n) : e == 3 ? det_gbk(s, n) : det_big5(s, n);
        if (d.bad) continue;
        if (e == 0 && d.half >= 4 && d.k == 0 && d.o == 0) return "Shift_JIS";
        if (d.k < 3 || d.o > d.k * 0.1 || d.half) continue;
        double sc = d.k * 2.0;
        if (e <= 1) sc += d.kana ? d.kana : -d.k;
        if (e == 2) sc += d.hang > d.k * 0.5 ? d.hang : -d.k;
        if (!cjk || sc > cjk_score) { cjk = cjk_encs[e]; cjk_score = sc; }
    }
    uint32_t *t = (uint32_t *)malloc(n * sizeof *t);
    if (!t) return cjk;
    static const char *const sb_encs[] = { "windows-1252", "windows-1250", "ISO-8859-2", "windows-1254", "windows-1257", "windows-1258",
                                           "windows-1251", "KOI8-U", "ISO-8859-5", "IBM866", "windows-1253", "ISO-8859-7",
                                           "windows-1255", "ISO-8859-8", "windows-1256", "ISO-8859-6", "windows-874" };
    const char *best = NULL;
    double best_score = 0;
    for (size_t e = 0; e < sizeof sb_encs / sizeof sb_encs[0]; e++) {
        double sc = det_decode_score(sb_encs[e], s, n, t);
        if (!best || sc > best_score) { best = sb_encs[e]; best_score = sc; }
    }
    free(t);
    if (cjk && cjk_score > best_score) return cjk;
    return best;
}

/* A document's encoding from its first bytes (at most 1024), the transport's charset label and the encoding its
 * parent's document has when that one may be inherited: the WHATWG name; "UTF-8" by default. *bom: the BOM's length. */
const char *html_sniff_encoding(const char *bytes, size_t n, const char *header_label, const char *inherit, size_t *bom,
                                bool final, bool *more)
{
    const uint8_t *s = (const uint8_t *)bytes;
    *bom = 0;
    *more = false;
    if (n >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) { *bom = 3; return "UTF-8"; }
    if (n >= 2 && s[0] == 0xFE && s[1] == 0xFF) { *bom = 2; return "UTF-16BE"; }
    if (n >= 2 && s[0] == 0xFF && s[1] == 0xFE) { *bom = 2; return "UTF-16LE"; }
    if (header_label && header_label[0]) {
        const char *e = encoding_name_for_label(header_label, strlen(header_label));
        if (e) return e;
    }
    const char *e = html_prescan(s, n, final, more);
    if (*more) return NULL;
    if (!e) e = html_xml_decl(s, n < 1024 ? n : 1024);
    if (!e && inherit && inherit[0]) e = encoding_name_for_label(inherit, strlen(inherit));
    /* (none labelled: guessed from the bytes there are) */
    if (!e) e = html_detect_encoding(s, n);
    return e ? e : "UTF-8";
}

bool css_sheet_type_ok(const char *h, size_t hn)
{
    for (size_t i = 0; h && i < hn;) {
        size_t e = i;
        while (e < hn && h[e] != '\n') e++;
        if (e - i > 13 && !strncasecmp(h + i, "content-type:", 13)) {
            size_t k = i + 13;
            while (k < e && (h[k] == ' ' || h[k] == '\t')) k++;
            if (k >= e || h[k] == '\r') return true;   /* (empty: as none) */
            /* (not a MIME type, no "/" in it: as none) */
            {
                size_t q = k;
                while (q < e && h[q] != '/' && h[q] != ';' && h[q] != '\r') q++;
                if (q >= e || h[q] != '/') return true;
            }
            return e - k >= 8 && !strncasecmp(h + k, "text/css", 8) &&
                   (k + 8 >= e || h[k + 8] == ';' || h[k + 8] == ' ' || h[k + 8] == '\r');
        }
        i = e + 1;
    }
    return true;
}
