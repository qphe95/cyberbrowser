/*
 * dom_range.c - the store of range boundary points (dom_range.h).
 *
 * A row's fields are in flat arrays (a structure of arrays); whether a row
 * is in use and whether it is live are bitsets.  Free rows are kept on a
 * free list through next[].  The hooks walk the rows in use: a page keeps
 * few ranges alive, and none costs nothing.
 */
#include "dom_range.h"

#include <stdlib.h>
#include <string.h>

static struct {
    int n, cap, free_head;      /* rows used (high water), allocated, first free + 1 */
    NodeId *sn, *en;
    uint32_t *so, *eo;
    int *next;
    uint64_t *used, *live;
} R;

uint32_t g_dom_ranges_live;

/* The live rows' boundary containers, each with how many boundaries it holds (a row's start and end two):
 * a hook whose nodes hold none, and none of whose removed subtree does, returns without the walk.  (Gemini
 * keeps hundreds of ranges live between collections, at a few containers; its chat switches insert and
 * remove thousands of nodes, each walking every row.)  Open addressing; a key whose count came to 0 stays
 * until the table is built again. */
static struct {
    NodeId *k;
    uint32_t *c;
    uint32_t cap, keys, distinct;
} H;

static uint32_t h_slot(NodeId n) { return (uint32_t)((n * 0x9E3779B97F4A7C15ull) >> 32) & (H.cap - 1); }

static uint32_t h_count(NodeId n)
{
    if (!n || !H.cap) return 0;
    for (uint32_t i = h_slot(n);; i = (i + 1) & (H.cap - 1)) {
        if (H.k[i] == n) return H.c[i];
        if (!H.k[i]) return 0;
    }
}

static bool h_build(uint32_t want);
static void h_add(NodeId n)
{
    if (!n) return;
    if (!H.cap || (H.keys + 1) * 2 > H.cap) {
        uint32_t want = 64;
        while (want < (H.distinct + 1) * 4) want *= 2;
        if (!h_build(want)) return;
    }
    uint32_t i = h_slot(n);
    for (; H.k[i] && H.k[i] != n; i = (i + 1) & (H.cap - 1)) {}
    if (!H.k[i]) { H.k[i] = n; H.keys++; }
    if (H.c[i]++ == 0) H.distinct++;
}

static void h_del(NodeId n)
{
    if (!n || !H.cap) return;
    for (uint32_t i = h_slot(n); H.k[i]; i = (i + 1) & (H.cap - 1))
        if (H.k[i] == n) { if (H.c[i] && --H.c[i] == 0) H.distinct--; return; }
}

static void set_sn(int r, NodeId n) { if (R.sn[r] != n) { h_del(R.sn[r]); h_add(n); R.sn[r] = n; } }
static void set_en(int r, NodeId n) { if (R.en[r] != n) { h_del(R.en[r]); h_add(n); R.en[r] = n; } }

static inline bool bit(const uint64_t *b, int i) { return (b[i >> 6] >> (i & 63)) & 1; }
static inline void bset(uint64_t *b, int i, bool on)
{
    if (on) b[i >> 6] |= 1ull << (i & 63);
    else b[i >> 6] &= ~(1ull << (i & 63));
}

static bool h_build(uint32_t want)
{
    NodeId *k = (NodeId *)calloc(want, sizeof(NodeId));
    uint32_t *c = (uint32_t *)calloc(want, sizeof(uint32_t));
    if (!k || !c) { free(k); free(c); return false; }
    NodeId *ok = H.k;
    uint32_t *oc = H.c, ocap = H.cap;
    H.k = k;
    H.c = c;
    H.cap = want;
    H.keys = H.distinct = 0;
    for (uint32_t j = 0; j < ocap; j++)
        if (ok[j] && oc[j]) {
            uint32_t i = h_slot(ok[j]);
            for (; H.k[i]; i = (i + 1) & (H.cap - 1)) {}
            H.k[i] = ok[j];
            H.c[i] = oc[j];
            H.keys++;
            H.distinct++;
        }
    free(ok);
    free(oc);
    return true;
}

static bool grow(void)
{
    int cap = R.cap ? R.cap * 2 : 64;
#define G(f) do { void *q = realloc((void *)R.f, (size_t)cap * sizeof(*R.f)); if (!q) return false; R.f = q; } while (0)
    G(sn); G(en); G(so); G(eo); G(next);
#undef G
    size_t words = (size_t)cap / 64, old = (size_t)R.cap / 64;
    uint64_t **bits[] = { &R.used, &R.live };
    for (size_t i = 0; i < 2; i++) {
        uint64_t *q = (uint64_t *)realloc(*bits[i], words * sizeof(uint64_t));
        if (!q) return false;
        memset(q + old, 0, (words - old) * sizeof(uint64_t));
        *bits[i] = q;
    }
    R.cap = cap;
    return true;
}

int dom_range_new(NodeId n, uint32_t off, bool live)
{
    int r;
    if (R.free_head) {
        r = R.free_head - 1;
        R.free_head = R.next[r];
    } else {
        if (R.n == R.cap && !grow()) return -1;
        r = R.n++;
    }
    R.sn[r] = R.en[r] = n;
    R.so[r] = R.eo[r] = off;
    bset(R.used, r, true);
    bset(R.live, r, live);
    if (live) { g_dom_ranges_live++; h_add(n); h_add(n); }
    return r;
}

void dom_range_free(int r)
{
    if (r < 0 || r >= R.n || !bit(R.used, r)) return;
    if (bit(R.live, r)) { g_dom_ranges_live--; h_del(R.sn[r]); h_del(R.en[r]); }
    bset(R.used, r, false);
    bset(R.live, r, false);
    R.next[r] = R.free_head;
    R.free_head = r + 1;
}

void dom_range_get(int r, NodeId *sn, uint32_t *so, NodeId *en, uint32_t *eo)
{
    bool ok = r >= 0 && r < R.n && bit(R.used, r);
    *sn = ok ? R.sn[r] : DOM_NULL;
    *so = ok ? R.so[r] : 0;
    *en = ok ? R.en[r] : DOM_NULL;
    *eo = ok ? R.eo[r] : 0;
}

void dom_range_set(int r, NodeId sn, uint32_t so, NodeId en, uint32_t eo)
{
    if (r < 0 || r >= R.n || !bit(R.used, r)) return;
    if (bit(R.live, r)) { set_sn(r, sn); set_en(r, en); }
    else { R.sn[r] = sn; R.en[r] = en; }
    R.so[r] = so;
    R.eo[r] = eo;
}

bool dom_range_is_live(int r)
{
    return r >= 0 && r < R.n && bit(R.live, r);
}

uint32_t dom_utf16_len(const char *s, size_t n)
{
    uint32_t u = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c & 0xC0) != 0x80) u++;
        if (c >= 0xF0) u++;     /* (a supplementary character: two units) */
    }
    return u;
}

/* ---- The hooks (DOM 4.2.3 insert, 4.2.3 remove, 4.10 replace data,
 * 4.11 split a Text node) ---- */

#define FOR_LIVE(r) for (int r = 0; r < R.n; r++) if (bit(R.live, r))

void dom_range_inserted(NodeId parent, uint32_t index, uint32_t count)
{
    if (!h_count(parent)) return;
    FOR_LIVE(r) {
        if (R.sn[r] == parent && R.so[r] > index) R.so[r] += count;
        if (R.en[r] == parent && R.eo[r] > index) R.eo[r] += count;
    }
}

/* Is x node or under it?  node is parent's child: a walk up from x that meets parent first is outside it.
 * (Ranges die with their objects, at a collection: a page that makes them as it measures keeps hundreds live
 * between collections, many at the same few containers -- the last answers kept, keyed by container, for
 * one removal; Gemini's chat switches walked ancestor chains for each before.) */
typedef struct { NodeId x; bool in; } RangeDescMemo;
/* (256 answers, by node: every node a walk passes is kept, so boundaries under the same ancestors stop at the
 * first one answered -- hundreds of a Gemini reply's ranges each walked to the root before, ~6% of what a chat
 * click runs after it) */
#define RANGE_MEMO_N 256
static bool inclusive_descendant(NodeId x, NodeId node, NodeId parent, RangeDescMemo *m)
{
    if (!x) return false;
    NodeId path[64];
    int np = 0;
    bool in = false, known = false;
    NodeId y = x;
    for (; y && y != parent; y = dom_parent(y)) {
        RangeDescMemo *e = &m[(y * 0x9E3779B1u) >> 24];
        if (e->x == y) { in = e->in; known = true; break; }
        if (y == node) { in = true; known = true; break; }
        if (np < 64) path[np++] = y;
    }
    (void)known;
    for (int k = 0; k < np; k++) {
        RangeDescMemo *e = &m[(path[k] * 0x9E3779B1u) >> 24];
        e->x = path[k];
        e->in = in;
    }
    return in;
}

/* Does removing node from parent move a live range's boundary (one at the parent, or in what goes)? Asked
 * before the node's index is counted: dom_unlink walked its earlier siblings for each node removed, a
 * Gemini list cleared child by child quadratic. */
bool dom_range_removal_matters(NodeId parent, NodeId node)
{
    if (!g_dom_ranges_live) return false;
    if (h_count(parent)) return true;
    bool any = false, walked = true;
    uint32_t root = dom_slot(node), k = root;
    for (int budget = 64; k; k = dom_next_in_subtree(k, root)) {
        if (--budget < 0) { walked = false; break; }
        if (h_count(dom_id_of(k))) { any = true; break; }
    }
    if (walked) return any;
    RangeDescMemo m[RANGE_MEMO_N];
    memset(m, 0, sizeof m);
    for (uint32_t i = 0; i < H.cap; i++)
        if (H.k[i] && H.c[i] && inclusive_descendant(H.k[i], node, parent, m)) return true;
    return false;
}

void dom_range_removed(NodeId parent, uint32_t index, NodeId node)
{
    if (!g_dom_ranges_live) return;
    RangeDescMemo m[RANGE_MEMO_N];
    memset(m, 0, sizeof m);
    /* (no boundary at the parent nor in what left: nothing moves) */
    if (!h_count(parent)) {
        /* (a small subtree by its own nodes, each looked up; past 64 of them, each boundary by its ancestors: a
         * Gemini reply's hundreds of live ranges walked up for each span its renderer moved, ~2% of a switch) */
        bool any = false, walked = true;
        uint32_t root = dom_slot(node), k = root;
        for (int budget = 64; k; k = dom_next_in_subtree(k, root)) {
            if (--budget < 0) { walked = false; break; }
            if (h_count(dom_id_of(k))) { any = true; break; }
        }
        if (!walked)
            for (uint32_t i = 0; i < H.cap && !any; i++)
                if (H.k[i] && H.c[i] && inclusive_descendant(H.k[i], node, parent, m)) any = true;
        if (!any) return;
    }
    FOR_LIVE(r) {
        if (inclusive_descendant(R.sn[r], node, parent, m)) { set_sn(r, parent); R.so[r] = index; }
        if (inclusive_descendant(R.en[r], node, parent, m)) { set_en(r, parent); R.eo[r] = index; }
        if (R.sn[r] == parent && R.so[r] > index) R.so[r]--;
        if (R.en[r] == parent && R.eo[r] > index) R.eo[r]--;
    }
}

void dom_range_replaced(NodeId node, uint32_t off, uint32_t count, uint32_t len)
{
    if (!h_count(node)) return;
    FOR_LIVE(r) {
        if (R.sn[r] == node) {
            if (R.so[r] > off && R.so[r] <= off + count) R.so[r] = off;
            else if (R.so[r] > off + count) R.so[r] = R.so[r] + len - count;
        }
        if (R.en[r] == node) {
            if (R.eo[r] > off && R.eo[r] <= off + count) R.eo[r] = off;
            else if (R.eo[r] > off + count) R.eo[r] = R.eo[r] + len - count;
        }
    }
}

void dom_range_merged(NodeId node, uint32_t len, NodeId next, NodeId parent, uint32_t index)
{
    if (!h_count(next) && !h_count(parent)) return;
    FOR_LIVE(r) {
        if (R.sn[r] == next) { set_sn(r, node); R.so[r] += len; }
        if (R.en[r] == next) { set_en(r, node); R.eo[r] += len; }
        if (R.sn[r] == parent && R.so[r] == index) { set_sn(r, node); R.so[r] = len; }
        if (R.en[r] == parent && R.eo[r] == index) { set_en(r, node); R.eo[r] = len; }
    }
}

void dom_range_split(NodeId node, uint32_t off, NodeId new_node, NodeId parent, uint32_t index)
{
    if (!parent) return;
    if (!h_count(node) && !h_count(parent)) return;
    FOR_LIVE(r) {
        if (R.sn[r] == node && R.so[r] > off) { set_sn(r, new_node); R.so[r] -= off; }
        if (R.en[r] == node && R.eo[r] > off) { set_en(r, new_node); R.eo[r] -= off; }
        if (R.sn[r] == parent && R.so[r] == index) R.so[r]++;
        if (R.en[r] == parent && R.eo[r] == index) R.eo[r]++;
    }
}
