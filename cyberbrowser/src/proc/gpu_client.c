/* gpu_client.c - a tab's side of the GPU process (gpu_client.h). */
#include "gpu_client.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bigmsg.h"
#include "proto.h"
#include "gpu_wire.h"
#include "gpu_decode.h"
#include "text_shaper.h"
#include "image_cache.h"
#include "media/media_buffer.h"

_Static_assert(sizeof(GpuFrame) == WIRE_FRAME_BYTES, "the decoder reads GpuFrame byte by byte");
_Static_assert(sizeof(WireCmd) == WIRE_CMD_BYTES, "the decoder reads WireCmd byte by byte");
_Static_assert(sizeof(WireMask) == WIRE_MASK_BYTES, "the decoder reads WireMask byte by byte");

static Chan g_ch;
static BigRx g_rx;
static bool g_attached;
static bool g_font_sent[GPU_FONT_SLOTS];
static uint64_t g_image_gen[GPU_MAX_IMAGES];        /* the generation the GPU process has */
static CRITICAL_SECTION g_img_cs;   /* (send_image's, below) */
static bool g_img_cs_on;

/* ---- sending: a thread of its own ------------------------------------------
 * What goes to the GPU process (frames, and the images and glyph bands they
 * name) is copied to a queue that a sender thread writes to the channel, in
 * order: the main thread used to wait for the GPU process to drain the ring,
 * which it does between its own frames and vsyncs (github.com: half a second
 * of a load spent so, 20 MB of images). Past GQ_MAX queued bytes, the main
 * thread waits for the sender. CYBER_GPU_SEND_SYNC=1: sent in place, as before. */
enum { GQ_MAX = 64u << 20 };
typedef struct GqItem { struct GqItem *next; uint16_t type; uint32_t len; DWORD timeout; uint8_t data[]; } GqItem;
static CRITICAL_SECTION g_gq_lock;
static CONDITION_VARIABLE g_gq_cv, g_gq_done;
static GqItem *g_gq_head, *g_gq_tail;
static size_t g_gq_bytes;
static bool g_gq_busy, g_gq_failed, g_gq_started;
static int g_gq_sync = -1;

static DWORD WINAPI gq_thread(LPVOID unused) {
    (void)unused;
    for (;;) {
        EnterCriticalSection(&g_gq_lock);
        while (!g_gq_head) SleepConditionVariableCS(&g_gq_cv, &g_gq_lock, INFINITE);
        GqItem *it = g_gq_head;
        g_gq_head = it->next;
        if (!g_gq_head) g_gq_tail = NULL;
        g_gq_busy = true;
        LeaveCriticalSection(&g_gq_lock);
        bool ok = big_send(&g_ch, it->type, it->data, it->len, NULL, 0, NULL, 0, it->timeout);
        EnterCriticalSection(&g_gq_lock);
        if (!ok) g_gq_failed = true;
        g_gq_bytes -= it->len;
        g_gq_busy = false;
        WakeAllConditionVariable(&g_gq_done);
        LeaveCriticalSection(&g_gq_lock);
        free(it);
    }
    return 0;
}

/* Everything queued written to the channel. */
static void gq_flush(void) {
    if (!g_gq_started) return;
    EnterCriticalSection(&g_gq_lock);
    while (g_gq_head || g_gq_busy) SleepConditionVariableCS(&g_gq_done, &g_gq_lock, INFINITE);
    LeaveCriticalSection(&g_gq_lock);
}

/* big_send on the GPU channel, by the sender thread: false once a send failed (the channel broke). */
static bool gsend(uint16_t type, const void *a, uint32_t alen, const void *b, uint32_t blen, const void *c, uint32_t clen, DWORD timeout) {
    if (g_gq_sync < 0) g_gq_sync = getenv("CYBER_GPU_SEND_SYNC") != NULL;
    if (g_gq_sync) return big_send(&g_ch, type, a, alen, b, blen, c, clen, timeout);
    if (!g_gq_started) {
        InitializeCriticalSection(&g_gq_lock);
        InitializeConditionVariable(&g_gq_cv);
        InitializeConditionVariable(&g_gq_done);
        HANDLE th = CreateThread(NULL, 0, gq_thread, NULL, 0, NULL);
        if (!th) { g_gq_sync = 1; return big_send(&g_ch, type, a, alen, b, blen, c, clen, timeout); }
        CloseHandle(th);
        g_gq_started = true;
    }
    uint64_t len = (uint64_t)(a ? alen : 0) + (b ? blen : 0) + (c ? clen : 0);
    if (len > BIG_MAX) return false;
    GqItem *it = (GqItem *)malloc(sizeof(GqItem) + (size_t)len);
    if (!it) { gq_flush(); return big_send(&g_ch, type, a, alen, b, blen, c, clen, timeout); }
    it->next = NULL;
    it->type = type;
    it->len = (uint32_t)len;
    it->timeout = timeout;
    size_t o = 0;
    if (a && alen) { memcpy(it->data + o, a, alen); o += alen; }
    if (b && blen) { memcpy(it->data + o, b, blen); o += blen; }
    if (c && clen) { memcpy(it->data + o, c, clen); o += clen; }
    EnterCriticalSection(&g_gq_lock);
    while (g_gq_bytes > GQ_MAX && (g_gq_head || g_gq_busy)) SleepConditionVariableCS(&g_gq_done, &g_gq_lock, INFINITE);
    bool failed = g_gq_failed;
    if (g_gq_tail) g_gq_tail->next = it; else g_gq_head = it;
    g_gq_tail = it;
    g_gq_bytes += it->len;
    WakeConditionVariable(&g_gq_cv);
    LeaveCriticalSection(&g_gq_lock);
    return !failed;
}

/* ---- the transfer arena (SANDBOX_DESIGN.md 4.2, 5.2) ------------------------
 * Bytes handed to the GPU process by offset, as OpenHarmony hands a parcel's
 * bulk over in Ashmem: g_arena_pos counts bytes allocated, the GPU process's
 * mark (chan_arena_done) how far it has taken them, in order; what lies
 * between is in use. Nothing waits: no room, and the ring carries it. When
 * all is taken it starts over at offset 0, so only the biggest burst's pages
 * are ever touched. CYBER_GPU_ARENA=0: never. */
static uint64_t g_arena_pos;
/* (where the last start from the beginning put it: everything before it taken then, so none of it in use,
 * though the GPU process's mark isn't past it yet. Counted in use, the lap's unused end let a second frame in
 * only after the first was taken: a video's frames dropped one in three on github.com) */
static uint64_t g_arena_floor;

/* (room for bytes in the arena, written by the caller: NULL when there is none) */
static uint8_t *arena_take(uint64_t bytes, uint32_t *at, uint64_t *end);
static bool arena_put(const uint8_t *px, uint64_t bytes, uint32_t *at, uint64_t *end) {
    uint8_t *d = arena_take(bytes, at, end);
    if (!d) return false;
    memcpy(d, px, (size_t)bytes);
    return true;
}
static uint8_t *arena_take(uint64_t bytes, uint32_t *at, uint64_t *end) {
    static int off_env = -1;
    if (off_env < 0) off_env = getenv("CYBER_GPU_ARENA") && getenv("CYBER_GPU_ARENA")[0] == '0';
    uint32_t asz = 0;
    uint8_t *ar = off_env || !g_attached ? NULL : chan_arena(&g_ch, &asz);
    if (ar && asz >= 2 * TG_PROPS_BYTES) asz -= TG_PROPS_BYTES;   /* (its end: the slots' table, proto.h) */
    else ar = NULL;
    if (!ar || !bytes || bytes > asz) return NULL;
    uint64_t done = chan_arena_done(&g_ch);
    if (done > g_arena_pos) done = g_arena_pos;   /* (the peer's mark: a hint, never past what was given) */
    if (done < g_arena_floor) done = g_arena_floor;
    uint64_t start = g_arena_pos;
    if (done == g_arena_pos) {
        if (start % asz) start += asz - start % asz;   /* (all taken: from the start again) */
        g_arena_floor = start;
    } else {
        if (start % asz + bytes > asz) start += asz - start % asz;   /* (not across the end) */
        if (start + bytes - done > asz) return NULL;
    }
    g_arena_pos = start + bytes;
    *at = (uint32_t)(start % asz);
    *end = g_arena_pos;
    return ar + *at;
}

bool gpu_client_attach(HANDLE section, HANDLE ev0, HANDLE ev1) {
    gq_flush();
    if (g_attached) chan_close(&g_ch);
    g_gq_failed = false;
    big_free(&g_rx);
    memset(&g_rx, 0, sizeof(g_rx));
    g_attached = chan_attach(&g_ch, section, ev0, ev1, 0);
    g_arena_pos = 0;   /* (a new channel's arena, its mark at 0) */
    g_arena_floor = 0;
    if (!g_img_cs_on) { InitializeCriticalSection(&g_img_cs); g_img_cs_on = true; }
    gpu_client_reset();
    return g_attached;
}

void gpu_client_reset(void) {
    memset(g_font_sent, 0, sizeof(g_font_sent));
    memset(g_image_gen, 0, sizeof(g_image_gen));
}

HANDLE gpu_client_event(void) { return chan_event(&g_ch); }
static int g_ndone;   /* (frames drawn while a read waited: gpu_client_poll gives them first) */
bool gpu_client_arm(void) { return g_ndone == 0 && chan_arm(&g_ch); }
void gpu_client_disarm(void) { chan_disarm(&g_ch); }

/* ---- encoding ------------------------------------------------------------------ */

static int32_t fx(float v) {
    double d = (double)v * WIRE_UNIT;
    if (!(d == d)) return 0;                        /* NaN */
    if (d > 2147483520.0) return 2147483520;
    if (d < -2147483520.0) return -2147483520;
    return (int32_t)llround(d);
}

static uint16_t unit16(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 65535;
    return (uint16_t)lroundf(v * 65535.0f);
}

static uint32_t uv(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return WIRE_UV_ONE;
    return (uint32_t)llround((double)v * WIRE_UV_ONE);
}

uint32_t gpu_encode_frame(const DisplayList *dl, const GpuFrame *hdr, uint8_t **out) {
    /* (a WIRE_SLOT record where the slot changes, proto.h TG_SLOTS) */
    int nslot = 0;
    {
        unsigned char was = 0;
        for (int i = 0; i < dl->count; i++) if (dl->cmds[i].slot != was) { was = dl->cmds[i].slot; nslot++; }
    }
    size_t bytes = WIRE_FRAME_BYTES + (size_t)(dl->count + nslot) * WIRE_CMD_BYTES + (size_t)dl->mask_count * WIRE_MASK_BYTES;
    if (bytes > BIG_MAX) return 0;
    uint8_t *buf = (uint8_t *)malloc(bytes);
    if (!buf) return 0;
    GpuFrame f = *hdr;
    f.ncmds = (uint32_t)(dl->count + nslot);
    f.nmasks = (uint32_t)dl->mask_count;
    memcpy(buf, &f, sizeof(f));
    WireCmd *wc = (WireCmd *)(buf + WIRE_FRAME_BYTES);
    unsigned char slot_ = 0;
    int o_ = 0;
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        WireCmd w;
        memset(&w, 0, sizeof(w));
        if (c->slot != slot_) {
            slot_ = c->slot;
            w.type = WIRE_SLOT;
            w.ref = slot_;
            memcpy(&wc[o_++], &w, sizeof(w));
            memset(&w, 0, sizeof(w));
        }
        w.type = (uint32_t)c->type;
        w.x = fx(c->x);
        w.y = fx(c->y);
        w.w = fx(c->w);
        w.h = fx(c->h);
        w.r = unit16(c->r);
        w.g = unit16(c->g);
        w.b = unit16(c->b);
        w.a = unit16(c->a);
        switch (c->type) {
        case DL_BORDER:
            w.thickness = fx(c->u.border.thickness);
            break;
        case DL_GLYPH:
            w.ref = c->u.glyph.font_slot | (uint32_t)c->u.glyph.rot << 8;   /* (turned: above the slot) */
            w.u0 = uv(c->u.glyph.u0);
            w.v0 = uv(c->u.glyph.v0);
            w.u1 = uv(c->u.glyph.u1);
            w.v1 = uv(c->u.glyph.v1);
            break;
        case DL_IMAGE:
            w.ref = (uint32_t)c->u.image.image_handle;
            w.u0 = uv(c->u.image.u0);
            w.v0 = uv(c->u.image.v0);
            w.u1 = uv(c->u.image.u1);
            w.v1 = uv(c->u.image.v1);
            break;
        case DL_MASK_BEGIN:
        case DL_SHADOW:
            w.ref = (uint32_t)c->u.mask_index;
            break;
        case DL_XFORM:
            w.x = fx(c->u.xf[4]);
            w.y = fx(c->u.xf[5]);
            w.w = w.h = 0;
            w.u0 = uv((c->u.xf[0] + 128.0f) / 256.0f);
            w.v0 = uv((c->u.xf[1] + 128.0f) / 256.0f);
            w.u1 = uv((c->u.xf[2] + 128.0f) / 256.0f);
            w.v1 = uv((c->u.xf[3] + 128.0f) / 256.0f);
            break;
        default:
            break;
        }
        memcpy(&wc[o_++], &w, sizeof(w));
    }
    WireMask *wm = (WireMask *)(buf + WIRE_FRAME_BYTES + (size_t)(dl->count + nslot) * WIRE_CMD_BYTES);
    for (int i = 0; i < dl->mask_count; i++) {
        const DisplayMask *m = &dl->masks[i];
        WireMask w;
        memset(&w, 0, sizeof(w));
        w.kind = (uint32_t)m->kind;
        w.image = (uint32_t)m->image_handle;
        w.x = fx(m->x);
        w.y = fx(m->y);
        w.w = fx(m->w);
        w.h = fx(m->h);
        w.ix = fx(m->ix);
        w.iy = fx(m->iy);
        w.iw = fx(m->iw);
        w.ih = fx(m->ih);
        w.repeat = (uint32_t)(m->repeat & 3);
        w.angle = fx(m->angle_deg);
        w.nstops = (uint32_t)(m->nstops < 0 ? 0 : m->nstops);
        for (int k = 0; k < WIRE_MASK_STOPS && k < DL_MASK_STOPS; k++) {
            w.stop_pos[k] = unit16(m->stop_pos[k]);
            w.stop_alpha[k] = unit16(m->stop_alpha[k]);
        }
        for (int k = 0; k < 4; k++) {
            w.rx[k] = fx(m->rx[k]);
            w.ry[k] = fx(m->ry[k]);
            w.border[k] = fx(m->border[k]);
            w.ex_rx[k] = fx(m->ex_rx[k]);
            w.ex_ry[k] = fx(m->ex_ry[k]);
        }
        w.blur = fx(m->blur);
        memcpy(&wm[i], &w, sizeof(w));
    }
    *out = buf;
    return (uint32_t)bytes;
}

/* ---- resources ------------------------------------------------------------------ */

/* Rows [y0, y1) of glyph atlas page `page`, sent as the font slot of that
 * number (FONT_PIPELINE_DESIGN.md step 1: pages travel as slots). */
static bool send_atlas(int page, int y0, int y1) {
    GlyphAtlas *atlas = text_shaper_glyph_atlas();
    const uint8_t *px = glyph_atlas_page_pixels(atlas, page);
    int w = glyph_atlas_page_size(atlas), h = w;
    if (!px || w <= 0 || h <= 0) return true;
    if (y1 > h) y1 = h;
    if (y0 < 0) y0 = 0;
    if (y1 <= y0) y1 = y0 + 1 <= h ? y0 + 1 : h;   /* at least a row, so the slot exists there */
    TgAtlas a = { (uint32_t)page, (uint32_t)w, (uint32_t)h, (uint32_t)y0, (uint32_t)(y1 - y0) };
    return gsend(TG_ATLAS, &a, sizeof(a), px + (size_t)y0 * w, (uint32_t)((size_t)(y1 - y0) * w), NULL, 0,
                    5000);
}

static bool send_page(int page) {
    if (page < 0 || page >= GPU_FONT_SLOTS) return true;
    GlyphAtlas *atlas = text_shaper_glyph_atlas();
    if (!glyph_atlas_page_pixels(atlas, page)) return true;
    int x0, y0, x1, y1;
    if (!g_font_sent[page]) {
        /* Everything drawn so far; what is drawn after goes as dirty rows. */
        glyph_atlas_take_dirty(atlas, page, &x0, &y0, &x1, &y1);
        g_font_sent[page] = true;
        return send_atlas(page, 0, glyph_atlas_page_used_rows(atlas, page));
    }
    if (glyph_atlas_take_dirty(atlas, page, &x0, &y0, &x1, &y1)) return send_atlas(page, y0, y1);
    return true;
}

static bool send_resources(const DisplayList *dl, int depth);

/* (images sent, g_image_gen and the arena: the main thread's frames and the
 * video thread's frames both, one at a time; recursive, as send_image is) */
static bool send_image_in(int handle, int depth);
static bool send_image(int handle, int depth) {
    if (!g_img_cs_on) return send_image_in(handle, depth);
    EnterCriticalSection(&g_img_cs);
    bool r = send_image_in(handle, depth);
    LeaveCriticalSection(&g_img_cs);
    return r;
}

/* The video thread's (media_source_api.c g_video_sink): a playing video's
 * frame, into the cache under its key and to the GPU process, which draws
 * where the last list shows it again. */
/* The slots' table (proto.h TG_SLOTS), in the draw channel's arena; NULL none. */
TgProps *gpu_client_props(void) {
    uint32_t asz = 0;
    uint8_t *ar = g_attached ? chan_arena(&g_ch, &asz) : NULL;
    if (!ar || asz < 2 * TG_PROPS_BYTES) return NULL;
    return (TgProps *)(ar + asz - TG_PROPS_BYTES);
}
bool gpu_client_send_slots(const TgSlotsOn *s) {
    return g_attached && gsend(TG_SLOTS, s, sizeof(*s), NULL, 0, NULL, 0, 1000);
}

bool gpu_client_video_frame(ImageCache *cache, const char *key, int w, int h, const uint8_t *px) {
    if (!g_attached || !g_img_cs_on || !cache) return false;
    EnterCriticalSection(&g_img_cs);
    /* (the pixels straight from the decoder's slot to the arena: the cache keeps the size and a new
     * generation only, nothing here reads a playing video's frame from it. CYBER_VIDEO_CACHE_COPY=1:
     * a copy in the cache too, as before) */
    static int copy_ = -1;
    if (copy_ < 0) { const char *e = getenv("CYBER_VIDEO_CACHE_COPY"); copy_ = e && e[0] == '1'; }
    int handle = copy_ ? image_cache_put_rgba(cache, key, w, h, px) : image_cache_put_gpu(cache, key, w, h);
    bool ok = handle >= 0 && handle < GPU_MAX_IMAGES;
    if (ok) {
        uint64_t gen = image_cache_generation(cache, handle);
        uint64_t bytes = (uint64_t)w * h * 4;
        TgImageShm sh = { (uint32_t)handle, (uint32_t)w, (uint32_t)h, 0, 0, TG_SHM_OPAQUE, 0 };
        TgImage t = { (uint32_t)handle, (uint32_t)w, (uint32_t)h };
        /* (no room in the arena, the GPU process still taking the frames before: this one dropped, as a
         * BufferQueue drops when its consumer holds every buffer; the next, newer, comes in a few ms. Through
         * the ring it took 17 ms of the GPU process's thread, which fell further behind) */
        (void)t;
        if (!arena_put(px, bytes, &sh.at, &sh.end)) {
            g_image_gen[handle] = gen;   /* (nor the page's frames' to send the slow way) */
            LeaveCriticalSection(&g_img_cs);
            return false;
        }
        ok = gsend(TG_IMAGE_SHM, &sh, sizeof(sh), NULL, 0, NULL, 0, 5000);
        if (ok) {
            g_image_gen[handle] = gen;
            TgRedraw r = { (uint32_t)handle };
            ok = gsend(TG_REDRAW_IMAGE, &r, sizeof(r), NULL, 0, NULL, 0, 1000);
        }
    }
    LeaveCriticalSection(&g_img_cs);
    return ok;
}

bool gpu_client_video_frame_yuv(ImageCache *cache, const char *key, const MediaYuv *y) {
    if (!g_attached || !g_img_cs_on || !cache || !y || y->w <= 0 || y->h <= 0) return false;
    uint32_t w = (uint32_t)y->w, h = (uint32_t)y->h, cw = (w + 1) / 2, ch = (h + 1) / 2;
    /* (each plane from a 16-byte boundary) */
    uint64_t o1 = ((uint64_t)w * h + 15) & ~(uint64_t)15, o2 = (o1 + (uint64_t)cw * ch + 15) & ~(uint64_t)15;
    uint64_t bytes = o2 + (uint64_t)cw * ch;
    EnterCriticalSection(&g_img_cs);
    int handle = image_cache_put_gpu(cache, key, (int)w, (int)h);
    bool ok = handle >= 0 && handle < GPU_MAX_IMAGES;
    if (ok) {
        uint64_t gen = image_cache_generation(cache, handle);
        TgImageYuv m;
        memset(&m, 0, sizeof(m));
        m.id = (uint32_t)handle;
        m.width = w;
        m.height = h;
        m.off[0] = 0;
        m.off[1] = (uint32_t)o1;
        m.off[2] = (uint32_t)o2;
        memcpy(m.m, y->m, sizeof(m.m));
        uint8_t *d = arena_take(bytes, &m.at, &m.end);
        if (!d) {
            g_image_gen[handle] = gen;   /* (dropped, as gpu_client_video_frame's) */
            LeaveCriticalSection(&g_img_cs);
            return false;
        }
        /* (the planes' rows, the decoder's strides to packed: the one copy of the frame here) */
        uint32_t pw[3] = { w, cw, cw }, ph[3] = { h, ch, ch };
        for (int p = 0; p < 3; p++) {
            uint8_t *o = d + m.off[p];
            const uint8_t *s = y->plane[p];
            if (y->stride[p] == (int)pw[p]) memcpy(o, s, (size_t)pw[p] * ph[p]);
            else for (uint32_t r = 0; r < ph[p]; r++) memcpy(o + (size_t)r * pw[p], s + (ptrdiff_t)r * y->stride[p], pw[p]);
        }
        ok = gsend(TG_IMAGE_YUV, &m, sizeof(m), NULL, 0, NULL, 0, 5000);
        if (ok) {
            g_image_gen[handle] = gen;
            TgRedraw r = { (uint32_t)handle };
            ok = gsend(TG_REDRAW_IMAGE, &r, sizeof(r), NULL, 0, NULL, 0, 1000);
        }
    }
    LeaveCriticalSection(&g_img_cs);
    return ok;
}

static bool send_image_in(int handle, int depth) {
    if (handle < 0 || handle >= GPU_MAX_IMAGES) return true;
    ImageCache *cache = display_list_get_image_cache();
    uint64_t gen = cache ? image_cache_generation(cache, handle) : 0;
    if (!gen || gen == g_image_gen[handle]) return true;
    /* (one the GPU draws: what its list names first, then the list as
     * TG_IMAGE_DL; its generation taken first, so a list naming itself
     * goes once, and the GPU process draws nothing of it from itself) */
    const DisplayList *sub = NULL;
    int dw = 0, dh = 0;
    if (image_cache_get_dl(cache, handle, &dw, &dh, &sub)) {
        g_image_gen[handle] = gen;
        if (depth > 8 || dw > GPU_MAX_W || dh > GPU_MAX_H) return true;
        if (!send_resources(sub, depth + 1)) return false;
        GpuFrame hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.width = (uint32_t)dw;
        hdr.height = (uint32_t)dh;
        hdr.view_h = (uint32_t)dh;
        hdr.content_h = (uint32_t)dh;
        uint8_t *msg = NULL;
        uint32_t n = gpu_encode_frame(sub, &hdr, &msg);
        if (!n) { g_image_gen[handle] = 0; return false; }
        TgImage t = { (uint32_t)handle, (uint32_t)dw, (uint32_t)dh };
        bool ok = gsend(TG_IMAGE_DL, &t, sizeof(t), msg, n, NULL, 0, 5000);
        free(msg);
        if (!ok) { g_image_gen[handle] = 0; return false; }
        text_shaper_frame_sent(sub);
        return true;
    }
    /* (one the GPU makes through a filter: its source and the images its
     * ops name first, then the ops as TG_IMAGE_FX) */
    const uint8_t *fx = NULL;
    size_t fxn = 0;
    int fxt = 0;
    if (image_cache_get_fx(cache, handle, &dw, &dh, &fx, &fxn, &fxt) && fxt == TG_IMAGE_VEC) {
        /* (one the GPU draws from vector paths: the images it draws from first) */
        g_image_gen[handle] = gen;
        TgVec v;
        if (depth > 8 || dw > GPU_MAX_W || dh > GPU_MAX_H || fxn < sizeof(v)) return true;
        memcpy(&v, fx, sizeof(v));
        size_t opo = sizeof(v) + (size_t)v.nlayers * 8;
        if (v.nops == 0 || v.nops > TG_VEC_MAX_OPS || v.nlayers == 0 || v.nlayers > TG_VEC_MAX_LAYERS ||
            fxn != opo + (size_t)v.nops * sizeof(TgVecOp) + (size_t)v.ntab * sizeof(float))
            return true;
        for (uint32_t k = 0; k < v.nops; k++) {
            TgVecOp o;
            memcpy(&o, fx + opo + (size_t)k * sizeof(TgVecOp), sizeof(o));
            if (o.op == TG_VEC_FILL && o.paint == TG_VEC_TEXTURE && o.src < TG_VEC_SRC_LAYER && (int)o.src != handle &&
                !send_image((int)o.src, depth + 1))
                return false;
        }
        TgImage t = { (uint32_t)handle, (uint32_t)dw, (uint32_t)dh };
        if (!gsend(TG_IMAGE_VEC, &t, sizeof(t), fx, (uint32_t)fxn, NULL, 0, 5000)) { g_image_gen[handle] = 0; return false; }
        return true;
    }
    if (fx && fxt == TG_IMAGE_FX) {
        g_image_gen[handle] = gen;
        TgFx f;
        if (depth > 8 || dw > GPU_MAX_W || dh > GPU_MAX_H || fxn < sizeof(f)) return true;
        memcpy(&f, fx, sizeof(f));
        if (f.nops == 0 || f.nops > TG_FX_MAX_OPS || fxn != sizeof(f) + (size_t)f.nops * sizeof(TgFxOp) + (size_t)f.ntab * sizeof(float)) return true;
        if ((int)f.source == handle || !send_image((int)f.source, depth + 1)) return (int)f.source == handle;
        for (uint32_t k = 0; k < f.nops; k++) {
            TgFxOp o;
            memcpy(&o, fx + sizeof(f) + (size_t)k * sizeof(TgFxOp), sizeof(o));
            uint32_t ins[2] = { o.in1, o.in2 };
            for (int q = 0; q < 2; q++)
                if (ins[q] >= TG_FX_IN_IMAGE && (int)(ins[q] - TG_FX_IN_IMAGE) != handle && !send_image((int)(ins[q] - TG_FX_IN_IMAGE), depth + 1)) return false;
        }
        TgImage t = { (uint32_t)handle, (uint32_t)dw, (uint32_t)dh };
        if (!gsend(TG_IMAGE_FX, &t, sizeof(t), fx, (uint32_t)fxn, NULL, 0, 5000)) { g_image_gen[handle] = 0; return false; }
        return true;
    }
    int w = 0, h = 0, ch = 0;
    uint8_t *px = NULL;
    if (!image_cache_get(cache, handle, &w, &h, &ch, &px) || !px || ch != 4 || w <= 0 || h <= 0) return true;
    uint64_t bytes = (uint64_t)w * h * 4;
    if (bytes + sizeof(TgImage) > BIG_MAX) return true;
    TgImage t = { (uint32_t)handle, (uint32_t)w, (uint32_t)h };
    /* (in the channel's transfer arena when there is room: a short message
     * names them, and the GPU process uploads from there; else through the ring) */
    {
        TgImageShm s = { (uint32_t)handle, (uint32_t)w, (uint32_t)h, 0, 0, image_cache_opaque(cache, handle) ? TG_SHM_OPAQUE : 0u, 0 };
        if (arena_put(px, bytes, &s.at, &s.end)) {
            if (!gsend(TG_IMAGE_SHM, &s, sizeof(s), NULL, 0, NULL, 0, 5000)) return false;
            g_image_gen[handle] = gen;
            return true;
        }
        /* (a video's next frame, the GPU process having one of it already: dropped, as the video thread's
         * are; through the ring 17 ms of its thread) */
        if ((s.flags & TG_SHM_OPAQUE) && g_image_gen[handle]) { g_image_gen[handle] = gen; return true; }
    }
    if (!gsend(TG_IMAGE, &t, sizeof(t), px, (uint32_t)bytes, NULL, 0, 5000)) return false;
    g_image_gen[handle] = gen;
    return true;
}

/* The glyph atlas bands and images dl names that the GPU process doesn't
 * have yet (an image the GPU draws: its own, first). */
static bool send_resources(const DisplayList *dl, int depth) {
    bool slot_used[GPU_FONT_SLOTS];
    memset(slot_used, 0, sizeof(slot_used));
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        if (c->type == DL_GLYPH && c->u.glyph.font_slot < GPU_FONT_SLOTS && !slot_used[c->u.glyph.font_slot]) {
            slot_used[c->u.glyph.font_slot] = true;
            if (!send_page(c->u.glyph.font_slot)) return false;
        } else if (c->type == DL_IMAGE) {
            if (!send_image(c->u.image.image_handle, depth)) return false;
        }
    }
    for (int i = 0; i < dl->mask_count; i++)
        if ((dl->masks[i].kind == 1 || dl->masks[i].kind == 13) && !send_image(dl->masks[i].image_handle, depth)) return false;   /* (13: a layer of a layered mask) */
    return true;
}

static bool send_list(const DisplayList *dl, const GpuFrame *hdr, uint32_t type) {
    if (!g_attached) return false;
    if (!send_resources(dl, 0)) return false;
    uint8_t *msg = NULL;
    uint32_t n = gpu_encode_frame(dl, hdr, &msg);
    if (!n) return false;
    bool ok = gsend(type, msg, n, NULL, 0, NULL, 0, 5000);
    free(msg);
    if (ok) text_shaper_frame_sent(dl);
    return ok;
}

bool gpu_client_send(const DisplayList *dl, const GpuFrame *hdr) { return send_list(dl, hdr, TG_FRAME); }
bool gpu_client_send_layer(const DisplayList *dl, const GpuFrame *hdr) { return send_list(dl, hdr, TG_LAYER); }
bool gpu_client_send_anim(const TgAnim *a, const float (*samples)[7], const DisplayList *dl, const GpuFrame *hdr) {
    if (!g_attached) return false;
    if (!gsend(TG_ANIM, a, sizeof(*a), samples, a->n * 7 * sizeof(float), NULL, 0, 1000)) return false;
    return send_list(dl, hdr, TG_ANIM_LIST);
}
bool gpu_client_send_keep(const TgKeep *k) {
    if (!g_attached) return false;
    return gsend(TG_KEEP, k, sizeof(*k), NULL, 0, NULL, 0, 1000);
}
bool gpu_client_send_damage(const TgDamage *d) {
    if (!g_attached) return false;
    return gsend(TG_DAMAGE, d, sizeof(*d), NULL, 0, NULL, 0, 1000);
}

/* What canvases drew (TG_CANVAS, browser/canvas2d.c's recording): the
 * images it draws from first. */
bool gpu_client_send_canvas(const uint8_t *msg, size_t n) {
    if (!g_attached || n < sizeof(TgCanvas) || n > BIG_MAX) return false;
    TgCanvas h;
    memcpy(&h, msg, sizeof(h));
    if ((uint64_t)h.nops * sizeof(TgCanOp) > n - sizeof(h)) return false;
    for (uint32_t k = 0; k < h.nops; k++) {
        TgCanOp o;
        memcpy(&o, msg + sizeof(h) + (size_t)k * sizeof(TgCanOp), sizeof(o));
        if (((o.op == TG_CAN_FILL && o.paint == 4) || o.op == TG_CAN_COPY) && o.src < GPU_MAX_IMAGES && !send_image((int)o.src, 0))
            return false;
    }
    return gsend(TG_CANVAS, msg, (uint32_t)n, NULL, 0, NULL, 0, 5000);
}

/* (frames drawn while a read waited for its pixels: gpu_client_poll's next) */
static uint32_t g_done[64];

bool gpu_client_read_image(int handle, int *w, int *h, uint8_t **rgba, int timeout_ms) {
    *rgba = NULL;
    *w = *h = 0;
    if (!g_attached || handle < 0 || handle >= GPU_MAX_IMAGES) return false;
    if (!send_image(handle, 0)) return false;
    static uint32_t next_req;
    TgRead q = { ++next_req, (uint32_t)handle };
    if (!gsend(TG_READ, &q, sizeof(q), NULL, 0, NULL, 0, 1000)) return false;
    gq_flush();   /* (its reply comes after all that went before it) */
    ULONGLONG until = GetTickCount64() + (ULONGLONG)timeout_ms;
    for (;;) {
        int r;
        while ((r = big_recv(&g_ch, &g_rx)) > 0) {
            if (g_rx.type == GT_FRAME_DONE && g_rx.total == sizeof(GtFrameDone)) {
                GtFrameDone d;
                memcpy(&d, g_rx.buf, sizeof(d));
                if (g_ndone < (int)(sizeof g_done / sizeof g_done[0])) g_done[g_ndone++] = d.frame;
                else g_done[g_ndone - 1] = d.frame;
            } else if (g_rx.type == GT_PIXELS && g_rx.total >= sizeof(GtPixels)) {
                GtPixels g;
                memcpy(&g, g_rx.buf, sizeof(g));
                if (g.req != q.req) continue;
                uint64_t n = (uint64_t)g.width * g.height * 4;
                if (!g.width || !g.height || g_rx.total != sizeof(g) + n) return false;
                *rgba = (uint8_t *)malloc((size_t)n);
                if (!*rgba) return false;
                memcpy(*rgba, g_rx.buf + sizeof(g), (size_t)n);
                *w = (int)g.width;
                *h = (int)g.height;
                return true;
            }
        }
        if (r < 0) return false;
        ULONGLONG now = GetTickCount64();
        if (now >= until) return false;
        if (gpu_client_arm()) {
            WaitForSingleObject(gpu_client_event(), (DWORD)(until - now));
            gpu_client_disarm();
        }
    }
}

int gpu_client_poll(uint32_t *frame) {
    if (!g_attached) return -1;
    if (g_ndone > 0) {
        *frame = g_done[0];
        memmove(g_done, g_done + 1, (size_t)(g_ndone - 1) * sizeof(g_done[0]));
        g_ndone--;
        return 1;
    }
    int r;
    while ((r = big_recv(&g_ch, &g_rx)) > 0) {
        if (g_rx.type == GT_FRAME_DONE && g_rx.total == sizeof(GtFrameDone)) {
            GtFrameDone d;
            memcpy(&d, g_rx.buf, sizeof(d));
            *frame = d.frame;
            return 1;
        }
    }
    return r < 0 ? -1 : 0;
}
