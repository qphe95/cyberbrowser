#ifndef GPU_INPUT_H
#define GPU_INPUT_H

/* What the GPU process takes from a tab besides the display list itself
 * (SANDBOX_DESIGN.md sections 5.2 and 8.7.3): its uploads of glyph atlas
 * bands and images, and the frame header's numbers the shim (gpu_main.c)
 * allocates and presents with.  Pure C, no library calls, bounded loops:
 * proved with Frama-C/WP (tools/prove.sh gpu_input) free of undefined
 * behavior for any bytes (P1), bounded (P7), accepting only messages of the
 * grammars below with every field it passes on in range.  It also decides
 * when a font slot or an image counts as uploaded in the tab's namespace
 * (GpuClientRes, which gpu_decode.c checks every record against): only once
 * its pixels are in place, so P5's "every glyph names an uploaded atlas"
 * means one that can be drawn.
 *
 *   TG_ATLAS   slot, width, height, y0, rows (little-endian uint32), then
 *              rows * width bytes: rows y0 .. y0 + rows - 1 of the slot's
 *              atlas; slot < GPU_FONT_SLOTS, 1 <= width, height <= 4096,
 *              y0 + rows <= height, nothing after
 *   TG_IMAGE   id, width, height, then width * height * 4 bytes (RGBA);
 *              id < GPU_MAX_IMAGES, 1 <= width, height <= 16384, nothing after
 *   TG_FRAME   the GpuFrame header (gpu_wire.h, ten uint32), at most
 *              GPU_MAX_CMDS records and GPU_MAX_MASKS masks; the rest is
 *              gpu_decode's */

#include <stdbool.h>
#include <stdint.h>
#include "proto.h"
#include "gpu_wire.h"
#include "gpu_decode.h"

#define GPU_ATLAS_MAX 4096
#define GPU_IMAGE_MAX 16384
#define GPU_CLIENT_BYTES (1024ull << 20)    /* a tab's resources, at most */
#define GPU_MAX_SCROLLS 64                  /* the UI's scrolls a tab hasn't seen, kept */

#define TG_ATLAS_BYTES 20u
#define TG_IMAGE_BYTES 12u

/* The CPU copy of an atlas (w * h bytes) or an image (w * h * 4). */
typedef struct GpuPixels {
    uint8_t *px;                    /* NULL: none */
    uint32_t w, h;
} GpuPixels;

/* One of the UI's scrolls (UG_SCROLL) that the tab hadn't seen. */
typedef struct GpuScroll {
    uint32_t seq;
    int32_t dy;
} GpuScroll;

enum { GPU_UP_DROP = 0, GPU_UP_WRITE, GPU_UP_NEW };

/*@ logic integer g32{L}(uint8_t *p) = p[0] + p[1] * 0x100 + p[2] * 0x10000 + p[3] * 0x1000000;

    predicate atlas_ok{L}(TgAtlas *a, integer len) =
        a->slot < GPU_FONT_SLOTS && 1 <= a->width <= GPU_ATLAS_MAX && 1 <= a->height <= GPU_ATLAS_MAX &&
        a->y0 + a->rows <= a->height && len == TG_ATLAS_BYTES + a->rows * a->width;

    predicate image_ok{L}(TgImage *t, integer len) =
        t->id < GPU_MAX_IMAGES && 1 <= t->width <= GPU_IMAGE_MAX && 1 <= t->height <= GPU_IMAGE_MAX &&
        len == TG_IMAGE_BYTES + t->width * t->height * 4;
 */

/* TG_ATLAS's header into *a; false unless the message is of the grammar. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid(a) && \separated(a, m + (0 .. len - 1));
    assigns *a;
    ensures \result <==> len >= TG_ATLAS_BYTES && g32(m) < GPU_FONT_SLOTS &&
        1 <= g32(m + 4) <= GPU_ATLAS_MAX && 1 <= g32(m + 8) <= GPU_ATLAS_MAX &&
        g32(m + 12) + g32(m + 16) <= g32(m + 8) && len == TG_ATLAS_BYTES + g32(m + 16) * g32(m + 4);
    ensures \result ==> atlas_ok(a, len) && a->slot == g32(m) && a->width == g32(m + 4) &&
        a->height == g32(m + 8) && a->y0 == g32(m + 12) && a->rows == g32(m + 16);
 */
bool gpu_atlas_parse(const uint8_t *m, uint32_t len, TgAtlas *a);

/* TG_IMAGE's header into *t; false unless the message is of the grammar. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid(t) && \separated(t, m + (0 .. len - 1));
    assigns *t;
    ensures \result <==> len >= TG_IMAGE_BYTES && g32(m) < GPU_MAX_IMAGES &&
        1 <= g32(m + 4) <= GPU_IMAGE_MAX && 1 <= g32(m + 8) <= GPU_IMAGE_MAX &&
        len == TG_IMAGE_BYTES + g32(m + 4) * g32(m + 8) * 4;
    ensures \result ==> image_ok(t, len) && t->id == g32(m) && t->width == g32(m + 4) && t->height == g32(m + 8);
 */
bool gpu_image_parse(const uint8_t *m, uint32_t len, TgImage *t);

/* TG_IMAGE_DL's header into *t (the list after it is gpu_decode's to
 * check); false unless the message is of the grammar: a drawn image is a
 * render target's size at most. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid(t) && \separated(t, m + (0 .. len - 1));
    assigns *t;
    ensures \result <==> len >= TG_IMAGE_BYTES + WIRE_FRAME_BYTES && g32(m) < GPU_MAX_IMAGES &&
        1 <= g32(m + 4) <= GPU_MAX_W && 1 <= g32(m + 8) <= GPU_MAX_H;
    ensures \result ==> t->id == g32(m) && t->width == g32(m + 4) && t->height == g32(m + 8) &&
        t->id < GPU_MAX_IMAGES && 1 <= t->width <= GPU_MAX_W && 1 <= t->height <= GPU_MAX_H;
 */
bool gpu_image_dl_parse(const uint8_t *m, uint32_t len, TgImage *t);

#define TG_READ_BYTES 8u

/* TG_READ into *r; false unless the message is of the grammar: a request
 * and an image id. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid(r) && \separated(r, m + (0 .. len - 1));
    assigns *r;
    ensures \result <==> len == TG_READ_BYTES && g32(m + 4) < GPU_MAX_IMAGES;
    ensures \result ==> r->req == g32(m) && r->id == g32(m + 4) && r->id < GPU_MAX_IMAGES;
 */
bool gpu_read_parse(const uint8_t *m, uint32_t len, TgRead *r);

#define TG_CANVAS_BYTES 16u
#define TG_CAN_OP_BYTES 256u

/*@ predicate can_id_ok(integer v) = v == TG_CAN_NONE || v < TG_CAN_MAX_TARGETS;

    predicate can_range_ok(integer off, integer n, integer per, integer cap) = off <= cap && n * per <= cap - off;

    predicate can_op_ok{L}(uint8_t *o, integer ntab, integer nbytes) =
        g32(o) < TG_CAN_NOPS && g32(o + 4) < TG_CAN_MAX_TARGETS && can_id_ok(g32(o + 8)) &&
        can_range_ok(g32(o + 16), g32(o + 20), 4, ntab) && can_range_ok(g32(o + 24), g32(o + 28), 2, ntab) &&
        can_range_ok(g32(o + 40), g32(o + 44), 5, ntab) && can_range_ok(g32(o + 48), g32(o + 52), 1, ntab) &&
        can_range_ok(g32(o + 56), g32(o + 60), 1, nbytes) &&
        can_id_ok(g32(o + 36)) && can_id_ok(g32(o + 64)) && can_id_ok(g32(o + 68));
 */

/* TG_CANVAS's header into *cv; false unless the message is of the grammar:
 * TgCanvas, then nops ops (1 .. TG_CAN_MAX_OPS), ntab floats and nbytes
 * bytes, nothing after; every op of a kind there is, on a target there may
 * be, its clip, sources and output none or such a target, its segments
 * (four floats each), glyph groups (two), stops (five) and filter inside
 * the table, its bytes inside the bytes.  What the table's numbers say is
 * the backend's to keep in bounds (a glyph group's segments, the filter's
 * entries). */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid(cv) && \separated(cv, m + (0 .. len - 1));
    assigns *cv;
    ensures \result ==> 1 <= cv->nops <= TG_CAN_MAX_OPS && cv->ntab <= TG_CAN_MAX_TAB && cv->nbytes <= TG_CAN_MAX_BYTES &&
        len == TG_CANVAS_BYTES + cv->nops * TG_CAN_OP_BYTES + cv->ntab * 4 + cv->nbytes &&
        (\forall integer k; 0 <= k < cv->nops ==>
            can_op_ok(m + TG_CANVAS_BYTES + k * TG_CAN_OP_BYTES, cv->ntab, cv->nbytes));
 */
bool gpu_canvas_parse(const uint8_t *m, uint32_t len, TgCanvas *cv);

#define TG_FX_BYTES 16u
#define TG_FX_OP_BYTES 256u

/*@ predicate fx_in_ok{L}(integer v, integer k, GpuClientRes *ns, integer id) =
        v < 3 || (16 <= v < 16 + k) ||
        (v >= 0x80000000 && v - 0x80000000 < GPU_MAX_IMAGES && ns->image[v - 0x80000000] != 0 && v - 0x80000000 != id);

    predicate fx_op_ok{L}(uint8_t *o, integer k, GpuClientRes *ns, integer id, integer ntab) =
        g32(o) < TG_FX_NOPS && fx_in_ok(g32(o + 4), k, ns, id) && fx_in_ok(g32(o + 8), k, ns, id) &&
        g32(o + 16) <= ntab && g32(o + 20) <= ntab - g32(o + 16);
 */

/* TG_IMAGE_FX's headers into *t and *fx; false unless the message is of the
 * grammar: a made image is a render target's size at most; its source an
 * image the tab has, not the one made; every op of a kind there is, its
 * inputs the source, transparency, earlier ops' results or the tab's other
 * images, its part of the table inside it. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid_read(ns) && \valid(t) && \valid(fx);
    requires \separated(t, fx, m + (0 .. len - 1), ns);
    assigns *t, *fx;
    ensures \result ==> t->id < GPU_MAX_IMAGES && 1 <= t->width <= GPU_MAX_VEC_SIDE && 1 <= t->height <= GPU_MAX_VEC_SIDE &&
        t->width * t->height <= GPU_MAX_VEC_PX &&
        1 <= fx->nops <= TG_FX_MAX_OPS && fx->ntab <= TG_FX_MAX_TAB &&
        len == TG_IMAGE_BYTES + TG_FX_BYTES + fx->nops * TG_FX_OP_BYTES + fx->ntab * 4 &&
        fx->source < GPU_MAX_IMAGES && ns->image[fx->source] != 0 && fx->source != t->id &&
        (\forall integer k; 0 <= k < fx->nops ==>
            fx_op_ok(m + TG_IMAGE_BYTES + TG_FX_BYTES + k * TG_FX_OP_BYTES, k, ns, t->id, fx->ntab));
 */
bool gpu_fx_parse(const uint8_t *m, uint32_t len, const GpuClientRes *ns, TgImage *t, TgFx *fx);

#define TG_VEC_BYTES 16u
#define TG_VEC_OP_BYTES 128u

/*@ predicate vec_layer_ok{L}(uint8_t *l) = 1 <= g32(l) <= GPU_MAX_VEC_SIDE && 1 <= g32(l + 4) <= GPU_MAX_VEC_SIDE &&
        g32(l) * g32(l + 4) <= GPU_MAX_VEC_PX;

    predicate vec_op_ok{L}(uint8_t *o, GpuClientRes *ns, integer id, integer ntab, integer nlayers, integer nclips) =
        g32(o) < TG_VEC_NOPS && g32(o + 4) < nlayers &&
        (g32(o + 8) == TG_VEC_NO_CLIP || g32(o + 8) < nclips) &&
        g32(o + 16) <= ntab && 4 * g32(o + 20) <= ntab - g32(o + 16) &&
        (g32(o) == TG_VEC_CLIP ==> g32(o + 36) < nclips) &&
        (g32(o) == TG_VEC_FILL ==> g32(o + 24) <= TG_VEC_TEXTURE) &&
        (g32(o) == TG_VEC_FILL && (g32(o + 24) == TG_VEC_LINEAR || g32(o + 24) == TG_VEC_RADIAL) ==>
            g32(o + 28) <= ntab && 1024 <= ntab - g32(o + 28)) &&
        (g32(o) == TG_VEC_FILL && g32(o + 24) == TG_VEC_TEXTURE && g32(o + 28) >= TG_VEC_SRC_LAYER ==>
            g32(o + 28) - TG_VEC_SRC_LAYER < nlayers) &&
        (g32(o) == TG_VEC_FILL && g32(o + 24) == TG_VEC_TEXTURE && g32(o + 28) < TG_VEC_SRC_LAYER ==>
            g32(o + 28) < GPU_MAX_IMAGES && ns->image[g32(o + 28)] != 0 && g32(o + 28) != id);
 */

/* TG_IMAGE_VEC's headers into *t and *v; false unless the message is of the
 * grammar: the image a render target's size at most, layer 0 its size and
 * every layer one at most; every op of a kind there is, on a layer there is,
 * its clips ones there are, its segments and color table inside the table,
 * a texture a layer there is or an image the tab has (not the one made). */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid_read(ns) && \valid(t) && \valid(v);
    requires \separated(t, v, m + (0 .. len - 1), ns);
    assigns *t, *v;
    ensures \result ==> t->id < GPU_MAX_IMAGES && 1 <= t->width <= GPU_MAX_VEC_SIDE && 1 <= t->height <= GPU_MAX_VEC_SIDE &&
        t->width * t->height <= GPU_MAX_VEC_PX &&
        1 <= v->nops <= TG_VEC_MAX_OPS && v->ntab <= TG_VEC_MAX_TAB && 1 <= v->nlayers <= TG_VEC_MAX_LAYERS &&
        v->nclips <= TG_VEC_MAX_CLIPS &&
        len == TG_IMAGE_BYTES + TG_VEC_BYTES + v->nlayers * 8 + v->nops * TG_VEC_OP_BYTES + v->ntab * 4 &&
        g32(m + TG_IMAGE_BYTES + TG_VEC_BYTES) == t->width && g32(m + TG_IMAGE_BYTES + TG_VEC_BYTES + 4) == t->height &&
        (\forall integer k; 0 <= k < v->nlayers ==> vec_layer_ok(m + TG_IMAGE_BYTES + TG_VEC_BYTES + k * 8)) &&
        (\forall integer k; 0 <= k < v->nops ==>
            vec_op_ok(m + TG_IMAGE_BYTES + TG_VEC_BYTES + v->nlayers * 8 + k * TG_VEC_OP_BYTES, ns, t->id, v->ntab, v->nlayers, v->nclips));
 */
bool gpu_vec_parse(const uint8_t *m, uint32_t len, const GpuClientRes *ns, TgImage *t, TgVec *v);

/* What to do with an upload of a w x h resource (bpp bytes a pixel) to a
 * slot or id now holding cur, whose mark in the namespace is *mark, *bytes
 * being what the tab's resources take: GPU_UP_WRITE into cur as it is;
 * GPU_UP_NEW, for which the mark is cleared and cur's bytes given back, so
 * the shim frees cur and allocates w x h (and adds them to *bytes if it
 * can); GPU_UP_DROP, past GPU_CLIENT_BYTES, nothing changed.  keep_old: an
 * atlas's limit counts the old pixels too (as M5's shim did), an image's
 * doesn't. */
/*@ requires \valid(mark) && \valid(bytes) && \valid_read(cur) && \separated(mark, bytes, cur);
    requires 1 <= w <= GPU_IMAGE_MAX && 1 <= h <= GPU_IMAGE_MAX && (bpp == 1 || bpp == 4);
    assigns *mark, *bytes;
    ensures GPU_UP_DROP <= \result <= GPU_UP_NEW;
    ensures \result == GPU_UP_WRITE <==> cur->px != \null && cur->w == w && cur->h == h;
    ensures \result != GPU_UP_NEW ==> *mark == \old(*mark) && *bytes == \old(*bytes);
    ensures \result == GPU_UP_NEW ==> *mark == 0 && *bytes <= \old(*bytes) &&
        *bytes + w * h * bpp <= GPU_CLIENT_BYTES;
 */
int gpu_upload_plan(uint8_t *mark, uint64_t *bytes, const GpuPixels *cur, uint32_t w, uint32_t h, uint32_t bpp,
                    bool keep_old);

/* Copy an atlas band (the message m, len bytes, whose header is a) into cur,
 * and mark the slot: only if cur holds that atlas's pixels (allocated and of
 * its size).  The shim's part is that cur->px has cur->w * cur->h bytes. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid_read(a) && atlas_ok(a, len);
    requires \valid(ns) && \valid_read(cur);
    requires cur->px != \null ==> \valid(cur->px + (0 .. cur->w * cur->h - 1));
    requires \separated(ns, cur, a, m + (0 .. len - 1));
    requires cur->px != \null ==> \separated(cur->px + (0 .. cur->w * cur->h - 1), ns, cur, a, m + (0 .. len - 1));
    assigns ns->font[a->slot], cur->px[0 .. cur->w * cur->h - 1];
    ensures \result <==> cur->px != \null && cur->w == a->width && cur->h == a->height;
    ensures \result ==> ns->font[a->slot] == 1 &&
        \forall integer i; 0 <= i < a->rows * a->width ==> cur->px[a->y0 * a->width + i] == m[TG_ATLAS_BYTES + i];
    ensures !\result ==> ns->font[a->slot] == \old(ns->font[a->slot]);
 */
bool gpu_atlas_put(GpuClientRes *ns, const GpuPixels *cur, const TgAtlas *a, const uint8_t *m, uint32_t len);

/* The same for an image: all its pixels, then its id is marked. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid_read(t) && image_ok(t, len);
    requires \valid(ns) && \valid_read(cur);
    requires cur->px != \null ==> \valid(cur->px + (0 .. cur->w * cur->h * 4 - 1));
    requires \separated(ns, cur, t, m + (0 .. len - 1));
    requires cur->px != \null ==> \separated(cur->px + (0 .. cur->w * cur->h * 4 - 1), ns, cur, t, m + (0 .. len - 1));
    assigns ns->image[t->id], cur->px[0 .. cur->w * cur->h * 4 - 1];
    ensures \result <==> cur->px != \null && cur->w == t->width && cur->h == t->height;
    ensures \result ==> ns->image[t->id] == 1 &&
        \forall integer i; 0 <= i < t->width * t->height * 4 ==> cur->px[i] == m[TG_IMAGE_BYTES + i];
    ensures !\result ==> ns->image[t->id] == \old(ns->image[t->id]);
 */
bool gpu_image_put(GpuClientRes *ns, const GpuPixels *cur, const TgImage *t, const uint8_t *m, uint32_t len);

/* TG_FRAME's header, its ten numbers as they come, into *f: false if the
 * message is shorter than the header or names more records or masks than a
 * frame may have (the shim allocates for them).  The rest is gpu_decode's. */
/*@ requires \valid_read(m + (0 .. len - 1)) && \valid(f) && \separated(f, m + (0 .. len - 1));
    assigns *f;
    ensures \result <==> len >= WIRE_FRAME_BYTES && g32(m + 12) <= GPU_MAX_CMDS && g32(m + 16) <= GPU_MAX_MASKS;
    ensures \result ==> f->frame == g32(m) && f->width == g32(m + 4) && f->height == g32(m + 8) &&
        f->ncmds == g32(m + 12) && f->nmasks == g32(m + 16) && f->origin_y == g32(m + 20) &&
        f->view_h == g32(m + 24) && f->scroll_y == g32(m + 28) && f->scroll_seq == g32(m + 32) &&
        f->content_h == g32(m + 36);
 */
bool gpu_frame_header(const uint8_t *m, uint32_t len, GpuFrame *f);

/* Forget the scrolls (n of them) a frame that has seen up to seq has seen:
 * those not after seq in the UI's numbering (mod 2^32).  The count left. */
/*@ requires n <= GPU_MAX_SCROLLS && \valid(s + (0 .. n - 1));
    assigns s[0 .. n - 1];
    ensures 0 <= \result <= n;
 */
uint32_t gpu_scrolls_seen(GpuScroll *s, uint32_t n, uint32_t seq);

/* Where the viewport lies now, in the page: as the last frame (at) says,
 * moved by the n scrolls the tab hadn't seen, clamped as the tab clamps. */
/*@ requires n <= GPU_MAX_SCROLLS && \valid_read(at) && \valid_read(s + (0 .. n - 1));
    assigns \nothing;
    ensures 0 <= \result <= (at->content_h > at->view_h ? at->content_h - at->view_h : 0);
 */
int64_t gpu_view_y(const GpuFrame *at, const GpuScroll *s, uint32_t n);

/* The row of the tab's layer at the top of its viewport now: what the shim
 * presents from (src_y), in [-GPU_MAX_H, GPU_MAX_H]. */
/*@ requires n <= GPU_MAX_SCROLLS && \valid_read(at) && \valid_read(s + (0 .. n - 1));
    assigns \nothing;
    ensures -GPU_MAX_H <= \result <= GPU_MAX_H;
 */
int32_t gpu_layer_row(const GpuFrame *at, const GpuScroll *s, uint32_t n);

#endif
