#include "text_shaper.h"

#include <stdatomic.h>
#include <stdbool.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include <stdlib.h>
#include "bidi.h"
#include <string.h>
#include <stdio.h>
#include <math.h>

#include <pthread.h>
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#include "font_registry.h"

#include "glyph_atlas.h"

/* The tab's glyph atlas: pages of 1024 x 1024, 4 of them at most. */
#define TS_ATLAS_PAGE   1024
#define TS_ATLAS_BUDGET 4

struct TextShaper {
    uint8_t        *ttf_data;
    size_t          ttf_size;
    bool            ttf_mapped;    /* a view of the font file, not malloc()ed */
    int             font_offset;
    int             embolden;      /* synthetic bold: extra pixels per glyph */
    stbtt_fontinfo  font;
    void          (*lazy_free)(void *);   /* (font.glyph_hook_ud's, a lazy instance's) */
    const uint8_t  *colr, *cpal;   /* (the color font tables, NULL none) */
    uint32_t        colr_len, cpal_len;
    float           size_pixels;
    float           scale;
    float           adj;           /* (@font-face size-adjust: 0 or 1 none) */
    uint32_t       *ur;            /* (@font-face unicode-range: [lo, hi] pairs; NULL all) */
    int             ur_n;
    float           ascent;
    float           descent;
    float           line_gap;
    float           baseline;

    /* Thread-safe metrics (PARALLEL_STYLE_LAYOUT.md §8): measurement never
     * touches the atlas.  Both tables are insert-only and lock-free:
     *   metric_pages[cp >> 8][cp & 255] = (glyph_index + 1) << 32 | advance bits
     *   kern[] = ((g1 << 16 | g2) + 1) << 32 | (uint32_t)kern  (open addressing) */
    _Atomic(_Atomic uint64_t *) *metric_pages;
    _Atomic uint64_t *kern;
};

#define TS_METRIC_PAGES (0x110000 >> 8)
#define TS_KERN_SLOTS   (1u << 15)
#define TS_KERN_PROBES  16

/* ---- Strikes (FONT_PIPELINE_DESIGN.md) ----
 *
 * A strike is a font drawn at one size (in quarter pixels) with its
 * synthetic bold: per glyph drawn, the bitmap's box at that size and where
 * the bitmap is in the glyph atlas (until evicted; drawn again then).
 * Drawing happens on one thread (the display list's); measuring never comes
 * here. */

typedef struct {
    int      glyph_index;   /* -1: a free cell of the table */
    int      phase;         /* (drawn this many quarter pixels right of the pixel grid, 0-3: as Skia's subpixel positions) */
    int16_t  xoff, yoff;
    uint16_t bw, bh;
    GaRef    ref;           /* id -1: not in the atlas */
} StrikeGlyph;

typedef struct Strike {
    const TextShaper *face;
    int          size_q;
    int          stroke_q;  /* (-webkit-text-stroke: its width in quarter pixels, the glyphs a ring about their outlines; 0 the glyphs) */
    int          pad;       /* (and the pixels its bitmaps reach past the glyphs' boxes, each way) */
    int          embolden;
    float        scale;
    StrikeGlyph *glyphs;    /* open addressing by glyph index */
    int          count, cap;
    struct Strike *next;    /* in its hash bucket */
} Strike;

#define TS_STRIKE_BUCKETS 1024
static Strike *g_strikes[TS_STRIKE_BUCKETS];
static GlyphAtlas *g_atlas;

static uint32_t utf8_decode(const char **ptr)
{
    const unsigned char *p = (const unsigned char *)*ptr;
    uint32_t c = *p++;
    if (c < 0x80) {
        *ptr = (const char *)p;
        /* (a control character other than tab and line feed: visible, as a
         * box, CSS Text 3 4.1.1; a carriage return is a space) */
        if (c == 0x0D) return 0x20;
        if ((c > 0 && c < 0x20 && c != 0x09 && c != 0x0A) || c == 0x7F) return 0x25A1;
        return c;
    }
    if ((c & 0xE0) == 0xC0) {
        c = ((c & 0x1F) << 6) | (p[0] & 0x3F);
        *ptr = (const char *)(p + 1);
        return c;
    }
    if ((c & 0xF0) == 0xE0) {
        c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F);
        *ptr = (const char *)(p + 2);
        return c;
    }
    if ((c & 0xF8) == 0xF0) {
        c = ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        *ptr = (const char *)(p + 3);
        return c;
    }
    *ptr = (const char *)p;
    return 0xFFFD; /* replacement character */
}

static uint32_t strike_bucket(const TextShaper *s, int size_q, int stroke_q)
{
    uint32_t h = (uint32_t)((uintptr_t)s >> 4) * 0x9E3779B1u ^ (uint32_t)size_q * 0x85EBCA6Bu ^ (uint32_t)stroke_q * 0xC2B2AE35u;
    return (h ^ h >> 16) & (TS_STRIKE_BUCKETS - 1);
}

/* Font s at size_q / 4 pixels, made the first time. */
static Strike *ts_strike(const TextShaper *s, int size_q, int stroke_q)
{
    uint32_t b = strike_bucket(s, size_q, stroke_q);
    for (Strike *k = g_strikes[b]; k; k = k->next)
        if (k->face == s && k->size_q == size_q && k->stroke_q == stroke_q) return k;
    Strike *k = (Strike *)calloc(1, sizeof(Strike));
    if (!k) return NULL;
    float px = (float)size_q * 0.25f;
    k->face = s;
    k->size_q = size_q;
    k->stroke_q = stroke_q;
    k->pad = stroke_q > 0 ? (int)ceilf((float)stroke_q * 0.125f) + 1 : 0;
    k->scale = stbtt_ScaleForMappingEmToPixels(&s->font, px) * (s->adj > 0.0f ? s->adj : 1.0f);
    k->embolden = s->embolden ? (int)roundf((float)s->embolden * px / s->size_pixels) : 0;
    if (s->embolden && k->embolden < 1) k->embolden = 1;
    k->next = g_strikes[b];
    g_strikes[b] = k;
    return k;
}

static void strike_free_all(const TextShaper *s)
{
    for (int b = 0; b < TS_STRIKE_BUCKETS; b++) {
        for (Strike **p = &g_strikes[b]; *p;) {
            Strike *k = *p;
            if (k->face == s) {
                *p = k->next;
                free(k->glyphs);
                free(k);
            } else {
                p = &k->next;
            }
        }
    }
}

static bool strike_grow(Strike *k)
{
    int cap = k->cap ? k->cap * 2 : 128;
    StrikeGlyph *ng = (StrikeGlyph *)malloc((size_t)cap * sizeof(StrikeGlyph));
    if (!ng) return false;
    for (int i = 0; i < cap; i++) ng[i].glyph_index = -1;
    for (int i = 0; i < k->cap; i++) {
        if (k->glyphs[i].glyph_index < 0) continue;
        uint32_t j = ((uint32_t)k->glyphs[i].glyph_index * 4u + (uint32_t)k->glyphs[i].phase) * 0x9E3779B1u;
        while (ng[j & (cap - 1)].glyph_index >= 0) j++;
        ng[j & (cap - 1)] = k->glyphs[i];
    }
    free(k->glyphs);
    k->glyphs = ng;
    k->cap = cap;
    return true;
}

/* The vertical scale and shift that put glyph gi's outline top and bottom
 * on whole pixels (rounded from where they fall at the strike's scale), as
 * other engines' hinting does: an edge otherwise half covers a row (Ahem's
 * 0.8em ascent at 16px is 12.8px).  The plain scale for a glyph with no
 * height or one that would vanish. */
static void strike_vsnap(const Strike *k, int gi, float *sy, float *shift)
{
    *sy = k->scale;
    *shift = 0.0f;
    int x0, y0, x1, y1;
    if (!stbtt_GetGlyphBox(&k->face->font, gi, &x0, &y0, &x1, &y1) || y1 <= y0) return;
    /* (only a glyph whose top and bottom are both on the font's ascent, baseline or descent -- Ahem's boxes:
     * a letter's own edges rounded each its own way made one letter taller than the next, a flat-topped u
     * a pixel short of the o beside it, where Chrome on Windows rounds neither) */
    int asc, desc, gap;
    stbtt_GetFontVMetrics(&k->face->font, &asc, &desc, &gap);
    if (!(y1 == asc || y1 == 0 || y1 == desc) || !(y0 == asc || y0 == 0 || y0 == desc)) return;
    float top = roundf((float)y1 * k->scale), bot = roundf((float)y0 * k->scale);
    if (top <= bot) return;
    *sy = (top - bot) / (float)(y1 - y0);
    *shift = (float)y1 * *sy - top;
}

/* Glyph gi of a strike: its box measured the first time. */
static StrikeGlyph *strike_glyph_at(Strike *k, int gi, int phase)
{
    if (gi < 0) return NULL;
    if (k->count * 2 >= k->cap && !strike_grow(k)) return NULL;
    uint32_t j = ((uint32_t)gi * 4u + (uint32_t)phase) * 0x9E3779B1u;
    for (;; j++) {
        StrikeGlyph *g = &k->glyphs[j & (k->cap - 1)];
        if (g->glyph_index == gi && g->phase == phase) return g;
        if (g->glyph_index >= 0) continue;
        int ix0, iy0, ix1, iy1;
        float sy, shift;
        strike_vsnap(k, gi, &sy, &shift);
        stbtt_GetGlyphBitmapBoxSubpixel(&k->face->font, gi, k->scale, sy, (float)phase * 0.25f, shift, &ix0, &iy0, &ix1, &iy1);
        int gw = ix1 - ix0, pd = k->pad;
        g->glyph_index = gi;
        g->phase = phase;
        g->xoff = (int16_t)(ix0 - pd);
        g->yoff = (int16_t)(iy0 - pd);
        g->bw = (uint16_t)(gw > 0 ? gw + k->embolden + 2 * pd : 0);
        g->bh = (uint16_t)(iy1 > iy0 ? iy1 - iy0 + 2 * pd : 0);
        g->ref.id = -1;
        g->ref.gen = 0;
        k->count++;
        return g;
    }
}
static StrikeGlyph *strike_glyph(Strike *k, int gi) { return strike_glyph_at(k, gi, 0); }

static GlyphAtlas *ts_atlas(void)
{
    if (!g_atlas) g_atlas = glyph_atlas_create(TS_ATLAS_PAGE, TS_ATLAS_BUDGET);
    return g_atlas;
}

/* A stroked glyph's bitmap (-webkit-text-stroke): the part of each pixel within half the stroke's width of the
 * glyph's outline, centred on it as Chrome strokes it.  The glyph is rasterized at 4x (where its fill is, and as
 * snapped), each subpixel then in the ring when its own side of the outline has the other within that distance. */
static void strike_stroke(const Strike *k, const StrikeGlyph *g, uint8_t *dst, int stride)
{
    const int F = 4;
    int bw = g->bw, bh = g->bh;
    for (int y = 0; y < bh; y++) memset(dst + (size_t)y * stride, 0, (size_t)bw);
    float sy, shift;
    strike_vsnap(k, g->glyph_index, &sy, &shift);
    int hx0, hy0, hx1, hy1;
    stbtt_GetGlyphBitmapBoxSubpixel(&k->face->font, g->glyph_index, k->scale * F, sy * F, (float)g->phase * 0.25f * F, shift * F, &hx0, &hy0, &hx1, &hy1);
    int hw = hx1 - hx0, hh = hy1 - hy0;
    if (hw <= 0 || hh <= 0 || (size_t)hw * hh > 4u << 20) return;
    /* (the 4x grid of the stroked bitmap: its origin at the low-res box's, in 4x pixels) */
    int ox = g->xoff * F, oy = g->yoff * F, W = bw * F, H = bh * F;
    uint8_t *hi = (uint8_t *)calloc((size_t)hw * hh, 1);
    uint8_t *m = (uint8_t *)calloc((size_t)W * H, 1);
    if (!hi || !m) { free(hi); free(m); return; }
    stbtt_MakeGlyphBitmapSubpixel(&k->face->font, hi, hw, hh, hw, k->scale * F, sy * F, (float)g->phase * 0.25f * F, shift * F, g->glyph_index);
    for (int y = 0; y < hh; y++) {
        int Y = hy0 + y - oy;
        if (Y < 0 || Y >= H) continue;
        for (int x = 0; x < hw; x++) {
            int X = hx0 + x - ox;
            if (X >= 0 && X < W && hi[(size_t)y * hw + x] >= 128) m[(size_t)Y * W + X] = 1;
        }
    }
    free(hi);
    /* (half the width, in 4x pixels: a subpixel is in the ring when one within it is on the outline's other side) */
    float R = (float)k->stroke_q * 0.25f * 0.5f * F;
    int Ri = (int)ceilf(R);
    int no = 0, (*offs)[2] = (int (*)[2])malloc(sizeof(int[2]) * (size_t)(2 * Ri + 1) * (2 * Ri + 1));
    if (!offs) { free(m); return; }
    for (int dy = -Ri; dy <= Ri; dy++)
        for (int dx = -Ri; dx <= Ri; dx++)
            if ((float)(dx * dx + dy * dy) <= R * R + 0.25f) { offs[no][0] = dx; offs[no][1] = dy; no++; }
    uint16_t *acc = (uint16_t *)calloc((size_t)bw * bh, sizeof(uint16_t));
    if (!acc) { free(m); free(offs); return; }
    for (int Y = 0; Y < H; Y++)
        for (int X = 0; X < W; X++) {
            uint8_t v = m[(size_t)Y * W + X];
            bool ring = false;
            for (int o = 0; o < no && !ring; o++) {
                int x2 = X + offs[o][0], y2 = Y + offs[o][1];
                uint8_t v2 = x2 >= 0 && x2 < W && y2 >= 0 && y2 < H ? m[(size_t)y2 * W + x2] : 0;
                if (v2 != v) ring = true;
            }
            if (ring) acc[(size_t)(Y / F) * bw + X / F]++;
        }
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) {
            unsigned c = acc[(size_t)y * bw + x] * 255u / (unsigned)(F * F);
            dst[(size_t)y * stride + x] = (uint8_t)(c > 255 ? 255 : c);
        }
    free(acc);
    free(m);
    free(offs);
}

/* Where glyph g's bitmap is in the atlas, rasterized into it if it is not
 * there; false when it has none or there is no room. */
static bool strike_place(Strike *k, StrikeGlyph *g, GaRect *r)
{
    if (g->bw == 0 || g->bh == 0 || !ts_atlas()) return false;
    if (g->ref.id >= 0 && glyph_atlas_get(g_atlas, g->ref, r)) return true;
    if (!glyph_atlas_alloc(g_atlas, g->bw, g->bh, &g->ref, r)) {
        g->ref.id = -1;
        return false;
    }
    int stride = glyph_atlas_page_size(g_atlas);
    uint8_t *dst = glyph_atlas_page_pixels(g_atlas, r->page) + (size_t)r->y * stride + r->x;
    if (k->stroke_q > 0) {
        strike_stroke(k, g, dst, stride);
        return true;
    }
    int e = k->embolden, bw = g->bw, bh = g->bh, gw = bw - e;
    float sy, shift;
    strike_vsnap(k, g->glyph_index, &sy, &shift);
    stbtt_MakeGlyphBitmapSubpixel(&k->face->font, dst, gw, bh, stride, k->scale, sy, (float)g->phase * 0.25f, shift, g->glyph_index);
    /* Coverage of a percent or less is none, as the contrast tables of
     * other engines' text make it (an outline just past a pixel's edge
     * would otherwise tint it). */
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < gw; x++)
            if (dst[y * stride + x] <= 2) dst[y * stride + x] = 0;
    /* Synthetic bold: smear each row right by `e` pixels (max filter). */
    for (int y = 0; e > 0 && y < bh; y++) {
        uint8_t *row = dst + y * stride;
        for (int x = bw - 1; x >= 0; x--) {
            uint8_t m = 0;
            for (int i = 0; i <= e; i++) {
                int sx = x - i;
                if (sx >= 0 && sx < gw && row[sx] > m) m = row[sx];
            }
            row[x] = m;
        }
    }
    return true;
}

/* The font that draws a glyph: owner 0 is the shaper itself, owner k + 1 is
 * fallback k of the font registry. */
static __thread TextShaper *t_chain[6];
static __thread int t_chain_n;
static __thread float t_chain_k[6];   /* (font-size-adjust: each list font's size against the first's) */
static __thread int t_emo;          /* (font-variant-emoji: 1 text, 2 emoji, 3 unicode) */
static __thread uint32_t t_vs;      /* (the variation selector after the code point: FE0E, FE0F, else 0) */
static __thread bool t_zwj;         /* (the code point follows a ZWJ: in a sequence) */
void text_shaper_set_emoji(int mode) { t_emo = mode; }
void text_shaper_set_chain(TextShaper *const *fonts, int n)
{
    t_emo = 0;
    t_vs = 0;
    if (n < 0 || !fonts) n = 0;
    if (n > 6) n = 6;
    for (int i = 0; i < n; i++) { t_chain[i] = fonts[i]; t_chain_k[i] = 1.0f; }
    t_chain_n = n;
}
float text_shaper_x_height(const TextShaper *s);
float text_shaper_cap_height(const TextShaper *s);
/* (font-size-adjust by metric m, 0 ex 1 cap: each font of the list as big as makes its m the first's) */
void text_shaper_chain_adjust(int m)
{
    float m0 = 0.0f;
    for (int i = 0; i < t_chain_n; i++) {
        float v = t_chain[i] ? (m == 1 ? text_shaper_cap_height(t_chain[i]) : text_shaper_x_height(t_chain[i])) : 0.0f;
        if (i == 0) { m0 = v; continue; }
        t_chain_k[i] = m0 > 0.0f && v > 0.0f ? m0 / v : 1.0f;
    }
}
/* (cp within the font's unicode-range) */
static bool ts_in(const TextShaper *s, uint32_t cp)
{
    if (!s->ur) return true;
    for (int i = 0; i < s->ur_n; i++) if (cp >= s->ur[2 * i] && cp <= s->ur[2 * i + 1]) return true;
    return false;
}
struct TextShaper *font_registry_slot(int slot);
int font_registry_resolve_chain(const char *family_list, int weight, bool italic, int *out, int max);
uint32_t font_registry_face_generation(void);
/* (the system's color emoji font, by the generic family "emoji"; NULL none) */
static TextShaper *ts_emoji_font(void)
{
    static __thread TextShaper *f;
    static __thread uint32_t gen = 0xFFFFFFFFu;
    uint32_t g = font_registry_face_generation();
    if (gen != g) {
        gen = g;
        f = NULL;
        int slots[6];
        int n = font_registry_resolve_chain("emoji", 400, false, slots, 6);
        for (int k = 0; k < n && !f; k++) { TextShaper *c = font_registry_slot(slots[k]); if (c && c->colr) f = c; }
    }
    return f;
}
static TextShaper *ts_owner_shaper(const TextShaper *s, int owner)
{
    if (owner == 239) { TextShaper *e = ts_emoji_font(); return e ? e : (TextShaper *)s; }   /* (emoji presentation, the system's emoji font) */
    if (owner >= 240) return owner - 240 < t_chain_n ? t_chain[owner - 240] : (TextShaper *)s;   /* (the font-family list's) */
    return owner == 0 ? (TextShaper *)s : font_registry_fallback(owner - 1);
}

/* Glyph index and advance (at the loaded size) of a codepoint, and which
 * font has it: the shaper, else the first registry fallback that does, else
 * the shaper's replacement glyph.  Safe from any thread. */
static void ts_metric_owned(const TextShaper *s, uint32_t cp, int *glyph_index, float *xadvance,
                            int *owner_out)
{
    if (cp > 0x10FFFF) cp = 0xFFFD;
    _Atomic uint64_t *page = atomic_load_explicit(&s->metric_pages[cp >> 8], memory_order_acquire);
    if (!page) {
        _Atomic uint64_t *fresh = calloc(256, sizeof(uint64_t));
        _Atomic uint64_t *expected = NULL;
        if (atomic_compare_exchange_strong_explicit(&s->metric_pages[cp >> 8], &expected, fresh,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            page = fresh;
        } else {
            free(fresh);
            page = expected;
        }
    }
    uint64_t v = atomic_load_explicit(&page[cp & 255], memory_order_relaxed);
    if (!v) {
        const TextShaper *f = s;
        int owner = 0;
        int gi = ts_in(s, cp) ? stbtt_FindGlyphIndex(&s->font, (int)cp) : 0;
        bool alias_ = false;
        if (gi == 0 && cp == 0x2011 && ts_in(s, 0x2010)) { gi = stbtt_FindGlyphIndex(&s->font, 0x2010); alias_ = gi != 0; }   /* (a non-breaking hyphen: the font's hyphen) */
        if (gi == 0 && cp >= ' ' && cp != 0xFFFD) {   /* (a font with no space: the next one's) */
            int n = font_registry_fallback_count();
            for (int k = 0; k < n && n <= 254; k++) {
                const TextShaper *fb = font_registry_fallback(k);
                if (!fb || fb == s) continue;
                int g2 = stbtt_FindGlyphIndex(&fb->font, (int)cp);
                if (g2) { f = fb; owner = k + 1; gi = g2; break; }
            }
        }
        if (gi == 0 && cp != ' ') gi = stbtt_FindGlyphIndex(&s->font, 0xFFFD);
        int advance, lsb;
        stbtt_GetGlyphHMetrics(&f->font, gi, &advance, &lsb);
        float xa = (float)advance * f->scale + (float)f->embolden;
        uint32_t bits;
        memcpy(&bits, &xa, sizeof(bits));
        v = ((uint64_t)owner << 56) | ((uint64_t)((uint32_t)(gi + 1) & 0xFFFFFF) << 32) | bits;
        /* (bit 55: the font itself lacks it) */
        if (!alias_ && (owner != 0 || !ts_in(s, cp) || stbtt_FindGlyphIndex(&s->font, (int)cp) == 0)) v |= (uint64_t)1 << 55;
        atomic_store_explicit(&page[cp & 255], v, memory_order_relaxed);
    }
    if (t_chain_n > 0 && (v >> 55 & 1) && cp >= ' ') {
        /* (the element's other fonts first: not cached, the list being the element's) */
        for (int k = 0; k < t_chain_n; k++) {
            const TextShaper *cf = t_chain[k];
            if (!cf || cf == s || !ts_in(cf, cp)) continue;
            int g2 = stbtt_FindGlyphIndex(&cf->font, (int)cp);
            if (!g2) continue;
            int adv2, lsb2;
            stbtt_GetGlyphHMetrics(&cf->font, g2, &adv2, &lsb2);
            *glyph_index = g2;
            if (owner_out) *owner_out = 240 + k;
            *xadvance = ((float)adv2 * cf->scale + (float)cf->embolden) * t_chain_k[k];
            return;
        }
    }
    *glyph_index = (int)((v >> 32) & 0x7FFFFF) - 1;
    if (owner_out) *owner_out = (int)(v >> 56) & 0xFF;
    uint32_t bits = (uint32_t)v;
    memcpy(xadvance, &bits, sizeof(*xadvance));
}

/* ---- OpenType GSUB: the features asked for, as one glyph map per font
 * (single substitutions, an alternate set's first, through extensions) ---- */
static __thread uint32_t t_ot_tags[24];
static __thread int t_ot_n;
static __thread uint64_t t_ot_key;   /* (the tags' hash) */

static __thread bool t_no_kern;   /* (the features asked for have no kerning) */
void text_shaper_set_features(const uint32_t *tags, int n)
{
    if (n < 0) n = 0;
    if (n > 24) n = 24;
    uint64_t key = 1469598103934665603ull;
    bool kern_ = n == 0;
    for (int i = 0; i < n; i++) {
        t_ot_tags[i] = tags[i]; key = (key ^ tags[i]) * 1099511628211ull;
        if (tags[i] == 0x6B65726Eu || tags[i] == 0x766B726Eu) kern_ = true;   /* (kern, vkrn) */
    }
    t_no_kern = !kern_;
    t_ot_n = n;
    t_ot_key = key;
}

/* (the next code point of [*p, e)) */
static uint32_t ts_utf8_next_(const char **p, const char *e)
{
    const unsigned char *u = (const unsigned char *)*p;
    if (u >= (const unsigned char *)e) return 0;
    uint32_t c = u[0];
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if ((const char *)u + n > e) { *p = e; return 0xFFFD; }
    if (n == 2) c = ((c & 0x1F) << 6) | (u[1] & 0x3F);
    else if (n == 3) c = ((c & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);
    else if (n == 4) c = ((c & 0x07) << 18) | ((u[1] & 0x3F) << 12) | ((u[2] & 0x3F) << 6) | (u[3] & 0x3F);
    *p = (const char *)u + n;
    return c;
}

/* (a ligature: its first glyph, the others, the glyph they make) */
typedef struct { uint16_t first, n, comp[31], lig; uint32_t ord; } OtLig;   /* (up to 32 glyphs: icon fonts spell words) */
static int ot_lig_cmp(const void *a, const void *b)
{
    const OtLig *x = (const OtLig *)a, *y = (const OtLig *)b;
    if (x->first != y->first) return x->first < y->first ? -1 : 1;
    return x->ord < y->ord ? -1 : x->ord > y->ord;
}
/* (keyed by the font file, not the size: s is the font's data) */
typedef struct { const void *s; uint64_t key; uint16_t *map; int n; OtLig *ligs; int nlig; int16_t *gdx, *gda; } OtMap;
/* (this thread's last lookup) */
static __thread const void *t_last_s;
static __thread uint64_t t_last_key;
static __thread const OtMap *t_last;
static __thread OtLig *t_build_ligs;
static __thread int16_t *t_build_gdx, *t_build_gda;   /* (the GPOS adjustments built with it) */
static __thread float t_gp_dx;                         /* (the last glyph's x placement, px at the font's scale) */
static __thread int t_build_nlig, t_build_cap;
static OtMap g_otmaps[1024];
static int g_otmaps_n;
static pthread_mutex_t g_ot_mu = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t ot_rd16(const uint8_t *d, size_t sz, size_t o) { return o + 2 <= sz ? (uint32_t)((d[o] << 8) | d[o + 1]) : 0; }
static inline uint32_t ot_rd32(const uint8_t *d, size_t sz, size_t o) { return o + 4 <= sz ? ((uint32_t)d[o] << 24) | ((uint32_t)d[o + 1] << 16) | ((uint32_t)d[o + 2] << 8) | d[o + 3] : 0; }

/* (glyph g's index in a coverage table, -1 when not covered) */
static int ot_coverage(const uint8_t *d, size_t sz, size_t cov, uint32_t g)
{
    uint32_t fmt = ot_rd16(d, sz, cov), n = ot_rd16(d, sz, cov + 2);
    if (fmt == 1) {
        int lo = 0, hi = (int)n - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            uint32_t v = ot_rd16(d, sz, cov + 4 + 2 * (size_t)mid);
            if (v == g) return mid;
            if (v < g) lo = mid + 1; else hi = mid - 1;
        }
    } else if (fmt == 2) {
        int lo = 0, hi = (int)n - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            size_t r = cov + 4 + 6 * (size_t)mid;
            uint32_t a = ot_rd16(d, sz, r), b = ot_rd16(d, sz, r + 2);
            if (g < a) hi = mid - 1;
            else if (g > b) lo = mid + 1;
            else return (int)(ot_rd16(d, sz, r + 4) + (g - a));
        }
    }
    return -1;
}

static uint16_t *ot_build(const TextShaper *s, const uint32_t *tags, int ntags)
{
    const uint8_t *d = s->font.data;
    size_t sz = s->ttf_size;
    uint32_t gsub = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font.fontstart, "GSUB");
    int N = s->font.numGlyphs;
    if (!gsub || N <= 0 || N > 65536 || gsub >= sz) return NULL;
    size_t fl = gsub + ot_rd16(d, sz, gsub + 6), ll = gsub + ot_rd16(d, sz, gsub + 8);
    uint32_t nl = ot_rd16(d, sz, ll);
    if (!nl || nl > 4096) return NULL;
    uint8_t *use = (uint8_t *)calloc(nl, 1);
    if (!use) return NULL;
    uint32_t nf = ot_rd16(d, sz, fl);
    /* (the features a language system has: each script's for the language asked (0x02 then its tag), else its default one,
     * else all its own; every one when the font lists no scripts) */
    uint32_t lang = 0;
    for (int k = 0; k + 1 < ntags; k++) if (tags[k] == 0x02000000u) lang = tags[k + 1];
    uint8_t *fok = nf ? (uint8_t *)calloc(nf, 1) : NULL;
    size_t sl = gsub + ot_rd16(d, sz, gsub + 4);
    uint32_t nsc = ot_rd16(d, sz, sl);
    bool by_ls = fok && nsc > 0 && nsc < 512;
    /* (a language asked for that some script has: only the scripts that have it) */
    bool lang_any = false;
    for (uint32_t i = 0; by_ls && lang && i < nsc && !lang_any; i++) {
        size_t so = sl + ot_rd16(d, sz, sl + 2 + 6 * (size_t)i + 4);
        uint32_t nls = ot_rd16(d, sz, so + 2);
        for (uint32_t j = 0; j < nls && j < 512; j++) if (ot_rd32(d, sz, so + 4 + 6 * (size_t)j) == lang) lang_any = true;
    }
    for (uint32_t i = 0; by_ls && i < nsc; i++) {
        size_t so = sl + ot_rd16(d, sz, sl + 2 + 6 * (size_t)i + 4);
        uint32_t dls = ot_rd16(d, sz, so), nls = ot_rd16(d, sz, so + 2);
        size_t pick = 0;
        for (uint32_t j = 0; lang && j < nls && j < 512; j++)
            if (ot_rd32(d, sz, so + 4 + 6 * (size_t)j) == lang) pick = so + ot_rd16(d, sz, so + 4 + 6 * (size_t)j + 4);
        if (!pick && lang_any) continue;
        if (!pick && dls) pick = so + dls;
        for (uint32_t j = 0; j <= (pick ? 0u : nls) && j < 512; j++) {
            size_t ls = pick ? pick : j < nls ? so + ot_rd16(d, sz, so + 4 + 6 * (size_t)j + 4) : 0;
            if (!ls) break;
            uint32_t req = ot_rd16(d, sz, ls + 2), nfi = ot_rd16(d, sz, ls + 4);
            if (req < nf) fok[req] = 1;
            for (uint32_t q = 0; q < nfi && q < 4096; q++) { uint32_t fi = ot_rd16(d, sz, ls + 6 + 2 * (size_t)q); if (fi < nf) fok[fi] = 1; }
        }
    }
    for (uint32_t i = 0; i < nf && i < 4096; i++) {
        size_t fr = fl + 2 + 6 * (size_t)i;
        uint32_t tag = ot_rd32(d, sz, fr);
        bool want = false;
        int fval = 1;
        if (by_ls && !fok[i]) continue;
        for (int k = 0; k < ntags && !want; k++)
            if (tags[k] == tag && !(k > 0 && tags[k - 1] == 0x02000000u)) {
                want = true;
                /* (a value of its own: the pseudo tag after it, 0x01 then the value) */
                if (k + 1 < ntags && (tags[k + 1] >> 24) == 0x01) fval = (int)(tags[k + 1] & 0xFF);
            }
        if (!want) continue;
        size_t ft = fl + ot_rd16(d, sz, fr + 4);
        uint32_t cnt = ot_rd16(d, sz, ft + 2);
        for (uint32_t k = 0; k < cnt && k < 1024; k++) {
            uint32_t li = ot_rd16(d, sz, ft + 4 + 2 * (size_t)k);
            if (li < nl) use[li] = (uint8_t)(fval > 0 ? fval : 1);
        }
    }
    uint16_t *map = (uint16_t *)malloc((size_t)N * sizeof(uint16_t));
    if (!map) { free(use); free(fok); return NULL; }
    for (int g = 0; g < N; g++) map[g] = (uint16_t)g;
    bool any = false;
    for (uint32_t li = 0; li < nl; li++) {
        if (!use[li]) continue;
        size_t lk = ll + ot_rd16(d, sz, ll + 2 + 2 * (size_t)li);
        uint32_t type = ot_rd16(d, sz, lk), nsub = ot_rd16(d, sz, lk + 4);
        for (uint32_t k = 0; k < nsub && k < 256; k++) {
            size_t st = lk + ot_rd16(d, sz, lk + 6 + 2 * (size_t)k);
            uint32_t t = type;
            if (t == 7) { t = ot_rd16(d, sz, st + 2); st = st + ot_rd32(d, sz, st + 4); }
            if (t == 4) {
                /* (ligatures: each covered first glyph's sets) */
                size_t cov4 = st + ot_rd16(d, sz, st + 2);
                uint32_t nset = ot_rd16(d, sz, st + 4);
                uint32_t cf = ot_rd16(d, sz, cov4), cn = ot_rd16(d, sz, cov4 + 2);
                for (uint32_t ci = 0, idx = 0; ci < cn && ci < 65536; ci++) {
                    uint32_t ga = 0, gb = 0;
                    if (cf == 1) { ga = gb = ot_rd16(d, sz, cov4 + 4 + 2 * (size_t)ci); }
                    else if (cf == 2) { size_t r = cov4 + 4 + 6 * (size_t)ci; ga = ot_rd16(d, sz, r); gb = ot_rd16(d, sz, r + 2); idx = ot_rd16(d, sz, r + 4); }
                    else break;
                    for (uint32_t g = ga; g <= gb && g < 65536; g++, idx++) {
                        if (idx >= nset) break;
                        size_t ls = st + ot_rd16(d, sz, st + 6 + 2 * (size_t)idx);
                        uint32_t nl2 = ot_rd16(d, sz, ls);
                        for (uint32_t li2 = 0; li2 < nl2 && li2 < 256; li2++) {
                            size_t lg = ls + ot_rd16(d, sz, ls + 2 + 2 * (size_t)li2);
                            uint32_t lgl = ot_rd16(d, sz, lg), cc = ot_rd16(d, sz, lg + 2);
                            if (cc < 2 || cc > 32) continue;
                            if (t_build_nlig == t_build_cap) {
                                int nc = t_build_cap ? t_build_cap * 2 : 64;
                                OtLig *nlp = (OtLig *)realloc(t_build_ligs, (size_t)nc * sizeof(OtLig));
                                if (!nlp) continue;
                                t_build_ligs = nlp;
                                t_build_cap = nc;
                            }
                            OtLig *L = &t_build_ligs[t_build_nlig++];
                            L->first = (uint16_t)g;
                            L->n = (uint16_t)(cc - 1);
                            for (uint32_t q = 0; q + 1 < cc; q++) L->comp[q] = (uint16_t)ot_rd16(d, sz, lg + 4 + 2 * (size_t)q);
                            L->lig = (uint16_t)lgl;
                            L->ord = (uint32_t)(t_build_nlig - 1);
                        }
                    }
                    if (cf == 1) idx = ci + 1;
                }
                continue;
            }
            if (t != 1 && t != 3) continue;
            uint32_t fmt = ot_rd16(d, sz, st);
            size_t cov = st + ot_rd16(d, sz, st + 2);
            for (int g = 0; g < N; g++) {
                int c = ot_coverage(d, sz, cov, map[g]);
                if (c < 0) continue;
                uint32_t to = map[g];
                if (t == 1 && fmt == 1) to = (map[g] + ot_rd16(d, sz, st + 4)) & 0xFFFF;
                else if (t == 1 && fmt == 2) { if ((uint32_t)c < ot_rd16(d, sz, st + 4)) to = ot_rd16(d, sz, st + 6 + 2 * (size_t)c); }
                else if (t == 3) {
                    if ((uint32_t)c < ot_rd16(d, sz, st + 4)) {
                        size_t as = st + ot_rd16(d, sz, st + 6 + 2 * (size_t)c);
                        /* (the feature's value: the alternate, from 1) */
                        uint32_t alt = use[li] ? (uint32_t)use[li] - 1 : 0;
                        if (alt < ot_rd16(d, sz, as)) to = ot_rd16(d, sz, as + 2 + 2 * (size_t)alt);
                    }
                }
                if ((int)to < N && to != map[g]) { map[g] = (uint16_t)to; any = true; }
            }
        }
    }
    free(use); free(fok);
    if (!any && !t_build_nlig) { free(map); return NULL; }
    return map;
}

/* (GPOS single adjustments of the features asked for: each glyph's x
 * placement and x advance change in font units; false when none) */
static bool ot_build_gpos(const TextShaper *s, const uint32_t *tags, int ntags, int16_t **gdx, int16_t **gda)
{
    *gdx = *gda = NULL;
    const uint8_t *d = s->font.data;
    size_t sz = s->ttf_size;
    uint32_t gpos = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font.fontstart, "GPOS");
    int N = s->font.numGlyphs;
    if (!gpos || N <= 0 || N > 65536 || gpos >= sz) return false;
    size_t fl = gpos + ot_rd16(d, sz, gpos + 6), ll = gpos + ot_rd16(d, sz, gpos + 8);
    uint32_t nl = ot_rd16(d, sz, ll), nf = ot_rd16(d, sz, fl);
    if (!nl || nl > 4096) return false;
    uint8_t *use = (uint8_t *)calloc(nl, 1);
    if (!use) return false;
    bool anyf = false;
    for (uint32_t i = 0; i < nf && i < 4096; i++) {
        size_t fr = fl + 2 + 6 * (size_t)i;
        uint32_t tag = ot_rd32(d, sz, fr);
        bool want = false;
        for (int k = 0; k < ntags && !want; k++) want = tags[k] == tag && !(k + 1 < ntags && tags[k + 1] == 0x01000000u);
        if (!want) continue;
        size_t ft = fl + ot_rd16(d, sz, fr + 4);
        uint32_t cnt = ot_rd16(d, sz, ft + 2);
        for (uint32_t k = 0; k < cnt && k < 1024; k++) {
            uint32_t li = ot_rd16(d, sz, ft + 4 + 2 * (size_t)k);
            if (li < nl) { use[li] = 1; anyf = true; }
        }
    }
    if (!anyf) { free(use); return false; }
    int16_t *dx = (int16_t *)calloc((size_t)N, sizeof(int16_t)), *da = (int16_t *)calloc((size_t)N, sizeof(int16_t));
    bool any = false;
    for (uint32_t li = 0; dx && da && li < nl; li++) {
        if (!use[li]) continue;
        size_t lk = ll + ot_rd16(d, sz, ll + 2 + 2 * (size_t)li);
        uint32_t type = ot_rd16(d, sz, lk), nsub = ot_rd16(d, sz, lk + 4);
        for (uint32_t k = 0; k < nsub && k < 256; k++) {
            size_t st = lk + ot_rd16(d, sz, lk + 6 + 2 * (size_t)k);
            uint32_t t = type;
            if (t == 9) { t = ot_rd16(d, sz, st + 2); st = st + ot_rd32(d, sz, st + 4); }
            if (t != 1) continue;
            uint32_t fmt = ot_rd16(d, sz, st), vf = ot_rd16(d, sz, st + 4);
            size_t cov = st + ot_rd16(d, sz, st + 2);
            uint32_t vsz = 0;
            for (int b = 0; b < 8; b++) if (vf & (1u << b)) vsz += 2;
            /* (the x placement, then the x advance, in the record's order) */
            size_t oxp = 0, oxa = (vf & 1) ? 2 : 0;
            if (vf & 2) oxa += 2;
            for (int g = 0; g < N; g++) {
                int c = ot_coverage(d, sz, cov, (uint32_t)g);
                if (c < 0) continue;
                size_t vr = fmt == 1 ? st + 6 : fmt == 2 && (uint32_t)c < ot_rd16(d, sz, st + 6) ? st + 8 + (size_t)c * vsz : 0;
                if (!vr) continue;
                if (vf & 1) { dx[g] = (int16_t)(dx[g] + (int16_t)ot_rd16(d, sz, vr + oxp)); any = true; }
                if (vf & 4) { da[g] = (int16_t)(da[g] + (int16_t)ot_rd16(d, sz, vr + oxa)); any = true; }
            }
        }
    }
    free(use);
    if (!any) { free(dx); free(da); return false; }
    *gdx = dx; *gda = da;
    return true;
}

/* (the map for font s and the features set now; NULL: none changes a glyph) */
static const uint16_t *ot_map_for(const TextShaper *s, int *n)
{
    if (t_ot_n <= 0) return NULL;
    uint64_t key = t_ot_key;
    const void *fk = s->font.data + s->font.fontstart;
    if (t_last && t_last_s == fk && t_last_key == key) { *n = t_last->n; return t_last->map; }
    const uint16_t *m = NULL;
    pthread_mutex_lock(&g_ot_mu);
    for (int i = 0; i < g_otmaps_n; i++)
        if (g_otmaps[i].s == fk && g_otmaps[i].key == key) {
            m = g_otmaps[i].map; *n = g_otmaps[i].n;
            t_last = &g_otmaps[i]; t_last_s = fk; t_last_key = key;
            pthread_mutex_unlock(&g_ot_mu);
            return m;
        }
    pthread_mutex_unlock(&g_ot_mu);
    t_build_ligs = NULL;
    t_build_nlig = t_build_cap = 0;
    uint16_t *built = ot_build(s, t_ot_tags, t_ot_n);
    ot_build_gpos(s, t_ot_tags, t_ot_n, &t_build_gdx, &t_build_gda);
    pthread_mutex_lock(&g_ot_mu);
    if (g_otmaps_n < (int)(sizeof g_otmaps / sizeof g_otmaps[0])) {
        g_otmaps[g_otmaps_n].s = fk;
        g_otmaps[g_otmaps_n].key = key;
        if (t_build_nlig > 1) qsort(t_build_ligs, (size_t)t_build_nlig, sizeof(OtLig), ot_lig_cmp);
        t_last = &g_otmaps[g_otmaps_n]; t_last_s = fk; t_last_key = key;
        g_otmaps[g_otmaps_n].map = built;
        g_otmaps[g_otmaps_n].n = s->font.numGlyphs;
        g_otmaps[g_otmaps_n].ligs = t_build_ligs;
        g_otmaps[g_otmaps_n].nlig = t_build_nlig;
        g_otmaps[g_otmaps_n].gdx = t_build_gdx;
        g_otmaps[g_otmaps_n].gda = t_build_gda;
        t_build_gdx = t_build_gda = NULL;
        g_otmaps_n++;
    } else { free(t_build_ligs); free(t_build_gdx); free(t_build_gda); t_build_gdx = t_build_gda = NULL; }
    t_build_ligs = NULL;
    pthread_mutex_unlock(&g_ot_mu);
    *n = s->font.numGlyphs;
    return built;
}

/* (whether feature tag gives every character of the text a glyph of its own: subs / sups, all or none) */
bool text_shaper_feature_covers(const TextShaper *s, uint32_t tag, const char *utf8, size_t n)
{
    if (!s || !utf8) return false;
    uint32_t sv[24];
    memcpy(sv, t_ot_tags, sizeof sv);
    int sn = t_ot_n;
    uint64_t sk = t_ot_key;
    text_shaper_set_features(&tag, 1);
    int mn = 0;
    const uint16_t *map = ot_map_for(s, &mn);
    bool ok = map != NULL;
    for (const char *p = utf8, *e = utf8 + n; ok && p < e;) {
        const char *at = p;
        uint32_t cp = ts_utf8_next_(&p, e);
        if (p == at) break;
        if (cp == '\n' || cp == '\r' || cp == '\t') continue;
        int g = stbtt_FindGlyphIndex(&s->font, (int)cp);
        if (!g || g >= mn || map[g] == g) ok = false;
    }
    memcpy(t_ot_tags, sv, sizeof sv);
    t_ot_n = sn;
    t_ot_key = sk;
    return ok;
}

/* (the ligatures for font s and the features now, by first glyph) */
static const OtLig *ot_ligs_for(const TextShaper *s, int *n)
{
    *n = 0;
    if (t_ot_n <= 0) return NULL;
    int nm = 0;
    (void)ot_map_for(s, &nm);
    const void *fk = s->font.data + s->font.fontstart;
    if (t_last && t_last_s == fk && t_last_key == t_ot_key) { *n = t_last->nlig; return t_last->ligs; }
    return NULL;
}

static void ts_metric(const TextShaper *s, uint32_t cp, int *glyph_index, float *xadvance, int *owner_out);
/* (a ligature starting with glyph gi at p (the next code points to end):
 * its glyph and advance, *p moved past the others; false when none) */
static bool ts_ligature(const TextShaper *s, int gi, const char **p, const char *end, int *lig, float *xa)
{
    int nl = 0;
    const OtLig *L = ot_ligs_for(s, &nl);
    if (!L || nl <= 0) return false;
    /* (the first with this first glyph: the sort kept each glyph's order) */
    int lo = 0, hi = nl;
    while (lo < hi) { int md = (lo + hi) / 2; if (L[md].first < gi) lo = md + 1; else hi = md; }
    for (int i = lo; i < nl && L[i].first == gi; i++) {
        const char *q = *p;
        bool ok = true;
        for (int c = 0; c < L[i].n && ok; c++) {
            if (q >= end) { ok = false; break; }
            uint32_t cp = utf8_decode(&q);
            int g2, o2;
            float x2;
            ts_metric(s, cp, &g2, &x2, &o2);
            ok = o2 == 0 && g2 == L[i].comp[c];
        }
        if (!ok || q > end) continue;
        *p = q;
        *lig = L[i].lig;
        int advance, lsb;
        stbtt_GetGlyphHMetrics(&s->font, *lig, &advance, &lsb);
        *xa = (float)advance * s->scale + (float)s->embolden;
        return true;
    }
    return false;
}

static __thread int t_force_gi = -1;   /* (the glyph ts_emit_glyph draws next, a ligature's) */
static __thread float t_force_xa;

/* (a code point's glyph and advance, the features' substitutions applied) */
/* (Emoji_Presentation=Yes, roughly: the BMP's few, most of the astral pictographs) */
static bool ts_emoji_default(uint32_t c)
{
    static const uint32_t r[] = { 0x231A,0x231B, 0x23E9,0x23EC, 0x23F0,0x23F0, 0x23F3,0x23F3, 0x25FD,0x25FE, 0x2614,0x2615, 0x2648,0x2653,
        0x267F,0x267F, 0x2693,0x2693, 0x26A1,0x26A1, 0x26AA,0x26AB, 0x26BD,0x26BE, 0x26C4,0x26C5, 0x26CE,0x26CE, 0x26D4,0x26D4, 0x26EA,0x26EA,
        0x26F2,0x26F3, 0x26F5,0x26F5, 0x26FA,0x26FA, 0x26FD,0x26FD, 0x2705,0x2705, 0x270A,0x270B, 0x2728,0x2728, 0x274C,0x274C, 0x274E,0x274E,
        0x2753,0x2755, 0x2757,0x2757, 0x2795,0x2797, 0x27B0,0x27B0, 0x27BF,0x27BF, 0x2B1B,0x2B1C, 0x2B50,0x2B50, 0x2B55,0x2B55,
        0x1F004,0x1F004, 0x1F0CF,0x1F0CF, 0x1F18E,0x1F18E, 0x1F191,0x1F19A, 0x1F300,0x1F320, 0x1F32D,0x1F335, 0x1F337,0x1F37C, 0x1F37E,0x1F393,
        0x1F3A0,0x1F3CA, 0x1F3CF,0x1F3D3, 0x1F3E0,0x1F3F0, 0x1F3F4,0x1F3F4, 0x1F3F8,0x1F43E, 0x1F440,0x1F440, 0x1F442,0x1F4FC, 0x1F4FF,0x1F53D,
        0x1F54B,0x1F54E, 0x1F550,0x1F567, 0x1F57A,0x1F57A, 0x1F595,0x1F596, 0x1F5A4,0x1F5A4, 0x1F5FB,0x1F64F, 0x1F680,0x1F6C5, 0x1F6CC,0x1F6CC,
        0x1F6D0,0x1F6D2, 0x1F6D5,0x1F6DF, 0x1F6EB,0x1F6EC, 0x1F6F4,0x1F6FC, 0x1F7E0,0x1F7F0, 0x1F90C,0x1F93A, 0x1F93C,0x1F945, 0x1F947,0x1F9FF,
        0x1FA70,0x1FAFF };
    for (size_t i = 0; i < sizeof r / sizeof r[0]; i += 2) if (c >= r[i] && c <= r[i + 1]) return true;
    return false;
}

static void ts_metric(const TextShaper *s, uint32_t cp, int *glyph_index, float *xadvance, int *owner_out)
{
    int owner = 0;
    if (t_force_gi >= 0) { *glyph_index = t_force_gi; *xadvance = t_force_xa; if (owner_out) *owner_out = 0; t_force_gi = -1; return; }
    /* (an emoji's presentation: the list's first font that draws it so, color or not) */
    if ((t_emo || t_vs) && t_chain_n > 1 && (cp >= 0x2000 || cp == 0xA9 || cp == 0xAE) && cp != 0xFE0E && cp != 0xFE0F) {
        int want = t_vs == 0xFE0F ? 2 : t_vs == 0xFE0E ? 1 : t_emo == 3 ? (ts_emoji_default(cp) ? 2 : 1) : t_emo;
        for (int k = 0; k < t_chain_n && (want == 1 || want == 2); k++) {
            const TextShaper *cf = t_chain[k];
            if (!cf || !ts_in(cf, cp) || (cf->colr != NULL) != (want == 2)) continue;
            int g2 = stbtt_FindGlyphIndex(&cf->font, (int)cp);
            if (!g2) continue;
            if (cf == s) break;   /* (the font itself: as ever) */
            int adv2, lsb2;
            stbtt_GetGlyphHMetrics(&cf->font, g2, &adv2, &lsb2);
            *glyph_index = g2;
            if (owner_out) *owner_out = 240 + k;
            *xadvance = ((float)adv2 * cf->scale + (float)cf->embolden) * t_chain_k[k];
            t_gp_dx = 0.0f;
            return;
        }
    }
    /* (emoji presentation asked for, the list with no color font for it: the system's) */
    if ((t_vs == 0xFE0F || t_emo == 2) && t_vs != 0xFE0E && !t_zwj && (cp >= 0x2000 || cp == 0xA9 || cp == 0xAE) && cp != 0xFE0F && !s->colr && !((stbtt__find_table(s->font.data, (stbtt_uint32)s->font.fontstart, "CBDT") || stbtt__find_table(s->font.data, (stbtt_uint32)s->font.fontstart, "sbix")) && ts_in(s, cp) && stbtt_FindGlyphIndex(&s->font, (int)cp))) {   /* (a bitmap color font of its own drawing it: as ever) */
        bool listed = false;
        for (int k = 0; k < t_chain_n && !listed; k++) listed = t_chain[k] && t_chain[k]->colr && ts_in(t_chain[k], cp) && stbtt_FindGlyphIndex(&t_chain[k]->font, (int)cp);
        TextShaper *ef = listed ? NULL : ts_emoji_font();
        int g2 = ef ? stbtt_FindGlyphIndex(&ef->font, (int)cp) : 0;
        if (g2) {
            int adv2, lsb2;
            stbtt_GetGlyphHMetrics(&ef->font, g2, &adv2, &lsb2);
            *glyph_index = g2;
            if (owner_out) *owner_out = 239;
            *xadvance = (float)adv2 * ef->scale + (float)ef->embolden;
            t_gp_dx = 0.0f;
            return;
        }
    }
    ts_metric_owned(s, cp, glyph_index, xadvance, &owner);
    if (owner_out) *owner_out = owner;
    t_gp_dx = 0.0f;
    if (t_ot_n <= 0 || owner != 0 || *glyph_index < 0) return;
    int n = 0;
    const uint16_t *m = ot_map_for(s, &n);
    if (m && *glyph_index < n && m[*glyph_index] != *glyph_index) {
        *glyph_index = m[*glyph_index];
        int advance, lsb;
        stbtt_GetGlyphHMetrics(&s->font, *glyph_index, &advance, &lsb);
        *xadvance = (float)advance * s->scale + (float)s->embolden;
    }
    /* (GPOS: its advance and placement adjusted) */
    if (t_last && t_last_s == (const void *)(s->font.data + s->font.fontstart) && t_last_key == t_ot_key && t_last->gda && *glyph_index < t_last->n) {
        *xadvance += (float)t_last->gda[*glyph_index] * s->scale;
        t_gp_dx = (float)t_last->gdx[*glyph_index] * s->scale;
    }
}

/* Kerning between two glyphs in font units, cached.  Safe from any thread. */
/* (glyph g's class in a ClassDef table: 0 when it lists it not) */
static uint32_t ot_classdef(const uint8_t *d, size_t sz, size_t cd, uint32_t g)
{
    uint32_t fmt = ot_rd16(d, sz, cd);
    if (fmt == 1) {
        uint32_t start = ot_rd16(d, sz, cd + 2), n = ot_rd16(d, sz, cd + 4);
        return g >= start && g - start < n ? ot_rd16(d, sz, cd + 6 + 2 * (size_t)(g - start)) : 0;
    }
    if (fmt == 2) {
        int lo = 0, hi = (int)ot_rd16(d, sz, cd + 2) - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            size_t r = cd + 4 + 6 * (size_t)mid;
            uint32_t a = ot_rd16(d, sz, r), b = ot_rd16(d, sz, r + 2);
            if (g < a) hi = mid - 1;
            else if (g > b) lo = mid + 1;
            else return ot_rd16(d, sz, r + 4);
        }
    }
    return 0;
}

/* The kerning of glyph g1 then g2 from the font's GPOS pair adjustments, as other engines apply
 * them by default: the lookups of its kern and dist features, in order, each adding the first
 * glyph's x advance change of its first subtable that has the pair -- extension lookups and every
 * value record layout read (stb_truetype reads neither, and stops at a class subtable that
 * covers the first glyph with nothing for the pair: Google Sans had no kerning at all).  False
 * when the font has no such lookups (its kern table then). */
static bool ts_gpos_kern(const TextShaper *s, int g1, int g2, int *out)
{
    const uint8_t *d = s->font.data;
    size_t sz = s->ttf_size;
    size_t gpos = (size_t)s->font.gpos;
    if (!d || !gpos || gpos + 10 > sz || ot_rd16(d, sz, gpos) != 1) return false;
    size_t fl = gpos + ot_rd16(d, sz, gpos + 6), ll = gpos + ot_rd16(d, sz, gpos + 8);
    uint32_t nl = ot_rd16(d, sz, ll), nf = ot_rd16(d, sz, fl);
    if (nl > 4096) nl = 4096;
    uint64_t use[64] = { 0 };
    bool any = false;
    for (uint32_t i = 0; i < nf && i < 4096; i++) {
        size_t fr = fl + 2 + 6 * (size_t)i;
        uint32_t tag = ot_rd32(d, sz, fr);
        if (tag != 0x6B65726Eu /* kern */ && tag != 0x64697374u /* dist */) continue;
        size_t ft = fl + ot_rd16(d, sz, fr + 4);
        uint32_t cnt = ot_rd16(d, sz, ft + 2);
        for (uint32_t k = 0; k < cnt && k < 1024; k++) {
            uint32_t li = ot_rd16(d, sz, ft + 4 + 2 * (size_t)k);
            if (li < nl) { use[li >> 6] |= 1ull << (li & 63); any = true; }
        }
    }
    if (!any) return false;
    int total = 0;
    for (uint32_t li = 0; li < nl; li++) {
        if (!(use[li >> 6] >> (li & 63) & 1)) continue;
        size_t lk = ll + ot_rd16(d, sz, ll + 2 + 2 * (size_t)li);
        uint32_t type = ot_rd16(d, sz, lk), nsub = ot_rd16(d, sz, lk + 4);
        for (uint32_t k = 0; k < nsub && k < 256; k++) {
            size_t st = lk + ot_rd16(d, sz, lk + 6 + 2 * (size_t)k);
            uint32_t t = type;
            if (t == 9) { t = ot_rd16(d, sz, st + 2); st += ot_rd32(d, sz, st + 4); }
            if (t != 2 || st >= sz) continue;
            uint32_t fmt = ot_rd16(d, sz, st), vf1 = ot_rd16(d, sz, st + 4), vf2 = ot_rd16(d, sz, st + 6);
            int c = ot_coverage(d, sz, st + ot_rd16(d, sz, st + 2), (uint32_t)g1);
            if (c < 0) continue;
            size_t s1 = 2 * (size_t)__builtin_popcount(vf1 & 0xFF), s2 = 2 * (size_t)__builtin_popcount(vf2 & 0xFF);
            size_t xa = 2 * (size_t)__builtin_popcount(vf1 & 3);   /* (the x advance's place in the first record) */
            size_t rec = 0;
            if (fmt == 1) {
                if ((uint32_t)c >= ot_rd16(d, sz, st + 8)) continue;
                size_t ps = st + ot_rd16(d, sz, st + 10 + 2 * (size_t)c), rs = 2 + s1 + s2;
                int lo = 0, hi = (int)ot_rd16(d, sz, ps) - 1;
                while (lo <= hi && !rec) {
                    int mid = (lo + hi) / 2;
                    size_t r = ps + 2 + rs * (size_t)mid;
                    uint32_t sg = ot_rd16(d, sz, r);
                    if ((uint32_t)g2 < sg) hi = mid - 1;
                    else if ((uint32_t)g2 > sg) lo = mid + 1;
                    else rec = r + 2;
                }
                if (!rec) continue;   /* (not this subtable's pair: the next one's, maybe) */
            } else if (fmt == 2) {
                size_t cd1 = st + ot_rd16(d, sz, st + 8), cd2 = st + ot_rd16(d, sz, st + 10);
                uint32_t n1 = ot_rd16(d, sz, st + 12), n2 = ot_rd16(d, sz, st + 14);
                uint32_t c1 = ot_classdef(d, sz, cd1, (uint32_t)g1), c2 = ot_classdef(d, sz, cd2, (uint32_t)g2);
                if (c1 >= n1 || c2 >= n2) continue;
                rec = st + 16 + ((size_t)c1 * n2 + c2) * (s1 + s2);
            } else {
                continue;
            }
            if ((vf1 & 4) && rec + xa + 2 <= sz) total += (int16_t)ot_rd16(d, sz, rec + xa);
            break;   /* (a lookup applies its first subtable that has the pair) */
        }
    }
    *out = total;
    return true;
}

/* (the kerning of the pair in font units: GPOS's, else the kern table's) */
static int ts_pair_kern(const TextShaper *s, int g1, int g2)
{
    int k;
    if (ts_gpos_kern(s, g1, g2, &k)) return k;
    return stbtt_GetGlyphKernAdvance(&s->font, g1, g2);
}

static int ts_kern(const TextShaper *s, int g1, int g2)
{
    if (t_no_kern) return 0;   /* (font-kerning: none) */
    if (g1 < 0 || g2 < 0 || g1 > 0xFFFF || g2 > 0xFFFF)
        return ts_pair_kern(s, g1, g2);
    uint32_t key = (((uint32_t)g1 << 16) | (uint32_t)g2) + 1u;
    uint32_t h = (key * 0x9E3779B1u) >> 17;   /* 15 bits */
    for (uint32_t i = 0; i < TS_KERN_PROBES; i++) {
        _Atomic uint64_t *slot = &s->kern[(h + i) & (TS_KERN_SLOTS - 1)];
        uint64_t v = atomic_load_explicit(slot, memory_order_relaxed);
        if (v && (uint32_t)(v >> 32) == key) return (int)(int32_t)(uint32_t)v;
        if (!v) {
            int k = ts_pair_kern(s, g1, g2);
            uint64_t nv = ((uint64_t)key << 32) | (uint32_t)(int32_t)k;
            uint64_t expected = 0;
            if (atomic_compare_exchange_strong_explicit(slot, &expected, nv, memory_order_relaxed,
                                                        memory_order_relaxed) ||
                (uint32_t)(expected >> 32) == key)
                return k;
            /* Lost the slot to another pair: keep probing. */
        }
    }
    return ts_pair_kern(s, g1, g2);   /* neighbourhood full */
}

/* (where the font's COLR and CPAL tables are, when it has both in a form we read) */
static void ts_find_color_tables(TextShaper *s, int offset)
{
    const uint8_t *d = s->ttf_data;
    size_t sz = s->ttf_size, o = (size_t)offset;
    if (o + 12 > sz) return;
    uint32_t nt = (uint32_t)d[o + 4] << 8 | d[o + 5];
    for (uint32_t i = 0; i < nt && o + 12 + 16 * (size_t)(i + 1) <= sz; i++) {
        const uint8_t *r = d + o + 12 + 16 * i;
        uint32_t at = (uint32_t)r[8] << 24 | (uint32_t)r[9] << 16 | (uint32_t)r[10] << 8 | r[11];
        uint32_t len = (uint32_t)r[12] << 24 | (uint32_t)r[13] << 16 | (uint32_t)r[14] << 8 | r[15];
        if ((size_t)at + len > sz) continue;
        if (!memcmp(r, "COLR", 4) && len >= 14) { s->colr = d + at; s->colr_len = len; }
        else if (!memcmp(r, "CPAL", 4) && len >= 12) { s->cpal = d + at; s->cpal_len = len; }
    }
}

/* Record a glyph command drawing atlas rectangle r (none: a glyph without a
 * bitmap). */
static bool ts_add_glyph(DisplayList *dl, float x, float y, float w, float h, const GaRect *r, int gi, float cr,
                         float cg, float cb, float ca)
{
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    if (r) {
        float size = (float)glyph_atlas_page_size(g_atlas);
        u0 = (float)r->x / size;
        v0 = (float)r->y / size;
        u1 = (float)(r->x + r->w) / size;
        v1 = (float)(r->y + r->h) / size;
    }
    /* (its rows where Skia puts a glyph's, the baseline rounded half down the page: floor(y + 0.5); the
     * nearest-texel sampling would otherwise take a half-pixel baseline -- a .5 half-leading -- a row up) */
    y = floorf(y + 0.5f);
    if (!display_list_add_glyph(dl, x, y, w, h, u0, v0, u1, v1, (uint32_t)gi, cr, cg, cb, ca)) return false;
    dl->cmds[dl->count - 1].u.glyph.font_slot = (uint8_t)(r ? r->page : 0);
    return true;
}

static int ts_size_q(float px)
{
    return (int)lroundf(px * 4.0f);
}

/* ---- COLR v0: a glyph drawn as a stack of other glyphs, each in a CPAL color ---- */
static inline uint32_t ts_be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t ts_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static __thread int t_pal_kind, t_pal_index;   /* (0 normal, 1 light, 2 dark, 3 this palette) */
static __thread int t_pal_n;
static __thread int t_pal_over_i[16];
static __thread float t_pal_over[16][4];

static __thread struct { const TextShaper *f; int kind, index; } t_pal_font[8];   /* (a font's own palette, by its family's rule) */
static __thread int t_pal_nf;
void text_shaper_set_palette_font(const TextShaper *f, int kind, int index)
{
    if (!f || t_pal_nf >= 8) return;
    t_pal_font[t_pal_nf].f = f; t_pal_font[t_pal_nf].kind = kind; t_pal_font[t_pal_nf].index = index;
    t_pal_nf++;
}
void text_shaper_set_palette(int kind, int index, const int *over_index, const float (*over_rgba)[4], int n)
{
    t_pal_nf = 0;
    t_pal_kind = kind;
    t_pal_index = index;
    t_pal_n = n > 16 ? 16 : n < 0 ? 0 : n;
    for (int i = 0; i < t_pal_n; i++) {
        t_pal_over_i[i] = over_index[i];
        memcpy(t_pal_over[i], over_rgba[i], sizeof t_pal_over[i]);
    }
}

/* (which of the font's palettes: the asked one, the first light or dark, else the first) */
static int ts_palette_pick(const TextShaper *o)
{
    const uint8_t *c = o->cpal;
    uint32_t len = o->cpal_len, np = ts_be16(c + 4);
    for (int i = 0; i < t_pal_nf; i++)
        if (t_pal_font[i].f == o && t_pal_font[i].kind == 3) return t_pal_font[i].index >= 0 && (uint32_t)t_pal_font[i].index < np ? t_pal_font[i].index : 0;
    if (t_pal_kind == 3) return t_pal_index >= 0 && (uint32_t)t_pal_index < np ? t_pal_index : 0;
    if (t_pal_kind == 0 || ts_be16(c) < 1) return 0;
    uint32_t after = 12 + 2 * np;
    if (after + 4 > len) return 0;
    uint32_t types = ts_be32(c + after);
    if (!types || types + 4 * np > len) return 0;
    uint32_t want = t_pal_kind == 1 ? 1u : 2u;
    for (uint32_t i = 0; i < np; i++) if (ts_be32(c + types + 4 * i) & want) return (int)i;
    return 0;
}

/* (the color of entry e of the palette: an override's, else the font's; false none) */
static bool ts_palette_color(const TextShaper *o, int pal, uint32_t e, float *rgba)
{
    for (int i = t_pal_n - 1; i >= 0; i--)
        if ((uint32_t)t_pal_over_i[i] == e) { memcpy(rgba, t_pal_over[i], sizeof t_pal_over[i]); return true; }
    const uint8_t *c = o->cpal;
    uint32_t len = o->cpal_len;
    uint32_t ne = ts_be16(c + 2), first = ts_be32(c + 8), at = ts_be16(c + 12 + 2 * (uint32_t)pal);
    if (e >= ne || first + 4 * (at + e) + 4 > len) return false;
    const uint8_t *rec = c + first + 4 * (at + e);   /* (blue, green, red, alpha) */
    rgba[0] = rec[2] / 255.0f; rgba[1] = rec[1] / 255.0f; rgba[2] = rec[0] / 255.0f; rgba[3] = rec[3] / 255.0f;
    return true;
}

static bool ts_draw_glyph(DisplayList *dl, const TextShaper *o, int gi, float pen_x, float base_y, float scale,
                          float r, float g, float b, float a);
/* (-webkit-text-stroke: the width the glyphs drawn now are strokes of, quarter pixels; 0 the glyphs themselves) */
static __thread int t_stroke_q;
static __thread float t_raster_scale = 1.0f;
static __thread bool t_raster_snap;
static __thread float t_raster_tx, t_raster_ty;
void text_shaper_set_raster_offset(bool on, float tx, float ty) { t_raster_snap = on; t_raster_tx = tx; t_raster_ty = ty; }
void text_shaper_set_raster_scale(float s) { t_raster_scale = s >= 0.5f && s <= 4.0f && fabsf(s - 1.0f) > 0.02f ? s : 1.0f; }
void text_shaper_set_stroke(float width_px) { t_stroke_q = width_px > 0.0f ? (int)lroundf(width_px * 4.0f) : 0; if (width_px > 0.0f && t_stroke_q < 1) t_stroke_q = 1; if (t_stroke_q > 128) t_stroke_q = 128; }

/* (glyph gi's color layers, if it has any: drawn; false: it's a plain glyph) */
static bool ts_draw_color_glyph(DisplayList *dl, const TextShaper *o, int gi, float pen_x, float base_y, float scale,
                                float r, float g, float b, float a, bool *ok)
{
    const uint8_t *c = o->colr;
    uint32_t len = o->colr_len;
    uint32_t nb = ts_be16(c + 2), bo = ts_be32(c + 4), lo = ts_be32(c + 8), nl = ts_be16(c + 12);
    if (bo + 6 * nb > len || lo + 4 * nl > len) return false;
    uint32_t lo_i = 0, hi = nb;
    while (lo_i < hi) {
        uint32_t m = (lo_i + hi) / 2, id = ts_be16(c + bo + 6 * m);
        if (id == (uint32_t)gi) {
            uint32_t first = ts_be16(c + bo + 6 * m + 2), n = ts_be16(c + bo + 6 * m + 4);
            if (first + n > nl) return false;
            int pal = o->cpal ? ts_palette_pick(o) : 0;
            for (uint32_t k = 0; k < n; k++) {
                const uint8_t *L = c + lo + 4 * (first + k);
                uint32_t lg = ts_be16(L), e = ts_be16(L + 2);
                float col[4] = { r, g, b, 1.0f };
                /* (0xFFFF: the text's color) */
                if (e != 0xFFFF && o->cpal && !ts_palette_color(o, pal, e, col)) continue;
                if (!ts_draw_glyph(dl, o, -(int)lg - 1, pen_x, base_y, scale, col[0], col[1], col[2], col[3] * a)) { *ok = false; return true; }
            }
            *ok = true;
            return true;
        }
        if (id < (uint32_t)gi) lo_i = m + 1; else hi = m;
    }
    return false;
}

/* Glyph gi of font o drawn with its pen at (pen_x, base_y), o's size times
 * scale: from o's strike at that size, where the glyph's box falls on the
 * right pixels (a scaled bitmap was a pixel or more off at large sizes, and
 * blurred), else (no room in the atlas, or a size past what a page holds)
 * from o's strike at its loaded size, scaled. */
static bool ts_draw_glyph(DisplayList *dl, const TextShaper *o, int gi, float pen_x, float base_y, float scale,
                          float r, float g, float b, float a)
{
    /* (a layer comes back as -gid - 1: drawn plainly) */
    if (gi < 0) gi = -gi - 1;
    else if (o->colr) {
        bool ok = true;
        if (ts_draw_color_glyph(dl, o, gi, pen_x, base_y, scale, r, g, b, a, &ok)) return ok;
    }
    float px = o->size_pixels * scale;
    GaRect rc;
    /* (under a scale transform: the glyph rasterized at the size it is shown, not a stretched bitmap --
     * X's 1.15x Google button blurred; as Chrome rasters text at its final scale) */
    if (t_raster_scale != 1.0f && t_stroke_q == 0) {
        float R_ = t_raster_scale, dpx = px * R_;
        if (dpx >= 4.0f && dpx <= 512.0f) {
            Strike *k = ts_strike(o, ts_size_q(dpx), 0);
            /* (snapped: the pen on the screen's pixel grid and the quarter pixel past it, as unscaled text --
             * each glyph rounded to a whole pixel on its own made the gaps between letters uneven, X's
             * 1.15x "Continue with Google"; CYBER_GLYPH_PHASE=0: whole pixels) */
            static int sphases = -1;
            if (sphases < 0) { const char *e = getenv("CYBER_GLYPH_PHASE"); sphases = !(e && e[0] == '0'); }
            int sph = 0;
            float sgrid = 0.0f;
            if (t_raster_snap && sphases) {
                float spx = t_raster_tx + R_ * pen_x;
                sgrid = floorf(spx);
                sph = (int)((spx - sgrid) * 4.0f + 0.5f);
                if (sph == 4) { sgrid += 1.0f; sph = 0; }
            }
            StrikeGlyph *sg = k ? strike_glyph_at(k, gi, sph) : NULL;
            if (sg) {
                bool placed = strike_place(k, sg, &rc);
                float gx_ = pen_x + (float)sg->xoff / R_, gy_ = base_y + (float)sg->yoff / R_;
                /* (on whole screen pixels: half way between, the sampler took slivers of the atlas's neighbours) */
                if (t_raster_snap) {
                    gx_ = sphases ? (sgrid + (float)sg->xoff - t_raster_tx) / R_ : (roundf(t_raster_tx + R_ * gx_) - t_raster_tx) / R_;
                    gy_ = (roundf(t_raster_ty + R_ * gy_) - t_raster_ty) / R_;
                }
                if (placed || sg->bw == 0 || sg->bh == 0)
                    return ts_add_glyph(dl, gx_, gy_, (float)sg->bw / R_,
                                        (float)sg->bh / R_, placed ? &rc : NULL, gi, r, g, b, a);
            }
        }
    }
    /* (the pen on the pixel grid and the quarter pixel past it the glyph is drawn at, as Skia's subpixel
     * positioning: a glyph's own place, not the nearest whole pixel -- the gaps between letters even, as
     * Chrome's; CYBER_GLYPH_PHASE=0: whole pixels) */
    static int phases = -1;
    if (phases < 0) { const char *e = getenv("CYBER_GLYPH_PHASE"); phases = !(e && e[0] == '0'); }
    int ph = 0;
    float grid_x = pen_x;
    if (phases) {
        grid_x = floorf(pen_x);
        ph = (int)((pen_x - grid_x) * 4.0f + 0.5f);
        if (ph == 4) { grid_x += 1.0f; ph = 0; }
    }
    /* (a stroke's pass: every glyph from its own strike, the drawn size's) */
    if ((fabsf(scale - 1.0f) > 0.01f || t_stroke_q > 0) && px >= 4.0f && px <= 512.0f) {
        Strike *k = ts_strike(o, ts_size_q(px), t_stroke_q);
        StrikeGlyph *sg = k ? strike_glyph_at(k, gi, ph) : NULL;
        if (sg) {
            bool placed = strike_place(k, sg, &rc);
            if (placed || sg->bw == 0 || sg->bh == 0)
                return ts_add_glyph(dl, (phases ? grid_x : pen_x) + sg->xoff, base_y + sg->yoff, (float)sg->bw, (float)sg->bh,
                                    placed ? &rc : NULL, gi, r, g, b, a);
        }
    }
    if (t_stroke_q > 0) return true;   /* (a size no strike is made at: no stroke) */
    /* (the loaded size's strike, scaled when drawn at another: on the grid only when not) */
    bool at_size = fabsf(scale - 1.0f) <= 0.01f;
    Strike *k = ts_strike(o, ts_size_q(o->size_pixels), 0);
    StrikeGlyph *sg = k ? strike_glyph_at(k, gi, at_size ? ph : 0) : NULL;
    if (!sg) return true;
    bool placed = strike_place(k, sg, &rc);
    if (!placed && sg->bw && sg->bh) return true;          /* no room at all: not drawn */
    return ts_add_glyph(dl, (at_size ? grid_x : pen_x) + (float)sg->xoff * scale, base_y + (float)sg->yoff * scale, (float)sg->bw * scale,
                        (float)sg->bh * scale, placed ? &rc : NULL, gi, r, g, b, a);
}

/* letter-spacing and word-spacing at the loaded size (text_shaper_set_spacing). */
static __thread float t_letter_sp, t_word_sp;
static __thread float t_emit_last_sp;   /* (the spacing the glyph just drawn was given) */

void text_shaper_set_spacing(float letter_px, float word_px, float scale)
{
    if (scale <= 0.0f) scale = 1.0f;
    t_letter_sp = letter_px / scale;
    t_emit_last_sp = 0.0f;
    t_word_sp = word_px / scale;
}

/* (text-autospace: the mode, and the code point before) */
static __thread int t_autospace;
static __thread uint32_t t_as_prev;

static __thread uint32_t t_as_seed;   /* (the character before the next measure or draw: taken by it) */
void text_shaper_set_autospace(int mode) { t_autospace = mode; t_as_prev = 0; t_as_seed = 0; }
void text_shaper_set_autospace_prev(uint32_t cp) { t_as_seed = cp; }

/* (1 an ideograph (Han, kana), 2 a letter of another script, 3 a digit, 0 else) */
static inline int ts_as_class(uint32_t cp)
{
    if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFF) || (cp >= 0x3041 && cp <= 0x3096) || (cp >= 0x30A1 && cp <= 0x30FA) ||
        cp == 0x3005 || cp == 0x3007 || (cp >= 0x31F0 && cp <= 0x31FF))
        return 1;
    if (cp >= '0' && cp <= '9') return 3;
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= 0xC0 && cp <= 0x24F && cp != 0xD7 && cp != 0xF7) ||
        (cp >= 0x370 && cp <= 0x3FF) || (cp >= 0x400 && cp <= 0x4FF) ||
        (cp >= 0x5D0 && cp <= 0x5EA) || (cp >= 0x620 && cp <= 0x64A) || (cp >= 0x66E && cp <= 0x6D3))   /* (Hebrew and Arabic letters too) */
        return 2;
    if (cp > 0x20 && cp < 0x7F) return 2;   /* (other ASCII: narrow, not ideographic) */
    return 0;
}

/* (the space text-autospace puts before cp, at the loaded size) */
static inline float ts_autospace(const TextShaper *s, uint32_t cp)
{
    if (!(t_autospace & 3)) return 0.0f;
    /* (a combining mark: its base's class, as if not there) */
    if ((cp >= 0x300 && cp <= 0x36F) || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
        (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE20 && cp <= 0xFE2F) || (cp >= 0xFE00 && cp <= 0xFE0F)) return 0.0f;
    int p = ts_as_class(t_as_prev), c = ts_as_class(cp);
    t_as_prev = cp;
    if ((p == 1 && c == 2) || (p == 2 && c == 1)) return (t_autospace & 1) ? 0.125f * s->size_pixels : 0.0f;
    if ((p == 1 && c == 3) || (p == 3 && c == 1)) return (t_autospace & 2) ? 0.125f * s->size_pixels : 0.0f;
    return 0.0f;
}

/* The soft hyphen and the bidi controls (ALM, LRM, RLM, the embeddings, overrides and
 * isolates): no glyph, no advance, invisible to kerning. */
static inline bool ts_invisible(uint32_t cp)
{
    return cp == 0x00AD || cp == 0x061C || cp == 0x200B || cp == 0xFEFF || cp == 0x200C || cp == 0x200D || cp == 0x200E || cp == 0x200F || cp == 0x2060 || (cp >= 0x202A && cp <= 0x202E) ||
           (cp >= 0x2066 && cp <= 0x2069) || cp == 0x034F || (cp >= 0x180B && cp <= 0x180F) || (cp >= 0x2061 && cp <= 0x2064) ||
           (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xE0100 && cp <= 0xE01EF);
}

/* (a combining mark: in its base's cluster, no letter-spacing between them) */
static inline bool ts_is_mark(uint32_t cp)
{
    if (cp < 0x300) return false;
    /* (Lao, Tibetan, Myanmar, Khmer) */
    if (cp == 0xEB1 || (cp >= 0xEB4 && cp <= 0xEBC) || (cp >= 0xEC8 && cp <= 0xECE) || (cp >= 0xF71 && cp <= 0xF84) ||
        (cp >= 0xF8D && cp <= 0xFBC) || (cp >= 0x102B && cp <= 0x103E) || (cp >= 0x1056 && cp <= 0x1059) ||
        (cp >= 0x1062 && cp <= 0x1064) || (cp >= 0x1067 && cp <= 0x106D) || (cp >= 0x1071 && cp <= 0x1074) ||
        (cp >= 0x1082 && cp <= 0x108D) || cp == 0x108F || (cp >= 0x109A && cp <= 0x109D) ||
        (cp >= 0x17B4 && cp <= 0x17D3) || cp == 0x17DD)
        return true;
    return (cp <= 0x36F) || (cp >= 0x483 && cp <= 0x489) || (cp >= 0x591 && cp <= 0x5BD) || cp == 0x5BF || cp == 0x5C1 || cp == 0x5C2 ||
           cp == 0x5C4 || cp == 0x5C5 || cp == 0x5C7 || (cp >= 0x610 && cp <= 0x61A) || (cp >= 0x64B && cp <= 0x65F) || cp == 0x670 ||
           (cp >= 0x6D6 && cp <= 0x6DC) || (cp >= 0x6DF && cp <= 0x6E4) || cp == 0x6E7 || cp == 0x6E8 || (cp >= 0x6EA && cp <= 0x6ED) ||
           (cp >= 0x900 && cp <= 0x903) || (cp >= 0x93A && cp <= 0x93C) || (cp >= 0x93E && cp <= 0x94F) || (cp >= 0x951 && cp <= 0x957) ||
           cp == 0x962 || cp == 0x963 || (cp >= 0x981 && cp <= 0x983) || cp == 0x9BC || (cp >= 0x9BE && cp <= 0x9CD) || cp == 0x9D7 ||
           cp == 0x9E2 || cp == 0x9E3 ||
           /* (Gurmukhi to Sinhala: signs, viramas) */
           (cp >= 0xA01 && cp <= 0xA03) || (cp >= 0xA3C && cp <= 0xA51) || cp == 0xA70 || cp == 0xA71 || cp == 0xA75 ||
           (cp >= 0xA81 && cp <= 0xA83) || cp == 0xABC || (cp >= 0xABE && cp <= 0xACD) || cp == 0xAE2 || cp == 0xAE3 ||
           (cp >= 0xB01 && cp <= 0xB03) || cp == 0xB3C || (cp >= 0xB3E && cp <= 0xB57) || cp == 0xB62 || cp == 0xB63 ||
           cp == 0xB82 || (cp >= 0xBBE && cp <= 0xBCD) || cp == 0xBD7 ||
           (cp >= 0xC00 && cp <= 0xC04) || cp == 0xC3C || (cp >= 0xC3E && cp <= 0xC56) || cp == 0xC62 || cp == 0xC63 ||
           (cp >= 0xC81 && cp <= 0xC83) || cp == 0xCBC || (cp >= 0xCBE && cp <= 0xCD6) || cp == 0xCE2 || cp == 0xCE3 ||
           (cp >= 0xD00 && cp <= 0xD03) || cp == 0xD3B || cp == 0xD3C || (cp >= 0xD3E && cp <= 0xD4D) || cp == 0xD57 || cp == 0xD62 || cp == 0xD63 ||
           (cp >= 0xD81 && cp <= 0xD83) || (cp >= 0xDCA && cp <= 0xDDF) || cp == 0xDF2 || cp == 0xDF3 || cp == 0xE31 || (cp >= 0xE34 && cp <= 0xE3A) || (cp >= 0xE47 && cp <= 0xE4E) ||
           (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0x302A && cp <= 0x302F) || cp == 0x3099 || cp == 0x309A || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F);
}

bool text_shaper_is_mark(uint32_t cp) { return ts_is_mark(cp); }

/* The spacing after codepoint cp (at the loaded size). */
/* (in the cluster before it: a mark, a letter after a virama, what a ZWJ joins) */
static __thread uint32_t t_sp_prev;
static inline bool ts_is_mark(uint32_t cp);
static inline bool ts_cluster_cont(uint32_t cp)
{
    uint32_t p = t_sp_prev;
    t_sp_prev = cp;
    bool vir = p == 0x094D || p == 0x09CD || p == 0x0A4D || p == 0x0ACD || p == 0x0B4D || p == 0x0BCD || p == 0x0C4D || p == 0x0CCD ||
               p == 0x0D4D || p == 0x0DCA || p == 0x1039 || p == 0x17D2;
    return ts_is_mark(cp) || cp == 0x200D || p == 0x200D || (vir && cp >= 0x0900 && cp <= 0x1100);
}
static inline float ts_spacing(uint32_t cp)
{
    if (t_letter_sp == 0.0f && t_word_sp == 0.0f) return 0.0f;
    bool word = cp == ' ' || cp == 0xA0 || cp == 0x1361 || cp == 0x10100 || cp == 0x10101 || cp == 0x1039F ||
                cp == 0x1091F;
    /* (cursive scripts stay joined: Arabic and its presentation forms, Syriac, N'Ko, Mandaic, Mongolian) */
    if (cp >= 0x600 && ((cp >= 0x600 && cp <= 0x85F) || (cp >= 0x8A0 && cp <= 0x8FF) || (cp >= 0x1800 && cp <= 0x18AF) ||
                        (cp >= 0xFB50 && cp <= 0xFDFF) || (cp >= 0xFE70 && cp <= 0xFEFC)))
        return 0.0f;
    return t_letter_sp + (word ? t_word_sp : 0.0f);
}

/* Codepoint cp of s (or the fallback font that has it) drawn at the pen,
 * kerned against the glyph before; the pen moves past it. */
/* (UAX 50 vertical orientation R, sideways in vertical text; the rest upright, roughly) */
static bool ts_vo_rotated(uint32_t c)
{
    if (c < 0xA7) return true;
    if (c == 0xA7 || c == 0xA9 || c == 0xAE || c == 0xB1 || (c >= 0xBC && c <= 0xBE) || c == 0xD7 || c == 0xF7) return false;
    /* (UAX 50's upright ranges below the CJK blocks) */
    static const uint32_t up[][2] = {
        { 0x02EA, 0x02EB }, { 0x1100, 0x11FF }, { 0x1401, 0x167F }, { 0x18B0, 0x18FF }, { 0x2016, 0x2016 }, { 0x2020, 0x2021 },
        { 0x2030, 0x2031 }, { 0x203B, 0x203C }, { 0x2042, 0x2042 }, { 0x2047, 0x2049 }, { 0x2051, 0x2051 }, { 0x2065, 0x2065 },
        { 0x20DD, 0x20E0 }, { 0x20E2, 0x20E4 }, { 0x2100, 0x2101 }, { 0x2103, 0x2109 }, { 0x210F, 0x210F }, { 0x2113, 0x2114 },
        { 0x2116, 0x2117 }, { 0x211E, 0x2123 }, { 0x2125, 0x2125 }, { 0x2127, 0x2127 }, { 0x2129, 0x2129 }, { 0x212E, 0x212E },
        { 0x2135, 0x213F }, { 0x2145, 0x214A }, { 0x214C, 0x214D }, { 0x214F, 0x2189 }, { 0x218C, 0x218F }, { 0x221E, 0x221E },
        { 0x2234, 0x2235 }, { 0x2300, 0x2307 }, { 0x230C, 0x231F }, { 0x2324, 0x232B }, { 0x237D, 0x239A }, { 0x23BE, 0x23CD },
        { 0x23CF, 0x23CF }, { 0x23D1, 0x23DB }, { 0x23E2, 0x2422 }, { 0x2424, 0x24FF }, { 0x25A0, 0x2619 }, { 0x2620, 0x2767 },
        { 0x2776, 0x2793 }, { 0x2B12, 0x2B2F }, { 0x2B50, 0x2B59 }, { 0x2BB8, 0x2BFF }, { 0x2E50, 0x2E51 },
    };
    if (c < 0x2E80) {
        for (size_t i = 0; i < sizeof up / sizeof up[0]; i++) if (c >= up[i][0] && c <= up[i][1]) return false;
        return true;
    }
    if (c >= 0x2E80 && c <= 0xA4CF) return false;        /* (CJK, kana, Yi) */
    if (c >= 0xA960 && c <= 0xA97F) return false;
    if (c >= 0xAC00 && c <= 0xD7FF) return false;        /* (Hangul) */
    if (c >= 0xE000 && c <= 0xFAFF) return false;        /* (private use, compatibility ideographs) */
    if (c >= 0xFE10 && c <= 0xFE1F) return false;
    if (c >= 0xFE30 && c <= 0xFE4F) return false;
    if (c >= 0xFF00 && c <= 0xFFEF) return c == 0xFF0D || (c >= 0xFF1C && c <= 0xFF1E);   /* (full and halfwidth forms: upright but for these) */
    if (c >= 0x1F000 && c <= 0x1FAFF) return false;      /* (emoji and pictographs) */
    if (c >= 0x20000) return false;
    return true;
}

/* (text-orientation: upright in vertical text: what would lie on its side stands, advancing by its height) */
static __thread int t_upright;
void text_shaper_set_upright(int on) { t_upright = on; }

/* (glyph gi's vertical advance at the loaded size: vmtx's, else the em; *has whether the font has vmtx) */
static float ts_vadvance(const TextShaper *s, int gi, bool *has)
{
    const uint8_t *d = s->ttf_data;
    stbtt_uint32 vhea = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font_offset, "vhea");
    stbtt_uint32 vmtx = vhea ? stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font_offset, "vmtx") : 0;
    *has = vmtx != 0;
    if (!vmtx || gi < 0) return s->size_pixels;
    int nlong = ttUSHORT(d + vhea + 34);
    if (nlong <= 0) return s->size_pixels;
    int k = gi < nlong ? gi : nlong - 1;
    return (float)ttUSHORT(d + vmtx + 4 * k) * s->scale;
}

/* (upright: cp's advance its height when it would otherwise lie on its side; *pre the room before its glyph) */
static inline bool ts_upright_adv(const TextShaper *s, uint32_t cp, int gi, float *xa, float *pre)
{
    /* (1 vertical text, mixed: what stands advances by its vmtx height; 2 upright: all, the em without vmtx) */
    if (!t_upright || (t_upright != 2 && (cp == ' ' || cp == 0xA0)) || (cp >= 0x1800 && cp <= 0x18AF) || (cp >= 0xA840 && cp <= 0xA877)) return false;
    bool rot = ts_vo_rotated(cp);
    if (rot && t_upright != 2) return false;
    bool has = false;
    float v = ts_vadvance(s, gi, &has);
    if ((!rot || cp == ' ' || cp == 0xA0) && !has) return false;   /* (spaces too: by vmtx only) */
    if (pre) *pre = (v - *xa) * 0.5f;
    *xa = v;
    return true;
}

/* (an anchor table's point, font units) */
static void ts_anchor(const uint8_t *d, size_t sz, size_t o, int *x, int *y)
{
    *x = (int16_t)ot_rd16(d, sz, o + 2);
    *y = (int16_t)ot_rd16(d, sz, o + 4);
}

/* (GPOS mark-to-base: where mark glyph mg goes on base glyph bg, from the base's origin in font units;
 * false when no lookup has the pair) */
static bool ts_mark_base(const TextShaper *s, int bg, int mg, int *dx, int *dy)
{
    const uint8_t *d = s->font.data;
    size_t sz = s->ttf_size;
    uint32_t gpos = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font.fontstart, "GPOS");
    if (!gpos || gpos >= sz) return false;
    size_t ll = gpos + ot_rd16(d, sz, gpos + 8);
    uint32_t nl = ot_rd16(d, sz, ll);
    for (uint32_t li = 0; li < nl && li < 4096; li++) {
        size_t lk = ll + ot_rd16(d, sz, ll + 2 + 2 * (size_t)li);
        uint32_t type = ot_rd16(d, sz, lk), nsub = ot_rd16(d, sz, lk + 4);
        if (type != 4 && type != 9) continue;
        for (uint32_t k = 0; k < nsub && k < 256; k++) {
            size_t st = lk + ot_rd16(d, sz, lk + 6 + 2 * (size_t)k);
            uint32_t t = type;
            if (t == 9) { t = ot_rd16(d, sz, st + 2); st = st + ot_rd32(d, sz, st + 4); }
            if (t != 4 || ot_rd16(d, sz, st) != 1) continue;
            int mi = ot_coverage(d, sz, st + ot_rd16(d, sz, st + 2), (uint32_t)mg);
            if (mi < 0) continue;
            int bi = ot_coverage(d, sz, st + ot_rd16(d, sz, st + 4), (uint32_t)bg);
            if (bi < 0) continue;
            uint32_t ncls = ot_rd16(d, sz, st + 6);
            size_t ma = st + ot_rd16(d, sz, st + 8), ba = st + ot_rd16(d, sz, st + 10);
            if ((uint32_t)mi >= ot_rd16(d, sz, ma) || (uint32_t)bi >= ot_rd16(d, sz, ba)) continue;
            size_t mr = ma + 2 + 4 * (size_t)mi;
            uint32_t cls = ot_rd16(d, sz, mr);
            if (cls >= ncls) continue;
            uint32_t bao = ot_rd16(d, sz, ba + 2 + (2 * (size_t)ncls) * (size_t)bi + 2 * (size_t)cls);
            if (!bao) continue;
            int mx, my, bx, by;
            ts_anchor(d, sz, ma + ot_rd16(d, sz, mr + 2), &mx, &my);
            ts_anchor(d, sz, ba + bao, &bx, &by);
            *dx = bx - mx;
            *dy = by - my;
            return true;
        }
    }
    return false;
}

/* (the base glyph last drawn and where: for the marks after it) */
static __thread int t_mb_gi = -1;
static __thread float t_mb_x;

static bool ts_emit_glyph(const TextShaper *s, uint32_t cp, float *pen_x, float base_y, float scale, int *prev_glyph,
                          float r, float g, float b, float a, DisplayList *dl)
{
    if (ts_invisible(cp)) return true;
    int gi, owner;
    float xa;
    ts_metric(s, cp, &gi, &xa, &owner);
    float gpdx = t_gp_dx;   /* (its GPOS placement) */
    const TextShaper *gs = ts_owner_shaper(s, owner);
    if (!gs) gs = s;
    float pre = gpdx, xh = xa;
    bool upr = ts_upright_adv(gs, cp, gi, &xa, &pre);
    if (*prev_glyph >= 0 && owner == 0 && !upr) *pen_x += (float)ts_kern(s, *prev_glyph, gi) * s->scale * scale;
    if (ts_cluster_cont(cp)) *pen_x -= t_emit_last_sp * scale;   /* (on its base: the cluster's spacing after it instead) */
    *pen_x += ts_autospace(s, cp) * scale;
    int c0 = dl->count;
    (void)xh;
    float gx = *pen_x + pre * scale, gy = base_y;
    if (ts_is_mark(cp)) {
        int adx, ady;
        if (owner == 0 && t_mb_gi >= 0 && ts_mark_base(s, t_mb_gi, gi, &adx, &ady)) {
            gx = t_mb_x + (float)adx * s->scale * scale;
            gy = base_y - (float)ady * s->scale * scale;
        }
    } else {
        t_mb_gi = owner == 0 && !upr ? gi : -1;
        t_mb_x = gx;
    }
    float gsc_ = owner >= 240 && owner - 240 < t_chain_n ? scale * t_chain_k[owner - 240] : scale;   /* (adjusted to its own aspect) */
    if (!ts_draw_glyph(dl, gs, gi, gx, gy, gsc_, r, g, b, a)) return false;
    /* (Mongolian and Phags-pa, scripts written down the page: on their side even when upright is asked) */
    uint8_t vr = (cp >= 0x1800 && cp <= 0x18AF) || (cp >= 0xA840 && cp <= 0xA877) ? 2 : ts_vo_rotated(cp) ? 1 : 0;
    if (vr)
        for (int k = c0; k < dl->count; k++) if (dl->cmds[k].type == DL_GLYPH) dl->cmds[k].u.glyph.vo_r = vr;
    t_emit_last_sp = ts_spacing(cp);
    *pen_x += (xa + t_emit_last_sp) * scale;
    *prev_glyph = owner == 0 ? gi : -1;
    return true;
}

GlyphAtlas *text_shaper_glyph_atlas(void)
{
    return g_atlas;
}

bool text_shaper_glyph_rect(const TextShaper *s, float size_px, uint32_t codepoint, GaRect *out)
{
    if (!s || !out) return false;
    int gi, owner;
    float xa;
    ts_metric(s, codepoint, &gi, &xa, &owner);
    const TextShaper *o = ts_owner_shaper(s, owner);
    Strike *k = o ? ts_strike(o, ts_size_q(size_px), 0) : NULL;
    StrikeGlyph *g = k ? strike_glyph(k, gi) : NULL;
    return g && strike_place(k, g, out);
}

void text_shaper_frame_uses(const DisplayList *dl)
{
    if (!g_atlas || !dl) return;
    float size = (float)glyph_atlas_page_size(g_atlas);
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        if (c->type == DL_GLYPH && c->u.glyph.v1 > c->u.glyph.v0)
            glyph_atlas_touch(g_atlas, c->u.glyph.font_slot, (int)(c->u.glyph.v0 * size + 0.5f));
    }
}

void text_shaper_frame_sent(const DisplayList *dl)
{
    if (!g_atlas) return;
    text_shaper_frame_uses(dl);
    glyph_atlas_frame_sent(g_atlas);
}

TextShaper *text_shaper_create(const char *ttf_path, float size_pixels)
{
    if (!ttf_path || size_pixels <= 0) return NULL;

    FILE *f = fopen(ttf_path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);

    uint8_t *data = (uint8_t *)malloc((size_t)sz);
    if (!data) { fclose(f); return NULL; }
    if (fread(data, 1, (size_t)sz, f) != (size_t)sz) {
        free(data); fclose(f); return NULL;
    }
    fclose(f);
    return text_shaper_create_from_memory(data, (size_t)sz, 0, size_pixels);
}

TextShaper *text_shaper_create_from_memory(uint8_t *data, size_t size, int font_index, float size_pixels)
{
    return text_shaper_create_from_memory_ex(data, size, font_index, size_pixels, 0);
}

/* A shaper's font data given back: unmapped, or freed. */
static void ts_release_data(uint8_t *data, bool mapped)
{
#ifdef _WIN32
    if (mapped) {
        if (data) UnmapViewOfFile(data);
        return;
    }
#endif
    (void)mapped;
    free(data);
}

static TextShaper *ts_create(uint8_t *data, size_t size, int font_index, float size_pixels,
                             int embolden, bool mapped)
{
    if (!data || size == 0 || size_pixels <= 0) { ts_release_data(data, mapped); return NULL; }
    int offset = stbtt_GetFontOffsetForIndex(data, font_index < 0 ? 0 : font_index);
    if (offset < 0) { ts_release_data(data, mapped); return NULL; }

    TextShaper *s = (TextShaper *)calloc(1, sizeof(TextShaper));
    if (!s) { ts_release_data(data, mapped); return NULL; }

    s->font_offset = offset;
    s->ttf_data = data;
    s->ttf_size = size;
    s->ttf_mapped = mapped;
    s->embolden = embolden > 0 ? embolden : 0;
    s->size_pixels = size_pixels;

    if (!stbtt_InitFont(&s->font, s->ttf_data, offset)) {
        text_shaper_destroy(s);
        return NULL;
    }
    ts_find_color_tables(s, offset);
    s->metric_pages = calloc(TS_METRIC_PAGES, sizeof(*s->metric_pages));
    s->kern = calloc(TS_KERN_SLOTS, sizeof(*s->kern));
    if (!s->metric_pages || !s->kern) {
        text_shaper_destroy(s);
        return NULL;
    }

    /* CSS sizes fonts by the em box, not the ascender-to-descender distance:
     * "16px Arial" means 16/2048 em units.  ScaleForPixelHeight would use
     * the hhea ascent+descent (2288 for Arial), making every glyph ~11%
     * narrower than Chrome's em-based metrics. */
    s->scale = stbtt_ScaleForMappingEmToPixels(&s->font, size_pixels);
    int ascent, descent, line_gap;
    stbtt_GetFontVMetrics(&s->font, &ascent, &descent, &line_gap);
    {
        /* (as DirectWrite takes them: OS/2's win ascent and descent, or its typo ones when
         * USE_TYPO_METRICS says so; the line gap what hhea's height has beyond them) */
        const uint8_t *d = s->ttf_data;
        stbtt_uint32 os2 = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)offset, "OS/2");
        if (os2 && os2 + 78 <= s->ttf_size && !getenv("CYBER_HHEA_METRICS")) {
            int fss = ttUSHORT(d + os2 + 62);
            int ta = ttSHORT(d + os2 + 68), td = ttSHORT(d + os2 + 70), tg = ttSHORT(d + os2 + 72);
            int wa = ttUSHORT(d + os2 + 74), wd = ttUSHORT(d + os2 + 76);
            int hh = ascent - descent + line_gap;
            if ((fss & 0x80) && ta - td > 0) { ascent = ta; descent = td; line_gap = tg > 0 ? tg : 0; }
            else if (wa + wd > 0) { ascent = wa; descent = -wd; line_gap = hh - (wa + wd) > 0 ? hh - (wa + wd) : 0; }
        }
    }
    s->ascent   = (float)ascent * s->scale;
    s->descent  = (float)descent * s->scale;
    s->line_gap = (float)line_gap * s->scale;
    if (s->descent > 0.0f) s->descent = 0.0f;   /* (a descender given above the baseline: none, as browsers take it) */
    if (s->ascent < 0.0f) s->ascent = 0.0f;
    s->baseline = s->ascent;
    return s;
}

static void span_clear(void);
void text_shaper_destroy(TextShaper *s)
{
    span_clear();   /* (its spans: another font may come to have its address) */
    if (!s) return;
    strike_free_all(s);       /* (their atlas entries go when evicted) */
    if (s->metric_pages) {
        for (int i = 0; i < TS_METRIC_PAGES; i++) free((void *)s->metric_pages[i]);
        free((void *)s->metric_pages);
    }
    free((void *)s->kern);
    free(s->ur);
    if (s->lazy_free) s->lazy_free(s->font.glyph_hook_ud);
    ts_release_data(s->ttf_data, s->ttf_mapped);
    free(s);
}

void text_shaper_set_glyph_source(TextShaper *s, void (*fill)(void *, unsigned char *, int), void *ud,
                                  void (*free_ud)(void *))
{
    s->font.glyph_hook = fill;
    s->font.glyph_hook_ud = ud;
    s->lazy_free = free_ud;
}

TextShaper *text_shaper_create_from_memory_ex(uint8_t *data, size_t size, int font_index, float size_pixels,
                                              int embolden)
{
    return ts_create(data, size, font_index, size_pixels, embolden, false);
}

TextShaper *text_shaper_create_from_mapped(uint8_t *view, size_t size, int font_index, float size_pixels)
{
    return ts_create(view, size, font_index, size_pixels, 0, true);
}

/* The height of "x" and the advance of "0", as fractions of the em (CSS's
 * ex and ch); 0 when the font has no such glyph. */
float text_shaper_x_height(const TextShaper *s)
{
    int x0, y0, x1, y1;
    if (!s || !stbtt_FindGlyphIndex(&s->font, 'x') || !stbtt_GetCodepointBox(&s->font, 'x', &x0, &y0, &x1, &y1))
        return 0.0f;
    return (float)y1 * s->scale / s->size_pixels;
}

/* The height of "H" as a fraction of the em (the cap height); 0 when none. */
bool text_shaper_is_italic(const TextShaper *s)
{
    if (!s) return false;
    const stbtt_uint8 *d = s->font.data;
    stbtt_uint32 at = (stbtt_uint32)s->font.fontstart;
    stbtt_uint32 os2 = stbtt__find_table((stbtt_uint8 *)d, at, "OS/2");
    if (os2 && (ttUSHORT(d + os2 + 62) & 0x0201)) return true;   /* (italic, oblique) */
    stbtt_uint32 head = stbtt__find_table((stbtt_uint8 *)d, at, "head");
    if (head && (ttUSHORT(d + head + 44) & 2)) return true;
    stbtt_uint32 post = stbtt__find_table((stbtt_uint8 *)d, at, "post");
    if (post && ttLONG(d + post + 4) != 0) return true;   /* (italicAngle, 16.16) */
    return false;
}

float text_shaper_cap_height(const TextShaper *s)
{
    int x0, y0, x1, y1;
    if (!s || !stbtt_FindGlyphIndex(&s->font, 'H') || !stbtt_GetCodepointBox(&s->font, 'H', &x0, &y0, &x1, &y1))
        return 0.0f;
    return (float)y1 * s->scale / s->size_pixels;
}

bool text_shaper_deco_metrics(const TextShaper *s, float *ul_pos, float *ul_th, float *st_pos, float *st_th)
{
    if (!s) return false;
    const stbtt_uint8 *d = s->font.data;
    stbtt_uint32 at = (stbtt_uint32)s->font.fontstart;
    float k = s->scale / s->size_pixels;
    bool any = false;
    stbtt_uint32 post = stbtt__find_table((stbtt_uint8 *)d, at, "post");
    if (post) {
        int pos = ttSHORT(d + post + 8), th = ttSHORT(d + post + 10);
        if (th > 0) { *ul_pos = (float)-pos * k; *ul_th = (float)th * k; any = true; }
    }
    stbtt_uint32 os2 = stbtt__find_table((stbtt_uint8 *)d, at, "OS/2");
    if (os2) {
        int sz = ttSHORT(d + os2 + 26), pos = ttSHORT(d + os2 + 28);
        if (sz > 0) { *st_pos = (float)pos * k; *st_th = (float)sz * k; }
    }
    return any;
}

float text_shaper_zero_advance(const TextShaper *s)
{
    int adv, lsb;
    /* (-1: no '0' glyph; its advance may be zero) */
    if (!s || !stbtt_FindGlyphIndex(&s->font, '0')) return -1.0f;
    stbtt_GetCodepointHMetrics(&s->font, '0', &adv, &lsb);
    return (float)adv * s->scale / s->size_pixels;
}

float text_shaper_cp_advance(const TextShaper *s, uint32_t cp, bool vert)
{
    /* (-1: no glyph for it; of the em) */
    if (!s || s->size_pixels <= 0.0f) return -1.0f;
    int gi = stbtt_FindGlyphIndex(&s->font, (int)cp);
    if (!gi) return -1.0f;
    if (vert) {
        const uint8_t *d = s->ttf_data;
        stbtt_uint32 vhea = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font_offset, "vhea");
        stbtt_uint32 vmtx = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font_offset, "vmtx");
        if (!vhea || !vmtx) return 1.0f;
        int nlong = ttUSHORT(d + vhea + 34);
        if (nlong <= 0) return 1.0f;
        int k = gi < nlong ? gi : nlong - 1;
        return (float)ttUSHORT(d + vmtx + 4 * k) * s->scale / s->size_pixels;
    }
    int adv, lsb;
    stbtt_GetGlyphHMetrics(&s->font, gi, &adv, &lsb);
    return (float)adv * s->scale / s->size_pixels;
}

float text_shaper_zero_vadvance(const TextShaper *s)
{
    /* (its vmtx advance height, of the em; 1 without one) */
    if (!s) return 1.0f;
    int gi = stbtt_FindGlyphIndex(&s->font, '0');
    const uint8_t *d = s->ttf_data;
    stbtt_uint32 vhea = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font_offset, "vhea");
    stbtt_uint32 vmtx = stbtt__find_table((stbtt_uint8 *)d, (stbtt_uint32)s->font_offset, "vmtx");
    if (!gi || !vhea || !vmtx || s->size_pixels <= 0.0f) return 1.0f;
    int nlong = ttUSHORT(d + vhea + 34);
    if (nlong <= 0) return 1.0f;
    int k = gi < nlong ? gi : nlong - 1;
    int adv = ttUSHORT(d + vmtx + 4 * k);
    return (float)adv * s->scale / s->size_pixels;
}

void text_shaper_set_ranges(TextShaper *s, const uint32_t *pairs, int n)
{
    if (!s || !pairs || n <= 0) return;
    uint32_t *c = (uint32_t *)malloc((size_t)n * 2 * sizeof(uint32_t));
    if (!c) return;
    memcpy(c, pairs, (size_t)n * 2 * sizeof(uint32_t));
    free(s->ur);
    s->ur = c;
    s->ur_n = n;
}

/* (size-adjust: everything of the face scaled by f, before anything is measured) */
void text_shaper_size_adjust(TextShaper *s, float f)
{
    if (!s || !(f > 0.0f) || f == 1.0f) return;
    s->adj = f;
    s->scale *= f;
    s->ascent *= f;
    s->descent *= f;
    s->line_gap *= f;
    s->baseline = s->ascent;
}

void text_shaper_override_vmetrics(TextShaper *s, float ascent, float descent, float line_gap)
{
    if (!s || s->size_pixels <= 0.0f) return;
    if (ascent >= 0.0f) s->ascent = ascent * s->size_pixels;
    if (descent >= 0.0f) s->descent = -descent * s->size_pixels;
    if (line_gap >= 0.0f) s->line_gap = line_gap * s->size_pixels;
}

float text_shaper_get_size_adjust(const TextShaper *s) { return s && s->adj > 0.0f ? s->adj : 1.0f; }

float text_shaper_raw_ascent(const TextShaper *s)
{
    return s && s->size_pixels > 0.0f ? s->baseline / s->size_pixels : 0.0f;
}

bool text_shaper_vmetrics(const TextShaper *s, float *ascent, float *descent, float *line_gap)
{
    if (!s || s->size_pixels <= 0.0f) return false;
    if (ascent) *ascent = s->ascent / s->size_pixels;
    if (descent) *descent = -s->descent / s->size_pixels;
    if (line_gap) *line_gap = s->line_gap / s->size_pixels;
    return true;
}

float text_shaper_normal_line_height(const TextShaper *s, float font_size)
{
    float a, d, g;
    if (!text_shaper_vmetrics(s, &a, &d, &g) || font_size <= 0.0f) return 0.0f;
    /* Browsers round ascent, descent and line gap to whole pixels. */
    return roundf(a * font_size) + roundf(d * font_size) + roundf(g * font_size);
}

/* v as "%.2f" prints it, without the C library's (slow) double formatting: the canvas text of Google Docs' load spent
 * ~270 ms printing its glyph outlines.  NaN and values past 1e15 are clamped. */
static int ts_fmt2(char *t, double v)
{
    if (!(v > -1e15 && v < 1e15)) v = v != v ? 0.0 : v < 0 ? -1e15 : 1e15;   /* (NaN and the far off: clamped, the line kept short) */
    int n = 0;
    /* (|v| * 100 exactly: 53 bits times 7 fit a long double's 64, so ties round to even as printf rounds them) */
    if (signbit(v)) t[n++] = '-';
    long double r = fabsl((long double)v) * 100.0L, fl = floorl(r), fr = r - fl;
    long long q = (long long)fl;
    if (fr > 0.5L || (fr == 0.5L && (q & 1))) q++;
    long long ip = q / 100;
    int fp = (int)(q % 100);
    char d[24];
    int k = 0;
    do { d[k++] = (char)('0' + ip % 10); ip /= 10; } while (ip);
    while (k) t[n++] = d[--k];
    t[n++] = '.';
    t[n++] = (char)('0' + fp / 10);
    t[n++] = (char)('0' + fp % 10);
    t[n] = 0;
    return n;
}

static void ts_path_put(char **out, size_t *len, size_t *cap, const char *fmt, double a, double b, double c, double d, double e, double f, int nv)
{
    char t[160];
    int w = 0;
    if (nv == 2 || nv == 4 || nv == 6) {
        /* (fmt is "<letter>%.2f %.2f ...": the letter, then nv numbers apart by spaces) */
        double vs[6] = { a, b, c, d, e, f };
        t[w++] = fmt[0];
        for (int i = 0; i < nv; i++) {
            if (i) t[w++] = ' ';
            w += ts_fmt2(t + w, vs[i]);
        }
        t[w] = 0;
    } else w = snprintf(t, sizeof t, "%s", fmt);
    if (w <= 0) return;
    if (*len + (size_t)w + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 1024;
        while (nc < *len + (size_t)w + 1) nc *= 2;
        char *p = (char *)realloc(*out, nc);
        if (!p) return;
        *out = p;
        *cap = nc;
    }
    memcpy(*out + *len, t, (size_t)w + 1);
    *len += (size_t)w;
}

/* (set: no path text, only the outline's tight bounds [min x, min y, max x, max y] grown here -- a canvas's
 * measureText, which printed and parsed back every point: a page measuring a string in many fonts spent
 * its time in snprintf) */
_Thread_local double *text_shaper_outline_bbox = NULL;
static void ts_bb_pt(double *b, double x, double y)
{
    if (x < b[0]) b[0] = x;
    if (y < b[1]) b[1] = y;
    if (x > b[2]) b[2] = x;
    if (y > b[3]) b[3] = y;
}
/* (a quadratic's or cubic's extremes along one axis: where its derivative is 0 within (0, 1)) */
static void ts_bb_quad(double *b, double x0, double y0, double x1, double y1, double x2, double y2)
{
    ts_bb_pt(b, x2, y2);
    for (int ax = 0; ax < 2; ax++) {
        double p0 = ax ? y0 : x0, p1 = ax ? y1 : x1, p2 = ax ? y2 : x2, den = p0 - 2.0 * p1 + p2;
        if (den == 0.0) continue;
        double t = (p0 - p1) / den;
        if (!(t > 0.0 && t < 1.0)) continue;
        double u = 1.0 - t;
        ts_bb_pt(b, u * u * x0 + 2 * u * t * x1 + t * t * x2, u * u * y0 + 2 * u * t * y1 + t * t * y2);
    }
}
static void ts_bb_cubic(double *b, double x0, double y0, double x1, double y1, double x2, double y2, double x3, double y3)
{
    ts_bb_pt(b, x3, y3);
    for (int ax = 0; ax < 2; ax++) {
        double p0 = ax ? y0 : x0, p1 = ax ? y1 : x1, p2 = ax ? y2 : x2, p3 = ax ? y3 : x3;
        double qa = -p0 + 3 * p1 - 3 * p2 + p3, qb = 2 * (p0 - 2 * p1 + p2), qc = p1 - p0;   /* (the derivative / 3) */
        double ts[2];
        int nt = 0;
        if (fabs(qa) < 1e-12) { if (fabs(qb) > 1e-12) ts[nt++] = -qc / qb; }
        else {
            double disc = qb * qb - 4 * qa * qc;
            if (disc >= 0.0) { double r = sqrt(disc); ts[nt++] = (-qb + r) / (2 * qa); ts[nt++] = (-qb - r) / (2 * qa); }
        }
        for (int i = 0; i < nt; i++) {
            double t = ts[i];
            if (!(t > 0.0 && t < 1.0)) continue;
            double u = 1.0 - t, c0 = u * u * u, c1 = 3 * u * u * t, c2 = 3 * u * t * t, c3 = t * t * t;
            ts_bb_pt(b, c0 * x0 + c1 * x1 + c2 * x2 + c3 * x3, c0 * y0 + c1 * y1 + c2 * y2 + c3 * y3);
        }
    }
}

_Thread_local const TsPathSink *text_shaper_outline_sink = NULL;
/* (v as plutovg_parse_number reads ts_fmt2's text of it: the hundredths rounded as printf does, the integer digits
 * accumulated in float one by one, the two fraction digits over 100.f) */
static float ts_q2f(double v)
{
    if (!(v > -1e15 && v < 1e15)) v = v != v ? 0.0 : v < 0 ? -1e15 : 1e15;
    int neg = signbit(v) ? 1 : 0;
    long double r = fabsl((long double)v) * 100.0L, fl = floorl(r), fr = r - fl;
    long long q = (long long)fl;
    if (fr > 0.5L || (fr == 0.5L && (q & 1))) q++;
    long long ip = q / 100;
    int fp = (int)(q % 100);
    char d[24];
    int k = 0;
    do { d[k++] = (char)(ip % 10); ip /= 10; } while (ip);
    float integer = 0.f;
    while (k) integer = 10.f * integer + (float)d[--k];
    float fraction = (10.f * (float)(fp / 10) + (float)(fp % 10)) / 100.f;
    return (neg ? -1 : 1) * (integer + fraction);
}
_Thread_local double text_shaper_outline_cull = -1.0;
_Thread_local bool text_shaper_outline_skip = false;   /* (no outline at all: the advance only) */
_Thread_local bool text_shaper_outline_glyph_sep = false;
_Thread_local bool text_shaper_outline_no_kern = false;   /* (font-kerning: none, a canvas's) */   /* (a '|' after each glyph's outline: drawn one by one) */
static float ts_trim_of(const TextShaper *s, uint32_t cp, const char *at, const char *after, float xa, bool *shift);
static __thread const char *t_trim_text, *t_trim_from;
double text_shaper_outline_path(const TextShaper *s, const char *utf8, size_t n, double px, double x, double y,
                                char **out, size_t *len, size_t *cap)
{
    if (!s || !utf8 || s->size_pixels <= 0.0f || px <= 0.0) return 0.0;
    double k0 = px / (double)s->size_pixels, pen = x;
    const char *p = utf8, *end = utf8 + n;
    int prev = -1;
    /* (fullwidth punctuation side by side: half the space between them gone, as the page's text) */
    const char *ot = t_trim_text, *of = t_trim_from;
    t_trim_text = t_trim_from = utf8;
    while (p < end && *p) {
        const char *at = p;
        uint32_t cp = utf8_decode(&p);
        /* (bidi controls and the other default ignorables: no glyph, no width -- Google Docs wraps every run of its
         * canvas text in U+202D..U+202C, drawn as two missing-glyph boxes) */
        if (ts_invisible(cp)) continue;
        int gi = 0, owner = 0;
        float xa = 0.0f;
        ts_metric(s, cp, &gi, &xa, &owner);
        bool tshift = false;
        double trim = (double)ts_trim_of(s, cp, at, p, xa, &tshift) * k0;
        if (tshift) pen -= trim;
        const TextShaper *gs = ts_owner_shaper(s, owner);
        if (prev >= 0 && owner == 0 && !text_shaper_outline_no_kern) pen += (double)ts_kern(s, prev, gi) * s->scale * k0;
        prev = owner == 0 ? gi : -1;
        double k = (double)gs->scale * px / (double)(gs->size_pixels > 0.0f ? gs->size_pixels : s->size_pixels);
        stbtt_vertex *v = NULL;
        int nv = gi > 0 && !text_shaper_outline_skip && !(text_shaper_outline_cull >= 0.0 && pen >= text_shaper_outline_cull) ? stbtt_GetGlyphShape(&gs->font, gi, &v) : 0;
        int nv_ = nv;
        bool open = false;
        double *bb_ = text_shaper_outline_bbox;
        double lx_ = 0.0, ly_ = 0.0;
        for (int q = 0; bb_ && q < nv; q++) {
            double vx = pen + v[q].x * k, vy = y - v[q].y * k;
            if (v[q].type == STBTT_vmove || v[q].type == STBTT_vline) ts_bb_pt(bb_, vx, vy);
            else if (v[q].type == STBTT_vcurve) ts_bb_quad(bb_, lx_, ly_, pen + v[q].cx * k, y - v[q].cy * k, vx, vy);
            else if (v[q].type == STBTT_vcubic) ts_bb_cubic(bb_, lx_, ly_, pen + v[q].cx * k, y - v[q].cy * k, pen + v[q].cx1 * k, y - v[q].cy1 * k, vx, vy);
            lx_ = vx; ly_ = vy;
        }
        if (bb_) nv_ = 0;
        const TsPathSink *sk_ = text_shaper_outline_sink;
        if (sk_ && !text_shaper_outline_glyph_sep) {
            for (int q = 0; q < nv_; q++) {
                double vx = pen + v[q].x * k, vy = y - v[q].y * k;
                if (v[q].type == STBTT_vmove) { if (open) sk_->close(sk_->ctx); sk_->move(sk_->ctx, ts_q2f(vx), ts_q2f(vy)); open = true; }
                else if (v[q].type == STBTT_vline) sk_->line(sk_->ctx, ts_q2f(vx), ts_q2f(vy));
                else if (v[q].type == STBTT_vcurve) sk_->quad(sk_->ctx, ts_q2f(pen + v[q].cx * k), ts_q2f(y - v[q].cy * k), ts_q2f(vx), ts_q2f(vy));
                else if (v[q].type == STBTT_vcubic) sk_->cubic(sk_->ctx, ts_q2f(pen + v[q].cx * k), ts_q2f(y - v[q].cy * k), ts_q2f(pen + v[q].cx1 * k), ts_q2f(y - v[q].cy1 * k), ts_q2f(vx), ts_q2f(vy));
            }
            if (open) sk_->close(sk_->ctx);
            nv_ = 0;
            open = false;
        }
        for (int q = 0; q < nv_; q++) {
            double vx = pen + v[q].x * k, vy = y - v[q].y * k;
            if (v[q].type == STBTT_vmove) { if (open) ts_path_put(out, len, cap, "Z", 0, 0, 0, 0, 0, 0, 0); ts_path_put(out, len, cap, "M%.2f %.2f", vx, vy, 0, 0, 0, 0, 2); open = true; }
            else if (v[q].type == STBTT_vline) ts_path_put(out, len, cap, "L%.2f %.2f", vx, vy, 0, 0, 0, 0, 2);
            else if (v[q].type == STBTT_vcurve) ts_path_put(out, len, cap, "Q%.2f %.2f %.2f %.2f", pen + v[q].cx * k, y - v[q].cy * k, vx, vy, 0, 0, 4);
            else if (v[q].type == STBTT_vcubic) ts_path_put(out, len, cap, "C%.2f %.2f %.2f %.2f %.2f %.2f", pen + v[q].cx * k, y - v[q].cy * k, pen + v[q].cx1 * k, y - v[q].cy1 * k, vx, vy, 6);
        }
        if (open) ts_path_put(out, len, cap, "Z", 0, 0, 0, 0, 0, 0, 0);
        if (open && text_shaper_outline_glyph_sep) ts_path_put(out, len, cap, "|", 0, 0, 0, 0, 0, 0, 0);
        if (v) stbtt_FreeShape(&gs->font, v);
        pen += (double)xa * k0;
        if (!tshift) pen -= trim;
    }
    t_trim_text = ot; t_trim_from = of;
    return pen - x;
}

bool text_shaper_measure(const TextShaper *s, const char *utf8,
                         float *out_width, float *out_height)
{
    if (!s || !utf8) return false;
    float x = 0.0f;
    int prev_glyph = -1;
    t_as_prev = t_as_seed;
    t_as_seed = 0;
    const char *p = utf8;
    uint32_t cp;
    float last_sp = 0.0f;
    while ((cp = utf8_decode(&p)) != 0) {
        if (cp == '\n') { x = 0; prev_glyph = -1; continue; }
        if (ts_invisible(cp)) continue;
        int gi, owner;
        float xa;
        ts_metric(s, cp, &gi, &xa, &owner);
        if (t_ot_n > 0 && owner == 0) {
            int lg;
            float lx;
            if (ts_ligature(s, gi, &p, p + strlen(p), &lg, &lx)) { gi = lg; xa = lx; }
        }
        bool upr = ts_upright_adv(ts_owner_shaper(s, owner) ? ts_owner_shaper(s, owner) : s, cp, gi, &xa, NULL);
        if (prev_glyph >= 0 && owner == 0 && !upr) {
            x += (float)ts_kern(s, prev_glyph, gi) * s->scale;
        }
        if (ts_cluster_cont(cp)) x -= last_sp;
        last_sp = ts_spacing(cp);
        x += xa + last_sp + ts_autospace(s, cp);
        prev_glyph = owner == 0 ? gi : -1;
    }
    if (out_width)  *out_width  = x;
    if (out_height) *out_height = s->baseline - s->descent + s->line_gap;
    return true;
}

bool text_shaper_shape_to_display_list(const TextShaper *s,
                                       const char *utf8,
                                       float x, float y,
                                       float r, float g, float b, float a,
                                       DisplayList *dl)
{
    return text_shaper_shape_to_display_list_scaled(s, utf8, x, y, 1.0f, r, g, b, a, dl);
}

bool text_shaper_shape_to_display_list_scaled(const TextShaper *s,
                                       const char *utf8,
                                       float x, float y, float scale,
                                       float r, float g, float b, float a,
                                       DisplayList *dl)
{
    if (!s || !utf8 || !dl) return false;
    if (scale <= 0.0f) scale = 1.0f;
    float pen_x = x;
    float pen_y = y + s->baseline * scale;
    int prev_glyph = -1;
    const char *p = utf8;
    uint32_t cp;
    while ((cp = utf8_decode(&p)) != 0) {
        if (cp == '\n') {
            pen_x = x;
            pen_y += (s->baseline - s->descent + s->line_gap) * scale;
            prev_glyph = -1;
            continue;
        }
        if (!ts_emit_glyph(s, cp, &pen_x, pen_y, scale, &prev_glyph, r, g, b, a, dl))
            return false;
    }
    return true;
}

/* Measure the advance of the span [start, end) at the loaded size (unscaled). */
/* Fullwidth punctuation collapsing (css-text-4 text-spacing-trim, normal): of
 * two side by side, half the space between them goes.  Which class a code
 * point is of: 1 opening, 2 closing or a stop, 3 a middle dot or ideographic
 * space; 0 none. */
static int ts_cjk_punct(uint32_t c)
{
    switch (c) {
    case 0x3008: case 0x300A: case 0x300C: case 0x300E: case 0x3010: case 0x3014: case 0x3016: case 0x3018:
    case 0x301A: case 0x301D: case 0xFF08: case 0xFF3B: case 0xFF5B: case 0xFF5F:
    case 0x2018: case 0x201C:   /* (quotes: fullwidth in a CJK font only, by the advance) */
        return 1;
    case 0x3009: case 0x300B: case 0x300D: case 0x300F: case 0x3011: case 0x3015: case 0x3017: case 0x3019:
    case 0x301B: case 0x301E: case 0x301F: case 0xFF09: case 0xFF3D: case 0xFF5D: case 0xFF60:
    case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0x2019: case 0x201D:
        return 2;
    case 0x30FB: case 0x3000: case 0xFF1A: case 0xFF1B:
        return 3;
    default:
        return 0;
    }
}

/* The start of the text a span is of, while one is measured or drawn: what
 * comes before it counts. */
/* (t_trim_text, t_trim_from: declared above text_shaper_outline_path; t_trim_from: where the span starts, a line's start, nothing before it on the line) */

/* How much of cp's advance goes, by its neighbours (at [at, after) in the
 * text): first of the pair for a closing one, second for an opening one. */
static void ts_metric(const TextShaper *s, uint32_t cp, int *glyph_index, float *xadvance, int *owner_out);
static float ts_trim_of(const TextShaper *s, uint32_t cp, const char *at, const char *after, float xa, bool *shift)
{
    *shift = false;
    int k = ts_cjk_punct(cp);
    if (!k || !t_trim_text || xa < 15.0f || (t_autospace & 4)) return 0.0f;   /* (4: text-spacing-trim: space-all) */
    if (k == 2) {
        const char *q = after;
        uint32_t next = utf8_decode(&q);
        int nk = ts_cjk_punct(next);
        if (nk == 2 || nk == 3 || next == ')' || next == ']' || next == '}') return xa / 2.0f;   /* (a narrow closing one too) */
    } else if (k == 1 && at > t_trim_text && at != t_trim_from) {
        const char *q = at - 1;
        while (q > t_trim_text && ((unsigned char)*q & 0xC0) == 0x80) q--;
        uint32_t prev = utf8_decode(&q);
        int pk = ts_cjk_punct(prev);
        if (pk) {
            /* (a closing quote: only a fullwidth one; an opening one, as a narrow bracket, any) */
            int pg, po;
            float pxa = 0.0f;
            if (pk == 2 && prev >= 0x2018 && prev <= 0x201D) { ts_metric(s, prev, &pg, &pxa, &po); if (pxa < 15.0f) pk = 0; }
        }
        if (pk || prev == '(' || prev == '[' || prev == '{') { *shift = true; return xa / 2.0f; }
    }
    return 0.0f;
}

static float ts_measure_span(const TextShaper *s, const char *start, const char *end)
{
    float x = 0.0f, last_sp = 0.0f;
    t_as_prev = t_as_seed;
    t_as_seed = 0;
    int prev_glyph = -1;
    const char *p = start;
    while (p < end) {
        const char *save = p;
        uint32_t cp = utf8_decode(&p);
        if (cp == 0 || p > end) { p = save; break; }
        if (ts_invisible(cp)) continue;
        int gi, owner;
        float xa;
        if (p < end) { const char *q_ = p; uint32_t nx = utf8_decode(&q_); t_vs = nx == 0xFE0E || nx == 0xFE0F ? nx : 0; }
        { const char *zb_ = start; t_zwj = save - 3 >= zb_ && (unsigned char)save[-3] == 0xE2 && (unsigned char)save[-2] == 0x80 && (unsigned char)save[-1] == 0x8D; }
        ts_metric(s, cp, &gi, &xa, &owner);
        t_vs = 0;
        t_zwj = false;
        if (t_ot_n > 0 && owner == 0) {
            int lg;
            float lx;
            if (ts_ligature(s, gi, &p, end, &lg, &lx)) { gi = lg; xa = lx; }
        }
        bool upr = ts_upright_adv(ts_owner_shaper(s, owner) ? ts_owner_shaper(s, owner) : s, cp, gi, &xa, NULL);
        if (prev_glyph >= 0 && owner == 0 && !upr) {
            x += (float)ts_kern(s, prev_glyph, gi) * s->scale;
        }
        bool trim_shift;
        x -= ts_trim_of(s, cp, save, p, xa, &trim_shift);
        if (ts_cluster_cont(cp)) x -= last_sp;
        last_sp = ts_spacing(cp);
        x += xa + last_sp + ts_autospace(s, cp);
        prev_glyph = owner == 0 ? gi : -1;
    }
    return x;
}

/* Letter test for hyphen break opportunities: ASCII letters plus a coarse
 * non-ASCII approximation (anything outside ASCII that is not a dash/quote
 * or an Arabic-Indic digit).  Good enough for Latin/CJK text; digits are
 * deliberately excluded so number ranges like "2018-19" never split. */
static bool ts_is_letter(uint32_t cp)
{
    if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) return true;
    if (cp >= 0x80) {
        if (cp >= 0x2010 && cp <= 0x2027) return false;  /* dashes, quotes */
        if ((cp >= 0x0660 && cp <= 0x0669) || (cp >= 0x06F0 && cp <= 0x06F9))
            return false;  /* Arabic-Indic digits */
        if (cp >= 0xFF10 && cp <= 0xFF19) return false;  /* fullwidth digits */
        return true;
    }
    return false;
}

/* Find the best hyphen break point inside [word_start, word_end) that fits
 * `avail` pixels: the longest prefix ending immediately after a hyphen
 * (U+002D/U+2010/U+2013) that is followed by a letter, per UAX #14's
 * break-after-hyphen rule.  Returns NULL when no such prefix fits. */
static const char *ts_find_hyphen_break(const TextShaper *s,
                                        const char *word_start,
                                        const char *word_end,
                                        float avail, float scale)
{
    const char *best = NULL;
    const char *q = word_start;
    while (q < word_end) {
        uint32_t c2 = utf8_decode(&q);
        if (c2 == 0) break;
        if ((c2 == '-' || c2 == 0x2010 || c2 == 0x2013) && q < word_end) {
            const char *nq = q;
            uint32_t nc = utf8_decode(&nq);
            if (nc != 0 && ts_is_letter(nc)) {
                float pw = ts_measure_span(s, word_start, q) * scale;
                if (pw <= avail + 0.001f) best = q;
                else break;  /* longer prefixes cannot fit either */
            }
        }
    }
    return best;
}

/* Emit glyphs for one span [gp, gend) advancing *pen_x.  Baseline gy is
 * precomputed by the caller (CSS strut model). */
static bool ts_emit_span_glyphs(const TextShaper *s, const char *gp,
                                const char *gend, float *pen_x, float gy,
                                float scale, int *prev_glyph,
                                float r, float g, float b, float a,
                                DisplayList *dl)
{
    const char *zb_ = gp;
    while (gp < gend) {
        const char *at = gp;
        uint32_t gc = utf8_decode(&gp);
        if (gc == 0) break;
        if (gc < 0x20 && gc != ' ') continue; /* control chars: no glyph */
        if ((gc == 'i' || gc == 'j') && gp < gend) {
            /* (a mark above after it: dotless, the mark its dot) */
            const char *nq = gp;
            uint32_t nc = utf8_decode(&nq);
            uint32_t dl_ = gc == 'i' ? 0x131 : 0x237;
            if (nc == 0x307) gp = nq;   /* (its own dot) */
            else if (nc >= 0x300 && nc <= 0x314 && text_shaper_has_glyph(s, dl_)) gc = dl_;
        }
        /* (a trimmed opening one drawn into the half it gave up, a closing one
         * with the half after it gone) */
        float trim = 0.0f;
        bool shift = false;
        if (t_trim_text && ts_cjk_punct(gc)) {
            int gi, owner;
            float xa;
            ts_metric(s, gc, &gi, &xa, &owner);
            trim = ts_trim_of(s, gc, at, gp, xa, &shift) * scale;
        }
        if (shift) *pen_x -= trim;
        if (t_ot_n > 0) {
            int gi0, ow0, lg;
            float xa0, lx;
            ts_metric(s, gc, &gi0, &xa0, &ow0);
            if (ow0 == 0 && ts_ligature(s, gi0, &gp, gend, &lg, &lx)) { t_force_gi = lg; t_force_xa = lx; }
        }
        if (gp < gend) { const char *q_ = gp; uint32_t nx = utf8_decode(&q_); t_vs = nx == 0xFE0E || nx == 0xFE0F ? nx : 0; }
        t_zwj = at - 3 >= zb_ && (unsigned char)at[-3] == 0xE2 && (unsigned char)at[-2] == 0x80 && (unsigned char)at[-1] == 0x8D;
        bool ok_ = ts_emit_glyph(s, gc, pen_x, gy, scale, prev_glyph, r, g, b, a, dl);
        t_vs = 0;
        t_zwj = false;
        if (!ok_) return false;
        t_force_gi = -1;
        if (trim > 0.0f && !shift) *pen_x -= trim;
    }
    return true;
}

/* Where each wrapped line starts, recorded by ts_wrap_walk while a
 * truncation asks for it (line n starts at t_line_starts[n - 1]). */
static __thread const char **t_line_starts;
static __thread int t_line_starts_cap;

static void ts_note_line(int line, const char *start)
{
    if (t_line_starts && line >= 1 && line <= t_line_starts_cap) t_line_starts[line - 1] = start;
}

/* The lines ts_wrap_walk draws, recorded while text_shaper_wrap_lines asks
 * for them: each opened at its first drawn byte and closed at the byte
 * after its last. */
static __thread TsLine *t_lines;
static __thread int t_lines_cap, t_lines_n;
static __thread const char *t_lines_base;
static __thread float t_lines_em;   /* (line top to em box top: the half-leading) */

static void ts_line_open(const char *start, float x, float y)
{
    if (!t_lines || t_lines_n >= t_lines_cap) return;
    t_lines[t_lines_n].start = (uint32_t)(start - t_lines_base);
    t_lines[t_lines_n].x = x;
    t_lines[t_lines_n].y = y + t_lines_em;
}

static void ts_line_close(const char *end, float width)
{
    if (!t_lines) return;
    if (t_lines_n < t_lines_cap) {
        t_lines[t_lines_n].end = (uint32_t)(end - t_lines_base);
        t_lines[t_lines_n].width = width;
    }
    t_lines_n++;
}

static bool ts_wrap_walk(const TextShaper *s, const char *utf8,
                         float x, float y, float cont_x,
                         float first_width, float cont_width,
                         float scale, float line_advance,
                         int cont2_from_line, float cont2_x, float cont2_width,
                         bool emit, float r, float g, float b, float a,
                         DisplayList *dl, TsWrapResult *out);

#define TS_ELLIPSIS "\xE2\x80\xA6"

/* `head` (n bytes) shortened until head + "..." is at most `limit` wide, as a
 * malloc'd string with the ellipsis. */
static char *ts_fit_with_ellipsis(const TextShaper *s, const char *head, size_t n, float scale, float limit,
                                  const char *prefix, size_t prefix_len)
{
    float ew = ts_measure_span(s, TS_ELLIPSIS, TS_ELLIPSIS + 3) * scale;
    for (;;) {
        while (n && (head[n - 1] == ' ' || head[n - 1] == '\t' || head[n - 1] == '\n')) n--;
        if (n == 0 || ts_measure_span(s, head, head + n) * scale + ew <= limit + 0.01f) break;
        n--;
        while (n && ((unsigned char)head[n] & 0xC0) == 0x80) n--;     /* whole UTF-8 sequences */
    }
    char *out = (char *)malloc(prefix_len + n + 4);
    if (!out) return NULL;
    memcpy(out, prefix, prefix_len);
    memcpy(out + prefix_len, head, n);
    memcpy(out + prefix_len + n, TS_ELLIPSIS, 4);
    return out;
}

char *text_shaper_truncate_lines(const TextShaper *s, const char *utf8, float x, float cont_x,
                                 float first_width, float cont_width, float scale, int max_lines)
{
    if (!s || !utf8 || max_lines < 1 || max_lines > 64) return NULL;
    const char *starts[65] = { 0 };
    starts[0] = utf8;
    t_line_starts = starts;
    t_line_starts_cap = max_lines + 1;
    TsWrapResult wr;
    ts_wrap_walk(s, utf8, x, 0.0f, cont_x, first_width, cont_width, scale, 1.0f, 0, 0.0f, 0.0f,
                 false, 0, 0, 0, 0, NULL, &wr);
    t_line_starts = NULL;
    t_line_starts_cap = 0;
    if (!starts[max_lines]) return NULL;                 /* fits in max_lines */
    const char *last = starts[max_lines - 1] ? starts[max_lines - 1] : utf8;
    const char *cut = starts[max_lines];
    if (cut < last) return NULL;
    float limit = max_lines == 1 ? first_width : cont_width;
    return ts_fit_with_ellipsis(s, last, (size_t)(cut - last), scale, limit, utf8, (size_t)(last - utf8));
}

char *text_shaper_truncate_width(const TextShaper *s, const char *utf8, float scale, float width)
{
    if (!s || !utf8) return NULL;
    size_t n = strlen(utf8);
    if (ts_measure_span(s, utf8, utf8 + n) * scale <= width + 0.01f) return NULL;
    return ts_fit_with_ellipsis(s, utf8, n, scale, width, "", 0);
}

/* Shared word-wrap walker.  When emit is false this only measures.  Words are
 * maximal runs of non-space codepoints plus their trailing spaces; a line is
 * never broken before its first word. */
static bool ts_wrap_walk(const TextShaper *s, const char *utf8,
                         float x, float y, float cont_x,
                         float first_width, float cont_width,
                         float scale, float line_advance,
                         int cont2_from_line, float cont2_x, float cont2_width,
                         bool emit, float r, float g, float b, float a,
                         DisplayList *dl, TsWrapResult *out)
{
    if (!s || !utf8 || scale <= 0.0f) return false;
    if (line_advance <= 0.0f)
        line_advance = (s->baseline - s->descent + s->line_gap) * scale;
    if (out) {
        memset(out, 0, sizeof(*out));
        out->line_advance = line_advance;
        out->last_end_x = x;
    }

    float pen_x = x;
    float pen_y = y;
    float line_start_x = x;
    float limit = first_width;
    int lines = 1;
    float max_width = 0.0f;
    int prev_glyph = -1;

    const char *word_start = utf8;
    const char *p = utf8;
    if (t_lines) {
        t_lines_em = (line_advance - s->size_pixels * scale) * 0.5f;
        ts_line_open(utf8, x, y);
    }
    for (;;) {
        /* A word ends after the next space (or at the string end). */
        uint32_t cp;
        const char *save = p;
        cp = utf8_decode(&p);
        bool at_end = (cp == 0);
        bool is_space = (cp == ' ' || cp == '\t' || cp == '\n');
        if (!at_end && !is_space) continue;

        /* Emit/measure the completed word [word_start, p) — for a space the
         * space itself is included as the word's trailing advance. */
        const char *word_end = at_end ? p : p;
        /* CSS white-space processing discards spaces at the end of a line, so
         * the fit test must use the width up to the last non-space codepoint;
         * the full width (with trailing spaces) still advances the pen when
         * the word stays on the line. */
        const char *trim_end = word_start;
        {
            const char *q = word_start;
            while (q < word_end) {
                const char *save = q;
                uint32_t c2 = utf8_decode(&q);
                if (c2 == 0) break;
                if (c2 != ' ' && c2 != '\t' && c2 != '\n') trim_end = q;
                (void)save;
            }
        }
        float word_w = ts_measure_span(s, word_start, word_end) * scale;
        float word_fit_w = ts_measure_span(s, word_start, trim_end) * scale;
        bool at_line_start = (pen_x <= line_start_x + 0.001f);
        /* UAX #14 hyphen break, case B: at a line start (including a run
         * that begins in a narrow sliver, e.g. a link starting mid-line that
         * the layout pushed to wrap mode) a word too wide for the whole line
         * still breaks at a hyphen when a prefix fits — Chrome splits
         * "comic-book" as "comic-"/"book" rather than overflowing. */
        if (at_line_start && word_fit_w > limit + 0.001f) {
            const char *bp = ts_find_hyphen_break(s, word_start, word_end,
                                                  limit, scale);
            if (bp && bp > word_start) {
                float half_leading = (line_advance - s->size_pixels * scale) * 0.5f;
                float gy = pen_y + half_leading + s->baseline * scale;
                if (emit) {
                    if (!ts_emit_span_glyphs(s, word_start, bp, &pen_x, gy,
                                             scale, &prev_glyph, r, g, b, a, dl))
                        return false;
                } else {
                    pen_x += ts_measure_span(s, word_start, bp) * scale;
                }
                float used = pen_x - line_start_x;
                if (used > max_width) max_width = used;
                lines++;
                ts_note_line(lines, bp);
                ts_line_close(bp, used);
                float cx = (cont2_from_line > 1 && lines >= cont2_from_line)
                         ? cont2_x : cont_x;
                float cw = (cont2_from_line > 1 && lines >= cont2_from_line)
                         ? cont2_width : cont_width;
                pen_x = cx;
                pen_y += line_advance;
                line_start_x = cx;
                limit = cw;
                prev_glyph = -1;
                word_start = bp;
                ts_line_open(bp, cx, pen_y);
                word_w = ts_measure_span(s, word_start, word_end) * scale;
                /* fall through: emit the remainder on the fresh line */
            }
        }
        if (pen_x > line_start_x + 0.001f && pen_x - line_start_x + word_fit_w > limit) {
            /* UAX #14 hyphen break, case A: the word doesn't fit the rest of
             * the line, but a prefix ending right after a hyphen does — break
             * there instead of wrapping the whole word. */
            const char *bp = ts_find_hyphen_break(s, word_start, word_end,
                                                  limit - (pen_x - line_start_x),
                                                  scale);
            if (bp && bp > word_start) {
                float half_leading = (line_advance - s->size_pixels * scale) * 0.5f;
                float gy = pen_y + half_leading + s->baseline * scale;
                if (emit) {
                    if (!ts_emit_span_glyphs(s, word_start, bp, &pen_x, gy,
                                             scale, &prev_glyph, r, g, b, a, dl))
                        return false;
                } else {
                    pen_x += ts_measure_span(s, word_start, bp) * scale;
                }
                float used = pen_x - line_start_x;
                if (used > max_width) max_width = used;
                lines++;
                ts_note_line(lines, bp);
                ts_line_close(bp, used);
                float cx = (cont2_from_line > 1 && lines >= cont2_from_line)
                         ? cont2_x : cont_x;
                float cw = (cont2_from_line > 1 && lines >= cont2_from_line)
                         ? cont2_width : cont_width;
                pen_x = cx;
                pen_y += line_advance;
                line_start_x = cx;
                limit = cw;
                prev_glyph = -1;
                word_start = bp;
                ts_line_open(bp, cx, pen_y);
                word_w = ts_measure_span(s, word_start, word_end) * scale;
                /* fall through: emit the remainder on the fresh line */
            } else {
            /* Wrap to the next line before this word.  Skip a leading space
             * on the new line: it belongs to the end of the old line. */
            float used = pen_x - line_start_x;
            if (used > max_width) max_width = used;
            lines++;
            ts_note_line(lines, word_start);
            ts_line_close(word_start, used);
            /* From cont2_from_line on, continuation lines use the second
             * geometry (e.g. full width below an expired float). */
            float cx = (cont2_from_line > 1 && lines >= cont2_from_line)
                     ? cont2_x : cont_x;
            float cw = (cont2_from_line > 1 && lines >= cont2_from_line)
                     ? cont2_width : cont_width;
            pen_x = cx;
            pen_y += line_advance;
            line_start_x = cx;
            limit = cw;
            prev_glyph = -1;
            /* Drop leading whitespace from the word on the new line. */
            while (word_start < word_end) {
                const char *ws = word_start;
                uint32_t wc = utf8_decode(&ws);
                if (wc == ' ' || wc == '\t' || wc == '\n') word_start = ws;
                else break;
            }
            ts_line_open(word_start, cx, pen_y);
            word_w = ts_measure_span(s, word_start, word_end) * scale;
            }
        }

        /* Emit glyphs for [word_start, word_end).  Baseline placement follows
         * the CSS strut model: the em box is centered in the line box, so the
         * baseline sits at half-leading + ascent from the line top. */
        if (emit) {
            float half_leading = (line_advance - s->size_pixels * scale) * 0.5f;
            float gy = pen_y + half_leading + s->baseline * scale;
            if (!ts_emit_span_glyphs(s, word_start, word_end, &pen_x, gy, scale, &prev_glyph, r, g, b, a, dl))
                return false;
        } else {
            pen_x += word_w;
        }

        word_start = word_end;
        if (at_end) break;
        if (cp == '\n') {
            /* Hard newline: flush line and reset. */
            float used = pen_x - line_start_x;
            if (used > max_width) max_width = used;
            lines++;
            ts_note_line(lines, p);
            ts_line_close(p, used);
            float cx = (cont2_from_line > 1 && lines >= cont2_from_line)
                     ? cont2_x : cont_x;
            float cw = (cont2_from_line > 1 && lines >= cont2_from_line)
                     ? cont2_width : cont_width;
            pen_x = cx;
            pen_y += line_advance;
            line_start_x = cx;
            limit = cw;
            prev_glyph = -1;
            ts_line_open(p, cx, pen_y);
        }
    }

    float used = pen_x - line_start_x;
    if (used > max_width) max_width = used;
    ts_line_close(utf8 + strlen(utf8), used);

    if (out) {
        out->lines = lines;
        out->height = (float)lines * line_advance;
        out->last_end_x = pen_x;
        out->max_width = max_width;
        out->line_advance = line_advance;
    }
    return true;
}

bool text_shaper_wrap_measure(const TextShaper *s, const char *utf8,
                              float x, float cont_x,
                              float first_width, float cont_width,
                              float scale, float line_advance,
                              int cont2_from_line, float cont2_x,
                              float cont2_width,
                              TsWrapResult *out)
{
    return ts_wrap_walk(s, utf8, x, 0.0f, cont_x,
                        first_width, cont_width, scale, line_advance,
                        cont2_from_line, cont2_x, cont2_width,
                        false, 0, 0, 0, 0, NULL, out)
           ? (out && out->lines > 0) : false;
}

bool text_shaper_wrap_shape(const TextShaper *s, const char *utf8,
                            float x, float y, float cont_x,
                            float first_width, float cont_width,
                            float scale, float line_advance,
                            int cont2_from_line, float cont2_x,
                            float cont2_width,
                            float r, float g, float b, float a,
                            DisplayList *dl, TsWrapResult *out)
{
    if (!dl) return false;
    return ts_wrap_walk(s, utf8, x, y, cont_x, first_width, cont_width,
                        scale, line_advance,
                        cont2_from_line, cont2_x, cont2_width,
                        true, r, g, b, a, dl, out);
}

int text_shaper_wrap_lines(const TextShaper *s, const char *utf8,
                           float x, float y, float cont_x,
                           float first_width, float cont_width,
                           float scale, float line_advance,
                           int cont2_from_line, float cont2_x,
                           float cont2_width,
                           TsLine *lines, int cap)
{
    if (!s || !utf8) return 0;
    t_lines = lines;
    t_lines_cap = cap;
    t_lines_n = 0;
    t_lines_base = utf8;
    TsWrapResult wr;
    ts_wrap_walk(s, utf8, x, y, cont_x, first_width, cont_width, scale, line_advance,
                 cont2_from_line, cont2_x, cont2_width, false, 0, 0, 0, 0, NULL, &wr);
    int n = t_lines_n;
    t_lines = NULL;
    t_lines_cap = t_lines_n = 0;
    return n;
}

float text_shaper_span_width(const TextShaper *s, const char *utf8, size_t start, size_t end, float scale)
{
    if (!s || !utf8 || end <= start) return 0.0f;
    t_trim_text = utf8;   /* (measured: the pair with what is before it kept, a line's start gives it back) */
    float w = ts_measure_span(s, utf8 + start, utf8 + end) * (scale > 0.0f ? scale : 1.0f);
    t_trim_text = NULL;
    return w;
}

__thread float text_shaper_base_shift;   /* (px: the first available font's baseline under the shaper's) */
/* ---- Shaped spans, kept from one display list to the next ----
 *
 * A page's display list is built again after every change, and most of its
 * text is as it was: the glyphs a span shaped to, relative to its pen, are
 * kept (keyed by the font, the text, the scale, direction and color, and
 * the shaping state the calls before set: the fallback chain, features,
 * spacing) and the next build copies them, moved, rather than shaping
 * again.  Only plain spans: no autospace, upright text, palettes, nor
 * characters past U+07FF (CJK punctuation trims by its neighbours, emoji
 * sequences), nor one starting with a combining mark (it sits on the glyph
 * before).  A glyph atlas eviction since an entry was made drops it; one
 * during a build that copied entries has the build redone without them
 * (text_shaper_span_cache_end).  CYBER_SPAN_CACHE=0 turns it off. */
typedef struct SpanEntry {
    uint64_t key;
    const TextShaper *s;
    char *text;
    uint32_t len;
    float scale, rgba[4];
    bool rtl;
    uint64_t state, ev;
    DisplayListCmd *cmds;
    int n;
    float x0, y0;
    /* (what the call leaves for the next) */
    float last_sp, mb_x, gp_dx;
    int mb_gi;
    uint32_t sp_prev;
} SpanEntry;
enum { SPAN_SLOTS = 1 << 15 };
static __thread SpanEntry *t_span;
static __thread size_t t_span_bytes;
static __thread int t_span_n;
static __thread bool t_span_off;
static __thread int t_span_replays;
static __thread uint64_t t_span_ev0;
static __thread bool t_span_inited;
static __thread int t_span_st[4];   /* (CYBER_SPAN_LOG: copied, shaped and kept, shaped not plain, shaped not kept) */

static uint64_t span_mix(uint64_t h, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

static void span_clear(void)
{
    if (!t_span) return;
    for (int i = 0; i < SPAN_SLOTS; i++) {
        free(t_span[i].text);
        free(t_span[i].cmds);
    }
    memset(t_span, 0, sizeof(SpanEntry) * SPAN_SLOTS);
    t_span_bytes = 0;
    t_span_n = 0;
}

void text_shaper_span_cache_begin(bool off)
{
    if (!t_span_inited) {
        t_span_inited = true;
        const char *e = getenv("CYBER_SPAN_CACHE");
        if (e && e[0] == '0') t_span_off = true;
    }
    t_span_replays = 0;
    t_span_ev0 = g_atlas ? glyph_atlas_evictions(g_atlas) : 0;
    if (off) { span_clear(); t_span_replays = -1; }   /* (-1: this build without it) */
}

bool text_shaper_span_cache_end(void)
{
    if (getenv("CYBER_SPAN_LOG")) fprintf(stderr, "[span] copied %d, kept %d, not plain %d, not kept %d\n", t_span_st[0], t_span_st[1], t_span_st[2], t_span_st[3]);
    memset(t_span_st, 0, sizeof t_span_st);
    bool redo = t_span_replays > 0 && g_atlas && glyph_atlas_evictions(g_atlas) != t_span_ev0;
    if (redo) span_clear();
    t_span_replays = 0;
    return redo;
}

/* The shaping state a span's glyphs depend on, besides its arguments. */
static uint64_t span_state(void)
{
    uint64_t h = 1469598103934665603ull;
    h = span_mix(h, &t_chain_n, sizeof t_chain_n);
    h = span_mix(h, t_chain, sizeof(t_chain[0]) * (size_t)(t_chain_n > 0 && t_chain_n <= 6 ? t_chain_n : 0));
    h = span_mix(h, t_chain_k, sizeof(t_chain_k[0]) * (size_t)(t_chain_n > 0 && t_chain_n <= 6 ? t_chain_n : 0));
    h = span_mix(h, &t_emo, sizeof t_emo);
    h = span_mix(h, &t_ot_key, sizeof t_ot_key);
    h = span_mix(h, &t_ot_n, sizeof t_ot_n);
    h = span_mix(h, &t_no_kern, sizeof t_no_kern);
    h = span_mix(h, &t_letter_sp, sizeof t_letter_sp);
    h = span_mix(h, &t_word_sp, sizeof t_word_sp);
    h = span_mix(h, &t_emit_last_sp, sizeof t_emit_last_sp);
    h = span_mix(h, &text_shaper_base_shift, sizeof text_shaper_base_shift);
    h = span_mix(h, &t_stroke_q, sizeof t_stroke_q);   /* (a stroke's glyphs are not the fill's) */
    return h;
}

static bool span_plain(const char *utf8, size_t start, size_t end)
{
    if (t_autospace || t_upright || t_pal_n || t_pal_kind || t_pal_nf || t_force_gi != -1 || t_trim_text) return false;
    const unsigned char *p = (const unsigned char *)utf8 + start, *e = (const unsigned char *)utf8 + end;
    if (p < e && (*p == 0xCC || *p == 0xCD)) return false;   /* (U+0300..: a mark on the glyph before) */
    for (; p < e; p++) if (*p >= 0xE0) return false;
    return true;
}

static bool shape_span_uncached(const TextShaper *s, const char *utf8, size_t start, size_t end,
                                float x, float y, float scale, bool rtl,
                                float r, float g, float b, float a, DisplayList *dl);

bool text_shaper_shape_span(const TextShaper *s, const char *utf8, size_t start, size_t end,
                            float x, float y, float scale, bool rtl,
                            float r, float g, float b, float a, DisplayList *dl)
{
    if (!s || !utf8 || !dl || end <= start || t_span_off || t_span_replays < 0 || end - start > 4096 || !span_plain(utf8, start, end))
        return t_span_st[2]++, shape_span_uncached(s, utf8, start, end, x, y, scale, rtl, r, g, b, a, dl);
    if (scale <= 0.0f) scale = 1.0f;
    if (!t_span) {
        t_span = (SpanEntry *)calloc(SPAN_SLOTS, sizeof(SpanEntry));
        if (!t_span) return shape_span_uncached(s, utf8, start, end, x, y, scale, rtl, r, g, b, a, dl);
    }
    uint32_t len = (uint32_t)(end - start);
    float rgba[4] = { r, g, b, a };
    uint64_t st = span_state();
    uint64_t key = span_mix(st, &s, sizeof s);
    key = span_mix(key, &scale, sizeof scale);
    key = span_mix(key, &rtl, sizeof rtl);
    key = span_mix(key, rgba, sizeof rgba);
    key = span_mix(key, utf8 + start, len);
    if (!key) key = 1;
    uint64_t ev = g_atlas ? glyph_atlas_evictions(g_atlas) : 0;
    SpanEntry *e = &t_span[key & (SPAN_SLOTS - 1)];
    if (e->key == key && e->s == s && e->len == len && e->scale == scale && e->rtl == rtl && e->state == st &&
        !memcmp(e->rgba, rgba, sizeof rgba) && e->ev == ev && !memcmp(e->text, utf8 + start, len) &&
        (dl->count + e->n <= dl->capacity || display_list_reserve(dl, e->n))) {   /* (no flags to clear: the copies set every field) */
        float dx = x - e->x0, dy = y - e->y0;
        DisplayListCmd *out = dl->cmds + dl->count;
        memcpy(out, e->cmds, sizeof(DisplayListCmd) * (size_t)e->n);
        for (int k = 0; k < e->n; k++) { out[k].x += dx; out[k].y += dy; }
        dl->count += e->n;
        t_as_prev = t_as_seed;
        t_as_seed = 0;
        t_emit_last_sp = e->last_sp;
        t_mb_gi = e->mb_gi;
        t_mb_x = e->mb_x + dx;
        t_gp_dx = e->gp_dx;
        t_sp_prev = e->sp_prev;
        t_vs = 0;
        t_zwj = false;
        t_span_replays++;
        t_span_st[0]++;
        return true;
    }
    int c0 = dl->count, m0 = dl->mask_count;
    bool ok = shape_span_uncached(s, utf8, start, end, x, y, scale, rtl, r, g, b, a, dl);
    t_span_st[3]++;
    if (!ok || dl->mask_count != m0 || dl->count < c0) return ok;
    int n = dl->count - c0;
    for (int k = c0; k < dl->count; k++) if (dl->cmds[k].type != DL_GLYPH) return ok;
    if (g_atlas && glyph_atlas_evictions(g_atlas) != ev) return ok;   /* (its own shaping evicted some: not kept) */
    size_t bytes = sizeof(DisplayListCmd) * (size_t)n + len;
    if (t_span_bytes + bytes > ((size_t)96 << 20)) span_clear();
    DisplayListCmd *cc = (DisplayListCmd *)malloc(sizeof(DisplayListCmd) * (size_t)(n ? n : 1));
    char *tx = (char *)malloc(len);
    if (!cc || !tx) { free(cc); free(tx); return ok; }
    if (e->key) { t_span_bytes -= sizeof(DisplayListCmd) * (size_t)e->n + e->len; free(e->cmds); free(e->text); }
    memcpy(cc, dl->cmds + c0, sizeof(DisplayListCmd) * (size_t)n);
    memcpy(tx, utf8 + start, len);
    e->key = key; e->s = s; e->text = tx; e->len = len; e->scale = scale; e->rtl = rtl; e->state = st;
    memcpy(e->rgba, rgba, sizeof rgba);
    e->ev = ev; e->cmds = cc; e->n = n; e->x0 = x; e->y0 = y;
    e->last_sp = t_emit_last_sp; e->mb_gi = t_mb_gi; e->mb_x = t_mb_x - x; e->gp_dx = t_gp_dx; e->sp_prev = t_sp_prev;
    t_span_bytes += bytes;
    t_span_st[3]--; t_span_st[1]++;
    return ok;
}

static bool shape_span_uncached(const TextShaper *s, const char *utf8, size_t start, size_t end,
                                float x, float y, float scale, bool rtl,
                                float r, float g, float b, float a, DisplayList *dl)
{
    if (!s || !utf8 || !dl || end <= start) return s && utf8 && dl;
    if (scale <= 0.0f) scale = 1.0f;
    float pen_x = x, gy = y + s->baseline * scale + text_shaper_base_shift;
    int prev_glyph = -1;
    t_as_prev = t_as_seed;
    t_as_seed = 0;
    if (!rtl) {
        t_trim_text = utf8;
        t_trim_from = utf8 + start;
        bool drew = ts_emit_span_glyphs(s, utf8 + start, utf8 + end, &pen_x, gy, scale, &prev_glyph, r, g, b, a, dl);
        t_trim_text = t_trim_from = NULL;
        return drew;
    }
    /* (right to left: the code points last first, each mirrored) */
    size_t cap = end - start;
    uint32_t stackbuf[256], *cps = cap <= 256 ? stackbuf : (uint32_t *)malloc(cap * sizeof(uint32_t));
    if (!cps) return false;
    size_t n = 0;
    for (const char *p = utf8 + start, *e = utf8 + end; p < e;) {
        uint32_t c = utf8_decode(&p);
        if (c == 0) break;
        cps[n++] = c;
    }
    bool ok = true;
    /* (letter-spacing: cluster by cluster, a base then its marks, so the spacing goes after the whole cluster and the marks sit on their own base) */
    bool by_cluster = t_letter_sp != 0.0f;
    for (size_t i = n; i-- > 0 && ok;) {
        size_t j = i;
        if (by_cluster) while (j > 0 && ts_is_mark(cps[j])) j--;
        bool fwd = j < i && ts_spacing(cps[j]) != 0.0f;   /* (a base that takes none, as a cursive script's: as drawn without) */
        if (!fwd) j = i;
        for (size_t k = j; k <= i && ok; k++) {
            uint32_t c = cps[k];
            if (c < 0x20 && c != ' ') continue;
            ok = ts_emit_glyph(s, bidi_mirror(c), &pen_x, gy, scale, &prev_glyph, r, g, b, a, dl);
        }
        i = j;
    }
    if (cps != stackbuf) free(cps);
    return ok;
}

bool text_shaper_has_glyph(const TextShaper *s, uint32_t codepoint)
{
    return s && stbtt_FindGlyphIndex(&s->font, (int)codepoint) != 0;
}

bool text_shaper_covers(const TextShaper *s, uint32_t cp)
{
    if (!text_shaper_has_glyph(s, cp)) return false;
    if (!s->ur || s->ur_n <= 0) return true;
    for (int i = 0; i < s->ur_n; i++) if (cp >= s->ur[2 * i] && cp <= s->ur[2 * i + 1]) return true;
    return false;
}

bool text_shaper_is_variable(const TextShaper *s)
{
    return s && stbtt__find_table(s->font.data, (stbtt_uint32)s->font.fontstart, "fvar") != 0;
}
