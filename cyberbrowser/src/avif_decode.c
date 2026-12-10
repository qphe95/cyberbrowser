/*
 * AVIF still images: the HEIF (ISO/IEC 23008-12) container over ISOBMFF read here, the primary item's AV1
 * picture(s) decoded through libavcodec (libdav1d, the AV1 decoder media_buffer.c links) and made RGBA by
 * libswscale.  What is read: ftyp brands; meta's pitm, iloc (construction methods 0 and 1), iinf/infe, iref
 * (dimg, auxl), idat, iprp (ipco, ipma); the properties av1C, ispe, colr (nclx), auxC, irot, imir.
 * The primary item an 'av01' or a 'grid' of them; an alpha auxiliary image (auxC
 * urn:mpeg:mpegB:cicp:systems:auxiliary:alpha) for its alpha channel.
 * Not here: image sequences (an 'avis' file without a primary item), clap cropping, ICC profiles, HDR transfer
 * functions (PQ and HLG drawn as if sRGB), premultiplied alpha (prem).
 */
#include "avif_decode.h"

#include <stdlib.h>
#include <string.h>

#define FCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static uint32_t rd16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint64_t rd64(const uint8_t *p) { return ((uint64_t)rd32(p) << 32) | rd32(p + 4); }

/* (the next box in [p, p + n) from *pos: its type and body) */
static bool box_next(const uint8_t *p, size_t n, size_t *pos, uint32_t *type, const uint8_t **body, size_t *blen)
{
    if (*pos > n || n - *pos < 8) return false;
    uint64_t sz = rd32(p + *pos);
    *type = rd32(p + *pos + 4);
    size_t hdr = 8;
    if (sz == 1) {
        if (n - *pos < 16) return false;
        sz = rd64(p + *pos + 8);
        hdr = 16;
    } else if (sz == 0) sz = n - *pos;
    if (sz < hdr || sz > n - *pos) return false;
    *body = p + *pos + hdr;
    *blen = (size_t)sz - hdr;
    *pos += (size_t)sz;
    return true;
}

/* (a bounded reader: every read checked against its end) */
typedef struct { const uint8_t *p, *e; bool bad; } Rd;
static uint64_t rdn(Rd *r, int bytes)
{
    if (bytes == 0) return 0;
    if (r->bad || r->e - r->p < bytes) { r->bad = true; return 0; }
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v = (v << 8) | r->p[i];
    r->p += bytes;
    return v;
}

#define AV_MAX_ITEMS 1024
#define AV_MAX_PROPS 512
#define AV_MAX_REFS 1024
#define AV_MAX_EXT 16
#define AV_MAX_ITEM_PROPS 32
#define AV_MAX_TILES 1024

typedef struct {
    uint32_t id, type;
    int cm;                         /* (construction method: 0 the file, 1 idat) */
    uint64_t base;
    int next;
    uint64_t eoff[AV_MAX_EXT], elen[AV_MAX_EXT];
    int nprop;
    uint16_t prop[AV_MAX_ITEM_PROPS];   /* (1-based ipco indexes, in ipma's order) */
    bool has_loc, has_info;
} AvItem;
typedef struct { uint32_t type; const uint8_t *b; size_t n; } AvProp;
typedef struct { uint32_t type, from; int nto; uint32_t *to; } AvRef;
typedef struct {
    const uint8_t *file; size_t nfile;
    uint32_t primary;
    AvItem *items; int nitems;
    AvProp props[AV_MAX_PROPS]; int nprops;
    AvRef refs[AV_MAX_REFS]; int nrefs;
    const uint8_t *idat; size_t nidat;
} Avif;

static AvItem *item_of(Avif *a, uint32_t id, bool make)
{
    for (int i = 0; i < a->nitems; i++) if (a->items[i].id == id) return &a->items[i];
    if (!make || a->nitems >= AV_MAX_ITEMS) return NULL;
    AvItem *it = &a->items[a->nitems++];
    memset(it, 0, sizeof *it);
    it->id = id;
    return it;
}

static void avif_free(Avif *a)
{
    if (!a) return;
    for (int i = 0; i < a->nrefs; i++) free(a->refs[i].to);
    free(a->items);
    free(a);
}

static bool brands_avif(const uint8_t *d, size_t n)
{
    size_t pos = 0;
    uint32_t t;
    const uint8_t *b;
    size_t bn;
    if (!box_next(d, n, &pos, &t, &b, &bn) || t != FCC('f', 't', 'y', 'p') || bn < 8) return false;
    uint32_t major = rd32(b);
    if (major == FCC('a', 'v', 'i', 'f') || major == FCC('a', 'v', 'i', 's')) return true;
    for (size_t i = 8; i + 4 <= bn; i += 4) {
        uint32_t c = rd32(b + i);
        if (c == FCC('a', 'v', 'i', 'f') || c == FCC('a', 'v', 'i', 's')) return true;
    }
    return false;
}

static void parse_iloc(Avif *a, const uint8_t *b, size_t n)
{
    Rd r = { b, b + n, false };
    int v = (int)rdn(&r, 1);
    rdn(&r, 3);
    if (v > 2) return;
    int f1 = (int)rdn(&r, 1), f2 = (int)rdn(&r, 1);
    int osz = f1 >> 4, lsz = f1 & 15, bsz = f2 >> 4, isz = (v == 1 || v == 2) ? (f2 & 15) : 0;
    if ((osz != 0 && osz != 4 && osz != 8) || (lsz != 0 && lsz != 4 && lsz != 8) || (bsz != 0 && bsz != 4 && bsz != 8) ||
        (isz != 0 && isz != 4 && isz != 8)) return;
    uint32_t count = (uint32_t)rdn(&r, v < 2 ? 2 : 4);
    for (uint32_t i = 0; i < count && !r.bad; i++) {
        uint32_t id = (uint32_t)rdn(&r, v < 2 ? 2 : 4);
        int cm = 0;
        if (v == 1 || v == 2) cm = (int)(rdn(&r, 2) & 15);
        rdn(&r, 2);   /* (data_reference_index: this file) */
        uint64_t base = rdn(&r, bsz);
        uint32_t ne = (uint32_t)rdn(&r, 2);
        AvItem *it = item_of(a, id, true);
        if (!it) { r.bad = true; break; }
        it->cm = cm;
        it->base = base;
        it->next = 0;
        it->has_loc = true;
        for (uint32_t k = 0; k < ne && !r.bad; k++) {
            if (isz) rdn(&r, isz);
            uint64_t off = rdn(&r, osz), len = rdn(&r, lsz);
            if (it->next < AV_MAX_EXT) { it->eoff[it->next] = off; it->elen[it->next] = len; it->next++; }
            else it->has_loc = false;   /* (more than it can hold: not read at all) */
        }
    }
}

static void parse_iinf(Avif *a, const uint8_t *b, size_t n)
{
    if (n < 4) return;
    int v = b[0];
    size_t pos = 4 + (v == 0 ? 2 : 4);
    uint32_t t;
    const uint8_t *e;
    size_t en;
    while (box_next(b, n, &pos, &t, &e, &en)) {
        if (t != FCC('i', 'n', 'f', 'e') || en < 4) continue;
        int iv = e[0];
        if (iv < 2) continue;
        Rd r = { e + 4, e + en, false };
        uint32_t id = (uint32_t)rdn(&r, iv == 2 ? 2 : 4);
        rdn(&r, 2);   /* (protection index) */
        uint32_t type = (uint32_t)rdn(&r, 4);
        if (r.bad) continue;
        AvItem *it = item_of(a, id, true);
        if (!it) return;
        it->type = type;
        it->has_info = true;
    }
}

static void parse_iref(Avif *a, const uint8_t *b, size_t n)
{
    if (n < 4) return;
    int v = b[0];
    size_t pos = 4;
    uint32_t t;
    const uint8_t *e;
    size_t en;
    while (box_next(b, n, &pos, &t, &e, &en) && a->nrefs < AV_MAX_REFS) {
        Rd r = { e, e + en, false };
        uint32_t from = (uint32_t)rdn(&r, v == 0 ? 2 : 4);
        uint32_t cnt = (uint32_t)rdn(&r, 2);
        if (r.bad || cnt == 0 || cnt > AV_MAX_TILES) continue;
        AvRef *rf = &a->refs[a->nrefs];
        rf->to = (uint32_t *)malloc(cnt * sizeof(uint32_t));
        if (!rf->to) return;
        rf->type = t;
        rf->from = from;
        rf->nto = 0;
        for (uint32_t k = 0; k < cnt && !r.bad; k++) rf->to[rf->nto++] = (uint32_t)rdn(&r, v == 0 ? 2 : 4);
        if (r.bad) { free(rf->to); rf->to = NULL; continue; }
        a->nrefs++;
    }
}

static void parse_iprp(Avif *a, const uint8_t *b, size_t n)
{
    size_t pos = 0;
    uint32_t t;
    const uint8_t *e;
    size_t en;
    while (box_next(b, n, &pos, &t, &e, &en)) {
        if (t == FCC('i', 'p', 'c', 'o')) {
            size_t pp = 0;
            uint32_t pt;
            const uint8_t *pb;
            size_t pn;
            while (box_next(e, en, &pp, &pt, &pb, &pn) && a->nprops < AV_MAX_PROPS) {
                a->props[a->nprops].type = pt;
                a->props[a->nprops].b = pb;
                a->props[a->nprops].n = pn;
                a->nprops++;
            }
        } else if (t == FCC('i', 'p', 'm', 'a')) {
            if (en < 4) continue;
            int v = e[0];
            uint32_t flags = ((uint32_t)e[1] << 16) | ((uint32_t)e[2] << 8) | e[3];
            Rd r = { e + 4, e + en, false };
            uint32_t cnt = (uint32_t)rdn(&r, 4);
            for (uint32_t i = 0; i < cnt && !r.bad; i++) {
                uint32_t id = (uint32_t)rdn(&r, v < 1 ? 2 : 4);
                int na = (int)rdn(&r, 1);
                AvItem *it = item_of(a, id, true);
                for (int k = 0; k < na && !r.bad; k++) {
                    uint32_t x = (uint32_t)rdn(&r, (flags & 1) ? 2 : 1);
                    uint32_t idx = (flags & 1) ? (x & 0x7fff) : (x & 0x7f);
                    if (it && idx && it->nprop < AV_MAX_ITEM_PROPS) it->prop[it->nprop++] = (uint16_t)idx;
                }
            }
        }
    }
}

static Avif *avif_parse(const uint8_t *d, size_t n)
{
    if (!d || n < 16 || !brands_avif(d, n)) return NULL;
    Avif *a = (Avif *)calloc(1, sizeof(Avif));
    if (!a) return NULL;
    a->items = (AvItem *)calloc(AV_MAX_ITEMS, sizeof(AvItem));
    if (!a->items) { free(a); return NULL; }
    a->file = d;
    a->nfile = n;
    size_t pos = 0;
    uint32_t t;
    const uint8_t *b;
    size_t bn;
    bool meta = false;
    while (box_next(d, n, &pos, &t, &b, &bn)) {
        if (t != FCC('m', 'e', 't', 'a') || bn < 4 || meta) continue;
        meta = true;
        size_t mp = 4;
        uint32_t mt;
        const uint8_t *mb;
        size_t mn;
        while (box_next(b, bn, &mp, &mt, &mb, &mn)) {
            if (mt == FCC('p', 'i', 't', 'm') && mn >= 6) a->primary = mb[0] == 0 ? rd16(mb + 4) : (mn >= 8 ? rd32(mb + 4) : 0);
            else if (mt == FCC('i', 'l', 'o', 'c')) parse_iloc(a, mb, mn);
            else if (mt == FCC('i', 'i', 'n', 'f')) parse_iinf(a, mb, mn);
            else if (mt == FCC('i', 'r', 'e', 'f')) parse_iref(a, mb, mn);
            else if (mt == FCC('i', 'p', 'r', 'p')) parse_iprp(a, mb, mn);
            else if (mt == FCC('i', 'd', 'a', 't')) { a->idat = mb; a->nidat = mn; }
        }
    }
    if (!meta || !a->primary || !item_of(a, a->primary, false)) { avif_free(a); return NULL; }
    return a;
}

/* (an item's property of that type, its body; NULL none) */
static const AvProp *prop_of(Avif *a, AvItem *it, uint32_t type)
{
    for (int i = 0; i < it->nprop; i++) {
        int k = it->prop[i] - 1;
        if (k >= 0 && k < a->nprops && a->props[k].type == type) return &a->props[k];
    }
    return NULL;
}

/* (an item's bytes, its extents put together: malloc'ed) */
static uint8_t *item_data(Avif *a, AvItem *it, size_t *len)
{
    *len = 0;
    if (!it->has_loc || it->next == 0) return NULL;
    const uint8_t *src = it->cm == 1 ? a->idat : a->file;
    size_t nsrc = it->cm == 1 ? a->nidat : a->nfile;
    if (!src || it->cm > 1) return NULL;
    uint64_t total = 0;
    for (int i = 0; i < it->next; i++) {
        uint64_t off = it->base + it->eoff[i], l = it->elen[i];
        if (l == 0) l = off < nsrc ? nsrc - off : 0;   /* (0: to the end) */
        if (off > nsrc || l > nsrc - off) return NULL;
        total += l;
    }
    if (total == 0 || total > (1ull << 30)) return NULL;
    uint8_t *out = (uint8_t *)malloc((size_t)total + 64);
    if (!out) return NULL;
    size_t at = 0;
    for (int i = 0; i < it->next; i++) {
        uint64_t off = it->base + it->eoff[i], l = it->elen[i];
        if (l == 0) l = nsrc - off;
        memcpy(out + at, src + off, (size_t)l);
        at += (size_t)l;
    }
    memset(out + at, 0, 64);
    *len = at;
    return out;
}

static const AvRef *ref_from(Avif *a, uint32_t type, uint32_t from)
{
    for (int i = 0; i < a->nrefs; i++) if (a->refs[i].type == type && a->refs[i].from == from) return &a->refs[i];
    return NULL;
}

/* (the alpha auxiliary image of an item: an auxl reference to it, its auxC the alpha URN) */
static AvItem *alpha_of(Avif *a, uint32_t id)
{
    for (int i = 0; i < a->nrefs; i++) {
        AvRef *r = &a->refs[i];
        if (r->type != FCC('a', 'u', 'x', 'l')) continue;
        bool to = false;
        for (int k = 0; k < r->nto; k++) to |= r->to[k] == id;
        if (!to) continue;
        AvItem *ai = item_of(a, r->from, false);
        if (!ai) continue;
        const AvProp *c = prop_of(a, ai, FCC('a', 'u', 'x', 'C'));
        if (!c || c->n < 5) continue;
        const char *urn = (const char *)c->b + 4;
        size_t ul = c->n - 4;
        if ((ul >= 43 && !memcmp(urn, "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha", 43)) ||
            (ul >= 26 && !memcmp(urn, "urn:mpeg:hevc:2015:auxid:1", 26))) return ai;
    }
    return NULL;
}

/* (an item's size: ispe; a grid's from its own description when it has no ispe) */
static bool item_size(Avif *a, AvItem *it, int *w, int *h)
{
    const AvProp *p = prop_of(a, it, FCC('i', 's', 'p', 'e'));
    if (p && p->n >= 12) { *w = (int)rd32(p->b + 4); *h = (int)rd32(p->b + 8); return *w > 0 && *h > 0; }
    if (it->type == FCC('g', 'r', 'i', 'd')) {
        size_t n = 0;
        uint8_t *g = item_data(a, it, &n);
        bool ok = false;
        if (g && n >= 8) {
            bool big = g[1] & 1;
            if (!big) { *w = (int)rd16(g + 4); *h = (int)rd16(g + 6); ok = true; }
            else if (n >= 12) { *w = (int)rd32(g + 4); *h = (int)rd32(g + 8); ok = true; }
        }
        free(g);
        return ok && *w > 0 && *h > 0;
    }
    return false;
}

bool avif_probe(const uint8_t *d, size_t n, int *w, int *h)
{
    *w = *h = 0;
    if (!d || n < 16 || !brands_avif(d, n)) return false;
    Avif *a = avif_parse(d, n);
    if (!a) return true;   /* (an AVIF all the same: one this can't read) */
    AvItem *it = item_of(a, a->primary, false);
    int iw = 0, ih = 0;
    if (it && item_size(a, it, &iw, &ih)) {
        const AvProp *r = prop_of(a, it, FCC('i', 'r', 'o', 't'));
        if (r && r->n >= 1 && (r->b[0] & 1)) { int t = iw; iw = ih; ih = t; }
        *w = iw;
        *h = ih;
    }
    avif_free(a);
    return true;
}

#ifdef CYBER_HAVE_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>

static const AVCodec *av1_decoder(void)
{
    const AVCodec *c = avcodec_find_decoder_by_name("libdav1d");
    if (!c) c = avcodec_find_decoder_by_name("libaom-av1");
    return c;   /* (ffmpeg's own "av1" decodes only through a hardware decoder: not that) */
}

bool avif_decoder_available(void)
{
    static int have = -1;
    if (have < 0) have = av1_decoder() != NULL;
    return have != 0;
}

/* (one AV1 picture: its OBUs, its av1C as the decoder's extradata) */
static AVFrame *decode_av1(const uint8_t *obu, size_t n, const AvProp *av1c)
{
    const AVCodec *codec = av1_decoder();
    if (!codec) return NULL;
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c) return NULL;
    if (av1c && av1c->n >= 4) {
        c->extradata = (uint8_t *)av_mallocz(av1c->n + AV_INPUT_BUFFER_PADDING_SIZE);
        if (c->extradata) { memcpy(c->extradata, av1c->b, av1c->n); c->extradata_size = (int)av1c->n; }
    }
    c->thread_count = 2;
    AVFrame *f = NULL;
    AVPacket *pk = av_packet_alloc();
    if (pk && avcodec_open2(c, codec, NULL) == 0 && av_new_packet(pk, (int)n) == 0) {
        memcpy(pk->data, obu, n);
        pk->flags |= AV_PKT_FLAG_KEY;
        if (avcodec_send_packet(c, pk) == 0) {
            avcodec_send_packet(c, NULL);
            f = av_frame_alloc();
            if (f && avcodec_receive_frame(c, f) != 0) { av_frame_free(&f); f = NULL; }
        }
    }
    av_packet_free(&pk);
    avcodec_free_context(&c);
    return f;
}

static int sws_cs_of(int spc)
{
    switch (spc) {
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_FCC: return SWS_CS_FCC;
    case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT2020_NCL: case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
    default: return SWS_CS_ITU601;
    }
}

/* (a color picture as RGBA, w * h * 4; colr's nclx where the bitstream says nothing) */
static uint8_t *frame_rgba(AVFrame *f, const AvProp *colr)
{
    int w = f->width, h = f->height;
    if (w <= 0 || h <= 0 || (int64_t)w * h > (1 << 28)) return NULL;
    int spc = f->colorspace, full = f->color_range == AVCOL_RANGE_JPEG;
    if (colr && colr->n >= 11 && rd32(colr->b) == FCC('n', 'c', 'l', 'x')) {
        int m = (int)rd16(colr->b + 8);
        if (spc == AVCOL_SPC_UNSPECIFIED) spc = m;
        if (f->color_range == AVCOL_RANGE_UNSPECIFIED) full = (colr->b[10] & 0x80) != 0;
    }
    enum AVPixelFormat src = (enum AVPixelFormat)f->format;
    /* (identity matrix: the planes are G, B, R, as GBR planar is) */
    if (spc == AVCOL_SPC_RGB) {
        if (src == AV_PIX_FMT_YUV444P) src = AV_PIX_FMT_GBRP;
        else if (src == AV_PIX_FMT_YUV444P10LE) src = AV_PIX_FMT_GBRP10LE;
        else if (src == AV_PIX_FMT_YUV444P12LE) src = AV_PIX_FMT_GBRP12LE;
    }
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 4);
    if (!out) return NULL;
    struct SwsContext *s = sws_getContext(w, h, src, w, h, AV_PIX_FMT_RGBA, SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, NULL, NULL, NULL);
    if (!s) { free(out); return NULL; }
    if (src != AV_PIX_FMT_GBRP && src != AV_PIX_FMT_GBRP10LE && src != AV_PIX_FMT_GBRP12LE)
        sws_setColorspaceDetails(s, sws_getCoefficients(sws_cs_of(spc)), full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    uint8_t *dst[4] = { out, NULL, NULL, NULL };
    int ds[4] = { w * 4, 0, 0, 0 };
    sws_scale(s, (const uint8_t *const *)f->data, f->linesize, 0, h, dst, ds);
    sws_freeContext(s);
    return out;
}

/* (an alpha picture's first plane as 8-bit full-range alpha, w * h) */
static uint8_t *frame_alpha(AVFrame *f)
{
    int w = f->width, h = f->height;
    const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get((enum AVPixelFormat)f->format);
    if (!pd || w <= 0 || h <= 0 || (int64_t)w * h > (1 << 28)) return NULL;
    int depth = pd->comp[0].depth;
    bool full = f->color_range == AVCOL_RANGE_JPEG;
    uint8_t *out = (uint8_t *)malloc((size_t)w * h);
    if (!out) return NULL;
    double maxv = (double)((1 << depth) - 1), lo = 16.0 * (1 << (depth - 8)), span = 219.0 * (1 << (depth - 8));
    for (int y = 0; y < h; y++) {
        const uint8_t *row = f->data[0] + (size_t)y * f->linesize[0];
        for (int x = 0; x < w; x++) {
            double v = depth > 8 ? (double)(row[2 * x] | (row[2 * x + 1] << 8)) : (double)row[x];
            double a = full ? v / maxv : (v - lo) / span;
            a = a < 0 ? 0 : a > 1 ? 1 : a;
            out[(size_t)y * w + x] = (uint8_t)(a * 255.0 + 0.5);
        }
    }
    return out;
}

/* (an item's picture: RGBA (chans 4) or alpha (chans 1), an av01 or a grid of them; *w, *h its size) */
static uint8_t *decode_item(Avif *a, AvItem *it, int chans, int *w, int *h, int depth)
{
    *w = *h = 0;
    if (!it || depth > 2) return NULL;
    if (it->type == FCC('a', 'v', '0', '1')) {
        size_t n = 0;
        uint8_t *obu = item_data(a, it, &n);
        if (!obu) return NULL;
        AVFrame *f = decode_av1(obu, n, prop_of(a, it, FCC('a', 'v', '1', 'C')));
        free(obu);
        if (!f) return NULL;
        uint8_t *px = chans == 4 ? frame_rgba(f, prop_of(a, it, FCC('c', 'o', 'l', 'r'))) : frame_alpha(f);
        if (px) { *w = f->width; *h = f->height; }
        av_frame_free(&f);
        return px;
    }
    if (it->type == FCC('g', 'r', 'i', 'd')) {
        size_t n = 0;
        uint8_t *g = item_data(a, it, &n);
        if (!g || n < 8) { free(g); return NULL; }
        bool big = g[1] & 1;
        int rows = g[2] + 1, cols = g[3] + 1;
        int ow = big ? (n >= 12 ? (int)rd32(g + 4) : 0) : (int)rd16(g + 4);
        int oh = big ? (n >= 12 ? (int)rd32(g + 8) : 0) : (int)rd16(g + 6);
        free(g);
        const AvRef *tiles = ref_from(a, FCC('d', 'i', 'm', 'g'), it->id);
        if (!tiles || tiles->nto != rows * cols || ow <= 0 || oh <= 0 || (int64_t)ow * oh > (1 << 28)) return NULL;
        uint8_t *out = (uint8_t *)calloc((size_t)ow * oh, (size_t)chans);
        if (!out) return NULL;
        int tw0 = 0, th0 = 0;
        for (int t = 0; t < tiles->nto; t++) {
            int tw = 0, th = 0;
            uint8_t *tp = decode_item(a, item_of(a, tiles->to[t], false), chans, &tw, &th, depth + 1);
            if (!tp) { free(out); return NULL; }
            if (t == 0) { tw0 = tw; th0 = th; }
            int r = t / cols, c = t % cols, x0 = c * tw0, y0 = r * th0;
            for (int y = 0; y < th && y0 + y < oh; y++) {
                int cw = tw;
                if (x0 + cw > ow) cw = ow - x0;
                if (cw > 0) memcpy(out + ((size_t)(y0 + y) * ow + x0) * chans, tp + (size_t)y * tw * chans, (size_t)cw * chans);
            }
            free(tp);
        }
        *w = ow;
        *h = oh;
        return out;
    }
    return NULL;
}

/* (irot: counter-clockwise quarter turns; imir: axis 0 a left-right flip, 1 a top-bottom one) */
static uint8_t *rotate_ccw(uint8_t *px, int *w, int *h)
{
    int ow = *w, oh = *h;
    uint32_t *s = (uint32_t *)px, *d = (uint32_t *)malloc((size_t)ow * oh * 4);
    if (!d) return px;
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) d[(size_t)(ow - 1 - x) * oh + y] = s[(size_t)y * ow + x];
    free(px);
    *w = oh;
    *h = ow;
    return (uint8_t *)d;
}
static void mirror(uint8_t *px, int w, int h, int axis)
{
    uint32_t *s = (uint32_t *)px;
    if (axis == 0) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w / 2; x++) { uint32_t t = s[(size_t)y * w + x]; s[(size_t)y * w + x] = s[(size_t)y * w + w - 1 - x]; s[(size_t)y * w + w - 1 - x] = t; }
    } else {
        for (int y = 0; y < h / 2; y++)
            for (int x = 0; x < w; x++) { uint32_t t = s[(size_t)y * w + x]; s[(size_t)y * w + x] = s[(size_t)(h - 1 - y) * w + x]; s[(size_t)(h - 1 - y) * w + x] = t; }
    }
}

uint8_t *avif_decode_rgba(const uint8_t *d, size_t n, int *w, int *h)
{
    *w = *h = 0;
    Avif *a = avif_parse(d, n);
    if (!a) return NULL;
    AvItem *it = item_of(a, a->primary, false);
    int cw = 0, ch = 0;
    uint8_t *px = decode_item(a, it, 4, &cw, &ch, 0);
    if (px) {
        AvItem *ai = alpha_of(a, a->primary);
        if (ai) {
            int aw = 0, ah = 0;
            uint8_t *al = decode_item(a, ai, 1, &aw, &ah, 0);
            if (al && aw == cw && ah == ch)
                for (size_t i = 0, np = (size_t)cw * ch; i < np; i++) px[i * 4 + 3] = al[i];
            free(al);
        }
        /* (the transformative properties, in the order ipma gives them) */
        for (int i = 0; i < it->nprop; i++) {
            int k = it->prop[i] - 1;
            if (k < 0 || k >= a->nprops || a->props[k].n < 1) continue;
            if (a->props[k].type == FCC('i', 'r', 'o', 't')) { for (int q = a->props[k].b[0] & 3; q > 0; q--) px = rotate_ccw(px, &cw, &ch); }
            else if (a->props[k].type == FCC('i', 'm', 'i', 'r')) mirror(px, cw, ch, a->props[k].b[0] & 1);
        }
        *w = cw;
        *h = ch;
    }
    avif_free(a);
    return px;
}

#else

bool avif_decoder_available(void) { return false; }
uint8_t *avif_decode_rgba(const uint8_t *d, size_t n, int *w, int *h) { (void)d; (void)n; *w = *h = 0; return NULL; }

#endif
