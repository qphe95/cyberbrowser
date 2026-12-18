/*
 * Layout metrics for scripts (CSSOM View): offsetWidth/Height/Top/Left,
 * offsetParent, clientWidth/Height/Top/Left, scrollWidth/Height,
 * scrollTop/Left and the box behind getBoundingClientRect (which is in client
 * coordinates: less the scroll offsets above it).
 *
 * Like a browser's forced reflow, the first query after the document changed
 * lays it out again; later queries reuse that layout.  "Changed" is the
 * render snapshot's own test (the serialized document hashes differently),
 * so inline style writes (el.style.width = ...) count, which the store's
 * version counters do not see.  The layout runs at window.innerWidth x
 * innerHeight, the viewport matchMedia evaluates against.
 *
 * Like a browser, the layout is kept across changes that cannot alter the
 * boxes a script asks about, and laid out again only for a query whose
 * answer a change may have altered.  Each change the mirror recorded since
 * it (html_mirror_changes) either alters nothing (an attribute no selector
 * names and layout does not read, a paint-only inline style, anything in a
 * display:none subtree that no :has() rule above could see), only moves a
 * subtree (an inline offset or transform change), or has an anchor: the box
 * whose subtree, ancestors' sizes and followers it may alter, bounded by the
 * out-of-flow box or size boundary (a box its content cannot resize) it is
 * inside, if any.  A query reads the cached boxes when its box lies outside
 * every bound, or before an anchor, or holds one, and nothing on its way up
 * places or sizes it by what the change can alter (lq_anchor_independent);
 * otherwise it lays out again, as does a change that can reach anywhere (a
 * :has() rule that may restyle beyond its subtree aside), a sheet edit,
 * adopted sheets or an image load (dom_request_relayout).
 * CYBER_LQ_SKIP=0 turns this off; CYBER_LQ_ANCHOR=0 lays out again at any
 * change past a subtree; CYBER_LQ_SKIP_VERIFY=1 lays out anyway and
 * compares (every box the changes cannot reach, and each answer).
 *
 * Elements map to boxes through the snapshot's store ids, so an element the
 * snapshot does not contain (detached, or in a tree that is not rendered)
 * has no box and reports zeros, as display:none elements do in browsers.
 * Scrolling is not modelled: scrollTop/Left read 0 and ignore writes.
 */
#include "http_download.h"
#include "cyber_profile.h"
#include "layout_api.h"
#include "css_parser.h"

#include "cyber_env.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "css_layout.h"
#include "page_engine.h"
#include "image_cache.h"
#include "css_anim.h"
#include "dom_store.h"
#include "dom_wrap.h"
#include "html_dom.h"
#include "platform.h"
#include "det_clock.h"
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "gc_platform.h"
#include "browser_api_impl.h"
#include "browser_api_impl_internal.h"

/* The cached forced layout. */
/* The layout the queries read: the page's own (the frame's, page_engine.c)
 * for its main document, so a frame and a script's query lay it out once
 * between them, each from the other's record; a layout of its own for
 * another realm's.  Off unless CYBER_SHARED_LAYOUT=1: measured no faster. */
static LayoutContext g_lq_own;
static LayoutContext *g_lq_lc = &g_lq_own;
/* The other document's layout, parked (lq_park): its context (g_lq_own or g_lq_alt, whichever g_lq_lc is not),
 * its document's reference and the style maps' generation it was styled in.  CNN's ad frames and the page took
 * turns at forced layouts, the page's laid out from nothing each turn (~50 ms, 72 times a load). */
static LayoutContext g_lq_alt;
static HtmlDocument *g_lq_park_doc;
static uint64_t g_lq_park_maps_gen;
/* (and what it was laid out at: its mirror version, viewport, relayout requests, image sizes, animation frame --
 * all the same when it is back, its layout is taken as it is) */
static struct { uint64_t key, relayouts, cssom, img_gen, anim_frame; double vw, vh; } g_lq_park;
static uint64_t g_lq_park_same;
#define LQ_IS_OWN(lc) ((lc) == &g_lq_own || (lc) == &g_lq_alt)
static bool g_lq_shared;
/* CYBER_SHARED_LAYOUT=1: queries lay out the page frame's own LayoutContext (off by default, see lq_ensure).
 * CYBER_SHARED_LAYOUT=2: only while the main button is held (a drag: dom_events.js __cyberLqHeld), the frame and the
 * drag's queries laying the page out once between them; YouTube's scrub ~15% less CPU a move, but the queries'
 * paint-only path is off while shared (the volume drag's), so not yet the default */
static bool g_lq_held;
static int lq_shared_env(void) {
    static int e_ = -1;
    if (e_ < 0) { const char *e = cyber_getenv("CYBER_SHARED_LAYOUT"); e_ = e && e[0] == '1' ? 1 : e && e[0] == '2' ? 2 : 0; }
    return e_ == 1 || (e_ == 2 && g_lq_held);
}
static GCValue js_lq_held(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    g_lq_held = argc > 0 && JS_ToBool(ctx, argv[0]);
    return JS_UNDEFINED;
}
#define g_lq_layout (*g_lq_lc)
static HtmlDocument *g_lq_doc;
static bool g_lq_valid;
static uint64_t g_lq_key;
static double g_lq_vw, g_lq_vh;
static bool g_lq_running;
/* The next layout styles display:none subtrees too (a computed-style query
 * reached an element inside one); layouts that did. */
static bool g_lq_style_all;
static uint64_t g_lq_maps_gen;   /* (the style cache's map generation the layout was styled in) */
static uint64_t g_lq_style_all_layouts;
/* Store slot -> layout box index (+1; 0 = no box), and the NodeId that
 * owned the slot when the layout ran (a reused slot is a different node). */
static int *g_lq_box_of_slot;
static NodeId *g_lq_id_of_slot;
static uint32_t g_lq_slot_cap;

static uint64_t g_lq_queries;
uint64_t g_lq_layouts;   /* (computed_style.c keys its parent snapshots on it too) */
static uint64_t g_lq_layout_us, g_lq_layout_cpu_us;   /* wall and this thread's CPU */
/* Mirror change-log position and relayout requests at the cached layout;
 * layouts kept because nothing since could change a box. */
static uint64_t g_lq_change_pos, g_lq_relayouts, g_lq_kept, g_lq_region_layouts;
/* Relayout requests other than CSSOM sheet edits since the cached layout: those
 * reach the mirror as SHEETS records (html_dom.c g_dom_cssom_relayouts), and the
 * style cache restyles what the edited rules name rather than everything */
extern uint64_t g_dom_cssom_relayouts, g_dom_cssom_inert;
static uint64_t g_lq_cssom, g_lq_cssom_inert;
static bool lq_relayout_asked(void)
{
    /* (an edit no element matched asks no relayout, css_style_decl.c js_relayout: not counted against the requests) */
    return g_dom_relayout_requests - g_lq_relayouts != (g_dom_cssom_relayouts - g_lq_cssom) - (g_dom_cssom_inert - g_lq_cssom_inert);
}
static bool g_lq_none_ask, g_lq_none_hit, g_lq_none_last;   /* (a metric asked: lq_none_at may answer; it did) */
static bool lq_none_at(NodeId id);
static uint64_t g_lq_change_pos0;   /* the change log position of the cached layout (CYBER_LQ_LOG) */

/* Changes past a subtree, as their anchors (layout indices; see the top of
 * the file and lq_anchor_independent). */
#define LQ_ANCHOR_MAX 64
static int g_lq_anchor[LQ_ANCHOR_MAX];
/* Per anchor: the region it stays in (-1: none), and whether it may restyle
 * through :has(). */
static int g_lq_anchor_bound[LQ_ANCHOR_MAX];
static bool g_lq_anchor_has[LQ_ANCHOR_MAX];
/* Per anchor: its own style holds (the change is inside it), and, for an
 * attribute change, its later siblings may restyle. */
static bool g_lq_anchor_kept[LQ_ANCHOR_MAX];
static bool g_lq_anchor_sib[LQ_ANCHOR_MAX];
/* (whether the change can restyle elements after it that are not inside it: an attribute some rule tests right
 * before a + or ~, a state, :empty flipping with + or ~ around -- anything but an attribute or children change at the
 * anchor itself counts) */
static bool g_lq_anchor_sibx[LQ_ANCHOR_MAX];
/* (the query reads only the element's own style -- display, visibility, white-space, text-transform: innerText's
 * walk.  Where its box sits does not matter, only whether a rule could restyle it: __cyberTextStyle) */
static bool g_lq_text_only;
/* (a text-style ask of an element with no box yet: its nearest box's text style asked instead, the element's own
 * declarations matched on the mirror -- layout_query_text_names) */
static bool g_lq_text_boxless;
/* Per anchor: its own style was restyled on demand (lq_anchor_style_kept);
 * queries that found it as before. */
static bool g_lq_anchor_tried[LQ_ANCHOR_MAX];
static bool g_lq_anchor_colors[LQ_ANCHOR_MAX];   /* (restyled on demand: only its colors differ) */
static bool g_lq_anchor_props[LQ_ANCHOR_MAX];    /* (restyled on demand: its own style the same, only custom properties differ) */
static uint64_t g_lq_ondemand_kept;
static int g_lq_nanchor;
/* Per layout index: preorder position and one past its subtree's last. */
static int *g_lq_pos, *g_lq_end;
static int g_lq_pos_cap;
static bool g_lq_pos_ok;           /* g_lq_pos / g_lq_end describe the cached layout */
/* Per layout index: what the anchors need of the node (LQ_KIND_*). */
enum { LQ_KIND_TEXT = 1, LQ_KIND_ROW = 2, LQ_KIND_CELL = 4 };
static unsigned char *g_lq_kind;
/* Per layout index: its store node, and the last independence answer per
 * ask (bit 2*ask: known, 2*ask+1: independent) with the anchor set it was
 * for. */
static NodeId *g_lq_ids;
static unsigned char *g_lq_ind;
static uint32_t *g_lq_ind_ver;
static uint32_t g_lq_anchor_ver = 1;
static uint64_t g_lq_anchor_answers;   /* queries answered past anchors */

/* Cheap change detection.  Serializing the document to see whether it changed
 * costs tens of milliseconds on a large page, and scripts query layout
 * thousands of times between mutations.  The store's version counters, the
 * write epoch of watched (style) objects and the layout-request counter
 * (CSSOM sheet edits) cover nearly every change; what they miss (properties
 * that live only on JS objects) is caught by a full check at least every
 * LQ_FULL_CHECK_MS. */
enum { LQ_CHEAP_N = 5 };
#define LQ_FULL_CHECK_MS 1000
static uint64_t g_lq_cheap[LQ_CHEAP_N];
static bool g_lq_cheap_ok;
static unsigned long long g_lq_full_at;
static uint64_t g_lq_cheap_hits;

static void lq_cheap_key(uint64_t k[LQ_CHEAP_N])
{
    k[0] = g_dom.structure_version;
    k[1] = g_dom.attr_version;
    k[2] = g_dom.text_version;
    k[3] = JS_watched_write_epoch;
    k[4] = g_dom_layout_requests;
}

void layout_api_stats(uint64_t *queries, uint64_t *layouts, uint64_t *layout_ms)
{
    if (queries) *queries = g_lq_queries;
    if (layouts) *layouts = g_lq_layouts;
    if (layout_ms) *layout_ms = g_lq_layout_us / 1000;
}

uint64_t layout_api_kept(void)
{
    return g_lq_kept;
}

uint64_t layout_api_region_layouts(void)
{
    return g_lq_region_layouts;
}

static void lq_free_keeping(bool keep_tree)
{
    /* (css_layout_run keeps the tree when it can) */
    if (!keep_tree && g_lq_shared && cyber_getenv("CYBER_DUP_LOG")) fprintf(stderr, "[dup] the shared tree freed by the queries\n");
    if (!keep_tree) css_layout_tree_free(&g_lq_layout);   /* also a failed run's partial tree (the page's too, when shared: its next frame lays out anew) */
    if (g_lq_doc) html_document_free(g_lq_doc);
    g_lq_doc = NULL;
    g_lq_valid = false;
    if (g_lq_box_of_slot) memset(g_lq_box_of_slot, 0, g_lq_slot_cap * sizeof(int));
}

static void lq_free(void)
{
    lq_free_keeping(false);
}

static void lq_park_drop(void)
{
    LayoutContext *o = g_lq_lc == &g_lq_own ? &g_lq_alt : &g_lq_own;
    if (g_lq_park_doc || o->tree.count) css_layout_tree_free(o);
    if (g_lq_park_doc) html_document_free(g_lq_park_doc);
    g_lq_park_doc = NULL;
}

static bool lq_park_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = cyber_getenv("CYBER_LQ_PARK"); on = !(e && e[0] == '0'); }
    return on;
}

void layout_api_invalidate(void)
{
    lq_park_drop();
    /* (the page's layout, shared: its tree kept, the next layout is ours anew) */
    if (g_lq_shared) lq_free_keeping(true);
    else lq_free();
    g_lq_key = 0;
    g_lq_cheap_ok = false;
}

static double window_number(JSContextHandle ctx, const char *name, double fallback)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue v = JS_GetPropertyStr(ctx, global, name);
    double d = fallback;
    if (JS_IsNumber(v)) JS_ToFloat64(ctx, &d, v);
    /* (a frame can be of no size at all) */
    return d >= 0.0 ? d : fallback;
}

static void lq_map_slots(void)
{
    LayoutContext *lc = &g_lq_layout;
    g_lq_pos_ok = false;
    for (int i = 0; i < lc->tree.count; i++) {
        HtmlNode *hn = (HtmlNode *)po_array_payload(&g_lq_doc->array, lc->tree.nodes[i].dom_node_idx);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id) continue;
        uint32_t slot = dom_slot(hn->store_id);
        if (slot >= g_lq_slot_cap) {
            uint32_t cap = g_lq_slot_cap ? g_lq_slot_cap : 4096;
            while (cap <= slot) cap *= 2;
            int *b = (int *)realloc(g_lq_box_of_slot, cap * sizeof(int));
            NodeId *n = (NodeId *)realloc(g_lq_id_of_slot, cap * sizeof(NodeId));
            if (!b || !n) { free(b ? b : g_lq_box_of_slot); free(n ? n : g_lq_id_of_slot);
                            g_lq_box_of_slot = NULL; g_lq_id_of_slot = NULL; g_lq_slot_cap = 0; return; }
            memset(b + g_lq_slot_cap, 0, (cap - g_lq_slot_cap) * sizeof(int));
            memset(n + g_lq_slot_cap, 0, (cap - g_lq_slot_cap) * sizeof(NodeId));
            g_lq_box_of_slot = b;
            g_lq_id_of_slot = n;
            g_lq_slot_cap = cap;
        }
        g_lq_box_of_slot[slot] = i + 1;
        g_lq_id_of_slot[slot] = hn->store_id;
    }
    /* Document order, for the anchors. */
    int n = lc->tree.count;
    if (g_lq_pos_cap < n) {
        int *p = (int *)realloc(g_lq_pos, (size_t)n * sizeof(int));
        int *e = p ? (int *)realloc(g_lq_end, (size_t)n * sizeof(int)) : NULL;
        unsigned char *kd = e ? (unsigned char *)realloc(g_lq_kind, (size_t)n) : NULL;
        NodeId *ids = kd ? (NodeId *)realloc(g_lq_ids, (size_t)n * sizeof(NodeId)) : NULL;
        unsigned char *ind = ids ? (unsigned char *)realloc(g_lq_ind, (size_t)n) : NULL;
        uint32_t *iv = ind ? (uint32_t *)realloc(g_lq_ind_ver, (size_t)n * sizeof(uint32_t)) : NULL;
        if (p) g_lq_pos = p;
        if (e) g_lq_end = e;
        if (kd) g_lq_kind = kd;
        if (ids) g_lq_ids = ids;
        if (ind) g_lq_ind = ind;
        if (iv) g_lq_ind_ver = iv;
        if (!iv) { g_lq_pos_cap = 0; return; }
        g_lq_pos_cap = n;
    }
    for (int k = 0; k < n; k++) g_lq_pos[lc->tree.preorder[k]] = k;
    for (int i = 0; i < n; i++) {
        HtmlNode *hn = (HtmlNode *)po_array_payload(&g_lq_doc->array, lc->tree.nodes[i].dom_node_idx);
        g_lq_kind[i] = !hn ? 0 : hn->type == HTML_NODE_TEXT ? LQ_KIND_TEXT :
                       hn->type == HTML_NODE_ELEMENT && hn->tag_name && strcasecmp(hn->tag_name, "tr") == 0 ? LQ_KIND_ROW : 0;
        if (hn && hn->type == HTML_NODE_ELEMENT && hn->tag_name &&
            (strcasecmp(hn->tag_name, "td") == 0 || strcasecmp(hn->tag_name, "th") == 0))
            g_lq_kind[i] |= LQ_KIND_CELL;
        g_lq_ids[i] = hn ? hn->store_id : 0;
        g_lq_ind_ver[i] = 0;
    }
    for (int k = n - 1; k >= 0; k--) {
        int i = lc->tree.preorder[k];
        int last = k;
        for (int c = lc->tree.nodes[i].first_child_idx; c >= 0; c = lc->tree.nodes[c].next_sibling_idx)
            if (g_lq_end[c] - 1 > last) last = g_lq_end[c] - 1;
        g_lq_end[i] = last + 1;
    }
    g_lq_pos_ok = true;
}

/* The snapshot was just checked (or rebuilt) against the live document. */
static void lq_note_full_check(unsigned long long now)
{
    lq_cheap_key(g_lq_cheap);
    g_lq_cheap_ok = true;
    g_lq_full_at = now;
}

/* Bring the cached layout up to date with the document; false when there is
 * nothing to lay out. */
static NodeId g_lq_who;   /* element whose query is being answered (CYBER_LQ_LOG) */
/* CYBER_LQ_LOG=1: why each forced layout runs; 2: also each changed region. */
static int g_lq_log = -1;

/* Where store element `id` stands in the cached layout: 2 inside a
 * display:none subtree (an ancestor's box is display:none), 1 its own box is
 * display:none, 0 rendered, -1 not known (no box, nor one above it that is
 * hidden). */
static int lq_box_index(NodeId id);
static int lq_hidden(NodeId id)
{
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    int idx = lq_box_index(id);
    if (idx >= 0) {
        for (int a = nodes[idx].parent_idx; a >= 0; a = nodes[a].parent_idx)
            if (g_lq_layout.boxes[a].s->display == CSS_DISPLAY_NONE) return 2;
        return g_lq_layout.boxes[idx].s->display == CSS_DISPLAY_NONE ? 1 : 0;
    }
    /* Not in the layout (added since): what holds it. */
    for (NodeId a = dom_parent(id); a && dom_kind(a) == DOM_K_ELEMENT; a = dom_parent(a)) {
        int ai = lq_box_index(a);
        if (ai < 0) continue;
        for (int b = ai; b >= 0; b = nodes[b].parent_idx)
            if (g_lq_layout.boxes[b].s->display == CSS_DISPLAY_NONE) return 2;
        return -1;
    }
    return -1;
}

static const HtmlAttribute *lq_attr_find(const HtmlAttribute *list, const char *name)
{
    for (const HtmlAttribute *a = list; a; a = a->next)
        if (a->name == name || strcmp(a->name, name) == 0) return a;
    return NULL;
}

/* Parts of the cached layout that changes since it may have altered, as
 * layout indices of subtree roots.  A query about an element in one (or
 * about the scroll extent of an ancestor of one) lays out again; any other
 * reads the cached boxes, which a new layout would compute the same. */
#define LQ_DIRTY_MAX 64
static int g_lq_dirty[LQ_DIRTY_MAX];
static bool g_lq_dirty_move[LQ_DIRTY_MAX];   /* only moved: sizes inside hold */
static int g_lq_ndirty;
/* What the query being answered reads of its element's box. */
typedef enum {
    LQ_ASK_POS,       /* position (offsetTop/Left, getBoundingClientRect): the default */
    LQ_ASK_SIZE,      /* size and borders (offsetWidth/Height, client*) */
    LQ_ASK_EXTENT,    /* scroll extent: its descendants' boxes too */
    LQ_ASK_STYLE,     /* computed style, display, position (font size, offsetParent) */
} LqAsk;
static LqAsk g_lq_ask;
/* Per layout index: 2 inside a changed region, 1 inside one that only
 * moved (built when the regions change). */
static unsigned char *g_lq_mark;
static int g_lq_mark_cap;
static bool g_lq_mark_stale;

static bool lq_is_ancestor_or_self(int a, int d)
{
    for (int x = d; x >= 0; x = g_lq_layout.tree.nodes[x].parent_idx)
        if (x == a) return true;
    return false;
}

/* A region at `root`: every box inside may differ, or (move) only their
 * positions do.  False when the region list is full. */
static bool lq_dirty_add(int root, bool move)
{
    for (int i = 0; i < g_lq_ndirty; i++)
        if ((!g_lq_dirty_move[i] || move) && lq_is_ancestor_or_self(g_lq_dirty[i], root)) return true;
    int w = 0;
    for (int i = 0; i < g_lq_ndirty; i++) {
        if ((g_lq_dirty_move[i] || !move) && lq_is_ancestor_or_self(root, g_lq_dirty[i])) continue;
        g_lq_dirty_move[w] = g_lq_dirty_move[i];
        g_lq_dirty[w++] = g_lq_dirty[i];
    }
    g_lq_ndirty = w;
    if (g_lq_ndirty == LQ_DIRTY_MAX) return false;
    g_lq_dirty_move[g_lq_ndirty] = move;
    g_lq_dirty[g_lq_ndirty++] = root;
    g_lq_mark_stale = true;
    return true;
}

/* Mark every box inside a region (stackless pre-order walk of each). */
static bool lq_marks(void)
{
    int n = g_lq_layout.tree.count;
    if (!g_lq_mark_stale && g_lq_mark_cap >= n) return true;
    if (g_lq_mark_cap < n) {
        unsigned char *m = (unsigned char *)realloc(g_lq_mark, (size_t)n);
        if (!m) return false;
        g_lq_mark = m;
        g_lq_mark_cap = n;
    }
    memset(g_lq_mark, 0, (size_t)n);
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    for (int i = 0; i < g_lq_ndirty; i++) {
        int root = g_lq_dirty[i];
        unsigned char v = g_lq_dirty_move[i] ? 1 : 2;
        int x = root;
        while (x >= 0) {
            if (g_lq_mark[x] < v) g_lq_mark[x] = v;
            if (nodes[x].first_child_idx >= 0) { x = nodes[x].first_child_idx; continue; }
            while (x != root && nodes[x].next_sibling_idx < 0) x = nodes[x].parent_idx;
            x = x == root ? -1 : nodes[x].next_sibling_idx;
        }
    }
    g_lq_mark_stale = false;
    return true;
}

/* Element `q` (cached box `qi`, -1 none) inside a region, by where it
 * was laid out or where it is now (it may have moved into one): 2 a
 * changed one, 1 one that only moved, 0 none. */
static int lq_in_region(NodeId q, int qi)
{
    if (!g_lq_ndirty) return 0;
    if (!lq_marks()) return 2;
    int m = qi >= 0 ? g_lq_mark[qi] : 0;
    for (NodeId a = dom_parent(q); a && dom_kind(a) == DOM_K_ELEMENT && m < 2; a = dom_parent(a)) {
        int ai = lq_box_index(a);
        if (ai >= 0 && g_lq_mark[ai] > m) m = g_lq_mark[ai];
    }
    return m;
}

/* Is box `idx`'s width (horizontal) or height fixed by its own style, not
 * by its insets? */
static bool lq_size_definite(const LayoutBox *b, bool horizontal)
{
    return horizontal ? (b->s->width_set || b->s->width_percent > 0.0 || b->s->width_keyword)
                      : (b->s->height_set || b->s->height_percent > 0.0);
}

static bool lq_out_of_flow(int idx)
{
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    return b->s->position == CSS_POSITION_ABSOLUTE || b->s->position == CSS_POSITION_FIXED;
}

/* The nearest out-of-flow box at (self) or above `idx`, or -1.  Nothing
 * outside such a box depends on its size or on what it contains: flow,
 * intrinsic sizes and shrink-to-fit all skip it. */
static int lq_out_of_flow_root(int idx, bool self)
{
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    for (int a = self ? idx : nodes[idx].parent_idx; a >= 0; a = nodes[a].parent_idx)
        if (lq_out_of_flow(a)) return a;
    return -1;
}

/* The box of element `id`, or (*inside set) the box of the nearest store
 * ancestor that has one; -1 for neither. */
static int lq_box_or_holder(NodeId id, bool *inside)
{
    *inside = false;
    int idx = lq_box_index(id);
    if (idx >= 0) return idx;
    *inside = true;
    for (NodeId a = dom_parent(id); a && dom_kind(a) == DOM_K_ELEMENT; a = dom_parent(a)) {
        int ai = lq_box_index(a);
        if (ai >= 0) return ai;
    }
    return -1;
}

/* What attribute changes `was` -> `now` reach: *other when an attribute
 * other than style matters to some selector or to layout, *self when one
 * (or the inline style) can change how the element itself is laid out; the
 * furthest reach of the inline style change (css_layout_inline_style_reach). */
static void lq_attrs_reach(const HtmlAttribute *was, const HtmlAttribute *now, bool *other, bool *self,
                           int *style_reach, unsigned *sides, char *why, size_t cap, const char *tag)
{
    *other = false;
    *self = false;
    *style_reach = 0;
    *sides = 0;
    const HtmlAttribute *c0 = lq_attr_find(was, "class"), *c1 = lq_attr_find(now, "class");
    const HtmlAttribute *i0 = lq_attr_find(was, "id"), *i1 = lq_attr_find(now, "id");
    LayoutAttrOwner owner = { { c0 ? c0->value : NULL, c1 ? c1->value : NULL },
                              { i0 ? i0->value : NULL, i1 ? i1->value : NULL } };
    /* The style attributes, all together: a script animation's style is a
     * second one after the element's own (the mirror's), which a lookup by
     * name never reached (one removed went unseen). */
    {
        char *sv[2] = { NULL, NULL };
        for (int side = 0; side < 2; side++) {
            size_t len = 0;
            for (const HtmlAttribute *a = side ? now : was; a; a = a->next)
                if (!strcmp(a->name, "style")) len += strlen(a->value) + 1;
            if (!len) continue;
            sv[side] = (char *)malloc(len + 1);
            if (!sv[side]) continue;
            sv[side][0] = 0;
            for (const HtmlAttribute *a = side ? now : was; a; a = a->next)
                if (!strcmp(a->name, "style")) { if (sv[side][0]) strcat(sv[side], ";"); strcat(sv[side], a->value); }
        }
        if (!(sv[0] && sv[1] && !strcmp(sv[0], sv[1])) && (sv[0] || sv[1])) {
            unsigned s = 0;
            int r = css_layout_inline_style_reach(&g_lq_layout, &owner, sv[0], sv[1], &s);
            *sides |= s;
            if (r > 0) *self = true;
            if (r > *style_reach) {
                *style_reach = r;
                snprintf(why, cap, "<%s> style [%.50s -> %.50s]", tag, sv[0] ? sv[0] : "", sv[1] ? sv[1] : "");
            }
        }
        free(sv[0]);
        free(sv[1]);
    }
    for (int pass = 0; pass < 2; pass++) {
        for (const HtmlAttribute *a = pass ? was : now; a; a = a->next) {
            if (strcmp(a->name, "style") == 0) continue;   /* (above) */
            const HtmlAttribute *o = lq_attr_find(pass ? now : was, a->name);
            if (pass && o) continue;                       /* seen in the first pass */
            const char *ov = pass ? a->value : (o ? o->value : NULL);
            const char *nv = pass ? NULL : a->value;
            if (ov && nv && strcmp(ov, nv) == 0) continue;
            if (strcmp(a->name, "style") == 0) {
                unsigned s = 0;
                int r = css_layout_inline_style_reach(&g_lq_layout, &owner, ov, nv, &s);
                *sides |= s;
                if (r > 0) *self = true;
                if (r > *style_reach) {
                    *style_reach = r;
                    if (!*other) snprintf(why, cap, "<%s> style [%.50s -> %.50s]", tag, ov ? ov : "", nv ? nv : "");
                }
            } else if (css_layout_attr_change_matters(&g_lq_layout, &owner, a->name, ov, nv)) {
                if (!*other) snprintf(why, cap, "<%s> %s [%.40s -> %.40s]", tag, a->name, ov ? ov : "", nv ? nv : "");
                *other = true;
                if (!*self && css_layout_attr_change_restyles_self(&g_lq_layout, &owner, a->name, ov, nv)) {
                    *self = true;
                    if (g_lq_log > 2)
                        fprintf(stderr, "[LQ] restyles itself: <%s> %s [%s] -> [%s]\n", tag, a->name, ov ? ov : "",
                                nv ? nv : "");
                }
            }
        }
    }
}

static bool lq_has_reach(int i, bool self);

/* ---- What a change carries, for :has() ----
 * The tags, ids, classes and attribute names of the elements a change adds,
 * removes or changes (css_layout_has_key): a :has() rule whose argument names
 * none of them does not flip (css_layout_has_flip_keys). */
#define LQ_CK_MAX 1024
static uint64_t g_lq_ck[LQ_CK_MAX];
static int g_lq_ckn;
static bool g_lq_ck_all;   /* (not known: any rule may flip) */
static bool g_lq_ck_on;    /* (lq_has_reach for the change lq_ck_build noted: subjects it cannot flip left out) */

static void lq_ck_add(uint64_t k)
{
    for (int i = 0; i < g_lq_ckn; i++) if (g_lq_ck[i] == k) return;
    if (g_lq_ckn == LQ_CK_MAX) { g_lq_ck_all = true; return; }
    g_lq_ck[g_lq_ckn++] = k;
}
static void lq_ck_tokens(char kind, const char *v)
{
    for (const char *c = v ? v : ""; *c;) {
        while (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r' || *c == '\f') c++;
        const char *e = c;
        while (*e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r' && *e != '\f') e++;
        if (e > c) lq_ck_add(css_layout_has_key(kind, c, (size_t)(e - c)));
        c = e;
    }
}
/* (the :has() value tests attribute name_key = v passes: their keys too) */
extern int css_layout_has_value_keys(uint64_t name_key, const char *s, size_t sl, uint64_t *out, int cap);
static void lq_ck_values(uint64_t name_key, const char *v, size_t vl)
{
    uint64_t vk[16];
    int n = css_layout_has_value_keys(name_key, v, vl, vk, 16);
    if (n > 16) { g_lq_ck_all = true; return; }
    for (int i = 0; i < n; i++) lq_ck_add(vk[i]);
}
static void lq_ck_attrs(const HtmlAttribute *a)
{
    for (; a; a = a->next) {
        if (!a->name) continue;
        uint64_t nk_ = css_layout_has_key('[', a->name, strlen(a->name));
        lq_ck_add(nk_);
        lq_ck_values(nk_, a->value, a->value ? strlen(a->value) : 0);
        if (!strcmp(a->name, "class")) lq_ck_tokens('.', a->value);
        else if (!strcmp(a->name, "id")) lq_ck_tokens('#', a->value);
    }
}
static void lq_ck_node(NodeId id)
{
    if (!id || !dom_valid(id)) { g_lq_ck_all = true; return; }
    if (dom_kind(id) != DOM_K_ELEMENT) return;
    const char *t = dom_tag_name(id);
    if (t) lq_ck_add(css_layout_has_key('t', t, strlen(t)));
    int na = dom_attr_count(id);
    for (int k = 0; k < na; k++) {
        const DomAttr *da = dom_attr_at(id, k);
        const char *ln = dom_attr_local_name(da);
        if (!ln) continue;
        uint64_t nk_ = css_layout_has_key('[', ln, strlen(ln));
        lq_ck_add(nk_);
        lq_ck_values(nk_, da->value.s, da->value.len);
    }
    lq_ck_tokens('.', dom_get_attr_str(id, "class"));
    lq_ck_tokens('#', dom_get_attr_str(id, "id"));
}
/* The keys of change c (box idx holds it; inside: idx an ancestor's). */
static void lq_ck_build(const HtmlMirrorChange *c, int idx, bool inside)
{
    g_lq_ckn = 0;
    g_lq_ck_all = false;
    if (c->kind == HTML_MIRROR_ATTRS) {
        lq_ck_attrs(c->old_attrs);
        lq_ck_attrs(c->new_attrs);
        if (c->id && dom_valid(c->id) && dom_tag_name(c->id)) lq_ck_add(css_layout_has_key('t', dom_tag_name(c->id), strlen(dom_tag_name(c->id))));
        return;
    }
    if (c->kind != HTML_MIRROR_CHILDREN || inside || idx < 0 || !g_lq_pos_ok || !g_lq_ids) { g_lq_ck_all = true; return; }
    /* (what it holds now, and what its box held when laid out: added and removed both) */
    int seen = 0;
    NodeId root = c->id;
    lq_ck_node(root);   /* (the parent too: its children's positions moved, css_layout's has_arg_keys) */
    for (NodeId x = dom_first_child(root); x && !g_lq_ck_all;) {
        if (++seen > 4000) { g_lq_ck_all = true; break; }
        lq_ck_node(x);
        NodeId f = dom_first_child(x);
        if (f) { x = f; continue; }
        while (x && x != root && !dom_next_sibling(x)) x = dom_parent(x);
        x = x && x != root ? dom_next_sibling(x) : 0;
    }
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    for (int b = nodes[idx].first_child_idx; b >= 0 && !g_lq_ck_all;) {
        if (++seen > 8000) { g_lq_ck_all = true; break; }
        if (!(g_lq_kind[b] & LQ_KIND_TEXT) && b < g_lq_pos_cap) lq_ck_node(g_lq_ids[b]);
        if (nodes[b].first_child_idx >= 0) { b = nodes[b].first_child_idx; continue; }
        while (b >= 0 && b != idx && nodes[b].next_sibling_idx < 0) b = nodes[b].parent_idx;
        b = b >= 0 && b != idx ? nodes[b].next_sibling_idx : -1;
    }
}
/* Can the change whose keys lq_ck_build noted flip a :has() rule with box s its subject? */
static bool lq_ck_flips(int s)
{
    if (g_lq_ck_all) return true;
    uint64_t k[64];
    int n = css_layout_has_flip_keys(&g_lq_layout, s, k, 64);
    if (n < 0) return true;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < g_lq_ckn; j++) if (k[i] == g_lq_ck[j]) return true;
    return false;
}

/* Whether an attribute change can restyle what comes after the element and is not inside it (+ and ~ rules);
 * the same attributes (a state changed): it can */
static bool lq_attrs_reach_later(const HtmlAttribute *was, const HtmlAttribute *now)
{
    bool any = false;
    for (int pass = 0; pass < 2; pass++) {
        for (const HtmlAttribute *a = pass ? was : now; a; a = a->next) {
            const HtmlAttribute *o = lq_attr_find(pass ? now : was, a->name);
            if (pass && o) continue;
            const char *ov = pass ? a->value : (o ? o->value : NULL);
            const char *nv = pass ? NULL : a->value;
            if (ov && nv && strcmp(ov, nv) == 0) continue;
            any = true;
            if (css_layout_attr_change_reaches_later(&g_lq_layout, a->name, ov, nv)) return true;
        }
    }
    return !any;
}

/* What change `c` can alter in the cached layout: -2 nothing, -1 more than a
 * subtree, else the layout index of the subtree it stays in (*move: where
 * boxes only move).  *anchor is the box whose subtree, ancestors and
 * followers it can alter (lq_anchor_independent; -1 for anything), *from
 * the lowest box whose own style it cannot change (where a size boundary
 * around it may start), *has whether it may restyle more through :has(),
 * and *kept whether the anchor's own style holds. */
static int lq_change_reach(const HtmlMirrorChange *c, char *why, size_t cap, bool *move, int *anchor, int *from,
                           bool *has_out, bool *kept)
{
    *move = false;
    *anchor = -1;
    *from = -1;
    *has_out = false;
    *kept = false;
    const char *tag = c->id && dom_valid(c->id) ? dom_tag_name(c->id) : "?";
    /* (rules no element matched when inserted: what is laid out holds) */
    if (c->kind == HTML_MIRROR_SHEETS && c->inert == 1) return -2;
    if (c->kind == HTML_MIRROR_SHEETS) { snprintf(why, cap, "stylesheets (<%s>%s)", tag, c->inert == 2 ? " elements" : c->inert == 3 ? " cssom" : ""); return -1; }
    int st = lq_hidden(c->id);
    bool inside;
    int idx = lq_box_or_holder(c->id, &inside);
    /* What :has() can restyle: from an attribute change, the ancestors (and
     * their earlier siblings); from changed children (or a new element's
     * attributes), the box holding them too. */
    if (idx >= 0) { lq_ck_build(c, idx, inside); g_lq_ck_on = true; }
    bool has = idx < 0 ? css_layout_has_any(&g_lq_layout)
                       : lq_has_reach(idx, c->kind == HTML_MIRROR_CHILDREN || inside);
    g_lq_ck_on = false;
    *has_out = has;
    /* Inside a display:none subtree (or under its own display:none box,
     * unless :empty flips with it), only :has() could see a change. */
    bool hidden = st == 2 || (st == 1 && c->kind == HTML_MIRROR_CHILDREN &&
                              (!c->empty_changed || !css_layout_uses_empty(&g_lq_layout)));
    if (hidden && !has) return -2;
    if (c->kind == HTML_MIRROR_ATTRS) {
        bool other, self;
        int reach;
        unsigned sides;
        lq_attrs_reach(c->old_attrs, c->new_attrs, &other, &self, &reach, &sides, why, cap, tag);
        /* (the same attributes: a state the browser set changed, :focus or :popover-open, which any rule may read) */
        {
            const HtmlAttribute *oa = c->old_attrs, *na = c->new_attrs;
            while (oa && na && oa->name == na->name && oa->value && na->value && !strcmp(oa->value, na->value)) { oa = oa->next; na = na->next; }
            if (!oa && !na) { other = true; snprintf(why, cap, "element state"); }
            /* (with attributes that changed too, ones no rule reads) */
            if (c->state_changed && !other) { other = true; snprintf(why, cap, "element state (and attributes)"); }
        }
        /* (its inline style alone, which no selector tests (reach 3 when one
         * does): :has() reads attributes, not styles, and sees nothing) */
        if (g_lq_log > 1) fprintf(stderr, "[LQ] attrs <%s>: other %d, self %d, reach %d, has %d\n", tag, (int)other, (int)self, reach, (int)has);
        if (has && !other && reach < 3) {
            has = *has_out = false;
            if (hidden) return -2;
        }
        if (!other && reach == 0) return -2;
        if (idx < 0) return -1;
        /* An attribute can restyle earlier siblings through :nth-last-child(of S). */
        *anchor = !inside && css_layout_uses_last_of(&g_lq_layout) ? g_lq_layout.tree.nodes[idx].parent_idx : idx;
        *kept = inside || !self || *anchor != idx;
        *from = *anchor == idx && !*kept ? g_lq_layout.tree.nodes[idx].parent_idx : *anchor;
        /* :has() may restyle what holds it or comes before it: no region. */
        if (has) return -1;
        /* Its inline style alone: offsets move just its subtree, and an
         * out-of-flow box keeps its size changes to itself.  Only a box
         * whose size the changed insets cannot set (an out-of-flow one with
         * auto width between left and right) keeps its size. */
        if (!inside && !other && (reach == 1 || (reach == 2 && lq_out_of_flow(idx)))) {
            const LayoutBox *b = &g_lq_layout.boxes[idx];
            unsigned ps = b->s->positioned_sides | sides;
            bool oof = lq_out_of_flow(idx);
            *move = reach == 1 &&
                    !(oof && (sides & (LAYOUT_SIDE_LEFT | LAYOUT_SIDE_RIGHT)) &&
                      (ps & LAYOUT_SIDE_LEFT) && (ps & LAYOUT_SIDE_RIGHT) && !lq_size_definite(b, true)) &&
                    !(oof && (sides & (LAYOUT_SIDE_TOP | LAYOUT_SIDE_BOTTOM)) &&
                      (ps & LAYOUT_SIDE_TOP) && (ps & LAYOUT_SIDE_BOTTOM) && !lq_size_definite(b, false));
            *anchor = idx;
            return idx;
        }
        /* An element strictly inside an out-of-flow box: its style, its
         * later siblings' and its descendants' all stay inside that box. */
        return lq_out_of_flow_root(idx, inside);
    }
    snprintf(why, cap, "<%s> children%s", tag, st == 2 || st == 1 ? " (hidden, :has)" : "");
    if (idx < 0) return -1;
    *anchor = idx;
    *kept = !(c->empty_changed && !inside && css_layout_uses_empty(&g_lq_layout));
    *from = *kept ? idx : g_lq_layout.tree.nodes[idx].parent_idx;
    if (has) return -1;
    /* Children of an out-of-flow box, or of anything inside one, reflow it
     * alone (unless :empty changes the box itself). */
    int a = lq_out_of_flow_root(idx, true);
    if (a == idx && !inside && c->empty_changed && css_layout_uses_empty(&g_lq_layout)) a = -1;
    return a;
}

/* ---- Anchors ----
 *
 * A change at anchor c can alter c's subtree, its ancestors' sizes and the
 * boxes after it, and nothing else, as layout places boxes in document order:
 * a block container stacks its children by the ones before, and its width
 * comes from its container.  A box wholly before c keeps its geometry when
 * nothing on its way up breaks that: the lowest box holding both (L), and
 * every box above, must be as wide and placed where they were (their width
 * not from their content, their position not from their own size or from
 * what follows), and nothing between the query and L may read the height of
 * a box that grows.  The rules follow this layout engine: flex rows place an
 * item by its siblings' main sizes, which come from their content unless
 * their basis and minimum are set; table rows size cells by their content;
 * column flex containers distribute their height. */

static bool lq_anchor_is_ancestor_or_self(int a, int d)
{
    return g_lq_pos[a] <= g_lq_pos[d] && g_lq_pos[d] < g_lq_end[a];
}

/* Note a change at anchor `a` that stays inside `bound`'s subtree (-1:
 * anywhere), with its flags (g_lq_anchor_has, _kept, _sib); false when the
 * list is full.  An anchor below another with the same bound adds nothing,
 * and two at one box keep the worse of their flags. */
static bool lq_anchor_add(int a, int bound, bool has, bool kept, bool sib, bool sibx)
{
    for (int i = 0; i < g_lq_nanchor; i++) {
        if (g_lq_anchor_bound[i] != bound) continue;
        if (g_lq_anchor[i] == a) {
            bool h = g_lq_anchor_has[i] || has, k = g_lq_anchor_kept[i] && kept, s = g_lq_anchor_sib[i] || sib;
            bool sx = g_lq_anchor_sibx[i] || sibx;
            if (h != g_lq_anchor_has[i] || k != g_lq_anchor_kept[i] || s != g_lq_anchor_sib[i] || sx != g_lq_anchor_sibx[i]) {
                g_lq_anchor_has[i] = h;
                g_lq_anchor_kept[i] = k;
                g_lq_anchor_sib[i] = s;
                g_lq_anchor_sibx[i] = sx;
                g_lq_anchor_tried[i] = false;
                g_lq_anchor_colors[i] = false;
                g_lq_anchor_props[i] = false;
                g_lq_anchor_ver++;
            }
            return true;
        }
        if (g_lq_anchor_has[i] >= has && lq_anchor_is_ancestor_or_self(g_lq_anchor[i], a)) return true;
    }
    int w = 0;
    for (int i = 0; i < g_lq_nanchor; i++) {
        if (g_lq_anchor_bound[i] == bound && has >= g_lq_anchor_has[i] &&
            lq_anchor_is_ancestor_or_self(a, g_lq_anchor[i])) continue;
        g_lq_anchor[w] = g_lq_anchor[i];
        g_lq_anchor_bound[w] = g_lq_anchor_bound[i];
        g_lq_anchor_has[w] = g_lq_anchor_has[i];
        g_lq_anchor_kept[w] = g_lq_anchor_kept[i];
        g_lq_anchor_tried[w] = g_lq_anchor_tried[i];
        g_lq_anchor_colors[w] = g_lq_anchor_colors[i];
        g_lq_anchor_props[w] = g_lq_anchor_props[i];
        g_lq_anchor_sibx[w] = g_lq_anchor_sibx[i];
        g_lq_anchor_sib[w++] = g_lq_anchor_sib[i];
    }
    g_lq_nanchor = w;
    if (g_lq_nanchor == LQ_ANCHOR_MAX) return false;
    g_lq_anchor[g_lq_nanchor] = a;
    g_lq_anchor_bound[g_lq_nanchor] = bound;
    g_lq_anchor_has[g_lq_nanchor] = has;
    g_lq_anchor_kept[g_lq_nanchor] = kept;
    g_lq_anchor_tried[g_lq_nanchor] = false;
    g_lq_anchor_colors[g_lq_nanchor] = false;
    g_lq_anchor_props[g_lq_nanchor] = false;
    g_lq_anchor_sibx[g_lq_nanchor] = sibx;
    g_lq_anchor_sib[g_lq_nanchor++] = sib;
    g_lq_anchor_ver++;
    return true;
}

static const LayoutBox *lq_box(int i) { return &g_lq_layout.boxes[i]; }
static int lq_parent(int i) { return g_lq_layout.tree.nodes[i].parent_idx; }

static bool lq_oof(const LayoutBox *b)
{
    return b->s->position == CSS_POSITION_ABSOLUTE || b->s->position == CSS_POSITION_FIXED;
}

/* Why the last independence test said no (CYBER_LQ_LOG=2). */
static const char *g_lq_no;
#define LQ_NO(why) do { g_lq_no = (why); return false; } while (0)

/* Does box b's geometry read the height of its containing block (out of
 * flow) or of its parent (in flow)? */
static bool lq_reads_cb_height(const LayoutBox *b)
{
    if (lq_oof(b) && (b->s->positioned_sides & LAYOUT_SIDE_BOTTOM)) return true;
    if (b->s->position != CSS_POSITION_STATIC && (b->s->inset_pct_bits & (1 | 4))) return true;   /* top, bottom % */
    return b->s->height_percent > 0.0 || (b->s->minmax_pct_bits & (4 | 8));               /* height, min/max-height % */
}

/* Block-level in block flow (not an atomic inline). */
static bool lq_block_level(const LayoutBox *b)
{
    return (b->s->display == CSS_DISPLAY_BLOCK || b->s->display == CSS_DISPLAY_FLEX || b->s->display == CSS_DISPLAY_GRID ||
            b->s->display == CSS_DISPLAY_LIST_ITEM || b->s->display == CSS_DISPLAY_OTHER) && !b->s->inline_level;
}

/* A box whose height its content cannot change. */
static bool lq_height_fixed(const LayoutBox *b)
{
    return b->s->height_set && b->s->height_percent <= 0.0;
}

/* The box an out-of-flow box b (layout index i) is positioned against, or
 * -1 for the viewport. */
static int lq_containing_block(int i)
{
    const LayoutBox *b = lq_box(i);
    if (b->s->position == CSS_POSITION_FIXED) return -1;
    int p = lq_parent(i);
    if (b->s->position == CSS_POSITION_ABSOLUTE)
        while (p >= 0 && lq_box(p)->s->position == CSS_POSITION_STATIC) p = lq_parent(p);
    return p;
}

/* The change stays inside the box the checks below walk up from (false: it may restyle that box's later
 * siblings too): then an out-of-flow box on the way holds it all, and its containing block, flow and
 * intrinsic sizes outside it keep theirs -- YouTube's player (absolute, height 100%) asked for its
 * clientWidth after each class change on it or its overlays laid the whole page out again.
 * CYBER_LQ_OOF_CUT=0: walked to the region's top as before. */
static bool g_lq_confined = true;
static bool lq_oof_cut(void)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_OOF_CUT"); env = !(e && e[0] == '0'); }
    return env && g_lq_confined;
}

/* Does box i's height stay what it was whatever its content: set, or a
 * percentage of (or, out of flow between top and bottom, the whole of) a
 * height that stays?  Heights outside `bound` (-1: none) do not change. */
static bool lq_height_free(int i, int bound)
{
    for (;;) {
        const LayoutBox *b = lq_box(i);
        if (lq_height_fixed(b) && !(b->s->minmax_pct_bits & (4 | 8))) return true;
        bool stretched = lq_oof(b) && !b->s->height_set && (b->s->positioned_sides & LAYOUT_SIDE_TOP) &&
                         (b->s->positioned_sides & LAYOUT_SIDE_BOTTOM);
        if (!(b->s->height_percent > 0.0 || stretched)) return false;
        if (lq_oof(b) && lq_oof_cut()) return true;         /* (its containing block cannot see the change) */
        int ref = lq_oof(b) ? lq_containing_block(i) : lq_parent(i);
        if (ref < 0) return true;                           /* the viewport */
        if (bound >= 0 && !lq_anchor_is_ancestor_or_self(bound, ref)) return true;
        i = ref;
    }
}

/* A box that lays its children out as a block (stacked by the ones before). */
static bool lq_block_container(int i)
{
    const LayoutBox *b = lq_box(i);
    return b->s->display != CSS_DISPLAY_INLINE && b->s->display != CSS_DISPLAY_FLEX &&
           b->s->display != CSS_DISPLAY_NONE && !(g_lq_kind[i] & LQ_KIND_ROW);
}

/* A flex row item whose main size its content cannot change: a set basis
 * (or width) and a minimum that is not its min-content width. */
static bool lq_flex_main_free(int i)
{
    const LayoutBox *b = lq_box(i);
    if (g_lq_kind[i] & LQ_KIND_TEXT) return false;
    bool w_def = (b->s->width_set || b->s->width_percent > 0.0) && !b->s->width_keyword;
    if (!(b->s->flex_basis_percent > 0.0 || b->s->flex_basis >= 0.0 || w_def)) return false;
    return b->min_width > 0.0 || (b->s->min_size_set & 1) || b->s->overflow != 0;
}

/* Is the width of box i, which holds the change, independent of its content? */
static bool lq_width_free(int i)
{
    const LayoutBox *b = lq_box(i);
    int p = lq_parent(i);
    if (p < 0) return true;                       /* the root: the viewport */
    if (b->s->width_keyword) LQ_NO("width keyword");
    bool definite = b->s->width_set || b->s->width_percent > 0.0;
    if (b->s->display == CSS_DISPLAY_INLINE) LQ_NO("inline");
    if (b->s->display == CSS_DISPLAY_INLINE_BLOCK || b->s->inline_level || b->s->float_side) {
        if (!definite) LQ_NO("shrink-to-fit width");
        return true;
    }
    if (lq_oof(b)) {
        if (!definite && !((b->s->positioned_sides & LAYOUT_SIDE_LEFT) && (b->s->positioned_sides & LAYOUT_SIDE_RIGHT)))
            LQ_NO("shrink-to-fit out-of-flow width");
        return true;
    }
    const LayoutBox *pb = lq_box(p);
    if (pb->s->display == CSS_DISPLAY_FLEX) {
        bool row = pb->s->flex_direction == CSS_FLEX_DIRECTION_ROW || pb->s->flex_direction == CSS_FLEX_DIRECTION_ROW_REVERSE;
        if (row) {
            if (!lq_flex_main_free(i)) LQ_NO("flex item sized by content");
            return true;
        }
        if (definite) return true;
        int align = b->s->align_self ? b->s->align_self - 1 : (int)pb->s->align_items;
        if (align != CSS_ALIGN_STRETCH || (b->s->margin_auto & (2 | 8))) LQ_NO("column item not stretched");
        return true;
    }
    if (g_lq_kind[p] & LQ_KIND_ROW) LQ_NO("table cell");
    return true;                                     /* a block in flow fills its container */
}

static bool g_lq_width_only;
/* Does box p place its child a where it was, whatever a's own size and
 * the content after a (and, `changes`, a's own content)? */
static bool lq_place_free(int p, int a, bool changes)
{
    const LayoutBox *A = lq_box(a), *P = lq_box(p);
    /* (a width alone asked, a's width checked free of its content (lq_width_free): where a goes does not matter, only
     * that p stays as wide inside -- no scrollbar that a taller content may bring -- and that a's height cannot move it
     * to a flex line of another width (column wrapping).  Row flex lines break by the items' main sizes, which
     * lq_width_free holds) */
    if (g_lq_width_only) {
        int oy = P->s->ovf_axv ? P->s->ovf_axv >> 4 : P->s->overflow;
        if (oy == 2 || oy == 3) LQ_NO("width: scroller may gain a scrollbar");
        if (P->s->display == CSS_DISPLAY_FLEX) {
            bool row = P->s->flex_direction == CSS_FLEX_DIRECTION_ROW || P->s->flex_direction == CSS_FLEX_DIRECTION_ROW_REVERSE;
            if (!row && P->s->flex_wrap != CSS_FLEX_WRAP_NOWRAP) LQ_NO("width: wrapping column flex container");
            return true;
        }
        if (lq_block_container(p) && P->s->display != CSS_DISPLAY_GRID) return true;
    }
    if (A->s->has_translate && (A->s->translate_xpct != 0.0 || A->s->translate_ypct != 0.0)) LQ_NO("percentage translate");
    if (A->s->position == CSS_POSITION_FIXED) {
        if ((A->s->positioned_sides & LAYOUT_SIDE_BOTTOM) && !(A->s->positioned_sides & LAYOUT_SIDE_TOP))
            LQ_NO("fixed at the bottom");
        return true;
    }
    /* Absolute: against an ancestor whose height may change (its x needs
     * the width, which lq_width_free covers). */
    if (A->s->position == CSS_POSITION_ABSOLUTE) {
        if (lq_reads_cb_height(A)) LQ_NO("absolute by its containing block's height");
        return true;
    }
    if (A->s->position != CSS_POSITION_STATIC && (A->s->inset_pct_bits & (1 | 4))) LQ_NO("relative percentage offset");
    if (P->s->display == CSS_DISPLAY_FLEX) {
        if (P->s->flex_direction != CSS_FLEX_DIRECTION_ROW && P->s->flex_direction != CSS_FLEX_DIRECTION_ROW_REVERSE)
            LQ_NO("column flex container");
        if (P->s->flex_wrap != CSS_FLEX_WRAP_NOWRAP) LQ_NO("wrapping flex container");
        int align = A->s->align_self ? A->s->align_self - 1 : (int)P->s->align_items;
        if ((align != CSS_ALIGN_STRETCH && align != CSS_ALIGN_FLEX_START) || (A->s->margin_auto & (1 | 4)))
            LQ_NO("flex item aligned by the line");
        /* Main sizes (and so positions) come from the items' bases: those
         * after a (and a's, when its content changes) must not come from
         * their content. */
        const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
        for (int s = changes ? a : nodes[a].next_sibling_idx; s >= 0; s = nodes[s].next_sibling_idx) {
            const LayoutBox *S = lq_box(s);
            if (S->s->display == CSS_DISPLAY_NONE || lq_oof(S)) continue;
            if ((g_lq_kind[s] & LQ_KIND_TEXT) && s != a) continue;   /* its text changes only with p's children */
            if (!lq_flex_main_free(s)) LQ_NO("flex sibling sized by content");
        }
        return true;
    }
    if (!lq_block_container(p)) LQ_NO("inline or table row container");
    if (!lq_block_level(A) && !A->s->float_side) LQ_NO("inline-level");
    return true;
}

/* Box a and every box above it up to `bound` (-1: the root), which hold the
 * change: as wide as before and where they were. */
static bool lq_chain_free(int a, int bound)
{
    for (; a >= 0; a = lq_parent(a)) {
        if (!lq_width_free(a)) return false;
        /* (out of flow: placed by a containing block and a static position the change inside cannot move) */
        if (lq_oof(lq_box(a)) && lq_oof_cut()) return true;
        int p = lq_parent(a);
        if (p >= 0 && !lq_place_free(p, a, true)) return false;
        if (a == bound) break;
    }
    return true;
}

/* Does box i start a block formatting context (layout_establishes_bfc):
 * floats inside it stay inside, and no margin collapses through its edges? */
static bool lq_bfc(int i)
{
    const LayoutBox *b = lq_box(i);
    int p = lq_parent(i);
    if (p < 0 || b->s->float_side || b->s->overflow != 0 || lq_oof(b)) return true;
    if (b->s->display == CSS_DISPLAY_INLINE_BLOCK || (b->s->inline_level && b->s->display != CSS_DISPLAY_INLINE)) return true;
    CssDisplay pd = lq_box(p)->s->display;
    return pd == CSS_DISPLAY_FLEX || pd == CSS_DISPLAY_GRID || (g_lq_kind[i] & LQ_KIND_CELL);
}

/* Is box i a size boundary: one whose box its content cannot change (as
 * wide and as high whatever is inside, and nothing inside reaching out)?
 * A change inside it then alters nothing outside it. */
static bool lq_size_boundary(int i)
{
    const LayoutBox *b = lq_box(i);
    if (b->s->display == CSS_DISPLAY_NONE || b->s->display == CSS_DISPLAY_INLINE) return false;
    return lq_bfc(i) && lq_height_free(i, -1) && lq_width_free(i);
}

/* Can a :has() rule restyle box i (its element) when something below it, or
 * after it among its siblings, changes? */
static bool lq_has_subject(int i)
{
    if (g_lq_kind[i] & LQ_KIND_TEXT) return false;
    return !g_lq_layout.has_flags || (g_lq_layout.has_flags[i] & LAYOUT_HAS_SUBJECT);
}
/* (lq_has_subject, and one the change lq_ck_build noted can flip) */
static bool lq_has_subject_ck(int i)
{
    if (!lq_has_subject(i)) return false;
    bool r = !g_lq_ck_on || lq_ck_flips(i);
    if (g_lq_log > 1 && g_lq_pos_ok && g_lq_ids && g_lq_ids[i] && dom_valid(g_lq_ids[i])) {
        const char *cl = dom_get_attr_str(g_lq_ids[i], "class");
        fprintf(stderr, "[LQ] :has subject <%s.%.60s>%s\n", dom_tag_name(g_lq_ids[i]), cl ? cl : "", r ? "" : " (not flipped by this change)");
    }
    return r;
}

/* Can a change at box i (below it, or with `self` to i itself) restyle,
 * through :has(), anything outside i's subtree: an ancestor (or i) that
 * may be a subject, an earlier sibling of one of them (sibling-relative
 * arguments), or a target of a rule whose :has() compound names nothing?
 * (A box whose own attributes changed since the layout has a region or
 * anchor of its own.) */
static bool lq_has_reach(int i, bool self)
{
    if (!css_layout_has_any(&g_lq_layout)) return false;
    if (!g_lq_layout.has_flags || g_lq_layout.has_target_first < g_lq_layout.tree.count) {
        if (g_lq_log > 1) fprintf(stderr, "[LQ] has reach: flags %d, target first %d of %d\n", g_lq_layout.has_flags != NULL, g_lq_layout.has_target_first, g_lq_layout.tree.count);
        return true;
    }
    bool sib = css_layout_has_sibling_relative(&g_lq_layout);
    /* (sibling arguments reading no sibling's subtree: only the siblings of what changed, i's
     * earlier ones, and for its children, they themselves) */
    bool deep = sib && css_layout_has_sibling_deep(&g_lq_layout);
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    for (int a = i; a >= 0; a = nodes[a].parent_idx) {
        if ((a != i || self) && lq_has_subject_ck(a)) return true;
        for (int s = sib && (deep || a == i) ? nodes[a].prev_sibling_idx : -1; s >= 0; s = nodes[s].prev_sibling_idx)
            if (lq_has_subject_ck(s)) return true;
    }
    if (sib && !deep && self)
        for (int c = nodes[i].first_child_idx; c >= 0; c = nodes[c].next_sibling_idx)
            if (lq_has_subject_ck(c)) return true;
    return false;
}

/* What a change at or below box `top` (an ancestor of the query box qi, or
 * a box after it) can restyle through :has() without touching qi: nothing
 * from `top` up, nothing before qi (the earlier siblings of those boxes, for
 * sibling-relative arguments, apart from those after sq: L's child holding
 * qi, when top is L), nor (":has(x) [dialog]") an element up to qi the
 * rule's rightmost compound names. */
static bool lq_has_free(int qi, int top, int sq, int sc)
{
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    if (g_lq_layout.has_target_first < g_lq_end[qi]) LQ_NO(":has() target before");
    for (int a = top; a >= 0; a = lq_parent(a))
        if (lq_has_subject(a)) LQ_NO(":has() subject above");
    if (!css_layout_has_sibling_relative(&g_lq_layout)) return true;
    for (int s = sc >= 0 ? nodes[sc].prev_sibling_idx : -1; s >= 0; s = nodes[s].prev_sibling_idx)
        if (g_lq_pos[s] <= g_lq_pos[sq] && lq_has_subject(s)) LQ_NO(":has() sibling subject");
    bool deep = css_layout_has_sibling_deep(&g_lq_layout);
    for (int a = top; a >= 0 && (deep || a == top); a = lq_parent(a))
        for (int s = nodes[a].prev_sibling_idx; s >= 0; s = nodes[s].prev_sibling_idx)
            if (lq_has_subject(s)) LQ_NO(":has() sibling subject above");
    return true;
}

static bool lq_anchor_style_kept(int i);
static bool g_lq_sheet_keyed;   /* (a keyed sheet change among the anchors, lq_note_keyed_sheet) */
/* (the elements a keyed sheet change's keys found, by store id: only they and what inherits from them may style
 * otherwise than the cached style set says; g_lq_keyed_all: not noted, any may) */
static uint32_t g_lq_keyed_ids[64];
static int g_lq_keyed_n;
static bool g_lq_keyed_all;
static int g_lq_keyed_env = -1;
static bool lq_keyed_reaches(int box);

/* Query box qi wholly before anchor i, inside `bound`. */
static bool lq_before_independent(int qi, int i, int bound)
{
    int ci = g_lq_anchor[i];
    bool has = g_lq_anchor_has[i];
    int L = lq_parent(qi);
    while (L >= 0 && !lq_anchor_is_ancestor_or_self(L, ci)) L = lq_parent(L);
    if (L < 0) LQ_NO("no common ancestor");
    int sq = qi, sc = ci;                                   /* L's children holding each */
    while (lq_parent(sq) != L) sq = lq_parent(sq);
    while (lq_parent(sc) != L) sc = lq_parent(sc);
    if (has && !lq_has_free(qi, L, sq, sc)) return false;
    /* L and above: as wide as before and where they were. */
    if (!lq_chain_free(L, bound)) return false;
    /* L places sq as before.  An anchor that is a flex item may change its
     * own basis when restyled (and restyle the items after it). */
    const LayoutBox *Lb = lq_box(L);
    if (Lb->s->display == CSS_DISPLAY_FLEX && sc == ci && (g_lq_anchor_sib[i] || !lq_anchor_style_kept(i)))
        LQ_NO("restyled flex item");
    if (!lq_place_free(L, sq, false)) return false;
    const LayoutBox *Sq = lq_box(sq);
    bool sq_grows = false;                                  /* stretched to a line that may grow */
    if (Lb->s->display == CSS_DISPLAY_FLEX && !lq_oof(Sq) && !lq_height_fixed(Sq)) {
        int align = Sq->s->align_self ? Sq->s->align_self - 1 : (int)Lb->s->align_items;
        sq_grows = align == CSS_ALIGN_STRETCH;
    }
    if (sq_grows && (qi == sq || !lq_block_container(sq))) LQ_NO("stretched by the line");
    /* Below L: nothing on the way down reads a height that may change. */
    for (int b = qi; b != sq; b = lq_parent(b)) {
        const LayoutBox *B = lq_box(b);
        if (B->s->position == CSS_POSITION_FIXED) continue;
        int ref = lq_oof(B) ? lq_containing_block(b) : lq_parent(b);
        if (ref < 0) continue;                              /* the viewport */
        bool grows = (g_lq_pos[ref] <= g_lq_pos[L] || (ref == sq && sq_grows)) && !lq_height_fixed(lq_box(ref)) &&
                     (bound < 0 || lq_anchor_is_ancestor_or_self(bound, ref));
        if (grows && lq_reads_cb_height(B)) LQ_NO("reads a height that grows");
    }
    /* A scroll extent reads the boxes below too. */
    if (g_lq_ask == LQ_ASK_EXTENT) {
        for (int k = g_lq_pos[qi]; k < g_lq_end[qi]; k++) {
            const LayoutBox *B = lq_box(g_lq_layout.tree.preorder[k]);
            if (lq_oof(B) && lq_reads_cb_height(B)) LQ_NO("extent reads a height that grows");
        }
    }
    return true;
}

/* Query box qi holding the anchor ci (strictly), inside `bound`: its size
 * comes from no content, it and its ancestors are placed as before, and
 * :has() restyles nothing from qi up or before it. */
/* (a width alone asked (offsetWidth, or clientWidth of a box that cannot gain a scrollbar): its height may come from
 * its content and change, its width not -- YouTube's description fitter reads widths while it tries texts inside.
 * CYBER_LQ_WIDTH_ONLY=0: as any size) */
static bool lq_contains_independent(int qi, int ci, int bound, bool has)
{
    (void)ci;
    if (g_lq_ask == LQ_ASK_EXTENT) LQ_NO("extent holds the change");
    if (has && !lq_has_free(qi, qi, qi, -1)) return false;
    if (!g_lq_width_only && !lq_height_free(qi, bound)) LQ_NO("height from content");
    return lq_chain_free(qi, bound);
}

/* Does anchor i's own style hold: noted with its changes, or, restyled on
 * demand, its element computes the style it had in the cached layout (its
 * changes then restyle only what is below or after it)?  The answer stands
 * until another change to it merges in (lq_anchor_add).  CYBER_LQ_ONDEMAND=0:
 * not restyled. */
static bool lq_anchor_style_kept(int i)
{
    /* (a keyed sheet change pending: the cached style set lacks its rules, so no restyle on demand, and an anchor's
     * style held only as noted with its change) */
    /* (CYBER_LQ_KEYED_FINE=0: every anchor's, as before; else only an anchor a found element is or holds) */
    if (g_lq_keyed_env < 0) { const char *e_ = cyber_getenv("CYBER_LQ_KEYED_FINE"); g_lq_keyed_env = !(e_ && e_[0] == '0'); }
    if (g_lq_sheet_keyed && (!g_lq_keyed_env || lq_keyed_reaches(g_lq_anchor[i]))) return g_lq_anchor_kept[i];
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_ONDEMAND"); env = !(e && e[0] == '0'); }
    if (g_lq_anchor_kept[i]) return true;
    /* (only its colors differ: a geometry asked for holds as if its style did -- YouTube's player flips classes
     * that change its background's alpha, then reads its size.  CYBER_LQ_COLORS_KEPT=0: laid out) */
    static int colors_env = -1;
    if (colors_env < 0) { const char *e = cyber_getenv("CYBER_LQ_COLORS_KEPT"); colors_env = !(e && e[0] == '0'); }
    if (g_lq_anchor_colors[i] && colors_env && g_lq_ask != LQ_ASK_STYLE) return true;
    if (g_lq_anchor_tried[i] || !env) return false;
    g_lq_anchor_tried[i] = true;
    int ci = g_lq_anchor[i];
    int dom = html_mirror_index_of(g_lq_doc, g_lq_ids[ci]);
    if (dom < 0) return false;
    if (!css_layout_style_unchanged(&g_lq_layout, ci, dom)) {
        g_lq_anchor_colors[i] = css_layout_style_unchanged_but_colors();
        g_lq_anchor_props[i] = css_layout_style_unchanged_but_props();
        return g_lq_anchor_colors[i] && colors_env && g_lq_ask != LQ_ASK_STYLE;
    }
    g_lq_anchor_kept[i] = true;
    g_lq_ondemand_kept++;   /* (answers given before stay right, only cautious) */
    return true;
}

/* (query box qi inside a fixed box F pinned by its insets (no static position), the change at anchor i outside F
 * and unable to restyle it: F is placed against the viewport and sized by itself, so nothing in it moves --
 * YouTube's permission bottom bar and other fixed bars were laid out again for changes earlier in the page.
 * With sibling selectors in use, F must not be under the anchor's parent (later siblings restyle); :has() no.
 * CYBER_LQ_FIXED_IND=0: off) */
static bool lq_fixed_holds(int qi, int i)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_FIXED_IND"); env = !(e && e[0] == '0'); }
    if (!env) return false;
    int ci = g_lq_anchor[i], F = -1;
    for (int a = qi; a >= 0; a = lq_parent(a))
        if (lq_box(a)->s && lq_box(a)->s->position == CSS_POSITION_FIXED) { F = a; break; }
    if (F < 0) return false;
    const LayoutStyle *s = lq_box(F)->s;
    unsigned ps = s->positioned_sides;
    if (!(ps & (LAYOUT_SIDE_LEFT | LAYOUT_SIDE_RIGHT)) || !(ps & (LAYOUT_SIDE_TOP | LAYOUT_SIDE_BOTTOM))) return false;
    if (s->position_anchor || s->position_area || s->self_anchor) return false;
    for (int k = 0; k < 14; k++) if (s->anchor_expr[k]) return false;
    /* (the change inside F, or F inside what the change restyles) */
    if (lq_anchor_is_ancestor_or_self(F, ci) || lq_anchor_is_ancestor_or_self(ci, F)) return false;
    int cp = lq_parent(ci);
    if (cp >= 0 && css_layout_has_sibling_relative(&g_lq_layout) && lq_anchor_is_ancestor_or_self(cp, F)) LQ_NO("fixed: under the change's parent");
    /* (:has(): the change restyles a subject that is an ancestor of it or (an argument with ~ or +) an earlier sibling
     * of one, and the rule then names the subject's subtree and, with sibling combinators, its later siblings'.  With L
     * the lowest box holding both and sc L's child holding the change, F is out of reach when no box that can be such
     * a subject sits at sc or before it among L's children, nor at L or above, nor (sibling rules) before those) */
    if (g_lq_anchor_has[i]) {
        const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
        bool sibr = css_layout_has_sibling_relative(&g_lq_layout);
        int L = lq_parent(F);
        while (L >= 0 && !lq_anchor_is_ancestor_or_self(L, ci)) L = lq_parent(L);
        if (L < 0) LQ_NO("fixed: no common ancestor");
        if (sibr) {
            int sc = ci;
            while (sc >= 0 && lq_parent(sc) != L) sc = lq_parent(sc);
            if (sc < 0) LQ_NO("fixed: no common ancestor");
            for (int s = sc; s >= 0; s = nodes[s].prev_sibling_idx)
                if (lq_has_subject(s)) LQ_NO("fixed: :has() subject beside the change");
        }
        for (int a = L; a >= 0; a = lq_parent(a)) {
            if (lq_has_subject(a)) LQ_NO("fixed: :has() subject above");
            if (sibr)
                for (int s = nodes[a].prev_sibling_idx; s >= 0; s = nodes[s].prev_sibling_idx)
                    if (lq_has_subject(s)) LQ_NO("fixed: :has() sibling subject above");
        }
    }
    return true;
}

/* Can query box qi keep its geometry through the change at anchor i? */
static bool lq_anchor_style_kept(int i);
/* (a width asked of box qi inside anchor ci, whose children changed: qi's width comes down from ci through boxes that
 * each fill their container (or, out of flow, their containing block) whatever their siblings, none of them restyled
 * (on demand: :nth-child and sibling rules), and ci keeps its own width (lq_chain_free from it, no scrollbar of its
 * own to gain) -- YouTube's player reads its width after each insertion elsewhere in the page.
 * CYBER_LQ_INSIDE_WIDTH=0: laid out) */
static bool lq_inside_width_holds(int qi, int i)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_INSIDE_WIDTH"); env = !(e && e[0] == '0'); }
    int ci = g_lq_anchor[i];
    if (!env || !g_lq_width_only || qi == ci || g_lq_anchor_has[i] || g_lq_anchor_sibx[i] || !g_lq_ids) return false;
    if (!lq_anchor_is_ancestor_or_self(ci, qi)) return false;
    /* (every box from qi up to ci computes the style it had) */
    for (int a = qi; a >= 0; a = lq_parent(a)) {
        if (!(g_lq_kind[a] & LQ_KIND_TEXT)) {
            if (a == ci) { if (!g_lq_anchor_kept[i] && !lq_anchor_style_kept(i)) LQ_NO("inside width: anchor restyled"); break; }
            if (g_lq_sheet_keyed && lq_keyed_reaches(a)) LQ_NO("inside width: under a keyed sheet's element");
            int dom = html_mirror_index_of(g_lq_doc, g_lq_ids[a]);
            if (dom < 0 || !css_layout_style_unchanged(&g_lq_layout, a, dom)) LQ_NO("inside width: restyled on the way");
        }
        if (a == ci) break;
    }
    int a = qi;
    for (int k = 0; k < 512; k++) {
        if (!lq_width_free(a)) return false;
        const LayoutBox *b = lq_box(a);
        int up = lq_oof(b) ? lq_containing_block(a) : lq_parent(a);
        if (up < 0 || !lq_anchor_is_ancestor_or_self(ci, up) || up == ci) {
            /* (sized by ci or something above it) */
            if (!lq_oof(b)) {
                const LayoutBox *P = lq_box(ci);
                if (!lq_block_container(ci) || P->s->display == CSS_DISPLAY_GRID) LQ_NO("inside width: not a block container");
                if (b->s->overflow != 0 && !b->s->float_side) LQ_NO("inside width: beside floats");
            }
            if (up == ci || (up >= 0 && lq_anchor_is_ancestor_or_self(up, ci)) || up < 0) {
                const LayoutStyle *cs = lq_box(ci)->s;
                int oy = cs->ovf_axv ? cs->ovf_axv >> 4 : cs->overflow;
                if (oy == 2 || oy == 3) LQ_NO("inside width: anchor may gain a scrollbar");
                return lq_chain_free(ci, -1);
            }
            return true;
        }
        a = up;
    }
    return false;
}

static bool lq_anchor_independent(int qi, int i)
{
    int ci = g_lq_anchor[i], bound = g_lq_anchor_bound[i];
    g_lq_no = NULL;
    if (lq_fixed_holds(qi, i)) return true;
    if (g_lq_log > 1 && g_lq_no && !strncmp(g_lq_no, "fixed:", 6)) fprintf(stderr, "[LQ] %s\n", g_lq_no);
    if (bound >= 0 && !lq_anchor_is_ancestor_or_self(bound, qi)) {
        /* Outside its region; an extent covers the boxes below, the region too. */
        if (g_lq_ask == LQ_ASK_EXTENT && lq_anchor_is_ancestor_or_self(qi, bound)) LQ_NO("extent holds the region");
        return true;
    }
    /* (its own style alone: before the change or above it only :has() restyles (:nth-last-child(of) moved the anchor to
     * the parent); after it and not inside it, a + or ~ rule on what changed; at it, its style kept or not) */
    if (g_lq_text_only && !g_lq_anchor_has[i]) {
        if (qi == ci) { if (lq_anchor_style_kept(i)) return true; }
        else if (!lq_anchor_is_ancestor_or_self(ci, qi)) {
            if (g_lq_end[qi] <= g_lq_pos[ci] || lq_anchor_is_ancestor_or_self(qi, ci)) return true;
            if (!g_lq_anchor_sibx[i]) return true;
            LQ_NO("text: a + or ~ rule on the change");
        }
    }
    if (g_lq_end[qi] <= g_lq_pos[ci]) return lq_before_independent(qi, i, bound);
    if (qi != ci && lq_anchor_is_ancestor_or_self(qi, ci)) return lq_contains_independent(qi, ci, bound, g_lq_anchor_has[i]);
    /* (a width asked of the anchor itself whose own style holds but for the custom properties it hands down: those
     * restyle only boxes inside it, which a width free of its content (lq_chain_free) does not read -- YouTube's player
     * flips classes that set variables for its controls, then reads its width.  CYBER_LQ_PROPS_KEPT=0: laid out) */
    static int props_env_ = -1;
    if (props_env_ < 0) { const char *e_ = cyber_getenv("CYBER_LQ_PROPS_KEPT"); props_env_ = !(e_ && e_[0] == '0'); }
    if (qi == ci && (lq_anchor_style_kept(i) || (props_env_ && g_lq_width_only && g_lq_anchor_props[i]))) {
        /* Its own style holds: as for a change inside it, but an attribute
         * may restyle its later siblings, which a flex container sizes it by. */
        int p = lq_parent(qi);
        if (g_lq_anchor_sib[i] && p >= 0 && lq_box(p)->s->display == CSS_DISPLAY_FLEX) LQ_NO("restyled flex siblings");
        g_lq_confined = !g_lq_anchor_sib[i];
        bool r_ = lq_contains_independent(qi, ci, bound, g_lq_anchor_has[i]);
        g_lq_confined = true;
        return r_;
    }
    if (qi != ci && lq_inside_width_holds(qi, i)) return true;
    LQ_NO("after or at the change");
}

static bool lq_who_affected_at(int qi);

/* The box holding element `id`, which is not in the cached layout, when
 * that box is hidden (it or an ancestor display:none), else -1. */
static int lq_hidden_holder(NodeId id)
{
    bool inside;
    int h = id ? lq_box_or_holder(id, &inside) : -1;
    if (h < 0 || !inside) return -1;
    for (int a = h; a >= 0; a = g_lq_layout.tree.nodes[a].parent_idx)
        if (g_lq_layout.boxes[a].s->display == CSS_DISPLAY_NONE) return h;
    return -1;
}

static void lq_anchors_note(JSContextHandle ctx);
static void lq_anchors_apply(JSContextHandle ctx);

/* Does the query being answered read a box a change may have altered? */
static bool g_lq_run_anyway;

/* (reading a scroll position: an adjustment may be due, so a change anywhere counts) */
static bool g_lq_scroll_read;

/* (whether a size container holds a change (an anchor's or a changed region's box, or is one): its size
 * may change, and what its container queries and units select below it.  A container elsewhere keeps its
 * size, as the change's own effects on geometry are what the anchors' independence works out.  YouTube's
 * sheets query containers, and the player reading its size, the changes under it, made 80 layouts while
 * the watch page loaded) */
static bool lq_container_holds_change(void)
{
    for (int k = 0; k < g_lq_nanchor + g_lq_ndirty; k++) {
        int x = k < g_lq_nanchor ? g_lq_anchor[k] : g_lq_dirty[k - g_lq_nanchor];
        for (int a = x; a >= 0; a = lq_parent(a))
            if (g_lq_layout.boxes[a].s && g_lq_layout.boxes[a].s->container_type) {
                if (g_lq_log > 1) { NodeId cn = g_lq_ids ? g_lq_ids[a] : 0; const char *cc = cn && dom_valid(cn) && dom_kind(cn) == DOM_K_ELEMENT ? dom_get_attr_str(cn, "class") : NULL; fprintf(stderr, "[LQ] change inside container <%s.%.40s>\n", cn && dom_valid(cn) ? dom_tag_name(cn) : "?", cc ? cc : ""); }
                return true;
            }
    }
    return false;
}

static bool lq_who_affected(void)
{
    /* (a frame's document marked changed: laid out whatever moved, but not when its snapshot shows nothing changed at
     *  all, no region, no anchor: Gemini's account widget frame was marked so on every turn, 4,400 layouts of nothing,
     *  0.9 s of its load) */
    if (g_lq_run_anyway && (g_lq_ndirty || g_lq_nanchor)) return true;
    if (!g_lq_ndirty && !g_lq_nanchor) return false;
    /* (a container's size may be what styles below it read) */
    {
        extern bool g_css_saw_container;
        if (g_css_saw_container && lq_container_holds_change()) return true;
    }
    /* (document.body.offsetWidth and the like are how a script flushes style: it
     * is what a later change transitions from.  Worth the layout where a change
     * might, on a page of modest size) */
    extern bool g_css_saw_transition;
    if (g_lq_ask != LQ_ASK_STYLE && g_css_saw_transition && g_lq_layout.tree.count < 4000 && g_lq_who &&
        (!strcasecmp(dom_tag_name(g_lq_who), "body") || !strcasecmp(dom_tag_name(g_lq_who), "html"))) return true;
    if (g_lq_scroll_read) return true;
    int qi = g_lq_who ? lq_box_index(g_lq_who) : -1;
    LqAsk ask = g_lq_ask;
    /* (the sizes of whatever is observed, no element asked: regions that only moved keep every size, inside them and
     * out -- YouTube's navigation bar, a transform each frame, laid the page out for each resize-observer pass and
     * frame check.  CYBER_LQ_SIZE_MOVES=0: any region) */
    if (!g_lq_who && ask == LQ_ASK_SIZE && !g_lq_nanchor) {
        static int env_ = -1;
        if (env_ < 0) { const char *e_ = cyber_getenv("CYBER_LQ_SIZE_MOVES"); env_ = !(e_ && e_[0] == '0'); }
        bool moves_ = env_;
        for (int i = 0; i < g_lq_ndirty && moves_; i++) moves_ = g_lq_dirty_move[i];
        if (moves_) return false;
    }
    /* (an element in no document: no box whatever changed, its answers zeros -- YouTube's images, asked about
     * before they are put in.  CYBER_LQ_DETACHED=0: laid out) */
    if (qi < 0 && g_lq_who && dom_valid(g_lq_who) && !dom_is_connected(g_lq_who)) {
        static int env_ = -1;
        if (env_ < 0) { const char *e_ = cyber_getenv("CYBER_LQ_DETACHED"); env_ = !(e_ && e_[0] == '0'); }
        if (env_) return false;
    }
    if (g_lq_log > 1 && qi < 0 && g_lq_who) fprintf(stderr, "[LQ] no box for <%s>: connected %d, hidden holder %d\n", dom_tag_name(g_lq_who), (int)dom_is_connected(g_lq_who), lq_hidden_holder(g_lq_who));
    if (qi < 0) {
        /* Left out of the layout inside a display:none subtree (or put in one
         * since): unrendered while the box holding it stays hidden, so it is
         * asked about as that box's style. */
        qi = lq_hidden_holder(g_lq_who);
        /* (or put in since, under a box: a text-style ask goes to that box's, the element's own declarations then
         * matched on the mirror, layout_query_text_names -- YouTube's description fitter puts a new span in at each
         * step and reads innerText, each read laid the page out) */
        if (qi < 0 && g_lq_text_boxless && g_lq_text_only && g_lq_who && dom_is_connected(g_lq_who)) {
            bool in_ = false;
            int h_ = lq_box_or_holder(g_lq_who, &in_);
            if (h_ >= 0 && in_ && !(g_lq_layout.boxes[h_].flags & LAYOUT_STYLE_SKIPPED)) qi = h_;
        }
        if (qi < 0) return true;
        g_lq_ask = LQ_ASK_STYLE;
    }
    bool affected = lq_who_affected_at(qi);
    g_lq_ask = ask;
    return affected;
}

/* (a region that only moved, whose boxes a box below qi clips on both axes: what it moves stays inside that box, and
 * the box keeps its size, so qi's scroll extent holds -- YouTube's progress bars move ~20 times a switch, inside the
 * player's clipped chrome, and each read of the page's scroll size after one laid the page out again.
 * CYBER_LQ_EXTENT_CLIP=0: counted as before) */
static bool is_tag(NodeId id, const char *tag);
static bool is_root_element(NodeId id);
static bool lq_extent_clipped(int qi, int r)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_EXTENT_CLIP"); env = !(e && e[0] == '0'); }
    if (!env || !g_lq_ids) return false;
    for (int b = r, k = 0; k < 256; k++) {
        int n = lq_oof(lq_box(b)) ? lq_containing_block(b) : lq_parent(b);
        if (n < 0 || n == qi || !lq_is_ancestor_or_self(qi, n)) return false;
        const LayoutStyle *s = lq_box(n)->s;
        NodeId id = g_lq_ids[n];
        bool both = s->ovf_axv ? ((s->ovf_axv & 15) != 0 && (s->ovf_axv >> 4) != 0) : s->overflow != 0;
        if (both && !(s->overflow_clip && s->overflow_clip_margin > 0.0f) && id && dom_valid(id) &&
            !is_root_element(id) && !is_tag(id, "body")) return true;
        b = n;
    }
    return false;
}

/* (a size asked of out-of-flow box qi that is itself the root of a changed region, no region above it: what
 * changed is strictly inside it, its style holds (lq_change_reach roots a region at the box only for changes
 * below it, :has() aside), and its width and height come from its containing block, which the change cannot
 * reach -- YouTube's player (absolute, 100% of its container) reads its own clientWidth/Height after each
 * change among its controls, a whole-page layout each time.  A box that may gain or lose a scrollbar is
 * left out.  CYBER_LQ_SELF_REGION=0: laid out) */
static bool lq_self_region_size_holds(int qi)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_SELF_REGION"); env = !(e && e[0] == '0'); }
#define SRH_NO_(r) do { if (g_lq_log > 1) fprintf(stderr, "[LQ] self region size for <%s>: no, %s (ask %d)\n", g_lq_who ? dom_tag_name(g_lq_who) : "?", r, (int)g_lq_ask); return false; } while (0)
    if (!env) return false;
    if (g_lq_ask != LQ_ASK_SIZE) SRH_NO_("not a size ask");
    if (!lq_marks() || g_lq_mark[qi] != 2) SRH_NO_("not marked 2");
    bool root = false;
    for (int i = 0; i < g_lq_ndirty; i++) if (g_lq_dirty[i] == qi && !g_lq_dirty_move[i]) root = true;
    if (!root) SRH_NO_("not a region root");
    int lp = lq_parent(qi);
    if (lp >= 0 && g_lq_mark[lp] == 2) SRH_NO_("parent marked");
    for (NodeId a = dom_parent(g_lq_who); a && dom_kind(a) == DOM_K_ELEMENT; a = dom_parent(a)) {
        int ai = lq_box_index(a);
        if (ai >= 0 && g_lq_mark[ai] == 2) SRH_NO_("ancestor marked");
    }
    const LayoutBox *b = lq_box(qi);
    if (!lq_oof(b) || b->s->display == CSS_DISPLAY_NONE || b->s->display == CSS_DISPLAY_INLINE) SRH_NO_("not out of flow");
    for (int ax = 0; ax < 2; ax++) {
        int v = b->s->ovf_axv ? (ax ? b->s->ovf_axv >> 4 : b->s->ovf_axv & 15) : b->s->overflow;
        if (v == 2 || v == 3) SRH_NO_("scrollable");   /* (auto or scroll: a scrollbar may come or go) */
    }
    if (b->s->width_keyword || !lq_width_free(qi) || !lq_height_free(qi, -1)) SRH_NO_("size not free");
#undef SRH_NO_
    return true;
}

static bool lq_who_affected_at(int qi)
{
    if (g_lq_ndirty) {
        int m = lq_in_region(g_lq_who, qi);
        if (m == 2 && lq_self_region_size_holds(qi)) m = 0;
        /* Where boxes only moved, sizes, extents and styles hold. */
        if (m == 2 || (m == 1 && g_lq_ask == LQ_ASK_POS)) return true;
        /* (but the box whose offsets or transform moved them: its own style changed) */
        if (m == 1 && g_lq_ask == LQ_ASK_STYLE)
            for (int i = 0; i < g_lq_ndirty; i++) if (g_lq_dirty[i] == qi) return true;
        /* An extent covers the boxes below: a region under it moves them. */
        for (int i = 0; g_lq_ask == LQ_ASK_EXTENT && i < g_lq_ndirty; i++)
            if (g_lq_dirty[i] != qi && lq_is_ancestor_or_self(qi, g_lq_dirty[i]) &&
                !(g_lq_dirty_move[i] && lq_extent_clipped(qi, g_lq_dirty[i]))) return true;
    }
    if (g_lq_nanchor) {
        /* The same query against the same anchors: the same answer. */
        unsigned bit = 1u << (2 * (unsigned)g_lq_ask);
        if (g_lq_ind_ver[qi] != g_lq_anchor_ver) { g_lq_ind_ver[qi] = g_lq_anchor_ver; g_lq_ind[qi] = 0; }
        /* (its own style alone: worked out each time, not cached as a style's) */
        if (g_lq_text_only) {
            bool ind_ = true;
            for (int i = 0; i < g_lq_nanchor && ind_; i++) ind_ = lq_anchor_independent(qi, i);
            if (!ind_) {
                if (g_lq_log > 1) fprintf(stderr, "[LQ] text style not independent for <%s>: %s\n", dom_tag_name(g_lq_who), g_lq_no ? g_lq_no : "?");
                return true;
            }
            g_lq_anchor_answers++;
            return false;
        }
        /* (a width alone: worked out each time, its answer not the size's) */
        if (g_lq_width_only) {
            bool ind_ = true;
            int fi_ = -1;
            for (int i = 0; i < g_lq_nanchor && ind_; i++) { ind_ = lq_anchor_independent(qi, i); fi_ = i; }
            if (!ind_) {
                if (g_lq_log > 1) {
                    NodeId an = g_lq_ids[g_lq_anchor[fi_]];
                    bool el = an && dom_valid(an) && dom_kind(an) == DOM_K_ELEMENT;
                    const char *ac = el ? dom_get_attr_str(an, "class") : NULL;
                    const char *qc = dom_get_attr_str(g_lq_who, "class");
                    fprintf(stderr, "[LQ] width not independent of anchor <%s.%.40s> for <%s.%.40s>: %s\n", el ? dom_tag_name(an) : "#text",
                            ac ? ac : "", dom_tag_name(g_lq_who), qc ? qc : "", g_lq_no ? g_lq_no : "?");
                }
                return true;
            }
            g_lq_anchor_answers++;
            return false;
        }
        if (!(g_lq_ind[qi] & bit)) {
            bool ind = true;
            for (int i = 0; i < g_lq_nanchor && ind; i++) {
                ind = lq_anchor_independent(qi, i);
                if (!ind && g_lq_log > 1) {
                    NodeId an = g_lq_ids[g_lq_anchor[i]];
                    bool el = an && dom_valid(an) && dom_kind(an) == DOM_K_ELEMENT;
                    const char *ac = el ? dom_get_attr_str(an, "class") : NULL;
                    int bd = g_lq_anchor_bound[i];
                    NodeId bn = bd >= 0 ? g_lq_ids[bd] : 0;
                    bool bel = bn && dom_valid(bn) && dom_kind(bn) == DOM_K_ELEMENT;
                    const char *bc = bel ? dom_get_attr_str(bn, "class") : NULL;
                    const char *qc = dom_get_attr_str(g_lq_who, "class");
                    fprintf(stderr, "[LQ] not independent of anchor <%s.%.40s> (region <%s.%.30s>) for <%s.%.40s> (ask %d): %s\n",
                            el ? dom_tag_name(an) : "#text", ac ? ac : "", bel ? dom_tag_name(bn) : "-", bc ? bc : "",
                            dom_tag_name(g_lq_who), qc ? qc : "", (int)g_lq_ask, g_lq_no ? g_lq_no : "?");
                }
            }
            g_lq_ind[qi] |= (unsigned char)(bit | (ind ? bit << 1 : 0));
        }
        if (!(g_lq_ind[qi] & (bit << 1))) return true;
        g_lq_anchor_answers++;
    }
    return false;
}

extern uint64_t g_anim_frame;
static uint64_t g_lq_anim_frame, g_lq_anim_rows, g_lq_anim_rows_layout, g_lq_anim_rows_place;
static uint64_t g_lq_img_gen;

/* (a frame of running transitions or animations since the last layout, one
 * that can change what is asked: a frame of animations that only paint, on
 * other boxes than the asked one and its ancestors, leaves its answer;
 * CYBER_LQ_ANIM_ALL=1 lays out again for any frame) */
/* (a hit test's layout: an element whose boxes none can be hit (pointer-events: none, visibility: hidden, or none at all), its
 * transform moving changes nothing found.  YouTube's buffering spinner turned at each frame, and each move's hit test laid
 * the page out again.  CYBER_LQ_HIT_SKIP=0: any moving transform counts) */
static bool g_lq_hitting;
static bool lq_unhittable(NodeId el)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_HIT_SKIP"); env = !(e && e[0] == '0'); }
    if (!env || !g_lq_valid) return false;
    int idx = lq_box_index(el);
    if (idx < 0) {
        if (lq_hidden_holder(el) >= 0) return true;   /* (inside a display:none subtree) */
        /* (no box, nor any below it, in a connected element: not rendered (a display:none ancestor left out of the
         * tree; display:contents elements get boxes too) */
        if (!dom_valid(el) || !dom_is_connected(el)) return false;
        int seen_ = 0;
        for (NodeId n = dom_first_child(el); n; ) {
            if (++seen_ > 512) return false;
            if (dom_kind(n) == DOM_K_ELEMENT && lq_box_index(n) >= 0) return false;
            NodeId c = dom_kind(n) == DOM_K_ELEMENT ? dom_first_child(n) : 0;
            if (c) { n = c; continue; }
            while (n && n != el && !dom_next_sibling(n)) n = dom_parent(n);
            n = n && n != el ? dom_next_sibling(n) : 0;
        }
        return true;
    }
    /* (a box kept under a display:none one: unstyled there, its own style says nothing -- YouTube's cards teaser
     * box turns under its hidden teaser, and each hover hit test while it did laid the page out again) */
    for (int a = g_lq_layout.tree.nodes[idx].parent_idx; a >= 0; a = g_lq_layout.tree.nodes[a].parent_idx)
        if (g_lq_layout.boxes[a].s && g_lq_layout.boxes[a].s->display == CSS_DISPLAY_NONE) return true;
    int stack[128], sn = 0, seen = 0;
    stack[sn++] = idx;
    while (sn > 0) {
        int c = stack[--sn];
        if (++seen > 128) return false;
        const LayoutStyle *s = g_lq_layout.boxes[c].s;
        if (!s) return false;
        if (!s->pe_none && s->visibility == CSS_VISIBILITY_VISIBLE) return false;
        for (int ch = g_lq_layout.tree.nodes[c].first_child_idx; ch >= 0; ch = g_lq_layout.tree.nodes[ch].next_sibling_idx) {
            if (sn >= 128) return false;
            stack[sn++] = ch;
        }
    }
    return true;
}
static bool g_lq_anim_strict;   /* (not for one element: whether anything moved, __cyberLayoutClean) */
static bool lq_anim_moved(void)
{
    if (g_anim_frame == g_lq_anim_frame) return false;
    /* (one started or ended since: its value came or went, whatever it moves;
     * one of a property that only paints: no size, and no box but its own) */
    if (anim_rows_layout_gen() != g_lq_anim_rows_layout) { if (g_lq_log > 1) { extern void anim_debug_layout_rows(void); fprintf(stderr, "[LQ] anim: layout rows came or went\n"); anim_debug_layout_rows(); } return true; }
    /* (one that only colors: only a style asked for can see it come or go) */
    if (anim_rows_gen() != g_lq_anim_rows && g_lq_ask == LQ_ASK_STYLE) {
        /* (only a row of its own element or an ancestor's: another's coming or going leaves its style -- a read of
         * the player's display laid the page out because a progress bar's transition ended) */
        extern bool anim_rows_style_moved_since(uint64_t since, uint32_t who);
        if (g_lq_anim_strict || anim_rows_style_moved_since(g_lq_anim_rows, g_lq_who)) return true;
    }
    /* (a transform came or went: it moves its element and what is inside it -- YouTube's navigation progress
     * bar transitions ~13 times a switch, and every getBoundingClientRect after one laid the page out anew) */
    if (anim_rows_place_gen() != g_lq_anim_rows_place && g_lq_ask != LQ_ASK_SIZE &&
        anim_place_moved_since(g_lq_anim_rows_place, g_lq_who, (int)g_lq_ask)) { if (g_lq_log > 1) fprintf(stderr, "[LQ] anim: placed moved\n"); return true; }
    if (!anim_any()) return false;
    static int all_env = -1;
    if (all_env < 0) { const char *e = cyber_getenv("CYBER_LQ_ANIM_ALL"); all_env = e && e[0] == '1'; }
    _Static_assert((int)LQ_ASK_STYLE == (int)ANIM_ASK_STYLE && (int)LQ_ASK_EXTENT == (int)ANIM_ASK_EXTENT, "ask kinds");
    return all_env || anim_live_affects_ex(g_lq_who, (int)g_lq_ask, g_lq_hitting ? lq_unhittable : NULL);
}

static bool lq_note_one(const HtmlMirrorChange *c, char *why, size_t cap, bool anchors);
/* (a keyed sheet change: as many style changes, one for each element of the document with one of its keys -- an
 * inline style of what may set any property, which no selector sees.  YouTube's player takes its icon <style> out
 * and puts it back at every video, and reads its own size in between; its rules size two end-screen icons inside
 * it.  false: too many, or one that reaches anywhere) */
static bool lq_note_keyed_sheet(HtmlDocument *doc, const HtmlMirrorChange *c, char *why, size_t cap, bool anchors)
{
    if (!c->keys || !anchors) return false;
    if (!g_lq_sheet_keyed) { g_lq_keyed_n = 0; g_lq_keyed_all = false; }
    g_lq_sheet_keyed = true;
    static const char *const style_name = "style";
    static HtmlAttribute was = { "style", "", NULL }, now = { "style", "--cyber-keyed-sheet: 1", NULL };
    was.name = now.name = style_name;
    int found = 0;
    size_t n = po_array_count(&doc->array);
    for (size_t i = 0; i < n; i++) {
        if (!po_array_is_active(&doc->array, (int)i)) continue;
        const HtmlNode *hn = (const HtmlNode *)po_array_payload(&doc->array, (int)i);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id) continue;
        bool hit = false;
        for (const HtmlAttribute *a = hn->attributes; a && !hit; a = a->next) {
            if (!a->value || !a->value[0]) continue;
            bool cls = !strcmp(a->name, "class");
            if (!cls && strcmp(a->name, "id")) continue;
            for (const char *k = c->keys; *k && !hit;) {
                const char *ke = strchr(k, ' ');
                size_t kl = ke ? (size_t)(ke - k) : strlen(k);
                if (kl > 1 && (k[0] == '.') == cls) {
                    if (!cls) hit = strlen(a->value) == kl - 1 && !memcmp(a->value, k + 1, kl - 1);
                    else
                        for (const char *p = a->value; *p && !hit;) {
                            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f') p++;
                            const char *q = p;
                            while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r' && *q != '\f') q++;
                            hit = (size_t)(q - p) == kl - 1 && !memcmp(p, k + 1, kl - 1);
                            p = q;
                        }
                }
                k = ke ? ke + 1 : k + kl;
            }
        }
        if (!hit) continue;
        if (++found > 64) { g_lq_keyed_all = true; snprintf(why, cap, "keyed stylesheet: too many elements"); return false; }
        if (g_lq_keyed_n < 64) g_lq_keyed_ids[g_lq_keyed_n++] = (uint32_t)hn->store_id;
        else g_lq_keyed_all = true;
        HtmlMirrorChange f;
        memset(&f, 0, sizeof f);
        f.id = (uint32_t)hn->store_id;
        f.kind = HTML_MIRROR_ATTRS;
        f.style_only = 1;
        f.old_attrs = &was;
        f.new_attrs = &now;
        if (!lq_note_one(&f, why, cap, anchors)) return false;
    }
    if (g_lq_log > 1) fprintf(stderr, "[LQ] keyed stylesheet: %d elements (%.120s)\n", found, c->keys);
    return true;
}

/* (box, or a box it is under, one of the elements a keyed sheet change found) */
static bool lq_keyed_reaches(int box)
{
    if (g_lq_keyed_all || !g_lq_ids) return true;
    if (!g_lq_keyed_n) return false;
    for (int a = box; a >= 0; a = lq_parent(a))
        for (int k = 0; k < g_lq_keyed_n; k++)
            if (g_lq_ids[a] == g_lq_keyed_ids[k]) return true;
    return false;
}

/* Add the regions of every change since the cached layout; false when one
 * can reach anywhere (`why` says which). */
static bool lq_note_changes(HtmlDocument *doc, char *why, size_t cap)
{
    snprintf(why, cap, "?");
    css_layout_has_flip_reset();
    if (lq_relayout_asked() || lq_anim_moved()) { snprintf(why, cap, "%s", lq_relayout_asked() ? "relayout request" : "animations moved"); return false; }
    const HtmlMirrorChange *ch = NULL;
    size_t n = 0;
    if (!html_mirror_changes(doc, g_lq_change_pos, &ch, &n)) { snprintf(why, cap, "change log reset"); return false; }
    if (n == 0) { snprintf(why, cap, "unrecorded change"); return false; }
    static int anchors_env = -1;
    if (anchors_env < 0) { const char *e = cyber_getenv("CYBER_LQ_ANCHOR"); anchors_env = !(e && e[0] == '0'); }
    bool anchors = anchors_env && g_lq_pos_ok;
    static int keyed_env = -1;
    if (keyed_env < 0) { const char *e = cyber_getenv("CYBER_SHEET_KEYED"); keyed_env = !(e && e[0] == '0'); }
    for (size_t i = 0; i < n; i++) {
        if (keyed_env && ch[i].kind == HTML_MIRROR_SHEETS && ch[i].inert == 4) {
            if (!lq_note_keyed_sheet(doc, &ch[i], why, cap, anchors)) {
                if (!why[0] || !strcmp(why, "?")) snprintf(why, cap, "stylesheets (keyed)");
                return false;
            }
            continue;
        }
        if (!lq_note_one(&ch[i], why, cap, anchors)) return false;
    }
    return true;
}

/* One change's regions or anchor (lq_note_changes). */
static bool lq_note_one(const HtmlMirrorChange *c, char *why, size_t cap, bool anchors)
{
    {
        bool move, has, kept;
        int anchor, from;
        int r = lq_change_reach(c, why, cap, &move, &anchor, &from, &has, &kept);
        if (r == -2 && g_lq_log > 2)
            fprintf(stderr, "[LQ] no reach: <%s> kind %d hidden %d (%s)\n", c->id && dom_valid(c->id) ? dom_tag_name(c->id) : "?",
                    (int)c->kind, lq_hidden(c->id), why);
        if (r == -2) return true;
        /* (in a vertical writing mode the sizes the bounds read are the other way round) */
        for (int v = anchor >= 0 ? anchor : r; v >= 0; v = lq_parent(v))
            if (lq_box(v)->s->writing_mode) { snprintf(why, cap, "vertical writing mode"); return false; }
        /* The lowest size boundary holding it (inside its region) bounds it
         * tighter: nothing outside one changes. */
        if (anchors && !has && !move && anchor >= 0 && r != -2) {
            for (int a = from; a >= 0 && (r < 0 || lq_anchor_is_ancestor_or_self(r, a)); a = lq_parent(a)) {
                if (a == r) break;
                if (lq_size_boundary(a)) { r = a; break; }
            }
        }
        if (g_lq_log > 1) {
            int at = r >= 0 ? r : anchor;
            NodeId id = at >= 0 && g_lq_pos_ok ? g_lq_ids[at] : 0;
            bool el = id && dom_valid(id) && dom_kind(id) == DOM_K_ELEMENT;
            const char *cl = el ? dom_get_attr_str(id, "class") : NULL;
            fprintf(stderr, "[LQ] %s <%s.%.40s>%s%s from %s\n", r >= 0 ? "region" : anchor >= 0 ? "anchor" : "anywhere",
                    el ? dom_tag_name(id) : "?", cl ? cl : "", move ? " (moved)" : "", has ? " (:has)" : "", why);
        }
        if (r == -1 && (anchor < 0 || !anchors)) return false;
        if (r >= 0 && (move || !anchors || anchor < 0)) {
            if (!lq_dirty_add(r, move)) { snprintf(why, cap, "too many changed regions"); return false; }
            return true;
        }
        /* A change inside region r (an out-of-flow box) alters nothing
         * outside it: an anchor bounded by it. */
        bool sib = c->kind == HTML_MIRROR_ATTRS && anchor >= 0 && g_lq_ids[anchor] == c->id;
        bool sibx = true;
        if (anchor >= 0 && g_lq_ids[anchor] == c->id) {
            if (c->kind == HTML_MIRROR_ATTRS && !c->state_changed) sibx = lq_attrs_reach_later(c->old_attrs, c->new_attrs);
            else if (c->kind == HTML_MIRROR_CHILDREN) sibx = css_layout_uses_empty(&g_lq_layout);
        }
        if (!lq_anchor_add(anchor, r >= 0 ? r : -1, has, kept, sib, sibx)) { snprintf(why, cap, "too many anchors"); return false; }
    }
    return true;
}

/* CYBER_LQ_SKIP_VERIFY=1: the kept layout against a new one, outside the
 * changed regions (the boxes scripts read). */
static void lq_verify_kept(HtmlDocument *doc, double vw, double vh)
{
    static uint64_t checks, failing;
    LayoutContext fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.js_ctx = g_lq_layout.js_ctx;
    fresh.cache_readonly = true;   /* (the kept layout's styles stay cached) */
    bool was = g_lq_running;
    g_lq_running = true;
    bool ok = css_layout_run(&fresh, doc, NULL, vw, vh);
    g_lq_running = was;
    int diffs = 0, compared = 0;
    for (int i = 0; ok && i < fresh.tree.count; i++) {
        HtmlNode *hn = (HtmlNode *)po_array_payload(&doc->array, fresh.tree.nodes[i].dom_node_idx);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id) continue;
        int k = lq_box_index(hn->store_id);
        int region = lq_in_region(hn->store_id, k);
        if (region == 2) continue;
        /* Boxes an anchor may alter (all those it may not are checked). */
        bool past = false;
        for (int a = 0; a < g_lq_nanchor && !past; a++) past = k < 0 || !lq_anchor_independent(k, a);
        if (past) continue;
        bool shown = true;
        for (int a = i; a >= 0; a = fresh.tree.nodes[a].parent_idx)
            if (fresh.boxes[a].s->display == CSS_DISPLAY_NONE) { shown = false; break; }
        bool kshown = k >= 0 && lq_hidden(hn->store_id) == 0;
        const LayoutBox *f = &fresh.boxes[i];
        const LayoutBox *o = k >= 0 ? &g_lq_layout.boxes[k] : NULL;
        compared++;
        bool differ = shown != kshown;
        if (!differ && shown)
            differ = (!region && (fabs(f->x - o->x) > 0.01 || fabs(f->y - o->y) > 0.01)) || fabs(f->width - o->width) > 0.01 ||
                     fabs(f->height - o->height) > 0.01 || f->s->display != o->s->display || f->s->position != o->s->position ||
                     fabs(f->s->font_size - o->s->font_size) > 0.01;
        if (!differ) continue;
        if (diffs++ < 3) {
            const char *idv = dom_get_attr_str(hn->store_id, "id");
            const char *cls = dom_get_attr_str(hn->store_id, "class");
            fprintf(stderr, "[lq-verify] kept layout differs at <%s#%s.%.40s> %u: %s %.1f,%.1f %.1fx%.1f, new %s %.1f,%.1f %.1fx%.1f\n",
                    hn->tag_name, idv ? idv : "", cls ? cls : "", hn->store_id, kshown ? "shown" : "hidden",
                    o ? o->x : 0, o ? o->y : 0, o ? o->width : 0, o ? o->height : 0,
                    shown ? "shown" : "hidden", f->x, f->y, f->width, f->height);
        }
    }
    css_layout_tree_free(&fresh);
    checks++;
    if (diffs) failing++;
    fprintf(stderr, "[lq-verify] kept layout %llu (%d regions): %d of %d boxes differ (%llu of %llu checks differ)\n",
            (unsigned long long)checks, g_lq_ndirty, diffs, compared, (unsigned long long)failing,
            (unsigned long long)checks);
}

/* The query layout's element boxes, written to path (the layout bench's
 * CYBER_BENCH_DUMP: a layout reusing subtrees set beside one that does not,
 * CYBER_FLOW_REUSE=0). */
void layout_api_dump(const char *path)
{
    if (!g_lq_valid || !g_lq_doc) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < g_lq_layout.tree.count; i++) {
        const HtmlNode *hn = (const HtmlNode *)po_array_payload(&g_lq_doc->array, g_lq_layout.tree.nodes[i].dom_node_idx);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id) continue;
        const LayoutBox *o = &g_lq_layout.boxes[i];
        if (!o->s || o->s->display == CSS_DISPLAY_NONE) continue;
        const char *cl_ = dom_get_attr_str(hn->store_id, "class");
        fprintf(f, "%u %s %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.40s\n", (unsigned)hn->store_id, hn->tag_name ? hn->tag_name : "-", o->x, o->y,
                o->width, o->height, o->mc_src, o->mc_dst, o->mc_seg_h, cl_ ? cl_ : "");
        /* (CYBER_DUMP_KIDS=<id>: that element's children, hidden ones too, with their subtrees' boxes) */
        const char *dk = cyber_getenv("CYBER_DUMP_KIDS");
        if (dk && (unsigned)atoi(dk) == (unsigned)hn->store_id) {
            int end = i + 1;
            while (end < g_lq_layout.tree.count) {
                int a = end;
                while (a >= 0 && a != i) a = g_lq_layout.tree.nodes[a].parent_idx;
                if (a != i) break;
                end++;
            }
            for (int c = i + 1; c < end; c++) {
                const HtmlNode *cn = (const HtmlNode *)po_array_payload(&g_lq_doc->array, g_lq_layout.tree.nodes[c].dom_node_idx);
                const LayoutBox *cb = &g_lq_layout.boxes[c];
                int d = 0;
                for (int a = c; a != i && a >= 0; a = g_lq_layout.tree.nodes[a].parent_idx) d++;
                if (!cb->s || cb->s->display != CSS_DISPLAY_NONE) continue;
                fprintf(f, "  hidden d%d %s %.2f %.2f %.2f %.2f\n", d, cn && cn->tag_name ? cn->tag_name : (cn && cn->type == HTML_NODE_TEXT ? "#text" : "-"),
                        cb->x, cb->y, cb->width, cb->height);
            }
        }
    }
    fclose(f);
}

static bool lq_rendered(int idx);

/* CYBER_LQ_SKIP_VERIFY=1: the box a query is answered with from the kept
 * layout against a new layout's. */
static void lq_verify_asked(HtmlDocument *doc, double vw, double vh)
{
    static uint64_t checks, failing;
    if (!g_lq_who || !doc || (!g_lq_nanchor && !g_lq_ndirty)) return;
    LayoutContext fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.js_ctx = g_lq_layout.js_ctx;
    fresh.cache_readonly = true;   /* (the kept layout's styles stay cached) */
    bool was = g_lq_running;
    g_lq_running = true;
    bool ok = css_layout_run(&fresh, doc, NULL, vw, vh);
    g_lq_running = was;
    int fi = -1;
    for (int i = 0; ok && i < fresh.tree.count && fi < 0; i++) {
        HtmlNode *hn = (HtmlNode *)po_array_payload(&doc->array, fresh.tree.nodes[i].dom_node_idx);
        if (hn && hn->type == HTML_NODE_ELEMENT && hn->store_id == g_lq_who) fi = i;
    }
    bool fshown = fi >= 0;
    for (int a = fi; a >= 0; a = fresh.tree.nodes[a].parent_idx)
        if (fresh.boxes[a].s->display == CSS_DISPLAY_NONE) { fshown = false; break; }
    int ki = lq_box_index(g_lq_who);
    bool kshown = ki >= 0 && lq_rendered(ki);
    const LayoutBox *f = fi >= 0 ? &fresh.boxes[fi] : NULL, *k = ki >= 0 ? &g_lq_layout.boxes[ki] : NULL;
    bool differ = ok && (fshown != kshown ||
                         (fshown && (fabs(f->x - k->x) > 0.01 || fabs(f->y - k->y) > 0.01 ||
                                     fabs(f->width - k->width) > 0.01 || fabs(f->height - k->height) > 0.01 ||
                                     fabs(f->s->font_size - k->s->font_size) > 0.01)));
    checks++;
    if (differ) {
        failing++;
        const char *idv = dom_get_attr_str(g_lq_who, "id");
        const char *cls = dom_get_attr_str(g_lq_who, "class");
        fprintf(stderr, "[lq-verify] asked <%s#%s.%.40s> (ask %d): kept %s %.1f,%.1f %.1fx%.1f, new %s %.1f,%.1f %.1fx%.1f; "
                "%d anchors, %d regions (%llu of %llu differ)\n",
                dom_tag_name(g_lq_who), idv ? idv : "", cls ? cls : "", (int)g_lq_ask,
                kshown ? "shown" : "hidden", k ? k->x : 0, k ? k->y : 0, k ? k->width : 0, k ? k->height : 0,
                fshown ? "shown" : "hidden", f ? f->x : 0, f ? f->y : 0, f ? f->width : 0, f ? f->height : 0,
                g_lq_nanchor, g_lq_ndirty, (unsigned long long)failing, (unsigned long long)checks);
    }
    css_layout_tree_free(&fresh);
}

uint64_t g_lq_dup_last_version;   /* (CYBER_DUP_LOG) */
/* A size asked of an element (offsetWidth/Height, client*, scrollWidth/Height) whose changes since the cached
 * layout are all inside it: its subtree laid out alone, under the chain of its ancestors (css_layout.c's
 * sub_dom1), instead of the whole page.  YouTube's description fitter adds a span to #snippet and reads its
 * scrollHeight, ~10 times a playlist switch, ~8 ms each over 13,000 boxes.  Only when nothing outside can
 * change what is inside: not a flex, grid or table item, no float outside it in its formatting context, no
 * container above it, no :has() reaching out, no out-of-flow box inside placed by a box outside, its
 * ancestors as wide as in the cached layout.  CYBER_LQ_SUB=0: never; CYBER_LQ_SUB_VERIFY=1: each answer
 * beside a whole layout's. */
static LayoutContext g_lq_sub;
static bool g_lq_sub_valid, g_lq_sub_hit, g_lq_sub_ask;
static int g_lq_sub_box;
static NodeId g_lq_sub_who;
static uint64_t g_lq_sub_seq, g_lq_sub_lay, g_lq_sub_runs, g_lq_sub_reused;
#define LQ_SUB_NO(r) do { if (g_lq_log > 1) fprintf(stderr, "[LQ] sub: no, %s\n", r); return false; } while (0)
static bool lq_sub_try(double vw, double vh)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_SUB"); env = !(e && e[0] == '0'); }
    if (!env || !g_lq_sub_ask || !g_lq_valid || !g_lq_doc || !g_lq_who || !g_lq_pos_ok || g_lq_style_all || g_lq_shared) return false;
    if (g_lq_ask != LQ_ASK_SIZE && g_lq_ask != LQ_ASK_EXTENT) return false;
    NodeId x = g_lq_who;
    int qi = lq_box_index(x);
    if (qi < 0 || !lq_rendered(qi)) LQ_SUB_NO("not in the cached layout");
    uint64_t seq = html_mirror_change_seq();
    if (g_lq_sub_valid && g_lq_sub_who == x && g_lq_sub_seq == seq && g_lq_sub_lay == g_lq_layouts) {
        g_lq_sub_reused++;
        g_lq_sub_hit = true;
        return true;
    }
    HtmlDocument *doc = g_lq_doc;
    PreOrderCompactionArray *a = &doc->array;
    int xi = html_mirror_index_of(doc, x);
    if (xi < 0) LQ_SUB_NO("not in the mirror");
    if (g_lq_end[qi] - g_lq_pos[qi] > 4000) LQ_SUB_NO("large subtree");
    /* Every change since the cached layout inside it (its own children may change, not its attributes). */
    const HtmlMirrorChange *ch = NULL;
    size_t n = 0;
    if (!html_mirror_changes(doc, g_lq_change_pos0, &ch, &n) || !n) LQ_SUB_NO("change log");
    for (size_t k = 0; k < n; k++) {
        if (ch[k].kind == HTML_MIRROR_SHEETS || !ch[k].id) LQ_SUB_NO("a sheet or an unnamed change");
        int m = html_mirror_index_of(doc, ch[k].id);
        if (m < 0) LQ_SUB_NO("a changed node gone");
        if (m == xi) {
            if (ch[k].kind != HTML_MIRROR_CHILDREN) LQ_SUB_NO("its own attributes changed");
            continue;
        }
        int v = m;
        while (v >= 0 && v != xi) v = po_array_parent(a, v);
        if (v != xi) LQ_SUB_NO("a change outside it");
    }
    /* What outside it could see the change, or decide its size from more than its width. */
    const LayoutBox *b = lq_box(qi);
    if (b->s->display == CSS_DISPLAY_INLINE || b->s->display == CSS_DISPLAY_NONE) LQ_SUB_NO("inline");
    if (g_lq_kind[qi]) LQ_SUB_NO("text, row or cell");
    if (b->s->height_percent > 0.0 || (b->s->minmax_pct_bits & (4 | 8))) LQ_SUB_NO("percentage height");
    int p = lq_parent(qi);
    if (p >= 0) {
        CssDisplay pd = lq_box(p)->s->display;
        if (pd == CSS_DISPLAY_FLEX || pd == CSS_DISPLAY_GRID || (g_lq_kind[p] & (LQ_KIND_ROW | LQ_KIND_CELL)) || lq_box(p)->s->table_role)
            LQ_SUB_NO("flex, grid or table item");
    }
    for (int v = qi; v >= 0; v = lq_parent(v)) {
        const LayoutStyle *s = lq_box(v)->s;
        if (s->writing_mode) LQ_SUB_NO("vertical writing mode");
        if (v != qi && s->container_type) LQ_SUB_NO("a container above");
        if (v != qi && (s->column_count > 0 || s->column_width_set)) LQ_SUB_NO("columns above");
    }
    if (lq_has_reach(qi, false)) LQ_SUB_NO(":has() reaching out");
    if (!lq_bfc(qi)) {
        int r = p;
        while (r >= 0 && !lq_bfc(r)) r = lq_parent(r);
        const int *pre = g_lq_layout.tree.preorder;
        for (int k = r >= 0 ? g_lq_pos[r] + 1 : 0, e = r >= 0 ? g_lq_end[r] : g_lq_layout.tree.count; k < e; k++) {
            int j = pre[k];
            if (j == qi) { k = g_lq_end[qi] - 1; continue; }
            if (lq_box(j)->s->float_side) LQ_SUB_NO("a float beside it");
            if (lq_bfc(j) && !lq_anchor_is_ancestor_or_self(j, qi)) k = g_lq_end[j] - 1;
        }
    }
    /* Its ancestors pinned at the widths they have (their own widths may come from what is left out: a flex
     * row's other items) as plain blocks: not inline, not table parts. */
    static int pin_dom[256];
    static double pin_w[256];
    int npin = 0;
    for (int v = p; v >= 0; v = lq_parent(v)) {
        const LayoutBox *vb = lq_box(v);
        if (vb->s->display == CSS_DISPLAY_INLINE || vb->s->display == CSS_DISPLAY_NONE || vb->s->table_role || vb->s->ruby_role ||
            vb->s->ruby_int)
            LQ_SUB_NO("an inline, table or ruby ancestor");
        if (!g_lq_ids[v]) continue;   /* (an anonymous box: laid out the same around what it holds) */
        if (npin == 256) LQ_SUB_NO("deep");
        int d = html_mirror_index_of(doc, g_lq_ids[v]);
        if (d < 0) LQ_SUB_NO("an ancestor not in the mirror");
        pin_dom[npin] = d;
        pin_w[npin++] = vb->content_width;
    }
    /* Laid out alone. */
    extern void css_layout_sub_pins(const int *dom, const double *w, int n);
    css_layout_sub_pins(pin_dom, pin_w, npin);
    if (g_lq_sub_valid) css_layout_tree_free(&g_lq_sub);
    g_lq_sub_valid = false;
    memset(&g_lq_sub, 0, sizeof g_lq_sub);
    g_lq_sub.js_ctx = g_lq_layout.js_ctx;
    g_lq_sub.cache_readonly = true;
    g_lq_sub.sub_dom1 = xi + 1;
    g_lq_sub.serial = true;
    bool was = g_lq_running;
    g_lq_running = true;
    uint64_t t0 = gc_os_now_ns();
    bool ok = css_layout_run(&g_lq_sub, doc, NULL, vw, vh);
    css_layout_sub_pins(NULL, NULL, 0);
    g_lq_running = was;
    g_lq_sub_runs++;
    if (!ok) { css_layout_tree_free(&g_lq_sub); LQ_SUB_NO("layout failed"); }
    g_lq_sub_valid = true;
    int si = -1;
    for (int i = 0; i < g_lq_sub.tree.count; i++)
        if (g_lq_sub.tree.nodes[i].dom_node_idx == xi) { si = i; break; }
    if (si < 0 || g_lq_sub.boxes[si].s->display == CSS_DISPLAY_NONE) LQ_SUB_NO("no box");
    /* Its ancestors as wide as they were (else their width came from what was left out). */
    for (int u = g_lq_sub.tree.nodes[si].parent_idx, v = p, once = 1; once && (u >= 0 || v >= 0); once = 0) {
        if (u < 0 || v < 0) LQ_SUB_NO("ancestors differ");
        const LayoutBox *ub = &g_lq_sub.boxes[u], *vb = lq_box(v);
        if (fabs(ub->content_width - vb->content_width) > 0.001)
        {
            if (g_lq_log > 1) fprintf(stderr, "[LQ] sub: <%s> width %.2f/%.2f content %.2f/%.2f (subtree/cached)\n", g_lq_ids[v] ? dom_tag_name(g_lq_ids[v]) : "?",
                                      ub->width, vb->width, ub->content_width, vb->content_width);
            LQ_SUB_NO("an ancestor's width differs");
        }
    }
    /* Out-of-flow boxes inside it placed by it or a box inside. */
    for (int i = 0; i < g_lq_sub.tree.count; i++) {
        const LayoutStyle *s = g_lq_sub.boxes[i].s;
        if (s->position != CSS_POSITION_ABSOLUTE && s->position != CSS_POSITION_FIXED) continue;
        int u = g_lq_sub.tree.nodes[i].parent_idx;
        bool inside = false;
        for (int w = u; w >= 0 && !inside; w = g_lq_sub.tree.nodes[w].parent_idx) if (w == si) inside = true;
        if (!inside && i != si) continue;          /* (an ancestor's own) */
        if (i == si || s->position == CSS_POSITION_FIXED) LQ_SUB_NO("out of flow");
        bool cb = false;
        for (int w = u; w >= 0; w = g_lq_sub.tree.nodes[w].parent_idx) {
            const LayoutStyle *ws = g_lq_sub.boxes[w].s;
            if (ws->position != CSS_POSITION_STATIC) { cb = true; break; }
            if (w == si) break;
        }
        if (!cb) LQ_SUB_NO("out-of-flow box placed from outside");
    }
    g_lq_sub_box = si;
    g_lq_sub_who = x;
    g_lq_sub_seq = seq;
    g_lq_sub_lay = g_lq_layouts;
    g_lq_sub_hit = true;
    if (g_lq_log) {
        const char *idv = dom_get_attr_str(x, "id");
        fprintf(stderr, "[LQ] sub layout of <%s#%s>: %d boxes, %.2f ms\n", dom_tag_name(x), idv ? idv : "", g_lq_sub.tree.count,
                (double)(gc_os_now_ns() - t0) / 1e6);
    }
    return true;
}

static __attribute__((noinline)) bool lq_ensure(JSContextHandle ctx)
{
    if (g_lq_running) return g_lq_valid;   /* a query from inside layout */
    /* CYBER_LAYOUT_QUERY=0: no forced layouts (every element reports no box). */
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = cyber_getenv("CYBER_LAYOUT_QUERY");
        enabled = !(e && e[0] == '0');
    }
    if (!enabled) return false;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue js_doc = JS_GetPropertyStr(ctx, global, "document");
    if (!JS_IsObject(js_doc)) return false;
    /* (the page's layout for its main document, else one of our own: what we
     * knew of the other is of no use) */
    {
        int shared_env = lq_shared_env();
        /* (opt in, CYBER_SHARED_LAYOUT=1: measured no faster on Wikipedia's load, 2026-11-27; on github.com 2026-12-03 ~45 ms less layout with CYBER_FRAME_FLOW_REC=1, but css1/c64-uri-000 has no shot) */
        /* (2026-12-03 late: github.com's first query layout 51 -> 30 ms, rc ~30 ms sooner in interleaved runs; on by default it
         * crashed 6 scroll/subframe testharness pages (cssom-view scroll-behavior-subframe-*, scrolling-quirks-vs-nonquirks)
         * and failed 6 reftests (contain-layout-baseline-005, grid replaced-element-015, image-orientation-none-cross-origin...)) */
        extern LayoutContext *page_shared_layout(JSContextHandle ctx);
        LayoutContext *want = shared_env ? page_shared_layout(ctx) : NULL;
        if (!want) want = LQ_IS_OWN(g_lq_lc) ? g_lq_lc : &g_lq_own;
        if (want != g_lq_lc) {
            lq_free_keeping(true);
            lq_park_drop();
            if (LQ_IS_OWN(g_lq_lc)) css_layout_tree_free(g_lq_lc);
            g_lq_lc = want;
            g_lq_shared = !LQ_IS_OWN(want);
            g_lq_key = 0;
            g_lq_cheap_ok = false;
            g_lq_ndirty = 0;
            g_lq_nanchor = 0; g_lq_sheet_keyed = false;
        }
    }
    /* (while the document loads: the UA trees not made yet (form_controls.js), made now, as the parser would have) */
    {
        static bool in_early_;
        extern int g_dom_perm_seen;
        /* (only when a permission element was ever made: five walks of the whole document
         * before each query, thousands of queries while YouTube's watch page loads) */
        if (!in_early_ && g_dom_perm_seen) {
            const char *rs_ = JS_ToCString(ctx, JS_GetPropertyStr(ctx, js_doc, "readyState"));
            bool loading_ = rs_ && !strcmp(rs_, "loading");
            if (rs_) JS_FreeCString(ctx, rs_);
            if (loading_) {
                GCValue fn_ = JS_GetPropertyStr(ctx, global, "__cyberUAEarly");
                if (JS_IsFunction(ctx, fn_)) {
                    in_early_ = true;
                    GCValue r_ = JS_Call(ctx, fn_, global, 0, NULL);
                    if (JS_IsException(r_)) JS_GetException(ctx);
                    in_early_ = false;
                }
            }
        }
    }
    /* (it holds one document: another realm's asks for a layout of its own,
     * whatever has or hasn't changed) */
    uint64_t lq_key_was = g_lq_valid ? g_lq_key : 0;   /* (what a parked layout is of) */
    double lq_vw_was = g_lq_vw, lq_vh_was = g_lq_vh;
    if (g_lq_valid && g_lq_layout.js_ctx != ctx) { g_lq_key = 0; g_lq_cheap_ok = false; }
    double vw = window_number(ctx, "innerWidth", 1024.0);
    double vh = window_number(ctx, "innerHeight", 768.0);
    if (vw != g_lq_vw || vh != g_lq_vh) {
        g_lq_key = 0; g_lq_vw = vw; g_lq_vh = vh; g_lq_cheap_ok = false;
    }
    static int skip_env = -1, skip_verify = -1;
    if (g_lq_log < 0) { const char *e = cyber_getenv("CYBER_LQ_LOG"); g_lq_log = e ? (atoi(e) > 0 ? atoi(e) : 1) : 0; }
    if (skip_env < 0) { const char *e = cyber_getenv("CYBER_LQ_SKIP"); skip_env = !(e && e[0] == '0'); }
    if (skip_verify < 0) skip_verify = cyber_getenv("CYBER_LQ_SKIP_VERIFY") ? 1 : 0;
    char why[200] = "first layout";

    uint64_t cheap[LQ_CHEAP_N];
    lq_cheap_key(cheap);
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    bool full = false;
    uint64_t key = g_lq_valid ? g_lq_key : 0;
    HtmlDocument *doc = NULL;
    /* (a relayout request, e.g. a style sheet changed through the CSSOM,
     * leaves the document as it was but not its layout) */
    /* (and a frame of running transitions or animations: their values moved on) */
    /* (and an image's size that the last layout asked for and didn't get) */
    uint64_t img_gen = image_cache_size_generation();
    /* (the style cache moved to new maps since: the ones this layout holds may be gone; all restyled) */
    extern uint64_t css_layout_maps_gen(void);
    bool maps_moved = g_lq_valid && css_layout_maps_gen() != g_lq_maps_gen;
    /* (one flip: laid out again, its styles read from the cache the flip's store refilled (the retained path is off: the
     * cache's global stamp moved), as the page's frames do; two, and what it holds may be freed: all restyled.  Restyling
     * all at every flip cost ~30-45 ms once a YouTube playlist switch.  CYBER_LQ_MAPS_ALL=1: all at every flip, as before) */
    if (maps_moved) {
        static int maps_all_env = -1;
        if (maps_all_env < 0) { const char *e_ = cyber_getenv("CYBER_LQ_MAPS_ALL"); maps_all_env = e_ && e_[0] == '1'; }
        extern bool css_layout_styles_gone(const LayoutContext *ctx);
        if (maps_all_env || css_layout_styles_gone(&g_lq_layout)) g_lq_style_all = true;
        if (g_lq_log) fprintf(stderr, "[LQ] style maps moved%s\n", g_lq_style_all ? ": all restyled next" : "");
        /* (one flip, its styles still there: the boxes it holds are as they were, a flip changes no element's style; an
         * answer nothing else moved stays, the flip left for the next layout to take up, as one for any other reason does.
         * Forced alone, it was an 18 ms layout of each YouTube playlist switch before its video started.
         * CYBER_LQ_MAPS_KEEP=0: laid out at the flip, as before) */
        static int maps_keep_env = -1;
        if (maps_keep_env < 0) { const char *e_ = cyber_getenv("CYBER_LQ_MAPS_KEEP"); maps_keep_env = !(e_ && e_[0] == '0'); }
        if (maps_keep_env && !g_lq_style_all) maps_moved = false;
    }
    bool relayout = g_lq_valid && (lq_relayout_asked() || lq_anim_moved() || img_gen != g_lq_img_gen || maps_moved);
    if (relayout) snprintf(why, sizeof(why), "%s", lq_relayout_asked() ? "relayout request" : img_gen != g_lq_img_gen ? "image size" :
                                                   maps_moved ? "style maps moved" : "animations moved");
    if (!relayout && g_lq_valid && g_lq_cheap_ok && now - g_lq_full_at < LQ_FULL_CHECK_MS &&
        memcmp(cheap, g_lq_cheap, sizeof(cheap)) == 0) {
        g_lq_cheap_hits++;
        if (!lq_who_affected()) {
            if (g_lq_log > 2) fprintf(stderr, "[LQ] cheap hit for %s\n", g_lq_who ? dom_tag_name(g_lq_who) : "?");
            if (skip_verify) lq_verify_asked(g_lq_doc, vw, vh);
            return true;
        }
    } else {
        bool unchanged = false;
        /* Between full checks the snapshot copies the subtrees nothing marked
         * dirty; a full one at least every LQ_FULL_CHECK_MS also re-reads the
         * state only JS objects hold. CYBER_SNAPSHOT_INC=0 always takes full ones. */
        static int inc_env = -1;
        if (inc_env < 0) {
            const char *e = cyber_getenv("CYBER_SNAPSHOT_INC");
            inc_env = !(e && e[0] == '0');
        }
        full = !inc_env || !g_lq_cheap_ok || now - g_lq_full_at >= LQ_FULL_CHECK_MS;
        {
            CP_ACC("forced layout: serialize+snapshot");
            doc = full ? html_document_from_js_dom_if_changed(ctx, js_doc, &key, &unchanged)
                       : html_document_from_js_dom_incremental(ctx, js_doc, &key, &unchanged);
        }
        if (unchanged && g_lq_valid) {
            if (full) lq_note_full_check(now);
            else lq_cheap_key(g_lq_cheap);
            if (!relayout && !lq_who_affected()) { if (g_lq_log > 2) fprintf(stderr, "[LQ] unchanged for %s\n", g_lq_who ? dom_tag_name(g_lq_who) : "?");
                if (skip_verify) lq_verify_asked(g_lq_doc, vw, vh);
                return true;
            }
            doc = NULL;
        } else if (!doc) {
            return g_lq_valid;
        } else if (skip_env && g_lq_valid && doc == g_lq_doc) {
            bool bounded;
            {
                CP_ACC("forced layout: change check");
                bounded = lq_note_changes(doc, why, sizeof(why));
            }
            /* (CYBER_INC_LOG: what a relayout of only the changed regions would cover -- the regions' subtrees, each
             * held in a size boundary where lq_note_changes found one; anchors reach the boxes after them) */
            if (cyber_getenv("CYBER_INC_LOG") && g_lq_pos_ok) {
                int tot_ = g_lq_layout.tree.count, cov_ = 0;
                for (int q = 0; bounded && q < g_lq_ndirty; q++) cov_ += g_lq_end[g_lq_dirty[q]] - g_lq_pos[g_lq_dirty[q]];
                fprintf(stderr, "[inc] bounded %d (%s): %d regions, %d anchors, %d of %d boxes in regions\n", (int)bounded, bounded ? "-" : why,
                        g_lq_ndirty, g_lq_nanchor, cov_, tot_);
            }
            g_lq_change_pos = html_mirror_change_seq();
            if (bounded) {
                /* (the kept boxes' nodes by their ids: the mirror's array may have moved under them) */
                if (g_lq_pos_ok && g_lq_ids && g_lq_doc)
                    for (int i = 0; i < g_lq_layout.tree.count && i < g_lq_pos_cap; i++) {
                        int d = g_lq_layout.tree.nodes[i].dom_node_idx;
                        if (!g_lq_ids[i] || d >= LAYOUT_PSEUDO_DOM0) continue;
                        int ni = html_mirror_index_of(g_lq_doc, g_lq_ids[i]);
                        if (ni >= 0 && ni != d) g_lq_layout.tree.nodes[i].dom_node_idx = ni;
                    }
                if (skip_verify) lq_verify_kept(doc, vw, vh);
                g_lq_key = key;
                if (full) lq_note_full_check(now);
                else lq_cheap_key(g_lq_cheap);
                if (!lq_who_affected()) {
                    if (skip_verify) lq_verify_asked(doc, vw, vh);
                    html_document_free(doc);   /* the snapshot's reference: the layout holds its own */
                    g_lq_kept++; if (g_lq_log > 2) fprintf(stderr, "[LQ] kept for %s (%s)\n", g_lq_who ? dom_tag_name(g_lq_who) : "?", why);
                    return true;
                }
                html_document_free(doc);
                doc = NULL;
            }
        } else if (g_lq_valid) {
            snprintf(why, sizeof(why), doc != g_lq_doc ? "new document" : "CYBER_LQ_SKIP=0");
        }
    }
    if (!doc && relayout) {
        doc = g_lq_doc;
        doc->refs++;
    } else if (!doc) {
        /* The cached document is current, but the query reads a box a
         * change may have altered: lay it out again. */
        int qi = g_lq_who ? lq_box_index(g_lq_who) : -1;
        int r0 = g_lq_ndirty ? g_lq_dirty[0] : -1;
        HtmlNode *rn = r0 >= 0 ? (HtmlNode *)po_array_payload(&g_lq_doc->array, g_lq_layout.tree.nodes[r0].dom_node_idx) : NULL;
        const char *rcls = rn && rn->store_id ? dom_get_attr_str(rn->store_id, "class") : NULL;
        snprintf(why, sizeof(why), "asked inside a changed region or past an anchor (%d, %d anchors; ask %d, in %d; first <%s.%.40s>%s)",
                 g_lq_ndirty, g_lq_nanchor, (int)g_lq_ask, lq_in_region(g_lq_who, qi), rn ? rn->tag_name : "?",
                 rcls ? rcls : "", g_lq_ndirty && g_lq_dirty_move[0] ? " moved" : "");
        /* (a metric of an element display:none now: 0, the layout kept; lq_none_at) */
        if (g_lq_none_ask && g_lq_who && lq_none_at(g_lq_who)) {
            g_lq_none_hit = true;
            g_lq_kept++;
            if (g_lq_log > 1) fprintf(stderr, "[LQ] none now: %s (%s)\n", dom_tag_name(g_lq_who), why);
            return true;
        }
        /* (a size inside the changes alone: its subtree laid out by itself) */
        if (lq_sub_try(vw, vh)) { g_lq_kept++; return true; }
        doc = g_lq_doc;
        doc->refs++;
        g_lq_region_layouts++;
    }

    g_lq_running = true;
    if (g_lq_log && g_lq_valid && doc == g_lq_doc) {
        /* what changed since the cached layout, by kind */
        const HtmlMirrorChange *ch = NULL;
        size_t nch = 0;
        unsigned k[4] = { 0 };
        if (html_mirror_changes(doc, g_lq_change_pos0, &ch, &nch))
            for (size_t i = 0; i < nch; i++) if (ch[i].kind < 4) k[ch[i].kind]++;
        fprintf(stderr, "[LQ] changes since the last layout: %u attrs, %u children, %u sheets\n", k[1], k[2], k[3]);
    }
    if (g_lq_log) {
        const char *tn = g_lq_who ? css_atom_str(g_dom.tag[dom_slot(g_lq_who)]) : "?";
        const char *idv = g_lq_who ? dom_get_attr_str(g_lq_who, "id") : NULL;
        const char *cls = g_lq_who ? dom_get_attr_str(g_lq_who, "class") : NULL;
        fprintf(stderr, "[LQ] forced layout %llu: %s#%s.%.80s (%s)\n", (unsigned long long)g_lq_layouts + 1,
                tn ? tn : "?", idv ? idv : "", cls ? cls : "", why);
        if (!strcmp(why, "animations moved")) { extern void anim_debug_live(void); anim_debug_live(); }
        /* (CYBER_LQ_LOG=4: the script that asked, its stack) */
        if (g_lq_log >= 4) {
            static const char src[] = "(new Error().stack||'').split('\\n').slice(1,7).map(function(s){return s.trim().slice(0,110)}).join(' <- ')";
            GCValue st = JS_Eval(ctx, src, sizeof src - 1, "<lq>", JS_EVAL_TYPE_GLOBAL);
            const char *s = JS_IsString(st) ? JS_ToCString(ctx, st) : NULL;
            fprintf(stderr, "[LQ] js: %s\n", s ? s : "?");
            if (s) JS_FreeCString(ctx, s);
        }
        if (!g_lq_who) {   /* (who asked: addr2line at it) */
            extern char __ImageBase;
            fprintf(stderr, "[LQ] asked from 0x%llx\n", (unsigned long long)((char *)__builtin_return_address(0) - &__ImageBase) + 0x140000000ull);
        }
        fflush(stderr);
    }
    uint64_t t0 = gc_os_now_ns() / 1000, c0 = platform_thread_cpu_us();
    /* CYBER_LQ_LOG: whether the layout changed the box it was run for (when
     * not, a precise enough test of the changes could have kept it). */
    LayoutBox asked_was;
    bool asked_had = false;
    if (g_lq_log && g_lq_valid && g_lq_who) {
        int oi = lq_box_index(g_lq_who);
        if (oi >= 0 && lq_rendered(oi)) { asked_was = g_lq_layout.boxes[oi]; asked_had = true; }
    }
    lq_anchors_note(ctx);
    /* (another document's: the cached one parked with its tree, and the parked one taken back when it is this one --
     * laid out again from its kept tree, as for a relayout request: what changed while it was parked, images and
     * sheets as well as its DOM, isn't known here) */
    bool unparked = false, unparked_same = false;
    if (doc && g_lq_doc && doc != g_lq_doc && !g_lq_shared && lq_park_on()) {
        LayoutContext *o = g_lq_lc == &g_lq_own ? &g_lq_alt : &g_lq_own;
        HtmlDocument *pd = g_lq_park_doc;
        uint64_t pgen = g_lq_park_maps_gen;
        if (pd != doc) {
            lq_park_drop();
            pd = NULL;
        }
        g_lq_park_doc = g_lq_doc;   /* (its reference) */
        g_lq_park_maps_gen = g_lq_maps_gen;
        __typeof__(g_lq_park) back = g_lq_park;
        g_lq_park.key = g_lq_valid ? lq_key_was : 0;
        g_lq_park.relayouts = g_lq_relayouts;
        g_lq_park.cssom = g_lq_cssom;
        g_lq_park.img_gen = g_lq_img_gen;
        g_lq_park.anim_frame = g_lq_anim_frame;
        g_lq_park.vw = lq_vw_was;
        g_lq_park.vh = lq_vh_was;
        g_lq_doc = pd;              /* (the parked reference, or none) */
        g_lq_lc = o;
        if (pd) {
            unparked = true;
            g_lq_maps_gen = pgen;
            if (css_layout_maps_gen() != pgen) { g_lq_style_all = true; if (g_lq_log) fprintf(stderr, "[LQ] parked maps moved: all restyled\n"); }   /* (its records may be gone) */
            unparked_same = back.key && back.key == key && !g_lq_style_all && back.vw == vw && back.vh == vh &&
                            back.relayouts == g_dom_relayout_requests && back.cssom == g_dom_cssom_relayouts &&
                            back.img_gen == img_gen && back.anim_frame == g_anim_frame;
            if (g_lq_log) fprintf(stderr, "[LQ] parked document back (%d boxes kept%s)\n", g_lq_layout.tree.count, unparked_same ? ", unchanged" : "");
        }
    }
    extern const HtmlDocument *page_shared_doc(void);
    /* (a layout from nothing, or restyling all: as long as a frame's, and in parallel as a frame's is) */
    bool lq_fresh = doc != g_lq_doc || !g_lq_layout.tree.count || g_lq_style_all;
    lq_free_keeping(doc == g_lq_doc || (g_lq_shared && doc == page_shared_doc()));   /* (the page's tree, of its document: kept) */
    g_lq_doc = doc;
    g_lq_layout.js_ctx = ctx;
    g_lq_layout.style_all = g_lq_style_all;
    g_lq_layout.flow_rec_built = true;   /* (its next run keeps the tree: the flow it can reuse) */
    /* Forced layouts run often with little to do: on this thread (waking
     * the pool for them cost more than it saved).  CYBER_LQ_PAR=1: in
     * parallel. */
    static int par_env = -1;
    if (par_env < 0) par_env = cyber_getenv("CYBER_LQ_PAR") && cyber_getenv("CYBER_LQ_PAR")[0] == '1';
    /* (the page's: its frames lay it out in parallel, with its composited
     * animations at rest; a query reads them as they are, on this thread) */
    bool serial_was = g_lq_layout.serial;
    JSContextHandle js_was = g_lq_layout.js_ctx;
    LayoutContext *comp_was = css_layout_comp_target_get();
    if (g_lq_shared) css_layout_comp_target(NULL);
    g_lq_layout.serial = !par_env && !lq_fresh;
    if (g_lq_style_all) g_lq_style_all_layouts++;
    g_lq_style_all = false;
    {
        CP_ACC("forced layout: layout");
        uint64_t t0_ = gc_os_now_ns();
        /* (the page's, laid out of this DOM already by a frame: taken as it is) */
        extern bool page_shared_current(int by, const HtmlDocument *doc, double vw, double vh);
        extern void page_shared_note(int by, const HtmlDocument *doc, double vw, double vh);
        if (g_lq_shared && !g_lq_layout.style_all && page_shared_current(1, doc, vw, vh)) g_lq_valid = true;
        /* (the parked document back as it was laid out: nothing to do) */
        else if (unparked_same) {
            g_lq_valid = true;
            g_lq_park_same++;
            /* (CYBER_PARK_VERIFY=1: laid out anyway, each box compared with what was kept) */
            static int pv_ = -1;
            if (pv_ < 0) pv_ = cyber_getenv("CYBER_PARK_VERIFY") ? 1 : 0;
            int nb_ = g_lq_layout.tree.count;
            double *bx_ = pv_ && nb_ > 0 ? (double *)malloc((size_t)nb_ * 4 * sizeof(double)) : NULL;
            if (bx_) {
                for (int q = 0; q < nb_; q++) { const LayoutBox *b_ = &g_lq_layout.boxes[q]; bx_[q * 4] = b_->x; bx_[q * 4 + 1] = b_->y; bx_[q * 4 + 2] = b_->width; bx_[q * 4 + 3] = b_->height; }
                g_lq_valid = css_layout_run(&g_lq_layout, doc, NULL, vw, vh);
                int bad_ = 0;
                if (g_lq_layout.tree.count != nb_) { fprintf(stderr, "[park-verify] box count %d -> %d\n", nb_, g_lq_layout.tree.count); bad_ = 1; }
                else for (int q = 0; q < nb_; q++) {
                    const LayoutBox *b_ = &g_lq_layout.boxes[q];
                    if (b_->width == 0.0 && b_->height == 0.0 && bx_[q * 4 + 2] == 0.0 && bx_[q * 4 + 3] == 0.0) continue;
                    if (!lq_rendered(q)) continue;
                    if (fabs(bx_[q * 4] - b_->x) > 0.01 || fabs(bx_[q * 4 + 1] - b_->y) > 0.01 || fabs(bx_[q * 4 + 2] - b_->width) > 0.01 || fabs(bx_[q * 4 + 3] - b_->height) > 0.01) {
                        if (bad_++ < 4) {
                            HtmlNode *n_ = css_layout_box_node(&g_lq_layout, q);
                            fprintf(stderr, "[park-verify] box %d <%s> kept %.2f,%.2f %.2fx%.2f, laid out %.2f,%.2f %.2fx%.2f\n", q, n_ && n_->tag_name ? n_->tag_name : "?",
                                    bx_[q * 4], bx_[q * 4 + 1], bx_[q * 4 + 2], bx_[q * 4 + 3], b_->x, b_->y, b_->width, b_->height);
                        }
                    }
                }
                fprintf(stderr, "[park-verify] %d of %d boxes differ\n", bad_, nb_);
                free(bx_);
            }
        }
        /* (only repainting changes since, a script's tween of opacity, color or transform: those boxes'
         * styles made again in place, no layout (css_layout_paint_only); github.com's observers and style
         * reads laid the page out again at each step of its hero's animation) */
        else if (!g_lq_shared && !lq_fresh && !relayout && !unparked && css_layout_paint_only(&g_lq_layout, doc, vw, vh)) {
            g_lq_valid = true;
            /* (CYBER_PO_VERIFY=1: laid out in full after, each box's place compared with what paint-only left) */
            static int pov_ = -1;
            if (pov_ < 0) pov_ = cyber_getenv("CYBER_PO_VERIFY") ? 1 : 0;
            int nb_ = g_lq_layout.tree.count;
            double *bx_ = pov_ && nb_ > 0 ? (double *)malloc((size_t)nb_ * 4 * sizeof(double)) : NULL;
            if (bx_) {
                for (int q = 0; q < nb_; q++) { const LayoutBox *b_ = &g_lq_layout.boxes[q]; bx_[q * 4] = b_->x; bx_[q * 4 + 1] = b_->y; bx_[q * 4 + 2] = b_->width; bx_[q * 4 + 3] = b_->height; }
                g_lq_valid = css_layout_run(&g_lq_layout, doc, NULL, vw, vh);
                int bad_ = 0;
                if (g_lq_layout.tree.count != nb_) fprintf(stderr, "[po-verify] box count %d -> %d\n", nb_, g_lq_layout.tree.count);
                else for (int q = 0; q < nb_; q++) {
                    const LayoutBox *b_ = &g_lq_layout.boxes[q];
                    if (b_->width == 0.0 && b_->height == 0.0 && bx_[q * 4 + 2] == 0.0 && bx_[q * 4 + 3] == 0.0) continue;   /* (empty: hidden SVGs' places drift each layout) */
                    if (!lq_rendered(q)) continue;   /* (unrendered: the same) */
                    if (fabs(bx_[q * 4] - b_->x) > 0.01 || fabs(bx_[q * 4 + 1] - b_->y) > 0.01 || fabs(bx_[q * 4 + 2] - b_->width) > 0.01 || fabs(bx_[q * 4 + 3] - b_->height) > 0.01) {
                        if (bad_++ < 4) {
                            HtmlNode *n_ = css_layout_box_node(&g_lq_layout, q);
                            fprintf(stderr, "[po-verify] box %d <%s> %.2f,%.2f %.2fx%.2f, laid out %.2f,%.2f %.2fx%.2f\n", q, n_ && n_->tag_name ? n_->tag_name : "?",
                                    bx_[q * 4], bx_[q * 4 + 1], bx_[q * 4 + 2], bx_[q * 4 + 3], b_->x, b_->y, b_->width, b_->height);
                        }
                    }
                }
                fprintf(stderr, "[po-verify] %d of %d boxes differ\n", bad_, nb_);
                free(bx_);
                if (g_lq_valid) css_layout_paint_only_note(&g_lq_layout);
            }
        }
        else {
            /* (CYBER_LQ_PHASES=n: forced layouts' phase medians, printed each n of them) */
            static int lqph_ = -1, lqph_n_;
            if (lqph_ < 0) { const char *e_ = cyber_getenv("CYBER_LQ_PHASES"); lqph_ = e_ ? atoi(e_) : 0; }
            extern void css_layout_bench_record(bool on);
            extern void css_layout_bench_report(const char *label);
            if (lqph_ > 0) css_layout_bench_record(true);
            g_lq_valid = css_layout_run(&g_lq_layout, doc, NULL, vw, vh);
            if (lqph_ > 0) {
                css_layout_bench_record(false);
                if (++lqph_n_ >= lqph_) { css_layout_bench_report("lq"); lqph_n_ = 0; }
            }
            if (g_lq_valid) css_layout_paint_only_note(&g_lq_layout);
            if (g_lq_shared) page_shared_note(2, doc, vw, vh);
        }
        if (g_lq_shared) {
            g_lq_layout.serial = serial_was;
            g_lq_layout.js_ctx = js_was ? js_was : ctx;
            css_layout_comp_target(comp_was);
        }
        extern uint64_t page_dom_version(void);
        extern uint64_t g_frame_dup_last_version;
        g_lq_dup_last_version = page_dom_version();
        if (cyber_getenv("CYBER_DUP_LOG"))
            fprintf(stderr, "[dup] forced layout at version %llu (frame's last %llu%s), %.0fx%.0f, %.1f ms\n",
                    (unsigned long long)g_lq_dup_last_version, (unsigned long long)g_frame_dup_last_version,
                    g_lq_dup_last_version == g_frame_dup_last_version ? ": the same DOM" : "", vw, vh, (double)(gc_os_now_ns() - t0_) / 1e6);
    }
    g_lq_ndirty = 0;
    g_lq_nanchor = 0; g_lq_sheet_keyed = false;
    g_lq_anchor_ver++;
    g_lq_mark_stale = true;
    if (g_lq_valid) {
        g_lq_key = key;
        if (doc) {
            if (full) lq_note_full_check(now);
            else lq_cheap_key(g_lq_cheap);
        }
        lq_map_slots();
        lq_anchors_apply(ctx);
        if (asked_had) {
            int ni = lq_box_index(g_lq_who);
            const LayoutBox *nb = ni >= 0 && lq_rendered(ni) ? &g_lq_layout.boxes[ni] : NULL;
            bool same = nb && fabs(nb->x - asked_was.x) < 0.01 && fabs(nb->y - asked_was.y) < 0.01 &&
                        fabs(nb->width - asked_was.width) < 0.01 && fabs(nb->height - asked_was.height) < 0.01;
            fprintf(stderr, "[LQ] asked box %s\n", same ? "same" : "changed");
        }
        g_lq_change_pos = html_mirror_change_seq();
        g_lq_relayouts = g_dom_relayout_requests;
        g_lq_cssom = g_dom_cssom_relayouts;
        g_lq_cssom_inert = g_dom_cssom_inert;
        g_lq_img_gen = img_gen;
        g_lq_maps_gen = css_layout_maps_gen();
        g_lq_anim_frame = g_anim_frame;
        g_lq_anim_rows = anim_rows_gen();
        g_lq_anim_rows_place = anim_rows_place_gen();
        g_lq_anim_rows_layout = anim_rows_layout_gen();
        g_lq_change_pos0 = g_lq_change_pos;
    } else {
        lq_free();
        g_lq_key = 0;
    }
    g_lq_layouts++;
    uint64_t took = gc_os_now_ns() / 1000 - t0;
    g_lq_layout_us += took;
    g_lq_layout_cpu_us += platform_thread_cpu_us() - c0;
    if (g_lq_log) {
        extern void css_layout_flow_stats(uint64_t *sub, uint64_t *box);
        static uint64_t ws_, wb_;
        uint64_t sub_ = 0, box_ = 0;
        css_layout_flow_stats(&sub_, &box_);
        fprintf(stderr, "[LQ] forced layout %llu took %.2f ms%s (%d boxes; %llu subtrees of %llu boxes reused)\n", (unsigned long long)g_lq_layouts,
                (double)took / 1000.0, g_lq_layout.style_all ? " (all restyled)" : "", g_lq_layout.tree.count,
                (unsigned long long)(sub_ - ws_), (unsigned long long)(box_ - wb_));
        ws_ = sub_; wb_ = box_;
    }
    g_lq_running = false;
    {
        extern void computed_style_after_restyle(JSContextHandle ctx);
        computed_style_after_restyle(ctx);
    }
    return g_lq_valid;
}

void layout_api_update(JSContextHandle ctx)
{
    lq_ensure(ctx);
}

/* The layout current for the boxes' sizes only (resize observers): an
 * animation of what only paints (a transform, opacity) changes none. */
void layout_api_update_sizes(JSContextHandle ctx)
{
    LqAsk was = g_lq_ask;
    g_lq_ask = LQ_ASK_SIZE;
    lq_ensure(ctx);
    g_lq_ask = was;
}

/* Lays out even if what changed moves no box: this is the document's only
 * layout (a frame's), and what it does besides, starting an animation, is
 * wanted. */
void layout_api_run(JSContextHandle ctx)
{
    g_lq_run_anyway = true;
    lq_ensure(ctx);
    g_lq_run_anyway = false;
}

/* Layout box index of a store element, or -1. */
static int lq_box_index(NodeId id)
{
    if (!id || dom_kind(id) != DOM_K_ELEMENT) return -1;
    uint32_t slot = dom_slot(id);
    if (slot >= g_lq_slot_cap || g_lq_id_of_slot[slot] != id) return -1;
    return g_lq_box_of_slot[slot] - 1;
}

/* A box is rendered when neither it nor an ancestor is display:none. */
static bool lq_rendered(int idx)
{
    for (int i = idx; i >= 0; i = g_lq_layout.tree.nodes[i].parent_idx)
        if (g_lq_layout.boxes[i].s->display == CSS_DISPLAY_NONE) return false;
    return idx >= 0;
}

/* Rendered box index for a JS element (laying out if needed), or -1. */
static int lq_query(JSContextHandle ctx, GCValue element)
{
    g_lq_queries++;
    NodeId id = dom_node_of(element);
    if (!id || dom_kind(id) != DOM_K_ELEMENT) return -1;
    g_lq_who = id;
    g_lq_none_hit = false;
    bool ok = lq_ensure(ctx);
    g_lq_who = 0;
    g_lq_none_last = g_lq_none_hit;
    if (!ok || g_lq_none_hit) { g_lq_none_hit = false; return -1; }
    int idx = lq_box_index(id);
    return lq_rendered(idx) ? idx : -1;
}

bool layout_query_font_size(JSContextHandle ctx, GCValue element, double *px)
{
    *px = 0.0;
    NodeId id = dom_node_of(element);
    g_lq_who = id;
    g_lq_ask = LQ_ASK_STYLE;
    bool ok = id && lq_ensure(ctx);
    g_lq_ask = LQ_ASK_POS;
    g_lq_who = 0;
    if (!ok) return false;
    int idx = lq_box_index(id);
    if ((idx >= 0 && (g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED)) || (idx < 0 && lq_hidden_holder(id) >= 0)) {
        /* Inside a display:none subtree, which layouts do not style (or leave
         * out): lay out again styling everything. */
        layout_api_invalidate();
        g_lq_style_all = true;
        if (g_lq_log) fprintf(stderr, "[LQ] font size of a hidden element: all restyled\n");
        g_lq_who = id;
        g_lq_ask = LQ_ASK_STYLE;
        ok = lq_ensure(ctx);
        g_lq_ask = LQ_ASK_POS;
        g_lq_who = 0;
        if (!ok) return false;
        idx = lq_box_index(id);
    }
    if (idx < 0 || g_lq_layout.boxes[idx].s->font_size <= 0.0) return false;
    *px = g_lq_layout.boxes[idx].s->font_size;
    return true;
}

/* The cached layout, current for a style query about id (no layout styling
 * display:none subtrees: an element there is matched on its own). */
static bool lq_style_ready(JSContextHandle ctx, NodeId id)
{
    if (!id) return false;
    extern void dom_validity_refresh(void);
    extern bool g_css_saw_validity;
    extern uint64_t dom_change_stamp(void);
    bool saw = g_css_saw_validity;
    /* (validity asks script about every form control: only again when something could have changed it,
       which a DOM change, a value or state set, or setCustomValidity all bump) */
    static uint64_t validity_stamp = (uint64_t)-1;
    uint64_t stamp = dom_change_stamp();
    if (stamp != validity_stamp) {
        dom_validity_refresh();
        validity_stamp = dom_change_stamp();
    }
    g_lq_who = id;
    g_lq_ask = LQ_ASK_STYLE;
    bool ok = lq_ensure(ctx);
    /* (style that first asked about validity while being parsed: again, with it) */
    if (ok && !saw && g_css_saw_validity) { dom_validity_refresh(); g_dom_relayout_requests++; ok = lq_ensure(ctx); }
    g_lq_ask = LQ_ASK_POS;
    g_lq_who = 0;
    return ok;
}

/* The layout current for element's style (its sheets and style attributes parsed). */
bool layout_query_style_ready(JSContextHandle ctx, GCValue element) { return lq_style_ready(ctx, dom_node_of(element)); }

/* The nearest styled box at or above id's place in the layout, or -1. */
static int lq_styled_holder(NodeId id)
{
    bool inside;
    int h = lq_box_or_holder(id, &inside);
    while (h >= 0 && (g_lq_layout.boxes[h].flags & LAYOUT_STYLE_SKIPPED)) h = g_lq_layout.tree.nodes[h].parent_idx;
    return h;
}

/* Highlight pseudo-elements by name, as codes 20 and up. */
static char *g_hl_names[64];
static int g_hl_n;
int layout_highlight_code(const char *name)
{
    for (int i = 0; i < g_hl_n; i++) if (!strcmp(g_hl_names[i], name)) return 20 + i;
    if (g_hl_n >= 64) return 0;
    g_hl_names[g_hl_n] = strdup(name);
    return 20 + g_hl_n++;
}

/* An unregistered custom property's value as read from element: its random() drawn for that name. */
char *layout_query_custom_resolve(JSContextHandle ctx, GCValue element, const char *name, const char *value)
{
    NodeId id = dom_node_of(element);
    if (!lq_style_ready(ctx, id)) return NULL;
    int idx = lq_box_index(id);
    return idx < 0 ? NULL : css_layout_pseudo_resolve(&g_lq_layout, idx, name, value);
}

bool layout_query_pseudo_cascade(JSContextHandle ctx, GCValue element, int ps, LayoutCascadeFn fn, void *ud)
{
    NodeId id = dom_node_of(element);
    if (!lq_style_ready(ctx, id)) return false;
    if (ps >= 20 && ps - 20 < g_hl_n) {
        int dom = g_lq_doc ? html_mirror_index_of(g_lq_doc, id) : -1;
        return css_layout_highlight_cascade(&g_lq_layout, dom, g_hl_names[ps - 20], fn, ud);
    }
    int idx = lq_box_index(id);
    if (idx < 0) return true;
    for (int pass = 0; pass < 2; pass++) {
        /* (::scroll-marker's :target-current ones, when it is) */
        int side = pass ? ps + 1 : ps;
        if (pass && !(ps == 6 && (g_dom.state[dom_slot(id)] & DOM_ST_TARGET_CURRENT))) break;
        const CssDeclaration *const *ds = NULL;
        int n = css_layout_pseudo_decls(&g_lq_layout, idx, side, &ds);
        for (int d = 0; d < n; d++) {
            if (!ds[d]->property || !ds[d]->value) continue;
            /* (as the element has what its values depend on) */
            char *rv = ds[d]->property[0] == '-' && ds[d]->property[1] == '-' ? NULL : css_layout_pseudo_resolve(&g_lq_layout, idx, ds[d]->property, ds[d]->value);
            fn(ud, ds[d]->property, rv ? rv : ds[d]->value, ds[d]->important);
            free(rv);
        }
        /* (its content: kept apart from the rest, the winner already; "" is the box a rule makes without one) */
        if (!pass && (side == 1 || side == 2)) {
            const char *ct = css_layout_pseudo_content(&g_lq_layout, idx, side);
            if (ct && ct[0]) {
                char *rv = css_layout_pseudo_resolve(&g_lq_layout, idx, "content", ct);
                fn(ud, "content", rv ? rv : ct, false);
                free(rv);
            }
        }
    }
    /* (its Web Animations' values, web_animations.js applyPseudoBox via __cyberAnimStyle: over its rules, whether or not
     * it has a box) */
    if (ps >= 1 && ps <= 3) {
        extern const char *anim_api_web_style(uint32_t el);
        const char *wa = anim_api_web_style(id | (ps == 1 ? 0x40000000u : ps == 2 ? 0x20000000u : 0x10000000u));
        if (wa && wa[0]) {
            char *copy = strdup(wa), *next = copy;
            while (next && *next) {
                char *decl = next, *semi = strchr(next, ';');
                if (semi) { *semi = 0; next = semi + 1; } else next = NULL;
                char *colon = strchr(decl, ':');
                if (!colon) continue;
                *colon = 0;
                char *name = decl, *val = colon + 1;
                while (*name == ' ') name++;
                while (*val == ' ') val++;
                size_t nl = strlen(name), vl = strlen(val);
                while (nl && name[nl - 1] == ' ') name[--nl] = 0;
                while (vl && val[vl - 1] == ' ') val[--vl] = 0;
                if (nl && vl) fn(ud, name, val, false);
            }
            free(copy);
        }
    }
    return true;
}

bool layout_query_cascade(JSContextHandle ctx, GCValue element, LayoutCascadeFn fn, void *ud, LayoutQueryUsed *used)
{
    memset(used, 0, sizeof(*used));
    NodeId id = dom_node_of(element);
    if (!lq_style_ready(ctx, id)) return false;
    int idx = lq_box_index(id);
    if (idx < 0 || (g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED)) {
        /* No styled box (inside a display:none subtree): its declarations,
         * matched on their own; font size and custom properties from the
         * nearest styled ancestor. */
        int holder = lq_styled_holder(id);
        int dom = g_lq_doc ? html_mirror_index_of(g_lq_doc, id) : -1;
        if (holder < 0 || dom < 0) return false;
        used->font_size = 0;    /* (computed from its declarations) */
        used->display = css_layout_tag_display(dom_tag_name(id));
        return css_layout_dom_cascade(&g_lq_layout, dom, holder, fn, ud);
    }
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    double uz = b->s->zoom > 0.0f ? (double)b->s->zoom : 1.0;
    used->writing_mode = b->s->writing_mode;
    used->rtl = b->s->direction == 1;
    used->font_size = b->s->font_size / uz;
    static const char *const roles[] = { NULL, "table", "table-row-group", "table-row", "table-cell", "table-caption", "table-column" };
    switch (b->s->display) {
    case CSS_DISPLAY_BLOCK: used->display = b->s->table_role > 0 && b->s->table_role < 7 ? (b->s->table_role == 1 && b->s->inline_level ? "inline-table" : roles[b->s->table_role]) : "block"; break;   /* (a table part: its role) */
    case CSS_DISPLAY_INLINE_BLOCK: used->display = b->s->table_role == 1 ? "inline-table" : "inline-block"; break;
    case CSS_DISPLAY_FLEX: used->display = "flex"; break;
    case CSS_DISPLAY_GRID: used->display = "grid"; break;
    case CSS_DISPLAY_NONE: used->display = "none"; break;
    case CSS_DISPLAY_LIST_ITEM: used->display = "list-item"; break;
    case CSS_DISPLAY_OTHER:
        used->display = b->s->table_role > 0 && b->s->table_role < 7 ? roles[b->s->table_role] : "inline";
        break;
    default: used->display = "inline"; break;
    }
    used->rendered = lq_rendered(idx) && !(b->flags & LAYOUT_STYLE_SKIPPED) && b->s->display != CSS_DISPLAY_NONE;
    if (used->rendered) {
        used->content_width = b->content_width / uz;
        used->content_height = b->content_height / uz;
        double m[4] = { b->margin_top / uz, b->margin_right / uz, b->margin_bottom / uz, b->margin_left / uz };
        /* (auto margins of a flex or grid container's only item: the room they took) */
        int pi = g_lq_layout.tree.nodes[idx].parent_idx;
        if (b->s->margin_auto && pi >= 0 && (g_lq_layout.boxes[pi].s->display == CSS_DISPLAY_FLEX || g_lq_layout.boxes[pi].s->display == CSS_DISPLAY_GRID)) {
            int others = 0;
            for (int c = g_lq_layout.tree.nodes[pi].first_child_idx; c >= 0; c = g_lq_layout.tree.nodes[c].next_sibling_idx) {
                const HtmlNode *tn_ = css_layout_box_node(&g_lq_layout, c);
                if (tn_ && tn_->type == HTML_NODE_TEXT) {   /* (whitespace alone: no item) */
                    bool ws_ = true;
                    for (uint32_t q = 0; q < tn_->text_len && ws_; q++) ws_ = strchr(" \t\n\r\f", tn_->text_content[q]) != NULL;
                    if (ws_) continue;
                }
                if (c != idx && g_lq_layout.boxes[c].s->display != CSS_DISPLAY_NONE && g_lq_layout.boxes[c].s->display != CSS_DISPLAY_INLINE && g_lq_layout.boxes[c].s->position != CSS_POSITION_ABSOLUTE &&
                    g_lq_layout.boxes[c].s->position != CSS_POSITION_FIXED && g_lq_layout.tree.nodes[c].dom_node_idx < LAYOUT_PSEUDO_DOM0) others++;
            }
            if (!others) {
                const LayoutBox *P = &g_lq_layout.boxes[pi];
                double cx = P->x + P->s->border_left + P->padding_left, cy = P->y + P->s->border_top + P->padding_top;
                if (b->s->margin_auto & 1) m[0] = (b->y - cy) / uz;
                if (b->s->margin_auto & 2) m[1] = (cx + P->content_width - b->x - b->width) / uz;
                if (b->s->margin_auto & 4) m[2] = (cy + P->content_height - b->y - b->height) / uz;
                if (b->s->margin_auto & 8) m[3] = (b->x - cx) / uz;
            }
        }
        double p[4] = { b->padding_top / uz, b->padding_right / uz, b->padding_bottom / uz, b->padding_left / uz };
        double r[4] = { b->s->border_top / uz, b->s->border_right / uz, b->s->border_bottom / uz, b->s->border_left / uz };
        memcpy(used->margin, m, sizeof m);
        memcpy(used->padding, p, sizeof p);
        memcpy(used->border, r, sizeof r);
    }
    if (!fn) return true;   /* (the used values alone: the declarations as last taken, layout_query_style_key) */
    return css_layout_element_cascade(&g_lq_layout, idx, fn, ud);
}

/* What element's cascaded declarations come of, as a key (0: none to keep by): its box's style, contents and
 * all, its custom properties, the rules' generation, its attributes and states.  The same key, the same
 * declarations: a computed-style snapshot taken again keeps them (computed_style.c refresh) */
uint64_t layout_query_style_key(JSContextHandle ctx, GCValue element)
{
    NodeId id = dom_node_of(element);
    if (!id || !lq_style_ready(ctx, id)) return 0;
    int idx = lq_box_index(id);
    if (idx < 0 || (g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED) || !g_lq_layout.boxes[idx].s) return 0;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    uint64_t h = 1469598103934665603ull;
#define SK_MIX(p_, n_) do { const unsigned char *q_ = (const unsigned char *)(p_); for (size_t k_ = 0; k_ < (size_t)(n_); k_++) h = (h ^ q_[k_]) * 1099511628211ull; } while (0)
    const void *sp = b->s;
    SK_MIX(&sp, sizeof sp);
    SK_MIX(b->s, sizeof(LayoutStyle));
    const void *cp = g_lq_layout.custom_props && idx < g_lq_layout.tree.count ? (const void *)g_lq_layout.custom_props[idx] : NULL;
    SK_MIX(&cp, sizeof cp);
    SK_MIX(&g_lq_layout.style_gen, sizeof g_lq_layout.style_gen);
    SK_MIX(&g_lq_maps_gen, sizeof g_lq_maps_gen);
    const void *dp = g_lq_doc;
    SK_MIX(&dp, sizeof dp);
    uint32_t st = dom_element_state(id);
    SK_MIX(&st, sizeof st);
    int na = dom_attr_count(id);
    for (int i = 0; i < na; i++) {
        const DomAttr *a = dom_attr_at(id, i);
        if (!a) continue;
        SK_MIX(&a->name, sizeof a->name);
        if (a->value.s) SK_MIX(a->value.s, a->value.len);
        h = (h ^ 0xffu) * 1099511628211ull;
    }
#undef SK_MIX
    return h ? h : 1;
}

char *layout_query_custom(JSContextHandle ctx, GCValue element, const char *name)
{
    NodeId id = dom_node_of(element);
    if (!lq_style_ready(ctx, id)) return NULL;
    /* (inside a display:none subtree: the nearest styled ancestor's) */
    int idx = lq_styled_holder(id);
    const char *v = idx >= 0 ? css_layout_element_custom(&g_lq_layout, idx, name) : NULL;
    return v ? strdup(v) : NULL;
}

static bool is_tag(NodeId id, const char *tag);
static bool is_root_element(NodeId id);

/* Where sticky box a is pushed to by what scrolls it (CSS Position 3 §3.4):
 * kept its insets inside the scrollport, and inside its containing block. */
static void lq_sticky_one(int a, double *ox, double *oy)
{
    *ox = *oy = 0.0;
    const LayoutBox *b = &g_lq_layout.boxes[a];
    unsigned sides = b->s->positioned_sides;
    if (!sides) return;
    int s = -1;
    for (int p = g_lq_layout.tree.nodes[a].parent_idx; p >= 0; p = g_lq_layout.tree.nodes[p].parent_idx) {
        if (!g_lq_layout.boxes[p].s->overflow) continue;
        /* (the box's element by the ids kept with the layout: a box's node index
         * may be stale after a bounded relayout) */
        const HtmlNode *hn = css_layout_box_node(&g_lq_layout, p);
        NodeId pid = g_lq_pos_ok && g_lq_ids[p] ? g_lq_ids[p] : hn && hn->type == HTML_NODE_ELEMENT ? hn->store_id : DOM_NULL;
        if (pid && (is_root_element(pid) || is_tag(pid, "body"))) break;
        s = p;
        break;
    }
    double vx0, vy0, vw, vh;
    float sx = 0.0f, sy = 0.0f;
    if (s >= 0) {
        const LayoutBox *S = &g_lq_layout.boxes[s];
        const HtmlNode *hn = css_layout_box_node(&g_lq_layout, s);
        NodeId sid = g_lq_pos_ok && g_lq_ids[s] ? g_lq_ids[s] : hn ? hn->store_id : DOM_NULL;
        if (sid && g_dom_scrolls.n) dom_scroll_get(sid, &sx, &sy);
        vx0 = S->x + S->s->border_left + S->padding_left;
        vy0 = S->y + S->s->border_top + S->padding_top;
        vw = S->width - S->s->border_left - S->s->border_right - S->padding_left - S->padding_right;
        vh = S->height - S->s->border_top - S->s->border_bottom - S->padding_top - S->padding_bottom;
    } else {
        const HtmlNode *hn = css_layout_box_node(&g_lq_layout, a);
        if (hn && g_dom_scrolls.n) dom_scroll_get(dom_owner(hn->store_id), &sx, &sy);
        vx0 = 0.0; vy0 = 0.0; vw = g_lq_vw; vh = g_lq_vh;
    }
    vx0 += sx;
    vy0 += sy;
    int par = g_lq_layout.tree.nodes[a].parent_idx;
    if (par < 0) return;
    /* (a table part's containing block is the table: past its rows and groups) */
    if (b->s->table_role >= 2 && b->s->table_role <= 4)
        while (par >= 0 && g_lq_layout.boxes[par].s->table_role >= 2 && g_lq_layout.boxes[par].s->table_role <= 4 &&
               g_lq_layout.tree.nodes[par].parent_idx >= 0)
            par = g_lq_layout.tree.nodes[par].parent_idx;
    const LayoutBox *C = &g_lq_layout.boxes[par];
    double cx0 = C->x + C->s->border_left + C->padding_left, cy0 = C->y + C->s->border_top + C->padding_top;
    double cx1 = cx0 + C->content_width, cy1 = cy0 + C->content_height;
    double bx0 = b->x - b->margin_left, by0 = b->y - b->margin_top;
    double bx1 = b->x + b->width + b->margin_right, by1 = b->y + b->height + b->margin_bottom;
    double dy = 0.0, dx = 0.0;
    if (sides & LAYOUT_SIDE_TOP) {
        double want = vy0 + b->s->top - b->y;
        if (want > dy) { dy = want; if (by1 + dy > cy1) dy = cy1 - by1 > 0.0 ? cy1 - by1 : 0.0; }
    }
    if (sides & LAYOUT_SIDE_BOTTOM) {
        double want = vy0 + vh - b->s->bottom - (b->y + b->height);
        if (want < dy) { dy = want; if (by0 + dy < cy0) dy = cy0 - by0 < 0.0 ? cy0 - by0 : 0.0; }
    }
    if (sides & LAYOUT_SIDE_LEFT) {
        double want = vx0 + b->s->left - b->x;
        if (want > dx) { dx = want; if (bx1 + dx > cx1) dx = cx1 - bx1 > 0.0 ? cx1 - bx1 : 0.0; }
    }
    if (sides & LAYOUT_SIDE_RIGHT) {
        double want = vx0 + vw - b->s->right - (b->x + b->width);
        if (want < dx) { dx = want; if (bx0 + dx < cx0) dx = cx0 - bx0 < 0.0 ? cx0 - bx0 : 0.0; }
    }
    *ox = dx;
    *oy = dy;
}

/* All the sticky boxes from idx up: how far they carry it. */
static void lq_sticky_shift(int idx, double *ox, double *oy)
{
    *ox = *oy = 0.0;
    for (int a = idx; a >= 0; a = g_lq_layout.tree.nodes[a].parent_idx) {
        if (g_lq_layout.boxes[a].s->position != CSS_POSITION_STICKY) continue;
        double dx, dy;
        lq_sticky_one(a, &dx, &dy);
        *ox += dx;
        *oy += dy;
    }
}

/* From page to client coordinates: what's scrolled above box idx, the viewport too. */
static void lq_client_shift(NodeId id, int idx, double *dx, double *dy)
{
    bool fixed;
    css_layout_box_scrolled(&g_lq_layout, idx, dx, dy, &fixed);
    float vx, vy;
    if (g_dom_scrolls.n && !fixed && dom_scroll_get(dom_owner(id), &vx, &vy)) {
        *dx += vx;
        *dy += vy;
    }
    /* (sticky ones above it: where scrolling has pushed them) */
    double sx, sy;
    lq_sticky_shift(idx, &sx, &sy);
    *dx -= sx;
    *dy -= sy;
}

static bool is_tag(NodeId id, const char *tag);
static bool is_root_element(NodeId id);

int layout_query_clip_rects(JSContextHandle ctx, GCValue element, uint32_t stop, double (*out)[4], int cap)
{
    int idx = lq_query(ctx, element);
    if (idx < 0) return 0;
    int n = 0, cur = idx;
    for (int p = g_lq_layout.tree.nodes[idx].parent_idx; p >= 0 && n < cap; p = g_lq_layout.tree.nodes[p].parent_idx) {
        const LayoutBox *c = &g_lq_layout.boxes[cur], *b = &g_lq_layout.boxes[p];
        const HtmlNode *hn = css_layout_box_node(&g_lq_layout, p);
        NodeId id = hn && hn->type == HTML_NODE_ELEMENT ? hn->store_id : DOM_NULL;
        if (stop && id == stop) break;
        /* (fixed: the viewport's; absolute: only from its containing block out) */
        if (c->s->position == CSS_POSITION_FIXED) break;
        if (c->s->position == CSS_POSITION_ABSOLUTE && b->s->position == CSS_POSITION_STATIC) continue;
        cur = p;
        if (!id || !b->s->overflow || is_root_element(id) || is_tag(id, "body")) continue;
        double dx, dy, m = b->s->overflow_clip ? b->s->overflow_clip_margin : 0.0;
        /* (client coordinates, as layout_query_element_box gives the target's: the shift taken off, not added;
         * added, a clipped target scrolled into view was measured against clips twice the scroll away) */
        lq_client_shift(id, p, &dx, &dy);
        out[n][0] = b->x - dx + b->s->border_left - m;
        out[n][1] = b->y - dy + b->s->border_top - m;
        out[n][2] = b->x - dx + b->width - b->s->border_right + m;
        out[n][3] = b->y - dy + b->height - b->s->border_bottom + m;
        n++;
    }
    return n;
}

/* (a box inside multicol containers: moved to the column it is painted in; one cut across columns, the bounds of its pieces) */
static void lq_column_place(int idx, double *x, double *y, double *w, double *h)
{
    for (int a = g_lq_layout.tree.nodes[idx].parent_idx; a >= 0; a = g_lq_layout.tree.nodes[a].parent_idx) {
        const LayoutBox *m = &g_lq_layout.boxes[a];
        if (m->mc_n <= 0 || m->mc_vert || m->s->writing_mode != 0 || m->mc_nseg > 0 || m->mc_rgap >= 0.0f || m->mc_h <= 0.0f) continue;
        double top = m->y + m->s->border_top + m->padding_top, H = m->mc_h, step = (double)m->mc_w + m->mc_gap;
        int used = m->mc_used > m->mc_n ? m->mc_used : m->mc_n;
        double o0 = *y - top, o1 = *y + *h - top;
        if (o0 < 0.0) continue;
        int c0 = (int)floor(o0 / H), c1 = (int)floor((o1 - 0.01) / H);
        if (c0 >= used) c0 = used - 1;
        if (c1 >= used) c1 = used - 1;
        if (c1 < c0) c1 = c0;
        double dir = m->s->direction == 1 ? -1.0 : 1.0;
        if (c1 == c0) { *x += dir * c0 * step; *y -= c0 * H; continue; }
        if (c1 != c0) continue;   /* (cut across columns: as laid out, which what treats fragmented boxes apart relies on) */
        /* (cut: from its first piece's top in the first column to its last piece's bottom, across) */
        double xa = *x + dir * c0 * step, xb = *x + dir * c1 * step;
        double ya = *y - c0 * H, yb = *y + *h - c1 * H;
        double lx = xa < xb ? xa : xb, rx = (xa < xb ? xb : xa) + *w;
        double ty = ya < top ? ya : top, by = top + H > yb ? top + H : yb;
        *x = lx; *w = rx - lx; *y = ty; *h = by - ty;
    }
}

bool layout_query_element_box(JSContextHandle ctx, GCValue element, LayoutQueryBox *out)
{
    memset(out, 0, sizeof(*out));
    int idx = lq_query(ctx, element);
    if (idx < 0) return false;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    out->x = b->x;
    out->y = b->y;
    out->width = b->width + (b->s->display == CSS_DISPLAY_INLINE ? b->ell_extra : 0.0f);   /* (as without text-overflow's cut) */
    out->height = b->height;
    out->border_top = b->s->border_top;
    out->border_right = b->s->border_right;
    out->border_bottom = b->s->border_bottom;
    out->border_left = b->s->border_left;
    out->inline_level = b->s->display == CSS_DISPLAY_INLINE;
    lq_column_place(idx, &out->x, &out->y, &out->width, &out->height);
    double tm[6];
    if (css_layout_box_map(&g_lq_layout, idx, -1, tm)) css_layout_map_bounds(tm, &out->x, &out->y, &out->width, &out->height);
    double dx, dy;
    lq_client_shift(dom_node_of(element), idx, &dx, &dy);
    out->x -= dx;
    out->y -= dy;
    return true;
}

int layout_query_client_rects(JSContextHandle ctx, GCValue element, double (*out)[4], int max)
{
    int idx = lq_query(ctx, element);
    int n = idx < 0 ? 0 : css_layout_client_rects(&g_lq_layout, idx, out, max);
    double tm[6];
    if (n && css_layout_box_map(&g_lq_layout, idx, -1, tm))
        for (int i = 0; i < n; i++) css_layout_map_bounds(tm, &out[i][0], &out[i][1], &out[i][2], &out[i][3]);
    if (n && g_dom_scrolls.n) {
        double dx, dy;
        lq_client_shift(dom_node_of(element), idx, &dx, &dy);
        for (int i = 0; i < n; i++) {
            out[i][0] -= dx;
            out[i][1] -= dy;
        }
    }
    return n;
}

/* The box of text node id, under its parent's. */
static int lq_text_box(int parent, NodeId id, int depth)
{
    for (int c = g_lq_layout.tree.nodes[parent].first_child_idx; c >= 0; c = g_lq_layout.tree.nodes[c].next_sibling_idx) {
        HtmlNode *n = css_layout_box_node(&g_lq_layout, c);
        if (n && n->type == HTML_NODE_TEXT && (NodeId)n->store_id == id) return c;
        /* (an anonymous box between them) */
        if (depth < 3 && (!n || n->type != HTML_NODE_ELEMENT)) {
            int r = lq_text_box(c, id, depth + 1);
            if (r >= 0) return r;
        }
    }
    return -1;
}

/* The rectangles of the bytes [a, b) of text node id, in client coordinates. */
int layout_query_text_rects(JSContextHandle ctx, uint32_t id, size_t a, size_t b, double (*out)[4], int max)
{
    NodeId parent = id ? dom_parent(id) : DOM_NULL;
    if (!parent || dom_kind(parent) != DOM_K_ELEMENT || !lq_ensure(ctx)) return 0;
    int pi = lq_box_index(parent);
    int idx = pi >= 0 ? lq_text_box(pi, id, 0) : -1;
    int n = idx < 0 ? 0 : css_layout_text_rects(&g_lq_layout, idx, a, b, out, max);
    if (n) {
        double dx, dy;
        lq_client_shift(parent, pi, &dx, &dy);
        for (int i = 0; i < n; i++) {
            out[i][0] -= dx;
            out[i][1] -= dy;
        }
    }
    return n;
}

static bool is_tag(NodeId id, const char *tag)
{
    return id && dom_kind(id) == DOM_K_ELEMENT && strcasecmp(dom_tag_name(id), tag) == 0;
}

static bool is_root_element(NodeId id)
{
    NodeId p = dom_parent(id);
    return p && dom_kind(p) == DOM_K_DOCUMENT;
}

/* offsetParent (CSSOM View §7): the nearest ancestor that is positioned, or a
 * td/th/table when the element itself is static, or body; none for the root,
 * body, fixed-position or unrendered elements. */
static NodeId lq_offset_parent(NodeId id, int idx)
{
    if (idx < 0 || is_root_element(id) || is_tag(id, "body")) return DOM_NULL;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    if (b->s->position == CSS_POSITION_FIXED) return DOM_NULL;
    bool self_static = b->s->position == CSS_POSITION_STATIC;
    for (NodeId a = dom_parent(id); a && dom_kind(a) == DOM_K_ELEMENT; a = dom_parent(a)) {
        if (is_tag(a, "body")) return a;
        int ai = lq_box_index(a);
        if (ai >= 0 && g_lq_layout.boxes[ai].s->position != CSS_POSITION_STATIC) return a;
        if (self_static && (is_tag(a, "td") || is_tag(a, "th") || is_tag(a, "table"))) return a;
    }
    return DOM_NULL;
}

static GCValue lq_int(JSContextHandle ctx, double v)
{
    if (!isfinite(v)) v = 0.0;
    return JS_NewInt32(ctx, (int32_t)lround(v));
}

enum { M_OFFSET_W, M_OFFSET_H, M_OFFSET_T, M_OFFSET_L,
       M_CLIENT_W, M_CLIENT_H, M_CLIENT_T, M_CLIENT_L,
       M_SCROLL_W, M_SCROLL_H };

/* Box idx's client size and scrollWidth / scrollHeight (the root's client box
 * is the viewport). */
static bool g_lq_to_left, g_lq_to_top;   /* (the box last sized scrolls to the negative side there) */
static void lq_scroll_size_in(LayoutContext *L, int idx, bool root, double *cw, double *ch, double *sw, double *sh);
static void lq_scroll_size(int idx, bool root, double *cw, double *ch, double *sw, double *sh)
{
    lq_scroll_size_in(&g_lq_layout, idx, root, cw, ch, sw, sh);
}
static void lq_scroll_size_in(LayoutContext *L, int idx, bool root, double *cw, double *ch, double *sw, double *sh)
{
    g_lq_to_left = g_lq_to_top = false;
    const LayoutBox *b = &L->boxes[idx];
    double left = b->x + b->s->border_left, top = b->y + b->s->border_top;
    *cw = root ? g_lq_vw : b->width - b->s->border_left - b->s->border_right;
    *ch = root ? g_lq_vh : b->height - b->s->border_top - b->s->border_bottom;
    double right = left + *cw, bottom = top + *ch;
    if (root && b->x + b->width > right) right = b->x + b->width;
    if (root && b->y + b->height > bottom) bottom = b->y + b->height;
    css_layout_extent(L, idx, &right, &bottom);
    *sw = right - left;
    *sh = bottom - top;
    /* (the scroll origin is where the flow starts: on the far side, the area
     * runs back from that side instead) */
    const LayoutStyle *s = b->s;
    bool vertical = s->writing_mode != 0, rtl = s->direction == 1, rl = s->writing_mode == 1 || s->writing_mode == 3;
    bool to_top = vertical && (s->writing_mode == 4 ? !rtl : rtl), to_left = (!vertical && rtl) || rl;
    if (root) to_top = false;   /* (the viewport: by the root's writing mode, its block start only) */
    if (root) to_left = rl;
    if (!root && s->display == CSS_DISPLAY_FLEX) {
        bool row = s->flex_direction == CSS_FLEX_DIRECTION_ROW || s->flex_direction == CSS_FLEX_DIRECTION_ROW_REVERSE;
        bool reverse = s->flex_direction == CSS_FLEX_DIRECTION_ROW_REVERSE || s->flex_direction == CSS_FLEX_DIRECTION_COLUMN_REVERSE;
        bool main_vertical = row == vertical;
        if (reverse) { if (main_vertical) to_top = !to_top; else to_left = !to_left; }
        if (s->flex_wrap == CSS_FLEX_WRAP_WRAP_REVERSE) { if (main_vertical) to_left = !to_left; else to_top = !to_top; }
    }
    g_lq_to_left = to_left;
    g_lq_to_top = to_top;
    if (to_left || to_top) {
        double l = left, t = top;
        css_layout_extent_start(L, idx, &l, &t);
        if (to_left) *sw = root ? *cw - (l < 0.0 ? l : 0.0) : left + *cw - l;   /* (the viewport: from its own right edge) */
        if (to_top) *sh = top + *ch - t;
    }
}

/* (the display its own declarations give an element, matched alone against the cached style set:
 * "none", or "" when anything else or not known) */
typedef struct { char v[24]; bool unknown; } LqDisp;
static void lq_disp_fn(void *ud, const char *prop, const char *value, bool important)
{
    (void)important;   /* (in cascade order: the last one holds) */
    LqDisp *d = (LqDisp *)ud;
    bool all = !strcasecmp(prop, "all");
    if (!all && strcasecmp(prop, "display")) return;
    if (all) { snprintf(d->v, sizeof d->v, "other"); return; }
    if (strstr(value, "var(") || strstr(value, "attr(")) { d->unknown = true; return; }
    while (*value == ' ') value++;
    size_t n = strlen(value);
    while (n && value[n - 1] == ' ') n--;
    d->unknown = false;
    snprintf(d->v, sizeof d->v, "%.*s", (int)(n < sizeof d->v - 1 ? n : sizeof d->v - 1), value);
}

/* (a size or position asked of an element that is display:none by its own rules now: 0, without laying
 * the page out.  apple.com/iphone set up a dozen hidden dialogs after load, reading each one's offsetWidth
 * after changing it: each read laid out 6,200 boxes, ~20 ms.  Asked from lq_ensure once the mirror is
 * current, when a layout was due only for changed regions: not with a stylesheet changed since the
 * cached layout, which the cached style set would not see.  CYBER_LQ_NONE_SKIP=0: never) */
static bool lq_none_at(NodeId id)
{
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_LQ_NONE_SKIP"); env = !(e && e[0] == '0'); }
    if (!env || !g_lq_valid || !g_lq_doc || !id || dom_kind(id) != DOM_K_ELEMENT || is_root_element(id)) return false;
    /* (hidden in the cached layout too, or not in it: one rendered there is answered by a layout, as before) */
    if (lq_box_index(id) >= 0 && lq_hidden(id) == 0) return false;
    const HtmlMirrorChange *ch = NULL;
    size_t n = 0;
    if (!html_mirror_changes(g_lq_doc, g_lq_change_pos0, &ch, &n)) return false;
    for (size_t i = 0; i < n; i++) if (ch[i].kind == HTML_MIRROR_SHEETS) return false;
    int dom = html_mirror_index_of(g_lq_doc, id);
    int holder = lq_styled_holder(id);
    if (dom < 0 || holder < 0) return false;
    LqDisp d;
    memset(&d, 0, sizeof d);
    if (!css_layout_dom_cascade(&g_lq_layout, dom, holder, lq_disp_fn, &d) || d.unknown) return false;
    return !strcasecmp(d.v, "none");
}

/* A size metric of box idx of layout L, unrounded (lq_metric's). */
static double lq_metric_value(LayoutContext *L, int idx, int which, NodeId id, bool root)
{
    const LayoutBox *b = &L->boxes[idx];
    double mz = b->s->zoom > 0.0f ? (double)b->s->zoom : 1.0;
    bool inl = b->s->display == CSS_DISPLAY_INLINE &&
               !(is_tag(id, "iframe") || is_tag(id, "img") || is_tag(id, "video") || is_tag(id, "canvas") ||
                 is_tag(id, "embed") || is_tag(id, "object"));
    switch (which) {
    case M_OFFSET_W: return (b->width + (inl ? b->ell_extra : 0.0f)) / mz;
    case M_OFFSET_H: return b->height / mz;
    case M_CLIENT_W: if (b->s->table_role == 1 && !inl) return b->width / mz;
                     return inl ? 0 : (b->width - b->s->border_left - b->s->border_right) / mz;
    case M_CLIENT_H: if (b->s->table_role == 1 && !inl) return b->height / mz;
                     return inl ? 0 : (b->height - b->s->border_top - b->s->border_bottom) / mz;
    case M_CLIENT_T: return inl || b->s->table_role == 1 ? 0 : b->s->border_top / mz;
    case M_CLIENT_L: return inl || b->s->table_role == 1 ? 0 : b->s->border_left / mz;
    case M_SCROLL_W:
    case M_SCROLL_H: {
        if (inl) return 0;
        double cw, ch, sw, sh;
        lq_scroll_size_in(L, idx, root, &cw, &ch, &sw, &sh);
        return (which == M_SCROLL_W ? sw : sh) / mz;
    }
    }
    return 0;
}

static GCValue lq_metric(JSContextHandle ctx, GCValue this_val, int which)
{
    NodeId id = dom_node_of(this_val);
    if (!id) return JS_ThrowTypeError(ctx, "Illegal invocation");
    g_lq_ask = which == M_SCROLL_W || which == M_SCROLL_H ? LQ_ASK_EXTENT :
               which == M_OFFSET_T || which == M_OFFSET_L ? LQ_ASK_POS : LQ_ASK_SIZE;
    {
        static int wo_env = -1;
        if (wo_env < 0) { const char *e = cyber_getenv("CYBER_LQ_WIDTH_ONLY"); wo_env = !(e && e[0] == '0'); }
        g_lq_width_only = false;
        if (wo_env && (which == M_OFFSET_W || which == M_CLIENT_W) && g_lq_valid) {
            int bi_ = lq_box_index(id);
            const LayoutStyle *s_ = bi_ >= 0 ? g_lq_layout.boxes[bi_].s : NULL;
            int oy_ = s_ ? (s_->ovf_axv ? s_->ovf_axv >> 4 : s_->overflow) : 2;
            /* (clientWidth less a vertical scrollbar, which a taller content may bring) */
            g_lq_width_only = s_ && (which == M_OFFSET_W || (oy_ != 2 && oy_ != 3));
        }
    }
    g_lq_none_ask = true;
    bool root = id && is_root_element(id);
    g_lq_sub_ask = !root && which != M_OFFSET_T && which != M_OFFSET_L;
    g_lq_sub_hit = false;
    int idx = lq_query(ctx, this_val);
    g_lq_sub_ask = false;
    g_lq_none_ask = false;
    g_lq_width_only = false;
    g_lq_ask = LQ_ASK_POS;
    LayoutContext *L = &g_lq_layout;
    if (g_lq_sub_hit) {
        g_lq_sub_hit = false;
        if (idx >= 0) { L = &g_lq_sub; idx = g_lq_sub_box; }
        static int sv_env = -1;
        if (sv_env < 0) sv_env = cyber_getenv("CYBER_LQ_SUB_VERIFY") ? 1 : 0;
        if (sv_env && idx >= 0) {
            /* (the same asked of a whole layout: the subtree's answer beside it) */
            double a_ = lq_metric_value(L, idx, which, id, root);
            int fi = lq_query(ctx, this_val);
            double b_ = fi >= 0 ? lq_metric_value(&g_lq_layout, fi, which, id, root) : -1.0;
            static uint64_t sv_n, sv_bad;
            sv_n++;
            if (fabs(a_ - b_) > 0.01) {
                sv_bad++;
                const char *idv_ = dom_get_attr_str(id, "id"), *cl_ = dom_get_attr_str(id, "class");
                fprintf(stderr, "[lq-sub-verify] metric %d of <%s#%s.%.40s>: subtree %.2f, whole %.2f (%llu of %llu differ)\n", which,
                        dom_tag_name(id), idv_ ? idv_ : "", cl_ ? cl_ : "", a_, b_, (unsigned long long)sv_bad, (unsigned long long)sv_n);
            } else if (sv_n % 50 == 0)
                fprintf(stderr, "[lq-sub-verify] %llu checks, %llu differ\n", (unsigned long long)sv_n, (unsigned long long)sv_bad);
            if (fi < 0) return JS_NewInt32(ctx, 0);
            return lq_int(ctx, b_);
        }
        if (idx >= 0) return lq_int(ctx, lq_metric_value(L, idx, which, id, root));
    }
    /* The root element's client box is the viewport. */
    if (root && (which == M_CLIENT_W || which == M_CLIENT_H)) {
        if (!g_lq_valid) return JS_NewInt32(ctx, 0);
        return lq_int(ctx, which == M_CLIENT_W ? g_lq_vw : g_lq_vh);
    }
    if (idx < 0) return JS_NewInt32(ctx, 0);
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    double mz = b->s->zoom > 0.0f ? (double)b->s->zoom : 1.0;
    /* (CSSOM View: "no CSS layout box or an inline box", which a replaced
     * element, inline or not, isn't) */
    bool inl = b->s->display == CSS_DISPLAY_INLINE &&
               !(is_tag(id, "iframe") || is_tag(id, "img") || is_tag(id, "video") || is_tag(id, "canvas") ||
                 is_tag(id, "embed") || is_tag(id, "object"));
    switch (which) {
    case M_OFFSET_W: return lq_int(ctx, (b->width + (inl ? b->ell_extra : 0.0f)) / mz);
    case M_OFFSET_H: return lq_int(ctx, b->height / mz);
    case M_OFFSET_T:
    case M_OFFSET_L: {
        NodeId op = lq_offset_parent(id, idx);
        double v = which == M_OFFSET_T ? b->y : b->x;
        {
            double sx, sy;
            lq_sticky_shift(idx, &sx, &sy);
            v += which == M_OFFSET_T ? sy : sx;
        }
        int pi = op ? lq_box_index(op) : -1;
        /* Relative to the offset parent's padding edge; to the initial
         * containing block when it is body or there is none. */
        if (pi >= 0 && !is_tag(op, "body")) {
            const LayoutBox *pb = &g_lq_layout.boxes[pi];
            v -= which == M_OFFSET_T ? pb->y + pb->s->border_top : pb->x + pb->s->border_left;
        }
        return lq_int(ctx, v / mz);
    }
    /* (a table's principal box is its wrapper, which has no borders: its client box is the whole) */
    case M_CLIENT_W: if (b->s->table_role == 1 && !inl) return lq_int(ctx, b->width / mz);
                     return lq_int(ctx, inl ? 0 : (b->width - b->s->border_left - b->s->border_right) / mz);
    case M_CLIENT_H: if (b->s->table_role == 1 && !inl) return lq_int(ctx, b->height / mz);
                     return lq_int(ctx, inl ? 0 : (b->height - b->s->border_top - b->s->border_bottom) / mz);
    case M_CLIENT_T: return lq_int(ctx, inl || b->s->table_role == 1 ? 0 : b->s->border_top / mz);
    case M_CLIENT_L: return lq_int(ctx, inl || b->s->table_role == 1 ? 0 : b->s->border_left / mz);
    case M_SCROLL_W:
    case M_SCROLL_H: {
        if (inl) return JS_NewInt32(ctx, 0);
        double cw, ch, sw, sh;
        lq_scroll_size(idx, root, &cw, &ch, &sw, &sh);
        return lq_int(ctx, (which == M_SCROLL_W ? sw : sh) / mz);
    }
    }
    return JS_NewInt32(ctx, 0);
}

#define LQ_GETTER(fn, which) \
    static GCValue fn(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) \
    { (void)argc; (void)argv; return lq_metric(ctx, this_val, which); }
LQ_GETTER(js_offset_width, M_OFFSET_W)
LQ_GETTER(js_offset_height, M_OFFSET_H)
LQ_GETTER(js_offset_top, M_OFFSET_T)
LQ_GETTER(js_offset_left, M_OFFSET_L)
LQ_GETTER(js_client_width, M_CLIENT_W)
LQ_GETTER(js_client_height, M_CLIENT_H)
LQ_GETTER(js_client_top, M_CLIENT_T)
LQ_GETTER(js_client_left, M_CLIENT_L)
/* __cyberBoxMap(el): [a,b,c,d,e,f, x,y,w,h]: its border box as laid out, and what takes
 * that to the viewport; null without a box. */
static GCValue js_box_map(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    int idx = lq_query(ctx, argv[0]);
    if (idx < 0) return JS_NULL;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    double m[6], dx, dy;
    css_layout_box_map(&g_lq_layout, idx, -1, m);
    lq_client_shift(dom_node_of(argv[0]), idx, &dx, &dy);
    m[4] -= dx;
    m[5] -= dy;
    double v[10] = { m[0], m[1], m[2], m[3], m[4], m[5], b->x, b->y, b->width, b->height };
    GCValue a = JS_NewArray(ctx);
    for (int i = 0; i < 10; i++) JS_SetPropertyUint32(ctx, a, (uint32_t)i, JS_NewFloat64(ctx, v[i]));
    return a;
}

/* What the last layout made of el, without laying out again: "w x h | font
 * size | line height", or null when it had no rendered box for it.  (A key
 * for values worked out against the box: an animation's sample asks each
 * frame, and the frame lays out anyway.)  With a second argument true: its
 * offsetWidth and offsetHeight as they were, [w, h]. */
/* __cyberTextStyle(el): [display, visibility, white-space, text-transform] of a rendered element, from the layout
 * current for its own style (a change elsewhere that cannot restyle it lays nothing out), or null (no box of its
 * own, or a value this can't name): getComputedStyle then.  innerText's walk: YouTube's playlist switch read a
 * description's innerText 19 times between changes to it, each getComputedStyle laying the page out again (~90 ms).
 * CYBER_TEXT_STYLE=0: null always */
/* __cyberNavNote(): the top document navigated within itself (pushState): page_engine.c's frame share */
static GCValue js_nav_note(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    extern void page_note_nav(void);
    page_note_nav();
    return JS_UNDEFINED;
}

/* (the element's [display, visibility, white-space, text-transform] from a layout current for its own style: false
 * when it has no box of its own or a value this can't name -- js_text_style, and computed display/visibility reads) */
typedef struct { const char *disp; unsigned char vis, ws, tt, io; } LqText;   /* (vis 0 visible 1 hidden 2 collapse) */
static bool lq_box_text(int idx, LqText *t);

/* (an element's declarations for the text style, in cascade order: the last one wins) */
typedef struct { const char *disp, *vis, *ws, *tt, *pos, *flt, *io; bool bad; } LqTextDecl;
static void lq_text_decl(void *ud, const char *prop, const char *value, bool important)
{
    (void)important;
    LqTextDecl *d = (LqTextDecl *)ud;
    if (!prop || !value) return;
    if (prop[0] == '-' && prop[1] == '-') return;
    bool var_ = strstr(value, "var(") != NULL || strstr(value, "env(") != NULL || strstr(value, "attr(") != NULL;
    const char **slot = NULL;
    if (!strcmp(prop, "display")) slot = &d->disp;
    else if (!strcmp(prop, "visibility")) slot = &d->vis;
    else if (!strcmp(prop, "white-space")) slot = &d->ws;
    else if (!strcmp(prop, "text-transform")) slot = &d->tt;
    else if (!strcmp(prop, "position")) slot = &d->pos;
    else if (!strcmp(prop, "float")) slot = &d->flt;
    else if (!strcmp(prop, "image-orientation")) slot = &d->io;
    else if (!strcmp(prop, "all") || !strncmp(prop, "white-space-", 12) || !strncmp(prop, "text-wrap", 9) ||
             ((!strcmp(prop, "animation") || !strcmp(prop, "animation-name")) && strcmp(value, "none") && strcmp(value, "initial"))) { d->bad = true; return; }
    if (!slot) return;
    if (var_) { d->bad = true; return; }
    *slot = value;
}

/* (a keyword from a list, its index; -1 none of them) */
static int lq_kw(const char *v, const char *const *list, int n)
{
    if (!v) return -1;
    while (*v == ' ') v++;
    size_t len = strlen(v);
    while (len && v[len - 1] == ' ') len--;
    for (int i = 0; i < n; i++) if (strlen(list[i]) == len && !strncasecmp(v, list[i], len)) return i;
    return -1;
}

/* An element with no box yet (put in since the layout): its text style from its own declarations, matched on the
 * mirror, over its parent's -- a box's, or another such element's.  False when a value is beyond what this names. */
static bool lq_boxless_text(NodeId id, LqText *t, int depth)
{
    if (depth > 12 || !id || !dom_valid(id) || dom_kind(id) != DOM_K_ELEMENT || !g_lq_doc) return false;
    if (dom_ns(id) != DOM_NS_HTML) return false;
    NodeId p = dom_parent(id);
    if (!p || dom_kind(p) != DOM_K_ELEMENT) return false;
    LqText pt;
    int pi = lq_box_index(p);
    if (pi >= 0) { if ((g_lq_layout.boxes[pi].flags & LAYOUT_STYLE_SKIPPED) || !lq_box_text(pi, &pt)) return false; }
    else if (!lq_boxless_text(p, &pt, depth + 1)) return false;
    if (!strcmp(pt.disp, "contents")) return false;   /* (blockified by the box above it, if any) */
    int dom = html_mirror_index_of(g_lq_doc, id);
    if (dom < 0) return false;
    bool in_ = false;
    int holder = lq_box_or_holder(id, &in_);
    LqTextDecl d;
    memset(&d, 0, sizeof d);
    if (!css_layout_dom_cascade(&g_lq_layout, dom, holder, lq_text_decl, &d) || d.bad) return false;
    /* display */
    static const char *const disps[] = { "none", "inline", "block", "contents", "inline-block", "flex", "inline-flex", "grid", "inline-grid",
                                         "list-item", "flow-root", "table", "inline-table", "table-row", "table-cell", "table-row-group",
                                         "table-header-group", "table-footer-group", "table-column", "table-column-group", "table-caption" };
    const int nd = (int)(sizeof disps / sizeof disps[0]);
    const char *disp = NULL;
    if (!d.disp) disp = css_layout_tag_display(dom_tag_name(id));
    else {
        static const char *const glob[] = { "inherit", "initial", "unset" };
        int g = lq_kw(d.disp, glob, 3);
        if (g == 0) disp = pt.disp;
        else if (g >= 1) disp = "inline";
        else { int k = lq_kw(d.disp, disps, nd); if (k < 0) return false; disp = disps[k]; }
    }
    if (!disp) return false;
    /* (blockified: a flex or grid item, floated, absolutely positioned) */
    static const char *const flts[] = { "none", "left", "right", "inline-start", "inline-end", "initial", "unset" };
    static const char *const poss[] = { "static", "relative", "sticky", "absolute", "fixed", "initial", "unset" };
    int fk = d.flt ? lq_kw(d.flt, flts, 7) : 0, pk = d.pos ? lq_kw(d.pos, poss, 7) : 0;
    if (fk < 0 || pk < 0) return false;
    bool pflexgrid = !strcmp(pt.disp, "flex") || !strcmp(pt.disp, "inline-flex") || !strcmp(pt.disp, "grid") || !strcmp(pt.disp, "inline-grid");
    bool blockify = (fk >= 1 && fk <= 4) || pk == 3 || pk == 4 || pflexgrid;
    if (blockify && strcmp(disp, "none") && strcmp(disp, "contents")) {
        if (!strcmp(disp, "inline") || !strcmp(disp, "inline-block") || !strncmp(disp, "table-", 6)) disp = "block";
        else if (!strcmp(disp, "inline-flex")) disp = "flex";
        else if (!strcmp(disp, "inline-grid")) disp = "grid";
        else if (!strcmp(disp, "inline-table")) disp = "table";
    }
    /* the inherited ones */
    static const char *const vis[] = { "visible", "hidden", "collapse", "inherit", "initial", "unset" };
    static const char *const ws[] = { "normal", "nowrap", "pre", "pre-wrap", "pre-line", "inherit", "initial", "unset" };
    static const char *const tt[] = { "none", "uppercase", "lowercase", "capitalize", "inherit", "initial", "unset" };
    static const char *const io[] = { "from-image", "none", "inherit", "initial", "unset" };
    int vk = d.vis ? lq_kw(d.vis, vis, 6) : 3, wk = d.ws ? lq_kw(d.ws, ws, 8) : 5, tk = d.tt ? lq_kw(d.tt, tt, 7) : 4, ik = d.io ? lq_kw(d.io, io, 5) : 2;
    if (vk < 0 || wk < 0 || tk < 0 || ik < 0) return false;
    t->disp = disp;
    t->vis = (unsigned char)(vk <= 2 ? vk : vk == 4 ? 0 : pt.vis);
    t->ws = (unsigned char)(wk <= 4 ? wk : wk == 6 ? 0 : pt.ws);
    t->tt = (unsigned char)(tk <= 3 ? tk : tk == 5 ? 0 : pt.tt);
    t->io = (unsigned char)(ik <= 1 ? ik : ik == 3 ? 0 : pt.io);
    return true;
}

static bool lq_box_text(int idx, LqText *t)
{
    const LayoutStyle *s = g_lq_layout.boxes[idx].s;
    if (!s) return false;
    if (s->tcy || (s->text_transform & ~3u) || s->white_space > 4 || (s->white_space == 3 && s->break_spaces) || s->ruby_int || s->ruby_sv || s->ruby_role || s->repl_disp) return false;
    static const char *const roles[] = { NULL, "table", "table-row-group", "table-row", "table-cell", "table-caption", "table-column" };
    const char *d = NULL;
    switch (s->display) {
    case CSS_DISPLAY_BLOCK: d = s->table_role > 0 && s->table_role < 7 ? (s->table_role == 1 && s->inline_level ? "inline-table" : roles[s->table_role]) :
                            s->flow_root && !s->flow_orth ? "flow-root" : "block"; break;
    case CSS_DISPLAY_INLINE_BLOCK: d = s->table_role == 1 ? "inline-table" : "inline-block"; break;
    case CSS_DISPLAY_FLEX: d = s->inline_level ? "inline-flex" : "flex"; break;
    case CSS_DISPLAY_GRID: d = s->inline_level ? "inline-grid" : "grid"; break;
    case CSS_DISPLAY_NONE: d = "none"; break;
    case CSS_DISPLAY_LIST_ITEM: d = "list-item"; break;
    case CSS_DISPLAY_INLINE: d = s->disp_contents ? "contents" : "inline"; break;
    case CSS_DISPLAY_OTHER: d = s->table_role > 0 && s->table_role < 7 ? roles[s->table_role] : NULL; break;
    default: break;
    }
    if (!d) return false;
    if (s->disp_contents && s->display != CSS_DISPLAY_INLINE) return false;
    t->disp = d;
    t->vis = (unsigned char)(s->visibility == CSS_VISIBILITY_HIDDEN ? 1 : s->visibility == CSS_VISIBILITY_COLLAPSE ? 2 : 0);
    t->ws = (unsigned char)s->white_space;
    t->tt = (unsigned char)(s->text_transform & 3u);
    t->io = (unsigned char)(s->img_orient_none ? 1 : 0);
    return true;
}

bool layout_query_text_names(JSContextHandle ctx, NodeId id, const char *out[5])
{
    if (!id || !dom_valid(id) || dom_kind(id) != DOM_K_ELEMENT || !dom_is_connected(id)) return false;
    static int boxless_env = -1;
    if (boxless_env < 0) { const char *e = cyber_getenv("CYBER_LQ_TEXT_BOXLESS"); boxless_env = !(e && e[0] == '0'); }
    g_lq_text_only = true;
    g_lq_text_boxless = boxless_env != 0;
    bool ok = lq_style_ready(ctx, id);
    g_lq_text_only = false;
    g_lq_text_boxless = false;
    if (!ok) return false;
    int idx = lq_box_index(id);
    LqText t;
    if (idx < 0 && boxless_env) {
        bool in_ = false;
        int h_ = lq_box_or_holder(id, &in_);
        if (h_ < 0 || !in_ || lq_hidden_holder(id) >= 0 || !lq_boxless_text(id, &t, 0)) return false;
    } else {
        if (idx < 0 || (g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED) || !lq_box_text(idx, &t)) return false;
    }
    static const char *const vn[] = { "visible", "hidden", "collapse" };
    static const char *const wn[] = { "normal", "nowrap", "pre", "pre-wrap", "pre-line" };
    static const char *const tn[] = { "none", "uppercase", "lowercase", "capitalize" };
    out[0] = t.disp;
    out[1] = vn[t.vis];
    out[2] = wn[t.ws];
    out[3] = tn[t.tt];
    out[4] = t.io ? "none" : "from-image";
    return true;
}


/* __cyberUnrendered(el): true when el's box in a layout current for its own style is a placeholder inside a
 * display:none subtree (LAYOUT_STYLE_SKIPPED): it is not being rendered.  innerText's walk up the ancestors of a
 * hidden panel's description asked getComputedStyle of each (no style in the layout: __cyberTextStyle null), 40
 * forced style reads a YouTube switch.  false: unknown.  CYBER_UNRENDERED=0: false always */
static GCValue js_unrendered(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    static int env = -1;
    if (env < 0) { const char *e_ = cyber_getenv("CYBER_UNRENDERED"); env = !(e_ && e_[0] == 0x30); }
    if (!env || argc < 1) return JS_FALSE;
    NodeId id = dom_node_of(argv[0]);
    if (!id || !dom_valid(id) || dom_kind(id) != DOM_K_ELEMENT || !dom_is_connected(id)) return JS_FALSE;
    g_lq_text_only = true;
    bool ok = lq_style_ready(ctx, id);
    g_lq_text_only = false;
    if (!ok) return JS_FALSE;
    int idx = lq_box_index(id);
    return JS_NewBool(ctx, idx >= 0 && idx < g_lq_layout.tree.count && (g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED));
}

/* __cyberOverflowY(el): its computed overflow-y from a layout current for its own style, or null (no box of its own):
 * getComputedStyle then.  keyScrollsViewport's walk up from the focus, asked by the tab process: each ancestor's
 * getComputedStyle laid the page out during YouTube's switches.  (visible / clip beside a scrolling or hidden axis
 * compute to auto / hidden, CSS Overflow 3) */
/* __cyberEnvFlag(name, dflt): whether CYBER_<name> is on ("0" off, unset dflt) -- a switch for the scripts' A/Bs */
static GCValue js_env_flag(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    bool dflt = argc > 1 && JS_ToBool(ctx, argv[1]) > 0;
    const char *n = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (!n) return JS_NewBool(ctx, dflt);
    char full[96];
    snprintf(full, sizeof full, "CYBER_%s", n);
    JS_FreeCString(ctx, n);
    const char *e = cyber_getenv(full);
    return JS_NewBool(ctx, e ? e[0] != '0' : dflt);
}

static GCValue js_overflow_y(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    NodeId id = dom_node_of(argv[0]);
    if (!id || !dom_valid(id) || dom_kind(id) != DOM_K_ELEMENT || !dom_is_connected(id)) return JS_NULL;
    g_lq_text_only = true;
    bool ok = lq_style_ready(ctx, id);
    g_lq_text_only = false;
    if (!ok) return JS_NULL;
    int idx = lq_box_index(id);
    if (idx < 0 || (g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED) || !g_lq_layout.boxes[idx].s) return JS_NULL;
    const LayoutStyle *s = g_lq_layout.boxes[idx].s;
    if (s->overflow == 0 && s->ovf_axv == 0) return JS_NewString(ctx, "visible");
    if (!s->ovf_axv) return JS_NULL;
    int x = s->ovf_axv & 15, y = s->ovf_axv >> 4;
    bool other = x == 1 || x == 2 || x == 3;
    if (y == 0 && other) y = 2;
    if (y == 4 && other) y = 1;
    static const char *const nm[] = { "visible", "hidden", "auto", "scroll", "clip" };
    return y <= 4 ? JS_NewString(ctx, nm[y]) : JS_NULL;
}

static GCValue js_text_style(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    static int env = -1;
    if (env < 0) { const char *e_ = cyber_getenv("CYBER_TEXT_STYLE"); env = !(e_ && e_[0] == '0'); }
    if (!env || argc < 1) return JS_NULL;
    const char *nm[5];
    if (!layout_query_text_names(ctx, dom_node_of(argv[0]), nm)) return JS_NULL;
    GCValue a = JS_NewArray(ctx);
    for (int i = 0; i < 4; i++) JS_SetPropertyUint32(ctx, a, (uint32_t)i, JS_NewString(ctx, nm[i]));
    return a;
}

static GCValue js_laid_box(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    int idx = lq_box_index(dom_node_of(argv[0]));
    if (idx < 0 || idx >= g_lq_layout.tree.count || !lq_rendered(idx)) return JS_NULL;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    if (argc > 1 && JS_ToBool(ctx, argv[1]) > 0) {
        double mz = b->s->zoom > 0.0f ? (double)b->s->zoom : 1.0;
        bool inl = b->s->display == CSS_DISPLAY_INLINE;
        GCValue a = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, a, 0, inl ? JS_NewInt32(ctx, 0) : lq_int(ctx, b->width / mz));
        JS_SetPropertyUint32(ctx, a, 1, inl ? JS_NewInt32(ctx, 0) : lq_int(ctx, b->height / mz));
        return a;
    }
    char buf[128];
    snprintf(buf, sizeof buf, "%.3fx%.3f|%.3f|%.3f", b->width, b->height, b->s->font_size, b->s->line_height);
    return JS_NewString(ctx, buf);
}

/* (a smooth scroll under way: scrollend waits for its end) */
void layout_scroll_hold(JSContextHandle ctx, bool hold);
static GCValue js_scroll_hold(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    layout_scroll_hold(ctx, argc > 0 && JS_ToBool(ctx, argv[0]) > 0);
    return JS_UNDEFINED;
}

LQ_GETTER(js_scroll_width, M_SCROLL_W)
LQ_GETTER(js_scroll_height, M_SCROLL_H)

static GCValue js_offset_parent(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    NodeId id = dom_node_of(this_val);
    g_lq_ask = LQ_ASK_STYLE;
    g_lq_none_ask = true;   /* (display:none now: null, lq_none_at) */
    g_lq_none_hit = false;
    int idx = lq_query(ctx, this_val);
    bool none = g_lq_none_ask && idx < 0 && g_lq_none_last;
    g_lq_none_ask = false;
    g_lq_ask = LQ_ASK_POS;
    if (none) return JS_NULL;
    NodeId op = lq_offset_parent(id, idx);
    return op ? dom_js(ctx, op) : JS_NULL;
}

/* ---- scrollTop, scrollLeft (the offsets: dom_scroll_get) ---- */

static bool lq_quirks(JSContextHandle ctx, NodeId doc)
{
    const char *s = JS_ToCString(ctx, JS_GetPropertyStr(ctx, dom_js(ctx, doc), "compatMode"));
    bool q = s && strcmp(s, "BackCompat") == 0;
    if (s) JS_FreeCString(ctx, s);
    return q;
}

/* What the element's scrollTop is of: a scroll container, the element; the
 * root (body in quirks mode), its document's viewport; else nothing.  Its
 * greatest offsets in *mx, *my. */
static int g_lq_scroll_idx = -1;   /* (the box the last scroll subject was) */
static NodeId lq_scroll_subject(JSContextHandle ctx, NodeId id, double *mx, double *my)
{
    g_lq_scroll_idx = -1;
    if (!id || dom_kind(id) != DOM_K_ELEMENT) return DOM_NULL;
    NodeId view = DOM_NULL, box = id;
    if (is_root_element(id)) {
        if (lq_quirks(ctx, dom_parent(id))) return DOM_NULL;
        view = dom_parent(id);
    } else if (is_tag(id, "body") && is_root_element(dom_parent(id)) && lq_quirks(ctx, dom_parent(dom_parent(id)))) {
        view = dom_parent(dom_parent(id));
        box = dom_parent(id);
    }
    g_lq_ask = LQ_ASK_EXTENT;
    g_lq_scroll_read = g_dom_scrolls.n != 0;
    int idx = lq_query(ctx, dom_js(ctx, box));
    g_lq_scroll_read = false;
    g_lq_ask = LQ_ASK_POS;
    g_lq_scroll_idx = idx;
    bool text_control = !view && (is_tag(id, "input") || is_tag(id, "textarea"));
    if (idx < 0 || (!view && !text_control && !css_layout_box_scrolls(&g_lq_layout, idx))) return DOM_NULL;
    double cw, ch, sw, sh;
    lq_scroll_size(idx, view != DOM_NULL, &cw, &ch, &sw, &sh);
    if (text_control) {
        /* (its text has no boxes here: as wide as its characters, about half an em) */
        size_t len = 0;
        const char *v = JS_ToCStringLen(ctx, &len, JS_GetPropertyStr(ctx, dom_js(ctx, id), "value"));
        double w = (double)len * g_lq_layout.boxes[idx].s->font_size * 0.5;
        if (v && is_tag(id, "input")) {
            /* (an input: its value as painted, between its paddings) */
            extern double css_layout_text_width(const LayoutBox *box, const char *text);
            const LayoutBox *ib = &g_lq_layout.boxes[idx];
            double tw = css_layout_text_width(ib, v);
            if (tw >= 0.0) w = ib->padding_left + tw + ib->padding_right;
        }
        if (v) JS_FreeCString(ctx, v);
        if (w > sw) sw = w;
    }
    *mx = lround(sw) - lround(cw);
    *my = lround(sh) - lround(ch);
    if (*mx < 0.0) *mx = 0.0;
    if (*my < 0.0) *my = 0.0;
    return view ? view : id;
}

/* (an element that scrolls itself if at all -- not the root, nor a body, which may stand for the viewport -- with
 * no scroll offset recorded: at 0, whatever its layout) */
static bool lq_scroll_own_zero(NodeId id)
{
    static int env = -1;
    if (env < 0) { const char *e_ = cyber_getenv("CYBER_SCROLL_ZERO_FAST"); env = !(e_ && e_[0] == '0'); }
    if (!env || !id || dom_kind(id) != DOM_K_ELEMENT || is_root_element(id) || is_tag(id, "body")) return false;
    float x = 0.0f, y = 0.0f;
    return !dom_scroll_get(id, &x, &y) || (x == 0.0f && y == 0.0f);
}

static GCValue lq_scroll_read(JSContextHandle ctx, GCValue this_val, bool top)
{
    /* (a snap container as the page first sees it: what it is snapped to, for
     * when those targets move) */
    static bool capturing;
    bool snaps = false;
    /* (style sheets are read by the first layout: only with one is it known
     * whether the page snaps at all) */
    static NodeId looked;
    NodeId own = dom_owner(dom_node_of(this_val));
    /* (nothing scrolled yet, anywhere, and the page's last frame had this element's box, not a snap
     * container's: 0, with no layout for it; github.com's first read, a scroll position as it
     * hydrates, was a 45 ms first query layout.  A snap container's read still captures what it
     * is snapped to, for its re-snap.  CYBER_SCROLL_READ_LAYOUT=1: as before) */
    static int rl_env = -1;
    if (rl_env < 0) { const char *e = cyber_getenv("CYBER_SCROLL_READ_LAYOUT"); rl_env = e && e[0] == '1'; }
    if (!rl_env && !lq_shared_env() && !g_lq_shared && !g_dom_scrolls.n && !capturing) {
        NodeId nid = dom_node_of(this_val);
        PageFrame *pf = page_frame();
        if (nid && pf && pf->valid) {
            const LayoutContext *fl = &pf->layout;
            for (int i = 0; i < fl->tree.count; i++) {
                const HtmlNode *hn = css_layout_box_node(fl, i);
                if (!hn || hn->store_id != nid) continue;
                if (fl->boxes[i].s && !(fl->boxes[i].s->render_features & CSS_FEAT_SNAP)) return JS_NewInt32(ctx, 0);
                break;
            }
        }
    }
    /* (another realm's document, nothing in it scrolled: 0, with no layout of it; the query layout
     * holds one document, and Amazon's Whole Foods page read a frame's scroll position 131 times
     * while scrolling, each a layout of the frame and then the page's whole again, ~27 ms) */
    if (!capturing && own && g_lq_valid && g_lq_layout.js_ctx != ctx) {
        bool any_ = false;
        for (uint32_t i = 0; i < g_dom_scrolls.n && !any_; i++)
            any_ = g_dom_scrolls.id[i] == own || dom_owner(g_dom_scrolls.id[i]) == own;
        if (!any_) return JS_NewInt32(ctx, 0);
    }
    if (own != looked && !capturing) { looked = own; lq_ensure(ctx); }
    if ((g_css_render_features & CSS_FEAT_SNAP) && !capturing) {
        /* (whether it snaps: as the last layout of queries had it, when that has its box; a page snapping
         * anywhere laid itself out again for every scroll position it read, github.com's every frame) */
        int idx = g_lq_layout.tree.count > 0 ? lq_box_index(dom_node_of(this_val)) : -1;
        if (idx < 0) {
            lq_ensure(ctx);
            idx = g_lq_valid ? lq_box_index(dom_node_of(this_val)) : -1;
        }
        snaps = idx >= 0 && idx < g_lq_layout.tree.count && g_lq_layout.boxes[idx].s && (g_lq_layout.boxes[idx].s->render_features & CSS_FEAT_SNAP);
    }
    if (snaps) {
        capturing = true;
        GCValue cap = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberSnapCapture");
        if (JS_IsFunction(ctx, cap) && JS_IsException(JS_Call(ctx, cap, JS_UNDEFINED, 1, &this_val))) JS_GetException(ctx);
        capturing = false;
    }
    /* (nothing scrolled: no layout to answer 0) */
    if (!g_dom_scrolls.n) return JS_NewInt32(ctx, 0);
    NodeId id = dom_node_of(this_val);
    /* (an element neither the root nor a body, with no offset of its own: its own scroller if any, at 0, without a
     * layout -- YouTube's switch read a never-scrolled panel's position, a layout of the page each time) */
    if (lq_scroll_own_zero(id)) return JS_NewInt32(ctx, 0);
    double mx, my;
    NodeId s = lq_scroll_subject(ctx, id, &mx, &my);
    float x = 0.0f, y = 0.0f;
    if (!s) {
        /* (a box gone takes its offset with it) */
        if (id && dom_scroll_get(id, &x, &y)) dom_scroll_set(id, 0.0f, 0.0f);
        return JS_NewInt32(ctx, 0);
    }
    if (!dom_scroll_get(s, &x, &y)) return JS_NewInt32(ctx, 0);
    double lx = g_lq_to_left ? -mx : 0.0, ly = g_lq_to_top ? -my : 0.0;
    if (g_lq_to_left) mx = 0.0;
    if (g_lq_to_top) my = 0.0;
    if (x > mx || y > my || x < lx || y < ly) {
        x = x > mx ? (float)mx : x < lx ? (float)lx : x;
        y = y > my ? (float)my : y < ly ? (float)ly : y;
        dom_scroll_set(s, x, y);
        layout_scroll_queue(ctx, s);
    }
    return lq_int(ctx, top ? y : x);
}

/* __cyberScrollZero(el): true when el has no scroll offset of its own and nothing anywhere is scrolled to make
 * it one -- 0 written to it moves nothing -- answered without a layout.  platform_api.js's scrollTop setter
 * read the position for that, and the read laid the page out to learn whether a box not yet laid out snaps
 * (YouTube writes 0 to new panels on every switch).  false: unknown, ask the usual way. */
static GCValue js_scroll_zero(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1) return JS_FALSE;
    NodeId id = dom_node_of(argv[0]);
    if (!id) return JS_FALSE;
    return JS_NewBool(ctx, !g_dom_scrolls.n || lq_scroll_own_zero(id));
}

static GCValue lq_scroll_write(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, bool top)
{
    double v = 0.0;
    if (argc > 0 && JS_ToFloat64(ctx, &v, argv[0]) < 0) return JS_EXCEPTION;
    if (!isfinite(v)) v = 0.0;
    if (v == 0.0 && (!g_dom_scrolls.n || lq_scroll_own_zero(dom_node_of(this_val)))) return JS_UNDEFINED;
    double mx, my;
    NodeId s = lq_scroll_subject(ctx, dom_node_of(this_val), &mx, &my);
    if (!s) return JS_UNDEFINED;
    float x = 0.0f, y = 0.0f;
    dom_scroll_get(s, &x, &y);
    double m = top ? my : mx;
    bool neg = top ? g_lq_to_top : g_lq_to_left;
    v = neg ? (v > 0.0 ? 0.0 : v < -m ? -m : (double)lround(v)) : v < 0.0 ? 0.0 : v > m ? m : (double)lround(v);
    if ((float)v == (top ? y : x)) return JS_UNDEFINED;
    dom_scroll_set(s, top ? x : (float)v, top ? (float)v : y);
    layout_scroll_queue(ctx, s);
    /* (its lines cut by text-overflow: where they're cut moves with the scroll) */
    if (g_lq_scroll_idx >= 0 && g_lq_scroll_idx < g_lq_layout.tree.count && (g_lq_layout.boxes[g_lq_scroll_idx].ell_end > 0.0 || g_lq_layout.boxes[g_lq_scroll_idx].ell_start < 0.0)) {
        /* (and not from the last layout's record: the scroll is no input of that) */
        css_layout_retained_invalidate();
        dom_request_relayout();
    }
    return JS_UNDEFINED;
}

static GCValue js_scroll_top(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{ (void)argc; (void)argv; return lq_scroll_read(ctx, this_val, true); }
static GCValue js_scroll_left(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{ (void)argc; (void)argv; return lq_scroll_read(ctx, this_val, false); }
static GCValue js_scroll_top_set(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{ return lq_scroll_write(ctx, this_val, argc, argv, true); }
static GCValue js_scroll_left_set(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{ return lq_scroll_write(ctx, this_val, argc, argv, false); }

/* The layout elementFromPoint() hit-tests: the queries', current for every
 * box (kept between changes, restyled where they reach, not built anew). */
LayoutContext *layout_query_hit_layout(JSContextHandle ctx)
{
    NodeId who = g_lq_who;
    LqAsk ask = g_lq_ask;
    g_lq_who = 0;   /* (no one box: any change counts) */
    g_lq_ask = LQ_ASK_POS;
    g_lq_hitting = true;
    bool ok = lq_ensure(ctx);
    g_lq_hitting = false;
    g_lq_who = who;
    g_lq_ask = ask;
    return ok && g_lq_valid ? &g_lq_layout : NULL;
}

bool layout_query_valid(void) { return g_lq_valid; }
bool layout_query_rendered(uint32_t id) { return g_lq_valid && id && lq_rendered(lq_box_index(id)); }

bool layout_query_anchor_inset(uint32_t id, int side, double *out)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    if (idx < 0) return false;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    if (!b->s->anchor_expr[side] || (b->s->anchor_fail & (1u << side))) return false;
    if (b->s->position != CSS_POSITION_ABSOLUTE && b->s->position != CSS_POSITION_FIXED) return false;
    const double v[4] = { b->top, b->right, b->bottom, b->left };
    *out = v[side];
    return true;
}

int layout_query_grid_lead(uint32_t id, bool rows)
{
    extern int css_layout_grid_lead(int idx, bool rows);
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    return idx < 0 ? 0 : css_layout_grid_lead(idx, rows);
}

int layout_query_grid_tracks(uint32_t id, bool rows, double *out, int cap)
{
    extern int css_layout_grid_tracks(int idx, bool rows, double *out, int cap);
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    return idx < 0 ? -1 : css_layout_grid_tracks(idx, rows, out, cap);
}

/* (a change of offsets alone waits for what asks where the box is: this does) */
void layout_query_flush(JSContextHandle ctx)
{
    lq_ensure(ctx);
}

bool layout_query_container_match(JSContextHandle ctx, GCValue element, const char *query)
{
    NodeId id = dom_node_of(element);
    if (!id || dom_kind(id) != DOM_K_ELEMENT || !lq_ensure(ctx)) return false;
    /* (no box of its own: the containers of the nearest one that has one, that one included) */
    bool self = false;
    for (NodeId a = id; a && dom_kind(a) == DOM_K_ELEMENT; a = dom_parent(a), self = true) {
        int idx = lq_box_index(a);
        if (idx >= 0) return css_layout_container_match(&g_lq_layout, g_lq_layout.tree.nodes[idx].dom_node_idx, self, query);
    }
    return false;
}

bool layout_query_used_inset(uint32_t id, int side, bool side_auto, bool opp_auto, double *out)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    if (idx < 0) return false;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    int pos = b->s->position;
    if (pos == CSS_POSITION_STATIC) return false;
    bool flow = pos == CSS_POSITION_RELATIVE || pos == CSS_POSITION_STICKY;
    int cb = -1;
    for (int p = g_lq_layout.tree.nodes[idx].parent_idx; p >= 0; p = g_lq_layout.tree.nodes[p].parent_idx) {
        const LayoutBox *a = &g_lq_layout.boxes[p];
        /* (sticky: against what scrolls it) */
        if (pos == CSS_POSITION_STICKY) {
            if (a->s->overflow != 0) { cb = p; break; }
            continue;
        }
        if (flow) { cb = p; break; }
        if (a->s->abs_cb || (pos == CSS_POSITION_ABSOLUTE && a->s->position != CSS_POSITION_STATIC)) { cb = p; break; }
    }
    double cx = 0.0, cy = 0.0, cw = 0.0, ch = 0.0;
    if (cb >= 0) {
        const LayoutBox *a = &g_lq_layout.boxes[cb];
        cx = a->x + a->s->border_left;
        cy = a->y + a->s->border_top;
        cw = a->width - a->s->border_left - a->s->border_right;
        ch = a->height - a->s->border_top - a->s->border_bottom;
        if (flow) {
            cw -= a->padding_left + a->padding_right;
            ch -= a->padding_top + a->padding_bottom;
        }
    } else {
        const LayoutBox *root = &g_lq_layout.boxes[g_lq_layout.tree.root_idx];
        cw = root->width;
        ch = root->height;
    }
    const double v0[4] = { b->s->top, b->s->right, b->s->bottom, b->s->left };
    const double span[4] = { ch, cw, ch, cw };
    #define USED(k) ((b->s->inset_pct_bits & (1u << (k))) ? (double)b->s->inset_pct[k] * span[k] + v0[k] : v0[k])
    if (!side_auto) { *out = USED(side); return true; }
    if (pos == CSS_POSITION_STICKY) return false;
    /* (position-area or anchor-center with a default anchor: its auto insets are nothing) */
    if (!flow && b->s->position_anchor && (b->s->position_area || b->s->self_anchor)) {
        bool horiz = side == 1 || side == 3;
        if (b->s->position_area || (b->s->self_anchor & (horiz ? 1 : 2))) { *out = 0.0; return true; }
    }
    if (flow) { *out = opp_auto ? 0.0 : -USED((side + 2) % 4); return true; }
    #undef USED
    switch (side) {
    case 0: *out = b->y - b->margin_top - cy; break;
    case 1: *out = cx + cw - (b->x + b->width + b->margin_right); break;
    case 2: *out = cy + ch - (b->y + b->height + b->margin_bottom); break;
    default: *out = b->x - b->margin_left - cx; break;
    }
    return true;
}

int layout_query_box_count(void) { return g_lq_valid ? g_lq_layout.tree.count : 0; }

/* The elements with a transition or animation declared, up to cap. */
int layout_query_anim_elements(uint32_t *out, int cap)
{
    int n = 0;
    if (!g_lq_valid || !g_lq_layout.ids) return 0;
    for (int i = 0; i < g_lq_layout.base_count && n < cap; i++)
        if (g_lq_layout.boxes[i].s->anim_spec && g_lq_layout.ids[i]) out[n++] = g_lq_layout.ids[i];
    return n;
}

const char *layout_query_anim_spec(uint32_t id)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    return idx >= 0 ? g_lq_layout.boxes[idx].s->anim_spec : NULL;
}

bool layout_query_has_anim_spec(uint32_t id)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    return idx >= 0 && g_lq_layout.boxes[idx].s->anim_spec != NULL;
}

double layout_query_zoom(uint32_t id)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    return idx >= 0 && g_lq_layout.boxes[idx].s->zoom > 0.0f ? (double)g_lq_layout.boxes[idx].s->zoom : 1.0;
}

bool layout_query_content_size(uint32_t id, double *w, double *h)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    if (idx < 0) return false;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    *w = floor(b->width - b->s->border_left - b->s->border_right - b->s->padding_left - b->s->padding_right + 0.5);
    *h = floor(b->height - b->s->border_top - b->s->border_bottom - b->s->padding_top - b->s->padding_bottom + 0.5);
    return true;
}

bool layout_query_box_size(uint32_t id, double *w, double *h)
{
    int idx = g_lq_valid && id ? lq_box_index(id) : -1;
    if (idx < 0) return false;
    *w = g_lq_layout.boxes[idx].width;
    *h = g_lq_layout.boxes[idx].height;
    return true;
}

void layout_query_anim_seed(uint32_t id)
{
    int idx = g_lq_valid ? lq_box_index(id) : -1;
    /* (under display: none a box may never have been styled: its style is not yet anything) */
    if (idx >= 0 && lq_hidden(id) != 2) css_layout_anim_seed(&g_lq_layout, idx, id);
}

/* ---- scroll and scrollend (CSSOM View "run the scroll steps") ---- */

/* The targets with an event due: 1 scroll, 2 scrollend (the rendering
 * opportunity after its last scroll). */
static struct {
    NodeId *id;
    uint8_t *due;
    uint32_t n, cap;
} g_scroll_q;

/* (a drag under way: its boxes' scrollend waits for its end) */
static bool g_scroll_hold;

/* A new document in this process: what the last one had due goes with it, and
 * a drag it left unfinished holds nothing back. */
void layout_scroll_reset(void)
{
    g_scroll_q.n = 0;
    g_scroll_hold = false;
}

void layout_scroll_hold(JSContextHandle ctx, bool hold)
{
    g_scroll_hold = hold;
    if (!hold && g_scroll_q.n) timer_anim_wake(ctx);
}

static bool g_render_tick_due;

void layout_scroll_queue(JSContextHandle ctx, uint32_t id)
{
    g_render_tick_due = true;
    uint32_t i = 0;
    while (i < g_scroll_q.n && g_scroll_q.id[i] != id) i++;
    if (i == g_scroll_q.n) {
        if (g_scroll_q.n == g_scroll_q.cap) {
            g_scroll_q.cap = g_scroll_q.cap ? g_scroll_q.cap * 2 : 8;
            g_scroll_q.id = realloc(g_scroll_q.id, g_scroll_q.cap * sizeof(*g_scroll_q.id));
            g_scroll_q.due = realloc(g_scroll_q.due, g_scroll_q.cap);
        }
        g_scroll_q.id[g_scroll_q.n++] = id;
    }
    g_scroll_q.due[i] = 1;
    timer_anim_wake(ctx);
}

/* ---- Scroll anchoring (CSS Scroll Anchoring 1) ----
 * Before a layout, on the boxes of the last one: what each scrolled box shows
 * first, and where.  After it: as far as that moved, the box scrolls.  Nothing
 * is kept between layouts. */
enum { LQ_ANCHORS_MAX = 16 };
static struct {
    NodeId subject[LQ_ANCHORS_MAX], anchor[LQ_ANCHORS_MAX];
    double x[LQ_ANCHORS_MAX], y[LQ_ANCHORS_MAX];
    uint64_t chain[LQ_ANCHORS_MAX];
    int n;
} g_lq_anchors;

/* What moving a box by style would come from, up the way to its scroller
 * (changing any of them doesn't get an adjustment: the "suppression triggers"). */
static uint64_t lq_anchor_chain(int a, int stop)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = a; i >= 0 && i != stop; i = g_lq_layout.tree.nodes[i].parent_idx) {
        const LayoutStyle *s = g_lq_layout.boxes[i].s;
        const double v[] = { s->top, s->left, s->right, s->bottom, s->margin_top, s->margin_left, s->margin_right, s->margin_bottom,
                             s->padding_top, s->padding_left, s->padding_right, s->padding_bottom,
                             s->width_set ? s->css_width : -1.0, s->height_set ? s->css_height : -1.0, (double)s->position };
        const unsigned char *p = (const unsigned char *)v;
        for (size_t k = 0; k < sizeof v; k++) h = (h ^ p[k]) * 1099511628211ull;
    }
    return h;
}

/* The first box of p's that shows in its scrollport (at sx, sy, cw by ch from
 * its content box's corner), as deep as one fits: -1 if none. */
static int lq_anchor_select(int p, int scroller, double ox, double oy, double sx, double sy, double cw, double ch, int depth)
{
    if (depth > 200) return -1;
    for (int c = g_lq_layout.tree.nodes[p].first_child_idx; c >= 0; c = g_lq_layout.tree.nodes[c].next_sibling_idx) {
        const LayoutBox *b = &g_lq_layout.boxes[c];
        if (b->s->display == CSS_DISPLAY_NONE || b->s->overflow_anchor_none || b->s->skipped) continue;
        const HtmlNode *hn = css_layout_box_node(&g_lq_layout, c);
        if (!hn || hn->type != HTML_NODE_ELEMENT || !hn->store_id) continue;
        if (b->s->position == CSS_POSITION_FIXED || b->s->position == CSS_POSITION_STICKY) continue;
        /* (absolute: only if its containing block is in the scroller) */
        if (b->s->position == CSS_POSITION_ABSOLUTE) {
            int a = g_lq_layout.tree.nodes[c].parent_idx;
            while (a >= 0 && a != scroller && g_lq_layout.boxes[a].s->position == CSS_POSITION_STATIC) a = g_lq_layout.tree.nodes[a].parent_idx;
            if (a < 0 || (a == scroller && g_lq_layout.boxes[a].s->position == CSS_POSITION_STATIC && g_lq_layout.tree.nodes[scroller].parent_idx >= 0)) continue;
        }
        double l = b->x - ox, t = b->y - oy, r = l + b->width, bm = t + b->height;
        bool has_kids = g_lq_layout.tree.nodes[c].first_child_idx >= 0;
        bool empty = b->width <= 0.0 || b->height <= 0.0;
        /* (no box of its own to be: what overflows it may be) */
        if (empty || b->s->display == CSS_DISPLAY_INLINE) {
            if (!has_kids) { if (empty) continue; }
            else {
                int in = lq_anchor_select(c, scroller, ox, oy, sx, sy, cw, ch, depth + 1);
                if (in >= 0) return in;
                continue;
            }
        }
        if (r <= sx || l >= sx + cw || bm <= sy || t >= sy + ch) continue;
        if (l >= sx && t >= sy && r <= sx + cw && bm <= sy + ch) return c;
        /* (a nested scroller: itself, not what it scrolls) */
        if (b->s->overflow != 0 && b->s->overflow_clip == 0) return c;
        int in = lq_anchor_select(c, scroller, ox, oy, sx, sy, cw, ch, depth + 1);
        return in >= 0 ? in : c;
    }
    return -1;
}

static void lq_anchors_note(JSContextHandle ctx)
{
    g_lq_anchors.n = 0;
    if (!g_lq_valid || !g_dom_scrolls.n || g_lq_layout.js_ctx != ctx) return;
    int root = g_lq_layout.tree.root_idx;
    const HtmlNode *rn = root >= 0 ? css_layout_box_node(&g_lq_layout, root) : NULL;
    NodeId view = rn && rn->store_id ? dom_owner(rn->store_id) : DOM_NULL;
    for (uint32_t i = 0; i < g_dom_scrolls.n && g_lq_anchors.n < LQ_ANCHORS_MAX; i++) {
        NodeId id = g_dom_scrolls.id[i];
        double sx = g_dom_scrolls.x[i], sy = g_dom_scrolls.y[i];
        /* (at the very start, nothing is being kept in view) */
        if (sx == 0.0 && sy == 0.0) continue;
        bool is_view = id == view;
        int p = is_view ? root : lq_box_index(id);
        if (p < 0 || (!is_view && !css_layout_box_scrolls(&g_lq_layout, p))) continue;
        const LayoutBox *sb = &g_lq_layout.boxes[p];
        if (sb->s->overflow_anchor_none) continue;
        if (is_view) {
            /* (the document's: on the root or the body) */
            bool off = false;
            for (int c = g_lq_layout.tree.nodes[root].first_child_idx; c >= 0; c = g_lq_layout.tree.nodes[c].next_sibling_idx) {
                const HtmlNode *cn = css_layout_box_node(&g_lq_layout, c);
                if (cn && cn->type == HTML_NODE_ELEMENT && cn->store_id && is_tag(cn->store_id, "body")) off = g_lq_layout.boxes[c].s->overflow_anchor_none;
            }
            if (off) continue;
        }
        double cw, ch, sw, sh;
        lq_scroll_size(p, is_view, &cw, &ch, &sw, &sh);
        double ox = is_view ? 0.0 : sb->x + sb->s->border_left, oy = is_view ? 0.0 : sb->y + sb->s->border_top;
        int a = lq_anchor_select(p, p, ox, oy, sx, sy, cw, ch, 0);
        if (a < 0) continue;
        int k = g_lq_anchors.n++;
        g_lq_anchors.subject[k] = id;
        g_lq_anchors.anchor[k] = css_layout_box_node(&g_lq_layout, a)->store_id;
        g_lq_anchors.x[k] = g_lq_layout.boxes[a].x - ox;
        g_lq_anchors.y[k] = g_lq_layout.boxes[a].y - oy;
        g_lq_anchors.chain[k] = lq_anchor_chain(a, p);
    }
}

static void lq_anchors_apply(JSContextHandle ctx)
{
    int n = g_lq_anchors.n, root = g_lq_layout.tree.root_idx;
    g_lq_anchors.n = 0;
    const HtmlNode *rn = n && root >= 0 ? css_layout_box_node(&g_lq_layout, root) : NULL;
    NodeId view = rn && rn->store_id ? dom_owner(rn->store_id) : DOM_NULL;
    for (int k = 0; k < n; k++) {
        NodeId id = g_lq_anchors.subject[k], an = g_lq_anchors.anchor[k];
        if (!dom_valid(id) || !dom_valid(an)) continue;
        bool is_view = id == view;
        int p = is_view ? root : lq_box_index(id), a = lq_box_index(an);
        if (p < 0 || a < 0 || !lq_rendered(a) || g_lq_layout.boxes[a].s->overflow_anchor_none) continue;
        const LayoutBox *sb = &g_lq_layout.boxes[p];
        if (sb->s->overflow_anchor_none) continue;
        if (lq_anchor_chain(a, p) != g_lq_anchors.chain[k]) continue;
        double ox = is_view ? 0.0 : sb->x + sb->s->border_left, oy = is_view ? 0.0 : sb->y + sb->s->border_top;
        double dx = g_lq_layout.boxes[a].x - ox - g_lq_anchors.x[k], dy = g_lq_layout.boxes[a].y - oy - g_lq_anchors.y[k];
        if (fabs(dx) < 0.001 && fabs(dy) < 0.001) continue;
        float x = 0.0f, y = 0.0f;
        dom_scroll_get(id, &x, &y);
        double cw, ch, sw, sh;
        lq_scroll_size(p, is_view, &cw, &ch, &sw, &sh);
        double mx = sw - cw > 0.0 ? sw - cw : 0.0, my = sh - ch > 0.0 ? sh - ch : 0.0;
        double nx = x + dx, ny = y + dy;
        nx = nx < 0.0 ? 0.0 : nx > mx ? mx : nx;
        ny = ny < 0.0 ? 0.0 : ny > my ? my : ny;
        if ((float)nx == x && (float)ny == y) continue;
        dom_scroll_set(id, (float)nx, (float)ny);
        layout_scroll_queue(ctx, id);
    }
}

/* (a document's bubbles, to its window; an element's doesn't) */
static void lq_scroll_fire(JSContextHandle ctx, NodeId id, const char *type)
{
    GCValue target = dom_valid(id) ? dom_js(ctx, id) : JS_UNDEFINED;
    if (!JS_IsObject(target)) return;
    GCValue dispatch = JS_GetPropertyStr(ctx, target, "dispatchEvent");
    if (!JS_IsFunction(ctx, dispatch)) return;
    JSContextHandle realm = JS_GetFunctionRealmOf(ctx, dispatch);
    if (!realm) realm = ctx;
    GCValue global = JS_GetGlobalObject(realm);
    GCValue ctor = JS_GetPropertyStr(realm, global, "Event");
    if (!JS_IsFunction(realm, ctor)) return;
    GCValue init = JS_NewObject(realm);
    JS_SetPropertyStr(realm, init, "bubbles", JS_NewBool(realm, dom_kind(id) == DOM_K_DOCUMENT));
    GCValue args[2] = { JS_NewString(realm, type), init };
    GCValue ev = JS_CallConstructor(realm, ctor, 2, args);
    if (JS_IsException(ev)) { JS_GetException(realm); return; }
    GCValue trusted = JS_GetPropertyStr(realm, global, "__cyberDispatchTrusted");
    GCValue targs[2] = { target, ev };
    GCValue r = JS_IsFunction(realm, trusted) ? JS_Call(realm, trusted, JS_UNDEFINED, 2, targs)
                                              : JS_Call(realm, dispatch, target, 1, &ev);
    if (JS_IsException(r)) JS_GetException(realm);
    timer_microtask_checkpoint(ctx);
}

static GCValue js_has_snap(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx, (g_css_render_features & CSS_FEAT_SNAP) != 0);
}

/* Does the box (or the document's root scroller) snap (platform_api.js)?
 * True: it moved, so it isn't ending yet. */
static bool lq_scroll_snap(JSContextHandle ctx, NodeId id)
{
    if (dom_kind(id) != DOM_K_ELEMENT && dom_kind(id) != DOM_K_DOCUMENT) return false;
    if (!(g_css_render_features & CSS_FEAT_SNAP)) return false;
    GCValue target = dom_js(ctx, id);
    if (!JS_IsObject(target)) return false;
    GCValue dispatch = JS_GetPropertyStr(ctx, target, "dispatchEvent");
    JSContextHandle realm = JS_IsFunction(ctx, dispatch) ? JS_GetFunctionRealmOf(ctx, dispatch) : ctx;
    if (!realm) realm = ctx;
    GCValue snap = JS_GetPropertyStr(realm, JS_GetGlobalObject(realm), "__cyberScrollSnap");
    if (!JS_IsFunction(realm, snap)) return false;
    GCValue r = JS_Call(realm, snap, JS_UNDEFINED, 1, &target);
    if (JS_IsException(r)) { JS_GetException(realm); return false; }
    return JS_ToBool(realm, r) > 0;
}

/* A scroll under way: what it would snap to now (scrollsnapchanging). */
static void lq_scroll_snap_progress(JSContextHandle ctx, NodeId id)
{
    if (!(g_css_render_features & CSS_FEAT_SNAP)) return;
    GCValue target = dom_js(ctx, id);
    if (!JS_IsObject(target)) return;
    GCValue dispatch = JS_GetPropertyStr(ctx, target, "dispatchEvent");
    JSContextHandle realm = JS_IsFunction(ctx, dispatch) ? JS_GetFunctionRealmOf(ctx, dispatch) : ctx;
    if (!realm) realm = ctx;
    GCValue f = JS_GetPropertyStr(realm, JS_GetGlobalObject(realm), "__cyberSnapProgress");
    if (JS_IsFunction(realm, f) && JS_IsException(JS_Call(realm, f, JS_UNDEFINED, 1, &target))) JS_GetException(realm);
}

int layout_scroll_tick(JSContextHandle ctx)
{
    uint32_t n = g_scroll_q.n;
    if (!n) return 0;
    /* (what the events do queues for the next one) */
    NodeId *ids = malloc(n * sizeof(*ids));
    uint8_t *due = malloc(n);
    if (!ids || !due) { free(ids); free(due); return 0; }
    memcpy(ids, g_scroll_q.id, n * sizeof(*ids));
    memcpy(due, g_scroll_q.due, n);
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++)
        if (due[i] == 1 || g_scroll_hold) {
            g_scroll_q.id[k] = ids[i];
            g_scroll_q.due[k++] = 2;
        }
    g_scroll_q.n = k;
    for (uint32_t i = 0; i < n; i++)
        if (due[i] == 1) {
            lq_scroll_fire(ctx, ids[i], "scroll");
            if (dom_is_connected(ids[i])) lq_scroll_snap_progress(ctx, ids[i]);
        }
    /* (not for a box removed since) */
    for (uint32_t i = 0; i < n; i++)
        if (due[i] == 2 && !g_scroll_hold && dom_is_connected(ids[i]) && !lq_scroll_snap(ctx, ids[i]))
            lq_scroll_fire(ctx, ids[i], "scrollend");
    free(ids);
    free(due);
    if (g_scroll_q.n && !g_scroll_hold) timer_anim_wake(ctx);
    return (int)n;
}

long g_rt_realm_floor = -1;
long g_rt_page_start = -1;   /* (the log's length when the page began: page_engine.c) */
/* __cyberCachedSheetText(url): a stylesheet layout already fetched, as text; undefined otherwise. */
static GCValue js_cached_sheet_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    extern const char *css_layout_cached_sheet_source(const char *url);
    const char *u = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    const char *t = u ? css_layout_cached_sheet_source(u) : NULL;
    return t ? JS_NewString(ctx, t) : JS_UNDEFINED;
}

/* __cyberResourceEntries(from): the resources fetched from that index on:
 * [url, start, end, ...], times in ms since the epoch. */
static GCValue js_resource_entries(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    int32_t from = 0;
    if (argc > 0) JS_ToInt32(ctx, &from, argv[0]);
    /* (-2: how many there are now) */
    if (from == -2) return JS_NewFloat64(ctx, (double)http_resource_log_count());
    /* (no argument: how many so far; a frame's realm, from before its own document's Link header preloads) */
    if (argc == 0) {
        size_t c = http_resource_log_count();
        if (g_rt_page_start >= 0 && (size_t)g_rt_page_start <= c) c = (size_t)g_rt_page_start;
        return JS_NewFloat64(ctx, (double)c);
    }
    GCValue out = JS_NewArray(ctx);
    char url[2048], mime[64], dest[24];
    double s, e;
    int status = 0;
    size_t size = 0;
    bool tao = false;
    uint32_t k = 0;
    /* (7 a record: url, start, end, status, size, content type, destination, timing allowed) */
    for (size_t i = from < 0 ? 0 : (size_t)from; http_resource_log_read2(i, url, sizeof url, &s, &e, &status, &size, mime, sizeof mime, dest, sizeof dest, &tao); i++) {
        JS_SetPropertyUint32(ctx, out, k++, JS_NewString(ctx, url));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewFloat64(ctx, s));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewFloat64(ctx, e));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewInt32(ctx, status));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewFloat64(ctx, (double)size));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewString(ctx, mime));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewString(ctx, dest));
        JS_SetPropertyUint32(ctx, out, k++, JS_NewBool(ctx, tao));
    }
    return out;
}
/* __cyberResourceAdd(url, start, end, status, size, type, initiator, tao): fetch.js's own requests, into the log */
static GCValue js_resource_add(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 8) return JS_UNDEFINED;
    const char *url = JS_ToCString(ctx, argv[0]), *mime = JS_ToCString(ctx, argv[5]), *ini = JS_ToCString(ctx, argv[6]);
    double s = 0, e = 0, size = 0;
    int32_t status = 0;
    JS_ToFloat64(ctx, &s, argv[1]); JS_ToFloat64(ctx, &e, argv[2]); JS_ToInt32(ctx, &status, argv[3]); JS_ToFloat64(ctx, &size, argv[4]);
    if (url) http_resource_log_add(url, s, e, status, size > 0 ? (size_t)size : 0, mime, ini, JS_ToBool(ctx, argv[7]));
    if (url) JS_FreeCString(ctx, url);
    if (mime) JS_FreeCString(ctx, mime);
    if (ini) JS_FreeCString(ctx, ini);
    return JS_UNDEFINED;
}

/* __cyberScrollPseudoAt(x, y): the ::scroll-marker or ::scroll-button at a
 * client point: [its owner, its kind], or null. */
static GCValue js_scroll_pseudo_at(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    double x = 0, y = 0;
    if (!g_css_scroll_pseudos || argc < 2 || JS_ToFloat64(ctx, &x, argv[0]) || JS_ToFloat64(ctx, &y, argv[1])) return JS_NULL;
    lq_ensure(ctx);
    if (!g_lq_valid) return JS_NULL;
    for (int j = css_layout_pseudo_pair_count(&g_lq_layout) - 1; j >= 0; j--) {
        int box, owner, side;
        if (!css_layout_scroll_pseudo(&g_lq_layout, j, &box, &owner, &side) || side == 7) continue;
        const HtmlNode *on = css_layout_box_node(&g_lq_layout, owner);
        if (!on || !dom_valid(on->store_id)) continue;
        const LayoutBox *b = &g_lq_layout.boxes[box];
        double dx, dy;
        lq_client_shift(on->store_id, box, &dx, &dy);
        double l = b->x + dx, t = b->y + dy;
        if (x < l || y < t || x >= l + b->width || y >= t + b->height) continue;
        GCValue out = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, out, 0, dom_js(ctx, on->store_id));
        JS_SetPropertyUint32(ctx, out, 1, JS_NewInt32(ctx, side));
        /* (a column's marker: which column, its owner's earlier ones counted) */
        if (side >= 38) {
            int nth = 0;
            for (int q = 0; q < j; q++) {
                int qb, qo, qs;
                if (css_layout_scroll_pseudo(&g_lq_layout, q, &qb, &qo, &qs) && qo == owner && qs >= 38) nth++;
            }
            JS_SetPropertyUint32(ctx, out, 2, JS_NewInt32(ctx, nth));
        }
        return out;
    }
    return JS_NULL;
}

/* __cyberScrollMarkerTargets(scroller): the elements of its group's markers. */
static GCValue js_scroll_marker_targets(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    GCValue list = JS_NewArray(ctx);
    NodeId sc = argc > 0 ? dom_node_of(argv[0]) : DOM_NULL;
    if (!sc || !g_css_scroll_pseudos) return list;
    lq_ensure(ctx);
    if (!g_lq_valid) return list;
    int si = lq_box_index(sc);
    uint32_t k = 0;
    for (int j = 0, n = css_layout_pseudo_pair_count(&g_lq_layout); si >= 0 && j < n; j++) {
        int box, owner, side;
        if (!css_layout_scroll_pseudo(&g_lq_layout, j, &box, &owner, &side) || side != 5) continue;
        if (css_layout_scroll_pseudo_owner(&g_lq_layout, g_lq_layout.tree.nodes[box].parent_idx) != si) continue;
        const HtmlNode *on = css_layout_box_node(&g_lq_layout, owner);
        if (on && dom_valid(on->store_id)) JS_SetPropertyUint32(ctx, list, k++, dom_js(ctx, on->store_id));
    }
    return list;
}

/* __cyberShown(el): whether el is rendered and seen, by the query layout: a
 * box (it and its ancestors not display:none, its style not skipped), not
 * visibility:hidden, and no box on the way up at opacity 0 (as LCP and
 * element timing take it; platform_api.js, which otherwise reads every
 * ancestor's computed style). */
static GCValue js_shown(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_FALSE;
    LqAsk was = g_lq_ask;
    g_lq_ask = LQ_ASK_STYLE;
    int idx = lq_query(ctx, argv[0]);
    g_lq_ask = was;
    if (idx < 0 || !lq_rendered(idx)) return JS_FALSE;
    const LayoutBox *b = &g_lq_layout.boxes[idx];
    if ((b->flags & LAYOUT_STYLE_SKIPPED) || b->s->visibility != CSS_VISIBILITY_VISIBLE) return JS_FALSE;
    for (int i = idx; i >= 0; i = g_lq_layout.tree.nodes[i].parent_idx)
        if (g_lq_layout.boxes[i].s->opacity_set && g_lq_layout.boxes[i].s->opacity <= 0.0) return JS_FALSE;
    return JS_TRUE;
}

/* __cyberVtNamed(scope, positioned): the elements of scope's subtree, into shadow trees,
 * whose view-transition-name is other than none as the layout cascaded it (rendered
 * ones), or with positioned, those absolutely or fixed positioned; null when there is
 * no layout.  A view transition's capture asks it of every element
 * before and after its update: a cascade each through getComputedStyle (YouTube's
 * watch page: ~20k while it loads). */
/* __cyberNamedLookup(doc, name): the document's elements a named property of it names (HTML 7.2.6.4,
 * "supported property names"), in tree order: embed, form, iframe, img and object elements by their
 * name, an object or an img with a name too by its id.  A walk of the store, not a selector query of
 * the document each time it changed (YouTube's script reading properties the document lacks while
 * its watch page loads, ~70 ms of querySelectorAll) */
static GCValue js_named_lookup(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2 || !JS_IsString(argv[1])) return JS_NULL;
    NodeId root = dom_node_of(argv[0]);
    if (!root || !dom_valid(root)) return JS_NULL;
    const char *k = JS_ToCString(ctx, argv[1]);
    if (!k) return JS_NULL;
    GCValue out = JS_NewArray(ctx);
    uint32_t n = 0;
    /* (the document's embed, form, iframe, img and object elements, in tree order, found once while nothing in it
     * changes: a page's feature tests read many names the document lacks, each a walk of the whole tree before) */
    static NodeId cand_root_, *cand_;
    static int cand_n_, cand_cap_;
    static uint64_t cand_stamp_;
    extern uint64_t g_dom_named_stamp;
    static int st_env = -1;
    if (st_env < 0) { const char *e_ = getenv("CYBER_NAMED_STAMP"); st_env = !(e_ && e_[0] == '0'); }
    extern uint64_t dom_change_stamp(void);
    uint64_t st = st_env ? g_dom_named_stamp : dom_change_stamp();
    if (k[0] && (!cand_ || cand_root_ != root || cand_stamp_ != st)) {
        cand_n_ = 0;
        cand_root_ = root;
        cand_stamp_ = st;
        if (!cand_) { cand_cap_ = 64; cand_ = (NodeId *)malloc((size_t)cand_cap_ * sizeof(NodeId)); }
        for (NodeId x = dom_first_child(root); x && cand_; ) {
            if (dom_kind(x) == DOM_K_ELEMENT && dom_ns(x) == DOM_NS_HTML) {
                const char *t = dom_tag_name(x);
                if (t && (!strcmp(t, "img") || !strcmp(t, "object") || !strcmp(t, "embed") || !strcmp(t, "form") || !strcmp(t, "iframe"))) {
                    if (cand_n_ == cand_cap_) {
                        NodeId *nc = (NodeId *)realloc(cand_, (size_t)cand_cap_ * 2 * sizeof(NodeId));
                        if (!nc) { free(cand_); cand_ = NULL; break; }
                        cand_ = nc; cand_cap_ *= 2;
                    }
                    cand_[cand_n_++] = x;
                }
            }
            NodeId c = dom_first_child(x);
            if (c) { x = c; continue; }
            while (x && x != root && !dom_next_sibling(x)) x = dom_parent(x);
            if (!x || x == root) break;
            x = dom_next_sibling(x);
        }
    }
    if (k[0] && cand_) {
        for (int i = 0; i < cand_n_; i++) {
            NodeId x = cand_[i];
            const char *t = dom_tag_name(x);
            bool img = t && !strcmp(t, "img"), obj = t && !strcmp(t, "object");
            const char *nm = dom_get_attr_str(x, "name");
            bool hit = nm && !strcmp(nm, k);
            if (!hit && (obj || (img && nm && nm[0]))) { const char *idv = dom_get_attr_str(x, "id"); hit = idv && !strcmp(idv, k); }
            if (hit) JS_SetPropertyUint32(ctx, out, n++, dom_js(ctx, x));
        }
    }
    JS_FreeCString(ctx, k);
    return out;
}

/* ---- the page document's named properties, the object between it and HTMLDocument.prototype ----
 * Its reads and `in` ask its prototype first (the builtins first) and only for a name that chain
 * lacks call script (get(name): the value or undefined; has(name)).  Was a Proxy: every document
 * member a script read (document.body, createElement, ...) ran its get trap in JavaScript, ~45 ms of
 * YouTube's watch page load.  __cyberNamesObject(proto, get, has). */
typedef struct NamesCell { GCValue get, has; } NamesCell;
static JSClassID g_names_class;

static void names_mark(JSRuntimeHandle rt, GCValue v, JS_MarkFunc *mark) {
    GCHandle h = JS_GetOpaqueHandle(v, g_names_class);
    if (h == GC_HANDLE_NULL) return;
    mark(rt, h);
    NamesCell *c = (NamesCell *)gc_deref(h);
    if (c) { JS_MarkValue(rt, c->get, mark); JS_MarkValue(rt, c->has, mark); }
}

/* (the name as a string, when it is one an element can have: not a symbol, not the engine's own) */
static bool names_key(JSContextHandle ctx, JSAtom atom, GCValue *key) {
    GCValue k = JS_AtomToValue(ctx, atom);
    if (JS_IsSymbol(k)) return false;
    if (!JS_IsString(k)) k = JS_AtomToString(ctx, atom);
    if (!JS_IsString(k)) return false;
    const char *s = JS_AtomToCString(ctx, atom);
    bool own = s && s[0] == '_' && s[1] == '_' && (!strncmp(s, "__cyber", 7) || !strcmp(s, "__adoptedStyleSheets"));
    JS_FreeCString(ctx, s);
    if (own) return false;
    *key = k;
    return true;
}

static GCValue names_fn(GCValue obj, bool has) {
    GCHandle h = JS_GetOpaqueHandle(obj, g_names_class);
    NamesCell *c = h != GC_HANDLE_NULL ? (NamesCell *)gc_deref(h) : NULL;
    return c ? (has ? c->has : c->get) : JS_UNDEFINED;
}

static GCValue names_get(JSContextHandle ctx, GCValue obj, JSAtom atom, GCValue receiver) {
    GCValue proto = JS_GetPrototype(ctx, obj);
    GCValue v = JS_IsObject(proto) ? JS_GetPropertyInternal(ctx, proto, atom, receiver, 0) : JS_UNDEFINED;
    if (!JS_IsUndefined(v)) return v;     /* (an exception too) */
    GCValue fn = names_fn(obj, false), key;
    if (!JS_IsFunction(ctx, fn) || !names_key(ctx, atom, &key)) return v;
    int has = JS_IsObject(proto) ? JS_HasProperty(ctx, proto, atom) : 0;
    if (has) return has < 0 ? JS_EXCEPTION : v;
    return JS_Call(ctx, fn, JS_UNDEFINED, 1, &key);
}

static int names_has(JSContextHandle ctx, GCValue obj, JSAtom atom) {
    GCValue proto = JS_GetPrototype(ctx, obj);
    int has = JS_IsObject(proto) ? JS_HasProperty(ctx, proto, atom) : 0;
    if (has) return has;
    GCValue fn = names_fn(obj, true), key;
    if (!JS_IsFunction(ctx, fn) || !names_key(ctx, atom, &key)) return 0;
    GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &key);
    if (JS_IsException(r)) return -1;
    return JS_ToBool(ctx, r);
}

static JSClassExoticMethods g_names_exotic = {
    .has_property = names_has,
    .get_property = names_get,
};

static JSClassDef g_names_def = {
    .class_name = "Object",
    .gc_mark = names_mark,
    .exotic = &g_names_exotic,
};

static GCValue js_names_object(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 3 || !JS_IsObject(argv[0]) || !JS_IsFunction(ctx, argv[1]) || !JS_IsFunction(ctx, argv[2])) return JS_NULL;
    JSRuntimeHandle rt = JS_GetRuntime(ctx);
    if (!g_names_class) JS_NewClassID(&g_names_class);
    if (!JS_IsRegisteredClass(rt, g_names_class)) JS_NewClass(rt, g_names_class, &g_names_def);
    GCValue o = JS_NewObjectProtoClass(ctx, argv[0], g_names_class);
    if (JS_IsException(o)) return o;
    GCHandle h = gc_allocz(sizeof(NamesCell), JS_GC_OBJ_TYPE_DATA);
    if (h == GC_HANDLE_NULL) return JS_ThrowOutOfMemory(ctx);
    NamesCell *c = (NamesCell *)gc_deref(h);
    c->get = argv[1];
    c->has = argv[2];
    gc_dirty_slot(c);
    JS_SetOpaqueHandle(o, h);
    return o;
}

static GCValue js_vt_named(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_NULL;
    NodeId root = dom_node_of(argv[0]);
    bool positioned = argc > 1 && JS_ToBool(ctx, argv[1]);
    if (!root || !lq_style_ready(ctx, root)) return JS_NULL;
    GCValue out = JS_NewArray(ctx);
    uint32_t n = 0, sp = 0, cap = 256;
    NodeId *st = malloc(cap * sizeof *st);
    if (!st) return JS_NULL;
    st[sp++] = root;
    while (sp) {
        NodeId x = st[--sp];
        if (dom_kind(x) == DOM_K_ELEMENT && x != root) {
            int idx = lq_box_index(x);
            const LayoutStyle *s = idx >= 0 && !(g_lq_layout.boxes[idx].flags & LAYOUT_STYLE_SKIPPED) ? g_lq_layout.boxes[idx].s : NULL;
            if (s && (positioned ? s->position == CSS_POSITION_ABSOLUTE || s->position == CSS_POSITION_FIXED : s->vt_named))
                JS_SetPropertyUint32(ctx, out, n++, dom_js(ctx, x));
        }
        NodeId sr = dom_kind(x) == DOM_K_ELEMENT ? dom_shadow_root(x) : DOM_NULL;
        /* (the children pushed last to first, so taken in tree order; a shadow tree's after its host's light children) */
        uint32_t from = sp;
        for (int pass = 0; pass < 2; pass++) {
            for (NodeId c = pass ? sr : dom_first_child(x); c; c = pass ? DOM_NULL : dom_next_sibling(c)) {
                if (sp == cap) {
                    NodeId *g = realloc(st, (cap *= 2) * sizeof *st);
                    if (!g) { free(st); return JS_NULL; }
                    st = g;
                }
                st[sp++] = c;
            }
        }
        for (uint32_t a = from, b = sp; b > a + 1; a++, b--) { NodeId t = st[a]; st[a] = st[b - 1]; st[b - 1] = t; }
    }
    free(st);
    return out;
}

/* __cyberSheetRulesMatching(text, needle, vw, vh): the style rules of the sheet
 * text whose selector has needle in it (ASCII case ignored) and whose @media
 * conditions hold at a vw x vh viewport, as { sel, decls } (decls the
 * declarations' text), from the C parser: the view transition overlay finds the
 * ::view-transition-* rules of YouTube's sheets so, not by building the CSSOM of
 * all of their rules in script (~2 s). */
static bool ascii_has_ci1(const char *h, const char *n, size_t nl)
{
    /* (the first byte found in either case first: a sheet of megabytes scanned so) */
    unsigned char lo = (unsigned char)tolower((unsigned char)n[0]), up = (unsigned char)toupper((unsigned char)n[0]);
    for (; *h; h++) {
        unsigned char c = (unsigned char)*h;
        if (c != lo && c != up) continue;
        size_t k = 1;
        while (k < nl && h[k] && (unsigned char)tolower((unsigned char)h[k]) == (unsigned char)tolower((unsigned char)n[k])) k++;
        if (k == nl) return true;
    }
    return false;
}
/* (needle: alternatives split by |, any of them) */
static bool ascii_has_ci(const char *h, const char *n, size_t nl)
{
    const char *end = n + nl;
    while (n < end) {
        const char *bar = memchr(n, '|', (size_t)(end - n));
        size_t l = bar ? (size_t)(bar - n) : (size_t)(end - n);
        if (l && ascii_has_ci1(h, n, l)) return true;
        n += l + 1;
    }
    return false;
}
/* __cyberTextHasCI(text, needle): whether text has needle in it (ASCII case
 * ignored; needle's alternatives split by |): the view transition overlay's
 * look for its properties in sheets' text, a regular expression over YouTube's
 * sheets ~120 ms. */
static GCValue js_text_has_ci(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2) return JS_FALSE;
    const char *text = JS_ToCString(ctx, argv[0]);
    const char *needle = JS_ToCString(ctx, argv[1]);
    bool has = text && needle && needle[0] && ascii_has_ci(text, needle, strlen(needle));
    if (text) JS_FreeCString(ctx, text);
    if (needle) JS_FreeCString(ctx, needle);
    return JS_NewBool(ctx, has);
}
/* (whether a rule may have needle in its selector, with decl (when given) in its
 * block: each place the needle is, followed by a block before any ; or }, that
 * block (to its matching brace, comments and strings skipped) looked through
 * for decl. False only when no rule can: the sheet isn't parsed then.) */
static const char *css_skip_cs(const char *p)
{
    if (p[0] == '/' && p[1] == '*') { const char *e = strstr(p + 2, "*/"); return e ? e + 2 : p + strlen(p); }
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        while (*p && *p != q) { if (*p == '\\' && p[1]) p++; p++; }
        return *p ? p + 1 : p;
    }
    return NULL;
}
static bool sheet_may_match(const char *text, const char *needle, size_t nl, const char *decl)
{
    size_t dl = decl ? strlen(decl) : 0;
    const char *end = needle + nl;
    for (const char *alt = needle; alt < end; ) {
        const char *bar = memchr(alt, '|', (size_t)(end - alt));
        size_t l = bar ? (size_t)(bar - alt) : (size_t)(end - alt);
        unsigned char lo = (unsigned char)tolower((unsigned char)alt[0]), up = (unsigned char)toupper((unsigned char)alt[0]);
        for (const char *h = text; l && *h; h++) {
            if ((unsigned char)*h != lo && (unsigned char)*h != up) continue;
            size_t k = 1;
            while (k < l && h[k] && tolower((unsigned char)h[k]) == tolower((unsigned char)alt[k])) k++;
            if (k != l) continue;
            /* (in a selector: a block opens before a ; or } does) */
            const char *q = h + l;
            while (*q && *q != '{' && *q != ';' && *q != '}') q++;
            if (*q != '{') continue;
            if (!dl) return true;
            int depth = 0;
            for (const char *b = q; *b; ) {
                const char *sk = css_skip_cs(b);
                if (sk) { b = sk; continue; }
                if (*b == '{') depth++;
                else if (*b == '}') { if (--depth == 0) break; }
                else if (tolower((unsigned char)*b) == tolower((unsigned char)decl[0]) && !strncasecmp(b, decl, dl)) return true;
                b++;
            }
        }
        alt += l + 1;
    }
    return false;
}
/* (the sheets last parsed here, by their text's length and hash: the overlay
 * asks of the same sheet for its root rules and its ::view-transition ones) */
static struct { size_t len; uint64_t hash; CssStylesheet *sh; unsigned use; } g_srm_cache[2];
static unsigned g_srm_use;
static CssStylesheet *srm_parse(const char *text, size_t tl)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < tl; i++) h = (h ^ (unsigned char)text[i]) * 1099511628211ull;
    int lru = 0;
    for (int i = 0; i < 2; i++) {
        if (g_srm_cache[i].sh && g_srm_cache[i].len == tl && g_srm_cache[i].hash == h) { g_srm_cache[i].use = ++g_srm_use; return g_srm_cache[i].sh; }
        if (g_srm_cache[i].use < g_srm_cache[lru].use) lru = i;
    }
    CssStylesheet *sh = css_stylesheet_parse(text, tl);
    if (!sh) return NULL;
    if (g_srm_cache[lru].sh) css_stylesheet_free(g_srm_cache[lru].sh);
    g_srm_cache[lru].sh = sh;
    g_srm_cache[lru].len = tl;
    g_srm_cache[lru].hash = h;
    g_srm_cache[lru].use = ++g_srm_use;
    return sh;
}
static GCValue js_sheet_rules_matching(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2) return JS_NULL;
    size_t tl = 0;
    const char *text = JS_ToCStringLen(ctx, &tl, argv[0]);
    const char *needle = JS_ToCString(ctx, argv[1]);
    double vw = 1024, vh = 768;
    if (argc > 2) JS_ToFloat64(ctx, &vw, argv[2]);
    if (argc > 3) JS_ToFloat64(ctx, &vh, argv[3]);
    /* (a fifth: a text the rule's block must have, a declaration's property) */
    const char *decl = argc > 4 && JS_IsString(argv[4]) ? JS_ToCString(ctx, argv[4]) : NULL;
    if (!text || !needle) { if (text) JS_FreeCString(ctx, text); if (needle) JS_FreeCString(ctx, needle); return JS_NULL; }
    size_t nl = strlen(needle);
    GCValue out = JS_NewArray(ctx);
    uint32_t n = 0;
    /* (no rule that can have the needle in its selector (and decl in its block): not parsed) */
    if (nl && sheet_may_match(text, needle, nl, decl && decl[0] ? decl : NULL)) {
        CssStylesheet *sh = srm_parse(text, tl);
        for (int i = 0; sh && i < sh->rule_count; i++) {
            const CssRule *r = &sh->rules[i];
            if (!r->selector_text || !ascii_has_ci(r->selector_text, needle, nl)) continue;
            if (r->media_query && r->media_query[0] && !css_media_query_matches(r->media_query, vw, vh)) continue;
            size_t cap = 64, len = 0;
            char *d = malloc(cap);
            if (!d) break;
            d[0] = 0;
            for (int k = 0; k < r->declaration_count; k++) {
                const CssDeclaration *dc = &r->declarations[k];
                if (!dc->property || !dc->value) continue;
                size_t need = strlen(dc->property) + strlen(dc->value) + 16;
                if (len + need >= cap) { while (len + need >= cap) cap *= 2; char *g = realloc(d, cap); if (!g) break; d = g; }
                len += (size_t)snprintf(d + len, cap - len, "%s: %s%s; ", dc->property, dc->value, dc->important ? " !important" : "");
            }
            GCValue o = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, o, "sel", JS_NewString(ctx, r->selector_text));
            JS_SetPropertyStr(ctx, o, "decls", JS_NewString(ctx, d));
            free(d);
            JS_SetPropertyUint32(ctx, out, n++, o);
        }
    }
    JS_FreeCString(ctx, text);
    JS_FreeCString(ctx, needle);
    if (decl) JS_FreeCString(ctx, decl);
    return out;
}

/* __cyberLayoutClean(): whether the query layout is current, known without
 * one: valid for this realm and viewport, no relayout asked, and the cheap
 * key (lq_ensure's) as it was.  The paint-timing looks (platform_api.js)
 * wait for it while the page loads, taking the layouts the page forces
 * rather than forcing their own (~100 ms of github.com's start). */
static GCValue js_layout_clean(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (!g_lq_valid || g_lq_running || g_lq_layout.js_ctx != ctx || !g_lq_cheap_ok) return JS_FALSE;
    if (window_number(ctx, "innerWidth", 1024.0) != g_lq_vw || window_number(ctx, "innerHeight", 768.0) != g_lq_vh) return JS_FALSE;
    extern uint64_t css_layout_maps_gen(void);
    g_lq_anim_strict = true;
    bool moved_ = lq_anim_moved();
    g_lq_anim_strict = false;
    if (g_dom_relayout_requests != g_lq_relayouts || moved_ || image_cache_size_generation() != g_lq_img_gen ||
        css_layout_maps_gen() != g_lq_maps_gen) return JS_FALSE;
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    if (now - g_lq_full_at >= LQ_FULL_CHECK_MS) return JS_FALSE;
    uint64_t cheap[LQ_CHEAP_N];
    lq_cheap_key(cheap);
    return JS_NewBool(ctx, memcmp(cheap, g_lq_cheap, sizeof(cheap)) == 0);
}

/* __cyberAnyScrolled(): whether anything has a scroll offset (none: every
 * scroll position is 0, known without a layout; navigation's scroll save). */
/* __cyberLayoutRuns(el): the query layout made current for el's scroll extent (its own box and every box
 * below it), and how many layouts it has made: the same number again, nothing in el's extent moved since.
 * (scroll snapping's per-frame follow: Amazon's carousels each read every snap target's place and
 * styles at every rendering opportunity, ~130 ms of its home page's load) */
static GCValue js_layout_runs(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    NodeId id = argc > 0 ? dom_node_of(argv[0]) : 0;
    if (!id) return JS_NewFloat64(ctx, -1);
    NodeId was_who = g_lq_who;
    LqAsk was_ask = g_lq_ask;
    g_lq_who = id;
    g_lq_ask = LQ_ASK_EXTENT;
    bool ok = lq_ensure(ctx);
    g_lq_who = was_who;
    g_lq_ask = was_ask;
    return JS_NewFloat64(ctx, ok ? (double)g_lq_layouts : -1);
}

static GCValue js_any_scrolled(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx, g_dom_scrolls.n != 0);
}

/* __cyberShiftExempt(el): a box whose movement is no layout shift: fixed or
 * sticky, visibility hidden, or opacity 0 (the query layout's style: the
 * layout-shift observer's, which read each moved element's computed style).
 * undefined: no box to tell by. */
static GCValue js_shift_exempt(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    int idx = lq_query(ctx, argv[0]);
    if (idx < 0) return JS_UNDEFINED;
    const LayoutStyle *s = g_lq_layout.boxes[idx].s;
    if (!s) return JS_UNDEFINED;
    return JS_NewBool(ctx, s->position == CSS_POSITION_FIXED || s->position == CSS_POSITION_STICKY ||
                           s->visibility == CSS_VISIBILITY_HIDDEN || (s->opacity_set && s->opacity <= 0.0));
}

/* __cyberShiftSnap(): the layout-shift observer's look at the page (platform_api.js):
 * the elements whose border boxes (as laid out: no transform, no scroll, as
 * Chromium's shift tracking) moved by half a pixel or more since the last
 * look, as [el, x0, y0, w0, h0, x1, y1, w1, h1] in document coordinates, those
 * exempt (__cyberShiftExempt) left out.  The first look notes them and returns
 * none.  One layout and a walk of its boxes: getBoundingClientRect on each
 * element was 10-130 ms a look on github.com. */
typedef struct { NodeId id; float x, y, w, h; } ShiftRec;
static ShiftRec *g_sh_tab;
static uint32_t g_sh_cap;   /* (a power of two; 0 none yet) */
static JSContextHandle g_sh_ctx;   /* (the realm whose look it is: another's starts over) */
static const ShiftRec *sh_find(const ShiftRec *t, uint32_t cap, NodeId id)
{
    if (!cap) return NULL;
    for (uint32_t h = (uint32_t)(id * 2654435761u) & (cap - 1);; h = (h + 1) & (cap - 1)) {
        if (!t[h].id) return NULL;
        if (t[h].id == id) return &t[h];
    }
}
static GCValue js_shift_snap(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    GCValue out = JS_NewArray(ctx);
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    GCValue root = JS_IsObject(doc) ? JS_GetPropertyStr(ctx, doc, "documentElement") : JS_UNDEFINED;
    if (!JS_IsObject(root) || lq_query(ctx, root) < 0 || !g_lq_pos_ok || !g_lq_ids) return out;
    int n = g_lq_layout.tree.count;
    uint32_t cap = 1024;
    while (cap < (uint32_t)(n > 3000 ? 3000 : n) * 2u + 2u) cap <<= 1;
    ShiftRec *t = (ShiftRec *)calloc(cap, sizeof(ShiftRec));
    unsigned char *in_svg = (unsigned char *)calloc((size_t)n + 1, 1);
    if (!t || !in_svg) { free(t); free(in_svg); return out; }
    extern GCValue dom_js(JSContextHandle ctx, NodeId id);
    const LayoutNodeRef *nodes = g_lq_layout.tree.nodes;
    const int *pre = g_lq_layout.tree.preorder;
    int taken = 0;
    uint32_t k = 0;
    for (int q = 0; q < n && taken < 3000; q++) {
        int i = pre ? pre[q] : q;
        int p = nodes[i].parent_idx;
        if (p >= 0 && p < g_lq_pos_cap) {
            NodeId pid = g_lq_ids[p];
            in_svg[i] = in_svg[p] || (pid && dom_valid(pid) && dom_kind(pid) == DOM_K_ELEMENT && !strcasecmp(dom_tag_name(pid), "svg"));
        }
        if (i >= g_lq_pos_cap || (g_lq_kind[i] & LQ_KIND_TEXT) || in_svg[i]) continue;
        NodeId id = g_lq_ids[i];
        if (!id || !dom_valid(id) || dom_kind(id) != DOM_K_ELEMENT || !lq_rendered(i)) continue;
        const LayoutBox *b = &g_lq_layout.boxes[i];
        if (!(b->width > 0.0 || b->height > 0.0)) continue;
        taken++;
        uint32_t h = (uint32_t)(id * 2654435761u) & (cap - 1);
        while (t[h].id && t[h].id != id) h = (h + 1) & (cap - 1);
        if (t[h].id) continue;   /* (one box per element: its first) */
        t[h] = (ShiftRec){ id, (float)b->x, (float)b->y, (float)b->width, (float)b->height };
        const ShiftRec *o = g_sh_ctx == ctx ? sh_find(g_sh_tab, g_sh_cap, id) : NULL;
        if (!o || (fabsf(o->x - t[h].x) < 0.5f && fabsf(o->y - t[h].y) < 0.5f)) continue;
        const LayoutStyle *s = b->s;
        if (s && (s->position == CSS_POSITION_FIXED || s->position == CSS_POSITION_STICKY ||
                  s->visibility == CSS_VISIBILITY_HIDDEN || (s->opacity_set && s->opacity <= 0.0))) continue;
        GCValue e = JS_NewArray(ctx);
        float v[8] = { o->x, o->y, o->w, o->h, t[h].x, t[h].y, t[h].w, t[h].h };
        JS_SetPropertyUint32(ctx, e, 0, dom_js(ctx, id));
        for (int j = 0; j < 8; j++) JS_SetPropertyUint32(ctx, e, (uint32_t)j + 1, JS_NewFloat64(ctx, v[j]));
        JS_SetPropertyUint32(ctx, out, k++, e);
    }
    free(in_svg);
    free(g_sh_tab);
    g_sh_tab = t;
    g_sh_cap = cap;
    g_sh_ctx = ctx;
    return out;
}

/* __cyberDisplayNone(el): el's computed display is none (computed_style.c's
 * memo: the SVG geometry helpers ask it up every ancestor). */
static GCValue js_display_none(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    extern bool computed_display_none(JSContextHandle ctx, NodeId el);
    NodeId n = argc > 0 && JS_IsObject(argv[0]) ? dom_node_of(argv[0]) : DOM_NULL;
    if (!n || !dom_valid(n) || dom_kind(n) != DOM_K_ELEMENT) return JS_FALSE;
    return JS_NewBool(ctx, computed_display_none(ctx, n));
}

/* __cyberRenderElements(mask): those of this realm's document with a bit of
 * mask, in tree order. */
static GCValue js_render_elements(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    int32_t mask = 0;
    if (argc > 0) JS_ToInt32(ctx, &mask, argv[0]);
    GCValue list = JS_NewArray(ctx);
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    NodeId own = JS_IsObject(doc) ? dom_node_of(doc) : DOM_NULL;
    const uint32_t *els;
    const unsigned char *bits;
    uint32_t n, k = 0;
    css_layout_render_list(&els, &bits, &n);
    for (uint32_t i = 0; i < n; i++)
        if ((bits[i] & mask) && dom_valid(els[i]) && dom_owner(els[i]) == own && dom_is_connected(els[i]))
            JS_SetPropertyUint32(ctx, list, k++, dom_js(ctx, els[i]));
    return list;
}

/* __cyberRenderInfo(mask): as __cyberRenderElements, each element followed by its
 * CSS_RV_* values (scroll-snap-type, content-visibility, scroll-initial-target as the
 * layout cascaded them): the rendering tick reads them so each frame, not by a
 * getComputedStyle (a cascade) of each element while a page loads. */
static GCValue js_render_info(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    int32_t mask = 0;
    if (argc > 0) JS_ToInt32(ctx, &mask, argv[0]);
    GCValue list = JS_NewArray(ctx);
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    NodeId own = JS_IsObject(doc) ? dom_node_of(doc) : DOM_NULL;
    const uint32_t *els;
    const unsigned char *bits;
    uint32_t n, k = 0;
    css_layout_render_list(&els, &bits, &n);
    extern const unsigned char *css_layout_render_vals(void);
    const unsigned char *vals = css_layout_render_vals();
    for (uint32_t i = 0; i < n; i++)
        if ((bits[i] & mask) && dom_valid(els[i]) && dom_owner(els[i]) == own && dom_is_connected(els[i])) {
            JS_SetPropertyUint32(ctx, list, k++, dom_js(ctx, els[i]));
            JS_SetPropertyUint32(ctx, list, k++, JS_NewInt32(ctx, vals ? vals[i] : CSS_RV_UNKNOWN));
        }
    return list;
}

/* (what the tick last looked at: layout runs, relayout requests, and when) */
static uint64_t g_tick_seen, g_tick_seen_changes;
static unsigned long long g_tick_last;

/* A tick is owed: something to look at that it has not (it runs at most each
 * 16 ms, so a page that loads faster than that is shown before its first). */
bool layout_render_tick_pending(void)
{
    if (!g_css_render_features) return false;
    const uint32_t *els;
    const unsigned char *bits;
    uint32_t n;
    css_layout_render_list(&els, &bits, &n);
    return g_tick_seen != g_layout_runs || g_render_tick_due || (n && g_tick_seen_changes != g_dom_relayout_requests);
}

int layout_render_tick(JSContextHandle ctx)
{
    int features = g_css_render_features;
    /* (a scrolled page's changes get their layout now: an adjustment may be due) */
    static uint64_t anchor_seen;
    if (g_dom_scrolls.n && anchor_seen != g_dom_relayout_requests) {
        anchor_seen = g_dom_relayout_requests;
        layout_api_update(ctx);
    }
    if (!features) return 0;
    /* When there is something to look at (a layout since, a scroll), at most
     * each frame, and for only the elements that use these features.  With any
     * in the page, a change gets its layout now rather than at the next frame:
     * they are what depends on it. */
    const uint32_t *els;
    const unsigned char *bits;
    uint32_t n;
    css_layout_render_list(&els, &bits, &n);
    if (g_tick_seen == g_layout_runs && !g_render_tick_due && (!n || g_tick_seen_changes == g_dom_relayout_requests)) return 0;
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    if (now - g_tick_last < 16) return 0;
    g_tick_last = now;
    if (n && g_tick_seen_changes != g_dom_relayout_requests) layout_api_update(ctx);
    g_tick_seen_changes = g_dom_relayout_requests;
    g_tick_seen = g_layout_runs;
    g_render_tick_due = false;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue tick = JS_GetPropertyStr(ctx, global, "__cyberRenderTick");
    if (!JS_IsFunction(ctx, tick)) return 0;
    GCValue arg = JS_NewInt32(ctx, features);
    GCValue again = JS_Call(ctx, tick, JS_UNDEFINED, 1, &arg);
    if (JS_IsException(again)) JS_GetException(ctx);
    else if (JS_ToBool(ctx, again) > 0) g_render_tick_due = true;
    timer_microtask_checkpoint(ctx);
    return 1;
}

static void define_accessor(JSContextHandle ctx, GCValue proto, const char *name,
                            JSCFunction *get, JSCFunction *set)
{
    char gname[64], sname[64];
    snprintf(gname, sizeof(gname), "get %s", name);
    snprintf(sname, sizeof(sname), "set %s", name);
    JSAtom atom = JS_NewAtom(ctx, name);
    JS_DefinePropertyGetSet(ctx, proto, atom, JS_NewCFunction(ctx, get, gname, 0),
                            set ? JS_NewCFunction(ctx, set, sname, 1) : JS_UNDEFINED,
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, atom);
}

void layout_api_install(JSContextHandle ctx, GCValue element_proto)
{
    if (!JS_IsObject(element_proto)) return;
    { extern GCValue js_tt_script_trust(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
      JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberScriptTrust",
                                JS_NewCFunction(ctx, js_tt_script_trust, "__cyberScriptTrust", 1), JS_PROP_CONFIGURABLE); }
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberLqHeld",
                              JS_NewCFunction(ctx, js_lq_held, "__cyberLqHeld", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberCachedSheetText",
                              JS_NewCFunction(ctx, js_cached_sheet_text, "__cyberCachedSheetText", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberResourceEntries",
                              JS_NewCFunction(ctx, js_resource_entries, "__cyberResourceEntries", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberResourceAdd",
                              JS_NewCFunction(ctx, js_resource_add, "__cyberResourceAdd", 8), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberScrollPseudoAt",
                              JS_NewCFunction(ctx, js_scroll_pseudo_at, "__cyberScrollPseudoAt", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberScrollMarkerTargets",
                              JS_NewCFunction(ctx, js_scroll_marker_targets, "__cyberScrollMarkerTargets", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberShown",
                              JS_NewCFunction(ctx, js_shown, "__cyberShown", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberNamedLookup",
                              JS_NewCFunction(ctx, js_named_lookup, "__cyberNamedLookup", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberNamesObject",
                              JS_NewCFunction(ctx, js_names_object, "__cyberNamesObject", 3), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberVtNamed",
                              JS_NewCFunction(ctx, js_vt_named, "__cyberVtNamed", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberTextHasCI",
                              JS_NewCFunction(ctx, js_text_has_ci, "__cyberTextHasCI", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberSheetRulesMatching",
                              JS_NewCFunction(ctx, js_sheet_rules_matching, "__cyberSheetRulesMatching", 4), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberLayoutClean",
                              JS_NewCFunction(ctx, js_layout_clean, "__cyberLayoutClean", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberLayoutRuns",
                              JS_NewCFunction(ctx, js_layout_runs, "__cyberLayoutRuns", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberAnyScrolled",
                              JS_NewCFunction(ctx, js_any_scrolled, "__cyberAnyScrolled", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberShiftSnap",
                              JS_NewCFunction(ctx, js_shift_snap, "__cyberShiftSnap", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberShiftExempt",
                              JS_NewCFunction(ctx, js_shift_exempt, "__cyberShiftExempt", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberDisplayNone",
                              JS_NewCFunction(ctx, js_display_none, "__cyberDisplayNone", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberRenderInfo",
                              JS_NewCFunction(ctx, js_render_info, "__cyberRenderInfo", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberRenderElements",
                              JS_NewCFunction(ctx, js_render_elements, "__cyberRenderElements", 1), JS_PROP_CONFIGURABLE);
    {
        GCValue glob = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, glob, "__cyberBoxMap", JS_NewCFunction(ctx, js_box_map, "__cyberBoxMap", 1));
        JS_SetPropertyStr(ctx, glob, "__cyberLaidBox", JS_NewCFunction(ctx, js_laid_box, "__cyberLaidBox", 1));
        JS_SetPropertyStr(ctx, glob, "__cyberTextStyle", JS_NewCFunction(ctx, js_text_style, "__cyberTextStyle", 1));
        JS_SetPropertyStr(ctx, glob, "__cyberScrollZero", JS_NewCFunction(ctx, js_scroll_zero, "__cyberScrollZero", 1));
        JS_SetPropertyStr(ctx, glob, "__cyberUnrendered", JS_NewCFunction(ctx, js_unrendered, "__cyberUnrendered", 1));
        JS_SetPropertyStr(ctx, glob, "__cyberHasSnap", JS_NewCFunction(ctx, js_has_snap, "__cyberHasSnap", 0));
        JS_SetPropertyStr(ctx, glob, "__cyberNavNote", JS_NewCFunction(ctx, js_nav_note, "__cyberNavNote", 0));
        JS_SetPropertyStr(ctx, glob, "__cyberOverflowY", JS_NewCFunction(ctx, js_overflow_y, "__cyberOverflowY", 1));
        JS_SetPropertyStr(ctx, glob, "__cyberEnvFlag", JS_NewCFunction(ctx, js_env_flag, "__cyberEnvFlag", 2));
        JS_SetPropertyStr(ctx, glob, "__cyberScrollHold", JS_NewCFunction(ctx, js_scroll_hold, "__cyberScrollHold", 1));
    }
    define_accessor(ctx, element_proto, "offsetWidth", js_offset_width, NULL);
    define_accessor(ctx, element_proto, "offsetHeight", js_offset_height, NULL);
    define_accessor(ctx, element_proto, "offsetTop", js_offset_top, NULL);
    define_accessor(ctx, element_proto, "offsetLeft", js_offset_left, NULL);
    define_accessor(ctx, element_proto, "offsetParent", js_offset_parent, NULL);
    define_accessor(ctx, element_proto, "clientWidth", js_client_width, NULL);
    define_accessor(ctx, element_proto, "clientHeight", js_client_height, NULL);
    define_accessor(ctx, element_proto, "clientTop", js_client_top, NULL);
    define_accessor(ctx, element_proto, "clientLeft", js_client_left, NULL);
    define_accessor(ctx, element_proto, "scrollWidth", js_scroll_width, NULL);
    define_accessor(ctx, element_proto, "scrollHeight", js_scroll_height, NULL);
    define_accessor(ctx, element_proto, "scrollTop", js_scroll_top, js_scroll_top_set);
    define_accessor(ctx, element_proto, "scrollLeft", js_scroll_left, js_scroll_left_set);
}

uint64_t layout_api_cheap_hits(void)
{
    return g_lq_cheap_hits;
}

uint64_t layout_api_style_all_layouts(void)
{
    return g_lq_style_all_layouts;
}

uint64_t layout_api_cpu_ms(void)
{
    return g_lq_layout_cpu_us / 1000;
}

uint64_t layout_api_ondemand_kept(void)
{
    return g_lq_ondemand_kept;
}

/* The page laid its layout out (a frame): what the queries know of it is
 * of the layout before, so the next one lays it out again, from the
 * frame's record (cheaply), its tree kept. */
void layout_api_shared_relaid(void)
{
    if (!g_lq_shared) return;
    lq_free_keeping(true);
    g_lq_key = 0;
    g_lq_cheap_ok = false;
    g_lq_ndirty = 0;
    g_lq_nanchor = 0; g_lq_sheet_keyed = false;
}

/* A forced layout of the page's own layout (shared) under way: a frame then waits (the network
 * wait inside it, an @import its layout fetches, painted a frame of that same layout, which then
 * dropped the query's document mid-run: css1/c64-uri-000 crashed).  tab_main.c's load_progress. */
bool layout_api_shared_busy(void)
{
    return g_lq_shared && g_lq_running;
}

/* The page's layout is freed (another document): nothing of it kept. */
void layout_api_shared_freed(void)
{
    if (!g_lq_shared) return;
    lq_free_keeping(true);
    g_lq_key = 0;
    g_lq_cheap_ok = false;
    g_lq_ndirty = 0;
    g_lq_nanchor = 0; g_lq_sheet_keyed = false;
}
