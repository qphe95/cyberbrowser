/* gpu_input.c - what the GPU process takes from a tab besides the display
 * list (gpu_input.h).  No library calls, no allocation, bounded loops:
 * proved with Frama-C/WP (tools/prove.sh gpu_input).  Integers are read
 * byte by byte, little-endian, as in gpu_decode.c. */
#include "gpu_input.h"

/* (Products only grow with their factors: the band's rows lie in the atlas.) */
/*@ lemma mul_le: \forall integer a, b, c; 0 <= a <= b && 0 <= c ==> a * c <= b * c; */

/*@ requires \valid_read(p + (0 .. 3));
    assigns \nothing;
    ensures \result == g32(p);
 */
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] + (uint32_t)p[1] * 0x100u + (uint32_t)p[2] * 0x10000u + (uint32_t)p[3] * 0x1000000u;
}

bool gpu_atlas_parse(const uint8_t *m, uint32_t len, TgAtlas *a) {
    if (len < TG_ATLAS_BYTES) return false;
    uint32_t slot = rd32(m), w = rd32(m + 4), h = rd32(m + 8), y0 = rd32(m + 12), rows = rd32(m + 16);
    if (slot >= GPU_FONT_SLOTS || w == 0 || h == 0 || w > GPU_ATLAS_MAX || h > GPU_ATLAS_MAX || y0 > h ||
        rows > h - y0 || (uint64_t)len - TG_ATLAS_BYTES != (uint64_t)rows * w)
        return false;
    a->slot = slot;
    a->width = w;
    a->height = h;
    a->y0 = y0;
    a->rows = rows;
    return true;
}

bool gpu_image_parse(const uint8_t *m, uint32_t len, TgImage *t) {
    if (len < TG_IMAGE_BYTES) return false;
    uint32_t id = rd32(m), w = rd32(m + 4), h = rd32(m + 8);
    if (id >= GPU_MAX_IMAGES || w == 0 || h == 0 || w > GPU_IMAGE_MAX || h > GPU_IMAGE_MAX ||
        (uint64_t)len - TG_IMAGE_BYTES != (uint64_t)w * h * 4)
        return false;
    t->id = id;
    t->width = w;
    t->height = h;
    return true;
}

bool gpu_image_dl_parse(const uint8_t *m, uint32_t len, TgImage *t) {
    if (len < TG_IMAGE_BYTES + WIRE_FRAME_BYTES) return false;
    uint32_t id = rd32(m), w = rd32(m + 4), h = rd32(m + 8);
    if (id >= GPU_MAX_IMAGES || w == 0 || h == 0 || w > GPU_MAX_W || h > GPU_MAX_H) return false;
    t->id = id;
    t->width = w;
    t->height = h;
    return true;
}

bool gpu_read_parse(const uint8_t *m, uint32_t len, TgRead *r) {
    if (len != TG_READ_BYTES) return false;
    uint32_t req = rd32(m), id = rd32(m + 4);
    if (id >= GPU_MAX_IMAGES) return false;
    r->req = req;
    r->id = id;
    return true;
}

/*@ requires \valid_read(ns);
    assigns \nothing;
    ensures \result <==> fx_in_ok(v, k, ns, id);
 */
static bool fx_in(uint32_t v, uint32_t k, const GpuClientRes *ns, uint32_t id) {
    if (v < 3) return true;
    if (v >= 16 && v - 16 < k) return true;
    if (v >= 0x80000000u) {
        uint32_t i = v - 0x80000000u;
        return i < GPU_MAX_IMAGES && ns->image[i] != 0 && i != id;
    }
    return false;
}

/*@ assigns \nothing;
    ensures \result <==> can_id_ok(v);
 */
static bool can_id(uint32_t v) { return v == TG_CAN_NONE || v < TG_CAN_MAX_TARGETS; }

/*@ assigns \nothing;
    ensures \result <==> can_range_ok(off, n, per, cap);
 */
static bool can_range(uint32_t off, uint32_t n, uint32_t per, uint32_t cap) {
    return off <= cap && (uint64_t)n * per <= cap - off;
}

bool gpu_canvas_parse(const uint8_t *m, uint32_t len, TgCanvas *cv) {
    if (len < TG_CANVAS_BYTES) return false;
    uint32_t nops = rd32(m), ntab = rd32(m + 4), nbytes = rd32(m + 8);
    if (nops == 0 || nops > TG_CAN_MAX_OPS || ntab > TG_CAN_MAX_TAB || nbytes > TG_CAN_MAX_BYTES) return false;
    uint64_t need = (uint64_t)TG_CANVAS_BYTES + (uint64_t)nops * TG_CAN_OP_BYTES + (uint64_t)ntab * 4 + nbytes;
    if ((uint64_t)len != need) return false;
    /*@ loop invariant 0 <= k <= nops;
        loop invariant \forall integer j; 0 <= j < k ==> can_op_ok(m + TG_CANVAS_BYTES + j * TG_CAN_OP_BYTES, ntab, nbytes);
        loop assigns k;
        loop variant nops - k;
     */
    for (uint32_t k = 0; k < nops; k++) {
        const uint8_t *o = m + TG_CANVAS_BYTES + k * TG_CAN_OP_BYTES;
        if (rd32(o) >= TG_CAN_NOPS || rd32(o + 4) >= TG_CAN_MAX_TARGETS || !can_id(rd32(o + 8))) return false;
        if (!can_range(rd32(o + 16), rd32(o + 20), 4, ntab) || !can_range(rd32(o + 24), rd32(o + 28), 2, ntab) ||
            !can_range(rd32(o + 40), rd32(o + 44), 5, ntab) || !can_range(rd32(o + 48), rd32(o + 52), 1, ntab) ||
            !can_range(rd32(o + 56), rd32(o + 60), 1, nbytes))
            return false;
        if (!can_id(rd32(o + 36)) || !can_id(rd32(o + 64)) || !can_id(rd32(o + 68))) return false;
    }
    cv->nops = nops;
    cv->ntab = ntab;
    cv->nbytes = nbytes;
    cv->pad = 0;
    return true;
}

bool gpu_fx_parse(const uint8_t *m, uint32_t len, const GpuClientRes *ns, TgImage *t, TgFx *fx) {
    if (len < TG_IMAGE_BYTES + TG_FX_BYTES) return false;
    uint32_t id = rd32(m), w = rd32(m + 4), h = rd32(m + 8);
    /* (a vector image's bounds: an SVG's filtered or masked group is one, the size of the image it is drawn in) */
    if (id >= GPU_MAX_IMAGES || w == 0 || h == 0 || w > GPU_MAX_VEC_SIDE || h > GPU_MAX_VEC_SIDE ||
        (uint64_t)w * h > GPU_MAX_VEC_PX) return false;
    uint32_t src = rd32(m + TG_IMAGE_BYTES), nops = rd32(m + TG_IMAGE_BYTES + 4), ntab = rd32(m + TG_IMAGE_BYTES + 8);
    if (src >= GPU_MAX_IMAGES || ns->image[src] == 0 || src == id || nops == 0 || nops > TG_FX_MAX_OPS || ntab > TG_FX_MAX_TAB)
        return false;
    uint64_t need = (uint64_t)TG_IMAGE_BYTES + TG_FX_BYTES + (uint64_t)nops * TG_FX_OP_BYTES + (uint64_t)ntab * 4;
    if ((uint64_t)len != need) return false;
    /*@ loop invariant 0 <= k <= nops;
        loop invariant \forall integer j; 0 <= j < k ==>
            fx_op_ok(m + TG_IMAGE_BYTES + TG_FX_BYTES + j * TG_FX_OP_BYTES, j, ns, id, ntab);
        loop assigns k;
        loop variant nops - k;
     */
    for (uint32_t k = 0; k < nops; k++) {
        const uint8_t *o = m + TG_IMAGE_BYTES + TG_FX_BYTES + k * TG_FX_OP_BYTES;
        uint32_t op = rd32(o), i1 = rd32(o + 4), i2 = rd32(o + 8), toff = rd32(o + 16), tn = rd32(o + 20);
        if (op >= TG_FX_NOPS || !fx_in(i1, k, ns, id) || !fx_in(i2, k, ns, id) || toff > ntab || tn > ntab - toff) return false;
    }
    t->id = id;
    t->width = w;
    t->height = h;
    fx->source = src;
    fx->nops = nops;
    fx->ntab = ntab;
    fx->flags = rd32(m + TG_IMAGE_BYTES + 12) & (TG_FX_STRAIGHT | TG_FX_TIES_UP);
    return true;
}

bool gpu_vec_parse(const uint8_t *m, uint32_t len, const GpuClientRes *ns, TgImage *t, TgVec *v) {
    if (len < TG_IMAGE_BYTES + TG_VEC_BYTES) return false;
    uint32_t id = rd32(m), w = rd32(m + 4), h = rd32(m + 8);
    if (id >= GPU_MAX_IMAGES || w == 0 || h == 0 || w > GPU_MAX_VEC_SIDE || h > GPU_MAX_VEC_SIDE ||
        (uint64_t)w * h > GPU_MAX_VEC_PX) return false;
    const uint8_t *hd = m + TG_IMAGE_BYTES;
    uint32_t nops = rd32(hd), ntab = rd32(hd + 4), nlayers = rd32(hd + 8), nclips = rd32(hd + 12);
    if (nops == 0 || nops > TG_VEC_MAX_OPS || ntab > TG_VEC_MAX_TAB || nlayers == 0 || nlayers > TG_VEC_MAX_LAYERS ||
        nclips > TG_VEC_MAX_CLIPS)
        return false;
    uint64_t need = (uint64_t)TG_IMAGE_BYTES + TG_VEC_BYTES + (uint64_t)nlayers * 8 + (uint64_t)nops * TG_VEC_OP_BYTES +
                    (uint64_t)ntab * 4;
    if ((uint64_t)len != need) return false;
    const uint8_t *lay = hd + TG_VEC_BYTES;
    if (rd32(lay) != w || rd32(lay + 4) != h) return false;
    /*@ loop invariant 0 <= k <= nlayers;
        loop invariant \forall integer j; 0 <= j < k ==> vec_layer_ok(lay + j * 8);
        loop assigns k;
        loop variant nlayers - k;
     */
    for (uint32_t k = 0; k < nlayers; k++) {
        uint32_t lw = rd32(lay + k * 8), lh = rd32(lay + k * 8 + 4);
        if (lw == 0 || lh == 0 || lw > GPU_MAX_VEC_SIDE || lh > GPU_MAX_VEC_SIDE || (uint64_t)lw * lh > GPU_MAX_VEC_PX) return false;
    }
    const uint8_t *ops = lay + nlayers * 8;
    /*@ loop invariant 0 <= k <= nops;
        loop invariant \forall integer j; 0 <= j < k ==> vec_op_ok(ops + j * TG_VEC_OP_BYTES, ns, id, ntab, nlayers, nclips);
        loop assigns k;
        loop variant nops - k;
     */
    for (uint32_t k = 0; k < nops; k++) {
        const uint8_t *o = ops + k * TG_VEC_OP_BYTES;
        uint32_t op = rd32(o), layer = rd32(o + 4), clip = rd32(o + 8), so = rd32(o + 16), sn = rd32(o + 20);
        uint32_t paint = rd32(o + 24), src = rd32(o + 28), out = rd32(o + 36);
        if (op >= TG_VEC_NOPS || layer >= nlayers || (clip != TG_VEC_NO_CLIP && clip >= nclips) || so > ntab ||
            (uint64_t)sn * 4 > ntab - so)
            return false;
        if (op == TG_VEC_CLIP && out >= nclips) return false;
        if (op == TG_VEC_FILL) {
            if (paint > TG_VEC_TEXTURE) return false;
            if ((paint == TG_VEC_LINEAR || paint == TG_VEC_RADIAL) && (src > ntab || 1024 > ntab - src)) return false;
            if (paint == TG_VEC_TEXTURE) {
                if (src >= TG_VEC_SRC_LAYER) {
                    if (src - TG_VEC_SRC_LAYER >= nlayers) return false;
                } else if (src >= GPU_MAX_IMAGES || ns->image[src] == 0 || src == id)
                    return false;
            }
        }
    }
    t->id = id;
    t->width = w;
    t->height = h;
    v->nops = nops;
    v->ntab = ntab;
    v->nlayers = nlayers;
    v->nclips = nclips;
    return true;
}

int gpu_upload_plan(uint8_t *mark, uint64_t *bytes, const GpuPixels *cur, uint32_t w, uint32_t h, uint32_t bpp,
                    bool keep_old) {
    if (cur->px && cur->w == w && cur->h == h) return GPU_UP_WRITE;
    /*@ assert w * h <= GPU_IMAGE_MAX * h <= GPU_IMAGE_MAX * GPU_IMAGE_MAX; */
    uint64_t need = (uint64_t)w * h * bpp;
    /*@ assert need == w * h * bpp <= GPU_IMAGE_MAX * GPU_IMAGE_MAX * 4; */
    uint64_t old = cur->px ? (uint64_t)cur->w * cur->h * bpp : 0;
    uint64_t base = *bytes - (old < *bytes ? old : *bytes);
    if (need > GPU_CLIENT_BYTES || (keep_old ? *bytes : base) > GPU_CLIENT_BYTES - need) return GPU_UP_DROP;
    /* Unmarked before its pixels go: drawn from again only once put back. */
    *mark = 0;
    *bytes = base;
    return GPU_UP_NEW;
}

bool gpu_atlas_put(GpuClientRes *ns, const GpuPixels *cur, const TgAtlas *a, const uint8_t *m, uint32_t len) {
    (void)len;
    if (!cur->px || cur->w != a->width || cur->h != a->height) return false;
    uint64_t base = (uint64_t)a->y0 * a->width, n = (uint64_t)a->rows * a->width;
    /*@ assert base + n == (a->y0 + a->rows) * a->width; */
    /*@ assert (a->y0 + a->rows) * a->width <= a->height * a->width; */
    uint8_t *px = cur->px;
    /*@ loop invariant 0 <= i <= n;
        loop invariant \forall integer k; 0 <= k < i ==> px[base + k] == m[TG_ATLAS_BYTES + k];
        loop assigns i, px[base .. base + n - 1];
        loop variant n - i;
     */
    for (uint64_t i = 0; i < n; i++) px[base + i] = m[TG_ATLAS_BYTES + i];
    ns->font[a->slot] = 1;
    return true;
}

bool gpu_image_put(GpuClientRes *ns, const GpuPixels *cur, const TgImage *t, const uint8_t *m, uint32_t len) {
    (void)len;
    if (!cur->px || cur->w != t->width || cur->h != t->height) return false;
    uint64_t n = (uint64_t)t->width * t->height * 4;
    uint8_t *px = cur->px;
    /*@ loop invariant 0 <= i <= n;
        loop invariant \forall integer k; 0 <= k < i ==> px[k] == m[TG_IMAGE_BYTES + k];
        loop assigns i, px[0 .. n - 1];
        loop variant n - i;
     */
    for (uint64_t i = 0; i < n; i++) px[i] = m[TG_IMAGE_BYTES + i];
    ns->image[t->id] = 1;
    return true;
}

bool gpu_frame_header(const uint8_t *m, uint32_t len, GpuFrame *f) {
    if (len < WIRE_FRAME_BYTES) return false;
    uint32_t ncmds = rd32(m + 12), nmasks = rd32(m + 16);
    if (ncmds > GPU_MAX_CMDS || nmasks > GPU_MAX_MASKS) return false;
    f->frame = rd32(m);
    f->width = rd32(m + 4);
    f->height = rd32(m + 8);
    f->ncmds = ncmds;
    f->nmasks = nmasks;
    f->origin_y = rd32(m + 20);
    f->view_h = rd32(m + 24);
    f->scroll_y = rd32(m + 28);
    f->scroll_seq = rd32(m + 32);
    f->content_h = rd32(m + 36);
    return true;
}

uint32_t gpu_scrolls_seen(GpuScroll *s, uint32_t n, uint32_t seq) {
    uint32_t k = 0;
    /*@ loop invariant 0 <= k <= i <= n;
        loop assigns i, k, s[0 .. n - 1];
        loop variant n - i;
     */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t d = s[i].seq - seq;        /* after seq: 1 .. 2^31 - 1 ahead */
        if (d != 0 && d < 0x80000000u) s[k++] = s[i];
    }
    return k;
}

int64_t gpu_view_y(const GpuFrame *at, const GpuScroll *s, uint32_t n) {
    int64_t max = at->content_h > at->view_h ? (int64_t)at->content_h - at->view_h : 0;
    int64_t y = at->scroll_y < max ? at->scroll_y : max;
    /*@ loop invariant 0 <= i <= n;
        loop invariant 0 <= y <= max;
        loop assigns i, y;
        loop variant n - i;
     */
    for (uint32_t i = 0; i < n; i++) {
        y += s[i].dy;
        y = y < 0 ? 0 : y > max ? max : y;
    }
    return y;
}

int32_t gpu_layer_row(const GpuFrame *at, const GpuScroll *s, uint32_t n) {
    int64_t r = gpu_view_y(at, s, n) - (int64_t)at->origin_y;
    return r < -GPU_MAX_H ? -GPU_MAX_H : r > GPU_MAX_H ? GPU_MAX_H : (int32_t)r;
}
