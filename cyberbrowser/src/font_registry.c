/* Font registry: system font index, @font-face web fonts, generic family
 * mapping, CSS font matching and the per-glyph fallback chain.  See
 * font_registry.h. */

#include "font_registry.h"
#include "dom_fetch.h"

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "font_loader.h"
#include "http_download.h"
#include "text_shaper.h"
#include "url_whatwg.h"

#define FONT_PIXELS 16.0f
#define FAMILY_MAX 64

/* ---- Tables ---- */

typedef struct {
    char family[FAMILY_MAX];      /* lowercase legacy family (name ID 1) */
    char typo[FAMILY_MAX];        /* lowercase typographic family (ID 16), or "" */
    char loc[FAMILY_MAX];         /* (a localized family name, another language's ID 1, or "") */
    char *path;
    int index;                    /* face index inside a collection */
    int weight;
    bool italic;
    int slot;                     /* -1 not loaded, -2 failed */
} SysFace;

enum { WEB_IDLE, WEB_QUEUED, WEB_READY, WEB_FAILED };

typedef struct {
    char family[FAMILY_MAX];
    char *url;
    int wmin, wmax;
    bool italic;
    bool oblique;                 /* italic from an oblique descriptor: of angles amin..amax */
    float amin, amax;
    float smin, smax;             /* font-stretch, percent */
    unsigned char autod;          /* (descriptors auto: 1 weight, 2 stretch, 4 style; a variable face's axes then) */
    char dfvs[64];                /* (its font-variation-settings descriptor, "tag=value;...") */
    char dffs[128];               /* (its font-feature-settings descriptor, as written) */
    uint32_t *ranges;             /* [lo, hi] pairs; NULL = everything */
    int nranges;
    int state;
    int slot;
    /* Variable fonts: the decoded file and the static instances made from it
     * (one per weight asked for). */
    uint8_t *var_sfnt;
    size_t var_len;
    struct { int weight, slot; float wd, sl; char fvs[64]; } inst[16];
    int ninst;
    size_t bytes;                 /* the file's decoded size (the cache's budget) */
    float ov[3];                  /* ascent-, descent-, line-gap-override, of the em; -1 normal */
    bool has_ov;                  /* (any of them given) */
    float sa;                     /* (size-adjust, 1 none) */
    uint32_t used_gen;            /* the face generation a page last asked for it in */
    uint64_t settle_seq;          /* (g_web_settle_seq when it loaded or failed; 0 not yet) */
} WebFace;

/* The slot drawing a variable web face at `weight` (clamped to the face's
 * declared range and the font's wght axis): a static instance made on first
 * use; synthetic bold over the default instance if instancing fails. */
static int add_slot_locked(TextShaper *s);
static int add_web_slot_locked(TextShaper *s);
static struct { bool oblique; float angle, stretch; bool space, italic; const char *fvs; bool noobl; } g_ask = { false, 0.0f, 100.0f, false, false, NULL, false };
static __thread bool t_resolve_noobl;
void font_registry_set_no_oblique(bool on) { t_resolve_noobl = on; }
/* (descriptors auto: a variable face's axes' ranges) */
static void web_auto_ranges(WebFace *w)
{
    float lo, df, hi;
    if (!w->var_sfnt) return;
    if ((w->autod & 1) && font_axis_range(w->var_sfnt, w->var_len, FONT_AXIS_TAG('w', 'g', 'h', 't'), &lo, &df, &hi)) { w->wmin = (int)lo; w->wmax = (int)hi; }
    if ((w->autod & 2) && font_axis_range(w->var_sfnt, w->var_len, FONT_AXIS_TAG('w', 'd', 't', 'h'), &lo, &df, &hi)) { w->smin = lo; w->smax = hi; }
}
static int web_instance_locked(WebFace *w, int weight)
{
    if (weight < w->wmin) weight = w->wmin;
    if (weight > w->wmax) weight = w->wmax;
    float amin = 0, adef = 400, amax = 0;
    bool has_wght = font_axis_range(w->var_sfnt, w->var_len, FONT_AXIS_TAG('w', 'g', 'h', 't'), &amin, &adef, &amax);
    if (has_wght) {
        if (weight < (int)amin) weight = (int)amin;
        if (weight > (int)amax) weight = (int)amax;
    }
    /* (wdth: the asked stretch in the face's range; slnt: the asked oblique angle, negated, in its range) */
    float wd = -1e9f, sl = -1e9f, xmin, xdef, xmax;
    if (font_axis_range(w->var_sfnt, w->var_len, FONT_AXIS_TAG('w', 'd', 't', 'h'), &xmin, &xdef, &xmax)) {
        float v_ = g_ask.stretch < w->smin ? w->smin : g_ask.stretch > w->smax ? w->smax : g_ask.stretch;
        wd = v_ < xmin ? xmin : v_ > xmax ? xmax : v_;
        if (wd == xdef) wd = -1e9f;   /* (the default: left a variable font, for font-variation-settings) */
    }
    if (font_axis_range(w->var_sfnt, w->var_len, FONT_AXIS_TAG('s', 'l', 'n', 't'), &xmin, &xdef, &xmax)) {
        float a = g_ask.oblique ? g_ask.angle : g_ask.italic ? 14.0f : 0.0f;   /* (italic of an oblique face: 14deg, in its range) */
        if (w->oblique) a = a < w->amin ? w->amin : a > w->amax ? w->amax : a;
        else if (w->italic) a = 0.0f;   /* (an italic face: its ital axis, not a slant) */
        else if (!(w->autod & 4)) a = 0.0f;
        float v_ = -a;
        sl = v_ < xmin ? xmin : v_ > xmax ? xmax : v_;
        if (sl == xdef) sl = -1e9f;
    }
    /* (ital: 1 for italic asked of an italic face, or of one whose style is auto) */
    float it = -1e9f;
    if (font_axis_range(w->var_sfnt, w->var_len, FONT_AXIS_TAG('i', 't', 'a', 'l'), &xmin, &xdef, &xmax)) {
        float v_ = (g_ask.italic || (g_ask.oblique && !w->oblique && w->italic)) && ((w->italic && !w->oblique) || (w->autod & 4)) ? 1.0f : 0.0f;
        it = v_ < xmin ? xmin : v_ > xmax ? xmax : v_;
        if (it == xdef) it = -1e9f;
    }
    /* (the face's descriptor settings, then the element's over them) */
    char comb[64];
    /* (optical sizing first, "@opsz=n;": the descriptor's and the property's over it) */
    const char *gf = g_ask.fvs ? g_ask.fvs : "", *rest = gf;
    char autop[24] = "";
    if (gf[0] == '@') { const char *sc = strchr(gf, ';'); if (sc && (size_t)(sc - gf) < sizeof autop) { memcpy(autop, gf + 1, (size_t)(sc - gf)); autop[sc - gf] = 0; rest = sc + 1; } }
    snprintf(comb, sizeof comb, "%s%s%s", autop, w->dfvs, rest);
    const char *fv = comb;
    if (strlen(fv) >= sizeof w->inst[0].fvs - 1) fv = w->dfvs;
    for (int i = 0; i < w->ninst; i++)
        if (w->inst[i].weight == weight && w->inst[i].wd == wd && w->inst[i].sl == sl && !strcmp(w->inst[i].fvs, fv)) return w->inst[i].slot;
    TextShaper *s = NULL;
    uint8_t *out = NULL;
    size_t olen = 0;
    FontAxisValue av[12];
    int na = 0;
    if (has_wght) { av[na].tag = FONT_AXIS_TAG('w', 'g', 'h', 't'); av[na].value = (float)weight; na++; }
    if (wd > -1e8f) { av[na].tag = FONT_AXIS_TAG('w', 'd', 't', 'h'); av[na].value = wd; na++; }
    if (sl > -1e8f) { av[na].tag = FONT_AXIS_TAG('s', 'l', 'n', 't'); av[na].value = sl; na++; }
    if (it > -1e8f) { av[na].tag = FONT_AXIS_TAG('i', 't', 'a', 'l'); av[na].value = it; na++; }
    /* (font-variation-settings over those: an axis the font has) */
    for (const char *p = fv; *p && na < 12; ) {
        const char *eq = strchr(p, '=');
        if (!eq || eq - p != 4) break;
        uint32_t tag = FONT_AXIS_TAG(p[0], p[1], p[2], p[3]);
        float val = (float)strtod(eq + 1, NULL);
        float lo, df, hi;
        if (font_axis_range(w->var_sfnt, w->var_len, tag, &lo, &df, &hi)) {
            int k = 0;
            while (k < na && av[k].tag != tag) k++;
            av[k].tag = tag;
            av[k].value = val < lo ? lo : val > hi ? hi : val;
            if (k == na) na++;
        }
        const char *sc = strchr(eq, ';');
        if (!sc) break;
        p = sc + 1;
    }
    LARGE_INTEGER fi_q0, fi_q1, fi_f; QueryPerformanceCounter(&fi_q0);
    /* (outlines varied as glyphs are drawn, not all of them now: github.com's
     *  Mona Sans is ~30 instances, one per weight and optical size, each
     *  all its glyphs. CYBER_FONT_LAZY=0: all at once, as before) */
    static int lazy_on = -1;
    if (lazy_on < 0) { const char *e = getenv("CYBER_FONT_LAZY"); lazy_on = !(e && e[0] == '0'); }
    FontLazyInst *lz = NULL;
    if (na && lazy_on && font_instance_lazy(w->var_sfnt, w->var_len, av, na, &out, &olen, &lz)) {
        s = text_shaper_create_from_memory(out, olen, 0, FONT_PIXELS);
        if (getenv("CYBER_FONT_LAZY_CHECK")) {
            /* (every glyph filled, against font_instance's file: the same glyf and loca) */
            uint8_t *e = NULL;
            size_t el = 0;
            if (s && font_instance(w->var_sfnt, w->var_len, av, na, &e, &el)) {
                for (int g = 0; g < 65536; g++) font_lazy_fill(lz, out, g);
                fprintf(stderr, "[fonts] lazy check %s fv '%s': %s\n", w->family, fv, font_lazy_check(out, olen, e, el));
                free(e);
            }
        }
        if (s) text_shaper_set_glyph_source(s, font_lazy_fill, lz, font_lazy_free);
        else font_lazy_free(lz);
    } else if (na && font_instance(w->var_sfnt, w->var_len, av, na, &out, &olen))
        s = text_shaper_create_from_memory(out, olen, 0, FONT_PIXELS);
    if (!s) {
        uint8_t *copy = (uint8_t *)malloc(w->var_len);
        if (copy) memcpy(copy, w->var_sfnt, w->var_len);
        s = text_shaper_create_from_memory_ex(copy, w->var_len, 0, FONT_PIXELS,
                                              weight >= 600 && adef < 600 ? 1 : 0);
    }
    if (s && w->ranges) text_shaper_set_ranges(s, w->ranges, w->nranges);
    int slot = s ? add_web_slot_locked(s) : -1;
    if (slot >= 0 && w->ninst < (int)(sizeof(w->inst) / sizeof(w->inst[0]))) {
        w->inst[w->ninst].weight = weight;
        w->inst[w->ninst].wd = wd;
        w->inst[w->ninst].sl = sl;
        snprintf(w->inst[w->ninst].fvs, sizeof w->inst[0].fvs, "%s", fv);
        w->inst[w->ninst].slot = slot;
        w->ninst++;
    }
    if (getenv("CYBER_FONT_LOG"))
        { QueryPerformanceCounter(&fi_q1); QueryPerformanceFrequency(&fi_f);
          fprintf(stderr, "[fonts] instance %s wght %d fv '%s' -> slot %d %.2f ms thread %lu\n", w->family, weight, fv, slot,
                  (double)(fi_q1.QuadPart - fi_q0.QuadPart) * 1000.0 / (double)fi_f.QuadPart, (unsigned long)GetCurrentThreadId()); }
    return slot >= 0 ? slot : w->slot;
}

typedef struct {
    char *key;
    int slot;
} ResolveEntry;

#define RESOLVE_CACHE 2048

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_inited;
static TextShaper *_Atomic g_slots[FONT_SLOTS_MAX];
static int g_nslots;
static int g_override_slot = -1;

/* Slot lifetimes.  The override font and the glyph fallbacks (held by
 * pointer) live as long as the process; a web font's slot lives while the web
 * font cache keeps its file; a system face's while slots are plentiful, then
 * the least recently used go first (font_registry_forget_faces), to be
 * loaded again when asked for.  A slot let go is emptied at once (a stale
 * number finds no font, the default draws) and its shaper destroyed only
 * SLOT_RETIRE_GENS documents later (a pointer taken before then is still
 * good); then the number is free for another face. */
#define SLOT_RETIRE_GENS 2u
enum { SLOT_PINNED, SLOT_WEB, SLOT_SYS };
static uint8_t g_slot_kind[FONT_SLOTS_MAX];
static int g_slot_sys[FONT_SLOTS_MAX];               /* (SLOT_SYS: its g_sys index) */
static uint32_t g_slot_used[FONT_SLOTS_MAX];         /* (SLOT_SYS: the face generation it was last asked for in) */
static int g_free_slots[FONT_SLOTS_MAX], g_nfree;
static struct { TextShaper *s; int slot; uint32_t gen; } g_retired[FONT_SLOTS_MAX];
static int g_nretired;
static int g_slot_cap = FONT_SLOTS_MAX;              /* (CYBER_FONT_SLOTS lowers it: tests of reuse) */
static bool g_slot_full_said;
static uint32_t g_face_generation;

/* The web font cache: files kept across documents (one face each, by URL),
 * the most recently used first, within both limits. */
#define WEB_CACHE_FILES 256
#define WEB_CACHE_BYTES ((size_t)64 << 20)

static SysFace *g_sys;
static int g_nsys, g_capsys;
static WebFace *g_web;
static uint64_t g_web_settle_seq;
static int g_nweb, g_capweb;
static ResolveEntry g_cache[RESOLVE_CACHE];

/* ---- Platform defaults ---- */

typedef struct { const char *generic; const char *const *names; } GenericMap;

#ifdef _WIN32
static const char *const k_sans[] = { "arial", "segoe ui", NULL };
static const char *const k_serif[] = { "times new roman", "cambria", NULL };
static const char *const k_uiserif[] = { "cambria", "georgia", "times new roman", NULL };
static const char *const k_mono[] = { "consolas", "courier new", NULL };
static const char *const k_cursive[] = { "comic sans ms", NULL };
static const char *const k_fantasy[] = { "impact", NULL };
static const char *const k_system[] = { "segoe ui", "arial", NULL };
static const char *const k_emoji[] = { "segoe ui emoji", "segoe ui symbol", NULL };
static const char *const k_math[] = { "cambria math", NULL };
static const char *const k_fallbacks[] = {
    "segoe ui", "arial", "segoe ui symbol", "segoe ui emoji", "microsoft yahei", "yu gothic",
    "malgun gothic", "nirmala ui", "ebrima", "leelawadee ui", "gadugi", "microsoft himalaya",
    "mongolian baiti", "segoe ui historic", "myanmar text", "javanese text", "sylfaen",
    "cambria math", "simsun", "mingliu", NULL };
static const char *const k_font_dirs[] = { NULL };   /* filled at run time */
#elif defined(__APPLE__)
static const char *const k_sans[] = { "helvetica", "helvetica neue", "arial", NULL };
static const char *const k_serif[] = { "times", "times new roman", NULL };
static const char *const k_uiserif[] = { "new york", "times", NULL };
static const char *const k_mono[] = { "menlo", "courier", "courier new", NULL };
static const char *const k_cursive[] = { "apple chancery", NULL };
static const char *const k_fantasy[] = { "papyrus", NULL };
static const char *const k_system[] = { "helvetica neue", "helvetica", NULL };
static const char *const k_emoji[] = { "apple symbols", NULL };
static const char *const k_math[] = { "stix two math", NULL };
static const char *const k_fallbacks[] = {
    "helvetica neue", "apple symbols", "pingfang sc", "hiragino sans", "apple sd gothic neo",
    "arial unicode ms", "kohinoor devanagari", "geeza pro", "thonburi", NULL };
static const char *const k_font_dirs[] = { "/System/Library/Fonts", "/Library/Fonts", "~/Library/Fonts", NULL };
#else
static const char *const k_sans[] = { "dejavu sans", "liberation sans", "noto sans", "freesans", "arial", NULL };
static const char *const k_serif[] = { "dejavu serif", "liberation serif", "noto serif", "freeserif", "times new roman", NULL };
static const char *const k_uiserif[] = { "noto serif", "dejavu serif", "liberation serif", NULL };
static const char *const k_mono[] = { "dejavu sans mono", "liberation mono", "noto sans mono", "freemono", "courier new", NULL };
static const char *const k_cursive[] = { "comic neue", NULL };
static const char *const k_fantasy[] = { NULL };
static const char *const k_system[] = { "cantarell", "ubuntu", "noto sans", "dejavu sans", NULL };
static const char *const k_emoji[] = { "noto emoji", "symbola", NULL };
static const char *const k_math[] = { "dejavu math tex gyre", NULL };
static const char *const k_fallbacks[] = {
    "noto sans", "dejavu sans", "noto sans cjk sc", "noto sans symbols", "noto sans symbols2",
    "symbola", "freesans", "unifont", NULL };
static const char *const k_font_dirs[] = { "/usr/share/fonts", "/usr/local/share/fonts", "~/.fonts",
                                           "~/.local/share/fonts", NULL };
#endif

static const GenericMap k_generics[] = {
    { "sans-serif", k_sans }, { "serif", k_serif }, { "monospace", k_mono },
    { "cursive", k_cursive }, { "fantasy", k_fantasy }, { "system-ui", k_system },
    { "ui-sans-serif", k_system }, { "-apple-system", k_system }, { "blinkmacsystemfont", k_system },
    { "ui-serif", k_uiserif }, { "ui-monospace", k_mono }, { "ui-rounded", k_system },
    { "emoji", k_emoji }, { "math", k_math },
};

/* Families sites name that the OS ships under another name. */
static const struct { const char *name, *as; } k_aliases[] = {
    { "helvetica", "sans-serif" }, { "helvetica neue", "sans-serif" }, { "arial", "arial" },
    { "courier", "monospace" }, { "times", "serif" }, { "menlo", "monospace" },
    { "monaco", "monospace" }, { "sf mono", "monospace" }, { "segoe ui", "segoe ui" },
};

#define FALLBACK_COUNT ((int)(sizeof(k_fallbacks) / sizeof(k_fallbacks[0])) - 1)
static TextShaper *_Atomic g_fallback[64];
static _Atomic int g_fallback_tried[64];

/* ---- Small helpers ---- */

static void lower_copy(char *dst, size_t cap, const char *src, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < cap; i++) dst[k++] = (char)tolower((unsigned char)src[i]);
    dst[k] = '\0';
}

static int add_slot_kind_locked(TextShaper *s, int kind)
{
    if (!s) return -1;
    int slot = g_nfree ? g_free_slots[--g_nfree] : g_nslots < g_slot_cap ? g_nslots++ : -1;
    if (slot < 0) {
        /* (every slot holds a face some document may use: this one is not drawn) */
        if (!g_slot_full_said) fprintf(stderr, "[fonts] all %d font slots in use; a face is dropped\n", g_slot_cap);
        g_slot_full_said = true;
        text_shaper_destroy(s);
        return -1;
    }
    g_slot_kind[slot] = (uint8_t)kind;
    g_slot_used[slot] = g_face_generation;
    atomic_store(&g_slots[slot], s);
    return slot;
}

static int add_slot_locked(TextShaper *s) { return add_slot_kind_locked(s, SLOT_PINNED); }
static int add_web_slot_locked(TextShaper *s) { return add_slot_kind_locked(s, SLOT_WEB); }

static unsigned g_chain_gen;     /* (bumped as the registry changes: font_registry_resolve_chain's memo) */
static void cache_clear_locked(void)
{
    for (int i = 0; i < RESOLVE_CACHE; i++) { free(g_cache[i].key); g_cache[i].key = NULL; }
    g_chain_gen++;
}

static uint32_t str_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h;
}

/* ---- System font index ---- */

static bool read_at(FILE *f, long off, void *buf, size_t n)
{
    return fseek(f, off, SEEK_SET) == 0 && fread(buf, 1, n, f) == n;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Name `id` from a name table (UTF-16BE Windows names preferred, US English
 * first), lowercased ASCII/UTF-8 into out. */
static __thread bool t_name_loc;   /* (name_lookup: a Windows name in a language other than US English only) */
static bool name_lookup(const uint8_t *name, size_t len, int id, char *out, size_t cap)
{
    if (len < 6) return false;
    int count = be16(name + 2), str_off = be16(name + 4);
    int best = -1, best_score = -1;
    for (int i = 0; i < count && 6 + (size_t)(i + 1) * 12 <= len; i++) {
        const uint8_t *r = name + 6 + i * 12;
        int plat = be16(r), enc = be16(r + 2), lang = be16(r + 4), nid = be16(r + 6);
        if (nid != id) continue;
        if (t_name_loc && !(plat == 3 && (enc == 1 || enc == 10) && lang != 0x409)) continue;
        int score = -1;
        if (plat == 3 && (enc == 1 || enc == 10)) score = lang == 0x409 ? 3 : 2;
        else if (plat == 0) score = 1;
        else if (plat == 1 && enc == 0) score = lang == 0 ? 1 : 0;
        if (score > best_score) { best_score = score; best = i; }
    }
    if (best < 0) return false;
    const uint8_t *r = name + 6 + best * 12;
    int plat = be16(r), slen = be16(r + 8), soff = be16(r + 10);
    if ((size_t)str_off + soff + slen > len) return false;
    const uint8_t *s = name + str_off + soff;
    size_t k = 0;
    if (plat == 1) {
        for (int i = 0; i < slen && k + 1 < cap; i++) out[k++] = (char)tolower(s[i] < 0x80 ? s[i] : '?');
    } else {
        for (int i = 0; i + 1 < slen && k + 4 < cap; i += 2) {
            uint32_t c = be16(s + i);
            if (c < 0x80) out[k++] = (char)tolower((int)c);
            else if (c < 0x800) { out[k++] = (char)(0xC0 | (c >> 6)); out[k++] = (char)(0x80 | (c & 0x3F)); }
            else {
                out[k++] = (char)(0xE0 | (c >> 12));
                out[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
                out[k++] = (char)(0x80 | (c & 0x3F));
            }
        }
    }
    out[k] = '\0';
    return k > 0;
}

static void index_face(FILE *f, const char *path, long base, int index)
{
    uint8_t hdr[12];
    if (!read_at(f, base, hdr, 12)) return;
    int ntables = be16(hdr + 4);
    if (ntables <= 0 || ntables > 200) return;
    uint8_t dir[200 * 16];
    if (!read_at(f, base + 12, dir, (size_t)ntables * 16)) return;
    long name_off = 0, os2_off = 0, head_off = 0;
    uint32_t name_len = 0, os2_len = 0;
    for (int i = 0; i < ntables; i++) {
        uint32_t tag = be32(dir + i * 16), off = be32(dir + i * 16 + 8), len = be32(dir + i * 16 + 12);
        if (tag == 0x6E616D65u) { name_off = (long)off; name_len = len; }        /* name */
        else if (tag == 0x4F532F32u) { os2_off = (long)off; os2_len = len; }   /* OS/2 */
        else if (tag == 0x68656164u) head_off = (long)off;                     /* head */
    }
    if (!name_off || name_len < 6 || name_len > (1u << 20)) return;
    uint8_t *name = (uint8_t *)malloc(name_len);
    if (!name) return;
    SysFace face;
    memset(&face, 0, sizeof(face));
    bool ok = read_at(f, name_off, name, name_len) &&
              name_lookup(name, name_len, 1, face.family, sizeof(face.family));
    if (ok) name_lookup(name, name_len, 16, face.typo, sizeof(face.typo));
    if (ok) {
        t_name_loc = true;
        if (!name_lookup(name, name_len, 1, face.loc, sizeof(face.loc)) || !strcmp(face.loc, face.family)) face.loc[0] = 0;
        t_name_loc = false;
    }
    free(name);
    if (!ok) return;
    face.weight = 400;
    uint8_t os2[64];
    if (os2_off && os2_len >= 64 && read_at(f, os2_off, os2, 64)) {
        face.weight = be16(os2 + 4);
        face.italic = (be16(os2 + 62) & 0x0201) != 0;
    } else if (head_off) {
        uint8_t head[46];
        if (read_at(f, head_off, head, 46)) face.italic = (be16(head + 44) & 2) != 0;
    }
    if (face.weight < 1 || face.weight > 1000) face.weight = 400;
    face.path = strdup(path);
    face.index = index;
    face.slot = -1;
    if (g_nsys == g_capsys) {
        int nc = g_capsys ? g_capsys * 2 : 256;
        SysFace *ns = (SysFace *)realloc(g_sys, (size_t)nc * sizeof(*ns));
        if (!ns) { free(face.path); return; }
        g_sys = ns;
        g_capsys = nc;
    }
    g_sys[g_nsys++] = face;
}

static void index_file(const char *path)
{
    size_t n = strlen(path);
    if (n < 5) return;
    const char *ext = path + n - 4;
    if (strcasecmp(ext, ".ttf") != 0 && strcasecmp(ext, ".otf") != 0 && strcasecmp(ext, ".ttc") != 0)
        return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t hdr[12];
    if (read_at(f, 0, hdr, 12)) {
        if (be32(hdr) == 0x74746366u) {                              /* ttcf */
            uint32_t nfonts = be32(hdr + 8);
            if (nfonts > 0 && nfonts < 64) {
                uint8_t offs[64 * 4];
                if (read_at(f, 12, offs, nfonts * 4))
                    for (uint32_t i = 0; i < nfonts; i++) index_face(f, path, (long)be32(offs + i * 4), (int)i);
            }
        } else {
            index_face(f, path, 0, 0);
        }
    }
    fclose(f);
}

static void index_dir(const char *dir, int depth)
{
    if (depth > 4) return;
#ifdef _WIN32
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == '.') continue;
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) index_dir(path, depth + 1);
        else index_file(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) index_dir(path, depth + 1);
        else index_file(path);
    }
    closedir(d);
#endif
}

void font_registry_init(void)
{
    pthread_mutex_lock(&g_mu);
    if (g_inited) { pthread_mutex_unlock(&g_mu); return; }
    g_inited = true;
    {
        const char *cap = getenv("CYBER_FONT_SLOTS");
        int c = cap ? atoi(cap) : 0;
        if (c >= 8 && c < FONT_SLOTS_MAX) g_slot_cap = c;
    }
#ifdef _WIN32
    char win[MAX_PATH];
    UINT n = GetWindowsDirectoryA(win, sizeof(win));
    if (n > 0 && n < sizeof(win)) {
        char dir[MAX_PATH];
        snprintf(dir, sizeof(dir), "%s\\Fonts", win);
        index_dir(dir, 0);
    }
    const char *local = getenv("LOCALAPPDATA");
    if (local) {
        char dir[MAX_PATH];
        snprintf(dir, sizeof(dir), "%s\\Microsoft\\Windows\\Fonts", local);
        index_dir(dir, 0);
    }
    (void)k_font_dirs;
    /* (more fonts as if installed: CYBER_FONT_DIRS, folders or files split by ';', as a test runner installs its fonts) */
    const char *extra = getenv("CYBER_FONT_DIRS");
    while (extra && *extra) {
        const char *e = strchr(extra, ';');
        size_t l = e ? (size_t)(e - extra) : strlen(extra);
        char dir[MAX_PATH];
        if (l > 0 && l < sizeof(dir)) {
            memcpy(dir, extra, l);
            dir[l] = 0;
            DWORD at = GetFileAttributesA(dir);
            if (at != INVALID_FILE_ATTRIBUTES) { if (at & FILE_ATTRIBUTE_DIRECTORY) index_dir(dir, 0); else index_file(dir); }
        }
        extra = e ? e + 1 : NULL;
    }
#else
    const char *home = getenv("HOME");
    for (int i = 0; k_font_dirs[i]; i++) {
        char dir[1024];
        if (k_font_dirs[i][0] == '~') {
            if (!home) continue;
            snprintf(dir, sizeof(dir), "%s%s", home, k_font_dirs[i] + 1);
        } else {
            snprintf(dir, sizeof(dir), "%s", k_font_dirs[i]);
        }
        index_dir(dir, 0);
    }
#endif
    pthread_mutex_unlock(&g_mu);
}

/* ---- Matching ---- */

/* CSS Fonts ÃÂ§5.2 weight distance: lower is better. */
static int weight_distance(int want, int wmin, int wmax)
{
    if (want >= wmin && want <= wmax) return 0;
    int w = want < wmin ? wmin : wmax;
    if (want < 400) return w < want ? want - w : 1000 + w - want;
    if (want > 500) return w > want ? w - want : 1000 + want - w;
    if (w > want && w <= 500) return w - want;
    if (w < want) return 500 + want - w;
    return 1000 + w - want;
}

static TextShaper *load_sys_locked(SysFace *f)
{
    if (f->slot >= 0) { g_slot_used[f->slot] = g_face_generation; return atomic_load(&g_slots[f->slot]); }
    if (f->slot == -2) return NULL;
    TextShaper *s = NULL;
#ifdef _WIN32
    /* Mapped, not read: a system font's pages are the file's (shared, and
       dropped under memory pressure), not the process's private memory. */
    HANDLE fh = CreateFileA(f->path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        HANDLE map = GetFileSizeEx(fh, &sz) && sz.QuadPart > 0
            ? CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
        if (map) {
            uint8_t *view = (uint8_t *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
            if (view)
                s = text_shaper_create_from_mapped(view, (size_t)sz.QuadPart, f->index, FONT_PIXELS);
            CloseHandle(map);   /* the view keeps the mapping */
        }
        CloseHandle(fh);
    }
#else
    FILE *fp = fopen(f->path, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        rewind(fp);
        uint8_t *data = sz > 0 ? (uint8_t *)malloc((size_t)sz) : NULL;
        if (data && fread(data, 1, (size_t)sz, fp) == (size_t)sz)
            s = text_shaper_create_from_memory(data, (size_t)sz, f->index, FONT_PIXELS);
        else
            free(data);
        fclose(fp);
    }
#endif
    /* (no slot free is not the face failing: asked again, it loads once one is) */
    f->slot = s ? add_slot_kind_locked(s, SLOT_SYS) : -2;
    if (f->slot >= 0) g_slot_sys[f->slot] = (int)(f - g_sys);
    return f->slot >= 0 ? atomic_load(&g_slots[f->slot]) : NULL;
}

/* Best system face of `family` for weight/style; its slot or -1. */
static int match_system_locked(const char *family, int weight, bool italic)
{
    int best = -1, best_score = 1 << 30;
    for (int i = 0; i < g_nsys; i++) {
        SysFace *f = &g_sys[i];
        if (f->slot == -2) continue;
        if (strcmp(f->family, family) != 0 && strcmp(f->typo, family) != 0 && (!f->loc[0] || strcmp(f->loc, family) != 0)) continue;
        int score = weight_distance(weight, f->weight, f->weight) + (f->italic != italic ? 10000 : 0);
        /* A face whose legacy family is exactly the name (Arial vs "Arial Black"). */
        if (strcmp(f->family, family) != 0) score += 1;
        if (score < best_score) { best_score = score; best = i; }
    }
    if (best < 0) return -1;
    return load_sys_locked(&g_sys[best]) ? g_sys[best].slot : -1;
}

static bool range_has(const WebFace *w, uint32_t cp)
{
    if (!w->ranges) return true;
    for (int i = 0; i < w->nranges; i++)
        if (cp >= w->ranges[2 * i] && cp <= w->ranges[2 * i + 1]) return true;
    return false;
}

/* What resolving asks for besides weight and italic (under g_mu): g_ask, above. */

/* Stretch: within the range, else narrower first up to 100%, wider first above. */
static double stretch_score(float want, float lo, float hi)
{
    if (want >= lo && want <= hi) return 0;
    bool wider = lo > want;
    double d = wider ? lo - want : want - hi;
    return ((want <= 100.0f) == wider ? 2000.0 : 0.0) + d;
}

/* An angle's order among a face's angles: towards what a slant of that sign and
 * size would rather be, then away, then the other sign. */
static double angle_score(float want, float lo, float hi)
{
    if (want >= lo && want <= hi) return 0;
    bool above = lo > want;
    double d = above ? lo - want : want - hi;
    if (want >= 0) {
        /* (0deg, upright, comes after every slant of this sign) */
        if (!above && hi <= 0) return 4000.0 + (double)-hi;
        bool first = want >= 20.0f ? above : !above;
        return (first ? 0.0 : 2000.0) + d;
    }
    if (above && lo >= 0) return 4000.0 + (double)lo;
    bool first = want <= -20.0f ? !above : above;
    return (first ? 0.0 : 2000.0) + d;
}

static double style_score(const WebFace *w, bool italic)
{
    bool face_italic = w->italic && !w->oblique, face_normal = !w->italic;
    float lo = w->oblique ? w->amin : 0.0f, hi = w->oblique ? w->amax : 0.0f;
    if (g_ask.oblique) return face_italic ? 8000.0 : angle_score(g_ask.angle, lo, hi);
    if (italic && g_ask.noobl && w->oblique) return 1e6;   /* (no oblique stand-in) */
    if (italic) return face_italic ? 0.0 : 1000.0 + angle_score(20.0f, lo, hi);
    if (face_normal) return 0.0;
    return face_italic ? 8000.0 : 1000.0 + angle_score(0.0f, lo, hi);
}

/* Best web face of `family`; -1 when there is none, -2 when the best one is
 * still loading (it has been queued). */
static int match_web_locked(const char *family, int weight, bool italic)
{
    int best = -1;
    double best_score = 1e30;
    for (int i = 0; i < g_nweb; i++) {
        WebFace *w = &g_web[i];
        if (w->state == WEB_FAILED || strcmp(w->family, family) != 0) continue;
        if (g_ask.space && !range_has(w, ' ')) continue;   /* (the first available font has the space) */
        /* Text is mostly Latin: of faces split by unicode-range, the one
         * covering basic Latin wins; other subsets come from fallback. */
        double score = (range_has(w, 'a') ? 0.0 : 1e15) + stretch_score(g_ask.stretch, w->smin, w->smax) * 1e10 +
                       style_score(w, italic) * 1e5 + weight_distance(weight, w->wmin, w->wmax);
        /* (a tie: the later rule's, CSS Fonts 4 "the last one wins"; of one file, the face that has it already) */
        if (score < best_score || (score == best_score && best >= 0 && strcmp(w->url, g_web[best].url) != 0)) { best_score = score; best = i; }
    }
    if (best < 0) return -1;
    WebFace *w = &g_web[best];
    if (w->state == WEB_READY) {
        w->used_gen = g_face_generation;
        return w->var_sfnt ? web_instance_locked(w, weight) : w->slot;
    }
    if (w->state == WEB_IDLE) {
        w->state = WEB_QUEUED;
        if (getenv("CYBER_FONT_LOG")) fprintf(stderr, "[fonts] queued %s %d-%d at %lu\n", w->family, w->wmin, w->wmax, (unsigned long)GetTickCount());
    }
    return -2;
}

/* (@font-face families whose src is local() first: the font they stand for) */
static struct { char family[FAMILY_MAX], local[FAMILY_MAX]; } g_local[64];
static int g_nlocal;
static bool g_name_quoted;   /* (the name being resolved was quoted: no generic) */
static int resolve_name_locked(const char *name, int weight, bool italic, bool *pending)
{
    for (int i = 0; i < g_nlocal; i++)
        if (!strcmp(g_local[i].family, name) && strcmp(g_local[i].local, name)) {
            g_name_quoted = false;
            int r = resolve_name_locked(g_local[i].local, weight, italic, pending);
            if (r >= 0 || *pending) return r;
            break;
        }
    int s = match_web_locked(name, weight, italic);
    if (s >= 0) return s;
    if (s == -2) { *pending = true; return -1; }
    /* (quoted: not one of CSS 2's generics; the newer ones still match) */
    bool css2 = !strcmp(name, "serif") || !strcmp(name, "sans-serif") || !strcmp(name, "monospace") || !strcmp(name, "cursive") || !strcmp(name, "fantasy");
    for (size_t g = 0; !(g_name_quoted && css2) && g < sizeof(k_generics) / sizeof(k_generics[0]); g++) {
        if (strcmp(name, k_generics[g].generic) != 0) continue;
        for (int i = 0; k_generics[g].names[i]; i++) {
            s = match_system_locked(k_generics[g].names[i], weight, italic);
            if (s >= 0) return s;
        }
        return -1;
    }
    s = match_system_locked(name, weight, italic);
    if (s >= 0) return s;
    for (size_t a = 0; a < sizeof(k_aliases) / sizeof(k_aliases[0]); a++)
        if (strcmp(name, k_aliases[a].name) == 0 && strcmp(name, k_aliases[a].as) != 0)
            { g_name_quoted = false; return resolve_name_locked(k_aliases[a].as, weight, italic, pending); }   /* (what it stands for: a generic too) */
    return -1;
}

int font_registry_resolve_chain(const char *family_list, int weight, bool italic, int *out, int max)
{
    font_registry_init();
    if (weight <= 0) weight = 400;
    int n = 0;
    bool pending = false;
    pthread_mutex_lock(&g_mu);
    /* (the same list, weight and slant: the same faces until the registry changes; laying out text asks for each run) */
    enum { CM_N = 1024, CM_MAX = 16 };
    static struct { char *key; int weight, max; bool italic; unsigned gen; char ask[sizeof g_ask]; int n; int s[CM_MAX]; } cm[CM_N];
    const char *fl = family_list ? family_list : "";
    uint32_t ch = (str_hash(fl) ^ (uint32_t)weight * 2654435761u ^ (italic ? 0x9e3779b9u : 0)) & (CM_N - 1);
    if (max <= CM_MAX && cm[ch].key && cm[ch].gen == g_chain_gen && cm[ch].weight == weight && cm[ch].max == max && cm[ch].italic == italic && !memcmp(cm[ch].ask, &g_ask, sizeof g_ask) && !strcmp(cm[ch].key, fl)) {
        n = cm[ch].n < max ? cm[ch].n : max;
        memcpy(out, cm[ch].s, (size_t)n * sizeof(int));
        pthread_mutex_unlock(&g_mu);
        return n;
    }
    for (const char *p = family_list ? family_list : ""; *p && n < max;) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *st = p, *en;
        bool quoted = *p == '"' || *p == '\'';
        if (quoted) {
            char q = *p++;
            st = p;
            while (*p && *p != q) { if (*p == '\\' && p[1]) p++; p++; }
            en = p;
            if (*p) p++;
        } else {
            while (*p && *p != ',') p++;
            en = p;
            while (en > st && isspace((unsigned char)en[-1])) en--;
        }
        char name[FAMILY_MAX];
        lower_copy(name, sizeof(name), st, (size_t)(en - st));
        g_name_quoted = quoted;
        int s = name[0] ? resolve_name_locked(name, weight, italic, &pending) : -1;
        g_name_quoted = false;
        bool dup = false;
        for (int k = 0; k < n; k++) dup |= out[k] == s;
        if (s >= 0 && !dup) out[n++] = s;
        while (*p && *p != ',') p++;
    }
    /* (not while a web face it may want is still coming: its answer changes then) */
    if (!pending && max <= CM_MAX && n <= CM_MAX) {
        free(cm[ch].key);
        cm[ch].key = strdup(fl);
        cm[ch].weight = weight;
        cm[ch].max = max;
        memcpy(cm[ch].ask, &g_ask, sizeof g_ask);
        cm[ch].italic = italic;
        cm[ch].gen = g_chain_gen;
        cm[ch].n = n;
        memcpy(cm[ch].s, out, (size_t)n * sizeof(int));
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

int font_registry_resolve(const char *family_list, int weight, bool italic)
{
    return font_registry_resolve_style(family_list, weight, italic, false, 0.0f, 100.0f);
}

bool font_registry_family_has_axis(const char *family_list, uint32_t tag)
{
    if (!family_list) return false;
    const char *p = family_list;
    while (*p == ' ' || *p == '"' || *p == '\'' || *p == '\x02') p++;
    const char *e = p;
    while (*e && *e != ',' && *e != '"' && *e != '\'') e++;
    while (e > p && e[-1] == ' ') e--;
    char fam[FAMILY_MAX];
    lower_copy(fam, sizeof fam, p, (size_t)(e - p));
    bool r = false;
    float lo, df, hi;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nweb && !r; i++)
        if (g_web[i].state == WEB_READY && g_web[i].var_sfnt && !strcmp(g_web[i].family, fam) &&
            font_axis_range(g_web[i].var_sfnt, g_web[i].var_len, tag, &lo, &df, &hi)) r = true;
    pthread_mutex_unlock(&g_mu);
    return r;
}
/* (web faces with a font-feature-settings descriptor: none, and every
 * element's style asks without the lock the style threads queued on) */
static _Atomic int g_web_dffs_n;
/* (the font-feature-settings descriptor of the first family's web face that has one, into buf; false none) */
bool font_registry_family_ffs(const char *family_list, char *buf, size_t cap)
{
    if (!family_list || !cap || !atomic_load_explicit(&g_web_dffs_n, memory_order_acquire)) return false;
    const char *p = family_list;
    while (*p == ' ' || *p == '"' || *p == '\'' || *p == '\x02') p++;
    const char *e = p;
    while (*e && *e != ',' && *e != '"' && *e != '\'') e++;
    while (e > p && e[-1] == ' ') e--;
    char fam[FAMILY_MAX];
    lower_copy(fam, sizeof fam, p, (size_t)(e - p));
    bool r = false;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nweb && !r; i++)
        if (g_web[i].dffs[0] && !strcmp(g_web[i].family, fam)) { snprintf(buf, cap, "%s", g_web[i].dffs); r = true; }
    pthread_mutex_unlock(&g_mu);
    return r;
}
static __thread const char *t_resolve_fvs;
int font_registry_resolve_style_var(const char *family_list, int weight, bool italic, bool oblique, float angle,
                                    float stretch, const char *fvs)
{
    t_resolve_fvs = fvs && fvs[0] ? fvs : NULL;
    int r = font_registry_resolve_style(family_list, weight, italic, oblique, angle, stretch);
    t_resolve_fvs = NULL;
    return r;
}
/* (s at d from at, NUL-terminated, cut to fit cap: what snprintf "%s" did, a
 * byte at a time in mingw's, the most of a cached style resolve) */
static size_t key_put(char *d, size_t at, size_t cap, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (at >= cap) return at;
    if (n > cap - 1 - at) n = cap - 1 - at;
    memcpy(d + at, s, n);
    d[at + n] = 0;
    return at + n;
}

static size_t key_int(char *d, size_t at, size_t cap, int v)
{
    char r[16];
    snprintf(r, sizeof r, "%d", v);
    return key_put(d, at, cap, r);
}

int font_registry_resolve_style(const char *family_list, int weight, bool italic, bool oblique, float angle,
                                float stretch);
/* (the first available font: as resolve_style, but a face must cover U+0020) */
int font_registry_resolve_first(const char *family_list, int weight, bool italic, bool oblique, float angle, float stretch)
{
    /* (a leading marker no family list has: its own cache key, and the ask) */
    char key[620];
    size_t at = key_put(key, 0, sizeof key, "\x02,");
    key_put(key, at, at + 600 < sizeof key ? at + 600 : sizeof key, family_list ? family_list : "");
    return font_registry_resolve_style(key, weight, italic, oblique, angle, stretch);
}

int font_registry_resolve_style(const char *family_list, int weight, bool italic, bool oblique, float angle,
                                float stretch)
{
    font_registry_init();
    if (weight <= 0) weight = 400;
    if (stretch <= 0.0f) stretch = 100.0f;
    char key[256];
    size_t kl;
    if (oblique || stretch != 100.0f) {
        snprintf(key, sizeof(key), "%d|%d|%d|%.4g|%.4g|%s", weight, italic ? 1 : 0, oblique ? 1 : 0, angle, stretch,
                 family_list ? family_list : "");
        kl = strlen(key);
    } else {
        kl = key_int(key, 0, sizeof key, weight);
        kl = key_put(key, kl, sizeof key, italic ? "|1|" : "|0|");
        kl = key_put(key, kl, sizeof key, family_list ? family_list : "");
    }
    if (t_resolve_fvs) { kl = key_put(key, kl, sizeof key, "|v:"); kl = key_put(key, kl, sizeof key, t_resolve_fvs); }   /* (its variations, apart) */
    if (t_resolve_noobl && italic) kl = key_put(key, kl, sizeof key, "|noobl");
    uint32_t h = str_hash(key) & (RESOLVE_CACHE - 1);
    pthread_mutex_lock(&g_mu);
    if (g_override_slot >= 0) { pthread_mutex_unlock(&g_mu); return g_override_slot; }
    for (int i = 0; i < 8; i++) {
        ResolveEntry *e = &g_cache[(h + i) & (RESOLVE_CACHE - 1)];
        if (!e->key) break;
        if (strcmp(e->key, key) == 0) { int s = e->slot; pthread_mutex_unlock(&g_mu); return s; }
    }
    g_ask.oblique = oblique;
    g_ask.fvs = t_resolve_fvs;
    g_ask.noobl = t_resolve_noobl && italic;
    g_ask.italic = italic && !oblique;
    g_ask.angle = angle;
    g_ask.stretch = stretch;
    g_ask.space = family_list && family_list[0] == '\x02';
    bool pending = false;
    int slot = -1;
    const char *p = family_list ? family_list : "";
    while (*p && slot < 0) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *st = p, *en;
        bool quoted = *p == '"' || *p == '\'';
        if (quoted) {
            char q = *p++;
            st = p;
            while (*p && *p != q) {
                if (*p == '\\' && p[1]) p++;   /* (\" inside: not the end) */
                p++;
            }
            en = p;
            if (*p) p++;
        } else {
            while (*p && *p != ',') p++;
            en = p;
            while (en > st && isspace((unsigned char)en[-1])) en--;
        }
        char name[FAMILY_MAX];
        lower_copy(name, sizeof(name), st, (size_t)(en - st));
        if (!quoted) {
            /* (an unquoted name is identifiers: white space between them is one space) */
            size_t k = 0;
            for (size_t i = 0; name[i]; i++) {
                if (isspace((unsigned char)name[i])) {
                    if (k && name[k - 1] != ' ') name[k++] = ' ';
                } else {
                    name[k++] = name[i];
                }
            }
            name[k] = 0;
        }
        g_name_quoted = quoted;
        if (name[0]) slot = resolve_name_locked(name, weight, italic, &pending);
        g_name_quoted = false;
        while (*p && *p != ',') p++;
    }
    if (slot < 0) slot = resolve_name_locked("serif", weight, italic, &pending);   /* (none of them: the default standard font, a serif one) */
    if (slot < 0) slot = resolve_name_locked("sans-serif", weight, italic, &pending);
    if (slot < 0) {
        /* Last resort: any font at all. */
        for (int i = 0; i < g_nslots && slot < 0; i++) if (atomic_load(&g_slots[i])) slot = i;
        for (int i = 0; i < g_nsys && slot < 0; i++) if (load_sys_locked(&g_sys[i])) slot = g_sys[i].slot;
    }
    if (!pending) {
        for (int i = 0; i < 8; i++) {
            ResolveEntry *e = &g_cache[(h + i) & (RESOLVE_CACHE - 1)];
            if (!e->key) { e->key = strdup(key); e->slot = slot; break; }
        }
    }
    g_ask.space = false;
    pthread_mutex_unlock(&g_mu);
    return slot;
}

int font_registry_default_slot(void)
{
    return font_registry_resolve("sans-serif", 400, false);
}

/* (a web face slanted by its @font-face style, or variable: no synthetic slant for it) */
bool font_registry_shaper_slanted(const struct TextShaper *s)
{
    if (!s) return false;
    bool r = false;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nweb && !r; i++) {
        const WebFace *w = &g_web[i];
        bool mine = w->slot >= 0 && w->slot < FONT_SLOTS_MAX && atomic_load(&g_slots[w->slot]) == s;
        for (int k = 0; k < w->ninst && !mine; k++) mine = w->inst[k].slot >= 0 && w->inst[k].slot < FONT_SLOTS_MAX && atomic_load(&g_slots[w->inst[k].slot]) == s;
        if (mine) r = w->italic || w->var_sfnt != NULL;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

TextShaper *font_registry_slot(int slot)
{
    if (slot < 0 || slot >= FONT_SLOTS_MAX) return NULL;
    return atomic_load(&g_slots[slot]);
}

bool font_registry_set_default_file(const char *path)
{
    TextShaper *s = text_shaper_create(path, FONT_PIXELS);
    if (!s) return false;
    pthread_mutex_lock(&g_mu);
    g_override_slot = add_slot_locked(s);
    pthread_mutex_unlock(&g_mu);
    return g_override_slot >= 0;
}

/* ---- Fallback chain ---- */

int font_registry_fallback_count(void)
{
    return FALLBACK_COUNT < 64 ? FALLBACK_COUNT : 64;
}

TextShaper *font_registry_fallback(int k)
{
    if (k < 0 || k >= font_registry_fallback_count()) return NULL;
    TextShaper *s = atomic_load(&g_fallback[k]);
    if (s || atomic_load(&g_fallback_tried[k])) return s;
    font_registry_init();
    pthread_mutex_lock(&g_mu);
    if (!atomic_load(&g_fallback_tried[k])) {
        int slot = match_system_locked(k_fallbacks[k], 400, false);
        if (slot >= 0) {
            g_slot_kind[slot] = SLOT_PINNED;   /* (held by pointer from here on) */
            atomic_store(&g_fallback[k], atomic_load(&g_slots[slot]));
        }
        atomic_store(&g_fallback_tried[k], 1);
    }
    s = atomic_load(&g_fallback[k]);
    pthread_mutex_unlock(&g_mu);
    return s;
}

/* ---- @font-face ---- */

static const char *skip_ws(const char *p, const char *end)
{
    while (p < end && (isspace((unsigned char)*p) || *p == ',')) p++;
    return p;
}

/* unicode-range: U+0-FF, U+131, U+4??. */
static void parse_unicode_range(WebFace *w, const char *v, const char *end)
{
    const char *p = v;
    while (p < end) {
        p = skip_ws(p, end);
        if (p + 2 > end || (p[0] != 'U' && p[0] != 'u') || p[1] != '+') break;
        p += 2;
        uint32_t lo = 0, hi = 0;
        int digits = 0, wild = 0;
        while (p < end && (isxdigit((unsigned char)*p) || *p == '?')) {
            if (*p == '?') { lo = lo * 16; hi = hi * 16 + 15; wild++; }
            else {
                int d = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
                lo = lo * 16 + (uint32_t)d;
                hi = hi * 16 + (uint32_t)d;
            }
            p++;
            digits++;
        }
        if (!digits) break;
        if (!wild && p < end && *p == '-') {
            p++;
            hi = 0;
            while (p < end && isxdigit((unsigned char)*p)) {
                int d = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
                hi = hi * 16 + (uint32_t)d;
                p++;
            }
        }
        uint32_t *nr = (uint32_t *)realloc(w->ranges, (size_t)(w->nranges + 1) * 2 * sizeof(uint32_t));
        if (!nr) break;
        w->ranges = nr;
        w->ranges[2 * w->nranges] = lo;
        w->ranges[2 * w->nranges + 1] = hi;
        w->nranges++;
        while (p < end && *p != ',') p++;
    }
}

static int parse_weight_word(const char *s, const char *end)
{
    while (s < end && isspace((unsigned char)*s)) s++;
    if (end - s >= 4 && strncasecmp(s, "bold", 4) == 0) return 700;
    if (end - s >= 6 && strncasecmp(s, "normal", 6) == 0) return 400;
    int v = atoi(s);
    return v > 0 ? v : 400;
}

/* The first src entry this loader can use: url() with a supported (or no)
 * format(), malloc'd and resolved against base. */
static char *pick_src(const char *v, const char *end, const char *base)
{
    const char *p = v;
    while (p < end) {
        const char *u = NULL;
        for (const char *q = p; q + 4 <= end; q++)
            if (strncasecmp(q, "url(", 4) == 0) { u = q; break; }
        if (!u) return NULL;
        const char *s = u + 4;
        while (s < end && isspace((unsigned char)*s)) s++;
        char quote = (s < end && (*s == '"' || *s == '\'')) ? *s++ : 0;
        const char *e = s;
        while (e < end && (quote ? *e != quote : *e != ')')) e++;
        const char *after = e;
        while (after < end && *after != ')') after++;
        if (after < end) after++;
        const char *comma = after;
        int depth = 0;
        while (comma < end && (depth > 0 || *comma != ',')) {
            if (*comma == '(') depth++;
            else if (*comma == ')') depth--;
            comma++;
        }
        bool usable = true;
        for (const char *q = after; q + 7 <= comma; q++) {
            if (strncasecmp(q, "format(", 7) == 0) {
                usable = false;
                static const char *const ok[] = { "woff2", "woff", "truetype", "opentype", "ttf", "otf" };
                const char *fe = q + 7;
                while (fe < comma && (*fe == '"' || *fe == '\'' || isspace((unsigned char)*fe))) fe++;
                for (size_t k = 0; k < sizeof(ok) / sizeof(ok[0]); k++) {
                    size_t n = strlen(ok[k]);
                    if ((size_t)(comma - fe) >= n && strncasecmp(fe, ok[k], n) == 0 &&
                        !isalnum((unsigned char)fe[n])) usable = true;
                }
                if ((size_t)(comma - fe) >= 9 && strncasecmp(fe, "woff2-var", 9) == 0) usable = false;
                break;
            }
        }
        if (usable && e > s) {
            char *raw = (char *)malloc((size_t)(e - s) + 1);
            if (!raw) return NULL;
            memcpy(raw, s, (size_t)(e - s));
            raw[e - s] = '\0';
            if (strncmp(raw, "data:", 5) == 0 || !base || !base[0]) return raw;
            char *abs = wurl_resolve(base, raw);
            free(raw);
            return abs;
        }
        p = comma < end ? comma + 1 : end;
    }
    return NULL;
}

static void add_face_rule(const char *body, const char *end, const char *base)
{
    WebFace w;
    memset(&w, 0, sizeof(w));
    w.ov[0] = w.ov[1] = w.ov[2] = -1.0f;
    w.sa = 1.0f;
    w.wmin = w.wmax = 400;
    w.smin = w.smax = 100.0f;
    w.autod = 7;
    w.slot = -1;

    char *src = NULL;
    char local_[FAMILY_MAX] = "";
    const char *p = body;
    while (p < end) {
        for (;;) {
            while (p < end && (isspace((unsigned char)*p) || *p == ';')) p++;
            if (end - p < 2 || p[0] != '/' || p[1] != '*') break;
            for (p += 2; p < end && !(p[0] == '*' && p + 1 < end && p[1] == '/'); p++) {}
            p = p + 2 < end ? p + 2 : end;
        }
        const char *ns = p;
        while (p < end && *p != ':' && *p != ';') p++;
        if (p >= end || *p != ':') break;
        const char *ne = p;
        while (ne > ns && isspace((unsigned char)ne[-1])) ne--;
        p++;
        const char *vs = p;
        char quote = 0;
        int depth = 0;
        while (p < end) {
            if (quote) { if (*p == quote) quote = 0; }
            else if (*p == '"' || *p == '\'') quote = *p;
            else if (*p == '(') depth++;
            else if (*p == ')') depth--;
            else if (*p == ';' && depth <= 0) break;
            p++;
        }
        const char *ve = p;
        while (vs < ve && isspace((unsigned char)*vs)) vs++;
        while (ve > vs && isspace((unsigned char)ve[-1])) ve--;
        size_t nl = (size_t)(ne - ns);
        if (nl == 11 && strncasecmp(ns, "font-family", 11) == 0) {
            const char *a = vs, *b = ve;
            if (b > a && (*a == '"' || *a == '\'')) { a++; if (b > a && (b[-1] == '"' || b[-1] == '\'')) b--; }
            lower_copy(w.family, sizeof(w.family), a, (size_t)(b - a));
        } else if (nl == 3 && strncasecmp(ns, "src", 3) == 0) {
            free(src);
            src = pick_src(vs, ve, base);
            /* (local() first: its name) */
            if (ve - vs > 6 && !strncasecmp(vs, "local(", 6)) {
                const char *a = vs + 6, *b = a;
                while (a < ve && (isspace((unsigned char)*a) || *a == '"' || *a == '\'')) a++;
                b = a;
                while (b < ve && *b != ')' && *b != '"' && *b != '\'') b++;
                lower_copy(local_, sizeof local_, a, (size_t)(b - a));
            }
        } else if (nl == 11 && strncasecmp(ns, "font-weight", 11) == 0) {
            if (ve - vs == 4 && !strncasecmp(vs, "auto", 4)) continue;
            w.autod &= (unsigned char)~1;
            w.wmin = parse_weight_word(vs, ve);
            const char *sp = vs;
            while (sp < ve && !isspace((unsigned char)*sp)) sp++;
            w.wmax = sp < ve ? parse_weight_word(sp, ve) : w.wmin;
            if (w.wmax < w.wmin) { int t = w.wmin; w.wmin = w.wmax; w.wmax = t; }
        } else if (nl == 10 && strncasecmp(ns, "font-style", 10) == 0) {
            if (ve - vs == 4 && !strncasecmp(vs, "auto", 4)) continue;
            w.autod &= (unsigned char)~4;
            w.oblique = ve - vs >= 7 && strncasecmp(vs, "oblique", 7) == 0;
            w.italic = w.oblique || (ve - vs >= 6 && strncasecmp(vs, "italic", 6) == 0);
            if (w.oblique) {
                char *e1 = NULL, *e2 = NULL, buf[64];
                size_t bn = (size_t)(ve - vs) < sizeof(buf) ? (size_t)(ve - vs) : sizeof(buf) - 1;
                memcpy(buf, vs, bn);
                buf[bn] = 0;
                double a = strtod(buf + 7, &e1);
                if (e1 == buf + 7) a = 14.0;
                while (*e1 && !isspace((unsigned char)*e1)) e1++;
                double b = strtod(e1, &e2);
                if (e2 == e1) b = a;
                w.amin = (float)(a < b ? a : b);
                w.amax = (float)(a < b ? b : a);
            }
        } else if ((nl == 12 && strncasecmp(ns, "font-stretch", 12) == 0) ||
                   (nl == 10 && strncasecmp(ns, "font-width", 10) == 0)) {
            if (ve - vs == 4 && !strncasecmp(vs, "auto", 4)) continue;
            w.autod &= (unsigned char)~2;
            static const struct { const char *n; float pct; } kw[] = {
                { "ultra-condensed", 50 }, { "extra-condensed", 62.5f }, { "semi-condensed", 87.5f }, { "condensed", 75 },
                { "semi-expanded", 112.5f }, { "extra-expanded", 150 }, { "ultra-expanded", 200 }, { "expanded", 125 } };
            char buf[64], *e1 = NULL, *e2 = NULL;
            size_t bn = (size_t)(ve - vs) < sizeof(buf) ? (size_t)(ve - vs) : sizeof(buf) - 1;
            memcpy(buf, vs, bn);
            buf[bn] = 0;
            double a = strtod(buf, &e1);
            if (e1 == buf) {
                a = 100.0;
                for (size_t k = 0; k < sizeof(kw) / sizeof(kw[0]); k++)
                    if (!strncasecmp(buf, kw[k].n, strlen(kw[k].n))) { a = kw[k].pct; break; }
                w.smin = w.smax = (float)a;
            } else {
                while (*e1 && !isspace((unsigned char)*e1)) e1++;
                double b = strtod(e1, &e2);
                if (e2 == e1) b = a;
                w.smin = (float)(a < b ? a : b);
                w.smax = (float)(a < b ? b : a);
            }
        } else if (nl == 21 && strncasecmp(ns, "font-feature-settings", 21) == 0) {
            size_t l_ = (size_t)(ve - vs) < sizeof w.dffs - 1 ? (size_t)(ve - vs) : sizeof w.dffs - 1;
            memcpy(w.dffs, vs, l_);
            w.dffs[l_] = 0;
        } else if (nl == 23 && strncasecmp(ns, "font-variation-settings", 23) == 0) {
            /* ("tag" number, ...: as the property) */
            size_t o = 0;
            const char *p = vs;
            while (p < ve && o + 16 < sizeof w.dfvs) {
                while (p < ve && (*p == ',' || isspace((unsigned char)*p))) p++;
                if (p >= ve || (*p != '"' && *p != '\'')) break;
                char q = *p++;
                const char *t = p;
                while (p < ve && *p != q) p++;
                if (p - t != 4 || p >= ve) break;
                p++;
                char *e = NULL;
                double v = strtod(p, &e);
                if (e == p) break;
                p = e;
                o += (size_t)snprintf(w.dfvs + o, sizeof w.dfvs - o, "%.4s=%g;", t, v);
            }
        } else if (nl == 13 && strncasecmp(ns, "unicode-range", 13) == 0) {
            parse_unicode_range(&w, vs, ve);
        } else if ((nl == 15 && !strncasecmp(ns, "ascent-override", 15)) || (nl == 16 && !strncasecmp(ns, "descent-override", 16)) ||
                   (nl == 17 && !strncasecmp(ns, "line-gap-override", 17))) {
            /* (a percentage of the em; normal: the font's own) */
            char *e1 = NULL;
            double v = strtod(vs, &e1);
            int k = ns[0] == 'a' || ns[0] == 'A' ? 0 : ns[0] == 'd' || ns[0] == 'D' ? 1 : 2;
            if (e1 != vs && e1 < ve && *e1 == '%' && v >= 0.0) { w.ov[k] = (float)(v / 100.0); w.has_ov = true; }
            else if (ve - vs == 6 && !strncasecmp(vs, "normal", 6)) w.ov[k] = -1.0f;   /* (the font's own again) */
        } else if (nl == 11 && !strncasecmp(ns, "size-adjust", 11)) {
            char *e1 = NULL;
            double v = strtod(vs, &e1);
            (void)v;   /* (not applied: with font-size-adjust the glyphs land ~9px low (size-adjust-02); without it the em-box shift in ifc paint is right) */
        }
    }
    /* (local() first: the family stands for that font, when it is one there is) */
    /* (only the standard font families ui-*: local() names a full font name, which the rest are left to) */
    if (w.family[0] && local_[0] && !strncmp(local_, "ui-", 3) && !w.has_ov) {
        bool pend_ = false, have_ = false;
        pthread_mutex_lock(&g_mu);
        for (int i = 0; i < g_nlocal && !have_; i++) have_ = !strcmp(g_local[i].family, w.family);
        bool is_ = have_ || resolve_name_locked(local_, 400, false, &pend_) >= 0;
        if (is_ && !have_ && g_nlocal < 64) {
            snprintf(g_local[g_nlocal].family, sizeof g_local[0].family, "%s", w.family);
            snprintf(g_local[g_nlocal].local, sizeof g_local[0].local, "%s", local_);
            g_nlocal++;
            cache_clear_locked();
        }
        pthread_mutex_unlock(&g_mu);
        if (is_) { free(src); free(w.ranges); return; }
    }
    if (!w.family[0] || !src) { free(src); free(w.ranges); return; }
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nweb; i++) {
        if (strcmp(g_web[i].url, src) == 0 && strcmp(g_web[i].family, w.family) == 0 &&
            g_web[i].wmin == w.wmin && g_web[i].wmax == w.wmax && g_web[i].italic == w.italic &&
            g_web[i].oblique == w.oblique && g_web[i].amin == w.amin && g_web[i].amax == w.amax &&
            g_web[i].smin == w.smin && g_web[i].smax == w.smax &&
            g_web[i].ov[0] == w.ov[0] && g_web[i].ov[1] == w.ov[1] && g_web[i].ov[2] == w.ov[2] && g_web[i].sa == w.sa &&
            g_web[i].nranges == w.nranges && (!w.nranges || !memcmp(g_web[i].ranges, w.ranges, (size_t)w.nranges * 2 * sizeof(uint32_t)))) {
            pthread_mutex_unlock(&g_mu);
            free(src);
            free(w.ranges);
            return;
        }
    }
    if (g_nweb == g_capweb) {
        int nc = g_capweb ? g_capweb * 2 : 64;
        WebFace *nw = (WebFace *)realloc(g_web, (size_t)nc * sizeof(*nw));
        if (!nw) { pthread_mutex_unlock(&g_mu); free(src); free(w.ranges); return; }
        g_web = nw;
        g_capweb = nc;
    }
    w.url = src;
    if (w.dffs[0]) atomic_fetch_add_explicit(&g_web_dffs_n, 1, memory_order_release);
    g_web[g_nweb++] = w;
    if (getenv("CYBER_FONT_LOG"))
        fprintf(stderr, "[fonts] @font-face %s %d-%d%s %d ranges: %.100s\n", w.family, w.wmin, w.wmax,
                w.italic ? " italic" : "", w.nranges, src);
    cache_clear_locked();   /* a new face can change earlier answers */
    /* A face for Latin text is all but certain to be used: start its
     * download now (faces of one family often share the file), so the
     * layout that first asks for it does not wait on the network. */
    bool latin = w.nranges == 0;
    for (int i = 0; i < w.nranges && !latin; i++) latin = w.ranges[2 * i] <= 0x41 && w.ranges[2 * i + 1] >= 0x41;
    /* (only its regular upright face: a family of many weights and italics,
     * apple.com's SF Pro, listed ~70 files, ~7 MB, all downloaded ahead of
     * the few used, which then waited behind them; the rest when a layout
     * asks for them) */
    bool regular = !w.italic && w.wmin <= 400 && w.wmax >= 400;
    bool prefetch = latin && regular && strncmp(src, "data:", 5) != 0;
    char *url = prefetch ? strdup(src) : NULL;
    pthread_mutex_unlock(&g_mu);
    if (url) { http_mark_cors_url(url); http_note_url_destination(url, "font"); dom_fetch_prefetch_first(url); }
    free(url);
}

/* Sheets scanned already (font_registry_scan_css). */
static uint64_t g_scan_seen[1024];
static int g_scan_nseen;
uint32_t font_registry_face_generation(void) { return g_face_generation; }

/* (a's last use first) */
static int web_used_desc(const void *a, const void *b)
{
    uint32_t x = ((const WebFace *)a)->used_gen, y = ((const WebFace *)b)->used_gen;
    return x < y ? 1 : x > y ? -1 : 0;
}

void font_registry_forget_faces(void)
{
    pthread_mutex_lock(&g_mu);
    g_nlocal = 0;   /* (the page's local() families with its faces) */
    int n = 0;
    for (int i = 0; i < g_nweb; i++) {
        WebFace *w = &g_web[i];
        bool keep = w->state == WEB_READY;
        for (int j = 0; keep && j < n; j++) {
            if (strcmp(g_web[j].url, w->url) != 0) continue;
            /* (the same file: its instances, whichever face asked for them, and its last use) */
            if (w->ninst > g_web[j].ninst) {
                memcpy(g_web[j].inst, w->inst, sizeof(w->inst));
                g_web[j].ninst = w->ninst;
            }
            if (w->used_gen > g_web[j].used_gen) g_web[j].used_gen = w->used_gen;
            if (w->var_sfnt && w->var_sfnt != g_web[j].var_sfnt) {
                /* (a second copy of the file; whoever else holds it holds nothing now) */
                for (int k = i + 1; k < g_nweb; k++) if (g_web[k].var_sfnt == w->var_sfnt) g_web[k].var_sfnt = NULL;
                free(w->var_sfnt);
            }
            w->var_sfnt = NULL;
            keep = false;
        }
        if (w->nranges) keep = false;   /* (its shaper held to a unicode-range: not one for others) */
        free(w->ranges);
        w->ranges = NULL;
        w->nranges = 0;
        if (!keep) {
            free(w->url);
            /* (a shaper of a variable font's file lives on, with it) */
            if (w->state != WEB_READY) free(w->var_sfnt);
            continue;
        }
        /* (no family: no page finds it; its file is there for the next that asks) */
        w->family[0] = 0;
        g_web[n++] = *w;
    }
    /* The cache's limits: the files used last stay. */
    qsort(g_web, (size_t)n, sizeof(*g_web), web_used_desc);
    size_t bytes = 0;
    int kept = 0;
    for (int i = 0; i < n; i++) {
        WebFace *w = &g_web[i];
        size_t b = w->var_sfnt ? w->var_len * (size_t)(1 + w->ninst) : w->bytes;
        if (kept < WEB_CACHE_FILES && (kept == 0 || bytes + b <= WEB_CACHE_BYTES)) {
            bytes += b;
            g_web[kept++] = *w;
            continue;
        }
        free(w->url);
        free(w->var_sfnt);
    }
    g_nweb = kept;
    /* Web slots no kept file draws with are let go; those let go long enough ago are free. */
    static uint8_t live[FONT_SLOTS_MAX];
    memset(live, 0, sizeof live);
    for (int i = 0; i < g_nweb; i++) {
        if (g_web[i].slot >= 0) live[g_web[i].slot] = 1;
        for (int k = 0; k < g_web[i].ninst; k++) if (g_web[i].inst[k].slot >= 0) live[g_web[i].inst[k].slot] = 1;
    }
    g_face_generation++;
    for (int i = 0; i < g_nslots; i++) {
        if (g_slot_kind[i] != SLOT_WEB || live[i]) continue;
        TextShaper *sh = atomic_exchange(&g_slots[i], NULL);
        if (!sh) continue;
        g_retired[g_nretired].s = sh;
        g_retired[g_nretired].slot = i;
        g_retired[g_nretired].gen = g_face_generation;
        g_nretired++;
    }
    /* System faces: past three quarters of the slots in use, the least
     * recently used (none the last document asked for) go, down to half. */
    int in_use = g_nslots - g_nfree;
    if (in_use > g_slot_cap * 3 / 4) {
        static int order[FONT_SLOTS_MAX];
        int no = 0;
        for (int i = 0; i < g_nslots; i++)
            if (g_slot_kind[i] == SLOT_SYS && atomic_load(&g_slots[i]) && g_face_generation - g_slot_used[i] > 1)
                order[no++] = i;
        /* (oldest use first: insertion sort, a few hundred at most) */
        for (int a = 1; a < no; a++) {
            int v = order[a], b = a;
            while (b > 0 && g_slot_used[order[b - 1]] > g_slot_used[v]) { order[b] = order[b - 1]; b--; }
            order[b] = v;
        }
        for (int k = 0; k < no && in_use - g_nretired > g_slot_cap / 2; k++) {
            int i = order[k];
            g_sys[g_slot_sys[i]].slot = -1;
            g_retired[g_nretired].s = atomic_exchange(&g_slots[i], NULL);
            g_retired[g_nretired].slot = i;
            g_retired[g_nretired].gen = g_face_generation;
            g_nretired++;
        }
    }
    int r = 0;
    for (int i = 0; i < g_nretired; i++) {
        if (g_face_generation - g_retired[i].gen < SLOT_RETIRE_GENS) { g_retired[r++] = g_retired[i]; continue; }
        text_shaper_destroy(g_retired[i].s);
        g_slot_kind[g_retired[i].slot] = SLOT_PINNED;
        g_free_slots[g_nfree++] = g_retired[i].slot;
    }
    g_nretired = r;
    if (getenv("CYBER_FONT_LOG"))
        fprintf(stderr, "[fonts] new document: %d cached files (%zu KB), slots %d used, %d free, %d retiring\n", g_nweb,
                bytes >> 10, g_nslots - g_nfree - g_nretired, g_nfree, g_nretired);
    g_scan_nseen = 0;
    cache_clear_locked();
    pthread_mutex_unlock(&g_mu);
}

/* ---- @font-feature-values ---- */
typedef struct { char family[64], kind[24], name[48]; int vals[4], n, rank; } FfvEntry;   /* (rank: its cascade layer's place, unlayered highest) */
static FfvEntry *g_ffv;
static int g_ffv_n, g_ffv_cap;
static pthread_mutex_t g_ffv_mu = PTHREAD_MUTEX_INITIALIZER;
/* ---- @font-palette-values ---- */
typedef struct { char name[64], family[256], over[512]; int kind, index; } PpvEntry;
static PpvEntry *g_ppv;
static int g_ppv_n, g_ppv_cap;
bool font_palette_values_get(const char *families, const char *name, int *kind, int *index, char *overrides, size_t cap)
{
    bool got = false;
    pthread_mutex_lock(&g_ffv_mu);
    for (int i = g_ppv_n - 1; i >= 0 && !got; i--) {
        const PpvEntry *e = &g_ppv[i];
        if (strcmp(e->name, name) || !families || !e->family[0]) continue;
        /* (one of the rule's families among the box's) */
        for (const char *q = e->family; *q && !got;) {
            while (*q == ',' || *q == '"' || *q == '\'' || isspace((unsigned char)*q)) q++;
            const char *qe = q;
            while (*qe && *qe != ',' && *qe != '"' && *qe != '\'') qe++;
            size_t fl = (size_t)(qe - q);
            while (fl > 0 && isspace((unsigned char)q[fl - 1])) fl--;
            for (const char *p = families; fl > 0 && *p && !got; p++)
                if (!strncasecmp(p, q, fl) && (p == families || !(isalnum((unsigned char)p[-1]) || p[-1] == '-')) && !(isalnum((unsigned char)p[fl]) || p[fl] == '-')) got = true;
            q = qe;
            while (*q == '"' || *q == '\'') q++;
        }
        if (!got) continue;
        *kind = e->kind;
        *index = e->index;
        snprintf(overrides, cap, "%s", e->over);
    }
    pthread_mutex_unlock(&g_ffv_mu);
    return got;
}
/* (both scans run over every sheet's text at each layout that collects the
 * sheets, a couple of MB on github.com: from one '@' to the next by memchr,
 * not a byte at a time, ~13 -> ~1 ms) */
/* (css_at_offsets: CYBER_AT_MEMO=0 off) */
#define ATM_N 64
static struct { const char *css; size_t len; uint64_t key; const char *at; uint32_t *offs; int n; } g_atm[ATM_N];
static int g_atm_next;
static pthread_mutex_t g_atm_mu = PTHREAD_MUTEX_INITIALIZER;
int css_at_offsets(const char *css, size_t len, const char *at, uint32_t **offs)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_AT_MEMO"); on = !(e && e[0] == '0'); }
    *offs = NULL;
    size_t al = strlen(at);
    if (!on || !css || len < 4096 || len > 0xffffffffu) return -1;
    uint64_t key = (uint64_t)len * 1099511628211ull;
    size_t step = len > 65536 ? len / 65536 + 1 : 1;
    for (size_t k = 0; k < len; k += step) { key ^= (unsigned char)css[k]; key *= 1099511628211ull; }
    pthread_mutex_lock(&g_atm_mu);
    for (int i = 0; i < ATM_N; i++) {
        if (g_atm[i].css == css && g_atm[i].len == len && g_atm[i].key == key && g_atm[i].at && !strcmp(g_atm[i].at, at)) {
            int n = g_atm[i].n;
            uint32_t *o = n ? (uint32_t *)malloc((size_t)n * sizeof *o) : NULL;
            if (n && !o) { pthread_mutex_unlock(&g_atm_mu); return -1; }
            if (n) memcpy(o, g_atm[i].offs, (size_t)n * sizeof *o);
            pthread_mutex_unlock(&g_atm_mu);
            /* (each still names it) */
            int m = 0;
            for (int k = 0; k < n; k++)
                if (o[k] + 1 + al <= len && css[o[k]] == '@' && !strncasecmp(css + o[k] + 1, at, al)) o[m++] = o[k];
            *offs = o;
            return m;
        }
    }
    pthread_mutex_unlock(&g_atm_mu);
    int n = 0, cap = 0;
    uint32_t *o = NULL;
    const char *end = css + len;
    for (const char *p = css; p < end; p++) {
        p = (const char *)memchr(p, '@', (size_t)(end - p));
        if (!p) break;
        if ((size_t)(end - p) < 1 + al || strncasecmp(p + 1, at, al)) continue;
        if (n == cap) { cap = cap ? cap * 2 : 8; uint32_t *g = (uint32_t *)realloc(o, (size_t)cap * sizeof *o); if (!g) { free(o); return -1; } o = g; }
        o[n++] = (uint32_t)(p - css);
    }
    uint32_t *keep = n ? (uint32_t *)malloc((size_t)n * sizeof *keep) : NULL;
    if (!n || keep) {
        if (n) memcpy(keep, o, (size_t)n * sizeof *keep);
        pthread_mutex_lock(&g_atm_mu);
        int i = g_atm_next++ % ATM_N;
        free(g_atm[i].offs);
        g_atm[i].css = css; g_atm[i].len = len; g_atm[i].key = key; g_atm[i].at = at; g_atm[i].offs = keep; g_atm[i].n = n;
        pthread_mutex_unlock(&g_atm_mu);
    }
    *offs = o;
    return n;
}

static void ppv_scan(const char *css, size_t len)
{
    const char *end = css + len;
    uint32_t *ao_ = NULL;
    int an_ = css_at_offsets(css, len, "font-palette-values", &ao_), ai_ = 0;
    if (an_ == 0) return;
    for (const char *p = css; p < end; p++) {
        p = an_ > 0 ? css_at_next(css, ao_, an_, &ai_, p) : (const char *)memchr(p, '@', (size_t)(end - p));
        if (!p) break;
        if ((size_t)(end - p) < 20 || (p[1] | 0x20) != 'f' || strncasecmp(p, "@font-palette-values", 20)) continue;
        const char *q = p + 20;
        while (q < end && isspace((unsigned char)*q)) q++;
        const char *ne = q;
        while (ne < end && !isspace((unsigned char)*ne) && *ne != '{') ne++;
        const char *ob = ne;
        while (ob < end && *ob != '{') ob++;
        const char *cb = ob;
        while (cb < end && *cb != '}') cb++;
        if (cb >= end) break;
        PpvEntry e;
        memset(&e, 0, sizeof e);
        snprintf(e.name, sizeof e.name, "%.*s", (int)(ne - q), q);
        for (const char *d = ob + 1; d < cb;) {
            while (d < cb && (isspace((unsigned char)*d) || *d == ';')) d++;
            const char *c = d;
            while (c < cb && *c != ':') c++;
            if (c >= cb) break;
            const char *v = c + 1, *ve = v;
            /* (a declaration runs to a ; outside quotes and parentheses) */
            int depth = 0; char quote = 0;
            while (ve < cb && (quote || depth || *ve != ';')) {
                if (quote) { if (*ve == quote) quote = 0; }
                else if (*ve == '"' || *ve == '\'') quote = *ve;
                else if (*ve == '(') depth++;
                else if (*ve == ')') depth--;
                ve++;
            }
            while (v < ve && isspace((unsigned char)*v)) v++;
            const char *vt = ve;
            while (vt > v && isspace((unsigned char)vt[-1])) vt--;
            size_t pl = (size_t)(c - d);
            while (pl > 0 && isspace((unsigned char)d[pl - 1])) pl--;
            if (pl == 11 && !strncasecmp(d, "font-family", 11)) {
                snprintf(e.family, sizeof e.family, "%.*s", (int)(vt - v), v);
            } else if (pl == 12 && !strncasecmp(d, "base-palette", 12)) {
                if (vt - v == 5 && !strncasecmp(v, "light", 5)) e.kind = 1;
                else if (vt - v == 4 && !strncasecmp(v, "dark", 4)) e.kind = 2;
                else if (vt > v && isdigit((unsigned char)*v)) { e.kind = 3; e.index = atoi(v); }
            } else if (pl == 15 && !strncasecmp(d, "override-colors", 15)) {
                snprintf(e.over, sizeof e.over, "%.*s", (int)(vt - v), v);
            }
            d = ve;
        }
        pthread_mutex_lock(&g_ffv_mu);
        if (g_ppv_n == g_ppv_cap) {
            int nc = g_ppv_cap ? g_ppv_cap * 2 : 16;
            PpvEntry *ne2 = (PpvEntry *)realloc(g_ppv, (size_t)nc * sizeof(PpvEntry));
            if (ne2) { g_ppv = ne2; g_ppv_cap = nc; }
        }
        if (g_ppv_n < g_ppv_cap) g_ppv[g_ppv_n++] = e;
        pthread_mutex_unlock(&g_ffv_mu);
        p = cb;
    }
    free(ao_);
}

void font_feature_values_reset(void)
{
    pthread_mutex_lock(&g_ffv_mu);
    g_ppv_n = 0;
    g_ffv_n = 0;
    pthread_mutex_unlock(&g_ffv_mu);
}
int font_feature_values_get(const char *family, const char *kind, const char *name, int *vals, int cap)
{
    int got = 0, best = -1;
    pthread_mutex_lock(&g_ffv_mu);
    for (int i = g_ffv_n - 1; i >= 0; i--) {
        FfvEntry *e = &g_ffv[i];
        if (strcasecmp(e->family, family) || strcasecmp(e->kind, kind) || strcmp(e->name, name)) continue;
        if (best >= 0 && g_ffv[best].rank >= e->rank) continue;   /* (the highest layer's, the last of those) */
        best = i;
    }
    if (best >= 0) {
        FfvEntry *e = &g_ffv[best];
        got = e->n < cap ? e->n : cap;
        for (int k = 0; k < got; k++) vals[k] = e->vals[k];
    }
    pthread_mutex_unlock(&g_ffv_mu);
    return got;
}
/* (the cascade layer around css[pos]: its place in the order the sheet gives its layers, 1 on; 1000000 none) */
static int ffv_layer_rank(const char *css, size_t pos)
{
    char order[32][64];
    int no = 0;
    char stack[32][64];
    int sp = 0;
    for (size_t i = 0; i < pos && css[i];) {
        char c = css[i];
        if (c == '/' && css[i + 1] == '*') { const char *e = strstr(css + i + 2, "*/"); if (!e) break; i = (size_t)(e + 2 - css); continue; }
        if (c == '@' && !strncasecmp(css + i, "@layer", 6) && !isalnum((unsigned char)css[i + 6]) && css[i + 6] != '-') {
            size_t j = i + 6;
            char names[8][64];
            int nn = 0;
            for (;;) {
                while (css[j] && isspace((unsigned char)css[j])) j++;
                size_t a = j;
                while (css[j] && !isspace((unsigned char)css[j]) && css[j] != ',' && css[j] != ';' && css[j] != '{') j++;
                if (j > a && nn < 8) snprintf(names[nn++], 64, "%.*s", (int)(j - a), css + a);
                while (css[j] && isspace((unsigned char)css[j])) j++;
                if (css[j] == ',') { j++; continue; }
                break;
            }
            for (int k = 0; k < nn; k++) {
                char full[64];
                if (sp > 0 && stack[sp - 1][0]) snprintf(full, sizeof full, "%s.%s", stack[sp - 1], names[k]); else snprintf(full, sizeof full, "%s", names[k]);
                bool have = false;
                for (int q = 0; q < no && !have; q++) have = !strcmp(order[q], full);
                if (!have && no < 32) snprintf(order[no++], 64, "%s", full);
            }
            if (css[j] == '{') {
                if (sp < 32) {
                    if (nn > 0 && sp > 0 && stack[sp - 1][0]) snprintf(stack[sp], 64, "%s.%s", stack[sp - 1], names[0]);
                    else snprintf(stack[sp], 64, "%s", nn > 0 ? names[0] : "");
                    sp++;
                }
                i = j + 1;
                continue;
            }
            i = j + 1;
            continue;
        }
        if (c == '{') { if (sp < 32) { snprintf(stack[sp], 64, "%s", sp > 0 ? stack[sp - 1] : ""); sp++; } }
        else if (c == '}') { if (sp > 0) sp--; }
        i++;
    }
    if (sp == 0 || !stack[sp - 1][0]) return 1000000;
    for (int q = 0; q < no; q++) if (!strcmp(order[q], stack[sp - 1])) return q + 1;
    return 1;
}
static void ffv_scan(const char *css, size_t len)
{
    const char *end = css + len;
    uint32_t *ao_ = NULL;
    int an_ = css_at_offsets(css, len, "font-feature-values", &ao_), ai_ = 0;
    if (an_ == 0) return;
    for (const char *p = css; p < end; p++) {
        p = an_ > 0 ? css_at_next(css, ao_, an_, &ai_, p) : (const char *)memchr(p, '@', (size_t)(end - p));
        if (!p) break;
        if ((size_t)(end - p) < 19 || (p[1] | 0x20) != 'f' || strncasecmp(p, "@font-feature-values", 20)) continue;
        const char *q = p + 20, *ob = q;
        while (ob < end && *ob != '{') ob++;
        if (ob >= end) break;
        /* the families, comma separated */
        char fams[8][64];
        int nf = 0;
        for (const char *f = q; f < ob && nf < 8;) {
            while (f < ob && (isspace((unsigned char)*f) || *f == ',' || *f == '"' || *f == '\'')) f++;
            if (f >= ob) break;
            const char *fe = f;
            while (fe < ob && *fe != ',' && *fe != '"' && *fe != '\'') fe++;
            const char *ft = fe;
            while (ft > f && isspace((unsigned char)ft[-1])) ft--;
            size_t l = (size_t)(ft - f);
            if (l >= 64) l = 63;
            memcpy(fams[nf], f, l);
            fams[nf][l] = 0;
            nf++;
            f = fe;
        }
        int rank_ = ffv_layer_rank(css, (size_t)(p - css));
        int depth = 1;
        const char *b = ob + 1;
        while (b < end && depth > 0) {
            while (b < end && isspace((unsigned char)*b)) b++;
            if (b >= end) break;
            if (*b == '}') { depth--; b++; continue; }
            if (*b == '/' && b + 1 < end && b[1] == '*') { const char *c = strstr(b + 2, "*/"); b = c ? c + 2 : end; continue; }
            if (*b != '@') { while (b < end && *b != ';' && *b != '}') b++; if (b < end && *b == ';') b++; continue; }
            b++;
            char kind[24];
            size_t kl = 0;
            while (b < end && !isspace((unsigned char)*b) && *b != '{' && kl + 1 < sizeof kind) kind[kl++] = *b++;
            kind[kl] = 0;
            while (b < end && *b != '{') b++;
            if (b >= end) break;
            b++;
            /* name : n n n ; */
            while (b < end && *b != '}') {
                while (b < end && (isspace((unsigned char)*b) || *b == ';')) b++;
                if (b >= end || *b == '}') break;
                char name[48];
                size_t nl = 0;
                while (b < end && *b != ':' && *b != '}' && !isspace((unsigned char)*b) && nl + 1 < sizeof name) name[nl++] = *b++;
                name[nl] = 0;
                while (b < end && isspace((unsigned char)*b)) b++;
                if (b >= end || *b != ':') { while (b < end && *b != ';' && *b != '}') b++; continue; }
                b++;
                int vals[4], nv = 0;
                bool bad = false;
                while (b < end && *b != ';' && *b != '}') {
                    while (b < end && isspace((unsigned char)*b)) b++;
                    if (b >= end || *b == ';' || *b == '}') break;
                    char *e2;
                    long v = strtol(b, &e2, 10);
                    if (e2 == b || v < 0) { bad = true; while (b < end && *b != ';' && *b != '}') b++; break; }
                    if (nv < 4) vals[nv++] = (int)v;
                    b = e2;
                }
                if (bad || !nv) continue;
                pthread_mutex_lock(&g_ffv_mu);
                for (int k = 0; k < nf; k++) {
                    if (g_ffv_n == g_ffv_cap) {
                        int nc = g_ffv_cap ? g_ffv_cap * 2 : 32;
                        FfvEntry *ne = (FfvEntry *)realloc(g_ffv, (size_t)nc * sizeof(FfvEntry));
                        if (!ne) break;
                        g_ffv = ne;
                        g_ffv_cap = nc;
                    }
                    FfvEntry *e = &g_ffv[g_ffv_n++];
                    memset(e, 0, sizeof *e);
                    snprintf(e->family, sizeof e->family, "%s", fams[k]);
                    snprintf(e->kind, sizeof e->kind, "%s", kind);
                    snprintf(e->name, sizeof e->name, "%s", name);
                    e->n = nv;
                    e->rank = rank_;
                    memcpy(e->vals, vals, sizeof(int) * (size_t)nv);
                }
                pthread_mutex_unlock(&g_ffv_mu);
            }
            if (b < end) b++;
        }
        p = b - 1;
    }
    free(ao_);
}

void font_registry_scan_rules(const char *css, size_t len)
{
    ffv_scan(css, len);
    ppv_scan(css, len);
}
void font_registry_scan_css(const char *css, size_t len, const char *base_url)
{
    ffv_scan(css, len);
    ppv_scan(css, len);
    if (!css || len < 10) return;
    /* Layouts hand the same sheets over again and again: a text seen before
     * (same length and bytes, and base) is not rescanned.  (Sheets a script
     * writes can differ by a name alone; only a big one is sampled.) */
    {
        uint64_t key = (uint64_t)len * 1099511628211ull;
        size_t step = len > 65536 ? len / 65536 + 1 : 1;
        for (size_t k = 0; k < len; k += step) {
            key ^= (unsigned char)css[k];
            key *= 1099511628211ull;
        }
        for (const char *b = base_url ? base_url : ""; *b; b++) { key ^= (unsigned char)*b; key *= 1099511628211ull; }
        pthread_mutex_lock(&g_mu);
        for (int k = 0; k < g_scan_nseen; k++) {
            if (g_scan_seen[k] == key) { pthread_mutex_unlock(&g_mu); return; }
        }
        g_scan_seen[g_scan_nseen < 1024 ? g_scan_nseen++ : (int)(key % 1024)] = key;
        pthread_mutex_unlock(&g_mu);
    }
    const char *end = css + len;
    const char *p = css;
    for (;;) {
        const char *at = NULL;
        for (const char *q = p; q + 10 <= end; q++) {
            if (*q == '@' && strncasecmp(q + 1, "font-face", 9) == 0) { at = q; break; }
        }
        if (!at) return;
        const char *open = at + 10;
        while (open < end && *open != '{') open++;
        if (open >= end) return;
        const char *close = open + 1;
        int depth = 1;
        while (close < end && depth > 0) {
            if (*close == '{') depth++;
            else if (*close == '}') depth--;
            if (depth > 0) close++;
        }
        add_face_rule(open + 1, close, base_url);
        p = close < end ? close + 1 : end;
    }
}

/* ---- Fetching ---- */

static int b64v(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static bool fetch_bytes(const char *url, uint8_t **out, size_t *len)
{
    if (strncmp(url, "data:", 5) == 0) {
        const char *comma = strchr(url, ',');
        if (!comma || !strstr(url, ";base64")) return false;
        size_t n = strlen(comma + 1);
        uint8_t *b = (uint8_t *)malloc(n * 3 / 4 + 3);
        if (!b) return false;
        size_t k = 0;
        uint32_t acc = 0;
        int bits = 0;
        for (const char *p = comma + 1; *p; p++) {
            int v = b64v((unsigned char)*p);
            if (v < 0) continue;
            acc = (acc << 6) | (uint32_t)v;
            bits += 6;
            if (bits >= 8) { bits -= 8; b[k++] = (uint8_t)(acc >> bits); }
        }
        *out = b;
        *len = k;
        return k > 0;
    }
    HttpBuffer buf = { 0 };
    char err[256] = { 0 };
    http_mark_cors_url(url);
    http_note_url_destination(url, "font");
    bool got = dom_fetch_script(url, &buf, err, sizeof(err)) && buf.data && buf.size > 0;
    /* (a failure with no HTTP status is transient: fetched once more, directly) */
    if (!got && !err[0]) {
        http_free_buffer(&buf);
        memset(&buf, 0, sizeof buf);
        got = dom_fetch_script(url, &buf, err, sizeof(err)) && buf.data && buf.size > 0;
    }
    if (!got) {
        fprintf(stderr, "[fonts] fetch failed %.120s: %s\n", url, err);
        http_free_buffer(&buf);
        return false;
    }
    if (buf.headers) { free(buf.headers); buf.headers = NULL; }
    *out = (uint8_t *)buf.data;
    *len = buf.size;
    return true;
}

typedef struct {
    char *url;
    uint8_t *sfnt;
    size_t len;
} FetchJob;

static void *fetch_thread(void *arg)
{
    FetchJob *j = (FetchJob *)arg;
    uint8_t *raw = NULL;
    size_t rlen = 0;
    if (fetch_bytes(j->url, &raw, &rlen)) {
        if (!font_decode_web(raw, rlen, &j->sfnt, &j->len)) {
            fprintf(stderr, "[fonts] could not decode %.120s (%zu bytes)\n", j->url, rlen);
            j->sfnt = NULL;
        }
        free(raw);
    }
    return NULL;
}

/* A web face is waiting to be fetched (asked for, not yet loaded). */
bool font_registry_any_queued(void)
{
    pthread_mutex_lock(&g_mu);
    bool any = false;
    for (int i = 0; i < g_nweb && !any; i++) any = g_web[i].state == WEB_QUEUED;
    pthread_mutex_unlock(&g_mu);
    return any;
}

int font_registry_queued_count(void)
{
    pthread_mutex_lock(&g_mu);
    int n = 0;
    for (int i = 0; i < g_nweb; i++) n += g_web[i].state == WEB_QUEUED;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int font_registry_load_pending(void)
{
    pthread_mutex_lock(&g_mu);
    int n = 0, shared = 0;
    for (int i = 0; i < g_nweb; i++) {
        if (g_web[i].state != WEB_QUEUED) continue;
        /* (a file already here: the same shaper; slots run out, and go by file) */
        for (int j = 0; j < g_nweb; j++) {
            if (j == i || g_web[j].state != WEB_READY || strcmp(g_web[j].url, g_web[i].url)) continue;
            if (g_web[i].has_ov || g_web[j].has_ov) continue;   /* (metric overrides: a shaper of its own) */
            if (g_web[i].sa != g_web[j].sa || g_web[i].nranges != g_web[j].nranges ||
                (g_web[i].nranges && memcmp(g_web[i].ranges, g_web[j].ranges, (size_t)g_web[i].nranges * 2 * sizeof(uint32_t)))) continue;   /* (another size or unicode-range: its own too) */
            g_web[i].slot = g_web[j].slot;
            g_web[i].var_sfnt = g_web[j].var_sfnt;
            g_web[i].var_len = g_web[j].var_len;
            web_auto_ranges(&g_web[i]);
            memcpy(g_web[i].inst, g_web[j].inst, sizeof(g_web[i].inst));
            g_web[i].ninst = g_web[j].ninst;
            g_web[i].bytes = g_web[j].bytes;
            g_web[i].used_gen = g_face_generation;
            g_web[i].state = WEB_READY;
            g_web[i].settle_seq = ++g_web_settle_seq;
            shared++;
            break;
        }
        if (g_web[i].state == WEB_QUEUED) n++;
    }
    if (shared) cache_clear_locked();
    if (!n) { pthread_mutex_unlock(&g_mu); return shared; }
    FetchJob *jobs = (FetchJob *)calloc((size_t)n, sizeof(*jobs));
    int *which = (int *)calloc((size_t)n, sizeof(int));
    if (!jobs || !which) { free(jobs); free(which); pthread_mutex_unlock(&g_mu); return 0; }
    int k = 0;
    for (int i = 0; i < g_nweb; i++) {
        if (g_web[i].state != WEB_QUEUED) continue;
        jobs[k].url = strdup(g_web[i].url);
        which[k++] = i;
    }
    pthread_mutex_unlock(&g_mu);

    /* One fetch per URL (Google Fonts serves every weight of a variable
     * family from the same file), in parallel, at most 8 at a time. */
    int *src = (int *)malloc((size_t)n * sizeof(int));
    int *uniq = (int *)malloc((size_t)n * sizeof(int));
    int nu = 0;
    LARGE_INTEGER fq0_, fq1_, fqf_;
    QueryPerformanceCounter(&fq0_);
    for (int t = 0; src && uniq && t < n; t++) {
        src[t] = t;
        for (int u = 0; u < t; u++) if (strcmp(jobs[u].url, jobs[t].url) == 0) { src[t] = src[u]; break; }
        if (src[t] == t) uniq[nu++] = t;
    }
    for (int base = 0; src && uniq && base < nu; base += 8) {
        pthread_t th[8];
        int started[8] = { 0 };
        int m = nu - base < 8 ? nu - base : 8;
        for (int t = 0; t < m; t++)
            started[t] = pthread_create(&th[t], NULL, fetch_thread, &jobs[uniq[base + t]]) == 0;
        for (int t = 0; t < m; t++) {
            if (started[t]) pthread_join(th[t], NULL);
            else fetch_thread(&jobs[uniq[base + t]]);
        }
    }

    int ready = shared;
    QueryPerformanceCounter(&fq1_);
    QueryPerformanceFrequency(&fqf_);
    if (getenv("CYBER_FONT_LOG"))
        fprintf(stderr, "[fonts] %d fetched (%d files) in %.1f ms, on the thread that asked\n", n, nu, (fq1_.QuadPart - fq0_.QuadPart) * 1e3 / fqf_.QuadPart);
    pthread_mutex_lock(&g_mu);
    for (int t = 0; t < n; t++) {
        WebFace *w = &g_web[which[t]];
        const FetchJob *j = src ? &jobs[src[t]] : &jobs[t];
        w->slot = -1;
        w->used_gen = g_face_generation;
        w->bytes = j->sfnt ? j->len : 0;
        bool own_ov = w->has_ov;
        if (src && src[t] != t && !own_ov && g_web[which[src[t]]].sa == w->sa && !g_web[which[src[t]]].has_ov &&
            g_web[which[src[t]]].nranges == w->nranges &&
            (!w->nranges || (g_web[which[src[t]]].ranges && w->ranges && !memcmp(g_web[which[src[t]]].ranges, w->ranges, (size_t)w->nranges * 2 * sizeof(uint32_t))))) {   /* (its size-adjust and the other's the same) */
            /* (a file this batch loaded for an earlier face: that face's shaper) */
            const WebFace *o = &g_web[which[src[t]]];
            w->slot = o->slot;
            w->var_sfnt = o->slot >= 0 ? o->var_sfnt : NULL;   /* (a failed one keeps its own, to free) */
            w->var_len = o->var_len;
            web_auto_ranges(w);
            memcpy(w->inst, o->inst, sizeof(w->inst));
            w->ninst = o->ninst;
        } else if (j->sfnt && font_is_variable(j->sfnt, j->len)) {
            /* Keep the file; instances are cut per weight on demand. */
            w->var_sfnt = (uint8_t *)malloc(j->len);
            if (w->var_sfnt) {
                memcpy(w->var_sfnt, j->sfnt, j->len);
                w->var_len = j->len;
                web_auto_ranges(w);
                w->slot = web_instance_locked(w, w->wmin <= 400 && w->wmax >= 400 ? 400 : w->wmin);
            }
        } else if (j->sfnt) {
            uint8_t *copy = (uint8_t *)malloc(j->len);
            if (copy) memcpy(copy, j->sfnt, j->len);
            TextShaper *s = text_shaper_create_from_memory(copy, j->len, 0, FONT_PIXELS);
            if (s && own_ov) text_shaper_override_vmetrics(s, w->ov[0], w->ov[1], w->ov[2]);
            if (s && w->sa != 1.0f) text_shaper_size_adjust(s, w->sa);
            if (s && w->ranges) text_shaper_set_ranges(s, w->ranges, w->nranges);
            w->slot = s ? add_web_slot_locked(s) : -1;
        }
        w->state = w->slot >= 0 ? WEB_READY : WEB_FAILED;
        w->settle_seq = ++g_web_settle_seq;
        if (w->state == WEB_READY) ready++;
        if (getenv("CYBER_FONT_LOG"))
            fprintf(stderr, "[fonts] at %lu %s %s %d-%d%s%s from %.100s\n", (unsigned long)GetTickCount(), w->state == WEB_READY ? "loaded" : "FAILED",
                    w->family, w->wmin, w->wmax, w->italic ? " italic" : "", w->var_sfnt ? " (variable)" : "",
                    w->url);
    }
    for (int t = 0; t < n; t++) { free(jobs[t].url); free(jobs[t].sfnt); }
    free(src);
    free(uniq);
    cache_clear_locked();
    pthread_mutex_unlock(&g_mu);
    free(jobs);
    free(which);
    return ready;
}

uint64_t font_registry_settle_seq(void)
{
    pthread_mutex_lock(&g_mu);
    uint64_t s = g_web_settle_seq;
    pthread_mutex_unlock(&g_mu);
    return s;
}

/* Does the list name (as font_registry_resolve_chain reads it) a web face settled after seq? */
bool font_registry_list_settled_since(const char *family_list, uint64_t seq)
{
    bool hit = false;
    pthread_mutex_lock(&g_mu);
    for (const char *p = g_web_settle_seq > seq && family_list ? family_list : ""; *p && !hit;) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *st = p, *en;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            st = p;
            while (*p && *p != q) { if (*p == '\\' && p[1]) p++; p++; }
            en = p;
            if (*p) p++;
        } else {
            while (*p && *p != ',') p++;
            en = p;
            while (en > st && isspace((unsigned char)en[-1])) en--;
        }
        char name[FAMILY_MAX];
        lower_copy(name, sizeof(name), st, (size_t)(en - st));
        for (int i = 0; i < g_nweb && !hit; i++) hit = g_web[i].settle_seq > seq && !strcmp(g_web[i].family, name);
        /* (an @font-face family standing for a local() font: the name it stands for too) */
        for (int l = 0; l < g_nlocal && !hit; l++)
            if (!strcmp(g_local[l].family, name))
                for (int i = 0; i < g_nweb && !hit; i++) hit = g_web[i].settle_seq > seq && !strcmp(g_web[i].family, g_local[l].local);
        while (*p && *p != ',') p++;
    }
    pthread_mutex_unlock(&g_mu);
    return hit;
}

bool font_registry_family_file(const char *family, char *path, size_t cap, int *face_index)
{
    font_registry_init();
    char name[FAMILY_MAX];
    lower_copy(name, sizeof(name), family ? family : "", strlen(family ? family : ""));
    const char *const *names = NULL;
    for (size_t g = 0; g < sizeof(k_generics) / sizeof(k_generics[0]); g++)
        if (strcmp(name, k_generics[g].generic) == 0) names = k_generics[g].names;
    const char *one[2] = { name, NULL };
    if (!names) names = one;
    bool found = false;
    pthread_mutex_lock(&g_mu);
    for (int k = 0; names[k] && !found; k++) {
        int best = -1, best_score = 1 << 30;
        for (int i = 0; i < g_nsys; i++) {
            const SysFace *f = &g_sys[i];
            if (strcmp(f->family, names[k]) != 0 && strcmp(f->typo, names[k]) != 0 && (!f->loc[0] || strcmp(f->loc, names[k]) != 0)) continue;
            int score = weight_distance(400, f->weight, f->weight) + (f->italic ? 10000 : 0);
            if (score < best_score) { best_score = score; best = i; }
        }
        if (best >= 0) {
            snprintf(path, cap, "%s", g_sys[best].path);
            if (face_index) *face_index = g_sys[best].index;
            found = true;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return found;
}
