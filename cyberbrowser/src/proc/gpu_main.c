/* gpu_main.c - cb_gpu.exe: the GPU process (SANDBOX_DESIGN.md section 5),
 * the shim around the verified decoder (gpu_decode.c) and the verified
 * reading of a tab's uploads and frame headers (gpu_input.c).
 *
 * Started by the coordinator with its control channel:
 *   cb_gpu.exe --chan S E0 E1
 *
 * The coordinator grants it a draw channel per tab (GRANT_TAB, the tab's id
 * and site) and one to the UI (GRANT_UI).  A tab uploads glyph atlas bands
 * and images into its own namespace and sends display lists; each is copied
 * out of the channel, decoded against that tab's namespace alone, drawn into
 * that tab's target, and presented in each of the UI's content windows that
 * shows that tab.  Nothing is ever read back to a tab.  The UI says which
 * tab each of its windows shows, and asks for their pixels for screenshots.
 *
 * Compositor scrolling: a tab draws a layer reaching past its viewport, and
 * says where the viewport lay in it (GpuFrame).  The UI sends each scroll to
 * the tab and here at once (UG_SCROLL), numbered; until a frame says the tab
 * has seen a scroll, its windows show the layer moved by it, so scrolling
 * keeps up however busy the tab is.  A smooth scroll (a wheel's, a key's)
 * comes as its curve (UG_SCROLL_CURVE, scroll_curve.h), which this process
 * follows at every vsync, as Chrome's compositor animates one, the tab's
 * frames catching up by the steps the UI sends it.  What stays put as the
 * viewport scrolls (fixed boxes, sticky ones stuck) comes as a layer of its
 * own (TG_LAYER), shown over the frame's at the viewport's top.
 *
 * It draws with Vulkan (gpu_vk.c); without a usable Vulkan device it ends,
 * saying so (the coordinator tells the user once).
 *
 * CYBER_GPU_CRASH_TEST=N (tests): exit after drawing N frames, as a crashing
 * driver would, so the coordinator's restart can be watched. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <psapi.h>
#include <dwmapi.h>

#include "chan.h"
#include "bigmsg.h"
#include "proto.h"
#include "spawn.h"
#include "site.h"
#include "gpu_wire.h"
#include "gpu_decode.h"
#include "gpu_input.h"
#include "gpu_backend.h"
#include "scroll_curve.h"

#define MAX_CLIENTS 61                  /* + the control and UI channels: 63 waits */

typedef struct Res {
    GpuPixels p;                        /* the CPU copy: w * h (atlas) or w * h * 4 (image); none for a drawn one */
    GpuTexture *tex;
    bool drawn;                         /* (TG_IMAGE_DL: drawn by the GPU from a list, p.w x p.h, no CPU copy) */
} Res;

#define CAN_OWN (TG_CAN_MAX_TARGETS - TG_CAN_PRIVATE)   /* (a tab's canvases' own targets: layers, clips) */

/* A smooth scroll's steps a tab hasn't seen, kept (eight seconds of them). */
#define GPU_MAX_STEPS 1024
#define GPU_MAX_BOX_STEPS 1024   /* (a scroller's wheel steps come every couple of ms: a busy tab's two seconds of them kept) */

typedef struct Client {
    uint32_t tab;
    bool presented;                     /* a frame of it presented in a window (its first: its messages not cut for vsync before) */
    char site[SITE_MAX];
    Chan chan;                          /* side 1: the GPU process */
    BigRx rx;
    GpuClientRes ns;                    /* what it uploaded: the decoder's view */
    Res atlas[GPU_FONT_SLOTS];
    Res *images;                        /* GPU_MAX_IMAGES */
    GpuTexture **ctex;                  /* (CAN_OWN: its canvases' own targets, by id - TG_CAN_PRIVATE) */
    uint64_t can_bytes;                 /* (theirs, counted apart from bytes) */
    uint64_t bytes;
    GpuTarget *target;
    uint32_t width, height;
    GpuFrame at;                        /* the last frame's place in the page */
    GpuScroll scrolls[GPU_MAX_SCROLLS]; /* the UI's, since the last frame's */
    uint32_t nscrolls;
    /* What stays put (TG_LAYER): two targets, the one shown (layer_shown 1
     * or 2; 0 none) and the next frame's; their frames. */
    GpuTarget *layer[2];
    DisplayMask layer_bf[2][4];         /* (each one's backdrop-filters: what the composite filters under it) */
    uint32_t layer_nbf[2];
    uint32_t layer_frame[2];
    bool layer_ok[2];
    int layer_shown;
    /* The smooth scroll the viewport is on (UG_SCROLL_CURVE), and how far
     * along it the last frame is (seen_cum: the offset of the last of its
     * steps that frame had; steps, those it hadn't). */
    ScrollCurve curve;
    bool has_curve, seen_valid;
    int64_t seen_cum;
    struct { uint32_t seq; int64_t cum; } steps[GPU_MAX_STEPS];
    uint32_t nsteps;
    /* Animations the compositor runs (TG_ANIM, TG_ANIM_LIST): two sets, the
     * shown one (anim_cur) and the next frame's; the last TG_ANIM's id, for
     * the list after it. */
    struct AnimLayer {
        TgAnim a;
        float s[TG_ANIM_SAMPLES][7];
        GpuTarget *t;
        bool live;
        float last[7];                  /* (where the table last had it: drawn there until it says again) */
        bool has_last;
    } anims[2][TG_ANIM_MAX];
    int anim_cur;
    double anim_shown_at;               /* (when its animations were last presented) */
    uint32_t anim_next_frame;
    uint32_t anim_pending;
    TgKeep keep;                        /* (TG_KEEP: the next frame's layers kept as they are) */
    /* The last frame's list, kept (rows of the page from at.origin_y, at.height
     * of them): what is drawn of it is a window, target's rows ras_y ..
     * ras_y + height of it, moved as the page scrolls without the tab, a
     * band at a time into back (Chrome's compositor rasters tiles of the
     * display list it has, ahead of the scroll, while the page's thread
     * lays out). */
    DisplayList kept;
    int kept_cap, kept_mcap;
    bool kept_ok;
    int32_t ras_y;
    GpuTarget *back;
    int32_t back_y;
    uint32_t back_done;
    bool back_on;
    TgDamage damage;                    /* (TG_DAMAGE: the next frame's changed part) */
    bool images_changed;                /* (an image or atlas replaced since the last frame: its pixels, not in the list, differ) */
    /* (which images, by id; other_changed: an atlas or canvas, which the window is drawn whole for) */
    uint64_t img_chg[(GPU_MAX_IMAGES + 63) / 64];
    bool other_changed;
    bool has_damage;
    /* The slots the tab drives (proto.h TG_SLOTS): the frame that has them and
     * how many; the table's values last drawn (for frame slot_for), its seq;
     * where each slot's commands paint at rest in the kept list (layer rows),
     * for that list (slot_box_gen) */
    uint32_t sl_frame[2], sl_n[2];     /* (by the frame's parity) */
    uint32_t sl_latest;                 /* (the last TG_SLOTS's frame) */
    bool slots_live, slot_have;
    uint32_t slot_for, slot_seq, slot_box_gen;
    double slot_drawn_at;
    double box_wheel_at;    /* (a wheel's step over one of its scrollers came: its slots drawn at every vblank a while) */
    float slot_m[TG_SLOT_MAX][7];
    float slot_box[TG_SLOT_MAX][4];
    /* (the shown frame's scrollers (proto.h TgPropBank ss_*): by slot, its scroller + 1, 0 none; each one's clip
     * in the page) */
    uint32_t ss_n, ss_want;   /* (ss_want: the frame arriving, its own read before it is shown) */
    unsigned char ss_of[TG_SLOT_MAX + 1];
    float ss_clip[TG_SSLOT_MAX][4];
    /* (the wheel's steps over a scroller the tab hasn't taken, moved here: TgPropBank.ss_latch) */
    uint32_t ss_seq, ss_latch, ss_slot_j[TG_SSLOT_MAX];
    float ss_lim[TG_SSLOT_MAX][2];
    struct { uint32_t seq; int32_t dy, x, y; } bs[GPU_MAX_BOX_STEPS];
    int nbs;
    float bs_shown;           /* (the steps' move drawn last) */
    /* (vector images whose ops are slots' (an <svg>'s children): kept, to be made again as the table moves them) */
    struct VecSlotImg {
        uint32_t id, w, h, nlayers, nclips, nops, ntab;
        uint32_t (*layers)[2];
        TgVecOp *ops;
        float *tab;
        const void *tex;
        uint64_t vh;                    /* (a hash of the values its ops were last made with; 0: as uploaded, at rest) */
        double made_at;
        TgVecOp *last_ops;              /* (its ops and table as last made with the slots' values; NULL: not known) */
        float *last_tab;
        int32_t dmg[4];                 /* (the part last made again, in its pixels; x1 <= x0: all of it) */
        bool remade;                    /* (made again by the last vec_slots_apply) */
    } vsi[8];
    int nvsi;
    /* (big vector images (an icon sprite: Google Docs' 10000x338, 2319 ops, ~60 ms of the GPU before its first
     * frame) drawn only where frames use them, a tile at a time; all of one before anything else reads it) */
    struct LazyVec {
        uint32_t id, w, h, nops, ntab, nclips;
        uint32_t layer[2];
        TgVecOp *ops;
        float *tab;
        uint8_t *done;                  /* (a tile's drawn: LAZY_TILE square, tx across) */
        uint32_t tx, ty, left;          /* (tiles across, down, and not drawn) */
    } lazy[4];
    int nlazy;
    double defer_since;
    void *host;                         /* (its arena imported, g_be->host_import; tried once) */
    bool host_pend;                     /* (a frame of it the GPU may still be reading: the arena's mark past it then) */
    /* (TG_REDRAW_IMAGEs waiting on their frames' copies: each video's, not the last's alone: with two playing, the
     * other's took the one place and a video stood still for seconds) */
    uint32_t redraw_ids[8];
    int nredraw;
    double redraw_since;                /* (when the first of them came: past REDRAW_WAIT_MS, the copy waited for) */
    uint64_t host_pend_end;
    bool host_tried;                 /* (frames left waiting while a smooth scroll runs: since when) */
    void *pool_host;                    /* (its frame pool's committed start imported: pool_host_bytes of it) */
    uint32_t pool_host_bytes;
    uint32_t pool_ok;                   /* (of the pool, the bytes from its start seen committed) */
} Client;

/* One of the UI's content windows. */
typedef struct Window {
    HWND hwnd;
    uint32_t tab;                       /* what it shows, 0 none */
    uint32_t w, h;
    bool shown;                         /* the UI heard it shows tab (GU_SHOWN) */
    bool dirty;                         /* to present again */
    bool ui;                            /* a window's UI page's (UgWindow.ui) */
} Window;

#define MAX_WINDOWS 16

static Chan g_ctl, g_ui;
static bool g_have_ui;
static BigRx g_ui_rx;
static Client *g_clients[MAX_CLIENTS];
static const GpuBackend *g_be;
static Window g_windows[MAX_WINDOWS];

/* ---- a tab's resources --------------------------------------------------------- */

#define LAZY_TILE 64
static GpuTexture **g_atlases, **g_images;
static void lazy_drop(Client *c, int k) {
    free(c->lazy[k].ops); free(c->lazy[k].tab); free(c->lazy[k].done);
    c->lazy[k] = c->lazy[--c->nlazy];
}
static int lazy_find(const Client *c, uint32_t id) {
    for (int k = 0; k < c->nlazy; k++) if (c->lazy[k].id == id) return k;
    return -1;
}
/* (tiles tx0..tx1, ty0..ty1 (exclusive) of lazy image k drawn where not yet: their box, once) */
static bool gpu_trace(void);
static void lazy_draw(Client *c, int k, uint32_t tx0, uint32_t ty0, uint32_t tx1, uint32_t ty1) {
    struct LazyVec *e = &c->lazy[k];
    if (tx1 > e->tx) tx1 = e->tx;
    if (ty1 > e->ty) ty1 = e->ty;
    uint32_t a0 = tx1, b0 = ty1, a1 = 0, b1 = 0;
    for (uint32_t y = ty0; y < ty1; y++)
        for (uint32_t x = tx0; x < tx1; x++)
            if (!e->done[y * e->tx + x]) {
                if (x < a0) a0 = x;
                if (y < b0) b0 = y;
                if (x + 1 > a1) a1 = x + 1;
                if (y + 1 > b1) b1 = y + 1;
            }
    if (a1 <= a0 || b1 <= b0) return;
    int32_t R[4] = { (int32_t)(a0 * LAZY_TILE), (int32_t)(b0 * LAZY_TILE), (int32_t)(a1 * LAZY_TILE), (int32_t)(b1 * LAZY_TILE) };
    if (R[2] > (int32_t)e->w) R[2] = (int32_t)e->w;
    if (R[3] > (int32_t)e->h) R[3] = (int32_t)e->h;
    Res *r = &c->images[e->id];
    if (!g_images) return;
    for (int i = 0; i < GPU_MAX_IMAGES; i++) g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
    double t0 = 0;
    if (gpu_trace()) { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f); t0 = q.QuadPart * 1000.0 / f.QuadPart; }
    /* (only the ops reaching the part: a fill's pixels past its box are none of its, the part is all that is
     * drawn; clips kept, the fills after them may use them.  A copy: texture_vec rewrites them in place) */
    static TgVecOp *sel;
    static uint32_t sel_cap;
    if (e->nops > sel_cap) {
        TgVecOp *ns_ = (TgVecOp *)realloc(sel, (size_t)e->nops * sizeof(TgVecOp));
        if (!ns_) return;
        sel = ns_;
        sel_cap = e->nops;
    }
    uint32_t ns = 0;
    for (uint32_t i = 0; i < e->nops; i++) {
        const TgVecOp *o = &e->ops[i];
        if (o->op == TG_VEC_FILL && (o->box[2] <= R[0] || o->box[0] >= R[2] || o->box[3] <= R[1] || o->box[1] >= R[3])) continue;
        sel[ns++] = *o;
    }
    if (!ns) { sel[0] = e->ops[0]; sel[0].box[0] = sel[0].box[1] = sel[0].box[2] = sel[0].box[3] = 0; ns = 1; }
    if (!g_be->texture_vec(&r->tex, e->w, e->h, (const uint32_t (*)[2])e->layer, 1, e->nclips, sel, ns, e->tab, e->ntab, g_images, R)) return;
    for (uint32_t y = b0; y < b1; y++)
        for (uint32_t x = a0; x < a1; x++)
            if (!e->done[y * e->tx + x]) { e->done[y * e->tx + x] = 1; e->left--; }
    if (gpu_trace()) { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
        fprintf(stderr, "[gpu] vector image %u drawn at %d,%d-%d,%d: %.1f ms, %u tiles left\n", e->id, R[0], R[1], R[2], R[3], q.QuadPart * 1000.0 / f.QuadPart - t0, e->left); }
    if (!e->left) lazy_drop(c, k);
}
/* (image id drawn whole if it is a lazy one: something other than a frame reads it) */
static void lazy_one_(Client *c, uint32_t id, const char *why) {
    int k = c->nlazy ? lazy_find(c, id) : -1;
    if (k < 0) return;
    if (gpu_trace()) fprintf(stderr, "[gpu] vector image %u drawn whole: %s\n", id, why);
    int n = c->nlazy;
    lazy_draw(c, k, 0, 0, c->lazy[k].tx, c->lazy[k].ty);
    if (c->nlazy == n) lazy_drop(c, k);   /* (failed: left as it is) */
}
#define lazy_one(c, id) lazy_one_(c, id, __func__)
/* (the tiles the kept list's images use of lazy ones drawn: before it is drawn) */
static void lazy_frame(Client *c) {
    if (!c->nlazy) return;
    for (int i = 0; i < c->kept.count && c->nlazy; i++) {
        const DisplayListCmd *q = &c->kept.cmds[i];
        int id = q->type == DL_IMAGE ? q->u.image.image_handle : (q->type == DL_MASK_BEGIN || q->type == DL_SHADOW) && q->u.mask_index >= 0 && q->u.mask_index < c->kept.mask_count ? c->kept.masks[q->u.mask_index].image_handle : -1;
        if (id < 0) continue;
        int k = lazy_find(c, (uint32_t)id);
        if (k < 0) continue;
        struct LazyVec *e = &c->lazy[k];
        /* (per axis up to two spans of the image's texels it samples, and texels per page pixel) */
        float sp[2][2][2];   /* [axis][span][from, to] */
        int nsp[2];
        float per[2];
        if (q->type != DL_IMAGE) {
            /* (an image mask: the part of it over the box it masks, wrapped where it repeats) */
            const DisplayMask *mk = &c->kept.masks[q->u.mask_index];
            if (mk->kind != 1 || !(mk->iw > 0) || !(mk->ih > 0)) {
                if (gpu_trace()) fprintf(stderr, "[gpu] vector image %u drawn whole: a mask of kind %d\n", e->id, mk->kind);
                lazy_draw(c, k, 0, 0, e->tx, e->ty);
                continue;
            }
            /* (the box it masks, cut to what is drawn under it (to its MASK_END): clipped by an overflow
             * already -- Docs' icons mask a sprite-sized box in a 24 px one) */
            float mx0 = mk->x, my0 = mk->y, mx1 = mk->x + mk->w, my1 = mk->y + mk->h;
            if (q->type == DL_MASK_BEGIN) {
                float cx0 = 1e30f, cy0 = 1e30f, cx1 = -1e30f, cy1 = -1e30f;
                int depth = 0;
                bool odd = false;
                for (int j = i + 1; j < c->kept.count; j++) {
                    const DisplayListCmd *r_ = &c->kept.cmds[j];
                    if (r_->type == DL_MASK_BEGIN) { depth++; continue; }
                    if (r_->type == DL_MASK_END) { if (!depth--) break; continue; }
                    if (r_->type == DL_XFORM) { odd = true; break; }
                    if (r_->x < cx0) cx0 = r_->x;
                    if (r_->y < cy0) cy0 = r_->y;
                    if (r_->x + r_->w > cx1) cx1 = r_->x + r_->w;
                    if (r_->y + r_->h > cy1) cy1 = r_->y + r_->h;
                }
                if (!odd) {
                    if (cx0 > mx0) mx0 = cx0;
                    if (cy0 > my0) my0 = cy0;
                    if (cx1 < mx1) mx1 = cx1;
                    if (cy1 < my1) my1 = cy1;
                    if (mx1 <= mx0 || my1 <= my0) continue;
                }
            }
            float bo[2] = { mx0 - mk->ix, my0 - mk->iy }, bl[2] = { mx1 - mx0, my1 - my0 }, isz[2] = { mk->iw, mk->ih };
            if (gpu_trace()) fprintf(stderr, "[gpu] mask of vector image %u: box %.1f,%.1f %.1fx%.1f, image at %.1f,%.1f %.1fx%.1f, repeat %d\n", e->id, mk->x, mk->y, mk->w, mk->h, mk->ix, mk->iy, mk->iw, mk->ih, mk->repeat);
            float tex[2] = { (float)e->w, (float)e->h };
            for (int ax = 0; ax < 2; ax++) {
                float sc = tex[ax] / isz[ax];
                per[ax] = sc;
                bool rep = (mk->repeat >> ax) & 1;
                float a = bo[ax], b = bo[ax] + bl[ax];
                if (!rep) {
                    if (a < 0) a = 0;
                    if (b > isz[ax]) b = isz[ax];
                    nsp[ax] = b > a;
                    sp[ax][0][0] = a * sc; sp[ax][0][1] = b * sc;
                } else if (bl[ax] >= isz[ax]) {
                    nsp[ax] = 1; sp[ax][0][0] = 0; sp[ax][0][1] = tex[ax];
                } else {
                    float st = fmodf(a, isz[ax]);
                    if (st < 0) st += isz[ax];
                    float en = st + bl[ax];
                    if (en <= isz[ax]) { nsp[ax] = 1; sp[ax][0][0] = st * sc; sp[ax][0][1] = en * sc; }
                    else { nsp[ax] = 2; sp[ax][0][0] = st * sc; sp[ax][0][1] = tex[ax]; sp[ax][1][0] = 0; sp[ax][1][1] = (en - isz[ax]) * sc; }
                }
            }
        } else {
            float u0 = q->u.image.u0, v0 = q->u.image.v0, u1 = q->u.image.u1, v1 = q->u.image.v1;
            if (u0 > u1) { float t_ = u0; u0 = u1; u1 = t_; }
            if (v0 > v1) { float t_ = v0; v0 = v1; v1 = t_; }
            if (!(u0 >= 0.0f && v0 >= 0.0f && u1 <= 1.0f && v1 <= 1.0f)) { if (gpu_trace()) fprintf(stderr, "[gpu] vector image %u drawn whole: uv %.4f %.4f %.4f %.4f\n", e->id, u0, v0, u1, v1); lazy_draw(c, k, 0, 0, e->tx, e->ty); continue; }
            nsp[0] = nsp[1] = 1;
            sp[0][0][0] = u0 * e->w; sp[0][0][1] = u1 * e->w;
            sp[1][0][0] = v0 * e->h; sp[1][0][1] = v1 * e->h;
            per[0] = q->w > 0 ? (u1 - u0) * e->w / q->w : 1.0f;
            per[1] = q->h > 0 ? (v1 - v0) * e->h / q->h : 1.0f;
        }
        /* (past what it samples by what a smaller mipmap level's filter reaches) */
        float m = 4.0f * (per[0] > per[1] ? per[0] : per[1]) + 4.0f;
        if (m > 256.0f) m = 256.0f;
        for (int i = 0; i < nsp[0]; i++)
            for (int j = 0; j < nsp[1] && k < c->nlazy && c->lazy[k].id == e->id; j++) {
                float x0 = sp[0][i][0] - m, y0 = sp[1][j][0] - m, x1 = sp[0][i][1] + m, y1 = sp[1][j][1] + m;
                if (x0 < 0) x0 = 0;
                if (y0 < 0) y0 = 0;
                if (x1 <= x0 || y1 <= y0) continue;
                lazy_draw(c, k, (uint32_t)x0 / LAZY_TILE, (uint32_t)y0 / LAZY_TILE, (uint32_t)(x1 / LAZY_TILE) + 1, (uint32_t)(y1 / LAZY_TILE) + 1);
            }
    }
}

static void res_free(Res *r) {
    if (r->tex && g_be->texture_free) g_be->texture_free(r->tex);
    free(r->p.px);
    memset(r, 0, sizeof(*r));
}

/* Allocate r for w x h at bpp bytes a pixel (gpu_upload_plan said so),
 * counting it in c's bytes.  On failure r holds nothing, and the slot or
 * id stays unmarked. */
static void res_new(Client *c, Res *r, uint32_t w, uint32_t h, uint32_t bpp) {
    uint64_t bytes = (uint64_t)w * h * bpp;
    res_free(r);
    r->p.px = (uint8_t *)(bpp == 1 ? calloc(1, bytes) : malloc(bytes));
    if (!r->p.px) {
        fprintf(stderr, "[gpu] tab %u: out of memory for a %ux%u %s\n", c->tab, w, h, bpp == 1 ? "atlas" : "image");
        return;
    }
    r->p.w = w;
    r->p.h = h;
    c->bytes += bytes;
    if (g_be->texture_new) r->tex = g_be->texture_new(bpp == 4, w, h);
}

/* TG_ATLAS: rows of a font slot's atlas.  gpu_input.c (proved) reads it,
 * decides whether to replace the atlas, and marks the slot once the rows
 * are in place. */
static void img_changed(Client *c, uint32_t id) {
    if (id < GPU_MAX_IMAGES) c->img_chg[id >> 6] |= 1ull << (id & 63);
}

static void upload_atlas(Client *c, const uint8_t *m, uint32_t len) {
    TgAtlas a;
    if (!gpu_atlas_parse(m, len, &a)) return;
    Res *r = &c->atlas[a.slot];
    int plan = gpu_upload_plan(&c->ns.font[a.slot], &c->bytes, &r->p, a.width, a.height, 1, true);
    if (plan == GPU_UP_DROP) return;
    if (plan == GPU_UP_NEW) { res_new(c, r, a.width, a.height, 1); c->images_changed = true; c->other_changed = true; }
    if (!gpu_atlas_put(&c->ns, &r->p, &a, m, len)) return;
    if (r->tex) g_be->texture_update(r->tex, a.y0, a.rows, r->p.px + (size_t)a.y0 * a.width);
}

static bool decode_list(Client *c, const uint8_t *m, uint32_t len, GpuFrame *head_out, GpuFrame *f_out, DisplayList **dl_out);
static GpuTexture **g_atlases, **g_images;

/* TG_IMAGE_DL: an image, new or replaced, that the GPU draws from the list
 * after its header.  Counted as an uploaded one of its size (gpu_upload_plan,
 * a placeholder for the CPU copy it never has); unmarked while its list is
 * decoded, so the list can't draw from what it is drawing into; marked once
 * drawn. */
static void upload_image_dl(Client *c, const uint8_t *m, uint32_t len) {
    TgImage t;
    if (!gpu_image_dl_parse(m, len, &t)) return;
    Res *r = &c->images[t.id];
    static uint8_t placeholder;
    GpuPixels cur = { r->p.px ? r->p.px : r->drawn && r->tex ? &placeholder : NULL, r->p.w, r->p.h };
    int plan = gpu_upload_plan(&c->ns.image[t.id], &c->bytes, &cur, t.width, t.height, 4, false);
    if (plan == GPU_UP_DROP) {
        fprintf(stderr, "[gpu] tab %u: over its %llu MB for resources, drawn image %u dropped\n", c->tab,
                GPU_CLIENT_BYTES >> 20, t.id);
        return;
    }
    if (plan == GPU_UP_NEW) {
        res_free(r);
        r->p.w = t.width;
        r->p.h = t.height;
        c->bytes += (uint64_t)t.width * t.height * 4;
    }
    r->drawn = true;
    c->ns.image[t.id] = 0;
    GpuFrame head, f;
    DisplayList *dl;
    if (!decode_list(c, m + TG_IMAGE_BYTES, len - TG_IMAGE_BYTES, &head, &f, &dl)) return;
    if (!g_be->texture_draw(&r->tex, t.width, t.height, dl, g_atlases, g_images)) return;
    c->ns.image[t.id] = 1;
    c->images_changed = true; img_changed(c, t.id);
}

/* TG_IMAGE_FX: an image, new or replaced, that the GPU makes from the
 * tab's images through a filter's ops (gpu_fx_parse checked every input
 * names one the tab has, not this one); counted as a drawn one. */
static void upload_image_fx(Client *c, const uint8_t *m, uint32_t len) {
    TgImage t;
    TgFx fx;
    if (!gpu_fx_parse(m, len, &c->ns, &t, &fx)) {
        fprintf(stderr, "[gpu] tab %u: malformed filter (%u bytes)\n", c->tab, len);
        return;
    }
    Res *r = &c->images[t.id];
    static uint8_t placeholder;
    GpuPixels cur = { r->p.px ? r->p.px : r->drawn && r->tex ? &placeholder : NULL, r->p.w, r->p.h };
    int plan = gpu_upload_plan(&c->ns.image[t.id], &c->bytes, &cur, t.width, t.height, 4, false);
    if (plan == GPU_UP_DROP) return;
    if (plan == GPU_UP_NEW) {
        res_free(r);
        r->p.w = t.width;
        r->p.h = t.height;
        c->bytes += (uint64_t)t.width * t.height * 4;
    }
    r->drawn = true;
    c->ns.image[t.id] = 0;
    static TgFxOp ops[TG_FX_MAX_OPS];
    static float *tab;
    static uint32_t tab_cap;
    memcpy(ops, m + TG_IMAGE_BYTES + TG_FX_BYTES, (size_t)fx.nops * TG_FX_OP_BYTES);
    if (fx.ntab > tab_cap) {
        float *nt = (float *)realloc(tab, (size_t)fx.ntab * sizeof(float));
        if (!nt) return;
        tab = nt;
        tab_cap = fx.ntab;
    }
    if (fx.ntab) memcpy(tab, m + TG_IMAGE_BYTES + TG_FX_BYTES + (size_t)fx.nops * TG_FX_OP_BYTES, (size_t)fx.ntab * sizeof(float));
    if (!g_images) {
        g_atlases = (GpuTexture **)calloc(GPU_FONT_SLOTS, sizeof(*g_atlases));
        g_images = (GpuTexture **)calloc(GPU_MAX_IMAGES, sizeof(*g_images));
        if (!g_atlases || !g_images) return;
    }
    if (c->nlazy) {
        lazy_one(c, fx.source);
        for (uint32_t k = 0; k < fx.nops; k++) {
            if (ops[k].in1 & TG_FX_IN_IMAGE) lazy_one(c, ops[k].in1 & ~TG_FX_IN_IMAGE);
            if (ops[k].in2 & TG_FX_IN_IMAGE) lazy_one(c, ops[k].in2 & ~TG_FX_IN_IMAGE);
        }
    }
    for (int i = 0; i < GPU_MAX_IMAGES; i++) g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
    GpuTexture *src = c->images[fx.source].tex;
    if (!src || !g_be->texture_fx(&r->tex, t.width, t.height, ops, fx.nops, tab, fx.ntab, src, g_images, fx.flags)) return;
    c->ns.image[t.id] = 1;
    c->images_changed = true; img_changed(c, t.id);
}

/* TG_IMAGE_VEC: an image, new or replaced, that the GPU draws from vector
 * paths (gpu_vec_parse checked the message's shape and that every image it
 * draws from is one the tab has, not this one); counted as a drawn one. */
/* (the table's moves v (n slots' of them: dx dy in the image's pixels, opacity, [3] 1 when the tab wrote it)
 * into a vector image's ops and table: each op of a slot's moved by that and its color faded; the tab
 * worked the move out, from the element's and its parent's matrix: here it is only applied) */
static void vec_apply_values(TgVecOp *ops, uint32_t nops, float *tab, uint32_t ntab, const float (*v)[4], uint32_t n, uint32_t w, uint32_t h) {
    for (uint32_t i = 0; i < nops; i++) {
        TgVecOp *o = &ops[i];
        uint32_t k = o->pad[0];
        if (!k || k > n || o->op != TG_VEC_FILL || o->paint != TG_VEC_SOLID) continue;
        const float *e = v[k - 1];
        if (e[3] != 1.0f) continue;
        float a = e[2] < 0.0f ? 0.0f : e[2] > 1.0f ? 1.0f : e[2], dx = e[0], dy = e[1];
        for (int j = 0; j < 4; j++) o->p[j] *= a;
        if (dx == 0.0f && dy == 0.0f) continue;
        if (o->seg_off > ntab || (uint64_t)o->seg_n * 4 > ntab - o->seg_off) continue;
        float *sg = &tab[o->seg_off];
        for (uint32_t j = 0; j < o->seg_n * 2; j++) { sg[2 * j] += dx; sg[2 * j + 1] += dy; }
        float bx[4] = { o->box[0] + dx, o->box[1] + dy, o->box[2] + dx, o->box[3] + dy };
        if (bx[0] < 0) bx[0] = 0;
        if (bx[1] < 0) bx[1] = 0;
        if (bx[2] > (float)w) bx[2] = (float)w;
        if (bx[3] > (float)h) bx[3] = (float)h;
        memcpy(o->box, bx, sizeof bx);
    }
}
static uint64_t vec_values_hash(const TgVecOp *ops, uint32_t nops, const float (*v)[4], uint32_t n) {
    uint64_t vh = 1469598103934665603ull;
    uint32_t lastk = 0;
    for (uint32_t i = 0; i < nops; i++) {
        uint32_t k = ops[i].pad[0];
        if (!k || k > n || k == lastk) continue;
        lastk = k;
        vh = (vh ^ k) * 1099511628211ull;
        const unsigned char *b_ = (const unsigned char *)v[k - 1];
        for (size_t q = 0; q < 4 * sizeof(float); q++) vh = (vh ^ b_[q]) * 1099511628211ull;
    }
    return vh ? vh : 1;
}
static uint32_t sl_n(const Client *c, uint32_t f);
static bool props_read(Client *c, uint32_t f, float out[TG_SLOT_MAX][7], float vec[TG_SLOT_MAX][4], uint32_t *seq, uint32_t *active);

static bool gpu_trace(void);
static double stat_now(void);
static void upload_image_vec(Client *c, const uint8_t *m, uint32_t len) {
    TgImage t;
    TgVec v;
    double vt0_ = stat_now();
    if (!gpu_vec_parse(m, len, &c->ns, &t, &v)) {
        fprintf(stderr, "[gpu] tab %u: malformed vector image (%u bytes", c->tab, len);
        if (len >= 28) {
            uint32_t h_[7];
            memcpy(h_, m, sizeof h_);
            fprintf(stderr, ": id %u, %ux%u, %u ops, %u floats, %u layers, %u clips", h_[0], h_[1], h_[2], h_[3], h_[4], h_[5], h_[6]);
        }
        fprintf(stderr, ")\n");
        return;
    }
    Res *r = &c->images[t.id];
    static uint8_t placeholder;
    GpuPixels cur = { r->p.px ? r->p.px : r->drawn && r->tex ? &placeholder : NULL, r->p.w, r->p.h };
    int plan = gpu_upload_plan(&c->ns.image[t.id], &c->bytes, &cur, t.width, t.height, 4, false);
    if (plan == GPU_UP_DROP) { if (gpu_trace()) fprintf(stderr, "[gpu] vector image %u dropped: tab at %llu bytes\n", t.id, (unsigned long long)c->bytes); return; }
    if (plan == GPU_UP_NEW) {
        res_free(r);
        r->p.w = t.width;
        r->p.h = t.height;
        c->bytes += (uint64_t)t.width * t.height * 4;
    }
    r->drawn = true;
    c->ns.image[t.id] = 0;
    if (gpu_trace()) fprintf(stderr, "[gpu] vector image %u: %ux%u, %u ops, %u floats, %u layers\n", t.id, t.width, t.height, v.nops, v.ntab, v.nlayers);
    /* (out of the message, aligned) */
    static uint32_t (*layers)[2];
    static TgVecOp *ops;
    static float *tab;
    static uint32_t ops_cap, tab_cap;
    if (!layers && !(layers = (uint32_t (*)[2])malloc(TG_VEC_MAX_LAYERS * sizeof(*layers)))) return;
    if (v.nops > ops_cap) {
        TgVecOp *no = (TgVecOp *)realloc(ops, (size_t)v.nops * sizeof(TgVecOp));
        if (!no) return;
        ops = no;
        ops_cap = v.nops;
    }
    if (v.ntab > tab_cap) {
        float *nt = (float *)realloc(tab, (size_t)v.ntab * sizeof(float));
        if (!nt) return;
        tab = nt;
        tab_cap = v.ntab;
    }
    const uint8_t *p = m + TG_IMAGE_BYTES + TG_VEC_BYTES;
    memcpy(layers, p, (size_t)v.nlayers * 8);
    p += (size_t)v.nlayers * 8;
    memcpy(ops, p, (size_t)v.nops * TG_VEC_OP_BYTES);
    p += (size_t)v.nops * TG_VEC_OP_BYTES;
    if (v.ntab) memcpy(tab, p, (size_t)v.ntab * sizeof(float));
    if (!g_images) {
        g_atlases = (GpuTexture **)calloc(GPU_FONT_SLOTS, sizeof(*g_atlases));
        g_images = (GpuTexture **)calloc(GPU_MAX_IMAGES, sizeof(*g_images));
        if (!g_atlases || !g_images) return;
    }
    /* (one with slots' ops: kept as it came, at rest; made with the values the table has for the frame it comes
     * before, once, not at rest and again when that frame comes) */
    for (int q = 0; q < c->nvsi; q++)
        if (c->vsi[q].id == t.id) {
            free(c->vsi[q].layers); free(c->vsi[q].ops); free(c->vsi[q].tab);
            free(c->vsi[q].last_ops); free(c->vsi[q].last_tab);
            c->vsi[q] = c->vsi[--c->nvsi];
            break;
        }
    bool slotted_ = false;
    for (uint32_t i = 0; i < v.nops && !slotted_; i++) slotted_ = ops[i].pad[0] != 0;
    if (slotted_ && c->nvsi < 8) {
        struct VecSlotImg *e = &c->vsi[c->nvsi];
        e->layers = (uint32_t (*)[2])malloc((size_t)(v.nlayers ? v.nlayers : 1) * 8);
        e->ops = (TgVecOp *)malloc((size_t)v.nops * sizeof(TgVecOp));
        e->tab = (float *)malloc((size_t)(v.ntab ? v.ntab : 1) * sizeof(float));
        if (e->layers && e->ops && e->tab) {
            memcpy(e->layers, layers, (size_t)v.nlayers * 8);
            memcpy(e->ops, ops, (size_t)v.nops * sizeof(TgVecOp));
            if (v.ntab) memcpy(e->tab, tab, (size_t)v.ntab * sizeof(float));
            e->id = t.id; e->w = t.width; e->h = t.height;
            e->nlayers = v.nlayers; e->nclips = v.nclips; e->nops = v.nops; e->ntab = v.ntab;
            e->tex = NULL;
            e->vh = 0;
            e->made_at = 0.0;
            e->last_ops = NULL;
            e->last_tab = NULL;
            e->dmg[0] = e->dmg[2] = 0;
            c->nvsi++;
        } else { free(e->layers); free(e->ops); free(e->tab); }
    }
    struct VecSlotImg *kept_ = slotted_ && c->nvsi && c->vsi[c->nvsi - 1].id == t.id ? &c->vsi[c->nvsi - 1] : NULL;
    if (kept_ && c->sl_latest) {
        float sm_[TG_SLOT_MAX][7], sv_[TG_SLOT_MAX][4];
        uint32_t seq_ = 0, act_ = 0, sn_ = sl_n(c, c->sl_latest);
        if (sn_ && props_read(c, c->sl_latest, sm_, sv_, &seq_, &act_)) {
            vec_apply_values(ops, v.nops, tab, v.ntab, (const float (*)[4])sv_, sn_, t.width, t.height);
            kept_->vh = vec_values_hash(kept_->ops, kept_->nops, (const float (*)[4])sv_, sn_);
        }
    }
    double vt1_ = stat_now();
    if (c->nlazy) {
        int k_ = lazy_find(c, t.id);
        if (k_ >= 0) lazy_drop(c, k_);   /* (made again: what it was is gone) */
        for (uint32_t k = 0; k < v.nops && c->nlazy; k++) if (ops[k].paint == TG_VEC_TEXTURE && ops[k].src < GPU_MAX_IMAGES) lazy_one(c, ops[k].src);
    }
    for (int i = 0; i < GPU_MAX_IMAGES; i++) g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
    double vt2_ = stat_now();
    static int lazy_on = -1;
    if (lazy_on < 0) { const char *e_ = getenv("CYBER_VEC_LAZY"); lazy_on = !e_ || e_[0] != '0'; }
    if (lazy_on && !slotted_ && v.nlayers == 1 && v.nops >= 256 && (uint64_t)t.width * t.height >= (1u << 20) && c->nlazy < 4 &&
        layers[0][0] == t.width && layers[0][1] == t.height) {
        struct LazyVec *e = &c->lazy[c->nlazy];
        memset(e, 0, sizeof(*e));
        e->tx = (t.width + LAZY_TILE - 1) / LAZY_TILE;
        e->ty = (t.height + LAZY_TILE - 1) / LAZY_TILE;
        e->ops = (TgVecOp *)malloc((size_t)v.nops * sizeof(TgVecOp));
        e->tab = (float *)malloc((size_t)(v.ntab ? v.ntab : 1) * sizeof(float));
        e->done = (uint8_t *)calloc((size_t)e->tx * e->ty, 1);
        if (e->ops && e->tab && e->done) {
            memcpy(e->ops, ops, (size_t)v.nops * sizeof(TgVecOp));
            if (v.ntab) memcpy(e->tab, tab, (size_t)v.ntab * sizeof(float));
            e->id = t.id; e->w = t.width; e->h = t.height; e->nops = v.nops; e->ntab = v.ntab; e->nclips = v.nclips;
            e->layer[0] = t.width; e->layer[1] = t.height;
            e->left = e->tx * e->ty;
            c->nlazy++;
            /* (no texture until a part is drawn: what was there is dropped, a part made empty first) */
            if (r->tex && g_be->texture_free) { g_be->texture_free(r->tex); r->tex = NULL; }
            c->ns.image[t.id] = 1;
            c->images_changed = true; img_changed(c, t.id);
            if (gpu_trace()) fprintf(stderr, "[gpu] vector image %u kept to draw where used (%ux%u tiles)\n", t.id, e->tx, e->ty);
            return;
        }
        free(e->ops); free(e->tab); free(e->done);
    }
    if (!g_be->texture_vec(&r->tex, t.width, t.height, (const uint32_t (*)[2])layers, v.nlayers, v.nclips, ops, v.nops, tab, v.ntab, g_images, NULL)) return;
    if (gpu_trace() && stat_now() - vt0_ > 5.0) fprintf(stderr, "[gpu] vector image %u: parse and copy %.1f, images %.1f, made %.1f ms\n", t.id, vt1_ - vt0_, vt2_ - vt1_, stat_now() - vt2_);
    c->ns.image[t.id] = 1;
    c->images_changed = true; img_changed(c, t.id);
    if (kept_) kept_->tex = r->tex;
}

/* The slots' vector images the kept list draws, made again where the table's values m (n of them) have
 * their ops: each op's outline moved by its element's translation in its parent's user space (that space's
 * matrix in the table), its color faded.  Only those whose slots moved since old (NULL: all).  Whether any. */
static bool aff_inv(float *o, const float *m);
static void aff_mul(float *o, const float *a, const float *b);
static double stat_now(void);
static bool gpu_trace(void);
static bool vec_slots_apply(Client *c, const float (*m)[4], uint32_t n, const float (*old)[4]) {
    bool any = false;
    for (int q = 0; q < c->nvsi; q++) c->vsi[q].remade = false;
    for (int q = 0; q < c->nvsi; q++) {
        struct VecSlotImg *e = &c->vsi[q];
        Res *r = &c->images[e->id];
        if (!c->ns.image[e->id] || r->tex != e->tex || r->p.w != e->w || r->p.h != e->h) continue;
        bool used = false;
        for (int i = 0; i < c->kept.count && !used; i++)
            used = c->kept.cmds[i].type == DL_IMAGE && c->kept.cmds[i].u.image.image_handle == (int)e->id;
        if (!used) continue;
        /* (made again only when its ops' values differ from those it was last made with) */
        (void)old;
        uint64_t vh = vec_values_hash(e->ops, e->nops, m, n);
        if (vh == e->vh) continue;
        /* (made again 30 times a second at most: a whole image each time, ~6 ms for github's 1280 x 840 one) */
        double now_ = stat_now();
        if (e->made_at && now_ - e->made_at < 33.0) continue;
        e->made_at = now_;
        e->vh = vh;
        static TgVecOp *ops;
        static float *tab;
        static uint32_t ocap, tcap;
        if (e->nops > ocap) { TgVecOp *no = (TgVecOp *)realloc(ops, (size_t)e->nops * sizeof(*no)); if (!no) continue; ops = no; ocap = e->nops; }
        if (e->ntab > tcap) { float *nt = (float *)realloc(tab, (size_t)e->ntab * sizeof(float)); if (!nt) continue; tab = nt; tcap = e->ntab; }
        memcpy(ops, e->ops, (size_t)e->nops * sizeof(TgVecOp));
        if (e->ntab) memcpy(tab, e->tab, (size_t)e->ntab * sizeof(float));
        vec_apply_values(ops, e->nops, tab, e->ntab, m, n, e->w, e->h);
        /* (only where the ops whose values changed were and are now: the rest of the image as it was.  An
         * op of a slot's changes only itself and its outline's points in the table; anything else changed: all) */
        static int part_env = -1;
        if (part_env < 0) { const char *pe_ = getenv("CYBER_VEC_PART"); part_env = !(pe_ && pe_[0] == '0'); }
        float d[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
        bool whole = !part_env || !e->last_ops || !e->last_tab || e->nlayers != 1;
        for (uint32_t k = 0; k < e->nops && !whole; k++) {
            const TgVecOp *a = &ops[k], *b = &e->last_ops[k];
            bool seg_ok = a->seg_off <= e->ntab && (uint64_t)a->seg_n * 4 <= e->ntab - a->seg_off;
            if (!a->pad[0]) { if (memcmp(a, b, sizeof(*a))) whole = true; continue; }
            if (!memcmp(a, b, sizeof(*a)) && (!seg_ok || !memcmp(&tab[a->seg_off], &e->last_tab[a->seg_off], (size_t)a->seg_n * 4 * sizeof(float)))) continue;
            if (a->op != TG_VEC_FILL) { whole = true; continue; }
            const float *bx[2] = { a->box, b->box };
            for (int u = 0; u < 2; u++) {
                if (bx[u][0] < d[0]) d[0] = bx[u][0];
                if (bx[u][1] < d[1]) d[1] = bx[u][1];
                if (bx[u][2] > d[2]) d[2] = bx[u][2];
                if (bx[u][3] > d[3]) d[3] = bx[u][3];
            }
        }
        int32_t R[4] = { 0, 0, (int32_t)e->w, (int32_t)e->h };
        if (!whole) {
            R[0] = (int32_t)floorf(d[0]) - 2; R[1] = (int32_t)floorf(d[1]) - 2;
            R[2] = (int32_t)ceilf(d[2]) + 2; R[3] = (int32_t)ceilf(d[3]) + 2;
            if (R[0] < 0) R[0] = 0;
            if (R[1] < 0) R[1] = 0;
            if (R[2] > (int32_t)e->w) R[2] = (int32_t)e->w;
            if (R[3] > (int32_t)e->h) R[3] = (int32_t)e->h;
            if (R[2] <= R[0] || R[3] <= R[1]) continue;   /* (nothing it draws changed) */
        }
        for (uint32_t k = 0; k < e->nops && c->nlazy; k++) if (e->ops[k].paint == TG_VEC_TEXTURE && e->ops[k].src < GPU_MAX_IMAGES) lazy_one(c, e->ops[k].src);
        for (int i = 0; i < GPU_MAX_IMAGES; i++) g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
        if (g_be->texture_vec(&r->tex, e->w, e->h, (const uint32_t (*)[2])e->layers, e->nlayers, e->nclips, ops, e->nops, tab, e->ntab, g_images, whole ? NULL : R)) {
            if (r->tex != e->tex) whole = true;
            e->tex = r->tex;
            any = true;
            e->remade = true;
            if (!e->last_ops) e->last_ops = (TgVecOp *)malloc((size_t)e->nops * sizeof(TgVecOp));
            if (!e->last_tab) e->last_tab = (float *)malloc((size_t)(e->ntab ? e->ntab : 1) * sizeof(float));
            if (e->last_ops) memcpy(e->last_ops, ops, (size_t)e->nops * sizeof(TgVecOp));
            if (e->last_tab && e->ntab) memcpy(e->last_tab, tab, (size_t)e->ntab * sizeof(float));
            if (whole) e->dmg[0] = e->dmg[2] = 0;
            else memcpy(e->dmg, R, sizeof(R));
        } else {
            free(e->last_ops); e->last_ops = NULL;
        }
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f vector image %u remade (%ux%u, %u ops, %u layers, %u clips) %d,%d-%d,%d: %.1f ms\n", now_, e->id, e->w, e->h, e->nops, e->nlayers, e->nclips,
                                 R[0], R[1], R[2], R[3], stat_now() - now_);
    }
    return any;
}

/* TG_READ: an image's pixels back to the tab (GT_PIXELS), straight RGBA;
 * none (width 0) for one it doesn't have.  (The tab's own image, its own
 * pixels: what the page may read of them is the tab's to decide.) */
static void read_image(Client *c, const uint8_t *m, uint32_t len) {
    TgRead q;
    if (!gpu_read_parse(m, len, &q)) {
        fprintf(stderr, "[gpu] tab %u: malformed read (%u bytes)\n", c->tab, len);
        return;
    }
    GtPixels g = { q.req, q.id, 0, 0 };
    Res *r = &c->images[q.id];
    uint8_t *px = NULL;
    if (c->ns.image[q.id] && r->tex && r->p.w > 0 && r->p.h > 0) {
        size_t cap = (size_t)r->p.w * r->p.h * 4;
        px = (uint8_t *)malloc(cap);
        uint32_t w = 0, h = 0;
        if (px && g_be->texture_read(r->tex, px, cap, &w, &h)) { g.width = w; g.height = h; }
    }
    big_send(&c->chan, GT_PIXELS, &g, sizeof(g), px, g.width * g.height * 4, NULL, 0, 5000);
    free(px);
}

/* TG_CANVAS: what a tab's 2D canvases drew (gpu_canvas_parse checked the
 * message's shape and every id in it; the backend the rest).  A target below
 * TG_CAN_PRIVATE is one of the tab's images: a canvas the page shows, drawn
 * and read back as any image; made, replaced or dropped here, its Res says
 * so after.  The tab's resources count its canvases' too: a tab past
 * GPU_CLIENT_BYTES loses its own targets. */
static GpuTexture **g_ct;
static void canvas_draw(Client *c, const uint8_t *m, uint32_t len) {
    TgCanvas cv;
    if (!gpu_canvas_parse(m, len, &cv)) {
        fprintf(stderr, "[gpu] tab %u: malformed canvas drawing (%u bytes)\n", c->tab, len);
        return;
    }
    if (!g_be->canvas_run || !g_be->texture_size) return;
    if (!c->ctex && !(c->ctex = (GpuTexture **)calloc(CAN_OWN, sizeof(*c->ctex)))) return;
    if (!g_ct && !(g_ct = (GpuTexture **)calloc(TG_CAN_MAX_TARGETS, sizeof(*g_ct)))) return;
    if (!g_images) {
        g_atlases = (GpuTexture **)calloc(GPU_FONT_SLOTS, sizeof(*g_atlases));
        g_images = (GpuTexture **)calloc(GPU_MAX_IMAGES, sizeof(*g_images));
        if (!g_atlases || !g_images) return;
    }
    /* (out of the message, aligned) */
    static TgCanOp *ops;
    static float *tab;
    static uint32_t ops_cap, tab_cap;
    if (cv.nops > ops_cap) {
        TgCanOp *no = (TgCanOp *)realloc(ops, (size_t)cv.nops * sizeof(TgCanOp));
        if (!no) return;
        ops = no;
        ops_cap = cv.nops;
    }
    if (cv.ntab > tab_cap) {
        float *nt = (float *)realloc(tab, (size_t)cv.ntab * sizeof(float));
        if (!nt) return;
        tab = nt;
        tab_cap = cv.ntab;
    }
    const uint8_t *p = m + TG_CANVAS_BYTES;
    memcpy(ops, p, (size_t)cv.nops * TG_CAN_OP_BYTES);
    p += (size_t)cv.nops * TG_CAN_OP_BYTES;
    if (cv.ntab) memcpy(tab, p, (size_t)cv.ntab * sizeof(float));
    p += (size_t)cv.ntab * sizeof(float);
    /* (what its bitmaps made here may take: past the tab's limit, none of it drawn) */
    uint64_t more = 0;
    for (uint32_t k = 0; k < cv.nops; k++)
        if ((ops[k].op == TG_CAN_RESET || ops[k].op == TG_CAN_COPY) && ops[k].w <= 16384 && ops[k].h <= 16384)
            more += (uint64_t)ops[k].w * ops[k].h * 4;
    if (c->bytes + c->can_bytes + more > GPU_CLIENT_BYTES + (GPU_CLIENT_BYTES >> 1)) {
        fprintf(stderr, "[gpu] tab %u: over its %llu MB for resources, canvas drawing dropped\n", c->tab, GPU_CLIENT_BYTES >> 20);
        return;
    }
    for (uint32_t k = 0; k < cv.nops && c->nlazy; k++) {
        if ((ops[k].op == TG_CAN_FILL && ops[k].paint == 4) || ops[k].op == TG_CAN_COPY || ops[k].op == TG_CAN_LAYER_END) lazy_one(c, ops[k].src);
        if (ops[k].flags & TG_CAN_TWIN) lazy_one(c, ops[k].src2);
    }
    for (int i = 0; i < GPU_MAX_IMAGES; i++) {
        g_ct[i] = c->images[i].tex;
        g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
    }
    memcpy(g_ct + TG_CAN_PRIVATE, c->ctex, CAN_OWN * sizeof(*g_ct));
    if (!g_be->canvas_run(ops, cv.nops, tab, cv.ntab, p, cv.nbytes, g_ct, g_images))
        fprintf(stderr, "[gpu] tab %u: canvas drawing failed\n", c->tab);
    /* (the tab's images the drawing made, replaced or dropped: their Res so) */
    for (int i = 0; i < GPU_MAX_IMAGES; i++) {
        Res *r = &c->images[i];
        if (g_ct[i] == r->tex) continue;
        uint64_t old = r->tex || r->p.px ? (uint64_t)r->p.w * r->p.h * 4 : 0;
        c->bytes -= old < c->bytes ? old : c->bytes;
        free(r->p.px);              /* (its texture the backend's to have freed) */
        memset(r, 0, sizeof(*r));
        c->ns.image[i] = 0;
        if (g_ct[i]) {
            uint32_t w = 0, h = 0;
            g_be->texture_size(g_ct[i], &w, &h);
            r->tex = g_ct[i];
            r->drawn = true;
            r->p.w = w;
            r->p.h = h;
            c->bytes += (uint64_t)w * h * 4;
            c->ns.image[i] = 1;
        }
    }
    uint64_t own = 0;
    for (uint32_t i = 0; i < CAN_OWN; i++) {
        GpuTexture *t = g_ct[TG_CAN_PRIVATE + i];
        c->ctex[i] = t;
        if (t) {
            uint32_t w = 0, h = 0;
            g_be->texture_size(t, &w, &h);
            own += (uint64_t)w * h * 4;
        }
    }
    c->can_bytes = own;
    if (c->bytes + c->can_bytes > GPU_CLIENT_BYTES + (GPU_CLIENT_BYTES >> 1)) {
        fprintf(stderr, "[gpu] tab %u: over its %llu MB for resources, its canvases' layers dropped\n", c->tab, GPU_CLIENT_BYTES >> 20);
        for (uint32_t i = 0; i < CAN_OWN; i++)
            if (c->ctex[i]) { g_be->texture_free(c->ctex[i]); c->ctex[i] = NULL; }
        c->can_bytes = 0;
    }
    c->images_changed = true; c->other_changed = true;
}

/* TG_IMAGE: an image, new or replaced, the same way. */
static void upload_image(Client *c, const uint8_t *m, uint32_t len) {
    TgImage t;
    if (!gpu_image_parse(m, len, &t)) return;
    Res *r = &c->images[t.id];
    if (r->drawn) {   /* (a drawn one, or one only in its texture, replaced by pixels: its texture goes) */
        uint64_t old = (uint64_t)r->p.w * r->p.h * 4;
        c->bytes -= old < c->bytes ? old : c->bytes;
        res_free(r);
    }
    int plan = gpu_upload_plan(&c->ns.image[t.id], &c->bytes, &r->p, t.width, t.height, 4, false);
    if (plan == GPU_UP_DROP) {
        fprintf(stderr, "[gpu] tab %u: over its %llu MB for resources, image %u dropped\n", c->tab,
                GPU_CLIENT_BYTES >> 20, t.id);
        return;
    }
    if (plan == GPU_UP_NEW) res_new(c, r, t.width, t.height, 4);
    if (!gpu_image_put(&c->ns, &r->p, &t, m, len)) return;
    if (r->tex) {
        g_be->texture_update(r->tex, 0, t.height, r->p.px);
        /* (in its texture now, which draws and reads it back: the copy here goes,
         * as a drawn one has none; its size stays counted) */
        free(r->p.px);
        r->p.px = NULL;
        r->drawn = true;
    }
    c->images_changed = true; img_changed(c, t.id);
}

/* TG_IMAGE_SHM: as TG_IMAGE, its pixels in the channel's transfer arena. The
 * message is a copy (the ring's), checked once; the pixels are the tab's to
 * rewrite while they are read, which makes only its own image wrong: they
 * are taken as data, into the texture (or the CPU copy), nothing parsed. */
/* (the video frame the GPU still reads from the arena: once it has (wait: until it has), the arena's mark
 * past it) */
static bool gpu_trace(void);
static void host_settle(Client *c, bool wait) {
    if (!c->host_pend || !g_be->host_poll || !g_be->host_poll(wait)) return;
    chan_arena_set_done(&c->chan, c->host_pend_end);
    c->host_pend = false;
}

static void upload_image_shm(Client *c, const uint8_t *m, uint32_t len) {
    TgImageShm s;
    if (len != sizeof(s)) return;
    memcpy(&s, m, sizeof(s));
    if (gpu_trace()) fprintf(stderr, "[gpu] shm image %u: %ux%u%s%s\n", s.id, s.width, s.height, s.flags & TG_SHM_OPAQUE ? " opaque" : "", c->images[s.id < GPU_MAX_IMAGES ? s.id : 0].drawn ? " (replaces)" : "");
    uint32_t asz = 0;
    const uint8_t *ar = chan_arena(&c->chan, &asz);
    uint64_t bytes = (uint64_t)s.width * s.height * 4;
    if (!ar || s.id >= GPU_MAX_IMAGES || s.width == 0 || s.height == 0 || s.width > GPU_IMAGE_MAX || s.height > GPU_IMAGE_MAX ||
        (uint64_t)s.at + bytes > asz)
        return;
    TgImage t = { s.id, s.width, s.height };
    Res *r = &c->images[t.id];
    /* (a video's next frame, the size of the last: its texture kept, no new one made (each texture freed
     * waited for the device to idle); copied by the GPU from the arena, imported once, as HarmonyOS's render
     * service draws from the buffer its app's decoder filled) */
    if ((s.flags & TG_SHM_OPAQUE) && r->drawn && r->tex && r->p.w == t.width && r->p.h == t.height && c->ns.image[t.id]) {
        if (!c->host_tried && g_be->host_import) { c->host_tried = true; c->host = g_be->host_import(ar, asz); }
        bool done_ = c->host && g_be->texture_update_host && g_be->texture_update_host(r->tex, c->host, s.at, t.height);
        if (done_) {
            /* (the GPU reads it after this returns: the arena's mark moves past it once it has, the frame
             * before's now, this one's later; host_poll) */
            if (c->host_pend) chan_arena_set_done(&c->chan, c->host_pend_end);
            c->host_pend = true;
            c->host_pend_end = s.end;
        } else {
            g_be->texture_update(r->tex, 0, t.height, ar + s.at);
            host_settle(c, true);
            chan_arena_set_done(&c->chan, s.end);
        }
        /* (not images_changed: that drew the next frame's window whole; TG_REDRAW_IMAGE follows, drawing where it shows) */
        return;
    }
    /* (a canvas's next frame, the size of the last, alpha and all: into its texture (its mipmaps premultiplied
     * there), the arena's mark past it once the frames before are taken; TG_REDRAW_IMAGE follows) */
    if ((s.flags & TG_SHM_REDRAWN) && r->drawn && r->tex && r->p.w == t.width && r->p.h == t.height && c->ns.image[t.id]) {
        g_be->texture_update(r->tex, 0, t.height, ar + s.at);
        host_settle(c, true);
        chan_arena_set_done(&c->chan, s.end);
        return;
    }
    if (r->drawn) {
        uint64_t old = (uint64_t)r->p.w * r->p.h * 4;
        c->bytes -= old < c->bytes ? old : c->bytes;
        res_free(r);
    }
    int plan = gpu_upload_plan(&c->ns.image[t.id], &c->bytes, &r->p, t.width, t.height, 4, false);
    if (plan == GPU_UP_DROP) {
        fprintf(stderr, "[gpu] tab %u: over its %llu MB for resources, image %u dropped\n", c->tab,
                GPU_CLIENT_BYTES >> 20, t.id);
        host_settle(c, true);
        chan_arena_set_done(&c->chan, s.end);
        return;
    }
    if (plan == GPU_UP_NEW) res_new(c, r, t.width, t.height, 4);
    if (r->tex) {
        /* (from the arena into the texture's upload: no copy of it here) */
        g_be->texture_update(r->tex, 0, t.height, ar + s.at);
        free(r->p.px);
        r->p.px = NULL;
        r->drawn = true;
        c->ns.image[t.id] = 1;
    } else if (r->p.px && r->p.w == t.width && r->p.h == t.height) {
        memcpy(r->p.px, ar + s.at, (size_t)bytes);
        c->ns.image[t.id] = 1;
    }
    host_settle(c, true);
    chan_arena_set_done(&c->chan, s.end);   /* (taken: the tab may reuse them) */
    c->images_changed = true; img_changed(c, t.id);
}

/* TG_IMAGE_YUV: a video's frame as its YUV planes in the arena, made RGB by the GPU into the image's texture
 * (the tab neither converts nor sends 4 bytes a pixel).  The planes are the tab's to rewrite while they are
 * read, as TG_IMAGE_SHM's pixels: only this image wrong then. */
static void upload_image_yuv(Client *c, const uint8_t *m, uint32_t len) {
    TgImageYuv y;
    if (len != sizeof(y) || !g_be->texture_yuv) return;
    memcpy(&y, m, sizeof(y));
    uint32_t asz = 0, pb = 0;
    const uint8_t *ar = chan_arena(&c->chan, &asz);
    uint8_t *pool = chan_pool(&c->chan, &pb);
    if (!ar || y.id >= GPU_MAX_IMAGES || y.width == 0 || y.height == 0 || y.width > GPU_IMAGE_MAX || y.height > GPU_IMAGE_MAX)
        return;
    /* (the planes inside what they name: the arena from at, or the pool's committed start; strides in reach) */
    uint64_t cw = (y.width + 1) / 2, ch = (y.height + 1) / 2;
    uint64_t pw[3] = { y.width, cw, cw }, ph[3] = { y.height, ch, ch };
    uint64_t lim = y.pool ? y.pool : asz, base = y.pool ? 0 : y.at;
    if (y.pool && (!pool || y.pool > pb || y.pool % 65536u)) return;
    for (int p = 0; p < 3; p++)
        if (y.stride[p] < pw[p] || y.stride[p] > 4 * GPU_IMAGE_MAX || base + y.off[p] + y.stride[p] * (ph[p] - 1) + pw[p] > lim) return;
    /* (a pool frame: its pages committed, seen once (a section's pages stay so), and imported) */
    if (y.pool && y.pool > c->pool_ok) {
        if (!chan_pool_committed(&c->chan, 0, y.pool)) {
            fprintf(stderr, "[gpu] tab %u: a video frame in its pool's uncommitted pages\n", c->tab);
            return;
        }
        c->pool_ok = y.pool;
    }
    if (y.pool && g_be->host_import && c->pool_host_bytes < y.pool) {
        if (c->pool_host) { host_settle(c, true); g_be->host_free(c->pool_host); }
        c->pool_host = g_be->host_import(pool, y.pool);
        c->pool_host_bytes = c->pool_host ? y.pool : 0;
    }
    Res *r = &c->images[y.id];
    static uint8_t placeholder;
    GpuPixels cur = { r->p.px ? r->p.px : r->drawn && r->tex ? &placeholder : NULL, r->p.w, r->p.h };
    int plan = gpu_upload_plan(&c->ns.image[y.id], &c->bytes, &cur, y.width, y.height, 4, false);
    if (plan == GPU_UP_DROP) {
        host_settle(c, true);
        chan_arena_set_done(&c->chan, y.end);
        return;
    }
    if (plan == GPU_UP_NEW) {
        res_free(r);
        r->p.w = y.width;
        r->p.h = y.height;
        c->bytes += (uint64_t)y.width * y.height * 4;
    }
    free(r->p.px);
    r->p.px = NULL;
    if (!c->host_tried && g_be->host_import) { c->host_tried = true; c->host = g_be->host_import(ar, asz); }
    GpuTexture *was = r->tex;
    void *hb = y.pool ? c->pool_host : c->host;
    const uint8_t *cpu = y.pool ? pool : ar + y.at;
    bool done_ = hb && g_be->texture_yuv(&r->tex, y.width, y.height, hb, y.pool ? 0 : y.at, y.off, y.stride, NULL, y.m);
    if (done_) {
        /* (the GPU reads the planes after this returns: the arena's mark past them once it has, host_poll) */
        if (c->host_pend) chan_arena_set_done(&c->chan, c->host_pend_end);
        c->host_pend = true;
        c->host_pend_end = y.end;
    } else {
        host_settle(c, true);
        done_ = g_be->texture_yuv(&r->tex, y.width, y.height, NULL, 0, y.off, y.stride, cpu, y.m);
        chan_arena_set_done(&c->chan, y.end);
    }
    if (!done_) {
        if (!r->tex) c->ns.image[y.id] = 0;
        return;
    }
    r->drawn = true;
    c->ns.image[y.id] = 1;
    /* (a texture new or made again: what draws it, anew; else TG_REDRAW_IMAGE follows, drawing where it shows) */
    if (r->tex != was) { c->images_changed = true; img_changed(c, y.id); }
}

/* ---- frames -------------------------------------------------------------------- */

static float len_px(int32_t v) { return (float)v / (float)WIRE_UNIT; }
static float unit(uint16_t v) { return (float)v / 65535.0f; }
static float uvf(uint32_t v) { return (float)((double)v / WIRE_UV_ONE); }

/* The decoded records as the rasterizers' DisplayList. */
static void to_display_list(const WireCmd *cmds, uint32_t n, const WireMask *masks, uint32_t nm, DisplayList *dl) {
    uint32_t o_ = 0;
    unsigned char slot_ = 0;
    for (uint32_t i = 0; i < n; i++) {
        const WireCmd *w = &cmds[i];
        if (w->type == WIRE_SLOT) { slot_ = (unsigned char)w->ref; continue; }   /* (marks those after it) */
        DisplayListCmd *c = &dl->cmds[o_++];
        memset(c, 0, sizeof(*c));
        c->slot = slot_;
        c->type = (DisplayListCmdType)w->type;
        c->x = len_px(w->x);
        c->y = len_px(w->y);
        c->w = len_px(w->w);
        c->h = len_px(w->h);
        c->r = unit(w->r);
        c->g = unit(w->g);
        c->b = unit(w->b);
        c->a = unit(w->a);
        switch (w->type) {
        case WIRE_BORDER:
            c->u.border.x = c->x;
            c->u.border.y = c->y;
            c->u.border.w = c->w;
            c->u.border.h = c->h;
            c->u.border.thickness = len_px(w->thickness);
            break;
        case WIRE_GLYPH:
            c->u.glyph.font_slot = (uint8_t)w->ref;
            c->u.glyph.rot = (uint8_t)(w->ref >> 8 & 3);
            c->u.glyph.u0 = uvf(w->u0);
            c->u.glyph.v0 = uvf(w->v0);
            c->u.glyph.u1 = uvf(w->u1);
            c->u.glyph.v1 = uvf(w->v1);
            break;
        case WIRE_IMAGE:
            c->u.image.image_handle = (int)w->ref;
            c->u.image.u0 = uvf(w->u0);
            c->u.image.v0 = uvf(w->v0);
            c->u.image.u1 = uvf(w->u1);
            c->u.image.v1 = uvf(w->v1);
            break;
        case WIRE_MASK_BEGIN:
        case WIRE_SHADOW:
            c->u.mask_index = (int)w->ref;
            break;
        case WIRE_XFORM:
            c->u.xf[0] = uvf(w->u0) * 256.0f - 128.0f;
            c->u.xf[1] = uvf(w->v0) * 256.0f - 128.0f;
            c->u.xf[2] = uvf(w->u1) * 256.0f - 128.0f;
            c->u.xf[3] = uvf(w->v1) * 256.0f - 128.0f;
            c->u.xf[4] = c->x;
            c->u.xf[5] = c->y;
            c->x = c->y = c->w = c->h = 0.0f;
            break;
        default:
            break;
        }
    }
    for (uint32_t i = 0; i < nm; i++) {
        const WireMask *w = &masks[i];
        DisplayMask *m = &dl->masks[i];
        memset(m, 0, sizeof(*m));
        m->kind = (int)w->kind;
        m->image_handle = w->image == GPU_NO_IMAGE ? -1 : (int)w->image;
        m->x = len_px(w->x);
        m->y = len_px(w->y);
        m->w = len_px(w->w);
        m->h = len_px(w->h);
        m->ix = len_px(w->ix);
        m->iy = len_px(w->iy);
        m->iw = len_px(w->iw);
        m->ih = len_px(w->ih);
        m->repeat = (int)w->repeat;
        m->angle_deg = len_px(w->angle);
        m->nstops = (int)w->nstops;
        for (int k = 0; k < WIRE_MASK_STOPS && k < DL_MASK_STOPS; k++) {
            m->stop_pos[k] = unit(w->stop_pos[k]);
            m->stop_alpha[k] = unit(w->stop_alpha[k]);
        }
        for (int k = 0; k < 4; k++) {
            m->rx[k] = len_px(w->rx[k]);
            m->ry[k] = len_px(w->ry[k]);
            m->border[k] = len_px(w->border[k]);
            m->ex_rx[k] = len_px(w->ex_rx[k]);
            m->ex_ry[k] = len_px(w->ex_ry[k]);
        }
        m->blur = len_px(w->blur);
    }
    dl->count = (int)o_;
    dl->mask_count = (int)nm;
}

static Client *client_of(uint32_t tab);

/* How far ahead of its last frame c's smooth scroll has the viewport at
 * time t (ms): where the curve is, less where that frame was along it. */
static int64_t curve_ahead(const Client *c, double t) {
    if (!c->has_curve || !c->seen_valid) return 0;
    double d = sc_at(&c->curve, t) - (double)c->seen_cum;
    return d > GPU_MAX_LIST_H ? GPU_MAX_LIST_H : d < -GPU_MAX_LIST_H ? -GPU_MAX_LIST_H : (int64_t)llround(d);
}

/* The row of c's layer at the top of its viewport at time t: where its last
 * frame put the viewport, moved by the scrolls the tab hadn't seen
 * (gpu_input.c) and by its smooth scroll's curve, in the page. */
static int32_t layer_row(const Client *c, double t) {
    int64_t y = gpu_view_y(&c->at, c->scrolls, c->nscrolls);
    int64_t ahead = curve_ahead(c, t);
    if (ahead) {
        int64_t max = c->at.content_h > c->at.view_h ? (int64_t)c->at.content_h - c->at.view_h : 0;
        y += ahead;
        y = y < 0 ? 0 : y > max ? max : y;
    }
    int64_t r = y - (int64_t)c->at.origin_y;
    return r < -GPU_MAX_LIST_H ? -GPU_MAX_LIST_H : r > GPU_MAX_LIST_H ? GPU_MAX_LIST_H : (int32_t)r;
}

/* CYBER_TAB_CPU=1: where this process's time goes (wall ms, by kind of
 * work), printed when it quits. */
enum { ST_FRAME, ST_ATLAS, ST_IMAGE, ST_PRESENT, ST_SHOT, ST_N };
static double g_stat_ms[ST_N];
static unsigned g_stat_n[ST_N];
static double stat_now(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
static void stat_add(int k, double t0) { g_stat_ms[k] += stat_now() - t0; g_stat_n[k]++; }
/* CYBER_TRACE_STEPS=1: a timestamped line for each frame and present. */
static bool gpu_trace(void) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_TRACE_STEPS") ? 1 : 0;
    return on;
}
static void stat_print(void) {
    static const char *names[ST_N] = { "frames", "atlases", "images", "presents", "shots" };
    if (!getenv("CYBER_TAB_CPU")) return;
    for (int k = 0; k < ST_N; k++)
        fprintf(stderr, "[gpu] %s: %u, %.0f ms\n", names[k], g_stat_n[k], g_stat_ms[k]);
    fflush(stderr);
}

/* The row of c's layer a window h high shows now: scrolled ahead of the
 * tab, no further than its layer goes (what it hasn't drawn yet not shown
 * blank). */
static int32_t shown_row(const Client *c, uint32_t h, double t) {
    /* (in the window of the list drawn: no further than it, what it hasn't
     * drawn yet not shown blank) */
    int32_t row = layer_row(c, t) - c->ras_y;
    int64_t most = (int64_t)c->height - (int64_t)h;
    if (most < 0) most = 0;
    if (row > most) row = (int32_t)most;
    if (row < 0) row = 0;
    return row;
}

static void mark_dirty(uint32_t tab) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].hwnd && g_windows[i].tab == tab) g_windows[i].dirty = true;
}

/* What c shows over its layer now, at time t with its viewport at page row
 * view_y: its animations, each where its samples have it, then what stays
 * put; how many. */
static bool anim_table(Client *c, uint32_t f, float out[TG_ANIM_MAX][8]);
static uint32_t overlays(Client *c, double t, int64_t view_y_, GpuOverlay *ov, uint32_t cap) {
    uint32_t n = 0;
    /* (each layer where the tab's compositor thread has it for this frame's showing: the table) */
    static int sample_env = -1;
    if (sample_env < 0) { const char *e_ = getenv("CYBER_GPU_ANIM_SAMPLE"); sample_env = e_ && e_[0] == '1'; }
    float tv_[TG_ANIM_MAX][8];
    bool tab_ = !sample_env && anim_table(c, c->at.frame, tv_);
    /* (the page's animations, the fixed layer, then the animations in fixed boxes over it, where the
     * viewport was when they were drawn) */
    for (int pass = 0; pass < 2; pass++) {
    if (pass == 1 && c->layer_shown && n < cap) {
        GpuOverlay *o = &ov[n++];
        memset(o, 0, sizeof(*o));
        o->t = c->layer[c->layer_shown - 1];
        o->xf[0] = o->xf[3] = 1.0f;
        o->alpha = 1.0f;
        o->bf = c->layer_bf[c->layer_shown - 1];
        o->nbf = c->layer_nbf[c->layer_shown - 1];
    }
    for (int k = 0; k < TG_ANIM_MAX && n < cap; k++) {
        struct AnimLayer *L = &c->anims[c->anim_cur][k];
        if (!L->live || !L->t) continue;
        if ((L->a.fixed && c->layer_shown) != (pass == 1)) continue;
        int64_t view_y = pass ? (int64_t)L->a.fix_scroll : view_y_;
        if (L->a.pad == 1) {
            /* (a sticky group: as far as the viewport's scroll shown pushes it,
             * through its samples' points: (scroll, shift), flat past the ends) */
            float y = (float)view_y, d = L->s[0][1];
            if (y > L->s[0][0]) {
                d = L->s[L->a.n - 1][1];
                for (uint32_t j = 1; j < L->a.n; j++)
                    if (y <= L->s[j][0]) {
                        float w = L->s[j][0] - L->s[j - 1][0];
                        d = w > 0.0f ? L->s[j - 1][1] + (L->s[j][1] - L->s[j - 1][1]) * (y - L->s[j - 1][0]) / w : L->s[j][1];
                        break;
                    }
            }
            GpuOverlay *o = &ov[n++];
            memset(o, 0, sizeof(*o));
            o->t = L->t;
            o->xf[0] = o->xf[3] = 1.0f;
            o->xf[4] = (float)L->a.x;
            o->xf[5] = (float)L->a.y + d - (float)view_y;
            o->alpha = 1.0f;
            o->smooth = false;
            {
                static int dbg = -1;
                if (dbg < 0) dbg = getenv("CYBER_STICKY_DEBUG") ? 1 : 0;
                if (dbg) fprintf(stderr, "[sticky] %.1f k %d view %lld y %.2f\n", stat_now(), k, (long long)view_y, o->xf[5]);
            }
            continue;
        }
        if (!sample_env) {
            if (tab_ && tv_[k][7] == 1.0f) { memcpy(L->last, tv_[k], sizeof(L->last)); L->has_last = true; }
            if (!L->has_last) {
                float rest_[7] = { 1, 0, 0, 1, (float)L->a.x, (float)L->a.y, 1 };
                memcpy(L->last, rest_, sizeof(rest_));
            }
            GpuOverlay *o = &ov[n++];
            memset(o, 0, sizeof(*o));
            o->t = L->t;
            o->xf[0] = L->last[0]; o->xf[1] = L->last[1]; o->xf[2] = L->last[2]; o->xf[3] = L->last[3];
            o->xf[4] = L->last[4];
            o->xf[5] = L->last[5] - (float)view_y;
            o->alpha = L->last[6];
            o->smooth = true;
            continue;
        }
        double ph = fmod(t - L->a.t0, L->a.cycle_ms);
        if (ph < 0) ph += L->a.cycle_ms;
        double pos = ph / L->a.cycle_ms * L->a.n;
        uint32_t i0 = (uint32_t)pos % L->a.n, i1 = (i0 + 1) % L->a.n;
        float fr = (float)(pos - floor(pos)), m[7];
        for (int q = 0; q < 7; q++) m[q] = L->s[i0][q] + (L->s[i1][q] - L->s[i0][q]) * fr;
        /* (the layer's pixels to the page, where the animation has them then, to the window) */
        GpuOverlay *o = &ov[n++];
        memset(o, 0, sizeof(*o));
        o->t = L->t;
        o->xf[0] = m[0]; o->xf[1] = m[1]; o->xf[2] = m[2]; o->xf[3] = m[3];
        o->xf[4] = m[0] * (float)L->a.x + m[2] * (float)L->a.y + m[4];
        o->xf[5] = m[1] * (float)L->a.x + m[3] * (float)L->a.y + m[5] - (float)view_y;
        o->alpha = m[6] < 0 ? 0.0f : m[6] > 1 ? 1.0f : m[6];
        o->smooth = true;
    }
    }
    return n;
}

/* While the page scrolls ahead of the tab: the window drawn moved before
 * the viewport reaches its edge, the next one drawn into back a band at a
 * time (a sixth of it a frame), then the two swapped; true while one is
 * being drawn.  (As Chrome's compositor rasters the tiles a scroll is
 * coming to from the display list it has, whatever the page's thread is
 * doing.) */
static GpuTexture **g_atlases, **g_images;
static const DisplayList *window_list(const Client *c, int32_t dy, uint32_t h, uint32_t from);
static const DisplayList *slotted(Client *c, const DisplayList *wl, int32_t dy);
static int32_t window_top(const Client *c, int64_t y, uint32_t h, int dir);
/* (the textures c's lists name, by font slot and image id, for drawing one of its
 * lists: g_atlases and g_images hold whichever client's list was decoded last,
 * the browser's own UI page's included, so every draw of a kept list outside its
 * decode sets them again; drawn with another's, its text and images came out
 * blank, as theverge.com's did scrolled during load) */
static void bind_textures(Client *c) {
    if (!g_atlases) {
        g_atlases = (GpuTexture **)calloc(GPU_FONT_SLOTS, sizeof(*g_atlases));
        g_images = (GpuTexture **)calloc(GPU_MAX_IMAGES, sizeof(*g_images));
        if (!g_atlases || !g_images) { free(g_atlases); free(g_images); g_atlases = NULL; g_images = NULL; return; }
    }
    lazy_frame(c);
    for (int i = 0; i < GPU_FONT_SLOTS; i++) g_atlases[i] = c->ns.font[i] ? c->atlas[i].tex : NULL;
    for (int i = 0; i < GPU_MAX_IMAGES; i++) g_images[i] = c->ns.image[i] ? c->images[i].tex : NULL;
}

static bool raster_ahead(Client *c, double now) {
    { static int na_ = -1; if (na_ < 0) na_ = getenv("CYBER_NO_AHEAD") ? 1 : 0; if (na_) return false; }   /* (debug: no window drawn ahead) */
    if (!c->kept_ok || !c->target || !c->height || c->height >= c->at.height) return false;
    uint32_t wh = c->height, vh = c->at.view_h;
    int64_t at = layer_row(c, now);
    /* (where the scroll is going: its curve's end) */
    int64_t to = at;
    int dir = 0;
    if (c->has_curve && c->seen_valid) {
        int64_t max = c->at.content_h > c->at.view_h ? (int64_t)c->at.content_h - c->at.view_h : 0;
        int64_t y = gpu_view_y(&c->at, c->scrolls, c->nscrolls) + llround(c->curve.to - (double)c->seen_cum);
        y = y < 0 ? 0 : y > max ? max : y;
        to = y - (int64_t)c->at.origin_y;
        dir = to > at ? 1 : to < at ? -1 : 0;
    }
    if (!c->back_on) {
        int64_t lo = to < at ? to : at, hi = (to > at ? to : at) + vh;
        /* (a viewport to spare the way it is going; the other way, only what
         * is shown now) */
        int64_t margin = vh;
        bool at_top = c->ras_y == 0, at_end = c->ras_y + (int64_t)wh >= (int64_t)c->at.height;
        bool top_ok = at_top || lo >= c->ras_y + (dir < 0 ? margin : 0);
        bool bottom_ok = at_end || hi <= c->ras_y + (int64_t)wh - (dir > 0 ? margin : 0);
        if (top_ok && bottom_ok) return false;
        /* (the next: what is shown now in it, as much as it holds the way it goes) */
        int32_t ny = window_top(c, dir > 0 ? at : dir < 0 ? to : at, wh, dir);
        if (dir > 0 && ny > at) ny = (int32_t)at;
        if (dir < 0 && ny + (int64_t)wh < at + vh) ny = (int32_t)(at + vh - wh);
        if (ny < 0) ny = 0;
        if (ny == c->ras_y) return false;
        c->back_y = ny;
        c->back_done = 0;
        c->back_on = true;
    }
    if (!g_be->set_damage) { c->back_on = false; return false; }
    /* (about 600 rows a frame: a wide window's half was 5 ms, a frame lost each) */
    uint32_t band = wh / 6 + 1;
    if (band < 256) band = 256;
    /* (the band's records alone: the rest of the window's cost as much to pass over as to draw) */
    uint32_t bend = c->back_done + band > wh ? wh : c->back_done + band;
    const DisplayList *wl = window_list(c, c->back_y, bend, c->back_done);
    if (!wl) { c->back_on = false; return false; }
    wl = slotted(c, wl, c->back_y);
    bind_textures(c);
    if (!g_atlases) { c->back_on = false; return false; }
    int32_t r[4] = { 0, (int32_t)c->back_done, (int32_t)c->width, (int32_t)(c->back_done + band > wh ? wh : c->back_done + band) };
    double t0 = stat_now();
    /* (the first band makes it, the size the window is) */
    bool ok;
    if (c->back_done == 0) {
        g_be->set_damage(r);
        ok = g_be->render(&c->back, c->width, wh, wl, g_atlases, g_images);
        g_be->set_damage(NULL);
    } else {
        g_be->set_damage(r);
        ok = g_be->render(&c->back, c->width, wh, wl, g_atlases, g_images);
        g_be->set_damage(NULL);
    }
    if (!ok) { c->back_on = false; return false; }
    c->back_done += band;
    if (gpu_trace()) fprintf(stderr, "[gpu] window at row %d: band to %u of %u drawn in %.1f ms\n", c->back_y, c->back_done > wh ? wh : c->back_done, wh, stat_now() - t0);
    if (c->back_done >= wh) {
        GpuTarget *t = c->target;
        c->target = c->back;
        /* (the window it replaces: not kept for the next one, which is made
         * when one is drawn ahead again; a wide window's three screens, and
         * the copies its masks needed, held for nothing meanwhile) */
        if (t) g_be->target_free(t);
        c->back = NULL;
        c->ras_y = c->back_y;
        c->back_on = false;
        mark_dirty(c->tab);
    }
    return true;
}

/* (an animation running: a sticky group's layer (pad 1) moves only with the
 * scroll, and the layer over them (pad 2) not at all, neither of them a
 * reason to show a frame at every vsync) */
static bool anims_live(const Client *c) {
    for (int k = 0; k < TG_ANIM_MAX; k++) if (c->anims[c->anim_cur][k].live && c->anims[c->anim_cur][k].a.pad == 0) return true;
    return false;
}

static double g_show_at;           /* (wait_vsync: when the next presented frame is shown) */
static double g_next_read, g_next_show;   /* (wait_vsync: when the loop reads the tabs' tables next, and that draw shows) */
static double g_last_vsync, g_period = 1000.0 / 60.0;   /* (wait_vsync's: when it last returned, the display's refresh) */
static bool g_moving;               /* (something moved at vsync the last time round) */

/* Present every window with something new to show. */
#define PH_(name, t0) do { if (gpu_trace() && stat_now() - (t0) > 4.0) fprintf(stderr, "[gpu] %.1f phase %s: %.1f ms\n", (t0), name, stat_now() - (t0)); } while (0)
static void present_dirty(void) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Window *w = &g_windows[i];
        if (!w->hwnd || !w->dirty) continue;
        w->dirty = false;
        Client *c = client_of(w->tab);
        if (!c || !c->target) continue;
        double t0 = stat_now();
        /* (what moves, where it is when this frame is shown: paced at vsync, the
         * vblank wait_vsync found; else now) */
        double ts = g_show_at >= t0 ? g_show_at : t0;
        int32_t row = shown_row(c, w->h, ts);
        GpuOverlay ov[TG_ANIM_MAX + 1];
        uint32_t nov = overlays(c, ts, (int64_t)row + c->ras_y + c->at.origin_y, ov, TG_ANIM_MAX + 1);
        bool over = nov > 0;
        double pv_ = stat_now();
        bool presented = g_be->present(w->hwnd, w->w, w->h, c->target, row, ov, nov);
        PH_("be->present", pv_);
        stat_add(ST_PRESENT, t0);
        /* (CYBER_GPU_FPS=1: a page window's presents each second, without the trace's own cost) */
        {
            static int fps_on_ = -1; static double fps_t0_; static int fps_n_;
            if (fps_on_ < 0) fps_on_ = getenv("CYBER_GPU_FPS") ? 1 : 0;
            if (fps_on_ && !w->ui) {
                double nw_ = stat_now();
                if (!fps_t0_) fps_t0_ = nw_;
                fps_n_++;
                if (nw_ - fps_t0_ >= 500.0) { fprintf(stderr, "[gpu] %.1f fps %.0f\n", nw_, fps_n_ * 1000.0 / (nw_ - fps_t0_)); fps_t0_ = nw_; fps_n_ = 0; }
            }
        }
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f present row %d (page y %d; %u scrolls ahead, curve %lld ahead [frame y %u seq %u, seen %lld, to %.0f, %u steps]%s): %.1f ms\n", t0, row, (int)(row + (int64_t)c->ras_y + (int64_t)c->at.origin_y), c->nscrolls, (long long)curve_ahead(c, t0), c->at.scroll_y, c->at.scroll_seq, (long long)c->seen_cum, c->curve.to, c->nsteps, over ? ", overlays" : "", stat_now() - t0);
        if (presented) c->presented = true;
        if (presented && !w->shown) {
            w->shown = true;
            GuShown s = { c->tab, (uint64_t)(uintptr_t)w->hwnd };
            if (g_have_ui) big_send(&g_ui, GU_SHOWN, &s, sizeof(s), NULL, 0, NULL, 0, 100);
        }
    }
}

/* A TG_FRAME's (or TG_LAYER's) list, decoded against this tab's namespace,
 * into *dl; its header as it came (head, for placing) and as decoded (f).
 * The textures the list's resources have, by font slot and image id
 * (g_atlases, g_images, above). */
static bool decode_list(Client *c, const uint8_t *m, uint32_t len, GpuFrame *head_out, GpuFrame *f_out, DisplayList **dl_out) {
    static WireCmd *cmds;
    static uint8_t *levels;
    static WireMask *masks;
    static uint32_t cmd_cap, mask_cap;
    static DisplayList dl;
    GpuFrame head;                      /* the header as it came (gpu_input.c), for allocating and placing */
    if (!gpu_frame_header(m, len, &head)) {
        if (len < WIRE_FRAME_BYTES) fprintf(stderr, "[gpu] tab %u: malformed frame (%u bytes)\n", c->tab, len);
        return false;
    }
    uint32_t in_cmds = head.ncmds, in_masks = head.nmasks;
    if (cmd_cap < in_cmds + GPU_MAX_DEPTH) {
        cmd_cap = in_cmds + GPU_MAX_DEPTH;
        cmds = (WireCmd *)realloc(cmds, (size_t)cmd_cap * sizeof(WireCmd));
        levels = (uint8_t *)realloc(levels, cmd_cap);
        dl.cmds = (DisplayListCmd *)realloc(dl.cmds, (size_t)cmd_cap * sizeof(DisplayListCmd));
        if (!cmds || !levels || !dl.cmds) { cmd_cap = 0; return false; }
    }
    if (mask_cap < in_masks || !masks) {
        mask_cap = in_masks ? in_masks : 1;
        masks = (WireMask *)realloc(masks, (size_t)mask_cap * sizeof(WireMask));
        dl.masks = (DisplayMask *)realloc(dl.masks, (size_t)mask_cap * sizeof(DisplayMask));
        if (!masks || !dl.masks) { mask_cap = 0; return false; }
    }
    GpuFrame f;
    uint32_t n = 0, nm = 0;
    if (!gpu_decode(m, len, &c->ns, &f, cmds, levels, cmd_cap, &n, masks, mask_cap, &nm)) {
        fprintf(stderr, "[gpu] tab %u: malformed frame (%u bytes)\n", c->tab, len);
        return false;
    }
    to_display_list(cmds, n, masks, nm, &dl);
    if (!g_atlases) {
        g_atlases = (GpuTexture **)calloc(GPU_FONT_SLOTS, sizeof(*g_atlases));
        g_images = (GpuTexture **)calloc(GPU_MAX_IMAGES, sizeof(*g_images));
        if (!g_atlases || !g_images) return false;
    }
    bind_textures(c);
    *head_out = head;
    *f_out = f;
    *dl_out = &dl;
    return true;
}

/* TG_LAYER: drawn into the target the next frame takes. */
static void layer(Client *c, const uint8_t *m, uint32_t len) {
    GpuFrame head, f;
    DisplayList *dl;
    if (!decode_list(c, m, len, &head, &f, &dl)) return;
    int nx = c->layer_shown == 1 ? 1 : 0;
    if (f.height > GPU_MAX_H) return;
    c->layer_ok[nx] = g_be->render_layer(&c->layer[nx], f.width, f.height, dl, g_atlases, g_images);
    /* (its backdrop-filters: drawn in it over nothing, so the composite filters
     * the page under each before the layer goes on; only those under no
     * transform but a move, their rects moved to the layer's pixels) */
    c->layer_nbf[nx] = 0;
    float cur_[6] = { 1, 0, 0, 1, 0, 0 };
    for (int i = 0; i < dl->count && c->layer_nbf[nx] < 4; i++) {
        const DisplayListCmd *k = &dl->cmds[i];
        if (k->type == DL_XFORM) { memcpy(cur_, k->u.xf, sizeof(cur_)); continue; }
        if (k->type != DL_MASK_BEGIN || k->u.mask_index < 0 || k->u.mask_index >= dl->mask_count) continue;
        const DisplayMask *mk = &dl->masks[k->u.mask_index];
        if (mk->kind != 10 || mk->w <= 0.0f || mk->h <= 0.0f || cur_[0] != 1.0f || cur_[1] != 0.0f || cur_[2] != 0.0f || cur_[3] != 1.0f) continue;
        DisplayMask *o_ = &c->layer_bf[nx][c->layer_nbf[nx]++];
        *o_ = *mk;
        o_->x += cur_[4];
        o_->y += cur_[5];
    }
    c->layer_frame[nx] = f.frame;
}

/* TG_ANIM: an animation the compositor runs, for the next frame (in range,
 * or nothing: its numbers are the tab's to choose, not ours to trust). */
static void anim_header(Client *c, const uint8_t *m, uint32_t len) {
    c->anim_pending = 0;
    if (len < sizeof(TgAnim)) return;
    TgAnim a;
    memcpy(&a, m, sizeof(a));
    if (a.id < 1 || a.id > TG_ANIM_MAX || a.n < 2 || a.n > TG_ANIM_SAMPLES || len != sizeof(TgAnim) + a.n * 7 * sizeof(float) ||
        a.w < 1 || a.h < 1 || a.w > 4096 || a.h > 4096 || !(a.cycle_ms >= 16.0 && a.cycle_ms <= 1e7) || !(a.t0 == a.t0))
        return;
    int nx = 1 - c->anim_cur;
    if (c->anim_next_frame != a.frame) {
        for (int k = 0; k < TG_ANIM_MAX; k++) c->anims[nx][k].live = false;
        c->anim_next_frame = a.frame;
    }
    struct AnimLayer *L = &c->anims[nx][a.id - 1];
    L->a = a;
    memcpy(L->s, m + sizeof(TgAnim), a.n * 7 * sizeof(float));
    for (uint32_t j = 0; j < a.n; j++)
        for (int q = 0; q < 7; q++) {
            float v = L->s[j][q];
            if (!(v == v) || v > 1e6f || v < -1e6f) return;
        }
    L->live = false;
    L->has_last = false;
    c->anim_pending = a.id;
}

/* TG_ANIM_LIST: the last TG_ANIM's layer, drawn. */
static void anim_list(Client *c, const uint8_t *m, uint32_t len) {
    uint32_t id = c->anim_pending;
    c->anim_pending = 0;
    if (!id) return;
    GpuFrame head, f;
    DisplayList *dl;
    if (!decode_list(c, m, len, &head, &f, &dl)) return;
    struct AnimLayer *L = &c->anims[1 - c->anim_cur][id - 1];
    if (f.width != L->a.w || f.height != L->a.h || f.height > GPU_MAX_H) return;
    L->live = g_be->render_layer(&L->t, f.width, f.height, dl, g_atlases, g_images);
}

/* (frame f's compositor layers' places, as the tab's thread last wrote them: a seqlock's read) */
static TgProps *props_of(Client *c);
static bool anim_table(Client *c, uint32_t f, float out[TG_ANIM_MAX][8]) {
    TgProps *p = props_of(c);
    if (!p) return false;
    TgPropBank *b = &p->bank[f & 1];
    for (int tries = 0; tries < 8; tries++) {
        uint32_t s0 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
        if (s0 & 1) { YieldProcessor(); continue; }
        if (b->frame != f) return false;
        memcpy(out, (const void *)b->anim, sizeof(b->anim));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&b->seq, __ATOMIC_ACQUIRE) != s0) continue;
        for (int k = 0; k < TG_ANIM_MAX; k++)
            for (int q = 0; q < 7; q++)
                if (!(out[k][q] == out[k][q]) || out[k][q] > 1e6f || out[k][q] < -1e6f) { out[k][7] = 0.0f; break; }
        return true;
    }
    return false;
}

/* (the kept list moved up by dy, without what lies wholly outside rows
 * [0, h): what draws a window of it, as the tab's shift_frame moves its
 * page's; one at a time, for the client and row it was last made for) */
static DisplayList g_win;
static int g_win_cap, g_win_mcap;
static const Client *g_win_for;
static int32_t g_win_y;
static uint32_t g_win_h, g_win_from, g_win_gen, g_kept_gen;
/* (from: rows before it left out too, a band's list) */
static const DisplayList *window_list(const Client *c, int32_t dy, uint32_t h, uint32_t from) {
    if (g_win_for == c && g_win_y == dy && g_win_h == h && g_win_from == from && g_win_gen == g_kept_gen) return &g_win;
    const DisplayList *dl = &c->kept;
    if (g_win_cap < dl->count) {
        DisplayListCmd *n = (DisplayListCmd *)realloc(g_win.cmds, (size_t)dl->count * sizeof(*n));
        if (!n) return NULL;
        g_win.cmds = n;
        g_win_cap = dl->count;
    }
    if (g_win_mcap < dl->mask_count) {
        DisplayMask *n = (DisplayMask *)realloc(g_win.masks, (size_t)dl->mask_count * sizeof(*n));
        if (!n) return NULL;
        g_win.masks = n;
        g_win_mcap = dl->mask_count;
    }
    static unsigned char *xf_keep;
    static int xf_keep_cap;
    if (xf_keep_cap < dl->mask_count) {
        unsigned char *n = (unsigned char *)realloc(xf_keep, (size_t)dl->mask_count);
        if (!n) return NULL;
        xf_keep = n;
        xf_keep_cap = dl->mask_count;
    }
    if (dl->mask_count) memset(xf_keep, 0, (size_t)dl->mask_count);
    float fy = (float)dy;
    bool xf_on = false;
    int n = 0;
    for (int i = 0; i < dl->count; i++) {
        DisplayListCmd q = dl->cmds[i];
        if (q.type == DL_XFORM) {
            const float *f = q.u.xf;
            xf_on = !(f[0] == 1.0f && f[1] == 0.0f && f[2] == 0.0f && f[3] == 1.0f && f[4] == 0.0f && f[5] == 0.0f);
            if (xf_on) q.u.xf[5] -= fy;
            g_win.cmds[n++] = q;
            continue;
        }
        if (xf_on) {
            if ((q.type == DL_MASK_BEGIN || q.type == DL_SHADOW) && q.u.mask_index >= 0 && q.u.mask_index < dl->mask_count) {
                xf_keep[q.u.mask_index] = 1;
                const DisplayMask *hm = &dl->masks[q.u.mask_index];
                for (int k = 1; hm->kind == 12 && k <= hm->nstops && q.u.mask_index + k < dl->mask_count; k++) xf_keep[q.u.mask_index + k] = 1;
            }
            g_win.cmds[n++] = q;
            continue;
        }
        q.y -= fy;
        bool bracket = q.type == DL_MASK_BEGIN || q.type == DL_MASK_END;
        bool moves = q.slot && c->ss_of[q.slot];   /* (a scroller's content: where it is drawn is the table's) */
        if (!bracket && !moves && (q.y + q.h < (float)from - 2.0f || q.y > (float)h)) continue;
        if (q.type == DL_BORDER) q.u.border.y -= fy;
        g_win.cmds[n++] = q;
    }
    for (int i = 0; i < dl->mask_count; i++) {
        DisplayMask mk = dl->masks[i];
        /* (a filter's ix, iy: its drop-shadow's offsets, not a place: moving them took Amazon's
         * filtered product cards hundreds of rows off their window) */
        if (!xf_keep[i]) { mk.y -= fy; if (mk.kind != 9) mk.iy -= fy; dl_mask_move_clip(&mk, 0.0f, -fy); }
        g_win.masks[i] = mk;
    }
    g_win.count = n;
    g_win.capacity = g_win_cap;
    g_win.mask_count = dl->mask_count;
    g_win.mask_capacity = g_win_mcap;
    g_win_for = c;
    g_win_y = dy;
    g_win_h = h;
    g_win_from = from;
    g_win_gen = g_kept_gen;
    return &g_win;
}

static bool keep_list(Client *c, const DisplayList *dl) {
    if (c->kept_cap < dl->count) {
        DisplayListCmd *n = (DisplayListCmd *)realloc(c->kept.cmds, (size_t)dl->count * sizeof(*n));
        if (!n) return c->kept_ok = false;
        c->kept.cmds = n;
        c->kept_cap = dl->count;
    }
    if (c->kept_mcap < dl->mask_count) {
        DisplayMask *n = (DisplayMask *)realloc(c->kept.masks, (size_t)dl->mask_count * sizeof(*n));
        if (!n) return c->kept_ok = false;
        c->kept.masks = n;
        c->kept_mcap = dl->mask_count;
    }
    if (dl->count) memcpy(c->kept.cmds, dl->cmds, (size_t)dl->count * sizeof(*dl->cmds));
    if (dl->mask_count) memcpy(c->kept.masks, dl->masks, (size_t)dl->mask_count * sizeof(*dl->masks));
    c->kept.count = dl->count;
    c->kept.capacity = c->kept_cap;
    c->kept.mask_count = dl->mask_count;
    c->kept.mask_capacity = c->kept_mcap;
    g_kept_gen++;
    return c->kept_ok = true;
}

/* How many rows of the list a window draws (three viewports, the GPU's
 * largest image at most, the list's all if less). */
static uint32_t window_rows(uint32_t list_h, uint32_t view_h) {
    uint32_t h = view_h * 3;
    if (h > GPU_MAX_H) h = GPU_MAX_H;
    if (h < view_h) h = view_h;
    return h > list_h ? list_h : h;
}

/* The window's top for a viewport at list row y, the way it is going:
 * most of the rest ahead. */
static int32_t window_top(const Client *c, int64_t y, uint32_t h, int dir) {
    int64_t vh = c->at.view_h, spare = (int64_t)h - vh;
    if (spare < 0) spare = 0;
    int64_t top = dir > 0 ? y - spare / 10 : dir < 0 ? y - spare * 9 / 10 : y - spare / 2;
    int64_t max = (int64_t)c->at.height - h;
    if (top > max) top = max;
    if (top < 0) top = 0;
    return (int32_t)top;
}

/* TG_FRAME: decode against this tab's namespace, draw, present, answer. */
/* ---- The slots the tab drives (proto.h TG_SLOTS) ---- */
bool display_list_clip_cmd(DisplayListCmd *cmd, const float c[4]);   /* (display_list.c) */
/* (CYBER_SSLOT_GPU=0: a scroller's wheel steps shown only once the tab has taken them) */
static bool gpu_ss_off(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("CYBER_SSLOT_GPU"); v = e && e[0] == '0'; }
    return v != 0;
}

static TgProps *props_of(Client *c) {
    uint32_t asz = 0;
    uint8_t *ar = chan_arena(&c->chan, &asz);
    if (!ar || asz < 2 * TG_PROPS_BYTES) return NULL;
    return (TgProps *)(ar + asz - TG_PROPS_BYTES);
}

/* (frame f's slots, TG_SLOTS said; 0 none) */
static uint32_t sl_n(const Client *c, uint32_t f) {
    return c->sl_frame[f & 1] == f ? c->sl_n[f & 1] : 0;
}

/* The table's values for frame f, if it has them now (a seqlock's read: the
 * tab may be writing it; its numbers checked, the tab's to choose). */
static bool props_read(Client *c, uint32_t f, float out[TG_SLOT_MAX][7], float vec[TG_SLOT_MAX][4], uint32_t *seq, uint32_t *active) {
    TgProps *p = props_of(c);
    uint32_t want = sl_n(c, f);
    if (!p || !want) return false;
    TgPropBank *b = &p->bank[f & 1];
    for (int tries = 0; tries < 8; tries++) {
        uint32_t s0 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
        if (s0 & 1) { YieldProcessor(); continue; }
        uint32_t fr = b->frame, n = b->n, act = b->active;
        if (fr != f || n != want || n > TG_SLOT_MAX) return false;
        for (uint32_t k = 0; k < n; k++) memcpy(out[k], (const void *)b->m[k], 7 * sizeof(float));
        if (vec) for (uint32_t k = 0; k < n; k++) memcpy(vec[k], (const void *)b->vec[k], 4 * sizeof(float));
        uint32_t nss = b->nss, ssl[TG_SSLOT_MAX], sseq = b->ss_seq, slat = b->ss_latch;
        float ssc[TG_SSLOT_MAX][4], sslim[TG_SSLOT_MAX][2];
        if (nss > TG_SSLOT_MAX) nss = 0;
        for (uint32_t j = 0; j < nss; j++) {
            ssl[j] = b->ss_slot[j];
            memcpy(ssc[j], (const void *)b->ss_clip[j], sizeof(ssc[j]));
            memcpy(sslim[j], (const void *)b->ss_lim[j], sizeof(sslim[j]));
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&b->seq, __ATOMIC_ACQUIRE) != s0) continue;
        if (f == c->at.frame || f == c->ss_want) {
            memset(c->ss_of, 0, sizeof(c->ss_of));
            c->ss_n = 0;
            c->ss_latch = 0;
            for (uint32_t j = 0; j < nss; j++) {
                if (!ssl[j] || ssl[j] > n) continue;
                c->ss_of[ssl[j]] = (unsigned char)(j + 1);
                c->ss_slot_j[j] = ssl[j];
                memcpy(c->ss_clip[j], ssc[j], sizeof(ssc[j]));
                memcpy(c->ss_lim[j], sslim[j], sizeof(sslim[j]));
                c->ss_n = j + 1;
                if (slat == j + 1) c->ss_latch = slat;
            }
            c->ss_seq = sseq;
        }
        for (uint32_t k = 0; k < n; k++)
            for (int q = 0; q < 7; q++) {
                float v = out[k][q];
                if (!(v == v) || v > 1e6f || v < -1e6f) return false;
            }
        if (vec)
            for (uint32_t k = 0; k < n; k++)
                for (int q = 0; q < 4; q++) {
                    float v = vec[k][q];
                    if (!(v == v) || v > 1e6f || v < -1e6f) { vec[k][3] = 0.0f; break; }
                }
        *seq = s0;
        *active = act;
        return true;
    }
    return false;
}

static void aff_mul(float *o, const float *a, const float *b) {
    float r[6] = { a[0] * b[0] + a[2] * b[1], a[1] * b[0] + a[3] * b[1], a[0] * b[2] + a[2] * b[3], a[1] * b[2] + a[3] * b[3],
                   a[0] * b[4] + a[2] * b[5] + a[4], a[1] * b[4] + a[3] * b[5] + a[5] };
    memcpy(o, r, sizeof(r));
}
static bool aff_inv(float *o, const float *m) {
    float det = m[0] * m[3] - m[1] * m[2];
    if (!(det > 1e-12f || det < -1e-12f)) return false;
    float r[6] = { m[3] / det, -m[1] / det, -m[2] / det, m[0] / det, 0, 0 };
    r[4] = -(r[0] * m[4] + r[2] * m[5]);
    r[5] = -(r[1] * m[4] + r[3] * m[5]);
    memcpy(o, r, sizeof(r));
    return true;
}
static void aff_box(float *d, const float *f, float x0, float y0, float x1, float y1) {
    float xs[2] = { x0, x1 }, ys[2] = { y0, y1 };
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            float X = f[0] * xs[i] + f[2] * ys[j] + f[4], Y = f[1] * xs[i] + f[3] * ys[j] + f[5];
            if (X < d[0]) d[0] = X;
            if (Y < d[1]) d[1] = Y;
            if (X > d[2]) d[2] = X;
            if (Y > d[3]) d[3] = Y;
        }
}
/* (a page affine as one in a list whose rows start dy below the page's top) */
static void aff_shift(float *o, const float *m, float dy) {
    memcpy(o, m, 6 * sizeof(float));
    o[4] = m[4] + m[2] * dy;
    o[5] = m[5] + m[3] * dy - dy;
}

/* Where each slot paints at rest in the kept list, its rows. */
static void slot_boxes(Client *c) {
    if (c->slot_box_gen == g_kept_gen + 1) return;
    c->slot_box_gen = g_kept_gen + 1;
    for (int k = 0; k < TG_SLOT_MAX; k++) { c->slot_box[k][0] = c->slot_box[k][1] = 1e30f; c->slot_box[k][2] = c->slot_box[k][3] = -1e30f; }
    float xf[6] = { 1, 0, 0, 1, 0, 0 };
    for (int i = 0; i < c->kept.count; i++) {
        const DisplayListCmd *q = &c->kept.cmds[i];
        if (q->type == DL_XFORM) { memcpy(xf, q->u.xf, sizeof(xf)); continue; }
        int k = q->slot;
        if (!k || k > TG_SLOT_MAX || q->type == DL_MASK_END) continue;
        float g = q->type == DL_SHADOW ? 32.0f : 2.0f;
        float x0 = q->x, y0 = q->y, x1 = q->x + q->w, y1 = q->y + q->h;
        if (q->type == DL_MASK_BEGIN && q->u.mask_index >= 0 && q->u.mask_index < c->kept.mask_count) {
            const DisplayMask *mk = &c->kept.masks[q->u.mask_index];
            x0 = mk->x; y0 = mk->y; x1 = mk->x + mk->w; y1 = mk->y + mk->h;
        }
        aff_box(c->slot_box[k - 1], xf, x0 - g, y0 - g, x1 + g, y1 + g);
    }
}

/* wl (the kept list's window from row dy of the layer) with each slot's
 * commands where the table last put them: its affine over theirs, its
 * opacity in their alpha. */
static const DisplayList *slotted(Client *c, const DisplayList *wl, int32_t dy) {
    uint32_t sn = sl_n(c, c->at.frame);
    if (!wl || !c->slot_have || c->slot_for != c->at.frame || !sn) return wl;
    static DisplayList out;
    static int cap;
    int need = wl->count * 2 + 2;
    if (cap < need) {
        DisplayListCmd *n = (DisplayListCmd *)realloc(out.cmds, (size_t)need * sizeof(*n));
        if (!n) return wl;
        out.cmds = n;
        cap = need;
    }
    float D = (float)c->at.origin_y + (float)dy;
    float sw[TG_SLOT_MAX][6];
    for (uint32_t k = 0; k < sn; k++) aff_shift(sw[k], c->slot_m[k], D);
    float cur[6] = { 1, 0, 0, 1, 0, 0 };
    int run = 0, n = 0;
    for (int i = 0; i < wl->count; i++) {
        DisplayListCmd q = wl->cmds[i];
        if (q.type == DL_XFORM) {
            memcpy(cur, q.u.xf, sizeof(cur));
            if (run) aff_mul(q.u.xf, sw[run - 1], cur);
            out.cmds[n++] = q;
            continue;
        }
        int k = q.slot;
        if (k > (int)sn) k = 0;
        if (k && c->ss_of[k] && q.type != DL_MASK_BEGIN && q.type != DL_MASK_END) {
            const float *sc = c->ss_clip[c->ss_of[k] - 1];
            const float *t = sw[k - 1];
            bool ident = cur[0] == 1.0f && cur[1] == 0.0f && cur[2] == 0.0f && cur[3] == 1.0f && cur[4] == 0.0f && cur[5] == 0.0f;
            if (ident) {
                /* (the clip where the command is before it is moved) */
                float cc[4] = { sc[0] - t[4], sc[1] - D - t[5], sc[2] - t[4], sc[3] - D - t[5] };
                if (!display_list_clip_cmd(&q, cc)) continue;
            } else {
                float bb[4] = { 1e30f, 1e30f, -1e30f, -1e30f }, m2[6];
                aff_mul(m2, t, cur);
                aff_box(bb, m2, q.x, q.y, q.x + q.w, q.y + q.h);
                if (bb[2] < sc[0] || bb[0] > sc[2] || bb[3] < sc[1] - D || bb[1] > sc[3] - D) continue;
                /* (scaled or moved, not turned: the clip in the command's own space, cut exactly; turned, whole) */
                bool inside = bb[0] >= sc[0] && bb[2] <= sc[2] && bb[1] >= sc[1] - D && bb[3] <= sc[3] - D;
                if (!inside && m2[1] == 0.0f && m2[2] == 0.0f && m2[0] > 1e-6f && m2[3] > 1e-6f) {
                    float lc[4] = { (sc[0] - m2[4]) / m2[0], (sc[1] - D - m2[5]) / m2[3], (sc[2] - m2[4]) / m2[0], (sc[3] - D - m2[5]) / m2[3] };
                    if (!display_list_clip_cmd(&q, lc)) continue;
                }
            }
        }
        if (k != run) {
            DisplayListCmd x;
            memset(&x, 0, sizeof(x));
            x.type = DL_XFORM;
            if (k) aff_mul(x.u.xf, sw[k - 1], cur);
            else memcpy(x.u.xf, cur, sizeof(cur));
            out.cmds[n++] = x;
            run = k;
        }
        if (k) {
            float a = c->slot_m[k - 1][6];
            q.a *= a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
        }
        out.cmds[n++] = q;
    }
    if (run) {
        DisplayListCmd x;
        memset(&x, 0, sizeof(x));
        x.type = DL_XFORM;
        memcpy(x.u.xf, cur, sizeof(cur));
        out.cmds[n++] = x;
    }
    out.count = n;
    out.capacity = cap;
    out.masks = wl->masks;
    out.mask_count = wl->mask_count;
    out.mask_capacity = wl->mask_capacity;
    return &out;
}

/* At a vsync: the table's new values drawn, only where the slots were and
 * are now; whether they will move again. */
/* (this round of the loop: the soonest a tab's slots, held back by their cap, are to be drawn
 * (0: none held), and whether any are drawn now) */
static double g_slot_next;
static bool g_slot_now;

static bool slots_step(Client *c) {
    uint32_t sn = sl_n(c, c->at.frame);
    if (gpu_trace()) {
        static double said;
        if (stat_now() - said > 500.0) {
            said = stat_now();
            TgProps *pq = props_of(c);
            fprintf(stderr, "[gpu] slots state: live %d shown %u n %u (banks %u:%u %u:%u) kept %d seq %u/%u act %u\n", c->slots_live, c->at.frame, sn,
                    c->sl_frame[0], c->sl_n[0], c->sl_frame[1], c->sl_n[1], c->kept_ok, pq ? pq->bank[c->at.frame & 1].seq : 0, c->slot_seq,
                    pq ? pq->bank[c->at.frame & 1].active : 9);
        }
    }
    if (!c->slots_live || !sn || !c->kept_ok || !c->target || !c->width || !c->height) return false;
    TgProps *p = props_of(c);
    /* (once a refresh, 120 a second at most: what is drawn shows at the next vsync, no sooner) */
    double now = stat_now(), gap = g_period < 1000.0 / 120.0 ? 1000.0 / 120.0 : g_period;
    /* (the browser's own UI page, in no window but its UI window: its neon pulses and sweeps at 60 a
     * second, not the display's 144 or 240, which kept this process half a core busy for them) */
    bool ui_only = false;
    for (int k = 0; k < MAX_WINDOWS; k++)
        if (g_windows[k].hwnd && g_windows[k].tab == c->tab) { if (!g_windows[k].ui) { ui_only = false; break; } ui_only = true; }
    if (ui_only && gap < 1000.0 / 60.0) gap = 1000.0 / 60.0;
    /* (a scroller being wheeled: each vblank, as the page's own scroll is; at the cap Gemini's chat
     * scrolled at ~160 fps on a 500 Hz display) */
    bool wheeled_ = !ui_only && c->box_wheel_at > 0.0 && now - c->box_wheel_at < 400.0;
    if (wheeled_) gap = g_period;
    if (now - c->slot_drawn_at < gap - (wheeled_ ? 0.5 * g_period : 2.5)) {
        double due = c->slot_drawn_at + gap - (wheeled_ ? 0.5 * g_period : 2.5);
        if (!g_slot_next || due < g_slot_next) g_slot_next = due;
        return true;
    }
    g_slot_now = true;
    if (p) {
        p->show_at = g_show_at + 2.0 * g_period;   /* (what the next read draws shows then: the tab samples for it) */
        p->shown = c->at.frame;
    }
    float m[TG_SLOT_MAX][7], vv[TG_SLOT_MAX][4];
    uint32_t seq = 0, active = 1;
    if (!props_read(c, c->at.frame, m, vv, &seq, &active)) {
        if (gpu_trace()) fprintf(stderr, "[gpu] slots: table not for frame %u (bank's %u, n %u of %u)\n", c->at.frame, p ? p->bank[c->at.frame & 1].frame : 0, p ? p->bank[c->at.frame & 1].n : 0, sn);
        return true;
    }
    c->slot_drawn_at = now;
    /* (the wheel's steps the tab hasn't taken: its scroller moved by them here, in its range) */
    float bs_move = 0.0f;
    {
        int w_ = 0;
        for (int i = 0; i < c->nbs; i++)
            if ((int32_t)(c->bs[i].seq - c->ss_seq) > 0) c->bs[w_++] = c->bs[i];
        c->nbs = w_;
        uint32_t j = c->ss_latch;
        if (j && j <= c->ss_n && c->nbs && !gpu_ss_off()) {
            const float *sc = c->ss_clip[j - 1];
            int64_t sum = 0;
            for (int i = 0; i < c->nbs; i++) {
                float px = (float)c->bs[i].x, py = (float)c->bs[i].y + (float)c->at.scroll_y;
                if (px >= sc[0] && px < sc[2] && py >= sc[1] && py < sc[3]) sum += c->bs[i].dy;
            }
            uint32_t k = c->ss_slot_j[j - 1];
            if (sum && k && k <= sn) {
                float t0 = m[k - 1][5], t1 = t0 - (float)sum;
                const float *lim = c->ss_lim[j - 1];
                if (t1 < lim[0]) t1 = lim[0];
                if (t1 > lim[1]) t1 = lim[1];
                if ((t1 - t0) * (float)-sum < 0.0f) t1 = t0;   /* (never back past where the tab has it) */
                m[k - 1][5] = t1;
                bs_move = t1 - t0;
            }
        }
        if (c->nbs) active = 1;
    }
    if (gpu_trace() && c->ss_n) {
        int k_ = 0;
        while (k_ < (int)sn && !(c->ss_of[k_ + 1] && c->ss_clip[c->ss_of[k_ + 1] - 1][2] - c->ss_clip[c->ss_of[k_ + 1] - 1][0] > 400.0f)) k_++;
        if (k_ < (int)sn) fprintf(stderr, "[gpu] %.1f ss tab %u frame %u seq %u/%u slot %d t %.0f,%.0f (was %.0f) clip %.0f,%.0f-%.0f,%.0f\n", now, c->tab, c->at.frame, seq, c->slot_seq, k_ + 1, m[k_][4], m[k_][5], c->slot_m[k_][5],
                                   c->ss_clip[c->ss_of[k_ + 1] - 1][0], c->ss_clip[c->ss_of[k_ + 1] - 1][1], c->ss_clip[c->ss_of[k_ + 1] - 1][2], c->ss_clip[c->ss_of[k_ + 1] - 1][3]);
    }
    if (c->slot_have && c->slot_for == c->at.frame && seq == c->slot_seq && bs_move == c->bs_shown) {
        if (!active) c->slots_live = false;
        return active != 0;
    }
    c->bs_shown = bs_move;
    slot_boxes(c);
    float d[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
    bool was = c->slot_have && c->slot_for == c->at.frame;
    /* (an <svg>'s slots: its image made again; where the list draws it, drawn again too) */
    bool vec_ = c->nvsi && g_images && vec_slots_apply(c, (const float (*)[4])vv, sn, NULL);
    float D = (float)c->at.origin_y;
    for (uint32_t k = 0; k < sn; k++) {
        if (c->ss_of[k + 1]) {
            if (was && !memcmp(c->slot_m[k], m[k], sizeof(m[k]))) continue;
            const float *sc = c->ss_clip[c->ss_of[k + 1] - 1];
            if (sc[2] > sc[0] && sc[3] > sc[1]) {
                float id_[6] = { 1, 0, 0, 1, 0, 0 };
                aff_box(d, id_, sc[0], sc[1] - D, sc[2], sc[3] - D);
            }
            continue;
        }
        const float *b = c->slot_box[k];
        if (b[2] < b[0]) continue;
        if (was && !memcmp(c->slot_m[k], m[k], sizeof(m[k]))) continue;
        float s[6];
        aff_shift(s, m[k], D);
        aff_box(d, s, b[0], b[1], b[2], b[3]);
        if (was) aff_shift(s, c->slot_m[k], D);
        else memcpy(s, (float[6]){ 1, 0, 0, 1, 0, 0 }, sizeof(s));
        aff_box(d, s, b[0], b[1], b[2], b[3]);
    }
    if (vec_) {
        float xf_[6] = { 1, 0, 0, 1, 0, 0 };
        for (int i = 0; i < c->kept.count; i++) {
            const DisplayListCmd *q = &c->kept.cmds[i];
            if (q->type == DL_XFORM) { memcpy(xf_, q->u.xf, sizeof(xf_)); continue; }
            if (q->type != DL_IMAGE) continue;
            const struct VecSlotImg *e_ = NULL;
            for (int v = 0; v < c->nvsi && !e_; v++)
                if (q->u.image.image_handle == (int)c->vsi[v].id && c->vsi[v].remade) e_ = &c->vsi[v];
            if (!e_) continue;
            if (e_->dmg[2] > e_->dmg[0] && e_->w && e_->h) {
                /* (only the part made again, where the image draws it) */
                float sx_ = q->w / (float)e_->w, sy_ = q->h / (float)e_->h;
                aff_box(d, xf_, q->x + e_->dmg[0] * sx_ - 1, q->y + e_->dmg[1] * sy_ - 1, q->x + e_->dmg[2] * sx_ + 1, q->y + e_->dmg[3] * sy_ + 1);
            } else aff_box(d, xf_, q->x - 1, q->y - 1, q->x + q->w + 1, q->y + q->h + 1);
        }
    }
    memcpy(c->slot_m, m, sizeof(m));
    c->slot_have = true;
    c->slot_for = c->at.frame;
    c->slot_seq = seq;
    if (!active) c->slots_live = false;
    int32_t r[4] = { (int32_t)floorf(d[0]) - 1, (int32_t)floorf(d[1]) - 1 - c->ras_y, (int32_t)ceilf(d[2]) + 1, (int32_t)ceilf(d[3]) + 1 - c->ras_y };
    if (r[0] < 0) r[0] = 0;
    if (r[1] < 0) r[1] = 0;
    if (r[2] > (int32_t)c->width) r[2] = (int32_t)c->width;
    if (r[3] > (int32_t)c->height) r[3] = (int32_t)c->height;
    if (r[2] <= r[0] || r[3] <= r[1] || !g_be->set_damage) {
        if (gpu_trace()) { int nb_ = 0; for (uint32_t k = 0; k < sn; k++) nb_ += c->slot_box[k][2] >= c->slot_box[k][0]; fprintf(stderr, "[gpu] slots: nothing to draw (%d of %u boxed, d %.0f,%.0f-%.0f,%.0f, ras %d h %u)\n", nb_, sn, d[0], d[1], d[2], d[3], c->ras_y, c->height); }
        return active != 0;
    }
    const DisplayList *wl = window_list(c, c->ras_y, c->height, 0);
    if (!wl) return active != 0;
    bind_textures(c);
    double t0 = stat_now();
    g_be->set_damage(r);
    bool ok = g_be->render(&c->target, c->width, c->height, slotted(c, wl, c->ras_y), g_atlases, g_images);
    g_be->set_damage(NULL);
    /* (its window presented: what the compositor animates in it shows then too, the two in one phase, not
     * two presents a frame) */
    if (ok) { mark_dirty(c->tab); c->anim_shown_at = now; }
    if (gpu_trace()) fprintf(stderr, "[gpu] %.1f slots drawn %d,%d-%d,%d: %.1f ms\n", t0, r[0], r[1], r[2], r[3], stat_now() - t0);
    return active != 0;
}

/* Where the kept list's slots paint with values m (n of them; NULL: at rest), and its slots' vector
 * images, into d (the list's rows, as TgDamage's). */
static void slot_region(Client *c, const float (*m)[7], uint32_t n, float d[4]) {
    slot_boxes(c);
    float D = (float)c->at.origin_y, s[6];
    for (uint32_t k = 0; k < n && k < TG_SLOT_MAX; k++) {
        const float *b = c->slot_box[k];
        if (b[2] < b[0]) continue;
        if (m) aff_shift(s, m[k], D);
        else memcpy(s, (float[6]){ 1, 0, 0, 1, 0, 0 }, sizeof(s));
        aff_box(d, s, b[0], b[1], b[2], b[3]);
    }
    if (!c->nvsi) return;
    float xf[6] = { 1, 0, 0, 1, 0, 0 };
    for (int i = 0; i < c->kept.count; i++) {
        const DisplayListCmd *q = &c->kept.cmds[i];
        if (q->type == DL_XFORM) { memcpy(xf, q->u.xf, sizeof(xf)); continue; }
        if (q->type != DL_IMAGE) continue;
        for (int v = 0; v < c->nvsi; v++)
            if (q->u.image.image_handle == (int)c->vsi[v].id) { aff_box(d, xf, q->x - 1, q->y - 1, q->x + q->w + 1, q->y + q->h + 1); break; }
    }
}

static void frame(Client *c, const uint8_t *m, uint32_t len) {
    GpuFrame head, f;
    DisplayList *dl;
    double td = stat_now();
    if (!decode_list(c, m, len, &head, &f, &dl)) return;
    double tr = stat_now();
    /* (only what changed since the last frame, when the tab says what that
     * is and the layer is where and as big as it was) */
    /* (the window drawn of it: where the last was, if the list is where it
     * was and the window still holds the viewport; else around it) */
    uint32_t wh = window_rows(f.height, head.view_h ? head.view_h : f.height);
    bool same_place = c->kept_ok && c->target && c->width == f.width && c->at.origin_y == head.origin_y && c->at.height == f.height && c->height == wh;
    c->at.view_h = head.view_h;
    c->at.height = f.height;
    /* (around what is shown: where this frame has the viewport, moved by as
     * much of the smooth scroll as it hasn't had yet; the tab can be far
     * behind the screen) */
    int64_t vrow = (int64_t)head.scroll_y - head.origin_y;
    if (c->has_curve && c->seen_valid) {
        int64_t seen = c->seen_cum;
        for (uint32_t i = 0; i < c->nsteps; i++) {
            uint32_t d = c->steps[i].seq - head.scroll_seq;
            if (!(d != 0 && d < 0x80000000u)) seen = c->steps[i].cum;
        }
        vrow += llround(sc_at(&c->curve, stat_now()) - (double)seen);
        if (vrow > (int64_t)f.height - (int64_t)head.view_h) vrow = (int64_t)f.height - (int64_t)head.view_h;
        if (vrow < 0) vrow = 0;
    }
    int32_t ry = same_place ? c->ras_y : window_top(c, vrow, wh, 0);
    if (same_place && (vrow < ry || vrow + head.view_h > (int64_t)ry + wh)) { ry = window_top(c, vrow, wh, 0); same_place = false; }
    /* (images replaced: where the new list draws them added to what it changed, not all of it drawn) */
    bool img_only_ = c->images_changed && !c->other_changed;
    bool partial = c->has_damage && c->damage.frame == f.frame && same_place && g_be->set_damage && (!c->images_changed || img_only_);
    { static int np_ = -1; if (np_ < 0) np_ = getenv("CYBER_NO_PARTIAL") ? 1 : 0; if (np_) partial = false; }   /* (debug: every frame drawn whole) */
    if (gpu_trace() && !partial)
        fprintf(stderr, "[gpu] frame %u whole: damage %d (for %u), same place %d (kept %d, w %u/%u, origin %u/%u, h %u/%u, rows %u/%u), images changed %d\n", f.frame, c->has_damage,
                c->damage.frame, same_place, c->kept_ok, c->width, f.width, c->at.origin_y, head.origin_y, c->at.height, f.height, c->height, wh, c->images_changed);
    c->has_damage = false;
    bool add_imgs_ = partial && img_only_;
    if (gpu_trace() && partial) fprintf(stderr, "[gpu] frame %u damage from the tab %d,%d-%d,%d\n", f.frame, c->damage.x0, c->damage.y0, c->damage.x1, c->damage.y1);
    uint64_t chg_[(GPU_MAX_IMAGES + 63) / 64];
    memcpy(chg_, c->img_chg, sizeof(chg_));
    memset(c->img_chg, 0, sizeof(c->img_chg));
    c->other_changed = false;
    c->images_changed = false;
    /* (the slots: where the last list had them, and where this one has them, drawn too; the rest as the tab says) */
    float sd_[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
    /* (each slot as the last list had it: where it was at rest, and its values; one the new list has the same,
     * unchanged, its pixels already right, not drawn again) */
    static float ob_[TG_SLOT_MAX][4], om_[TG_SLOT_MAX][7];
    uint32_t on_ = 0;
    if (partial && c->kept_ok && (on_ = sl_n(c, c->at.frame))) {
        slot_boxes(c);
        bool have_ = c->slot_have && c->slot_for == c->at.frame;
        for (uint32_t k = 0; k < on_; k++) {
            memcpy(ob_[k], c->slot_box[k], sizeof(ob_[k]));
            if (have_) memcpy(om_[k], c->slot_m[k], sizeof(om_[k]));
            else { float id_[7] = { 1, 0, 0, 1, 0, 0, 1 }; memcpy(om_[k], id_, sizeof(id_)); }
        }
    }
    uint32_t oorigin_ = c->at.origin_y;
    int32_t td_[4] = { c->damage.x0, c->damage.y0, c->damage.x1, c->damage.y1 };
    double fk0_ = stat_now();
    keep_list(c, dl);
    double fk1_ = stat_now();
    /* (its slots: where the tab's table has them now) */
    c->slot_have = false;
    c->ss_n = 0;
    memset(c->ss_of, 0, sizeof(c->ss_of));
    c->ss_want = f.frame;
    if (sl_n(c, f.frame)) {
        TgProps *pp_ = props_of(c);
        if (pp_) pp_->shown = f.frame;
        uint32_t seq_ = 0, act_ = 1;
        float sm_[TG_SLOT_MAX][7];
        if (props_read(c, f.frame, sm_, NULL, &seq_, &act_)) {
            memcpy(c->slot_m, sm_, sizeof(sm_));
            c->slot_have = true;
            c->slot_seq = seq_;
            /* (its vector images: made with the table's values when they came; moved on at the next vsync) */
        }
        c->slot_for = f.frame;
        c->slots_live = true;
    }
    double fs1_ = stat_now();
    if (partial && (on_ || sl_n(c, f.frame))) {
        uint32_t nn_ = sl_n(c, f.frame);
        if (nn_) slot_boxes(c);
        bool nm_ = c->slot_have;
        bool used_[TG_SLOT_MAX];
        memset(used_, 0, sizeof(used_));
        float s_[6];
        for (uint32_t k = 0; k < nn_; k++) {
            const float *b = c->slot_box[k];
            if (b[2] < b[0]) continue;
            float m_[7] = { 1, 0, 0, 1, 0, 0, 1 };
            if (nm_) memcpy(m_, c->slot_m[k], sizeof(m_));
            /* (the tab's damage over its box at rest: what it paints changed) */
            bool touched_ = td_[2] > td_[0] && td_[3] > td_[1] && b[0] < td_[2] && b[2] > td_[0] && b[1] < td_[3] && b[3] > td_[1];
            int same_ = -1;
            for (uint32_t j = 0; j < on_ && same_ < 0 && !touched_; j++)
                if (!used_[j] && fabsf(ob_[j][0] - b[0]) < 0.5f && fabsf(ob_[j][1] - b[1]) < 0.5f && fabsf(ob_[j][2] - b[2]) < 0.5f &&
                    fabsf(ob_[j][3] - b[3]) < 0.5f && !memcmp(om_[j], m_, sizeof(m_)) && oorigin_ == head.origin_y) same_ = (int)j;
            if (same_ >= 0) { used_[same_] = true; continue; }
            aff_shift(s_, m_, (float)head.origin_y);
            aff_box(sd_, s_, b[0], b[1], b[2], b[3]);
        }
        /* (the last list's that no slot of this one is: where they were, drawn again) */
        for (uint32_t j = 0; j < on_; j++) {
            if (used_[j] || ob_[j][2] < ob_[j][0]) continue;
            aff_shift(s_, om_[j], (float)oorigin_);
            aff_box(sd_, s_, ob_[j][0], ob_[j][1], ob_[j][2], ob_[j][3]);
        }
    }
    if (gpu_trace() && partial && sd_[2] > sd_[0]) fprintf(stderr, "[gpu] frame %u slots add %.0f,%.0f-%.0f,%.0f\n", f.frame, sd_[0], sd_[1], sd_[2], sd_[3]);
    if (partial && sd_[2] > sd_[0]) {
        bool none_ = c->damage.x1 <= c->damage.x0 || c->damage.y1 <= c->damage.y0;
        int32_t x0 = (int32_t)floorf(sd_[0]) - 1, y0 = (int32_t)floorf(sd_[1]) - 1, x1 = (int32_t)ceilf(sd_[2]) + 1, y1 = (int32_t)ceilf(sd_[3]) + 1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int32_t)f.width) x1 = (int32_t)f.width;
        if (none_) { c->damage.x0 = x0; c->damage.y0 = y0; c->damage.x1 = x1; c->damage.y1 = y1; }
        else {
            if (x0 < c->damage.x0) c->damage.x0 = x0;
            if (y0 < c->damage.y0) c->damage.y0 = y0;
            if (x1 > c->damage.x1) c->damage.x1 = x1;
            if (y1 > c->damage.y1) c->damage.y1 = y1;
        }
    }
    double fs2_ = stat_now();
    if (add_imgs_) {
        float di_[4] = { 1e30f, 1e30f, -1e30f, -1e30f }, xf_[6] = { 1, 0, 0, 1, 0, 0 };
        uint64_t found_[(GPU_MAX_IMAGES + 63) / 64];
        memset(found_, 0, sizeof(found_));
        for (int i = 0; i < c->kept.count; i++) {
            const DisplayListCmd *q = &c->kept.cmds[i];
            if (q->type == DL_XFORM) { memcpy(xf_, q->u.xf, sizeof(xf_)); continue; }
            int id_ = q->type == DL_IMAGE ? q->u.image.image_handle : (q->type == DL_MASK_BEGIN || q->type == DL_SHADOW) && q->u.mask_index >= 0 && q->u.mask_index < c->kept.mask_count ? c->kept.masks[q->u.mask_index].image_handle : -1;
            bool hit_ = id_ >= 0 && id_ < GPU_MAX_IMAGES && (chg_[id_ >> 6] >> (id_ & 63) & 1);
            /* (a layered mask's images: in the masks after its own, kind 13) */
            if (!hit_ && q->type == DL_MASK_BEGIN && id_ != -2 && q->u.mask_index >= 0 && q->u.mask_index < c->kept.mask_count &&
                c->kept.masks[q->u.mask_index].kind == 12) {
                const DisplayMask *lm_ = &c->kept.masks[q->u.mask_index];
                for (int k = 1; k <= lm_->nstops && q->u.mask_index + k < c->kept.mask_count && !hit_; k++) {
                    int h_ = c->kept.masks[q->u.mask_index + k].image_handle;
                    hit_ = h_ >= 0 && h_ < GPU_MAX_IMAGES && (chg_[h_ >> 6] >> (h_ & 63) & 1);
                    if (hit_) found_[h_ >> 6] |= 1ull << (h_ & 63);
                }
            }
            if (!hit_) continue;
            if (id_ >= 0 && id_ < GPU_MAX_IMAGES) found_[id_ >> 6] |= 1ull << (id_ & 63);
            if (q->type == DL_IMAGE) aff_box(di_, xf_, q->x - 1, q->y - 1, q->x + q->w + 1, q->y + q->h + 1);
            else { const DisplayMask *mk_ = &c->kept.masks[q->u.mask_index]; aff_box(di_, xf_, mk_->x - 1, mk_->y - 1, mk_->x + mk_->w + 1, mk_->y + mk_->h + 1); }
        }
        /* (one replaced that the list draws only through another image (a filter's made from it, a vector
         * image's texture), or not at all yet: where it shows can't be told, all of it drawn) */
        for (size_t q = 0; q < sizeof(found_) / sizeof(found_[0]) && partial; q++)
            if (chg_[q] & ~found_[q]) partial = false;
        if (gpu_trace() && di_[2] > di_[0]) fprintf(stderr, "[gpu] frame %u images add %.0f,%.0f-%.0f,%.0f\n", f.frame, di_[0], di_[1], di_[2], di_[3]);
        if (di_[2] > di_[0]) {
            bool none_ = c->damage.x1 <= c->damage.x0 || c->damage.y1 <= c->damage.y0;
            int32_t x0 = (int32_t)floorf(di_[0]), y0 = (int32_t)floorf(di_[1]), x1 = (int32_t)ceilf(di_[2]), y1 = (int32_t)ceilf(di_[3]);
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > (int32_t)f.width) x1 = (int32_t)f.width;
            if (none_) { c->damage.x0 = x0; c->damage.y0 = y0; c->damage.x1 = x1; c->damage.y1 = y1; }
            else {
                if (x0 < c->damage.x0) c->damage.x0 = x0;
                if (y0 < c->damage.y0) c->damage.y0 = y0;
                if (x1 > c->damage.x1) c->damage.x1 = x1;
                if (y1 > c->damage.y1) c->damage.y1 = y1;
            }
        }
    }
    double fk2_ = stat_now();
    c->back_on = false;                 /* (a new list: the next window is drawn from it) */
    const DisplayList *wl = c->kept_ok ? window_list(c, ry, wh, 0) : NULL;
    if (!wl) { ry = 0; wh = f.height > GPU_MAX_H ? GPU_MAX_H : f.height; wl = dl; }
    if (c->slot_have) {
        uint32_t af_ = c->at.frame, ao_ = c->at.origin_y;
        c->at.frame = f.frame;   /* (slotted's: the frame and place its values are for) */
        c->at.origin_y = head.origin_y;
        wl = slotted(c, wl, ry);
        c->at.frame = af_;
        c->at.origin_y = ao_;
    }
    double fk3_ = stat_now();
    if (gpu_trace()) fprintf(stderr, "[gpu] frame %u phases: keep %.1f, slots and images %.1f (table and vector images %.1f, slots' damage %.1f, images' %.1f), window %.1f ms\n", f.frame, fk1_ - fk0_, fk2_ - fk1_, fs1_ - fk1_, fs2_ - fs1_, fk2_ - fs2_, fk3_ - fk2_);
    bool drawn;
    if (partial && (c->damage.x1 <= c->damage.x0 || c->damage.y1 <= c->damage.y0 || c->damage.y1 <= ry || c->damage.y0 >= ry + (int32_t)wh)) {
        drawn = true;                   /* (nothing changed in the window) */
    } else if (partial) {
        int32_t r[4] = { c->damage.x0, c->damage.y0 - ry, c->damage.x1, c->damage.y1 - ry };
        g_be->set_damage(r);
        drawn = g_be->render(&c->target, f.width, wh, wl, g_atlases, g_images);
        g_be->set_damage(NULL);
    } else {
        drawn = g_be->render(&c->target, f.width, wh, wl, g_atlases, g_images);
    }
    if (drawn) c->ras_y = ry;
    if (gpu_trace() && partial) fprintf(stderr, "[gpu] frame %u: only %d,%d - %d,%d drawn\n", f.frame, c->damage.x0, c->damage.y0, c->damage.x1, c->damage.y1);
    if (gpu_trace()) fprintf(stderr, "[gpu] frame %u: decoded %d records in %.1f ms, drawn %ux%u in %.1f ms\n", f.frame, dl->count, tr - td, f.width, f.height, stat_now() - tr);
    if (drawn) {
        c->width = f.width;
        c->height = wh;                 /* (the window's rows; the list's, at.height) */
        /* The layer's place: the header's last five numbers, which the
         * decoder leaves alone (they are only clamped where they are used,
         * gpu_layer_row). */
        c->at = head;
        c->at.width = f.width;
        c->at.height = f.height;
        /* (what stays put in it: its layer, if the tab sent one just before) */
        bool keep_fixed = c->keep.frame == f.frame && (c->keep.what & TG_KEEP_FIXED);
        bool keep_anims = c->keep.frame == f.frame && (c->keep.what & TG_KEEP_ANIMS);
        int nx = c->layer_shown == 1 ? 1 : 0;
        if (!keep_fixed) c->layer_shown = c->layer_ok[nx] && c->layer_frame[nx] == f.frame ? nx + 1 : 0;
        c->layer_ok[nx] = false;
        /* (its animations: those the tab sent just before it, or the last
         * frame's kept, else none) */
        if (keep_anims) { }
        else if (c->anim_next_frame == f.frame) c->anim_cur = 1 - c->anim_cur;
        else for (int k = 0; k < TG_ANIM_MAX; k++) c->anims[c->anim_cur][k].live = false;
        for (int k = 0; k < TG_ANIM_MAX; k++) c->anims[1 - c->anim_cur][k].live = false;
        c->anim_next_frame = 0;
        /* The scrolls this frame has seen are in its scroll_y; so is the
         * smooth scroll as far as the last of its steps it had. */
        c->nscrolls = gpu_scrolls_seen(c->scrolls, c->nscrolls, head.scroll_seq);
        uint32_t keep = 0;
        for (uint32_t i = 0; i < c->nsteps; i++) {
            uint32_t d = c->steps[i].seq - head.scroll_seq;
            if (d != 0 && d < 0x80000000u) c->steps[keep++] = c->steps[i];
            else c->seen_cum = c->steps[i].cum;
        }
        c->nsteps = keep;
        mark_dirty(c->tab);
    }
    static int crash_after = -1;
    if (crash_after < 0) crash_after = getenv("CYBER_GPU_CRASH_TEST") ? atoi(getenv("CYBER_GPU_CRASH_TEST")) : 0;
    static int frames;
    if (crash_after > 0 && ++frames >= crash_after) {
        fprintf(stderr, "[gpu] CYBER_GPU_CRASH_TEST: ending after %d frames\n", frames);
        fflush(stderr);
        ExitProcess(3);
    }
    GtFrameDone d = { f.frame };
    big_send(&c->chan, GT_FRAME_DONE, &d, sizeof(d), NULL, 0, NULL, 0, 1000);
    /* CYBER_GPU_MEM_LOG=1: what the process and this tab hold after each frame */
    static int mem_log = -1;
    if (mem_log < 0) mem_log = getenv("CYBER_GPU_MEM_LOG") ? 1 : 0;
    if (mem_log) {
        PROCESS_MEMORY_COUNTERS_EX pm;
        memset(&pm, 0, sizeof pm);
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof(pm));
        uint64_t atlas_px = 0, image_px = 0;
        int natlas = 0;
        for (int i = 0; i < GPU_FONT_SLOTS; i++) if (c->atlas[i].p.px) { atlas_px += (uint64_t)c->atlas[i].p.w * c->atlas[i].p.h; natlas++; }
        for (int i = 0; i < GPU_MAX_IMAGES; i++) if (c->images[i].p.px) image_px += (uint64_t)c->images[i].p.w * c->images[i].p.h * 4;
        fprintf(stderr, "[gpu-mem] frame %u: private %.1f MB; tab resources %.1f MB, atlases on the CPU %.1f MB (%d), images %.1f MB, rx %.1f MB, kept list %d records\n",
                f.frame, pm.PrivateUsage / 1048576.0, c->bytes / 1048576.0, atlas_px / 1048576.0, natlas, image_px / 1048576.0,
                c->rx.cap / 1048576.0, c->kept.count);
    }
}

/* TG_REDRAW_IMAGE: an image the last list draws was replaced (a playing
 * video's next frame, from the tab's video thread): its window drawn again
 * from that list, as a compositor shows a video's frames without the page's.
 * All of the window: a transform or clip can put the image elsewhere than
 * its command's box. */
enum { REDRAW_WAIT_MS = 8 };
static void redraw_image_id(Client *c, uint32_t id);
static void redraw_image(Client *c, const uint8_t *m, uint32_t len) {
    TgRedraw r;
    if (len != sizeof(r)) return;
    memcpy(&r, m, sizeof(r));
    /* (its frame still being copied by the GPU: drawn once it is, the loop presenting meanwhile; a render now
     * would wait on that copy) */
    if (c->host_pend && g_be->host_poll && !g_be->host_poll(false)) {
        int k = 0;
        while (k < c->nredraw && c->redraw_ids[k] != r.id) k++;
        if (k == c->nredraw && k < 8) { if (!c->nredraw) c->redraw_since = stat_now(); c->redraw_ids[c->nredraw++] = r.id; }
        else if (k == c->nredraw) { host_settle(c, true); redraw_image_id(c, r.id); }   /* (no place: drawn now, after the copy) */
        return;
    }
    redraw_image_id(c, r.id);
}
static void redraw_image_id(Client *c, uint32_t rid) {
    TgRedraw r = { rid };
    if (r.id >= GPU_MAX_IMAGES || !c->kept_ok || !c->target || !c->width || !c->height || !g_images || !g_atlases) return;
    double tw_ = stat_now();
    const DisplayList *wl = window_list(c, c->ras_y, c->height, 0);
    double tw1_ = stat_now();
    if (!wl) return;
    bool uses = false;
    for (int i = 0; i < wl->count && !uses; i++)
        if (wl->cmds[i].type == DL_IMAGE && wl->cmds[i].u.image.image_handle == (int)r.id) uses = true;
    if (!uses) return;
    wl = slotted(c, wl, c->ras_y);
    bind_textures(c);
    double t0 = stat_now();
    if (gpu_trace()) fprintf(stderr, "[gpu] video redraw: window list %.1f ms, slotted %.1f ms (%d records)\n", tw1_ - tw_, t0 - tw1_, wl->count);
    /* (only where it shows: its commands' bounds, under their transforms) */
    float d_[4] = { 1e30f, 1e30f, -1e30f, -1e30f }, xf_[6] = { 1, 0, 0, 1, 0, 0 };
    for (int i = 0; i < wl->count; i++) {
        const DisplayListCmd *q = &wl->cmds[i];
        if (q->type == DL_XFORM) { memcpy(xf_, q->u.xf, sizeof(xf_)); continue; }
        if (q->type == DL_IMAGE && q->u.image.image_handle == (int)r.id) aff_box(d_, xf_, q->x - 1, q->y - 1, q->x + q->w + 1, q->y + q->h + 1);
    }
    int32_t rr_[4] = { (int32_t)floorf(d_[0]), (int32_t)floorf(d_[1]), (int32_t)ceilf(d_[2]), (int32_t)ceilf(d_[3]) };
    if (rr_[0] < 0) rr_[0] = 0;
    if (rr_[1] < 0) rr_[1] = 0;
    if (rr_[2] > (int32_t)c->width) rr_[2] = (int32_t)c->width;
    if (rr_[3] > (int32_t)c->height) rr_[3] = (int32_t)c->height;
    bool part_ = g_be->set_damage && rr_[2] > rr_[0] && rr_[3] > rr_[1];
    if (part_) g_be->set_damage(rr_);
    bool ok_ = g_be->render(&c->target, c->width, c->height, wl, g_atlases, g_images);
    if (part_) g_be->set_damage(NULL);
    if (ok_) mark_dirty(c->tab);
    if (r.id < GPU_MAX_IMAGES) c->img_chg[r.id >> 6] &= ~(1ull << (r.id & 63));
    {
        bool any_ = c->other_changed;
        for (size_t q = 0; q < sizeof(c->img_chg) / sizeof(c->img_chg[0]) && !any_; q++) any_ = c->img_chg[q] != 0;
        c->images_changed = any_;
    }
    if (gpu_trace()) fprintf(stderr, "[gpu] %.1f video frame drawn (image %u): %.1f ms\n", t0, r.id, stat_now() - t0);
}

static void client_message(Client *c) {
    switch (c->rx.type) {
    case TG_FRAME: {
        double t0 = stat_now();
        frame(c, c->rx.buf, c->rx.total);
        stat_add(ST_FRAME, t0);
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f frame %u (%u bytes): %.1f ms\n", t0, c->at.frame, c->rx.total, stat_now() - t0);
        break;
    }
    case TG_ATLAS: { double t0 = stat_now(); upload_atlas(c, c->rx.buf, c->rx.total); stat_add(ST_ATLAS, t0); break; }
    case TG_IMAGE: { double t0 = stat_now(); upload_image(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); if (gpu_trace()) fprintf(stderr, "[gpu] %.1f image in (ring)\n", stat_now()); break; }
    case TG_REDRAW_IMAGE: redraw_image(c, c->rx.buf, c->rx.total); break;
    case TG_SLOTS:
        if (c->rx.total == sizeof(TgSlotsOn)) {
            TgSlotsOn so;
            memcpy(&so, c->rx.buf, sizeof(so));
            if (so.n <= TG_SLOT_MAX) { c->sl_frame[so.frame & 1] = so.frame; c->sl_n[so.frame & 1] = so.n; c->sl_latest = so.frame; }
            /* (the frame shown's again: its table moving once more, a scroller's) */
            if (so.n && so.frame == c->at.frame && c->kept_ok) c->slots_live = true;
        }
        break;
    case TG_IMAGE_SHM: { double t0 = stat_now(); upload_image_shm(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); if (gpu_trace()) fprintf(stderr, "[gpu] %.1f image in (arena)\n", stat_now()); break; }
    case TG_IMAGE_YUV: { double t0 = stat_now(); upload_image_yuv(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); if (gpu_trace()) fprintf(stderr, "[gpu] %.1f video frame in (yuv)\n", stat_now()); break; }
    case TG_IMAGE_DL: { double t0 = stat_now(); upload_image_dl(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); break; }
    case TG_IMAGE_FX: { double t0 = stat_now(); upload_image_fx(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); break; }
    case TG_IMAGE_VEC: { double t0 = stat_now(); upload_image_vec(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); break; }
    case TG_READ: read_image(c, c->rx.buf, c->rx.total); break;
    case TG_CANVAS: { double t0 = stat_now(); canvas_draw(c, c->rx.buf, c->rx.total); stat_add(ST_IMAGE, t0); break; }
    case TG_LAYER: layer(c, c->rx.buf, c->rx.total); break;
    case TG_ANIM: anim_header(c, c->rx.buf, c->rx.total); break;
    case TG_ANIM_LIST: anim_list(c, c->rx.buf, c->rx.total); break;
    case TG_KEEP:
        if (c->rx.total == sizeof(TgKeep)) memcpy(&c->keep, c->rx.buf, sizeof(TgKeep));
        break;
    case TG_DAMAGE:
        if (c->rx.total == sizeof(TgDamage)) {
            memcpy(&c->damage, c->rx.buf, sizeof(TgDamage));
            c->has_damage = true;
        }
        break;
    default: break;
    }
}

static Client *client_of(uint32_t tab) {
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_clients[i] && g_clients[i]->tab == tab) return g_clients[i];
    return NULL;
}

/* ---- the UI ---------------------------------------------------------------------- */

static Window *window_of(HWND hwnd) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (hwnd && g_windows[i].hwnd == hwnd) return &g_windows[i];
    return NULL;
}

static void ui_message(void) {
    if (g_ui_rx.type == UG_WINDOW && g_ui_rx.total == sizeof(UgWindow)) {
        UgWindow u;
        memcpy(&u, g_ui_rx.buf, sizeof(u));
        HWND hwnd = (HWND)(uintptr_t)u.hwnd;
        Window *w = window_of(hwnd);
        if (u.width == 0 && u.height == 0) {
            /* The window is gone. */
            if (w) {
                if (g_be->window_gone) g_be->window_gone(hwnd);
                memset(w, 0, sizeof(*w));
            }
            return;
        }
        if (!hwnd || !IsWindow(hwnd)) return;
        for (int i = 0; i < MAX_WINDOWS && !w; i++)
            if (!g_windows[i].hwnd) {
                w = &g_windows[i];
                memset(w, 0, sizeof(*w));
                w->hwnd = hwnd;
            }
        if (!w) return;
        if (u.tab != w->tab) w->shown = false;
        w->tab = u.tab;
        w->ui = u.ui != 0;
        w->w = u.width < GPU_MAX_W ? u.width : GPU_MAX_W;
        w->h = u.height < GPU_MAX_H ? u.height : GPU_MAX_H;
        w->dirty = true;
    } else if (g_ui_rx.type == UG_SCROLL && g_ui_rx.total == sizeof(UgScroll)) {
        UgScroll q;
        memcpy(&q, g_ui_rx.buf, sizeof(q));
        Client *c = client_of(q.tab);
        if (!c) return;
        if (q.anim == 2) {
            /* (over a box: its scroller's, if the tab moved one by the wheel last; the next draw shows it) */
            if (c->nbs == GPU_MAX_BOX_STEPS) { memmove(&c->bs[0], &c->bs[1], (GPU_MAX_BOX_STEPS - 1) * sizeof(c->bs[0])); c->nbs--; }
            c->box_wheel_at = stat_now();
            c->bs[c->nbs].seq = q.seq;
            c->bs[c->nbs].dy = q.dy;
            c->bs[c->nbs].x = (int32_t)(q.cum >> 32);
            c->bs[c->nbs].y = (int32_t)(uint32_t)q.cum;
            c->nbs++;
            if (c->ss_latch && sl_n(c, c->at.frame) && c->kept_ok) c->slots_live = true;
            return;
        }
        if (q.anim) {
            /* (a step of the smooth scroll: the curve moves the content; it
             * says how far along it the tab will be once it has it) */
            if (!c->seen_valid) { c->seen_cum = q.cum - q.dy; c->seen_valid = true; }
            if (c->nsteps == GPU_MAX_STEPS) {
                /* (the tab far behind: the oldest forgotten, but not taken as
                 * seen, which put the screen back by it: the next frame that
                 * has a later one says where the tab is) */
                memmove(&c->steps[0], &c->steps[1], (GPU_MAX_STEPS - 1) * sizeof(c->steps[0]));
                c->nsteps--;
            }
            c->steps[c->nsteps].seq = q.seq;
            c->steps[c->nsteps].cum = q.cum;
            c->nsteps++;
            return;
        }
        uint32_t cap = (uint32_t)(sizeof(c->scrolls) / sizeof(c->scrolls[0]));
        if (c->nscrolls == cap) {
            /* The tab is far behind: forget the oldest (its next frame
             * puts the viewport right). */
            memmove(&c->scrolls[0], &c->scrolls[1], (cap - 1) * sizeof(c->scrolls[0]));
            c->nscrolls--;
        }
        c->scrolls[c->nscrolls].seq = q.seq;
        c->scrolls[c->nscrolls].dy = q.dy < -GPU_COORD_MAX ? -GPU_COORD_MAX : q.dy > GPU_COORD_MAX ? GPU_COORD_MAX : q.dy;
        c->nscrolls++;
        mark_dirty(c->tab);
    } else if (g_ui_rx.type == UG_SCROLL_CURVE && g_ui_rx.total == sizeof(UgScrollCurve)) {
        UgScrollCurve q;
        memcpy(&q, g_ui_rx.buf, sizeof(q));
        Client *c = client_of(q.tab);
        if (!c) return;
        ScrollCurve k = { q.t0, q.dur, q.from, q.to, q.x1, q.y1, q.x2, q.y2 };
        /* (in range: a curve's numbers are the UI's to choose, not ours to trust) */
        if (!(k.dur >= 0.0 && k.dur <= 10000.0 && fabs(k.from) < 1e15 && fabs(k.to) < 1e15 && fabs(k.x1) <= 100.0 && k.y1 > 0.0 &&
              k.x2 >= 0.0 && k.x2 <= 1.0 && fabs(k.y1) <= 10.0 && fabs(k.y2) <= 10.0 && k.t0 == k.t0))
            return;
        if (!c->seen_valid) { c->seen_cum = llround(k.from); c->seen_valid = true; }   /* (what came before it, the tab has) */
        c->curve = k;
        c->has_curve = true;
        mark_dirty(c->tab);
    } else if (g_ui_rx.type == UG_SHOT && g_ui_rx.total == sizeof(UgShot)) {
        /* What the window shows: its rows of the layer, white where it has none. */
        UgShot q;
        memcpy(&q, g_ui_rx.buf, sizeof(q));
        Window *w = window_of((HWND)(uintptr_t)q.hwnd);
        Client *c = w ? client_of(w->tab) : NULL;
        /* (the frames the tab sent first: it may have sent its last one
         * before what made the UI ask, on its own channel) */
        /* (as many as were there, not all it sends: a tab animating on its main thread sends the next frame as soon as
         * this one is taken, and the drain never ended -- the shot unanswered, the GPU process stuck) */
        for (int k_ = 0; c && k_ < 256 && big_recv(&c->chan, &c->rx) > 0; k_++) client_message(c);
        /* (kept from shot to shot: fresh buffers were a thousand page faults each) */
        static uint8_t *out, *rle;
        static size_t out_have, rle_have;
        double t0 = stat_now();
        GuShot s = { 0, 0 };
        if (c && c->target && w->h) {
            size_t out_cap = (size_t)c->width * w->h * 4;
            if (out_have < out_cap) { free(out); out = (uint8_t *)malloc(out_cap); out_have = out ? out_cap : 0; }
            uint32_t tw = 0, th = 0;
            /* (what presenting shows, the overlays on it, composited on the
             * GPU and read back; the target can differ from the tab's size if
             * a resize was made and its render failed: refused then, out only
             * ever written c->width wide) */
            static GpuTarget *shot;
            int32_t row = shown_row(c, w->h, stat_now());
            GpuOverlay ov[TG_ANIM_MAX + 1];
            uint32_t nov = overlays(c, stat_now(), (int64_t)row + c->ras_y + c->at.origin_y, ov, TG_ANIM_MAX + 1);
            if (out && g_be->composite(&shot, c->width, w->h, c->target, row, ov, nov) &&
                g_be->readback(shot, out, out_cap, &tw, &th, false) && tw == c->width && th == w->h) {
                s.width = tw;
                s.height = w->h;
            }
        }
        if (q.rle && s.width) {
            /* (as the .rle file: "CBRL", width, height, then runs of a uint16 count and B, G, R;
             * a reftest's page is mostly flat color, so kilobytes cross, not megabytes) */
            size_t n = (size_t)s.width * s.height, cap = 12 + n * 5, k = 12;
            if (rle_have < cap) { free(rle); rle = (uint8_t *)malloc(cap); rle_have = rle ? cap : 0; }
            if (rle) {
                memcpy(rle, "CBRL", 4);
                memcpy(rle + 4, &s.width, 4);
                memcpy(rle + 8, &s.height, 4);
                const uint32_t *p = (const uint32_t *)out;
                for (size_t i = 0; i < n;) {
                    uint32_t col = p[i] & 0xFFFFFFu;
                    size_t j = i + 1;
                    while (j < n && j - i < 65535 && (p[j] & 0xFFFFFFu) == col) j++;
                    uint16_t count = (uint16_t)(j - i);
                    memcpy(rle + k, &count, 2);
                    memcpy(rle + k + 2, out + i * 4, 3);
                    k += 5;
                    i = j;
                }
                big_send(&g_ui, GU_SHOT, &s, sizeof(s), rle, (uint32_t)k, NULL, 0, 5000);
            } else {
                GuShot none = { 0, 0 };
                big_send(&g_ui, GU_SHOT, &none, sizeof(none), NULL, 0, NULL, 0, 5000);
            }
        } else {
            big_send(&g_ui, GU_SHOT, &s, sizeof(s), out, s.width * s.height * 4, NULL, 0, 5000);
        }
        stat_add(ST_SHOT, t0);
    }
}

/* ---- the coordinator's grants ------------------------------------------------------ */

/* ---- the tabs' sound (media/audio_out.h AudioRing): the device's thread reads each tab's ring; a client
 * goes under g_aud_cs. CYBER_AUDIO=0: none. ---- */
static CRITICAL_SECTION g_aud_cs;
static bool g_aud_cs_on;
static void aud_lock(void) {
    if (!g_aud_cs_on) { InitializeCriticalSection(&g_aud_cs); g_aud_cs_on = true; }
    EnterCriticalSection(&g_aud_cs);
}
static bool gpu_aud_fill(float *out, int frames, double lead_ms, void *ud) {
    (void)ud;
    memset(out, 0, (size_t)frames * 2 * sizeof(float));
    bool any = false;
    EnterCriticalSection(&g_aud_cs);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        TgProps *p = g_clients[i] ? props_of(g_clients[i]) : NULL;
        if (!p) continue;
        AudioRing *a = &p->audio;
        a->lead_ms = lead_ms;
        a->rate = (uint32_t)audio_out_rate();
        uint64_t wr = __atomic_load_n(&a->wr, __ATOMIC_ACQUIRE), rd = a->rd, skip = a->skip_to;
        if (skip > rd) rd = skip;
        if (rd > wr || wr - rd > AUDIO_RING_FRAMES) rd = wr;   /* (nonsense: none) */
        uint64_t n = wr - rd;
        if (n > (uint64_t)frames) n = (uint64_t)frames;
        for (uint64_t k = 0; k < n; k++) {
            const float *s = a->pcm[(rd + k) % AUDIO_RING_FRAMES];
            out[k * 2] += s[0];
            out[k * 2 + 1] += s[1];
        }
        __atomic_store_n(&a->rd, rd + n, __ATOMIC_RELEASE);
        if (n) any = true;
        /* (a tab playing that had less than asked for: a gap heard; told, at most one line each 5 s) */
        static DWORD gap_told_;
        static long gaps_;
        if (n && n < (uint64_t)frames && wr == rd + n) {
            gaps_++;
            if (GetTickCount() - gap_told_ > 5000) {
                fprintf(stderr, "[gpu audio] a tab's sound ran out %ld times (%d frames short now)\n", gaps_, frames - (int)n);
                gap_told_ = GetTickCount();
                gaps_ = 0;
            }
        }
    }
    LeaveCriticalSection(&g_aud_cs);
    if (any) for (int s = 0; s < frames * 2; s++) out[s] = out[s] > 1.0f ? 1.0f : out[s] < -1.0f ? -1.0f : out[s];
    /* (CYBER_AUDIO_LOG=1: each second, the frames asked for and how many of them the tabs had none for) */
    static int log_ = -1;
    if (log_ < 0) { const char *e = getenv("CYBER_AUDIO_LOG"); log_ = e && e[0] == '1'; }
    if (log_) {
        static long asked_, short_;
        static DWORD last_;
        static int filled_;
        asked_ += frames;
        int got = 0;
        for (int s = frames - 1; s >= 0 && !got; s--) if (out[s * 2] != 0.0f || out[s * 2 + 1] != 0.0f) got = s + 1;
        if (any && got < frames) short_ += frames - got;
        filled_ += any;
        if (GetTickCount() - last_ > 1000) {
            fprintf(stderr, "[gpu audio] %ld frames asked, %ld short, %d fills with sound, lead %.1f ms\n", asked_, short_, filled_, lead_ms);
            asked_ = short_ = 0;
            filled_ = 0;
            last_ = GetTickCount();
        }
    }
    return any;
}
/* (each turn: a tab with sound to play starts the device) */
static void gpu_audio_poll(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_AUDIO"); on = !(e && e[0] == '0'); }
    if (!on) return;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        TgProps *p = g_clients[i] ? props_of(g_clients[i]) : NULL;
        if (!p) continue;
        uint64_t wr = __atomic_load_n(&p->audio.wr, __ATOMIC_ACQUIRE);
        if (wr > p->audio.rd && wr > p->audio.skip_to) {
            if (!g_aud_cs_on) { InitializeCriticalSection(&g_aud_cs); g_aud_cs_on = true; }
            audio_out_play(gpu_aud_fill, NULL);
            return;
        }
    }
}

static void client_free(Client *c) {
    while (c->nlazy) lazy_drop(c, c->nlazy - 1);
    for (int i = 0; i < GPU_FONT_SLOTS; i++) res_free(&c->atlas[i]);
    for (int i = 0; c->images && i < GPU_MAX_IMAGES; i++)
        if (c->images[i].p.px || c->images[i].tex) res_free(&c->images[i]);
    free(c->images);
    for (uint32_t i = 0; c->ctex && i < CAN_OWN; i++)
        if (c->ctex[i]) g_be->texture_free(c->ctex[i]);
    free(c->ctex);
    if (c->target) g_be->target_free(c->target);
    for (int k = 0; k < 2; k++)
        if (c->layer[k]) g_be->target_free(c->layer[k]);
    if (c->back) g_be->target_free(c->back);
    if (g_win_for == c) g_win_for = NULL;
    free(c->kept.cmds);
    free(c->kept.masks);
    if (c->host && g_be->host_free) g_be->host_free(c->host);
    c->host = NULL;
    if (c->pool_host && g_be->host_free) g_be->host_free(c->pool_host);
    c->pool_host = NULL;
    for (int s = 0; s < 2; s++)
        for (int k = 0; k < TG_ANIM_MAX; k++)
            if (c->anims[s][k].t) g_be->target_free(c->anims[s][k].t);
    big_free(&c->rx);
    chan_close(&c->chan);
    free(c);
}

static void grant(const CsGrant *g) {
    HANDLE s = (HANDLE)(uintptr_t)g->chan_section, e0 = (HANDLE)(uintptr_t)g->chan_ev0,
           e1 = (HANDLE)(uintptr_t)g->chan_ev1;
    if (g->kind == GRANT_UI) {
        if (g_have_ui) chan_close(&g_ui);
        g_have_ui = chan_attach(&g_ui, s, e0, e1, 1);
        return;
    }
    if (g->kind != GRANT_TAB || g->site[PROTO_SITE_MAX - 1]) return;
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS && slot < 0; i++)
        if (!g_clients[i]) slot = i;
    Client *c = (Client *)calloc(1, sizeof(Client));
    if (c) c->images = (Res *)calloc(GPU_MAX_IMAGES, sizeof(Res));
    if (slot < 0 || !c || !c->images || !chan_attach(&c->chan, s, e0, e1, 1)) {
        if (c) free(c->images);
        free(c);
        CloseHandle(s); CloseHandle(e0); CloseHandle(e1);
        return;
    }
    c->tab = g->client;
    c->rx.limit = BIG_MAX;  /* images (16384^2 RGBA) and frames (~64 MB) can be large; CLIENT_BYTES bounds what stays */
    memcpy(c->site, g->site, SITE_MAX);
    g_clients[slot] = c;
}

static void revoke(uint32_t tab) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *c = g_clients[i];
        if (!c || c->tab != tab) continue;
        aud_lock();
        g_clients[i] = NULL;
        LeaveCriticalSection(&g_aud_cs);
        client_free(c);
    }
}

/* Until the next vsync: the desktop compositor's next frame (DwmFlush), as
 * Chrome's compositor begins its frames at vsync; else a 60 Hz frame's time. */
/* (dwmapi.h's, packed as it declares it) */
typedef DWM_TIMING_INFO CbDwmTiming;

/* The display's refresh: its period and the time of its last vblank, ms on
 * the performance counter (stat_now's clock); false if DWM doesn't say. */
static bool vsync_timing(double *period, double *vblank) {
    static HRESULT (WINAPI *timing)(HWND, CbDwmTiming *);
    static bool looked;
    if (!looked) {
        looked = true;
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        if (m) timing = (HRESULT (WINAPI *)(HWND, CbDwmTiming *))(void *)GetProcAddress(m, "DwmGetCompositionTimingInfo");
    }
    if (!timing) return false;
    CbDwmTiming t;
    memset(&t, 0, sizeof(t));
    t.cbSize = sizeof(t);
    if (FAILED(timing(NULL, &t)) || !t.qpcRefreshPeriod) return false;
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    *period = (double)t.qpcRefreshPeriod * 1000.0 / (double)f.QuadPart;
    *vblank = (double)t.qpcVBlank * 1000.0 / (double)f.QuadPart;
    return *period >= 1.0 && *period < 100.0;   /* (a 500 Hz display's is 2.000 ms, give or take a count) */
}

/* When the frame presented now reaches the screen (the curve and the
 * animations are sampled for then, as Chrome's compositor draws for the
 * vsync its frame will be shown at): the vblank after the next. */

/* Until the next vsync, once per refresh: the desktop compositor's next
 * frame (DwmFlush), again if that came back within half a refresh of the
 * last present (it can return at once, and presenting faster than the
 * display queues frames whose showing then lags unevenly); else a 60 Hz
 * frame's time. */
/* The frame cadence while something moves: every vblank, or every few at a
 * display faster than this (a 1000 Hz one: every other, 500 a second), so
 * that each frame comes the same time after the last.  (Presents wait for the
 * last frame to be shown, so a faster one doesn't queue frames.)
 * CYBER_FRAME_MIN_MS to set it (3.5 was the old: 250 a second at 500 Hz). */
static double frame_min_ms(void) {
    static double v = -1.0;
    if (v < 0.0) { const char *e = getenv("CYBER_FRAME_MIN_MS"); v = e ? atof(e) : 1.5; if (v < 0.0) v = 0.0; }
    return v;
}

/* Until the vblank the next frame is for, as Chrome's compositor begins its
 * frames on the display's own vsync, not the desktop compositor's (DwmFlush
 * came back 2 to 10 ms late whenever DWM was busy, and the frames with it):
 * the display's refresh and its last vblank from DWM's timing, slept to on a
 * high-resolution timer, just past it.  Without DWM's timing, DwmFlush. */
static void wait_vsync(void) {
    static HRESULT (WINAPI *flush)(void);
    static HANDLE timer;
    static bool looked;
    static double last_target;
    if (!looked) {
        looked = true;
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        if (m) flush = (HRESULT (WINAPI *)(void))(void *)GetProcAddress(m, "DwmFlush");
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
    double period = 1000.0 / 60.0, vblank = 0.0;
    bool timed = vsync_timing(&period, &vblank);
    {
        static int told;
        if (told < 1 && gpu_trace()) { told++; fprintf(stderr, "[gpu] display refresh: %s %.3f ms (%.1f Hz)\n", timed ? "DWM says" : "assumed", period, 1000.0 / period); }
    }
    g_period = period;
    if (!timed || !timer) {
        if (gpu_trace()) fprintf(stderr, "[gpu] %.1f vsync: untimed\n", stat_now());
        if (!flush || FAILED(flush())) Sleep((DWORD)(period + 0.5));
        g_last_vsync = stat_now();
        g_show_at = g_last_vsync + period;
        g_next_read = g_last_vsync + period;
        g_next_show = g_next_read + period;
        return;
    }
    /* (the last frame on the screen first, where the driver can say: no
     * frame waits in the present queue behind another, the next drawn for
     * the vblank it will be shown at) */
    double tv0_ = stat_now();
    if (g_be->wait_presented) g_be->wait_presented(50.0);
    double tv1_ = stat_now();
    int every = (int)ceil(frame_min_ms() / period - 0.01);
    if (every < 1) every = 1;
    double step = period * every;
    /* (the vblank a step after the last frame's, or the next one if that has
     * gone by: on the display's grid) */
    double now = stat_now();
    /* (the first vblank on the display's grid, which DWM's last vblank, past or
     * a prediction, fixes, both after now and a step after the last frame's) */
    static double margin = -1.0;
    if (margin < 0.0) { const char *e_ = getenv("CYBER_VSYNC_MARGIN"); margin = e_ ? atof(e_) : 0.0; if (margin < 0.0) margin = 0.0; }
    double t_min = now + margin;   /* (0.2 was the old: a frame's work past 1.55 ms then skipped a 500 Hz vblank) */
    if (last_target + step - period * 0.5 > t_min && last_target + step - period * 0.5 < now + step + period) t_min = last_target + step - period * 0.5;
    double target = vblank + ceil((t_min - vblank) / period) * period;
    /* (the timer to a little before it, then the counter: timers wake late) */
    double wait_ms = target + 0.25 - 1.2 - stat_now();
    if (wait_ms > 0.0) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(wait_ms * 10000.0);
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, (DWORD)(wait_ms + 50.0));
        else Sleep((DWORD)(wait_ms + 0.5));
    }
    while (stat_now() < target + 0.25) YieldProcessor();
    if (gpu_trace()) fprintf(stderr, "[gpu] %.1f vsync: work %.2f since last, presented-wait %.2f, timer %.2f, target +%.2f (every %d)\n", tv0_, tv0_ - g_last_vsync, tv1_ - tv0_, stat_now() - tv1_, target - last_target, every);
    g_next_read = target + step + 0.25;
    g_next_show = target + step + (g_be->wait_presented ? 2.0 : 1.0) * period;
    last_target = target;
    g_last_vsync = stat_now();
    /* (presented now, after the vblank at target: shown at the next one, or
     * the one after with a frame ahead of it) */
    g_show_at = target + (g_be->wait_presented ? 2.0 : 1.0) * period;
}

/* The system timer at 1 ms here too, as the tab and UI ask: this process has
 * no window of its own, and Windows 11 otherwise holds its waits (the 1 ms
 * look-again between frames, the vsync timer) to the 15.6 ms tick, a stall of
 * 15-18 ms in a scroll several times a second.  Power throttling off as well:
 * EcoQoS slowed the frames while the window wasn't in front. */
static void gpu_fine_timer(void) {
    PROCESS_POWER_THROTTLING_STATE st;
    memset(&st, 0, sizeof st);
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION | PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    st.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
    /* (the frame loop above the tabs' threads, as Chrome's display compositor
     * runs: a page busy on every core while it scrolls, electrek's, took the
     * CPU from it for a whole 15 ms slice about once a wheel notch) */
    if (!getenv("CYBER_GPU_NORMAL_PRIO")) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    if (getenv("CYBER_GPU_COARSE_TIMER")) return;   /* (the old: the default tick) */
    typedef LONG(NTAPI * SetRes)(ULONG, BOOLEAN, PULONG);
    SetRes set = (SetRes)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution");
    ULONG actual = 0;
    if (set) set(5000, TRUE, &actual);   /* (100 ns units: 0.5 ms) */
}

static double slow_ms(void) {   /* (CYBER_GPU_SLOW_MS: a message traced as slow past it, 6) */
    static double m = -1.0;
    if (m < 0.0) { const char *e = getenv("CYBER_GPU_SLOW_MS"); m = e ? atof(e) : 6.0; }
    return m;
}
static double msg_margin(void) {
    static double m = -1.0;
    if (m < 0.0) { const char *e = getenv("CYBER_GPU_MSG_MARGIN_MS"); m = e ? atof(e) : 1.5; if (m < 0.0) m = 0.0; }
    return m;
}

int cb_gpu_main(int argc, char **argv) {
    gpu_fine_timer();
    /* (CYBER_SAMPLE_GPU=1 with CYBER_SAMPLE: this process sampled too, as tabs are) */
    { extern void cyber_sampler_start(void); if (getenv("CYBER_SAMPLE_GPU")) cyber_sampler_start(); }
    if (argc < 5 || strcmp(argv[1], "--chan") ||
        !chan_attach(&g_ctl, spawn_handle_from_arg(argv[2]), spawn_handle_from_arg(argv[3]),
                     spawn_handle_from_arg(argv[4]), 1)) {
        fprintf(stderr, "cb_gpu: bad arguments\n");
        return 1;
    }
    g_be = gpu_vk_backend();
    if (!g_be) {
        /* (exit code 3: the coordinator stops starting it again and tells the user) */
        fprintf(stderr, "[gpu] no usable Vulkan device: this browser draws only with a GPU\n");
        return 3;
    }
    fprintf(stderr, "[gpu] drawing with %s\n", g_be->name);
    if (getenv("CYBER_GPU_CRASH_TEST")) fprintf(stderr, "[gpu] CYBER_GPU_CRASH_TEST=%s\n", getenv("CYBER_GPU_CRASH_TEST"));
    static ChanMsg m;
    for (;;) {
        int r;
        gpu_audio_poll();
        while ((r = chan_recv(&g_ctl, &m)) > 0) {
            if (m.type == CS_GRANT && m.len == sizeof(CsGrant)) {
                CsGrant g;
                memcpy(&g, m.data, sizeof(g));
                grant(&g);
            } else if (m.type == CS_REVOKE && m.len == sizeof(CsRevoke)) {
                CsRevoke v;
                memcpy(&v, m.data, sizeof(v));
                revoke(v.client);
            } else if (m.type == CS_QUIT) {
                stat_print();
                return 0;
            }
        }
        if (r < 0) return 1;
        if (g_have_ui) {
            int got;
            while ((got = big_recv(&g_ui, &g_ui_rx)) > 0) ui_message();
            if (got < 0) {
                fprintf(stderr, "[gpu] the UI broke its channel\n");
                chan_close(&g_ui);
                g_have_ui = false;
            }
        }
        double t_in = stat_now();
        extern double g_vk_wait_ms; extern unsigned g_vk_waits;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = g_clients[i];
            int got;
            double w_in_ = g_vk_wait_ms; unsigned n_in_ = g_vk_waits;
            /* (no tab's frames held back while scrolling: one draws only the window,
             * mostly only what changed, and a present due goes first; held, the
             * page's own changes, its sidebar's, waited behind the scroll) */
            /* (while something moves at vsync: a present due comes before the
             * rest of a tab's messages, each of which can take milliseconds) */
            while (c && (got = big_recv(&c->chan, &c->rx)) > 0) {
                double tm_ = gpu_trace() ? stat_now() : 0.0;
                client_message(c);
                if (gpu_trace() && stat_now() - tm_ > slow_ms()) fprintf(stderr, "[gpu] %.1f slow message type %u (%u bytes): %.1f ms\n", tm_, (unsigned)c->rx.type, c->rx.total, stat_now() - tm_);
                /* (until CYBER_GPU_MSG_MARGIN_MS, 1.5, before the next vsync: at 0.6 of the period, a tab's queue behind
                 * the UI's loading animation went ~3 ms a refresh and Google Docs' first frame waited ~300 ms in it) */
                /* (a tab not yet shown: its first frame first -- what moves is mostly the UI's loading screen, there
                 * only until that frame; CYBER_GPU_FIRST_CUT=1 cut it too) */
                static int first_cut = -1;
                if (first_cut < 0) { const char *e = getenv("CYBER_GPU_FIRST_CUT"); first_cut = e && e[0] == '1'; }
                if (g_moving && (c->presented || first_cut) && stat_now() - g_last_vsync >= g_period - msg_margin()) break;
            }
            if (gpu_trace() && c && stat_now() - t_in > 1.0) fprintf(stderr, "[gpu] %.1f took tab %u's messages: %.1f ms (waited %.1f ms in %u waits for the GPU)\n", t_in, c->tab, stat_now() - t_in, g_vk_wait_ms - w_in_, g_vk_waits - n_in_);
            if (c && got < 0) {
                fprintf(stderr, "[gpu] tab %u broke its channel\n", c->tab);
                revoke(c->tab);
            }
        }
        /* (a smooth scroll running: its windows shown again at the next
         * vsync, the curve where it is then; a little past its end, so its
         * last place is shown) */
        bool animating = false, slots_moving = false;
        /* (whether any window was marked to be shown again this round for its animations or a scroll
         * runs, and when the soonest capped animation is next due) */
        bool anim_now = false;
        double anim_next = 0.0;
        double now = stat_now();
        g_slot_next = 0.0;
        g_slot_now = false;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = g_clients[i];
            /* (an animation the compositor runs: shown again at vsync, at 120
             * frames a second at most when nothing scrolls: a pulsing dot needs
             * no more, and a display's 500 would keep the GPU busy for it) */
            /* (the slots the tab drives: their table read, what moved drawn) */
            double ph0_ = stat_now();
            if (c && c->host_pend) host_settle(c, false);
            PH_("host_settle", ph0_);
            /* (each frame's copy starts the wait again: with a 60 fps video beside it, another's redraw waited
             * seconds, its frames copied and never shown) */
            if (c && c->nredraw && c->host_pend && now - c->redraw_since > REDRAW_WAIT_MS) host_settle(c, true);
            if (c && c->nredraw && !c->host_pend) {
                int n = c->nredraw;
                c->nredraw = 0;
                for (int k = 0; k < n; k++) redraw_image_id(c, c->redraw_ids[k]);
            }
            PH_("settle+redraws", ph0_);
            if (c && (c->slots_live || gpu_trace())) {
                double ps_ = stat_now();
                bool st_ = slots_step(c), sh_ = false;
                PH_("slots_step", ps_);
                for (int k = 0; st_ && k < MAX_WINDOWS; k++)
                    if (g_windows[k].hwnd && g_windows[k].tab == c->tab && g_windows[k].shown) sh_ = slots_moving = true;
                if (gpu_trace() && c->slots_live && (!st_ || !sh_)) {
                    static double said_;
                    if (now - said_ > 200.0) { said_ = now; fprintf(stderr, "[gpu] %.1f slots not moving: step %d shown %d\n", now, st_, sh_); }
                }
            }
            if (c && anims_live(c)) {
                bool scrolling = c->has_curve && now < c->curve.t0 + c->curve.dur + 50.0;
                for (int k = 0; k < MAX_WINDOWS; k++)
                    if (g_windows[k].hwnd && g_windows[k].tab == c->tab && g_windows[k].shown) {
                        animating = true;
                        double cap_ = (g_windows[k].ui ? 1000.0 / 60.0 : 1000.0 / 120.0) - 2.5;
                        if (scrolling || now - c->anim_shown_at >= cap_) { g_windows[k].dirty = true; c->anim_shown_at = now; anim_now = true; }
                        else if (!anim_next || c->anim_shown_at + cap_ < anim_next) anim_next = c->anim_shown_at + cap_;
                    }
            }
            if (!c || !c->has_curve) continue;
            if (now < c->curve.t0 + c->curve.dur + 50.0) {
                animating = true;
                anim_now = true;
                mark_dirty(c->tab);
            } else {
                c->has_curve = c->nsteps > 0;   /* (kept while the tab hasn't the last of it) */
            }
        }
        /* (the window the scroll is coming to, a band of it a round) */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = g_clients[i];
            double pr_ = stat_now();
            if (c && raster_ahead(c, now)) animating = anim_now = true;
            PH_("raster_ahead", pr_);
        }
        /* (animations and slots held back by their caps alone, none to show this round: slept until the
         * soonest is due, less half a refresh, not woken at each vblank in between -- at 500 Hz, 500 rounds
         * a second for 60 or 120 frames, half a core) */
        double due_ = anim_next;
        if (g_slot_next && (!due_ || g_slot_next < due_)) due_ = g_slot_next;
        bool cap_wait = (animating || slots_moving) && !anim_now && !g_slot_now && due_ > now;
        /* (the slots: paced at vsync, but no reason to break off a tab's messages for a present: theirs is drawn already) */
        g_moving = animating;
        if (cap_wait) animating = slots_moving = false;
        if (animating || slots_moving) {
            double tw = stat_now();
            wait_vsync();
            if (gpu_trace() && stat_now() - tw > 3.0) fprintf(stderr, "[gpu] %.1f waited for vsync %.1f ms\n", tw, stat_now() - tw);
            /* (the tabs' compositor threads: when this loop reads their tables next, for them to write just before) */
            for (int i = 0; i < MAX_CLIENTS; i++) {
                TgProps *p_ = g_clients[i] ? props_of(g_clients[i]) : NULL;
                if (!p_) continue;
                p_->read_show = g_next_show;
                p_->read_at = g_next_read;
            }
        }
        /* (the display's refresh, for the tabs' frames: requestAnimationFrame paced to it, as Chrome's begin at vsync) */
        {
            static double known_;
            if (!known_) { double pr_ = 0.0, vb_ = 0.0; known_ = vsync_timing(&pr_, &vb_) ? pr_ : -1.0; if (known_ > 0.0) g_period = known_; }
            for (int i = 0; i < MAX_CLIENTS; i++) {
                TgProps *p_ = g_clients[i] ? props_of(g_clients[i]) : NULL;
                if (p_ && known_ > 0.0 && p_->period != g_period) p_->period = g_period;
            }
        }
        { double pp_ = stat_now(); present_dirty(); PH_("present_dirty", pp_); }
        { double pf_ = stat_now(); fflush(stderr); PH_("fflush", pf_); }
        fflush(stderr);
        HANDLE waits[MAX_CLIENTS + 3];
        int n = 0;
        bool ready = !chan_arm(&g_ctl);
        waits[n++] = chan_event(&g_ctl);
        if (g_have_ui) {
            if (!chan_arm(&g_ui)) ready = true;
            waits[n++] = chan_event(&g_ui);
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!g_clients[i]) continue;
            if (!chan_arm(&g_clients[i]->chan)) ready = true;
            waits[n++] = chan_event(&g_clients[i]->chan);
        }
        /* (redraws waiting on a copy: looked at again in a millisecond, not at the next message) */
        bool redraws_ = false;
        for (int i = 0; i < MAX_CLIENTS && !redraws_; i++) redraws_ = g_clients[i] && g_clients[i]->nredraw;
        DWORD idle_ = INFINITE;
        if (cap_wait) {
            /* (on a high-resolution timer: a timeout's millisecond is the system tick's 15.6 ms, which at 60
             * frames a second skipped some) */
            static HANDLE cap_timer;
            if (!cap_timer) cap_timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
            double ms_ = due_ - stat_now() - 0.5 * g_period;
            if (ms_ < 0.1) ms_ = 0.1;
            LARGE_INTEGER at_;
            at_.QuadPart = -(LONGLONG)(ms_ * 10000.0);
            if (cap_timer && SetWaitableTimer(cap_timer, &at_, 0, NULL, NULL, FALSE)) waits[n++] = cap_timer;
            else idle_ = ms_ < 1.0 ? 1 : (DWORD)ms_;
        }
        if (redraws_) idle_ = 1;
        if (!ready && !animating && !slots_moving) WaitForMultipleObjects((DWORD)n, waits, FALSE, idle_);   /* (slots: the table read again at the next vsync, no message comes) */
        chan_disarm(&g_ctl);
        if (g_have_ui) chan_disarm(&g_ui);
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (g_clients[i]) chan_disarm(&g_clients[i]->chan);
    }
}
