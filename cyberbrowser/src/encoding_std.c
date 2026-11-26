/*
 * encoding_std.c - the WHATWG Encoding Standard's decoders and encoders: UTF-8, UTF-16BE/LE, the single-byte
 * encodings, x-user-defined, gb18030 and GBK, Big5, EUC-JP, ISO-2022-JP, Shift_JIS, EUC-KR and replacement, each as
 * the standard's algorithm says, streaming (a decoder's state kept between calls, the bytes a step "prepends to the
 * stream" read again before the next ones).  The indexes are src/encoding_index.h (tools/gen_encoding_index.js); an
 * encoder's reverse lookups are built the first time one is needed.
 */
#include "encoding_std.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "charset_tables.h"
#include "encoding_index.h"

enum { E_UTF8, E_UTF16BE, E_UTF16LE, E_SINGLE, E_USER, E_GB18030, E_GBK, E_BIG5, E_EUCJP, E_ISO2022JP, E_SJIS, E_EUCKR,
       E_REPLACEMENT };

static const SingleByteTable *single_of(const char *name)
{
    for (size_t i = 0; i < sizeof k_single_byte / sizeof k_single_byte[0]; i++)
        if (!strcmp(k_single_byte[i].name, name)) return &k_single_byte[i];
    return NULL;
}

static int kind_of(const char *name, const SingleByteTable **sb)
{
    *sb = NULL;
    if (!name) return -1;
    if (!strcmp(name, "UTF-8")) return E_UTF8;
    if (!strcmp(name, "UTF-16BE")) return E_UTF16BE;
    if (!strcmp(name, "UTF-16LE")) return E_UTF16LE;
    if (!strcmp(name, "x-user-defined")) return E_USER;
    if (!strcmp(name, "gb18030")) return E_GB18030;
    if (!strcmp(name, "GBK")) return E_GBK;
    if (!strcmp(name, "Big5")) return E_BIG5;
    if (!strcmp(name, "EUC-JP")) return E_EUCJP;
    if (!strcmp(name, "ISO-2022-JP")) return E_ISO2022JP;
    if (!strcmp(name, "Shift_JIS")) return E_SJIS;
    if (!strcmp(name, "EUC-KR")) return E_EUCKR;
    if (!strcmp(name, "replacement")) return E_REPLACEMENT;
    *sb = single_of(name);
    return *sb ? E_SINGLE : -1;
}

/* ---- decoders ---- */

enum { J_ASCII, J_ROMAN, J_KATAKANA, J_LEAD, J_TRAIL, J_ESC_START, J_ESC };

struct EncDecoder {
    int kind;
    bool fatal;
    const SingleByteTable *sb;
    /* (bytes "prepended to the stream": read before the input, last in first) */
    int pre[4];
    int npre;
    /* UTF-8 */
    uint8_t needed, seen, lower, upper;
    uint32_t cp;
    /* UTF-16 */
    int lead_byte;
    uint32_t lead_surrogate;
    /* the multi-byte ones */
    int lead, first, second, third;
    bool jis0212;
    int jstate, jout;
    bool joutput;
    bool replaced;
    /* (a fatal error's unread bytes: the I/O queue left for the next call) */
    uint8_t *rest;
    size_t rest_n, rest_at;
};

static void dec_init(EncDecoder *d)
{
    d->npre = 0;
    d->needed = d->seen = 0;
    d->cp = 0;
    d->lower = 0x80;
    d->upper = 0xBF;
    d->lead_byte = -1;
    d->lead_surrogate = 0;
    d->lead = d->first = d->second = d->third = 0;
    d->jis0212 = false;
    d->jstate = d->jout = J_ASCII;
    d->joutput = false;
    d->replaced = false;
    free(d->rest);
    d->rest = NULL;
    d->rest_n = d->rest_at = 0;
}

EncDecoder *enc_decoder_new(const char *name, bool fatal)
{
    const SingleByteTable *sb;
    int k = kind_of(name, &sb);
    if (k < 0) return NULL;
    EncDecoder *d = (EncDecoder *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->rest = NULL;
    d->kind = k;
    d->sb = sb;
    d->fatal = fatal;
    dec_init(d);
    return d;
}

void enc_decoder_free(EncDecoder *d) { if (d) free(d->rest); free(d); }
void enc_decoder_reset(EncDecoder *d) { if (d) dec_init(d); }

#define EOS (-1)
/* (prepend b, then the ones before it: pushed in reverse, as they are read back last in first) */
static void prepend(EncDecoder *d, int b) { if (d->npre < 4) d->pre[d->npre++] = b; }

static uint32_t gb_range_cp(uint32_t p)
{
    if ((p > 39419 && p < 189000) || p > 1237575) return 0;
    if (p == 7457) return 0xE7C7;
    size_t n = sizeof k_ix_gbr_ptr / sizeof k_ix_gbr_ptr[0], lo = 0, hi = n;
    while (lo + 1 < hi) { size_t m = (lo + hi) / 2; if (k_ix_gbr_ptr[m] <= p) lo = m; else hi = m; }
    return k_ix_gbr_cp[lo] + p - k_ix_gbr_ptr[lo];
}

/* One byte (or EOS): 0 continue, 1 a code point in *cp, 2 two (*cp, *cp2), -1 an error, 3 finished. */
static int step(EncDecoder *d, int b, uint32_t *cp, uint32_t *cp2)
{
    switch (d->kind) {
    case E_UTF8:
        if (b == EOS) {
            if (d->needed) { d->needed = d->seen = 0; d->lower = 0x80; d->upper = 0xBF; return -1; }
            return 3;
        }
        if (!d->needed) {
            if (b < 0x80) { *cp = (uint32_t)b; return 1; }
            if (b >= 0xC2 && b <= 0xDF) { d->needed = 1; d->cp = (uint32_t)b & 0x1F; return 0; }
            if (b >= 0xE0 && b <= 0xEF) {
                if (b == 0xE0) d->lower = 0xA0;
                if (b == 0xED) d->upper = 0x9F;
                d->needed = 2; d->cp = (uint32_t)b & 0xF; return 0;
            }
            if (b >= 0xF0 && b <= 0xF4) {
                if (b == 0xF0) d->lower = 0x90;
                if (b == 0xF4) d->upper = 0x8F;
                d->needed = 3; d->cp = (uint32_t)b & 7; return 0;
            }
            return -1;
        }
        if (b < d->lower || b > d->upper) {
            d->needed = d->seen = 0; d->cp = 0; d->lower = 0x80; d->upper = 0xBF;
            prepend(d, b);
            return -1;
        }
        d->lower = 0x80; d->upper = 0xBF;
        d->cp = (d->cp << 6) | ((uint32_t)b & 0x3F);
        if (++d->seen != d->needed) return 0;
        *cp = d->cp;
        d->needed = d->seen = 0; d->cp = 0;
        return 1;
    case E_UTF16BE:
    case E_UTF16LE:
        if (b == EOS) {
            if (d->lead_byte >= 0 || d->lead_surrogate) { d->lead_byte = -1; d->lead_surrogate = 0; return -1; }
            return 3;
        }
        if (d->lead_byte < 0) { d->lead_byte = b; return 0; }
        {
            uint32_t u = d->kind == E_UTF16BE ? (uint32_t)(d->lead_byte << 8 | b) : (uint32_t)(b << 8 | d->lead_byte);
            d->lead_byte = -1;
            if (d->lead_surrogate) {
                uint32_t lead = d->lead_surrogate;
                d->lead_surrogate = 0;
                if (u >= 0xDC00 && u <= 0xDFFF) { *cp = 0x10000 + ((lead - 0xD800) << 10) + (u - 0xDC00); return 1; }
                /* (the code unit's bytes again) */
                if (d->kind == E_UTF16BE) { prepend(d, (int)(u & 0xFF)); prepend(d, (int)(u >> 8)); }
                else { prepend(d, (int)(u >> 8)); prepend(d, (int)(u & 0xFF)); }
                return -1;
            }
            if (u >= 0xD800 && u <= 0xDBFF) { d->lead_surrogate = u; return 0; }
            if (u >= 0xDC00 && u <= 0xDFFF) return -1;
            *cp = u;
            return 1;
        }
    case E_SINGLE:
        if (b == EOS) return 3;
        if (b < 0x80) { *cp = (uint32_t)b; return 1; }
        if (!d->sb->hi[b - 0x80]) return -1;
        *cp = d->sb->hi[b - 0x80];
        return 1;
    case E_USER:
        if (b == EOS) return 3;
        *cp = b < 0x80 ? (uint32_t)b : 0xF780 + (uint32_t)b - 0x80;
        return 1;
    case E_REPLACEMENT:
        if (b == EOS) return 3;
        if (!d->replaced) { d->replaced = true; return -1; }
        return 3;
    case E_GB18030:
    case E_GBK:
        if (b == EOS) {
            if (!d->first && !d->second && !d->third) return 3;
            d->first = d->second = d->third = 0;
            return -1;
        }
        if (d->third) {
            if (b < 0x30 || b > 0x39) {
                prepend(d, b); prepend(d, d->third); prepend(d, d->second);
                d->first = d->second = d->third = 0;
                return -1;
            }
            uint32_t p = (uint32_t)((d->first - 0x81) * (10 * 126 * 10) + (d->second - 0x30) * (10 * 126) + (d->third - 0x81) * 10 + b - 0x30);
            d->first = d->second = d->third = 0;
            uint32_t c = gb_range_cp(p);
            if (!c) return -1;
            *cp = c;
            return 1;
        }
        if (d->second) {
            if (b >= 0x81 && b <= 0xFE) { d->third = b; return 0; }
            prepend(d, b); prepend(d, d->second);
            d->first = d->second = 0;
            return -1;
        }
        if (d->first) {
            if (b >= 0x30 && b <= 0x39) { d->second = b; return 0; }
            int lead = d->first;
            d->first = 0;
            int off = b < 0x7F ? 0x40 : 0x41;
            uint32_t c = 0;
            if ((b >= 0x40 && b <= 0x7E) || (b >= 0x80 && b <= 0xFE)) c = k_ix_gb18030[(lead - 0x81) * 190 + (b - off)];
            if (c) { *cp = c; return 1; }
            if (b < 0x80) prepend(d, b);
            return -1;
        }
        if (b < 0x80) { *cp = (uint32_t)b; return 1; }
        if (b == 0x80) { *cp = 0x20AC; return 1; }
        if (b >= 0x81 && b <= 0xFE) { d->first = b; return 0; }
        return -1;
    case E_BIG5:
        if (b == EOS) {
            if (d->lead) { d->lead = 0; return -1; }
            return 3;
        }
        if (d->lead) {
            int l = d->lead, ptr = -1;
            d->lead = 0;
            int off = b < 0x7F ? 0x40 : 0x62;
            if ((b >= 0x40 && b <= 0x7E) || (b >= 0xA1 && b <= 0xFE)) ptr = (l - 0x81) * 157 + (b - off);
            if (ptr == 1133) { *cp = 0xCA; *cp2 = 0x304; return 2; }
            if (ptr == 1135) { *cp = 0xCA; *cp2 = 0x30C; return 2; }
            if (ptr == 1164) { *cp = 0xEA; *cp2 = 0x304; return 2; }
            if (ptr == 1166) { *cp = 0xEA; *cp2 = 0x30C; return 2; }
            uint32_t c = ptr >= 0 && ptr < (int)(sizeof k_ix_big5 / sizeof k_ix_big5[0]) ? k_ix_big5[ptr] : 0;
            if (c) { *cp = c; return 1; }
            if (b < 0x80) prepend(d, b);
            return -1;
        }
        if (b < 0x80) { *cp = (uint32_t)b; return 1; }
        if (b >= 0x81 && b <= 0xFE) { d->lead = b; return 0; }
        return -1;
    case E_EUCJP:
        if (b == EOS) {
            if (d->lead) { d->lead = 0; return -1; }
            return 3;
        }
        if (d->lead == 0x8E && b >= 0xA1 && b <= 0xDF) { d->lead = 0; *cp = 0xFF61 - 0xA1 + (uint32_t)b; return 1; }
        if (d->lead == 0x8F && b >= 0xA1 && b <= 0xFE) { d->jis0212 = true; d->lead = b; return 0; }
        if (d->lead) {
            int l = d->lead;
            d->lead = 0;
            uint32_t c = 0;
            if (l >= 0xA1 && l <= 0xFE && b >= 0xA1 && b <= 0xFE) {
                int p = (l - 0xA1) * 94 + b - 0xA1;
                c = d->jis0212 ? (p < (int)(sizeof k_ix_jis0212 / sizeof k_ix_jis0212[0]) ? k_ix_jis0212[p] : 0)
                               : (p < (int)(sizeof k_ix_jis0208 / sizeof k_ix_jis0208[0]) ? k_ix_jis0208[p] : 0);
            }
            d->jis0212 = false;
            if (c) { *cp = c; return 1; }
            if (b < 0x80) prepend(d, b);
            return -1;
        }
        if (b < 0x80) { *cp = (uint32_t)b; return 1; }
        if (b == 0x8E || b == 0x8F || (b >= 0xA1 && b <= 0xFE)) { d->lead = b; return 0; }
        return -1;
    case E_ISO2022JP:
        switch (d->jstate) {
        case J_ASCII:
            if (b == 0x1B) { d->jstate = J_ESC_START; return 0; }
            if (b == EOS) return 3;
            if (b <= 0x7F && b != 0x0E && b != 0x0F) { d->joutput = false; *cp = (uint32_t)b; return 1; }
            d->joutput = false;
            return -1;
        case J_ROMAN:
            if (b == 0x1B) { d->jstate = J_ESC_START; return 0; }
            if (b == EOS) return 3;
            if (b == 0x5C) { d->joutput = false; *cp = 0xA5; return 1; }
            if (b == 0x7E) { d->joutput = false; *cp = 0x203E; return 1; }
            if (b <= 0x7F && b != 0x0E && b != 0x0F) { d->joutput = false; *cp = (uint32_t)b; return 1; }
            d->joutput = false;
            return -1;
        case J_KATAKANA:
            if (b == 0x1B) { d->jstate = J_ESC_START; return 0; }
            if (b == EOS) return 3;
            if (b >= 0x21 && b <= 0x5F) { d->joutput = false; *cp = 0xFF61 - 0x21 + (uint32_t)b; return 1; }
            d->joutput = false;
            return -1;
        case J_LEAD:
            if (b == 0x1B) { d->jstate = J_ESC_START; return 0; }
            if (b == EOS) return 3;
            if (b >= 0x21 && b <= 0x7E) { d->joutput = false; d->lead = b; d->jstate = J_TRAIL; return 0; }
            d->joutput = false;
            return -1;
        case J_TRAIL:
            if (b == 0x1B) { d->jstate = J_ESC_START; return -1; }
            if (b >= 0x21 && b <= 0x7E) {
                d->jstate = J_LEAD;
                int p = (d->lead - 0x21) * 94 + b - 0x21;
                uint32_t c = p < (int)(sizeof k_ix_jis0208 / sizeof k_ix_jis0208[0]) ? k_ix_jis0208[p] : 0;
                if (!c) return -1;
                *cp = c;
                return 1;
            }
            d->jstate = J_LEAD;
            if (b == EOS) prepend(d, EOS);
            return -1;
        case J_ESC_START:
            if (b == 0x24 || b == 0x28) { d->lead = b; d->jstate = J_ESC; return 0; }
            prepend(d, b);
            d->joutput = false;
            d->jstate = d->jout;
            return -1;
        default: {    /* J_ESC */
            int l = d->lead, st = -1;
            d->lead = 0;
            if (l == 0x28 && b == 0x42) st = J_ASCII;
            else if (l == 0x28 && b == 0x4A) st = J_ROMAN;
            else if (l == 0x28 && b == 0x49) st = J_KATAKANA;
            else if (l == 0x24 && (b == 0x40 || b == 0x42)) st = J_LEAD;
            if (st >= 0) {
                d->jstate = d->jout = st;
                bool out = d->joutput;
                d->joutput = true;
                return out ? -1 : 0;
            }
            prepend(d, b); prepend(d, l);
            d->joutput = false;
            d->jstate = d->jout;
            return -1;
        }
        }
    case E_SJIS:
        if (b == EOS) {
            if (d->lead) { d->lead = 0; return -1; }
            return 3;
        }
        if (d->lead) {
            int l = d->lead, ptr = -1;
            d->lead = 0;
            int off = b < 0x7F ? 0x40 : 0x41, loff = l < 0xA0 ? 0x81 : 0xC1;
            if ((b >= 0x40 && b <= 0x7E) || (b >= 0x80 && b <= 0xFC)) ptr = (l - loff) * 188 + b - off;
            if (ptr >= 8836 && ptr <= 10715) { *cp = 0xE000 - 8836 + (uint32_t)ptr; return 1; }
            uint32_t c = ptr >= 0 && ptr < (int)(sizeof k_ix_jis0208 / sizeof k_ix_jis0208[0]) ? k_ix_jis0208[ptr] : 0;
            if (c) { *cp = c; return 1; }
            if (b < 0x80) prepend(d, b);
            return -1;
        }
        if (b <= 0x80) { *cp = (uint32_t)b; return 1; }
        if (b >= 0xA1 && b <= 0xDF) { *cp = 0xFF61 - 0xA1 + (uint32_t)b; return 1; }
        if ((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC)) { d->lead = b; return 0; }
        return -1;
    default:    /* E_EUCKR */
        if (b == EOS) {
            if (d->lead) { d->lead = 0; return -1; }
            return 3;
        }
        if (d->lead) {
            int l = d->lead;
            d->lead = 0;
            uint32_t c = 0;
            if (b >= 0x41 && b <= 0xFE) {
                int p = (l - 0x81) * 190 + (b - 0x41);
                c = p < (int)(sizeof k_ix_euckr / sizeof k_ix_euckr[0]) ? k_ix_euckr[p] : 0;
            }
            if (c) { *cp = c; return 1; }
            if (b < 0x80) prepend(d, b);
            return -1;
        }
        if (b < 0x80) { *cp = (uint32_t)b; return 1; }
        if (b >= 0x81 && b <= 0xFE) { d->lead = b; return 0; }
        return -1;
    }
}

bool enc_decode(EncDecoder *d, const uint8_t *s, size_t n, bool flush, void (*emit)(void *ud, uint32_t cp), void *ud)
{
    size_t i = 0;
    for (;;) {
        int b;
        if (d->npre) b = d->pre[--d->npre];
        else if (d->rest_at < d->rest_n) b = d->rest[d->rest_at++];
        else if (i < n) b = s[i++];
        else if (flush) b = EOS;
        else return true;
        uint32_t cp = 0, cp2 = 0;
        int r = step(d, b, &cp, &cp2);
        if (r == 1) emit(ud, cp);
        else if (r == 2) { emit(ud, cp); emit(ud, cp2); }
        else if (r == -1) {
            if (d->fatal) {
                /* (the decoder as it is, and what was not read yet, for the next call: the I/O queue stays) */
                size_t left = (d->rest_n - d->rest_at) + (n - i);
                uint8_t *nr = left ? (uint8_t *)malloc(left) : NULL;
                if (nr) {
                    memcpy(nr, d->rest + d->rest_at, d->rest_n - d->rest_at);
                    memcpy(nr + (d->rest_n - d->rest_at), s + i, n - i);
                }
                free(d->rest);
                d->rest = nr;
                d->rest_n = nr ? left : 0;
                d->rest_at = 0;
                return false;
            }
            emit(ud, 0xFFFD);
        } else if (r == 3) {
            if (b == EOS && !d->npre) { dec_init(d); return true; }
        }
    }
}

typedef struct { char *p; size_t n, cap; bool nul; } U8Out;
static void u8_emit(void *ud, uint32_t cp)
{
    U8Out *o = (U8Out *)ud;
    if (o->n + 5 >= o->cap) {
        size_t nc = o->cap * 2 + 256;
        char *np = (char *)realloc(o->p, nc);
        if (!np) return;
        o->p = np;
        o->cap = nc;
    }
    if ((cp == 0 && !o->nul) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80) o->p[o->n++] = (char)cp;
    else if (cp < 0x800) { o->p[o->n++] = (char)(0xC0 | (cp >> 6)); o->p[o->n++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        o->p[o->n++] = (char)(0xE0 | (cp >> 12)); o->p[o->n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); o->p[o->n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        o->p[o->n++] = (char)(0xF0 | (cp >> 18)); o->p[o->n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        o->p[o->n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); o->p[o->n++] = (char)(0x80 | (cp & 0x3F));
    }
}

char *enc_decode_utf8(EncDecoder *d, const uint8_t *s, size_t n, bool flush, bool keep_nul, size_t *out_n)
{
    U8Out o = { (char *)malloc(n + 16), 0, n + 16, keep_nul };
    if (!o.p) return NULL;
    enc_decode(d, s, n, flush, u8_emit, &o);
    if (!o.p) return NULL;
    o.p[o.n] = 0;
    if (out_n) *out_n = o.n;
    return o.p;
}

/* ---- encoders ---- */

/* (an index's code points to their first pointers, sorted by code point; for Shift_JIS without pointers 8272..8835,
 * for Big5 from pointer (0xA1-0x81)*157 on, the last pointer for a few) */
typedef struct { uint32_t cp, ptr; } Rev;
typedef struct { Rev *r; size_t n; } RevMap;
static int rev_cmp(const void *a, const void *b)
{
    const Rev *x = (const Rev *)a, *y = (const Rev *)b;
    if (x->cp != y->cp) return x->cp < y->cp ? -1 : 1;
    return x->ptr < y->ptr ? -1 : x->ptr > y->ptr ? 1 : 0;
}
static void rev_build(RevMap *m, const void *ix, bool wide, size_t n, size_t skip_lo, size_t skip_hi, size_t from)
{
    m->r = (Rev *)malloc(n * sizeof(Rev));
    m->n = 0;
    if (!m->r) return;
    for (size_t p = from; p < n; p++) {
        if (p >= skip_lo && p <= skip_hi) continue;
        uint32_t c = wide ? ((const uint32_t *)ix)[p] : ((const uint16_t *)ix)[p];
        if (c) { m->r[m->n].cp = c; m->r[m->n].ptr = (uint32_t)p; m->n++; }
    }
    qsort(m->r, m->n, sizeof(Rev), rev_cmp);
}
/* (the first pointer for cp, or the last; -1 none) */
static long rev_find(const RevMap *m, uint32_t cp, bool last)
{
    size_t lo = 0, hi = m->n;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (m->r[mid].cp < cp) lo = mid + 1; else hi = mid; }
    if (lo >= m->n || m->r[lo].cp != cp) return -1;
    if (last) while (lo + 1 < m->n && m->r[lo + 1].cp == cp) lo++;
    return (long)m->r[lo].ptr;
}
static RevMap g_rev_jis0208, g_rev_sjis, g_rev_euckr, g_rev_big5, g_rev_gb;
static bool g_rev_done[5];
static const RevMap *rev(int which)
{
    if (!g_rev_done[which]) {
        g_rev_done[which] = true;
        switch (which) {
        case 0: rev_build(&g_rev_jis0208, k_ix_jis0208, false, sizeof k_ix_jis0208 / 2, 1, 0, 0); break;
        case 1: rev_build(&g_rev_sjis, k_ix_jis0208, false, sizeof k_ix_jis0208 / 2, 8272, 8835, 0); break;
        case 2: rev_build(&g_rev_euckr, k_ix_euckr, false, sizeof k_ix_euckr / 2, 1, 0, 0); break;
        case 3: rev_build(&g_rev_big5, k_ix_big5, true, sizeof k_ix_big5 / 4, 1, 0, (0xA1 - 0x81) * 157); break;
        default: rev_build(&g_rev_gb, k_ix_gb18030, false, sizeof k_ix_gb18030 / 2, 1, 0, 0); break;
        }
    }
    return which == 0 ? &g_rev_jis0208 : which == 1 ? &g_rev_sjis : which == 2 ? &g_rev_euckr : which == 3 ? &g_rev_big5 : &g_rev_gb;
}

struct EncEncoder {
    int kind;
    const SingleByteTable *sb;
    int jstate;     /* ISO-2022-JP: J_ASCII, J_ROMAN, J_LEAD (jis0208) */
};

EncEncoder *enc_encoder_new(const char *name)
{
    const SingleByteTable *sb;
    int k = kind_of(name, &sb);
    if (k < 0 || k == E_UTF8 || k == E_UTF16BE || k == E_UTF16LE || k == E_REPLACEMENT) return NULL;
    EncEncoder *e = (EncEncoder *)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->kind = k;
    e->sb = sb;
    e->jstate = J_ASCII;
    return e;
}
void enc_encoder_free(EncEncoder *e) { free(e); }

static int encode_one(EncEncoder *e, uint32_t cp, uint8_t *o)
{
    switch (e->kind) {
    case E_SINGLE:
        if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        for (int k = 0; k < 128; k++) if (e->sb->hi[k] == cp) { o[0] = (uint8_t)(0x80 + k); return 1; }
        return -1;
    case E_USER:
        if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        if (cp >= 0xF780 && cp <= 0xF7FF) { o[0] = (uint8_t)(cp - 0xF780 + 0x80); return 1; }
        return -1;
    case E_GB18030:
    case E_GBK: {
        if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        if (cp == 0xE5E5) return -1;
        if (e->kind == E_GBK && cp == 0x20AC) { o[0] = 0x80; return 1; }
        long p = rev_find(rev(4), cp, false);
        if (p >= 0) {
            long t = p % 190;
            o[0] = (uint8_t)(p / 190 + 0x81);
            o[1] = (uint8_t)(t + (t < 0x3F ? 0x40 : 0x41));
            return 2;
        }
        if (e->kind == E_GBK) return -1;
        uint32_t ptr;
        if (cp == 0xE7C7) ptr = 7457;
        else {
            size_t n = sizeof k_ix_gbr_cp / sizeof k_ix_gbr_cp[0], lo = 0, hi = n;
            while (lo + 1 < hi) { size_t m = (lo + hi) / 2; if (k_ix_gbr_cp[m] <= cp) lo = m; else hi = m; }
            ptr = k_ix_gbr_ptr[lo] + cp - k_ix_gbr_cp[lo];
        }
        o[0] = (uint8_t)(ptr / (10 * 126 * 10) + 0x81); ptr %= 10 * 126 * 10;
        o[1] = (uint8_t)(ptr / (10 * 126) + 0x30); ptr %= 10 * 126;
        o[2] = (uint8_t)(ptr / 10 + 0x81);
        o[3] = (uint8_t)(ptr % 10 + 0x30);
        return 4;
    }
    case E_BIG5: {
        if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        bool last = cp == 0x2550 || cp == 0x255E || cp == 0x2561 || cp == 0x256A || cp == 0x5341 || cp == 0x5345;
        long p = rev_find(rev(3), cp, last);
        if (p < 0) return -1;
        long t = p % 157;
        o[0] = (uint8_t)(p / 157 + 0x81);
        o[1] = (uint8_t)(t + (t < 0x3F ? 0x40 : 0x62));
        return 2;
    }
    case E_EUCJP: {
        if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        if (cp == 0xA5) { o[0] = 0x5C; return 1; }
        if (cp == 0x203E) { o[0] = 0x7E; return 1; }
        if (cp >= 0xFF61 && cp <= 0xFF9F) { o[0] = 0x8E; o[1] = (uint8_t)(cp - 0xFF61 + 0xA1); return 2; }
        if (cp == 0x2212) cp = 0xFF0D;
        long p = rev_find(rev(0), cp, false);
        if (p < 0) return -1;
        o[0] = (uint8_t)(p / 94 + 0xA1);
        o[1] = (uint8_t)(p % 94 + 0xA1);
        return 2;
    }
    case E_ISO2022JP: {
        int n = 0;
        if ((e->jstate == J_ASCII || e->jstate == J_ROMAN) && (cp == 0x0E || cp == 0x0F || cp == 0x1B)) return -2;   /* (an error with U+FFFD) */
        if (e->jstate == J_ASCII && cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        if (e->jstate == J_ROMAN && ((cp < 0x80 && cp != 0x5C && cp != 0x7E) || cp == 0xA5 || cp == 0x203E)) {
            o[0] = (uint8_t)(cp < 0x80 ? cp : cp == 0xA5 ? 0x5C : 0x7E);
            return 1;
        }
        if (cp < 0x80 && e->jstate != J_ASCII) {
            o[n++] = 0x1B; o[n++] = 0x28; o[n++] = 0x42;
            e->jstate = J_ASCII;
            o[n++] = (uint8_t)cp;
            return n;
        }
        if ((cp == 0xA5 || cp == 0x203E) && e->jstate != J_ROMAN) {
            o[n++] = 0x1B; o[n++] = 0x28; o[n++] = 0x4A;
            e->jstate = J_ROMAN;
            o[n++] = (uint8_t)(cp == 0xA5 ? 0x5C : 0x7E);
            return n;
        }
        uint32_t c = cp == 0x2212 ? 0xFF0D : cp;
        if (c >= 0xFF61 && c <= 0xFF9F) c = k_ix_iso2022jp_kana[c - 0xFF61];
        long p = rev_find(rev(0), c, false);
        if (p < 0) {
            if (e->jstate == J_LEAD) { e->jstate = J_ASCII; return -3; }   /* (ESC ( B, then the code point again) */
            return -1;
        }
        if (e->jstate != J_LEAD) { o[n++] = 0x1B; o[n++] = 0x24; o[n++] = 0x42; e->jstate = J_LEAD; }
        o[n++] = (uint8_t)(p / 94 + 0x21);
        o[n++] = (uint8_t)(p % 94 + 0x21);
        return n;
    }
    case E_SJIS: {
        if (cp <= 0x80) { o[0] = (uint8_t)cp; return 1; }
        if (cp == 0xA5) { o[0] = 0x5C; return 1; }
        if (cp == 0x203E) { o[0] = 0x7E; return 1; }
        if (cp >= 0xFF61 && cp <= 0xFF9F) { o[0] = (uint8_t)(cp - 0xFF61 + 0xA1); return 1; }
        if (cp == 0x2212) cp = 0xFF0D;
        long p = rev_find(rev(1), cp, false);
        if (p < 0) return -1;
        long lead = p / 188, t = p % 188;
        o[0] = (uint8_t)(lead + (lead < 0x1F ? 0x81 : 0xC1));
        o[1] = (uint8_t)(t + (t < 0x3F ? 0x40 : 0x41));
        return 2;
    }
    default: {   /* E_EUCKR */
        if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
        long p = rev_find(rev(2), cp, false);
        if (p < 0) return -1;
        o[0] = (uint8_t)(p / 190 + 0x81);
        o[1] = (uint8_t)(p % 190 + 0x41);
        return 2;
    }
    }
}

int enc_encode_cp(EncEncoder *e, uint32_t cp, uint8_t *out)
{
    int r = encode_one(e, cp, out);
    if (r == -3) {
        /* (ISO-2022-JP leaving jis0208 for a code point it lacks: ESC ( B, and the error for the code point) */
        out[0] = 0x1B; out[1] = 0x28; out[2] = 0x42;
        int r2 = encode_one(e, cp, out + 3);
        return r2 >= 0 ? 3 + r2 : -(3 + 100);   /* (-103: three bytes written, then an error) */
    }
    return r;
}

int enc_encode_end(EncEncoder *e, uint8_t *out)
{
    if (e->kind == E_ISO2022JP && e->jstate != J_ASCII) {
        e->jstate = J_ASCII;
        out[0] = 0x1B; out[1] = 0x28; out[2] = 0x42;
        return 3;
    }
    return 0;
}

/* (charset_tables.h's Big5 tables: css_charset.c's, not used here) */
const void *enc_std_unused_tables(int i) { return i ? (const void *)k_big5_pairs : (const void *)k_big5_index; }
