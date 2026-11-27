/* inflate_stream.c - deflate (RFC 1951) in gzip (RFC 1952) or zlib (RFC
 * 1950) framing, decoded a whole block at a time as the bytes arrive (see
 * inflate_stream.h).  The decoder is puff's way (Mark Adler's reference
 * inflater): canonical Huffman codes as counts and symbols, decoded a bit at
 * a time; running out of input mid-block abandons the block (longjmp) until
 * more comes. */
#include "inflate_stream.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30
#define MAXCODES (MAXLCODES + MAXDCODES)
#define FIXLCODES 288

enum { RUN_OK = 0, RUN_MORE = 1, RUN_BAD = 2 };

typedef struct Run {
    InflateStream *z;
    size_t pos;
    int bitbuf, bitcnt;
    size_t outcnt;
    jmp_buf env;
} Run;

typedef struct Huffman {
    short *count;
    short *symbol;
} Huffman;

static int bits(Run *s, int need) {
    long val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->pos >= s->z->in_len) longjmp(s->env, RUN_MORE);
        val |= (long)s->z->in[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = (int)(val >> need);
    s->bitcnt -= need;
    return (int)(val & ((1L << need) - 1));
}

static void put(Run *s, uint8_t b) {
    InflateStream *z = s->z;
    if (s->outcnt == z->out_cap) {
        size_t cap = z->out_cap ? z->out_cap * 2 : 65536;
        uint8_t *o = (uint8_t *)realloc(z->out, cap);
        if (!o) longjmp(s->env, RUN_BAD);
        z->out = o;
        z->out_cap = cap;
    }
    z->out[s->outcnt++] = b;
}

static void stored(Run *s) {
    InflateStream *z = s->z;
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->pos + 4 > z->in_len) longjmp(s->env, RUN_MORE);
    unsigned len = z->in[s->pos] | ((unsigned)z->in[s->pos + 1] << 8);
    unsigned nlen = z->in[s->pos + 2] | ((unsigned)z->in[s->pos + 3] << 8);
    if (len != (~nlen & 0xffffu)) longjmp(s->env, RUN_BAD);
    if (s->pos + 4 + len > z->in_len) longjmp(s->env, RUN_MORE);
    s->pos += 4;
    for (unsigned i = 0; i < len; i++) put(s, z->in[s->pos++]);
}

static int decode(Run *s, const Huffman *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        code |= bits(s, 1);
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -10;
}

/* (0: a complete code; > 0: incomplete; < 0: over-subscribed) */
static int construct(Huffman *h, const short *length, int n) {
    short offs[MAXBITS + 1];
    for (int len = 0; len <= MAXBITS; len++) h->count[len] = 0;
    for (int symbol = 0; symbol < n; symbol++) h->count[length[symbol]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (int len = 1; len < MAXBITS; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (int symbol = 0; symbol < n; symbol++)
        if (length[symbol] != 0) h->symbol[offs[length[symbol]]++] = (short)symbol;
    return left;
}

static void codes(Run *s, const Huffman *lencode, const Huffman *distcode) {
    static const short lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const short lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                   3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const short dists[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                    8193, 12289, 16385, 24577};
    static const short dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                   7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    int symbol;
    do {
        symbol = decode(s, lencode);
        if (symbol < 0) longjmp(s->env, RUN_BAD);
        if (symbol < 256) {
            put(s, (uint8_t)symbol);
        } else if (symbol > 256) {
            symbol -= 257;
            if (symbol >= 29) longjmp(s->env, RUN_BAD);
            int len = lbase[symbol] + bits(s, lext[symbol]);
            symbol = decode(s, distcode);
            if (symbol < 0 || symbol >= 30) longjmp(s->env, RUN_BAD);
            size_t dist = (size_t)dists[symbol] + (size_t)bits(s, dext[symbol]);
            if (dist > s->outcnt) longjmp(s->env, RUN_BAD);
            while (len--) put(s, s->z->out[s->outcnt - dist]);
            symbol = 257;
        }
    } while (symbol != 256);
}

static void fixed(Run *s) {
    short lencnt[MAXBITS + 1], lensym[FIXLCODES];
    short distcnt[MAXBITS + 1], distsym[MAXDCODES];
    Huffman lencode = {lencnt, lensym}, distcode = {distcnt, distsym};
    short lengths[FIXLCODES];
    int symbol = 0;
    for (; symbol < 144; symbol++) lengths[symbol] = 8;
    for (; symbol < 256; symbol++) lengths[symbol] = 9;
    for (; symbol < 280; symbol++) lengths[symbol] = 7;
    for (; symbol < FIXLCODES; symbol++) lengths[symbol] = 8;
    construct(&lencode, lengths, FIXLCODES);
    for (symbol = 0; symbol < MAXDCODES; symbol++) lengths[symbol] = 5;
    construct(&distcode, lengths, MAXDCODES);
    codes(s, &lencode, &distcode);
}

static void dynamic(Run *s) {
    static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    short lengths[MAXCODES];
    short lencnt[MAXBITS + 1], lensym[MAXLCODES];
    short distcnt[MAXBITS + 1], distsym[MAXDCODES];
    Huffman lencode = {lencnt, lensym}, distcode = {distcnt, distsym};
    int nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
    if (nlen > MAXLCODES || ndist > MAXDCODES) longjmp(s->env, RUN_BAD);
    int index = 0;
    for (; index < ncode; index++) lengths[order[index]] = (short)bits(s, 3);
    for (; index < 19; index++) lengths[order[index]] = 0;
    if (construct(&lencode, lengths, 19) != 0) longjmp(s->env, RUN_BAD);
    index = 0;
    while (index < nlen + ndist) {
        int symbol = decode(s, &lencode);
        if (symbol < 0) longjmp(s->env, RUN_BAD);
        if (symbol < 16) {
            lengths[index++] = (short)symbol;
        } else {
            int len = 0;
            if (symbol == 16) {
                if (index == 0) longjmp(s->env, RUN_BAD);
                len = lengths[index - 1];
                symbol = 3 + bits(s, 2);
            } else if (symbol == 17) {
                symbol = 3 + bits(s, 3);
            } else {
                symbol = 11 + bits(s, 7);
            }
            if (index + symbol > nlen + ndist) longjmp(s->env, RUN_BAD);
            while (symbol--) lengths[index++] = (short)len;
        }
    }
    if (lengths[256] == 0) longjmp(s->env, RUN_BAD);
    int err = construct(&lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) longjmp(s->env, RUN_BAD);
    err = construct(&distcode, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) longjmp(s->env, RUN_BAD);
    codes(s, &lencode, &distcode);
}

/* One block from z's committed place: RUN_OK (s holds where it ends, *last
 * whether it was the final one), RUN_MORE, RUN_BAD. */
static int run_block(Run *s, int *last) {
    int r = setjmp(s->env);
    if (r) return r;
    *last = bits(s, 1);
    int type = bits(s, 2);
    if (type == 0) stored(s);
    else if (type == 1) fixed(s);
    else if (type == 2) dynamic(s);
    else return RUN_BAD;
    return RUN_OK;
}

/* The framing's header: 1 read (z->pos after it), 0 not all here yet, -1 bad. */
static int header(InflateStream *z) {
    const uint8_t *p = z->in;
    size_t n = z->in_len;
    if (z->kind == INFLATE_RAW) { z->pos = 0; return 1; }
    if (z->kind == INFLATE_ZLIB) {
        if (n < 2) return 0;
        unsigned cmf = p[0], flg = p[1];
        if ((cmf & 15) != 8 || (cmf >> 4) > 7 || (cmf * 256 + flg) % 31 || (flg & 32)) {
            z->kind = INFLATE_RAW;      /* ("deflate" sent raw, as some servers do) */
            z->pos = 0;
            return 1;
        }
        z->pos = 2;
        return 1;
    }
    if (n < 10) return 0;
    if (p[0] != 0x1f || p[1] != 0x8b || p[2] != 8) return -1;
    unsigned flags = p[3];
    size_t i = 10;
    if (flags & 4) {
        if (i + 2 > n) return 0;
        i += 2 + (p[i] | ((size_t)p[i + 1] << 8));
        if (i > n) return 0;
    }
    if (flags & 8) { while (i < n && p[i]) i++; if (i >= n) return 0; i++; }
    if (flags & 16) { while (i < n && p[i]) i++; if (i >= n) return 0; i++; }
    if (flags & 2) i += 2;
    if (i > n) return 0;
    z->pos = i;
    return 1;
}

void inflate_stream_init(InflateStream *z, InflateKind kind) {
    memset(z, 0, sizeof(*z));
    z->kind = kind;
}

bool inflate_stream_feed(InflateStream *z, const uint8_t *p, size_t n) {
    if (z->state < 0) return false;
    if (z->state == 2 || !n) return true;
    if (z->in_len + n > z->in_cap) {
        size_t cap = z->in_cap ? z->in_cap : 65536;
        while (cap < z->in_len + n) cap *= 2;
        uint8_t *b = (uint8_t *)realloc(z->in, cap);
        if (!b) { z->state = -1; return false; }
        z->in = b;
        z->in_cap = cap;
    }
    memcpy(z->in + z->in_len, p, n);
    z->in_len += n;
    if (z->state == 0) {
        int h = header(z);
        if (h < 0) { z->state = -1; return false; }
        if (h == 0) return true;
        z->state = 1;
    }
    while (z->state == 1) {
        Run s;
        s.z = z;
        s.pos = z->pos;
        s.bitbuf = z->bitbuf;
        s.bitcnt = z->bitcnt;
        s.outcnt = z->out_len;
        int last = 0;
        int r = run_block(&s, &last);
        if (r == RUN_MORE) break;
        if (r != RUN_OK) { z->state = -1; return false; }
        z->pos = s.pos;
        z->bitbuf = s.bitbuf;
        z->bitcnt = s.bitcnt;
        z->out_len = s.outcnt;
        if (last) z->state = 2;
    }
    return true;
}

void inflate_stream_free(InflateStream *z) {
    free(z->in);
    free(z->out);
    memset(z, 0, sizeof(*z));
}
