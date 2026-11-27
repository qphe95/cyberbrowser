/* inflate_stream.h - gzip / zlib / raw deflate decoded as the bytes arrive.
 *
 * A body's coded bytes are fed in pieces; after each, out[0 .. out_len) is
 * what the bytes so far decode to (every whole deflate block).  The block
 * still arriving is decoded again from its start when more comes, so the
 * cost stays near one decode of the body.  (The network's way of handing a
 * page to its parser as it arrives, gzip being what most servers send.) */
#ifndef INFLATE_STREAM_H
#define INFLATE_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { INFLATE_GZIP, INFLATE_ZLIB, INFLATE_RAW } InflateKind;

typedef struct InflateStream {
    InflateKind kind;
    int state;                  /* 0 the header, 1 blocks, 2 done, -1 not deflate after all */
    uint8_t *in;                /* every coded byte fed */
    size_t in_len, in_cap;
    size_t pos;                 /* the next block's first byte (and bits of it, bitbuf/bitcnt) */
    int bitbuf, bitcnt;
    uint8_t *out;               /* what they decode to */
    size_t out_len, out_cap;
} InflateStream;

void inflate_stream_init(InflateStream *z, InflateKind kind);
/* False once the stream is found not to decode (z->state -1). */
bool inflate_stream_feed(InflateStream *z, const uint8_t *p, size_t n);
void inflate_stream_free(InflateStream *z);

#endif
