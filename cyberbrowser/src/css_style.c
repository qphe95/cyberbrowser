/*
 * Compiled style matching.  See css_style.h and PARALLEL_STYLE_LAYOUT.md.
 */
#include "css_style.h"
#include "job_system.h"
#include "css_selector_internal.h"
#include "dom_query.h"
#include "preorder_compaction_array.h"

#include <ctype.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "ascii_case.h"

/* ============================================================================
 * Atom table: open addressing, lock-free insert (CAS on an empty slot),
 * capacity reserved while no other thread interns.
 * ============================================================================ */

typedef struct AtomRec {
    uint32_t hash;
    uint32_t len;
    CssAtom id;
    char s[];
} AtomRec;

static _Atomic(AtomRec *) *g_atom_slots;
static uint32_t g_atom_mask;
static AtomRec **g_atom_by_id;
static uint32_t g_atom_by_id_cap;
static _Atomic uint32_t g_atom_next_id = 2;
static _Atomic uint32_t g_atom_used;

static uint32_t atom_hash(const char *s, size_t len)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}

static void atom_table_init(uint32_t cap)
{
    g_atom_slots = calloc(cap, sizeof(*g_atom_slots));
    g_atom_mask = cap - 1;
    g_atom_by_id_cap = cap;
    g_atom_by_id = calloc(cap, sizeof(AtomRec *));
}

void css_atom_reserve(size_t extra)
{
    if (!g_atom_slots) atom_table_init(1u << 14);
    uint32_t used = atomic_load_explicit(&g_atom_used, memory_order_relaxed);
    uint32_t next = atomic_load_explicit(&g_atom_next_id, memory_order_relaxed);
    size_t need = ((size_t)used + extra) * 2;
    if (need > (size_t)g_atom_mask + 1) {
        uint32_t cap = (g_atom_mask + 1) * 2;
        while (cap < need) cap *= 2;
        _Atomic(AtomRec *) *slots = calloc(cap, sizeof(*slots));
        for (uint32_t i = 0; i <= g_atom_mask; i++) {
            AtomRec *r = atomic_load_explicit(&g_atom_slots[i], memory_order_relaxed);
            if (!r) continue;
            uint32_t j = r->hash & (cap - 1);
            while (atomic_load_explicit(&slots[j], memory_order_relaxed)) j = (j + 1) & (cap - 1);
            atomic_store_explicit(&slots[j], r, memory_order_relaxed);
        }
        free((void *)g_atom_slots);
        g_atom_slots = slots;
        g_atom_mask = cap - 1;
    }
    if ((size_t)next + extra >= g_atom_by_id_cap) {
        uint32_t cap = g_atom_by_id_cap * 2;
        while ((size_t)cap <= (size_t)next + extra) cap *= 2;
        AtomRec **by = calloc(cap, sizeof(AtomRec *));
        memcpy(by, g_atom_by_id, g_atom_by_id_cap * sizeof(AtomRec *));
        free(g_atom_by_id);
        g_atom_by_id = by;
        g_atom_by_id_cap = cap;
    }
    atomic_thread_fence(memory_order_release);
}

static CssAtom atom_lookup_lower(const char *low, size_t len, uint32_t h, bool insert)
{
    uint32_t i = h & g_atom_mask;
    AtomRec *mine = NULL;
    for (uint32_t probes = 0; probes <= g_atom_mask; probes++) {
        AtomRec *r = atomic_load_explicit(&g_atom_slots[i], memory_order_acquire);
        if (!r) {
            if (!insert) return CSS_ATOM_NONE;
            if (!mine) {
                mine = malloc(sizeof(AtomRec) + len + 1);
                mine->hash = h;
                mine->len = (uint32_t)len;
                memcpy(mine->s, low, len);
                mine->s[len] = '\0';
                mine->id = atomic_fetch_add_explicit(&g_atom_next_id, 1, memory_order_relaxed);
            }
            AtomRec *expected = NULL;
            if (atomic_compare_exchange_strong_explicit(&g_atom_slots[i], &expected, mine,
                                                        memory_order_acq_rel,
                                                        memory_order_acquire)) {
                if (mine->id < g_atom_by_id_cap) g_atom_by_id[mine->id] = mine;
                atomic_fetch_add_explicit(&g_atom_used, 1, memory_order_relaxed);
                return mine->id;
            }
            r = expected;
        }
        if (r->hash == h && r->len == len && memcmp(r->s, low, len) == 0) {
            free(mine);   /* lost a race to an equal string: its id gap is harmless */
            return r->id;
        }
        i = (i + 1) & g_atom_mask;
    }
    free(mine);
    return CSS_ATOM_NONE;   /* table full: callers reserve, so this does not happen */
}

static CssAtom atom_get(const char *s, size_t len, bool insert)
{
    if (len == 0) return CSS_ATOM_EMPTY;
    if (!g_atom_slots) css_atom_reserve(0);
    char stack[256];
    char *low = len <= sizeof(stack) ? stack : malloc(len);
    for (size_t i = 0; i < len; i++) low[i] = (char)tolower((unsigned char)s[i]);
    CssAtom a = atom_lookup_lower(low, len, atom_hash(low, len), insert);
    if (low != stack) free(low);
    return a;
}

CssAtom css_atom_intern(const char *s, size_t len) { return atom_get(s, len, true); }
CssAtom css_atom_find(const char *s, size_t len) { return atom_get(s, len, false); }

const char *css_atom_str(CssAtom a)
{
    if (a == CSS_ATOM_EMPTY) return "";
    if (a < g_atom_by_id_cap && g_atom_by_id && g_atom_by_id[a]) return g_atom_by_id[a]->s;
    return "";
}

size_t css_atom_count(void) { return atomic_load(&g_atom_next_id); }

static CssAtom atom_cstr(const char *s) { return css_atom_intern(s, strlen(s)); }

/* ============================================================================
 * Growable arrays (build time only)
 * ============================================================================ */

#define VEC(T) struct { T *v; size_t n, cap; }
typedef VEC(int32_t) I32Vec;
#define VEC_PUSH(vec, x) do { \
    if ((vec).n == (vec).cap) { \
        (vec).cap = (vec).cap ? (vec).cap * 2 : 16; \
        (vec).v = realloc((vec).v, (vec).cap * sizeof(*(vec).v)); \
    } \
    (vec).v[(vec).n++] = (x); \
} while (0)
/* Shrink a vector to its length (when the build is over). */
#define VEC_FIT(vec) do { \
    if ((vec).n && (vec).n < (vec).cap) { \
        void *fit_ = realloc((vec).v, (vec).n * sizeof(*(vec).v)); \
        if (fit_) { (vec).v = fit_; (vec).cap = (vec).n; } \
    } \
} while (0)

/* ============================================================================
 * Per-document element features
 * ============================================================================ */

enum { DF_LINK = 1, DF_HAS_CHILD = 2, DF_SHADOW = 4, DF_VISITED = 8 };   /* (DF_VISITED: a link to the document itself) */   /* (DF_SHADOW: in the shadow tree of a host that is no custom element) */

struct CssStyleDoc {
    int count;
    int ns_flags;            /* (what g_css_attr_any_ns and g_css_type_ns were when it was built) */
    uint8_t *is_elem;
    uint8_t *flags;
    uint32_t *state;      /* dom_element_state */
    CssAtom *tag, *id;
    uint32_t *cls_off; uint16_t *cls_n;
    uint32_t *attr_off; uint16_t *attr_n;
    CssAtom *pool;
    const char **pool_val;   /* attribute value per pool entry (NULL for classes) */
    uint32_t pool_n, pool_cap;
    uint32_t pool_live;      /* entries still referenced (the rest: replaced features) */
    int32_t *parent;
    int32_t *pos_first, *pos_last, *type_first, *type_last;
    int32_t *prev_elem;   /* previous element sibling, -1 = none */
    int32_t *next_elem;   /* next element sibling, -1 = none */
    int32_t *sub_end;     /* one past the last descendant's rank (its tree-order position, rank[]) */
    int32_t *rank;        /* the node's position in tree order (-1: not in the tree) */
    int32_t *ord;         /* the node at each position (n_ord of them) */
    int n_ord;
    uint64_t pass;        /* the style pass that has it (has_match's memo) */
    uint32_t *store_id;   /* the node's NodeId (a later build reuses its features by it) */
};

static const char *node_attr(HtmlNode *node, const char *name)
{
    for (HtmlAttribute *a = node->attributes; a; a = a->next)
        if (strcasecmp(a->name, name) == 0) return a->value;
    return NULL;
}

static void sd_pool_push(CssStyleDoc *d, CssAtom a, const char *v)
{
    if (d->pool_n == d->pool_cap) {
        uint32_t nc = d->pool_cap ? d->pool_cap * 2 : 1024;
        d->pool = realloc(d->pool, nc * sizeof(CssAtom));
        d->pool_val = realloc((void *)d->pool_val, nc * sizeof(const char *));
        d->pool_cap = nc;
    }
    d->pool[d->pool_n] = a;
    d->pool_val[d->pool_n] = v;
    d->pool_n++;
}

/* Atoms an element's features may intern (css_atom_reserve). */
/* Upper bound on the atoms compiling a selector interns: each is a name, a value or a nested selector's text, so at
 * most one per run of name characters or quoted string, doubled for forms made from one (lowered, prefixed).
 * (Was half the text's length: YouTube's long class names reserved a 16 MB table plus an 8 MB id index.) */
size_t css_sel_atom_estimate(const char *s);
static size_t sel_atom_estimate(const char *s) { return css_sel_atom_estimate(s); }
size_t css_sel_atom_estimate(const char *s)
{
    size_t runs = 0;
    bool in = false;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        bool nm = isalnum(c) || c == '-' || c == '_' || c == '\\' || c >= 0x80;
        if ((nm && !in) || c == '"' || c == '\'') runs++;
        in = nm;
    }
    return 2 * runs + 2;
}

/* Upper bound on the atoms sd_element_features interns for node: tag, id, the namespace name, each attribute's name
 * (and its *| form) and each class token.  (Was 2 + half of every attribute value's length: an SVG path's d= or a
 * long style= reserved thousands, and YouTube's atom table reached 24 MB.) */
static size_t sd_atom_estimate(HtmlNode *node)
{
    size_t est = 4;
    for (HtmlAttribute *a = node->attributes; a; a = a->next) {
        est += 2;
        if (a->name && a->value && strcasecmp(a->name, "class") == 0) {
            bool in = false;
            for (const char *p = a->value; *p; p++) {
                bool sp = css_sel_is_space(*p);
                if (!sp && !in) est++;
                in = !sp;
            }
        }
    }
    return est;
}

/* Tag, id, link flag, class tokens and attributes of element i (appended
 * to the pool). */
static void sd_element_features(CssStyleDoc *d, HtmlNode *node, int i)
{
    d->tag[i] = atom_cstr(node->tag_name);
    const char *id = node_attr(node, "id");
    d->id[i] = id ? atom_cstr(id) : CSS_ATOM_NONE;
    d->state[i] = dom_element_state(node->store_id);
    d->flags[i] &= (uint8_t)~(DF_LINK | DF_SHADOW | DF_VISITED);
    if (node->store_id) {
        NodeId r = node->store_id;
        while (dom_parent(r)) r = dom_parent(r);
        uint32_t h = r != node->store_id && (dom_flags(r) & DOMF_SHADOW_ROOT) ? g_dom.host[dom_slot(r)] : 0;
        if (h) d->flags[i] |= DF_SHADOW;
    }
    if ((strcasecmp(node->tag_name, "a") == 0 || strcasecmp(node->tag_name, "area") == 0) &&
        node_attr(node, "href")) {
        d->flags[i] |= DF_LINK;
        const char *hv = node_attr(node, "href");
        while (*hv == ' ' || *hv == '\t' || *hv == '\n') hv++;
        if (!*hv) d->flags[i] |= DF_VISITED;
    }
    /* Class tokens of the first class attribute (the legacy lookup). */
    d->cls_off[i] = d->pool_n;
    const char *cls = node_attr(node, "class");
    if (cls) {
        const char *p = cls;
        while (*p) {
            while (*p && css_sel_is_space(*p)) p++;
            if (!*p) break;
            const char *st = p;
            while (*p && !css_sel_is_space(*p)) p++;
            sd_pool_push(d, css_atom_intern(st, (size_t)(p - st)), NULL);
        }
    }
    d->cls_n[i] = (uint16_t)(d->pool_n - d->cls_off[i]);
    d->attr_off[i] = d->pool_n;
    for (HtmlAttribute *a = node->attributes; a; a = a->next)
        sd_pool_push(d, atom_cstr(a->name), a->value ? a->value : "");
    /* (for a type's namespace: the element's, as its URI) */
    if (g_css_type_ns) {
        uint32_t ns = dom_ns(node->store_id);
        const char *u = ns == DOM_NS_HTML ? "http://www.w3.org/1999/xhtml" : ns == DOM_NS_NULL ? "" : dom_ns_uri(ns);
        sd_pool_push(d, atom_cstr("-cb-ns"), u ? u : "");
    }
    /* (for [*|name]: each one by its local name, in any namespace) */
    if (g_css_attr_any_ns)
        for (HtmlAttribute *a = node->attributes; a; a = a->next) {
            const char *nm = a->name ? a->name : "";
            const char *c = strchr(nm, ':');
            if (c && !strncmp(nm, "xmlns", 5)) continue;
            char t[96];
            snprintf(t, sizeof t, "*|%s", c ? c + 1 : nm);
            sd_pool_push(d, atom_cstr(t), a->value ? a->value : "");
        }
    d->attr_n[i] = (uint16_t)(d->pool_n - d->attr_off[i]);
    d->pool_live += d->cls_n[i] + d->attr_n[i];
}

/* Index of element `id` in `old` through the table built for it, or -1. */
static int sd_old_index(const uint32_t *keys, const int32_t *vals, uint32_t mask, uint32_t id)
{
    if (!keys || !id) return -1;
    for (uint32_t h = (id * 2654435761u) & mask;; h = (h + 1) & mask) {
        if (keys[h] == id) return vals[h];
        if (!keys[h]) return -1;
    }
}

/* Build the features of `doc`.  With `old` (an earlier build of the same
 * document, current as of attribute generation `old_gen`), elements whose
 * attributes have not changed since take their features from it by store
 * id instead of interning them again: after nodes are added or moved, only
 * the tree arrays need computing afresh.  The new build takes over old's
 * feature pool when not too much of it is garbage (the elements it copies
 * keep their entries where they are). */
/* Tree order over the links (the mirror's indices stay put as nodes come and go: html_dom.c mir_stable_on), and
 * each node's subtree as the positions up to sub_end. */
static void sd_order(CssStyleDoc *d, HtmlDocument *doc, int n)
{
    PreOrderCompactionArray *a = &doc->array;
    int r = 0;
    for (int i = 0; i < n; i++) d->rank[i] = -1;
    for (int i = a->first_root; i >= 0 && i < n && r < n; i = po_array_preorder_next(a, i)) {
        d->rank[i] = r;
        d->ord[r++] = i;
    }
    d->n_ord = r;
    for (int i = 0; i < n; i++) d->sub_end[i] = d->rank[i] + 1;
    for (int k = r - 1; k >= 0; k--) {
        int i = d->ord[k], p = d->parent[i];
        if (p >= 0 && d->rank[p] >= 0 && d->rank[p] < k && d->sub_end[i] > d->sub_end[p]) d->sub_end[p] = d->sub_end[i];
    }
}

static CssStyleDoc *styledoc_build(HtmlDocument *doc, CssStyleDoc *old, uint32_t old_gen, uint32_t *copied)
{
    CssStyleDoc *d = calloc(1, sizeof(*d));
    int n = (int)po_array_count(&doc->array);
    d->count = n;
    d->is_elem = calloc((size_t)n + 1, 1);
    d->flags = calloc((size_t)n + 1, 1);
    d->state = calloc((size_t)n + 1, sizeof(uint32_t));
    d->tag = calloc((size_t)n + 1, sizeof(CssAtom));
    d->id = calloc((size_t)n + 1, sizeof(CssAtom));
    d->cls_off = calloc((size_t)n + 1, sizeof(uint32_t));
    d->cls_n = calloc((size_t)n + 1, sizeof(uint16_t));
    d->attr_off = calloc((size_t)n + 1, sizeof(uint32_t));
    d->attr_n = calloc((size_t)n + 1, sizeof(uint16_t));
    d->parent = malloc(((size_t)n + 1) * sizeof(int32_t));
    d->pos_first = calloc((size_t)n + 1, sizeof(int32_t));
    d->prev_elem = malloc(((size_t)n + 1) * sizeof(int32_t));
    d->next_elem = malloc(((size_t)n + 1) * sizeof(int32_t));
    d->sub_end = malloc(((size_t)n + 1) * sizeof(int32_t));
    d->rank = malloc(((size_t)n + 1) * sizeof(int32_t));
    d->ord = malloc(((size_t)n + 1) * sizeof(int32_t));
    for (int i = 0; i <= n; i++) { d->prev_elem[i] = -1; d->next_elem[i] = -1; d->sub_end[i] = 0; }
    d->pos_last = calloc((size_t)n + 1, sizeof(int32_t));
    d->type_first = calloc((size_t)n + 1, sizeof(int32_t));
    d->type_last = calloc((size_t)n + 1, sizeof(int32_t));
    d->store_id = calloc((size_t)n + 1, sizeof(uint32_t));

    /* The old build's elements by store id. */
    uint32_t *okeys = NULL, omask = 0;
    int32_t *ovals = NULL;
    /* (namespace entries wanted since: none of old's features stand) */
    d->ns_flags = g_css_attr_any_ns | (g_css_type_ns << 1);
    if (old && old->store_id && old->ns_flags == d->ns_flags) {
        uint32_t cap = 64;
        while (cap < (uint32_t)old->count * 2u) cap *= 2;
        okeys = calloc(cap, sizeof(uint32_t));
        ovals = malloc(cap * sizeof(int32_t));
        if (okeys && ovals) {
            omask = cap - 1;
            for (int j = 0; j < old->count; j++) {
                uint32_t id = old->store_id[j];
                if (!id || !old->is_elem[j]) continue;
                uint32_t h = (id * 2654435761u) & omask;
                while (okeys[h] && okeys[h] != id) h = (h + 1) & omask;
                okeys[h] = id;
                ovals[h] = j;
            }
        } else {
            free(okeys); free(ovals);
            okeys = NULL; ovals = NULL;
        }
    }

    /* (the nodes and their links read in place: these loops visit every
     * node of the document) */
#define SD_NODE(i) ((HtmlNode *)(doc->array.buffer + (size_t)(i) * doc->array.node_size))
    /* Each element's index in old (-1: none, or its attributes changed). */
    int32_t *oj = okeys ? malloc(((size_t)n + 1) * sizeof(int32_t)) : NULL;
    if (!oj && okeys) { free(okeys); free(ovals); okeys = NULL; ovals = NULL; }
    /* Worst case: every attribute and class token becomes a new atom. */
    size_t est = 64;
    for (int i = 0; i < n; i++) {
        HtmlNode *node = SD_NODE(i);
        if (oj) oj[i] = -1;
        if (node->array_node.state != PO_ARRAY_NODE_ACTIVE || node->type != HTML_NODE_ELEMENT) continue;
        if (oj && node->attr_gen <= old_gen) oj[i] = sd_old_index(okeys, ovals, omask, node->store_id);
        if (oj && oj[i] >= 0) continue;
        est += sd_atom_estimate(node);
    }
    css_atom_reserve(est);
    /* Old's pool, unless most of it is garbage. */
    bool take = oj && old->pool_n <= 2 * old->pool_live + 65536;
    if (take) {
        d->pool = old->pool;
        d->pool_val = old->pool_val;
        d->pool_n = old->pool_n;
        d->pool_cap = old->pool_cap;
        old->pool = NULL;
        old->pool_val = NULL;
        old->pool_n = old->pool_cap = 0;
    }

    uint32_t reused = 0;
    for (int i = 0; i < n; i++) {
        HtmlNode *node = SD_NODE(i);
        /* (deleted, its index kept until the array is compacted: no node) */
        if (node->array_node.state != PO_ARRAY_NODE_ACTIVE) { d->parent[i] = -1; continue; }
        d->parent[i] = node->array_node.parent;
        /* (a node assigned to a slot is that slot's child only for rendering: for selectors, its host's) */
        while (d->parent[i] >= 0 && node->store_id) {
            HtmlNode *pn = SD_NODE(d->parent[i]);
            if (pn->type != HTML_NODE_ELEMENT || !pn->tag_name || strcmp(pn->tag_name, "slot") || dom_parent(node->store_id) == pn->store_id) break;
            /* (the host it is a child of, when that is above) */
            NodeId dp = dom_parent(node->store_id);
            int a = pn->array_node.parent;
            while (a >= 0 && SD_NODE(a)->store_id != dp) a = SD_NODE(a)->array_node.parent;
            if (a >= 0 && dp) { d->parent[i] = a; break; }
            d->parent[i] = d->parent[d->parent[i]];
        }
        d->store_id[i] = node->store_id;
        if (node->type != HTML_NODE_ELEMENT) continue;
        d->is_elem[i] = 1;
        if (node->array_node.first_child >= 0) d->flags[i] |= DF_HAS_CHILD;
        int j = oj ? oj[i] : -1;
        if (j >= 0) {
            d->tag[i] = old->tag[j];
            d->id[i] = old->id[j];
            d->flags[i] |= old->flags[j] & (DF_LINK | DF_VISITED);
            /* (in a shadow tree now: it may have moved into one since) */
            if (node->store_id) {
                NodeId r_ = node->store_id;
                while (dom_parent(r_)) r_ = dom_parent(r_);
                if (r_ != node->store_id && (dom_flags(r_) & DOMF_SHADOW_ROOT) && g_dom.host[dom_slot(r_)]) d->flags[i] |= DF_SHADOW;
            }
            d->state[i] = old->state[j];
            if (take) {
                d->cls_off[i] = old->cls_off[j];
                d->attr_off[i] = old->attr_off[j];
            } else {
                d->cls_off[i] = d->pool_n;
                for (int k = 0; k < old->cls_n[j]; k++)
                    sd_pool_push(d, old->pool[old->cls_off[j] + k], old->pool_val[old->cls_off[j] + k]);
                d->attr_off[i] = d->pool_n;
                for (int k = 0; k < old->attr_n[j]; k++)
                    sd_pool_push(d, old->pool[old->attr_off[j] + k], old->pool_val[old->attr_off[j] + k]);
            }
            d->cls_n[i] = old->cls_n[j];
            d->attr_n[i] = old->attr_n[j];
            d->pool_live += d->cls_n[i] + d->attr_n[i];
            reused++;
            continue;
        }
        sd_element_features(d, node, i);
    }
    free(oj);
    free(okeys);
    free(ovals);
    if (copied) *copied = reused;

    /* Sibling positions, computed the way css_element_index counts them. */
    /* (a type: the name in its namespace, one other than HTML's apart) */
    CssAtom *tkey = calloc((size_t)n + 1, sizeof(CssAtom));
    for (int i = 0; tkey && i < n; i++) {
        tkey[i] = d->tag[i];
        if (!d->is_elem[i]) continue;
        const HtmlNode *tn_ = SD_NODE(i);
        uint32_t ns_ = tn_ && tn_->store_id ? dom_ns(tn_->store_id) : DOM_NS_HTML;
        if (ns_ != DOM_NS_HTML) {
            char kb_[160];
            int kl_ = snprintf(kb_, sizeof kb_, "%u|%s", (unsigned)ns_, tn_->tag_name ? tn_->tag_name : "");
            if (kl_ > 0 && kl_ < (int)sizeof kb_) tkey[i] = css_atom_intern(kb_, (size_t)kl_);
        }
    }
    #define TKEY(c) (tkey ? tkey[c] : d->tag[c])
    size_t natoms = css_atom_count() + 1;
    int32_t *tcount = calloc(natoms, sizeof(int32_t));
    VEC(int) kids = {0};
    for (int i = 0; i < n; i++) {
        if (d->parent[i] < 0 && d->is_elem[i]) {
            d->pos_first[i] = d->pos_last[i] = d->type_first[i] = d->type_last[i] = 1;
        }
        kids.n = 0;
        if (SD_NODE(i)->array_node.state != PO_ARRAY_NODE_ACTIVE) continue;
        for (int c = SD_NODE(i)->array_node.first_child; c >= 0 && c < n; c = SD_NODE(c)->array_node.next_sibling) {
            if (d->is_elem[c]) VEC_PUSH(kids, c);
        }
        if (kids.n == 0) continue;
        int total = (int)kids.n;
        for (int k = 0; k < total; k++) {
            int c = kids.v[k];
            /* A node is positioned among the children of its own parent. */
            if (d->parent[c] != i) continue;
            d->pos_first[c] = k + 1;
            d->pos_last[c] = total - k;
            if (k > 0 && d->parent[kids.v[k - 1]] == i) {
                d->prev_elem[c] = kids.v[k - 1];
                d->next_elem[kids.v[k - 1]] = c;
            }
        }
        for (int k = 0; k < total; k++) tcount[TKEY(kids.v[k])]++;
        for (int k = 0; k < total; k++) {
            int c = kids.v[k];
            int32_t *cnt = &tcount[TKEY(c)];
            if (d->parent[c] == i) {
                d->type_last[c] = *cnt;     /* remaining same-tag siblings incl. this one */
            }
            (*cnt)--;
        }
        for (int k = 0; k < total; k++) tcount[TKEY(kids.v[k])] = 0;
        for (int k = 0; k < total; k++) {
            int c = kids.v[k];
            int32_t v = ++tcount[TKEY(c)];
            if (d->parent[c] == i) d->type_first[c] = v;
        }
        for (int k = 0; k < total; k++) tcount[TKEY(kids.v[k])] = 0;
    }
    #undef TKEY
    free(tkey);
    free(kids.v);
#undef SD_NODE
    sd_order(d, doc, n);
    free(tcount);
    return d;
}

CssStyleDoc *css_styledoc_build(HtmlDocument *doc)
{
    return styledoc_build(doc, NULL, 0, NULL);
}

void css_styledoc_free(CssStyleDoc *d)
{
    if (!d) return;
    free(d->store_id);
    free(d->is_elem); free(d->flags); free(d->state); free(d->tag); free(d->id);
    free(d->cls_off); free(d->cls_n); free(d->attr_off); free(d->attr_n);
    free(d->pool); free((void *)d->pool_val); free(d->parent);
    free(d->prev_elem); free(d->next_elem); free(d->sub_end); free(d->rank); free(d->ord); free(d->pos_first); free(d->pos_last); free(d->type_first); free(d->type_last);
    free(d);
}

/* The features of the document last asked for, kept while its structure is
 * the same: elements whose attributes changed since are read again (their
 * old pool entries become garbage until the next full build). Everything
 * else (tags, tree positions, siblings, subtree extents) only changes with
 * the structure. */
static struct {
    CssStyleDoc *d;
    uint64_t serial, struct_gen, index_gen;
    uint32_t attr_gen;
    int count;
} g_sdc;
static CssStyleDocStats g_sdc_stats;

static _Atomic uint64_t g_style_pass;

/* (only text changed since d was built: every element at the same index, with the same parent and element
 * siblings -- the indices are in tree order, so a text node replaced by another keeps them all.  Then only the
 * other nodes' links and the elements' has-children bits are read again; a text change built it afresh, copying
 * every element's features, ~0.7 ms a layout on YouTube's watch page.  False: build it.  CYBER_SD_TEXT=0: never) */
static bool sd_text_only(CssStyleDoc *d, HtmlDocument *doc, int n)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_SD_TEXT"); env = !(e && e[0] == '0'); }
    if (!env || !d || d->count != n || !d->store_id) return false;
#define SD_N(i) ((HtmlNode *)(doc->array.buffer + (size_t)(i) * doc->array.node_size))
    for (int i = 0; i < n; i++) {
        HtmlNode *node = SD_N(i);
        if (node->array_node.state != PO_ARRAY_NODE_ACTIVE) {
            if (d->is_elem[i]) return false;
            continue;
        }
        bool el = node->type == HTML_NODE_ELEMENT;
        if (el != (d->is_elem[i] != 0)) return false;
        int p = node->array_node.parent;
        if (p >= n) return false;
        /* (a child of a slot: its parent for selectors is worked out apart) */
        if (p >= 0) { HtmlNode *pn = SD_N(p); if (pn->type == HTML_NODE_ELEMENT && pn->tag_name && !strcmp(pn->tag_name, "slot")) return false; }
        if (!el) continue;
        if (node->store_id != d->store_id[i] || d->parent[i] != p || node->attr_gen > g_sdc.attr_gen) return false;
        int nx = node->array_node.next_sibling;
        while (nx >= 0 && nx < n && SD_N(nx)->type != HTML_NODE_ELEMENT) nx = SD_N(nx)->array_node.next_sibling;
        if (nx >= n || nx != d->next_elem[i]) return false;
        /* (the first element child: the chain from it is checked at it) */
        int fc = node->array_node.first_child;
        while (fc >= 0 && fc < n && SD_N(fc)->type != HTML_NODE_ELEMENT) fc = SD_N(fc)->array_node.next_sibling;
        if (fc >= n || (fc >= 0 && (d->parent[fc] != i || d->prev_elem[fc] != -1))) return false;
    }
    for (int i = 0; i < n; i++) {
        HtmlNode *node = SD_N(i);
        if (node->array_node.state != PO_ARRAY_NODE_ACTIVE) { d->parent[i] = -1; d->store_id[i] = 0; continue; }
        if (node->type == HTML_NODE_ELEMENT) {
            if (node->array_node.first_child >= 0) d->flags[i] |= DF_HAS_CHILD;
            else d->flags[i] &= (uint8_t)~DF_HAS_CHILD;
        } else {
            d->parent[i] = node->array_node.parent;
            d->store_id[i] = node->store_id;
        }
    }
    sd_order(d, doc, n);
#undef SD_N
    return true;
}

/* (element i's shadow flag, as sd_element_features works it out) */
static void sd_shadow_flag(CssStyleDoc *d, HtmlNode *node, int i)
{
    d->flags[i] &= (uint8_t)~DF_SHADOW;
    if (!node->store_id) return;
    NodeId r = node->store_id;
    while (dom_parent(r)) r = dom_parent(r);
    if (r != node->store_id && (dom_flags(r) & DOMF_SHADOW_ROOT) && g_dom.host[dom_slot(r)]) d->flags[i] |= DF_SHADOW;
}

/* (the element children of parent P: positions, element siblings, type positions; as styledoc_build) */
static void sd_kids(CssStyleDoc *d, HtmlDocument *doc, int P, int n, int **kv, int *kcap)
{
#define SDK_N(i) ((HtmlNode *)(doc->array.buffer + (size_t)(i) * doc->array.node_size))
    int k = 0;
    for (int c = SDK_N(P)->array_node.first_child; c >= 0 && c < n; c = SDK_N(c)->array_node.next_sibling) {
        if (!d->is_elem[c] || d->parent[c] != P) continue;
        if (k == *kcap) { int nc = *kcap ? *kcap * 2 : 64; int *nv = realloc(*kv, (size_t)nc * sizeof(int)); if (!nv) return; *kv = nv; *kcap = nc; }
        (*kv)[k++] = c;
    }
    int *v = *kv;
    CssAtom tk_[64], *tk = k <= 64 ? tk_ : malloc((size_t)k * sizeof(CssAtom));
    if (!tk) return;
    for (int a = 0; a < k; a++) {
        int c = v[a];
        d->prev_elem[c] = a > 0 ? v[a - 1] : -1;
        d->next_elem[c] = a + 1 < k ? v[a + 1] : -1;
        d->pos_first[c] = a + 1;
        d->pos_last[c] = k - a;
        tk[a] = d->tag[c];
        const HtmlNode *tn_ = SDK_N(c);
        uint32_t ns_ = tn_->store_id ? dom_ns(tn_->store_id) : DOM_NS_HTML;
        if (ns_ != DOM_NS_HTML) {
            char kb_[160];
            int kl_ = snprintf(kb_, sizeof kb_, "%u|%s", (unsigned)ns_, tn_->tag_name ? tn_->tag_name : "");
            if (kl_ > 0 && kl_ < (int)sizeof kb_) tk[a] = css_atom_intern(kb_, (size_t)kl_);
        }
    }
    if (k <= 64) {
        for (int a = 0; a < k; a++) {
            int before = 0, after = 0;
            for (int b = 0; b < k; b++) if (tk[b] == tk[a]) { if (b <= a) before++; if (b >= a) after++; }
            d->type_first[v[a]] = before;
            d->type_last[v[a]] = after;
        }
    } else {
        size_t natoms = css_atom_count() + 1;
        int32_t *cnt = calloc(natoms, sizeof(int32_t));
        if (cnt) {
            for (int a = 0; a < k; a++) d->type_first[v[a]] = ++cnt[tk[a]];
            for (int a = 0; a < k; a++) cnt[tk[a]] = 0;
            for (int a = k - 1; a >= 0; a--) d->type_last[v[a]] = ++cnt[tk[a]];
            free(cnt);
        }
    }
    if (tk != tk_) free(tk);
#undef SDK_N
}

/* (the cached features brought up to the document after nodes were added, removed or moved, its indices kept:
 * only the parents whose element children changed are worked out again, and the new or changed elements' features
 * read; the tree order is walked again.  Rebuilt whole, each of YouTube's forced layouts after an insertion
 * copied every element's features: ~12% of an append layout.  False (d unchanged or to be dropped): build it.
 * CYBER_STYLEDOC_SPLICE=0: built) */
static bool styledoc_update(CssStyleDoc *d, HtmlDocument *doc, int n, uint32_t seen)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_STYLEDOC_SPLICE"); env = !(e && e[0] == '0'); }
    int on = d->count;
    if (!env || n < on || d->ns_flags != (g_css_attr_any_ns | (g_css_type_ns << 1))) return false;
#define SDU_N(i) ((HtmlNode *)(doc->array.buffer + (size_t)(i) * doc->array.node_size))
    /* (a node under a slot: its selector parent is worked out apart, styledoc_build) */
    for (int i = 0; i < n; i++) {
        HtmlNode *node = SDU_N(i);
        if (node->array_node.state != PO_ARRAY_NODE_ACTIVE) continue;
        int p = node->array_node.parent;
        if (p >= n) return false;
        if (p >= 0) { HtmlNode *pn = SDU_N(p); if (pn->type == HTML_NODE_ELEMENT && pn->tag_name && !strcmp(pn->tag_name, "slot")) return false; }
    }
    if (n > on) {
        size_t m = (size_t)n + 1;
#define SDU_GROW(f, T) do { T *nv_ = realloc(d->f, m * sizeof(T)); if (!nv_) return false; d->f = nv_; } while (0)
        SDU_GROW(is_elem, uint8_t); SDU_GROW(flags, uint8_t); SDU_GROW(state, uint32_t); SDU_GROW(tag, CssAtom); SDU_GROW(id, CssAtom);
        SDU_GROW(cls_off, uint32_t); SDU_GROW(cls_n, uint16_t); SDU_GROW(attr_off, uint32_t); SDU_GROW(attr_n, uint16_t);
        SDU_GROW(parent, int32_t); SDU_GROW(pos_first, int32_t); SDU_GROW(pos_last, int32_t); SDU_GROW(type_first, int32_t);
        SDU_GROW(type_last, int32_t); SDU_GROW(prev_elem, int32_t); SDU_GROW(next_elem, int32_t); SDU_GROW(sub_end, int32_t);
        SDU_GROW(rank, int32_t); SDU_GROW(ord, int32_t); SDU_GROW(store_id, uint32_t);
#undef SDU_GROW
        for (int i = on; i <= n; i++) {
            d->is_elem[i] = 0; d->flags[i] = 0; d->state[i] = 0; d->tag[i] = d->id[i] = 0;
            d->cls_off[i] = d->attr_off[i] = 0; d->cls_n[i] = d->attr_n[i] = 0;
            d->parent[i] = -1; d->pos_first[i] = d->pos_last[i] = d->type_first[i] = d->type_last[i] = 0;
            d->prev_elem[i] = d->next_elem[i] = -1; d->sub_end[i] = 0; d->rank[i] = -1; d->ord[i] = 0; d->store_id[i] = 0;
        }
        d->count = n;
    }
    uint8_t *mark = calloc((size_t)n + 1, 1), *need = calloc((size_t)n + 1, 1);
    if (!mark || !need) { free(mark); free(need); return false; }
    bool moved = false;
#define SDU_CLEAR(i) do { \
        if (d->is_elem[i]) d->pool_live -= d->cls_n[i] + d->attr_n[i]; \
        d->is_elem[i] = 0; d->flags[i] = 0; d->state[i] = 0; d->tag[i] = d->id[i] = 0; d->cls_n[i] = d->attr_n[i] = 0; \
        d->pos_first[i] = d->pos_last[i] = d->type_first[i] = d->type_last[i] = 0; d->prev_elem[i] = d->next_elem[i] = -1; \
    } while (0)
    for (int i = 0; i < n; i++) {
        HtmlNode *node = SDU_N(i);
        bool was = i < on && (d->is_elem[i] || d->parent[i] >= 0 || d->store_id[i]);
        if (node->array_node.state != PO_ARRAY_NODE_ACTIVE) {
            if (was) {
                if (d->parent[i] >= 0) mark[d->parent[i]] = 1;
                SDU_CLEAR(i);
                d->parent[i] = -1;
                d->store_id[i] = 0;
            }
            continue;
        }
        int p = node->array_node.parent;
        bool el = node->type == HTML_NODE_ELEMENT;
        bool fresh = !was || d->store_id[i] != node->store_id || (d->is_elem[i] != 0) != el;
        if (fresh) {
            if (was && d->parent[i] >= 0) mark[d->parent[i]] = 1;
            if (was) SDU_CLEAR(i);
            if (p >= 0) mark[p] = 1;
            if (el) { need[i] = 1; d->is_elem[i] = 1; if (p < 0) d->pos_first[i] = d->pos_last[i] = d->type_first[i] = d->type_last[i] = 1; }
        } else if (d->parent[i] != p) {
            if (d->parent[i] >= 0) mark[d->parent[i]] = 1;
            if (p >= 0) mark[p] = 1;
            moved = true;
            if (el && p < 0) { d->pos_first[i] = d->pos_last[i] = d->type_first[i] = d->type_last[i] = 1; d->prev_elem[i] = d->next_elem[i] = -1; }
        } else if (el) {
            /* (its next element sibling: a node moved among the same parent's children) */
            int nx = node->array_node.next_sibling;
            while (nx >= 0 && nx < n && SDU_N(nx)->type != HTML_NODE_ELEMENT) nx = SDU_N(nx)->array_node.next_sibling;
            if (nx >= n) nx = -1;
            if (p >= 0 && nx != d->next_elem[i]) mark[p] = 1;
            if (node->attr_gen > seen) need[i] = 2;
        }
        d->parent[i] = p;
        d->store_id[i] = node->store_id;
        if (el) {
            if (node->array_node.first_child >= 0) d->flags[i] |= DF_HAS_CHILD;
            else d->flags[i] &= (uint8_t)~DF_HAS_CHILD;
        }
    }
#undef SDU_CLEAR
    /* (an element whose first element child changed without its own children list's: marked through that child) */
    size_t est = 64;
    for (int i = 0; i < n; i++) if (need[i]) est += sd_atom_estimate(SDU_N(i));
    css_atom_reserve(est);
    for (int i = 0; i < n; i++) {
        if (!need[i]) continue;
        if (need[i] == 2) d->pool_live -= d->cls_n[i] + d->attr_n[i];
        uint8_t keep_ = d->flags[i] & DF_HAS_CHILD;
        d->flags[i] = keep_;
        sd_element_features(d, SDU_N(i), i);
    }
    /* (moved nodes: the shadow flag of everything below them, as a build reads it) */
    if (moved)
        for (int i = 0; i < n; i++) if (d->is_elem[i] && !need[i]) sd_shadow_flag(d, SDU_N(i), i);
    int *kv = NULL, kcap = 0;
    for (int P = 0; P < n; P++)
        if (mark[P] && SDU_N(P)->array_node.state == PO_ARRAY_NODE_ACTIVE) sd_kids(d, doc, P, n, &kv, &kcap);
    free(kv);
    free(mark);
    free(need);
    sd_order(d, doc, n);
#undef SDU_N
    return true;
}

const CssStyleDoc *css_styledoc_get(HtmlDocument *doc)
{
    int n = (int)po_array_count(&doc->array);
    CssStyleDoc *d = g_sdc.d;
    bool same = d && g_sdc.serial == doc->serial && g_sdc.struct_gen == doc->struct_gen && g_sdc.count == n;
    if (same && g_sdc.attr_gen != doc->attr_gen) {
        uint32_t seen = g_sdc.attr_gen;
        size_t est = 64;
        for (int i = 0; i < n; i++) {
            HtmlNode *node = po_array_payload(&doc->array, i);
            if (node && node->type == HTML_NODE_ELEMENT && node->attr_gen > seen) est += sd_atom_estimate(node);
        }
        css_atom_reserve(est);
        uint32_t redone = 0;
        for (int i = 0; i < n; i++) {
            HtmlNode *node = po_array_payload(&doc->array, i);
            if (!node || node->type != HTML_NODE_ELEMENT || node->attr_gen <= seen) continue;
            d->pool_live -= d->cls_n[i] + d->attr_n[i];
            sd_element_features(d, node, i);
            redone++;
        }
        g_sdc.attr_gen = doc->attr_gen;
        g_sdc_stats.updated++;
        g_sdc_stats.elements_redone += redone;
        /* Replaced entries outweigh the live ones: build afresh. */
        if (d->pool_n > 2 * d->pool_live + 65536) same = false;
    } else if (same) {
        g_sdc_stats.reused++;
    }
    if (!same && d && g_sdc.serial == doc->serial && g_sdc.attr_gen == doc->attr_gen && sd_text_only(d, doc, n)) {
        g_sdc.struct_gen = doc->struct_gen;
        g_sdc_stats.reused++;
        same = true;
    }
    if (!same && d && g_sdc.serial == doc->serial && g_sdc.index_gen == doc->index_gen && styledoc_update(d, doc, n, g_sdc.attr_gen)) {
        g_sdc.struct_gen = doc->struct_gen;
        g_sdc.attr_gen = doc->attr_gen;
        g_sdc.count = n;
        g_sdc_stats.updated++;
        same = true;
        /* (replaced entries outweigh the live ones: built afresh) */
        if (d->pool_n > 2 * d->pool_live + 65536) same = false;
    }
    if (!same) {
        /* The same document with nodes added, removed or moved: the
         * elements that stayed keep their features. */
        CssStyleDoc *old = d && g_sdc.serial == doc->serial ? d : NULL;
        uint32_t copied = 0;
        CssStyleDoc *nd = styledoc_build(doc, old, g_sdc.attr_gen, &copied);
        g_sdc_stats.elements_copied += copied;
        css_styledoc_free(g_sdc.d);
        g_sdc.d = d = nd;
        g_sdc.serial = doc->serial;
        g_sdc.struct_gen = doc->struct_gen;
        g_sdc.index_gen = doc->index_gen;
        g_sdc.attr_gen = doc->attr_gen;
        g_sdc.count = n;
        g_sdc_stats.built++;
    }
    d->pass = ++g_style_pass;
    static int verify = -1;
    if (verify < 0) verify = getenv("CYBER_STYLEDOC_VERIFY") ? 1 : 0;
    if (verify && d) {
        CssStyleDoc *f = css_styledoc_build(doc);
        int bad = css_styledoc_compare(d, f);
        if (bad >= 0) fprintf(stderr, "[styledoc-verify] cached features differ at node %d\n", bad);
        css_styledoc_free(f);
    }
    return d;
}

void css_styledoc_stats(CssStyleDocStats *out) { *out = g_sdc_stats; }

/* First node whose features differ (-1: equal). */
int css_styledoc_compare(const CssStyleDoc *a, const CssStyleDoc *b)
{
    if (a->count != b->count) return 0;
    for (int i = 0; i < a->count; i++) {
        if (a->is_elem[i] != b->is_elem[i] || a->flags[i] != b->flags[i] || a->state[i] != b->state[i] || a->tag[i] != b->tag[i] ||
            a->id[i] != b->id[i] || a->parent[i] != b->parent[i] || a->pos_first[i] != b->pos_first[i] ||
            a->pos_last[i] != b->pos_last[i] || a->type_first[i] != b->type_first[i] ||
            a->type_last[i] != b->type_last[i] || a->prev_elem[i] != b->prev_elem[i] ||
            a->next_elem[i] != b->next_elem[i] || a->sub_end[i] != b->sub_end[i] || a->rank[i] != b->rank[i] ||
            a->cls_n[i] != b->cls_n[i] || a->attr_n[i] != b->attr_n[i])
            return i;
        for (int k = 0; k < a->cls_n[i]; k++)
            if (a->pool[a->cls_off[i] + k] != b->pool[b->cls_off[i] + k]) return i;
        for (int k = 0; k < a->attr_n[i]; k++) {
            uint32_t x = a->attr_off[i] + k, y = b->attr_off[i] + k;
            if (a->pool[x] != b->pool[y] || strcmp(a->pool_val[x], b->pool_val[y]) != 0) return i;
        }
    }
    return -1;
}

/* (whether node x is assigned, after flattening, to a slot of host's shadow tree: the slot of its
 * parent's tree with its name, that slot's own assignment in turn) */
static bool sd_slotted_in(NodeId x, uint32_t host)
{
    for (int depth = 0; depth < 16 && x; depth++) {
        NodeId p = dom_parent(x);
        if (!p) return false;
        uint32_t sh = g_dom.shadow[dom_slot(p)];
        if (!sh) return false;
        const char *name = dom_kind(x) == DOM_K_ELEMENT ? dom_get_attr_str(x, "slot") : NULL;
        if (!name) name = "";
        NodeId slot = DOM_NULL;
        for (uint32_t s = g_dom.first[sh]; s && !slot; s = dom_next_in_subtree(s, sh)) {
            if (g_dom.kind[s] != DOM_K_ELEMENT || strcmp(dom_tag_name(dom_id_of(s)), "slot")) continue;
            const char *sn = dom_get_attr_str(dom_id_of(s), "name");
            if (!strcmp(sn ? sn : "", name)) slot = dom_id_of(s);
        }
        if (!slot && (!strcmp(dom_tag_name(p), "select") || !strcmp(dom_tag_name(p), "details"))) {
            /* (a select's UA tree: "-cb-button" has its first element child when a <button>, "-cb-rest" the rest) */
            NodeId first = DOM_NULL;
            bool det_ = !strcmp(dom_tag_name(p), "details");
            for (NodeId c = dom_first_child(p); c && !first; c = dom_next_sibling(c)) {
                if (dom_kind(c) != DOM_K_ELEMENT) continue;
                if (!strcmp(dom_tag_name(c), det_ ? "summary" : "button")) first = c;
                else if (!det_) break;   /* (a select's: its first element child only) */
            }
            const char *want = first == x ? (det_ ? "-cb-summary" : "-cb-button") : "-cb-rest";
            for (uint32_t s = g_dom.first[sh]; s && !slot; s = dom_next_in_subtree(s, sh)) {
                if (g_dom.kind[s] != DOM_K_ELEMENT || strcmp(dom_tag_name(dom_id_of(s)), "slot")) continue;
                const char *sn = dom_get_attr_str(dom_id_of(s), "name");
                if (sn && !strcmp(sn, want)) slot = dom_id_of(s);
            }
        }
        if (!slot) return false;
        if (p == host) return true;
        x = slot;
    }
    return false;
}

/* ============================================================================
 * Compiled selectors
 * ============================================================================ */

typedef struct CComp {
    CssAtom tag, id;
    uint32_t cls_off, attr_off, ncls_off, nattr_off;
    uint32_t atest_off, natest_off;   /* into CssStyleSet.atests, parallel to attrs */
    uint8_t cls_n, attr_n, ncls_n, nattr_n;
    uint8_t attr_vals, nattr_vals;    /* any value test present */
    uint8_t root, link, empty, child_pos, type_pos, nth_kind, dir_val, anim_img, ce_defined;
    const char *hs_sel;        /* (:has-slotted(sel); NULL none) */
    uint32_t node_id;          /* (a shadow host by NodeId; 0 none) */
    uint32_t slotted_id;       /* (assigned to a slot of this host's tree; 0 none) */
    uint8_t tag_upper;         /* (a type selector with capitals: none in an XML document) */
    uint8_t cls_upper;         /* (a class with capitals: atoms fold case, the names compared as written) */
    const char *cls_raw;       /* (its classes as written, space-separated; NULL none) */
    const char *id_raw;        /* (its id as written; NULL none) */
    const char *lang_ranges;   /* (:lang() by extended filtering; NULL none) */
    uint8_t not_active, not_has_tag, not_has_id;
    uint8_t comb;
    uint8_t never;
    int nth_a, nth_b;
    uint32_t state, not_state;
    CssAtom not_tag, not_id;
    int32_t not_list; /* list index, -1 = none */
    int32_t nth_of;   /* :nth-child(... of S): S's list index, -1 = none */
    int32_t where;   /* list index, -1 = none */
    int32_t has;     /* :has() list index, -1 = none */
    uint8_t has_comb;
} CComp;

#define BLOOM_REQ 8
typedef struct CChain {
    uint32_t first;
    uint16_t n;
    uint8_t never;
    uint8_t bloom_n;
    uint8_t bloom_any_n;    /* (an ancestor one of these: an :is() / :where() on the ancestors' side, each of its
                             *  selectors keyed by a class, tag or id; 0 none) */
    int32_t spec;
    int32_t owner;          /* rule g, after-branch id, or -1 */
    CssAtom bloom[BLOOM_REQ];
    CssAtom bloom_any[BLOOM_REQ];
} CChain;

typedef struct CList { uint32_t first, n; } CList;
struct CssStyleSet;
static int chain_keys(const struct CssStyleSet *S, const CChain *ch, uint64_t *keys, int max, int depth);

typedef struct CRule {
    const CssRule *rule;
    int sheet, index;
    int32_t aspect;         /* list index, -1 = none */
    bool ua;                /* from the user agent's sheet */
    bool shadow;            /* from a shadow tree's sheet */
    int layer_bias;         /* how far below no layer at all its layer is */
    int32_t scope;          /* its @scope root's list, -1 = none */
    bool visited_only;      /* (every selector of it needs :visited: only the color properties count) */
} CRule;

/* (a selector list each of whose selectors has :visited, outside :not(), :is() and :has()) */
static bool sel_visited_only(const char *sel)
{
    bool any = false, cur = false;
    int dep = 0;
    for (const char *p = sel; *p; p++) {
        if (*p == '(') dep++;
        else if (*p == ')') { if (dep) dep--; }
        else if (*p == ',' && !dep) { if (!cur) return false; cur = false; }
        else if (*p == ':' && !dep && !strncasecmp(p, ":visited", 8) && !isalnum((unsigned char)p[8]) && p[8] != '-') { cur = true; any = true; }
    }
    return any && cur;
}
/* (a comma outside parentheses: a list) */
static bool top_comma(const char *v)
{
    int dep = 0;
    for (; v && *v; v++) { if (*v == '(') dep++; else if (*v == ')') dep--; else if (*v == ',' && dep <= 0) return true; }
    return false;
}
/* (what a :visited rule may set: colors only) */
static const char *const g_visited_ok[] = { "color", "background-color", "border-top-color", "border-right-color",
    "border-bottom-color", "border-left-color", "outline-color", "column-rule-color", "text-decoration-color",
    "text-emphasis-color", "fill", "stroke", "caret-color", NULL };
#define VIS_NKW 5
static const char *const g_vis_kw[VIS_NKW] = { "unset", "revert", "initial", "inherit", "revert-layer" };
static CssDeclaration g_vis_all[2][VIS_NKW][16];   /* (all: k in a :visited rule, as each color property: k; [important]) */
static bool visited_prop_ok(const char *p)
{
    static const char *const ok[] = { "color", "background-color", "border-color", "border-top-color", "border-right-color",
        "border-bottom-color", "border-left-color", "border-block-color", "border-inline-color", "border-block-start-color",
        "border-block-end-color", "border-inline-start-color", "border-inline-end-color", "outline-color",
        "column-rule-color", "text-decoration-color", "text-emphasis-color", "fill", "stroke", "caret-color", NULL };
    if (!p) return false;
    if (p[0] == '-' && p[1] == '-') return true;   /* (custom properties: as written) */
    for (int i = 0; ok[i]; i++) if (!strcasecmp(p, ok[i])) return true;
    return false;
}

/* Cascade layers, as first named across the sheets: a layer's sublayers below
 * its own rules, all below rules in none. */
static int layer_visit(const int *parent, int n, int at, int *rank, int r)
{
    for (int i = 0; i < n; i++) if (parent[i] == at) r = layer_visit(parent, n, i, rank, r);
    if (at >= 0) rank[at] = ++r;
    return r;
}

/* (a distinct layer name, with its first rule in cascade order) */
typedef struct LayerName { const char *nm; size_t len; int sheet, index, bias; } LayerName;

static bool layer_key_before(int s1, int i1, int s2, int i2) { return s1 != s2 ? s1 < s2 : i1 < i2; }

/* Each layered rule's bias from its layer's place in the layer order: the
 * layers as their names first appear in cascade order (each prefix "a" of
 * "a.b" a layer too), sublayers before their parent.  The distinct names
 * are ordered, not every layered rule (~25,000 on github.com, sorted at
 * every compile of its style set). */
/* (a layer name of a sheet left out as a copy of a later one, where it was: css_styleset's lseeds) */
typedef struct LayerSeed { const char *nm; int sheet, index; } LayerSeed;

static void style_layer_order(CRule *rules, int nrules, const LayerSeed *seeds, int nseeds)
{
    int nd = 0, cap = 0, last = -1;
    LayerName *d = NULL;
    int *ri = NULL;
    /* (the names of copies left out first: their places in the order are those copies') */
    for (int i = 0; i < nseeds; i++) {
        const char *nm = seeds[i].nm;
        size_t l = strlen(nm);
        int f = -1;
        for (int k = 0; k < nd; k++) if (d[k].len == l && !memcmp(d[k].nm, nm, l)) { f = k; break; }
        if (f < 0) {
            if (nd == cap) {
                cap = cap ? cap * 2 : 16;
                LayerName *nd_ = (LayerName *)realloc(d, (size_t)cap * sizeof *d);
                if (!nd_) { free(d); return; }
                d = nd_;
            }
            d[nd] = (LayerName){ nm, l, seeds[i].sheet, seeds[i].index, 0 };
            f = nd++;
        } else if (layer_key_before(seeds[i].sheet, seeds[i].index, d[f].sheet, d[f].index)) {
            d[f].sheet = seeds[i].sheet;
            d[f].index = seeds[i].index;
        }
    }
    for (int g = 0; g < nrules; g++) {
        rules[g].layer_bias = 0;
        const char *nm = rules[g].rule ? rules[g].rule->layer_name : NULL;
        if (!nm) continue;
        if (!ri) { ri = (int *)malloc((size_t)nrules * sizeof(int)); if (!ri) return; }
        int f = -1;
        if (last >= 0 && (d[last].nm == nm || (strncmp(d[last].nm, nm, d[last].len) == 0 && nm[d[last].len] == 0))) f = last;
        else {
            size_t l = strlen(nm);
            for (int k = 0; k < nd; k++) if (d[k].len == l && !memcmp(d[k].nm, nm, l)) { f = k; break; }
            if (f < 0) {
                if (nd == cap) {
                    cap = cap ? cap * 2 : 16;
                    LayerName *nd_ = (LayerName *)realloc(d, (size_t)cap * sizeof *d);
                    if (!nd_) { free(d); free(ri); return; }
                    d = nd_;
                }
                d[nd] = (LayerName){ nm, l, rules[g].sheet, rules[g].index, 0 };
                f = nd++;
            }
        }
        last = f;
        ri[g] = f;
        if (layer_key_before(rules[g].sheet, rules[g].index, d[f].sheet, d[f].index)) { d[f].sheet = rules[g].sheet; d[f].index = rules[g].index; }
    }
    if (!nd) { free(d); free(ri); return; }
    /* (the names in order of their first rule: few, an insertion sort) */
    int *ord = (int *)malloc((size_t)nd * sizeof(int));
    if (!ord) { free(d); free(ri); return; }
    for (int i = 0; i < nd; i++) {
        int j = i;
        while (j > 0 && layer_key_before(d[i].sheet, d[i].index, d[ord[j - 1]].sheet, d[ord[j - 1]].index)) { ord[j] = ord[j - 1]; j--; }
        ord[j] = i;
    }
    enum { MAX_LAYERS = 60 };
    const char *path[MAX_LAYERS];
    size_t plen[MAX_LAYERS];
    int parent[MAX_LAYERS], rank[MAX_LAYERS], n = 0;
    for (int i = 0; i < nd; i++) {
        const char *nm = d[ord[i]].nm;
        int at = -1;
        for (const char *e = nm;; e++) {
            if (*e && *e != '.') continue;
            size_t l = (size_t)(e - nm);
            int f = -1;
            for (int k = 0; k < n; k++) if (plen[k] == l && !memcmp(path[k], nm, l)) { f = k; break; }
            if (f < 0 && n < MAX_LAYERS) {
                f = n++;
                path[f] = nm; plen[f] = l; parent[f] = at;
            }
            at = f;
            if (!*e) break;
        }
    }
    layer_visit(parent, n, -1, rank, 0);
    for (int i = 0; i < nd; i++)
        for (int k = 0; k < n; k++)
            if (plen[k] == d[i].len && !memcmp(path[k], d[i].nm, d[i].len)) { d[i].bias = n + 1 - rank[k]; break; }
    for (int g = 0; g < nrules; g++)
        if (rules[g].rule && rules[g].rule->layer_name) rules[g].layer_bias = d[ri[g]].bias;
    free(ord);
    free(d);
    free(ri);
}

typedef struct CAfter {
    int32_t rule;
    int32_t spec;
    int32_t is_before;
} CAfter;

/* Bucket map: key (kind << 32 | atom) -> [off, off+n) in bucket_items. */
enum { K_ID = 1, K_CLS = 2, K_ATTR = 3, K_TAG = 4 };
typedef struct BucketSlot { uint64_t key; uint32_t off, n; } BucketSlot;
typedef struct BucketMap {
    BucketSlot *slots;
    uint32_t mask;
    uint32_t *items;
    uint32_t *universal; uint32_t universal_n;
} BucketMap;

typedef struct AttrTest {
    uint8_t op, ci;
    char *val;
} AttrTest;

bool (*g_css_rule_gate)(const char *container_query, int dom);
bool (*g_css_rule_gate_pseudo)(const char *container_query, int dom);   /* (a pseudo-element's: its element a container too) */

struct CssStyleSet {
    AttrTest *atests; size_t natests;
    CComp *comps; size_t ncomps;
    CChain *chains; size_t nchains;
    uint8_t *chain_has;     /* (by chain: a :has() in it, at any depth; for_candidates matches it loosely first) */
    CList *lists; size_t nlists;
    CssAtom *atoms; size_t natoms;
    CRule *rules; int nrules;
    CAfter *afters; int nafters;
    BucketMap rule_buckets, after_buckets;
    CssAtom atom_html;
    uint32_t *reval; uint32_t nreval;   /* position-dependent chains (§7.5) */
    /* What it was built from, and the bucket inputs in build order: an
     * extension (css_styleset_extend) continues from them. */
    int nsheets;
    double vw, vh;
    struct KeyItem *bkeys, *bakeys; size_t nbkeys, nbakeys;
    /* (the same sorted: an extension merges its new keys into these) */
    struct KeyItem *skeys, *sakeys;
    uint32_t *buni, *bauni; size_t nbuni, nbauni;
    /* The sheets' @keyframes rules, in cascade order (in the sheets, like
     * the rules). */
    CssKfRef *kf; int nkf;
    /* (the layer names of sheets left out as copies of later ones, by the
     * places they had: the layer order is by first appearance) */
    struct LayerSeed *lseeds; int nlseeds;
};

typedef struct Builder {
    VEC(CComp) comps;
    VEC(CChain) chains;
    VEC(CList) lists;
    VEC(CssAtom) atoms;
    VEC(AttrTest) atests;
    CssSelectorPart *parts;   /* scratch for the parser (large structs) */
    int in_has;               /* (compiling a :has() argument) */
} Builder;

static uint32_t push_atoms(Builder *b, char (*names)[64], int count)
{
    uint32_t off = (uint32_t)b->atoms.n;
    for (int i = 0; i < count; i++) VEC_PUSH(b->atoms, atom_cstr(names[i]));
    return off;
}
/* (class names: up to 127 bytes) */
/* (strings kept as written, for the whole run as the atoms are; one copy of each) */
static const char *exact_str_intern(const char *str)
{
    static atomic_flag lk = ATOMIC_FLAG_INIT;
    static char **tab;
    static size_t cap, used;
    size_t l = strlen(str);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < l; i++) h = (h ^ (unsigned char)str[i]) * 1099511628211ull;
    while (atomic_flag_test_and_set_explicit(&lk, memory_order_acquire)) ;
    if (used * 2 >= cap) {
        size_t nc = cap ? cap * 2 : 1024;
        char **nt = (char **)calloc(nc, sizeof(char *));
        if (!nt) { atomic_flag_clear_explicit(&lk, memory_order_release); return NULL; }
        for (size_t i = 0; i < cap; i++) {
            if (!tab[i]) continue;
            uint64_t h2 = 1469598103934665603ull;
            for (const char *p = tab[i]; *p; p++) h2 = (h2 ^ (unsigned char)*p) * 1099511628211ull;
            size_t j = (size_t)h2 & (nc - 1);
            while (nt[j]) j = (j + 1) & (nc - 1);
            nt[j] = tab[i];
        }
        free(tab);
        tab = nt;
        cap = nc;
    }
    size_t j = (size_t)h & (cap - 1);
    while (tab[j] && strcmp(tab[j], str)) j = (j + 1) & (cap - 1);
    if (!tab[j]) {
        char *c = (char *)malloc(l + 1);
        if (c) { memcpy(c, str, l + 1); tab[j] = c; used++; }
    }
    const char *r = tab[j];
    atomic_flag_clear_explicit(&lk, memory_order_release);
    return r;
}

/* (an element of a document in quirks mode (no doctype): its class names matched ASCII case-insensitively) */
bool css_node_quirks(uint32_t id);
static bool sd_quirks_of(NodeId id) { return css_node_quirks(id); }
bool css_node_quirks(uint32_t id)
{
    if (!id) return false;
    NodeId cd = dom_owner(id);
    if (!dom_is_html_document(cd)) return false;
    for (NodeId cc = dom_first_child(cd); cc; cc = dom_next_sibling(cc)) if (dom_kind(cc) == DOM_K_DOCTYPE) return false;
    return true;
}

/* (the classes of c as written, all in element id's class attribute exactly) */
static bool sd_classes_exact(NodeId id, const char *raw)
{
    if (!raw || sd_quirks_of(id)) return true;
    for (const char *p = raw; *p;) {
        const char *e = strchr(p, ' ');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (!dom_has_class(id, p, l)) return false;
        p += l;
        if (*p) p++;
    }
    return true;
}

static uint32_t push_atoms128(Builder *b, char (*names)[128], int count)
{
    uint32_t off = (uint32_t)b->atoms.n;
    for (int i = 0; i < count; i++) VEC_PUSH(b->atoms, atom_cstr(names[i]));
    return off;
}

static uint32_t push_atests(Builder *b, const unsigned char *ops, const bool *ci,
                            char (*vals)[96], int count, uint8_t *any)
{
    uint32_t off = (uint32_t)b->atests.n;
    for (int i = 0; i < count; i++) {
        AttrTest t = { ops[i], ci[i], NULL };
        if (ops[i] != CSS_ATTR_OP_EXISTS) { t.val = strdup(vals[i]); *any = 1; }
        VEC_PUSH(b->atests, t);
    }
    return off;
}

static int32_t compile_list(Builder *b, const char *text);

static void compile_comp(Builder *b, const CssSimpleSelector *s, int comb, CComp *c)
{
    memset(c, 0, sizeof(*c));
    c->where = -1;
    c->has = -1;
    c->not_list = -1;
    c->nth_of = -1;
    c->state = s->state_mask;
    c->not_state = s->not_state;
    c->comb = (uint8_t)comb;
    c->never = (!css_simple_substantive(s) || s->never_match) ? 1 : 0;
    c->tag = s->has_tag ? atom_cstr(s->tag) : CSS_ATOM_NONE;
    c->id = s->has_id ? atom_cstr(s->id) : CSS_ATOM_NONE;
    c->cls_n = (uint8_t)s->class_count;
    c->cls_off = push_atoms128(b, s->classes, s->class_count);
    /* (class and id names are case-sensitive (but in quirks mode), the atoms not: what they were written as,
     * for an exact look when either side has a capital -- .gb_E (Google's red badge) matched the bar of class
     * gb_e on docs.google.com and took it off to the right) */
    if (s->class_count) {
        char raw[CSS_MAX_CLASSES * 129];
        size_t rn = 0;
        for (int k = 0; k < s->class_count; k++) {
            size_t l = strlen(s->classes[k]);
            if (rn + l + 2 > sizeof raw) break;
            if (rn) raw[rn++] = ' ';
            memcpy(raw + rn, s->classes[k], l);
            rn += l;
            for (size_t q = 0; q < l; q++) if (s->classes[k][q] >= 'A' && s->classes[k][q] <= 'Z') c->cls_upper = 1;
        }
        raw[rn] = 0;
        c->cls_raw = exact_str_intern(raw);
    }
    c->id_raw = s->has_id ? exact_str_intern(s->id) : NULL;
    c->attr_n = (uint8_t)s->attr_count;
    c->attr_off = push_atoms(b, (char (*)[64])s->attrs, s->attr_count);
    c->atest_off = push_atests(b, s->attr_ops, s->attr_ci, (char (*)[96])s->attr_vals,
                               s->attr_count, &c->attr_vals);
    c->root = s->is_root;
    c->link = s->requires_link ? (uint8_t)(1 + s->link_kind) : 0;   /* (1 any, 2 unvisited, 3 visited) */
    if (b->in_has && c->link == 2) c->link = 1;   /* (in :has(): every link unvisited) */
    c->empty = s->requires_empty;
    c->anim_img = s->anim_img;
    c->ce_defined = s->ce_defined;
    c->hs_sel = s->hs_sel[0] ? css_atom_str(css_atom_intern(s->hs_sel, strlen(s->hs_sel))) : NULL;
    c->child_pos = (uint8_t)s->child_pos;
    c->dir_val = (uint8_t)s->dir_val;
    c->node_id = s->node_id;
    c->slotted_id = s->slotted_id;
    c->tag_upper = s->tag_upper;
    /* (the ranges interned: the selector it came from may not outlive the set) */
    c->lang_ranges = s->lang_ranges[0] ? css_atom_str(css_atom_intern(s->lang_ranges, strlen(s->lang_ranges))) : NULL;
    c->type_pos = (uint8_t)s->type_pos;
    c->nth_kind = (uint8_t)s->nth_kind;
    c->nth_a = s->nth_a;
    c->nth_b = s->nth_b;
    if (s->not_active) {
        c->not_active = 1;
        c->not_has_tag = s->not_has_tag;
        c->not_has_id = s->not_has_id;
        c->not_tag = s->not_has_tag ? atom_cstr(s->not_tag) : CSS_ATOM_NONE;
        c->not_id = s->not_has_id ? atom_cstr(s->not_id) : CSS_ATOM_NONE;
        c->ncls_n = (uint8_t)s->not_class_count;
        c->ncls_off = push_atoms128(b, s->not_classes, s->not_class_count);
        c->nattr_n = (uint8_t)s->not_attr_count;
        c->nattr_off = push_atoms(b, (char (*)[64])s->not_attrs, s->not_attr_count);
        c->natest_off = push_atests(b, s->not_attr_ops, s->not_attr_ci,
                                    (char (*)[96])s->not_attr_vals, s->not_attr_count,
                                    &c->nattr_vals);
    }
}

/* Parse one chain of text into the builder.  Returns the chain index or -1
 * if the parser produced no parts (the legacy compiler drops those). */
static int32_t compile_chain(Builder *b, const char *text, int32_t owner)
{
    int count = css_sel_parse_chain(text, b->parts, CSS_MAX_SIMPLE_PARTS);
    if (count <= 0) return -1;
    CChain ch;
    memset(&ch, 0, sizeof(ch));
    ch.n = (uint16_t)count;
    ch.owner = owner;
    ch.spec = css_sel_chain_specificity(b->parts, count);
    /* The compounds straight from the parser scratch; :where()/:is() and
     * :has() arguments compile after, and compiling them reuses the
     * scratch: only their text is kept (not a copy of every part). */
    CComp tmp[CSS_MAX_SIMPLE_PARTS];
    struct { int i; bool w, h, n, o; char comb; char where[400], has[160], nl[400], of[300]; } sub[CSS_MAX_SIMPLE_PARTS];
    int nsub = 0;
    for (int i = 0; i < count; i++) {
        const CssSimpleSelector *sp = &b->parts[i].simple;
        compile_comp(b, sp, b->parts[i].combinator, &tmp[i]);
        if (tmp[i].never) ch.never = 1;
        if (sp->where_active || sp->has_active || sp->not_list_active || sp->nth_of_active) {
            sub[nsub].i = i;
            sub[nsub].o = sp->nth_of_active;
            if (sp->nth_of_active) memcpy(sub[nsub].of, sp->nth_of_arg, sizeof(sub[nsub].of));
            sub[nsub].n = sp->not_list_active;
            if (sp->not_list_active) memcpy(sub[nsub].nl, sp->not_list_arg, sizeof(sub[nsub].nl));
            sub[nsub].w = sp->where_active;
            sub[nsub].h = sp->has_active;
            sub[nsub].comb = sp->has_comb;
            if (sp->where_active) memcpy(sub[nsub].where, sp->where_arg, sizeof(sub[nsub].where));
            if (sp->has_active) memcpy(sub[nsub].has, sp->has_arg, sizeof(sub[nsub].has));
            nsub++;
        }
    }
    /* The rightmost compound must not be a pseudo-element (it styles an
     * abstract box, so the legacy matcher never matches it). */
    if (b->parts[count - 1].simple.is_pseudo_element) ch.never = 1;
    for (int k = 0; k < nsub; k++) {
        int i = sub[k].i;
        if (sub[k].w) tmp[i].where = compile_list(b, sub[k].where);
        if (sub[k].n) tmp[i].not_list = compile_list(b, sub[k].nl);
        if (sub[k].o) { tmp[i].nth_of = compile_list(b, sub[k].of); if (tmp[i].nth_of < 0) ch.never = 1; }
        if (sub[k].h) {
            b->in_has++;
            tmp[i].has = compile_list(b, sub[k].has);
            b->in_has--;
            tmp[i].has_comb = (uint8_t)sub[k].comb;
            if (tmp[i].has < 0) ch.never = 1;
        }
    }
    /* Ancestor requirements for the Bloom filter. */
    for (int i = 0; i + 1 < count && ch.bloom_n < BLOOM_REQ; i++) {
        /* Only compounds that must be ancestors of the subject: a compound
         * followed by a sibling combinator is a sibling, not an ancestor. */
        if (tmp[i + 1].comb != CSS_COMB_CHILD && tmp[i + 1].comb != CSS_COMB_DESCENDANT) continue;
        CssAtom req[2 + CSS_MAX_CLASSES];
        int nr = 0;
        if (tmp[i].tag) req[nr++] = tmp[i].tag;
        if (tmp[i].root) req[nr++] = atom_cstr("html");
        if (tmp[i].id) req[nr++] = tmp[i].id;
        for (int k = 0; k < tmp[i].cls_n; k++) {
            CssAtom a = b->atoms.v[tmp[i].cls_off + k];
            if (a != CSS_ATOM_EMPTY) req[nr++] = a;
        }
        for (int k = 0; k < nr && ch.bloom_n < BLOOM_REQ; k++) {
            bool dup = false;
            for (int j = 0; j < ch.bloom_n; j++) if (ch.bloom[j] == req[k]) dup = true;
            if (!dup) ch.bloom[ch.bloom_n++] = req[k];
        }
        /* (none of its own, an :is() / :where() each of whose selectors has a class, tag or id: one of them.  Gemini's
         * ":where(:is(:where(.md-content), .__cb_s)) > ..." rules, in no bucket, were matched on every element.
         * CYBER_BLOOM_ANY=0: not) */
        static int bany_env = -1;
        if (bany_env < 0) { const char *e_ = getenv("CYBER_BLOOM_ANY"); bany_env = !(e_ && e_[0] == '0'); }
        if (bany_env && !nr && !ch.bloom_any_n && tmp[i].where >= 0 && b->lists.v && b->chains.v) {
            struct CssStyleSet *tset = (struct CssStyleSet *)calloc(1, sizeof(struct CssStyleSet));
            if (tset) {
                tset->comps = b->comps.v; tset->atoms = b->atoms.v; tset->atests = b->atests.v; tset->atom_html = atom_cstr("html");
                tset->lists = b->lists.v; tset->chains = b->chains.v;
                const CList *l = &b->lists.v[tmp[i].where];
                CssAtom any[BLOOM_REQ];
                int na = 0;
                bool ok = l->n > 0;
                for (uint32_t a = 0; ok && a < l->n; a++) {
                    uint64_t keys[BLOOM_REQ];
                    int nk = chain_keys(tset, &b->chains.v[b->atoms.v[l->first + a]], keys, BLOOM_REQ, 0);
                    if (!nk) ok = false;
                    for (int k = 0; ok && k < nk; k++) {
                        int kind = (int)(keys[k] >> 32);
                        CssAtom at = (CssAtom)(keys[k] & 0xffffffffu);
                        if (kind != K_CLS && kind != K_TAG && kind != K_ID) { ok = false; break; }
                        bool dup = false;
                        for (int j = 0; j < na; j++) if (any[j] == at) dup = true;
                        if (dup) continue;
                        if (na >= BLOOM_REQ) { ok = false; break; }
                        any[na++] = at;
                    }
                }
                if (ok && na) { memcpy(ch.bloom_any, any, (size_t)na * sizeof(CssAtom)); ch.bloom_any_n = (uint8_t)na; }
                free(tset);
            }
        }
    }
    ch.first = (uint32_t)b->comps.n;
    for (int i = 0; i < count; i++) VEC_PUSH(b->comps, tmp[i]);
    VEC_PUSH(b->chains, ch);
    return (int32_t)(b->chains.n - 1);
}

/* Split a selector list at top-level commas exactly as css_compile_selector
 * and css_selector_matches do, trimming each branch.  Calls fn per branch. */
typedef void (*BranchFn)(Builder *b, const char *branch, void *ud);
static void for_each_branch(Builder *b, const char *selector, BranchFn fn, void *ud)
{
    size_t len = strlen(selector);
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        int paren_depth = 0;
        bool in_quote = false;
        char quote_char = 0;
        while (i < len) {
            char c = selector[i];
            if (c == '\\' && i + 1 < len) { i += 2; continue; }   /* (\X: one character) */
            if (!in_quote) {
                if (c == '"' || c == '\'') { in_quote = true; quote_char = c; }
                else if (c == '(') paren_depth++;
                else if (c == ')') { if (paren_depth > 0) paren_depth--; }
                else if (c == ',' && paren_depth == 0) break;
            } else {
                if (c == quote_char) in_quote = false;
            }
            i++;
        }
        size_t s0 = start, n = i - start;
        while (n > 0 && css_sel_is_space(selector[s0])) { s0++; n--; }
        while (n > 0 && css_sel_is_space(selector[s0 + n - 1])) n--;
        if (n > 0) {
            char *part = malloc(n + 1);
            memcpy(part, selector + s0, n);
            part[n] = '\0';
            fn(b, part, ud);
            free(part);
        }
        if (i < len && selector[i] == ',') i++;
    }
}

typedef struct ListCtx { I32Vec chains; } ListCtx;
static void list_branch(Builder *b, const char *branch, void *ud)
{
    ListCtx *lc = ud;
    int32_t ch = compile_chain(b, branch, -1);
    if (ch >= 0) VEC_PUSH(lc->chains, ch);
}

/* A list's chains are not contiguous (nested where-lists interleave), so a
 * list stores its chain indices as a run in the uint32 pool `atoms`. */
static int32_t compile_list(Builder *b, const char *text)
{
    ListCtx lc = {0};
    for_each_branch(b, text, list_branch, &lc);
    CList l;
    l.first = (uint32_t)b->atoms.n;
    l.n = (uint32_t)lc.chains.n;
    for (size_t i = 0; i < lc.chains.n; i++) VEC_PUSH(b->atoms, (CssAtom)lc.chains.v[i]);
    free(lc.chains.v);
    VEC_PUSH(b->lists, l);
    return (int32_t)(b->lists.n - 1);
}

/* ============================================================================
 * Matching
 * ============================================================================ */

static inline bool has_atom(const CssAtom *list, uint32_t n, CssAtom a)
{
    for (uint32_t i = 0; i < n; i++) if (list[i] == a) return true;
    return false;
}

static bool list_match(const CssStyleSet *S, const CssStyleDoc *D, int32_t li, int node);

static inline bool nth_matches(int a, int b, int pos)
{
    if (pos <= 0) return false;
    if (a == 0) return pos == b;
    int d = pos - b;
    if (d % a != 0) return false;
    return d / a >= 0;
}

/* Attribute test against element n: the first attribute with this name
 * (atoms are case-folded) must satisfy the operator. */
/* (element n's directionality, 1 ltr or 2 rtl: the nearest dir="ltr" or "rtl" up from it, else ltr) */
/* (element n's language: the nearest lang attribute up from it; NULL none) */
/* (no lang up to the root: an <html> root's language from a <meta http-equiv=content-language> under it, its
 * content a single tag; NULL none.  This pass's, per thread) */
static __thread struct { const CssStyleDoc *D; uint64_t pass; int root; const char *tag; } t_lang_meta;
static const char *lang_doc_meta(const CssStyleDoc *D, int root)
{
    if (root < 0 || root >= D->count || !D->is_elem[root]) return NULL;
    if (t_lang_meta.D == D && t_lang_meta.pass == D->pass && t_lang_meta.root == root) return t_lang_meta.tag;
    static CssAtom a_html, a_meta, a_equiv, a_content;
    if (!a_html) a_html = css_atom_intern("html", 4);
    if (!a_meta) a_meta = css_atom_intern("meta", 4);
    if (!a_equiv) a_equiv = css_atom_intern("http-equiv", 10);
    if (!a_content) a_content = css_atom_intern("content", 7);
    const char *tag = NULL;
    if (D->tag[root] == a_html) {
        for (int i = 0; i < D->count && !tag; i++) {
            if (!D->is_elem[i] || D->tag[i] != a_meta) continue;
            int up = i;
            while (up >= 0 && up != root) up = D->parent[up];
            if (up != root) continue;
            const CssAtom *attrs = D->pool + D->attr_off[i];
            const char *eq = NULL, *ct = NULL;
            for (uint32_t j = 0; j < D->attr_n[i]; j++) {
                if (attrs[j] == a_equiv) eq = D->pool_val[D->attr_off[i] + j];
                else if (attrs[j] == a_content) ct = D->pool_val[D->attr_off[i] + j];
            }
            if (eq && ct && ct[0] && !strchr(ct, ',') && !strcasecmp(eq, "content-language")) tag = ct;
        }
    }
    t_lang_meta.D = D;
    t_lang_meta.pass = D->pass;
    t_lang_meta.root = root;
    t_lang_meta.tag = tag;
    return tag;
}
static const char *lang_of_walk(const CssStyleDoc *D, int n)
{
    static CssAtom a_lang, a_xlang;
    if (!a_lang) a_lang = css_atom_intern("lang", 4);
    if (!a_xlang) a_xlang = css_atom_intern("-cb-xmllang", 11);
    int last = -1;
    for (int k = n, guard = 0; k >= 0 && guard < 4096; k = D->parent[k], guard++) {
        const CssAtom *attrs = D->pool + D->attr_off[k];
        const char *l = NULL;
        for (uint32_t j = 0; j < D->attr_n[k]; j++) {
            if (attrs[j] == a_xlang) return D->pool_val[D->attr_off[k] + j];   /* (xml:lang first) */
            if (attrs[j] == a_lang && !l) l = D->pool_val[D->attr_off[k] + j];
        }
        if (l) return l;
        last = k;
    }
    return lang_doc_meta(D, last);
}
/* (by element, this pass's: Gemini's ":where(.theme-host) :lang(te), ... :lang(my)" asked it of every element,
 * each walking up to <html>.  CYBER_LANG_MEMO=0: walked each time) */
static __thread struct { const CssStyleDoc *D; uint64_t pass; int n; const char *tag; } t_lang_memo[1024];
/* (its own lang or xml:lang, or none: 1 found, *tag what it says) */
static bool lang_own(const CssStyleDoc *D, int k, const char **tag)
{
    static CssAtom a_lang, a_xlang;
    if (!a_lang) a_lang = css_atom_intern("lang", 4);
    if (!a_xlang) a_xlang = css_atom_intern("-cb-xmllang", 11);
    const CssAtom *attrs = D->pool + D->attr_off[k];
    const char *l = NULL;
    for (uint32_t j = 0; j < D->attr_n[k]; j++) {
        if (attrs[j] == a_xlang) { *tag = D->pool_val[D->attr_off[k] + j]; return true; }   /* (xml:lang first) */
        if (attrs[j] == a_lang && !l) l = D->pool_val[D->attr_off[k] + j];
    }
    if (l) { *tag = l; return true; }
    return false;
}
static const char *lang_of(const CssStyleDoc *D, int n)
{
    static int env = -1;
    if (env < 0) { const char *e_ = getenv("CYBER_LANG_MEMO"); env = !(e_ && e_[0] == '0'); }
    if (!env || n < 0) return lang_of_walk(D, n);
    /* (up to the nearest element with one of its own or one remembered, the answer remembered for each on the
     *  way: an element's children ask after it, nearly always) */
    enum { PATH = 64 };
    int path[PATH], np = 0;
    const char *tag = NULL;
    bool found = false;
    int k = n, last = -1;
    for (int guard = 0; k >= 0 && guard < 4096; k = D->parent[k], guard++) {
        unsigned slot = (unsigned)k & 1023u;
        if (t_lang_memo[slot].D == D && t_lang_memo[slot].pass == D->pass && t_lang_memo[slot].n == k) { tag = t_lang_memo[slot].tag; found = true; break; }
        if (lang_own(D, k, &tag)) { found = true; if (np < PATH) path[np++] = k; break; }
        if (np < PATH) path[np++] = k;
        last = k;
    }
    if (!found) tag = k < 0 ? lang_doc_meta(D, last) : NULL;
    for (int i = 0; i < np; i++) {
        unsigned slot = (unsigned)path[i] & 1023u;
        t_lang_memo[slot].D = D;
        t_lang_memo[slot].pass = D->pass;
        t_lang_memo[slot].n = path[i];
        t_lang_memo[slot].tag = tag;
    }
    return tag;
}

/* (a language tag against one range, RFC 4647 3.3.2: the first subtags
 * equal (or *), each later one of the range found in order, skipping the
 * tag's own but not past a singleton) */
static bool lang_range_ok(const char *tag, const char *range)
{
    char rs[12][16], ts[16][16];
    int rn = 0, tn = 0;
    for (const char *p = range; *p && rn < 12;) {
        size_t l = 0;
        while (*p && *p != '-') { if (l < 15) rs[rn][l++] = (char)tolower((unsigned char)*p); p++; }
        rs[rn++][l] = 0;
        if (*p == '-') p++;
    }
    for (const char *p = tag; *p && tn < 16;) {
        size_t l = 0;
        while (*p && *p != '-') { if (l < 15) ts[tn][l++] = (char)tolower((unsigned char)*p); p++; }
        ts[tn++][l] = 0;
        if (*p == '-') p++;
    }
    if (!rn || !tn || !ts[0][0]) return false;
    if (strcmp(rs[0], "*") && strcmp(rs[0], ts[0])) return false;
    int i = 1, j = 1;
    while (i < rn) {
        if (!strcmp(rs[i], "*")) { i++; continue; }
        if (j >= tn) return false;
        if (!strcmp(rs[i], ts[j])) { i++; j++; continue; }
        if (strlen(ts[j]) == 1) return false;
        j++;
    }
    return true;
}

/* (any of :lang()'s ranges, quoted or not, a \ escape dropped) */
static bool lang_match_ranges(const char *tag, const char *ranges);
/* (the last answers by tag and range list: a page has a language or two) */
static __thread struct { char rc[48]; char tagc[32]; bool r; } t_lang_res[64];
static bool lang_match(const CssStyleDoc *D, int n, const char *ranges)
{
    const char *tag = lang_of(D, n);
    if (!tag) return false;
    size_t tl = strlen(tag);
    size_t rl = strlen(ranges);
    if (tl >= 32 || rl >= 48) return lang_match_ranges(tag, ranges);
    unsigned slot = (unsigned)(rl * 31u ^ (unsigned char)ranges[rl ? rl - 1 : 0] * 5u ^ (uintptr_t)tl ^ (unsigned char)tag[0] * 7u) & 63u;
    if (!strcmp(t_lang_res[slot].rc, ranges) && !strcmp(t_lang_res[slot].tagc, tag) && t_lang_res[slot].tagc[0]) return t_lang_res[slot].r;
    bool r = lang_match_ranges(tag, ranges);
    memcpy(t_lang_res[slot].rc, ranges, rl + 1);
    memcpy(t_lang_res[slot].tagc, tag, tl + 1);
    t_lang_res[slot].r = r;
    return r;
}
static bool lang_match_ranges(const char *tag, const char *ranges)
{
    /* (lists after a ';': another :lang() of the compound, each to match) */
    const char *semi = strchr(ranges, ';');
    if (semi) {
        char first[96];
        size_t fl = (size_t)(semi - ranges);
        if (fl >= sizeof first) return false;
        memcpy(first, ranges, fl);
        first[fl] = 0;
        return lang_match_ranges(tag, first) && lang_match_ranges(tag, semi + 1);
    }
    for (const char *p = ranges; *p;) {
        char r[64];
        size_t l = 0;
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        while (*p && *p != ',') {
            if (*p != '"' && *p != '\'' && *p != '\\' && *p != ' ' && l < sizeof r - 1) r[l++] = *p;
            p++;
        }
        r[l] = 0;
        if (*p == ',') p++;
        if (l && lang_range_ok(tag, r)) return true;
    }
    return false;
}

/* (dir=auto: the first strong character of its text, not inside an element with a dir of its own; 0 none) */
static int dir_auto_scan(NodeId el);
/* (dir=auto: a slot in a shadow tree goes by what is assigned to it first) */
static int dir_auto_of(NodeId el)
{
    if (!el) return 0;
    const char *tn0 = dom_tag_name(el);
    if (tn0 && !strcmp(tn0, "slot")) {
        NodeId root = el;
        while (dom_parent(root)) root = dom_parent(root);
        uint32_t host = root != el && (g_dom.flags[dom_slot(root)] & DOMF_SHADOW_ROOT) ? g_dom.host[dom_slot(root)] : 0;
        if (host) {
            const char *name = dom_get_attr_str(el, "name");
            if (!name) name = "";
            for (NodeId c = dom_first_child(dom_id_of(host)); c; c = dom_next_sibling(c)) {
                int k = dom_kind(c);
                const char *ls = k == DOM_K_ELEMENT ? dom_get_attr_str(c, "slot") : NULL;
                if (strcmp(ls ? ls : "", name)) continue;
                int r = 0;
                if (k == DOM_K_TEXT) {
                    /* (a text node alone: as an element holding it) */
                    NodeId p = dom_parent(c);
                    (void)p;
                    uint32_t len = 0;
                    const unsigned char *t = (const unsigned char *)dom_text(c, &len);
                    for (uint32_t i = 0; t && i < len && !r; ) {
                        uint32_t ch = t[i];
                        int nb = ch < 0x80 ? 1 : ch < 0xE0 ? 2 : ch < 0xF0 ? 3 : 4;
                        if (nb == 2 && i + 1 < len) ch = ((ch & 0x1F) << 6) | (t[i + 1] & 0x3F);
                        else if (nb == 3 && i + 2 < len) ch = ((ch & 0x0F) << 12) | ((t[i + 1] & 0x3F) << 6) | (t[i + 2] & 0x3F);
                        i += (uint32_t)nb;
                        if ((ch >= 0x0590 && ch <= 0x08FF) || (ch >= 0xFB1D && ch <= 0xFDFF) || (ch >= 0xFE70 && ch <= 0xFEFF)) r = 2;
                        else if ((ch < 0x80 && isalpha((int)ch)) || (ch >= 0xC0 && ch < 0x0590 && ch != 0xD7 && ch != 0xF7) || (ch >= 0x0900 && ch < 0x2000) || (ch >= 0x3040 && ch < 0xFB00)) r = 1;
                    }
                } else if (k == DOM_K_ELEMENT) {
                    const char *t = dom_tag_name(c);
                    if (dom_get_attr_str(c, "dir") || (t && (!strcasecmp(t, "bdi") || !strcasecmp(t, "script") || !strcasecmp(t, "style") || !strcasecmp(t, "textarea")))) continue;
                    r = dir_auto_scan(c);
                }
                if (r) return r;
            }
        }
    }
    return dir_auto_scan(el);
}
static int dir_auto_scan(NodeId el)
{
    if (!el) return 0;
    uint32_t root = dom_slot(el);
    for (uint32_t s = dom_next_in_subtree(root, root); s && s != root; ) {
        NodeId id = dom_id_of(s);
        int k = dom_kind(id);
        if (k == DOM_K_ELEMENT) {
            const char *tn = dom_tag_name(id);
            if (dom_get_attr_str(id, "dir") || (tn && (!strcasecmp(tn, "bdi") || !strcasecmp(tn, "script") || !strcasecmp(tn, "style") || !strcasecmp(tn, "textarea")))) {
                /* (past its subtree) */
                uint32_t q = s;
                while (q && q != root && !g_dom.next[q]) q = g_dom.parent[q];
                if (!q || q == root) break;
                s = g_dom.next[q];
                continue;
            }
        } else if (k == DOM_K_TEXT) {
            uint32_t len = 0;
            const unsigned char *t = (const unsigned char *)dom_text(id, &len);
            for (uint32_t i = 0; t && i < len; ) {
                uint32_t c = t[i];
                int nb = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
                if (nb == 2 && i + 1 < len) c = ((c & 0x1F) << 6) | (t[i + 1] & 0x3F);
                else if (nb == 3 && i + 2 < len) c = ((c & 0x0F) << 12) | ((t[i + 1] & 0x3F) << 6) | (t[i + 2] & 0x3F);
                else if (nb == 4 && i + 3 < len) c = ((c & 0x07) << 18) | ((t[i + 1] & 0x3F) << 12) | ((t[i + 2] & 0x3F) << 6) | (t[i + 3] & 0x3F);
                i += (uint32_t)nb;
                if ((c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) || (c >= 0x10800 && c <= 0x10FFF) || (c >= 0x1E800 && c <= 0x1EFFF)) return 2;
                if ((c < 0x80 && isalpha((int)c)) || (c >= 0xC0 && c < 0x0590 && c != 0xD7 && c != 0xF7) || (c >= 0x0900 && c < 0x2000) || (c >= 0x3040 && c < 0xFB00)) return 1;
            }
        }
        s = dom_next_in_subtree(s, root);
    }
    return 0;
}
static int dir_of(const CssStyleDoc *D, int n)
{
    static CssAtom a_dir;
    if (!a_dir) a_dir = css_atom_intern("dir", 3);
    for (int k = n, guard = 0; k >= 0 && guard < 4096; k = D->parent[k], guard++) {
        const CssAtom *attrs = D->pool + D->attr_off[k];
        for (uint32_t j = 0; j < D->attr_n[k]; j++) {
            if (attrs[j] != a_dir) continue;
            const char *v = D->pool_val[D->attr_off[k] + j];
            if (v && !strcasecmp(v, "rtl")) return 2;
            if (v && !strcasecmp(v, "ltr")) return 1;
            if (v && !strcasecmp(v, "auto")) { int a = dir_auto_of(D->store_id[k]); return a ? a : 1; }
            break;
        }
    }
    return 1;
}

static bool attr_test(const CssStyleSet *S, const CssStyleDoc *D, int n, CssAtom name,
                      const AttrTest *t)
{
    (void)S;
    const CssAtom *attrs = D->pool + D->attr_off[n];
    for (uint32_t k = 0; k < D->attr_n[n]; k++) {
        if (attrs[k] != name) continue;
        if (t->op == CSS_ATTR_OP_EXISTS) return true;
        return css_attr_value_matches(t->op, t->ci, t->val, D->pool_val[D->attr_off[n] + k]);
    }
    return false;
}

static bool list_match(const CssStyleSet *S, const CssStyleDoc *D, int32_t li, int node);

/* :has(): some element in the relative position matches the argument.  An
 * anchor's answer holds for the pass (the document doesn't change in one):
 * main:has(x) span asks for it once per span, and each asking may look at every
 * element under it.  Per thread, direct-mapped: a collision only asks again. */
#define HAS_MEMO_SIZE 4096
typedef struct HasMemo {
    const CssStyleSet *set;
    uint64_t pass;
    uint32_t stamp;
    uint32_t stamps[HAS_MEMO_SIZE];
    uint64_t keys[HAS_MEMO_SIZE];
    uint8_t vals[HAS_MEMO_SIZE];
} HasMemo;
static _Thread_local HasMemo *t_has_memo;

static bool has_scan(const CssStyleSet *S, const CssStyleDoc *D, const CComp *c, int n);

/* A relative selector being scanned: where its first compound must stand. */
static __thread const CComp *t_ha_parts;
static __thread int t_ha_node, t_ha_comb;
static bool chain_match(const CssStyleSet *S, const CssStyleDoc *D, const CChain *ch, int node);

/* (chain ci costly to match: a :has() in it, or a list (:is() / :where() / :not() / of S) with combinators in
 * it, at any depth) */
static uint8_t chain_has_has(const CssStyleSet *S, uint32_t ci, int depth)
{
    if (depth > 8) return 1;
    const CChain *ch = &S->chains[ci];
    if (depth > 0 && ch->n > 1) return 1;
    for (uint32_t i = 0; i < ch->n; i++) {
        const CComp *c = &S->comps[ch->first + i];
        if (c->has >= 0) return 1;
        int32_t ls[3] = { c->where, c->not_list, c->nth_of };
        for (int k = 0; k < 3; k++) {
            if (ls[k] < 0) continue;
            const CList *l = &S->lists[ls[k]];
            for (uint32_t j = 0; j < l->n; j++)
                if (chain_has_has(S, S->atoms[l->first + j], depth + 1)) return 1;
        }
    }
    return 0;
}

/* (more than one compound after the relative combinator: "+ div .test") */
static bool has_list_deep(const CssStyleSet *S, int32_t li)
{
    if (li < 0) return false;
    const CList *l = &S->lists[li];
    for (uint32_t i = 0; i < l->n; i++)
        if (S->chains[S->atoms[l->first + i]].n > 1) return true;
    return false;
}

/* More than one compound: the last anywhere it can reach, the first in its place. */
static bool has_deep(const CssStyleSet *S, const CssStyleDoc *D, const CComp *c, int n)
{
    int lo = D->rank[n] + 1, hi = D->sub_end[n];
    if (c->has_comb == '+' || c->has_comb == '~') {
        if (D->parent[n] < 0) return false;
        lo = D->sub_end[n];
        hi = D->sub_end[D->parent[n]];
    }
    const CComp *sp = t_ha_parts;
    int sn = t_ha_node, sc = t_ha_comb;
    bool hit = false;
    const CList *l = &S->lists[c->has];
    for (uint32_t i = 0; i < l->n && !hit; i++) {
        const CChain *ch = &S->chains[S->atoms[l->first + i]];
        for (int r = lo; r < hi && !hit; r++) {
            int j = D->ord[r];
            if (!D->is_elem[j]) continue;
            t_ha_parts = S->comps + ch->first;
            t_ha_node = n;
            t_ha_comb = c->has_comb;
            hit = chain_match(S, D, ch, j);
        }
    }
    t_ha_parts = sp;
    t_ha_node = sn;
    t_ha_comb = sc;
    return hit;
}

/* (a loose match, for_candidates': every :has() and :not() taken to be true (none is looked at under a :not()):
 * a chain matching so may match, one not cannot) */
static __thread int t_relax;
static bool has_match(const CssStyleSet *S, const CssStyleDoc *D, const CComp *c, int n)
{
    if (t_relax) return true;
    if (c->has_comb == '+' && !has_list_deep(S, c->has)) return D->next_elem[n] >= 0 && list_match(S, D, c->has, D->next_elem[n]);
    HasMemo *m = t_has_memo;
    if (!m) {
        m = t_has_memo = (HasMemo *)calloc(1, sizeof(HasMemo));
        if (!m) return has_scan(S, D, c, n);
    }
    if (m->set != S || m->pass != D->pass) {
        m->set = S;
        m->pass = D->pass;
        m->stamp++;
    }
    /* (each :has() has a list of its own: it says how they are related too) */
    uint64_t key = ((uint64_t)(uint32_t)c->has << 32) | (uint32_t)n;
    uint32_t slot = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 52);
    if (m->stamps[slot] == m->stamp && m->keys[slot] == key) return m->vals[slot] != 0;
    bool hit = has_scan(S, D, c, n);
    /* (the scan may have asked for others: this slot's its own now) */
    m->stamps[slot] = m->stamp;
    m->keys[slot] = key;
    m->vals[slot] = hit;
    return hit;
}

static bool has_scan(const CssStyleSet *S, const CssStyleDoc *D, const CComp *c, int n)
{
    if (has_list_deep(S, c->has)) return has_deep(S, D, c, n);
    switch (c->has_comb) {
    case '+':
        return D->next_elem[n] >= 0 && list_match(S, D, c->has, D->next_elem[n]);
    case '~':
        for (int k = D->next_elem[n]; k >= 0; k = D->next_elem[k])
            if (list_match(S, D, c->has, k)) return true;
        return false;
    case '>':
        for (int r = D->rank[n] + 1, k; r < D->sub_end[n]; r = D->sub_end[k]) {
            k = D->ord[r];
            if (D->is_elem[k] && D->parent[k] == n && list_match(S, D, c->has, k)) return true;
        }
        return false;
    default: {
        int end = D->sub_end[n];
        for (int r = D->rank[n] + 1; r < end; r++) {
            int k = D->ord[r];
            if (D->is_elem[k] && list_match(S, D, c->has, k)) return true;
        }
        return false;
    }
    }
}

static __thread int t_vis_link = -2;   /* (the element being styled's innermost link, itself or up: :visited there alone; -2 any) */
static bool comp_match(const CssStyleSet *S, const CssStyleDoc *D, const CComp *c, int n)
{
    if (n < 0 || !D->is_elem[n]) return false;
    if (c->never) return false;
    if (c->state && (D->state[n] & c->state) != c->state) return false;
    if (c->root && D->tag[n] != S->atom_html) return false;
    /* (the document's element only: an html element further in is not the root) */
    if (c->root && D->parent && D->parent[n] >= 0 && D->is_elem[D->parent[n]]) return false;
    if (c->node_id == 0xFFFFFFFFu) {
        /* (in no shadow tree) */
        if (D->store_id && D->store_id[n]) {
            NodeId r_ = D->store_id[n];
            while (dom_parent(r_)) r_ = dom_parent(r_);
            if (r_ != D->store_id[n] && (dom_flags(r_) & DOMF_SHADOW_ROOT)) return false;
        }
    } else if (c->node_id && (!D->store_id || D->store_id[n] != c->node_id)) return false;
    if (c->slotted_id && (!D->store_id || !sd_slotted_in(D->store_id[n], c->slotted_id))) return false;
    if (c->tag_upper && D->store_id && D->store_id[n] && !dom_is_html_document(dom_owner(D->store_id[n]))) {
        /* (XML names are case-sensitive: capitals in the selector, none in the name) */
        const char *ln = dom_local_name(D->store_id[n]);
        bool up = false;
        for (const char *q = ln; q && *q && !up; q++) up = *q >= 'A' && *q <= 'Z';
        if (!up) return false;
    }
    if (c->link && !(D->flags[n] & DF_LINK)) return false;
    if (c->link == 2 && (D->flags[n] & DF_VISITED)) return false;
    if (c->link == 3 && !(D->flags[n] & DF_VISITED)) return false;
    if (c->link == 3 && t_vis_link != -2 && n != t_vis_link) return false;
    if (c->id && D->id[n] != c->id) return false;
    if (c->id && c->id_raw && D->store_id && D->store_id[n]) {
        const char *ev = dom_get_attr_str(D->store_id[n], "id");
        if (ev && strcmp(ev, c->id_raw) && !sd_quirks_of(D->store_id[n])) return false;
    }
    const CssAtom *cls = D->pool + D->cls_off[n];
    for (uint32_t i = 0; i < c->cls_n; i++)
        if (!has_atom(cls, D->cls_n[n], S->atoms[c->cls_off + i])) return false;
    if (c->cls_n && D->store_id && D->store_id[n] && (c->cls_upper || dom_cls_upper(dom_slot(D->store_id[n]))) &&
        !sd_classes_exact(D->store_id[n], c->cls_raw)) return false;
    const CssAtom *attrs = D->pool + D->attr_off[n];
    if (c->attr_vals) {
        for (uint32_t i = 0; i < c->attr_n; i++)
            if (!attr_test(S, D, n, S->atoms[c->attr_off + i], &S->atests[c->atest_off + i]))
                return false;
    } else {
        for (uint32_t i = 0; i < c->attr_n; i++)
            if (!has_atom(attrs, D->attr_n[n], S->atoms[c->attr_off + i])) return false;
    }
    if (c->empty && (D->flags[n] & DF_HAS_CHILD)) return false;
    if (c->hs_sel) {
        extern bool (*g_dom_slot_flattened_match)(NodeId el, const char *sel);
        if (!g_dom_slot_flattened_match || !D->store_id || !g_dom_slot_flattened_match(D->store_id[n], c->hs_sel)) return false;
    }
    if (c->anim_img) {
        extern bool (*g_dom_animated_image)(NodeId el);
        if (!g_dom_animated_image || !D->store_id || !g_dom_animated_image(D->store_id[n])) return false;
    }
    if (c->ce_defined) {
        extern bool (*g_dom_ce_defined)(NodeId el);
        if (g_dom_ce_defined && D->store_id && !g_dom_ce_defined(D->store_id[n])) return false;
    }
    if (c->dir_val && (c->dir_val == 3 || dir_of(D, n) != c->dir_val)) return false;
    if (c->lang_ranges && !lang_match(D, n, c->lang_ranges)) return false;
    if (c->child_pos) {
        if (c->child_pos == 3) {
            if (D->pos_first[n] != 1 || D->pos_last[n] != 1) return false;
        } else if ((c->child_pos == 2 ? D->pos_last[n] : D->pos_first[n]) != 1) return false;
    }
    if (c->type_pos) {
        if (c->type_pos == 3) {
            if (D->type_first[n] != 1 || D->type_last[n] != 1) return false;
        } else if ((c->type_pos == 2 ? D->type_last[n] : D->type_first[n]) != 1) return false;
    }
    if (c->nth_kind) {
        bool same_type = c->nth_kind >= 3;
        bool from_end = (c->nth_kind % 2) == 0;
        int pos = same_type ? (from_end ? D->type_last[n] : D->type_first[n])
                            : (from_end ? D->pos_last[n] : D->pos_first[n]);
        if (c->nth_of >= 0) {
            /* (of S: it matching S, its place among the siblings that do; matched exactly when loose: a count of
             *  loose matches is not one that may match) */
            int rl_ = t_relax;
            t_relax = 0;
            bool self_ = list_match(S, D, c->nth_of, n);
            pos = 1;
            for (int32_t k = from_end ? D->next_elem[n] : D->prev_elem[n]; self_ && k >= 0; k = from_end ? D->next_elem[k] : D->prev_elem[k])
                if (list_match(S, D, c->nth_of, k)) pos++;
            t_relax = rl_;
            if (!self_) return false;
        }
        if (!nth_matches(c->nth_a, c->nth_b, pos)) return false;
    }
    if (c->not_active) {
        bool hit = (D->state[n] & c->not_state) == c->not_state;
        if (c->not_has_tag && D->tag[n] != c->not_tag) hit = false;
        if (hit && c->not_has_id && D->id[n] != c->not_id) hit = false;
        for (uint32_t i = 0; hit && i < c->ncls_n; i++)
            if (!has_atom(cls, D->cls_n[n], S->atoms[c->ncls_off + i])) hit = false;
        for (uint32_t i = 0; hit && i < c->nattr_n; i++) {
            if (c->nattr_vals) {
                if (!attr_test(S, D, n, S->atoms[c->nattr_off + i], &S->atests[c->natest_off + i]))
                    hit = false;
            } else if (!has_atom(attrs, D->attr_n[n], S->atoms[c->nattr_off + i])) hit = false;
        }
        if (hit) return false;
    }
    if (c->tag && D->tag[n] != c->tag) return false;
    if (c->where >= 0 && !list_match(S, D, c->where, n)) return false;
    if (c->not_list >= 0 && !t_relax && list_match(S, D, c->not_list, n)) return false;
    if (c->has >= 0 && !has_match(S, D, c, n)) return false;
    return true;
}

/* Right-to-left with backtracking over descendant / general-sibling
 * combinators.  `budget` bounds pathological selector/DOM combinations. */
static bool ha_anchored(const CssStyleDoc *D, int cur)
{
    int n = t_ha_node;
    switch (t_ha_comb) {
    case '+': return D->next_elem[n] == cur;
    case '~': return D->rank[cur] > D->rank[n] && D->parent[cur] == D->parent[n];
    case '>': return D->parent[cur] == n;
    default: return D->rank[cur] > D->rank[n] && D->rank[cur] < D->sub_end[n];
    }
}

static bool chain_match_from(const CssStyleSet *S, const CssStyleDoc *D, const CComp *parts,
                             int i, int cur, int *budget)
{
    if (cur < 0 || --*budget < 0) return false;
    if (!comp_match(S, D, &parts[i], cur)) return false;
    if (i == 0) return parts != t_ha_parts || ha_anchored(D, cur);
    switch (parts[i].comb) {
    case CSS_COMB_CHILD:
        return chain_match_from(S, D, parts, i - 1, D->parent[cur], budget);
    case CSS_COMB_ADJACENT:
        return chain_match_from(S, D, parts, i - 1, D->prev_elem[cur], budget);
    case CSS_COMB_SIBLING:
        for (int sib = D->prev_elem[cur]; sib >= 0; sib = D->prev_elem[sib]) {
            if (chain_match_from(S, D, parts, i - 1, sib, budget)) return true;
            if (*budget < 0) return false;
        }
        return false;
    default:
        for (int anc = D->parent[cur]; anc >= 0; anc = D->parent[anc]) {
            if (chain_match_from(S, D, parts, i - 1, anc, budget)) return true;
            if (*budget < 0) return false;
        }
        return false;
    }
}

static bool chain_match(const CssStyleSet *S, const CssStyleDoc *D, const CChain *ch, int node)
{
    if (ch->never) return false;
    int budget = 20000;
    return chain_match_from(S, D, S->comps + ch->first, ch->n - 1, node, &budget);
}

static bool list_match(const CssStyleSet *S, const CssStyleDoc *D, int32_t li, int node)
{
    const CList *l = &S->lists[li];
    for (uint32_t i = 0; i < l->n; i++) {
        if (chain_match(S, D, &S->chains[S->atoms[l->first + i]], node)) return true;
    }
    return false;
}

/* ============================================================================
 * Buckets
 * ============================================================================ */

typedef struct KeyItem { uint64_t key; uint32_t item; } KeyItem;

static int keyitem_cmp(const void *a, const void *b)
{
    const KeyItem *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return x->item < y->item ? -1 : (x->item > y->item);
}

static inline uint32_t key_hash(uint64_t k)
{
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33;
    return (uint32_t)k;
}

/* (ki sorted: base, the first nbase of them, already in order (an
 * extension's: its base's sorted keys) and the rest sorted alone, then the
 * two merged; ki holds the sorted keys after) */
static void bucket_sort(KeyItem *ki, size_t n, const KeyItem *base, size_t nbase)
{
    if (!base || nbase > n) { qsort(ki, n, sizeof(KeyItem), keyitem_cmp); return; }
    size_t nn = n - nbase;
    KeyItem *add = (KeyItem *)malloc((nn + 1) * sizeof(KeyItem));
    if (!add) { qsort(ki, n, sizeof(KeyItem), keyitem_cmp); return; }
    memcpy(add, ki + nbase, nn * sizeof(KeyItem));
    qsort(add, nn, sizeof(KeyItem), keyitem_cmp);
    size_t i = 0, j = 0, o = 0;
    while (i < nbase && j < nn) ki[o++] = keyitem_cmp(&base[i], &add[j]) <= 0 ? base[i++] : add[j++];
    while (i < nbase) ki[o++] = base[i++];
    while (j < nn) ki[o++] = add[j++];
    free(add);
}

static void bucket_build(BucketMap *m, KeyItem *ki, size_t n, uint32_t *uni, uint32_t nuni, const KeyItem *base, size_t nbase)
{
    bucket_sort(ki, n, base, nbase);
    size_t distinct = 0;
    for (size_t i = 0; i < n; i++) if (i == 0 || ki[i].key != ki[i - 1].key) distinct++;
    uint32_t cap = 16;
    while (cap < distinct * 2 + 1) cap *= 2;
    m->slots = calloc(cap, sizeof(BucketSlot));
    m->mask = cap - 1;
    m->items = malloc((n + 1) * sizeof(uint32_t));
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && ki[j].key == ki[i].key) { m->items[j] = ki[j].item; j++; }
        uint32_t h = key_hash(ki[i].key) & m->mask;
        while (m->slots[h].n) h = (h + 1) & m->mask;
        m->slots[h].key = ki[i].key;
        m->slots[h].off = (uint32_t)i;
        m->slots[h].n = (uint32_t)(j - i);
        i = j;
    }
    m->universal = uni;
    m->universal_n = nuni;
}

static inline const BucketSlot *bucket_find(const BucketMap *m, int kind, CssAtom a)
{
    uint64_t key = ((uint64_t)kind << 32) | a;
    uint32_t h = key_hash(key) & m->mask;
    while (m->slots[h].n) {
        if (m->slots[h].key == key) return &m->slots[h];
        h = (h + 1) & m->mask;
    }
    return NULL;
}

static void bucket_free(BucketMap *m)
{
    free(m->slots); free(m->items); free(m->universal);
}

/* Key of a chain's rightmost compound; false = universal bucket.  A type's namespace test ("-cb-ns", which every
 * element has while a rule uses one) keys last: "m|mo" by its tag, "m|*" universal.  Keyed by it, the user agent's
 * MathML rules (129 chains) were tested on every element: 80% of a Gemini chat switch's 6.6M selector tests.
 * CYBER_NS_KEY=0: by it, as before */
static bool chain_key(const CssStyleSet *S, const CChain *ch, uint64_t *key)
{
    static int env = -1;
    static CssAtom ns_atom;
    if (env < 0) { const char *e_ = getenv("CYBER_NS_KEY"); ns_atom = atom_cstr("-cb-ns"); env = !(e_ && e_[0] == '0'); }
    const CComp *c = &S->comps[ch->first + ch->n - 1];
    if (c->id) { *key = ((uint64_t)K_ID << 32) | c->id; return true; }
    if (c->cls_n) { *key = ((uint64_t)K_CLS << 32) | S->atoms[c->cls_off]; return true; }
    if (c->attr_n) {
        if (!env) { *key = ((uint64_t)K_ATTR << 32) | S->atoms[c->attr_off]; return true; }
        for (uint32_t k = 0; k < c->attr_n; k++)
            if (S->atoms[c->attr_off + k] != ns_atom) { *key = ((uint64_t)K_ATTR << 32) | S->atoms[c->attr_off + k]; return true; }
    }
    if (c->tag) { *key = ((uint64_t)K_TAG << 32) | c->tag; return true; }
    if (c->root) { *key = ((uint64_t)K_TAG << 32) | S->atom_html; return true; }
    return false;
}

/* Keys of a chain, any one of which an element it matches has: its rightmost compound's own, or else, where that
 * compound has an :is() / :where(), each of its selectors' (an element matching one has that one's).  0: none (the
 * universal bucket); at most max.  A chain under two keys an element has both of is visited twice: its rule is
 * counted once (on_rule_hit, on_after_hit).  Gemini's ":where(.theme-host) ...", ":where(:is(:where(.md-content),
 * .__cb_s)) > ...", "... + :where(:is(h1,h2,...))" were in none, tested on every element styled.
 * CYBER_CHAIN_KEYS=0: the own key only */
static int chain_keys(const CssStyleSet *S, const CChain *ch, uint64_t *keys, int max, int depth)
{
    static int env = -1;
    if (env < 0) { const char *e_ = getenv("CYBER_CHAIN_KEYS"); env = !(e_ && e_[0] == '0'); }
    if (max < 1) return 0;
    if (chain_key(S, ch, &keys[0])) return 1;
    const CComp *c = &S->comps[ch->first + ch->n - 1];
    if (!env || c->where < 0 || depth > 4 || !S->lists || !S->chains) return 0;
    const CList *l = &S->lists[c->where];
    if (!l->n) return 0;
    int n = 0;
    for (uint32_t i = 0; i < l->n; i++) {
        uint64_t sub[8];
        int k = chain_keys(S, &S->chains[S->atoms[l->first + i]], sub, 8, depth + 1);
        if (!k) return 0;
        for (int j = 0; j < k; j++) {
            bool dup = false;
            for (int x = 0; x < n && !dup; x++) dup = keys[x] == sub[j];
            if (dup) continue;
            if (n >= max) return 0;
            keys[n++] = sub[j];
        }
    }
    return n;
}

/* ============================================================================
 * StyleSet build
 * ============================================================================ */

static bool chain_positional(const CssStyleSet *S, uint32_t ci, uint8_t *memo);

static bool list_positional(const CssStyleSet *S, int32_t li, uint8_t *memo)
{
    const CList *l = &S->lists[li];
    for (uint32_t k = 0; k < l->n; k++)
        if (chain_positional(S, S->atoms[l->first + k], memo)) return true;
    return false;
}

static bool chain_positional(const CssStyleSet *S, uint32_t ci, uint8_t *memo)
{
    if (memo[ci]) return memo[ci] == 2;
    memo[ci] = 1;
    const CChain *ch = &S->chains[ci];
    bool pos = false;
    if (!ch->never) {
        for (uint32_t i = 0; i < ch->n && !pos; i++) {
            const CComp *c = &S->comps[ch->first + i];
            if (c->child_pos || c->dir_val || c->lang_ranges || c->type_pos || c->nth_kind || c->empty ||
                c->comb == CSS_COMB_ADJACENT || c->comb == CSS_COMB_SIBLING || c->has >= 0) pos = true;
            else if (c->where >= 0 && list_positional(S, c->where, memo)) pos = true;
            else if (c->not_list >= 0 && list_positional(S, c->not_list, memo)) pos = true;   /* (:not(:first-child) too) */
        }
    }
    memo[ci] = pos ? 2 : 1;
    return pos;
}

typedef struct RuleCtx { int32_t g; I32Vec *out; } RuleCtx;
static void rule_branch(Builder *b, const char *branch, void *ud)
{
    RuleCtx *rc = ud;
    int32_t ch = compile_chain(b, branch, rc->g);
    if (ch >= 0) VEC_PUSH(*rc->out, ch);
}

/* Legacy ::after branch parsing (layout_pseudo_branch_matches): the branch
 * must end with "::after" (or ":after"); the base before it is compiled. */
/* s's first occurrence of kw, ignoring ASCII case (NULL: none). */
static char *ci_strstr(char *s, const char *kw)
{
    /* (ASCII folding by hand: msvcrt's strncasecmp goes through the locale,
     *  and this runs per keyword per selector while sheets compile) */
    unsigned char k0 = (unsigned char)kw[0];
    if (k0 >= 'A' && k0 <= 'Z') k0 += 32;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c != k0) continue;
        size_t i = 1;
        for (; kw[i]; i++) {
            unsigned char a = (unsigned char)s[i], b = (unsigned char)kw[i];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (!kw[i]) return s;
    }
    return NULL;
}

/* Whether sel names any pseudo-element the ::after branches below handle:
 * one pass over its colons, in place of a search per keyword. */
static bool sel_has_pseudo_kw(const char *sel)
{
    static const char *const kws[] = { "after", "before", "first-letter", "first-line", "marker", "scroll-",
                                       "slider-", "backdrop", "interest-button", "checkmark", "-webkit-cyber-menu-icon" };
    for (const char *p = strchr(sel, ':'); p; p = strchr(p + 1, ':')) {
        const char *q = p + 1;
        for (size_t i = 0; i < sizeof kws / sizeof kws[0]; i++) {
            const char *k = kws[i];
            size_t j = 0;
            for (; k[j]; j++) {
                unsigned char c = (unsigned char)q[j];
                if (c >= 'A' && c <= 'Z') c += 32;
                if (c != (unsigned char)k[j]) break;
            }
            if (!k[j]) return true;
        }
    }
    return false;
}

static int32_t after_base_list(Builder *b, const char *branch, size_t blen, int kind)
{
    static const char *const kw2[] = { "::after", "::before", "::first-letter", "::first-line", "::marker",
        "::scroll-marker", "::scroll-marker:target-current", "::scroll-marker-group", "::scroll-button(*)",
        "::scroll-button(up)", "::scroll-button(down)", "::scroll-button(left)", "::scroll-button(right)",
        /* (these from here on are the kinds k_after_kind gives) */
        "::scroll-marker:checked", "::scroll-button(block-start)", "::scroll-button(block-end)",
        "::scroll-button(inline-start)", "::scroll-button(inline-end)",
        "::slider-track", "::slider-fill", "::slider-thumb",
        /* (a button's :enabled, :disabled: (*), up, down, left, right, then the logical ones) */
        "::scroll-button(*):enabled", "::scroll-button(up):enabled", "::scroll-button(down):enabled", "::scroll-button(left):enabled", "::scroll-button(right):enabled", "::scroll-button(block-start):enabled", "::scroll-button(block-end):enabled", "::scroll-button(inline-start):enabled", "::scroll-button(inline-end):enabled", "::scroll-button(*):disabled", "::scroll-button(up):disabled", "::scroll-button(down):disabled", "::scroll-button(left):disabled", "::scroll-button(right):disabled", "::scroll-button(block-start):disabled", "::scroll-button(block-end):disabled", "::scroll-button(inline-start):disabled", "::scroll-button(inline-end):disabled",
        "::column::scroll-marker", "::column::scroll-marker:target-current",
        /* (a ::before's or ::after's own ::marker) */
        "::after::marker", "::before::marker",
        /* (a top layer element's backdrop) */
        "::backdrop",
        /* (an interest invoker's button, after it) */
        "::interest-button",
        /* (an option's checkmark, before its ::before) */
        "::checkmark",
        /* (the UA's: a submenu's menuitem's expand icon, after its ::after) */
        "::-webkit-cyber-menu-icon" };
    char buf[512];
    if (blen == 0 || blen >= sizeof(buf)) return -1;
    memcpy(buf, branch, blen);
    buf[blen] = '\0';
    const char *kw = kw2[kind];
    char *pseudo = ci_strstr(buf, kw);
    size_t kwlen = strlen(kw);
    if (!pseudo) { kw = kw2[kind] + 1; pseudo = ci_strstr(buf, kw); kwlen = strlen(kw); }
    if (!pseudo) return -1;
    char *tail = pseudo + kwlen;
    while (*tail && isspace((unsigned char)*tail)) tail++;
    if (*tail) return -1;
    /* ("div :after": a descendant's, as "div *:after") */
    bool desc = pseudo > buf && isspace((unsigned char)pseudo[-1]);
    *pseudo = '\0';
    size_t l = strlen(buf);
    if (desc && l + 3 < sizeof(buf)) {
        while (l > 0 && isspace((unsigned char)buf[l - 1])) l--;
        if (l > 0 && buf[l - 1] != ',') { memcpy(buf + l, " *", 3); l += 2; }
    }
    while (l > 0 && isspace((unsigned char)buf[l - 1])) buf[--l] = '\0';
    char *base = buf;
    while (*base && isspace((unsigned char)*base)) base++;
    if (!*base) base = "*";   /* (a bare pseudo-element: every element's) */
    return compile_list(b, base);
}

/* A builder vector holding a copy of n elements of src. */
#define VEC_FROM(vec, src, count) do { \
    (vec).n = (vec).cap = (count); \
    (vec).v = (vec).cap ? malloc((vec).cap * sizeof(*(vec).v)) : NULL; \
    if ((vec).cap) memcpy((vec).v, (src), (vec).cap * sizeof(*(vec).v)); \
} while (0)

static void *dup_array(const void *src, size_t bytes)
{
    void *p = malloc(bytes ? bytes : 1);
    if (bytes) memcpy(p, src, bytes);
    return p;
}

typedef VEC(KeyItem) KeyVec;
typedef VEC(uint32_t) U32Vec;
typedef VEC(CAfter) AfterVec;
/* (where a rule's compiled branches go: the bucket inputs, its ::after
 *  branches; after_owned, chains whose owner is an after's index) */
typedef struct RuleOut {
    KeyVec *keys; U32Vec *uni; KeyVec *akeys; U32Vec *auni; AfterVec *afters;
    I32Vec *rchains; I32Vec *after_owned;
} RuleOut;

/* Rule r of sheet s (the set's rule g) into builder b. */
static void compile_rule(Builder *b, CssStyleSet *S, CssStylesheet *sheet, int s, int r, int g,
                         double vw, double vh, RuleOut *o)
{
    CssRule *rule = &sheet->rules[r];
    CRule *cr = &S->rules[g];
    cr->rule = rule;
    cr->sheet = s;
    cr->index = r;
    cr->ua = sheet->user_agent;
    cr->shadow = rule->shadow != 0;
    /* (a shadow root's adopted sheet, scoped by its host's class: it reaches into the tree) */
    if (rule->selector_text && strstr(rule->selector_text, "cyber-scope-")) rule->scoped = 1;
    cr->aspect = -1;
    cr->scope = -1;
    cr->visited_only = rule->selector_text && strstr(rule->selector_text, "visited") && sel_visited_only(rule->selector_text);
    if (!rule->selector_text || !rule->selector_text[0]) return;
    const char *sel = rule->selector_text;

    /* Aspect base: everything before the first ":before"/":after". */
    const char *pseudo = strstr(sel, ":before");
    if (!pseudo) pseudo = strstr(sel, ":after");
    if (pseudo) {
        size_t base_len = (size_t)(pseudo - sel);
        while (base_len > 0 && isspace((unsigned char)sel[base_len - 1])) base_len--;
        size_t start = 0;
        while (start < base_len && isspace((unsigned char)sel[start])) start++;
        if (base_len > start) {
            char *base = malloc(base_len - start + 1);
            memcpy(base, sel + start, base_len - start);
            base[base_len - start] = '\0';
            cr->aspect = compile_list(b, base);
            free(base);
        }
    }

    if (!css_rule_media_matches(rule, vw, vh)) return;
    if (rule->scope_root) cr->scope = compile_list(b, rule->scope_root);

    /* Normal branches into the rule buckets. */
    o->rchains->n = 0;
    RuleCtx rc = { g, o->rchains };
    for_each_branch(b, sel, rule_branch, &rc);
    for (size_t k = 0; k < o->rchains->n; k++) {
        const CChain *ch = &b->chains.v[o->rchains->v[k]];
        if (ch->never) continue;
        /* Key from the builder arrays (S not populated yet). */
        CssStyleSet tmp = { .comps = b->comps.v, .atoms = b->atoms.v, .atests = b->atests.v, .atom_html = S->atom_html,
                            .lists = b->lists.v, .chains = b->chains.v };
        uint64_t keys_[8];
        int nk_ = chain_keys(&tmp, ch, keys_, 8, 0);
        for (int j = 0; j < nk_; j++) { KeyItem ki = { keys_[j], (uint32_t)o->rchains->v[k] }; VEC_PUSH(*o->keys, ki); }
        if (!nk_) VEC_PUSH(*o->uni, (uint32_t)o->rchains->v[k]);
    }

    /* ::after branches (naive comma split, as the legacy code did). */
    if (sel_has_pseudo_kw(sel)) {
        const char *bp = sel;
        while (*bp) {
            const char *comma = bp;
            for (int dp = 0; *comma && (dp > 0 || *comma != ','); comma++)
                dp += *comma == '(' ? 1 : *comma == ')' && dp > 0 ? -1 : 0;
            if (!*comma) comma = NULL;
            size_t blen = comma ? (size_t)(comma - bp) : strlen(bp);
            while (blen > 0 && isspace((unsigned char)*bp)) { bp++; blen--; }
            while (blen > 0 && isspace((unsigned char)bp[blen - 1])) blen--;
            if (blen > 0) {
                /* (logical buttons as physical: horizontal flow, all layout has) */
                static const unsigned char k_after_kind[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 6, 26, 27, 28, 29, 13, 14, 15,
                                                              16, 17, 18, 19, 20, 30, 31, 32, 33, 21, 22, 23, 24, 25, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45 };
                int32_t is_before = 0, li = -1;
                for (int kk = 0; li < 0 && kk < (int)sizeof k_after_kind; kk++) {
                    /* (only those whose kind of name is in it) */
                    if (kk >= 5 && kk < 18 && !ci_strstr((char *)sel, ":scroll-")) continue;
                    if ((kk == 5 || kk == 6 || kk == 13) && ci_strstr((char *)sel, "::column::")) continue;   /* (a column's, not the element's) */
                    if (kk >= 18 && kk < 21 && !ci_strstr((char *)sel, ":slider-")) continue;
                    if (kk >= 21 && kk < 39 && !ci_strstr((char *)sel, ":scroll-button")) continue;
                    if (kk >= 39 && kk < 41 && !ci_strstr((char *)sel, "::column::scroll-marker")) continue;
                    bool pm_ = ci_strstr((char *)sel, "::after::marker") || ci_strstr((char *)sel, "::before::marker");
                    if (kk >= 41 && kk < 43 && !pm_) continue;
                    if (kk == 43 && !ci_strstr((char *)sel, "::backdrop")) continue;
                    if (kk == 44 && !ci_strstr((char *)sel, "::interest-button")) continue;
                    if (kk == 45 && !ci_strstr((char *)sel, "::checkmark")) continue;
                    if (kk == 46 && !ci_strstr((char *)sel, "::-webkit-cyber-menu-icon")) continue;
                    if (kk == 4 && pm_) continue;   /* (the pseudo-element's marker, not the element's) */
                    li = after_base_list(b, bp, blen, kk);
                    is_before = k_after_kind[kk];
                }
                if (li >= 0) {
                    CAfter af = { g, 0, is_before };
                    if (blen < 512) {
                        char specbuf[512];
                        memcpy(specbuf, bp, blen);
                        specbuf[blen] = '\0';
                        int pc = css_sel_parse_chain(specbuf, b->parts, CSS_MAX_SIMPLE_PARTS);
                        af.spec = css_sel_chain_specificity(b->parts, pc);
                    }
                    int32_t aid = (int32_t)o->afters->n;
                    VEC_PUSH(*o->afters, af);
                    CList l = b->lists.v[li];
                    for (uint32_t k = 0; k < l.n; k++) {
                        int32_t ci = (int32_t)b->atoms.v[l.first + k];
                        CChain *ch = &b->chains.v[ci];
                        ch->owner = aid;
                        if (o->after_owned) VEC_PUSH(*o->after_owned, ci);
                        if (ch->never) continue;
                        CssStyleSet tmp = { .comps = b->comps.v, .atoms = b->atoms.v, .atests = b->atests.v, .atom_html = S->atom_html,
                                            .lists = b->lists.v, .chains = b->chains.v };
                        uint64_t keys_[8];
                        int nk_ = chain_keys(&tmp, ch, keys_, 8, 0);
                        for (int j = 0; j < nk_; j++) { KeyItem ki = { keys_[j], (uint32_t)ci }; VEC_PUSH(*o->akeys, ki); }
                        if (!nk_) VEC_PUSH(*o->auni, (uint32_t)ci);
                    }
                }
            }
            if (!comma) break;
            bp = comma + 1;
        }
    }
}

/* Compiling a big sheet set in parallel (github.com: 26 sheets, 29,890
 * rules, ~48 ms of its first layout on one thread): contiguous runs of
 * rules, each into a builder of its own on the job threads, then appended
 * in order, every index shifted by what came before, so the set is the one
 * the serial compile makes.  CYBER_COMPILE_PAR=0: serial. */
typedef struct CompileChunk {
    CssStyleSet *S;
    CssStylesheet *const *sheets;
    const int *rs, *rr;          /* (each rule's sheet and index; its g is g0 + i) */
    int g0, i0, i1;
    double vw, vh;
    Builder b;
    KeyVec keys, akeys; U32Vec uni, auni; AfterVec afters; I32Vec rchains, after_owned;
} CompileChunk;

static void compile_chunk_job(Job *j)
{
    CompileChunk *c = &((CompileChunk *)j->ctx)[j->a];
    c->b.parts = malloc(sizeof(CssSelectorPart) * CSS_MAX_SIMPLE_PARTS);
    RuleOut o = { &c->keys, &c->uni, &c->akeys, &c->auni, &c->afters, &c->rchains, &c->after_owned };
    for (int i = c->i0; i < c->i1; i++)
        compile_rule(&c->b, c->S, c->sheets[c->rs[i]], c->rs[i], c->rr[i], c->g0 + i, c->vw, c->vh, &o);
    free(c->b.parts);
    c->b.parts = NULL;
}
static void compile_root_job(Job *j)
{
    for (uint32_t i = 0; i < j->b; i++) job_spawn(job_new(compile_chunk_job, j, j->ctx, i, 0));
}

static bool compile_parallel(Builder *b, CssStyleSet *S, CssStylesheet *const *sheets, int count,
                             const unsigned char *have, int g0, int nrules, double vw, double vh, RuleOut *out)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_COMPILE_PAR"); on = !(e && e[0] == '0'); }
    int n = nrules - g0;
    int nt = job_thread_count();
    /* (print mode is the calling thread's: media queries asked of it there) */
    if (!on || n < 4000 || nt < 2 || g_css_print.on) return false;
    int P = nt < 8 ? nt : 8;
    int *rs = malloc((size_t)n * sizeof(int)), *rr = malloc((size_t)n * sizeof(int));
    CompileChunk *cs = calloc((size_t)P, sizeof(CompileChunk));
    if (!rs || !rr || !cs) { free(rs); free(rr); free(cs); return false; }
    int k = 0;
    for (int s = 0; s < count && k < n; s++) {
        if (have[s] || !sheets[s]) continue;
        for (int r = 0; r < sheets[s]->rule_count && k < n; r++, k++) { rs[k] = s; rr[k] = r; }
    }
    for (int p = 0; p < P; p++) {
        cs[p].S = S; cs[p].sheets = sheets; cs[p].rs = rs; cs[p].rr = rr; cs[p].g0 = g0;
        cs[p].i0 = (int)((long long)n * p / P);
        cs[p].i1 = (int)((long long)n * (p + 1) / P);
        cs[p].vw = vw; cs[p].vh = vh;
    }
    job_graph_run(job_new(compile_root_job, NULL, cs, 0, (uint32_t)P));
    /* (appended in order: each index past what the chunks before it made) */
    for (int p = 0; p < P; p++) {
        CompileChunk *c = &cs[p];
        uint32_t comps_off = (uint32_t)b->comps.n, chains_off = (uint32_t)b->chains.n, lists_off = (uint32_t)b->lists.n;
        uint32_t atoms_off = (uint32_t)b->atoms.n, atests_off = (uint32_t)b->atests.n, afters_off = (uint32_t)out->afters->n;
        for (size_t i = 0; i < c->b.lists.n; i++) {
            CList l = c->b.lists.v[i];
            for (uint32_t q = 0; q < l.n; q++) c->b.atoms.v[l.first + q] += chains_off;
            l.first += atoms_off;
            VEC_PUSH(b->lists, l);
        }
        for (size_t i = 0; i < c->b.atoms.n; i++) VEC_PUSH(b->atoms, c->b.atoms.v[i]);
        for (size_t i = 0; i < c->b.atests.n; i++) VEC_PUSH(b->atests, c->b.atests.v[i]);
        for (size_t i = 0; i < c->b.comps.n; i++) {
            CComp cc = c->b.comps.v[i];
            cc.cls_off += atoms_off; cc.attr_off += atoms_off; cc.ncls_off += atoms_off; cc.nattr_off += atoms_off;
            cc.atest_off += atests_off; cc.natest_off += atests_off;
            if (cc.not_list >= 0) cc.not_list += (int32_t)lists_off;
            if (cc.nth_of >= 0) cc.nth_of += (int32_t)lists_off;
            if (cc.where >= 0) cc.where += (int32_t)lists_off;
            if (cc.has >= 0) cc.has += (int32_t)lists_off;
            VEC_PUSH(b->comps, cc);
        }
        for (size_t i = 0; i < c->after_owned.n; i++) c->b.chains.v[c->after_owned.v[i]].owner += (int32_t)afters_off;
        for (size_t i = 0; i < c->b.chains.n; i++) {
            CChain ch = c->b.chains.v[i];
            ch.first += comps_off;
            VEC_PUSH(b->chains, ch);
        }
        for (size_t i = 0; i < c->keys.n; i++) { KeyItem ki = c->keys.v[i]; ki.item += chains_off; VEC_PUSH(*out->keys, ki); }
        for (size_t i = 0; i < c->akeys.n; i++) { KeyItem ki = c->akeys.v[i]; ki.item += chains_off; VEC_PUSH(*out->akeys, ki); }
        for (size_t i = 0; i < c->uni.n; i++) VEC_PUSH(*out->uni, c->uni.v[i] + chains_off);
        for (size_t i = 0; i < c->auni.n; i++) VEC_PUSH(*out->auni, c->auni.v[i] + chains_off);
        for (size_t i = 0; i < c->afters.n; i++) VEC_PUSH(*out->afters, c->afters.v[i]);
        for (int i = c->i0; i < c->i1; i++) {
            CRule *cr = &S->rules[g0 + i];
            if (cr->aspect >= 0) cr->aspect += (int32_t)lists_off;
            if (cr->scope >= 0) cr->scope += (int32_t)lists_off;
        }
        free(c->b.comps.v); free(c->b.chains.v); free(c->b.lists.v); free(c->b.atoms.v); free(c->b.atests.v);
        free(c->keys.v); free(c->akeys.v); free(c->uni.v); free(c->auni.v); free(c->afters.v);
        free(c->rchains.v); free(c->after_owned.v);
    }
    free(cs); free(rs); free(rr);
    return true;
}

/* Compile sheets[0..count): from scratch, or starting from `from`, built
 * from from->nsheets of them (its sheet k at sheets[remap[k]], or at k
 * without a remap), compiling only the others and appending their rules.
 * A rule's place in the cascade is its sheet's position and its index in
 * it (cr->sheet, cr->index), not its slot, so a sheet inserted between
 * others is appended like one added at the end; from's rules take their
 * sheets' new positions. */
static CssStyleSet *styleset_compile(const CssStyleSet *from, CssStylesheet *const *sheets, int count,
                                     double vw, double vh, const int *remap)
{
    CssStyleSet *S = calloc(1, sizeof(*S));
    Builder b = {0};
    b.parts = malloc(sizeof(CssSelectorPart) * CSS_MAX_SIMPLE_PARTS);
    /* (the sheets from compiled: not compiled again) */
    unsigned char *have = calloc((size_t)count + 1, 1);
    for (int k = 0; from && k < from->nsheets; k++) {
        int pos = remap ? remap[k] : k;
        if (pos >= 0 && pos < count) have[pos] = 1;
    }
    /* A sheet the list has again further on (github.com links one of 824 KB
     * four times): its rules each lose to the same rule in the last copy,
     * later in the cascade with the same specificity, so the earlier copies
     * add nothing but where their layer names first appear, which is kept
     * (lseeds).  Compiled once, matched once.  (have[s] 2: left out.)
     * CYBER_DUP_SHEETS=1: every copy compiled, as before. */
    static int dup_env = -1;
    if (dup_env < 0) { const char *e = getenv("CYBER_DUP_SHEETS"); dup_env = e && e[0] == '1'; }
    VEC(LayerSeed) seeds = {0};
    for (int k = 0; from && k < from->nlseeds; k++) {
        LayerSeed ls = from->lseeds[k];
        int pos = remap ? (ls.sheet >= 0 && ls.sheet < from->nsheets ? remap[ls.sheet] : -1) : ls.sheet;
        if (pos < 0 || pos >= count) continue;
        ls.sheet = pos;
        VEC_PUSH(seeds, ls);
    }
    for (int s = 0; !dup_env && s < count; s++) {
        if (have[s] || !sheets[s]) continue;
        const CssStylesheet *a = sheets[s];
        bool later = false;
        for (int s2 = s + 1; s2 < count && !later; s2++) {
            const CssStylesheet *b2 = sheets[s2];
            /* (the same sheet, or the same text parsed again: one with @layer in it) */
            later = b2 == a || (b2 && a->text_hash && b2->text_hash == a->text_hash && b2->text_len == a->text_len &&
                                b2->rule_count == a->rule_count && b2->user_agent == a->user_agent);
        }
        /* (anonymous layers are each copy's own: for !important the earlier one's win, not the same rule's later twin) */
        for (int r = 0; later && r < a->rule_count; r++)
            if (a->rules[r].layer_name && strchr(a->rules[r].layer_name, '\x01')) later = false;
        if (!later) continue;
        have[s] = 2;
        for (int r = 0; r < sheets[s]->rule_count; r++)
            if (sheets[s]->rules[r].layer_name) VEC_PUSH(seeds, ((LayerSeed){ sheets[s]->rules[r].layer_name, s, r }));
    }

    size_t est = 64;
    int nrules = from ? from->nrules : 0;
    for (int s = 0; s < count; s++) {
        if (have[s] || !sheets[s]) continue;
        nrules += sheets[s]->rule_count;
        for (int r = 0; r < sheets[s]->rule_count; r++) {
            const CssRule *ru_ = &sheets[s]->rules[r];
            if (!ru_->selector_text) continue;
            /* (the parse job's estimate, when it is of this text) */
            est += ru_->atom_est && ru_->fp_sel == ru_->selector_text ? ru_->atom_est : sel_atom_estimate(ru_->selector_text);
        }
    }
    css_atom_reserve(est);
    S->atom_html = atom_cstr("html");

    S->rules = calloc((size_t)nrules + 1, sizeof(CRule));
    KeyVec keys = {0};
    U32Vec uni = {0};
    KeyVec akeys = {0};
    U32Vec auni = {0};
    AfterVec afters = {0};
    I32Vec rchains = {0};
    RuleOut out = { &keys, &uni, &akeys, &auni, &afters, &rchains, NULL };
    if (from) {
        memcpy(S->rules, from->rules, (size_t)from->nrules * sizeof(CRule));
        if (remap)
            for (int g0 = 0; g0 < from->nrules; g0++) S->rules[g0].sheet = remap[S->rules[g0].sheet];
        VEC_FROM(b.comps, from->comps, from->ncomps);
        VEC_FROM(b.chains, from->chains, from->nchains);
        VEC_FROM(b.lists, from->lists, from->nlists);
        VEC_FROM(b.atoms, from->atoms, from->natoms);
        VEC_FROM(b.atests, from->atests, from->natests);
        for (size_t i = 0; i < b.atests.n; i++)
            if (b.atests.v[i].val) b.atests.v[i].val = strdup(b.atests.v[i].val);
        VEC_FROM(keys, from->bkeys, from->nbkeys);
        VEC_FROM(uni, from->buni, from->nbuni);
        VEC_FROM(akeys, from->bakeys, from->nbakeys);
        VEC_FROM(auni, from->bauni, from->nbauni);
        VEC_FROM(afters, from->afters, (size_t)from->nafters);
    }

    int g = from ? from->nrules : 0;
    if (compile_parallel(&b, S, sheets, count, have, g, nrules, vw, vh, &out)) g = nrules;
    for (int s = 0; s < count && g < nrules; s++) {
        CssStylesheet *sheet = sheets[s];
        if (have[s] || !sheet) continue;
        for (int r = 0; r < sheet->rule_count; r++, g++) {
            compile_rule(&b, S, sheet, s, r, g, vw, vh, &out);
        }
    }
    free(rchains.v);
    S->nrules = g;
    style_layer_order(S->rules, g, seeds.v, (int)seeds.n);
    S->lseeds = seeds.v;
    S->nlseeds = (int)seeds.n;
    /* The builder's vectors grew by doubling: keep only what they hold. */
    VEC_FIT(b.comps);
    VEC_FIT(b.chains);
    VEC_FIT(b.lists);
    VEC_FIT(b.atoms);
    VEC_FIT(b.atests);
    S->comps = b.comps.v; S->ncomps = b.comps.n;
    S->chains = b.chains.v; S->nchains = b.chains.n;
    S->lists = b.lists.v; S->nlists = b.lists.n;
    S->atoms = b.atoms.v; S->natoms = b.atoms.n;
    S->chain_has = (uint8_t *)malloc(S->nchains + 1);
    for (size_t ci = 0; S->chain_has && ci < S->nchains; ci++) S->chain_has[ci] = chain_has_has(S, (uint32_t)ci, 0);
    S->atests = b.atests.v; S->natests = b.atests.n;
    S->afters = afters.v; S->nafters = (int)afters.n;
    /* Revalidation chains: every chain whose result can differ between two
     * elements with equal features and equivalent parents — those testing
     * sibling position or :empty, directly or inside :where()/:is(). */
    {
        I32Vec rv = {0};
        uint8_t *memo = calloc(S->nchains + 1, 1);   /* 0 unknown, 1 no, 2 yes */
        /* (an extension: the base's, its chains and keys the same, then the
         * new keys' only; the order is only within one style pass's bits) */
        size_t k0 = from ? from->nbkeys : 0, u0 = from ? from->nbuni : 0, ak0 = from ? from->nbakeys : 0, au0 = from ? from->nbauni : 0;
        int g20 = from ? from->nrules : 0;
        for (uint32_t i = 0; from && i < from->nreval; i++) VEC_PUSH(rv, (int32_t)from->reval[i]);
        for (size_t i = k0; i < keys.n; i++) if (chain_positional(S, keys.v[i].item, memo)) VEC_PUSH(rv, (int32_t)keys.v[i].item);
        for (size_t i = u0; i < uni.n; i++) if (chain_positional(S, uni.v[i], memo)) VEC_PUSH(rv, (int32_t)uni.v[i]);
        for (size_t i = ak0; i < akeys.n; i++) if (chain_positional(S, akeys.v[i].item, memo)) VEC_PUSH(rv, (int32_t)akeys.v[i].item);
        for (size_t i = au0; i < auni.n; i++) if (chain_positional(S, auni.v[i], memo)) VEC_PUSH(rv, (int32_t)auni.v[i]);
        for (int g2 = g20; g2 < S->nrules; g2++) {
            if (S->rules[g2].aspect < 0) continue;
            const CList *l = &S->lists[S->rules[g2].aspect];
            for (uint32_t k = 0; k < l->n; k++) {
                uint32_t ci = S->atoms[l->first + k];
                if (chain_positional(S, ci, memo)) VEC_PUSH(rv, (int32_t)ci);
            }
        }
        free(memo);
        S->reval = (uint32_t *)rv.v;
        S->nreval = (uint32_t)rv.n;
    }
    /* The bucket inputs in build order, for css_styleset_extend (the
     * buckets sort theirs). */
    S->nsheets = count;
    S->vw = vw;
    S->vh = vh;
    {
        int nkf = from ? from->nkf : 0;
        for (int s = 0; s < count; s++)
            if (!have[s] && sheets[s]) nkf += sheets[s]->kf_n;
        S->kf = nkf ? (CssKfRef *)malloc((size_t)nkf * sizeof(CssKfRef)) : NULL;
        if (S->kf && from && from->nkf) memcpy(S->kf, from->kf, (size_t)from->nkf * sizeof(CssKfRef));
        S->nkf = S->kf && from ? from->nkf : 0;
        for (int s = 0; S->kf && s < count; s++) {
            if (have[s] || !sheets[s]) continue;
            for (int k = 0; k < sheets[s]->kf_n; k++)
                S->kf[S->nkf++] = (CssKfRef){ &sheets[s]->kf[k], sheets[s]->frames + sheets[s]->kf[k].first };
        }
    }
    S->bkeys = (KeyItem *)dup_array(keys.v, keys.n * sizeof(KeyItem)); S->nbkeys = keys.n;
    S->buni = (uint32_t *)dup_array(uni.v, uni.n * sizeof(uint32_t)); S->nbuni = uni.n;
    S->bakeys = (KeyItem *)dup_array(akeys.v, akeys.n * sizeof(KeyItem)); S->nbakeys = akeys.n;
    S->bauni = (uint32_t *)dup_array(auni.v, auni.n * sizeof(uint32_t)); S->nbauni = auni.n;
    bucket_build(&S->rule_buckets, keys.v, keys.n, uni.v, (uint32_t)uni.n, from ? from->skeys : NULL, from ? from->nbkeys : 0);
    bucket_build(&S->after_buckets, akeys.v, akeys.n, auni.v, (uint32_t)auni.n, from ? from->sakeys : NULL, from ? from->nbakeys : 0);
    S->skeys = keys.v;
    S->sakeys = akeys.v;
    free(b.parts);
    free(have);
    return S;
}


CssStyleSet *css_styleset_build(CssStylesheet *const *sheets, int count,
                                double vw, double vh)
{
    return styleset_compile(NULL, sheets, count, vw, vh, NULL);
}

CssStyleSet *css_styleset_extend(const CssStyleSet *from, CssStylesheet *const *sheets, int count,
                                 double vw, double vh)
{
    if (!from || from->nsheets > count || from->vw != vw || from->vh != vh)
        return css_styleset_build(sheets, count, vw, vh);
    return styleset_compile(from, sheets, count, vw, vh, NULL);
}

CssStyleSet *css_styleset_extend_map(const CssStyleSet *from, CssStylesheet *const *sheets, int count,
                                     double vw, double vh, const int *remap)
{
    if (!from || from->nsheets > count || from->vw != vw || from->vh != vh)
        return css_styleset_build(sheets, count, vw, vh);
    return styleset_compile(from, sheets, count, vw, vh, remap);
}

int css_styleset_sheet_count(const CssStyleSet *S) { return S->nsheets; }

void css_styleset_free(CssStyleSet *S)
{
    if (!S) return;
    for (size_t i = 0; i < S->natests; i++) free(S->atests[i].val);
    free(S->atests);
    free(S->comps); free(S->chains); free(S->lists); free(S->atoms);
    free(S->chain_has);
    free(S->rules); free(S->afters); free(S->reval);
    free(S->bkeys); free(S->bakeys); free(S->buni); free(S->bauni);
    free(S->skeys); free(S->sakeys);
    free(S->kf);
    free(S->lseeds);
    bucket_free(&S->rule_buckets);
    bucket_free(&S->after_buckets);
    free(S);
}

int css_styleset_rule_count(const CssStyleSet *S) { return S->nrules; }

const CssKfRef *css_styleset_keyframes(const CssStyleSet *S, const char *name)
{
    for (int i = S && name ? S->nkf - 1 : -1; i >= 0; i--)
        if (!strcmp(S->kf[i].k->name, name)) return &S->kf[i];
    return NULL;
}
const CssRule *css_styleset_rule(const CssStyleSet *S, int g) { return S->rules[g].rule; }
int css_styleset_rule_order(const CssStyleSet *S, int g)
{
    return (int)((uint32_t)S->rules[g].sheet * 1000000u + (uint32_t)S->rules[g].index * 1000u);
}

static int g_cprof_on;
typedef struct { const void *set; size_t n; uint32_t *t, *h; } CprofTab;
static CprofTab g_cprof_tab[16];
static CprofTab *cprof_tab(const CssStyleSet *S, bool make)
{
    for (int i = 0; i < 16; i++) if (g_cprof_tab[i].set == S && g_cprof_tab[i].n == S->nchains) return &g_cprof_tab[i];
    if (!make) return NULL;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static int next;
    pthread_mutex_lock(&mu);
    CprofTab *r = NULL;
    for (int i = 0; i < 16 && !r; i++) if (g_cprof_tab[i].set == S && g_cprof_tab[i].n == S->nchains) r = &g_cprof_tab[i];
    if (!r) {
        r = &g_cprof_tab[next++ & 15];
        r->set = NULL;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        r->t = (uint32_t *)calloc(S->nchains + 1, 4); r->h = (uint32_t *)calloc(S->nchains + 1, 4);   /* (old leaked: debug) */
        r->n = S->nchains;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        r->set = S;
    }
    pthread_mutex_unlock(&mu);
    return r;
}
void css_styleset_stats(const CssStyleSet *S, int *chains, int *universal)
{
    if (chains) *chains = (int)S->nchains;
    if (universal) *universal = (int)S->rule_buckets.universal_n;
    if (g_cprof_on > 0) for (int q = 0; q < 16; q++) if (g_cprof_tab[q].set) { uint64_t sm = 0; for (size_t ci = 0; ci < g_cprof_tab[q].n; ci++) sm += g_cprof_tab[q].t[ci]; fprintf(stderr, "[cprof] table %d set %p (%s) chains %zu tests %llu\n", q, g_cprof_tab[q].set, g_cprof_tab[q].set == (const void *)S ? "this" : "other", g_cprof_tab[q].n, (unsigned long long)sm); }
    CprofTab *ct = g_cprof_on > 0 ? cprof_tab(S, false) : NULL;
    if (ct) {
        uint32_t *g_cprof = ct->t, *g_cprof_hit = ct->h;
        size_t g_cprof_n = ct->n;
        /* (by bucket key: the top 15, tests, hits, chains) */
        {
            typedef struct { uint64_t key; uint64_t t, h; uint32_t c; } KA;
            KA *ka = (KA *)malloc(g_cprof_n * sizeof(KA) + sizeof(KA));
            size_t kn = 0;
            for (size_t ci = 0; ka && ci < g_cprof_n; ci++) {
                if (!g_cprof[ci]) continue;
                uint64_t key = 0;
                if (!chain_key(S, &S->chains[ci], &key)) key = 0;
                ka[kn].key = key; ka[kn].t = g_cprof[ci]; ka[kn].h = g_cprof_hit[ci]; ka[kn].c = 1; kn++;
            }
            if (ka) {
                for (size_t i = 1; i < kn; i++) { KA x = ka[i]; size_t j = i; while (j > 0 && ka[j - 1].key > x.key) { ka[j] = ka[j - 1]; j--; } ka[j] = x; }
                size_t m = 0;
                for (size_t i = 0; i < kn; i++) {
                    if (m && ka[m - 1].key == ka[i].key) { ka[m - 1].t += ka[i].t; ka[m - 1].h += ka[i].h; ka[m - 1].c++; }
                    else ka[m++] = ka[i];
                }
                for (int r = 0; r < 15; r++) {
                    size_t bi = 0; uint64_t best = 0;
                    for (size_t i = 0; i < m; i++) if (ka[i].t > best) { best = ka[i].t; bi = i; }
                    if (!best) break;
                    int kind = (int)(ka[bi].key >> 32);
                    const char *nm = kind ? css_atom_str((CssAtom)(uint32_t)ka[bi].key) : "(universal)";
                    fprintf(stderr, "[ckey] %7llu tests %6llu hits %5u chains k%d %.80s\n", (unsigned long long)ka[bi].t,
                            (unsigned long long)ka[bi].h, ka[bi].c, kind, nm ? nm : "?");
                    ka[bi].t = 0;
                }
                free(ka);
            }
        }
        for (int r = 0; r < 0; r++) {
            uint32_t best = 0; size_t bi = 0;
            for (size_t ci = 0; ci < g_cprof_n; ci++) if (g_cprof[ci] > best) { best = g_cprof[ci]; bi = ci; }
            if (!best) break;
            const CChain *ch = &S->chains[bi];
            uint64_t key = 0;
            int kind = chain_key(S, ch, &key) ? (int)(key >> 32) : 0;
            const CssRule *ru = ch->owner >= 0 && ch->owner < (int32_t)S->nrules ? S->rules[ch->owner].rule : NULL;
            fprintf(stderr, "[cprof] %6u tests %6u hits k%d %.160s\n", best, g_cprof_hit[bi], kind,
                    ru && ru->selector_text ? ru->selector_text : "?");
            g_cprof[bi] = 0;
        }
        memset(g_cprof, 0, g_cprof_n * 4);
        memset(g_cprof_hit, 0, g_cprof_n * 4);
    }
}

bool css_style_rule_has_aspect_base(const CssStyleSet *S, int g)
{
    return g >= 0 && g < S->nrules && S->rules[g].aspect >= 0;
}

bool css_style_aspect_base_matches(const CssStyleSet *S, const CssStyleDoc *D, int g, int dom)
{
    if (!css_style_rule_has_aspect_base(S, g)) return false;
    return list_match(S, D, S->rules[g].aspect, dom);
}

/* ============================================================================
 * Scratch, Bloom filter, matching entry points
 * ============================================================================ */

#define BLOOM_BITS 4096
struct CssStyleScratch {
    const CssStyleSet *set;
    uint32_t stamp;
    uint32_t *rule_stamp;
    int32_t *rule_spec;
    I32Vec matched;
    VEC(CssAppliedDecl) applied;
    uint32_t *after_stamp;
    I32Vec after_hits;
    VEC(CssAfterMatch) after_out;
    uint16_t bloom[BLOOM_BITS];
    I32Vec stack;
    CssMatchStats stats;
};

CssStyleScratch *css_style_scratch_new(const CssStyleSet *S)
{
    CssStyleScratch *t = calloc(1, sizeof(*t));
    t->set = S;
    t->rule_stamp = calloc((size_t)S->nrules + 1, sizeof(uint32_t));
    t->rule_spec = calloc((size_t)S->nrules + 1, sizeof(int32_t));
    t->after_stamp = calloc((size_t)S->nafters + 1, sizeof(uint32_t));
    return t;
}

void css_style_scratch_free(CssStyleScratch *t)
{
    if (!t) return;
    free(t->rule_stamp); free(t->rule_spec); free(t->matched.v); free(t->applied.v);
    free(t->after_stamp); free(t->after_hits.v); free(t->after_out.v); free(t->stack.v);
    free(t);
}

const CssMatchStats *css_style_scratch_stats(const CssStyleScratch *t) { return &t->stats; }

static inline void bloom_bits(CssAtom a, uint32_t *b1, uint32_t *b2)
{
    uint32_t h = a * 0x9E3779B1u;
    *b1 = h & (BLOOM_BITS - 1);
    *b2 = (h >> 16) & (BLOOM_BITS - 1);
}

static void bloom_add_node(CssStyleScratch *t, const CssStyleDoc *D, int n, int delta)
{
    if (n < 0 || !D->is_elem[n]) return;
    CssAtom feats[3];
    int nf = 0;
    feats[nf++] = D->tag[n];
    if (D->id[n]) feats[nf++] = D->id[n];
    for (int i = 0; i < nf; i++) {
        uint32_t b1, b2;
        bloom_bits(feats[i], &b1, &b2);
        t->bloom[b1] += (uint16_t)delta;
        t->bloom[b2] += (uint16_t)delta;
    }
    const CssAtom *cls = D->pool + D->cls_off[n];
    for (uint32_t i = 0; i < D->cls_n[n]; i++) {
        uint32_t b1, b2;
        bloom_bits(cls[i], &b1, &b2);
        t->bloom[b1] += (uint16_t)delta;
        t->bloom[b2] += (uint16_t)delta;
    }
}

void css_style_bloom_enter(CssStyleScratch *t, const CssStyleDoc *D, int parent_dom)
{
    while (t->stack.n > 0 && t->stack.v[t->stack.n - 1] != parent_dom) {
        bloom_add_node(t, D, t->stack.v[--t->stack.n], -1);
    }
    if (t->stack.n == 0 && parent_dom >= 0) {
        /* Started on an unrelated subtree: rebuild from the ancestor chain. */
        I32Vec chain = {0};
        for (int p = parent_dom; p >= 0; p = D->parent[p]) {
            VEC_PUSH(chain, p);
            if (chain.n > 8192) break;
        }
        for (size_t i = chain.n; i > 0; i--) {
            VEC_PUSH(t->stack, chain.v[i - 1]);
            bloom_add_node(t, D, chain.v[i - 1], +1);
        }
        free(chain.v);
    }
}

void css_style_bloom_push(CssStyleScratch *t, const CssStyleDoc *D, int dom)
{
    VEC_PUSH(t->stack, dom);
    bloom_add_node(t, D, dom, +1);
}

static inline bool bloom_ok(const CssStyleScratch *t, const CChain *ch)
{
    for (int i = 0; i < ch->bloom_n; i++) {
        uint32_t b1, b2;
        bloom_bits(ch->bloom[i], &b1, &b2);
        if (!t->bloom[b1] || !t->bloom[b2]) return false;
    }
    if (ch->bloom_any_n) {
        for (int i = 0; i < ch->bloom_any_n; i++) {
            uint32_t b1, b2;
            bloom_bits(ch->bloom_any[i], &b1, &b2);
            if (t->bloom[b1] && t->bloom[b2]) return true;
        }
        return false;
    }
    return true;
}

/* Visit every candidate chain for node `n` in map `m`. */
typedef void (*CandFn)(CssStyleScratch *t, const CChain *ch, int32_t ci);
/* A candidate chain: one with a :has() in it matched loosely first (t_relax), the :has() scans only where the
 * rest of it matches.  Gemini's markdown rules (":where(.md-content) > :where(*) + :where(:is(x:has(>y),
 * :not(x):has(x>y)))", a dozen of them, in no bucket) scanned every element's subtree for each; matched right to
 * left, the :has() came before the parent test that fails nearly everywhere.  CYBER_HAS_RELAX=0: not */
static inline bool chain_match_cand(const CssStyleSet *S, const CssStyleDoc *D, const CChain *ch, uint32_t ci, int n)
{
    static int env = -1;
    if (env < 0) { const char *e_ = getenv("CYBER_HAS_RELAX"); env = !(e_ && e_[0] == '0'); }
    if (env && S->chain_has && S->chain_has[ci] && !t_relax) {
        t_relax = 1;
        bool may = chain_match(S, D, ch, n);
        t_relax = 0;
        static int check = -1;
        if (check < 0) check = getenv("CYBER_HAS_RELAX_CHECK") ? 1 : 0;
        if (!may && check && chain_match(S, D, ch, n)) {
            const CssRule *ru = ch->owner >= 0 && ch->owner < (int32_t)S->nrules ? S->rules[ch->owner].rule : NULL;
            fprintf(stderr, "[has-relax] WRONG: loose said no, the chain matches: %.200s\n", ru && ru->selector_text ? ru->selector_text : "?");
            return true;
        }
        if (!may) return false;
    }
    return chain_match(S, D, ch, n);
}
/* CYBER_CAND_PROF=1: full tests (and matches) per chain, printed by css_styleset_stats (the top ones) and reset */
static inline void cprof_note(const CssStyleSet *S, uint32_t ci, bool hit)
{
    if (g_cprof_on == 0) { const char *e_ = getenv("CYBER_CAND_PROF"); g_cprof_on = e_ && e_[0] == '1' ? 1 : -1; }
    if (g_cprof_on < 0) return;
    CprofTab *ct = cprof_tab(S, true);
    if (ct && ci < ct->n) {
        __atomic_fetch_add(&ct->t[ci], 1, __ATOMIC_RELAXED);
        if (hit) __atomic_fetch_add(&ct->h[ci], 1, __ATOMIC_RELAXED);
    }
}
static void for_candidates(const CssStyleSet *S, const CssStyleDoc *D, const BucketMap *m,
                           int n, CssStyleScratch *t, int dom, CandFn fn)
{
    (void)dom;
    int vis_held = t_vis_link;
    t_vis_link = n;
    while (t_vis_link >= 0 && !(D->is_elem[t_vis_link] && (D->flags[t_vis_link] & DF_LINK))) t_vis_link = D->parent[t_vis_link];
#define VISIT_SLOT(slot) do { const BucketSlot *_s = (slot); if (_s) { \
        for (uint32_t _i = 0; _i < _s->n; _i++) { uint32_t ci = m->items[_s->off + _i]; \
            const CChain *ch = &S->chains[ci]; t->stats.candidates++; \
            if (!bloom_ok(t, ch)) { t->stats.bloom_rejects++; continue; } \
            t->stats.full_matches++; \
            bool _h = chain_match_cand(S, D, ch, ci, n); cprof_note(S, ci, _h); \
            if (_h) fn(t, ch, (int32_t)ci); } } } while (0)
    if (D->id[n]) VISIT_SLOT(bucket_find(m, K_ID, D->id[n]));
    const CssAtom *cls = D->pool + D->cls_off[n];
    for (uint32_t i = 0; i < D->cls_n[n]; i++) {
        /* A duplicated class token would visit its bucket twice; skip it. */
        bool dup = false;
        for (uint32_t j = 0; j < i; j++) if (cls[j] == cls[i]) { dup = true; break; }
        if (!dup) VISIT_SLOT(bucket_find(m, K_CLS, cls[i]));
    }
    const CssAtom *attrs = D->pool + D->attr_off[n];
    for (uint32_t i = 0; i < D->attr_n[n]; i++) {
        bool dup = false;
        for (uint32_t j = 0; j < i; j++) if (attrs[j] == attrs[i]) { dup = true; break; }
        if (!dup) VISIT_SLOT(bucket_find(m, K_ATTR, attrs[i]));
    }
    VISIT_SLOT(bucket_find(m, K_TAG, D->tag[n]));
    for (uint32_t i = 0; i < m->universal_n; i++) {
        uint32_t ci = m->universal[i];
        const CChain *ch = &S->chains[ci];
        t->stats.candidates++;
        if (!bloom_ok(t, ch)) { t->stats.bloom_rejects++; continue; }
        t->stats.full_matches++;
        bool h_ = chain_match_cand(S, D, ch, ci, n);
        cprof_note(S, ci, h_);
        if (h_) fn(t, ch, (int32_t)ci);
    }
#undef VISIT_SLOT
    t_vis_link = vis_held;
}

/* revert and revert-layer: what an author (or its layer) said before them is gone, the
 * user agent's stands. A longhand under an earlier shorthand stays as it was: it
 * acts as unset. */
static void vis_alpha_clamp(const CssStyleSet *S, CssStyleScratch *t);
static void cascade_reverts(const CssStyleSet *S, CssStyleScratch *t)
{
    bool any = false;
    for (size_t k = 0; k < t->applied.n && !any; k++) {
        const char *v = t->applied.v[k].decl->value;
        any = v && (v[0] | 32) == 'r' && !strncasecmp(v, "revert", 6);
    }
    if (!any) return;
    for (size_t k = t->applied.n; k-- > 0;) {
        CssAppliedDecl *a = &t->applied.v[k];
        if (!a->decl) continue;
        const char *v = a->decl->value;
        if (!v || (v[0] | 32) != 'r') continue;
        bool layer = !strcasecmp(v, "revert-layer");
        const CRule *ar = &S->rules[a->rule];
        if (!strcasecmp(v, "revert-rule")) {
            /* (revert-rule: as if its rule weren't there; what came before it stands) */
            const char *prop = a->decl->property;
            size_t pl = strlen(prop);
            bool all = !strcmp(prop, "all");
            for (size_t j = 0; j < k; j++) {
                CssAppliedDecl *b = &t->applied.v[j];
                if (!b->decl || b->rule != a->rule) continue;
                const char *bp = b->decl->property;
                size_t bl = strlen(bp);
                if (all || (bl == pl && !strcmp(bp, prop)) || (bl > pl && !strncmp(bp, prop, pl) && bp[pl] == '-')) b->decl = NULL;
            }
            a->decl = NULL;
            continue;
        }
        if (!layer && strcasecmp(v, "revert")) continue;
        if (ar->ua) continue;
        const char *prop = a->decl->property;
        size_t pl = strlen(prop);
        bool all = !strcmp(prop, "all"), under = false;
        for (size_t j = 0; j < k; j++) {
            CssAppliedDecl *b = &t->applied.v[j];
            if (!b->decl) continue;
            const CRule *br = &S->rules[b->rule];
            /* (revert-layer: its layer and those after it gone, an important one past the later layers' important ones too) */
            if (br->ua || (layer && br->layer_bias > ar->layer_bias)) continue;   /* (bias: how far below no layer; earlier layers more) */
            if (layer && (br->rule->shadow != 0) != (ar->rule->shadow != 0)) continue;   /* (another cascade context's, a shadow tree's for its host: not this one's layers) */
            const char *bp = b->decl->property;
            size_t bl = strlen(bp);
            if (all || (bl == pl && !strcmp(bp, prop)) || (bl > pl && !strncmp(bp, prop, pl) && bp[pl] == '-')) b->decl = NULL;
            else if (pl > bl && !strncmp(prop, bp, bl) && prop[bl] == '-') under = true;
        }
        if (!under) a->decl = NULL;
    }
    size_t n = 0;
    for (size_t k = 0; k < t->applied.n; k++) if (t->applied.v[k].decl) t->applied.v[n++] = t->applied.v[k];
    t->applied.n = n;
}

static void on_rule_hit(CssStyleScratch *t, const CChain *ch, int32_t ci)
{
    (void)ci;
    int32_t g = ch->owner;
    if (t->rule_stamp[g] != t->stamp) {
        t->rule_stamp[g] = t->stamp;
        t->rule_spec[g] = ch->spec;
        VEC_PUSH(t->matched, g);
    } else if (ch->spec > t->rule_spec[g]) {
        t->rule_spec[g] = ch->spec;
    }
}

int css_style_match(const CssStyleSet *S, const CssStyleDoc *D, int dom,
                    CssStyleScratch *t, const CssAppliedDecl **out)
{
    *out = NULL;
    if (dom < 0 || dom >= D->count || !D->is_elem[dom]) return 0;
    if (++t->stamp == 0) {
        memset(t->rule_stamp, 0, (size_t)S->nrules * sizeof(uint32_t));
        memset(t->after_stamp, 0, (size_t)S->nafters * sizeof(uint32_t));
        t->stamp = 1;
    }
    t->stats.nodes++;
    t->matched.n = 0;
    for_candidates(S, D, &S->rule_buckets, dom, t, dom, on_rule_hit);
    t->stats.matched_rules += t->matched.n;
    t->applied.n = 0;
    for (size_t k = 0; k < t->matched.n; k++) {
        int32_t g = t->matched.v[k];
        const CRule *cr = &S->rules[g];
        const CssRule *rule = cr->rule;
        if (rule->container_query && g_css_rule_gate && !g_css_rule_gate(rule->container_query, dom)) continue;
        /* (the page's rules stop at a shadow tree: only its own, the UA's and ::part()s in it) */
        if ((D->flags[dom] & DF_SHADOW) && !cr->ua && !rule->scoped) continue;
        /* (the fewer steps up to the scope's root, the nearer) */
        int prox = 1 << 20;
        if (cr->scope >= 0) {
            prox = 0;
            for (int up = dom; up >= 0 && !list_match(S, D, cr->scope, up); up = D->parent[up]) prox++;
        }
        for (int d = 0; d < rule->declaration_count; d++) {
            if (cr->visited_only && rule->declarations[d].property && !strcasecmp(rule->declarations[d].property, "all") && rule->declarations[d].value) {
                /* (all: a keyword, for the color properties only) */
                const char *v = rule->declarations[d].value;
                while (*v == ' ') v++;
                int kw = -1;
                for (int k = 0; k < VIS_NKW && kw < 0; k++) if (!strncasecmp(v, g_vis_kw[k], strlen(g_vis_kw[k])) && !isalnum((unsigned char)v[strlen(g_vis_kw[k])]) && v[strlen(g_vis_kw[k])] != '-') kw = k;
                if (kw < 0) continue;
                int imp = rule->declarations[d].important ? 1 : 0;
                for (int k = 0; g_visited_ok[k] && k < 16; k++) {
                    CssDeclaration *sd = &g_vis_all[imp][kw][k];
                    if (!sd->property) { sd->value = (char *)g_vis_kw[kw]; sd->important = imp != 0; sd->property = (char *)g_visited_ok[k]; }
                    CssAppliedDecl a;
                    a.decl = sd;
                    a.specificity = t->rule_spec[g] - (cr->ua ? (1 << 28) : 0);
                    if (cr->layer_bias) a.specificity += (imp ? cr->layer_bias : -cr->layer_bias) * (1 << 22);
                    if (rule->shadow) a.specificity += (imp ? 1 : -1) * (1 << 27);
                    if (rule->part && !cr->ua) a.specificity += (imp ? -1 : 1) * (1 << 27);
                    a.order = (int)((uint32_t)cr->sheet * 1000000u + (uint32_t)cr->index * 1000u + (uint32_t)d);
                    a.proximity = prox;
                    a.important = imp != 0;
                    a.rule = g;
                    VEC_PUSH(t->applied, a);
                }
                continue;
            }
            if (cr->visited_only && !visited_prop_ok(rule->declarations[d].property)) continue;
            CssAppliedDecl a;
            a.decl = &rule->declarations[d];
            if (cr->visited_only && rule->declarations[d].value && top_comma(rule->declarations[d].value) &&
                !strcasecmp(rule->declarations[d].property, "column-rule-color")) {
                /* (a list of colors where :visited allows one: currentcolor) */
                static CssDeclaration vcc[2] = { { (char *)"column-rule-color", (char *)"currentcolor", false, 0, 0 },
                                                 { (char *)"column-rule-color", (char *)"currentcolor", true, 0, 0 } };
                a.decl = &vcc[rule->declarations[d].important ? 1 : 0];
            }
            /* (the user agent's sheet below every author rule whatever its
             * specificity: origin before specificity in the cascade) */
            a.specificity = t->rule_spec[g] - (cr->ua ? (1 << 28) : 0);
            /* (layers ahead of specificity; the earlier win when important) */
            if (cr->layer_bias) a.specificity += (rule->declarations[d].important ? cr->layer_bias : -cr->layer_bias) * (1 << 22);
            /* (a shadow tree's context: below the page's when normal, above it when important) */
            if (rule->shadow) a.specificity += (rule->declarations[d].important ? 1 : -1) * (1 << 27);
            /* (a ::part(): the outer context to the tree its element is in, above that tree's own rules when normal,
             * below them when important) */
            if (rule->part && !cr->ua) a.specificity += (rule->declarations[d].important ? -1 : 1) * (1 << 27);
            a.order = (int)((uint32_t)cr->sheet * 1000000u + (uint32_t)cr->index * 1000u + (uint32_t)d);
            a.proximity = prox;
            a.important = rule->declarations[d].important;
            a.rule = g;
            VEC_PUSH(t->applied, a);
        }
    }
    if (t->applied.n > 1)
        qsort(t->applied.v, t->applied.n, sizeof(CssAppliedDecl), css_applied_decl_compare);
    cascade_reverts(S, t);
    vis_alpha_clamp(S, t);
    *out = t->applied.v;
    return (int)t->applied.n;
}

/* (a :visited rule's color with the unvisited one's alpha: declarations made once, kept (few distinct)) */
static CssDeclaration g_vis_syn[64];
static int g_vis_nsyn;
static atomic_flag g_vis_lock = ATOMIC_FLAG_INIT;
static const CssDeclaration *vis_syn_decl(const char *prop, const char *val, bool imp)
{
    const CssDeclaration *r = NULL;
    while (atomic_flag_test_and_set(&g_vis_lock)) {}
    for (int i = 0; i < g_vis_nsyn && !r; i++)
        if (g_vis_syn[i].important == imp && !strcmp(g_vis_syn[i].property, prop) && !strcmp(g_vis_syn[i].value, val)) r = &g_vis_syn[i];
    if (!r && g_vis_nsyn < 64) {
        char *p_ = strdup(prop), *v_ = strdup(val);
        if (p_ && v_) {
            CssDeclaration *d = &g_vis_syn[g_vis_nsyn++];
            memset(d, 0, sizeof *d);
            d->property = p_; d->value = v_; d->important = imp;
            r = d;
        } else { free(p_); free(v_); }
    }
    atomic_flag_clear(&g_vis_lock);
    return r;
}
static void vis_alpha_clamp(const CssStyleSet *S, CssStyleScratch *t)
{
    extern bool css_color_parse(const char *value, double rgba[4]);
    for (size_t i = 0; i < t->applied.n; i++) {
        CssAppliedDecl *a = &t->applied.v[i];
        if (a->rule < 0 || !S->rules[a->rule].visited_only || !a->decl->property || !a->decl->value) continue;
        if (a->decl->property[0] == '-') continue;
        double vc[4], uc[4];
        if (!css_color_parse(a->decl->value, vc)) continue;
        /* (the unvisited value: the last other rule's for it) */
        int u = -1;
        for (size_t j = 0; j < t->applied.n; j++) {
            const CssAppliedDecl *b = &t->applied.v[j];
            if (b->rule >= 0 && S->rules[b->rule].visited_only) continue;
            if (b->decl->property && !strcasecmp(b->decl->property, a->decl->property)) u = (int)j;
        }
        if (u < 0 || !t->applied.v[u].decl->value || !css_color_parse(t->applied.v[u].decl->value, uc)) continue;
        if (uc[3] - vc[3] < 1e-6 && vc[3] - uc[3] < 1e-6) continue;
        char buf[96];
        snprintf(buf, sizeof buf, "rgba(%d, %d, %d, %.6g)", (int)(vc[0] + 0.5), (int)(vc[1] + 0.5), (int)(vc[2] + 0.5), uc[3]);
        const CssDeclaration *d = vis_syn_decl(a->decl->property, buf, a->decl->important);
        if (d) a->decl = d;
    }
}

static void on_after_hit(CssStyleScratch *t, const CChain *ch, int32_t ci)
{
    (void)ci;
    int32_t a = ch->owner;
    if (t->after_stamp[a] != t->stamp) {
        t->after_stamp[a] = t->stamp;
        VEC_PUSH(t->after_hits, a);
    }
}

int css_style_match_after(const CssStyleSet *S, const CssStyleDoc *D, int dom,
                          CssStyleScratch *t, const CssAfterMatch **out)
{
    *out = NULL;
    t->after_out.n = 0;
    if (S->nafters == 0 || dom < 0 || dom >= D->count || !D->is_elem[dom]) return 0;
    /* Shares the stamp of the preceding css_style_match call for `dom`. */
    t->after_hits.n = 0;
    for_candidates(S, D, &S->after_buckets, dom, t, dom, on_after_hit);
    /* Branch ids increase with (rule, branch order): sort, then keep the
     * first matching branch of each rule for each pseudo-element (a rule
     * for :before and :after both gives both). */
    for (size_t i = 1; i < t->after_hits.n; i++) {
        int32_t v = t->after_hits.v[i];
        size_t j = i;
        while (j > 0 && t->after_hits.v[j - 1] > v) { t->after_hits.v[j] = t->after_hits.v[j - 1]; j--; }
        t->after_hits.v[j] = v;
    }
    int32_t last_rule = -1;
    uint64_t kinds = 0;
    for (size_t i = 0; i < t->after_hits.n; i++) {
        const CAfter *af = &S->afters[t->after_hits.v[i]];
        {
            const CssRule *ar = S->rules[af->rule].rule;
            if (ar->container_query && g_css_rule_gate && !(g_css_rule_gate_pseudo ? g_css_rule_gate_pseudo : g_css_rule_gate)(ar->container_query, dom)) continue;
            /* (the page's rules stop at a shadow tree, its elements' pseudo-elements too: only its own and the UA's) */
            if ((D->flags[dom] & DF_SHADOW) && !S->rules[af->rule].ua && !ar->scoped) continue;
        }
        if (af->rule != last_rule) kinds = 0;
        last_rule = af->rule;
        if (kinds & (1ull << af->is_before)) continue;
        kinds |= 1ull << af->is_before;
        /* (the user agent's sheet below every author rule, as for elements) */
        CssAfterMatch m = { af->rule, af->spec - (S->rules[af->rule].ua ? (1 << 28) : 0), af->is_before };
        /* (a shadow tree's context: below the page's, as for elements (normal declarations)) */
        if (S->rules[af->rule].rule->shadow && !S->rules[af->rule].ua) m.specificity -= 1 << 27;
        VEC_PUSH(t->after_out, m);
    }
    *out = t->after_out.v;
    return (int)t->after_out.n;
}

/* ============================================================================
 * Style sharing support (§7.5)
 * ============================================================================ */

int css_style_reval_count(const CssStyleSet *S) { return (int)S->nreval; }

void css_style_reval_bits(const CssStyleSet *S, const CssStyleDoc *D, int dom, uint64_t *bits)
{
    uint32_t words = (S->nreval + 63) / 64;
    memset(bits, 0, words * sizeof(uint64_t));
    for (uint32_t i = 0; i < S->nreval; i++)
        if (chain_match(S, D, &S->chains[S->reval[i]], dom)) bits[i >> 6] |= 1ull << (i & 63);
}

bool css_style_shareable(const CssStyleDoc *D, int dom)
{
    return dom >= 0 && dom < D->count && D->is_elem[dom] && D->id[dom] == CSS_ATOM_NONE;
}

bool css_style_features_equal(const CssStyleDoc *D, int a, int b)
{
    if (D->tag[a] != D->tag[b] || D->id[a] != D->id[b]) return false;
    if ((D->flags[a] & (DF_LINK | DF_VISITED)) != (D->flags[b] & (DF_LINK | DF_VISITED)) || D->state[a] != D->state[b]) return false;
    if (D->cls_n[a] != D->cls_n[b] || D->attr_n[a] != D->attr_n[b]) return false;
    if (memcmp(D->pool + D->cls_off[a], D->pool + D->cls_off[b], D->cls_n[a] * sizeof(CssAtom))) return false;
    if (memcmp(D->pool + D->attr_off[a], D->pool + D->attr_off[b], D->attr_n[a] * sizeof(CssAtom))) return false;
    for (uint32_t k = 0; k < D->attr_n[a]; k++) {
        const char *va = D->pool_val[D->attr_off[a] + k], *vb = D->pool_val[D->attr_off[b] + k];
        if (va != vb && strcmp(va ? va : "", vb ? vb : "") != 0) return false;
    }
    return true;
}

CssAtom css_style_tag(const CssStyleDoc *D, int dom) { return D->tag[dom]; }
