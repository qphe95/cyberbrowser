/* Node store.  See dom_store.h and PARALLEL_DOM.md §4. */
#include "dom_store.h"
#include "dom_range.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

DomStore g_dom;
DomScrolls g_dom_scrolls;
int g_csp_style_blocked_n;
static NodeId *g_csp_seen;
static uint32_t g_csp_seen_cap, g_csp_seen_n;
bool dom_csp_style_seen(NodeId id) {
    if (!id) return true;
    if (2 * (g_csp_seen_n + 1) > g_csp_seen_cap) {
        uint32_t nc = g_csp_seen_cap ? g_csp_seen_cap * 2 : 256;
        NodeId *nk = (NodeId *)calloc(nc, sizeof(NodeId));
        if (!nk) return true;
        for (uint32_t i = 0; i < g_csp_seen_cap; i++) {
            if (!g_csp_seen[i]) continue;
            uint32_t h = (g_csp_seen[i] * 2654435761u) & (nc - 1);
            while (nk[h]) h = (h + 1) & (nc - 1);
            nk[h] = g_csp_seen[i];
        }
        free(g_csp_seen);
        g_csp_seen = nk;
        g_csp_seen_cap = nc;
    }
    uint32_t h = (id * 2654435761u) & (g_csp_seen_cap - 1);
    while (g_csp_seen[h]) {
        if (g_csp_seen[h] == id) return true;
        h = (h + 1) & (g_csp_seen_cap - 1);
    }
    g_csp_seen[h] = id;
    g_csp_seen_n++;
    return false;
}
static NodeId *g_csp_blk;
static int g_csp_blk_cap;
bool dom_csp_style_blocked(NodeId id) {
    for (int i = 0; i < g_csp_style_blocked_n; i++) if (g_csp_blk[i] == id) return true;
    return false;
}
void dom_csp_style_block(NodeId id, bool on) {
    for (int i = 0; i < g_csp_style_blocked_n; i++) {
        if (g_csp_blk[i] != id) continue;
        if (!on) g_csp_blk[i] = g_csp_blk[--g_csp_style_blocked_n];
        return;
    }
    if (!on || !id) return;
    if (g_csp_style_blocked_n == g_csp_blk_cap) {
        g_csp_blk_cap = g_csp_blk_cap ? g_csp_blk_cap * 2 : 16;
        g_csp_blk = (NodeId *)realloc(g_csp_blk, (size_t)g_csp_blk_cap * sizeof(NodeId));
    }
    g_csp_blk[g_csp_style_blocked_n++] = id;
}

bool dom_scroll_get(NodeId id, float *x, float *y) {
    for (uint32_t i = 0; i < g_dom_scrolls.n; i++)
        if (g_dom_scrolls.id[i] == id) {
            *x = g_dom_scrolls.x[i];
            *y = g_dom_scrolls.y[i];
            return true;
        }
    return false;
}

bool css_layout_colmark_moved(uint32_t id, float x);
uint64_t g_dom_scroll_version;   /* (each scroll offset set: IntersectionObserver's "something moved") */
static void dom_scroll_store(NodeId id, float x, float y);
/* (the tab's: a scroller whose content the GPU process moves, moved there; true: no list for it) */
bool (*g_scroll_slot_hook)(NodeId id, float x, float y);
void dom_scroll_set(NodeId id, float x, float y) {
    DomScrolls *s = &g_dom_scrolls;
    g_dom_scroll_version++;
    /* (column markers: another column current, made again) */
    if (css_layout_colmark_moved(id, x)) dom_mark_dirty(id, DOMF_DIRTY_ATTR);
    bool doc_ = dom_kind(id) == DOM_K_DOCUMENT;
    float ox_ = 0.0f, oy_ = 0.0f;
    dom_scroll_get(id, &ox_, &oy_);
    bool same_ = ox_ == x && oy_ == y;
    dom_scroll_store(id, x, y);
    /* (after it is stored: the hook looks at where sticky boxes go at the new offset) */
    if ((!doc_ || s->fixed) && !same_ && !(!doc_ && g_scroll_slot_hook && g_scroll_slot_hook(id, x, y))) s->paint = true;
}

static void dom_scroll_store(NodeId id, float x, float y) {
    DomScrolls *s = &g_dom_scrolls;
    uint32_t i = 0;
    while (i < s->n) {
        /* (the rows of nodes gone go with any change) */
        if (s->id[i] != id && dom_valid(s->id[i])) { i++; continue; }
        if (s->id[i] == id && (x != 0.0f || y != 0.0f)) {
            s->x[i] = x;
            s->y[i] = y;
            return;
        }
        s->n--;
        s->id[i] = s->id[s->n];
        s->x[i] = s->x[s->n];
        s->y[i] = s->y[s->n];
    }
    if (x == 0.0f && y == 0.0f) return;
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->id = realloc(s->id, s->cap * sizeof(*s->id));
        s->x = realloc(s->x, s->cap * sizeof(*s->x));
        s->y = realloc(s->y, s->cap * sizeof(*s->y));
    }
    s->id[s->n] = id;
    s->x[s->n] = x;
    s->y[s->n] = y;
    s->n++;
}

/* ============================================================================
 * Arena blocks: reference counted, registered in a two-level table so jobs can
 * create blocks concurrently (CAS-installed pages, atomic id counter).
 * ============================================================================ */

#define BLK_PAGE_BITS 10u
#define BLK_PAGE_SIZE (1u << BLK_PAGE_BITS)
#define BLK_PAGES     4096u
#define BLK_DEFAULT   (64u * 1024u)

typedef struct DomBlock {
    char *mem;
    uint32_t refs;
} DomBlock;

static _Atomic(DomBlock *) g_blk_pages[BLK_PAGES];
static _Atomic uint32_t g_blk_next = 1;
static _Atomic uint32_t g_blk_free_head;   /* engine thread only (released ids) */
static _Atomic size_t g_blk_live;

static DomBlock *blk_get(uint32_t id) {
    DomBlock *page = atomic_load_explicit(&g_blk_pages[id >> BLK_PAGE_BITS], memory_order_acquire);
    return page ? &page[id & (BLK_PAGE_SIZE - 1)] : NULL;
}

static uint32_t blk_new(size_t size) {
    uint32_t id = atomic_fetch_add_explicit(&g_blk_next, 1, memory_order_relaxed);
    uint32_t p = id >> BLK_PAGE_BITS;
    if (p >= BLK_PAGES) { fprintf(stderr, "dom_store: arena block table full\n"); abort(); }
    DomBlock *page = atomic_load_explicit(&g_blk_pages[p], memory_order_acquire);
    if (!page) {
        DomBlock *fresh = calloc(BLK_PAGE_SIZE, sizeof(DomBlock));
        DomBlock *expect = NULL;
        if (atomic_compare_exchange_strong_explicit(&g_blk_pages[p], &expect, fresh,
                                                    memory_order_acq_rel, memory_order_acquire))
            page = fresh;
        else { free(fresh); page = expect; }
    }
    DomBlock *b = &page[id & (BLK_PAGE_SIZE - 1)];
    b->mem = malloc(size);
    b->refs = 1;                                   /* the arena's own hold */
    atomic_fetch_add_explicit(&g_blk_live, 1, memory_order_relaxed);
    return id;
}

void dom_block_retain(uint32_t blk) {
    if (blk) blk_get(blk)->refs++;
}

void dom_block_release(uint32_t blk) {
    if (!blk) return;
    DomBlock *b = blk_get(blk);
    if (b && b->refs && --b->refs == 0) {
        free(b->mem);
        b->mem = NULL;
        atomic_fetch_sub_explicit(&g_blk_live, 1, memory_order_relaxed);
    }
}

size_t dom_blocks_live(void) { return atomic_load_explicit(&g_blk_live, memory_order_relaxed); }

void *dom_arena_alloc(DomArena *ar, size_t n, uint32_t *blk_out) {
    n = (n + 7) & ~(size_t)7;
    if (!ar->blk || ar->used + n > ar->cap) {
        if (n > BLK_DEFAULT / 4) {
            /* Large allocation: a block of its own, released with its user. */
            uint32_t id = blk_new(n);
            DomBlock *b = blk_get(id);
            *blk_out = id;              /* the arena's hold becomes the user's */
            return b->mem;
        }
        size_t size = ar->next_size ? ar->next_size : BLK_DEFAULT;
        if (size < 256) size = 256;
        while (size < n) size *= 2;
        dom_arena_finish(ar);
        ar->blk = blk_new(size);
        ar->base = blk_get(ar->blk)->mem;
        ar->used = 0;
        ar->cap = size;
        ar->next_size = size * 2 < BLK_DEFAULT ? size * 2 : BLK_DEFAULT;
    }
    void *p = ar->base + ar->used;
    ar->used += n;
    blk_get(ar->blk)->refs++;
    *blk_out = ar->blk;
    return p;
}

DomStr dom_arena_str(DomArena *ar, const char *s, size_t n) {
    DomStr r;
    if (n == 0) { r.s = NULL; r.len = 0; r.blk = 0; return r; }
    r.s = dom_arena_alloc(ar, n + 1, &r.blk);
    memcpy(r.s, s, n);
    r.s[n] = '\0';
    r.len = (uint32_t)n;
    return r;
}

void dom_arena_finish(DomArena *ar) {
    if (ar->blk) dom_block_release(ar->blk);
    ar->blk = 0;
    ar->base = NULL;
    ar->used = ar->cap = 0;
}

DomStr dom_str_dup(const char *s, size_t n) {
    DomStr r = { NULL, 0, 0 };
    if (!s || n == 0) return r;
    r.s = malloc(n + 1);
    memcpy(r.s, s, n);
    r.s[n] = '\0';
    r.len = (uint32_t)n;
    return r;
}

void dom_str_release(DomStr *str) {
    if (str->blk) dom_block_release(str->blk);
    else free(str->s);
    str->s = NULL;
    str->len = 0;
    str->blk = 0;
}

/* ============================================================================
 * Slots
 * ============================================================================ */

/* CYBER_DOM_GUARD=1: each slot array ends against a page nothing may touch, and the one a grow
 * leaves is made untouchable too -- a write past an array's end, or through a pointer kept
 * across a grow, faults where it happens (the tab's crash filter prints the stack) */
#ifdef _WIN32
#include <windows.h>
static int g_dom_guard = -1;
static void *dom_guard_realloc(void *old, size_t old_n, size_t n) {
    size_t pg = 4096, body = (n + pg - 1) / pg * pg;
    char *base = (char *)VirtualAlloc(NULL, body + pg, MEM_RESERVE, PAGE_NOACCESS);
    if (!base || !VirtualAlloc(base, body, MEM_COMMIT, PAGE_READWRITE)) return NULL;
    char *p = base + body - n;
    if (old) {
        memcpy(p, old, old_n < n ? old_n : n);
        DWORD was;
        size_t ob = (old_n + pg - 1) / pg * pg;
        VirtualProtect((char *)((uintptr_t)old & ~(uintptr_t)(pg - 1)), ob, PAGE_NOACCESS, &was);
    }
    return p;
}
#define DOM_REALLOC(old, old_n, n) \
    (g_dom_guard < 0 ? (g_dom_guard = getenv("CYBER_DOM_GUARD") && getenv("CYBER_DOM_GUARD")[0] == '1') : 0, \
     g_dom_guard ? dom_guard_realloc((old), (old_n), (n)) : realloc((old), (n)))
#else
#define DOM_REALLOC(old, old_n, n) realloc((old), (n))
#endif

#define GROW(field, type) do { \
    void *np = DOM_REALLOC(g_dom.field, (size_t)old * sizeof(type), (size_t)cap * sizeof(type)); \
    if (!np) { fprintf(stderr, "dom_store: out of memory\n"); abort(); } \
    g_dom.field = np; \
    memset((type *)g_dom.field + old, 0, (size_t)(cap - old) * sizeof(type)); \
} while (0)

static void store_grow(uint32_t need) {
    if (need <= g_dom.cap) return;
    uint32_t old = g_dom.cap;
    uint32_t cap = old ? old : 1024;
    while (cap < need) cap *= 2;
    if (cap > DOM_SLOT_MASK) { fprintf(stderr, "dom_store: too many nodes\n"); abort(); }
    GROW(kind, uint8_t);
    GROW(gen, uint8_t);
    GROW(flags, uint16_t);
    GROW(tag, CssAtom);
    GROW(parent, uint32_t);
    GROW(first, uint32_t);
    GROW(last, uint32_t);
    GROW(next, uint32_t);
    GROW(prev, uint32_t);
    GROW(host, uint32_t);
    GROW(shadow, uint32_t);
    GROW(content, uint32_t);
    GROW(owner, uint32_t);
    GROW(tree, uint32_t);
    GROW(wrapper, uint32_t);
    GROW(wrap_idx, uint32_t);
    GROW(realm, uint16_t);
    GROW(state, uint16_t);
    GROW(text, DomStr);
    GROW(attrs, DomAttrList);
    GROW(id_atom, CssAtom);
    GROW(ncls, uint8_t);
    GROW(cls, DomCls4);
    GROW(cls_more, CssAtom *);
    GROW(cls_bloom, uint64_t);
    GROW(order, uint32_t);
    GROW(ns, uint32_t);
    GROW(prefix, uint32_t);
    GROW(lname, uint32_t);
    g_dom.cap = cap;
}

/* (the thread that set the store up: the only one that may make or free nodes, or read them
 * while that one runs -- an image worker that parsed an SVG into it grew its arrays under the
 * page's script and style jobs) */
static __thread bool t_dom_owner;
bool dom_store_on_owner_thread(void) { return t_dom_owner || !g_dom.cap; }

void dom_store_init(void) {
    if (g_dom.cap) return;
    t_dom_owner = true;
    store_grow(1024);
    g_dom.count = 1;               /* slot 0 = none */
    g_dom.trees_cap = 64;
    g_dom.trees = calloc(g_dom.trees_cap, sizeof(DomTreeRec));
    g_dom.ntrees = 1;              /* record 0 = none */
}

void dom_store_reserve(uint32_t extra) {
    if (!g_dom.cap) dom_store_init();
    store_grow(g_dom.count + extra + 1);
}

uint8_t *g_dom_top;
uint32_t g_dom_top_cap;
static uint32_t *g_dom_top_seq_v, g_dom_top_seq_cap, g_dom_top_seq_n;

void dom_top_state_set(uint32_t slot, uint8_t bits, bool on) {
    if (slot >= g_dom_top_cap) {
        if (!on) return;
        uint32_t nc = g_dom_top_cap ? g_dom_top_cap : 1024;
        while (nc <= slot) nc *= 2;
        uint8_t *nt = (uint8_t *)realloc(g_dom_top, nc);
        if (!nt) return;
        memset(nt + g_dom_top_cap, 0, nc - g_dom_top_cap);
        g_dom_top = nt;
        g_dom_top_cap = nc;
    }
    /* (going in: its place in the top layer's order, last) */
    if (on && !g_dom_top[slot]) {
        if (slot >= g_dom_top_seq_cap) {
            uint32_t nc = g_dom_top_seq_cap ? g_dom_top_seq_cap : 1024;
            while (nc <= slot) nc *= 2;
            uint32_t *nv = (uint32_t *)realloc(g_dom_top_seq_v, nc * sizeof(uint32_t));
            if (nv) {
                memset(nv + g_dom_top_seq_cap, 0, (nc - g_dom_top_seq_cap) * sizeof(uint32_t));
                g_dom_top_seq_v = nv;
                g_dom_top_seq_cap = nc;
            }
        }
        if (slot < g_dom_top_seq_cap) g_dom_top_seq_v[slot] = ++g_dom_top_seq_n;
    }
    g_dom_top[slot] = on ? (uint8_t)(g_dom_top[slot] | bits) : (uint8_t)(g_dom_top[slot] & ~bits);
}

uint32_t dom_top_seq(NodeId id) {
    if (!dom_valid(id)) return 0;
    uint32_t s = dom_slot(id);
    return s < g_dom_top_seq_cap ? g_dom_top_seq_v[s] : 0;
}

uint32_t dom_alloc_slot(int kind, NodeId owner) {
    if (!g_dom.cap) dom_store_init();
    uint32_t s = g_dom.free_head;
    if (s) {
        g_dom.free_head = g_dom.next[s];
    } else {
        store_grow(g_dom.count + 1);
        s = g_dom.count++;
    }
    g_dom.kind[s] = (uint8_t)kind;
    g_dom.flags[s] = 0;
    g_dom.state[s] = 0;
    if (s < g_dom_top_cap) g_dom_top[s] = 0;
    g_dom.tag[s] = CSS_ATOM_NONE;
    g_dom.parent[s] = g_dom.first[s] = g_dom.last[s] = g_dom.next[s] = g_dom.prev[s] = 0;
    g_dom.host[s] = g_dom.shadow[s] = g_dom.content[s] = 0;
    g_dom.owner[s] = dom_valid(owner) ? dom_slot(owner) : 0;
    g_dom.tree[s] = 0;
    g_dom.wrapper[s] = 0;
    g_dom.wrap_idx[s] = 0;
    g_dom.realm[s] = g_dom.owner[s] ? g_dom.realm[g_dom.owner[s]] : 0;
    g_dom.text[s] = (DomStr){ NULL, 0, 0 };
    g_dom.attrs[s] = (DomAttrList){ NULL, 0, 0, 0 };
    g_dom.id_atom[s] = CSS_ATOM_NONE;
    g_dom.ncls[s] = 0;
    g_dom.cls_more[s] = NULL;
    g_dom.cls_bloom[s] = 0;
    g_dom.order[s] = ++g_dom.seq;
    g_dom.ns[s] = g_dom.prefix[s] = g_dom.lname[s] = 0;
    g_dom.live++;
    return s;
}

static void attrs_release(DomAttrList *l) {
    for (int i = 0; i < l->n; i++) dom_str_release(&l->a[i].value);
    if (l->blk) dom_block_release(l->blk);
    else free(l->a);
    *l = (DomAttrList){ NULL, 0, 0, 0 };
}

void dom_free_slot(uint32_t s) {
    if (!s || s >= g_dom.count || g_dom.kind[s] == DOM_K_FREE) return;
    { extern void dom_validity_forget(uint32_t s); dom_validity_forget(s); }
    dom_str_release(&g_dom.text[s]);
    attrs_release(&g_dom.attrs[s]);
    dom_cls_note(s, NULL, 0);
    g_dom.ns[s] = g_dom.prefix[s] = g_dom.lname[s] = 0;
    if (g_dom.tree[s]) {
        DomTreeRec *t = &g_dom.trees[g_dom.tree[s]];
        if (t->root == dom_id_of(s)) t->root = DOM_NULL;   /* the tree object outlives its root */
        g_dom.tree[s] = 0;
    }
    g_dom.kind[s] = DOM_K_FREE;
    g_dom.gen[s]++;
    g_dom.wrapper[s] = 0;
    g_dom.next[s] = g_dom.free_head;
    g_dom.free_head = s;
    g_dom.live--;
}

void dom_store_reset(void) {
    for (uint32_t s = 1; s < g_dom.count; s++)
        if (g_dom.kind[s] != DOM_K_FREE) {
            g_dom.tree[s] = 0;
            dom_free_slot(s);
        }
    memset(g_dom.trees, 0, g_dom.trees_cap * sizeof(DomTreeRec));
    g_dom.ntrees = 1;
    g_dom.tree_free = 0;
    g_dom.structure_version++;
    { extern uint64_t g_dom_validity_gen; g_dom_validity_gen++; }
    /* (the scroll offsets were the freed nodes': a node made in the same slot,
     * or the document an engine snapshot puts back, starts unscrolled) */
    g_dom_scrolls.n = 0;
    g_csp_style_blocked_n = 0;
    g_csp_seen_n = 0;
    if (g_csp_seen) memset(g_csp_seen, 0, (size_t)g_csp_seen_cap * sizeof(NodeId));
    g_dom_scrolls.fixed = false;
    g_dom_scrolls.paint = true;
}

/* ============================================================================
 * Creation
 * ============================================================================ */

static const char *const k_void_tags[] = {
    "area", "base", "basefont", "bgsound", "br", "col", "embed", "frame", "hr", "img", "input", "keygen",
    "link", "meta", "param", "source", "track", "wbr", NULL
};
static const char *const k_raw_tags[] = { "script", "style", "textarea", "title", "xmp", "noembed", "noframes", "noscript", "iframe", NULL };   /* (as dom_parse.c's tokenizer has them) */

static uint16_t *g_tag_flags;      /* by atom id; bit 15 = computed */
static uint32_t g_tag_flags_cap;

uint16_t dom_tag_flags(CssAtom tag) {
    if (tag < g_tag_flags_cap && (g_tag_flags[tag] & 0x8000u)) return g_tag_flags[tag] & 0x7FFFu;
    const char *s = css_atom_str(tag);
    uint16_t f = 0;
    if (s && *s) {
        if (strchr(s, '-')) f |= DOMF_CE_CANDIDATE;
        for (int i = 0; k_void_tags[i]; i++) if (strcmp(s, k_void_tags[i]) == 0) { f |= DOMF_VOID; break; }
        for (int i = 0; k_raw_tags[i]; i++) if (strcmp(s, k_raw_tags[i]) == 0) { f |= DOMF_RAW_TEXT; break; }
        if (!strcmp(s, "video") || !strcmp(s, "audio")) f |= DOMF_MEDIA;
    }
    if (tag >= g_tag_flags_cap) {
        uint32_t cap = g_tag_flags_cap ? g_tag_flags_cap : 1024;
        while (cap <= tag) cap *= 2;
        g_tag_flags = realloc(g_tag_flags, cap * sizeof(uint16_t));
        memset(g_tag_flags + g_tag_flags_cap, 0, (cap - g_tag_flags_cap) * sizeof(uint16_t));
        g_tag_flags_cap = cap;
    }
    g_tag_flags[tag] = (uint16_t)(f | 0x8000u);
    return f;
}

NodeId dom_create_document(void) {
    uint32_t s = dom_alloc_slot(DOM_K_DOCUMENT, DOM_NULL);
    g_dom.owner[s] = s;
    return dom_id_of(s);
}

int g_dom_perm_seen;
/* (base elements ever made, with any tag that may be one: no new one, and a document with none still has none --
 * each layout asks the document's base URL, and every tree change searched the whole document for one) */
uint64_t g_dom_base_made;
void dom_note_perm_tag(CssAtom tag) {
    if (!g_dom_base_made) {
        const char *b_ = css_atom_str(tag);
        if (b_ && (b_[0] == 'b' || b_[0] == 'B') && !strcasecmp(b_, "base")) g_dom_base_made = 1;
    }
    if (g_dom_perm_seen) return;
    const char *s = css_atom_str(tag);
    if (!s || !strchr("ugpcmUGPCM", s[0])) return;
    static const char *const k[] = { "usermedia", "geolocation", "permission", "camera", "microphone" };
    for (int i = 0; i < 5; i++) if (!strcasecmp(s, k[i])) { g_dom_perm_seen = 1; return; }
}

NodeId dom_create_element(CssAtom tag, NodeId owner) {
    uint32_t s = dom_alloc_slot(DOM_K_ELEMENT, owner);
    g_dom.tag[s] = tag;
    dom_note_perm_tag(tag);
    g_dom.flags[s] = dom_tag_flags(tag);
    if (g_dom.flags[s] & DOMF_MEDIA) dom_media_note(s);
    return dom_id_of(s);
}

static NodeId *g_media_els;
static uint32_t g_media_n, g_media_cap;

void dom_media_note(uint32_t slot) {
    if (g_media_n == g_media_cap) {
        uint32_t cap = g_media_cap ? g_media_cap * 2 : 16;
        NodeId *a = realloc(g_media_els, cap * sizeof(NodeId));
        if (!a) return;
        g_media_els = a;
        g_media_cap = cap;
    }
    g_media_els[g_media_n++] = dom_id_of(slot);
}

const NodeId *dom_media_elements(uint32_t *n) {
    *n = g_media_n;
    return g_media_els;
}

void dom_media_forget(void) { g_media_n = 0; }

NodeId dom_create_element_str(const char *tag, size_t n, NodeId owner) {
    css_atom_reserve(1);
    return dom_create_element(css_atom_intern(tag, n), owner);
}

NodeId dom_create_chardata(int kind, const char *s, size_t n, NodeId owner) {
    uint32_t slot = dom_alloc_slot(kind, owner);
    g_dom.text[slot] = dom_str_dup(s, n);
    return dom_id_of(slot);
}

NodeId dom_create_fragment(NodeId owner) {
    return dom_id_of(dom_alloc_slot(DOM_K_FRAGMENT, owner));
}

NodeId dom_create_doctype(const char *name, size_t nn, const char *pub, size_t pn, const char *sys, size_t sn,
                          NodeId owner) {
    uint32_t slot = dom_alloc_slot(DOM_K_DOCTYPE, owner);
    g_dom.lname[slot] = dom_name_intern(name, nn);
    g_dom.prefix[slot] = dom_name_intern(pub, pn);
    g_dom.ns[slot] = dom_name_intern(sys, sn);
    return dom_id_of(slot);
}

NodeId dom_create_pi(const char *target, size_t tn, const char *data, size_t dn, NodeId owner) {
    NodeId id = dom_create_chardata(DOM_K_PI, data, dn, owner);
    g_dom.lname[dom_slot(id)] = dom_name_intern(target, tn);
    return id;
}

/* ============================================================================
 * Reads
 * ============================================================================ */

const char *dom_tag_name(NodeId id) {
    if (!dom_valid(id)) return "";
    const char *s = css_atom_str(g_dom.tag[dom_slot(id)]);
    return s ? s : "";
}

/* ---- names and namespaces ---- */

static struct {
    char **s;
    uint32_t n, cap;            /* ids 1..n-1 */
    uint32_t *slot, mask;       /* open addressing: id, 0 = empty */
} g_names;

static uint32_t name_hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

uint32_t dom_name_intern(const char *s, size_t n) {
    if (!g_names.slot) {
        /* (the namespaces' fixed ids: DOM_NS_NULL is "", then SVG's ...) */
        static const char *const fixed[] = { "", "http://www.w3.org/2000/svg", "http://www.w3.org/1998/Math/MathML",
                                             "http://www.w3.org/XML/1998/namespace", "http://www.w3.org/2000/xmlns/",
                                             "http://www.w3.org/1999/xlink" };
        g_names.mask = 255;
        g_names.slot = calloc(g_names.mask + 1, sizeof(uint32_t));
        g_names.cap = 64;
        g_names.s = calloc(g_names.cap, sizeof(char *));
        g_names.n = 1;
        for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) dom_name_intern(fixed[i], strlen(fixed[i]));
    }
    uint32_t h = name_hash(s, n);
    for (uint32_t i = h & g_names.mask;; i = (i + 1) & g_names.mask) {
        uint32_t id = g_names.slot[i];
        if (!id) break;
        if (strlen(g_names.s[id]) == n && !memcmp(g_names.s[id], s, n)) return id;
    }
    if (g_names.n == g_names.cap) {
        g_names.cap *= 2;
        g_names.s = realloc(g_names.s, g_names.cap * sizeof(char *));
    }
    uint32_t id = g_names.n++;
    g_names.s[id] = malloc(n + 1);
    memcpy(g_names.s[id], s, n);
    g_names.s[id][n] = 0;
    if (g_names.n * 2 > g_names.mask) {
        uint32_t m = g_names.mask * 2 + 1, *t = calloc(m + 1, sizeof(uint32_t));
        for (uint32_t k = 1; k < g_names.n; k++) {
            uint32_t j = name_hash(g_names.s[k], strlen(g_names.s[k])) & m;
            while (t[j]) j = (j + 1) & m;
            t[j] = k;
        }
        free(g_names.slot);
        g_names.slot = t;
        g_names.mask = m;
    } else {
        uint32_t j = h & g_names.mask;
        while (g_names.slot[j]) j = (j + 1) & g_names.mask;
        g_names.slot[j] = id;
    }
    return id;
}

const char *dom_name_str(uint32_t id) {
    return id && id < g_names.n ? g_names.s[id] : "";
}

#define HTML_NS_URI "http://www.w3.org/1999/xhtml"

uint32_t dom_ns_of(const char *uri, size_t n) {
    if (!uri || !n) return DOM_NS_NULL;
    if (n == sizeof HTML_NS_URI - 1 && !memcmp(uri, HTML_NS_URI, n)) return DOM_NS_HTML;
    return dom_name_intern(uri, n);
}

const char *dom_ns_uri(uint32_t ns) {
    return ns == DOM_NS_HTML ? HTML_NS_URI : ns == DOM_NS_NULL ? NULL : dom_name_str(ns);
}

const char *dom_local_name(NodeId id) {
    if (dom_kind(id) != DOM_K_ELEMENT) return "";
    uint32_t l = g_dom.lname[dom_slot(id)];
    if (l) return dom_name_str(l);
    CssAtom a = g_dom.tag[dom_slot(id)];
    return a == CSS_ATOM_NONE || a == CSS_ATOM_EMPTY ? "div" : css_atom_str(a);
}

const char *dom_prefix(NodeId id) {
    uint32_t p = dom_valid(id) ? g_dom.prefix[dom_slot(id)] : 0;
    return p ? dom_name_str(p) : NULL;
}

void dom_set_element_name(NodeId id, uint32_t ns, const char *prefix, size_t pn, const char *local, size_t ln) {
    if (dom_kind(id) != DOM_K_ELEMENT) return;
    uint32_t s = dom_slot(id);
    css_atom_reserve(1);
    g_dom.tag[s] = css_atom_intern(local, ln);
    dom_note_perm_tag(g_dom.tag[s]);
    /* (raw text and void are HTML elements' ways of parsing and serializing) */
    uint16_t tf = dom_tag_flags(g_dom.tag[s]);
    g_dom.flags[s] = (uint16_t)((g_dom.flags[s] & ~(DOMF_CE_CANDIDATE | DOMF_RAW_TEXT | DOMF_VOID)) |
                                (ns == DOM_NS_HTML ? tf : tf & DOMF_CE_CANDIDATE));
    g_dom.ns[s] = ns;
    g_dom.prefix[s] = prefix ? dom_name_intern(prefix, pn) : 0;
    bool upper = false;
    for (size_t i = 0; i < ln && !upper; i++) upper = local[i] >= 'A' && local[i] <= 'Z';
    g_dom.lname[s] = upper ? dom_name_intern(local, ln) : 0;
}

const char *dom_text(NodeId id, uint32_t *len) {
    if (!dom_valid(id)) { if (len) *len = 0; return ""; }
    DomStr *t = &g_dom.text[dom_slot(id)];
    if (len) *len = t->len;
    return t->s ? t->s : "";
}

uint32_t dom_tree_root_slot(uint32_t s) {
    for (;;) {
        while (g_dom.parent[s]) s = g_dom.parent[s];
        if (g_dom.host[s]) { s = g_dom.host[s]; continue; }
        return s;
    }
}

NodeId dom_root(NodeId id) {
    if (!dom_valid(id)) return DOM_NULL;
    uint32_t s = dom_slot(id);
    while (g_dom.parent[s]) s = g_dom.parent[s];
    return dom_id_of(s);
}

bool dom_is_connected(NodeId id) {
    if (!dom_valid(id)) return false;
    uint32_t s = dom_slot(id);
    for (;;) {
        while (g_dom.parent[s]) s = g_dom.parent[s];
        if (g_dom.kind[s] == DOM_K_DOCUMENT) return true;
        /* Shadow roots continue to their host; template contents never
         * render, so they are not connected. */
        if ((g_dom.flags[s] & DOMF_SHADOW_ROOT) && g_dom.host[s]) { s = g_dom.host[s]; continue; }
        return false;
    }
}

bool dom_contains(NodeId a, NodeId b) {
    if (!dom_valid(a) || !dom_valid(b)) return false;
    uint32_t sa = dom_slot(a);
    for (uint32_t s = dom_slot(b); s; s = g_dom.parent[s])
        if (s == sa) return true;
    return false;
}

/* ============================================================================
 * Attributes
 * ============================================================================ */

int dom_attr_count(NodeId id) { return dom_valid(id) ? g_dom.attrs[dom_slot(id)].n : 0; }

const DomAttr *dom_attr_at(NodeId id, int i) {
    if (!dom_valid(id)) return NULL;
    DomAttrList *l = &g_dom.attrs[dom_slot(id)];
    return (i >= 0 && i < l->n) ? &l->a[i] : NULL;
}

/* (an attribute in a namespace is the one asked for only by a prefixed name,
 * xlink:href say: a namespaced "type" or "style" is no element's type or
 * style) */
const char *dom_get_attr(NodeId id, CssAtom name, uint32_t *len) {
    if (!dom_valid(id) || !name) return NULL;
    DomAttrList *l = &g_dom.attrs[dom_slot(id)];
    int prefixed = -1;
    for (int i = 0; i < l->n; i++)
        if (l->a[i].name == name) {
            if (l->a[i].ns && l->a[i].ns != DOM_NS_XMLNS) {     /* (xmlns: a declaration, read by name) */
                if (prefixed < 0) { const char *ns = css_atom_str(name); prefixed = ns && strchr(ns, ':') != NULL; }
                if (!prefixed) continue;
            }
            if (len) *len = l->a[i].value.len;
            return l->a[i].value.s ? l->a[i].value.s : "";
        }
    return NULL;
}

const char *dom_get_attr_str(NodeId id, const char *name) {
    CssAtom a = css_atom_find(name, strlen(name));
    return a ? dom_get_attr(id, a, NULL) : NULL;
}

static void attrs_make_owned(DomAttrList *l, int need) {
    if (!l->blk && l->cap >= need) return;
    int cap = need < 4 ? 4 : need;
    if (cap < 2 * l->n) cap = 2 * l->n;
    if (cap > 0xFFFF) cap = 0xFFFF;
    DomAttr *a = malloc((size_t)cap * sizeof(DomAttr));
    if (l->n) memcpy(a, l->a, (size_t)l->n * sizeof(DomAttr));
    if (l->blk) dom_block_release(l->blk);
    else free(l->a);
    l->a = a;
    l->cap = (uint16_t)cap;
    l->blk = 0;
}

/* (what validity depends on changed: an attribute a control's validity or form state reads, dom_validity_refresh.
 * Was any but style and class: Gemini's aria and data attributes, set through each chat switch, had every button
 * asked about again at each style read, ~60 ms a switch.  CYBER_VALIDITY_ATTRS=0: any attribute, as before) */
uint64_t g_dom_validity_gen;
extern bool dom_validity_struct_matters(uint32_t p, uint32_t c);   /* (dom_query.c) */
static bool validity_attr(const char *nm)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_VALIDITY_ATTRS"); env = !(e && e[0] == '0'); }
    if (!nm) return true;
    if (!env) return strcmp(nm, "style") && strcmp(nm, "class");
    static const char *const names[] = { "required", "pattern", "min", "max", "step", "minlength", "maxlength", "type", "value",
                                         "disabled", "readonly", "multiple", "checked", "selected", "name", "form", "placeholder",
                                         "id", "novalidate", "formnovalidate", "label", "accept", "size",
                                         "command", "commandfor" };   /* (the last two: a button's type, form_controls.js buttonType) */
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!strcmp(nm, names[i])) return true;
    return false;
}
extern bool dom_validity_attr_note(uint32_t s, const char *nm);   /* (dom_query.c) */
extern void dom_validity_struct_note(uint32_t p, uint32_t c, bool linked);
/* (moves when an embed, form, iframe, img or object element comes into or leaves a tree: the elements a
 * document's named properties can name (layout_api.c js_named_lookup's list, walked again only then; each
 * DOM change walked it before, and Gemini's scripts read names the document lacks between changes) */
uint64_t g_dom_named_stamp = 1;
static void dom_named_note(uint32_t c)
{
    static CssAtom t_[5];
    if (!t_[0]) {
        css_atom_reserve(5);
        t_[0] = css_atom_intern("img", 3); t_[1] = css_atom_intern("object", 6); t_[2] = css_atom_intern("embed", 5);
        t_[3] = css_atom_intern("form", 4); t_[4] = css_atom_intern("iframe", 6);
    }
    for (uint32_t x = c; x; x = dom_next_in_subtree(x, c)) {
        if (g_dom.kind[x] != DOM_K_ELEMENT) continue;
        CssAtom t = g_dom.tag[x];
        if (t == t_[0] || t == t_[1] || t == t_[2] || t == t_[3] || t == t_[4]) { g_dom_named_stamp++; return; }
    }
}
static void validity_note_at(uint32_t s, const char *nm)
{
    if (!validity_attr(nm)) return;
    if (dom_validity_attr_note(s, nm)) return;
    g_dom_validity_gen++;
}

void dom_set_attr(NodeId id, CssAtom name, const char *value, size_t n) {
    if (!dom_valid(id) || !name) return;
    uint32_t s = dom_slot(id);
    DomAttrList *l = &g_dom.attrs[s];
    int i;
    for (i = 0; i < l->n; i++) if (l->a[i].name == name) break;
    if (i == l->n) {
        if (l->n == 0xFFFF) return;
        attrs_make_owned(l, l->n + 1);
        l->a[l->n].name = name;
        l->a[l->n].value = (DomStr){ NULL, 0, 0 };
        l->a[l->n].ns = l->a[l->n].qname = 0;
        l->n++;
    } else {
        dom_str_release(&l->a[i].value);
    }
    l->a[i].value = dom_str_dup(value, n);
    static CssAtom id_name;
    if (!id_name) { css_atom_reserve(1); id_name = css_atom_intern("id", 2); }
    static CssAtom class_name;
    if (!class_name) { css_atom_reserve(1); class_name = css_atom_intern("class", 5); }
    if (name == id_name) {
        if (n) { css_atom_reserve(1); g_dom.id_atom[s] = css_atom_intern(value, n); dom_id_index_note(s); }
        else g_dom.id_atom[s] = CSS_ATOM_NONE;
    }
    if (name == class_name) dom_cls_note(s, value, n);
    if (name == id_name || name == class_name) g_dom.class_version++;
    validity_note_at(s, css_atom_str(name));
    dom_note_mutation(s, DOMF_DIRTY_ATTR);
    g_dom.attr_version++;
}

/* (customized built-in elements: an element's is value, HTML 4.13 "is value": by NodeId, an open-addressed table; an
 * element with one is a custom element candidate) */
static NodeId *g_is_keys;
static CssAtom *g_is_vals;
static uint32_t g_is_cap, g_is_n;
static uint32_t is_hash(NodeId id) { return (uint32_t)(id * 2654435761u); }
const char *dom_ce_is(NodeId id) {
    if (!g_is_n || !id) return NULL;
    for (uint32_t i = is_hash(id) & (g_is_cap - 1), k = 0; k < g_is_cap; i = (i + 1) & (g_is_cap - 1), k++) {
        if (!g_is_keys[i]) return NULL;
        if (g_is_keys[i] == id) return g_is_vals[i] ? css_atom_str(g_is_vals[i]) : NULL;
    }
    return NULL;
}
void dom_set_ce_is(NodeId id, const char *v, size_t n) {
    if (!dom_valid(id) || !v || !n) return;
    if ((g_is_n + 1) * 2 > g_is_cap) {
        uint32_t nc = g_is_cap ? g_is_cap * 2 : 64;
        NodeId *nk = calloc(nc, sizeof *nk);
        CssAtom *nv = calloc(nc, sizeof *nv);
        if (!nk || !nv) { free(nk); free(nv); return; }
        for (uint32_t i = 0; i < g_is_cap; i++) {
            if (!g_is_keys[i]) continue;
            uint32_t j = is_hash(g_is_keys[i]) & (nc - 1);
            while (nk[j]) j = (j + 1) & (nc - 1);
            nk[j] = g_is_keys[i]; nv[j] = g_is_vals[i];
        }
        free(g_is_keys); free(g_is_vals);
        g_is_keys = nk; g_is_vals = nv; g_is_cap = nc;
    }
    uint32_t i = is_hash(id) & (g_is_cap - 1);
    while (g_is_keys[i] && g_is_keys[i] != id) i = (i + 1) & (g_is_cap - 1);
    if (!g_is_keys[i]) { g_is_keys[i] = id; g_is_n++; }
    css_atom_reserve(1);
    g_is_vals[i] = css_atom_intern(v, n);
    g_dom.flags[dom_slot(id)] |= DOMF_CE_CANDIDATE;
}

void dom_set_attr_str(NodeId id, const char *name, const char *value) {
    css_atom_reserve(1);
    dom_set_attr(id, css_atom_intern(name, strlen(name)), value ? value : "", value ? strlen(value) : 0);
}

bool dom_remove_attr(NodeId id, CssAtom name) {
    if (!dom_valid(id) || !name) return false;
    uint32_t s = dom_slot(id);
    DomAttrList *l = &g_dom.attrs[s];
    for (int i = 0; i < l->n; i++) {
        if (l->a[i].name != name) continue;
        attrs_make_owned(l, l->n);
        dom_str_release(&l->a[i].value);
        memmove(&l->a[i], &l->a[i + 1], (size_t)(l->n - i - 1) * sizeof(DomAttr));
        l->n--;
        const char *nm = css_atom_str(name);
        validity_note_at(s, nm);
        if (nm && strcmp(nm, "id") == 0) g_dom.id_atom[s] = CSS_ATOM_NONE;
        if (nm && strcmp(nm, "class") == 0) dom_cls_note(s, NULL, 0);
        if (nm && (strcmp(nm, "id") == 0 || strcmp(nm, "class") == 0)) g_dom.class_version++;
        dom_note_mutation(s, DOMF_DIRTY_ATTR);
        g_dom.attr_version++;
        return true;
    }
    return false;
}

const char *dom_attr_qualified_name(const DomAttr *a) {
    if (a->qname) return dom_name_str(a->qname);
    const char *s = css_atom_str(a->name);
    return s ? s : "";
}

const char *dom_attr_local_name(const DomAttr *a) {
    const char *q = dom_attr_qualified_name(a), *c = a->ns ? strchr(q, ':') : NULL;
    return c ? c + 1 : q;
}

const char *dom_attr_prefix(const DomAttr *a, size_t *len) {
    const char *q = dom_attr_qualified_name(a), *c = a->ns ? strchr(q, ':') : NULL;
    if (len) *len = c ? (size_t)(c - q) : 0;
    return c ? q : NULL;
}

int dom_attr_index_qualified(NodeId id, const char *qn, size_t n) {
    if (!dom_valid(id)) return -1;
    DomAttrList *l = &g_dom.attrs[dom_slot(id)];
    /* (the parser lower-cases attribute names, SVG's viewBox too: on a
     * foreign element one it made matches in any case) */
    bool fold = g_dom.ns[dom_slot(id)] != DOM_NS_HTML;
    for (int i = 0; i < l->n; i++) {
        const char *q = dom_attr_qualified_name(&l->a[i]);
        if (strlen(q) == n && (fold && !l->a[i].qname ? !strncasecmp(q, qn, n) : !memcmp(q, qn, n))) return i;
    }
    return -1;
}

int dom_attr_index_ns(NodeId id, uint32_t ns, const char *local, size_t n) {
    if (!dom_valid(id)) return -1;
    DomAttrList *l = &g_dom.attrs[dom_slot(id)];
    for (int i = 0; i < l->n; i++) {
        if (l->a[i].ns != ns) continue;
        const char *ln = dom_attr_local_name(&l->a[i]);
        if (strlen(ln) == n && !memcmp(ln, local, n)) return i;
    }
    return -1;
}

int dom_set_attr_at(NodeId id, int i, uint32_t ns, const char *qn, size_t qnl, const char *value, size_t n) {
    if (!dom_valid(id)) return -1;
    uint32_t s = dom_slot(id);
    DomAttrList *l = &g_dom.attrs[s];
    if (i < 0 || i >= l->n) {
        if (l->n == 0xFFFF) return -1;
        attrs_make_owned(l, l->n + 1);
        i = l->n++;
        css_atom_reserve(1);
        l->a[i].name = css_atom_intern(qn, qnl);
        l->a[i].value = (DomStr){ NULL, 0, 0 };
        l->a[i].ns = ns;
        const char *as = css_atom_str(l->a[i].name);
        l->a[i].qname = as && strlen(as) == qnl && !memcmp(as, qn, qnl) ? 0 : dom_name_intern(qn, qnl);
    } else {
        attrs_make_owned(l, l->n);
        dom_str_release(&l->a[i].value);
    }
    l->a[i].value = dom_str_dup(value, n);
    /* (the id and class attributes are the ones in no namespace) */
    const char *nm = l->a[i].ns ? NULL : css_atom_str(l->a[i].name);
    if (nm && !strcmp(nm, "id")) {
        if (n) { css_atom_reserve(1); g_dom.id_atom[s] = css_atom_intern(value, n); dom_id_index_note(s); }
        else g_dom.id_atom[s] = CSS_ATOM_NONE;
    }
    if (nm && !strcmp(nm, "class")) dom_cls_note(s, value, n);
    if (nm && (!strcmp(nm, "id") || !strcmp(nm, "class"))) g_dom.class_version++;
    if (l->a[i].ns) g_dom_validity_gen++; else validity_note_at(s, nm);
    dom_note_mutation(s, DOMF_DIRTY_ATTR);
    g_dom.attr_version++;
    return i;
}

void dom_remove_attr_at(NodeId id, int i) {
    if (!dom_valid(id)) return;
    uint32_t s = dom_slot(id);
    DomAttrList *l = &g_dom.attrs[s];
    if (i < 0 || i >= l->n) return;
    attrs_make_owned(l, l->n);
    const char *nm = l->a[i].ns ? NULL : css_atom_str(l->a[i].name);
    bool idc = nm && (!strcmp(nm, "id") || !strcmp(nm, "class"));
    if (l->a[i].ns) g_dom_validity_gen++; else validity_note_at(s, nm);
    if (nm && !strcmp(nm, "id")) g_dom.id_atom[s] = CSS_ATOM_NONE;
    if (nm && !strcmp(nm, "class")) dom_cls_note(s, NULL, 0);
    dom_str_release(&l->a[i].value);
    memmove(&l->a[i], &l->a[i + 1], (size_t)(l->n - i - 1) * sizeof(DomAttr));
    l->n--;
    if (idc) g_dom.class_version++;
    dom_note_mutation(s, DOMF_DIRTY_ATTR);
    g_dom.attr_version++;
}

void dom_cls_note(uint32_t s, const char *v, size_t n) {
    if ((g_dom.ncls[s] & 127u) > 4) free(g_dom.cls_more[s]);
    g_dom.cls_more[s] = NULL;
    g_dom.ncls[s] = 0;
    g_dom.cls_bloom[s] = 0;
    if (!v || !n) return;
    /* (tokens split on ASCII white space; their count first, to size) */
    uint32_t cnt = 0;
    bool upper = false;
    for (size_t i = 0; i < n;) {
        while (i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\f' || v[i] == '\r')) i++;
        if (i == n) break;
        cnt++;
        while (i < n && !(v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\f' || v[i] == '\r')) {
            if (v[i] >= 'A' && v[i] <= 'Z') upper = true;
            i++;
        }
    }
    if (cnt > 127) cnt = 127;
    if (!cnt) return;
    CssAtom *out = g_dom.cls[s].a;
    if (cnt > 4) {
        out = malloc(cnt * sizeof(CssAtom));
        if (!out) return;
        g_dom.cls_more[s] = out;
    }
    css_atom_reserve(cnt);
    uint32_t k = 0;
    uint64_t bloom = 0;
    for (size_t i = 0; i < n && k < cnt;) {
        while (i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\f' || v[i] == '\r')) i++;
        size_t b = i;
        while (i < n && !(v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\f' || v[i] == '\r')) i++;
        if (i == b) break;
        CssAtom a = css_atom_intern(v + b, i - b);
        out[k++] = a;
        bloom |= DOM_CLS_BIT(a);
    }
    g_dom.ncls[s] = (uint8_t)(k | (upper ? 128u : 0u));
    g_dom.cls_bloom[s] = bloom;
}

bool dom_has_class(NodeId id, const char *cls, size_t n) {
    const char *v = dom_get_attr_str(id, "class");
    if (!v || !n) return false;
    const char *p = v;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f') p++;
        const char *b = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != '\f') p++;
        if ((size_t)(p - b) == n && memcmp(b, cls, n) == 0) return true;
    }
    return false;
}

void dom_set_text(NodeId id, const char *s, size_t n) {
    if (!dom_valid(id)) return;
    uint32_t slot = dom_slot(id);
    dom_str_release(&g_dom.text[slot]);
    g_dom.text[slot] = dom_str_dup(s, n);
    dom_note_mutation(slot, DOMF_DIRTY_TEXT);
    g_dom.text_version++;
    if (dom_validity_struct_matters(g_dom.parent[slot], 0)) g_dom_validity_gen++;
}

/* ============================================================================
 * Structure
 * ============================================================================ */

void dom_link_before(NodeId parent, NodeId child, NodeId ref) {
    uint32_t p = dom_slot(parent), c = dom_slot(child);
    uint32_t r = dom_valid(ref) ? dom_slot(ref) : 0;
    if (r && g_dom.parent[r] != p) r = 0;
    /* A root that is linked under a parent stops being a tree root. */
    g_dom.parent[c] = p;
    if (!r) {
        g_dom.prev[c] = g_dom.last[p];
        g_dom.next[c] = 0;
        if (g_dom.last[p]) g_dom.next[g_dom.last[p]] = c;
        else g_dom.first[p] = c;
        g_dom.last[p] = c;
    } else {
        g_dom.next[c] = r;
        g_dom.prev[c] = g_dom.prev[r];
        if (g_dom.prev[r]) g_dom.next[g_dom.prev[r]] = c;
        else g_dom.first[p] = c;
        g_dom.prev[r] = c;
    }
    g_dom.structure_version++;
    dom_validity_struct_note(p, c, true);
    dom_named_note(c);
    dom_note_connected_change(p);
    if (g_dom_ranges_live) {
        /* (live ranges after it move on: DOM 4.2.3 "insert" step 7) */
        uint32_t i = 0;
        for (uint32_t x = g_dom.prev[c]; x; x = g_dom.prev[x]) i++;
        dom_range_inserted(parent, i, 1);
    }
}

void dom_link_append(NodeId parent, NodeId child) {
    dom_link_before(parent, child, DOM_NULL);
}

void (*g_dom_pre_remove)(NodeId child);

void dom_unlink(NodeId child) {
    if (!dom_valid(child)) return;
    uint32_t c = dom_slot(child), p = g_dom.parent[c];
    if (!p) return;
    if (g_dom_pre_remove) g_dom_pre_remove(child);
    dom_note_connected_change(p);
    if (g_dom.state[c] & DOM_ST_FOCUS_WITHIN) {
        /* (the focus in what goes: it and :focus-within off, from it out to the root) */
        const uint16_t fb = DOM_ST_FOCUS | DOM_ST_FOCUS_VISIBLE | DOM_ST_FOCUS_WITHIN;
        for (uint32_t x = c; x; x = dom_next_in_subtree(x, c)) if (g_dom.state[x] & fb) { g_dom.state[x] &= (uint16_t)~fb; dom_mark_dirty(dom_id_of(x), DOMF_DIRTY_ATTR); }
        for (uint32_t a = p; a; a = g_dom.parent[a] ? g_dom.parent[a] : g_dom.host[a])
            if (g_dom.state[a] & DOM_ST_FOCUS_WITHIN) { g_dom.state[a] &= (uint16_t)~DOM_ST_FOCUS_WITHIN; dom_mark_dirty(dom_id_of(a), DOMF_DIRTY_ATTR); }
    }
    if (g_dom.state[c] & DOM_ST_HOVER) {
        /* (the hovered element going: :hover off it and what held it, till the pointer moves again) */
        for (uint32_t x = c; x; x = dom_next_in_subtree(x, c)) if (g_dom.state[x] & DOM_ST_HOVER) { g_dom.state[x] &= (uint16_t)~DOM_ST_HOVER; dom_mark_dirty(dom_id_of(x), DOMF_DIRTY_ATTR); }
        for (uint32_t a = p; a; a = g_dom.parent[a] ? g_dom.parent[a] : g_dom.host[a])
            if (g_dom.state[a] & DOM_ST_HOVER) { g_dom.state[a] &= (uint16_t)~DOM_ST_HOVER; dom_mark_dirty(dom_id_of(a), DOMF_DIRTY_ATTR); }
    }
    uint32_t index = 0;
    extern bool dom_range_removal_matters(NodeId parent, NodeId node);
    bool rng_ = g_dom_ranges_live && dom_range_removal_matters(dom_id_of(p), child);
    if (rng_)
        for (uint32_t x = g_dom.prev[c]; x; x = g_dom.prev[x]) index++;
    if (g_dom.prev[c]) g_dom.next[g_dom.prev[c]] = g_dom.next[c];
    else g_dom.first[p] = g_dom.next[c];
    if (g_dom.next[c]) g_dom.prev[g_dom.next[c]] = g_dom.prev[c];
    else g_dom.last[p] = g_dom.prev[c];
    g_dom.parent[c] = g_dom.next[c] = g_dom.prev[c] = 0;
    g_dom.structure_version++;
    dom_validity_struct_note(p, c, false);
    dom_named_note(c);
    /* (live ranges in it move out to where it was: DOM 4.2.3 "remove") */
    if (rng_) dom_range_removed(dom_id_of(p), index, child);
}

static void free_subtree_slot(uint32_t root) {
    /* Iterative preorder; collect first, then free (freeing reuses next[]). */
    uint32_t cap = 64, n = 0;
    uint32_t *list = malloc(cap * sizeof(uint32_t));
    uint32_t stack_cap = 16, sp = 0;
    uint32_t *stack = malloc(stack_cap * sizeof(uint32_t));
    stack[sp++] = root;
    while (sp) {
        uint32_t r = stack[--sp];
        for (uint32_t s = r; s; s = dom_next_in_subtree(s, r)) {
            if (n == cap) { cap *= 2; list = realloc(list, cap * sizeof(uint32_t)); }
            list[n++] = s;
            uint32_t extra[2] = { g_dom.shadow[s], g_dom.content[s] };
            for (int k = 0; k < 2; k++) {
                if (!extra[k]) continue;
                if (sp == stack_cap) { stack_cap *= 2; stack = realloc(stack, stack_cap * sizeof(uint32_t)); }
                stack[sp++] = extra[k];
            }
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t s = list[i];
        g_dom.parent[s] = g_dom.first[s] = g_dom.last[s] = g_dom.prev[s] = 0;
        g_dom.host[s] = g_dom.shadow[s] = g_dom.content[s] = 0;
        dom_free_slot(s);
    }
    free(list);
    free(stack);
    g_dom.structure_version++;
    /* (a freed slot's validity is forgotten with it, dom_free_slot: the nodes were out of the tree, their
     * unlinking noted.  CYBER_VALIDITY_FREE=1: every free counts, as before) */
    static int free_env = -1;
    if (free_env < 0) { const char *e = getenv("CYBER_VALIDITY_FREE"); free_env = e && e[0] == '1'; }
    if (free_env) g_dom_validity_gen++;
}

void dom_free_subtree(NodeId root) {
    if (!dom_valid(root)) return;
    dom_unlink(root);
    free_subtree_slot(dom_slot(root));
}

uint32_t dom_subtree_size(NodeId root) {
    if (!dom_valid(root)) return 0;
    uint32_t r = dom_slot(root), n = 0;
    for (uint32_t s = r; s; s = dom_next_in_subtree(s, r)) n++;
    return n;
}

/* ============================================================================
 * Trees
 * ============================================================================ */

uint32_t dom_tree_new(NodeId root) {
    uint32_t t = g_dom.tree_free;
    if (t) {
        g_dom.tree_free = g_dom.trees[t].obj;
    } else {
        if (g_dom.ntrees == g_dom.trees_cap) {
            g_dom.trees_cap *= 2;
            g_dom.trees = realloc(g_dom.trees, g_dom.trees_cap * sizeof(DomTreeRec));
        }
        t = g_dom.ntrees++;
    }
    g_dom.trees[t] = (DomTreeRec){ root, 0, 0 };
    if (dom_valid(root)) g_dom.tree[dom_slot(root)] = t;
    return t;
}

void dom_tree_free(uint32_t t) {
    if (!t) return;
    DomTreeRec *r = &g_dom.trees[t];
    if (dom_valid(r->root) && g_dom.tree[dom_slot(r->root)] == t) g_dom.tree[dom_slot(r->root)] = 0;
    r->root = DOM_NULL;
    r->wrappers = 0;
    r->obj = g_dom.tree_free;      /* free list through obj */
    g_dom.tree_free = t;
}

uint32_t dom_tree_of(NodeId id) {
    if (!dom_valid(id)) return 0;
    uint32_t r = dom_tree_root_slot(dom_slot(id));
    if (!g_dom.tree[r]) dom_tree_new(dom_id_of(r));
    return g_dom.tree[r];
}

/* ============================================================================
 * Dirty bits
 * ============================================================================ */

void dom_mark_dirty(NodeId id, uint16_t bits) {
    if (!dom_valid(id)) return;
    uint32_t s = dom_slot(id);
    g_dom.flags[s] |= bits;
    g_dom.flags[g_dom.owner[s]] |= DOMF_DOC_CHANGED;
    g_dom.dirty_version++;
    for (uint32_t p = g_dom.parent[s] ? g_dom.parent[s] : g_dom.host[s]; p;
         p = g_dom.parent[p] ? g_dom.parent[p] : g_dom.host[p]) {
        if (g_dom.flags[p] & DOMF_DIRTY_DESCENDANT) break;
        g_dom.flags[p] |= DOMF_DIRTY_DESCENDANT;
    }
}

/* (the mirror's own mark, inside its update: the bits and the path to them, no new version, so the
 * update that set them still clears them all when it ends; html_dom.c mir_touch_nested_slots) */
void dom_mark_dirty_quiet(NodeId id, uint16_t bits) {
    if (!dom_valid(id)) return;
    uint32_t s = dom_slot(id);
    g_dom.flags[s] |= bits;
    for (uint32_t p = g_dom.parent[s] ? g_dom.parent[s] : g_dom.host[s]; p;
         p = g_dom.parent[p] ? g_dom.parent[p] : g_dom.host[p]) {
        if (g_dom.flags[p] & DOMF_DIRTY_DESCENDANT) break;
        g_dom.flags[p] |= DOMF_DIRTY_DESCENDANT;
    }
}

void dom_clear_dirty(NodeId root) {
    if (!dom_valid(root)) return;
    uint32_t r = dom_slot(root);
    for (uint32_t s = r; s; ) {
        /* Also below a node with bits of its own: children linked to it may
         * carry bits set while they were detached (unpropagated), and a
         * stale DESCENDANT bit would stop later marks from reaching here. */
        bool down = (g_dom.flags[s] & DOMF_DIRTY_MASK) != 0;
        g_dom.flags[s] &= (uint16_t)~DOMF_DIRTY_MASK;
        if (g_dom.shadow[s]) dom_clear_dirty(dom_id_of(g_dom.shadow[s]));
        if (down && g_dom.first[s]) { s = g_dom.first[s]; continue; }
        while (s && s != r && !g_dom.next[s]) s = g_dom.parent[s];
        if (!s || s == r) break;
        s = g_dom.next[s];
    }
}

/* ============================================================================
 * Id index: atom -> slots, append-only per atom, validated by readers
 * ============================================================================ */

typedef struct IdBucket { CssAtom atom; uint32_t n, cap; uint32_t *slots; } IdBucket;
static IdBucket *g_idx;
static uint32_t g_idx_cap, g_idx_used;

static IdBucket *id_bucket(CssAtom a, bool create) {
    if (!g_idx_cap) {
        if (!create) return NULL;
        g_idx_cap = 1024;
        g_idx = calloc(g_idx_cap, sizeof(IdBucket));
    }
    if (create && (g_idx_used + 1) * 2 > g_idx_cap) {
        uint32_t cap = g_idx_cap * 2;
        IdBucket *nb = calloc(cap, sizeof(IdBucket));
        for (uint32_t i = 0; i < g_idx_cap; i++) {
            if (!g_idx[i].atom) continue;
            uint32_t j = (g_idx[i].atom * 2654435761u) & (cap - 1);
            while (nb[j].atom) j = (j + 1) & (cap - 1);
            nb[j] = g_idx[i];
        }
        free(g_idx);
        g_idx = nb;
        g_idx_cap = cap;
    }
    uint32_t j = (a * 2654435761u) & (g_idx_cap - 1);
    while (g_idx[j].atom) {
        if (g_idx[j].atom == a) return &g_idx[j];
        j = (j + 1) & (g_idx_cap - 1);
    }
    if (!create) return NULL;
    g_idx[j].atom = a;
    g_idx_used++;
    return &g_idx[j];
}

void dom_id_index_note(uint32_t s) {
    CssAtom a = g_dom.id_atom[s];
    if (!a) return;
    IdBucket *b = id_bucket(a, true);
    for (uint32_t i = 0; i < b->n; i++) if (b->slots[i] == s) return;
    /* Drop entries that no longer carry this id before growing. */
    if (b->n == b->cap) {
        uint32_t w = 0;
        for (uint32_t i = 0; i < b->n; i++) {
            uint32_t x = b->slots[i];
            if (x < g_dom.count && g_dom.kind[x] != DOM_K_FREE && g_dom.id_atom[x] == a) b->slots[w++] = x;
        }
        b->n = w;
        if (b->n == b->cap) {
            b->cap = b->cap ? b->cap * 2 : 2;
            b->slots = realloc(b->slots, b->cap * sizeof(uint32_t));
        }
    }
    b->slots[b->n++] = s;
}

const uint32_t *dom_id_index_lookup(CssAtom a, uint32_t *n) {
    IdBucket *b = a ? id_bucket(a, false) : NULL;
    *n = b ? b->n : 0;
    return b ? b->slots : NULL;
}

extern NodeId g_dom_document;

void dom_note_connected_change(uint32_t s) {
    dom_note_mutation(s, DOMF_DIRTY_CHILDREN);
}

void dom_note_mutation(uint32_t s, uint16_t bits) {
    /* Every mutation passes here with the node whose content changed (the
     * parent for (un)linking): mark it dirty, so the snapshot and the
     * layout mirror (html_dom.c), which keep clean subtrees, see it. */
    if (s && g_dom.kind[s] != DOM_K_FREE) dom_mark_dirty(dom_id_of(s), bits);
    /* (content changed: a dir=auto element over it may change direction; restyled) */
    if (s && g_dom.kind[s] != DOM_K_FREE && !(bits & DOMF_DIRTY_ATTR)) {
        /* (the name's atom once: by string, each ancestor of each node a parse put in looked it up) */
        static CssAtom dir_atom;
        if (!dir_atom) dir_atom = css_atom_intern("dir", 3);
        for (uint32_t p = s; p; p = g_dom.parent[p]) {
            if (g_dom.kind[p] != DOM_K_ELEMENT || !g_dom.attrs[p].n) continue;
            const char *d = dom_get_attr(dom_id_of(p), dir_atom, NULL);
            if (!d) continue;
            if (strcasecmp(d, "auto")) break;
            dom_mark_dirty(dom_id_of(p), DOMF_DIRTY_ATTR);
        }
    }
    if (!s || !g_dom_document || !dom_valid(g_dom_document)) return;
    if (dom_tree_root_slot(s) == dom_slot(g_dom_document)) g_dom.connected_version++;
}

/* ============================================================================
 * Engine snapshot (dom_store_snap_take / _restore)
 * ============================================================================ */

typedef struct {
    uint32_t s;
    uint8_t kind, gen, ncls, top;
    uint16_t flags, state, realm;
    CssAtom tag, id_atom;
    uint32_t parent, first, last, next, prev, host, shadow, content, owner, tree, wrapper, wrap_idx;
    uint32_t ns, prefix, lname, order;
    DomCls4 cls;
    uint64_t cls_bloom;
} DomSnapNode;

static struct {
    bool have;
    DomSnapNode *node;
    uint32_t n;
    DomTreeRec *trees;
    uint32_t ntrees, tree_free;
} g_dsnap;

bool dom_store_snap_take(void) {
    free(g_dsnap.node);
    free(g_dsnap.trees);
    memset(&g_dsnap, 0, sizeof g_dsnap);
    uint32_t n = 0;
    for (uint32_t s = 1; s < g_dom.count; s++) {
        if (g_dom.kind[s] == DOM_K_FREE) continue;
        /* (what lives outside the arrays is not kept) */
        if (g_dom.text[s].s || g_dom.attrs[s].a || g_dom.attrs[s].n || g_dom.cls_more[s]) return false;
        n++;
    }
    g_dsnap.node = (DomSnapNode *)calloc(n ? n : 1, sizeof(DomSnapNode));
    g_dsnap.trees = (DomTreeRec *)malloc((g_dom.ntrees ? g_dom.ntrees : 1) * sizeof(DomTreeRec));
    if (!g_dsnap.node || !g_dsnap.trees) return false;
    for (uint32_t s = 1; s < g_dom.count; s++) {
        if (g_dom.kind[s] == DOM_K_FREE) continue;
        DomSnapNode *d = &g_dsnap.node[g_dsnap.n++];
        d->s = s;
        d->kind = g_dom.kind[s]; d->gen = g_dom.gen[s]; d->ncls = g_dom.ncls[s];
        d->top = s < g_dom_top_cap ? g_dom_top[s] : 0;
        d->flags = g_dom.flags[s]; d->state = g_dom.state[s]; d->realm = g_dom.realm[s];
        d->tag = g_dom.tag[s]; d->id_atom = g_dom.id_atom[s];
        d->parent = g_dom.parent[s]; d->first = g_dom.first[s]; d->last = g_dom.last[s];
        d->next = g_dom.next[s]; d->prev = g_dom.prev[s];
        d->host = g_dom.host[s]; d->shadow = g_dom.shadow[s]; d->content = g_dom.content[s];
        d->owner = g_dom.owner[s]; d->tree = g_dom.tree[s];
        d->wrapper = g_dom.wrapper[s]; d->wrap_idx = g_dom.wrap_idx[s];
        d->ns = g_dom.ns[s]; d->prefix = g_dom.prefix[s]; d->lname = g_dom.lname[s]; d->order = g_dom.order[s];
        d->cls = g_dom.cls[s]; d->cls_bloom = g_dom.cls_bloom[s];
    }
    memcpy(g_dsnap.trees, g_dom.trees, g_dom.ntrees * sizeof(DomTreeRec));
    g_dsnap.ntrees = g_dom.ntrees;
    g_dsnap.tree_free = g_dom.tree_free;
    g_dsnap.have = true;
    return true;
}

void dom_store_snap_restore(void) {
    if (!g_dsnap.have) return;
    for (uint32_t k = 0; k < g_dsnap.n; k++) {
        const DomSnapNode *d = &g_dsnap.node[k];
        uint32_t s = d->s;
        /* (a slot of the snapshot's is below the count: the count never falls) */
        if (s >= g_dom.count) { store_grow(s + 1); while (g_dom.count <= s) { g_dom.kind[g_dom.count] = DOM_K_FREE; g_dom.count++; } }
        g_dom.kind[s] = d->kind; g_dom.gen[s] = d->gen; g_dom.ncls[s] = d->ncls;
        if (s < g_dom_top_cap) g_dom_top[s] = d->top;
        else if (d->top) dom_top_state_set(s, d->top, true);
        g_dom.flags[s] = d->flags; g_dom.state[s] = d->state; g_dom.realm[s] = d->realm;
        g_dom.tag[s] = d->tag; g_dom.id_atom[s] = d->id_atom;
        if (d->kind == DOM_K_ELEMENT) dom_note_perm_tag(d->tag);
        g_dom.parent[s] = d->parent; g_dom.first[s] = d->first; g_dom.last[s] = d->last;
        g_dom.next[s] = d->next; g_dom.prev[s] = d->prev;
        g_dom.host[s] = d->host; g_dom.shadow[s] = d->shadow; g_dom.content[s] = d->content;
        g_dom.owner[s] = d->owner; g_dom.tree[s] = d->tree;
        g_dom.wrapper[s] = d->wrapper; g_dom.wrap_idx[s] = d->wrap_idx;
        g_dom.ns[s] = d->ns; g_dom.prefix[s] = d->prefix; g_dom.lname[s] = d->lname; g_dom.order[s] = d->order;
        g_dom.cls[s] = d->cls; g_dom.cls_bloom[s] = d->cls_bloom;
        g_dom.text[s] = (DomStr){ NULL, 0, 0 };
        g_dom.attrs[s] = (DomAttrList){ NULL, 0, 0, 0 };
        g_dom.cls_more[s] = NULL;
    }
    if (g_dom.trees_cap < g_dsnap.ntrees) {
        uint32_t cap = g_dom.trees_cap ? g_dom.trees_cap : 64;
        while (cap < g_dsnap.ntrees) cap *= 2;
        DomTreeRec *t = (DomTreeRec *)realloc(g_dom.trees, cap * sizeof(DomTreeRec));
        if (!t) abort();
        memset(t + g_dom.trees_cap, 0, (cap - g_dom.trees_cap) * sizeof(DomTreeRec));
        g_dom.trees = t;
        g_dom.trees_cap = cap;
    }
    memcpy(g_dom.trees, g_dsnap.trees, g_dsnap.ntrees * sizeof(DomTreeRec));
    g_dom.ntrees = g_dsnap.ntrees;
    g_dom.tree_free = g_dsnap.tree_free;
    /* (the free list again, as dom_store_reset leaves it: the highest slot first) */
    g_dom.free_head = 0;
    g_dom.live = 0;
    for (uint32_t s = 1; s < g_dom.count; s++) {
        if (g_dom.kind[s] != DOM_K_FREE) { g_dom.live++; continue; }
        g_dom.next[s] = g_dom.free_head;
        g_dom.free_head = s;
    }
    /* (versions only go up: what keys on them sees a change) */
    g_dom.structure_version++;
    g_dom_validity_gen++;
    g_dom.dirty_version++;
    g_dom.attr_version++;
    g_dom.text_version++;
    g_dom.class_version++;
    g_dom.connected_version++;
}
