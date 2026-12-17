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
static void fp_attach(void);
static void fhold_settle(bool all);
static void *fp_alloc(size_t n);
static void fp_free(void *ptr, size_t n);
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
    {
        /* (frames the old GPU process held given back; the pool ours from this channel) */
        extern void *(*g_media_frame_alloc)(size_t);
        extern void (*g_media_frame_free)(void *, size_t);
        EnterCriticalSection(&g_img_cs);
        fhold_settle(true);
        fp_attach();
        LeaveCriticalSection(&g_img_cs);
        g_media_frame_alloc = fp_alloc;
        g_media_frame_free = fp_free;
    }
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
/* The ring the tab's sound goes to the GPU process in (media/audio_out.h); NULL none. */
AudioRing *gpu_client_audio_ring(void) {
    TgProps *p = gpu_client_props();
    return p ? &p->audio : NULL;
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

/* A canvas's presented frame (handle, w x h, the size it had) straight to the GPU process, drawn where the last
 * list shows it (TG_REDRAW_IMAGE), no page frame built for it.  False where the GPU process hasn't the image
 * yet or the arena has no room: the page's next frame sends it then. */
bool gpu_client_canvas_frame(ImageCache *cache, int handle, int w, int h, const uint8_t *px) {
    if (!g_attached || !g_img_cs_on || !cache || handle < 0 || handle >= GPU_MAX_IMAGES || w <= 0 || h <= 0) return false;
    EnterCriticalSection(&g_img_cs);
    bool ok = g_image_gen[handle] != 0;
    if (ok) {
        uint64_t gen = image_cache_generation(cache, handle);
        TgImageShm sh = { (uint32_t)handle, (uint32_t)w, (uint32_t)h, 0, 0,
                          TG_SHM_REDRAWN | (image_cache_opaque(cache, handle) ? TG_SHM_OPAQUE : 0u), 0 };
        ok = arena_put(px, (uint64_t)w * h * 4, &sh.at, &sh.end) && gsend(TG_IMAGE_SHM, &sh, sizeof(sh), NULL, 0, NULL, 0, 5000);
        if (ok) {
            g_image_gen[handle] = gen;
            TgRedraw r = { (uint32_t)handle };
            ok = gsend(TG_REDRAW_IMAGE, &r, sizeof(r), NULL, 0, NULL, 0, 1000);
        }
    }
    LeaveCriticalSection(&g_img_cs);
    return ok;
}

/* ---- the frame pool (chan_create_pool): video frames decoded into memory the GPU process reads ----
 * A view of the channel's pool of our own, so a GPU process gone (its channel closed, another attached) leaves the
 * decoder's frames there valid: that view retired, unmapped when its last frame is freed.  Pages of 64 KB, a bit
 * each; committed 16 MB at a time, from the start, as frames need them. */
enum { FP_PAGE = 65536, FP_CHUNK = 16 << 20, FP_WORDS = (int)(CHAN_POOL_MAX / FP_PAGE / 64) };
typedef struct FPool {
    uint8_t *base;
    uint32_t bytes, committed;
    uint32_t live;                  /* (frames in it) */
    bool retired;
    uint64_t bits[FP_WORDS];
} FPool;
static FPool *g_fp, *g_fp_old[8];
static SRWLOCK g_fp_lock = SRWLOCK_INIT;
/* (frames sent from it, held until the GPU process's arena mark passes end: it reads them after the message) */
typedef struct FHold { void *ref; void (*release)(void *); uint64_t end; } FHold;
enum { FP_HOLD = 32 };
static FHold g_fhold[FP_HOLD];
static int g_nfhold;

static bool fp_bit(const FPool *p, uint32_t i) { return (p->bits[i >> 6] >> (i & 63)) & 1; }

static void *fp_alloc(size_t n) {
    if (!n || n > (size_t)CHAN_POOL_MAX) return NULL;
    uint32_t pages = (uint32_t)((n + FP_PAGE - 1) / FP_PAGE);
    void *r = NULL;
    AcquireSRWLockExclusive(&g_fp_lock);
    FPool *p = g_fp;
    for (int tries = 0; p && !r && tries < 2; tries++) {
        uint32_t have = p->committed / FP_PAGE, run = 0;
        for (uint32_t i = 0; i < have && !r; i++) {
            run = fp_bit(p, i) ? 0 : run + 1;
            if (run == pages) {
                uint32_t s = i + 1 - pages;
                for (uint32_t k = s; k <= i; k++) p->bits[k >> 6] |= 1ull << (k & 63);
                p->live++;
                r = p->base + (size_t)s * FP_PAGE;
            }
        }
        if (r || tries) break;
        /* (none free: the next chunks committed, as many as it takes past the free run at the end) */
        uint32_t tail = 0;
        while (tail < have && !fp_bit(p, have - 1 - tail)) tail++;
        uint64_t want = (uint64_t)(have - tail + pages) * FP_PAGE;
        want = (want + FP_CHUNK - 1) / FP_CHUNK * FP_CHUNK;
        /* (by half at least: the GPU process imports the committed start again each time it grows, waiting for
         * its device to idle; by 16 MB it did that ten times as github.com's video began) */
        if (want < p->committed + p->committed / 2) want = ((uint64_t)p->committed + p->committed / 2 + FP_CHUNK - 1) / FP_CHUNK * FP_CHUNK;
        if (want > p->bytes) want = p->bytes;
        if (want > p->bytes) want = p->bytes;
        if (want <= p->committed || !VirtualAlloc(p->base + p->committed, (size_t)(want - p->committed), MEM_COMMIT, PAGE_READWRITE)) break;
        p->committed = (uint32_t)want;
    }
    ReleaseSRWLockExclusive(&g_fp_lock);
    return r;
}

static void fp_free(void *ptr, size_t n) {
    uint8_t *q = (uint8_t *)ptr;
    uint32_t pages = (uint32_t)((n + FP_PAGE - 1) / FP_PAGE);
    AcquireSRWLockExclusive(&g_fp_lock);
    FPool *p = g_fp && q >= g_fp->base && q < g_fp->base + g_fp->bytes ? g_fp : NULL;
    int old = -1;
    for (int k = 0; !p && k < 8; k++)
        if (g_fp_old[k] && q >= g_fp_old[k]->base && q < g_fp_old[k]->base + g_fp_old[k]->bytes) { p = g_fp_old[k]; old = k; }
    if (p) {
        uint32_t s = (uint32_t)((q - p->base) / FP_PAGE);
        for (uint32_t k = s; k < s + pages && k < p->bytes / FP_PAGE; k++) p->bits[k >> 6] &= ~(1ull << (k & 63));
        if (p->live) p->live--;
        if (old >= 0 && !p->live) { UnmapViewOfFile(p->base); free(p); g_fp_old[old] = NULL; }
    }
    ReleaseSRWLockExclusive(&g_fp_lock);
}

/* (the channel's pool, ours to allocate from: the last retired, its frames left where they are) */
static void fp_attach(void) {
    AcquireSRWLockExclusive(&g_fp_lock);
    if (g_fp) {
        if (!g_fp->live) { UnmapViewOfFile(g_fp->base); free(g_fp); }
        else {
            int k = 0;
            while (k < 8 && g_fp_old[k]) k++;
            if (k < 8) { g_fp->retired = true; g_fp_old[k] = g_fp; }   /* (else left mapped: 8 GPU processes gone with frames out) */
        }
        g_fp = NULL;
    }
    uint32_t pb = 0;
    uint8_t *pool = g_attached ? chan_pool(&g_ch, &pb) : NULL;
    static int off_env = -1;
    if (off_env < 0) off_env = getenv("CYBER_VIDEO_POOL") && getenv("CYBER_VIDEO_POOL")[0] == '0';
    if (pool && pb && !off_env) {
        uint64_t at = (uint64_t)(pool - (uint8_t *)g_ch.sh);
        FPool *p = (FPool *)calloc(1, sizeof(*p));
        uint8_t *v = p ? (uint8_t *)MapViewOfFile(g_ch.section, FILE_MAP_READ | FILE_MAP_WRITE, (DWORD)(at >> 32), (DWORD)at, pb) : NULL;
        if (v) { p->base = v; p->bytes = pb; g_fp = p; }
        else free(p);
    }
    ReleaseSRWLockExclusive(&g_fp_lock);
}

/* (the held frames the GPU process is done with, given back; all: a GPU process gone) */
static void fhold_settle(bool all) {
    uint64_t done = chan_arena_done(&g_ch);
    int n = 0;
    for (int i = 0; i < g_nfhold; i++) {
        if (all || g_fhold[i].end <= done) g_fhold[i].release(g_fhold[i].ref);
        else g_fhold[n++] = g_fhold[i];
    }
    g_nfhold = n;
}

/* (y's planes' offsets in the pool, and its committed bytes; false: not all in it) */
static bool fp_offsets(const MediaYuv *y, uint32_t *off, uint32_t *committed) {
    bool ok = false;
    AcquireSRWLockShared(&g_fp_lock);
    FPool *p = g_fp;
    if (p) {
        ok = true;
        uint32_t cw = ((uint32_t)y->w + 1) / 2, ch = ((uint32_t)y->h + 1) / 2;
        for (int k = 0; k < 3 && ok; k++) {
            uint32_t pw = k ? cw : (uint32_t)y->w, ph = k ? ch : (uint32_t)y->h;
            const uint8_t *q = y->plane[k];
            uint64_t span = (uint64_t)y->stride[k] * (ph - 1) + pw;
            ok = y->stride[k] >= (int)pw && q >= p->base && (uint64_t)(q - p->base) + span <= p->committed;
            if (ok) off[k] = (uint32_t)(q - p->base);
        }
        /* (only for a frame in the pool: one outside it, an AV1 frame libdav1d decoded into its own memory, is copied
         * to the arena and named there, which a pool size left in the message had the GPU read from the pool instead) */
        *committed = ok ? p->committed : 0;
    }
    ReleaseSRWLockShared(&g_fp_lock);
    return ok;
}

bool gpu_client_video_frame_yuv(ImageCache *cache, const char *key, const MediaYuv *y) {
    if (!g_attached || !g_img_cs_on || !cache || !y || y->w <= 0 || y->h <= 0) {
        if (y && y->ref) y->release(y->ref);
        return false;
    }
    uint32_t w = (uint32_t)y->w, h = (uint32_t)y->h, cw = (w + 1) / 2, ch = (h + 1) / 2;
    EnterCriticalSection(&g_img_cs);
    fhold_settle(false);
    int handle = image_cache_put_gpu(cache, key, (int)w, (int)h);
    bool ok = handle >= 0 && handle < GPU_MAX_IMAGES;
    bool kept = false;
    if (ok) {
        uint64_t gen = image_cache_generation(cache, handle);
        TgImageYuv m;
        memset(&m, 0, sizeof(m));
        m.id = (uint32_t)handle;
        m.width = w;
        m.height = h;
        memcpy(m.m, y->m, sizeof(m.m));
        /* (decoded into the pool: named where they are, the frame held until the GPU has copied it) */
        bool zc = y->ref && g_nfhold < FP_HOLD && fp_offsets(y, m.off, &m.pool);
        {
            /* (CYBER_VID_TIME=1: how many went from the pool, every 200) */
            static int lg_ = -1;
            static unsigned n_, z_, held_;
            if (lg_ < 0) lg_ = getenv("CYBER_VID_TIME") ? 1 : 0;
            if (lg_) {
                n_++; z_ += zc; held_ += (unsigned)g_nfhold;
                if (n_ % 200 == 0) {
                    fprintf(stderr, "[vid-pool] %u of 200 frames from the pool (held %.1f on average, committed %u MB)\n", z_, held_ / 200.0,
                            g_fp ? g_fp->committed >> 20 : 0);
                    z_ = held_ = 0;
                }
            }
        }
        uint8_t *d;
        if (zc) {
            for (int p = 0; p < 3; p++) m.stride[p] = (uint32_t)y->stride[p];
            d = arena_take(64, &m.at, &m.end);
        } else {
            /* (each plane from a 16-byte boundary, rows packed: the one copy of the frame here) */
            uint64_t o1 = ((uint64_t)w * h + 15) & ~(uint64_t)15, o2 = (o1 + (uint64_t)cw * ch + 15) & ~(uint64_t)15;
            m.off[0] = 0;
            m.off[1] = (uint32_t)o1;
            m.off[2] = (uint32_t)o2;
            m.stride[0] = w;
            m.stride[1] = m.stride[2] = cw;
            d = arena_take(o2 + (uint64_t)cw * ch, &m.at, &m.end);
            uint32_t pw[3] = { w, cw, cw }, ph[3] = { h, ch, ch };
            for (int p = 0; d && p < 3; p++) {
                uint8_t *o = d + m.off[p];
                const uint8_t *s = y->plane[p];
                if (y->stride[p] == (int)pw[p]) memcpy(o, s, (size_t)pw[p] * ph[p]);
                else for (uint32_t r = 0; r < ph[p]; r++) memcpy(o + (size_t)r * pw[p], s + (ptrdiff_t)r * y->stride[p], pw[p]);
            }
        }
        if (!d) {
            g_image_gen[handle] = gen;   /* (dropped, as gpu_client_video_frame's) */
            ok = false;
        } else {
            ok = gsend(TG_IMAGE_YUV, &m, sizeof(m), NULL, 0, NULL, 0, 5000);
            if (ok && zc) {
                g_fhold[g_nfhold].ref = y->ref;
                g_fhold[g_nfhold].release = y->release;
                g_fhold[g_nfhold].end = m.end;
                g_nfhold++;
                kept = true;
            }
            if (ok) {
                g_image_gen[handle] = gen;
                TgRedraw r = { (uint32_t)handle };
                ok = gsend(TG_REDRAW_IMAGE, &r, sizeof(r), NULL, 0, NULL, 0, 1000);
            }
        }
    }
    if (!kept && y->ref) y->release(y->ref);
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
        if (depth > 8 || dw > GPU_MAX_VEC_SIDE || dh > GPU_MAX_VEC_SIDE || (uint64_t)dw * dh > GPU_MAX_VEC_PX || fxn < sizeof(v)) return true;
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
        if (depth > 8 || dw > GPU_MAX_VEC_SIDE || dh > GPU_MAX_VEC_SIDE || (uint64_t)dw * dh > GPU_MAX_VEC_PX || fxn < sizeof(f)) return true;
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
